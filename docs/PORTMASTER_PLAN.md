# NFS Underground → PortMaster (R36S and every armhf PortMaster device)

Plan written 2026-11-25. Nothing here is measured on a device yet.

## What this port is

NFSUG1VITA is a static recompilation of the **PC** `Speed.exe` (version 1.4) into C++
(`tools/recompiler` → `src/nfsu/generated`), run on our own Win32, Direct3D 9 and DirectInput/DirectSound
runtime (`src/lib`), with native rewrites of hot game functions (`src/nfsu`). The only Vita-specific
parts are the platform layer and the GXM renderer. The PortMaster port keeps everything else and swaps
that layer for SDL2 + GLES on 32-bit ARM Linux.

Route: engine-preserving recomp (the same route as the NFSU2/NFSMW R36S ports). The game's own code is
what makes it worth having; nothing below changes what the game does.

## Target

- **armhf** (`PORT_32BIT=Y`), like NFSHP2. The Vita is 32-bit ARMv7, so the guest arena, host pointers
  in guest structures and the NEON code (movies, MMX, d3d9 state) carry over unchanged. Same reasoning
  as NFSHP2's choice.
- **One build and one launcher for every PortMaster system that runs armhf**: dArkOS/dArkOSRE, ArkOS,
  ROCKNIX, Knulli, muOS, AmberELEC. Differences (video backend KMSDRM or mali, screen size, pad) are
  decided at run time. x86 devices and 64-bit-only firmwares can't run it, and we say so.
- **SDL2 + system GLES 2.0** through SDL's EGL, no gl4es and no bundled system libraries.
- Build image: `nfshp2-r36s-build-armhf` (Debian 10, gcc 8.3, glibc 2.28, SDL 2.28.5 in `/opt/r36s`).
  `min_glibc` 2.28 or lower.

## What changes, file by file

| Vita code | Uses | PortMaster replacement |
|---|---|---|
| `src/platform/gxm/*` (≈4.3k lines), `include/platform/gxm.h` | sceGxm, sceDisplay | `src/platform/gles/`: a `Device` with the same interface as `gxm::Device` (beginFrame, submitFrame, textures, depth, buffers, async uploads), drawing `render::Frame` on its own render thread with GLES 2.0 |
| `shaders/*.cg` (12 pairs), `shaders/gxp/` | Cg → GXP | GLSL ES 1.00 versions of the same programs (`shaders/gles/`), `mediump` where the Vita build uses `half` |
| `src/platform/texture.cpp` | GXM swizzle and formats | linear upload; DXT decoded to RGB565 (opaque) or RGBA8 on worker threads, since Mali-G31 has no S3TC (as the NFSU2 R36S runtime does) |
| `src/lib/audio.cpp` | sceAudioOut | SDL audio callback (48 kHz stereo s16), same mixer |
| `src/lib/controls.cpp` | sceCtrl, sceTouch | SDL GameController, buttons by position, the NFSHP2 combos (see Controls) |
| `src/platform/sync.cpp`, `include/platform/sync.h`, `cores.cpp`, `jobs.cpp`, `log.cpp` | sceKernel threads, mutexes, semaphores, conds, affinity | pthreads, `sched_setaffinity` (game and render threads on cores 1–3, core 0 left to the OS, as the NFS R36S ports do) |
| `src/lib/memmap.cpp` | sceKernelAllocMemBlock | one `mmap` arena, size from `/proc/meminfo` (1 GB devices: cap well below the Vita's 192 MB guest heap only if needed) |
| `src/platform/time.cpp`, `src/lib/timer.cpp`, `d3d9_native.cpp` | sceKernelGetProcessTime, sceRtc | `clock_gettime(CLOCK_MONOTONIC)`, `localtime_r` |
| `src/platform/filesystem.cpp` | sceIoDevctl (free space) | `statvfs` |
| `src/platform/ime.cpp` | Vita IME dialog | a small on-screen keyboard drawn by the port (pad-driven), for the profile name; pre-filled so Start accepts it at once |
| `src/platform/perf.cpp` | scePower clocks, thread info | `/sys` cpufreq and thermal, `/proc/self/task/*/stat`; the existing perf lines stay |
| `src/nfsu/main.cpp` | clocks, exit, stack size | SDL init, `$GAMEDIR` paths, a clean exit path |
| `CMakeLists.txt`, `cmake/*` | VitaSDK, VPK | `NFSU_PLATFORM=linux` builds `nfsu.armhf`; the Vita build stays as it is |

## Picture: every PortMaster aspect ratio

PortMaster devices go from 1:1 (720×720) through 4:3 (640×480, 1024×768), 3:2 (960×640) and 5:3 (800×480)
to 16:9 (854×480, 1280×720) and wider. The Vita build fixes the picture at 16:9. The port generalises it,
following NFSHP2's `r36s_video.c full_size()` and THUG:

- The picture takes the screen's own aspect, capped at **2.4:1**, with bars past that. Square pixels, never stretched.
- **Hor+ above 4:3**: the game's horizontal field of view widens by `A·3/4`. **Vert+ below 4:3**: same
  horizontal view as 4:3, taller. The Vita's widescreen hooks are the starting point.
- **HUD and menus** in a centred 4:3 area by default. The Vita's `hud_widescreen` (HUD at the screen
  edges) and `menu_widescreen` become options. Below 4:3 they stay 4:3, centred vertically.
- **Full-screen images and movies** scaled to cover (cropped), never stretched. `movies=fit` keeps bars.
- **Render size**: the screen's resolution, with at most 480 lines by default. `render_scale` lowers it,
  and a higher cap is opt-in for 720p devices.
- `aspect=4:3` gives the original 4:3 picture with bars. `NFSU_SCREEN=WxH` overrides the screen size for
  PC harness tests of each aspect.

## Controls (PortMaster, buttons by position)

Same conventions as NFSHP2: SDL's A is the bottom face button, B the right, X the left, Y the top,
whatever is printed on them. The launcher adds its pad lines for GO-Super, Deeplay-keys and muOS-Keys,
plus the muOS face-button fix and a Face buttons: Standard / Swap A/B & X/Y option.

| Button | Driving | Menus |
|---|---|---|
| Left stick, D-pad left/right | steer | move |
| Bottom (A) | accelerate | select |
| Left (X) | brake / reverse | — |
| Right (B) | nitrous | back |
| Top (Y) | change camera | extra option (Customize, Stock…) |
| R1 | handbrake | — |
| L1 | look back | — |
| R2 / L2 | shift up / down | — |
| Right stick up / down | shift up / down (as on the Vita) | turn the car view |
| D-pad up / down | shift up / down | move |
| Select | reset car to the track | — |
| Start | pause | start, skip movie |
| **Select + Start, held 1 s** | **quit** | **quit** |
| Select + L1 (or L3 / R3) | FPS and performance overlay | |
| Select + R1 | swap D-pad and left stick | |

Options > Controller still remaps the driving controls in the game, saved with the profile, as on the Vita.

## Quitting

As in NFSHP2 (`r36s/compat/src/ctru_hid.c`): **Select + Start held for one second** asks the game to
close cleanly (the same path as the PC window's close, so the profile is saved). A 5-second backstop
timer `_Exit(0)`s if it hasn't. The launcher also runs `$GPTOKEYB2 "nfsu.armhf"` (no `-c`: the game reads
the pad through SDL) so PortMaster's own hotkey kills it, then `pm_platform_helper` and `pm_finish`.
A fresh dArkOS without PortMaster still quits through the combo.

## Package layout (`ports/nfsug1/`)

```
NFSUG1.sh                    launcher, from NFSHP2.sh (control.txt, PORT_32BIT=Y, get_controls, log.txt, pad lines)
nfsug1/
  nfsu.armhf
  nfsu.cfg                   settings (the Vita's nfsug1vita.cfg keys, one per line); nfsu.log and registry.txt beside it
  gamedata/                  the player's installed PC game folder (Speed.exe, Cars, Tracks, …); saves go here too
  licenses/                  LICENSE.nfsug1.txt (MIT)
  port.json, nfsug1.md (README), gameinfo.xml, screenshot.jpg (640×480)
```

Game data: the player copies the **installed** PC game (version 1.4, **US or European**) into `gamedata/`.
The code is generated from the US exe. A European exe is converted at start-up (`region.cpp`: its `.rdata` and
`.data` moved to the US layout and checked against known hashes), as on the Vita. On Linux the exe is found in
any letter case (`main.cpp exePath`), since European installs name it `speed.exe`. Checked on 2026-11-25 with a
European 1.4 `speed.exe` (SHA-256 `8234b86f…`): it converts, and the result matches the expected hashes.
Generating the code (building from source) still needs the US exe. An install from
the PC disc image on first launch, as NFSHP2 does with its PS2 ISO, depends on how the disc stores its
files. Check that with the real ISO before promising it.

## Running without a patched executable

Today `tools/recompiler/generate.py` accepts one `Speed.exe` (SHA-256 pinned), the no-DVD one, and the
runtime has a single drive `C:` and no CD drive (`kernel32.cpp` GetLogicalDrives, GetDriveTypeA). At run
time `main.cpp` checks only the exe's data sections, not its code, so the player's exe isn't the
obstacle. The **generated code** is: it is the no-DVD code, which is a disc-check workaround shipped
in the binary (PortMaster content rule 4).

The PortMaster-clean way is to recompile the **original, unmodified** 1.4 `Speed.exe` with its disc
check intact, and let the check pass the way it does on a PC with the disc inserted: the runtime mounts
the player's own disc image as a CD drive, as DOSBox or Windows do with an ISO.

1. **Find out what the original exe is.** `python -I tools/exe_report.py <original Speed.exe> --reference
   <no-DVD Speed.exe>` gives its copy protection (wrapper sections, signatures, `.text` entropy), its
   disc-check imports, and every byte where its code differs from the no-DVD one.
2. **No wrapper, readable code** (the check is the game's own code: drive type, volume label, a file on
   the disc):
   - `generate.py` takes the original exe's SHA-256 as its source. The no-DVD hash stays accepted for
     the Vita build. Each entry in `PATCHES` is verified against its original bytes, so a check that
     still passes shows the port's own patches land unchanged.
   - The runtime gets a **virtual CD-ROM `D:`** backed by an ISO 9660/Joliet image in `gamedata/`:
     - `GetLogicalDrives` returns C: and D:, and `GetDriveTypeA("D:\")` returns `DRIVE_CDROM`;
     - `GetVolumeInformationA("D:\")` returns the image's volume label, plus the serial Windows derives
       from the primary volume descriptor;
     - `CreateFile`/`FindFirstFile` on `D:\…` read files out of the image.
   - The image stays in `gamedata/`, like a disc left in the drive. Nothing in it is modified.
3. **A wrapper** (SafeDisc, SecuROM, …): its code is encrypted on disc, and its check reads physical
   properties of the pressed disc that an image doesn't carry. That executable can't be recompiled, and
   the port doesn't decrypt or remove wrappers, because that is the DRM workaround the rule forbids. The
   port then keeps needing an executable without the wrapper, and the PortMaster question stays open.

**Result (2026-11-25): case 3.** Two 1.4 exes were checked: the US one the generator pins (`c0fad450…`) and a
European one (`8234b86f…`). Both have SafeDisc's signature (`BoG_ *90.0&!!`) left in the header, but not its
encrypted sections, and both installs carry SafeDisc's `SECDRV.SYS` and `DrvMgt.dll`. So the retail 1.4 exe is
SafeDisc-wrapped, and the port can't use it.

The disc's own 1.0 exe is a different build (the port's addresses are all 1.4), so the player
installs from the disc and applies EA's official 1.4 patch first.

**Retail exe support (2026-11-26): the embedded executable.** EA's patch on a 1.0 install gives the SafeDisc 2 exe
`bab6a896…` (4,057,803 bytes): sections `stxt774` and `stxt371`, entry point in `stxt371`, `.text` entropy 8.00 and
`.data` entropy 7.98 (the unprotected 1.0 has 6.74 and 4.67), so its code and its data are both encrypted. Its
`.rdata` is not (5.74). Nothing of SafeDisc is decrypted or removed; the port doesn't read the encrypted parts.
Instead:

- `generate.py` writes `nfsu_image.cpp`: the executable the code is generated from (the unprotected US 1.4, which
  generating needs anyway), byte for byte, compiled in when `NFSU_EMBED_EXE` is on (CMake option, on for Linux, off
  for the Vita).
- The four supported exes, all 1.4:

  | Exe | How it runs |
  |---|---|
  | US, no-DVD | its own sections (hash match) |
  | European, no-DVD | its own sections, converted by `region.cpp` |
  | US, retail (SafeDisc) | the embedded exe as it is |
  | European, retail (SafeDisc) | the embedded exe, with the player's own `.rdata` converted |

- At start-up `main.cpp` tries the player's exe as before. If its data doesn't match, `embeddedFallback` reads its
  `.rdata`, which SafeDisc leaves readable apart from the imports, and `region::convertProtected` picks the build:
  the US reading, or the `.rdata` after each region's conversion, whichever matches the embedded `.rdata` best. At
  least 90% must match; the log names the build and the share.
- This works for the European retail exe because the European `.data`, once converted, **is** the US `.data`
  (`convertedData` in `region.cpp` is the US hash). Only one value is European: the variable the conversion moves
  (US 0x734998, European `.data` 0x6f21ac), which is `1`. It is encrypted in the retail exe, so `region.cpp`
  records it (`s_variableValues0`, read from the European no-DVD exe `8234b86f…`).
- Outside the imports, the US retail `.rdata` differs from the no-DVD one in 4 bytes only: 0x6cbfa8, the path
  prefix, `%c:\` (the disc's drive letter) in retail and `.\` in no-DVD. That is the no-DVD change. The US case
  gets `.\` from the embedded exe; for a region, `convertProtected` copies it from the layout
  (`s_noDiscRdata`). The European no-DVD exe has `.\` there too.
- A European retail exe keeps SafeDisc's rewritten import tables in its `.rdata` (IAT 0x697000–0x6973a4, import
  directory and names 0x6d1e20–0x6d3404 in the US layout). The generated `Application` writes every import slot
  at start-up, so the game doesn't read them.
- Tests (2026-11-26, real exes, the US no-DVD `c0fad450…` embedded, the real `main.cpp` and `region.cpp` code):

  | Exe | Result |
  |---|---|
  | US retail `bab6a896…` (`D:\Game Files`, EA's patch over the 1.0) | US, `.rdata` 97.9% the same (92.1% read as European), embedded exe used |
  | European no-DVD `8234b86f…` through the fallback | European, 100%; `.rdata`, `.data` and the variable identical to the normal `region::convert` result |
  | European retail, simulated: the European no-DVD with its import tables scrambled, `%c:\` at 0x6cbfa8, `.data` scrambled | European, 97.4%; identical to the normal conversion outside the import tables |
  | 1.0 `6e472463…` | refused: no `.rdata` at the 1.4 address |

  A European `.rdata` read as US matches 92.5%, so the region check, not the threshold alone, picks the data.
- **Not tested:** a real European retail exe (none available); the simulation assumes SafeDisc changes the same
  areas as in the US one.
- A binary built with `NFSU_EMBED_EXE` contains the game's executable: for the player's own use, not for
  distribution. It doesn't change the PortMaster questions below: the generated code is already the no-DVD code.

## Open questions for the user (not blockers for the build)

1. **No-DVD executable vs PortMaster rule 4.** Settled if step 2 of "Running without a patched
   executable" works. Otherwise a personal package is still fine, and a public submission needs the
   crew's answer.
2. **Recompiled commercial binary** (skill `core/portmaster.md` §11): `nfsu.armhf` contains the game's
   code translated to C++. Ask the crew before any submission.
3. The game isn't sold any more (no store page), so the "buyable version" rule doesn't apply. The crew
   decides main repo vs multiverse.

## Performance expectations (unmeasured)

- Vita reference: Cortex-A9 at 444 MHz (overclock mandatory), SGX543MP4+, 960×544. A few frames under
  30 fps in busy races.
- R36S: Cortex-A35 ×4 at up to 1.3–1.5 GHz (more CPU), Mali-G31 MP2 (less GPU, and GLES driver cost per
  draw is far higher than GXM's), 640×480 (fewer pixels).
- The user's panel runs at 77 Hz only, so steady rates are **38.7 fps** (≤ 25.8 ms) or **25.8 fps**.
- Likely limit: the render thread's GL driver time per draw (NFSU2 R36S: ~22 µs per draw), so draw
  count and state changes are the first things to count. Measure before optimising (skill
  `workflows/diagnose.md`).

## Progress

- **M0 done:** `NFSU_PLATFORM=linux` (`cmake/linux.cmake`, `cmake/armhf-linux.cmake`) and the build image
  `portmaster/Dockerfile.armhf`. It uses clang 15 against Debian 10's armhf glibc 2.28 and libstdc++; Debian 10's
  gcc 8 can't build this code (`__builtin_bit_cast`).
- **M1 (platform layer):** written in `src/platform/linux/`:
  - sync: the Mutex is a FIFO ticket lock, like the Vita's hand-over; semaphores and conds use the monotonic
    clock; Vita core *k* runs on Linux core *k+1* mod 4.
  - time, log (also to stdout for PortMaster's `log.txt`), cores, case-insensitive files (`resolveCase`).
  - Platform blocks in the shared files: `memmap.cpp` (mmap arena), `timer.cpp`, `perf.cpp` (thread CPU clocks,
    cpufreq), `audio.cpp` (SDL queue in place of SceAudioOut).
  - `controls.cpp`: SDL pad by position, the Select chords, the quit combo, the D-pad/stick swap, the muOS face fix
    and `NFSU_SWAP_AB/XY`.
  - `main.cpp`: the race table.
  - Still to do: the on-screen keyboard (`ime`, drawn by the renderer, so M2), and `main.cpp`'s SDL start-up and
    paths (`NFSU_DATA`, `NFSU_SAVES`, `NFSU_CONFIG`).
- **M2 (GLES device), written 2026-11-26:**
  - `src/platform/gles/gles_device.cpp` implements `pf::gxm::Device` on SDL 2 and OpenGL ES 2.0. GL is loaded
    through `SDL_GL_GetProcAddress` (`gles_api.h`), so nothing links against libGLESv2.
  - Threads: the game thread records frames into 3 slots. The render thread owns the context, and draws each
    frame into its back-buffer texture. It then shows that texture in the window rectangle with the gamma shader,
    black around it, and swaps. A slot is free once its draws are issued, because GL copies client arrays at the
    draw.
  - Coordinates: the vertex programs negate y, add the half-pixel offset (`uPixel`) and map z from [0, w] to
    [-w, w]. Render targets therefore hold Direct3D row 0 first, viewports and texture coordinates keep their
    Direct3D values, and only the present flips. Direct3D's clockwise is GL's counter-clockwise there.
  - Textures keep their Direct3D bytes. The render thread decodes and uploads a texture whose writes changed before
    a draw reads it:
    - BC1 becomes RGB565, or RGBA5551 when it has transparent texels;
    - BC2 and ARGB8888 become RGBA8.

    Partial mip chains use `GL_TEXTURE_MAX_LEVEL` on ES 3, and no mipmaps on ES 2.
  - Depths are renderbuffers (24-bit when available). A depth of another size than its target gets a private one
    (ES 2 can't attach it). `glDiscardFramebufferEXT` drops a depth after its last scene. No MSAA.
  - Shaders: `gles_shaders.cpp` holds GLSL ES 1.00 versions of every `shaders/*.cg` program, with the same variant
    defines.
  - `displayWidth()` / `displayHeight()` replace the 960x544 constants in the Windows layer. With `widescreen=on`,
    the back buffer is the display's size, its aspect kept between 4:3 and 2.4:1. `render_scale` (100, 75, 50)
    scales it down. `fit_4_3=pillarbox` (default) never stretches.
  - `main.cpp`: SDL start-up and paths. The data folder is `NFSU_DATA`; `nfsu.cfg`, `nfsu.log` and
    `registry.txt` are kept at `NFSU_CONFIG`.
  - On-screen keyboard (`src/platform/linux/ime.cpp`): a 10x4 grid of characters plus Aa, Space, Del and OK,
    drawn with a built-in 5x7 font. The device overlays it at the bottom centre, and keeps re-presenting while it's
    open even if the game sends no frames. `gamepad.cpp` passes it the pad through `ime::padKeys`:
    - D-pad or left stick: move (held directions repeat);
    - Cross: type; Circle: delete; Triangle: switch case; Square: space;
    - Start: confirm; Select: cancel.
  - **Still open in M2/M3:**
    - **Vert+ for screens narrower than 4:3:** the Vita's projection patch (`generate.py` PATCHES, 0x40DDCF) keeps
      the 4:3 vertical angle and scales `_11` by k = (h / w) / 0.75. That is Hor+ for wide screens, but cuts the
      sides when k > 1. Until it is changed, those screens get a 4:3 back buffer with bars above and below.
    - A program binary cache.
    - VBOs for static buffers in place of client arrays (a performance item, M5).
- **Build result (2026-11-26):** the full armhf build links: `nfsu.armhf`, 18.9 MB, needing only libSDL2 and
  libc/libstdc++, glibc 2.27 at most. The Linux runtime is built with `_FILE_OFFSET_BITS=64`, because 32-bit
  `readdir` fails with EOVERFLOW on file systems with 64-bit inode numbers (seen in Docker; possible on large cards).
- **Smoke test on the PC (`tools/smoke/`), as the earlier ports did it:**
  - The same code is built for 32-bit x86 (`-DNFSU_X86_TEST=ON`: `-m32`, SSE2 maths, 32-bit pointers as on
    armhf) and run natively in the `thug-portmaster-smoke-x86` image (Debian 12, i386 SDL 2 and Mesa GLES), on
    Xvfb.
  - The armhf binary under QEMU user emulation was tried first and dropped: 5–17 s per frame, so the menus are
    never reached.
  - ARM-only code has x86 fallbacks: the FPSCR reads (`jobs.cpp`, `scenethread.cpp`), `divideWide`
    (`recomp.h`), and the 64-bit MMX moves for i386 (`mmx.h`).
  - Test hooks, off by default:
    - `NFSU_SHOT_DIR` and `NFSU_SHOT_EVERY=N` write every Nth image as a PNG, read back from the display just
      before the swap;
    - `NFSU_KEYBOARD=1` maps the keyboard to the pad (arrows, Return Start, X Cross, C Circle, Z Square,
      S Triangle, Esc Select, Q/W L1/R1), so `xdotool` key scripts (`*.keys`) can drive the menus.
  - Build: `docker run --rm -v <repo>:/src -w /src --entrypoint sh thug-portmaster-smoke-x86 -c 'cmake -S . -B
    build-x86 -G Ninja -DNFSU_PLATFORM=linux -DNFSU_X86_TEST=ON -DCMAKE_LIBRARY_ARCHITECTURE=i386-linux-gnu
    -DCMAKE_C_FLAGS=-m32 -DCMAKE_CXX_FLAGS=-m32 && ninja -C build-x86'`.
  - Run: `docker run --rm --entrypoint sh -e SECONDS_=240 -e EVERY=60 -e KEYS=/src/tools/smoke/menus.keys -v
    <game>:/game-ro:ro -v <repo>:/src:ro -v <out>:/out thug-portmaster-smoke-x86 /src/tools/smoke/run-inside.sh`.
    Put `benchmark=on` in `<out>/nfsu.cfg` to go straight into a race.
  - Docker Desktop can't mount a removable drive, so the game folder must be on a fixed disk.
  - **Result (2026-11-26), PC evidence only:** every check below passed, with nothing wrong in the picture.
    - The EA bumper, THX logo and title screen render.
    - The profile manager renders its 3D garage and car, with the on-screen keyboard over it; Cross types.
    - A benchmark circuit race renders: scenery, the car with its lights and smoke, the minimap, and the whole HUD.
      It runs at 1,300–2,000 draws and 60–86k triangles per frame.
    - The fps there (~10 in races) is Mesa's software renderer on the PC and says nothing about the R36S.
    - The game data on the card is the Russian localisation ("Rus version: 1.4.0"); it isn't the port's doing.
- **`skip_intro=on`** (off by default): Start is tapped while a boot movie plays (`PSA`, the intro `e3_title`, the
  attract loop), so the title comes straight after the EA/THX bumper `na_boot`. That bumper can't be skipped: it
  covers the first load, during which the game ignores input. Without its file, the game stalls on black.
- **Package (2026-11-26):** `portmaster/` holds the launcher `NFSUG1.sh`, `port.json`, `gameinfo.xml`, the
  README and the shipped `nfsug1/nfsu.cfg` (`skip_intro=on`). The port folder is **`nfsug1`**, because the Knulli
  card already has another NFSU port in `ports/nfsu`. The launcher follows NFSHP2's, which is proven on that card:
  `PORT_32BIT=Y`, `/usr/lib32`, the three pad lines, `$GPTOKEYB2` without `-c`, `pm_platform_helper` and
  `pm_finish`. It points `NFSU_CONFIG` at the port folder; the cfg, log and registry live there, and saves go in
  `gamedata`.
  - `pm_lint.py`: 0 errors, 0 warnings, for the staged folder and the zip. The zip is 7.7 MB; the screenshot is the
    x86 smoke test's race, as a 46 KB JPEG.
  - **Installed on the R36S Knulli card** (`M:/roms/ports`, manual mode): `NFSUG1.sh` and `nfsug1/`. The card's
    `nfsu.armhf` has the build's SHA-256. The game data was copied from `ports/nfsu/gamedata` (the US 1.4
    no-DVD exe, Russian language files) into `ports/nfsug1/gamedata`; `ports/nfsu` is untouched.
  - **Not yet run on the device.**
  - **Reinstall (2026-11-26):** the card is used in an **Anbernic RG34XX** with Knulli (H700, 720x480, 3:2), not
    the R36S.
    - The first install was lost: the card came out before Windows had flushed it.
    - The card's exFAT free-space map was already damaged by earlier unsafe removals (`FOUND.000` and
      `FOUND.001`, 16 and 18 Nov). The reinstall was therefore written over six NFSHP2 files.
    - `chkdsk M: /F` (with the user's go-ahead) fixed the map and resolved the cross-links by copying. The six
      NFSHP2 files were then restored from the user's builds and verified, and every `nfsug1` file was re-verified
      byte for byte. Afterwards the card checks clean.
    - **Install rule:** flush (`Write-VolumeCache`), check with `chkdsk` (read-only), and remove the card only
      with Safely Remove.
  - The old `ports/nfsu` port (another NFSU recompilation, aarch64) and `NFSU.sh` were removed at the user's
    request. Its small files are in `E:\Downloads\nfsu-old-port-backup`, and its profiles live on in
    `nfsug1/gamedata/AppData`.
  - `nfsug1/gamedata` now combines:
    - the card copy's full data (movies, music, cars);
    - the user's **copy-protected retail 1.4 `Speed.exe`** (`bab6a896…`);
    - the original English language files from the user's install, replacing the card copy's Russian translation:
      `English.bin`, `LANGUAGE_ENGLISH.bin`, `LanguageTextures.bin`, `agree.eng` and `GLOBALA.BUN`;
    - the 17 files the card copy lacked (English speech, track streams).

    The x86 smoke test with exactly this set: the retail exe is detected as US 1.4 and the embedded exe is used;
    the intro skips; the menus are in English; a race runs.
- **First device run (RG34XX, Knulli, 2026-11-26 10:37–10:43), from `nfsu.log`:** device evidence, the build before
  the glyphs and the frame rate meter.
  - Start-up, as logged:
    - the retail exe is detected as US 1.4 and the embedded exe is used;
    - GLES 3.2 on the Mali-G31 blob (r20p0), 1024 vertex uniform vectors;
    - display 720x480, back buffer 720x480 with a 2D width of 0.8889 (Hor+ at 3:2), 812 MB free at start;
    - the pad is "Deeplay-keys", using the launcher's pad line; audio comes through SDL ALSA.
  - The intro is skipped, and the profile MANU is made with the on-screen keyboard; settings are saved.
  - The world effect is drawn, so it got into a race or the 3D front end.
  - The process was **SIGKILLed** 30 s after the last log line ("Killed" in `log.txt`). The user quit with
    Select + Start. The `$GPTOKEYB2 "nfsu.armhf"` line gives gptokeyb2 the process name, so it kills the game as
    soon as Select + Start are down, before the game's own 1-second hold (and its `quit:` log line) can act. Not a
    crash, and not memory. The same happens in NFSHP2, whose launcher line this is.
  - `Effect::SetFloat` / `SetVector` returned `D3DERR_INVALIDCALL` a few times (parameter handle 0x00e70060);
    the Vita does the same. Harmless so far.
- **Handheld button prompts and the frame rate meter (2026-11-26):**
  - `tools/glyphs_handheld.py` redraws the Vita glyph sheet's PlayStation glyphs as handheld ones, into
    `assets/glyphs_handheld.bin`:
    - B, A, Y, X in rings for the bottom, right, left and top buttons;
    - L1, R1, and L2 / R2 in place of the rear touch halves.

    Every glyph's size and place in the font textures stays the Vita's. Linux loads the sheet as `glyphs.bin`
    beside the binary (`button_prompts=handheld`, the default; `pc` keeps the keys). CMake copies it to the
    build folder.
  - Select + L1, or `show_fps=on`, toggles a frame rate meter in the top left corner:
    - it shows game frames per second and their average ms, updated every 0.5 s;
    - it is green at 29.5 fps and above, yellow at 19.5 and above, red below;
    - it is drawn by the device with the keyboard's 5x7 font (`ime::drawText`).
  - x86 smoke test: the meter shows. A profile made through the keyboard (QQQ) reaches Quick Race's car select,
    whose menu bar reads "A Back", "X Customize Car" and "B Next". Installed on the card and verified; the card
    checks clean.
- **Check passed on 2026-11-25:** the 101 runtime sources build for armhf with clang 15, with no errors or warnings:
  `docker run --rm -v <repo>:/src -w /src nfsu-portmaster-armhf sh -c 'cmake -S . -B build-armhf-check -G Ninja
  -DNFSU_PLATFORM=linux -DCMAKE_TOOLCHAIN_FILE=cmake/armhf-linux.cmake -DNFSU_RUNTIME_CHECK=ON && ninja -C
  build-armhf-check'`. Not compiled yet, because they need the generated code: `memmap.cpp`, `main.cpp`.

## Milestones

| # | Milestone | Needs the game? |
|---|---|---|
| M0 | `NFSU_PLATFORM=linux` CMake path, armhf toolchain, runtime check (`NFSU_RUNTIME_CHECK`) builds in the docker image | no |
| M1 | Linux platform layer: sync, threads, time, memory, log, files, audio, pad, exit combo | no (unit-checked on PC) |
| M2 | GLES device + GLSL shaders; boots to the menus | yes (`Speed.exe` 1.4 + data) |
| M3 | Races render correctly at 4:3, 16:9 and 1:1 (PC harness with `NFSU_SCREEN`) | yes |
| M4 | PortMaster package (`NFSU.sh`, port.json, README, gameinfo, licences), `pm_lint.py` clean, installed on the R36S | yes, plus your go-ahead for the device |
| M5 | Device measurement and the first optimisation round | yes |
