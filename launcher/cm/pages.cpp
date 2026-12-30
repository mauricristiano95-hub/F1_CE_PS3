// The Content Manager's sections: a list of the season's rows on the left (filter, Up / Down, Alt+Up / Down moves a
// row), the selected row on the right: its fields (an edit goes into the data at once; a value that is not valid
// stays red and is not taken) and its pictures. Texts and rules as the Python Content Manager's.
#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <set>

#include "../ini.h"
#include "backend.h"
#include "cm.h"
#include "fs.h"
#include "images.h"
#include "mtl.h"
#include "pages.h"

namespace cm {
namespace {
using Fields = std::vector<std::pair<const char*, const char*>>;
const Fields DRIVER_FIELDS = {
    {"first_name", "First name"}, {"last_name", "Last name"}, {"short_name", "Short name"}, {"display_name", "Display name"},
    {"abbreviation", "Abbreviation"}, {"car_number", "Car number"}, {"nationality", "Nationality"},
    {"helmet_model", "Helmet shape (0-2)"}, {"helmet_vent", "Helmet vent (0-5, -1 none)"},
    {"rating1", "Braking point, room in traffic (1)"}, {"rating2", "Corner speed (2)"},
    {"rating3", "Room in traffic, racing line (3)"},
    {"rating4", "Braking point, corner speed, racing line, corner reaction (4)"}, {"rating5", "Braking power (5)"},
    {"rating6", "Braking power, corner reaction (6)"}, {"position_best", "Expected position: best"},
    {"position_typical", "Expected position: typical"}, {"position_worst", "Expected position: worst"},
    {"grid_pace", "Quick Race grid pace (0-100, 50 = neutral)"}};
// the driver profile in the menus (texts: "1 (x 8)" = best result 1st, reached 8 times, "-" = none)
const Fields DRIVER_STATS = {
    {"birth_date", "Birth date (dd/mm/yyyy)"}, {"birth_place", "Birth place"}, {"height_m", "Height (m)"}, {"debut", "Debut (year)"},
    {"first_win", "First win (year, - none)"}, {"titles", "World titles"}, {"races", "Races"}, {"points", "Career points"},
    {"best_grid", "Best grid: 1 (x 9) = 9 poles"}, {"best_finish", "Best finish: 1 (x 8) = 8 wins"}};
const Fields TEAM_FIELDS = {{"name", "Name"}, {"full_name", "Full name"}, {"name_with_engine", "Name with engine"},
                            {"driver1", "Driver 1"}, {"driver2", "Driver 2"}, {"nationality", "Nationality"}, {"base", "Base"},
                            {"grid_group", "Quick Race grid group (1 = front)"}};
const char* const PERF_FIELDS[][3] = {{"aero", "drag", "Drag"}, {"aero", "downforce", "Downforce"},
                                      {"engine", "peak_torque_nm", "Peak torque (Nm)"}, {"engine", "rev_limit_rad_s", "Max RPM"},
                                      {"engine", "failure_rates", "Failure rates"}, {"gearbox", "ratios", "Gear ratios"}};
// DATABASE/driver_positions.json (season_pack.py DRIVER_POSITIONS)
const Fields DRIVER_POS_FIELDS = {{"forward", "Forward (cm)"}, {"up", "Up (cm)"}, {"side", "To the left (cm)"},
                                  {"recline", "Recline (degrees, + = head back)"}};
const std::map<std::string, std::string> EXTRA_DRIVERS = {{"playerdriver", "Player"}, {"scdriver", "Safety car"}, {"ghostdriver", "Ghost car"}};
const char* USED_LEGEND =
    "Where the game uses each picture: \"in game\" = the car in races and time trials; \"garage\" = the car in the menus "
    "(driver select garage). The garage car shows the race car's base paint and has its own copy of the sponsor decals "
    "(Build updates both); LOD = low-detail versions for distant cars. Specular / reflection map: where the paint shines "
    "(white = reflective, black = matte); the cars that had one reflectivity all over get a white mask, which Build adds to "
    "the car once it is edited.";
const char* NAMES[SECTIONS] = {"TEAMS", "DRIVERS", "RIMS & TYRES", "STEERING WHEELS", "PIT CREWS & GARAGE",
                               "CLASSIC CARS", "EXTRA DRIVERS", "DRIVER PREVIEWS", "POINTS", "AUDIO", "TRACKS",
                               "CALENDAR", "PLAYER HELMETS", "LIVERY EDITOR"};

bool contains(const std::vector<std::string>& v, const std::string& s) { return std::find(v.begin(), v.end(), s) != v.end(); }

// ---------------------------------------------------------------- values as text (the Python Content Manager's fmt / parse_like)
std::string fmt(const Json* v) {
    if (!v) return {};
    switch (v->type) {
        case Json::ARR: {
            std::string s;
            for (size_t k = 0; k < v->a.size(); k++) s += (k ? ", " : "") + fmt(&v->a[k]);
            return s;
        }
        case Json::FLOAT: {
            char b[48];
            snprintf(b, sizeof(b), "%.6g", v->f);
            return b;
        }
        case Json::NUL: return {};
        default: return v->text();
    }
}
std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
bool to_double(const std::string& t, double& out) {
    if (t.empty()) return false;
    char* end = nullptr;
    out = strtod(t.c_str(), &end);
    return end && *end == 0 && std::isfinite(out);
}
// the edited text as the type of the old value; false when it is not one
bool parse_like(const std::string& text, const Json* old, Json& out) {
    const std::string t = trim(text);
    if (old && old->type == Json::ARR) {
        out = Json::array();
        std::string s = t;
        for (char& c : s)
            if (c == ',') c = ' ';
        size_t k = 0;
        while (k < s.size()) {
            while (k < s.size() && s[k] == ' ') k++;
            size_t e = s.find(' ', k);
            if (e == std::string::npos) e = s.size();
            if (e > k) {
                double d;
                if (!to_double(s.substr(k, e - k), d)) return false;
                out.a.push_back(Json::number(d));
            }
            k = e;
        }
        return true;
    }
    if (old && old->type == Json::BOOL) {
        const std::string l = lower(t);
        out = Json::boolean(l == "1" || l == "true" || l == "yes");
        return true;
    }
    if (old && (old->type == Json::INT || old->type == Json::FLOAT)) {
        double d;
        if (!to_double(t, d)) return false;
        out = old->type == Json::INT ? Json::integer((int64_t)d) : Json::number(d);
        return true;
    }
    out = Json::string(t);
    return true;
}

// ---------------------------------------------------------------- fields
struct FieldState { std::string buf, label; bool init = false, invalid = false; };
std::unordered_map<std::string, FieldState> g_fields;   // "<section>|<row id>|<field>"
bool g_scroll_list = false;

using Getter = std::function<const Json*()>;
using Putter = std::function<void(Json)>;

void edit_field(Grid& g, const std::string& key, const std::string& label, const Getter& get, const Putter& put) {
    grid_cell(g);
    FieldState& st = g_fields[key];
    if (!st.init) {
        st.buf = fmt(get());
        st.label = label;
        st.init = true;
    }
    if (field_text(("##" + key).c_str(), label, st.buf, st.invalid, "Not a valid value for this field")) {
        const Json* old = get();
        if ((!old || old->is_null()) && trim(st.buf).empty()) {
            st.invalid = false;
            return;
        }
        Json nv;
        st.invalid = !parse_like(st.buf, old, nv);
        if (!st.invalid && fmt(&nv) != fmt(old)) {
            put(std::move(nv));
            mark_dirty();
        }
    }
}
void record_field(Grid& g, const std::string& prefix, Json& rec, const char* key, const char* label) {
    edit_field(g, prefix + key, label, [&rec, key] { return (const Json*)rec.get(key); },
               [&rec, key](Json v) { rec[key] = std::move(v); });
}

std::vector<std::string> country_ids() {
    std::vector<std::string> v;
    if (const Json* c = A.season.ents.get("countries"))
        for (const Json& r : c->a) v.push_back(r.str("id"));
    std::sort(v.begin(), v.end());
    return v;
}
void nationality_field(Grid& g, Json& rec) {
    grid_cell(g);
    const std::vector<std::string> ids = country_ids();
    const std::string cur = rec.str("nationality");
    int sel = (int)(std::find(ids.begin(), ids.end(), cur) - ids.begin());
    if (sel >= (int)ids.size()) sel = -1;
    if (field_combo("##nat", "Nationality", ids, sel, cur) && sel >= 0 && ids[sel] != cur) {
        rec["nationality"] = Json::string(ids[sel]);
        mark_dirty();
    }
}

std::string driver_label(const Json& d) {
    std::string n = d.str("last_name");
    if (n.empty()) n = d.str("display_name");
    return n + " (" + d.str("id") + ")";
}

// another driver chosen for a seat: the driver who had it takes the chosen one's seat (one seat each)
void change_seat(Json& t, const std::string& key, const std::string& now) {
    const std::string old = t.str(key);
    t[key] = Json::string(now);
    for (auto& [other, k] : seats(A.season.race_teams))
        if (other->str(k) == now && !(other == &t && k == key)) {
            (*other)[k] = Json::string(old);
            const Json* a = find_row("drivers", now);
            const Json* b = find_row("drivers", old);
            log((a ? driver_label(*a) : now) + ": " + team_name(t) + "; " + (b ? driver_label(*b) : old) + ": " + team_name(*other));
        }
    forms_reset();
    mark_dirty();
}
void seat_field(Grid& g, Json& t, const char* key, const char* label) {
    grid_cell(g);
    std::vector<std::string> ids, names;
    for (const Json* d : rows_of(DRIVERS)) {
        ids.push_back(d->str("id"));
        names.push_back(driver_label(*d));
    }
    const std::string cur = t.str(key);
    int sel = (int)(std::find(ids.begin(), ids.end(), cur) - ids.begin());
    if (sel >= (int)ids.size()) sel = -1;
    if (field_combo(key, label, names, sel, sel < 0 ? cur : std::string()) && sel >= 0 && ids[sel] != cur) change_seat(t, key, ids[sel]);
}

}  // namespace

// ---------------------------------------------------------------- layout pieces (pages.h)
void detail_header(const std::string& title, const std::string& sub, const std::string& badge) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float w = ImGui::GetContentRegionAvail().x;
    float x = p.x;
    if (!badge.empty()) {
        const float bw = std::max(46 * S, text_w(F.black, 26, badge) + 20 * S), sl = 9 * S;
        const ImVec2 q[4] = {ImVec2(x + sl, p.y + 4 * S), ImVec2(x + bw, p.y + 4 * S), ImVec2(x + bw - sl, p.y + 44 * S), ImVec2(x, p.y + 44 * S)};
        dl->AddConvexPolyFilled(q, 4, RED);
        text(dl, F.black, 26, ImVec2(x + (bw - text_w(F.black, 26, badge)) / 2, p.y + 7 * S), WHITE, badge);
        x += bw + 14 * S;
    }
    text(dl, F.black, 36, ImVec2(x, p.y - 2 * S), INK, upper(title));
    float h = 50 * S;
    if (!sub.empty()) {
        const float sh = text_h(F.medium, 14, sub, w);
        text(dl, F.medium, 14, ImVec2(p.x, p.y + 52 * S), HELP, sub, w);
        h += sh + 8 * S;
    }
    ImGui::Dummy(ImVec2(w, h));
}

// the list on the left: the filter, the rows, buttons under them; returns the selected row
int left_list(int s, const std::vector<ListRow>& all, const std::vector<std::string>& ids, float x0, float y0, float x1, float y1,
              const std::function<void()>& buttons, const char* help) {
    ImGui::SetCursorScreenPos(ImVec2(x0, y0));
    ImGui::BeginChild("left", ImVec2(x1 - x0, y1 - y0), ImGuiChildFlags_None, ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar);
    input_text("##filter", A.filter, x1 - x0, "Filter   (Ctrl+F)");
    ImGui::Dummy(ImVec2(0, 4 * S));
    std::vector<ListRow> rows;
    std::vector<int> index;
    const std::string f = lower(A.filter);
    for (int i = 0; i < (int)all.size(); i++)
        if (f.empty() || lower(all[i].text + " " + all[i].sub + " " + all[i].badge).find(f) != std::string::npos) {
            rows.push_back(all[i]);
            index.push_back(i);
        }
    int sel = (int)(std::find(ids.begin(), ids.end(), A.sel[s]) - ids.begin());
    if (sel >= (int)ids.size() && !ids.empty()) {   // nothing (or a row that is gone): the first
        sel = 0;
        A.sel[s] = ids[0];
    }
    const int shown_sel = (int)(std::find(index.begin(), index.end(), sel) - index.begin());
    // buttons and the note at the bottom
    float bottom_h = 0;
    if (buttons) bottom_h += 44 * S;
    if (help) bottom_h += text_h(F.medium, 13, help, x1 - x0) + 6 * S + 2 * ImGui::GetStyle().ItemSpacing.y;
    ImGui::BeginChild("rows", ImVec2(x1 - x0, std::max(60 * S, ImGui::GetContentRegionAvail().y - bottom_h)), ImGuiChildFlags_None,
                      ImGuiWindowFlags_NoBackground);
    const int c = list_rows("row", rows, shown_sel, g_scroll_list);
    g_scroll_list = false;
    ImGui::EndChild();
    if (c >= 0) A.sel[s] = ids[index[c]];
    if (buttons) {
        ImGui::Dummy(ImVec2(0, 6 * S));
        buttons();
    }
    if (help) {
        ImGui::Dummy(ImVec2(0, 4 * S));
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImVec2 p = ImGui::GetCursorScreenPos();
        text(dl, F.medium, 13, p, HELP, help, x1 - x0);
    }
    ImGui::EndChild();
    sel = (int)(std::find(ids.begin(), ids.end(), A.sel[s]) - ids.begin());
    return sel < (int)ids.size() ? sel : -1;
}

// the right part: a scrolled area with a margin
bool detail_begin(const char* id, float x0, float y0, float x1, float y1) {
    ImGui::SetCursorScreenPos(ImVec2(x0, y0));
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6 * S, 4 * S));
    const bool open = ImGui::BeginChild(id, ImVec2(x1 - x0, y1 - y0), ImGuiChildFlags_AlwaysUseWindowPadding, ImGuiWindowFlags_NoBackground);
    ImGui::PopStyleVar();
    static const char* scroll = SDL_getenv("F1CE_CM_SCROLL");   // (tests: the screenshot further down)
    if (scroll && ImGui::GetFrameCount() < 40) ImGui::SetScrollY((float)atof(scroll) * S);
    return open;
}
void detail_end() {
    ImGui::Dummy(ImVec2(0, 20 * S));
    ImGui::EndChild();
}
void empty_page(const std::string& t) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    text(dl, F.black, 20, ImVec2(p.x, p.y + 20 * S), GREY, upper(t), ImGui::GetContentRegionAvail().x);
    ImGui::Dummy(ImVec2(0, 60 * S));
}

namespace {
// the pack's "deleted parts" switch (pack.ini [build] remove_deleted_parts, read by season_pack.py build): parts
// deleted from an edited 3D model file are removed in the game (empty placeholders) instead of kept as they were
std::string g_delparts_pack;
bool g_delparts = false;
bool deleted_parts_removed() {
    if (pack() && g_delparts_pack != pack()->path) {
        Ini ini;
        ini.load(pack_path("pack.ini"));
        g_delparts = ini.get_int("build", "remove_deleted_parts", 0) != 0;
        g_delparts_pack = pack()->path;
    }
    return g_delparts;
}
void deleted_parts_button(Row& row) {
    const bool on = deleted_parts_removed();
    if (row("delparts", on ? "Deleted parts: removed" : "Deleted parts: kept", on ? Btn::PRIMARY : Btn::LIGHT,
            on ? "Parts deleted from an edited OBJ / glTF (bolts, details...) are removed in the game: each gets an empty "
                 "placeholder, so the model keeps its structure. Click to keep them as they were instead. Applies to every "
                 "3D model of this pack at the next Build."
               : "Parts deleted from an edited OBJ / glTF stay in the game as they were (only the parts in the file are "
                 "replaced). Click to remove them in the game instead (empty placeholders). Applies to every 3D model of "
                 "this pack at the next Build.")) {
        Ini ini;
        ini.load(pack_path("pack.ini"));
        ini.set("build", "remove_deleted_parts", on ? "0" : "1");
        if (ini.save(pack_path("pack.ini"))) {
            g_delparts = !on;
            log(std::string("deleted parts of edited 3D models: ") + (g_delparts ? "removed in the game" : "kept") + " (Build to apply)");
        } else {
            message("Deleted parts", "Could not write " + pack_path("pack.ini"));
        }
    }
}

// the pack's "car textures" switch (pack.ini [build] max_texture_size, read by season_pack.py build): car pictures are
// kept up to 2048x2048 (the most any picture of a pack can be) or halved down to 1024x1024 so a full grid of big
// liveries fits the game's graphics memory
std::string g_halftex_pack;
bool g_halftex = false;
bool car_textures_halved() {
    if (pack() && g_halftex_pack != pack()->path) {
        Ini ini;
        ini.load(pack_path("pack.ini"));
        const int limit = ini.get_int("build", "max_texture_size", 2048);
        g_halftex = limit > 0 && limit <= 1024;
        g_halftex_pack = pack()->path;
    }
    return g_halftex;
}
void car_textures_button(Row& row) {
    const bool on = car_textures_halved();
    if (row("halftex", on ? "Car textures: max 1024" : "Car textures: max 2048", on ? Btn::PRIMARY : Btn::LIGHT,
            on ? "Car pictures bigger than 1024x1024 are halved in the game at Build (the files in the pack stay as they "
                 "are), so a grid of big liveries fits the game's graphics memory. Click to keep them up to 2048x2048."
               : "Car pictures are used up to 2048x2048 (bigger ones are halved to 2048 at Build). If a race load hangs "
                 "or crashes with many big liveries, click to halve them to 1024x1024 in the game at Build (the files in "
                 "the pack stay as they are).")) {
        Ini ini;
        ini.load(pack_path("pack.ini"));
        ini.set("build", "max_texture_size", on ? "2048" : "1024");
        if (ini.save(pack_path("pack.ini"))) {
            g_halftex = !on;
            log(std::string("car textures: at most ") + (g_halftex ? "1024x1024" : "2048x2048") + " in the game (Build to apply)");
        } else {
            message("Car textures", "Could not write " + pack_path("pack.ini"));
        }
    }
}

// the 3D viewer, or the export of the model files the pack lacks (packs made without 3D models)
void view_3d(Model3D kind, const std::string& id) {
    std::string probe;
    std::vector<std::string> task;
    const char* what = "";
    if (kind == Model3D::CAR) probe = "CARS/" + id + "/model/" + id, task = {"carlods", pack()->path}, what = "the 3D car models";
    else if (kind == Model3D::TYRES) probe = "WHEELS/model/Wheels", task = {"wheelmodels", pack()->path}, what = "the 3D wheel models";
    else probe = "HELMETS/Helmet0/Helmet0", task = {"helmetmodels", pack()->path}, what = "the 3D helmet models";
    if (exists(pack_path(probe + ".glb")) || exists(pack_path(probe + ".obj"))) return open_model(kind, id);
    confirm("3D view", std::string("This pack has no ") + (what + 4) + " yet. Export them now (OBJ + glTF for Blender), then show them?",
            "Export", [kind, id, task] { run_task(task, [kind, id] { reload_pack(); open_model(kind, id); }); });
}

// lod1 / lod2 and the damage pieces of the car from its edited close-up model (season_pack.py genlods)
void generate_lods(const std::string& id) {
    confirm("Generate LODs",
            "Make the low-detail (far away) versions of " + id + " from its edited close-up model? Every part is reduced to 30% of its "
            "triangles (lod1) and again to 30% (lod2); parts and new materials are named <name>_LOD and their pictures are made 4 times "
            "smaller (livery/<picture>_LOD.png).\n\nAlso makes the pieces that break off in a crash (front wing, nose, rear wing) and the "
            "broken nose left on the car, from the same model.\n\nLOD and damage files made by hand are moved to model/old_lods.",
            "Generate", [id] { run_task({"genlods", pack()->path, id}, [] {
                reload_pack();
                log("LODs and damage pieces generated (Build to put them in the game)");
            }); });
}

// ---------------------------------------------------------------- order of rows
bool move_row(const char* section, const std::vector<std::string>& ids, const std::string& id, int step) {
    Json& rows = A.season.ents[section];
    std::vector<size_t> pos;
    for (size_t n = 0; n < rows.a.size(); n++)
        if (contains(ids, rows.a[n].str("id"))) pos.push_back(n);
    int i = -1;
    for (int k = 0; k < (int)pos.size(); k++)
        if (rows.a[pos[k]].str("id") == id) i = k;
    if (i < 0 || i + step < 0 || i + step >= (int)pos.size()) return false;
    std::swap(rows.a[pos[i]], rows.a[pos[i + step]]);
    mark_dirty();
    return true;
}
void number_drivers() {
    int n = 0;
    for (Json* d : rows_of(DRIVERS)) (*d)["order"] = Json::integer(n++);
}
void move(int s, int step) {
    if (s == TEAMS) move_row("teams", A.season.race_teams, A.sel[s], step);
    if (s == DRIVERS && move_row("drivers", A.season.race_drivers, A.sel[s], step)) number_drivers();
    g_scroll_list = true;
}
// the race drivers in the order of the teams: driver 1 and driver 2 of the first team, ...
void arrange_drivers() {
    std::vector<std::string> order;
    for (auto& [t, k] : seats(A.season.race_teams)) order.push_back(t->str(k));
    Json& drivers = A.season.ents["drivers"];
    std::vector<size_t> place;
    std::vector<Json> race;
    for (size_t n = 0; n < drivers.a.size(); n++)
        if (contains(A.season.race_drivers, drivers.a[n].str("id"))) {
            place.push_back(n);
            race.push_back(drivers.a[n]);
        }
    auto rank = [&](const Json& d) {
        const auto it = std::find(order.begin(), order.end(), d.str("id"));
        return (size_t)(it - order.begin());
    };
    std::stable_sort(race.begin(), race.end(), [&](const Json& a, const Json& b) { return rank(a) < rank(b); });
    for (size_t k = 0; k < place.size(); k++) drivers.a[place[k]] = std::move(race[k]);
    number_drivers();
    mark_dirty();
    log("drivers arranged in the order of the teams (Save and Build to apply)");
}

// ---------------------------------------------------------------- teams and classic cars
std::string role(const Json& roles, const std::string& k) {
    const Json* v = roles.get(k);
    return v && v->type == Json::STR && !v->s.empty() ? pack_path(v->s) : std::string();
}

void open_sub(const Json& t, const std::string& sub) {
    const std::string id = t.str("id"), folder = pack_path("CARS/" + id + "/" + sub);
    // the 2006 cars (models <Team>06) have lod1 / lod2; the classics only the close-up model
    bool lods = false;
    if (sub == "model" && !contains(A.season.classic_models, id)) {
        lods = true;
        for (const std::string& f : list_files(folder))
            if (f.rfind(id + "_lod1.", 0) == 0) lods = false;
    }
    if (lods) {
        confirm("3D models", std::string(is_dir(folder) ? "This pack has only the close-up (lod0) car models." : "This pack has no 3D models of this car yet.") +
                    " Export the missing ones now (lod1 / lod2: the cars seen from further away), for every team?",
                "Export", [folder] { run_task({"carlods", pack()->path}, [folder] { if (is_dir(folder)) open_in_shell(folder); }); });
    } else if (is_dir(folder)) {
        open_in_shell(folder);
    } else {
        toast("No " + sub + " folder for this car");
    }
}

void team_cards(const Json& t) {
    const std::string id = t.str("id");
    static const Json none = Json::object();
    const Json* rp = A.season.roles.get(id);
    const Json& roles = rp ? *rp : none;
    auto has = [&](const std::string& k) { const Json* v = roles.get(k); return v && v->type == Json::STR && !v->s.empty(); };
    card_grid_begin(250);
    card({"Base paint", role(roles, "paint"), ""});
    card({"Sponsor decals", role(roles, "decals"), has("decals") ? "no specular map of its own: shines as the paint under it" : "one-layer livery: no decal sheet"});
    auto spec = [&](const char* title, const std::string& key) {
        const std::string mask = role(roles, key + "_mask");
        if (!mask.empty() && seen(mask) && !has(key))
            card({title, mask, "white = reflective (as the original car), black = matte; once edited, Build gives the livery this reflection map"});
        else if (!mask.empty() && seen(mask))
            card({title, mask, "white = reflective; Build puts it into the alpha of " + file_name(roles.str(key))});
        else if (has(key))
            card({title, role(roles, key), has(key + "_mask") ? "reflection mask in the alpha channel" : "specular intensity (greyscale)"});
        else if (A.season.specular_maps || roles.has(key))
            card({title, "", "none: the car has the same shine all over", false});
        else
            card({title, "", "Build once to add the specular maps to this older pack", false});
    };
    spec("Specular / reflection map", "specular");
    card({"Team logo (menus)", pack_path("CARS/" + id + "/ui/TeamLogo_Big.png"), ""});
    const bool same = has("paint_lod") && roles.str("paint_lod") == roles.str("paint");
    card({"LOD base paint", role(roles, "paint_lod"), same ? "the same file as the base paint" : ""});
    card({"LOD sponsor decals", role(roles, "decals_lod"), ""});
    spec("LOD specular / reflection map", "specular_lod");
    std::string overalls;
    for (const std::string& f : list_files(pack_path("CARS/" + id + "/driver")))
        if (f.rfind("InCarOveralls", 0) == 0 && lower(f).size() > 4 && lower(f).substr(f.size() - 4) == ".png") {
            overalls = pack_path("CARS/" + id + "/driver/" + f);
            break;
        }
    card({"Driver overalls (in the car)", overalls, ""});
    card_grid_end();
}

// the materials of the car's OBJ model files that the cards above do not show (made in Blender, e.g. a car built
// from scratch): each one's colour picture beside its specular map, found as Build finds them (mtl.h)
void material_cards(const Json& t) {
    const std::string id = t.str("id");
    std::vector<MtlMat> mats;
    std::set<std::string> seen;
    // (not the car's own materials of an exported file: their pictures are the export's <file>_textures/ copies)
    auto exported = [](const std::string& p) { return pack_rel(p).find("_textures/") != std::string::npos; };
    for (const char* sfx : {"", "_lod1", "_lod2"})
        for (const MtlMat& m : mtl_materials(pack_path("CARS/" + id + "/model/" + id + sfx + ".obj")))
            if (!m.base.empty() && !file_info(m.base) && !exported(m.base) && seen.insert(lower(m.base)).second) mats.push_back(m);
    if (mats.empty()) return;
    ImGui::Dummy(ImVec2(0, 6 * S));
    group_title("Model materials",
                "The materials of the edited OBJ (its .mtl) with a picture of their own: Build makes each one a material of the car "
                "(race and garage models), shining and reflecting like the car's paint. Colour = map_Kd; specular = map_Ks or "
                "<picture>_s.png beside the picture (greyscale, white = most shine; it also says where the scene is reflected, "
                "unless a <picture>_reflection.png mask is there: white = reflective).");
    card_grid_begin(250, 2);
    for (const MtlMat& m : mats) {
        const bool inside = !pack_rel(m.base).empty();
        card({m.name + "  ·  colour", m.base,
              inside ? "" : "outside the pack (" + m.base + "): copy it into livery/ as a PNG to edit it and to share the pack", inside});
        if (!m.spec.empty())
            card({m.name + "  ·  specular", m.spec, "", !pack_rel(m.spec).empty()});
        else if (!m.spec_new.empty() && inside)
            card({m.name + "  ·  specular", m.spec_new, "none yet: Build makes a flat one to paint (or drop a picture here)"});
        else
            card({m.name + "  ·  specular", "",
                  "flat shine (the .mtl's Ks); a PNG colour picture in the pack gets a specular map to paint", false});
    }
    card_grid_end();
}

// ---------------------------------------------------------------- the team's dot on the track maps
// CARS/<team>/ui/MapIcon.png (season_pack.py MAP_ICON_SHEET, Build pastes it into the game's sheet of dots): 16 x 16,
// drawn like the game's dots from three colours (a ring from radius 8 to 6, the fill to 3, a centre disc), or any
// picture dropped on it
constexpr int DOT = 16;

float dot_dist(float x, float y) { return std::sqrt((x - 8) * (x - 8) + (y - 8) * (y - 8)); }

Pixels draw_dot(const unsigned char c[3][3]) {
    Pixels p;
    p.w = p.h = DOT;
    p.px.assign(DOT * DOT * 4, 0);
    for (int y = 0; y < DOT; y++)
        for (int x = 0; x < DOT; x++) {
            int acc[3] = {0, 0, 0}, n = 0;   // 4 x 4 samples per pixel
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    const float d = dot_dist(x + (sx + 0.5f) / 4, y + (sy + 0.5f) / 4);
                    if (d > 8) continue;
                    const unsigned char* col = c[d > 6 ? 0 : d > 3 ? 1 : 2];
                    for (int k = 0; k < 3; k++) acc[k] += col[k];
                    n++;
                }
            unsigned char* o = &p.px[(y * DOT + x) * 4];
            for (int k = 0; k < 3; k++) o[k] = (unsigned char)(n ? (acc[k] + n / 2) / n : c[0][k]);   // (outside: the ring's)
            o[3] = (unsigned char)((n * 255 + 8) / 16);
        }
    return p;
}

// the ring / fill / centre colours of a dot picture: the mean of its opaque pixels in each band; false when it is
// not a 16 x 16 dot
bool dot_colours(const Pixels& p, unsigned char c[3][3]) {
    if (p.w != DOT || p.h != DOT) return false;
    const float band[3][2] = {{6.3f, 7.6f}, {3.6f, 5.4f}, {0, 2.4f}};
    for (int b = 0; b < 3; b++) {
        int acc[3] = {0, 0, 0}, n = 0;
        for (int y = 0; y < DOT; y++)
            for (int x = 0; x < DOT; x++) {
                const float d = dot_dist(x + 0.5f, y + 0.5f);
                const unsigned char* q = &p.px[(y * DOT + x) * 4];
                if (d < band[b][0] || d > band[b][1] || q[3] < 250) continue;
                for (int k = 0; k < 3; k++) acc[k] += q[k];
                n++;
            }
        if (!n) return false;
        for (int k = 0; k < 3; k++) c[b][k] = (unsigned char)((acc[k] + n / 2) / n);
    }
    // the game's two-colour dots have a shade between fill and centre (ffae21 / ffac20): one colour
    bool near = true;
    for (int k = 0; k < 3; k++) near &= std::abs(c[1][k] - c[2][k]) <= 8;
    if (near) std::copy(c[1], c[1] + 3, c[2]);
    return true;
}

bool save_png(const std::string& path, const Pixels& p) {
    SDL_Surface* s = SDL_CreateSurfaceFrom(p.w, p.h, SDL_PIXELFORMAT_RGBA32, (void*)p.px.data(), p.w * 4);
    const bool ok = s && SDL_SavePNG(s, path.c_str());
    SDL_DestroySurface(s);
    return ok;
}

struct DotEdit {
    std::string path;
    std::shared_ptr<const Pixels> src;   // the picture the colours were read from
    unsigned char c[3][3] = {{40, 40, 40}, {255, 255, 255}, {255, 255, 255}};
    bool touched = false;                // colours picked, not saved yet
};
DotEdit g_dot;

void map_dot(const Json& t) {
    const std::string path = pack_path("CARS/" + t.str("id") + "/ui/MapIcon.png");
    ImGui::Dummy(ImVec2(0, 6 * S));
    group_title("Track map dot", "The team's dot on the track maps (race HUD; the player's car always has the green one): pick "
                                 "its ring, fill and centre colours (fill and centre alike = a two-colour dot), or drop a "
                                 "16 x 16 PNG of your own on it. Build pastes it into the game's sheet of dots.");
    if (!exists(path)) {
        note("This pack has no track map dots yet: they are added when it is opened with the game folder set, or by its next Build.");
        return;
    }
    const std::shared_ptr<const Pixels> px = images::pixels(path);
    if (g_dot.path != path || (px != g_dot.src && !g_dot.touched)) {
        g_dot = DotEdit{path, px};
        if (px) dot_colours(*px, g_dot.c);   // (a picture of another kind keeps the defaults until a colour is picked)
    }
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const ImVec2 p = ImGui::GetCursorScreenPos();
    const float cell = 7 * S, box = DOT * cell;
    // the dot, pixel by pixel: the picked colours while they are not saved, else the file
    checker(dl, p, ImVec2(p.x + box, p.y + box), 8 * S);
    const Pixels shown = g_dot.touched || !px ? draw_dot(g_dot.c) : *px;
    if (shown.w == DOT && shown.h == DOT)
        for (int y = 0; y < DOT; y++)
            for (int x = 0; x < DOT; x++) {
                const unsigned char* q = &shown.px[(y * DOT + x) * 4];
                if (q[3])
                    dl->AddRectFilled(ImVec2(p.x + x * cell, p.y + y * cell), ImVec2(p.x + (x + 1) * cell, p.y + (y + 1) * cell),
                                      IM_COL32(q[0], q[1], q[2], q[3]));
            }
    else
        text(dl, F.black, 13, ImVec2(p.x + 8 * S, p.y + box / 2 - 8 * S), HELP, "NOT 16 x 16");
    dl->AddRect(p, ImVec2(p.x + box, p.y + box), G(200), 0, 0, 1.0f * S);
    ImGui::SetCursorScreenPos(p);
    if (ImGui::InvisibleButton("dotpic", ImVec2(box, box))) open_viewer(path, "Track map dot");
    drop_target(p, ImVec2(p.x + box, p.y + box), [path](const std::string& src) {
        confirm("Replace picture", "Replace " + file_name(path) + " with " + file_name(src) + "?", "REPLACE",
                [path, src] { replace_picture(path, src); });
    });
    if (drop_hover(p, ImVec2(p.x + box, p.y + box))) dl->AddRect(p, ImVec2(p.x + box, p.y + box), RED, 0, 0, 3 * S);
    // the colours
    const float x0 = p.x + box + 22 * S, sw = 64 * S, sh = 30 * S, step = sw + 18 * S;
    const char* names[3] = {"RING", "FILL", "CENTRE"};
    const bool linked = std::equal(g_dot.c[1], g_dot.c[1] + 3, g_dot.c[2]);   // a two-colour dot stays one
    bool done = false;
    for (int b = 0; b < 3; b++) {
        const float x = x0 + b * step;
        text(dl, F.xbold, 11.5f, ImVec2(x + 2 * S, p.y + 1 * S), G(120), names[b]);
        ImGui::SetCursorScreenPos(ImVec2(x, p.y + 19 * S));
        done |= colour_edit(names[b], g_dot.c[b], sw, sh, [b, linked] {
            if (b == 1 && linked) std::copy(g_dot.c[1], g_dot.c[1] + 3, g_dot.c[2]);
            g_dot.touched = true;
        });
    }
    ImGui::SetCursorScreenPos(ImVec2(x0, p.y + 19 * S + sh + 14 * S));
    Row row;
    if (row("dotrep", "Replace", Btn::LIGHT, "A 16 x 16 PNG (transparent around the dot)")) ask_replace_picture(path);
    if (row("dotopen", "Open", Btn::LIGHT)) open_in_shell(path);
    if (done) {
        if (save_png(path, draw_dot(g_dot.c))) {
            images::forget(path);
            g_dot.touched = false;
            log(pack_rel(path) + ": new colours (Build to apply)");
            toast("Track map dot saved: Build to apply");
        } else {
            message("Track map dot", "Cannot write " + path + ": " + SDL_GetError());
        }
    }
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + box));
    ImGui::Dummy(ImVec2(0, 8 * S));
}

// ---------------------------------------------------------------- Max RPM: a car's limiter and its gears' shift points
constexpr double RPM = 9.549296585513721;   // rad/s -> rpm
Json* team_engine(const std::string& tid) {
    Json* teams = A.season.dyn.get("teams");
    Json* t = teams ? teams->get(tid) : nullptr;
    Json* e = t ? t->get("engine") : nullptr;
    const Json* limit = e ? e->get("rev_limit_rad_s") : nullptr;
    return limit && limit->is_num() && limit->num() > 0 ? e : nullptr;
}
// the revs at which the gears change; the first values of the full lists are no gear changes, those from 9000 "never".
// Packs from before 2026-11-29 have the shorter lists (tools/dynamics.py LEGACY_FIELDS)
void each_shift(Json& e, const std::function<void(Json&, bool up)>& f) {
    static const struct { const char* key; size_t from; bool up; } LISTS[] = {
        {"speeds_rad_s", 0, true}, {"speed_table_rad_s", 0, false}, {"upshift_rad_s", 1, true}, {"downshift_rad_s", 2, false}};
    for (const auto& l : LISTS)
        if (Json* v = e.get(l.key); v && v->type == Json::ARR)
            for (size_t i = l.from; i < v->a.size(); i++)
                if (v->a[i].is_num() && v->a[i].num() < 9000) f(v->a[i], l.up);
}
double last_upshift(Json& e) {
    double top = 0;
    each_shift(e, [&](Json& v, bool up) { if (up) top = std::max(top, v.num()); });
    return top;
}
// in the game's own data the last up-shift is at 96.9 to 100 % of the limiter
bool shifts_fit(Json& e) {
    const double top = last_upshift(e), limit = e.get("rev_limit_rad_s")->num();
    return top <= 0 || (top >= limit * 0.95 && top <= limit * 1.0001);
}
void scale_shifts(Json& e, double by) {
    each_shift(e, [by](Json& v, bool) { v = Json::number(v.num() * by); });
}
void match_shifts(Json& e) {   // as the 2006 cars: the last up-shift at 18,300 of 18,698
    scale_shifts(e, e.get("rev_limit_rad_s")->num() * 0.978742 / last_upshift(e));
}
void max_rpm_field(Grid& g, const std::string& key, const std::string& tid) {
    Json* e = team_engine(tid);
    if (!e) return;
    grid_cell(g);
    const double limit = e->get("rev_limit_rad_s")->num();
    const int now = (int)std::lround(limit * RPM);
    FieldState& st = g_fields[key];
    if (!st.init) st.buf = std::to_string(now), st.label = "Max RPM", st.init = true;
    if (!field_text(("##" + key).c_str(), "Max RPM", st.buf, st.invalid, "A whole number from 5000 to 25000")) return;
    const std::string t = trim(st.buf);
    const bool digits = !t.empty() && t.size() < 7 && std::all_of(t.begin(), t.end(), [](char c) { return c >= '0' && c <= '9'; });
    const int v = digits ? atoi(t.c_str()) : 0;
    st.invalid = v < MIN_RPM || v > MAX_RPM;
    if (st.invalid || v == now) return;
    const bool fit = shifts_fit(*e);
    (*e)["rev_limit_rad_s"] = Json::number(v / RPM);
    if (fit) scale_shifts(*e, v / RPM / limit);
    else match_shifts(*e);
    mark_dirty();
}
void shifts_note(const std::string& tid) {
    Json* e = team_engine(tid);
    if (!e || shifts_fit(*e)) return;
    const int top = (int)std::lround(last_upshift(*e) * RPM), max = (int)std::lround(e->get("rev_limit_rad_s")->num() * RPM);
    note("The gears do not fit Max RPM: automatic gears change up at " + std::to_string(top) + " rpm, " +
         (top > max ? "which the engine never reaches." : "well below the limiter at " + std::to_string(max) + ", and the engine sound is too high there."), RED);
    if (button("fitshifts", "Move the gear changes to Max RPM", Btn::DARK, 0, nullptr, true, "All of this car's up-shift and down-shift revs, in proportion")) {
        match_shifts(*e);
        mark_dirty();
    }
}

void team_detail(int s, Json& t) {
    const std::string id = t.str("id"), prefix = std::to_string(s) + "|" + id + "|";
    std::string sub = id;
    if (s == TEAMS) {
        for (const char* k : {"driver1", "driver2"}) {
            const Json* d = find_row("drivers", t.str(k));
            sub += std::string("   ·   ") + (d ? d->str("display_name", t.str(k)) : t.str(k));
        }
    } else {
        sub += "   ·   classic car: its order is fixed, its driver is in Extra Drivers";
    }
    detail_header(team_name(t), sub);
    group_title("Team");
    Grid g = grid_begin(3, 260);
    for (const auto& [key, label] : TEAM_FIELDS) {
        const std::string k = key;
        if (s == CLASSIC && (k == "driver1" || k == "driver2" || k == "grid_group")) continue;
        if (k == "driver1" || k == "driver2") seat_field(g, t, key, label);
        else if (k == "nationality") nationality_field(g, t);
        else record_field(g, prefix, t, key, label);
    }
    grid_end(g);
    group_title("Performance", "dynamics.bin values (the AI uses drag, engine and gears only)");
    Grid g2 = grid_begin(3, 260);
    const std::string tid = lower(id);
    for (const auto& f : PERF_FIELDS) {
        const std::string group = f[0], key = f[1];
        if (key == "rev_limit_rad_s") {
            max_rpm_field(g2, prefix + "perf." + group + "." + key, tid);
            continue;
        }
        edit_field(g2, prefix + "perf." + group + "." + key, f[2],
                   [tid, group, key]() -> const Json* {
                       const Json* teams = A.season.dyn.get("teams");
                       const Json* tt = teams ? teams->get(tid) : nullptr;
                       const Json* gg = tt ? tt->get(group) : nullptr;
                       return gg ? gg->get(key) : nullptr;
                   },
                   [tid, group, key](Json v) { A.season.dyn["teams"][tid][group][key] = std::move(v); });
    }
    grid_end(g2);
    note("Max RPM is the limiter: the revs of the gear changes move with it. The engine sounds the same at its new limit, unless Max RPM is "
         "changed in AUDIO > Engine editor too.");
    shifts_note(tid);
    if (const Json* game = A.season.driver_pos_game.get(id); game && A.season.driver_pos.type == Json::OBJ) {
        group_title("Driver in the car", "Where the driver sits in this car: body, arms, helmet and steering wheel move together (the "
                                         "cockpit camera stays where it is). For fitting the driver to a new car model. Save, then Build.");
        Grid g3 = grid_begin(4, 200);
        for (const auto& [key, label] : DRIVER_POS_FIELDS) {
            const std::string k = key;
            edit_field(g3, prefix + "drvpos." + k, label,
                       [id, k]() -> const Json* {
                           const Json* t = A.season.driver_pos.get(id);
                           return t ? t->get(k) : nullptr;
                       },
                       [id, k](Json v) { A.season.driver_pos[id][k] = std::move(v); });
        }
        grid_end(g3);
        std::string orig;
        bool moved = false;
        const Json* now = A.season.driver_pos.get(id);
        for (const auto& [key, label] : DRIVER_POS_FIELDS) {
            const Json *a = game->get(key), *b = now ? now->get(key) : nullptr;
            orig += std::string(orig.empty() ? "" : ",   ") + key + " " + fmt(a);
            moved |= !a || !b || std::fabs(a->num() - b->num()) >= 0.05;
        }
        Row r3;
        if (r3("drvpos_reset", "Game position", Btn::LIGHT, "Back to the game's position for this car", moved)) {
            A.season.driver_pos[id] = *game;
            forms_reset();
            mark_dirty();
        }
        ImGui::SameLine(0, 14 * S);
        note("The game's position: " + orig);
    }
    group_title("Livery and pictures", USED_LEGEND);
    Row row;
    if (row("livery", "Open livery folder")) open_sub(t, "livery");
    if (row("model", "Open 3D model folder", Btn::DARK, "OBJ + glTF of this car for Blender (edit and Build to import)")) open_sub(t, "model");
    if (row("view3d", "3D view", Btn::PRIMARY, "The car as this pack's model files and pictures make it (updates when a file changes)"))
        view_3d(Model3D::CAR, t.str("id"));
    if (s == TEAMS && row("genlods", "Generate LODs", Btn::LIGHT,
                          "Makes the car's low-detail models (lod1 / lod2, the car seen from further away) from its edited close-up "
                          "OBJ or glTF: fewer triangles, smaller pictures. Also makes the pieces that break off in a crash. "
                          "Run it again after changing the close-up model."))
        generate_lods(t.str("id"));
    deleted_parts_button(row);
    car_textures_button(row);
    ImGui::Dummy(ImVec2(0, 8 * S));
    team_cards(t);
    material_cards(t);
    if (s == TEAMS) map_dot(t);
}

// ---------------------------------------------------------------- drivers and extra drivers
void open_figure(int s, const Json& d, const std::string& sub) {
    const std::string folder = pack_path("DRIVERS/" + d.str("id") + "/" + sub);
    if (is_dir(folder)) open_in_shell(folder);
    else if (s == EXTRA) log(d.str("id") + ": no garage / podium figure");
    else
        confirm("Garage and podium figures",
                std::string("This pack has no garage / podium figures yet. Add them now (textures") + (sub == "model" ? " and 3D models" : "") +
                    ", every driver)?",
                "Add", [sub, folder] {
                    std::vector<std::string> args = {"figures", pack()->path};
                    if (sub == "model") args.push_back("--models");
                    run_task(args, [folder] {
                        reload_pack();
                        if (is_dir(folder)) open_in_shell(folder);
                    });
                });
}

void driver_detail(int s, Json& d) {
    const std::string id = d.str("id"), prefix = std::to_string(s) + "|" + id + "|";
    // where the driver is: the database id (the name Teams > Driver 1 / 2 use), the original name, the teams
    std::string orig = A.season.orig_drivers.str(id);
    std::vector<std::string> teams, cars;
    if (const Json* ts = A.season.ents.get("teams"))
        for (const Json& t : ts->a) {
            if (t.str("driver1") == id) teams.push_back(team_name(t) + " (Driver 1)"), cars.push_back(team_name(t));
            else if (t.str("driver2") == id) teams.push_back(team_name(t) + " (Driver 2)"), cars.push_back(team_name(t));
        }
    auto joined = [](const std::vector<std::string>& v, const char* none) {
        std::string s;
        for (const std::string& x : v)
            if (s.find(x) == std::string::npos) s += (s.empty() ? "" : ", ") + x;
        return s.empty() ? std::string(none) : s;
    };
    std::string sub;
    if (s == EXTRA)
        sub = "Database id: " + id + (orig.empty() ? "" : "   ·   originally " + orig + " in the game") + "\nDrives: " + joined(cars, "no car of its own");
    else
        sub = "Teams tab name: " + id + (orig.empty() ? "" : "   ·   originally " + orig + " in the game") + "\nIn the Teams tab: " +
              joined(teams, "no team") + "   (to move this driver, choose it as Driver 1 or Driver 2 of the new team: the two drivers swap seats)";
    std::string title = d.str("display_name");
    if (title.empty()) title = (d.str("first_name") + " " + d.str("last_name"));
    if (trim(title).empty()) title = id;
    detail_header(title, sub, s == DRIVERS ? fmt(d.get("car_number")) : std::string());
    group_title("Driver");
    Grid g = grid_begin(3, 260);
    for (const auto& [key, label] : DRIVER_FIELDS) {
        if (std::string(key) == "nationality") nationality_field(g, d);
        else record_field(g, prefix, d, key, label);
    }
    grid_end(g);
    group_title("Profile and career statistics", "The driver profile in the menus. Texts: \"1 (x 8)\" = best result 1st, reached 8 times; \"-\" = none.");
    Grid g2 = grid_begin(3, 220);
    for (const auto& [key, label] : DRIVER_STATS) record_field(g2, prefix, d, key, label);
    grid_end(g2);
    group_title("Pictures", "Garage and podium figures: face, hair, cap, eyes, teeth and overalls (PNG); the 3D figures are a reference for "
                            "painting (not imported).");
    Row row;
    if (row("fig", "Open figure folder")) open_figure(s, d, "figure");
    if (row("fig3d", "Open 3D figure folder")) open_figure(s, d, "model");
    if (row("helm3d", "3D helmet", Btn::PRIMARY, "The driver's helmet shape and vent with this pack's helmet paint (updates when a file changes)"))
        view_3d(Model3D::HELMET, id);
    ImGui::Dummy(ImVec2(0, 8 * S));
    const std::string base = "DRIVERS/" + id + "/";
    card_grid_begin(220);
    card({"Helmet paint (in the car)", pack_path(base + "Helmet/Colour.png"), ""});
    card({"Helmet specular", pack_path(base + "Helmet/Specular.png"), ""});
    card({"Pre-race photo (menus)", pack_path(base + "ui/PreRace.png"), "Driver previews (tab) puts it together from layers"});
    const Json* fig = A.season.figures.get(id);
    const bool any_figures = !A.season.figures.o.empty();
    const char* missing = "This pack was made before the figures: \"Open figure folder\" adds them";
    for (const auto& [part, title] : {std::pair{"body", "Overalls (garage and podium)"}, std::pair{"eyes", "Face (garage and podium)"}}) {
        const std::string rel = fig ? fig->str(part) : std::string();
        card({title, rel.empty() ? "" : pack_path(rel), !rel.empty() ? "" : s == DRIVERS && !any_figures ? missing : "no figure", !rel.empty()});
    }
    card_grid_end();
}

// ---------------------------------------------------------------- rims and tyres
Json* car_of(const std::string& team) {
    Json* cars = A.season.ents.get("cars");
    if (!cars) return nullptr;
    for (Json& c : cars->a)
        if (c.str("id") == team + "2006" || c.str("id") == team) return &c;
    return nullptr;
}

std::vector<std::string> builtin_makers() {
    std::vector<std::string> v;
    if (const Json* b = A.season.rims.get("builtin"))
        for (const Json& x : b->a) v.push_back(x.s);
    return v;
}

void rims_detail(Json& t) {
    const std::string id = t.str("id");
    detail_header(team_name(t), "Rims and tyres");
    note("The rims and tyres a car uses are named in the database; several cars share some files (the \"Shared with\" line), so a "
         "change there changes every car listed (give a car its own rims first to paint only that one). \"Blurred\" versions are drawn when the wheels spin fast. The garage car uses "
         "the same wheel textures.");
    const Json& rims = A.season.rims;
    const Json* info = rims.get("teams") ? rims.get("teams")->get(id) : nullptr;
    if (!info) {
        if (A.season.rims_loading) spinner(ImGui::GetWindowDrawList(), ImVec2(ImGui::GetCursorScreenPos().x + 20 * S, ImGui::GetCursorScreenPos().y + 20 * S), 12 * S, RED);
        else empty_page("No wheel data for this team");
        ImGui::Dummy(ImVec2(0, 40 * S));
        return;
    }
    auto names = [](const Json* ids) {
        std::string s;
        if (ids)
            for (const Json& x : ids->a) {
                const Json* r = find_row("teams", x.s);
                s += (s.empty() ? "" : ", ") + (r ? team_name(*r) : x.s);
            }
        return s;
    };
    if (!info->str("maker").empty()) {   // (a classic car's rims are part of its model)
        group_title("Rims", "The rim pictures the car uses. \"Own rims\" copies them for this car alone (still, spinning and normal "
                            "map), so painting them changes no other car; choose one of the game's sets to go back.");
        std::vector<std::string> sets;
        if (const Json* m = rims.get("rim_sets"))
            for (const auto& [n, v] : m->o) sets.push_back(n);
        const std::string now = info->str("rims");
        int cur = (int)(std::find(sets.begin(), sets.end(), now) - sets.begin());
        if (cur >= (int)sets.size()) cur = -1;
        Grid g = grid_begin(1, 300);
        g.col_w = std::min(g.col_w, 340 * S);
        grid_cell(g);
        if (field_combo("##rims", "Rims", sets, cur, cur < 0 ? std::string("(other files)") : std::string()) && cur >= 0 && sets[cur] != now) {
            if (Json* car = car_of(id)) {
                for (const auto& [k, v] : rims.get("rim_sets")->get(sets[cur])->o) (*car)[k] = v;
                log(team_name(t) + ": " + sets[cur] + " rims (Save and Build to apply)");
                mark_dirty();
                request_rims();
            }
        }
        grid_end(g);
        Row row;
        if (row("ownrims", "Own rims for this car", Btn::DARK, "Copies the rim pictures this car shares into files of its own",
                info->get("rims_shared") && info->get("rims_shared")->b && !A.season.rims_loading)) {
            Json req = Json::object();
            req["cmd"] = Json::string("own_rims");
            req["pack"] = Json::string(pack()->path);
            req["team"] = Json::string(id);
            req["cars"] = A.season.ents.get("cars") ? *A.season.ents.get("cars") : Json::array();
            const int index = A.cur;
            backend::request(req, [id, index](const Reply& r) {
                if (index != A.cur) return;
                for (const std::string& l : r.log) log(l);
                if (!r.ok) return message("Own rims", r.error);
                const Json* tr = find_row("teams", id);
                const std::string team = tr ? team_name(*tr) : id;
                const Json* made = r.result.get("files");
                log(team + ": own rims WHEELS/Alloys/Alloy_" + r.result.str("name") + "_CA, _Blurred_CA (spinning) and _N (normal map) " +
                    (made && !made->a.empty() ? "copied from the ones it used" : "made earlier are used again") +
                    ". Paint them, then Save and Build");
                if (Json* car = car_of(id); car && r.result.get("fields")) {
                    for (const auto& [k, v] : r.result.get("fields")->o) (*car)[k] = v;
                    mark_dirty();
                }
                request_rims();
                toast(team + " has its own rims");
            });
        }
        ImGui::Dummy(ImVec2(0, 8 * S));
    }
    group_title("Tyre maker", "The sidewall set the car's tyres show. A new tyre maker starts as a copy of one; paint its four "
                              "pictures (Blur1-3 are drawn as the wheels spin faster).");
    std::vector<std::string> makers;
    if (const Json* m = rims.get("makers"))
        for (const auto& [n, v] : m->o) makers.push_back(n);
    const std::string maker = info->str("maker");
    int sel = (int)(std::find(makers.begin(), makers.end(), maker) - makers.begin());
    if (sel >= (int)makers.size()) sel = -1;
    {
        Grid g = grid_begin(1, 300);
        g.col_w = std::min(g.col_w, 340 * S);
        grid_cell(g);
        if (maker.empty()) {
            std::string none = "(part of the car model)";
            field_text("##nomaker", "Tyre maker (sidewall)", none, false);
        } else if (field_combo("##maker", "Tyre maker (sidewall)", makers, sel, sel < 0 ? maker : std::string()) && sel >= 0 &&
                   makers[sel] != maker) {
            if (Json* car = car_of(id)) {
                (*car)["tyre_sidewall_texture"] = *rims.get("makers")->get(makers[sel]);
                log(team_name(t) + ": tyre maker " + makers[sel] + " (Save and Build to apply)");
                mark_dirty();
                request_rims();
            }
        }
        grid_end(g);
    }
    Row row;
    if (row("tyre3d", "3D tyres", Btn::PRIMARY, "The wheels with this team's rims, sidewall and tread (updates when a file changes)", !maker.empty()))
        view_3d(Model3D::TYRES, id);
    if (row("newmaker", "New tyre maker...", Btn::DARK, nullptr, !maker.empty())) {
        Dialog d;
        d.title = "New tyre maker";
        d.text = "A copy of " + (contains(builtin_makers(), maker) ? maker : std::string("Bridgestone")) +
                 "'s sidewall pictures to paint (letters, digits, _ and - only).";
        d.input = true;
        d.input_label = "Tyre maker name";
        d.buttons = {"Create", "Cancel"};
        const std::string team = id, like = maker;
        d.done = [team, like](int b, const std::string& name, bool) {
            if (b != 0 || name.empty()) return;
            Json req = Json::object();
            req["cmd"] = Json::string("new_maker");
            req["pack"] = Json::string(pack()->path);
            req["name"] = Json::string(name);
            req["like"] = Json::string(like);
            const int index = A.cur;
            backend::request(req, [team, name, index](const Reply& r) {
                if (index != A.cur) return;
                for (const std::string& l : r.log) log(l);
                if (!r.ok) return message("New tyre maker", r.error);
                log("tyre maker " + name + ": sidewall pictures copied from " + r.result.str("like") +
                    " into WHEELS/SideWalls (Blur1-3 are drawn as the wheels spin faster). Paint them, choose the maker for the teams, "
                    "then Save and Build");
                if (Json* car = car_of(team)) {
                    (*car)["tyre_sidewall_texture"] = Json::string(r.result.str("field"));
                    mark_dirty();
                }
                request_rims();
                toast("Tyre maker " + name + " created");
            });
        };
        dialog(std::move(d));
    }
    if (row("tyremodel", "Open 3D tyre model folder")) {
        const std::string mdir = pack_path("WHEELS/model");
        bool any = false;
        for (const std::string& f : list_files(mdir))
            if (f.rfind("Wheels", 0) == 0) any = true;
        if (any) open_in_shell(mdir);
        else
            confirm("3D tyre model", "This pack has no 3D tyre model yet. Export it now (OBJ + glTF for Blender: the race wheels and the garage wheels)?",
                    "Export", [mdir] { run_task({"wheelmodels", pack()->path}, [mdir] { if (is_dir(mdir)) open_in_shell(mdir); }); });
    }
    ImGui::Dummy(ImVec2(0, 8 * S));
    group_title("Pictures");
    card_grid_begin(260);
    // the pictures (cm_backend.py, season_pack.wheel_cards): rims, then the sidewall, then the treads
    const Json* cards = info->get("cards");
    auto wheel_cards = [&](bool treads) {
        if (cards)
            for (const Json& c : cards->a) {
                const std::string title = c.str("title"), rel = c.str("rel"), extra = c.str("note");
                if ((title.rfind("Tyre tread", 0) == 0) != treads) continue;
                if (rel.empty()) {
                    card({title, "", ""});
                    continue;
                }
                const Json* sh = c.get("shared");
                const std::string users = !sh || sh->a.empty() ? "Used by this car only"
                                          : sh->a.size() >= 10 ? "Shared by every 2006 car" : "Shared with: " + names(sh);
                card({title, pack_path(rel), users + (extra.empty() ? "" : ". " + extra)});
            }
    };
    wheel_cards(false);
    std::vector<std::string> side;
    if (const Json* sv = info->get("side"))
        for (const Json& x : sv->a) side.push_back(x.s);
    std::string s0;
    for (const std::string& f : side)
        if (lower(f).find("blur0") != std::string::npos) { s0 = f; break; }
    if (s0.empty() && !side.empty()) s0 = side[0];
    const std::string users = names(info->get("side_users"));
    if (!maker.empty())   // (a classic car's sidewall is one picture with its rim: above)
        card({"Tyre sidewall", s0.empty() ? "" : pack_path(s0),
              side.empty() ? "" : std::to_string(side.size()) + " versions (Blur0-3); " + (users.empty() ? "Used by this car only" : "Shared with: " + users)});
    wheel_cards(true);
    card_grid_end();
}

// ---------------------------------------------------------------- steering wheels
void steering_detail(const std::string& team) {
    const Json* tr = find_row("teams", team);
    detail_header(tr ? team_name(*tr) : team, "Steering wheel");
    note("The steering wheel each driver holds in the cockpit (Generic: the far / low detail drivers; McLaren and the Williams FW18 "
         "show their display on a separate dash model). The display is drawn live by the game: the digits and symbols come from "
         "\"Display digits\" (shared by every car; keep them white, the game colours them), and the display mesh of the 3D model "
         "places them through its UVs on the layout guide.");
    const std::string folder = pack_path("STEERING/" + team);
    Row row;
    if (row("sfolder", "Open folder")) open_in_shell(folder);
    if (row("smodel", "Open 3D model folder")) {
        if (is_dir(join(folder, "model"))) open_in_shell(join(folder, "model"));
        else
            confirm("3D steering wheels", "This pack has no 3D steering wheel models yet. Export them now (OBJ + glTF for Blender)?", "Export",
                    [] { run_task({"steering", pack()->path, "--models"}, [] { reload_pack(); }); });
    }
    deleted_parts_button(row);
    ImGui::Dummy(ImVec2(0, 8 * S));
    struct Pic { std::string title, path, note; };
    std::vector<std::pair<std::pair<int, std::string>, Pic>> pics;
    for (const std::string& f : list_files(folder)) {
        const std::string lo = lower(f);
        if (lo.size() < 5 || lo.substr(lo.size() - 4) != ".png" || stem(lo).size() >= 11 && stem(lo).substr(stem(lo).size() - 11) == "_reflection") continue;
        const std::string st = stem(lo), suffix = st.substr(st.rfind('_') == std::string::npos ? 0 : st.rfind('_') + 1);
        const int k = suffix == "c" || suffix == "ca" ? 0 : suffix == "s" ? 1 : suffix == "n" ? 2 : 3;
        pics.push_back({{k, f}, {stem(f), join(folder, f), ""}});
    }
    std::sort(pics.begin(), pics.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
    card_grid_begin(260);
    for (const auto& [k, p] : pics) card({p.title, p.path, p.note});
    card({"Display digits (all cars)", pack_path("STEERING/LCDDisplaySource.png"), "white shapes: the game colours each part"});
    for (const std::string& d : list_dirs(join(folder, "model"))) {
        const std::string guide = join(join(join(folder, "model"), d), "Textures/SWDisplay.png");
        if (d.size() > 9 && d.substr(d.size() - 9) == "_textures" && exists(guide)) {
            card({"Display layout (guide only)", guide, "not used by the game: the display mesh UVs on it say where each part of the live display shows", false});
            break;
        }
    }
    card_grid_end();
}

// ---------------------------------------------------------------- pit crews and garages
void add_garage_button() {
    if (button("addgarage", "Add the pit garage pictures", Btn::PRIMARY, 0, nullptr, !A.task,
               "Cuts each team's parts out of the game's garage sheets into this pack (a few seconds)."))
        run_task({"garage", pack()->path}, [] { reload_pack(); });
}

void crew_detail(const std::string& team) {
    const bool shared = team == "Shared";
    const Json* tr = shared ? nullptr : find_row("teams", team);
    detail_header(shared ? "Shared" : tr ? team_name(*tr) : team,
                  shared ? "The parts of the pit garages that belong to no team" : "Pit crew and pit garage");
    note("The pit garage pictures are this team's parts of sheets the teams share (garage logo boards, pit canopy), on the "
         "garages of every track: Build pastes the edited parts back into each track's copy (scaled to it, and to the smaller "
         "copies seen from far away). Keep a part's proportions; transparency and the alpha channel count as in the "
         "original (the canopies keep their shine there).");
    const std::string folder = pack_path("CREW/" + team);
    Row row;
    if (row("cfolder", "Open folder")) open_in_shell(folder);
    ImGui::Dummy(ImVec2(0, 8 * S));
    std::vector<std::string> crew, garage;
    for (const std::string& f : list_files(folder)) {
        const std::string lo = lower(f);
        if (lo.size() < 5 || lo.substr(lo.size() - 4) != ".png") continue;
        (lo.rfind("garage_", 0) == 0 ? garage : crew).push_back(f);
    }
    if (!shared) {
        group_title("Pit crew");
        card_grid_begin(260);
        for (const std::string& f : crew) {
            const std::string st = lower(stem(f));
            const bool low = st.find("lowres") != std::string::npos;
            const std::string what = st.rfind("mechanicoverall", 0) == 0 ? "Overalls and gloves"
                                     : st.rfind("pitcrewtextures", 0) == 0 ? "Helmets, equipment and faces"
                                                                           : stem(f);
            card({what + (low ? " (low detail)" : ""), join(folder, f), low ? "the crew seen from further away" : ""});
        }
        card_grid_end();
    }
    group_title("Pit garage");
    if (garage.empty()) {
        note("This pack was made before the pit garage pictures.");
        add_garage_button();
        return;
    }
    card_grid_begin(300);
    for (const std::string& f : garage) {
        const std::string path = join(folder, f);
        const Json* info = file_info(path);
        const std::string title = info && !info->str("title").empty() ? info->str("title") : stem(f);
        card({title, path, ""});
    }
    card_grid_end();
}

// ---------------------------------------------------------------- points, helmets
void points_page() {
    detail_header("Points", "Points of 1st, 2nd, 3rd ... separated by spaces (up to 22 places). The original system is 10 8 6 5 4 3 2 1. "
                            "The game reads this when the season pack is selected; no Build needed (Save is enough).");
    ImGui::PushFont(F.semi, 24 * S);
    ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(14 * S, 12 * S));
    ImGui::SetNextItemWidth(std::min(ImGui::GetContentRegionAvail().x, 900 * S));
    std::string& pts = A.season.points;
    bool bad = false;
    for (char c : pts)
        if (!(isdigit((unsigned char)c) || c == ' ' || c == ',')) bad = true;
    ImGui::PushStyleColor(ImGuiCol_FrameBg, bad ? tint(228) : G(240));
    struct CB { static int f(ImGuiInputTextCallbackData* d) { if (d->EventFlag == ImGuiInputTextFlags_CallbackResize) { auto* s = (std::string*)d->UserData; s->resize((size_t)d->BufTextLen); d->Buf = s->data(); } return 0; } };
    if (ImGui::InputText("##points", pts.data(), pts.capacity() + 1, ImGuiInputTextFlags_CallbackResize, CB::f, &pts)) mark_dirty();
    ImGui::PopStyleColor();
    ImGui::PopStyleVar();
    ImGui::PopFont();
    ImGui::Dummy(ImVec2(0, 10 * S));
    // a preview: place -> points
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        std::string t = pts;
        for (char& c : t)
            if (c == ',') c = ' ';
        int place = 1;
        float x = p.x;
        size_t k = 0;
        while (k < t.size() && place <= 22) {
            while (k < t.size() && t[k] == ' ') k++;
            size_t e = t.find(' ', k);
            if (e == std::string::npos) e = t.size();
            if (e > k) {
                const std::string v = t.substr(k, e - k), pl = "P" + std::to_string(place++);
                const float w = std::max(text_w(F.black, 20, v), text_w(F.xbold, 11, pl)) + 20 * S;
                if (x + w > p.x + ImGui::GetContentRegionAvail().x) break;
                dl->AddRectFilled(ImVec2(x, p.y), ImVec2(x + w, p.y + 54 * S), place == 2 ? IM_COL32(33, 33, 33, 255) : LIGHT);
                text(dl, F.xbold, 11, ImVec2(x + (w - text_w(F.xbold, 11, pl)) / 2, p.y + 5 * S), place == 2 ? RED : GREY, pl);
                text(dl, F.black, 20, ImVec2(x + (w - text_w(F.black, 20, v)) / 2, p.y + 21 * S), place == 2 ? WHITE : INK, v);
                x += w + 4 * S;
            }
            k = e;
        }
        ImGui::Dummy(ImVec2(0, 66 * S));
    }
    group_title("Presets");
    Row row;
    for (const auto& [label, p] : {std::pair{"2006 (original)", "10 8 6 5 4 3 2 1"}, std::pair{"2003-2009", "10 8 6 5 4 3 2 1"},
                                   std::pair{"1991-2002", "10 6 4 3 2 1"}, std::pair{"2010+", "25 18 15 12 10 8 6 4 2 1"}})
        if (row(label, label, Btn::DARK) && pts != p) {
            pts = p;
            mark_dirty();
        }
}

// ---------------------------------------------------------------- audio: the game's music (tools/audio.py)
struct Music {
    int pack = -2;                  // the pack the list is of
    bool loading = false;
    Json items = Json::array();     // cm_backend.py "music": {file, label, note, original(_info), replaced(_info)}
    std::string dir;                // the pack's AUDIO/MUSIC/USRDIR/audio
    std::string playing;            // the file being previewed
    Uint64 play_end = 0;            // when it ends (SDL ticks)
};
Music g_music;

void music_load() {
    g_music.loading = true;
    g_music.pack = A.cur;
    Json req = Json::object();
    req["cmd"] = Json::string("music");
    req["game"] = Json::string(A.game_dir);
    req["pack"] = Json::string(pack()->path);
    const int index = A.cur;
    backend::request(req, [index](const Reply& r) {
        g_music.loading = false;
        if (index != A.cur) return;
        for (const std::string& l : r.log) log(l);
        if (!r.ok) return log("music: " + r.error);
        if (const Json* m = r.result.get("music")) g_music.items = *m;
        g_music.dir = r.result.str("dir");
    });
}

}  // namespace
void music_stop() {
    if (g_music.playing.empty()) return;
    g_music.playing.clear();
    Json req = Json::object();
    req["cmd"] = Json::string("stop");
    backend::request(req, [](const Reply&) {});
}
namespace {

// a preview (one at a time): key names what plays (a file, a clip, an engine set) for the Play / Stop buttons
void preview(Json req, const std::string& key) {
    backend::request(req, [key](const Reply& r) {
        if (!r.ok) return message("Play", r.error);
        const Json* secs = r.result.get("secs");
        g_music.playing = key;
        g_music.play_end = SDL_GetTicks() + (Uint64)((secs && secs->num() > 0 ? secs->num() : 600) * 1000) + 500;
    });
}
void music_play(const std::string& path) {
    Json req = Json::object();
    req["cmd"] = Json::string("play");
    req["path"] = Json::string(path);
    preview(req, path);
}

std::string music_info(const Json* i) {
    if (!i || i->type != Json::OBJ) return "Not an MP3 the game can play as it is: Build converts it.";
    const int secs = (int)std::lround(i->get("secs") ? i->get("secs")->num() : 0);
    char len[16];
    snprintf(len, sizeof len, "%d:%02d", secs / 60, secs % 60);
    const Json* kb = i->get("kbps");
    const std::string kbps = kb && kb->a.size() == 2 ? kb->a[0].text() + (kb->a[0].num() != kb->a[1].num() ? "-" + kb->a[1].text() : "") : "?";
    const double rate = i->get("rate") ? i->get("rate")->num() : 0;
    std::string t = std::string(len) + "   " + kbps + " kbps   " + (rate == 44100 ? "44.1" : std::to_string((int)rate / 1000)) + " kHz   " +
                    (i->get("channels") && i->get("channels")->num() == 1 ? "mono" : "stereo");
    const Json* ok = i->get("ok");
    if (ok && !ok->b) t += "   (not 48 kHz MPEG-1: Build converts it)";
    return t;
}

void music_replace(const std::string& file, const std::string& src) {
    if (src.empty()) return;
    music_stop();   // (the file may be the one playing: it is written over)
    run_task({"music", pack()->path, file, src}, [] {
        g_music.pack = -2;
        toast("Music replaced");
    });
}

void music_page(float x0, float y0, float x1, float y1) {
    if (g_music.pack != A.cur && !g_music.loading) {
        music_stop();
        music_load();
    }
    if (!g_music.playing.empty() && SDL_GetTicks() > g_music.play_end) g_music.playing.clear();
    const float lw = std::clamp((x1 - x0) * 0.22f, 230 * S, 320 * S), gap = 22 * S;
    std::vector<ListRow> rows;
    std::vector<std::string> ids;
    for (const Json& m : g_music.items.a) {
        ids.push_back(m.str("file"));
        rows.push_back({m.str("label"), m.str("file"), m.str("replaced").empty() ? "" : "NEW"});
    }
    const int sel = left_list(AUDIO, rows, ids, x0, y0, x0 + lw, y1, nullptr,
                              "NEW: replaced in this pack.");
    if (!detail_begin("detail", x0 + lw + gap, y0, x1, y1)) return detail_end();
    if (sel < 0) {
        empty_page(g_music.loading ? "Loading..." : "No music found (choose the game folder: FOLDERS, top right)");
        return detail_end();
    }
    const Json& m = g_music.items.a[sel];
    const std::string file = m.str("file"), orig = m.str("original"), repl = m.str("replaced");
    ImGui::PushID(file.c_str());
    detail_header(m.str("label"), m.str("note") + "   Game file: USRDIR/audio/" + file);
    auto play_button = [](Row& row, const char* id, const std::string& path) {
        const bool on = !path.empty() && g_music.playing == path;
        if (row(id, on ? "Stop" : "Play", on ? Btn::PRIMARY : Btn::DARK, on ? "Stop the preview" : "Listen to it here", !path.empty())) {
            if (on) music_stop();
            else music_play(path);
        }
    };
    group_title("Original");
    note(orig.empty() ? "Not found in the game folder." : music_info(m.get("original_info")));
    {
        Row row;
        play_button(row, "play_orig", orig);
    }
    ImGui::Dummy(ImVec2(0, 10 * S));
    group_title("This pack");
    note(repl.empty() ? "Not replaced: the game plays the original." : music_info(m.get("replaced_info")) + "\n" + m.str("replaced_rel"));
    {
        Row row;
        play_button(row, "play_repl", repl);
        if (row("replace", "Replace...", Btn::PRIMARY, "Choose an MP3, WAV, FLAC or OGG file (or drop one on this page)"))
            pick_file("Music for " + m.str("label"), {{"Audio files", "mp3;wav;flac;ogg"}},
                      [file](const std::string& src) { music_replace(file, src); });
        if (row("revert", "Revert", Btn::LIGHT, "Remove the pack's file: the original plays again", !repl.empty()))
            confirm("Revert", "Remove the pack's " + m.str("label") + " (" + file_name(repl) + ")? The game plays the original again.", "Remove",
                    [repl] {
                        music_stop();
                        remove_file(repl);
                        g_music.pack = -2;
                    });
        if (row("folder", "Open folder", Btn::LIGHT, "The pack's music folder", !g_music.dir.empty())) {
            fs::create_directories(P(g_music.dir));
            open_in_shell(repl.empty() ? g_music.dir : parent(repl));
        }
    }
    ImGui::Dummy(ImVec2(0, 10 * S));
    note("Any length: the game loops the whole piece. The file is converted to the game's format (48 kHz MP3, 192 kbps; the game plays "
         "every file at 48 kHz, so a 44.1 kHz one would be fast and high). No Build needed: the game plays the pack's file as soon as the "
         "pack is selected. Files copied into the folder by hand (MP3, or WAV / FLAC / OGG with the original's name) are converted by Build.");
    ImGui::PopID();
    // a file dropped anywhere on the page replaces this piece
    const ImVec2 wa = ImGui::GetWindowPos(), wb = ImVec2(wa.x + ImGui::GetWindowWidth(), wa.y + ImGui::GetWindowHeight());
    drop_target(wa, wb, [file](const std::string& src) { music_replace(file, src); });
    if (drop_hover(wa, wb)) ImGui::GetWindowDrawList()->AddRect(wa, wb, RED, 0, 0, 3 * S);
    detail_end();
}

// ---------------------------------------------------------------- audio: the commentary (tools/audio.py Commentary)
// Per driver (the game's 22, by database id: a renamed driver keeps the lines of the driver whose id he has) and per
// team, the lines that name them, in the chosen language; each clip replaced, silenced or back to the game's.
const char* const LANGUAGES[][2] = {{"gbr06", "English"}, {"ita06", "Italian"}, {"fre06", "French"}, {"ger06", "German"},
                                    {"esp06", "Spanish"}, {"por06", "Portuguese"}, {"fin06", "Finnish"}};
struct Commentary {
    int pack = -2;
    std::string lang = "gbr06", loaded;
    bool loading = false;
    Json data;   // cm_backend.py "commentary"
};
Commentary g_com;

void com_load() {
    g_com.loading = true;
    g_com.pack = A.cur;
    g_com.loaded = g_com.lang;
    Json req = Json::object();
    req["cmd"] = Json::string("commentary");
    req["game"] = Json::string(A.game_dir);
    req["pack"] = Json::string(pack()->path);
    req["lang"] = Json::string(g_com.lang);
    const int index = A.cur;
    backend::request(req, [index](const Reply& r) {
        g_com.loading = false;
        if (index != A.cur) return;
        for (const std::string& l : r.log) log(l);
        if (!r.ok) return log("commentary: " + r.error);
        g_com.data = r.result;
    });
}
// a commentary task per set of the clips (one after the other), then the list again
void com_task(std::vector<std::pair<std::string, std::string>> sets_ids, const std::string& src, const std::string& done) {
    if (sets_ids.empty()) {
        g_com.pack = -2;
        if (!done.empty()) toast(done);
        return;
    }
    music_stop();
    auto [set, ids] = sets_ids.front();
    sets_ids.erase(sets_ids.begin());
    run_task({"commentary", pack()->path, set, ids, src}, [sets_ids, src, done] { com_task(sets_ids, src, done); });
}
// the lines' clip ids by set ("a,b,c"), those that match the filter
std::vector<std::pair<std::string, std::string>> com_ids(const Json& lines, const std::function<bool(const Json&)>& keep) {
    std::map<std::string, std::string> by;
    for (const Json& l : lines.a)
        if (keep(l)) by[l.str("set")] += (by[l.str("set")].empty() ? "" : ",") + l.get("clip")->text();
    return {by.begin(), by.end()};
}
std::string com_name(const std::string& kind, const std::string& id) {
    if (kind == "d") {
        const Json* d = find_row("drivers", id);
        return d ? d->str("display_name", id) : id;
    }
    if (kind == "r") {
        const Json* t = find_row("tracks", id);
        return t ? t->str("display_name", id) : id;
    }
    const Json* t = find_row("teams", id);
    return t ? team_name(*t) : id;
}

// one line of the commentary: its clip, state and buttons (l: {set, clip, state, shared}); y: where it goes
void com_line(const Json& l, const std::string& label, int i, float w, float rh) {
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const std::string set = l.str("set"), state = l.str("state"), c = l.get("clip") ? l.get("clip")->text() : "";
    const int shared = l.get("shared") ? (int)l.get("shared")->num() : 0;
    const std::string key = set + "/" + c;
    ImGui::PushID(i);
    const ImVec2 p = ImGui::GetCursorScreenPos();
    dl->AddRectFilled(p, ImVec2(p.x + w, p.y + rh - 4 * S), i % 2 ? PANEL : LIGHT);
    text(dl, F.xbold, 14, ImVec2(p.x + 10 * S, p.y + 10 * S), INK, label);
    text(dl, F.medium, 13, ImVec2(p.x + 90 * S, p.y + 4 * S), GREY, "clip " + c + (set.rfind("ts_", 0) == 0 ? "  (ts set)" : ""));
    if (shared > 0)
        text(dl, F.medium, 11, ImVec2(p.x + 90 * S, p.y + 20 * S), G(110),
             "also in " + std::to_string(shared) + " other line" + (shared > 1 ? "s" : ""));
    const ImU32 col = state == "replaced" ? RED : state == "silenced" ? G(120) : GREY;
    text(dl, F.xbold, 12, ImVec2(p.x + 220 * S, p.y + 12 * S), col,
         state == "game" ? "GAME" : state == "replaced" ? "NEW RECORDING" : state == "silenced" ? "SILENCED" : "NO CLIP IN THIS LANGUAGE");
    ImGui::SetCursorScreenPos(ImVec2(p.x + 400 * S, p.y + 2 * S));
    Row row;
    auto play = [&](const char* id, const char* label, bool original, const std::string& k, Btn style) {
        const bool on = g_music.playing == k;
        if (!row(id, on ? "Stop" : label, on ? Btn::PRIMARY : style, original ? "Listen to the game's clip" : "Listen to it")) return;
        if (on) return music_stop();
        Json req = Json::object();
        req["cmd"] = Json::string("clip_play");
        req["game"] = Json::string(A.game_dir);
        req["pack"] = Json::string(pack()->path);
        req["set"] = Json::string(set);
        req["clip"] = Json::integer(atoi(c.c_str()));
        if (original) req["original"] = Json::boolean(true);
        preview(req, k);
    };
    if (state == "game" || state == "replaced") play("play", "Play", false, key, Btn::DARK);
    if (state == "replaced" || state == "silenced") play("orig", "Game's", true, key + "/game", Btn::LIGHT);
    const std::string warn = shared > 0 ? " (the clip is also in " + std::to_string(shared) + " other lines: they change too)" : "";
    if (row("replace", "Replace...", Btn::LIGHT, ("Any MP3, WAV, FLAC or OGG recording (converted to the game's 48 kHz mono)" + warn).c_str()))
        pick_file("Commentary line", {{"Audio files", "mp3;wav;flac;ogg"}},
                  [set, c](const std::string& src) { if (!src.empty()) com_task({{set, c}}, src, "Line replaced"); });
    if (state != "silenced" && state != "none" && row("mute", "Silence", Btn::LIGHT, ("The game skips this line" + warn).c_str()))
        com_task({{set, c}}, "mute", "");
    if ((state == "replaced" || state == "silenced") && row("revert", "Revert", Btn::LIGHT, "Back to the game's clip"))
        com_task({{set, c}}, "revert", "");
    ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + rh));
    ImGui::Dummy(ImVec2(w, 0));
    ImGui::PopID();
}

std::string g_com_search;   // the race / session lines' filter

void commentary_page(float x0, float y0, float x1, float y1) {
    if ((g_com.pack != A.cur || g_com.loaded != g_com.lang) && !g_com.loading) com_load();
    const float lw = std::clamp((x1 - x0) * 0.22f, 230 * S, 320 * S), gap = 22 * S;
    std::vector<ListRow> rows;
    std::vector<std::string> ids;
    for (const char* kind : {"drivers", "teams", "tracks"})
        if (const Json* list = g_com.data.get(kind))
            for (const Json& e : list->a) {
                const std::string k = kind[0] == 'd' ? "d" : kind[1] == 'e' ? "t" : "r", id = e.str("id");
                int changed = 0;
                if (const Json* ls = e.get("lines"))
                    for (const Json& l : ls->a) changed += l.str("state") == "replaced" || l.str("state") == "silenced";
                ids.push_back(k + ":" + id);
                rows.push_back({com_name(k, id), (k == "d" ? "driver " : k == "t" ? "team " : "track ") + id, changed ? std::to_string(changed) : ""});
            }
    if (const Json* other = g_com.data.get("other")) {
        int changed = 0;
        for (const Json& e : other->a)
            for (const Json& l : e.get("lines")->a) changed += l.str("state") == "replaced" || l.str("state") == "silenced";
        ids.push_back("o:other");
        rows.push_back({"Race, session and other lines", std::to_string(other->a.size()) + " lines: starts, sessions, incidents...",
                        changed ? std::to_string(changed) : ""});
    }
    const int sel = left_list(AUDIO, rows, ids, x0, y0, x0 + lw, y1, nullptr, "Number: lines changed in this pack.");
    if (!detail_begin("detail", x0 + lw + gap, y0, x1, y1)) return detail_end();
    std::vector<std::string> langs;
    int li = 0;
    for (int i = 0; i < 7; i++) {
        langs.push_back(LANGUAGES[i][1]);
        if (g_com.lang == LANGUAGES[i][0]) li = i;
    }
    if (sel < 0) {
        empty_page(g_com.loading ? "Loading..." : "No commentary found (choose the game folder: FOLDERS, top right)");
        return detail_end();
    }
    const std::string kind = ids[sel].substr(0, 1), id = ids[sel].substr(2);
    auto language = [&] {
        Grid g = grid_begin(3, 240);
        grid_cell(g);
        int l2 = li;
        if (field_combo("##lang", "Language", langs, l2) && l2 != li) g_com.lang = LANGUAGES[l2][0];
        grid_end(g);
    };
    ImGui::PushID(ids[sel].c_str());
    const float w = ImGui::GetContentRegionAvail().x, rh = 40 * S;
    if (kind == "o") {
        // the race, session and general lines: per event (one line to say) its clips, found by number or words
        detail_header("Race, session and other lines",
                      "Everything the commentator says that names no driver, team or track: race starts and finishes, sessions, "
                      "pit stops, incidents, weather... The game picks one clip of a line each time. The text under a line is a "
                      "rough automatic English transcript of its first clip (to find lines by their words: welcome, qualifying, "
                      "practice, lap...); listen to be sure. No Build needed.");
        language();
        input_text("##comsearch", g_com_search, std::min(w, 600 * S), "Search: words of the transcript, or a line number");
        ImGui::Dummy(ImVec2(0, 8 * S));
        // flattened rows: a line's header, then its clips
        struct R { const Json* e; int clip; };
        std::vector<R> flat;
        const std::string f = lower(g_com_search);
        if (const Json* other = g_com.data.get("other"))
            for (const Json& e : other->a) {
                const std::string ev = e.get("event") ? e.get("event")->text() : "";
                if (!f.empty() && lower(e.str("text")).find(f) == std::string::npos && ev != f) continue;
                flat.push_back({&e, -1});
                for (int c = 0; c < (int)e.get("lines")->a.size(); c++) flat.push_back({&e, c});
            }
        if (flat.empty()) empty_page(g_com.loading ? "Loading..." : "No line matches");
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImGuiListClipper clip;
        clip.Begin((int)flat.size(), rh);
        while (clip.Step())
            for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) {
                const R& r = flat[(size_t)i];
                if (r.clip < 0) {
                    const ImVec2 p = ImGui::GetCursorScreenPos();
                    const std::string ev = r.e->get("event")->text(), t = r.e->str("text");
                    const size_t n = r.e->get("lines")->a.size();
                    text(dl, F.black, 15, ImVec2(p.x, p.y + 14 * S), INK,
                         "LINE " + ev + (r.e->str("set").rfind("ts_", 0) == 0 ? " (TS SET)" : "") + "   ·   " + std::to_string(n) + " clip" + (n > 1 ? "s" : ""));
                    if (!t.empty()) {
                        const float tx = p.x + text_w(F.black, 15, "LINE 0000 (TS SET)   ·   000 CLIPS") + 20 * S;
                        dl->PushClipRect(ImVec2(tx, p.y), ImVec2(p.x + w, p.y + rh), true);
                        text(dl, F.medium, 13, ImVec2(tx, p.y + 16 * S), HELP, "\"" + t + "\"");
                        dl->PopClipRect();
                    }
                    ImGui::Dummy(ImVec2(w, rh));
                } else {
                    com_line(r.e->get("lines")->a[(size_t)r.clip], "CLIP " + std::to_string(r.clip + 1), i, w, rh);
                }
            }
        ImGui::PopID();
        return detail_end();
    }
    const Json* entry = nullptr;
    if (const Json* list = g_com.data.get(kind == "d" ? "drivers" : kind == "t" ? "teams" : "tracks"))
        for (const Json& e : list->a)
            if (e.str("id") == id) entry = &e;
    if (!entry || !entry->get("lines")) {
        ImGui::PopID();
        return detail_end();
    }
    const Json& lines = *entry->get("lines");
    const std::string what = kind == "d" ? "this driver (the game's " + id + ": a driver keeps the lines of the database id he has)"
                             : kind == "t" ? "this team (" + id + ")"
                                           : "this track (" + id + "): the weekend's introduction, its corners in incident lines";
    detail_header(com_name(kind, id), "Lines of the race commentary about " + what +
                                          ". The name is said inside each sentence: replace a line with a recording that says the new name, or "
                                          "silence it (the game then skips it). A clip also used by other lines changes for them too. No Build needed.");
    language();
    int changed = 0, game = 0;
    for (const Json& l : lines.a) {
        changed += l.str("state") == "replaced" || l.str("state") == "silenced";
        game += l.str("state") == "game";
    }
    group_title(std::to_string(lines.a.size()) + " lines   ·   " + std::to_string(changed) + " changed");
    {
        Row row;
        const std::string who = com_name(kind, id);
        if (row("silenceall", "Silence all", Btn::DARK, "Silence every line of this list (the commentator does not talk about them)", game > 0))
            confirm("Silence", "Silence the " + std::to_string(game) + " lines about " + who + " in " + langs[li] + "?", "Silence",
                    [lines] { com_task(com_ids(lines, [](const Json& l) { return l.str("state") == "game"; }), "mute", "Lines silenced"); });
        if (row("revertall", "Back to the game's", Btn::LIGHT, "Every line of this list as the game has it", changed > 0))
            confirm("Back to the game's", "Remove the pack's " + std::to_string(changed) + " changed lines about " + who + "?", "Remove",
                    [lines] {
                        com_task(com_ids(lines, [](const Json& l) { return l.str("state") == "replaced" || l.str("state") == "silenced"; }),
                                 "revert", "Lines back to the game's");
                    });
        if (row("import", "Import folder...", Btn::LIGHT,
                "A folder of recordings named by clip id (992.wav, 970.mp3, ...): each replaces that clip of the main set"))
            pick_folder("", [](const std::string& dir) {
                if (!dir.empty()) com_task({{g_com.lang, "folder"}}, dir, "Clips imported");
            });
        if (row("comfolder", "Open folder", Btn::LIGHT, "The pack's commentary folder of this language")) {
            const std::string d = pack_path("AUDIO/COMMENTARY/" + g_com.lang);
            fs::create_directories(P(d));
            open_in_shell(d);
        }
    }
    ImGui::Dummy(ImVec2(0, 6 * S));
    ImGuiListClipper clip;
    clip.Begin((int)lines.a.size(), rh);
    while (clip.Step())
        for (int i = clip.DisplayStart; i < clip.DisplayEnd; i++) com_line(lines.a[(size_t)i], "LINE " + std::to_string(i + 1), i, w, rh);
    ImGui::PopID();
    detail_end();
}

// ---------------------------------------------------------------- audio: the engine sounds
// Each 2006 team's cars can have other engine recordings, onboard and outside (DATABASE/engines.json, built into
// engines.txt for runtime/lineup.cpp); the game's recordings can be listened to here.
}  // namespace
int team_max_rpm(const std::string& team) {
    Json* e = team_engine(lower(team));
    return e ? (int)std::lround(e->get("rev_limit_rad_s")->num() * RPM) : 0;
}
const char* const ENGINE_SETS[ENGINE_SET_COUNT][2] = {
    {"ferrari_onboard", "Ferrari (onboard)"}, {"williams_onboard", "Williams (onboard)"}, {"mclaren_onboard", "McLaren (onboard)"},
    {"renault_onboard", "Renault (onboard)"}, {"honda_onboard", "Honda (onboard)"}, {"toyota_onboard", "Toyota (onboard)"},
    {"torrorosso_onboard", "Toro Rosso (onboard)"}, {"ferrari_external", "Ferrari (outside)"}, {"williams_external", "Williams (outside)"},
    {"mclaren_external", "McLaren (outside)"}, {"renault_external", "Renault (outside)"}, {"honda_external", "Honda (outside)"},
    {"toyota_external", "Toyota (outside)"}, {"t51_onboard", "Cooper T51 / Lotus 49C"}, {"fw06_onboard", "Williams FW06 / Lotus 72E"},
    {"fw18_onboard", "Williams FW18"}, {"rs01_onboard", "Renault RS01"}, {"ra272_onboard", "Honda RA272"},
    {"alfa158_onboard", "Alfa Romeo 158"}};
namespace {

void engine_play_button(Row& row, const char* id, const std::string& set, const std::string& name, const char* tip) {
    const std::string key = "engine/" + set;
    const bool on = g_music.playing == key;
    if (!row(id, on ? "Stop " + name : name, on ? Btn::PRIMARY : Btn::DARK, tip)) return;
    if (on) return music_stop();
    Json req = Json::object();
    req["cmd"] = Json::string("engine_play");
    req["game"] = Json::string(A.game_dir);
    req["pack"] = Json::string(pack()->path);
    req["folder"] = Json::string(set);
    preview(req, key);
}

void engines_page(float x0, float y0, float x1, float y1) {
    const float lw = std::clamp((x1 - x0) * 0.22f, 230 * S, 320 * S), gap = 22 * S;
    std::vector<ListRow> rows;
    std::vector<std::string> ids;
    for (const std::string& t : A.season.race_teams) {
        const Json* r = find_row("teams", t);
        ids.push_back(t);
        rows.push_back({r ? team_name(*r) : t, t, A.season.engines.get(t) ? "SWAP" : ""});
    }
    const int sel = left_list(AUDIO, rows, ids, x0, y0, x0 + lw, y1, nullptr, "SWAP: the team has another engine sound.");
    if (!detail_begin("detail", x0 + lw + gap, y0, x1, y1)) return detail_end();
    if (sel < 0) {
        empty_page("No teams");
        return detail_end();
    }
    const std::string team = ids[sel];
    ImGui::PushID(team.c_str());
    detail_header(com_name("t", team), "The engine sound of the team's cars, onboard and outside. Save, then Build.");
    const Json* own = A.season.engine_own.get(team);
    const Json* now = A.season.engines.get(team);
    static const char* const KEYS[2] = {"onboard", "outside"};
    static const char* const LABELS[2] = {"Heard from inside: the car you drive", "Heard from outside: other cars, TV cameras"};
    std::string cur[2];
    for (int k = 0; k < 2; k++) {
        const std::string mine = own ? own->str(KEYS[k]) : "";
        cur[k] = now ? now->str(KEYS[k]) : mine;
        if (cur[k].empty()) cur[k] = mine;
    }
    {
        Grid g = grid_begin(2, 320);
        for (int k = 0; k < 2; k++) {
            const std::string mine = own ? own->str(KEYS[k]) : "";
            std::vector<std::string> items;
            int sel_set = -1;
            for (const auto& es : ENGINE_SETS) {
                if (cur[k] == es[0]) sel_set = (int)items.size();
                items.push_back(std::string(es[1]) + (mine == es[0] ? "  -  the team's own" : "") + (engine_in_pack(es[0]) ? "  (edited in this pack)" : ""));
            }
            grid_cell(g);
            int c2 = sel_set;
            if (field_combo(k ? "##outside" : "##onboard", LABELS[k], items, c2) && c2 != sel_set && c2 >= 0) {
                cur[k] = ENGINE_SETS[c2][0];
                if (A.season.engines.type != Json::OBJ) A.season.engines = Json::object();
                if (own && cur[0] == own->str(KEYS[0]) && cur[1] == own->str(KEYS[1])) A.season.engines.erase(team);
                else {
                    Json e = Json::object();
                    for (int i = 0; i < 2; i++) e[KEYS[i]] = Json::string(cur[i]);
                    A.season.engines[team] = e;
                }
                mark_dirty();
            }
        }
        grid_end(g);
    }
    {
        Row row;
        engine_play_button(row, "play_on", cur[0], "Listen: onboard", "The recording chosen for the car you drive");
        engine_play_button(row, "play_out", cur[1], "Listen: outside", "The recording chosen for other cars and TV cameras");
        if (A.season.engines.get(team) && row("own", "Back to its own", Btn::LIGHT, "The team's engine as the game has it")) {
            A.season.engines.erase(team);
            mark_dirty();
        }
    }
    note("The inside recording is the car you drive, in every driving camera; the outside one is for the other cars and the "
         "TV cameras. Any recording can go on either side. The classic cars were recorded onboard only: the game uses that "
         "recording outside too. Packs built before this version work, but need a new Build for the RS01 and RA272. Not used online. To change the recordings themselves: Engine editor.");
    ImGui::Dummy(ImVec2(0, 10 * S));
    group_title("The recordings", "Each set is the pieces the game mixes by engine speed, played back to back; those this pack has "
                                  "its own saved version of (Engine editor) play that");
    Row row;
    int n = 0;
    for (const auto& es : ENGINE_SETS) {
        if (n++ % 4 == 0) row = Row{};
        engine_play_button(row, es[0], es[0], es[1], "Listen to this recording");
        if (n % 4 == 0) ImGui::Dummy(ImVec2(0, 4 * S));
    }
    ImGui::PopID();
    detail_end();
}

// the AUDIO tab: music, commentary, engines or the engine editor (each its own selected row)
int g_audio_mode = 0;
std::string g_audio_sel[4];
void audio_page(float x0, float y0, float x1, float y1) {
    static const bool test_mode = [] {   // F1CE_CM_AUDIO_MODE=0..3 (tests: the mode to start in)
        if (const char* m = SDL_getenv("F1CE_CM_AUDIO_MODE")) g_audio_mode = std::clamp(atoi(m), 0, 3);
        return true;
    }();
    (void)test_mode;
    ImGui::SetCursorScreenPos(ImVec2(x0, y0));
    static const char* const MODES[4] = {"Music", "Commentary", "Engines", "Engine editor"};
    Row row;
    for (int m = 0; m < 4; m++)
        if (row(MODES[m], MODES[m], m == g_audio_mode ? Btn::PRIMARY : Btn::LIGHT) && m != g_audio_mode) {
            g_audio_sel[g_audio_mode] = A.sel[AUDIO];
            g_audio_mode = m;
            A.sel[AUDIO] = g_audio_sel[m];
            A.filter.clear();
            music_stop();
        }
    y0 += 52 * S;
    if (g_audio_mode == 0) music_page(x0, y0, x1, y1);
    else if (g_audio_mode == 1) commentary_page(x0, y0, x1, y1);
    else if (g_audio_mode == 2) engines_page(x0, y0, x1, y1);
    else engine_editor_page(x0, y0, x1, y1);
}

void helmets_page(float x0, float y0, float x1, float y1) {
    if (!detail_begin("helmets", x0, y0, x1, y1)) return detail_end();
    detail_header(pack()->name, "Player helmet designs: the helmets of the profiles (Drivers/Players/Player00-44). Edit a PNG (or paint one "
                                "in the Livery Editor tab), then Build; the launcher's helmet pack setting makes the game use them.");
    if (A.helmets.empty()) empty_page("No helmet designs in this folder");
    card_grid_begin(200);
    for (const std::string& d : A.helmets) card({d, join(join(pack()->path, d), "Colour.png"), ""});
    card_grid_end();
    detail_end();
}
// ---------------------------------------------------------------- tracks (Track Manager + Dynamic Extra Slots)
constexpr const char* kAddExtraTrackId = "__add_extra_track__";
bool g_track_busy = false;

bool is_stock_track(const std::string& id) {
    return A.season.stock_track_ids.empty() || contains(A.season.stock_track_ids, id);
}

void import_track_src(const std::string& src, const std::string& mode = "auto", const std::string& target_slot = "") {
    if (src.empty() || !pack() || !pack()->season || g_track_busy) return;
    if (A.dirty && !save()) return;
    if (usrdir().empty()) {
        message("Import track", "Choose the game folder first (importing a track needs the stock offline.wad).");
        return;
    }
    Json req = Json::object();
    req["cmd"] = Json::string("track_import");
    req["game"] = Json::string(A.game_dir);
    req["pack"] = Json::string(pack()->path);
    req["src"] = Json::string(src);
    req["mode"] = Json::string(mode);
    if (!target_slot.empty()) req["target_slot"] = Json::string(target_slot);
    g_track_busy = true;
    const int index = A.cur;
    backend::request(req, [index](const Reply& r) {
        g_track_busy = false;
        if (index != A.cur) return;
        for (const std::string& l : r.log) log(l);
        if (!r.ok) {
            message("Import track", "Track could not be imported:\n\n" + r.error);
            return;
        }
        const std::string slot = r.result.str("slot");
        const std::string name = r.result.str("name");
        if (!slot.empty()) A.sel[TRACKS] = slot;
        reload_pack();
        toast("Imported " + (name.empty() ? slot : name));
    });
}

void ask_import_track_zip(const std::string& mode = "auto", const std::string& target_slot = "") {
    pick_file("Import a track mod (.zip)", {{"Zip files", "zip"}},
              [mode, target_slot](const std::string& p) { import_track_src(p, mode, target_slot); });
}

void ask_import_track_folder(const std::string& mode = "auto", const std::string& target_slot = "") {
    pick_folder(pack() ? pack()->path : "",
                [mode, target_slot](const std::string& p) { import_track_src(p, mode, target_slot); });
}

void revert_track_slot(const std::string& slot) {
    if (slot.empty() || !pack() || !pack()->season || g_track_busy) return;
    if (A.dirty && !save()) return;
    if (usrdir().empty()) {
        message("Revert track", "Choose the game folder first (reverting a track needs the stock offline.wad).");
        return;
    }
    Json req = Json::object();
    req["cmd"] = Json::string("track_revert");
    req["game"] = Json::string(A.game_dir);
    req["pack"] = Json::string(pack()->path);
    req["slot"] = Json::string(slot);
    g_track_busy = true;
    const int index = A.cur;
    backend::request(req, [index, slot](const Reply& r) {
        g_track_busy = false;
        if (index != A.cur) return;
        for (const std::string& l : r.log) log(l);
        if (!r.ok) {
            message("Revert track", "Track could not be reverted:\n\n" + r.error);
            return;
        }
        reload_pack();
        toast("Reverted " + slot + " to stock");
    });
}

void remove_extra_track_slot(const std::string& slot) {
    if (slot.empty() || !pack() || !pack()->season || g_track_busy) return;
    if (A.dirty && !save()) return;
    if (usrdir().empty()) {
        message("Remove extra track", "Choose the game folder first (removing a track needs the stock offline.wad).");
        return;
    }
    Json req = Json::object();
    req["cmd"] = Json::string("track_remove");
    req["game"] = Json::string(A.game_dir);
    req["pack"] = Json::string(pack()->path);
    req["slot"] = Json::string(slot);
    g_track_busy = true;
    const int index = A.cur;
    backend::request(req, [index, slot](const Reply& r) {
        g_track_busy = false;
        if (index != A.cur) return;
        for (const std::string& l : r.log) log(l);
        if (!r.ok) {
            message("Remove extra track", "Extra track could not be removed:\n\n" + r.error);
            return;
        }
        if (A.sel[TRACKS] == slot) A.sel[TRACKS] = kAddExtraTrackId;
        reload_pack();
        toast("Removed extra track " + slot);
    });
}

void extra_slot_empty_detail(int next_slot_num) {
    detail_header("Slot " + std::to_string(next_slot_num) + " (Empty)", "Dynamic extra circuit slot", "EMPTY");
    {
        Row row;
        if (row("add_ext_zip", "Add Extra Track (.zip)", Btn::PRIMARY,
                "Add a custom track mod (.zip) into a new dynamic slot without replacing stock tracks", !g_track_busy))
            ask_import_track_zip("extra");
        if (row("add_ext_dir", "Add Extra Track (Folder)", Btn::LIGHT,
                "Add an extracted custom track folder into a new dynamic slot", !g_track_busy))
            ask_import_track_folder("extra");
    }
    note("Empty extra slots automatically enable as soon as you add a track here. Both native extra-slot mods and "
         "stock-slot replacers are supported — stock-slot replacers are auto-converted into isolated assets so none of "
         "the 19 stock tracks are overwritten. The patched f1ce.exe handles Lua menus and records dynamically without "
         "needing any Offline.luc override.");
}

void track_detail(Json& t, bool editable, int slot_num) {
    const std::string id = t.str("id");
    const std::string circuit = t.str("circuit_name");
    const std::string folder = t.str("folder");
    const Json* meta = A.season.tracks_meta.get(id);
    const bool custom = meta && meta->type == Json::OBJ;
    const bool extra = !is_stock_track(id);
    const std::string slot_label = slot_num > 0 ? ("Slot " + std::to_string(slot_num)) : "Slot";
    const std::string badge = extra ? ("SLOT " + std::to_string(slot_num)) : (custom ? "CUSTOM" : "STOCK");
    detail_header(circuit.empty() ? id : circuit,
                  slot_label + "   ·   " + id + (folder.empty() ? "" : "   ·   " + folder), badge);

    if (!A.season.stray_entities.empty()) {
        std::string list;
        for (size_t i = 0; i < A.season.stray_entities.size(); i++)
            list += (i ? ", " : "") + A.season.stray_entities[i];
        note("WARNING: This pack contains stray entities.bin outside DATABASE/ (" + list +
                 "). Remove those files and import custom tracks here so custom drivers are not overwritten in-game.",
             RED);
        ImGui::Dummy(ImVec2(0, 6 * S));
    }

    {
        Row row;
        if (extra) {
            if (row("rep_zip", "Replace Track (.zip)", Btn::PRIMARY,
                    "Replace this extra slot with another custom track .zip", !g_track_busy))
                ask_import_track_zip("extra", id);
            if (row("rep_dir", "Replace Track (Folder)", Btn::LIGHT,
                    "Replace this extra slot with an extracted custom track folder", !g_track_busy))
                ask_import_track_folder("extra", id);
            if (row("rem_ext", "Remove Extra Slot", Btn::LIGHT,
                    "Remove this extra track slot from TRACKS/, entities, and dynamics", !g_track_busy)) {
                const std::string mod_name = custom ? meta->str("name") : circuit;
                confirm("Remove extra track slot",
                        "Remove extra track \"" + (mod_name.empty() ? id : mod_name) + "\" (" + slot_label +
                            ", id " + id + ") from this pack?\n\nStock tracks, drivers, teams, cars, and other extra slots will stay untouched.",
                        "Remove", [id] { remove_extra_track_slot(id); });
            }
        } else {
            if (row("imp_zip", "Import Track (.zip)", Btn::PRIMARY,
                    "Import a custom track .zip (native track.json or legacy mod)", !g_track_busy))
                ask_import_track_zip();
            if (row("imp_dir", "Import Track (Folder)", Btn::LIGHT,
                    "Import an extracted custom track folder", !g_track_busy))
                ask_import_track_folder();
            if (custom && row("rev_trk", "Revert to Stock", Btn::LIGHT,
                              "Remove custom track files for this slot and restore stock track data", !g_track_busy)) {
                const std::string mod_name = meta->str("name");
                confirm("Revert track to stock",
                        "Remove custom track \"" + (mod_name.empty() ? id : mod_name) + "\" from slot " + id +
                            " and restore the original track data?\n\nDrivers, teams, cars, and other custom tracks will stay untouched.",
                        "Revert", [id] { revert_track_slot(id); });
            }
        }
    }

    if (custom) {
        std::string info = (extra ? "Extra track mod: " : "Installed mod: ") + meta->str("name");
        if (!meta->str("version").empty()) info += " v" + meta->str("version");
        if (!meta->str("author").empty()) info += " by " + meta->str("author");
        if (const Json* files = meta->get("files"); files && files->type == Json::ARR)
            info += "   ·   " + std::to_string(files->a.size()) + " file(s) in TRACKS/" + meta->str("slot_folder") + "/";
        note(info);
    } else if (extra) {
        note("Dynamic extra circuit slot loaded from DATABASE/offline.wad/entities.bin.");
    } else {
        note("Stock track slot. Use Import Track (.zip or Folder) to install a custom track into its target slot "
             "(merges only the track record into DATABASE/entities.json and DATABASE/offline.wad/entities.bin).");
    }

    if (editable) {
        group_title("Track information", "Metadata stored in DATABASE/entities.json (Save and Build after editing)");
        Grid g = grid_begin(3, 220);
        const std::string p = "tracks|" + id + "|";
        record_field(g, p, t, "circuit_name", "Circuit name");
        record_field(g, p, t, "short_name", "Short name");
        record_field(g, p, t, "city", "City");
        record_field(g, p, t, "gp_name", "Grand Prix");
        record_field(g, p, t, "official_gp_name", "Official GP name");
        nationality_field(g, t);
        record_field(g, p, t, "laps", "Laps");
        record_field(g, p, t, "length_km", "Length (km)");
        record_field(g, p, t, "first_gp_year", "First GP year");
        grid_end(g);
    } else {
        group_title(extra ? "Track info" : "Stock track info",
                    "This pack has no DATABASE/entities.json yet; importing a track creates it automatically.");
        note(t.str("gp_name") + "   ·   " + t.str("city") + " (" + t.str("nationality") + ")   ·   " +
             fmt(t.get("laps")) + " laps   ·   " + fmt(t.get("length_km")) + " km");
    }
}

// ---------------------------------------------------------------- season calendar (1..24 rounds)
constexpr int kMinCalendarRounds = 1;
constexpr int kMaxCalendarRounds = 24;

void calendar_page() {
    auto& cal = A.season.calendar;
    const auto& stock_cal = A.season.stock_calendar;
    if (cal.empty()) {
        if (stock_cal.size() == 18) cal = stock_cal;
        else {
            empty_page("Calendar data not available for this pack");
            return;
        }
    }
    if ((int)cal.size() > kMaxCalendarRounds) cal.resize(kMaxCalendarRounds);

    int n_rounds = (int)cal.size();
    const bool is_custom = stock_cal.size() == 18 && cal != stock_cal;
    const std::string hdr_badge = std::to_string(n_rounds) + " / " + std::to_string(kMaxCalendarRounds) + " ROUNDS";
    detail_header("Season calendar",
                  n_rounds == 18
                      ? "18-round race order for Career Mode and World Championship (add/remove up to 24 for Career Mode)."
                      : "Custom " + std::to_string(n_rounds) + "-round calendar for Career Mode (new careers). Save and Build to apply.",
                  is_custom ? ("CUSTOM · " + hdr_badge) : ("2006 STOCK · " + hdr_badge));

    // Build selector list from all tracks in the pack (including Slot 19 and dynamic extra slots)
    const std::vector<Json*> tracks = rows_of(TRACKS);
    std::vector<std::string> track_ids, track_labels;
    std::map<std::string, int> id_to_idx;
    for (int k = 0; k < (int)tracks.size(); k++) {
        const std::string tid = tracks[k]->str("id");
        std::string name = tracks[k]->str("circuit_name");
        if (name.empty()) name = tracks[k]->str("short_name");
        if (name.empty()) name = tid;
        std::string label = "Slot " + std::to_string(k + 1) + " · " + name + " (" + tid + ")";
        if (!is_stock_track(tid)) label += " [Extra]";
        else if (tid == "Jerez") label += " [Slot 19]";
        id_to_idx[tid] = k;
        track_ids.push_back(tid);
        track_labels.push_back(label);
    }

    {
        Row row;
        if (row("add_round", "+ Add Round", Btn::PRIMARY,
                n_rounds < kMaxCalendarRounds
                    ? "Append a round to the Career calendar (maximum 24 races)"
                    : "Maximum 24 rounds reached",
                n_rounds < kMaxCalendarRounds)) {
            std::string pick = !track_ids.empty() ? track_ids.back() : (stock_cal.empty() ? "" : stock_cal[0]);
            for (const std::string& tid : track_ids) {
                if (std::find(cal.begin(), cal.end(), tid) == cal.end()) {
                    pick = tid;
                    break;
                }
            }
            if (!pick.empty()) {
                cal.push_back(pick);
                mark_dirty();
                log("calendar: added round " + std::to_string(cal.size()) + " (" + pick + ")");
            }
        }
        if (row("reset_cal", "Reset to 2006 Order", Btn::LIGHT,
                "Restore all 18 rounds to the original 2006 Grand Prix order", is_custom)) {
            cal = stock_cal;
            mark_dirty();
            log("calendar: reset to 2006 order (Save and Build to apply)");
            toast("Calendar reset to 2006 order");
        }
    }
    ImGui::Dummy(ImVec2(0, 6 * S));
    note("Any track in this pack — including Slot 19 (Jerez) and dynamic extra slots (Slots 20+) — can be added, removed, "
         "or reordered (1–24 races, Career Mode applies on New Career). 18-round calendars also update World Championship "
         "(DATABASE/calendar.txt).");

    // Check for duplicates
    std::map<std::string, int> counts;
    for (const std::string& tid : cal) counts[tid]++;
    std::string dups;
    for (const auto& [tid, cnt] : counts)
        if (cnt > 1) dups += (dups.empty() ? "" : ", ") + tid + " (x" + std::to_string(cnt) + ")";
    if (!dups.empty()) {
        ImGui::Dummy(ImVec2(0, 4 * S));
        note("NOTE: Duplicate track(s) selected: " + dups +
                 ". Career Mode's Track History map keeps one entry per unique circuit.",
             RED);
    }

    // Add and Reset can resize the calendar during this frame.
    n_rounds = (int)cal.size();
    const auto& previews = A.season.calendar_dates;
    static const std::vector<std::string> empty_dates;
    const auto& round_dates = !cal.empty() && cal.size() <= previews.size()
                                  ? previews[cal.size() - 1] : empty_dates;
    if (round_dates.size() != cal.size())
        note("Dates unavailable. Check that Content Manager and its tools match.", RED);

    ImGui::Dummy(ImVec2(0, 8 * S));
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float avail_w = ImGui::GetContentRegionAvail().x;
    const float badge_w = 56 * S;
    const float date_w = 62 * S;
    const float btn_w = 56 * S;
    const float rem_w = 34 * S;
    const float status_w = 72 * S;
    const float gap = 6 * S;
    const float combo_w = std::max(200 * S, avail_w - badge_w - date_w - btn_w * 2 - rem_w - status_w - gap * 6 - 16 * S);
    const float row_h = 40 * S;

    int remove_idx = -1;
    for (int i = 0; i < n_rounds; i++) {
        ImGui::PushID(i);
        const ImVec2 p = ImGui::GetCursorScreenPos();
        const ImU32 bg = (i % 2 == 0) ? LIGHT : PANEL;
        dl->AddRectFilled(p, ImVec2(p.x + avail_w, p.y + row_h - 3 * S), bg);

        const std::string& cur_id = cal[i];
        const bool is_dup = counts[cur_id] > 1;
        const bool is_extra = !is_stock_track(cur_id);
        const bool is_jerez = cur_id == "Jerez";
        const bool is_custom_mod = A.season.tracks_meta.has(cur_id);
        const bool changed_from_stock = i >= (int)stock_cal.size() || cur_id != stock_cal[i];

        // Round badge
        const std::string rbadge = "R" + std::to_string(i + 1);
        const ImU32 badge_col = is_dup ? RED : changed_from_stock ? RED_DARK : G(56);
        const ImVec2 bp0(p.x + 6 * S, p.y + 6 * S), bp1(p.x + badge_w, p.y + row_h - 9 * S);
        const ImVec2 q[4] = {ImVec2(bp0.x + 5 * S, bp0.y), ImVec2(bp1.x, bp0.y),
                             ImVec2(bp1.x - 5 * S, bp1.y), ImVec2(bp0.x, bp1.y)};
        dl->AddConvexPolyFilled(q, 4, badge_col);
        text(dl, F.black, 14,
             ImVec2(bp0.x + (badge_w - 6 * S - text_w(F.black, 14, rbadge)) / 2, bp0.y + 4 * S),
             WHITE, rbadge);

        // Date label
        text(dl, F.semi, 13, ImVec2(p.x + badge_w + gap, p.y + 10 * S), GREY,
             i < (int)round_dates.size() ? round_dates[i] : "");

        // Track selector combo
        const float cx = p.x + badge_w + date_w + gap * 2;
        const float cy = p.y + 4 * S;
        const float ch = row_h - 11 * S;
        ImGui::SetCursorScreenPos(ImVec2(cx, cy));
        int sel = id_to_idx.count(cur_id) ? id_to_idx[cur_id] : -1;
        const std::string shown = sel >= 0 ? track_labels[sel] : (cur_id + " [Missing]");
        if (ImGui::InvisibleButton("track_combo", ImVec2(combo_w, ch))) ImGui::OpenPopup("track_list");
        const bool hv = ImGui::IsItemHovered(), open = ImGui::IsPopupOpen("track_list");
        dl->AddRectFilled(ImVec2(cx, cy), ImVec2(cx + combo_w, cy + ch),
                          is_dup ? tint(232) : open ? BODY : hv ? G(232) : G(244));
        dl->AddRectFilled(ImVec2(cx, cy + ch - 2 * S), ImVec2(cx + combo_w, cy + ch),
                          is_dup ? RED : open ? RED : G(190));
        dl->PushClipRect(ImVec2(cx, cy), ImVec2(cx + combo_w - 24 * S, cy + ch), true);
        text(dl, F.medium, 14, ImVec2(cx + 8 * S, cy + (ch - 14 * S) / 2 - 1 * S), INK, shown);
        dl->PopClipRect();
        const float ax = cx + combo_w - 15 * S, ay = cy + ch / 2;
        dl->AddTriangleFilled(ImVec2(ax - 4.5f * S, ay - 2.5f * S), ImVec2(ax + 4.5f * S, ay - 2.5f * S),
                              ImVec2(ax, ay + 3.5f * S), RED);

        const float pop_w = std::max(combo_w, 360 * S);
        const float disp_h = ImGui::GetIO().DisplaySize.y;
        const float margin = 8 * S;
        const float below = std::max(0.0f, disp_h - (cy + ch) - margin);
        const float above = std::max(0.0f, cy - margin);
        const bool open_above = below < 220 * S && above > below;
        const float max_h = std::clamp(open_above ? above : below, 120 * S, 360 * S);
        ImGui::SetNextWindowPos(open_above ? ImVec2(cx, cy) : ImVec2(cx, cy + ch),
                                ImGuiCond_Always, open_above ? ImVec2(0.0f, 1.0f) : ImVec2(0.0f, 0.0f));
        ImGui::SetNextWindowSizeConstraints(ImVec2(combo_w, 0), ImVec2(pop_w, max_h));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(4 * S, 4 * S));
        if (ImGui::BeginPopup("track_list")) {
            static std::string filter;
            const bool appearing = ImGui::IsWindowAppearing();
            if (appearing) filter.clear();
            const bool has_filter = track_labels.size() > 10;
            if (has_filter) {
                if (appearing) ImGui::SetKeyboardFocusHere();
                input_text("##tfilter", filter, pop_w - 8 * S, "Type to filter");
            }
            const std::string fl = lower(filter);
            int visible_cnt = 0;
            for (const auto& lbl : track_labels)
                if (fl.empty() || lower(lbl).find(fl) != std::string::npos) visible_cnt++;
            const float filter_h = has_filter ? (34 * S) : 0.0f;
            const float list_h = std::min(std::max(1, visible_cnt) * (28 * S) + 4 * S,
                                          std::max(60 * S, max_h - filter_h - 10 * S));
            ImGui::BeginChild("##track_scroll", ImVec2(pop_w - 8 * S, list_h), false);
            ImGui::PushFont(F.semi, 14 * S);
            for (int k = 0; k < (int)track_labels.size(); k++) {
                if (!fl.empty() && lower(track_labels[k]).find(fl) == std::string::npos) continue;
                ImGui::PushID(k);
                if (ImGui::Selectable(track_labels[k].c_str(), k == sel, 0, ImVec2(0, 24 * S))) {
                    if (cal[i] != track_ids[k]) {
                        cal[i] = track_ids[k];
                        mark_dirty();
                    }
                    ImGui::CloseCurrentPopup();
                }
                if (k == sel && appearing) ImGui::SetScrollHereY(0.5f);
                ImGui::PopID();
            }
            ImGui::PopFont();
            ImGui::EndChild();
            ImGui::EndPopup();
        }
        ImGui::PopStyleVar();

        // Up / Down / Remove buttons
        const float ux = cx + combo_w + gap;
        ImGui::SetCursorScreenPos(ImVec2(ux, p.y + 3 * S));
        if (button("up", "Up", Btn::LIGHT, btn_w, nullptr, i > 0, "Move this round earlier")) {
            std::swap(cal[i], cal[i - 1]);
            mark_dirty();
        }
        const float dx = ux + btn_w + gap;
        ImGui::SetCursorScreenPos(ImVec2(dx, p.y + 3 * S));
        if (button("down", "Down", Btn::LIGHT, btn_w, nullptr, i + 1 < n_rounds, "Move this round later")) {
            std::swap(cal[i], cal[i + 1]);
            mark_dirty();
        }
        const float rx = dx + btn_w + gap;
        ImGui::SetCursorScreenPos(ImVec2(rx, p.y + 3 * S));
        if (button("rem", "-", Btn::LIGHT, rem_w, nullptr, n_rounds > kMinCalendarRounds,
                   "Remove this round from the Career calendar")) {
            remove_idx = i;
        }

        // Status tag
        const float sx = rx + rem_w + gap + 4 * S;
        const std::string tag = is_extra ? "EXTRA" : is_jerez ? "SLOT 19" : is_custom_mod ? "CUSTOM"
                                : (i >= (int)stock_cal.size()) ? "ADDED" : changed_from_stock ? "MOVED" : "STOCK";
        const ImU32 tag_col = is_extra ? RED : is_jerez ? RED_DARK : (is_custom_mod || changed_from_stock) ? INK : GREY;
        text(dl, F.xbold, 12, ImVec2(sx, p.y + 11 * S), tag_col, tag);

        ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + row_h));
        ImGui::Dummy(ImVec2(avail_w, 0));
        ImGui::PopID();
    }

    if (remove_idx >= 0 && (int)cal.size() > kMinCalendarRounds) {
        cal.erase(cal.begin() + remove_idx);
        mark_dirty();
    }
}
}  // namespace

// ---------------------------------------------------------------- rows of the season
std::string row_id(const Json& r) { return r.str("id"); }
std::string team_name(const Json& t) {
    const std::string n = t.str("name");
    return n.empty() ? t.str("id") : n;
}
Json* find_row(const char* section, const std::string& id) {
    Json* rows = A.season.ents.get(section);
    if (!rows) return nullptr;
    for (Json& r : rows->a)
        if (r.str("id") == id) return &r;
    return nullptr;
}
std::vector<std::pair<Json*, std::string>> seats(const std::vector<std::string>& team_ids) {
    std::vector<std::pair<Json*, std::string>> v;
    if (Json* ts = A.season.ents.get("teams"))
        for (Json& t : ts->a)
            if (contains(team_ids, t.str("id"))) {
                v.push_back({&t, "driver1"});
                v.push_back({&t, "driver2"});
            }
    return v;
}
std::vector<Json*> rows_of(int section) {
    std::vector<Json*> v;
    const Season& s = A.season;
    if (section == TEAMS || section == CLASSIC || section == RIMS) {
        if (Json* ts = A.season.ents.get("teams"))
            for (Json& t : ts->a) {
                const std::string id = t.str("id");
                if (!contains(s.known_teams, id)) continue;
                const bool race = contains(s.race_teams, id);
                if (section == RIMS || (section == TEAMS) == race) v.push_back(&t);
            }
    } else if (section == DRIVERS || section == EXTRA) {
        if (Json* ds = A.season.ents.get("drivers"))
            for (Json& d : ds->a)
                if (contains(s.race_drivers, d.str("id")) == (section == DRIVERS)) v.push_back(&d);
    } else if (section == TRACKS) {
        if (Json* ts = A.season.ents.get("tracks"); ts && !ts->a.empty()) {
            for (Json& t : ts->a) v.push_back(&t);
        } else if (A.season.stock_tracks.type == Json::ARR) {
            for (Json& t : A.season.stock_tracks.a) v.push_back(&t);
        }
    }
    return v;
}

const char* section_name(int s) { return NAMES[s]; }
bool section_visible(int s) {
    const PackRef* p = pack();
    if (!p) return false;
    return p->season ? s != HELMETS && s != LIVERY : s == HELMETS || s == LIVERY;
}
void forms_reset() { g_fields.clear(); }
bool forms_valid(std::string* what) {
    for (const auto& [k, st] : g_fields)
        if (st.invalid) {
            if (what) *what = st.label + ": \"" + st.buf + "\" is not a valid value";
            return false;
        }
    return true;
}

void page_keys(int s) {
    const ImGuiIO& io = ImGui::GetIO();
    if (io.WantTextInput || ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopup)) return;
    const int d = ImGui::IsKeyPressed(ImGuiKey_DownArrow) ? 1 : ImGui::IsKeyPressed(ImGuiKey_UpArrow) ? -1 : 0;
    const int page = ImGui::IsKeyPressed(ImGuiKey_PageDown) ? 8 : ImGui::IsKeyPressed(ImGuiKey_PageUp) ? -8 : 0;
    if (!d && !page) return;
    if (io.KeyAlt && d) {
        if (s == TEAMS || s == DRIVERS) move(s, d);
        return;
    }
    std::vector<std::string> ids;
    if (s == STEERING) ids = A.season.steering_teams;
    else if (s == CREW) ids = A.season.crew_teams;
    else if (s == PREVIEW || s == CALENDAR) return;   // (its own list / controls)
    else if (s == AUDIO && g_audio_mode == 0)
        for (const Json& m : g_music.items.a) ids.push_back(m.str("file"));
    else if (s == AUDIO && g_audio_mode == 2)
        ids = A.season.race_teams;
    else if (s == AUDIO && g_audio_mode == 3)
        ids = engine_editor_ids();
    else if (s == AUDIO) {
        for (const char* kind : {"drivers", "teams", "tracks"})
            if (const Json* list = g_com.data.get(kind))
                for (const Json& e : list->a)
                    ids.push_back(std::string(kind[0] == 'd' ? "d:" : kind[1] == 'e' ? "t:" : "r:") + e.str("id"));
        ids.push_back("o:other");
    }
    else {
        for (const Json* r : rows_of(s)) ids.push_back(r->str("id"));
        if (s == TRACKS) ids.push_back(kAddExtraTrackId);
    }
    if (ids.empty()) return;
    const int at = (int)(std::find(ids.begin(), ids.end(), A.sel[s]) - ids.begin());
    const int n = std::clamp((at >= (int)ids.size() ? 0 : at) + d + page, 0, (int)ids.size() - 1);
    A.sel[s] = ids[n];
    g_scroll_list = true;
}

void page(int s, float x0, float y0, float x1, float y1) {
    if (s != AUDIO) music_stop();   // (a preview stops when the section is left)
    if (s != AUDIO || g_audio_mode != 3) engine_editor_stop();
    if (s == HELMETS) return helmets_page(x0, y0, x1, y1);
    if (s == LIVERY) return livery_page(x0, y0, x1, y1);
    if (!season_open()) return;
    if (s == PREVIEW) return preview_page(x0, y0, x1, y1);
    if (s == AUDIO) return audio_page(x0, y0, x1, y1);
    if (s == POINTS) {
        if (detail_begin("points", x0, y0, x1, y1)) points_page();
        return detail_end();
    }
    if (s == CALENDAR) {
        if (detail_begin("calendar", x0, y0, x1, y1)) calendar_page();
        return detail_end();
    }
    const float lw = std::clamp((x1 - x0) * 0.22f, 230 * S, 320 * S), gap = 22 * S;
    std::vector<ListRow> rows;
    std::vector<std::string> ids;
    std::function<void()> buttons;
    const char* help = nullptr;
    if (s == STEERING || s == CREW) {
        for (const std::string& t : s == CREW ? A.season.crew_teams : A.season.steering_teams) {
            const Json* r = find_row("teams", t);
            if (s == CREW && t == "Shared") rows.push_back({"Shared", "garage parts of no team"});
            else rows.push_back({r ? team_name(*r) : t, t});
            ids.push_back(t);
        }
    } else {
        // the classic cars' drivers, for the Extra Drivers list (many have the same name)
        std::map<std::string, std::string> classic_cars;
        if (s == EXTRA)
            for (const Json* t : rows_of(CLASSIC)) classic_cars[t->str("driver1")] = team_name(*t);
        int track_idx = 0;
        for (const Json* r : rows_of(s)) {
            const std::string id = r->str("id");
            ids.push_back(id);
            if (s == DRIVERS) {
                std::string n = r->str("display_name");
                rows.push_back({n.empty() ? id : n, id, fmt(r->get("car_number"))});
            } else if (s == EXTRA) {
                auto e = EXTRA_DRIVERS.find(id);
                const std::string who = e != EXTRA_DRIVERS.end() ? e->second : classic_cars.count(id) ? classic_cars[id] : id;
                rows.push_back({who, r->str("display_name") + "   (" + id + ")"});
            } else if (s == TRACKS) {
                track_idx++;
                std::string n = r->str("circuit_name");
                if (n.empty()) n = r->str("short_name");
                const bool custom = A.season.tracks_meta.has(id);
                const bool extra = !is_stock_track(id);
                if (extra)
                    rows.push_back({n.empty() ? id : n, "Extra · " + id, "Slot " + std::to_string(track_idx)});
                else
                    rows.push_back({n.empty() ? id : n, "Slot " + std::to_string(track_idx) + " · " + id,
                                    custom ? "Custom" : "Stock"});
            } else {
                rows.push_back({team_name(*r), id});
            }
        }
        if (s == TRACKS) {
            ids.push_back(kAddExtraTrackId);
            rows.push_back({"+ Slot " + std::to_string(track_idx + 1) + " (Empty)", "Add an extra track", "Empty"});
        }
    }
    if (s == TEAMS) {
        buttons = [s] {
            Row row;
            if (row("up", "Move up", Btn::LIGHT, "Alt+Up")) move(s, -1);
            if (row("down", "Move down", Btn::LIGHT, "Alt+Down")) move(s, 1);
        };
        help = "Order of the teams in the menus and the pit lane. Save and Build to apply.";
    } else if (s == DRIVERS) {
        buttons = [s] {
            Row row;
            if (row("up", "Up", Btn::LIGHT, "Move up (Alt+Up)")) move(s, -1);
            if (row("down", "Down", Btn::LIGHT, "Move down (Alt+Down)")) move(s, 1);
            if (row("arrange", "By team", Btn::LIGHT, "Arrange by team: driver 1 and driver 2 of the first team, ...")) arrange_drivers();
        };
        help = "Order of the 22 race drivers on the entry list, and in the standings before the first race. Save and Build to apply.";
    } else if (s == CLASSIC) {
        help = "The classic cars: their order is fixed, their drivers are in the Extra Drivers tab.";
    } else if (s == CREW) {
        help = "Each team's pit crew and its parts of the pit garages: edit the pictures, then Build.";
    } else if (s == EXTRA) {
        help = "The drivers who are not on the entry list: the player, the classic cars' drivers, the safety car and the ghost car. Their order is fixed.";
    } else if (s == TRACKS) {
        buttons = [] {
            Row row;
            if (row("imp_zip_l", "Import ZIP", Btn::PRIMARY, "Import a custom track .zip", !g_track_busy))
                ask_import_track_zip();
            if (row("imp_dir_l", "Folder", Btn::LIGHT, "Import an extracted custom track folder", !g_track_busy))
                ask_import_track_folder();
            if (row("ext_zip_l", "+ Extra ZIP", Btn::LIGHT,
                    "Add a custom track .zip as a new extra slot (without replacing stock tracks)", !g_track_busy))
                ask_import_track_zip("extra");
        };
        help = "Import custom tracks or add dynamic extra slots without touching drivers or teams.";
    }
    const int sel = left_list(s, rows, ids, x0, y0, x0 + lw, y1, buttons, help);
    if (!detail_begin("detail", x0 + lw + gap, y0, x1, y1)) return detail_end();
    if (s == STEERING) {
        if (ids.empty()) {
            empty_page("This pack was made before the steering wheels");
            if (button("addsteer", "Add the steering wheels", Btn::PRIMARY))
                confirm("Steering wheels", std::string("Add the steering wheels to this pack now (textures") + (A.models ? ", and the 3D models" : "") + ")?",
                        "Add", [] {
                            std::vector<std::string> a = {"steering", pack()->path};
                            if (A.models) a.push_back("--models");
                            run_task(a, [] { reload_pack(); });
                        });
        } else if (sel >= 0) {
            steering_detail(ids[sel]);
        }
        return detail_end();
    }
    if (s == CREW) {
        if (ids.empty()) {
            empty_page("This pack has no pit crew pictures");
        } else if (sel >= 0) {
            ImGui::PushID(ids[sel].c_str());
            crew_detail(ids[sel]);
            ImGui::PopID();
        }
        return detail_end();
    }
    if (s == TRACKS && sel >= 0 && ids[sel] == kAddExtraTrackId) {
        extra_slot_empty_detail(sel + 1);
        return detail_end();
    }
    const char* sec_key = s == DRIVERS || s == EXTRA ? "drivers" : s == TRACKS ? "tracks" : "teams";
    Json* r = sel >= 0 ? find_row(sec_key, ids[sel]) : nullptr;
    bool track_editable = (r != nullptr);
    if (!r && s == TRACKS && sel >= 0 && A.season.stock_tracks.type == Json::ARR) {
        for (Json& t : A.season.stock_tracks.a)
            if (t.str("id") == ids[sel]) { r = &t; break; }
    }
    if (!r) {
        empty_page(ids.empty() ? "Nothing in this pack" : "Choose a row on the left");
    } else {
        ImGui::PushID(ids[sel].c_str());
        if (s == TEAMS || s == CLASSIC) team_detail(s, *r);
        else if (s == DRIVERS || s == EXTRA) driver_detail(s, *r);
        else if (s == RIMS) rims_detail(*r);
        else if (s == TRACKS) track_detail(*r, track_editable, sel + 1);
        ImGui::PopID();
    }
    detail_end();
}
}  // namespace cm
