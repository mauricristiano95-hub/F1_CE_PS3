#include "options.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <list>
#include <thread>

#include "../runtime/self_decrypt.h"
#include "graphics_presets.h"
#include "ini.h"

#ifdef _WIN32
#include <windows.h>
#include <dxgi1_6.h>
#else
#include <spawn.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>
extern char** environ;
#endif
#if defined(__x86_64__) || defined(__i386__)
#include <cpuid.h>
#endif

namespace fs = std::filesystem;

namespace opts {
namespace {
// UTF-8 paths both ways (fs::path from a std::string is the ANSI code page on Windows)
fs::path P(const std::string& s) { return fs::path(std::u8string(s.begin(), s.end())); }
std::string S(const fs::path& p) {
    const std::u8string u = p.u8string();
    return std::string(u.begin(), u.end());
}

#ifdef _WIN32
std::wstring W(const std::string& s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    w.resize(n ? n - 1 : 0);
    return w;
}
std::string U(const std::wstring& w) {
    const int n = WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string s(n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), -1, s.data(), n, nullptr, nullptr);
    s.resize(n ? n - 1 : 0);
    return s;
}
#endif

std::string g_exe_dir, g_data_dir, g_game_path;
bool g_dev_mode = false;

Option choice(Page p, const char* label, const char* key, std::vector<Choice> ch, int def, const char* help) {
    Option o{p, CHOICE, label, key};
    o.choices = std::move(ch);
    o.def = o.sel = def;
    o.help = help;
    return o;
}
Option toggle(Page p, const char* label, const char* key, const char* help, const char* on = "1") {
    Option o{p, TOGGLE, label, key};
    o.help = help;
    o.on = on;
    return o;
}
Option text(Page p, const char* key, const char* help) {
    Option o{p, TEXT, key, key};
    o.help = help;
    return o;
}
Option text(Page p, const char* label, const char* key, const char* help) {   // with a label of its own
    Option o = text(p, key, help);
    o.label = label;
    return o;
}
Option header(Page p, const char* title) { return Option{p, HEADER, title, ""}; }
// greyed out while the option key has the value v (nullptr: unset, a toggle that is off)
Option greyed(Option o, const char* key, const char* v) {
    o.off_key = key;
    o.off_value = v;
    return o;
}

std::vector<Option> make_options() {
    std::vector<Option> v;
    // ---------------------------------------------------------------- General
    v.push_back(choice(GAMEPAD, "Controller vibration", "F1CE_RUMBLE",
                       {{"Off", "0"}, {"Light", "50"}, {"Normal", nullptr}, {"Strong", "150"}}, 2,
                       "Gamepad motors: update 02.00's DualShock 3 vibration, ported to this version of the game."));
    v.push_back(choice(GAMEPAD, "Chase cam look-around", "F1CE_CAM_ORBIT", {{"On", nullptr}, {"Off", "0"}}, 0,
                       "The right stick turns the chase cameras around the car."));
    v.push_back(choice(GAMEPAD, "Pad steering response", "F1CE_STEER_RESPONSE",
                       {{"Responsive", nullptr}, {"Direct", "2"}, {"Original", "0"}}, 0,
                       "How fast the front wheels follow the stick (and the keyboard). The game turns them slowly on a "
                       "gamepad: almost a second to full lock at speed. Responsive: about three times faster. Direct: as "
                       "fast as on a steering wheel. Original: the game's own. Steering wheels are not affected."));
    v.push_back(header(GENERAL, "Controller"));
    v.push_back(choice(GENERAL, "Buttons Style", "F1CE_BUTTONS",
                       {{"Automatic", nullptr}, {"Xbox", "xbox"}, {"PlayStation", "playstation"}, {"Nintendo Switch", "switch"},
                        {"Keyboard", "keyboard"}, {"Steering wheel", "wheel"}},
                       0,
                       "The button icons in the game and in this launcher. Automatic: those of the controller in use, changing "
                       "as soon as you use another one. Keyboard shows the keys set in the Keyboard section, Steering wheel the "
                       "button numbers set in the Steering Wheel section."));
    v.push_back(header(GENERAL, "Discord"));
    v.push_back(toggle(GENERAL, "Discord Rich Presence", "F1CE_DISCORD_RPC",
                       "Shows your current circuit, team and lap on Discord via local IPC (requires a numeric "
                       "Application ID below from https://discord.com/developers/applications)."));
    v.push_back(greyed(text(GENERAL, "Discord App ID", "F1CE_DISCORD_APP_ID",
                            "Numeric Application ID from the Discord Developer Portal (optional asset key: f1ce)."),
                       "F1CE_DISCORD_RPC", nullptr));
    v.push_back(header(GENERAL, "Intro"));
    v.push_back(toggle(GENERAL, "Skip intro", "F1CE_SKIP_INTRO",
                       "Skips the language menu and the intro movies: the game starts at Press Start."));
    v.push_back(greyed(choice(GENERAL, "Language", "F1CE_LANGUAGE",
                              {{"English", nullptr}, {"Français", "french"}, {"Deutsch", "german"}, {"Italiano", "italian"},
                               {"Español", "spanish"}, {"Português", "portuguese"}, {"Suomi", "finnish"}},
                              0, "With Skip intro: the game's language, in place of its language menu."),
                       "F1CE_SKIP_INTRO", nullptr));
    v.push_back(header(GENERAL, "Shaders"));
    {
        Option o{GENERAL, ACTION, "Clean shader cache", "clean_shaders"};
        o.help = "Deletes the compiled shaders (the shader_cache folder). Use it after a graphics driver update or when "
                 "the graphics look wrong. The next start compiles every shader again before the menus, which takes a "
                 "while once.";
        v.push_back(o);
    }
    v.push_back(header(GENERAL, "Debug"));
    v.push_back(toggle(GENERAL, "No log file", "F1CE_NO_LOG",
                       "No f1ce_recomp.log. Keep it off when reporting a bug: the log is what tells what went wrong."));

    // ---------------------------------------------------------------- Mods
    v.push_back(header(MODS, "Mods"));
    v.push_back(choice(MODS, "Season pack", "F1CE_MOD_PACK", {{"None (original game)", nullptr}}, 0,
                       "The folders of MODS next to the launcher: a pack replaces the game's files with its own."));
    v.push_back(choice(MODS, "Player helmets", "F1CE_HELMET_PACK", {{"Original", nullptr}}, 0,
                       "The folders of PLAYER_HELMETS next to the launcher: your own helmet designs for the profile, "
                       "used with every season pack."));
    v.push_back(header(MODS, "TV overlay"));
    v.push_back(choice(MODS, "TV logo", "F1CE_TV_LOGO", {{"Off", nullptr}}, 0,
                       "A broadcaster's logo in the race, beside the game's interface. The PNG files of TV_LOGOS next "
                       "to the launcher: add your own there (PNG, up to 512x512 pixels and 1 MB; bigger files are not "
                       "listed). The name shown is the file's name."));
    v.push_back(greyed(choice(MODS, "TV logo position", "F1CE_TV_LOGO_POS",
                              {{"Top right", nullptr}, {"Bottom right", "bottom"}}, 0,
                              "Top right: under the lap timer. Bottom right: above the rev counter."),
                       "F1CE_TV_LOGO", nullptr));
    v.push_back(header(MODS, "Unlockable"));
    v.push_back(toggle(MODS, "Unlock classic cars and Jerez", "F1CE_UNLOCK_ALL",
                       "All the classic cars and the Jerez circuit in Time Trial, without winning the races, "
                       "championships and medals that unlock them. Your save keeps its real progress: turn it off and "
                       "they are locked again until won."));
    {
        Option o = toggle(MODS, "Races with classic cars", "F1CE_CLASSIC_RACES",
                          "The classic cars in Quick Race (the ones you have unlocked, or all of them with the option "
                          "above). With a classic car, every car of the race is that car: cars of different eras are "
                          "too different to race each other. Your driving aid settings apply to the classic cars too.");
        v.push_back(o);
    }
    v.push_back(header(MODS, "Career"));
    v.push_back(choice(MODS, "Career start", "F1CE_CAREER_START",
                       {{"Living legend (very easy)", "legend"}, {"Famous driver (easy)", "famous"},
                        {"Rising star (medium)", "rising"}, {"Pay driver (hard)", "pay"},
                        {"Who are you? (very hard, original)", nullptr}}, 4,
                       "The offers at the start of a new career. Living legend: every team offers you its first "
                       "driver's seat, no trial. Famous driver: every team offers its second seat, no trial. Rising "
                       "star: every team offers a trial for its second seat. Pay driver: the backmarker teams that offer "
                       "a trial in the original game (Toro Rosso, Super Aguri, Midland) offer their second seat, no "
                       "trial. Who are you?: the original, three trials. Only for careers started with it: a saved "
                       "career keeps the start it had."));
    v.push_back(header(MODS, "Environment"));
    v.push_back(choice(MODS, "Race environment", "F1CE_RACE_ENV",
                       {{"Early afternoon (original)", nullptr}, {"Sunset", "sunset"}, {"Custom", "custom"}}, 0,
                       "The light of races, Grands Prix and practice: sun, sky, fog and post effects. Custom: the light "
                       "and filter you saved for races with Environment Mode, in the game's pause menu. The folders of "
                       "ENVIRONMENTS next to the launcher are your own presets (see ENVIRONMENTS/README.txt)."));
    v.push_back(choice(MODS, "Time Trial environment", "F1CE_TT_ENV",
                       {{"Sunset (original)", nullptr}, {"Early afternoon", "afternoon"}, {"Custom", "custom"}}, 0,
                       "The light of Time Trial and tests. Custom: the light and filter you saved for Time Trial with "
                       "Environment Mode, in the game's pause menu. The folders of ENVIRONMENTS next to the launcher are your "
                       "own presets (see ENVIRONMENTS/README.txt)."));
    v.push_back(header(MODS, "Custom camera"));
    v.push_back(choice(MODS, "Onboard TV camera", "F1CE_TVCAM",
                       {{"On", nullptr}, {"On, tune with the numpad", "tune"}, {"Off (original camera)", "0"}}, 0,
                       "The second TV pod view of the camera cycle as a broadcast T-cam. Off: the game's own TV pod "
                       "offset camera. Tune: the numpad moves it, values on the console, saved in tvcam_tune.ini."));
    v.push_back(choice(MODS, "TV pod camera shake", "F1CE_TVPOD_SHAKE", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "The speed shake of both TV pod views of the camera cycle (also the onboard TV camera)."));
    v.push_back(header(MODS, "Kerb handling"));
    v.push_back(choice(MODS, "Kerb handling", "F1CE_KERBS",
                       {{"Improved low", nullptr}, {"Improved high", "2"}, {"Original", "0"}}, 0,
                       "Improved low: the suspension absorbs kerb hits (a damper limit), so an aggressive kerb no longer "
                       "throws the car in the air and spins it. Improved high: also no tyre grip while a wheel is off "
                       "the ground, so a car that jumps a kerb no longer twists in the air and spins on landing. "
                       "Original: the game's own suspension."));
    v.push_back(header(MODS, "HUD elements"));
    v.push_back(toggle(MODS, "Show FPS counter", "F1CE_SHOW_FPS",
                       "Shows a live FPS and frame-time overlay in the bottom-left corner. Press F3 in-game to toggle it."));
    v.push_back(toggle(MODS, "Show fastest lap", "F1CE_SHOW_LAPTIMES",
                       "Shows live AI Fastest Lap vs your best lap and delta during sessions (also logs improvements "
                       "to f1ce_recomp.log). Press F4 in-game to toggle it."));
    v.push_back(choice(MODS, "22-car timing tower", "F1CE_TIMING_TOWER",
                       {{"Off", nullptr},
                        {"On sector (auto)", "1"},
                        {"Always on", "2"}}, 0,
                       "Shows a 22-driver leaderboard with live gaps to your car (F1 06 style), either popping up "
                       "for ~8.5 s at each sector crossing or staying on screen. Press F8 in-game to cycle modes."));
    v.push_back(choice(MODS, "Timing tower player label", "F1CE_TIMING_TOWER_DRIVER",
                       {{"YOU", nullptr},
                        {"Driver code (e.g. RAI)", "1"}}, 0,
                       "Choose whether your highlighted row in the 22-car timing tower displays YOU or the driver's "
                       "3-letter code."));
    v.push_back(choice(MODS, "Timing tower rows", "F1CE_TIMING_TOWER_ROWS",
                       {{"All (22)", nullptr},
                        {"15 rows", "15"},
                        {"11 rows (half grid)", "11"},
                        {"8 rows", "8"},
                        {"5 rows", "5"}}, 0,
                       "Maximum number of drivers shown in the timing tower without changing its width (shows a "
                       "continuous window centered around your car or watched driver). You can also drag the bottom "
                       "edge in-game."));
    v.push_back(choice(MODS, "Pre-race weather forecast", "F1CE_WEATHER_FORECAST",
                       {{"Off", nullptr},
                        {"On (Pre-race + F12)", "1"}}, 0,
                       "Shows the race's multi-phase weather forecast (Start / Mid / Late & rain risk) on the "
                       "pre-race / grid screen. Press F12 anytime in-session to toggle it."));
    v.push_back(choice(MODS, "TV race classification", "F1CE_TV_CLASSIFICATION",
                       {{"Off", nullptr},
                        {"Every 3 laps (Shift+F8)", "3"},
                        {"Every 5 laps (Shift+F8)", "5"},
                        {"Every 10 laps (Shift+F8)", "10"},
                        {"Manual only (Shift+F8)", "manual"}}, 0,
                       "Classic 2006 F1 TV broadcast bottom 2-column classification (8 drivers per page, cycling "
                       "P1-8 / P9-16 / P17-22 with Gaps & Pit Stops) appearing periodically every N laps or on demand "
                       "with Shift+F8."));
    v.push_back(choice(MODS, "TV classification duration", "F1CE_TV_CLASSIFICATION_SECS",
                       {{"3s per page", "3"},
                        {"5s per page (Default)", nullptr},
                        {"8s per page", "8"},
                        {"10s per page", "10"}}, 1,
                       "How long each 8-driver page (P1-8, P9-16, P17-22) of the 2006 TV race classification stays "
                       "on screen."));
    v.push_back(choice(MODS, "Digital speedometer", "F1CE_SHOW_SPEED",
                       {{"Off", nullptr},
                        {"km/h", "kmh"},
                        {"mph", "mph"}}, 0,
                       "Shows a clean digital speed readout next to the bottom-right tachometer while driving."));
    v.push_back(header(MODS, "Replay"));
    {
        Option o = choice(MODS, "Advanced replay mode", "F1CE_REPLAY_DIRECTOR", {{"Off (original)", nullptr}, {"On", "1"}}, 0,
                          "Replay controls over the game's replay: square play / pause, L2 / R2 slower / faster (1/4x "
                          "to 8x), L1 / R1 the car watched, with a time bar: click or drag its timeline with the mouse to "
                          "jump there. Circle the standard cameras (chase, TV pod, cockpit, nose...) on that car. Sound off "
                          "while paused. Triangle (replay camera) and select (TV mode) stay the game's. "
                          "Off: the original replay.");
        o.experimental = true;
        v.push_back(o);
    }

    // ---------------------------------------------------------------- Enhancements
    v.push_back(header(ENHANCEMENTS, "AI"));
    v.push_back(choice(ENHANCEMENTS, "AI pace", "F1CE_AI_PACE",
                       {{"Original", nullptr}, {"Balanced (Melbourne/Suzuka)", "balanced"}, {"Fast", "fast"}}, 0,
                       "Balances weak AI circuits (Magny-Cours, Bahrain, Hungary, Nürburgring, etc.) up to the Melbourne "
                       "and Suzuka Hard-AI benchmark by lifting under-baked corner speeds in each track's speed table. "
                       "Fast: raises AI cornering pace across every track."));
    v.push_back(choice(ENHANCEMENTS, "AI pace scale", "F1CE_AI_PACE_SCALE",
                       {{"90% (-10% slower)", "0.90"},
                        {"91% (-9%)", "0.91"},
                        {"92% (-8%)", "0.92"},
                        {"93% (-7%)", "0.93"},
                        {"94% (-6%)", "0.94"},
                        {"95% (-5%)", "0.95"},
                        {"96% (-4%)", "0.96"},
                        {"97% (-3%)", "0.97"},
                        {"98% (-2%)", "0.98"},
                        {"99% (-1%)", "0.99"},
                        {"100% (Default)", nullptr},
                        {"101% (+1%)", "1.01"},
                        {"102% (+2%)", "1.02"},
                        {"103% (+3%)", "1.03"},
                        {"104% (+4%)", "1.04"},
                        {"105% (+5%)", "1.05"},
                        {"106% (+6%)", "1.06"},
                        {"107% (+7%)", "1.07"},
                        {"108% (+8%)", "1.08"},
                        {"109% (+9%)", "1.09"},
                        {"110% (+10% faster)", "1.10"}}, 10,
                       "Fine-tunes AI cornering speed and simulated practice/qualifying times by a fixed percentage on "
                       "top of Original, Balanced, or Fast AI pace. 100% leaves the selected pace mode unchanged."));
    {
        Option o = choice(ENHANCEMENTS, "AI qualifying pace", "F1CE_AI_QUALI_SCALE",
                          {{"90% (-10% slower)", "0.90"},
                           {"92% (-8%)", "0.92"},
                           {"94% (-6%)", "0.94"},
                           {"96% (-4%)", "0.96"},
                           {"98% (-2%)", "0.98"},
                           {"99% (-1%)", "0.99"},
                           {"100% (Default)", nullptr},
                           {"101% (+1%)", "1.01"},
                           {"102% (+2%)", "1.02"},
                           {"103% (+3%)", "1.03"},
                           {"104% (+4%)", "1.04"},
                           {"105% (+5%)", "1.05"},
                           {"106% (+6%)", "1.06"},
                           {"108% (+8%)", "1.08"},
                           {"110% (+10% faster)", "1.10"}}, 6,
                          "Separate AI pace multiplier applied only in Practice and Qualifying (both live on-track cars "
                          "and fast-forwarded simulated times), leaving Race pace untouched.");
        o.experimental = true;
        v.push_back(o);
    }
    {
        Option o = choice(ENHANCEMENTS, "AI race pace", "F1CE_AI_RACE_SCALE",
                          {{"90% (-10% slower)", "0.90"},
                           {"92% (-8%)", "0.92"},
                           {"94% (-6%)", "0.94"},
                           {"95% (-5%)", "0.95"},
                           {"96% (-4%)", "0.96"},
                           {"97% (-3%)", "0.97"},
                           {"98% (-2%)", "0.98"},
                           {"99% (-1%)", "0.99"},
                           {"100% (Default)", nullptr},
                           {"101% (+1%)", "1.01"},
                           {"102% (+2%)", "1.02"},
                           {"104% (+4%)", "1.04"},
                           {"106% (+6%)", "1.06"},
                           {"108% (+8%)", "1.08"},
                           {"110% (+10% faster)", "1.10"}}, 8,
                          "Separate AI pace multiplier applied only during Races, leaving Qualifying and Practice "
                          "untouched.");
        o.experimental = true;
        v.push_back(o);
    }
    {
        Option o = choice(ENHANCEMENTS, "AI fuel weight effect", "F1CE_AI_FUEL_PACE",
                          {{"Off (original)", nullptr},
                           {"Mild (~1.5-2s full tank)", "mild"},
                           {"Realistic (~2.5-3.5s full tank)", "realistic"},
                           {"Strong (~4.0-5.0s full tank)", "strong"}}, 0,
                          "Makes AI cars realistically slower on heavy fuel at the race start and right after "
                          "refuelling, smoothly regaining pace as their fuel tank empties through each stint.");
        o.experimental = true;
        v.push_back(o);
    }
    v.push_back(choice(ENHANCEMENTS, "AI wet pace", "F1CE_AI_WET_DROP",
                       {{"Original (PS3, -17%)", nullptr},
                        {"Realistic (-20%)", "0.20"},
                        {"Balanced (-22%)", "0.22"},
                        {"Cautious (-25%)", "0.25"},
                        {"Very cautious (-30%)", "0.30"}}, 0,
                       "In the original game AI only slows by 17% in full heavy rain, ignores puddles/aquaplaning, and "
                       "skips rain slowdown above 288 km/h. Realistic (-20%) matches human wet pace; Balanced (-22%), "
                       "Cautious (-25%), and Very cautious (-30%) give extra margin in heavy rain."));
    v.push_back(choice(ENHANCEMENTS, "AI pit strategies", "F1CE_AI_STRATEGIES",
                       {{"Original", nullptr},
                        {"Realistic variety (1/2/3-stop)", "1"},
                        {"Realistic + Q3 surprise light fuel", "2"}}, 0,
                       "In 100% races the original game assigns the same pit stop count to every AI team. Realistic "
                       "variety mixes 1-stop, 2-stop and 3-stop strategies across the grid (50%/75%/100% races), "
                       "staggering teammates and recalculating stint fuel automatically. 'Q3 surprise light fuel' also "
                       "gives midfield/backmarker cars qualifying in the Top 6 a lighter 2/3-stop strategy."));
    v.push_back(choice(ENHANCEMENTS, "AI pit stop speed", "F1CE_AI_PIT_SPEED",
                       {{"Original (PS3)", nullptr},
                        {"Faster (-0.7s)", "0.7"},
                        {"Fast (-1.0s)", "1.0"}}, 0,
                       "Shortens AI pit-box stop durations by 0.7 s or 1.0 s so AI pit stops remain competitive "
                       "against fast human interactive pit stops. Leaves the player's pit stop untouched."));
    v.push_back(header(ENHANCEMENTS, "Tyres"));
    v.push_back(choice(ENHANCEMENTS, "Tyre wear", "F1CE_TYRE_WEAR",
                       {{"Original", nullptr},
                        {"Mild (1.5x + grip drop)", "1.5"},
                        {"Medium (2.0x + grip drop)", "2.0"},
                        {"Realistic (2.5x + grip drop)", "1"},
                        {"High (3.5x)", "2"}}, 0,
                       "In the original game dry tyres wear very slowly and lose only 6.5-7.5% grip at 100% wear. "
                       "1.5x is ideal for 50% scaled races; 2.0x-2.5x suits 100% realistic races. Lowers the grip-drop "
                       "threshold, raises end-of-stint grip loss (soft wears faster than hard), and degrades AI tyres fairly."));
    v.push_back(choice(ENHANCEMENTS, "Soft tyre grip", "F1CE_SOFT_GRIP",
                       {{"Off (original PS3)", nullptr},
                        {"Mild (+1.1% closer to Hard)", "1.011"},
                        {"On (+2.1% balanced Soft pace)", "1"}}, 0,
                       "Boosts Dry Soft peak grip across practice, qualifying and races (fades on wet surfaces). "
                       "Mild (+1.1%, ~3.4% above Hard) narrows the Soft vs Hard lap-time gap by ~0.6-0.8 s compared "
                       "to On (+2.1%, ~4.4% above Hard). AI fresh Soft target cornering speed gains 0.8%."));
    v.push_back(choice(ENHANCEMENTS, "Tyre compound rule", "F1CE_TYRE_RULE",
                       {{"Original (2006)", nullptr},
                        {"2007+ (Soft + Hard mandatory)", "2007"},
                        {"2006 Realistic (AI uses Soft & Hard)", "2006"}}, 0,
                       "In the original 2006 game AI cars only ever run Hard tyres in the dry (grid and pit stops). "
                       "2006 Realistic gives AI Soft tyres in dry practice and qualifying and selects race tyres by stop count. "
                       "2007+ splits the AI grid across Soft and Hard with realistic Soft cornering pace/degradation and "
                       "requires both player and AI to use at least one Soft and one Hard compound in dry races (waived if "
                       "Intermediate or Wet tyres are used or the track gets wet)."));
    v.push_back(choice(ENHANCEMENTS, "Soft tyre visuals", "F1CE_SOFT_TYRE_VISUALS",
                       {{"Off (original)", nullptr},
                        {"2007-08 White groove (Soft)", "2007"},
                        {"2009+ Green sidewall (Soft)", "2009"},
                        {"2009+ Slicks + Green sidewall (Soft)", "2009_slick"},
                        {"From Season Pack (custom)", "pack"}}, 0,
                       "Visually distinguishes Dry Soft tyres from Dry Hard tyres per car (player, AI, and pit stops). "
                       "2007-08 paints the inner groove white on Soft tyres; 2009+ adds a green sidewall ring on Soft "
                       "tyres (optionally converting dry treads to smooth slicks on top of any pack). Custom loads "
                       "pack-supplied *Soft*.gtf files."));
    v.push_back(header(ENHANCEMENTS, "Quality Of Life"));
    v.push_back(choice(ENHANCEMENTS, "Dynamic weather", "F1CE_WEATHER_DYN",
                       {{"Original (PS3)", nullptr},
                        {"Realistic (more showers)", "realistic"},
                        {"Dramatic (frequent changes)", "dramatic"}}, 0,
                       "In the original game rain starts in only ~6% of races and short races (<50%) rarely have enough "
                       "750-second weather phases to transition from dry to rain. Realistic (~25-35% showers) and Dramatic "
                       "(~50-60% changeable races) raise dynamic transition frequency while preserving track climates "
                       "(e.g. Bahrain stays dry) and respecting fixed weather selections."));
    v.push_back(choice(ENHANCEMENTS, "Penalty system", "F1CE_PENALTY_MODE",
                       {{"Original (PS3, rev limiter)", nullptr},
                        {"Drive-Through (2 warnings)", "drivethrough"},
                        {"Strict Drive-Through (0 warnings)", "strict"},
                        {"Warnings only (no slowdown)", "warnings"}}, 0,
                       "Replaces the game's artificial on-track rev-limiter slowdown with realistic F1 penalties. "
                       "Drive-Through (2 warnings): minor cuts give 2 steward warnings then a Drive-Through on the 3rd "
                       "offence (pass through pit lane within 3 laps without stopping, or get Black Flagged). Blatant "
                       "shortcuts (>= 0.45 s gained or overtaking off-track) open a 5 s Give Back Time window or issue "
                       "an immediate Drive-Through. In Practice/Qualifying, cuts simply invalidate the lap time."));
    v.push_back(choice(ENHANCEMENTS, "Mechanical failures", "F1CE_RELIABILITY",
                       {{"Original (PS3)", nullptr},
                        {"Original + Player (1x, Content Manager)", "original_player"},
                        {"Realistic (2006 teams, 2-lap protection)", "realistic"},
                        {"Realistic (2006 teams, no lap protection)", "realistic_full"},
                        {"Dynamic (5-fault, fair 1.5x)", "dynamic"},
                        {"High (dramatic)", "high"}}, 0,
                       "Original + Player unlocks all 5 native PS3 failures for the human car at 1x using exact "
                       "dynamics.bin / Content Manager rates (same odds as AI, 2-lap opening protection). Realistic "
                       "gives player and AI one 2006 team-based draw per race (60% engine, 35% gearbox, 5% rear-wing). "
                       "Dynamic boosts all 5 native/CM rates equally (1.5x) for player and AI. High boosts rates strongly."));
    v.push_back(choice(ENHANCEMENTS, "Auto gearbox (broken gear)", "F1CE_AUTO_GEAR_FIX",
                       {{"Original (PS3)", nullptr},
                        {"Anti-ping-pong hysteresis (auto only)", "1"}}, 0,
                       "Adds a short hysteresis hold after automatic gearbox skips a broken intermediate gear (2nd-6th) "
                       "so RPM can stabilise instead of bouncing back and forth (e.g. 1st <-> 3rd). Leaves manual "
                       "gearbox, AI cars, and 1st/7th gear failures untouched."));
    v.push_back(choice(ENHANCEMENTS, "Oil stains", "F1CE_OIL_STAINS",
                       {{"Original (PS3)", nullptr},
                        {"Fair (AI also loses grip)", "fair"},
                        {"Off (no oil on track)", "off"}}, 0,
                       "Controls oil slicks left on track after engine failures. Fair keeps oil slicks and makes AI cars "
                       "also lose tyre grip when driving over oil. Off prevents oil slicks from spawning while keeping "
                       "engine smoke and retirements intact."));
    v.push_back(choice(ENHANCEMENTS, "On-track MFD", "F1CE_ONTRACK_MFD",
                       {{"Off (original)", nullptr},
                        {"Integrated MFD (Tyres, Bias, TC, ABS, Fuel, Wing)", "1"},
                        {"Quick D-Pad (Tyres only)", "quick"},
                        {"Keyboard only (F5/F6/F7)", "keyboard"}}, 0,
                       "On-track MFD while driving (menus, pause and replays stay normal). "
                       "Integrated MFD: 1st D-Pad press opens a 6-row Car MFD (Pit Tyre, Brake Bias, Traction Control, ABS, Fuel, Wing); "
                       "Up/Down selects the row, Left/Right adjusts live, auto-hides after 5 s. "
                       "Quick D-Pad: 1-tap pit tyres (Up=SOFT, Down=HARD, Left=INTER, Right=WET). "
                       "Keyboard only leaves the gamepad D-Pad completely untouched for the original game controls."));
    v.push_back(choice(ENHANCEMENTS, "Career mid-race save", "F1CE_CAREER_SUSPEND",
                       {{"Off (original)", nullptr},
                        {"Enabled (experimental)", "1"},
                        {"Enabled + auto-close after save", "autoexit"}}, 0,
                       "Unlocks mid-race Save & Quit and Resume in Career mode, with host sidecar persistence for "
                       "optional race states (penalties, 2006 reliability, 2007 tyre rule, dynamic weather, MFD). "
                       "'Auto-close after save' closes the game cleanly once a mid-race save finishes so the next "
                       "launch resumes from a clean memory state."));
    v.push_back(choice(ENHANCEMENTS, "Engine telemetry (MFD)", "F1CE_ENGINE_HUD",
                       {{"Off", nullptr},
                        {"Status (OK / Warning)", "status"},
                        {"Debug (% to failure)", "debug"}}, 0,
                       "Optional engine status line in the on-track MFD footer. Status shows OK / WARN 75% / BLOWN "
                       "without spoiling rolled failures. Debug shows exact % remaining to the rolled failure distance "
                       "for testing mechanical reliability."));

    // ---------------------------------------------------------------- Launcher (the theme button of the top band)
    v.push_back(choice(TOP_BAND, "Theme", "theme", {{"Light", nullptr}, {"Dark", "dark"}}, 0,
                       "The launcher's look: a white body, or a dark grey one. The carbon bands stay. The Content "
                       "Manager starts with the same theme until it is changed there (top right)."));

    // ---------------------------------------------------------------- Video
    v.push_back(choice(VIDEO, "Graphics preset", "preset",
                       {{"Original (PS3)", "original"}, {"Low", "low"}, {"Medium", "medium"}, {"High", "high"},
                        {"Custom", "custom"}},
                       0,
                       "Sets anti-aliasing, shadows, reflections, textures, car detail, motion blur and heat haze at "
                       "once. Changing one of them makes it Custom (kept for the next time Custom is picked)."));
    v.push_back(choice(VIDEO, "Renderer", "F1CE_RENDERER", {{"Vulkan", nullptr}, {"OpenGL", "opengl"}}, 0,
                       "Vulkan is faster and can pick any GPU. OpenGL runs on Windows' high-performance or power-saving GPU; "
                       "the game also uses it by itself on a GPU without Vulkan 1.3."));
    v.push_back(choice(VIDEO, "GPU", "F1CE_GPU", {{"Automatic (high performance)", nullptr}}, 0,
                       "The graphics card the game runs on."));
    v.push_back(choice(VIDEO, "Internal resolution", "F1CE_SCALE",
                       {{"720x480 (4:3, PS3 480p)", "480p:4x3"}, {"720x480 (16:9, PS3 480p)", "480p"},
                        {"720x576 (4:3, PS3 576p)", "576p:4x3"}, {"720x576 (16:9, PS3 576p)", "576p"},
                        {"904x565 (16:10)", "904x565"}, {"1280x720 (16:9, original)", nullptr},
                        {"1280x800 (16:10)", "1280x800"}, {"1440x900 (16:10)", "1440x900"},
                        {"1920x1080 (16:9)", "1.5"}, {"2560x1080 (21:9)", "2560x1080"}, {"2560x1440 (16:9)", "2"},
                        {"3440x1440 (21:9)", "3440x1440"}, {"3840x1080 (32:9)", "3840x1080"},
                        {"3840x2160 (16:9)", "3"}, {"5120x1440 (32:9)", "5120x1440"}, {"5120x2880 (16:9)", "4"}},
                       5, "The resolution the game renders at. 1280x720 is the original."));
    v.push_back(header(VIDEO, "Detail"));
    v.push_back(choice(VIDEO, "Shadow maps", "F1CE_SHADOW_RES",
                       {{"512x1024 (low)", "0.5"}, {"1024x2048 (original)", "1"}, {"Internal resolution", nullptr},
                        {"2048x4096 (high)", "2"}},
                       2, "Shadow map resolution: sharper car and track shadows, costs GPU time. 1024x2048 is the "
                          "original; Internal resolution scales it with the resolution above."));
    v.push_back(choice(VIDEO, "Textures", "F1CE_TEX_RES",
                       {{"High (original)", nullptr}, {"Medium (half size)", "1"}, {"Low (quarter size)", "2"}}, 0,
                       "Smaller textures save video memory on small GPUs."));
    v.push_back(choice(VIDEO, "Anisotropic filtering", "F1CE_ANISO",
                       {{"Off (original)", nullptr}, {"2x", "2"}, {"4x", "4"}, {"8x", "8"}}, 0,
                       "Sharper track, kerbs and walls seen at a shallow angle. The first start after turning it on "
                       "prepares the shaders again (a few minutes with OpenGL)."));
    v.push_back(choice(VIDEO, "Car detail distance", "F1CE_CAR_LOD",
                       {{"Near (x0.5, lighter)", "0.5"}, {"Original (15/25/50 m)", nullptr}, {"Far (x2)", "2"},
                        {"Very far (x4)", "4"}, {"LOD0 only", "0"}},
                       1, "How far away the cars switch to their simpler models (15, 25 and 50 m in the original). "
                          "LOD0 only: every car always uses its full model, its shadow too (for imported car models "
                          "without matching LOD1/LOD2). Costs CPU and GPU time."));
    v.push_back(choice(VIDEO, "Crowd", "F1CE_CROWD", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "Off: empty grandstands in every session, as the game does in Time Trial. A little lighter "
                       "on the CPU and GPU. The crowd's sound stays."));
    v.push_back(header(VIDEO, "Display"));
    v.push_back(toggle(VIDEO, "Full screen", "F1CE_FULLSCREEN", "Start in full screen. F11 toggles it in the game."));
    v.push_back(greyed(choice(VIDEO, "Window size", "F1CE_WINDOW",
                       {{"1280x720", nullptr}, {"1600x900", "1600x900"}, {"1920x1080", "1920x1080"},
                        {"2560x1080 (21:9)", "2560x1080"}, {"2560x1440", "2560x1440"},
                        {"3440x1440 (21:9)", "3440x1440"}, {"3840x1080 (32:9)", "3840x1080"},
                        {"3840x2160", "3840x2160"}, {"5120x1440 (32:9)", "5120x1440"}},
                       0, "The window's size when not in full screen."), "F1CE_FULLSCREEN", "1"));
    v.push_back(toggle(VIDEO, "Stretch to fill", "F1CE_STRETCH",
                       "Stretch the picture to fill the window or the screen instead of keeping its aspect ratio "
                       "(black bars)."));
    v.push_back(choice(VIDEO, "Sun exposure", "F1CE_EXPOSURE",
                       {{"Original (PS3)", nullptr}, {"Balanced", "4"}, {"Bright", "2.5"},
                        {"Custom (F9 in the game)", "custom"}},
                       0, "How dark the picture may get when facing the sun or a bright sky. Original: as on the "
                          "PS3. Balanced and Bright limit the darkening. In the game, F9 / Shift+F9 make it brighter / "
                          "darker (Ctrl+F9: original); the value is kept as Custom."));
    v.push_back(header(VIDEO, "Frame rate"));
    v.push_back(choice(VIDEO, "Vertical sync", "F1CE_VSYNC", {{"On", nullptr}, {"Off", "0"}, {"Adaptive", "-1"}}, 0,
                       "On, Off or Adaptive (no wait when a frame is late)."));
    {
        Option o = toggle(VIDEO, "Up to 60 fps", "F1CE_60FPS",
                          "Game speed unchanged. Known issues: flashing shadows, odd pit stop animations. Turn it off "
                          "if anything goes wrong.");
        o.experimental = true;
        v.push_back(o);
    }
    v.push_back(greyed(choice(VIDEO, "60 fps mode cap", "F1CE_FPS_CAP",
                              {{"None", nullptr}, {"30 fps", "30"}, {"45 fps", "45"}}, 0,
                              "With Up to 60 fps: a steady 30 or 45 fps on machines that cannot hold 60 (Steam Deck), "
                              "with that mode's frame pacing."),
                       "F1CE_60FPS", nullptr));
    v.push_back(header(VIDEO, "Anti-aliasing"));
    v.push_back(choice(VIDEO, "MSAA", "F1CE_MSAA",
                       {{"Off", "1"}, {"2x", "2"}, {"4x (original)", nullptr}, {"8x", "8"}}, 2,
                       "Smooths the edges of the 3D scene. 4x is the original; Off is the lightest on the GPU."));
    v.push_back(toggle(VIDEO, "FXAA", "F1CE_FXAA", "FXAA on the final image (softens what MSAA leaves)."));
    v.push_back(header(VIDEO, "Post-processing"));
    v.push_back(choice(VIDEO, "Post-processing", "F1CE_POSTFX", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "Off: no motion blur, bloom, light rays, depth of field or heat haze, whatever the options "
                       "below say."));
    v.push_back(greyed(choice(VIDEO, "Motion blur", "F1CE_MOTION_BLUR", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "The game's motion blur."), "F1CE_POSTFX", "0"));
    v.push_back(greyed(choice(VIDEO, "Bloom", "F1CE_BLOOM", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "The glow around bright parts of the picture."), "F1CE_POSTFX", "0"));
    v.push_back(greyed(choice(VIDEO, "Light rays", "F1CE_LIGHT_RAYS", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "The rays of light from the sun."), "F1CE_POSTFX", "0"));
    v.push_back(greyed(choice(VIDEO, "Depth of field", "F1CE_DOF", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "The blur of what is out of focus (replays, garage and menu scenes)."), "F1CE_POSTFX", "0"));
    v.push_back(greyed(choice(VIDEO, "Heat haze", "F1CE_HEAT_HAZE", {{"On (original)", nullptr}, {"Off", "0"}}, 0,
                       "The shimmer behind the cars' exhausts."), "F1CE_POSTFX", "0"));
    v.push_back(header(VIDEO, "Reflections"));
    v.push_back(choice(VIDEO, "Reflections", "F1CE_REFLECTIONS",
                       {{"Live (original)", nullptr}, {"Static", "static"}, {"Off", "0"}}, 0,
                       "Live: the cars reflect the scene as they move. Static: the scene at the start, kept until the "
                       "next one. Off: a plain sheen. Static and Off save CPU time; the options below are for Live."));
    v.push_back(choice(VIDEO, "Updates", "F1CE_CUBE_HZ",
                       {{"30 per second (original)", nullptr}, {"Every frame", "0"}, {"Every frame, 3 faces at a time", "half"},
                        {"20 per second", "20"}, {"15 per second", "15"}, {"10 per second", "10"}},
                       0, "How often the cars' reflections are drawn again. Fewer updates save CPU time. \"3 faces at a "
                          "time\" draws every frame but only half of the reflection map, alternating: smooth and cheaper."));
    v.push_back(choice(VIDEO, "Resolution", "F1CE_CUBE_RES",
                       {{"64x64 (very low)", "0.25"}, {"128x128 (low)", "0.5"}, {"256x256 (original)", "1"},
                        {"Internal resolution", nullptr}, {"512x512 (high)", "2"}},
                       3, "The reflection map's faces. 256x256 is the original."));
    v.push_back(choice(VIDEO, "Distance", "F1CE_CUBE_DIST",
                       {{"Original", nullptr}, {"200 m", "200"}, {"100 m", "100"}, {"50 m", "50"}, {"25 m", "25"}}, 0,
                       "How far the cars' reflections show the scenery. Shorter saves some CPU time."));

    // ---------------------------------------------------------------- Quick Race ("Game menu": unset)
    const char* qr = "Used by the next Quick Race in place of the game menu's choice (the menu still shows its own).";
    v.push_back(choice(QUICK_RACE, "Circuit", "F1CE_QR_TRACK",
                       {{"Game menu", nullptr}, {"Bahrain (Sakhir)", "bahrain"}, {"Malaysia (Sepang)", "malaysia"},
                        {"Australia (Melbourne)", "melbourne"}, {"San Marino (Imola)", "sanmarino"},
                        {"Europe (Nürburgring)", "nurburgring"}, {"Spain (Barcelona)", "spain"}, {"Monaco", "monaco"},
                        {"Great Britain (Silverstone)", "silverstone"}, {"Canada (Montréal)", "canada"},
                        {"USA (Indianapolis)", "indy"}, {"France (Magny-Cours)", "france"},
                        {"Germany (Hockenheim)", "hockenheim"}, {"Hungary (Budapest)", "hungary"},
                        {"Turkey (Istanbul)", "istanbul"}, {"Italy (Monza)", "monza"}, {"China (Shanghai)", "shanghai"},
                        {"Japan (Suzuka)", "suzuka"}, {"Brazil (Interlagos)", "brazil"}},
                       0, qr));
    v.push_back(choice(QUICK_RACE, "Driver", "F1CE_QR_DRIVER",
                       {{"Game menu", nullptr}, {"F. Alonso (Renault)", "falonso"},
                        {"G. Fisichella (Renault)", "gfisichella"}, {"K. Räikkönen (McLaren)", "kraikkonen"},
                        {"J. Montoya (McLaren)", "jmontoya"}, {"M. Schumacher (Ferrari)", "mschumacher"},
                        {"F. Massa (Ferrari)", "fmassa"}, {"R. Schumacher (Toyota)", "rschumacher"},
                        {"J. Trulli (Toyota)", "jtrulli"}, {"M. Webber (Williams)", "mwebber"},
                        {"N. Rosberg (Williams)", "nrosberg"}, {"R. Barrichello (Honda)", "rbarrichello"},
                        {"J. Button (Honda)", "jbutton"}, {"D. Coulthard (Red Bull)", "dcoulthard"},
                        {"C. Klien (Red Bull)", "cklien"}, {"N. Heidfeld (BMW Sauber)", "nheidfeld"},
                        {"J. Villeneuve (BMW Sauber)", "jvilleneuve"}, {"T. Monteiro (MF1)", "tmonteiro"},
                        {"C. Albers (MF1)", "calbers"}, {"V. Liuzzi (Toro Rosso)", "vliuzzi"},
                        {"S. Speed (Toro Rosso)", "sspeed"}, {"T. Sato (Super Aguri)", "tsato"},
                        {"Y. Ide (Super Aguri)", "yide"}},
                       0, qr));
    v.push_back(choice(QUICK_RACE, "Race distance", "F1CE_QR_DISTANCE",
                       {{"Game menu", nullptr}, {"10%", "10"}, {"20%", "20"}, {"30%", "30"}, {"50%", "50"},
                        {"75%", "75"}, {"100%", "100"}},
                       0, qr));
    v.push_back(choice(QUICK_RACE, "Weather", "F1CE_QR_WEATHER",
                       {{"Game menu", nullptr}, {"Variable", "variable"}, {"Sunny", "sunny"}, {"Cloudy", "cloudy"},
                        {"Light rain", "lightrain"}, {"Heavy rain", "heavyrain"}},
                       0, qr));
    v.push_back(choice(QUICK_RACE, "Opponent AI", "F1CE_QR_AI",
                       {{"Game menu", nullptr}, {"Easy", "easy"}, {"Medium", "medium"}, {"Hard", "hard"}}, 0, qr));
    v.push_back(choice(QUICK_RACE, "Fuel use & tyre wear", "F1CE_QR_FUEL",
                       {{"Game menu", nullptr}, {"Off", "off"}, {"Scaled", "scaled"}, {"Realistic", "realistic"}}, 0, qr));
    v.push_back(choice(QUICK_RACE, "Crash damage", "F1CE_QR_DAMAGE", {{"Game menu", nullptr}, {"Off", "0"}, {"On", "1"}},
                       0, qr));
    v.push_back(choice(QUICK_RACE, "Component failure", "F1CE_QR_FAILURES",
                       {{"Game menu", nullptr}, {"Off", "0"}, {"On", "1"}}, 0, qr));
    v.push_back(choice(QUICK_RACE, "Penalties", "F1CE_QR_PENALTIES", {{"Game menu", nullptr}, {"Off", "0"}, {"On", "1"}},
                       0, qr));

    // ---------------------------------------------------------------- Multiplayer (runtime/hle_net.cpp)
    v.push_back(header(MULTIPLAYER, "Virtual LAN"));
    v.push_back(choice(MULTIPLAYER, "Room", "F1CE_NET_MODE",
                       {{"None (this PC only)", nullptr}, {"Host a room", "host"}, {"Join a room", "join"}}, 0,
                       "In the game: Multiplayer > Play LAN. Everyone in a room plays on one virtual LAN: the host's "
                       "game runs the room, the others join it by address. The host forwards the room's TCP port."));
    v.push_back(greyed(text(MULTIPLAYER, "Your name", "F1CE_NET_NAME",
                            "Shown in the room's member list (the game asks for its own LAN user name too)."),
                       "F1CE_NET_MODE", nullptr));
    v.push_back(greyed(text(MULTIPLAYER, "Host address", "F1CE_NET_ADDR",
                            "Join a room: the host's IP address or name, optionally :port."),
                       "F1CE_NET_MODE", "host"));
    v.push_back(greyed(text(MULTIPLAYER, "Room port", "F1CE_NET_PORT",
                            "TCP port of the room (default 51015). Host: forward it in your router."),
                       "F1CE_NET_MODE", nullptr));
    v.push_back(greyed(text(MULTIPLAYER, "Room password", "F1CE_NET_PASSWORD",
                            "Optional. Host: only players giving the same password can join."),
                       "F1CE_NET_MODE", nullptr));

    // ---------------------------------------------------------------- Developer Tools (README, "Debugging aids")
    v.push_back(header(DEVELOPER, "Logging and profiling"));
    v.push_back(toggle(DEVELOPER, "--trace", "--trace", "Logs every HLE call and syscall (very slow)."));
    v.push_back(toggle(DEVELOPER, "F1CE_PROFILE", "F1CE_PROFILE", "Every few seconds: what each guest thread spends its time on."));
    v.push_back(toggle(DEVELOPER, "F1CE_THREAD_CPU", "F1CE_THREAD_CPU", "With the cpu: line every 5 s, the cores each thread used."));
    v.push_back(toggle(DEVELOPER, "F1CE_USLEEP_LOG", "F1CE_USLEEP_LOG", "sys_timer_usleep requests per second by size, and the callers of short ones."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_DMA_STATS", "F1CE_SPU_DMA_STATS", "Every 10 s per SPU worker: DMA and atomic commands by workload, pc and command."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_DMA_DIAG", "F1CE_SPU_DMA_DIAG", "Per-DMA diagnostics of the SPURS workloads (costs a shared atomic per DMA)."));
    v.push_back(toggle(DEVELOPER, "F1CE_TASK_DMA_LOG", "F1CE_TASK_DMA_LOG", "Logs each distinct DMA of the SPURS tasks once."));
    v.push_back(toggle(DEVELOPER, "F1CE_PM_SKIP_LOG", "F1CE_PM_SKIP_LOG", "Logs the job that follows 96+ skip entries of a job queue."));
    v.push_back(toggle(DEVELOPER, "F1CE_RUMBLE_LOG", "F1CE_RUMBLE_LOG", "Logs the player-car data that drives the gamepad vibration."));
    v.push_back(toggle(DEVELOPER, "F1CE_WHEEL_LOG", "F1CE_WHEEL_LOG", "Logs the steering wheel's reports, force commands and the forces sent to it."));
    v.push_back(toggle(DEVELOPER, "F1CE_DUMP_SHADERS", "F1CE_DUMP_SHADERS", "Writes the generated shaders (fp_<hash>.glsl, vp_<hash>.glsl)."));
    v.push_back(header(DEVELOPER, "Timing and threads"));
    v.push_back(choice(DEVELOPER, "F1CE_PIN", "F1CE_PIN", {{"Default", nullptr}, {"0: no pinning", "0"}, {"1: main PPU too", "1"}}, 0,
                       "Thread pinning to cores."));
    v.push_back(toggle(DEVELOPER, "F1CE_60FPS_NOHOLD", "F1CE_60FPS_NOHOLD", "With 60 fps: a stopped car in a race is not held at 30 fps."));
    v.push_back(toggle(DEVELOPER, "F1CE_TICKS_FIXED", "F1CE_TICKS_FIXED", "With 60 fps: exactly one tick per frame whatever the time."));
    v.push_back(toggle(DEVELOPER, "F1CE_SHAKE_FILTER=0", "F1CE_SHAKE_FILTER", "With 60 fps: turns off the grid shake filter.", "0"));
    v.push_back(toggle(DEVELOPER, "F1CE_SPIN_WAIT", "F1CE_SPIN_WAIT", "Spinning waits as before 2026-11-06 (A/B comparisons)."));
    v.push_back(toggle(DEVELOPER, "F1CE_TASK_THREADS", "F1CE_TASK_THREADS", "A new thread per SPURS task as before 2026-11-06."));
    v.push_back(toggle(DEVELOPER, "F1CE_PRIO=0", "F1CE_PRIO", "All threads at normal priority as before 2026-11-06.", "0"));
    v.push_back(toggle(DEVELOPER, "F1CE_SPURS_POLL", "F1CE_SPURS_POLL", "Polls every SPURS workload continuously instead of only signalled ones."));
    v.push_back(header(DEVELOPER, "SPU and job manager"));
    v.push_back(toggle(DEVELOPER, "F1CE_PM_NATIVE=0", "F1CE_PM_NATIVE", "Job manager functions as SPU code instead of their native versions.", "0"));
    v.push_back(toggle(DEVELOPER, "F1CE_PM_CHECK", "F1CE_PM_CHECK", "Every 64th native job manager call also runs interpreted on copies; logs differences."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_NOAOT", "F1CE_SPU_NOAOT", "Interprets all SPU code."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_NOCLUSTER", "F1CE_SPU_NOCLUSTER", "Single-block SPU translations only (no clusters)."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_VERIFY", "F1CE_SPU_VERIFY", "Compares every SPU block with the LS before it runs (slower)."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_NOIDIOM", "F1CE_SPU_NOIDIOM", "Runs the table-building SPU loops as translated."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_NOFASTCULL", "F1CE_SPU_NOFASTCULL", "Geometry job transform and cull as translated, not native."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_CULL_CHECK", "F1CE_SPU_CULL_CHECK", "Every 64th transform/cull also runs interpreted on copies; logs differences."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_NOCULL", "F1CE_SPU_NOCULL", "Geometry jobs keep all triangles (fewer SPU, more renderer work)."));
    v.push_back(toggle(DEVELOPER, "F1CE_NO_LINEGEN", "F1CE_NO_LINEGEN", "SPU PUTLLC compares line data only (no write generation)."));
    v.push_back(toggle(DEVELOPER, "F1CE_SPU_BENCH", "F1CE_SPU_BENCH", "SPU interpreter benchmark and shufb self-test."));
    v.push_back(text(DEVELOPER, "F1CE_SPU_DUMP_BLOCKS", "File: records SPU blocks without a translation (input of tools/spu_aot.py)."));
    v.push_back(text(DEVELOPER, "F1CE_HOST_PROFILE", "Seconds: then samples the SPU worker threads for 10 s (hottest host functions)."));
    v.push_back(text(DEVELOPER, "F1CE_SPU_PROFILE", "Seconds after the SPU workers start: samples workload and SPU pc every ms for 10 s."));
    v.push_back(text(DEVELOPER, "F1CE_SPURS_SPUS", "SPU worker threads (default 5; 6 works, 7 and 8 hang at boot)."));
    v.push_back(text(DEVELOPER, "F1CE_CPUS", "Runs on the first n logical processors only (8 = Steam Deck class)."));
    v.push_back(header(DEVELOPER, "Renderer"));
    v.push_back(toggle(DEVELOPER, "F1CE_SYNC_COMPILE", "F1CE_SYNC_COMPILE", "Links shader programs on the render thread."));
    v.push_back(toggle(DEVELOPER, "F1CE_NO_PRECOMPILE", "F1CE_NO_PRECOMPILE", "Skips the start-up shader phase."));
    v.push_back(toggle(DEVELOPER, "F1CE_GL_FINISH", "F1CE_GL_FINISH", "Waits for the GPU every frame (tells GPU-bound from CPU-bound)."));
    v.push_back(toggle(DEVELOPER, "F1CE_FIFO_VERIFY", "F1CE_FIFO_VERIFY", "Re-reads each RSX command header shortly after it ran."));
    v.push_back(toggle(DEVELOPER, "F1CE_VK_VALIDATION", "F1CE_VK_VALIDATION", "Vulkan validation layers (needs the Vulkan SDK)."));
    v.push_back(toggle(DEVELOPER, "F1CE_CUBE_SKIP", "F1CE_CUBE_SKIP", "Never renders the reflection cube map (measurement only)."));
    v.push_back(toggle(DEVELOPER, "F1CE_TEX_CPU", "F1CE_TEX_CPU", "Texture decoding on the CPU."));
    v.push_back(toggle(DEVELOPER, "F1CE_VTX_CPU", "F1CE_VTX_CPU", "Vertex attributes converted on the CPU."));
    v.push_back(toggle(DEVELOPER, "F1CE_NO_IDX_ARENA", "F1CE_NO_IDX_ARENA", "An element buffer per index list."));
    v.push_back(toggle(DEVELOPER, "F1CE_TEX_NOMEMO", "F1CE_TEX_NOMEMO", "No per-unit texture memo."));
    v.push_back(toggle(DEVELOPER, "F1CE_TEX_NOSKIP", "F1CE_TEX_NOSKIP", "Renderer cache off (to bisect rendering bugs)."));
    v.push_back(toggle(DEVELOPER, "F1CE_TEX_NOSTATIC", "F1CE_TEX_NOSTATIC", "Renderer cache off (to bisect rendering bugs)."));
    v.push_back(toggle(DEVELOPER, "F1CE_VTX_NOCACHE", "F1CE_VTX_NOCACHE", "Renderer cache off (to bisect rendering bugs)."));
    v.push_back(toggle(DEVELOPER, "F1CE_VTX_NOSTATIC", "F1CE_VTX_NOSTATIC", "Renderer cache off (to bisect rendering bugs)."));
    v.push_back(toggle(DEVELOPER, "F1CE_VTX_NOSUBDATA", "F1CE_VTX_NOSUBDATA", "Renderer cache off (to bisect rendering bugs)."));
    v.push_back(toggle(DEVELOPER, "F1CE_RAIN_SMOOTH=0", "F1CE_RAIN_SMOOTH", "Screen rain drops without the 3x3 tent filter.", "0"));
    v.push_back(text(DEVELOPER, "F1CE_CUBE_FACES", "Reflection cube map faces rendered per frame, in turn (1-6, default 6)."));
    v.push_back(text(DEVELOPER, "F1CE_MAX_FRAMES_AHEAD", "Frames the PPU may queue ahead of the renderer (default 1)."));
    v.push_back(text(DEVELOPER, "F1CE_SKIP_FN", "Measurement only: these render functions (hex, comma separated) return at once."));
    v.push_back(header(DEVELOPER, "Captures and tests"));
    v.push_back(choice(DEVELOPER, "F1CE_AI_DRIVE", "F1CE_AI_DRIVE",
                       {{"Off", nullptr}, {"F8 toggles AI driving", "key"}, {"AI from the start (F8 toggles)", "0"}}, 0,
                       "The AI drives the player's car, as after a black flag: F8 toggles it in a race."));
    v.push_back(text(DEVELOPER, "F1CE_DUMP_FRAMES", "Saves every N-th frame as frame_*.argb (tools/frames_to_png.py)."));
    v.push_back(text(DEVELOPER, "F1CE_DUMP_WINDOW", "Saves the window after presentation every n-th frame."));
    v.push_back(text(DEVELOPER, "F1CE_TRACE_FRAME", "Logs every draw of frame n (program, target, state, textures)."));
    v.push_back(text(DEVELOPER, "F1CE_FLIP_LOG", "<first>,<count>: per flip, displayed buffer and draws per render target."));
    v.push_back(text(DEVELOPER, "F1CE_MEM_DUMP", "Input times (s,s,..): saves the data segment and user memory as mem_<s>.bin."));
    v.push_back(text(DEVELOPER, "F1CE_QUIT_AFTER_3D", "Exits that many seconds after the first 3D scene (saves the last frame)."));
    v.push_back(text(DEVELOPER, "F1CE_INPUT", "Scripted pad presses, e.g. 9:start,13:cross (seconds since start)."));
    v.push_back(text(DEVELOPER, "F1CE_INPUT_RECORD", "File: records the player's input in F1CE_INPUT syntax."));
    v.push_back(text(DEVELOPER, "F1CE_AUDIO3D_HZ", "Updates/s: each 3D sound source (volume, pan, Doppler) at most n times a second (30 = PS3)."));
    v.push_back(text(DEVELOPER, "F1CE_ENGINE_SND_HZ", "Updates/s: each car's engine sound (grain engine) at most n times a second."));
    {
        Option o = text(DEVELOPER, "extra", "Any other variables: NAME=value, separated by spaces.");
        o.label = "Other variables";
        v.push_back(o);
    }
    return v;
}

std::vector<Option> g_options;

// graphics presets: graphics_presets.h (shared with the game's Display Settings menu), in the order of the preset
// choices, Custom last

const char* value(const Option& o) { return o.kind == CHOICE ? o.choices[o.sel].value : nullptr; }
bool same(const char* a, const char* b) { return a && b ? !strcmp(a, b) : a == b; }
void select_value(Option& o, const char* v) {   // unknown values leave the selection alone
    for (size_t i = 0; i < o.choices.size(); i++)
        if (same(o.choices[i].value, v)) {
            o.sel = (int)i;
            return;
        }
}
bool is_preset_option(const Option& o) {
    for (const char* e : PRESET_ENVS)
        if (!strcmp(o.key, e)) return true;
    return false;
}
int matching_preset() {
    for (int p = 0; p < PRESET_CUSTOM; p++) {
        bool ok = true;
        for (int i = 0; i < PRESET_N && ok; i++) ok = same(value(*find(PRESET_ENVS[i])), PRESETS[p][i]);
        if (ok) return p;
    }
    return PRESET_CUSTOM;
}
void save_custom(Ini& ini) {   // "" for the unset choice (a missing key: never saved)
    for (const char* e : PRESET_ENVS) {
        const char* v = value(*find(e));
        ini.set(CUSTOM_SECTION, e, v ? v : "");
    }
}
void apply_preset(int p, const Ini& ini) {
    if (p < PRESET_CUSTOM) {
        for (int i = 0; i < PRESET_N; i++) select_value(*find(PRESET_ENVS[i]), PRESETS[p][i]);
        return;
    }
    for (const char* e : PRESET_ENVS)
        if (const std::string* v = ini.get(CUSTOM_SECTION, e)) select_value(*find(e), v->empty() ? nullptr : v->c_str());
}

// ---------------------------------------------------------------- season packs, helmet packs, GPUs
// one choice per folder of <data dir>/<folder>: the folder name is the pack's name and the variable's value
void add_packs(const char* key, const char* folder) {
    static std::list<std::vector<std::string>> lists;   // (the values point into these: kept alive)
    std::vector<std::string>& names = lists.emplace_back();
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(P(g_data_dir) / folder, ec))
        if (e.is_directory(ec) && S(e.path().filename())[0] != '.') names.push_back(S(e.path().filename()));
    std::sort(names.begin(), names.end());
    Option& o = *find(key);
    for (const std::string& n : names) o.choices.push_back({n, n.c_str()});
}

// one choice per PNG of <data dir>/TV_LOGOS the game accepts (overlay.cpp: at most 512x512 pixels and 1 MB): the file
// name is the value, shown without its extension and with spaces for underscores
void add_tv_logos() {
    static std::list<std::string> values;   // (the choices' values point into these)
    std::vector<std::pair<std::string, std::string>> logos;   // label, file
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(P(g_data_dir) / "TV_LOGOS", ec)) {
        std::string ext = S(e.path().extension());
        for (char& c : ext) c = (char)tolower((unsigned char)c);
        if (!e.is_regular_file(ec) || ext != ".png" || e.file_size(ec) > 1024 * 1024) continue;
        unsigned char h[24] = {};
        std::ifstream f(e.path(), std::ios::binary);
        if (!f.read((char*)h, sizeof(h)) || memcmp(h, "\x89PNG\r\n\x1a\n", 8) || memcmp(h + 12, "IHDR", 4)) continue;
        const unsigned w = h[16] << 24 | h[17] << 16 | h[18] << 8 | h[19], hh = h[20] << 24 | h[21] << 16 | h[22] << 8 | h[23];
        if (!w || !hh || w > 512 || hh > 512) continue;
        std::string label = S(e.path().stem());
        std::replace(label.begin(), label.end(), '_', ' ');
        logos.emplace_back(label, S(e.path().filename()));
    }
    std::sort(logos.begin(), logos.end());
    Option& o = *find("F1CE_TV_LOGO");
    for (const auto& [label, file] : logos) o.choices.push_back({label, values.emplace_back(file).c_str()});
}

// ---------------------------------------------------------------- Quick Race drivers of the season pack
// A small JSON reader for the pack's DATABASE/entities.json (season_pack.py writes it): objects, arrays, strings
// (UTF-8, \u escapes), numbers, true/false/null.
struct Json {
    enum Type { NUL, BOOL, NUM, STR, ARR, OBJ } type = NUL;
    std::string s;
    std::vector<Json> a;
    std::vector<std::pair<std::string, Json>> o;
    const Json* get(const char* k) const {
        for (const auto& [name, v] : o)
            if (name == k) return &v;
        return nullptr;
    }
    std::string str(const char* k) const {
        const Json* v = get(k);
        return v && v->type == STR ? v->s : std::string();
    }
};
struct JsonReader {
    const std::string& t;
    size_t i = 0;
    bool ok = true;
    void ws() { while (i < t.size() && strchr(" \t\r\n", t[i])) i++; }
    bool eat(char c) { ws(); if (i < t.size() && t[i] == c) { i++; return true; } return false; }
    std::string string() {
        std::string out;
        if (!eat('"')) { ok = false; return out; }
        while (i < t.size() && t[i] != '"') {
            char c = t[i++];
            if (c != '\\' || i >= t.size()) { out += c; continue; }
            c = t[i++];
            if (c == 'u' && i + 4 <= t.size()) {
                const unsigned u = (unsigned)strtoul(t.substr(i, 4).c_str(), nullptr, 16);
                i += 4;
                if (u < 0x80) out += (char)u;
                else if (u < 0x800) { out += (char)(0xC0 | u >> 6); out += (char)(0x80 | (u & 0x3F)); }
                else { out += (char)(0xE0 | u >> 12); out += (char)(0x80 | (u >> 6 & 0x3F)); out += (char)(0x80 | (u & 0x3F)); }
            } else {
                out += c == 'n' ? '\n' : c == 't' ? '\t' : c == 'r' ? '\r' : c == 'b' ? '\b' : c == 'f' ? '\f' : c;
            }
        }
        if (i >= t.size()) ok = false;
        i++;
        return out;
    }
    Json value(int depth = 0) {
        Json v;
        ws();
        if (i >= t.size() || depth > 64) { ok = false; return v; }
        if (t[i] == '{') {
            i++;
            v.type = Json::OBJ;
            if (eat('}')) return v;
            do {
                std::string k = string();
                if (!ok || !eat(':')) { ok = false; return v; }
                v.o.emplace_back(std::move(k), value(depth + 1));
            } while (ok && eat(','));
            if (!eat('}')) ok = false;
        } else if (t[i] == '[') {
            i++;
            v.type = Json::ARR;
            if (eat(']')) return v;
            do v.a.push_back(value(depth + 1));
            while (ok && eat(','));
            if (!eat(']')) ok = false;
        } else if (t[i] == '"') {
            v.type = Json::STR;
            v.s = string();
        } else {   // number, true, false, null: kept as text
            const size_t b = i;
            while (i < t.size() && !strchr(",]} \t\r\n", t[i])) i++;
            v.s = t.substr(b, i - b);
            v.type = v.s == "null" ? Json::NUL : (v.s == "true" || v.s == "false") ? Json::BOOL : Json::NUM;
            if (b == i) ok = false;
        }
        return v;
    }
};

// The Driver row of QUICK RACE: the drivers of the pack's current teams, as its Quick Race menu lists them (the
// "online" team is the Multiplayer placeholder), "F. Alonso (McLaren)" with the driver id as the value (packs keep the
// 2006 ids: in 2007 jmontoya is L. Hamilton). No pack, or one without DATABASE/entities.json: the 2006 drivers. The
// driver chosen stays when the new list has it, else the row goes back to Game menu.
void load_pack_drivers(const std::string& pack) {
    Option& o = *find("F1CE_QR_DRIVER");
    static const std::vector<Choice> base = o.choices;   // (make_options: Game menu and the 2006 drivers)
    static std::list<std::string> values;                // (the choices' values point into these)
    const std::string keep = value(o) ? value(o) : "";
    std::vector<Choice> list = {base[0]};
    if (!pack.empty()) {
        std::ifstream f(P(g_data_dir) / "MODS" / P(pack) / "DATABASE" / "entities.json", std::ios::binary);
        std::string text((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
        JsonReader r{text};
        const Json root = text.empty() ? Json() : r.value();
        const Json* teams = r.ok ? root.get("teams") : nullptr;
        const Json* drivers = r.ok ? root.get("drivers") : nullptr;
        if (teams && drivers && teams->type == Json::ARR && drivers->type == Json::ARR) {
            auto name_of = [&](const std::string& id) {
                for (const Json& d : drivers->a)
                    if (d.str("id") == id) return d.str("short_name").empty() ? id : d.str("short_name");
                return id;
            };
            for (const Json& t : teams->a) {
                std::string team = t.str("name"), lower = team;
                for (char& c : lower) c = (char)tolower((unsigned char)c);
                if (t.str("era") != "current" || lower == "online") continue;
                for (const char* seat : {"driver1", "driver2"}) {
                    const std::string id = t.str(seat);
                    if (id.empty()) continue;
                    list.push_back({name_of(id) + " (" + team + ")", values.emplace_back(id).c_str()});
                }
            }
        }
    }
    if (list.size() == 1) list = base;
    o.choices = list;
    o.sel = 0;
    for (size_t i = 1; i < list.size(); i++)
        if (keep == list[i].value) o.sel = (int)i;
}

// one choice per GPU (DXGI adapter, software ones left out); the value is its PCI ids "vvvv:dddd" (hex), which the
// Vulkan renderer looks for (runtime/rsx_vk.cpp). OpenGL takes the GPU from Windows' graphics preference of f1ce.exe
// (set_gpu_preference), which names only the power-saving or the high-performance GPU: any other is Vulkan only.
struct Gpu { std::string label, value; int pref; };   // pref: Windows' GpuPreference, 1 power saving, 2 high performance
std::vector<Gpu> g_gpus;
void add_gpus() {
#ifdef _WIN32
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
    auto eq = [](LUID a, LUID b) { return a.LowPart == b.LowPart && a.HighPart == b.HighPart; };
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        const DXGI_ADAPTER_DESC1 d = desc(a);
        if (d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;
        char v[16];
        snprintf(v, sizeof(v), "%04x:%04x", d.VendorId, d.DeviceId);
        if (std::any_of(g_gpus.begin(), g_gpus.end(), [&](const Gpu& g) { return g.value == v; })) continue;
        g_gpus.push_back({U(d.Description), v, eq(d.AdapterLuid, fast) ? 2 : eq(d.AdapterLuid, low) ? 1 : 0});
    }
    f->Release();
#endif
    if (g_gpus.size() > 1)
        for (Gpu& g : g_gpus) g.label += g.pref == 2 ? " (high performance)" : g.pref == 1 ? " (power saving)" : " (Vulkan only)";
    Option& o = *find("F1CE_GPU");
    for (const Gpu& g : g_gpus) o.choices.push_back({g.label, g.value.c_str()});
}

#ifdef _WIN32
// Windows' per-application graphics preference (Settings > System > Display > Graphics): "GpuPreference=n;" in the
// value named after f1ce.exe under HKCU\Software\Microsoft\DirectX\UserGpuPreferences, the GPU OpenGL runs on.
// Automatic asks for the high-performance GPU but keeps a preference the player set there themselves; the one the
// launcher wrote last is remembered in the ini to tell them apart.
void set_gpu_preference(const std::wstring& exe, Ini& ini) {
    const char* v = value(*find("F1CE_GPU"));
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
    if (!v && have && have != ini.get_int("game", "gpu_preference", 0)) {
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
    ini.set("game", "gpu_preference", std::to_string(want));
}
#endif

// The game is built for two x86-64 levels (F1CE_ARCH in CMakeLists.txt): f1ce for v3 (AVX2) and f1ce_compat for v2
// (SSE4.2). On a CPU below its level an executable dies with an illegal instruction before it can open its log, so the
// launcher picks: what the CPU lacks for `level` (3 or 2), empty when nothing.
std::string missing_cpu_features(int level) {
#if defined(__x86_64__) || defined(__i386__)
    unsigned a, b, c, d;
    std::string m;
    auto need = [&](bool ok, const char* name) { if (!ok) m += (m.empty() ? "" : ", ") + std::string(name); };
    if (!__get_cpuid(1, &a, &b, &c, &d)) return "CPUID";
    const bool osxsave = c & bit_OSXSAVE;
    unsigned lo = 0, hi = 0;
    if (osxsave) __asm__("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    need(c & bit_SSSE3, "SSSE3");
    need(c & bit_SSE4_1, "SSE4.1");
    need(c & bit_SSE42, "SSE4.2");
    need(c & bit_POPCNT, "POPCNT");
    if (level < 3) return m;
    need((c & bit_AVX) && osxsave && (lo & 6) == 6, "AVX");
    need(c & bit_FMA, "FMA3");
    need(c & bit_F16C, "F16C");
    need(c & bit_MOVBE, "MOVBE");
    if (!__get_cpuid_count(7, 0, &a, &b, &c, &d)) b = 0;
    need(b & bit_AVX2, "AVX2");
    need(b & bit_BMI, "BMI1");
    need(b & bit_BMI2, "BMI2");
    if (!__get_cpuid(0x80000001, &a, &b, &c, &d)) c = 0;
    need(c & bit_LZCNT, "LZCNT");
    return m;
#else
    return {};
#endif
}

void set_env(const char* name, const char* v) {
#ifdef _WIN32
    SetEnvironmentVariableW(W(name).c_str(), v ? W(v).c_str() : nullptr);
#else
    if (v) setenv(name, v, 1);
    else unsetenv(name);
#endif
}
}  // namespace

std::string Option::value_label() const {
    switch (kind) {
        case CHOICE: return choices[sel].label;
        case TOGGLE: return sel ? "On" : "Off";
        case TEXT: return text.empty() ? "(not set)" : text;
        case ACTION: return text;
        default: return {};
    }
}

std::vector<Option>& all() { return g_options; }
bool disabled(const Option& o) {
    if (!o.off_key) return false;
    const Option* k = find(o.off_key);
    if (!k) return false;
    return same(k->kind == TOGGLE ? (k->sel ? k->on : nullptr) : value(*k), o.off_value);
}
Option* find(const char* key) {
    for (Option& o : g_options)
        if (!strcmp(o.key, key)) return &o;
    return nullptr;
}
bool dark_theme() {
    const Option* t = find("theme");
    return t && value(*t) && !strcmp(value(*t), "dark");
}
void set_dark_theme(bool dark) {
    if (Option* t = find("theme")) t->sel = dark ? 1 : 0;
}

void init(const std::string& exe_dir) {
    g_exe_dir = exe_dir;
    while (!g_exe_dir.empty() && (g_exe_dir.back() == '/' || g_exe_dir.back() == '\\')) g_exe_dir.pop_back();
    const char* data_env = getenv("F1CE_DATA_DIR");
    // installed by RecompLauncher (recomplauncher.json): its data folder for the game, which it keeps through updates,
    // backs up and moves with the game ({data}), unless F1CE_DATA_DIR names one: RECOMPLAUNCHER_DATA when it starts
    // the game, recompdata next to the launcher when the player opens the launcher themselves
    const char* recomp_env = getenv("RECOMPLAUNCHER_DATA");
    std::string recomp_data = recomp_env ? recomp_env : "";
    std::error_code rec;
    if (recomp_data.empty() && fs::is_directory(P(g_exe_dir) / "recompdata", rec)) recomp_data = S(P(g_exe_dir) / "recompdata");
    const bool recomp = (!data_env || !*data_env) && !recomp_data.empty();
    if (recomp) data_env = recomp_data.c_str();
    g_data_dir = data_env && *data_env ? data_env : g_exe_dir;
    while (!g_data_dir.empty() && (g_data_dir.back() == '/' || g_data_dir.back() == '\\')) g_data_dir.pop_back();
    g_options = make_options();
    if (recomp) {   // the release's wheel profiles, environment presets and TV logos, read from the data folder:
        std::error_code ec;   // copied when missing, the player's own edits are kept (as the Linux AppRun does)
        for (const char* d : {"wheels", "ENVIRONMENTS", "TV_LOGOS"})
            if (fs::is_directory(P(g_exe_dir) / d, ec))
                fs::copy(P(g_exe_dir) / d, P(g_data_dir) / d, fs::copy_options::recursive | fs::copy_options::skip_existing, ec);
    }
    if (!data_env || !*data_env) {   // older versions ran the game in the parent folder: copy the saves from there once (the old folder is left alone)
        std::error_code ec;
        const fs::path data = P(g_exe_dir) / "ps3_data", old = P(g_exe_dir).parent_path() / "ps3_data";
        if (!fs::exists(data, ec) && fs::is_directory(old / "dev_hdd0" / "home", ec))
            fs::copy(old, data, fs::copy_options::recursive, ec);
    }
    add_packs("F1CE_MOD_PACK", "MODS");
    add_packs("F1CE_HELMET_PACK", "PLAYER_HELMETS");
    add_packs("F1CE_RACE_ENV", "ENVIRONMENTS");
    add_packs("F1CE_TT_ENV", "ENVIRONMENTS");
    add_tv_logos();
    add_gpus();
    update_shader_cache_label();
}
const std::string& exe_dir() { return g_exe_dir; }
const std::string& data_dir() { return g_data_dir; }
bool dev_mode() { return g_dev_mode; }
std::string ini_path() { return S(P(g_data_dir) / "f1ce_launcher.ini"); }
std::string& game_path() { return g_game_path; }

// the Sun exposure's Custom choice shows the range the game saved with F9 (F1CE_EXPOSURE_CUSTOM, 0 = unlimited)
void exposure_custom_label(const Ini& ini) {
    Option& o = *find("F1CE_EXPOSURE");
    const std::string* v = ini.get("options", "F1CE_EXPOSURE_CUSTOM");
    const float r = v ? (float)atof(v->c_str()) : -1.0f;
    char b[64];
    if (r < 0.0f) snprintf(b, sizeof(b), "Custom (F9 in the game)");
    else if (r == 0.0f) snprintf(b, sizeof(b), "Custom: unlimited (F9 in the game)");
    else snprintf(b, sizeof(b), "Custom: x%g (F9 in the game)", r);
    for (Choice& ch : o.choices)
        if (ch.value && !strcmp(ch.value, "custom")) ch.label = b;
}

// what the game itself may have written to the ini while it ran: F9's custom sun exposure, and the options of its
// Display Settings and Advanced Settings (runtime/hle_settings.cpp), and the custom environments saved in Environment
// Mode (runtime/custom_env.cpp); taken back, as if loaded
void game_exited(Ini& ini) {
    Ini file;
    if (!file.load(ini_path())) return;
    static const char* const keys[] = {
        "preset",          "F1CE_SCALE",       "F1CE_EXPOSURE", "F1CE_EXPOSURE_CUSTOM", "F1CE_RENDERER", "F1CE_GPU",
        "F1CE_ANISO",      "F1CE_60FPS",       "F1CE_CROWD",    "F1CE_FULLSCREEN",      "F1CE_WINDOW",   "F1CE_STRETCH",
        "F1CE_VSYNC",      "F1CE_FPS_CAP",     "F1CE_FXAA",     "F1CE_POSTFX",          "F1CE_BLOOM",    "F1CE_LIGHT_RAYS",
        "F1CE_DOF",        "F1CE_REFLECTIONS", "F1CE_CUBE_DIST", "F1CE_RACE_ENV",       "F1CE_TT_ENV"};
    auto take = [&](const char* section, const char* k) {
        if (const std::string* v = file.get(section, k)) ini.set(section, k, *v);
        else ini.erase(section, k);
    };
    for (const char* k : keys) take("options", k);
    for (const char* k : PRESET_ENVS) {
        take("options", k);
        take(CUSTOM_SECTION, k);
    }
    load(ini);
    update_shader_cache_label();   // (the game compiles and caches shaders as it runs)
}

void load(const Ini& ini) {
    std::error_code ec;
    const fs::path def = fs::absolute(P(g_exe_dir).parent_path() / ".." / "F1_CE_PS3_og" / "PS3_GAME", ec).lexically_normal();
    g_game_path = ini.get("game", "path", S(def));
    g_dev_mode = ini.get_int("game", "F1CE_DEV_MODE", 0) != 0 || (getenv("F1CE_DEV_MODE") && atoi(getenv("F1CE_DEV_MODE")));
    {   // (the Driver choices depend on the season pack: made before the ini's driver is looked up among them)
        const std::string* pack = ini.get("options", "F1CE_MOD_PACK");
        load_pack_drivers(pack ? *pack : std::string());
    }
    for (Option& o : g_options) {
        if (o.kind == CHOICE) {
            o.sel = o.def;
            if (const std::string* v = ini.get("options", o.key))
                for (size_t i = 0; i < o.choices.size(); i++)
                    if (o.choices[i].value && *v == o.choices[i].value) o.sel = (int)i;
        } else if (o.kind == TOGGLE) {
            o.sel = ini.get_int("options", o.key, 0) != 0;
        } else if (o.kind == TEXT) {
            o.text = ini.get("developer", o.key, "");
        }
    }
    // the Static reflections check box before the Reflections choice (2026-11-17)
    if (!ini.get("options", "F1CE_REFLECTIONS") && ini.get_int("options", "F1CE_CUBE_STATIC", 0))
        select_value(*find("F1CE_REFLECTIONS"), "static");
    // a named preset whose options were changed in the ini (or an ini from before presets) shows what matches
    Option& preset = *find("preset");
    if (preset.sel != PRESET_CUSTOM && matching_preset() != preset.sel) preset.sel = matching_preset();
    exposure_custom_label(ini);
}

void save(Ini& ini) {
    ini.set("game", "path", g_game_path);
    for (const Option& o : g_options) {
        if (o.kind == CHOICE) {
            if (const char* v = value(o)) ini.set("options", o.key, v);
            else ini.erase("options", o.key);   // (the default)
        } else if (o.kind == TOGGLE) {
            ini.set("options", o.key, o.sel ? "1" : "0");
        } else if (o.kind == TEXT) {
            if (o.text.empty()) ini.erase("developer", o.key);
            else ini.set("developer", o.key, o.text);
        }
    }
    ini.erase("options", "F1CE_CUBE_STATIC");   // (now the Reflections choice)
    // (F1CE_EXPOSURE_CUSTOM is the game's: an unknown key, kept as it is)
    if (find("preset")->sel == PRESET_CUSTOM) save_custom(ini);
}

void changed(Option& o, Ini& ini) {
    if (!strcmp(o.key, "F1CE_MOD_PACK")) load_pack_drivers(value(o) ? value(o) : "");
    Option& preset = *find("preset");
    if (&o == &preset) {
        apply_preset(preset.sel, ini);
    } else if (is_preset_option(o)) {
        preset.sel = PRESET_CUSTOM;
        save_custom(ini);
    }
}

std::string game_path_problem() {
    std::error_code ec;
    const fs::path g = P(g_game_path);
    if (g_game_path.empty()) return "Choose the game's PS3_GAME folder.";
    if (!fs::is_regular_file(g / "USRDIR" / "EBOOT.BIN", ec) && !fs::is_regular_file(g / "PARAM.SFO", ec))
        return "This folder does not look like the game's PS3_GAME folder.";
    // the game's own check (the disc's EBOOT.BIN decrypted, or an EBOOT.elf), again only when the files change
    std::string key = g_game_path;
    for (const char* f : {"EBOOT.BIN", "EBOOT.elf"}) {
        const fs::path p = g / "USRDIR" / f;
        const unsigned long long size = fs::file_size(p, ec);
        const long long time = fs::last_write_time(p, ec).time_since_epoch().count();
        key += "|" + std::to_string(ec ? 0ull : size) + ":" + std::to_string(ec ? 0ll : time);
    }
    static std::string cached_key, cached_problem;
    if (key != cached_key) {
        std::vector<uint8_t> elf;
        cached_problem = eboot::load(g, elf);
        cached_key = key;
    }
    return cached_problem;
}

std::string gpu_summary() {
    const Option& r = *find("F1CE_RENDERER");
    const Option& g = *find("F1CE_GPU");
    std::string gpu;
    if (g.sel > 0) gpu = g_gpus[g.sel - 1].label.substr(0, g_gpus[g.sel - 1].label.find(" ("));
    else
        for (const Gpu& x : g_gpus)
            if (gpu.empty() || x.pref == 2) gpu = x.label.substr(0, x.label.find(" ("));
    return r.choices[r.sel].label + (gpu.empty() ? "" : " · " + gpu);
}

std::string shader_cache_dir() {
    const char* e = getenv("F1CE_CACHE_DIR");   // (the Linux AppImage sets it for the launcher too)
    return e && *e ? std::string(e) : S(P(g_exe_dir) / "shader_cache");
}

namespace {
// what cleaning deletes: everything in the folder but the program database and its list of draw states
bool cleaned(const fs::path& p) { return p.filename() != "programs.bin" && p.filename() != "variants.bin"; }
}  // namespace

std::string clean_shader_cache(std::atomic<size_t>& done, std::atomic<size_t>& total) {
    std::error_code ec;
    const fs::path dir = P(shader_cache_dir());
    std::vector<fs::path> files, tops;   // (one by one for the progress, then the emptied folders)
    for (auto it = fs::recursive_directory_iterator(dir, ec); !ec && it != fs::recursive_directory_iterator(); it.increment(ec)) {
        if (it.depth() == 0) {
            if (!cleaned(it->path())) continue;
            tops.push_back(it->path());
        }
        if (it->is_regular_file(ec)) files.push_back(it->path());
    }
    total = files.size();
    size_t failed = 0;
    for (const fs::path& p : files) {
        if (!fs::remove(p, ec) || ec) failed++;
        done++;
    }
    for (const fs::path& p : tops) fs::remove_all(p, ec);   // (folders, files not regular)
    if (failed)
        return std::to_string(failed) + " of the files in " + S(dir) + " could not be deleted (the game may still be "
               "running). Close it and try again.";
    return {};
}

void update_shader_cache_label() {
    std::error_code ec;
    unsigned long long bytes = 0, files = 0;
    for (auto it = fs::recursive_directory_iterator(P(shader_cache_dir()), ec); !ec && it != fs::recursive_directory_iterator();
         it.increment(ec)) {
        if (it.depth() == 0 && !cleaned(it->path())) continue;
        if (it->is_regular_file(ec)) {
            bytes += it->file_size(ec);
            files++;
        }
    }
    char b[64];
    if (!files) snprintf(b, sizeof(b), "Empty");
    else if (bytes >= (1ull << 30)) snprintf(b, sizeof(b), "Clean (%.1f GB)", bytes / double(1ull << 30));
    else snprintf(b, sizeof(b), "Clean (%.0f MB)", std::max(1.0, bytes / double(1ull << 20)));
    if (Option* o = find("clean_shaders")) o->text = b;
}

std::vector<Profile> profiles() {
    // (runtime/hle_savedata.cpp: <data folder>/ps3_data/dev_hdd0/home/00000001/savedata/<dir>/, the system file
    // parameters in _params.bin: detail at 0x100, whose first line is the profile's name)
    std::vector<Profile> v;
    std::error_code ec;
    const fs::path root = P(g_data_dir) / "ps3_data" / "dev_hdd0" / "home" / "00000001" / "savedata";
    for (const auto& e : fs::directory_iterator(root, ec)) {
        const std::string n = S(e.path().filename());
        if (!e.is_directory(ec) || n.rfind("BCES00005", 0) != 0 || n.size() < 4 || n[n.size() - 4] != 'P') continue;
        Profile pr{n, "PROFILE " + n.substr(n.size() - 3)};
        std::ifstream f(e.path() / "_params.bin", std::ios::binary);
        char detail[0x400] = {};
        if (f.seekg(0x100) && f.read(detail, sizeof(detail) - 1)) {
            std::string d(detail, strnlen(detail, sizeof(detail)));
            d = d.substr(0, d.find('\n'));
            if (!d.empty()) pr.name = d;
        }
        v.push_back(pr);
    }
    std::sort(v.begin(), v.end(), [](const Profile& a, const Profile& b) { return a.dir < b.dir; });
    return v;
}

std::string start_game(Ini& ini, std::function<void(unsigned)> exited, Start how, const std::string& profile) {
    const bool online = how == Start::MULTIPLAYER;
    std::string suffix;   // "_compat": the build for processors without AVX2
    if (const std::string m3 = missing_cpu_features(3); !m3.empty()) {
        if (const std::string m2 = missing_cpu_features(2); !m2.empty())
            return "This CPU cannot run the game: it lacks " + m2 + ".\nF1 CE needs a processor with SSE4.2 "
                   "(Intel Core 1st generation \"Nehalem\" / AMD FX \"Bulldozer\" or newer).";
#ifdef _WIN32
        if (!std::filesystem::exists(P(g_exe_dir) / "f1ce_compat.exe"))
#else
        if (!std::filesystem::exists(P(g_exe_dir) / "f1ce_compat"))
#endif
            return "This CPU lacks " + m3 + ", which f1ce needs, and f1ce_compat (the game for older processors) is "
                   "not next to the launcher.";
        suffix = "_compat";
    }
    if (std::string p = game_path_problem(); !p.empty()) return p;
    save(ini);
#ifdef _WIN32
    const std::wstring exe = W(g_exe_dir) + (online ? L"\\f1ce_online" : L"\\f1ce") + W(suffix) + L".exe";
    // (both: the game hands over between them)
    set_gpu_preference(W(g_exe_dir) + L"\\f1ce" + W(suffix) + L".exe", ini);
    set_gpu_preference(W(g_exe_dir) + L"\\f1ce_online" + W(suffix) + L".exe", ini);
#endif
    ini.save(ini_path());
    std::vector<std::string> args;
    // the variable is cleared when unset here: some options act as soon as it exists, whatever its value
    for (const Option& o : g_options) {
        if (o.page == DEVELOPER && !g_dev_mode) {   // (hidden: as if unset)
            if (o.key[0] != '-' && strcmp(o.key, "extra")) set_env(o.key, nullptr);
            continue;
        }
        if (o.kind == CHOICE && strcmp(o.key, "preset") && strcmp(o.key, "theme")) set_env(o.key, value(o));
        if (o.kind == TOGGLE) {
            if (o.key[0] == '-') { if (o.sel) args.push_back(o.key); }
            else set_env(o.key, o.sel ? o.on : nullptr);
        }
        if (o.kind == TEXT && strcmp(o.key, "extra")) set_env(o.key, o.text.empty() ? nullptr : o.text.c_str());
    }
    set_env("F1CE_QR_START", how == Start::QUICK_RACE ? "1" : nullptr);
    set_env("F1CE_QR_PROFILE", how == Start::QUICK_RACE && !profile.empty() ? profile.c_str() : nullptr);
    set_env("F1CE_MODS_DIR", S(P(g_data_dir) / "MODS").c_str());
    set_env("F1CE_HELMETS_DIR", S(P(g_data_dir) / "PLAYER_HELMETS").c_str());
    set_env("F1CE_ENV_DIR", S(P(g_data_dir) / "ENVIRONMENTS").c_str());
    set_env("F1CE_TV_LOGOS_DIR", S(P(g_data_dir) / "TV_LOGOS").c_str());
    {   // extra: NAME=value tokens
        const std::string extra = (g_dev_mode ? find("extra")->text : std::string()) + " ";
        size_t s = 0;
        while ((s = extra.find_first_not_of(" \t", s)) != std::string::npos) {
            const size_t e = extra.find_first_of(" \t", s);
            const std::string tok = extra.substr(s, e - s);
            const size_t eq = tok.find('=');
            if (eq != std::string::npos && eq > 0) set_env(tok.substr(0, eq).c_str(), tok.substr(eq + 1).c_str());
            s = e;
        }
    }
#ifdef _WIN32
    std::wstring cmd = L"\"" + exe + L"\" \"" + W(g_game_path) + L"\"";
    for (const std::string& a : args) cmd += L" " + W(a);
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // The game may hand over to its other executable (Multiplayer: f1ce starts f1ce_online and exits, and back), so
    // it runs in a job: it has ended when the job's last process has, with that process's exit code.
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    HANDLE port = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 1);
    JOBOBJECT_ASSOCIATE_COMPLETION_PORT acp{job, port};
    const bool in_job = job && port && SetInformationJobObject(job, JobObjectAssociateCompletionPortInformation, &acp, sizeof(acp));
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr,
                        W(g_data_dir).c_str(), &si, &pi))
        return "Could not start " + U(exe) + " (error " + std::to_string(GetLastError()) + ").";
    const bool tracked = in_job && AssignProcessToJobObject(job, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    std::thread([h = pi.hProcess, pid = pi.dwProcessId, job, port, tracked, exited] {
        DWORD code = 0;
        if (!tracked) {
            WaitForSingleObject(h, INFINITE);
            GetExitCodeProcess(h, &code);
        } else {
            std::vector<std::pair<DWORD, HANDLE>> procs{{pid, h}};
            DWORD msg;
            ULONG_PTR key;
            LPOVERLAPPED ov;
            while (GetQueuedCompletionStatus(port, &msg, &key, &ov, INFINITE)) {
                const DWORD p = (DWORD)(ULONG_PTR)ov;
                if (msg == JOB_OBJECT_MSG_NEW_PROCESS && p != pid) {
                    if (HANDLE c = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, p)) procs.push_back({p, c});
                } else if (msg == JOB_OBJECT_MSG_EXIT_PROCESS || msg == JOB_OBJECT_MSG_ABNORMAL_EXIT_PROCESS) {
                    for (auto& [q, c] : procs)
                        if (q == p) GetExitCodeProcess(c, &code);
                } else if (msg == JOB_OBJECT_MSG_ACTIVE_PROCESS_ZERO) {
                    break;
                }
            }
            for (auto& [q, c] : procs)
                if (c != h) CloseHandle(c);
        }
        CloseHandle(h);
        if (port) CloseHandle(port);
        if (job) CloseHandle(job);
        exited(code);
    }).detach();
#else
    const std::string exe = g_exe_dir + (online ? "/f1ce_online" : "/f1ce") + suffix;
    std::vector<std::string> argv_s = {exe, g_game_path};
    argv_s.insert(argv_s.end(), args.begin(), args.end());
    std::vector<char*> argv;
    for (std::string& a : argv_s) argv.push_back(a.data());
    argv.push_back(nullptr);
    if (chdir(g_data_dir.c_str()) != 0) return "Could not enter " + g_data_dir + ".";
    // (the game may hand over to its other executable, f1ce <-> f1ce_online: as their subreaper the launcher waits
    // for that one too, and reports the last exit)
    prctl(PR_SET_CHILD_SUBREAPER, 1);
    pid_t pid;
    if (posix_spawn(&pid, exe.c_str(), nullptr, nullptr, argv.data(), environ) != 0) return "Could not start " + exe + ".";
    std::thread([exited] {
        int st = 0, last = 0;
        while (waitpid(-1, &st, 0) > 0) last = st;
        exited(WIFEXITED(last) ? (unsigned)WEXITSTATUS(last) : 0x80000000u | (unsigned)WTERMSIG(last));
    }).detach();
#endif
    return {};
}

std::string exit_message(unsigned code) {
    if (!code) return {};
    char hex[16];
    snprintf(hex, sizeof(hex), "0x%08X", code);
    std::string m = "The game stopped with code " + std::to_string(code) + " (" + hex + ").\n";
    if (code == 0xC000001D) m += "Illegal instruction: this CPU lacks an instruction set the game needs.\n";
    return m + "See " + S(P(g_data_dir) / "f1ce_recomp.log");
}
}  // namespace opts
