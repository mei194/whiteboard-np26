// Shared wire format for the LAN whiteboard.
//
// All integers are big-endian (network byte order). float32 values are sent as
// their IEEE-754 bit pattern converted with htonl().
//
// TCP frame : [u32 length][u8 type][payload ...]   (length = 1 + payload size)
// UDP packet: [u32 magic "WBRD"][u8 type][payload ...] (one message/datagram)
// string    : [u16 byte length][bytes]
// points    : [u32 count][f32 x, f32 y] * count
#pragma once

#include <arpa/inet.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace wb {

// ---------------------------------------------------------------- constants
constexpr uint16_t kDiscoveryPort = 47800;  // UDP, every host listens here
constexpr uint32_t kUdpMagic = 0x57425244;  // "WBRD"
constexpr size_t kMaxUdpPacket = 1200;      // stay below a typical MTU
constexpr int kCanvasW = 1280;
constexpr int kCanvasH = 720;  // 1280x720 (720p)

constexpr uint32_t kMaxFrame = 16u << 20;        // largest accepted TCP frame
constexpr uint32_t kMaxStrokePoints = 100000;    // per stroke
constexpr size_t kMaxNameLen = 24;
constexpr size_t kMaxRoomCodeLen = 16;
constexpr size_t kMaxMembers = 32;
constexpr size_t kMaxNotes = 256;
constexpr float kNoteSize = 200.0f;  // sticky notes are square
constexpr float kMinPenWidth = 0.5f;
constexpr float kMaxPenWidth = 128.0f;  // eraser sizes go up to 80

// ------------------------------------------------------------ message types
enum class Msg : uint8_t {
    // client -> host
    Join = 1,     // str room, str name, u32 prevRank (0 = first time)
    Stroke = 2,   // u32 seq, u32 first, u8 last, u32 target, u8 tool,
                  // u32 color, f32 width, points
                  // (one part of a stroke; see Stroke below)
    NoteCreate = 3,   // f32 x, f32 y                       (top-left corner)
    NoteGrab = 4,     // u32 note, f32 offX, f32 offY       (cursor - note pos)
    NoteRelease = 5,  // u32 note, f32 cursorX, f32 cursorY (final cursor)
    NoteDelete = 6,   // u32 note

    // host -> client
    Welcome = 64,     // u32 id, u32 udpToken, u16 udpPort, u16 canvasW,
                      // u16 canvasH, u32 color, str room
    Error = 65,       // str message (connection is closed afterwards)
    UserJoin = 66,    // u32 id, u32 color, u32 rank, str name
                      // rank = join order; the lowest remaining rank
                      // becomes host when the host leaves
    UserLeave = 67,   // u32 id
    StrokeAdd = 68,   // u32 author, u32 seq, u32 first, u8 last,
                      // u32 target, u8 tool, u32 color, f32 width, points
    RoomClosed = 69,  // str reason (connection is closed afterwards)
    NoteAdd = 70,       // u32 id, u32 creator, u32 moveSeq, f32 x, f32 y
                        // (new notes go on top)
    NoteGrabbed = 71,   // u32 note, u32 user        (note is raised to top)
    NoteReleased = 72,  // u32 note, u32 user, u32 moveSeq, f32 x, f32 y
                        // (authoritative position after the release)
    HostLeaving = 73,   // u32 successor user id. The host is closing; the
                        // successor hosts the room from its own copy and
                        // everyone else re-joins it by room code.
    NoteRemoved = 74,   // u32 note, u32 user  (note and its strokes are gone)
};

// UDP: low-latency, loss-tolerant traffic. Client -> host packets carry the
// user id + token from Welcome; the host only accepts them from the IP of the
// matching TCP connection.
enum class UMsg : uint8_t {
    // client -> host
    Hello = 1,   // u32 id, u32 token, u32 stamp   (registers address; keepalive)
    Cursor = 2,  // u32 id, u32 token, u32 seq, f32 x, f32 y, u8 flags,
                 // CursorTool (u8 tool, u32 color, f32 width)
                 // [+ LiveChunk if flags & kDrawing]

    // client -> broadcast (port kDiscoveryPort); no id/token
    DiscoverQuery = 10,  // u32 nonce, str room ("" = any room)

    // host -> client
    HelloAck = 64,     // u32 stamp (echoed, lets the client measure RTT)
    CursorRelay = 65,  // u32 id, u32 seq, f32 x, f32 y, u8 flags, CursorTool
                       // [+ chunk]   (Cursor's body after id+token, unchanged)
    DiscoverReply = 66,  // u32 nonce, u32 instance, str room, str hostName,
                         // u16 tcpPort, u16 users   (host IP = datagram source)
    NoteMove = 67,  // u32 note, u32 moveSeq, f32 x, f32 y   (while dragged)
};

namespace cursor {
constexpr uint8_t kOnCanvas = 1;  // pointer is over the canvas (else hidden)
constexpr uint8_t kDrawing = 2;   // pen is down; a LiveChunk follows
}

// Live (preview) stroke data riding on cursor packets while the pen is down.
// Each packet carries the points not sent yet plus all points of the previous
// kLiveRedundantPackets packets, so a point is lost only if that many + 1
// consecutive datagrams are lost; receivers place points by index. The
// preview is discarded when the stroke arrives over TCP (StrokeAdd with the
// same author + seq).
constexpr size_t kLiveRedundantPackets = 3;
constexpr uint32_t kMaxLivePoints = 64;  // per datagram (64*8 B = 512 B)


// Sequence numbers wrap around; "a is newer than b" in serial arithmetic.
inline bool seqNewer(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) > 0;
}

inline const char* msgName(Msg m) {
    switch (m) {
        case Msg::Join: return "Join";
        case Msg::Stroke: return "Stroke";
        case Msg::Welcome: return "Welcome";
        case Msg::Error: return "Error";
        case Msg::UserJoin: return "UserJoin";
        case Msg::UserLeave: return "UserLeave";
        case Msg::StrokeAdd: return "StrokeAdd";
        case Msg::RoomClosed: return "RoomClosed";
        case Msg::NoteCreate: return "NoteCreate";
        case Msg::NoteGrab: return "NoteGrab";
        case Msg::NoteRelease: return "NoteRelease";
        case Msg::NoteAdd: return "NoteAdd";
        case Msg::NoteGrabbed: return "NoteGrabbed";
        case Msg::NoteReleased: return "NoteReleased";
        case Msg::HostLeaving: return "HostLeaving";
        case Msg::NoteDelete: return "NoteDelete";
        case Msg::NoteRemoved: return "NoteRemoved";
    }
    return "?";
}

// ------------------------------------------------------------- data model
struct Point {
    float x = 0, y = 0;
};

// What a stroke does: paint with its color, or erase what is under it.
enum class Tool : uint8_t { Pen = 0, Eraser = 1 };

// The sender's selected tool, so others can draw its cursor: the pen's color
// (arrow) or the eraser's size (ring). Width is in canvas units.
struct CursorTool {
    Tool tool = Tool::Pen;
    uint32_t color = 0;
    float width = 1;
};

inline bool validTool(uint8_t t) { return t <= uint8_t(Tool::Eraser); }

// target == 0 means the main canvas; later steps use a note id.
// Points are in the target's coordinate space.
//
// While the pen is down, the stroke is sent over TCP in parts, about every
// kStrokePartUs, so the host orders strokes by when each piece was drawn
// rather than by pen-up: where strokes cross, the one that passed last ends
// up on top. Each part starts at the last point of the previous part (the
// round caps join them seamlessly); the last part has last = true.
// (author, seq, first) identifies a part.
constexpr int64_t kStrokePartUs = 50000;

struct Stroke {
    uint32_t author = 0;
    uint32_t seq = 0;  // per-author counter, identifies the stroke
    uint32_t first = 0;  // index of pts[0] within the whole stroke
    bool last = true;    // the final part (pen up)
    uint32_t target = 0;
    Tool tool = Tool::Pen;
    uint32_t color = 0;  // 0xRRGGBB (unused by the eraser)
    float width = 3.0f;
    std::vector<Point> pts;
};

// Part of a stroke in progress, sent over UDP (see kLiveRedundantPackets).
struct LiveChunk {
    uint32_t strokeSeq = 0;
    uint32_t target = 0;
    Tool tool = Tool::Pen;
    uint32_t color = 0;
    float width = 0;
    uint32_t first = 0;  // index of pts[0] within the stroke
    std::vector<Point> pts;
};

// --------------------------------------------------------------- serializer
class Writer {
public:
    Writer& u8(uint8_t v) {
        buf_.push_back(static_cast<char>(v));
        return *this;
    }
    Writer& u16(uint16_t v) {
        v = htons(v);
        buf_.append(reinterpret_cast<const char*>(&v), 2);
        return *this;
    }
    Writer& u32(uint32_t v) {
        v = htonl(v);
        buf_.append(reinterpret_cast<const char*>(&v), 4);
        return *this;
    }
    Writer& f32(float f) {
        uint32_t bits;
        std::memcpy(&bits, &f, 4);
        return u32(bits);
    }
    Writer& str(const std::string& s) {
        size_t n = std::min<size_t>(s.size(), 0xFFFF);
        u16(static_cast<uint16_t>(n));
        buf_.append(s.data(), n);
        return *this;
    }
    Writer& points(const std::vector<Point>& pts) {
        u32(static_cast<uint32_t>(pts.size()));
        for (const Point& p : pts) f32(p.x).f32(p.y);
        return *this;
    }
    const std::string& bytes() const { return buf_; }

private:
    std::string buf_;
};

// Reader never throws: once a read runs past the end, ok() turns false and
// every further read returns 0 / empty. Check ok() after parsing a message.
class Reader {
public:
    Reader(const void* data, size_t len)
        : p_(static_cast<const uint8_t*>(data)), len_(len) {}

    uint8_t u8() {
        if (!need(1)) return 0;
        return p_[pos_++];
    }
    uint16_t u16() {
        if (!need(2)) return 0;
        uint16_t v;
        std::memcpy(&v, p_ + pos_, 2);
        pos_ += 2;
        return ntohs(v);
    }
    uint32_t u32() {
        if (!need(4)) return 0;
        uint32_t v;
        std::memcpy(&v, p_ + pos_, 4);
        pos_ += 4;
        return ntohl(v);
    }
    float f32() {
        uint32_t bits = u32();
        float f;
        std::memcpy(&f, &bits, 4);
        return f;
    }
    std::string str(size_t maxLen) {
        uint16_t n = u16();
        if (n > maxLen) {
            ok_ = false;
            return {};
        }
        if (!need(n)) return {};
        std::string s(reinterpret_cast<const char*>(p_ + pos_), n);
        pos_ += n;
        return s;
    }
    bool points(std::vector<Point>& out, uint32_t maxCount) {
        uint32_t n = u32();
        if (!ok_ || n > maxCount || remaining() < size_t(n) * 8) {
            ok_ = false;
            return false;
        }
        out.resize(n);
        for (uint32_t i = 0; i < n; ++i) {
            out[i].x = f32();
            out[i].y = f32();
        }
        return ok_;
    }

    bool ok() const { return ok_; }
    size_t pos() const { return pos_; }
    size_t remaining() const { return len_ - pos_; }

private:
    bool need(size_t n) {
        if (!ok_ || len_ - pos_ < n) {
            ok_ = false;
            return false;
        }
        return true;
    }

    const uint8_t* p_;
    size_t len_;
    size_t pos_ = 0;
    bool ok_ = true;
};

// Starts a UDP packet: magic + type.
inline Writer udpPacket(UMsg type) {
    Writer w;
    w.u32(kUdpMagic).u8(static_cast<uint8_t>(type));
    return w;
}

// Builds one complete TCP frame.
inline std::string frame(Msg type, const Writer& payload) {
    Writer h;
    h.u32(static_cast<uint32_t>(payload.bytes().size() + 1));
    h.u8(static_cast<uint8_t>(type));
    return h.bytes() + payload.bytes();
}

// Splits a TCP byte stream back into frames.
class FrameParser {
public:
    void feed(const char* data, size_t n) { buf_.append(data, n); }

    // 1 = a frame was extracted, 0 = need more bytes, -1 = stream is corrupt.
    int next(Msg& type, std::string& payload) {
        size_t avail = buf_.size() - off_;
        if (avail < 4) return compact(), 0;
        uint32_t len;
        std::memcpy(&len, buf_.data() + off_, 4);
        len = ntohl(len);
        if (len < 1 || len > kMaxFrame) return -1;
        if (avail < 4 + size_t(len)) return compact(), 0;
        type = static_cast<Msg>(static_cast<uint8_t>(buf_[off_ + 4]));
        payload.assign(buf_, off_ + 5, len - 1);
        off_ += 4 + size_t(len);
        return 1;
    }

private:
    void compact() {
        if (off_ == 0) return;
        buf_.erase(0, off_);
        off_ = 0;
    }

    std::string buf_;
    size_t off_ = 0;
};

// ------------------------------------------------------------ stroke codec
// Client -> host form (author is implied by the connection).
inline void writeStrokeBody(Writer& w, const Stroke& s) {
    w.u32(s.seq).u32(s.first).u8(s.last ? 1 : 0).u32(s.target).u8(uint8_t(s.tool)).u32(s.color).f32(s.width);
    w.points(s.pts);
}
inline bool readStrokeBody(Reader& r, Stroke& s) {
    s.seq = r.u32();
    s.first = r.u32();
    uint8_t last = r.u8();
    if (s.first > kMaxStrokePoints || last > 1) return false;
    s.last = last != 0;
    s.target = r.u32();
    uint8_t tool = r.u8();
    if (!validTool(tool)) return false;
    s.tool = static_cast<Tool>(tool);
    s.color = r.u32();
    s.width = r.f32();
    r.points(s.pts, kMaxStrokePoints);
    return r.ok();
}
// Host -> client form.
inline void writeStrokeFull(Writer& w, const Stroke& s) {
    w.u32(s.author);
    writeStrokeBody(w, s);
}
inline bool readStrokeFull(Reader& r, Stroke& s) {
    s.author = r.u32();
    return readStrokeBody(r, s);
}

// ------------------------------------------------------------- validation
// Room codes are case-insensitive: [A-Z0-9_-], 1..16 chars.
// Returns an empty string if the code is invalid.
inline std::string normalizeRoomCode(const std::string& in) {
    std::string out;
    for (char c : in) {
        unsigned char u = static_cast<unsigned char>(c);
        if (std::isspace(u)) continue;
        if (!std::isalnum(u) && c != '-' && c != '_') return {};
        out.push_back(static_cast<char>(std::toupper(u)));
    }
    if (out.empty() || out.size() > kMaxRoomCodeLen) return {};
    return out;
}

// Trims whitespace, drops control characters, limits the length (in bytes,
// without cutting a multi-byte UTF-8 character in half).
inline std::string sanitizeName(const std::string& in) {
    std::string out;
    for (char c : in) {
        unsigned char u = static_cast<unsigned char>(c);
        if (u < 0x20 || u == 0x7F) continue;
        out.push_back(c);
    }
    size_t b = out.find_first_not_of(' ');
    if (b == std::string::npos) return {};
    size_t e = out.find_last_not_of(' ');
    out = out.substr(b, e - b + 1);
    if (out.size() > kMaxNameLen) {
        size_t n = kMaxNameLen;
        while (n > 0 && (static_cast<unsigned char>(out[n]) & 0xC0) == 0x80) --n;
        out.resize(n);
    }
    return out;
}

inline bool finitePoint(const Point& p) {
    return std::isfinite(p.x) && std::isfinite(p.y);
}

inline Point clampToCanvas(Point p) {
    return {std::clamp(p.x, 0.0f, float(kCanvasW)),
            std::clamp(p.y, 0.0f, float(kCanvasH))};
}

// A note's top-left corner, kept so the whole note stays on the canvas.
inline Point clampNotePos(Point p) {
    return {std::clamp(p.x, 0.0f, float(kCanvasW) - kNoteSize),
            std::clamp(p.y, 0.0f, float(kCanvasH) - kNoteSize)};
}

// ------------------------------------------------------- live chunk codec
// u32 strokeSeq, u32 target, u8 tool, u32 color, f32 width, u32 first,
// u8 n, n*(f32,f32)
inline void writeLiveChunk(Writer& w, const LiveChunk& c) {
    w.u32(c.strokeSeq).u32(c.target).u8(uint8_t(c.tool)).u32(c.color);
    w.f32(c.width).u32(c.first);
    w.u8(static_cast<uint8_t>(c.pts.size()));
    for (const Point& p : c.pts) w.f32(p.x).f32(p.y);
}
inline bool readLiveChunk(Reader& r, LiveChunk& c) {
    c.strokeSeq = r.u32();
    c.target = r.u32();
    uint8_t tool = r.u8();
    if (!validTool(tool)) return false;
    c.tool = static_cast<Tool>(tool);
    c.color = r.u32();
    c.width = r.f32();
    c.first = r.u32();
    uint8_t n = r.u8();
    if (!r.ok() || n == 0 || n > kMaxLivePoints ||
        c.first > kMaxStrokePoints - n || !std::isfinite(c.width))
        return false;
    c.pts.resize(n);
    for (Point& p : c.pts) {
        p.x = r.f32();
        p.y = r.f32();
        if (!finitePoint(p)) return false;
    }
    return r.ok();
}

inline void writeCursorTool(Writer& w, const CursorTool& t) {
    w.u8(uint8_t(t.tool)).u32(t.color & 0xFFFFFF).f32(t.width);
}

// False if truncated or invalid (unknown tool, width out of range).
inline bool readCursorTool(Reader& r, CursorTool& t) {
    uint8_t tool = r.u8();
    t.color = r.u32() & 0xFFFFFF;
    t.width = r.f32();
    if (!r.ok() || tool > uint8_t(Tool::Eraser) || !std::isfinite(t.width) ||
        t.width < kMinPenWidth || t.width > kMaxPenWidth)
        return false;
    t.tool = Tool(tool);
    return true;
}

}  // namespace wb
