"""Regression checks for tools/netplay_dump_diff.py."""
import contextlib
import io
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import netplay_dump_diff  # noqa: E402

BLOCK = 0x10000
IMAGE, VIRTUAL = 0, 1


def block(va, kind=VIRTUAL, mask=0xFFFF, patches=None, fill=0):
    data = bytearray([fill]) * BLOCK
    for offset, value in (patches or {}).items():
        data[offset:offset + len(value)] = value
    return struct.pack("<IB3xI", va, kind, mask) + bytes(data)


def dump(path, frame, blocks):
    path.write_bytes(b"OSD1" + struct.pack("<III", 1, frame, len(blocks)) + b"".join(blocks))
    return str(path)


class DumpDiffTest(unittest.TestCase):
    def setUp(self):
        self._dir = tempfile.TemporaryDirectory()
        self.dir = Path(self._dir.name)

    def tearDown(self):
        self._dir.cleanup()

    def run_tool(self, *args):
        out, err = io.StringIO(), io.StringIO()
        with contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                code = netplay_dump_diff.main(list(args))
            except SystemExit as exit_:
                code = exit_.code
        return code, out.getvalue(), err.getvalue()

    def pair(self, a_blocks, b_blocks, frame_a=120, frame_b=120):
        return (dump(self.dir / "a.bin", frame_a, a_blocks), dump(self.dir / "b.bin", frame_b, b_blocks))

    def test_identical(self):
        a, b = self.pair([block(0x10000, IMAGE)], [block(0x10000, IMAGE)])
        code, out, _ = self.run_tool(a, b)
        self.assertEqual(code, 0)
        self.assertIn("identical", out)

    def test_one_changed_run(self):
        a, b = self.pair([block(0x10000, IMAGE, patches={0x20: b"\x01\x02\x03\x04"})],
                         [block(0x10000, IMAGE, patches={0x20: b"\x01\x02\x03\x09"})])
        code, out, _ = self.run_tool(a, b)
        self.assertEqual(code, 1)
        self.assertIn("image: 1", out)
        self.assertIn("0x00010023 image 1 04 09", out)

    def test_close_runs_merge_and_far_runs_do_not(self):
        a, b = self.pair([block(0x400000, patches={0x100: b"\x00" * 40})],
                         [block(0x400000, patches={0x100: b"\x01" + b"\x00" * 9 + b"\x01" + b"\x00" * 28 + b"\x01"})])
        code, out, _ = self.run_tool(a, b)
        self.assertEqual(code, 1)
        # 0x100 and 0x10A are 9 apart: one run of 11 bytes; 0x127 is 28 apart: its own run.
        self.assertIn("0x00400100 virtual 11 ", out)
        self.assertIn("0x00400127 virtual 1 00 01", out)
        self.assertIn("differing runs (2,", out)

    def test_block_only_on_one_side(self):
        a, b = self.pair([block(0x10000, IMAGE), block(0x400000)], [block(0x10000, IMAGE)])
        code, out, _ = self.run_tool(a, b)
        self.assertEqual(code, 1)
        self.assertIn("blocks only in A (1):", out)
        self.assertIn("0x00400000 virtual", out)
        self.assertNotIn("blocks only in B", out)

    def test_words_pointer_and_counter(self):
        # A holds a pointer into its own committed block 0x400000 and a counter; B has other values.
        a_patch = {0x10: struct.pack("<I", 0x400100), 0x20: struct.pack("<I", 1000)}
        b_patch = {0x10: struct.pack("<I", 0x400200), 0x20: struct.pack("<I", 1003)}
        a, b = self.pair([block(0x10000, IMAGE, patches=a_patch), block(0x400000)],
                         [block(0x10000, IMAGE, patches=b_patch), block(0x400000)])
        code, out, _ = self.run_tool(a, b, "--words")
        self.assertEqual(code, 1)
        self.assertIn("0x00010010 00400100 00400200 ptr?", out)
        self.assertIn("0x00010020 000003e8 000003eb counter?", out)

    def test_kind_and_range_filters(self):
        a, b = self.pair([block(0x10000, IMAGE, patches={0: b"\x01"}), block(0x400000, patches={0: b"\x01"})],
                         [block(0x10000, IMAGE), block(0x400000)])
        code, out, _ = self.run_tool(a, b, "--kind", "virtual")
        self.assertEqual(code, 1)
        self.assertIn("0x00400000 virtual", out)
        self.assertNotIn("0x00010000", out)
        code, out, _ = self.run_tool(a, b, "--range", "0x10000-0x20000")
        self.assertIn("0x00010000 image", out)
        self.assertNotIn("0x00400000", out)

    def test_three_marks_volatile_and_fixed(self):
        a, b = self.pair([block(0x400000, patches={0x10: b"\x01", 0x1000: b"\x05"})], [block(0x400000)])
        c = dump(self.dir / "c.bin", 180, [block(0x400000, patches={0x10: b"\x01", 0x1000: b"\x06"})])
        code, out, _ = self.run_tool(a, b, "--three", c)
        self.assertEqual(code, 1)
        self.assertIn("0x00400010 virtual 1 01 00 fixed", out)
        self.assertIn("0x00401000 virtual 1 05 00 volatile", out)

    def test_different_frames_warn(self):
        a, b = self.pair([block(0x10000, IMAGE)], [block(0x10000, IMAGE)], frame_a=120, frame_b=180)
        code, _, err = self.run_tool(a, b)
        self.assertEqual(code, 0)
        self.assertIn("different frames", err)

    def test_invalid_input(self):
        bad = self.dir / "bad.bin"
        bad.write_bytes(b"nope")
        good, _ = self.pair([block(0x10000, IMAGE)], [block(0x10000, IMAGE)])
        code, _, err = self.run_tool(good, str(bad))
        self.assertEqual(code, 2)
        self.assertIn("not an OpenShao memory dump", err)
        code, _, _ = self.run_tool(good, str(self.dir / "missing.bin"))
        self.assertEqual(code, 2)


if __name__ == "__main__":
    unittest.main()
