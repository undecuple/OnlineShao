"""Prefetch the FetchContent dependencies the build declares, for a build container without network.

  python3 tools/release/fetch_deps.py fetch DEST [--root SRC]   # clone or download each one into DEST/<name>
  python3 tools/release/fetch_deps.py check DEST [--root SRC]   # exit 1 when DEST differs from the declarations

The declarations are read from CMakeLists.txt, cmake/*.cmake and the SDK's cmake/XbeRecomp.cmake, so a changed
pin shows up as a mismatch instead of a silent download attempt. DEST/manifest.json records what was fetched.
"""
import argparse
import hashlib
import io
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
import urllib.request
import zipfile

SDK = 'third_party/XboxXBERecomp'


def declared(root):
    files = [root / 'CMakeLists.txt', *sorted((root / 'cmake').glob('*.cmake')), root / SDK / 'cmake/XbeRecomp.cmake']
    deps = {}
    for file in files:
        text = re.sub(r'#[^\n]*', '', file.read_text(encoding='utf-8'))
        for name, body in re.findall(r'FetchContent_Declare\(\s*(\w+)(.*?)\)', text, re.S):
            tokens = body.split()
            fields = dict(zip(tokens[::2], tokens[1::2]))
            if 'GIT_REPOSITORY' in fields:
                deps[name] = {'git': fields['GIT_REPOSITORY'], 'ref': fields['GIT_TAG']}
            elif 'URL' in fields and fields.get('URL_HASH', '').startswith('SHA256='):
                deps[name] = {'url': fields['URL'], 'sha256': fields['URL_HASH'][len('SHA256='):].lower()}
            else:
                raise SystemExit(f'{file}: {name} has neither a git pin nor a SHA-256 URL')
    return deps


def git(target, *command):
    result = subprocess.run(['git', *command], cwd=target, capture_output=True, text=True)
    if result.returncode:
        raise RuntimeError(f'git {" ".join(command)} exited {result.returncode}: {result.stderr.strip()}')


def fetch_git(dep, target):
    run = lambda *command: git(target, *command)
    target.mkdir(parents=True)
    run('init', '-q')
    run('fetch', '-q', '--depth', '1', dep['git'], dep['ref'])
    run('checkout', '-q', 'FETCH_HEAD')
    run('submodule', 'update', '-q', '--init', '--recursive', '--depth', '1')
    for meta in sorted(target.rglob('.git'), key=lambda path: len(path.parts), reverse=True):
        shutil.rmtree(meta) if meta.is_dir() else meta.unlink()


def fetch_url(dep, target):
    with urllib.request.urlopen(dep['url'], timeout=120) as response:
        data = response.read()
    digest = hashlib.sha256(data).hexdigest()
    if digest != dep['sha256']:
        raise RuntimeError(f'SHA-256 {digest}, expected {dep["sha256"]} ({len(data)} bytes)')
    with tempfile.TemporaryDirectory(dir=target.parent) as scratch:
        scratch = Path(scratch)
        if data[:2] == b'PK':
            with zipfile.ZipFile(io.BytesIO(data)) as archive:
                archive.extractall(scratch)
        else:
            with tarfile.open(fileobj=io.BytesIO(data)) as archive:
                try:
                    archive.extractall(scratch, filter='data')
                except TypeError:  # Python before 3.11.4
                    if any(member.name.startswith(('/', '..')) or '/../' in member.name for member in archive):
                        raise RuntimeError('unsafe archive member')
                    archive.extractall(scratch)
        entries = list(scratch.iterdir())
        # FetchContent drops a single top-level folder; do the same.
        source = entries[0] if len(entries) == 1 and entries[0].is_dir() else scratch
        shutil.move(str(source), target)


def fetch(root, dest):
    deps = declared(root)
    dest.mkdir(parents=True, exist_ok=True)
    for name, dep in deps.items():
        target = dest / name
        if target.exists():
            shutil.rmtree(target)
        source = dep.get('git') or dep['url']
        print(f'fetch {name} from {source}', flush=True)
        for attempt in range(1, 4):
            try:
                (fetch_git if 'git' in dep else fetch_url)(dep, target)
                break
            except Exception as error:  # report every failure with the dependency and its source
                print(f'fetch_deps: {name} ({source} {dep.get("ref", "")}) failed, attempt {attempt} of 3: '
                      f'{type(error).__name__}: {error}', file=sys.stderr, flush=True)
                if target.exists():
                    shutil.rmtree(target)
                if attempt == 3:
                    raise SystemExit(f'fetch_deps: could not fetch {name} from {source}')
    (dest / 'manifest.json').write_text(json.dumps(deps, indent=1, sort_keys=True) + '\n')


def mismatch(root, dest):
    try:
        fetched = json.loads((dest / 'manifest.json').read_text())
    except OSError:
        return 'no manifest.json'
    wanted = declared(root)
    if fetched != wanted:
        changed = sorted(name for name in set(fetched) | set(wanted) if fetched.get(name) != wanted.get(name))
        return 'changed: ' + ', '.join(changed)
    return None


def cmake_options(root, dest):
    problem = mismatch(root, dest)
    if problem:
        raise SystemExit(f'The prefetched dependencies in {dest} do not match the source ({problem}): rebuild the image')
    return ['-DFETCHCONTENT_FULLY_DISCONNECTED=ON'] + [
        f'-DFETCHCONTENT_SOURCE_DIR_{name.upper()}={dest / name}' for name in sorted(declared(root))]


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('action', choices=('fetch', 'check', 'list'))
    parser.add_argument('dest', type=Path, nargs='?')
    parser.add_argument('--root', type=Path, help='OpenShao checkout or a copy of its CMake files '
                        '(default: the checkout holding this script)')
    args = parser.parse_args()
    if args.root is None:
        here = Path(__file__).resolve()
        if len(here.parents) < 3 or not (here.parents[2] / 'CMakeLists.txt').is_file():
            parser.error(f'{here} is not inside a checkout\'s tools/release/: pass --root')
        args.root = here.parents[2]
    if args.action != 'list' and args.dest is None:
        parser.error(f'{args.action} needs DEST')
    if args.action == 'list':
        print(json.dumps(declared(args.root), indent=1, sort_keys=True))
    elif args.action == 'fetch':
        fetch(args.root, args.dest)
    else:
        problem = mismatch(args.root, args.dest)
        print(problem or 'dependencies match')
        sys.exit(1 if problem else 0)


if __name__ == '__main__':
    main()
