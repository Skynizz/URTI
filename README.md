# URTI — Universal Ray Tracing Injector

URTI adds lighting effects that DirectX 12 games do not have, without modifying their files or shaders. It is a
[ReShade](https://reshade.me) add-on. It comes in two forms that work in different ways:

| | URTI for Unreal Engine games | URTI for Red Dead Redemption 2 |
|---|---|---|
| Effects | ambient occlusion, coloured occlusion, reflections | ray-traced reflections |
| Method | computed inside the game's frame, from its depth and G-buffer, just before its upscaler (DLSS) | the game's geometry captured, real rays cast into it (DXR 1.1) |
| Games | Stellar Blade, The Blood of Dawnwalker (more to come) | Red Dead Redemption 2 |
| Settings | its own window in ReShade's menu, keys you choose | one checkbox, everything tuned automatically |
| Download | [URTI-Unreal.zip](https://github.com/Skynizz/URTI/releases/latest/download/URTI-Unreal.zip) | [URTI.zip](https://github.com/Skynizz/URTI/releases/download/v108/URTI.zip) |

<p align="center">
  <a href="https://github.com/Skynizz/URTI/releases/latest/download/URTI-Unreal.zip"><img alt="Download URTI for Unreal Engine games" src="https://img.shields.io/badge/Download-URTI%20for%20Unreal%20Engine-2ea44f?style=for-the-badge&logo=github"></a>
  <a href="https://github.com/Skynizz/URTI/releases/download/v108/URTI.zip"><img alt="Download URTI for Red Dead Redemption 2" src="https://img.shields.io/badge/Download-URTI%20for%20RDR2-2ea44f?style=for-the-badge&logo=github"></a>
  <a href="https://www.nexusmods.com/reddeadredemption2/mods/11762?tab=files&file_id=34056"><img alt="Get URTI on Nexus Mods" src="https://img.shields.io/badge/Nexus%20Mods-URTI%20for%20RDR2-d98f40?style=for-the-badge"></a>
</p>

> **Work in progress.** URTI does not work in every game yet. The Unreal Engine version is new: it works in the
> games listed below, and support will grow from one release to the next. **Single player only**: URTI injects
> itself into the game's rendering, so never use it online.

---

# URTI for Unreal Engine games

![Stellar Blade with URTI: puddles reflecting the shop front and the street](docs/images/stellarblade_puddles.jpg)

Stellar Blade with URTI: the puddles reflect the shop front, the plants and the street behind.

| | |
|---|---|
| ![Stellar Blade with URTI: a street in the shade of tall buildings](docs/images/stellarblade_street.jpg) | ![The Blood of Dawnwalker with URTI: a cobbled street at dusk](docs/images/dawnwalker_street.jpg) |
| Stellar Blade: occlusion under the balconies, the pipes and the robot. | The Blood of Dawnwalker: cobblestones, doorways and passers-by grounded by occlusion. |

## What it does

- **Ambient occlusion** from the game's depth: contact shadows in corners, under objects and around characters.
- **Coloured occlusion**: the light kept between bright surfaces takes their colour.
- **Reflections** on puddles, wet ground, glass and polished surfaces, traced in the game's depth.
- **Drawn before the upscaler.** URTI works inside the game's frame, in its linear light, just before DLSS. DLSS
  smooths URTI's result with the rest of the image, the user interface stays untouched, and frame generation carries
  the effect on its generated frames.
- **Found on every frame.** With DLSS, URTI intercepts DLSS's own call. It knows the exact input image, depth and
  motion vectors of each frame, and the exact moment to draw.
- **A real settings window**: presets, each effect on or off with its strength, debug views, and keys you choose.

## Tested games

| Game | Status |
|---|---|
| Stellar Blade | works (DLSS, frame generation on) |
| The Blood of Dawnwalker | works (DLSS, frame generation on) |
| Clair Obscur: Expedition 33 | worked with an earlier build, to be checked again |

Other DirectX 12 Unreal Engine games may work, partly work, or show nothing. DLSS gives the best results. With FSR,
XeSS or TSR, URTI looks for the right moment in the game's barriers, which works in fewer games.

## The menu

Home opens ReShade's menu; URTI has its own window there.

![URTI's window in ReShade's menu](docs/images/urti_menu.jpg)

- **Presets**: Performance, Balanced, Quality, Cinematic.
- **Ambient occlusion**: strength, radius, darkest value, coloured occlusion.
- **Reflections**: strength, roughest surface reflected, environment probe (test), rain.
- **Light bounce**: off by default (test: noisy without a denoiser).
- **View**: the final image, or what URTI sees, such as the surfaces' colour or the materials.
- **Keys**: click a button, then press a key (with Ctrl, Shift or Alt if you want). Ctrl+F7 turns URTI on or off by
  default.
- **Save into urti.ini** keeps the settings for the next session.

| | |
|---|---|
| ![The Blood of Dawnwalker: the material view](docs/images/dawnwalker_material_view.jpg) | ![The Blood of Dawnwalker: the surfaces' colour view](docs/images/dawnwalker_surface_colour_view.jpg) |
| The material view: what URTI reads of roughness and metal. | The surfaces' colour view: the colour URTI uses for coloured occlusion. |

![Stellar Blade: the material view](docs/images/stellarblade_material_view.jpg)

Stellar Blade, material view.

## Installation

You need a DirectX 12 Unreal Engine game and [ReShade](https://reshade.me) 6.8 or newer **with add-on support**.

1. **[Download URTI-Unreal.zip](https://github.com/Skynizz/URTI/releases/latest/download/URTI-Unreal.zip)**.
2. Install ReShade with add-on support for the game (DirectX 12).
3. Copy `urti.addon64` and `urti.ini` next to the game's executable (`<Project>\Binaries\Win64`, where ReShade put
   `dxgi.dll`), or run the script included in the zip:
   ```powershell
   powershell -ExecutionPolicy Bypass -File install_urti.ps1 -List
   powershell -ExecutionPolicy Bypass -File install_urti.ps1 -Game "Stellar"
   ```
   The script keeps every file it replaces as `<name>.before_urti`.
4. In game, turn DLSS on, then open ReShade's menu (Home) to tune URTI.

## How it works

The full story, including the four steps it took to find the right moment in every frame, is in
**[docs/UNREAL.md](docs/UNREAL.md)**. In short:

1. **Where.** URTI draws just before the upscaler: after the scene, its lighting and translucency, and before
   tonemapping and the user interface.
2. **When.** With DLSS, URTI intercepts the game's call to NVIDIA's NGX runtime. The call names the input colour,
   depth and motion vectors. A barrier of URTI's own on the game's command list lets it record its work right there,
   once per real frame. Without DLSS, URTI recognises the upscaler from the game's barriers.
3. **What.** Occlusion and reflections are traced in the frame's depth, with the camera read from Unreal Engine's
   view data. The surfaces' colour comes from Unreal's G-buffer. URTI keeps its own history, reprojected with the
   camera's motion, so its result stays steady while you move.
4. **Then.** The game's state is put back exactly as it was. DLSS, tonemapping, the user interface and frame
   generation run as usual.

**How it evolved.** URTI first recognised the upscaler from the shape of the game's barriers (The Blood of
Dawnwalker). It then learned to record inside the game's own command lists and restore their state (Clair Obscur:
Expedition 33). Stellar Blade showed the limits of barriers: on one real frame in three they did not show the right
moment, and the effect came and went. Intercepting DLSS's own call fixed that. Every real frame now gets the effect,
exactly once.

**Limits.** These effects are computed from the screen, so what is off screen or hidden is not reflected. This is
not yet ray tracing against the scene's geometry. Real ray tracing in Unreal Engine games is the next step (see
[docs/SCENE_HARVEST.md](docs/SCENE_HARVEST.md)).

---

# URTI for Red Dead Redemption 2

URTI adds real-time **ray-traced reflections** to Red Dead Redemption 2. It watches the game's rendering, rebuilds the
scene on its side and casts real rays into it with DXR 1.1 inline ray queries.

![Red Dead Redemption 2 with URTI: a polished parquet hall mirroring the chandelier, the statues and the fireplace](docs/images/rdr2_hall.jpg)

Red Dead Redemption 2 with URTI. The polished parquet mirrors the chandelier, the gilded statues and the candles. The
game has no ray tracing of its own.

| | |
|---|---|
| ![Red Dead Redemption 2 with URTI: a puddle reflecting the house's facade](docs/images/rdr2_street.jpg) | ![Red Dead Redemption 2 with URTI: wet flagstones in an alley](docs/images/rdr2_alley.jpg) |
| A puddle on the cobblestones reflects the facade and its columns. | Wet flagstones in an alley pick up the passers-by and the buildings. |

## What it does

- **Ray-traced reflections** on water, puddles, glass and polished surfaces. They are stable over time and drawn on
  every presented frame, including frame-generated ones.
- **Optional glossy floors**: polished floors close to the camera can get a reflection blurred by their roughness
  (`gloss_min=`). Off by default: sharp mirrors look better than a blurred sheen on every pavement.
- **Off-screen content.** Reflected points that are hidden or off screen take their colour from a world-space radiance
  cache (a spatial hash after NVIDIA's SHaRC) filled from what the screen has shown. Rays that leave the scene read a
  learned sky map.
- **One checkbox.** The ReShade menu shows a single "URTI" box; everything else is tuned automatically.
- **Optional ambient occlusion**, kept in the code and off by default.

## How it works, in short

1. **Geometry capture.** Every draw of the game is replayed through stream output, so URTI gets the triangles exactly
   as the game's vertex shaders transformed them (animation, instancing and terrain tessellation included).
2. **Measurements.** Depth law, field of view, sun direction, sub-pixel jitter and camera motion are measured from the
   game's own frames; nothing is hard-coded per game except a few material slots.
3. **RT scene.** A per-frame acceleration structure for what is near and moving, plus an object cache for everything
   else.
4. **Reflection rays.** Only on surfaces that the game's G-buffer marks as smooth, flat and extended, under a time
   budget enforced every frame.
5. **Stabilisation and composition.** The reflection is denoised, reprojected with the motion of the reflected point,
   and composed on every displayed frame in HDR, leaving the UI untouched.

The full walkthrough, with diagrams and the reasoning behind each step: **[docs/HOW_IT_WORKS.md](docs/HOW_IT_WORKS.md)**.
The log of every experiment and measurement: [docs/JOURNAL.md](docs/JOURNAL.md).

## Tested settings

| Game | Effects | Settings (`urti.ini`) |
|---|---|---|
| Red Dead Redemption 2 | reflections on puddles, wet streets, windows, polished floors | `ui_photo=0`, `ui_zone=0.012,0.69,0.16,0.97`, `jitter=0`, `sun_measure=0` |

## Installation

You need a DXR 1.1 capable GPU (NVIDIA RTX 20 series or newer, AMD RX 6000 or newer) and
[ReShade](https://reshade.me) 6.8 **with add-on support**.

1. **[Download URTI.zip](https://github.com/Skynizz/URTI/releases/download/v108/URTI.zip)** (release v108: the
   compiled add-on, its effects and the Red Dead Redemption 2 profile). The same files are on
   [Nexus Mods](https://www.nexusmods.com/reddeadredemption2/mods/11762?tab=files&file_id=34056).
2. Install ReShade with add-on support into the game folder, for DirectX 12.
3. Copy `urti.addon64` and `urti.ini` next to the game executable, and the files of `reshade-shaders/Shaders` into the
   game's `reshade-shaders/Shaders` folder.
4. In game, open the ReShade menu (Home) and tick **URTI**.

| Key | Action |
|---|---|
| F7 | turn URTI on or off (same as the menu checkbox) |
| F4 | before / after, full screen |
| F5 | split screen, without and with URTI |
| F8 | measurement burst: 30 frames saved without and with URTI |

## Useful settings

| Key | Role | Default |
|---|---|---|
| `refl_ms` | time budget for reflections (ms, 0: no budget) | 3.5 |
| `smooth_min` | smoothness above which a surface is a mirror | 0.5 |
| `gloss_min`, `gloss` | glossy floors: lowest smoothness (0: off) and strength | 0, 1 |
| `radcache` | world radiance cache for hidden and off-screen reflected points | 1 |
| `water_gain` | weight of the reflection on water, relative to Fresnel | 1.5 |
| `lag` | lay each effect layer on the frame it belongs to (frame generation) | 1 |
| `fg_shift` | shift of the effects on generated frames (0: frozen) | 0.5 |
| `hudless` | use the UI-free image provided by the game | 1 |
| `tess` | capture tessellated draws (terrain) | 0 |
| `fov_auto` | measure the game's field of view and correct the projection | 1 |
| `ao` | optional ambient occlusion strength (also needs the hidden `UrtiOcclusion` box) | 1 |

---

# For developers

## Building

Requirements: Windows 10 or 11, Visual Studio 2022 (C++), CMake 3.20 or newer, and
[dxc](https://github.com/microsoft/DirectXShaderCompiler).

```sh
cmake -S urti -B urti/build -DURTI_DXC="C:/path/to/dxc.exe"
cmake --build urti/build --config Release
```

The add-on is written to `urti/build/Release/urti.addon64`. The same add-on serves both forms: `inject=1` in
`urti.ini` (see `kit/unreal/urti.ini`) turns on the Unreal Engine mode.

## Measuring

Every change is judged in the game, against the same frame without URTI:

- **In-game tests.** `tools/reshade/` holds automated tests: launch, walk, turn, bursts, and real-pace films kept in
  GPU memory.
- **Logs.** `urti_log.txt`, next to the game, records what URTI found and did. In Unreal Engine games it shows, for
  each of the last 64 presents, whether the effect was drawn and by which path.
- **Analysis.** `tools/analyse/` holds the analysis tools:

| Tool | Measures |
|---|---|
| `burst_noise.py` | flicker added by URTI on top of what the game itself changes |
| `alignment.py` | alignment at a tenth of a pixel (phase correlation): does the effect follow the image, is it offset, how stable is it |
| `trails.py` | trails while the camera turns |

Perceptual comparisons use NVIDIA's [FLIP](https://github.com/NVlabs/flip).

## Repository layout

| Folder | Content |
|---|---|
| `urti/` | the add-on (C++, HLSL) and its test bench |
| `kit/unreal/` | the Unreal Engine kit's settings and instructions (the release zip adds the add-on and `tools/install/install_urti.ps1`) |
| `reshade/` | the ReShade effects that carry the Red Dead Redemption 2 menu and the depth access |
| `tools/` | installation, in-game automated tests, analysis |
| `docs/` | how it works (Red Dead Redemption 2: `HOW_IT_WORKS.md`, Unreal Engine: `UNREAL.md`), journal, plans |
| `results/` | measurements and captures |

## Related project

URTI grew out of **[KRC](https://github.com/Skynizz/KRC)** (Knowledge Radiance Cache), a research prototype of a
world-space radiance cache that tracks its own uncertainty and updates only what changed.

## License

URTI and KRC code is under the [MIT](LICENSE) license. Third-party code keeps the license of its original project:
`urti/third_party/` (ReShade, Dear ImGui), `reshade/ReShade*.fxh`. NVIDIA's NRD, optionally compiled in, is not part
of the repository.

This project is not affiliated with the developers or publishers of the games shown, nor with Epic Games, NVIDIA or
ReShade.
