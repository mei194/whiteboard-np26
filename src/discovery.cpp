#include "discovery.h"

#include <random>

#include "log.h"
#include "net_util.h"
#include "protocol.h"

namespace {
constexpr int kQueryCopies = 3;      // send the query this many times
constexpr guint kQueryGapMs = 250;   // ... this far apart
}  // namespace

RoomFinder::RoomFinder(const std::string& room, int timeoutMs, DoneFn done)
    : room_(room), nonce_(std::random_device{}()), done_(std::move(done)) {
    sock_ = std::make_unique<UdpSocket>(
        [this](const char* d, size_t n, const sockaddr_in& from) { onPacket(d, n, from); });
    std::string err;
    if (!sock_->open(0, err)) {
        WBLOG("discovery: %s", err.c_str());
        finish(false);
        return;
    }
    sock_->enableBroadcast();
    targets_ = net::broadcastTargets(wb::kDiscoveryPort);
    sendQuery();
    retryTimer_ = g_timeout_add(kQueryGapMs, &RoomFinder::onRetry, this);
    timeoutTimer_ = g_timeout_add(guint(timeoutMs), &RoomFinder::onTimeout, this);
}

RoomFinder::~RoomFinder() {
    if (retryTimer_) g_source_remove(retryTimer_);
    if (timeoutTimer_) g_source_remove(timeoutTimer_);
    if (finishIdle_) g_source_remove(finishIdle_);
}

void RoomFinder::sendQuery() {
    wb::Writer w = wb::udpPacket(wb::UMsg::DiscoverQuery);
    w.u32(nonce_).str(room_);
    for (const sockaddr_in& t : targets_) sock_->sendTo(w.bytes(), t);
    ++sent_;
    WBLOG("discovery: query #%d for room %s to %zu broadcast addresses", sent_,
          room_.c_str(), targets_.size());
}

gboolean RoomFinder::onRetry(gpointer p) {
    auto* self = static_cast<RoomFinder*>(p);
    if (self->finished_ || self->sent_ >= kQueryCopies) {
        self->retryTimer_ = 0;
        return G_SOURCE_REMOVE;
    }
    self->sendQuery();
    return G_SOURCE_CONTINUE;
}

gboolean RoomFinder::onTimeout(gpointer p) {
    auto* self = static_cast<RoomFinder*>(p);
    self->timeoutTimer_ = 0;
    self->finish(false);
    return G_SOURCE_REMOVE;
}

void RoomFinder::onPacket(const char* data, size_t len, const sockaddr_in& from) {
    if (finished_) return;
    wb::Reader r(data, len);
    if (r.u32() != wb::kUdpMagic) return;
    if (static_cast<wb::UMsg>(r.u8()) != wb::UMsg::DiscoverReply) return;
    uint32_t nonce = r.u32();
    FoundRoom f;
    f.instance = r.u32();
    f.room = r.str(wb::kMaxRoomCodeLen);
    f.hostName = r.str(wb::kMaxNameLen);
    uint16_t port = r.u16();
    f.users = r.u16();
    if (!r.ok() || nonce != nonce_ || port == 0) return;  // not our question
    if (!room_.empty() && f.room != room_) return;
    f.tcpAddr = from;  // the host's IP, as seen by us
    f.tcpAddr.sin_port = htons(port);
    WBLOG("discovery: room %s hosted by %s at %s (%u users)", f.room.c_str(),
          f.hostName.c_str(), net::toString(f.tcpAddr).c_str(), f.users);
    result_ = f;
    finish(true);
}

void RoomFinder::finish(bool found) {
    if (finished_) return;
    finished_ = true;
    found_ = found;
    finishIdle_ = g_idle_add(&RoomFinder::onFinishIdle, this);
}

gboolean RoomFinder::onFinishIdle(gpointer p) {
    auto* self = static_cast<RoomFinder*>(p);
    self->finishIdle_ = 0;
    // The callback may delete us: copy what it needs onto the stack.
    DoneFn cb = std::move(self->done_);
    bool found = self->found_;
    FoundRoom result = self->result_;
    if (cb) cb(found ? &result : nullptr);
    return G_SOURCE_REMOVE;
}

std::string randomRoomCode() {
    static const char alphabet[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";
    static std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<int> pick(0, int(sizeof alphabet) - 2);
    std::string code;
    for (int i = 0; i < 4; ++i) code.push_back(alphabet[pick(rng)]);
    return code;
}
