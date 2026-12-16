#!/usr/bin/env bash
# Eraser test: erasing is synced (preview + final), ordered, and in snapshots.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtestE; rm -rf "$OUT"; mkdir -p "$OUT"
PORT=47831
TB=46
ERASER_BTN="310 22"           # toolbar position of the Eraser button
export GDK_BACKEND=x11 NO_AT_BRIDGE=1 WB_DEBUG=1
PASS=0; FAIL=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; PASS=$((PASS+1)); else echo "FAIL $1 (got '$2', want '$3')"; FAIL=$((FAIL+1)); fi; }

for d in 91 92 93; do Xvfb ":$d" -screen 0 1400x950x24 >/dev/null 2>&1 </dev/null & echo $! >> "$OUT/pids"; done
sleep 1
cleanup() { kill $(jobs -p) 2>/dev/null; kill $(cat "$OUT/pids") 2>/dev/null; }
trap cleanup EXIT

pixel() { DISPLAY=":$1" import -window root -depth 8 -crop 1x1+$2+$(($3+TB)) txt:- 2>/dev/null | grep -o "#[0-9A-F]\{6\}" | head -1; }
canvas() { DISPLAY=":$1" import -window root -crop 1280x720+0+$TB +repage "$2"; }
diffpx() { compare -metric AE "$1" "$2" null: 2>&1 | cut -d" " -f1; }
offcanvas() { for d in 91 92 93; do DISPLAY=":$d" xdotool mousemove 900 10 2>/dev/null; done; sleep 0.4; }
drag() {  # display x1 y1 x2 y2 steps [hold]
    DISPLAY=":$1" xdotool mousemove $2 $(($3+TB)) mousedown 1
    for i in $(seq 1 $6); do
        DISPLAY=":$1" xdotool mousemove $(($2+($4-$2)*i/$6)) $(($3+TB+($5-$3)*i/$6))
    done
    [ "${7:-}" = hold ] || DISPLAY=":$1" xdotool mouseup 1
}

DISPLAY=:91 ./whiteboard --user alice --room erase --host --port $PORT >"$OUT/alice.log" 2>&1 &
sleep 1
DISPLAY=:92 ./whiteboard --user bob --room erase --join 127.0.0.1:$PORT >"$OUT/bob.log" 2>&1 &
sleep 1.5

# alice draws a black line
drag 91 100 300 900 300 40
sleep 0.3
check "line drawn"                   "$(pixel 92 500 300)" "#202020"

# bob picks the eraser and wipes across the middle of the line (pen held)
DISPLAY=:92 xdotool mousemove $ERASER_BTN click 1
drag 92 500 250 500 350 20 hold
sleep 0.3
check "eraser preview on alice"      "$(pixel 91 500 300)" "#FFFFFF"
check "rest of line untouched"       "$(pixel 91 300 300)" "#202020"
DISPLAY=:92 xdotool mouseup 1
sleep 0.4
check "erased on alice (final)"      "$(pixel 91 500 300)" "#FFFFFF"
check "erased on bob (final)"        "$(pixel 92 500 300)" "#FFFFFF"

# order: a red stroke drawn after the erase must stay visible
DISPLAY=:91 xdotool mousemove 70 22 click 1      # alice: red swatch
drag 91 500 200 500 400 20
sleep 0.4
check "later stroke not erased"      "$(pixel 92 500 300)" "#D62828"

# late joiner replays strokes + erase in host order
DISPLAY=:93 ./whiteboard --user carol --room erase --join 127.0.0.1:$PORT >"$OUT/carol.log" 2>&1 &
sleep 1.5
offcanvas
canvas 91 "$OUT/alice.png"; canvas 92 "$OUT/bob.png"; canvas 93 "$OUT/carol.png"
check "alice == bob"                 "$(diffpx "$OUT/alice.png" "$OUT/bob.png")" "0"
check "alice == carol (snapshot)"    "$(diffpx "$OUT/alice.png" "$OUT/carol.png")" "0"
check "carol: gap in black line"     "$(pixel 93 495 300)" "#FFFFFF"
DISPLAY=:93 import -window root "$OUT/carol_full.png"
echo "RESULT: $PASS passed, $FAIL failed"
