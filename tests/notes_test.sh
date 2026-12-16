#!/usr/bin/env bash
# Sticky notes: hover delete button, 2x zoom view (the only place to draw on a
# note), toolbar in zoom, Esc / click-outside, drag from anywhere, two-user
# midpoint drag, delete, late-join snapshot.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtestN; rm -rf "$OUT"; mkdir -p "$OUT"
PORT=47841
TB=46
NOTE_BTN="422 22"; ERASER_BTN="310 22"; BLACK_BTN="27 22"; RED_BTN="70 22"
YELLOW="#FFF27A"; DELETE_RED="#D93333"; DIMMED="#8C8C8C"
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
move() { DISPLAY=":$1" xdotool mousemove $2 $(($3+TB)); }
down() { DISPLAY=":$1" xdotool mousemove $2 $(($3+TB)) mousedown 1; }
up()   { DISPLAY=":$1" xdotool mouseup 1; }
click() { DISPLAY=":$1" xdotool mousemove $2 $(($3+TB)) click 1; }
tbclick() { DISPLAY=":$1" xdotool mousemove $2 $3 click 1; }   # toolbar (screen coords)
dblclick() { DISPLAY=":$1" xdotool mousemove $2 $(($3+TB)) click --repeat 2 --delay 60 1; }
moveto() {  # display x1 y1 x2 y2 steps   (button state unchanged)
    for i in $(seq 1 $6); do
        DISPLAY=":$1" xdotool mousemove $(($2+($4-$2)*i/$6)) $(($3+TB+($5-$3)*i/$6))
    done
}
drag() { down $1 $2 $3; moveto "$@"; up $1; }
esc() { DISPLAY=":$1" xdotool search --name "Whiteboard - room" windowfocus --sync key Escape 2>/dev/null; }

DISPLAY=:91 ./whiteboard --user alice --room notes --host --port $PORT >"$OUT/alice.out" 2>"$OUT/alice.log" &
sleep 1
DISPLAY=:92 ./whiteboard --user bob --room notes --join 127.0.0.1:$PORT >"$OUT/bob.out" 2>"$OUT/bob.log" &
sleep 1.5

# note 1 at (488,238), 200x200
DISPLAY=:91 xdotool mousemove $NOTE_BTN click 1
sleep 0.4
check "note appears for bob"             "$(pixel 92 588 338)" "$YELLOW"
check "no drag bar any more"             "$(pixel 92 520 245)" "$YELLOW"

# --- delete button: only while hovering the top-right corner (local only)
move 91 678 248; sleep 0.3
check "hover corner shows delete button" "$(pixel 91 666 253)" "$DELETE_RED"
check "other users don't see it"         "$(pixel 92 666 253)" "$YELLOW"
move 91 588 400; sleep 0.3
check "button hidden away from corner"   "$(pixel 91 666 253)" "$YELLOW"

# --- double-click opens the 2x view; the note does not move
dblclick 91 588 338; sleep 0.5
check "zoom view: canvas dimmed"         "$(pixel 91 100 100)" "$DIMMED"
check "zoom view: note at 2x in middle"  "$(pixel 91 640 360)" "$YELLOW"
check "only for alice"                   "$(pixel 92 100 100)" "#FFFFFF"
# no grab/release round trip at all: nothing changes under the opening view
check "double-click sends no grab"       "$(grep -c "grabbed note 1\|released note 1" "$OUT/alice.log")" "0"

# --- draw in the zoom view: panel (500,300)->(800,300) = note (30,70)->(180,70)
drag 91 500 300 800 300 20; sleep 0.4
check "stroke in zoom view (alice)"      "$(pixel 91 640 300)" "#202020"
check "lands on the real note (bob)"     "$(pixel 92 588 308)" "#202020"
# toolbar still works: red pen, note (30,120)->(180,120)
tbclick 91 $RED_BTN
drag 91 500 400 800 400 20; sleep 0.4
check "toolbar usable in zoom (red)"     "$(pixel 92 588 358)" "#D62828"
DISPLAY=:91 import -window root "$OUT/zoom.png"

# --- Esc closes the view
esc 91; sleep 0.4
check "Esc closes the zoom view"         "$(pixel 91 100 100)" "#FFFFFF"
# --- click outside closes it too; eraser works in the view
dblclick 91 588 338; sleep 0.4
tbclick 91 $ERASER_BTN
drag 91 640 250 640 350 10; sleep 0.4    # erase across note (100,70)
check "eraser in zoom -> yellow (bob)"   "$(pixel 92 588 308)" "$YELLOW"
click 91 100 100; sleep 0.4
check "click outside closes the view"    "$(pixel 91 100 100)" "#FFFFFF"
tbclick 91 $BLACK_BTN
check "normal view: pressing on a note does not draw" "$(grep -c "deleted" "$OUT/alice.log")" "0"

# --- drag from anywhere on the note (not a bar): +300,+100 -> (788,338)
drag 91 600 400 900 500 20; sleep 0.5
check "dragged from its middle"          "$(pixel 92 893 458)" "#D62828"
check "old spot empty"                   "$(pixel 92 560 300)" "#FFFFFF"

# --- canvas stroke goes under the note
drag 92 700 500 1100 500 30; sleep 0.4
check "canvas stroke visible"            "$(pixel 91 720 500)" "#202020"
check "hidden under the note"            "$(pixel 91 888 500)" "$YELLOW"

# --- both grab the note; alice moves +100, bob holds still: +50 -> (838,338)
down 91 850 450; sleep 0.2
down 92 920 450; sleep 0.6    # held still past the double-click time: grabbed
moveto 91 850 450 950 450 20; sleep 0.3
check "midpoint while held (bob)"        "$(pixel 92 841 400)" "$YELLOW"
check "left of new edge is empty"        "$(pixel 92 836 400)" "#FFFFFF"
up 91; sleep 0.2; up 92; sleep 0.5
check "final position (838,338)"         "$(grep -c "released note 1 at (838.0, 338.0), 0 grabbers left" "$OUT/alice.log")" "1"

# --- bob deletes it with the corner button
move 92 1028 348; sleep 0.3
click 92 1028 348; sleep 0.5
check "host deleted note 1"              "$(grep -c "deleted note 1" "$OUT/alice.log")" "1"
check "note gone (alice)"                "$(pixel 91 938 420)" "#FFFFFF"
check "canvas stroke under it revealed"  "$(pixel 91 900 500)" "#202020"

# --- late joiner: same canvas, no note, no note strokes
DISPLAY=:93 ./whiteboard --user carol --room notes --join 127.0.0.1:$PORT >"$OUT/carol.out" 2>"$OUT/carol.log" &
sleep 1.5
offcanvas
canvas 91 "$OUT/alice.png"; canvas 92 "$OUT/bob.png"; canvas 93 "$OUT/carol.png"
check "alice == bob"                     "$(diffpx "$OUT/alice.png" "$OUT/bob.png")" "0"
check "alice == carol (snapshot)"        "$(diffpx "$OUT/alice.png" "$OUT/carol.png")" "0"
echo "RESULT: $PASS passed, $FAIL failed"
