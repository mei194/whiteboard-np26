// The board window: a participant's view of a room.
//
// It owns the TCP link and the UDP socket to the room host, the client-side
// copy of the room state, renders it with Cairo and turns mouse input into
// protocol messages. The host's own board uses exactly the same code, over
// 127.0.0.1.
#pragma once

#include <gtk/gtk.h>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "protocol.h"
#include "room_state.h"
#include "tcp_link.h"
#include "udp_socket.h"

class Board {
public:
    using EndedFn = std::function<void(const std::string& reason)>;
    // The host left the room; iAmNext: this client must host it now.
    using HostLeftFn = std::function<void(bool iAmNext)>;

    // fd: connected TCP socket to the host. The Join is sent immediately.
    // onEnded is called (possibly from inside a GTK/GLib callback) when the
    // session is over; the owner should destroy the Board from an idle.
    Board(int fd, const std::string& name, const std::string& room,
          bool hosting, EndedFn onEnded, HostLeftFn onHostLeft);

    // Host migration: continue in the same window with a new host. The new
    // host re-sends the whole room after Welcome.
    void reconnect(int fd, bool hosting);

    // My copy of the room, for seeding a new Host.
    RoomState exportRoom() const;

    uint32_t myId() const { return myId_; }
    ~Board();
    Board(const Board&) = delete;
    Board& operator=(const Board&) = delete;

    // tool settings, written by the toolbar callbacks
    wb::Tool tool = wb::Tool::Pen;
    uint32_t penColor = 0x202020;
    float penWidth = 3.0f;
    float eraserWidth = 20.0f;

private:
    // A remote stroke in progress, assembled from UDP chunks (preview only).
    struct LiveStroke {
        uint32_t target = 0, color = 0;
        wb::Tool tool = wb::Tool::Pen;
        float width = 3;
        std::vector<wb::Point> pts;
        std::vector<uint8_t> have;  // which indices arrived
        std::vector<gint64> t;      // when each point arrived (monotonic us)
        size_t committed = 0;  // points already received as TCP parts
        size_t received = 0;
    };

    // A sticky note. Its strokes live in its own layer, in note coordinates.
    struct Note {
        uint32_t id = 0, creator = 0;
        wb::Point pos;  // top-left on the canvas
        uint32_t moveSeq = 0;
        std::vector<uint32_t> grabbers;  // users dragging it (TCP-confirmed)
        cairo_surface_t* layer = nullptr;
        Note();
        ~Note();
        Note(const Note&) = delete;
        Note& operator=(const Note&) = delete;
    };

    struct User {
        std::string name;
        uint32_t color = 0;
        uint32_t rank = 0;  // join order
        // live previews by stroke seq; dropped when the TCP stroke arrives
        std::map<uint32_t, LiveStroke> live;
        bool hasFinal = false;
        uint32_t finalSeq = 0;  // newest stroke of this user received via TCP
        // remote cursor (UDP)
        bool cursorVisible = false;
        wb::Point cursor;
        bool hasSeq = false;
        uint32_t lastSeq = 0;
        gint64 lastHeard = 0;  // monotonic us
        wb::CursorTool tool;   // what their cursor looks like
    };

    // --- TCP
    void onMessage(wb::Msg type, wb::Reader& r);
    void onWelcome(wb::Reader& r);
    void onLinkClosed(const std::string& reason);
    void sendStroke(const wb::Stroke& s);
    void sendPart(bool last);  // the points of current_ not sent over TCP yet
    void clearRoom();  // forget the room state (a new snapshot follows)
    void end(const std::string& reason);

    // --- UDP
    void startUdp(uint16_t hostUdpPort);
    void onUdp(const char* data, size_t len);
    void applyLiveChunk(User& u, const wb::LiveChunk& c);
    void sendHello();
    void sendCursorSoon();  // rate-limited, always delivers the latest state
    void sendCursorNow();
    void sendCursorBurst();
    static gboolean onTick(gpointer self);  // 1 Hz keepalive + housekeeping

    // --- notes
    Note* findNote(uint32_t id);
    Note* noteAt(double x, double y);  // topmost note under a canvas point
    void raiseNote(uint32_t id);
    bool predicting(const Note& n) const;  // am I moving it locally?
    void onNoteAdd(wb::Reader& r);
    void onNoteGrabbed(wb::Reader& r);
    void onNoteReleased(wb::Reader& r);
    void onNoteMove(wb::Reader& r);
    void onNoteRemoved(wb::Reader& r);
    void createNote();
    void deleteNote(uint32_t id);
    void startDrag(Note& n, double x, double y);
    void endDrag(double x, double y);
    void startStroke(uint32_t target, double x, double y);
    void updateHover(double x, double y);

    // --- 2x zoom view of one note (the only place to draw on notes)
    void openZoom(uint32_t id);
    void closeZoom();
    Note* zoomed();  // the zoomed note, or nullptr
    // Where the pointer is on the canvas: in the zoom view, the matching
    // point on the real note (so others see my cursor over that note).
    wb::Point canvasPointer(double x, double y);
    static gboolean onKey(GtkWidget* w, GdkEventKey* e, gpointer self);

    // --- rendering
    static gboolean onDraw(GtkWidget* w, cairo_t* cr, gpointer self);
    struct View { double scale = 1, ox = 0, oy = 0; };  // canvas -> widget px
    View view() const;
    void toCanvas(double& x, double& y) const;
    wb::CursorTool myTool() const;
    void toolChanged();
    static gboolean onWindowState(GtkWidget* w, GdkEventWindowState* e, gpointer self);
    static void onAreaResized(GtkWidget* w, GdkRectangle* a, gpointer self);
    static gboolean onSnapTimer(gpointer self);
    bool keep1x_ = true;     // canvas fits at 1:1: undo an automatic maximize
    bool placing_ = false;   // the window is just opening
    guint placingTimer_ = 0;
    guint snapTimer_ = 0;
    void paintScene(cairo_t* cr);
    void paintNote(cairo_t* cr, const Note& n);
    void paintZoom(cairo_t* cr, const Note& n);
    void paintNoteStrokes(cairo_t* cr, uint32_t noteId);  // vector, any scale
    // In-flight strokes are painted segment by segment in the order the
    // segments were drawn, so where strokes cross, the latest one is on top.
    void paintTargetOverlays(cairo_t* cr, uint32_t target, uint32_t bg);
    void commitToBase(const wb::Stroke& s);
    void commitToNote(const wb::Stroke& s);
    void updateStatus();

    // --- input
    static gboolean onPress(GtkWidget* w, GdkEventButton* e, gpointer self);
    static gboolean onMotion(GtkWidget* w, GdkEventMotion* e, gpointer self);
    static gboolean onRelease(GtkWidget* w, GdkEventButton* e, gpointer self);
    static gboolean onLeave(GtkWidget* w, GdkEventCrossing* e, gpointer self);
    static void onRealize(GtkWidget* w, gpointer self);
    static gboolean onDelete(GtkWidget* w, GdkEvent* e, gpointer self);
    void setMyCursor(double x, double y, bool onCanvas);
    void addPoint(double x, double y, bool force);
    void finishStroke();

    GtkWidget* buildToolbar();

    // widgets
    GtkWidget* window_ = nullptr;
    GtkWidget* area_ = nullptr;
    GtkWidget* status_ = nullptr;

    // session
    std::unique_ptr<TcpLink> link_;
    std::unique_ptr<UdpSocket> udp_;
    EndedFn onEnded_;
    HostLeftFn onHostLeft_;
    bool ended_ = false;
    bool migrating_ = false;    // HostLeaving received
    uint32_t successorId_ = 0;
    bool reconnected_ = false;  // the next Welcome starts a new session
    std::string name_;
    uint32_t myRank_ = 0;
    bool welcomed_ = false;
    bool hosting_;
    std::string room_;
    std::string endReason_;  // set by RoomClosed / Error before the link drops
    uint32_t myId_ = 0;
    uint32_t udpToken_ = 0;

    // UDP state
    guint tickTimer_ = 0;
    guint cursorTimer_ = 0;
    gint64 lastCursorSend_ = 0;
    uint32_t cursorSeq_ = 0;
    wb::Point myCursor_;
    bool myCursorOnCanvas_ = false;
    gint64 lastHelloAck_ = 0;
    double rttMs_ = -1;

    // room state (client copy)
    std::map<uint32_t, User> users_;
    cairo_surface_t* base_ = nullptr;  // all committed canvas strokes
    std::vector<wb::Stroke> strokes_;  // every committed stroke, in order
    std::vector<std::unique_ptr<Note>> notes_;  // z-order: back() on top

    // dragging a note (press anywhere on it)
    uint32_t dragNote_ = 0;  // 0 = not dragging
    wb::Point dragOff_;      // cursor - note pos at grab time

    uint32_t pressNote_ = 0;    // pressed on, not moved past the threshold yet
    wb::Point pressAt_;
    guint pressTimer_ = 0;      // drag starts when it fires (button held)
    void cancelPress();
    void beginPressDrag();
    static gboolean onPressHeld(gpointer p);

    uint32_t zoomNote_ = 0;     // note shown in the 2x view, 0 = none
    uint32_t hoverDelete_ = 0;  // note whose delete button is showing
    int pointerShape_ = 0;      // current mouse cursor shape (see updateHover)
    wb::Point screenPtr_;       // pointer in widget coordinates
    bool screenPtrIn_ = false;

    // local drawing
    bool drawing_ = false;
    wb::Stroke current_;
    std::vector<gint64> currentTimes_;  // when each point of current_ was added
    size_t partSentUpTo_ = 0;  // points of current_ already sent as TCP parts
    gint64 lastPartSent_ = 0;  // monotonic us
    size_t liveSentUpTo_ = 0;  // points of current_ already sent over UDP
    std::deque<size_t> liveHistory_;  // first new point of recent packets
    // stroke parts sent, not yet echoed, by (seq, first)
    using PartKey = std::pair<uint32_t, uint32_t>;
    std::map<PartKey, wb::Stroke> pending_;
    std::map<PartKey, std::vector<gint64>> pendingTimes_;  // their point times
    uint32_t nextSeq_ = 1;
};
