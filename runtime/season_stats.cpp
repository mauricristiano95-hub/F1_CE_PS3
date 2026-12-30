// Dynamic HLE CSeasonStats shadow engine for non-stock grid sizes (20 / 24 / up to 26 cars,
// 10..13 teams, up to 24 rounds) shared by World Championship Mode and Career Mode.
//
// Stock 22-car / 11-team packs (extra_cars_teams() == 11) pass straight through to the
// original guest CSeasonStats implementation at 0x101108E8 (0x209C bytes), keeping stock
// saves and behavior 100% untouched.
//
// For non-stock grids (20-car / 10-team, 24-car / 12-team, etc.), all 32 externally called
// CSeasonStats methods (0x1C90B4..0x1CD2A4) are serviced from this shadow state while the
// 5 guest header fields at obj+0..+16 (initialized, in_round, rounds_completed, num_drivers,
// num_teams) are mirrored into guest RAM so direct UI readers (sub_003B8888 Drivers Points
// Table, sub_0038AD34 Constructors Points Table) paginate cleanly without memory corruption.
#include <algorithm>
#include <array>
#include <cstring>
#include <unordered_map>
#include <vector>

#include "extra_cars.h"
#include "kernel.h"

__attribute__((weak)) void sub_001BFC14(PPUContext& __restrict c);

namespace {

constexpr u32 kSentinelHash = 0x08DCFDB3u;
constexpr u32 kMaxCars      = 26u;
constexpr u32 kMaxRounds    = 24u;
constexpr u32 kSerMagic     = 0x46315353u;  // "F1SS"
constexpr u32 kSerVersion   = 1u;

bool active() {
    if (g_online_image) return false;
    return extra_cars_teams() != 11u;
}

struct RoundEntry {
    u32 driver_hash = kSentinelHash;
    u32 team_hash   = kSentinelHash;
    u8  grid_pos    = 0;
    u8  race_pos    = 0xFF;
    u32 time_hi     = 0;
    u32 time_lo     = 0;
};

struct RoundData {
    float fl_time   = 0.0f;
    u32   fl_driver = kSentinelHash;
    std::vector<RoundEntry> entries;
};

struct DriverStats {
    u32 hash       = kSentinelHash;
    u8  init_order = 0;
    u16 points     = 0;
    u8  rank       = 0xFF;
    u8  prev_rank  = 0xFF;
    std::array<u8, kMaxCars> finish_hist{};
};

struct TeamStats {
    u32 hash       = kSentinelHash;
    u8  init_order = 0;
    u16 points     = 0;
    u8  rank       = 0xFF;
    u8  prev_rank  = 0xFF;
    std::array<u8, kMaxCars> finish_hist{};
};

struct ShadowSeason {
    u32 initialized      = 0;
    u32 in_round         = 0;
    u32 rounds_completed = 0;
    std::vector<u32> driver_hashes;  // registered entrants (mirrors +12 num_drivers)
    std::vector<u32> team_hashes;    // registered teams    (mirrors +16 num_teams)
    std::unordered_map<u32, DriverStats> drivers;
    std::unordered_map<u32, TeamStats>   teams;
    std::array<RoundData, kMaxRounds>    rounds;

    void reset() {
        initialized      = 0;
        in_round         = 0;
        rounds_completed = 0;
        driver_hashes.clear();
        team_hashes.clear();
        drivers.clear();
        teams.clear();
        for (auto& r : rounds) {
            r.fl_time   = 0.0f;
            r.fl_driver = kSentinelHash;
            r.entries.clear();
        }
    }

    void sync_guest_header(u32 obj) const {
        if (!obj || !mem::readable(obj, 20)) return;
        st32(obj + 0,  initialized);
        st32(obj + 4,  in_round);
        st32(obj + 8,  rounds_completed);
        st32(obj + 12, (u32)driver_hashes.size());
        st32(obj + 16, (u32)team_hashes.size());
    }

    DriverStats& ensure_driver(u32 h) {
        auto it = drivers.find(h);
        if (it != drivers.end()) return it->second;
        DriverStats d{};
        d.hash       = h;
        d.init_order = (u8)std::min<size_t>(drivers.size(), 255);
        d.rank       = d.init_order;
        d.prev_rank  = d.init_order;
        return drivers.emplace(h, d).first->second;
    }

    TeamStats& ensure_team(u32 h) {
        auto it = teams.find(h);
        if (it != teams.end()) return it->second;
        TeamStats t{};
        t.hash       = h;
        t.init_order = (u8)std::min<size_t>(teams.size(), 255);
        t.rank       = t.init_order;
        t.prev_rank  = t.init_order;
        return teams.emplace(h, t).first->second;
    }

    int find_round_entry(u32 round, u32 driver_hash) const {
        if (round >= kMaxRounds) return -1;
        const auto& ents = rounds[round].entries;
        for (size_t i = 0; i < ents.size(); ++i) {
            if (ents[i].driver_hash == driver_hash) return (int)i;
        }
        return -1;
    }

    void recalculate_driver_rankings(bool save_prev) {
        if (save_prev) {
            for (u32 h : driver_hashes) {
                auto& d = ensure_driver(h);
                d.prev_rank = d.rank;
            }
        }
        std::vector<u32> order = driver_hashes;
        const u32 rc = rounds_completed;
        std::stable_sort(order.begin(), order.end(), [&](u32 ha, u32 hb) {
            const auto& a = ensure_driver(ha);
            const auto& b = ensure_driver(hb);
            if (a.points != b.points) return a.points > b.points;
            for (u32 p = 0; p < kMaxCars; ++p) {
                if (a.finish_hist[p] != b.finish_hist[p]) return a.finish_hist[p] > b.finish_hist[p];
            }
            if (rc == 0) {
                return a.init_order < b.init_order;
            }
            // Match sub_001CCAD0: participant in round 0 beats non-participant, earlier entry index wins
            const int ia = find_round_entry(0, ha);
            const int ib = find_round_entry(0, hb);
            if ((ia >= 0) != (ib >= 0)) return ia >= 0;
            if (ia >= 0 && ib >= 0 && ia != ib) return ia < ib;
            return a.init_order < b.init_order;
        });
        for (auto& kv : drivers) kv.second.rank = (u8)order.size();
        for (size_t i = 0; i < order.size(); ++i) {
            ensure_driver(order[i]).rank = (u8)i;
        }
    }

    void recalculate_team_rankings(bool save_prev) {
        if (save_prev) {
            for (u32 h : team_hashes) {
                auto& t = ensure_team(h);
                t.prev_rank = t.rank;
            }
        }
        std::vector<u32> order = team_hashes;
        std::stable_sort(order.begin(), order.end(), [&](u32 ha, u32 hb) {
            const auto& a = ensure_team(ha);
            const auto& b = ensure_team(hb);
            if (a.points != b.points) return a.points > b.points;
            for (u32 p = 0; p < kMaxCars; ++p) {
                if (a.finish_hist[p] != b.finish_hist[p]) return a.finish_hist[p] > b.finish_hist[p];
            }
            return a.init_order < b.init_order;
        });
        for (auto& kv : teams) kv.second.rank = (u8)order.size();
        for (size_t i = 0; i < order.size(); ++i) {
            ensure_team(order[i]).rank = (u8)i;
        }
    }
};

ShadowSeason& get_season(u32 obj) {
    static std::unordered_map<u32, ShadowSeason> map;
    return map[obj];
}

u32 points_for_pos(PPUContext& c, u32 pos) {
    if (!sub_001BFC14) {
        static const u32 kStock[8] = {10, 8, 6, 5, 4, 3, 2, 1};
        return pos < 8u ? kStock[pos] : 0u;
    }
    PPUContext sub = c;
    sub.r[3] = pos;
    sub_001BFC14(sub);
    return (u32)sub.r[3];
}

bool stream_vcall0(PPUContext& c, u32 stream, u32 buf_ea, u32 len) {
    if (!stream || !mem::readable(stream, 4)) return false;
    const u32 vt = ld32(stream);
    if (!vt || !mem::readable(vt, 4)) return false;
    const u32 opd = ld32(vt);
    if (!opd || !mem::readable(opd, 8)) return false;
    const u32 fn  = ld32(opd);
    const u32 toc = ld32(opd + 4);
    PPUContext sub = c;
    sub.r[3] = stream;
    sub.r[4] = buf_ea;
    sub.r[5] = len;
    sub.r[2] = toc;
    call_indirect(sub, fn);
    return true;
}

u32 io_scratch(u32 need) {
    static u32 ea  = 0;
    static u32 cap = 0;
    if (need > cap) {
        cap = std::max(need, 16384u);
        ea  = mem::alloc(cap);
    }
    return ea;
}

void push_u8(std::vector<u8>& v, u8 x) { v.push_back(x); }
void push_u16(std::vector<u8>& v, u16 x) { v.push_back((u8)(x >> 8)); v.push_back((u8)x); }
void push_u32(std::vector<u8>& v, u32 x) {
    v.push_back((u8)(x >> 24)); v.push_back((u8)(x >> 16));
    v.push_back((u8)(x >> 8));  v.push_back((u8)x);
}

bool pop_u8(const std::vector<u8>& v, size_t& o, u8& x) {
    if (o + 1 > v.size()) return false;
    x = v[o++]; return true;
}
bool pop_u16(const std::vector<u8>& v, size_t& o, u16& x) {
    if (o + 2 > v.size()) return false;
    x = (u16)((u16)v[o] << 8 | v[o + 1]); o += 2; return true;
}
bool pop_u32(const std::vector<u8>& v, size_t& o, u32& x) {
    if (o + 4 > v.size()) return false;
    x = ((u32)v[o] << 24) | ((u32)v[o + 1] << 16) | ((u32)v[o + 2] << 8) | v[o + 3];
    o += 4; return true;
}

}  // namespace

// 0x1C90B4: GetGridDriverCount(this) -> extra_cars_count()
bool season_get_max_drivers_hook(PPUContext& c) {
    if (!active()) return false;
    c.r[3] = extra_cars_count();
    return true;
}

// 0x1C90BC: SetRoundInProgress(this)
bool season_set_in_round_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 obj = (u32)c.r[3];
    auto& s = get_season(obj);
    s.in_round = 1;
    s.sync_guest_header(obj);
    return true;
}

// 0x1C90D4: GetGridTeamCount(this) -> extra_cars_teams()
bool season_get_max_teams_hook(PPUContext& c) {
    if (!active()) return false;
    c.r[3] = extra_cars_teams();
    return true;
}

// 0x1C90DC: GetRoundsCompleted(this)
bool season_get_rounds_hook(PPUContext& c) {
    if (!active()) return false;
    c.r[3] = get_season((u32)c.r[3]).rounds_completed;
    return true;
}

// 0x1C90E4: IsCurrentRound(this, round)
bool season_is_round_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    s32 r = (s32)s.rounds_completed;
    if (s.in_round == 0) r -= 1;
    c.r[3] = (r == (s32)c.r[4]) ? 1u : 0u;
    return true;
}

// 0x1C91DC: HasDriver(this, &hash)
bool season_has_driver_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    const bool found = std::find(s.driver_hashes.begin(), s.driver_hashes.end(), h) != s.driver_hashes.end();
    c.r[3] = found ? 1u : 0u;
    return true;
}

// 0x1C9294: DidDriverEnterRound(this, round, &hash)
bool season_driver_in_round_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 round = (u32)c.r[4];
    const u32 h = ld32((u32)c.r[5]);
    c.r[3] = (s.find_round_entry(round, h) >= 0) ? 1u : 0u;
    return true;
}

// 0x1C946C: SetRoundFastestLap(this, &{float time, u32 driver_hash})
bool season_set_fl_hook(PPUContext& c) {
    if (!active()) return false;
    auto& s = get_season((u32)c.r[3]);
    const u32 fl_ea = (u32)c.r[4];
    if (s.rounds_completed < kMaxRounds && fl_ea) {
        s.rounds[s.rounds_completed].fl_time   = ldf32(fl_ea);
        s.rounds[s.rounds_completed].fl_driver = ld32(fl_ea + 4);
    }
    return true;
}

// 0x1C94A4: Reset(this)
bool season_reset_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 obj = (u32)c.r[3];
    auto& s = get_season(obj);
    s.reset();
    s.sync_guest_header(obj);
    return true;
}

// 0x1C9668: GetRoundWinnerDriver(out_hash_ptr, this, round)
bool season_round_winner_drv_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 out_ea = (u32)c.r[3];
    const auto& s = get_season((u32)c.r[4]);
    const u32 round = (u32)c.r[5];
    u32 h = kSentinelHash;
    if (round < kMaxRounds) {
        for (const auto& e : s.rounds[round].entries) {
            if (e.race_pos == 0) { h = e.driver_hash; break; }
        }
    }
    st32(out_ea, h);
    return true;
}

// 0x1C9758: GetRoundDriverAtPos(out_hash_ptr, this, round, pos)
bool season_round_drv_at_pos_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 out_ea = (u32)c.r[3];
    const auto& s = get_season((u32)c.r[4]);
    const u32 round = (u32)c.r[5];
    const u32 pos   = (u32)c.r[6];
    u32 h = kSentinelHash;
    if (round < kMaxRounds) {
        for (const auto& e : s.rounds[round].entries) {
            if (e.race_pos == pos) { h = e.driver_hash; break; }
        }
    }
    st32(out_ea, h);
    return true;
}

// 0x1C9850: Serialize(this, stream)
bool season_serialize_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 stream = (u32)c.r[4];

    std::vector<u8> payload;
    payload.reserve(2048);
    push_u32(payload, s.initialized);
    push_u32(payload, s.in_round);
    push_u32(payload, s.rounds_completed);
    push_u32(payload, (u32)s.driver_hashes.size());
    for (u32 h : s.driver_hashes) push_u32(payload, h);
    push_u32(payload, (u32)s.team_hashes.size());
    for (u32 h : s.team_hashes) push_u32(payload, h);

    push_u32(payload, (u32)s.drivers.size());
    for (const auto& [h, d] : s.drivers) {
        push_u32(payload, d.hash);
        push_u8(payload, d.init_order);
        push_u16(payload, d.points);
        push_u8(payload, d.rank);
        push_u8(payload, d.prev_rank);
        for (u32 p = 0; p < kMaxCars; ++p) push_u8(payload, d.finish_hist[p]);
    }
    push_u32(payload, (u32)s.teams.size());
    for (const auto& [h, t] : s.teams) {
        push_u32(payload, t.hash);
        push_u8(payload, t.init_order);
        push_u16(payload, t.points);
        push_u8(payload, t.rank);
        push_u8(payload, t.prev_rank);
        for (u32 p = 0; p < kMaxCars; ++p) push_u8(payload, t.finish_hist[p]);
    }
    const u32 n_rounds = std::min<u32>(s.rounds_completed + (s.in_round ? 1u : 0u), kMaxRounds);
    push_u32(payload, n_rounds);
    for (u32 r = 0; r < n_rounds; ++r) {
        u32 fl_bits = 0;
        std::memcpy(&fl_bits, &s.rounds[r].fl_time, 4);
        push_u32(payload, fl_bits);
        push_u32(payload, s.rounds[r].fl_driver);
        push_u32(payload, (u32)s.rounds[r].entries.size());
        for (const auto& e : s.rounds[r].entries) {
            push_u32(payload, e.driver_hash);
            push_u32(payload, e.team_hash);
            push_u8(payload, e.grid_pos);
            push_u8(payload, e.race_pos);
            push_u32(payload, e.time_hi);
            push_u32(payload, e.time_lo);
        }
    }

    std::vector<u8> packet;
    packet.reserve(12 + payload.size());
    push_u32(packet, kSerMagic);
    push_u32(packet, kSerVersion);
    push_u32(packet, (u32)payload.size());
    packet.insert(packet.end(), payload.begin(), payload.end());

    const u32 buf = io_scratch((u32)packet.size());
    std::memcpy(gmem(buf), packet.data(), packet.size());
    stream_vcall0(c, stream, buf, (u32)packet.size());
    LOG_I("season_stats: serialized %zu bytes (drivers=%zu teams=%zu rounds=%u)",
          packet.size(), s.driver_hashes.size(), s.team_hashes.size(), s.rounds_completed);
    return true;
}

// 0x1C9E2C: Deserialize(this, stream)
bool season_deserialize_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 obj    = (u32)c.r[3];
    const u32 stream = (u32)c.r[4];
    auto& s = get_season(obj);
    s.reset();

    const u32 hdr_ea = io_scratch(12);
    if (!stream_vcall0(c, stream, hdr_ea, 12)) {
        s.sync_guest_header(obj);
        return true;
    }
    const u32 magic = ld32(hdr_ea + 0);
    const u32 ver   = ld32(hdr_ea + 4);
    const u32 plen  = ld32(hdr_ea + 8);
    if (magic != kSerMagic || ver != kSerVersion || plen == 0 || plen > 20000u) {
        LOG_W("season_stats: unrecognized serialized header (magic=%08x ver=%u len=%u), resetting",
              magic, ver, plen);
        s.sync_guest_header(obj);
        return true;
    }
    const u32 buf_ea = io_scratch(plen);
    if (!stream_vcall0(c, stream, buf_ea, plen)) {
        s.sync_guest_header(obj);
        return true;
    }
    std::vector<u8> payload(plen);
    std::memcpy(payload.data(), gmem(buf_ea), plen);
    size_t o = 0;
    u32 nd = 0, nt = 0, n_drv_map = 0, n_tm_map = 0, n_rounds = 0;
    bool ok = pop_u32(payload, o, s.initialized) &&
              pop_u32(payload, o, s.in_round) &&
              pop_u32(payload, o, s.rounds_completed) &&
              pop_u32(payload, o, nd) && nd <= 64u;
    for (u32 i = 0; ok && i < nd; ++i) {
        u32 h = 0; ok = pop_u32(payload, o, h);
        if (ok) s.driver_hashes.push_back(h);
    }
    ok = ok && pop_u32(payload, o, nt) && nt <= 32u;
    for (u32 i = 0; ok && i < nt; ++i) {
        u32 h = 0; ok = pop_u32(payload, o, h);
        if (ok) s.team_hashes.push_back(h);
    }
    ok = ok && pop_u32(payload, o, n_drv_map) && n_drv_map <= 64u;
    for (u32 i = 0; ok && i < n_drv_map; ++i) {
        DriverStats d{};
        ok = pop_u32(payload, o, d.hash) && pop_u8(payload, o, d.init_order) &&
             pop_u16(payload, o, d.points) && pop_u8(payload, o, d.rank) && pop_u8(payload, o, d.prev_rank);
        for (u32 p = 0; ok && p < kMaxCars; ++p) ok = pop_u8(payload, o, d.finish_hist[p]);
        if (ok) s.drivers[d.hash] = d;
    }
    ok = ok && pop_u32(payload, o, n_tm_map) && n_tm_map <= 32u;
    for (u32 i = 0; ok && i < n_tm_map; ++i) {
        TeamStats t{};
        ok = pop_u32(payload, o, t.hash) && pop_u8(payload, o, t.init_order) &&
             pop_u16(payload, o, t.points) && pop_u8(payload, o, t.rank) && pop_u8(payload, o, t.prev_rank);
        for (u32 p = 0; ok && p < kMaxCars; ++p) ok = pop_u8(payload, o, t.finish_hist[p]);
        if (ok) s.teams[t.hash] = t;
    }
    ok = ok && pop_u32(payload, o, n_rounds) && n_rounds <= kMaxRounds;
    for (u32 r = 0; ok && r < n_rounds; ++r) {
        u32 fl_bits = 0, ne = 0;
        ok = pop_u32(payload, o, fl_bits) && pop_u32(payload, o, s.rounds[r].fl_driver) &&
             pop_u32(payload, o, ne) && ne <= kMaxCars;
        if (ok) std::memcpy(&s.rounds[r].fl_time, &fl_bits, 4);
        for (u32 j = 0; ok && j < ne; ++j) {
            RoundEntry e{};
            ok = pop_u32(payload, o, e.driver_hash) && pop_u32(payload, o, e.team_hash) &&
                 pop_u8(payload, o, e.grid_pos) && pop_u8(payload, o, e.race_pos) &&
                 pop_u32(payload, o, e.time_hi) && pop_u32(payload, o, e.time_lo);
            if (ok) s.rounds[r].entries.push_back(e);
        }
    }
    if (!ok) {
        LOG_W("season_stats: truncated serialized payload (%u bytes), resetting", plen);
        s.reset();
    } else {
        LOG_I("season_stats: deserialized %u bytes (drivers=%zu teams=%zu rounds=%u)",
              plen, s.driver_hashes.size(), s.team_hashes.size(), s.rounds_completed);
    }
    s.sync_guest_header(obj);
    return true;
}

// 0x1CA408: GetRoundWinnerTeam(out_hash_ptr, this, round)
bool season_round_winner_team_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 out_ea = (u32)c.r[3];
    const auto& s = get_season((u32)c.r[4]);
    const u32 round = (u32)c.r[5];
    u32 h = kSentinelHash;
    if (round < kMaxRounds) {
        for (const auto& e : s.rounds[round].entries) {
            if (e.race_pos == 0) { h = e.team_hash; break; }
        }
    }
    st32(out_ea, h);
    return true;
}

// 0x1CA4C8: GetTeamByRank(out_hash_ptr, this, rank)
bool season_team_by_rank_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 out_ea = (u32)c.r[3];
    const auto& s = get_season((u32)c.r[4]);
    const u32 rank = (u32)c.r[5];
    u32 h = kSentinelHash;
    for (const auto& [th, t] : s.teams) {
        if (t.rank == rank) { h = th; break; }
    }
    st32(out_ea, h);
    return true;
}

// 0x1CA528: GetDriverByRank(out_hash_ptr, this, rank)
bool season_driver_by_rank_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 out_ea = (u32)c.r[3];
    const auto& s = get_season((u32)c.r[4]);
    const u32 rank = (u32)c.r[5];
    u32 h = kSentinelHash;
    for (const auto& [dh, d] : s.drivers) {
        if (d.rank == rank) { h = dh; break; }
    }
    st32(out_ea, h);
    return true;
}

bool standings_driver_points_hook(PPUContext& c);
bool standings_team_points_hook(PPUContext& c);
bool season_stats_active() { return active(); }

// 0x1CA5E0: GetTeamPoints(this, &team_hash)
bool season_team_points_hook(PPUContext& c) {
    if (!active()) return standings_team_points_hook(c);
    const auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    auto it = s.teams.find(h);
    c.r[3] = (it != s.teams.end()) ? it->second.points : 0u;
    return true;
}

// 0x1CA65C: GetTeamRank(this, &team_hash)
bool season_team_rank_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    auto it = s.teams.find(h);
    c.r[3] = (it != s.teams.end()) ? it->second.rank : (extra_cars_teams() - 1u);
    return true;
}

// 0x1CA6D0: GetTeamPrevRank(this, &team_hash)
bool season_team_prev_rank_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    auto it = s.teams.find(h);
    c.r[3] = (it != s.teams.end()) ? it->second.prev_rank : (extra_cars_teams() - 1u);
    return true;
}

// 0x1CA908: SetGridPos(this, &driver_hash, pos)
bool season_set_grid_pos_hook(PPUContext& c) {
    if (!active()) return false;
    auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    const u8 pos = (u8)c.r[5];
    const u32 r = s.rounds_completed;
    if (r < kMaxRounds) {
        const int idx = s.find_round_entry(r, h);
        if (idx >= 0) s.rounds[r].entries[idx].grid_pos = pos;
    }
    return true;
}

// 0x1CAAC8: GetGridPos(this, round, &driver_hash)
bool season_get_grid_pos_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 round = (u32)c.r[4];
    const u32 h = ld32((u32)c.r[5]);
    const int idx = s.find_round_entry(round, h);
    c.r[3] = (idx >= 0) ? s.rounds[round].entries[idx].grid_pos : 0u;
    return true;
}

// 0x1CAB74: GetRacePos(this, round, &driver_hash)
bool season_get_race_pos_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 round = (u32)c.r[4];
    const u32 h = ld32((u32)c.r[5]);
    const int idx = s.find_round_entry(round, h);
    const u32 max_pos = extra_cars_count() > 0 ? extra_cars_count() - 1u : 0u;
    u32 pos = (idx >= 0) ? s.rounds[round].entries[idx].race_pos : max_pos;
    if (pos > max_pos) pos = max_pos;
    c.r[3] = pos;
    return true;
}

// 0x1CAC20: GetRoundDriverPoints(this, round, &driver_hash)
bool season_round_drv_pts_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 round = (u32)c.r[4];
    const u32 h = ld32((u32)c.r[5]);
    const int idx = s.find_round_entry(round, h);
    const u32 pos = (idx >= 0) ? s.rounds[round].entries[idx].race_pos : 0xFFu;
    c.r[3] = (idx >= 0) ? points_for_pos(c, pos) : 0u;
    return true;
}

// 0x1CB088: GetRoundTeamPoints(this, round, &team_hash)
bool season_round_team_pts_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 round = (u32)c.r[4];
    const u32 th = ld32((u32)c.r[5]);
    u32 total = 0;
    if (round < kMaxRounds) {
        for (const auto& e : s.rounds[round].entries) {
            if (e.team_hash == th) total += points_for_pos(c, e.race_pos);
        }
    }
    c.r[3] = total;
    return true;
}

// 0x1CB9D8: GetRoundTeamByRank(out_hash_ptr, this, round, rank) -> returns out_hash_ptr
bool season_round_team_by_rank_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 out_ea = (u32)c.r[3];
    const auto& s = get_season((u32)c.r[4]);
    const u32 round = (u32)c.r[5];
    const u32 rank  = (u32)c.r[6];

    struct Row { u32 hash; u32 pts; };
    std::vector<Row> rows;
    rows.reserve(s.team_hashes.size());
    for (u32 th : s.team_hashes) {
        u32 pts = 0;
        if (round < kMaxRounds) {
            for (const auto& e : s.rounds[round].entries) {
                if (e.team_hash == th) pts += points_for_pos(c, e.race_pos);
            }
        }
        rows.push_back({th, pts});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
        return a.pts > b.pts;
    });
    const u32 h = (rank < rows.size()) ? rows[rank].hash : kSentinelHash;
    st32(out_ea, h);
    c.r[3] = out_ea;
    return true;
}

// 0x1CC14C: Init(this, drivers_vec, teams_vec)
// vec layout: +0 data ptr, +4 cap, +8 count, +12 stride (4 bytes per hash)
bool season_init_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 obj = (u32)c.r[3];
    const u32 drv_vec = (u32)c.r[4];
    const u32 tm_vec  = (u32)c.r[5];
    auto& s = get_season(obj);
    s.reset();

    if (drv_vec && mem::readable(drv_vec, 16)) {
        const u32 data   = ld32(drv_vec + 0);
        const u32 count  = ld32(drv_vec + 8);
        const u32 stride = ld32(drv_vec + 12);
        for (u32 i = 0; i < count && i < 64u; ++i) {
            const u32 h = ld32(data + i * stride);
            auto& d = s.ensure_driver(h);
            d.init_order = (u8)i;
            d.rank       = (u8)i;
            d.prev_rank  = (u8)i;
        }
    }
    if (tm_vec && mem::readable(tm_vec, 16)) {
        const u32 data   = ld32(tm_vec + 0);
        const u32 count  = ld32(tm_vec + 8);
        const u32 stride = ld32(tm_vec + 12);
        for (u32 i = 0; i < count && i < 32u; ++i) {
            const u32 h = ld32(data + i * stride);
            auto& t = s.ensure_team(h);
            t.init_order = (u8)i;
            t.rank       = (u8)i;
            t.prev_rank  = (u8)i;
        }
    }
    s.initialized = 1;
    s.sync_guest_header(obj);
    LOG_I("season_stats: Init(obj=%08x, drv_init=%zu, tm_init=%zu)", obj, s.drivers.size(), s.teams.size());
    return true;
}

static void record_one_result(PPUContext& c, ShadowSeason& s, u32 dh, u32 pos, u32 time_hi, u32 time_lo) {
    const u32 r = s.rounds_completed;
    if (r >= kMaxRounds) return;
    const int idx = s.find_round_entry(r, dh);
    u32 th = kSentinelHash;
    if (idx >= 0) {
        auto& e = s.rounds[r].entries[idx];
        th         = e.team_hash;
        e.race_pos = (u8)pos;
        e.time_hi  = time_hi;
        e.time_lo  = time_lo;
    }
    auto& d = s.ensure_driver(dh);
    if (pos < kMaxCars) d.finish_hist[pos]++;
    const u32 pts = points_for_pos(c, pos);
    if (pts > 0) d.points = (u16)(d.points + pts);

    if (th != kSentinelHash) {
        auto& t = s.ensure_team(th);
        if (pos < kMaxCars) t.finish_hist[pos]++;
        if (pts > 0) t.points = (u16)(t.points + pts);
    }
}

// 0x1CC4D8: RecordRaceResult(this, &driver_hash, finish_pos, &race_time_pair)
bool season_record_result_hook(PPUContext& c) {
    if (!active()) return false;
    auto& s = get_season((u32)c.r[3]);
    const u32 dh    = ld32((u32)c.r[4]);
    const u32 pos   = (u32)c.r[5];
    const u32 tm_ea = (u32)c.r[6];
    u32 time_hi = 0, time_lo = 0;
    if (tm_ea && mem::readable(tm_ea, 8)) {
        time_hi = ld32(tm_ea + 0);
        time_lo = ld32(tm_ea + 4);
    }
    record_one_result(c, s, dh, pos, time_hi, time_lo);
    return true;
}

// 0x1CC818: GetDriverPoints(this, &driver_hash)
bool season_driver_points_hook(PPUContext& c) {
    if (!active()) return standings_driver_points_hook(c);
    const auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    auto it = s.drivers.find(h);
    c.r[3] = (it != s.drivers.end()) ? it->second.points : 0u;
    return true;
}

// 0x1CC8C0: GetDriverRank(this, &driver_hash)
bool season_driver_rank_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    auto it = s.drivers.find(h);
    c.r[3] = (it != s.drivers.end()) ? it->second.rank : extra_cars_count();
    return true;
}

// 0x1CC968: GetDriverPrevRank(this, &driver_hash)
bool season_driver_prev_rank_hook(PPUContext& c) {
    if (!active()) return false;
    const auto& s = get_season((u32)c.r[3]);
    const u32 h = ld32((u32)c.r[4]);
    auto it = s.drivers.find(h);
    c.r[3] = (it != s.drivers.end()) ? it->second.prev_rank : extra_cars_count();
    return true;
}

// 0x1CD250: FinishRound(this)
bool season_finish_round_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 obj = (u32)c.r[3];
    auto& s = get_season(obj);
    const u32 r = s.rounds_completed;

    // The 3 RaceResult->CSeasonStats callers only iterate the 22 inline rows of the 0x430-byte packet;
    // flush any extra P23..P26 rows stored in extra_cars's ClassificationTail before closing the round.
    u32 packet = 0;
    if (c.lr == 0x603D20u)      packet = (u32)c.r[25];
    else if (c.lr == 0x6066D0u) packet = (u32)c.r[30];
    else if (c.lr == 0x606D2Cu) packet = (u32)c.r[28];

    u32 tail_rows = 0, tail_data = 0;
    if (packet && extra_cars_result_tail(packet, tail_rows, tail_data)) {
        const u16 winner_laps = ld16(packet + 4 + 46);
        for (u32 i = 0; i < tail_rows; ++i) {
            const u32 row    = tail_data + i * 48u;
            const u32 dh     = ld32(row + 12);
            const u32 status = ld32(row + 24);
            const u16 laps   = ld16(row + 46);
            if (!dh || dh == kSentinelHash) continue;
            u32 time_hi = 0, time_lo = 0;
            if (status == 0u) {
                if (laps == winner_laps) { time_hi = 0u; time_lo = ld32(row + 32); }
                else                     { time_hi = 1u; time_lo = laps; }
            } else if (status == 1u) {
                time_hi = 2u; time_lo = laps;
            } else if (status == 2u) {
                time_hi = 3u; time_lo = laps;
            }
            record_one_result(c, s, dh, 22u + i, time_hi, time_lo);
        }
        LOG_I("season_stats: flushed %u tail race result rows (P23..P%u) from packet %08x",
              tail_rows, 22u + tail_rows, packet);
    }

    // Ensure every round entrant has a distinct valid finish position in [0, entries.size()-1]
    // so sub_001C15B0's reverse-order grid builder for Round N+1 can never leave an empty slot.
    if (r < kMaxRounds && !s.rounds[r].entries.empty()) {
        auto& ents = s.rounds[r].entries;
        std::array<bool, kMaxCars> used{};
        for (const auto& e : ents) {
            if (e.race_pos < ents.size()) used[e.race_pos] = true;
        }
        u32 next_pos = 0;
        for (auto& e : ents) {
            if (e.race_pos >= ents.size()) {
                while (next_pos < ents.size() && used[next_pos]) ++next_pos;
                if (next_pos < ents.size()) {
                    e.race_pos = (u8)next_pos;
                    used[next_pos] = true;
                    auto& d = s.ensure_driver(e.driver_hash);
                    if (next_pos < kMaxCars) d.finish_hist[next_pos]++;
                    if (e.team_hash != kSentinelHash) {
                        auto& t = s.ensure_team(e.team_hash);
                        if (next_pos < kMaxCars) t.finish_hist[next_pos]++;
                    }
                }
            }
        }
    }

    s.in_round = 0;
    s.rounds_completed++;
    s.recalculate_driver_rankings(/*save_prev=*/true);
    s.recalculate_team_rankings(/*save_prev=*/true);
    s.sync_guest_header(obj);
    LOG_I("season_stats: FinishRound -> rounds_completed=%u (drivers=%zu teams=%zu)",
          s.rounds_completed, s.driver_hashes.size(), s.team_hashes.size());
    return true;
}

// 0x1CD2A4: StartRound(this, entrants_vec)
// entrants_vec: +0 data ptr, +4 cap, +8 count, +12 stride (8 bytes: {u32 driver_hash, u32 team_hash})
bool season_start_round_hook(PPUContext& c) {
    if (!active()) return false;
    const u32 obj     = (u32)c.r[3];
    const u32 ent_vec = (u32)c.r[4];
    auto& s = get_season(obj);
    const u32 r = s.rounds_completed;

    if (ent_vec && mem::readable(ent_vec, 16) && r < kMaxRounds) {
        const u32 data   = ld32(ent_vec + 0);
        const u32 count  = ld32(ent_vec + 8);
        const u32 stride = ld32(ent_vec + 12);
        auto& ents = s.rounds[r].entries;
        ents.clear();
        ents.reserve(count);
        for (u32 i = 0; i < count && i < kMaxCars; ++i) {
            const u32 dh = ld32(data + i * stride + 0);
            const u32 th = ld32(data + i * stride + 4);
            RoundEntry e{};
            e.driver_hash = dh;
            e.team_hash   = th;
            ents.push_back(e);

            s.ensure_driver(dh);
            if (std::find(s.driver_hashes.begin(), s.driver_hashes.end(), dh) == s.driver_hashes.end()) {
                s.driver_hashes.push_back(dh);
            }
            s.ensure_team(th);
            if (std::find(s.team_hashes.begin(), s.team_hashes.end(), th) == s.team_hashes.end()) {
                s.team_hashes.push_back(th);
            }
        }
    }
    s.recalculate_driver_rankings(/*save_prev=*/false);
    s.recalculate_team_rankings(/*save_prev=*/false);
    s.sync_guest_header(obj);
    LOG_I("season_stats: StartRound(round=%u, entrants=%zu, total_drivers=%zu, total_teams=%zu)",
          r, r < kMaxRounds ? s.rounds[r].entries.size() : 0, s.driver_hashes.size(), s.team_hashes.size());
    return true;
}
