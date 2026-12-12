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
                                      {"engine", "peak_torque_nm", "Peak torque (Nm)"}, {"engine", "rev_limit_rad_s", "Rev limit (rad/s)"},
                                      {"engine", "failure_rates", "Failure rates"}, {"gearbox", "ratios", "Gear ratios"}};
const std::map<std::string, std::string> EXTRA_DRIVERS = {{"playerdriver", "Player"}, {"scdriver", "Safety car"}, {"ghostdriver", "Ghost car"}};
const char* USED_LEGEND =
    "Where the game uses each picture: \"in game\" = the car in races and time trials; \"garage\" = the car in the menus "
    "(driver select garage). The garage car shows the race car's base paint and has its own copy of the sponsor decals "
    "(Build updates both); LOD = low-detail versions for distant cars. Specular / reflection map: where the paint shines "
    "(white = reflective, black = matte); the cars that had one reflectivity all over get a white mask, which Build adds to "
    "the car once it is edited.";
const char* NAMES[SECTIONS] = {"TEAMS", "DRIVERS", "RIMS & TYRES", "STEERING WHEELS", "PIT CREWS & GARAGE",
                               "CLASSIC CARS", "EXTRA DRIVERS", "DRIVER PREVIEWS", "POINTS", "PLAYER HELMETS", "LIVERY EDITOR"};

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

// ---------------------------------------------------------------- layout pieces
void detail_header(const std::string& title, const std::string& sub, const std::string& badge = {}) {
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
              const std::function<void()>& buttons = nullptr, const char* help = nullptr) {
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
    if (help) bottom_h += text_h(F.medium, 13, help, x1 - x0) + 10 * S;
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
// buttons side by side
struct Row {
    bool first = true;
    bool operator()(const char* id, const std::string& label, Btn st = Btn::DARK, const char* tip = nullptr, bool enabled = true) {
        if (!first) ImGui::SameLine(0, 8 * S);
        first = false;
        return button(id, label, st, 0, nullptr, enabled, tip);
    }
};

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
        if (!mask.empty() && exists(mask) && !has(key))
            card({title, mask, "white = reflective (as the original car), black = matte; once edited, Build gives the livery this reflection map"});
        else if (!mask.empty() && exists(mask))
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
    group_title("Livery and pictures", USED_LEGEND);
    Row row;
    if (row("livery", "Open livery folder")) open_sub(t, "livery");
    if (row("model", "Open 3D model folder", Btn::DARK, "OBJ + glTF of this car for Blender (edit and Build to import)")) open_sub(t, "model");
    if (row("view3d", "3D view", Btn::PRIMARY, "The car as this pack's model files and pictures make it (updates when a file changes)"))
        view_3d(Model3D::CAR, t.str("id"));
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
         "change there changes every car listed. \"Blurred\" versions are drawn when the wheels spin fast. The garage car uses "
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
    for (const auto& [key, title] : {std::pair{"rim", "Rim"}, std::pair{"rim_blurred", "Rim, spinning (blurred)"}, std::pair{"rim_normal", "Rim normal map"}}) {
        const Json* r = info->get(key);
        if (!r) {
            card({title, "", ""});
            continue;
        }
        const std::string shared = names(r->get("shared"));
        card({title, pack_path(r->str("rel")), shared.empty() ? "Used by this car only" : "Shared with: " + shared});
    }
    std::vector<std::string> side;
    if (const Json* sv = info->get("side"))
        for (const Json& x : sv->a) side.push_back(x.s);
    std::string s0;
    for (const std::string& f : side)
        if (lower(f).find("blur0") != std::string::npos) { s0 = f; break; }
    if (s0.empty() && !side.empty()) s0 = side[0];
    const std::string users = names(info->get("side_users"));
    card({"Tyre sidewall", s0.empty() ? "" : pack_path(s0),
          side.empty() ? "" : std::to_string(side.size()) + " versions (Blur0-3); " + (users.empty() ? "Used by this car only" : "Shared with: " + users)});
    for (const auto& [key, title] : {std::pair{"tread_dry", "Tyre tread (dry)"}, std::pair{"tread_wet", "Tyre tread (wet)"}}) {
        const std::string f = info->str(key);
        card({title, f.empty() ? "" : pack_path(f), f.empty() ? "" : "shared by every car"});
    }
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
    else if (s == PREVIEW) return;   // (its own list)
    else
        for (const Json* r : rows_of(s)) ids.push_back(r->str("id"));
    if (ids.empty()) return;
    const int at = (int)(std::find(ids.begin(), ids.end(), A.sel[s]) - ids.begin());
    const int n = std::clamp((at >= (int)ids.size() ? 0 : at) + d + page, 0, (int)ids.size() - 1);
    A.sel[s] = ids[n];
    g_scroll_list = true;
}

void page(int s, float x0, float y0, float x1, float y1) {
    if (s == HELMETS) return helmets_page(x0, y0, x1, y1);
    if (s == LIVERY) return livery_page(x0, y0, x1, y1);
    if (!season_open()) return;
    if (s == PREVIEW) return preview_page(x0, y0, x1, y1);
    if (s == POINTS) {
        if (detail_begin("points", x0, y0, x1, y1)) points_page();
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
            } else {
                rows.push_back({team_name(*r), id});
            }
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
    Json* r = sel >= 0 ? find_row(s == DRIVERS || s == EXTRA ? "drivers" : "teams", ids[sel]) : nullptr;
    if (!r) {
        empty_page(ids.empty() ? "Nothing in this pack" : "Choose a row on the left");
    } else {
        ImGui::PushID(ids[sel].c_str());
        if (s == TEAMS || s == CLASSIC) team_detail(s, *r);
        else if (s == DRIVERS || s == EXTRA) driver_detail(s, *r);
        else if (s == RIMS) rims_detail(*r);
        ImGui::PopID();
    }
    detail_end();
}
}  // namespace cm
