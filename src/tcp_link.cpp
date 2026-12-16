#include "tcp_link.h"

#include <glib-unix.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "log.h"
#include "net_util.h"

namespace {
constexpr size_t kMaxQueued = 64u << 20;  // drop peers that stop reading
}

TcpLink::TcpLink(int fd, MsgFn onMsg, CloseFn onClose)
    : fd_(fd), onMsg_(std::move(onMsg)), onClose_(std::move(onClose)) {
    net::setNonBlocking(fd_);
    net::setNoDelay(fd_);
    socklen_t len = sizeof peer_;
    getpeername(fd_, reinterpret_cast<sockaddr*>(&peer_), &len);
    inWatch_ = g_unix_fd_add(fd_, G_IO_IN, &TcpLink::onReadable, this);
}

TcpLink::~TcpLink() {
    removeWatches();
    if (failIdle_) g_source_remove(failIdle_);
    if (fd_ >= 0) close(fd_);
}

void TcpLink::removeWatches() {
    if (inWatch_) g_source_remove(inWatch_);
    if (outWatch_) g_source_remove(outWatch_);
    inWatch_ = outWatch_ = 0;
}

void TcpLink::send(wb::Msg type, const wb::Writer& payload) {
    sendFramed(wb::frame(type, payload));
}

void TcpLink::sendFramed(const std::string& bytes) {
    if (failed_) return;
    if (out_.size() - outOff_ + bytes.size() > kMaxQueued) {
        fail("peer is not reading (send queue full)");
        return;
    }
    out_.append(bytes);
    if (!outWatch_) flush();  // if a write watch exists, the socket is full
}

void TcpLink::flush() {
    while (outOff_ < out_.size()) {
        ssize_t n = ::send(fd_, out_.data() + outOff_, out_.size() - outOff_,
                           MSG_NOSIGNAL);
        if (n > 0) {
            outOff_ += size_t(n);
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            // Kernel buffer is full: keep the rest and wait for POLLOUT.
            if (outOff_ > (1u << 20)) {
                out_.erase(0, outOff_);
                outOff_ = 0;
            }
            if (!outWatch_)
                outWatch_ = g_unix_fd_add(fd_, G_IO_OUT, &TcpLink::onWritable, this);
            return;
        }
        fail(std::string("send: ") + strerror(errno));
        return;
    }
    out_.clear();
    outOff_ = 0;
    if (outWatch_) {
        g_source_remove(outWatch_);
        outWatch_ = 0;
    }
}

void TcpLink::flushBlocking(int timeoutMs) {
    gint64 deadline = g_get_monotonic_time() + gint64(timeoutMs) * 1000;
    while (!failed_ && outOff_ < out_.size()) {
        int left = int((deadline - g_get_monotonic_time()) / 1000);
        if (left <= 0) break;
        pollfd p{fd_, POLLOUT, 0};
        if (poll(&p, 1, left) <= 0) break;
        flush();
    }
}

gboolean TcpLink::onWritable(gint, GIOCondition, gpointer p) {
    static_cast<TcpLink*>(p)->flush();
    return G_SOURCE_CONTINUE;  // flush() removes the watch when drained
}

gboolean TcpLink::onReadable(gint, GIOCondition, gpointer p) {
    auto* self = static_cast<TcpLink*>(p);
    char buf[64 * 1024];
    std::string error;
    for (;;) {
        ssize_t n = recv(self->fd_, buf, sizeof buf, 0);
        if (n > 0) {
            self->parser_.feed(buf, size_t(n));
            if (size_t(n) < sizeof buf) break;
            continue;
        }
        if (n == 0) {
            error = "connection closed by peer";
            break;
        }
        if (errno == EINTR) continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
        error = std::string("recv: ") + strerror(errno);
        break;
    }
    // Deliver complete frames first: a peer may send a final message
    // (e.g. RoomClosed) right before closing the connection.
    self->dispatch();
    if (!error.empty()) self->fail(error);
    return G_SOURCE_CONTINUE;
}

void TcpLink::dispatch() {
    wb::Msg type;
    std::string payload;
    while (!failed_) {
        int r = parser_.next(type, payload);
        if (r == 0) break;
        if (r < 0) {
            fail("malformed frame");
            break;
        }
        WBLOG("tcp <- %s %s (%zu bytes)", net::toString(peer_).c_str(),
              wb::msgName(type), payload.size());
        wb::Reader rd(payload.data(), payload.size());
        onMsg_(type, rd);
    }
}

void TcpLink::fail(const std::string& reason) {
    if (failed_) return;
    failed_ = true;
    reason_ = reason;
    WBLOG("tcp link %s closed: %s", net::toString(peer_).c_str(), reason.c_str());
    removeWatches();
    failIdle_ = g_idle_add(&TcpLink::onFailIdle, this);
}

gboolean TcpLink::onFailIdle(gpointer p) {
    auto* self = static_cast<TcpLink*>(p);
    self->failIdle_ = 0;
    // Move everything we need onto the stack: the callback may delete us.
    CloseFn cb = std::move(self->onClose_);
    std::string reason = self->reason_;
    if (cb) cb(reason);
    return G_SOURCE_REMOVE;
}
