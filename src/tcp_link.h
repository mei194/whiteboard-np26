// A framed, non-blocking TCP connection driven by the GLib main loop.
//
// Incoming bytes are split into frames (see protocol.h) and handed to onMsg.
// Outgoing frames are written immediately when possible; whatever the kernel
// does not accept is buffered and flushed when the socket becomes writable.
//
// Lifetime rule: on any error (or when the owner calls fail()), the link stops
// all I/O and calls onClose exactly once from an idle callback. The owner may
// destroy the link inside onClose, but never inside onMsg.
#pragma once

#include <glib.h>
#include <netinet/in.h>

#include <functional>
#include <string>

#include "protocol.h"

class TcpLink {
public:
    using MsgFn = std::function<void(wb::Msg, wb::Reader&)>;
    using CloseFn = std::function<void(const std::string& reason)>;

    // Takes ownership of a connected socket.
    TcpLink(int fd, MsgFn onMsg, CloseFn onClose);
    ~TcpLink();
    TcpLink(const TcpLink&) = delete;
    TcpLink& operator=(const TcpLink&) = delete;

    void send(wb::Msg type, const wb::Writer& payload);
    void sendFramed(const std::string& framedBytes);

    // Best effort: block up to timeoutMs until queued data is written.
    void flushBlocking(int timeoutMs);

    void fail(const std::string& reason);
    bool alive() const { return !failed_; }

    const sockaddr_in& peer() const { return peer_; }
    int fd() const { return fd_; }

private:
    static gboolean onReadable(gint fd, GIOCondition cond, gpointer self);
    static gboolean onWritable(gint fd, GIOCondition cond, gpointer self);
    static gboolean onFailIdle(gpointer self);
    void flush();
    void dispatch();
    void removeWatches();

    int fd_;
    sockaddr_in peer_{};
    MsgFn onMsg_;
    CloseFn onClose_;
    wb::FrameParser parser_;
    std::string out_;
    size_t outOff_ = 0;
    guint inWatch_ = 0;
    guint outWatch_ = 0;
    guint failIdle_ = 0;
    bool failed_ = false;
    std::string reason_;
};
