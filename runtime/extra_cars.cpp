// Expanded grid support (Phase 1: 24-car / 12-team Quick Race PoC, supporting up to 13 teams / 26 cars).
//
// Keeps stock 22-car / 11-team databases 100% untouched: when the TEAMS vector (0x1011087C) contains only the
// stock 22 team records (11 modern + 8 classic + online + Safety + Studio), extra_cars_teams() returns 11 and
// every hook below passes straight through to stock guest code.
//
// When extra modern team records are present (e.g. 23 total -> 12 modern teams / 24 cars):
//   - RaceSettings::participants[22] at game + 0x6AE0 (48 B each, colliding with live fields at +0x6F00) is
//     extended via per-game-object guest-RAM overflow buffers for slots 22..25 (4 x 48 B = 192 B).
//   - game.num_teams() (0x1F956C) returns extra_cars_teams().
//   - sub_004C5E60 (engine sound index) keeps modern cars 0..23 on valid modern engine banks (clamped <= 10)
//     and shifts classic car indices by extra_cars_teams() instead of hardcoded 11.
//   - TrackLogic pit-slot loops (sub_000CC8CC / sub_000CD42C) use extra_cars_teams().
//   - TrackTbf pitstop[11]/ingarage[22] (sub_001D6A2C) aliases missing pitstop12/ingarage23..24 on stock TBFs.
#include "extra_cars.h"

#include <algorithm>
#include <cstring>
#include <unordered_map>

#include "kernel.h"
#include "mods.h"

namespace {
constexpr u32 kTeamsVec = 0x1011087C;   // std::vector<TeamRecord*>: +4 begin, +8 end
constexpr u32 kDriversVec = 0x1011088C; // std::vector<DriverRecord*>: +4 begin, +8 end
constexpr u32 kNonModernTeams = 11;     // 8 classic + online + Safety + Studio
constexpr u32 kMinRaceTeams = 10;       // min 20 cars (e.g. Super Aguri removed)
constexpr u32 kStockRaceTeams = 11;
constexpr u32 kMaxRaceTeams = 13;       // max 26 cars
constexpr u32 kPartsOff = 0x6AE0;
constexpr u32 kPartSize = 48;
constexpr u32 kStockParts = 22;
constexpr u32 kOverflowSlots = kMaxRaceTeams * 2 - kStockParts;  // 4 slots (22..25)

// Guest helpers used by RaceSettings (sub_001E1784 / sub_001E187C / sub_001E1C14 / sub_001E1EFC)
constexpr u32 kStrAssign = 0x00023498;   // basic_string::assign(this, {ptr, len}) or cstr
constexpr u32 kStrClear  = 0x0001F470;   // basic_string::~basic_string / clear

std::unordered_map<u32, u32>& overflow_map() {
    static std::unordered_map<u32, u32> m;
    return m;
}

u32 get_or_alloc_overflow(u32 game_ptr) {
    auto& m = overflow_map();
    auto it = m.find(game_ptr);
    if (it != m.end()) return it->second;
    const u32 buf = mem::alloc(kOverflowSlots * kPartSize);
    memset(gmem(buf), 0, kOverflowSlots * kPartSize);
    m[game_ptr] = buf;
    return buf;
}

u64 call_guest(PPUContext& c, u32 fn, std::initializer_list<u64> args) {
    const PPUContext saved = c;
    int i = 0;
    for (u64 a : args) c.r[3 + i++] = a;
    c.lr = 0;
    call_indirect(c, fn);
    const u64 ret = c.r[3];
    c = saved;
    return ret;
}
}  // namespace

u32 extra_cars_teams() {
    const u32 begin = ld32(kTeamsVec + 4), end = ld32(kTeamsVec + 8);
    if (!begin || end <= begin) return kStockRaceTeams;
    const u32 total = (end - begin) / 4;
    if (total < kNonModernTeams + kMinRaceTeams) return kStockRaceTeams;
    const u32 n = std::clamp<u32>(total - kNonModernTeams, kMinRaceTeams, kMaxRaceTeams);
    static u32 logged = kStockRaceTeams;
    if (logged != n) {
        logged = n;
        LOG_I("extra_cars: active grid = %u teams / %u cars (total team records=%u)", n, n * 2, total);
    }
    return n;
}

u32 extra_cars_count() {
    return extra_cars_teams() * 2;
}

u32 extra_cars_participant_addr(u32 game_ptr, u32 idx) {
    if (idx < kStockParts) return game_ptr + kPartsOff + idx * kPartSize;
    if (idx >= kMaxRaceTeams * 2) return game_ptr + kPartsOff;
    return get_or_alloc_overflow(game_ptr) + (idx - kStockParts) * kPartSize;
}

// --- RaceSettings hooks & probes ---

// 0x1E1784: sub_001E1784(r3=settings, r4=idx, r5=driver_str, r6=team_str)
bool race_settings_set_hook(PPUContext& c) {
    const u32 idx = (u32)c.r[4];
    if (idx < kStockParts) return false;
    const u32 entry = extra_cars_participant_addr((u32)c.r[3], idx);
    call_guest(c, kStrAssign, {entry, c.r[5]});
    call_guest(c, kStrAssign, {entry + 24, c.r[6]});
    return true;
}

// 0x1E17F8: sub_001E17F8(r3=out, r4=settings, r5=idx) -> driver pair
bool race_settings_get_drv_hook(PPUContext& c) {
    const u32 idx = (u32)c.r[5];
    if (idx < kStockParts) return false;
    const u32 entry = extra_cars_participant_addr((u32)c.r[4], idx);
    st64((u32)c.r[3], ld64(entry));
    return true;
}

// 0x1E181C: sub_001E181C(r3=out, r4=settings, r5=idx) -> team pair
bool race_settings_get_team_hook(PPUContext& c) {
    const u32 idx = (u32)c.r[5];
    if (idx < kStockParts) return false;
    const u32 entry = extra_cars_participant_addr((u32)c.r[4], idx);
    st64((u32)c.r[3], ld64(entry + 24));
    return true;
}

// 0x1E1D18 (in sub_001E1C14) / 0x1E2000 (in sub_001E1EFC): clear RaceSettings overflow slots (r30 = settings)
void race_settings_clear_probe(PPUContext& c) {
    const u32 settings = (u32)c.r[30];
    auto& m = overflow_map();
    auto it = m.find(settings);
    if (it == m.end()) return;
    const u32 base = it->second;
    for (u32 i = 0; i < kOverflowSlots; i++) {
        call_guest(c, kStrClear, {base + i * kPartSize});
        call_guest(c, kStrClear, {base + i * kPartSize + 24});
    }
}

// 0x1E1934 in sub_001E187C: r28 = settings, r31 = idx, r3 = entry, r29 = entry + 0x18
void race_settings_find_probe(PPUContext& c) {
    const u32 idx = (u32)c.r[31];
    if (idx < kStockParts) return;
    const u32 entry = extra_cars_participant_addr((u32)c.r[28], idx);
    c.r[3] = entry;
    c.r[29] = entry + 24u;
}

// --- game.num_teams() probe ---

// 0x1F956C in sub_001F953C (right after ldf32 c.f[1] = 11.0f)
void num_teams_probe(PPUContext& c) {
    c.f[1].d = (double)extra_cars_teams();
}

// --- Audio engine sound classic-split hook ---

// 0x4C5E60: int engine_sound_idx(int order)
// Stock: order <= 21 ? order / 2 : order - 11
bool engine_sound_idx_hook(PPUContext& c) {
    const u32 n_teams = extra_cars_teams();
    if (n_teams <= kStockRaceTeams) return false;
    const s32 order = (s32)c.r[3];
    const s32 n_cars = (s32)(n_teams * 2);
    if (order < n_cars)
        c.r[3] = (u64)(s64)std::min(order / 2, (s32)kStockRaceTeams - 1);
    else
        c.r[3] = (u64)(s64)(order - (s32)n_teams);
    return true;
}

// --- TrackLogic pit-slot loop probes ---
// sub_000CD42C: cmpwi r27, 0xB at 0xCD5F0 & 0xCD61C -> compare r27 against extra_cars_teams()
void pit_slot_cmp_cd5f0_probe(PPUContext& c) {
    const s64 a = (s64)c.r[27];
    const s64 b = (s64)extra_cars_teams();
    c.cr[28] = (a < b);
    c.cr[29] = (a > b);
    c.cr[30] = (a == b);
    c.cr[31] = c.xer_so;
}

// sub_000CC8CC: li r11, 0xA at 0xCCBD8 & 0xCCF20 -> set r11 = extra_cars_teams() - 1
void pit_slot_max_cc8cc_probe(PPUContext& c) {
    c.r[11] = (u64)(extra_cars_teams() - 1);
}

// Relocate static .bss 0x100DB674 (22x8 B header + 22x504 B struct = 0x2C00, ending at 0x100DE274)
// to a 0x3500-byte heap buffer (26x8 B @ +0x00, 26x504 B @ +0x100) via its sole TOC entry 0x0070982C.
// Must run unconditionally before any 0x1335E0..0x1396A4 access since +0xB0 -> +0x100 IMM_OVERRIDES are static.
static void ensure_0x100db674_reloc() {
    if (ld32(0x0070982C) == 0x100DB674) {
        const u32 buf = mem::alloc(0x3500);
        memset(gmem(buf), 0, 0x3500);
        for (u32 i = 0; i < 26; ++i) st16(buf + i * 8, 0x2000);  // matches sub_00134F7C static init
        st32(0x0070982C, buf);
        LOG_I("extra_cars: relocated 0x100DB674 (22x8+22x504 B) -> %08x (26x8+26x504 B) via TOC[0x0070982C]", buf);
    }
}

void reloc_100db674_probe(PPUContext&) {
    ensure_0x100db674_reloc();
}

// Safe loop limit for PitCrewManager::init (sub_00315FDC at 0x316274):
// 11 on stock <=11-team packs, 12 on 12-team packs (clamped to actual 0x519933B8 table size).
u32 extra_cars_pit_crew_limit(u32 crew_arr) {
    u32 limit = std::min(std::max(extra_cars_teams(), kStockRaceTeams), 12u);
    if (crew_arr && mem::readable(crew_arr, 16)) {
        const u32 n1 = ld32(crew_arr + 4);
        const u32 n2 = ld32(crew_arr + 8);
        const u32 avail = (n1 && n2) ? std::min(n1, n2) : std::max(n1, n2);
        if (avail >= kStockRaceTeams && avail < limit) limit = avail;
    }
    return limit;
}

static u32 find_tbf_spline(u32 sp_tbl, u32 hash) {
    if (!sp_tbl || !mem::readable(sp_tbl, 12)) return 0;
    const u32 begin = ld32(sp_tbl + 4);
    const u32 end = ld32(sp_tbl + 8);
    if (!begin || end <= begin || !mem::readable(begin, end - begin)) return 0;
    for (u32 p = begin; p < end; p += 4) {
        const u32 sp = ld32(p);
        if (sp && mem::readable(sp, 0x20) && ld32(sp + 16) == hash) return sp;
    }
    return 0;
}

// --- TrackTbf tail-relocation (unconditional for stock 11-team and expanded 12/13-team grids) ---
// At 0x1D6F3C (end of sub_001D6D70, after sub_001D6A2C loads splines AND 0x1D6EFC reads the 0x17B0 raw .tbf blob),
// r27 = TrackTbf*. Copies all 5 car/team-indexed arrays into the expanded tail (+0x18E0..+0x1D00).
// If the .tbf carries pit12.py's real splines ("pitstop12", "ingarage23", "ingarage24", "pit12meta"), populates
// Team 12 (slot 11, cars 22..23) with its own pitbox & garage lines; otherwise falls back to aliasing Team 11.
void track_tbf_alias_probe(PPUContext& c) {
    ensure_0x100db674_reloc();
    const u32 tbf = (u32)c.r[27];
    if (!tbf) return;
    memset(gmem(tbf + 0x18E0), 0, 0x1D00 - 0x18E0);

    // pitstop[13] at +0x18E0 (from +0x14, 11 x 4 B)
    memcpy(gmem(tbf + 0x18E0), gmem(tbf + 0x14), 11 * 4);
    const u32 ps10 = ld32(tbf + 0x14 + 10 * 4);
    st32(tbf + 0x18E0 + 11 * 4, ps10);
    st32(tbf + 0x18E0 + 12 * 4, ps10);

    // ingarage[26] at +0x1920 (from +0x40, 22 x 4 B)
    memcpy(gmem(tbf + 0x1920), gmem(tbf + 0x40), 22 * 4);
    const u32 ig20 = ld32(tbf + 0x40 + 20 * 4);
    const u32 ig21 = ld32(tbf + 0x40 + 21 * 4);
    st32(tbf + 0x1920 + 22 * 4, ig20);
    st32(tbf + 0x1920 + 23 * 4, ig21);
    st32(tbf + 0x1920 + 24 * 4, ig20);
    st32(tbf + 0x1920 + 25 * 4, ig21);

    // pitbox[13] at +0x19A0 (from +0x15E0, 11 x 48 B)
    memcpy(gmem(tbf + 0x19A0), gmem(tbf + 0x15E0), 11 * 48);
    memcpy(gmem(tbf + 0x19A0 + 11 * 48), gmem(tbf + 0x15E0 + 10 * 48), 48);
    memcpy(gmem(tbf + 0x19A0 + 12 * 48), gmem(tbf + 0x15E0 + 10 * 48), 48);

    // garage_spline_idx[26] at +0x1C10 (from +0x17F0, 22 x 2 B)
    memcpy(gmem(tbf + 0x1C10), gmem(tbf + 0x17F0), 22 * 2);
    const u16 gs20 = ld16(tbf + 0x17F0 + 20 * 2);
    const u16 gs21 = ld16(tbf + 0x17F0 + 21 * 2);
    st16(tbf + 0x1C10 + 22 * 2, gs20);
    st16(tbf + 0x1C10 + 23 * 2, gs21);
    st16(tbf + 0x1C10 + 24 * 2, gs20);
    st16(tbf + 0x1C10 + 25 * 2, gs21);

    // car_grid_field[26] at +0x1C50 (from +0x181C, 22 x 4 B)
    memcpy(gmem(tbf + 0x1C50), gmem(tbf + 0x181C), 22 * 4);
    const u32 gf20 = ld32(tbf + 0x181C + 20 * 4);
    const u32 gf21 = ld32(tbf + 0x181C + 21 * 4);
    st32(tbf + 0x1C50 + 22 * 4, gf20);
    st32(tbf + 0x1C50 + 23 * 4, gf21);
    st32(tbf + 0x1C50 + 24 * 4, gf20);
    st32(tbf + 0x1C50 + 25 * 4, gf21);

    // Load real 12th-team pitbox & 23rd/24th garage splines if present in the .tbf spline table.
    const u32 sp_tbl = ld32(tbf + 4);
    const u32 ps12 = find_tbf_spline(sp_tbl, mods::name_hash("pitstop12"));
    const u32 ig23 = find_tbf_spline(sp_tbl, mods::name_hash("ingarage23"));
    const u32 ig24 = find_tbf_spline(sp_tbl, mods::name_hash("ingarage24"));
    const u32 meta = find_tbf_spline(sp_tbl, mods::name_hash("pit12meta"));
    if (ps12 && ig23 && ig24 && meta && ld32(meta + 0) == 4u) {
        const u32 mdata = ld32(meta + 0x18);
        if (mdata && mem::readable(mdata, 64) && ld32(mdata + 60) == 0x50543132u) {
            st32(tbf + 0x18E0 + 11 * 4, ps12);
            st32(tbf + 0x18E0 + 12 * 4, ps12);

            st32(tbf + 0x1920 + 22 * 4, ig23);
            st32(tbf + 0x1920 + 23 * 4, ig24);
            st32(tbf + 0x1920 + 24 * 4, ig23);
            st32(tbf + 0x1920 + 25 * 4, ig24);

            memcpy(gmem(tbf + 0x19A0 + 11 * 48), gmem(mdata), 48);
            memcpy(gmem(tbf + 0x19A0 + 12 * 48), gmem(mdata), 48);

            const u16 gs22 = ld16(mdata + 48);
            const u16 gs23 = ld16(mdata + 50);
            st16(tbf + 0x1C10 + 22 * 2, gs22);
            st16(tbf + 0x1C10 + 23 * 2, gs23);
            st16(tbf + 0x1C10 + 24 * 2, gs22);
            st16(tbf + 0x1C10 + 25 * 2, gs23);

            const u32 gf22 = ld32(mdata + 52);
            const u32 gf23 = ld32(mdata + 56);
            st32(tbf + 0x1C50 + 22 * 4, gf22);
            st32(tbf + 0x1C50 + 23 * 4, gf23);
            st32(tbf + 0x1C50 + 24 * 4, gf22);
            st32(tbf + 0x1C50 + 25 * 4, gf23);

            LOG_I("extra_cars: TrackTbf=%08x loaded real pit12 splines (ps12=%08x ig23=%08x ig24=%08x gs=%u/%u gf=%u/%u)",
                  tbf, ps12, ig23, ig24, gs22, gs23, gf22, gf23);
            return;
        }
    }

    if (extra_cars_teams() > kStockRaceTeams) {
        LOG_I("extra_cars: TrackTbf=%08x using fallback aliased pit11/gar21-22 (pitstop[10]=%08x ingarage[20..21]=%08x/%08x)",
              tbf, ps10, ig20, ig21);
    }
}

// --- sub_001C15B0 stack temp Entry[22] buffer redirect ---
// Redirects Entry tmp[22] (r1 + 140..668) to a 26-entry guest heap buffer so sorting 24 entries
// cannot overwrite saved registers r18..r31 at r1 + 672.
static u32 g_session_tmp_buf = 0;

static u32 ensure_session_tmp_buf() {
    if (!g_session_tmp_buf) {
        g_session_tmp_buf = mem::alloc(26 * 24 + 32);
    }
    return g_session_tmp_buf;
}

void session_sort_tmp_begin_probe(PPUContext& c) {
    c.r[30] = ensure_session_tmp_buf();
}

void session_sort_tmp_end_probe(PPUContext& c) {
    c.r[0] = ensure_session_tmp_buf() + 26 * 24;
}

// --- Physics tick 22-car stack buffer redirects (sub_0016C168 / sub_0016EBAC) ---
// sub_0016C168: bool flag[22] at r1+0x74 (r16) and struct[22] x 272 B at r1+0x190 (r14/r27)
// sub_0016EBAC: bool flag[22] at r1+0x78 (r9) accessed as r16+idx+8 (r16 = r1+0x70)
static u32 g_phys_16c168_flags = 0;
static u32 g_phys_16c168_entries = 0;
static u32 g_phys_16ebac_flags = 0;

static u32 ensure_phys_16c168_flags() {
    if (!g_phys_16c168_flags) g_phys_16c168_flags = mem::alloc(64);
    return g_phys_16c168_flags;
}

static u32 ensure_phys_16c168_entries() {
    if (!g_phys_16c168_entries) {
        const u32 raw = mem::alloc(26 * 272 + 256);
        g_phys_16c168_entries = (raw + 127u) & ~127u;
        memset(gmem(g_phys_16c168_entries), 0, 26 * 272);
    }
    return g_phys_16c168_entries;
}

static u32 ensure_phys_16ebac_flags() {
    if (!g_phys_16ebac_flags) g_phys_16ebac_flags = mem::alloc(64);
    return g_phys_16ebac_flags;
}

// Relocate static .bss array 0x1010F000 (22 x 272 B = 0x1760, ending at 0x10110760)
// to a 128-byte-aligned 26 x 272 B heap buffer via its sole TOC reference (0x00709F64).
static void ensure_phys_16ebac_spu_buf() {
    if (extra_cars_teams() <= kStockRaceTeams) return;
    if (ld32(0x00709F64) == 0x1010F000) {
        const u32 raw = mem::alloc(26 * 272 + 256);
        const u32 aligned = (raw + 127u) & ~127u;
        memset(gmem(aligned), 0, 26 * 272);
        st32(0x00709F64, aligned);
        LOG_I("extra_cars: relocated 0x1010F000 (22x272 B) -> %08x (26x272 B) via TOC[0x00709F64]", aligned);
    }
}

void phys_16c168_flags_probe(PPUContext& c) {
    const u32 buf = ensure_phys_16c168_flags();
    memset(gmem(buf), 0, 64);
    c.r[16] = buf;
}

void phys_16c168_r14_probe(PPUContext& c) {
    c.r[14] = ensure_phys_16c168_entries();
}

void phys_16c168_r27_probe(PPUContext& c) {
    c.r[27] = ensure_phys_16c168_entries();
}

void phys_16ebac_r9_probe(PPUContext& c) {
    ensure_phys_16ebac_spu_buf();
    const u32 buf = ensure_phys_16ebac_flags();
    memset(gmem(buf), 0, 64);
    st16(buf, 0xFFFF);  // sub_0016EBAC uses r16+0 (r27) as u16 event-flag wait mask (0x16ED80 writes 0xFFFF to r1+112)
    c.r[9] = buf + 8;
}

void phys_16ebac_r16_probe(PPUContext& c) {
    c.r[16] = ensure_phys_16ebac_flags();
}

// The 0x430-byte result message is embedded in guest objects and copied by value.
// Keep the stock wire length and native count. Bytes 1..3 are alignment padding
// before row 0; carry a generation tag there so copies can resolve extra rows.
namespace {
constexpr u32 result_rows = 4, result_stride = 48, result_count = 0x424;
constexpr u32 extension_capacity = 4;
constexpr u32 extension_slots = 1024;
struct ClassificationTail { u32 tag, rows, data; };
ClassificationTail classification_tails[extension_slots]{};
u32 classification_generation = 0;

u32 result_tag(u32 packet) {
    return (u32(ld8(packet + 1)) << 16) | ld16(packet + 2);
}

ClassificationTail* result_tail(u32 packet) {
    if (!packet || ld32(packet + result_count) != 22) return nullptr;
    const u32 tag = result_tag(packet);
    auto& tail = classification_tails[tag % extension_slots];
    return tag && tag == tail.tag ? &tail : nullptr;
}

struct ClassificationView { u32 data = 0, original = 0; };
thread_local ClassificationView classification_view;
}

bool classification_append_hook(PPUContext& c) {
    const u32 packet = u32(c.r[3]), count = ld32(packet + result_count);
    if (count == 0) { st8(packet + 1, 0); st16(packet + 2, 0); }
    if (count < 22 || extra_cars_count() <= 22) return false;

    // Give each appended version its own tail so an already-published copy
    // continues to describe exactly the field it had when published.
    const auto* previous = result_tail(packet);
    const u32 rows = previous ? previous->rows : 0;
    classification_generation = classification_generation % 0xffffff + 1;
    auto& tail = classification_tails[classification_generation % extension_slots];
    if (!tail.data) tail.data = mem::alloc((extension_capacity + 1) * result_stride);
    if (previous) memmove(gmem(tail.data), gmem(previous->data), rows * result_stride);
    tail.tag = classification_generation;
    tail.rows = std::min(rows + 1, extension_capacity);
    st8(packet + 1, u8(tail.tag >> 16));
    st16(packet + 2, u16(tail.tag));
    const u32 row = tail.data + rows * result_stride;
    memset(gmem(row), 0, result_stride);
    for (u32 off : {8u, 12u, 16u}) st32(row + off, 0x08dcfdb3);
    st16(row + 20, 22);
    c.r[3] = row;
    return true;
}

void classification_rows_probe(PPUContext& c) {
    const u32 packet = u32(c.r[9]);
    const auto* tail = result_tail(packet);
    if (!tail) return;
    auto& view = classification_view;
    constexpr u32 end = result_rows + kMaxGridCars * result_stride;
    if (!view.data) view.data = mem::alloc(end + 4);
    memcpy(gmem(view.data), gmem(packet), result_count);
    memcpy(gmem(view.data + result_count), gmem(tail->data), tail->rows * result_stride);
    st32(view.data + end, 22 + tail->rows);
    view.original = packet;
    st32(u32(c.r[1]) + 116, view.data);
    c.r[9] = view.data + end - result_count;
}

void classification_release_probe(PPUContext& c) {
    auto& view = classification_view;
    if (view.original && ld32(u32(c.r[1]) + 116) == view.data) {
        st32(u32(c.r[1]) + 116, view.original);
        view.original = 0;
    }
}

void classification_pages_probe(PPUContext& c) {
    const auto* tail = result_tail(u32(c.r[8]));
    if (!tail) return;
    static thread_local u32 count_word = 0;
    if (!count_word) count_word = mem::alloc(4);
    st32(count_word, 22 + tail->rows);
    c.r[8] = count_word - result_count;
}

bool extra_cars_result_tail(u32 packet, u32& out_rows, u32& out_data) {
    const auto* tail = result_tail(packet);
    if (!tail || !tail->rows || !tail->data) return false;
    out_rows = tail->rows;
    out_data = tail->data;
    return true;
}

// sub_0024A0C4 (Career simulated GP when player is Test Driver): at 0x24A160, stock code only copied 0x218 B
// from Session+0x530 into r1+0x160 (truncating the expanded 26-entry 0x278-byte EntryList and missing count
// at Session+0x7A4). Copy the full 0x278-byte EntryList into a persistent buffer, point r22 at it, and write
// the real track_hash / entrant_count to r1+352 / r1+884 for all grid sizes (20, 22, 24).
void sim_race_entrylist_probe(PPUContext& c) {
    static u32 copy_buf = 0;
    if (!copy_buf) copy_buf = mem::alloc(0x280);
    const u32 sess = (u32)c.r[28];
    if (!sess || !mem::readable(sess + 0x530, 0x278)) return;
    memcpy(gmem(copy_buf), gmem(sess + 0x530), 0x278);
    const u32 sp = (u32)c.r[1];
    st32(sp + 352, ld32(copy_buf + 0));
    st32(sp + 884, ld32(copy_buf + 0x274));
    c.r[22] = copy_buf;
}

// 0x236D24 (sub_00236D24 = CarRenderer::setTeams): Lua's gCarRenderer:setForTeamSelect() hardcodes
// a 1..11 loop when building the 3D garage team list. When a mod pack has 10 or 12+ modern teams,
// adjust the leading modern-team block {0..10} to {0..extra_cars_teams()-1} while preserving any
// trailing classic-car entries (Time Trial / Classic Races).
void garage_set_teams_probe(PPUContext& c) {
    const u32 n_teams = extra_cars_teams();
    if (n_teams == kStockRaceTeams) return;
    const u32 src_vec = (u32)c.r[4];
    if (!src_vec || !mem::readable(src_vec, 16)) return;
    const u32 vb = ld32(src_vec + 4), ve = ld32(src_vec + 8);
    if (!vb || ve <= vb) return;
    const u32 n = (ve - vb) / 12u;
    if (n < kStockRaceTeams || n > 64u) return;
    for (u32 i = 0; i < kStockRaceTeams; i++) {
        if (ld32(vb + i * 12u) != i || ld32(vb + i * 12u + 4u) != i || ld32(vb + i * 12u + 8u) != i)
            return;
    }
    const u32 tail_n = n - kStockRaceTeams;
    const u32 new_n = n_teams + tail_n;
    if (new_n > 64u) return;
    static u32 s_vec_hdr = 0;
    static u32 s_vec_buf = 0;
    if (!s_vec_hdr) {
        s_vec_hdr = mem::alloc(16);
        s_vec_buf = mem::alloc(64u * 12u);
    }
    for (u32 i = 0; i < n_teams; i++) {
        st32(s_vec_buf + i * 12u + 0u, i);
        st32(s_vec_buf + i * 12u + 4u, i);
        st32(s_vec_buf + i * 12u + 8u, i);
    }
    for (u32 j = 0; j < tail_n; j++) {
        const u32 src_off = vb + (kStockRaceTeams + j) * 12u;
        const u32 dst_off = s_vec_buf + (n_teams + j) * 12u;
        st32(dst_off + 0u, ld32(src_off + 0u));
        st32(dst_off + 4u, ld32(src_off + 4u));
        st32(dst_off + 8u, ld32(src_off + 8u));
    }
    st32(s_vec_hdr + 0u, 0);
    st32(s_vec_hdr + 4u, s_vec_buf);
    st32(s_vec_hdr + 8u, s_vec_buf + new_n * 12u);
    st32(s_vec_hdr + 12u, s_vec_buf + 64u * 12u);
    c.r[4] = s_vec_hdr;
    LOG_I("extra_cars: adjusted 3D Garage team list %u -> %u entries (%u modern + %u tail)", n, new_n, n_teams, tail_n);
}

// --- Missing / deleted team & driver safety (regional defaults & stale profiles) ---
// Stock launchscripts/febootscript.lub hardcodes regional defaults (US: ToroRosso/sspeed, EU: Honda/jbutton
// or Renault/falonso, JP: SuperAguri/tsato, etc.) and Offline.luc hardcodes "falonso" when leaving classic
// cars. When a mod pack deletes one of those stock teams, sub_001E1AF4 / sub_001E1B64 / sub_001E1A60 return
// NULL (which every caller immediately dereferences -> guest memory fault), and playerteam/playerdriver hold
// an ID absent from the active TEAMS/DRIVERS lists. Remap missing IDs to the first active team & its driver1.
namespace {
u32 first_active_team_rec() {
    const u32 begin = ld32(kTeamsVec + 4), end = ld32(kTeamsVec + 8);
    if (!begin || end <= begin || !mem::readable(begin, 4)) return 0;
    return ld32(begin);
}

u32 team_id_cstr(u32 team_rec) {
    if (!team_rec || !mem::readable(team_rec, 0x48)) return 0;
    const u32 pool = ld32(team_rec + 0x0C);
    if (!pool) return 0;
    const u32 off = ld32(team_rec + 0x28);
    return (off != 0xFFFFFFFFu) ? (pool + off) : pool;
}

u32 team_driver1_cstr(u32 team_rec) {
    if (!team_rec || !mem::readable(team_rec, 0x48)) return 0;
    const u32 pool = ld32(team_rec + 0x0C);
    const u32 off = ld32(team_rec + 0x40);
    if (!pool || off == 0xFFFFFFFFu) return 0;
    return pool + off;
}

u32 find_team_rec_by_name(const std::string& name) {
    if (name.empty()) return 0;
    const u32 begin = ld32(kTeamsVec + 4), end = ld32(kTeamsVec + 8);
    if (!begin || end <= begin) return 0;
    const u32 h = mods::name_hash(name);
    for (u32 p = begin; p < end; p += 4) {
        const u32 rec = ld32(p);
        if (rec && ld32(rec + 0x24) == h) return rec;
    }
    return 0;
}

u32 find_driver_rec_by_name(const std::string& name) {
    if (name.empty()) return 0;
    const u32 begin = ld32(kDriversVec + 4), end = ld32(kDriversVec + 8);
    if (!begin || end <= begin) return 0;
    const u32 h = mods::name_hash(name);
    for (u32 p = begin; p < end; p += 4) {
        const u32 rec = ld32(p);
        if (rec && ld32(rec + 0xD8) == h) return rec;
    }
    return 0;
}

u32 find_team_rec_for_driver(const std::string& drv) {
    if (drv.empty()) return 0;
    const u32 begin = ld32(kTeamsVec + 4), end = ld32(kTeamsVec + 8);
    if (!begin || end <= begin) return 0;
    const u32 h = mods::name_hash(drv);
    for (u32 p = begin; p < end; p += 4) {
        const u32 rec = ld32(p);
        if (!rec) continue;
        const u32 pool = ld32(rec + 0x0C);
        if (!pool) continue;
        const u32 d1 = ld32(rec + 0x40), d2 = ld32(rec + 0x44);
        if (d1 != 0xFFFFFFFFu && mods::name_hash(gstr(pool + d1, 64)) == h) return rec;
        if (d2 != 0xFFFFFFFFu && mods::name_hash(gstr(pool + d2, 64)) == h) return rec;
    }
    return 0;
}

u32 first_active_driver_cstr() {
    if (const u32 d1 = team_driver1_cstr(first_active_team_rec())) return d1;
    return 0;
}

u32 first_active_driver_rec() {
    if (const u32 d1 = first_active_driver_cstr()) {
        if (const u32 rec = find_driver_rec_by_name(gstr(d1, 64))) return rec;
    }
    const u32 begin = ld32(kDriversVec + 4), end = ld32(kDriversVec + 8);
    if (!begin || end <= begin || !mem::readable(begin, 4)) return 0;
    return ld32(begin);
}

void assign_guest_string(PPUContext& c, u32 str_obj, u32 cstr_ea) {
    if (!str_obj || !cstr_ea) return;
    const std::string s = gstr(cstr_ea, 64);
    const u64 sv = ((u64)(u32)s.size() << 32) | (u64)cstr_ea;
    call_guest(c, kStrAssign, {str_obj, sv});
}
}  // namespace

// 0x1E1B54 in sub_001E1AF4 (find_team_by_name): never return NULL to unguarded callers
void find_team_fallback_probe(PPUContext& c) {
    if ((u32)c.r[3] != 0) return;
    const u32 fb = first_active_team_rec();
    if (!fb) return;
    c.r[3] = fb;
    static int logged = 0;
    if (logged++ < 8) {
        const u32 id = team_id_cstr(fb);
        LOG_W("extra_cars: find_team_by_name miss -> fallback to TEAMS[0] ('%s')", id ? gstr(id, 64).c_str() : "?");
    }
}

// 0x1E1BC4 in sub_001E1B64 (find_driver_by_name) & 0x1E1A9C in sub_001E1A60 (find_driver_by_hash)
void find_driver_fallback_probe(PPUContext& c) {
    if ((u32)c.r[3] != 0) return;
    const u32 fb = first_active_driver_rec();
    if (!fb) return;
    c.r[3] = fb;
    static int logged = 0;
    if (logged++ < 8) {
        const u32 d1 = first_active_driver_cstr();
        LOG_W("extra_cars: find_driver miss -> fallback to '%s'", d1 ? gstr(d1, 64).c_str() : "DRIVERS[0]");
    }
}

// 0x1FF65C in sub_001FF5F4 (game.playerteam getter): r4 = c_str, r9 = game + 0x6A80 + p*48
void playerteam_get_probe(PPUContext& c) {
    const u32 ea = (u32)c.r[4];
    if (!ea || !mem::readable(ea, 1)) return;
    const std::string cur = gstr(ea, 64);
    if (cur.empty() || find_team_rec_by_name(cur)) return;
    u32 fb_rec = 0;
    const u32 slot = (u32)c.r[9];
    if (slot && mem::readable(slot + 4, 4)) {
        const u32 drv_ea = ld32(slot + 4);
        if (drv_ea && mem::readable(drv_ea, 1)) fb_rec = find_team_rec_for_driver(gstr(drv_ea, 64));
    }
    if (!fb_rec) fb_rec = first_active_team_rec();
    const u32 fb_cstr = team_id_cstr(fb_rec);
    if (!fb_cstr) return;
    if (slot) assign_guest_string(c, slot + 24u, fb_cstr);
    c.r[4] = fb_cstr;
    LOG_I("extra_cars: remapped missing playerteam '%s' -> '%s'", cur.c_str(), gstr(fb_cstr, 64).c_str());
}

// 0x1FF6B4 in sub_001FF5F4 (game.playerteam setter): r4 == r28 == c_str from Lua
void playerteam_set_probe(PPUContext& c) {
    const u32 ea = (u32)c.r[4];
    if (!ea || !mem::readable(ea, 1)) return;
    const std::string want = gstr(ea, 64);
    if (want.empty() || find_team_rec_by_name(want)) return;
    const u32 fb_cstr = team_id_cstr(first_active_team_rec());
    if (!fb_cstr) return;
    c.r[4] = fb_cstr;
    c.r[28] = fb_cstr;
    LOG_I("extra_cars: remapped missing playerteam('%s') -> '%s'", want.c_str(), gstr(fb_cstr, 64).c_str());
}

// 0x1FF778 in sub_001FF710 (game.playerdriver getter): r4 = c_str, r9 = game + 0x6A80 + p*48
void playerdriver_get_probe(PPUContext& c) {
    const u32 ea = (u32)c.r[4];
    if (!ea || !mem::readable(ea, 1)) return;
    const std::string cur = gstr(ea, 64);
    if (cur.empty() || find_driver_rec_by_name(cur)) return;
    u32 fb_cstr = 0;
    const u32 slot = (u32)c.r[9];
    if (slot && mem::readable(slot + 28, 4)) {
        const u32 team_ea = ld32(slot + 28);
        if (team_ea && mem::readable(team_ea, 1)) {
            if (const u32 trec = find_team_rec_by_name(gstr(team_ea, 64))) fb_cstr = team_driver1_cstr(trec);
        }
    }
    if (!fb_cstr) fb_cstr = first_active_driver_cstr();
    if (!fb_cstr) return;
    if (slot) assign_guest_string(c, slot, fb_cstr);
    c.r[4] = fb_cstr;
    LOG_I("extra_cars: remapped missing playerdriver '%s' -> '%s'", cur.c_str(), gstr(fb_cstr, 64).c_str());
}

// 0x1FF7D0 in sub_001FF710 (game.playerdriver setter): r4 == r28 == c_str from Lua
void playerdriver_set_probe(PPUContext& c) {
    const u32 ea = (u32)c.r[4];
    if (!ea || !mem::readable(ea, 1)) return;
    const std::string want = gstr(ea, 64);
    if (want.empty() || find_driver_rec_by_name(want)) return;
    const u32 fb_cstr = first_active_driver_cstr();
    if (!fb_cstr) return;
    c.r[4] = fb_cstr;
    c.r[28] = fb_cstr;
    LOG_I("extra_cars: remapped missing playerdriver('%s') -> '%s'", want.c_str(), gstr(fb_cstr, 64).c_str());
}
