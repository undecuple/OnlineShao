"""Print the release notes for a tag: docs/release-notes/<tag>.md, else the matching CHANGELOG.md section.

A CHANGELOG.md section starts with a level-2 heading naming the version, such as "## 0.7.0", "## v0.7.0" or
"## [0.7.0] - 2027-01-10", and runs to the next level-2 heading. Exits 1 when neither source has notes.
"""
import argparse
from pathlib import Path
import re
import sys

ROOT = Path(__file__).resolve().parents[1]


def notes_for(tag, root=ROOT):
    version = tag.removeprefix('v')
    page = root / 'docs/release-notes' / f'{tag}.md'
    if page.is_file():
        return page.read_text(encoding='utf-8').strip()
    changelog = root / 'CHANGELOG.md'
    if not changelog.is_file():
        return None
    heading = re.compile(r'^##\s+\[?v?' + re.escape(version) + r'\]?(\s|$)')
    lines, inside = [], False
    for line in changelog.read_text(encoding='utf-8').splitlines():
        if line.startswith('## '):
            if inside:
                break
            inside = bool(heading.match(line))
            continue
        if inside:
            lines.append(line)
    text = '\n'.join(lines).strip()
    return text or None


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('tag')
    args = parser.parse_args()
    if not re.fullmatch(r'v\d+\.\d+\.\d+(?:-[A-Za-z0-9.]+)?', args.tag):
        parser.error('Use a v<major>.<minor>.<patch> tag')
    notes = notes_for(args.tag)
    if notes is None:
        print(f'No notes for {args.tag}: add docs/release-notes/{args.tag}.md or a CHANGELOG.md section',
              file=sys.stderr)
        raise SystemExit(1)
    print(notes)


if __name__ == '__main__':
    main()
