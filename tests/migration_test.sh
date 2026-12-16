#!/usr/bin/env bash
# Host migration: when the host leaves, the earliest-joined remaining user
# hosts the room with all its content; when nobody is left, the room closes.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtestM; rm -rf "$OUT"; mkdir -p "$OUT"
TB=46
NOTE_BTN="422 22"
export GDK_BACKEND=x11 NO_AT_BRIDGE=1 WB_DEBUG=1
PASS=0; FAIL=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; PASS=$((PASS+1)); else echo "FAIL $1 (got '$2', want '$3')"; FAIL=$((FAIL+1)); fi; }

for d in 91 92 93 94 95; do Xvfb ":$d" -screen 0 1400x950x24 >/dev/null 2>&1 </dev/null & echo $! >> "$OUT/pids"; done
sleep 1
cleanup() { kill $(jobs -p) 2>/dev/null; kill $(cat "$OUT/pids") 2>/dev/null; }
trap cleanup EXIT

pixel() { DISPLAY=":$1" import -window root -depth 8 -crop 1x1+$2+$(($3+TB)) txt:- 2>/dev/null | grep -o "#[0-9A-F]\{6\}" | head -1; }
canvas() { DISPLAY=":$1" import -window root -crop 1280x720+0+$TB +repage "$2"; }
diffpx() { compare -metric AE "$1" "$2" null: 2>&1 | cut -d" " -f1; }
offcanvas() { for d in "$@"; do DISPLAY=":$d" xdotool mousemove 1200 10; done; sleep 0.6; }
drag() {
    DISPLAY=":$1" xdotool mousemove $2 $(($3+TB)) mousedown 1
    for i in $(seq 1 $6); do DISPLAY=":$1" xdotool mousemove $(($2+($4-$2)*i/$6)) $(($3+TB+($5-$3)*i/$6)); done
    DISPLAY=":$1" xdotool mouseup 1
}
alive() { kill -0 "$1" 2>/dev/null && echo yes || echo no; }

# alice hosts; bob, then carol join by code
DISPLAY=:91 ./whiteboard --user alice --create >"$OUT/alice.out" 2>"$OUT/alice.log" & ALICE=$!
sleep 1.5
CODE=$(grep -o "Hosting room [A-Z0-9]*" "$OUT/alice.out" | cut -d" " -f3)
echo "room: $CODE"
DISPLAY=:92 ./whiteboard --user bob   --room "$CODE" >"$OUT/bob.out" 2>"$OUT/bob.log" & BOB=$!
sleep 1.5
DISPLAY=:93 ./whiteboard --user carol --room "$CODE" >"$OUT/carol.out" 2>"$OUT/carol.log" & CAROL=$!
sleep 1.5

# some content: strokes, a note, a stroke on the note
drag 91 100 100 600 150 20
drag 92 100 600 900 650 20
DISPLAY=:91 xdotool mousemove $NOTE_BTN click 1; sleep 0.3
# carol draws on the note: double-click opens the 2x view, click outside closes
DISPLAY=:93 xdotool mousemove 588 $((338+TB)) click --repeat 2 --delay 60 1; sleep 0.3
drag 93 500 300 800 420 15
DISPLAY=:93 xdotool mousemove 100 $((100+TB)) click 1
sleep 0.5
offcanvas 91 92 93
canvas 92 "$OUT/before.png"

# --- the host (alice) leaves: bob joined first -> bob hosts
kill -TERM $ALICE
sleep 3
check "alice exited"                    "$(alive $ALICE)" "no"
check "bob is the new host"             "$(grep -c "Now hosting room $CODE" "$OUT/bob.out")" "1"
check "carol re-joined bob's room"      "$(grep -c "Re-joined room $CODE, now hosted by bob" "$OUT/carol.out")" "1"
check "carol kept her rank"             "$(grep -c 'joined as "carol" (rank 3)' "$OUT/bob.log")" "1"
offcanvas 92 93
canvas 92 "$OUT/bob1.png"; canvas 93 "$OUT/carol1.png"
check "bob's canvas unchanged"          "$(diffpx "$OUT/before.png" "$OUT/bob1.png")" "0"
check "carol's canvas == bob's"         "$(diffpx "$OUT/bob1.png" "$OUT/carol1.png")" "0"

# the room keeps working: new strokes, new members
drag 92 300 500 700 500 15
sleep 0.4
check "carol sees bob's new stroke"     "$(pixel 93 500 500)" "#202020"
DISPLAY=:94 ./whiteboard --user dave --room "$CODE" >"$OUT/dave.out" 2>"$OUT/dave.log" & DAVE=$!
sleep 2
check "dave found bob's room"           "$(grep -c "Joining bob's room $CODE" "$OUT/dave.out")" "1"
offcanvas 92 93 94
canvas 92 "$OUT/bob2.png"; canvas 94 "$OUT/dave2.png"
check "dave's canvas == bob's"          "$(diffpx "$OUT/bob2.png" "$OUT/dave2.png")" "0"

# --- bob (host) leaves: carol joined before dave -> carol hosts
kill -TERM $BOB
sleep 3
check "carol is the new host"           "$(grep -c "Now hosting room $CODE" "$OUT/carol.out")" "1"
check "dave re-joined carol's room"     "$(grep -c "Re-joined room $CODE, now hosted by carol" "$OUT/dave.out")" "1"
offcanvas 93 94
canvas 93 "$OUT/carol3.png"; canvas 94 "$OUT/dave3.png"
check "content survived two migrations" "$(diffpx "$OUT/bob2.png" "$OUT/carol3.png")" "0"
check "dave's canvas == carol's"        "$(diffpx "$OUT/carol3.png" "$OUT/dave3.png")" "0"

# --- dave leaves, then carol (host, alone) leaves: the room is closed
kill -TERM $DAVE; sleep 0.8
kill -TERM $CAROL; sleep 1
check "carol exited"                    "$(alive $CAROL)" "no"
check "carol had nobody to hand over to" "$(grep -c "Handed the room over" "$OUT/carol.out")" "0"
timeout 10 env DISPLAY=:91 ./whiteboard --user eve --room "$CODE" >"$OUT/eve.out" 2>&1
check "room $CODE no longer exists"     "$(grep -c "No room $CODE found" "$OUT/eve.out")" "1"
echo "RESULT: $PASS passed, $FAIL failed"
