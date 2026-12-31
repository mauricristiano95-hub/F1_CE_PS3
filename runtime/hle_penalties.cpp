// Realistic F1 penalty rules (F1CE_PENALTY_MODE) and mechanical failures (F1CE_RELIABILITY):
//
// 1) Penalty system (F1CE_PENALTY_MODE, launcher "Penalty system"):
//    In retail F1 CE, corner cutting (0x12DAE8 inside 0x12E6D4), collisions (0x12E6D4 / 0x12F644), ignoring blue flags
//    (0x12EE50 inside 0x130EAC), yellow-flag overtakes (0x12F220 inside 0x130EAC), and 0x120658 all impose an artificial
//    on-track rev-limiter slowdown (car + 0xEC bit 0x200000, car + 0xF0 bit 0x800, end tick at car + 0x11C, cumulative
//    counter at car + 0x12A).
//
//    When F1CE_PENALTY_MODE is enabled:
//      drivethrough (1): strips the artificial rev-limiter slowdown for the human car; keeps retail lap invalidation
//                        (car + 0xBA) intact in Practice/Qualifying/Time Trial; in Races:
//                        - Accidental / minor cuts (< 0.45 s gained, no position gained): 2 Steward Warnings, then a
//                          Drive-Through penalty on the 3rd offence (pass through pit lane within 3 laps without
//                          stopping at the pit box, or receive a native Black Flag disqualification via 0x12BBE0).
//                        - Blatant / exploitable shortcuts (>= 0.45 s real time gained measured against the track's
//                          racing-line speed profile, or overtaking off-track): opens a 5-second "Give Back Time"
//                          window. Lifting to return the gained time downgrades it to a Steward Warning; keeping the
//                          illegal advantage past 5 s issues an immediate Drive-Through penalty (anti-exploit).
//      strict       (2): 0 free warnings (immediate Drive-Through on every race offence).
//      warnings     (3): strips rev-limiter slowdown and shows Steward Warnings only (no Drive-Through/DQ).
//
// 2) Mechanical failures (F1CE_RELIABILITY, launcher "Mechanical failures"):
//    In retail F1 CE, sub_0010CBBC rolls per-car mechanical failure distances over a 300 km reference race using each
//    team's reliability probabilities (phys + 4252/4256/4260/4268/4272) and allowed bitmask (phys + 4428). Because 21 AI
//    cars roll every race vs 1 human car (and Reduced rules strip engine blowout bits 0x1/0x40000000), players almost
//    never experience mechanical DNFs themselves despite full native support (75% power loss warning, EngineSmoke.bpe,
//    gearbox lock, hydraulics, suspension, native DNF screen).
//    When enabled, mechanical_failures_hook (0x10CBBC) unlocks the full failure bitmask (0x7FFE3FFF) for the human car
//    in Races and scales failure probabilities cleanly while preserving 2006 team reliability hierarchy.
#include <algorithm>
#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>

#include "kernel.h"
#include "overlay.h"
#include "mods.h"
#include "reliability_2006.h"
#include "hle_career_suspend.h"
#include "pit_state.h"

// (weak: f1ce_online is translated from ONLINE.BIN without these EBOOT-only functions or hooks)
__attribute__((weak)) void sub_0012E6D4(PPUContext& __restrict c);
__attribute__((weak)) void sub_00130EAC(PPUContext& __restrict c);
__attribute__((weak)) void sub_00120658(PPUContext& __restrict c);
__attribute__((weak)) void sub_0012BBE0(PPUContext& __restrict c);
__attribute__((weak)) void sub_00151BDC(PPUContext& __restrict c);
__attribute__((weak)) void sub_0010CBBC(PPUContext& __restrict c);
__attribute__((weak)) void sub_0010E54C(PPUContext& __restrict c);

// From runtime/hle_ai.cpp: expected racing-line travel time (s) between normalized lap progresses p0 -> p1.
float hle_ai_expected_segment_time(float p0, float p1);

namespace {

// Only a native scheduled blowout on the current player's live car qualifies.
std::atomic<u32> blown_engine_car{0};
std::atomic<bool> career_engine_dnf{false};
struct GridCar {
    u32 entity{};
    reliability2006::Plan plan{};
    const char* activated{};
    bool result_logged{};
};
std::array<GridCar, 22> grid{};
u32 grid_track{};
bool g_pen_pending_restore = false;
bool g_pen_restore_engine_blown = false;
bool g_grid_pending_restore = false;
std::array<bool, 22> g_grid_restored_slots{};

float ldf(u32 ea) { return std::bit_cast<float>(ld32(ea)); }
void stf(u32 ea, float v) { st32(ea, std::bit_cast<u32>(v)); }

enum class PenaltyMode { original, drivethrough, strict, warnings };
enum class ReliabilityMode { original, original_player, realistic, realistic_full, dynamic, high };

PenaltyMode penalty_mode() {
    static const PenaltyMode mode = [] {
        const char* e = getenv("F1CE_PENALTY_MODE");
        if (!e || !*e) return PenaltyMode::original;
        std::string s(e);
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        if (s == "0" || s == "off" || s == "original") return PenaltyMode::original;
        if (s == "1" || s == "drivethrough" || s == "dt") return PenaltyMode::drivethrough;
        if (s == "2" || s == "strict") return PenaltyMode::strict;
        if (s == "3" || s == "warnings" || s == "warn") return PenaltyMode::warnings;
        return PenaltyMode::original;
    }();
    return mode;
}

ReliabilityMode reliability_mode() {
    static const ReliabilityMode mode = [] {
        const char* e = getenv("F1CE_RELIABILITY");
        if (!e || !*e) return ReliabilityMode::original;
        std::string s(e);
        for (char& ch : s) ch = (char)tolower((unsigned char)ch);
        if (s == "0" || s == "off" || s == "original") return ReliabilityMode::original;
        if (s == "original_player" || s == "native_player" || s == "cm") return ReliabilityMode::original_player;
        if (s == "1" || s == "realistic" || s == "player") return ReliabilityMode::realistic;
        if (s == "realistic_full" || s == "realistic_all" || s == "realistic_noprotect" || s == "unprotected")
            return ReliabilityMode::realistic_full;
        if (s == "3" || s == "dynamic" || s == "balanced" || s == "fair") return ReliabilityMode::dynamic;
        if (s == "2" || s == "high" || s == "dramatic") return ReliabilityMode::high;
        return ReliabilityMode::original;
    }();
    return mode;
}

bool is_human_car(u32 car) {
    if (!car || !mem::readable(car + 0x70, 4)) return false;
    if (ld32(car + 0x64) & 2u) return true;
    if (!mem::readable(0x100DB3B8, 4)) return false;
    const u32 tl = ld32(0x100DB3B8);
    if (!tl) return false;
    const u32 slot = ld32(car + 0x6C);
    if (slot < 22 && mem::readable(tl + 0x1A5C + 4 * slot, 4) && ld32(tl + 0x1A5C + 4 * slot) == 0)
        return true;
    return false;
}

u32 cur_session_tick() {
    return mem::readable(0x100DB35C, 4) ? ld32(0x100DB35C) : 0;
}

float session_tick_hz() {
    if (mem::readable(0x10041BA4, 4)) {
        float hz = std::bit_cast<float>(ld32(0x10041BA4));
        if (hz >= 25.0f && hz <= 120.0f) return hz;
    }
    return 59.94f;
}

u32 race_total_laps() {
    if (!mem::readable(0x100DB3B8, 4)) return 0;
    const u32 tl = ld32(0x100DB3B8);
    if (!tl || !mem::readable(tl + 0x1A24, 4)) return 0;
    return ld32(tl + 0x1A24);
}

u32 track_length_m() {
    if (!mem::readable(0x100DB3B8, 4)) return 5000;
    const u32 tl = ld32(0x100DB3B8);
    if (!tl || !mem::readable(tl + 0x7FC, 4)) return 5000;
    const u32 len = ld32(tl + 0x7FC);
    return (len >= 1500 && len <= 12000) ? len : 5000;
}

float car_lap_progress(u32 car) {
    if (!car || !mem::readable(car + 0x54, 4)) return 0.0f;
    const float p = ldf(car + 0x54);
    return (std::isfinite(p) && p >= 0.0f && p <= 1.0f) ? p : 0.0f;
}

int car_race_pos(u32 car) {
    if (!car || !mem::readable(car + 0x5E, 1)) return 0;
    return (int)(s8)ld8(car + 0x5E);
}

float expected_segment_time(float p0, float p1) {
    const float cached = hle_ai_expected_segment_time(p0, p1);
    if (cached > 0.0f) return cached;
    float dp = p1 - p0;
    if (dp < -0.5f) dp += 1.0f;
    if (dp <= 0.0f || dp > 0.35f) return 0.0f;
    return (dp * (float)track_length_m()) / 52.0f;
}

// Pit zone of a car (car +0x68, top 4 bits, set from the ground under it). A visit goes 6 -> 3 -> 2 -> 1 -> 5 -> 4 -> 6:
//   6 = on the track in a race (7 = before the start / until it is on the racing track, 0 in other sessions),
//   3 = entry road, 2 / 1 = pit lane, 5 / 4 = exit.
// Up to 0.9 this code took 0 for the track and 3 for a stop in the box: no Drive-Through could be served, and after a
// pit visit the deadline was never checked again. The box itself is the pit phase (car +0x68, bits 23-25): 4 = the car
// stands in its box (set by 0x151640, with the time in +0x84), 7 = released.
u32 pit_zone(u32 car) { return pit::zone_of(ld32(car + 0x68)); }
u32 pit_phase(u32 car) { return pit::phase_of(ld32(car + 0x68)); }
using pit::in_lane;
using pit::on_track;

int penalty_test_mode();

struct PenaltyState {
    u32 track_logic = 0;
    u32 human_car = 0;
    u32 last_tick = 0;
    u32 last_offence_tick = 0;
    u16 last_pen_cnt = 0;
    int warnings = 0;
    bool dt_active = false;
    bool in_pit_lane = false;
    bool stopped_in_box = false;
    bool dq_issued = false;
    u32 last_zone = 6, last_phase = 0;
    int dt_deadline_lap = 0;
    int last_banner_laps_left = -999;

    // Off-track excursion tracking (to measure real time gained vs racing line)
    bool off_track = false;
    u32 off_entry_tick = 0;
    float off_entry_progress = 0.0f;
    int off_entry_pos = 0;
    bool off_severe_cut = false;
    // Remember the most recent completed excursion briefly (sub_0012DAE8 issues the penalty right on rejoin)
    u32 last_exc_end_tick = 0;
    float last_exc_gain_s = 0.0f;
    bool last_exc_pos_gained = false;
    bool last_exc_severe = false;
    int last_exc_entry_pos = 0;

    // 5-second "Give Back Time" anti-exploit window for deliberate shortcuts
    bool gb_active = false;
    float gb_remaining_s = 0.0f;
    float gb_initial_s = 0.0f;
    bool gb_must_yield_pos = false;
    int gb_entry_pos = 0;
    u32 gb_deadline_tick = 0;
    u32 gb_last_tick = 0;
    float gb_last_progress = 0.0f;
    u32 gb_last_ui_tick = 0;
};

PenaltyState g_ps;

void reset_state(u32 tl, u32 car, u32 tick) {
    g_ps = {};
    g_ps.track_logic = tl;
    g_ps.human_car = car;
    g_ps.last_tick = tick;
    g_ps.last_pen_cnt = (car && mem::readable(car + 0x12A, 2)) ? ld16(car + 0x12A) : 0;
    overlay::set_penalty_banner({});
}

void show_toast(overlay::PenaltySeverity sev, const std::string& title, const std::string& sub, u64 dur_ms) {
    overlay::PenaltyBanner b;
    b.active = true;
    b.severity = sev;
    b.title = title;
    b.subtitle = sub;
    b.expires_at_us = dur_ms ? (time_usec() + dur_ms * 1000ull) : 0;
    overlay::set_penalty_banner(b);
}

void update_dt_banner(int laps_left) {
    if (g_ps.in_pit_lane) {
        show_toast(overlay::PenaltySeverity::Serving,
                   "SERVING DRIVE-THROUGH",
                   "Drive straight through pit lane (no stop)", 0);
        return;
    }
    char sub[96];
    if (laps_left <= 0) snprintf(sub, sizeof(sub), "BOX THIS LAP OR BLACK FLAG!");
    else if (laps_left == 1) snprintf(sub, sizeof(sub), "Serve within 1 lap (pit lane pass-through)");
    else snprintf(sub, sizeof(sub), "Serve within %d laps (pit lane pass-through)", laps_left);
    show_toast(overlay::PenaltySeverity::DriveThrough, "DRIVE-THROUGH PENALTY", sub, 0);
}

void issue_drive_through(u32 car, u32 total_laps, const char* reason_sub) {
    const int cur_lap = (int)(s16)ld16(car + 0x5C);
    g_ps.warnings = 0;
    g_ps.gb_active = false;
    g_ps.dt_active = true;
    g_ps.in_pit_lane = false;
    g_ps.stopped_in_box = false;
    g_ps.dt_deadline_lap = std::min((int)total_laps, cur_lap + 3);
    const int laps_left = std::max(0, g_ps.dt_deadline_lap - cur_lap);
    g_ps.last_banner_laps_left = laps_left;
    LOG_I("penalty: DRIVE-THROUGH issued on lap %d/%u (%s, serve by lap %d)",
          cur_lap, total_laps, reason_sub ? reason_sub : "3rd offence", g_ps.dt_deadline_lap);
    if (reason_sub && *reason_sub) {
        char sub[128];
        if (laps_left <= 0) snprintf(sub, sizeof(sub), "%s — BOX THIS LAP!", reason_sub);
        else snprintf(sub, sizeof(sub), "%s — serve within %d lap%s", reason_sub, laps_left, laps_left == 1 ? "" : "s");
        show_toast(overlay::PenaltySeverity::DriveThrough, "DRIVE-THROUGH PENALTY", sub, 0);
    } else {
        update_dt_banner(laps_left);
    }
}

void record_steward_warning(u32 car, u32 total_laps, bool from_giveback) {
    const int cur_lap = (int)(s16)ld16(car + 0x5C);
    const int warn_limit = (penalty_mode() == PenaltyMode::strict) ? 0 : 2;
    g_ps.warnings++;
    if (g_ps.warnings <= warn_limit) {
        char title[64], sub[96];
        if (g_ps.warnings < warn_limit) {
            snprintf(title, sizeof(title), "STEWARD WARNING  %d / %d", g_ps.warnings, warn_limit);
            snprintf(sub, sizeof(sub), "%s",
                     from_giveback ? "Time given back — next cut is final warning"
                                   : "Track limits / incident — next is final warning");
            LOG_I("penalty: warning %d/%d on lap %d%s", g_ps.warnings, warn_limit, cur_lap,
                  from_giveback ? " (time given back)" : "");
            show_toast(overlay::PenaltySeverity::Warning, title, sub, 5000);
        } else {
            snprintf(title, sizeof(title), "FINAL WARNING  %d / %d", g_ps.warnings, warn_limit);
            snprintf(sub, sizeof(sub), "%s",
                     from_giveback ? "Time given back — next offence: Drive-Through"
                                   : "Next offence: Drive-Through penalty");
            LOG_I("penalty: final warning %d/%d on lap %d%s", g_ps.warnings, warn_limit, cur_lap,
                  from_giveback ? " (time given back)" : "");
            show_toast(overlay::PenaltySeverity::FinalWarning, title, sub, 5500);
        }
        return;
    }
    issue_drive_through(car, total_laps, nullptr);
}

void strip_rev_limiter(u32 car) {
    const u32 ec = ld32(car + 0xEC);
    const u32 f0 = ld32(car + 0xF0);
    if (ec & 0x10200000u) st32(car + 0xEC, ec & ~0x10200000u);
    if (f0 & 0x00000800u) st32(car + 0xF0, f0 & ~0x00000800u);
    if (ld32(car + 0x11C) != 0) st32(car + 0x11C, 0);
}

void ensure_session_fresh(u32 car, u32 tick) {
    const u32 tl = mem::readable(0x100DB3B8, 4) ? ld32(0x100DB3B8) : 0;
    const u16 pen_cnt = mem::readable(car + 0x12A, 2) ? ld16(car + 0x12A) : 0;
    if (g_pen_pending_restore && tl && car) {
        g_ps.track_logic = tl;
        g_ps.human_car = car;
        g_ps.last_tick = tick;
        g_ps.last_pen_cnt = pen_cnt;
        g_ps.gb_last_tick = tick;
        if (g_pen_restore_engine_blown) {
            blown_engine_car.store(car);
            g_pen_restore_engine_blown = false;
        }
        g_pen_pending_restore = false;
        if (g_ps.dt_active && !g_ps.dq_issued) {
            const int cur_lap = (int)(s16)ld16(car + 0x5C);
            update_dt_banner(std::max(0, g_ps.dt_deadline_lap - cur_lap));
        }
        LOG_I("penalty: restored suspended state on track (warnings=%d dt=%d gb=%d)",
              g_ps.warnings, g_ps.dt_active ? 1 : 0, g_ps.gb_active ? 1 : 0);
        return;
    }
    const bool tick_rewound = (g_ps.last_tick > 60 && tick + 30 < g_ps.last_tick);
    const bool cnt_reset = (pen_cnt < g_ps.last_pen_cnt);
    if (tl != g_ps.track_logic || car != g_ps.human_car || tick_rewound || cnt_reset) {
        reset_state(tl, car, tick);
    }
    g_ps.last_tick = tick;
}

void track_offtrack_excursion(u32 car, u32 tick, u32 ec_flags) {
    const bool now_off = (ec_flags & 0x02000000u) != 0;
    const bool now_sev = (ec_flags & 0x08000000u) != 0;
    if (now_off) {
        if (!g_ps.off_track) {
            g_ps.off_track = true;
            g_ps.off_entry_tick = tick;
            g_ps.off_entry_progress = car_lap_progress(car);
            g_ps.off_entry_pos = car_race_pos(car);
            g_ps.off_severe_cut = now_sev;
        } else if (now_sev) {
            g_ps.off_severe_cut = true;
        }
    } else if (g_ps.off_track) {
        // Just returned to track: compute real time gained vs racing line
        const float hz = session_tick_hz();
        const float actual_s = (tick > g_ps.off_entry_tick) ? ((float)(tick - g_ps.off_entry_tick) / hz) : 0.0f;
        const float exit_p = car_lap_progress(car);
        const float exp_s = expected_segment_time(g_ps.off_entry_progress, exit_p);
        const float gain_s = (exp_s > 0.0f && actual_s > 0.05f) ? std::clamp(exp_s - actual_s, -5.0f, 10.0f) : 0.0f;
        const int cur_pos = car_race_pos(car);
        const bool pos_gained = (g_ps.off_entry_pos > 0 && cur_pos > 0 && cur_pos < g_ps.off_entry_pos);

        g_ps.last_exc_end_tick = tick;
        g_ps.last_exc_gain_s = gain_s;
        g_ps.last_exc_pos_gained = pos_gained;
        g_ps.last_exc_severe = g_ps.off_severe_cut || now_sev;
        g_ps.last_exc_entry_pos = g_ps.off_entry_pos;
        g_ps.off_track = false;
        g_ps.off_severe_cut = false;
    }
}

void update_giveback_banner(u32 tick) {
    const float hz = session_tick_hz();
    const float left_s = (g_ps.gb_deadline_tick > tick) ? ((float)(g_ps.gb_deadline_tick - tick) / hz) : 0.0f;
    char sub[112];
    if (g_ps.gb_must_yield_pos && g_ps.gb_remaining_s <= 0.05f) {
        snprintf(sub, sizeof(sub), "Yield illegal overtake  (%.1fs left or Drive-Through)", left_s);
    } else {
        snprintf(sub, sizeof(sub), "Lift off: %.1fs to give back  (%.1fs left or Drive-Through)",
                 std::max(0.1f, g_ps.gb_remaining_s), left_s);
    }
    show_toast(overlay::PenaltySeverity::FinalWarning, "CORNER CUT — GIVE BACK TIME", sub, 0);
}

void update_giveback(u32 car, u32 tick) {
    if (!g_ps.gb_active || g_ps.dt_active || g_ps.dq_issued) return;

    const u32 c104 = ld32(car + 0x68);
    const u32 f0 = ld32(car + 0xF0);
    if ((c104 & 0x0C000000u) != 0 || (f0 & 0x8000u) != 0) {
        g_ps.gb_active = false;
        overlay::set_penalty_banner({});
        return;
    }

    const float hz = session_tick_hz();
    const float cur_p = car_lap_progress(car);
    if (tick > g_ps.gb_last_tick) {
        const float dt_s = (float)(tick - g_ps.gb_last_tick) / hz;
        if (dt_s > 0.0f && dt_s < 1.0f) {
            const float exp_dt = expected_segment_time(g_ps.gb_last_progress, cur_p);
            // Only count time genuinely given back while staying on track (lifting / slowing down below racing-line pace)
            if (!g_ps.off_track && exp_dt >= 0.0f && dt_s > exp_dt) {
                const float gave_back = dt_s - exp_dt;
                g_ps.gb_remaining_s = std::max(0.0f, g_ps.gb_remaining_s - gave_back);
            }
        }
        g_ps.gb_last_tick = tick;
        g_ps.gb_last_progress = cur_p;
    }

    const int cur_pos = car_race_pos(car);
    const bool pos_ok = !g_ps.gb_must_yield_pos || (cur_pos >= g_ps.gb_entry_pos);
    const u32 total_laps = race_total_laps();

    if (g_ps.gb_remaining_s <= 0.05f && pos_ok) {
        g_ps.gb_active = false;
        LOG_I("penalty: player gave back %.2fs advantage within 5s window -> downgraded to warning", g_ps.gb_initial_s);
        record_steward_warning(car, total_laps, true);
        return;
    }

    if (tick >= g_ps.gb_deadline_tick) {
        g_ps.gb_active = false;
        LOG_I("penalty: 5s Give Back Time EXPIRED (%.2fs still unreturned) -> immediate Drive-Through!",
              g_ps.gb_remaining_s);
        issue_drive_through(car, total_laps, "Shortcut advantage not returned");
        return;
    }

    // Refresh countdown banner ~5 times/second (avoids unnecessary overlay re-rasterisation every frame)
    if (tick >= g_ps.gb_last_ui_tick + (u32)(hz * 0.2f)) {
        g_ps.gb_last_ui_tick = tick;
        update_giveback_banner(tick);
    }
}

void on_offence(u32 car, u32 tick, bool retail_severe_cut) {
    const PenaltyMode mode = penalty_mode();
    const u32 cooldown = (u32)(session_tick_hz() * 4.0f);   // 4 s debounce so one corner cut counts once
    if (g_ps.last_offence_tick != 0 && tick >= g_ps.last_offence_tick && (tick - g_ps.last_offence_tick) < cooldown) {
        return;
    }
    g_ps.last_offence_tick = tick;

    const u32 total_laps = race_total_laps();
    const bool is_race = (total_laps >= 2);
    const int cur_lap = (int)(s16)ld16(car + 0x5C);

    if (!is_race) {
        LOG_I("penalty: track limits in non-race session (lap invalidated, no rev limiter)");
        show_toast(overlay::PenaltySeverity::Info, "TRACK LIMITS", "Lap time invalidated (no slowdown)", 4000);
        return;
    }

    if (g_ps.dq_issued) return;

    if (mode == PenaltyMode::warnings) {
        g_ps.warnings++;
        char t[64];
        snprintf(t, sizeof(t), "STEWARD WARNING  #%d", g_ps.warnings);
        LOG_I("penalty: warning #%d on lap %d (warnings-only mode)", g_ps.warnings, cur_lap);
        show_toast(overlay::PenaltySeverity::Warning, t, "Track limits / incident (no slowdown)", 4500);
        return;
    }

    if (g_ps.dt_active) {
        LOG_I("penalty: additional offence on lap %d while Drive-Through already pending", cur_lap);
        return;
    }

    if (mode == PenaltyMode::strict) {
        issue_drive_through(car, total_laps, nullptr);
        return;
    }

    // Measure whether this offence was a deliberate / exploitable shortcut (real time gain or illegal overtake)
    const float hz = session_tick_hz();
    float gain_s = 0.0f;
    bool pos_gained = false;
    bool severe = retail_severe_cut;
    int entry_pos = 0;

    bool has_excursion = false;
    if (g_ps.off_track) {
        const float actual_s = (tick > g_ps.off_entry_tick) ? ((float)(tick - g_ps.off_entry_tick) / hz) : 0.0f;
        const float exp_s = expected_segment_time(g_ps.off_entry_progress, car_lap_progress(car));
        if (exp_s > 0.0f && actual_s > 0.05f) {
            gain_s = std::clamp(exp_s - actual_s, -5.0f, 10.0f);
            has_excursion = true;
        }
        const int cur_pos = car_race_pos(car);
        pos_gained = (g_ps.off_entry_pos > 0 && cur_pos > 0 && cur_pos < g_ps.off_entry_pos);
        severe = severe || g_ps.off_severe_cut;
        entry_pos = g_ps.off_entry_pos;
    } else if (g_ps.last_exc_end_tick != 0 && tick >= g_ps.last_exc_end_tick &&
               (tick - g_ps.last_exc_end_tick) <= (u32)(hz * 2.5f)) {
        gain_s = g_ps.last_exc_gain_s;
        pos_gained = g_ps.last_exc_pos_gained;
        severe = severe || g_ps.last_exc_severe;
        entry_pos = g_ps.last_exc_entry_pos;
        has_excursion = true;
    }

    // Running wide without cutting a chicane, gaining a position, or gaining time
    // (e.g. running wide at France T5 and losing >= 0.15s) should not cost a Steward Warning.
    if (has_excursion && !pos_gained && !severe && !g_ps.gb_active && gain_s <= -0.15f) {
        LOG_I("penalty: off-track excursion on lap %d with no advantage (gain %+.2fs) -> no warning",
              cur_lap, gain_s);
        return;
    }

    const bool blatant_shortcut = (gain_s >= 0.45f) || pos_gained || (severe && gain_s >= 0.25f);
    if (blatant_shortcut && !g_ps.gb_active) {
        const float target_s = std::clamp(std::max(gain_s, pos_gained ? 0.80f : 0.50f), 0.50f, 4.00f);
        g_ps.gb_active = true;
        g_ps.gb_initial_s = target_s;
        g_ps.gb_remaining_s = target_s;
        g_ps.gb_must_yield_pos = pos_gained;
        g_ps.gb_entry_pos = entry_pos;
        g_ps.gb_deadline_tick = tick + (u32)(hz * 5.0f);
        g_ps.gb_last_tick = tick;
        g_ps.gb_last_progress = car_lap_progress(car);
        g_ps.gb_last_ui_tick = tick;
        LOG_I("penalty: blatant shortcut on lap %d (gain %+.2fs, pos_gained=%d, severe=%d) -> 5s Give Back Time (%.2fs)",
              cur_lap, gain_s, pos_gained ? 1 : 0, severe ? 1 : 0, target_s);
        update_giveback_banner(tick);
        return;
    }

    if (g_ps.gb_active) {
        // Cut again while already owing time -> immediate Drive-Through!
        g_ps.gb_active = false;
        issue_drive_through(car, total_laps, "Repeated corner cutting");
        return;
    }

    record_steward_warning(car, total_laps, false);
}

void disqualify_unserved_drive_through(PPUContext& c, u32 car, const char* stage) {
    g_ps.dt_active = false;
    g_ps.in_pit_lane = false;
    g_ps.dq_issued = true;
    LOG_I("penalty: BLACK FLAG — unserved Drive-Through (%s, deadline lap %d, current lap %d)",
          stage, g_ps.dt_deadline_lap, (int)(s16)ld16(car + 0x5C));
    show_toast(overlay::PenaltySeverity::BlackFlag, "BLACK FLAG — DISQUALIFIED",
               "Failed to serve Drive-Through penalty", 6500);
    if (sub_0012BBE0) {
        PPUContext dq = c;
        dq.r[3] = car;
        dq.r[4] = 0x11; // native pit / rules violation DQ reason
        sub_0012BBE0(dq);
        LOG_I("penalty: native DSQ status %08x reason %02x",
              ld32(car + 0x68) & 0x0C000000u, (unsigned)ld8(car + 0xF6));
    }
}

void complete_drive_through(u32 car) {
    const int cur_lap = (int)(s16)ld16(car + 0x5C);
    g_ps.dt_active = false;
    g_ps.in_pit_lane = false;
    g_ps.last_banner_laps_left = -999;
    LOG_I("penalty: Drive-Through SERVED on lap %d!", cur_lap);
    show_toast(overlay::PenaltySeverity::Served, "DRIVE-THROUGH SERVED", "Penalty cleared", 5000);
}

void update_dt_progress(PPUContext& c, u32 car) {
    if (!g_ps.dt_active || g_ps.dq_issued) return;

    const u32 c104 = ld32(car + 0x68);
    const u32 f0 = ld32(car + 0xF0);
    // Race finished / retired / already disqualified
    if ((c104 & 0x0C000000u) != 0 || (f0 & 0x8000u) != 0) {
        g_ps.dt_active = false;
        g_ps.in_pit_lane = false;
        overlay::set_penalty_banner({});
        return;
    }

    const u32 zone = pit_zone(car), phase = pit_phase(car);
    const int cur_lap = (int)(s16)ld16(car + 0x5C);
    if (zone != g_ps.last_zone || phase != g_ps.last_phase) {
        LOG_I("penalty: Drive-Through pending: pit zone %u phase %u -> zone %u phase %u, service %u (lap %d, deadline lap %d)",
              g_ps.last_zone, g_ps.last_phase, zone, phase, ld8(car + 0xF7), cur_lap, g_ps.dt_deadline_lap);
        g_ps.last_zone = zone;
        g_ps.last_phase = phase;
    }

    // A stop in the box is a normal pit stop, not a Drive-Through (penalty_pitbox_hook normally prevents it)
    if (phase == 4 && !g_ps.stopped_in_box) {
        constexpr u64 kBoxStopToastMs = 6000u;
        g_ps.stopped_in_box = true;
        g_ps.in_pit_lane = false;
        g_ps.last_banner_laps_left = -999;
        LOG_I("penalty: pit stop in box does not serve Drive-Through (lap %d)", cur_lap);
        show_toast(overlay::PenaltySeverity::DriveThrough, "DRIVE-THROUGH STILL ACTIVE",
                   "Pit stop does not serve Drive-Through — pass through without stopping", kBoxStopToastMs);
    }

    if (in_lane(zone)) {
        if (!g_ps.stopped_in_box && !g_ps.in_pit_lane) {
            g_ps.in_pit_lane = true;
            LOG_I("penalty: player entered pit lane to serve Drive-Through (lap %d)", cur_lap);
            update_dt_banner(0);
        }
        return;
    }

    // Out of the lane again (exit or track) without a stop
    if (g_ps.in_pit_lane && zone != 3) {
        complete_drive_through(car);
        return;
    }

    // The deadline counts on the track only: a car on the entry road is about to serve the penalty
    if (on_track(zone)) {
        g_ps.stopped_in_box = false;
        if (cur_lap > g_ps.dt_deadline_lap) {
            disqualify_unserved_drive_through(c, car, "lap deadline");
            return;
        }
        const int laps_left = std::max(0, g_ps.dt_deadline_lap - cur_lap);
        if (laps_left != g_ps.last_banner_laps_left) {
            g_ps.last_banner_laps_left = laps_left;
            update_dt_banner(laps_left);
        }
    }
}

// F1CE_PENALTY_TEST (developer, scripted tests with F1CE_AI_DRIVE):
//   1 = an unserved Drive-Through on the last lap (F1CE_LAST_LAP), so that the race finish disqualifies the car
//   2 = a Drive-Through and a visit to the pits at the end of the first lap, which serves it
//   3 = the same, but the car stops in its box (penalty_pitbox_hook off): not served, disqualified after the lap
int penalty_test_mode() {
    static const int mode = [] {
        const char* e = getenv("F1CE_PENALTY_TEST");
        return e ? atoi(e) : 0;
    }();
    return mode;
}

void penalty_test(u32 car) {
    const int mode = penalty_test_mode();
    if (mode >= 2 && g_ps.dt_active && on_track(pit_zone(car))) {
        // what 0x152990 does for the AI's own cars at the pit entry (track data +0x15C6 = its place): next pit stage
        // (car +0x8C bits 2-6) = 2, turn in
        const int at = (s16)ld16(car + 0x60), entry = (s16)ld16(ld32(0x10112988) + 0x15C6);
        if (at >= entry && at < entry + 5) st32(car + 0x8C, (ld32(car + 0x8C) & 0xFFFF0F83u) | 0x1009u);
    }
    // keep a stop with service planned until the car stands in its box (0x125DF8 plans 3 = drive through without one)
    const u32 zone = pit_zone(car), phase = pit_phase(car);
    if (mode >= 2 && g_ps.dt_active && !g_ps.stopped_in_box && (zone == 3 || in_lane(zone)) && phase != 4 && phase != 7) {
        st8(car + 0xF7, 1);
        st32(car + 0x8C, (ld32(car + 0x8C) & ~2u) | 1u);
        st32(car + 0x90, (ld32(car + 0x90) & 0xC7FFFFFFu) | (1u << 27));
    }
    if (!mode || g_ps.dt_active || g_ps.dq_issued) return;
    const u32 laps = race_total_laps();
    const int cur_lap = (int)(s16)ld16(car + 0x5C);
    if (mode == 1 && laps && cur_lap == (int)laps - 1) issue_drive_through(car, laps, "F1CE_PENALTY_TEST");
    if (mode >= 2 && laps && cur_lap == 0 && ldf(car + 0x54) > 0.2f && ldf(car + 0x54) < 0.5f) {
        issue_drive_through(car, laps, "F1CE_PENALTY_TEST");
        g_ps.dt_deadline_lap = 0;
    }
}

bool is_replaying_pen() {
    constexpr u32 kPlayerMgrPtr = 0x100DE2A0u;
    if (!mem::readable(kPlayerMgrPtr, 4)) return false;
    const u32 sess = ld32(kPlayerMgrPtr);
    if (!sess || (sess & 3) || !mem::readable(sess + 0x28, 4)) return false;
    return ld32(sess + 0x28) != 0;
}

void wrap_penalty_fn(PPUContext& c, void (*orig)(PPUContext& __restrict), bool update_tick) {
    const u32 car = (u32)c.r[3];
    if (!is_human_car(car)) {
        orig(c);
        return;
    }
    if (is_replaying_pen()) {
        orig(c);
        strip_rev_limiter(car);
        return;
    }
    const u32 tick = cur_session_tick();
    ensure_session_fresh(car, tick);

    const u16 before_cnt = ld16(car + 0x12A);
    const u32 before_ec = ld32(car + 0xEC);

    orig(c);

    const u16 after_cnt = ld16(car + 0x12A);
    const u32 after_ec = ld32(car + 0xEC);
    const bool new_pen = (after_cnt > before_cnt) || (!(before_ec & 0x200000u) && (after_ec & 0x200000u));
    const bool severe_cut = ((after_ec & 0x08000000u) != 0) || ((before_ec & 0x08000000u) != 0);
    g_ps.last_pen_cnt = after_cnt;

    if (update_tick) track_offtrack_excursion(car, tick, after_ec);
    strip_rev_limiter(car);
    if (new_pen) on_offence(car, tick, severe_cut);
    if (update_tick) {
        penalty_test(car);
        update_giveback(car, tick);
        update_dt_progress(c, car);
    }
}

}  // namespace

// An unserved Drive-Through when the car's result becomes final = disqualification. It has to come before the game
// starts to classify the car, never from inside that (0x12B90C, as up to 0.9): the finish-line code went on and added
// the car to the results table as a finisher, and the final fill (0x612D08), which adds the disqualified cars itself,
// added it again. The table has room for 22 cars (0x30 bytes each) and its count right behind them (+0x424): the 23rd
// entry overwrote the count, and the next writes went to random memory (crash seconds later, anywhere).
namespace {
bool unserved_at_result(u32 car) {
    const PenaltyMode mode = penalty_mode();
    if (mode != PenaltyMode::drivethrough && mode != PenaltyMode::strict) return false;
    if (is_replaying_pen()) return false;
    if (!g_ps.dt_active || g_ps.dq_issued || !car || car != g_ps.human_car || !is_human_car(car)) return false;
    ensure_session_fresh(car, cur_session_tick());
    // (0x04000000 classified, 0x08000000 retired, 0x0C000000 disqualified: the result is already final)
    if (!g_ps.dt_active || (ld32(car + 0x68) & 0x0C000000u) != 0) return false;
    // A pit exit and the finish can occur in the same tick. Credit a completed
    // lane pass before judging the pending penalty; entering alone is insufficient.
    const u32 zone = pit_zone(car);
    return !(g_ps.in_pit_lane && !in_lane(zone) && zone != 3);
}
}  // namespace

// 0x5EBF30 / 0x607120 (race session, car): a car crosses the line (method +0x70 of the Quick Race and of the
// championship / career session). When this crossing ends the car's race the penalty is judged first: the handler
// returns at once for a disqualified car, as after any black flag during the race.
bool penalty_line_hook(PPUContext& c) {
    const u32 session = (u32)c.r[3], car = (u32)c.r[4];
    if (!g_ps.dt_active || !unserved_at_result(car)) return false;
    if (c.cur_fn == 0x607120 && ld32(session + 0x1D80) != 5) return false;   // (not the race of the weekend)
    const u32 tl = ld32(session + 0x34);
    const int running = (int)ld32(tl + 0x1A28) - ld8(tl + 0x1A56) - ld8(tl + 0x1A57) - ld8(tl + 0x1A55);
    const bool finish = (int)(s16)ld16(car + 0x5C) == (int)ld32(tl + 0x1A24) || ld32(tl + 0x1AC0) == 2 ||
                        (running == 1 && ld8(car + 0x5E) == 0);
    if (finish) disqualify_unserved_drive_through(c, car, "race finish");
    return false;
}

// 0x614574 (counter, results table, cars): the results are completed with the cars still on track (the race is over or
// the player skipped the rest). The session's own reaction to a black flag (hand-over, end of race) is left out: the
// race is ending already (session +0x28 set makes it return at once).
bool penalty_results_hook(PPUContext& c) {
    if (!g_ps.dt_active || !unserved_at_result(g_ps.human_car)) return false;
    const u32 car = g_ps.human_car, session = ld32(car + 0x14);
    const u32 ending = ld32(session + 0x28);
    st32(session + 0x28, 1);
    disqualify_unserved_drive_through(c, car, "results");
    st32(session + 0x28, ending);
    return false;
}

bool penalty_tick_hook(PPUContext& c) {
    static thread_local bool inside = false;
    if (inside || penalty_mode() == PenaltyMode::original) return false;
    inside = true;
    wrap_penalty_fn(c, sub_0012E6D4, true);
    inside = false;
    return true;
}

bool penalty_flags_hook(PPUContext& c) {
    static thread_local bool inside = false;
    if (inside || penalty_mode() == PenaltyMode::original) return false;
    inside = true;
    wrap_penalty_fn(c, sub_00130EAC, false);
    inside = false;
    return true;
}

bool penalty_issue_hook(PPUContext& c) {
    static thread_local bool inside = false;
    if (inside || penalty_mode() == PenaltyMode::original) return false;
    inside = true;
    wrap_penalty_fn(c, sub_00120658, false);
    inside = false;
    return true;
}

// 0x151BDC(pitObj): pit-lane state handler while approaching the pit box (car = ld32(r3 + 8)).
// When the human car is serving an active Drive-Through penalty in the pit lane, skip stopping at the pit box
// (no tyre change / no refuel) and transition straight into pit-exit release (L_151C7C state).
bool penalty_pitbox_hook(PPUContext& c) {
    static thread_local bool inside = false;
    if (inside || penalty_mode() == PenaltyMode::original || !g_ps.dt_active || penalty_test_mode() == 3) return false;

    const u32 pit_obj = (u32)c.r[3];
    if (!pit_obj || !mem::readable(pit_obj + 8, 4)) return false;
    const u32 car = ld32(pit_obj + 8);
    if (car != g_ps.human_car || !is_human_car(car)) return false;
    if (is_replaying_pen()) return false;   // a replay must not count as serving the penalty

    g_ps.in_pit_lane = true;
    LOG_I("penalty: Drive-Through pending: the car passes its pit box without a stop");
    // Apply exact L_151C7C pass-through state (release straight to pit exit without calling 0x121870 service)
    u32 c140 = ld32(car + 140);
    c140 = (c140 & ~0x7Cu) | 0x0Cu | 0x02u;
    st32(car + 140, c140);
    u32 c144 = ld32(car + 144);
    c144 = (c144 & 0x3FFFFFFFu) | 0x40000000u;
    c144 = (c144 & ~0x38000000u) | (2u << 27);
    st32(car + 144, c144);
    st8(car + 247, 3);
    return true;
}

struct ReplayFailureEvent {
    u32 tick = 0;
    u32 slot = 0;
    u32 field = 0;
    u32 damage_bit = 0;
};
static std::vector<ReplayFailureEvent> g_replay_failures;

// Called at race strategy setup. Repairs call the native distance randomiser,
// not this grid setup. Use the actual team record, including in Career.
void reliability_grid_start(u32 tl) {
    if (g_grid_pending_restore) {
        if (!tl || !mem::readable(tl + 0x1AC8, 11 * 12) || !(ld64(tl + 2056) & (1ull << 61))) return;
        grid_track = tl;
        unsigned bound = 0, faults = 0;
        for (unsigned t = 0; t < 11; ++t) {
            for (unsigned seat = 0; seat < 2; ++seat) {
                const u32 car = ld32(tl + 0x1AC8 + 12 * t + 4 * seat);
                if (!car || !mem::readable(car, 0x70)) continue;
                const u32 slot = ld32(car + 0x6C);
                if (slot < grid.size() && g_grid_restored_slots[slot]) {
                    grid[slot].entity = car;
                    g_grid_restored_slots[slot] = false;
                    ++bound;
                    if (grid[slot].plan.fault != reliability2006::Fault::none) ++faults;
                }
            }
        }
        g_grid_pending_restore = false;
        LOG_I("reliability: restored suspended Realistic grid (%u cars bound, %u scheduled incidents)", bound, faults);
        return;
    }
    blown_engine_car.store(0);
    career_engine_dnf.store(false);
    g_replay_failures.clear();
    const ReliabilityMode rmode = reliability_mode();
    if (rmode != ReliabilityMode::realistic && rmode != ReliabilityMode::realistic_full) return;
    grid = {};
    grid_track = 0;
    if (!tl || !mem::readable(tl + 0x1AC8, 11 * 12) || !(ld64(tl + 2056) & (1ull << 61))) return;
    grid_track = tl;
    static std::mt19937 rng(std::random_device{}());
    unsigned assigned = 0, faults = 0;
    for (unsigned t = 0; t < 11; ++t) {
        for (unsigned seat = 0; seat < 2; ++seat) {
            const u32 car = ld32(tl + 0x1AC8 + 12 * t + 4 * seat);
            if (!car || !mem::readable(car, 0x70)) continue;
            const u32 slot = ld32(car + 0x6C), team = ld32(car + 4);
            if (slot >= grid.size() || grid[slot].entity || !team || !mem::readable(team + 0x24, 4)) continue;
            const u32 hash = ld32(team + 0x24);
            for (const auto& profile : reliability2006::teams) {
                if (mods::name_hash(profile.id) != hash) continue;
                const auto plan = reliability2006::schedule(profile.completion, std::generate_canonical<double, 32>(rng));
                grid[slot] = {car, plan};
                ++assigned;
                if (plan.fault != reliability2006::Fault::none) ++faults;
                LOG_I("reliability: grid slot %u team %s target %.0f%% human=%d", slot, profile.id,
                      100.0 * profile.completion, int(is_human_car(car)));
                break;
            }
        }
    }
    LOG_I("reliability: Realistic grid %u calibrated cars, %u scheduled incidents", assigned, faults);
}

// Sample the native end flags even for a retired car whose physics no longer runs.
void reliability_race_results() {
    // High has no calibrated grid entries. Observe its player retirement too,
    // before a repair or scene unload restores the physics state.
    const u32 player = blown_engine_car.load();
    if (!career_engine_dnf.load() && player && mem::readable(player + 104, 4) &&
        (ld32(player + 104) & 0x0C000000u) == 0x08000000u) {
        const u32 phys = ld32(player + 28);
        if (phys && mem::readable(phys + 4444, 4) &&
            ld32(phys + 4444) == player && ldf(phys + 2384) == 0.0f) {
            career_engine_dnf.store(true);
            LOG_I("career: confirmed player engine DNF before post-race repair");
        }
    }
    if (!grid_track || ld32(0x100DB3B8) != grid_track) return;
    static u32 last_tick = ~0u;
    const u32 now = cur_session_tick();
    if (now - last_tick < 60) return;
    last_tick = now;
    for (unsigned slot = 0; slot < grid.size(); ++slot) {
        auto& entry = grid[slot];
        if (!entry.entity || entry.result_logged || !mem::readable(entry.entity, 0x70) ||
            ld32(entry.entity + 0x6C) != slot) continue;
        const u32 status = ld32(entry.entity + 104) & 0x0C000000u;
        if (!status) continue;
        if (entry.entity == blown_engine_car.load() && status == 0x08000000u) {
            const u32 phys = ld32(entry.entity + 28);
            if (phys && mem::readable(phys + 2384, 4) && ldf(phys + 2384) == 0.0f)
                career_engine_dnf.store(true);
        }
        entry.result_logged = true;
        LOG_I("reliability: race result slot %u native status %08x lap %d/%u activated=%s",
              slot, status, (s16)ld16(entry.entity + 0x5C), race_total_laps(),
              entry.activated ? entry.activated : "none");
    }
}

bool hle_get_replay_tick(u32& out_tick, bool& out_playing);  // hle_mfd.cpp

namespace {

bool auto_gear_fix_enabled() {
    static const bool on = [] {
        const char* e = getenv("F1CE_AUTO_GEAR_FIX");
        const bool v = e && *e && std::strcmp(e, "0") != 0 && std::strcmp(e, "off") != 0 &&
                       std::strcmp(e, "original") != 0;
        if (v) LOG_I("auto gear fix: anti-ping-pong hysteresis enabled for broken intermediate gears (2..6)");
        return v;
    }();
    return on;
}

// Approach A: anti-ping-pong hysteresis strictly for the human player driving with
// automatic gearbox assist (phys + 3972 bit 0x8) when an intermediate gear (2..6) breaks
// (phys + 2452 bit 0x800, broken gear index at phys + 4048).
// Leaves manual gearbox, AI cars, other assists, and 1st/7th gear failures untouched.
void auto_gearbox_broken_gear_tick(u32 phys, u32 car) {
    if (!auto_gear_fix_enabled()) return;
    if (!phys || !car || !is_human_car(car)) return;
    if (!mem::readable(phys + 4248, 4) || !mem::readable(phys + 4048, 4) ||
        !mem::readable(phys + 4008, 4) || !mem::readable(phys + 3972, 4) ||
        !mem::readable(phys + 2488, 1) || !mem::readable(phys + 2452, 4)) return;

    struct AutoGearHyst {
        u32 car = 0;
        s8 last_gear = -128;
        s32 last_broken = -2;
        double cooldown_until = 0.0;
        int skip_dir = 0; // +1 jumped up over broken gear, -1 jumped down
    };
    static AutoGearHyst st{};

    const u32 damage_bits = ld32(phys + 2452);
    const u32 assist_bits = ld32(phys + 3972);
    const s32 broken = (s32)ld32(phys + 4048);
    const s32 max_gear = (s32)ld32(phys + 4248);
    const bool auto_shift = (assist_bits & 0x8u) != 0;
    const bool gbx_failed = (damage_bits & 0x800u) != 0;

    // Reset if not auto-gear, no gearbox failure, or broken gear is not intermediate (keeps 1st & 7th untouched).
    if (!auto_shift || !gbx_failed || max_gear < 3 || broken < 2 || broken >= max_gear) {
        if (st.car == car) st = {};
        return;
    }

    const s8 cur_gear = (s8)ld8(phys + 2488);
    if (cur_gear <= 0) {
        st.car = car;
        st.last_gear = cur_gear;
        st.last_broken = broken;
        st.cooldown_until = 0.0;
        st.skip_dir = 0;
        return;
    }

    const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    if (st.car != car || st.last_broken != broken) {
        st = {car, cur_gear, broken, 0.0, 0};
        return;
    }

    // Detect native jump across the broken gear (e.g., 1 -> 3 or 3 -> 1 when 2nd is broken).
    if (st.last_gear == broken - 1 && cur_gear == broken + 1) {
        st.skip_dir = +1;
        st.cooldown_until = now + 0.85;
        LOG_I("auto gear fix: jumped broken gear %d (%d -> %d), hold upshift 850ms", broken, (int)st.last_gear, (int)cur_gear);
    } else if (st.last_gear == broken + 1 && cur_gear == broken - 1) {
        st.skip_dir = -1;
        st.cooldown_until = now + 0.55;
        LOG_I("auto gear fix: jumped broken gear %d (%d -> %d), hold downshift 550ms", broken, (int)st.last_gear, (int)cur_gear);
    }

    if (now < st.cooldown_until) {
        s32 queued = (s32)ld32(phys + 4008);
        if (st.skip_dir > 0) {
            if (cur_gear == broken + 1 && queued < 0) {
                st32(phys + 4008, 0);
            } else if (cur_gear == broken - 1) {
                // Prevent immediate bounce-back to the lower gear during the hold window.
                st8(phys + 2488, (u8)(broken + 1));
                if (queued < 0) st32(phys + 4008, 0);
                st.last_gear = (s8)(broken + 1);
                return;
            }
        } else if (st.skip_dir < 0) {
            if (cur_gear == broken - 1 && queued > 0) {
                st32(phys + 4008, 0);
            } else if (cur_gear == broken + 1) {
                st8(phys + 2488, (u8)(broken - 1));
                if (queued > 0) st32(phys + 4008, 0);
                st.last_gear = (s8)(broken - 1);
                return;
            }
        }
    } else {
        st.skip_dir = 0;
    }

    st.last_gear = cur_gear;
}

}  // namespace

// Skip only the scheduled component-failure tick, which its sole caller invokes for side effects.
bool opening_laps_failure_hook(PPUContext& c) {
    static thread_local bool dispatching = false;
    if (dispatching) return false;
    const u32 phys = (u32)c.r[3];
    if (phys && mem::readable(phys + 4444, 4)) {
        auto_gearbox_broken_gear_tick(phys, ld32(phys + 4444));
    }
    if (reliability_mode() == ReliabilityMode::original) return false;
    if (!phys || !mem::readable(phys + 4444, 4)) return false;
    const u32 car = ld32(phys + 4444);
    const ReliabilityMode rmode = reliability_mode();
    if (rmode == ReliabilityMode::realistic || rmode == ReliabilityMode::realistic_full) {
        const u32 tl = ld32(0x100DB3B8);
        if (g_grid_pending_restore && tl) {
            grid_track = tl;
            g_grid_pending_restore = false;
        }
        if (!tl || tl != grid_track || !(ld64(tl + 2056) & (1ull << 61)) ||
            !car || !mem::readable(car, 0x70)) return false;
        const u32 slot = ld32(car + 0x6C);
        if (slot >= grid.size()) return false;
        if (g_grid_restored_slots[slot] && grid[slot].entity == 0) {
            grid[slot].entity = car;
            g_grid_restored_slots[slot] = false;
        }
        if (grid[slot].entity != car) return false;
        u32 rtick = 0;
        bool replaying = false;
        const bool has_rt = hle_get_replay_tick(rtick, replaying);
        if (replaying) {
            for (const auto& ev : g_replay_failures) {
                if (ev.slot == slot && rtick >= ev.tick && !(ld32(phys + 2452) & ev.damage_bit) && sub_0010E54C) {
                    const double odo_raw = ldf(phys + 4032);
                    const double odo = (std::isfinite(odo_raw) && odo_raw >= 0.0) ? odo_raw : 0.0;
                    const float fire_at = float(odo - 1.0);
                    for (u32 off : {4052u, 4056u, 4060u, 4068u, 4072u})
                        stf(phys + off, off == ev.field ? fire_at : 1.0e30f);
                    dispatching = true;
                    sub_0010E54C(c);
                    dispatching = false;
                }
            }
            return true;
        }
        auto& plan = grid[slot].plan;
        const u32 laps = race_total_laps();
        const bool protect_opening = (rmode == ReliabilityMode::realistic);
        if (plan.fault == reliability2006::Fault::none ||
            (protect_opening ? laps <= 2 : laps < 1) || laps > 150 ||
            (ld32(car + 104) & 0x0C000000u)) return true;
        const double odo_raw = ldf(phys + 4032);
        const double odo = (std::isfinite(odo_raw) && odo_raw >= 0.0) ? odo_raw : 0.0;
        const double lap_length = track_length_m();
        // Native Career Resume resets phys + 4032 (physics odometer) to 0 while restoring
        // completed laps (car + 0x5C) and lap progress (car + 0x54). Use the larger of the
        // two so scheduled mechanical failures still fire on their exact target lap after Resume.
        const int cur_lap = std::max(0, (int)(s16)ld16(car + 0x5C));
        const double lap_distance = ((double)cur_lap + (double)car_lap_progress(car)) * lap_length;
        const double distance = std::max(odo, lap_distance);
        const double trigger_m = protect_opening
            ? lap_length * (2.0 + plan.fraction * (laps - 2))
            : lap_length * (plan.fraction * laps);
        if (!(distance >= trigger_m) ||
            (protect_opening && (s16)ld16(car + 0x5C) < 2)) return true;
        // Expose only the selected distance to the native component tick. Its
        // side effects (power loss, gear lock, suspension damage) stay native.
        u32 field = 4060, damage_bit = 2;
        const char* component = "engine";
        if (plan.fault == reliability2006::Fault::gearbox) {
            field = 4052; damage_bit = 0x800; component = "gearbox";
        } else if (plan.fault == reliability2006::Fault::suspension) {
            field = 4068; damage_bit = 0x20000000; component = "suspension";
        }
        if (!sub_0010E54C) return false;
        // sub_0010E54C compares ldf(phys + 4032) against ldf(phys + field), so base the
        // threshold on the live odometer (not lap_distance) so it fires immediately after Resume.
        const float fire_at = float(odo - 1.0);
        for (u32 off : {4052u, 4056u, 4060u, 4068u, 4072u})
            stf(phys + off, off == field ? fire_at : 1.0e30f);
        dispatching = true;
        sub_0010E54C(c);
        dispatching = false;
        if (ld32(phys + 2452) & damage_bit) {
            grid[slot].activated = component;
            plan.fault = reliability2006::Fault::none;
            if (has_rt && g_replay_failures.size() < 64) {
                g_replay_failures.push_back({rtick, slot, field, damage_bit});
            }
            LOG_I("reliability: confirmed incident slot %u %s distance %.0fm", slot, component, distance);
            if (is_human_car(car) && (damage_bit == 2u || damage_bit == 0x20000000u)) {
                blown_engine_car.store(car);
                LOG_I("career: observed scheduled player %s failure car=%08x", component, car);
            }
        }
        return true;
    }
    if (!is_human_car(car) || race_total_laps() < 2) return false;
    const u32 tl = ld32(0x100DB3B8);
    if (!(ld64(tl + 2056) & (1ull << 61))) return false;
    return (s16)ld16(car + 0x5C) <= 2;
}

void engine_blowout_probe(PPUContext& c) {
    if (reliability_mode() == ReliabilityMode::original) return;
    const u32 phys = (u32)c.r[31];
    const u32 car = ld32(phys + 4444);
    if (is_human_car(car) && !(ld32(car + 104) & 0x0C000000u) && ldf(phys + 2384) > 0.0f)
    {
        blown_engine_car.store(car);
        LOG_I("career: observed scheduled player engine power cut car=%08x", car);
    }
}

// Race-seat review dispatcher 0x2AFAE4 selects the first/second-driver assessment.
// Keep the GP assessment neutral after a confirmed scheduled engine or suspension retirement.
static bool confirmed_career_engine_dnf() {
    if (reliability_mode() == ReliabilityMode::original) return false;
    if (!career_engine_dnf.load()) {
        const u32 car = blown_engine_car.load();
        if (!car || !mem::readable(car + 104, 4) ||
            (ld32(car + 104) & 0x0C000000u) != 0x08000000u) return false;
        const u32 phys = ld32(car + 28);
        if (!phys || !mem::readable(phys + 4444, 4) ||
            ld32(phys + 4444) != car) return false;
        const bool eng_blown = (ldf(phys + 2384) == 0.0f);
        const bool susp_broken = ((ld32(phys + 2452) & 0x20000000u) != 0);
        bool grid_mech = false;
        if (mem::readable(car + 0x6C, 4)) {
            const u32 slot = ld32(car + 0x6C);
            if (slot < grid.size() && grid[slot].activated &&
                (std::strcmp(grid[slot].activated, "engine") == 0 ||
                 std::strcmp(grid[slot].activated, "suspension") == 0))
                grid_mech = true;
        }
        if (!eng_blown && !susp_broken && !grid_mech) return false;
        career_engine_dnf.store(true);
    }
    return true;
}

bool career_engine_review_hook(PPUContext& c) {
    if (!confirmed_career_engine_dnf()) return false;
    LOG_I("career: neutral race-seat review after scheduled player engine DNF");
    return true;
}

// PlayerStats at 0x10138F78 owns the serialized race-performance history at +0x144.
// Only the 0x263400 caller appends a player's race here. Other histories/standings
// use this same generic append routine and must retain their native records.
bool career_engine_history_hook(PPUContext& c) {
    if ((u32)c.lr != 0x263474 || (u32)c.r[3] != 0x101390BCu) return false;
    const u32 result = (u32)c.r[4];
    if (!result || !mem::readable(result, 8) || ld32(result + 4) == 0 ||
        !confirmed_career_engine_dnf()) return false;
    LOG_I("career: excluded scheduled player engine DNF from saved assessment history");
    return true;
}

// Native mechanical report +4 is cause 3 for engine failure, +8 is the car.
// This also confirms the cause after a native post-retirement physics repair.
bool career_engine_article_hook(PPUContext& c) {
    if (reliability_mode() == ReliabilityMode::original) return false;
    const u32 report = (u32)c.r[3];
    if (!report || !mem::readable(report, 12) || ld32(report + 4) != 3) return false;
    const u32 car = ld32(report + 8);
    if (car && is_human_car(car) && mem::readable(car + 104, 4) &&
        (ld32(car + 104) & 0x0C000000u) == 0x08000000u) {
        blown_engine_car.store(car);
        career_engine_dnf.store(true);
        LOG_I("career: native mechanical reporter confirmed player engine DNF");
    }
    return false; // Retain the actual engine failure article.
}

// Both impact reporters store the candidate car at +8. Leave the separate native
// engine reporter (0x2B5F60) and the race classification available to the game.
bool career_crash_article_hook(PPUContext& c) {
    const u32 candidate = blown_engine_car.load();
    if (!candidate || reliability_mode() == ReliabilityMode::original) return false;
    const u32 report = (u32)c.r[3];
    if (!report || !mem::readable(report + 8, 4) || ld32(report + 8) != candidate ||
        !mem::readable(candidate + 104, 4) ||
        (ld32(candidate + 104) & 0x0C000000u) != 0x08000000u) return false;
    const u32 phys = ld32(candidate + 28);
    if (!phys || !mem::readable(phys + 4444, 4) || ld32(phys + 4444) != candidate ||
        ldf(phys + 2384) != 0.0f) return false;
    career_engine_dnf.store(true);
    LOG_I("career: skipped impact article for player retired after scheduled engine blowout");
    return true;
}

// 0x10CBBC(carPhys, allowedMask, raceFrac, startDist): rolls random mechanical failure distances for a car at race
// start (or after pit repair). Enables full native mechanical failures (gradual engine 75% -> blowout + EngineSmoke,
// sudden engine, gearbox, hydraulics, suspension) for the human car and scales failure rates realistically.
bool mechanical_failures_hook(PPUContext& c) {
    static thread_local bool inside = false;
    const ReliabilityMode mode = reliability_mode();
    if (inside || (mode != ReliabilityMode::original_player &&
                   mode != ReliabilityMode::dynamic &&
                   mode != ReliabilityMode::high))
        return false;

    const u32 phys = (u32)c.r[3];
    if (!phys || !mem::readable(phys + 4444, 4) || race_total_laps() < 2) return false;
    const u32 tl = mem::readable(0x100DB3B8, 4) ? ld32(0x100DB3B8) : 0;
    if (!tl || !mem::readable(tl + 2056, 8) || !(ld64(tl + 2056) & (1ull << 61))) return false;
    const u32 car = ld32(phys + 4444);
    const bool human = is_human_car(car);
    // In Original + Player mode, AI runs 100% untouched native sub_0010CBBC;
    // the human car only gets the full failure mask unlocked using its exact native/CM rates (1.0x).
    if (mode == ReliabilityMode::original_player && !human) return false;
    // Repairs also reroll these distances. Career evidence is reset at grid
    // setup, so a post-retirement repair cannot erase it before the review.

    // Rate offsets in carPhys: +4252 sudden engine, +4256 gearbox, +4260 gradual engine (75% -> smoke),
    // +4268 suspension, +4272 hydraulics
    constexpr u32 kRateOffs[5] = {4252, 4256, 4260, 4268, 4272};
    float saved[5] = {};
    for (int i = 0; i < 5; i++) saved[i] = ldf(phys + kRateOffs[i]);

    const bool is_native_player = (mode == ReliabilityMode::original_player);
    const bool is_dynamic = (mode == ReliabilityMode::dynamic);
    if (!is_native_player) {
        const float mult = is_dynamic ? 1.5f : (human ? 6.0f : 1.5f);
        // In High (dramatic), floor only applies to the human car. In Dynamic (fair 1.5x),
        // both human and AI share the exact 1.5x native/CM scaling with no artificial floor.
        const float min_floor[5] = {
            (!is_dynamic && human) ? 0.030f : 0.0f,   // sudden engine
            (!is_dynamic && human) ? 0.045f : 0.0f,   // gearbox
            (!is_dynamic && human) ? 0.065f : 0.0f,   // gradual engine (75% -> blowout + smoke)
            (!is_dynamic && human) ? 0.025f : 0.0f,   // suspension / rear wing
            (!is_dynamic && human) ? 0.030f : 0.0f,   // hydraulics
        };

        for (int i = 0; i < 5; i++) {
            float r = (std::isfinite(saved[i]) && saved[i] > 0.0f) ? saved[i] : 0.0f;
            r = std::clamp(std::max(r * mult, min_floor[i]), 0.0f, 0.35f);
            stf(phys + kRateOffs[i], r);
        }
    }

    if (human) {
        // Unlock full mechanical failure mask (engine gradual/sudden, smoke, gearbox, hydraulics, suspension, punctures, brakes)
        constexpr u32 kFullMask = 0x7FFE3FFFu;
        const u32 cur_mask = ld32(phys + 4428);
        if ((cur_mask & kFullMask) != kFullMask) st32(phys + 4428, cur_mask | kFullMask);
        c.r[4] = (u32)c.r[4] | kFullMask;
    }

    const float race_m = (float)c.f[1].d * 300000.0f;
    inside = true;
    sub_0010CBBC(c);
    inside = false;

    for (int i = 0; i < 5; i++) stf(phys + kRateOffs[i], saved[i]);

    if (human) {
        // Native 0x10E56C compares the physics odometer to absolute failure distances.
        // Leave later rolls alone, including repair rerolls beyond the opening laps.
        const float grace = 2.0f * track_length_m();
        for (const u32 offset : {4052u, 4056u, 4060u, 4068u}) {
            const float rolled = ldf(phys + offset);
            if (std::isfinite(rolled) && rolled >= 0.0f && rolled < grace)
                stf(phys + offset, grace + rolled);
        }
        const float d_gbx = ldf(phys + 4052);
        const float d_eng = ldf(phys + 4056);
        const float d_sud = ldf(phys + 4060);
        const float d_sus = ldf(phys + 4068);
        LOG_I("reliability: human car rolled (mode=%s, race~%.0fm) eng=%.0fm sudden=%.0fm gbx=%.0fm susp=%.0fm",
              is_native_player ? "original_player" : (is_dynamic ? "dynamic" : "high"), race_m, d_eng, d_sud, d_gbx, d_sus);
    }
    return true;
}

void hle_penalties_export_suspend(SuspendPenaltySnapshot& out) {
    out = {};
    out.valid = 1;
    out.dt_active = g_ps.dt_active ? 1 : 0;
    out.in_pit_lane = g_ps.in_pit_lane ? 1 : 0;
    out.dq_issued = g_ps.dq_issued ? 1 : 0;
    out.gb_active = g_ps.gb_active ? 1 : 0;
    out.gb_must_yield_pos = g_ps.gb_must_yield_pos ? 1 : 0;
    out.career_engine_dnf = career_engine_dnf.load() ? 1 : 0;
    out.player_engine_blown = (blown_engine_car.load() != 0) ? 1 : 0;
    out.warnings = g_ps.warnings;
    out.dt_deadline_lap = g_ps.dt_deadline_lap;
    out.last_banner_laps_left = g_ps.last_banner_laps_left;
    out.gb_entry_pos = g_ps.gb_entry_pos;
    out.gb_remaining_s = g_ps.gb_remaining_s;
    out.gb_initial_s = g_ps.gb_initial_s;
    out.has_rel_grid = (grid_track != 0) ? 1 : 0;
    for (unsigned i = 0; i < grid.size(); ++i) {
        if (!grid[i].entity && !g_grid_restored_slots[i]) continue;
        out.rel[i].valid = 1;
        out.rel[i].fault = static_cast<uint8_t>(grid[i].plan.fault);
        out.rel[i].fraction = grid[i].plan.fraction;
        out.rel[i].result_logged = grid[i].result_logged ? 1 : 0;
        if (grid[i].activated) {
            if (std::strcmp(grid[i].activated, "engine") == 0) out.rel[i].activated_id = 1;
            else if (std::strcmp(grid[i].activated, "gearbox") == 0) out.rel[i].activated_id = 2;
            else if (std::strcmp(grid[i].activated, "suspension") == 0) out.rel[i].activated_id = 3;
        }
    }
}

void hle_penalties_import_suspend(const SuspendPenaltySnapshot& in) {
    if (!in.valid) return;
    g_ps = {};
    g_ps.dt_active = in.dt_active != 0;
    g_ps.in_pit_lane = in.in_pit_lane != 0;
    g_ps.dq_issued = in.dq_issued != 0;
    g_ps.gb_active = in.gb_active != 0;
    g_ps.gb_must_yield_pos = in.gb_must_yield_pos != 0;
    g_ps.warnings = in.warnings;
    g_ps.dt_deadline_lap = in.dt_deadline_lap;
    g_ps.last_banner_laps_left = in.last_banner_laps_left;
    g_ps.gb_entry_pos = in.gb_entry_pos;
    g_ps.gb_remaining_s = in.gb_remaining_s;
    g_ps.gb_initial_s = in.gb_initial_s;
    career_engine_dnf.store(in.career_engine_dnf != 0);
    g_pen_restore_engine_blown = (in.player_engine_blown != 0);
    g_pen_pending_restore = true;

    grid = {};
    grid_track = 0;
    g_grid_restored_slots = {};
    g_grid_pending_restore = (in.has_rel_grid != 0);
    if (in.has_rel_grid) {
        for (unsigned i = 0; i < grid.size(); ++i) {
            if (!in.rel[i].valid) continue;
            g_grid_restored_slots[i] = true;
            grid[i].plan.fault = static_cast<reliability2006::Fault>(in.rel[i].fault);
            grid[i].plan.fraction = in.rel[i].fraction;
            grid[i].result_logged = in.rel[i].result_logged != 0;
            if (in.rel[i].activated_id == 1) grid[i].activated = "engine";
            else if (in.rel[i].activated_id == 2) grid[i].activated = "gearbox";
            else if (in.rel[i].activated_id == 3) grid[i].activated = "suspension";
        }
    }
}
