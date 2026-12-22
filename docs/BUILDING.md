# Building

## Requirements

One code base for Linux, macOS and Windows: the window, input, audio and GPU go through SDL3 (SDL_GPU: Vulkan on Linux and Windows, Metal on macOS).

* clang / clang++, make, pkg-config, Python 3
* SDL 3.2 or later, glslang (the generated shaders are compiled to SPIR-V at run time); on macOS also SPIRV-Cross (SPIR-V -> MSL)
* Dear ImGui for the launcher: `scripts/fetch_imgui.sh` (pinned version, into `third_party/`; `make` runs it when missing)

On Linux the easiest route is the Docker image, which has all of it plus Xvfb and Mesa's software Vulkan (lavapipe) for headless tests:

```sh
docker build -t stw-build docker
docker run --rm -v "$PWD":/src -u $(id -u):$(id -g) stw-build make
```

macOS (Homebrew): `brew install sdl3 glslang spirv-cross pkg-config`.

Windows (experimental, the port is in progress): [MSYS2](https://www.msys2.org), in a *CLANG64* shell:

```sh
pacman -S --needed make git zip unzip \
  mingw-w64-clang-x86_64-{toolchain,llvm-tools,sdl3,glslang,spirv-tools,pkgconf,python,python-pip}
make build/stw-app          # the runtime without game code (build/stw-app.exe, plus build/stw.lib and build/stw.def)
scripts/package_windows.sh  # build/dist/Phalanx-<version>-windows-x86_64.zip, as the release workflow makes it
```

### Release packages

* **Linux** (portable, as released): on Ubuntu 24.04 (the oldest supported glibc), which has no SDL 3 package:

  ```sh
  scripts/install_build_deps_ubuntu.sh         # apt: compilers, cmake/ninja, SDL's backend headers (X11, Wayland, PipeWire, ...)
  scripts/build_linux_deps.sh                  # SDL 3 (shared) and glslang + SPIRV-Tools (static), pinned, into ~/.cache/phalanx-deps
  set -a; eval "$(scripts/build_linux_deps.sh env)"; set +a
  export MAKEFLAGS="CC=clang-20 CXX=clang++-20"   # clang 18 has no #embed (the window icon)
  make build/stw-app && make check-shaders
  BUNDLE_LIBS=libSDL3.so.0 LICENSES_DIR="$(scripts/build_linux_deps.sh prefix)/share/licenses" scripts/package_linux.sh
  scripts/check_linux_package.sh build/dist/Phalanx-*-linux-x86_64.tar.gz
  ```

  The package carries `lib/libSDL3.so.0` (found through the program's `$ORIGIN/lib` run path); glslang is linked in. Without
  `BUNDLE_LIBS`, `scripts/package_linux.sh` packages whatever the build linked against (e.g. Debian trixie's system SDL 3), which only
  runs where the same libraries are installed.
* **Windows**: `scripts/package_windows.sh` above. It bundles every non-system DLL `phalanx.exe` loads, and makes `stw.lib`, the import
  library the game DLL compiled on first run links against, from `build/stw.def` so that it names `phalanx.exe`.

## One-time preparation

```sh
scripts/prepare.sh "/path/to/Spartan - Total Warrior (Europe).iso"      # or an already extracted folder
```

This runs, in order (each step can be run by hand; see the script):

1. `scripts/setup.sh`: creates `.venv` and installs `capstone` and `unicorn`.
2. `scripts/fetch_oovpa.sh`: downloads the Xbox library signature database (a pinned XbSymbolDatabase commit) into `tools/oovpa/`.
3. `tools/xiso_extract.py`: extracts the disc into `game/` (skipped if `game/default.xbe` exists).
4. `tools/discover.py`: finds the functions in `default.xbe` -> `analysis/functions.json`.
5. `tools/oovpa_match.py`: names library functions -> `analysis/libsyms.json`.
6. `tools/lift.py`: translates the code to C -> `build/lifted.c`.

Everything these produce is derived from the game and is git-ignored. Do not publish it.

## Build

```sh
make                # build/stw
make clean          # removes build/
```

`build/lifted.c` is large; compiling it takes a couple of minutes the first time and it is only rebuilt when it changes. The build also writes
`build/xbe_id.h` (a hash of `game/default.xbe`): at run time the launcher refuses a disc whose executable is not the one this build was made from.

## Run

`./build/stw` opens the launcher. Where it keeps files:

| What | Where |
| --- | --- |
| settings, key bindings | `stw_settings.txt` |
| save games | `save/` |
| game files copied from a disc image | `game_disc/` |

all under the *data directory*: `$STW_HOME` if set; otherwise the current folder when it already holds `game/`, `save/` or settings (the
developer layout); otherwise the per-user data folder: `~/.local/share/Phalanx/` (Linux),
`~/Library/Application Support/Phalanx/` (macOS), `%APPDATA%\Phalanx\` (Windows). A data folder from before
the rename (`Spartan Total Warrior Recomp`, same parent folder) is moved to the new name on the first start (`runtime/paths.c`).

## Troubleshooting

* *"not the version this build was made from"*: `make` is tied to the `default.xbe` it was prepared from (the one in `game/`), and
  `make app` to the first version in `runtime/data/supported_xbe.sha256` (PAL). Use that disc, or run `scripts/prepare.sh` again with your disc
  into a clean checkout. Known versions: PAL (tested) and USA (same code layout, being tested); `prepare.sh` warns about any other.
* *`clang` or `python3` missing*: install them (macOS: the Xcode command line tools, `xcode-select --install`).
* *Wrong GPU or a driver problem*: `STW_GPUDRIVER=vulkan|metal|direct3d12` picks the SDL_GPU backend, `STW_GPUDEBUG=1` turns on its validation.
* *Black window*: run with `STW_FPS=1 ./build/stw` and check the log; `docs/DEBUGGING.md` lists the switches.
* *Crash with "guest heap exhausted"*: send the log produced with `STW_FPS=1 STW_HEAPLOG=1`.

## The app (what the release contains and how it works)

`scripts/make_app.sh` produces `build/Phalanx.app`, a `.zip` and a `.dmg`. It needs no disc and no game files:

* `Contents/MacOS/stw`: the runtime only (`make build/stw-app`), linked with `-export_dynamic` (`-rdynamic` on Linux); it has no translated game code in it.
* `Contents/Resources/tools`, `runtime`: the translator (Python) and the runtime sources/headers/data its generators and the compiler read; `vendor/`: a capstone
  wheel (BSD) installed offline into a virtual environment; `tools/oovpa/`: the XbSymbolDatabase signatures (ODbL-1.0) bundled unmodified with their license
  file so the first run works offline; `build_id.txt`: a hash of all of that, part of the cache key.
* On first run the launcher (`runtime/prepare.c`) uses `python3` and `clang` from the `PATH`: it creates `venv/`, runs
  `tools/discover.py`, `oovpa_match.py`, `lift.py`, `gen_libstubs.py`, `gen_kernel.py` in `work/<key>/`, compiles `lifted.c`, `ktable.c`, `libstubs.c` and
  `runtime/gametables.c` into **`lifted/<game>-<build>/lifted.<so|dylib|dll>`** and deletes the intermediate source. The runtime `dlopen`s that library
  (`runtime/gamelib.c`); its undefined symbols (`G`, `mmio_write`, the kernel/library handlers, ...) are resolved against the program.
* A different `build_id` (new app version) or a missing library triggers preparation again; the key also includes the supported `default.xbe` hash
  (the first one in `runtime/data/supported_xbe.sha256`).
* When started from Finder the log goes to `<data dir>/stw.log`.

`make` still builds the developer binary with the translated code linked in (`-DSTW_STATIC`); the generated tables reach the runtime through
`StwGameTables` (`runtime/gametables.h`) in both builds.

### Signing and notarization

The release is ad-hoc signed (`codesign --sign -`), which is enough to run after the right-click-Open step. With an Apple Developer ID the maintainer can
remove that step: sign with `codesign --force --deep --options runtime --timestamp --entitlements entitlements.plist --sign "Developer ID Application: NAME (TEAMID)"`,
then `xcrun notarytool submit <zip> --apple-id ... --team-id ... --wait` and `xcrun stapler staple`. The entitlements file must contain
`com.apple.security.cs.disable-library-validation` (the app loads the library it compiles on the user's machine, which is not signed by the same team).
This has not been attempted here.
