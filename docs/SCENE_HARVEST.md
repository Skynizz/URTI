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

1. **Offline capture bench.** A standalone program loads the bank, binds random data to every root parameter
   and vertex stream, and runs each vertex shader through the current replay pipeline and through the candidate
   method. The outputs must match bit for bit. Real game shaders, no game launch, seconds per run.
2. **In-game experiment of method 1**, behind a setting, off by default: GPU and CPU cost against the replay, and
   the existing depth test (captured triangles rasterised again must reproduce the game's depth).
3. Instrumentation research, only if step 2 shows that method 1 is not enough.

The sandbox and the bench are for iterating. Nothing is called fixed or faster without a measurement in the
game at real pace.
