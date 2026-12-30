#pragma once
// Support for variable / expanded grid sizes (up to 13 teams / 26 cars, e.g. 24-car / 12-team grids).
#include "kernel.h"

constexpr u32 kTrackLogicCtrlOff  = 0x1C50;  // relocated from 0x1A5C (26 x 4 B = 0x68)
constexpr u32 kTrackLogicTeamsOff = 0x1CC0;  // relocated from 0x1AC8 (13 x 12 B = 0x9C)
constexpr u32 kMaxGridTeams = 13;
constexpr u32 kMaxGridCars  = 26;

u32 extra_cars_teams();     // 11 for stock 22-car database; 12 for 24-car database (max 13)
u32 extra_cars_count();     // extra_cars_teams() * 2 (max 26)
u32 extra_cars_pit_crew_limit(u32 crew_arr);  // safe PitCrewManager init count (11..12)
u32 extra_cars_participant_addr(u32 game_ptr, u32 idx);  // RaceSettings participant slot (48 B)
bool extra_cars_result_tail(u32 packet, u32& out_rows, u32& out_data);  // ClassificationTail P23..P26 rows (48 B each)

// Physics tick 22-car stack buffer redirects (sub_0016C168 / sub_0016EBAC)
void phys_16c168_flags_probe(PPUContext& c);
void phys_16c168_r14_probe(PPUContext& c);
void phys_16c168_r27_probe(PPUContext& c);
void phys_16ebac_r9_probe(PPUContext& c);
void phys_16ebac_r16_probe(PPUContext& c);
void reloc_100db674_probe(PPUContext& c);
