#!/usr/bin/env bash
# Step 4 test: live stroke preview over UDP, replaced by the TCP stroke.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtest4; rm -rf "$OUT"; mkdir -p "$OUT"
PORT=47821
TB=46
export GDK_BACKEND=x11 NO_AT_BRIDGE=1 WB_DEBUG=1
PASS=0; FAIL=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; PASS=$((PASS+1)); else echo "FAIL $1 (got '$2', want '$3')"; FAIL=$((FAIL+1)); fi; }

for d in 91 92; do Xvfb ":$d" -screen 0 1400x950x24 >/dev/null 2>&1 </dev/null & echo $! >> "$OUT/pids"; done
sleep 1
cleanup() { kill $(jobs -p) 2>/dev/null; kill $(cat "$OUT/pids") 2>/dev/null; }
trap cleanup EXIT

pixel() { DISPLAY=":$1" import -window root -depth 8 -crop 1x1+$2+$(($3+TB)) txt:- 2>/dev/null | grep -o "#[0-9A-F]\{6\}" | head -1; }
canvas() { DISPLAY=":$1" import -window root -crop 1280x720+0+$TB +repage "$2"; }
diffpx() { compare -metric AE "$1" "$2" null: 2>&1 | cut -d" " -f1; }
offcanvas() { for d in 91 92; do DISPLAY=":$d" xdotool mousemove 900 10; done; sleep 0.4; }

DISPLAY=:91 ./whiteboard --user alice --room live --host --port $PORT >"$OUT/alice.log" 2>&1 &
sleep 1
run_bob() {
    env $1 DISPLAY=:92 ./whiteboard --user bob --room live --join 127.0.0.1:$PORT >"$OUT/bob$2.log" 2>&1 &
    BOB=$!; sleep 1.5
}

# --- A: no loss --------------------------------------------------------
run_bob "" A
DISPLAY=:92 xdotool mousemove 100 $((300+TB)) mousedown 1
for x in $(seq 110 10 700); do DISPLAY=:92 xdotool mousemove $x $((300+TB)); done
sleep 0.3
# pen still down: alice can only know about this stroke through UDP
check "A: preview visible while pen is down" "$(pixel 91 400 300)" "#202020"
check "A: no TCP stroke yet (alice log)"    "$(grep -c "preview had" "$OUT/alice.log")" "0"
DISPLAY=:92 xdotool mouseup 1
sleep 0.4
offcanvas
canvas 91 "$OUT/A_alice.png"; canvas 92 "$OUT/A_bob.png"
check "A: final canvases identical"  "$(diffpx "$OUT/A_alice.png" "$OUT/A_bob.png")" "0"
grep "preview had" "$OUT/alice.log" | tail -1

# --- B: 80% loss on bob's UDP ------------------------------------------
kill $BOB; sleep 0.5
run_bob "WB_UDP_LOSS=0.8" B
DISPLAY=:92 xdotool mousemove 100 $((450+TB)) mousedown 1
for i in $(seq 1 80); do
    DISPLAY=:92 xdotool mousemove $((100+i*12)) $((450+TB + (i%2)*60))   # zigzag
done
sleep 0.3
DISPLAY=:91 xdotool mousemove 900 10; sleep 0.2
canvas 91 "$OUT/B_alice_preview.png"
DISPLAY=:92 xdotool mouseup 1
sleep 0.5
offcanvas
canvas 91 "$OUT/B_alice_final.png"; canvas 92 "$OUT/B_bob.png"
DISPLAY=:91 import -window root "$OUT/B_alice_full.png"
PREVDIFF=$(diffpx "$OUT/B_alice_preview.png" "$OUT/B_alice_final.png")
echo "info: preview vs final differ in $PREVDIFF px (lost UDP points)"
# The stroke comes over TCP; bob's cursor may linger until a "pointer left"
# datagram survives the 80% loss (state burst + 1 s refresh): allow 8 s.
for i in $(seq 1 16); do
    D=$(diffpx "$OUT/B_alice_final.png" "$OUT/B_bob.png")
    [ "$D" = "0" ] && break
    sleep 0.5; canvas 91 "$OUT/B_alice_final.png"
done
echo "info: converged after ~$((i/2)) s"
check "B: final canvases identical despite loss" "$D" "0"
grep "preview had" "$OUT/alice.log" | tail -1
grep -o "simulating.*" "$OUT/bobB.log" | head -1
echo "RESULT: $PASS passed, $FAIL failed"
