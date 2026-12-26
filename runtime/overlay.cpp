// System dialogs over the game (overlay.h). Laid out with Dear ImGui's draw lists, rasterised here on the CPU (the
// renderers only blend the finished image), so OpenGL and Vulkan share one implementation. The dialog runs on the RSX
// thread, once per presented frame; the save threads wait for its answer.
#include "overlay.h"

#include "host.h"
#include "kernel.h"
#include "mods.h"
#include "photo.h"
#include "rsx.h"

#include <SDL3/SDL.h>
#include <imgui.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <ctime>
#include <unordered_map>

#include "font_black_italic.h"
#include "font_medium.h"
#include "font_semibold_italic.h"

bool replay_paused();   // hle_replay.cpp: a replay paused by the director

namespace overlay {
namespace {
// ------------------------------------------------------------------ software rasteriser for ImGui draw data
struct SoftTex { int w = 0, h = 0; const u8* px = nullptr; };   // RGBA8, straight alpha

struct Target {
    u32 w = 0, h = 0;
    std::vector<u32> px;   // premultiplied RGBA8
};

inline void blend(u32& d, u32 sr, u32 sg, u32 sb, u32 sa) {   // source premultiplied, 0..255
    const u32 ia = 255 - sa;
    const u32 dr = d & 255, dg = (d >> 8) & 255, db = (d >> 16) & 255, da = d >> 24;
    d = (sr + (dr * ia + 127) / 255) | (sg + (dg * ia + 127) / 255) << 8 | (sb + (db * ia + 127) / 255) << 16 |
        (sa + (da * ia + 127) / 255) << 24;
}

void sample(const SoftTex& t, float u, float v, float o[4]) {   // bilinear, clamped
    const float x = u * t.w - 0.5f, y = v * t.h - 0.5f;
    int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    const float fx = x - x0, fy = y - y0;
    const int x1 = std::clamp(x0 + 1, 0, t.w - 1), y1 = std::clamp(y0 + 1, 0, t.h - 1);
    x0 = std::clamp(x0, 0, t.w - 1);
    y0 = std::clamp(y0, 0, t.h - 1);
    const u8 *p00 = t.px + (y0 * t.w + x0) * 4, *p10 = t.px + (y0 * t.w + x1) * 4;
    const u8 *p01 = t.px + (y1 * t.w + x0) * 4, *p11 = t.px + (y1 * t.w + x1) * 4;
    for (int c = 0; c < 4; c++) {
        const float top = p00[c] + (p10[c] - p00[c]) * fx, bot = p01[c] + (p11[c] - p01[c]) * fx;
        o[c] = (top + (bot - top) * fy) * (1.0f / 255.0f);
    }
}

void unpack(ImU32 c, float o[4]) {
    for (int i = 0; i < 4; i++) o[i] = ((c >> (i * 8)) & 255) * (1.0f / 255.0f);
}

// One triangle, in 1/16 pixel fixed point: shared edges are exact, and the tie rule gives their pixels to one side
// only (else the seams of translucent rectangles would be blended twice).
void raster_tri(Target& t, const ImDrawVert* v0, const ImDrawVert* v1, const ImDrawVert* v2, const SoftTex* tex,
                int cx0, int cy0, int cx1, int cy1) {
    constexpr s64 SUB = 16;
    const ImDrawVert* v[3] = {v0, v1, v2};
    s64 X[3], Y[3];
    for (int i = 0; i < 3; i++) { X[i] = std::llround(v[i]->pos.x * SUB); Y[i] = std::llround(v[i]->pos.y * SUB); }
    s64 area = (X[1] - X[0]) * (Y[2] - Y[0]) - (Y[1] - Y[0]) * (X[2] - X[0]);
    if (area == 0) return;
    if (area < 0) { std::swap(v[1], v[2]); std::swap(X[1], X[2]); std::swap(Y[1], Y[2]); area = -area; }
    const int minx = std::max(cx0, (int)std::floor((double)std::min({X[0], X[1], X[2]}) / SUB));
    const int maxx = std::min(cx1 - 1, (int)std::ceil((double)std::max({X[0], X[1], X[2]}) / SUB));
    const int miny = std::max(cy0, (int)std::floor((double)std::min({Y[0], Y[1], Y[2]}) / SUB));
    const int maxy = std::min(cy1 - 1, (int)std::ceil((double)std::max({Y[0], Y[1], Y[2]}) / SUB));
    if (minx > maxx || miny > maxy) return;
    // edge k runs from vertex k+1 to k+2 (the one opposite vertex k): E(p) = dx * (py - ya) - dy * (px - xa)
    s64 dx[3], dy[3], bias[3];
    for (int k = 0; k < 3; k++) {
        const int a = (k + 1) % 3, b = (k + 2) % 3;
        dx[k] = X[b] - X[a];
        dy[k] = Y[b] - Y[a];
        bias[k] = dy[k] > 0 || (dy[k] == 0 && dx[k] < 0) ? 0 : -1;
    }
    auto edge = [&](int k, s64 px, s64 py) {
        const int a = (k + 1) % 3;
        return dx[k] * (py - Y[a]) - dy[k] * (px - X[a]);
    };
    float c[3][4], uv[3][2];
    for (int i = 0; i < 3; i++) { unpack(v[i]->col, c[i]); uv[i][0] = v[i]->uv.x; uv[i][1] = v[i]->uv.y; }
    const bool flat_col = v[0]->col == v[1]->col && v[0]->col == v[2]->col;
    const bool flat_uv = uv[0][0] == uv[1][0] && uv[0][0] == uv[2][0] && uv[0][1] == uv[1][1] && uv[0][1] == uv[2][1];
    const bool textured = tex && tex->px;
    u32 fr = 0, fg = 0, fb = 0, fa = 0;   // the colour of a flat triangle, premultiplied
    if (flat_col && (flat_uv || !textured)) {
        float s[4] = {1, 1, 1, 1};
        if (textured) sample(*tex, uv[0][0], uv[0][1], s);
        const float a = c[0][3] * s[3];
        if (a <= 0.0f) return;
        fr = (u32)std::lround(c[0][0] * s[0] * a * 255);
        fg = (u32)std::lround(c[0][1] * s[1] * a * 255);
        fb = (u32)std::lround(c[0][2] * s[2] * a * 255);
        fa = (u32)std::lround(a * 255);
    }
    const bool flat = flat_col && (flat_uv || !textured);
    const float inv_area = 1.0f / (float)area;
    for (int y = miny; y <= maxy; y++) {
        const s64 py = y * SUB + SUB / 2, px = minx * SUB + SUB / 2;
        s64 e[3] = {edge(0, px, py), edge(1, px, py), edge(2, px, py)};
        u32* row = &t.px[(size_t)y * t.w];
        for (int x = minx; x <= maxx; x++, e[0] -= dy[0] * SUB, e[1] -= dy[1] * SUB, e[2] -= dy[2] * SUB) {
            if (((e[0] + bias[0]) | (e[1] + bias[1]) | (e[2] + bias[2])) < 0) continue;
            if (flat) { blend(row[x], fr, fg, fb, fa); continue; }
            const float l0 = e[0] * inv_area, l1 = e[1] * inv_area, l2 = 1.0f - l0 - l1;
            float col[4];
            for (int i = 0; i < 4; i++) col[i] = c[0][i] * l0 + c[1][i] * l1 + c[2][i] * l2;
            if (textured) {
                float s[4];
                sample(*tex, uv[0][0] * l0 + uv[1][0] * l1 + uv[2][0] * l2, uv[0][1] * l0 + uv[1][1] * l1 + uv[2][1] * l2, s);
                for (int i = 0; i < 4; i++) col[i] *= s[i];
            }
            const float a = std::clamp(col[3], 0.0f, 1.0f);
            if (a <= 0.0f) continue;
            blend(row[x], (u32)(std::clamp(col[0], 0.0f, 1.0f) * a * 255 + 0.5f), (u32)(std::clamp(col[1], 0.0f, 1.0f) * a * 255 + 0.5f),
                  (u32)(std::clamp(col[2], 0.0f, 1.0f) * a * 255 + 0.5f), (u32)(a * 255 + 0.5f));
        }
    }
}

void raster(Target& t, const ImDrawData* dd) {
    // Dirty-tile clearing (64x64 px tiles): avoids clearing all 14.7 MB at 2560x1440 when only small
    // overlays (e.g. Timing Tower / FPS) are drawn. Every rasterised triangle marks its overlapping tiles.
    constexpr int kTile = 64;
    static int s_tw = 0, s_th = 0, s_w = 0, s_h = 0;
    static std::vector<u8> s_dirty;
    const int tw = ((int)t.w + kTile - 1) / kTile;
    const int th = ((int)t.h + kTile - 1) / kTile;
    if ((int)t.w != s_w || (int)t.h != s_h || tw != s_tw || th != s_th) {
        std::fill(t.px.begin(), t.px.end(), 0u);
        s_w = (int)t.w;
        s_h = (int)t.h;
        s_tw = tw;
        s_th = th;
        s_dirty.assign((size_t)tw * th, 0);
    } else {
        for (int ty = 0; ty < th; ++ty) {
            const int y0 = ty * kTile;
            const int y1 = std::min((int)t.h, y0 + kTile);
            u8* drow = s_dirty.data() + (size_t)ty * tw;
            for (int tx = 0; tx < tw; ++tx) {
                if (!drow[tx]) continue;
                drow[tx] = 0;
                const int x0 = tx * kTile;
                const int x1 = std::min((int)t.w, x0 + kTile);
                const size_t nbytes = (size_t)(x1 - x0) * sizeof(u32);
                for (int y = y0; y < y1; ++y)
                    memset(&t.px[(size_t)y * t.w + x0], 0, nbytes);
            }
        }
    }
    for (const ImDrawList* dl : dd->CmdLists)
        for (const ImDrawCmd& cmd : dl->CmdBuffer) {
            if (cmd.UserCallback) continue;
            const int cx0 = std::max(0, (int)std::floor(cmd.ClipRect.x)), cy0 = std::max(0, (int)std::floor(cmd.ClipRect.y));
            const int cx1 = std::min((int)t.w, (int)std::ceil(cmd.ClipRect.z)), cy1 = std::min((int)t.h, (int)std::ceil(cmd.ClipRect.w));
            if (cx0 >= cx1 || cy0 >= cy1) continue;
            const SoftTex* tex = (const SoftTex*)(uintptr_t)cmd.GetTexID();
            const ImDrawIdx* idx = dl->IdxBuffer.Data + cmd.IdxOffset;
            const ImDrawVert* vtx = dl->VtxBuffer.Data + cmd.VtxOffset;
            for (u32 i = 0; i + 2 < cmd.ElemCount; i += 3) {
                const ImDrawVert* v0 = &vtx[idx[i]];
                const ImDrawVert* v1 = &vtx[idx[i + 1]];
                const ImDrawVert* v2 = &vtx[idx[i + 2]];
                const int bx0 = std::max(cx0, (int)std::floor(std::min({v0->pos.x, v1->pos.x, v2->pos.x})));
                const int bx1 = std::min(cx1 - 1, (int)std::ceil(std::max({v0->pos.x, v1->pos.x, v2->pos.x})));
                const int by0 = std::max(cy0, (int)std::floor(std::min({v0->pos.y, v1->pos.y, v2->pos.y})));
                const int by1 = std::min(cy1 - 1, (int)std::ceil(std::max({v0->pos.y, v1->pos.y, v2->pos.y})));
                if (bx0 <= bx1 && by0 <= by1) {
                    const int tx0 = bx0 / kTile, tx1 = bx1 / kTile;
                    const int ty0 = by0 / kTile, ty1 = by1 / kTile;
                    for (int ty = ty0; ty <= ty1; ++ty)
                        for (int tx = tx0; tx <= tx1; ++tx)
                            s_dirty[(size_t)ty * tw + tx] = 1;
                }
                raster_tri(t, v0, v1, v2, tex, cx0, cy0, cx1, cy1);
            }
        }
}

u64 hash_draw_data(const ImDrawData* dd) {   // FNV-1a over everything that is drawn
    u64 h = 1469598103934665603ull;
    auto mix = [&](const void* p, size_t n) {
        const u8* b = (const u8*)p;
        for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    };
    for (const ImDrawList* dl : dd->CmdLists) {
        mix(dl->VtxBuffer.Data, (size_t)dl->VtxBuffer.Size * sizeof(ImDrawVert));
        mix(dl->IdxBuffer.Data, (size_t)dl->IdxBuffer.Size * sizeof(ImDrawIdx));
        for (const ImDrawCmd& cmd : dl->CmdBuffer) {
            const ImTextureID id = cmd.GetTexID();
            mix(&cmd.ClipRect, sizeof(cmd.ClipRect));
            mix(&id, sizeof(id));
            mix(&cmd.ElemCount, sizeof(cmd.ElemCount));
            mix(&cmd.IdxOffset, sizeof(cmd.IdxOffset));
            mix(&cmd.VtxOffset, sizeof(cmd.VtxOffset));
        }
    }
    return h;
}

// ------------------------------------------------------------------ dialog state
struct Item {
    SaveEntry e;
    std::vector<u8> icon;   // decoded ICON0, RGBA8
    int iw = 0, ih = 0;
    SoftTex tex;
    std::string when, size;
};
enum class Kind { None, List, Message };
struct State {
    Kind kind = Kind::None;
    SaveMode mode = SaveMode::Load;
    std::vector<Item> items;
    int sel = 0, top = 0;   // focused item, first row shown
    bool asking = false;    // the overwrite / delete question is up
    int answer = 0;         // its focused button: 0 yes, 1 no
    std::string text;       // the message
    bool done = false;
    int result = -1;
    u64 serial = 0;
};
std::mutex g_m;
std::condition_variable g_cv;
State g_st;
u64 g_serial = 0;
std::atomic<bool> g_open{false};       // a dialog is up
std::atomic<bool> g_captured{false};   // the pad belongs to the dialog (until its buttons are released)
std::atomic<u64> g_last_frame{0};      // time_usec of the last presented frame

bool ui_enabled() {
    static const bool on = !(getenv("F1CE_SAVE_UI") && atoi(getenv("F1CE_SAVE_UI")) == 0);
    return on;
}
bool presenting(u64 within_us) {
    const u64 last = g_last_frame.load();
    return last && time_usec() - last < within_us;
}

void decode_icon(Item& it) {
    if (it.e.icon_png.empty()) return;
    SDL_Surface* s = SDL_LoadPNG_IO(SDL_IOFromConstMem(it.e.icon_png.data(), it.e.icon_png.size()), true);
    if (!s) return;
    if (SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32)) {
        it.iw = c->w;
        it.ih = c->h;
        it.icon.resize((size_t)c->w * c->h * 4);
        for (int y = 0; y < c->h; y++) memcpy(&it.icon[(size_t)y * c->w * 4], (const u8*)c->pixels + (size_t)y * c->pitch, (size_t)c->w * 4);
        SDL_DestroySurface(c);
    }
    SDL_DestroySurface(s);
    it.e.icon_png.clear();
}

std::string format_size(u64 b) {
    char s[32];
    if (b >= 1024 * 1024) snprintf(s, sizeof(s), "%.1f MB", b / (1024.0 * 1024.0));
    else snprintf(s, sizeof(s), "%llu KB", (unsigned long long)((b + 1023) / 1024));
    return s;
}
std::string format_time(s64 t) {
    if (!t) return "";
    const time_t tt = (time_t)t;
    struct tm lt;
#ifdef _WIN32
    localtime_s(&lt, &tt);
#else
    localtime_r(&tt, &lt);
#endif
    char s[32];
    strftime(s, sizeof(s), "%d/%m/%Y  %H:%M", &lt);
    return s;
}

// Opens the dialog and waits for its answer (UNAVAILABLE when nothing shows it)
int run(State st) {
    if (!ui_enabled()) return UNAVAILABLE;
    for (int i = 0; i < 30 && !presenting(2000000); i++) std::this_thread::sleep_for(std::chrono::milliseconds(100));
    if (!presenting(2000000)) { LOG_W("overlay: no frames are presented, the save dialog is skipped"); return UNAVAILABLE; }
    std::unique_lock lk(g_m);
    g_st = std::move(st);
    g_st.serial = ++g_serial;
    g_st.done = false;
    g_captured = true;
    g_open = true;
    LOG_I("overlay: dialog %llu open (input time %.1f s)", (unsigned long long)g_st.serial, host::input_time());
    while (!g_st.done) {
        g_cv.wait_for(lk, std::chrono::milliseconds(250));
        if (!g_st.done && !presenting(5000000)) {   // the game stopped presenting: the dialog cannot be seen
            LOG_W("overlay: frames stopped while the save dialog was open; it is skipped");
            g_st.kind = Kind::None;
            g_open = false;
            return UNAVAILABLE;
        }
    }
    return g_st.result;
}

void finish(int result) {   // (g_m held)
    LOG_I("overlay: dialog %llu answered %d", (unsigned long long)g_st.serial, result);
    g_st.result = result;
    g_st.done = true;
    g_st.kind = Kind::None;
    g_open = false;
    g_cv.notify_all();
}

// ------------------------------------------------------------------ input
struct Buttons { bool up = false, down = false, left = false, right = false, ok = false, back = false; };
Buttons read_buttons() {
    const host::PadState p = host::pad_state();
    Buttons b;
    b.up = (p.digital1 & 0x10) || p.ly < 0x40;
    b.down = (p.digital1 & 0x40) || p.ly > 0xC0;
    b.left = (p.digital1 & 0x80) || p.lx < 0x40;
    b.right = (p.digital1 & 0x20) || p.lx > 0xC0;
    b.ok = (p.digital2 & 0x40) || (p.digital1 & 0x08);   // cross, start (Enter)
    b.back = (p.digital2 & 0x20) != 0;                  // circle
    const host::WheelInput w = host::wheel_input();
    if (w.connected) {
        b.up |= (w.buttons & host::WBTN_UP) != 0;
        b.down |= (w.buttons & host::WBTN_DOWN) != 0;
        b.left |= (w.buttons & host::WBTN_LEFT) != 0;
        b.right |= (w.buttons & host::WBTN_RIGHT) != 0;
        b.ok |= (w.buttons & (host::WBTN_CROSS | host::WBTN_START)) != 0;
        b.back |= (w.buttons & host::WBTN_CIRCLE) != 0;
    }
    return b;
}

// presses of this frame: new presses, and held directions repeating
Buttons pressed(u64 serial) {
    static u64 seen = 0;
    static Buttons prev;
    static u64 held_since[4] = {}, last_rep[4] = {};
    const Buttons b = read_buttons();
    Buttons out;
    if (serial != seen) {   // a new dialog: what is already held (the press that opened it) does not count
        seen = serial;
        prev = b;
        return out;
    }
    const u64 now = time_usec();
    const bool cur[4] = {b.up, b.down, b.left, b.right}, was[4] = {prev.up, prev.down, prev.left, prev.right};
    bool fire[4] = {};
    for (int i = 0; i < 4; i++) {
        if (cur[i] && !was[i]) { fire[i] = true; held_since[i] = last_rep[i] = now; }
        else if (cur[i] && now - held_since[i] > 400000 && now - last_rep[i] > 90000) { fire[i] = true; last_rep[i] = now; }
    }
    out.up = fire[0]; out.down = fire[1]; out.left = fire[2]; out.right = fire[3];
    out.ok = b.ok && !prev.ok;
    out.back = b.back && !prev.back;
    prev = b;
    return out;
}

int visible_rows = 4;   // of the last layout

void update(const Buttons& b) {   // (g_m held)
    State& s = g_st;
    if (b.up || b.down || b.left || b.right || b.ok || b.back)
        LOG_I("overlay: input%s%s%s%s%s%s at %.1f s", b.up ? " up" : "", b.down ? " down" : "", b.left ? " left" : "",
              b.right ? " right" : "", b.ok ? " ok" : "", b.back ? " back" : "", host::input_time());
    if (s.kind == Kind::Message) {
        if (b.ok || b.back) finish(0);
        return;
    }
    const int n = (int)s.items.size();
    if (s.asking) {
        if (b.left || b.right || b.up || b.down) s.answer ^= 1;
        if (b.back) s.asking = false;
        else if (b.ok) {
            if (s.answer == 0) finish(s.sel);
            else s.asking = false;
        }
        return;
    }
    if (b.up) s.sel = std::max(0, s.sel - 1);
    if (b.down) s.sel = std::min(n - 1, s.sel + 1);
    if (b.left) s.sel = std::max(0, s.sel - visible_rows);
    if (b.right) s.sel = std::min(n - 1, s.sel + visible_rows);
    if (b.back) { finish(-1); return; }
    if (b.ok && n) {
        const Item& it = s.items[s.sel];
        if (s.mode == SaveMode::Delete || (s.mode == SaveMode::Save && !it.e.is_new)) {
            s.asking = true;
            s.answer = s.mode == SaveMode::Delete ? 1 : 0;   // (deleting defaults to "No")
        } else {
            finish(s.sel);
        }
    }
}

// ------------------------------------------------------------------ drawing
struct Fonts { ImFont *black = nullptr, *semi = nullptr, *medium = nullptr; } F;
const ImU32 INK = IM_COL32(27, 27, 27, 255), GREY = IM_COL32(120, 120, 120, 255), RED = IM_COL32(211, 47, 47, 255),
            CARBON = IM_COL32(22, 22, 22, 255), WHITE = IM_COL32(255, 255, 255, 255);

float text_w(ImFont* f, float size, const char* s) { return f->CalcTextSizeA(size, FLT_MAX, 0, s).x; }
void text(ImDrawList* dl, ImFont* f, float size, ImVec2 p, ImU32 c, const std::string& s, float wrap = 0) {
    dl->AddText(f, size, p, c, s.c_str(), s.c_str() + s.size(), wrap);
}

// the pad symbol in a dark disc: 'x' cross, 'o' circle
void button_icon(ImDrawList* dl, ImVec2 c, float r, char sym) {
    dl->AddCircleFilled(c, r, CARBON, 32);
    if (sym == 'x') {
        const float d = r * 0.42f, th = std::max(1.5f, r * 0.2f);
        const ImU32 col = IM_COL32(124, 178, 232, 255);
        dl->AddLine(ImVec2(c.x - d, c.y - d), ImVec2(c.x + d, c.y + d), col, th);
        dl->AddLine(ImVec2(c.x - d, c.y + d), ImVec2(c.x + d, c.y - d), col, th);
    } else {
        dl->AddCircle(c, r * 0.48f, IM_COL32(255, 102, 102, 255), 32, std::max(1.5f, r * 0.18f));
    }
}
// hints right-aligned at (right, cy): returns the left end
float hints(ImDrawList* dl, float right, float cy, float S, std::initializer_list<std::pair<char, const char*>> items) {
    float x = right;
    for (auto it = std::rbegin(items); it != std::rend(items); ++it) {
        const float tw = text_w(F.semi, 17 * S, it->second);
        x -= tw;
        text(dl, F.semi, 17 * S, ImVec2(x, cy - 11 * S), INK, it->second);
        x -= 20 * S;
        button_icon(dl, ImVec2(x, cy), 12 * S, it->first);
        x -= 32 * S;
    }
    return x;
}

void draw_icon(ImDrawList* dl, Item& it, ImVec2 p, ImVec2 size) {
    if (!it.icon.empty()) {
        it.tex = {it.iw, it.ih, it.icon.data()};
        // the icon's aspect kept (ICON0 is 320x176), centred in the box
        const float a = (float)it.iw / it.ih, ba = size.x / size.y;
        ImVec2 s = a > ba ? ImVec2(size.x, size.x / a) : ImVec2(size.y * a, size.y);
        ImVec2 q(p.x + (size.x - s.x) / 2, p.y + (size.y - s.y) / 2);
        dl->AddImage((ImTextureID)(uintptr_t)&it.tex, q, ImVec2(q.x + s.x, q.y + s.y));
        return;
    }
    dl->AddRectFilled(p, ImVec2(p.x + size.x, p.y + size.y), IM_COL32(205, 205, 205, 255));
    if (it.e.is_new) {   // a plus sign
        const ImVec2 c(p.x + size.x / 2, p.y + size.y / 2);
        const float d = size.y * 0.22f, th = size.y * 0.07f;
        dl->AddRectFilled(ImVec2(c.x - d, c.y - th), ImVec2(c.x + d, c.y + th), WHITE);
        dl->AddRectFilled(ImVec2(c.x - th, c.y - d), ImVec2(c.x + th, c.y + d), WHITE);
    }
}

// a box over the list with a question (yes/no) or a message (OK)
void draw_box(ImDrawList* dl, float W, float H, float S, const std::string& msg, Item* it, bool yes_no, int answer) {
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 110));
    const float bw = std::min(W - 48 * S, 640 * S), bh = it ? 300 * S : 210 * S;
    const ImVec2 a((W - bw) / 2, (H - bh) / 2), b(a.x + bw, a.y + bh);
    dl->AddRectFilled(ImVec2(a.x + 6 * S, a.y + 8 * S), ImVec2(b.x + 6 * S, b.y + 8 * S), IM_COL32(0, 0, 0, 70));
    dl->AddRectFilled(a, b, WHITE);
    dl->AddRectFilled(a, ImVec2(b.x, a.y + 6 * S), RED);
    float y = a.y + 30 * S;
    text(dl, F.semi, 23 * S, ImVec2(a.x + 32 * S, y), INK, msg, bw - 64 * S);
    y += 50 * S;
    if (it) {
        draw_icon(dl, *it, ImVec2(a.x + 32 * S, y), ImVec2(160 * S, 88 * S));
        dl->PushClipRect(ImVec2(a.x, y), ImVec2(b.x - 24 * S, y + 90 * S), true);
        text(dl, F.semi, 20 * S, ImVec2(a.x + 212 * S, y + 6 * S), INK, it->e.title);
        text(dl, F.medium, 16 * S, ImVec2(a.x + 212 * S, y + 36 * S), GREY, it->e.subtitle);
        text(dl, F.medium, 14 * S, ImVec2(a.x + 212 * S, y + 60 * S), GREY, it->when);
        dl->PopClipRect();
    }
    const float btn_w = 150 * S, btn_h = 46 * S, by = b.y - btn_h - 26 * S;
    auto button = [&](float x, const char* label, bool focus) {
        dl->AddRectFilled(ImVec2(x, by), ImVec2(x + btn_w, by + btn_h), focus ? CARBON : IM_COL32(236, 236, 236, 255));
        if (focus) dl->AddRectFilled(ImVec2(x, by + btn_h - 4 * S), ImVec2(x + btn_w, by + btn_h), RED);
        const float tw = text_w(F.semi, 19 * S, label);
        text(dl, F.semi, 19 * S, ImVec2(x + (btn_w - tw) / 2, by + 11 * S), focus ? WHITE : INK, label);
    };
    if (yes_no) {
        button(a.x + bw / 2 - btn_w - 10 * S, "Yes", answer == 0);
        button(a.x + bw / 2 + 10 * S, "No", answer == 1);
    } else {
        button(a.x + (bw - btn_w) / 2, "OK", true);
    }
}

void draw(ImDrawList* dl, float W, float H) {
    State& s = g_st;
    const float S = std::min(W / 1280.0f, H / 720.0f);
    dl->AddRectFilled(ImVec2(0, 0), ImVec2(W, H), IM_COL32(0, 0, 0, 150));
    if (s.kind == Kind::Message) {
        draw_box(dl, W, H, S, s.text, nullptr, false, 0);
        return;
    }
    const float pw = std::min(W - 48 * S, 1000 * S), ph = std::min(H - 48 * S, 620 * S);
    const ImVec2 a((W - pw) / 2, (H - ph) / 2), b(a.x + pw, a.y + ph);
    dl->AddRectFilled(ImVec2(a.x + 8 * S, a.y + 10 * S), ImVec2(b.x + 8 * S, b.y + 10 * S), IM_COL32(0, 0, 0, 80));
    dl->AddRectFilled(a, b, WHITE);
    // header
    const float hh = 70 * S;
    dl->AddRectFilled(a, ImVec2(b.x, a.y + hh), CARBON);
    dl->AddRectFilled(ImVec2(a.x, a.y + hh), ImVec2(b.x, a.y + hh + 5 * S), RED);
    const char* title = s.mode == SaveMode::Save ? "SAVE" : s.mode == SaveMode::Load ? "LOAD" : "DELETE";
    const char* sub = s.mode == SaveMode::Save ? "Select the data to save to" : s.mode == SaveMode::Load ? "Select the data to load"
                                                                                                        : "Select the data to delete";
    text(dl, F.black, 34 * S, ImVec2(a.x + 30 * S, a.y + 14 * S), WHITE, title);
    const float tw = text_w(F.black, 34 * S, title);
    text(dl, F.semi, 18 * S, ImVec2(a.x + 30 * S + tw + 22 * S, a.y + 26 * S), IM_COL32(189, 189, 189, 255), sub);
    // list
    const int n = (int)s.items.size();
    const float row_h = 114 * S, lx0 = a.x + 16 * S, lx1 = b.x - 16 * S, ly0 = a.y + hh + 5 * S + 14 * S, ly1 = b.y - 64 * S;
    visible_rows = std::max(1, (int)((ly1 - ly0) / row_h));
    if (s.sel < s.top) s.top = s.sel;
    if (s.sel >= s.top + visible_rows) s.top = s.sel - visible_rows + 1;
    s.top = std::clamp(s.top, 0, std::max(0, n - visible_rows));
    dl->PushClipRect(ImVec2(lx0, ly0), ImVec2(lx1, ly1), true);
    for (int i = s.top; i < n && i < s.top + visible_rows + 1; i++) {
        Item& it = s.items[i];
        const float y = ly0 + (i - s.top) * row_h;
        const bool sel = i == s.sel;
        const ImVec2 r0(lx0, y), r1(lx1 - (n > visible_rows ? 12 * S : 0), y + row_h - 4 * S);
        dl->AddRectFilled(r0, r1, sel ? CARBON : i % 2 ? IM_COL32(238, 238, 238, 255) : IM_COL32(247, 247, 247, 255));
        if (sel) dl->AddRectFilled(r0, ImVec2(r0.x + 6 * S, r1.y), RED);
        draw_icon(dl, it, ImVec2(r0.x + 18 * S, y + 11 * S), ImVec2(160 * S, 88 * S));
        const float tx = r0.x + 196 * S, info_w = 190 * S;
        const ImU32 main = sel ? WHITE : INK, dim = sel ? IM_COL32(190, 190, 190, 255) : GREY;
        if (!it.e.is_new) {
            const float wx = r1.x - 18 * S;
            text(dl, F.medium, 15 * S, ImVec2(wx - text_w(F.medium, 15 * S, it.when.c_str()), y + 12 * S), dim, it.when);
            text(dl, F.medium, 15 * S, ImVec2(wx - text_w(F.medium, 15 * S, it.size.c_str()), y + 34 * S), dim, it.size);
        }
        dl->PushClipRect(ImVec2(tx, y), ImVec2(it.e.is_new ? r1.x - 18 * S : r1.x - info_w, r1.y), true);
        text(dl, F.semi, 21 * S, ImVec2(tx, y + 6 * S), main, it.e.title);
        text(dl, F.medium, 16 * S, ImVec2(tx, y + 33 * S), main, it.e.subtitle);
        text(dl, F.medium, 13 * S, ImVec2(tx, y + 56 * S), dim, it.e.detail, r1.x - 18 * S - tx);
        dl->PopClipRect();
    }
    dl->PopClipRect();
    if (n > visible_rows) {   // scroll bar
        const float sx = lx1 - 6 * S, track = ly1 - ly0;
        dl->AddRectFilled(ImVec2(sx, ly0), ImVec2(lx1, ly1), IM_COL32(230, 230, 230, 255));
        const float t0 = ly0 + track * s.top / n, t1 = ly0 + track * std::min(n, s.top + visible_rows) / n;
        dl->AddRectFilled(ImVec2(sx, t0), ImVec2(lx1, t1), IM_COL32(120, 120, 120, 255));
    }
    // footer
    const float fy = b.y - 32 * S;
    if (n) {
        char cnt[32];
        snprintf(cnt, sizeof(cnt), "%d / %d", s.sel + 1, n);
        text(dl, F.medium, 16 * S, ImVec2(a.x + 30 * S, fy - 10 * S), GREY, cnt);
    }
    hints(dl, b.x - 30 * S, fy, S, {{'x', "Select"}, {'o', "Back"}});
    if (s.asking && n) {
        const char* q = s.mode == SaveMode::Delete ? "Delete this data?" : "Do you want to overwrite the saved data?";
        draw_box(dl, W, H, S, q, &s.items[s.sel], true, s.answer);
    }
}

// ------------------------------------------------------------------ replay director bar
ReplayBar g_bar;   // (g_m)
std::atomic<bool> g_bar_active{false};
std::atomic<u64> g_bar_at{0};   // last set_replay_bar: the director updates the bar every frame of a replay
ReplayBarInput g_bar_input;   // (g_m) clicks not yet taken
struct BarMouse {
    float x = -1, y = -1;      // pixels, -1 outside the window
    bool down = false;         // left button
    bool drag = false;         // pressed on the timeline: the knob follows the mouse, released = seek
    bool press_play = false;   // pressed on the play / pause symbol
} g_bm;   // (g_m)

std::string clock_text(float s) {
    const int t = (int)(s * 10 + 0.5f);
    char b[24];
    snprintf(b, sizeof b, "%d:%02d.%d", t / 600, t / 10 % 60, t % 10);
    return b;
}

// two rows of cells at the bottom of the central 16:9 rect, in the style of the game's own TV captions (the "Replay" and
// "TV MODE" boxes, the driver's name box):
//   [play][speed] [====timeline====] [time code] [car    ]
//   [button hints                             ] [camera ]
struct BarLayout {
    float S, l, r, y0, y1;   // the whole bar
    float r1, r2, r3;        // row 1 from y0 to r1, row 2 from r2 to r3 (= y1)
    float pl, pr;            // play / pause cell from l to pl, speed cell from pl to pr
    float ul, ur;         // timeline trough
    float tl, tr, ty;        // timeline ends and height
    float cl, cr;            // time code cell
    float dl;                // car / camera cells from dl to r
};
BarLayout bar_layout(float W, float H) {
    BarLayout L;
    L.S = std::min(W / 1280.0f, H / 720.0f);
    const float S = L.S, cw = 1280 * S, x0 = (W - cw) / 2;
    auto px = [](float v) { return std::floor(v + 0.5f); };   // (cell edges on whole pixels: crisp bevels)
    // (below the game's own replay captions: the driver's name box ends at y 630 of 720)
    L.y0 = px(H - (H - 720 * S) / 2 - 76 * S);
    L.r1 = px(L.y0 + 28 * S);
    L.r2 = px(L.r1 + 4 * S);
    L.r3 = L.y1 = px(L.r2 + 22 * S);
    L.l = px(x0 + 40 * S);
    L.r = px(x0 + cw - 40 * S);
    L.pl = px(L.l + 38 * S);
    L.pr = px(L.pl + 92 * S);
    L.dl = px(L.r - 200 * S);
    // (a fixed width for the time code, so the timeline does not move with its digits)
    L.cr = px(L.dl - 6 * S);
    L.cl = px(L.cr - text_w(F.medium, 16 * S, "88:88.8 / 88:88.8") - 28 * S);
    L.ul = px(L.pr + 6 * S);
    L.ur = px(L.cl - 6 * S);
    L.tl = px(L.ul + 16 * S);
    L.tr = px(L.ur - 16 * S);
    L.ty = (L.y0 + L.r1) / 2;
    return L;
}
bool on_timeline(const BarLayout& L, float x, float y) {
    return x >= L.tl - 10 * L.S && x <= L.tr + 10 * L.S && std::fabs(y - L.ty) <= 14 * L.S;
}
bool on_play(const BarLayout& L, float x, float y) { return x >= L.l && x <= L.pl && y >= L.y0 && y <= L.r1; }
bool on_bar(const BarLayout& L, float x, float y) { return x >= L.l && x <= L.r && y >= L.y0 && y <= L.y1; }

// the mouse of this frame (g_m held): presses and releases on the bar become g_bar_input
void bar_mouse(float W, float H) {
    const host::MouseState m = host::mouse_state();
    const BarLayout L = bar_layout(W, H);
    const bool down = (m.buttons & 1) != 0, in = m.x >= 0;
    const float x = m.x * W, y = m.y * H;
    if (down && !g_bm.down && in && g_bar.active) {   // press
        if (on_timeline(L, x, y)) g_bm.drag = true;
        else if (on_play(L, x, y)) g_bm.press_play = true;
        LOG_I("overlay: replay bar press at %.0f, %.0f of %.0fx%.0f (%s)", x, y, W, H,
              g_bm.drag ? "timeline" : g_bm.press_play ? "play / pause" : "elsewhere");
    }
    if (!down && g_bm.down) {   // release
        if (g_bm.drag && in) g_bar_input.seek = std::clamp((x - L.tl) / (L.tr - L.tl), 0.0f, 1.0f);
        if (g_bm.press_play && in && on_play(L, x, y)) g_bar_input.toggle_pause = true;
        g_bm.drag = g_bm.press_play = false;
    }
    if (!in) g_bm.drag = g_bm.press_play = false;
    g_bm.down = down;
    g_bm.x = in ? x : -1;
    g_bm.y = in ? y : -1;
}

// shown for the pad (a director button lately), while the mouse moves over the window or rests on the bar, while dragging
bool bar_visible(float W, float H) {
    if (!g_bar.active) return false;
    if (g_bar.shown || g_bm.drag) return true;
    const host::MouseState m = host::mouse_state();
    if (m.x < 0) return false;
    if (time_usec() - m.moved_at < 3000000) return true;
    return on_bar(bar_layout(W, H), m.x * W, m.y * H);
}

// the game's caption cells (colours read from its "Replay" / "TV MODE" boxes and the driver's name box): flat, square,
// a light bevel on top of the dark ones, a grey shadow under the light ones
void band(ImDrawList* dl, float x0, float x1, float y0, float y1, ImU32 c) { dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), c); }
void cell_dark(ImDrawList* dl, float x0, float y0, float x1, float y1, float S) {
    const float e = std::max(1.0f, std::floor(S + 0.5f));
    band(dl, x0, x1, y0, y1, IM_COL32(38, 38, 38, 240));
    band(dl, x0, x1, y0, y0 + e, IM_COL32(143, 143, 143, 240));
    band(dl, x0, x1, y0 + e, y0 + 2 * e, IM_COL32(95, 95, 95, 240));
    band(dl, x0, x1, y1 - e, y1, IM_COL32(26, 24, 25, 240));
}
void cell_light(ImDrawList* dl, float x0, float y0, float x1, float y1, float S) {
    const float e = std::max(1.0f, std::floor(S + 0.5f));
    dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y1 - 2 * e), IM_COL32(250, 250, 250, 245), IM_COL32(250, 250, 250, 245),
                                IM_COL32(242, 242, 242, 245), IM_COL32(242, 242, 242, 245));
    band(dl, x0, x1, y1 - 2 * e, y1 - e, IM_COL32(214, 214, 214, 245));
    band(dl, x0, x1, y1 - e, y1, IM_COL32(99, 97, 97, 245));
}
void cell_slate(ImDrawList* dl, float x0, float y0, float x1, float y1, float S) {
    const float e = std::max(1.0f, std::floor(S + 0.5f));
    band(dl, x0, x1, y0, y1, IM_COL32(79, 80, 110, 240));
    band(dl, x0, x1, y0, y0 + e, IM_COL32(148, 149, 167, 240));
    band(dl, x0, x1, y1 - e, y1, IM_COL32(49, 46, 56, 240));
}
// caption text: the game's lettering is heavier than Exo 2 Medium, so it is drawn twice a fraction of a pixel apart
void cap_text(ImDrawList* dl, float sz, float x, float cy, ImU32 c, const std::string& s, float S) {
    const float y = std::floor(cy - sz * 0.62f + 0.5f);
    text(dl, F.medium, sz, ImVec2(x, y), c, s);
    text(dl, F.medium, sz, ImVec2(x + 0.6f * S, y), c, s);
}
float cap_w(float sz, const std::string& s, float S) { return text_w(F.medium, sz, s.c_str()) + 0.6f * S; }

// the timeline like the 2006 YouTube player's: a thin glossy track, red where played, and a round metal knob
void yt_track(ImDrawList* dl, float x0, float x1, float y0, float h, bool red) {
    if (x1 <= x0) return;
    // rows of the original's 7-pixel track (border, highlight, body, lower body) and the light line under it
    static const ImU32 kRed[4] = {IM_COL32(179, 64, 64, 255), IM_COL32(255, 201, 201, 255), IM_COL32(255, 51, 51, 255),
                                  IM_COL32(229, 38, 38, 255)};
    static const ImU32 kGrey[4] = {IM_COL32(92, 92, 92, 255), IM_COL32(196, 196, 196, 255), IM_COL32(128, 128, 128, 255),
                                   IM_COL32(110, 110, 110, 255)};
    const ImU32* k = red ? kRed : kGrey;
    const float u = h / 7;
    band(dl, x0, x1, y0, y0 + u, k[0]);
    dl->AddRectFilledMultiColor(ImVec2(x0, y0 + u), ImVec2(x1, y0 + 3 * u), k[1], k[1], k[2], k[2]);
    band(dl, x0, x1, y0 + 3 * u, y0 + 6 * u, k[2]);
    band(dl, x0, x1, y0 + 6 * u, y0 + h, k[3]);
    band(dl, x0, x1, y0 + h, y0 + h + u, red ? IM_COL32(213, 175, 175, 255) : IM_COL32(236, 236, 236, 200));
}
void yt_knob(ImDrawList* dl, ImVec2 c, float R, float S) {
    dl->AddCircleFilled(c, R, IM_COL32(84, 84, 84, 255), 32);                                       // dark outer edge
    dl->AddCircleFilled(ImVec2(c.x, c.y - 0.8f * S), R - 1.0f * S, IM_COL32(252, 252, 252, 255), 32);  // lit top rim
    dl->AddCircleFilled(ImVec2(c.x, c.y + 0.5f * S), R - 1.8f * S, IM_COL32(178, 178, 178, 255), 32);  // lower rim
    dl->AddCircleFilled(ImVec2(c.x, c.y - 0.3f * S), R - 2.8f * S, IM_COL32(112, 112, 112, 255), 32);  // face
    dl->AddCircleFilled(ImVec2(c.x, c.y + 0.6f * S), R * 0.42f, IM_COL32(51, 51, 51, 255), 24);        // centre
}

void draw_bar(ImDrawList* dl, float W, float H) {
    const ReplayBar& b = g_bar;
    const BarLayout L = bar_layout(W, H);
    const float S = L.S, tl = L.tl, tr = L.tr, ty = L.ty, r = L.r;
    const ImU32 INKC = IM_COL32(26, 26, 26, 255), YT_RED = IM_COL32(255, 51, 51, 255);
    // play / pause (red under the mouse) and speed: a dark + light pair like the game's TV MODE box
    cell_dark(dl, L.l, L.y0, L.pl, L.r1, S);
    const float sx = (L.l + L.pl) / 2, sy = ty, ss = 8 * S;
    const ImU32 sym = g_bm.x >= 0 && on_play(L, g_bm.x, g_bm.y) ? YT_RED : WHITE;
    if (b.paused) {
        dl->AddRectFilled(ImVec2(sx - ss * 0.8f, sy - ss), ImVec2(sx - ss * 0.25f, sy + ss), sym);
        dl->AddRectFilled(ImVec2(sx + ss * 0.25f, sy - ss), ImVec2(sx + ss * 0.8f, sy + ss), sym);
    } else {
        dl->AddTriangleFilled(ImVec2(sx - ss * 0.6f, sy - ss), ImVec2(sx + ss, sy), ImVec2(sx - ss * 0.6f, sy + ss), sym);
    }
    cell_light(dl, L.pl, L.y0, L.pr, L.r1, S);
    cap_text(dl, 17 * S, (L.pl + L.pr - cap_w(17 * S, b.speed, S)) / 2, ty, INKC, b.speed, S);
    // timeline in a grey trough (the old player's control strip); while dragging, the knob and the time code follow the mouse
    dl->AddRectFilledMultiColor(ImVec2(L.ul, L.y0), ImVec2(L.ur, L.r1), IM_COL32(227, 227, 227, 240), IM_COL32(227, 227, 227, 240),
                                IM_COL32(173, 173, 173, 240), IM_COL32(173, 173, 173, 240));
    band(dl, L.ul, L.ur, L.r1 - std::max(1.0f, std::floor(S + 0.5f)), L.r1, IM_COL32(99, 97, 97, 245));
    float f = b.length > 0 ? std::clamp(b.pos / b.length, 0.0f, 1.0f) : 0;
    if (g_bm.drag && g_bm.x >= 0) f = std::clamp((g_bm.x - tl) / (tr - tl), 0.0f, 1.0f);
    const std::string tc = clock_text(g_bm.drag ? f * b.length : b.pos) + " / " + clock_text(b.length);
    const float px = std::floor(tl + (tr - tl) * f);   // (whole pixels: the image is rasterised again only when it changes)
    const float th = std::max(5.0f, std::floor(7 * S + 0.5f)), t0 = std::floor(ty - th / 2);
    yt_track(dl, px, tr, t0, th, false);
    yt_track(dl, tl, px, t0, th, true);
    // the time under the mouse, above the bar
    if (!g_bm.drag && g_bm.x >= 0 && on_timeline(L, g_bm.x, g_bm.y) && b.length > 0) {
        const float hx = std::floor(std::clamp(g_bm.x, tl, tr));
        const std::string ht = clock_text((hx - tl) / (tr - tl) * b.length);
        const float hw = cap_w(15 * S, ht, S);
        band(dl, hx, hx + std::max(1.0f, std::floor(S)), t0 - 3 * S, t0 + th + 3 * S, IM_COL32(26, 26, 26, 200));
        const float bx0 = std::floor(hx - hw / 2 - 8 * S), bx1 = std::floor(hx + hw / 2 + 8 * S);
        const float by0 = std::floor(L.y0 - 30 * S), by1 = std::floor(L.y0 - 6 * S);
        cell_dark(dl, bx0, by0, bx1, by1, S);
        cap_text(dl, 15 * S, bx0 + 8 * S, (by0 + by1) / 2, WHITE, ht, S);
    }
    yt_knob(dl, ImVec2(px, ty), (g_bm.drag ? 10.0f : 8.5f) * S, S);
    // time code
    cell_dark(dl, L.cl, L.y0, L.cr, L.r1, S);
    cap_text(dl, 16 * S, (L.cl + L.cr - cap_w(16 * S, tc, S)) / 2, ty, WHITE, tc, S);
    // car watched over the camera: the game's driver name box (light name over the slate team cell)
    cell_light(dl, L.dl, L.y0, r, L.r1, S);
    cell_slate(dl, L.dl, L.r2, r, L.r3, S);
    dl->PushClipRect(ImVec2(L.dl, L.y0), ImVec2(r - 6 * S, L.y1), true);
    cap_text(dl, 17 * S, L.dl + 12 * S, ty, INKC, b.driver, S);
    cap_text(dl, 14 * S, L.dl + 12 * S, (L.r2 + L.r3) / 2, WHITE, b.camera, S);
    dl->PopClipRect();
    // button hints: keys white, what they do grey
    cell_dark(dl, L.l, L.r2, L.cr, L.r3, S);
    static const std::pair<const char*, const char*> kHints[] = {
        {"SQUARE", "play / pause"}, {"L2 / R2", "speed"},       {"L1 / R1", "car"},     {"CIRCLE", "cameras"},
        {"TRIANGLE", "replay camera"}, {"SELECT", "TV mode"}, {"L3", "photo mode"}, {"MOUSE", "timeline"}};
    const float hs = 13 * S, hy = (L.r2 + L.r3) / 2;
    dl->PushClipRect(ImVec2(L.l, L.r2), ImVec2(L.cr - 6 * S, L.r3), true);
    float hx = L.l + 12 * S;
    for (const auto& [key, what] : kHints) {
        cap_text(dl, hs, hx, hy, WHITE, key, S);
        hx += cap_w(hs, key, S) + 6 * S;
        text(dl, F.medium, hs, ImVec2(hx, std::floor(hy - hs * 0.62f + 0.5f)), IM_COL32(176, 176, 176, 255), what);
        hx += text_w(F.medium, hs, what) + 18 * S;
    }
    dl->PopClipRect();
}

// ------------------------------------------------------------------ Photo Mode panel
PhotoPanel g_photo;                // (g_m)
std::atomic<bool> g_photo_on{false};
PhotoPanelInput g_photo_input;     // (g_m) clicks not yet taken
struct PhotoMouse {
    float x = -1, y = -1;
    bool down = false;
    int drag = -1;                 // the slider's row
} g_pm;   // (g_m)

// a column at the right edge: title, tabs, rows; the controls and the exposure's progress below them
struct PhotoLayout {
    float S, x0, x1, y0;
    float tabs0, tabs1;            // the tab cells
    float row0, rowh;              // first row, pitch
    float vx, sx0, sx1;            // the values' cell; the sliders in it
    float foot;                    // below the rows
    float tab_x(int i, int n) const { return std::floor(x0 + (x1 - x0) * i / n + 0.5f); }
    float row_y(int i) const { return row0 + rowh * i; }
};
PhotoLayout photo_layout(float W, float H) {
    PhotoLayout L;
    L.S = std::min(W / 1280.0f, H / 720.0f);
    const float S = L.S;
    auto px = [](float v) { return std::floor(v + 0.5f); };
    L.x1 = px((W + 1280 * S) / 2 - 28 * S);
    L.x0 = px(L.x1 - 372 * S);
    L.y0 = px((H - 720 * S) / 2 + 96 * S);
    L.tabs0 = px(L.y0 + 32 * S);
    L.tabs1 = px(L.tabs0 + 24 * S);
    L.row0 = px(L.tabs1 + 6 * S);
    L.rowh = px(29 * S);
    L.vx = px(L.x0 + 158 * S);
    L.sx0 = px(L.vx + 12 * S);
    L.sx1 = px(L.x1 - 12 * S);
    L.foot = L.row0 + L.rowh * (float)std::max<size_t>(g_photo.rows.size(), 7) + px(4 * S);
    return L;
}

void photo_mouse(float W, float H) {   // (g_m held)
    const host::MouseState m = host::mouse_state();
    const PhotoLayout L = photo_layout(W, H);
    const bool in = m.x >= 0, down = in && (m.buttons & 1);
    const float x = m.x * W, y = m.y * H;
    const int n = (int)g_photo.rows.size(), tabs = (int)g_photo.tabs.size();
    const bool over = g_photo.shown && in && x >= L.x0 && x <= L.x1 && y >= L.y0 && y <= L.foot + 120 * L.S;
    auto slide = [&](int row) {
        g_photo_input.row = row;
        g_photo_input.frac = std::clamp((x - L.sx0) / (L.sx1 - L.sx0), 0.0f, 1.0f);
    };
    if (down && !g_pm.down && over) {
        if (y >= L.tabs0 && y < L.tabs1) g_photo_input.tab = std::clamp((int)((x - L.x0) * tabs / (L.x1 - L.x0)), 0, tabs - 1);
        const int row = y >= L.row0 ? (int)((y - L.row0) / L.rowh) : -1;
        if (row >= 0 && row < n) {
            const PhotoPanel::Row& r = g_photo.rows[row];
            if (r.frac >= 0 && x >= L.vx) { g_pm.drag = row; slide(row); }
            else {
                g_photo_input.row = row;
                if (r.action || x >= L.vx) g_photo_input.dir = r.action || x > (L.vx + L.x1) / 2 ? 1 : -1;
            }
        }
    } else if (down && g_pm.drag >= 0 && g_pm.drag < n && (x != g_pm.x)) {
        slide(g_pm.drag);
    }
    if (!down) g_pm.drag = -1;
    g_photo_input.over = over || g_pm.drag >= 0;
    g_pm.down = down;
    g_pm.x = x;
    g_pm.y = y;
}

void draw_photo(ImDrawList* dl, float W, float H) {
    const PhotoPanel& p = g_photo;
    if (!p.shown) return;
    const PhotoLayout L = photo_layout(W, H);
    const float S = L.S;
    auto px = [](float v) { return std::floor(v + 0.5f); };
    const ImU32 INKC = IM_COL32(26, 26, 26, 255), SOFT = IM_COL32(176, 176, 176, 255), HOT = IM_COL32(255, 51, 51, 255);
    // title, with what the picture is doing
    cell_light(dl, L.x0, L.y0, L.x1, px(L.y0 + 28 * S), S);
    band(dl, L.x0, L.x0 + px(5 * S), L.y0, px(L.y0 + 28 * S), IM_COL32(211, 47, 47, 255));
    cap_text(dl, 19 * S, L.x0 + 16 * S, L.y0 + 14 * S, INKC, "PHOTO MODE", S);
    const std::string state = p.capturing ? "TAKING THE PHOTO" : p.progress >= 1 ? "READY" : p.progress > 0 ? "EXPOSING" : "LIVE VIEW";
    cap_text(dl, 14 * S, L.x1 - 12 * S - cap_w(14 * S, state, S), L.y0 + 14 * S, p.progress >= 1 || p.capturing ? IM_COL32(211, 47, 47, 255) : IM_COL32(110, 110, 110, 255), state, S);
    // tabs
    const int nt = (int)p.tabs.size();
    for (int i = 0; i < nt; i++) {
        const float a = L.tab_x(i, nt), b = L.tab_x(i + 1, nt) - (i + 1 < nt ? px(2 * S) : 0);
        if (i == p.tab) cell_slate(dl, a, L.tabs0, b, L.tabs1, S);
        else cell_dark(dl, a, L.tabs0, b, L.tabs1, S);
        cap_text(dl, 14 * S, (a + b - cap_w(14 * S, p.tabs[i], S)) / 2, (L.tabs0 + L.tabs1) / 2, i == p.tab ? WHITE : SOFT, p.tabs[i], S);
    }
    // rows
    for (int i = 0; i < (int)p.rows.size(); i++) {
        const PhotoPanel::Row& r = p.rows[i];
        const float a = L.row_y(i), b = a + L.rowh - px(2 * S), cy = (a + b) / 2;
        const bool sel = i == p.sel;
        if (sel) cell_light(dl, L.x0, a, L.x1, b, S);
        else cell_dark(dl, L.x0, a, L.x1, b, S);
        if (sel) band(dl, L.x0, L.x0 + px(4 * S), a, b, IM_COL32(211, 47, 47, 255));
        const ImU32 ink = sel ? INKC : WHITE;
        if (r.action) {
            cap_text(dl, 15 * S, (L.x0 + L.x1 - cap_w(15 * S, r.name, S)) / 2, cy, ink, r.name, S);
            continue;
        }
        cap_text(dl, 15 * S, L.x0 + 14 * S, cy, ink, r.name, S);
        if (r.frac >= 0) {   // slider under the value
            const float ty = px(b - 7 * S), th = std::max(2.0f, px(2.5f * S)), k = px(L.sx0 + (L.sx1 - L.sx0) * std::clamp(r.frac, 0.0f, 1.0f));
            cap_text(dl, 14 * S, (L.vx + L.x1 - cap_w(14 * S, r.value, S)) / 2, cy - 4 * S, ink, r.value, S);
            band(dl, L.sx0, L.sx1, ty, ty + th, sel ? IM_COL32(150, 150, 150, 255) : IM_COL32(100, 100, 100, 255));
            band(dl, L.sx0, k, ty, ty + th, HOT);
            band(dl, k - px(2 * S), k + px(2 * S), ty - px(3 * S), ty + th + px(3 * S), ink);
        } else {
            dl->PushClipRect(ImVec2(L.vx, a), ImVec2(L.x1, b), true);
            const float w = std::min(cap_w(15 * S, r.value, S), L.x1 - L.vx - 44 * S), mid = (L.vx + L.x1) / 2, d = 5 * S;
            cap_text(dl, 15 * S, mid - w / 2, cy, ink, r.value, S);
            dl->PopClipRect();
            const ImU32 ac = sel ? IM_COL32(211, 47, 47, 255) : IM_COL32(120, 120, 120, 255);
            dl->AddTriangleFilled(ImVec2(L.vx + 8 * S, cy), ImVec2(L.vx + 8 * S + d, cy - d), ImVec2(L.vx + 8 * S + d, cy + d), ac);
            dl->AddTriangleFilled(ImVec2(L.x1 - 8 * S, cy), ImVec2(L.x1 - 8 * S - d, cy - d), ImVec2(L.x1 - 8 * S - d, cy + d), ac);
        }
    }
    // the exposure's progress and the controls
    float y = L.foot;
    band(dl, L.x0, L.x1, y, y + px(4 * S), IM_COL32(38, 38, 38, 240));
    band(dl, L.x0, px(L.x0 + (L.x1 - L.x0) * p.progress), y, y + px(4 * S), HOT);
    y += px(8 * S);
    static const std::pair<const char*, const char*> kPad[] = {
        {"SQUARE", "take photo"}, {"TRIANGLE", "hide panel"}, {"CIRCLE", "exit"},     {"L1 / R1", "tab"},
        {"STICKS", "move, look"}, {"L2 / R2", "down, up"},    {"L3", "move faster"}, {"R3", "level, no zoom"},
        {"SELECT", "next car"}};
    static const std::pair<const char*, const char*> kKeys[] = {
        {"SPACE", "take photo"}, {"H", "hide panel"},      {"ESC", "exit"},     {"TAB", "tab"},
        {"W A S D", "move"},     {"Q E", "down, up"},      {"SHIFT", "faster"}, {"R", "level, no zoom"},
        {"F", "next car"},       {"MOUSE DRAG", "look"},   {"WHEEL", "zoom"}};
    const auto* hint = p.keyboard ? kKeys : kPad;
    const int nh = p.keyboard ? (int)std::size(kKeys) : (int)std::size(kPad), lines = (nh + 1) / 2;
    const float hs = 13 * S, lh = 17 * S, y1 = px(y + lines * lh + 8 * S);
    cell_dark(dl, L.x0, y, L.x1, y1, S);
    for (int i = 0; i < nh; i++) {
        float hx = i % 2 ? (L.x0 + L.x1) / 2 + 4 * S : L.x0 + 12 * S;
        const float hy = y + 4 * S + lh * (i / 2 + 0.5f);
        cap_text(dl, hs, hx, hy, WHITE, hint[i].first, S);
        hx += cap_w(hs, hint[i].first, S) + 6 * S;
        text(dl, F.medium, hs, ImVec2(hx, std::floor(hy - hs * 0.62f + 0.5f)), SOFT, hint[i].second);
    }
}

// ------------------------------------------------------------------ FPS counter
std::atomic<bool> g_fps_on{[] {
    const char* e = getenv("F1CE_SHOW_FPS");
    return e && *e && atoi(e) != 0;
}()};
u64 g_fps_win_start = 0;
u32 g_fps_win_frames = 0;
int g_fps_disp = 0;
float g_ms_disp = 0.0f;
bool g_fps_valid = false;

void update_fps(u64 now) {
    if (!g_fps_win_start) {
        g_fps_win_start = now;
        g_fps_win_frames = 0;
        return;
    }
    g_fps_win_frames++;
    const u64 elapsed = now - g_fps_win_start;
    if (elapsed >= 500000) {
        g_fps_disp = (int)std::lround(g_fps_win_frames * 1e6 / (double)elapsed);
        g_ms_disp = (float)((double)elapsed / (g_fps_win_frames * 1000.0));
        g_fps_valid = true;
        g_fps_win_start = now;
        g_fps_win_frames = 0;
    }
}

// 2006 F1 / FOM broadcast HUD primitives (metallic white header, steel-blue bar, dark translucent timing cells)
void f1_grad_rect(ImDrawList* dl, ImVec2 a, ImVec2 b, ImU32 top, ImU32 bot) {
    dl->AddRectFilledMultiColor(a, b, top, top, bot, bot);
}
void f1_shadow_text(ImDrawList* dl, ImFont* f, float sz, ImVec2 p, ImU32 col, const std::string& s, float S) {
    text(dl, f, sz, ImVec2(p.x + 1.0f * S, p.y + 1.0f * S), IM_COL32(0, 0, 0, 175), s);
    text(dl, f, sz, p, col, s);
}
void f1_frame(ImDrawList* dl, ImVec2 a, ImVec2 b, float S) {
    // Subtle outer drop shadow + 1 px top specular gloss + metallic grey border
    dl->AddRectFilled(ImVec2(a.x + 2 * S, b.y), ImVec2(b.x + 2 * S, b.y + 2 * S), IM_COL32(0, 0, 0, 95));
    dl->AddRectFilled(ImVec2(b.x, a.y + 2 * S), ImVec2(b.x + 2 * S, b.y + 2 * S), IM_COL32(0, 0, 0, 95));
    dl->AddRectFilled(ImVec2(a.x, a.y), ImVec2(b.x, a.y + 1 * S), IM_COL32(255, 255, 255, 65));
    dl->AddRect(a, b, IM_COL32(172, 178, 190, 165), 0.0f, 0, std::max(1.0f, 1.0f * S));
}

// ------------------------------------------------------------------ note (show_note)
std::string g_note;                   // (g_m)
std::atomic<u64> g_note_until{0};
std::atomic<bool> g_cover{false};    // set_cover

void draw_note(ImDrawList* dl, float W, float H) {
    const float S = std::min(W / 1280.0f, H / 720.0f);
    const float sz = 16 * S, tw = text_w(F.medium, sz, g_note.c_str());
    const float x0 = (W - tw) * 0.5f - 12 * S, x1 = (W + tw) * 0.5f + 12 * S, y0 = 14 * S, y1 = y0 + 26 * S;
    f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(34, 37, 44, 228), IM_COL32(14, 16, 20, 238));
    f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
    text(dl, F.medium, sz, ImVec2(x0 + 12 * S, y0 + 5 * S), IM_COL32(255, 255, 255, 255), g_note);
}

void draw_fps(ImDrawList* dl, float W, float H) {
    const float S = std::min(W / 1280.0f, H / 720.0f);
    char num[16], ms[24];
    if (g_fps_valid) {
        snprintf(num, sizeof(num), "%d", g_fps_disp);
        snprintf(ms, sizeof(ms), "%.1f ms", g_ms_disp);
    } else {
        snprintf(num, sizeof(num), "--");
        snprintf(ms, sizeof(ms), "--.- ms");
    }
    const float sz_tag = 13 * S, sz_num = 16 * S, sz_ms = 13 * S;
    const float tag_w = 38 * S;
    const float num_w = std::max(text_w(F.medium, sz_num, "120") + 16 * S, 44 * S);
    const float ms_w = std::max(text_w(F.medium, sz_ms, "88.8 ms") + 16 * S, 62 * S);
    const float bw = tag_w + num_w + ms_w, bh = 24 * S;
    const float x0 = 14 * S, x1 = x0 + bw;
    const float y1 = H - 14 * S, y0 = y1 - bh;

    // 2006 F1 broadcast style: metallic white label cell | dark charcoal FPS value | steel-grey frametime cell
    f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x0 + tag_w, y1), IM_COL32(242, 244, 248, 240), IM_COL32(204, 209, 218, 240));
    f1_grad_rect(dl, ImVec2(x0 + tag_w, y0), ImVec2(x0 + tag_w + num_w, y1), IM_COL32(34, 37, 44, 228), IM_COL32(14, 16, 20, 238));
    f1_grad_rect(dl, ImVec2(x0 + tag_w + num_w, y0), ImVec2(x1, y1), IM_COL32(84, 91, 108, 224), IM_COL32(58, 63, 77, 234));
    dl->AddLine(ImVec2(x0 + tag_w, y0), ImVec2(x0 + tag_w, y1), IM_COL32(20, 22, 28, 200), 1.0f);
    dl->AddLine(ImVec2(x0 + tag_w + num_w, y0), ImVec2(x0 + tag_w + num_w, y1), IM_COL32(20, 22, 28, 180), 1.0f);
    f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);

    const float tw = text_w(F.medium, sz_tag, "FPS");
    text(dl, F.medium, sz_tag, ImVec2(x0 + (tag_w - tw) * 0.5f, y0 + 5 * S), IM_COL32(22, 25, 32, 255), "FPS");
    const float nw = text_w(F.medium, sz_num, num);
    f1_shadow_text(dl, F.medium, sz_num, ImVec2(x0 + tag_w + (num_w - nw) * 0.5f, y0 + 3.5f * S), WHITE, num, S);
    const float mw = text_w(F.medium, sz_ms, ms);
    f1_shadow_text(dl, F.medium, sz_ms, ImVec2(x0 + tag_w + num_w + (ms_w - mw) * 0.5f, y0 + 5 * S), IM_COL32(228, 232, 240, 255), ms, S);
}

// ------------------------------------------------------------------ Digital Speedometer pill (F1CE_SHOW_SPEED)
// 0 = off, 1 = km/h, 2 = mph
int speed_mode() {
    static const int mode = [] {
        const char* e = getenv("F1CE_SHOW_SPEED");
        if (!e || !*e) return 0;
        std::string s(e);
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        if (s == "0" || s == "off" || s == "false" || s == "no") return 0;
        if (s == "2" || s == "mph") return 2;
        return 1; // "1", "kmh", "kph", "on", "true"
    }();
    return mode;
}

struct SpeedState {
    bool visible = false;
    int value = 0;
};
SpeedState g_speed;

void update_speed(u64 now) {
    SpeedState cur{};
    if (speed_mode() == 0 || g_bar_active.load()) {
        g_speed = cur;
        return;
    }
    if (!mem::readable(0x100DB3B8, 4) || !mem::readable(0x10041BA8, 4)) {
        g_speed = cur;
        return;
    }
    const u32 tl = ld32(0x100DB3B8);
    if (!tl || !mem::readable(tl + 0x1AC8, 11 * 12)) {
        g_speed = cur;
        return;
    }
    const float dt = std::bit_cast<float>(ld32(0x10041BA8));
    if (!(dt > 0.005f && dt < 0.05f)) {
        g_speed = cur;
        return;
    }
    for (int t = 0; t < 11; t++) {
        for (int s = 0; s < 2; s++) {
            const u32 car = ld32(tl + 0x1AC8 + (u32)(t * 12 + s * 4));
            if (!car || !mem::readable(car + 0x70, 4)) continue;
            bool is_human = (ld32(car + 0x64) & 2u) != 0;
            if (!is_human) {
                const u32 slot = ld32(car + 0x6C);
                if (slot < 22 && mem::readable(tl + 0x1A5C + 4 * slot, 4) && ld32(tl + 0x1A5C + 4 * slot) == 0)
                    is_human = true;
            }
            if (!is_human) continue;
            if ((ld32(car + 0x68) & 0x0C000000u) != 0) break; // finished or DNF
            const u32 phys = mem::readable(car + 28, 4) ? ld32(car + 28) : 0;
            if (!phys || !mem::readable(phys + 0x3C0, 4)) break;
            const float spd_ms = std::bit_cast<float>(ld32(phys + 0x3C0));
            if (!std::isfinite(spd_ms) || spd_ms < -5.0f || spd_ms > 160.0f) break;
            const float scale = (speed_mode() == 2) ? 2.2369363f : 3.6f;
            cur.visible = true;
            cur.value = std::max(0, (int)std::lround(std::fabs(spd_ms) * scale));
            g_speed = cur;
            return;
        }
    }
    (void)now;
    g_speed = cur;
}

void draw_speed(ImDrawList* dl, float W, float H) {
    if (!g_speed.visible) return;
    const float S = std::min(W / 1280.0f, H / 720.0f);
    char num[16];
    snprintf(num, sizeof(num), "%d", g_speed.value);
    const char* unit = (speed_mode() == 2) ? "mph" : "Km/h";

    const float sz_num = 34 * S, sz_unit = 12 * S;
    const float pad_l = 10 * S, pad_r = 8 * S, gap = 3 * S;
    const float num_w = std::max(text_w(F.medium, sz_num, "388"), 64 * S);
    const float unit_w = text_w(F.medium, sz_unit, unit);
    const float bw = pad_l + num_w + gap + unit_w + pad_r;
    const float bh = 56 * S;
    // Align flush with the native bottom-right tachometer speed bar (2.5 px gap)
    const float x1 = W - 250 * S, x0 = x1 - bw;
    const float y1 = H - 36 * S, y0 = y1 - bh;

    dl->AddRectFilled(ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(18, 18, 20, 118), 0.0f);

    const float nw = text_w(F.medium, sz_num, num);
    f1_shadow_text(dl, F.medium, sz_num, ImVec2(x0 + pad_l + num_w - nw, y0 + 11.0f * S),
                   IM_COL32(236, 238, 242, 245), num, S);
    f1_shadow_text(dl, F.medium, sz_unit, ImVec2(x0 + pad_l + num_w + gap, y0 + 30.0f * S),
                   IM_COL32(215, 218, 224, 235), unit, S);
}

// the top of the right-hand stack (Fastest Lap pill, MFD) at 1280x720: under the game's lap timer, or under a TV logo there
float g_right_top = 92;

// ------------------------------------------------------------------ Fastest Lap / timing pill (F4 / F1CE_SHOW_LAPTIMES)
std::atomic<bool> g_lap_on{[] {
    const char* e = getenv("F1CE_SHOW_LAPTIMES");
    return e && *e && atoi(e) != 0;
}()};

struct LapSnapshot {
    bool in_session = false;
    int ai_best_ticks = 0;
    int ai_best_team = -1;
    int human_best_ticks = 0;
    float dt = 0.0f;
    float wetness = 0.0f;
};
LapSnapshot g_lap;
u64 g_lap_sample_at = 0;

constexpr const char* kTeamTag[11] = {
    "REN", "MCL", "FER", "TOY", "WIL", "HON", "RBR", "BMW", "MF1", "STR", "SAF"
};

std::string fmt_lap_time(int ticks, float dt) {
    if (ticks <= 0 || dt <= 0.0f) return "--:--.---";
    const double sec = (double)ticks * (double)dt;
    const int total_ms = (int)std::lround(sec * 1000.0);
    const int mins = total_ms / 60000;
    const int secs = (total_ms / 1000) % 60;
    const int ms = total_ms % 1000;
    char b[24];
    snprintf(b, sizeof(b), "%d:%02d.%03d", mins, secs, ms);
    return b;
}

void sample_laptimes(u64 now) {
    if (g_lap_sample_at && now - g_lap_sample_at < 500000) return;
    g_lap_sample_at = now;
    LapSnapshot cur;
    if (!mem::readable(0x100DB3B8, 4) || !mem::readable(0x10041BA8, 4)) {
        g_lap = cur;
        return;
    }
    const u32 tl = ld32(0x100DB3B8);
    if (!tl || !mem::readable(tl + 0x7F0, 4) || !mem::readable(tl + 0x1AC8, 11 * 12)) {
        g_lap = cur;
        return;
    }
    const u32 ti = ld32(tl + 0x7F0);
    if (!ti || !mem::readable(ti, 0x20)) {
        g_lap = cur;
        return;
    }
    const float dt = std::bit_cast<float>(ld32(0x10041BA8));
    if (!(dt > 0.005f && dt < 0.05f)) {
        g_lap = cur;
        return;
    }
    cur.in_session = true;
    cur.dt = dt;
    if (mem::readable(tl + 0x80C, 4)) {
        const u32 w = ld32(tl + 0x80C);
        if (w && mem::readable(w + 0x24, 4))
            cur.wetness = std::clamp(std::bit_cast<float>(ld32(w + 0x24)), 0.0f, 1.0f);
    }

    for (int t = 0; t < 11; t++) {
        for (int s = 0; s < 2; s++) {
            const u32 car = ld32(tl + 0x1AC8 + (u32)(t * 12 + s * 4));
            if (!car || !mem::readable(car + 0xCC, 4)) continue;
            // Opt-in benchmark trace of consecutive lap crossings. Kept separate
            // from the fastest-lap display so averages can include ordinary laps.
            if (getenv("F1CE_TIMING_LOG")) {
                struct Crossing { u32 car = 0, tick = 0; int lap = 0; };
                static Crossing crossings[22];
                Crossing& previous = crossings[t * 2 + s];
                const int lap = (s16)ld16(car + 0x5C);
                const u32 tick = ld32(0x100DB35C);
                if (previous.car != car || lap < previous.lap || tick < previous.tick)
                    previous = {car, tick, lap};
                if (lap != previous.lap) {
                    if (lap == previous.lap + 1 && previous.lap >= 2) {
                        const u32 phys = ld32(car + 28);
                        const int type = phys ? ld8(phys + 2489) : -1;
                        const int compound = phys ? ld8(phys + 2490) : -1;
                        LOG_I("timing: team=%d seat=%d lap=%d seconds=%.3f wet=%.3f type=%d compound=%d status=%08x best=%d",
                              t, s, previous.lap, (tick - previous.tick) * dt, cur.wetness,
                              type, compound, ld32(car + 104), (s16)ld16(car + 0xC8));
                    }
                    previous = {car, tick, lap};
                }
            }
            const s16 best = (s16)ld16(car + 0xC4 + 4);
            if (best <= 0) continue;
            bool is_human = (ld32(car + 0x64) & 2u) != 0;
            if (!is_human) {
                const u32 slot = ld32(car + 0x6C);
                if (slot < 22 && mem::readable(tl + 0x1A5C + 4 * slot, 4) && ld32(tl + 0x1A5C + 4 * slot) == 0)
                    is_human = true;
            }
            if (is_human) {
                if (cur.human_best_ticks == 0 || best < cur.human_best_ticks) cur.human_best_ticks = best;
            } else {
                if (cur.ai_best_ticks == 0 || best < cur.ai_best_ticks) {
                    cur.ai_best_ticks = best;
                    cur.ai_best_team = t;
                }
            }
        }
    }

    // Log whenever AI best lap or player best lap improves (useful for A/B benchmarks!)
    static int s_logged_ai = 0, s_logged_hum = 0;
    if (!cur.in_session || (cur.ai_best_ticks == 0 && cur.human_best_ticks == 0)) {
        s_logged_ai = s_logged_hum = 0;
    } else if (cur.ai_best_ticks != s_logged_ai || cur.human_best_ticks != s_logged_hum) {
        s_logged_ai = cur.ai_best_ticks;
        s_logged_hum = cur.human_best_ticks;
        const char* tag = (cur.ai_best_team >= 0 && cur.ai_best_team < 11) ? kTeamTag[cur.ai_best_team] : "---";
        std::string ai_s = fmt_lap_time(cur.ai_best_ticks, cur.dt);
        std::string hu_s = fmt_lap_time(cur.human_best_ticks, cur.dt);
        if (cur.ai_best_ticks > 0 && cur.human_best_ticks > 0) {
            const double delta = (double)(cur.human_best_ticks - cur.ai_best_ticks) * (double)cur.dt;
            LOG_I("laptimes: [wet %.0f%%] AI FL %s (%s) | YOU %s (%+.3fs)",
                  cur.wetness * 100.0f, ai_s.c_str(), tag, hu_s.c_str(), delta);
        } else {
            LOG_I("laptimes: [wet %.0f%%] AI FL %s (%s) | YOU %s",
                  cur.wetness * 100.0f, ai_s.c_str(), tag, hu_s.c_str());
        }
    }
    g_lap = cur;
}

void draw_laptimes(ImDrawList* dl, float W, float H) {
    if (!g_lap.in_session) return;
    const float S = std::min(W / 1280.0f, H / 720.0f);
    const ImU32 GREEN = IM_COL32(124, 224, 138, 255);
    const ImU32 AMBER = IM_COL32(244, 198, 96, 255);
    const ImU32 SILVER = IM_COL32(220, 224, 232, 255);

    const std::string ai_t = fmt_lap_time(g_lap.ai_best_ticks, g_lap.dt);
    const std::string hu_t = fmt_lap_time(g_lap.human_best_ticks, g_lap.dt);
    const char* tag = (g_lap.ai_best_team >= 0 && g_lap.ai_best_team < 11) ? kTeamTag[g_lap.ai_best_team] : "AI";
    char delta_buf[24] = "";
    ImU32 delta_col = SILVER;
    if (g_lap.ai_best_ticks > 0 && g_lap.human_best_ticks > 0) {
        const double d = (double)(g_lap.human_best_ticks - g_lap.ai_best_ticks) * (double)g_lap.dt;
        snprintf(delta_buf, sizeof(delta_buf), "%+.2f", d);
        delta_col = d <= 0.0 ? GREEN : AMBER;
    }

    // 2006 F1 CE "Melhor Volta" broadcast timing tower style
    const float sz_hdr = 12.5f * S, sz_tag = 13 * S, sz_val = 15.5f * S, sz_sub = 13 * S;
    const float hdr_h = 19 * S, row_h = 22 * S, cell_w = 44 * S;
    const float bw = 204 * S, bh = hdr_h + row_h * 2;
    const float x1 = W - 14 * S, x0 = x1 - bw;
    // Positioned below the game's native top-right lap timer so they never overlap
    const float y0 = g_right_top * S, y1 = y0 + bh;
    const float r1_y0 = y0 + hdr_h, r1_y1 = r1_y0 + row_h;
    const float r2_y0 = r1_y1, r2_y1 = y1;

    // Header bar: 2006 FOM steel-blue metallic gradient ("FASTEST LAP")
    f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x1, r1_y0), IM_COL32(108, 118, 144, 236), IM_COL32(72, 79, 100, 240));
    const float hw = text_w(F.medium, sz_hdr, "FASTEST LAP");
    f1_shadow_text(dl, F.medium, sz_hdr, ImVec2(x0 + (bw - hw) * 0.5f, y0 + 3 * S), WHITE, "FASTEST LAP", S);

    // Row 1 (AI Best): classic 2006 grey index cell + dark translucent timing cell
    f1_grad_rect(dl, ImVec2(x0, r1_y0), ImVec2(x0 + cell_w, r1_y1), IM_COL32(118, 124, 138, 236), IM_COL32(84, 89, 102, 240));
    f1_grad_rect(dl, ImVec2(x0 + cell_w, r1_y0), ImVec2(x1, r1_y1), IM_COL32(34, 37, 44, 226), IM_COL32(16, 18, 22, 236));
    const float tw1 = text_w(F.medium, sz_tag, tag);
    f1_shadow_text(dl, F.medium, sz_tag, ImVec2(x0 + (cell_w - tw1) * 0.5f, r1_y0 + 4 * S), WHITE, tag, S);
    f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + cell_w + 10 * S, r1_y0 + 2.5f * S), WHITE, ai_t, S);
    const float aiw = text_w(F.medium, sz_sub, "AI");
    f1_shadow_text(dl, F.medium, sz_sub, ImVec2(x1 - 8 * S - aiw, r1_y0 + 4 * S), SILVER, "AI", S);

    // Row 2 (Player Best): metallic white driver cell + dark translucent timing cell + delta
    f1_grad_rect(dl, ImVec2(x0, r2_y0), ImVec2(x0 + cell_w, r2_y1), IM_COL32(244, 246, 250, 242), IM_COL32(206, 211, 220, 242));
    f1_grad_rect(dl, ImVec2(x0 + cell_w, r2_y0), ImVec2(x1, r2_y1), IM_COL32(28, 30, 36, 228), IM_COL32(12, 14, 18, 238));
    const float tw2 = text_w(F.medium, sz_tag, "YOU");
    text(dl, F.medium, sz_tag, ImVec2(x0 + (cell_w - tw2) * 0.5f, r2_y0 + 4 * S), IM_COL32(22, 25, 32, 255), "YOU");
    f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + cell_w + 10 * S, r2_y0 + 2.5f * S), WHITE, hu_t, S);
    if (*delta_buf) {
        const float dw = text_w(F.medium, sz_sub, delta_buf);
        f1_shadow_text(dl, F.medium, sz_sub, ImVec2(x1 - 8 * S - dw, r2_y0 + 4 * S), delta_col, delta_buf, S);
    }

    // Crisp 1 px internal dividers + metallic border
    dl->AddLine(ImVec2(x0, r1_y0), ImVec2(x1, r1_y0), IM_COL32(18, 20, 26, 210), 1.0f);
    dl->AddLine(ImVec2(x0, r2_y0), ImVec2(x1, r2_y0), IM_COL32(18, 20, 26, 210), 1.0f);
    dl->AddLine(ImVec2(x0 + cell_w, r1_y0), ImVec2(x0 + cell_w, y1), IM_COL32(18, 20, 26, 200), 1.0f);
    f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
}

// ------------------------------------------------------------------ 22-car Timing Tower (F8 / F1CE_TIMING_TOWER)
std::atomic<int> g_tower_mode{[] {
    const char* e = getenv("F1CE_TIMING_TOWER");
    if (!e || !*e) return 0;
    const int v = atoi(e);
    return (v == 1 || v == 2) ? v : 0;
}()};

bool tower_use_driver_code() {
    static const bool on = [] {
        const char* e = getenv("F1CE_TIMING_TOWER_DRIVER");
        return e && *e && atoi(e) != 0;
    }();
    return on;
}

struct TowerRow {
    int pos = 0;
    int slot = -1;
    char code[8] = "---";
    char gap[16] = "";
    char leader_gap[16] = "";
    char interval[16] = "";
    char stops[16] = "";
    bool is_human = false;
    bool is_ahead = false;
    bool is_dnf = false;
    bool is_in_pit = false;
};

struct TowerState {
    bool in_race = false;
    int count = 0;
    TowerRow rows[22]{};
    u64 auto_until_us = 0;
    u32 tl = 0;
    int last_human_sector = -1;
    int last_human_lap = -1;
    u32 last_tick = 0;
    u64 sample_at = 0;
    u64 ui_at = 0;
    static constexpr int kCpRing = 400;
    int last_cp[22]{};
    u32 cp_tick[22][kCpRing]{};
};
TowerState g_tower;

constexpr const char* kFallback2006Code[22] = {
    "ALO", "FIS", "RAI", "MOY", "MSC", "MAS", "RSC", "TRU", "WEB", "ROS", "BAR",
    "BUT", "COU", "KLI", "HEI", "VIL", "MON", "ALB", "LIU", "SPE", "SAT", "IDE"
};

struct DriverIdCode { const char* id; const char* code; };
constexpr DriverIdCode kDriverCodes[22] = {
    {"falonso", "ALO"}, {"gfisichella", "FIS"}, {"kraikkonen", "RAI"}, {"jmontoya", "MOY"},
    {"mschumacher", "MSC"}, {"fmassa", "MAS"}, {"jtrulli", "TRU"}, {"rschumacher", "RSC"},
    {"mwebber", "WEB"}, {"nrosberg", "ROS"}, {"jbutton", "BUT"}, {"rbarrichello", "BAR"},
    {"dcoulthard", "COU"}, {"cklien", "KLI"}, {"nheidfeld", "HEI"}, {"jvilleneuve", "VIL"},
    {"calbers", "ALB"}, {"tmonteiro", "MON"}, {"vliuzzi", "LIU"}, {"sspeed", "SPE"},
    {"tsato", "SAT"}, {"yide", "IDE"}
};

const char* code_for_driver_hash(u32 id_hash) {
    const auto& custom = mods::driver_codes();
    auto it = custom.find(id_hash);
    if (it != custom.end()) return it->second.c_str();
    static const std::array<u32, 22> hashes = [] {
        std::array<u32, 22> h{};
        for (int i = 0; i < 22; ++i) h[i] = mods::name_hash(kDriverCodes[i].id);
        return h;
    }();
    for (int i = 0; i < 22; ++i) {
        if (hashes[i] == id_hash) return kDriverCodes[i].code;
    }
    return nullptr;
}

void read_driver_code(u32 slot, u32 team_seat, bool is_human, char out[8]) {
    const bool show_driver = !is_human || tower_use_driver_code();
    const char* fb = !show_driver ? "YOU" : ((team_seat < 22) ? kFallback2006Code[team_seat] : "CAR");
    snprintf(out, 8, "%s", fb);

    if (is_human && !show_driver) return;

    if (is_human && mem::readable(0x101108A4, 4)) {
        const u32 settings = ld32(0x101108A4);
        if (settings && mem::readable(settings + 0x6A80, 16)) {
            const u32 len = ld32(settings + 0x6A80);
            const u32 ptr = ld32(settings + 0x6A80 + 12);
            if (len >= 1 && len <= 32 && ptr >= 0x10000 && mem::readable(ptr, len)) {
                int k = 0;
                for (u32 i = 0; i < len && k < 3; ++i) {
                    const char ch = (char)ld8(ptr + i);
                    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
                        out[k++] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : ch;
                    }
                }
                if (k >= 2) {
                    out[k] = '\0';
                    return;
                }
            }
        }
    }

    // Read the driver record bound to this car's runtime entrant struct (TOC 0x708FAC -> +12 -> slot*0x510 -> +20)
    if (slot < 22 && mem::readable(0x708FAC, 4)) {
        const u32 tbl = ld32(0x708FAC);
        if (tbl && mem::readable(tbl + 12, 4)) {
            const u32 base = ld32(tbl + 12);
            const u32 entrant = base + slot * 0x510u;
            if (base >= 0x10000 && mem::readable(entrant + 20, 4)) {
                const u32 drv = ld32(entrant + 20);
                if (drv >= 0x10000 && mem::readable(drv + 0xD8, 4)) {
                    const u32 id_hash = ld32(drv + 0xD8);
                    if (const char* exact = code_for_driver_hash(id_hash)) {
                        snprintf(out, 8, "%s", exact);
                        return;
                    }
                    if (id_hash == 0xA006D293u) {
                        snprintf(out, 8, "YOU");
                        if (mem::readable(0x70A94C, 8) && ld8(0x70A94C) != 0) {
                            const u32 prof = ld32(0x70A950);
                            if (prof >= 0x10000 && mem::readable(prof + 0x3A0, 0x60)) {
                                for (u32 poff : {0x3A8u, 0x3F1u, 0x388u}) {
                                    char ptmp[8]{};
                                    int pk = 0;
                                    bool pvalid = true;
                                    for (int i = 0; i < 4; ++i) {
                                        const char ch = (char)ld8(prof + poff + (u32)i);
                                        if (!ch) break;
                                        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9')) {
                                            if (pk < 3) ptmp[pk++] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : ch;
                                            else { pvalid = false; break; }
                                        } else { pvalid = false; break; }
                                    }
                                    if (pvalid && pk >= 2 && ld8(prof + poff + (u32)pk) == 0) {
                                        snprintf(out, 8, "%s", ptmp);
                                        return;
                                    }
                                }
                            }
                        }
                    }
                    if (mem::readable(drv + 0xC, 4)) {
                        const u32 pool = ld32(drv + 0xC);
                        for (u32 fld : {0xF0u, 0xECu, 0xE8u}) {
                            if (!mem::readable(drv + fld, 4)) continue;
                            const u32 off = ld32(drv + fld);
                            if (pool < 0x10000 || off >= 0x10000 || !mem::readable(pool + off, 4)) continue;
                            char tmp[8]{};
                            int k = 0;
                            bool valid = true;
                            for (int i = 0; i < (fld == 0xF0u ? 4 : 16); ++i) {
                                const char ch = (char)ld8(pool + off + (u32)i);
                                if (!ch) break;
                                if ((ch >= 'A' && ch <= 'Z') || (fld != 0xF0u && ch >= 'a' && ch <= 'z')) {
                                    if (k < 3) tmp[k++] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : ch;
                                    else if (fld == 0xF0u) { valid = false; break; }
                                } else if (fld == 0xF0u) {
                                    valid = false;
                                    break;
                                }
                            }
                            if (valid && k == 3 && (fld != 0xF0u || ld8(pool + off + 3) == 0)) {
                                snprintf(out, 8, "%s", tmp);
                                return;
                            }
                        }
                    }
                }
            }
        }
    }
}

void sample_timing_tower(u64 now) {
    if (g_tower_mode.load() == 0) return;
    if (g_tower.sample_at && now - g_tower.sample_at < 33000) return;
    g_tower.sample_at = now;

    if (!mem::readable(0x100DB3B8, 4) || !mem::readable(0x10041BA8, 4) || !mem::readable(0x100DB35C, 4)) {
        g_tower.in_race = false;
        g_tower.count = 0;
        return;
    }
    const u32 tl = ld32(0x100DB3B8);
    if (!tl || !mem::readable(tl + 0x7F0, 4) || !mem::readable(tl + 0x1AC8, 11 * 12)) {
        g_tower.in_race = false;
        g_tower.count = 0;
        return;
    }
    const u64 sflags = mem::readable(tl + 2056, 8) ? ld64(tl + 2056) : 0;
    const u32 total_laps = mem::readable(tl + 0x1A24, 4) ? ld32(tl + 0x1A24) : 0;
    const bool is_race_bit = (sflags & (1ull << 61)) != 0;
    const bool is_race_session = (sflags & 0xE000000000000000ull) != 0;
    // F1 TV (Watch Race) sets bit 59 with bits 63..60 clear (sflags top nibble 0x08..0x0F) and a real race lap count
    // (2..200), whereas Qualifying/Practice sets bit 60 (0x1D...) and Time Trial has total_laps == 0/4000.
    const bool is_f1tv_race = ((sflags & 0xF800000000000000ull) == (1ull << 59)) && total_laps >= 2 && total_laps <= 200;
    const float dt = std::bit_cast<float>(ld32(0x10041BA8));
    const u32 tick = ld32(0x100DB35C);
    if (!(dt > 0.005f && dt < 0.05f)) {
        g_tower.in_race = false;
        g_tower.count = 0;
        return;
    }

    if (g_tower.tl != tl || tick < g_tower.last_tick) {
        g_tower = {};
        g_tower.tl = tl;
        g_tower.sample_at = now;
        for (int i = 0; i < 22; ++i) g_tower.last_cp[i] = -1;
    }
    g_tower.last_tick = tick;
    g_tower.in_race = true;

    struct CarSnap {
        bool valid = false;
        int slot = 0;
        int team_seat = 0;
        int pos = 99;
        int lap = 0;
        float prog = 0.0f;
        double total_p = 0.0;
        int cp = -1;
        bool is_human = false;
        bool is_dnf = false;
        bool is_in_pit = false;
        u8 stops_done = 0;
        s16 best_ticks = 0;
    };
    CarSnap snaps[22]{};
    int human_idx = -1;

    for (int t = 0; t < 11; ++t) {
        for (int s = 0; s < 2; ++s) {
            const u32 car = ld32(tl + 0x1AC8 + (u32)(t * 12 + s * 4));
            if (!car || !mem::readable(car + 0xCC, 4)) continue;
            const u32 slot = ld32(car + 0x6C);
            if (slot >= 22) continue;
            const int idx = (int)slot;
            CarSnap& cs = snaps[idx];
            cs.valid = true;
            cs.slot = idx;
            cs.team_seat = t * 2 + s;
            cs.pos = (int)(s8)ld8(car + 0x5E) + 1;
            cs.lap = (int)(s16)ld16(car + 0x5C);
            const float prog_raw = std::bit_cast<float>(ld32(car + 0x54));
            cs.prog = std::isfinite(prog_raw) ? std::clamp(prog_raw, 0.0f, 0.9999f) : 0.0f;
            cs.total_p = (double)cs.lap + (double)cs.prog;
            const u32 c104 = ld32(car + 0x68);
            const u32 pit_state = (c104 >> 28) & 0xFu;   // 0=track, 1=pit entry, 2=pit lane, 3/4=box, 5=pit exit
            cs.is_dnf = (c104 & 0x08000000u) != 0;
            cs.is_in_pit = (pit_state >= 1u && pit_state <= 5u);
            cs.stops_done = ld8(car + 0x8D);
            cs.best_ticks = (s16)ld16(car + 0xC8);
            cs.is_human = (ld32(car + 0x64) & 2u) != 0;
            if (cs.is_human) human_idx = idx;

            if (!cs.is_dnf && cs.lap >= 0) {
                const int cur_cp = cs.lap * 100 + std::clamp((int)(cs.prog * 100.0f), 0, 99);
                if (g_tower.last_cp[idx] < 0 || cur_cp < g_tower.last_cp[idx]) {
                    g_tower.last_cp[idx] = cur_cp;
                    g_tower.cp_tick[idx][cur_cp % TowerState::kCpRing] = tick;
                } else if (cur_cp > g_tower.last_cp[idx]) {
                    const int from = std::max(g_tower.last_cp[idx] + 1, cur_cp - 20);
                    for (int c = from; c <= cur_cp; ++c)
                        g_tower.cp_tick[idx][c % TowerState::kCpRing] = tick;
                    g_tower.last_cp[idx] = cur_cp;
                }
                cs.cp = cur_cp;
            }
        }
    }

    int order[22]{};
    int cnt = 0;
    int first_pos = -1;
    bool has_native_pos = false;
    for (int i = 0; i < 22; ++i) {
        if (snaps[i].valid) {
            order[cnt++] = i;
            if (first_pos < 0) first_pos = snaps[i].pos;
            else if (snaps[i].pos != first_pos) has_native_pos = true;
        }
    }
    const bool quali_sheet = !(is_race_session || is_f1tv_race);
    std::sort(order, order + cnt, [&](int a, int b) {
        if (quali_sheet) {
            const int ta = snaps[a].best_ticks > 0 ? snaps[a].best_ticks : 0x7FFFFFFF;
            const int tb = snaps[b].best_ticks > 0 ? snaps[b].best_ticks : 0x7FFFFFFF;
            if (ta != tb) return ta < tb;
            return a < b;
        }
        if ((is_race_bit || is_f1tv_race) && has_native_pos) {
            const int pa = (snaps[a].pos >= 1 && snaps[a].pos <= 22) ? snaps[a].pos : 99;
            const int pb = (snaps[b].pos >= 1 && snaps[b].pos <= 22) ? snaps[b].pos : 99;
            if (pa != pb) return pa < pb;
        }
        if (snaps[a].is_dnf != snaps[b].is_dnf) return !snaps[a].is_dnf;
        if (snaps[a].total_p != snaps[b].total_p) return snaps[a].total_p > snaps[b].total_p;
        return a < b;
    });

    const bool tv_mode = (human_idx < 0) || is_f1tv_race;
    const int ref_idx = (!tv_mode && human_idx >= 0) ? human_idx : (cnt > 0 ? order[0] : -1);
    bool sector_crossed = false;
    if (ref_idx >= 0) {
        const CarSnap& ref = snaps[ref_idx];
        const int sec = std::clamp((int)(ref.prog * 3.0f), 0, 2);
        if (g_tower.last_human_lap >= 0 &&
            (ref.lap > g_tower.last_human_lap || (ref.lap == g_tower.last_human_lap && sec != g_tower.last_human_sector))) {
            if (tick > 60) {
                g_tower.auto_until_us = now + 8500000ull;
                sector_crossed = true;
            }
        }
        g_tower.last_human_lap = ref.lap;
        g_tower.last_human_sector = sec;
    }

    const int tmode = g_tower_mode.load();
    const bool will_draw = (tmode == 2) || (tmode == 1 && now < g_tower.auto_until_us);
    // In On-sector mode, snapshot once on sector crossing (0 periodic CPU/GPU hitches while driving).
    // In Always-on mode, refresh at 0.5 Hz (every 2 s) to halve full-screen Vulkan staging uploads (14.7 MB @ 1440p).
    const bool ui_due = (tmode == 1)
                            ? (sector_crossed || g_tower.count != cnt)
                            : (will_draw && (!g_tower.ui_at || now - g_tower.ui_at >= 2000000));
    g_tower.in_race = (cnt >= 2);
    if (!ui_due && g_tower.count == cnt) return;
    g_tower.ui_at = now;
    g_tower.count = cnt;
    const s16 p1_ticks = (quali_sheet && cnt > 0 && snaps[order[0]].best_ticks > 0) ? snaps[order[0]].best_ticks : 0;
    double cum_leader_s = 0.0;
    bool cum_leader_ok = true;
    auto cp_gap_s = [&](int behind_slot, int ahead_slot, double& out_s) -> bool {
        const int ref_cp = std::min(g_tower.last_cp[behind_slot], g_tower.last_cp[ahead_slot]);
        const int max_cp = std::max(g_tower.last_cp[behind_slot], g_tower.last_cp[ahead_slot]);
        if (ref_cp < 0 || (max_cp - ref_cp) >= TowerState::kCpRing) return false;
        const u32 t_b = g_tower.cp_tick[behind_slot][ref_cp % TowerState::kCpRing];
        const u32 t_a = g_tower.cp_tick[ahead_slot][ref_cp % TowerState::kCpRing];
        if (t_b == 0 || t_a == 0 || t_b < t_a) return false;
        const double d_s = (double)(t_b - t_a) * (double)dt;
        if (!std::isfinite(d_s) || d_s > 180.0) return false;
        out_s = d_s;
        return true;
    };
    for (int r = 0; r < cnt; ++r) {
        const CarSnap& cs = snaps[order[r]];
        TowerRow& tr = g_tower.rows[r];
        tr.slot = cs.slot;
        tr.pos = (!quali_sheet && (is_race_bit || is_f1tv_race) && has_native_pos && cs.pos >= 1 && cs.pos <= 22) ? cs.pos : (r + 1);
        tr.is_human = quali_sheet ? cs.is_human : (!tv_mode && cs.is_human);
        tr.is_dnf = quali_sheet ? (cs.best_ticks <= 0) : cs.is_dnf;
        tr.is_in_pit = !quali_sheet && !cs.is_dnf && cs.is_in_pit;
        tr.is_ahead = (!quali_sheet && !tv_mode && ref_idx >= 0) && (tr.pos < snaps[ref_idx].pos);
        read_driver_code((u32)cs.slot, (u32)cs.team_seat, tr.is_human && !tv_mode, tr.code);

        if (quali_sheet) {
            if (cs.best_ticks <= 0) {
                snprintf(tr.gap, sizeof(tr.gap), "--:--.---");
            } else if (r == 0 || p1_ticks <= 0) {
                snprintf(tr.gap, sizeof(tr.gap), "%s", fmt_lap_time(cs.best_ticks, dt).c_str());
            } else {
                const double gap_s = (double)(cs.best_ticks - p1_ticks) * (double)dt;
                snprintf(tr.gap, sizeof(tr.gap), "+%.3f", std::max(0.0, gap_s));
            }
        } else if (cs.is_dnf) {
            snprintf(tr.gap, sizeof(tr.gap), "OUT");
        } else if (ref_idx < 0 || cs.slot == ref_idx) {
            if (tv_mode)
                snprintf(tr.gap, sizeof(tr.gap), "LEADER");
            else if (cs.best_ticks > 0)
                snprintf(tr.gap, sizeof(tr.gap), "%s", fmt_lap_time(cs.best_ticks, dt).c_str());
            else
                snprintf(tr.gap, sizeof(tr.gap), "--:--.---");
        } else {
            const CarSnap& rs = snaps[ref_idx];
            const double lap_diff = cs.total_p - rs.total_p;
            if (std::abs(lap_diff) >= 1.0) {
                const int whole = (int)std::floor(std::abs(lap_diff));
                snprintf(tr.gap, sizeof(tr.gap), "%s%d %s", lap_diff > 0 ? "-" : "+", whole, whole == 1 ? "LAP" : "LAPS");
            } else {
                const int ref_cp = std::min(g_tower.last_cp[cs.slot], g_tower.last_cp[ref_idx]);
                const int max_cp = std::max(g_tower.last_cp[cs.slot], g_tower.last_cp[ref_idx]);
                if (ref_cp >= 0 && (max_cp - ref_cp) < TowerState::kCpRing) {
                    const u32 t_car = g_tower.cp_tick[cs.slot][ref_cp % TowerState::kCpRing];
                    const u32 t_ref = g_tower.cp_tick[ref_idx][ref_cp % TowerState::kCpRing];
                    double gap_s = (double)((s64)t_car - (s64)t_ref) * (double)dt;
                    if (tr.is_ahead && gap_s > 0.0) gap_s = -gap_s;
                    if (!tr.is_ahead && gap_s < 0.0) gap_s = -gap_s;
                    snprintf(tr.gap, sizeof(tr.gap), "%+.3f", gap_s);
                } else {
                    snprintf(tr.gap, sizeof(tr.gap), tr.is_ahead ? "-0.000" : "+0.000");
                }
            }
        }

        // Precompute To-Leader (gap to P1), Interval (gap to car immediately ahead) and Pit Stops count.
        if (cs.is_dnf && !quali_sheet) {
            snprintf(tr.leader_gap, sizeof(tr.leader_gap), "OUT");
            snprintf(tr.interval, sizeof(tr.interval), "OUT");
            snprintf(tr.stops, sizeof(tr.stops), "OUT");
        } else {
            if (quali_sheet) {
                snprintf(tr.leader_gap, sizeof(tr.leader_gap), "%s", tr.gap);
                snprintf(tr.stops, sizeof(tr.stops), "%s", tr.gap);
                if (cs.best_ticks <= 0) {
                    snprintf(tr.interval, sizeof(tr.interval), "--:--.---");
                } else if (r == 0) {
                    snprintf(tr.interval, sizeof(tr.interval), "%s", fmt_lap_time(cs.best_ticks, dt).c_str());
                } else {
                    const CarSnap& prev = snaps[order[r - 1]];
                    if (prev.best_ticks > 0) {
                        const double d_s = (double)(cs.best_ticks - prev.best_ticks) * (double)dt;
                        snprintf(tr.interval, sizeof(tr.interval), "+%.3f", std::max(0.0, d_s));
                    } else {
                        snprintf(tr.interval, sizeof(tr.interval), "--:--.---");
                    }
                }
            } else {
                snprintf(tr.stops, sizeof(tr.stops), "%u %s", (unsigned)cs.stops_done,
                         cs.stops_done == 1 ? "STOP" : "STOPS");
                if (r == 0) {
                    snprintf(tr.leader_gap, sizeof(tr.leader_gap), "LEADER");
                    snprintf(tr.interval, sizeof(tr.interval), "LEADER");
                    cum_leader_s = 0.0;
                    cum_leader_ok = true;
                } else {
                    const CarSnap& prev = snaps[order[r - 1]];
                    double int_s = 0.0;
                    bool int_ok = false;
                    const double lap_diff = prev.total_p - cs.total_p;
                    if (std::abs(lap_diff) >= 1.0) {
                        const int whole = (int)std::floor(std::abs(lap_diff));
                        snprintf(tr.interval, sizeof(tr.interval), "+%d %s", whole, whole == 1 ? "LAP" : "LAPS");
                        cum_leader_ok = false;
                    } else if (cp_gap_s(cs.slot, prev.slot, int_s)) {
                        snprintf(tr.interval, sizeof(tr.interval), "+%.3f", int_s);
                        int_ok = true;
                    } else {
                        snprintf(tr.interval, sizeof(tr.interval), "+0.000");
                    }

                    const CarSnap& p1 = snaps[order[0]];
                    const double p1_lap_diff = p1.total_p - cs.total_p;
                    double p1_s = 0.0;
                    if (std::abs(p1_lap_diff) >= 1.0) {
                        const int whole = (int)std::floor(std::abs(p1_lap_diff));
                        snprintf(tr.leader_gap, sizeof(tr.leader_gap), "+%d %s", whole, whole == 1 ? "LAP" : "LAPS");
                        cum_leader_ok = false;
                    } else if (cp_gap_s(cs.slot, p1.slot, p1_s)) {
                        snprintf(tr.leader_gap, sizeof(tr.leader_gap), "+%.3f", p1_s);
                        cum_leader_s = p1_s;
                        cum_leader_ok = true;
                    } else if (cum_leader_ok && int_ok) {
                        cum_leader_s += int_s;
                        snprintf(tr.leader_gap, sizeof(tr.leader_gap), "+%.3f", cum_leader_s);
                    } else {
                        snprintf(tr.leader_gap, sizeof(tr.leader_gap), "---");
                    }
                }
            }
        }
    }
}

}  // namespace
}  // namespace overlay

int replay_watched_slot();
bool replay_watch_slot(int slot);

namespace overlay {
namespace {

struct TowerUi {
    bool loaded = false;
    float scale = 1.0f;
    float x = 14.0f;
    float y = 10.0f;
    int gap_mode = 0;   // 0=Gap (player), 1=To leader, 2=Interval (car ahead), 3=Pit stops
    int max_rows = 22;  // 3..22 visible rows (vertical length without changing width/scale)
    int last_env_rows = -1; // last F1CE_TIMING_TOWER_ROWS seen (detects Launcher change back to All/22)
    bool prev_down = false;
    bool dragging_move = false;
    bool dragging_resize = false;
    bool dragging_rows = false;
    float drag_start_mx = 0.0f;
    float drag_start_my = 0.0f;
    float drag_start_x = 0.0f;
    float drag_start_y = 0.0f;
    float drag_start_scale = 1.0f;
    int drag_start_rows = 22;
    bool hover_grip = false;
    bool hover_bottom = false;
};
TowerUi g_tower_ui;

int env_tower_rows() {
    static const int v = [] {
        const char* e = getenv("F1CE_TIMING_TOWER_ROWS");
        if (!e || !*e) return 0;
        return std::clamp(atoi(e), 3, 22);
    }();
    return v;
}

void save_tower_config();

void load_tower_config() {
    if (g_tower_ui.loaded) return;
    g_tower_ui.loaded = true;
    int saved_env_rows = 0;
    FILE* f = fopen("timing_tower.ini", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            float fv = 0.0f;
            int iv = 0;
            if (sscanf(line, "x=%f", &fv) == 1 && std::isfinite(fv)) g_tower_ui.x = std::max(0.0f, fv);
            else if (sscanf(line, "y=%f", &fv) == 1 && std::isfinite(fv)) g_tower_ui.y = std::max(0.0f, fv);
            else if (sscanf(line, "scale=%f", &fv) == 1 && std::isfinite(fv)) g_tower_ui.scale = std::clamp(fv, 0.70f, 1.85f);
            else if (sscanf(line, "gap_mode=%d", &iv) == 1) g_tower_ui.gap_mode = std::clamp(iv, 0, 3);
            else if (sscanf(line, "max_rows=%d", &iv) == 1) g_tower_ui.max_rows = std::clamp(iv, 3, 22);
            else if (sscanf(line, "env_rows=%d", &iv) == 1) saved_env_rows = std::clamp(iv, 0, 22);
        }
        fclose(f);
    }
    const int er = env_tower_rows();
    g_tower_ui.last_env_rows = er;
    if (er != saved_env_rows) {
        g_tower_ui.max_rows = (er > 0) ? er : 22;
        save_tower_config();
    }
}

void save_tower_config() {
    FILE* f = fopen("timing_tower.ini", "w");
    if (!f) return;
    fprintf(f, "x=%.1f\ny=%.1f\nscale=%.3f\ngap_mode=%d\nmax_rows=%d\nenv_rows=%d\n",
            g_tower_ui.x, g_tower_ui.y, g_tower_ui.scale, g_tower_ui.gap_mode, g_tower_ui.max_rows,
            g_tower_ui.last_env_rows >= 0 ? g_tower_ui.last_env_rows : env_tower_rows());
    fclose(f);
}

// Selects a contiguous sliding window of g_tower.rows[] centered around the player (or watched driver in
// Replay/F1 TV) when max_rows < g_tower.count. Always continuous (no awkward position jumps).
int visible_tower_rows(int out_idx[22], int watched_slot) {
    const int total = std::clamp(g_tower.count, 0, 22);
    const int limit = std::clamp(g_tower_ui.max_rows, 3, 22);
    if (total <= limit) {
        for (int i = 0; i < total; ++i) out_idx[i] = i;
        return total;
    }
    int focus = -1;
    if (watched_slot >= 0) {
        for (int i = 0; i < total; ++i) {
            if (g_tower.rows[i].slot == watched_slot) { focus = i; break; }
        }
    }
    if (focus < 0) {
        for (int i = 0; i < total; ++i) {
            if (g_tower.rows[i].is_human) { focus = i; break; }
        }
    }
    int start = 0;
    if (focus >= 0) {
        start = std::clamp(focus - (limit / 2), 0, total - limit);
    }
    for (int i = 0; i < limit; ++i) out_idx[i] = start + i;
    return limit;
}

void tower_mouse(float W, float H) {
    load_tower_config();
    if (!g_tower.in_race || g_tower.count <= 0) {
        g_tower_ui.dragging_move = false;
        g_tower_ui.dragging_resize = false;
        g_tower_ui.dragging_rows = false;
        g_tower_ui.hover_grip = false;
        g_tower_ui.hover_bottom = false;
        g_tower_ui.prev_down = false;
        return;
    }
    const float S = std::min(W / 1280.0f, H / 720.0f);
    if (S <= 0.0f) return;
    int vis_idx[22];
    const int vis_count = visible_tower_rows(vis_idx, ::replay_watched_slot());
    const float sc = g_tower_ui.scale;
    const float row_px = 14.0f * sc * S;
    const float bw = 108.0f * sc * S;
    const float bh = row_px * vis_count;
    const float x0 = g_tower_ui.x * S;
    const float y0 = g_tower_ui.y * S;
    const float x1 = x0 + bw;
    const float y1 = y0 + bh;

    const host::MouseState m = host::mouse_state();
    const bool in = m.x >= 0.0f && m.y >= 0.0f;
    const bool down = in && ((m.buttons & 1) != 0);
    const float mx = m.x * W, my = m.y * H;

    const float grip = std::max(14.0f, 14.0f * S);
    const float edge = std::max(6.0f, 6.0f * S);
    const bool on_grip = in && mx >= (x1 - grip) && mx <= (x1 + 6.0f) && my >= (y1 - grip) && my <= (y1 + 6.0f);
    const bool on_bottom = !on_grip && in && mx >= x0 && mx < (x1 - grip) && my >= (y1 - edge) && my <= (y1 + edge);
    const bool on_box = in && mx >= x0 && mx <= x1 && my >= y0 && my <= y1;
    g_tower_ui.hover_grip = on_grip || g_tower_ui.dragging_resize;
    g_tower_ui.hover_bottom = on_bottom || g_tower_ui.dragging_rows;

    if (down && !g_tower_ui.prev_down) {
        if (on_grip) {
            g_tower_ui.dragging_resize = true;
            g_tower_ui.drag_start_mx = mx;
            g_tower_ui.drag_start_my = my;
            g_tower_ui.drag_start_scale = g_tower_ui.scale;
        } else if (on_bottom) {
            g_tower_ui.dragging_rows = true;
            g_tower_ui.drag_start_my = my;
            g_tower_ui.drag_start_rows = vis_count;
        } else if (on_box) {
            g_tower_ui.dragging_move = true;
            g_tower_ui.drag_start_mx = mx;
            g_tower_ui.drag_start_my = my;
            g_tower_ui.drag_start_x = g_tower_ui.x;
            g_tower_ui.drag_start_y = g_tower_ui.y;
        }
    } else if (!down) {
        if (g_tower_ui.dragging_move) {
            const float move_dist = std::hypot(mx - g_tower_ui.drag_start_mx, my - g_tower_ui.drag_start_my);
            const float gap_x0 = x0 + 56.0f * sc * S;
            if (move_dist < 4.0f && g_tower_ui.drag_start_mx >= gap_x0 && g_tower_ui.drag_start_mx <= x1) {
                g_tower_ui.gap_mode = (g_tower_ui.gap_mode + 1) % 4;
                save_tower_config();
                const char* mode_name = g_tower_ui.gap_mode == 0 ? "GAP (PLAYER)"
                                      : g_tower_ui.gap_mode == 1 ? "TO LEADER"
                                      : g_tower_ui.gap_mode == 2 ? "INTERVAL"
                                                                 : "PIT STOPS";
                char note[48];
                snprintf(note, sizeof(note), "Timing Tower: %s", mode_name);
                // g_m is already locked inside overlay::frame(); write directly to avoid self-deadlock.
                g_note = note;
                g_note_until = time_usec() + 1300000;
            } else if (move_dist < 4.0f && g_tower_ui.drag_start_mx >= x0 && g_tower_ui.drag_start_mx < gap_x0) {
                const int row_idx = (int)((g_tower_ui.drag_start_my - y0) / row_px);
                if (row_idx >= 0 && row_idx < vis_count) {
                    const TowerRow& tr = g_tower.rows[vis_idx[row_idx]];
                    if (::replay_watch_slot(tr.slot)) {
                        char note[48];
                        snprintf(note, sizeof(note), "Camera: %s", tr.code);
                        g_note = note;
                        g_note_until = time_usec() + 1200000;
                    }
                }
            } else if (move_dist >= 4.0f) {
                save_tower_config();
            }
        } else if (g_tower_ui.dragging_resize) {
            save_tower_config();
        } else if (g_tower_ui.dragging_rows) {
            save_tower_config();
            char note[48];
            if (g_tower_ui.max_rows >= g_tower.count)
                snprintf(note, sizeof(note), "Timing Tower: ALL (%d rows)", g_tower.count);
            else
                snprintf(note, sizeof(note), "Timing Tower: %d rows", g_tower_ui.max_rows);
            g_note = note;
            g_note_until = time_usec() + 1300000;
        }
        g_tower_ui.dragging_move = false;
        g_tower_ui.dragging_resize = false;
        g_tower_ui.dragging_rows = false;
    } else {
        if (g_tower_ui.dragging_resize) {
            const float dx = (mx - g_tower_ui.drag_start_mx) / (108.0f * S);
            const float dy = (my - g_tower_ui.drag_start_my) / ((14.0f * vis_count) * S);
            const float d = (std::abs(dx) >= std::abs(dy)) ? dx : dy;
            g_tower_ui.scale = std::clamp(g_tower_ui.drag_start_scale + d, 0.70f, 1.85f);
        } else if (g_tower_ui.dragging_rows) {
            const int delta = (int)std::lround((my - g_tower_ui.drag_start_my) / row_px);
            g_tower_ui.max_rows = std::clamp(g_tower_ui.drag_start_rows + delta, 3, std::max(3, g_tower.count));
        } else if (g_tower_ui.dragging_move) {
            const float max_x = std::max(0.0f, W / S - 108.0f * g_tower_ui.scale);
            const float max_y = std::max(0.0f, H / S - (14.0f * vis_count) * g_tower_ui.scale);
            g_tower_ui.x = std::clamp(g_tower_ui.drag_start_x + (mx - g_tower_ui.drag_start_mx) / S, 0.0f, max_x);
            g_tower_ui.y = std::clamp(g_tower_ui.drag_start_y + (my - g_tower_ui.drag_start_my) / S, 0.0f, max_y);
        }
    }
    g_tower_ui.prev_down = down;
}

void draw_timing_tower(ImDrawList* dl, float W, float H) {
    if (!g_tower.in_race || g_tower.count <= 0) return;
    const float S = std::min(W / 1280.0f, H / 720.0f);
    const float U = S * g_tower_ui.scale;
    const float row_h = 14.0f * U;
    const float pos_w = 20.0f * U;
    const float code_w = 36.0f * U;
    const float gap_w = 52.0f * U;
    const float bw = pos_w + code_w + gap_w;
    const float x0 = g_tower_ui.x * S, y0 = g_tower_ui.y * S;
    const float sz = 11.5f * U;
    const int watched_slot = ::replay_watched_slot();
    int vis_idx[22];
    const int vis_count = visible_tower_rows(vis_idx, watched_slot);

    for (int vr = 0; vr < vis_count; ++vr) {
        const TowerRow& tr = g_tower.rows[vis_idx[vr]];
        const float ry0 = y0 + vr * row_h;
        const float ry1 = ry0 + row_h;

        // Original F1CE 2006 TV timing palette — flat fills hit raster_tri()'s fast integer path
        // (avoids per-pixel barycentric float interpolation across ~136k pixels on every HUD update).
        const ImU32 pos_col = tr.is_human ? IM_COL32(244, 28, 8, 248) : IM_COL32(76, 86, 114, 242);
        const ImU32 code_col = IM_COL32(244, 245, 248, 248);

        ImU32 gap_col = IM_COL32(34, 36, 40, 246);
        ImU32 gap_txt = WHITE;
        if (tr.is_dnf) {
            gap_col = IM_COL32(48, 50, 56, 238);
            gap_txt = IM_COL32(180, 185, 195, 255);
        } else if (tr.is_in_pit) {
            gap_col = IM_COL32(22, 108, 174, 246);
            gap_txt = WHITE;
        } else if (g_tower_ui.gap_mode == 1 || g_tower_ui.gap_mode == 2) {
            if (tr.pos == 1) {
                gap_col = IM_COL32(0, 124, 0, 246);
            } else {
                gap_col = IM_COL32(244, 158, 4, 246);
                gap_txt = IM_COL32(14, 14, 16, 255);
            }
        } else if (g_tower_ui.gap_mode == 3) {
            // PIT STOPS mode: neutral dark charcoal for all active cars.
        } else if (!tr.is_human) {
            if (tr.is_ahead) {
                gap_col = IM_COL32(0, 124, 0, 246);
            } else {
                gap_col = IM_COL32(244, 158, 4, 246);
                gap_txt = IM_COL32(14, 14, 16, 255);
            }
        }

        dl->AddRectFilled(ImVec2(x0, ry0), ImVec2(x0 + pos_w, ry1), pos_col);
        dl->AddRectFilled(ImVec2(x0 + pos_w, ry0), ImVec2(x0 + pos_w + code_w, ry1), code_col);
        dl->AddRectFilled(ImVec2(x0 + pos_w + code_w, ry0), ImVec2(x0 + bw, ry1), gap_col);

        char pbuf[8];
        snprintf(pbuf, sizeof(pbuf), "%d", tr.pos);
        const float pw = text_w(F.medium, sz, pbuf);
        text(dl, F.medium, sz, ImVec2(x0 + (pos_w - pw) * 0.5f, ry0 + 1.5f * U), WHITE, pbuf);

        text(dl, F.medium, sz, ImVec2(x0 + pos_w + 4.0f * U, ry0 + 1.5f * U),
             IM_COL32(14, 16, 20, 255), tr.code);
        // Small camera/play marker on the watched driver while in replay/TV mode
        if (watched_slot >= 0 && tr.slot == watched_slot) {
            const float cx = x0 + pos_w + code_w - 6.0f * U;
            const float cy = (ry0 + ry1) * 0.5f;
            const float rr = 2.8f * U;
            dl->AddTriangleFilled(ImVec2(cx - rr * 0.7f, cy - rr),
                                  ImVec2(cx - rr * 0.7f, cy + rr),
                                  ImVec2(cx + rr * 1.1f, cy),
                                  IM_COL32(220, 28, 28, 255));
        }

        const char* right_txt = tr.is_in_pit ? "PIT"
                              : g_tower_ui.gap_mode == 1 ? tr.leader_gap
                              : g_tower_ui.gap_mode == 2 ? tr.interval
                              : g_tower_ui.gap_mode == 3 ? tr.stops
                                                         : tr.gap;
        const float gw = text_w(F.medium, sz, right_txt);
        text(dl, F.medium, sz, ImVec2(x0 + bw - 5.0f * U - gw, ry0 + 1.5f * U), gap_txt, right_txt);

        // Metallic silver horizontal highlight/divider between rows (matches native 2006 F1CE TV graphic)
        if (vr > 0) {
            dl->AddLine(ImVec2(x0, ry0), ImVec2(x0 + bw, ry0), IM_COL32(204, 210, 220, 232), 1.0f);
        }
        dl->AddLine(ImVec2(x0, ry1 - 1.0f), ImVec2(x0 + bw, ry1 - 1.0f), IM_COL32(126, 132, 144, 210), 1.0f);
    }
    const float y1 = y0 + vis_count * row_h;
    f1_frame(dl, ImVec2(x0, y0), ImVec2(x0 + bw, y1), U);

    // Subtle bottom-edge vertical row-count resize highlight on hover/drag
    if (g_tower_ui.hover_bottom) {
        dl->AddLine(ImVec2(x0 + 2.0f, y1 - 1.0f), ImVec2(x0 + bw - 12.0f * U, y1 - 1.0f),
                    IM_COL32(255, 255, 255, 230), std::max(1.8f, 1.8f * S));
    }

    // Subtle bottom-right resize grip (scales with resolution and tower scale; brightens on hover/drag)
    const ImU32 grip_col = g_tower_ui.hover_grip ? IM_COL32(255, 255, 255, 240) : IM_COL32(220, 224, 232, 150);
    const float g1 = 5.0f * U, g2 = 10.5f * U;
    const float g_thick = std::max(1.3f, 1.4f * S);
    dl->AddLine(ImVec2(x0 + bw - g1, y1 - 1.0f), ImVec2(x0 + bw - 1.0f, y1 - g1), grip_col, g_thick);
    dl->AddLine(ImVec2(x0 + bw - g2, y1 - 1.0f), ImVec2(x0 + bw - 1.0f, y1 - g2), grip_col, g_thick);
}

// ------------------------------------------------------------------ Steward / Penalty banner (hle_penalties.cpp)
PenaltyBanner g_pen;
std::atomic<bool> g_pen_active{false};
std::atomic<u64> g_pen_expires{0};

void draw_penalty_banner(ImDrawList* dl, float W, float H) {
    if (!g_pen.active || g_pen.title.empty()) return;
    const float S = std::min(W / 1280.0f, H / 720.0f);

    // 2006 F1 FIA Race Control two-bar header graphic (matches the game's Grand Prix title + subtitle banner)
    ImU32 hdr_top = IM_COL32(246, 247, 250, 244), hdr_bot = IM_COL32(210, 215, 224, 244);
    ImU32 title_col = IM_COL32(20, 23, 30, 255);
    ImU32 sub_top = IM_COL32(96, 104, 126, 236), sub_bot = IM_COL32(62, 68, 86, 240);
    ImU32 flag_col = IM_COL32(236, 192, 42, 255);
    bool dark_title = true;

    switch (g_pen.severity) {
        case PenaltySeverity::Info:
            flag_col = IM_COL32(165, 174, 190, 255);
            break;
        case PenaltySeverity::Warning:
            flag_col = IM_COL32(240, 196, 40, 255);   // FIA yellow warning flag
            break;
        case PenaltySeverity::FinalWarning:
            flag_col = IM_COL32(235, 118, 32, 255);   // FIA black-and-white / final warning
            sub_top = IM_COL32(82, 86, 102, 238);
            sub_bot = IM_COL32(50, 53, 66, 242);
            break;
        case PenaltySeverity::DriveThrough:
            hdr_top = IM_COL32(194, 40, 40, 244);     // Classic F1 crimson broadcast alert bar
            hdr_bot = IM_COL32(142, 24, 24, 246);
            title_col = WHITE;
            dark_title = false;
            sub_top = IM_COL32(42, 45, 54, 236);
            sub_bot = IM_COL32(20, 22, 28, 242);
            flag_col = IM_COL32(245, 245, 248, 255);
            break;
        case PenaltySeverity::Serving:
            hdr_top = IM_COL32(92, 116, 154, 242);
            hdr_bot = IM_COL32(60, 78, 110, 244);
            title_col = WHITE;
            dark_title = false;
            sub_top = IM_COL32(36, 40, 48, 234);
            sub_bot = IM_COL32(18, 20, 26, 240);
            flag_col = IM_COL32(110, 208, 242, 255);
            break;
        case PenaltySeverity::Served:
            flag_col = IM_COL32(72, 196, 102, 255);   // Green flag cleared
            break;
        case PenaltySeverity::BlackFlag:
            hdr_top = IM_COL32(36, 38, 44, 248);      // Solid FIA Black Flag header
            hdr_bot = IM_COL32(14, 15, 18, 250);
            title_col = WHITE;
            dark_title = false;
            sub_top = IM_COL32(158, 32, 32, 240);
            sub_bot = IM_COL32(114, 20, 20, 244);
            flag_col = IM_COL32(18, 18, 20, 255);
            break;
    }

    const float sz_t = 15.5f * S, sz_s = 13 * S;
    const float flag_w = 24 * S;
    const float tw = text_w(F.medium, sz_t, g_pen.title.c_str());
    const float sw = g_pen.subtitle.empty() ? 0.0f : text_w(F.medium, sz_s, g_pen.subtitle.c_str());
    const float bw = std::max(std::max(tw + flag_w + 26 * S, sw + 28 * S), 268 * S);
    const float hdr_h = 25 * S, sub_h = g_pen.subtitle.empty() ? 0.0f : 22 * S;
    const float bh = hdr_h + sub_h;
    const float x0 = (W - bw) * 0.5f, x1 = x0 + bw;
    const float y0 = 16 * S, y1 = y0 + bh;

    // Top bar (Title + FIA flag square on left)
    f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x1, y0 + hdr_h), hdr_top, hdr_bot);
    // Small crisp FIA status flag badge on the left of the header bar
    const float fx0 = x0 + 6 * S, fy0 = y0 + 5 * S, fx1 = x0 + flag_w - 4 * S, fy1 = y0 + hdr_h - 5 * S;
    if (g_pen.severity == PenaltySeverity::FinalWarning) {
        // Authentic FIA black-and-white diagonal unsportsmanlike-conduct warning flag!
        dl->AddTriangleFilled(ImVec2(fx0, fy0), ImVec2(fx1, fy0), ImVec2(fx0, fy1), IM_COL32(246, 246, 248, 255));
        dl->AddTriangleFilled(ImVec2(fx1, fy0), ImVec2(fx1, fy1), ImVec2(fx0, fy1), IM_COL32(22, 24, 28, 255));
    } else {
        dl->AddRectFilled(ImVec2(fx0, fy0), ImVec2(fx1, fy1), flag_col);
    }
    dl->AddRect(ImVec2(fx0, fy0), ImVec2(fx1, fy1),
                g_pen.severity == PenaltySeverity::BlackFlag ? IM_COL32(230, 232, 238, 220) : IM_COL32(24, 26, 32, 170),
                0.0f, 0, 1.0f);

    if (dark_title) {
        text(dl, F.medium, sz_t, ImVec2(x0 + flag_w + 6 * S, y0 + 4.5f * S), title_col, g_pen.title);
    } else {
        f1_shadow_text(dl, F.medium, sz_t, ImVec2(x0 + flag_w + 6 * S, y0 + 4.5f * S), title_col, g_pen.title, S);
    }

    // Bottom bar (Subtitle)
    if (!g_pen.subtitle.empty()) {
        f1_grad_rect(dl, ImVec2(x0, y0 + hdr_h), ImVec2(x1, y1), sub_top, sub_bot);
        dl->AddLine(ImVec2(x0, y0 + hdr_h), ImVec2(x1, y0 + hdr_h), IM_COL32(18, 20, 26, 210), 1.0f);
        f1_shadow_text(dl, F.medium, sz_s, ImVec2(x0 + 10 * S, y0 + hdr_h + 4 * S), IM_COL32(240, 242, 248, 255), g_pen.subtitle, S);
    }

    f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
}

// ------------------------------------------------------------------ On-track MFD (hle_mfd.cpp: 4-way Pit Tyre MFD)
MfdState g_mfd_ov;
std::atomic<bool> g_mfd_visible{false};
std::atomic<int> g_mfd_tyre_code{0};
std::atomic<u64> g_mfd_popup_until{0};
std::atomic<u64> g_mfd_aid_until{0};

ImU32 mfd_tyre_color(int code) {
    switch (code) {
        case 1: return IM_COL32(240, 242, 246, 255);   // HARD: crisp white
        case 2: return IM_COL32(246, 200, 56, 255);    // SOFT: F1 gold/yellow
        case 3: return IM_COL32(78, 206, 112, 255);    // INTER: green
        case 4: return IM_COL32(74, 168, 244, 255);    // WET: blue
        default: return IM_COL32(174, 182, 198, 255);  // AUTO: metallic silver
    }
}

void draw_mfd(ImDrawList* dl, float W, float H, u64 now, bool lap_on) {
    if (!g_mfd_ov.visible) return;
    const bool expanded = g_mfd_ov.popup_until_us != 0 && now < g_mfd_ov.popup_until_us;
    const bool pinned_tyre = g_mfd_ov.tyre_code != 0;
    const bool aid_toast = g_mfd_ov.aid_until_us != 0 && now < g_mfd_ov.aid_until_us && !g_mfd_ov.aid_tag.empty();
    if (!expanded && !pinned_tyre && !aid_toast) return;

    const float S = std::min(W / 1280.0f, H / 720.0f);
    const ImU32 GREEN = IM_COL32(124, 224, 138, 255);
    const ImU32 AMBER = IM_COL32(244, 198, 96, 255);
    const ImU32 CYAN = IM_COL32(126, 204, 248, 255);
    const ImU32 SILVER = IM_COL32(218, 222, 232, 255);
    const ImU32 tyre_col = mfd_tyre_color(g_mfd_ov.tyre_code);

    // Position on the right edge below the native lap timer (and below F4 Fastest Lap when active)
    const float bw = (expanded && g_mfd_ov.menu_mode) ? (224 * S) : (204 * S);
    const float x1 = W - 14 * S, x0 = x1 - bw;
    float cur_y = (lap_on ? g_right_top + 72.0f : g_right_top) * S;

    if (expanded && g_mfd_ov.menu_mode) {
        // Integrated 6-row 2006 F1 broadcast Car MFD (UP/DN select row, LT/RT adjust value)
        const float sz_hdr = 12.5f * S, sz_tag = 12.0f * S, sz_val = 13.5f * S, sz_note = 11.2f * S;
        const float hdr_h = 19 * S, row_h = 22 * S, cell_w = 52 * S;
        const float note_h = g_mfd_ov.note.empty() ? 0.0f : 18 * S;
        const float y0 = cur_y, y1 = y0 + hdr_h + row_h * 6 + note_h;

        // Header bar: 2006 FOM steel-blue metallic gradient
        f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x1, y0 + hdr_h), IM_COL32(108, 118, 144, 238), IM_COL32(72, 79, 100, 242));
        const float hw = text_w(F.medium, sz_hdr, "CAR MFD");
        f1_shadow_text(dl, F.medium, sz_hdr, ImVec2(x0 + (bw - hw) * 0.5f, y0 + 3 * S), WHITE, "CAR MFD", S);

        const char* tags[6] = {"PIT", "BIAS", "TC", "ABS", "FUEL", "WING"};
        const std::string vals[6] = {
            g_mfd_ov.tyre_label.empty() ? std::string("AUTO") : g_mfd_ov.tyre_label,
            g_mfd_ov.bias_label.empty() ? std::string("BAL") : g_mfd_ov.bias_label,
            g_mfd_ov.tc_label.empty() ? std::string("OFF") : g_mfd_ov.tc_label,
            g_mfd_ov.abs_on ? std::string("ON") : std::string("OFF"),
            g_mfd_ov.fuel_label.empty() ? std::string("AUTO") : g_mfd_ov.fuel_label,
            g_mfd_ov.wing_repair ? std::string("REPAIR") : std::string("AUTO"),
        };
        const ImU32 cols[6] = {
            tyre_col,
            CYAN,
            g_mfd_ov.tc_on ? GREEN : AMBER,
            g_mfd_ov.abs_on ? GREEN : AMBER,
            CYAN,
            g_mfd_ov.wing_repair ? AMBER : SILVER,
        };
        const int cur_row = std::clamp(g_mfd_ov.cursor, 0, 5);
        for (int i = 0; i < 6; i++) {
            const float ry0 = y0 + hdr_h + i * row_h;
            const float ry1 = ry0 + row_h;
            const bool sel = (i == cur_row);
            // Left label cell: metallic white when highlighted, steel-grey otherwise
            if (sel) f1_grad_rect(dl, ImVec2(x0, ry0), ImVec2(x0 + cell_w, ry1), IM_COL32(244, 246, 250, 246), IM_COL32(206, 211, 220, 246));
            else f1_grad_rect(dl, ImVec2(x0, ry0), ImVec2(x0 + cell_w, ry1), IM_COL32(118, 124, 138, 236), IM_COL32(84, 89, 102, 240));
            // Right value cell
            if (sel) f1_grad_rect(dl, ImVec2(x0 + cell_w, ry0), ImVec2(x1, ry1), IM_COL32(48, 56, 70, 242), IM_COL32(26, 30, 40, 246));
            else f1_grad_rect(dl, ImVec2(x0 + cell_w, ry0), ImVec2(x1, ry1), IM_COL32(28, 30, 36, 224), IM_COL32(12, 14, 18, 236));
            // Right accent stripe (compound color on PIT row, highlight color on selected row)
            dl->AddRectFilled(ImVec2(x1 - (sel ? 5.0f : 3.0f) * S, ry0 + 2 * S), ImVec2(x1 - 1 * S, ry1 - 2 * S),
                              (i == 0 || sel || (i == 5 && g_mfd_ov.wing_repair)) ? cols[i] : IM_COL32(76, 82, 98, 200));

            const float tw = text_w(F.medium, sz_tag, tags[i]);
            if (sel) text(dl, F.medium, sz_tag, ImVec2(x0 + (cell_w - tw) * 0.5f, ry0 + 5.0f * S), IM_COL32(22, 25, 32, 255), tags[i]);
            else f1_shadow_text(dl, F.medium, sz_tag, ImVec2(x0 + (cell_w - tw) * 0.5f, ry0 + 5.0f * S), WHITE, tags[i], S);

            f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + cell_w + 10 * S, ry0 + 3.5f * S), cols[i], vals[i], S);
            if (sel) {
                const float aw = text_w(F.medium, sz_note, "< >");
                f1_shadow_text(dl, F.medium, sz_note, ImVec2(x1 - 10 * S - aw, ry0 + 5.0f * S), WHITE, "< >", S);
            }
            dl->AddLine(ImVec2(x0, ry0), ImVec2(x1, ry0), IM_COL32(18, 20, 26, 210), 1.0f);
        }
        dl->AddLine(ImVec2(x0 + cell_w, y0 + hdr_h), ImVec2(x0 + cell_w, y0 + hdr_h + row_h * 6), IM_COL32(18, 20, 26, 200), 1.0f);

        if (!g_mfd_ov.note.empty()) {
            const float ny0 = y0 + hdr_h + row_h * 6;
            f1_grad_rect(dl, ImVec2(x0, ny0), ImVec2(x1, y1), IM_COL32(62, 68, 86, 236), IM_COL32(42, 46, 60, 240));
            dl->AddLine(ImVec2(x0, ny0), ImVec2(x1, ny0), IM_COL32(18, 20, 26, 210), 1.0f);
            const float nw = text_w(F.medium, sz_note, g_mfd_ov.note.c_str());
            f1_shadow_text(dl, F.medium, sz_note, ImVec2(x0 + (bw - nw) * 0.5f, ny0 + 3 * S), SILVER, g_mfd_ov.note, S);
        }
        f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
        cur_y = y1 + 6 * S;
    } else if (expanded) {
        // Expanded 4-way 2006 F1 broadcast Pit Tyre MFD card (UP=SOFT, DN=HARD, LT=INTER, RT=WET)
        const float sz_hdr = 12.5f * S, sz_dir = 12.0f * S, sz_val = 14.0f * S, sz_note = 11.5f * S;
        const float hdr_h = 19 * S, row_h = 21 * S, cell_w = 42 * S;
        const float note_h = g_mfd_ov.note.empty() ? 0.0f : 18 * S;
        const float y0 = cur_y, y1 = y0 + hdr_h + row_h * 4 + note_h;

        // Header bar: 2006 FOM steel-blue metallic gradient
        f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x1, y0 + hdr_h), IM_COL32(108, 118, 144, 238), IM_COL32(72, 79, 100, 242));
        const float hw = text_w(F.medium, sz_hdr, "PIT TYRES");
        f1_shadow_text(dl, F.medium, sz_hdr, ImVec2(x0 + (bw - hw) * 0.5f, y0 + 3 * S), WHITE, "PIT TYRES", S);

        struct TyreRow { int code; const char* dir; const char* name; };
        constexpr TyreRow rows[4] = {
            {2, "UP", "SOFT"},
            {1, "DN", "HARD"},
            {3, "LT", "INTER"},
            {4, "RT", "WET"},
        };
        for (int i = 0; i < 4; i++) {
            const float ry0 = y0 + hdr_h + i * row_h;
            const float ry1 = ry0 + row_h;
            const bool active = (g_mfd_ov.tyre_code == rows[i].code);
            const ImU32 col = mfd_tyre_color(rows[i].code);
            // Left direction cell: metallic white when selected, steel-grey otherwise
            if (active) f1_grad_rect(dl, ImVec2(x0, ry0), ImVec2(x0 + cell_w, ry1), IM_COL32(244, 246, 250, 244), IM_COL32(206, 211, 220, 244));
            else f1_grad_rect(dl, ImVec2(x0, ry0), ImVec2(x0 + cell_w, ry1), IM_COL32(118, 124, 138, 236), IM_COL32(84, 89, 102, 240));
            // Right compound cell
            if (active) f1_grad_rect(dl, ImVec2(x0 + cell_w, ry0), ImVec2(x1, ry1), IM_COL32(46, 52, 64, 238), IM_COL32(24, 27, 36, 244));
            else f1_grad_rect(dl, ImVec2(x0 + cell_w, ry0), ImVec2(x1, ry1), IM_COL32(28, 30, 36, 224), IM_COL32(12, 14, 18, 236));
            // Colored compound stripe on the right edge
            dl->AddRectFilled(ImVec2(x1 - (active ? 6.0f : 3.5f) * S, ry0 + 2 * S), ImVec2(x1 - 1 * S, ry1 - 2 * S), col);

            const float dw = text_w(F.medium, sz_dir, rows[i].dir);
            if (active) text(dl, F.medium, sz_dir, ImVec2(x0 + (cell_w - dw) * 0.5f, ry0 + 4.5f * S), IM_COL32(22, 25, 32, 255), rows[i].dir);
            else f1_shadow_text(dl, F.medium, sz_dir, ImVec2(x0 + (cell_w - dw) * 0.5f, ry0 + 4.5f * S), WHITE, rows[i].dir, S);

            f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + cell_w + 10 * S, ry0 + 3 * S), active ? col : SILVER, rows[i].name, S);
            if (active) {
                const float sw = text_w(F.medium, sz_note, "NEXT");
                f1_shadow_text(dl, F.medium, sz_note, ImVec2(x1 - 11 * S - sw, ry0 + 4.5f * S), col, "NEXT", S);
            }
            dl->AddLine(ImVec2(x0, ry0), ImVec2(x1, ry0), IM_COL32(18, 20, 26, 210), 1.0f);
        }
        dl->AddLine(ImVec2(x0 + cell_w, y0 + hdr_h), ImVec2(x0 + cell_w, y0 + hdr_h + row_h * 4), IM_COL32(18, 20, 26, 200), 1.0f);

        if (!g_mfd_ov.note.empty()) {
            const float ny0 = y0 + hdr_h + row_h * 4;
            f1_grad_rect(dl, ImVec2(x0, ny0), ImVec2(x1, y1), IM_COL32(62, 68, 86, 236), IM_COL32(42, 46, 60, 240));
            dl->AddLine(ImVec2(x0, ny0), ImVec2(x1, ny0), IM_COL32(18, 20, 26, 210), 1.0f);
            const float nw = text_w(F.medium, sz_note, g_mfd_ov.note.c_str());
            f1_shadow_text(dl, F.medium, sz_note, ImVec2(x0 + (bw - nw) * 0.5f, ny0 + 3 * S), SILVER, g_mfd_ov.note, S);
        }
        f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
        cur_y = y1 + 6 * S;
    } else if (pinned_tyre) {
        // Compact 1-row 2006 F1 reminder badge when a non-AUTO pit tyre is queued
        const float bh = 23 * S, tag_w = 64 * S;
        const float y0 = cur_y, y1 = y0 + bh;
        f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x0 + tag_w, y1), IM_COL32(242, 244, 248, 240), IM_COL32(204, 209, 218, 240));
        f1_grad_rect(dl, ImVec2(x0 + tag_w, y0), ImVec2(x1, y1), IM_COL32(30, 33, 40, 228), IM_COL32(14, 16, 20, 238));
        dl->AddRectFilled(ImVec2(x1 - 5 * S, y0 + 2 * S), ImVec2(x1 - 1 * S, y1 - 2 * S), tyre_col);
        dl->AddLine(ImVec2(x0 + tag_w, y0), ImVec2(x0 + tag_w, y1), IM_COL32(18, 20, 26, 200), 1.0f);

        const float sz_tag = 12.5f * S, sz_val = 14.5f * S;
        const float tw = text_w(F.medium, sz_tag, "NEXT PIT");
        text(dl, F.medium, sz_tag, ImVec2(x0 + (tag_w - tw) * 0.5f, y0 + 4.5f * S), IM_COL32(22, 25, 32, 255), "NEXT PIT");
        f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + tag_w + 10 * S, y0 + 3.5f * S), tyre_col, g_mfd_ov.tyre_label, S);
        f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
        cur_y = y1 + 6 * S;
    }

    if (aid_toast && !(expanded && g_mfd_ov.menu_mode)) {
        // Optional keyboard-only TC / ABS quick toast (F6 / F7)
        const float bh = 23 * S, tag_w = 48 * S;
        const float y0 = cur_y, y1 = y0 + bh;
        f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x0 + tag_w, y1), IM_COL32(242, 244, 248, 240), IM_COL32(204, 209, 218, 240));
        f1_grad_rect(dl, ImVec2(x0 + tag_w, y0), ImVec2(x1, y1), IM_COL32(30, 33, 40, 228), IM_COL32(14, 16, 20, 238));
        dl->AddLine(ImVec2(x0 + tag_w, y0), ImVec2(x0 + tag_w, y1), IM_COL32(18, 20, 26, 200), 1.0f);

        const float sz_tag = 12.5f * S, sz_val = 14.5f * S;
        const float tw = text_w(F.medium, sz_tag, g_mfd_ov.aid_tag.c_str());
        text(dl, F.medium, sz_tag, ImVec2(x0 + (tag_w - tw) * 0.5f, y0 + 4.5f * S), IM_COL32(22, 25, 32, 255), g_mfd_ov.aid_tag);
        f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + tag_w + 10 * S, y0 + 3.5f * S), g_mfd_ov.aid_green ? GREEN : AMBER, g_mfd_ov.aid_val, S);
        f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
    }
}

// ------------------------------------------------------------------ TV broadcast logo (F1CE_TV_LOGO)
// A PNG of TV_LOGOS (F1CE_TV_LOGOS_DIR) on the right of the interface, right-aligned with the game's lap timer: under it
// (the Fastest Lap pill and the MFD move down below the logo) or, with F1CE_TV_LOGO_POS=bottom, just above the rev
// counter. Shown while a session runs: the race clock ticks (not paused, not in the menus). It is fitted in a box of the
// interface's scale and resampled to its size on screen once, so the rasteriser copies it texel for pixel. Files over
// MAX_SIDE pixels a side or MAX_BYTES are refused (the launcher lists only the others).
constexpr int TV_LOGO_MAX_SIDE = 512;
constexpr u64 TV_LOGO_MAX_BYTES = 1024 * 1024;
struct TvLogo {
    bool tried = false;
    std::vector<u8> src;   // RGBA8, straight alpha
    int sw = 0, sh = 0;
    std::vector<u8> fit;   // src resampled to the size drawn
    SoftTex tex;
} g_tv;
const char* tv_logo_name() {
    static const char* e = getenv("F1CE_TV_LOGO");
    return e && *e ? e : nullptr;
}
bool tv_logo_bottom() {
    static const bool v = getenv("F1CE_TV_LOGO_POS") && !strcmp(getenv("F1CE_TV_LOGO_POS"), "bottom");
    return v;
}

void tv_logo_load() {
    g_tv.tried = true;
    std::string path = tv_logo_name();
    if (path.find_first_of("/\\") == std::string::npos) {   // a file name: in TV_LOGOS
        const char* dir = getenv("F1CE_TV_LOGOS_DIR");
        path = std::string(dir && *dir ? dir : "TV_LOGOS") + "/" + path;
    }
    if (path.size() < 4 || SDL_strcasecmp(path.c_str() + path.size() - 4, ".png")) path += ".png";
    size_t size = 0;
    void* data = SDL_LoadFile(path.c_str(), &size);
    if (!data) { LOG_W("overlay: TV logo %s: %s", path.c_str(), SDL_GetError()); return; }
    SDL_Surface* s = nullptr;
    if (size > TV_LOGO_MAX_BYTES) LOG_W("overlay: TV logo %s is %zu KB (at most %llu KB)", path.c_str(), size / 1024, TV_LOGO_MAX_BYTES / 1024);
    else if (size < 8 || memcmp(data, "\x89PNG\r\n\x1a\n", 8)) LOG_W("overlay: TV logo %s is not a PNG", path.c_str());
    else if (!(s = SDL_LoadPNG_IO(SDL_IOFromConstMem(data, size), true))) LOG_W("overlay: TV logo %s: %s", path.c_str(), SDL_GetError());
    SDL_free(data);
    if (!s) return;
    if (s->w > TV_LOGO_MAX_SIDE || s->h > TV_LOGO_MAX_SIDE)
        LOG_W("overlay: TV logo %s is %dx%d (at most %dx%d)", path.c_str(), s->w, s->h, TV_LOGO_MAX_SIDE, TV_LOGO_MAX_SIDE);
    else if (SDL_Surface* c = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32)) {
        g_tv.sw = c->w;
        g_tv.sh = c->h;
        g_tv.src.resize((size_t)c->w * c->h * 4);
        for (int y = 0; y < c->h; y++) memcpy(&g_tv.src[(size_t)y * c->w * 4], (const u8*)c->pixels + (size_t)y * c->pitch, (size_t)c->w * 4);
        SDL_DestroySurface(c);
        LOG_I("overlay: TV logo %s (%dx%d), %s right", path.c_str(), g_tv.sw, g_tv.sh, tv_logo_bottom() ? "bottom" : "top");
    }
    SDL_DestroySurface(s);
}

// src to w x h by area averaging (bilinear alone skips texels when shrinking), colours weighted by alpha so the
// transparent surroundings do not darken the edges
void tv_logo_fit(int w, int h) {
    g_tv.fit.assign((size_t)w * h * 4, 0);
    const double kx = (double)g_tv.sw / w, ky = (double)g_tv.sh / h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const double x0 = x * kx, x1 = x0 + kx, y0 = y * ky, y1 = y0 + ky;
            double acc[4] = {0, 0, 0, 0}, area = 0;
            for (int sy = (int)y0; sy < std::min((int)std::ceil(y1), g_tv.sh); sy++) {
                const double wy = std::min(y1, sy + 1.0) - std::max(y0, (double)sy);
                for (int sx = (int)x0; sx < std::min((int)std::ceil(x1), g_tv.sw); sx++) {
                    const double wt = wy * (std::min(x1, sx + 1.0) - std::max(x0, (double)sx));
                    const u8* p = &g_tv.src[((size_t)sy * g_tv.sw + sx) * 4];
                    const double a = p[3] * wt;
                    acc[0] += p[0] * a; acc[1] += p[1] * a; acc[2] += p[2] * a; acc[3] += a;
                    area += wt;
                }
            }
            u8* o = &g_tv.fit[((size_t)y * w + x) * 4];
            if (acc[3] > 0)
                for (int c = 0; c < 3; c++) o[c] = (u8)std::clamp(std::lround(acc[c] / acc[3]), 0l, 255l);
            o[3] = area > 0 ? (u8)std::clamp(std::lround(acc[3] / area), 0l, 255l) : 0;
        }
    g_tv.tex = {w, h, g_tv.fit.data()};
}

// the race clock went on lately (a session is running: not paused, not in the menus); a replay paused by the director
// stops the clock too but keeps the logo, like a paused TV broadcast (the game's pause menu still hides it)
bool tv_logo_live(u64 now) {
    static u32 last_tick = 0;
    static u64 moved_at = 0;
    if (!g_lap.in_session || !mem::readable(0x100DB35C, 4)) return false;
    const u32 tick = ld32(0x100DB35C);
    if (tick != last_tick || ::replay_paused()) { last_tick = tick; moved_at = now; }
    return moved_at && now - moved_at < 300000;
}

// at 1280x720: the box the logo is fitted in, the right edge of the game's lap timer, the logo's top under the timer
// (and under the TV MODE box of replays, y 73-101) and its bottom over the rev counter
constexpr float TV_BOX_W = 127.5f, TV_BOX_H = 54.4f, TV_RIGHT = 1216, TV_TOP = 112, TV_BOTTOM = 428;
float tv_logo_scale() { return std::min(TV_BOX_W / g_tv.sw, TV_BOX_H / g_tv.sh); }   // (at 1280x720)

void draw_tv_logo(ImDrawList* dl, float W, float H) {
    float hx, hy, hw, hh;
    rsx::hud_window_rect((u32)W, (u32)H, &hx, &hy, &hw, &hh);
    const float S = hh / 720.0f, k = tv_logo_scale() * S;
    const int w = std::max(1, (int)std::lround(g_tv.sw * k)), h = std::max(1, (int)std::lround(g_tv.sh * k));
    if (g_tv.tex.w != w || g_tv.tex.h != h) tv_logo_fit(w, h);
    const float x0 = std::round(hx + TV_RIGHT * S - w);
    const float y0 = std::round(tv_logo_bottom() ? hy + TV_BOTTOM * S - h : hy + TV_TOP * S);
    dl->AddImage((ImTextureID)(uintptr_t)&g_tv.tex, ImVec2(x0, y0), ImVec2(x0 + w, y0 + h));
}

// ------------------------------------------------------------------ frame
Target g_target;
std::unordered_map<ImTextureData*, SoftTex> g_texes;   // ImGui's textures (the font atlas): their pixels as ImGui keeps them
u64 g_hash = 0, g_image_serial = 0;

void imgui_init() {
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.BackendRendererName = "f1ce_soft";
    io.BackendFlags |= ImGuiBackendFlags_RendererHasTextures;
    auto add = [&](const unsigned char* data, unsigned size) {
        ImFontConfig c;
        c.FontDataOwnedByAtlas = false;
        return io.Fonts->AddFontFromMemoryTTF((void*)data, (int)size, 20.0f, &c);
    };
    F.black = add(font_black_italic, font_black_italic_size);
    F.semi = add(font_semibold_italic, font_semibold_italic_size);
    F.medium = add(font_medium, font_medium_size);
}
}  // namespace

void toggle_fps() {
    const bool now_on = !g_fps_on.load();
    g_fps_on.store(now_on);
    LOG_I("overlay: FPS counter %s", now_on ? "on" : "off");
}

void toggle_laptimes() {
    const bool now_on = !g_lap_on.load();
    g_lap_on.store(now_on);
    LOG_I("overlay: fastest lap overlay %s", now_on ? "on" : "off");
}

void toggle_timing_tower() {
    const int next = (g_tower_mode.load() + 1) % 3;
    g_tower_mode.store(next);
    const char* label = next == 0 ? "Timing Tower: OFF" : (next == 1 ? "Timing Tower: ON SECTOR" : "Timing Tower: ALWAYS ON");
    show_note(label);
    LOG_I("overlay: %s", label);
}

void set_cover(bool on) { g_cover = on; }

void show_note(const std::string& text, u64 duration_us) {
    std::lock_guard lk(g_m);
    g_note = text;
    g_note_until = time_usec() + duration_us;
}

void set_penalty_banner(const PenaltyBanner& b) {
    std::lock_guard lk(g_m);
    g_pen = b;
    g_pen_expires.store(b.expires_at_us);
    g_pen_active.store(b.active && !b.title.empty());
}

void set_mfd_state(const MfdState& s) {
    std::lock_guard lk(g_m);
    g_mfd_ov = s;
    g_mfd_tyre_code.store(s.tyre_code);
    g_mfd_popup_until.store(s.popup_until_us);
    g_mfd_aid_until.store(s.aid_until_us);
    g_mfd_visible.store(s.visible);
}

bool frame(u32 win_w, u32 win_h, Image* out) {
    static u64 last = 0;
    const u64 now = time_usec();
    g_last_frame = now;
    update_fps(now);
    sample_laptimes(now);
    sample_timing_tower(now);
    if (!win_w || !win_h) return false;
    const bool photo = photo::active() && g_photo_on.load();   // the race's own graphics rest
    if (g_bar_active.load() && now - g_bar_at.load() > 500000) {   // no update: the race loop was left (menus)
        std::lock_guard lk(g_m);
        g_bar = {};
        g_bar_active = false;
        g_bar_input = {};
    }
    const bool fps_on = g_fps_on.load() && !photo;
    const bool lap_on = g_lap_on.load() && g_lap.in_session && !photo;
    const u64 pen_exp = g_pen_expires.load();
    const bool pen_was_active = g_pen_active.load();
    bool pen_on = pen_was_active && g_lap.in_session && (!pen_exp || now < pen_exp);
    if (pen_was_active && (!g_lap.in_session || (pen_exp && now >= pen_exp))) {
        std::lock_guard lk(g_m);
        g_pen = {};
        g_pen_active = false;
        g_pen_expires = 0;
        pen_on = false;
    }
    const u64 mfd_until = g_mfd_popup_until.load();
    const u64 mfd_aid_until = g_mfd_aid_until.load();
    const bool mfd_vis = g_mfd_visible.load() && g_lap.in_session && !photo;
    const bool mfd_on = mfd_vis && ((mfd_until && now < mfd_until) || (mfd_aid_until && now < mfd_aid_until) || g_mfd_tyre_code.load() != 0);
    if (g_mfd_visible.load() && !g_lap.in_session) {
        std::lock_guard lk(g_m);
        g_mfd_ov = {};
        g_mfd_visible = false;
        g_mfd_tyre_code = 0;
        g_mfd_popup_until = 0;
        g_mfd_aid_until = 0;
    }
    const bool note_on = now < g_note_until.load();
    bool cover_on = g_cover.load();
    if (cover_on) {
        static u64 cover_since = 0;
        if (!cover_since) cover_since = now;
        if (now - cover_since > 40000000) cover_on = g_cover = false;
    }
    bool tv_on = tv_logo_name() && tv_logo_live(now) && !cover_on && !photo;
    if (tv_on && !g_tv.tried) tv_logo_load();
    tv_on = tv_on && !g_tv.src.empty();
    const bool speed_en = speed_mode() != 0;
    if (speed_en) update_speed(now);
    const bool speed_on = speed_en && g_speed.visible && !photo;
    pen_on = pen_on && !photo;
    const int tmode = g_tower_mode.load();
    const bool tower_on = !photo && g_tower.in_race && g_tower.count > 0 &&
                          (tmode == 2 || (tmode == 1 && now < g_tower.auto_until_us));
    if (!g_open.load() && !g_bar_active.load() && !photo && !fps_on && !lap_on && !speed_on && !tower_on && !pen_on && !mfd_on && !note_on && !cover_on && !tv_on)
        return false;
    std::lock_guard lk(g_m);
    static bool inited = false;
    bool dialog = g_open.load() && g_st.kind != Kind::None;
    if (dialog) {
        if (!inited) { imgui_init(); inited = true; }
        update(pressed(g_st.serial));
        dialog = g_st.kind != Kind::None;   // (answered)
    }
    bool show_bar = false;
    bool show_photo = false;
    if (!dialog && photo) {
        if (!inited) { imgui_init(); inited = true; }
        photo_mouse((float)win_w, (float)win_h);
        show_photo = g_photo.shown;
    }
    if (!dialog && !photo && g_bar_active.load()) {
        if (!inited) { imgui_init(); inited = true; }   // (the layout measures text)
        bar_mouse((float)win_w, (float)win_h);
        show_bar = bar_visible((float)win_w, (float)win_h);
    }
    if (!dialog && !show_bar && !show_photo && !fps_on && !lap_on && !speed_on && !tower_on && !pen_on && !mfd_on && !note_on && !cover_on && !tv_on) return false;
    if (!inited) { imgui_init(); inited = true; }
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)win_w, (float)win_h);
    io.DeltaTime = last && now > last ? std::min((now - last) / 1e6f, 0.25f) : 1.0f / 60.0f;
    last = now;
    ImGui::NewFrame();
    ImDrawList* dl = ImGui::GetForegroundDrawList();
    if (cover_on) ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), ImVec2((float)win_w, (float)win_h), IM_COL32_BLACK);
    g_right_top = tv_on && !tv_logo_bottom() ? TV_TOP + std::round(g_tv.sh * tv_logo_scale()) + 8 : 92;
    if (tv_on && !dialog && !(show_bar && tv_logo_bottom())) draw_tv_logo(dl, (float)win_w, (float)win_h);
    if (dialog) draw(dl, (float)win_w, (float)win_h);
    else if (show_bar) draw_bar(dl, (float)win_w, (float)win_h);
    else if (show_photo) draw_photo(dl, (float)win_w, (float)win_h);
    if (fps_on) draw_fps(dl, (float)win_w, (float)win_h);
    if (speed_on && !dialog) draw_speed(dl, (float)win_w, (float)win_h);
    if (lap_on && !dialog) draw_laptimes(dl, (float)win_w, (float)win_h);
    if (tower_on && !dialog) {
        tower_mouse((float)win_w, (float)win_h);
        draw_timing_tower(dl, (float)win_w, (float)win_h);
    }
    if (mfd_on && !dialog) draw_mfd(dl, (float)win_w, (float)win_h, now, lap_on);
    if (pen_on && !dialog) draw_penalty_banner(dl, (float)win_w, (float)win_h);
    if (note_on && !dialog) draw_note(dl, (float)win_w, (float)win_h);
    ImGui::Render();
    ImDrawData* dd = ImGui::GetDrawData();
    bool tex_changed = false;
    if (dd->Textures)
        for (ImTextureData* tex : *dd->Textures) {
            if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates) {
                SoftTex& st = g_texes[tex];
                st = {tex->Width, tex->Height, (const u8*)tex->Pixels};   // (RGBA32, ImGui's default format)
                tex->SetTexID((ImTextureID)(uintptr_t)&st);
                tex->SetStatus(ImTextureStatus_OK);
                tex_changed = true;
            } else if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames > 0) {
                g_texes.erase(tex);
                tex->SetTexID(ImTextureID_Invalid);
                tex->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    const u64 h = hash_draw_data(dd);
    if (h != g_hash || tex_changed || g_target.w != win_w || g_target.h != win_h) {
        g_target.w = win_w;
        g_target.h = win_h;
        g_target.px.resize((size_t)win_w * win_h);
        raster(g_target, dd);
        g_hash = h;
        g_image_serial++;
    }
    out->w = g_target.w;
    out->h = g_target.h;
    out->px = g_target.px.data();
    out->serial = g_image_serial;
    return true;
}

bool input_captured() {
    if (g_open.load()) return true;
    if (!g_captured.load()) return false;
    const host::PadState p = host::pad_state();
    const host::WheelInput w = host::wheel_input();
    if (p.digital1 || p.digital2 || (w.connected && w.buttons)) return true;
    g_captured = false;
    return false;
}

int save_list(SaveMode mode, const std::vector<SaveEntry>& entries, int focus) {
    State st;
    st.kind = Kind::List;
    st.mode = mode;
    st.items.resize(entries.size());
    for (size_t i = 0; i < entries.size(); i++) {
        Item& it = st.items[i];
        it.e = entries[i];
        decode_icon(it);
        it.when = format_time(it.e.mtime);
        it.size = format_size(it.e.size);
    }
    st.sel = std::clamp(focus, 0, std::max(0, (int)entries.size() - 1));
    return run(std::move(st));
}

bool message(const std::string& text) {
    State st;
    st.kind = Kind::Message;
    st.text = text;
    return run(std::move(st)) != UNAVAILABLE;
}

void set_replay_bar(const ReplayBar& bar) {
    std::lock_guard lk(g_m);
    g_bar = bar;
    g_bar_active = bar.active;
    g_bar_at = time_usec();
    if (!bar.active) g_bar_input = {};
}

void set_photo_panel(const PhotoPanel& p) {
    std::lock_guard lk(g_m);
    g_photo = p;
    if (!p.active) { g_photo_input = {}; g_pm = {}; }
    g_photo_on = p.active;
}
PhotoPanelInput take_photo_input() {
    std::lock_guard lk(g_m);
    const PhotoPanelInput in = g_photo_input;
    g_photo_input = {};
    g_photo_input.over = in.over;
    return in;
}

std::string driver_code(u32 entity) {
    const u32 tl = mem::readable(0x100DB3B8, 4) ? ld32(0x100DB3B8) : 0;
    if (!tl || !mem::readable(tl + 0x1AC8, 11 * 12) || !mem::readable(entity, 0x70)) return {};
    for (u32 t = 0; t < 11; t++)
        for (u32 s = 0; s < 2; s++) {
            if (ld32(tl + 0x1AC8 + t * 12 + s * 4) != entity) continue;
            char b[8] = {};
            read_driver_code(ld32(entity + 0x6C), t * 2 + s, (ld32(entity + 0x64) & 2) != 0, b);
            return b;
        }
    return {};
}

ReplayBarInput take_replay_input() {
    std::lock_guard lk(g_m);
    const ReplayBarInput in = g_bar_input;
    g_bar_input = {};
    return in;
}
}  // namespace overlay
