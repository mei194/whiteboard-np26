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

// Zoom view: the note at 2x, centered on the canvas.
constexpr double kZoom = 2.0;
constexpr double kZoomSize = wb::kNoteSize * kZoom;           // 400
constexpr int kMinViewW = 320;   // smallest canvas view, px (16:9)
constexpr int kScreenMarginW = 16;   // room left on screen for borders
constexpr int kScreenMarginH = 80;   // top bar + title bar (not in a Wayland workarea)
constexpr int kPlacingMs = 1500;     // how long an auto-maximize counts as one
constexpr int kSnapPx = 40;          // snap when the bars are this thin (together)
constexpr int kSnapDelayMs = 250;    // ...and the size has settled this long
constexpr double kZoomX = (wb::kCanvasW - kZoomSize) / 2;     // 440
constexpr double kZoomY = (wb::kCanvasH - kZoomSize) / 2;     // 160

// Delete button: shown while the pointer is in a note's top-right corner.
constexpr double kDeleteCorner = 30;  // hover / click area (px)
constexpr double kDeleteRadius = 10;

bool inZoomPanel(double x, double y) {
    return x >= kZoomX && x < kZoomX + kZoomSize && y >= kZoomY &&
           y < kZoomY + kZoomSize;
}

enum PointerShape { kPtrDefault = 0, kPtrMove, kPtrHand };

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

// Another user's pointer as they see it: with the pen, an arrow in the pen's
// color; with the eraser, a ring of the eraser's size (times zoom). Plus a
// name tag in the user's own color, so the users stay easy to tell apart.
void paintCursor(cairo_t* cr, wb::Point p, uint32_t color, const std::string& name,
                 const wb::CursorTool& tool, double zoom) {
    cairo_save(cr);
    cairo_translate(cr, std::round(p.x), std::round(p.y));

    if (tool.tool == wb::Tool::Eraser) {
        double r = std::max(2.0, tool.width / 2 * zoom);
        cairo_new_path(cr);  // else the arc joins the last drawn point
        cairo_arc(cr, 0, 0, r, 0, 2 * G_PI);
        cairo_set_source_rgba(cr, 1, 1, 1, 0.9);  // halo: visible on dark ink
        cairo_set_line_width(cr, 3);
        cairo_stroke_preserve(cr);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.6);
        cairo_set_line_width(cr, 1);
        cairo_stroke(cr);
        // the tag goes beside the ring rather than under an arrow
        double off = r * 0.7071;
        cairo_translate(cr, off - 8, off - 15);
    } else {
        static const double arrow[][2] = {{0, 0},     {0, 17}, {4.5, 13}, {7.5, 19.5},
                                          {10, 18.5}, {7, 12}, {12.5, 12}};
        cairo_move_to(cr, arrow[0][0], arrow[0][1]);
        for (auto& a : arrow) cairo_line_to(cr, a[0], a[1]);
        cairo_close_path(cr);
        setSourceColor(cr, tool.color);
        cairo_fill_preserve(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_set_line_width(cr, 1.5);
        cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
        cairo_stroke(cr);
    }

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
    g_signal_connect(window_, "delete-event", G_CALLBACK(onDelete), this);
    g_signal_connect(window_, "key-press-event", G_CALLBACK(onKey), this);

    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(window_), vbox);
    GtkWidget* toolbar = buildToolbar();
    gtk_box_pack_start(GTK_BOX(vbox), toolbar, FALSE, FALSE, 0);

    area_ = gtk_drawing_area_new();
    // Opens with the canvas at 1:1 if the screen has room; see the end of
    // the constructor.
    gtk_widget_set_hexpand(area_, TRUE);
    gtk_widget_set_vexpand(area_, TRUE);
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
    g_signal_connect(area_, "size-allocate", G_CALLBACK(onAreaResized), this);
    g_signal_connect(window_, "window-state-event", G_CALLBACK(onWindowState), this);
    gtk_box_pack_start(GTK_BOX(vbox), area_, TRUE, TRUE, 0);

    link_ = std::make_unique<TcpLink>(
        fd, [this](Msg t, Reader& r) { onMessage(t, r); },
        [this](const std::string& why) { onLinkClosed(why); });

    Writer w;
    w.str(room).str(name).u32(0);
    link_->send(Msg::Join, w);

    updateStatus();
    // Initial size: the canvas at 1:1, or scaled down to fit a small screen.
    int toolbarH = 0;
    gtk_widget_show_all(toolbar);  // hidden widgets measure 0
    gtk_widget_get_preferred_height(toolbar, nullptr, &toolbarH);
    GdkDisplay* dpy = gdk_display_get_default();
    GdkMonitor* mon = gdk_display_get_primary_monitor(dpy);
    if (!mon && gdk_display_get_n_monitors(dpy) > 0) mon = gdk_display_get_monitor(dpy, 0);
    double fit = 1;
    if (mon) {
        GdkRectangle wa;
        gdk_monitor_get_workarea(mon, &wa);  // Wayland: the whole monitor
        double availW = wa.width - kScreenMarginW;
        double availH = wa.height - kScreenMarginH - toolbarH;
        fit = std::min({1.0, availW / wb::kCanvasW, availH / wb::kCanvasH});
        fit = std::max(fit, double(kMinViewW) / wb::kCanvasW);
    }
    keep1x_ = fit >= 1;
    gtk_widget_set_size_request(area_, int(wb::kCanvasW * fit), int(wb::kCanvasH * fit));
    gtk_widget_show_all(window_);
    // The window is resizable: keep the size it opened at as its default
    // (and as the size to return to from an automatic maximize), then let
    // the canvas area shrink further.
    int ww, wh;
    gtk_window_get_size(GTK_WINDOW(window_), &ww, &wh);
    gtk_window_set_default_size(GTK_WINDOW(window_), ww, wh);
    gtk_widget_set_size_request(area_, kMinViewW, kMinViewW * wb::kCanvasH / wb::kCanvasW);
    placing_ = true;
    placingTimer_ = g_timeout_add(kPlacingMs, [](gpointer p) -> gboolean {
        auto* self = static_cast<Board*>(p);
        self->placing_ = false;
        self->placingTimer_ = 0;
        return G_SOURCE_REMOVE;
    }, this);
}

// GNOME (mutter's auto-maximize) maximizes a new resizable window that is
// nearly as big as the screen. Undo that once, when the window opens, if
// the canvas fits at 1:1; a maximize by the user later is left alone.
gboolean Board::onWindowState(GtkWidget*, GdkEventWindowState* e, gpointer p) {
    auto* self = static_cast<Board*>(p);
    if (self->placing_ && self->keep1x_ &&
        (e->new_window_state & GDK_WINDOW_STATE_MAXIMIZED)) {
        WBLOG("window: undoing automatic maximize");
        self->placing_ = false;
        gtk_window_unmaximize(GTK_WINDOW(self->window_));
    }
    return FALSE;
}

// Snap: when a resize leaves only thin bars beside the canvas, shrink the
// window to the canvas edge. Done once the size settles and the mouse
// button is up, so it does not fight an interactive resize.
void Board::onAreaResized(GtkWidget*, GdkRectangle*, gpointer p) {
    auto* self = static_cast<Board*>(p);
    WBLOG("window: canvas area %dx%d", gtk_widget_get_allocated_width(self->area_),
          gtk_widget_get_allocated_height(self->area_));
    if (self->snapTimer_) g_source_remove(self->snapTimer_);
    self->snapTimer_ = g_timeout_add(kSnapDelayMs, &Board::onSnapTimer, self);
}

gboolean Board::onSnapTimer(gpointer p) {
    auto* self = static_cast<Board*>(p);
    GdkWindow* win = gtk_widget_get_window(self->window_);
    if (!win) { self->snapTimer_ = 0; return G_SOURCE_REMOVE; }
    GdkModifierType mask = GdkModifierType(0);
    GdkSeat* seat = gdk_display_get_default_seat(gdk_window_get_display(win));
    if (GdkDevice* ptr = seat ? gdk_seat_get_pointer(seat) : nullptr)
        gdk_window_get_device_position(win, ptr, nullptr, nullptr, &mask);
    if (mask & (GDK_BUTTON1_MASK | GDK_BUTTON2_MASK | GDK_BUTTON3_MASK))
        return G_SOURCE_CONTINUE;  // still resizing: look again later
    self->snapTimer_ = 0;
    const int fixed = GDK_WINDOW_STATE_MAXIMIZED | GDK_WINDOW_STATE_FULLSCREEN |
                      GDK_WINDOW_STATE_TILED;
    if (gdk_window_get_state(win) & fixed) return G_SOURCE_REMOVE;
    int aw = gtk_widget_get_allocated_width(self->area_);
    int ah = gtk_widget_get_allocated_height(self->area_);
    int dw = 0, dh = 0;  // bar thickness, both sides together
    if (int64_t(aw) * wb::kCanvasH > int64_t(ah) * wb::kCanvasW)
        dw = aw - int(std::lround(double(ah) * wb::kCanvasW / wb::kCanvasH));
    else
        dh = ah - int(std::lround(double(aw) * wb::kCanvasH / wb::kCanvasW));
    if ((dw > 0 && dw <= kSnapPx) || (dh > 0 && dh <= kSnapPx)) {
        int ww, wh;
        gtk_window_get_size(GTK_WINDOW(self->window_), &ww, &wh);
        WBLOG("window: snap %dx%d -> %dx%d", ww, wh, ww - dw, wh - dh);
        gtk_window_resize(GTK_WINDOW(self->window_), ww - dw, wh - dh);
    }
    return G_SOURCE_REMOVE;
}

// ------------------------------------------------------------ view scaling
// The canvas is always 1280x720 in canvas units; it is drawn scaled to fit
// the drawing area, centered, keeping the 16:9 aspect ratio. View holds the
// transform; input handlers map pointer positions back into canvas units.
Board::View Board::view() const {
    double w = gtk_widget_get_allocated_width(area_);
    double h = gtk_widget_get_allocated_height(area_);
    View v;
    v.scale = std::min(w / wb::kCanvasW, h / wb::kCanvasH);
    if (v.scale <= 0) v.scale = 1;
    v.ox = std::floor((w - wb::kCanvasW * v.scale) / 2);
    v.oy = std::floor((h - wb::kCanvasH * v.scale) / 2);
    return v;
}

void Board::toCanvas(double& x, double& y) const {
    View v = view();
    x = (x - v.ox) / v.scale;
    y = (y - v.oy) / v.scale;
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
    cancelPress();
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
    if (pressTimer_) g_source_remove(pressTimer_);
    if (snapTimer_) g_source_remove(snapTimer_);
    if (placingTimer_) g_source_remove(placingTimer_);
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
                             auto* b = static_cast<Board*>(self);
                             b->penColor = GPOINTER_TO_UINT(
                                 g_object_get_data(G_OBJECT(t), "rgb"));
                             b->toolChanged();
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
                         b->toolChanged();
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
                         auto* b = static_cast<Board*>(self);
                         b->penWidth = kPenWidths[i].width;
                         b->eraserWidth = kEraserWidths[i];
                         b->toolChanged();
                     }),
                     this);
    gtk_box_pack_start(GTK_BOX(bar), gtk_separator_new(GTK_ORIENTATION_VERTICAL),
                       FALSE, FALSE, 4);
    gtk_box_pack_start(GTK_BOX(bar), width, FALSE, FALSE, 0);

    status_ = gtk_label_new("");
    gtk_label_set_ellipsize(GTK_LABEL(status_), PANGO_ELLIPSIZE_END);  // lets the window narrow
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
            if (s.author == myId_) {  // TCP truth arrived
                pending_.erase({s.seq, s.first});
                pendingTimes_.erase({s.seq, s.first});
            }
            auto it = users_.find(s.author);
            if (it != users_.end()) {
                // The exact part replaces that much of the UDP preview. A
                // user's strokes arrive in order, so every older preview is
                // obsolete too.
                User& u = it->second;
                if (s.last) {
                    auto lv = u.live.find(s.seq);
                    if (lv != u.live.end())
                        WBLOG("board: stroke %u:%u final, preview had %zu pts",
                              s.author, s.seq, lv->second.received);
                    u.live.erase(u.live.begin(), u.live.upper_bound(s.seq));
                    u.hasFinal = true;
                    u.finalSeq = s.seq;
                } else {
                    u.live.erase(u.live.begin(), u.live.lower_bound(s.seq));
                    LiveStroke& l = u.live[s.seq];  // may precede any chunk
                    l.target = s.target;
                    l.committed = std::max(l.committed, size_t(s.first) + s.pts.size());
                }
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
        case Msg::NoteRemoved: onNoteRemoved(r); break;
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

wb::CursorTool Board::myTool() const {
    wb::CursorTool t;
    t.tool = tool;
    t.color = penColor;
    t.width = tool == wb::Tool::Eraser ? eraserWidth : penWidth;
    return t;
}

// A new tool, color or size: a state change, so it is sent (repeated) now
// rather than with the next pointer movement.
void Board::toolChanged() {
    if (udp_ && myCursorOnCanvas_) sendCursorBurst();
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
        wb::writeCursorTool(w, myTool());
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
            wb::CursorTool tool;
            if (!r.ok() || !wb::finitePoint(p) || !wb::readCursorTool(r, tool)) return;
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
            u.tool = tool;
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
        l.t.resize(end, 0);
    }
    gint64 now = g_get_monotonic_time();
    for (size_t i = 0; i < c.pts.size(); ++i) {
        size_t k = c.first + i;
        if (!l.have[k]) {
            l.have[k] = 1;
            l.t[k] = now;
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
// ignored. As soon as someone else also holds it, the host's centroid wins.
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
    // Now I am the only one holding it: it is back under my cursor, where I
    // grabbed it. (With others still on it, the host's centroid stands.)
    if (dragNote_ == id && predicting(*n))
        n->pos = wb::clampNotePos({myCursor_.x - dragOff_.x, myCursor_.y - dragOff_.y});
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

void Board::deleteNote(uint32_t id) {
    if (!welcomed_ || migrating_) return;
    Writer w;
    w.u32(id);
    link_->send(Msg::NoteDelete, w);  // removed when NoteRemoved comes back
}

void Board::onNoteRemoved(Reader& r) {
    uint32_t id = r.u32();
    r.u32();  // deleted by
    if (!r.ok()) return link_->fail("malformed NoteRemoved");
    auto it = std::find_if(notes_.begin(), notes_.end(),
                           [id](const auto& n) { return n->id == id; });
    if (it == notes_.end()) return;
    notes_.erase(it);
    // Everything that belonged to it goes too.
    auto onIt = [id](const wb::Stroke& s) { return s.target == id; };
    strokes_.erase(std::remove_if(strokes_.begin(), strokes_.end(), onIt), strokes_.end());
    for (auto p = pending_.begin(); p != pending_.end();)
        if (p->second.target == id) {
            pendingTimes_.erase(p->first);
            p = pending_.erase(p);
        } else {
            ++p;
        }
    for (auto& [uid, u] : users_)
        for (auto l = u.live.begin(); l != u.live.end();)
            l = l->second.target == id ? u.live.erase(l) : std::next(l);
    if (drawing_ && current_.target == id) {  // I was drawing on it
        drawing_ = false;
        current_ = wb::Stroke{};
        sendCursorBurst();
    }
    if (dragNote_ == id) dragNote_ = 0;
    if (pressNote_ == id) cancelPress();
    if (hoverDelete_ == id) hoverDelete_ = 0;
    if (zoomNote_ == id) zoomNote_ = 0;
    gtk_widget_queue_draw(area_);
}

void Board::startDrag(Note& n, double x, double y) {
    dragNote_ = n.id;
    // Clamped like the host does: if someone else moved the note between my
    // press and now, the press point may no longer be on it.
    dragOff_ = {std::clamp(float(x) - n.pos.x, 0.0f, wb::kNoteSize),
                std::clamp(float(y) - n.pos.y, 0.0f, wb::kNoteSize)};
    Writer w;
    w.u32(n.id).f32(dragOff_.x).f32(dragOff_.y);
    link_->send(Msg::NoteGrab, w);
    raiseNote(n.id);
    gtk_widget_queue_draw(area_);
}

void Board::endDrag(double x, double y) {
    if (!dragNote_) return;
    if (!migrating_ && link_) {
        // Final cursor over TCP: the host computes the exact final position.
        wb::Point c = clampToCanvas(x, y);
        Writer w;
        w.u32(dragNote_).f32(c.x).f32(c.y);
        link_->send(Msg::NoteRelease, w);
    }
    dragNote_ = 0;
}

Board::Note* Board::zoomed() { return zoomNote_ ? findNote(zoomNote_) : nullptr; }

void Board::openZoom(uint32_t id) {
    if (!findNote(id)) return;
    zoomNote_ = id;
    hoverDelete_ = 0;
    gtk_widget_queue_draw(area_);
}

void Board::closeZoom() {
    if (drawing_) return;  // finish the stroke first
    zoomNote_ = 0;
    gtk_widget_queue_draw(area_);
}

wb::Point Board::canvasPointer(double x, double y) {
    Note* z = zoomed();
    if (z && inZoomPanel(x, y))
        return clampToCanvas(z->pos.x + (x - kZoomX) / kZoom,
                             z->pos.y + (y - kZoomY) / kZoom);
    return clampToCanvas(x, y);
}

gboolean Board::onKey(GtkWidget*, GdkEventKey* e, gpointer p) {
    auto* self = static_cast<Board*>(p);
    if (e->keyval == GDK_KEY_Escape && self->zoomNote_) {
        self->closeZoom();
        return TRUE;
    }
    return FALSE;  // let the toolbar handle other keys
}

// Mouse cursor shape + which note shows its delete button.
void Board::updateHover(double x, double y) {
    uint32_t del = 0;
    int shape = kPtrDefault;
    if (zoomed()) {
        shape = kPtrDefault;
    } else if (dragNote_) {
        shape = kPtrMove;
    } else if (Note* n = noteAt(x, y)) {
        if (x >= n->pos.x + wb::kNoteSize - kDeleteCorner &&
            y < n->pos.y + kDeleteCorner) {
            del = n->id;
            shape = kPtrHand;
        } else {
            shape = kPtrMove;
        }
    }
    if (del != hoverDelete_) {
        hoverDelete_ = del;
        gtk_widget_queue_draw(area_);
    }
    if (shape == pointerShape_) return;
    pointerShape_ = shape;
    GdkWindow* win = gtk_widget_get_window(area_);
    const char* name = shape == kPtrMove ? "move" : shape == kPtrHand ? "pointer" : nullptr;
    GdkCursor* c = name ? gdk_cursor_new_from_name(gdk_window_get_display(win), name)
                        : nullptr;
    gdk_window_set_cursor(win, c);
    if (c) g_object_unref(c);
}

// ---------------------------------------------------------------- rendering
void Board::commitToNote(const wb::Stroke& s) {
    Note* n = findNote(s.target);
    if (!n) return;
    cairo_t* cr = cairo_create(n->layer);  // the layer is exactly the note
    paintStroke(cr, s, nullptr);  // eraser clears -> the yellow shows again
    cairo_destroy(cr);
}

void Board::commitToBase(const wb::Stroke& s) {
    cairo_t* cr = cairo_create(base_);
    paintStroke(cr, s, nullptr);  // pen paints, eraser clears pixels
    cairo_destroy(cr);
}

// Everything on the canvas: background, strokes, notes, remote cursors.
void Board::paintScene(cairo_t* cr) {
    setSourceColor(cr, kCanvasBg);
    cairo_paint(cr);
    cairo_set_source_surface(cr, base_, 0, 0);
    cairo_paint(cr);
    // Canvas strokes in flight, below the notes.
    paintTargetOverlays(cr, 0, kCanvasBg);
    // Notes, bottom to top, each with its own strokes in flight.
    for (auto& n : notes_) paintNote(cr, *n);
    // Remote cursors.
    for (auto& [id, u] : users_)
        if (id != myId_ && u.cursorVisible) paintCursor(cr, u.cursor, u.color, u.name, u.tool, 1);
}

gboolean Board::onDraw(GtkWidget*, cairo_t* cr, gpointer p) {
    auto* self = static_cast<Board*>(p);
    // Letterbox around the canvas, then work in canvas units.
    cairo_set_source_rgb(cr, 0.80, 0.80, 0.80);
    cairo_paint(cr);
    View v = self->view();
    cairo_save(cr);
    cairo_translate(cr, v.ox, v.oy);
    cairo_scale(cr, v.scale, v.scale);
    cairo_rectangle(cr, 0, 0, wb::kCanvasW, wb::kCanvasH);
    cairo_clip(cr);
    self->paintScene(cr);
    cairo_restore(cr);
    Note* z = self->zoomed();
    if (z) {  // dim the whole working area, bars included (not the toolbar)
        cairo_set_source_rgba(cr, 0, 0, 0, 0.45);
        cairo_paint(cr);
    }
    cairo_translate(cr, v.ox, v.oy);
    cairo_scale(cr, v.scale, v.scale);
    double ring = self->eraserWidth / 2;  // eraser size ring, screen px
    if (z) {
        self->paintZoom(cr, *z);
        if (inZoomPanel(self->screenPtr_.x, self->screenPtr_.y)) ring *= kZoom;
        else ring = 0;
    }
    if (self->tool == wb::Tool::Eraser && self->screenPtrIn_ && ring > 0) {
        cairo_new_path(cr);
        cairo_arc(cr, self->screenPtr_.x, self->screenPtr_.y, ring, 0, 2 * G_PI);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.55);
        cairo_set_line_width(cr, 1 / v.scale);  // 1 screen pixel
        cairo_stroke(cr);
    }
    return FALSE;
}

// Strokes that are not in a layer yet, for one target (0 = canvas):
// my pending + current strokes and other users' UDP previews.
//
// They are painted one segment at a time, in the order the segments were
// drawn (local time: when I added the point, or when its datagram arrived),
// so where two in-flight strokes cross, whichever passed there last is on
// top - on every screen, the eraser's own included. Consecutive segments of
// the same stroke are joined into one path. Opaque segments with round caps
// look exactly like one polyline with round joins.
void Board::paintTargetOverlays(cairo_t* cr, uint32_t target, uint32_t bg) {
    struct Src {
        const std::vector<wb::Point>* pts;
        const std::vector<uint8_t>* have;  // nullptr: every point is there
        const std::vector<gint64>* t;      // nullptr / short: time 0
        wb::Tool tool;
        uint32_t color;
        float width;
        size_t from;  // points before this are committed already
    };
    std::vector<Src> srcs;
    for (auto& [seq, s] : pending_) {
        if (s.target != target) continue;
        auto t = pendingTimes_.find(seq);
        srcs.push_back({&s.pts, nullptr, t != pendingTimes_.end() ? &t->second : nullptr,
                        s.tool, s.color, s.width, 0});
    }
    for (auto& [id, u] : users_)
        for (auto& [seq, l] : u.live)
            if (l.target == target)
                srcs.push_back({&l.pts, &l.have, &l.t, l.tool, l.color, l.width,
                                l.committed ? l.committed - 1 : 0});
    if (drawing_ && current_.target == target)
        srcs.push_back({&current_.pts, nullptr, &currentTimes_, current_.tool,
                        current_.color, current_.width,
                        partSentUpTo_ ? partSentUpTo_ - 1 : 0});
    if (srcs.empty()) return;

    struct Seg {
        gint64 t;
        uint32_t src;
        uint32_t a, b;  // point indices; a == b: a lone dot
    };
    std::vector<Seg> segs;
    for (uint32_t k = 0; k < srcs.size(); ++k) {
        const Src& sr = srcs[k];
        long prev = -1;
        for (size_t i = sr.from; i < sr.pts->size(); ++i) {
            if (sr.have && !(*sr.have)[i]) continue;
            gint64 t = sr.t && i < sr.t->size() ? (*sr.t)[i] : 0;
            // a gap left by lost datagrams is bridged by a straight segment
            segs.push_back({t, k, uint32_t(prev < 0 ? i : size_t(prev)), uint32_t(i)});
            prev = long(i);
        }
    }
    // Ties keep the order above: pending, remote previews, then my pen.
    std::stable_sort(segs.begin(), segs.end(),
                     [](const Seg& x, const Seg& y) { return x.t < y.t; });

    for (size_t i = 0; i < segs.size();) {
        const Src& sr = srcs[segs[i].src];
        const auto& pts = *sr.pts;
        cairo_save(cr);
        setupPen(cr, sr.tool, sr.color, sr.width, &bg);
        cairo_new_path(cr);
        cairo_move_to(cr, pts[segs[i].a].x, pts[segs[i].a].y);
        cairo_line_to(cr, pts[segs[i].b].x, pts[segs[i].b].y);
        uint32_t last = segs[i].b;
        size_t j = i + 1;
        for (; j < segs.size() && segs[j].src == segs[i].src; ++j) {
            if (segs[j].a != last) cairo_move_to(cr, pts[segs[j].a].x, pts[segs[j].a].y);
            cairo_line_to(cr, pts[segs[j].b].x, pts[segs[j].b].y);
            last = segs[j].b;
        }
        cairo_stroke(cr);
        cairo_restore(cr);
        i = j;
    }
}

// A note's committed strokes as vectors (sharp at any zoom). The eraser
// needs a layer to clear, so they are composed in a temporary group.
void Board::paintNoteStrokes(cairo_t* cr, uint32_t noteId) {
    cairo_push_group(cr);
    for (const wb::Stroke& s : strokes_)
        if (s.target == noteId) paintStroke(cr, s, nullptr);
    cairo_pop_group_to_source(cr);
    cairo_paint(cr);
}

void Board::paintNote(cairo_t* cr, const Note& n) {
    const double S = wb::kNoteSize;
    cairo_save(cr);
    cairo_translate(cr, std::round(n.pos.x), std::round(n.pos.y));
    // shadow + paper
    cairo_set_source_rgba(cr, 0, 0, 0, 0.16);
    cairo_rectangle(cr, 3, 4, S, S);
    cairo_fill(cr);
    setSourceColor(cr, kNoteBg);
    cairo_rectangle(cr, 0, 0, S, S);
    cairo_fill(cr);
    // contents
    cairo_save(cr);
    cairo_rectangle(cr, 0, 0, S, S);
    cairo_clip(cr);
    cairo_set_source_surface(cr, n.layer, 0, 0);
    cairo_paint(cr);
    paintTargetOverlays(cr, n.id, kNoteBg);
    cairo_restore(cr);
    // outline in the color of whoever is dragging it
    if (!n.grabbers.empty()) {
        auto u = users_.find(n.grabbers.front());
        setSourceColor(cr, u != users_.end() ? u->second.color : 0x888888);
        cairo_set_line_width(cr, 2);
        cairo_rectangle(cr, 1, 1, S - 2, S - 2);
        cairo_stroke(cr);
    }
    // delete button, only while the pointer is in this corner
    if (n.id == hoverDelete_) {
        double cx = S - kDeleteCorner / 2, cy = kDeleteCorner / 2, r = kDeleteRadius;
        cairo_arc(cr, cx, cy, r, 0, 2 * G_PI);
        cairo_set_source_rgb(cr, 0.85, 0.2, 0.2);
        cairo_fill(cr);
        cairo_set_source_rgb(cr, 1, 1, 1);
        cairo_set_line_width(cr, 2);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        double d = r * 0.42;
        cairo_move_to(cr, cx - d, cy - d);
        cairo_line_to(cr, cx + d, cy + d);
        cairo_move_to(cr, cx + d, cy - d);
        cairo_line_to(cr, cx - d, cy + d);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

// The 2x view: the canvas is dimmed and the note is drawn large in the
// middle. Other users working on this note show up in it as well.
void Board::paintZoom(cairo_t* cr, const Note& n) {
    const double S = wb::kNoteSize;

    cairo_save(cr);
    cairo_translate(cr, kZoomX, kZoomY);
    cairo_set_source_rgba(cr, 0, 0, 0, 0.3);
    cairo_rectangle(cr, 6, 8, kZoomSize, kZoomSize);
    cairo_fill(cr);
    cairo_scale(cr, kZoom, kZoom);
    setSourceColor(cr, kNoteBg);
    cairo_rectangle(cr, 0, 0, S, S);
    cairo_fill_preserve(cr);
    cairo_clip(cr);
    paintNoteStrokes(cr, n.id);
    paintTargetOverlays(cr, n.id, kNoteBg);
    cairo_restore(cr);

    // remote cursors that are over this note
    for (auto& [id, u] : users_) {
        if (id == myId_ || !u.cursorVisible) continue;
        double lx = u.cursor.x - n.pos.x, ly = u.cursor.y - n.pos.y;
        if (lx < 0 || ly < 0 || lx >= S || ly >= S) continue;
        paintCursor(cr, {float(kZoomX + lx * kZoom), float(kZoomY + ly * kZoom)},
                    u.color, u.name, u.tool, kZoom);
    }

}

// -------------------------------------------------------------------- input
// A press on a note that may still become a double-click (see onPress).
void Board::cancelPress() {
    pressNote_ = 0;
    if (pressTimer_) g_source_remove(pressTimer_);
    pressTimer_ = 0;
}

void Board::beginPressDrag() {
    Note* n = findNote(pressNote_);
    wb::Point at = pressAt_;
    cancelPress();
    if (n && !dragNote_ && !drawing_ && !zoomNote_) startDrag(*n, at.x, at.y);
}

gboolean Board::onPressHeld(gpointer p) {
    auto* self = static_cast<Board*>(p);
    self->pressTimer_ = 0;  // this source ends now
    self->beginPressDrag();
    return G_SOURCE_REMOVE;
}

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

gboolean Board::onPress(GtkWidget*, GdkEventButton* ev, gpointer p) {
    auto* self = static_cast<Board*>(p);
    GdkEventButton local = *ev;  // in canvas units from here on
    self->toCanvas(local.x, local.y);
    GdkEventButton* e = &local;
    if (e->button != 1 || !self->welcomed_ || self->migrating_) return TRUE;

    // Double-click on a note opens the 2x view. (GTK sends press, release,
    // press, 2-press.) A press alone does not grab the note - only moving
    // past the drag threshold does - so the clicks send nothing and change
    // nothing on screen before the view opens.
    if (e->type == GDK_2BUTTON_PRESS) {
        uint32_t id = self->pressNote_ ? self->pressNote_ : self->dragNote_;
        self->cancelPress();
        if (id && !self->zoomNote_) {
            self->endDrag(e->x, e->y);  // in case the 2nd press already moved
            self->openZoom(id);
        }
        return TRUE;
    }
    if (e->type != GDK_BUTTON_PRESS || self->drawing_ || self->dragNote_) return TRUE;

    if (Note* z = self->zoomed()) {
        // Zoom view: draw on the note; a click outside closes the view.
        if (inZoomPanel(e->x, e->y)) self->startStroke(z->id, e->x, e->y);
        else self->closeZoom();
        return TRUE;
    }
    Note* hit = self->noteAt(e->x, e->y);
    if (hit && hit->id == self->hoverDelete_) {
        self->deleteNote(hit->id);
    } else if (hit) {
        // Anywhere on the note. The drag starts once the pointer moves, or
        // once the button is held past the double-click time.
        self->cancelPress();
        self->pressNote_ = hit->id;
        self->pressAt_ = {float(e->x), float(e->y)};
        int ms = 400;
        g_object_get(gtk_settings_get_default(), "gtk-double-click-time", &ms, nullptr);
        self->pressTimer_ = g_timeout_add(ms, &Board::onPressHeld, self);
    } else {
        self->startStroke(0, e->x, e->y);   // the canvas
    }
    wb::Point c = self->canvasPointer(e->x, e->y);
    self->setMyCursor(c.x, c.y, insideCanvas(e->x, e->y));
    return TRUE;
}

void Board::startStroke(uint32_t target, double x, double y) {
    drawing_ = true;
    current_ = wb::Stroke{};
    current_.author = myId_;
    current_.seq = nextSeq_++;
    current_.target = target;
    current_.tool = tool;
    current_.color = penColor;
    current_.width = tool == wb::Tool::Eraser ? eraserWidth : penWidth;
    currentTimes_.clear();
    partSentUpTo_ = 0;
    lastPartSent_ = g_get_monotonic_time();
    liveSentUpTo_ = 0;
    liveHistory_.clear();
    addPoint(x, y, true);
    wb::Point c = canvasPointer(x, y);
    setMyCursor(c.x, c.y, insideCanvas(x, y));
}

gboolean Board::onMotion(GtkWidget*, GdkEventMotion* ev, gpointer p) {
    auto* self = static_cast<Board*>(p);
    GdkEventMotion local = *ev;
    self->toCanvas(local.x, local.y);
    GdkEventMotion* e = &local;
    self->screenPtr_ = {float(e->x), float(e->y)};
    self->screenPtrIn_ = insideCanvas(e->x, e->y);
    if (self->drawing_) self->addPoint(e->x, e->y, false);
    if (self->pressNote_ && (e->state & GDK_BUTTON1_MASK) &&
        gtk_drag_check_threshold(self->area_, int(self->pressAt_.x),
                                 int(self->pressAt_.y), int(e->x), int(e->y))) {
        // Moved far enough: now it is a drag, grabbed where it was pressed.
        self->beginPressDrag();
    }
    if (self->dragNote_) {
        Note* n = self->findNote(self->dragNote_);
        if (n && self->predicting(*n)) {
            wb::Point c = clampToCanvas(e->x, e->y);
            n->pos = wb::clampNotePos({c.x - self->dragOff_.x, c.y - self->dragOff_.y});
            gtk_widget_queue_draw(self->area_);
        }
    }
    self->updateHover(e->x, e->y);
    if (self->zoomNote_ && self->tool == wb::Tool::Eraser)
        gtk_widget_queue_draw(self->area_);  // eraser ring in the zoom view
    // The host moves dragged notes from these same cursor packets.
    wb::Point c = self->canvasPointer(e->x, e->y);
    self->setMyCursor(c.x, c.y, insideCanvas(e->x, e->y));
    return TRUE;
}

gboolean Board::onLeave(GtkWidget*, GdkEventCrossing* ev, gpointer p) {
    auto* self = static_cast<Board*>(p);
    GdkEventCrossing local = *ev;
    self->toCanvas(local.x, local.y);
    GdkEventCrossing* e = &local;
    // While a button is held GTK keeps sending motion (implicit grab), and
    // onMotion decides visibility from the coordinates.
    if (!self->drawing_ && !self->dragNote_) {
        self->screenPtrIn_ = false;
        self->hoverDelete_ = 0;
        gtk_widget_queue_draw(self->area_);
        self->setMyCursor(e->x, e->y, false);
    }
    return FALSE;
}

gboolean Board::onRelease(GtkWidget*, GdkEventButton* ev, gpointer p) {
    auto* self = static_cast<Board*>(p);
    GdkEventButton local = *ev;
    self->toCanvas(local.x, local.y);
    GdkEventButton* e = &local;
    if (e->button != 1) return TRUE;
    self->cancelPress();  // a click without movement: nothing happens
    if (self->drawing_) {
        self->addPoint(e->x, e->y, false);
        self->finishStroke();
    }
    if (self->dragNote_) {
        self->endDrag(e->x, e->y);
        self->updateHover(e->x, e->y);
    }
    return TRUE;
}

// x, y: widget coordinates of the pointer.
void Board::addPoint(double x, double y, bool force) {
    wb::Point pt;
    if (current_.target == 0) {
        pt = clampToCanvas(x, y);
    } else {
        // Note strokes are drawn in the zoom view: undo the 2x scale.
        pt = {float(std::clamp((x - kZoomX) / kZoom, 0.0, double(wb::kNoteSize))),
              float(std::clamp((y - kZoomY) / kZoom, 0.0, double(wb::kNoteSize)))};
    }
    auto& pts = current_.pts;
    if (!force && !pts.empty()) {
        float dx = pt.x - pts.back().x, dy = pt.y - pts.back().y;
        float minStep = current_.target ? 0.5f : 1.0f;  // finer in the zoom view
        if (dx * dx + dy * dy < minStep * minStep) return;  // skip jitter
    }
    if (pts.size() >= wb::kMaxStrokePoints) return;
    gint64 now = g_get_monotonic_time();
    pts.push_back(pt);
    currentTimes_.push_back(now);
    // Commit what is drawn so far now and then, so the host orders it by
    // when it was drawn (see wb::kStrokePartUs). A part has >= 2 points.
    size_t from = partSentUpTo_ ? partSentUpTo_ - 1 : 0;
    if (drawing_ && now - lastPartSent_ >= wb::kStrokePartUs && pts.size() - from >= 2)
        sendPart(false);
    gtk_widget_queue_draw(area_);
}

void Board::sendPart(bool last) {
    const auto& pts = current_.pts;
    size_t from = partSentUpTo_ ? partSentUpTo_ - 1 : 0;  // shares the joint
    wb::Stroke part = current_;
    part.first = uint32_t(from);
    part.last = last;
    part.pts.assign(pts.begin() + from, pts.end());
    std::vector<gint64> times(currentTimes_.begin() + std::min(from, currentTimes_.size()),
                              currentTimes_.end());
    sendStroke(part);
    PartKey key{part.seq, part.first};
    pendingTimes_[key] = std::move(times);
    pending_[key] = std::move(part);
    partSentUpTo_ = pts.size();
    lastPartSent_ = g_get_monotonic_time();
}

void Board::finishStroke() {
    // Flush the last points of the preview (they may be held by the
    // throttle), then switch to pen-up and send the stroke reliably.
    sendCursorNow();
    drawing_ = false;
    sendCursorBurst();  // pen-up state
    if (current_.pts.empty()) return;
    sendPart(true);  // the rest, or just the end point again
    current_ = wb::Stroke{};
    currentTimes_.clear();
    partSentUpTo_ = 0;
    gtk_widget_queue_draw(area_);
}

gboolean Board::onDelete(GtkWidget*, GdkEvent*, gpointer p) {
    // If I host, the room is handed over to the next user (see App).
    static_cast<Board*>(p)->end("You left the room.");
    return TRUE;
}
