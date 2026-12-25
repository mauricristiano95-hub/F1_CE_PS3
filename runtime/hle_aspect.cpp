// Output format (F1CE_SCALE). 480p and 576p are the PS3 video modes: the game finds them in cellVideoOutGetState and lays
// out its picture and interface for them. Any other format keeps the game on 720p with the render targets scaled:
// in a 3D scene the cameras take the format's aspect ratio (below) and the interface stays 16:9 in the middle of the
// image; everything else (menus, loading screens) is the 16:9 picture between black bars.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "kernel.h"
#include "photo.h"
#include "rsx.h"

void sub_003FB310(PPUContext& __restrict c);

namespace rsx {
namespace {
struct Format { float x = 1, y = 1; u8 lines = 0; bool narrow = false; };
Format parse_format(const char* e) {
    Format f;
    int a = 0, b = 0;
    if (!e || !*e) return f;
    if (strchr(e, 'p')) {   // 480p, 576p, 480p:4x3, 576p:4x3
        f.lines = atoi(e) == 576 ? 2 : 1;
        f.narrow = strstr(e, ":4x3") != nullptr;
    } else if (sscanf(e, "%dx%d", &a, &b) == 2 && a > 0 && b > 0) {
        f.x = std::clamp(a / 1280.0f, 0.5f, 4.0f);
        f.y = std::clamp(b / 720.0f, 0.5f, 4.0f);
    } else {
        f.x = f.y = std::clamp((float)atof(e), 1.0f, 4.0f);
    }
    return f;
}
// the format the game started with: the PS3 modes stay for the whole run (the game laid out its buffers for them)
const Format& format() {
    static const Format v = parse_format(getenv("F1CE_SCALE"));
    return v;
}
u32 g_display[8];   // offsets the game has flipped
// Render settings that can change while the game runs (the game's Display Settings menu, hle_settings.cpp): requests
// are taken by the renderer at the end of a frame (settings_apply), which then rebuilds what depends on them, so one
// frame is drawn with one set of values throughout:
//  - the internal resolution (the scaled formats; a PS3 video mode stays), the shadow map and reflection map sizes:
//    the render targets whose scale changed are released and made again;
//  - MSAA samples: the multisampled images are resolved and released, and made again with the new count when drawn;
//  - texture resolution (F1CE_TEX_RES): the texture cache is emptied and textures are uploaded again.
//
// The shadow maps (the game's 1024x2048 depth targets, no other target has that size) follow the internal resolution
// like every target, or with F1CE_SHADOW_RES=<k> are k times their original size whatever it is (0.5 = 512x1024, a
// lighter GPU load; 2 = 2048x4096, sharper edges). Their depth buffers take the same scale (get_depth).
// The reflection cube map's faces (the only 256x256 targets in races, and their shared depth buffer) likewise with
// F1CE_CUBE_RES=<k> (0.5 = 128x128, 2 = 512x512); the cube textures built from them take the faces' size.
float env_res(const char* e) { return e && *e ? std::clamp((float)atof(e), 0.25f, 4.0f) : 0; }
int env_msaa() {
    if (getenv("F1CE_NO_MSAA")) return 1;
    const int x = getenv("F1CE_MSAA") ? atoi(getenv("F1CE_MSAA")) : 4;
    return x == 1 || x == 2 || x == 4 || x == 8 || x == 16 ? x : 4;
}
int env_tex_res() { return getenv("F1CE_TEX_RES") ? std::clamp(atoi(getenv("F1CE_TEX_RES")), 0, 4) : 0; }
int env_vsync() { return getenv("F1CE_VSYNC") ? std::clamp(atoi(getenv("F1CE_VSYNC")), -1, 1) : 1; }
bool env_on(const char* name) { return getenv(name) && atoi(getenv(name)) != 0; }
struct Settings {
    float x, y;            // internal resolution scale
    float shadow, cube;    // fixed target scales (0: the internal resolution's)
    int msaa, tex_res, vsync;
};
std::mutex g_settings_lock;
Settings g_want{format().x,  format().y,    env_res(getenv("F1CE_SHADOW_RES")), env_res(getenv("F1CE_CUBE_RES")),
                env_msaa(), env_tex_res(), env_vsync()};
// what the renderer draws with (written by it only)
std::atomic<float> g_cur_x{g_want.x}, g_cur_y{g_want.y}, g_cur_shadow{g_want.shadow}, g_cur_cube{g_want.cube};
std::atomic<int> g_cur_msaa{g_want.msaa}, g_cur_tex_res{g_want.tex_res}, g_cur_vsync{g_want.vsync};
std::atomic<bool> g_fxaa{env_on("F1CE_FXAA")}, g_stretch{env_on("F1CE_STRETCH")};
std::string g_value = getenv("F1CE_SCALE") ? getenv("F1CE_SCALE") : "";
float fixed_scale(u32 w, u32 h) {
    return w == 1024 && h == 2048 ? g_cur_shadow.load(std::memory_order_relaxed)
         : w == 256 && h == 256   ? g_cur_cube.load(std::memory_order_relaxed)
                                  : 0;
}
}  // namespace

float res_scale_x() { return g_cur_x.load(std::memory_order_relaxed); }
float res_scale_y() { return g_cur_y.load(std::memory_order_relaxed); }
bool res_scaled() { return res_scale_x() != 1 || res_scale_y() != 1; }
bool res_changeable() { return !format().lines; }
std::string res_value() {
    std::lock_guard<std::mutex> lk(g_settings_lock);
    return g_value;
}
bool res_request(const std::string& value) {
    if (!res_changeable()) return false;
    const Format f = parse_format(value.c_str());
    if (f.lines) return false;
    std::lock_guard<std::mutex> lk(g_settings_lock);
    g_value = value;
    g_want.x = f.x;
    g_want.y = f.y;
    LOG_I("settings: internal resolution %s (scale %.3g x %.3g) requested", value.empty() ? "1280x720" : value.c_str(), f.x, f.y);
    return true;
}
void shadow_res_request(const char* value) {
    std::lock_guard<std::mutex> lk(g_settings_lock);
    g_want.shadow = env_res(value);
}
void cube_res_request(const char* value) {
    std::lock_guard<std::mutex> lk(g_settings_lock);
    g_want.cube = env_res(value);
}
void msaa_request(int samples) {
    std::lock_guard<std::mutex> lk(g_settings_lock);
    g_want.msaa = samples == 1 || samples == 2 || samples == 4 || samples == 8 || samples == 16 ? samples : 4;
}
void tex_res_request(int drop) {
    std::lock_guard<std::mutex> lk(g_settings_lock);
    g_want.tex_res = std::clamp(drop, 0, 4);
}
void vsync_request(int v) {
    std::lock_guard<std::mutex> lk(g_settings_lock);
    g_want.vsync = std::clamp(v, -1, 1);
}
int msaa_setting() { return g_cur_msaa.load(std::memory_order_relaxed); }
int tex_res_setting() { return g_cur_tex_res.load(std::memory_order_relaxed); }
int vsync_setting() { return g_cur_vsync.load(std::memory_order_relaxed); }
void fxaa_set(bool on) { g_fxaa = on; }
bool fxaa_setting() { return g_fxaa.load(std::memory_order_relaxed); }
void stretch_set(bool on) { g_stretch = on; }
bool stretch_setting() { return g_stretch.load(std::memory_order_relaxed); }
u32 settings_apply() {
    Settings w;
    {
        std::lock_guard<std::mutex> lk(g_settings_lock);
        w = g_want;
    }
    u32 changed = 0;
    if (w.x != g_cur_x.load() || w.y != g_cur_y.load() || w.shadow != g_cur_shadow.load() || w.cube != g_cur_cube.load()) {
        changed |= CHANGED_TARGETS;
        g_cur_x = w.x;
        g_cur_y = w.y;
        g_cur_shadow = w.shadow;
        g_cur_cube = w.cube;
        LOG_I("settings: internal resolution %ux%u (scale %.3g x %.3g), shadow maps x%g, reflection map x%g (0: internal)",
              (u32)std::lround(1280 * w.x), (u32)std::lround(720 * w.y), w.x, w.y, w.shadow, w.cube);
    }
    if (w.msaa != g_cur_msaa.load()) {
        changed |= CHANGED_MSAA;
        g_cur_msaa = w.msaa;
        LOG_I("settings: MSAA %dx", w.msaa);
    }
    if (w.tex_res != g_cur_tex_res.load()) {
        changed |= CHANGED_TEXTURES;
        g_cur_tex_res = w.tex_res;
        LOG_I("settings: textures without their %d largest levels", w.tex_res);
    }
    if (w.vsync != g_cur_vsync.load()) {
        changed |= CHANGED_VSYNC;
        g_cur_vsync = w.vsync;
        LOG_I("settings: vsync %d", w.vsync);
    }
    return changed;
}
float target_scale_x(u32 w, u32 h) { const float k = fixed_scale(w, h); return k ? k : res_scale_x(); }
float target_scale_y(u32 w, u32 h) { const float k = fixed_scale(w, h); return k ? k : res_scale_y(); }
void video_mode(u8* id, u8* aspect) {
    *id = format().lines == 1 ? 4 : format().lines == 2 ? 5 : 2;
    *aspect = format().narrow ? 1 : 2;
}
// A 3D scene builds its picture camera (16:9) every frame; the 2D screens build none and make at most ~50 draws. The draw
// count alone (>= 800) flickered: a lone car on track in the rain, as in the career driver tests, crosses it all the time,
// and each crossing switched the picture between the wide format and 16:9 between bars. So the scene starts with the
// first frame that builds a picture camera or makes 800 draws, and ends only after half a second of frames with neither.
std::atomic<u32> g_cameras{0};   // picture cameras built since the last frame end
std::atomic<bool> g_wide{false};
bool wide_frame() { return g_wide.load(std::memory_order_relaxed); }
void note_frame_scene(u64 draws) {
    static int quiet = 0;
    if (res_scale_x() == res_scale_y()) {   // (no wide format, or no longer one)
        g_wide = false;
        return;
    }
    const bool scene = g_cameras.exchange(0) > 0 || draws >= 800;
    quiet = scene ? 0 : quiet + 1;
    if (scene != g_wide.load(std::memory_order_relaxed) && (scene || quiet >= 15)) {
        static int logged = 0;
        if (logged++ < 200) LOG_I("aspect: %s the wide format at %.2f s (%u draws)", scene ? "entering" : "leaving", time_usec() / 1e6, (u32)draws);
        g_wide = scene;
    }
}
double present_aspect(u32 w, u32 h) {
    if (format().lines) return format().narrow ? 4.0 / 3.0 : 16.0 / 9.0;   // (the PS3 modes have non-square pixels)
    return wide_frame() ? (double)w * res_scale_x() / (h * res_scale_y()) : (double)w / h;
}
void note_display(u32 offset) {
    for (u32& d : g_display) {
        if (d == offset) return;
        if (!d) { d = offset; return; }
    }
}
// The interface is the blended 2D work on the display buffer; the picture under it arrives there unblended.
bool is_display(u32 offset) {
    for (u32 d : g_display)
        if (d == offset) return true;
    return false;
}
bool hud_draw(u32 offset, bool blend, bool depth_test) {
    return blend && !depth_test && wide_frame() && is_display(offset);
}
void hud_rect(u32 pw, u32 ph, float* x, float* y, float* w, float* h) {
    *w = (float)pw; *h = (float)ph; *x = *y = 0;
    if ((double)pw / ph > 16.0 / 9.0) { *w = ph * 16.0f / 9.0f; *x = (pw - *w) / 2; }
    else { *h = pw * 9.0f / 16.0f; *y = (ph - *h) / 2; }
}
// The interface's area in a ww x wh window (overlay.cpp lines its race graphics up with it): the presented image (the
// renderers' present_rect: the display buffer's aspect ratio centred, unless F1CE_STRETCH=1), and of a wide frame its
// 16:9 middle.
void hud_window_rect(u32 ww, u32 wh, float* x, float* y, float* w, float* h) {
    *x = *y = 0; *w = (float)ww; *h = (float)wh;
    if (!ww || !wh) return;
    if (!stretch_setting()) {
        const double a = present_aspect(1280, 720);
        if ((double)ww / wh > a) { *w = (float)(wh * a); *x = (ww - *w) / 2; }
        else { *h = (float)(ww / a); *y = (wh - *h) / 2; }
    }
    if (wide_frame()) {
        float hx, hy;
        hud_rect((u32)std::lround(*w), (u32)std::lround(*h), &hx, &hy, w, h);
        *x += hx; *y += hy;
    }
}
}  // namespace rsx

// Every camera builds its projection and culling frustum in 0x3FB310 from a vertical field of view (+0x238) and an aspect
// ratio (+0x23C); bit 0 of +0x234 asks for a rebuild. The picture camera is the one at 16:9. It is built for the format
// from the same fields, so the frustum follows and nothing is culled at the new edges: a wider format keeps the vertical
// field and opens the sides, a narrower one keeps the horizontal field and opens the top and bottom. The game's values
// are put back: it reads them again for its own purposes.
bool camera_projection_hook(PPUContext& c) {
    static thread_local bool inside = false;
    const u32 cam = (u32)c.r[3];
    if (inside) return false;
    const float aspect = std::bit_cast<float>(ld32(cam + 0x23C)), base = 16.0f / 9.0f;
    if (std::fabs(aspect - base) > 0.001f) return false;
    rsx::g_cameras++;
    if (!rsx::wide_frame() && !photo::active()) return false;
    const float target = rsx::wide_frame() ? base * rsx::res_scale_x() / rsx::res_scale_y() : aspect;
    const u32 fov = ld32(cam + 0x238), aspect_bits = ld32(cam + 0x23C), flags = ld32(cam + 0x234);
    if (target < base) st32(cam + 0x238, std::bit_cast<u32>(2 * std::atan(std::tan(std::bit_cast<float>(fov) / 2) * base / target)));
    st32(cam + 0x23C, std::bit_cast<u32>(target));
    st32(cam + 0x234, flags | 1);
    inside = true;
    sub_003FB310(c);
    inside = false;
    st32(cam + 0x238, fov);
    st32(cam + 0x23C, aspect_bits);
    photo::projection(cam + 0x2B0);   // Photo Mode's lens (hle_photo.cpp)
    return true;
}
