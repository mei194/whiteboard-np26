#!/usr/bin/env bash
# Sticky notes: create, draw on, drag (UDP live + TCP final), erase on a note,
# canvas strokes stay under notes, two-user midpoint drag, late-join snapshot.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtestN; rm -rf "$OUT"; mkdir -p "$OUT"
PORT=47841
TB=46
NOTE_BTN="422 22"; ERASER_BTN="310 22"; BLACK_BTN="27 22"
YELLOW="#FFF27A"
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
offcanvas() { for d in 91 92 93; do DISPLAY=":$d" xdotool mousemove 1200 10 2>/dev/null; done; sleep 0.5; }
down() { DISPLAY=":$1" xdotool mousemove $2 $(($3+TB)) mousedown 1; }
up()   { DISPLAY=":$1" xdotool mouseup 1; }
moveto() {  # display x1 y1 x2 y2 steps   (button state unchanged)
    for i in $(seq 1 $6); do
        DISPLAY=":$1" xdotool mousemove $(($2+($4-$2)*i/$6)) $(($3+TB+($5-$3)*i/$6))
    done
}
drag() { down $1 $2 $3; moveto "$@"; up $1; }

DISPLAY=:91 ./whiteboard --user alice --room notes --host --port $PORT >"$OUT/alice.out" 2>"$OUT/alice.log" &
sleep 1
DISPLAY=:92 ./whiteboard --user bob --room notes --join 127.0.0.1:$PORT >"$OUT/bob.out" 2>"$OUT/bob.log" &
sleep 1.5

# 1. alice adds a note: first note lands at (488,238), 200x200, bar 24 px
DISPLAY=:91 xdotool mousemove $NOTE_BTN click 1
sleep 0.4
check "note appears for bob"          "$(pixel 92 588 350)" "$YELLOW"
check "note has a drag bar"           "$(pixel 92 520 245)" "#F4D646"

# 2. bob draws on the note body
drag 92 520 320 650 320 20
sleep 0.4
check "stroke on note (alice)"        "$(pixel 91 588 320)" "#202020"

# 3. alice drags the note by its bar by (+300,+200), checking mid-drag (UDP)
down 91 588 250
moveto 91 588 250 738 350 15
sleep 0.3
check "mid-drag: bob sees note moved" "$(pixel 92 690 450)" "$YELLOW"
moveto 91 738 350 888 450 15
up 91
sleep 0.5
# note is now at (788,438)
check "old spot is empty"             "$(pixel 92 588 350)" "#FFFFFF"
check "note at new spot (bob)"        "$(pixel 92 888 560)" "$YELLOW"
check "its drawing moved with it"     "$(pixel 92 888 520)" "#202020"

# 4. eraser on the note reveals yellow, not white
DISPLAY=:92 xdotool mousemove $ERASER_BTN click 1
drag 92 888 495 888 545 10
sleep 0.4
check "erased on note -> yellow"      "$(pixel 91 888 520)" "$YELLOW"
DISPLAY=:92 xdotool mousemove $BLACK_BTN click 1

# 5. a canvas stroke crossing the note goes underneath it
drag 91 700 600 1100 600 30
sleep 0.4
check "canvas stroke visible"         "$(pixel 92 720 600)" "#202020"
check "hidden under the note"         "$(pixel 92 888 600)" "$YELLOW"

# 6. both grab the bar; alice moves +100 in x, bob holds still: midpoint +50
down 91 850 450
sleep 0.2
down 92 920 450
sleep 0.3
moveto 91 850 450 950 450 20
sleep 0.3
check "midpoint while held (bob)"     "$(pixel 92 841 560)" "$YELLOW"
check "left of new edge is empty"     "$(pixel 92 836 560)" "#FFFFFF"
up 91; sleep 0.2; up 92
sleep 0.5
check "host saw 2 grabbers"           "$(grep -c "grabbed note 1 (2 grabbers)" "$OUT/alice.log")" "1"
check "final position (838,438)"      "$(grep -c "released note 1 at (838.0, 438.0), 0 grabbers left" "$OUT/alice.log")" "1"

# 7. late joiner gets notes + note strokes + order
DISPLAY=:93 ./whiteboard --user carol --room notes --join 127.0.0.1:$PORT >"$OUT/carol.out" 2>"$OUT/carol.log" &
sleep 1.5
offcanvas
canvas 91 "$OUT/alice.png"; canvas 92 "$OUT/bob.png"; canvas 93 "$OUT/carol.png"
check "alice == bob"                  "$(diffpx "$OUT/alice.png" "$OUT/bob.png")" "0"
check "alice == carol (snapshot)"     "$(diffpx "$OUT/alice.png" "$OUT/carol.png")" "0"
DISPLAY=:93 import -window root "$OUT/carol_full.png"
grep -E "released note" "$OUT/alice.log"
echo "RESULT: $PASS passed, $FAIL failed"
