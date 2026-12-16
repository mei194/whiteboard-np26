#!/usr/bin/env bash
# Step 1 test: TCP-only drawing, stroke echo, late-join snapshot, host close.
# Each client runs on its own virtual X display so screenshots are independent.
set -u
cd "$(dirname "$0")/.."
OUT=/tmp/wbtest; rm -rf "$OUT"; mkdir -p "$OUT"
PORT=47801

start_x() { Xvfb ":$1" -screen 0 1400x950x24 >/dev/null 2>&1 </dev/null & echo $! >> "$OUT/pids"; }
export GDK_BACKEND=x11 NO_AT_BRIDGE=1
for d in 91 92 93; do start_x $d; done
sleep 1

DISPLAY=:91 WB_DEBUG=1 ./whiteboard --user alice --room np2026 --host --port $PORT >"$OUT/alice.log" 2>&1 & ALICE=$!
sleep 1
DISPLAY=:92 WB_DEBUG=1 ./whiteboard --user bob --room NP2026 --join 127.0.0.1:$PORT >"$OUT/bob.log" 2>&1 & BOB=$!
sleep 1.5


# drag DISPLAY x1 y1 x2 y2 steps  (canvas coordinates)
drag() {
    local d=$1 x1=$2 y1=$3 x2=$4 y2=$5 n=$6 oy=$TOOLBAR
    DISPLAY=":$d" xdotool mousemove $x1 $((y1+oy)) mousedown 1
    for i in $(seq 1 $n); do
        DISPLAY=":$d" xdotool mousemove $((x1+(x2-x1)*i/n)) $((y1+oy+(y2-y1)*i/n))
    done
    DISPLAY=":$d" xdotool mouseup 1
}

# the toolbar height: find the first white row under the toolbar
DISPLAY=:91 import -window root "$OUT/probe.png"
TOOLBAR=$(python3 - "$OUT/probe.png" <<'PY'
import subprocess,sys
# scan column x=600 for the first row where the canvas (pure white) starts
out=subprocess.run(["convert",sys.argv[1],"-crop","1x200+600+0","txt:-"],capture_output=True,text=True).stdout
rows=[l for l in out.splitlines() if not l.startswith("#")]
for l in rows:
    y=int(l.split(":")[0].split(",")[1]); 
    if "#FFFFFF" in l and y>20: print(y); break
PY
)
echo "toolbar height: $TOOLBAR"

drag 91 100 100 500 300 40     # alice: diagonal
drag 92 100 600 900 600 40        # bob: horizontal line
drag 92 700 100 700 680 30     # bob: vertical line
drag 91 1000 200 1000 200 1    # alice: a dot
sleep 1

# Late joiner must receive the full canvas in the snapshot.
DISPLAY=:93 WB_DEBUG=1 ./whiteboard --user carol --room np2026 --join 127.0.0.1:$PORT >"$OUT/carol.log" 2>&1 & CAROL=$!
sleep 1.5

# move every pointer onto the toolbar so no remote cursor covers the canvas
for d in 91 92 93; do DISPLAY=":$d" xdotool mousemove 900 10; done
sleep 0.5
for d in 91 92 93; do
    DISPLAY=":$d" import -window root -crop 1280x720+0+$TOOLBAR +repage "$OUT/canvas$d.png"
    DISPLAY=":$d" import -window root "$OUT/full$d.png"
done
echo "diff alice/bob:   $(compare -metric AE "$OUT/canvas91.png" "$OUT/canvas92.png" null: 2>&1)"
echo "diff alice/carol: $(compare -metric AE "$OUT/canvas91.png" "$OUT/canvas93.png" null: 2>&1)"
echo "non-white pixels: $(convert "$OUT/canvas91.png" -fill black +opaque white -fill white -opaque white -format '%[fx:int(w*h*(1-mean))]' info:)"

# Bob leaves; then the host leaves -> carol (the only one left) takes over.
kill -TERM $BOB; sleep 0.5   # bob leaves
kill -TERM $ALICE   # graceful: the host sends RoomClosed
sleep 1.5
echo "--- alice"; grep -v "tcp <-" "$OUT/alice.log" | tail -8
echo "--- carol"; grep -E "Now hosting|Session" "$OUT/carol.log"
echo "alice alive: $(kill -0 $ALICE 2>/dev/null && echo yes || echo no)  carol alive: $(kill -0 $CAROL 2>/dev/null && echo yes || echo no)"
kill $ALICE $CAROL 2>/dev/null
kill $(cat "$OUT/pids") 2>/dev/null
