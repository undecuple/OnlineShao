"""Release notes extraction and local package checks, without a build."""
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
import unittest
import zipfile

TOOLS = Path(__file__).resolve().parents[1] / 'tools'


def load_path(path):
    spec = importlib.util.spec_from_file_location(path.stem, path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def load(name):
    return load_path(TOOLS / f'{name}.py')


release_notes = load('release_notes')
release_local = load('release_local')
package_release = load('package_release')


# fetch_deps reads the SDK's pins from the SDK checkout, which only a local or release build has (CI checks out this repo only).
SDK_PRESENT = (TOOLS.parent / 'third_party/XboxXBERecomp/cmake/XbeRecomp.cmake').is_file()

class ReleaseNotesTest(unittest.TestCase):
    def test_changelog_section_ends_at_next_version(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'CHANGELOG.md').write_text('# Changes\n\n## [0.7.0] - 2027-01-10\n\n- Online play.\n\n'
                                               '## 0.6.0\n\n- Photo Mode.\n')
            self.assertEqual(release_notes.notes_for('v0.7.0', root), '- Online play.')
            self.assertEqual(release_notes.notes_for('v0.6.0', root), '- Photo Mode.')
            self.assertIsNone(release_notes.notes_for('v0.6.1', root))
            self.assertIsNone(release_notes.notes_for('v0.7', root))

    def test_release_notes_page_wins(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            (root / 'docs/release-notes').mkdir(parents=True)
            (root / 'docs/release-notes/v0.7.0.md').write_text('Page notes.\n')
            (root / 'CHANGELOG.md').write_text('## 0.7.0\n\nChangelog notes.\n')
            self.assertEqual(release_notes.notes_for('v0.7.0', root), 'Page notes.')


class PackageCheckTest(unittest.TestCase):
    def make_packages(self, root, extra=None):
        (root / 'licenses').mkdir()
        (root / 'LICENSE').write_text('Project license.')
        (root / 'licenses/SDL.txt').write_text('Dependency license.')
        (root / 'resources').mkdir()
        (root / 'resources/readme.txt').write_text('Player instructions.')
        (root / 'recomplauncher.json').write_text('{"format": 1}')
        linux, windows = root / 'OpenShao', root / 'OpenShao.exe'
        linux.write_bytes(b'\x7fELF-test')
        windows.write_bytes(b'MZ-test')
        output = root / 'dist'
        package_release.linux_package(root, linux, output, '0.7.0')
        archive = package_release.portable_package(root, windows, output, '0.7.0')
        if extra:
            with zipfile.ZipFile(archive, 'a') as package:
                package.writestr(extra, b'data')
            package_release.checksum(output, archive)
        return output

    def test_expected_packages_pass(self):
        with tempfile.TemporaryDirectory() as folder:
            release_local.verify_packages(self.make_packages(Path(folder)), '0.7.0', ['linux', 'windows'])

    def test_game_file_in_package_fails(self):
        with tempfile.TemporaryDirectory() as folder:
            output = self.make_packages(Path(folder), extra='default.xbe')
            with self.assertRaises(SystemExit):
                release_local.verify_packages(output, '0.7.0', ['linux', 'windows'])

    def test_project_versions_agree(self):
        self.assertRegex(release_local.project_version(), r'^\d+\.\d+\.\d+-online\.\d+$')

    def test_linux_package_member_names(self):
        with tempfile.TemporaryDirectory() as folder:
            output = self.make_packages(Path(folder))
            with tarfile.open(output / 'OpenShao-0.7.0-Linux-x64.tar.gz') as archive:
                self.assertIn('OpenShao/OpenShao', archive.getnames())

    def test_packages_hold_the_manifest_next_to_the_executable(self):
        with tempfile.TemporaryDirectory() as folder:
            output = self.make_packages(Path(folder))
            with tarfile.open(output / 'OpenShao-0.7.0-Linux-x64.tar.gz') as archive:
                self.assertIn('OpenShao/recomplauncher.json', archive.getnames())
            with zipfile.ZipFile(output / 'OpenShao-0.7.0-Windows-x64.zip') as archive:
                self.assertIn('recomplauncher.json', archive.namelist())

    def test_the_repository_manifest_is_packaged(self):
        packaged = dict((name, source) for source, name in package_release.runtime_files(TOOLS.parent))
        self.assertEqual(packaged['recomplauncher.json'], TOOLS.parent / 'recomplauncher.json')
        self.assertTrue(packaged['recomplauncher.json'].is_file())


class RecompLauncherManifestTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = (TOOLS.parent / 'recomplauncher.json').read_text(encoding='utf-8')
        cls.manifest = json.loads(cls.text)

    def test_starts_with_the_schema_and_names_the_repository(self):
        self.assertEqual(next(iter(self.manifest)), '$schema')
        self.assertEqual(self.manifest['$schema'], 'https://recomplauncher.com/schema/recomplauncher.json')
        self.assertEqual(self.manifest['format'], 1)
        self.assertEqual(self.manifest['repo'], 'undecuple/OnlineShao')

    def test_one_game_input_checks_default_xbe(self):
        inputs = self.manifest['inputs']
        self.assertEqual([item['id'] for item in inputs], ['game'])
        game = inputs[0]
        self.assertEqual(game.get('role', 'game'), 'game')
        self.assertFalse(game.get('optional', False))
        self.assertEqual(game['check']['file'], 'default.xbe')
        self.assertNotIn('ids', game['check'], 'no ID that cannot be verified')
        self.assertNotIn('dumps', game)
        self.assertIn({'type': 'folder'}, game['formats'])
        self.assertTrue(game['label'].startswith('Your own Mortal Kombat: Shaolin Monks Xbox game folder'))

    def test_each_flag_and_its_value_are_one_argument(self):
        start = self.manifest['start']
        self.assertIn('OpenShao.exe', start['program'])
        self.assertIn('OpenShao', start['program'])
        self.assertIn('--game={input:game}', start['args'])
        for argument in start['args']:
            self.assertRegex(argument, r'^--[a-z-]+=.+$', 'a flag and its value in one argument')

    def test_writes_only_under_the_data_folder(self):
        self.assertEqual(self.manifest['saves'], ['{data}/saves'])
        places = [item['path'] for place in self.manifest['folders'].values() for item in place]
        places += [item['path'] for config in self.manifest['config'] for item in config['file']]
        self.assertEqual(sorted(places), ['{data}/logs', '{data}/settings.toml'])


class FetchDepsTest(unittest.TestCase):
    @unittest.skipUnless(SDK_PRESENT, "needs the SDK checkout in third_party/XboxXBERecomp (CI has none)")
    def test_runs_from_a_shallow_copy_with_root(self):
        """A build image may copy the script to a shallow path (two parents only): --root must be enough."""
        root = TOOLS.parent
        with tempfile.TemporaryDirectory() as folder:
            script = Path(folder) / 'x/fetch_deps.py'
            script.parent.mkdir()
            shutil.copy(TOOLS / 'release/fetch_deps.py', script)
            listed = subprocess.run([sys.executable, '-I', str(script), 'list', '--root', str(root)],
                                    capture_output=True, text=True)
            self.assertEqual(listed.returncode, 0, listed.stderr)
            self.assertIn('SDL3', json.loads(listed.stdout))
            missing = subprocess.run([sys.executable, '-I', str(script), 'list'], capture_output=True, text=True)
            self.assertNotEqual(missing.returncode, 0)
            self.assertIn('pass --root', missing.stderr)
            self.assertNotIn('Traceback', missing.stderr)

    @unittest.skipUnless(SDK_PRESENT, "needs the SDK checkout in third_party/XboxXBERecomp (CI has none)")
    def test_check_reports_a_changed_pin(self):
        fetch_deps = load_path(TOOLS / 'release/fetch_deps.py')
        with tempfile.TemporaryDirectory() as folder:
            dest = Path(folder)
            declared = fetch_deps.declared(TOOLS.parent)
            (dest / 'manifest.json').write_text(json.dumps(declared))
            self.assertIsNone(fetch_deps.mismatch(TOOLS.parent, dest))
            declared['SDL3']['ref'] = 'release-0.0.0'
            (dest / 'manifest.json').write_text(json.dumps(declared))
            self.assertIn('SDL3', fetch_deps.mismatch(TOOLS.parent, dest))


    def test_fetches_a_git_pin_from_a_shallow_copy(self):
        """Run the real fetch of a git-pinned dependency (a local repo), from a shallow path as in the build image."""
        with tempfile.TemporaryDirectory() as folder:
            folder = Path(folder)
            git = lambda cwd, *args: subprocess.run(['git', '-c', 'user.name=t', '-c', 'user.email=t@t', *args],
                                                    cwd=cwd, check=True, capture_output=True, text=True).stdout.strip()
            repo = folder / 'dep'
            repo.mkdir()
            git(repo, 'init', '-q')
            git(repo, 'config', 'uploadpack.allowAnySHA1InWant', 'true')
            (repo / 'dep.h').write_text('#define DEP 1\n')
            git(repo, 'add', 'dep.h')
            git(repo, 'commit', '-q', '-m', 'dep')
            sha = git(repo, 'rev-parse', 'HEAD')
            root = folder / 'root'
            (root / 'cmake').mkdir(parents=True)
            (root / 'third_party/XboxXBERecomp/cmake').mkdir(parents=True)
            (root / 'third_party/XboxXBERecomp/cmake/XbeRecomp.cmake').write_text('')
            (root / 'CMakeLists.txt').write_text(
                f'FetchContent_Declare(localdep GIT_REPOSITORY file://{repo} GIT_TAG {sha})\n')
            script = folder / 'x/fetch_deps.py'
            script.parent.mkdir()
            shutil.copy(TOOLS / 'release/fetch_deps.py', script)
            dest = folder / 'deps'
            done = subprocess.run([sys.executable, '-I', str(script), 'fetch', str(dest), '--root', str(root)],
                                  capture_output=True, text=True,
                                  env={'PATH': os.environ['PATH'], 'GIT_CONFIG_COUNT': '1',
                                       'GIT_CONFIG_KEY_0': 'protocol.file.allow', 'GIT_CONFIG_VALUE_0': 'always'})
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertNotIn('failed', done.stderr)
            self.assertEqual((dest / 'localdep/dep.h').read_text(), '#define DEP 1\n')
            self.assertFalse((dest / 'localdep/.git').exists(), 'the .git folder must be removed')
            self.assertIn('localdep', json.loads((dest / 'manifest.json').read_text()))


if __name__ == '__main__':
    unittest.main()
