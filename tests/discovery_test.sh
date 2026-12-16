#!/usr/bin/env bash
# Discovery test: create with random code, join by code via UDP broadcast,
# two rooms hosted on one machine, unknown code, LAN-broadcast path.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtestD; rm -rf "$OUT"; mkdir -p "$OUT"
export GDK_BACKEND=x11 NO_AT_BRIDGE=1 WB_DEBUG=1
PASS=0; FAIL=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; PASS=$((PASS+1)); else echo "FAIL $1 (got '$2', want '$3')"; FAIL=$((FAIL+1)); fi; }

for d in 91 92 93 94 95; do Xvfb ":$d" -screen 0 1400x950x24 >/dev/null 2>&1 </dev/null & echo $! >> "$OUT/pids"; done
sleep 1
cleanup() { kill $(jobs -p) 2>/dev/null; kill $(cat "$OUT/pids") 2>/dev/null; }
trap cleanup EXIT
code_of() { grep -o "Hosting room [A-Z0-9]*" "$1" | head -1 | cut -d" " -f3; }

# 1. alice creates a room: random 4-char code
DISPLAY=:91 ./whiteboard --user alice --create >"$OUT/alice.out" 2>"$OUT/alice.log" &
sleep 1.5
A=$(code_of "$OUT/alice.out")
echo "alice's room: $A"
check "random code is 4 chars [A-Z2-9]" "$(grep -cE "^[A-HJ-NP-Z2-9]{4}$" <<< "$A")" "1"

# 2. dave creates a second room on the same machine (shared port 47800)
DISPLAY=:93 ./whiteboard --user dave --create >"$OUT/dave.out" 2>"$OUT/dave.log" &
sleep 1.5
D=$(code_of "$OUT/dave.out")
echo "dave's room:  $D"
check "two different codes" "$([ -n "$A" ] && [ -n "$D" ] && [ "$A" != "$D" ] && echo yes)" "yes"

# 3. bob joins alice's room by code only (lowercase works too)
DISPLAY=:92 ./whiteboard --user bob --room "$(tr A-Z a-z <<< "$A")" >"$OUT/bob.out" 2>"$OUT/bob.log" &
# 4. carol joins dave's room
DISPLAY=:94 ./whiteboard --user carol --room "$D" >"$OUT/carol.out" 2>"$OUT/carol.log" &
sleep 2.5
check "bob found alice's room"   "$(grep -c "Joining alice's room $A" "$OUT/bob.out")" "1"
check "carol found dave's room"  "$(grep -c "Joining dave's room $D" "$OUT/carol.out")" "1"
check "alice's host has bob"     "$(grep -c 'joined as "bob"' "$OUT/alice.log")" "1"
check "dave's host has carol"    "$(grep -c 'joined as "carol"' "$OUT/dave.log")" "1"
check "carol not in alice's room" "$(grep -c 'joined as "carol"' "$OUT/alice.log")" "0"

# 5. unknown code: clean failure, exit code 1
timeout 10 env DISPLAY=:95 ./whiteboard --user eve --room ZZZZ >"$OUT/eve.out" 2>"$OUT/eve.log"
check "unknown code exits 1"     "$?" "1"
check "unknown code message"     "$(grep -c "No room ZZZZ found on this network." "$OUT/eve.out")" "1"

# 6. the LAN broadcast path alone (interface broadcast address, not loopback)
BCAST=$(ip -4 -o addr show scope global | awk '{for(i=1;i<=NF;i++) if($i=="brd") print $(i+1)}' | head -1)
REPLY=$(python3 - "$BCAST" "$A" <<'PY'
import socket,struct,sys
s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM)
s.setsockopt(socket.SOL_SOCKET,socket.SO_BROADCAST,1); s.settimeout(1.0)
code=sys.argv[2].encode()
s.sendto(struct.pack("!IBIH",0x57425244,10,4242,len(code))+code,(sys.argv[1],47800))
try:
    d,src=s.recvfrom(2048)
    magic,t,nonce,inst=struct.unpack("!IBII",d[:13]); n=struct.unpack("!H",d[13:15])[0]
    print(f"type={t} nonce={nonce} room={d[15:15+n].decode()} from={src[0]}")
except socket.timeout: print("timeout")
PY
)
echo "query to $BCAST: $REPLY"
check "host answers LAN broadcast" "$(grep -c "type=66 nonce=4242 room=$A" <<< "$REPLY")" "1"

# 7. the lobby UI: type a code and click Join
DISPLAY=:95 ./whiteboard >"$OUT/ui.out" 2>"$OUT/ui.log" &
sleep 1.5
DISPLAY=:95 import -window root "$OUT/lobby.png"
DISPLAY=:95 xdotool mousemove 145 151 click 1 type "$A"       # room code field
DISPLAY=:95 xdotool mousemove 232 151 click 1                 # Join
sleep 2.5
check "lobby Join opens the board" "$(DISPLAY=:95 xdotool search --name "Whiteboard - room $A" | wc -l)" "1"
check "alice's host has lobby user" "$(grep -c 'joined as "mei"' "$OUT/alice.log")" "1"
DISPLAY=:95 import -window root "$OUT/joined.png"

# 8. the lobby UI: Create new room
DISPLAY=:96 true 2>/dev/null
Xvfb :96 -screen 0 1400x950x24 >/dev/null 2>&1 </dev/null & echo $! >> "$OUT/pids"; sleep 1
DISPLAY=:96 ./whiteboard >"$OUT/ui2.out" 2>"$OUT/ui2.log" &
sleep 1.5
DISPLAY=:96 xdotool mousemove 178 78 click 1                  # Create new room
sleep 1.5
C=$(code_of "$OUT/ui2.out")
check "lobby Create hosts a room" "$(DISPLAY=:96 xdotool search --name "Whiteboard - room $C" | wc -l)" "1"
echo "RESULT: $PASS passed, $FAIL failed"
