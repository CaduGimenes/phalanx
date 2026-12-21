<p align="center">
  <img src="assets/logo.png" alt="Phalanx: Spartan: Total Warrior native port" width="640">
</p>

<p align="center">
  <b>The original Xbox game, running natively on Linux, macOS and Windows.</b><br>
  Not an emulator: the game's own code is recompiled on your machine.
</p>

<p align="center">
  <img alt="Linux" src="https://img.shields.io/badge/Linux-builds-c9a227?style=for-the-badge&logo=linux&logoColor=white">
  <img alt="macOS" src="https://img.shields.io/badge/macOS-untested-8a8a8a?style=for-the-badge&logo=apple&logoColor=white">
  <img alt="Windows" src="https://img.shields.io/badge/Windows-in%20progress-8a8a8a?style=for-the-badge&logo=windows&logoColor=white">
  <img alt="SDL3" src="https://img.shields.io/badge/graphics-SDL__GPU-8a8a8a?style=for-the-badge">
  <a href="LICENSE"><img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-2ea44f?style=for-the-badge"></a>
</p>

<p align="center">
  <a href="#-status">Status</a> ·
  <a href="#-features">Features</a> ·
  <a href="#-controls">Controls</a> ·
  <a href="#-build-from-source">Build</a> ·
  <a href="#-roadmap">Roadmap</a> ·
  <a href="#-documentation">Docs</a>
</p>

---

> [!IMPORTANT]
> **You need your own copy of the game.** This repository contains no game code, no assets, and nothing generated from them. You supply a disc
> image of the Xbox release that you own (**PAL / Europe**; the **USA** release is being tested), and it is translated on your computer. Not affiliated with or endorsed by SEGA,
> Creative Assembly, Microsoft or anyone else. _Spartan: Total Warrior_ is a trademark of its owners.

## ⚔️ What is this?

**Spartan: Total Warrior** (Creative Assembly, 2005) is a hack-and-slash for the original Xbox. Phalanx is a _static recompilation_ of it: the
game's x86 machine code is translated to C once, compiled for your computer, and run against a small re-implementation of the console underneath
(kernel, the NV2A GPU, audio, controllers and files). No console emulation sits between the game and your CPU.

Phalanx is a fork of [ze-castro/spartan-total-warrior-recomp](https://github.com/ze-castro/spartan-total-warrior-recomp), which made the game
run on Apple Silicon Macs with Metal. This fork replaces the macOS-only parts (Metal, Cocoa, CoreAudio, GameController) with **SDL3** and
**SDL_GPU**, so one code base runs on Vulkan (Linux, Windows) and Metal (macOS). The longer-term goal is **split screen and online co-op**.

## 🚦 Status

| Platform | State |
| --- | --- |
| Linux | builds; the launcher runs. Not yet played with the game |
| macOS | written for (SDL_GPU on Metal through SPIRV-Cross), not yet built |
| Windows | in progress: the guest memory map still uses POSIX calls |

The upstream project plays through the early game at 55–60 fps on an M-series Mac. Everything here has to be confirmed again on the new
renderer. See [docs/STATUS.md](docs/STATUS.md).

## ✨ Features

|                   |                                                                                                                           |
| ----------------- | ------------------------------------------------------------------------------------------------------------------------- |
| **Native code**   | the game's code is compiled for your CPU                                                                                  |
| **Resolution**    | Original (480 lines), 720p, 1080p, 1440p or 2160p, with 8x anisotropic filtering; change it live with `F1` / `F2`         |
| **Widescreen**    | a real 16:9 view built by the game itself, with the HUD kept in proportion (or the original 4:3)                          |
| **Image quality** | FXAA or 2x / 4x MSAA, contrast-adaptive sharpening, smoother bloom                                                        |
| **Controls**      | keyboard and mouse with **every action rebindable**, plus controller support (Xbox, PlayStation, Switch) with rumble      |
| **Launcher**      | pick your disc, resolution, aspect ratio, mouse sensitivity, controls and quality before the game starts                  |

<table>
  <tr>
    <td align="center"><img src="docs/images/launcher-display.png" width="380" alt="Launcher: display"><br><sub>Disc, resolution and aspect ratio</sub></td>
    <td align="center"><img src="docs/images/launcher-controls.png" width="380" alt="Launcher: controls"><br><sub>Every keyboard and mouse action is rebindable</sub></td>
  </tr>
  <tr>
    <td align="center"><img src="docs/images/launcher-controller.png" width="380" alt="Launcher: controller"><br><sub>Controller mapping, dead zones and rumble</sub></td>
    <td align="center"><img src="docs/images/launcher-quality.png" width="380" alt="Launcher: quality"><br><sub>Anti-aliasing, sharpening and bloom</sub></td>
  </tr>
</table>

## 🎮 Controls

All keyboard and mouse controls can be changed in the launcher's **Controls** tab. Defaults:

| Action   | Default         |     | Action       | Default                                                         |
| -------- | --------------- | --- | ------------ | --------------------------------------------------------------- |
| Move     | `W` `A` `S` `D` |     | Attack 1     | left click                                                      |
| Walk     | hold `Shift`    |     | Attack 2     | `Shift` + left click                                            |
| Jump     | `Space`         |     | Shield       | right click                                                     |
| Interact | `E`             |     | Rage moves   | `Ctrl` (macOS: `Cmd`) + left click, the same + `Shift`          |
| Camera   | mouse           |     | Zoom         | scroll wheel                                                    |
| Accept   | `Enter`         |     | Pause / back | `Esc`                                                           |

**In game:** `F1` / `F2` lower / raise the resolution · `F3` frame rate in the title bar · `F10` full screen.

> [!TIP]
> If `Enter` does not respond on a menu, in a cutscene or on the death screen, press **`Esc`**: it sends Start during a scene and goes back in
> menus. `Shift+Enter` also sends Start.

The full list, including controllers, is in [docs/CONTROLS.md](docs/CONTROLS.md).

## 🛠️ Build from source

You need clang, make, pkg-config, Python 3, SDL 3.2+ and glslang (on macOS also SPIRV-Cross). On Linux the Docker image has all of it:

```sh
git clone https://github.com/CaduGimenes/phalanx.git
cd phalanx
scripts/prepare.sh "/path/to/Spartan - Total Warrior (Europe).iso"   # once: extract, analyse and translate the game (a few minutes)
docker build -t stw-build docker                                      # or install the libraries yourself
docker run --rm -v "$PWD":/src -u $(id -u):$(id -g) stw-build make    # compile into build/stw
./build/stw                                                           # opens the launcher
```

`make build/stw-app` builds the runtime without any game code: on first run it asks for your disc and prepares the game itself (it needs
`python3` and `clang` on the `PATH`). Your settings and saves live in the per-user data folder: `~/.local/share/Phalanx/` (Linux),
`~/Library/Application Support/Phalanx/` (macOS), `%APPDATA%\Phalanx\` (Windows). A folder from the older name
(`Spartan Total Warrior Recomp`) is moved there automatically.

Details and troubleshooting: [docs/BUILDING.md](docs/BUILDING.md).

## ⚙️ How it works

```mermaid
flowchart LR
    A["Your disc image"] --> B["discover<br/>find ~16,600 functions"]
    B --> C["lift<br/>x86 to C"]
    C --> D["clang<br/>native code"]
    E["runtime<br/>kernel · NV2A on SDL_GPU · audio · input"] --> F(("Spartan<br/>Total Warrior"))
    D --> F
```

1. `tools/discover.py` finds the functions in the game's executable and `tools/oovpa_match.py` names the statically linked Xbox library functions.
2. `tools/lift.py` translates every function to C (the integer, x87, SSE and MMX instructions the game uses). Hardware-facing library functions
   are replaced by hand-written handlers.
3. `runtime/` supplies the machine: kernel calls and threads, an NV2A GPU model whose push-buffer commands become SDL_GPU draws (vertex programs
   and register combiners are translated to GLSL and compiled to SPIR-V at run time), a DirectSound mixer, XInput and the file system.

More in [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md).

## 🗺️ Roadmap

- Play-test the SDL_GPU renderer with the game on Linux.
- Finish the Windows port and build on macOS.
- Release builds for the three platforms.
- A second player: split screen co-op is in, experimental ([COOP.md](docs/COOP.md)); then online co-op.

## 🐞 Known issues

Inherited from upstream ([RELEASE_NOTES.md](RELEASE_NOTES.md)):

- `Enter` sometimes doesn't register on menus, in cutscenes or on the death screen: use `Esc` (see above).
- The glowing ring in front of treasure chests is missing.
- Only the early game has been played through. Act 2 and later, boss fights and the other arena modes are untested.
- The PAL release is the tested one. The USA release has the same code layout and is being tested; other releases are not supported.

Found something? [Open an issue](https://github.com/CaduGimenes/phalanx/issues) and attach `stw.log` from the data folder.

## 📚 Documentation

|                                      |                                                         |
| ------------------------------------ | ------------------------------------------------------- |
| [Building](docs/BUILDING.md)         | prepare, build, run, the app bundle                     |
| [Controls](docs/CONTROLS.md)         | keyboard, mouse, controllers, rebinding                 |
| [Widescreen](docs/WIDESCREEN.md)     | how 16:9 works and its limits                           |
| [Co-op](docs/COOP.md)                | two players in a split screen (experimental)            |
| [Architecture](docs/ARCHITECTURE.md) | the translator and the runtime in detail                |
| [Debugging](docs/DEBUGGING.md)       | environment variables, frame dumps, how to test changes |
| [Status](docs/STATUS.md)             | what works, what does not, ideas                        |

## 🤝 Contributing

Contributions are welcome. Read [CONTRIBUTING.md](CONTRIBUTING.md) first; the main rules are _never commit anything derived from the game_, and
_check the picture, not only the numbers_.

## 📄 License

Phalanx is released under the [MIT License](LICENSE). The upstream code it is based on was released into the public domain (Unlicense) by
ze-castro and remains so. The license covers this repository's code only, never the game. Third-party material and how it is used is listed in [THIRD_PARTY.md](THIRD_PARTY.md).

---

<p align="center"><sub>Phalanx by <a href="https://github.com/CaduGimenes">CaduGimenes</a>, based on the recomp by <a href="https://github.com/ze-castro">ze-castro</a> · Fan project, not affiliated with the game's owners.</sub></p>
