<#
Installs URTI into an Unreal Engine game (DirectX 12), safely.

  install_urti.ps1 -List                 lists the Unreal Engine games found in the Steam libraries
  install_urti.ps1 -Game "Stellar"       installs into the game whose folder name contains "Stellar"
  install_urti.ps1 -Path "D:\Games\X"    installs into that folder (searched for the game's executable)

What it does: finds <Project>\Binaries\Win64\<Project>-Win64-Shipping.exe; checks ReShade (dxgi.dll); copies ReShade from -ReShade
when there is none; copies urti.addon64; writes urti.ini only when the game has none. Every file it replaces is kept first as
<name>.before_urti (once: the first original is never overwritten). It never touches ReShade.ini or ReShadePreset.ini when they exist.
#>
param(
    [switch]$List,
    [string]$Game = "",
    [string]$Path = "",
    [string]$Kit = $PSScriptRoot,
    [string]$ReShade = ""   # a ReShade dxgi.dll with add-on support, used only when the game has none
)

function Get-SteamLibraries {
    $roots = @()
    foreach ($key in 'HKCU:\Software\Valve\Steam', 'HKLM:\SOFTWARE\WOW6432Node\Valve\Steam') {
        try { $p = (Get-ItemProperty $key -ErrorAction Stop).SteamPath; if (!$p) { $p = (Get-ItemProperty $key -ErrorAction Stop).InstallPath }; if ($p) { $roots += $p } } catch {}
    }
    $libs = @()
    foreach ($r in $roots) {
        $vdf = Join-Path $r 'steamapps\libraryfolders.vdf'
        if (Test-Path $vdf) {
            foreach ($m in [regex]::Matches((Get-Content $vdf -Raw), '"path"\s+"([^"]+)"')) { $libs += ($m.Groups[1].Value -replace '\\\\', '\') }
        }
        $libs += $r
    }
    $libs | Sort-Object -Unique | ForEach-Object { Join-Path $_ 'steamapps\common' } | Where-Object { Test-Path $_ }
}

function Find-UnrealExe([string]$folder) {
    # Unreal Engine games: <Project>\Binaries\Win64\<exe> beside <Project>\Content\Paks (a launcher may sit at the top; some games rename
    # <Project>-Win64-Shipping.exe): the -Shipping one, otherwise the largest executable there
    $bins = Get-ChildItem $folder -Recurse -Directory -Filter 'Win64' -ErrorAction SilentlyContinue -Depth 3 |
        Where-Object { $_.Parent.Name -eq 'Binaries' -and (Test-Path (Join-Path $_.Parent.Parent.FullName 'Content\Paks')) }
    foreach ($b in $bins) {
        $exes = Get-ChildItem $b.FullName -Filter '*.exe' -ErrorAction SilentlyContinue | Where-Object { $_.Name -notmatch 'crash|report|handler|uploader|install|launcher|redist' }
        $pick = ($exes | Where-Object { $_.Name -like '*-Win64-Shipping.exe' } | Select-Object -First 1)
        if (!$pick) { $pick = $exes | Sort-Object Length -Descending | Select-Object -First 1 }
        if ($pick) { return $pick }
    }
}

function Test-ReShade([string]$dll) {
    if (!(Test-Path $dll)) { return $false }
    return ((Get-Item $dll).VersionInfo.ProductName -eq 'ReShade')
}

function Save-Original([string]$file) {
    # the first original only: an earlier backup is never replaced
    if ((Test-Path $file) -and !(Test-Path "$file.before_urti")) { Copy-Item $file "$file.before_urti" }
}

if ($List) {
    foreach ($common in Get-SteamLibraries) {
        foreach ($g in Get-ChildItem $common -ErrorAction SilentlyContinue | Where-Object { $_.PSIsContainer }) {
            $exe = Find-UnrealExe $g.FullName
            if ($exe) {
                $dir = $exe.DirectoryName
                $state = @()
                $state += if (Test-ReShade "$dir\dxgi.dll") { 'ReShade' } else { 'no ReShade' }
                $state += if (Test-Path "$dir\urti.addon64") { 'URTI' } else { 'no URTI' }
                "{0,-40} {1,-45} {2}" -f $g.Name, $exe.Name, ($state -join ', ')
            }
        }
    }
    return
}

$folder = $Path
if (!$folder -and $Game) {
    $folder = Get-SteamLibraries | ForEach-Object { Get-ChildItem $_ -ErrorAction SilentlyContinue | Where-Object { $_.PSIsContainer -and $_.Name -like "*$Game*" } } |
        Select-Object -First 1 -ExpandProperty FullName
}
if (!$folder -or !(Test-Path $folder)) { throw "Game folder not found (use -List, then -Game <part of its name> or -Path <folder>)" }
$exe = Find-UnrealExe $folder
if (!$exe) { throw "No Unreal Engine executable (*-Win64-Shipping.exe in Binaries\Win64) under $folder" }
$dir = $exe.DirectoryName
if (Get-Process -ErrorAction SilentlyContinue | Where-Object { $_.Path -eq $exe.FullName }) { throw "$($exe.Name) is running: quit the game first" }
"Game: $($exe.FullName)"

# ReShade: kept as it is when present; installed from -ReShade otherwise
if (Test-ReShade "$dir\dxgi.dll") {
    "ReShade: present (version $((Get-Item "$dir\dxgi.dll").VersionInfo.ProductVersion)), left as it is"
} elseif ($ReShade -and (Test-ReShade $ReShade)) {
    Save-Original "$dir\dxgi.dll"
    Copy-Item $ReShade "$dir\dxgi.dll" -Force
    "ReShade: installed from $ReShade"
} else {
    "ReShade: missing. Install ReShade with full add-on support for $($exe.Name) (DirectX 12), or pass -ReShade <its dxgi.dll>"
}

# URTI
Save-Original "$dir\urti.addon64"
Copy-Item (Join-Path $Kit 'urti.addon64') "$dir\urti.addon64" -Force
"URTI: urti.addon64 installed"
if (Test-Path "$dir\urti.ini") {
    "URTI: urti.ini already there, kept (the game's own settings)"
} else {
    Copy-Item (Join-Path $Kit 'urti.ini') "$dir\urti.ini"
    "URTI: urti.ini written (defaults)"
}
"Next: start the game with DLSS (or FSR / XeSS / TSR) on; ReShade's menu (Home), tab URTI, section 'Adaptation to this game'."
