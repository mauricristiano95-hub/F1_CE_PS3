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
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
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
u16 be16(const u8* p) { return (u16)((u16)p[0] << 8 | p[1]); }
u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }
void put_be32(u8* p, u32 v) { p[0] = (u8)(v >> 24); p[1] = (u8)(v >> 16); p[2] = (u8)(v >> 8); p[3] = (u8)v; }

// LZSS decoder matching the game's Wad reader (0x41208) and tools/wad.py.
std::vector<u8> lzss_decode(const u8* src, size_t src_len, size_t out_size) {
    std::vector<u8> out;
    out.reserve(out_size);
    size_t bit_pos = 0;
    const size_t total_bits = src_len * 8;
    auto read_bits = [&](int n) -> u32 {
        u32 v = 0;
        for (int i = 0; i < n; ++i) {
            u32 b = 0;
            if (bit_pos < total_bits) b = (src[bit_pos >> 3] >> (7 - (bit_pos & 7))) & 1u;
            ++bit_pos;
            v = (v << 1) | b;
        }
        return v;
    };
    while (out.size() < out_size) {
        if (read_bits(1)) {
            out.push_back((u8)read_bits(8));
        } else {
            const u32 wp = read_bits(13);
            const u32 ln = read_bits(4) + 3;
            const int n = (int)out.size();
            const int start = n - 1 - ((n - (int)wp) & 0x1FFF);
            for (u32 k = 0; k < ln && out.size() < out_size; ++k) {
                const int j = start + (int)k;
                out.push_back(j >= 0 && j < (int)out.size() ? out[(size_t)j] : 0);
            }
        }
    }
    return out;
}

// DXT1 helpers for on-the-fly Soft tyre GTF synthesis (2007-08 white groove, 2009+ green sidewall).
u16 pack_rgb565(int r, int g, int b) {
    r = std::clamp(r, 0, 255);
    g = std::clamp(g, 0, 255);
    b = std::clamp(b, 0, 255);
    return (u16)(((r >> 3) << 11) | ((g >> 2) << 5) | (b >> 3));
}
void unpack_rgb565(u16 c, int& r, int& g, int& b) {
    const int r5 = (c >> 11) & 31, g6 = (c >> 5) & 63, b5 = c & 31;
    r = (r5 << 3) | (r5 >> 2);
    g = (g6 << 2) | (g6 >> 4);
    b = (b5 << 3) | (b5 >> 2);
}
void decode_dxt1_block(const u8* blk, u8 rgb[16][3]) {
    const u16 c0 = (u16)(blk[0] | (blk[1] << 8));
    const u16 c1 = (u16)(blk[2] | (blk[3] << 8));
    const u32 bits = (u32)blk[4] | ((u32)blk[5] << 8) | ((u32)blk[6] << 16) | ((u32)blk[7] << 24);
    int pal[4][3];
    unpack_rgb565(c0, pal[0][0], pal[0][1], pal[0][2]);
    unpack_rgb565(c1, pal[1][0], pal[1][1], pal[1][2]);
    if (c0 > c1) {
        for (int k = 0; k < 3; ++k) {
            pal[2][k] = (2 * pal[0][k] + pal[1][k] + 1) / 3;
            pal[3][k] = (pal[0][k] + 2 * pal[1][k] + 1) / 3;
        }
    } else {
        for (int k = 0; k < 3; ++k) {
            pal[2][k] = (pal[0][k] + pal[1][k]) / 2;
            pal[3][k] = 0;
        }
    }
    for (int i = 0; i < 16; ++i) {
        const u32 idx = (bits >> (2 * i)) & 3u;
        rgb[i][0] = (u8)pal[idx][0];
        rgb[i][1] = (u8)pal[idx][1];
        rgb[i][2] = (u8)pal[idx][2];
    }
}
void encode_dxt1_block(const u8 rgb[16][3], u8* blk) {
    int lo_i = 0, hi_i = 0;
    int lo_l = 1 << 30, hi_l = -1;
    for (int i = 0; i < 16; ++i) {
        const int lum = rgb[i][0] * 77 + rgb[i][1] * 150 + rgb[i][2] * 29;
        if (lum < lo_l) { lo_l = lum; lo_i = i; }
        if (lum > hi_l) { hi_l = lum; hi_i = i; }
    }
    u16 c0 = pack_rgb565(rgb[hi_i][0], rgb[hi_i][1], rgb[hi_i][2]);
    u16 c1 = pack_rgb565(rgb[lo_i][0], rgb[lo_i][1], rgb[lo_i][2]);
    if (c0 < c1) std::swap(c0, c1);
    u32 bits = 0;
    if (c0 != c1) {
        int pal[4][3];
        unpack_rgb565(c0, pal[0][0], pal[0][1], pal[0][2]);
        unpack_rgb565(c1, pal[1][0], pal[1][1], pal[1][2]);
        for (int k = 0; k < 3; ++k) {
            pal[2][k] = (2 * pal[0][k] + pal[1][k] + 1) / 3;
            pal[3][k] = (pal[0][k] + 2 * pal[1][k] + 1) / 3;
        }
        for (int i = 0; i < 16; ++i) {
            int best = 0, best_d = 1 << 30;
            for (int p = 0; p < 4; ++p) {
                const int dr = (int)rgb[i][0] - pal[p][0];
                const int dg = (int)rgb[i][1] - pal[p][1];
                const int db = (int)rgb[i][2] - pal[p][2];
                const int d = dr * dr + dg * dg + db * db;
                if (d < best_d) { best_d = d; best = p; }
            }
            bits |= ((u32)best << (2 * i));
        }
    }
    blk[0] = (u8)(c0 & 0xFF); blk[1] = (u8)(c0 >> 8);
    blk[2] = (u8)(c1 & 0xFF); blk[3] = (u8)(c1 >> 8);
    blk[4] = (u8)(bits & 0xFF); blk[5] = (u8)((bits >> 8) & 0xFF);
    blk[6] = (u8)((bits >> 16) & 0xFF); blk[7] = (u8)((bits >> 24) & 0xFF);
}

bool gtf_paint_white_groove(std::vector<u8>& gtf) {
    if (gtf.size() < 36) return false;
    const u32 data_off = be32(&gtf[16]);
    const u32 data_sz = be32(&gtf[20]);
    const u8 fmt = gtf[24];
    const u8 mips = gtf[25];
    const u16 w0 = be16(&gtf[32]);
    const u16 h0 = be16(&gtf[34]);
    if (fmt != 0x86 || w0 < 8 || h0 < 4 || data_off + data_sz > gtf.size()) return false;
    const u16 c0 = pack_rgb565(255, 255, 255);
    const u16 c1 = pack_rgb565(240, 240, 240);  // c0 > c1 ensures strictly opaque 4-color DXT1 mode
    u8 solid_white[8] = {(u8)(c0 & 0xFF), (u8)(c0 >> 8),
                         (u8)(c1 & 0xFF), (u8)(c1 >> 8), 0, 0, 0, 0};
    size_t off = data_off;
    u32 mw = w0, mh = h0;
    for (u8 m = 0; m < mips; ++m) {
        const u32 bx_n = std::max<u32>(1, (mw + 3) / 4);
        const u32 by_n = std::max<u32>(1, (mh + 3) / 4);
        const size_t mip_sz = (size_t)bx_n * by_n * 8;
        if (off + mip_sz > gtf.size()) break;
        if (mw >= 16 && mh >= 4) {
            // Paint the inner-middle groove (groove 2: x in [99..108] at 256px -> blocks x in [96..111], u in [0.375, 0.4375]).
            for (u32 by = 0; by < by_n; ++by) {
                for (u32 bx = 0; bx < bx_n; ++bx) {
                    const float u_mid = ((float)bx * 4.0f + 2.0f) / (float)mw;
                    if (u_mid >= 0.375f && u_mid <= 0.4375f) {
                        memcpy(&gtf[off + ((size_t)by * bx_n + bx) * 8], solid_white, 8);
                    }
                }
            }
        }
        off += mip_sz;
        mw = std::max<u32>(1, mw >> 1);
        mh = std::max<u32>(1, mh >> 1);
    }
    return true;
}

bool gtf_paint_green_sidewall(std::vector<u8>& gtf) {
    if (gtf.size() < 36) return false;
    const u32 data_off = be32(&gtf[16]);
    const u32 data_sz = be32(&gtf[20]);
    const u8 fmt = gtf[24];
    const u8 mips = gtf[25];
    const u16 w0 = be16(&gtf[32]);
    const u16 h0 = be16(&gtf[34]);
    if (fmt != 0x86 || w0 < 16 || h0 < 8 || data_off + data_sz > gtf.size()) return false;
    constexpr float kRIn = 0.432f, kROut = 0.468f, kAA = 0.004f;
    constexpr float kGr = 38.0f, kGg = 196.0f, kGb = 56.0f;
    size_t off = data_off;
    u32 mw = w0, mh = h0;
    for (u8 m = 0; m < mips; ++m) {
        const u32 bx_n = std::max<u32>(1, (mw + 3) / 4);
        const u32 by_n = std::max<u32>(1, (mh + 3) / 4);
        const size_t mip_sz = (size_t)bx_n * by_n * 8;
        if (off + mip_sz > gtf.size()) break;
        if (mw >= 16 && mh >= 8) {
            const float half_w = (float)mw * 0.5f;
            const float inv_hw = 1.0f / half_w;
            const float inv_h = 1.0f / (float)mh;
            for (u32 by = 0; by < by_n; ++by) {
                for (u32 bx = 0; bx < bx_n; ++bx) {
                    float alpha[16];
                    bool hit = false;
                    for (int py = 0; py < 4; ++py) {
                        const float v = ((float)(by * 4 + py) + 0.5f) * inv_h;
                        for (int px = 0; px < 4; ++px) {
                            const float xf = (float)(bx * 4 + px) + 0.5f;
                            const bool right = xf >= half_w;
                            const float u = (right ? (xf - half_w) : xf) * inv_hw;
                            const float cx = right ? 0.4951f : 0.4854f;
                            const float cy = right ? 0.5020f : 0.5000f;
                            const float du = u - cx, dv = v - cy;
                            const float r = std::sqrt(du * du + dv * dv);
                            float a = 0.0f;
                            if (r >= kRIn - kAA && r <= kROut + kAA) {
                                const float a_in = std::clamp((r - (kRIn - kAA)) / (2.0f * kAA), 0.0f, 1.0f);
                                const float a_out = std::clamp(((kROut + kAA) - r) / (2.0f * kAA), 0.0f, 1.0f);
                                a = std::min(a_in, a_out);
                                if (a > 0.001f) hit = true;
                            }
                            alpha[py * 4 + px] = a;
                        }
                    }
                    if (!hit) continue;
                    u8* blk = &gtf[off + ((size_t)by * bx_n + bx) * 8];
                    u8 rgb[16][3];
                    decode_dxt1_block(blk, rgb);
                    for (int i = 0; i < 16; ++i) {
                        const float a = alpha[i];
                        if (a <= 0.001f) continue;
                        rgb[i][0] = (u8)std::clamp((int)std::lround(rgb[i][0] * (1.0f - a) + kGr * a), 0, 255);
                        rgb[i][1] = (u8)std::clamp((int)std::lround(rgb[i][1] * (1.0f - a) + kGg * a), 0, 255);
                        rgb[i][2] = (u8)std::clamp((int)std::lround(rgb[i][2] * (1.0f - a) + kGb * a), 0, 255);
                    }
                    encode_dxt1_block(rgb, blk);
                }
            }
        }
        off += mip_sz;
        mw = std::max<u32>(1, mw >> 1);
        mh = std::max<u32>(1, mh >> 1);
    }
    return true;
}

// Smooths out the 4 grooves in Default_TyreTred_Dry_Blur*_{CA,S,N}.gtf to produce glass-smooth 2009+ slicks.
// Handles both DXT1 (fmt=0x86, 8 B/block: CA and S) and DXT5nm (fmt=0x88, 16 B/block: normal map N).
bool gtf_make_slick_tred(std::vector<u8>& gtf, bool is_normal) {
    if (gtf.size() < 36) return false;
    const u32 data_off = be32(&gtf[16]);
    const u32 data_sz = be32(&gtf[20]);
    const u8 fmt = gtf[24];
    const u8 mips = gtf[25];
    const u16 w0 = be16(&gtf[32]);
    const u16 h0 = be16(&gtf[34]);
    const size_t blk_sz = (fmt == 0x86) ? 8 : (fmt == 0x88) ? 16 : 0;
    if (blk_sz == 0 || w0 < 16 || h0 < 4 || data_off + data_sz > gtf.size()) return false;
    size_t off = data_off;
    u32 mw = w0, mh = h0;
    for (u8 m = 0; m < mips; ++m) {
        const u32 bx_n = std::max<u32>(1, (mw + 3) / 4);
        const u32 by_n = std::max<u32>(1, (mh + 3) / 4);
        const size_t mip_sz = (size_t)bx_n * by_n * blk_sz;
        if (off + mip_sz > gtf.size()) break;
        if (mw >= 16 && mh >= 4) {
            const u32 x0 = (u32)std::lround((float)bx_n * 0.09f);
            const u32 x1 = (u32)std::lround((float)bx_n * 0.91f);
            if (!is_normal) {
                // Copy clean center rubber band (u ~ 0.47..0.53, between groove 2 & 3) across the grooved span.
                const u32 ref_bx = bx_n / 2;
                for (u32 by = 0; by < by_n; ++by) {
                    const u8* ref = &gtf[off + ((size_t)by * bx_n + ref_bx) * blk_sz];
                    for (u32 bx = x0; bx < x1; ++bx) {
                        if (bx == ref_bx) continue;
                        memcpy(&gtf[off + ((size_t)by * bx_n + bx) * blk_sz], ref, blk_sz);
                    }
                }
            } else {
                // Fit a continuous linear normal gradient from left shoulder to right shoulder (zero groove bevels).
                const u32 r_bx = std::min(x1, bx_n - 1);
                const u8* l_blk = &gtf[off + (size_t)x0 * blk_sz];
                const u8* r_blk = &gtf[off + (size_t)r_bx * blk_sz];
                const size_t rgb_off = (fmt == 0x88) ? 8 : 0;
                u8 left_rgb[16][3], right_rgb[16][3];
                decode_dxt1_block(l_blk + rgb_off, left_rgb);
                decode_dxt1_block(r_blk + rgb_off, right_rgb);
                float l_avg[3] = {0, 0, 0}, r_avg[3] = {0, 0, 0};
                for (int i = 0; i < 16; ++i) {
                    for (int k = 0; k < 3; ++k) { l_avg[k] += left_rgb[i][k]; r_avg[k] += right_rgb[i][k]; }
                }
                for (int k = 0; k < 3; ++k) { l_avg[k] /= 16.0f; r_avg[k] /= 16.0f; }
                const float a_left  = (fmt == 0x88) ? 0.5f * ((float)l_blk[0] + (float)l_blk[1]) : 128.0f;
                const float a_right = (fmt == 0x88) ? 0.5f * ((float)r_blk[0] + (float)r_blk[1]) : 128.0f;
                const float span = std::max(1.0f, (float)(x1 - x0));
                for (u32 bx = x0; bx < x1; ++bx) {
                    const float t_mid = ((float)(bx - x0) + 0.5f) / span;
                    const int nr = std::clamp((int)std::lround(l_avg[0] + (r_avg[0] - l_avg[0]) * t_mid), 0, 255);
                    const int ng = std::clamp((int)std::lround(l_avg[1] + (r_avg[1] - l_avg[1]) * t_mid), 0, 255);
                    const int nb = std::clamp((int)std::lround(l_avg[2] + (r_avg[2] - l_avg[2]) * t_mid), 0, 255);
                    const u16 c = pack_rgb565(nr, ng, nb);
                    u8 blk[16] = {};
                    if (fmt == 0x88) {
                        const int a_lo = std::clamp((int)std::lround(a_left + (a_right - a_left) * ((float)(bx - x0) / span)), 0, 255);
                        const int a_hi = std::clamp((int)std::lround(a_left + (a_right - a_left) * ((float)(bx - x0 + 1) / span)), 0, 255);
                        const u8 a0 = (u8)std::max(a_lo, a_hi);
                        const u8 a1 = (u8)std::min(a_lo, a_hi);
                        blk[0] = a0;
                        blk[1] = a1;
                        if (a0 > a1) {
                            const bool asc = (a_hi >= a_lo);
                            // 8-value DXT5 alpha ramp: idx 0=a0, 1=a1, 2=6/7 a0+1/7 a1 .. 7=1/7 a0+6/7 a1
                            const u8 col_idx[4] = {
                                asc ? (u8)1 : (u8)0,
                                asc ? (u8)6 : (u8)3,
                                asc ? (u8)4 : (u8)5,
                                asc ? (u8)0 : (u8)1,
                            };
                            u64 abits = 0;
                            for (int py = 0; py < 4; ++py) {
                                for (int px = 0; px < 4; ++px) {
                                    abits |= ((u64)col_idx[px] << (3 * (py * 4 + px)));
                                }
                            }
                            for (int k = 0; k < 6; ++k) blk[2 + k] = (u8)((abits >> (8 * k)) & 0xFF);
                        }
                    }
                    blk[rgb_off + 0] = (u8)(c & 0xFF);
                    blk[rgb_off + 1] = (u8)(c >> 8);
                    blk[rgb_off + 2] = (u8)(c & 0xFF);
                    blk[rgb_off + 3] = (u8)(c >> 8);
                    for (u32 by = 0; by < by_n; ++by) {
                        memcpy(&gtf[off + ((size_t)by * bx_n + bx) * blk_sz], blk, blk_sz);
                    }
                }
            }
        }
        off += mip_sz;
        mw = std::max<u32>(1, mw >> 1);
        mh = std::max<u32>(1, mh >> 1);
    }
    return true;
}

std::mutex g_soft_hashes_mu;
std::unordered_set<u32> g_soft_hashes;
void record_soft_hash(u32 h) {
    std::lock_guard lk(g_soft_hashes_mu);
    g_soft_hashes.insert(h);
}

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
    struct Added { u64 off, size; stdfs::path path; std::vector<u8> mem; };
    std::vector<Added> added;        // ascending offsets
    u64 total = 0;
};

bool read_wad_entry_bytes(FILE* base_f, const std::vector<u8>& tab, const std::map<u32, size_t>& slot,
                          const std::map<u32, stdfs::path>& repl, u32 h, std::vector<u8>& out) {
    auto r = repl.find(h);
    if (r != repl.end()) {
        std::error_code ec;
        const u64 sz = stdfs::file_size(r->second, ec);
        if (ec || sz == 0 || sz > 32 * 1024 * 1024) return false;
        FILE* pf = open_read(r->second);
        if (!pf) return false;
        out.resize((size_t)sz);
        const bool ok = fread(out.data(), 1, out.size(), pf) == out.size();
        fclose(pf);
        return ok;
    }
    auto s = slot.find(h);
    if (s == slot.end()) return false;
    const u8* e = &tab[s->second * 16];
    const u32 off = be32(e + 4);
    const u32 sz = be32(e + 8);
    const u32 stored = be32(e + 12);
    if (sz == 0 || sz > 32 * 1024 * 1024 || stored == 0 || stored > 32 * 1024 * 1024) return false;
    if (!seek(base_f, off)) return false;
    std::vector<u8> raw(stored);
    if (fread(raw.data(), 1, raw.size(), base_f) != raw.size()) return false;
    out = (stored == sz) ? std::move(raw) : lzss_decode(raw.data(), raw.size(), sz);
    return out.size() == sz;
}

// Team ID strings from section 1 of the active season pack's entities.bin (used for safe WAD fallbacks
// when an older/un-rebuilt custom-team pack lacks GarageScreen_Backboards_<Team>.gtf / _Desks_<Team>.gtf).
std::vector<std::string> pack_team_ids(const PackIndex& ix) {
    std::vector<std::string> out;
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
    if (ent_path.empty()) return out;
    FILE* f = open_read(ent_path);
    if (!f) return out;
    fseek(f, 0, SEEK_END);
    long fsz = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (fsz < 24 || fsz > 16 * 1024 * 1024) {
        fclose(f);
        return out;
    }
    std::vector<u8> buf((size_t)fsz);
    if (fread(buf.data(), 1, buf.size(), f) != buf.size()) {
        fclose(f);
        return out;
    }
    fclose(f);
    auto rd32 = [&](size_t o) -> u32 {
        return ((u32)buf[o] << 24) | ((u32)buf[o + 1] << 16) | ((u32)buf[o + 2] << 8) | (u32)buf[o + 3];
    };
    size_t pos = 0;
    for (int sec = 0; sec < 2; ++sec) {
        if (pos + 12 > buf.size()) return out;
        const u32 rec_sz = rd32(pos + 4);
        const u32 count = rd32(pos + 8);
        if (rec_sz < 16 || rec_sz > 4096 || count > 256) return out;
        pos += 12;
        for (u32 i = 0; i < count; ++i) {
            if (pos + rec_sz + 12 > buf.size()) return out;
            const u32 pool_sz = rd32(pos + rec_sz);
            const size_t pool_start = pos + rec_sz + 4;
            if (pool_start + pool_sz + 8 > buf.size()) return out;
            if (sec == 1) {
                const u32 id_off = rd32(pos + 4);
                if (id_off < pool_sz) {
                    std::string s;
                    for (u32 k = id_off; k < pool_sz && buf[pool_start + k] != 0 && s.size() < 64; ++k)
                        s.push_back((char)buf[pool_start + k]);
                    if (!s.empty()) out.push_back(std::move(s));
                }
            }
            pos = pool_start + pool_sz + 8;
        }
    }
    return out;
}

std::shared_ptr<const WadLayout> build_layout(const std::string& host, const std::map<u32, stdfs::path>& repl,
                                              const std::string& wad_fname_lower) {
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
    if (!ok || ec) {
        fclose(f);
        LOG_W("mods: %s is not an archive, left as is", host.c_str());
        return nullptr;
    }
    std::map<u32, size_t> slot;                                  // hash -> entry index
    for (u32 i = 0; i < count; i++) slot[be32(&tab[i * 16])] = i;
    // Safe GarageScreen fallback aliases: if a custom team lacks GarageScreen_Backboards_<Team>.gtf
    // or GarageScreen_Desks_<Team>.gtf in both the base WAD and mod pack, alias its hash to Studio.
    std::vector<std::pair<u32, size_t>> studio_aliases;
    if (wad_fname_lower == "offline.wad" || wad_fname_lower == "stream.wad") {
        const auto bb_it = slot.find(mods::name_hash("Models/TextureSwaps/GarageScreen_Backboards_Studio.gtf"));
        const auto dk_it = slot.find(mods::name_hash("Models/TextureSwaps/GarageScreen_Desks_Studio.gtf"));
        if (bb_it != slot.end() || dk_it != slot.end()) {
            for (const std::string& tid : pack_team_ids(index())) {
                if (bb_it != slot.end()) {
                    const u32 h = mods::name_hash("Models/TextureSwaps/GarageScreen_Backboards_" + tid + ".gtf");
                    if (!slot.count(h) && !repl.count(h)) studio_aliases.emplace_back(h, bb_it->second);
                }
                if (dk_it != slot.end()) {
                    const u32 h = mods::name_hash("Models/TextureSwaps/GarageScreen_Desks_" + tid + ".gtf");
                    if (!slot.count(h) && !repl.count(h)) studio_aliases.emplace_back(h, dk_it->second);
                }
            }
        }
    }

    std::map<u32, std::vector<u8>> mem_repl;
    const auto stv = mods::soft_tyre_visuals();
    if ((wad_fname_lower == "offline.wad" || wad_fname_lower == "stream.wad") &&
        (stv == mods::SoftTyreVisuals::white_groove_2007 ||
         stv == mods::SoftTyreVisuals::green_sidewall_2009 ||
         stv == mods::SoftTyreVisuals::slick_green_2009)) {
        if (stv == mods::SoftTyreVisuals::white_groove_2007) {
            const u32 h_dst = mods::name_hash("Models/TextureSwaps/Wheels/Tred/Default_TyreTred_DrySoft_Blur0_CA.gtf");
            if (!repl.count(h_dst)) {
                const u32 h_src = mods::name_hash("Models/TextureSwaps/Wheels/Tred/Default_TyreTred_Dry_Blur0_CA.gtf");
                std::vector<u8> bytes;
                if (read_wad_entry_bytes(f, tab, slot, repl, h_src, bytes) && gtf_paint_white_groove(bytes)) {
                    mem_repl[h_dst] = std::move(bytes);
                    record_soft_hash(h_dst);
                }
            }
        } else {
            // 2009+ Green sidewall (Soft); if slick_green_2009, also convert Dry treads (CA/N/S) to smooth slicks.
            if (stv == mods::SoftTyreVisuals::slick_green_2009) {
                for (int b = 0; b < 3; ++b) {
                    const struct { const char* suf; bool is_normal; } kKinds[] = {
                        {"CA", false}, {"S", false}, {"N", true},
                    };
                    for (const auto& k : kKinds) {
                        char p[128];
                        snprintf(p, sizeof p, "Models/TextureSwaps/Wheels/Tred/Default_TyreTred_Dry_Blur%d_%s.gtf", b, k.suf);
                        const u32 h = mods::name_hash(p);
                        std::vector<u8> bytes;
                        if (read_wad_entry_bytes(f, tab, slot, repl, h, bytes) && gtf_make_slick_tred(bytes, k.is_normal)) {
                            mem_repl[h] = std::move(bytes);
                        }
                    }
                }
            }
            for (const char* maker : {"BS", "M"}) {
                for (int b = 0; b < 4; ++b) {
                    char dst_p[128], src_p[128];
                    snprintf(dst_p, sizeof dst_p,
                             "Models/TextureSwaps/Wheels/SideWalls/Default_SideWall_%s_Soft_Blur%d.gtf", maker, b);
                    snprintf(src_p, sizeof src_p,
                             "Models/TextureSwaps/Wheels/SideWalls/Default_SideWall_%s_Blur%d.gtf", maker, b);
                    const u32 h_dst = mods::name_hash(dst_p);
                    if (!repl.count(h_dst)) {
                        const u32 h_src = mods::name_hash(src_p);
                        std::vector<u8> bytes;
                        if (read_wad_entry_bytes(f, tab, slot, repl, h_src, bytes) && gtf_paint_green_sidewall(bytes)) {
                            mem_repl[h_dst] = std::move(bytes);
                            record_soft_hash(h_dst);
                        }
                    }
                }
            }
            // Also synthesize Soft green sidewalls for 0.9 custom tyre makers (<Name>_SideWall_Blur0..3.gtf).
            for (const auto& [h_src, p_src] : repl) {
                if (slot.count(h_src)) continue;  // skip stock/classic sidewalls
                const std::string fn = lower(PATH_STR(p_src.filename()));
                const size_t pos = fn.find("_sidewall_blur");
                if (pos == std::string::npos || fn.find("_soft_blur") != std::string::npos) continue;
                if (fn.size() != pos + 19 || fn.compare(fn.size() - 4, 4, ".gtf") != 0) continue;
                const char blur_ch = fn[pos + 14];
                if (blur_ch < '0' || blur_ch > '3') continue;
                const std::string dst_p = "Models/TextureSwaps/Wheels/SideWalls/" +
                                          fn.substr(0, pos + 9) + "_Soft_Blur" + blur_ch + ".gtf";
                const u32 h_dst = mods::name_hash(dst_p);
                if (!repl.count(h_dst) && !mem_repl.count(h_dst)) {
                    std::vector<u8> bytes;
                    if (read_wad_entry_bytes(f, tab, slot, repl, h_src, bytes) && gtf_paint_green_sidewall(bytes)) {
                        mem_repl[h_dst] = std::move(bytes);
                        record_soft_hash(h_dst);
                    }
                }
            }
        }
    }
    fclose(f);

    if (repl.empty() && mem_repl.empty() && studio_aliases.empty()) return nullptr;

    auto L = std::make_shared<WadLayout>();
    size_t n_new = studio_aliases.size();
    for (auto& [h, p] : repl)
        if (!slot.count(h)) n_new++;
    for (auto& [h, b] : mem_repl)
        if (!slot.count(h) && !repl.count(h)) n_new++;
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
    for (const auto& [h, src_i] : studio_aliases) {
        u8* e = &L->head[8 + next++ * 16];
        memcpy(e, &L->head[8 + src_i * 16], 16);
        put_be32(e, h);
    }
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
        L->added.push_back({off, sz, p, {}});
        off = align_up(off + sz);
    }
    for (auto& [h, bytes] : mem_repl) {
        const u64 sz = bytes.size();
        if (sz == 0 || sz >= 0xFFFFFFFFull) continue;
        auto s = slot.find(h);
        u8* e = &L->head[8 + (s != slot.end() ? s->second : next++) * 16];
        replaced += s != slot.end();
        put_be32(e, h);
        put_be32(e + 4, (u32)off);
        put_be32(e + 8, (u32)sz);
        put_be32(e + 12, (u32)sz);
        L->added.push_back({off, sz, {}, std::move(bytes)});
        off = align_up(off + sz);
    }
    L->total = off;
    if (L->total >= 0xFFFFFFFFull) {
        LOG_W("mods: %s would exceed 4 GB, left as is", host.c_str());
        return nullptr;
    }
    LOG_I("mods: %s: %zu entries replaced, %zu added%s", PATH_STR(stdfs::u8path(host).filename()).c_str(), replaced,
          L->added.size() - replaced,
          studio_aliases.empty() ? "" : (" (+ " + std::to_string(studio_aliases.size()) + " garage fallback aliases)").c_str());
    return L;
}

std::shared_ptr<const WadLayout> layout_for(const std::string& host) {
    const auto& ix = index();
    const std::string fname = lower(PATH_STR(stdfs::u8path(host).filename()));
    const auto w = ix.wads.find(fname);
    const auto stv = mods::soft_tyre_visuals();
    const bool need_soft = (stv == mods::SoftTyreVisuals::white_groove_2007 ||
                            stv == mods::SoftTyreVisuals::green_sidewall_2009 ||
                            stv == mods::SoftTyreVisuals::slick_green_2009) &&
                           (fname == "offline.wad" || fname == "stream.wad");
    if (w == ix.wads.end() && !need_soft) return nullptr;
    static std::mutex m;
    static std::unordered_map<std::string, std::shared_ptr<const WadLayout>> cache;
    std::lock_guard lk(m);
    auto c = cache.find(host);
    if (c != cache.end()) return c->second;
    static const std::map<u32, stdfs::path> kEmpty;
    return cache[host] = build_layout(host, w != ix.wads.end() ? w->second : kEmpty, fname);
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
                    got = (size_t)std::min<u64>(want, a.off + a.size - off);
                    if (!a.mem.empty()) {
                        memcpy(out + done, a.mem.data() + (off - a.off), got);
                    } else {
                        if (cur_i != i - 1) {
                            if (cur) fclose(cur);
                            cur = open_read(a.path);
                            cur_i = i - 1;
                        }
                        got = cur && seek(cur, off - a.off) ? fread(out + done, 1, got, cur) : 0;
                        if (!got) break;
                    }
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
// places score (the limit is in the code). Every user goes through here: race results, the "can still
// win the title" check (races left x (points(0) + points(1))). DATABASE/points.txt of the season pack replaces it:
// the points of 1st, 2nd, ... separated by spaces or commas, '#' starts a comment; up to 22 places.
static const std::vector<u32>& points_table() {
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
                if (v >= 0 && t.size() < 26) t.push_back((u32)v);
                p = end;
            }
        }
        fclose(f);
        std::string s;
        for (u32 v : t) s += " " + std::to_string(v);
        LOG_I("mods: points system from the season pack:%s", s.c_str());
        return t;
    }();
    return table;
}

bool points_hook(PPUContext& c) {
    const std::vector<u32>& table = points_table();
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

// The championship standings (career and World Championship) keep, per driver (23) and team (11), how often each of the 22
// positions was reached (u8, +0x1D28 / +0x1F7E, 22 per entry) and the points added up (drivers u8 +0x1F22, teams u16
// +0x1F68). 0x1CC4D8, which enters a race result, adds points for the first 8 places only, whatever points() says, and a
// driver's byte ends at 255 (18 races x 10 = 180 in the original, x 25 = 450). With a pack's points system the totals are
// therefore worked out from the position counts, which are complete and in the save too: the save's layout stays, and
// a season under way gets the points it missed. The stored totals are only refreshed (drivers cut at 255) for a game
// without the pack.
__attribute__((weak)) void sub_001CCAD0(PPUContext& __restrict c);
__attribute__((weak)) bool season_stats_active();

namespace {
constexpr u32 ST_DRIVER_COUNTS = 0x1D28, ST_DRIVER_POINTS = 0x1F22, ST_TEAM_POINTS = 0x1F68,
              ST_TEAM_COUNTS = 0x1F7E;
constexpr u32 DRIVER_LIST = 0x70A4F8, TEAM_LIST = 0x70A4FC;   // -> vector of record pointers: +4 begin, +8 end
constexpr u32 DRIVERS = 23, TEAMS_N = 11, PLACES = 22;

// the entry of the record whose id is at rec + id_off; 0 when there is none, as the game does
u32 record_index(u32 list, u32 id_off, u32 id) {
    const u32 vec = ld32(list), begin = ld32(vec + 4), end = ld32(vec + 8);
    for (u32 p = begin; p < end; p += 4)
        if (ld32(ld32(p) + id_off) == id) return (p - begin) / 4;
    return 0;
}

u32 standings_total(u32 counts, u32 entry) {
    const std::vector<u32>& table = points_table();
    u32 sum = 0;
    for (u32 pos = 0; pos < PLACES && pos < table.size(); pos++) sum += ld8(counts + entry * PLACES + pos) * table[pos];
    return sum;
}

void standings_refresh(u32 st) {
    for (u32 i = 0; i < DRIVERS; i++)
        st8(st + ST_DRIVER_POINTS + i, (u8)std::min<u32>(255, standings_total(st + ST_DRIVER_COUNTS, i)));
    for (u32 i = 0; i < TEAMS_N; i++)
        st16(st + ST_TEAM_POINTS + i * 2, (u16)standings_total(st + ST_TEAM_COUNTS, i));
}
}  // namespace

// 0x1CC818: a driver's championship points (r3 = standings, r4 -> driver id) -> r3
bool standings_driver_points_hook(PPUContext& c) {
    if (points_table().empty()) return false;
    const u32 st = (u32)c.r[3];
    c.r[3] = standings_total(st + ST_DRIVER_COUNTS, record_index(DRIVER_LIST, 0xD8, ld32((u32)c.r[4])));
    return true;
}

// 0x1CA5E0: a team's championship points (r3 = standings, r4 -> team id) -> r3
bool standings_team_points_hook(PPUContext& c) {
    if (points_table().empty()) return false;
    const u32 st = (u32)c.r[3];
    c.r[3] = standings_total(st + ST_TEAM_COUNTS, record_index(TEAM_LIST, 0x24, ld32((u32)c.r[4])));
    return true;
}

// 0x1D241C: std::sort of the driver ids r3..r4 by championship order (r6 = standings), comparison compiled in: points,
// then more wins, more second places ..., then 0x1CCAD0 (the order of entry). Its one caller, 0x1CCDD0, sorts the teams
// right after it (0x1CBD4C, by the u16 totals), so those are refreshed here as well.
bool standings_sort_hook(PPUContext& c) {
    if (season_stats_active && season_stats_active()) return false;
    if (points_table().empty() || !sub_001CCAD0) return false;
    const u32 begin = (u32)c.r[3], n = ((u32)c.r[4] - begin) / 4, st = (u32)c.r[6];
    standings_refresh(st);
    struct Row {
        u32 id, ea, points, counts;   // ea = the id's place in the unsorted array, for 0x1CCAD0
    };
    std::vector<Row> rows;
    for (u32 i = 0; i < n; i++) {
        const u32 ea = begin + i * 4, id = ld32(ea), entry = record_index(DRIVER_LIST, 0xD8, id);
        rows.push_back({id, ea, standings_total(st + ST_DRIVER_COUNTS, entry), st + ST_DRIVER_COUNTS + entry * PLACES});
    }
    const u64 lr = c.lr;
    const u32 fn = c.cur_fn;
    auto before = [&](const Row& a, const Row& b) {
        if (a.points != b.points) return a.points > b.points;
        if (const int d = memcmp(gmem(a.counts), gmem(b.counts), PLACES)) return d > 0;
        c.r[3] = st;
        c.r[4] = a.ea;
        c.r[5] = b.ea;
        sub_001CCAD0(c);
        return (u32)c.r[3] != 0;
    };
    // (insertion sort: 0x1CCAD0 says "before" both ways for two drivers without an entry, which std::sort may not get)
    for (size_t i = 1; i < rows.size(); i++)
        for (size_t k = i; k > 0 && before(rows[k], rows[k - 1]); k--) std::swap(rows[k], rows[k - 1]);
    c.lr = lr;
    c.cur_fn = fn;
    std::string s;
    for (u32 i = 0; i < n; i++) {
        st32(begin + i * 4, rows[i].id);
        s += " " + std::to_string(rows[i].points);
    }
    LOG_I("mods: championship standings, points in order:%s", s.c_str());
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

// DATABASE/engines.txt (season_pack.py build, from engines.json): "<team id> <onboard set> <outside set>" lines, '#'
// starts a comment: the engine sound a team's cars use (runtime/lineup.cpp). Older packs: "<team id> <engine number>".
const std::map<std::string, mods::EngineSound>& mods::engine_values() {
    static const std::map<std::string, EngineSound> v = [] {
        std::map<std::string, EngineSound> e;
        stdfs::path root = season_pack_root();
        FILE* f = root.empty() ? nullptr : open_read(root / "DATABASE" / "engines.txt");
        if (!f) return e;
        char line[512];
        while (fgets(line, sizeof line, f)) {
            if (char* h = strchr(line, '#')) *h = 0;
            char id[128], on[128], out[128];
            const int n = sscanf(line, "%127s %127s %127s", id, on, out);
            if (n == 3) e[id] = {on, out, -1};
            else if (n == 2 && isdigit((unsigned char)on[0])) e[id] = {"", "", atoi(on)};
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

mods::SoftTyreVisuals mods::soft_tyre_visuals() {
    static const SoftTyreVisuals mode = [] {
        const char* e = getenv("F1CE_SOFT_TYRE_VISUALS");
        if (!e || !*e) return SoftTyreVisuals::off;
        const std::string s = lower(e);
        if (s == "0" || s == "off" || s == "original") return SoftTyreVisuals::off;
        if (s == "pack" || s == "custom") {
            LOG_I("soft tyre visuals: enabled (custom from season pack)");
            return SoftTyreVisuals::pack;
        }
        if (s == "2007" || s == "white" || s == "groove") {
            LOG_I("soft tyre visuals: enabled (2007-08 white groove preset)");
            return SoftTyreVisuals::white_groove_2007;
        }
        if (s == "2009_slick" || s == "slick" || s == "slick_2009") {
            LOG_I("soft tyre visuals: enabled (2009+ slicks + green sidewall preset)");
            return SoftTyreVisuals::slick_green_2009;
        }
        if (s == "2009" || s == "green" || s == "sidewall") {
            LOG_I("soft tyre visuals: enabled (2009+ green sidewall preset)");
            return SoftTyreVisuals::green_sidewall_2009;
        }
        return SoftTyreVisuals::off;
    }();
    return mode;
}

bool mods::has_soft_tyre_entry(u32 hash) {
    if (soft_tyre_visuals() == SoftTyreVisuals::off) return false;
    {
        std::lock_guard lk(g_soft_hashes_mu);
        if (g_soft_hashes.count(hash)) return true;
    }
    const auto& ix = index();
    for (const char* wad_name : {"offline.wad", "stream.wad"}) {
        auto wit = ix.wads.find(wad_name);
        if (wit != ix.wads.end() && wit->second.count(hash)) return true;
    }
    return false;
}

const std::map<u32, std::string>& mods::driver_names() {
    static const std::map<u32, std::string> v = [] {
        std::map<u32, std::string> names;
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
        if (ent_path.empty()) return names;
        FILE* f = open_read(ent_path);
        if (!f) return names;
        fseek(f, 0, SEEK_END);
        long fsz = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (fsz < 12 || fsz > 16 * 1024 * 1024) { fclose(f); return names; }
        std::vector<u8> buf((size_t)fsz);
        if (fread(buf.data(), 1, buf.size(), f) != buf.size()) { fclose(f); return names; }
        fclose(f);
        auto rd32 = [&](size_t o) -> u32 {
            return ((u32)buf[o] << 24) | ((u32)buf[o + 1] << 16) | ((u32)buf[o + 2] << 8) | (u32)buf[o + 3];
        };
        auto read_pool_ascii = [&](size_t pool_start, u32 pool_sz, u32 off) -> std::string {
            if (off >= pool_sz) return {};
            std::string s;
            for (u32 k = off; k < pool_sz && buf[pool_start + k] != 0 && s.size() < 20; ++k) {
                const u8 b = buf[pool_start + k];
                if (b >= 0x20 && b < 0x7F) {
                    s.push_back((char)b);
                } else if (b == 0xC3 && k + 1 < pool_sz) {
                    // Fold common UTF-8 Latin-1 accents (Räikkönen -> Raikkonen, Pérez -> Perez, etc.)
                    const u8 c2 = buf[pool_start + ++k];
                    if (c2 >= 0x80 && c2 <= 0x85) s.push_back('A');
                    else if (c2 >= 0x88 && c2 <= 0x8B) s.push_back('E');
                    else if (c2 >= 0x8C && c2 <= 0x8F) s.push_back('I');
                    else if (c2 >= 0x92 && c2 <= 0x96) s.push_back('O');
                    else if (c2 >= 0x99 && c2 <= 0x9C) s.push_back('U');
                    else if (c2 >= 0xA0 && c2 <= 0xA5) s.push_back('a');
                    else if (c2 >= 0xA8 && c2 <= 0xAB) s.push_back('e');
                    else if (c2 >= 0xAC && c2 <= 0xAF) s.push_back('i');
                    else if (c2 >= 0xB2 && c2 <= 0xB6) s.push_back('o');
                    else if (c2 >= 0xB9 && c2 <= 0xBC) s.push_back('u');
                    else if (c2 == 0xA7) s.push_back('c');
                    else if (c2 == 0xB1) s.push_back('n');
                }
            }
            return s;
        };
        const u32 rec_sz = rd32(4);
        const u32 count = rd32(8);
        if (rec_sz < 36 || rec_sz > 4096 || count > 256) return names;
        struct RawDrv { u32 id_hash; std::string first, last; };
        std::vector<RawDrv> raw;
        std::unordered_map<std::string, int> last_cnt;
        size_t pos = 12;
        for (u32 i = 0; i < count; ++i) {
            if (pos + rec_sz + 12 > buf.size()) break;
            const u32 id_hash = rd32(pos);
            const u32 first_off = rd32(pos + 3 * 4);
            const u32 last_off  = rd32(pos + 4 * 4);
            const u32 pool_sz = rd32(pos + rec_sz);
            const size_t pool_start = pos + rec_sz + 4;
            if (pool_start + pool_sz + 8 > buf.size()) break;
            if (id_hash != 0xA006D293u) {
                std::string fn = read_pool_ascii(pool_start, pool_sz, first_off);
                std::string ln = read_pool_ascii(pool_start, pool_sz, last_off);
                if (ln.size() >= 2) {
                    last_cnt[lower(ln)]++;
                    raw.push_back({id_hash, std::move(fn), std::move(ln)});
                }
            }
            pos = pool_start + pool_sz + 8;
        }
        for (const auto& r : raw) {
            if (last_cnt[lower(r.last)] > 1 && !r.first.empty())
                names[r.id_hash] = std::string(1, r.first[0]) + " " + r.last;
            else
                names[r.id_hash] = r.last;
        }
        return names;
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
