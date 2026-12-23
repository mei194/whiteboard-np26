# LAN Whiteboard

A shared whiteboard for computers on the same local network, written in
C++17 with GTK 3 and raw POSIX sockets (no networking libraries). Several
rooms can exist on the LAN at the same time; users join a room by typing its
4-character code.

Features:

- multiple clients per room, multiple rooms per LAN
- create a room (random code) or join one by code - no IP addresses to type
- free drawing in 6 colors and 4 widths, plus an eraser
- every user's cursor is shown live on every screen
- strokes appear on other screens *while* they are being drawn (UDP), and
  are committed exactly (TCP) in parts every 50 ms while drawing; where
  strokes cross, the one that passed last is on top
- yellow sticky notes: drag them from anywhere, double-click to draw on them
  in a 2x view, delete them with the button in their top-right corner; when
  several users drag the same note it follows the centroid of their cursors
- if the host leaves, the earliest-joined user takes over the room

Fixed 1280x720 canvas; no zoom, pan or text, by design. The window is
resizable: the canvas is drawn scaled to fit it (same 16:9 aspect ratio,
grey bars fill the rest), and pointer positions are mapped back into
canvas units, so all coordinates on the wire stay in the 1280x720 space.
- It opens with the canvas at 1:1, or scaled down to fit a smaller screen.
  GNOME automatically maximizes a new window that nearly fills the screen;
  the board undoes that once, when it opens, if the 1:1 size fits.
- After a resize (once the mouse button is up), if the bars beside the
  canvas are 40 px or thinner in total, the window snaps to the canvas edge.
- In the 2x note view the shade covers the whole drawing area, bars
  included; the toolbar stays undimmed and usable.

---

## 1. Build and run

On Ubuntu:

```bash
sudo apt install -y build-essential pkg-config libgtk-3-dev
make                 # produces ./whiteboard
./whiteboard
```

In the lobby, enter a username, then either

- **Create new room** - you host a room with a random code such as `K7QD`
  (shown in the window title and status bar), or
- type a **Room code** and press **Join** - the room is found by UDP
  broadcast.

Command line (scripts and tests):

| Command | Meaning |
|---|---|
| `whiteboard --user N --create` | host a new room with a random code |
| `whiteboard --user N --room CODE` | join CODE (found by broadcast) |
| `whiteboard --user N --room CODE --host [--port P]` | host a fixed code (tests) |
| `whiteboard --user N --room CODE --join HOST:PORT` | connect directly, no discovery |

Environment variables:

| Variable | Effect |
|---|---|
| `WB_DEBUG=1` | log connections, messages and protocol events to stderr |
| `WB_UDP_LOSS=0.3` | drop 30 % of the UDP datagrams this process sends (loss simulation) |

**Network requirements.** All machines must be on the same broadcast domain
(for VMs: a *bridged* adapter, not NAT). If a firewall is enabled, allow UDP
47800 and the ports each room picks (or the whole local subnet).

---

## 2. Architecture

There is no separate server program. The user who creates a room runs the
**host engine** inside their own process; everyone else connects to it.

```
  ┌──────────── whiteboard (room creator) ─────────────┐
  │  Board (UI) ──TCP/UDP via 127.0.0.1──► Host engine │◄── TCP/UDP ── whiteboard (joiner)
  │                                        (room state)│◄── TCP/UDP ── whiteboard (joiner)
  │  Discovery responder  (UDP 47800, shared)          │◄── broadcast ─ any lobby
  └────────────────────────────────────────────────────┘
```

- The host engine owns the **authoritative room state**: users, the ordered
  list of strokes, notes in z-order and who is dragging what.
- The creator's own board connects to its host over the loopback interface,
  exactly like a remote client, so there is a single code path for all
  participants.
- Everything runs on **one thread**. All sockets are non-blocking and are
  registered with the GLib main loop (`g_unix_fd_add`) next to the GUI, so the
  window never blocks on the network.

### Source layout

| File | Role |
|---|---|
| `common/protocol.h` | wire format: message types, byte-order serializer (`Writer`/`Reader`), TCP framing, limits |
| `src/net_util.*` | socket helpers: listen, connect with timeout, interface and broadcast addresses |
| `src/tcp_link.*` | framed non-blocking TCP connection: receive buffer and frame parser, send queue, `POLLOUT` flushing |
| `src/udp_socket.*` | non-blocking UDP socket, broadcast/shared-port options, loss simulation |
| `src/host.*` | host engine: joins, stroke ordering, UDP relay, note drag solver, discovery responder, handover |
| `src/board.*` | board window: client copy of the room, Cairo rendering, mouse input, UDP streaming |
| `src/discovery.*` | `RoomFinder` (broadcast query) and random room codes |
| `src/room_state.h` | room snapshot used to seed a new host during migration |
| `src/main.cpp` | lobby window and session lifecycle (create / join / migrate / leave) |
| `tests/*.sh` | automated end-to-end tests (see section 6) |

### Which data uses TCP and which UDP

| Data | Transport | Why |
|---|---|---|
| room discovery | UDP broadcast | only UDP can broadcast |
| join, user list, leave | TCP | must arrive |
| cursor positions | UDP | latency matters; a lost position is replaced by the next one |
| stroke preview while drawing | UDP | latency matters; only a preview |
| **finished stroke** | **TCP** | the true stroke; replaces the preview |
| note create / grab / release / delete | TCP | state changes, must arrive |
| note position while dragged | UDP | latency matters |
| note position after release | TCP | corrects anything UDP lost |
| host handover | TCP | must arrive |

Rule of thumb: UDP carries **positions that the next packet makes obsolete**;
TCP carries **events and the final state**.

### Ports

| Port | Protocol | Owner |
|---|---|---|
| 47800 | UDP | every host (discovery; shared with `SO_REUSEADDR` + `SO_REUSEPORT`, so several rooms can run on one machine) |
| ephemeral | TCP | each room host, advertised in discovery replies |
| ephemeral | UDP | each room host, sent in `Welcome` |
| ephemeral | UDP | each client |

---

## 3. Wire format

All integers are **big-endian** (network byte order, `htonl`/`htons`).

| Type | Encoding |
|---|---|
| `u8`, `u16`, `u32` | unsigned integers, 1/2/4 bytes |
| `f32` | IEEE-754 float; its 32-bit pattern is sent like a `u32` |
| `str` | `u16` byte length, then UTF-8 bytes (no terminator) |
| `points` | `u32` count, then count × (`f32` x, `f32` y) |

Coordinates are canvas pixels (0..1280, 0..720). Strokes on a note use
**note-local** coordinates (0..200).

### 3.1 TCP framing

TCP is a byte stream, so every message is framed:

```
+----------------+---------+------------------------+
| u32 length     | u8 type | payload (length-1 B)   |
+----------------+---------+------------------------+
```

`length` counts the type byte plus the payload. Frames larger than 16 MiB are
rejected and the connection is closed. The receiver appends incoming bytes
to a buffer and only dispatches complete frames.

### 3.2 UDP packets

One message per datagram (≤ 1200 bytes, below a typical MTU):

```
+-------------------------+---------+-------------+
| u32 magic 0x57425244    | u8 type | payload     |
|        ("WBRD")         |         |             |
+-------------------------+---------+-------------+
```

Datagrams with a wrong magic are dropped.

### 3.3 TCP messages: client → host

| Type | Name | Payload |
|---|---|---|
| 1 | `Join` | `str room`, `str name`, `u32 prevRank` (0 = first join) |
| 2 | `Stroke` | `u32 seq`, `u32 first`, `u8 last`, `u32 target`, `u8 tool`, `u32 color`, `f32 width`, `points` |
| 3 | `NoteCreate` | `f32 x`, `f32 y` (top-left corner) |
| 4 | `NoteGrab` | `u32 note`, `f32 offX`, `f32 offY` (cursor − note position) |
| 5 | `NoteRelease` | `u32 note`, `f32 cursorX`, `f32 cursorY` (final cursor) |
| 6 | `NoteDelete` | `u32 note` |

- `seq` is a per-user stroke counter; `(author, seq)` identifies a stroke.
- A stroke is sent in parts while it is drawn (see 4.5): `first` is the index
  of the part's first point within the stroke, `last` = 1 marks the final
  part. `(author, seq, first)` identifies a part.
- `target` 0 = canvas, otherwise a note id.
- `tool` 0 = pen, 1 = eraser.
- `color` is `0xRRGGBB` and is ignored for the eraser.
- `width` is clamped to 0.5–128.

### 3.4 TCP messages: host → client

| Type | Name | Payload |
|---|---|---|
| 64 | `Welcome` | `u32 id`, `u32 udpToken`, `u16 udpPort`, `u16 canvasW`, `u16 canvasH`, `u32 color`, `str room` |
| 65 | `Error` | `str message` (the connection is closed afterwards) |
| 66 | `UserJoin` | `u32 id`, `u32 color`, `u32 rank`, `str name` |
| 67 | `UserLeave` | `u32 id` |
| 68 | `StrokeAdd` | `u32 author`, `u32 seq`, `u32 first`, `u8 last`, `u32 target`, `u8 tool`, `u32 color`, `f32 width`, `points` |
| 69 | `RoomClosed` | `str reason` (the connection is closed afterwards) |
| 70 | `NoteAdd` | `u32 id`, `u32 creator`, `u32 moveSeq`, `f32 x`, `f32 y` (new notes go on top) |
| 71 | `NoteGrabbed` | `u32 note`, `u32 user` (the note is raised to the top) |
| 72 | `NoteReleased` | `u32 note`, `u32 user`, `u32 moveSeq`, `f32 x`, `f32 y` (authoritative position) |
| 73 | `HostLeaving` | `u32 successorId` (the connection is closed afterwards) |
| 74 | `NoteRemoved` | `u32 note`, `u32 user` (the note and all its strokes are gone) |

### 3.5 UDP messages

| Type | Name | Direction | Payload |
|---|---|---|---|
| 1 | `Hello` | client → host | `u32 id`, `u32 token`, `u32 stamp` |
| 2 | `Cursor` | client → host | `u32 id`, `u32 token`, `u32 seq`, `f32 x`, `f32 y`, `u8 flags`, `CursorTool` [, `LiveChunk`] |
| 10 | `DiscoverQuery` | client → broadcast :47800 | `u32 nonce`, `str room` (empty = any room) |
| 64 | `HelloAck` | host → client | `u32 stamp` (echoed) |
| 65 | `CursorRelay` | host → client | `u32 id`, `u32 seq`, `f32 x`, `f32 y`, `u8 flags`, `CursorTool` [, `LiveChunk`] |
| 66 | `DiscoverReply` | host → asker (unicast) | `u32 nonce`, `u32 instance`, `str room`, `str hostName`, `u16 tcpPort`, `u16 users` |
| 67 | `NoteMove` | host → client | `u32 note`, `u32 moveSeq`, `f32 x`, `f32 y` |

Cursor `flags`: bit 0 = pointer is on the canvas (otherwise the cursor is
hidden), bit 1 = pen is down (a `LiveChunk` follows).

`CursorTool` (the sender's selected tool, so others can draw its cursor):

```
u8  tool           0 = pen, 1 = eraser
u32 color          pen color, 0xRRGGBB
f32 width          pen or eraser width, canvas units (0.5..128)
```

The host drops a packet with an unknown tool or a width out of range.

`LiveChunk` (part of a stroke in progress):

```
u32 strokeSeq, u32 target, u8 tool, u32 color, f32 width,
u32 first          index of the first point below within the stroke
u8  n              1..64
n × (f32 x, f32 y)
```

The host's IP in a `DiscoverReply` is the datagram's source address.
`CursorRelay` is the client's `Cursor` packet re-sent with the sender's id in
place of `id + token`; tokens never leave the host.

---

## 4. Protocol behaviour

### 4.1 Discovery: create and join

**Join.**
1. The client broadcasts `DiscoverQuery(nonce, code)` to `255.255.255.255`,
   to every interface's directed broadcast address (from `getifaddrs`) and to
   `127.255.255.255` (rooms on the same machine).
2. The query is sent 3 times, 250 ms apart, because UDP can lose it.
3. Only the host with that code answers, by unicast to the asker.
4. The client connects to the first reply whose nonce matches. If nothing
   arrives within 1.5 s: "No room X found on this network".

**Create.**
1. The client picks a random 4-character code from
   `ABCDEFGHJKLMNPQRSTUVWXYZ23456789` (no look-alikes 0/O, 1/I).
2. It broadcasts a 0.5 s query for that code to check nobody uses it
   (up to 5 tries).
3. It starts a host engine and joins it over `127.0.0.1`.

### 4.2 Session start

```
client                                   host
  |---- TCP connect ----------------------->|
  |---- Join(room, name, prevRank) -------->|
  |<--- Welcome(id, udpToken, udpPort, ...) |
  |<--- snapshot: UserJoin ×N, NoteAdd ×N,  |
  |     StrokeAdd ×N, NoteGrabbed ×N        |   (others get UserJoin)
  |==== UDP Hello(id, token, stamp) =======>|   host learns the client's UDP address
  |<=== UDP HelloAck(stamp) ================|   client measures the round-trip time
```

- The snapshot replays the room in its canonical order, so a late joiner
  ends up pixel-identical to everyone else.
- A wrong room code gets `Error`.
- A full room (32 users) has its connection closed.

### 4.3 UDP authentication and ordering

- The host accepts a client datagram only if its `id` is a joined user, its
  `token` matches the secret from that user's `Welcome`, **and** its source IP
  equals the IP of that user's TCP connection. Anything else is dropped. This
  stops other machines from forging cursors or strokes.
- The client's UDP address is learned from `recvfrom`. `Hello` is re-sent
  every second as a keepalive and round-trip-time probe (shown in the status
  bar).
- Every `Cursor` packet has a sequence number. The host and the receivers
  drop packets that are not newer than the last one from that user (serial
  arithmetic: `int32(a − b) > 0`). Late or duplicated datagrams therefore
  never move a cursor backwards.

### 4.4 Cursors

- Each client streams its position on every mouse move, at most 125
  packets/s. When the rate limit holds a position back, the latest one is
  still sent at the end of the interval.
- The host relays each packet immediately to the other members.
- Receivers draw the sender's tool, from the packet's `CursorTool`:
  - pen: an arrow in the selected pen colour;
  - eraser: a ring of the eraser's size, like the user sees themselves
    (twice as big in the 2x note view).

  The name tag next to it is always in the user's colour, so users stay
  easy to tell apart.
- Changing tool, colour or size is a state change (see below).

Robustness against loss:

- A state change (pointer left the canvas, pen lifted, tool changed), unlike a position,
  is not replaced by the next packet. It is therefore sent 3 times.
- Every client re-sends its current cursor state once per second.
- A cursor that has been silent for 3.5 s is hidden.

### 4.5 Drawing: UDP preview, TCP truth

1. **Pen down / moving:** each `Cursor` packet carries a `LiveChunk` with the
   new points **plus every point carried by the previous 3 packets**. A point
   is lost only if 4 datagrams in a row are lost. Receivers store points by
   index, so out-of-order chunks still land correctly; holes are drawn as
   straight segments.
2. **Parts over TCP:** while the pen is down, about every 50 ms the client
   sends the points drawn since the last part as a `Stroke` part; each part
   starts at the previous part's last point, so the round caps join them
   seamlessly. **Pen up** sends the rest as the final part (`last = 1`; just
   the end point again if nothing is left). The client keeps drawing sent
   parts locally as *pending* until the host echoes them.
3. The host appends each part to the room and sends `StrokeAdd` to
   **everyone, the author included**. Every client applies parts in the
   same host order, so all canvases are identical. Because parts are
   ordered by when they were drawn (not by pen-up), where two strokes cross,
   the one that passed last ends up on top - with a resolution of about one
   part interval.
4. Receivers then draw the exact part and stop previewing that much of the
   stroke. On the final part the preview for that `(author, seq)` is
   discarded, as are previews of older strokes from the same author; UDP
   chunks that arrive later for an already final stroke are ignored.
5. Strokes not committed yet (my unsent points and pending parts, other
   users' previews) are painted segment by segment in the order they were
   drawn, so the preview already shows the latest pass on top, on every
   screen - the eraser's own included.

Even under heavy simulated loss (`WB_UDP_LOSS=0.8`) the preview has gaps,
but the final canvases are pixel-identical.

### 4.6 Eraser

The eraser is a stroke with `tool = 1` and goes through the same path as a
pen stroke.

- The canvas and each note keep their strokes in a **transparent layer**.
  An eraser stroke clears pixels of that layer (`CAIRO_OPERATOR_CLEAR`), so
  the white canvas or the yellow note shows through.
- Because strokes are applied in host order, an eraser removes only what was
  drawn before it.

### 4.7 Sticky notes

- Notes are 200×200 and yellow, and are drawn above canvas strokes.
- **Pressing anywhere** on a note drags it. A note cannot be drawn on in the
  normal view. The press only becomes a grab (`NoteGrab`) once the pointer
  moves past GTK's drag threshold, or once the button has been held longer
  than the double-click time. A plain click sends nothing.
- **Double-click** opens a local **2x view**: the canvas is dimmed and the note
  is shown at 400×400 in the middle. Only there can you draw on the note
  (`target = note id`). Pointer positions are divided by 2 into note-local
  coordinates (0..200), so line widths are in note units and look twice as
  thick in the view. The toolbar keeps working. A click outside the note or
  Esc closes the view.
  - The view is purely local: it sends no messages.
  - While you are in it, your cursor packets carry the matching point on the
    real note, so the others see you working on that note.
  - Users whose cursors are over the zoomed note are shown in the view too.
  - Neither click of the double-click grabs the note (see above). If they
    did, the grab/release round trip would raise the note and redraw its
    outline in the grabber's colour just as the view opens, and the echoes
    from the host would redraw it again under the shade, which shows as a
    flicker.
- **Deleting.** Hovering the note's top-right corner (30×30 px) shows a
  delete button; this is local, nobody else sees it. Clicking it sends
  `NoteDelete`. The host removes the note and its strokes, including from
  the snapshot for late joiners, and broadcasts `NoteRemoved`. Clients drop
  the note, its strokes, previews and any drag or zoom view of it. Anyone may
  delete any note.

**Dragging.**

1. `NoteGrab(note, offset)` over TCP. The host records
   `Grab{user, offset, cursor}`, raises the note and broadcasts
   `NoteGrabbed`.
2. While a note is held, the client sends no new message type. The host uses
   the grabbers' ordinary `Cursor` packets and recomputes

   ```
   pos = average over grabbers i of (cursor_i − offset_i)   (clamped to the canvas)
   ```

   so the note follows the **centroid of the grabbers' cursors**. It
   broadcasts `NoteMove(note, ++moveSeq, pos)` over UDP. Clients ignore any
   `NoteMove` whose `moveSeq` is not newer than the last one applied.
3. `NoteRelease(note, finalCursor)` over TCP. The host removes the grab,
   recomputes the position and broadcasts `NoteReleased` with the
   authoritative position, which corrects any lost `NoteMove`.

**Only current holders count.** When a grabber lets go (or leaves the room),
the note moves at once to the centroid of the cursors still holding it. The
remaining grabbers keep their original offsets, so when one is left the note
is back under that cursor, at the point where they grabbed it. When the last
one lets go, the note stays where it was dropped. A new grabber's cursor is
initialised to "where the note is now", so joining a drag causes no jump.

**Local prediction.** While a user is the only grabber, their client moves
the note under the cursor with zero latency and ignores the host's slightly
older `NoteMove`s. As soon as someone else also grabs it, all clients follow
the host's centroid.

### 4.8 Leaving and host migration

**An ordinary user leaves:** the host broadcasts `UserLeave` and releases any
note that user was dragging.

**The host leaves** (window closed, Ctrl+C or SIGTERM):

1. If nobody else is in the room, the host sends `RoomClosed` and the room
   ends.
2. Otherwise the host stops answering discovery, closes its listening socket,
   picks the remaining user with the **lowest join rank** (earliest joined)
   and sends `HostLeaving(successorId)` to everyone, then disconnects.
3. Every client keeps a full copy of the room: the ordered stroke list and
   the notes with position and z-order. The **successor** starts a new host
   engine seeded with that copy, under the same room code, and connects to
   it.
4. **Everyone else** finds the new host by broadcast discovery, retrying for
   up to 6 s, and sends `Join` with their previous rank. The window stays
   open. The new snapshot replaces the old state, and strokes the old host
   never confirmed are re-sent.

Ranks, and the colours derived from them, survive any number of handovers.

---

## 5. Limits

| Item | Limit |
|---|---|
| users per room | 32 |
| notes per room | 256 |
| points per stroke | 100 000 |
| username | 24 bytes |
| room code | 1–16 of `A–Z 0–9 - _` (created codes: 4 characters) |
| TCP frame | 16 MiB |
| UDP datagram | 1200 bytes, ≤ 64 points per chunk |

Known limitations:

- **Only a deliberate host leave migrates the room.** If the host crashes or
  loses the network, the other users see "Lost connection to the host".
  Electing a host without the old one would need an agreement step, or a
  client that alone lost its connection would start a second room with the
  same code.
- **Simultaneous creation:** two users creating a room at the same instant
  with the same random code (about 1 in a million) are not resolved.
- **Drags during migration:** a drag in progress during a host migration is
  cancelled; the note stays where the old host last placed it.

---

## 6. Testing

The `tests/` scripts start several instances on separate virtual X displays
(Xvfb), drive them with `xdotool` and compare screenshots pixel by pixel.

```bash
sudo apt install -y xvfb xdotool imagemagick
tests/step1_test.sh       # TCP drawing, late-join snapshot
tests/step3_test.sh       # UDP cursors, forged packet rejected, 50 % loss
tests/step4_test.sh       # live preview, exact stroke under 80 % loss
tests/eraser_test.sh      # eraser preview, order, snapshot
tests/discovery_test.sh   # create/join by code, 2 rooms on 1 machine, lobby UI
tests/notes_test.sh       # notes: delete button, 2x view, drag, centroid, delete, snapshot
tests/resize_test.sh      # scaled window: letterbox, input mapping, zoom shade, snapping
tests/cursor_test.sh      # remote cursor: pen color arrow, eraser ring
tests/migration_test.sh   # host leaves twice, then the room closes
```

Each script prints `PASS`/`FAIL` lines and a summary. Over SSH they need
`GDK_BACKEND=x11` (set by the scripts), otherwise GTK may open the windows on
the desktop's Wayland session instead of Xvfb.

**Demonstrating packet loss.** Without root:

```bash
WB_UDP_LOSS=0.5 ./whiteboard --user bob --room K7QD
```

With root, for all traffic on the machine (`lo` for local tests, or the LAN
interface):

```bash
sudo tc qdisc add dev lo root netem loss 30% delay 20ms
# ... draw and drag notes: previews get gaps, final strokes stay exact ...
sudo tc qdisc del dev lo root
```

**Inspecting packets:**

```bash
sudo tcpdump -i any -X 'udp port 47800'        # discovery
WB_DEBUG=1 ./whiteboard ...                    # prints ports, then capture those
```
