// Sun exposure range (launcher Video > "Sun exposure", F9 in the game). The tone mapping divides every shader's colour
// by the scene luminance L that sub_0043EAB8 measures each frame from the sky and sun occlusion counts (PROGRESS.md
// 2026-12-06): L = (geometry x (pixels - sky) + sky x skyLum + sun x sunLum) / pixels, so facing the sun L grows to
// several times the track's HDR.Fixed Geometry Luminance and the picture darkens, as on the PS3.
//  - exposure_probe runs before the adaptation step (EBOOT 0x43EBA8, ONLINE.BIN 0x3FC1CC: tools/recomp.py PROBES), with
//    f13 = this frame's target L and r31 = env + 0x410 (+0 target, +4 adapted, +16/+20/+24 geometry, sky, sun
//    luminance). It caps the target at range x the geometry luminance; the game adapts towards the capped value at its
//    own rate. Range 1: no darkening at all; 0: unlimited (the original).
//  - F1CE_EXPOSURE = <range> (the launcher's presets) or "custom": F1CE_EXPOSURE_CUSTOM, else that key of
//    f1ce_launcher.ini [options] (the last range set with F9). Unset: unlimited.
//  - F9 / Shift+F9: brighter / darker towards the sun (one STEPS entry down / up; past 16 unlimited), Ctrl+F9:
//    unlimited.
//    Each change is saved as the custom range (F1CE_EXPOSURE=custom) in f1ce_launcher.ini.
//  - F1CE_EXPOSURE_LOG=1: target, capped target and adapted L once per second; 2: every frame.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "../launcher/ini.h"
#include "kernel.h"
#include "photo.h"

void ingame_setting_note(const char* key, const char* v);   // hle_settings.cpp

namespace {
// the F9 steps (Bahrain sunset, AI driving: open sky x1.8..2.8 of the geometry luminance, the sun in view x8..14)
constexpr float STEPS[] = {1.0f, 1.25f, 1.5f, 1.75f, 2.0f, 2.25f, 2.5f, 2.75f, 3.0f, 3.5f, 4.0f,
                           4.5f, 5.0f, 6.0f, 7.0f, 8.0f, 10.0f, 12.0f, 14.0f, 16.0f};
constexpr int NSTEPS = sizeof(STEPS) / sizeof(STEPS[0]);
constexpr float RANGE_MIN = STEPS[0], RANGE_MAX = STEPS[NSTEPS - 1];

const char* ini_file() { return getenv("F1CE_WHEEL_INI") ? getenv("F1CE_WHEEL_INI") : "f1ce_launcher.ini"; }

float valid(float r) { return r >= RANGE_MIN && r <= RANGE_MAX ? r : 0.0f; }

// an F1CE_EXPOSURE value (null: unlimited); "custom" reads the custom range, from the ini once the game has started
// (F9 and the game's Display Settings change it there)
float range_of(const char* e, bool started) {
    if (!e || !*e) return 0.0f;
    if (strcmp(e, "custom")) return valid((float)atof(e));
    if (const char* v = getenv("F1CE_EXPOSURE_CUSTOM"); v && !started) return valid((float)atof(v));
    Ini ini;
    ini.load(ini_file());
    const std::string* v = ini.get("options", "F1CE_EXPOSURE_CUSTOM");
    return v ? valid((float)atof(v->c_str())) : 0.0f;
}
std::atomic<float> g_range{range_of(getenv("F1CE_EXPOSURE"), false)};
}  // namespace

// the game's Display Settings (hle_settings.cpp, which saves the choice)
void exposure_set(const char* v) {
    g_range = range_of(v, true);
    LOG_I("sun exposure range %.2f (0 = unlimited)", g_range.load());
}

std::string exposure_label(float r) {
    char b[64];
    if (r == 0.0f) snprintf(b, sizeof(b), "Sun exposure: original (unlimited)");
    else if (r == RANGE_MIN) snprintf(b, sizeof(b), "Sun exposure: x1.0 (no darkening)");
    else snprintf(b, sizeof(b), "Sun exposure: x%g", r);
    return b;
}

// F9: dir -1 brighter (smaller range), +1 darker, 0 unlimited; returns the new range, saved as the custom one
float exposure_step(int dir) {
    float r = g_range.load();
    int i = NSTEPS;   // (unlimited: one past the last step)
    if (r > 0.0f)
        for (i = 0; i < NSTEPS - 1 && STEPS[i] < r - 0.001f; i++) {}   // the step at or above a value not in the table
    i = dir == 0 ? NSTEPS : std::max(0, std::min(NSTEPS, i + dir));
    r = i < NSTEPS ? STEPS[i] : 0.0f;
    g_range = r;
    LOG_I("sun exposure range %.2f (0 = unlimited)", r);
    Ini ini;
    ini.load(ini_file());
    char v[16];
    snprintf(v, sizeof(v), "%g", r);
    ini.set("options", "F1CE_EXPOSURE", "custom");
    ingame_setting_note("F1CE_EXPOSURE", "custom");
    ini.set("options", "F1CE_EXPOSURE_CUSTOM", v);
    if (!ini.save(ini_file())) LOG_W("sun exposure: could not save %s", ini_file());
    return r;
}

void exposure_probe(PPUContext& c) {
    const u32 env = (u32)c.r[31];
    const float geom = ldf32(env + 16), target = (float)c.f[13].d, r = g_range.load(std::memory_order_relaxed);
    if (r > 0.0f && geom > 0.0f && target > geom * r) c.f[13].d = (double)(geom * r);
    photo::exposure(c.f[13].d, c.f[12].d, geom, r);   // Photo Mode's own (f12: the adapted L)
    static const int log = getenv("F1CE_EXPOSURE_LOG") ? atoi(getenv("F1CE_EXPOSURE_LOG")) : 0;
    if (log) {
        static u64 last = 0;
        const u64 now = time_usec();
        if (log > 1 || now - last >= 1000000) {
            last = now;
            LOG_I("exposure: geometry %.3f target %.3f (x%.2f) -> %.3f, adapted %.3f, rate %.4f, range %.1f, sample mode %u (x%.0f)", geom,
                  target, geom > 0.0f ? target / geom : 0.0f, (float)c.f[13].d, ldf32(env + 4), ldf32(env + 36), r, (u32)c.r[9],
                  ldf32((u32)c.r[2] + 12776));
        }
    }
}
