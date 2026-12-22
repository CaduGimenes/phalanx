> [!IMPORTANT]
> **You need your own copy of the game.** These downloads contain no game code, no assets and nothing generated from them. On the
> first run the program asks for your disc image and prepares the game on your computer (a few minutes, once).

### Downloads

| File | What it is |
| --- | --- |
| `Phalanx-<version>-linux-x86_64.tar.gz` | The game runtime for Linux (x86_64). Unpack it anywhere and run `./phalanx`. |
| `SHA256SUMS` | Checksums of every file above. |

**Linux requirements:** SDL 3.2+, glslang and SPIRV-Tools shared libraries (Debian 13 "trixie" or newer, or an equivalent distribution),
plus `python3` and `clang` on the `PATH` for the one-time preparation. macOS and Windows builds are not released yet.

### Verify your download

```sh
sha256sum -c SHA256SUMS --ignore-missing
gh attestation verify Phalanx-<version>-linux-x86_64.tar.gz --repo CaduGimenes/phalanx
```

