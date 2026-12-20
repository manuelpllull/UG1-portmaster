<a id="readme-top"></a>

<div align="center">

<h3 align="center">NFSUG1 for PortMaster</h3>

<p align="center">
  <b>Need for Speed Underground on Linux handhelds</b>
  <br />
  <br />
  A fan port of the PC game (2003, version 1.4, US and European), for PortMaster on 32-bit ARM handhelds
  <br />
  <br />
  <a href="#install">Install</a>
  &nbsp;·&nbsp;
  <a href="#controls">Controls</a>
  &nbsp;·&nbsp;
  <a href="#settings">Settings</a>
  &nbsp;·&nbsp;
  <a href="../../issues">Report a bug</a>
</p>

[![platform][platform-shield]][platform-url]&nbsp;[![renderer][renderer-shield]][renderer-url]&nbsp;[![license][license-shield]][license-url]

</div>

The port runs the PC game's own code. `Speed.exe` is recompiled into C ahead of time, and a small runtime stands in
for Windows and Direct3D 9: the game's draws go to OpenGL ES, its sound to SDL. It is built from
[NDRWhun](https://github.com/NDRWhun)'s NFSUG1VITA, the PS Vita port of the same recompilation; this fork keeps
only the Linux and OpenGL ES build.

Underground mode, Quick Race, circuits, sprints, drags and drifts all play, with the menus and the race HUD laid out
for the screen's own aspect ratio.

## Requirements

- Need for Speed Underground for PC, **patched to version 1.4** (your own copy). These `Speed.exe` files work:
  - the no-DVD US or European 1.4 exe, with every release;
  - the copy-protected exe that EA's official 1.4 patch installs (US or European), only in a binary you build
    yourself with `NFSU_EMBED_EXE=ON`. That binary embeds a copy of the game's executable, so it is for your own use
    and is never published; the releases don't have it.

  Version 1.0 and the other early versions don't work.
- A handheld with [PortMaster](https://portmaster.games) and 32-bit ARM (armhf) support: SDL2 and OpenGL ES.
- About 1.5 GB free on the card for the game, plus 512 MB for a swap file on devices with little swap.

Tested on an R36S (RK3326, dArkOS) and an Anbernic RG34XX (Knulli).

## Install

1. Copy the `nfsug1` folder and `NFSUG1.sh` from the release zip into your `ports` folder (or install the zip with
   PortMaster).
2. Copy the whole installed game folder (the one holding `Speed.exe`, `Cars`, `Tracks`, `Movies` and the rest) into
   `ports/nfsug1/gamedata/`. `Speed.exe` must end up at `ports/nfsug1/gamedata/Speed.exe`.
3. Start **Need for Speed: Underground** from the Ports menu.

The package holds no game data. If the game closes at once, `ports/nfsug1/log.txt` and `ports/nfsug1/nfsu.log`
say why.

## Controls

The face buttons are read by position (bottom, right, left, top), whatever letters your handheld prints on them.
The menus and help texts show B, A, Y and X for them, as most of these handhelds label them.

| Button | Driving | Menus |
| --- | --- | --- |
| Left stick, D-pad Left / Right | Steer | Move |
| Bottom (B) | Accelerate | Select |
| Left (Y) | Brake, reverse | |
| Right (A) | Nitrous | Back |
| Top (X) | Change camera | The screen's extra option (Customize, Delete, …) |
| R1 / L1 | Handbrake / look back | |
| R2 / L2 | Shift up / down | |
| D-pad Up / Down, right stick up / down | Shift up / down | Move, turn the car view |
| Select | Reset the car to the track | |
| Start | Pause | Start, skip a movie |
| Select + Start, held a second | Quit | Quit |
| Select + R1 | Swap the D-pad and the left stick | |
| Select + L1 | Show or hide the frame rate meter | |

Options > Controller remaps the driving controls, and the profile keeps them.

Naming a profile opens an on-screen keyboard: D-pad or left stick to move, B to type, A to delete, X for upper or
lower case, Y for a space, Start to confirm, Select to cancel.

## Settings

### In the game

**Options > Display > Configure Graphics Card** has the PC game's graphics options: Anti-Aliasing (Off, 2x, 4x),
Details (low, medium, high), Customize Display Settings with a row per effect, and Default Settings.

Each row of Customize Display Settings says what it costs most on a handheld:

- **(CPU)**: more things to draw. On these devices the processor that hands the drawing to the GPU sets the frame
  rate, so these rows matter most: Car Reflection Update Rate and Detail, Road Reflection Detail, Crowds.
- **(GPU)**: more work per pixel: Car Headlight, Car Geometry Detail, Light Trails, Light Glow, Motion Blur,
  Anti-Aliasing.
- **(CPU+GPU)**: both: Car Shadow, World Detail, Particle System, Draw Distance.

**Draw Distance** is added by the port, in place of Animated Texture. From 100% (the game's own distance) down to
40%, small and medium objects such as props and signs disappear sooner, while buildings, the road and the skyline
stay.

The profile saves every display setting.

### Settings file

`ports/nfsug1/nfsu.cfg` holds one `name=value` per line; a `#` in front turns a line off. A reinstall replaces the
file, so keep a copy of your edits.

| Setting | Values | What it does |
| --- | --- | --- |
| `skip_intro` | `on` (shipped), `off` | Skips the PSA and the intro film; the EA logo still plays while the game loads |
| `graphics_preset` | `low`, `medium`, `high`, `max` | The Details level new profiles start with. Medium draws about 40% less than the game's default and suits the R36S |
| `frame_rate` | `30` (default), `60`, `90`, `120` | The frame rate the game aims for (also toggleable in Display Settings) |
| `dpad_and_stick` | `on` (default), `off` | Allow both the d-pad and left stick to steer and navigate menus simultaneously |
| `render_scale` | `100` (default), `75`, `50` | Draws the game smaller and scales it up, which costs the GPU less |
| `draw_distance` | `10` to `100` | The draw distance in percent, in place of the menu's setting |
| `fit_4_3` | `pillarbox` (default), `stretch` | On a wide screen: keep the 4:3 picture's shape, or fill the screen |
| `menu_widescreen`, `hud_widescreen` | `on` (default), `off` | Lay out the menus or the race HUD for a wide screen, or keep them centred at 4:3 |
| `show_fps` | `off` (default), `on` | The frame rate meter from the start (Select + L1 toggles it) |
| `button_prompts` | `handheld` (default), `pc` | The handheld's buttons on screen, or the PC game's keys |
| `gles_static` | `off` (default), `on` | Keeps the track's fixed geometry in GPU memory: about 8% more frames on the R36S |
| `gles_split` | `on` (default), `off` | A second core prepares each frame's drawing: about 10% more frames in a race |
| `gles_early` | `on` (default), `off` | Sends textures to the GPU while the race loads, not in the frame that first shows them |
| `timing_log`, `hitch_log` | `off` (default), `on` | Frame timings, or a line for each slow frame, in `nfsu.log` |

The game also keeps a shader cache, `gles_programs.bin`, beside `nfsu.log`, so a race doesn't stop to compile a
shader it has met before. Deleting the file starts it again.

On devices with less than 256 MB of swap, the launcher turns on a 512 MB swap file (`ports/nfsug1/.swapfile`) and
switches it off when the game exits.

More settings, mostly for testing, are described in [portmaster/README.md](portmaster/README.md).

## Performance

On the R36S at medium details with `gles_static=on`, a race runs at about 36 fps on average, and its slowest frame
takes about 58 ms.

Most of a frame's cost is the OpenGL ES calls of its ~1,000 to 1,500 draws, so Details, Crowds, the reflection rows
and Draw Distance are the settings that change the frame rate most. [docs/PERF_60FPS_PLAN.md](docs/PERF_60FPS_PLAN.md)
has the measurements.

## Known issues

- A few frames take longer than 33 ms in the busiest moments of a race.
- With `frame_rate=30`, the R36S does not hold frames to an even 30 fps: the game runs as fast as it can, often
  above 30 fps, so frame pacing is uneven.
- No online or LAN play.

## Build

You need Docker and Python 3, and your own `Speed.exe` 1.4 (the US exe): the recompiled code is generated from it,
and no game code or data is in this repository.

```
docker build -t nfsu-portmaster-armhf -f portmaster/Dockerfile.armhf portmaster
python tools/recompiler/generate.py --binaries <folder with Speed.exe 1.4 US> --out src/nfsu/generated
docker run --rm -v <repo>:/src -w /src nfsu-portmaster-armhf sh -c 'cmake -S . -B build-armhf -G Ninja -DCMAKE_TOOLCHAIN_FILE=cmake/armhf-linux.cmake && ninja -C build-armhf'
```

The binary is `build-armhf/nfsu.armhf`. `portmaster/` holds the launcher, `port.json`, `gameinfo.xml` and the
settings file of the package.

| Path | Contents |
| --- | --- |
| `include/` | virtual x86 CPU, runtime, Win32 and platform headers |
| `src/lib/` | runtime: guest memory, threads, Win32, C runtime, Direct3D 9 and D3DX |
| `src/platform/` | platform layer: OpenGL ES renderer (`gles/`), Linux threads, files and timing (`linux/`) |
| `shaders/` | the Cg programs of the Vita port, which the GLSL ES shaders in `src/platform/gles/` were translated from |
| `src/nfsu/` | entry point, native replacements of game functions |
| `tools/` | recompiler, glyph art and PC smoke tests (`tools/smoke/`, a 32-bit x86 build with `-DNFSU_X86_TEST=ON`) |
| `portmaster/` | the PortMaster package |
| `docs/` | porting and performance notes |

## Releases

`python tools/release.py build` builds the armhf binary in Docker without the embedded executable, packages
`nfsug1.zip` for PortMaster and checks it; `publish` creates the draft GitHub release. GitHub Actions checks every push
and verifies a release when it is published. See [docs/RELEASING.md](docs/RELEASING.md).

## Credits

- [NDRWhun](https://github.com/NDRWhun): NFSUG1VITA, the recompilation this port is built from
- [Grarak](https://github.com/Grarak): [psp2-tooling](https://github.com/Grarak/psp2-tooling) and
  [mh3-wii](https://github.com/Grarak/mh3-wii)
- The [PortMaster](https://portmaster.games) team
- EA Black Box: *Need for Speed Underground*

## License

MIT for the port's own code ([LICENSE](LICENSE)); third-party parts: [THIRD_PARTY.md](THIRD_PARTY.md).

Unofficial, non-commercial fan port, not affiliated with or endorsed by Electronic Arts. *Need for Speed* is a
trademark of Electronic Arts. You must own the game.

<!-- BADGES -->

[platform-shield]: https://img.shields.io/badge/PortMaster-armhf-2f7bff?style=for-the-badge&labelColor=1a1f3d
[platform-url]: https://portmaster.games
[renderer-shield]: https://img.shields.io/badge/renderer-OpenGL%20ES-b44dff?style=for-the-badge&labelColor=1a1f3d
[renderer-url]: #build
[license-shield]: https://img.shields.io/badge/license-MIT-ff3b5c?style=for-the-badge&labelColor=1a1f3d
[license-url]: LICENSE
