#pragma once

#include <algorithm>
#include <array>

namespace reliability2006 {
struct Team { const char* id; double completion; };
inline constexpr std::array<Team, 11> teams{{
    {"Renault", .96}, {"Ferrari", .95}, {"McLaren", .90}, {"Toyota", .90},
    {"Honda", .87}, {"BMW", .84}, {"ToroRosso", .80}, {"SuperAguri", .77},
    {"RedBull", .75}, {"Williams", .73}, {"Midland", .70}
}};

// Initial balance assumption; measure separately from mechanical retirements.
inline constexpr double other_dnf = .02;
enum class Fault { none, engine, gearbox, suspension };
struct Plan { Fault fault{}; double fraction{}; };

inline Plan schedule(double completion, double uniform) {
    const double risk = std::max(0.0, 1.0 - completion / (1.0 - other_dnf));
    if (uniform >= risk) return {};
    // A single uniform draw partitions the failure budget into weighted
    // component bands (60% engine, 35% gearbox, 5% rear-wing/suspension).
    // Position within the chosen band sets the trigger time in the race.
    const double u = uniform / risk;
    if (u < 0.60) return {Fault::engine, u / 0.60};
    if (u < 0.95) return {Fault::gearbox, (u - 0.60) / 0.35};
    return {Fault::suspension, std::min(1.0, (u - 0.95) / 0.05)};
}
}
