#include "board.h"

#include <pango/pangocairo.h>

#include <algorithm>
#include <cmath>

#include "log.h"
#include "net_util.h"

using wb::Msg;
using wb::Reader;
using wb::UMsg;
using wb::Writer;

namespace {

constexpr gint64 kCursorIntervalUs = 8000;      // <= 125 cursor packets/s
constexpr guint kTickMs = 1000;                 // keepalive period
constexpr gint64 kCursorStaleUs = 3500000;      // hide silent cursors
constexpr gint64 kUdpDeadUs = 3500000;          // "no UDP reply" warning
constexpr int kStateRepeats = 3;                // copies of state changes

void setSourceColor(cairo_t* cr, uint32_t rgb, double alpha = 1.0) {
    cairo_set_source_rgba(cr, ((rgb >> 16) & 0xFF) / 255.0,
                          ((rgb >> 8) & 0xFF) / 255.0, (rgb & 0xFF) / 255.0,
                          alpha);
}

constexpr uint32_t kCanvasBg = 0xFFFFFF;
constexpr uint32_t kNoteBg = 0xFFF27A;    // the (only) sticky-note yellow
constexpr uint32_t kNoteBarBg = 0xF4D646;

// Sets up the pen for a stroke. A layer (screenBg == nullptr) is erased for
// real (CLEAR operator -> transparent pixels); on screen, a preview of an
// eraser stroke is painted in the background color it will reveal.
void setupPen(cairo_t* cr, wb::Tool tool, uint32_t color, float width,
              const uint32_t* screenBg) {
    if (tool == wb::Tool::Eraser) {
        if (screenBg) {
            setSourceColor(cr, *screenBg);
        } else {
            cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
        }
    } else {
        setSourceColor(cr, color);
    }
    cairo_set_line_width(cr, width);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
}

void paintStroke(cairo_t* cr, const wb::Stroke& s, const uint32_t* screenBg) {
    if (s.pts.empty()) return;
    cairo_save(cr);
    setupPen(cr, s.tool, s.color, s.width, screenBg);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, s.pts[0].x, s.pts[0].y);
    if (s.pts.size() == 1) {
        cairo_line_to(cr, s.pts[0].x, s.pts[0].y);  // round cap -> a dot
    } else {
        for (size_t i = 1; i < s.pts.size(); ++i)
            cairo_line_to(cr, s.pts[i].x, s.pts[i].y);
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

// Preview: a polyline through the points that arrived. A gap left by lost
// datagrams becomes a straight segment until the TCP stroke replaces it.
template <typename Live>
void paintLive(cairo_t* cr, const Live& l, uint32_t screenBg) {
    cairo_save(cr);
    setupPen(cr, l.tool, l.color, l.width, &screenBg);
    bool started = false;
    for (size_t i = 0; i < l.pts.size(); ++i) {
        if (!l.have[i]) continue;
        if (!started) {
            cairo_move_to(cr, l.pts[i].x, l.pts[i].y);
            cairo_line_to(cr, l.pts[i].x, l.pts[i].y);  // a lone point -> dot
            started = true;
        } else {
            cairo_line_to(cr, l.pts[i].x, l.pts[i].y);
        }
    }
    cairo_stroke(cr);
    cairo_restore(cr);
}

// Arrow pointer + name tag in the user's color.
void paintCursor(cairo_t* cr, wb::Point p, uint32_t color,
                 const std::string& name) {
    cairo_save(cr);
    cairo_translate(cr, std::round(p.x), std::round(p.y));

    static const double arrow[][2] = {{0, 0},   {0, 17},  {4.5, 13},  {7.5, 19.5},
                                      {10, 18.5}, {7, 12}, {12.5, 12}};
    cairo_move_to(cr, arrow[0][0], arrow[0][1]);
    for (auto& a : arrow) cairo_line_to(cr, a[0], a[1]);
    cairo_close_path(cr);
    setSourceColor(cr, color);
    cairo_fill_preserve(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_stroke(cr);

    PangoLayout* layout = pango_cairo_create_layout(cr);
    PangoFontDescription* font = pango_font_description_from_string("Sans Bold 9");
    pango_layout_set_font_description(layout, font);
    pango_font_description_free(font);
    pango_layout_set_text(layout, name.c_str(), -1);
    int tw, th;
    pango_layout_get_pixel_size(layout, &tw, &th);
    double bx = 12, by = 19, pad = 4, r = 4;
    double w = tw + 2 * pad, h = th + 2;
    cairo_new_sub_path(cr);
    cairo_arc(cr, bx + w - r, by + r, r, -G_PI / 2, 0);
    cairo_arc(cr, bx + w - r, by + h - r, r, 0, G_PI / 2);
    cairo_arc(cr, bx + r, by + h - r, r, G_PI / 2, G_PI);
    cairo_arc(cr, bx + r, by + r, r, G_PI, 3 * G_PI / 2);
    cairo_close_path(cr);
    setSourceColor(cr, color);
    cairo_fill(cr);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_move_to(cr, bx + pad, by + 1);
    pango_cairo_show_layout(cr, layout);
    g_object_unref(layout);
    cairo_restore(cr);
}

wb::Point clampToCanvas(double x, double y) {
    return wb::clampToCanvas({float(x), float(y)});
}

bool insideCanvas(double x, double y) {
    return x >= 0 && y >= 0 && x < wb::kCanvasW && y < wb::kCanvasH;
}

struct PenColor {
    const char* name;
    uint32_t rgb;
};
const PenColor kPenColors[] = {{"Black", 0x202020}, {"Red", 0xD62828},
                               {"Blue", 0x1D4ED8}, {"Green", 0x2E8B57},
                               {"Orange", 0xF77F00}, {"Purple", 0x7B2CBF}};

struct PenWidth {
    const char* name;
    float width;
};
const PenWidth kPenWidths[] = {{"Fine", 1.5f}, {"Medium", 3.0f},
                               {"Bold", 6.0f}, {"Marker", 12.0f}};
// The size menu picks the eraser size too (same index).
const float kEraserWidths[] = {10.0f, 20.0f, 40.0f, 80.0f};

}  // namespace

Board::Board(int fd, const std::string& name, const std::string& room,
             bool hosting, EndedFn onEnded, HostLeftFn onHostLeft)
    : onEnded_(std::move(onEnded)),
      onHostLeft_(std::move(onHostLeft)),
      name_(name),
      hosting_(hosting),
      room_(room) {
    // Canvas layer: committed strokes are drawn into it once. It starts
    // transparent (the white background is painted below it) so an eraser
    // stroke can simply clear pixels.
    base_ = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, wb::kCanvasW,
                                       wb::kCanvasH);

    window_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window_), ("Whiteboard - room " + room).c_str());
    gtk_window_set_resizable(GTK_WINDOW(window_), FALSE);
    g_signal_connect(window_, "delete-event", G_CALLBACK(onDelete), this);

    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(window_), vbox);
    gtk_box_pack_start(GTK_BOX(vbox), buildToolbar(), FALSE, FALSE, 0);

    area_ = gtk_drawing_area_new();
    gtk_widget_set_size_request(area_, wb::kCanvasW, wb::kCanvasH);
    gtk_widget_set_halign(area_, GTK_ALIGN_START);
    gtk_widget_set_valign(area_, GTK_ALIGN_START);
    gtk_widget_add_events(area_, GDK_BUTTON_PRESS_MASK |
                                     GDK_BUTTON_RELEASE_MASK |
                                     GDK_POINTER_MOTION_MASK |
                                     GDK_LEAVE_NOTIFY_MASK);
    g_signal_connect(area_, "draw", G_CALLBACK(onDraw), this);
    g_signal_connect(area_, "button-press-event", G_CALLBACK(onPress), this);
    g_signal_connect(area_, "motion-notify-event", G_CALLBACK(onMotion), this);
    g_signal_connect(area_, "button-release-event", G_CALLBACK(onRelease), this);
    g_signal_connect(area_, "leave-notify-event", G_CALLBACK(onLeave), this);
    g_signal_connect(area_, "realize", G_CALLBACK(onRealize), this);
    gtk_box_pack_start(GTK_BOX(vbox), area_, FALSE, FALSE, 0);

    link_ = std::make_unique<TcpLink>(
        fd, [this](Msg t, Reader& r) { onMessage(t, r); },
        [this](const std::string& why) { onLinkClosed(why); });

    Writer w;
    w.str(room).str(name).u32(0);
    link_->send(Msg::Join, w);

    updateStatus();
    gtk_widget_show_all(window_);
}

// ---------------------------------------------------------- host migration
void Board::reconnect(int fd, bool hosting) {
    if (tickTimer_) g_source_remove(tickTimer_);
    if (cursorTimer_) g_source_remove(cursorTimer_);
    tickTimer_ = cursorTimer_ = 0;
    udp_.reset();
    link_.reset();
    hosting_ = hosting;
    welcomed_ = false;
    migrating_ = false;
    reconnected_ = true;
    endReason_.clear();
    lastHelloAck_ = 0;
    link_ = std::make_unique<TcpLink>(
        fd, [this](Msg t, Reader& r) { onMessage(t, r); },
        [this](const std::string& why) { onLinkClosed(why); });
    Writer w;
    w.str(room_).str(name_).u32(myRank_);  // keep my place in line
    link_->send(Msg::Join, w);
    updateStatus();
}

void Board::clearRoom() {
    users_.clear();
    notes_.clear();
    strokes_.clear();
    cairo_t* cr = cairo_create(base_);
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(cr);
    cairo_destroy(cr);
    dragNote_ = 0;
}

RoomState Board::exportRoom() const {
    RoomState st;
    st.strokes = strokes_;
    for (const auto& n : notes_)
        st.notes.push_back({n->id, n->creator, n->moveSeq, n->pos});
    for (const auto& [id, u] : users_) st.maxRank = std::max(st.maxRank, u.rank);
    return st;
}

// Sends a finished stroke, or keeps it for the next host if there is no
// host right now. It stays in pending_ until the host echoes it.
void Board::sendStroke(const wb::Stroke& s) {
    if (!link_ || !welcomed_ || migrating_) return;
    Writer w;
    wb::writeStrokeBody(w, s);
    link_->send(Msg::Stroke, w);
}

Board::~Board() {
    if (tickTimer_) g_source_remove(tickTimer_);
    if (cursorTimer_) g_source_remove(cursorTimer_);
    udp_.reset();
    link_.reset();
    if (window_) gtk_widget_destroy(window_);
    if (base_) cairo_surface_destroy(base_);
}

// ------------------------------------------------------------------ toolbar
GtkWidget* Board::buildToolbar() {
    GtkWidget* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_widget_set_margin_start(bar, 8);
    gtk_widget_set_margin_end(bar, 8);
    gtk_widget_set_margin_top(bar, 6);
    gtk_widget_set_margin_bottom(bar, 6);

    // Color swatches: radio buttons whose child is a small painted square.
    GSList* group = nullptr;
    for (const PenColor& c : kPenColors) {
        GtkWidget* b = gtk_radio_button_new(group);
        group = gtk_radio_button_get_group(GTK_RADIO_BUTTON(b));
        gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(b), FALSE);
        gtk_widget_set_tooltip_text(b, c.name);
        GtkWidget* sw = gtk_drawing_area_new();
        gtk_widget_set_size_request(sw, 18, 18);
        g_object_set_data(G_OBJECT(sw), "rgb", GUINT_TO_POINTER(c.rgb));
        g_signal_connect(sw, "draw",
                         G_CALLBACK(+[](GtkWidget* w, cairo_t* cr, gpointer) {
                             uint32_t rgb = GPOINTER_TO_UINT(
                                 g_object_get_data(G_OBJECT(w), "rgb"));
                             setSourceColor(cr, rgb);
                             cairo_paint(cr);
                             return FALSE;
                         }),
                         nullptr);
        gtk_container_add(GTK_CONTAINER(b), sw);
        g_object_set_data(G_OBJECT(b), "rgb", GUINT_TO_POINTER(c.rgb));
        g_signal_connect(b, "toggled",
                         G_CALLBACK(+[](GtkToggleButton* t, gpointer self) {
                             if (!gtk_toggle_button_get_active(t)) return;
                             static_cast<Board*>(self)->penColor =
                                 GPOINTER_TO_UINT(
                                     g_object_get_data(G_OBJECT(t), "rgb"));
                         }),
                         this);
        gtk_box_pack_start(GTK_BOX(bar), b, FALSE, FALSE, 0);
    }

    // Eraser: one more member of the same radio group.
    GtkWidget* eraser = gtk_radio_button_new_with_label(group, "Eraser");
    gtk_toggle_button_set_mode(GTK_TOGGLE_BUTTON(eraser), FALSE);
    gtk_widget_set_tooltip_text(eraser, "Erase (size from the menu)");
    g_signal_connect(eraser, "toggled",
                     G_CALLBACK(+[](GtkToggleButton* t, gpointer self) {
                         auto* b = static_cast<Board*>(self);
                         b->tool = gtk_toggle_button_get_active(t)
                                       ? wb::Tool::Eraser : wb::Tool::Pen;
                         gtk_widget_queue_draw(b->area_);
                     }),
                     this);
    gtk_box_pack_start(GTK_BOX(bar), eraser, FALSE, FALSE, 0);

    GtkWidget* note = gtk_button_new_with_label("+ Sticky note");
    gtk_widget_set_tooltip_text(note, "Add a sticky note (drag it by its top bar)");
    g_signal_connect(note, "clicked", G_CALLBACK(+[](GtkButton*, gpointer self) {
                         static_cast<Board*>(self)->createNote();
                     }),
                     this);
    gtk_box_pack_start(GTK_BOX(bar), gtk_separator_new(GTK_ORIENTATION_VERTICAL),
                       FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(bar), note, FALSE, FALSE, 0);

    GtkWidget* width = gtk_combo_box_text_new();
    for (const PenWidth& p : kPenWidths)
        gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(width), p.name);
    gtk_combo_box_set_active(GTK_COMBO_BOX(width), 1);
    g_signal_connect(width, "changed",
                     G_CALLBACK(+[](GtkComboBox* c, gpointer self) {
                         int i = gtk_combo_box_get_active(c);
                         if (i < 0) return;
                         static_cast<Board*>(self)->penWidth = kPenWidths[i].width;
                         static_cast<Board*>(self)->eraserWidth = kEraserWidths[i];
                     }),
                     this);
    gtk_box_pack_start(GTK_BOX(bar), gtk_separator_new(GTK_ORIENTATION_VERTICAL),
                       FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(bar), width, FALSE, FALSE, 0);

    status_ = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(status_), 1.0f);
    gtk_box_pack_end(GTK_BOX(bar), status_, TRUE, TRUE, 0);
    return bar;
}

void Board::updateStatus() {
    std::string s = "Room " + room_;
    if (migrating_) {
        s += "  ·  the host left, switching to the new host…";
    } else if (!welcomed_) {
        s += reconnected_ ? "  ·  connecting to the new host…" : "  ·  connecting…";
    } else {
        s += "  ·  " + std::to_string(users_.size()) +
             (users_.size() == 1 ? " user" : " users");
        gint64 now = g_get_monotonic_time();
        if (lastHelloAck_ == 0 || now - lastHelloAck_ > kUdpDeadUs) {
            s += "  ·  UDP: no reply";
        } else {
            char buf[48];
            std::snprintf(buf, sizeof buf, "  ·  UDP RTT %.1f ms", rttMs_);
            s += buf;
        }
    }
    if (hosting_) s += "  ·  you are the host";
    gtk_label_set_text(GTK_LABEL(status_), s.c_str());
}

// --------------------------------------------------------------------- TCP
void Board::onMessage(Msg type, Reader& r) {
    switch (type) {
        case Msg::Welcome:
            onWelcome(r);
            break;
        case Msg::Error:
            endReason_ = r.str(1024);
            break;
        case Msg::RoomClosed:
            endReason_ = r.str(1024);
            if (endReason_.empty()) endReason_ = "The room was closed.";
            break;
        case Msg::UserJoin: {
            uint32_t id = r.u32();
            User u;
            u.color = r.u32();
            u.rank = r.u32();
            u.name = r.str(wb::kMaxNameLen);
            if (!r.ok()) return link_->fail("malformed UserJoin");
            if (id == myId_) myRank_ = u.rank;
            users_[id] = u;
            break;
        }
        case Msg::UserLeave: {
            uint32_t id = r.u32();
            if (!r.ok()) return link_->fail("malformed UserLeave");
            users_.erase(id);
            gtk_widget_queue_draw(area_);  // remove the cursor
            break;
        }
        case Msg::StrokeAdd: {
            wb::Stroke s;
            if (!wb::readStrokeFull(r, s)) return link_->fail("malformed StrokeAdd");
            if (s.author == myId_) pending_.erase(s.seq);  // TCP truth arrived
            auto it = users_.find(s.author);
            if (it != users_.end()) {
                // The exact stroke replaces the UDP preview. A user's strokes
                // arrive in order, so every older preview is obsolete too.
                User& u = it->second;
                auto lv = u.live.find(s.seq);
                if (lv != u.live.end())
                    WBLOG("board: stroke %u:%u final %zu pts, preview had %zu",
                          s.author, s.seq, s.pts.size(), lv->second.received);
                u.live.erase(u.live.begin(), u.live.upper_bound(s.seq));
                u.hasFinal = true;
                u.finalSeq = s.seq;
            }
            if (s.target == 0) commitToBase(s);
            else commitToNote(s);
            strokes_.push_back(std::move(s));  // replica, in host order
            gtk_widget_queue_draw(area_);
            break;
        }
        case Msg::HostLeaving:
            successorId_ = r.u32();
            if (!r.ok()) return link_->fail("malformed HostLeaving");
            migrating_ = true;  // the link closes next; see onLinkClosed
            dragNote_ = 0;
            break;
        case Msg::NoteAdd: onNoteAdd(r); break;
        case Msg::NoteGrabbed: onNoteGrabbed(r); break;
        case Msg::NoteReleased: onNoteReleased(r); break;
        default:
            WBLOG("board: ignoring message %u", unsigned(type));
            return;
    }
    updateStatus();
}

void Board::onWelcome(Reader& r) {
    myId_ = r.u32();
    udpToken_ = r.u32();
    uint16_t udpPort = r.u16();
    uint16_t w = r.u16(), h = r.u16();
    r.u32();  // my color
    std::string room = r.str(wb::kMaxRoomCodeLen);
    if (!r.ok() || w != wb::kCanvasW || h != wb::kCanvasH)
        return link_->fail("incompatible host");
    room_ = room;
    if (reconnected_) {
        // A new host: the snapshot that follows rebuilds everything. Clearing
        // here (not at reconnect time) avoids a visible blank frame.
        clearRoom();
        reconnected_ = false;
    }
    welcomed_ = true;
    startUdp(udpPort);
    // Strokes the previous host never confirmed: hand them to this one.
    for (auto& [seq, s] : pending_) sendStroke(s);
}

void Board::onLinkClosed(const std::string& reason) {
    if (migrating_ && onHostLeft_) {
        bool iAmNext = successorId_ == myId_;
        WBLOG("board: host left, %s", iAmNext ? "I am the new host" : "re-joining");
        updateStatus();
        onHostLeft_(iAmNext);  // may call reconnect() (destroys the link)
        return;
    }
    std::string why = endReason_;
    if (why.empty())
        why = welcomed_ ? "Lost connection to the host (" + reason + ")."
                        : "Could not join the room (" + reason + ").";
    end(why);
}

void Board::end(const std::string& reason) {
    if (ended_) return;
    ended_ = true;
    if (onEnded_) onEnded_(reason);
}

// --------------------------------------------------------------------- UDP
void Board::startUdp(uint16_t hostUdpPort) {
    // The host's UDP endpoint: same IP as the TCP connection.
    sockaddr_in host = link_->peer();
    host.sin_port = htons(hostUdpPort);

    udp_ = std::make_unique<UdpSocket>(
        [this](const char* d, size_t n, const sockaddr_in&) { onUdp(d, n); });
    std::string err;
    if (!udp_->open(0, err) || !udp_->connectTo(host, err)) {
        WBLOG("board: UDP unavailable: %s", err.c_str());
        udp_.reset();  // TCP still works; cursors just won't show
        return;
    }
    WBLOG("board: UDP %u -> %s", udp_->port(), net::toString(host).c_str());
    sendHello();
    tickTimer_ = g_timeout_add(kTickMs, &Board::onTick, this);
}

void Board::sendHello() {
    if (!udp_) return;
    Writer w = wb::udpPacket(UMsg::Hello);
    // Stamp = our clock in microseconds (low 32 bits); echoed back for RTT.
    w.u32(myId_).u32(udpToken_).u32(uint32_t(g_get_monotonic_time()));
    udp_->send(w.bytes());
}

gboolean Board::onTick(gpointer p) {
    auto* self = static_cast<Board*>(p);
    // Keepalive: refreshes the host's NAT/port mapping and measures RTT.
    self->sendHello();
    // Re-send our cursor state so a lost "pointer left" packet heals itself.
    self->sendCursorNow();
    // Hide cursors of users we have not heard from in a while.
    gint64 now = g_get_monotonic_time();
    bool changed = false;
    for (auto& [id, u] : self->users_) {
        if (u.cursorVisible && now - u.lastHeard > kCursorStaleUs) {
            u.cursorVisible = false;
            changed = true;
        }
    }
    if (changed) gtk_widget_queue_draw(self->area_);
    self->updateStatus();
    return G_SOURCE_CONTINUE;
}

void Board::sendCursorSoon() {
    if (!udp_) return;
    gint64 wait = lastCursorSend_ + kCursorIntervalUs - g_get_monotonic_time();
    if (wait <= 0) {
        sendCursorNow();
    } else if (!cursorTimer_) {
        // Throttled: send the then-latest position when the interval ends.
        cursorTimer_ = g_timeout_add(
            guint((wait + 999) / 1000),
            +[](gpointer s) -> gboolean {
                auto* self = static_cast<Board*>(s);
                self->cursorTimer_ = 0;
                self->sendCursorNow();
                return G_SOURCE_REMOVE;
            },
            this);
    }
}

void Board::sendCursorNow() {
    if (!udp_) return;
    if (cursorTimer_) {
        g_source_remove(cursorTimer_);
        cursorTimer_ = 0;
    }
    uint8_t flags = myCursorOnCanvas_ ? wb::cursor::kOnCanvas : 0;
    auto packet = [&](const wb::LiveChunk* chunk) {
        Writer w = wb::udpPacket(UMsg::Cursor);
        w.u32(myId_).u32(udpToken_).u32(++cursorSeq_);
        w.f32(myCursor_.x).f32(myCursor_.y);
        w.u8(chunk ? flags | wb::cursor::kDrawing : flags);
        if (chunk) wb::writeLiveChunk(w, *chunk);
        udp_->send(w.bytes());
    };

    const auto& pts = current_.pts;
    if (!drawing_ || pts.empty()) {
        packet(nullptr);
    } else {
        // New points plus everything the previous kLiveRedundantPackets
        // packets carried as new; split into several datagrams if needed.
        size_t from = liveHistory_.empty() ? liveSentUpTo_ : liveHistory_.front();
        wb::LiveChunk c;
        c.strokeSeq = current_.seq;
        c.target = current_.target;
        c.tool = current_.tool;
        c.color = current_.color;
        c.width = current_.width;
        do {
            size_t n = std::min<size_t>(pts.size() - from, wb::kMaxLivePoints);
            c.first = uint32_t(from);
            c.pts.assign(pts.begin() + long(from), pts.begin() + long(from + n));
            packet(&c);
            from += n;
        } while (from < pts.size());
        if (pts.size() > liveSentUpTo_) {  // this packet carried new points
            liveHistory_.push_back(liveSentUpTo_);
            if (liveHistory_.size() > wb::kLiveRedundantPackets)
                liveHistory_.pop_front();
            liveSentUpTo_ = pts.size();
        }
    }
    lastCursorSend_ = g_get_monotonic_time();
}

void Board::onUdp(const char* data, size_t len) {
    Reader r(data, len);
    if (r.u32() != wb::kUdpMagic) return;
    auto type = static_cast<UMsg>(r.u8());
    switch (type) {
        case UMsg::HelloAck: {
            uint32_t stamp = r.u32();
            if (!r.ok()) return;
            gint64 now = g_get_monotonic_time();
            rttMs_ = double(uint32_t(now) - stamp) / 1000.0;
            lastHelloAck_ = now;
            break;
        }
        case UMsg::CursorRelay: {
            uint32_t id = r.u32();
            uint32_t seq = r.u32();
            wb::Point p{r.f32(), r.f32()};
            uint8_t flags = r.u8();
            if (!r.ok() || !wb::finitePoint(p)) return;
            wb::LiveChunk chunk;
            bool hasChunk = (flags & wb::cursor::kDrawing) != 0;
            if (hasChunk && !wb::readLiveChunk(r, chunk)) return;
            auto it = users_.find(id);
            if (it == users_.end() || id == myId_) return;
            User& u = it->second;
            if (u.hasSeq && !wb::seqNewer(seq, u.lastSeq)) return;  // stale
            u.hasSeq = true;
            u.lastSeq = seq;
            u.lastHeard = g_get_monotonic_time();
            u.cursor = p;
            u.cursorVisible = (flags & wb::cursor::kOnCanvas) != 0;
            if (hasChunk) applyLiveChunk(u, chunk);
            gtk_widget_queue_draw(area_);
            break;
        }
        case UMsg::NoteMove:
            onNoteMove(r);
            break;
        default:
            break;
    }
}

void Board::applyLiveChunk(User& u, const wb::LiveChunk& c) {
    // Already final (the TCP stroke beat this late datagram): ignore.
    if (u.hasFinal && !wb::seqNewer(c.strokeSeq, u.finalSeq)) return;
    LiveStroke& l = u.live[c.strokeSeq];
    l.target = c.target;
    l.tool = c.tool;
    l.color = c.color & 0xFFFFFF;
    l.width = std::clamp(c.width, wb::kMinPenWidth, wb::kMaxPenWidth);
    size_t end = size_t(c.first) + c.pts.size();
    if (l.pts.size() < end) {
        l.pts.resize(end);
        l.have.resize(end, 0);
    }
    for (size_t i = 0; i < c.pts.size(); ++i) {
        size_t k = c.first + i;
        if (!l.have[k]) {
            l.have[k] = 1;
            ++l.received;
        }
        l.pts[k] = c.pts[i];
    }
}

// ------------------------------------------------------------ sticky notes
Board::Note::Note() {
    layer = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, int(wb::kNoteSize),
                                       int(wb::kNoteSize));
}
Board::Note::~Note() { cairo_surface_destroy(layer); }

Board::Note* Board::findNote(uint32_t id) {
    for (auto& n : notes_)
        if (n->id == id) return n.get();
    return nullptr;
}

Board::Note* Board::noteAt(double x, double y) {
    for (auto it = notes_.rbegin(); it != notes_.rend(); ++it) {
        const Note& n = **it;
        if (x >= n.pos.x && x < n.pos.x + wb::kNoteSize && y >= n.pos.y &&
            y < n.pos.y + wb::kNoteSize)
            return it->get();
    }
    return nullptr;
}

void Board::raiseNote(uint32_t id) {
    auto it = std::find_if(notes_.begin(), notes_.end(),
                           [id](const auto& n) { return n->id == id; });
    if (it == notes_.end()) return;
    auto n = std::move(*it);
    notes_.erase(it);
    notes_.push_back(std::move(n));
}

// While I am the only one holding a note (or my grab is not confirmed yet),
// it follows my cursor locally with zero latency and host updates for it are
// ignored. As soon as someone else also holds it, the host's midpoint wins.
bool Board::predicting(const Note& n) const {
    for (uint32_t u : n.grabbers)
        if (u != myId_) return false;
    if (dragNote_ == n.id) return true;
    // Released by me but not yet confirmed: keep my position until the
    // authoritative NoteReleased arrives (avoids a jump back to a stale one).
    return !n.grabbers.empty();
}

void Board::onNoteAdd(Reader& r) {
    auto n = std::make_unique<Note>();
    n->id = r.u32();
    n->creator = r.u32();
    n->moveSeq = r.u32();
    n->pos = {r.f32(), r.f32()};
    if (!r.ok() || !wb::finitePoint(n->pos)) return link_->fail("malformed NoteAdd");
    if (findNote(n->id)) return;
    notes_.push_back(std::move(n));
    gtk_widget_queue_draw(area_);
}

void Board::onNoteGrabbed(Reader& r) {
    uint32_t id = r.u32(), user = r.u32();
    if (!r.ok()) return link_->fail("malformed NoteGrabbed");
    Note* n = findNote(id);
    if (!n) return;
    if (std::find(n->grabbers.begin(), n->grabbers.end(), user) == n->grabbers.end())
        n->grabbers.push_back(user);
    raiseNote(id);
    gtk_widget_queue_draw(area_);
}

void Board::onNoteReleased(Reader& r) {
    uint32_t id = r.u32(), user = r.u32(), seq = r.u32();
    wb::Point pos{r.f32(), r.f32()};
    if (!r.ok() || !wb::finitePoint(pos)) return link_->fail("malformed NoteReleased");
    Note* n = findNote(id);
    if (!n) return;
    n->grabbers.erase(std::remove(n->grabbers.begin(), n->grabbers.end(), user),
                      n->grabbers.end());
    if (!wb::seqNewer(n->moveSeq, seq)) {  // TCP: authoritative position
        n->moveSeq = seq;
        n->pos = pos;
    }
    // Still dragging it myself (someone else let go): continue from here.
    if (dragNote_ == id) dragOff_ = {myCursor_.x - n->pos.x, myCursor_.y - n->pos.y};
    gtk_widget_queue_draw(area_);
}

void Board::onNoteMove(Reader& r) {
    uint32_t id = r.u32(), seq = r.u32();
    wb::Point pos{r.f32(), r.f32()};
    if (!r.ok() || !wb::finitePoint(pos)) return;
    Note* n = findNote(id);
    if (!n || !wb::seqNewer(seq, n->moveSeq)) return;  // unknown or stale
    n->moveSeq = seq;
    if (predicting(*n)) return;  // my local position is ahead of the host's
    n->pos = wb::clampNotePos(pos);
    gtk_widget_queue_draw(area_);
}

void Board::createNote() {
    if (!welcomed_ || migrating_) return;
    // Near the middle, nudged so that several new notes do not stack exactly.
    static unsigned k = 0;
    ++k;
    float x = wb::kCanvasW / 2.0f - wb::kNoteSize / 2 + float(int(k % 7) - 3) * 26;
    float y = wb::kCanvasH / 2.0f - wb::kNoteSize / 2 + float(int(k % 5) - 2) * 22;
    Writer w;
    w.f32(x).f32(y);
    link_->send(Msg::NoteCreate, w);
}

void Board::updateHoverCursor(double x, double y) {
    Note* n = dragNote_ ? nullptr : noteAt(x, y);
    bool bar = dragNote_ || (n && y < n->pos.y + wb::kNoteBar);
    if (bar == hoverBar_) return;
    hoverBar_ = bar;
    GdkWindow* win = gtk_widget_get_window(area_);
    GdkCursor* c = bar ? gdk_cursor_new_from_name(gdk_window_get_display(win), "move")
                       : nullptr;
    gdk_window_set_cursor(win, c);
    if (c) g_object_unref(c);
}

// ---------------------------------------------------------------- rendering
void Board::commitToNote(const wb::Stroke& s) {
    Note* n = findNote(s.target);
    if (!n) return;
    cairo_t* cr = cairo_create(n->layer);
    cairo_rectangle(cr, 0, wb::kNoteBar, wb::kNoteSize, wb::kNoteSize - wb::kNoteBar);
    cairo_clip(cr);               // strokes stay below the drag bar
    paintStroke(cr, s, nullptr);  // eraser clears -> the yellow shows again
    cairo_destroy(cr);
}

void Board::commitToBase(const wb::Stroke& s) {
    cairo_t* cr = cairo_create(base_);
    paintStroke(cr, s, nullptr);  // pen paints, eraser clears pixels
    cairo_destroy(cr);
}

gboolean Board::onDraw(GtkWidget*, cairo_t* cr, gpointer p) {
    auto* self = static_cast<Board*>(p);
    setSourceColor(cr, kCanvasBg);
    cairo_paint(cr);
    cairo_set_source_surface(cr, self->base_, 0, 0);
    cairo_paint(cr);
    // Canvas strokes in flight, below the notes.
    self->paintTargetOverlays(cr, 0, kCanvasBg);
    // Notes, bottom to top, each with its own strokes in flight.
    for (auto& n : self->notes_) self->paintNote(cr, *n);
    // Eraser size ring under our own pointer.
    if (self->tool == wb::Tool::Eraser && self->myCursorOnCanvas_) {
        cairo_arc(cr, self->myCursor_.x, self->myCursor_.y,
                  self->eraserWidth / 2, 0, 2 * G_PI);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
    }
    // Remote cursors on top of everything.
    for (auto& [id, u] : self->users_)
        if (id != self->myId_ && u.cursorVisible)
            paintCursor(cr, u.cursor, u.color, u.name);
    return FALSE;
}

// Strokes that are not in a layer yet, for one target (0 = canvas):
// my pending + current strokes and other users' UDP previews.
void Board::paintTargetOverlays(cairo_t* cr, uint32_t target, uint32_t bg) {
    for (auto& [seq, s] : pending_)
        if (s.target == target) paintStroke(cr, s, &bg);
    if (drawing_ && current_.target == target) paintStroke(cr, current_, &bg);
    for (auto& [id, u] : users_)
        for (auto& [seq, l] : u.live)
            if (l.target == target) paintLive(cr, l, bg);
}

void Board::paintNote(cairo_t* cr, const Note& n) {
    const double S = wb::kNoteSize, B = wb::kNoteBar;
    cairo_save(cr);
    cairo_translate(cr, std::round(n.pos.x), std::round(n.pos.y));
    // shadow
    cairo_set_source_rgba(cr, 0, 0, 0, 0.16);
    cairo_rectangle(cr, 3, 4, S, S);
    cairo_fill(cr);
    // paper + drag bar with a grip
    setSourceColor(cr, kNoteBg);
    cairo_rectangle(cr, 0, 0, S, S);
    cairo_fill(cr);
    setSourceColor(cr, kNoteBarBg);
    cairo_rectangle(cr, 0, 0, S, B);
    cairo_fill(cr);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.28);
    for (int i = -1; i <= 1; ++i) {
        cairo_rectangle(cr, S / 2 - 14, B / 2 + i * 4 - 0.5, 28, 1);
    }
    cairo_fill(cr);
    // outline in the color of whoever is dragging it
    if (!n.grabbers.empty()) {
        auto u = users_.find(n.grabbers.front());
        setSourceColor(cr, u != users_.end() ? u->second.color : 0x888888);
        cairo_set_line_width(cr, 2);
        cairo_rectangle(cr, 1, 1, S - 2, S - 2);
        cairo_stroke(cr);
    }
    // contents
    cairo_rectangle(cr, 0, B, S, S - B);
    cairo_clip(cr);
    cairo_set_source_surface(cr, n.layer, 0, 0);
    cairo_paint(cr);
    paintTargetOverlays(cr, n.id, kNoteBg);
    cairo_restore(cr);
}

// -------------------------------------------------------------------- input
void Board::onRealize(GtkWidget* w, gpointer) {
    // Deliver every motion event instead of one per frame: smoother strokes.
    gdk_window_set_event_compression(gtk_widget_get_window(w), FALSE);
}

void Board::setMyCursor(double x, double y, bool onCanvas) {
    bool left = myCursorOnCanvas_ && !onCanvas;
    myCursor_ = clampToCanvas(x, y);
    myCursorOnCanvas_ = onCanvas;
    if (tool == wb::Tool::Eraser) gtk_widget_queue_draw(area_);  // size ring
    if (left)
        sendCursorBurst();  // a state change, not just a position: repeat it
    else
        sendCursorSoon();
}

// Positions are superseded by the next packet, but a state change (pointer
// left, pen up) is not, so it is sent kStateRepeats times (fresh seq each);
// the 1 Hz refresh is the last line of defense.
void Board::sendCursorBurst() {
    for (int i = 0; i < kStateRepeats; ++i) sendCursorNow();
}

gboolean Board::onPress(GtkWidget*, GdkEventButton* e, gpointer p) {
    auto* self = static_cast<Board*>(p);
    if (e->button != 1 || e->type != GDK_BUTTON_PRESS || !self->welcomed_ ||
        self->migrating_ || self->drawing_ || self->dragNote_)
        return TRUE;
    Note* hit = self->noteAt(e->x, e->y);
    if (hit && e->y < hit->pos.y + wb::kNoteBar) {
        // Drag bar: grab the note.
        self->dragNote_ = hit->id;
        self->dragOff_ = {float(e->x) - hit->pos.x, float(e->y) - hit->pos.y};
        Writer w;
        w.u32(hit->id).f32(self->dragOff_.x).f32(self->dragOff_.y);
        self->link_->send(Msg::NoteGrab, w);
        self->raiseNote(hit->id);
        self->setMyCursor(e->x, e->y, insideCanvas(e->x, e->y));
        gtk_widget_queue_draw(self->area_);
        return TRUE;
    }
    self->drawing_ = true;
    self->current_ = wb::Stroke{};
    self->current_.author = self->myId_;
    self->current_.seq = self->nextSeq_++;
    self->current_.target = hit ? hit->id : 0;  // on a note: a note stroke
    self->current_.tool = self->tool;
    self->current_.color = self->penColor;
    self->current_.width =
        self->tool == wb::Tool::Eraser ? self->eraserWidth : self->penWidth;
    self->liveSentUpTo_ = 0;
    self->liveHistory_.clear();
    self->addPoint(e->x, e->y, true);
    self->setMyCursor(e->x, e->y, insideCanvas(e->x, e->y));
    return TRUE;
}

gboolean Board::onMotion(GtkWidget*, GdkEventMotion* e, gpointer p) {
    auto* self = static_cast<Board*>(p);
    if (self->drawing_) self->addPoint(e->x, e->y, false);
    if (self->dragNote_) {
        Note* n = self->findNote(self->dragNote_);
        if (n && self->predicting(*n)) {
            wb::Point c = clampToCanvas(e->x, e->y);
            n->pos = wb::clampNotePos({c.x - self->dragOff_.x, c.y - self->dragOff_.y});
            gtk_widget_queue_draw(self->area_);
        }
    }
    self->updateHoverCursor(e->x, e->y);
    // The host moves the note from these same cursor packets.
    self->setMyCursor(e->x, e->y, insideCanvas(e->x, e->y));
    return TRUE;
}

gboolean Board::onLeave(GtkWidget*, GdkEventCrossing* e, gpointer p) {
    auto* self = static_cast<Board*>(p);
    // While a button is held GTK keeps sending motion (implicit grab), and
    // onMotion decides visibility from the coordinates.
    if (!self->drawing_ && !self->dragNote_) self->setMyCursor(e->x, e->y, false);
    return FALSE;
}

gboolean Board::onRelease(GtkWidget*, GdkEventButton* e, gpointer p) {
    auto* self = static_cast<Board*>(p);
    if (e->button == 1 && self->drawing_) {
        self->addPoint(e->x, e->y, false);
        self->finishStroke();
    }
    if (e->button == 1 && self->dragNote_ && !self->migrating_) {
        // Final cursor over TCP: the host computes the exact final position.
        wb::Point c = clampToCanvas(e->x, e->y);
        Writer w;
        w.u32(self->dragNote_).f32(c.x).f32(c.y);
        self->link_->send(Msg::NoteRelease, w);
        self->dragNote_ = 0;
        self->updateHoverCursor(e->x, e->y);
    }
    return TRUE;
}

void Board::addPoint(double x, double y, bool force) {
    wb::Point pt = clampToCanvas(x, y);
    if (current_.target != 0) {  // on a note: note-local coordinates
        Note* n = findNote(current_.target);
        if (!n) return;
        pt = {std::clamp(pt.x - n->pos.x, 0.0f, wb::kNoteSize),
              std::clamp(pt.y - n->pos.y, 0.0f, wb::kNoteSize)};
    }
    auto& pts = current_.pts;
    if (!force && !pts.empty()) {
        float dx = pt.x - pts.back().x, dy = pt.y - pts.back().y;
        if (dx * dx + dy * dy < 1.0f) return;  // skip sub-pixel jitter
    }
    if (pts.size() >= wb::kMaxStrokePoints) return;
    pts.push_back(pt);
    gtk_widget_queue_draw(area_);
}

void Board::finishStroke() {
    // Flush the last points of the preview (they may be held by the
    // throttle), then switch to pen-up and send the stroke reliably.
    sendCursorNow();
    drawing_ = false;
    sendCursorBurst();  // pen-up state
    if (current_.pts.empty()) return;
    sendStroke(current_);
    pending_[current_.seq] = std::move(current_);
    current_ = wb::Stroke{};
    gtk_widget_queue_draw(area_);
}

gboolean Board::onDelete(GtkWidget*, GdkEvent*, gpointer p) {
    // If I host, the room is handed over to the next user (see App).
    static_cast<Board*>(p)->end("You left the room.");
    return TRUE;
}
