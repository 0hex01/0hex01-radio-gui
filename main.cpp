#include <gtkmm.h>
#include <gio/gio.h>
#include <glib-unix.h>
#include <csignal>
#include "vendor/json.hpp"
#include <atomic>
#include <ctime>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <thread>

using Json = nlohmann::json;

static std::string logPath() {
    const char* h = std::getenv("HOME");
    return std::string(h ? h : "/tmp") + "/.radio-gui-debug.log";
}
static void log(const std::string& msg) {
    std::ofstream f(logPath(), std::ios::app);
    char buf[32];
    std::time_t t = std::time(nullptr);
    std::strftime(buf, sizeof buf, "%F %T", std::localtime(&t));
    f << buf << " " << msg << '\n';
    std::cerr << buf << " " << msg << '\n';
}

// curl gets credentials via stdin, never via the process command line.
static std::string run(const std::vector<std::string>& args,
                       const std::string& input = {}) {
    std::vector<const char*> argv;
    for (const auto& s : args) argv.push_back(s.c_str());
    argv.push_back(nullptr);
    GError* error = nullptr;
    auto flags = static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE |
        G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE);
    GSubprocess* p = g_subprocess_newv(argv.data(), flags, &error);
    if (!p) {
        std::string message = error->message;
        g_error_free(error);
        throw std::runtime_error(message);
    }
    gchar *out = nullptr, *err = nullptr;
    bool ok = g_subprocess_communicate_utf8(p, input.c_str(), nullptr, &out, &err, &error);
    std::string result = out ? out : "";
    std::string message = error ? error->message : (err ? err : "");
    bool success = ok && g_subprocess_get_successful(p);
    g_free(out); g_free(err);
    if (error) g_error_free(error);
    g_object_unref(p);
    if (!success) throw std::runtime_error(message.empty() ? "Command failed" : message);
    return result;
}

class Api {
    std::string base;
public:
    explicit Api(std::string url = "http://127.0.0.1:8082") : base(std::move(url)) {}
    Json request(const std::string& path, const Json& body = nullptr) const {
        std::ifstream file(Glib::get_home_dir() + "/.remote-radio-token");
        std::string token;
        std::getline(file, token);
        if (token.empty()) throw std::runtime_error("Missing ~/.remote-radio-token. Set up the radio API first.");
        // Reject characters that could inject curl config directives.
        if (token.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            throw std::runtime_error("Invalid local API token format");
        std::vector<std::string> args = {"curl", "--silent", "--show-error",
            "--noproxy", "*", "--connect-timeout", "2", "--max-time",
            body.is_null() ? "8" : "120", "--config", "-", base + path};
        std::string config = "header = \"Authorization: Bearer " + token + "\"\n";
        if (!body.is_null()) {
            args.insert(args.end(), {"--header", "Content-Type: application/json",
                "--data-binary", body.dump()});
        }
        log("API " + path + (body.is_null() ? " GET" : " POST body=" + body.dump().substr(0, 500)));
        std::string raw;
        try { raw = run(args, config); }
        catch (const std::exception& e) { log("API " + path + " TRANSPORT FAIL: " + e.what()); throw; }
        log("API " + path + " reply=" + raw.substr(0, 500));
        auto result = Json::parse(raw);
        if (result.contains("error")) throw std::runtime_error(result["error"].get<std::string>());
        return result;
    }
};

class RadioWindow : public Gtk::Window {
    struct Columns : Gtk::TreeModel::ColumnRecord {
        Gtk::TreeModelColumn<bool> checked, directory;
        Gtk::TreeModelColumn<int> index;
        Gtk::TreeModelColumn<Glib::ustring> title, path, marker, add;
        Columns() { add_column(); }
        void add_column() {
            Gtk::TreeModel::ColumnRecord::add(checked);
            Gtk::TreeModel::ColumnRecord::add(directory);
            Gtk::TreeModel::ColumnRecord::add(index);
            Gtk::TreeModel::ColumnRecord::add(title);
            Gtk::TreeModel::ColumnRecord::add(path);
            Gtk::TreeModel::ColumnRecord::add(marker);
            Gtk::TreeModel::ColumnRecord::add(add);
        }
    } cols;
    Gtk::Box root{Gtk::ORIENTATION_VERTICAL, 12}, header{Gtk::ORIENTATION_HORIZONTAL, 12};
    Gtk::Box commands{Gtk::ORIENTATION_HORIZONTAL, 6}, routing{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Box libraryBox{Gtk::ORIENTATION_VERTICAL, 8}, playlistBox{Gtk::ORIENTATION_VERTICAL, 8};
    Gtk::Box browseBar{Gtk::ORIENTATION_HORIZONTAL, 6}, selectionBar{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Box transport{Gtk::ORIENTATION_HORIZONTAL, 6}, modes{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Paned panes{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Label title{"0hex01 RADIO"}, connection{"Connecting…"}, station{"Station status unavailable"};
    Gtk::Label folder{"Music"}, queueStatus{"VLC playlist"}, selectionText{"No tracks selected"};
    Gtk::Label notice{"Ready"}, hint{"Select a playlist song to play it or add beneath it."};
    Gtk::Button connectButton{"Disconnect"};
    Gtk::ScrolledWindow libraryScroll, playlistScroll;
    Gtk::TreeView library, playlist;
    Glib::RefPtr<Gtk::ListStore> libraryModel, playlistModel;
    Gtk::Button *addSelected = nullptr, *replaceSelected = nullptr, *order = nullptr, *random = nullptr;
    std::vector<Gtk::Widget*> actionWidgets;
    std::map<std::string, Json> selected;
    std::string currentPath;
    Json tracks = Json::array();
    int current = -1;
    bool connectedIntent = true, busy = false, polling = false, loaded = false;
    unsigned generation = 0;
    Api api;

    // One worker serializes mutations, including rapid Next/Last taps.
    std::mutex mutex;
    std::condition_variable wake;
    std::deque<std::function<void()>> tasks, completions;
    bool quitting = false;
    std::thread worker;
    Glib::Dispatcher dispatcher;
    sigc::connection timer;

    void enqueue(std::function<void()> task) {
        { std::lock_guard<std::mutex> guard(mutex); tasks.push_back(std::move(task)); }
        wake.notify_one();
    }
    void complete(std::function<void()> fn) {
        { std::lock_guard<std::mutex> guard(mutex); completions.push_back(std::move(fn)); }
        dispatcher.emit();
    }
    void drain() {
        std::deque<std::function<void()>> ready;
        { std::lock_guard<std::mutex> guard(mutex); ready.swap(completions); }
        for (auto& fn : ready) fn();
    }
    Gtk::Button* button(Gtk::Box& box, const std::string& label,
                         std::function<void()> action, bool control = true) {
        auto b = Gtk::manage(new Gtk::Button(label));
        b->signal_clicked().connect(std::move(action));
        box.pack_start(*b, Gtk::PACK_SHRINK);
        if (control) actionWidgets.push_back(b);
        return b;
    }
    // one button that flips between an on and off state/command each press
    Gtk::Button* toggle(Gtk::Box& box, const std::string& on,
                        const std::string& off, const std::string& onCmd,
                        const std::string& offCmd, bool offArg = false) {
        auto* b = button(box, on + "\n(off)", [] {});
        auto state = std::make_shared<bool>(false);
        b->signal_clicked().connect([this, b, state, on, off, onCmd, offCmd, offArg] {
            *state = !*state;
            b->set_label((*state ? off : on) + (*state ? "\n(on)" : "\n(off)"));
            Json j = {{"command", *state ? offCmd : onCmd}};
            if (!*state && offArg) j["arg"] = "off";
            mutate("/api/command", j, *state ? off : on);
        });
        return b;
    }
    bool confirm(const std::string& question) {
        Gtk::MessageDialog dialog(*this, question, false, Gtk::MESSAGE_QUESTION,
                                  Gtk::BUTTONS_OK_CANCEL, true);
        return dialog.run() == Gtk::RESPONSE_OK;
    }
    // Never lock the UI on request latency - actions queue on the worker
    // and land in order. Only service() uses busy (systemctl is quick).
    void sensitivity() {
        for (auto* w : actionWidgets) w->set_sensitive(connectedIntent);
        addSelected->set_sensitive(connectedIntent && !selected.empty());
        replaceSelected->set_sensitive(connectedIntent && !selected.empty());
    }
    void updateSelection() {
        selectionText.set_text(std::to_string(selected.size()) + " files / folders selected");
        sensitivity();
    }
    int selectedIndex() const {
        auto row = const_cast<Gtk::TreeView&>(playlist).get_selection()->get_selected();
        return row ? (*row)[cols.index] : -1;
    }
    void render(const Json& data) {
        Json next = data.value("tracks", Json::array());
        int playing = data.value("current", -1);
        if (next != tracks) {
            // Indices are only valid for this exact queue snapshot.
            playlistModel->clear();
            tracks = next;
            for (size_t i = 0; i < tracks.size(); ++i) {
                auto row = *playlistModel->append();
                row[cols.index] = static_cast<int>(i);
                row[cols.title] = tracks[i].get<std::string>();
            }
        }
        current = playing;
        for (auto row : playlistModel->children())
            row[cols.marker] = row[cols.index] == current ? "▶" : "";
        queueStatus.set_text(std::to_string(tracks.size()) + " tracks · " +
            data.value("playback", "Unknown"));
        bool shuffled = data.value("random", false);
        order->get_style_context()->remove_class("active-mode");
        random->get_style_context()->remove_class("active-mode");
        (shuffled ? random : order)->get_style_context()->add_class("active-mode");
    }
    void poll() {
        if (!connectedIntent || busy || polling) return;
        polling = true;
        auto epoch = generation;
        enqueue([this, epoch] {
            Json status, queue;
            std::string error, queueError;
            try {
                status = api.request("/api/status");
                try { queue = api.request("/api/playlist"); }
                catch (const std::exception& e) { queueError = e.what(); }
            } catch (const std::exception& e) { error = e.what(); }
            complete([this, epoch, status, queue, error, queueError] {
                polling = false;
                if (epoch != generation || !connectedIntent) return;
                if (!error.empty()) {
                    connection.set_text("Connection lost · retrying");
                    station.set_text("Station status unavailable");
                    notice.set_text(error);
                    return;
                }
                connection.set_text("Connected · local radio");
                station.set_text(std::string(status.value("active", false) ? "LIVE" : "OFFLINE") +
                    " · " + std::to_string(status.value("listeners", 0)) + " listeners");
                if (!queue.is_null()) render(queue);
                else queueStatus.set_text("VLC unavailable · start stream to open it");
                if (!loaded) { loaded = true; browse(""); }
            });
        });
    }
    void browse(const std::string& path) {
        if (!connectedIntent) return;
        auto epoch = generation;
        enqueue([this, path, epoch] {
            Json data; std::string error;
            gchar* escaped = g_uri_escape_string(path.c_str(), "/", false);
            try { data = api.request(std::string("/api/music/") + escaped); }
            catch (const std::exception& e) { error = e.what(); }
            g_free(escaped);
            complete([this, path, epoch, data, error] {
                if (epoch != generation) return;
                if (!error.empty()) { notice.set_text(error); return; }
                currentPath = path;
                folder.set_text(path.empty() ? "Music" : "Music / " + path);
                libraryModel->clear();
                for (const auto& group : {"directories", "files"}) {
                    bool dir = std::string(group) == "directories";
                    for (const auto& item : data.value(group, Json::array())) {
                        auto row = *libraryModel->append();
                        std::string p = dir ? item.at("path").get<std::string>() :
                                              item.at("relative_path").get<std::string>();
                        row[cols.path] = p;
                        row[cols.title] = (dir ? "▸ " : "") + item.at("name").get<std::string>();
                        row[cols.directory] = dir;
                        row[cols.checked] = selected.count(p) != 0;
                        row[cols.add] = "+";
                    }
                }
            });
        });
    }
    // Commands queue on the worker and render when the server replies -
    // the UI stays live instead of freezing on VLC confirmation latency.
    void mutate(const std::string& endpoint, Json body, const std::string& message,
                bool clearSelection = false) {
        if (!connectedIntent) { log("ACTION '" + message + "' ignored: not connected"); return; }
        log("ACTION " + message);
        notice.set_text(message + "…");
        if (clearSelection) {
            selected.clear();
            for (auto row : libraryModel->children()) row[cols.checked] = false;
            updateSelection();
        }
        enqueue([this, endpoint, body, message] {
            Json result; std::string error;
            try { result = api.request(endpoint, body); }
            catch (const std::exception& e) { error = e.what(); }
            complete([this, result, error, message] {
                if (error.empty()) {
                    if (result.contains("tracks")) render(result);
                    notice.set_text(message + " · done");
                } else { log("ERROR " + message + ": " + error); notice.set_text("ERROR: " + error); }
                poll();
            });
        });
    }
    void action(const std::string& name) {
        Json body{{"action", name}};
        int index = selectedIndex();
        if (name == "play" && index >= 0) {
            body = {{"action", "playat"}, {"index", index}};
        }
        mutate("/api/playlist", body, name == "previous" ? "Last track" : name);
    }
    void addItems(Json items, bool replace = false) {
        if (items.empty()) return;
        if (replace && !confirm("Replace the VLC playlist with the selected music and play it?")) return;
        Json body{{"action", replace ? "replace" : "add"}, {"selections", items}};
        int index = selectedIndex();
        if (!replace && index >= 0) body["after"] = index;
        mutate("/api/playlist", body, replace ? "Play selected" : "Add music", true);
    }
    Json selection() const {
        Json items = Json::array();
        for (const auto& pair : selected) items.push_back(pair.second);
        return items;
    }
    void service(bool start) {
        if (!start && !confirm("Stop the broadcast? Listeners will lose the stream.")) return;
        if (busy) return;
        busy = true; sensitivity();
        notice.set_text(start ? "Starting stream…" : "Stopping stream…");
        enqueue([this, start] {
            std::string error;
            try {
                // Use the existing supervisor so Stream Off is not immediately
                // undone by its Restart=always policy.
                run({"systemctl", "--user", start ? "start" : "stop", "0hex01-stream.service"});
                if (start) {
                    run({"rm", "-f", "/tmp/stream-standby"});
                    // open the special VLC window like the other command
                    // buttons do - straight call, no service dependency
                    run({"bash", "/home/user/CascadeProjects/0hex01-radio/bin/stream-gui"});
                }
            } catch (const std::exception& e) { error = e.what(); }
            complete([this, start, error] {
                busy = false; sensitivity();
                notice.set_text(error.empty() ? (start ? "Stream starting · VLC will open" : "Stream stopped") : error);
                poll();
            });
        });
    }
public:
    explicit RadioWindow(const std::string& base) : api(base) {
        set_title("0hex01 Radio GUI");
        set_default_size(1160, 760);
        set_position(Gtk::WIN_POS_CENTER);
        root.set_margin_start(18); root.set_margin_end(18);
        root.set_margin_top(16); root.set_margin_bottom(16);
        add(root);
        title.get_style_context()->add_class("title");
        title.set_halign(Gtk::ALIGN_START);
        header.pack_start(title, Gtk::PACK_EXPAND_WIDGET);
        header.pack_start(connection, Gtk::PACK_SHRINK);
        header.pack_start(connectButton, Gtk::PACK_SHRINK);
        root.pack_start(header, Gtk::PACK_SHRINK);
        station.set_halign(Gtk::ALIGN_START);
        root.pack_start(station, Gtk::PACK_SHRINK);
        // stream on/off toggle - start fires the stream command, stop uses
        // the supervisor so Restart=always doesn't undo it
        {
            auto* b = button(commands, "Start stream\n(off)", [] {});
            auto state = std::make_shared<bool>(false);
            b->signal_clicked().connect([this, b, state] {
                if (*state) { service(false); b->set_label("Start stream\n(off)"); }
                else {
                    mutate("/api/command", {{"command", "stream"}}, "Stream starting");
                    b->set_label("Stop stream\n(on)");
                }
                *state = !*state;
            });
        }
        const std::vector<std::pair<std::string, std::string>> controls = {
            {"Mic + headphones", "stream-michp"}, {"All desktop audio", "stream-all"},
            {"Bluetooth phone", "stream-phone"}, {"Bluetooth mic", "stream-micbt"},
            {"Meet mute", "meet-mute"}};
        for (const auto& [label, cmd] : controls) {
            auto* b = button(routing, label, [this, label, cmd] {
                if (cmd == "stream-all" && !confirm("Broadcast all desktop audio? Stop any local playback of this station first to avoid a feedback loop.")) return;
                mutate("/api/command", {{"command", cmd}}, label);
            });
            b->set_tooltip_text(cmd);
        }
        toggle(routing, "Mic on", "Mic off", "stream-micon", "stream-micoff");
        toggle(routing, "Speakers on", "Speakers off", "stream-spk", "stream-nospk");
        toggle(routing, "Headset", "Headset off", "stream-headset", "stream-headset", true);
        toggle(routing, "Firefox", "Firefox off", "stream-firefox", "stream-firefox", true);
        root.pack_start(commands, Gtk::PACK_SHRINK);
        root.pack_start(routing, Gtk::PACK_SHRINK);
        root.pack_start(panes, Gtk::PACK_EXPAND_WIDGET);
        panes.pack1(libraryBox, true, false); panes.pack2(playlistBox, true, false);
        panes.set_position(520);
        button(browseBar, "Music", [this] { browse(""); });
        button(browseBar, "Up", [this] {
            auto slash = currentPath.rfind('/');
            browse(slash == std::string::npos ? "" : currentPath.substr(0, slash));
        });
        button(browseBar, "Refresh", [this] { browse(currentPath); });
        browseBar.pack_start(folder);
        folder.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
        libraryBox.pack_start(browseBar, Gtk::PACK_SHRINK);
        libraryModel = Gtk::ListStore::create(cols);
        library.set_model(libraryModel);
        library.append_column_editable("Select", cols.checked);
        library.append_column("Music library", cols.title);
        library.get_column(1)->set_expand(true);
        library.set_tooltip_text("Double-click a folder to open it. Click + to add all audio in that folder and its subfolders.");
        auto* toggle = dynamic_cast<Gtk::CellRendererToggle*>(library.get_column_cell_renderer(0));
        toggle->signal_toggled().connect([this](const Glib::ustring& p) {
            auto it = libraryModel->get_iter(p);
            if (!it) return;
            auto row = *it;
            std::string path = Glib::ustring(row[cols.path]);
            bool wasSelected = selected.count(path);
            row[cols.checked] = !wasSelected;
            if (wasSelected) selected.erase(path);
            else selected[path] = {{"type", row[cols.directory] ? "directory" : "file"}, {"path", path}};
            updateSelection();
        });
        library.signal_row_activated().connect([this](const Gtk::TreeModel::Path& path, Gtk::TreeViewColumn* column) {
            auto row = *libraryModel->get_iter(path);
            if (row[cols.directory]) browse(Glib::ustring(row[cols.path]));
        });
        libraryScroll.add(library); libraryScroll.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
        libraryBox.pack_start(libraryScroll);
        libraryBox.pack_start(selectionText, Gtk::PACK_SHRINK);
        addSelected = button(selectionBar, "Add selected", [this] { addItems(selection()); });
        replaceSelected = button(selectionBar, "Play selected", [this] { addItems(selection(), true); });
        button(selectionBar, "Clear selection", [this] {
            selected.clear();
            for (auto row : libraryModel->children()) row[cols.checked] = false;
            updateSelection();
        });
        libraryBox.pack_start(selectionBar, Gtk::PACK_SHRINK);
        playlistBox.pack_start(queueStatus, Gtk::PACK_SHRINK);
        playlistModel = Gtk::ListStore::create(cols); playlist.set_model(playlistModel);
        playlist.append_column("", cols.marker);
        playlist.append_column("VLC playlist", cols.title);
        playlist.get_column(1)->set_expand(true);
        playlistScroll.add(playlist); playlistScroll.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
        playlistBox.pack_start(playlistScroll);
        playlist.signal_row_activated().connect([this](const Gtk::TreeModel::Path&, Gtk::TreeViewColumn*) { action("play"); });
        for (const auto& p : std::vector<std::pair<std::string, std::string>>{
            {"Last", "previous"}, {"Play", "play"}, {"Pause", "pause"}, {"Stop", "stop"}, {"Next", "next"}})
            button(transport, p.first, [this, a = p.second] { action(a); });
        playlistBox.pack_start(transport, Gtk::PACK_SHRINK);
        button(modes, "Play playlist", [this] { action("queue"); });
        order = button(modes, "In order", [this] { action("order"); });
        random = button(modes, "Random", [this] { action("random"); });
        button(modes, "Clear", [this] {
            if (confirm("Clear the VLC playlist?")) action("clear");
        });
        playlistBox.pack_start(modes, Gtk::PACK_SHRINK);
        auto clearPick = Gtk::manage(new Gtk::Button("Deselect song · add at end"));
        clearPick->signal_clicked().connect([this] { playlist.get_selection()->unselect_all(); });
        playlistBox.pack_start(*clearPick, Gtk::PACK_SHRINK);
        hint.set_line_wrap(true);
        playlistBox.pack_start(hint, Gtk::PACK_SHRINK);
        notice.set_halign(Gtk::ALIGN_START); notice.set_line_wrap(true);
        notice.set_max_width_chars(130); notice.set_selectable(true);
        root.pack_start(notice, Gtk::PACK_SHRINK);

        connectButton.signal_clicked().connect([this] {
            connectedIntent = !connectedIntent; ++generation;
            connectButton.set_label(connectedIntent ? "Disconnect" : "Connect");
            sensitivity();
            if (connectedIntent) {
                // Connect = go live: ensure the rig runs and clear the
                // standby flag so the station reports LIVE again.
                connection.set_text("Connecting…");
                enqueue([this] {
                    try { run({"systemctl", "--user", "start", "0hex01-stream.service"}); }
                    catch (...) { }
                    try { run({"rm", "-f", "/tmp/stream-standby"}); } catch (...) { }
                    complete([this] { if (connectedIntent) poll(); });
                });
            } else {
                // Disconnect = end the local session: special VLC closes
                // and audio returns to speakers; the broadcast keeps
                // running so remote clients can still connect.
                connection.set_text("Closing session…");
                enqueue([this] {
                    shutdownRig();
                    complete([this] {
                        if (connectedIntent) return;
                        connection.set_text("Disconnected · stream still live");
                    });
                });
            }
        });
        dispatcher.connect(sigc::mem_fun(*this, &RadioWindow::drain));
        worker = std::thread([this] {
            for (;;) {
                std::function<void()> task;
                { std::unique_lock<std::mutex> guard(mutex);
                  wake.wait(guard, [this] { return quitting || !tasks.empty(); });
                  if (quitting) break;
                  task = std::move(tasks.front()); tasks.pop_front(); }
                task();
            }
        });
        timer = Glib::signal_timeout().connect([this] { poll(); return true; }, 3000);
        show_all_children(); updateSelection();
        // Only start the API, never start the broadcast merely by opening the UI.
        enqueue([this, base] {
            if (base == "http://127.0.0.1:8082") {
                try { run({"systemctl", "--user", "start", "remote-radio-api.service"}); }
                catch (...) { /* poll exposes the actual connectivity error */ }
            }
            complete([this] { poll(); });
        });
    }
    // Closing the control panel also ends the broadcast session: stopping
    // the service runs stream-mix cleanup, which returns the default sink
    // to the real card and unloads the tap so speakers work normally.
    bool on_delete_event(GdkEventAny*) override {
        shutdownRig();
        return false;   // allow the window to close
    }
public:
    // Disconnect/exit = end the local session ONLY: close the special VLC
    // window and give the speakers back. The stream service stays running
    // (tunnel + encoder stay live so the phone can still connect; the API
    // relaunches VLC on the next playlist action).
    static void shutdownRig() {
        log("SHUTDOWN: closing special VLC, station offline, restoring speakers (service stays live)");
        // Station reads OFFLINE while the rig keeps running.
        try { run({"bash", "-c", "touch /tmp/stream-standby; rm -f /tmp/stream-listeners"}); }
        catch (...) { }
        try { run({"pkill", "-f", "http-port 8090"}); } catch (...) { }
        try { run({"bash", "-c", "sleep 1; pkill -9 -f 'http-port 8090' 2>/dev/null; true"}); }
        catch (...) { }
        // Hard guarantee even if service cleanup didn't run: default sink =
        // real card, port = speakers, unmuted. Safe to apply every time.
        try {
            std::string real = run({"bash", "-c",
                "pactl list short sinks | awk '$2 ~ /^alsa_output/ {print $2; exit}'"});
            while (!real.empty() && (real.back() == '\n' || real.back() == ' ')) real.pop_back();
            if (!real.empty()) {
                run({"pactl", "set-default-sink", real});
                run({"pactl", "set-sink-port", real, "analog-output-speaker"});
                run({"pactl", "set-sink-mute", real, "0"});
            }
        } catch (...) { }
        log("SHUTDOWN done");
    }
    ~RadioWindow() override {
        timer.disconnect();
        { std::lock_guard<std::mutex> guard(mutex); quitting = true; tasks.clear(); }
        wake.notify_one();
        if (worker.joinable()) worker.join();
    }
};

static void theme() {
    auto css = Gtk::CssProvider::create();
    // Exact palette extracted from the installed Shorts 1.0.1 stylesheet.
    css->load_from_data(R"CSS(
window, dialog { background: #1e1e1e; color: #ffffff; font-family: "Segoe UI", Arial, sans-serif; font-size: 13px; }
label { color: #a0a0a0; }
label.title { color: #ffffff; font-size: 25px; font-weight: bold; }
button { background: #3a3a3a; color: #ffffff; border: 1px solid #3a3a3a; border-radius: 4px; padding: 7px 10px; box-shadow: none; }
button:hover { background: #4a4a4a; border-color: #5a5a5a; }
button:active { background: #2a2a2a; }
button:disabled { background: #2a2a2a; color: #5a5a5a; }
button label { color: inherit; }
button.active-mode { background: #3daee9; color: #000000; }
treeview { background: #252525; color: #ffffff; }
treeview:selected { background: #3daee9; color: #000000; }
treeview.view { -GtkTreeView-vertical-separator: 14; }
treeview header button { background: #2d2d2d; }
scrolledwindow { border: 1px solid #3d3d3d; border-radius: 4px; }
scrollbar { background: #252525; }
scrollbar slider { background: #5a5a5a; min-width: 10px; min-height: 20px; border-radius: 5px; }
paned > separator { background: #3d3d3d; min-width: 6px; }
check { background: #2d2d2d; border: 1px solid #a0a0a0; }
check:checked { background: #3daee9; color: #000000; }
)CSS");
    Gtk::StyleContext::add_provider_for_screen(Gdk::Screen::get_default(), css,
                                               GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

int main(int argc, char** argv) {
    std::string base = "http://127.0.0.1:8082";
    if (const char* value = std::getenv("RADIO_GUI_API")) base = value;
    // Restricted to loopback: the token must never be sent to an arbitrary host.
    if (base.rfind("http://127.0.0.1:", 0) != 0 ||
        base.find_first_not_of("0123456789", 17) != std::string::npos) {
        std::cerr << "RADIO_GUI_API must be http://127.0.0.1:<port>\n"; return 1;
    }
    try {
        if (argc > 1 && std::string(argv[1]) == "--check") {
            Api api(base);
            auto status = api.request("/api/status");
            auto queue = api.request("/api/playlist");
            auto music = api.request("/api/music");
            std::cout << "API reachable; playlist tracks=" << queue.at("count")
                      << "; music folders=" << music.at("directories").size()
                      << "; listeners=" << status.at("listeners") << "\n";
            return 0;
        }
        auto app = Gtk::Application::create(argc, argv, "org.hex01.RadioGui");
        theme();
        RadioWindow window(base);
        // Any termination path (kill, Ctrl-C, session end) goes through the
        // window close handler so the rig always tears down cleanly.
        auto onSignal = [](gpointer w) -> gboolean {
            log("SIGNAL received - closing");
            static_cast<Gtk::Window*>(w)->close();
            return G_SOURCE_REMOVE;
        };
        g_unix_signal_add(SIGINT, onSignal, &window);
        g_unix_signal_add(SIGTERM, onSignal, &window);
        g_unix_signal_add(SIGHUP, onSignal, &window);
        return app->run(window);
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n'; return 1;
    }
}
