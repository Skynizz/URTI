URTI for Unreal Engine games (DirectX 12)
=========================================

Ambient occlusion, coloured occlusion and reflections added inside the game's own frame, just before its upscaler
(DLSS, FSR, XeSS or TSR). A ReShade add-on: no game file is modified.

Works today in: Stellar Blade, The Blood of Dawnwalker. Other Unreal Engine games may work, partly work, or show
nothing: this is a work in progress. Single player only: never use it online.

Requirements
- A DirectX 12 Unreal Engine game.
- ReShade 6.8 or newer WITH full add-on support, installed for the game's executable (DirectX 12).
- Best results with DLSS on (NVIDIA): URTI finds the exact place of DLSS in each frame. With FSR, XeSS or TSR it
  looks for that place from the game's barriers, which works in fewer games.

Installation, with the script
1. Install ReShade with add-on support for the game first.
2. Open PowerShell in this folder, then:
     powershell -ExecutionPolicy Bypass -File install_urti.ps1 -List
     powershell -ExecutionPolicy Bypass -File install_urti.ps1 -Game "Stellar"
   (-Game takes part of the game's folder name; -Path "D:\Games\X" takes a folder.)
   Every file it replaces is kept first as <name>.before_urti.

Installation, by hand
1. Install ReShade with add-on support for the game.
2. Copy urti.addon64 and urti.ini next to the game's executable
   (<Game>\<Project>\Binaries\Win64, the folder where ReShade put dxgi.dll).

In game
- Turn the upscaler on (DLSS preferred).
- Home opens ReShade's menu; URTI has its own window there: presets (Performance, Balanced, Quality, Cinematic),
  each effect on or off with its strength, debug views, and "Save into urti.ini".
- Ctrl+F7 turns URTI on or off (before / after). Every key can be changed in the menu, section Keys.

Removal
- Delete urti.addon64 and urti.ini (and ReShade if you no longer want it).
