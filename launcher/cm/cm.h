// The Content Manager (f1ce_content_manager): season packs and player helmet packs, the launcher's look (carbon bands,
// heavy italic Exo 2, red accents) for a mouse-and-keyboard editor. main.cpp: the window, packs, saving, tasks and
// dialogs; widgets.cpp: the look and the controls; pages.cpp: the sections; preview.cpp: the driver preview editor;
// livery.cpp: the player helmet livery editor; engine_editor.cpp, engine_set.cpp: the engine sound editor; model3d.cpp: the 3D models (viewer and editor).
// The Python side (tools/cm_backend.py, tools/season_pack.py): backend.cpp.
#pragma once
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include "../../third_party/imgui-1.93.0/imgui.h"
#include "json.h"

struct SDL_Window;
struct SDL_Renderer;
struct SDL_Texture;

namespace cm {
// ---------------------------------------------------------------- look (widgets.cpp)
struct Fonts { ImFont *black, *xbold, *semi, *medium; };
extern Fonts F;
extern float S;   // pixels per design unit (the display's scale times the zoom)
extern const ImU32 RED, RED_DARK, WHITE;   // (WHITE: text and marks on carbon or red, in both themes)
// the theme (light: a white body; dark: a dark grey one; the carbon bands stay): INK text, GREY dimmed, HELP
// descriptions, LIGHT / PANEL rows and boxes, BODY the background
extern ImU32 INK, GREY, HELP, LIGHT, PANEL, BODY;
void set_theme(bool dark);
bool dark_theme();
// a grey of the light theme's body as the theme shows it (dark: the same step from the dark body, inverted)
ImU32 G(int v, int alpha = 255);
ImU32 tint(int v);   // a red-tinted body grey (fields with a value that is not valid): light (255, v, v)
void carbon(ImDrawList* dl, ImVec2 a, ImVec2 b, float gloss);
void chrome(ImDrawList* dl, float x0, float x1, float y, bool top);
void chevron(ImDrawList* dl, ImVec2 o, float w, float h, ImU32 col);
void text(ImDrawList* dl, ImFont* f, float size, ImVec2 p, ImU32 col, const std::string& s, float wrap = 0);
float text_w(ImFont* f, float size, const std::string& s);
float text_h(ImFont* f, float size, const std::string& s, float wrap);
std::string upper(const std::string& s);
void checker(ImDrawList* dl, ImVec2 a, ImVec2 b, float cell);
void spinner(ImDrawList* dl, ImVec2 c, float r, ImU32 col);
void init_look(SDL_Renderer* r);
ImTextureRef tex(SDL_Texture* t);
SDL_Texture* logo_texture();

// ---------------------------------------------------------------- controls (widgets.cpp)
enum class Btn { PRIMARY, DARK, LIGHT, GHOST };
// a slanted button; w 0: as wide as its label. key: a key cap drawn on it ("F5")
bool button(const char* id, const std::string& label, Btn style = Btn::LIGHT, float w = 0, const char* key = nullptr,
            bool enabled = true, const char* tip = nullptr);
void tooltip(const char* tip);   // next to the mouse, now
void group_title(const std::string& title, const char* tip = nullptr);
void note(const std::string& t, ImU32 col = HELP);   // a wrapped grey paragraph
bool input_text(const char* id, std::string& s, float w, const char* hint = nullptr, bool invalid = false,
                ImGuiInputTextFlags flags = 0);
// a grid of labelled fields: begin, then one cell per field
struct Grid {
    float x0, y0, col_w, row_h, gap;
    int cols, n = 0;
    float y_end;
};
Grid grid_begin(int cols_max, float min_col_w, float row_h = 58);
void grid_cell(Grid& g);      // places the cursor for the next field
void grid_end(Grid& g);
bool field_text(const char* id, const std::string& label, std::string& buf, bool invalid, const std::string& err = {});
bool field_combo(const char* id, const std::string& label, const std::vector<std::string>& items, int& sel,
                 const std::string& shown = {});
// a colour swatch that opens a picker; on_edit after each change while it is open; true when a change is finished
// (the picker closed after edits)
bool colour_edit(const char* id, unsigned char c[3], float w, float h, const std::function<void()>& on_edit = {});
// a list of rows on the left; returns the clicked row (or -1)
struct ListRow { std::string text, sub, badge; bool dim = false; };
int list_rows(const char* id, const std::vector<ListRow>& rows, int sel, bool scroll_to_sel);

// ---------------------------------------------------------------- pictures (widgets.cpp)
struct Card {
    std::string title, path, note;
    bool replace = true;   // Replace / drop allowed
};
void card_grid_begin(float card_w, int multiple = 1);   // multiple: columns in multiples of it
void card(const Card& c);
void card_grid_end();
void replace_picture(const std::string& path, const std::string& src);   // a pack picture by another file (PNG / DDS)
void ask_replace_picture(const std::string& path);                        // the same, the file picked in a dialog
void viewer();            // the full picture over the window (opened by a click on a card)
// the 3D model viewer (model3d.cpp): a team's car or tyres, a driver's helmet, from the pack's model files
enum class Model3D { CAR, HELMET, TYRES };
// team id (car, tyres) or driver id (helmet); level: 0-2 a LOD, 3 the crash damage (car)
void open_model(Model3D kind, const std::string& id, int level = 0);
void model_viewer();
bool model_viewer_open();
bool model_viewer_settling();   // the smooth picture of a view that rests is still to be drawn
void open_viewer(const std::string& path, const std::string& title);
bool viewer_open();

// ---------------------------------------------------------------- dialogs (main.cpp)
struct Dialog {
    std::string title, text;
    std::vector<std::string> buttons{"OK"};   // [0]: the main one (Enter); the last: Esc
    std::function<void(int, const std::string&, bool)> done;   // button, text field, check box
    bool input = false;
    std::string value, input_label;
    std::string check_label;   // a check box when not empty
    bool check = false;
    bool danger = false;       // the main button in red
};
void dialog(Dialog d);
void message(const std::string& title, const std::string& text);
void confirm(const std::string& title, const std::string& text, const std::string& yes, std::function<void()> then);
void toast(const std::string& text);
void log(const std::string& text);
bool dialog_open();
// native file dialogs; the answer comes on the main thread ("" when cancelled)
void pick_file(const std::string& title, const std::vector<std::pair<std::string, std::string>>& filters,
               std::function<void(const std::string&)> done);
void save_file(const std::string& title, const std::string& name, const std::vector<std::pair<std::string, std::string>>& filters,
               std::function<void(const std::string&)> done);
void pick_folder(const std::string& start, std::function<void(const std::string&)> done);
// a dropped file over a rectangle of this frame: done(path) next frame
void drop_target(ImVec2 a, ImVec2 b, std::function<void(const std::string&)> done);
bool drop_hover(ImVec2 a, ImVec2 b);   // a file is being dragged over the window, above this rectangle

// ---------------------------------------------------------------- packs and the loaded data (main.cpp)
enum Section { TEAMS, DRIVERS, RIMS, STEERING, CREW, CLASSIC, EXTRA, PREVIEW, POINTS, AUDIO, TRACKS, CALENDAR, HELMETS, LIVERY, SECTIONS };
struct PackRef { std::string name, path; bool season; };
struct Season {
    Json ents, dyn, roles, figures, orig_drivers, orig_teams, rims;
    Json driver_pos, driver_pos_game;   // DATABASE/driver_positions.json (the game's values for the teams it lacks)
    Json engines, engine_own;           // DATABASE/engines.json {team: {onboard, outside}} (recording sets); the game's own
    Json tracks_meta;                   // TRACKS/tracks.json: custom tracks installed per slot id
    Json stock_tracks;                  // fallback stock track rows when pack has no DATABASE/entities.json yet
    std::vector<std::string> stock_track_ids;  // the 19 stock track slot ids (to distinguish dynamic extra slots)
    std::vector<std::string> calendar;         // 1..24-round season calendar (track ids)
    std::vector<std::vector<std::string>> calendar_dates;  // entry n-1 holds the n-round preview
    std::vector<std::string> stock_calendar;   // 18 stock 2006 GP track ids
    std::vector<std::string> stray_entities;   // any entities.bin outside DATABASE/ (e.g. MAPS/offline.wad/entities.bin)
    std::unordered_map<std::string, Json> files;   // template.json pictures: {"used": [...], "mask": true}
    std::vector<std::string> race_teams, race_drivers, steering_teams, crew_teams, known_teams, classic_models;
    bool has_template = false, specular_maps = false, rims_loading = false;
    std::string points, points_header;
};
struct App {
    std::string exe_dir, launcher_dir, game_dir, user_cfg;
    std::vector<PackRef> packs;
    int cur = -1;            // the open pack (index in packs)
    bool loading = false;
    Season season;
    std::vector<std::string> helmets;   // helmet pack: its designs (folders with Colour.png)
    bool dirty = false;
    int section = TEAMS;
    std::string sel[SECTIONS];   // the selected row's id, per section
    bool models = false;         // new season packs with 3D models
    std::vector<std::string> logs;
    std::string status = "READY";
    float progress = 0;          // 0..1, <0: working, no fraction yet
    bool task = false;
    std::string filter;          // the list filter
};
extern App A;
extern SDL_Window* g_window;
extern SDL_Renderer* g_renderer;

const PackRef* pack();
bool season_open();
std::string pack_path(const std::string& rel);   // <pack>/rel
std::string pack_rel(const std::string& path);   // the pack-relative path ("" outside), .dds read as .png
const Json* file_info(const std::string& path);  // template.json data of a pack picture
std::string usrdir();                            // the game's USRDIR ("" when the folder is not usable)
void refresh_packs();
void open_pack(int index, bool force = false);   // force: no unsaved-changes question
void reload_pack();
bool save();
void build();
// a season_pack.py task: args[0] is the command, the game folder goes after it; then() after success
void run_task(std::vector<std::string> args, std::function<void()> then = nullptr);
void request_rims();
void mark_dirty();

// ---------------------------------------------------------------- pages (pages.cpp, preview.cpp)
const char* section_name(int s);
bool section_visible(int s);
void page(int s, float x0, float y0, float x1, float y1);
void page_keys(int s);          // keyboard navigation of the section's list
void forms_reset();             // the open fields read their values again (the data changed under them)
bool forms_valid(std::string* what);   // no field holds a value that is not valid
void preview_page(float x0, float y0, float x1, float y1);
void preview_reset();           // another pack
void livery_page(float x0, float y0, float x1, float y1);   // the helmet livery editor (livery.cpp)
void livery_reset();            // another pack
bool livery_unsaved();          // layers edited after the last Save helmet
// the engine sound editor (engine_editor.cpp, a page of AUDIO)
bool engine_editor_save(std::string* err);   // the changed engines into the pack
void engine_editor_stop();      // what it plays (the page was left)
bool engine_editor_playing();
void engine_editor_reset();     // another pack
void engine_editor_quit();
// the season's rows
std::vector<Json*> rows_of(int section);
std::string row_id(const Json& r);
std::string team_name(const Json& t);
Json* find_row(const char* section, const std::string& id);
std::vector<std::pair<Json*, std::string>> seats(const std::vector<std::string>& team_ids);
}  // namespace cm
