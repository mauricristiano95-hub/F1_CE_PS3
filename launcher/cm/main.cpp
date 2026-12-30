// The Content Manager's window: the top band (the pack, Save, Build), the sections, the bottom band (the work in
// progress and the log), dialogs and file pickers; the packs themselves: opening (cm_backend.py), saving, the
// season_pack.py tasks (new packs, Build, exports).
//
//   f1ce_content_manager [<launcher folder> [<pack> [<section> [<row id>]]]]
//
// The launcher folder holds MODS/ (season packs), PLAYER_HELMETS/ (helmet packs) and f1ce_launcher.ini, whose [game]
// path is the default game folder; content_manager.ini there keeps the game folder chosen here (shared with the
// Python Content Manager). With no folder given: the program's own folder when it is a launcher folder, else the last
// one. Keys: Ctrl+S save, F5 build, Ctrl+Tab / Ctrl+1..9 sections, Ctrl+P packs, Ctrl+F filter, Up / Down rows,
// Alt+Up / Down move a row, Ctrl+L log, Ctrl+ +/-/0 zoom. F1CE_CM_SHOT=<file.png>: saves the window once the pack is
// shown and the pictures are in, then quits (tests).
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <mutex>

#include "../../third_party/imgui-1.93.0/backends/imgui_impl_sdl3.h"
#include "../../third_party/imgui-1.93.0/backends/imgui_impl_sdlrenderer3.h"
#include "../ini.h"
#include "../version.h"
#include "backend.h"
#include "cm.h"
#include "fs.h"
#include "images.h"

#include "font_black_italic.h"
#include "font_extrabold_italic.h"
#include "font_medium.h"
#include "font_semibold_italic.h"

namespace cm {
App A;
SDL_Window* g_window = nullptr;
SDL_Renderer* g_renderer = nullptr;

namespace {
Uint32 g_wake = 0;
bool g_quit = false, g_quit_asked = false;
float g_zoom = 1;
bool g_start_dark = false;   // the theme at start: content_manager.ini [window] theme, else the launcher's
bool g_log_open = false, g_packs_popup = false, g_focus_filter = false;
Ini g_user;   // the user's settings (last launcher folder, zoom)

// ---------------------------------------------------------------- dialogs, toasts
std::vector<Dialog> g_dialogs;
bool g_dialog_appearing = false;
struct Toast { std::string text; Uint64 t0; };
std::vector<Toast> g_toasts;

// answers of the native file dialogs (another thread) and dropped files
std::mutex g_cb_m;
std::vector<std::pair<std::function<void(const std::string&)>, std::string>> g_answers;
struct DropTarget { ImVec2 a, b; std::function<void(const std::string&)> done; };
std::vector<DropTarget> g_targets, g_targets_last;
std::vector<std::pair<std::string, ImVec2>> g_drops;
bool g_dragging = false;
ImVec2 g_drag_pos{-1, -1};
}  // namespace

void dialog(Dialog d) {
    g_dialogs.push_back(std::move(d));
    g_dialog_appearing = true;
}
void message(const std::string& title, const std::string& t) {
    Dialog d;
    d.title = title;
    d.text = t;
    dialog(std::move(d));
}
void confirm(const std::string& title, const std::string& t, const std::string& yes, std::function<void()> then) {
    Dialog d;
    d.title = title;
    d.text = t;
    d.buttons = {yes, "Cancel"};
    d.done = [then](int b, const std::string&, bool) {
        if (b == 0 && then) then();
    };
    dialog(std::move(d));
}
void toast(const std::string& t) { g_toasts.push_back({t, SDL_GetTicks()}); }
void log(const std::string& t) {
    A.logs.push_back(t);
    if (A.logs.size() > 4000) A.logs.erase(A.logs.begin(), A.logs.begin() + 1000);
    SDL_Log("%s", t.c_str());
}
bool dialog_open() { return !g_dialogs.empty(); }

namespace {
struct Holder { std::function<void(const std::string&)> done; };
void SDLCALL dialog_cb(void* ud, const char* const* list, int) {
    auto* h = (Holder*)ud;
    std::lock_guard l(g_cb_m);
    g_answers.push_back({std::move(h->done), list && list[0] ? list[0] : ""});
    delete h;
    SDL_Event e{};
    e.type = g_wake;
    SDL_PushEvent(&e);
}
std::vector<SDL_DialogFileFilter> filters_of(const std::vector<std::pair<std::string, std::string>>& f) {
    std::vector<SDL_DialogFileFilter> v;
    for (const auto& [name, pattern] : f) v.push_back({name.c_str(), pattern.c_str()});
    return v;
}
}  // namespace

void pick_file(const std::string&, const std::vector<std::pair<std::string, std::string>>& filters,
               std::function<void(const std::string&)> done) {
    const auto f = filters_of(filters);
    SDL_ShowOpenFileDialog(dialog_cb, new Holder{std::move(done)}, g_window, f.data(), (int)f.size(),
                           pack() ? pack()->path.c_str() : nullptr, false);
}
void save_file(const std::string&, const std::string& name, const std::vector<std::pair<std::string, std::string>>& filters,
               std::function<void(const std::string&)> done) {
    const auto f = filters_of(filters);
    std::string start = name;
    if (const char* home = SDL_GetUserFolder(SDL_FOLDER_DOCUMENTS)) start = join(home, name);
    SDL_ShowSaveFileDialog(dialog_cb, new Holder{std::move(done)}, g_window, f.data(), (int)f.size(), start.c_str());
}
void pick_folder(const std::string& start, std::function<void(const std::string&)> done) {
    SDL_ShowOpenFolderDialog(dialog_cb, new Holder{std::move(done)}, g_window, start.empty() ? nullptr : start.c_str(), false);
}
void drop_target(ImVec2 a, ImVec2 b, std::function<void(const std::string&)> done) { g_targets.push_back({a, b, std::move(done)}); }
bool drop_hover(ImVec2 a, ImVec2 b) {
    return g_dragging && g_drag_pos.x >= a.x && g_drag_pos.x < b.x && g_drag_pos.y >= a.y && g_drag_pos.y < b.y;
}

// ---------------------------------------------------------------- packs
const PackRef* pack() { return A.cur >= 0 && A.cur < (int)A.packs.size() ? &A.packs[A.cur] : nullptr; }
bool season_open() { return pack() && pack()->season && !A.loading && A.season.ents.type == Json::OBJ; }
std::string pack_path(const std::string& rel) { return pack() ? join(pack()->path, rel) : rel; }
std::string pack_rel(const std::string& path) {
    if (!pack()) return {};
    const std::string& root = pack()->path;
    if (path.size() <= root.size() + 1 || path.compare(0, root.size(), root) != 0 || (path[root.size()] != '/' && path[root.size()] != '\\'))
        return {};
    std::string rel = path.substr(root.size() + 1);
    for (char& c : rel)
        if (c == '\\') c = '/';
    if (lower(rel).size() > 4 && lower(rel).compare(rel.size() - 4, 4, ".dds") == 0) rel = rel.substr(0, rel.size() - 4) + ".png";
    return rel;
}
const Json* file_info(const std::string& path) {
    auto it = A.season.files.find(pack_rel(path));
    return it == A.season.files.end() ? nullptr : &it->second;
}
std::string usrdir() {
    if (A.game_dir.empty()) return {};
    for (const std::string& c : {join(A.game_dir, "USRDIR"), A.game_dir, join(A.game_dir, "PS3_GAME/USRDIR")})
        if (exists(join(c, "offline.wad"))) return c;
    return {};
}
void mark_dirty() { A.dirty = true; }

void refresh_packs() {
    const std::string cur = pack() ? pack()->path : std::string();
    A.packs.clear();
    for (const auto& [dir, season] : {std::pair{std::string("MODS"), true}, std::pair{std::string("PLAYER_HELMETS"), false}})
        for (const std::string& n : list_dirs(join(A.launcher_dir, dir))) A.packs.push_back({n, join(join(A.launcher_dir, dir), n), season});
    A.cur = -1;
    for (int i = 0; i < (int)A.packs.size(); i++)
        if (A.packs[i].path == cur) A.cur = i;
}

namespace {
std::vector<std::string> strings_of(const Json* j) {
    std::vector<std::string> v;
    if (j && j->type == Json::ARR)
        for (const Json& x : j->a) v.push_back(x.s);
    return v;
}

void loaded(const Reply& r, int index) {
    if (index != A.cur) return;   // another pack was opened meanwhile
    A.loading = false;
    static bool told = false;
    if (!told && !backend::python_summary().empty()) {
        log("tools: " + backend::tools_dir() + " on " + backend::python_summary());
        told = true;
    }
    for (const std::string& l : r.log) log(l);
    if (!r.ok) {
        A.season = {};
        message("Open pack", "This pack could not be opened:\n\n" + r.error);
        log(pack()->name + ": " + r.error);
        return;
    }
    Season& s = A.season;
    s = {};
    Json res = r.result;
    s.ents = std::move(res["ents"]);
    if (s.ents.type != Json::OBJ) s.ents = Json::object();
    s.dyn = std::move(res["dyn"]);
    s.roles = std::move(res["roles"]);
    s.figures = std::move(res["figures"]);
    s.orig_drivers = std::move(res["orig_drivers"]);
    s.orig_teams = std::move(res["orig_teams"]);
    for (auto& [k, v] : res["files"].o) s.files.emplace(k, std::move(v));
    s.race_teams = strings_of(res.get("race_teams"));
    s.race_drivers = strings_of(res.get("race_drivers"));
    s.steering_teams = strings_of(res.get("steering_teams"));
    s.crew_teams = strings_of(res.get("crew_teams"));
    s.known_teams = strings_of(res.get("known_teams"));
    s.classic_models = strings_of(res.get("classic_models"));
    s.has_template = res["has_template"].b;
    s.specular_maps = res["specular_maps"].b;
    s.points = res.str("points");
    s.points_header = res.str("points_header");
    if (const Json* v = res.get("driver_positions")) s.driver_pos = *v;
    if (const Json* v = res.get("driver_positions_game")) s.driver_pos_game = *v;
    if (const Json* v = res.get("engines")) s.engines = *v;
    if (const Json* v = res.get("engine_own")) s.engine_own = *v;
    if (const Json* v = res.get("tracks_meta")) s.tracks_meta = *v;
    if (const Json* v = res.get("stock_tracks")) s.stock_tracks = *v;
    s.stock_track_ids = strings_of(res.get("stock_track_ids"));
    if (s.stock_track_ids.empty() && s.stock_tracks.type == Json::ARR) {
        for (const Json& t : s.stock_tracks.a)
            if (std::string tid = t.str("id"); !tid.empty()) s.stock_track_ids.push_back(tid);
    }
    s.calendar = strings_of(res.get("calendar"));
    s.stock_calendar = strings_of(res.get("stock_calendar"));
    s.calendar_dates.clear();
    if (const Json* dates = res.get("calendar_dates"); dates && dates->type == Json::ARR)
        for (const Json& labels : dates->a) s.calendar_dates.push_back(strings_of(&labels));
    s.stray_entities = strings_of(res.get("stray_entities"));
    forms_reset();
    preview_reset();
    request_rims();
    const Json& lu = res["lineup"];
    if (lu.type == Json::OBJ) {   // rows that are not a valid season (edited by hand) make cars overlap in the game
        std::string problems, done;
        for (const std::string& p : strings_of(lu.get("problems"))) problems += p + "\n", log(pack()->name + ": " + p);
        for (const std::string& d : strings_of(lu.get("done"))) done += d + "\n";
        Json fixed = lu.get("fixed") ? *lu.get("fixed") : Json();
        Dialog d;
        d.title = "Driver line-up not valid";
        d.text = "Each of the 22 race drivers needs one row and exactly one seat.\n\n" + problems +
                 "\nRepair it like this? (Save to keep it)\n\n" + done;
        d.buttons = {"Repair", "Keep as it is"};
        d.done = [fixed, done](int b, const std::string&, bool) {
            if (b != 0 || !season_open()) return;
            A.season.ents = fixed;
            forms_reset();
            mark_dirty();
            request_rims();
            size_t k = 0, n;
            while ((n = done.find('\n', k)) != std::string::npos) {
                log(pack()->name + ": " + done.substr(k, n - k));
                k = n + 1;
            }
        };
        dialog(std::move(d));
    }
}
}  // namespace

void request_rims() {
    if (!pack() || !pack()->season) return;
    Json req = Json::object();
    req["cmd"] = Json::string("rims");
    req["pack"] = Json::string(pack()->path);
    req["cars"] = A.season.ents.has("cars") ? *A.season.ents.get("cars") : Json::array();
    Json teams = Json::array();
    for (const Json* t : rows_of(RIMS)) teams.a.push_back(Json::string(row_id(*t)));
    req["teams"] = teams;
    A.season.rims_loading = true;
    const int index = A.cur;
    backend::request(req, [index](const Reply& r) {
        if (index != A.cur) return;
        A.season.rims_loading = false;
        for (const std::string& l : r.log) log(l);
        if (r.ok) A.season.rims = r.result;
        else log("tyres: " + r.error);
    });
}

void open_pack(int index, bool force) {
    if (index == A.cur && !force && !A.loading) return;
    if (A.dirty && !force && pack()) {
        Dialog d;
        d.title = "Unsaved changes";
        d.text = "Save the changes to " + pack()->name + " first?";
        d.buttons = {"Save", "Discard", "Cancel"};
        d.done = [index](int b, const std::string&, bool) {
            if (b == 2) return;
            if (b == 0 && !save()) return;
            A.dirty = false;
            open_pack(index, true);
        };
        dialog(std::move(d));
        return;
    }
    A.cur = index;
    A.dirty = false;
    A.season = {};
    A.helmets.clear();
    A.filter.clear();
    for (std::string& s : A.sel) s.clear();
    forms_reset();
    preview_reset();
    livery_reset();
    engine_editor_reset();
    const PackRef* p = pack();
    if (!p) return;
    g_user.set("paths", "last_pack", p->name);
    if (!p->season) {   // helmet pack: its designs
        A.loading = false;
        for (const std::string& d : list_dirs(p->path))
            if (exists(join(join(p->path, d), "Colour.png"))) A.helmets.push_back(d);
        A.section = HELMETS;
        return;
    }
    if (!section_visible(A.section)) A.section = TEAMS;
    A.loading = true;
    Json req = Json::object();
    req["cmd"] = Json::string("open");
    req["game"] = Json::string(A.game_dir);
    req["pack"] = Json::string(p->path);
    backend::request(req, [index](const Reply& r) { loaded(r, index); });
}

void reload_pack() {
    if (A.cur >= 0) {
        const int i = A.cur;
        const int section = A.section;
        std::string sel[SECTIONS];
        std::copy(std::begin(A.sel), std::end(A.sel), sel);
        A.dirty = false;
        open_pack(i, true);
        A.section = section;
        std::copy(std::begin(sel), std::end(sel), A.sel);
    }
}

bool save() {
    if (!season_open()) return true;
    std::string what;
    if (!forms_valid(&what)) {
        message("Save", "A value is not valid:\n\n" + what);
        return false;
    }
    std::vector<std::string> pts;
    {
        std::string t = A.season.points;
        for (char& c : t)
            if (c == ',') c = ' ';
        size_t k = 0;
        while (k < t.size()) {
            while (k < t.size() && isspace((unsigned char)t[k])) k++;
            size_t e = k;
            while (e < t.size() && !isspace((unsigned char)t[e])) e++;
            if (e > k) pts.push_back(t.substr(k, e - k));
            k = e;
        }
        for (const std::string& p : pts)
            if (!std::all_of(p.begin(), p.end(), [](char c) { return c >= '0' && c <= '9'; })) {
                message("Save", "Points: whole numbers separated by spaces.");
                A.section = POINTS;
                return false;
            }
    }
    const std::string db = pack_path("DATABASE");
    bool ok = true;
    if (A.season.ents.type == Json::OBJ && !A.season.ents.o.empty())
        ok &= write_file(join(db, "entities.json"), dump(A.season.ents, 1, false));
    if (A.season.dyn.type == Json::OBJ) ok &= write_file(join(db, "dynamics.json"), dump(A.season.dyn, 1, true));
    if (A.season.driver_pos.type == Json::OBJ && !A.season.driver_pos.o.empty())
        ok &= write_file(join(db, "driver_positions.json"), dump(A.season.driver_pos, 1, true));
    if (A.season.engines.type == Json::OBJ && (!A.season.engines.o.empty() || exists(join(db, "engines.json"))))
        ok &= write_file(join(db, "engines.json"), dump(A.season.engines, 1, false));
    if (!A.season.calendar.empty() && A.season.calendar.size() <= 24 && A.season.stock_calendar.size() == 18) {
        const std::string cal_path = join(db, "calendar.json");
        if (A.season.calendar != A.season.stock_calendar) {
            Json cj = Json::array();
            for (const std::string& tid : A.season.calendar) cj.a.push_back(Json::string(tid));
            ok &= write_file(cal_path, dump(cj, 1, false));
        } else if (exists(cal_path)) {
            std::error_code ec;
            fs::remove(P(cal_path), ec);
            if (ec) ok = false;
        }
    }
    if (!pts.empty()) {
        std::string line;
        for (const std::string& p : pts) line += (line.empty() ? "" : " ") + p;
        ok &= write_file(join(db, "points.txt"), A.season.points_header + "\n" + line + "\n");
    }
    if (!ok) {
        message("Save", "Could not write the files in " + db + " (read-only, or open in another program?).");
        return false;
    }
    if (std::string err; !engine_editor_save(&err)) {
        message("Save", "The engine sounds: " + err + " (read-only, or open in another program?).");
        return false;
    }
    A.dirty = false;
    log(pack()->name + ": saved");
    toast("Saved " + pack()->name);
    return true;
}

void run_task(std::vector<std::string> args, std::function<void()> then) {
    if (A.task) {
        message("Content Manager", "Still working on the previous task.");
        return;
    }
    const std::string usr = usrdir();
    if (usr.empty()) {
        message("Game folder", "Choose the game folder first (PS3_GAME, with USRDIR/offline.wad): FOLDERS, top right.");
        return;
    }
    std::string shown = "> ";
    for (const std::string& a : args) shown += a + " ";
    args.insert(args.begin() + 1, usr);
    std::string err;
    A.progress = -1;
    A.status = "STARTING...";
    const bool ok = backend::run_task(args, [](const std::string& line) {
        if (line.rfind("PROGRESS ", 0) == 0) {   // PROGRESS a/b text
            const size_t sp = line.find(' ', 9), sl = line.find('/', 9);
            if (sl != std::string::npos && sp != std::string::npos && sl < sp) {
                const int a = atoi(line.c_str() + 9), b = std::max(1, atoi(line.c_str() + sl + 1));
                A.progress = (float)a / b;
                A.status = line.substr(sp + 1) + " (" + std::to_string(a) + "/" + std::to_string(b) + ")";
            }
            return;
        }
        log(line);
    }, [then](int rc) {
        A.task = false;
        A.progress = rc == 0 ? 1 : 0;
        A.status = rc == 0 ? "DONE" : "FAILED (EXIT CODE " + std::to_string(rc) + ")";
        log(rc == 0 ? "done" : "failed (exit code " + std::to_string(rc) + ")");
        if (rc == 0) {
            toast("Done");
            if (then) then();
        } else {
            message("Task failed", "The task stopped with exit code " + std::to_string(rc) + ": the log (bottom) says why.");
            g_log_open = true;
        }
    }, &err);
    if (!ok) {
        A.status = "READY";
        A.progress = 0;
        message("Content Manager", err);
        return;
    }
    A.task = true;
    log(shown);
}

void build() {
    const PackRef* p = pack();
    if (!p || A.loading) return;
    if (!p->season) {   // (the game reads the built GTFs, not the PNGs)
        if (!exists(join(p->path, "template.json"))) {
            message("Build", "This helmet pack has no template.json (not made by the Content Manager / season_pack.py): nothing to build.");
            return;
        }
        run_task({"build", p->path});
        return;
    }
    const bool custom_cal = !A.season.calendar.empty() && A.season.calendar.size() <= 24 &&
                            A.season.stock_calendar.size() == 18 &&
                            A.season.calendar != A.season.stock_calendar;
    const bool buildable = A.season.has_template || exists(join(p->path, "DATABASE/entities.json")) ||
                           exists(join(p->path, "TRACKS/tracks.json")) ||
                           exists(join(p->path, "DATABASE/calendar.json")) || custom_cal;
    if (!buildable) {
        message("Build", "This pack has no template.json (not made by the Content Manager / season_pack.py): nothing to build.");
        return;
    }
    if (save()) run_task({"build", p->path}, [] { reload_pack(); });
}
// the pack folder of the row selected on this page, which "Build only" builds alone (season_pack.py build --only):
// "" when the page has none or the pack lacks the folder
std::string build_target() {
    const PackRef* p = pack();
    if (!p || !p->season || !A.season.has_template) return "";
    const std::string& id = A.sel[A.section];
    std::string t;
    switch (A.section) {
        case TEAMS: case CLASSIC: t = id.empty() ? "" : "CARS/" + id; break;
        case DRIVERS: case EXTRA: t = id.empty() ? "" : "DRIVERS/" + id; break;
        case STEERING: t = id.empty() ? "" : "STEERING/" + id; break;
        case CREW: t = id.empty() ? "" : "CREW/" + id; break;
        case RIMS: t = "WHEELS"; break;
        default: break;
    }
    return !t.empty() && exists(join(p->path, t)) ? t : "";
}
void build_only() {
    const std::string t = build_target();
    if (t.empty() || A.loading || A.task) return;
    // (which rims and tyre maker a car has is a database edit)
    if (save()) run_task({"build", pack()->path, "--only", t == "WHEELS" ? "WHEELS,DATABASE" : t}, [] { reload_pack(); });
}
// a zip of the pack for other players: Build, then only the files the game reads (season_pack.py share)
void share_pack() {
    const PackRef* p = pack();
    if (!p || A.loading) return;
    const bool custom_cal = !A.season.calendar.empty() && A.season.calendar.size() <= 24 &&
                            A.season.stock_calendar.size() == 18 &&
                            A.season.calendar != A.season.stock_calendar;
    const bool shareable = A.season.has_template || exists(join(p->path, "DATABASE/entities.json")) ||
                           exists(join(p->path, "TRACKS/tracks.json")) ||
                           exists(join(p->path, "DATABASE/calendar.json")) || custom_cal;
    if (!p->season || !shareable) {
        message("Export .zip", "Only season packs made by the Content Manager / season_pack.py can be exported this way.");
        return;
    }
    save_file("Export the season pack (.zip)", p->name + ".zip", {{"Zip files", "zip"}}, [](const std::string& picked) {
        if (picked.empty() || !save()) return;
        std::string out = picked;
        if (lower(out).size() < 4 || lower(out).substr(out.size() - 4) != ".zip") out += ".zip";
        run_task({"share", pack()->path, out}, [out] {
            reload_pack();
            log(out + ": the season pack, ready to share (extract it into MODS/)");
            toast("Season pack exported");
        });
    });
}

namespace {
void new_pack(bool season) {
    Dialog d;
    d.title = season ? "New season pack" : "New player helmet pack";
    d.text = season ? "A copy of the game's teams, drivers, liveries and pictures to edit, in MODS/. About a minute."
                    : "The game's player helmet designs to paint, in PLAYER_HELMETS/.";
    d.input = true;
    d.input_label = "Folder name";
    if (season) {
        d.check_label = "With 3D models (OBJ + glTF for Blender)";
        d.check = A.models;
    }
    d.buttons = {"Create", "Cancel"};
    d.done = [season](int b, const std::string& name, bool models) {
        if (b != 0) return;
        if (name.empty() || name.find_first_of("\\/:*?\"<>|") != std::string::npos || name[0] == '.') {
            message(season ? "New season pack" : "New player helmet pack", "Not a valid folder name.");
            return;
        }
        const std::string dest = join(join(A.launcher_dir, season ? "MODS" : "PLAYER_HELMETS"), name);
        if (exists(join(dest, "template.json"))) {
            message("New pack", dest + " already exists.");
            return;
        }
        if (season) {
            A.models = models;
            g_user.set("settings", "models", models ? "1" : "0");
        }
        std::vector<std::string> args = {season ? "template" : "helmets", dest};
        if (season && models) args.push_back("--models");
        run_task(args, [dest] {
            refresh_packs();
            for (int i = 0; i < (int)A.packs.size(); i++)
                if (A.packs[i].path == dest) open_pack(i, true);
        });
    };
    dialog(std::move(d));
}

void folders_dialog();

// ---------------------------------------------------------------- settings
void load_launcher_dir(const std::string& d) {
    std::error_code ec;
    A.launcher_dir = U(fs::weakly_canonical(P(d), ec));
    Ini cfg;
    cfg.load(join(A.launcher_dir, "content_manager.ini"));
    A.game_dir = cfg.get("paths", "game", "");
    if (A.game_dir.empty()) {
        Ini li;
        li.load(join(A.launcher_dir, "f1ce_launcher.ini"));
        A.game_dir = li.get("game", "path", "");
    }
    g_user.set("paths", "launcher", A.launcher_dir);
    g_user.save(A.user_cfg);
    refresh_packs();
}
void save_game_dir() {
    Ini cfg;
    const std::string p = join(A.launcher_dir, "content_manager.ini");
    cfg.load(p);
    cfg.set("paths", "game", A.game_dir);
    cfg.save(p);
}

// ---------------------------------------------------------------- drawing
void draw_dialogs() {
    if (g_dialogs.empty()) return;
    Dialog& d = g_dialogs.front();
    static std::string value;
    static bool check;
    if (g_dialog_appearing) {
        ImGui::OpenPopup("##dialog");
        value = d.value;
        check = d.check;
    }
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float w = std::min(620 * S, ds.x - 40 * S);
    ImGui::SetNextWindowPos(ImVec2(ds.x / 2, ds.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0));
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0), ImVec2(w, ds.y - 60 * S));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, G(250));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 140));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24 * S, 0));
    int answer = -1;
    if (ImGui::BeginPopupModal("##dialog", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                                        ImGuiWindowFlags_AlwaysAutoResize)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const float ww = ImGui::GetWindowWidth(), cw = ww - 48 * S;
        carbon(dl, wp, ImVec2(wp.x + ww, wp.y + 54 * S), 1);
        dl->AddRectFilled(ImVec2(wp.x, wp.y + 54 * S), ImVec2(wp.x + ww, wp.y + 57 * S), RED);
        text(dl, F.black, 22, ImVec2(wp.x + 24 * S, wp.y + 13 * S), WHITE, upper(d.title));
        ImGui::Dummy(ImVec2(cw, 70 * S));
        if (!d.text.empty()) {
            ImGui::BeginChild("txt", ImVec2(cw, std::min(text_h(F.medium, 15, d.text, cw) + 6 * S, ds.y * 0.5f)), ImGuiChildFlags_None,
                              ImGuiWindowFlags_NoBackground);
            ImGui::PushFont(F.medium, 15 * S);
            ImGui::PushTextWrapPos(0);
            ImGui::PushStyleColor(ImGuiCol_Text, G(60));
            ImGui::TextUnformatted(d.text.c_str());
            ImGui::PopStyleColor();
            ImGui::PopTextWrapPos();
            ImGui::PopFont();
            ImGui::EndChild();
            ImGui::Dummy(ImVec2(cw, 6 * S));
        }
        if (d.input) {
            if (!d.input_label.empty()) {
                const ImVec2 p = ImGui::GetCursorScreenPos();
                text(dl, F.xbold, 11.5f, p, G(120), upper(d.input_label));
                ImGui::Dummy(ImVec2(cw, 18 * S));
            }
            if (g_dialog_appearing) ImGui::SetKeyboardFocusHere();
            if (input_text("##value", value, cw, nullptr, false, ImGuiInputTextFlags_EnterReturnsTrue)) answer = 0;
            ImGui::Dummy(ImVec2(cw, 6 * S));
        }
        if (!d.check_label.empty()) {
            ImGui::PushFont(F.semi, 15 * S);
            ImGui::PushStyleColor(ImGuiCol_CheckMark, RED);
            ImGui::PushStyleColor(ImGuiCol_FrameBg, G(232));
            ImGui::Checkbox(d.check_label.c_str(), &check);
            ImGui::PopStyleColor(2);
            ImGui::PopFont();
            ImGui::Dummy(ImVec2(cw, 4 * S));
        }
        ImGui::Dummy(ImVec2(cw, 8 * S));
        // buttons, right aligned, the main one last (rightmost)
        float total = 0;
        std::vector<float> ws;
        for (const std::string& b : d.buttons) {
            ws.push_back(text_w(F.xbold, 14, upper(b)) + 48 * S);
            total += ws.back() + 10 * S;
        }
        float x = ImGui::GetCursorScreenPos().x + cw - total + 10 * S;
        const float y = ImGui::GetCursorScreenPos().y;
        for (int i = (int)d.buttons.size() - 1; i >= 0; i--) {
            ImGui::SetCursorScreenPos(ImVec2(x, y));
            const Btn st = i == 0 ? Btn::PRIMARY : Btn::LIGHT;
            if (button(("db" + std::to_string(i)).c_str(), d.buttons[i], st, ws[i])) answer = i;
            x += ws[i] + 10 * S;
        }
        ImGui::Dummy(ImVec2(cw, 20 * S));
        if (!d.input && ImGui::IsKeyPressed(ImGuiKey_Enter, false) && !g_dialog_appearing) answer = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) answer = (int)d.buttons.size() - 1;
        if (answer >= 0) ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
    g_dialog_appearing = false;
    if (answer >= 0) {
        Dialog done = std::move(g_dialogs.front());
        g_dialogs.erase(g_dialogs.begin());
        if (!g_dialogs.empty()) g_dialog_appearing = true;
        if (done.done) done.done(answer, value, check);
    }
}

void draw_toasts(float bottom) {
    const Uint64 now = SDL_GetTicks();
    std::erase_if(g_toasts, [now](const Toast& t) { return now - t.t0 > 3600; });
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    float y = bottom - 12 * S;
    for (auto it = g_toasts.rbegin(); it != g_toasts.rend(); ++it) {
        const float age = (now - it->t0) / 1000.0f, a = std::clamp(std::min(age * 6, (3.6f - age) * 3), 0.0f, 1.0f);
        const float w = text_w(F.xbold, 15, upper(it->text)) + 40 * S, h = 38 * S;
        const ImVec2 p(ds.x - w - 20 * S + (1 - a) * 30 * S, y - h);
        dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32(24, 24, 24, (int)(240 * a)));
        dl->AddRectFilled(p, ImVec2(p.x + 5 * S, p.y + h), IM_COL32(211, 47, 47, (int)(255 * a)));
        text(dl, F.xbold, 15, ImVec2(p.x + 20 * S, p.y + 9 * S), IM_COL32(255, 255, 255, (int)(255 * a)), upper(it->text));
        y -= h + 8 * S;
    }
}

// the pack switcher in the top band, and its list
void pack_switcher(ImDrawList* dl, float x, float y, float w, float h) {
    ImGui::SetCursorScreenPos(ImVec2(x, y));
    const bool clicked = ImGui::InvisibleButton("packbox", ImVec2(w, h));
    const bool hv = ImGui::IsItemHovered();
    const float slant = 12 * S;
    const ImVec2 q[4] = {ImVec2(x + slant, y), ImVec2(x + w, y), ImVec2(x + w - slant, y + h), ImVec2(x, y + h)};
    dl->AddConvexPolyFilled(q, 4, IM_COL32(255, 255, 255, hv || g_packs_popup ? 34 : 16));
    dl->AddPolyline(q, 4, IM_COL32(255, 255, 255, 90), ImDrawFlags_Closed, 1.2f * S);
    const PackRef* p = pack();
    text(dl, F.xbold, 10.5f, ImVec2(x + 22 * S, y + 6 * S), IM_COL32(170, 170, 170, 255),
         p ? (p->season ? "SEASON PACK" : "PLAYER HELMET PACK") : "NO PACK OPEN");
    const std::string name = p ? upper(p->name) : "CHOOSE A PACK";
    dl->PushClipRect(ImVec2(x, y), ImVec2(x + w - 44 * S, y + h), true);
    text(dl, F.black, 21, ImVec2(x + 20 * S, y + 19 * S), WHITE, name);
    if (A.dirty) {
        const float nx = x + 20 * S + text_w(F.black, 21, name) + 10 * S;
        dl->AddCircleFilled(ImVec2(nx + 5 * S, y + 33 * S), 5 * S, RED);
        text(dl, F.xbold, 10.5f, ImVec2(nx + 14 * S, y + 27 * S), IM_COL32(239, 154, 154, 255), "UNSAVED");
    }
    dl->PopClipRect();
    const float ax = x + w - 30 * S, ay = y + h / 2;
    dl->AddTriangleFilled(ImVec2(ax - 7 * S, ay - 4 * S), ImVec2(ax + 7 * S, ay - 4 * S), ImVec2(ax, ay + 5 * S), RED);
    if (clicked || (ImGui::IsKeyPressed(ImGuiKey_P, false) && ImGui::GetIO().KeyCtrl)) {
        ImGui::OpenPopup("packs");
        g_packs_popup = true;
    }
    ImGui::SetNextWindowPos(ImVec2(x, y + h + 4 * S));
    ImGui::SetNextWindowSize(ImVec2(std::max(w, 420 * S), 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8 * S, 8 * S));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, G(250));
    if (ImGui::BeginPopup("packs")) {
        ImDrawList* pl = ImGui::GetWindowDrawList();
        for (int kind = 0; kind < 2; kind++) {
            const bool season = kind == 0;
            const ImVec2 hp = ImGui::GetCursorScreenPos();
            text(pl, F.black, 13, ImVec2(hp.x + 6 * S, hp.y + 6 * S), GREY, season ? "SEASON PACKS  (MODS)" : "PLAYER HELMET PACKS  (PLAYER_HELMETS)");
            ImGui::Dummy(ImVec2(0, 26 * S));
            std::vector<ListRow> rows;
            std::vector<int> idx;
            for (int i = 0; i < (int)A.packs.size(); i++)
                if (A.packs[i].season == season) {
                    rows.push_back({A.packs[i].name, exists(join(A.packs[i].path, "template.json")) ? "" : "no template: files only"});
                    idx.push_back(i);
                }
            int sel = -1;
            for (int k = 0; k < (int)idx.size(); k++)
                if (idx[k] == A.cur) sel = k;
            if (rows.empty()) {
                const ImVec2 e = ImGui::GetCursorScreenPos();
                text(pl, F.medium, 14, ImVec2(e.x + 8 * S, e.y), HELP, "none yet");
                ImGui::Dummy(ImVec2(0, 22 * S));
            }
            const int c = list_rows(season ? "s" : "h", rows, sel, false);
            if (c >= 0) {
                ImGui::CloseCurrentPopup();
                open_pack(idx[c]);
            }
            if (button(season ? "news" : "newh", season ? "+ New season pack" : "+ New helmet pack", Btn::DARK, 0)) {
                ImGui::CloseCurrentPopup();
                new_pack(season);
            }
            ImGui::Dummy(ImVec2(0, 10 * S));
        }
        ImGui::EndPopup();
    } else {
        g_packs_popup = false;
    }
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
}

void welcome(float x0, float y0, float x1, float y1) {
    ImGui::SetCursorScreenPos(ImVec2(x0, y0));
    ImGui::BeginChild("welcome", ImVec2(x1 - x0, y1 - y0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float w = std::min(980 * S, x1 - x0 - 60 * S), cx = x0 + (x1 - x0 - w) / 2;
    ImGui::SetCursorScreenPos(ImVec2(cx, y0 + 40 * S));
    ImGui::BeginGroup();
    ImGui::PushItemWidth(w);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    text(dl, F.black, 40, p, INK, "PICK A PACK");
    text(dl, F.medium, 16, ImVec2(p.x, p.y + 50 * S), HELP,
         "Season packs change the teams, drivers, liveries and pictures; player helmet packs the profile helmets. "
         "Original game files are never changed.", w);
    ImGui::Dummy(ImVec2(w, 100 * S));
    if (usrdir().empty()) {
        const ImVec2 b = ImGui::GetCursorScreenPos();
        dl->AddRectFilled(b, ImVec2(b.x + w, b.y + 60 * S), tint(235));
        dl->AddRectFilled(b, ImVec2(b.x + 6 * S, b.y + 60 * S), RED);
        text(dl, F.xbold, 15, ImVec2(b.x + 20 * S, b.y + 10 * S), RED, "GAME FOLDER NOT SET");
        text(dl, F.medium, 14, ImVec2(b.x + 20 * S, b.y + 32 * S), INK,
             "New packs and Build read the game: choose its PS3_GAME folder (with USRDIR/offline.wad).");
        ImGui::SetCursorScreenPos(ImVec2(b.x + w - 190 * S, b.y + 14 * S));
        if (button("wgame", "Game folder...", Btn::PRIMARY, 176 * S)) folders_dialog();
        ImGui::SetCursorScreenPos(ImVec2(b.x, b.y + 76 * S));
    }
    for (int kind = 0; kind < 2; kind++) {
        const bool season = kind == 0;
        group_title(season ? "Season packs" : "Player helmet packs");
        const float tw = 300 * S, gap = 14 * S;
        const int cols = std::max(1, (int)((w + gap) / (tw + gap)));
        const float cwid = (w - gap * (cols - 1)) / cols, th = 74 * S;
        int n = 0;
        const ImVec2 g0 = ImGui::GetCursorScreenPos();
        for (int i = 0; i <= (int)A.packs.size(); i++) {
            const bool add = i == (int)A.packs.size();
            if (!add && A.packs[i].season != season) continue;
            const ImVec2 t(g0.x + (n % cols) * (cwid + gap), g0.y + (n / cols) * (th + gap));
            n++;
            ImGui::SetCursorScreenPos(t);
            ImGui::PushID(add ? (season ? "adds" : "addh") : A.packs[i].path.c_str());
            const bool c = ImGui::InvisibleButton("tile", ImVec2(cwid, th));
            const bool hv = ImGui::IsItemHovered();
            ImGui::PopID();
            const float sl = 12 * S;
            const ImVec2 q[4] = {ImVec2(t.x + sl, t.y), ImVec2(t.x + cwid, t.y), ImVec2(t.x + cwid - sl, t.y + th), ImVec2(t.x, t.y + th)};
            if (add) {
                dl->AddPolyline(q, 4, hv ? RED : G(200), ImDrawFlags_Closed, 2 * S);
                const std::string l = season ? "+ NEW SEASON PACK" : "+ NEW HELMET PACK";
                text(dl, F.black, 18, ImVec2(t.x + (cwid - text_w(F.black, 18, l)) / 2, t.y + (th - 18 * S) / 2 - 2 * S), hv ? RED : GREY, l);
                if (c) new_pack(season);
                continue;
            }
            if (hv) {
                dl->PushClipRect(t, ImVec2(t.x + cwid, t.y + th), true);
                carbon(dl, t, ImVec2(t.x + cwid, t.y + th), 1);
                dl->AddTriangleFilled(t, ImVec2(t.x + sl, t.y), ImVec2(t.x, t.y + th), BODY);
                dl->AddTriangleFilled(ImVec2(t.x + cwid, t.y), ImVec2(t.x + cwid, t.y + th), ImVec2(t.x + cwid - sl, t.y + th), BODY);
                dl->PopClipRect();
            } else {
                dl->AddConvexPolyFilled(q, 4, LIGHT);
            }
            dl->AddRectFilled(ImVec2(t.x + 18 * S, t.y + th - 7 * S), ImVec2(t.x + 70 * S, t.y + th - 4 * S), RED);
            dl->PushClipRect(t, ImVec2(t.x + cwid - 16 * S, t.y + th), true);
            text(dl, F.black, 22, ImVec2(t.x + 22 * S, t.y + 12 * S), hv ? WHITE : INK, upper(A.packs[i].name));
            const bool tpl = exists(join(A.packs[i].path, "template.json"));
            text(dl, F.medium, 13, ImVec2(t.x + 22 * S, t.y + 42 * S), hv ? IM_COL32(190, 190, 190, 255) : HELP,
                 season ? (tpl ? "season pack" : "season pack, no template: files only") : "player helmet pack");
            dl->PopClipRect();
            if (c) open_pack(i);
        }
        ImGui::SetCursorScreenPos(ImVec2(g0.x, g0.y + ((n + cols - 1) / cols) * (th + gap)));
        ImGui::Dummy(ImVec2(w, 16 * S));
    }
    ImGui::PopItemWidth();
    ImGui::EndGroup();
    ImGui::EndChild();
}

struct FolderEdit { bool on = false, appearing = false; std::string launcher, game; };
FolderEdit g_fe;
void folders_dialog() {
    g_fe = {true, true, A.launcher_dir, A.game_dir};
}
void draw_folders() {
    if (!g_fe.on) return;
    if (g_fe.appearing) ImGui::OpenPopup("##folders");
    g_fe.appearing = false;
    const ImVec2 ds = ImGui::GetIO().DisplaySize;
    const float w = std::min(760 * S, ds.x - 40 * S);
    ImGui::SetNextWindowPos(ImVec2(ds.x / 2, ds.y / 2), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(w, 0));
    ImGui::PushStyleColor(ImGuiCol_PopupBg, G(250));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg, IM_COL32(0, 0, 0, 140));
    ImGui::PushStyleVar(ImGuiStyleVar_PopupBorderSize, 0);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(24 * S, 0));
    if (ImGui::BeginPopupModal("##folders", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                                                         ImGuiWindowFlags_AlwaysAutoResize)) {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 wp = ImGui::GetWindowPos();
        const float ww = ImGui::GetWindowWidth(), cw = ww - 48 * S;
        carbon(dl, wp, ImVec2(wp.x + ww, wp.y + 54 * S), 1);
        dl->AddRectFilled(ImVec2(wp.x, wp.y + 54 * S), ImVec2(wp.x + ww, wp.y + 57 * S), RED);
        text(dl, F.black, 22, ImVec2(wp.x + 24 * S, wp.y + 13 * S), WHITE, "FOLDERS");
        ImGui::Dummy(ImVec2(cw, 70 * S));
        auto row = [&](const char* id, const char* label, std::string& v, const std::string& problem) {
            const ImVec2 p = ImGui::GetCursorScreenPos();
            text(dl, F.xbold, 11.5f, p, problem.empty() ? G(120) : RED, label);
            ImGui::Dummy(ImVec2(cw, 18 * S));
            input_text(id, v, cw - 130 * S, nullptr, !problem.empty());
            ImGui::SameLine(0, 10 * S);
            if (button((std::string(id) + "b").c_str(), "Browse...", Btn::DARK, 120 * S))
                pick_folder(v, [&v](const std::string& d) {
                    if (!d.empty()) v = d;
                });
            if (!problem.empty()) {
                const ImVec2 q = ImGui::GetCursorScreenPos();
                text(dl, F.medium, 13, q, RED, problem);
                ImGui::Dummy(ImVec2(cw, 18 * S));
            }
            ImGui::Dummy(ImVec2(cw, 10 * S));
        };
        row("##ld", "LAUNCHER FOLDER (MODS, PLAYER_HELMETS)", g_fe.launcher, is_dir(g_fe.launcher) ? "" : "not a folder");
        std::string gp;
        {
            const std::string keep = A.game_dir;
            A.game_dir = g_fe.game;
            gp = usrdir().empty() ? "no USRDIR/offline.wad in this folder: choose PS3_GAME" : "";
            A.game_dir = keep;
        }
        row("##gd", "GAME FOLDER (PS3_GAME)", g_fe.game, gp);
        ImGui::Dummy(ImVec2(cw, 4 * S));
        const float y = ImGui::GetCursorScreenPos().y, x = ImGui::GetCursorScreenPos().x;
        ImGui::SetCursorScreenPos(ImVec2(x + cw - 250 * S, y));
        const bool ok = button("fok", "Apply", Btn::PRIMARY, 120 * S);
        ImGui::SetCursorScreenPos(ImVec2(x + cw - 120 * S, y));
        const bool cancel = button("fcancel", "Cancel", Btn::LIGHT, 120 * S) || ImGui::IsKeyPressed(ImGuiKey_Escape, false);
        ImGui::Dummy(ImVec2(cw, 20 * S));
        if (ok) {
            const bool new_launcher = g_fe.launcher != A.launcher_dir;
            A.game_dir = g_fe.game;
            if (new_launcher && is_dir(g_fe.launcher)) {
                A.cur = -1;
                A.dirty = false;
                load_launcher_dir(g_fe.launcher);
            }
            save_game_dir();
            log("game folder: " + A.game_dir);
        }
        if (ok || cancel) {
            ImGui::CloseCurrentPopup();
            g_fe.on = false;
        }
        ImGui::EndPopup();
    }
    ImGui::PopStyleVar(2);
    ImGui::PopStyleColor(2);
}

void step_section(int d) {
    for (int k = 1; k <= SECTIONS; k++) {
        const int s = (A.section + d * k + SECTIONS * 4) % SECTIONS;
        if (section_visible(s)) {
            A.section = s;
            A.filter.clear();
            return;
        }
    }
}

void frame() {
    ImGuiIO& io = ImGui::GetIO();
    const float W = io.DisplaySize.x, H = io.DisplaySize.y;
    const bool modal = dialog_open() || g_fe.on || viewer_open() || model_viewer_open();

    // keys
    if (!modal) {
        const bool ctrl = io.KeyCtrl;
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_S, false)) save();
        if (ImGui::IsKeyPressed(ImGuiKey_F5, false)) io.KeyShift ? build_only() : build();
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_L, false)) g_log_open = !g_log_open;
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_Tab, false)) step_section(io.KeyShift ? -1 : 1);
        if (ctrl && ImGui::IsKeyPressed(ImGuiKey_F, false)) g_focus_filter = true;
        if (ctrl && pack()) {
            int n = 0;
            for (int s = 0; s < SECTIONS; s++)
                if (section_visible(s)) {
                    n++;
                    if (n <= 9 && ImGui::IsKeyPressed((ImGuiKey)(ImGuiKey_1 + n - 1), false)) A.section = s, A.filter.clear();
                }
        }
    }
    if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Equal) || ImGui::IsKeyPressed(ImGuiKey_KeypadAdd))) g_zoom = std::min(2.0f, g_zoom + 0.1f);
    if (io.KeyCtrl && (ImGui::IsKeyPressed(ImGuiKey_Minus) || ImGui::IsKeyPressed(ImGuiKey_KeypadSubtract))) g_zoom = std::max(0.6f, g_zoom - 0.1f);
    if (io.KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_0)) g_zoom = 1;

    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
    ImGui::Begin("main", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
                                      ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoBackground |
                                      ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), BODY);

    // ------------------------------------------------ top band
    const float top_h = 74 * S;
    carbon(dl, ImVec2(0, 0), ImVec2(W, top_h), 1);
    float x = 20 * S;
    if (SDL_Texture* lg = logo_texture()) {
        dl->AddImage(tex(lg), ImVec2(x, 9 * S), ImVec2(x + 56 * S, 65 * S));
        x += 56 * S + 14 * S;
    }
    text(dl, F.black, 25, ImVec2(x, 13 * S), WHITE, "CONTENT MANAGER");
    text(dl, F.semi, 12.5f, ImVec2(x + 2 * S, 44 * S), IM_COL32(170, 170, 170, 255), "F1 CHAMPIONSHIP EDITION  ·  v" F1CE_VERSION_SHORT);
    x += std::max(text_w(F.black, 25, "CONTENT MANAGER"), text_w(F.semi, 12.5f, "F1 CHAMPIONSHIP EDITION  ·  v" F1CE_VERSION_SHORT)) + 34 * S;
    // right: build, save, folders
    float rx = W - 20 * S;
    const bool can_build = pack() && !A.loading && !A.task;
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    {
        const float bw = text_w(F.xbold, 14, "BUILD") + 40 * S + text_w(F.semi, 11, "F5") + 22 * S;
        rx -= bw;
        ImGui::SetCursorScreenPos(ImVec2(rx, 21 * S));
        if (button("build", "Build", Btn::PRIMARY, bw, "F5", can_build,
                   "Saves, then makes the files the game loads from this pack's edits (a few seconds to a minute).")) build();
        // build only the folder of the selected team / driver / ... (the rest stays as built before)
        const std::string target = build_target();
        std::string what = target.empty() ? "SELECTION" : upper(target.substr(target.find('/') + 1));
        if (what.size() > 14) what = what.substr(0, 12) + "...";
        const std::string ol = "Build " + what;
        const float ow = text_w(F.xbold, 14, upper(ol)) + 40 * S + text_w(F.semi, 11, "SHIFT+F5") + 22 * S;
        rx -= ow + 10 * S;
        ImGui::SetCursorScreenPos(ImVec2(rx, 21 * S));
        static std::string only_tip;
        only_tip = target.empty()
                       ? "Builds only the selected team's, driver's, steering wheel's or crew's folder (or the rims): select one first."
                       : target == "WHEELS"
                       ? "Saves, then builds only WHEELS/ and the database (much faster). The files built earlier from the rest of the "
                         "pack stay as they are."
                       : "Saves, then builds only " + target + "/ (much faster). The files built earlier from the rest of the pack "
                         "stay as they are; database edits (names, line-up, ratings) need the full Build.";
        if (button("buildonly", ol, Btn::GHOST, ow, "SHIFT+F5", can_build && !target.empty(), only_tip.c_str())) build_only();
        const float sw = text_w(F.xbold, 14, "SAVE") + 40 * S + text_w(F.semi, 11, "CTRL+S") + 22 * S;
        rx -= sw + 10 * S;
        ImGui::SetCursorScreenPos(ImVec2(rx, 21 * S));
        if (button("save", "Save", Btn::GHOST, sw, "CTRL+S", season_open() && A.dirty, "Writes the edits to the pack's files.")) save();
        const float fw = text_w(F.xbold, 14, "FOLDERS") + 40 * S;
        rx -= fw + 10 * S;
        ImGui::SetCursorScreenPos(ImVec2(rx, 21 * S));
        if (button("folders", "Folders", Btn::GHOST, fw, nullptr, true, "The launcher folder (MODS, PLAYER_HELMETS) and the game folder (PS3_GAME).")) folders_dialog();
        if (usrdir().empty()) dl->AddCircleFilled(ImVec2(rx + fw - 8 * S, 23 * S), 5 * S, RED);
        const float zw = text_w(F.xbold, 14, "EXPORT .ZIP") + 40 * S;
        rx -= zw + 10 * S;
        ImGui::SetCursorScreenPos(ImVec2(rx, 21 * S));
        if (button("share", "Export .zip", Btn::GHOST, zw, nullptr, can_build && pack()->season,
                   "Builds the pack, then writes a .zip with only what the game needs to run it (no editable pictures or "
                   "3D models): the pack to give to other players, who extract it into their MODS folder."))
            share_pack();
        const char* tl = dark_theme() ? "Light" : "Dark";
        const float tw = text_w(F.xbold, 14, upper(tl)) + 40 * S;
        rx -= tw + 10 * S;
        ImGui::SetCursorScreenPos(ImVec2(rx, 21 * S));
        if (button("theme", tl, Btn::GHOST, tw, nullptr, true,
                   dark_theme() ? "Switches to the light theme (white body)." : "Switches to the dark theme (dark grey body).")) {
            set_theme(!dark_theme());
            g_user.set("window", "theme", dark_theme() ? "dark" : "light");
            g_user.save(A.user_cfg);
        }
    }
    const float pw = std::min(420 * S, rx - x - 24 * S);
    if (pw > 160 * S) pack_switcher(dl, x, 12 * S, pw, 50 * S);
    ImGui::PopItemFlag();
    chrome(dl, 0, W, top_h, true);

    // ------------------------------------------------ bottom band
    const float bot_h = 42 * S, log_h = g_log_open ? std::min(240 * S, H * 0.35f) : 0;
    const float bot_y = H - bot_h;
    chrome(dl, 0, W, bot_y - 8 * S, false);
    carbon(dl, ImVec2(0, bot_y), ImVec2(W, H), 0.8f);
    {
        float bx = 20 * S;
        const float cy = bot_y + bot_h / 2;
        if (A.task) {
            spinner(dl, ImVec2(bx + 9 * S, cy), 8 * S, RED);
            bx += 28 * S;
        }
        const std::string st = upper(A.status);
        dl->PushClipRect(ImVec2(bx, bot_y), ImVec2(bx + 380 * S, H), true);
        text(dl, F.xbold, 13, ImVec2(bx, cy - 8 * S), A.task ? WHITE : IM_COL32(170, 170, 170, 255), st);
        dl->PopClipRect();
        bx += std::min(text_w(F.xbold, 13, st), 380 * S) + 16 * S;
        if (A.task || A.progress > 0) {   // the bar
            const float bw = 220 * S, bh = 10 * S, by = cy - bh / 2;
            dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw, by + bh), IM_COL32(255, 255, 255, 30));
            if (A.progress < 0) {
                const float t = (float)fmod(ImGui::GetTime() * 0.8, 1.0), seg = bw * 0.3f;
                const float a = bx + (bw + seg) * t - seg;
                dl->AddRectFilled(ImVec2(std::max(bx, a), by), ImVec2(std::min(bx + bw, a + seg), by + bh), RED);
            } else {
                dl->AddRectFilled(ImVec2(bx, by), ImVec2(bx + bw * std::clamp(A.progress, 0.0f, 1.0f), by + bh), RED);
            }
            bx += bw + 18 * S;
        }
        // right: cancel, folder, log
        float r = W - 16 * S;
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        auto small = [&](const char* id, const char* label, const char* key, Btn st) {
            const float w = text_w(F.xbold, 14, label) + 36 * S + (key ? text_w(F.semi, 11, key) + 22 * S : 0);
            r -= w;
            ImGui::SetCursorScreenPos(ImVec2(r, cy - 16 * S));
            r -= 8 * S;
            return button(id, label, st, w, key);
        };
        if (small("log", g_log_open ? "Hide log" : "Log", "CTRL+L", Btn::GHOST)) g_log_open = !g_log_open;
        if (pack() && small("openpack", "Open pack folder", nullptr, Btn::GHOST)) open_in_shell(pack()->path);
        if (A.task && small("cancel", "Cancel", nullptr, Btn::PRIMARY))
            confirm("Cancel the task", "Stop the task now? It stays half done (run it again).", "Stop", [] { backend::cancel_task(); });
        ImGui::PopItemFlag();
        // the last log line, between
        if (!A.logs.empty() && r - bx > 120 * S) {
            dl->PushClipRect(ImVec2(bx, bot_y), ImVec2(r - 10 * S, H), true);
            text(dl, F.medium, 13, ImVec2(bx, cy - 8 * S), IM_COL32(150, 150, 150, 255), A.logs.back());
            dl->PopClipRect();
            if (ImGui::IsMouseHoveringRect(ImVec2(bx, bot_y), ImVec2(r, H)) && ImGui::IsMouseClicked(0)) g_log_open = !g_log_open;
        }
    }

    // ------------------------------------------------ sections (tabs) and the body
    const float tabs_y = top_h + 8 * S, tabs_h = pack() ? 50 * S : 0;
    const float body_y0 = tabs_y + tabs_h + 6 * S, body_y1 = bot_y - 8 * S - log_h;
    if (pack()) {
        float tx = 20 * S;
        ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
        int n = 0;
        for (int s = 0; s < SECTIONS; s++) {
            if (!section_visible(s)) continue;
            n++;
            const std::string l = section_name(s);
            const float w = text_w(F.xbold, 15.5f, l) + 36 * S, h = 36 * S, ty = tabs_y + 8 * S, sl = 9 * S;
            ImGui::SetCursorScreenPos(ImVec2(tx, ty));
            ImGui::PushID(s);
            if (ImGui::InvisibleButton("tab", ImVec2(w, h)) && A.section != s) A.section = s, A.filter.clear();
            const bool hv = ImGui::IsItemHovered();
            if (hv && n <= 9) ImGui::SetTooltip("Ctrl+%d", n);
            ImGui::PopID();
            const ImVec2 q[4] = {ImVec2(tx + sl, ty), ImVec2(tx + w, ty), ImVec2(tx + w - sl, ty + h), ImVec2(tx, ty + h)};
            if (s == A.section) {
                dl->PushClipRect(ImVec2(tx, ty), ImVec2(tx + w, ty + h), true);
                carbon(dl, ImVec2(tx, ty), ImVec2(tx + w, ty + h), 1);
                dl->AddTriangleFilled(ImVec2(tx, ty), ImVec2(tx + sl, ty), ImVec2(tx, ty + h), BODY);
                dl->AddTriangleFilled(ImVec2(tx + w, ty), ImVec2(tx + w, ty + h), ImVec2(tx + w - sl, ty + h), BODY);
                dl->PopClipRect();
                dl->AddLine(ImVec2(tx + 2 * S, ty + h + 3 * S), ImVec2(tx + w - sl, ty + h + 3 * S), RED, 3 * S);
            } else if (hv) {
                dl->AddConvexPolyFilled(q, 4, G(232));
            }
            text(dl, F.xbold, 15.5f, ImVec2(tx + 18 * S, ty + 8 * S), s == A.section ? WHITE : hv ? INK : G(120), l);
            tx += w + 4 * S;
        }
        ImGui::PopItemFlag();
        // the pack's state at the right of the tabs
        std::string state;
        if (A.loading) state = "LOADING...";
        else if (pack()->season && !A.season.has_template && season_open()) state = "NO TEMPLATE: FILES ONLY";
        if (!state.empty()) {
            const float sx = W - 20 * S - text_w(F.xbold, 12.5f, state);
            if (sx > tx + 10 * S) text(dl, F.xbold, 12.5f, ImVec2(sx, tabs_y + 20 * S), GREY, state);
        }
        dl->AddLine(ImVec2(20 * S, tabs_y + tabs_h), ImVec2(W - 20 * S, tabs_y + tabs_h), G(230), 1);
    }
    if (!pack()) {
        welcome(0, top_h + 8 * S, W, body_y1);
    } else if (A.loading) {
        spinner(dl, ImVec2(W / 2, (body_y0 + body_y1) / 2 - 20 * S), 22 * S, RED);
        const char* t = "OPENING THE PACK";
        text(dl, F.black, 18, ImVec2((W - text_w(F.black, 18, t)) / 2, (body_y0 + body_y1) / 2 + 16 * S), GREY, t);
    } else {
        if (!modal) page_keys(A.section);
        if (g_focus_filter) {
            ImGui::SetKeyboardFocusHere();   // (the filter field is the next item: pages draw it first)
            g_focus_filter = false;
        }
        page(A.section, 20 * S, body_y0, W - 20 * S, body_y1);
    }

    // ------------------------------------------------ the log
    if (g_log_open) {
        const float ly = body_y1 + 4 * S;
        dl->AddRectFilled(ImVec2(0, ly), ImVec2(W, bot_y - 8 * S), IM_COL32(26, 26, 26, 255));
        ImGui::SetCursorScreenPos(ImVec2(16 * S, ly + 6 * S));
        ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(26, 26, 26, 255));
        ImGui::BeginChild("log", ImVec2(W - 32 * S, bot_y - 8 * S - ly - 10 * S), ImGuiChildFlags_None, 0);
        ImGui::PushFont(F.medium, 13.5f * S);
        ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(200, 200, 200, 255));
        ImGuiListClipper clip;
        clip.Begin((int)A.logs.size());
        while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
                const std::string& l = A.logs[i];
                const bool cmd = !l.empty() && l[0] == '>';
                if (cmd) ImGui::PushStyleColor(ImGuiCol_Text, IM_COL32(239, 154, 154, 255));
                ImGui::TextUnformatted(l.c_str());
                if (cmd) ImGui::PopStyleColor();
            }
        static size_t last_n = 0;
        if (A.logs.size() != last_n) {
            ImGui::SetScrollHereY(1.0f);
            last_n = A.logs.size();
        }
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::EndChild();
        ImGui::PopStyleColor();
    }
    ImGui::End();
    ImGui::PopStyleVar(2);
    viewer();
    {   // F1CE_CM_3D=car|helmet|tyres (tests): the 3D viewer of the selected row once the pack is open
        // (F1CE_CM_3D_LEVEL: 1, 2 a LOD, 3 the damage)
        static const char* t = SDL_getenv("F1CE_CM_3D");
        static bool opened = false;
        if (t && !opened && season_open() && !A.loading && !A.season.rims_loading && !A.sel[A.section].empty()) {
            opened = true;
            const std::string k = t;
            open_model(k == "helmet" ? Model3D::HELMET : k == "tyres" ? Model3D::TYRES : Model3D::CAR, A.sel[A.section],
                       SDL_getenv("F1CE_CM_3D_LEVEL") ? atoi(SDL_getenv("F1CE_CM_3D_LEVEL")) : 0);
        }
    }
    model_viewer();
    draw_folders();
    draw_dialogs();
    draw_toasts(bot_y - 8 * S - log_h);
}

void style() {
    ImGuiStyle& s = ImGui::GetStyle();
    s.WindowRounding = s.FrameRounding = s.PopupRounding = s.ChildRounding = s.GrabRounding = s.ScrollbarRounding = 0;
    s.Colors[ImGuiCol_NavCursor] = ImVec4(0.83f, 0.18f, 0.18f, 1);
    s.Colors[ImGuiCol_ChildBg] = ImVec4(0, 0, 0, 0);
    s.Colors[ImGuiCol_TextSelectedBg] = ImVec4(0.83f, 0.18f, 0.18f, 0.35f);
    s.Colors[ImGuiCol_Header] = ImVec4(0.83f, 0.18f, 0.18f, 0.25f);
    s.Colors[ImGuiCol_HeaderHovered] = ImVec4(0.83f, 0.18f, 0.18f, 0.18f);
    s.Colors[ImGuiCol_HeaderActive] = ImVec4(0.83f, 0.18f, 0.18f, 0.4f);
    s.Colors[ImGuiCol_ScrollbarBg] = ImVec4(0, 0, 0, 0);
    s.Colors[ImGuiCol_ScrollbarGrabHovered] = ImVec4(0.83f, 0.18f, 0.18f, 0.8f);
    s.Colors[ImGuiCol_ScrollbarGrabActive] = ImVec4(0.83f, 0.18f, 0.18f, 1);
    s.Colors[ImGuiCol_SliderGrab] = ImVec4(0.83f, 0.18f, 0.18f, 1);
    s.Colors[ImGuiCol_SliderGrabActive] = ImVec4(0.63f, 0.11f, 0.11f, 1);
    s.Colors[ImGuiCol_CheckMark] = ImVec4(0.83f, 0.18f, 0.18f, 1);
    s.PopupBorderSize = 1;
    set_theme(g_start_dark);   // (window, popups, text, fields, scroll bars, borders)
}
ImFont* add_font(const unsigned char* data, unsigned size) {
    ImFontConfig c;
    c.FontDataOwnedByAtlas = false;
    return ImGui::GetIO().Fonts->AddFontFromMemoryTTF((void*)data, (int)size, 18.0f, &c);
}

// F1CE_CM_MOUSE (tests, with F1CE_CM_SHOT and F1CE_CM_SHOT_AFTER): mouse drags given to ImGui as if made by hand
// (posted window messages do not do: SDL drops them, the real mouse being elsewhere), "x0,y0,x1,y1[,r]" in window
// pixels, ';' between drags (r: the right button; a drag to the same point is a click; "=text": typed over
// what the field in use has); from the 120th frame
void test_mouse() {
    static const char* spec = SDL_getenv("F1CE_CM_MOUSE");
    static std::vector<std::array<int, 5>> drags;
    static std::vector<std::string> typed;
    static int frame = 0;
    if (!spec || !*spec || (SDL_getenv("F1CE_CM_3D") && !model_viewer_open())) return;   // (3D viewer tests: from its opening)
    if (frame == 0)
        for (const char* p = spec; *p;) {
            std::array<int, 5> d{0, 0, 0, 0, 0};
            char r = 0;
            const char* semi = strchr(p, ';');
            const std::string text = *p != '=' ? "" : semi ? std::string(p + 1, semi) : std::string(p + 1);
            const int n = sscanf(p, "%d,%d,%d,%d,%c", &d[0], &d[1], &d[2], &d[3], &r);
            if (n < 4 && *p != '=') break;
            d[4] = r == 'r';
            drags.push_back(d);
            typed.push_back(text);
            if (!semi) break;
            p = semi + 1;
        }
    const int at = frame++ - 120;
    if (at < 0) return;
    const int k = at / 24, step = at % 24;   // each drag: move, press, 12 moves, release, a pause
    if (k >= (int)drags.size()) return;
    const auto& d = drags[k];
    ImGuiIO& io = ImGui::GetIO();
    if (const std::string& text = typed[(size_t)k]; !text.empty()) {   // Ctrl+A, then the text
        if (step == 0) io.AddKeyEvent(ImGuiMod_Ctrl, true), io.AddKeyEvent(ImGuiKey_A, true);
        else if (step == 2) io.AddKeyEvent(ImGuiKey_A, false), io.AddKeyEvent(ImGuiMod_Ctrl, false);
        else if (step >= 4 && step - 4 < (int)text.size()) io.AddInputCharacter((unsigned char)text[(size_t)step - 4]);
        return;
    }
    const int btn = d[4] ? ImGuiMouseButton_Right : ImGuiMouseButton_Left;
    if (step == 0) io.AddMousePosEvent((float)d[0], (float)d[1]);
    else if (step == 2) io.AddMouseButtonEvent(btn, true);
    else if (step >= 3 && step <= 14) io.AddMousePosEvent(d[0] + (d[2] - d[0]) * (step - 2) / 12.0f, d[1] + (d[3] - d[1]) * (step - 2) / 12.0f);
    else if (step == 16) io.AddMouseButtonEvent(btn, false);
}

// F1CE_CM_FRAMES=<file> (tests): the work of a frame (ms, all of it but the wait for the screen), the last 20
void frame_time(Uint64 t0) {
    static const char* out = SDL_getenv("F1CE_CM_FRAMES");
    static std::vector<double> ms;
    if (!out) return;
    SDL_FlushRenderer(g_renderer);
    ms.push_back((SDL_GetTicksNS() - t0) / 1e6);
    if (ms.size() % 20) return;
    std::vector<double> l(ms.end() - 20, ms.end());
    std::sort(l.begin(), l.end());
    char t[96];
    snprintf(t, sizeof(t), "frames %zu: median %.2f ms, max %.2f ms\n", ms.size(), l[10], l.back());
    write_file(out, t);
}

// F1CE_CM_SHOT: the window as a PNG once everything is in, then quit
void maybe_shot() {
    static const char* shot = SDL_getenv("F1CE_CM_SHOT");
    static int calm = 0;
    if (!shot || !*shot) return;
    const bool busy = A.loading || images::busy() || backend::busy_requests() || A.season.rims_loading;
    calm = busy ? 0 : calm + 1;
    if (calm < 20) return;
    // F1CE_CM_SHOT_AFTER=<ms>: that much later (tests that post mouse messages to the window meanwhile)
    static const char* after = SDL_getenv("F1CE_CM_SHOT_AFTER");
    static Uint64 calm_at = 0;
    if (!calm_at) calm_at = SDL_GetTicks();
    if (after && SDL_GetTicks() - calm_at < (Uint64)atoi(after)) return;
    if (SDL_getenv("F1CE_CM_SAVE")) {   // (tests: the files a Save writes, compared with season_pack.py's)
        A.dirty = true;
        save();
    }
    if (SDL_Surface* s = SDL_RenderReadPixels(g_renderer, nullptr)) {
        SDL_SavePNG(s, shot);
        SDL_DestroySurface(s);
    }
    g_quit_asked = true;
    g_quit = true;
}
}  // namespace

int run(int argc, char** argv) {
    const char* base = SDL_GetBasePath();
    A.exe_dir = base ? base : ".";
    while (!A.exe_dir.empty() && (A.exe_dir.back() == '/' || A.exe_dir.back() == '\\')) A.exe_dir.pop_back();
    {
        char* pref = SDL_GetPrefPath("F1CE", "content_manager");
        std::string d = pref ? pref : A.exe_dir;
        SDL_free(pref);
        // the Python Content Manager's settings file: %APPDATA%/F1CE/content_manager.ini
        A.user_cfg = join(parent(d.substr(0, d.find_last_not_of("/\\") + 1)), "content_manager.ini");
    }
    g_user.load(A.user_cfg);
    g_zoom = std::clamp(atof(g_user.get("window", "zoom", "1").c_str()), 0.6, 2.0);
    A.models = g_user.get_int("settings", "models", 0) != 0;
    std::string ld = argc > 1 ? argv[1] : "";
    if (ld.empty()) {
        // (recompdata: installed by RecompLauncher, the launcher's folder of MODS and f1ce_launcher.ini is that one)
        if (is_dir(join(A.exe_dir, "recompdata"))) ld = join(A.exe_dir, "recompdata");
        else if (is_dir(join(A.exe_dir, "MODS")) || exists(join(A.exe_dir, "f1ce_launcher.ini"))) ld = A.exe_dir;
        else if (const std::string last = g_user.get("paths", "launcher", ""); is_dir(last)) ld = last;
        else ld = A.exe_dir;
    }
    {   // the theme picked here (Dark / Light, top right), else the launcher's (General > Theme)
        std::string theme = g_user.get("window", "theme", "");
        if (theme.empty()) {
            Ini li;
            li.load(join(ld, "f1ce_launcher.ini"));
            theme = li.get("options", "theme", "");
        }
        g_start_dark = theme == "dark";
    }

#ifdef _WIN32
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON, "101");
    SDL_SetHint(SDL_HINT_WINDOWS_INTRESOURCE_ICON_SMALL, "101");
#endif
    if (!SDL_Init(SDL_INIT_VIDEO)) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "F1 CE Content Manager", SDL_GetError(), nullptr);
        return 1;
    }
    const SDL_DisplayID disp = SDL_GetPrimaryDisplay();
    float scale = SDL_GetDisplayContentScale(disp);
    if (scale <= 0) scale = 1;
    SDL_Rect usable{0, 0, 1440, 900};
    SDL_GetDisplayUsableBounds(disp, &usable);
    const int ww = std::min((int)(1440 * scale), (int)(usable.w * 0.94f)), wh = std::min((int)(900 * scale), (int)(usable.h * 0.92f));
    const bool hidden = SDL_getenv("F1CE_CM_SHOT") && SDL_getenv("F1CE_HIDDEN");
    g_window = SDL_CreateWindow("F1 CE Content Manager", ww, wh, SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIDDEN | SDL_WINDOW_HIGH_PIXEL_DENSITY);
    SDL_SetWindowMinimumSize(g_window, (int)(960 * scale * 0.8f), (int)(600 * scale * 0.8f));
    g_renderer = g_window ? SDL_CreateRenderer(g_window, nullptr) : nullptr;
    if (!g_window || !g_renderer) {
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "F1 CE Content Manager", SDL_GetError(), nullptr);
        return 1;
    }
    SDL_SetRenderVSync(g_renderer, 1);
    g_wake = SDL_RegisterEvents(1);

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    F.black = add_font(font_black_italic, font_black_italic_size);
    F.xbold = add_font(font_extrabold_italic, font_extrabold_italic_size);
    F.semi = add_font(font_semibold_italic, font_semibold_italic_size);
    F.medium = add_font(font_medium, font_medium_size);
    io.FontDefault = F.medium;
    style();
    ImGui_ImplSDL3_InitForSDLRenderer(g_window, g_renderer);
    ImGui_ImplSDLRenderer3_Init(g_renderer);
    init_look(g_renderer);
    images::init(g_renderer, g_wake);
    backend::init(A.exe_dir, g_wake);
    if (backend::tools_dir().empty()) log("cm_tools/ (cm_backend.py, season_pack.py) not found next to the program");

    load_launcher_dir(ld);
    log("F1 CE Content Manager v" F1CE_VERSION_SHORT ": " + A.launcher_dir);
    // a pack to open (argument, else the last one), a section and a row (tests and shortcuts)
    {
        const std::string want = argc > 2 ? argv[2] : g_user.get("paths", "last_pack", "");
        for (int i = 0; i < (int)A.packs.size() && !want.empty(); i++)
            if (A.packs[i].name == want) {
                open_pack(i, true);
                break;
            }
        if (argc > 3)
            for (int s = 0; s < SECTIONS; s++)
                if (lower(section_name(s)) == lower(argv[3]) || lower(section_name(s)).rfind(lower(argv[3]), 0) == 0) A.section = s;
        if (argc > 4) A.sel[A.section] = argv[4];
    }

    int idle = 0;
    bool shown = false;
    auto handle = [](const SDL_Event& e) {
        ImGui_ImplSDL3_ProcessEvent(&e);
        switch (e.type) {
            case SDL_EVENT_QUIT: g_quit_asked = true; break;
            case SDL_EVENT_WINDOW_CLOSE_REQUESTED: g_quit_asked = true; break;
            case SDL_EVENT_DROP_BEGIN: g_dragging = true; break;
            case SDL_EVENT_DROP_POSITION: g_drag_pos = ImVec2(e.drop.x, e.drop.y); break;
            case SDL_EVENT_DROP_FILE:
                if (e.drop.data) g_drops.push_back({e.drop.data, ImVec2(e.drop.x, e.drop.y)});
                break;
            case SDL_EVENT_DROP_COMPLETE: g_dragging = false; g_drag_pos = ImVec2(-1, -1); break;
            default: break;
        }
    };
    while (!g_quit) {
        SDL_Event e;
        bool any = false;
        // idle: wait for input (a few frames after the last one: ImGui settles hover), unless something is moving
        const bool live = A.task || A.loading || images::busy() || backend::busy_requests() || !g_toasts.empty() ||
                          g_dragging || engine_editor_playing() || model_viewer_settling() || (bool)SDL_getenv("F1CE_CM_SHOT");
        if (idle > 3 && !live && SDL_WaitEventTimeout(&e, 500)) {
            handle(e);
            any = true;
        }
        while (SDL_PollEvent(&e)) {
            handle(e);
            any = true;
        }
        idle = any ? 0 : idle + 1;
        if (g_quit_asked && !g_quit) {   // unsaved edits, a task half done: ask first
            g_quit_asked = false;
            if (A.task) {
                confirm("Quit", "Still working (see the bar at the bottom). Quitting now stops the task and leaves it half done.",
                        "Quit anyway", [] { backend::cancel_task(); g_quit = true; });
            } else if (A.dirty) {
                Dialog d;
                d.title = "Unsaved changes";
                d.text = "Save the changes to " + pack()->name + " before quitting?";
                d.buttons = {"Save", "Quit without saving", "Cancel"};
                d.done = [](int b, const std::string&, bool) {
                    if (b == 2) return;
                    if (b == 0 && !save()) return;
                    g_quit = true;
                };
                dialog(std::move(d));
            } else if (livery_unsaved()) {
                confirm("Quit", "The livery editor's last edits are not in the helmet yet (Save helmet). The layers are kept: "
                                "they can be saved next time.", "Quit anyway", [] { g_quit = true; });
            } else {
                g_quit = true;
            }
        }
        if (g_quit) break;
        const Uint64 t0 = SDL_GetTicksNS();
        backend::poll();
        images::frame();
        {
            std::vector<std::pair<std::function<void(const std::string&)>, std::string>> answers;
            {
                std::lock_guard l(g_cb_m);
                answers.swap(g_answers);
            }
            for (auto& [f, v] : answers) f(v);
        }
        for (const auto& [path, at] : g_drops)   // over the drop targets of the last frame
            for (const DropTarget& t : g_targets_last)
                if (at.x >= t.a.x && at.x < t.b.x && at.y >= t.a.y && at.y < t.b.y) {
                    t.done(path);
                    break;
                }
        g_drops.clear();
        g_targets.clear();
        S = SDL_GetWindowDisplayScale(g_window) * g_zoom;
        if (S <= 0) S = g_zoom;
        ImGui_ImplSDLRenderer3_NewFrame();
        ImGui_ImplSDL3_NewFrame();
        test_mouse();
        ImGui::NewFrame();
        frame();
        ImGui::Render();
        g_targets_last.swap(g_targets);
        const ImVec4 bg = ImGui::ColorConvertU32ToFloat4(BODY);
        SDL_SetRenderDrawColorFloat(g_renderer, bg.x, bg.y, bg.z, 1);
        SDL_RenderClear(g_renderer);
        ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), g_renderer);
        frame_time(t0);
        maybe_shot();
        SDL_RenderPresent(g_renderer);
        if (!shown) {
            if (g_user.get_int("window", "maximized", 0)) SDL_MaximizeWindow(g_window);
            if (!hidden) SDL_ShowWindow(g_window);
            shown = true;
        }
    }
    g_user.set("window", "zoom", std::to_string(g_zoom).substr(0, 4));
    g_user.set("window", "maximized", (SDL_GetWindowFlags(g_window) & SDL_WINDOW_MAXIMIZED) ? "1" : "0");
    g_user.save(A.user_cfg);
    engine_editor_quit();
    backend::shutdown();
    images::shutdown();
    ImGui_ImplSDLRenderer3_Shutdown();
    ImGui_ImplSDL3_Shutdown();
    ImGui::DestroyContext();
    SDL_DestroyRenderer(g_renderer);
    SDL_DestroyWindow(g_window);
    SDL_Quit();
    return 0;
}
}  // namespace cm

int main(int argc, char** argv) { return cm::run(argc, argv); }
