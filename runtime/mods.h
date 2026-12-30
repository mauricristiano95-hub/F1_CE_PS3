// Mod packs (season packs): files of MODS/<pack>/ replace or add game files at run time, original files untouched.
#pragma once
#include <map>
#include <string>
#include <vector>

#include "kernel.h"

namespace mods {

// A file whose bytes are composed at open time (a .wad with replaced or added entries).
struct VirtualFile {
    virtual ~VirtualFile() = default;
    virtual u64 size() const = 0;
    virtual size_t read(u64 off, void* dst, size_t n) = 0;
};

// Host path of the pack's replacement for a game file (loose files of USRDIR), or empty.
std::string loose_override(const std::string& host_path);
// The archive as the game must see it, or nullptr when the pack changes nothing in it.
std::unique_ptr<VirtualFile> open_wad(const std::string& host_path);
// A loose file with the pack's PATCHES laid over it (same size), or nullptr when the pack has none for it.
std::unique_ptr<VirtualFile> open_patched(const std::string& host_path);
// Size of that virtual archive (stat), or -1 when the pack changes nothing in it.
s64 wad_size(const std::string& host_path);
// A commentary set's .idx or .wad with the pack's clips (AUDIO/COMMENTARY), or nullptr when the pack has none for it.
std::unique_ptr<VirtualFile> open_commentary(const std::string& host_path);
// Its size (stat), or -1.
s64 commentary_size(const std::string& host_path);
// F1CE_COMMENTARY_LOG: logs the clip a read of a commentary .wad at this offset starts.
void commentary_read(const std::string& host_path, u64 off);

// Name hash of the game's Wad lookup (0x1DA20).
u32 name_hash(const std::string& path);

// DATABASE/grid.txt of the season pack: the Quick Race grid group of teams and grid pace of drivers by id (grid.cpp);
// both empty when the pack has none.
struct GridValues {
    std::map<std::string, double> teams, drivers;
};
const GridValues& grid_values();

// DATABASE/engines.txt of the season pack: the engine recordings of the teams whose engine sound it changes (the names
// of the sets' folders in audio/grainengine), or in packs built before 2026-12-27 a car's engine number (0x4C5E60).
struct EngineSound {
    std::string onboard, outside;
    int number = -1;
};
const std::map<std::string, EngineSound>& engine_values();

// DATABASE/calendar.txt of the season pack: 18 track slot IDs (Round 1..18) for World Championship mode.
const std::vector<std::string>& calendar_tracks();

// Driver 3-letter abbreviations from the active season pack's entities.bin (Section 0, word 6/8), keyed by id_hash.
const std::map<u32, std::string>& driver_codes();
// Driver broadcast surnames (e.g. "M Schumacher", "Alonso") from the active season pack's entities.bin (word 3/4).
const std::map<u32, std::string>& driver_names();

// Opt-in visual differentiation for Dry Soft tyres (F1CE_SOFT_TYRE_VISUALS).
enum class SoftTyreVisuals { off = 0, pack, white_groove_2007, green_sidewall_2009, slick_green_2009 };
SoftTyreVisuals soft_tyre_visuals();
// True if a soft-tyre GTF entry (either supplied by the active mod pack or synthesized in-memory) is present in WAD.
bool has_soft_tyre_entry(u32 hash);

}  // namespace mods
