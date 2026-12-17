# Releasing

Release packages are built on a machine that has your `default.xbe`. They are uploaded to a draft release from there.
GitHub Actions only creates the draft and its notes. It never builds.

## The game file rule

The build needs the original `default.xbe`. It never goes to GitHub.
Do not put it in a repository, an Actions secret, a cache, an artifact or a self-hosted runner.
Keep it outside the repository. `tools/release_local.py` mounts it read-only into the build container.
The packages hold only the executable, `readme.txt`, `recomplauncher.json` and `licenses/`. The script checks this before any upload.
`tools/check_no_game_files.py` runs in CI and fails when game files, disc images or packages are tracked.

## Versions

A release is the upstream OpenShao version plus `-online.<n>`, for example `0.6.0-online.1`. Its tag is `v0.6.0-online.1`.
Fork numbers never equal upstream numbers. The updater compares the suffix numerically.
Mods keep checking the upstream part, so a mod that needs `0.6.0` installs on `0.6.0-online.1`.
The release workflow marks `v<x.y.z>-online.<n>` as a normal release. Any other suffix becomes a prerelease, and the updater skips prereleases.

Keep these fields in step:

| File | Field |
| --- | --- |
| `CMakeLists.txt` | `project(OpenShao VERSION <x.y.z>)` and the `-online.<n>` in `OPENSHAO_VERSION` |
| `resources/app.rc` | `FILEVERSION` and `PRODUCTVERSION` `x,y,z,n`, and the `FileVersion` and `ProductVersion` strings |
| `src/mods/version.h` | `RecompVersion` |
| `tools/package_release.py` | Default value of `--version` |

`tools/release_local.py` refuses to build when they disagree.
The updater, the issue link and the project page use the repository in `src/project_repository.h`.
The script refuses to upload to any other repository.

## Requirements

- Podman, rootless
- The GitHub CLI, signed in with write access to the repository
- The SDK checkout from [Building](BUILDING.md#get-the-source)
- For the Windows check: Proton, Xvfb and the game folder

The container image is `tools/release/Containerfile`: Ubuntu 22.04 with LLVM 21 for Linux and llvm-mingw for Windows.
The Linux executable needs glibc 2.35 or newer. The Windows executable is built with llvm-mingw and links its C++ runtime statically.
A build container without network can use `tools/release/fetch_deps.py`. It prefetches the dependency sources, which `RELEASE_DEPS_DIR` then names.
On a shared machine, take that machine's build lock or booking before a build, and its GPU lock before the Proton check.

## Steps

1. Set every version field above.
2. Add the notes to `docs/release-notes/v<version>.md` or to a `## <version>` section in `CHANGELOG.md`.
3. Commit, then push the commit.
4. Create the tag and push it:

   ```sh
   git tag -a v<version> -m v<version>
   git push origin v<version>
   ```

   The `Release draft` workflow creates a draft release with those notes.

5. Build and test both packages from the tagged commit:

   ```sh
   python3 tools/release_local.py --xbe <path to default.xbe> --clean
   ```

   The packages and `checksums.txt` go to `dist/<version>/`.

6. Check the Windows package under Proton, without a visible window:

   ```sh
   python3 tools/release_local.py --proton-check --game <game folder>
   ```

   The check runs the game in background mode for 60 seconds, in a new prefix. It passes when the log reaches the opening movie.
   `--proton` names the Proton folder and `--proton-seconds` changes the time.

7. Start the Windows package once on screen and confirm that the game starts. The packages are not code signed.
8. Upload them to the draft:

   ```sh
   python3 tools/release_local.py --publish v<version>
   ```

   It checks the packages and `checksums.txt` again. It refuses a tag that does not match the version or the commit the packages were built from.
   The repository defaults to the `ONLINESHAO_REPO` variable, else the value in the script. `--repo` overrides both.

9. Open the draft on GitHub. Check the notes and the three assets.
10. Publish the draft.

`ONLINESHAO_XBE` can replace `--xbe` and `ONLINESHAO_GAME` can replace `--game`.
`--platform linux` or `--platform windows` builds one package for a check.
The Windows build reuses the Linux build's recompiler, so build Linux first.

## RecompLauncher

Players can install a release with RecompLauncher. `recomplauncher.json` at the top of the repository tells it how.
`tools/package_release.py` puts the file at the top of the Windows zip and the Linux tar.gz, next to the executable.
It asks for the game folder (or an `.iso`), checks that it holds `default.xbe` and starts `OpenShao.exe` (or `OpenShao` on Linux) with `--game=<path>`.
It names the saves, the logs and `settings.toml` under the data folder.
The file follows the schema at <https://recomplauncher.com/schema/recomplauncher.json>, and `tests/release_tooling_test.py` checks it.

RecompLauncher starts the game with these variables:

| Variable | What OpenShao does |
| --- | --- |
| `RECOMPLAUNCHER=1` | The updater and the launcher's update check are off: no check, no offer, no download. RecompLauncher brings the releases. |
| `RECOMPLAUNCHER_DATA` | An absolute folder becomes the data folder (settings, cache, logs, mods) and its `saves` subfolder holds the saves. An empty or relative value changes nothing. |

An explicit `--data-dir`, `--save-dir` or `--portable-saves` wins over `RECOMPLAUNCHER_DATA`.
Without `RECOMPLAUNCHER=1` nothing changes, and `RECOMPLAUNCHER_DATA` alone does nothing.
Every option that takes a value also works as `--option=value`, which is how the manifest passes the game.
