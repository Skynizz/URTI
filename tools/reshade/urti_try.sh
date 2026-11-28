#!/bin/sh
# Tries URTI's live mode in a game that already has its own ReShade 6.8 add-on install, reversibly.
#
#   tools/reshade/urti_try.sh install RESHADE_DIR [urti.ini lines separated by ;]
#   tools/reshade/urti_try.sh remove RESHADE_DIR
#
# install: backs up ReShade.ini (and ReShadePreset.ini if there is one) to urti_try_backup/, adds this
# repository's reshade folder to the effect search paths, enables the URTI technique in the preset, and copies
# urti.addon64 with a urti.ini (live=1 plus the given lines). remove: puts the backed up files back, deletes what
# install added (and urti_calib.ini, urti_log.txt is moved to $URTI_PROBES/try_<folder name>), and checks that the
# folder listing is the one from before. Single-player games only: never with anti-cheat or online play.
set -e
ACTION=$1; DIR=$2; EXTRA=$3
[ -n "$DIR" ] || { echo "usage: $0 install|remove RESHADE_DIR [ini lines]"; exit 2; }
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
BK="$DIR/urti_try_backup"
EFFECTS=$(cygpath -w "$ROOT/reshade" 2>/dev/null || echo "$ROOT/reshade")

case "$ACTION" in
install)
    [ -d "$BK" ] && { echo "already installed (backup folder present): remove first"; exit 1; }
    [ -f "$DIR/ReShade.ini" ] || { echo "no ReShade.ini in $DIR"; exit 1; }
    [ -f "$DIR/urti.addon64" ] && { echo "urti.addon64 already present: refused"; exit 1; }
    before=$(ls -A "$DIR" | sort)
    mkdir "$BK"
    printf '%s\n' "$before" > "$BK/listing.txt"
    cp "$DIR/ReShade.ini" "$BK/"
    [ -f "$DIR/ReShadePreset.ini" ] && cp "$DIR/ReShadePreset.ini" "$BK/"
    python - "$DIR/ReShade.ini" "$EFFECTS" <<'EOF'
import sys
path, effects = sys.argv[1], sys.argv[2]
raw = open(path, 'rb').read()
nl = b'\r\n' if b'\r\n' in raw else b'\n'
lines = raw.decode('utf-8', 'surrogateescape').split(nl.decode())
for i, l in enumerate(lines):
    for key in ('EffectSearchPaths=', 'TextureSearchPaths='):
        if l.startswith(key) and effects.lower() not in l.lower():
            lines[i] = l + (',' if l[len(key):] else '') + effects
open(path, 'wb').write(nl.decode().join(lines).encode('utf-8', 'surrogateescape'))
EOF
    preset=$(sed -n 's/^PresetPath=//p' "$DIR/ReShade.ini" | tr -d '\r' | sed 's/^\.\\//')
    [ -n "$preset" ] || preset=ReShadePreset.ini
    if [ -f "$DIR/$preset" ] && grep -q "^Techniques=" "$DIR/$preset"; then
        grep -q "URTI@urti.fx" "$DIR/$preset" || sed -i 's/^Techniques=\(.*\)$/Techniques=\1,URTI@urti.fx/' "$DIR/$preset"
    else
        printf 'Techniques=URTI@urti.fx\nTechniqueSorting=URTI@urti.fx\n' >> "$DIR/$preset"
    fi
    echo "$preset" > "$BK/preset_name.txt"
    cp "$ROOT/urti/build/Release/urti.addon64" "$DIR/"
    { printf 'live=1\n'; [ -n "$EXTRA" ] && printf '%s\n' "$EXTRA" | tr ';' '\n'; } > "$DIR/urti.ini"
    echo "installed (backup in $BK); effects from $EFFECTS"
    ;;
remove)
    [ -d "$BK" ] || { echo "nothing to remove (no backup folder)"; exit 1; }
    preset=$(cat "$BK/preset_name.txt" 2>/dev/null || echo ReShadePreset.ini)
    cp "$BK/ReShade.ini" "$DIR/ReShade.ini"
    if [ -f "$BK/$(basename "$preset")" ]; then cp "$BK/$(basename "$preset")" "$DIR/$preset"; else rm -f "$DIR/$preset"; fi
    OUT="${URTI_PROBES:-/f/URTI_probes}/try_$(basename "$DIR")"
    mkdir -p "$OUT"
    [ -f "$DIR/urti_log.txt" ] && mv "$DIR/urti_log.txt" "$OUT/urti_log_$(date +%Y%m%d_%H%M%S).txt"
    rm -f "$DIR/urti.addon64" "$DIR/urti.ini" "$DIR/urti_calib.ini"
    listing=$(cat "$BK/listing.txt")
    rm -rf "$BK"
    if [ "$(ls -A "$DIR" | sort)" = "$listing" ]; then
        echo "game folder restored"
    else
        echo "WARNING: game folder differs from before (< now, > before):"
        printf '%s\n' "$listing" > "$OUT/listing_before.txt"
        ls -A "$DIR" | sort | diff - "$OUT/listing_before.txt" || true
    fi
    ;;
*)
    echo "usage: $0 install|remove RESHADE_DIR [ini lines]"; exit 2 ;;
esac
