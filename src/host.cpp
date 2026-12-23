#include "host.h"

#include <glib-unix.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>

#include "log.h"
#include "net_util.h"

using wb::Msg;
using wb::Reader;
using wb::Writer;

namespace {
// Distinct, readable colors for user cursors / labels.
const uint32_t kUserColors[] = {0xE6194B, 0x3CB44B, 0x4363D8, 0xF58231,
                                0x911EB4, 0x42D4F4, 0xF032E6, 0x9A6324};
}  // namespace

Host::Host(std::string roomCode, std::string hostName)
    : room_(std::move(roomCode)),
      hostName_(std::move(hostName)),
      rng_(std::random_device{}()) {
    instance_ = rng_();
}

Host::~Host() {
    if (listenWatch_) g_source_remove(listenWatch_);
    if (listenFd_ >= 0) close(listenFd_);
    members_.clear();  // closes all client sockets
    udp_.reset();
    discovery_.reset();
}

bool Host::start(uint16_t tcpPort, std::string& err) {
    listenFd_ = net::tcpListen(tcpPort, err);
    if (listenFd_ < 0) return false;
    tcpPort_ = net::localPort(listenFd_);

    udp_ = std::make_unique<UdpSocket>(
        [this](const char* d, size_t n, const sockaddr_in& from) { onUdp(d, n, from); });
    if (!udp_->open(0, err)) {
        udp_.reset();
        close(listenFd_);
        listenFd_ = -1;
        return false;
    }
    udpPort_ = udp_->port();

    // Discovery: shared with any other room hosted on this machine.
    discovery_ = std::make_unique<UdpSocket>(
        [this](const char* d, size_t n, const sockaddr_in& from) {
            onDiscovery(d, n, from);
        });
    std::string derr;
    if (!discovery_->open(wb::kDiscoveryPort, derr, /*shared=*/true)) {
        // The room still works, it just cannot be found by broadcast.
        std::fprintf(stderr, "warning: room %s is not discoverable: %s\n",
                     room_.c_str(), derr.c_str());
        discovery_.reset();
    }

    listenWatch_ = g_unix_fd_add(listenFd_, G_IO_IN, &Host::onAcceptable, this);
    WBLOG("host: room %s on TCP %u, UDP %u", room_.c_str(), tcpPort_, udpPort_);
    return true;
}

void Host::shutdown(const std::string& reason) {
    Writer w;
    w.str(reason);
    std::string bytes = wb::frame(Msg::RoomClosed, w);
    for (auto& [id, m] : members_) {
        if (!m->link->alive()) continue;
        m->link->sendFramed(bytes);
        m->link->flushBlocking(200);
    }
    if (listenWatch_) g_source_remove(listenWatch_);
    listenWatch_ = 0;
    if (listenFd_ >= 0) close(listenFd_);
    listenFd_ = -1;
    members_.clear();
    udp_.reset();
    discovery_.reset();
}

void Host::seed(const RoomState& st) {
    strokes_ = st.strokes;
    notes_.clear();
    for (const auto& ns : st.notes) {
        Note n;
        n.id = ns.id;
        n.creator = ns.creator;
        n.moveSeq = ns.moveSeq + 1;  // newer than anything seen before
        n.pos = wb::clampNotePos(ns.pos);
        notes_.push_back(n);
        nextNoteId_ = std::max(nextNoteId_, n.id + 1);
    }
    nextRank_ = std::max(nextRank_, st.maxRank + 1);
    WBLOG("host: seeded with %zu strokes, %zu notes", strokes_.size(), notes_.size());
}

bool Host::handOver(uint32_t ownerId) {
    Member* next = nullptr;
    for (auto& [id, m] : members_)
        if (id != ownerId && m->joined && m->link->alive() &&
            (!next || m->rank < next->rank))
            next = m.get();
    if (!next) {
        shutdown("The host closed room " + room_ + ".");
        return false;
    }
    WBLOG("host: handing room %s over to #%u (%s, rank %u)", room_.c_str(),
          next->id, next->name.c_str(), next->rank);
    // Stop being findable / joinable first, so nobody re-joins *us*.
    discovery_.reset();
    if (listenWatch_) g_source_remove(listenWatch_);
    listenWatch_ = 0;
    if (listenFd_ >= 0) close(listenFd_);
    listenFd_ = -1;

    Writer w;
    w.u32(next->id);
    std::string bytes = wb::frame(Msg::HostLeaving, w);
    for (auto& [id, m] : members_) {
        if (!m->link->alive()) continue;
        m->link->sendFramed(bytes);
        m->link->flushBlocking(200);
    }
    members_.clear();
    udp_.reset();
    return true;
}

size_t Host::joinedCount() const {
    size_t n = 0;
    for (auto& [id, m] : members_) n += m->joined ? 1 : 0;
    return n;
}

gboolean Host::onAcceptable(gint, GIOCondition, gpointer p) {
    static_cast<Host*>(p)->acceptPending();
    return G_SOURCE_CONTINUE;
}

void Host::acceptPending() {
    for (;;) {
        int fd = net::acceptCloexec(listenFd_);
        if (fd < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK)
                WBLOG("host: accept: %s", strerror(errno));
            return;
        }
        if (members_.size() >= wb::kMaxMembers) {
            close(fd);  // room full; the client sees a closed connection
            continue;
        }
        auto m = std::make_unique<Member>();
        m->id = nextId_++;
        uint32_t id = m->id;
        m->link = std::make_unique<TcpLink>(
            fd, [this, id](Msg t, Reader& r) { onMessage(id, t, r); },
            [this, id](const std::string& why) { onClosed(id, why); });
        WBLOG("host: connection #%u from %s", id,
              net::toString(m->link->peer()).c_str());
        members_[id] = std::move(m);
    }
}

void Host::onMessage(uint32_t id, Msg type, Reader& r) {
    auto it = members_.find(id);
    if (it == members_.end()) return;
    Member& m = *it->second;

    if (!m.joined && type != Msg::Join) {
        m.link->fail("message before Join");
        return;
    }
    switch (type) {
        case Msg::Join: handleJoin(m, r); break;
        case Msg::Stroke: handleStroke(m, r); break;
        case Msg::NoteCreate: handleNoteCreate(m, r); break;
        case Msg::NoteGrab: handleNoteGrab(m, r); break;
        case Msg::NoteRelease: handleNoteRelease(m, r); break;
        case Msg::NoteDelete: handleNoteDelete(m, r); break;
        default: m.link->fail("unexpected message type");
    }
}

void Host::onClosed(uint32_t id, const std::string& reason) {
    auto it = members_.find(id);
    if (it == members_.end()) return;
    bool wasJoined = it->second->joined;
    WBLOG("host: #%u (%s) left: %s", id, it->second->name.c_str(),
          reason.c_str());
    members_.erase(it);  // destroys the link; allowed inside onClose
    // Let go of whatever this user was dragging.
    for (Note& n : notes_)
        for (size_t i = 0; i < n.grabs.size(); ++i)
            if (n.grabs[i].user == id) {
                releaseGrab(n, id);
                break;
            }
    if (wasJoined) {
        Writer w;
        w.u32(id);
        broadcast(Msg::UserLeave, w);
    }
}

void Host::reject(Member& m, const std::string& why) {
    Writer w;
    w.str(why);
    m.link->send(Msg::Error, w);
    m.link->fail("rejected: " + why);
}

void Host::handleJoin(Member& m, Reader& r) {
    if (m.joined) return m.link->fail("duplicate Join");
    std::string room = wb::normalizeRoomCode(r.str(64));
    std::string name = wb::sanitizeName(r.str(256));
    uint32_t prevRank = r.u32();
    if (!r.ok()) return m.link->fail("malformed Join");
    if (room != room_) return reject(m, "This host serves room " + room_ + ".");
    if (name.empty()) name = "user" + std::to_string(m.id);

    m.name = name;
    m.udpToken = rng_();
    // Someone coming back after a host change keeps their place in line.
    m.rank = prevRank ? prevRank : nextRank_;
    nextRank_ = std::max(nextRank_, m.rank + 1);
    // Colors follow the rank, so they survive host changes too.
    m.color = kUserColors[(m.rank - 1) % (sizeof kUserColors / sizeof *kUserColors)];
    m.joined = true;

    Writer w;
    w.u32(m.id).u32(m.udpToken).u16(udpPort_)
        .u16(wb::kCanvasW).u16(wb::kCanvasH).u32(m.color).str(room_);
    m.link->send(Msg::Welcome, w);
    sendSnapshot(m);

    Writer j;
    j.u32(m.id).u32(m.color).u32(m.rank).str(m.name);
    broadcast(Msg::UserJoin, j, m.id);
    WBLOG("host: #%u joined as \"%s\" (rank %u)", m.id, m.name.c_str(), m.rank);
}

// Full room state for a newly joined member, in the canonical order.
void Host::sendSnapshot(Member& m) {
    for (auto& [id, other] : members_) {
        if (!other->joined) continue;
        Writer w;
        w.u32(other->id).u32(other->color).u32(other->rank).str(other->name);
        m.link->send(Msg::UserJoin, w);
    }
    for (const Note& n : notes_) {  // bottom to top
        Writer w;
        w.u32(n.id).u32(n.creator).u32(n.moveSeq).f32(n.pos.x).f32(n.pos.y);
        m.link->send(Msg::NoteAdd, w);
    }
    for (const wb::Stroke& s : strokes_) {
        Writer w;
        wb::writeStrokeFull(w, s);
        m.link->send(Msg::StrokeAdd, w);
    }
    // Current drags. Grabbed notes are already the topmost ones, in the order
    // they were grabbed, so replaying the grabs keeps the z-order intact.
    for (const Note& n : notes_)
        for (const Grab& g : n.grabs) {
            Writer w;
            w.u32(n.id).u32(g.user);
            m.link->send(Msg::NoteGrabbed, w);
        }
}

void Host::handleStroke(Member& m, Reader& r) {
    wb::Stroke s;
    if (!wb::readStrokeBody(r, s) || s.pts.empty())
        return m.link->fail("malformed Stroke");
    if (s.target != 0 && !findNote(s.target)) return;  // unknown note: drop
    if (!std::isfinite(s.width)) return m.link->fail("bad stroke width");
    s.width = std::clamp(s.width, wb::kMinPenWidth, wb::kMaxPenWidth);
    s.color &= 0xFFFFFF;  // (tool was validated by readStrokeBody)
    for (wb::Point& p : s.pts) {
        if (!wb::finitePoint(p)) return m.link->fail("bad stroke point");
        if (s.target == 0) {
            p = wb::clampToCanvas(p);
        } else {  // note-local coordinates
            p.x = std::clamp(p.x, 0.0f, wb::kNoteSize);
            p.y = std::clamp(p.y, 0.0f, wb::kNoteSize);
        }
    }
    s.author = m.id;
    strokes_.push_back(std::move(s));

    // Echo to everyone, including the author: the host's order is the
    // canonical order, so all canvases end up identical.
    Writer w;
    wb::writeStrokeFull(w, strokes_.back());
    broadcast(Msg::StrokeAdd, w);
}

void Host::broadcast(Msg type, const Writer& w, uint32_t exceptId) {
    std::string bytes = wb::frame(type, w);  // serialize once
    for (auto& [id, m] : members_) {
        if (id == exceptId || !m->joined) continue;
        m->link->sendFramed(bytes);
    }
}

// ---------------------------------------------------------------------- UDP
void Host::onUdp(const char* data, size_t len, const sockaddr_in& from) {
    Reader r(data, len);
    if (r.u32() != wb::kUdpMagic) return;
    auto type = static_cast<wb::UMsg>(r.u8());
    uint32_t id = r.u32();
    uint32_t token = r.u32();
    if (!r.ok()) return;

    // Authenticate: known joined user, right token, same IP as its TCP link.
    auto it = members_.find(id);
    if (it == members_.end() || !it->second->joined ||
        it->second->udpToken != token ||
        it->second->link->peer().sin_addr.s_addr != from.sin_addr.s_addr) {
        WBLOG("host: dropped UDP from %s (bad id/token/ip)",
              net::toString(from).c_str());
        return;
    }
    Member& m = *it->second;
    if (!m.udpKnown || m.udpAddr.sin_port != from.sin_port) {
        WBLOG("host: #%u UDP endpoint is %s", id, net::toString(from).c_str());
    }
    m.udpAddr = from;  // follows the client if its port changes
    m.udpKnown = true;

    switch (type) {
        case wb::UMsg::Hello: {
            uint32_t stamp = r.u32();
            if (!r.ok()) return;
            Writer w = wb::udpPacket(wb::UMsg::HelloAck);
            w.u32(stamp);
            udp_->sendTo(w.bytes(), from);
            break;
        }
        case wb::UMsg::Cursor:
            relayCursor(m, data + r.pos(), r.remaining());
            break;
        default:
            break;
    }
}

// body = everything after id+token: seq, x, y, flags, tool (+ chunk).
void Host::relayCursor(Member& m, const char* body, size_t bodyLen) {
    Reader r(body, bodyLen);
    uint32_t seq = r.u32();
    wb::Point p{r.f32(), r.f32()};
    uint8_t flags = r.u8();
    wb::CursorTool tool;
    if (!r.ok() || !wb::finitePoint(p) || !wb::readCursorTool(r, tool)) return;
    if (flags & wb::cursor::kDrawing) {  // don't relay malformed previews
        wb::LiveChunk c;
        if (!wb::readLiveChunk(r, c)) return;
    }

    // Drop duplicates and packets that arrive after a newer one.
    if (m.hasCursorSeq && !wb::seqNewer(seq, m.lastCursorSeq)) return;
    m.hasCursorSeq = true;
    m.lastCursorSeq = seq;
    dragNotes(m.id, wb::clampToCanvas(p));

    // Forward the body unchanged, prefixed with the sender id instead of
    // id+token (tokens never leave the host).
    Writer w = wb::udpPacket(wb::UMsg::CursorRelay);
    w.u32(m.id);
    std::string pkt = w.bytes();
    pkt.append(body, bodyLen);
    udpBroadcast(pkt, m.id);
}

void Host::udpBroadcast(const std::string& pkt, uint32_t exceptId) {
    for (auto& [id, m] : members_) {
        if (id == exceptId || !m->joined || !m->udpKnown) continue;
        udp_->sendTo(pkt, m->udpAddr);
    }
}

// ---------------------------------------------------------------- discovery
void Host::onDiscovery(const char* data, size_t len, const sockaddr_in& from) {
    Reader r(data, len);
    if (r.u32() != wb::kUdpMagic) return;
    if (static_cast<wb::UMsg>(r.u8()) != wb::UMsg::DiscoverQuery) return;
    uint32_t nonce = r.u32();
    std::string want = r.str(64);
    if (!r.ok()) return;
    if (!want.empty() && wb::normalizeRoomCode(want) != room_) return;  // not us

    Writer w = wb::udpPacket(wb::UMsg::DiscoverReply);
    w.u32(nonce).u32(instance_).str(room_).str(hostName_);
    w.u16(tcpPort_).u16(uint16_t(joinedCount()));
    discovery_->sendTo(w.bytes(), from);  // unicast back to the asker
    WBLOG("host: discovery query from %s -> replied", net::toString(from).c_str());
}

// ------------------------------------------------------------ sticky notes
Host::Note* Host::findNote(uint32_t id) {
    for (Note& n : notes_)
        if (n.id == id) return &n;
    return nullptr;
}

void Host::raiseNote(uint32_t id) {
    auto it = std::find_if(notes_.begin(), notes_.end(),
                           [id](const Note& n) { return n.id == id; });
    if (it == notes_.end() || it + 1 == notes_.end()) return;
    Note n = std::move(*it);
    notes_.erase(it);
    notes_.push_back(std::move(n));
}

// The centroid rule: each grabber "wants" the note at (cursor - offset); the
// note goes to the average of those, i.e. it follows the centroid of the
// cursors that hold it right now. Nobody else's cursor counts.
void Host::placeNote(Note& n) {
    if (n.grabs.empty()) return;
    wb::Point sum;
    for (const Grab& g : n.grabs) {
        sum.x += g.cur.x - g.off.x;
        sum.y += g.cur.y - g.off.y;
    }
    float k = 1.0f / float(n.grabs.size());
    n.pos = wb::clampNotePos({sum.x * k, sum.y * k});
}

void Host::handleNoteCreate(Member& m, Reader& r) {
    wb::Point p{r.f32(), r.f32()};
    if (!r.ok() || !wb::finitePoint(p)) return m.link->fail("malformed NoteCreate");
    if (notes_.size() >= wb::kMaxNotes) return;  // silently ignore
    Note n;
    n.id = nextNoteId_++;
    n.creator = m.id;
    n.pos = wb::clampNotePos(p);
    notes_.push_back(n);
    Writer w;
    w.u32(n.id).u32(n.creator).u32(n.moveSeq).f32(n.pos.x).f32(n.pos.y);
    broadcast(Msg::NoteAdd, w);
}

void Host::handleNoteGrab(Member& m, Reader& r) {
    uint32_t id = r.u32();
    wb::Point off{r.f32(), r.f32()};
    if (!r.ok() || !wb::finitePoint(off)) return m.link->fail("malformed NoteGrab");
    Note* n = findNote(id);
    if (!n) return;
    for (const Grab& g : n->grabs)
        if (g.user == m.id) return;  // already holding it
    // One mouse, one note: drop any other grab this user still has.
    for (Note& other : notes_)
        if (other.id != id)
            for (const Grab& g : other.grabs)
                if (g.user == m.id) {
                    releaseGrab(other, m.id);
                    break;
                }
    n = findNote(id);
    Grab g;
    g.user = m.id;
    g.off = {std::clamp(off.x, 0.0f, wb::kNoteSize),
             std::clamp(off.y, 0.0f, wb::kNoteSize)};
    // Until this user's cursor moves, they want the note where it is now, so
    // adding a grabber never makes the note jump.
    g.cur = {n->pos.x + g.off.x, n->pos.y + g.off.y};
    n->grabs.push_back(g);
    raiseNote(id);

    Writer w;
    w.u32(id).u32(m.id);
    broadcast(Msg::NoteGrabbed, w);
    WBLOG("host: #%u grabbed note %u (%zu grabbers)", m.id, id,
          findNote(id)->grabs.size());
}

void Host::handleNoteRelease(Member& m, Reader& r) {
    uint32_t id = r.u32();
    wb::Point c{r.f32(), r.f32()};
    if (!r.ok() || !wb::finitePoint(c)) return m.link->fail("malformed NoteRelease");
    Note* n = findNote(id);
    if (!n) return;
    for (Grab& g : n->grabs)
        if (g.user == m.id) {
            g.cur = wb::clampToCanvas(c);  // exact final cursor, via TCP
            releaseGrab(*n, m.id);
            return;
        }
}

// Anyone may delete any note. Its strokes go with it (also from the
// snapshot that late joiners get); drags of it simply end.
void Host::handleNoteDelete(Member& m, Reader& r) {
    uint32_t id = r.u32();
    if (!r.ok()) return m.link->fail("malformed NoteDelete");
    auto it = std::find_if(notes_.begin(), notes_.end(),
                           [id](const Note& n) { return n.id == id; });
    if (it == notes_.end()) return;  // already gone (e.g. deleted twice)
    notes_.erase(it);
    strokes_.erase(std::remove_if(strokes_.begin(), strokes_.end(),
                                  [id](const wb::Stroke& s) { return s.target == id; }),
                   strokes_.end());
    Writer w;
    w.u32(id).u32(m.id);
    broadcast(Msg::NoteRemoved, w);
    WBLOG("host: #%u deleted note %u", m.id, id);
}

void Host::releaseGrab(Note& n, uint32_t user) {
    // The last one to let go leaves the note where they dropped it.
    if (n.grabs.size() == 1) placeNote(n);
    n.grabs.erase(std::remove_if(n.grabs.begin(), n.grabs.end(),
                                 [user](const Grab& g) { return g.user == user; }),
                  n.grabs.end());
    // Otherwise it goes to the centroid of those still holding it. Their grab
    // points are kept, so a single remaining user has it under their cursor
    // exactly where they grabbed it.
    placeNote(n);
    ++n.moveSeq;
    Writer w;
    w.u32(n.id).u32(user).u32(n.moveSeq).f32(n.pos.x).f32(n.pos.y);
    broadcast(Msg::NoteReleased, w);
    WBLOG("host: #%u released note %u at (%.1f, %.1f), %zu grabbers left", user,
          n.id, n.pos.x, n.pos.y, n.grabs.size());
}

// A grabber's cursor moved (UDP): move its note and tell everyone (UDP).
void Host::dragNotes(uint32_t user, wb::Point cursor) {
    for (Note& n : notes_) {
        bool held = false;
        for (Grab& g : n.grabs)
            if (g.user == user) {
                g.cur = cursor;
                held = true;
            }
        if (!held) continue;
        placeNote(n);
        ++n.moveSeq;
        Writer w = wb::udpPacket(wb::UMsg::NoteMove);
        w.u32(n.id).u32(n.moveSeq).f32(n.pos.x).f32(n.pos.y);
        udpBroadcast(w.bytes(), 0);  // everyone, grabbers included
    }
}
