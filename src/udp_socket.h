// A non-blocking UDP socket driven by the GLib main loop.
//
// Loss simulation for testing: WB_UDP_LOSS=0.3 drops 30% of the datagrams
// this process sends (applies to every UdpSocket in the process).
#pragma once

#include <glib.h>
#include <netinet/in.h>

#include <cstdint>
#include <functional>
#include <random>
#include <string>

class UdpSocket {
public:
    using PacketFn =
        std::function<void(const char* data, size_t len, const sockaddr_in& from)>;

    explicit UdpSocket(PacketFn onPacket);
    ~UdpSocket();
    UdpSocket(const UdpSocket&) = delete;
    UdpSocket& operator=(const UdpSocket&) = delete;

    // Binds 0.0.0.0:port (0 = kernel-chosen) and starts receiving.
    // shared: allow other sockets/processes to bind the same port
    // (SO_REUSEADDR + SO_REUSEPORT); each of them gets every broadcast.
    bool open(uint16_t port, std::string& err, bool shared = false);

    // Allows sending to broadcast addresses (SO_BROADCAST).
    void enableBroadcast();

    // Fixes the peer: send() goes there, and the kernel drops datagrams
    // from anyone else.
    bool connectTo(const sockaddr_in& peer, std::string& err);

    void send(const std::string& packet);                          // connected
    void sendTo(const std::string& packet, const sockaddr_in& to);  // unconnected

    uint16_t port() const;

    struct Stats {
        uint64_t sent = 0, simDropped = 0, received = 0;
    } stats;

private:
    static gboolean onReadable(gint fd, GIOCondition cond, gpointer self);
    bool simulateLoss();

    int fd_ = -1;
    guint watch_ = 0;
    PacketFn onPacket_;
    double loss_ = 0.0;
    std::mt19937 rng_;
};
