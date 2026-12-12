// The game's graphics memory: texture, vertex and index surfaces live in RSX local memory (the PS3's 256 MB of VRAM) or
// in main memory the RSX reads through its IO map. 0x4F0758 (surface, size, align, location: 0 = local, else main;
// textures from 0x4F377C, vertex / index buffers from 0x4F1AA4 / 0x4F1C38) takes them from one of two offset heaps
// (0x52C32C):
//   0x4EEC20 -> 0x52D420  local (0xF900000 at 0xC0000000): heap [TOC+20884], free bytes at gfx+80 (gfx = [TOC+19716]),
//                         RSX offset = EA - 0xC0000000
//   0x4EEADC -> 0x52D47C  mapped main (the IO area, 0x4600000 at 0x31200000 less the command buffer): heap
//                         [TOC+20876], free bytes at gfx+76, RSX offset from the EA through libgcm's offset table
// When a heap is full, both call the out-of-memory callback [gfx+112] (it waits at cellGcmSetFlip: the race-load hang)
// and return NULL (the write at 0 in memcpy 0x4DD724). A season pack of 2048x2048 cars at Silverstone left 11 MB of the
// main heap and 6.5 MB of the local heap free (2026-12-12); the next race load ran out. On the PC both kinds are guest
// memory the renderer uploads the same way, so:
//  - the main heap is made F1CE_GFX_MAIN_EXTRA_MB (default 128) bigger at boot: the heaps are made once by 0x52D504
//    (main ea, main size, local ea, local size, ...); new memory (mem::GFX_EXTRA) is mapped at the IO offsets right
//    after the IO area, entered in the offset table, and the heap's size grows by as much. The heap is contiguous in IO
//    offsets but not in EA (the IO area ends at 0x35800000), so a 128-byte block is kept taken at the seam: a texture
//    across it was written by the CPU past the IO area, over the game's objects (stream reader crash in 0x31728 after
//    a long session). The heap stays where it was: the report buffer the game takes from it first must keep an IO
//    offset under 16 MB (GET_REPORT has 24 bits; a heap moved whole to the new memory lost every occlusion report,
//    and with them the HDR exposure). IO offsets must stay below 256 MB (the free 0x52D720 drops IO pages over 0xFF).
//  - a surface that would leave its heap with less than F1CE_GFX_RESERVE_MB (default 32) free is taken from the other
//    heap (F1CE_GFX_SPILL=0: off), for the three surface makers that record the location they asked for and take the
//    RSX offset and the free from it (kSites: textures, vertex and index buffers). The other direct callers of the two
//    allocators (render targets and such) keep their heap; the reserve is left for them.
//  - the game's two frame command lists (one block of 2 x 0x519000 at 0x4EF528, the main heap's first) get
//    F1CE_GFX_CMDLIST_X (default 3) times the room and are put in the new memory: the IO area's part is held while
//    they are taken (the report buffer after them must stay under IO 16 MB). The lists have no overflow callback: an
//    F1TV replay at the Nurburgring with car LOD 0 and a season pack overran 5.2 MB (NULL callback read in 0x52E160;
//    a grid frame with LOD 0 + the 2007 pack uses 3.5 MB).
// F1CE_GFXMEM_LOG=1 logs the free bytes of both heaps every 2 s (and the bytes asked per caller).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "kernel.h"

u32 gcm_map_more(u32 ea, u32 size);   // hle_gcm.cpp
u32 gcm_ea_to_io(u32 ea);

namespace {
constexpr u32 kToc = 0x0070F138;
constexpr u32 kGfx = kToc + 19716;     // -> graphics memory state: free bytes +76 main, +80 local
constexpr u32 kTable = kToc + 20892;   // -> offset table: +0x30 EA page -> IO page, +0x2030 IO page -> EA page (u16)
constexpr u32 kAlloc[2] = {0x52D420, 0x52D47C};   // [main] (size, align) -> EA or 0, no out-of-memory callback
constexpr u32 kFree[2] = {0x52D25C, 0x52D6DC};    // [main] (EA)

// the callers that record where a surface is and take its RSX offset (and later its free) from that record: return
// address of the 0x4EEADC / 0x4EEC20 call, and whether the location is r30 (0x4F0758, stored at surface+7) or the word
// at [r31 + 12] (0x4F11C0 / 0x4F134C, buffers; freed by 0x4F10F4 / 0x4F0E4C from that word)
struct Site { u32 ret_main, ret_local; bool in_r30; };
constexpr Site kSites[] = {{0x4F0800, 0x4F0790, true}, {0x4F12D0, 0x4F126C, false}, {0x4F145C, 0x4F13F8, false}};

const bool g_log = getenv("F1CE_GFXMEM_LOG") != nullptr;
const bool g_trace = getenv("F1CE_GFXMEM_TRACE") != nullptr;
const bool g_spill = !(getenv("F1CE_GFX_SPILL") && atoi(getenv("F1CE_GFX_SPILL")) == 0);
// what a surface leaves free in its heap, for the callers that cannot move (render targets, the ones not in kSites):
// a texture that would leave less goes to the other heap. Spilling only when a heap was full came too late: the
// textures filled the local heap, then a 1 MB buffer of 0x14E4F0 found no room (write at 8).
const u32 g_reserve =
    (u32)std::clamp(getenv("F1CE_GFX_RESERVE_MB") ? atoi(getenv("F1CE_GFX_RESERVE_MB")) : 32, 0, 64) << 20;
u32 g_extra = 0;                 // bytes added to the main heap
u32 g_heap_ea = 0, g_heap_size = 0;   // the game's main heap (the IO area's part)
u32 g_hold = 0;                       // the IO area's part, held while the command lists are taken

u32 extra_bytes() {
    const char* v = getenv("F1CE_GFX_MAIN_EXTRA_MB");
    return (u32)std::clamp(v ? atoi(v) : 128, 0, (int)(mem::GFX_EXTRA_SIZE >> 20)) << 20;
}

// a heap function called with the caller's registers kept
u32 heap_call(PPUContext& c, u32 fn, u32 a, u32 b) {
    const PPUContext saved = c;
    c.r[3] = a;
    c.r[4] = b;
    c.r[2] = kToc;
    call_indirect(c, fn);
    const u32 r = (u32)c.r[3];
    c = saved;
    return r;
}
u32 heap_alloc(PPUContext& c, bool main, u32 size, u32 align) { return heap_call(c, kAlloc[main], size, align); }
// whether the heap has a free block of that size (taken and given back)
bool heap_fits(PPUContext& c, bool main, u32 size, u32 align) {
    const u32 ea = heap_alloc(c, main, size, align);
    if (ea) heap_call(c, kFree[main], ea, 0);
    return ea != 0;
}

// F1CE_GFXMEM_LOG: bytes asked of each heap per caller (return address), frees not counted
struct Asked { u32 ret; u64 bytes; u32 n; };
Asked g_asked[2][16];
void count_asked(bool main, u32 ret, u32 size) {
    for (Asked& a : g_asked[main])
        if (a.ret == ret || !a.ret) {
            a.ret = ret;
            a.bytes += size;
            a.n++;
            return;
        }
}

// 0x4EEADC / 0x4EEC20 for a surface whose caller records its location: its own heap, else the other one
bool surface_alloc(PPUContext& c, bool main) {
    if (g_online_image) return false;
    if (g_log) count_asked(main, (u32)c.lr, (u32)c.r[3]);
    if (!g_spill) return false;
    const Site* site = nullptr;
    static const u32 sites = getenv("F1CE_GFX_SPILL_SITES") ? (u32)atoi(getenv("F1CE_GFX_SPILL_SITES")) : 7;
    for (u32 i = 0; i < 3; i++)
        if ((sites >> i & 1) && (u32)c.lr == (main ? kSites[i].ret_main : kSites[i].ret_local)) site = &kSites[i];
    if (!site) return false;
    const u32 size = (u32)c.r[3], align = (u32)c.r[4];
    // its own heap with the reserve left, else the other one with the reserve, else whichever has room
    bool in_main = main;
    static const bool all_main = getenv("F1CE_GFX_SPILL_TEST") != nullptr;   // test: every local surface of kSites in main
    if (all_main && !main ? heap_fits(c, true, size + g_reserve, align)
                          : !heap_fits(c, main, size + g_reserve, align) && heap_fits(c, !main, size + g_reserve, align))
        in_main = !main;
    u32 ea = heap_alloc(c, in_main, size, align);
    if (!ea) ea = heap_alloc(c, in_main = !in_main, size, align);
    if (!ea) return false;   // both full: the game's own path (out-of-memory callback)
    if (in_main != main) {
        if (site->in_r30) c.r[30] = in_main ? 1 : 0;
        else st32((u32)c.r[31] + 12, in_main ? 1 : 0);
        static u32 count[2];
        if (++count[main] <= 10 || g_log)
            LOG_I("gfx memory: %s heap short, a %u KB surface taken from the %s heap (%u so far)", main ? "main" : "local",
                  size >> 10, in_main ? "main" : "local", count[main]);
    }
    if (g_trace) LOG_I("gfx memory: %s %x align %x -> %08x", main ? "main" : "local", size, align, ea);
    const u32 counter = ld32(kGfx) + (in_main ? 76 : 80);
    st32(counter, ld32(counter) - size);
    c.r[3] = ea;
    return true;
}
}  // namespace

bool gfx_main_alloc_hook(PPUContext& c) { return surface_alloc(c, true); }     // 0x4EEADC
bool gfx_local_alloc_hook(PPUContext& c) { return surface_alloc(c, false); }   // 0x4EEC20

// 0x52D504: the two surface heaps are made
bool gfx_pool_setup_hook(PPUContext& c) {
    if (g_online_image) return false;
    const u32 main_ea = (u32)c.r[3], main_size = (u32)c.r[4], extra = extra_bytes();
    LOG_I("gfx memory: mapped main heap %08x + %x, local heap %08x + %x", main_ea, main_size, (u32)c.r[5], (u32)c.r[6]);
    if (!extra) return false;
    const u32 end = gcm_ea_to_io(main_ea) + main_size;   // the heap's IO offsets end at the IO area's end
    mem::commit_gfx_extra(extra);
    const u32 io = gcm_map_more(mem::GFX_EXTRA, extra);
    if (io != end || io + extra > 0x0F000000) {
        LOG_W("gfx memory: main heap not extended (heap ends at IO %08x, more memory mapped at %08x)", end, io);
        return false;
    }
    const u32 t = ld32(kTable);
    for (u32 o = 0; o < extra; o += 0x100000) {
        st16(t + 0x2030 + 2 * ((io + o) >> 20), (u16)((mem::GFX_EXTRA + o) >> 20));
        st16(t + 0x30 + 2 * ((mem::GFX_EXTRA + o) >> 20), (u16)((io + o) >> 20));
    }
    c.r[4] = main_size + extra;
    g_extra = extra;
    g_heap_ea = main_ea;
    g_heap_size = main_size;
    LOG_I("gfx memory: main heap +%u MB (%08x mapped at IO %08x)", extra >> 20, mem::GFX_EXTRA, io);
    return false;
}

// 0x4EF4F0: 0x4EF390 has set both heaps' free bytes (the main one from its own copy of the size). Test aid:
// F1CE_GFX_HOLD_MAIN_MB / F1CE_GFX_HOLD_LOCAL_MB keep that much of a heap taken from the start (local: the surfaces
// are taken from the main heap)
void gfx_pool_counter_probe(PPUContext& c) {
    if (g_online_image) return;
    if (g_extra) {
        const u32 counter = ld32(kGfx) + 76;
        st32(counter, ld32(counter) - 0x80 + g_extra);
        // the seam guard: with the IO area's part taken, the next block is the first of the new memory; then the IO
        // area's part is given back (the heap is still empty here: 0x4EF390 takes its first block right after)
        const u32 old = heap_alloc(c, true, g_heap_size, 0x80);
        const u32 guard = heap_alloc(c, true, 0x80, 0x80);
        if (old) heap_call(c, kFree[1], old, 0);
        if (old != g_heap_ea || guard != mem::GFX_EXTRA)
            fatal("gfx memory: seam guard not placed (IO area block %08x, guard %08x)", old, guard);
        LOG_I("gfx memory: seam guard at %08x", guard);
    }
    for (bool main : {true, false}) {
        const char* v = getenv(main ? "F1CE_GFX_HOLD_MAIN_MB" : "F1CE_GFX_HOLD_LOCAL_MB");
        const u32 bytes = v ? (u32)atoi(v) << 20 : 0;
        if (!bytes) continue;
        const u32 ea = heap_alloc(c, main, bytes, 0x80);
        if (ea) st32(ld32(kGfx) + (main ? 76 : 80), ld32(ld32(kGfx) + (main ? 76 : 80)) - bytes);
        LOG_W("gfx memory: test hold of %u MB of the %s heap: %08x", bytes >> 20, main ? "main" : "local", ea);
    }
}

// 0x4EF8C8: 0x4EF390 has taken its first main block ([r24+16] bytes, 0x30080) and takes the command lists next:
// [r24+20] bytes each, both in one block (0x4EF8F0). They get more room, and the IO area's part is held meanwhile.
void gfx_cmdlist_size_probe(PPUContext& c) {
    if (g_online_image || !g_extra) return;
    const u32 cfg = (u32)c.r[24], list = ld32(cfg + 20);
    const char* x = getenv("F1CE_GFX_CMDLIST_X");
    const u32 times = (u32)std::clamp(x ? atoi(x) : 3, 1, 4);
    if (list != 0x519000 || times == 1) {
        LOG_W("gfx memory: command lists left as they are (%x bytes each)", list);
        return;
    }
    st32(cfg + 20, list * times);
    g_hold = heap_alloc(c, true, g_heap_size - 0x40000, 0x80);   // (less the first block, with room for alignment)
}
// 0x4EF8F4: the command lists' block is taken (r3); the IO area's part is given back
void gfx_cmdlist_probe(PPUContext& c) {
    if (g_online_image || !g_hold) return;
    const u32 lists = (u32)c.r[3];
    heap_call(c, kFree[1], g_hold, 0);
    g_hold = 0;
    LOG_I("gfx memory: command lists at %08x, 2 x %u KB", lists, ld32((u32)c.r[24] + 20) >> 10);
}

// F1CE_GFXMEM_LOG=1: the free bytes of both heaps every 2 s and their lowest values (called at each flip)
void gfxmem_flip() {
    if (!g_log || g_online_image) return;
    static u32 low_main = ~0u, low_local = ~0u;
    static u64 next = 0;
    const u32 gfx = ld32(kGfx);
    if (!gfx) return;
    const u32 main_free = ld32(gfx + 76), local_free = ld32(gfx + 80);
    low_main = std::min(low_main, main_free);
    low_local = std::min(low_local, local_free);
    // the game's frame command list (begin, end, current; no overflow callback): its use at the flip
    static u32 list_peak = 0;
    const u32 ctx = 0x10C3E1AC, used = ld32(ctx + 8) - ld32(ctx + 0);
    list_peak = std::max(list_peak, used);
    const u64 now = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch()).count();
    if (now < next) return;
    next = now + 2000;
    LOG_I("gfx memory: main free %.1f MB (lowest %.1f), local free %.1f MB (lowest %.1f)", main_free / 1048576.0,
          low_main / 1048576.0, local_free / 1048576.0, low_local / 1048576.0);
    LOG_I("gfx memory: command list %08x..%08x, current %08x, callback %08x, peak use %u KB of %u KB", ld32(ctx),
          ld32(ctx + 4), ld32(ctx + 8), ld32(ctx + 12), list_peak >> 10, (ld32(ctx + 4) - ld32(ctx)) >> 10);
    for (int m = 1; m >= 0; m--) {
        std::string t;
        char b[64];
        for (const Asked& a : g_asked[m])
            if (a.ret) {
                snprintf(b, sizeof(b), " %x: %.1f MB / %u", a.ret, a.bytes / 1048576.0, a.n);
                t += b;
            }
        if (!t.empty()) LOG_I("gfx memory: asked of the %s heap by caller:%s", m ? "main" : "local", t.c_str());
    }
}
