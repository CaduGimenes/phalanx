# Releasing

Releases are automated with [release-please](https://github.com/googleapis/release-please): it keeps a release pull request open,
and merging it publishes the release, packages included (`.github/workflows/release-please.yml`, `.github/workflows/release.yml`).
Nobody uploads files or writes the changelog by hand.

## What is never shipped

The game is copyrighted. A release, a CI artifact and the repository contain **nothing from the game and nothing generated from
it**: no `game/`, `game_disc/`, `analysis/` or `build/` folder, no `lifted.c` or other translated code, no generated tables
(`ktable.c`, `libstubs.c`, `xbe_id.h`), no `*.iso`, `*.xbe` or `*.xiso`. CI has no game disc, so it cannot build any of that; on top of
that `scripts/check_no_game_data.sh` fails the build if such a path is tracked by git or appears inside a release archive.

What a release contains:

| Asset | Contents |
| --- | --- |
| `Phalanx-<version>-linux-x86_64.AppImage` | The same files as the Linux `.tar.gz`, plus `AppRun` (starts `phalanx` next to it), `phalanx.desktop` and the icon, with `recomplauncher.json` at its root. RecompLauncher unpacks it and runs `AppRun` from a plain folder; `scripts/check_appimage.sh` checks it that way. Made by `scripts/package_appimage.sh` with appimagetool and the type 2 runtime, pinned by SHA-256 (`scripts/fetch_appimagetool.sh`). |
| `Phalanx-<version>-linux-x86_64.tar.gz` | `phalanx` (the runtime alone, `make build/stw-app`), `lib/libSDL3.so.0` (SDL 3, built from a pinned release; the program finds it through its `$ORIGIN/lib` run path), the translator (`tools/`), the runtime sources and data its first run compiles against (`runtime/`), the XbSymbolDatabase signatures (ODbL-1.0, with their licence), a capstone wheel, `licenses/` (SDL 3, glslang, SPIRV-Tools, SPIRV-Headers), `LICENSE`, `THIRD_PARTY.md`, `README.md`, `build_id.txt`, `VERSION`. glslang and SPIRV-Tools are linked into `phalanx` statically. Made by `scripts/build_linux_deps.sh` + `scripts/package_linux.sh`. |
| `Phalanx-<version>-windows-x86_64.zip` | **Experimental.** `phalanx.exe` (the runtime alone), the MSYS2 CLANG64 DLLs it loads (SDL 3, glslang, SPIRV-Tools, libc++, ...) with their licences in `licenses/`, `stw.lib` (the import library of `phalanx.exe` that the game DLL built on first run links against), `tools/`, `runtime/`, the signatures, a capstone wheel (`win_amd64`), `LICENSE`, `THIRD_PARTY.md`, `README.md`, `build_id.txt`, `VERSION`. Made by `scripts/package_windows.sh`. |
| `SHA256SUMS` | SHA-256 of every asset, by file name |

### Asset names and layout (the launcher's updater depends on them)

The launcher's self-updater (`runtime/update.c`) finds and unpacks the assets by name, so these rules are fixed:

* Every package is named `Phalanx-<version>-<os>-<arch>.<ext>`: `Phalanx-<version>-linux-x86_64.tar.gz`,
  `Phalanx-<version>-linux-x86_64.AppImage`, `Phalanx-<version>-windows-x86_64.zip` (RecompLauncher picks the file for each system
  by these words too). The updater uses the `.tar.gz` and the `.zip`; `<version>` is the full
  version including any pre-release suffix (`2.0.0-alpha.1`).
* Each archive (`.tar.gz`, `.zip`) holds exactly one top-level folder with the archive's name minus the extension
  (`Phalanx-2.0.0-alpha.1-windows-x86_64/`), and the program at its root (`phalanx`, `phalanx.exe`).
* Each package has a `VERSION` file at its root holding that full version.
* `SHA256SUMS` lists every asset by that exact file name.

The release workflow checks the first, second and fourth rule before publishing (exactly the expected asset names, one top-level
folder each); the package scripts write `VERSION`.

On first run the program asks for the user's own disc and translates and compiles the game on their machine
([BUILDING.md](BUILDING.md#the-app-what-the-release-contains-and-how-it-works)).

The Windows package is experimental: the Windows port of the runtime is not finished, and CI builds it as a non-blocking job. A
release, however, requires it (a release never silently lacks an asset): if the Windows build is broken, fix it or hold the release.
There is no macOS build. The online relay server (`server/`)
is tested by CI but not released until the game can use it ([ONLINE.md](ONLINE.md)).

## Versions and tags

* [Semantic Versioning](https://semver.org): `MAJOR.MINOR.PATCH`. The tag is the version with a `v`: `v2.1.0`. release-please picks
  the next version from the commits since the last release (see below) and writes it to `VERSION` and `CHANGELOG.md`.
* RecompLauncher installs only full releases. A tag with a suffix (`v2.1.0-rc.1`) is a **pre-release**: marked as such, never
  "Latest", and offered in RecompLauncher only as a beta its maintainers open on request.
* Tags `v1.0.0` to `v1.0.2` come from the upstream macOS project. Phalanx starts at `2.0.0`.

## Commit messages

Commits on `main` follow [Conventional Commits](https://www.conventionalcommits.org), because release-please reads them:

| Prefix | Meaning | Next version | In the changelog |
| --- | --- | --- | --- |
| `feat:` | something players or developers can use | minor (`2.1.0`) | Features |
| `fix:` | a bug fix | patch (`2.0.1`) | Fixes |
| `perf:` | faster, same behaviour | patch | Performance |
| `docs:`, `ci:`, `build:`, `chore:`, `refactor:`, `test:` | no change for players | none on their own | hidden |
| `feat!:` or a `BREAKING CHANGE:` footer | breaks saves, settings or how the game is set up | major (`3.0.0`) | Breaking changes |

A `Release-As: 2.3.0` footer in a commit forces that version for the next release. The first release, `v2.0.0`, was set that way.

## Cutting a release

1. Merge pull requests into `main` as usual. After each merge, *Release Please* updates its release pull request
   ("chore(main): release 2.1.0"): the new `VERSION` and the `CHANGELOG.md` entry. Its CI is started by the same workflow (a pull
   request made by a workflow starts no workflows by itself).
2. When you want a release, merge the release pull request. That is the only manual step.
3. *Release Please* then creates the tag and a draft release with the changelog, and calls the *Release* workflow, which:
   1. checks the tag format, that it matches `VERSION` and that the commit is on `main`;
   2. checks that git tracks nothing derived from the game;
   3. builds the Linux runtime on Ubuntu 24.04 with SDL 3 and glslang built from pinned sources (`scripts/build_linux_deps.sh`), runs
      the shader check, packages it with SDL 3 inside as a `.tar.gz` and an AppImage, checks that the package loads on Ubuntu, Debian,
      Fedora and Arch (`scripts/check_linux_package.sh`) and that the AppImage runs unpacked (`scripts/check_appimage.sh`); in parallel
      it builds and packages the Windows runtime in MSYS2 CLANG64 (`scripts/package_windows.sh`);
   4. checks the asset names and layout, checks every package for game data again, writes `SHA256SUMS`;
   5. creates a [build provenance attestation](https://docs.github.com/actions/security-for-github-actions/using-artifact-attestations)
      for every asset (signed through Sigstore with the workflow's identity);
   6. attaches the packages to the draft, puts `.github/release-notes-header.md` above the changelog and **publishes** it. Players
      never see a release without its packages.
4. RecompLauncher picks the release up on its next check (the `recomplauncher.json` inside the packages).

A dry run: *Actions > Release > Run workflow* on `main` builds, checks and checksums everything and attaches the packages to the run
as artifacts, but publishes nothing. Pushing a version tag by hand still works: the *Release* workflow then creates and publishes the
release itself, with notes GitHub generates.

If a release is broken, publish a new patch version rather than moving a tag: people may already have downloaded the old one, and
moving tags breaks the checksums and attestations they verified.

## Verifying a download

```sh
sha256sum -c SHA256SUMS --ignore-missing
gh attestation verify Phalanx-2.0.0-linux-x86_64.AppImage --repo CaduGimenes/phalanx
gh attestation verify Phalanx-2.0.0-linux-x86_64.tar.gz --repo CaduGimenes/phalanx
gh attestation verify Phalanx-2.0.0-windows-x86_64.zip --repo CaduGimenes/phalanx
```

The attestation proves the file was built by this repository's release workflow from the tagged commit, not uploaded by hand.

## CI

`.github/workflows/ci.yml` runs on every push to `main` and every pull request:

| Job | What it checks |
| --- | --- |
| No game data, scripts and tools | `scripts/check_no_game_data.sh --tracked`; the Python tools compile; the shell scripts parse |
| Linux (x86_64, portable package) | on Ubuntu 24.04: `scripts/build_linux_deps.sh` (SDL 3 and glslang from pinned sources, cached by version), `make build/stw-app`, `make check-shaders`, `scripts/package_linux.sh` and `scripts/package_appimage.sh`, `scripts/check_linux_package.sh` on the runner and in Debian, Fedora and Arch containers, `scripts/check_appimage.sh`; the packages are kept 7 days as a run artifact |
| Windows (x86_64, experimental) | MSYS2 CLANG64: `make build/stw-app`, `make check-shaders`, `scripts/package_windows.sh`; the zip is kept 7 days; allowed to fail until the Windows port works |
| Relay server (Go) | `gofmt`, `go vet`, `go test -race` in `server/` |

Third-party actions are pinned to full commit SHAs, and Dependabot (`.github/dependabot.yml`) opens weekly pull requests to update
them and the relay server's Go dependencies. Dependabot does not see the source pins: SDL 3 and glslang/SPIRV-Tools
(`scripts/build_linux_deps.sh`), Dear ImGui (`scripts/fetch_imgui.sh`) and XbSymbolDatabase (`scripts/fetch_oovpa.sh`) are updated by
hand. The Windows job takes MSYS2's current packages (not pinned: MSYS2 is a rolling distribution). Every workflow starts with read-only permissions; only the publishing job can write.

## Recommended repository settings

These are settings in GitHub, not files, so they are not changed by the workflows:

* A tag ruleset for `v*` so only maintainers can create tags, and nobody can update or delete them.
* A ruleset on `main` ("Protect main"): changes only through pull requests, no force-push or deletion, and the CI jobs must pass.
* *Settings > Actions > General*: workflow permissions "Read repository contents" (the workflows ask for more where they need it).
* Optionally, [immutable releases](https://docs.github.com/code-security/supply-chain-security/understanding-your-software-supply-chain/immutable-releases),
  so published assets cannot be replaced.
