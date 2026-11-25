#!/bin/sh
# URTI compatibility probe: what would URTI's capture get in this game? No input is sent to the game.
#
#   tools/reshade/urti_probe.sh NAME RESHADE_DIR STEAM_APPID EXE [MAX_SECONDS]
#   tools/reshade/urti_probe.sh --play NAME RESHADE_DIR STEAM_APPID EXE
#
# --play: the player launches and plays the game themselves; the probe only installs the two files, waits for
# the game to start and then to be closed by the player (no time limit, no closing), then restores the folder.
# The start screens alone show little (a title screen draws a handful of quads): --play gives the real
# rendering, including what only appears in game (mesh shaders, the game's own ray tracing structures).
#
# RESHADE_DIR is the folder of an existing ReShade 6.8 install WITH add-on support (dxgi.dll or ReShade64.dll):
# only urti.addon64 and urti.ini (live=0, shader_bank=1) are added there, then removed. The game is launched
# through Steam, left at its start screens until it stops creating pipelines (60 s without a new one) or
# MAX_SECONDS (default 420), then closed. Results go to $URTI_PROBES/NAME (default F:/URTI_probes, outside the
# repository: the bank holds the game's compiled shaders): the bank, URTI's log, and census.txt.
# Single-player games only: never on a game with anti-cheat or online play.
set -e
PLAY=0; [ "$1" = "--play" ] && { PLAY=1; shift; }
NAME=$1; DIR=$2; APPID=$3; EXE=$4; MAX=${5:-420}
[ -n "$EXE" ] || { echo "usage: $0 NAME RESHADE_DIR STEAM_APPID EXE [MAX_SECONDS]"; exit 2; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
OUT="${URTI_PROBES:-/f/URTI_probes}/$NAME"
ADDON="$ROOT/urti/build/Release/urti.addon64"

running() { tasklist //NH //FI "IMAGENAME eq $EXE" | grep -qi "$EXE"; }
running && { echo "$EXE is running: probe refused"; exit 1; }
[ -f "$DIR/urti.addon64" ] || [ -f "$DIR/urti.ini" ] && { echo "URTI files already in $DIR: probe refused"; exit 1; }
[ -f "$DIR/dxgi.dll" ] || [ -f "$DIR/ReShade64.dll" ] || { echo "no ReShade in $DIR"; exit 1; }
[ -d "$DIR/shader_bank" ] && { echo "$DIR/shader_bank already exists: probe refused"; exit 1; }

mkdir -p "$OUT"
before=$(ls -A "$DIR" | sort | md5sum)
cleanup() {
    if running; then
        taskkill //IM "$EXE" >/dev/null 2>&1 || true
        n=0; while running && [ $n -lt 30 ]; do n=$((n+1)); sleep 1; done
        running && taskkill //F //IM "$EXE" >/dev/null 2>&1 || true
        sleep 3
    fi
    [ -d "$DIR/shader_bank" ] && { rm -rf "${OUT:?}/shader_bank"; mv "$DIR/shader_bank" "$OUT/"; }
    [ -f "$DIR/urti_log.txt" ] && mv "$DIR/urti_log.txt" "$OUT/"
    rm -f "$DIR/urti.addon64" "$DIR/urti.ini" "$DIR/urti_calib.ini"
    after=$(ls -A "$DIR" | sort | md5sum)
    if [ "$before" = "$after" ]; then echo "game folder restored"; else echo "WARNING: game folder differs from before:"; ls -A "$DIR"; fi
}
trap cleanup EXIT

cp "$ADDON" "$DIR/urti.addon64"
printf 'live=0\nshader_bank=1\n' > "$DIR/urti.ini"
if [ $PLAY = 1 ]; then
    echo "files installed: launch $NAME and play; close the game when done"
    while ! running; do sleep 5; done
    echo "game started"
    while running; do sleep 10; done
    echo "game closed by the player"
    MAX=0
fi
[ $PLAY = 0 ] && cmd //c start "" "steam://rungameid/$APPID" && echo "launched $NAME through Steam"

t=0; last=0; lastChange=0; seen=0
while [ $t -lt "$MAX" ]; do
    sleep 5; t=$((t+5))
    running && seen=1
    if [ $seen = 1 ] && ! running; then echo "the game closed after $t s"; break; fi
    n=0; [ -f "$DIR/shader_bank/manifest.txt" ] && n=$(wc -l < "$DIR/shader_bank/manifest.txt")
    if [ "$n" != "$last" ]; then last=$n; lastChange=$t; fi
    if [ "$n" -gt 0 ] && [ $((t - lastChange)) -ge 60 ]; then echo "no new pipeline for 60 s ($n pipelines, $t s)"; break; fi
    [ $((t % 60)) = 0 ] && echo "$t s: $n pipelines"
done
[ $PLAY = 0 ] && [ $t -ge "$MAX" ] && echo "time limit: $last pipelines"
cleanup
trap - EXIT
if [ -f "$OUT/shader_bank/manifest.txt" ]; then
    python "$ROOT/tools/analyse/shader_bank.py" "$OUT" | tee "$OUT/census.txt"
    if [ -d "$OUT/shader_bank/gbuffer" ]; then python "$ROOT/tools/analyse/gbuffer_snap.py" "$OUT" | tee "$OUT/gbuffer.txt"; fi
else
    echo "no pipeline recorded (game not started, not DirectX 12, or ReShade did not load the add-on)"
fi
