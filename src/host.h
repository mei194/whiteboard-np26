// The room host engine. It runs inside the room creator's process, on the same
// GLib main loop as the GUI, and owns the authoritative room state. Every
// participant, including the creator's own board, talks to it over sockets.
//
// TCP: join, user list, stroke commit + broadcast.
// UDP: answers discovery broadcasts on kDiscoveryPort for its room code.
// UDP: cursor + live-stroke relay (validated by token + source IP, stale packets dropped).
// Notes: users grab a note over TCP; while grabbed, every cursor packet of a
// grabber moves it to the average of (cursor - grab offset) over all its
// grabbers (= it follows the centroid of their cursors), broadcast over UDP.
// The final position after a release is sent over TCP.
#pragma once

#include <glib.h>

#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include "protocol.h"
#include "room_state.h"
#include "tcp_link.h"
#include "udp_socket.h"

class Host {
public:
    // hostName: the creator's username, shown to people who discover it.
    Host(std::string roomCode, std::string hostName);
    ~Host();
    Host(const Host&) = delete;
    Host& operator=(const Host&) = delete;

    // Opens the listening socket. tcpPort 0 = kernel-chosen port.
    bool start(uint16_t tcpPort, std::string& err);

    // Loads the state of a room hosted before (host migration). Call
    // before start().
    void seed(const RoomState& state);

    // Tells everyone the room is closing and drops all connections.
    void shutdown(const std::string& reason);

    // The owner is leaving. If anyone else is in the room, the earliest
    // joined of them (lowest rank) becomes the new host: everyone is told
    // with HostLeaving and disconnected. Otherwise the room is closed.
    // ownerId: the owner's own user id (its board is not a candidate).
    // Returns true if the room lives on.
    bool handOver(uint32_t ownerId);

    uint16_t tcpPort() const { return tcpPort_; }
    uint16_t udpPort() const { return udpPort_; }
    const std::string& roomCode() const { return room_; }
    size_t joinedCount() const;

private:
    struct Member {
        uint32_t id = 0;
        uint32_t udpToken = 0;  // secret from Welcome, authenticates UDP
        uint32_t rank = 0;      // join order, kept across host changes
        uint32_t color = 0;
        std::string name;
        bool joined = false;
        std::unique_ptr<TcpLink> link;

        bool udpKnown = false;  // learned from the first valid datagram
        sockaddr_in udpAddr{};
        bool hasCursorSeq = false;
        uint32_t lastCursorSeq = 0;
    };

    static gboolean onAcceptable(gint fd, GIOCondition cond, gpointer self);
    void acceptPending();
    void onMessage(uint32_t id, wb::Msg type, wb::Reader& r);
    void onClosed(uint32_t id, const std::string& reason);
    void handleJoin(Member& m, wb::Reader& r);
    void handleStroke(Member& m, wb::Reader& r);
    void reject(Member& m, const std::string& why);
    void broadcast(wb::Msg type, const wb::Writer& w, uint32_t exceptId = 0);
    void sendSnapshot(Member& m);

    // --- sticky notes
    struct Grab {
        uint32_t user = 0;
        wb::Point off;  // grab point inside the note
        wb::Point cur;  // that user's latest cursor
    };
    struct Note {
        uint32_t id = 0, creator = 0;
        uint32_t moveSeq = 0;  // bumped on every position change
        wb::Point pos;         // top-left corner
        std::vector<Grab> grabs;
    };
    Note* findNote(uint32_t id);
    void raiseNote(uint32_t id);
    void placeNote(Note& n);   // pos = avg(cur - off), clamped
    void releaseGrab(Note& n, uint32_t user);
    void handleNoteCreate(Member& m, wb::Reader& r);
    void handleNoteGrab(Member& m, wb::Reader& r);
    void handleNoteRelease(Member& m, wb::Reader& r);
    void handleNoteDelete(Member& m, wb::Reader& r);
    void dragNotes(uint32_t user, wb::Point cursor);

    void onUdp(const char* data, size_t len, const sockaddr_in& from);
    void onDiscovery(const char* data, size_t len, const sockaddr_in& from);
    void relayCursor(Member& m, const char* body, size_t bodyLen);
    void udpBroadcast(const std::string& pkt, uint32_t exceptId);

    std::string room_;
    int listenFd_ = -1;
    guint listenWatch_ = 0;
    uint16_t tcpPort_ = 0;
    std::unique_ptr<UdpSocket> udp_;
    uint16_t udpPort_ = 0;
    std::unique_ptr<UdpSocket> discovery_;  // shared port kDiscoveryPort
    std::string hostName_;
    uint32_t instance_ = 0;

    uint32_t nextId_ = 1;
    std::map<uint32_t, std::unique_ptr<Member>> members_;  // by user id

    // Room state, in the order every client must apply it.
    std::vector<wb::Stroke> strokes_;
    std::vector<Note> notes_;  // z-order: back() is on top
    uint32_t nextNoteId_ = 1;
    uint32_t nextRank_ = 1;

    std::mt19937 rng_;
};
