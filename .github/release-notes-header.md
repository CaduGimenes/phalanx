> [!IMPORTANT]
> **You need your own copy of the game.** These downloads contain no game code, no assets and nothing generated from them. On the
> first run the program asks for your disc image and prepares the game on your computer (a few minutes, once).

### Downloads

| File | What it is |
| --- | --- |
| `Phalanx-<version>-linux-x86_64.AppImage` | The game for Linux (x86_64), one file: make it executable and run it, or install it from RecompLauncher. |
| `Phalanx-<version>-linux-x86_64.tar.gz` | The same for Linux as a plain folder. Unpack it anywhere and run `./phalanx`. |
| `Phalanx-<version>-windows-x86_64.zip` | **Experimental** (the Windows port is not finished and has not been tested on real hardware yet). Unpack it anywhere and run `phalanx.exe`. |
| `SHA256SUMS` | Checksums of every file above. |

**Linux requirements:** a 64-bit distribution from 2023 or later (glibc 2.38+: Ubuntu 24.04, Debian 13, Fedora 39 or newer) and a
Vulkan driver. SDL 3 comes inside the package and glslang is built in; nothing else needs installing to start the program.

**Windows requirements:** Windows 10 or 11 (64-bit) with a Direct3D 12 or Vulkan capable GPU.

**For the one-time preparation** (all platforms) the program needs `python3` and the `clang` C compiler on the `PATH`. If one of
them is missing the launcher says so and tells you what to install; start it again afterwards.

### Verify your download

```sh
sha256sum -c SHA256SUMS --ignore-missing
gh attestation verify Phalanx-<version>-linux-x86_64.tar.gz --repo CaduGimenes/phalanx
gh attestation verify Phalanx-<version>-windows-x86_64.zip --repo CaduGimenes/phalanx
```

