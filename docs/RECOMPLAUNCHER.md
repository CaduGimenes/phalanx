# RecompLauncher

`recomplauncher.json` (at the top of the repository, next to the program in the `.tar.gz` and `.zip` packages, and at the root of the
AppImage, where RecompLauncher reads it first) tells
[RecompLauncher](https://recomplauncher.com) how to install and start Phalanx. It is checked against the launcher's schema
(`https://recomplauncher.com/schema/recomplauncher.json`).

## What it does

* **Input.** The player picks the `.iso` made from their own disc. RecompLauncher unpacks it (`"extract": "xdvdfs"`) into the install's
  `game/` folder.
* **Preparation.** `phalanx --prepare` runs the first-run preparation without a window: it checks the disc (a version listed in
  `runtime/data/supported_xbe.sha256`), translates the game's code and compiles it for this computer. Progress goes to stdout as
  `progress <fraction> <step>` lines and the log to stderr. A disc that is not supported prints `wrong-input game <reason>`, which makes the
  launcher ask for the disc again. When the game is already prepared it prints `progress 1 Already built` and exits at once.
* **Programs.** `phalanx.exe` on Windows; on Linux the AppImage (RecompLauncher unpacks it and starts its `AppRun`), else `phalanx`
  from the `.tar.gz`.
* **Start.** `phalanx` with `STW_HOME={data}` (settings, saves, the prepared code and `stw.log` stay in RecompLauncher's data folder
  for the game) and `STW_GAME={install}/game`.
* **Saves.** `{data}/save` and `{data}/stw_settings.txt` are backed up.
* **Updates.** With `RECOMPLAUNCHER` set (RecompLauncher sets it), the Phalanx launcher does not check for updates: RecompLauncher
  installs every release itself.

The Phalanx launcher still opens before the game, as it does without RecompLauncher (it can be turned off there): co-op, cheats,
language, controls and quality are set in it for now.

## Not done yet

* Settings in RecompLauncher's own window (its `settings` entries) instead of the Phalanx launcher.
* Not tested inside RecompLauncher itself: the steps were run by hand as the manifest describes (the Linux package, the USA disc).
