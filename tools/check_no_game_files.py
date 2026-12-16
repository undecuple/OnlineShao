"""Fail when tracked files include original game data, disc images, executables or build packages."""
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BLOCKED_SUFFIXES = {
    '.xbe', '.iso', '.xiso', '.cso', '.sfd', '.xmv', '.bik', '.wad', '.wae', '.waf', '.wag', '.wah', '.wai', '.waj',
    '.wak', '.exe', '.dll', '.so', '.lib', '.pdb', '.zip', '.7z', '.rar', '.gz', '.xz', '.bin'}
BLOCKED_NAMES = {'wadcrc.bin', 'default.xbe'}
# The XBE header magic; no tracked file has a reason to start with it.
XBE_MAGIC = b'XBEH'
SIZE_LIMIT = 8 * 1024 * 1024


def main():
    files = subprocess.run(['git', '-C', str(ROOT), 'ls-files', '-z'], capture_output=True, check=True).stdout
    problems = []
    for name in filter(None, files.decode().split('\0')):
        path = ROOT / name
        lower = name.lower()
        if Path(lower).suffix in BLOCKED_SUFFIXES or Path(lower).name in BLOCKED_NAMES:
            problems.append(f'{name}: blocked file type')
            continue
        if not path.is_file():
            continue
        if path.stat().st_size > SIZE_LIMIT:
            problems.append(f'{name}: larger than {SIZE_LIMIT // (1024 * 1024)} MiB')
        with path.open('rb') as file:
            if file.read(4) == XBE_MAGIC:
                problems.append(f'{name}: Xbox executable header')
    for problem in problems:
        print(problem, file=sys.stderr)
    if problems:
        raise SystemExit(1)
    print('No game files, disc images or build packages are tracked.')


if __name__ == '__main__':
    main()
