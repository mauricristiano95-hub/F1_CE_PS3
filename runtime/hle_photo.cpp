// Photo Mode: a free camera over a frozen race or replay, with exposure-time motion blur, depth of field, filters and
// screenshots.
//
// Opened from the PHOTO MODE row of the pause and replay menus (a row the Lua patch of hle_frontend.cpp adds, it calls
// os.getenv("F1CE_PHOTO:enter")), in a replay or F1 TV also with L3, or with the P key in a replay or the pause menu.
//
// The scene is frozen by the main loop (0x2494a4): replay_ticks_probe (hle_replay.cpp) gives a frame's tick count to
// photo::ticks first, which sets it to 0. A frame of 0 ticks still draws. The per-frame effects that would go on (real
// clock, crowd, camera shakes) and the sound rest as in a replay the director paused (hle_replay.cpp, hle_camera.cpp).
// Opened from the pause menu, that menu stays open underneath and is only not drawn (hide_draw).
//
// Camera: 0x3464DC runs PlayerCam::Update into its output object and then gives output +0x70 to 0x2CED34, which copies
// matrix and field of view to the scene's camera; everything after reads that output. photo_view_hook, on 0x2CED34,
// writes the Photo Mode camera into it first (layout: hle_camera.cpp). The PlayerCam itself is on the chase camera
// meanwhile (hle_camera.cpp), so the car's onboard parts are drawn as seen from outside.
//
// Motion blur, depth of field, smooth edges: the picture is a real multiple exposure. When the camera rests, the frozen
// scene is drawn again and again, each time at another moment of the exposure, from another point of the lens and with
// another shift under a pixel, and the renderer averages the frames in linear light (photo_accumulate in rsx_vk.cpp /
// rsx_gl.cpp). Moments: every car stands where its velocity puts it (car_substep notes the poses of the physics'
// substeps, 180 a second, from which velocity and turn rate come; the physics car's matrix +0xB0..+0xEF is what is drawn,
// 0x30AC18, its wheels turn by +0x900 at +0x910 rad/s), and the camera moves as the panning mode says:
//   FOLLOW CAR   with the focus car, as a camera car beside it: the car is sharp, everything else streaks
//   PAN SHOT     it stands and turns after the focus car: the photographer beside the track
//   STATIC       it stands still: the track is sharp, the cars streak
//   ZOOM BURST   nothing moves, the lens zooms during the exposure
// The cars get their own state back when Photo Mode ends, before any tick runs.
//
// Frames are tagged for the renderer: queue_flip (at cellGcmSetFlip) keeps what the frame is, begin_flip hands it out
// when that flip is reached. The camera rests a few frames before sample 0, so frames still on their way never mix in.
//
// F1CE_PHOTO_DIR: where the pictures go (default: photos in the working directory). F1CE_PHOTO_LOG=1 logs the camera and
// the cars. Test aid: F1CE_PHOTO_SET="<row>=<value>,...;<row>=<value>,..." sets rows when it opens (row names with _ for
// spaces; RX, RY, RZ: the camera's place from the focus car, looking at it; YAW, PITCH) and takes a picture with each of
// the groups.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "host.h"
#include "kernel.h"
#include "overlay.h"
#include "photo.h"
#include "rsx.h"

bool replay_or_tv();                       // hle_replay.cpp: a replay plays, or F1 TV's Watch a race
std::string photo_car_name(u32 entity);    // hle_replay.cpp: its team

namespace photo {
namespace {
constexpr float kPi = 3.14159265358979f, kDeg = kPi / 180;
bool log_on() {
    static const bool on = getenv("F1CE_PHOTO_LOG") != nullptr;
    return on;
}

struct V3 { float x = 0, y = 0, z = 0; };
V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
float len(V3 a) { return std::sqrt(dot(a, a)); }
V3 norm(V3 a) { const float l = len(a); return l > 1e-9f ? a * (1 / l) : V3{0, 0, 1}; }
V3 ldv(u32 ea) { return {ldf32(ea), ldf32(ea + 4), ldf32(ea + 8)}; }
void stv(u32 ea, V3 v) { stf32(ea, v.x); stf32(ea + 4, v.y); stf32(ea + 8, v.z); }
V3 rot_vec(V3 v, V3 w) {   // by the rotation vector w (axis * angle)
    const float a = len(w);
    if (a < 1e-7f) return v;
    const V3 k = w * (1 / a);
    const float c = std::cos(a), s = std::sin(a);
    return v * c + cross(k, v) * s + k * (dot(k, v) * (1 - c));
}
struct Axes { V3 r{1, 0, 0}, u{0, 1, 0}, f{0, 0, 1}; };
Axes axes(float yaw, float pitch, float roll) {   // the game's: x right, y up, z forward
    Axes a;
    a.f = {std::sin(yaw) * std::cos(pitch), std::sin(pitch), std::cos(yaw) * std::cos(pitch)};
    const V3 r{std::cos(yaw), 0, -std::sin(yaw)}, u = cross(a.f, r);
    a.r = r * std::cos(roll) + u * std::sin(roll);
    a.u = u * std::cos(roll) - r * std::sin(roll);
    return a;
}

// ------------------------------------------------------------------ the cars
constexpr u32 CAR_MATRIX = 0xB0, CAR_WHEEL_ANGLE = 0x900, CAR_WHEEL_SPEED = 0x910, CAR_SPEED = 0x3C0, CAR_ENTITY = 0x115C;
constexpr float kSubstep = 1 / 180.0f;
struct Track {   // the last substeps of a physics car
    u32 car = 0;
    u32 n = 0;
    u64 at = 0;
    u8 pose[8][64];   // guest bytes of the matrix at the start of substep n - 1, ..
};
std::vector<Track> g_tracks;   // (main thread)

struct Car {
    u32 car = 0, slot = 0;
    u32 matrix[16] = {}, wheel[4] = {};   // the state to put back
    V3 ax[3], pos, vel, omega;
    float spin[4] = {};
    std::string name;
};
std::vector<Car> g_cars;
int g_focus = 0;

V3 be3(const u8* p) {
    V3 v;
    float* f[3] = {&v.x, &v.y, &v.z};
    for (int i = 0; i < 3; i++) {
        u32 w;
        memcpy(&w, p + i * 4, 4);
        w = __builtin_bswap32(w);
        memcpy(f[i], &w, 4);
    }
    return v;
}

void find_cars(u32 want) {
    g_cars.clear();
    u64 newest = 0;
    for (const Track& t : g_tracks) newest = std::max(newest, t.at);
    for (const Track& t : g_tracks) {
        if (newest - t.at > 100000 || !mem::readable(t.car, 0x1200)) continue;   // (a car of an earlier race)
        const u32 entity = ld32(t.car + CAR_ENTITY);
        if (!mem::readable(entity, 0x80)) continue;
        Car c;
        c.car = t.car;
        c.slot = ld32(entity + 0x6C);
        for (int i = 0; i < 16; i++) c.matrix[i] = ld32(t.car + CAR_MATRIX + i * 4);
        for (int i = 0; i < 4; i++) {
            c.wheel[i] = ld32(t.car + CAR_WHEEL_ANGLE + i * 4);
            c.spin[i] = ldf32(t.car + CAR_WHEEL_SPEED + i * 4);
            if (!std::isfinite(c.spin[i]) || std::fabs(c.spin[i]) > 2000) c.spin[i] = 0;
        }
        for (int i = 0; i < 3; i++) c.ax[i] = ldv(t.car + CAR_MATRIX + i * 16);
        c.pos = ldv(t.car + CAR_MATRIX + 48);
        // over an even number of substeps: the heading swings with period 2 (the grid shake, hle_physics.cpp)
        const u32 k = std::min(t.n, 6u) & ~1u;
        if (k) {
            const u8* p = t.pose[(t.n - k) & 7];
            const float dt = k * kSubstep;
            c.vel = (c.pos - be3(p + 48)) * (1 / dt);
            V3 w;
            for (int i = 0; i < 3; i++) w = w + cross(be3(p + i * 16), c.ax[i]) * 0.5f;
            c.omega = w * (1 / dt);
            if (len(c.vel) > 150 || len(c.omega) > 20) c.vel = c.omega = {};   // (just put somewhere else)
        }
        const std::string code = overlay::driver_code(entity), team = photo_car_name(entity);
        c.name = code.empty() ? team : team.empty() ? code : code + "  " + team;
        if (c.name.empty()) c.name = "CAR " + std::to_string(c.slot + 1);
        if (log_on())
            LOG_I("photo: car %08x slot %u '%s' pos %.1f %.1f %.1f velocity %.2f (the game's %.2f) turn %.3f wheels %.1f", c.car, c.slot,
                  c.name.c_str(), c.pos.x, c.pos.y, c.pos.z, len(c.vel), ldf32(c.car + CAR_SPEED), c.omega.y, c.spin[0]);
        g_cars.push_back(std::move(c));
    }
    std::sort(g_cars.begin(), g_cars.end(), [](const Car& a, const Car& b) { return a.slot < b.slot; });
    g_focus = 0;
    for (size_t i = 0; i < g_cars.size(); i++)
        if (g_cars[i].car == want) g_focus = (int)i;
}

V3 pos_at(const Car& c, float t) { return c.pos + c.vel * t; }

void check_state(bool leaving) {   // F1CE_PHOTO_LOG: is every car as it was?
    static std::vector<std::vector<u8>> before;
    if (!leaving) before.clear();
    for (size_t i = 0; i < g_cars.size(); i++) {
        constexpr u32 SIZE = 0x1390;
        if (!mem::readable(g_cars[i].car, SIZE)) continue;
        const u8* p = gmem(g_cars[i].car);
        if (!leaving) { before.emplace_back(p, p + SIZE); continue; }
        int n = 0;
        u32 first = 0;
        for (u32 o = 0; i < before.size() && o < SIZE; o += 4)
            if (memcmp(p + o, &before[i][o], 4) && !n++) first = o;
        if (n || !i) LOG_I("photo: car %u: %d words differ from before (first +%03x)", g_cars[i].slot, n, first);
    }
}

bool g_posed = false;   // the cars are not in their own places
void pose_cars(float t) {
    if (t == 0 && !g_posed) return;
    for (const Car& c : g_cars) {
        if (t == 0) {
            for (int i = 0; i < 16; i++) st32(c.car + CAR_MATRIX + i * 4, c.matrix[i]);
            for (int i = 0; i < 4; i++) st32(c.car + CAR_WHEEL_ANGLE + i * 4, c.wheel[i]);
            continue;
        }
        const V3 w = c.omega * t;
        for (int i = 0; i < 3; i++) stv(c.car + CAR_MATRIX + i * 16, rot_vec(c.ax[i], w));
        stv(c.car + CAR_MATRIX + 48, pos_at(c, t));
        for (int i = 0; i < 4; i++) {
            float a;
            memcpy(&a, &c.wheel[i], 4);
            stf32(c.car + CAR_WHEEL_ANGLE + i * 4, a + c.spin[i] * t);
        }
    }
    g_posed = t != 0;
}

// ------------------------------------------------------------------ settings
enum CamMode { FREE, ORBIT, TRIPOD };
enum PanMode { FOLLOW, PAN, STATIC, ZOOM };
struct Camera {
    V3 pos;
    float yaw = 0, pitch = 0, roll = 0;   // radians
    float fov = 50, zoom = 1;             // vertical degrees at zoom 1
    float dist = 6;                       // ORBIT: from the aim point
    V3 aim;                               // ORBIT: the aim point, from the car's centre (right, up of the picture)
};
Camera g_cam;
int g_cam_mode = FREE, g_pan = FOLLOW, g_focus_mode = 0, g_aperture = 0, g_quality = 1, g_filter = 0;
float g_roll_deg = 0, g_speed = 5, g_blur = 40, g_focus_dist = 8;
float g_strength = 100, g_ev = 0, g_contrast = 100, g_saturation = 100, g_temp = 0, g_vignette = 0, g_grain = 0, g_sharp = 0;

constexpr float kStops[] = {0, 16, 11, 8, 5.6f, 4, 2.8f, 2, 1.4f};   // f-numbers, 0: everything sharp
constexpr int kSamples[] = {40, 96, 240};
constexpr int kSamplesPlain = 16;   // nothing but smooth edges to average

struct Filter {
    const char* name;
    float saturation, contrast, lift[3], gain[3], gamma[3], vignette, grain;
};
const Filter kFilters[] = {
    {"NONE", 1, 1, {0, 0, 0}, {1, 1, 1}, {1, 1, 1}, 0, 0},
    {"VIVID", 1.35f, 1.15f, {0, 0, 0}, {1.02f, 1.01f, 1.0f}, {1, 1, 1}, 0, 0},
    {"CINEMATIC", 0.92f, 1.18f, {0.0f, 0.02f, 0.045f}, {1.07f, 1.0f, 0.90f}, {1.0f, 0.99f, 0.97f}, 0.25f, 0.05f},
    {"GOLDEN HOUR", 1.12f, 1.05f, {0.025f, 0.005f, 0}, {1.12f, 1.02f, 0.80f}, {1.05f, 1.0f, 0.95f}, 0.12f, 0},
    {"COLD FRONT", 0.85f, 1.08f, {0, 0.01f, 0.03f}, {0.91f, 0.99f, 1.10f}, {0.97f, 1.0f, 1.04f}, 0.1f, 0},
    {"FILM 1976", 0.75f, 0.95f, {0.075f, 0.05f, 0.03f}, {1.04f, 0.97f, 0.80f}, {1.03f, 1.0f, 0.95f}, 0.35f, 0.35f},
    {"16MM", 0.85f, 1.12f, {0.03f, 0.02f, 0.045f}, {1.05f, 1.0f, 0.92f}, {1, 1, 1}, 0.45f, 0.65f},
    {"FADED", 0.68f, 0.86f, {0.09f, 0.085f, 0.105f}, {0.99f, 0.98f, 0.96f}, {1, 1, 1}, 0.1f, 0.05f},
    {"BLEACH", 0.42f, 1.38f, {0, 0, 0}, {1.02f, 1.02f, 1.0f}, {1, 1, 1}, 0.15f, 0.1f},
    {"MIDNIGHT", 0.6f, 1.2f, {0, 0.005f, 0.03f}, {0.62f, 0.76f, 1.02f}, {0.92f, 0.96f, 1.05f}, 0.5f, 0.08f},
    {"SEPIA", 0, 1.02f, {0.05f, 0.03f, 0.01f}, {1.06f, 0.93f, 0.72f}, {1.04f, 1.0f, 0.94f}, 0.3f, 0.15f},
    {"SILVER", 0, 1.08f, {0.02f, 0.02f, 0.022f}, {1, 1, 1}, {1.05f, 1.05f, 1.05f}, 0.1f, 0.1f},
    {"NOIR", 0, 1.5f, {0, 0, 0}, {1, 1, 1}, {0.95f, 0.95f, 0.95f}, 0.5f, 0.3f},
};

float exposure_time() { return g_pan == ZOOM ? 0 : g_blur * g_blur / 10000 / 15; }   // seconds: 100% = 1/15

Look make_look() {
    const Filter& f = kFilters[g_filter];
    const float k = g_strength / 100;
    auto mix = [k](float one, float v) { return one + (v - one) * k; };
    Look l;
    l.contrast = mix(1, f.contrast) * g_contrast / 100;
    l.saturation = mix(1, f.saturation) * g_saturation / 100;
    l.vignette = std::min(1.0f, mix(0, f.vignette) + g_vignette / 100);
    l.grain = std::min(1.0f, mix(0, f.grain) + g_grain / 100);
    l.sharpen = g_sharp / 100;
    const float t = g_temp / 100, warm[3] = {1 + 0.18f * t, 1 + 0.01f * t, 1 - 0.18f * t};
    for (int i = 0; i < 3; i++) {
        l.lift[i] = mix(0, f.lift[i]);
        l.gain[i] = mix(1, f.gain[i]) * warm[i];
        l.gamma[i] = mix(1, f.gamma[i]);
    }
    return l;
}

// ------------------------------------------------------------------ state
std::atomic<bool> g_on{false};
int g_water = 0;                  // rain: the game's water drops on the glass
std::atomic<bool> g_dry{true};    // for the renderer: not drawn
std::atomic<bool> g_latch{false}, g_latch_wheel{false}, g_latch_replay{false};   // closed: the game sees no button until all are released
std::atomic<u64> g_closed{0};           // when
std::atomic<int> g_request{0};          // 1: toggle (a key), 2: open (the menu's row)
std::atomic<bool> g_pause_menu{false};  // the pause menu that has the row is open
std::atomic<bool> g_lost{false}, g_capture{false};
std::atomic<int> g_saving{0};
std::mutex g_m;                         // g_look
Look g_look;

struct Sub { float t = 0, u = 0.5f, lx = 0, ly = 0; } g_sub;   // this frame's moment (s; 0..1) and point of the lens (-1..1)
Frame g_frame;                          // this frame's tag (main thread)
Frame g_tags[16];
Frame g_shown;                          // (RSX thread)
int g_still = 0;                        // frames since something in the picture changed
std::atomic<u32> g_picture{0};          // counts those changes: frames under way of the picture before are not captured
bool g_panel = true;
int g_tab = 0, g_sel[3] = {};
bool g_keyboard = false;                // the hints: for the keyboard, not the pad

// the game's own view of the last frame (while Photo Mode is off)
struct GameView { V3 pos, f; float half = 0.5f; u32 car = 0; u64 at = 0; } g_view;
int g_views = 0, g_views_last = 0;      // cameras a frame (2: split screen)

bool available() { return !g_online_image && g_views_last == 1 && time_usec() - g_view.at < 1000000; }

const Car* focus_car() { return g_focus < (int)g_cars.size() ? &g_cars[g_focus] : nullptr; }
constexpr float kCentre = 0.35f;   // the middle of a car above its matrix's origin
V3 aim_point(const Car& c) { return c.pos + V3{0, kCentre, 0}; }

void look_at(V3 from, V3 at) {
    const V3 d = norm(at - from);
    g_cam.yaw = std::atan2(d.x, d.z);
    g_cam.pitch = std::asin(std::clamp(d.y, -1.0f, 1.0f));
}
void three_quarter_view() {   // the focus car from the front, a little to its side
    const Car* c = focus_car();
    if (!c) return;
    const V3 p = aim_point(*c);
    g_cam.pos = p + c->ax[2] * 4.9f + c->ax[0] * 3.1f + V3{0, 0.55f, 0};
    look_at(g_cam.pos, p);
    if (g_cam_mode != ORBIT) g_cam.yaw += 11 * kDeg;   // (it drives into the picture, and the panel is beside it)
    g_cam.dist = len(g_cam.pos - p);
    g_cam.aim = {};
    g_cam.roll = g_roll_deg = 0;
    g_cam.fov = 45;
    g_cam.zoom = 1;
}
void start_orbit() {   // from where the camera is
    const Car* c = focus_car();
    if (!c) return;
    const V3 p = aim_point(*c);
    g_cam.dist = std::clamp(len(g_cam.pos - p), 1.5f, 60.0f);
    if (len(g_cam.pos - p) > 1) look_at(g_cam.pos, p);
    g_cam.aim = {};
}
float focal_scale() { return 1 / std::tan(g_cam.fov * kDeg / 2) * g_cam.zoom; }   // cot of half the field of view shown
float half_fov(float zoom) { return std::atan(1 / (focal_scale() * zoom)); }

float auto_focus_dist() {   // of the focus car, along the view
    const Car* c = focus_car();
    if (!c) return g_focus_dist;
    return std::max(0.5f, dot(aim_point(*c) - g_cam.pos, axes(g_cam.yaw, g_cam.pitch, 0).f));
}

// ------------------------------------------------------------------ the rows of the panel
struct Row {
    const char* name;
    float* f = nullptr;                      // a number: from lo to hi
    float lo = 0, hi = 0, step = 0;
    bool log = false;                        // steps and slider go by factors
    int* i = nullptr;                        // a choice of n
    std::function<int()> n;
    std::function<std::string()> text;
    std::function<void()> changed;           // after a change; an action when it has neither f nor i
    bool look = false;                       // changes only the look, not what is drawn
};
std::string fmt(const char* f, double v) {
    char b[48];
    snprintf(b, sizeof b, f, v);
    return b;
}
const char* const kTabs[3] = {"CAMERA", "MOTION & FOCUS", "FILTERS"};

std::vector<Row>& rows(int tab) {
    static std::vector<Row> t[3];
    if (t[0].empty()) {
        auto num = [](const char* name, float* f, float lo, float hi, float step, std::function<std::string()> text, bool look = false) {
            Row r{name};
            r.f = f; r.lo = lo; r.hi = hi; r.step = step; r.text = std::move(text); r.look = look;
            return r;
        };
        auto choice = [](const char* name, int* i, std::function<int()> n, std::function<std::string()> text, bool look = false) {
            Row r{name};
            r.i = i; r.n = std::move(n); r.text = std::move(text); r.look = look;
            return r;
        };
        auto percent = [](const float* f) { return [f] { return fmt("%.0f%%", *f); }; };
        Row r;
        // CAMERA
        r = choice("CAMERA", &g_cam_mode, [] { return 3; },
                   [] { return std::string(g_cam_mode == FREE ? "FREE" : g_cam_mode == ORBIT ? "ORBIT CAR" : "TRIPOD"); });
        r.changed = [] { if (g_cam_mode == ORBIT) start_orbit(); };
        t[0].push_back(r);
        t[0].push_back(choice("FOCUS CAR", &g_focus, [] { return (int)g_cars.size(); },
                              [] { return focus_car() ? focus_car()->name : std::string("-"); }));
        t[0].push_back(num("FIELD OF VIEW", &g_cam.fov, 10, 110, 1, [] { return fmt("%.0f DEG", g_cam.fov); }));
        r = num("ZOOM", &g_cam.zoom, 1, 12, 1.05f, [] { return fmt("%.1fX", g_cam.zoom); });
        r.log = true;
        t[0].push_back(r);
        r = num("ROLL", &g_roll_deg, -90, 90, 1, [] { return fmt("%+.0f DEG", g_roll_deg); });
        r.changed = [] { g_cam.roll = g_roll_deg * kDeg; };
        t[0].push_back(r);
        t[0].push_back(choice("WATER ON LENS", &g_water, [] { return 2; }, [] { return std::string(g_water ? "ON" : "OFF"); }));
        r = num("MOVE SPEED", &g_speed, 1, 10, 1, [] { return fmt("%.0f", g_speed); });
        r.look = true;
        t[0].push_back(r);
        r = Row{"GO TO FOCUS CAR"};
        r.changed = [] { three_quarter_view(); };
        t[0].push_back(r);
        // MOTION & FOCUS
        t[1].push_back(choice("PANNING", &g_pan, [] { return 4; }, [] {
            static const char* const n[] = {"FOLLOW CAR", "PAN SHOT", "STATIC", "ZOOM BURST"};
            return std::string(n[g_pan]);
        }));
        t[1].push_back(num("MOTION BLUR", &g_blur, 0, 100, 5, [] {
            if (g_blur <= 0) return std::string("OFF");
            const float s = exposure_time();
            return s > 0 ? fmt("%.0f%%", g_blur) + fmt("  1/%.0f S", 1 / s) : fmt("%.0f%%", g_blur);
        }));
        t[1].push_back(choice("APERTURE", &g_aperture, [] { return (int)std::size(kStops); },
                              [] { return g_aperture ? fmt("F/%g", kStops[g_aperture]) : std::string("ALL SHARP"); }));
        r = choice("FOCUS ON", &g_focus_mode, [] { return 2; }, [] { return std::string(g_focus_mode ? "DISTANCE" : "FOCUS CAR"); });
        t[1].push_back(r);
        r = num("FOCUS DISTANCE", &g_focus_dist, 0.5f, 400, 1.04f, [] { return fmt(g_focus_dist < 10 ? "%.1f M" : "%.0f M", g_focus_dist); });
        r.log = true;
        r.changed = [] { g_focus_mode = 1; };
        t[1].push_back(r);
        t[1].push_back(choice("QUALITY", &g_quality, [] { return 3; }, [] {
            static const char* const n[] = {"STANDARD", "HIGH", "ULTRA"};
            return std::string(n[g_quality]);
        }));
        // FILTERS
        t[2].push_back(choice("FILTER", &g_filter, [] { return (int)std::size(kFilters); }, [] { return std::string(kFilters[g_filter].name); }, true));
        t[2].push_back(num("STRENGTH", &g_strength, 0, 100, 5, percent(&g_strength), true));
        t[2].push_back(num("EXPOSURE", &g_ev, -3, 3, 0.1f, [] { return fmt("%+.1f EV", std::fabs(g_ev) < 0.05f ? 0 : g_ev); }));
        t[2].push_back(num("CONTRAST", &g_contrast, 50, 150, 5, percent(&g_contrast), true));
        t[2].push_back(num("SATURATION", &g_saturation, 0, 200, 5, percent(&g_saturation), true));
        t[2].push_back(num("TEMPERATURE", &g_temp, -100, 100, 5, [] { return fmt("%+.0f", g_temp); }, true));
        t[2].push_back(num("VIGNETTE", &g_vignette, 0, 100, 5, percent(&g_vignette), true));
        t[2].push_back(num("FILM GRAIN", &g_grain, 0, 100, 5, percent(&g_grain), true));
        t[2].push_back(num("SHARPNESS", &g_sharp, 0, 100, 5, percent(&g_sharp), true));
        r = Row{"RESET FILTERS"};
        r.changed = [] {
            g_filter = 0;
            g_strength = g_contrast = g_saturation = 100;
            g_ev = g_temp = g_vignette = g_grain = g_sharp = 0;
        };
        t[2].push_back(r);
    }
    return t[std::clamp(tab, 0, 2)];
}

// what each row does to the picture: true = it has to be drawn anew
bool adjust(Row& r, int dir, int times) {
    if (r.f) {
        const float old = *r.f;
        if (r.log) *r.f = std::clamp(old * std::pow(r.step, (float)(dir * times)), r.lo, r.hi);
        else *r.f = std::clamp(std::round((old + dir * times * r.step) / r.step) * r.step, r.lo, r.hi);
        if (*r.f == old) return false;
    } else if (r.i) {
        const int n = r.n();
        if (n < 2) return false;
        *r.i = (*r.i + dir + n) % n;
    } else {
        return false;
    }
    if (r.changed) r.changed();
    return !r.look;
}
float fraction(const Row& r) {
    if (!r.f) return -1;
    return r.log ? std::log(*r.f / r.lo) / std::log(r.hi / r.lo) : (*r.f - r.lo) / (r.hi - r.lo);
}
bool set_fraction(Row& r, float x) {
    if (!r.f) return false;
    const float old = *r.f;
    x = std::clamp(x, 0.0f, 1.0f);
    *r.f = r.log ? r.lo * std::pow(r.hi / r.lo, x) : std::clamp(std::round((r.lo + x * (r.hi - r.lo)) / r.step) * r.step, r.lo, r.hi);
    if (*r.f == old) return false;
    if (r.changed) r.changed();
    return !r.look;
}

int g_sets = 0;   // F1CE_PHOTO_SET groups done
bool apply_settings() {   // the next of them; false: no more
    const char* e = getenv("F1CE_PHOTO_SET");
    for (int i = 0; e && i < g_sets; i++) e = strchr(e, ';') ? strchr(e, ';') + 1 : nullptr;
    if (!e) return false;
    g_sets++;
    std::string group(e, strcspn(e, ";"));
    e = group.c_str();
    V3 rel;
    while (e && *e) {
        const char* end = strchr(e, ',');
        std::string item(e, end ? end - e : strlen(e));
        e = end ? end + 1 : nullptr;
        const size_t eq = item.find('=');
        if (eq == std::string::npos) continue;
        std::string name = item.substr(0, eq);
        std::replace(name.begin(), name.end(), '_', ' ');
        const float v = (float)atof(item.c_str() + eq + 1);
        for (int t = 0; t < 3; t++)
            for (Row& r : rows(t)) {
                if (name != r.name) continue;
                if (r.f) *r.f = std::clamp(v, r.lo, r.hi);
                else if (r.i) *r.i = std::clamp((int)v, 0, std::max(0, r.n() - 1));
                if (r.changed) r.changed();
                LOG_I("photo: %s = %s", r.name, r.text ? r.text().c_str() : "done");
            }
        if (name == "YAW") g_cam.yaw = v * kDeg;
        if (name == "PITCH") g_cam.pitch = v * kDeg;
        if (name == "RX") rel.x = v;
        if (name == "RY") rel.y = v;
        if (name == "RZ") rel.z = v;
        if (const Car* c = focus_car(); c && name[0] == 'R' && name.size() == 2) {
            g_cam.pos = c->pos + c->ax[0] * rel.x + V3{0, rel.y, 0} + c->ax[2] * rel.z;
            look_at(g_cam.pos, aim_point(*c));
        }
    }
    return true;
}

// ------------------------------------------------------------------ opening and closing
u32 g_prev_buttons = 0, g_prev_keys = 0;
u64 g_last_us = 0;

// The driving line on the road (a driving aid) does not belong in a photo. The track's render, 0x2FB3A4, shows the
// "racingline" nodes when bit 0x10 of the halfword at +0x58 of the game's option object is set; nothing else reads it.
constexpr u32 OPTIONS_PTR = 0x101108A4, OPTIONS_VIEW = 0x58, VIEW_LINE = 0x10;
bool g_line = false;   // it was shown
void hide_line(bool hide) {
    const u32 o = ld32(OPTIONS_PTR);
    if (!mem::readable(o, OPTIONS_VIEW + 2)) return;
    const u16 v = ld16(o + OPTIONS_VIEW);
    if (hide) {
        g_line = (v & VIEW_LINE) != 0;
        st16(o + OPTIONS_VIEW, (u16)(v & ~VIEW_LINE));
    } else if (g_line) {
        st16(o + OPTIONS_VIEW, (u16)(v | VIEW_LINE));
        g_line = false;
    }
}

void open() {
    find_cars(g_view.car);
    if (log_on()) check_state(false);
    g_cam = {};
    g_cam.pos = g_view.pos;
    look_at({}, g_view.f);
    g_cam.fov = std::clamp(g_view.half * 2 / kDeg, 10.0f, 110.0f);
    g_roll_deg = 0;
    g_cam_mode = FREE;
    // from an onboard camera: a view of the car from outside
    if (const Car* c = focus_car(); c && len(g_view.pos - aim_point(*c)) < 2.6f) three_quarter_view();
    g_focus_mode = 0;
    g_panel = true;
    g_still = 0;
    g_picture++;
    g_prev_buttons = g_prev_keys = ~0u;   // (what is held now does not count)
    g_last_us = time_usec();
    g_sets = 0;
    g_capture = apply_settings();
    g_on = true;
    hide_line(true);
    host::pad_rumble(0, 0);
    LOG_I("photo: on, %zu cars, focus %s", g_cars.size(), focus_car() ? focus_car()->name.c_str() : "none");
}
void close() {
    pose_cars(0);
    hide_line(false);
    if (log_on()) check_state(true);
    g_cars.clear();
    g_sub = {};
    g_frame = {};
    g_capture = false;
    g_closed = time_usec();
    g_latch = g_latch_wheel = g_latch_replay = true;
    g_on = false;
    overlay::set_photo_panel({});
    LOG_I("photo: off");
}

// ------------------------------------------------------------------ input
constexpr u32 D1_SELECT = 0x01, D1_L3 = 0x02, D1_R3 = 0x04, D1_START = 0x08, D1_UP = 0x10, D1_RIGHT = 0x20, D1_DOWN = 0x40, D1_LEFT = 0x80;
constexpr u32 D2 = 1u << 16, D2_L2 = 0x01 * D2, D2_R2 = 0x02 * D2, D2_L1 = 0x04 * D2, D2_R1 = 0x08 * D2, D2_TRIANGLE = 0x10 * D2,
              D2_CIRCLE = 0x20 * D2, D2_CROSS = 0x40 * D2, D2_SQUARE = 0x80 * D2;

float stick(u16 v) {   // dead zone, fine near the middle
    const float x = std::clamp((v - 128) / 127.0f, -1.0f, 1.0f), a = std::fabs(x);
    return a < 0.12f ? 0 : std::copysign(std::pow((a - 0.12f) / 0.88f, 1.8f), x);
}

// the frame's input: false = Photo Mode was left. *redraw: the picture changed
bool input(float dt, bool* redraw) {
    const host::PadState p = host::pad_state();
    const host::PhotoInput k = host::photo_input();
    const host::MouseState m = host::mouse_state();
    const overlay::PhotoPanelInput ui = overlay::take_photo_input();
    u32 b = p.digital1 | (u32)p.digital2 << 16;
    {   // a steering wheel's buttons
        static const struct { u32 wheel, pad; } same[] = {
            {host::WBTN_CROSS, D2_CROSS}, {host::WBTN_SQUARE, D2_SQUARE}, {host::WBTN_CIRCLE, D2_CIRCLE}, {host::WBTN_TRIANGLE, D2_TRIANGLE},
            {host::WBTN_SHIFT_UP, D2_R1}, {host::WBTN_SHIFT_DOWN, D2_L1}, {host::WBTN_SELECT, D1_SELECT}, {host::WBTN_START, D1_START},
            {host::WBTN_R3, D1_R3}, {host::WBTN_L3, D1_L3}, {host::WBTN_UP, D1_UP}, {host::WBTN_DOWN, D1_DOWN}, {host::WBTN_LEFT, D1_LEFT},
            {host::WBTN_RIGHT, D1_RIGHT},
        };
        const u32 w = host::wheel_input().buttons;
        for (const auto& q : same)
            if (w & q.wheel) b |= q.pad;
    }
    const u32 now_b = b & ~g_prev_buttons, now_k = k.keys & ~g_prev_keys;
    g_prev_buttons = b;
    g_prev_keys = k.keys;
    using namespace host;
    if (now_b) g_keyboard = false;
    if (now_k || ui.tab >= 0 || ui.row >= 0 || k.wheel != 0) g_keyboard = true;
    if ((now_b & (D2_CIRCLE | D1_START)) || (now_k & PK_EXIT)) return false;
    if (g_capture) return true;   // hold still: the picture is being taken
    if (g_sets && g_saving == 0 && apply_settings()) {
        *redraw = g_capture = true;
        return true;
    }
    if ((now_b & D2_SQUARE) || (now_k & PK_SHOOT)) {
        g_capture = true;
        LOG_I("photo: shutter");
        return true;
    }
    if ((now_b & D2_TRIANGLE) || (now_k & PK_PANEL)) g_panel = !g_panel;

    // ---- the panel
    if (g_panel) {
        int tab = g_tab;
        if ((now_b & D2_R1) || (now_k & PK_TAB)) tab = (tab + 1) % 3;
        if (now_b & D2_L1) tab = (tab + 2) % 3;
        if (ui.tab >= 0) tab = std::min(ui.tab, 2);
        g_tab = tab;
        std::vector<Row>& rs = rows(tab);
        int& sel = g_sel[tab];
        const int n = (int)rs.size();
        // held directions repeat, and count for more after a while
        static u64 since = 0, last = 0;
        const u64 now = time_usec();
        int dx = 0, dy = 0, times = 1;
        const bool left = (b & D1_LEFT) || (k.keys & PK_LEFT), right = (b & D1_RIGHT) || (k.keys & PK_RIGHT);
        const bool up = (b & D1_UP) || (k.keys & PK_UP), down = (b & D1_DOWN) || (k.keys & PK_DOWN);
        const bool fresh = (now_b & (D1_LEFT | D1_RIGHT | D1_UP | D1_DOWN)) || (now_k & (PK_LEFT | PK_RIGHT | PK_UP | PK_DOWN));
        if (fresh) since = last = now;
        if (fresh || ((left || right || up || down) && now - since > 350000 && now - last > 55000)) {
            last = now;
            dx = (int)right - (int)left;
            dy = (int)down - (int)up;
            if (now - since > 1500000) times = 3;
        }
        if (dy) sel = (sel + dy + n) % n;
        if (dx) *redraw |= adjust(rs[sel], dx, times);
        if (ui.row >= 0 && ui.row < n) {
            sel = ui.row;
            if (ui.frac >= 0) *redraw |= set_fraction(rs[sel], ui.frac);
            else if (rs[sel].i && ui.dir) *redraw |= adjust(rs[sel], ui.dir, 1);
        }
        const bool action = !rs[sel].f && !rs[sel].i;
        if (((now_b & D2_CROSS) || (now_k & PK_OK) || (ui.row >= 0 && ui.dir)) && action) {
            rs[sel].changed();
            *redraw |= !rs[sel].look;
        }
    }
    if ((now_b & D1_SELECT) || (now_k & PK_NEXT_CAR))
        for (Row& r : rows(0))
            if (r.i == &g_focus) *redraw |= adjust(r, 1, 1);

    // ---- the camera
    const Camera old = g_cam;
    float lx = stick(p.lx), ly = -stick(p.ly), rx = stick(p.rx), ry = -stick(p.ry);
    float lift = p.pressure[11] / 255.0f - p.pressure[10] / 255.0f;   // R2 up, L2 down
    auto key = [&](u32 bit) { return k.keys & bit ? 1.0f : 0.0f; };
    lx += key(PK_D) - key(PK_A);
    ly += key(PK_W) - key(PK_S);
    lift += key(PK_E) - key(PK_Q);
    const float fine = std::clamp(2 * std::tan(half_fov(1)), 0.05f, 1.4f);   // slower through a longer lens
    float yaw = rx * 1.7f * fine * dt, pitch = ry * 1.3f * fine * dt;
    // the mouse looks around while its right button is held, or the left one beside the panel
    static float mx = -1, my = -1;
    if (m.x >= 0 && ((m.buttons & 2) || ((m.buttons & 1) && !ui.over))) {
        if (mx >= 0) {
            yaw += (m.x - mx) * 16 / 9 * fine;
            pitch -= (m.y - my) * fine;
        }
        mx = m.x;
        my = m.y;
    } else {
        mx = my = -1;
    }
    if (k.wheel != 0) g_cam.zoom = std::clamp(g_cam.zoom * std::pow(1.1f, k.wheel), 1.0f, 12.0f);
    if ((now_b & D1_R3) || (now_k & PK_RESET)) {   // level again, no zoom
        g_cam.roll = g_roll_deg = 0;
        g_cam.zoom = 1;
    }
    float speed = 0.45f * std::pow(1.65f, g_speed);   // 5: 5.5 m/s, 10: 67 m/s
    if ((b & D1_L3) || (k.keys & PK_FAST)) speed *= 4;
    if (k.keys & PK_SLOW) speed *= 0.25f;
    const Car* c = focus_car();
    if (g_cam_mode == ORBIT && c) {
        g_cam.yaw += yaw * 1.5f;
        g_cam.pitch = std::clamp(g_cam.pitch + pitch * 1.5f, -80 * kDeg, 35 * kDeg);
        g_cam.dist = std::clamp(g_cam.dist * std::exp(-ly * dt * 1.2f), 1.5f, 80.0f);
        const float s = g_cam.dist * 0.4f * dt;
        g_cam.aim.x = std::clamp(g_cam.aim.x + lx * s, -10.0f, 10.0f);
        g_cam.aim.y = std::clamp(g_cam.aim.y + lift * s, -2.0f, 10.0f);
        const Axes a = axes(g_cam.yaw, g_cam.pitch, 0);
        g_cam.pos = aim_point(*c) + a.r * g_cam.aim.x + V3{0, g_cam.aim.y, 0} - a.f * g_cam.dist;
    } else {
        g_cam.yaw += yaw;
        g_cam.pitch = std::clamp(g_cam.pitch + pitch, -89 * kDeg, 89 * kDeg);
        if (g_cam_mode == FREE) {
            const Axes a = axes(g_cam.yaw, g_cam.pitch, 0);
            g_cam.pos = g_cam.pos + (a.r * lx + a.f * ly + V3{0, lift, 0}) * (speed * dt);
        } else if (ly != 0) {
            g_cam.zoom = std::clamp(g_cam.zoom * std::exp(ly * dt * 1.2f), 1.0f, 12.0f);
        }
    }
    if (g_cam.yaw > kPi) g_cam.yaw -= 2 * kPi;
    if (g_cam.yaw < -kPi) g_cam.yaw += 2 * kPi;
    // not through the ground beside a car, whose height is known there
    for (const Car& q : g_cars) {
        const V3 d = g_cam.pos - q.pos;
        if (d.x * d.x + d.z * d.z < 64) g_cam.pos.y = std::max(g_cam.pos.y, q.pos.y - 0.15f);
    }
    *redraw |= memcmp(&old, &g_cam, sizeof old) != 0;
    return true;
}

// ------------------------------------------------------------------ the frame
float frac(double x) { return (float)(x - std::floor(x)); }
float bits(u32 i) {   // radical inverse, base 2
    i = (i << 16) | (i >> 16);
    i = ((i & 0x55555555u) << 1) | ((i & 0xAAAAAAAAu) >> 1);
    i = ((i & 0x33333333u) << 2) | ((i & 0xCCCCCCCCu) >> 2);
    i = ((i & 0x0F0F0F0Fu) << 4) | ((i & 0xF0F0F0F0u) >> 4);
    i = ((i & 0x00FF00FFu) << 8) | ((i & 0xFF00FF00u) >> 8);
    return i * 2.3283064365386963e-10f;
}

int sample_count() {
    const Car* c = focus_car();
    bool blur = g_blur > 0;
    if (blur && g_pan != ZOOM) {   // (nothing moves: a race that has not started)
        float v = 0;
        for (const Car& q : g_cars) v = std::max(v, len(q.vel));
        blur = v * exposure_time() > 0.002f && (g_pan == STATIC || (c && len(c->vel) * exposure_time() > 0.002f));
    }
    return blur || g_aperture ? kSamples[g_quality] : kSamplesPlain;
}

void next_frame() {
    constexpr int SETTLE = 4;   // frames at rest before sample 0: the frames under way have been shown
    g_still++;
    g_sub = {};
    const int n = sample_count(), i = g_still - SETTLE;
    g_frame = {};
    g_frame.count = (u32)n;
    g_frame.picture = g_picture;
    if (i <= 0) {
        g_frame.state = Frame::LIVE;
    } else if (i < n) {
        g_frame.state = Frame::SAMPLE;
        g_frame.index = (u32)i;
        g_frame.jx = frac(0.5 + i * 0.7548776662466927) - 0.5f;
        g_frame.jy = frac(0.5 + i * 0.5698402909980532) - 0.5f;
        g_sub.u = std::min(bits((u32)i) + 0.5f / n, 1.0f);
        g_sub.t = (g_sub.u - 0.5f) * exposure_time();
        const float r = std::sqrt(frac(i * 0.6180339887498949)), a = i * 2.399963229728653f;
        g_sub.lx = r * std::cos(a);
        g_sub.ly = r * std::sin(a);
    } else {
        g_frame.state = Frame::HOLD;
        g_frame.index = (u32)n;
    }
    pose_cars(g_sub.t);
}

void update_panel() {
    overlay::PhotoPanel p;
    p.active = true;
    p.shown = g_panel;
    p.keyboard = g_keyboard;
    p.tab = g_tab;
    p.sel = g_sel[g_tab];
    for (const char* t : kTabs) p.tabs.push_back(t);
    for (const Row& r : rows(g_tab)) {
        overlay::PhotoPanel::Row o;
        o.name = r.name;
        o.value = r.text ? r.text() : "";
        o.frac = fraction(r);
        o.action = !r.f && !r.i;
        p.rows.push_back(o);
    }
    p.capturing = g_capture || g_saving > 0;
    // (in steps: the overlay is drawn again whenever it changes)
    p.progress = g_frame.state == Frame::SAMPLE ? std::floor(16.0f * g_frame.index / g_frame.count) / 16 : g_frame.state == Frame::HOLD ? 1.0f : 0.0f;
    overlay::set_photo_panel(p);
}

// the lens: its radius in metres. A 24 mm high sensor would show little blur at a track's distances: four times that
float lens_radius() {
    if (!g_aperture) return 0;
    return 0.012f * focal_scale() * 4 / kStops[g_aperture] / 2;
}

std::string save_path() {
    namespace fs = std::filesystem;
    const char* e = getenv("F1CE_PHOTO_DIR");
    const fs::path dir = e && *e ? fs::path(e) : fs::path("photos");
    std::error_code ec;
    fs::create_directories(dir, ec);
    const time_t t = time(nullptr);
    tm lt{};
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char b[64];
    strftime(b, sizeof b, "F1CE_%Y-%m-%d_%H-%M-%S", &lt);
    fs::path p = dir / (std::string(b) + ".png");
    for (int i = 2; i < 100 && fs::exists(p, ec); i++) p = dir / (std::string(b) + "_" + std::to_string(i) + ".png");
    const auto u = p.generic_u8string();
    return std::string((const char*)u.data(), u.size());
}
}  // namespace

bool active() { return g_on.load(std::memory_order_relaxed); }
void request_toggle() { g_request = 1; }

void car_substep(u32 car) {
    auto it = std::find_if(g_tracks.begin(), g_tracks.end(), [&](const Track& t) { return t.car == car; });
    const u64 now = time_usec();
    if (it == g_tracks.end()) {
        std::erase_if(g_tracks, [&](const Track& t) { return now - t.at > 5000000; });
        if (g_tracks.size() >= 64) return;
        g_tracks.push_back({});
        it = g_tracks.end() - 1;
        it->car = car;
    }
    memcpy(it->pose[it->n & 7], gmem(car + CAR_MATRIX), 64);
    it->n++;
    it->at = now;
}

bool ticks(PPUContext& c) {
    if (g_online_image) return false;
    if (g_views) g_views_last = g_views;
    g_views = 0;
    const int request = g_request.exchange(0);
    if (!g_on) {
        bool want = request == 2 || (request == 1 && g_pause_menu);
        static bool l3 = true;
        if (available() && replay_or_tv()) {
            const bool held = (host::pad_state().digital1 & D1_L3) != 0;
            want |= request == 1 || (held && !l3);
            l3 = held;
        } else {
            l3 = true;
        }
        if (!want || !available()) return false;
        open();
    } else if (request == 1) {
        close();
        return false;
    }
    const u64 now = time_usec();
    const float dt = std::min((now - g_last_us) / 1e6f, 0.1f);
    g_last_us = now;
    bool redraw = g_lost.exchange(false);
    if (!input(dt, &redraw)) {
        close();
        return false;
    }
    if (!g_focus_mode) g_focus_dist = std::clamp(auto_focus_dist(), 0.5f, 400.0f);
    if (redraw) g_still = 0, g_picture++;
    next_frame();
    {
        const Look l = make_look();
        std::lock_guard lk(g_m);
        g_look = l;
    }
    g_dry = !g_water;
    update_panel();
    if (log_on()) {
        static u64 next = 0;
        if (now >= next) {
            next = now + 1000000;
            LOG_I("photo: camera %.2f %.2f %.2f yaw %.1f pitch %.1f fov %.1f zoom %.2f, focus %.1f m, sample %u of %u (state %d)", g_cam.pos.x,
                  g_cam.pos.y, g_cam.pos.z, g_cam.yaw / kDeg, g_cam.pitch / kDeg, g_cam.fov, g_cam.zoom, g_focus_dist, g_frame.index,
                  g_frame.count, (int)g_frame.state);
        }
    }
    c.r[31] = 0;
    return true;
}

// out: the PlayerCam output (hle_camera.cpp)
void view(u32 out) {
    g_views++;
    if (!g_on) {
        g_view.pos = ldv(out + 0xB0);
        g_view.f = ldv(out + 0xA0);
        g_view.half = ldf32(out + 0x100);
        const u32 ctl = ld32(out + 0xC);
        g_view.car = ctl && mem::readable(ctl, 0x28) ? ld32(ctl + 0x24) : 0;
        g_view.at = time_usec();
        return;
    }
    Axes a = axes(g_cam.yaw, g_cam.pitch, g_cam.roll);
    V3 pos = g_cam.pos;
    float zoom = 1;
    if (const Car* c = focus_car(); c && g_sub.t != 0) {
        const V3 p1 = pos_at(*c, g_sub.t);
        if (g_pan == FOLLOW) {   // rigidly with the car
            const V3 w = c->omega * g_sub.t;
            pos = p1 + rot_vec(pos - c->pos, w);
            a = {rot_vec(a.r, w), rot_vec(a.u, w), rot_vec(a.f, w)};
        } else if (g_pan == PAN) {   // turned by what the car moved, seen from here
            const V3 d0 = aim_point(*c) - pos, d1 = d0 + (p1 - c->pos);
            const float yaw = std::atan2(d1.x, d1.z) - std::atan2(d0.x, d0.z);
            const float pitch = std::atan2(d1.y, std::hypot(d1.x, d1.z)) - std::atan2(d0.y, std::hypot(d0.x, d0.z));
            const V3 w1{0, yaw, 0};
            a = {rot_vec(a.r, w1), rot_vec(a.u, w1), rot_vec(a.f, w1)};
            const V3 side = norm(cross(V3{0, 1, 0}, a.f)), w2 = side * -pitch;
            a = {rot_vec(a.r, w2), rot_vec(a.u, w2), rot_vec(a.f, w2)};
        }
    }
    if (g_pan == ZOOM && g_blur > 0) zoom = std::exp((g_sub.u - 0.5f) * 0.6f * g_blur / 100);
    const float R = lens_radius();
    pos = pos + a.r * (g_sub.lx * R) + a.u * (g_sub.ly * R);
    stv(out + 0x80, a.r); stv(out + 0x90, a.u); stv(out + 0xA0, a.f); stv(out + 0xB0, pos);
    stf32(out + 0xC0, a.r.x); stf32(out + 0xC4, a.u.x); stf32(out + 0xC8, a.f.x);
    stf32(out + 0xD0, a.r.y); stf32(out + 0xD4, a.u.y); stf32(out + 0xD8, a.f.y);
    stf32(out + 0xE0, a.r.z); stf32(out + 0xE4, a.u.z); stf32(out + 0xE8, a.f.z);
    stf32(out + 0xF0, -dot(pos, a.r)); stf32(out + 0xF4, -dot(pos, a.u)); stf32(out + 0xF8, -dot(pos, a.f));
    stf32(out + 0x100, half_fov(zoom));
    stf32(out + 0x104, 0.2f);
}

// Row vectors: clip = v * P. A shift of the picture by s is s * w on x and y; the lens' offset is taken back at the focus
// distance, so what lies there does not move.
void projection(u32 m) {
    if (!g_on) return;
    const float R = lens_radius(), d = std::max(g_focus_dist, 0.3f);
    const float sx = 2 * g_frame.jx / (1280 * rsx::res_scale_x()) + g_sub.lx * R / d * ldf32(m);
    const float sy = 2 * g_frame.jy / (720 * rsx::res_scale_y()) + g_sub.ly * R / d * ldf32(m + 0x14);
    if (sx == 0 && sy == 0) return;
    for (int row = 0; row < 4; row++) {
        const u32 r = m + row * 16;
        const float w = ldf32(r + 12);
        stf32(r, ldf32(r) + sx * w);
        stf32(r + 4, ldf32(r + 4) + sy * w);
    }
}

// The tone mapping divides the scene's light by its luminance, which grows with the sky and the sun in view: right at once
// here (the game adapts over frames), at most twice that of the track (a camera placed against the sun would show a black
// car), and held while the samples are taken. EXPOSURE changes it, so bright and dark parts keep their detail.
void exposure(double& target, double& adapted, float geometry, float range) {
    static double before = 0, held = 0;   // before: the game's, put back at the end
    if (!g_on) {
        if (before > 0) adapted = before;
        before = held = 0;
        return;
    }
    if (before <= 0) before = adapted;
    if (g_frame.state == Frame::LIVE || held <= 0) {
        double l = target;
        if (geometry > 0) l = std::min(l, geometry * (range > 0 ? std::min(range, 2.0f) : 2.0));
        l /= std::exp2(g_ev);
        held = held > 0 ? held + (l - held) * 0.5 : l;
    }
    target = adapted = held;
}

bool lua(const std::string& name, bool& value) {
    if (name.rfind("F1CE_PHOTO:", 0) != 0) return false;
    const std::string what = name.substr(11);
    if (what == "available") value = available();
    else if (what == "enter") g_request = 2, value = true;
    else if (what == "active") value = g_on || g_request == 2;
    else if (what == "menu") g_pause_menu = value = true;
    else if (what == "menu_closed") g_pause_menu = false, value = true;
    else return false;
    return true;
}

void pad_filter(host::PadState& s) {
    if (g_on) { s = {}; return; }
    if (!g_latch) return;
    // (the keyboard's bindings come back only with the input thread's next look at it)
    if (s.digital1 || s.digital2 || time_usec() - g_closed < 100000) s = {};
    else g_latch = false;
}
void wheel_filter(u32& buttons) {
    if (!g_on && g_latch_wheel && !buttons && time_usec() - g_closed >= 100000) g_latch_wheel = false;
    if (g_on || g_latch_wheel) buttons = 0;
}
bool replay_latch(u32 buttons) {
    if (g_latch_replay && !buttons && time_usec() - g_closed >= 100000) g_latch_replay = false;
    return g_latch_replay;
}

void queue_flip(u64 n) { g_tags[n & 15] = g_on ? g_frame : Frame{}; }

void begin_flip(u64 n) { g_shown = g_tags[n & 15]; }
const Frame& frame() { return g_shown; }
bool skip_present() {
    static u64 last = 0;
    const u64 now = time_usec();
    if (g_shown.state == Frame::SAMPLE && g_shown.index + 1 < g_shown.count && now - last < 15000) return true;
    last = now;
    return false;
}
bool turbo() { return g_on && g_frame.state != Frame::HOLD; }

bool dry_lens() { return g_on && g_dry; }
bool hide_draw(u32 offset, bool blend, bool depth_test) {
    return g_on && blend && !depth_test && rsx::is_display(offset);
}
void lost() { g_lost = true; }
bool capture_due(u32 have) {
    if (!g_capture || have < g_shown.count || g_shown.picture != g_picture) return false;
    g_saving++;
    g_capture = false;
    return true;
}
void captured(std::vector<u32>&& argb, u32 w, u32 h) {
    std::thread([px = std::move(argb), w, h] {
        const std::string path = save_path();
        if (host::save_png(path.c_str(), px.data(), w, h)) {
            LOG_I("photo: saved %s (%ux%u)", path.c_str(), w, h);
            overlay::show_note("Photo saved: " + path, 3500000);
        } else {
            LOG_W("photo: cannot write %s", path.c_str());
            overlay::show_note("The photo could not be saved: " + path, 5000000);
        }
        g_saving--;
    }).detach();
}
Look look() {
    std::lock_guard lk(g_m);
    return g_look;
}
}  // namespace photo

// 0x2CED34: r5 = the PlayerCam output + 0x70 (matrix, field of view) goes to the scene's camera
bool photo_view_hook(PPUContext& c) {
    photo::view((u32)c.r[5] - 0x70);
    return false;
}
