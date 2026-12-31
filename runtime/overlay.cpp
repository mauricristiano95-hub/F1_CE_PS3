// System dialogs over the game (overlay.h). Laid out with Dear ImGui's draw lists, rasterised here on the CPU (the
// renderers only blend the finished image), so OpenGL and Vulkan share one implementation. The dialog runs on the RSX
// thread, once per presented frame; the save threads wait for its answer.
#include "overlay.h"

bool is_f1tv_mode();
bool replay_or_tv();   // hle_replay.cpp: F1 TV or a replay on screen

#include "buttons.h"
#include "host.h"
#include "kernel.h"
#include "mods.h"
#include "photo.h"
#include "pit_state.h"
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
// ------------------------------------------------------------------ game memory addresses, offsets & UI helpers
namespace addr {
constexpr u32 kTimingListPtr       = 0x100DB3B8u;   // active race/session timing list pointer (tl)
constexpr u32 kFrameDtAddr         = 0x10041BA8u;   // simulation frame delta time (float, seconds)
constexpr u32 kSessionTickAddr     = 0x100DB35Cu;   // simulation tick counter
constexpr u32 kSettingsPtr         = 0x101108A4u;   // player settings struct pointer
constexpr u32 kEntrantTablePtr     = 0x708FACu;     // runtime entrant table (TOC)
constexpr u32 kCareerProfileFlag   = 0x70A94Cu;     // non-zero when a career profile is loaded
constexpr u32 kCareerProfilePtr    = 0x70A950u;     // loaded career profile struct pointer
constexpr u32 kMinValidPtr         = 0x10000u;
constexpr u32 kCareerDriverHash    = 0xA006D293u;   // driver id_hash for career player

constexpr int kTeamCount           = 11;
constexpr int kSeatsPerTeam        = 2;
constexpr int kMaxCars             = 22;
constexpr u32 kTeamStride          = 12u;
constexpr u32 kSeatStride          = 4u;

// Timing list (tl) offsets & session flags
constexpr u32 kTlTrackInfoOff      = 0x7F0u;
constexpr u32 kTlSessionFlagsOff   = 0x808u;        // 2056
constexpr u32 kTlWeatherPtrOff     = 0x80Cu;
constexpr u32 kTlTotalLapsOff      = 0x1A24u;
constexpr u32 kTlHumanSlotTableOff = 0x1A5Cu;
constexpr u32 kTlCarsTableOff      = 0x1AC8u;
constexpr u32 kWeatherWetnessOff   = 0x24u;

constexpr u64 kSFlagRaceBit         = 1ull << 61;
constexpr u64 kSFlagRaceSessionMask = 0xE000000000000000ull;
constexpr u64 kSFlagF1TvMask        = 0xF800000000000000ull;
constexpr u64 kSFlagF1TvValue       = 1ull << 59;

// Car entity offsets & status masks
constexpr u32 kCarPhysPtrOff        = 0x1Cu;        // 28
constexpr u32 kCarProgressOff       = 0x54u;
constexpr u32 kCarLapOff            = 0x5Cu;
constexpr u32 kCarPosOff            = 0x5Eu;
constexpr u32 kCarControlFlagsOff   = 0x64u;
constexpr u32 kCarHumanBit          = 2u;
constexpr u32 kCarStatusFlagsOff    = 0x68u;        // 104
constexpr u32 kCarDnfBit            = 0x08000000u;
constexpr u32 kCarFinishedOrDnfMask = 0x0C000000u;
constexpr u32 kCarSlotOff           = 0x6Cu;
constexpr u32 kCarStopsDoneOff      = 0x8Du;
constexpr u32 kCarBestLapOff        = 0xC8u;        // 0xC4 + 4
constexpr u32 kCarMinReadSize       = 0xCCu;

// Physics struct offsets
constexpr u32 kPhysSpeedMsOff       = 0x3C0u;
constexpr u32 kPhysTyreTypeOff      = 2489u;
constexpr u32 kPhysTyreCompoundOff  = 2490u;

// Settings / entrant / driver / career profile offsets
constexpr u32 kSettingsPlayerNameOff = 0x6A80u;
constexpr u32 kEntrantBasePtrOff     = 12u;
constexpr u32 kEntrantStride         = 0x510u;
constexpr u32 kEntrantDriverPtrOff   = 20u;
constexpr u32 kDriverPoolPtrOff      = 0xCu;
constexpr u32 kDriverIdHashOff       = 0xD8u;
constexpr u32 kDriverStrField3Char   = 0xF0u;
constexpr u32 kDriverStrFieldMid     = 0xECu;
constexpr u32 kDriverStrFieldFull    = 0xE8u;
constexpr u32 kProfileCodeOff1       = 0x3A8u;
constexpr u32 kProfileCodeOff2       = 0x3F1u;
constexpr u32 kProfileSurnameOff1    = 0x388u;
constexpr u32 kProfileSurnameOff2    = 0x3D1u;
}  // namespace addr

inline float ui_scale(float W, float H) { return std::min(W / 1280.0f, H / 720.0f); }
inline float snap_px(float v) { return std::floor(v + 0.5f); }

// ------------------------------------------------------------------ software rasteriser for ImGui draw data
constexpr int kTile = 64;   // raster()'s tiles
struct SoftTex { int w = 0, h = 0; const u8* px = nullptr; };   // RGBA8, straight alpha

struct Target {
    u32 w = 0, h = 0;
    std::vector<u32> px;   // premultiplied RGBA8
    std::vector<DirtyRect> dirty;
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
    // When all 3 vertices share the same UV (e.g. ImGui's 1x1 white pixel used by AddRectFilled /
    // AddRectFilledMultiColor), sample once outside the pixel loop instead of per-pixel bilinear filtering.
    bool per_pixel_tex = textured && !flat_uv;
    if (textured && flat_uv) {
        float s[4];
        sample(*tex, uv[0][0], uv[0][1], s);
        if (s[3] <= 0.0f) return;
        for (int i = 0; i < 3; i++)
            for (int ch = 0; ch < 4; ch++) c[i][ch] *= s[ch];
    }
    const float inv_area = 1.0f / (float)area;
    const s64 step0 = dy[0] * SUB, step1 = dy[1] * SUB, step2 = dy[2] * SUB;

    // Fast path 1: flat solid fill (no per-pixel texture, constant color).
    if (flat_col && !per_pixel_tex) {
        const float a = std::clamp(c[0][3], 0.0f, 1.0f);
        if (a <= 0.0f) return;
        const u32 fr = (u32)(std::clamp(c[0][0], 0.0f, 1.0f) * a * 255.0f + 0.5f);
        const u32 fg = (u32)(std::clamp(c[0][1], 0.0f, 1.0f) * a * 255.0f + 0.5f);
        const u32 fb = (u32)(std::clamp(c[0][2], 0.0f, 1.0f) * a * 255.0f + 0.5f);
        const u32 fa = (u32)(a * 255.0f + 0.5f);
        const u32 opaque_px = fr | (fg << 8) | (fb << 16) | (255u << 24);
        for (int y = miny; y <= maxy; y++) {
            const s64 py = y * SUB + SUB / 2, px = minx * SUB + SUB / 2;
            s64 e0 = edge(0, px, py), e1 = edge(1, px, py), e2 = edge(2, px, py);
            u32* row = &t.px[(size_t)y * t.w];
            if (fa == 255) {
                for (int x = minx; x <= maxx; x++, e0 -= step0, e1 -= step1, e2 -= step2) {
                    if (((e0 + bias[0]) | (e1 + bias[1]) | (e2 + bias[2])) >= 0) row[x] = opaque_px;
                }
            } else {
                for (int x = minx; x <= maxx; x++, e0 -= step0, e1 -= step1, e2 -= step2) {
                    if (((e0 + bias[0]) | (e1 + bias[1]) | (e2 + bias[2])) >= 0) blend(row[x], fr, fg, fb, fa);
                }
            }
        }
        return;
    }

    // Fast path 2: gradient fill without per-pixel texture (e.g. f1_grad_rect in TV Classification / Timing Tower).
    if (!per_pixel_tex) {
        const float dl0_dx = (float)(-step0) * inv_area;
        const float dl1_dx = (float)(-step1) * inv_area;
        const float dl2_dx = -(dl0_dx + dl1_dx);
        float dcol_dx[4];
        for (int i = 0; i < 4; i++) dcol_dx[i] = c[0][i] * dl0_dx + c[1][i] * dl1_dx + c[2][i] * dl2_dx;
        const bool vert_grad = std::abs(dcol_dx[0]) < 1e-6f && std::abs(dcol_dx[1]) < 1e-6f &&
                               std::abs(dcol_dx[2]) < 1e-6f && std::abs(dcol_dx[3]) < 1e-6f;
        for (int y = miny; y <= maxy; y++) {
            const s64 py = y * SUB + SUB / 2, px = minx * SUB + SUB / 2;
            s64 e0 = edge(0, px, py), e1 = edge(1, px, py), e2 = edge(2, px, py);
            const float l0 = (float)e0 * inv_area, l1 = (float)e1 * inv_area, l2 = 1.0f - l0 - l1;
            float col[4];
            for (int i = 0; i < 4; i++) col[i] = c[0][i] * l0 + c[1][i] * l1 + c[2][i] * l2;
            u32* row = &t.px[(size_t)y * t.w];
            if (vert_grad) {
                const float a = std::clamp(col[3], 0.0f, 1.0f);
                if (a <= 0.0f) continue;
                const u32 sr = (u32)(std::clamp(col[0], 0.0f, 1.0f) * a * 255.0f + 0.5f);
                const u32 sg = (u32)(std::clamp(col[1], 0.0f, 1.0f) * a * 255.0f + 0.5f);
                const u32 sb = (u32)(std::clamp(col[2], 0.0f, 1.0f) * a * 255.0f + 0.5f);
                const u32 sa = (u32)(a * 255.0f + 0.5f);
                for (int x = minx; x <= maxx; x++, e0 -= step0, e1 -= step1, e2 -= step2) {
                    if (((e0 + bias[0]) | (e1 + bias[1]) | (e2 + bias[2])) >= 0) blend(row[x], sr, sg, sb, sa);
                }
            } else {
                for (int x = minx; x <= maxx; x++, e0 -= step0, e1 -= step1, e2 -= step2,
                         col[0] += dcol_dx[0], col[1] += dcol_dx[1], col[2] += dcol_dx[2], col[3] += dcol_dx[3]) {
                    if (((e0 + bias[0]) | (e1 + bias[1]) | (e2 + bias[2])) < 0) continue;
                    const float a = std::clamp(col[3], 0.0f, 1.0f);
                    if (a <= 0.0f) continue;
                    blend(row[x], (u32)(std::clamp(col[0], 0.0f, 1.0f) * a * 255.0f + 0.5f),
                          (u32)(std::clamp(col[1], 0.0f, 1.0f) * a * 255.0f + 0.5f),
                          (u32)(std::clamp(col[2], 0.0f, 1.0f) * a * 255.0f + 0.5f), (u32)(a * 255.0f + 0.5f));
                }
            }
        }
        return;
    }

    // Fast path 3: flat-colored textured triangles (all text glyphs & tinted icons).
    if (flat_col) {
        const float cr = c[0][0], cg = c[0][1], cb = c[0][2], ca = c[0][3];
        if (ca <= 0.0f) return;
        const float dl0_dx = (float)(-step0) * inv_area;
        const float dl1_dx = (float)(-step1) * inv_area;
        const float dl2_dx = -(dl0_dx + dl1_dx);
        const float du_dx = uv[0][0] * dl0_dx + uv[1][0] * dl1_dx + uv[2][0] * dl2_dx;
        const float dv_dx = uv[0][1] * dl0_dx + uv[1][1] * dl1_dx + uv[2][1] * dl2_dx;
        for (int y = miny; y <= maxy; y++) {
            const s64 py = y * SUB + SUB / 2, px = minx * SUB + SUB / 2;
            s64 e0 = edge(0, px, py), e1 = edge(1, px, py), e2 = edge(2, px, py);
            const float l0 = (float)e0 * inv_area, l1 = (float)e1 * inv_area, l2 = 1.0f - l0 - l1;
            float u = uv[0][0] * l0 + uv[1][0] * l1 + uv[2][0] * l2;
            float vv = uv[0][1] * l0 + uv[1][1] * l1 + uv[2][1] * l2;
            u32* row = &t.px[(size_t)y * t.w];
            for (int x = minx; x <= maxx; x++, e0 -= step0, e1 -= step1, e2 -= step2, u += du_dx, vv += dv_dx) {
                if (((e0 + bias[0]) | (e1 + bias[1]) | (e2 + bias[2])) < 0) continue;
                float s[4];
                sample(*tex, u, vv, s);
                const float a = std::clamp(ca * s[3], 0.0f, 1.0f);
                if (a <= 0.0f) continue;
                blend(row[x], (u32)(std::clamp(cr * s[0], 0.0f, 1.0f) * a * 255.0f + 0.5f),
                      (u32)(std::clamp(cg * s[1], 0.0f, 1.0f) * a * 255.0f + 0.5f),
                      (u32)(std::clamp(cb * s[2], 0.0f, 1.0f) * a * 255.0f + 0.5f), (u32)(a * 255.0f + 0.5f));
            }
        }
        return;
    }

    // General path: per-vertex color gradient + per-pixel texture.
    for (int y = miny; y <= maxy; y++) {
        const s64 py = y * SUB + SUB / 2, px = minx * SUB + SUB / 2;
        s64 e[3] = {edge(0, px, py), edge(1, px, py), edge(2, px, py)};
        u32* row = &t.px[(size_t)y * t.w];
        for (int x = minx; x <= maxx; x++, e[0] -= step0, e[1] -= step1, e[2] -= step2) {
            if (((e[0] + bias[0]) | (e[1] + bias[1]) | (e[2] + bias[2])) < 0) continue;
            const float l0 = e[0] * inv_area, l1 = e[1] * inv_area, l2 = 1.0f - l0 - l1;
            float col[4];
            for (int i = 0; i < 4; i++) col[i] = c[0][i] * l0 + c[1][i] * l1 + c[2][i] * l2;
            float s[4];
            sample(*tex, uv[0][0] * l0 + uv[1][0] * l1 + uv[2][0] * l2, uv[0][1] * l0 + uv[1][1] * l1 + uv[2][1] * l2, s);
            for (int i = 0; i < 4; i++) col[i] *= s[i];
            const float a = std::clamp(col[3], 0.0f, 1.0f);
            if (a <= 0.0f) continue;
            blend(row[x], (u32)(std::clamp(col[0], 0.0f, 1.0f) * a * 255 + 0.5f), (u32)(std::clamp(col[1], 0.0f, 1.0f) * a * 255 + 0.5f),
                  (u32)(std::clamp(col[2], 0.0f, 1.0f) * a * 255 + 0.5f), (u32)(a * 255 + 0.5f));
        }
    }
}

// draws over what is in the target; dirty: the tiles touched, tw per row (may be null)
void raster_lists(Target& t, const ImDrawData* dd, u8* dirty, int tw) {
    constexpr int kTile = 64;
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
                if (dirty && bx0 <= bx1 && by0 <= by1) {
                    const int tx0 = bx0 / kTile, tx1 = bx1 / kTile;
                    const int ty0 = by0 / kTile, ty1 = by1 / kTile;
                    for (int ty = ty0; ty <= ty1; ++ty)
                        for (int tx = tx0; tx <= tx1; ++tx)
                            dirty[(size_t)ty * tw + tx] = 1;
                }
                raster_tri(t, v0, v1, v2, tex, cx0, cy0, cx1, cy1);
            }
        }
}

void raster_cmd(Target& t, const ImDrawList* dl, const ImDrawCmd& cmd, int tw, int kTile,
                std::vector<u8>& dirty_out, std::vector<u8>* upload_out) {
    if (cmd.UserCallback) return;
    const int cx0 = std::max(0, (int)std::floor(cmd.ClipRect.x)), cy0 = std::max(0, (int)std::floor(cmd.ClipRect.y));
    const int cx1 = std::min((int)t.w, (int)std::ceil(cmd.ClipRect.z)), cy1 = std::min((int)t.h, (int)std::ceil(cmd.ClipRect.w));
    if (cx0 >= cx1 || cy0 >= cy1) return;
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
                for (int tx = tx0; tx <= tx1; ++tx) {
                    const size_t ti = (size_t)ty * tw + tx;
                    dirty_out[ti] = 1;
                    if (upload_out) (*upload_out)[ti] = 1;
                }
        }
        raster_tri(t, v0, v1, v2, tex, cx0, cy0, cx1, cy1);
    }
}

// Two-layer dirty-tile rasteriser: slow overlays (Timing Tower, TV Classification, Fastest Lap, MFD, dialogs)
// live in `static_t` and are only re-rasterised when their own draw data changes; fast 60 Hz pills (Speedometer,
// FPS) composite on top of `static_t` into `out_t` by restoring & uploading only their ~4-6 tiles (~64 KB).
void raster_layered(Target& out_t, Target& static_t, const ImDrawData* dd, const ImDrawList* fg_dl,
                    int fast_cmd_start, bool static_changed) {
    constexpr int kTile = 64;
    static int s_tw = 0, s_th = 0, s_w = 0, s_h = 0;
    static std::vector<u8> s_static_dirty;
    static std::vector<u8> s_fast_dirty;
    static std::vector<u8> s_upload;
    const int tw = ((int)out_t.w + kTile - 1) / kTile;
    const int th = ((int)out_t.h + kTile - 1) / kTile;
    const bool resized = ((int)out_t.w != s_w || (int)out_t.h != s_h || tw != s_tw || th != s_th);
    out_t.dirty.clear();

    auto copy_tile = [&](int tx, int ty) {
        const int x0 = tx * kTile, x1 = std::min((int)out_t.w, x0 + kTile);
        const int y0 = ty * kTile, y1 = std::min((int)out_t.h, y0 + kTile);
        const size_t nbytes = (size_t)(x1 - x0) * sizeof(u32);
        for (int y = y0; y < y1; ++y)
            memcpy(&out_t.px[(size_t)y * out_t.w + x0], &static_t.px[(size_t)y * static_t.w + x0], nbytes);
    };
    auto clear_static_tile = [&](int tx, int ty) {
        const int x0 = tx * kTile, x1 = std::min((int)static_t.w, x0 + kTile);
        const int y0 = ty * kTile, y1 = std::min((int)static_t.h, y0 + kTile);
        const size_t nbytes = (size_t)(x1 - x0) * sizeof(u32);
        for (int y = y0; y < y1; ++y)
            memset(&static_t.px[(size_t)y * static_t.w + x0], 0, nbytes);
    };

    if (resized) {
        static_t.w = out_t.w;
        static_t.h = out_t.h;
        static_t.px.assign((size_t)out_t.w * out_t.h, 0u);
        std::fill(out_t.px.begin(), out_t.px.end(), 0u);
        s_w = (int)out_t.w;
        s_h = (int)out_t.h;
        s_tw = tw;
        s_th = th;
        s_static_dirty.assign((size_t)tw * th, 0);
        s_fast_dirty.assign((size_t)tw * th, 0);
        s_upload.assign((size_t)tw * th, 0);
        static_changed = true;
    } else {
        std::fill(s_upload.begin(), s_upload.end(), 0);
    }

    if (static_changed) {
        if (!resized) {
            for (int ty = 0; ty < th; ++ty)
                for (int tx = 0; tx < tw; ++tx) {
                    const size_t ti = (size_t)ty * tw + tx;
                    if (!s_static_dirty[ti]) continue;
                    s_static_dirty[ti] = 0;
                    s_upload[ti] = 1;
                    clear_static_tile(tx, ty);
                }
        }
        for (const ImDrawList* dl : dd->CmdLists) {
            const int end = (dl == fg_dl) ? std::min(fast_cmd_start, dl->CmdBuffer.Size) : dl->CmdBuffer.Size;
            for (int ci = 0; ci < end; ++ci)
                raster_cmd(static_t, dl, dl->CmdBuffer[ci], tw, kTile, s_static_dirty, &s_upload);
        }
        // Sync all touched static + previously-fast tiles from static_t -> out_t
        for (int ty = 0; ty < th; ++ty)
            for (int tx = 0; tx < tw; ++tx) {
                const size_t ti = (size_t)ty * tw + tx;
                if (s_upload[ti] || s_fast_dirty[ti]) {
                    s_upload[ti] = 1;
                    s_fast_dirty[ti] = 0;
                    copy_tile(tx, ty);
                }
            }
    } else {
        // Fast-only update: restore only the ~4-6 tiles previously touched by Speedometer/FPS from static_t.
        for (int ty = 0; ty < th; ++ty)
            for (int tx = 0; tx < tw; ++tx) {
                const size_t ti = (size_t)ty * tw + tx;
                if (!s_fast_dirty[ti]) continue;
                s_fast_dirty[ti] = 0;
                s_upload[ti] = 1;
                copy_tile(tx, ty);
            }
    }
    // Rasterise fast commands (Replay bar, FPS, Speedometer) on top of out_t.
    if (fg_dl) {
        for (int ci = fast_cmd_start; ci < fg_dl->CmdBuffer.Size; ++ci)
            raster_cmd(out_t, fg_dl, fg_dl->CmdBuffer[ci], tw, kTile, s_fast_dirty, &s_upload);
    }

    // Coalesce touched tiles into horizontal strips for partial GPU upload (leave empty on resize for full upload).
    if (!resized) {
        for (int ty = 0; ty < th; ++ty) {
            const u8* urow = s_upload.data() + (size_t)ty * tw;
            const u32 y0 = (u32)(ty * kTile);
            const u32 rh = (u32)(std::min((int)out_t.h, (int)y0 + kTile) - (int)y0);
            int tx = 0;
            while (tx < tw) {
                if (!urow[tx]) { ++tx; continue; }
                const int tx0 = tx;
                while (tx < tw && urow[tx]) ++tx;
                const u32 x0 = (u32)(tx0 * kTile);
                const u32 rw = (u32)(std::min((int)out_t.w, tx * kTile) - (int)x0);
                out_t.dirty.push_back({x0, y0, rw, rh});
            }
        }
    }
}

void mix_cmd_hash(u64& h, const ImDrawList* dl, const ImDrawCmd& cmd) {
    auto mix = [&](const void* p, size_t n) {
        const u8* b = (const u8*)p;
        for (size_t i = 0; i < n; i++) h = (h ^ b[i]) * 1099511628211ull;
    };
    const ImTextureID id = cmd.GetTexID();
    mix(&cmd.ClipRect, sizeof(cmd.ClipRect));
    mix(&id, sizeof(id));
    mix(&cmd.ElemCount, sizeof(cmd.ElemCount));
    if (cmd.ElemCount > 0) {
        const ImDrawIdx* idx = dl->IdxBuffer.Data + cmd.IdxOffset;
        mix(idx, (size_t)cmd.ElemCount * sizeof(ImDrawIdx));
        ImDrawIdx lo = idx[0], hi = idx[0];
        for (u32 i = 1; i < cmd.ElemCount; ++i) {
            if (idx[i] < lo) lo = idx[i];
            if (idx[i] > hi) hi = idx[i];
        }
        const ImDrawVert* vtx = dl->VtxBuffer.Data + cmd.VtxOffset;
        mix(vtx + lo, (size_t)(hi - lo + 1) * sizeof(ImDrawVert));
    }
}

void hash_draw_layers(const ImDrawData* dd, const ImDrawList* fg_dl, int fast_cmd_start, u64& h_static, u64& h_fast) {
    h_static = 1469598103934665603ull;
    h_fast = 1469598103934665603ull;
    for (const ImDrawList* dl : dd->CmdLists) {
        const int split = (dl == fg_dl) ? std::min(fast_cmd_start, dl->CmdBuffer.Size) : dl->CmdBuffer.Size;
        for (int ci = 0; ci < split; ++ci) mix_cmd_hash(h_static, dl, dl->CmdBuffer[ci]);
        for (int ci = split; ci < dl->CmdBuffer.Size; ++ci) mix_cmd_hash(h_fast, dl, dl->CmdBuffer[ci]);
    }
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

void finish_locked(int result) {   // requires g_m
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

void update_locked(const Buttons& b) {   // requires g_m
    State& s = g_st;
    if (b.up || b.down || b.left || b.right || b.ok || b.back)
        LOG_I("overlay: input%s%s%s%s%s%s at %.1f s", b.up ? " up" : "", b.down ? " down" : "", b.left ? " left" : "",
              b.right ? " right" : "", b.ok ? " ok" : "", b.back ? " back" : "", host::input_time());
    if (s.kind == Kind::Message) {
        if (b.ok || b.back) finish_locked(0);
        return;
    }
    const int n = (int)s.items.size();
    if (s.asking) {
        if (b.left || b.right || b.up || b.down) s.answer ^= 1;
        if (b.back) s.asking = false;
        else if (b.ok) {
            if (s.answer == 0) finish_locked(s.sel);
            else s.asking = false;
        }
        return;
    }
    if (b.up) s.sel = std::max(0, s.sel - 1);
    if (b.down) s.sel = std::min(n - 1, s.sel + 1);
    if (b.left) s.sel = std::max(0, s.sel - visible_rows);
    if (b.right) s.sel = std::min(n - 1, s.sel + visible_rows);
    if (b.back) { finish_locked(-1); return; }
    if (b.ok && n) {
        const Item& it = s.items[s.sel];
        if (s.mode == SaveMode::Delete || (s.mode == SaveMode::Save && !it.e.is_new)) {
            s.asking = true;
            s.answer = s.mode == SaveMode::Delete ? 1 : 0;   // (deleting defaults to "No")
        } else {
            finish_locked(s.sel);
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

// The keys of a hint: names between spaces, the pad controls among them ("CROSS", "L1") as the icons of the controller in
// use (buttons.h), the rest ("/", "MOUSE") as text. Drawn from x, centred on cy, for text of this size; returns the
// width (dl null: only measured).
float keys(ImDrawList* dl, float x, float cy, float size, ImU32 col, const char* names, glyphs::Style style) {
    static const struct { const char* name; inputcfg::Control c; } kControls[] = {
        {"CROSS", inputcfg::CROSS}, {"CIRCLE", inputcfg::CIRCLE}, {"SQUARE", inputcfg::SQUARE}, {"TRIANGLE", inputcfg::TRIANGLE},
        {"L1", inputcfg::L1}, {"R1", inputcfg::R1}, {"L2", inputcfg::L2}, {"R2", inputcfg::R2}, {"L3", inputcfg::L3},
        {"R3", inputcfg::R3}, {"SELECT", inputcfg::SELECT}, {"START", inputcfg::START}};
    const float x0 = x, gap = size * 0.25f;
    for (const char* p = names; *p;) {
        const char* e = strchr(p, ' ');
        const std::string word = e ? std::string(p, e) : std::string(p);
        p = e ? e + 1 : p + word.size();
        if (x > x0) x += gap;
        bool icon = false;
        for (const auto& k : kControls)
            if (word == k.name) {
                const glyphs::Glyph g = buttons::glyph(k.c, style);
                x += dl ? glyphs::draw_at(dl, F.black, F.semi, x, cy, size * 0.62f, g) : glyphs::width(F.semi, size * 0.62f, g);
                icon = true;
            }
        if (icon) continue;
        if (dl) text(dl, F.semi, size, ImVec2(x, std::floor(cy - size * 0.62f + 0.5f)), col, word);
        x += text_w(F.semi, size, word.c_str());
    }
    return x - x0;
}
// hints right-aligned at (right, cy): returns the left end
float hints(ImDrawList* dl, float right, float cy, float S, std::initializer_list<std::pair<const char*, const char*>> items) {
    const glyphs::Style style = buttons::style();
    float x = right;
    for (auto it = std::rbegin(items); it != std::rend(items); ++it) {
        const float tw = text_w(F.semi, 17 * S, it->second);
        x -= tw;
        text(dl, F.semi, 17 * S, ImVec2(x, cy - 11 * S), INK, it->second);
        x -= 8 * S + keys(nullptr, 0, cy, 19 * S, INK, it->first, style);
        keys(dl, x, cy, 19 * S, INK, it->first, style);
        x -= 20 * S;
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

void draw_dialog_locked(ImDrawList* dl, float W, float H) {   // requires g_m
    State& s = g_st;
    const float S = ui_scale(W, H);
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
    hints(dl, b.x - 30 * S, fy, S, {{"CROSS", "Select"}, {"CIRCLE", "Back"}});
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
    L.S = ui_scale(W, H);
    const float S = L.S, cw = 1280 * S, x0 = (W - cw) / 2;
    // (below the game's own replay captions: the driver's name box ends at y 630 of 720)
    L.y0 = snap_px(H - (H - 720 * S) / 2 - 76 * S);
    L.r1 = snap_px(L.y0 + 28 * S);
    L.r2 = snap_px(L.r1 + 4 * S);
    L.r3 = L.y1 = snap_px(L.r2 + 22 * S);
    L.l = snap_px(x0 + 40 * S);
    L.r = snap_px(x0 + cw - 40 * S);
    L.pl = snap_px(L.l + 38 * S);
    L.pr = snap_px(L.pl + 92 * S);
    L.dl = snap_px(L.r - 200 * S);
    // (a fixed width for the time code, so the timeline does not move with its digits)
    L.cr = snap_px(L.dl - 6 * S);
    L.cl = snap_px(L.cr - text_w(F.medium, 16 * S, "88:88.8 / 88:88.8") - 28 * S);
    L.ul = snap_px(L.pr + 6 * S);
    L.ur = snap_px(L.cl - 6 * S);
    L.tl = snap_px(L.ul + 16 * S);
    L.tr = snap_px(L.ur - 16 * S);
    L.ty = (L.y0 + L.r1) / 2;
    return L;
}
bool on_timeline(const BarLayout& L, float x, float y) {
    return x >= L.tl - 10 * L.S && x <= L.tr + 10 * L.S && std::fabs(y - L.ty) <= 14 * L.S;
}
bool on_play(const BarLayout& L, float x, float y) { return x >= L.l && x <= L.pl && y >= L.y0 && y <= L.r1; }
bool on_bar(const BarLayout& L, float x, float y) { return x >= L.l && x <= L.r && y >= L.y0 && y <= L.y1; }

// the mouse of this frame (requires g_m): presses and releases on the bar become g_bar_input
void bar_mouse_locked(float W, float H) {   // requires g_m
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
bool bar_visible_locked(float W, float H) {   // requires g_m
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

void draw_bar_locked(ImDrawList* dl, float W, float H) {   // requires g_m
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
    const glyphs::Style style = buttons::style();
    for (const auto& [key, what] : kHints) {
        hx += keys(dl, hx, hy, hs, WHITE, key, style) + 6 * S;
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
    int first = 0;                 // the first row shown, of more than fit
} g_pm;   // (g_m)
constexpr int kPhotoRows = 14;     // shown at most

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
PhotoLayout photo_layout_locked(float W, float H) {   // requires g_m
    PhotoLayout L;
    L.S = ui_scale(W, H);
    const float S = L.S;
    L.x1 = snap_px((W + 1280 * S) / 2 - 28 * S);
    L.x0 = snap_px(L.x1 - 372 * S);
    L.y0 = snap_px((H - 720 * S) / 2 + 96 * S);
    L.tabs0 = snap_px(L.y0 + 32 * S);
    L.tabs1 = snap_px(L.tabs0 + 24 * S);
    L.row0 = snap_px(L.tabs1 + 6 * S);
    L.rowh = snap_px(29 * S);
    L.vx = snap_px(L.x0 + 158 * S);
    L.sx0 = snap_px(L.vx + 12 * S);
    L.sx1 = snap_px(L.x1 - 12 * S);
    L.foot = L.row0 + L.rowh * (float)std::clamp((int)g_photo.rows.size(), 7, kPhotoRows) + snap_px(4 * S);
    return L;
}

void photo_mouse_locked(float W, float H) {   // requires g_m
    const host::MouseState m = host::mouse_state();
    const PhotoLayout L = photo_layout_locked(W, H);
    const bool in = m.x >= 0, down = in && (m.buttons & 1);
    const float x = m.x * W, y = m.y * H;
    const int n = (int)g_photo.rows.size(), shown = std::min(n, kPhotoRows);
    if (g_photo.sel < g_pm.first) g_pm.first = g_photo.sel;
    if (g_photo.sel >= g_pm.first + shown) g_pm.first = g_photo.sel - shown + 1;
    g_pm.first = std::clamp(g_pm.first, 0, n - shown);
    const int tabs = (int)g_photo.tabs.size();
    const bool over = g_photo.shown && in && x >= L.x0 && x <= L.x1 && y >= L.y0 && y <= L.foot + 120 * L.S;
    auto slide = [&](int row) {
        g_photo_input.row = row;
        g_photo_input.frac = std::clamp((x - L.sx0) / (L.sx1 - L.sx0), 0.0f, 1.0f);
    };
    if (down && !g_pm.down && over) {
        if (y >= L.tabs0 && y < L.tabs1) g_photo_input.tab = std::clamp((int)((x - L.x0) * tabs / (L.x1 - L.x0)), 0, tabs - 1);
        const int at = y >= L.row0 ? (int)((y - L.row0) / L.rowh) : -1, row = at + g_pm.first;
        if (at >= 0 && at < shown) {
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

void draw_photo_locked(ImDrawList* dl, float W, float H) {   // requires g_m
    const PhotoPanel& p = g_photo;
    if (!p.shown) return;
    const PhotoLayout L = photo_layout_locked(W, H);
    const float S = L.S;
    const ImU32 INKC = IM_COL32(26, 26, 26, 255), SOFT = IM_COL32(176, 176, 176, 255), HOT = IM_COL32(255, 51, 51, 255);
    // title, with what the picture is doing
    cell_light(dl, L.x0, L.y0, L.x1, snap_px(L.y0 + 28 * S), S);
    band(dl, L.x0, L.x0 + snap_px(5 * S), L.y0, snap_px(L.y0 + 28 * S), IM_COL32(211, 47, 47, 255));
    cap_text(dl, 19 * S, L.x0 + 16 * S, L.y0 + 14 * S, INKC, p.environment ? "ENVIRONMENT MODE" : "PHOTO MODE", S);
    const std::string state = p.environment ? (p.saved ? "SAVED" : "NOT SAVED") : p.capturing ? "TAKING THE PHOTO" : p.progress >= 1 ? "READY" : p.progress > 0 ? "EXPOSING" : "LIVE VIEW";
    cap_text(dl, 14 * S, L.x1 - 12 * S - cap_w(14 * S, state, S), L.y0 + 14 * S, p.progress >= 1 || p.capturing || (p.environment && !p.saved) ? IM_COL32(211, 47, 47, 255) : IM_COL32(110, 110, 110, 255), state, S);
    // tabs
    const int nt = (int)p.tabs.size();
    for (int i = 0; i < nt; i++) {
        const float a = L.tab_x(i, nt), b = L.tab_x(i + 1, nt) - (i + 1 < nt ? snap_px(2 * S) : 0);
        if (i == p.tab) cell_slate(dl, a, L.tabs0, b, L.tabs1, S);
        else cell_dark(dl, a, L.tabs0, b, L.tabs1, S);
        cap_text(dl, 14 * S, (a + b - cap_w(14 * S, p.tabs[i], S)) / 2, (L.tabs0 + L.tabs1) / 2, i == p.tab ? WHITE : SOFT, p.tabs[i], S);
    }
    // rows
    const int nr = (int)p.rows.size(), shown = std::min(nr, kPhotoRows), first = std::clamp(g_pm.first, 0, nr - shown);
    if (shown < nr) {   // where in the list
        const float h = L.rowh * shown - snap_px(2 * S), x = L.x1 + snap_px(3 * S), w = snap_px(3 * S);
        band(dl, x, x + w, L.row0, L.row0 + h, IM_COL32(38, 38, 38, 240));
        band(dl, x, x + w, snap_px(L.row0 + h * first / nr), snap_px(L.row0 + h * (first + shown) / nr), HOT);
    }
    for (int i = first; i < first + shown; i++) {
        const PhotoPanel::Row& r = p.rows[i];
        const float a = L.row_y(i - first), b = a + L.rowh - snap_px(2 * S), cy = (a + b) / 2;
        const bool sel = i == p.sel;
        if (sel) cell_light(dl, L.x0, a, L.x1, b, S);
        else cell_dark(dl, L.x0, a, L.x1, b, S);
        if (sel) band(dl, L.x0, L.x0 + snap_px(4 * S), a, b, IM_COL32(211, 47, 47, 255));
        const ImU32 ink = sel ? INKC : WHITE;
        if (r.action) {
            cap_text(dl, 15 * S, (L.x0 + L.x1 - cap_w(15 * S, r.name, S)) / 2, cy, ink, r.name, S);
            continue;
        }
        cap_text(dl, 15 * S, L.x0 + 14 * S, cy, ink, r.name, S);
        if (r.frac >= 0) {   // slider under the value
            const float ty = snap_px(b - 7 * S), th = std::max(2.0f, snap_px(2.5f * S)), k = snap_px(L.sx0 + (L.sx1 - L.sx0) * std::clamp(r.frac, 0.0f, 1.0f));
            cap_text(dl, 14 * S, (L.vx + L.x1 - cap_w(14 * S, r.value, S)) / 2, cy - 4 * S, ink, r.value, S);
            band(dl, L.sx0, L.sx1, ty, ty + th, sel ? IM_COL32(150, 150, 150, 255) : IM_COL32(100, 100, 100, 255));
            band(dl, L.sx0, k, ty, ty + th, HOT);
            band(dl, k - snap_px(2 * S), k + snap_px(2 * S), ty - snap_px(3 * S), ty + th + snap_px(3 * S), ink);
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
    band(dl, L.x0, L.x1, y, y + snap_px(4 * S), IM_COL32(38, 38, 38, 240));
    band(dl, L.x0, snap_px(L.x0 + (L.x1 - L.x0) * p.progress), y, y + snap_px(4 * S), HOT);
    y += snap_px(8 * S);
    static const std::pair<const char*, const char*> kPad[] = {
        {"SQUARE", "take photo"}, {"TRIANGLE", "hide panel"}, {"CIRCLE", "exit"},     {"L1 / R1", "tab"},
        {"STICKS", "move, look"}, {"L2 / R2", "down, up"},    {"L3", "move faster"}, {"R3", "level, no zoom"},
        {"SELECT", "next car"}};
    static const std::pair<const char*, const char*> kKeys[] = {
        {"SPACE", "take photo"}, {"H", "hide panel"},      {"ESC", "exit"},     {"TAB", "tab"},
        {"W A S D", "move"},     {"Q E", "down, up"},      {"SHIFT", "faster"}, {"R", "level, no zoom"},
        {"F", "next car"},       {"MOUSE DRAG", "look"},   {"WHEEL", "zoom"}};
    static const std::pair<const char*, const char*> kEnvPad[] = {
        {"SQUARE", "reset value"}, {"TRIANGLE", "hide panel"}, {"CIRCLE", "exit"}, {"L1 / R1", "tab"},
        {"SELECT", "next camera"}, {"R STICK", "turn chase cam"}};
    static const std::pair<const char*, const char*> kEnvKeys[] = {
        {"R", "reset value"}, {"H", "hide panel"}, {"ESC", "exit"}, {"TAB", "tab"}, {"F", "next camera"}, {"WHEEL", "scroll"}};
    // (the keyboard's keys are fixed here, not the bindings: PK_* in host_sdl.cpp)
    const bool kb = buttons::forced() ? buttons::style() == glyphs::KEYBOARD : p.keyboard;
    const glyphs::Style style = buttons::pad_style();
    const auto* hint = p.environment ? kb ? kEnvKeys : kEnvPad : kb ? kKeys : kPad;
    const int nh = (int)(p.environment ? kb ? std::size(kEnvKeys) : std::size(kEnvPad) : kb ? std::size(kKeys) : std::size(kPad)), lines = (nh + 1) / 2;
    const float hs = 13 * S, lh = 17 * S, y1 = snap_px(y + lines * lh + 8 * S);
    cell_dark(dl, L.x0, y, L.x1, y1, S);
    for (int i = 0; i < nh; i++) {
        float hx = i % 2 ? (L.x0 + L.x1) / 2 + 4 * S : L.x0 + 12 * S;
        const float hy = y + 4 * S + lh * (i / 2 + 0.5f);
        if (kb) {
            cap_text(dl, hs, hx, hy, WHITE, hint[i].first, S);
            hx += cap_w(hs, hint[i].first, S) + 6 * S;
        } else {
            hx += keys(dl, hx, hy, hs, WHITE, hint[i].first, style) + 6 * S;
        }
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

void show_note_locked(const std::string& text, u64 duration_us = 2000000) {   // requires g_m
    g_note = text;
    g_note_until = time_usec() + duration_us;
}

void draw_note_locked(ImDrawList* dl, float W, float H) {   // requires g_m
    const float S = ui_scale(W, H);
    const float sz = 16 * S, tw = text_w(F.medium, sz, g_note.c_str());
    const float x0 = (W - tw) * 0.5f - 12 * S, x1 = (W + tw) * 0.5f + 12 * S, y0 = 14 * S, y1 = y0 + 26 * S;
    f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x1, y1), IM_COL32(34, 37, 44, 228), IM_COL32(14, 16, 20, 238));
    f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
    text(dl, F.medium, sz, ImVec2(x0 + 12 * S, y0 + 5 * S), IM_COL32(255, 255, 255, 255), g_note);
}

void draw_fps(ImDrawList* dl, float W, float H) {
    const float S = ui_scale(W, H);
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
    if (!mem::readable(addr::kTimingListPtr, 4) || !mem::readable(addr::kFrameDtAddr, 4)) {
        g_speed = cur;
        return;
    }
    const u32 tl = ld32(addr::kTimingListPtr);
    if (!tl || !mem::readable(tl + addr::kTlCarsTableOff, addr::kTeamCount * addr::kTeamStride)) {
        g_speed = cur;
        return;
    }
    const float dt = std::bit_cast<float>(ld32(addr::kFrameDtAddr));
    if (!(dt > 0.005f && dt < 0.05f)) {
        g_speed = cur;
        return;
    }
    for (int t = 0; t < addr::kTeamCount; t++) {
        for (int s = 0; s < addr::kSeatsPerTeam; s++) {
            const u32 car = ld32(tl + addr::kTlCarsTableOff + (u32)(t * addr::kTeamStride + s * addr::kSeatStride));
            if (!car || !mem::readable(car + 0x70, 4)) continue;
            bool is_human = (ld32(car + addr::kCarControlFlagsOff) & addr::kCarHumanBit) != 0;
            if (!is_human) {
                const u32 slot = ld32(car + addr::kCarSlotOff);
                if (slot < (u32)addr::kMaxCars && mem::readable(tl + addr::kTlHumanSlotTableOff + 4 * slot, 4) && ld32(tl + addr::kTlHumanSlotTableOff + 4 * slot) == 0)
                    is_human = true;
            }
            if (!is_human) continue;
            if ((ld32(car + addr::kCarStatusFlagsOff) & addr::kCarFinishedOrDnfMask) != 0) break; // finished or DNF
            const u32 phys = mem::readable(car + addr::kCarPhysPtrOff, 4) ? ld32(car + addr::kCarPhysPtrOff) : 0;
            if (!phys || !mem::readable(phys + addr::kPhysSpeedMsOff, 4)) break;
            const float spd_ms = std::bit_cast<float>(ld32(phys + addr::kPhysSpeedMsOff));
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
    const float S = ui_scale(W, H);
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
    if (!mem::readable(addr::kTimingListPtr, 4) || !mem::readable(addr::kFrameDtAddr, 4)) {
        g_lap = cur;
        return;
    }
    const u32 tl = ld32(addr::kTimingListPtr);
    if (!tl || !mem::readable(tl + addr::kTlTrackInfoOff, 4) || !mem::readable(tl + addr::kTlCarsTableOff, addr::kTeamCount * addr::kTeamStride)) {
        g_lap = cur;
        return;
    }
    const u32 ti = ld32(tl + addr::kTlTrackInfoOff);
    if (!ti || !mem::readable(ti, 0x20)) {
        g_lap = cur;
        return;
    }
    const float dt = std::bit_cast<float>(ld32(addr::kFrameDtAddr));
    if (!(dt > 0.005f && dt < 0.05f)) {
        g_lap = cur;
        return;
    }
    cur.in_session = true;
    cur.dt = dt;
    if (mem::readable(tl + addr::kTlWeatherPtrOff, 4)) {
        const u32 w = ld32(tl + addr::kTlWeatherPtrOff);
        if (w && mem::readable(w + addr::kWeatherWetnessOff, 4))
            cur.wetness = std::clamp(std::bit_cast<float>(ld32(w + addr::kWeatherWetnessOff)), 0.0f, 1.0f);
    }

    for (int t = 0; t < addr::kTeamCount; t++) {
        for (int s = 0; s < addr::kSeatsPerTeam; s++) {
            const u32 car = ld32(tl + addr::kTlCarsTableOff + (u32)(t * addr::kTeamStride + s * addr::kSeatStride));
            if (!car || !mem::readable(car + addr::kCarMinReadSize, 4)) continue;
            // Opt-in benchmark trace of consecutive lap crossings. Kept separate
            // from the fastest-lap display so averages can include ordinary laps.
            if (getenv("F1CE_TIMING_LOG")) {
                struct Crossing { u32 car = 0, tick = 0; int lap = 0; };
                static Crossing crossings[addr::kMaxCars];
                Crossing& previous = crossings[t * addr::kSeatsPerTeam + s];
                const int lap = (s16)ld16(car + addr::kCarLapOff);
                const u32 tick = ld32(addr::kSessionTickAddr);
                if (previous.car != car || lap < previous.lap || tick < previous.tick)
                    previous = {car, tick, lap};
                if (lap != previous.lap) {
                    if (lap == previous.lap + 1 && previous.lap >= 2) {
                        const u32 phys = ld32(car + addr::kCarPhysPtrOff);
                        const int type = phys ? ld8(phys + addr::kPhysTyreTypeOff) : -1;
                        const int compound = phys ? ld8(phys + addr::kPhysTyreCompoundOff) : -1;
                        LOG_I("timing: team=%d seat=%d lap=%d seconds=%.3f wet=%.3f type=%d compound=%d status=%08x best=%d",
                              t, s, previous.lap, (tick - previous.tick) * dt, cur.wetness,
                              type, compound, ld32(car + addr::kCarStatusFlagsOff), (s16)ld16(car + addr::kCarBestLapOff));
                    }
                    previous = {car, tick, lap};
                }
            }
            const s16 best = (s16)ld16(car + addr::kCarBestLapOff);
            if (best <= 0) continue;
            bool is_human = (ld32(car + addr::kCarControlFlagsOff) & addr::kCarHumanBit) != 0;
            if (!is_human) {
                const u32 slot = ld32(car + addr::kCarSlotOff);
                if (slot < (u32)addr::kMaxCars && mem::readable(tl + addr::kTlHumanSlotTableOff + 4 * slot, 4) && ld32(tl + addr::kTlHumanSlotTableOff + 4 * slot) == 0)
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

struct LapTimesUi {
    bool loaded = false;
    float x = -1.0f;       // logical 720p X; <0 = auto right-aligned
    float y = -1.0f;       // logical 720p Y; <0 = auto below native timer
    float scale = 1.0f;    // 0.75..1.85
    bool dragging_move = false;
    bool dragging_resize = false;
    bool hover_grip = false;
    bool was_down = false;
    float drag_mx = 0, drag_my = 0;
    float drag_x = 0, drag_y = 0, drag_scale = 1.0f;
};
LapTimesUi g_lap_ui;

void load_lap_config() {
    if (g_lap_ui.loaded) return;
    g_lap_ui.loaded = true;
    FILE* f = fopen("fastest_lap.ini", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        float v = 0;
        if (sscanf(line, "x=%f", &v) == 1 && std::isfinite(v)) g_lap_ui.x = v;
        else if (sscanf(line, "y=%f", &v) == 1 && std::isfinite(v)) g_lap_ui.y = v;
        else if (sscanf(line, "scale=%f", &v) == 1 && std::isfinite(v)) g_lap_ui.scale = std::clamp(v, 0.75f, 1.85f);
    }
    fclose(f);
}

void save_lap_config() {
    FILE* f = fopen("fastest_lap.ini", "w");
    if (!f) return;
    fprintf(f, "x=%.1f\ny=%.1f\nscale=%.3f\n", g_lap_ui.x, g_lap_ui.y, g_lap_ui.scale);
    fclose(f);
}

void draw_laptimes(ImDrawList* dl, float W, float H) {
    if (!g_lap.in_session) return;
    load_lap_config();
    const float S = ui_scale(W, H);
    const float U = S * g_lap_ui.scale;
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
    const float sz_hdr = 12.5f * U, sz_tag = 13 * U, sz_val = 15.5f * U, sz_sub = 13 * U;
    const float hdr_h = 19 * U, row_h = 22 * U, cell_w = 44 * U;
    const float bw = 204 * U, bh = hdr_h + row_h * 2;
    float x0 = (g_lap_ui.x >= 0.0f) ? (g_lap_ui.x * S) : (W - 14 * S - bw);
    float y0 = (g_lap_ui.y >= 0.0f) ? (g_lap_ui.y * S) : (g_right_top * S);
    x0 = std::clamp(x0, 4.0f, std::max(4.0f, W - bw - 4.0f));
    y0 = std::clamp(y0, 4.0f, std::max(4.0f, H - bh - 4.0f));
    const float x1 = x0 + bw, y1 = y0 + bh;

    // Mouse drag to reposition / bottom-right corner grip to resize (persisted to fastest_lap.ini)
    const host::MouseState m = host::mouse_state();
    const bool in = m.x >= 0.0f && m.y >= 0.0f;
    const bool down = in && ((m.buttons & 1) != 0);
    const float mx = m.x * W, my = m.y * H;
    const float grip = 14.0f * U;
    const bool in_grip = in && (mx >= x1 - grip && mx <= x1 + 4.0f && my >= y1 - grip && my <= y1 + 4.0f);
    const bool in_box = in && (mx >= x0 && mx <= x1 && my >= y0 && my <= y1);
    g_lap_ui.hover_grip = in_grip || g_lap_ui.dragging_resize;

    if (down && !g_lap_ui.was_down) {
        if (in_grip) {
            g_lap_ui.dragging_resize = true;
            g_lap_ui.drag_mx = mx; g_lap_ui.drag_my = my;
            g_lap_ui.drag_scale = g_lap_ui.scale;
        } else if (in_box) {
            g_lap_ui.dragging_move = true;
            g_lap_ui.drag_mx = mx; g_lap_ui.drag_my = my;
            g_lap_ui.drag_x = x0 / S; g_lap_ui.drag_y = y0 / S;
        }
    } else if (!down && g_lap_ui.was_down) {
        if (g_lap_ui.dragging_move || g_lap_ui.dragging_resize) save_lap_config();
        g_lap_ui.dragging_move = false;
        g_lap_ui.dragging_resize = false;
    } else if (down) {
        if (g_lap_ui.dragging_resize) {
            const float d = (mx - g_lap_ui.drag_mx) / (204.0f * S);
            g_lap_ui.scale = std::clamp(g_lap_ui.drag_scale + d, 0.75f, 1.85f);
        } else if (g_lap_ui.dragging_move) {
            g_lap_ui.x = std::clamp(g_lap_ui.drag_x + (mx - g_lap_ui.drag_mx) / S, 4.0f, std::max(4.0f, (W - bw) / S));
            g_lap_ui.y = std::clamp(g_lap_ui.drag_y + (my - g_lap_ui.drag_my) / S, 4.0f, std::max(4.0f, (H - bh) / S));
        }
    }
    g_lap_ui.was_down = down;

    const float r1_y0 = y0 + hdr_h, r1_y1 = r1_y0 + row_h;
    const float r2_y0 = r1_y1, r2_y1 = y1;

    // Header bar: 2006 FOM steel-blue metallic gradient ("FASTEST LAP")
    f1_grad_rect(dl, ImVec2(x0, y0), ImVec2(x1, r1_y0), IM_COL32(108, 118, 144, 236), IM_COL32(72, 79, 100, 240));
    const float hw = text_w(F.medium, sz_hdr, "FASTEST LAP");
    f1_shadow_text(dl, F.medium, sz_hdr, ImVec2(x0 + (bw - hw) * 0.5f, y0 + 3 * U), WHITE, "FASTEST LAP", U);

    // Row 1 (AI Best): classic 2006 grey index cell + dark translucent timing cell
    f1_grad_rect(dl, ImVec2(x0, r1_y0), ImVec2(x0 + cell_w, r1_y1), IM_COL32(118, 124, 138, 236), IM_COL32(84, 89, 102, 240));
    f1_grad_rect(dl, ImVec2(x0 + cell_w, r1_y0), ImVec2(x1, r1_y1), IM_COL32(34, 37, 44, 226), IM_COL32(16, 18, 22, 236));
    const float tw1 = text_w(F.medium, sz_tag, tag);
    f1_shadow_text(dl, F.medium, sz_tag, ImVec2(x0 + (cell_w - tw1) * 0.5f, r1_y0 + 4 * U), WHITE, tag, U);
    f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + cell_w + 10 * U, r1_y0 + 2.5f * U), WHITE, ai_t, U);
    const float aiw = text_w(F.medium, sz_sub, "AI");
    f1_shadow_text(dl, F.medium, sz_sub, ImVec2(x1 - 8 * U - aiw, r1_y0 + 4 * U), SILVER, "AI", U);

    // Row 2 (Player Best): metallic white driver cell + dark translucent timing cell + delta
    f1_grad_rect(dl, ImVec2(x0, r2_y0), ImVec2(x0 + cell_w, r2_y1), IM_COL32(244, 246, 250, 242), IM_COL32(206, 211, 220, 242));
    f1_grad_rect(dl, ImVec2(x0 + cell_w, r2_y0), ImVec2(x1, r2_y1), IM_COL32(28, 30, 36, 228), IM_COL32(12, 14, 18, 238));
    const float tw2 = text_w(F.medium, sz_tag, "YOU");
    text(dl, F.medium, sz_tag, ImVec2(x0 + (cell_w - tw2) * 0.5f, r2_y0 + 4 * U), IM_COL32(22, 25, 32, 255), "YOU");
    f1_shadow_text(dl, F.medium, sz_val, ImVec2(x0 + cell_w + 10 * U, r2_y0 + 2.5f * U), WHITE, hu_t, U);
    if (*delta_buf) {
        const float dw = text_w(F.medium, sz_sub, delta_buf);
        f1_shadow_text(dl, F.medium, sz_sub, ImVec2(x1 - 8 * U - dw, r2_y0 + 4 * U), delta_col, delta_buf, U);
    }

    // Crisp 1 px internal dividers + metallic border
    dl->AddLine(ImVec2(x0, r1_y0), ImVec2(x1, r1_y0), IM_COL32(18, 20, 26, 210), 1.0f);
    dl->AddLine(ImVec2(x0, r2_y0), ImVec2(x1, r2_y0), IM_COL32(18, 20, 26, 210), 1.0f);
    dl->AddLine(ImVec2(x0 + cell_w, r1_y0), ImVec2(x0 + cell_w, y1), IM_COL32(18, 20, 26, 200), 1.0f);
    f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), U);

    // Subtle bottom-right resize grip
    const ImU32 grip_col = g_lap_ui.hover_grip ? IM_COL32(255, 255, 255, 240) : IM_COL32(220, 224, 232, 130);
    const float g1 = 4.5f * U, g2 = 9.5f * U, gt = std::max(1.2f, 1.3f * S);
    dl->AddLine(ImVec2(x1 - g1, y1 - 1.0f), ImVec2(x1 - 1.0f, y1 - g1), grip_col, gt);
    dl->AddLine(ImVec2(x1 - g2, y1 - 1.0f), ImVec2(x1 - 1.0f, y1 - g2), grip_col, gt);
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
    char name[24] = "";
    char gap[16] = "";
    char leader_gap[16] = "";
    char interval[16] = "";
    char stops[16] = "";
    u8 stops_num = 0;
    bool is_human = false;
    bool is_ahead = false;
    bool is_dnf = false;
    bool is_in_pit = false;
};

struct TowerState {
    bool in_race = false;
    bool is_race_mode = false;
    int leader_lap = 0;
    int total_laps = 0;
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

struct DriverIdCode { const char* id; const char* code; const char* name; };
constexpr DriverIdCode kDriverCodes[27] = {
    {"falonso", "ALO", "Alonso"}, {"gfisichella", "FIS", "Fisichella"}, {"kraikkonen", "RAI", "Raikkonen"},
    {"jmontoya", "MOY", "Montoya"}, {"mschumacher", "MSC", "M Schumacher"}, {"fmassa", "MAS", "Massa"},
    {"jtrulli", "TRU", "Trulli"}, {"rschumacher", "RSC", "R Schumacher"}, {"mwebber", "WEB", "Webber"},
    {"nrosberg", "ROS", "Rosberg"}, {"jbutton", "BUT", "Button"}, {"rbarrichello", "BAR", "Barrichello"},
    {"dcoulthard", "COU", "Coulthard"}, {"cklien", "KLI", "Klien"}, {"nheidfeld", "HEI", "Heidfeld"},
    {"jvilleneuve", "VIL", "Villeneuve"}, {"calbers", "ALB", "Albers"}, {"tmonteiro", "MON", "Monteiro"},
    {"vliuzzi", "LIU", "Liuzzi"}, {"sspeed", "SPE", "Speed"}, {"tsato", "SAT", "Sato"}, {"yide", "IDE", "Ide"},
    {"rkubica", "KUB", "Kubica"}, {"pdelarosa", "DLR", "De la Rosa"}, {"rdoornbos", "DOO", "Doornbos"},
    {"syamamoto", "YAM", "Yamamoto"}, {"fmontagny", "MNY", "Montagny"}
};

const char* code_for_driver_hash(u32 id_hash) {
    const auto& custom = mods::driver_codes();
    auto it = custom.find(id_hash);
    if (it != custom.end()) return it->second.c_str();
    static const std::array<u32, 27> hashes = [] {
        std::array<u32, 27> h{};
        for (int i = 0; i < 27; ++i) h[i] = mods::name_hash(kDriverCodes[i].id);
        return h;
    }();
    for (int i = 0; i < 27; ++i) {
        if (hashes[i] == id_hash) return kDriverCodes[i].code;
    }
    return nullptr;
}

const char* name_for_driver_hash(u32 id_hash) {
    const auto& custom = mods::driver_names();
    auto it = custom.find(id_hash);
    if (it != custom.end()) return it->second.c_str();
    static const std::array<u32, 27> hashes = [] {
        std::array<u32, 27> h{};
        for (int i = 0; i < 27; ++i) h[i] = mods::name_hash(kDriverCodes[i].id);
        return h;
    }();
    for (int i = 0; i < 27; ++i) {
        if (hashes[i] == id_hash) return kDriverCodes[i].name;
    }
    return nullptr;
}

void read_driver_code(u32 slot, u32 team_seat, bool is_human, char out[8]) {
    const bool show_driver = !is_human || tower_use_driver_code();
    const char* fb = !show_driver ? "YOU" : ((team_seat < 22) ? kFallback2006Code[team_seat] : "CAR");
    snprintf(out, 8, "%s", fb);

    if (is_human && !show_driver) return;

    if (is_human && mem::readable(addr::kSettingsPtr, 4)) {
        const u32 settings = ld32(addr::kSettingsPtr);
        if (settings && mem::readable(settings + addr::kSettingsPlayerNameOff, 16)) {
            const u32 len = ld32(settings + addr::kSettingsPlayerNameOff);
            const u32 ptr = ld32(settings + addr::kSettingsPlayerNameOff + 12);
            if (len >= 1 && len <= 32 && ptr >= addr::kMinValidPtr && mem::readable(ptr, len)) {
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
    if (slot < (u32)addr::kMaxCars && mem::readable(addr::kEntrantTablePtr, 4)) {
        const u32 tbl = ld32(addr::kEntrantTablePtr);
        if (tbl && mem::readable(tbl + addr::kEntrantBasePtrOff, 4)) {
            const u32 base = ld32(tbl + addr::kEntrantBasePtrOff);
            const u32 entrant = base + slot * addr::kEntrantStride;
            if (base >= addr::kMinValidPtr && mem::readable(entrant + addr::kEntrantDriverPtrOff, 4)) {
                const u32 drv = ld32(entrant + addr::kEntrantDriverPtrOff);
                if (drv >= addr::kMinValidPtr && mem::readable(drv + addr::kDriverIdHashOff, 4)) {
                    const u32 id_hash = ld32(drv + addr::kDriverIdHashOff);
                    if (const char* exact = code_for_driver_hash(id_hash)) {
                        snprintf(out, 8, "%s", exact);
                        return;
                    }
                    if (id_hash == addr::kCareerDriverHash) {
                        snprintf(out, 8, "YOU");
                        if (mem::readable(addr::kCareerProfileFlag, 8) && ld8(addr::kCareerProfileFlag) != 0) {
                            const u32 prof = ld32(addr::kCareerProfilePtr);
                            if (prof >= addr::kMinValidPtr && mem::readable(prof + 0x3A0, 0x60)) {
                                for (u32 poff : {addr::kProfileCodeOff1, addr::kProfileCodeOff2, addr::kProfileSurnameOff1}) {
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
                    if (mem::readable(drv + addr::kDriverPoolPtrOff, 4)) {
                        const u32 pool = ld32(drv + addr::kDriverPoolPtrOff);
                        for (u32 fld : {addr::kDriverStrField3Char, addr::kDriverStrFieldMid, addr::kDriverStrFieldFull}) {
                            if (!mem::readable(drv + fld, 4)) continue;
                            const u32 off = ld32(drv + fld);
                            if (pool < addr::kMinValidPtr || off >= addr::kMinValidPtr || !mem::readable(pool + off, 4)) continue;
                            char tmp[8]{};
                            int k = 0;
                            bool valid = true;
                            for (int i = 0; i < (fld == addr::kDriverStrField3Char ? 4 : 16); ++i) {
                                const char ch = (char)ld8(pool + off + (u32)i);
                                if (!ch) break;
                                if ((ch >= 'A' && ch <= 'Z') || (fld != addr::kDriverStrField3Char && ch >= 'a' && ch <= 'z')) {
                                    if (k < 3) tmp[k++] = (ch >= 'a' && ch <= 'z') ? (char)(ch - 'a' + 'A') : ch;
                                    else if (fld == addr::kDriverStrField3Char) { valid = false; break; }
                                } else if (fld == addr::kDriverStrField3Char) {
                                    valid = false;
                                    break;
                                }
                            }
                            if (valid && k == 3 && (fld != addr::kDriverStrField3Char || ld8(pool + off + 3) == 0)) {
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

// Forward declarations for 2006 TV Race Classification (uses TowerState data without altering Timing Tower behavior)
bool tv_class_needed();
bool tv_class_active(u64 now);
void tv_class_on_lap(u64 now, u32 tl, bool is_race_mode, int leader_lap);

void read_driver_broadcast_name(u32 slot, bool is_human, const char* fallback_code, char out[24]) {
    snprintf(out, 24, "%s", (fallback_code && *fallback_code) ? fallback_code : "---");
    // For the human player, prefer their Career / Profile driver name when present, else clean fallback_code (e.g. VIN / YOU).
    if (is_human && mem::readable(addr::kSettingsPtr, 4)) {
        const u32 settings = ld32(addr::kSettingsPtr);
        if (settings && mem::readable(settings + addr::kSettingsPlayerNameOff, 16)) {
            const u32 len = ld32(settings + addr::kSettingsPlayerNameOff);
            const u32 ptr = ld32(settings + addr::kSettingsPlayerNameOff + 12);
            if (len >= 2 && len <= 22 && ptr >= addr::kMinValidPtr && mem::readable(ptr, len)) {
                char tmp[24]{};
                size_t k = 0;
                for (u32 i = 0; i < len && k + 1 < sizeof(tmp); ++i) {
                    const char ch = (char)ld8(ptr + i);
                    if (!ch) break;
                    if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == ' ' || ch == '-' || ch == '.')
                        tmp[k++] = ch;
                }
                if (k >= 2) { snprintf(out, 24, "%s", tmp); return; }
            }
        }
    }
    if (slot >= (u32)addr::kMaxCars || !mem::readable(addr::kEntrantTablePtr, 4)) return;
    const u32 tbl = ld32(addr::kEntrantTablePtr);
    if (!tbl || !mem::readable(tbl + addr::kEntrantBasePtrOff, 4)) return;
    const u32 base = ld32(tbl + addr::kEntrantBasePtrOff);
    const u32 entrant = base + slot * addr::kEntrantStride;
    if (base < addr::kMinValidPtr || !mem::readable(entrant + addr::kEntrantDriverPtrOff, 4)) return;
    const u32 drv = ld32(entrant + addr::kEntrantDriverPtrOff);
    if (drv < addr::kMinValidPtr || !mem::readable(drv + addr::kDriverIdHashOff, 4)) return;
    const u32 id_hash = ld32(drv + addr::kDriverIdHashOff);
    if (id_hash == addr::kCareerDriverHash) {
        // Career player: read full surname from loaded profile struct (0x70A950 + 0x388 / 0x3D1).
        if (mem::readable(addr::kCareerProfileFlag, 8) && ld8(addr::kCareerProfileFlag) != 0) {
            const u32 prof = ld32(addr::kCareerProfilePtr);
            if (prof >= addr::kMinValidPtr && mem::readable(prof + addr::kProfileSurnameOff1, 0x60)) {
                for (u32 poff : {addr::kProfileSurnameOff1, addr::kProfileSurnameOff2}) {
                    char tmp[24]{};
                    size_t k = 0;
                    for (u32 i = 0; i < 22 && k + 1 < sizeof(tmp); ++i) {
                        const u8 b = ld8(prof + poff + i);
                        if (!b) break;
                        if (b >= 0x20 && b < 0x7F) tmp[k++] = (char)b;
                    }
                    if (k >= 2) { snprintf(out, 24, "%s", tmp); return; }
                }
            }
        }
        return;
    }
    if (const char* exact = name_for_driver_hash(id_hash)) {
        snprintf(out, 24, "%s", exact);
    }
}

void sample_timing_tower(u64 now) {
    if (g_tower_mode.load() == 0 && !tv_class_needed()) return;
    if (g_tower.sample_at && now - g_tower.sample_at < 33000) return;
    g_tower.sample_at = now;

    if (!mem::readable(addr::kTimingListPtr, 4) || !mem::readable(addr::kFrameDtAddr, 4) || !mem::readable(addr::kSessionTickAddr, 4)) {
        g_tower.in_race = false;
        g_tower.count = 0;
        return;
    }
    const u32 tl = ld32(addr::kTimingListPtr);
    if (!tl || !mem::readable(tl + addr::kTlTrackInfoOff, 4) || !mem::readable(tl + addr::kTlCarsTableOff, addr::kTeamCount * addr::kTeamStride)) {
        g_tower.in_race = false;
        g_tower.count = 0;
        return;
    }
    const u64 sflags = mem::readable(tl + addr::kTlSessionFlagsOff, 8) ? ld64(tl + addr::kTlSessionFlagsOff) : 0;
    const u32 total_laps = mem::readable(tl + addr::kTlTotalLapsOff, 4) ? ld32(tl + addr::kTlTotalLapsOff) : 0;
    const bool is_race_bit = (sflags & addr::kSFlagRaceBit) != 0;
    const bool is_race_session = (sflags & addr::kSFlagRaceSessionMask) != 0;
    // F1 TV (Watch Race) sets bit 59 with bits 63..60 clear (sflags top nibble 0x08..0x0F) and a real race lap count
    // (2..200), whereas Qualifying/Practice sets bit 60 (0x1D...) and Time Trial has total_laps == 0/4000.
    const bool is_f1tv_race = ((sflags & addr::kSFlagF1TvMask) == addr::kSFlagF1TvValue) && total_laps >= 2 && total_laps <= 200;
    const float dt = std::bit_cast<float>(ld32(addr::kFrameDtAddr));
    const u32 tick = ld32(addr::kSessionTickAddr);
    if (!(dt > 0.005f && dt < 0.05f)) {
        g_tower.in_race = false;
        g_tower.count = 0;
        return;
    }

    if (g_tower.tl != tl || tick < g_tower.last_tick) {
        g_tower = {};
        g_tower.tl = tl;
        g_tower.sample_at = now;
        for (int i = 0; i < addr::kMaxCars; ++i) g_tower.last_cp[i] = -1;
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
    CarSnap snaps[addr::kMaxCars]{};
    int human_idx = -1;

    for (int t = 0; t < addr::kTeamCount; ++t) {
        for (int s = 0; s < addr::kSeatsPerTeam; ++s) {
            const u32 car = ld32(tl + addr::kTlCarsTableOff + (u32)(t * addr::kTeamStride + s * addr::kSeatStride));
            if (!car || !mem::readable(car + addr::kCarMinReadSize, 4)) continue;
            const u32 slot = ld32(car + addr::kCarSlotOff);
            if (slot >= (u32)addr::kMaxCars) continue;
            const int idx = (int)slot;
            CarSnap& cs = snaps[idx];
            cs.valid = true;
            cs.slot = idx;
            cs.team_seat = t * addr::kSeatsPerTeam + s;
            cs.pos = (int)(s8)ld8(car + addr::kCarPosOff) + 1;
            cs.lap = (int)(s16)ld16(car + addr::kCarLapOff);
            const float prog_raw = std::bit_cast<float>(ld32(car + addr::kCarProgressOff));
            cs.prog = std::isfinite(prog_raw) ? std::clamp(prog_raw, 0.0f, 0.9999f) : 0.0f;
            cs.total_p = (double)cs.lap + (double)cs.prog;
            const u32 c104 = ld32(car + addr::kCarStatusFlagsOff);
            cs.is_dnf = (c104 & addr::kCarDnfBit) != 0;
            cs.is_in_pit = !pit::on_track(pit::zone_of(c104));
            cs.stops_done = ld8(car + addr::kCarStopsDoneOff);
            cs.best_ticks = (s16)ld16(car + addr::kCarBestLapOff);
            cs.is_human = (ld32(car + addr::kCarControlFlagsOff) & addr::kCarHumanBit) != 0;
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

    const bool tv_mode = (human_idx < 0) || is_f1tv_race || ::is_f1tv_mode();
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
    const bool is_race_mode = !quali_sheet;
    const int leader_lap = (cnt > 0) ? snaps[order[0]].lap : 0;
    g_tower.is_race_mode = is_race_mode;
    g_tower.leader_lap = leader_lap;
    g_tower.total_laps = (int)total_laps;
    tv_class_on_lap(now, tl, is_race_mode, leader_lap);

    const bool tvc_on = tv_class_active(now);
    const bool will_draw = (tmode == 2) || (tmode == 1 && now < g_tower.auto_until_us) || tvc_on;
    // In On-sector mode, snapshot once on sector crossing (0 periodic CPU/GPU hitches while driving).
    // In Always-on mode, refresh at 0.5 Hz (every 2 s) to halve full-screen Vulkan staging uploads (14.7 MB @ 1440p).
    const bool ui_due = (tmode == 1 && !tvc_on)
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
        tr.stops_num = cs.stops_done;
        read_driver_code((u32)cs.slot, (u32)cs.team_seat, tr.is_human && !tv_mode, tr.code);
        read_driver_broadcast_name((u32)cs.slot, tr.is_human && !tv_mode, tr.code, tr.name);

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

void tower_mouse_locked(float W, float H) {   // requires g_m (may call show_note_locked)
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
    const float S = ui_scale(W, H);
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
    const float edge_in = std::max(2.0f, 2.0f * S);   // thin inside the box: the last row stays clickable
    const bool on_grip = in && mx >= (x1 - grip) && mx <= (x1 + 6.0f) && my >= (y1 - grip) && my <= (y1 + 6.0f);
    const bool on_bottom = !on_grip && in && mx >= x0 && mx < (x1 - grip) && my >= (y1 - edge_in) && my <= (y1 + edge);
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
                show_note_locked(note, 1300000);
            } else if (move_dist < 4.0f && g_tower_ui.drag_start_mx >= x0 && g_tower_ui.drag_start_mx < gap_x0) {
                const int row_idx = (int)((g_tower_ui.drag_start_my - y0) / row_px);
                if (row_idx >= 0 && row_idx < vis_count) {
                    const TowerRow& tr = g_tower.rows[vis_idx[row_idx]];
                    if (::replay_watch_slot(tr.slot)) {
                        char note[48];
                        snprintf(note, sizeof(note), "Camera: %s", tr.code);
                        show_note_locked(note, 1200000);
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
            show_note_locked(note, 1300000);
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
    const float S = ui_scale(W, H);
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

// ------------------------------------------------------------------ Pre-race Weather Forecast (F1CE_WEATHER_FORECAST)
struct WeatherForecastState {
    bool valid = false;
    bool is_race = false;
    bool is_variable = false;
    int num_phases = 0;
    s32 phases[6] = {};     // 1=Sunny, 2=Overcast, 3=LightRain, 4=HeavyRain
    float wetness = 0.0f;
    u32 session_tick = 0;
    int max_lap = 0;
    u32 last_tl = 0;
    u64 sample_at = 0;
};
WeatherForecastState g_wx;
std::atomic<bool> g_wx_enabled{false};
std::atomic<int> g_wx_manual{0};   // 0=auto (pre-race/grid), 1=forced on (F12), -1=forced off (F12)

bool weather_forecast_env_on() {
    static const bool on = !g_online_image && getenv("F1CE_WEATHER_FORECAST") &&
                           atoi(getenv("F1CE_WEATHER_FORECAST")) != 0;
    return on;
}

const char* wx_label(s32 st) {
    switch (st) {
        case 1: return "SUNNY";
        case 2: return "OVERCAST";
        case 3: return "LIGHT RAIN";
        case 4: return "HEAVY RAIN";
        default: return "UNKNOWN";
    }
}

ImU32 wx_color(s32 st) {
    switch (st) {
        case 1: return IM_COL32(248, 206, 54, 255);    // Sunny gold
        case 2: return IM_COL32(198, 206, 218, 255);   // Overcast silver
        case 3: return IM_COL32(92, 186, 252, 255);    // Light rain sky-blue
        case 4: return IM_COL32(54, 134, 248, 255);    // Heavy rain deep-blue
        default: return IM_COL32(180, 185, 195, 255);
    }
}

void sample_weather_forecast(u64 now) {
    if (!g_wx_enabled.load(std::memory_order_relaxed) && g_wx_manual.load(std::memory_order_relaxed) <= 0) {
        g_wx.valid = false;
        return;
    }
    if (g_wx.sample_at && now - g_wx.sample_at < 250000) return;
    g_wx.sample_at = now;

    if (!mem::readable(0x100DB3B8, 4)) {
        g_wx.valid = false;
        g_wx.last_tl = 0;
        g_wx_manual.store(0, std::memory_order_relaxed);
        return;
    }
    const u32 tl = ld32(0x100DB3B8);
    if (!tl || !mem::readable(tl + 0x80C, 4) || !mem::readable(tl + 2056, 8)) {
        g_wx.valid = false;
        g_wx.last_tl = 0;
        g_wx_manual.store(0, std::memory_order_relaxed);
        return;
    }
    if (tl != g_wx.last_tl) {
        g_wx.last_tl = tl;
        g_wx_manual.store(0, std::memory_order_relaxed);
    }
    const u32 weather = ld32(tl + 0x80C);
    if (!weather || !mem::readable(weather, 0x28)) {
        g_wx.valid = false;
        return;
    }
    const u64 sflags = ld64(tl + 2056);
    const u32 total_laps = mem::readable(tl + 0x1A24, 4) ? ld32(tl + 0x1A24) : 0;
    const bool is_race_bit = (sflags & (1ull << 61)) != 0;
    const bool is_f1tv_race = ((sflags & 0xF800000000000000ull) == (1ull << 59)) && total_laps >= 2 && total_laps <= 200;
    const bool is_race = is_race_bit || is_f1tv_race;
    // As the game reads it (0xBD940, 0xBD974): a fixed weather (mode 1-4) is one state at +0x40, a variable one
    // (0 or 5) is the phase list of the current session, whose place is at +0x1208 (0 in a Quick Race, 5 in a weekend's).
    const u32 w_mode = ld32(weather + 0);
    int valid_phases = 0;
    if (w_mode != 0 && w_mode != 5) {
        const s32 st = mem::readable(weather + 0x40u, 4) ? (s32)ld32(weather + 0x40u) : 0;
        if (st >= 1 && st <= 4) g_wx.phases[valid_phases++] = st;
    } else {
        const u32 slot = mem::readable(weather + 0x1208u, 4) ? ld32(weather + 0x1208u) : 0;
        const s32 n = slot && mem::readable(slot, 752) ? std::clamp((s32)ld32(slot + 736), 0, 6) : 0;
        for (s32 k = 0; k < n; ++k) {
            const s32 st = (s32)ld32(slot + (u32)(k * 92) + 80);
            if (st >= 1 && st <= 4) g_wx.phases[valid_phases++] = st;
        }
    }
    if (valid_phases <= 0) {
        g_wx.valid = false;
        return;
    }
    const float wet_raw = std::bit_cast<float>(ld32(weather + 0x24u));
    g_wx.wetness = std::isfinite(wet_raw) ? std::clamp(wet_raw, 0.0f, 1.0f) : 0.0f;
    g_wx.is_race = is_race;
    g_wx.is_variable = (w_mode == 0 || w_mode == 5 || valid_phases > 1);
    g_wx.num_phases = valid_phases;
    g_wx.session_tick = mem::readable(0x100DB35C, 4) ? ld32(0x100DB35C) : 0;

    int max_lap = 0;
    if (mem::readable(tl + 0x1AC8, 11 * 12)) {
        for (int t = 0; t < 11; ++t) {
            for (int s = 0; s < 2; ++s) {
                const u32 car = ld32(tl + 0x1AC8 + (u32)(t * 12 + s * 4));
                if (car && mem::readable(car + 0x60, 4)) {
                    const int lap = (int)(s16)ld16(car + 0x5C);
                    if (lap > max_lap) max_lap = lap;
                }
            }
        }
    }
    g_wx.max_lap = max_lap;
    g_wx.valid = true;
}

void draw_weather_forecast(ImDrawList* dl, float W, float H, bool lap_on, bool mfd_on) {
    if (!g_wx.valid || g_wx.num_phases <= 0) return;
    const float S = std::min(W / 1280.0f, H / 720.0f);
    const float card_w = 212.0f * S;
    const float hdr_h = 18.0f * S;
    const float row_h = 17.0f * S;
    const float foot_h = 16.0f * S;

    struct WxRow { const char* tag; s32 state; };
    WxRow rows[3];
    int n_rows = 0;
    if (g_wx.num_phases == 1) {
        rows[n_rows++] = {"CONDITIONS", g_wx.phases[0]};
    } else if (g_wx.num_phases == 2) {
        rows[n_rows++] = {"START", g_wx.phases[0]};
        rows[n_rows++] = {"LATE",  g_wx.phases[1]};
    } else {
        rows[n_rows++] = {"START", g_wx.phases[0]};
        rows[n_rows++] = {"MID",   g_wx.phases[g_wx.num_phases / 2]};
        rows[n_rows++] = {"LATE",  g_wx.phases[g_wx.num_phases - 1]};
    }

    const float card_h = hdr_h + n_rows * row_h + foot_h;
    const float x0 = W - card_w - 14.0f * S;
    float y_top = g_right_top;
    if (lap_on) y_top += 76.0f;
    if (mfd_on) y_top += 132.0f;
    const float y0 = y_top * S;
    const float x1 = x0 + card_w;
    const float y1 = y0 + card_h;

    // Header (F1 2006 slate-metallic broadcast style)
    dl->AddRectFilledMultiColor(ImVec2(x0, y0), ImVec2(x1, y0 + hdr_h),
                                IM_COL32(84, 94, 118, 244), IM_COL32(84, 94, 118, 244),
                                IM_COL32(52, 58, 76, 244), IM_COL32(52, 58, 76, 244));
    const float hsz = 10.5f * S;
    const char* title = g_wx.is_race ? "RACE FORECAST" : "WEATHER FORECAST";
    text(dl, F.medium, hsz, ImVec2(x0 + 7.0f * S, y0 + 3.0f * S), WHITE, title);
    const char* mode_tag = g_wx.is_variable ? "DYNAMIC" : "FIXED";
    const float mtw = text_w(F.medium, 9.5f * S, mode_tag);
    text(dl, F.medium, 9.5f * S, ImVec2(x1 - 7.0f * S - mtw, y0 + 3.5f * S), IM_COL32(210, 220, 238, 235), mode_tag);

    // Body rows
    const float rsz = 11.0f * S;
    s32 max_rain = 0;
    for (int i = 0; i < g_wx.num_phases; ++i)
        if (g_wx.phases[i] > max_rain) max_rain = g_wx.phases[i];

    for (int i = 0; i < n_rows; ++i) {
        const float ry0 = y0 + hdr_h + i * row_h;
        const float ry1 = ry0 + row_h;
        const ImU32 bg = (i & 1) ? IM_COL32(28, 32, 42, 236) : IM_COL32(36, 41, 54, 236);
        dl->AddRectFilled(ImVec2(x0, ry0), ImVec2(x1, ry1), bg);
        text(dl, F.medium, rsz, ImVec2(x0 + 8.0f * S, ry0 + 2.5f * S), IM_COL32(198, 206, 220, 255), rows[i].tag);

        const char* lbl = wx_label(rows[i].state);
        const ImU32 col = wx_color(rows[i].state);
        const float lw = text_w(F.medium, rsz, lbl);
        const float lx = x1 - 8.0f * S - lw;
        dl->AddCircleFilled(ImVec2(lx - 8.0f * S, (ry0 + ry1) * 0.5f), 3.3f * S, col);
        text(dl, F.medium, rsz, ImVec2(lx, ry0 + 2.5f * S), col, lbl);
        dl->AddLine(ImVec2(x0, ry1 - 1.0f), ImVec2(x1, ry1 - 1.0f), IM_COL32(90, 98, 116, 150), 1.0f);
    }

    // Footer bar (rain risk + F12 hint)
    const float fy0 = y1 - foot_h;
    dl->AddRectFilled(ImVec2(x0, fy0), ImVec2(x1, y1), IM_COL32(22, 25, 32, 242));
    char fbuf[48];
    if (g_wx.wetness >= 0.08f) {
        snprintf(fbuf, sizeof(fbuf), "TRACK WET %d%%", (int)std::lround(g_wx.wetness * 100.0f));
    } else if (max_rain >= 4) {
        snprintf(fbuf, sizeof(fbuf), "RAIN RISK: HEAVY");
    } else if (max_rain == 3) {
        snprintf(fbuf, sizeof(fbuf), "RAIN RISK: LIGHT");
    } else {
        snprintf(fbuf, sizeof(fbuf), "RAIN RISK: DRY");
    }
    const ImU32 fcol = (max_rain >= 3 || g_wx.wetness >= 0.08f) ? IM_COL32(110, 198, 255, 255) : IM_COL32(180, 190, 206, 240);
    text(dl, F.medium, 9.5f * S, ImVec2(x0 + 7.0f * S, fy0 + 2.5f * S), fcol, fbuf);
    const char* hint = "F12";
    const float hw = text_w(F.medium, 9.5f * S, hint);
    text(dl, F.medium, 9.5f * S, ImVec2(x1 - 7.0f * S - hw, fy0 + 2.5f * S), IM_COL32(150, 158, 174, 210), hint);

    f1_frame(dl, ImVec2(x0, y0), ImVec2(x1, y1), S);
}

// ------------------------------------------------------------------ 2006 TV Race Classification (F1CE_TV_CLASSIFICATION / Shift+F8)
struct TvClassState {
    int interval = 0;            // 0 = manual/off, >0 = auto-show every N laps
    bool env_enabled = false;    // true when F1CE_TV_CLASSIFICATION is set (numeric or "manual")
    bool inited = false;
    u32 last_tl = 0;
    u64 last_call_us = 0;        // of tv_class_on_lap: it does not run while the tower and this graphic are off
    int last_trigger_lap = -1;
    int auto_count = 0;          // alternates 0=Gaps, 1=Pit Stops on automatic triggers
    std::atomic<u64> start_us{0};
    std::atomic<int> mode{0};    // 0=Gaps to Leader, 1=Pit Stops
};
TvClassState g_tvc;

void init_tv_class_once() {
    if (g_tvc.inited) return;
    g_tvc.inited = true;
    if (g_online_image) return;
    const char* e = getenv("F1CE_TV_CLASSIFICATION");
    if (!e || !*e) return;
    if (SDL_strcasecmp(e, "manual") == 0) {
        g_tvc.env_enabled = true;
        g_tvc.interval = 0;
        LOG_I("overlay: 2006 TV race classification enabled (manual Shift+F8)");
        return;
    }
    const int iv = atoi(e);
    if (iv >= 1 && iv <= 50) {
        g_tvc.env_enabled = true;
        g_tvc.interval = iv;
        LOG_I("overlay: 2006 TV race classification enabled (every %d laps, Shift+F8)", iv);
    }
}

bool tv_class_needed() {
    init_tv_class_once();
    return g_tvc.env_enabled || g_tvc.start_us.load(std::memory_order_relaxed) != 0;
}

u64 tvc_total_us();

bool tv_class_active(u64 now) {
    const u64 st = g_tvc.start_us.load(std::memory_order_relaxed);
    return st != 0 && now >= st && (now - st) < tvc_total_us();
}

void tv_class_on_lap(u64 now, u32 tl, bool is_race_mode, int leader_lap) {
    init_tv_class_once();
    if (tl != g_tvc.last_tl) {
        g_tvc.last_tl = tl;
        g_tvc.last_trigger_lap = -1;
        g_tvc.auto_count = 0;
        // (a Shift+F8 newer than the last call belongs to this session: it is what started the sampling)
        if (g_tvc.start_us.load(std::memory_order_relaxed) <= g_tvc.last_call_us)
            g_tvc.start_us.store(0, std::memory_order_relaxed);
    }
    g_tvc.last_call_us = now;
    if (leader_lap < g_tvc.last_trigger_lap) {   // the race was restarted
        g_tvc.last_trigger_lap = -1;
        g_tvc.auto_count = 0;
    }
    if (!is_race_mode || g_tvc.interval <= 0 || leader_lap < g_tvc.interval) return;
    if ((leader_lap % g_tvc.interval) == 0 && leader_lap != g_tvc.last_trigger_lap) {
        g_tvc.last_trigger_lap = leader_lap;
        g_tvc.mode.store(g_tvc.auto_count & 1, std::memory_order_relaxed);
        g_tvc.auto_count++;
        g_tvc.start_us.store(now, std::memory_order_relaxed);
    }
}

struct TvClassUi {
    bool loaded = false;
    float x = -1.0f;         // logical 720p X; <0 = auto-center horizontally
    float y = -1.0f;         // logical 720p Y (top of body); <0 = auto-bottom
    float scale = 1.25f;     // 0.75..1.85 (default 1.25x for crisp TV readability)
    float page_secs = 5.0f;  // 2..20 seconds per 8-car page (editable in tv_classification.ini)
    bool dragging_move = false;
    bool dragging_resize = false;
    bool hover_grip = false;
    bool was_down = false;
    float drag_mx = 0, drag_my = 0;
    float drag_x = 0, drag_y = 0, drag_scale = 1.25f;
};
TvClassUi g_tvc_ui;

void load_tvc_config() {
    if (g_tvc_ui.loaded) return;
    g_tvc_ui.loaded = true;
    FILE* f = fopen("tv_classification.ini", "r");
    if (f) {
        char line[128];
        while (fgets(line, sizeof(line), f)) {
            float v = 0;
            if (sscanf(line, "x=%f", &v) == 1 && std::isfinite(v)) g_tvc_ui.x = v;
            else if (sscanf(line, "y=%f", &v) == 1 && std::isfinite(v)) g_tvc_ui.y = v;
            else if (sscanf(line, "scale=%f", &v) == 1 && std::isfinite(v)) g_tvc_ui.scale = std::clamp(v, 0.75f, 1.85f);
            else if (sscanf(line, "page_seconds=%f", &v) == 1 && std::isfinite(v)) g_tvc_ui.page_secs = std::clamp(v, 2.0f, 20.0f);
        }
        fclose(f);
    }
    if (const char* e = getenv("F1CE_TV_CLASSIFICATION_SECS"); e && *e) {
        const float ev = strtof(e, nullptr);
        if (std::isfinite(ev) && ev >= 2.0f && ev <= 20.0f) g_tvc_ui.page_secs = ev;
    }
}

void save_tvc_config() {
    FILE* f = fopen("tv_classification.ini", "w");
    if (!f) return;
    fprintf(f, "x=%.1f\ny=%.1f\nscale=%.3f\npage_seconds=%.1f\n",
            g_tvc_ui.x, g_tvc_ui.y, g_tvc_ui.scale, g_tvc_ui.page_secs);
    fclose(f);
}

u64 tvc_page_us() {
    load_tvc_config();
    return (u64)std::llround((double)g_tvc_ui.page_secs * 1000000.0);
}

u64 tvc_total_us() {
    return tvc_page_us() * 3ull;
}

void draw_tv_classification(ImDrawList* dl, float W, float H, u64 now, bool show_bar) {
    if (!g_tower.in_race || g_tower.count < 2) return;
    const u64 st = g_tvc.start_us.load(std::memory_order_relaxed);
    const u64 page_us = tvc_page_us();
    if (!st || now < st || (now - st) >= page_us * 3ull) return;

    const u64 elapsed = now - st;
    const int num_pages = std::max(1, (g_tower.count + 7) / 8);
    const int page = std::min((int)(elapsed / page_us), num_pages - 1);
    const int base_idx = page * 8;
    const int show_n = std::min(8, g_tower.count - base_idx);
    if (show_n <= 0) return;

    const bool stops_mode = (g_tvc.mode.load(std::memory_order_relaxed) == 1) && g_tower.is_race_mode;
    const float S = ui_scale(W, H);
    const float U = S * g_tvc_ui.scale;

    // Classic 2004-2008 FOM 2-column x 4-row bottom classification layout
    const float pos_w = 24.0f * U;
    const float name_w = 132.0f * U;
    const float val_w = 74.0f * U;
    const float col_w = pos_w + name_w + val_w;
    const float col_gap = 8.0f * U;
    const float row_h = 19.0f * U;
    const int cols = (show_n > 4) ? 2 : 1;
    const int rows_per_col = std::min(4, show_n);
    const float total_w = cols * col_w + (cols > 1 ? col_gap : 0.0f);
    const float body_h = rows_per_col * row_h;

    // (F1 TV and replays: above the game's driver name box, y 568..627 of 720, and the replay bar below it)
    const float bottom_pad = ::replay_or_tv() ? 160.0f * S : show_bar ? 76.0f * S : 28.0f * S;
    float x0 = (g_tvc_ui.x >= 0.0f) ? (g_tvc_ui.x * S) : ((W - total_w) * 0.5f);
    float y_body = (g_tvc_ui.y >= 0.0f) ? (g_tvc_ui.y * S) : (H - bottom_pad - body_h);
    x0 = std::clamp(x0, 4.0f, std::max(4.0f, W - total_w - 4.0f));
    y_body = std::clamp(y_body, 4.0f, std::max(4.0f, H - body_h - 4.0f));
    const float x1 = x0 + total_w;
    const float y1 = y_body + body_h;

    // Mouse drag to reposition / bottom-right corner grip to resize (persisted to tv_classification.ini)
    const host::MouseState m = host::mouse_state();
    const bool in = m.x >= 0.0f && m.y >= 0.0f;
    const bool down = in && ((m.buttons & 1) != 0);
    const float mx = m.x * W, my = m.y * H;
    const float grip = 16.0f * U;
    const bool in_grip = in && (mx >= x1 - grip && mx <= x1 + 4.0f && my >= y1 - grip && my <= y1 + 4.0f);
    const bool in_box = in && (mx >= x0 && mx <= x1 && my >= y_body && my <= y1);
    g_tvc_ui.hover_grip = in_grip || g_tvc_ui.dragging_resize;

    if (down && !g_tvc_ui.was_down) {
        if (in_grip) {
            g_tvc_ui.dragging_resize = true;
            g_tvc_ui.drag_mx = mx; g_tvc_ui.drag_my = my;
            g_tvc_ui.drag_scale = g_tvc_ui.scale;
        } else if (in_box) {
            g_tvc_ui.dragging_move = true;
            g_tvc_ui.drag_mx = mx; g_tvc_ui.drag_my = my;
            g_tvc_ui.drag_x = x0 / S; g_tvc_ui.drag_y = y_body / S;
        }
    } else if (!down && g_tvc_ui.was_down) {
        if (g_tvc_ui.dragging_move || g_tvc_ui.dragging_resize) save_tvc_config();
        g_tvc_ui.dragging_move = false;
        g_tvc_ui.dragging_resize = false;
    } else if (down) {
        if (g_tvc_ui.dragging_resize) {
            const float d = (mx - g_tvc_ui.drag_mx) / (460.0f * S);
            g_tvc_ui.scale = std::clamp(g_tvc_ui.drag_scale + d, 0.75f, 1.85f);
            g_tvc.start_us.store(now - page * page_us, std::memory_order_relaxed);  // keep open while resizing
        } else if (g_tvc_ui.dragging_move) {
            g_tvc_ui.x = std::clamp(g_tvc_ui.drag_x + (mx - g_tvc_ui.drag_mx) / S, 4.0f, std::max(4.0f, (W - total_w) / S));
            g_tvc_ui.y = std::clamp(g_tvc_ui.drag_y + (my - g_tvc_ui.drag_my) / S, 4.0f, std::max(4.0f, (H - body_h) / S));
            g_tvc.start_us.store(now - page * page_us, std::memory_order_relaxed);  // keep open while dragging
        }
    }
    g_tvc_ui.was_down = down;

    const float rsz = 12.0f * U;
    for (int col = 0; col < cols; ++col) {
        const float cx = x0 + col * (col_w + col_gap);
        const int col_rows = std::min(4, show_n - col * 4);
        for (int r = 0; r < col_rows; ++r) {
            const TowerRow& tr = g_tower.rows[base_idx + col * 4 + r];
            const float ry0 = y_body + r * row_h;
            const float ry1 = ry0 + row_h;

            // Position box: iconic red for P1, dark metallic charcoal for P2..P22
            const ImU32 pos_top = (tr.pos == 1) ? IM_COL32(226, 28, 28, 248) : IM_COL32(78, 84, 98, 244);
            const ImU32 pos_bot = (tr.pos == 1) ? IM_COL32(168, 14, 14, 248) : IM_COL32(42, 46, 56, 246);
            f1_grad_rect(dl, ImVec2(cx, ry0), ImVec2(cx + pos_w, ry1), pos_top, pos_bot);

            // Driver name box: crisp 2006 white/silver bar (soft amber tint if player's own car)
            const ImU32 nm_top = tr.is_human ? IM_COL32(255, 240, 196, 246) : IM_COL32(246, 248, 252, 244);
            const ImU32 nm_bot = tr.is_human ? IM_COL32(236, 206, 134, 246) : IM_COL32(212, 217, 226, 244);
            f1_grad_rect(dl, ImVec2(cx + pos_w, ry0), ImVec2(cx + pos_w + name_w, ry1), nm_top, nm_bot);

            // Value box: iconic red for P1 "Leader" (matching real 2006 F1 TV HUD), deep charcoal for all others
            const bool is_leader_cell = (!stops_mode && !tr.is_dnf && !tr.is_in_pit && tr.pos == 1);
            const ImU32 val_top = is_leader_cell ? IM_COL32(226, 28, 28, 248) : IM_COL32(26, 29, 36, 242);
            const ImU32 val_bot = is_leader_cell ? IM_COL32(168, 14, 14, 248) : IM_COL32(12, 14, 18, 246);
            f1_grad_rect(dl, ImVec2(cx + pos_w + name_w, ry0), ImVec2(cx + col_w, ry1), val_top, val_bot);

            // Position number
            char pbuf[8];
            snprintf(pbuf, sizeof(pbuf), "%d", tr.pos);
            const float pw = text_w(F.medium, rsz, pbuf);
            f1_shadow_text(dl, F.medium, rsz, ImVec2(cx + (pos_w - pw) * 0.5f, ry0 + 2.5f * U), WHITE, pbuf, U);

            // Driver surname
            const char* dname = tr.name[0] ? tr.name : tr.code;
            text(dl, F.medium, rsz, ImVec2(cx + pos_w + 6.0f * U, ry0 + 2.5f * U), IM_COL32(18, 20, 26, 255), dname);

            // Right value: Pit Stops or Gap to Leader
            char vbuf[20];
            ImU32 vcol = WHITE;
            if (tr.is_dnf) {
                snprintf(vbuf, sizeof(vbuf), "OUT");
                vcol = IM_COL32(226, 92, 92, 255);
            } else if (tr.is_in_pit && !stops_mode) {
                snprintf(vbuf, sizeof(vbuf), "PIT");
                vcol = IM_COL32(246, 178, 34, 255);
            } else if (stops_mode) {
                snprintf(vbuf, sizeof(vbuf), "%u %s", (unsigned)tr.stops_num,
                         tr.stops_num == 1 ? "Stop" : "Stops");
            } else if (tr.pos == 1) {
                snprintf(vbuf, sizeof(vbuf), "Leader");
                vcol = WHITE;
            } else {
                snprintf(vbuf, sizeof(vbuf), "%s", tr.leader_gap);
            }
            const float vw = text_w(F.medium, rsz, vbuf);
            f1_shadow_text(dl, F.medium, rsz, ImVec2(cx + col_w - 6.0f * U - vw, ry0 + 2.5f * U), vcol, vbuf, U);

            // Internal row dividers
            if (r > 0) dl->AddLine(ImVec2(cx, ry0), ImVec2(cx + col_w, ry0), IM_COL32(160, 168, 182, 185), 1.0f);
            dl->AddLine(ImVec2(cx + pos_w, ry0), ImVec2(cx + pos_w, ry1), IM_COL32(22, 24, 30, 190), 1.0f);
            dl->AddLine(ImVec2(cx + pos_w + name_w, ry0), ImVec2(cx + pos_w + name_w, ry1), IM_COL32(22, 24, 30, 190), 1.0f);
        }
        f1_frame(dl, ImVec2(cx, y_body), ImVec2(cx + col_w, y_body + col_rows * row_h), U);
    }

    // Subtle bottom-right resize grip on the last column
    const ImU32 grip_col = g_tvc_ui.hover_grip ? IM_COL32(255, 255, 255, 240) : IM_COL32(220, 224, 232, 145);
    const float g1 = 5.0f * U, g2 = 10.5f * U, gt = std::max(1.3f, 1.4f * S);
    dl->AddLine(ImVec2(x1 - g1, y1 - 1.0f), ImVec2(x1 - 1.0f, y1 - g1), grip_col, gt);
    dl->AddLine(ImVec2(x1 - g2, y1 - 1.0f), ImVec2(x1 - 1.0f, y1 - g2), grip_col, gt);
}

// ------------------------------------------------------------------ Steward / Penalty banner (hle_penalties.cpp)
PenaltyBanner g_pen;
std::atomic<bool> g_pen_active{false};
std::atomic<u64> g_pen_expires{0};

void draw_penalty_banner_locked(ImDrawList* dl, float W, float H) {   // requires g_m
    if (!g_pen.active || g_pen.title.empty()) return;
    const float S = ui_scale(W, H);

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

void draw_mfd_locked(ImDrawList* dl, float W, float H, u64 now, bool lap_on) {   // requires g_m
    if (!g_mfd_ov.visible) return;
    const bool expanded = g_mfd_ov.popup_until_us != 0 && now < g_mfd_ov.popup_until_us;
    const bool pinned_tyre = g_mfd_ov.tyre_code != 0;
    const bool aid_toast = g_mfd_ov.aid_until_us != 0 && now < g_mfd_ov.aid_until_us && !g_mfd_ov.aid_tag.empty();
    if (!expanded && !pinned_tyre && !aid_toast) return;

    const float S = ui_scale(W, H);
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
    if (!g_lap.in_session || !mem::readable(addr::kSessionTickAddr, 4)) return false;
    const u32 tick = ld32(addr::kSessionTickAddr);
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

Fonts make_context() {   // a new Dear ImGui context, made the current one
    ImGui::SetCurrentContext(ImGui::CreateContext());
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
    return {add(font_black_italic, font_black_italic_size), add(font_semibold_italic, font_semibold_italic_size),
            add(font_medium, font_medium_size)};
}
void imgui_init() { F = make_context(); }

// the textures ImGui made, changed or dropped for this frame; true when any did
bool update_textures(const ImDrawData* dd) {
    bool changed = false;
    if (dd->Textures)
        for (ImTextureData* tex : *dd->Textures) {
            if (tex->Status == ImTextureStatus_WantCreate || tex->Status == ImTextureStatus_WantUpdates) {
                SoftTex& st = g_texes[tex];
                st = {tex->Width, tex->Height, (const u8*)tex->Pixels};   // (RGBA32, ImGui's default format)
                tex->SetTexID((ImTextureID)(uintptr_t)&st);
                tex->SetStatus(ImTextureStatus_OK);
                changed = true;
            } else if (tex->Status == ImTextureStatus_WantDestroy && tex->UnusedFrames > 0) {
                g_texes.erase(tex);
                tex->SetTexID(ImTextureID_Invalid);
                tex->SetStatus(ImTextureStatus_Destroyed);
            }
        }
    return changed;
}
}  // namespace

void draw_image(u32 w, u32 h, const ImageDraw& draw, std::vector<u32>& out) {
    // (a context of its own: called by the renderer in the middle of a frame, on the thread frame() runs on)
    static ImGuiContext* ctx = nullptr;
    static Fonts fonts;
    ImGuiContext* const prev = ImGui::GetCurrentContext();
    if (!ctx) {
        fonts = make_context();
        ctx = ImGui::GetCurrentContext();
    }
    ImGui::SetCurrentContext(ctx);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2((float)w, (float)h);
    io.DeltaTime = 1.0f / 60.0f;
    ImGui::NewFrame();
    draw(ImGui::GetForegroundDrawList(), {fonts.black, fonts.semi});
    ImGui::Render();
    update_textures(ImGui::GetDrawData());
    Target t;
    t.w = w;
    t.h = h;
    t.px.assign((size_t)w * h, 0);
    raster_lists(t, ImGui::GetDrawData(), nullptr, 0);
    ImGui::SetCurrentContext(prev);
    for (u32& p : t.px)
        if (const u32 a = p >> 24; a && a < 255) {   // straight alpha
            u32 v = a << 24;
            for (int c = 0; c < 24; c += 8) v |= std::min(((p >> c & 255) * 255 + a / 2) / a, 255u) << c;
            p = v;
        }
    out = std::move(t.px);
}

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

void toggle_weather_forecast() {
    if (g_online_image) return;
    const int cur = g_wx_manual.load(std::memory_order_relaxed);
    const bool auto_now = g_wx_enabled.load(std::memory_order_relaxed) && g_wx.valid && g_wx.is_race &&
                          g_wx.max_lap <= 0 && g_wx.session_tick < 720;
    const bool currently_shown = (cur > 0) || (cur == 0 && auto_now);
    const int next = currently_shown ? -1 : 1;
    g_wx_manual.store(next, std::memory_order_relaxed);
    show_note(next > 0 ? "Weather Forecast: ON" : "Weather Forecast: OFF", 1300000);
}

void toggle_tv_classification() {
    if (g_online_image) return;
    init_tv_class_once();
    const u64 now = time_usec();
    if (!tv_class_active(now)) {
        g_tvc.mode.store(0, std::memory_order_relaxed);
        g_tvc.start_us.store(now, std::memory_order_relaxed);
        show_note("TV Classification: GAPS (Shift+F8)", 1300000);
    } else if (g_tvc.mode.load(std::memory_order_relaxed) == 0 && g_tower.is_race_mode) {
        g_tvc.mode.store(1, std::memory_order_relaxed);
        g_tvc.start_us.store(now, std::memory_order_relaxed);
        show_note("TV Classification: PIT STOPS (Shift+F8)", 1300000);
    } else {
        g_tvc.start_us.store(0, std::memory_order_relaxed);
        show_note("TV Classification: OFF", 1100000);
    }
}

void set_cover(bool on) { g_cover = on; }

void show_note(const std::string& text, u64 duration_us) {
    std::lock_guard lk(g_m);
    show_note_locked(text, duration_us);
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
    const bool tvc_on = !photo && g_tower.in_race && g_tower.count >= 2 && tv_class_active(now);
    static bool wx_init = false;
    if (!wx_init) { g_wx_enabled.store(weather_forecast_env_on(), std::memory_order_relaxed); wx_init = true; }
    sample_weather_forecast(now);
    const int wx_man = g_wx_manual.load(std::memory_order_relaxed);
    const bool wx_auto = g_wx_enabled.load(std::memory_order_relaxed) && g_wx.valid && g_wx.is_race &&
                         g_wx.max_lap <= 0 && g_wx.session_tick < 720;
    const bool wx_on = !photo && g_wx.valid && ((wx_man > 0) || (wx_man == 0 && wx_auto));
    if (!g_open.load() && !g_bar_active.load() && !photo && !fps_on && !lap_on && !speed_on && !tower_on && !tvc_on && !wx_on && !pen_on && !mfd_on && !note_on && !cover_on && !tv_on)
        return false;
    std::lock_guard lk(g_m);
    static bool inited = false;
    bool dialog = g_open.load() && g_st.kind != Kind::None;
    if (dialog) {
        if (!inited) { imgui_init(); inited = true; }
        update_locked(pressed(g_st.serial));
        dialog = g_st.kind != Kind::None;   // (answered)
    }
    bool show_bar = false;
    bool show_photo = false;
    if (!dialog && photo) {
        if (!inited) { imgui_init(); inited = true; }
        photo_mouse_locked((float)win_w, (float)win_h);
        show_photo = g_photo.shown;
    }
    if (!dialog && !photo && g_bar_active.load()) {
        if (!inited) { imgui_init(); inited = true; }   // (the layout measures text)
        bar_mouse_locked((float)win_w, (float)win_h);
        show_bar = bar_visible_locked((float)win_w, (float)win_h);
    }
    if (!dialog && !show_bar && !show_photo && !fps_on && !lap_on && !speed_on && !tower_on && !tvc_on && !wx_on && !pen_on && !mfd_on && !note_on && !cover_on && !tv_on) return false;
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
    if (dialog) draw_dialog_locked(dl, (float)win_w, (float)win_h);
    else if (show_photo) draw_photo_locked(dl, (float)win_w, (float)win_h);
    if (lap_on && !dialog) draw_laptimes(dl, (float)win_w, (float)win_h);
    if (tower_on && !dialog) {
        tower_mouse_locked((float)win_w, (float)win_h);
        draw_timing_tower(dl, (float)win_w, (float)win_h);
    }
    if (tvc_on && !dialog) draw_tv_classification(dl, (float)win_w, (float)win_h, now, show_bar);
    if (mfd_on && !dialog) draw_mfd_locked(dl, (float)win_w, (float)win_h, now, lap_on);
    if (wx_on && !dialog) draw_weather_forecast(dl, (float)win_w, (float)win_h, lap_on, mfd_on);
    if (pen_on && !dialog) draw_penalty_banner_locked(dl, (float)win_w, (float)win_h);
    if (note_on && !dialog) draw_note_locked(dl, (float)win_w, (float)win_h);

    // Split draw list: everything above is slow/static (cached in g_static_target);
    // Replay bar, FPS, and Speedometer below update at up to 60 Hz and only re-rasterise/upload their own tiles.
    if (dl->CmdBuffer.Size > 0 && dl->CmdBuffer.back().ElemCount > 0) dl->AddDrawCmd();
    const int fast_cmd_start = (dl->CmdBuffer.Size > 0 && dl->CmdBuffer.back().ElemCount == 0)
                                   ? (dl->CmdBuffer.Size - 1)
                                   : dl->CmdBuffer.Size;
    if (!dialog && show_bar) draw_bar_locked(dl, (float)win_w, (float)win_h);
    if (fps_on) draw_fps(dl, (float)win_w, (float)win_h);
    if (speed_on && !dialog) draw_speed(dl, (float)win_w, (float)win_h);

    ImGui::Render();
    ImDrawData* dd = ImGui::GetDrawData();
    const bool tex_changed = update_textures(dd);
    static Target g_static_target;
    static u64 g_fast_hash = 0;
    u64 h_static = 0, h_fast = 0;
    hash_draw_layers(dd, dl, fast_cmd_start, h_static, h_fast);
    const bool size_changed = (g_target.w != win_w || g_target.h != win_h);
    const bool static_changed = (h_static != g_hash) || tex_changed || size_changed;
    const bool fast_changed = (h_fast != g_fast_hash);
    if (static_changed || fast_changed) {
        g_target.w = win_w;
        g_target.h = win_h;
        g_target.px.resize((size_t)win_w * win_h);
        raster_layered(g_target, g_static_target, dd, dl, fast_cmd_start, static_changed);
        g_hash = h_static;
        g_fast_hash = h_fast;
        g_image_serial++;
    }
    out->w = g_target.w;
    out->h = g_target.h;
    out->px = g_target.px.data();
    out->serial = g_image_serial;
    out->dirty = g_target.dirty.empty() ? nullptr : g_target.dirty.data();
    out->dirty_count = (u32)g_target.dirty.size();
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
    const u32 tl = mem::readable(addr::kTimingListPtr, 4) ? ld32(addr::kTimingListPtr) : 0;
    if (!tl || !mem::readable(tl + addr::kTlCarsTableOff, addr::kTeamCount * addr::kTeamStride) || !mem::readable(entity, 0x70)) return {};
    for (u32 t = 0; t < (u32)addr::kTeamCount; t++)
        for (u32 s = 0; s < (u32)addr::kSeatsPerTeam; s++) {
            if (ld32(tl + addr::kTlCarsTableOff + t * addr::kTeamStride + s * addr::kSeatStride) != entity) continue;
            char b[8] = {};
            read_driver_code(ld32(entity + addr::kCarSlotOff), t * (u32)addr::kSeatsPerTeam + s, (ld32(entity + addr::kCarControlFlagsOff) & addr::kCarHumanBit) != 0, b);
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
