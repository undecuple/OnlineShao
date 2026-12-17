"""Build the Linux and Windows release packages on this machine, in a container, and optionally upload them.

The original default.xbe never leaves this machine: it is mounted read-only into the build container, and only the
packages (executable, readme.txt, recomplauncher.json, licenses/) and checksums.txt are uploaded. GitHub Actions only publishes.

  python3 tools/release_local.py --xbe PATH                 # build and test both platforms into dist/<version>/
  python3 tools/release_local.py --publish vX.Y.Z            # upload dist/<version> to the existing draft release

See docs/RELEASING.md.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tarfile
import time
import zipfile

ROOT = Path(__file__).resolve().parents[1]
# The fork's GitHub repository; ONLINESHAO_REPO or --repo overrides it.
DEFAULT_REPO = os.environ.get('ONLINESHAO_REPO', 'undecuple/OnlineShao')
IMAGE = 'localhost/onlineshao-release'
CONTAINERFILE = ROOT / 'tools/release/Containerfile'
XBE_SHA256 = '48240902bf4a04eb89376217c529531032d3370749bcce91a194878cc49db74a'
SDK = 'third_party/XboxXBERecomp'
# Ubuntu 22.04; the container's glibc, so newer symbols would mean a broken build environment.
GLIBC_FLOOR = (2, 35)
BUILD = 'build/release-local'
# DLLs every supported Windows 10 or 11 PC has; anything else would have to ship beside the executable.
WINDOWS_SYSTEM_DLLS = {
    'advapi32', 'bcrypt', 'comctl32', 'comdlg32', 'crypt32', 'd3d12', 'd3dcompiler_47', 'dbghelp', 'dwmapi', 'dxgi',
    'gdi32', 'hid', 'imm32', 'kernel32', 'ole32', 'oleaut32', 'setupapi', 'shell32', 'shlwapi', 'user32', 'userenv',
    'uxtheme', 'version', 'windowscodecs', 'winhttp', 'winmm', 'ws2_32', 'xaudio2_9', 'xinput1_4', 'dinput8',
    'cfgmgr32', 'ntdll', 'normaliz', 'iphlpapi', 'wininet', 'secur32', 'psapi', 'powrprof', 'mf', 'mfplat',
    'mfreadwrite', 'mfuuid', 'propsys', 'gameinput'}
PACKAGE_MEMBERS = re.compile(r'^(OpenShao/)?(OpenShao(\.exe)?|readme\.txt|recomplauncher\.json|licenses/[^/]+\.(txt|md))$')


def run(command, **kwargs):
    print('+ ' + ' '.join(str(part) for part in command), flush=True)
    subprocess.run([str(part) for part in command], check=True, **kwargs)


def sha256(path):
    digest = hashlib.sha256()
    with open(path, 'rb') as file:
        for block in iter(lambda: file.read(1 << 20), b''):
            digest.update(block)
    return digest.hexdigest()


def project_version():
    """The release version (upstream version plus "-online.N"), after checking every version field against it."""
    cmake = (ROOT / 'CMakeLists.txt').read_text()
    core = re.search(r'project\(OpenShao VERSION (\d+\.\d+\.\d+)', cmake)[1]
    suffix = re.search(r'set\(OPENSHAO_VERSION "\$\{PROJECT_VERSION\}(-online\.(\d+))"\)', cmake)
    if not suffix:
        raise SystemExit('CMakeLists.txt must set OPENSHAO_VERSION to "${PROJECT_VERSION}-online.N"')
    version, build = core + suffix[1], suffix[2]
    rc = (ROOT / 'resources/app.rc').read_text()
    checks = {
        'tools/package_release.py': re.search(r"'--version', default='([^']+)'",
                                              (ROOT / 'tools/package_release.py').read_text())[1],
        'src/mods/version.h': re.search(r'RecompVersion = "([^"]+)"', (ROOT / 'src/mods/version.h').read_text())[1],
        'resources/app.rc FileVersion': re.search(r'"FileVersion", "([^"\\]+)', rc)[1],
        'resources/app.rc ProductVersion': re.search(r'"ProductVersion", "([^"\\]+)', rc)[1],
        'resources/app.rc FILEVERSION': '{}.{}.{}-online.{}'.format(*re.search(r'FILEVERSION (\d+),(\d+),(\d+),(\d+)', rc).groups()),
        'resources/app.rc PRODUCTVERSION': '{}.{}.{}-online.{}'.format(*re.search(r'PRODUCTVERSION (\d+),(\d+),(\d+),(\d+)', rc).groups()),
    }
    wrong = [f'{name} is {value}' for name, value in checks.items() if value != version]
    if wrong:
        raise SystemExit(f'Version fields disagree with CMakeLists.txt ({version}, build {build}): ' + '; '.join(wrong))
    return version


def check_inputs(xbe):
    xbe = xbe.resolve(strict=True)
    if xbe.is_relative_to(ROOT):
        raise SystemExit('Keep default.xbe outside the repository')
    if sha256(xbe) != XBE_SHA256:
        raise SystemExit('default.xbe is not the supported USA/Europe release')
    if not (ROOT / SDK / 'cmake/XbeRecomp.cmake').is_file():
        raise SystemExit(f'Clone the SDK into {SDK} first (docs/BUILDING.md)')
    return xbe


def check_repository(repo):
    """The updater installs releases from the repository compiled in; uploads must go to the same one."""
    compiled = re.search(r'#define OPENSHAO_REPOSITORY "([^"]+)"', (ROOT / 'src/project_repository.h').read_text())[1]
    if compiled != repo:
        raise SystemExit(f'src/project_repository.h names {compiled}, but the release goes to {repo}')


def ensure_image(rebuild):
    tag = f'{IMAGE}:{hashlib.sha256(CONTAINERFILE.read_bytes()).hexdigest()[:12]}'
    exists = subprocess.run(['podman', 'image', 'exists', tag]).returncode == 0
    if rebuild or not exists:
        run(['nice', '-n', '19', 'podman', 'build', '--pull=missing', '-t', tag, '-f', CONTAINERFILE,
             CONTAINERFILE.parent])
    return tag


def in_container(image, xbe, args):
    """Run this script's --inside steps in the build container, with the worktree at /src and the game read-only."""
    command = ['podman', 'run', '--rm', '--userns=keep-id', '--security-opt', 'label=disable',
               '-v', f'{ROOT}:/src', '-v', f'{xbe}:/input/default.xbe:ro', '-w', '/src', image,
               'nice', '-n', '19', 'python3', 'tools/release_local.py', '--xbe', '/input/default.xbe'] + args
    run(command)


# ---- steps inside the container (this machine's podman, or another build container) ----
# RELEASE_BUILD_DIR and RELEASE_OUTPUT relocate the build tree and the packages; RELEASE_DEPS_DIR names prefetched
# dependency sources (tools/release/fetch_deps.py) for a container without network.

def inside_dirs(version):
    build = Path(os.environ.get('RELEASE_BUILD_DIR') or ROOT / BUILD)
    output = Path(os.environ.get('RELEASE_OUTPUT') or ROOT / 'dist' / version)
    return build, output


def common_cmake_options(build, xbe):
    options = ['-S', ROOT, '-B', build, '-G', 'Ninja', f'-DOPENSHAO_RECOMP_SDK={ROOT / SDK}',
               f'-DOPENSHAO_GAME_XBE={xbe}', '-DCMAKE_BUILD_TYPE=Release',
               '-DCMAKE_CXX_FLAGS_RELEASE=-O1', '-DCMAKE_C_FLAGS_RELEASE=-O1', '-DOPENSHAO_GENERATED_OPT=-O1',
               f'-DPython3_EXECUTABLE={sys.executable}']
    deps = os.environ.get('RELEASE_DEPS_DIR')
    if deps:
        sys.path.insert(0, str(ROOT / 'tools/release'))
        import fetch_deps
        options += fetch_deps.cmake_options(ROOT, Path(deps))
    if shutil.which('ccache') and os.environ.get('CCACHE_DIR'):
        options += ['-DCMAKE_C_COMPILER_LAUNCHER=ccache', '-DCMAKE_CXX_COMPILER_LAUNCHER=ccache']
    return options


def glibc_requirement(exe):
    symbols = subprocess.run(['llvm-objdump', '-T', str(exe)], capture_output=True, text=True, check=True).stdout
    versions = {tuple(int(part) for part in match.split('.')) for match in re.findall(r'GLIBC_(\d+(?:\.\d+)+)', symbols)}
    return max(versions)


def windows_imports(exe):
    headers = subprocess.run(['llvm-objdump', '-p', str(exe)], capture_output=True, text=True, check=True).stdout
    return sorted({name.lower().removesuffix('.dll') for name in re.findall(r'DLL Name: (\S+)', headers)})


def inside_linux(args, version):
    root_build, output = inside_dirs(version)
    build = root_build / 'linux'
    env = dict(os.environ, CXXFLAGS='-include unistd.h')  # the pinned SDK's kernel/memory.cpp lacks it on Linux
    if not (build / 'CMakeCache.txt').exists():
        run(['cmake', *common_cmake_options(build, args.xbe), '-DCMAKE_C_COMPILER=clang',
             '-DCMAKE_CXX_COMPILER=clang++'], env=env)
    run(['cmake', '--build', build, '--parallel', str(args.jobs)], env=env)
    if args.test:
        run(['xvfb-run', '-a', 'ctest', '--test-dir', build, '--output-on-failure', '--parallel', str(args.jobs)])
    exe = build / 'OpenShao'
    floor = glibc_requirement(exe)
    print(f'Linux executable needs glibc {".".join(map(str, floor))} or newer', flush=True)
    if floor > GLIBC_FLOOR:
        raise SystemExit(f'glibc floor above {".".join(map(str, GLIBC_FLOOR))}: the build ran outside the container?')
    sys.path.insert(0, str(ROOT / 'tools'))
    import package_release
    print(package_release.linux_package(ROOT, exe, output, version), flush=True)


def inside_windows(args, version):
    root_build, output = inside_dirs(version)
    build = root_build / 'windows'
    host_tools = root_build / 'linux/compiler'
    if not (host_tools / 'xbe_recomp').is_file():
        raise SystemExit('Build Linux first: the Windows build runs its xbe_recomp')
    env = dict(os.environ, HOST_TOOLS_DIR=str(host_tools))
    if not (build / 'CMakeCache.txt').exists():
        run(['cmake', *common_cmake_options(build, args.xbe),
             f'-DCMAKE_TOOLCHAIN_FILE={ROOT / "tools/release/llvm-mingw.cmake"}',
             f'-DCMAKE_CROSSCOMPILING_EMULATOR={ROOT / "tools/release/host_tool.sh"}',
             '-DOPENSHAO_SHADOW_DIAGNOSTICS=OFF'], env=env)
    # The unit tests run on the Linux build; the Windows release target alone is built here.
    run(['cmake', '--build', build, '--parallel', str(args.jobs), '--target', 'OpenShao'], env=env)
    exe = build / 'OpenShao.exe'
    imports = windows_imports(exe)
    print('Windows executable imports: ' + ', '.join(imports), flush=True)
    extra = [name for name in imports if name not in WINDOWS_SYSTEM_DLLS and not name.startswith('api-ms-win-')]
    if extra:
        raise SystemExit('The executable needs DLLs the package does not ship: ' + ', '.join(extra))
    sys.path.insert(0, str(ROOT / 'tools'))
    import package_release
    print(package_release.portable_package(ROOT, exe, output, version), flush=True)


# ---- headless Proton check of the Windows package ----

OPENING_MOVIE = re.compile(r'open guest file game:FRONT/MOVIES/OPENING\.SFD', re.I)
FIRST_MOVIE = re.compile(r'open guest file game:FRONT/MOVIES/MIDWAY\.SFD', re.I)


def wine_path(path):
    return 'Z:' + str(path).replace('/', '\\')


def proton_check(version, game, proton, seconds):
    """Run the packaged Windows executable under Proton on a hidden Xvfb display for SECONDS, in a fresh prefix,
    and pass when its log reaches the opening movie. Run it under the machine's GPU lock."""
    package = ROOT / 'dist' / version / f'OpenShao-{version}-Windows-x64.zip'
    proton_script = Path(proton) / 'proton'
    for needed, what in ((package, 'the Windows package (build it first)'), (proton_script, 'Proton'),
                         (Path(game) / 'default.xbe', 'the game folder')):
        if not Path(needed).exists():
            raise SystemExit(f'Proton check: {what} is missing: {needed}')
    xvfb = shutil.which('Xvfb')
    if not xvfb:
        raise SystemExit('Proton check: Xvfb is not on PATH (on NixOS: nix shell nixpkgs#xorg.xorgserver)')
    run_dir = ROOT / BUILD / 'proton' / time.strftime('%Y%m%d-%H%M%S')
    for folder in ('app', 'compat', 'steam', 'data', 'save'):
        (run_dir / folder).mkdir(parents=True)
    with zipfile.ZipFile(package) as archive:
        archive.extractall(run_dir / 'app')
    read_fd, write_fd = os.pipe()
    display = subprocess.Popen([xvfb, '-displayfd', str(write_fd), '-screen', '0', '1280x720x24', '-nolisten', 'tcp'],
                               pass_fds=(write_fd,), stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.close(write_fd)
    number = os.read(read_fd, 16).decode().strip()
    os.close(read_fd)
    env = dict(os.environ, DISPLAY=f':{number}', STEAM_COMPAT_DATA_PATH=str(run_dir / 'compat'),
               STEAM_COMPAT_CLIENT_INSTALL_PATH=str(run_dir / 'steam'), PROTON_LOG='1', PROTON_LOG_DIR=str(run_dir),
               WINEDLLOVERRIDES='winepulse.drv,winealsa.drv,wineoss.drv=d')
    env.pop('WAYLAND_DISPLAY', None)
    # cmd's redirect captures the program's output; Proton does not pass a GUI program's stdout through.
    line = (f'OpenShao.exe --no-launcher --background --timeout {seconds} --game "{wine_path(game)}" '
            f'--data-dir "{wine_path(run_dir / "data")}" --save-dir "{wine_path(run_dir / "save")}" '
            f'> app_stdout.txt 2>&1')
    command = [str(proton_script), 'run', 'cmd', '/c', line]
    if shutil.which('steam-run'):
        command.insert(0, 'steam-run')
    print(f'Proton check in {run_dir} on display :{number}, {seconds} s', flush=True)
    try:
        with open(run_dir / 'proton.log', 'wb') as log:
            process = subprocess.Popen(command, cwd=run_dir / 'app', env=env, stdout=log, stderr=subprocess.STDOUT,
                                       start_new_session=True)
            try:
                process.wait(timeout=seconds + 30)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, 15)
                process.wait(timeout=15)
    finally:
        wineserver = Path(proton) / 'files/bin/wineserver'
        if wineserver.exists():
            subprocess.run([str(wineserver), '-k'], env=dict(env, WINEPREFIX=str(run_dir / 'compat/pfx')),
                           stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        display.terminate()
    logs = [run_dir / 'app/app_stdout.txt', *sorted((run_dir / 'data').rglob('*.log'))]
    text = '\n'.join(path.read_text(errors='replace') for path in logs if path.is_file())
    reached = 'opening movie' if OPENING_MOVIE.search(text) else 'first movie' if FIRST_MOVIE.search(text) else 'no movie'
    print(f'Proton check: the log reached {reached} ({sum(path.is_file() for path in logs)} log files)', flush=True)
    if reached != 'opening movie':
        raise SystemExit(f'Proton check failed: see {run_dir}')
    print('Proton check passed. The PM still runs one on-screen check before publishing.', flush=True)


# ---- host steps ----

def verify_packages(output, version, platforms):
    expected = {'checksums.txt'}
    if 'linux' in platforms:
        expected.add(f'OpenShao-{version}-Linux-x64.tar.gz')
    if 'windows' in platforms:
        expected.add(f'OpenShao-{version}-Windows-x64.zip')
    present = {path.name for path in output.iterdir()}
    if present != expected:
        raise SystemExit(f'{output} holds {sorted(present)}, expected {sorted(expected)}')
    sums = dict(reversed(line.split('  ', 1)) for line in (output / 'checksums.txt').read_text().splitlines())
    for name in sorted(expected - {'checksums.txt'}):
        package = output / name
        if sums.get(name) != sha256(package):
            raise SystemExit(f'checksums.txt does not match {name}')
        if name.endswith('.zip'):
            with zipfile.ZipFile(package) as archive:
                members = [(info.filename, info.file_size) for info in archive.infolist()]
        else:
            with tarfile.open(package) as archive:
                members = [(info.name, info.size) for info in archive.getmembers()]
        bad = [member for member, _ in members if not PACKAGE_MEMBERS.match(member)]
        if bad:
            raise SystemExit(f'{name} holds unexpected files: {bad}')
        print(f'{name}: {package.stat().st_size} bytes, {len(members)} files', flush=True)
    print((output / 'checksums.txt').read_text(), end='', flush=True)


def source_state():
    commit = subprocess.run(['git', '-C', str(ROOT), 'rev-parse', 'HEAD'], capture_output=True, text=True,
                            check=True).stdout.strip()
    dirty = subprocess.run(['git', '-C', str(ROOT), 'status', '--porcelain', '--untracked-files=no'],
                           capture_output=True, text=True, check=True).stdout.strip()
    return commit + (' dirty' if dirty else '')


def publish(tag, version, output, repo):
    if tag != f'v{version}':
        raise SystemExit(f'Tag {tag} does not match the built version {version}')
    record = ROOT / BUILD / 'source.txt'
    built = record.read_text().strip() if record.exists() else 'unknown'
    tagged = subprocess.run(['git', '-C', str(ROOT), 'rev-parse', f'{tag}^{{commit}}'], capture_output=True,
                            text=True).stdout.strip()
    if not tagged or built != tagged:
        raise SystemExit(f'The packages were built from {built}, not from {tag} ({tagged or "no such local tag"})')
    view = subprocess.run(['gh', 'release', 'view', tag, '--repo', repo, '--json', 'isDraft', '--jq', '.isDraft'],
                          capture_output=True, text=True)
    if view.returncode or view.stdout.strip() != 'true':
        raise SystemExit(f'{repo} has no draft release {tag}: push the tag and wait for the release workflow')
    files = sorted(output.iterdir())
    run(['gh', 'release', 'upload', tag, *files, '--repo', repo, '--clobber'])
    print(f'Uploaded to the draft {tag}. Review it on GitHub, then publish it (docs/RELEASING.md).', flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    parser.add_argument('--xbe', type=Path, default=os.environ.get('ONLINESHAO_XBE'),
                        help='original default.xbe outside the repository (default: $ONLINESHAO_XBE)')
    parser.add_argument('--platform', choices=('all', 'linux', 'windows'), default='all')
    parser.add_argument('--jobs', type=int, default=4)
    parser.add_argument('--no-test', dest='test', action='store_false', help='skip CTest on the Linux build')
    parser.add_argument('--clean', action='store_true', help=f'remove {BUILD} and dist/<version> first')
    parser.add_argument('--rebuild-image', action='store_true')
    parser.add_argument('--publish', metavar='TAG', help='upload the built dist/<version> to this existing draft release; builds nothing')
    parser.add_argument('--repo', default=DEFAULT_REPO, help=f'GitHub repository (default: {DEFAULT_REPO})')
    parser.add_argument('--inside', choices=('linux', 'windows'), help=argparse.SUPPRESS)
    parser.add_argument('--proton-check', action='store_true',
                        help='run the built Windows package under Proton on a hidden display (needs the GPU lock)')
    parser.add_argument('--game', type=Path, default=os.environ.get('ONLINESHAO_GAME'),
                        help='game folder holding default.xbe, for --proton-check (default: $ONLINESHAO_GAME)')
    parser.add_argument('--proton', default=os.environ.get('PROTON_DIR', str(
        Path.home() / '.local/share/Steam/compatibilitytools.d/Proton-GE Latest')), help='Proton folder')
    parser.add_argument('--proton-seconds', type=int, default=60)
    args = parser.parse_args()
    if args.proton_check:
        if not args.game:
            parser.error('--proton-check needs --game or ONLINESHAO_GAME')
        proton_check(project_version(), args.game.resolve(), args.proton, args.proton_seconds)
        return
    if not args.xbe and not args.publish:
        parser.error('pass --xbe or set ONLINESHAO_XBE')
    version = project_version()
    output = ROOT / 'dist' / version
    if args.inside:
        (inside_linux if args.inside == 'linux' else inside_windows)(args, version)
        return
    platforms = ['linux', 'windows'] if args.platform == 'all' else [args.platform]
    if args.publish:
        check_repository(args.repo)
        # Upload only: the packages were built and tested by an earlier run.
        verify_packages(output, version, ['linux', 'windows'])
        publish(args.publish, version, output, args.repo)
        return
    check_repository(args.repo)
    xbe = check_inputs(args.xbe)
    if args.clean:
        shutil.rmtree(ROOT / BUILD, ignore_errors=True)
        shutil.rmtree(output, ignore_errors=True)
    image = ensure_image(args.rebuild_image)
    output.mkdir(parents=True, exist_ok=True)
    (ROOT / BUILD).mkdir(parents=True, exist_ok=True)
    (ROOT / BUILD / 'source.txt').write_text(source_state() + '\n')
    for platform in platforms:
        options = ['--inside', platform, '--jobs', str(args.jobs)] + ([] if args.test else ['--no-test'])
        in_container(image, xbe, options)
    verify_packages(output, version, platforms)


if __name__ == '__main__':
    main()
