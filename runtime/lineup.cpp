// Season packs with another order of teams and drivers (tools/entities.py arrange).
//
// The driver records' 'order' (+0x14C) is the slot on the entry list, but the game also uses it as the number of a
// sound: order / 2 picks settings of the car's engine sound and the team the radio talks about, order the driver's
// name. In the game's own database those agree (Renault 0-1, McLaren 2-3, ...); once a pack moves teams or drivers they would not.
// The probes below turn an order into the sound numbers of the team and driver that hold it now, found by their
// database ids. Career mode copies the displaced driver's order into the player's record (0x28E078), so the order,
// not the record, is what identifies the car. With the original order every number stays as it is.
#include <array>
#include <iterator>
#include <mutex>
#include <string>
#include <vector>

#include "extra_cars.h"
#include "kernel.h"
#include "mods.h"

namespace {
constexpr u32 TEAMS = 0x1011087C, DRIVERS = 0x1011088C;   // vectors of record pointers: +4 begin, +8 end
constexpr u32 STOCK_TEAMS = 11, STOCK_DRIVERS = 22;
constexpr u32 MAX_DRIVERS = 26;

// the 2006 teams and drivers in the order of their sounds
const char* const TEAM_IDS[STOCK_TEAMS] = {"Renault", "McLaren", "Ferrari", "Toyota", "Williams", "Honda", "RedBull",
                                           "BMW", "Midland", "ToroRosso", "SuperAguri"};
const char* const DRIVER_IDS[STOCK_DRIVERS] = {
    "falonso", "gfisichella", "kraikkonen", "jmontoya", "mschumacher", "fmassa", "jtrulli", "rschumacher",
    "mwebber", "nrosberg", "jbutton", "rbarrichello", "dcoulthard", "cklien", "nheidfeld", "jvilleneuve",
    "calbers", "tmonteiro", "vliuzzi", "sspeed", "tsato", "yide"};

struct Sounds {
    std::array<u32, MAX_DRIVERS> driver, team;   // by order
};

u32 find(const char* const* ids, u32 count, u32 hash, u32 fallback) {
    for (u32 n = 0; n < count; n++)
        if (mods::name_hash(ids[n]) == hash) return n;
    return fallback;
}

// the driver id hash of a team's seat (+0x40 driver1, +0x44 driver2: offsets into the string pool)
u32 seat(u32 team, u32 field) {
    const u32 off = ld32(team + field);
    return off == 0xFFFFFFFF ? 0 : mods::name_hash((const char*)gmem(ld32(team + 0xC) + off));
}

Sounds make_sounds() {
    Sounds s;
    for (u32 n = 0; n < MAX_DRIVERS; n++) s.driver[n] = n < STOCK_DRIVERS ? n : 0, s.team[n] = std::min(n / 2, STOCK_TEAMS - 1);
    const u32 n_teams = extra_cars_teams();
    const u32 n_drivers = extra_cars_count();
    const u32 drivers = ld32(DRIVERS + 4), teams = ld32(TEAMS + 4);
    if (!drivers || !teams || (ld32(DRIVERS + 8) - drivers) / 4 < n_drivers ||
        (ld32(TEAMS + 8) - teams) / 4 < n_teams)
        return s;
    bool moved = false;
    for (u32 n = 0; n < n_drivers && n < MAX_DRIVERS; n++) {
        const u32 rec = ld32(drivers + 4 * n), id = ld32(rec + 0xD8), order = ld32(rec + 0x14C);
        if (order >= MAX_DRIVERS) continue;
        s.driver[order] = find(DRIVER_IDS, STOCK_DRIVERS, id, order < STOCK_DRIVERS ? order : (order % STOCK_DRIVERS));
        for (u32 t = 0; t < n_teams; t++) {
            const u32 team = ld32(teams + 4 * t);
            if (seat(team, 0x40) == id || seat(team, 0x44) == id)
                s.team[order] = find(TEAM_IDS, STOCK_TEAMS, ld32(team + 0x24), std::min(order / 2, STOCK_TEAMS - 1));
        }
        moved = moved || s.driver[order] != order || s.team[order] != order / 2;
    }
    if (moved) {
        std::string line;
        for (u32 n = 0; n < n_drivers && n < MAX_DRIVERS; n++)
            line += " " + std::to_string(s.driver[n]) + "/" + std::to_string(s.team[n]);
        LOG_I("lineup: driver / team sounds by entry list order:%s", line.c_str());
    }
    return s;
}

const Sounds& sounds() {   // first used in a race: the database was loaded at boot and stays
    static const Sounds s = make_sounds();
    return s;
}
}  // namespace

// 0x652494 in 0x6523AC (a line of the radio): r9 = the driver's order, r0 = order / 2, about to be stored as the
// numbers of the spoken driver and team
void lineup_speech(PPUContext& c) {
    const u32 order = (u32)c.r[9];
    if (order >= extra_cars_count()) return;
    c.r[9] = sounds().driver[order];
    c.r[0] = sounds().team[order];
}

// The engine recordings (audio/grainengine/<set>, grain engines). The game picks a car's by its record's id, from a table
// filled at boot (0x5B674): {onboard set, outside set, hash of the car id}, 19 rows, ended by -1. All its readers (the
// loader 0x5B488, a car's sound 0x59B6C, 0x59888) search the table each time, so changing a row changes the engine.
namespace {
constexpr u32 ENGINE_TABLE = 0x100C9054, ENGINE_ROWS = 20;

struct EngineSet {
    const char* name;
    u32 id;
    u32 number;   // the engine number of the classic car it belongs to (0 = a 2006 set)
};
const EngineSet ENGINE_SETS[] = {
    {"ferrari_onboard", 0, 0},     {"williams_onboard", 1, 0},   {"mclaren_onboard", 2, 0},   {"renault_onboard", 3, 0},
    {"honda_onboard", 4, 0},       {"toyota_onboard", 5, 0},     {"torrorosso_onboard", 6, 0}, {"ferrari_external", 7, 0},
    {"williams_external", 8, 0},   {"mclaren_external", 9, 0},   {"renault_external", 10, 0}, {"honda_external", 11, 0},
    {"toyota_external", 12, 0},    {"t51_onboard", 13, 16},      {"fw06_onboard", 14, 14},    {"fw18_onboard", 15, 15},
    {"rs01_onboard", 16, 16},      {"ra272_onboard", 17, 16},    {"alfa158_onboard", 18, 11}};

// the classic cars by engine number - 11 (16: three cars, older packs meant the first)
const char* const CLASSIC_CARS[] = {"Alfa158", "Lotus49c", "Lotus72e", "WilliamsFW06", "WilliamsFW18", "CooperClimax"};

const EngineSet* engine_set(const std::string& name) {
    for (const EngineSet& s : ENGINE_SETS)
        if (name == s.name) return &s;
    return nullptr;
}

// the table row of a car id, 0 = none
u32 engine_row(const std::string& car) {
    const u32 hash = mods::name_hash(car);
    for (u32 r = 0, a = ENGINE_TABLE; r < ENGINE_ROWS && (s32)ld32(a) >= 0; r++, a += 12)
        if (ld32(a + 8) == hash) return a;
    return 0;
}
}  // namespace

// 0x5B488 (a race loads the engine recordings of its cars): the season pack's DATABASE/engines.txt put into the table
void lineup_engine_sets(PPUContext&) {
    static std::once_flag once;
    std::call_once(once, [] {
        struct Row {
            u32 at, onboard, outside;
        };
        std::vector<Row> rows;   // written at the end: older packs' numbers mean the game's own sets of another car
        for (const auto& [team, e] : mods::engine_values()) {
            const u32 at = engine_row(team + "2006");
            Row r{at, 0, 0};
            bool ok = at != 0;
            if (e.number >= 0) {
                const u32 n = (u32)e.number;
                const std::string car = n < STOCK_TEAMS ? std::string(TEAM_IDS[n]) + "2006"
                                        : n - STOCK_TEAMS < std::size(CLASSIC_CARS) ? CLASSIC_CARS[n - STOCK_TEAMS] : "";
                const u32 from = engine_row(car);
                ok = ok && from;
                if (ok) r.onboard = ld32(from), r.outside = ld32(from + 4);
            } else {
                const EngineSet *on = engine_set(e.onboard), *out = engine_set(e.outside);
                ok = ok && on && out;
                if (ok) r.onboard = on->id, r.outside = out->id;
            }
            if (!ok) {
                LOG_W("lineup: engine sound of %s not known (%s %s %d), its own is kept", team.c_str(), e.onboard.c_str(),
                      e.outside.c_str(), e.number);
                continue;
            }
            LOG_I("lineup: engine sound of %s: %s onboard, %s outside", team.c_str(), ENGINE_SETS[r.onboard].name,
                  ENGINE_SETS[r.outside].name);
            rows.push_back(r);
        }
        for (const Row& r : rows) st32(r.at, r.onboard), st32(r.at + 4, r.outside);
    });
}

// 0x4C71CC in 0x4C7168: r3 = the driver's order, about to be made into the engine number (0x4C5E60: order / 2 below 22,
// else order - 11). Not the engine itself: ten more samples of the car the camera follows, whose settings the number
// picks (0x1001EE34: the same for all 2006 teams, others for the classics). A team with a classic car's engine onboard
// gets that car's.
void lineup_engine(PPUContext& c) {
    const u32 order = (u32)c.r[3];
    if (order >= extra_cars_count()) return;
    const u32 team = sounds().team[order];
    c.r[3] = team * 2;
    const auto& engines = mods::engine_values();
    if (auto it = engines.find(TEAM_IDS[team]); it != engines.end()) {
        u32 number = it->second.number >= (int)STOCK_TEAMS ? (u32)it->second.number : 0;
        if (const EngineSet* s = engine_set(it->second.onboard)) number = s->number;
        if (number) c.r[3] = number + extra_cars_teams();
    }
}

// 0x4BE910 in 0x4BE1C0 (the race's sounds): r0 = the order of the player's driver, about to be stored
void lineup_player(PPUContext& c) {
    const u32 order = (u32)c.r[0];
    if (order < extra_cars_count()) c.r[0] = sounds().team[order] * 2 + (sounds().driver[order] & 1);
}
