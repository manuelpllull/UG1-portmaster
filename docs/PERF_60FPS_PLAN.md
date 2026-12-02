# 60 fps without losing visual fidelity: options and plan

Handover document, written 2026-11-26. It lays out how the PortMaster build could reach 60 fps on the user's
**Anbernic RG34XX** (Knulli: Allwinner H700, 4x Cortex-A53 at 1.5 GHz, Mali-G31 MP2, 720x480, 1 GB) and the other
armhf handhelds, **without any visual change**. Read `docs/PORTMASTER_PLAN.md` for the port itself. Use the skill
`r36s-port-perf`: its method (measure on the device, find the limiting thread, estimate in ms, verify, keep an off
switch) applies to every item here.

## The constraint

The user wants 60 fps **without sacrificing visual fidelity**. So the following are **not** options, unless the
user asks for them later. Never make them defaults:
- `render_scale` below 100;
- a lower `car_reflection_interval` rate;
- motion blur off;
- shorter draw distance or LOD changes;
- lower texture resolution;
- fewer particles;
- skipping passes.

What is allowed: anything that draws **the same pixels** faster:
- fewer GL calls per draw, uploading data once per frame;
- better compiler output (PGO, LTO, code layout);
- threading;
- tile-friendly render-target handling.

Check every change with the x86 smoke test's screenshots before and after (pixel-identical menus; races identical
apart from timing-dependent motion).

## What is known, with its evidence kind

| Fact | Value | Evidence |
|---|---|---|
| Frame cap | **30 fps by default**: `frame_rate=30` shows each frame for 2 vblanks (`d3d9_device.cpp`). `frame_rate=60` exists (from the Vita port) | code |
| At `frame_rate=60` | `car_reflection_interval` **defaults to 2** (the six car-reflection cube faces over 2 frames, `main.cpp`). For full fidelity at 60, set `car_reflection_interval=1` in `nfsu.cfg` | code |
| Device run | starts, menus, profile, the 3D game; meter on. **No timing logged** (`timing_log` off) | device, 2026-11-26 |
| GPU and driver | Mali-G31, blob r20p0, OpenGL ES 3.2, 1024 vertex uniform vectors | device log |
| Display | 720x480; back buffer 720x480, Hor+ (2D width 0.8889). Refresh rate not logged yet | device log |
| Draws per frame | race: **1,300–2,000 draws, 60–86k triangles**; menus: 40–150 | x86 smoke test (same game code, so the same draw counts; no timing value) |
| Vita reference | ~30 fps in races on a Cortex-A9 at 444 MHz, with most of the hot game code already native (cull, draw, flush, particles, physics, scene thread…) | upstream README |
| Mali driver cost per draw | 22–34 µs on the R36S (A35 at 1.3 GHz) in the user's NFSU2 / NFSMW ports | skill `core/cost-model.md`; other ports, other layer |

### What that suggests (estimates, to be confirmed by step 0)

- **Render thread:** 1,500 draws x ~20 µs ≈ **30 ms per frame**, nearly twice the 16.7 ms budget. On GL, draw
  submission is single-threaded: the Vita spread it over two cores with GXM command lists, which GL can't do. **This
  is the probable limiting path.**
- **Game thread:** the Vita's ~33 ms on an A9 at 444 MHz scales to roughly 9–12 ms on an A53 at 1.5 GHz (similar
  per-clock speed, 3.4x the clock). It probably fits; measure it.
- **GPU:** unknown. 720x480 is less than the Vita's 960x544, but the game draws a car-reflection cube (6 faces),
  a planar road reflection and motion-blur filters each frame.

## Step 0: measure on the device (do this first; everything below depends on it)

1. **Add the missing measurements** (log only, no behaviour change):
   - the display's refresh rate at start-up (`SDL_GetCurrentDisplayMode`, `refresh_rate`);
   - render-thread time split into: draw submission (`drawFrame`), present, and `SDL_GL_SwapWindow`. Today the
     `perf:` line's `render` counter covers draw + present + swap, and `flip` is the swap;
   - GL calls per frame and per draw (count in the state-cache wrappers);
   - optional `gpu_probe=on`: `glFinish()` before the swap every Nth frame, timed, to estimate GPU time.
     Off by default: it stalls the pipeline.
2. **Run a fixed benchmark** with `nfsu.cfg`:
   ```
   skip_intro=on
   frame_rate=60
   car_reflection_interval=1
   timing_log=on
   benchmark=on
   benchmark_seconds=60
   benchmark_exit=on
   ```
   (`benchmark` is the Vita port's automatic race: the AI drives the player's car on a fixed track and seed, and it
   logs `bench: summary` with fps, avg, p99 and the share of frames over budget.)
   Run it 3 times, with the device at a similar temperature. Collect `ports/nfsug1/nfsu.log` from the card.
3. **Read the `perf:` lines** (game, wait, render, flip, calls/frame) and the summary. Decide the limiting path:
   - render ms > game ms: the render thread (expected);
   - game ms > 16.7: the game thread too;
   - `gpu_probe` shows the GPU busy for most of the frame: GPU-bound.

## Options (no visual change), with estimated savings

Savings are **estimates** until measured (skill rule). R = render thread, G = game thread, P = GPU.

| # | Item | Path | Estimated saving | Effort (0–10) | Risk | Notes |
|---|---|---|---|---|---|---|
| R1 | **Upload each frame's vertex arena once**, into a streaming VBO (`glBufferSubData` / orphaning, or `glMapBufferRange` on ES3), and draw from offsets in it. Give `BufferStorage` (game vertex and index buffers) **real VBOs**, re-uploaded only when `writes` changes | R | large: today every draw passes **client arrays**, so the Mali driver scans the indices for their range and copies the vertices **on every draw**. Plausibly 30–50% of per-draw cost | 5 | low (same data) | `gles_device.cpp draw()`. Keep client arrays behind `gles_vbo=off` |
| R2 | **Upload each frame's constants once**, into a uniform buffer, and give each draw its block with `glBindBufferRange` (GLSL ES 3.00 `uniform` blocks). Each `render::*Constants` struct is already one contiguous float block; keep the field names with `#define`s | R | large: today each draw makes 1–9 `glUniform4fv` calls plus `uPixel`. One upload per frame, then one bind per block per draw | 6 | medium: shaders move to GLSL ES 3.00; block offsets must follow `GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT` (copy into an aligned staging array if needed) | keep the ES 2 path for drivers without ES 3 (`gles_ubo=off`) |
| R3 | **Vertex array objects** per (program attribute set, layout, buffer) | R | medium: replaces 3–6 `glVertexAttribPointer` and enable/disable calls per draw with one bind | 3 | low | ES 3 |
| R4 | Count consecutive draws with an **identical state** and the same buffers, then merge them into one `glDrawElements` (index ranges joined) | R | unknown; measure the count first. Burnout 3 merged under 1% (skill `tried-and-failed.md`) | 4 | medium (order) | only if the count shows it |
| R5 | **Program binary cache** (`glGetProgramBinary`, keyed by source hash) | R (hitches) | removes first-use link hitches; no steady-state fps | 2 | low | like the NFS ports' cache |
| R6 | **Presenter thread**: swap on its own thread, so the render thread starts the next frame while the swap waits for vblank | R | up to the swap wait, if the render thread waits there (NFS measured 17–19 ms in SwapWindow before theirs) | 4 | low–medium | only if step 0 shows swap waits on the limiting path |
| P1 | **Port the GXM renderer's scene planning** (`gxm_render.cpp planFrame`): carry a colour-clear-only scene to the next scene on the same target, and `glInvalidateFramebuffer` colour and depth when a scene overwrites them fully. Mali must otherwise reload tiles from memory | P | GPU bandwidth; matters only if GPU-bound | 4 | low | depth discard after the last use is already done |
| P2 | Skip the black clear plus full-screen blit of the present when the back buffer has the display's size: render scene 0 straight into the default framebuffer, flipped by the projection | P, R | one full-screen pass (~0.3–1 ms GPU) | 5 | medium (y-flip of the default FBO) | only if GPU-bound |
| G1 | **ThinLTO + PGO** for the armhf build (the Vita build has both: `cmake/clang.cmake`; the Linux build uses neither). Profile with the x86 smoke test, or better an instrumented armhf run on the device | G, R | the Vita's notes credit PGO with noticeable gains; typical 5–15% CPU | 4 | none (build only) | skill `core/build-and-layout.md` |
| G2 | **Hot-code layout** of the 18.9 MB binary (skill `playbooks/hot-code-layout.md`) | G | a few %: i-cache and iTLB pressure on in-order cores | 3 | none | after a device profile |
| G3 | **Device profile of the game thread** (perf, or sampling), then native rewrites of the top functions with verify modes, as the Vita port did | G | depends on the profile | 6+ | needs verify modes (skill `core/recomp-patterns.md`) | only if the game thread is over budget |
| G4 | Check the core layout on 4 cores: game on core 1, render on 2, jobs on 2/3, audio on 3, Linux on 0. Is the render thread sharing a core with job workers? | G, R | removes preemption of the limiting thread | 1 | low | `src/platform/linux/cores.cpp`; settings `use_core3`, `core3_tasks` |

### Not options (fidelity), for the record

`render_scale`, `car_reflection_interval` above 1, motion blur off, draw distance or LOD, texture size, particles.
List them to the user only as explicit trade-offs if 60 fps is out of reach otherwise (skill `workflows/tradeoff.md`).

### If the per-draw floor stays above budget

If, after R1–R3, `draws per frame x µs per draw` still exceeds ~14 ms in races, then item-by-item work has hit its
ceiling (skill `core/routes.md`, "plateau signals"). The remaining route without visual loss is to **remove draws**:
- merging static world geometry per section offline: route B, a native world renderer fed by a generator. Large
  effort, and the look must be matched exactly;
- or **instancing** repeated props.

That is a route decision for the user, not a default: present it with skill `workflows/route-decision.md`. The
honest alternatives are 30 fps steady with spare time, or 60 in menus and lighter races.

## Recommended order

1. **Step 0** (measurement only). Device baseline at `frame_rate=60`, `car_reflection_interval=1`.
2. **R1 + R3** (VBOs, frame vertex upload, VAOs) behind `gles_vbo`. Smoke-test pixel equality, then measure on
   the device.
3. **R2** (uniform buffers) behind `gles_ubo`. Same checks.
4. **G1** (ThinLTO + PGO), if the game thread or the render thread's own CPU is near budget.
5. Re-measure, then decide: R6 / P1 / P2 if the numbers point there, else the route question above.

Each step: one change set, its own off switch, smoke screenshots compared with the previous build, a 3-run device
benchmark, and the results recorded in `docs/PORTMASTER_PLAN.md` (Progress) with the evidence kind.

## Progress

- **2026-11-26: R1 (vertex and index data in GL buffers) and R2 (constants in uniform buffers) are in, both on by
  default, each with an off switch.** Not measured on the device yet.
  - **`gles_vbo`** (`gles_device.cpp bufferOf`, `uploadFrameData`):
    - each frame's vertex arena (user-pointer draws) goes into the slot's GL buffer in one `glBufferData`;
    - each game vertex or index buffer (`render::BufferStorage`) gets its own GL buffer, re-uploaded whole when
      its `writes` count changes. The layer's `Buffer::Unlock` is the only writer, and it counts every in-place
      write;
    - draws pass offsets in those buffers, and fall back to client memory for any other pointer;
    - a registry of buffers by address (`buffers`, under `buffersLock`) maps the draws' pointers.
  - **`gles_ubo`** (ES 3 only):
    - the shaders become GLSL ES 3.00 (`gles_shaders.cpp toEs3`), with each program's constants in a std140 block
      (`VertexConstants` on binding 0, `FragmentConstants` on binding 1). Each block is laid out exactly as its
      `render::*Constants` struct, padding over gaps;
    - each frame's blocks are copied once into the slot's uniform buffer at `GL_UNIFORM_BUFFER_OFFSET_ALIGNMENT`
      (deduplicated by offset), and uploaded in one `glBufferData`;
    - each draw binds its ranges with `glBindBufferRange`, only when they change;
    - block members are `highp`: in fragment programs that is at least the old uniforms' precision.
  - GL errors are now checked once per frame (the first 16 are logged).
  - **x86 smoke test, PC evidence:**
    - no shader compile or link errors, and no GL errors;
    - the benchmark race renders correctly (world, car, reflections, HUD), and so do the menus, the profile screen
      with the keyboard, and car select.

    Pixel equality between the on and off settings can't be measured from separate runs: two runs of the same
    build differ just as much (animation timing).
  - **Installed on the card** with the card's `nfsu.cfg` kept, plus a 60 fps test block: `frame_rate=60`,
    `car_reflection_interval=1`, `timing_log=on`, `show_fps=on`. The previous log is kept as `nfsu.prev.log`.
- **Device result of R1 + R2 (RG34XX, 2026-11-26, `frame_rate=60`, free driving):** no gain; the user saw the
  same or worse fps.
  - The menus run at 59 fps.
  - Races run at 20–34 fps: 1,600–2,500 draws, frame = render 35–50 ms, game thread idle-waiting.
  - **The render thread is CPU-bound:** `cpu render` 33–49 ms per frame, the same as its wall time, with the swap
    at 0.1 ms. That is about 20 µs of render-thread CPU per draw, so the GPU is not the limit.
  - **Not yet known:** how that time splits between the D3D layer's `frame->resolve` (state resolution on the
    render thread) and the GL calls.
- **Instrumented build installed (2026-11-26).** With `timing_log=on`, a `gles: per frame:` line every 120 frames:
  - resolve ms; draws ms with µs per draw inside the draw call and µs of setup;
  - uploads (arena, constant and buffer KB); present and swap;
  - program changes, texture binds, sampler sets and block binds.

  Two temporary Ports entries run the automatic benchmark race (track 1001, AI driver, 60 s, exits by itself)
  with their own settings and logs:
  - `NFSUG1 Bench.sh` (`bench/new/`): the new paths;
  - `NFSUG1 Bench Old.sh` (`bench/old/`): `gles_vbo=off`, `gles_ubo=off`.

  Remove both entries once measured.
  - The card's exFAT free-space map was damaged again after use on the device. `chkdsk /F` repaired it, with no
    cross-links. Game data and NFSHP2 were re-verified, and the card checks clean.
- **Benchmark A/B on the device (RG34XX, 2026-11-26).** Automatic race, track 1001, 60 s, `frame_rate=60`,
  `car_reflection_interval=1`, one run each. Device evidence:

  | | old paths (`gles_vbo=off`, `gles_ubo=off`) | new paths (R1 + R2) |
  |---|---|---|
  | average fps | **30.39** | 28.98 |
  | frames over 33.4 ms / 41.7 ms | 41.5% / 7.6% | 51.8% / 14.0% |
  | draws per frame | 1,130–1,840 | 1,030–1,600 |
  | inside the GL draw call | 13.8–14.4 µs | 13.1–13.5 µs |
  | our setup per draw | 8.3–9.2 µs | 9.4–10.4 µs |
  | uploads per frame | 0 | 1.7–2.7 ms (arena 60–100 KB, constants 90–130 KB) |
  | resolve (D3D layer) | 0.8–1.3 ms | 0.8–1.1 ms |
  | present + swap | 0.5 ms | 0.5 ms |

  - **R1 + R2 lose about 1.4 fps.** They save under 1 µs per draw call and add 2–3 ms of uploads, and the
    uniform-block binds (1.3 per draw) add setup.
  - **The cost is per draw:** about 22–24 µs each, of which ~14 µs is inside the Mali driver's draw call and
    ~9 µs is our setup plus the GL state calls around it. Resolve, present and swap are small. The game thread
    waits for the render thread.
  - At 1,300 draws, 60 fps needs ≤ 12.8 µs per draw in total: **less than the driver's draw call alone.** Making
    each draw cheaper is not enough; heavy scenes also need fewer draws, or draws submitted from two threads.
- **Setup trims (2026-11-26), installed, not measured on the device yet.**
  - `gles_vbo` and `gles_ubo` now default **off** (the A/B above).
  - Uniforms: each program keeps a shadow of the values each field last received, and `glUniform4fv` goes only
    to fields whose values changed.
  - Vertex inputs: a cache per location (pointer, buffer, format, stride) skips repeated `glVertexAttribPointer`
    calls. The missing inputs' constant (0, 0, 0, 1) is set once per location.
  - x86 smoke (PC, call counts only), per draw: 0.99–1.16 uniform calls (0.84–0.95 skipped), 0.06–0.10 attribute
    pointer calls (1.44–1.46 skipped). The race renders correctly.
  - **New measurement:** draws per frame by pass (`gles: per draw: … by pass:`). On the PC, in the benchmark race:

    | pass | draws per frame |
    |---|---|
    | main view, a 640x480 target | 735–937 |
    | **road reflection, 320x240** | **400–670** |
    | **car environment cube, 128x128** | **140–210** |
    | back buffer, no depth (HUD, 2D, filters) | ~135 |

    **The two reflection passes are ~40% of the draws.** That is the share a second GL context on another core
    (option 2) could draw in parallel. Draw counts come from the game code, so they hold on the device;
    confirm with the device log.
  - The card's `NFSUG1 Bench.sh` now runs the default path. `NFSUG1 Bench Old.sh` is removed, and the earlier
    runs' logs are in `ports/nfsug1/bench/results/` (`1-vbo-ubo.log`, `2-before-trim.log`).
- **Device result of the trims (RG34XX, 2026-11-26, same benchmark race):** **31.18 fps** (30.39 before), with
  35.9% of frames over 33.4 ms (41.5% before) and 4.7% over 41.7 ms (7.6% before). The user saw it as "better,
  still far from 60".
  - Per draw: 13.3–13.7 µs inside the draw call (unchanged) and 8.2–8.9 µs of setup (−0.3 µs). The calls went
    down, to 1.0–1.3 uniform calls and ~1.5 attribute pointer calls per draw. The time barely did: **the
    remaining setup is not in those calls**.
  - Draws per frame by pass on the device:

    | pass | draws per frame |
    |---|---|
    | main view, 720x480 | 640–1,020 |
    | car environment cube, 128x128 | 220–375 |
    | road reflection, 320x240 | 60–310 |
    | HUD and 2D | ~130 |

    The reflection passes are 25–40% of the draws.
  - **Conclusion:** 22 µs per draw on one thread caps this race at about 30–35 fps. Trimming the GL calls is done:
    the cost is in the Mali driver's draw call (13.5 µs, fixed) and in per-draw work around it.
- **Options left (no visual change), for the user to choose:**
  1. **Pipelined reflections on a second GL context:** draw frame N's environment cube and road reflection on
     another core while the main thread draws frame N−1's main view, HUD and present.
     - Within one frame the main view needs that frame's reflections first, so the overlap has to be across frames.
       This needs double-buffered reflection targets inside the device (the texture written in frame N is the
       one frame N samples), so the picture is unchanged.
     - Estimate: the main thread keeps ~60–75% of the draws, so ~22–27 ms, about **37–45 fps** in this race.
       Not 60.
     - Large effort; risks in the sync and in textures that carry from frame to frame (motion blur, cube faces
       updated over several frames).
     - Check first that the GPU has the headroom: GPU time per frame was never measured. A `glFinish` probe every
       Nth frame would show it.
  2. **Fewer draws:** a native renderer for the static world (route B, skill `core/routes.md`). The only route
     that reaches 60 in heavy scenes. Very large, and the world's look must match exactly.
- **Pipelined reflections, first device run (RG34XX, 2026-11-26), same binary both ways:**

  | | serial (`NFSUG1 Bench`) | pipeline (`NFSUG1 Bench Pipeline`) |
  |---|---|---|
  | benchmark | 31.05 fps, avg 32.2 ms, p99 50.8 ms | no summary: the run ended without one (see below) |
  | 2 s windows in the race | 30–35 fps | 29–38 fps, except two windows of 5.5 and 8.0 fps with a 9.1 s frame each |
  | render CPU per frame | 28–32 ms on one core | main 12–15 ms + second context 18–21 ms |
  | game thread per frame | 28–35 ms, of it 14–16 ms blocked on the lock the game's main thread holds | the same: 27–35 ms, 11–16 ms of it blocked |

  - **The split works on the Mali blob:** no crash, and the reflections were drawn on the second core in 120 of
    120 race frames (7 scenes, 300–1,000 draws).
  - **The render thread is no longer the limit; the game thread is.** Each frame is game work plus ~11–16 ms
    blocked on the lock the main thread holds. So this change alone gives a few fps at most, and 60 needs the
    game thread at 16 ms as well.
  - **Two ~9 s freezes:** in each, one render thread burned CPU (`cpu render 167 ms`, then `render2 115 ms` per
    frame). The blob's `glWaitSync` spins on the CPU, and a fence from the other context did not signal for ~9 s.
    The cross-context waits are now CPU waits (`glClientWaitSync` in 50 ms slices, a log line after 1 s), so
    neither context's GPU queue waits on the other's. Smoke test: the race completes, with no slow fence wait
    and no GL error. Not yet measured on the device.
  - The test lock (`NFSU_GLES_LOCK`) now also covers the fence waits and the swap: on llvmpipe both flush or map,
    and so scan the other context's scene.
- **Pipelined reflections, second device run (CPU fence waits), 2026-11-26:**

  | | serial | pipeline |
  |---|---|---|
  | benchmark | 31.08 fps, avg 32.2 ms, p99 51.6 ms | **25.09 fps**, avg 39.9 ms, p99 78.1 ms |
  | main render per frame | 26–36 ms | 29–32 ms wall (18–24 ms CPU): ~10 ms is the wait for the second context's fence |
  | second context per frame | — | 40 ms wall, 17 ms CPU: the rest is the wait for the main context's fence |

  - No freezes, and the summary printed. One `glClientWaitSync` returned `GL_WAIT_FAILED` (frame 1450); the
    frame went on.
  - **Verdict: not worth keeping on.**
    - Server-side waits (`glWaitSync`) overlap the two contexts, but the Mali blob spins on them and froze for
      ~9 s twice.
    - CPU waits make each context wait for the other's GPU work, so the overlap is gone and the frame is slower
      than serial.
    - Even the best case (the first run's normal stretches, 29–38 fps) was capped by the game thread.
  - `gles_pipeline` stays off by default. The serial path's numbers are unchanged: 31.08, 31.05 and 31.18 fps
    across the last three builds.
  - **Correction: the game thread is probably not the limit.**
    - The game runs on the process's main thread: `lock held: main` is the game itself holding the lock,
      15–18 ms per frame.
    - Its "blocked other" 11–16 ms is time without the lock. The largest part is likely the wait for a free frame
      slot: `d3d9_device.cpp` `Device::frame()` releases the lock around `beginFrame`, i.e. back-pressure from the
      render thread. That wait was only timed with `hitch_log`, so the perf line's `fence 0.0` meant "not
      measured", not zero.
    - If so, the game's own work is ~16–17 ms per frame, and rendering is still the limit.
    - The release is now labelled `swap` in `perf: game blocked`.
    - **Confirmed on the device (serial bench, 30.44 fps, 2026-11-26):** `swap` 12.8–21.0 ms and `other` 0.0 per
      frame, against the game holding the lock 12.8–15.6 ms. The game waits for the render thread for about half
      of every frame.
    - Its own work fits a 60 fps frame. **The render thread's per-draw cost is the limit**, as before the
      pipeline work.
- **Draw merging potential (measured 2026-11-26 on the x86 smoke race; the draw stream is the game's, the same on
  the device):**
  - A timing-log counter compares each draw with the one before it in its scene. Two draws are "joinable" when
    state, viewport and constant values are all equal and both are triangle lists, so one GL draw could do both
    without a visible change.
  - Result, per frame in the race (2 s windows):

    | draws | joinable | of them on the same vertices | vertices to copy | state differs | only vertex constants differ | strips or fans |
    |---|---|---|---|---|---|---|
    | 1,100–1,900 | 80–135 (6–11%) | 13–31 | 0.9–1.6 MB | 300–610 | 360–1,060 | 140–190 |

  - **Verdict: plain merging is not worth building.** At ~22 µs a draw it saves ~2–3 ms, and most of those
    draws need ~1.5 MB of vertices copied per frame, which would eat most of the gain on the A53 cores.
  - **The large group is draws with equal state whose vertex constants differ** (per-object transforms,
    360–1,060 per frame). Merging them needs constant-array batching:
    - each draw's constants go into a uniform-array slot;
    - the vertices are copied into one buffer with a slot index per vertex;
    - the shaders pick their constants by that index.
    That is a renderer-sized change (every vertex program, vertex copies of several MB per frame).
- **Setup on another core: `gles_split=on` (2026-11-26, off by default).**
  - **Design** (`gles_device.cpp`):
    - A helper core runs the draw path with a thread-local GL table whose entries record calls into a stream
      (`#define gl (*t_gl)`).
    - Programs, uniform values, textures, samplers, uploads and targets become operations the render thread
      resolves while it replays. Programs are linked, textures uploaded and framebuffers made at first use, in draw
      order.
    - The render thread replays while the helper is still planning further into the same frame.
    - Sampler objects replace texture parameters.
    - Each side forgets its GL state cache around a replay.
  - **x86 smoke race:**
    - the plan takes 0.2–0.44 ms per frame (135–287 KB);
    - the replay waits 0.07 ms for it;
    - no GL errors, and the screenshot matches.
  - The PC plan cost suggests most of the device's ~10 µs of setup per draw is inside the GL state calls, not our
    logic. Replay keeps those calls, so the saving could be small.
  - **On the card:** `NFSUG1 Bench Split.sh` (`bench/split/nfsu.cfg` = the bench settings + `gles_split=on`), against
    `NFSUG1 Bench.sh` on the same binary.
  - **Device result (RG34XX, 2026-11-26), the first gain since the trims:**

    | race | serial | `gles_split` |
    |---|---|---|
    | benchmark | 30.18 fps | **32.76 fps (+8.5%)** |
    | frames over 33.4 ms | 43.0% | 22.3% |
    | missed a 30 fps vblank | 8.5% | 2.7% |
    | p99 frame | 53.5 ms | 48.6 ms |
    | render thread `draws` per frame | 30.7 ms | 28.8 ms (replay 24.5–35.8 ms) |
    | helper core | — | 1.7–3.0 ms of planning |

    - The plan is 160–270 KB per frame, and the replay waited 0.07–0.18 ms for it.
    - As the PC run suggested, our own per-draw logic was only ~2 ms of the frame. The rest of the render thread is
      the GL calls (inside the draws ~18 ms; state calls ~8 µs per draw).
  - **Second run, with the frame resolve (~1 ms, no GL) on the helper before planning:**
    - 31.95 fps against 31.03 serial;
    - missed vblanks 3.6% against 8.2%;
    - the two serial runs measured 30.18 and 31.03 fps, so the noise is about ±1 fps.
    - The resolve brought nothing: the replay now waited 1.2–1.45 ms per frame for the plan, which can only start
      after the resolve.
  - **Third version:** the helper resolves each frame as soon as the game submits it, while the render thread
    still replays the frame before, so a plan starts at once.
  - **Third version on the device (RG34XX, 2026-11-26), the best result of the 60 fps work:**

    | race | serial | `gles_split` |
    |---|---|---|
    | benchmark | 30.20 fps | **33.22 fps (+10%)** |
    | frames over 33.4 ms | 43.5% | 20.7% |
    | missed a 30 fps vblank | 7.7% | 2.3% |
    | over 50 ms | 1.9% | 0.3% |
    | p99 frame | 53.4 ms | 47.4 ms |
    | render thread `draws` per frame | 31.2 ms (+1.2 ms resolve) | 29.5 ms |
    | helper core | — | resolve 1.4–1.9 ms + plan 2.3–2.9 ms |

    - The replay waits 0.08 ms per frame for the plan.
    - Across the three device runs, `gles_split` beat serial by 3–10% every time, with a third as many missed
      vblanks.
  - **On by default since 2026-11-26** (`gles_split=off` turns it off; listed in `portmaster/README.md` and,
    commented out, in the shipped `nfsu.cfg`).
    - Checked on the x86 smoke test with the default build: intro movies, the menus with the handheld prompts, a new
      profile typed on the on-screen keyboard, and the benchmark race. No GL errors, and the images are correct.
    - Installed on the card. `NFSUG1 Bench` now runs with it too; a serial comparison needs `gles_split=off` in
      `bench/new/nfsu.cfg`.
  - **Texture decoding on the helper too (2026-11-26):**
    - `uploadTexture` is split into `decodeTexture` (no GL, any thread) and `uploadLevels` (GL).
    - Right after a frame's early resolve, the helper decodes the uploads that frame's draws need, into staging per
      frame slot (24 MB budget). It skips textures another slot already decoded at the same writes, and stops as
      soon as the render thread asks for a plan.
    - The plan hands the render thread the decoded levels (`SpUpload`). It decodes late only when the game wrote the
      texture again.
    - Textures that are uploaded and unchanged no longer get a prepare operation each frame. Each one used to make
      the planner forget unit 0's binding, which cost extra binds.
    - x86 smoke race: 0.04–0.86 decodes per frame on the helper, about as many uploads handed to GL (0.01–0.14 ms on
      the render thread), no GL errors.
    - On the card: `NFSUG1 Bench` now has `gles_split=off` (the one-core reference), `NFSUG1 Bench Split` the
      default.
    - **Device (RG34XX, 2026-11-26):**

      | race | one core | split + decoding on the helper |
      |---|---|---|
      | benchmark | 30.29 fps | 33.26 fps (the previous split run: 33.22) |
      | missed a 30 fps vblank | 7.2% | 2.5% |
      | p99 frame | 53.3 ms | 47.3 ms |
      | worst frame | 139.8 ms | **86.0 ms** (the previous split run: 134.0) |

      - The average is unchanged: the helper decodes 0.3–0.6 textures per frame, and the render thread's upload
        work is 0.1–0.4 ms.
      - The worst hitch fell by a third: the streaming bursts no longer decode on the render thread.
  - **Graphics options (2026-11-26):** the PC game's options are in Options, Display, Configure Graphics Card
    (`PC_graphics.fng`, `PC_Customize_Graphics.fng`).
    - **Row tags.** The row titles of Customize Display Settings carry what they cost most here: `(CPU)` for draws,
      `(GPU)` for pixels, `(CPU+GPU)` for both. They are appended to their `PC_*` language strings (`display.cpp`
      `applyRowTags`).
    - **Draw Distance (new):**
      - kept in the FOG slot, which no game code reads, with its limit raised to 6;
      - shown in the Animated Texture row, because the game's Fog row is hidden by its package and could not be
        shown again;
      - in the culler (`cull.cpp`), an object goes once its size on screen × *s* falls below its last level of
        detail's threshold. Small and medium objects go at *s* of their distance; buildings, the road and the skyline
        stay;
      - `draw_distance=NN` in the cfg overrides it;
      - x86 race at 50%: 6–9% fewer GL draws, and the picture is hard to tell apart.
    - **Tried and dropped: a cut by distance.**
      - Instances drawn per culler call lie at 0–500 and 1500–2500 units (measured).
      - By the instance's origin, 50% removed 20% of the draws, but the road surface went with them: large pieces
        such as road sections and the skyline have far origins and reach the camera.
      - By the distance to the instance's box, nothing was removed.
      - So this game has no far scenery that a draw distance can drop cleanly.
  - **Static geometry in GPU buffers: `gles_static=on` (2026-11-26, off by default, needs `gles_split`).**
    - The planner records one `SpStaticDraw` op for a draw whose vertices and indices lie in buffers the layer
      wrote once, in place of the vertex pointer calls.
    - The render thread uploads each such buffer once, through `GL_COPY_WRITE_BUFFER`, again if the layer writes it.
      It keeps one vertex array object per (vertex buffer, index buffer, layout, inputs), with offsets from the
      buffer's start, and draws with `glDrawElementsBaseVertex` (ES 3.2).
    - Client-array draws stay in vertex array 0; the replay binds 0 again before any of their ops.
    - Vertex arrays are deleted before their buffers.
    - x86 smoke race: 561–1,005 draws per frame from GL buffers, 255–468 vertex array binds, 360–509 vertex arrays
      in all, a few KB uploaded per frame after warm-up, no GL errors. The race, the garage car and the menus look
      as before.
    - **First run on an R36S (RK3326, Mali blob r13p0, DArkOS; 2026-11-26), same binary:**

      | race | default (`gles_split`) | `gles_static=on` |
      |---|---|---|
      | benchmark | 21.88 fps | **23.57 fps (+7.7%)** |
      | average / p99 frame | 45.7 / 74.1 ms | 42.4 / 70.3 ms |
      | missed a 30 fps vblank | 65.8% | 51.8% |
      | time inside each draw call | 18.9 µs | 16.3 µs |
      | render thread `draws` per frame | 34.0 ms | 31.9 ms |

      - The R36S is ~40% slower per draw than the RG34XX: an older blob (r13p0 against r20p0) and slower A35
        cores.
      - The game thread holds the lock 18–20 ms per frame (15–17 on the RG34XX), then waits for the render
        thread.
      - The swap file turned on (`swapon` warns about the file's permissions on exFAT, harmlessly).
      - **A stable 30 fps on the R36S needs ~10 ms off the average frame, and ~35 ms off the p99.** Nothing left
        that keeps the picture is that large. It needs fewer draws from the game's own graphics settings (a
        handheld preset).
  - **Graphics presets for the R36S (2026-11-26).** The user's target: Details **medium** at 30 fps in the worst
    case on the R36S.
    - The game's Details preset is guest `0x410ED0` (`edx` = level 0..3). It writes every display option and
      PERFORMANCE `[0x736334]`.
    - The slider shows level + 1 bars: low 0, medium 1, high 2. Level 3 ("max") is what the game picks for a fast
      PC; it shows as high, with motion blur and light streaks on.
    - **Display options by address:**
      - car reflection update rate `0x700E74`: 0 none, 1 one face a frame, 3 all six;
      - car reflection detail `0x700E78`, world reflection `0x700E7C`, shadow `0x700E80`, car lighting `0x700E84`;
      - damage `0x700E88`, crowds `0x700E8C`, road reflection `0x700E90`, fog (Draw Distance here) `0x700E94`;
      - motion blur `0x700E98`, light streaks `0x700E9C`, light glow `0x700EA0`, animated textures `0x700EA4`;
      - particles `0x700EA8`, depth of field `0x700EAC`, world LOD `0x700EB0`, car LOD `0x700EB4`.
    - `graphics_preset=low|medium|high|max` (cfg) applies the level after the game's own default pick (native
      `sub_410a00`), so it covers benchmarks and new profiles; saved profiles keep their settings.
    - **x86 smoke race, `gles_static=on`:** medium draws 454–860 per frame against 788–1,521 at the game's default
      (−40–45%).
    - **Picture at medium:** no headlight glow on the road, no car shadow, fewer street lights, a simpler road
      reflection; the city and skyline stay.
    - **R36S estimate:** the render thread at ~25 µs per draw would fall from ~32 ms to ~18–21 ms, below the game
      thread's 18–20 ms.
    - **R36S device runs (2026-11-27, `bench-logs/r36s-2026-11-27/`):** 60 s race, `frame_rate=60`,
      `gles_static=on`.

      | Preset | fps | avg | p99 | max | over 33.4 ms | over 41.7 ms | over 50 ms |
      |---|---|---|---|---|---|---|---|
      | game default (11-26) | 23.57 | 42.4 ms | 70.3 | 295 | 84.8% | 51.8% | 13.4% |
      | medium | 39.90 | 25.1 ms | 43.9 | 175 | 4.8% | 1.4% (34) | 0.3% (6) |
      | low | 44.18 | 22.6 ms | 42.0 | 173 | 2.8% | 1.0% (27) | 0.2% (6) |

      - **5 s windows at medium:** 28.3–51.0 fps. The worst is the last window: 1,108 calls, render 35.4 ms
        (max frame 175 ms). The first window, the race start, reaches 84 ms.
      - **Render thread per 2.5 s window at medium:** draws 7.9–20.0 ms for 324–974 draws (~15 µs in each call plus
        ~6 µs of setup), present 0.6 ms. Its CPU is 11–25 ms per frame.
      - **The 8–10 ms swap is vblank waiting, not GPU work.** In the 324-draw window, draws 8.0 + present 0.5 +
        swap 8.1 = 16.6 ms, exactly one vblank. At `frame_rate=60` every frame over 16.7 ms waits for the next
        vblank.
      - **Game thread:** ~11–15 ms of work, then blocked 5–21 ms waiting for the render thread.
      - **Low vs medium:** in the heavy windows both still draw ~900–1,000 calls. Low buys little where it matters.
    - **Reading for 30 fps:** the shipped default is `frame_rate=30` (swap interval 2). The render thread's work
      tops out at ~21 ms per frame in the worst 2.5 s window, against 33.4 ms, so the average holds 30 with ~12 ms
      to spare.
      - The misses are isolated spikes: 34 frames over 41.7 ms and 6 over 50 ms in 60 s (from 1,000+ before).
      - Their cause is not in the 5 s averages.
    - **Next:** `NFSUG1 Bench Medium 30` (installed 2026-11-27): the whole 2-lap race at `frame_rate=30` with
      `hitch_log=on`, which logs every present over 41.7 ms with its render-thread parts. It names the spikes to
      remove.
    - **Hitch log for the GLES renderer (2026-11-27).** Until now it only reported program creations, so every
      render-thread spike showed as `render_thread_rest`. It now reports:
      - `plan`: waits for the split plan;
      - `programs`: program creation;
      - `tex waits`: texture and static buffer uploads to GL, and GL garbage deletes;
      - `scenes`: the draws and the present;
      - `swap`: a new part and cause.

      A PC run checks that they add up: scenes 65.4 + swap 21.4 = render 86.9 ms.
    - **Shader cache (`gles_programs.bin` beside the log, the stub `usePrograms` implemented).** Every program
      linked is listed with the driver's binary (`glGetProgramBinary`). At start-up the render thread links the
      listed programs before the first frame (`glProgramBinary`, or the source when the stamp of build, driver and
      constant layout differs). A writer thread rewrites the file at most every 5 s and at shutdown.
      `gxm_program_list=off` turns it off.
      - PC evidence: the game uses only **7 programs**. The first run created 1 of them after the race start. The
        second run linked all 7 from binaries in 4 ms.
      - So on the device it can remove at most a spike or two at the first race start, not the ~34 a minute. The
        timing log now prints `gles: programs created since the last line` with their cost on the device.
    - **The other one-off render-thread work (2026-11-27, the R36S medium log):** textures and vertex arrays are
      still made in the race, at their first draw.
      - The second core decodes each texture ahead, but handing it to GL costs the render thread **1.1–1.6 ms per
        texture** (`split uploads per frame`: 2.49 textures in 4.11 ms; 0.61 in 0.97; 0.23 in 0.26).
      - Race windows average 0.03–0.5 new textures per frame and 15–110 new vertex arrays per 2.5 s.
      - The game writes almost no texture data in the race (`perf: textures … 0.0 MB`), so these are textures loaded
        before the race and first seen in it. A burst of 10 when a new part of the track comes into view is 10–16 ms
        on a ~21 ms frame: a missed vblank.
      - Ruled out: the CPU clock (all four cores fixed at 1512 MHz in the log) and game-thread file or swap waits.
    - **Three fixes against the spikes, each with a switch (first off by default; see the decision below):**
      - `gles_early`: the game thread queues each texture at its first write (and, with `gles_static`, each buffer
        when made). The render thread makes the GL object once the writes have been quiet for 30 ms (250 ms for a
        buffer). It works in its idle time (loading: no frame to draw, 3 ms slices) and in the **slack after a
        frame's swap**: the frame period less the longest of the last 16 frames' work and a 5 ms margin, at most
        6 ms. So at 30 fps with ~21 ms of work it takes ~6 ms a frame; at 60 fps, with no slack, nothing.
        - It pauses below 160 MB available (`gles_early_min_free_mb`), since textures never drawn now get GL copies too.
        - `destroy()` takes an object out of the queue and waits while the render thread works on it.
      - `gles_spread_deletes`: released GL objects go to a backlog, deleted in chunks of 16 within 1 ms at a frame's
        start, the rest in the idle time and slack (all at once past 1,024). A name is reused only after its delete,
        so the framebuffer and vertex array caches stay right while it waits. The vertex array sweep of a delete now
        uses a hash set instead of a search per array.
      - `gles_present_queue`: one more image of buffering.
        - The render thread composes each image (frame, meter, keyboard) into one of 3 display textures and queues it
          after a fence. A presenter thread with a second context, shared with the first, draws it to the window and
          swaps at its interval. The render context moves to a pbuffer (or none).
        - A frame may then take up to ~2 periods less the frame before (~45 ms after a 21 ms frame at 30 fps) and still
          make its vblank. The cost is one more frame of latency (33 ms at 30 fps) and a full-screen copy per image.
        - The bench summary and the hitch log take the presenter's display times. A hitch line's render parts are the
          frame being drawn when it was reported, not always the one shown late.
      - The hitch log has a new part, `early`: the slack work done before that present.
      - The timing log prints `gles: off the frames since the last line` (objects made early, deletes, rounds).
      - Bench entries: `NFSUG1 Bench Medium 30` (none), `… Early` (`gles_early` and `gles_spread_deletes`),
        `… Queue` (all three).
      - **PC evidence (llvmpipe, 40 s medium bench, no timing value for the device):**
        - `gles_early`: ~1,500 textures and ~5,600 static buffers were made before their first draw in the menus and
          the race start, each under 3 ms. In the race, textures handed to GL at a draw fell from ~2 per frame (summed
          over the 5 windows) to 0. Vertex arrays are still made at first draw. llvmpipe's 77 ms frames leave no slack,
          so 111 objects stayed queued; at 30 fps on the R36S the slack is ~6 ms a frame.
        - `gles_present_queue`: the presenter took the window (render context surfaceless), 13.0 fps as without it,
          and its window readbacks match the composed images (menus and race). The game exited cleanly.
      - **R36S device runs (2026-11-27, `bench-logs/r36s-2026-11-27/bench-medium30*`):** whole 2-lap race, medium,
        `frame_rate=30`, `gles_static=on`.

        | Run | fps | p99 | max | over 33.4 ms | over 41.7 ms | over 50 ms | race hitches 60+ ms | tex waits in hitches |
        |---|---|---|---|---|---|---|---|---|
        | Medium 30, first run (no cache) | 36.35 | 43.9 | 188.6 | 17.5% | 127 (1.8%) | 16 | 9 | 435 ms, max 119 |
        | Medium 30, second run | 36.57 | 46.1 | 179.2 | 15.8% | 130 (1.7%) | 12 | 10 | 455 ms, max 115 |
        | Early (`gles_early`, `gles_spread_deletes`) | 37.24 | 42.8 | **57.9** | 15.4% | 91 (1.2%) | **4** | **0** | **0** |
        | Queue (fell back to Early, see below) | 37.64 | 43.0 | **58.2** | 13.9% | 129 (1.5%) | **5** | **0** | **0** |

        - **`gles_early` removes the large spikes.** All 324 textures and 401 static buffers were made during loading
          (188 idle rounds, 626 ms, longest 13 ms); none were left for the race. The worst frame fell from ~180 ms
          to ~58 ms, and no race hitch over 60 ms is left.
        - `gles_spread_deletes` had little to do: 13 GL objects were released in the whole run.
        - **What is left are frames just over the line:** 87–124 race hitches of 41.7–50 ms per run, heavy frames
          (~1,440 draws against ~1,250 on average) whose draws take ~31 ms. Their count varies from run to run (91 and
          129 with the same settings).
        - **`gles_present_queue` did not start:** "the context is not an EGL context". The EGL library the port
          opens (`libEGL.so.1` first) is probably not the one SDL uses on the R36S, so it sees no current context. The
          EGL functions should come from SDL (`SDL_GL_GetProcAddress`) first.
        - **`frame_rate=30` does not cap at 30 on the R36S:** 36–38 fps on average, 5 s windows up to 50 fps.
          `SDL_GL_SetSwapInterval(2)` falls back to 1 there, so frames show for one, two or three vblanks (17, 33,
          50 ms): uneven pacing. A software cap (wait until just after the next vblank, then swap) would show each frame
          for two vblanks and give the present queue the slack it needs to get ahead. `gles_early` would use the wait.
        - **Decision (2026-11-27):** `gles_early` and `gles_spread_deletes` on by default (the measured Early
          configuration); `gles_present_queue` stays off. The 30 fps cap and the queue's EGL lookup are not done.
        - The shader cache's second run linked from source (635 ms at loading, none in the race) because the first
          run's binaries were of the build before; the Early and Queue runs linked all 7 from binaries in 8 ms.
  - **What is left on the render thread is the GL calls themselves:** ~18 ms inside the draws, ~11 ms of state calls
    for ~1,300 draws. Only fewer GL calls would cut them further; batching did not pay on this driver.
- **Route B stage 2 on the device: does not pay.** `world_batch` (static world baked into GPU buffers, merged per
  material) ran at 28.15 fps against 30.33 serial.
  - Merging removes ~160 draws per frame, but each saves only ~6 µs on the Mali blob, and the grouping costs
    2.3–3.3 ms on the A53.
  - Texture arrays would not change the verdict. Details in `docs/ROUTE_B_PLAN.md`.
  - **Where this leaves 60 fps:** without visual trade-offs, the render thread's ~1,100–1,900 draws at ~24 µs keep
    this race at ~30 fps.
- **Route B stage 1 on the device:** a loss as built, 20.84 against 28.41 fps.
  - The test's per-frame CPU transforms cost 12 ms.
  - Its merged draws passed ~47 KB of client vertices each.
  - The VBO bench shows the per-call cost is fixed (13.3 µs) when the data sits in GPU buffers, so route B's real
    design is not ruled out. Details in `docs/ROUTE_B_PLAN.md`.
- **Route B plan:** `docs/ROUTE_B_PLAN.md` (2026-11-26).
  - Static world draws in static buffers are 70–85% of the frame's draws.
  - Merged per material in world space, they leave 547–939 GL draws, or 442–674 with texture arrays.
  - Estimate: 33–45 fps without texture arrays, 40–60 with them. 60 only at the upper end.
- **Constant-array batching potential (measured 2026-11-26, x86 smoke race, 2 s windows):**
  - Runs of consecutive triangle-list draws with equal state, viewport and fragment constants (vertex constants
    free to differ), per frame:

    | draws | in such runs | runs of 2–3 / 4–7 / 8–15 / 16+ | GL draws after batching (no slot limit) | vertices to copy |
    |---|---|---|---|---|
    | 1,110–1,934 | 350–609 | 95–147 / 16–27 / 3–8 / 1–3 | 879–1,509 (−20%) | 3.4–5.0 MB |

  - By shader:
    - `world_v`: 260–480 draws in runs; only `uWvp` (one matrix) differs, in 46–77% of neighbours.
    - `worldheadlight_v`: 36–70 draws; `uWvp` and `uHeadlightWvp` differ.
    - `worldreflect_v` / `worldheadlightreflect_v`: 5–52 draws; nothing differs (already joinable).
    - `car_v`: ~21–29 draws; everything differs (24 vec4s).
  - The GPU's uniform space is no limit: Mesa reports 4,096 vertex uniform vectors. The Mali number is logged at
    start-up from this build on.
  - **Estimate:** −230 to −425 draws per frame at ~22 µs ≈ 5–9 ms saved. Copying 3.4–5 MB of vertices and
    rebasing 80–140 k indices per frame on the CPU takes back ~3–5 ms. **Net ≈ 2–4 ms: roughly 30 → 32–34 fps.
    Not a route to 60.** The runs are short (mostly 2–3 draws), so most of the gain needs every run batched.
  - **What the numbers do show:** the world geometry is drawn as many small objects that differ only in their
    transform (`world_v`, `uWvp`). Moved into world space once, at load or offline, they would no longer differ
    and could be merged by material into a few large static buffers, with no per-frame copy. That is route B (a
    native world renderer, `core/routes.md`), the only option left that cuts the draw count enough for 60 in this
    race.
- **Pipelined reflections: built, behind `gles_pipeline=on` (off by default).**
  - **Design** (`src/platform/gles/gles_device.cpp`):
    - A second EGL context shares the main one's objects (surfaceless, else a 1x1 pbuffer) and runs on a
      `render2` thread on the helper core.
    - Per frame it does the resolve, the texture uploads and the reflection scenes (the car's 6 cube faces, the
      320x240 road reflection, the 256x64 target). The main context then draws the rest of that frame while the
      second context starts on the next one.
    - Each reflection target gets two GL textures. A frame writes the one the previous frame does not sample,
      copied forward by a blit first, so every frame samples what a serial frame would.
    - Fences: the main context waits for the second context's frame. The second context waits for main frame K−2
      before writing (K−1 after main wrote a target, or when a target is new).
    - Frames whose reflections depend on the main view's draws fall back to the main context:
      - a target the main view writes is sampled or written by a reflection;
      - a depth buffer is shared.
      Leading scenes before the reflections stay on the main context (the game clears the back buffer first).
    - Per spec (shared objects), each context binds its textures anew every frame. The second context uses sampler
      objects instead of texture parameters.
  - **Evidence (x86 smoke, Mesa llvmpipe; not a device number):**
    - The race runs with the reflections drawn by the second context in 120 of 120 frames (7 scenes, 270–960
      draws).
    - Screenshots match the serial path: the car's reflection and the wet road's light reflections are both there.
    - No GL errors.
  - **Mesa caveat:**
    - Mesa 22.3's llvmpipe crashes when both contexts draw at once. Mapping a resource (every client-array draw)
      scans the other contexts' scenes without their lock (`lp_scene_is_resource_referenced`, found from the
      faulting code).
    - That is llvmpipe's code, not the Mali blob's. The smoke test therefore runs with `NFSU_GLES_LOCK=1`, a test
      switch that keeps the two contexts' GL calls apart.
    - If the Mali driver has a similar problem, the device run will crash: the log then shows the crash handler's
      lines (`crash: signal …`, the PC and the library).
  - **Device test:** `NFSUG1 Bench Pipeline.sh` (`bench/pipe/nfsu.cfg` = the bench settings + `gles_pipeline=on`)
    against `NFSUG1 Bench.sh` (serial, same binary).
    - The previous binary is at `bench/nfsu.trims.armhf`, its log at `bench/results/3-trims.log`.
    - Expected, if the GPU has the headroom: about 37–45 fps (the estimate above).
    - Read the `gles: second context per frame:` lines (ms on that core, frames pipelined) next to the main
      context's `per frame` line.
- **Trade-offs, listed only (the user asked for no visual change):** `car_reflection_interval=2`, the Vita's own
  default at 60 fps, updates the car's cube over two frames: about 110–190 fewer draws per frame, ~3–4 ms.
  `render_scale` does not help, because the device is CPU-bound, not GPU-bound.
- **Next:** read `bench/new/nfsu.log` and `bench/old/nfsu.log`:
  - if resolve is large, move it to another core;
  - if the draw call itself dominates, the only way down is fewer draws.

  Then G1. Previous next step: read the device's `perf:` lines from that run (render vs game ms, calls per frame). Then G1
  (ThinLTO + PGO) or the remaining R and P items, depending on which thread limits.

## Working notes for whoever takes this over

- **Builds** (Docker images present on this PC):
  - armhf: `nfsu-portmaster-armhf`. Command in `docs/PORTMASTER_PLAN.md` ("Check passed…"); full build:
    `cmake -S . -B build-armhf -G Ninja -DNFSU_PLATFORM=linux -DCMAKE_TOOLCHAIN_FILE=cmake/armhf-linux.cmake &&
    ninja -C build-armhf`.
  - x86 smoke build: `thug-portmaster-smoke-x86`, `-DNFSU_X86_TEST=ON`, in `build-x86/`. Run it with
    `tools/smoke/run-inside.sh`. Game copy at `%TEMP%\nfsu-game` (the same data as the card's: the retail exe
    `bab6a896…`, full movies and music, English).
  - The generated game code is in `src/nfsu/generated/` (from the US exe; `tools/recompiler/generate.py`).
    It is gitignored and must never be committed.
- **The GLES device** is `src/platform/gles/gles_device.cpp` (one file: resources, frame slots, the render thread,
  present, keyboard, meter, screenshots). The shaders are `gles_shaders.cpp`, and the GL entry points
  `gles_api.h` (add new functions to `NFSU_GL_FUNCTIONS`).
- **Installing on the card** (SD in the PC as `M:`, Knulli `SHARE` partition):
  1. build the package (see `docs/PORTMASTER_PLAN.md`, "Package") and lint it;
  2. install with `pm_package.py install … --to M:/roms --mode manual --cfw knulli`;
  3. verify the files byte for byte;
  4. flush: `Write-VolumeCache -DriveLetter M`;
  5. check: `chkdsk M:` (read-only).

  Then the user removes the card with Safely Remove. The card was already damaged once by unsafe removal (see the
  plan); never write to it while `chkdsk` reports errors.
- **Leave alone:** the user's card is the RG34XX's (`ports/nfshp2`, `nfsmw`, `thug`, … are other ports). Don't
  commit unless asked. PortMaster submission only on explicit request.
- Select + Start quits instantly: PortMaster's gptokeyb2 kills the process. That is expected, not a crash.
