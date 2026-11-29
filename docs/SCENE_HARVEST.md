# Scene harvest: research plan (dev branch)

Goal: capture the game's geometry in more games and at a lower cost, without losing what works in Red Dead
Redemption 2 today. This file is the working plan of the `dev` branch; it does not describe the released add-on.

## What URTI already has

| Proposed building block | Already in URTI |
|---|---|
| DX12 observer (pipelines, draws, resources, depth, present) | yes: pipeline survey, draw interception (direct and `ExecuteIndirect`), depth and G-buffer detection |
| Geometry by replay + stream output | yes: the capture path in use |
| Tessellation | yes: VS + HS + DS replayed, position taken after the domain shader |
| Temporal world memory | partly: object cache for static geometry, world-space radiance cache for colour |
| Depth law, field of view, camera, sun, jitter | yes: measured from the game's frames |

## Where the cost is today (Red Dead Redemption 2, from the journal)

- Draw interception: about 5 ms of CPU per present (3,800 draws).
- Replay: 1.5 to 1.7 million vertices per present after v98.
- Acceleration structure rebuild: about 1.1 ms that does not depend on size.

A capture without replay removes the replay's GPU work only. It does not touch the interception cost or the
rebuild cost, so it must be measured before it is called a performance gain.

## Assessment of the candidate methods

1. **Stream output on the game's own pipelines** (new, first to try). The game's pipeline is created with a
   stream output declaration (`RasterizedStream = 0`), so the real draw writes its positions while it renders: no
   replay, no shader rewriting, and it works the same for DXBC and DXIL. Risks: the game's pipeline cache
   (cached blobs must be dropped), the cost of stream output on the real draw, and pipelines that already use a
   geometry shader.
2. **Shader instrumentation.** Rewriting the vertex shader so it also writes its outputs to a URTI buffer. It needs a
   rewriter per bytecode format (DXIL is LLVM bitcode and must be re-hashed; DXBC is a token stream) and an extra
   UAV in the root signature. Worth it only if method 1 fails, or for mesh shaders.
3. **Mesh shaders.** Stream output does not exist there; only instrumentation can capture them. Red Dead
   Redemption 2 does not use them. Engines that rasterise in compute (Nanite) escape every draw-level method.
4. **Geometry rebuilt from depth.** Not planned: it only knows what is on screen, which is what screen-space
   reflections already do. URTI's value is the geometry the screen does not show.
5. **The game's own acceleration structures** (games with hardware ray tracing; found by the Phantom Blade Zero
   probe). Keep the GPU address of the last TLAS the game builds, and trace URTI's rays against it after the
   game's build and before the buffer is reused. Open questions: which of the frame's TLAS builds is the main
   scene (there are 1 to 2 per present), whether the buffer stays valid until URTI's pass, the game's instance
   masks and contribution indices (URTI has to use its own hit shaders, so the hit colour comes from the screen
   and the radiance cache, not from the game's materials), and whether the instances' positions are in world
   space or relative to the camera. Red Dead Redemption 2 has no ray tracing, so this method does not replace
   capture there; it is the path for recent games.

## Steps

0. **Shader bank** (done): `shader_bank=1` in `urti.ini` saves every pipeline's shaders, the game's original root
   signatures and a manifest (`shader_bank/manifest.txt`): formats, stages, input layouts, states. First use:
   a census of Red Dead Redemption 2 (DXBC or DXIL, how many pipelines use tessellation or geometry shaders).
   **Census of Red Dead Redemption 2 (2026-11-25, story mode, `tools/analyse/shader_bank.py`).** All pipelines are
   created during loading: 1,025 after 96 s, none more after another minute in game.

   | | |
   |---|---|
   | Vertex shader format | DXBC: 495 shader model 5.1, 1 in 5.0, 1 in 4.0. **No DXIL.** |
   | Distinct vertex shaders / root signatures | 497 / 763 |
   | Writes depth, captured today | 524 pipelines |
   | Depth tested without depth write (transparents, decals) | 279 |
   | No depth test (full screen passes, UI) | 189 |
   | Tessellation, captured / not captured | 28 / 5 |
   | Geometry or mesh shaders | 0 |

   Consequences: DXIL instrumentation cannot apply to this game at all, and mesh shaders do not matter here. The
   format-independent method 1 is the one to try. If shaders ever have to be rewritten for this game, it is DXBC
   token rewriting, not LLVM. The bank itself (the game's compiled shaders) stays on the local disk and is never
   committed.

   **Probe of other games (2026-11-25, `tools/reshade/urti_probe.sh`, start screens only, no input).** The probe
   adds the add-on to an existing ReShade install, records every pipeline and tries to create its capture pipeline
   (stream output) right away, so the current method is tested on every pipeline without playing.

   | Game (engine) | Pipelines | Vertex shader format | Capture pipeline created | Mesh shader pipelines |
   |---|---|---|---|---|
   | Red Dead Redemption 2 (RAGE) | 1,025 | DXBC 5.1 | not measured (first bank) | 0 |
   | The Blood of Dawnwalker (Unreal Engine 5) | 3,154 | DXIL 6.6 | 984 of 984 (100 %) | 0 |
   | Phantom Blade Zero | 314 | DXIL 6.6 | 116 of 116 (100 %) | 0 |

   The capture setup works on DXIL 6.6 as well as on DXBC. Start screens draw almost nothing (Phantom Blade Zero:
   5 draws and 2 dispatches per present), so mesh shaders, compute rasterisation and the game's own acceleration
   structures can only be seen in game: `urti_probe.sh --play` installs the probe while the player plays.

   **Phantom Blade Zero in game (2026-11-25, `--play`, about 34,000 presents of play).** 10,334 pipelines
   (8,520 distinct vertex shaders, all DXIL 6.6); the capture pipeline was created for 3,205 of 3,205 capturable
   pipelines. Median per present in game:

   | Work | Median (max) per present |
   |---|---|
   | Direct draws (plain / indexed) | 16 / 242 |
   | Indirect draws (`ExecuteIndirect`) | 766 (1,544) |
   | Compute dispatches | 155 |
   | Mesh shader dispatches | 0 |
   | Ray dispatches | 6.1 |
   | BLAS builds | 19 (about 250,000 triangles) |
   | TLAS builds | 1.7, about 49,000 instances (56,000) |

   Consequences:
   - The game is GPU driven: three quarters of its draws are indirect. URTI already intercepts `ExecuteIndirect`,
     but the replay cost on such a game is still to be measured.
   - No mesh shaders, here either.
   - **The game builds its own ray tracing scene every frame**: a TLAS of about 49,000 instances, with the moving
     objects' BLAS rebuilt each frame. For games that ship hardware ray tracing, URTI can trace against the game's
     own TLAS (seen through ReShade's `build_acceleration_structure` event) instead of capturing geometry: the
     whole world, off-screen included, with no replay and no rebuild of its own. That is a new method 5, below.

1. **Offline capture bench.** A standalone program loads the bank, binds random data to every root parameter
   and vertex stream, and runs each vertex shader through the current replay pipeline and through the candidate
   method. The outputs must match bit for bit. Real game shaders, no game launch, seconds per run.
2. **In-game experiment of method 1**, behind a setting, off by default: GPU and CPU cost against the replay, and
   the existing depth test (captured triangles rasterised again must reproduce the game's depth).
3. Instrumentation research, only if step 2 shows that method 1 is not enough.

## Engine profiles (decided 2026-11-25)

A generic core (capture, shader analysis, lighting) works everywhere; on top of it, engine profiles detected
automatically supply what an engine always does the same way: G-buffer layout, camera constants, where the
texture coordinates are, and engine-specific geometry (Nanite). Both recent games probed are Unreal Engine
(Dawnwalker, Phantom Blade Zero), so Unreal comes first; Red Dead Redemption 2 keeps its own profile (RAGE).

- **Detection** (done): Unreal names every vertex input `ATTRIBUTE<n>`; the add-on logs `URTI engine:` after
  100 pipelines with an input layout.
- **G-buffer layout** (probe in place): the bank records each pipeline's pixel shader and render target formats;
  in game the probe logs the sets of targets drawn into the most and takes up to six snapshots of the G-buffer
  candidate (copied when the game moves each target out of the render target state).
  `tools/analyse/gbuffer_snap.py` turns them into images, to check which target holds base colour, normals and
  roughness in a real Unreal game before the profile takes it as known.
- **First result, Dawnwalker (Unreal Engine 5, 2026-11-25)**: detection reports Unreal (100 of 100 layouts). The
  G-buffer layout is Unreal's: 3,400 pipelines write five targets of formats 26 or 10, 24, 87, 91, 87 (scene
  colour, then GBufferA normals in R10G10B10A2, GBufferB, GBufferC base colour in sRGB, GBufferD), almost all with
  depth test and no depth write (after a depth pre-pass). Only about 17 draws per present go into it, against
  about 2,600 indirect draws per present elsewhere: Nanite rasterises into its own buffers, so the first probe
  (threshold of 50 draws) took no snapshot. The probe now counts draws without targets too, lowers the threshold
  and copies each target at every end of writing (render target or UAV) for two frames, to see what Nanite adds.
- **G-buffer of Unreal Engine 5 verified in game (Dawnwalker, 2026-11-28)**: six snapshots read back (the first
  attempt asked `Map` for whole rows, past the end of the buffer, and failed silently). The five targets are
  Unreal's: 0 scene colour (R11G11B10 float, lit image), 1 GBufferA world-space normals (R10G10B10A2),
  2 GBufferB metallic / specular / roughness / shading model (B8G8R8A8), 3 GBufferC base colour, unlit, sRGB
  (B8G8R8A8), 4 GBufferD custom data. Nanite geometry (trees, rocks) is in it: Nanite writes the same G-buffer
  after its own rasterisation. A second candidate with three B8G8R8A8 targets sometimes wins on draw count: the
  decal buffer (DBuffer). The profile can therefore take, for an Unreal game, base colour, normals and roughness
  of every visible pixel as known, without guessing.
- **Next**: the Unreal profile in live mode (bind GBufferA/B/C by their layout instead of RDR2's heuristics),
  camera constants of Unreal (its view uniform buffer), texture coordinates from the vertex factory
  inputs, then the base colour read at capture time for the reflection hit colour.

The sandbox and the bench are for iterating. Nothing is called fixed or faster without a measurement in the
game at real pace.

### Unreal Engine camera (2026-11-29)

- No hardware ray tracing in Dawnwalker: forcing the ray tracing console variables built nothing (no BLAS, TLAS or rays).
- GPU deadlock: a present-queue wait on the game's async compute queues stopped the GPU ("the application has been suspended"). Queue sync is off for Unreal.
- Study recorder `ue_dump=1` + `tools/analyse/ue_dump.py`: the View uniform buffer (FViewUniformShaderParameters) is bound directly to the root by almost every graphics and compute pass, once per present. Places in Dawnwalker:
  - +192 TranslatedWorldToView and +256 ViewToTranslatedWorld (rows: right, up, forward);
  - +448 ViewToClip, reverse-Z infinite, with the jitter;
  - +1152 ViewOriginHigh, followed by ViewForward, ViewUp and ViewRight;
  - +1344 and +1360 PreViewTranslationHigh and Low (the negated position).
- The reader (`urti_camscan.inl`, automatic when the engine is Unreal) learns these places on the first buffer that has the projection. It checks every read: the axes come back after the position, and the negation matches. It skips views without jitter. Verified at the title screen: one view per present, learnt in the first seconds.
- Unreal works in centimetres: `unit_scale` (0.01 for Unreal) multiplies the captured vertices (the whole homogeneous vector, so the depth law stays consistent), the camera position and the near plane. Everything URTI measures in metres (ray offsets, occlusion radius, depth tolerances, the 20 km bound) is right again.
- With a camera read, frame sync and the UI-free image turn on for Unreal as they do for Red Dead.
- Big textures seen (Lumen and distance fields, for a later step): 3D 1024x1024x128 R16 and 512x512x28 R8 (global distance field pages), 16320² and 13192² atlases (virtual shadow maps), 4096² with 13 mips.
