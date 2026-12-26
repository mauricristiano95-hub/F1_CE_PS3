// Mod packs (season packs). F1CE_MOD_PACK=<name> selects MODS/<name>/ (F1CE_MODS_DIR overrides the MODS folder, the
// launcher passes the one next to it); unset, nothing changes. F1CE_HELMET_PACK=<name> adds PLAYER_HELMETS/<name>/
// (F1CE_HELMETS_DIR overrides that folder) over the season pack: the player's own helmet designs, kept apart so
// they go with every season pack. Both use the same layout.
//
// Inside a pack, folders before the first marker are free (the Content Manager's CARS/<team>/, DRIVERS/<driver>/,
// ...); the marker says where the rest of the path points:
//  - a folder named like an archive (offline.wad, monaco.wad, update.wad, ...): the rest is the path inside that
//    archive, e.g. CARS/Ferrari/offline.wad/Models/Cars/Ferrari/Body.gtf; _unknown/<8 hex digits>.<ext> names an entry
//    by its hash (entries whose path is not known yet);
//  - a folder named USRDIR: the rest is a loose game file, e.g. USRDIR/tracks/monaco/environmentsettings.txt.
// Files outside any marker (pack.ini, previews) are the manager's and ignored here, except DATABASE/points.txt: the
// season pack's points system (points_hook below), and PATCHES/patches.txt: bytes to lay over loose game files too big
// to copy into a pack (the pit garage sheets embedded in the ~70 MB track scenes USRDIR/tracks/<track>/*.sg, written
// by season_pack.py build), one "<USRDIR-relative file> <offset> <file in PATCHES/>" per line ('#': a comment). Each
// patch replaces an embedded GTF texture: it is laid only where the file has one of the same size.
//
// Commentary: AUDIO/COMMENTARY/<set>/<clip id>.mp3 (set = the file stem: gbr06, ts_gbr06, ...; 0 bytes: silenced)
// replace clips of USRDIR/audio/com/<set>.wad / com_ts/<set>.wad. The .idx (u32 count, per clip {i32 offset, u32
// size}) is served with those ids pointing past the end of the .wad (or -1, the game's "no clip in this language"),
// the .wad with the clips appended (2 KB aligned, as the game's); tools/audio.py has the rest of the format.
//
// Archives (tools/wad.py has the format): the game reads the header, then count x 16-byte entries {hash, offset,
// size, stored} (Wad ctor 0x4A8E4) and opens an entry by its name hash (0x4A4B8); stored == size means raw. A
// changed archive is served as a virtual file: a rebuilt table, the original file shifted behind it, then each pack
// file as a raw entry. The game's own reader does the rest, so no game code is patched.
#include "mods.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unordered_set>
#include <vector>

namespace stdfs = std::filesystem;

namespace {
constexpr u64 ALIGN = 0x800;   // the game's entries are 64-byte aligned; any multiple keeps that

std::string lower(std::string s) {
    for (auto& ch : s) ch = (char)tolower((unsigned char)ch);
    return s;
}
u64 align_up(u64 v) { return (v + ALIGN - 1) & ~(ALIGN - 1); }
u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
void put_be32(u8* p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }

FILE* open_read(const stdfs::path& p) {
#ifdef _WIN32
    return _wfopen(p.wstring().c_str(), L"rb");
#else
    return fopen(p.c_str(), "rb");
#endif
}
bool seek(FILE* f, u64 off) {
#ifdef _WIN32
    return _fseeki64(f, (s64)off, SEEK_SET) == 0;
#else
    return fseeko(f, (off_t)off, SEEK_SET) == 0;
#endif
}

struct Patch { u64 off; stdfs::path file; };
struct PackIndex {
    std::unordered_map<std::string, std::string> loose;                          // usrdir-relative, lower -> host
    std::unordered_map<std::string, std::map<u32, stdfs::path>> wads;            // archive file name, lower
    std::unordered_map<std::string, std::vector<Patch>> patches;                 // usrdir-relative, lower
    std::unordered_map<std::string, std::map<u32, stdfs::path>> clips;           // commentary set (lower) -> clips
};

// PATCHES/patches.txt of a pack folder
size_t add_patches(PackIndex& ix, const stdfs::path& root) {
    FILE* f = open_read(root / "PATCHES" / "patches.txt");
    if (!f) return 0;
    size_t n = 0;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        if (char* h = strchr(line, '#')) *h = 0;
        char rel[512], file[256];
        unsigned long long off;
        if (sscanf(line, "%511s %llx %255s", rel, &off, file) != 3) continue;
        ix.patches[lower(rel)].push_back({off, root / "PATCHES" / stdfs::u8path(file)});
        n++;
    }
    fclose(f);
    return n;
}

// adds the files of one pack folder; later packs replace the earlier ones' entries
void add_pack(PackIndex& ix, const char* env_name, const char* env_dir, const char* def_dir) {
    const char* pack = getenv(env_name);
    if (!pack || !*pack) return;
    const char* dir = getenv(env_dir);
    stdfs::path root = stdfs::u8path(dir && *dir ? dir : def_dir) / stdfs::u8path(pack);
    std::error_code ec;
    if (!stdfs::is_directory(root, ec)) {
        LOG_W("mods: pack folder %s not found", PATH_STR(root).c_str());
        return;
    }
    size_t n_wad = 0, n_loose = 0;
    std::unordered_set<std::string> archives;
    std::map<std::pair<std::string, u32>, bool> owner;    // this pack's archive entries -> file is under DATABASE/
    for (auto it = stdfs::recursive_directory_iterator(root, ec); !ec && it != stdfs::recursive_directory_iterator();
         it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        std::vector<std::string> parts;
        for (const auto& c : it->path().lexically_relative(root)) parts.push_back(PATH_STR(c));
        if (parts.size() == 4 && lower(parts[0]) == "audio" && lower(parts[1]) == "commentary") {
            const std::string stem = PATH_STR(it->path().stem());
            if (lower(PATH_STR(it->path().extension())) == ".mp3" && !stem.empty() &&
                stem.find_first_not_of("0123456789") == std::string::npos)
                ix.clips[lower(parts[2])][(u32)strtoul(stem.c_str(), nullptr, 10)] = it->path();
            continue;
        }
        for (size_t i = 0; i + 1 < parts.size(); i++) {
            std::string m = lower(parts[i]);
            std::string rest;
            for (size_t j = i + 1; j < parts.size(); j++) rest += (rest.empty() ? "" : "/") + parts[j];
            if (m == "usrdir") {
                ix.loose[lower(rest)] = PATH_STR(it->path());
                n_loose++;
                break;
            }
            if (m.size() > 4 && m.compare(m.size() - 4, 4, ".wad") == 0) {
                u32 h;
                std::string stem = PATH_STR(it->path().stem());
                bool by_hash = i + 3 == parts.size() && lower(parts[i + 1]) == "_unknown" && stem.size() == 8 &&
                               stem.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
                h = by_hash ? (u32)strtoul(stem.c_str(), nullptr, 16) : mods::name_hash(rest);
                // two files of this pack for one archive entry (a track mod's MAPS/offline.wad/entities.bin next to
                // the Content Manager's DATABASE/offline.wad/entities.bin): DATABASE/ is season_pack.py build's
                // output and wins, else the later file in traversal order; never silent
                const bool from_db = lower(parts[0]) == "database";
                auto [o, fresh] = owner.try_emplace({m, h}, from_db);
                if (!fresh) {
                    const bool keep_old = o->second && !from_db;
                    const stdfs::path& old = ix.wads[m][h];
                    LOG_W("mods: pack \"%s\": %s and %s are both %s/%s, using %s", pack,
                          PATH_STR(old.lexically_relative(root)).c_str(),
                          PATH_STR(it->path().lexically_relative(root)).c_str(), m.c_str(), rest.c_str(),
                          PATH_STR((keep_old ? old : it->path()).lexically_relative(root)).c_str());
                    if (keep_old) break;
                    o->second = from_db;
                    n_wad--;
                }
                ix.wads[m][h] = it->path();
                archives.insert(m);
                n_wad++;
                break;
            }
        }
    }
    const size_t n_patch = add_patches(ix, root);
    size_t n_clip = 0;
    for (const auto& [set, clips] : ix.clips) n_clip += clips.size();
    LOG_I("mods: pack \"%s\": %zu archive entries in %zu archives, %zu loose files, %zu patches, %zu commentary clips",
          pack, n_wad, archives.size(), n_loose, n_patch, n_clip);
}

stdfs::path season_pack_root() {
    const char* pack = getenv("F1CE_MOD_PACK");
    if (!pack || !*pack) return {};
    const char* dir = getenv("F1CE_MODS_DIR");
    return stdfs::u8path(dir && *dir ? dir : "MODS") / stdfs::u8path(pack);
}

PackIndex build_index() {
    PackIndex ix;
    add_pack(ix, "F1CE_MOD_PACK", "F1CE_MODS_DIR", "MODS");
    add_pack(ix, "F1CE_HELMET_PACK", "F1CE_HELMETS_DIR", "PLAYER_HELMETS");
    return ix;
}

const PackIndex& index() {
    static const PackIndex ix = build_index();
    return ix;
}

struct WadLayout {
    std::vector<u8> head;            // rebuilt header + table, padded to `base`
    u64 base = 0;                    // virtual offset of the original file's byte 0
    u64 orig_size = 0;
    struct Added { u64 off, size; stdfs::path path; };
    std::vector<Added> added;        // ascending offsets
    u64 total = 0;
};

std::shared_ptr<const WadLayout> build_layout(const std::string& host, const std::map<u32, stdfs::path>& repl) {
    FILE* f = open_read(stdfs::u8path(host));
    if (!f) return nullptr;
    u8 hdr[8];
    std::vector<u8> tab;
    bool ok = fread(hdr, 1, 8, f) == 8;
    u32 count = ok ? be32(hdr + 4) : 0;
    if (ok && count < 0x100000) {
        tab.resize((size_t)count * 16);
        ok = fread(tab.data(), 1, tab.size(), f) == tab.size();
    } else ok = false;
    std::error_code ec;
    u64 orig_size = stdfs::file_size(stdfs::u8path(host), ec);
    fclose(f);
    if (!ok || ec) {
        LOG_W("mods: %s is not an archive, left as is", host.c_str());
        return nullptr;
    }
    auto L = std::make_shared<WadLayout>();
    std::map<u32, size_t> slot;                                  // hash -> entry index
    for (u32 i = 0; i < count; i++) slot[be32(&tab[i * 16])] = i;
    size_t n_new = 0;
    for (auto& [h, p] : repl)
        if (!slot.count(h)) n_new++;
    u32 n = count + (u32)n_new;
    L->base = align_up(8 + (u64)n * 16);
    L->orig_size = orig_size;
    L->head.assign(L->base, 0);
    put_be32(&L->head[0], be32(hdr));
    put_be32(&L->head[4], n);
    for (u32 i = 0; i < count; i++) {
        u8* e = &L->head[8 + i * 16];
        memcpy(e, &tab[i * 16], 16);
        put_be32(e + 4, (u32)(be32(e + 4) + L->base));
    }
    u64 off = align_up(L->base + orig_size);
    u32 next = count;
    size_t replaced = 0;
    for (auto& [h, p] : repl) {
        u64 sz = stdfs::file_size(p, ec);
        if (ec || sz >= 0xFFFFFFFFull) continue;
        auto s = slot.find(h);
        u8* e = &L->head[8 + (s != slot.end() ? s->second : next++) * 16];
        replaced += s != slot.end();
        put_be32(e, h);
        put_be32(e + 4, (u32)off);
        put_be32(e + 8, (u32)sz);
        put_be32(e + 12, (u32)sz);                               // stored == size: the game reads it raw
        L->added.push_back({off, sz, p});
        off = align_up(off + sz);
    }
    L->total = off;
    if (L->total >= 0xFFFFFFFFull) {
        LOG_W("mods: %s would exceed 4 GB, left as is", host.c_str());
        return nullptr;
    }
    LOG_I("mods: %s: %zu entries replaced, %zu added", PATH_STR(stdfs::u8path(host).filename()).c_str(), replaced,
          L->added.size() - replaced);
    return L;
}

std::shared_ptr<const WadLayout> layout_for(const std::string& host) {
    const auto& ix = index();
    if (ix.wads.empty()) return nullptr;
    auto w = ix.wads.find(lower(PATH_STR(stdfs::u8path(host).filename())));
    if (w == ix.wads.end()) return nullptr;
    static std::mutex m;
    static std::unordered_map<std::string, std::shared_ptr<const WadLayout>> cache;
    std::lock_guard lk(m);
    auto c = cache.find(host);
    if (c != cache.end()) return c->second;
    return cache[host] = build_layout(host, w->second);
}

struct VirtualWad final : mods::VirtualFile {
    std::shared_ptr<const WadLayout> L;
    FILE* orig = nullptr;
    FILE* cur = nullptr;          // the pack file read last
    size_t cur_i = SIZE_MAX;
    ~VirtualWad() override {
        if (orig) fclose(orig);
        if (cur) fclose(cur);
    }
    u64 size() const override { return L->total; }
    size_t read(u64 off, void* dst, size_t n) override {
        u8* out = (u8*)dst;
        size_t done = 0;
        while (done < n && off < L->total) {
            size_t want = n - done, got = 0;
            if (off < L->base) {
                got = (size_t)std::min<u64>(want, L->base - off);
                memcpy(out + done, &L->head[off], got);
            } else if (off < L->base + L->orig_size) {
                got = (size_t)std::min<u64>(want, L->base + L->orig_size - off);
                got = seek(orig, off - L->base) ? fread(out + done, 1, got, orig) : 0;
                if (!got) break;
            } else {
                // a pack file, or the padding before one
                auto it = std::upper_bound(L->added.begin(), L->added.end(), off,
                                           [](u64 o, const WadLayout::Added& a) { return o < a.off; });
                size_t i = (size_t)(it - L->added.begin());
                if (i > 0 && off < L->added[i - 1].off + L->added[i - 1].size) {
                    const auto& a = L->added[i - 1];
                    if (cur_i != i - 1) {
                        if (cur) fclose(cur);
                        cur = open_read(a.path);
                        cur_i = i - 1;
                    }
                    got = (size_t)std::min<u64>(want, a.off + a.size - off);
                    got = cur && seek(cur, off - a.off) ? fread(out + done, 1, got, cur) : 0;
                    if (!got) break;
                } else {
                    u64 end = i < L->added.size() ? L->added[i].off : L->total;
                    got = (size_t)std::min<u64>(want, end - off);
                    memset(out + done, 0, got);
                }
            }
            done += got;
            off += got;
        }
        return done;
    }
};
// a loose game file with the pack's patches laid over it (same size)
struct PatchedFile final : mods::VirtualFile {
    FILE* f = nullptr;
    u64 n = 0;
    std::vector<std::pair<u64, std::vector<u8>>> patches;   // offset, bytes
    ~PatchedFile() override {
        if (f) fclose(f);
    }
    u64 size() const override { return n; }
    size_t read(u64 off, void* dst, size_t len) override {
        if (off >= n || !seek(f, off)) return 0;
        const size_t got = fread(dst, 1, (size_t)std::min<u64>(len, n - off), f);
        for (const auto& [at, b] : patches) {
            const u64 lo = std::max(at, off), hi = std::min(at + b.size(), off + got);
            if (lo < hi) memcpy((u8*)dst + (lo - off), b.data() + (lo - at), (size_t)(hi - lo));
        }
        return got;
    }
};

std::string usrdir_rel(const std::string& host_path) {
    stdfs::path usr = stdfs::u8path(g_game_dir) / "USRDIR";
    std::string rel = PATH_STR(stdfs::path(stdfs::u8path(host_path).lexically_relative(usr).generic_string()));
    return rel.empty() || rel.rfind("..", 0) == 0 ? std::string() : rel;
}

// a commentary set with the pack's clips: the .idx as the game must see it, the clips appended to the .wad
struct ClipSet {
    std::vector<u8> idx;
    u64 wad_size = 0, total = 0;
    struct Added { u64 off, size; stdfs::path path; };
    std::vector<Added> added;   // ascending offsets
};
// the set of a game path (audio/com/<set>.idx or .wad, audio/com_ts/...) when the pack changes clips of it
std::shared_ptr<const ClipSet> clip_set(const std::string& host_path, bool* is_wad) {
    const auto& ix = index();
    if (ix.clips.empty()) return nullptr;
    const std::string rel = lower(usrdir_rel(host_path));
    if (rel.rfind("audio/com/", 0) != 0 && rel.rfind("audio/com_ts/", 0) != 0) return nullptr;
    const stdfs::path rp = stdfs::u8path(rel);
    const std::string ext = PATH_STR(rp.extension()), set = PATH_STR(rp.stem());
    if (ext != ".idx" && ext != ".wad") return nullptr;
    auto it = ix.clips.find(set);
    if (it == ix.clips.end()) return nullptr;
    *is_wad = ext == ".wad";
    static std::mutex m;
    static std::unordered_map<std::string, std::shared_ptr<const ClipSet>> sets;
    std::lock_guard lk(m);
    if (auto s = sets.find(set); s != sets.end()) return s->second;
    auto cs = std::make_shared<ClipSet>();
    const stdfs::path host = stdfs::u8path(host_path), idx = host.parent_path() / (host.stem().string() + ".idx"),
                      wad = host.parent_path() / (host.stem().string() + ".wad");
    std::error_code ec;
    cs->wad_size = (u64)stdfs::file_size(wad, ec);
    if (FILE* f = open_read(idx)) {
        u8 buf[65536];
        for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) cs->idx.insert(cs->idx.end(), buf, buf + n);
        fclose(f);
    }
    if (ec || cs->idx.size() < 4) {
        LOG_W("mods: commentary set %s: the game's files cannot be read", set.c_str());
        return sets[set] = nullptr;
    }
    const u32 count = be32(cs->idx.data());
    u64 at = align_up(cs->wad_size);
    size_t replaced = 0, silenced = 0;
    for (const auto& [clip, path] : it->second) {
        if (clip >= count || 4 + 8 * (size_t)clip + 8 > cs->idx.size()) continue;
        u8* e = cs->idx.data() + 4 + 8 * clip;
        const u64 size = (u64)stdfs::file_size(path, ec);
        if (ec || size == 0) {
            put_be32(e, 0xFFFFFFFF);
            put_be32(e + 4, 0);
            silenced++;
            continue;
        }
        if (at + size > 0x7FFFFFFF) break;   // (i32 offsets)
        put_be32(e, (u32)at);
        put_be32(e + 4, (u32)size);
        cs->added.push_back({at, size, path});
        at = align_up(at + size);
        replaced++;
    }
    cs->total = at;
    LOG_I("mods: commentary %s: %zu clips replaced, %zu silenced", set.c_str(), replaced, silenced);
    return sets[set] = cs;
}

struct MemFile final : mods::VirtualFile {
    std::shared_ptr<const ClipSet> cs;
    u64 size() const override { return cs->idx.size(); }
    size_t read(u64 off, void* dst, size_t n) override {
        if (off >= cs->idx.size()) return 0;
        n = (size_t)std::min<u64>(n, cs->idx.size() - off);
        memcpy(dst, cs->idx.data() + off, n);
        return n;
    }
};
// the game's .wad, then the pack's clips (zeros between them)
struct AppendedFile final : mods::VirtualFile {
    std::shared_ptr<const ClipSet> cs;
    FILE* f = nullptr;
    ~AppendedFile() override {
        if (f) fclose(f);
    }
    u64 size() const override { return cs->total; }
    size_t read(u64 off, void* dst, size_t n) override {
        if (off >= cs->total) return 0;
        n = (size_t)std::min<u64>(n, cs->total - off);
        u8* out = (u8*)dst;
        memset(out, 0, n);
        if (off < cs->wad_size && seek(f, off)) fread(out, 1, (size_t)std::min<u64>(n, cs->wad_size - off), f);
        for (const auto& a : cs->added) {
            const u64 lo = std::max(a.off, off), hi = std::min(a.off + a.size, off + n);
            if (lo >= hi) continue;
            if (FILE* c = open_read(a.path)) {
                if (seek(c, lo - a.off)) fread(out + (lo - off), 1, (size_t)(hi - lo), c);
                fclose(c);
            }
        }
        return n;
    }
};
}  // namespace

namespace mods {

u32 name_hash(const std::string& path) {
    static const auto table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? (c >> 1) ^ 0xEDB88320u : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    if (path.size() == 9 && path[0] == '#' && path.find_first_not_of("0123456789ABCDEFabcdef", 1) == std::string::npos)
        return (u32)strtoul(path.c_str() + 1, nullptr, 16);
    u32 h = 0;   // register starts at 0, not ~0 (game's choice)
    for (unsigned char ch : path) {
        u8 b = ch == '\\' ? '/' : (u8)tolower(ch);
        h = table[(h ^ b) & 0xFF] ^ (h >> 8);
    }
    return ~h;
}

std::string loose_override(const std::string& host_path) {
    const auto& ix = index();
    if (ix.loose.empty()) return {};
    const std::string rel = usrdir_rel(host_path);
    if (rel.empty()) return {};
    auto it = ix.loose.find(lower(rel));
    if (it == ix.loose.end()) return {};
    LOG_I("mods: %s <- %s", rel.c_str(), it->second.c_str());
    return it->second;
}

std::unique_ptr<VirtualFile> open_commentary(const std::string& host_path) {
    bool is_wad = false;
    auto cs = clip_set(host_path, &is_wad);
    if (!cs) return nullptr;
    if (!is_wad) {
        auto v = std::make_unique<MemFile>();
        v->cs = cs;
        return v;
    }
    auto v = std::make_unique<AppendedFile>();
    v->cs = cs;
    v->f = open_read(stdfs::u8path(host_path));
    return v->f ? std::move(v) : nullptr;
}

// F1CE_COMMENTARY_LOG=1: each commentary clip the game starts reading (a read at a clip's offset in the .idx the game
// sees), "commentary: <set> clip <id>" (tools/audio.py maps clips to their events)
void commentary_read(const std::string& host_path, u64 off) {
    static const bool on = getenv("F1CE_COMMENTARY_LOG") != nullptr;
    if (!on) return;
    const std::string rel = lower(usrdir_rel(host_path));
    if ((rel.rfind("audio/com/", 0) != 0 && rel.rfind("audio/com_ts/", 0) != 0) || rel.size() < 4 ||
        rel.compare(rel.size() - 4, 4, ".wad") != 0)
        return;
    const stdfs::path host = stdfs::u8path(host_path);
    const std::string set = PATH_STR(stdfs::u8path(rel).stem());
    static std::mutex m;
    static std::unordered_map<std::string, std::unordered_map<u64, u32>> starts;   // set -> offset -> clip
    std::lock_guard lk(m);
    auto it = starts.find(set);
    if (it == starts.end()) {
        std::vector<u8> idx;
        bool is_wad = false;
        if (auto cs = clip_set(host_path, &is_wad)) idx = cs->idx;
        else if (FILE* f = open_read(host.parent_path() / (host.stem().string() + ".idx"))) {
            u8 buf[65536];
            for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;) idx.insert(idx.end(), buf, buf + n);
            fclose(f);
        }
        auto& map = starts[set];
        const u32 count = idx.size() >= 4 ? be32(idx.data()) : 0;
        for (u32 c = 0; c < count && 4 + 8 * (size_t)c + 8 <= idx.size(); c++)
            if (const u32 o = be32(idx.data() + 4 + 8 * c); o != 0xFFFFFFFF) map[o] = c;
        it = starts.find(set);
    }
    if (auto c = it->second.find(off); c != it->second.end()) LOG_I("commentary: %s clip %u", set.c_str(), c->second);
}

s64 commentary_size(const std::string& host_path) {
    bool is_wad = false;
    auto cs = clip_set(host_path, &is_wad);
    return !cs ? -1 : is_wad ? (s64)cs->total : (s64)cs->idx.size();
}

std::unique_ptr<VirtualFile> open_wad(const std::string& host_path) {
    auto L = layout_for(host_path);
    if (!L) return nullptr;
    auto v = std::make_unique<VirtualWad>();
    v->L = std::move(L);
    v->orig = open_read(stdfs::u8path(host_path));
    if (!v->orig) return nullptr;
    return v;
}

std::unique_ptr<VirtualFile> open_patched(const std::string& host_path) {
    const auto& ix = index();
    if (ix.patches.empty()) return nullptr;
    const std::string rel = usrdir_rel(host_path);
    auto it = rel.empty() ? ix.patches.end() : ix.patches.find(lower(rel));
    if (it == ix.patches.end()) return nullptr;
    auto v = std::make_unique<PatchedFile>();
    v->f = open_read(stdfs::u8path(host_path));
    std::error_code ec;
    v->n = stdfs::file_size(stdfs::u8path(host_path), ec);
    if (!v->f || ec) return nullptr;
    for (const Patch& p : it->second) {
        std::vector<u8> b;
        if (FILE* pf = open_read(p.file)) {
            b.resize((size_t)stdfs::file_size(p.file, ec));
            if (ec || fread(b.data(), 1, b.size(), pf) != b.size()) b.clear();
            fclose(pf);
        }
        // an embedded GTF of the same size there: u32 length, then the GTF (version 0x000907xx)
        u8 here[8] = {};
        const bool fits = !b.empty() && p.off >= 4 && p.off + b.size() <= v->n && seek(v->f, p.off - 4) &&
                          fread(here, 1, 8, v->f) == 8 && be32(here) == b.size() && here[4] == 0 && here[5] == 9 &&
                          here[6] == 7;
        if (fits) v->patches.push_back({p.off, std::move(b)});
        else LOG_W("mods: %s: patch %s does not fit, skipped", rel.c_str(), PATH_STR(p.file.filename()).c_str());
    }
    if (v->patches.empty()) return nullptr;
    LOG_I("mods: %s: %zu patch(es)", rel.c_str(), v->patches.size());
    return v;
}

s64 wad_size(const std::string& host_path) {
    auto L = layout_for(host_path);
    return L ? (s64)L->total : -1;
}

}  // namespace mods

// 0x1BFC14: points(u8 position, 0 = winner) -> r3; the game's table (0x1000461C) is 10 8 6 5 4 3 2 1 and only 8
// places score (the limit is in the code). Every user goes through here: race results, standings, the "can still
// win the title" check (races left x (points(0) + points(1))). DATABASE/points.txt of the season pack replaces it:
// the points of 1st, 2nd, ... separated by spaces or commas, '#' starts a comment; up to 22 places.
bool points_hook(PPUContext& c) {
    static const std::vector<u32> table = [] {
        std::vector<u32> t;
        stdfs::path root = season_pack_root();
        if (root.empty()) return t;
        FILE* f = open_read(root / "DATABASE" / "points.txt");
        if (!f) return t;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            if (char* h = strchr(line, '#')) *h = 0;
            for (char* p = line; *p;) {
                char* end;
                long v = strtol(p, &end, 10);
                if (end == p) { p++; continue; }
                if (v >= 0 && t.size() < 22) t.push_back((u32)v);
                p = end;
            }
        }
        fclose(f);
        std::string s;
        for (u32 v : t) s += " " + std::to_string(v);
        LOG_I("mods: points system from the season pack:%s", s.c_str());
        return t;
    }();
    if (table.empty()) return false;
    const u32 pos = (u32)c.r[3] & 0xFF;
    c.r[3] = pos < table.size() ? table[pos] : 0;
    static int logged = 0;
    if (logged < 30) {
        logged++;
        LOG_I("mods: points(%u) = %u", pos, (u32)c.r[3]);
    }
    return true;
}

// DATABASE/grid.txt (season_pack.py build, from entities.json): "team <id> <grid group>" and "driver <id> <grid pace>"
// lines, '#' starts a comment.
const mods::GridValues& mods::grid_values() {
    static const GridValues v = [] {
        GridValues g;
        stdfs::path root = season_pack_root();
        FILE* f = root.empty() ? nullptr : open_read(root / "DATABASE" / "grid.txt");
        if (!f) return g;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            if (char* h = strchr(line, '#')) *h = 0;
            char kind[16], id[128];
            double x;
            if (sscanf(line, "%15s %127s %lf", kind, id, &x) != 3) continue;
            if (!strcmp(kind, "team")) g.teams[id] = x;
            else if (!strcmp(kind, "driver")) g.drivers[id] = x;
        }
        fclose(f);
        LOG_I("mods: Quick Race grid from the season pack: %zu teams, %zu drivers", g.teams.size(), g.drivers.size());
        return g;
    }();
    return v;
}

// DATABASE/engines.txt (season_pack.py build, from engines.json): "<team id> <engine number>" lines, '#' starts a
// comment: the engine sound a team's cars use (runtime/lineup.cpp).
const std::map<std::string, u32>& mods::engine_values() {
    static const std::map<std::string, u32> v = [] {
        std::map<std::string, u32> e;
        stdfs::path root = season_pack_root();
        FILE* f = root.empty() ? nullptr : open_read(root / "DATABASE" / "engines.txt");
        if (!f) return e;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            if (char* h = strchr(line, '#')) *h = 0;
            char id[128];
            unsigned n;
            if (sscanf(line, "%127s %u", id, &n) == 2) e[id] = n;
        }
        fclose(f);
        LOG_I("mods: engine sounds from the season pack: %zu teams", e.size());
        return e;
    }();
    return v;
}

// Driver 3-letter abbreviations from the active season pack's entities.bin.
// Prefer DATABASE/ (Content Manager / season_pack.py output) over MAPS/ (track mods often ship a stock-2006
// MAPS/update.wad/entities.bin alongside DATABASE/offline.wad/entities.bin), and offline.wad over update.wad
// to match the archive the game loads.
const std::map<u32, std::string>& mods::driver_codes() {
    static const std::map<u32, std::string> v = [] {
        std::map<u32, std::string> codes;
        const auto& ix = index();
        const u32 h_ent = mods::name_hash("entities.bin");
        const stdfs::path root = season_pack_root();
        auto is_from_database = [&](const stdfs::path& p) {
            if (root.empty()) return false;
            const stdfs::path rel = p.lexically_relative(root);
            return !rel.empty() && lower(PATH_STR(*rel.begin())) == "database";
        };
        stdfs::path ent_path;
        for (const bool want_db : {true, false}) {
            for (const char* wad_name : {"offline.wad", "update.wad"}) {
                auto wit = ix.wads.find(wad_name);
                if (wit == ix.wads.end()) continue;
                auto fit = wit->second.find(h_ent);
                if (fit != wit->second.end() && (!want_db || is_from_database(fit->second))) {
                    ent_path = fit->second;
                    break;
                }
            }
            if (!ent_path.empty()) break;
        }
        if (ent_path.empty()) return codes;
        FILE* f = open_read(ent_path);
        if (!f) return codes;
        fseek(f, 0, SEEK_END);
        long fsz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (fsz < 12 || fsz > 16 * 1024 * 1024) {
            fclose(f);
            return codes;
        }
        std::vector<u8> buf((size_t)fsz);
        if (fread(buf.data(), 1, buf.size(), f) != buf.size()) {
            fclose(f);
            return codes;
        }
        fclose(f);
        auto rd32 = [&](size_t o) -> u32 {
            return ((u32)buf[o] << 24) | ((u32)buf[o + 1] << 16) | ((u32)buf[o + 2] << 8) | (u32)buf[o + 3];
        };
        const u32 rec_sz = rd32(4);
        const u32 count = rd32(8);
        if (rec_sz < 36 || rec_sz > 4096 || count > 256) return codes;
        size_t pos = 12;
        for (u32 i = 0; i < count; ++i) {
            if (pos + rec_sz + 12 > buf.size()) break;
            const u32 id_hash = rd32(pos);
            const u32 abbr_off = rd32(pos + 6 * 4);
            const u32 abbr2_off = rd32(pos + 8 * 4);
            const u32 pool_sz = rd32(pos + rec_sz);
            const size_t pool_start = pos + rec_sz + 4;
            if (pool_start + pool_sz + 8 > buf.size()) break;
            const u32 off = (abbr_off < pool_sz) ? abbr_off : abbr2_off;
            if (id_hash != 0xA006D293u && off < pool_sz) {
                std::string s;
                for (u32 k = off; k < pool_sz && buf[pool_start + k] != 0 && s.size() < 3; ++k) {
                    char ch = (char)buf[pool_start + k];
                    if (ch >= 'a' && ch <= 'z') ch = (char)(ch - 'a' + 'A');
                    if ((ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9')) s.push_back(ch);
                }
                if (s.size() >= 2) codes[id_hash] = s;
            }
            pos = pool_start + pool_sz + 8;
        }
        if (!codes.empty()) {
            const stdfs::path rel = root.empty() ? ent_path : ent_path.lexically_relative(root);
            LOG_I("mods: driver abbreviations from %s: %zu drivers", PATH_STR(rel).c_str(), codes.size());
        }
        return codes;
    }();
    return v;
}

// probe at 0x4A528: Wad::open (0x4A4B8, r30 = the archive) is about to hash the entry name, r4 = {u32 length,
// u32 string}. F1CE_WAD_NAMES=<file> appends every new name to that file (paths are only stored as hashes in the
// archives: tools/wad_names.py merges these into tools/wad_names.txt).
void wad_entry_name(PPUContext& c) {
    static FILE* out = [] {
        const char* p = getenv("F1CE_WAD_NAMES");
        return p && *p ? fopen(p, "ab") : nullptr;
    }();
    if (!out) return;
    const u32 len = (u32)(c.r[4] >> 32), ea = (u32)c.r[4];
    if (!ea || !len || len > 512) return;
    std::string name = gstr(ea, len);
    static std::mutex m;
    static std::unordered_set<std::string> seen;
    std::lock_guard<std::mutex> lk(m);
    if (!seen.insert(name).second) return;
    fprintf(out, "%s\n", name.c_str());
    fflush(out);
}
