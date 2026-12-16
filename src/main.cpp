// Entry point: the lobby window and the session lifecycle.
//
// Lobby: pick a username, then either
//   - "Create new room": a random 4-character code is chosen (and checked to
//     be unused on the LAN); this process hosts the room, or
//   - type a room code + "Join": the host is found by UDP broadcast.
//
// When the host leaves, the earliest-joined remaining user hosts the room
// from its own copy of the state, and everyone else re-joins by room code.
// When nobody else is left, the room closes.
//
// Command line (handy for scripts and tests):
//   whiteboard --user N --create              host a room with a random code
//   whiteboard --user N --room CODE           join CODE via discovery
//   whiteboard --user N --room CODE --host [--port P]   host a fixed code
//   whiteboard --user N --room CODE --join HOST:PORT    connect directly
#include <glib-unix.h>
#include <gtk/gtk.h>

#include <csignal>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>

#include "board.h"
#include "discovery.h"
#include "host.h"
#include "log.h"
#include "net_util.h"
#include "protocol.h"

namespace {

constexpr int kJoinSearchMs = 1500;    // how long to wait for a host to answer
constexpr int kCreateCheckMs = 500;    // "is this new code already taken?"
constexpr int kCreateAttempts = 5;
constexpr int kRejoinAttempts = 4;     // x kJoinSearchMs to find a new host

struct Options {
    std::string user, room, join;
    bool host = false, create = false;
    uint16_t port = 0;  // host TCP port, 0 = kernel-chosen
};

void usage(const char* argv0) {
    std::fprintf(stderr,
                 "usage: %s [--user NAME (--create | --room CODE [--host [--port P] |"
                 " --join HOST:PORT])]\n",
                 argv0);
}

bool parseArgs(int argc, char** argv, Options& o) {
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto value = [&](std::string& out) {
            if (i + 1 >= argc) return false;
            out = argv[++i];
            return true;
        };
        std::string v;
        if (a == "--user" && value(v)) o.user = v;
        else if (a == "--room" && value(v)) o.room = v;
        else if (a == "--join" && value(v)) o.join = v;
        else if (a == "--host") o.host = true;
        else if (a == "--create") o.create = true;
        else if (a == "--port" && value(v)) o.port = uint16_t(std::atoi(v.c_str()));
        else return false;
    }
    if (o.host && !o.join.empty()) return false;
    if ((o.host || !o.join.empty()) && o.room.empty()) return false;
    return true;
}

class App {
public:
    explicit App(Options o) : opt_(std::move(o)) {}

    int run() {
        // Ctrl+C / kill: end the session properly (a host tells its users).
        for (int sig : {SIGINT, SIGTERM})
            g_unix_signal_add(sig, +[](gpointer self) -> gboolean {
                static_cast<App*>(self)->quit();
                return G_SOURCE_CONTINUE;
            }, this);
        buildLobby();

        autoMode_ = !opt_.user.empty() &&
                    (opt_.create || opt_.host || !opt_.room.empty());
        if (autoMode_) {
            if (opt_.create) createRoom();
            else if (opt_.host) startHosting(opt_.room, opt_.port);
            else if (!opt_.join.empty()) joinDirect(opt_.join);
            else joinRoom(opt_.room);
        } else {
            gtk_widget_show_all(lobby_);
        }
        gtk_main();
        return exitCode_;
    }

private:
    // ---------------------------------------------------------------- lobby
    void buildLobby() {
        lobby_ = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_title(GTK_WINDOW(lobby_), "Whiteboard");
        gtk_window_set_resizable(GTK_WINDOW(lobby_), FALSE);
        g_signal_connect(lobby_, "delete-event",
                         G_CALLBACK(+[](GtkWidget*, GdkEvent*, gpointer) {
                             gtk_main_quit();
                             return TRUE;
                         }),
                         nullptr);

        GtkWidget* grid = gtk_grid_new();
        gtk_grid_set_row_spacing(GTK_GRID(grid), 10);
        gtk_grid_set_column_spacing(GTK_GRID(grid), 8);
        gtk_container_set_border_width(GTK_CONTAINER(grid), 18);
        gtk_container_add(GTK_CONTAINER(lobby_), grid);

        auto label = [](const char* text) {
            GtkWidget* l = gtk_label_new(text);
            gtk_label_set_xalign(GTK_LABEL(l), 1.0f);
            return l;
        };

        // Username
        nameEntry_ = gtk_entry_new();
        const char* sysUser = g_get_user_name();
        gtk_entry_set_text(GTK_ENTRY(nameEntry_),
                           !opt_.user.empty() ? opt_.user.c_str()
                                              : (sysUser ? sysUser : ""));
        gtk_entry_set_max_length(GTK_ENTRY(nameEntry_), int(wb::kMaxNameLen));
        gtk_entry_set_placeholder_text(GTK_ENTRY(nameEntry_), "your name");
        gtk_grid_attach(GTK_GRID(grid), label("Username"), 0, 0, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), nameEntry_, 1, 0, 2, 1);

        // Create
        createBtn_ = gtk_button_new_with_label("Create new room");
        g_signal_connect(createBtn_, "clicked",
                         G_CALLBACK(+[](GtkButton*, gpointer self) {
                             static_cast<App*>(self)->onCreateClicked();
                         }),
                         this);
        gtk_grid_attach(GTK_GRID(grid), createBtn_, 1, 1, 2, 1);

        GtkWidget* sep = gtk_label_new(nullptr);
        gtk_label_set_markup(GTK_LABEL(sep),
                             "<span foreground='#888'>or join an existing room</span>");
        gtk_grid_attach(GTK_GRID(grid), sep, 0, 2, 3, 1);

        // Room code + Join
        roomEntry_ = gtk_entry_new();
        gtk_entry_set_text(GTK_ENTRY(roomEntry_), opt_.room.c_str());
        gtk_entry_set_max_length(GTK_ENTRY(roomEntry_), int(wb::kMaxRoomCodeLen));
        gtk_entry_set_width_chars(GTK_ENTRY(roomEntry_), 10);
        gtk_entry_set_placeholder_text(GTK_ENTRY(roomEntry_), "e.g. K7QD");
        g_signal_connect(roomEntry_, "activate",  // Enter in the code field
                         G_CALLBACK(+[](GtkEntry*, gpointer self) {
                             static_cast<App*>(self)->onJoinClicked();
                         }),
                         this);
        joinBtn_ = gtk_button_new_with_label("Join");
        g_signal_connect(joinBtn_, "clicked",
                         G_CALLBACK(+[](GtkButton*, gpointer self) {
                             static_cast<App*>(self)->onJoinClicked();
                         }),
                         this);
        gtk_grid_attach(GTK_GRID(grid), label("Room code"), 0, 3, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), roomEntry_, 1, 3, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), joinBtn_, 2, 3, 1, 1);

        status_ = gtk_label_new("");
        gtk_label_set_line_wrap(GTK_LABEL(status_), TRUE);
        gtk_label_set_max_width_chars(GTK_LABEL(status_), 36);
        gtk_grid_attach(GTK_GRID(grid), status_, 0, 4, 3, 1);
    }

    void setStatus(const std::string& s) {
        gtk_label_set_text(GTK_LABEL(status_), s.c_str());
        if (autoMode_ && !s.empty()) std::printf("%s\n", s.c_str()), std::fflush(stdout);
    }

    void setBusy(bool busy) {
        for (GtkWidget* w : {nameEntry_, createBtn_, roomEntry_, joinBtn_})
            gtk_widget_set_sensitive(w, !busy);
    }

    // Validates and returns the username (empty + status message if invalid).
    std::string userName() {
        std::string name = wb::sanitizeName(
            autoMode_ ? opt_.user : gtk_entry_get_text(GTK_ENTRY(nameEntry_)));
        if (name.empty()) setStatus("Please enter a username.");
        return name;
    }

    void onCreateClicked() {
        if (board_ || finder_) return;
        createRoom();
    }

    void onJoinClicked() {
        if (board_ || finder_) return;
        joinRoom(gtk_entry_get_text(GTK_ENTRY(roomEntry_)));
    }

    // Called when an attempt fails before a board exists.
    void failed(const std::string& why) {
        setBusy(false);
        setStatus(why);
        if (autoMode_) {
            exitCode_ = 1;
            gtk_main_quit();
        }
    }

    // --------------------------------------------------------- create room
    void createRoom(int attempt = 1) {
        if (userName().empty()) return failed("Please enter a username.");
        std::string code = randomRoomCode();
        setBusy(true);
        setStatus("Creating room " + code + "…");
        // Make sure no host on the LAN already uses this code.
        finder_ = std::make_unique<RoomFinder>(
            code, kCreateCheckMs, [this, code, attempt](const FoundRoom* f) {
                finder_.reset();
                if (!f) return startHosting(code, 0);
                if (attempt < kCreateAttempts) return createRoom(attempt + 1);
                failed("Could not find an unused room code.");
            });
    }

    void startHosting(const std::string& rawCode, uint16_t port) {
        std::string name = userName();
        std::string code = wb::normalizeRoomCode(rawCode);
        if (name.empty()) return failed("Please enter a username.");
        if (code.empty()) return failed("Invalid room code.");
        auto host = std::make_unique<Host>(code, name);
        std::string err;
        if (!host->start(port, err)) return failed(err);
        host_ = std::move(host);
        std::printf("Hosting room %s (TCP %u, UDP %u)\n", code.c_str(),
                    host_->tcpPort(), host_->udpPort());
        std::fflush(stdout);
        openBoard(name, code, "127.0.0.1", host_->tcpPort());
    }

    // ----------------------------------------------------------- join room
    void joinRoom(const std::string& rawCode) {
        std::string name = userName();
        if (name.empty()) return failed("Please enter a username.");
        std::string code = wb::normalizeRoomCode(rawCode);
        if (code.empty())
            return failed("Room code: letters and digits, like K7QD.");
        gtk_entry_set_text(GTK_ENTRY(roomEntry_), code.c_str());
        setBusy(true);
        setStatus("Looking for room " + code + " on the network…");
        finder_ = std::make_unique<RoomFinder>(
            code, kJoinSearchMs, [this, code, name](const FoundRoom* f) {
                finder_.reset();
                if (!f) return failed("No room " + code + " found on this network.");
                setStatus("Joining " + f->hostName + "'s room " + code + "…");
                openBoard(name, code, net::ipToString(f->tcpAddr.sin_addr),
                          ntohs(f->tcpAddr.sin_port));
            });
    }

    void joinDirect(const std::string& addr) {
        std::string host;
        uint16_t port = 0;
        if (!net::parseHostPort(addr, host, port))
            return failed("--join expects HOST:PORT");
        std::string name = userName();
        if (name.empty()) return failed("Please enter a username.");
        openBoard(name, wb::normalizeRoomCode(opt_.room), host, port);
    }

    // ------------------------------------------------------------- session
    void openBoard(const std::string& name, const std::string& code,
                   const std::string& host, uint16_t port) {
        std::string err;
        int fd = net::tcpConnect(host, port, 3000, err);
        if (fd < 0) {
            host_.reset();
            return failed(err);
        }
        sessionName_ = name;
        sessionRoom_ = code;
        board_ = std::make_unique<Board>(
            fd, name, code, host_ != nullptr,
            [this](const std::string& why) { onSessionEnded(why); },
            [this](bool iAmNext) { onHostLeft(iAmNext); });
        setBusy(false);
        setStatus("");
        gtk_widget_hide(lobby_);
    }

    // ------------------------------------------------------ host migration
    void onHostLeft(bool iAmNext) {
        // Called from inside a board callback: continue from an idle.
        nextIsMe_ = iAmNext;
        g_idle_add(+[](gpointer self) -> gboolean {
            static_cast<App*>(self)->migrate();
            return G_SOURCE_REMOVE;
        }, this);
    }

    void migrate() {
        if (!board_) return;
        if (nextIsMe_) {
            auto host = std::make_unique<Host>(sessionRoom_, sessionName_);
            host->seed(board_->exportRoom());
            std::string err;
            if (!host->start(0, err))
                return onSessionEnded("Could not take over the room: " + err);
            host_ = std::move(host);
            std::printf("Now hosting room %s (TCP %u, UDP %u)\n",
                        sessionRoom_.c_str(), host_->tcpPort(), host_->udpPort());
            std::fflush(stdout);
            int fd = net::tcpConnect("127.0.0.1", host_->tcpPort(), 3000, err);
            if (fd < 0) return onSessionEnded(err);
            board_->reconnect(fd, true);
        } else {
            findNewHost(1);
        }
    }

    void findNewHost(int attempt) {
        finder_ = std::make_unique<RoomFinder>(
            sessionRoom_, kJoinSearchMs, [this, attempt](const FoundRoom* f) {
                finder_.reset();
                if (!board_) return;
                std::string err;
                int fd = f ? net::tcpConnect(net::ipToString(f->tcpAddr.sin_addr),
                                             ntohs(f->tcpAddr.sin_port), 3000, err)
                           : -1;
                if (fd >= 0) {
                    std::printf("Re-joined room %s, now hosted by %s\n",
                                sessionRoom_.c_str(), f->hostName.c_str());
                    std::fflush(stdout);
                    return board_->reconnect(fd, false);
                }
                if (attempt < kRejoinAttempts) return findNewHost(attempt + 1);
                onSessionEnded("The host left and the new host could not be reached.");
            });
    }

    void quit() {
        quitting_ = true;
        if (board_) onSessionEnded("Interrupted.");
        else gtk_main_quit();
    }

    // Called from inside board callbacks: tear down from an idle instead.
    void onSessionEnded(const std::string& reason) {
        endReason_ = reason;
        if (!teardownIdle_)
            teardownIdle_ = g_idle_add(
                +[](gpointer self) -> gboolean {
                    static_cast<App*>(self)->teardown();
                    return G_SOURCE_REMOVE;
                },
                this);
    }

    void teardown() {
        teardownIdle_ = 0;
        finder_.reset();
        uint32_t myId = board_ ? board_->myId() : 0;
        board_.reset();
        if (host_) {
            // Pass the room on to the earliest-joined user, or close it.
            if (host_->handOver(myId))
                std::printf("Handed the room over to the next user\n");
            host_.reset();
        }
        std::printf("Session ended: %s\n", endReason_.c_str());
        std::fflush(stdout);
        if (autoMode_ || quitting_) {
            gtk_main_quit();
            return;
        }
        setStatus(endReason_);
        gtk_widget_show_all(lobby_);
    }

    Options opt_;
    bool autoMode_ = false;
    bool quitting_ = false;
    int exitCode_ = 0;
    std::unique_ptr<RoomFinder> finder_;
    std::unique_ptr<Host> host_;
    std::unique_ptr<Board> board_;
    guint teardownIdle_ = 0;
    std::string endReason_;
    std::string sessionName_, sessionRoom_;
    bool nextIsMe_ = false;

    GtkWidget* lobby_ = nullptr;
    GtkWidget* nameEntry_ = nullptr;
    GtkWidget* createBtn_ = nullptr;
    GtkWidget* roomEntry_ = nullptr;
    GtkWidget* joinBtn_ = nullptr;
    GtkWidget* status_ = nullptr;
};

}  // namespace

int main(int argc, char** argv) {
    std::signal(SIGPIPE, SIG_IGN);  // we use MSG_NOSIGNAL too; belt and braces
    gtk_init(&argc, &argv);
    Options o;
    if (!parseArgs(argc, argv, o)) {
        usage(argv[0]);
        return 2;
    }
    App app(std::move(o));
    return app.run();
}
