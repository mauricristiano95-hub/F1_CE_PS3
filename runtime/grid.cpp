// Quick Race grid from the season pack (DATABASE/grid.txt, mods::grid_values).
//
// The front-end script Offline.luc GridSetup.randomGridRealistic (Quick Race, 2 players with a full grid, TV and
// demonstration modes) scores each AI seat 200 x groupindex[seat] + math.random(200), groupindex being a table by team
// record position (per team 1 1 1 3 2 2 3 2 4 4 4: Renault McLaren Ferrari 1, Williams Honda BMW 2, Toyota RedBull
// 3, the rest 4), gives the players 1000 + n (always last), sorts, and stores the order in the race settings with
// game.grid(i, driver, team) (0x1FF82C -> 0x1E1784: participant i at settings + 0x6AE0 + 48 i, a driver id string and
// a team id string), then game.entrantcount(n) (0x1F8170) stores the count at settings + 8. The race session copies the
// participants in that order (0x1C23D4). Driver ratings, dynamics.bin and the database never enter it, and a pack that
// moves a team moves it to another group. The screen script runs in its own environment and the game table is a
// userdata, so the order is redone here, when the count is stored: the AI participants before the players are sorted
// by 200 x team group + random(1..200) - 2 x (driver pace - 50), the game's scale. A team without a group in the pack
// keeps the game's (by id, else by record position); a driver without a pace has 50. Race weekends use a pure random
// order that qualifying replaces (0x1C15B0); with a pack grid.txt their first session lists follow these groups too.
#include <algorithm>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "extra_cars.h"
#include "kernel.h"
#include "mods.h"

bool set_settings_string(u32 obj, const char* s);   // hle_quickrace.cpp

namespace {
constexpr u32 TEAMS = 0x1011087C;   // vector of team record pointers: +4 begin, +8 end
constexpr u32 PART = 48, PLAYERS = 0x6A80, MAX_PARTS = 26;

// the game's string object: +0 length, +12 begin
std::string get_string(u32 obj) {
    const u32 n = ld32(obj), begin = ld32(obj + 12);
    if (n > 64 || begin < 0x10000) return {};
    return std::string((const char*)gmem(begin), n);
}

double game_group(const std::string& team) {
    static const char* const ids[] = {"Renault", "McLaren", "Ferrari", "Toyota", "Williams", "Honda", "RedBull", "BMW",
                                      "Midland", "ToroRosso", "SuperAguri"};
    static const double by_position[] = {1, 1, 1, 3, 2, 2, 3, 2, 4, 4, 4};
    for (int n = 0; n < 11; n++)
        if (team == ids[n]) return by_position[n];
    // a team the game does not know: the group of its record position (+0xC = the string pool, the id first)
    const u32 begin = ld32(TEAMS + 4), end = ld32(TEAMS + 8);
    const u32 max_t = extra_cars_teams();
    for (u32 p = begin, n = 0; begin && p < end && n < max_t; p += 4, n++)
        if (team == (const char*)gmem(ld32(ld32(p) + 0xC))) return n < 11 ? by_position[n] : 4;
    return 4;
}

// The race looks a player's car up in the participants by driver and team id (0x1E187C) and takes the first one, the
// car on pole position, when none has both: a driver with the team of another season (a profile last used without the
// pack) gets the team the grid has him in.
void fix_player_teams(u32 settings, u32 n) {
    const u32 count = std::min<u32>(ld32(settings + 0x10), 2);
    for (u32 pl = 0; pl < count; pl++) {
        const std::string driver = get_string(settings + PLAYERS + pl * PART);
        const std::string team = get_string(settings + PLAYERS + pl * PART + 24);
        std::string grid_team;
        for (u32 i = 0; i < n && grid_team != team; i++) {
            const u32 p = extra_cars_participant_addr(settings, i);
            if (get_string(p) == driver) grid_team = get_string(p + 24);
        }
        if (driver.empty() || grid_team.empty() || grid_team == team) continue;
        const bool ok = set_settings_string(settings + PLAYERS + pl * PART + 24, grid_team.c_str());
        LOG_I("grid: player %u, %s: team %s -> %s%s", pl + 1, driver.c_str(), team.c_str(), grid_team.c_str(),
              ok ? "" : " not stored");
    }
}
}  // namespace

// the id of the team a driver races for this season (the modern season records; classic and online teams follow), empty
// when the database is not loaded or has him in no team
std::string season_team_of(const std::string& driver) {
    const u32 begin = ld32(TEAMS + 4), end = ld32(TEAMS + 8);
    const u32 max_t = extra_cars_teams();
    for (u32 p = begin, n = 0; begin && p < end && n < max_t; p += 4, n++) {
        const u32 team = ld32(p), pool = ld32(team + 0xC);
        for (u32 field : {0x40u, 0x44u}) {   // driver1, driver2: offsets into the string pool
            const u32 off = ld32(team + field);
            if (off != 0xFFFFFFFF && driver == (const char*)gmem(pool + off)) return (const char*)gmem(pool);
        }
    }
    return {};
}

// probe at 0x1F8220 in 0x1F8170 (game.entrantcount(n)): r30 = the race settings, r0 = n, about to be stored
void grid_entrants_probe(PPUContext& c) {
    // Grid setup: the left-column action follows the last pair of cars.
    const u32 settings = (u32)c.r[30], n = (u32)c.r[0];
    if (n <= MAX_PARTS) {
        const float y = 618.f + (n > 22 ? 40.f * ((n - 21) / 2) : 0.f);
        stf32(0x10048FA0, y);
    }
    if (n < 2 || n > MAX_PARTS) return;
    fix_player_teams(settings, n);
    const mods::GridValues& v = mods::grid_values();
    if (v.teams.empty() && v.drivers.empty()) return;
    const std::string players[2] = {get_string(settings + PLAYERS), get_string(settings + PLAYERS + PART)};
    struct Part {
        std::string driver, team;
        double score;
        u8 bytes[PART];
    };
    std::vector<Part> parts(n);
    for (u32 i = 0; i < n; i++) {
        const u32 p = extra_cars_participant_addr(settings, i);
        for (u32 w = 0; w < PART; w += 4)   // records that point into themselves cannot be moved
            if (ld32(p + w) >= p && ld32(p + w) < p + PART) {
                LOG_W("grid: participant %u points into itself, the game's order stays", i);
                return;
            }
        parts[i].driver = get_string(p);
        parts[i].team = get_string(p + 24);
        memcpy(parts[i].bytes, gmem(p), PART);
    }
    u32 k = n;   // the players stay at the back
    while (k > 0 && !parts[k - 1].driver.empty() &&
           (parts[k - 1].driver == players[0] || parts[k - 1].driver == players[1]))
        k--;
    if (k < 2) return;
    static std::mt19937 rng{std::random_device{}()};
    std::uniform_int_distribution<int> roll(1, 200);
    for (u32 i = 0; i < k; i++) {
        Part& p = parts[i];
        const auto t = v.teams.find(p.team);
        const auto d = v.drivers.find(p.driver);
        p.score = 200 * (t != v.teams.end() ? t->second : game_group(p.team)) + roll(rng) -
                  2 * ((d != v.drivers.end() ? d->second : 50) - 50);
    }
    std::stable_sort(parts.begin(), parts.begin() + k, [](const Part& a, const Part& b) { return a.score < b.score; });
    std::string line;
    for (u32 i = 0; i < n; i++) {
        memcpy(gmem(extra_cars_participant_addr(settings, i)), parts[i].bytes, PART);
        line += " " + parts[i].driver;
    }
    LOG_I("grid: from the season pack (%u AI, %u players last):%s", k, n - k, line.c_str());
}
