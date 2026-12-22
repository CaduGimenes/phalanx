# Releasing

Releases are built and published by GitHub Actions (`.github/workflows/release.yml`) when a version tag is pushed. Nobody uploads
files by hand.

## What is never shipped

The game is copyrighted. A release, a CI artifact and the repository contain **nothing from the game and nothing generated from
it**: no `game/`, `game_disc/`, `analysis/` or `build/` folder, no `lifted.c` or other translated code, no generated tables
(`ktable.c`, `libstubs.c`, `xbe_id.h`), no `*.iso`, `*.xbe` or `*.xiso`. CI has no game disc, so it cannot build any of that; on top of
that `scripts/check_no_game_data.sh` fails the build if such a path is tracked by git or appears inside a release archive.

What a release contains:

| Asset | Contents |
| --- | --- |
| `Phalanx-<version>-linux-x86_64.tar.gz` | `phalanx` (the runtime alone, `make build/stw-app`), the translator (`tools/`), the runtime sources and data its first run compiles against (`runtime/`), the XbSymbolDatabase signatures (ODbL-1.0, with their licence), a capstone wheel, `LICENSE`, `THIRD_PARTY.md`, `README.md`, `build_id.txt`, `VERSION`. Made by `scripts/package_linux.sh`. |
| `SHA256SUMS` | SHA-256 of every asset |

On first run the program asks for the user's own disc and translates and compiles the game on their machine
([BUILDING.md](BUILDING.md#the-app-what-the-release-contains-and-how-it-works)).

macOS and Windows packages are not released yet: CI builds macOS as an experimental, non-blocking job, and the Windows port is not
finished. `scripts/make_app.sh` (the macOS `.app`/`.dmg`) is kept for when the macOS build works. The online relay server (`server/`)
is tested by CI but not released until the game can use it ([ONLINE.md](ONLINE.md)).

## Versions and tags

* [Semantic Versioning](https://semver.org): `MAJOR.MINOR.PATCH`. The tag is the version with a `v`: `v1.1.0`.
* A tag with a suffix is a **pre-release**: `v1.1.0-alpha.1`, `v1.1.0-beta.2`, `v1.1.0-rc.1`. It is marked as a pre-release and never
  becomes "Latest".
* The `VERSION` file holds the version being released without the suffix (`1.1.0` for both `v1.1.0-rc.1` and `v1.1.0`). The release
  fails if the tag and `VERSION` disagree, or if the tagged commit is not on `main`.
* Tags `v1.0.0` to `v1.0.2` come from the upstream macOS project. Phalanx starts at `2.0.0`; the first release is `v2.0.0-alpha.1`.

## Cutting a release

1. Make sure CI is green on `main`.
2. Bump `VERSION` if needed (e.g. `2.1.0`), commit and push it to `main`.
3. Optional dry run: *Actions > Release > Run workflow* on `main`. It builds, checks and checksums everything and attaches the
   packages to the run as artifacts, but publishes nothing.
4. Tag the commit and push the tag (an annotated tag; signed with `-s` if you have a signing key):

   ```sh
   git tag -a v2.0.0-alpha.1 -m "Phalanx 2.0.0-alpha.1"
   git push origin v2.0.0-alpha.1
   ```

5. The *Release* workflow then:
   1. checks the tag format, that it matches `VERSION` and that the commit is on `main`;
   2. checks that git tracks nothing derived from the game;
   3. builds the Linux runtime in Debian trixie (the same environment as `docker/Dockerfile`), runs the shader check and packages it;
   4. checks every archive for game data again, writes `SHA256SUMS`;
   5. creates a [build provenance attestation](https://docs.github.com/actions/security-for-github-actions/using-artifact-attestations)
      for every asset (signed through Sigstore with the workflow's identity);
   6. creates the GitHub Release, **as a draft**, with `.github/release-notes-header.md` followed by notes GitHub generates from the commits and pull
      requests since the previous tag (grouped by label, `.github/release.yml`; label a PR `skip-changelog` to leave it out).
6. Review the draft on the Releases page, edit the notes if needed and press *Publish release*. Nobody sees it before that.

If a release is broken, publish a new patch version rather than moving a tag: people may already have downloaded the old one, and
moving tags breaks the checksums and attestations they verified.

## Verifying a download

```sh
sha256sum -c SHA256SUMS --ignore-missing
gh attestation verify Phalanx-2.0.0-alpha.1-linux-x86_64.tar.gz --repo CaduGimenes/phalanx
```

The attestation proves the file was built by this repository's release workflow from the tagged commit, not uploaded by hand.

## CI

`.github/workflows/ci.yml` runs on every push to `main` and every pull request:

| Job | What it checks |
| --- | --- |
| No game data, scripts and tools | `scripts/check_no_game_data.sh --tracked`; the Python tools compile; the shell scripts parse |
| Linux (x86_64) | `make build/stw-app`, `make check-shaders`, `scripts/package_linux.sh`; the package is kept 7 days as a run artifact |
| Relay server (Go) | `gofmt`, `go vet`, `go test -race` in `server/` |
| macOS (arm64, experimental) | `make build/stw-app` with Homebrew SDL3; allowed to fail until the macOS build works |

Third-party actions are pinned to full commit SHAs, and Dependabot (`.github/dependabot.yml`) opens weekly pull requests to update
them and the relay server's Go dependencies. Every workflow starts with read-only permissions; only the publishing job can write.

## Recommended repository settings

These are settings in GitHub, not files, so they are not changed by the workflows:

* A tag ruleset for `v*` so only maintainers can create tags, and nobody can update or delete them.
* Branch protection on `main` requiring the CI jobs (except macOS) to pass.
* *Settings > Actions > General*: workflow permissions "Read repository contents" (the workflows ask for more where they need it).
* Optionally, [immutable releases](https://docs.github.com/code-security/supply-chain-security/understanding-your-software-supply-chain/immutable-releases),
  so published assets cannot be replaced.
