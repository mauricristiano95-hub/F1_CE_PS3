// Dynamic extra track slot support (track_idx >= 19, i.e. 1-based Slots 20+).
//
// EBOOT's core track database (0x1011085C: std::vector<TrackInfo*>) and dynamics.bin Section 7 are already
// dynamic, but two per-track arrays inside PlayerProfile (base 0x1013BBD8 + 0xE4) are fixed at 19 elements:
//   - tt_records[19]      at +0x037C (104 B each, ends at +0x0B34)
//   - overall_records[19] at +0x0B34 / outer +0x0C18 (440 B each, ends at +0x2BDC)
// For track_idx >= 19, tt_records[19] overwrites Bahrain's overall_records[0], and overall_records[19+] reads
// past the table into garbage u16 team indices -> NULL team pointer crash at 0x00203908 (stat_overallrecords).
//
// This module lazily allocates 64-slot guest overflow tables matching 0x001E2140's initialization and redirects
// all 7 PPU accesses via probes in tools/recomp.py. It also guards the 32-bit trophy bitmask checks at
// 0x002011B8/0x002011D0, 0x00201274 and 0x001FE460/0x001FE474 so extra tracks (track_idx >= 18) never collide
// with Driver (bit 18) or Constructor (bit 19) Championship trophies.
// Completely inert when entities.bin has <= 19 tracks (stock behavior untouched).
#include <array>
#include <cctype>
#include <cstring>
#include <string>
#include <vector>

#include "kernel.h"
#include "mods.h"

extern const bool g_online_image;

namespace {
constexpr u32 kTracksVec = 0x1011085Cu;
constexpr u32 kStockTracks = 19u;
constexpr u32 kMaxExtraTracks = 64u;
constexpr u32 kTtStride = 104u;        // 2 * 52 B (dry/wet Time Trial records)
constexpr u32 kOverallStride = 440u;   // 10-entry Overall Records block
constexpr u32 kStockSetups = kStockTracks * 19u;       // 361 saved car setups (19 tracks x 19 teams)
constexpr u32 kMaxExtraSetups = kMaxExtraTracks * 19u; // 1216 overflow car setups
constexpr u32 kSetupStride = 196u;     // per-(track, team) saved setup entry

u32 g_extra_tt_base = 0;
u32 g_extra_overall_base = 0;
u32 g_extra_setup_base = 0;
bool g_logged_tt[kMaxExtraTracks] = {};
bool g_logged_overall[kMaxExtraTracks] = {};
bool g_logged_setup[kMaxExtraTracks] = {};

thread_local u32 g_trophy_track_1 = 0;
thread_local u32 g_trophy_track_3 = 0;
thread_local u32 g_setup_load_idx = 0;

// Invalid indices still need writable guest memory for the following PPU instructions.
// Reset a separate discard record on every rejection, never a valid slot.
void init_tt(u32 base, u32 count) {
    memset(gmem(base), 0, count * kTtStride);
    // Match 0x001E212C..0x001E21AC initialization for every 52-byte half-record.
    for (u32 i = 0; i < count; i++) {
        for (u32 half = 0; half < 2; half++) {
            const u32 rec = base + i * kTtStride + half * 52u;
            st8(rec + 0, 0);
            st32(rec + 16, 0x08DCFDB3u);
            st32(rec + 20, 0x08DCFDB3u);
            st32(rec + 24, 0x7FFFFFFFu);
            st32(rec + 28, 0x7FFFFFFFu);
            st32(rec + 32, 0x7FFFFFFFu);
            st32(rec + 36, 0x7FFFFFFFu);
            st32(rec + 40, 0xFFFFFFFFu);
            st32(rec + 48, 0);
        }
    }
}

void init_overall(u32 base, u32 count) {
    memset(gmem(base), 0, count * kOverallStride);
    // Match 0x001E21B0..0x001E21DC: 10 lap-time floats initialized to -1.0f (0xBF800000).
    for (u32 i = 0; i < count; i++) {
        const u32 rec = base + i * kOverallStride;
        for (u32 j = 0; j < 10; j++) st32(rec + j * 4u, 0xBF800000u);
    }
}

void init_setup(u32 base, u32 count) {
    memset(gmem(base), 0, count * kSetupStride);
}

template<u32 Count, u32 Stride, void (*Init)(u32, u32)>
u32 record_ptr(u32& base, u32 rel, const char* site) {
    if (!base) {
        base = mem::alloc(Count * Stride);
        Init(base, Count);
    }
    if (rel < Count) return base + rel * Stride;
    static thread_local u32 discard = mem::alloc(Stride);
    Init(discard, 1);
    LOG_W("extra tracks: rejected relative index %u at %s", rel, site);
    return discard;
}

u32 extra_tt_ptr(u32 track_idx, const char* site) {
    const u32 rel = track_idx - kStockTracks;
    const u32 ptr = record_ptr<kMaxExtraTracks, kTtStride, init_tt>(g_extra_tt_base, rel, site);
    if (rel >= kMaxExtraTracks) return ptr;
    if (!g_logged_tt[rel]) {
        g_logged_tt[rel] = true;
        LOG_I("extra tracks: redirected TT record for slot %u (idx %u) at %s -> %08x", track_idx + 1u, track_idx, site,
              ptr);
    }
    return ptr;
}

u32 extra_overall_ptr(u32 track_idx, const char* site) {
    const u32 rel = track_idx - kStockTracks;
    const u32 ptr = record_ptr<kMaxExtraTracks, kOverallStride, init_overall>(g_extra_overall_base, rel, site);
    if (rel >= kMaxExtraTracks) return ptr;
    if (!g_logged_overall[rel]) {
        g_logged_overall[rel] = true;
        LOG_I("extra tracks: redirected overall record for slot %u (idx %u) at %s -> %08x", track_idx + 1u, track_idx,
              site, ptr);
    }
    return ptr;
}

u32 extra_setup_ptr(u32 setup_idx, const char* site) {
    const u32 rel = setup_idx - kStockSetups;
    const u32 ptr = record_ptr<kMaxExtraSetups, kSetupStride, init_setup>(g_extra_setup_base, rel, site);
    const u32 track_rel = (setup_idx / 19u) - kStockTracks;
    if (track_rel < kMaxExtraTracks && !g_logged_setup[track_rel]) {
        g_logged_setup[track_rel] = true;
        LOG_I("extra tracks: redirected car setup for track idx %u (setup %u) at %s -> %08x", setup_idx / 19u,
              setup_idx, site, ptr);
    }
    return ptr;
}

const std::array<u32, 18>* resolve_custom_calendar() {
    static bool resolved = false;
    static bool active = false;
    static std::array<u32, 18> cal = {};
    if (resolved) return active ? &cal : nullptr;
    const auto& names = mods::calendar_tracks();
    if (names.size() != 18) {
        resolved = true;
        return nullptr;
    }
    if (!mem::readable(kTracksVec, 12)) return nullptr;
    const u32 begin = ld32(kTracksVec + 4), end = ld32(kTracksVec + 8);
    if (!begin || end <= begin) return nullptr;
    const u32 count = (end - begin) >> 2;
    bool differs = false;
    std::string summary;
    for (u32 r = 0; r < 18u; r++) {
        const u32 target_hash = mods::name_hash(names[r]);
        u32 found = r < count ? r : 0u;
        bool matched = false;
        for (u32 idx = 0; idx < count; idx++) {
            const u32 rec = ld32(begin + idx * 4u);
            if (!rec || !mem::readable(rec + 24u, 4)) continue;
            if (ld32(rec + 24u) == target_hash) {
                found = idx;
                matched = true;
                break;
            }
        }
        if (!matched) {
            LOG_W("calendar: track '%s' (hash %08x, round %u) not found in loaded tracks vector (%u tracks); falling back to idx %u",
                  names[r].c_str(), target_hash, r + 1u, count, found);
        }
        cal[r] = found;
        if (found != r) differs = true;
        if (r) summary += ",";
        summary += std::to_string(found + 1u);
    }
    resolved = true;
    active = differs;
    if (active) {
        LOG_I("extra tracks: World Championship calendar active (slots: %s)", summary.c_str());
        return &cal;
    }
    return nullptr;
}

u32 season_rounds_completed(u32 toc) {
    if (!toc || !mem::readable(toc - 12892u, 4)) return 0u;
    const u32 season_obj = ld32(toc - 12892u);
    if (!season_obj || !mem::readable(season_obj + 8u, 4)) return 0u;
    return ld32(season_obj + 8u);
}

constexpr u32 kCareerScheduleMap = 0x101392F0u + 4u;
constexpr u32 kGpSunVtable = 0x10044560u;

void set_cr7_u32(PPUContext& c, u32 a, u32 b) {
    c.cr[28] = a < b ? 1 : 0;
    c.cr[29] = a > b ? 1 : 0;
    c.cr[30] = a == b ? 1 : 0;
    c.cr[31] = c.xer_so;
}

// Count live GP Sunday sub-events (kind=1, vtable 0x10044560) in the Career Schedule RB-tree map.
// Returns 18 when no Career schedule is loaded yet.
u32 career_gp_count() {
    if (g_online_image || !mem::readable(kCareerScheduleMap, 8)) return 18u;
    const u32 head = ld32(kCareerScheduleMap + 0u);
    if (!head || !mem::readable(head, 24)) return 18u;
    u32 node = ld32(head + 0u);   // leftmost
    u32 count = 0;
    u32 steps = 0;
    while (node && node != head && steps++ < 512u) {
        if (!mem::readable(node, 24)) break;
        const u32 ev = ld32(node + 16u);
        if (ev && mem::readable(ev, 4) && ld32(ev) == kGpSunVtable) count++;
        u32 next = ld32(node + 8u);   // right child
        if (next && mem::readable(next, 24) && ld8(next + 21u) == 0) {
            u32 inner = 0;
            while (inner++ < 64u) {
                const u32 left = ld32(next + 0u);
                if (!left || !mem::readable(left, 24) || ld8(left + 21u) != 0) break;
                next = left;
            }
        } else {
            u32 parent = ld32(node + 4u);
            u32 inner = 0;
            while (parent && mem::readable(parent, 24) && ld8(parent + 21u) == 0 && node == ld32(parent + 8u) &&
                   inner++ < 64u) {
                node = parent;
                parent = ld32(parent + 4u);
            }
            next = parent;
        }
        node = next;
    }
    if (count == 0) return 18u;
    static u32 s_last_logged = 0;
    if (count != s_last_logged) {
        s_last_logged = count;
        LOG_I("career calendar: detected %u GP rounds in active Career schedule", count);
    }
    return count;
}
}  // namespace

// Called under the savedata lock after a successful profile transfer.
// Volatile records belong only to the current profile in this game process.
void extra_tracks_profile_transfer(const std::string& dir, bool fresh) {
    if (g_online_image || dir.size() < 5 || dir[dir.size()-4] != 'P' ||
        dir.find_first_not_of("0123456789", dir.size()-3) != std::string::npos) return;
    static std::string current;
    if (!fresh && current == dir) return;
    current = dir;
    if (g_extra_tt_base) init_tt(g_extra_tt_base, kMaxExtraTracks);
    if (g_extra_overall_base) init_overall(g_extra_overall_base, kMaxExtraTracks);
    if (g_extra_setup_base) init_setup(g_extra_setup_base, kMaxExtraSetups);
}

u32 extra_tracks_count() {
    if (g_online_image || !mem::readable(kTracksVec, 12)) return 0;
    const u32 begin = ld32(kTracksVec + 4), end = ld32(kTracksVec + 8);
    if (!begin || end < begin) return 0;
    return (end - begin) >> 2;
}

// --- Overall records (440 B stride) ---
// 0x002036C4 (stat_overallrecords): after `add r11, r11, r9`; r30 = track_idx
void extra_overall_2036c4_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[30];
    if (idx >= kStockTracks) c.r[11] = extra_overall_ptr(idx, "0x2036c4");
}

// 0x001FCBF4 (raceweekend_fastestlap): before `add r29, r29, r3`; r3 = track_idx * 440
void extra_overall_1fcbf4_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[3] / kOverallStride;
    if (idx >= kStockTracks) {
        c.r[29] = extra_overall_ptr(idx, "0x1fcbf4");
        c.r[3] = 0;
    }
}

// 0x00248518 (session record write): before `add r29, r29, r10`; r10 = track_idx * 440
void extra_overall_248518_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[10] / kOverallStride;
    if (idx >= kStockTracks) {
        c.r[29] = extra_overall_ptr(idx, "0x248518");
        c.r[10] = 0;
    }
}

// --- Time Trial records (104 B stride) ---
// 0x00202A28 (stat_timedtestsession): before `add r29, r29, r0`; r30 = track_idx
void extra_tt_202a28_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[30];
    if (idx >= kStockTracks) {
        c.r[29] = extra_tt_ptr(idx, "0x202a28");
        c.r[0] = 0;
    }
}

// 0x00247F0C: before `add r29, r29, r28`; r28 = track_idx * 104
void extra_tt_247f0c_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[28] / kTtStride;
    if (idx >= kStockTracks) {
        c.r[29] = extra_tt_ptr(idx, "0x247f0c");
        c.r[28] = 0;
    }
}

// 0x0061EFEC: before `add r29, r29, r27`; r27 = track_idx * 104
void extra_tt_61efec_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[27] / kTtStride;
    if (idx >= kStockTracks) {
        c.r[29] = extra_tt_ptr(idx, "0x61efec");
        c.r[27] = 0;
    }
}

// 0x00621AEC: before `add r29, r29, r27`; r27 = track_idx * 104
void extra_tt_621aec_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[27] / kTtStride;
    if (idx >= kStockTracks) {
        c.r[29] = extra_tt_ptr(idx, "0x621aec");
        c.r[27] = 0;
    }
}

// --- 32-bit trophy bitmask guards (protect Driver=bit 18 & Constructor=bit 19 trophies) ---
// 0x002011B8 (after GetCurrentTrack): save track_idx; 0x002011D0 (cmpi r9, 0; bne skip): force skip if >= 18
void extra_trophy_save1_probe(PPUContext& c) { g_trophy_track_1 = (u32)c.r[3]; }
void extra_trophy_skip1_probe(PPUContext& c) {
    if (g_trophy_track_1 >= 18u) c.r[9] = 1;
}

// 0x00201274 (rlwinm r3, r3, 0, 24, 31 before slw r3, r28, r3): shift by 32 -> 0 (not won) for >= 18
void extra_trophy_query_probe(PPUContext& c) {
    if ((u32)c.r[3] >= 18u) c.r[3] = 32u;
}

// 0x001FE460 (after GetCurrentTrack): save track_idx; 0x001FE474 (cmpi r11, 0; bne skip): force skip if >= 18
void extra_trophy_save3_probe(PPUContext& c) { g_trophy_track_3 = (u32)c.r[3]; }
void extra_trophy_skip3_probe(PPUContext& c) {
    if (g_trophy_track_3 >= 18u) c.r[11] = 1;
}

// --- World Championship custom calendar (DATABASE/calendar.txt) ---
// 0x00249FDC (in sub_00249FA4 right after sub_00247A04): set Round (completed+1) starting track_idx
void wc_calendar_start_probe(PPUContext& c) {
    if (g_online_image) return;
    const auto* cal = resolve_custom_calendar();
    if (!cal) return;
    const u32 completed = season_rounds_completed((u32)c.r[2]);
    if (completed < 18u) {
        st32((u32)c.r[30] + 20u, (*cal)[completed]);
        LOG_I("calendar: World Championship starting round %u/18 -> slot %u (idx %u)", completed + 1u,
              (*cal)[completed] + 1u, (*cal)[completed]);
    }
}

// 0x0024A030 (in sub_00249FA4 right after sub_001E1700): return round index (completed-1) so r3+1 = next round 1..18
void wc_calendar_after_race_probe(PPUContext& c) {
    if (g_online_image) return;
    if (!resolve_custom_calendar()) return;
    const u32 completed = season_rounds_completed((u32)c.r[2]);
    if (completed >= 1u) c.r[3] = (u64)(completed - 1u);
}

// 0x0024A004 (in sub_00249FA4 right before sub_001E19B0): map round index in r4 to calendar track_idx
void wc_calendar_next_track_probe(PPUContext& c) {
    if (g_online_image) return;
    const auto* cal = resolve_custom_calendar();
    if (!cal) return;
    const u32 round = (u32)c.r[4];
    if (round < 18u) {
        c.r[4] = (*cal)[round];
        LOG_I("calendar: World Championship advancing to round %u/18 -> slot %u (idx %u)", round + 1u,
              (*cal)[round] + 1u, (*cal)[round]);
    }
}

// 0x001FD34C (in sub_001FD2E8 right after sub_001E1700): map current track to round index (completed-1)
void wc_calendar_wincheck_probe(PPUContext& c) {
    if (g_online_image) return;
    if (!resolve_custom_calendar()) return;
    const u32 completed = (u32)c.r[29];
    if (completed >= 1u && completed <= 18u) {
        c.r[3] = (u64)(completed - 1u);
    } else if (completed == 0u) {
        c.r[3] = 0u;
    }
}

// --- Car setup table overflow guard (PlayerProfile + 0x12860, stride 196 B, 19x19 stock entries) ---
// 0x001EB0B8 (in sub_001EB080 before sub_0020B638): r3 = setup_idx, r29 = entry ptr
void extra_setup_save_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[3];
    if (idx >= kStockSetups) c.r[29] = extra_setup_ptr(idx, "0x1eb0b8");
}

// 0x001EB154 (in sub_001EB110 direct-idx path before lbz r0, 6(r31)): r0 = setup_idx, r31 = entry ptr
void extra_setup_load1_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[0];
    if (idx >= kStockSetups) c.r[31] = extra_setup_ptr(idx, "0x1eb154");
}

// 0x001EB180 (in sub_001EB110 right after sub_001EAF94): r3 = setup_idx
void extra_setup_load2_save_probe(PPUContext& c) { g_setup_load_idx = (u32)c.r[3]; }

// 0x001EB194 (in sub_001EB110 before lbz r0, 6(r31)): r31 = entry ptr
void extra_setup_load2_probe(PPUContext& c) {
    if (g_setup_load_idx >= kStockSetups) c.r[31] = extra_setup_ptr(g_setup_load_idx, "0x1eb194");
}

// --- Variable-length Career Mode calendar guards (1..24 GP rounds) ---
// 0x0028D768 (sub_0028D6F8, before bgt cr7, L_28D7A4): r0 = round index (1-based)
void career_len_28d768_probe(PPUContext& c) {
    const u32 n = career_gp_count();
    if (n == 18u) return;
    set_cr7_u32(c, (u32)c.r[0], n);
}

// 0x0028EC74 (sub_0028EC14, before bgt cr7, L_28ECD8): r11 = round + 5, r4 = wraparound fallback
void career_len_28ec74_probe(PPUContext& c) {
    const u32 n = career_gp_count();
    if (n == 18u) return;
    const u32 target = (u32)c.r[11];
    set_cr7_u32(c, target, n);
    if (target > n) c.r[4] = (u64)(((target - 1u) % n) + 1u);
}

// 0x002B1DBC (sub_002B1D40, before ble cr7, L_2B1D68): r0 = CALENDAR->round
void career_len_2b1dbc_probe(PPUContext& c) {
    const u32 n = career_gp_count();
    if (n == 18u) return;
    set_cr7_u32(c, (u32)c.r[0], n);
}

// 0x0026BA30 / 0x0026BBF0 (sub_0026B910 / sub_0026BAD0, before stw r0, 152(r29)): Lua cSeasonLength
void career_len_cseason_probe(PPUContext& c) {
    c.r[0] = (u64)career_gp_count();
}
