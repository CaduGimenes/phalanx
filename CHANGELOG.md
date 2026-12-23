# Changelog

## [2.0.0](https://github.com/CaduGimenes/phalanx/compare/v1.0.2...v2.0.0) (2026-12-23)


### ⚠ BREAKING CHANGES

* macOS is no longer supported: Phalanx runs on Linux and Windows

### Features

* Linux packages: an AppImage and a portable .tar.gz; an experimental Windows package ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
* online co-op through a relay server (experimental: the two games still drift apart once the first level loads) ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
* port the runtime to SDL 3 and rename the project to Phalanx ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
* RecompLauncher support (recomplauncher.json and a windowless setup step) ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
* support the USA disc next to the PAL one ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
* the online settings have their own launcher tab ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
* two-player split-screen co-op (experimental), 60 fps per half, HUD at the edges of each half ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
* update from GitHub releases in the launcher ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))


### Fixes

* co-op no longer hangs when controller 2 is not connected; a notice asks for it ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))


### Performance

* cut the GPU emulation's CPU cost ([766a386](https://github.com/CaduGimenes/phalanx/commit/766a386d318822e1785731c3b7a2f9f6f410320a))
