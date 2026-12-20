## Notes

Thanks to Electronic Arts and EA Black Box for the original game, and to NDRWhun for NFSUG1VITA, the static recompilation of the PC game this port is built from. Source (MIT): https://github.com/manuelpllull/UG1-portmaster

You need your own copy of the PC game, patched to version 1.4. Copy the whole installed game folder (the one holding `Speed.exe`, `Cars`, `Tracks`, `Movies` and the rest) into `ports/nfsug1/gamedata/`. These `Speed.exe` files work:

- the no-DVD US or European 1.4 exe, with every release;
- the copy-protected exe that EA's official 1.4 patch installs (US or European), only in a binary built with `NFSU_EMBED_EXE=ON`, which embeds a copy of the game's executable and so is for the builder's own use. The releases don't have it.

Version 1.0 and the other early versions don't work: patch the game to 1.4 first. The package holds no game data.

Needs PortMaster on an armhf device (32-bit ARM with SDL2 and OpenGL ES). Tested on an R36S (dArkOS) and an RG34XX (Knulli).

Logs: `ports/nfsug1/log.txt` and `ports/nfsug1/nfsu.log`.

## Controls

The face buttons are read by position: bottom, right, left and top, whatever letters they carry.

| Button | Driving | Menus |
| --- | --- | --- |
| Left stick, D-pad Left / Right | steer | move (both active by default) |
| Bottom button | accelerate | select |
| Left button | brake and reverse | |
| Right button | nitrous | back |
| Top button | change camera | the screen's extra option |
| R1 / L1 | handbrake / look back | |
| R2 / L2 | shift up / down | |
| D-pad Up / Down, right stick up / down | shift up / down | move, turn the car view |
| Select | reset the car to the track | |
| Start | pause | start, skip a movie |
| Select + Start, held a second | quit | quit |
| Select + R1 | swap D-pad and left stick (when `dpad_and_stick=off`) | |
| Select + L1 | show or hide the frame rate meter | |

Naming a profile opens an on-screen keyboard: D-pad or left stick to move, bottom button to type, right button to delete, top button for upper or lower case, left button for a space, Start to confirm, Select to cancel.

Options, Controller in the game remaps the driving controls, and the profile keeps them.

The menus and help texts show the handheld's buttons in place of the PC's keys: B, A, Y and X for the bottom, right, left and top buttons, as most handhelds print them, plus L1, R1, L2, R2, Start, Select and the D-pad.

### Graphics options

The PC game's graphics options are in **Options, Display, Configure Graphics Card**:

- Frame Rate (`30 FPS`, `60 FPS`, `90 FPS`, `120 FPS`, saved per profile).
- Details (low, medium, high).
- Customize Display Settings, with one row per effect.
- Default Settings.

Each row of Customize Display Settings says what it costs most on a handheld:

- **(CPU)**: more things to draw. On these devices the processor that hands the drawing to the GPU limits the frame rate, so these rows matter most. They are Car Reflection Update Rate and Detail, Road Reflection Detail and Crowds.
- **(GPU)**: more work per pixel or polygon. They are Car Headlight, Car Geometry Detail, Light Trails, Light Glow, Motion Blur and Anti-Aliasing.
- **(CPU+GPU)**: both. They are Car Shadow, World Detail, Particle System and Draw Distance.

**Draw Distance** is added by the port, in place of Animated Texture (animated textures keep the setting the Details level gives them, on by default). It runs from 100% (the game's own distance) down to 85, 70, 60, 50 and 40%: small and medium objects such as props and signs disappear at that share of their usual distance, while buildings, the road and the skyline stay. At 50% a race has about 6 to 9% fewer draws with a picture that is hard to tell apart; it is a small saving, because the game keeps few objects far away. Like the other display settings, the profile saves it. `draw_distance=70` (percent) in `nfsu.cfg` overrides it.

## Settings

`ports/nfsug1/nfsu.cfg`, one `name=value` per line; a `#` in front turns a line off. A reinstall replaces the file, so keep a copy of your edits.

- `frame_rate=30|60|90|120` (default `30`): target frame rate cap (also toggleable live in **Options, Display, Configure Graphics Card**).
- `dpad_and_stick=on|off` (default `on`): allows both the D-pad and left stick to steer and navigate menus simultaneously.
- `skip_intro=on` (shipped on): skips the PSA and the intro film. The EA logo still plays while the game loads.
- `render_scale=75` or `50`: draws the game smaller and scales it up, which costs the GPU less.
- `fit_4_3=stretch`: fills the screen instead of keeping the picture's shape with black bars.
- `menu_widescreen=off`, `hud_widescreen=off`: keep the menus or the race HUD centred at 4:3 on a wide screen.
- `show_fps=on`: the frame rate meter shown from the start (Select + L1 toggles it).
- `button_prompts=pc`: the PC game's key prompts instead of the handheld's buttons.
- `timing_log=on`: frame timings in `nfsu.log`.
- Swap: when the device has less than 256 MB of swap, the launcher turns on a 512 MB swap file (`.swapfile` in the game folder) and switches it off when the game exits. If the card will not take it, the game runs without it (`log.txt` says so).
- `draw_distance=70` (10 to 100): the draw distance in percent, in place of the menu's setting.
- `graphics_preset=medium` (`low`, `medium`, `high` or `max`): the Details level new profiles start with, in place of the one the game picks. A profile keeps the settings it saved. Medium draws about 40% less than the game's default (no headlight glow on the road, no car shadows, crowds or damage, simpler reflections); it is the level for the R36S.
- `gles_split=off`: draws on one core only. By default a second core prepares each frame's drawing for the one that draws it, which gives about 10% more frames in a race.
- Shader cache: the game keeps `gles_programs.bin` beside `nfsu.log`, listing every shader the game has used together with the driver's compiled copy. At start-up it prepares them all, so a race doesn't stop to compile a shader it has met before. A driver or game update recompiles them once. `gxm_program_list=off` turns the cache off; deleting the file starts it again.
- `hitch_log=on`: a line in `nfsu.log` for each frame over 41.7 ms (a missed frame at 30 fps), naming what took the time.
- Settings against frame-time spikes:
  - `gles_early=off` (shipped on): turns off sending each texture (and, with `gles_static=on`, each static vertex buffer) to the GPU while the game loads, instead of in the frame that first draws it. On the R36S this took the worst frame in a race from about 180 ms to about 58 ms. It pauses while the system has less than 160 MB available (`gles_early_min_free_mb`).
  - `gles_spread_deletes=off` (shipped on): turns off releasing the graphics memory the game frees a little at a time between frames.
  - `gles_present_queue=off` (shipped on with `gles_present_images=2`): disables the low-latency async presenter thread.

## Compile

```
docker build -t nfsu-portmaster-armhf -f portmaster/Dockerfile.armhf portmaster
python tools/recompiler/generate.py --binaries <folder with Speed.exe 1.4 US> --out src/nfsu/generated
docker run --rm -v <repo>:/src -w /src nfsu-portmaster-armhf sh -c 'cmake -S . -B build-armhf -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/armhf-linux.cmake && ninja -C build-armhf'
```
