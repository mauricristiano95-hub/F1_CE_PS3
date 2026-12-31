// System dialogs drawn over the game, in place of the PS3's own UI: the save data list (choose, create, overwrite and
// delete saves, as the console and RPCS3 show it). A dialog is laid out with Dear ImGui and rasterised on the CPU into
// a window-sized image, which the renderer blends over each presented frame.
#pragma once
#include "ppu_runtime.h"

#include <functional>
#include <string>
#include <vector>

struct ImDrawList;
struct ImFont;

namespace overlay {
// ---- renderer side (the RSX thread, once per presented frame)
struct DirtyRect {
    u32 x = 0, y = 0, w = 0, h = 0;
};
struct Image {
    u32 w = 0, h = 0;
    const u32* px = nullptr;   // premultiplied RGBA8 (bytes R, G, B, A), top row first
    u64 serial = 0;            // changes whenever the pixels do
    const DirtyRect* dirty = nullptr;
    u32 dirty_count = 0;       // 0 = upload full image
};
// Runs the open dialog for this frame (input, layout, drawing). False: nothing to draw.
bool frame(u32 win_w, u32 win_h, Image* out);
// Draws a picture of its own with Dear ImGui (buttons.cpp: the game's button icons): straight RGBA8, top row first.
struct ImageFonts { ImFont *bold, *semi; };
using ImageDraw = std::function<void(ImDrawList*, const ImageFonts&)>;
void draw_image(u32 w, u32 h, const ImageDraw& draw, std::vector<u32>& out);
// The game reads a released pad while this is true: a dialog has the input (and until its buttons are let go).
bool input_captured();
// Toggles the on-screen FPS counter (also enabled at launch with F1CE_SHOW_FPS=1; F3 in-game).
void toggle_fps();
// Toggles the on-screen Fastest Lap / AI vs Player timing pill (F1CE_SHOW_LAPTIMES=1; F4 in-game).
void toggle_laptimes();
// Cycles the 22-car Timing Tower (F1CE_TIMING_TOWER=0/1/2: Off / Auto on sector / Always on; F8 in-game).
void toggle_timing_tower();
// Toggles the Pre-race Weather Forecast card (F1CE_WEATHER_FORECAST=1; F12 in-game).
void toggle_weather_forecast();
// Toggles the 2006 TV Race Classification 2-column graphic (F1CE_TV_CLASSIFICATION; Shift+F8 in-game).
void toggle_tv_classification();
// A short line of text at the top of the window for a while (e.g. the display gamma while F10 changes it). Any thread.
void show_note(const std::string& text, u64 duration_us = 2000000);
// Black over the whole game picture while on (the launcher's START QUICK RACE hides the boot screens until the race
// loads); dialogs stay above it. Turns itself off after 40 s on.
void set_cover(bool on);

// ---- Steward / Penalty notification banner (hle_penalties.cpp): top-center toast or persistent Drive-Through notice
enum class PenaltySeverity { Info, Warning, FinalWarning, DriveThrough, Serving, Served, BlackFlag };
struct PenaltyBanner {
    bool active = false;
    PenaltySeverity severity = PenaltySeverity::Info;
    std::string title;
    std::string subtitle;
    u64 expires_at_us = 0;   // 0 = persistent until cleared/replaced; else auto-hide at time_usec() >= expires_at_us
};
void set_penalty_banner(const PenaltyBanner& b);   // (any thread)

// ---- On-track MFD overlay (hle_mfd.cpp): integrated Car MFD (Pit Tyre, Brake Bias, TC, ABS, Fuel) or quick Pit Tyre card
struct MfdState {
    bool visible = false;
    bool menu_mode = false;  // true = 6-row Integrated MFD menu; false = 4-way quick Pit Tyres card
    int cursor = 0;          // 0=PIT TYRE, 1=BRAKE BIAS, 2=TRACTION, 3=ABS, 4=FUEL, 5=WING
    int tyre_code = 0;       // 0=AUTO, 1=HARD, 2=SOFT, 3=INTER, 4=WET
    std::string tyre_label;  // AUTO / HARD / SOFT / INTER / WET
    std::string fuel_label;  // AUTO or total tank target for automatic pit service.
    std::string bias_label;  // e.g. "BAL 56%" or "BAL (2/3)"
    std::string tc_label;    // e.g. "LOW (45%)" or "OFF"
    bool tc_on = false;
    bool abs_on = false;
    bool wing_repair = false; // true = force front-wing repair on next pit stop
    std::string note;        // brief action subtitle / 2007 tyre rule hint while expanded
    u64 popup_until_us = 0;  // expanded card until this timestamp; then collapses to pit tyre badge if != AUTO
    // Optional keyboard-only TC/ABS quick toast (F6 / F7)
    std::string aid_tag;     // "TC" or "ABS"
    std::string aid_val;     // e.g. "OFF", "LOW (25%)", "ON"
    bool aid_green = false;
    u64 aid_until_us = 0;
};
void set_mfd_state(const MfdState& s);   // (any thread)

// ---- save data dialogs: called on the game's save threads, they block until the player answers
struct SaveEntry {
    std::string dir, title, subtitle, detail;
    s64 mtime = 0;               // seconds since the epoch (0: new data)
    u64 size = 0;                // bytes
    std::vector<u8> icon_png;    // ICON0.PNG
    bool is_new = false;         // the "new data" item
};
enum class SaveMode { Save, Load, Delete };
constexpr int UNAVAILABLE = -2;   // no dialog can be shown (nothing presents frames, or F1CE_SAVE_UI=0)
// The chosen entry, -1 when cancelled, or UNAVAILABLE. Save mode asks before overwriting an existing entry and Delete
// mode before deleting one; "No" goes back to the list.
int save_list(SaveMode mode, const std::vector<SaveEntry>& entries, int focus);
// A message with an OK button. False: no dialog can be shown (it returns at once).
bool message(const std::string& text);

// ---- Advanced Replay Mode bar (hle_replay.cpp): drawn while no dialog is up; it never takes the pad. The mouse
// shows it (moving over the window), seeks (a click or drag on the timeline) and plays / pauses (the symbol).
struct ReplayBar {
    bool active = false;   // a replay plays with the director on: the mouse may show the bar
    bool shown = false;    // shown for the pad (a director button was pressed lately)
    bool paused = false;
    float pos = 0, length = 0;   // seconds
    std::string speed, driver, camera;
};
void set_replay_bar(const ReplayBar& bar);   // (any thread)
struct ReplayBarInput {
    float seek = -1;            // a click on the timeline: the fraction of its length (0..1), -1 none
    bool toggle_pause = false;  // a click on the play / pause symbol
};
ReplayBarInput take_replay_input();   // what the mouse asked since the last call (and clears it)

// ---- Photo Mode's panel (hle_photo.cpp): tabs, rows with values and sliders, the controls. While it is active none of the
// race graphics above are drawn. The mouse picks tabs and rows and drags sliders.
struct PhotoPanel {
    struct Row {
        std::string name, value;
        float frac = -1;       // slider position 0..1, -1: a choice (arrows) or an action
        bool action = false;
    };
    bool active = false;       // Photo Mode is on
    bool environment = false;  // it is Environment Mode: its title, state and controls
    bool saved = true;         //   nothing changed since the environment was loaded or saved
    bool shown = false;        // the panel is, too
    bool keyboard = false;     // hints for the keyboard rather than the pad
    bool capturing = false;    // a picture is being taken or written
    int tab = 0, sel = 0;
    std::vector<std::string> tabs;
    std::vector<Row> rows;
    float progress = 0;        // of the multiple exposure, 1 = finished
};
void set_photo_panel(const PhotoPanel& p);   // (any thread)
struct PhotoPanelInput {
    int tab = -1;          // a clicked tab
    int row = -1;          // a clicked row, with either
    float frac = -1;       //   the slider's new position, or
    int dir = 0;           //   the next (+1) or previous (-1) choice, +1 for an action
    bool over = false;     // the mouse is over the panel (its left button does not turn the camera)
};
PhotoPanelInput take_photo_input();
std::string driver_code(u32 entity);   // "HAM": of a race car's entity, "" when unknown
}  // namespace overlay
