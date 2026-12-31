// 0hex01 RADIO CONSOLE 2.0 - broadcast desk for the stream rig.
//
// Layout follows a real broadcast console (Sonifex S2 / Studer OnAir):
//   header:  brand, ON AIR lamp, MIC LIVE lamp, clock, listener count
//   strips:  dynamic MIC strips + MUSIC / MEET / SFX buses
//            AIR (assign to broadcast), PFL (cue to headset), MUTE, fader,
//            stereo LED meter per strip
//   master:  PGM meter+fader, big ON AIR button, MON meter+fader
//   rack:    routing toggles that don't live on a strip
//
// AIR gating: each strip owns a dedicated source->broadcast (or
// bus.monitor->broadcast) module-loopback, so channels gate independently.
// All pactl/parec work runs on the Worker thread; GTK is only touched from
// the main loop. Strip mutable state lives in shared_ptr<Core> - worker
// lambdas capture the Core, never the widget, so a hot-unplugged strip can
// be destroyed without pending tasks dereferencing it.
#include <gtkmm.h>
#include <gio/gio.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>
#include "vendor/json.hpp"

using Json = nlohmann::json;

static const char* OUT = "broadcast";          // encoder reads broadcast.monitor
static const char* B   = "/home/user/CascadeProjects/0hex01-radio/bin";

static void log(const std::string& msg) {
    std::ofstream f("/tmp/radio-gui2.log", std::ios::app);
    char buf[32]; std::time_t t = std::time(nullptr);
    std::strftime(buf, sizeof buf, "%F %T", std::localtime(&t));
    f << buf << " " << msg << '\n';
}

// ---------- subprocess helpers (call from worker thread only) ----------
static std::string run(const std::vector<std::string>& args,
                       const char* input = nullptr) {
    std::vector<const char*> argv;
    for (const auto& s : args) argv.push_back(s.c_str());
    argv.push_back(nullptr);
    GError* e = nullptr;
    GSubprocess* p = g_subprocess_newv(argv.data(),
        static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDIN_PIPE |
                                      G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                      G_SUBPROCESS_FLAGS_STDERR_PIPE), &e);
    if (!p) { if (e) g_error_free(e); return ""; }
    gchar* out = nullptr; gchar* err = nullptr;
    g_subprocess_communicate_utf8(p, input, nullptr, &out, &err, &e);
    std::string r = out ? out : "";
    g_free(out); g_free(err);
    if (e) g_error_free(e);
    g_object_unref(p);
    return r;
}
static void shell(const std::string& cmd) {
    GSubprocess* p = g_subprocess_new(G_SUBPROCESS_FLAGS_NONE, nullptr,
                                    "/bin/bash", "-c", cmd.c_str(), nullptr);
    if (p) g_object_unref(p);
}
static std::vector<std::string> secondField(const std::string& listing) {
    std::vector<std::string> v;
    std::istringstream is(listing);
    for (std::string l; std::getline(is, l);) {
        auto t = l.find('\t');
        if (t == std::string::npos) continue;
        auto t2 = l.find('\t', t + 1);
        v.push_back(l.substr(t + 1, t2 == std::string::npos ? t2 : t2 - t - 1));
    }
    return v;
}
static std::vector<std::string> sinks() {
    return secondField(run({"pactl", "list", "short", "sinks"}));
}
static std::vector<std::string> sources() {
    std::vector<std::string> v;
    for (auto& s : secondField(run({"pactl", "list", "short", "sources"})))
        if (s.find("monitor") == std::string::npos) v.push_back(s);
    return v;
}
// {index -> (source, sink)} for loaded module-loopbacks
static std::map<int, std::pair<std::string, std::string>> loopbacks() {
    std::map<int, std::pair<std::string, std::string>> m;
    std::istringstream is(run({"pactl", "list", "short", "modules"}));
    for (std::string l; std::getline(is, l);) {
        if (l.find("module-loopback") == std::string::npos) continue;
        std::string src, dst;
        auto grab = [&](const char* k, std::string& o) {
            auto p = l.find(k);
            if (p == std::string::npos) return;
            p += std::strlen(k);
            auto end = l.find_first_of(" \t", p);
            o = l.substr(p, end == std::string::npos ? end : end - p);
        };
        grab("source=", src); grab("sink=", dst);
        if (!src.empty() && !dst.empty()) m[std::atoi(l.c_str())] = {src, dst};
    }
    return m;
}
static int loopLoad(const std::string& src, const std::string& dst) {
    return std::atoi(run({"pactl", "load-module", "module-loopback",
                          "source=" + src, "sink=" + dst,
                          "latency_msec=10"}).c_str());
}
static int loopFind(const std::string& src, const std::string& dst) {
    for (auto& [i, sd] : loopbacks())
        if (sd.first == src && sd.second == dst) return i;
    return -1;
}
// per-sink-input block info - fields never bleed across blocks
struct SinkInput { int id; std::string sink, app; bool muted; };
static std::vector<SinkInput> sinkInputs() {
    std::vector<SinkInput> v;
    std::istringstream is(run({"pactl", "list", "sink-inputs"}));
    SinkInput cur{-1, "", "", false};
    bool open = false;
    for (std::string l; std::getline(is, l);) {
        if (l.rfind("Sink Input #", 0) == 0) {
            if (open && cur.id >= 0) v.push_back(cur);
            cur = SinkInput{std::atoi(l.c_str() + 12), "", "", false};
            open = true; continue;
        }
        if (!open) continue;
        auto s = l.find_first_not_of(" \t");
        if (s == std::string::npos) continue;
        std::string line = l.substr(s);
        if (line.rfind("Sink:", 0) == 0) {
            auto lt = line.find('<'), gt = line.find('>');
            cur.sink = (lt != std::string::npos && gt != std::string::npos)
                       ? line.substr(lt + 1, gt - lt - 1) : line.substr(5);
        } else if (line.rfind("Mute:", 0) == 0) {
            cur.muted = line.find("yes") != std::string::npos;
        } else if (line.find("application.name") != std::string::npos) {
            auto q1 = line.find('"'), q2 = line.rfind('"');
            if (q1 != std::string::npos && q2 > q1)
                cur.app = line.substr(q1 + 1, q2 - q1 - 1);
        }
    }
    if (open && cur.id >= 0) v.push_back(cur);
    return v;
}
static bool anySourceMuted() {
    std::istringstream is(run({"pactl", "list", "sources"}));
    bool inBlock = false, isMon = false;
    for (std::string l; std::getline(is, l);) {
        if (l.rfind("Source #", 0) == 0) { inBlock = true; isMon = false; continue; }
        if (!inBlock) continue;
        auto s = l.find_first_not_of(" \t");
        if (s == std::string::npos) continue;
        std::string line = l.substr(s);
        if (line.rfind("Name:", 0) == 0)
            isMon = line.find(".monitor") != std::string::npos;
        else if (line.rfind("Mute:", 0) == 0 && !isMon)
            return line.find("yes") != std::string::npos;
    }
    return false;
}
static bool streamLive() {
    // service state is authoritative - an orphan encoder vlc can linger
    // after the unit stops and would keep the lamp lit forever
    return std::system("systemctl --user is-active --quiet 0hex01-stream.service") == 0;
}
static int listeners() {
    std::ifstream f("/tmp/stream-listeners");
    int n = 0; f >> n; return n;
}

// ---------- worker queue + main-loop dispatch ----------
class Worker {
    std::mutex m; std::condition_variable cv;
    std::deque<std::function<void()>> q, done;
    bool quit = false;
    std::thread th;
    Glib::Dispatcher disp;
public:
    Worker() {
        th = std::thread([this] {
            for (;;) {
                std::function<void()> t;
                { std::unique_lock<std::mutex> g(m);
                  cv.wait(g, [&] { return quit || !q.empty(); });
                  if (quit) return;
                  t = std::move(q.front()); q.pop_front(); }
                t();
            }
        });
    }
    ~Worker() { { std::lock_guard<std::mutex> g(m); quit = true; }
                cv.notify_all(); th.join(); }
    void post(std::function<void()> t) {
        { std::lock_guard<std::mutex> g(m); q.push_back(std::move(t)); }
        cv.notify_one();
    }
    void back(std::function<void()> t) {
        { std::lock_guard<std::mutex> g(m); done.push_back(std::move(t)); }
        disp.emit();
    }
    sigc::connection connect(sigc::slot<void> s) { return disp.connect(std::move(s)); }
    void drain() {
        std::deque<std::function<void()>> r;
        { std::lock_guard<std::mutex> g(m); r.swap(done); }
        for (auto& f : r) f();
    }
};

// ---------- remote-radio API (playlist / music browser / status) ----------
// curl gets the bearer token via --config on stdin, never on argv.
class Api {
    std::string base;
public:
    explicit Api(std::string url = "http://127.0.0.1:8082") : base(std::move(url)) {}
    Json request(const std::string& path, const Json& body = nullptr) const {
        std::ifstream file(Glib::get_home_dir() + "/.remote-radio-token");
        std::string token;
        std::getline(file, token);
        if (token.empty())
            throw std::runtime_error("missing ~/.remote-radio-token");
        if (token.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
            throw std::runtime_error("invalid api token");
        std::vector<std::string> args = {"curl", "--silent", "--noproxy", "*",
            "--connect-timeout", "2", "--max-time",
            body.is_null() ? "8" : "120", "--config", "-", base + path};
        std::string config = "header = \"Authorization: Bearer " + token + "\"\n";
        if (!body.is_null()) {
            args.insert(args.end(), {"--header", "Content-Type: application/json",
                "--data-binary", body.dump()});
        }
        std::string raw = run(args, config.c_str());
        auto result = Json::parse(raw.empty() ? "null" : raw);
        if (result.is_null()) throw std::runtime_error("api unreachable");
        if (result.contains("error"))
            throw std::runtime_error(result["error"].get<std::string>());
        return result;
    }
};

// ---------- level meter ----------
struct Levels { std::atomic<float> l{-90}, r{-90}, pl{-90}, pr{-90}; };

class Meter {
    std::string dev;
    std::shared_ptr<Levels> lv = std::make_shared<Levels>();
    std::atomic<bool> run_{true};
    std::thread th;
    std::mutex pm; GSubprocess* proc = nullptr;
    void kill() {
        std::lock_guard<std::mutex> g(pm);
        if (proc) { g_subprocess_force_exit(proc); g_object_unref(proc); proc = nullptr; }
    }
public:
    explicit Meter(std::string d) : dev(std::move(d)) {
        if (dev.empty()) return;
        th = std::thread([this] {
            while (run_) {
                GError* e = nullptr;
                const char* argv[] = {"parec", "--latency-msec=30",
                    "--format=s16le", "--rate=8000", "--channels=2",
                    "-d", dev.c_str(), nullptr};
                GSubprocess* p = g_subprocess_newv(argv,
                    static_cast<GSubprocessFlags>(G_SUBPROCESS_FLAGS_STDOUT_PIPE |
                                                  G_SUBPROCESS_FLAGS_STDERR_SILENCE), &e);
                if (e) g_error_free(e);
                if (!p) { for (int i = 0; i < 15 && run_; ++i) g_usleep(100000); continue; }
                { std::lock_guard<std::mutex> g(pm); proc = p; }
                GInputStream* in = g_subprocess_get_stdout_pipe(p);
                if (!in) { kill(); continue; }
                std::vector<char> buf(3200);
                while (run_) {
                    gsize n = 0; GError* re = nullptr;
                    gboolean ok = g_input_stream_read_all(in, buf.data(), buf.size(),
                                                          &n, nullptr, &re);
                    if (re) g_error_free(re);
                    if (!ok || !n) break;
                    int fr = (int)n / 4;
                    auto* s16 = reinterpret_cast<int16_t*>(buf.data());
                    double sl = 0, sr = 0;
                    for (int i = 0; i < fr; ++i) {
                        double a = s16[2*i] / 32768.0, b = s16[2*i+1] / 32768.0;
                        sl += a*a; sr += b*b;
                    }
                    auto db = [&](double x) {
                        return std::max(20*std::log10(std::sqrt(x)+1e-7), -90.0); };
                    float dl = (float)db(sl/fr), dr = (float)db(sr/fr);
                    auto& L = *lv;
                    L.l = dl > L.l ? dl : L.l*0.7f + dl*0.3f;
                    L.r = dr > L.r ? dr : L.r*0.7f + dr*0.3f;
                    L.pl = std::max(dl, L.pl.load() - 0.08f);
                    L.pr = std::max(dr, L.pr.load() - 0.08f);
                }
                kill();
                for (int i = 0; i < 15 && run_; ++i) g_usleep(100000); // respawn delay
            }
        });
    }
    ~Meter() { run_ = false; kill(); if (th.joinable()) th.join(); }
    std::weak_ptr<Levels> levels() const { return lv; }
};

class LedMeter : public Gtk::DrawingArea {
    std::weak_ptr<Levels> w;
    sigc::connection tick;
    static constexpr int N = 22;
    bool horiz;
public:
    LedMeter(std::weak_ptr<Levels> wl, bool hz = false) : w(std::move(wl)), horiz(hz) {
        set_size_request(horiz ? 190 : 26, horiz ? 44 : 150);
        tick = Glib::signal_timeout().connect([this] { queue_draw(); return true; }, 33);
    }
    ~LedMeter() override { tick.disconnect(); }
    bool on_draw(const Cairo::RefPtr<Cairo::Context>& cr) override {
        auto sp = w.lock();
        if (!sp) return true;
        auto frac = [](float db) { return std::min(std::max((db + 60.f)/60.f, 0.f), 1.f); };
        int W = get_allocated_width(), H = get_allocated_height();
        for (int ch = 0; ch < 2; ++ch) {
            float lv = ch ? sp->r : sp->l, pk = ch ? sp->pr : sp->pl;
            for (int i = 0; i < N; ++i) {
                double pos = (double)i / N;
                bool lit = pos < frac(lv);
                if (!lit) cr->set_source_rgb(.16, .16, .17);
                else if (pos < .62) cr->set_source_rgb(.05, .85, .25);
                else if (pos < .85) cr->set_source_rgb(.95, .8, .1);
                else cr->set_source_rgb(.95, .15, .15);
                if (horiz) {
                    double w = W/(double)N, h = (H - 8)/2.0;
                    cr->rectangle(i*w + 1, 2 + ch*(h+4), w - 2, h);
                } else {
                    double h = H/(double)N, w = (W - 4)/2.0;
                    cr->rectangle(2 + ch*(w+2), H - (i+1)*h, w, h - 1);
                }
                cr->fill();
            }
            int p = (int)(frac(pk)*N) - (horiz ? 1 : 0);
            if (p >= 0) {
                cr->set_source_rgb(1, 1, 1);
                if (horiz) {
                    double w = W/(double)N, h = (H - 8)/2.0;
                    cr->rectangle(p*w + 1, 2 + ch*(h+4), w - 2, h);
                } else {
                    double h = H/(double)N, w = (W - 4)/2.0;
                    cr->rectangle(2 + ch*(w+2), H - p*h - h, w, h - 1);
                }
                cr->fill();
            }
        }
        return true;
    }
};

// ---------- channel strip state (outlives the widget) ----------
struct Core {
    std::atomic<bool> alive{true};
    std::atomic<int> pfl_mod{-1}, air_mod{-1};
    std::atomic<bool> muted{false}, air_lit{false};
    bool is_source = false, ext_air = false, mute_gate = false;
    std::string mic, bus, app_match, on_cmd, off_cmd;
    std::string src() const { return is_source ? mic : bus + ".monitor"; }
};

class Console;

class Strip : public Gtk::Box {
public:
    std::shared_ptr<Core> core = std::make_shared<Core>();
    std::unique_ptr<Meter> meter;
    Gtk::Label name, db{"100%"};
    Gtk::Button air{"AIR"}, pfl{"PFL"}, mut{"MUTE"};
    Gtk::VScale fader{0, 150, 1};

    Strip(Console* a, const std::string& label, const std::string& meterDev,
          bool src, std::string micOrBus, std::string match = {},
          std::string oc = {}, std::string fc = {}, bool muteGate = false);
    ~Strip() { core->alive = false; }

    static void lit(Gtk::Button& b, bool on) {
        auto c = b.get_style_context();
        on ? c->add_class("on") : c->remove_class("on");
    }
    void togglePfl();
    void toggleAir();
    void toggleMute();
    void syncState(const std::set<std::pair<std::string, std::string>>& loops,
                   const std::vector<SinkInput>& inputs);
    std::function<void()> teardown();
};

// ---------- the console ----------
class Console : public Gtk::Window {
public:
    Worker worker;
    std::string hp;
    std::vector<std::unique_ptr<Strip>> strips;
    std::map<std::string, Strip*> micStrips;

    Gtk::Box root{Gtk::ORIENTATION_VERTICAL, 0};
    Gtk::Box head{Gtk::ORIENTATION_HORIZONTAL, 14}, body{Gtk::ORIENTATION_HORIZONTAL, 8};
    Gtk::Box stripRow{Gtk::ORIENTATION_HORIZONTAL, 8};
    Gtk::Box master{Gtk::ORIENTATION_VERTICAL, 6}, rack{Gtk::ORIENTATION_VERTICAL, 6};
    Gtk::Label brand{"0HEX01 · RADIO CONSOLE"}, clockLbl, listenersLbl{"— listeners"};
    Gtk::Label onAirLamp{"ON AIR"}, micLiveLamp{"MIC LIVE"};
    Gtk::Label notice{"ready"};
    Gtk::Button onAirBtn{"ON AIR"};
    Gtk::Button* meetBtn = nullptr;
    std::unique_ptr<Meter> pgmMeter, monMeter;
    Gtk::HScale pgmF{0, 150, 1}, monF{0, 150, 1};
    sigc::connection syncConn, clockConn;
    bool streamOn = false, micLive = false;

    // ---- deck: music browser + VLC playlist (remote-radio api) ----
    struct Columns : Gtk::TreeModel::ColumnRecord {
        Gtk::TreeModelColumn<bool> checked, directory;
        Gtk::TreeModelColumn<int> index;
        Gtk::TreeModelColumn<Glib::ustring> title, path, marker, add;
        Columns() {
            Gtk::TreeModel::ColumnRecord::add(checked);
            Gtk::TreeModel::ColumnRecord::add(directory);
            Gtk::TreeModel::ColumnRecord::add(index);
            Gtk::TreeModel::ColumnRecord::add(title);
            Gtk::TreeModel::ColumnRecord::add(path);
            Gtk::TreeModel::ColumnRecord::add(marker);
            Gtk::TreeModel::ColumnRecord::add(add);
        }
    } cols;
    Gtk::VPaned deck;
    Gtk::HPaned deckPanes;
    Gtk::Box libraryBox{Gtk::ORIENTATION_VERTICAL, 6},
             playlistBox{Gtk::ORIENTATION_VERTICAL, 6},
             browseBar{Gtk::ORIENTATION_HORIZONTAL, 6},
             selectionBar{Gtk::ORIENTATION_HORIZONTAL, 6},
             transport{Gtk::ORIENTATION_HORIZONTAL, 6},
             modes{Gtk::ORIENTATION_HORIZONTAL, 6};
    Gtk::Label folder{"Music"}, queueStatus{"VLC playlist"},
              selectionText{"No tracks selected"}, apiLbl{"API offline"};
    Gtk::ScrolledWindow libraryScroll, playlistScroll;
    Gtk::TreeView library, playlist;
    Glib::RefPtr<Gtk::ListStore> libraryModel, playlistModel;
    Gtk::Button *addSelected = nullptr, *replaceSelected = nullptr,
                *order = nullptr, *random = nullptr;
    std::vector<Gtk::Widget*> deckWidgets;
    std::map<std::string, Json> selected;
    std::string currentPath;
    Json tracks = Json::array();
    int current = -1;
    bool apiOnline = false, loaded = false;
    Api api;

    Console();
    ~Console() { syncConn.disconnect(); clockConn.disconnect(); }

    void setStatus(const std::string& s) {
        worker.back([this, s] { notice.set_text(s); });
    }
    void bootstrap();
    void buildStrips(const std::vector<std::string>& srcs);
    void addMic(const std::string& s);
    void removeMic(const std::string& s);
    void reroute();
    void kickSync();
    void buildMaster();
    void attachMonMeter();
    void toggleStream();
    Gtk::Button* rackToggle(const std::string&, const std::string&,
                            const std::string&, const std::string& cls = "rig");
    Gtk::Button* rackBtn(const std::string&, const std::string&,
                         const std::string& cls = "rig");
    void buildRack();
    void buildDeck();
    void blackout();
    Gtk::Button* deckBtn(Gtk::Box&, const std::string&, std::function<void()>);
    void updateSelection();
    int selectedIndex() const;
    void render(const Json&);
    void browse(const std::string&);
    void mutate(const std::string&, Json, const std::string&, bool clearSel = false);
    void action(const std::string&);
    void addItems(Json, bool replace = false);
    Json selection() const;
    bool confirm(const std::string&);
    void setDeckSensitive();
    void loadCss();
};

// ---------- Strip implementation ----------
Strip::Strip(Console* a, const std::string& label, const std::string& meterDev,
             bool src, std::string micOrBus, std::string match,
             std::string oc, std::string fc, bool muteGate)
    : Gtk::Box(Gtk::ORIENTATION_VERTICAL, 4) {
    core->is_source = src;
    core->ext_air = !oc.empty();
    core->mute_gate = muteGate;
    if (src) core->mic = micOrBus; else core->bus = micOrBus;
    core->app_match = std::move(match);
    core->on_cmd = std::move(oc); core->off_cmd = std::move(fc);

    get_style_context()->add_class("strip");
    name.set_markup("<b>" + label + "</b>");
    name.get_style_context()->add_class("scribble");
    pack_start(name, Gtk::PACK_SHRINK);
    air.get_style_context()->add_class("air");
    pfl.get_style_context()->add_class("pfl");
    mut.get_style_context()->add_class("mut");
    for (auto* b : {&air, &pfl, &mut}) pack_start(*b, Gtk::PACK_SHRINK);
    fader.set_inverted(true); fader.set_draw_value(false);
    fader.set_value(100); fader.set_size_request(-1, 150);
    auto* hb = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 4));
    hb->pack_start(fader, Gtk::PACK_EXPAND_WIDGET);
    meter = std::make_unique<Meter>(meterDev);
    hb->pack_start(*Gtk::manage(new LedMeter(meter->levels())), Gtk::PACK_SHRINK);
    pack_start(*hb, Gtk::PACK_EXPAND_WIDGET);
    pack_start(db, Gtk::PACK_SHRINK);
    db.set_margin_bottom(4);

    std::weak_ptr<Core> w = core;
    fader.signal_value_changed().connect([this, w, a] {
        int v = (int)fader.get_value();
        db.set_text(std::to_string(v) + "%");
        a->worker.post([w, v] {
            auto c = w.lock(); if (!c || !c->alive) return;
            if (c->is_source) {
                run({"pactl", "set-source-volume", c->mic,
                     std::to_string(v) + "%"});
            } else if (!c->app_match.empty()) {
                // per-channel level on a shared tap: drive the sink-input
                for (auto& in : sinkInputs())
                    if (in.app.rfind(c->app_match, 0) == 0)
                        run({"pactl", "set-sink-input-volume",
                             std::to_string(in.id), std::to_string(v) + "%"});
            } else {
                run({"pactl", "set-sink-volume", c->bus,
                     std::to_string(v) + "%"});
            }
        });
    });
    pfl.signal_clicked().connect([this] { togglePfl(); });
    air.signal_clicked().connect([this] { toggleAir(); });
    mut.signal_clicked().connect([this] { toggleMute(); });
}

void Strip::togglePfl() {
    bool on = core->pfl_mod < 0;
    lit(pfl, on);
    std::weak_ptr<Core> w = core;
    std::string s = core->src(), d = static_cast<Console*>(get_toplevel())->hp;
    int old = core->pfl_mod.exchange(on ? -2 : -1);
    static_cast<Console*>(get_toplevel())->worker.post([w, on, s, d, old] {
        auto c = w.lock(); if (!c || !c->alive) return;
        if (on) c->pfl_mod = d.empty() ? -1 : loopLoad(s, d);
        else if (old >= 0) run({"pactl", "unload-module", std::to_string(old)});
    });
}

void Strip::toggleAir() {
    bool on = !core->air_lit;
    core->air_lit = on; lit(air, on);
    log(std::string("AIR ") + (on ? "on " : "off ") + core->src());
    std::weak_ptr<Core> w = core;
    auto* app = static_cast<Console*>(get_toplevel());
    if (core->ext_air) {
        std::string cmd = std::string(B) + "/" + (on ? core->on_cmd : core->off_cmd);
        app->worker.post([w, cmd] {
            auto c = w.lock(); if (!c || !c->alive) return;
            shell(cmd);
        });
        return;
    }
    if (core->mute_gate) {
        // shared-bus gate: mute/unmute the channel's own inputs. survives
        // the stream router's periodic re-pinning (mute state persists
        // across move-sink-input).
        app->worker.post([w, on] {
            auto c = w.lock(); if (!c || !c->alive) return;
            for (auto& in : sinkInputs())
                if (in.app.rfind(c->app_match, 0) == 0)
                    run({"pactl", "set-sink-input-mute",
                         std::to_string(in.id), on ? "0" : "1"});
        });
        return;
    }
    std::string s = core->src(), bus = core->bus;
    bool isSrc = core->is_source;
    int old = core->air_mod.exchange(on ? -2 : -1);
    app->worker.post([w, on, s, bus, isSrc, old] {
        auto c = w.lock(); if (!c || !c->alive) return;
        if (on) {
            c->air_mod = loopLoad(s, OUT);
            if (!isSrc)          // unmute anything already parked on the bus
                for (auto& in : sinkInputs())
                    if (in.sink == bus && in.muted)
                        run({"pactl", "set-sink-input-mute",
                             std::to_string(in.id), "0"});
        } else {
            if (old >= 0) run({"pactl", "unload-module", std::to_string(old)});
            else { int m = loopFind(s, OUT);
                   if (m >= 0) run({"pactl", "unload-module", std::to_string(m)}); }
            c->air_mod = -1;
        }
    });
}

void Strip::toggleMute() {
    bool m = !core->muted;
    core->muted = m; lit(mut, m);
    std::weak_ptr<Core> w = core;
    std::string t = m ? "1" : "0";
    static_cast<Console*>(get_toplevel())->worker.post([w, t] {
        auto c = w.lock(); if (!c || !c->alive) return;
        if (c->is_source) {
            run({"pactl", "set-source-mute", c->mic, t});
        } else if (!c->app_match.empty()) {
            // mute the real channel inputs (a bus-level mute would also kill
            // the AIR loopback path silently)
            bool hit = false;
            for (auto& in : sinkInputs())
                if (in.app.rfind(c->app_match, 0) == 0) {
                    run({"pactl", "set-sink-input-mute",
                         std::to_string(in.id), t});
                    hit = true;
                }
            if (!hit) run({"pactl", "set-sink-mute", c->bus, t});
        } else run({"pactl", "set-sink-mute", c->bus, t});
    });
}

// 2s sync, called on GTK thread with fresh pactl data
void Strip::syncState(const std::set<std::pair<std::string, std::string>>& loops,
                      const std::vector<SinkInput>& inputs) {
    if (!core->alive) return;
    if (core->ext_air) {
        bool on = false;   // MEET: lit while a Firefox input sits on stream_tap
        for (auto& in : inputs)
            if (in.app.rfind(core->app_match, 0) == 0 &&
                in.sink == "stream_tap" && !in.muted) on = true;
        if (on != core->air_lit) { core->air_lit = on; lit(air, on); }
    } else if (core->mute_gate) {
        bool on = false;   // lit while the channel has live (unmuted) inputs
        for (auto& in : inputs)
            if (in.app.rfind(core->app_match, 0) == 0 && !in.muted) on = true;
        if (on != core->air_lit) { core->air_lit = on; lit(air, on); }
    } else if (core->air_mod < 0) {
        bool on = loops.count({core->src(), OUT}) > 0;
        if (on != core->air_lit) { core->air_lit = on; lit(air, on); }
    }
}

// ops that must run on the worker before the widget dies
std::function<void()> Strip::teardown() {
    core->alive = false;
    int pm = core->pfl_mod, am = core->air_mod;
    std::string s = core->src();
    meter.reset();   // join meter thread before widgets go away
    return [pm, am, s] {
        if (pm >= 0) run({"pactl", "unload-module", std::to_string(pm)});
        if (am >= 0) run({"pactl", "unload-module", std::to_string(am)});
        else { int m = loopFind(s, OUT);
               if (m >= 0) run({"pactl", "unload-module", std::to_string(m)}); }
    };
}

// ---------- Console implementation ----------
Console::Console() {
    set_title("0hex01 Radio Console 2.0");
    set_default_size(1180, 880);
    loadCss();
    brand.get_style_context()->add_class("brand");
    onAirLamp.get_style_context()->add_class("lamp");
    micLiveLamp.get_style_context()->add_class("lamp");
    clockLbl.get_style_context()->add_class("clock");
    listenersLbl.get_style_context()->add_class("dim");
    head.set_border_width(10);
    head.pack_start(brand, Gtk::PACK_SHRINK);
    head.pack_start(onAirLamp, Gtk::PACK_SHRINK);
    head.pack_start(micLiveLamp, Gtk::PACK_SHRINK);
    head.pack_start(listenersLbl, Gtk::PACK_EXPAND_WIDGET);
    listenersLbl.set_halign(Gtk::ALIGN_END);
    head.pack_start(clockLbl, Gtk::PACK_SHRINK);
    root.pack_start(head, Gtk::PACK_SHRINK);
    root.pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL)),
                    Gtk::PACK_SHRINK);
    body.set_border_width(10);
    deck.pack1(body, true, false);          // console on top, playlist deck below
    root.pack_start(deck, Gtk::PACK_EXPAND_WIDGET);
    auto* scroll = Gtk::manage(new Gtk::ScrolledWindow);
    scroll->set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_NEVER);
    scroll->add(stripRow);
    body.pack_start(*scroll, Gtk::PACK_EXPAND_WIDGET);
    body.pack_start(*Gtk::manage(new Gtk::VSeparator), Gtk::PACK_SHRINK);
    buildMaster();
    body.pack_start(*Gtk::manage(new Gtk::VSeparator), Gtk::PACK_SHRINK);
    buildRack();
    buildDeck();
    deck.pack2(deckPanes, true, false);
    deck.set_position(380);
    root.pack_start(*Gtk::manage(new Gtk::Separator(Gtk::ORIENTATION_HORIZONTAL)),
                    Gtk::PACK_SHRINK);
    notice.get_style_context()->add_class("dim");
    notice.set_halign(Gtk::ALIGN_START);
    notice.set_margin_start(10); notice.set_margin_bottom(6);
    root.pack_start(notice, Gtk::PACK_SHRINK);
    add(root);

    worker.connect([this] { worker.drain(); });
    show_all_children();
    bootstrap();
    syncConn = Glib::signal_timeout().connect([this] { kickSync(); return true; }, 2000);
    clockConn = Glib::signal_timeout().connect([this] {
        char b[16]; std::time_t t = std::time(nullptr);
        std::strftime(b, sizeof b, "%H:%M:%S", std::localtime(&t));
        clockLbl.set_text(b); return true;
    }, 500);
}

void Console::bootstrap() {
    worker.post([this] {
        auto sk = sinks();
        for (const char* b : {"mix_music", "mix_meet", "mix_sfx"})
            if (std::find(sk.begin(), sk.end(), b) == sk.end())
                run({"pactl", "load-module", "module-null-sink",
                     std::string("sink_name=") + b,
                     std::string("sink_properties=device.description=") + b});
        sk = sinks();
        std::string hp_;
        for (auto& s : sk)
            if (s.find("usb-") != std::string::npos) { hp_ = s; break; }
        if (hp_.empty())
            for (auto& s : sk)
                if (s.rfind("alsa_output", 0) == 0) { hp_ = s; break; }
        auto srcs = sources();
        worker.back([this, hp_, srcs] {
            hp = hp_;
            buildStrips(srcs);
            attachMonMeter();
        });
    });
}

void Console::buildStrips(const std::vector<std::string>& srcs) {
    for (auto& s : srcs) addMic(s);
    // MUSIC lives on stream_tap - the stream service's router pins VLC
    // there, so the strip gates by muting VLC's input rather than moving it.
    strips.push_back(std::make_unique<Strip>(this, "MUSIC", "stream_tap.monitor",
        false, "stream_tap", "VLC", "", "", true));
    strips.push_back(std::make_unique<Strip>(this, "MEET", "stream_tap.monitor",
        false, "mix_meet", "Firefox", "stream-firefox", "stream-firefox off"));
    strips.push_back(std::make_unique<Strip>(this, "SFX", "mix_sfx.monitor",
        false, "mix_sfx", "soundboard"));
    for (auto i = micStrips.size(); i < strips.size(); ++i)
        stripRow.pack_start(*strips[i], Gtk::PACK_SHRINK);
    stripRow.show_all();
    reroute();
}

void Console::addMic(const std::string& s) {
    if (micStrips.count(s)) return;
    auto st = std::make_unique<Strip>(this,
        "MIC " + std::to_string(micStrips.size() + 1), s, true, s);
    Strip* p = st.get();
    strips.insert(strips.begin() + micStrips.size(), std::move(st));
    micStrips[s] = p;
    stripRow.pack_start(*p, Gtk::PACK_SHRINK);
    stripRow.reorder_child(*p, (int)micStrips.size() - 1);
    p->show_all();
}

void Console::removeMic(const std::string& s) {
    auto it = micStrips.find(s);
    if (it == micStrips.end()) return;
    Strip* p = it->second;
    micStrips.erase(it);
    stripRow.remove(*p);
    auto op = p->teardown();
    strips.erase(std::find_if(strips.begin(), strips.end(),
                 [&](const std::unique_ptr<Strip>& u) { return u.get() == p; }));
    worker.post(std::move(op));
}

void Console::reroute() {
    // NOTE: VLC is intentionally NOT rerouted - the stream service's own
    // router pins it to stream_tap and fighting it causes audible gaps.
    worker.post([] {
        for (auto& in : sinkInputs())
            if (in.app.find("soundboard") != std::string::npos &&
                in.sink != "mix_sfx")
                run({"pactl", "move-sink-input", std::to_string(in.id), "mix_sfx"});
    });
}

void Console::kickSync() {
    worker.post([this] {
        auto lbs = loopbacks();
        std::set<std::pair<std::string, std::string>> live;
        for (auto& [i, sd] : lbs) live.insert(sd);
        auto inputs = sinkInputs();
        auto srcs = sources();
        bool live_ = streamLive();
        int lis = listeners();
        bool micMuted = anySourceMuted();
        Json status, queue; std::string apiErr, queueErr;
        try { status = api.request("/api/status"); }
        catch (const std::exception& e) { apiErr = e.what(); }
        // playlist errors just mean VLC isn't up - the API still is
        try { queue = api.request("/api/playlist"); }
        catch (const std::exception& e) { queueErr = e.what(); }
        bool mic = false;
        for (auto& [i, sd] : lbs)
            if (sd.second == OUT && sd.first.find(".monitor") == std::string::npos)
                mic = true;
        worker.back([this, live = std::move(live), inputs = std::move(inputs),
                    srcs = std::move(srcs), live_, lis, mic, micMuted,
                    status = std::move(status), queue = std::move(queue),
                    apiErr, queueErr] {
            if (live_ != streamOn) {
                streamOn = live_;
                onAirLamp.get_style_context()->remove_class("live");
                onAirBtn.get_style_context()->remove_class("live");
                if (live_) { onAirLamp.get_style_context()->add_class("live");
                             onAirBtn.get_style_context()->add_class("live"); }
            }
            if (mic != micLive) {
                micLive = mic;
                micLiveLamp.get_style_context()->remove_class("live");
                if (mic) micLiveLamp.get_style_context()->add_class("live");
            }
            if (meetBtn) {
                meetBtn->get_style_context()->remove_class("on");
                if (micMuted) meetBtn->get_style_context()->add_class("on");
            }
            int lis_ = lis;
            if (apiErr.empty() && status.contains("listeners"))
                lis_ = status.value("listeners", lis);
            listenersLbl.set_text(std::to_string(lis_) +
                (lis_ == 1 ? " listener" : " listeners"));
            // ---- api deck ----
            bool online = apiErr.empty();
            if (online != apiOnline) { apiOnline = online; setDeckSensitive(); }
            apiLbl.set_text(online ? "API online" : "API offline");
            apiLbl.get_style_context()->remove_class("ok");
            if (online) apiLbl.get_style_context()->add_class("ok");
            if (online && !queueErr.empty())
                queueStatus.set_text("VLC unavailable · start the stream");
            else if (online && queue.is_object()) render(queue);
            if (online && !loaded) { loaded = true; browse(""); }
            for (auto& s : strips) s->syncState(live, inputs);
            for (auto& [name, st] : std::map<std::string, Strip*>(micStrips))
                if (std::find(srcs.begin(), srcs.end(), name) == srcs.end())
                    removeMic(name);
            for (auto& s : srcs) addMic(s);
            reroute();
        });
    });
}

void Console::buildMaster() {
    auto* t = Gtk::manage(new Gtk::Label);
    t->set_markup("<b>PGM</b>"); t->get_style_context()->add_class("scribble");
    master.pack_start(*t, Gtk::PACK_SHRINK);
    pgmMeter = std::make_unique<Meter>(std::string(OUT) + ".monitor");
    master.pack_start(*Gtk::manage(new LedMeter(pgmMeter->levels(), true)),
                      Gtk::PACK_SHRINK);
    pgmF.set_value(100); pgmF.set_draw_value(false);
    pgmF.signal_value_changed().connect([this] {
        int v = (int)pgmF.get_value();
        worker.post([v] { run({"pactl", "set-sink-volume", OUT,
                               std::to_string(v) + "%"}); });
    });
    master.pack_start(pgmF, Gtk::PACK_SHRINK);
    onAirBtn.get_style_context()->add_class("bigair");
    onAirBtn.signal_clicked().connect([this] { toggleStream(); });
    master.pack_start(onAirBtn, Gtk::PACK_EXPAND_WIDGET);
    auto* m = Gtk::manage(new Gtk::Label);
    m->set_markup("<b>MON</b>"); m->get_style_context()->add_class("scribble");
    master.pack_start(*m, Gtk::PACK_SHRINK);
    auto* h = Gtk::manage(new Gtk::Label("(headset)"));
    h->get_style_context()->add_class("dim");
    master.pack_start(*h, Gtk::PACK_SHRINK);
    // MON LedMeter is attached by attachMonMeter() once hp is known.
    monF.set_value(100); monF.set_draw_value(false);
    monF.signal_value_changed().connect([this] {
        int v = (int)monF.get_value();
        worker.post([this, v] {
            if (!hp.empty())
                run({"pactl", "set-sink-volume", hp, std::to_string(v) + "%"});
        });
    });
    master.pack_start(monF, Gtk::PACK_SHRINK);
    body.pack_start(master, Gtk::PACK_SHRINK);
}

void Console::attachMonMeter() {
    if (monMeter || hp.empty()) return;
    monMeter = std::make_unique<Meter>(hp + ".monitor");
    auto* led = Gtk::manage(new LedMeter(monMeter->levels(), true));
    master.pack_start(*led, Gtk::PACK_SHRINK);
    master.reorder_child(*led, 6);   // between "(headset)" and the MON fader
    led->show_all();
}

void Console::toggleStream() {
    bool start = !streamOn;
    log(start ? "stream start" : "stream stop");
    onAirBtn.set_sensitive(false);
    notice.set_text(start ? "starting stream…" : "stopping stream…");
    if (!start) blackout();   // instant visual: every lamp and strip goes dark
    worker.post([this, start] {
        if (start) {
            run({"systemctl", "--user", "start", "0hex01-stream.service"});
            shell("rm -f /tmp/stream-standby");
            shell(std::string(B) + "/stream-gui &");
        } else {
            run({"systemctl", "--user", "stop", "0hex01-stream.service"});
        }
        worker.back([this] {
            onAirBtn.set_sensitive(true);
            kickSync();
        });
    });
}

Gtk::Button* Console::rackToggle(const std::string& label, const std::string& onCmd,
                                 const std::string& offCmd, const std::string& cls) {
    auto* b = Gtk::manage(new Gtk::Button(label + "\n(off)"));
    auto st = std::make_shared<bool>(false);
    b->get_style_context()->add_class(cls);
    b->signal_clicked().connect([this, b, st, label, onCmd, offCmd] {
        *st = !*st;
        b->set_label(label + (*st ? "\n(on)" : "\n(off)"));
        *st ? b->get_style_context()->add_class("on")
            : b->get_style_context()->remove_class("on");
        notice.set_text(label + (*st ? " on" : " off"));
        std::string cmd = std::string(B) + "/" + (*st ? offCmd : onCmd);
        worker.post([cmd] { shell(cmd); });
    });
    rack.pack_start(*b, Gtk::PACK_SHRINK);
    return b;
}

Gtk::Button* Console::rackBtn(const std::string& label, const std::string& cmd,
                              const std::string& cls) {
    auto* b = Gtk::manage(new Gtk::Button(label));
    b->get_style_context()->add_class(cls);
    b->signal_clicked().connect([this, label, cmd] {
        notice.set_text(label + "…");
        std::string c = std::string(B) + "/" + cmd;
        worker.post([this, c, label] {
            shell(c);
            setStatus(label + " · done");
        });
    });
    rack.pack_start(*b, Gtk::PACK_SHRINK);
    return b;
}

void Console::buildRack() {
    auto* t = Gtk::manage(new Gtk::Label);
    t->set_markup("<b>RIG</b>"); t->get_style_context()->add_class("scribble");
    rack.pack_start(*t, Gtk::PACK_SHRINK);
    rackToggle("Speakers", "stream-spk", "stream-nospk");
    rackToggle("Headset", "stream-headset", "stream-headset off");
    meetBtn = rackBtn("Meet mute", "meet-mute", "meetrig");
    rackBtn("Mic + headphones", "stream-michp");
    auto* all = rackBtn("All desktop audio", "stream-all");
    all->set_tooltip_text("stream-all: broadcasts every desktop sound");
    rackBtn("Bluetooth phone", "stream-phone");
    rackBtn("Bluetooth mic", "stream-micbt");
    rack.pack_start(*Gtk::manage(new Gtk::HSeparator), Gtk::PACK_SHRINK);
    rackBtn("Open VLC panel", "stream-gui");
    body.pack_start(rack, Gtk::PACK_SHRINK);
}

// kill every air lamp and unload every strip's feeds - the whole desk goes
// dark the moment the stream comes down
void Console::blackout() {
    streamOn = false; micLive = false;
    onAirLamp.get_style_context()->remove_class("live");
    micLiveLamp.get_style_context()->remove_class("live");
    onAirBtn.get_style_context()->remove_class("live");
    std::vector<int> mods;
    for (auto& s : strips) {
        for (auto* m : {&s->core->pfl_mod, &s->core->air_mod}) {
            int v = m->exchange(-1);
            if (v >= 0) mods.push_back(v);
        }
        if (s->core->air_lit) { s->core->air_lit = false; Strip::lit(s->air, false); }
        Strip::lit(s->pfl, false);
    }
    worker.post([mods = std::move(mods)] {
        for (int m : mods) run({"pactl", "unload-module", std::to_string(m)});
    });
}

// ---------- deck: music browser + VLC playlist ----------
Gtk::Button* Console::deckBtn(Gtk::Box& box, const std::string& label,
                              std::function<void()> fn) {
    auto* b = Gtk::manage(new Gtk::Button(label));
    b->get_style_context()->add_class("deck");
    b->signal_clicked().connect(std::move(fn));
    box.pack_start(*b, Gtk::PACK_SHRINK);
    deckWidgets.push_back(b);
    return b;
}

bool Console::confirm(const std::string& q) {
    Gtk::MessageDialog d(*this, q, false, Gtk::MESSAGE_QUESTION,
                         Gtk::BUTTONS_OK_CANCEL, true);
    return d.run() == Gtk::RESPONSE_OK;
}

void Console::setDeckSensitive() {
    for (auto* w : deckWidgets) w->set_sensitive(apiOnline);
    if (addSelected) addSelected->set_sensitive(apiOnline && !selected.empty());
    if (replaceSelected) replaceSelected->set_sensitive(apiOnline && !selected.empty());
}

void Console::updateSelection() {
    selectionText.set_text(std::to_string(selected.size()) +
                           " files / folders selected");
    setDeckSensitive();
}

int Console::selectedIndex() const {
    auto row = const_cast<Gtk::TreeView&>(playlist).get_selection()->get_selected();
    return row ? (*row)[cols.index] : -1;
}

void Console::render(const Json& data) {
    Json next = data.value("tracks", Json::array());
    int playing = data.value("current", -1);
    if (next != tracks) {
        playlistModel->clear();
        tracks = next;
        for (size_t i = 0; i < tracks.size(); ++i) {
            auto row = *playlistModel->append();
            row[cols.index] = (int)i;
            row[cols.title] = tracks[i].get<std::string>();
        }
    }
    current = playing;
    for (auto row : playlistModel->children())
        row[cols.marker] = row[cols.index] == current ? "▶" : "";
    queueStatus.set_text(std::to_string(tracks.size()) + " tracks · " +
        data.value("playback", "unknown"));
    if (order && random) {
        order->get_style_context()->remove_class("on");
        random->get_style_context()->remove_class("on");
        (data.value("random", false) ? random : order)
            ->get_style_context()->add_class("on");
    }
}

void Console::browse(const std::string& path) {
    if (!apiOnline) return;
    worker.post([this, path] {
        Json data; std::string err;
        try {
            data = api.request("/api/music/" +
                Glib::uri_escape_string(path, "/"));
        } catch (const std::exception& e) { err = e.what(); }
        worker.back([this, path, data = std::move(data), err] {
            if (!err.empty()) { notice.set_text("browse: " + err); return; }
            currentPath = path;
            folder.set_text(path.empty() ? "Music" : "Music / " + path);
            libraryModel->clear();
            for (const char* group : {"directories", "files"}) {
                bool dir = std::string(group) == "directories";
                for (const auto& item : data.value(group, Json::array())) {
                    auto row = *libraryModel->append();
                    std::string p = dir ? item.at("path").get<std::string>()
                                        : item.at("relative_path").get<std::string>();
                    row[cols.path] = p;
                    row[cols.title] = (dir ? "▸ " : "") +
                                      item.at("name").get<std::string>();
                    row[cols.directory] = dir;
                    row[cols.checked] = selected.count(p) != 0;
                    row[cols.add] = "+";
                }
            }
        });
    });
}

void Console::mutate(const std::string& endpoint, Json body,
                     const std::string& msg, bool clearSel) {
    if (!apiOnline) { notice.set_text("api offline"); return; }
    notice.set_text(msg + "…");
    if (clearSel) {
        selected.clear();
        for (auto row : libraryModel->children()) row[cols.checked] = false;
        updateSelection();
    }
    worker.post([this, endpoint, body = std::move(body), msg] {
        Json result; std::string err;
        try { result = api.request(endpoint, body); }
        catch (const std::exception& e) { err = e.what(); }
        worker.back([this, result = std::move(result), err, msg] {
            if (err.empty()) {
                if (result.contains("tracks")) render(result);
                notice.set_text(msg + " · done");
            } else {
                log("deck error " + msg + ": " + err);
                notice.set_text("error: " + err);
            }
        });
    });
}

void Console::action(const std::string& name) {
    Json body{{"action", name}};
    int index = selectedIndex();
    if (name == "play" && index >= 0)
        body = {{"action", "playat"}, {"index", index}};
    mutate("/api/playlist", body, name == "previous" ? "last track" : name);
}

Json Console::selection() const {
    Json items = Json::array();
    for (auto& kv : selected) items.push_back(kv.second);
    return items;
}

void Console::addItems(Json items, bool replace) {
    if (items.empty()) return;
    if (replace && !confirm("Replace the VLC playlist with the selected music "
                            "and play it?")) return;
    Json body{{"action", replace ? "replace" : "add"}, {"selections", items}};
    int index = selectedIndex();
    if (!replace && index >= 0) body["after"] = index;
    mutate("/api/playlist", body, replace ? "play selected" : "add music", true);
}

void Console::buildDeck() {
    deckPanes.set_border_width(10);
    // ----- left: music library -----
    deckBtn(browseBar, "Music", [this] { browse(""); });
    deckBtn(browseBar, "Up", [this] {
        auto slash = currentPath.rfind('/');
        browse(slash == std::string::npos ? "" : currentPath.substr(0, slash));
    });
    deckBtn(browseBar, "Refresh", [this] { browse(currentPath); });
    folder.get_style_context()->add_class("dim");
    folder.set_ellipsize(Pango::ELLIPSIZE_MIDDLE);
    browseBar.pack_start(folder, Gtk::PACK_EXPAND_WIDGET);
    libraryBox.pack_start(browseBar, Gtk::PACK_SHRINK);
    libraryModel = Gtk::ListStore::create(cols);
    library.set_model(libraryModel);
    library.append_column_editable("Sel", cols.checked);
    library.append_column("Music library", cols.title);
    library.get_column(1)->set_expand(true);
    library.set_tooltip_text("Double-click a folder to open it.");
    if (auto* t = dynamic_cast<Gtk::CellRendererToggle*>(
            library.get_column_cell_renderer(0)))
        t->signal_toggled().connect([this](const Glib::ustring& p) {
            auto it = libraryModel->get_iter(p);
            if (!it) return;
            auto row = *it;
            std::string path = Glib::ustring(row[cols.path]);
            bool was = selected.count(path);
            row[cols.checked] = !was;
            if (was) selected.erase(path);
            else selected[path] = {{"type", row[cols.directory] ? "directory" : "file"},
                                   {"path", path}};
            updateSelection();
        });
    library.signal_row_activated().connect(
        [this](const Gtk::TreeModel::Path& p, Gtk::TreeViewColumn*) {
            auto row = *libraryModel->get_iter(p);
            if (row[cols.directory]) browse(Glib::ustring(row[cols.path]));
        });
    libraryScroll.add(library);
    libraryScroll.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    libraryBox.pack_start(libraryScroll, Gtk::PACK_EXPAND_WIDGET);
    selectionText.get_style_context()->add_class("dim");
    selectionText.set_halign(Gtk::ALIGN_START);
    libraryBox.pack_start(selectionText, Gtk::PACK_SHRINK);
    addSelected = deckBtn(selectionBar, "Add selected",
                          [this] { addItems(selection()); });
    replaceSelected = deckBtn(selectionBar, "Play selected",
                              [this] { addItems(selection(), true); });
    deckBtn(selectionBar, "Clear selection", [this] {
        selected.clear();
        for (auto row : libraryModel->children()) row[cols.checked] = false;
        updateSelection();
    });
    libraryBox.pack_start(selectionBar, Gtk::PACK_SHRINK);
    // ----- right: VLC playlist + transport -----
    auto* topBar = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 6));
    apiLbl.get_style_context()->add_class("lamp");
    topBar->pack_start(apiLbl, Gtk::PACK_SHRINK);
    queueStatus.get_style_context()->add_class("dim");
    topBar->pack_start(queueStatus, Gtk::PACK_EXPAND_WIDGET);
    playlistBox.pack_start(*topBar, Gtk::PACK_SHRINK);
    playlistModel = Gtk::ListStore::create(cols);
    playlist.set_model(playlistModel);
    playlist.append_column("", cols.marker);
    playlist.append_column("VLC playlist", cols.title);
    playlist.get_column(1)->set_expand(true);
    playlist.signal_row_activated().connect(
        [this](const Gtk::TreeModel::Path&, Gtk::TreeViewColumn*) { action("play"); });
    playlistScroll.add(playlist);
    playlistScroll.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
    playlistBox.pack_start(playlistScroll, Gtk::PACK_EXPAND_WIDGET);
    for (auto& p : std::vector<std::pair<std::string, std::string>>{
             {"⏮ Last", "previous"}, {"▶ Play", "play"}, {"⏸ Pause", "pause"},
             {"⏹ Stop", "stop"}, {"⏭ Next", "next"}})
        deckBtn(transport, p.first, [this, a = p.second] { action(a); });
    playlistBox.pack_start(transport, Gtk::PACK_SHRINK);
    deckBtn(modes, "Play playlist", [this] { action("queue"); });
    order = deckBtn(modes, "In order", [this] { action("order"); });
    random = deckBtn(modes, "Random", [this] { action("random"); });
    deckBtn(modes, "Clear", [this] {
        if (confirm("Clear the VLC playlist?")) action("clear");
    });
    playlistBox.pack_start(modes, Gtk::PACK_SHRINK);
    deckPanes.pack1(libraryBox, true, false);
    deckPanes.pack2(playlistBox, true, false);
    setDeckSensitive();
    updateSelection();
}

void Console::loadCss() {
    auto css = Gtk::CssProvider::create();
    css->load_from_data(R"CSS(
        window, box { background:#0d0d10; color:#e8e8ea;
                      font-family:"DejaVu Sans",sans-serif; }
        .brand { font-size:17px; font-weight:bold; letter-spacing:2px;
                 color:#f2f2f4; }
        .clock { font-family:"DejaVu Sans Mono",monospace; font-size:16px;
                 color:#7fd4ff; }
        .dim   { color:#8a8a92; font-size:11px; }
        .lamp  { padding:4px 14px; border-radius:4px; font-weight:bold;
                 font-size:13px; color:#5a4a4a;
                 background:#241a1a; border:1px solid #3a2222; }
        .lamp.live { color:#fff; background:#c02020; border-color:#ff5555; }
        .lamp.ok   { color:#fff; background:#1e7e48; border-color:#30b060; }
        button.deck { padding:5px 10px; }
        button.deck.on { background:#1e5e9e; color:#fff; border-color:#4090e0;
                         font-weight:bold; }
        treeview { background:#121216; color:#dcdce2; }
        treeview:selected { background:#204060; }
        treeview header button { background:#1c1c22; }
        .strip { background:#15151a; border:1px solid #26262e;
                 border-radius:6px; padding:7px; }
        .scribble { background:#1e1e26; border:1px solid #2c2c36;
                    border-radius:3px; padding:2px 6px; font-size:11px;
                    letter-spacing:1px; }
        button { background:#1c1c22; color:#b9b9c2; border:1px solid #33333c;
                 border-radius:4px; padding:4px 9px; box-shadow:none;
                 font-size:11px; }
        button:hover { background:#24242c; }
        button.air     { background:#0a0a0c; color:#5a5a64;
                         border-color:#1e1e24; }
        button.air.on  { background:#b03030; color:#fff; border-color:#e05050;
                         font-weight:bold; }
        button.pfl.on  { background:#d08018; color:#111; border-color:#ffb040;
                         font-weight:bold; }
        button.mut.on  { background:#7030a0; color:#fff; border-color:#a060d0;
                         font-weight:bold; }
        button.rig     { padding:6px 10px; }
        button.rig.on  { background:#1e7e48; color:#fff; border-color:#30b060;
                         font-weight:bold; }
        button.meetrig { background:#3a2020; color:#d09090;
                         border-color:#5a3030; }
        button.meetrig.on { background:#c02020; color:#fff; }
        button.bigair  { background:#050505; color:#4a4a52; font-size:18px;
                         font-weight:bold; letter-spacing:2px;
                         border:2px solid #1e1e24; border-radius:8px;
                         padding:18px 12px; }
        button.bigair.live { background:#c01818; color:#fff;
                             border-color:#ff6060; }
        scale trough { background:#1a1a1f; min-height:8px; min-width:8px;
                       border-radius:4px; }
        scale highlight { background:#2176d2; border-radius:4px; }
        scale slider { background:#3d3d46; border:1px solid #565660;
                       min-height:20px; min-width:22px; border-radius:3px; }
        label { font-size:11px; }
        separator { background:#26262e; }
    )CSS");
    Gtk::StyleContext::add_provider_for_screen(
        Gdk::Screen::get_default(), css, GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
}

int main(int, char**) {
    auto app = Gtk::Application::create("com.hex01.radioconsole2");
    Console win;
    return app->run(win);
}
