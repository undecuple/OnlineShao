"""Compare two OpenShao guest memory dumps (--dump-at / --dump-dir) to find the bytes of a netplay desync.

Usage: netplay_dump_diff.py A.bin B.bin [--kind image] [--range 0xSTART-0xEND] [--top 40] [--words] [--three C.bin]

Dump format (little endian, see docs/NETPLAY.md): header "OSD1", u32 version 1, u32 frame, u32 block count; then per
block u32 va, u8 kind, u8 pad[3], u32 committed-page bitmap, 64 KiB of bytes (uncommitted pages are zeros).

Exit codes: 0 the dumps are identical, 1 they differ, 2 invalid input. A difference is a measurement result.
"""
import argparse
import struct
import sys
from pathlib import Path

KINDS = ("image", "virtual", "kernel", "physical", "system", "stack")
BLOCK = 0x10000
PAGE = 0x1000
MERGE_GAP = 16        # runs closer than this many bytes are one run
SHOWN_BYTES = 16
COUNTER_LIMIT = 4096  # |B - A| below this marks a word as a counter


class DumpError(Exception):
    pass


def kind_name(code):
    return KINDS[code] if code < len(KINDS) else f"kind{code}"


class Dump:
    def __init__(self, path, frame, blocks):
        self.path = str(path)
        self.frame = frame
        self.blocks = blocks  # va -> (kind code, committed-page mask, bytes)

    def committed(self, va):
        block = self.blocks.get(va & ~(BLOCK - 1))
        return block is not None and bool(block[1] >> ((va & (BLOCK - 1)) // PAGE) & 1)

    def read(self, va, size):
        """Bytes at va; zeros where no block exists. May cross block boundaries."""
        out = bytearray()
        while size > 0:
            base = va & ~(BLOCK - 1)
            take = min(size, base + BLOCK - va)
            block = self.blocks.get(base)
            if block is None:
                out += bytes(take)
            else:
                out += block[2][va - base:va - base + take]
            va += take
            size -= take
        return bytes(out)


def load_dump(path):
    try:
        data = Path(path).read_bytes()
    except OSError as error:
        raise DumpError(f"{path}: {error.strerror or error}") from None
    if len(data) < 16 or data[:4] != b"OSD1":
        raise DumpError(f"{path}: not an OpenShao memory dump")
    version, frame, count = struct.unpack_from("<III", data, 4)
    if version != 1:
        raise DumpError(f"{path}: unsupported dump version {version}")
    record = 12 + BLOCK
    if len(data) != 16 + count * record:
        raise DumpError(f"{path}: size {len(data)} does not match {count} blocks (truncated or corrupt)")
    blocks = {}
    for index in range(count):
        at = 16 + index * record
        va, kind, mask = struct.unpack_from("<IB3xI", data, at)
        if va % BLOCK or va in blocks:
            raise DumpError(f"{path}: block {index} has an invalid or repeated address {va:#x}")
        blocks[va] = (kind, mask, data[at + 12:at + record])
    return Dump(path, frame, blocks)


def parse_range(text):
    try:
        low, high = text.split("-", 1)
        start, end = int(low, 0), int(high, 0)
    except ValueError:
        raise argparse.ArgumentTypeError("expected 0xSTART-0xEND") from None
    if not 0 <= start < end:
        raise argparse.ArgumentTypeError("the range must be START < END")
    return start, end


def differing_offsets(a, b):
    return [i for i, (x, y) in enumerate(zip(a, b)) if x != y]


def hexbytes(data):
    return data.hex() if data else "-"


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    parser.add_argument("a")
    parser.add_argument("b")
    parser.add_argument("--kind", choices=KINDS)
    parser.add_argument("--range", type=parse_range, dest="span", metavar="0xSTART-0xEND",
                        help="only addresses START <= va < END")
    parser.add_argument("--top", type=int, default=40, help="runs (and words) to list, 0 for all (default 40)")
    parser.add_argument("--words", action="store_true", help="also list differing aligned 32-bit words")
    parser.add_argument("--three", metavar="C.bin", help="a later dump of the same copy as A: marks runs volatile or fixed")
    args = parser.parse_args(argv)
    if args.top < 0:
        parser.error("--top must not be negative")
    try:
        a, b = load_dump(args.a), load_dump(args.b)
        c = load_dump(args.three) if args.three else None
    except DumpError as error:
        print(error, file=sys.stderr)
        return 2
    if a.frame != b.frame:
        print(f"warning: the dumps are from different frames ({a.frame} and {b.frame})", file=sys.stderr)
    if c is not None and c.frame <= a.frame:
        print(f"warning: {c.path} (frame {c.frame}) is not later than {a.path} (frame {a.frame})", file=sys.stderr)

    lo, hi = args.span if args.span else (0, 1 << 32)

    def wanted_block(va, kind):
        if args.kind and kind_name(kind) != args.kind:
            return False
        return va < hi and va + BLOCK > lo

    different = False
    for name, mine, other in (("A", a, b), ("B", b, a)):
        only = [va for va in sorted(mine.blocks) if va not in other.blocks and wanted_block(va, mine.blocks[va][0])]
        if only:
            different = True
            print(f"blocks only in {name} ({len(only)}):")
            for va in only:
                print(f"  {va:#010x} {kind_name(mine.blocks[va][0])}")

    counts = {}
    runs = []    # [va, length, kind code]
    words = []   # (va, value A, value B)
    mask_notes = []
    last_end = None
    for va in sorted(set(a.blocks) & set(b.blocks)):
        ka, ma, da = a.blocks[va]
        kb, mb, db = b.blocks[va]
        if not wanted_block(va, ka):
            continue
        if ka != kb:
            print(f"warning: block {va:#010x} is {kind_name(ka)} in A and {kind_name(kb)} in B", file=sys.stderr)
        if ma != mb:
            different = True
            mask_notes.append((va, ma, mb))
        if da == db:
            continue
        offsets = [o for o in differing_offsets(da, db) if lo <= va + o < hi]
        if not offsets:
            continue
        different = True
        counts[ka] = counts.get(ka, 0) + len(offsets)
        for o in offsets:
            pos = va + o
            if runs and last_end is not None and runs[-1][2] == ka and pos - last_end < MERGE_GAP:
                runs[-1][1] = pos + 1 - runs[-1][0]
            else:
                runs.append([pos, 1, ka])
            last_end = pos + 1
        if args.words:
            seen = set()
            for o in offsets:
                w = o & ~3
                if w in seen or not lo <= va + w < hi:
                    continue
                seen.add(w)
                words.append((va + w, struct.unpack_from("<I", da, w)[0], struct.unpack_from("<I", db, w)[0]))

    if mask_notes:
        print(f"blocks with different committed pages ({len(mask_notes)}):")
        for va, ma, mb in mask_notes:
            print(f"  {va:#010x} A {ma:04x} B {mb:04x}")
    if not different:
        print(f"identical ({len(a.blocks)} blocks, frame {a.frame})")
        return 0

    print("differing bytes per kind:")
    for code in sorted(counts):
        print(f"  {kind_name(code)}: {counts[code]}")
    shown = runs if args.top == 0 else runs[:args.top]
    print(f"differing runs ({len(runs)}, merged when closer than {MERGE_GAP} bytes), showing {len(shown)}:")
    for va, length, code in shown:
        n = min(length, SHOWN_BYTES)
        line = f"{va:#010x} {kind_name(code)} {length} {hexbytes(a.read(va, n))} {hexbytes(b.read(va, n))}"
        if c is not None:
            line += " volatile" if a.read(va, length) != c.read(va, length) else " fixed"
        print(line)
    if args.words:
        shown_words = words if args.top == 0 else words[:args.top]
        print(f"differing words ({len(words)}), showing {len(shown_words)}:")
        for va, x, y in shown_words:
            flag = ""
            if a.committed(x) and b.committed(y):
                flag = " ptr?"
            elif abs(((y - x + 0x80000000) & 0xFFFFFFFF) - 0x80000000) < COUNTER_LIMIT:
                flag = " counter?"
            print(f"{va:#010x} {x:08x} {y:08x}{flag}")
    return 1


if __name__ == "__main__":
    sys.exit(main())
