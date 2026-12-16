#!/usr/bin/env bash
# Resizable window: alice shrinks her window to 1000x700 (not 16:9) and draws
# from canvas (100,100) to (600,400); bob, at the default size, must get the
# line at those canvas coordinates. Also: letterbox bars, default size.
set -u
cd "$(dirname "$0")/.."
export GDK_BACKEND=x11 NO_AT_BRIDGE=1
OUT=$(mktemp -d); PORT=47911; TB=46
PASS=0; FAIL=0
check() { if [ "$2" = "$3" ]; then echo "PASS $1"; PASS=$((PASS+1));
          else echo "FAIL $1 (got '$2', want '$3')"; FAIL=$((FAIL+1)); fi; }
pixel() { convert "$1" -depth 8 -format "#%[hex:p{$2,$3}]" info:; }
for d in 95 96; do Xvfb :$d -screen 0 1400x900x24 >/dev/null 2>&1 & done; sleep 1
cleanup() { kill $A $B 2>/dev/null; sleep 0.3; pkill -f "Xvfb :95"; pkill -f "Xvfb :96"; rm -rf "$OUT"; }
DISPLAY=:95 ./whiteboard --user alice --room rs --host --port $PORT >"$OUT/a.out" 2>&1 & A=$!
sleep 1.5
DISPLAY=:96 ./whiteboard --user bob --room rs --join 127.0.0.1:$PORT >"$OUT/b.out" 2>&1 & B=$!
trap cleanup EXIT
sleep 1.5
WA=$(DISPLAY=:95 timeout 5 xdotool search --sync --name "Whiteboard - room" | head -1)
WB=$(DISPLAY=:96 timeout 5 xdotool search --sync --name "Whiteboard - room" | head -1)
DISPLAY=:96 xdotool windowmove $WB 0 0
check "opens at 1280x720 canvas" "$(DISPLAY=:95 xdotool getwindowgeometry $WA | tail -1 | tr -d " ")" "Geometry:1280x766"
DISPLAY=:95 xdotool windowmove $WA 0 0 windowsize $WA 1000 700; sleep 0.8
check "window resized" "$(DISPLAY=:95 xdotool getwindowgeometry $WA | tail -1 | tr -d " ")" "Geometry:1000x700"
# area 1000x654 -> scale 0.78125, canvas 1000x562 at y offset 46 (centered)
S=0.78125; OX=0; OY=46
px() { python3 -c "print(int($OX+$1*$S), int($OY+$2*$S)+$TB)"; }
read X1 Y1 < <(px 100 100); read X2 Y2 < <(px 600 400)
DISPLAY=:95 xdotool mousemove $X1 $Y1 mousedown 1
for i in $(seq 1 20); do DISPLAY=:95 xdotool mousemove $((X1+(X2-X1)*i/20)) $((Y1+(Y2-Y1)*i/20)); done
DISPLAY=:95 xdotool mouseup 1 mousemove 990 690; sleep 0.8
DISPLAY=:96 xdotool mousemove 1350 880; sleep 0.5
DISPLAY=:95 import -window root -crop 1000x700+0+0 "$OUT/small.png"
DISPLAY=:96 import -window root -crop 1280x766+0+0 "$OUT/full.png"
check "letterbox bar above"          "$(pixel "$OUT/small.png" 500 $((TB+20)))" "#CCCCCC"
check "letterbox bar below"          "$(pixel "$OUT/small.png" 500 690)" "#CCCCCC"
check "canvas scaled to fit (alice)" "$(pixel "$OUT/small.png" 500 $((TB+OY+5)))" "#FFFFFF"
read MX MY < <(px 350 250)
check "line on alice (scaled)"       "$(pixel "$OUT/small.png" $MX $MY)" "#202020"
check "bob: line at canvas (225,175)" "$(pixel "$OUT/full.png" 225 $((175+TB)))" "#202020"
check "bob: line at canvas (350,250)" "$(pixel "$OUT/full.png" 350 $((250+TB)))" "#202020"
check "bob: nothing at (350,200)"     "$(pixel "$OUT/full.png" 350 $((200+TB)))" "#FFFFFF"
geom() { DISPLAY=:95 xdotool getwindowgeometry $WA | tail -1 | tr -d " "; }

# --- zoom view in the letterboxed window: the bars are dimmed too
DISPLAY=:95 xdotool mousemove 422 22 click 1; sleep 0.4      # + Sticky note
read NX NY < <(px 588 338)
DISPLAY=:95 xdotool mousemove $NX $NY click --repeat 2 --delay 60 1; sleep 0.5
DISPLAY=:95 import -window root -crop 1000x700+0+0 "$OUT/zoom.png"
check "zoom: bar above dimmed"       "$(pixel "$OUT/zoom.png" 500 $((TB+20)))" "#707070"
check "zoom: bar below dimmed"       "$(pixel "$OUT/zoom.png" 500 690)" "#707070"
check "zoom: toolbar not dimmed"     "$(pixel "$OUT/zoom.png" 990 40)" "$(pixel "$OUT/small.png" 990 40)"
DISPLAY=:95 xdotool mousemove 500 690 click 1; sleep 0.3     # close it

# --- snap: bars of 20 px are removed, bars of 92 px are kept
check "wide bars kept (no snap)"     "$(sleep 0.6; geom)" "Geometry:1000x700"
DISPLAY=:95 xdotool windowsize $WA 1000 $((TB+563+20)); sleep 1
check "thin bars snapped away"       "$(geom)" "Geometry:1000x$((TB+563))"
DISPLAY=:95 xdotool windowsize $WA $((1067+30)) $((TB+600)); sleep 1
check "thin side bars snapped away"  "$(geom)" "Geometry:1067x$((TB+600))"
echo "RESULT: $PASS passed, $FAIL failed"
