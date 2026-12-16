#include "udp_socket.h"

#include <glib-unix.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>

#include "log.h"
#include "net_util.h"
#include "protocol.h"

UdpSocket::UdpSocket(PacketFn onPacket)
    : onPacket_(std::move(onPacket)), rng_(std::random_device{}()) {
    if (const char* v = std::getenv("WB_UDP_LOSS")) {
        loss_ = std::atof(v);
        if (loss_ < 0) loss_ = 0;
        if (loss_ > 1) loss_ = 1;
    }
}

UdpSocket::~UdpSocket() {
    if (watch_) g_source_remove(watch_);
    if (fd_ >= 0) close(fd_);
}

bool UdpSocket::open(uint16_t port, std::string& err, bool shared) {
    fd_ = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0) {
        err = std::string("UDP socket: ") + strerror(errno);
        return false;
    }
    if (shared) {
        int one = 1;
        setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        setsockopt(fd_, SOL_SOCKET, SO_REUSEPORT, &one, sizeof one);
    }
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    a.sin_port = htons(port);
    if (bind(fd_, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
        err = "bind UDP port " + std::to_string(port) + ": " + strerror(errno);
        return false;
    }
    net::setNonBlocking(fd_);
    watch_ = g_unix_fd_add(fd_, G_IO_IN, &UdpSocket::onReadable, this);
    if (loss_ > 0) WBLOG("udp: simulating %.0f%% send loss", loss_ * 100);
    return true;
}

void UdpSocket::enableBroadcast() {
    int one = 1;
    setsockopt(fd_, SOL_SOCKET, SO_BROADCAST, &one, sizeof one);
}

bool UdpSocket::connectTo(const sockaddr_in& peer, std::string& err) {
    if (connect(fd_, reinterpret_cast<const sockaddr*>(&peer), sizeof peer) < 0) {
        err = "UDP connect " + net::toString(peer) + ": " + strerror(errno);
        return false;
    }
    return true;
}

uint16_t UdpSocket::port() const { return net::localPort(fd_); }

bool UdpSocket::simulateLoss() {
    if (loss_ <= 0) return false;
    if (std::uniform_real_distribution<double>(0, 1)(rng_) >= loss_) return false;
    ++stats.simDropped;
    return true;
}

void UdpSocket::send(const std::string& pkt) {
    if (fd_ < 0 || simulateLoss()) return;
    // UDP: if the kernel buffer is full we simply drop, like the network would.
    if (::send(fd_, pkt.data(), pkt.size(), MSG_DONTWAIT | MSG_NOSIGNAL) >= 0)
        ++stats.sent;
}

void UdpSocket::sendTo(const std::string& pkt, const sockaddr_in& to) {
    if (fd_ < 0 || simulateLoss()) return;
    if (::sendto(fd_, pkt.data(), pkt.size(), MSG_DONTWAIT | MSG_NOSIGNAL,
                 reinterpret_cast<const sockaddr*>(&to), sizeof to) >= 0)
        ++stats.sent;
}

gboolean UdpSocket::onReadable(gint, GIOCondition, gpointer p) {
    auto* self = static_cast<UdpSocket*>(p);
    char buf[2048];
    // Drain everything queued, but bound the work per wakeup.
    for (int i = 0; i < 256; ++i) {
        sockaddr_in from{};
        socklen_t len = sizeof from;
        ssize_t n = recvfrom(self->fd_, buf, sizeof buf, 0,
                             reinterpret_cast<sockaddr*>(&from), &len);
        if (n < 0) {
            if (errno == EINTR) continue;
            // EAGAIN: drained. ECONNREFUSED: an ICMP "port unreachable" for an
            // earlier datagram on a connected socket - not fatal for UDP.
            if (errno == ECONNREFUSED) continue;
            break;
        }
        ++self->stats.received;
        if (size_t(n) > wb::kMaxUdpPacket) continue;
        self->onPacket_(buf, size_t(n), from);
    }
    return G_SOURCE_CONTINUE;
}
