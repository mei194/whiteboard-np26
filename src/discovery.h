// Room discovery over UDP broadcast.
//
// RoomFinder asks the LAN "who hosts room X?" and reports the first host that
// answers. Hosts answer from Host (see Host::onDiscovery). The query is
// repeated a few times because UDP datagrams can be lost.
#pragma once

#include <glib.h>
#include <netinet/in.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "udp_socket.h"

struct FoundRoom {
    std::string room;
    std::string hostName;  // username of the room creator
    sockaddr_in tcpAddr{};  // where to connect
    uint16_t users = 0;
    uint32_t instance = 0;  // random id of the host process
};

class RoomFinder {
public:
    // found == nullptr: nobody answered within timeoutMs.
    using DoneFn = std::function<void(const FoundRoom* found)>;

    // Starts searching immediately. done is called exactly once, from an
    // idle callback (the owner may destroy the RoomFinder inside it).
    RoomFinder(const std::string& room, int timeoutMs, DoneFn done);
    ~RoomFinder();
    RoomFinder(const RoomFinder&) = delete;
    RoomFinder& operator=(const RoomFinder&) = delete;

private:
    void sendQuery();
    void onPacket(const char* data, size_t len, const sockaddr_in& from);
    void finish(bool found);
    static gboolean onRetry(gpointer self);
    static gboolean onTimeout(gpointer self);
    static gboolean onFinishIdle(gpointer self);

    std::string room_;
    uint32_t nonce_;
    DoneFn done_;
    std::unique_ptr<UdpSocket> sock_;
    std::vector<sockaddr_in> targets_;
    int sent_ = 0;
    guint retryTimer_ = 0, timeoutTimer_ = 0, finishIdle_ = 0;
    bool finished_ = false;
    bool found_ = false;
    FoundRoom result_;
};

// A fresh room code: 4 characters from an alphabet without look-alikes
// (no 0/O, 1/I).
std::string randomRoomCode();
