# Route B for UG1 on the RG34XX: batching the static world

Status: plan, 2026-11-26. Nothing built yet. Measurements are from the x86 smoke race: the draw stream is the
game's, so it is the same on the device. Device timings are from `PERF_60FPS_PLAN.md`.

## Why

- **The render thread limits the frame.** The serial race runs at 30.4–31.1 fps on the RG34XX.
  - The game thread holds the lock 13–16 ms per frame, then waits 13–21 ms for a free frame slot.
  - The render thread spends ~22 µs per draw (13.5 µs in the Mali draw call) on 1,100–1,900 draws.
- **Most draws are the static world.**

  | per race frame | count |
  |---|---|
  | all draws | 1,110–1,934 |
  | world shaders, vertices in static buffers | 750–1,640 (70–85%) |
  | of them opaque | 852–1,583 |
  | their triangles | 30–60 k (tiny draws: ~40 triangles each) |
  | cars | 70–140 |
  | world shaders on per-frame (arena) vertices: 2D, particles, flares | 190–270 |

- **Batching inside the game's draw order helps little** (`PERF_60FPS_PLAN.md`): 6–11% of draws join their
  neighbour as they are, and 20% with per-draw constants put into uniform arrays.
- **What the world's draws really differ in** is the object's transform (`world_v`: only `uWvp`) and the texture.
  Two changes remove both:
  - each static instance's vertices are put into world space once;
  - textures of one size and format share a GLES 3 texture array.

## How far it can go (estimate, from the measured counts)

| | GL draws per frame | render thread at ~22 µs/draw | fps if render-bound |
|---|---|---|---|
| today | 1,110–1,934 | 24–43 ms (device: 26–36) | 28–35 |
| B1: static world in world space, merged per material (textures as they are) | −165 to −640 | −4 to −14 ms | 33–45 |
| B2: B1 + texture arrays for the world (27–39 size/format classes) | −410 to −910 | −9 to −20 ms | 40–60 |

- With B2, opaque static draws fall to 442–674 materials per frame (from 852–1,583). Other state, the fragment
  constants, and the six cube faces each repeating their materials keep the rest apart.
- **60 fps in this race is the upper end of B2, not its middle.** Heavier stretches would land around 40–45. The
  game thread (13–16 ms) would then be close to the limit too.
- **Costs the estimate leaves out:**
  - building the per-frame index lists (~100–150 k indices, a few hundred KB of copies: ~0.3–0.5 ms);
  - baking new instances when they first appear (a one-time CPU cost per instance; on a helper core to avoid
    hitches);
  - GPU time, never measured on this device. Triangles stay the same (30–60 k), so the GPU should not be the new
    limit.

## Why not the playbook's offline converter

The skill's route B (`playbooks/native-world-renderer.md`) converts the world files offline into cells and
streams them. For UG1 there is no world converter (the PSP converters are for NFSU2), and nothing needs one here:
- **What a converter would produce is already in the frame:**
  - the world matrix of every draw: the effect queue carries world and view-projection apart, see
    `setMatrixProduct` in `include/winapi/d3d9_native.h:143`;
  - the model's vertices and indices, in static buffers;
  - the material (state, textures, constants).
- **Batching at draw level keeps the game's own culling and LOD per instance exactly**, per view, including the
  reflection passes. Nothing is drawn that the game would not draw, and no streaming system is added.
- No new data files: the user's game files are enough, as now.

## Design

1. **Tag world draws with their world matrix.** In the Direct3D 9 layer's resolver (render thread), for draws
   whose vertex constants come from a world × view-projection product, keep both matrices in the draw record
   (`render::DrawCall` grows a world-matrix index).
2. **Classify.** A draw is *static world* when all of these hold:
   - its vertex program is a world program (`world_v`, `worldheadlight_v`, `worldreflect_v`,
     `worldheadlightreflect_v`);
   - its vertices and indices are in buffers written once;
   - it is not blended (blended draws need their order);
   - its world matrix is the one baked (compared per draw: 16 floats).

   Everything else stays on today's path untouched: cars, bones, particles, 2D, blended world draws.
3. **Bake cache (render thread, then a worker).**
   - Key: (vertex buffer, index range, world matrix).
   - Value: the vertices the range uses, positions transformed by the world matrix and other attributes copied,
     with the indices rebased. All stored in large GL buffers per vertex layout (`GL_STATIC_DRAW`), with 32-bit
     indices (ES 3).
   - Budget from free memory (start at 48 MB), evicted least recently used.
   - A draw whose instance is not baked yet is drawn the old way that frame, and its bake is queued.
4. **Merge per scene.** Group a scene's static world draws by material key: state, viewport and fragment-constant
   values, plus the texture array and layer from B2 on.
   - Per group, copy the baked index ranges into a per-frame index buffer, then make one `glDrawElements` with
     `uWvp` = the view-projection (and, for headlights, `uHeadlightWvp` = the headlight's view-projection).
   - The groups are drawn where the scene's first static draw was. Opaque, depth-tested draws give the same image
     in any order; equal-depth ties are the exception (see Risks).
5. **B2, texture arrays.** World textures of one (format, levels, width, height) go into a `sampler2DArray` per
   class.
   - Layer per vertex: an extra attribute in the baked vertices.
   - The world programs get array variants. Their fragment code is the same; only the sample changes.
   - Textures the game rewrites (movies, render targets) stay out of the arrays.

## Switch and logs

- `world_batch=off|on|verify` in `nfsu.cfg` (off by default until accepted), plus `world_batch_arrays=off|on`
  for B2.
- `verify`: each scene is drawn both ways into two offscreen targets and the pixels are compared. Differing
  pixels and the first differing material are logged; the old image is shown.
- Every 120 frames (timing log): static draws seen, baked, merged into how many GL draws, bake queue and time,
  cache MB and evictions, index bytes copied per frame.

## Stages (each leaves the game working with the switch off; the cheapest kill check comes first)

1. **Measure the real per-draw saving on the device, before building the cache.**
   - Replay a captured frame's static world draws merged per material, using vertices pre-transformed on the CPU
     every frame (slow but simple), on the main view only.
   - Compare render-thread ms against the unmerged frame.
   - **Kill if** the device saves less than half of the estimate (if the Mali per-draw cost does not scale with
     the draw count as assumed).
2. **B1 on the main view:** tagging, classification, bake cache, merge, `verify` mode.
   - x86 smoke: `verify` shows no differing pixels on the race and menus.
   - Device: render ms and fps against the serial bench.
3. **B1 on every pass:** the road reflection (320x240), the car's cube faces, and the headlight and reflect
   variants. Device bench.
4. **B2, texture arrays:** world texture classes, array variants of the world programs. `verify` again. Device
   bench and free memory during the race.
5. **Decide the default** with the user from the device numbers. Recorded in `PERF_60FPS_PLAN.md`.

## Progress

- **Stage 1 built (2026-11-26): `world_batch_test=on`**, a measurement mode in `gles_device.cpp`
  (`drawSceneBatched`, `drawMerged`).
  - In every scene, the opaque static `world_v` and `worldreflect_v` draws of one material are drawn as one.
  - Their vertices are transformed to clip space on the CPU every frame. Clip-space variants of the two shaders
    take `(x, y, z, w)` directly, so no world matrix is needed.
  - The other attributes are copied, and the indices are rebased in 65,535-vertex pieces.
- **x86 smoke race:**
  - 273–1,368 candidate draws per frame become 213–768 GL draws: 60–600 fewer;
  - 55–172 k vertices transformed;
  - CPU 0.4–1.4 ms per frame (grouping, transforms, copies);
  - no GL errors;
  - the race screenshot matches the normal path.
- **On the card:** `NFSUG1 Bench Batch.sh` (`bench/batch/nfsu.cfg` = the bench settings + `world_batch_test=on`),
  to compare with `NFSUG1 Bench.sh` on the same binary. Not yet run.
- **Kill check:** the device saves less than half of the estimate. The estimate is ~22 µs per removed draw, minus
  the CPU cost, which will be higher on the A53 than on the PC. Read the render-thread `draws` ms and the
  `world_batch_test per frame` line.
- **Device result (RG34XX, 2026-11-26, same binary, race averages):**

  | per frame | serial (`NFSUG1 Bench`) | batch test (`NFSUG1 Bench Batch`) |
  |---|---|---|
  | benchmark | 28.41 fps | **20.84 fps** |
  | GL draws | 1,271 | 1,036 (−235) |
  | inside the draw calls | 18.0 ms | 17.0 ms |
  | setup around the draws | 15.0 ms | 28.8 ms, of it 12.1 ms the test's CPU transforms |

  - 726 candidate draws in 499 materials. 340 were merged into ~113 GL draws, which cost ~46 µs each against ~26 µs
    for an ordinary draw.
  - Both runs had the analysis counters on, which cost ~2 fps: serial was 30.4 before. They are now behind
    `gles_draw_analysis` (off).
- **Verdict on stage 1: the test is a loss, but it does not kill route B.**
  - **What is lost:** the per-frame CPU transform (12 ms on the A53).
  - **Why the merged draws cost so much:** each one passed ~1,200 freshly written vertices (~47 KB) from CPU
    memory.
  - **The cost per call is fixed when the data is in GPU buffers:** the VBO bench (`bench/results/1-vbo-ubo.log`)
    measured 13.3 µs inside each draw call against 14.7 µs with client arrays, with ~10 µs of setup either way.
    So the copy of a small draw's vertices is only ~1.4 µs, and most of a draw's cost does not depend on its size.
  - **The real design keeps baked vertices in GPU buffers** and changes only the view-projection uniform per
    frame. It avoids both costs above, so the ~23 µs per removed draw estimate stands. The test could not show it,
    because clip-space vertices change with the camera every frame.
  - **The next measurement has to use the real design:** the world matrix tagged in the resolver, and baked
    world-space vertices in GPU buffers. That is stage 2's core work, so the cheap kill check is no longer
    possible. The decision is the user's.

- **Stage 2, first version (2026-11-26): `world_batch=on`** (`world_batch_mb`, default 64).
  - **Tag:** the resolver (`d3d9_record.cpp`) keeps `WorldViewProj`'s two factors when the game sets it as world ×
    view-projection (`CmdProduct` of two matrices), and gives `world_v` / `worldreflect_v` draws a
    `DrawCall::world` offset to them.
  - **Bake** (`gles_device.cpp` `bake`):
    - the draw's vertices go to world space once, the rest of each vertex is copied, and the indices are rebased;
    - stored in 65,535-vertex GL buffers per layout;
    - keyed by vertex and index pointers, counts and the world matrix;
    - entries are dropped when the game frees their memory; at most 256 new bakes per scene.
  - **Merge** (`drawSceneWorld`):
    - per scene, baked draws of one material and chunk are drawn as one at the first draw's place;
    - `uWvp` is the view-projection, and the indices come from CPU memory;
    - single draws and everything else are drawn as before.
  - Limited to the normal path: pipeline, VBO and UBO modes are forced off.
- **x86 smoke race:**
  - 270–1,332 static world draws per frame become 205–789 GL draws;
  - 2–16 new bakes per frame after warm-up (<0.1 ms);
  - merge work 0.5–1.8 ms;
  - cache 28.5 MB in 19 chunks, no resets, no GL errors;
  - worst relative position difference from the single product 3e-4;
  - screenshots show no depth artefacts or missing objects.
- **On the card:** `NFSUG1 Bench World.sh` (`bench/world/nfsu.cfg` = the bench settings + `world_batch=on`),
  against `NFSUG1 Bench.sh` on the same binary.
- **First version on the device (RG34XX, 2026-11-26, race averages):**

  | per frame | serial | `world_batch` |
  |---|---|---|
  | benchmark | 30.11 fps | **16.16 fps** |
  | GL draws | 1,257 | 1,067 (−190) |
  | inside the draw calls | 17.7 ms | 16.9 ms |
  | setup around the draws | 12.4 ms | 39.9 ms |

  - **Bakes:** 3–10 new bakes per frame cost 15–36 ms, ~5 ms each (0.01 ms on the PC). `glBufferSubData` into a
    buffer the GPU still reads stalls the Mali driver, or makes it copy the whole 2.3 MB buffer.
  - **Merge work:** 5–8 ms on the A53 (0.5–1.8 ms on the PC): byte-wise hashing, a locked buffer-map lookup per
    draw, and allocations per scene.
  - **The draw saving is real:** without those two costs, setup is ~10 ms against 12.4. With 0.8 ms less in the
    calls, that is ~17 µs per removed draw (estimate ~23).
- **Second version (fixes):**
  - **Bakes fill a CPU-side chunk.** It is sealed when full or 60 frames after it opened, and uploaded once into a
    new GL buffer (no write into a buffer in use, at most two seals per frame). Draws baked into an open chunk are
    drawn as before until it is sealed.
  - **Merging hashes 8 bytes at a time.** Each entry keeps its buffers, so a cache hit needs no locked lookup and
    only checks the buffers' write counts. Groups come from sorting one reused array.
  - **x86 smoke race:**
    - merge work 0.14–0.63 ms (was 0.5–1.8);
    - bakes 0.01–0.06 ms, seals ~0.02 ms per frame on average;
    - 13–150 draws per frame wait for their chunk (60 frames is ~6 s on llvmpipe, ~2 s on the device);
    - no GL errors.
  - Installed (the logs of the first version are kept as `bench/results/8-*.log`).
- **Second version on the device (RG34XX, 2026-11-26, race averages):**

  | per frame | serial | `world_batch` v2 |
  |---|---|---|
  | benchmark | 30.33 fps | **28.15 fps** |
  | GL draws | 1,269 | 1,107 (−162) |
  | inside the draw calls | 18.1 ms | 17.1 ms |
  | setup around the draws | 12.6 ms | 15.7 ms, of it merge work 2.3–3.3 ms |
  | render-thread CPU | 28.6–35.0 ms | 32.7–38.5 ms |

  - The stalls are gone: bakes take 0.13–0.35 ms and seals under 0.2 ms per frame.
  - The cache grows to 47 MB (11,500 entries, one copy per instance). 72–175 draws per frame wait for their chunk.
  - **A removed draw saves only ~6 µs on the device:** 1.0 ms in the calls for 162 draws, and nothing in the setup
    outside the merge work. A merged draw costs more than an ordinary one, because of:
    - switching between buffer and client-memory vertices;
    - its constants sent again (the next ordinary draw of the program re-sends its own too);
    - longer index lists.
  - **Verdict: route B as designed does not pay on this device.**
    - B1 removes ~160–230 draws per frame, worth ~1–2 ms. The grouping alone costs 2.3–3.3 ms on the A53.
    - B2 (texture arrays) would about double the removed draws, to ~2–4 ms. That is still within the overhead, and
      far from the 60 fps target, at several more days of work.
    - The earlier estimate assumed ~23 µs per removed draw, from the per-draw averages. The device shows that
      merging removes only part of that.
  - `world_batch` stays off by default and in the code as a measured negative result. The `NFSUG1 Bench World`,
    `Bench Batch` and `Bench Pipeline` entries can be removed from the card.

## Risks

- **Equal-depth ties.** Opaque world geometry drawn twice at the same depth (overlapping coplanar instances)
  could swap which one wins once the order changes.
  - CPU pre-transform (world, then view-projection) also rounds differently from the GPU's single product.
  - `verify` finds both. Mitigation: keep materials that show differences, or their whole scene, on the old path.
- **Instances that move** (a static buffer with a changing matrix): caught by the per-draw matrix compare. They
  re-bake or stay unbatched.
- **Memory:** the cache and the texture arrays (B2 copies world textures into arrays; the originals stay for
  other draws unless proven unused). Budgeted and logged.
- **Bake hitches** when a new section comes into view: bakes run on a helper core, and unbaked instances use the
  old path meanwhile.
- **Effort:** stages 2–4 are each several days of work, B2 being the largest (texture classes, uploads, shader
  variants).
