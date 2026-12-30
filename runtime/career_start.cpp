// Career start experience (launcher: Mods > Career start, F1CE_CAREER_START; in the game: the row CAREER START under
// DIFFICULTY in Single Player > Career, hle_frontend.cpp kSettingsPatch). A new career begins from career.bin
// (offline.wad), the saved state of a brand-new career: 0x24E3D4 loads it through 0x25B6DC only when no save is pending
// (*0x10041F3C == 8; "continue" goes through 0x1EBF2C and the profile's copy). Its recruitment block holds three trial
// notices (type 0xB: Toro Rosso, Super Aguri, Midland) that expire 21 days after the start (2006-02-12 -> 03-05). A
// trial books the next pre-season trial date of the schedule; a passed one (0x2AC2B8) makes an offer through
// 0x2AC0B4(team, seat), the seat from the lap margin against the team's limits: 3 test driver, 2, or 1.
//
// For non-stock grids (e.g. 20-car / 10-team or 24-car / 12-team packs), career_bin_reconcile_hook (0x25B24C, active
// only while 0x25B6DC is loading a new career) reconciles the in-memory career.bin stream against the active modern
// TEAMS and DRIVERS vectors before Career deserializes it:
//   - Prunes teams/drivers missing from the active database (e.g. Super Aguri / Sato / Ide on 20-car packs) so no
//     inbox item, trial notice, team entry, or driver entry references a nonexistent entity.
//   - Adds active teams/drivers missing from career.bin (e.g. Force India / Sutil / Winkelhock on 24-car packs),
//     cloning a backmarker team's expectations/targets and adding new drivers as rookies (0 prior history entries).
//
// After 0x25B6DC has loaded a new career, its start may be rewritten by F1CE_CAREER_START:
//   legend   every race team offers seat 1, no trial
//   famous   every race team offers seat 2, no trial
//   rising   every race team offers a trial; a passed trial of the first season offers seat 2
//   pay      the teams of career.bin's trial notices offer seat 2, no trial
#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <map>
#include <string>
#include <unordered_set>
#include <vector>

#include "extra_cars.h"
#include "kernel.h"

namespace {
constexpr u32 kToc = 0x70F138;
constexpr u32 TEAMS = 0x1011087C;   // vector of team record pointers: +4 begin, +8 end; record +0x24 = id hash
constexpr u32 DRIVERS = 0x1011088C; // vector of driver record pointers: +4 begin, +8 end; record +0xD8 = id hash
constexpr u32 CALENDAR = 0x10138F1C;      // +0 season (1-5)
constexpr u32 RECRUITMENT = 0x101392A4;   // +8 the notices' map head
constexpr u32 TRIAL_VTABLE = 0x10045D70;  // trial notice: +4 client {vtable, team hash}, +8 deadline
constexpr u32 kLoadCareer = 0x25B6DC, kDeserCareer = 0x25B24C, kNew = 0x1AC10, kNewMemStream = 0x19C5C,
              kFree = 0x1BAC8, kMemStreamInit = 0x56945C, kContractStart = 0x28FA94, kContractExpiry = 0x28F660,
              kOfferNotice = 0x27FD9C, kTrialNotice = 0x2AD268, kAddNotice = 0x2901CC;

enum Mode { ORIGINAL, LEGEND, FAMOUS, RISING, PAY };
const char* const MODE_NAMES[] = {"original", "legend", "famous", "rising", "pay"};

Mode parse(const char* v) {
    const std::string s = v ? v : "";
    for (int n = LEGEND; n <= PAY; n++)
        if (s == MODE_NAMES[n]) return (Mode)n;
    return ORIGINAL;
}
int g_mode = -1;   // -1: F1CE_CAREER_START at the first use; then the career screen's row may change it
bool g_loading_new_career = false;

Mode mode() {
    if (g_mode < 0) g_mode = parse(getenv("F1CE_CAREER_START"));
    return (Mode)g_mode;
}

// Calls guest code at addr (not an OPD) and leaves the caller's registers as they were.
u64 call_code(PPUContext& c, u32 addr, std::initializer_list<u64> args) {
    const PPUContext saved = c;
    int i = 0;
    for (u64 a : args) c.r[3 + i++] = a;
    c.r[2] = kToc;
    call_indirect(c, addr);
    const u64 r = c.r[3];
    c = saved;
    return r;
}

u64 call_vtable(PPUContext& c, u32 obj, u32 slot_off, std::initializer_list<u64> args) {
    if (!obj || !mem::readable(obj, 4)) return 0;
    const u32 vt = ld32(obj);
    if (!vt || !mem::readable(vt + slot_off, 4)) return 0;
    const u32 opd = ld32(vt + slot_off);
    if (!opd || !mem::readable(opd, 8)) return 0;
    const u32 fn  = ld32(opd);
    const u32 toc = ld32(opd + 4);
    const PPUContext saved = c;
    c.r[3] = obj;
    int i = 1;
    for (u64 a : args) c.r[3 + i++] = a;
    c.r[2] = toc;
    call_indirect(c, fn);
    const u64 r = c.r[3];
    c = saved;
    return r;
}

u32 rd_be32(const std::vector<u8>& b, size_t o) {
    return ((u32)b[o] << 24) | ((u32)b[o + 1] << 16) | ((u32)b[o + 2] << 8) | b[o + 3];
}
void wr_be32(std::vector<u8>& b, u32 v) {
    b.push_back((u8)(v >> 24));
    b.push_back((u8)(v >> 16));
    b.push_back((u8)(v >> 8));
    b.push_back((u8)v);
}

// the teams of the trial notices; the map (Dinkumware): head +0 leftmost, node +0 left, +4 parent, +8 right, +0xC key,
// +0x10 notice, +0x15 nil flag
std::vector<u32> trial_teams() {
    std::vector<u32> teams;
    const u32 head = ld32(RECRUITMENT + 8);
    if (!head) return teams;
    for (u32 node = ld32(head); node != head;) {
        const u32 notice = ld32(node + 0x10);
        if (notice && ld32(notice) == TRIAL_VTABLE) teams.push_back(ld32(ld32(notice + 4) + 4));
        u32 next = ld32(node + 8);
        if (!ld8(next + 0x15)) {
            while (!ld8(ld32(next) + 0x15)) next = ld32(next);
        } else {
            for (next = ld32(node + 4); !ld8(next + 0x15) && node == ld32(next + 8); next = ld32(next + 4)) node = next;
        }
        node = next;
    }
    return teams;
}

std::vector<u32> race_teams(u32 first = 0) {
    std::vector<u32> teams;
    const u32 n_teams = extra_cars_teams();
    const u32 begin = ld32(TEAMS + 4), end = ld32(TEAMS + 8);
    for (u32 n = first; begin && begin + 4 * n < end && n < n_teams; n++)
        teams.push_back(ld32(ld32(begin + 4 * n) + 0x24));
    return teams;
}

std::vector<u32> race_drivers() {
    std::vector<u32> drivers;
    const u32 n_drv = extra_cars_count();
    const u32 begin = ld32(DRIVERS + 4), end = ld32(DRIVERS + 8);
    for (u32 n = 0; begin && begin + 4 * n < end && n < n_drv; n++)
        drivers.push_back(ld32(ld32(begin + 4 * n) + 0xD8));
    return drivers;
}

// Reconcile career.bin's Recruitment trial notices, Career Teams map (0xBC-byte entries), and Career Drivers map
// ({u32 hash, u32 n, u64[n]} entries) against the active modern TEAMS and DRIVERS lists.
bool reconcile_career_bin(std::vector<u8>& buf) {
    const std::vector<u32> active_teams = race_teams();
    const std::vector<u32> active_drivers = race_drivers();
    if (active_teams.empty() || active_drivers.empty()) return false;
    const std::unordered_set<u32> active_team_set(active_teams.begin(), active_teams.end());
    const std::unordered_set<u32> active_driver_set(active_drivers.begin(), active_drivers.end());

    // Locate the Career Teams table: u32 nteams (typically 11) followed by nteams x 0xBC records,
    // immediately followed by u32 ndrivers (typically 22) and ndrivers variable-length driver records.
    // Works for both stock 18-round and custom 1..24-round career.bin layouts.
    constexpr size_t kTeamRecSize = 0xBC;
    constexpr u32 kMidlandHash    = 0xDF935701u;
    constexpr u32 kSuperAguriHash = 0x127FE092u;
    constexpr u32 kRenaultHash    = 0xB5B3C26Bu;
    constexpr u32 kFerrariHash    = 0x6DF6A0EEu;

    size_t teams_off = 0, drivers_off = 0, after_drivers_off = 0;
    u32 orig_nteams = 0, orig_ndrivers = 0;

    for (size_t off = 0x100; off + 4 + kTeamRecSize * 4 < buf.size(); off += 1) {
        const u32 nt = rd_be32(buf, off);
        if (nt < 8 || nt > 20) continue;
        const size_t d_off = off + 4 + (size_t)nt * kTeamRecSize;
        if (d_off + 4 >= buf.size()) continue;
        // Verify team hashes are strictly increasing and include at least 2 known stock teams (Renault/Ferrari/Midland)
        u32 prev_h = 0;
        int known = 0;
        bool sorted = true;
        for (u32 i = 0; i < nt; ++i) {
            const u32 h = rd_be32(buf, off + 4 + i * kTeamRecSize);
            if (i > 0 && h <= prev_h) { sorted = false; break; }
            prev_h = h;
            if (h == kRenaultHash || h == kFerrariHash || h == kMidlandHash || h == kSuperAguriHash) known++;
        }
        if (!sorted || known < 2) continue;

        const u32 nd = rd_be32(buf, d_off);
        if (nd < 16 || nd > 40) continue;
        // Validate walking all nd variable-length driver records ({u32 hash, u32 cnt, cnt * 8 B})
        size_t p = d_off + 4;
        u32 prev_dh = 0;
        bool drv_ok = true;
        for (u32 i = 0; i < nd; ++i) {
            if (p + 8 > buf.size()) { drv_ok = false; break; }
            const u32 dh = rd_be32(buf, p);
            const u32 cnt = rd_be32(buf, p + 4);
            if (i > 0 && dh <= prev_dh) { drv_ok = false; break; }
            if (cnt > 64) { drv_ok = false; break; }
            prev_dh = dh;
            p += 8 + (size_t)cnt * 8;
            if (p > buf.size()) { drv_ok = false; break; }
        }
        if (drv_ok) {
            teams_off = off;
            drivers_off = d_off;
            after_drivers_off = p;
            orig_nteams = nt;
            orig_ndrivers = nd;
            break;
        }
    }
    if (!teams_off) {
        LOG_W("career reconcile: could not locate teams/drivers tables in career.bin (%zu bytes)", buf.size());
        return false;
    }

    // Parse existing Career Teams map
    std::map<u32, std::array<u8, kTeamRecSize - 4>> team_map;
    for (u32 i = 0; i < orig_nteams; ++i) {
        const size_t rec = teams_off + 4 + (size_t)i * kTeamRecSize;
        const u32 th = rd_be32(buf, rec);
        std::array<u8, kTeamRecSize - 4> payload{};
        std::memcpy(payload.data(), buf.data() + rec + 4, payload.size());
        team_map[th] = payload;
    }
    // Backmarker template for newly added teams (prefer Midland, then Super Aguri, then first entry)
    std::array<u8, kTeamRecSize - 4> team_tpl{};
    if (auto it = team_map.find(kMidlandHash); it != team_map.end()) team_tpl = it->second;
    else if (auto it2 = team_map.find(kSuperAguriHash); it2 != team_map.end()) team_tpl = it2->second;
    else if (!team_map.empty()) team_tpl = team_map.begin()->second;

    std::map<u32, std::array<u8, kTeamRecSize - 4>> new_teams;
    u32 teams_added = 0, teams_pruned = 0;
    for (const auto& [th, _] : team_map) {
        if (!active_team_set.count(th)) teams_pruned++;
    }
    for (u32 th : active_teams) {
        auto it = team_map.find(th);
        if (it != team_map.end()) {
            new_teams[th] = it->second;
        } else {
            new_teams[th] = team_tpl;
            teams_added++;
        }
    }

    // Parse existing Career Drivers map
    std::map<u32, std::vector<u8>> drv_map;
    {
        size_t p = drivers_off + 4;
        for (u32 i = 0; i < orig_ndrivers; ++i) {
            const u32 dh = rd_be32(buf, p);
            const u32 cnt = rd_be32(buf, p + 4);
            const size_t body_len = 4 + (size_t)cnt * 8;
            drv_map[dh] = std::vector<u8>(buf.begin() + p + 4, buf.begin() + p + 4 + body_len);
            p += 4 + body_len;
        }
    }
    std::map<u32, std::vector<u8>> new_drivers;
    u32 drivers_added = 0, drivers_pruned = 0;
    for (const auto& [dh, _] : drv_map) {
        if (!active_driver_set.count(dh)) drivers_pruned++;
    }
    for (u32 dh : active_drivers) {
        auto it = drv_map.find(dh);
        if (it != drv_map.end()) {
            new_drivers[dh] = it->second;
        } else {
            new_drivers[dh] = {0, 0, 0, 0};  // rookie: 0 prior history records
            drivers_added++;
        }
    }

    // Locate Recruitment Trial Notices block right before teams_off:
    // u32 count followed by count x 16-byte notices {u32 type=0xB, u32 tag=0x57, u32 team_hash, u32 deadline}.
    size_t notices_off = teams_off;
    struct NoticeRec { u32 type, tag, team, deadline; };
    std::vector<NoticeRec> notices;
    for (u32 cnt = 1; cnt <= 12; ++cnt) {
        const size_t cand = teams_off - 4 - (size_t)cnt * 16;
        if (cand >= teams_off || rd_be32(buf, cand) != cnt) continue;
        bool ok = true;
        std::vector<NoticeRec> tmp;
        for (u32 i = 0; i < cnt; ++i) {
            const size_t r = cand + 4 + (size_t)i * 16;
            const u32 ty = rd_be32(buf, r + 0);
            const u32 tg = rd_be32(buf, r + 4);
            const u32 tm = rd_be32(buf, r + 8);
            const u32 dl = rd_be32(buf, r + 12);
            if (ty != 0xBu || tg != 0x57u) { ok = false; break; }
            tmp.push_back({ty, tg, tm, dl});
        }
        if (ok) {
            notices_off = cand;
            notices = std::move(tmp);
            break;
        }
    }

    // Patch any stale team hash immediately before notices_off (initial inbox item at notices_off - 8, e.g. SuperAguri)
    if (notices_off >= 8) {
        const u32 h = rd_be32(buf, notices_off - 8);
        if (team_map.count(h) && !active_team_set.count(h)) {
            const u32 repl = active_teams.back();
            buf[notices_off - 8] = (u8)(repl >> 24);
            buf[notices_off - 7] = (u8)(repl >> 16);
            buf[notices_off - 6] = (u8)(repl >> 8);
            buf[notices_off - 5] = (u8)repl;
            LOG_I("career reconcile: replaced stale inbox team %08x with %08x", h, repl);
        }
    }

    // Reconcile trial notices: drop nonexistent teams, backfill to at least 3 if dropped, and include any newly added team
    std::vector<NoticeRec> new_notices;
    u32 sample_deadline = notices.empty() ? 0x01F58456u : notices[0].deadline;
    std::unordered_set<u32> notice_teams;
    for (const auto& n : notices) {
        if (active_team_set.count(n.team)) {
            new_notices.push_back(n);
            notice_teams.insert(n.team);
        }
    }
    // Add newly added active teams (e.g. Force India on 24-car) as trial offers too
    for (u32 th : active_teams) {
        if (!team_map.count(th) && !notice_teams.count(th)) {
            new_notices.push_back({0xBu, 0x57u, th, sample_deadline});
            notice_teams.insert(th);
        }
    }
    // If pruning dropped us below 3 trial offers (e.g. 20-car removed Super Aguri), add the lowest active team not yet offered
    for (auto it = active_teams.rbegin(); it != active_teams.rend() && new_notices.size() < 3; ++it) {
        if (!notice_teams.count(*it)) {
            new_notices.push_back({0xBu, 0x57u, *it, sample_deadline});
            notice_teams.insert(*it);
        }
    }

    // Assemble patched career.bin
    std::vector<u8> out;
    out.reserve(buf.size() + 512);
    out.insert(out.end(), buf.begin(), buf.begin() + notices_off);
    if (notices_off < teams_off) {
        wr_be32(out, (u32)new_notices.size());
        for (const auto& n : new_notices) {
            wr_be32(out, n.type);
            wr_be32(out, n.tag);
            wr_be32(out, n.team);
            wr_be32(out, n.deadline);
        }
    }
    wr_be32(out, (u32)new_teams.size());
    for (const auto& [th, payload] : new_teams) {
        wr_be32(out, th);
        out.insert(out.end(), payload.begin(), payload.end());
    }
    wr_be32(out, (u32)new_drivers.size());
    for (const auto& [dh, body] : new_drivers) {
        wr_be32(out, dh);
        out.insert(out.end(), body.begin(), body.end());
    }
    out.insert(out.end(), buf.begin() + after_drivers_off, buf.end());

    LOG_I("career reconcile: career.bin %zu -> %zu B (notices %zu->%zu, teams %u->%zu [+%u/-%u], drivers %u->%zu [+%u/-%u])",
          buf.size(), out.size(), notices.size(), new_notices.size(), orig_nteams, new_teams.size(),
          teams_added, teams_pruned, orig_ndrivers, new_drivers.size(), drivers_added, drivers_pruned);
    buf = std::move(out);
    return true;
}

void rewrite_start(PPUContext& c, Mode m) {
    static u32 contract = 0;   // {team hash, seat, start, expiry} (main thread only)
    if (!contract) contract = mem::alloc(16);
    const u32 n_teams = extra_cars_teams();
    std::vector<u32> teams = m == PAY ? trial_teams() : race_teams();
    if (teams.empty() && m == PAY) {
        LOG_W("career start: career.bin has no trial notices, the last three teams offer instead");
        teams = race_teams(n_teams >= 3 ? n_teams - 3 : 0);
    }
    const u32 seat = m == LEGEND ? 1 : 2;
    for (u32 team : teams) {
        st32(contract, team);
        u32 notice;
        if (m == RISING) {
            notice = (u32)call_code(c, kNew, {0xC});
            call_code(c, kTrialNotice, {notice, contract});
        } else {
            st32(contract + 4, seat);
            call_code(c, kContractStart, {contract + 8, RECRUITMENT});
            call_code(c, kContractExpiry, {contract + 12, RECRUITMENT});
            notice = (u32)call_code(c, kNew, {0x1C});
            call_code(c, kOfferNotice, {notice, contract});
        }
        call_code(c, kAddNotice, {RECRUITMENT, notice});
    }
    if (m == RISING)
        LOG_I("career start: rising star, %zu teams offer a trial for seat 2", teams.size());
    else
        LOG_I("career start: %s, %zu teams offer seat %u (contract %08x..%08x)", MODE_NAMES[m], teams.size(), seat,
              ld32(contract + 8), ld32(contract + 12));
}
}  // namespace

// the row "CAREER START" of the career screen (Single Player > Career, kSettingsPatch): F1CE_SET:F1CE_CAREER_START
// (hle_settings.cpp), nullptr = the original; used by the next new career
void career_start_set(const char* v) { g_mode = parse(v); }

bool is_non_stock_roster() {
    if (extra_cars_teams() != 11u) return true;
    static constexpr u32 kStockTeams[11] = {
        0xB5B3C26Bu, 0xA153CA87u, 0x6DF6A0EEu, 0x5074DE83u, 0x72D417DFu, 0x4C953D61u,
        0xFEDAED72u, 0xAA9E11C4u, 0xDF935701u, 0xB6D177B3u, 0x127FE092u,
    };
    const std::vector<u32> cur = race_teams();
    if (cur.size() != 11u) return true;
    const std::unordered_set<u32> s(cur.begin(), cur.end());
    for (u32 h : kStockTeams) {
        if (!s.count(h)) return true;
    }
    return false;
}

// hook at 0x25B24C(career_mgr, stream): reconcile career.bin in memory when loading a new career on non-stock grids
bool career_bin_reconcile_hook(PPUContext& c) {
    static bool inside = false;
    if (inside || !g_loading_new_career || g_online_image || !is_non_stock_roster()) return false;

    const u32 career_mgr = (u32)c.r[3];
    const u32 orig_stream = (u32)c.r[4];
    if (!orig_stream) return false;

    // Measure stream size via GetBytesRemaining (vtable+12, works on both WAD and loose File streams);
    // fall back to Seek(0, SEEK_END) + Seek(0, SEEK_SET) if needed.
    u32 len = (u32)call_vtable(c, orig_stream, 12, {});
    if (len < 1024u || len > 65536u) {
        len = (u32)call_vtable(c, orig_stream, 8, {0, 2});
        call_vtable(c, orig_stream, 8, {0, 0});
    }
    if (len < 1024u || len > 65536u) {
        LOG_W("career reconcile: unexpected career.bin stream size %u, passing through", len);
        return false;
    }

    const u32 tmp_read = (u32)call_code(c, kNew, {len});
    if (!tmp_read) return false;
    call_vtable(c, orig_stream, 0, {tmp_read, len});
    std::vector<u8> raw(len);
    std::memcpy(raw.data(), gmem(tmp_read), len);
    call_code(c, kFree, {tmp_read});

    if (!reconcile_career_bin(raw)) {
        // Rewind original stream and fall back to stock deserializer
        call_vtable(c, orig_stream, 8, {0, 0});
        return false;
    }

    const u32 patched_buf = (u32)call_code(c, kNew, {raw.size()});
    const u32 mem_stream  = (u32)call_code(c, kNewMemStream, {0x24});
    if (!patched_buf || !mem_stream) {
        if (patched_buf) call_code(c, kFree, {patched_buf});
        if (mem_stream)  call_code(c, kFree, {mem_stream});
        call_vtable(c, orig_stream, 8, {0, 0});
        return false;
    }
    std::memcpy(gmem(patched_buf), raw.data(), raw.size());
    call_code(c, kMemStreamInit, {mem_stream, patched_buf, raw.size(), 0});

    inside = true;
    call_code(c, kDeserCareer, {career_mgr, mem_stream});
    inside = false;

    call_vtable(c, mem_stream, 24, {});  // virtual destructor
    call_code(c, kFree, {patched_buf});
    return true;
}

// hook at 0x25B6DC(career, path): a new career's state from career.bin (reconciled for non-stock grids, then start rewritten)
bool career_start_hook(PPUContext& c) {
    static bool inside = false;
    const Mode m = mode();
    const bool need_reconcile = !g_online_image && is_non_stock_roster();
    if (inside || (m == ORIGINAL && !need_reconcile)) return false;
    inside = true;
    g_loading_new_career = true;
    call_code(c, kLoadCareer, {c.r[3], c.r[4]});
    g_loading_new_career = false;
    inside = false;
    if (m != ORIGINAL) rewrite_start(c, m);
    return true;
}

// hook at 0x2AC0B4(team, seat): the offer of a passed trial (0x2AC2B8)
bool career_trial_offer_hook(PPUContext& c) {
    if (mode() == RISING && ld32(CALENDAR) == 1 && (u32)c.r[4] != 2) {
        LOG_I("career start: trial passed, the offer of seat %u is for seat 2", (u32)c.r[4]);
        c.r[4] = 2;
    }
    return false;
}
