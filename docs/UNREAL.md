# URTI in Unreal Engine games

URTI's Unreal Engine mode adds ambient occlusion, coloured occlusion and reflections inside the game's own frame,
just before its temporal upscaler. This document explains how it works, how it got there, and what it does not do
yet. The Red Dead Redemption 2 mode, which captures the game's geometry and casts real rays into it, is described in
[HOW_IT_WORKS.md](HOW_IT_WORKS.md).

## The idea: work before the upscaler, not on the final image

A ReShade shader usually runs on the finished image: after the upscaler, after tonemapping, on top of the user
interface. Anything it adds is not accumulated by DLSS, is darkened or brightened by the game's exposure a second
time, and is drawn over the HUD.

URTI goes into the frame earlier, at the moment the game hands its rendered image to the upscaler:

```mermaid
flowchart LR
    S[Scene, lighting,<br/>translucency] --> U[URTI<br/>occlusion, reflections]
    U --> D[Upscaler<br/>DLSS / FSR / XeSS / TSR]
    D --> P[Post-processing,<br/>tonemapping]
    P --> H[User interface]
    H --> F[Frame generation]
```

At that point:

- the image is in the scene's **linear light**, so URTI's occlusion and reflections are lit like the game's own;
- the **upscaler accumulates** URTI's result over time with the rest of the image, which smooths its noise;
- the **user interface is drawn afterwards**, so it is never darkened or reflected;
- **frame generation** receives a finished image, so generated frames carry the effect too.

## What URTI computes

Everything is computed from what the game has already drawn in this frame:

| Effect | How |
|---|---|
| Ambient occlusion | From the depth buffer: around each pixel, 8 directions of 6 steps within about a metre of the world, the horizon each one meets. The directions turn every frame. |
| Coloured occlusion | The light kept between bright surfaces, using the surfaces' own colour from Unreal's G-buffer (GBufferC). |
| Reflections | A ray marched in the depth buffer, its direction drawn in the surface's roughness lobe (GGX). The colour comes from the previous frame's image, before the user interface. |
| Light bounce (test, off) | Two directions of the cosine lobe marched up to a few metres. Off by default: without a denoiser it makes dots. |
| Environment probe (test, off) | A panorama of what lies far away, filled while you play, for reflections the screen misses. |

URTI keeps its own history: each pixel's result is brought from the previous frame with the camera's motion, from
the four pixels around its previous place, each one kept only if it was the same surface. A place just uncovered
takes its neighbours' history.

The camera comes from Unreal Engine's View uniform buffer, read while the frame is recorded: projection, position and
orientation, in metres.

## How it finds the right moment: four steps

The hard part is not the shading. It is finding, in every frame, the exact moment the image is finished and about to
enter the upscaler, in games URTI knows nothing about.

### 1. The barrier shape (The Blood of Dawnwalker)

Before it reads an image, a DirectX 12 game declares a barrier that makes the image readable. In The Blood of
Dawnwalker, one barrier list makes the render-resolution colour, depth and motion vectors readable while the
screen-sized output becomes writable: the signature of an upscaler about to run. URTI submitted its own command list
just before the game's list that held that barrier.

### 2. Inside the game's list (Clair Obscur: Expedition 33)

Some games prepare the upscaler's inputs long before. URTI then records its work inside the game's own command list,
at the barrier of the upscaler's output, and puts back everything it changed: pipeline, root signature and its
arguments, render targets, viewports, scissors and topology. URTI follows that state from the moment each list is
reset.

Direct3D's debug layer found one more trap here: some upscaler inputs can only be written by compute shaders. URTI
now draws into a copy of its own and copies the result back.

### 3. Where barriers are not enough (Stellar Blade)

In Stellar Blade the barrier shape appeared on only about two real frames in three. On the others the effect was
missing, so it came and went. Guessing from other barrier patterns made things worse: URTI drew either too early
(the game then drew over it) or twice in the same frame (the occlusion doubled on some frames only).

### 4. DLSS's own call

With DLSS, URTI no longer guesses. It intercepts the game's call into NVIDIA's NGX runtime
(`NVSDK_NGX_D3D12_EvaluateFeature`). The call's parameters name the exact input colour, depth, motion vectors and
output, and the call is made on the game's command list exactly where DLSS runs.

URTI places a barrier on a small buffer of its own on that list. ReShade sees that barrier, and URTI records its
composite there, once per real frame. Frame generation's calls are recognised by their sizes and left alone.

Measured in Stellar Blade and The Blood of Dawnwalker, with frame generation on: every real frame gets the effect,
exactly once.

Without DLSS (FSR, XeSS, TSR), URTI falls back to steps 1 and 2.

## The menu

Home opens ReShade's menu. URTI's window has:

- presets (Performance, Balanced, Quality, Cinematic);
- each effect on or off, with its strength;
- debug views (surfaces' colour, material, normals, reflections found, bounce light);
- a Keys section where any toggle can be bound to a key;
- "Save into urti.ini".

![URTI's window in ReShade's menu](images/urti_menu.jpg)

## Limits

- **Screen space.** Occlusion and reflections only know what is on screen. A reflected object that is off screen
  or hidden is missing, or comes from the environment probe when it is on. This is not ray tracing against the
  scene's geometry.
- **Not every Unreal Engine game yet.** Tested and working: Stellar Blade, The Blood of Dawnwalker. Other games may
  only partly work, or show nothing, especially without DLSS.
- **DirectX 12 only, single player only.**

## What comes next

- More games, and FSR / XeSS found as exactly as DLSS.
- A denoiser for the light bounce.
- Real ray tracing in Unreal Engine games: Unreal Engine 4 games draw their scenery through ordinary draw calls,
  which URTI's geometry capture already handles in Red Dead Redemption 2. Unreal Engine 5 games with hardware ray
  tracing build their own acceleration structures, which URTI could trace into. The plan is in
  [SCENE_HARVEST.md](SCENE_HARVEST.md).
