// Launcher of the recompiled game: picks the options that are environment variables (README, "Debugging aids"), keeps
// them in f1ce_launcher.ini next to the executable and starts f1ce.exe. The game runs from the folder above build-win,
// the current folder of the old launch script: log and saves (ps3_data/) are relative to it.
// Four tabs: General (Graphics Preset, Video Settings and Game Settings), Quick Race Settings (settings that replace the game menu's,
// F1CE_QR_*), Steering Wheel (wheel_tab.cpp: the [wheel] section) and Developer Tools (debugging variables, each with
// its README description as a tooltip).
#include <windows.h>
#include <commctrl.h>
#include <uxtheme.h>
#include <shlobj.h>
#include <dxgi1_6.h>
#include <cpuid.h>

#include <algorithm>
#include <filesystem>
#include <list>
#include <string>
#include <vector>

#include "../runtime/self_decrypt.h"
#include "wheel_tab.h"

namespace {
struct Choice { const wchar_t* label; const wchar_t* value; };   // value nullptr: the variable stays unset

// sections: group boxes, stacked in the columns of their tab
struct Section { const wchar_t* title; int page, col; };
enum { PRESET, VIDEO, DETAIL, POST, REFLECT, GAME, DISPLAY, FRAMERATE, AA, QR_RACE, QR_RULES, DEV_LOG, DEV_TIMING, DEV_SPU, DEV_VALUES, DEV_RENDER, DEV_VALUES2 };
const Section g_sections[] = {
    {L"Graphics Preset", 0, 0}, {L"Video Settings", 0, 0}, {L"Detail", 0, 0}, {L"Post-processing", 0, 0}, {L"Reflections", 0, 0},
    {L"Game Settings", 0, 1}, {L"Display", 0, 1}, {L"Frame rate", 0, 1}, {L"Anti-aliasing", 0, 1},
    {L"Race", 1, 0}, {L"Rules", 1, 1},
    {L"Logging and profiling", 3, 0}, {L"Timing and threads", 3, 0}, {L"SPU and job manager", 3, 1},
    {L"Values (empty: unset)", 3, 1}, {L"Renderer", 3, 2}, {L"Captures and tests", 3, 2},
};
constexpr int PAGES = 4, WHEEL_PAGE = 2, DEV_PAGE = 3;
const int g_cols[PAGES] = {2, 2, 0, 3};   // (the wheel tab lays itself out)

struct Combo {
    const wchar_t* label;
    const wchar_t* env;
    std::vector<Choice> choices;
    int def;
    int section;
    const wchar_t* tip = nullptr;   // the label's and the box's tooltip
    HWND h = nullptr, label_h = nullptr;
};
struct Check {
    const wchar_t* label;
    const wchar_t* env;   // "--name": a command-line switch instead of a variable
    int section;
    // shown under the check box (General; text before a '|' is a warning, drawn bold red) or as its tooltip
    // (Developer Tools)
    const wchar_t* note = nullptr;
    const wchar_t* value = L"1";      // the variable's value when checked
    HWND h = nullptr;
};
struct Field {   // free text; empty leaves the variable unset
    const wchar_t* env;
    int section;
    const wchar_t* tip;
    HWND h = nullptr;
};

Combo g_combos[] = {
    {L"Renderer", L"F1CE_RENDERER", {{L"Vulkan", nullptr}, {L"OpenGL", L"opengl"}}, 0, VIDEO},
    // the GPUs found at start (add_gpus)
    {L"GPU", L"F1CE_GPU", {{L"Automatic (high performance)", nullptr}}, 0, VIDEO},
    {L"Internal resolution", L"F1CE_SCALE",
     {{L"720x480 (4:3, PS3 480p)", L"480p:4x3"}, {L"720x480 (16:9, PS3 480p)", L"480p"},
      {L"720x576 (4:3, PS3 576p)", L"576p:4x3"}, {L"720x576 (16:9, PS3 576p)", L"576p"}, {L"904x565 (16:10)", L"904x565"},
      {L"1280x720 (16:9, original)", nullptr}, {L"1280x800 (16:10)", L"1280x800"}, {L"1440x900 (16:10)", L"1440x900"},
      {L"1920x1080 (16:9)", L"1.5"}, {L"2560x1080 (21:9)", L"2560x1080"}, {L"2560x1440 (16:9)", L"2"},
      {L"3440x1440 (21:9)", L"3440x1440"}, {L"3840x1080 (32:9)", L"3840x1080"}, {L"3840x2160 (16:9)", L"3"},
      {L"5120x1440 (32:9)", L"5120x1440"}, {L"5120x2880 (16:9)", L"4"}}, 5, VIDEO},
    {L"Window size", L"F1CE_WINDOW",
     {{L"1280x720", nullptr}, {L"1600x900", L"1600x900"}, {L"1920x1080", L"1920x1080"}, {L"2560x1080 (21:9)", L"2560x1080"},
      {L"2560x1440", L"2560x1440"}, {L"3440x1440 (21:9)", L"3440x1440"}, {L"3840x1080 (32:9)", L"3840x1080"},
      {L"3840x2160", L"3840x2160"}, {L"5120x1440 (32:9)", L"5120x1440"}}, 0, DISPLAY},
    {L"Vertical sync", L"F1CE_VSYNC", {{L"On", nullptr}, {L"Off", L"0"}, {L"Adaptive", L"-1"}}, 0, FRAMERATE},
    // launcher only (not passed to the game): sets the options of PRESET_ENVS (g_presets); "Custom" keeps the
    // player's own values, saved in the ini's [custom preset] section
    {L"Preset", L"preset",
     {{L"Original (PS3)", L"original"}, {L"Low", L"low"}, {L"Medium", L"medium"}, {L"High", L"high"},
      {L"Custom", L"custom"}}, 0, PRESET,
     L"Sets anti-aliasing, shadows, reflections, textures, car detail, motion blur and heat haze in Video Settings; "
     L"changing one of them there makes it Custom (kept for the next time Custom is picked)."},
    {L"MSAA", L"F1CE_MSAA", {{L"Off", L"1"}, {L"2x", L"2"}, {L"4x (original)", nullptr}, {L"8x", L"8"}}, 2, AA},
    {L"Shadow map resolution", L"F1CE_SHADOW_RES",
     {{L"512x1024 (low)", L"0.5"}, {L"1024x2048 (original)", L"1"}, {L"Internal resolution", nullptr},
      {L"2048x4096 (high)", L"2"}}, 2, DETAIL},
    // reflections (runtime/hle_cubemap.cpp): live as the game does, static (drawn when a scene starts, then kept) or
    // off (a plain sheen); updates, resolution and distance are for live
    {L"Reflections", L"F1CE_REFLECTIONS", {{L"Live (original)", nullptr}, {L"Static", L"static"}, {L"Off (plain sheen)", L"0"}},
     0, REFLECT},
    // fewer reflection updates save CPU time (runtime/hle_cubemap.cpp)
    {L"Updates", L"F1CE_CUBE_HZ",
     {{L"30 per second (original)", nullptr}, {L"Every frame", L"0"}, {L"Every frame, 3 faces at a time", L"half"},
      {L"20 per second", L"20"}, {L"15 per second", L"15"}, {L"10 per second", L"10"}}, 0, REFLECT},
    // the cube map faces (256x256 targets), like the shadow maps (runtime/hle_aspect.cpp)
    {L"Resolution", L"F1CE_CUBE_RES",
     {{L"64x64 (very low)", L"0.25"}, {L"128x128 (low)", L"0.5"}, {L"256x256 (medium, original)", L"1"},
      {L"Internal resolution", nullptr}, {L"512x512 (high)", L"2"}}, 3, REFLECT},
    // the faces' far plane at most this far; Off: faces drawn once with a 0.2 m far plane (runtime/hle_cubemap.cpp)
    {L"Distance", L"F1CE_CUBE_DIST",
     {{L"Original", nullptr}, {L"200 m", L"200"}, {L"100 m", L"100"}, {L"50 m", L"50"}, {L"25 m", L"25"}}, 0, REFLECT},
    // mip levels left out of mipmapped textures (runtime/rsx_common.cpp tex_levels_dropped)
    {L"Texture resolution", L"F1CE_TEX_RES",
     {{L"High (original)", nullptr}, {L"Medium (half size)", L"1"}, {L"Low (quarter size)", L"2"}}, 0, DETAIL},
    // on the textures the game filters trilinearly (runtime/rsx_common.cpp tex_anisotropy)
    {L"Anisotropic filtering", L"F1CE_ANISO", {{L"Off (original)", nullptr}, {L"2x", L"2"}, {L"4x", L"4"}, {L"8x", L"8"}}, 0, DETAIL},
    // what the game draws (runtime/hle_gfxopts.cpp): the distances of the car models' detail levels (15, 25, 50 m)
    // and two effects it can do without
    {L"Car detail distance", L"F1CE_CAR_LOD",
     {{L"Near (x0.5, lighter)", L"0.5"}, {L"Original (15/25/50 m)", nullptr}, {L"Far (x2)", L"2"},
      {L"Very far (x4)", L"4"}, {L"LOD0 only", L"0"}}, 1, DETAIL},
    // the spectators (none in time trial sessions anyway)
    {L"Crowd", L"F1CE_CROWD", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, DETAIL},
    // the game's own post-effect switches; Post-processing Off clears all of them, motion blur and heat haze (the
    // others are greyed out then, update_enabled)
    {L"Post-processing", L"F1CE_POSTFX", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, POST},
    {L"Motion blur", L"F1CE_MOTION_BLUR", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, POST},
    {L"Bloom", L"F1CE_BLOOM", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, POST},
    {L"Light rays", L"F1CE_LIGHT_RAYS", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, POST},
    {L"Depth of field", L"F1CE_DOF", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, POST},
    {L"Heat haze behind the cars", L"F1CE_HEAT_HAZE", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, POST},
    // with "Up to 60 fps": a steady 30 on machines that cannot hold 60 (Steam Deck), with that mode's pacing
    // (runtime/hle_gcm.cpp pace_ticks)
    {L"60 fps mode cap", L"F1CE_FPS_CAP", {{L"None", nullptr}, {L"30 fps", L"30"}, {L"45 fps", L"45"}}, 0, FRAMERATE},
    // gamepad motors: update 02.00's DualShock 3 vibration ported to this version (runtime/hle_rumble.cpp)
    {L"Controller vibration", L"F1CE_RUMBLE",
     {{L"Off", L"0"}, {L"Light", L"50"}, {L"Normal", nullptr}, {L"Strong", L"150"}}, 2, GAME},
    // car handling (runtime/hle_handling.cpp): the pad's steering speed and a damper limit for kerb hits
    {L"Pad steering response", L"F1CE_STEER_RESPONSE", {{L"Responsive", nullptr}, {L"Direct", L"2"}, {L"Original", L"0"}},
     0, GAME,
     L"How fast the front wheels follow the stick (and the keyboard). Responsive: about three times the game's speed. "
     L"Direct: as fast as on a steering wheel. Original: the game's own. Steering wheels are not affected."},
    {L"Kerb handling", L"F1CE_KERBS", {{L"Improved low", nullptr}, {L"Improved high", L"2"}, {L"Original", L"0"}}, 0,
     GAME,
     L"Improved low: the suspension absorbs kerb hits, so an aggressive kerb no longer throws the car in the air and "
     L"spins it. Improved high: also no tyre grip while a wheel is off the ground, so a car that jumps a kerb no longer "
     L"twists in the air and spins on landing. Original: the game's own suspension."},
    // AI pace balancing and pit stop strategy variety (runtime/hle_ai.cpp)
    {L"AI pace", L"F1CE_AI_PACE",
     {{L"Original", nullptr}, {L"Balanced (Melbourne/Suzuka)", L"balanced"}, {L"Fast", L"fast"}}, 0, GAME,
     L"Balances weak AI circuits (Magny-Cours, Bahrain, Hungary, Nürburgring, etc.) up to the Melbourne and Suzuka "
     L"benchmark by lifting under-baked corner speeds at track load. Fast: raises cornering pace on all circuits."},
    {L"AI pace scale", L"F1CE_AI_PACE_SCALE",
     {{L"90% (-10% slower)", L"0.90"},
      {L"91% (-9%)", L"0.91"},
      {L"92% (-8%)", L"0.92"},
      {L"93% (-7%)", L"0.93"},
      {L"94% (-6%)", L"0.94"},
      {L"95% (-5%)", L"0.95"},
      {L"96% (-4%)", L"0.96"},
      {L"97% (-3%)", L"0.97"},
      {L"98% (-2%)", L"0.98"},
      {L"99% (-1%)", L"0.99"},
      {L"100% (Default)", nullptr},
      {L"101% (+1%)", L"1.01"},
      {L"102% (+2%)", L"1.02"},
      {L"103% (+3%)", L"1.03"},
      {L"104% (+4%)", L"1.04"},
      {L"105% (+5%)", L"1.05"},
      {L"106% (+6%)", L"1.06"},
      {L"107% (+7%)", L"1.07"},
      {L"108% (+8%)", L"1.08"},
      {L"109% (+9%)", L"1.09"},
      {L"110% (+10% faster)", L"1.10"}}, 10, GAME,
     L"Fine-tunes AI cornering speed and simulated practice/qualifying times by a fixed percentage on top of Original, "
     L"Balanced, or Fast AI pace. 100% leaves the selected pace mode unchanged."},
    {L"AI qualifying pace", L"F1CE_AI_QUALI_SCALE",
     {{L"90% (-10% slower)", L"0.90"},
      {L"92% (-8%)", L"0.92"},
      {L"94% (-6%)", L"0.94"},
      {L"96% (-4%)", L"0.96"},
      {L"98% (-2%)", L"0.98"},
      {L"99% (-1%)", L"0.99"},
      {L"100% (Default)", nullptr},
      {L"101% (+1%)", L"1.01"},
      {L"102% (+2%)", L"1.02"},
      {L"103% (+3%)", L"1.03"},
      {L"104% (+4%)", L"1.04"},
      {L"105% (+5%)", L"1.05"},
      {L"106% (+6%)", L"1.06"},
      {L"108% (+8%)", L"1.08"},
      {L"110% (+10% faster)", L"1.10"}}, 6, GAME,
     L"Separate AI pace multiplier applied only in Practice and Qualifying (both live on-track cars and simulated "
     L"times), leaving Race pace untouched."},
    {L"AI race pace", L"F1CE_AI_RACE_SCALE",
     {{L"90% (-10% slower)", L"0.90"},
      {L"92% (-8%)", L"0.92"},
      {L"94% (-6%)", L"0.94"},
      {L"95% (-5%)", L"0.95"},
      {L"96% (-4%)", L"0.96"},
      {L"97% (-3%)", L"0.97"},
      {L"98% (-2%)", L"0.98"},
      {L"99% (-1%)", L"0.99"},
      {L"100% (Default)", nullptr},
      {L"101% (+1%)", L"1.01"},
      {L"102% (+2%)", L"1.02"},
      {L"104% (+4%)", L"1.04"},
      {L"106% (+6%)", L"1.06"},
      {L"108% (+8%)", L"1.08"},
      {L"110% (+10% faster)", L"1.10"}}, 8, GAME,
     L"Separate AI pace multiplier applied only during Races, leaving Qualifying and Practice untouched."},
    {L"AI fuel weight effect", L"F1CE_AI_FUEL_PACE",
     {{L"Off (original)", nullptr},
      {L"Mild (~1.5-2s full tank)", L"mild"},
      {L"Realistic (~2.5-3.5s full tank)", L"realistic"},
      {L"Strong (~4.0-5.0s full tank)", L"strong"}}, 0, GAME,
     L"Makes AI cars realistically slower on heavy fuel at the race start and right after refuelling, smoothly "
     L"regaining pace as their fuel tank empties through each stint."},
    {L"AI wet pace", L"F1CE_AI_WET_DROP",
     {{L"Original (PS3, -17%)", nullptr},
      {L"Realistic (-20%)", L"0.20"},
      {L"Balanced (-22%)", L"0.22"},
      {L"Cautious (-25%)", L"0.25"},
      {L"Very cautious (-30%)", L"0.30"}}, 0, GAME,
     L"Slows AI cornering in light and heavy rain to match human wet-tyre grip (retail only slows AI by 17% in full "
     L"heavy rain and skips slowdown above 288 km/h)."},
    {L"AI pit strategies", L"F1CE_AI_STRATEGIES",
     {{L"Original", nullptr},
      {L"Realistic variety (1/2/3-stop)", L"1"},
      {L"Realistic + Q3 surprise light fuel", L"2"}}, 0, GAME,
     L"Mixes 1-stop, 2-stop and 3-stop AI strategies across the grid in 50%/75%/100% races (in the original game, "
     L"100% races skip the strategy randomiser and give every AI team the same stop count). 'Q3 surprise light fuel' "
     L"also gives midfield/backmarker cars qualifying in the Top 6 a lighter 2/3-stop strategy."},
    {L"AI pit stop speed", L"F1CE_AI_PIT_SPEED",
     {{L"Original (PS3)", nullptr},
      {L"Faster (-0.7s)", L"0.7"},
      {L"Fast (-1.0s)", L"1.0"}}, 0, GAME,
     L"Shortens AI pit-box stop durations by 0.7 s or 1.0 s so AI pit stops stay competitive against fast human "
     L"interactive pit stops. Leaves the player's pit stop untouched."},
    {L"Tyre wear", L"F1CE_TYRE_WEAR",
     {{L"Original", nullptr},
      {L"Mild (1.5x + grip drop)", L"1.5"},
      {L"Medium (2.0x + grip drop)", L"2.0"},
      {L"Realistic (2.5x + grip drop)", L"1"},
      {L"High (3.5x)", L"2"}}, 0, GAME,
     L"Accelerates dry tyre wear (soft faster than hard) and increases end-of-stint grip drop for both player and AI "
     L"(1.5x is ideal for 50% scaled races; 2.0x-2.5x suits 100% races)."},
    {L"Soft tyre grip", L"F1CE_SOFT_GRIP",
     {{L"Off (original PS3)", nullptr},
      {L"Mild (+1.1% closer to Hard)", L"1.011"},
      {L"On (+2.1% balanced Soft pace)", L"1"}}, 0, GAME,
     L"Boosts Dry Soft peak grip for the Soft vs Hard speed/wear trade-off. Mild (+1.1%) narrows the gap by ~0.6-0.8 s "
     L"compared to On (+2.1%, ~4.4% above Hard)."},
    {L"Tyre compound rule", L"F1CE_TYRE_RULE",
     {{L"Original (2006)", nullptr},
      {L"2007+ (Soft + Hard mandatory)", L"2007"},
      {L"2006 Realistic (AI uses Soft & Hard)", L"2006"}}, 0, GAME,
     L"2006 Realistic gives AI Soft tyres in dry practice and qualifying and selects race tyres by stop count. "
     L"2007+ splits AI dry tyres across Soft and Hard and enforces the mandatory "
     L"two-compound rule for player and AI in dry races (automatically waived in wet races)."},
    {L"Soft tyre visuals", L"F1CE_SOFT_TYRE_VISUALS",
     {{L"Off (original)", nullptr},
      {L"2007-08 White groove (Soft)", L"2007"},
      {L"2009+ Green sidewall (Soft)", L"2009"},
      {L"2009+ Slicks + Green sidewall (Soft)", L"2009_slick"},
      {L"From Season Pack (custom)", L"pack"}}, 0, GAME,
     L"Visually distinguishes Dry Soft tyres from Dry Hard tyres per car (player, AI, and pit stops). "
     L"2007-08 paints the inner groove white on Soft tyres; 2009+ adds a green sidewall ring on Soft tyres "
     L"(optionally converting dry treads to smooth slicks on top of any pack). Custom loads pack *Soft*.gtf files."},
    {L"Dynamic weather", L"F1CE_WEATHER_DYN",
     {{L"Original (PS3)", nullptr},
      {L"Realistic (more showers)", L"realistic"},
      {L"Dramatic (frequent changes)", L"dramatic"}}, 0, GAME,
     L"Increases rain and mid-race dry/wet transition frequency (including 25%-50% races) while preserving track "
     L"climates and respecting fixed weather selections."},
    {L"Penalty system", L"F1CE_PENALTY_MODE",
     {{L"Original (PS3, rev limiter)", nullptr},
      {L"Drive-Through (2 warnings)", L"drivethrough"},
      {L"Strict Drive-Through (0 warnings)", L"strict"},
      {L"Warnings only (no slowdown)", L"warnings"}}, 0, GAME,
     L"Replaces on-track rev-limiter slowdowns with F1 Drive-Through penalties (2 warnings on minor cuts, 5 s Give Back "
     L"Time anti-exploit on blatant shortcuts, pit-lane pass-through within 3 laps, or Black Flag DQ)."},
    {L"Mechanical failures", L"F1CE_RELIABILITY",
     {{L"Original (PS3)", nullptr},
      {L"Original + Player (1x, Content Manager)", L"original_player"},
      {L"Realistic (2006 teams, 2-lap protection)", L"realistic"},
      {L"Realistic (2006 teams, no lap protection)", L"realistic_full"},
      {L"Dynamic (5-fault, fair 1.5x)", L"dynamic"},
      {L"High (dramatic)", L"high"}}, 0, GAME,
     L"Original + Player unlocks all 5 native PS3 failures for the player at 1x using dynamics.bin / Content Manager "
     L"rates. Realistic uses 2006 team odds (60% engine, 35% gearbox, 5% rear-wing). Dynamic boosts native/CM rates "
     L"equally (1.5x) for player and AI. High boosts failure rates strongly."},
    {L"Auto gearbox (broken gear)", L"F1CE_AUTO_GEAR_FIX",
     {{L"Original (PS3)", nullptr},
      {L"Anti-ping-pong hysteresis (auto only)", L"1"}}, 0, GAME,
     L"Adds a short hysteresis hold after automatic gearbox skips a broken intermediate gear (2nd-6th) so RPM can "
     L"stabilise instead of bouncing back and forth (e.g. 1st <-> 3rd). Leaves manual gearbox, AI cars, and 1st/7th "
     L"gear failures untouched."},
    {L"Oil stains", L"F1CE_OIL_STAINS",
     {{L"Original (PS3)", nullptr},
      {L"Fair (AI also loses grip)", L"fair"},
      {L"Off (no oil on track)", L"off"}}, 0, GAME,
     L"Controls oil slicks left on track after engine failures. Fair makes AI cars also lose tyre grip on oil. "
     L"Off prevents oil slicks from spawning while keeping engine smoke and retirements intact."},
    {L"On-track MFD", L"F1CE_ONTRACK_MFD",
     {{L"Off (original)", nullptr},
      {L"Integrated MFD (Tyres, Bias, TC, ABS, Fuel, Wing)", L"1"},
      {L"Quick D-Pad (Tyres only)", L"quick"},
      {L"Keyboard only (F5/F6/F7)", L"keyboard"}}, 0, GAME,
     L"On-track MFD while driving (menus/pause stay normal). Integrated MFD: 1st D-Pad tap opens the 6-row Car MFD "
     L"(Pit Tyre, Brake Bias, TC, ABS, Fuel, Wing), Up/Down selects, Left/Right adjusts. Quick D-Pad: 1-tap pit tyres. "
     L"Keyboard: F5 tyres, F6 TC, F7 ABS."},
    {L"Career mid-race save", L"F1CE_CAREER_SUSPEND",
     {{L"Off (original)", nullptr},
      {L"Enabled (experimental)", L"1"},
      {L"Enabled + auto-close after save", L"autoexit"}}, 0, GAME,
     L"Unlocks mid-race Save & Quit and Resume in Career mode, with host sidecar persistence for optional race states. "
     L"'Auto-close after save' closes the game cleanly once a mid-race save finishes so the next launch resumes cleanly."},
    {L"Engine telemetry (MFD)", L"F1CE_ENGINE_HUD",
     {{L"Off", nullptr},
      {L"Status (OK / Warning)", L"status"},
      {L"Debug (% to failure)", L"debug"}}, 0, GAME,
     L"Optional engine status line in the MFD footer. Status shows OK / WARN 75% / BLOWN without spoiling failures. "
     L"Debug shows % remaining to the rolled failure distance for testing mechanical reliability."},
    {L"Digital speedometer", L"F1CE_SHOW_SPEED",
     {{L"Off", nullptr},
      {L"km/h", L"kmh"},
      {L"mph", L"mph"}}, 0, FRAMERATE,
     L"Shows a clean digital speed readout next to the bottom-right tachometer while driving."},
    {L"22-car timing tower", L"F1CE_TIMING_TOWER",
     {{L"Off", nullptr},
      {L"On sector (auto)", L"1"},
      {L"Always on", L"2"}}, 0, FRAMERATE,
     L"Shows a 22-driver leaderboard with live gaps to your car (F1 06 style), either popping up "
     L"for ~8.5 s at each sector crossing or staying on screen. Press F8 in-game to cycle modes."},
    {L"Timing tower player label", L"F1CE_TIMING_TOWER_DRIVER",
     {{L"YOU", nullptr},
      {L"Driver code (e.g. RAI)", L"1"}}, 0, FRAMERATE,
     L"Choose whether your highlighted row in the 22-car timing tower displays YOU or the driver's 3-letter code."},
    {L"Timing tower rows", L"F1CE_TIMING_TOWER_ROWS",
     {{L"All (22)", nullptr},
      {L"15 rows", L"15"},
      {L"11 rows (half grid)", L"11"},
      {L"8 rows", L"8"},
      {L"5 rows", L"5"}}, 0, FRAMERATE,
     L"Maximum number of drivers shown in the timing tower without changing its width (shows a continuous window "
     L"centered around your car or watched driver). You can also drag the bottom edge in-game."},
    {L"Pre-race weather forecast", L"F1CE_WEATHER_FORECAST",
     {{L"Off", nullptr},
      {L"On (Pre-race + F12)", L"1"}}, 0, FRAMERATE,
     L"Shows the race's multi-phase weather forecast (Start / Mid / Late & rain risk) on the pre-race / grid "
     L"screen. Press F12 anytime in-session to toggle it."},
    {L"TV race classification", L"F1CE_TV_CLASSIFICATION",
     {{L"Off", nullptr},
      {L"Every 3 laps (Shift+F8)", L"3"},
      {L"Every 5 laps (Shift+F8)", L"5"},
      {L"Every 10 laps (Shift+F8)", L"10"},
      {L"Manual only (Shift+F8)", L"manual"}}, 0, FRAMERATE,
     L"Classic 2006 F1 TV broadcast bottom 2-column classification (8 drivers per page, cycling P1-8 / P9-16 / "
     L"P17-22 with Gaps & Pit Stops) appearing periodically every N laps or on demand with Shift+F8."},
    {L"TV classification duration", L"F1CE_TV_CLASSIFICATION_SECS",
     {{L"3s per page", L"3"},
      {L"5s per page (Default)", nullptr},
      {L"8s per page", L"8"},
      {L"10s per page", L"10"}}, 1, FRAMERATE,
     L"How long each 8-driver page (P1-8, P9-16, P17-22) of the 2006 TV race classification stays on screen."},
    // in-game cameras (runtime/hle_camera.cpp): the second TV pod camera of the view cycle as a broadcast T-cam, and
    // the right stick turning the chase cameras
    {L"Onboard TV camera", L"F1CE_TVCAM",
     {{L"On", nullptr}, {L"On, tune with the numpad", L"tune"}, {L"Off (original camera)", L"0"}}, 0, GAME,
     L"The second TV pod view of the camera cycle as a broadcast T-cam. Off: the game's own TV pod offset camera. "
     L"Tune: the numpad moves it, the values show on the console and are saved in tvcam_tune.ini."},
    {L"TV pod camera shake", L"F1CE_TVPOD_SHAKE", {{L"On (original)", nullptr}, {L"Off", L"0"}}, 0, GAME,
     L"The speed shake of both TV pod views of the camera cycle (also the onboard TV camera)."},
    {L"Chase cam look-around", L"F1CE_CAM_ORBIT", {{L"On", nullptr}, {L"Off", L"0"}}, 0, GAME,
     L"The right stick turns the chase cameras around the car."},
    // replay controls over the game's replay (runtime/hle_replay.cpp); off = the original replay, untouched
    {L"Advanced replay mode", L"F1CE_REPLAY_DIRECTOR", {{L"Off (original)", nullptr}, {L"On", L"1"}}, 0, GAME,
     L"In a replay: square play / pause, L2 / R2 slower / faster (1/4x to 8x), L1 / R1 the car watched, with a time "
     L"bar: click or drag its timeline to jump there. Circle the standard cameras (chase, TV pod, cockpit, nose...) on "
     L"that car. Sound off while paused. Triangle (replay camera) and select (TV mode) stay the game's."},
    // lighting of the track by session type, or a preset folder of ENVIRONMENTS (add_packs; runtime/hle_environment.cpp)
    {L"Race environment", L"F1CE_RACE_ENV", {{L"Early afternoon (original)", nullptr}, {L"Sunset", L"sunset"}, {L"Custom", L"custom"}}, 0,
     GAME, L"The light of races, Grands Prix and practice. The folders of ENVIRONMENTS are your own presets."},
    {L"Time Trial environment", L"F1CE_TT_ENV", {{L"Sunset (original)", nullptr}, {L"Early afternoon", L"afternoon"}, {L"Custom", L"custom"}},
     0, GAME, L"The light of Time Trial and tests. The folders of ENVIRONMENTS are your own presets."},
    // the offers at the start of a new career (runtime/career_start.cpp)
    {L"Career start", L"F1CE_CAREER_START",
     {{L"Living legend (very easy)", L"legend"}, {L"Famous driver (easy)", L"famous"},
      {L"Rising star (medium)", L"rising"}, {L"Pay driver (hard)", L"pay"},
      {L"Who are you? (very hard, original)", nullptr}}, 4, GAME,
     L"New careers only. Living legend: every team offers its first seat, no trial. Famous driver: every team offers "
     L"its second seat, no trial. Rising star: every team offers a trial for its second seat. Pay driver: Toro Rosso, "
     L"Super Aguri and Midland offer their second seat, no trial. Who are you?: the original, three trials."},
    // the button icons (runtime/buttons.cpp)
    {L"Buttons Style", L"F1CE_BUTTONS",
     {{L"Automatic", nullptr}, {L"Xbox", L"xbox"}, {L"PlayStation", L"playstation"}, {L"Nintendo Switch", L"switch"},
      {L"Keyboard", L"keyboard"}, {L"Steering wheel", L"wheel"}}, 0, GAME,
     L"The button icons in the game. Automatic: those of the controller in use."},
    // the game's language when its menu is skipped (F1CE_SKIP_INTRO); otherwise the one the menu starts on
    // (runtime/hle_boot.cpp)
    {L"Language", L"F1CE_LANGUAGE",
     {{L"English", nullptr}, {L"Français", L"french"}, {L"Deutsch", L"german"}, {L"Italiano", L"italian"},
      {L"Español", L"spanish"}, {L"Português", L"portuguese"}, {L"Suomi", L"finnish"}}, 0, GAME},
    // the folders of MODS next to the launcher, added at start (add_season_packs; runtime/mods.cpp)
    {L"Season pack (MODS folder)", L"F1CE_MOD_PACK", {{L"None (original game)", nullptr}}, 0, GAME},
    // the folders of PLAYER_HELMETS next to the launcher: the profile's helmet designs, over any season pack
    {L"Player helmets", L"F1CE_HELMET_PACK", {{L"Original", nullptr}}, 0, GAME},
    // Quick Race Settings (runtime/hle_quickrace.cpp): "Game menu" leaves the variable unset
    {L"Circuit", L"F1CE_QR_TRACK",
     {{L"Game menu", nullptr}, {L"Bahrain (Sakhir)", L"bahrain"}, {L"Malaysia (Sepang)", L"malaysia"},
      {L"Australia (Melbourne)", L"melbourne"}, {L"San Marino (Imola)", L"sanmarino"}, {L"Europe (Nürburgring)", L"nurburgring"},
      {L"Spain (Barcelona)", L"spain"}, {L"Monaco", L"monaco"}, {L"Great Britain (Silverstone)", L"silverstone"},
      {L"Canada (Montréal)", L"canada"}, {L"USA (Indianapolis)", L"indy"}, {L"France (Magny-Cours)", L"france"},
      {L"Germany (Hockenheim)", L"hockenheim"}, {L"Hungary (Budapest)", L"hungary"}, {L"Turkey (Istanbul)", L"istanbul"},
      {L"Italy (Monza)", L"monza"}, {L"China (Shanghai)", L"shanghai"}, {L"Japan (Suzuka)", L"suzuka"},
      {L"Brazil (Interlagos)", L"brazil"}}, 0, QR_RACE},
    {L"Driver", L"F1CE_QR_DRIVER",
     {{L"Game menu", nullptr}, {L"F. Alonso (Renault)", L"falonso"}, {L"G. Fisichella (Renault)", L"gfisichella"},
      {L"K. Räikkönen (McLaren)", L"kraikkonen"}, {L"J. Montoya (McLaren)", L"jmontoya"},
      {L"M. Schumacher (Ferrari)", L"mschumacher"}, {L"F. Massa (Ferrari)", L"fmassa"},
      {L"R. Schumacher (Toyota)", L"rschumacher"}, {L"J. Trulli (Toyota)", L"jtrulli"}, {L"M. Webber (Williams)", L"mwebber"},
      {L"N. Rosberg (Williams)", L"nrosberg"}, {L"R. Barrichello (Honda)", L"rbarrichello"}, {L"J. Button (Honda)", L"jbutton"},
      {L"D. Coulthard (Red Bull)", L"dcoulthard"}, {L"C. Klien (Red Bull)", L"cklien"},
      {L"N. Heidfeld (BMW Sauber)", L"nheidfeld"}, {L"J. Villeneuve (BMW Sauber)", L"jvilleneuve"},
      {L"T. Monteiro (MF1)", L"tmonteiro"}, {L"C. Albers (MF1)", L"calbers"}, {L"V. Liuzzi (Toro Rosso)", L"vliuzzi"},
      {L"S. Speed (Toro Rosso)", L"sspeed"}, {L"T. Sato (Super Aguri)", L"tsato"}, {L"Y. Ide (Super Aguri)", L"yide"}}, 0, QR_RACE},
    {L"Race distance", L"F1CE_QR_DISTANCE",
     {{L"Game menu", nullptr}, {L"10%", L"10"}, {L"20%", L"20"}, {L"30%", L"30"}, {L"50%", L"50"}, {L"75%", L"75"},
      {L"100%", L"100"}}, 0, QR_RACE},
    {L"Weather", L"F1CE_QR_WEATHER",
     {{L"Game menu", nullptr}, {L"Variable", L"variable"}, {L"Sunny", L"sunny"}, {L"Cloudy", L"cloudy"},
      {L"Light rain", L"lightrain"}, {L"Heavy rain", L"heavyrain"}}, 0, QR_RACE},
    {L"Opponent AI", L"F1CE_QR_AI", {{L"Game menu", nullptr}, {L"Easy", L"easy"}, {L"Medium", L"medium"}, {L"Hard", L"hard"}}, 0, QR_RACE},
    {L"Fuel use && tyre wear", L"F1CE_QR_FUEL",
     {{L"Game menu", nullptr}, {L"Off", L"off"}, {L"Scaled", L"scaled"}, {L"Realistic", L"realistic"}}, 0, QR_RULES},
    {L"Crash damage", L"F1CE_QR_DAMAGE", {{L"Game menu", nullptr}, {L"Off", L"0"}, {L"On", L"1"}}, 0, QR_RULES},
    {L"Component failure", L"F1CE_QR_FAILURES", {{L"Game menu", nullptr}, {L"Off", L"0"}, {L"On", L"1"}}, 0, QR_RULES},
    {L"Penalties", L"F1CE_QR_PENALTIES", {{L"Game menu", nullptr}, {L"Off", L"0"}, {L"On", L"1"}}, 0, QR_RULES},
    // Developer Tools
    {L"F1CE_PIN", L"F1CE_PIN", {{L"Default", nullptr}, {L"0: no pinning", L"0"}, {L"1: main PPU too", L"1"}}, 0, DEV_TIMING},
    // the AI drives the player's car, as after a black flag (runtime/hle_aidrive.cpp): F8 toggles it in a race
    {L"F1CE_AI_DRIVE", L"F1CE_AI_DRIVE",
     {{L"Off", nullptr}, {L"F8 toggles AI driving", L"key"}, {L"AI from the start (F8 toggles)", L"0"}}, 0, DEV_VALUES2},
};

// graphics presets: values of the PRESET_ENVS combos (nullptr: the default choice); the order of the "preset" combo,
// Custom last. Measured on the 1080p grid (2026-11-10): Low/Medium/Original within noise, High ~-9 fps in 60 fps mode
const wchar_t* const PRESET_KEY = L"preset";
const wchar_t* const PRESET_ENVS[] = {L"F1CE_MSAA",   L"F1CE_SHADOW_RES", L"F1CE_CUBE_HZ",     L"F1CE_CUBE_RES",
                                      L"F1CE_TEX_RES", L"F1CE_CAR_LOD",    L"F1CE_MOTION_BLUR", L"F1CE_HEAT_HAZE"};
constexpr int PRESET_N = sizeof(PRESET_ENVS) / sizeof(PRESET_ENVS[0]);
const wchar_t* const g_presets[][PRESET_N] = {
    {nullptr, L"1", nullptr, L"1", nullptr, nullptr, nullptr, nullptr},     // Original
    {L"2", L"0.5", L"15", L"0.5", L"2", L"0.5", L"0", L"0"},                // Low
    {L"2", L"1", L"20", L"1", L"1", nullptr, nullptr, nullptr},             // Medium
    {L"8", L"2", L"0", L"2", nullptr, L"2", nullptr, nullptr},              // High
};
constexpr int PRESET_CUSTOM = sizeof(g_presets) / sizeof(g_presets[0]);
const wchar_t* const CUSTOM_SECTION = L"custom preset";

Check g_checks[] = {
    {L"FXAA on the final image", L"F1CE_FXAA", AA},
    {L"Start in full screen (F11 toggles it)", L"F1CE_FULLSCREEN", DISPLAY},
    {L"Stretch to fill (window or screen) instead of keeping the aspect ratio", L"F1CE_STRETCH", DISPLAY},
    {L"Up to 60 fps (game speed unchanged)", L"F1CE_60FPS", FRAMERATE,
     L"Experimental:|flashing shadows, odd pit stop animations. Turn it off if anything goes wrong."},
    {L"Show FPS counter (F3 toggles it)", L"F1CE_SHOW_FPS", FRAMERATE},
    {L"Show fastest lap (F4 toggles it)", L"F1CE_SHOW_LAPTIMES", FRAMERATE},
    {L"Skip the language menu and the intro (start at Press Start)", L"F1CE_SKIP_INTRO", GAME},
    {L"Discord Rich Presence", L"F1CE_DISCORD_RPC", GAME},
    {L"No log file (keep it off when reporting a bug)", L"F1CE_NO_LOG", GAME},
    // Developer Tools: labels are the variables, the notes their tooltips (README, "Debugging aids")
    {L"--trace", L"--trace", DEV_LOG, L"Logs every HLE call and syscall (very slow)."},
    {L"F1CE_PROFILE", L"F1CE_PROFILE", DEV_LOG, L"Every few seconds: what each guest thread spends its time on."},
    {L"F1CE_THREAD_CPU", L"F1CE_THREAD_CPU", DEV_LOG, L"With the cpu: line every 5 s, the cores each thread used."},
    {L"F1CE_USLEEP_LOG", L"F1CE_USLEEP_LOG", DEV_LOG, L"sys_timer_usleep requests per second by size, and the callers of short ones."},
    {L"F1CE_SPU_DMA_STATS", L"F1CE_SPU_DMA_STATS", DEV_LOG, L"Every 10 s per SPU worker: DMA and atomic commands by workload, pc and command."},
    {L"F1CE_SPU_DMA_DIAG", L"F1CE_SPU_DMA_DIAG", DEV_LOG, L"Per-DMA diagnostics of the SPURS workloads (costs a shared atomic per DMA)."},
    {L"F1CE_TASK_DMA_LOG", L"F1CE_TASK_DMA_LOG", DEV_LOG, L"Logs each distinct DMA of the SPURS tasks once."},
    {L"F1CE_PM_SKIP_LOG", L"F1CE_PM_SKIP_LOG", DEV_LOG, L"Logs the job that follows 96+ skip entries of a job queue."},
    {L"F1CE_RUMBLE_LOG", L"F1CE_RUMBLE_LOG", DEV_LOG, L"Logs the player-car data that drives the gamepad vibration."},
    {L"F1CE_WHEEL_LOG", L"F1CE_WHEEL_LOG", DEV_LOG, L"Logs the steering wheel's reports, force commands and the forces sent to it."},
    {L"F1CE_DUMP_SHADERS", L"F1CE_DUMP_SHADERS", DEV_LOG, L"Writes the generated shaders (fp_<hash>.glsl, vp_<hash>.glsl)."},
    {L"F1CE_60FPS_NOHOLD", L"F1CE_60FPS_NOHOLD", DEV_TIMING, L"With 60 fps: a stopped car in a race is not held at 30 fps."},
    {L"F1CE_TICKS_FIXED", L"F1CE_TICKS_FIXED", DEV_TIMING, L"With 60 fps: exactly one tick per frame whatever the time."},
    {L"F1CE_SHAKE_FILTER=0", L"F1CE_SHAKE_FILTER", DEV_TIMING, L"With 60 fps: turns off the grid shake filter.", L"0"},
    {L"F1CE_SPIN_WAIT", L"F1CE_SPIN_WAIT", DEV_TIMING, L"Spinning waits as before 2026-11-06 (A/B comparisons)."},
    {L"F1CE_TASK_THREADS", L"F1CE_TASK_THREADS", DEV_TIMING, L"A new thread per SPURS task as before 2026-11-06."},
    {L"F1CE_PRIO=0", L"F1CE_PRIO", DEV_TIMING, L"All threads at normal priority as before 2026-11-06.", L"0"},
    {L"F1CE_SPURS_POLL", L"F1CE_SPURS_POLL", DEV_TIMING, L"Polls every SPURS workload continuously instead of only signalled ones."},
    {L"F1CE_PM_NATIVE=0", L"F1CE_PM_NATIVE", DEV_SPU, L"Job manager functions as SPU code instead of their native versions.", L"0"},
    {L"F1CE_PM_CHECK", L"F1CE_PM_CHECK", DEV_SPU, L"Every 64th native job manager call also runs interpreted on copies; logs differences."},
    {L"F1CE_SPU_NOAOT", L"F1CE_SPU_NOAOT", DEV_SPU, L"Interprets all SPU code."},
    {L"F1CE_SPU_NOCLUSTER", L"F1CE_SPU_NOCLUSTER", DEV_SPU, L"Single-block SPU translations only (no clusters)."},
    {L"F1CE_SPU_VERIFY", L"F1CE_SPU_VERIFY", DEV_SPU, L"Compares every SPU block with the LS before it runs (slower)."},
    {L"F1CE_SPU_NOIDIOM", L"F1CE_SPU_NOIDIOM", DEV_SPU, L"Runs the table-building SPU loops as translated."},
    {L"F1CE_SPU_NOFASTCULL", L"F1CE_SPU_NOFASTCULL", DEV_SPU, L"Geometry job transform and cull as translated, not native."},
    {L"F1CE_SPU_CULL_CHECK", L"F1CE_SPU_CULL_CHECK", DEV_SPU, L"Every 64th transform/cull also runs interpreted on copies; logs differences."},
    {L"F1CE_SPU_NOCULL", L"F1CE_SPU_NOCULL", DEV_SPU, L"Geometry jobs keep all triangles (fewer SPU, more renderer work)."},
    {L"F1CE_NO_LINEGEN", L"F1CE_NO_LINEGEN", DEV_SPU, L"SPU PUTLLC compares line data only (no write generation)."},
    {L"F1CE_SPU_BENCH", L"F1CE_SPU_BENCH", DEV_SPU, L"SPU interpreter benchmark and shufb self-test."},
    {L"F1CE_SYNC_COMPILE", L"F1CE_SYNC_COMPILE", DEV_RENDER, L"Links shader programs on the render thread."},
    {L"F1CE_NO_PRECOMPILE", L"F1CE_NO_PRECOMPILE", DEV_RENDER, L"Skips the start-up shader phase."},
    {L"F1CE_GL_FINISH", L"F1CE_GL_FINISH", DEV_RENDER, L"Waits for the GPU every frame (tells GPU-bound from CPU-bound)."},
    {L"F1CE_FIFO_VERIFY", L"F1CE_FIFO_VERIFY", DEV_RENDER, L"Re-reads each RSX command header shortly after it ran."},
    {L"F1CE_VK_VALIDATION", L"F1CE_VK_VALIDATION", DEV_RENDER, L"Vulkan validation layers (needs the Vulkan SDK)."},
    {L"F1CE_CUBE_SKIP", L"F1CE_CUBE_SKIP", DEV_RENDER, L"Never renders the reflection cube map (measurement only)."},
    {L"F1CE_TEX_CPU", L"F1CE_TEX_CPU", DEV_RENDER, L"Texture decoding on the CPU."},
    {L"F1CE_VTX_CPU", L"F1CE_VTX_CPU", DEV_RENDER, L"Vertex attributes converted on the CPU."},
    {L"F1CE_NO_IDX_ARENA", L"F1CE_NO_IDX_ARENA", DEV_RENDER, L"An element buffer per index list."},
    {L"F1CE_TEX_NOMEMO", L"F1CE_TEX_NOMEMO", DEV_RENDER, L"No per-unit texture memo."},
    {L"F1CE_TEX_NOSKIP", L"F1CE_TEX_NOSKIP", DEV_RENDER, L"Renderer cache off (to bisect rendering bugs)."},
    {L"F1CE_TEX_NOSTATIC", L"F1CE_TEX_NOSTATIC", DEV_RENDER, L"Renderer cache off (to bisect rendering bugs)."},
    {L"F1CE_VTX_NOCACHE", L"F1CE_VTX_NOCACHE", DEV_RENDER, L"Renderer cache off (to bisect rendering bugs)."},
    {L"F1CE_VTX_NOSTATIC", L"F1CE_VTX_NOSTATIC", DEV_RENDER, L"Renderer cache off (to bisect rendering bugs)."},
    {L"F1CE_VTX_NOSUBDATA", L"F1CE_VTX_NOSUBDATA", DEV_RENDER, L"Renderer cache off (to bisect rendering bugs)."},
    {L"F1CE_RAIN_SMOOTH=0", L"F1CE_RAIN_SMOOTH", DEV_RENDER, L"Screen rain drops without the 3x3 tent filter.", L"0"},
};

Field g_fields[] = {
    {L"F1CE_DISCORD_APP_ID", GAME, L"Numeric Application ID from https://discord.com/developers/applications (optional asset key: f1ce)."},
    {L"F1CE_SPU_DUMP_BLOCKS", DEV_VALUES, L"File: records SPU blocks without a translation (input of tools/spu_aot.py)."},
    {L"F1CE_HOST_PROFILE", DEV_VALUES, L"Seconds: then samples the SPU worker threads for 10 s (hottest host functions)."},
    {L"F1CE_SPU_PROFILE", DEV_VALUES, L"Seconds after the SPU workers start: samples workload and SPU pc every ms for 10 s."},
    {L"F1CE_SPURS_SPUS", DEV_VALUES, L"SPU worker threads (default 5; 6 works, 7 and 8 hang at boot)."},
    {L"F1CE_CPUS", DEV_VALUES, L"Runs on the first n logical processors only (8 = Steam Deck class)."},
    {L"F1CE_CUBE_FACES", DEV_VALUES, L"Reflection cube map faces rendered per frame, in turn (1-6, default 6)."},
    {L"F1CE_MAX_FRAMES_AHEAD", DEV_VALUES, L"Frames the PPU may queue ahead of the renderer (default 1)."},
    {L"F1CE_SKIP_FN", DEV_VALUES, L"Measurement only: these render functions (hex, comma separated) return at once."},
    {L"F1CE_DUMP_FRAMES", DEV_VALUES2, L"Saves every N-th frame as frame_*.argb (tools/frames_to_png.py)."},
    {L"F1CE_DUMP_WINDOW", DEV_VALUES2, L"Saves the window after presentation every n-th frame."},
    {L"F1CE_TRACE_FRAME", DEV_VALUES2, L"Logs every draw of frame n (program, target, state, textures)."},
    {L"F1CE_FLIP_LOG", DEV_VALUES2, L"<first>,<count>: per flip, displayed buffer and draws per render target."},
    {L"F1CE_MEM_DUMP", DEV_VALUES2, L"Input times (s,s,..): saves the data segment and user memory as mem_<s>.bin."},
    {L"F1CE_QUIT_AFTER_3D", DEV_VALUES2, L"Exits that many seconds after the first 3D scene (saves the last frame)."},
    {L"F1CE_INPUT", DEV_VALUES2, L"Scripted pad presses, e.g. 9:start,13:cross (seconds since start)."},
    {L"F1CE_INPUT_RECORD", DEV_VALUES2, L"File: records the player's input in F1CE_INPUT syntax."},
    {L"F1CE_AUDIO3D_HZ", DEV_VALUES2, L"Updates/s: each 3D sound source (volume, pan, Doppler) at most n times a second (30 = PS3)."},
    {L"F1CE_ENGINE_SND_HZ", DEV_VALUES2, L"Updates/s: each car's engine sound (grain engine) at most n times a second."},
};
// any other variables, NAME=value separated by spaces
const wchar_t* const EXTRA_KEY = L"extra";
HWND g_extra;

enum { ID_START = 100, ID_BROWSE, ID_QUIT, ID_TAB, WM_GAME_EXIT = WM_APP + 1 };
HWND g_path, g_main, g_tab, g_tips;
// the resizable window: the tab control scrolls inside g_view (above a bar with Start and Quit) when the window is
// smaller than the tabs' layout (pixels)
HWND g_view, g_start, g_quit;
int g_content_w, g_content_h, g_tab_w, g_tab_h, g_scroll_x, g_scroll_y;
std::vector<HWND> g_page[PAGES];   // the controls of each tab
HFONT g_font, g_bold;
std::wstring g_exe_dir, g_run_dir, g_ini;

std::wstring parent(const std::wstring& p) {
    size_t s = p.find_last_of(L"\\/");
    return s == std::wstring::npos ? p : p.substr(0, s);
}
std::wstring full_path(const std::wstring& p) {
    wchar_t b[MAX_PATH * 2];
    DWORD n = GetFullPathNameW(p.c_str(), MAX_PATH * 2, b, nullptr);
    return n ? std::wstring(b, n) : p;
}
bool is_file(const std::wstring& p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
std::wstring window_text(HWND h) {
    wchar_t b[MAX_PATH * 2];
    GetWindowTextW(h, b, MAX_PATH * 2);
    return b;
}
bool checked(const Check& c) { return SendMessageW(c.h, BM_GETCHECK, 0, 0) == BST_CHECKED; }

std::wstring mods_dir() { return g_exe_dir + L"\\MODS"; }
std::wstring helmets_dir() { return g_exe_dir + L"\\PLAYER_HELMETS"; }
std::wstring environments_dir() { return g_exe_dir + L"\\ENVIRONMENTS"; }

// one choice per folder of dir: the folder name is the pack's name and the variable's value
void add_packs(const wchar_t* env, const std::wstring& dir) {
    static std::list<std::vector<std::wstring>> lists;   // (the choices point into these)
    std::vector<std::wstring>& names = lists.emplace_back();
    namespace fs = std::filesystem;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(fs::path(dir), ec))
        if (e.is_directory(ec) && e.path().filename().wstring()[0] != L'.') names.push_back(e.path().filename().wstring());
    std::sort(names.begin(), names.end());
    for (Combo& c : g_combos)
        if (!wcscmp(c.env, env))
            for (const std::wstring& n : names) c.choices.push_back({n.c_str(), n.c_str()});
}

Combo* find_combo(const wchar_t* env) {
    for (Combo& c : g_combos)
        if (!wcscmp(c.env, env)) return &c;
    return nullptr;
}
int selection(const Combo& c) { return (int)SendMessageW(c.h, CB_GETCURSEL, 0, 0); }
const wchar_t* selected_value(const Combo& c) { return c.choices[selection(c)].value; }
Check* find_check(const wchar_t* env) {
    for (Check& c : g_checks)
        if (!wcscmp(c.env, env)) return &c;
    return nullptr;
}
// options that do nothing while another is set are greyed out (still saved and passed: the window size matters again
// after F11): the post effects while Post-processing is Off, the window size in full screen, the 60 fps mode cap
// without Up to 60 fps
void update_enabled() {
    const wchar_t* postfx = selected_value(*find_combo(L"F1CE_POSTFX"));
    const bool post_on = !postfx || wcscmp(postfx, L"0");
    for (const wchar_t* e : {L"F1CE_MOTION_BLUR", L"F1CE_BLOOM", L"F1CE_LIGHT_RAYS", L"F1CE_DOF", L"F1CE_HEAT_HAZE"}) {
        const Combo& c = *find_combo(e);
        EnableWindow(c.h, post_on);
        EnableWindow(c.label_h, post_on);
    }
    const Combo& window = *find_combo(L"F1CE_WINDOW");
    const bool windowed = !checked(*find_check(L"F1CE_FULLSCREEN"));
    EnableWindow(window.h, windowed);
    EnableWindow(window.label_h, windowed);
    const Combo& cap = *find_combo(L"F1CE_FPS_CAP");
    const bool fps60 = checked(*find_check(L"F1CE_60FPS"));
    EnableWindow(cap.h, fps60);
    EnableWindow(cap.label_h, fps60);
}

// one choice per GPU (DXGI adapter, software ones left out); the value is its PCI ids "vvvv:dddd" (hex), which the
// Vulkan renderer looks for (runtime/rsx_vk.cpp). OpenGL takes the GPU from Windows' graphics preference of f1ce.exe
// (set_gpu_preference), which names only the power-saving or the high-performance GPU: any other is Vulkan only.
struct Gpu { std::wstring label, value; int pref; };   // pref: Windows' GpuPreference, 1 power saving, 2 high performance
std::vector<Gpu> g_gpus;   // (the choices point into it)
void add_gpus() {
    IDXGIFactory6* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory6), (void**)&f))) return;   // (before Windows 10 1803)
    auto desc = [](IDXGIAdapter1* a) {
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        a->Release();
        return d;
    };
    auto first = [&](DXGI_GPU_PREFERENCE p) {
        IDXGIAdapter1* a = nullptr;
        return SUCCEEDED(f->EnumAdapterByGpuPreference(0, p, __uuidof(IDXGIAdapter1), (void**)&a)) ? desc(a).AdapterLuid : LUID{};
    };
    const LUID fast = first(DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE), low = first(DXGI_GPU_PREFERENCE_MINIMUM_POWER);
    auto same = [](LUID a, LUID b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; };
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        const DXGI_ADAPTER_DESC1 d = desc(a);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        wchar_t v[16];
        swprintf(v, 16, L"%04x:%04x", d.VendorId, d.DeviceId);
        if (std::any_of(g_gpus.begin(), g_gpus.end(), [&](const Gpu& g) { return g.value == v; })) continue;
        g_gpus.push_back({d.Description, v, same(d.AdapterLuid, fast) ? 2 : same(d.AdapterLuid, low) ? 1 : 0});
    }
    f->Release();
    if (g_gpus.size() > 1)
        for (Gpu& g : g_gpus) g.label += g.pref == 2 ? L" (high performance)" : g.pref == 1 ? L" (power saving)" : L" (Vulkan only)";
    for (const Gpu& g : g_gpus) find_combo(L"F1CE_GPU")->choices.push_back({g.label.c_str(), g.value.c_str()});
}

// Windows' per-application graphics preference (Settings > System > Display > Graphics): "GpuPreference=n;" in the
// value named after f1ce.exe under HKCU\Software\Microsoft\DirectX\UserGpuPreferences, the GPU OpenGL runs on.
// Automatic asks for the high-performance GPU but keeps a preference the player set there themselves; the one the
// launcher wrote last is remembered in the ini to tell them apart.
void set_gpu_preference(const std::wstring& exe) {
    const wchar_t* v = selected_value(*find_combo(L"F1CE_GPU"));
    int want = 2;
    for (const Gpu& g : g_gpus)
        if (v && g.value == v) want = g.pref;
    if (!want) return;
    HKEY k;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\DirectX\\UserGpuPreferences", 0, nullptr, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE, nullptr, &k, nullptr))
        return;
    wchar_t b[512] = {};
    DWORD size = sizeof(b) - sizeof(wchar_t), type = 0;
    std::wstring cur;
    if (!RegQueryValueExW(k, exe.c_str(), nullptr, &type, (BYTE*)b, &size) && type == REG_SZ) cur = b;
    const size_t at = cur.find(L"GpuPreference=");
    const int have = at == std::wstring::npos ? 0 : _wtoi(cur.c_str() + at + 14);
    if (!v && have && have != GetPrivateProfileIntW(L"game", L"gpu_preference", 0, g_ini.c_str())) {
        RegCloseKey(k);
        return;
    }
    if (have != want) {   // (the value's other entries are kept)
        const std::wstring entry = L"GpuPreference=" + std::to_wstring(want) + L";";
        if (at == std::wstring::npos) {
            cur += entry;
        } else {
            const size_t end = cur.find(L';', at);
            cur.replace(at, end == std::wstring::npos ? std::wstring::npos : end + 1 - at, entry);
        }
        RegSetValueExW(k, exe.c_str(), 0, REG_SZ, (const BYTE*)cur.c_str(), DWORD((cur.size() + 1) * sizeof(wchar_t)));
    }
    RegCloseKey(k);
    WritePrivateProfileStringW(L"game", L"gpu_preference", std::to_wstring(want).c_str(), g_ini.c_str());
}
// selects the choice with this value (nullptr: the unset one); unknown values leave the selection alone
void select_value(Combo& c, const wchar_t* v) {
    for (size_t i = 0; i < c.choices.size(); i++)
        if (v ? c.choices[i].value && !wcscmp(c.choices[i].value, v) : !c.choices[i].value) {
            SendMessageW(c.h, CB_SETCURSEL, i, 0);
            return;
        }
}
bool is_preset_option(HWND h) {
    for (const wchar_t* e : PRESET_ENVS)
        if (find_combo(e)->h == h) return true;
    return false;
}
// the preset the current options match, else PRESET_CUSTOM
int matching_preset() {
    for (int p = 0; p < PRESET_CUSTOM; p++) {
        bool same = true;
        for (int i = 0; i < PRESET_N && same; i++) {
            const wchar_t *v = selected_value(*find_combo(PRESET_ENVS[i])), *pv = g_presets[p][i];
            same = v && pv ? !wcscmp(v, pv) : v == pv;
        }
        if (same) return p;
    }
    return PRESET_CUSTOM;
}
// custom values: "" for the unset choice (a missing key: never saved)
void save_custom() {
    for (const wchar_t* e : PRESET_ENVS) {
        const wchar_t* v = selected_value(*find_combo(e));
        WritePrivateProfileStringW(CUSTOM_SECTION, e, v ? v : L"", g_ini.c_str());
    }
}
void apply_preset(int p) {
    if (p < PRESET_CUSTOM) {
        for (int i = 0; i < PRESET_N; i++) select_value(*find_combo(PRESET_ENVS[i]), g_presets[p][i]);
        return;
    }
    wchar_t b[64];
    for (const wchar_t* e : PRESET_ENVS)
        if (GetPrivateProfileStringW(CUSTOM_SECTION, e, L"?", b, 64, g_ini.c_str()), wcscmp(b, L"?"))
            select_value(*find_combo(e), b[0] ? b : nullptr);
}

void load_settings() {
    wchar_t b[MAX_PATH * 2];
    std::wstring def = full_path(parent(g_exe_dir) + L"\\..\\F1_CE_PS3_og\\PS3_GAME");
    GetPrivateProfileStringW(L"game", L"path", def.c_str(), b, MAX_PATH * 2, g_ini.c_str());
    SetWindowTextW(g_path, b);
    for (Combo& c : g_combos) {
        GetPrivateProfileStringW(L"options", c.env, L"", b, MAX_PATH * 2, g_ini.c_str());
        int sel = c.def;
        for (size_t i = 0; i < c.choices.size(); i++)
            if (c.choices[i].value && !wcscmp(c.choices[i].value, b)) sel = (int)i;
        SendMessageW(c.h, CB_SETCURSEL, sel, 0);
    }
    // the Static reflections check box before the Reflections combo (2026-11-17)
    GetPrivateProfileStringW(L"options", L"F1CE_REFLECTIONS", L"", b, MAX_PATH * 2, g_ini.c_str());
    if (!b[0] && GetPrivateProfileIntW(L"options", L"F1CE_CUBE_STATIC", 0, g_ini.c_str()))
        SendMessageW(find_combo(L"F1CE_REFLECTIONS")->h, CB_SETCURSEL, 1, 0);
    {   // a named preset whose options were changed in the ini (or an ini from before presets) shows what matches
        Combo& preset = *find_combo(PRESET_KEY);
        if (selection(preset) != PRESET_CUSTOM && matching_preset() != selection(preset))
            SendMessageW(preset.h, CB_SETCURSEL, matching_preset(), 0);
        if (selection(preset) == PRESET_CUSTOM) save_custom();   // (what Custom gives back after trying a preset)
    }
    for (Check& c : g_checks)
        SendMessageW(c.h, BM_SETCHECK, GetPrivateProfileIntW(L"options", c.env, 0, g_ini.c_str()) ? BST_CHECKED : BST_UNCHECKED, 0);
    for (Field& f : g_fields) {
        GetPrivateProfileStringW(L"developer", f.env, L"", b, MAX_PATH * 2, g_ini.c_str());
        SetWindowTextW(f.h, b);
    }
    GetPrivateProfileStringW(L"developer", EXTRA_KEY, L"", b, MAX_PATH * 2, g_ini.c_str());
    SetWindowTextW(g_extra, b);
    wheeltab::load(g_ini);
}

void save_settings() {
    WritePrivateProfileStringW(L"game", L"path", window_text(g_path).c_str(), g_ini.c_str());
    for (Combo& c : g_combos) {
        const wchar_t* v = c.choices[SendMessageW(c.h, CB_GETCURSEL, 0, 0)].value;   // (nullptr deletes the key: default)
        WritePrivateProfileStringW(L"options", c.env, v, g_ini.c_str());
    }
    WritePrivateProfileStringW(L"options", L"F1CE_CUBE_STATIC", nullptr, g_ini.c_str());   // (now the Reflections combo)
    if (selection(*find_combo(PRESET_KEY)) == PRESET_CUSTOM) save_custom();
    for (Check& c : g_checks) WritePrivateProfileStringW(L"options", c.env, checked(c) ? L"1" : L"0", g_ini.c_str());
    for (Field& f : g_fields) {
        const std::wstring v = window_text(f.h);
        WritePrivateProfileStringW(L"developer", f.env, v.empty() ? nullptr : v.c_str(), g_ini.c_str());
    }
    const std::wstring extra = window_text(g_extra);
    WritePrivateProfileStringW(L"developer", EXTRA_KEY, extra.empty() ? nullptr : extra.c_str(), g_ini.c_str());
    wheeltab::save(g_ini);
}

DWORD WINAPI wait_game(void* process) {
    WaitForSingleObject(process, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(process, &code);
    CloseHandle(process);
    PostMessageW(g_main, WM_GAME_EXIT, code, 0);
    return 0;
}

// The game is built for two x86-64 levels (F1CE_ARCH in CMakeLists.txt): f1ce.exe for v3 (AVX2) and f1ce_compat.exe for
// v2 (SSE4.2). On a CPU below its level an exe dies with an illegal instruction (0xC000001D) before it can open its
// log, so the launcher picks: what the CPU lacks for `level` (3 or 2), empty when nothing.
std::wstring missing_cpu_features(int level) {
    unsigned a, b, c, d;
    std::wstring m;
    auto need = [&](bool ok, const wchar_t* name) { if (!ok) m += (m.empty() ? L"" : L", ") + std::wstring(name); };
    if (!__get_cpuid(1, &a, &b, &c, &d)) return L"CPUID";
    const bool osxsave = c & bit_OSXSAVE;
    unsigned lo = 0, hi = 0;
    if (osxsave) __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    need(c & bit_SSSE3, L"SSSE3");
    need(c & bit_SSE4_1, L"SSE4.1");
    need(c & bit_SSE42, L"SSE4.2");
    need(c & bit_POPCNT, L"POPCNT");
    if (level < 3) return m;
    need((c & bit_AVX) && osxsave && (lo & 6) == 6, L"AVX");
    need(c & bit_FMA, L"FMA3");
    need(c & bit_F16C, L"F16C");
    need(c & bit_MOVBE, L"MOVBE");
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) b = 0;
    need(b & bit_AVX2, L"AVX2");
    need(b & bit_BMI, L"BMI1");
    need(b & bit_BMI2, L"BMI2");
    if (!__get_cpuid(0x80000001, &a, &b, &c, &d)) c = 0;
    need(c & bit_LZCNT, L"LZCNT");
    return m;
}

void start_game() {
    std::wstring game = window_text(g_path), exe = g_exe_dir + L"\\f1ce.exe";
    if (const std::wstring m3 = missing_cpu_features(3); !m3.empty()) {   // an older processor: the compatibility build
        const std::wstring m2 = missing_cpu_features(2), compat = g_exe_dir + L"\\f1ce_compat.exe";
        std::wstring msg;
        if (!m2.empty())
            msg = L"This CPU cannot run the game: it lacks " + m2 + L".\n\nF1 CE needs a processor with SSE4.2 "
                  L"(Intel Core 1st generation \"Nehalem\" / AMD FX \"Bulldozer\" or newer).";
        else if (!is_file(compat))
            msg = L"This CPU lacks " + m3 + L", which f1ce.exe needs, and f1ce_compat.exe (the game for older "
                  L"processors) is not in the launcher's folder.";
        if (!msg.empty()) {
            MessageBoxW(g_main, msg.c_str(), L"F1 CE", MB_ICONERROR);
            return;
        }
        exe = compat;
    }
    if (!is_file(game + L"\\USRDIR\\EBOOT.BIN") && !is_file(game + L"\\PARAM.SFO")) {
        MessageBoxW(g_main, L"This folder does not look like the game's PS3_GAME folder.", L"F1 CE", MB_ICONWARNING);
        return;
    }
    {   // the game decrypts the disc's EBOOT.BIN itself: the same check, before it starts
        std::vector<uint8_t> elf;
        if (const std::string e = eboot::load(std::filesystem::path(game), elf); !e.empty()) {
            std::wstring msg(MultiByteToWideChar(CP_UTF8, 0, e.c_str(), (int)e.size(), nullptr, 0), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, e.c_str(), (int)e.size(), msg.data(), (int)msg.size());
            MessageBoxW(g_main, msg.c_str(), L"F1 CE", MB_ICONWARNING);
            return;
        }
    }
    save_settings();
    set_gpu_preference(exe);
    std::wstring cmd = L"\"" + exe + L"\" \"" + game + L"\"";
    // the variable is cleared when unset here: some options act as soon as it exists, whatever its value
    for (Combo& c : g_combos)
        if (wcscmp(c.env, PRESET_KEY)) SetEnvironmentVariableW(c.env, selected_value(c));
    SetEnvironmentVariableW(L"F1CE_MODS_DIR", mods_dir().c_str());
    SetEnvironmentVariableW(L"F1CE_HELMETS_DIR", helmets_dir().c_str());
    SetEnvironmentVariableW(L"F1CE_ENV_DIR", environments_dir().c_str());
    for (Check& c : g_checks) {
        if (c.env[0] == L'-') { if (checked(c)) cmd += L" " + std::wstring(c.env); continue; }
        SetEnvironmentVariableW(c.env, checked(c) ? c.value : nullptr);
    }
    for (Field& f : g_fields) {
        const std::wstring v = window_text(f.h);
        SetEnvironmentVariableW(f.env, v.empty() ? nullptr : v.c_str());
    }
    {   // extra: NAME=value tokens
        const std::wstring extra = window_text(g_extra) + L" ";
        size_t s = 0;
        while ((s = extra.find_first_not_of(L" \t", s)) != std::wstring::npos) {
            const size_t e = extra.find_first_of(L" \t", s);
            const std::wstring tok = extra.substr(s, e - s);
            const size_t eq = tok.find(L'=');
            if (eq != std::wstring::npos && eq > 0) SetEnvironmentVariableW(tok.substr(0, eq).c_str(), tok.substr(eq + 1).c_str());
            s = e;
        }
    }
    wheeltab::release();   // (the game opens the wheel's force feedback itself; one process at a time)
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, g_run_dir.c_str(), &si, &pi)) {
        std::wstring msg = L"Could not start " + exe + L" (error " + std::to_wstring(GetLastError()) + L").";
        MessageBoxW(g_main, msg.c_str(), L"F1 CE", MB_ICONERROR);
        return;
    }
    CloseHandle(pi.hThread);
    ShowWindow(g_main, SW_HIDE);
    CloseHandle(CreateThread(nullptr, 0, wait_game, pi.hProcess, 0, nullptr));
}

void browse() {
    BROWSEINFOW bi{};
    bi.hwndOwner = g_main;
    bi.lpszTitle = L"Select the PS3_GAME folder";
    bi.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    if (PIDLIST_ABSOLUTE id = SHBrowseForFolderW(&bi)) {
        wchar_t b[MAX_PATH];
        if (SHGetPathFromIDListW(id, b)) SetWindowTextW(g_path, b);
        CoTaskMemFree(id);
    }
}

constexpr int TAB_X = 8, TAB_TOP = 8, TAB_HEAD = 26;

// page: the tab the control belongs to (-1: always shown). Page controls are children of the tab control, so they
// draw on its themed body; x and y are in window coordinates either way.
HWND add(const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id = 0, int page = -1) {
    const int dpi = GetDpiForSystem();
    auto px = [&](int v) { return MulDiv(v, dpi, 96); };
    if (page >= 0) { x -= TAB_X; y -= TAB_TOP; }
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | (page > 0 ? 0 : WS_VISIBLE) | style, px(x), px(y), px(w), px(h),
                             page >= 0 ? g_tab : g_main, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g_font, TRUE);
    if (page >= 0) g_page[page].push_back(c);
    return c;
}

void add_tip(HWND c, const wchar_t* text) {
    TTTOOLINFOW ti{};
    ti.cbSize = sizeof(ti);
    ti.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
    ti.hwnd = GetParent(c);
    ti.uId = (UINT_PTR)c;
    ti.lpszText = (LPWSTR)text;
    SendMessageW(g_tips, TTM_ADDTOOLW, 0, (LPARAM)&ti);
}

void show_page(int page) {
    for (int p = 0; p < PAGES; p++)
        for (HWND c : g_page[p]) ShowWindow(c, p == page ? SW_SHOW : SW_HIDE);
    wheeltab::shown(page == WHEEL_PAGE);
    // the transparent labels leave the hidden page's pixels behind unless the whole body is painted again
    RedrawWindow(g_tab, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

constexpr int WIN_W = 900, MARGIN = 14, LABEL_W = 150, ROW = 30, GAP = 12, BAR_H = 12 + 28 + MARGIN;

// the tab control passes its children's notifications and colour requests on to the main window
LRESULT CALLBACK tab_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR, DWORD_PTR) {
    if (msg == WM_COMMAND || msg == WM_CTLCOLORSTATIC || msg == WM_DRAWITEM || msg == WM_HSCROLL)
        return SendMessageW(g_main, msg, wp, lp);
    return DefSubclassProc(h, msg, wp, lp);
}

// the width of a text in g_font, in 96 dpi units
int text_w(const wchar_t* t) {
    HDC dc = GetDC(nullptr);
    HGDIOBJ old = SelectObject(dc, g_font);
    SIZE sz{};
    GetTextExtentPoint32W(dc, t, (int)wcslen(t), &sz);
    SelectObject(dc, old);
    ReleaseDC(nullptr, dc);
    return MulDiv(sz.cx, 96, GetDpiForSystem());
}

// one group box with its options; returns the y below it
int build_section(int s, int x, int y, int w) {
    const int page = g_sections[s].page, dev = page == DEV_PAGE;
    HWND group = add(L"BUTTON", g_sections[s].title, BS_GROUPBOX, x, y, w, 100, 0, page);
    const int ix = x + 10, iw = w - 20, top = y;
    y += 22;
    // labels are not cut: the column widens for the longest one (up to half the box)
    int label_w = dev ? std::min(LABEL_W + 20, iw / 2 + 30) : LABEL_W;
    for (const Combo& c : g_combos)
        if (c.section == s) label_w = std::max(label_w, std::min(text_w(c.label) + 10, iw / 2));
    for (Combo& c : g_combos) {
        if (c.section != s) continue;
        HWND l = c.label_h = add(L"STATIC", c.label, SS_NOTIFY | SS_ENDELLIPSIS, ix, y + 3, label_w, 18, 0, page);
        c.h = add(L"COMBOBOX", L"", WS_TABSTOP | WS_VSCROLL | CBS_DROPDOWNLIST, ix + label_w, y, iw - label_w, 240, 0, page);
        int list_w = 0;
        for (const Choice& ch : c.choices) {
            SendMessageW(c.h, CB_ADDSTRING, 0, (LPARAM)ch.label);
            list_w = std::max(list_w, text_w(ch.label));
        }
        // (the list drops wider than the box when a choice is longer; the box shows it with an ellipsis)
        const int dpi = GetDpiForSystem();
        SendMessageW(c.h, CB_SETDROPPEDWIDTH, MulDiv(list_w + 16, dpi, 96) + GetSystemMetricsForDpi(SM_CXVSCROLL, dpi), 0);
        if (c.tip) {
            add_tip(l, c.tip);
            add_tip(c.h, c.tip);
        }
        y += ROW;
    }
    for (Field& f : g_fields) {
        if (f.section != s) continue;
        HWND l = add(L"STATIC", f.env, SS_NOTIFY, ix, y + 4, label_w, 18, 0, page);
        f.h = add(L"EDIT", L"", WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, ix + label_w, y, iw - label_w, 24, 0, page);
        add_tip(l, f.tip);
        add_tip(f.h, f.tip);
        y += 28;
    }
    for (Check& c : g_checks) {
        if (c.section != s) continue;
        c.h = add(L"BUTTON", c.label, WS_TABSTOP | BS_AUTOCHECKBOX, ix, y, iw, 22, 0, page);
        y += dev ? 22 : 24;
        if (c.note && dev) {
            add_tip(c.h, c.note);
        } else if (c.note) {
            HWND n = add(L"STATIC", c.note, SS_OWNERDRAW, ix + 18, y - 2, iw - 18, 48, 0, page);
            SetWindowLongPtrW(n, GWLP_USERDATA, (LONG_PTR)c.note);
            y += 50;
        }
    }
    y += 8;
    const int dpi = GetDpiForSystem();
    SetWindowPos(group, nullptr, 0, 0, MulDiv(w, dpi, 96), MulDiv(y - top, dpi, 96), SWP_NOMOVE | SWP_NOZORDER);
    return y + GAP;
}

// returns the height of the window's client area
int build_controls() {
    const int top = TAB_TOP + TAB_HEAD + 10, inner = MARGIN + 6, inner_w = WIN_W - 2 * inner;
    g_view = CreateWindowExW(WS_EX_CONTROLPARENT, L"F1CELauncherView", L"",
                             WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_VSCROLL | WS_HSCROLL, 0, 0, 100, 100, g_main,
                             nullptr, GetModuleHandleW(nullptr), nullptr);
    // (no WS_CLIPCHILDREN: the group boxes are transparent, the tab paints its body under them)
    g_tab = add(WC_TABCONTROLW, L"", WS_TABSTOP, TAB_X, TAB_TOP, WIN_W - 2 * TAB_X, 100, ID_TAB);
    SetParent(g_tab, g_view);   // (same place: the view starts at the client's corner)
    SetWindowLongPtrW(g_tab, GWL_EXSTYLE, GetWindowLongPtrW(g_tab, GWL_EXSTYLE) | WS_EX_CONTROLPARENT);   // (Tab key)
    SetWindowSubclass(g_tab, tab_proc, 1, 0);
    g_tips = CreateWindowExW(WS_EX_TOPMOST, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_ALWAYSTIP, 0, 0, 0, 0, g_main, nullptr,
                             GetModuleHandleW(nullptr), nullptr);
    SendMessageW(g_tips, TTM_SETMAXTIPWIDTH, 0, 420);
    TCITEMW ti{};
    ti.mask = TCIF_TEXT;
    const wchar_t* names[PAGES] = {L"General", L"Quick Race Settings", L"Steering Wheel", L"Developer Tools"};
    for (int p = 0; p < PAGES; p++) {
        ti.pszText = (LPWSTR)names[p];
        SendMessageW(g_tab, TCM_INSERTITEMW, p, (LPARAM)&ti);
    }

    int bottom = top;
    for (int p = 0; p < PAGES; p++) {
        int y0 = top;
        if (p == 0) {   // game folder, above the columns
            add(L"STATIC", L"Game folder (PS3_GAME)", 0, inner, y0, 300, 18, 0, 0);
            g_path = add(L"EDIT", L"", WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, inner, y0 + 20, inner_w - 86, 24, 0, 0);
            add(L"BUTTON", L"Browse...", WS_TABSTOP, inner + inner_w - 80, y0 + 20, 80, 24, ID_BROWSE, 0);
            y0 += 56;
        }
        if (p == WHEEL_PAGE) {
            bottom = std::max(bottom, wheeltab::build(g_main, p, inner, y0, inner_w, add, add_tip) + 8);
            continue;
        }
        const int cols = g_cols[p], col_w = (inner_w - (cols - 1) * GAP) / cols;
        int y_end = y0;
        for (int col = 0; col < cols; col++) {
            int y = y0;
            for (int s = 0; s < (int)(sizeof(g_sections) / sizeof(g_sections[0])); s++)
                if (g_sections[s].page == p && g_sections[s].col == col) y = build_section(s, inner + col * (col_w + GAP), y, col_w);
            y_end = std::max(y_end, y);
        }
        int y = y_end;
        if (p == 1) {
            add(L"STATIC", L"Used by the next Quick Race in place of the game menu's choices (the menu still shows its own).",
                0, inner, y, inner_w, 18, 0, 1);
            y += 24;
        } else if (p == DEV_PAGE) {
            add(L"STATIC", L"Other variables (NAME=value, separated by spaces)", 0, inner, y + 4, 300, 18, 0, DEV_PAGE);
            g_extra = add(L"EDIT", L"", WS_BORDER | WS_TABSTOP | ES_AUTOHSCROLL, inner + 300, y, inner_w - 300, 24, 0, DEV_PAGE);
            y += 32;
            add(L"STATIC", L"For debugging: these options slow the game down or change how it runs. Hover an option for "
                L"what it does (README, \"Debugging aids\"). Leave them off for normal play.", 0, inner, y, inner_w, 34, 0, DEV_PAGE);
            y += 38;
        }
        bottom = std::max(bottom, y);
    }
    const int dpi = GetDpiForSystem();
    int y = bottom + 4;
    g_tab_w = MulDiv(WIN_W - 2 * TAB_X, dpi, 96);
    g_tab_h = MulDiv(y - TAB_TOP, dpi, 96);
    g_content_w = MulDiv(WIN_W, dpi, 96);
    g_content_h = MulDiv(y + 4, dpi, 96);
    // (placed by layout)
    g_start = add(L"BUTTON", L"Start", WS_TABSTOP | BS_DEFPUSHBUTTON, 0, 0, 90, 28, ID_START);
    g_quit = add(L"BUTTON", L"Quit", WS_TABSTOP, 0, 0, 90, 28, ID_QUIT);
    return y + 4 + BAR_H;
}

// places the view, the tab control (scrolled, stretched to a larger view) and the buttons after a resize or scroll
void layout() {
    const int dpi = GetDpiForSystem();
    auto px = [&](int v) { return MulDiv(v, dpi, 96); };
    RECT rc;
    GetClientRect(g_main, &rc);
    const int bar = px(BAR_H), vh = std::max<int>(rc.bottom - bar, 0);
    MoveWindow(g_view, 0, 0, rc.right, vh, TRUE);
    // (twice: a scroll bar appearing narrows the other direction)
    RECT vc;
    for (int pass = 0; pass < 2; pass++) {
        GetClientRect(g_view, &vc);
        g_scroll_y = std::clamp(g_scroll_y, 0, std::max<int>(g_content_h - vc.bottom, 0));
        SCROLLINFO si{sizeof(si), SIF_RANGE | SIF_PAGE | SIF_POS, 0, g_content_h - 1, (UINT)vc.bottom, g_scroll_y, 0};
        SetScrollInfo(g_view, SB_VERT, &si, TRUE);
        g_scroll_x = std::clamp(g_scroll_x, 0, std::max<int>(g_content_w - vc.right, 0));
        si.nMax = g_content_w - 1;
        si.nPage = (UINT)vc.right;
        si.nPos = g_scroll_x;
        SetScrollInfo(g_view, SB_HORZ, &si, TRUE);
    }
    GetClientRect(g_view, &vc);
    MoveWindow(g_tab, px(TAB_X) - g_scroll_x, px(TAB_TOP) - g_scroll_y, std::max<int>(g_tab_w, vc.right - 2 * px(TAB_X)),
               std::max<int>(g_tab_h, vc.bottom - px(TAB_TOP) - px(4)), TRUE);
    // (the move scrolls the old pixels and repaints only what it uncovers: the tab body, painted under its children,
    // then covered controls that were not invalidated, the sliders first; everything is drawn again, as in show_page)
    RedrawWindow(g_tab, nullptr, nullptr, RDW_INVALIDATE | RDW_ERASE | RDW_ALLCHILDREN | RDW_UPDATENOW);
    const int by = rc.bottom - px(28 + MARGIN);
    MoveWindow(g_start, rc.right - px(2 * MARGIN + 180), by, px(90), px(28), TRUE);
    MoveWindow(g_quit, rc.right - px(MARGIN + 90), by, px(90), px(28), TRUE);
}

void scroll_view(int bar, int code, int delta) {
    SCROLLINFO si{sizeof(si), SIF_ALL};
    GetScrollInfo(g_view, bar, &si);
    int pos = si.nPos;
    const int line = MulDiv(40, GetDpiForSystem(), 96);
    switch (code) {
        case SB_LINEUP: pos -= line; break;
        case SB_LINEDOWN: pos += line; break;
        case SB_PAGEUP: pos -= (int)si.nPage; break;
        case SB_PAGEDOWN: pos += (int)si.nPage; break;
        case SB_THUMBTRACK: case SB_THUMBPOSITION: pos = si.nTrackPos; break;
        case SB_TOP: pos = 0; break;
        case SB_BOTTOM: pos = si.nMax; break;
        case -1: pos += delta; break;   // (mouse wheel)
    }
    (bar == SB_VERT ? g_scroll_y : g_scroll_x) = pos;
    layout();
}

// the view passes its children's (the tab control's) notifications on to the main window and scrolls
LRESULT CALLBACK view_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_VSCROLL: case WM_HSCROLL:
            if (lp) return SendMessageW(g_main, msg, wp, lp);
            scroll_view(msg == WM_VSCROLL ? SB_VERT : SB_HORZ, LOWORD(wp), 0);
            return 0;
        case WM_MOUSEWHEEL:
            scroll_view(SB_VERT, -1, -MulDiv(GET_WHEEL_DELTA_WPARAM(wp), MulDiv(80, GetDpiForSystem(), 96), WHEEL_DELTA));
            return 0;
        case WM_COMMAND: case WM_NOTIFY: case WM_CTLCOLORSTATIC: case WM_DRAWITEM:
            return SendMessageW(g_main, msg, wp, lp);
    }
    return DefWindowProcW(h, msg, wp, lp);
}

LRESULT CALLBACK wnd_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_COMMAND:
            if (wheeltab::command((HWND)lp, LOWORD(wp), HIWORD(wp))) return 0;
            if (LOWORD(wp) == ID_START) start_game();
            else if (LOWORD(wp) == ID_BROWSE) browse();
            else if (LOWORD(wp) == ID_QUIT) DestroyWindow(h);
            else if (HIWORD(wp) == CBN_SELCHANGE) {   // presets: picking one sets its options, changing one is Custom
                Combo& preset = *find_combo(PRESET_KEY);
                if ((HWND)lp == preset.h) {
                    apply_preset(selection(preset));
                } else if (is_preset_option((HWND)lp)) {
                    SendMessageW(preset.h, CB_SETCURSEL, PRESET_CUSTOM, 0);
                    save_custom();
                }
                update_enabled();
            } else if (HIWORD(wp) == BN_CLICKED) {
                update_enabled();
            }
            return 0;
        case WM_CTLCOLORSTATIC: {   // labels and check boxes on the tab's body: its background under the text
            // (these classes draw with their parent's clip region: without a rectangle the whole tab body would be
            // repainted over the controls drawn before; a group box would cover the options inside it)
            const HWND c = (HWND)lp;
            wchar_t cls[32] = {};
            GetClassNameW(c, cls, 32);
            if (!_wcsicmp(cls, TRACKBAR_CLASSW)) {
                // sliders (Steering Wheel tab): a solid brush of the tab body's colour, sampled once. With the parent's
                // background drawn into them they painted only the first time, then stayed blank (after a scroll)
                static HBRUSH body = [&] {
                    HDC mem = CreateCompatibleDC((HDC)wp);
                    HBITMAP bmp = CreateCompatibleBitmap((HDC)wp, 4, 4);
                    HGDIOBJ old = SelectObject(mem, bmp);
                    RECT r{0, 0, 4, 4};
                    DrawThemeParentBackground(c, mem, &r);
                    const COLORREF col = GetPixel(mem, 2, 2);
                    SelectObject(mem, old);
                    DeleteObject(bmp);
                    DeleteDC(mem);
                    return CreateSolidBrush(col);
                }();
                return (LRESULT)body;
            }
            if (_wcsicmp(cls, L"Button") || (GetWindowLongPtrW(c, GWL_STYLE) & BS_TYPEMASK) != BS_GROUPBOX) {
                RECT rc;
                GetClientRect(c, &rc);
                DrawThemeParentBackground(c, (HDC)wp, &rc);
            }
            SetBkMode((HDC)wp, TRANSPARENT);
            return (LRESULT)GetStockObject(NULL_BRUSH);
        }
        case WM_HSCROLL:
            wheeltab::hscroll((HWND)lp);
            return 0;
        case WM_SIZE:
            if (g_view) layout();
            return 0;
        case WM_MOUSEWHEEL:
            if (g_view) SendMessageW(g_view, msg, wp, lp);
            return 0;
        case WM_GETMINMAXINFO: {
            const int dpi = GetDpiForSystem();
            ((MINMAXINFO*)lp)->ptMinTrackSize = {MulDiv(480, dpi, 96), MulDiv(360, dpi, 96)};
            return 0;
        }
        case WM_TIMER:
            if (wp == wheeltab::TIMER_ID) wheeltab::timer();
            return 0;
        case WM_DRAWITEM: {   // a check box's note: word-wrapped, its warning head bold red
            const DRAWITEMSTRUCT* d = (const DRAWITEMSTRUCT*)lp;
            if (wheeltab::draw(d)) return TRUE;
            const wchar_t* text = (const wchar_t*)GetWindowLongPtrW(d->hwndItem, GWLP_USERDATA);
            if (!text) return FALSE;
            RECT rc = d->rcItem;
            DrawThemeParentBackground(d->hwndItem, d->hDC, &rc);
            SetBkMode(d->hDC, TRANSPARENT);
            const wchar_t* bar = wcschr(text, L'|');
            struct Word { std::wstring s; bool head; };
            std::vector<Word> words;
            auto split = [&](const std::wstring& t, bool head) {
                size_t i = 0;
                while ((i = t.find_first_not_of(L' ', i)) != std::wstring::npos) {
                    const size_t e = t.find(L' ', i);
                    words.push_back({t.substr(i, e - i), head});
                    i = e;
                }
            };
            if (bar) split(std::wstring(text, bar), true);
            split(bar ? bar + 1 : text, false);
            TEXTMETRICW tm;
            SelectObject(d->hDC, g_font);
            GetTextMetricsW(d->hDC, &tm);
            SIZE space;
            GetTextExtentPoint32W(d->hDC, L" ", 1, &space);
            int x = d->rcItem.left, y = d->rcItem.top;
            for (const Word& w : words) {
                SelectObject(d->hDC, w.head ? g_bold : g_font);
                SIZE sz;
                GetTextExtentPoint32W(d->hDC, w.s.c_str(), (int)w.s.size(), &sz);
                if (x > d->rcItem.left && x + sz.cx > d->rcItem.right) { x = d->rcItem.left; y += tm.tmHeight; }
                SetTextColor(d->hDC, w.head ? RGB(200, 0, 0) : GetSysColor(COLOR_WINDOWTEXT));
                TextOutW(d->hDC, x, y, w.s.c_str(), (int)w.s.size());
                x += sz.cx + space.cx;
            }
            return TRUE;
        }
        case WM_NOTIFY:
            if (((NMHDR*)lp)->hwndFrom == g_tab && ((NMHDR*)lp)->code == TCN_SELCHANGE)
                show_page((int)SendMessageW(g_tab, TCM_GETCURSEL, 0, 0));
            return 0;
        case WM_GAME_EXIT:
            ShowWindow(h, SW_SHOW);
            SetForegroundWindow(h);
            wheeltab::shown((int)SendMessageW(g_tab, TCM_GETCURSEL, 0, 0) == WHEEL_PAGE);
            if (wp) {
                wchar_t hex[16];
                swprintf(hex, 16, L"0x%08X", (unsigned)wp);
                std::wstring msg2 = L"The game stopped with code " + std::to_wstring((unsigned)wp) + L" (" + hex + L").\n";
                if ((unsigned)wp == 0xC000001D) msg2 += L"Illegal instruction: this CPU lacks an instruction set the game needs.\n";
                msg2 += L"See " + g_run_dir + L"\\f1ce_recomp.log";
                MessageBoxW(h, msg2.c_str(), L"F1 CE", MB_ICONERROR);
            }
            return 0;
        case WM_DESTROY:
            save_settings();
            WritePrivateProfileStringW(L"game", L"window_maximized", IsZoomed(h) ? L"1" : L"0", g_ini.c_str());
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, msg, wp, lp);
}
}  // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show) {
    wchar_t b[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, b, MAX_PATH * 2);
    g_exe_dir = parent(b);
    // the game runs in the launcher's folder: its log, tvcam_tune.ini and ps3_data (saves) stay next to the exes
    g_run_dir = g_exe_dir;
    {   // older versions ran it in the parent folder: copy the saves from there once (the old folder is left alone)
        namespace fs = std::filesystem;
        std::error_code ec;
        const fs::path data = fs::path(g_run_dir) / L"ps3_data", old = fs::path(parent(g_exe_dir)) / L"ps3_data";
        if (!fs::exists(data, ec) && fs::is_directory(old / L"dev_hdd0" / L"home", ec))
            fs::copy(old, data, fs::copy_options::recursive, ec);
    }
    g_ini = g_exe_dir + L"\\f1ce_launcher.ini";
    add_packs(L"F1CE_MOD_PACK", mods_dir());
    add_packs(L"F1CE_HELMET_PACK", helmets_dir());
    add_packs(L"F1CE_RACE_ENV", environments_dir());
    add_packs(L"F1CE_TT_ENV", environments_dir());
    add_gpus();

    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g_font = CreateFontIndirectW(&ncm.lfMessageFont);
    ncm.lfMessageFont.lfWeight = FW_BOLD;
    g_bold = CreateFontIndirectW(&ncm.lfMessageFont);

    WNDCLASSW wc{};
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, (LPCWSTR)IDC_ARROW);
    wc.hIcon = LoadIconW(inst, MAKEINTRESOURCEW(101));   // f1ce_launcher.rc: title bar, taskbar and Alt+Tab
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = L"F1CELauncher";
    RegisterClassW(&wc);
    wc.lpfnWndProc = view_proc;
    wc.hIcon = nullptr;
    wc.lpszClassName = L"F1CELauncherView";
    RegisterClassW(&wc);

    INITCOMMONCONTROLSEX icc{sizeof(icc), ICC_TAB_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&icc);
    const DWORD style = WS_OVERLAPPEDWINDOW;   // (resizable, maximize button: the tabs scroll when it is smaller)
    const int dpi = GetDpiForSystem();
    g_main = CreateWindowW(L"F1CELauncher", L"Formula One: Championship Edition", style, CW_USEDEFAULT, CW_USEDEFAULT,
                           100, 100, nullptr, nullptr, inst, nullptr);
    RECT r{0, 0, MulDiv(WIN_W, dpi, 96), MulDiv(build_controls(), dpi, 96)};   // (the size follows the controls)
    AdjustWindowRect(&r, style, FALSE);
    {   // ... within the screen's work area, centred
        MONITORINFO mi{sizeof(mi)};
        GetMonitorInfoW(MonitorFromWindow(g_main, MONITOR_DEFAULTTONEAREST), &mi);
        const RECT& wa = mi.rcWork;
        const int hh = std::min<int>(r.bottom - r.top, wa.bottom - wa.top);
        // (shorter than the tabs: room for the vertical scroll bar, so that no horizontal one is needed)
        const int sb = hh < r.bottom - r.top ? GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) : 0;
        const int w = std::min<int>(r.right - r.left + sb, wa.right - wa.left);
        SetWindowPos(g_main, nullptr, wa.left + (wa.right - wa.left - w) / 2, wa.top + (wa.bottom - wa.top - hh) / 2, w, hh,
                     SWP_NOZORDER);
    }
    layout();
    load_settings();
    update_enabled();
    wheeltab::start();   // (finding and opening the wheel takes about a second: in the background from now on)
    ShowWindow(g_main, GetPrivateProfileIntW(L"game", L"window_maximized", 0, g_ini.c_str()) ? SW_SHOWMAXIMIZED : show);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (IsDialogMessageW(g_main, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}
