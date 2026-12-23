# Two-player co-op (experimental)

The game has a single player. Co-op adds a second Spartan for a second controller and shows the two in a split screen.

## Turning it on

Tick **Two players (experimental)** in the launcher (Display), or start with `STW_COOP=1` (`STW_COOP=0` turns it off whatever the
launcher says). The window is split top / bottom; `STW_SPLIT=v` splits it side by side instead.

Co-op needs two controllers: controller 1 (or the keyboard and mouse) plays player 1, controller 2 plays player 2. Without a second
controller player 2 stands still and its half of the window says "Connect controller 2 to play as player 2" until one is plugged in.
(The game's own poll would wait for controller 2 without drawing anything, so co-op keeps it from waiting for it.)

## What works

* Player 2 is a full copy of the player character: its own character, controller, brain and input, not an ally. It spawns next to
  player 1 once player 1 is in the world, and again whenever the level spawns player 1 again.
* Each half of the window has its own camera, which follows its player and turns with that player's right stick.
* Each half has its own HUD (health and the rest of the player's HUD).
* Each half is drawn for its own shape (8:3 in a 4:3 window, split top / bottom), so there are no bars at its sides. The 2D parts of
  the HUD keep their proportions, as in widescreen, and stay at their edge of the half: health and compass on the left, the boss bar on
  the right, text in the middle. An element that slides across the screen (the boss name as it appears) jumps when it crosses a third.

## Limits

* The halves alternate frames. While both players are in the world the game runs at 120 frames a second, so each half gets 60; this
  takes more CPU than one player (the game thread used about 80% of a core where one player used about 55%). A machine that cannot
  draw 120 a second gets fewer for each half.
* Player 2 starts with player 1's health; it has no profile of its own.
* No rumble on controller 2.
* Tested in the first level, with the USA release, and with a scripted second controller (`STW_SCRIPT2`), not a real one.
* Saving, level changes beyond the first and the rest of the game have not been tested with two players.

## How it works

`runtime/coop.c` hooks a few of the game's functions at their entries (the translated functions call `rt_trace_enter` when
`rt_trace_fn` is set; co-op sets it to `RT_TRACE_HOOKS`, and a bit map lets every other function through after one test). A hook runs
before the function reads its registers and arguments, so it can change them or call other game code first. The game's addresses are
named at the top of the file.

* **Spawn.** The character manager is set up with two player slots and one more model instance. When the level spawner of player 1
  runs, a copy of it is kept; once player 1 is in the world, the copy spawns character 1 in slot 1. During that spawn, the manager's
  controller slot holds a new player controller, so player 2 gets one of its own; it also gets its own copy of the player brain.
* **Input.** After the frame's input pass, a second pass of the game's pad poll fills player 2's own input block from controller 2, and
  player 2's controller reads that block.
* **Camera.** Before the frame is drawn, player 2's copy of the camera manager is swapped in and updated (with player 2's input), then
  swapped out. A frame's picture uses the camera that was in place while the previous frame was drawn, so camera 2 stays in for the
  frame before player 2's picture.
* **HUD.** Player 2's copy of the HUD is updated with player 2 as the player. The HUD's sprites are shared by the whole frame and the
  picture shows the update that ran last, so player 2's update runs after player 1's in the frames before player 2's picture.
* **HUD at the edges.** The HUD draws several elements at once (health, the boss bar and the compass are one draw). For each 2D draw
  without depth test, `gpu_sdl.c` joins its triangles into pieces and pieces close along x into elements, and gives every vertex the
  middle of its element. The vertex shader runs the game's program on that point too: an element whose middle is in the left third
  of the picture is squeezed about the left edge, in the right third about the right edge, otherwise about the centre.
* **120 frames a second.** The game times itself by the clock, not by counting frames, so a faster vblank does not make it run
  faster. While both cameras are in use, co-op asks the interrupt thread for a 120 Hz vblank (`kobj_set_vblank_hz`); menus, loading
  and a level being unloaded go back to 60 Hz. `STW_VBHZ` still overrides it.
* **Halves.** At each Swap the game queues the view of the frame it ends; when the GPU reaches that frame's end it tags the frame buffer
  just drawn with the view (`nv2a_tag_next_frame`, `display_tag_buffer`), and the presenter sends the buffer to that half of the window.
