#!/usr/bin/env bash
# Remote cursors show the sender's tool: with the pen an arrow in the pen's
# color, with the eraser a ring of the eraser's size (no arrow).
set -u
cd "$(dirname "$0")/.."
export GDK_BACKEND=x11 NO_AT_BRIDGE=1
OUT=$(mktemp -d); PORT=47914; TB=46
BLACK_BTN="27 22"; RED_BTN="71 22"; BLUE_BTN="115 22"; ERASER_BTN="310 22"
PASS=0; FAIL=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; PASS=$((PASS+1));
          else echo "FAIL $1 (got '$2', want '$3')"; FAIL=$((FAIL+1)); fi; }
checkNot() { if [ "$2" != "$3" ]; then echo "PASS $1"; PASS=$((PASS+1));
             else echo "FAIL $1 (got '$2', must differ)"; FAIL=$((FAIL+1)); fi; }
pixel() { DISPLAY=":$1" import -window root -depth 8 -crop 1x1+$2+$(($3+TB)) -format "#%[hex:p{0,0}]" info:; }
for d in 95 96; do Xvfb :$d -screen 0 1400x900x24 >/dev/null 2>&1 & done; sleep 1
cleanup() { kill $A $B 2>/dev/null; sleep 0.3; pkill -f "Xvfb :95"; pkill -f "Xvfb :96"; rm -rf "$OUT"; }
DISPLAY=:95 ./whiteboard --user alice --room cur --host --port $PORT >"$OUT/a.out" 2>&1 & A=$!
sleep 1.5
DISPLAY=:96 ./whiteboard --user bob --room cur --join 127.0.0.1:$PORT >"$OUT/b.out" 2>&1 & B=$!
trap cleanup EXIT
sleep 1.5
for d in 95 96; do W=$(DISPLAY=:$d timeout 5 xdotool search --sync --name "Whiteboard - room" | head -1)
                   DISPLAY=:$d xdotool windowmove $W 0 0; done
DISPLAY=:96 xdotool mousemove 1350 880
X=400; Y=300
point() { DISPLAY=:95 xdotool mousemove $X $((Y+TB+5)) mousemove $X $((Y+TB)); sleep 0.5; }
tool() { DISPLAY=:95 xdotool mousemove $1 $2 click 1; sleep 0.2; point; }

point
check    "pen: black arrow"            "$(pixel 96 $((X+2)) $((Y+5)))" "#202020"
tool $RED_BTN
check    "pen: arrow turns red"        "$(pixel 96 $((X+2)) $((Y+5)))" "#D62828"
tool $BLUE_BTN
check    "pen: arrow turns blue"       "$(pixel 96 $((X+2)) $((Y+5)))" "#1D4ED8"
check    "name tag keeps user color"   "$(pixel 96 $((X+14)) $((Y+27)))" "#E6194B"   # alice: first user color
tool $ERASER_BTN
check    "eraser: no arrow (inside)"   "$(pixel 96 $((X+2)) $((Y+5)))" "#FFFFFF"
checkNot "eraser: ring (r=10)"         "$(pixel 96 $((X-10)) $Y)" "#FFFFFF"
check    "eraser: nothing outside"     "$(pixel 96 $((X-16)) $Y)" "#FFFFFF"
tool $BLACK_BTN
check    "back to pen: black arrow"    "$(pixel 96 $((X+2)) $((Y+5)))" "#202020"
echo "RESULT: $PASS passed, $FAIL failed"
