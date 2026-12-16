#!/usr/bin/env bash
# Step 3 test: UDP cursors - relay, visibility, auth, loss recovery.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtest3; rm -rf "$OUT"; mkdir -p "$OUT"
PORT=47811
TB=46                         # toolbar height (canvas y offset on screen)
export GDK_BACKEND=x11 NO_AT_BRIDGE=1 WB_DEBUG=1
PASS=0; FAIL=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; PASS=$((PASS+1)); else echo "FAIL $1 (got '$2', want '$3')"; FAIL=$((FAIL+1)); fi; }

for d in 91 92; do Xvfb ":$d" -screen 0 1400x950x24 >/dev/null 2>&1 </dev/null & echo $! >> "$OUT/pids"; done
sleep 1
cleanup() { kill $(jobs -p) 2>/dev/null; kill $(cat "$OUT/pids") 2>/dev/null; }
trap cleanup EXIT

DISPLAY=:91 ./whiteboard --user alice --room cur --host --port $PORT >"$OUT/alice.log" 2>&1 &
sleep 1
UDP=$(grep -o "UDP [0-9]*" "$OUT/alice.log" | head -1 | cut -d" " -f2)
echo "host UDP port: $UDP"

run_bob() {  # $1 = extra env
    env $1 DISPLAY=:92 ./whiteboard --user bob --room cur --join 127.0.0.1:$PORT >"$OUT/bob.log" 2>&1 &
    BOB=$!
    sleep 1.5
}
pixel() {  # display x y (canvas coords) -> hex color on that display
    DISPLAY=":$1" import -window root -depth 8 -crop 1x1+$2+$(($3+TB)) txt:- 2>/dev/null | grep -o "#[0-9A-F]\{6\}" | head -1
}
BOBCOLOR="#3CB44B"   # user #2 color

run_bob ""
# 1. move bob's pointer: alice must show bob's cursor there (sampled on its
#    name tag, which is in the user color; the arrow has the pen color)
DISPLAY=:92 xdotool mousemove 300 $((200+TB)); sleep 0.3
check "cursor shown at (300,200)" "$(pixel 91 314 227)" "$BOBCOLOR"
DISPLAY=:92 xdotool mousemove 800 $((500+TB)); sleep 0.3
check "cursor moved to (800,500)"  "$(pixel 91 814 527)" "$BOBCOLOR"
check "old position cleared"       "$(pixel 91 314 227)" "#FFFFFF"
DISPLAY=:91 import -window root "$OUT/alice_cursor.png"

# 2. bob's pointer leaves the canvas (onto the toolbar): cursor disappears
DISPLAY=:92 xdotool mousemove 800 10; sleep 0.3
check "cursor hidden after leave"  "$(pixel 91 814 527)" "#FFFFFF"

# 3. spoofed packet: right id (2), wrong token -> host must drop it
python3 - "$UDP" <<'PY'
import socket,struct,sys
s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)
pkt=struct.pack("!IBIIIffBBIf",0x57425244,2,2,12345,999999,100.0,100.0,1,0,0x202020,3.0)
s.sendto(pkt,("127.0.0.1",int(sys.argv[1])))
PY
sleep 0.3
check "spoofed packet dropped"     "$(grep -c "dropped UDP" "$OUT/alice.log")" "1"
check "spoofed cursor not shown"   "$(pixel 91 114 127)" "#FFFFFF"

# 4. 50% loss on bob's sends: final position must still converge
#    (throttle trailing send + 1 s state refresh)
kill $BOB; sleep 0.5
run_bob "WB_UDP_LOSS=0.5"
for i in $(seq 0 40); do DISPLAY=:92 xdotool mousemove $((100+i*20)) $((100+i*10+TB)); done
# final packet may be lost; the 1 s state refresh repairs it: poll up to 6 s
for i in $(seq 1 30); do
    P=$(pixel 91 914 527); [ "$P" = "#4363D8" ] && break; sleep 0.2
done
echo "info: converged after ~$((i*2/10)) s"
check "converges under 50% loss"   "$P" "#4363D8"  # bob rejoined: user #3 color
grep -o "simulating.*" "$OUT/bob.log" | head -1

DISPLAY=:91 import -window root -crop 1280x46+0+0 txt:- >/dev/null
DISPLAY=:91 import -window root "$OUT/alice_final.png"
echo "--- alice log (UDP lines)"; grep -E "UDP|dropped" "$OUT/alice.log" | head
echo "RESULT: $PASS passed, $FAIL failed"
