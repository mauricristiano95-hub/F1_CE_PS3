## Progress log

**2026-10-20** – Toolchain set up (llvm-mingw, zig, CMake, Ninja, JDK 21, Ghidra). Ghidra decompilation of
the whole executable. PPU → C++ translator with jump-table resolution. Runtime with LV2 syscalls and HLE.
First Windows build: the game runs `main`, initialises memory/SPURS/GCM, loads `offline.wad` and audio
banks, then waits for SPU work.

**2026-10-21**
- SPU interpreter (about 200 instructions, MFC DMA, atomics, events, decrementer, mailboxes).
- Host SPURS kernel, with the kernel/policy-module interface derived from the game's own SPU code:
  SPURS instance address, current workload id, exit and poll services, ready counts in the first line
  of the SPURS instance.
- Fixes found through the SPU code: MFC list stall-and-notify, SPU interrupts (E/D bits of indirect
  branches, vector at LS 0), missing `orx` instruction. The audio workload now completes its jobs and
  the main thread runs the game loop.
- SDL3 window/input/audio, then the OpenGL renderer: surfaces as FBOs, vertex arrays and indexed
  draws with primitive restart, vertex/fragment program translation, textures (ARGB, DXT, swizzled),
  blending, depth, alpha test, viewport with bottom-left window origin.
- Fixed `CellPadInfo` layout (arrays sized for 127 pads): the game now detects the controller.
- Scripted input and frame dumps for automated tests. The frontend renders: language selection,
  "Press Start", "Manage Profiles"; the game loads engine sounds, menu music and the intro video.
- Fixed a double vertical flip when presenting to the window.
- Blocked at profile creation: `cellSaveDataListSave` is not implemented yet.

**2026-10-22** – 3D rendering of the profile-creation screen (garage with the driver):
- Fragment programs: condition codes (set/test, conditional writes, conditional KIL), depth export
  (`gl_FragDepth` from R1.z), and the FOGC input computed from FOG_MODE/FOG_PARAMS as on RSX. The
  fog factor was 0, so every lit pixel collapsed to the fog colour (black screen).
- Shadow maps: depth-compare order fixed (reference FUNC stored depth); a zeta buffer sampled with a
  colour format returns its depth bits as A8R8G8B8.
- 2D engines: NV308A inline transfers (the game patches fragment-program constants in video memory
  this way; POINT is method 0x304) and NV0039 memory copies, including copies of render targets.
- New debug tools: per-instruction register output for one shader, surface dumps around a draw,
  parallel test runs.
- Later the same day: profile creation works with the existing save-data HLE; Single Player → Quick
  Race loads Silverstone. Fixed on the way:
  - jump tables whose bound check is not the nearest `cmplwi` (the index register is now tracked):
    a 9-way switch was cut to 2 cases and the game called an unknown address while loading a track;
  - `_cellSpursQueueInitialize` / `_cellSpursEventFlagInitialize` take (spurs, taskset, object, ...);
  - SPURS tasks now run (task ELF loaded at LS 0x3000, SPURS EA at LS 0x1C0, exit through the table
    at [LS 0x2FB8] + 0xC4), and queues/event flags live in guest memory with the layout the game's
    task-side library uses (derived from its SPU code), so PPU pushes reach the tasks and their event
    bits reach the PPU.
  - The race renders (cockpit, start lights, HUD, opponents) but runs at a few frames per second.
- `tools/spu_elf.py <vaddr>` extracts and disassembles an SPU ELF embedded in the executable.
- Race rendering work: texture mip chains, unnormalized texture coordinates (format bit 0x40), vertex
  texture fetch (VP opcode TXL, float textures on vertex units 0x0900+), vertex-program condition codes,
  and the command-buffer callback now also waits for return addresses of RSX CALLs (the PPU overwrote
  commands still to be executed when the RSX lagged behind). Still open: wrong geometry/streaks from
  the programs that use vertex textures, dark image, car/helmet textures, sky, crowd.
- **2026-10-23** – Race scene: vertex-attribute instancing (frequency field of the attribute format +
  FREQUENCY_DIVIDER_OPERATION 0x1FC0: `index % freq` or `index / freq`) makes the crowd billboards appear and
  removes the streaks over the sky; SPU single-precision semantics (no inf/NaN: results saturate,
  denormals flushed); at most one frame of PPU lead over the renderer (`F1CE_MAX_FRAMES_AHEAD`).
  Car bodies still show only reflections: their fragment programs are rebuilt every frame by an SPU job
  (template + patch list, DMA into video memory) and the ambient/sun constants arrive as zero; the source
  of those values is not found yet. Debug aids: `F1CE_PROG_ID`, `F1CE_SKIP_PROG`, `F1CE_SKIP_VTEX`,
  `F1CE_WATCH_FP`, `F1CE_SPU_LS_WATCH`, `F1CE_WATCH_HISTORY`, `F1CE_WATCH_DUMP_LS`, `F1CE_WATCH_MEM_SIZE`.
- Car lighting investigation (2026-10-23, continued): the car fragment programs are assembled by an SPU job
  that patches each constant component by component from per-instance material parameters (84-byte entries,
  copied by PPU function 0x446354 from the material definition); the ambient/sun entries of the cars are zero
  in main memory and nothing updates them during the race. Fixed on the way: MFC list elements smaller than
  16 bytes land at `list LSA | (EA & 15)` and the list LSA advances by max(size, 16) rounded to a quadword.
  New aids: `F1CE_LS_WRITERS`, `F1CE_SPU_PC_LOG` (+ `_R3` filter), `F1CE_AUTO_WATCH`.
- **Cars lit (2026-10-23):** the per-car sun factor comes from a 32x1 A8R8G8B8 render target that the game
  draws in *main memory* and reads back on the PPU (function 0x2FA404, table at the target's address); the
  renderer skipped colour buffers outside local memory. Main-memory colour targets are now rendered and
  written back to guest memory after every draw and clear. Chain found with the new tools: car fragment
  program -> SPU patch job -> per-frame PPU lighting block (0x3094E0: sun colour x per-car factor) -> lookup
  table filled by the GPU. Shader parameter names are hashed as `~crc32(name)`.
- `tools/race_test.sh <name>`: Quick Race test that exits 10 s after the race scene appears
  (`F1CE_QUIT_AFTER_3D`), about 60-70 s per run.
- **Speed (2026-10-23):** the race went from ~2 to ~27 fps on a 6-core Ryzen 5 5600G.
  - SPU: decoded blocks are cached per 128-byte LS line (content-aware invalidation, up to 8 variants per address
    for job code swapped in by DMA), and blocks recorded in play are translated ahead of time into C++
    (`tools/spu_aot.py`). Linked blocks form clusters (one function with direct jumps, validated once by a hash
    of its words). Clusters with loops or long blocks keep the SPU registers in host registers (`SpuLocal`).
    SPURS task contexts are reused per ELF; the reservation lock is striped per 128-byte line; DMA counters
    no longer share a cache line with the dispatcher.
  - Renderer: textures, vertex data and index lists are cached with content hashes (static data is re-checked
    every few frames); GL state, render target, program, uniforms and vertex-buffer bindings are only sent when
    they change; vertex-program constants are uploaded by changed range; render targets that alternate sizes
    at one address are kept instead of reallocated; unused buffers are evicted. Cache entries carry their full
    identity, because a colliding key on a static entry drew another mesh's data (stretched triangles).
  - Now the PPU, SPUs and renderer are all close to their limits: the main thread still waits on SPU jobs
    for about 40% of the frame, and the renderer spends ~15 ms per frame in vertex setup.
- **Flicker fixed (2026-10-23):** splash screens and menus flickered. Both came from the "static data" shortcut of
  the renderer caches (data unchanged for 60 frames was re-checked only every 8-16 frames): the splash quads live
  in a small vertex ring buffer rewritten after a long pause, and the menu background is a video whose YUV planes
  (linear textures) the decoder rewrites. The shortcut now applies only to vertex ranges over 64 KB and to
  swizzled/compressed textures. Vertex and index data seen for the first time is streamed instead of getting
  its own GL buffer (dynamic data sits at a new ring-buffer address every frame); a buffer is made when the same
  data comes back in a later frame. Race: ~27-29 fps.
- **Comparison with RPCS3 screenshots (2026-10-23):**
  - Race scene: the shadow-map test was inverted. RSX texture depth compare is "stored FUNC reference"; we used
    GL's "reference FUNC stored", so with the game's GEQUAL the player car sat in its own shadow and lost the sun
    term: washed-out car, faint decals, dark image. Now the car, asphalt and shadows match the reference.
  - Quick Race menu: the driver portrait (DXT5) is loaded into memory where the menu video used to be rendered,
    and the renderer kept sampling the old render target. Compressed textures now always come from memory.
  - Colour targets in B8 format (one byte per pixel, used by the glare pass) are kept as RGBA; a B8 texture read
    of such a target returns its blue channel.
  - New debug aids: `F1CE_TRACE_DUMP=<from>,<to>` (target after each draw in that range), `F1CE_DUMP_TEX_PROG=<prog>`
    (textures of that program's draws), `F1CE_TRACE_FC=<prog>` (its fragment constants), `F1CE_FP_STOP=<i>:f`
    (fog factor), target size and pitch in the draw trace.
- **Second RPCS3 comparison (2026-10-24):**
  - Title screen: the logo image is loaded where the menu video used to be rendered (uncompressed this time).
    Each local-memory render target now keeps a sampled fingerprint of its guest memory from when it was last
    rendered; if the CPU has rewritten that memory since, the texture comes from memory.
  - Texture sampling state was ignored: TEXTURE_FILTER bits 0-12 hold a signed LOD bias (the game uses -1.5),
    bits 16-19/24-27 the min/mag filters, CONTROL0 the anisotropy and min/max LOD. Car liveries and tyres are now
    as sharp as in RPCS3. Textures addressed in texels (format bit 0x40, e.g. the crowd's G8B8 data table) keep
    linear filtering: nearest sampling at integer texel coordinates made the crowd disappear (probably the reason
    RPCS3 shows no spectators).
  - Occlusion queries: ZPASS_PIXEL_CNT reports (SET_ZPASS_PIXEL_COUNT_ENABLE 0x1D7C, CLEAR_REPORT_VALUE 0x17C8,
    GET_REPORT type 1) are GL samples-passed queries, written into the report at the next flip. They returned 0;
    with real counts the game selects more detailed car/driver models.
  - Still different from RPCS3: cockpit side panels and mirrors look light grey (strong sky reflection from the
    256x256 environment map) where RPCS3 shows them dark and glossy. The tone-mapping exposure is a fixed 0.359.
    It is not the cause on its own: an exposure of 1.0 matches the stands but overexposes the barrier and helmet.
  - Tools: `tools/img_compare.py` (mean colour of regions against a reference screenshot),
    `tools/img_side_by_side.py` (stacked crops), `F1CE_FC_LOG=<fp offset>`, `F1CE_SCAN_FLOAT=<value>`,
    `F1CE_WB_LOCAL=1` (experiment: write small local render targets back to guest memory), FP hash in the
    program log.
- **Race crash, loading, motion blur (2026-10-24):**
  - Crash about 20 s into a race: a jump table (0x119D9C, 6 entries) was cut to 3 entries because the bound came from
    an unrelated `cmplwi` (its index is set by `li` in each path); case 3 fell into an indirect call to 0x11A624 and
    the game stopped. A bound now counts only when the compare is on the index register; otherwise the table is
    read up to the first entry that leaves the function. A 4-minute race now runs to the finish.
  - The watchdog diagnostics could fault on a racy pointer (fixed); scripted pad presses now report full pressure
    (the throttle is the pressure of cross), and `tools/race_test.sh` takes `DRIVE=1` (throttle held for the race),
    `TIMEOUT=<s>` and the `t:button:duration` input syntax.
  - White screen after loading: on the first frames of a scene the renderer linked ~110-220 GL programs (~50-110 ms
    each in the AMD driver) on the render thread, so nothing was presented for up to 25 s; a long stall like this also
    let the RSX run into a command list that was not ready (FIFO fault). Programs are now linked on a background
    thread with a shared GL context (draws that need them are skipped for those frames) and stored in
    `build-win/shader_cache/` (`glProgramBinary`), so later runs load them in ~1 ms each.
  - Motion blur everywhere: the motion-blur pass reads a depth-only render target (0x02F20000) that also has an
    unwritten colour surface at its offset; the renderer took the colour one. A colour and a depth surface at the
    same offset are now told apart by which one was written last. TEXTURE_CONTROL1 channel remaps are applied for
    A8R8G8B8/B8 data and render targets (one texture uses an ARGB->BGRA swap), but not for depth read as colour
    (the decode already gives the order the game expects).
  - Still open: weak reflections and tyre sun highlights compared with PS3 screenshots (`REFERENCE/`), some ghosting
    of distant scenery in the motion blur, ~25 fps in the race instead of a fixed 30.
- **Frame rate, reflections, lighting (2026-10-24):**
  - Vertex data is cached per buffer region (attribute base address + format) instead of per draw range, and index
    lists are built in one pass and drawn with a base vertex (`glDrawElementsBaseVertex`) instead of being rebased.
    Index buffers that the game rewrites every frame (most of the ~450k indices per frame) cannot be cached; static
    ones use index regions per 16K-index chunk, and regions whose content keeps changing fall back to per-draw lists.
    A `getenv` left in the per-draw uniform path cost ~5-8 ms per frame (Windows `getenv` is slow); debug switches
    are read once into statics. The race start (full grid, ~3000 draws per frame) runs at ~25 fps, later in the race
    27-30 (the game's cap is 30); vertex setup (~15 ms) is the largest remaining render-thread cost.
  - Environment reflections: the game renders a 256x256 cube map every frame (six faces one face size apart,
    double-buffered at 0x04060000 / 0x041E0000) and samples it with a cube texture (TEXTURE_FORMAT bit 2), which
    the renderer did not support. The faces are now blitted into a GL cube map and the units declared `samplerCube`
    (a program variant per cube mask). Cockpit side panels and mirror housings are dark and glossy as on PS3.
  - Lighting: two TEXTURE_ADDRESS fields were ignored. Bits 12-15 = 1 (unsigned remap BIASED, x * 2 - 1) are set
    on the normal maps, so normals were wrong on every normal-mapped surface (the tyres were almost black, 21 vs 72
    in RPCS3). Bits 20-23 decode R/G/B/A from sRGB, and SHADER_PACKER (0x1FD8) bit 0 encodes the output to sRGB:
    the game lights in linear space. With both, the onboard view matches RPCS3 within ~10% per region (tyres, white
    bodywork, helmet, sky, asphalt) and the image has the original's contrast. `F1CE_NO_TEXGAMMA`,
    `F1CE_NO_TEXBIAS` and `F1CE_NO_CUBE` switch them off for comparison.
  - The watchdog crashed the game when its diagnostic dump followed a register into an unmapped guest range (seen
    once during the menu video); it now checks the committed ranges (`mem::readable`).
  - Command lists reached by CALL are not bounded by PUT; twice the RSX front end read a stale word of a list the
    game was still writing (a jump to an unmapped offset, fatal). A jump/call to an unmapped offset now waits up to
    500 ms for the word to be rewritten before failing.
  - Debug: `F1CE_TRACE_DUMP_FP=<fp ctl>,...` dumps the target after the draws of chosen fragment programs (draw
    numbers vary between runs), `F1CE_GL_FINISH=1` logs the GPU wait per frame.
- **Video colours, motion blur, render-thread cost (2026-10-24, later):**
  - sRGB output: colour surfaces are now `GL_SRGB8_ALPHA8` (sampled raw, `GL_SKIP_DECODE_EXT`) and drawn with
    `GL_FRAMEBUFFER_SRGB`, so the GPU encodes and blends in linear space. SHADER_PACKER bit 0 stays set for the
    whole game, yet the intro/menu video (YUV planes without gamma bits, copied to the display buffer by a pass
    that reads it raw) came out washed out and magenta when encoded. Encoding is applied to draws that sample
    sRGB-decoded textures and do not copy a raw (non-decoded) colour target: the 3D passes write encoded colour
    that the post passes read back with gamma bits, the video chain stays raw. Video, menus and race now all match
    RPCS3/PS3 screenshots.
  - Motion blur: the pass that smears the screen rebuilds depth from the depth buffer read as A8R8G8B8 with the
    game's 0xAA93 channel remap (A/R/G = depth high/mid/low bytes moved to R/G/B). The remap was skipped for depth
    reads, so depth came from the low bytes and distant scenery was smeared as if close; with it the blur stays at
    the screen edges as in the PS3 footage, and the dotted look on nearby cars is gone.
  - Render thread: the 2D-subchannel method histogram (a `std::map` update per inline-transfer word and a log line
    every 2000 words) cost several ms per frame and is now behind `F1CE_SUBCH_STATS`; small vertex regions that
    have not changed for 60 frames are checked once per frame instead of per draw; streamed vertices and index lists
    go through a 64 MB persistently mapped ring (`F1CE_NO_RING`); the attribute offsets' common part moves into the
    base vertex. At the race start the renderer now waits for the game 5-9 ms per frame: the start (full grid,
    ~3000 draws) runs at 23-26 fps limited by the PPU waiting for SPU jobs (SPU workers ~88% busy, AOT coverage
    complete), later 27-30.
  - SPU dispatch: a direct-mapped cache of native block entry points (`F1CE_SPU_NOFAST`) skips the scattered block
    lookup; no measurable change at the race start, kept as it is cheaper per dispatch.
- **Stability, windscreen, reflections (2026-10-24, evening):**
  - FIFO crashes (entering DRIVER in the Quick Race menu, before the race start): the game builds each frame into
    one of two alternating command lists reached from a 4-slot ring (0x10000-0x14000) and rewrites a list without
    waiting for the RSX. When the renderer stalled, the PPU got ahead, rewrote a list the RSX was still running
    and the FIFO decoded garbage. Fixes: synchronisation writes (reference, semaphore releases) become visible only
    after the next command is fetched (the RSX prefetches; the game reuses a list as soon as it is released);
    the PPU's `sys_timer_usleep` waits while it is more than one ring slot ahead of the RSX (measured from the
    SET_REFERENCE at the start of each slot vs control->ref; `F1CE_NO_RSX_THROTTLE`). The crash history (last jumps
    with PUT/reference, semaphore operations) is printed with a FIFO fault. `tools/menu_test.sh` runs a custom
    input script; `F1CE_INPUT_RECORD=<file>` records the player's input in that syntax (`dbg/rec1/input_rec.txt`
    reaches DRIVER); `F1CE_RSX_STALL=<frame>:<ms>[:<n>]` simulates renderer stalls.
  - Windscreen: method 0x1D7C is ANTI_ALIASING_CONTROL (not the zpass enable): the race target (surface format AA
    bits) is 4x antialiased and see-through materials use alpha to coverage (bit 4). Antialiased targets are now
    drawn into 4x multisampled renderbuffers and resolved before they are read (`F1CE_NO_MSAA`), with
    GL_SAMPLE_ALPHA_TO_COVERAGE: the windscreen is transparent (RPCS3, without MSAA, shows it grainy), the driver's
    gloves behind it are visible again, and edges are antialiased as on PS3.
  - Reflections: the cube map faces were written sRGB-encoded (their draws sample gamma textures) while the car
    shaders read the cube without decode and add it to linear lighting, so reflections were far too strong, most
    visibly on cars in shadow. Cube faces are now written linear; the DRIVER garage scene matches RPCS3.
  - Streamed lists (later the same evening): while loading (race grid, pits) and in race frames the game streams a
    frame list with PUT inside it, then returns PUT to a ring slot and soon rewrites the list. When the renderer was
    still seconds behind in that list (the loading list, texture decoding) it ran into the rewritten part (crash
    starting a Quick Race; the PPU throttle cannot help, the game does not call usleep there). A watcher thread now
    copies the rest of a streamed list the moment PUT leaves it (only if the front end is still in it or has not
    entered it yet) and the front end runs the copy (`F1CE_NO_LIST_SNAP`). The PPU throttle waits up to 15 s and
    only applies in the ring layout. `launch_debug_pit.sh` (repo root) records input and dumps SPURS workload 5's
    control block for the pit-entry freeze (main thread waiting in 0x551228 for job manager wkl 5, which runs once,
    finds no work and exits).
  - Logging: every log line was printed to the console under the log lock and the file flushed per line; in a
    terminal (Git Bash) this stalled the renderer and the PPU enough to cause the slow loading, long white screens
    and FIFO crashes seen only by the user (tests redirect the output). The console now gets warnings/errors only and
    the file is flushed on warnings/errors and once a second. Also handled: `sys_spu_thread_send_event` from SPURS
    tasks (OutIntrMbox): acknowledged instead of blocking the SPU forever (freeze in the race: the task never finished
    and the PPU waited on its event flag).
  - Pit-entry freeze: entering the pits the game queues one job on SPURS job manager workload 5 and waits for its
    completion. The job manager took the job and ran it, but the job asserts that SPU interrupts are enabled
    (`rdch SPU_RdMachStat; andi 1; brz -> stopd`) and our MachStat channel returned 0, so it halted silently with
    `stopd` and the completion never came. SPURS workloads and tasks now report interrupts enabled (they run with
    interrupts on under the real kernel), and `stopd` is logged. Found with `F1CE_TRACE_WKL=<wid>` (block trace of a
    workload's runs) and the workload control-block dumps at ReadyCountStore / after rare runs.
- **Roadmap step 1, first pass (2026-10-25):**
  - SPU code invalidation: the job manager's interrupt handler generates 80 register-save instructions on its LS
    stack at every interrupt. Stores into decoded code counted as code changes even when the bytes were equal, and a
    line stayed marked as code forever, so ordinary stack stores invalidated every block of the SPU ~7 million times
    per second (each one revalidating all blocks and emptying the dispatch cache). Stores now invalidate only on a
    real change and clear the line's code mark (set again when code is decoded there): ~240k/s, the job manager's
    share of SPU samples fell from ~50% to ~8%, SPU workers 77-81% busy.
  - Render thread FIFO: the streamed-list reader took a mutex per command word when snapshots existed but none
    covered the address (~10% of the thread); it now keeps a local copy of the snapshot list and reads a command
    with its arguments through one pointer. `rsx::method` has a table-driven fast path for plain state writes.
  - Race start (full grid): ~25 -> 26-28 fps; the render thread is now the limit (FIFO idle 0-4 ms per frame),
    with vertex setup (~12 ms) the largest part: roadmap step 2.
- **Graphics fixes (2026-10-28):**
  - Fragment program flow control: IFE (opcode 0x42, `if (cond) { } else { }`, words 2/3 = else/endif offsets in
    32-bit words) was ignored, so both branches ran. The crowd shader picks each figure's clothes in such a branch:
    the spectators now wear coloured clothes as on PS3 instead of only skin colour.
  - Textures addressed in texels (crowd data table) are linear-filtered again by default (`F1CE_TEXEL_NEAREST`
    keeps the game's nearest filter; with it the crowd disappears).
  - Shadow maps cull front faces as requested (the inverted winding was an experiment): the start gantry casts its
    shadow across the grid again (`F1CE_SHADOW_CULL_FLIP` restores the experiment for comparison).
  - The draw trace also logs the cull state (`cull=enable/face/front`).
- **Roadmap step 2, vertices (2026-10-28): vertex pulling.** The vertex programs read the raw big-endian guest
  records themselves from two buffer textures (`u_va_ring`: the mapped stream ring; `u_va_heap`: a 256 MB vertex
  heap in video memory) and decode the seven RSX formats (S1, F, SF, UB, S32K, CMP, UB256) and instancing
  (frequency, modulo) in GLSL; `gl_VertexID` is the guest vertex index (base vertex 0). Per draw only `u_va[16]`
  (offset, stride, format, frequency) is uploaded, instead of ~2400 `glBindVertexBuffers` per frame (~1.6 us each in
  the AMD driver) and the float4 conversion. The region cache, change detection and streaming of first sightings
  are as before but keep raw bytes (2-4x less memory, ~40 MB at the race start). Heap blocks are never rewritten:
  changed data gets a new block, the old one is reused when the fence of the frame that freed it has passed. Uploads
  go through the ring and `glCopyBufferSubData`: `glBufferSubData` into the heap while draws read it stalled the
  driver (0.1 fps). Race (driving, average of 8 samples, both with `F1CE_GL_FINISH`): vertex setup 11.7 -> 7.7 ms
  per frame, 27.4 -> 29.5 fps; not GPU-bound (~2 ms wait at the flip either way). `F1CE_VTX_CPU=1` keeps the old
  path. Next for this step: one element buffer for all index lists (the index block is now the largest part of
  vertex setup, ~2.5-4 ms: per-draw GL calls ~1.2 ms, the rest hash-map lookups and min/max scans), then textures.
  The host profiler no longer allocates while a sampled thread is suspended (it could deadlock on the heap lock).
- **Fixes after the user's test (2026-10-28):**
  - Heat haze behind the cars was a white cloud: the haze pass refracts the 1280x720 scene copy into a 640x360
    buffer, and a raw read of a target counted as a copy (not sRGB-encoded) only when it had exactly the
    destination's size; now when it is at least as large.
  - Shader stutter: a cached program cost ~10 ms (`glProgramBinary`) at its first draw. Programs used in earlier
    sessions are listed in `shader_cache/used.txt` and preloaded at start-up on a second shared context (~0.4 s
    for 184 programs, in the background); first-use cost in a race 413 -> 3 ms. Programs never seen before still
    compile in the background once (`F1CE_NO_PRELOAD` turns the preload off).
  - Quitting: `sys_process_exit` used `std::exit`, which ran static destructors while the SPU workers and the
    renderer were still running (access violations in the log after every quit); it now flushes the log and
    leaves at once.
  - The Driver garage opened fine in scripted tests; the reported crash there was not reproduced.
  - Crash entering the Driver garage (user log): a session with ~130 programs new to the cache. The compile thread
    linked in a context sharing objects with the renderer's, and the AMD driver held up every renderer GL call
    during each 50-100 ms link: 0.3 fps for tens of seconds, the PPU overran the FIFO (jump to 0, semaphore
    timeout with an address as value, fault). The compile thread now uses a context of its own share group and
    hands over the program binary; the renderer loads at most two binaries per frame. Cold-compile test
    (`F1CE_SHADER_SALT=<text>` makes every program new, with `F1CE_NO_PRELOAD=1`): 0.3 -> 26-30 fps while compiling.
    KHR_parallel_shader_compile is exposed by the driver (RX 6600) but compiles on the calling thread: worse.
  - Still seen: `glError=502` after ~100 first draws per run (present since before 2026-10-28) and FP opcode 0x3F
    (not a documented RSX opcode) in a few garage programs.
  - FIFO fault in a race (user log, no stall: ~29 fps): the front end ran a CALL at 006d9b8c with the target of two
    frames earlier and hit rewritten memory. A copy of a streamed list (taken when PUT leaves it) stayed queued
    because the front end never left it at call depth 0, and kept covering its addresses (the race streams each
    frame list from 0x55d100 to ~0x6f0000). Copies now carry the reference value of the slot PUT returned to and
    are ignored and dropped once the front end is two frames past them ("dropped as stale" in the log). Not
    reproduced in two 70 s driving runs (no stale copy occurred there).
- **Roadmap step 2 completed (2026-10-28): index lists and textures.**
  - Index arena: all index lists in one persistently mapped 96 MB buffer, bound once as the VAO's element buffer:
    a 16 MB ring (four fenced segments) for lists used by one draw and a block heap (the vertex heap's allocator,
    now generic: `BlockHeap`) for cached lists and index regions, written through the mapping. Replaces a buffer per
    list (a `glBindBuffer` per draw, `glBufferData` per rebuild). Race start: index block 3.8 -> 2.4 ms per frame.
  - Texture decoding: non-DXT formats (A8R8G8B8, B8, A4R4G4B4, A1R5G5B5, R5G6B5, G8B8, others as 32-bit) are
    deswizzled and converted by a compute shader from a staging buffer texture straight into the texture levels
    (same results as the CPU loop: menu frames identical, race identical up to animation). Race: 0.6 MB of textures
    decoded per frame cost 2.3 ms on the CPU, 0.08 ms now; large new textures no longer stall the render thread.
  - Per-unit texture memo in draw(): unchanged unit registers within a frame and a surface epoch reuse the last
    result (90% of ~19k unit binds per frame at the race start) and skip the wrap / filter maps; units are selected
    (`glActiveTexture`) only before GL calls on them; the unit loop is timed once instead of per unit.
  - Driving race (average of 14 samples): textures + uniforms 5.9-6.3 -> 5.0 ms, vertex setup 6.7-7.5 -> 6.5 ms per
    frame; at the 30 fps cap. Still on the CPU: content hashes for change detection (~1.5-2 ms), index-region
    hash maps / min-max scans (~2 ms), fragment-constant uploads per draw (~1-2 ms).
  - Scripted menu input: the Single Player menu ignores presses for ~10 s after it opens (Quick Race opens at the
    36 s press with `2:cross,12:start,16:cross,...` every 4 s); the Driver garage was entered three times with
    `...,36:cross,40:down,42:cross,...`.
- **Roadmap step 3 (2026-10-29): resolution scaling and anti-aliasing.**
  - `F1CE_SCALE=N` (1-4): local render targets, depth buffers, multisampled storage and cube maps are allocated at
    N x their guest size; viewport, scissor, resolves, surface copies (NV0039) and the presentation use the physical
    sizes; the vertex programs map window coordinates through the guest size, so geometry is unchanged.
    Main-memory targets (read back by the CPU: the per-car lighting table) stay native. Fragment programs read WPOS
    divided by the target's scale (`u_res_scale`, emitted only when N > 1, so the shader cache of scale 1 stays
    valid); occlusion counts are divided by N^2 (LOD and flare intensity come from them).
  - Presentation: with N > 1 or FXAA, a full-window pass samples a mip chain of the display buffer trilinearly at the
    level matching the window (supersampling; the linear blit skipped pixels when shrinking 4K to 720p) and
    optionally applies FXAA (`F1CE_FXAA=1`). `F1CE_MSAA` sets the samples of the antialiased targets (8x tested).
  - Results: 2560x1440 and 3840x2160 render correctly (shadows, crowd, haze, mirrors, HUD); thin structures (ladder
    rungs, poles, crowd figures) are solid and sharp after downsampling. The full grid runs at ~28-29 fps at 4K and
    the GPU (RX 6600) waits only 2.5 ms per frame at the flip: still CPU-bound; driving at 4K holds 30 fps.
  - PPU throttle while lists stream: `refs_behind()` returned 0 whenever PUT stood inside a streamed frame list (race
    frames), so a renderer stuck for a moment mid-list (a long upload, 4K) let the game rewrite lists the front end
    was still running: the FIFO faults seen in races ("unmapped IO offset"). The reference of the last ring slot PUT
    passed through is now remembered (`note_slot`, also from the list watcher) and used while streaming.
    Reproduced with `F1CE_RSX_DRAW_STALL=3100:300:3` (600 ms per frame mid-list): without the throttle 1 of 2 runs
    faulted, with it 2 of 2 completed (the PPU waited ~1.45 s per stall).
- **Fixes after the user's test at scale 2 (2026-10-29):**
  - Full screen (`F1CE_FULLSCREEN=1`, F11 or Alt+Enter) and the window keeps the image's 16:9 aspect ratio with black
    bars (`F1CE_STRETCH=1` stretches as before); `F1CE_WINDOW=<w>x<h>` sets the initial size.
  - Vertical line in the Quick Race menu at higher scales: the portrait (512x512 DXT1) is drawn 1:1 onto 512 pixels;
    at scale 2 the edge samples lie a quarter texel outside and the linear filter blended in the opposite edge of
    the repeating texture. Draws without depth test (interface, full-screen passes) keep coordinates within [0, 1]
    half a texel from the edges when scaled (`u_ui_clamp`); repeating coordinates outside [0, 1] are unchanged.
  - Shadows under the cars were black: their shadow decals decode alpha only (gamma 8) and subtract from the scene,
    and the sRGB-output rule counted any gamma bit, so their colour was encoded (0.2 -> 0.48). Only decoded colour
    channels count now (`F1CE_ALPHA_GAMMA_ENCODE=1`: the old rule). Grid screen behind the car: 3 -> 29 (RPCS3 37);
    the sides of the car are still darker (22 vs 38).
  - One shader source for all scales: the programs read the scale from uniforms, so changing `F1CE_SCALE` no longer
    compiles every program again (the Driver garage stayed white for seconds at a new scale). The first run after
    this change compiles everything once (~14 s of white screens in the first scenes). Four compile threads were
    tried: the AMD driver serialises the links (each took ~6x longer, ~15 fps while compiling), so one thread stays.
  - Open: an intermittent freeze at the race start / early race (2 of ~10 runs on 2026-10-29): the main thread waits
    in `cellSpursEventFlagWait` while SPURS workloads 0, 1, 2 and 4 stop running (6-8 go on); no warning, no FIFO or
    renderer stall. Not reproduced in six further runs.
- **Shader preparation at start-up and the race-start freeze (2026-10-29):**
  - Program database `shader_cache/programs.bin`: the guest microcode of every program pair the game uses (vertex
    program slots, fragment program bytes, shader control, cube mask) is recorded when it first appears. At start-up,
    before the renderer runs its first command, every entry is translated again with the current translator and
    loaded from the binary cache or compiled, with a progress bar in the window; get_program then finds them ready.
    No compile or binary load happens during play for anything seen before, also after a translator change, a new
    scale or a driver update (then the phase compiles: 284 programs in 79.5 s). Warm start: 281 programs in 0.7 s.
    Programs never seen still compile once in play and join the database. (The scripted test input counts from
    process start, so a long phase makes it miss the menus.)
  - Freeze at the race start / early race (main thread in `cellSpursEventFlagWait`, SPURS job managers no longer
    scheduled, their job lists not empty, ready counts 0): a lost wake-up. SPU PUTLLC compared the line data only;
    the job manager read ready count 1 and an empty queue, the game queued jobs and stored ready count 1 again (an
    unchanged value), and the PM's PUTLLC of ready 0 succeeded. On the Cell any store to the line loses the
    reservation. Each 128-byte line now has a write generation (hashed table, `core.cpp`), bumped by every write
    under the reservation lock (PPU stwcx./stdcx., SPU PUTLLC/PUTLLUC, the HLE SPURS writers: ready counts, event
    flags, queues); PUTLLC fails when it changed since GETLLAR. PUTLLC failure rate unchanged (~3%). The freeze was
    rare (3 of ~15 runs); not seen in the runs since, but not reproducible on demand.

- **FIFO fault late in a Quick Race (2026-10-30):**
  - User log: at ~30 fps with no stall the front end ran `0090502a` at 006901ec, right after a complete command: vertex
    program microcode from an older frame decoded as a CALL into the empty end of the IO area, NOPs, then a jump to an
    unmapped offset. `F1CE_FIFO_VERIFY=1` (new) re-reads each command header 4-12 ms after it ran: 655 million headers,
    none changed, so the front end does not overtake the writers.
  - Cause in the list copies. PUT stopping inside a list at an address ending in 0x060 was taken for a ring slot
    (20+ times per 90 s): such a copy had no slot header, so no reference, so it never aged, and could stay queued to
    cover later frames. A late wake-up of the watcher had the same effect: the copy ended short of the closing jump
    and took a later slot's reference. `F1CE_SNAP_LAG=40` (new, late wake-up every ~2 s) reproduced a bad jump at scale 2.
  - Fix: a copy now needs the real closing jump to PUT's slot (searched up to 2 MB from the old PUT), a poll gap below
    30 ms and a reference. The fault itself was not reproduced: its link to these copies is inferred, as the user's
    log has only the first 20 copy messages. Guard added: a jump or call into empty memory waits up to 500 ms for the
    word or target to be written, and drops the copies if a copy disagrees with memory.
  - Scripted input times now count from the end of the start-up shader phase (`host::input_clock_reset`). A held
    scripted button (`50:cross:900`) also blocks manual presses of it: the game sees no new press.
- **Freeze on the race grid (2026-10-30, fixed):**
  - User log (Monaco, at once on the grid): main in `cellSpursEventFlagWait` at 0x16ED9C, second of the three flags of
    FUN_0016ebac, which starts three TerrainCollider tasks (ELF at 0x10082500, host threads). One task sat at pc 0x12DC4
    with its instruction count unchanged. A first theory (result queues full) was wrong: the peak was 17 items of 50.
  - A task retries `QueueTryPopBegin` 100000 times, then prints "QueueTryPopBegin STUCK" (error BUSY: another task
    preempted between PopBegin and PopEnd, more likely in heavy scenes). The print routine (0x12D60) uses send_event and
    reads a second mailbox word, the completion from the PPU-side handler. Only the first word was ever written.
  - Fix: SPURS tasks get the completion word at once (`event_needs_completion`) and the text goes to the log
    ("SPU task<n> print:"). `F1CE_STUCK_TEST=1` lowers the retry limit to 2: it froze every time before the fix, and
    runs normally after it. A PPU flag wait over 3 s logs "freeze:" lines and saves `freeze_task<tid>.bin`.
  - Confirmed by the user: Monaco loads and a full lap completed without a freeze.
- **Vsync and mirrors (2026-10-31):**
  - Vsync: `SDL_GL_SetSwapInterval` was fixed at 0, so frames tore. `F1CE_VSYNC` now selects 1 (default), 0 or -1
    (adaptive). Race start at scale 2 with it on: 28.5-29.3 fps.
  - Mirrors too dark: the rear view's unlit program and its 0.1 constant are the ones the environment cube map uses,
    so they were never the fault. The glass applies exposure 0.18 and Reinhard and outputs linear colour, which needs
    the sRGB encode (sky 0.15 -> 0.42), but the encode rule only saw textures with gamma bits and the glass reads the
    rear view raw. A raw read of a smaller target with the depth test on now selects the encode. Bloom and glare read
    smaller targets too, with the depth test off, and stay unencoded. The mirrors now match RPCS3 in brightness.
- **60 fps (2026-10-31, `F1CE_60FPS=1`, off by default):**
  - The RPCS3 patches are for 02.00 (BCES00005) and this disc is 01.00, so their addresses do not apply. Their
    "60 FPS" word is the game's ticks per frame: here 0x10044288, value 2, read every frame by the main loop (0x2494a4,
    virtual call +0xA0 in a loop). The limiter waits for two vblanks per frame (0x1004d960, handler 0x489a2c).
  - Fixed 1 tick per frame with a 120 Hz vblank gives 60 fps, but half speed where the game holds only 30 fps. So
    `do_flip` sets the ticks of the next frame from the time this one took (1 or 2, remainder carried over) and the
    vblank runs at 119.88 Hz. This does the job of the RPCS3 "Delta time" patch without code changes: that patch
    could not be ported as given (02.00 addresses, the `BCES00005_DeltaTimer` block was not in the copy we had).
  - Scale 2, 60 s of a Quick Race with the throttle held: menus 60 fps, full grid ~30, driving 38-46, game logic
    57.7-60.1 ticks/s throughout (54.8 once during loading). `perf` lines and "60 fps:" log lines show flips and ticks per second.
    Physics step size is unchanged because ticks are unchanged. Frames with 1 and 2 ticks alternate below 60 fps, so
    motion may look less even than a locked 30.
- **Launcher, progress text, first 60 fps work (2026-10-31):**
  - `launcher/f1ce_launcher.cpp`: plain Win32, no dependencies. Variables are cleared when an option is off, because
    `F1CE_60FPS` counts as on whatever its value. The game runs without a console; a non-zero exit shows a message
    pointing at the log. Closing the window under Vulkan used to exit with code 1: the swapchain was rebuilt on the
    destroyed window, now `create_swapchain` stops once a quit was requested.
  - The bar's label is drawn from a 5x7 font as clears (`progress_label`): no shader is ready at that point.
  - RSX thread at scale 2: ~15 clock reads per draw were 6% of the thread, now `prof_usec` (TSC) on both renderers.
    Vulkan also skips unchanged fragment constants and unchanged set 0 bindings. On their own these did not raise the
    fps: the time moved to the SPU wait, so the RSX was not the only limit.
  - SPU: job binaries alternate in one LS buffer, ~310000 line invalidations per second per SPU. A returning binary
    still needed new lookups and a byte-wise hash of whole clusters. Line versions are now a 64-bit hash of the line's
    bytes, taken lazily (`line_version`; a write only clears `line_code`), and one verified block revalidates its whole
    cluster in the dispatch cache. Three identical races: driving 46-48 fps (was 38-42), grid 34-35 (was 33).
    `F1CE_SPU_VERIFY=1` found no mismatch in a race, but it bypasses the dispatch cache, so the cluster shortcut itself
    is checked only by normal play.
- **60 fps work, part 2 and Steam Deck estimate (2026-10-31, Vulkan, scale 1.5, `F1CE_60FPS=1`, Silverstone):**
  - Build: PPU code at -O2, `F1CE_TRACE_PC` off, `__restrict` on the PPU and SPU contexts (guest loads and stores are char
    accesses that otherwise force registers back to memory). `__restrict` also allows hoisting guest loads out of
    loops, so `tools/recomp.py` puts `PPU_LOOP()` (a compiler barrier) on backward branch targets: spin loops must read again.
    No measurable fps change on its own; no hang in any run.
  - SPU: guest atomics use a spin lock, `write_ls` compares per line with AVX2, shorter `shufb` and `cflts` (checked against
    the old code: 8 million `shufb` cases, 160 million `cflts` values, no mismatch), the per-DMA diagnostic needs
    `F1CE_SPU_DMA_DIAG`. Dispatch cache 4096 entries: no change in slow dispatches, so these come from code invalidations
    (75-90 million dispatches/s, ~20% slow), not collisions.
  - SPU work is real: 3 workers give ~17 fps on the grid, 5 give ~31. 6 workers + 2 faces give 34; 7 and 8 hang at boot.
  - Draws per target on the grid (~3400): main 1639, cube map 879 (six 256x256 faces), two 1024x2048 shadow maps 712.
    `F1CE_CUBE_FACES=2` takes the renderer from ~20 to ~14 ms per frame, draws from ~2970 to ~2680; the image looks the same.
  - Results: grid 28-33 fps -> 32-35 with 2 faces, driving 41-54 in these runs (varies a lot with the track position). A steady 60
    is **not** reached: the SPU workers are at 94% and main spends ~40% in the job wait 0x551228.
  - Steam Deck estimate: this machine limited to 8 logical CPUs, scale 1, 2 faces: grid 26-30, driving 35-38. The Deck's cores
    are slower (Zen 2, 3.5 GHz against Zen 3, 4.4 GHz) and it has never been run there, so expect less. 60 fps there needs a
    lower SPU workload (fewer cars or LOD, shadow and cube culling in the game's jobs), not just a faster runtime.
- **60 fps work, part 3: power use (2026-10-31, Vulkan, scale 1.5, `F1CE_60FPS=1`, Silverstone, Ryzen 5 5600G + RX 6600):**
  - New log line `cpu: <n> cores at <f> fps`, every 5 s: cores used by the whole process.
  - Menus at 60 fps: 6.1 -> ~1.7 cores. Idle SPU workers polled with `sleep_usec(100)`, which spins, so five idle workers took
    five cores. `idle_wait` (kernel.h) sleeps for real after 3 ms without work, in the workers and in the RSX FIFO loop.
  - Short `sleep_usec` waits pause between yields. The job manager's PPU waits 0x551228 and 0x5513BC (they only poll SPU counters)
    are `PPU_SPIN` loops (`SPIN_LOOPS` in `tools/recomp.py`): no fps change, they matter when threads outnumber cores.
  - SPU dispatch: one epoch per 4 KB of LS (`region_writes`, with `region_links` for blocks and clusters across regions) instead of
    one global counter, so swapped job binaries and the handler's stack code leave other code valid: slow dispatches 15.5 -> ~2
    million/s. `F1CE_SPU_VERIFY=1` runs every dispatch through this check: no mismatch in a race. The per-DMA debug ring is
    off unless a watch is set and `write_ls` copies lines inline.
  - Results: grid 30-33 -> 31-36, driving 43-58 in one 80 s run with no errors (not comparable sample by sample). 60 fps is still
    **not** steady: race use is still ~7.2 cores, workers 80-91% busy.
  - Tested and rejected: scale 1 + no MSAA changes nothing on the grid and the RSX idles 5-9 ms per frame there, so the grid is
    not GPU- or renderer-limited. The hot clusters are real float maths, not polling. 6 workers give +2-4% for +0.9 cores (default
    stays 5; the job manager's waits read exactly 6 counters, a likely reason why 7+ hang, not verified).
  - Where the SPU instructions go (`SPU_AOT_HEAT`): six loops are 42.7%. 0d800 triangle cull 15.3%, 05778 audio voice (resample,
    two filters, 4 outputs, one sample per iteration) 7.3%, 0d628 vertex transform 6.8%, 08910 u16 ramp 5.7%, 0e3f0 age table 4.1%,
    04ae4 word fill 3.5%. Those last three are bulk helpers now (`spu_idiom_*`, spu_ops.h): they do all iterations but the last,
    the translated loop does the last one and so sets the final registers. `F1CE_SPU_BENCH=1` checks them against the interpreter.
    Grid 30-32 -> ~35, workers 91% -> 81%, 7.4 -> 7.0 cores.
  - Culling cannot simply go: the list is compacted in place (r3, 8 bytes per triangle, r13 output bytes) and skipping it
    (`F1CE_SPU_NOCULL`) gives 1.44 million indices per frame instead of 0.17, grid 28-32. The transform table stays either way
    (the caller keeps its pointer at 272(r80)). `foaDynamicCubeMap::Render` is 0x2F0D14 and 0x2F3B34 (virtual / from 0x2F4420), but
    skipping them hangs the race: 0x2F0390 waits in 0x551228 for a job fence of the skipped pass. `F1CE_CUBE_FACES` only saves
    renderer time for that reason. Removing those jobs means rebuilding that fence chain.
  - One unrelated process at 100% of a core cost ~15% on the grid (25-28 instead of 30-33), so low-end machines will lose more
    than core speed suggests. `pc_samples` only records blocks outside clusters: do not read them as an SPU profile.
- **60 fps work, part 4 (2026-11-01, Vulkan, scale 1.5, `F1CE_60FPS=1`, Silverstone):**
  - Audio voice loop 05778 is an idiom now (`spu_idiom_audio_voice`): all four lanes as on the SPU, last iteration as translated. 3000 random
    states against the interpreter: no difference. In a race its block went from 7.3% of SPU instructions to almost nothing. No fps change on its own.
  - Cube map: the game leaves the cube enabled on a texture unit while it renders that cube's faces, also for programs that do not read it. The
    renderer copied the face just written after nearly every draw of that pass: 437 blits per frame, each ending the render pass, not the 6 expected.
    A unit the program does not sample is now skipped (both renderers). Vulkan "uploads" 4.4 -> 2.2 ms per frame; reflections unchanged by eye.
    Replacing the blit with an image copy changed nothing: the count was the problem, not the cost of one blit.
  - `hash_range` uses two AVX2 accumulators (hash ~1.5 -> ~0.8 ms). `BlockHeap::free_size` is a set of (size, offset): freeing no longer scans all
    blocks of one size.
  - Results: grid 35-36 -> 37-38 fps, sections that ran at 42-44 now ~50, no errors in an 80 s run. Peaks had already reached 60 with ~1500 draws. 60 is
    **not** steady: the grid has SPU workers at ~87% and ~7.3 cores. Largest SPU loops now: 0d800 cull ~19%, 0d628 transform ~8.5% (both software-pipelined, so
    a bulk version must rebuild many live registers).
- **Car shaking on the grid with `F1CE_60FPS` (2026-11-01):** reported on Vulkan, but it is game logic. A stopped car never settles: tyre values at 0x101106F0
  change sign every tick and the heading swings ~0.08 degrees, the wheels ~3 mm. The game shows one frame per two ticks, always the same phase, so it never
  appears; adaptive ticks show both (fixed 1 tick per frame: the scenery jumps 1.9 px on every frame). `pace_ticks` now keeps 2 ticks and 33 ms per frame
  while the player's car stands in a 3D scene (`car_standing`, wheel at 0x10110670), and leaves that as soon as it moves ~3 cm per frame or the frame has
  under 800 draws. Scenery steps above 0.5 px: 434 -> 11 of 900 frames over a run that includes the race start. Measured with a strip copied per frame without waiting (full dumps slow the game to 13 fps and hide
  this). Checked at Silverstone only; 0x10110670 is a static address, Monaco not measured.
- **60 fps work, part 5 (2026-11-02, Vulkan, scale 1.5, `F1CE_60FPS=1`, Silverstone):**
  - The geometry job's vertex transform (0d628) and triangle cull (0d800) are native (`spu_fast_vertex_transform`, `spu_fast_triangle_cull`): the whole software-pipelined loop is
    replaced from its head, because nothing after it reads the loop's registers (only r13 and the compacted list). The conditions were read from an SSA trace of the loop. `F1CE_SPU_CULL_CHECK` runs the interpreter
    against them on copies of the SPU: ~24000 of each compared in races, real data and with NaN/infinity input, no difference.
  - Measured on the grid with `F1CE_60FPS_NOHOLD=1`, three runs each: 38.2 -> 41 fps. Instructions in the geometry workloads drop ~44%. The driving part of `race_test.sh DRIVE=1` cannot compare builds: the car crashes at different times.
  - The freed SPU time became polling (more dispatches and atomics) and the renderer ran slower. The CPU has 6 cores and 12 logical processors at ~7.3 cores of load, with no placement set: a worker on the renderer's
    core costs it ~15%. The renderer now has a core of its own (`F1CE_PIN`): grid ~42.5, ~11% in all. Also giving the main thread a core gives the same fps but workers at 97%.
  - Tried and rejected: keeping indirect branches inside clusters (a pc switch at the end of the cluster, plus return points and `ila` targets as cluster members). Dispatches fell ~20% and slow ones 3.3 -> 1.3 M/s, but the grid
    lost ~6% in alternating runs in all three variants (local registers forced, not forced, sync blocks kept apart); the cause was not found. The hottest loop left is a morton texture copy (0be98/0beb8, ~9% of SPU instructions, its back edge is `binz`), and the profile is flat after it.
  - Renderer thread on the grid (`F1CE_HOST_PROFILE_RSX`): vk draw 21%, FIFO front end ~30% (`rsx_thread` 14, `rsx::vk::method` 8, `fifo_ptr` 4.4, `rsx::method` 3.4), hash_range 10, amdvlk 9. Each command re-read PUT and GET, ran the flow checks and two `fifo_ptr` calls.
    After a command, the front end now runs plain commands in a row from the same source (at most 64). It stops at PUT, at any flow command or NOP, at the end of the source, when the reference moves and when a list copy appears; so flow commands still take every check.
    Grid 43.4 -> 44.5 fps in three alternating pairs. A 100 s drive on Vulkan and three OpenGL runs with `F1CE_RSX_DRAW_STALL=3100:300:3 F1CE_NO_RSX_THROTTLE=1` (the stall only exists in the OpenGL backend; fps fell to 0.2-8 there) had no faults or list copy warnings.
  - Renderer, measured by section: uniforms 0.65 ms (not the 7.5 KB constant copies, as suspected), `setup_attrs_gpu` 3.3 ms. Interleaved attributes each had their own region, so a buffer was hashed and copied once per attribute. Attributes of one record now share a region (`va_fetch` reads bytes at any offset) and a direct-mapped table sits before the region map: hashed 29.5 -> 13 MB per frame, vertices 7.8 -> 6.6 ms, vertex heap 41 -> 17 MB. Plain register writes skip the calls down to the backend (`rsx::g_plain`, Vulkan only).
    Grid ~45-46 fps; the renderer now idles ~4 ms there, so the grid waits for the SPUs again. Scripted driving cannot judge this: the 60 fps of that run were the car stopped on the grass.
- **60 fps work, part 6 (2026-11-03, Vulkan, scale 1.5, `F1CE_60FPS=1 F1CE_60FPS_NOHOLD=1`, Silverstone grid):**
  - Where main waits (`F1CE_PROFILE`, new `main-wait` line): ~45% in 00551228 (job counters) and ~10% in `cellSpursEventFlagWait`, and in those samples
    all five workers are busy (w0 on one, w1/w2 on the other four). The SPUs are the limit, not their scheduling.
  - `F1CE_SPU_PROFILE` (new): w1/w2 spend about a third of their time in the job manager's policy module, but its hot pcs are DMA sites
    (`wrch ch21`): 16 KB GETs of job data (01f24), list GETs (01eec), and the job-grab loop GETLLAR 022ac -> PUTLLC 02388 (about 25% of the PUTLLCs fail).
    The host profile had ~5% of worker time spinning on the reservation locks.
  - GETLLAR takes no lock now: it waits for the stripe to be free, reads the generation, copies the line and checks that the lock is still free and the
    generation did not move (every locked writer stores, then bumps the generation). PUTLLC fails without the lock when its generation already moved. The
    locks are 1024 hashed stripes instead of 64. Grid 41.2 -> 43.5 and 39.8 -> 43.0 fps in alternating pairs; a 90 s drive had no faults or freezes.
  - Tried and reverted: the generation in the lock stripe's cache line (two cache lines per atomic instead of three) was ~2% slower in three pairs.
  - The PM's poll service (`others_waiting`, asked on every job) reads the workloads without `g_sp.m` (the mutex was ~2.7% of worker time): 43.9 -> 44.8 fps
    over three pairs.
  - Stopped-car hold (`car_standing`): it took 30 frames to engage, so the car shook for ~0.6 s each time the grid appeared; now 8 frames (~0.2 s). Its
    transitions are logged (`60 fps: hold on/off at <s>`, `entering/leaving 3D scene`), so a user log shows whether it dropped out.
  - Tried and reverted: a 16-byte dispatch cache entry (`fast[]` 64 KB instead of 128 KB; the hottest address in `run()` is the `fe.pc` compare, 5%) was ~2%
    slower in three pairs, so that sample is the landing point of the indirect call, not a cache miss.
  - 6 SPU workers against 5 with these changes: 45.7 against 46.2 fps, +0.9 cores. The 6-core CPU already carries ~7.3 cores of load (renderer, main, five
    workers), so a sixth worker only shares a core. Reaching 60 on the grid needs less work in total, not more threads.
  - Scripted driving (`DRIVE=1`) ran 55-59 fps with main waiting for the SPUs ~50% of the time, but the car was on the grass again by then.
- **Blue player car on Vulkan, Quick Race settings (2026-11-03):**
  - The player's car was blue on Vulkan when it started last on the grid (Heidfeld, Hungary). The per-car lighting table is 32 points at integer x drawn into
    a 32x1 main-memory target; a point on a pixel edge covers the pixel below it in OpenGL and the one before it in Vulkan, so the table came out one entry
    to the left and car 21 read an unwritten texel (000000ff). Point lists now get a quarter-pixel viewport shift (`rsx_vk.cpp`, `apply_state`).
    Comparing the `rsx: lighting table` lines of both backends shows such shifts.
  - `F1CE_QR_*` (see the table) and the launcher's Advanced tab set the Quick Race track, driver, distance and Difficulty screen. Found with
    `F1CE_MEM_DUMP` snapshots taken after each menu press: the settings object is at [0x10138748]; +0x70 holds the whole Difficulty screen as bits
    (`hle_quickrace.cpp`). The dumps are copied and written by a thread: a slow write inside pad polling lost the scripted presses.
  - Open: heavy rain (tested at Monaco) renders, but the rain drops on the screen show hard posterised edges over the whole image; the rain post effect
    ("Rain And Muck", rain refraction) was never checked before. (See the next entry.)
- **Rain (2026-11-03, Vulkan, scale 1.5, `F1CE_QR_TRACK=brazil F1CE_QR_WEATHER=heavyrain`):**
  - Heavy rain ran at ~25 fps on the grid against ~41 dry. `F1CE_PROFILE` showed one more SPURS workload (w3, contention 1) in every sample of main
    waiting for the SPUs, and `F1CE_SPU_PROFILE` gave it ~19% of all worker time spread over every instruction of one loop: the job (a linear
    point-in-triangle search, LS 0x4824) had never been translated because no recording had been made in the rain. Two recordings (`dbg/spu_blocks_rain1.txt`,
    Brazil heavy rain driving; `dbg/spu_blocks_rain2.txt`, Monaco light rain) added 384 blocks: w3 19% -> 3% of worker time, the main-wait samples
    look like the dry ones again, and the grid went from 747 to 1146 frames in 30 s (~25 -> ~38 fps; A/B over 18 s from the race start: 26.3 -> 33.7).
  - So that this cannot hide again, the SPURS report warns (`SPU: n M interpreted instructions/s`) when workers or tasks interpret more than 2 M
    instructions per second (normal races: no warning; the rain task forced into the interpreter: ~190 M/s).
  - Screen rain drops: the chain is the SPURS task `SpuRainDroplet.spu.elf` (ELF at 0x100C3580) -> a 512x288 B8 water map in main memory, double
    buffered (io 00cc2380 / 00ce6380), each row rebuilt from rows y-2..y+2 of the other buffer plus 0xe00 bytes of state per row -> fragment program
    8213ee750eb96053, the last pass before the interface, which moves the image by 0.04 x the slope of the map (eight taps, 1/512 and 1/288 apart) and
    reads the display buffer it writes. The map holds trails one texel wide (of 10888 lit texels 243 have a lit horizontal neighbour) that slide down a
    row per frame and fade ~4% per frame; their steep edges move the image by tens of pixels in hard patches. A Python model of the program on dumped
    inputs reproduces the game's image exactly, the task gives the same map translated and interpreted (`F1CE_SPU_NOAOT_TASK`), its instructions
    (cflts/cfltu scales, gb, rotqm*, fi/frest, ...) match the ISA and its DMA order is sound, so no emulation fault was found. Without a console or
    RPCS3 reference in the rain, `F1CE_RAIN_SMOOTH` (default on) reads the map through a 3x3 tent filter (four bilinear taps half a texel apart, this
    program only), which turns the patches into smooth streaks; `=0` gives the unfiltered image. Debug aids added: `F1CE_SPU_PROFILE_DUMP`,
    `F1CE_SPU_NOAOT_TASK`, `F1CE_TASK_DMA_LOG=<elf>` with data, and the watch saves the LS of the first SPU that puts to the watched line
    (`watch_ls.bin`). Note: main-memory textures are at EA = io + 0x31200000 (`_cellGcmInitBody` io base), not 0x32000000.
- **All tracks, renderer front end (2026-11-03, Vulkan, scale 1.5):**
  - SPU coverage on every track: a scripted drive at each of the 18 tracks with `F1CE_QR_TRACK` and `F1CE_SPU_DUMP_BLOCKS` (dry) found 132 blocks
    without a translation (Spain 28, Brazil 25, Malaysia 21, Indianapolis 19, the rest 0-6), none hot enough to raise the interpreted-instructions
    warning; added from `dbg/spu_blocks_tracks.txt`. No faults or freezes on any track.
  - Vertex program uploads in bulk: the constants (0x1F00..0x1F7C) and microcode (0x0B80..0x0BFC) went through `exec_method` -> `rsx::method` ->
    `vk::method` once per word. The front end now hands a whole run of such words to the renderer (`rsx::g_upload_words`, Vulkan only; OpenGL keeps
    the per-word path). Renderer busy time on the grid (frame time minus FIFO idle) 19.3 -> 16.4 ms over three alternating pairs, grid fps
    43.3 -> 44.7 (the grid is SPU-limited); driving ~51 fps with 2856 draws against ~50 with 2564 before.
  - Index lists are converted with AVX2 (`convert_indices`, `index_minmax`; checked against the old loop on 200k random lists). It made no
    measurable difference: the scalar loop was ~0.6 ns per index, and the ~2 ms of `index` time per frame is lookups, hashing and streaming of the
    ~400k indices per frame that change every frame (lists the SPU cull job writes).
  - Logs: `perf vtx` splits rebuilt indices into region growth, changed regions and per-draw lists; `perf tex` gives texture hash time and MB per
    frame by kind (linear / up to 64 KB / larger) while driving: ~0.9 ms over ~2.6 / 5 / 7 MB. Vertex + texture hashing is ~1.6 ms per frame and
    memory-bound; skipping it would need write tracking whose ordering against PPU/SPU writes is not solved, so it stays.
- **Renderer front end and per-draw checks (2026-11-04, Vulkan, scale 1.5, `F1CE_60FPS=1 F1CE_60FPS_NOHOLD=1`, Silverstone grid):**
  - New log line `perf front`: whole draws, their attribute setup and parameter/pass part, clears, flips, semaphore waits, and the commands,
    words and slow-path entries of the FIFO front end per frame. On the grid: ~155k commands / ~500k words per frame, draws 10.5 ms, front end
    ~3.8 ms. ~37k of the commands were NOPs, and each ended the run of plain commands, so the next command took the slow path (47k entries
    per frame); NOPs now stay in the run (1.3k entries). GET is written at the end of a run and before SEMAPHORE_ACQUIRE / flip (`sync_get`),
    not after every command (it shares a cache line with PUT, which the PPU writes), and the front end's position for the list watcher is a
    plain store instead of a seq_cst one.
  - Vertex program hash per draw kept until the VP words change (`g_vp_gen`): program 1.5 -> 1.3 ms.
  - Change checks of data that has not changed for 60 frames: vertex regions over 16 KB and textures of 16-64 KB compare a word per 256 bytes
    on 7 frames of 8 (full check on the 8th, staggered); textures over 64 KB get a full check every 32 frames and a word per KB every 4 frames
    (before: a full check every 8 frames, ~60 MB of track textures at the grid). Data streamed into the same memory rewrites nearly every line,
    so the sparse words catch it within 4 frames. Vertex hash 1.0 -> 0.7 ms, texture hash 1.0 -> 0.6 ms per frame.
  - Tried and dropped (no measurable change): a direct-mapped lookup in front of `g_idx_regions`, prefetching command words. The vertex data
    still hashed every frame (~6 MB) is ~1500 regions of ~4 KB rewritten recently, checked at every draw.
  - Renderer busy time on the grid 15.7 -> 14.3 ms over three alternating pairs (every pair better); grid fps unchanged (~46, SPU-limited:
    FIFO idle ~6.5 ms per frame). 70 s drive with no errors and the same warnings as before. At the race start (60 fps) the render thread
    waits up to ~4 ms per frame in SEMAPHORE_ACQUIRE for the game: that is waiting, not renderer work.
- **SPU work on the grid, reflection cube map at 30 Hz (2026-11-04, Vulkan, scale 1.5, `F1CE_60FPS=1 F1CE_60FPS_NOHOLD=1`, Silverstone grid):**
  - Where the worker time goes (rdtsc per dispatch, a diagnostic build only): ~30% in the job manager's policy module, ~66% in job code. The jobs
    call PM services ~250k times per second per worker (DMA list builders 0x2D48, waits 0x1580/0x1968, the LS buffer allocator 0x1670, job end
    0x2AB0), and the PM's interrupt handler (0x0A90, registers saved by code it writes on its stack, then the prefetch of the next job) runs once
    per job: ~6000 PM instructions per job, ~2700 jobs per frame in w1/w2. Both parts run at ~2.5 ns per SPU instruction; the PM is busy, not
    polling (its grab-loop spin is <1%), and block rebuilds cost ~1.2%.
  - Tried and dropped (dispatches fell 16-18%, fps unchanged in alternating runs): self-loops through indirect branches in single-block
    translations (the morton copy 0be98/0beb8), and inlining leaf calls (`brsl` to a one-block function returning through its link register)
    in cluster code. A fast dispatch costs ~7 ns; the cost is the instructions themselves, about 43 million SPU instructions per grid frame.
  - The reflection cube map (`foaDynamicCubeMap::Render`, 0x2F0D14, once per frame, all six faces, ~500 draws plus their cull and transform
    jobs) is ~20% of a grid frame: never rendering it (`F1CE_CUBE_SKIP=1`) gives 55 fps against 44. The game renders it every frame, so 30
    updates per second at its 30 fps. With `F1CE_60FPS` a frame that starts less than 25 ms after the last update now keeps the previous
    faces, and the main view's wait for the faces' job fences (0x2F0390, six `0x551228` waits) is skipped with it (the earlier hang came from
    that wait on fences of a pass that never ran). At 60 fps that is exactly 30 updates per second, below ~40 fps every frame. Hooks in
    `tools/recomp.py` HOOKS, `runtime/hle_cubemap.cpp`; `F1CE_CUBE_30HZ=0` turns it off. Grid 45.1 -> 48.4 fps over three alternating pairs
    (every pair better); a 70 s drive ran to the finish with no errors, reflections look the same. The faces are drawn inside the scene
    render 0x43B528, so three faces per frame (even frame times) would need that function taken apart.
  - `tools/recomp.py` now rewrites only the generated files whose text changed (a new hook rebuilds two PPU files, not 48).
  - New diagnostic `F1CE_SPU_DMA_STATS=1`. Next leads: a native job manager PM (the largest piece of SPU time left, but the game's own job
    API, interrupt-driven prefetch and allocator would have to be reproduced exactly), and the shadow map passes (~700 draws).
- **OpenGL start-up crash, SPU register allocation (2026-11-04, evening; Vulkan, scale 1.5, `F1CE_60FPS=1 F1CE_60FPS_NOHOLD=1`, Silverstone grid):**
  - The OpenGL "guest memory fault after a cold shader compile" (seen once on 2026-11-01) came back in a run that had to compile 169
    programs (51 s). OpenGL builds its program database on the RSX thread at the first command, and the PPU throttle in `timer_usleep`
    gives up after 15 s: the game then rewrote the first frame's command lists under the waiting RSX. The throttle now waits without a
    limit while that phase runs (`g_rsx_starting`). Cold test (`F1CE_SHADER_SALT=x F1CE_NO_PRELOAD=1`, 933 programs, 185 s): the PPU
    waited 181 s and the race started normally.
  - Translated SPU clusters were meant to keep the SPU registers in host registers (`SpuLocal`), but the store path called
    `SpuLocal::code_hit` out of line, which took the context's address: every register access was a stack load or store and the pc
    was stored at every instruction. `code_hit` is now inlined into a call on the thread (`SPUThread::code_hit`, out of line). Grid
    ~50 -> ~54.3 fps over three alternating pairs (every pair better); a 70 s drive had no errors and held 60 fps on the straights.
  - Tried and reverted: running clusters with channel instructions on local registers too (registers copied around each channel
    instruction, 32 more clusters): ~54.5 -> ~49 fps. Those clusters (mostly the job manager's) are entered often for short runs,
    and the copies in and out cost more than they save.
  - Shadow passes priced with the new `F1CE_SKIP_FN` (measurement only): skipping `RenderStaticShadows` (0x2F141C, one shadow map,
    ~160 draws) gives ~55 fps against ~50, skipping `RenderBlurredShadows` (0x2F1BEC, two maps of ~270 draws; the sun shadows of
    cars and the start gantry) ~56. The static map cannot simply be kept for a frame as the cube map is: its target (0x03060000)
    is drawn over by the blurred pass in the same frame.
- **Launcher options for weaker PCs: reflection updates, shadow resolution (2026-11-04, night; Vulkan, scale 1.5,
  `F1CE_60FPS=1 F1CE_60FPS_NOHOLD=1`, Silverstone grid):**
  - `F1CE_CUBE_HZ=<n>` replaces `F1CE_CUBE_30HZ`: reflection updates per second (default unchanged: 30 with `F1CE_60FPS`). The rule is
    the same as before for any rate: a frame that starts less than 3/4 of the interval after the last update keeps the previous faces.
  - Shadow maps: the three maps of a frame are drawn by `RenderShadowMap` (0x43F620): the static scenery into 0x03060000 (cleared), then
    in `RenderBlurredShadows` the same list of ~270 casters into 0x03860000 and over the static map (no clear between). The blurred pass
    also contains the screen-space passes (the receivers write a shadow mask into the main target, it is copied to 0x02190000, blurred and
    composited). Skipping `RenderBlurredShadows` whole on every other frame made the shadows vanish on those frames; skipping only the
    three `RenderShadowMap` calls keeps them: the receivers read the maps of the previous update and, while driving at ~6 ticks per frame
    (frame dumps), the shadows of the scenery stayed in place, so the matrices the receivers use belong to the maps. Moving cars' shadows
    lag by up to one update. As `F1CE_SHADOW_HZ=<n>` this gave on the grid (pairs alternating) default 52.0 / 51.4, 30 updates/s
    55.4 / 58.7, plus `F1CE_CUBE_HZ=15` and `F1CE_SHADOW_RES=0.5` 58.8 / 58.8, but the user saw the shadows under the cars blink
    at 30 updates/s and below: removed (2026-11-05).
  - `F1CE_SHADOW_RES=<k>`: the shadow maps (the only 1024x2048 targets) at a fixed multiple of their original size instead of the
    internal resolution; their depth buffers take the same scale (`DepthSurface::scale_x/y`, recreated when it changes). Checked at 0.5
    on Vulkan and 2 on OpenGL: the gantry shadow is in place, softer or sharper.
  - Launcher, General tab: "Reflection updates" (replaces "Reflection faces per frame", which saved renderer time only) and "Shadow
    map resolution".
- **Native job manager (2026-11-05, Vulkan, scale 1.5, `F1CE_60FPS=1 F1CE_60FPS_NOHOLD=1`, Silverstone grid):**
  - The job manager's policy module (guest 0x100be000, LS 0xA00..0x3580, shared by every SPURS workload) was ~30% of the
    SPU workers' time at ~2.5 ns per SPU instruction: its clusters contain channel instructions, so their registers stay
    in memory. Its hottest functions are now C++ (`runtime/spu_pm.cpp`), each entered at the head of its first block
    (`SKIPS` in `tools/spu_aot.py`) and leaving the local store, MFC state and the registers its callers read exactly as
    the SPU code does (quadword side values included):
    - 0x19f8, a job's buffer list (~65% of the PM's instructions with its helpers 0x2c00 / 0x2750 / 0x27b8 / 0x2848):
      buffer sets of 1 KB LS blocks in three job slots, 256-bit block maps, element choice by age and reuse of data the
      other slot already holds, write-back of conflicting outputs, the GETs (lists too) of the job's inputs;
    - 0x2d48 (DMA info of a buffer, tag allocation), 0x2ce8 + 0x2c80 (a job releases a buffer), 0x1670 up to 0x18e0 with
      0x2940 (job end: sets handed over, outputs flushed), 0x2288 (taking the next job from the queue; its GETLLAR /
      PUTLLC still go through the MFC, so the reservation rules are unchanged).
  - Interrupts: the PM's only event is the list stall-and-notify it raises itself (0x26e4, event mask 2). Functions run
    natively only where the original could take no interrupt inside them: 0x19f8 with interrupts off, 0x2ce8 (it opens
    a window at 0x2d14) with no event pending; 0x2940's notify is its last command, so the interrupt is taken at 0x18e0
    as before. Other cases go to the SPU code (none seen).
  - `F1CE_PM_CHECK` compares each function with the interpreter on copies of the SPU (dry DMA: puts logged, conditional
    stores into a private line copy). In a race: 0x19f8 87k compared (up to 8200 instructions, 36k with DMA), 0x2d48
    116k, 0x2ce8 47k, 0x1670 33k (27 with write-backs), 0x2288 36k: no differences, except 8 in 0x2288 in data fetched
    by plain GETs from lines other SPUs change between the two runs (wait counters).
  - Grid over three alternating pairs, same exe with `F1CE_PM_NATIVE=0`: 0x19f8 alone 54.5 -> 56.7, the first four
    54.4 -> 57.3 (every pair better); the job queue adds nothing measurable (failed PUTLLCs 192k -> 181k per second).
    A 70 s drive had no errors or warnings.
  - What is left of the PM: its DMA copies inside 0x19f8 (16 KB job data, lists), the queue atomics (~4% of worker
    samples), the interrupt entry 0xa30 (~2%, registers saved by code it writes on its stack) and ~20 small functions.
  - Later the same day, the interrupt entry (0xa2c, up to the event handler 0x21c0) and exit (0xa98, to the iret): the
    handler saves r0..r79 with 76 stores it writes onto the stack and calls, restores them the same way, and returns
    with `iret` or to a continuation in r78. Natively the same code words are written (the local store stays the same)
    and the registers saved and loaded directly. 32k checks each, every register compared: no differences.
  - Bug found on the way: native functions entered from cluster code with local registers got registers the cluster
    does not use from its local copy, where they are not valid (the interrupt entry saved a link register of 0xcc and
    an SPU jumped to the kernel area). `tools/spu_aot.py` now writes the cluster's registers back to the thread before
    the call there, and the native functions always work on the thread. The kernel-call fatal error prints srr0, the
    interrupt state and, with `F1CE_TRACE_WKL`, the last blocks run.
  - Grid, three alternating pairs: original 55.0 / 55.5 / 54.5 fps, native 57.9 in all three. A 70 s drive held ~60 with
    no errors.
  - Shadow passes priced again with `F1CE_SKIP_FN` (measurement only): 57.9 fps with them, 58.4 without the static one
    (0x2f141c), 57.5 without the blurred one (0x2f1bec), 58.6 without any shadow map (0x43f620), while SPU busy drops
    86% -> 67%. `F1CE_PROFILE` main-wait: the main thread waits on job counters (00551228) ~31% of its time and on the
    event flag ~9%, with all five workers busy on other jobs; the grid is limited by the job chain's latency here.
  - Without vsync (`F1CE_VSYNC=0`) the grid reaches only ~61 fps (62 with no shadow maps), with main sleeping 14-25%
    of its time and the renderer idle 0.6-2 ms per frame: the frame is close to the 60 fps pacing, and the 6-core CPU
    carries ~6.6-7.3 cores of load, so the remaining work competes for the same cores.
  - Tried and removed: the job runtime's command-stream loop (0x5a28 / 0x5c88 in the geometry jobs, the hottest job
    code in the SPU profile at ~5%: per command it copies 32 bytes of the stream into the frame six times and calls a
    handler from a table with r3 = context, r4/r5 = the two halves as vector arguments) as native code. Exact (207k
    checks; a first version broke the game because it did not set r4/r5: native replacements before an indirect call
    must set the callee's argument registers too), but six alternating pairs gave no fps change, so it was taken out.
- **Grid shake, root cause search (2026-11-05):**
  - The physics is tick-based: each tick runs 3 substeps of 1/180 s (0x116d38 for all cars, 0x11c150 tyre forces per car). The player
    car's state is in the heap around 0x38272000; on a shaking grid its tyre forces (0x382725d0..dc, ±4097 / ±3967 / ±3894 / ±3830 N),
    a second force set (0x38272640..4c, ±600) and the wheel values copied for rendering to 0x101106f0 (from 0x38272a40, written by the
    constraint builder 0x11ac0c) change sign on every tick: a period-2 limit cycle of the contact/tyre solver on a standing car.
  - It is bistable: the same setup sometimes settles (forces ~0.02 or 0) and sometimes stays in the cycle, depending on how the car
    arrives on the grid, so with/without experiments need several runs each. Single runs suggested a dependence on frame time (33 ms
    frames settled, 16 ms ones did not; the game's clock at 2x settled; the smoothed frame time is the float at 0x100ca4dc, read
    through the accessor 0x72bc0 by ~45 functions, none in the physics), but repeated runs showed unchanged builds settling too.
    Making non-blocking SPURS task-result reads wait did not remove it.
  - Open: a fix in the solver (damping the cycle of a standing car) or a hold that engages only while the cycle is present.
- **Grid shake, root cause found (2026-11-06):** it is the game's own wheel-spin integration, and the original has it too.
  - Car objects: 22 of 0x1390 bytes (0x367aefc0 + n * 0x1390 on the quick-boot path; the player is the last, car 21), passed as r3
    to the per-substep chain 0x117ed0 (wheels), 0x11b0dc (slip solve, calls 0x11ac0c), 0x11d66c, 0x11cf6c, 0x11c150. The render
    block 0x10110650 + id * 0x110 is copied from them by 0x16ebac (+0xa0 = car +0x910, +0xb0 = +0xa70, +0xc0 = +0xff0).
  - car +0x910 = the four wheels' angular velocity ω (rad/s), +0x6b0 = wheel radius 0.33 m, +0x38c = wheel inertia 3.0 (+0x390 =
    1/3), +0x510 = longitudinal tyre force (N). Each substep (dt = 1/180 s) 0x117ed0 does ω += dt * (-F * r) / I (pc 0x1187f0), and
    0x11ac0c computes the slip ratio as slip / max(|contact speed|, 16) (vrefp at 0x11b058), so below 16 the stiffness is constant.
  - With those constants the wheel's own feedback is ω - ω0 -> -(ω - ω0) * ~2.00 per substep (fit over consecutive substeps:
    K = 1080, gain dt * K / I = 2.0002): the stability limit of explicit Euler. ω swings ±0.19 rad/s on every substep and never
    settles; the amplitude is whatever the car arrives with, which is the "bistable" behaviour. The tyre force swings ±617 N with it,
    the suspension and body follow.
  - `F1CE_PHYS_PROBE=5` in normal 30 fps mode shows the same per-substep swing with the same amplitude: the original game has it.
    It is invisible there because a 30 fps frame is 2 ticks * 3 substeps (even: every frame sees the same phase); with
    `F1CE_60FPS` a frame is 3 substeps and the phases alternate on screen.
  - Not an emulation error: rounding `vrefp` results to 12 bits (the Cell gives an estimate, here exact) down or up left all nine
    runs shaking.
  - Debug tools: `PROBES` in `tools/recomp.py` (runtime code called before one instruction), `runtime/hle_physics.cpp`
    (`F1CE_PHYS_PROBE=<s>[,<ea of car +0x910>]` logs the ω update and the slip solve, `F1CE_PHYS_LOG` tyre-function calls),
    `F1CE_TICK_DUMP` takes several ranges and `F1CE_TICK_DUMP_FRAMES`. Small dumps only: a 96 MB dump slowed frames to 2 ticks
    and hid the swing.
  - Fix options (the 30 fps hold stays the default until one is chosen): change the game's low-speed tyre model (e.g. halve the
    wheel feedback below the clamp speed, or 4 substeps of 1/240 s per tick: gain 1.5, the swing dies within a tick, ~33% more
    physics time), or leave the physics as the original and draw the cars at the mean of the last two substeps (cancels the
    swing exactly, 2.8 ms of delay, needs the car transform fields).
- **CPU profile of the grid (2026-11-06, Vulkan, scale 1.5, `F1CE_60FPS=1 F1CE_60FPS_NOHOLD=1`, Silverstone, ~57 fps, ~7.1 cores):**
  - Main: job counters 00551228 28-32%, `cellSpursEventFlagWait` 10-13%, sleeping 11-19%; every main-wait sample has all five
    workers busy, so total SPU work is still the limit. (`gcm_interrupt` shows "100% fn 00489a2c": the profiler credits a thread
    waiting on a host condition variable to its last guest function; it is not spinning.)
  - SPU workers (`F1CE_SPU_PROFILE`): idle 13%, job manager ~24% (natively replaced parts included), job code ~62%. The PM's
    remaining hot pcs are MFC commands: 0x1eec / 0x1f24 issue the job-data GETs (list and 16 KB chunks), 0x22ac / 0x2388 are the
    job-queue GETLLAR / PUTLLC (~40k pairs per second per worker, ~22% of the PUTLLCs fail). Mean GET sizes are small (16-620 B).
  - New log line `SPU slow dispatch time`: 0.19 cores for all workers (~4% of their time), block rebuilds 0.045 (222k/s).
  - Renderer (`F1CE_HOST_PROFILE_RSX`): draw 21.8%, driver ~13%, front end loop 9.7% (~125k commands per frame), hash_range 8.9%,
    hash_fp 2.9%, sleeping/semaphore waits ~16%; idle ~1.5 ms per frame.
  - No single remaining item is above ~4% of a thread; with ~0.26% fps per 1% of SPU work saved, the cheap leads are used up.
- **Grid shake fixed by filtering what is drawn (2026-11-06, option (b) chosen by the user):**
  - Only the player car runs the full substep physics: 0x17b200 is its tick (3 calls of 0x116d38, one per substep; the other
    cars take a simpler path), 0x117ed0 is the first function of each substep of every car.
  - `runtime/hle_physics.cpp`: at the start of each substep (hook on 0x117ed0) the car object (0x1390 bytes) is copied; after
    the tick (hook on 0x17b200, which runs the original and then returns) each 16-byte quad whose words are zero or normal
    floats in the three states gets x = s3 - (s3 - 2 s2 + s1) / 4 (s1, s2: start of the last two substeps, s3: end). That
    removes a period-2 component exactly and leaves steady motion without delay (error a * dt^2 / 4). Before the next tick
    the physics values are put back (each word that still holds the filtered value), so the simulation is the original's;
    a tick that runs no substeps (some do) gets the previous filter again.
  - Fields with the swing (12 substep snapshots): orientation rows (+0xb0..+0xd8), wheel matrices (+0x1c0..+0x218),
    velocities (+0x220..), positions (+0x3d0, +0x3f8), wheel world positions (+0x840), wheel angles (+0x900), ω (+0x910),
    suspension (+0xa70), forces and slip (+0x4a0.., +0x4e0..+0x51c). The body object (+0x140) has none.
  - Check: one tick per frame (`F1CE_TICKS_FIXED`) and 12 frame dumps: without the filter the whole image moves ±1 px on
    alternate frames (mean frame difference 2.95); with it 0.2 and no shift. The probe still shows the physics swing.
    A 40 s drive was clean. On by default with `F1CE_60FPS`, and the 30 fps hold is off then.
  - Note: the tick dump (`F1CE_TICK_DUMP`) is taken on the RSX thread at flip time, so it can see the car during the next
    tick (restored values): use frame dumps to judge what is drawn.
- **CPU time for smaller machines / Steam Deck (2026-11-06):** goal a steady 30 fps on a Deck (4 Zen 2 cores / 8 threads,
  ~0.6x the per-thread speed of this Ryzen 5 5600G).
  - Waiting threads used CPU: in the original 30 fps mode the process took 5.9 cores with the SPU workers 49% busy (main 0.99
    core, renderer 1.00, each worker 0.72). New blocking waits (`LineWait`, core.cpp / ppu_runtime.h): a thread registers the
    128-byte guest line it polls and sleeps on a futex (WaitOnAddress / futex) until a writer of that line wakes it, 1 ms at
    most. Writers that wake: SPU DMA puts and list puts, PUTLLC / PUTLLUC and PPU atomics (`line_written`), HLE updates, the
    RSX's reference / semaphore releases and GET; plain PPU stores do not, except two probes after the game's own stores
    (`PROBES` in tools/recomp.py): the flip handler's label (0x489aa8) and libgcm's PUT (0x48b050).
  - Users: the job manager's job-counter waits (`PPU_SPIN`, 0x551228 / 0x5513bc: 20 us spin, then the counters' lines),
    libgcm's wait for the RSX reference (13000-19000 `usleep(30)` per second from 0x4ef074) and the PPU throttle
    (`rsx_ref_wait`), SPURS event flag and queue waits, idle SPU workers (the ready counts' line), the RSX's semaphore
    acquire (the flip handler's label) and its idle FIFO (PUT).
  - SPURS tasks (~500 per second, ~250 us each): a pool of task threads instead of a new thread per task (one is created
    only when none is idle, so tasks waiting for each other never block). Main and the task threads run above normal
    priority (critical path).
  - 30 fps mode, full CPU: 5.9 -> 4.0 cores (main 0.32, renderer 0.44, workers ~0.52 each). 60 fps mode, grid, three pairs
    against the old behaviour in the same exe: 57.6 -> 59.2 fps and 7.3 -> 6.1 cores; a 60 s drive at 59.4 fps on 4.7 cores.
  - Smaller machines (`F1CE_CPUS`, 60 fps mode uncapped, scale 1): 6 logical CPUs (3 cores) 32.0 -> ~38 fps (task pool
    32 -> 37.5 in three pairs, priorities +3% in four pairs), 8 logical CPUs 49 fps before the pool. 4 workers instead of 5
    are worse (~32 vs ~38); 4 logical CPUs are too few (12-14 fps).
  - The original 30 fps mode on 6 CPUs gave only 28.8 with dips to 26.8 (it holds the next frame back to a vblank); 60 fps
    mode with `F1CE_FPS_CAP=30` holds 30.0 on 6 and on 8 CPUs, 60 ticks/s; a 60 s drive on 6 CPUs held 29.9-30.0.
    `F1CE_CUBE_HZ=15` saves ~10% more (6 CPUs uncapped 33.5 -> 36.7).
  - Steam Deck estimate (never run there): ~32-36 fps uncapped on the Silverstone grid, so 30 with a small margin. Settings:
    Vulkan, 1280x800, "Up to 60 fps" + "Frame rate cap 30", reflections 15 per second. Under Proton the waits map to Linux
    futexes; the native Linux build still has no renderer.
- **Quick boot to the Press Start screen (2026-11-05):**
  - `F1CE_SKIP_INTRO=1` (launcher: "Skip the language menu and the intro") and `F1CE_LANGUAGE=<name>` (launcher: "Language"),
    `runtime/hle_boot.cpp`. Press Start now shows ~7 s after launch, against the language menu, then the logos (~5 s), then a load (~4 s) and the
    whole intro movie before.
  - The front end is Lua in `offline.wad`: Lua 5.0 instructions (op bits 0-5, C 6-14, B 15-23, A 24-31, constants from
    RK 250) in a 5.1-style container (`\x1bLuaQ`, format 1, little endian, float numbers; function: source, line, 4 bytes,
    lineinfo, locvars, upvalues, constants, protos, code); `tools/luadis.py <wad> <offset>` disassembles a chunk. The boot decisions go through properties of the game object, so the
    skip only sets the state the game itself reaches on other paths:
    - `Init/Language.lua` (the boot Init graph, after `NoPads`) skips its menu when `game.initBoot().firstBoot == 0`, applying
      `bootLanguage` with `game.language` (and mph/km/h). That flag (byte 0x10040010) is cleared by the boot code only when the game is
      started with a `{language}` argument, the return from `ONLINE.BIN`; `GameOrProfileMainSelector.lua` then skips Press Start for
      the profile autoload, so only the first `initBoot` call (Language.lua's) sees 0. The logos come with the menu path and go too.
    - `bootLanguage` (0x100C7620) is the system language mapped by 0x48F88; game codes (switch at 0x247878): 0 english,
      1 german, 2 french, 3 italian, 4 spanish, 5 finnish, 6 japanese, 7 american, 10 portuguese.
    - `GameOrProfileMainSelector.lua` plays the intro unless `game.attract()` (byte game + 0x70F4) is true, which `Attract.lua`
      sets after the intro: set at its first read, the selector goes to `DoStartScreen` (`Splash.lua`).
- **Freeze loading a Time Trial (2026-11-07, user log, Monaco):**
  - Main thread in `sys_lwmutex_lock` (audio mutex) owned by Audio_Thread, which held it in fn 0x4D31CC: a usleep(500)
    loop over its three job lists (fn 0x551358: min of queue head and per-SPU halfwords >= the list's count at +0x26).
    Every thread idle, no SPURS report after the load (a report needs a run to end). Read from the live process: list
    w6 counted 12 jobs, its queue line had top = head = 11 and entry 11 empty. The append (fn 0x55165C) stores the entry,
    then the top halfword, with plain stores; both were gone: the job manager's PUTLLC of the same 128-byte line (its head
    update) compared the line and then copied its old image back over the stores that landed in between. On the Cell any
    store loses the reservation.
  - Fix (`spu.cpp` putllc_store): each changed doubleword is swapped in with a compare-and-swap against the reservation
    copy; a store found in one fails the PUTLLC (doublewords already swapped are put back). PUTLLC failure rate unchanged
    (~24%). Not reproduced on demand; likely the same class as the older rare race-start freezes. The missing loading-screen
    background was probably only the frame shown when main stopped (not checked).
  - Watchdog now prints the SPU workers (workload, pc), every workload's ready count / running / idle time and the job
    manager queue heads, and for fn 0x4D31CC the three audio job lists (target, top, head and SPU slots).
- **Pit stop SPU code translated (2026-11-07):** a pit stop ran ~30 s of untranslated SPU code (40-60 M interpreted
  instructions/s, 50-52 fps instead of ~60). User recording `dbg/spu_blocks_pit1.txt` (223 blocks) added with
  `tools/spu_aot.py` (3696 blocks, 602 clusters).
- **Second Time Trial freeze, open (2026-11-07, Monaco, flying lap after a Silverstone race):** main in fn 0x5513B8 waiting
  for job list w2 (queue 0x10C29100) to reach 2330; jobs 2326-2328 (binary 0x100A1280, the in-order job type of w1/w2)
  spin on three SPUs. Each such job waits until the first incomplete job, from the per-SPU done windows at 0x10414F00
  (base + 96-bit mask per SPU), is within 95 of its own index (the PM's job index, r80). Entries 747-2325 are skips
  (kind 3, reserved by fn 0x48A948 -> 0x5515D0 with the count at object +0x20 in fn 0x43A11C), so the window never
  gets there. The original PM code (0x2288) skips kind 3 like the native one. In normal races (Silverstone, Monaco Quick
  Race, scripted Monaco Time Trial) skip runs (~100k/s, up to ~3400) come only at the end of a list, the next job being
  job 0 of the reset list; a job after >= 96 skips mid-list was seen only in this freeze. Not reproduced; cause (a wrong
  reserve count, a missed list reset, or emulation timing) unknown. Dumps (guest 0x10000000/0x30000000, LS and registers
  of the three SPUs) in the session scratchpad freeze2/. `job queue skips` line in the SPURS report; `F1CE_PM_SKIP_LOG=1`
  logs the job after >= 96 skips (over several grabs). Time Trial by script: IN="9:start,13:cross,17:cross,21:down,
  23:cross,27:cross,37:cross" (garage, leave), any track with `F1CE_QR_TRACK`.
- **Second Time Trial freeze: cause found (2026-11-07):** the cube map skip of `F1CE_60FPS` (hle_cubemap.cpp, every other
  frame at 30 updates/s). Both frozen lists were cube-skipped frames (no six face groups): main view, a reserve of ~1580
  skips, then ordered jobs (operation bytes `01 00 02 00 ... 03`) whose 95-job window cannot cross the reserve. With
  `F1CE_CUBE_HZ=0` the user drove 3 laps of Monaco Time Trial without a freeze (it froze ~20 s into the lap twice before).
  Left as it is for now by the user's choice (no per-mode rule such as "never skip in Time Trial": the same can happen in
  untested places); the launcher's 60 fps option now carries a warning. A real fix has to keep the job list as the game
  builds it when the pass is skipped, or not skip it.
  - Other 60 fps problems reported by the user (not investigated): shadows flashing at random, pit stop animations wrong,
    odd audio (sounds as if the audio buffer were tied to the frame rate).
- **Interlagos race freeze: job list race, fixed (2026-11-07):** two test users froze at Interlagos minutes into a race
  (Vulkan, NVIDIA; one in 30 fps mode with no cube map skips, so the cube skip above was not the cause there). Same
  signature as the Time Trial freeze: main in fn 0x5513B8 waiting for the end of a frame list, three in-order jobs of
  binary 0x100A1280 spinning at 0x90e8-0x96e8 because a long run of skip entries sits before them.
  - Reproduced here by toggling pause every 3 s during an Interlagos race (paused frames have almost no game update, so
    main ends one frame and starts building the next within microseconds): froze in 5 of 7 runs of ~6 min, also with
    `F1CE_PM_NATIVE=0`. Script pattern: `F1CE_QR_TRACK=brazil`, throttle held, `START` every 3 s from 75 s.
  - How the frame lists work: all jobs carry pre-assigned, increasing RSX command offsets (descriptor +0x4C) and the
    in-order ones (+0x30 = `01000200`) chain through the lock line 0x10414E80 (+0x30: next in-order index, command
    offset) and the per-SPU done windows at 0x10414F00 (base + 96-bit mask; an in-order job runs only within 95 entries of
    the first unfinished one; skip entries never finish). Main (fn 0x43A11C from 0x43B0A8) reserves ranges of skip
    entries (fn 0x48A948 -> 0x5515D0) and pushes a w0 writer job for each; the w0 jobs write the real jobs into the
    reserves (plain jobs in fixed groups, the last group always flush against the in-order reserve; in-order jobs at the
    lock's next index). At frame end main waits for w0 (fn 0x489C90 -> 0x55127C), waits for the previous list (0x5513B8)
    and resets it (0x55221C), compacts the current list in place (fn 0x48AC34: non-skip entries to the front, the rest
    skips) and kicks it.
  - Causes found with the new trace (`F1CE_JOBLIST_LOG`): (1) the SPURS scheduler's rule 2 (join a workload busy for
    > 1 ms) also admitted SPUs into a finished frame list whose ready count the job manager had cleared; such a PM took
    the next frame's reserve (2820 skip entries) while main was still building it, the writers then wrote the jobs behind
    the queue head (logged as `behind its head`) and the frame lost them; (2) the job manager's per-SPU halfwords, which
    the PPU waits read, briefly omit a job the grab took before it is in a PM slot, and the last PM of a list can still
    take entries between releasing its halfword and leaving: main's wait could return early, and in one capture main
    compacted a list 0.3 ms before a w0 job appended its last in-order jobs (they landed behind thousands of skips).
  - Fix: rule 2 only joins workloads that still signal work (ready count > 0; `F1CE_SPURS_JOIN_IDLE=1` = old rule);
    the native grab lists taken jobs until they ended and left their PM slot (`runtime/spu_pm.cpp`, g_taken), and
    probes at the returns of the PPU job waits (0x551278, 0x551354, 0x55140C) also wait for those, plus, after the
    waits for a whole frame list (0x5513B8) and for w0 (0x55127C), for the queue's job managers to leave the workload
    (bounded to 20 ms; `job waits:` line every 5 s when it waited, `job wait long:` for waits over 2 ms). The taken-jobs
    part needs the native PM (`F1CE_PM_NATIVE=0` keeps only the scheduler rule and the workload exit wait).
  - Result: pause repro 0 freezes in 12 runs (8 at 30 fps, 4 at 60 fps, ~6 min each); the same exe with
    `F1CE_SPURS_JOIN_IDLE=1` froze again; without the w0 exit wait 1 of 4 runs froze (compaction race). Grid A/B
    against the previous build (3 pairs, 60 fps mode): 45.5 vs 45.5 fps, 1% low ~39 both; 150 s Interlagos drive at
    30 fps: 1% low 18.9 before, 19.6 after. Normal racing: extra waits at most ~60 us (about 0.1 ms per second); while
    toggling pause, 1-19 waits over 2 ms per 6 min (median 3.3 ms, at most 20 ms: a job manager still inside the
    workload, likely a host thread that lost its time slice).
  - The Time Trial freeze above has the same shape (in-order jobs, a reserve of skips, more in-order jobs) and was
    probably the same race; the cube map skip only changed the timing (not retested).
  - Lessons: a host scheduler heuristic that lets an SPU into a workload the game did not signal breaks producer/consumer
    protocols that rely on the ready count; capture the freeze cycle, not the first job wait (the watchdog dump now fires
    on the same wait twice in a row); a deadlock that leaves the RSX replaying the last frame still shows "fps".
- **Linux build and AppImage (2026-11-07):**
  - The Linux build now uses the SDL host with the OpenGL and Vulkan renderers (it was headless). Runtime changes: GL
    1.0/1.1 entry points come from the loader outside Windows (`GL_FUNCS_1X` in `rsx_gl.cpp`: nothing links libGL),
    `F1CE_CACHE_DIR` and a portable shader cache folder (`/proc/self/exe` on Linux), thread names
    (`pthread_setname_np`), `F1CE_CPUS` (`sched_setaffinity`), raised priority for the critical-path threads through
    `setpriority` (usually refused without `CAP_SYS_NICE`: then logged once, all threads equal), SDL app metadata (app
    id `f1ce-recomp` for the window class and the audio stream), missing includes. Windows behaviour unchanged.
  - Cross build: SDL needs its backends' headers and the sonames it later loads. `tools/linux_sysroot.py` takes them
    from Debian 10 packages (glibc 2.28, the zig target); `tools/pkgconfig.py` answers SDL's pkg-config queries from the
    sysroot (PulseAudio, D-Bus). The sysroot holds copies instead of symbolic links (no symlink privilege on Windows),
    which made SDL load the development names (`libX11.so`, missing on systems without -dev packages): the toolchain
    file points SDL's `<NAME>_LIB` entries at the versioned files, so it loads `libX11.so.6`, `libpulse.so.0`,
    `libasound.so.2`, `libudev.so.1`. zig cannot emit SDL's precompiled header (`CMAKE_DISABLE_PRECOMPILE_HEADERS`).
    SDL backends: video x11 (dynamic), audio pulseaudio and alsa (dynamic), libudev, D-Bus; no Wayland.
  - Result: `build-linux/f1ce` needs libc, libm, libpthread, libdl and ld-linux only, symbol versions up to GLIBC_2.27.
  - `linux/make_appimage.py`: SquashFS 4.0 writer (zlib, no fragments, 128 KiB blocks) verified with PySquashfsImage
    on a 746-file test tree (directories over 256 entries, multi-block files) and on the AppImage itself (image at the
    runtime's ELF end, contents byte-identical). 15.8 MB.
  - `linux/AppRun`: game folder detection and picker, zenity settings dialog, Steam Deck defaults, XDG folders; tested
    with dash on fake folders and a fake zenity (first run, settings round trip, environment over file, Deck defaults
    in game mode, dialog choices over Deck defaults).
- **Audio workload print hang (2026-11-08):**
  - User report: music stopped in the menus, then the Time Trial loading screen froze. Watchdog: SPURS wkl 4 (audio)
    parked on spu4 at pc 0x160b8 since its 356th run; Audio_Thread in `sys_lwmutex_lock` (10cef478) owned by main, main
    in `sys_cond_wait` (0x86000009) under fn 0x5e217c.
  - The audio job printed through `sys_spu_thread_send_event` (port 15, data1 = LS 0x3fdb0, saved registers): the
    routine (`wrch OutMbox; wrch OutIntrMbox; rdch InMbox; ...; rdch InMbox`, found in guest memory at 0x1006132c and
    copies) waits for a second word from the PPU-side print handler. 0x160b8 is that second read. Tasks already got the
    completion (`event_needs_completion`, TerrainCollider); workload SPUs did not. The same hang is in an old run
    (dbg/opt_d7, 5 s in). Fix: workload SPUs complete the second read too (reset each run); `spurs_send_event` logs the
    printed text for tasks and workloads (`print:` in the send_event line).
- **Line wait slots leaked on thread exit (2026-11-08):**
  - User crash loading a career Grand Prix after a long session (similar ones entering the driver preview):
    `FATAL: line_wait: more than 16 waiting threads` in a new 'AsyncRender' thread. Each host thread that ever did a
    line wait (gcm label/flip waits, job manager waits) took one of 16 slots for good; the game starts a new
    AsyncRender thread for every loading screen, so the 10th one (plus main, SPU workers, renderer, ...) found none.
  - Fix: slots are a bitmask pool; `line_wait_thread_exit()` (PPU thread exit) clears the slot's lines, its waiter
    count and returns it. Smoke test (menus into a quick race, 5 AsyncRender threads) clean.
  - Not related: a tester's crash at the first race load on Vulkan / Intel UHD Graphics
    (`TEST_LOGS/f1ce_recomp_crash_on_racestart.log`, 70 s, 6 AsyncRender threads) is `vkWaitSemaphores` timing out
    after 5 s (VK_TIMEOUT) on a submitted serial: the GPU did not finish the first race frames. Open; OpenGL advised.
- **Audio timing with 60 fps (2026-11-08):**
  - User report: other cars' and external sounds broken at 60 fps, worse after a long session, fine at 30 fps.
  - The game's mixer (Audio_Thread, guest prio 100; fn 0xAA4E8 every ~1.3 ms: `usleep(1333)`) compares the cellAudio read
    index with its write index (+0x106CC) and mixes until it is two blocks ahead: the next block is due 5-11 ms after it
    is mixed. If the read index gets past the write index, the distance taken mod 8 is above 1 and it mixes nothing
    until the ring comes round (~35 ms of silence). Its per-tick update (fn 0xA0908) runs in the tick loop of 0x2494A4,
    so the game side does not follow the frame rate there.
  - Our side was fragile in exactly that window: the output thread at normal priority (below main and the SPU workers,
    ABOVE_NORMAL), `sleep_for` (~2 ms late on Windows), a burst of blocks after a late wake (which runs past the
    game's write index), a fixed period with no relation to the device clock and an SDL queue near empty (gaps on each
    late wake), and Audio_Thread itself at normal priority under main. 60 fps loads the CPU more, so all of these occur
    more often.
  - Changes (`hle_misc.cpp` audio_loop): precise sleep at HIGHEST priority; one block per period, the time of a late
    wake dropped instead of a burst; the period follows the SDL queue (target 30 ms, at most 2% faster or slower); blocks
    copied two periods late (`F1CE_AUDIO_LAG`); SDL limit raised from 100 to 250 ms as a backstop. PPU threads with
    guest priority 100 or better (Audio_Thread, AsyncRender) get main's host priority (`core.cpp` thread_body).
  - Quick races, 2.5 min each on this machine: 60 fps and 30 fps both had no late wakes and no lost mixes, one late mix
    per run played thanks to the lag, queue 25-36 ms, device clock ~0 ppm against the host clock. The fault did not
    show on this machine in that time, so the user still has to test the long 60 fps session. If the sound is still
    wrong while the `audio out:` lines stay clean, the cause is in the game's sound code at 60 fps (per-frame 3D or
    grain engine updates), not in buffering.
  - User test (Quick Race Silverstone, 60 fps): still broken, most audible during the pit stop when cars pass the
    finish line. Its `audio out:` lines were clean (no lost mixes, underruns or drops, queue 26-34 ms, device clock
    +237 ppm), so buffering is ruled out. Also ruled out: the 8-channel port (channels 2-7 stay silent: the game follows
    the stereo output state) and clipping (peaks below 1.0 at 30 and 60 fps alike). Other cars use the grain engine
    (`Audio/grainengine/<team>_external`, code around 0x5B000-0x5F000). Not found yet: which of its updates runs per
    frame. `F1CE_AUDIO_WAV` added to record the same moment at 30 and 60 fps.
  - User: the sound crackles at times, and the pitch is affected too. Sound engine ("AudioEE", 0x5B0000-0x5D0000): the game
    queues commands that Audio_Thread runs (fn 0x5BBB38, jump table 0x5BBBD0, ~100 commands, probe at 0x5BBBB4). Counted
    per second, every 3D command follows the frame rate: 75-78 (listener matrix rows: two axes, position, velocity) once per
    frame, 67/68 (emitter position at +0x14 / velocity at +0x24) and 62 (3D update of a source, fn 0x5C8260) per source per
    frame. Vectors are fixed point, 4096 = 1.
  - fn 0x5C8260 finds the nearest listener, then distance attenuation, pan and the Doppler pitch
    `(0x136000 - ((v_listener - v_source) . dir >> 12)) / 0x136` (speed of sound 310), passed to each voice of the source
    (virtual +0xC). The listener velocity is the player car's velocity from the frame before.
  - Traced positions and velocities (quick races, the player driving and the player left on the grid while the field
    passes) are clean at 60 fps: velocity = movement per tick (x 60 per 1-tick frame, x 30 per 2-tick frame), smooth,
    with no jitter beyond the car's real acceleration. So the Doppler inputs are correct. What does change: each voice
    gets a new volume/pan/pitch 60 times a second instead of 30. If a voice steps or crossfades on each change, that
    doubles the steps during a fast pass-by. `F1CE_AUDIO3D_HZ=30` puts the source updates back on a 30 Hz grid (checked:
    29.9 updates/s per source at 60 fps, race and audio unaffected); to be judged by ear in the pit stop scene.
  - User: `F1CE_AUDIO3D_HZ=30` changed nothing; recordings of the pit stop at 30 and 60 fps
    (`REFERENCE/CAPTURE_PITSTOP_AUDIO_BUG`). Spectrograms: at 30 fps the passing cars are clean harmonic lines with smooth
    Doppler sweeps, at 60 fps the same harmonics are smeared (fast pitch wobble), no dropouts in either.
  - Command 15 (object +0x18 = value) also doubles with the frame rate, but its objects are slow triangle sweeps (0..32678,
    163 per frame), not engine sounds. The engine sound of a car is fn 0x4C6280 (virtual), run by the audio thread once
    per mix block (187.5/s at both rates): it pops one entry of the car's sound ring (car +0x1170, 16 x 32 bytes, read
    index +0x1374, `0x10F444` pushes one per physics substep: +0x14 revs, +0x18 throttle, +0x1C) and feeds the grain
    engine update fn 0x5CF28 (dt constant 1/180 at 0x10110804).
  - Traced grain engine inputs (`engine_snd.csv`): at 60 fps the AI cars' throttle jumped 0 <-> 1 and the rev ratio
    zig-zagged while braking (7.6 throttle and 7.2 rev reversals per second per car, against 2.9 / 0.14 at 30 fps).
    `F1CE_SHAKE_FILTER=0` brought them back to 2.5 / 0.09; bisected with `F1CE_SHAKE_RANGE` to 0x1110-0x1250: the shake
    filter treated the sound ring as car state and wrote filtered mixtures of unrelated ring entries between ticks, which
    the audio thread then played. Fix (`hle_physics.cpp`): the ring (0x1170-0x1370) is not filtered. After: 2.7 / 0.11 at
    60 fps with the filter on. Confirmed by the user by ear (pit stop, 60 fps).
- **"QUIT GAME" button in the menus (2026-11-08):**
  - User request: a QUIT GAME entry at the bottom centre of the menus, in the game's font, chosen with the pad, closing
    the game like Alt+F4. It is drawn by the navigation bar (between BACK and SELECT, same pen as those labels); moving
    past the last item of a menu (or Up from the first) gives it the focus (the game's red chevrons on both sides, the
    menu's cursor hidden), Up/Down leave it, SELECT calls `os.exit`, which the runtime turns into the window-close
    shutdown (CELL_SYSUTIL_REQUEST_EXITGAME, "Shut Down Complete", exit 0). Text menus and config menus (options);
    screens without a menu (tables, notices) show the label but cannot focus it. Only the 2D front end: not over a 3D
    scene (garage, race pause menus), which the script asks with `os.getenv("F1CE_SCENE3D")` (hooked, >= 800 draws). German/French/Italian/Spanish/Finnish/Portuguese labels from `game.language()`.
  - Done as Lua source: the game links the Lua 5.0/5.1-work parser, so `runtime/hle_frontend.cpp` compiles its patch with
    `luaL_loadbuffer` (0x5A3CF8) after each script the loader (0x7521C) runs. The patch wraps methods of the shared menu
    classes (`gClassTextMenu`, `gClassConfigMenu`, made true globals by the engine's `xmove`) and `NavigationButtons.onRender`
    (found through `getfenv` of a NavigationBars.lua function; screen scripts run in their own environments).
  - Lua errors use setjmp/longjmp, which translated code cannot do (longjmp returned to its caller): `luaD_rawrunprotected`
    (0x58DE18) and `luaD_throw` (0x58DDA4) now run on host exceptions, so `pcall` works; an unprotected error is logged
    before the game's panic exit (the engine calls pad handlers unprotected).
  - Pitfalls: the parser allows at most 16 operators in one expression chain; host code must keep Lua stack positions as
    indices (`lua_gettop`/`lua_settop`), since running Lua can reallocate the thread's stack (a saved `L->top` corrupted
    the engine's next push much later and sent the bisection after unrelated causes); MainMenu animates its picture from
    `mPreviousMenuItem`, which is 0 until the first real move, so the focus step sets it as a move does.
- **PGO + LTO, and SPU polling on small machines (2026-11-09):**
  - PGO + ThinLTO release build (see [Build](#build)): grid 55.8 -> 58.2 fps uncapped (3 A/B pairs).
  - CPU proxy (`F1CE_CPUS`, 30 fps mode, scale 1): 12 and 8 CPUs held a 1% low of ~28 on the grid, 6 CPUs only 18-22, and
    heavy rain at Spain on 6 CPUs had 2.4-4.9 s stalls (none on 12 CPUs). During a stall main waited in fn 0x55127c while
    four SPUs sat in one workload polling: in-order jobs at 0x90e8-0x96e8 or job managers rescanning thousands of skip
    entries (7-12 M GETLLAR/s). On the Cell polling is free; here each SPU is a host thread, and the pollers took the CPUs
    from the threads they waited for.
  - Fix (`runtime/spu.cpp`, GETLLAR): after 8 reads in a row of an unchanged line (same write generation) the SPU thread
    yields. 6 CPUs: rain 1% low ~20 -> 24.7 with no stall in 4 runs (old behaviour: stalls or 650 ms frames), dry grid
    18-22 -> ~28; 12 CPUs uncapped grid unchanged (58.8 / 58.8). `F1CE_LLAR_SPIN=1` = old behaviour (A/B).
  - Diagnostic: a workload run longer than 1 s logs `long run:` (pc, reservation line) and saves the worker's LS
    (`long_run_w<k>_<n>.bin`). The `F1CE_SPU_PROFILE` sampler is biased on `F1CE_CPUS` proxies (it runs when workers
    block): take SPU hotspots from full-CPU runs. The heavy-rain sweep of all tracks found only one untranslated block.
  - SPU host profile in heavy rain (12 CPUs; `F1CE_HOST_PROFILE` now reads the f1ce.map next to the exe): dispatcher
    `SPUThread::run` 8.6% of worker samples (its hottest instruction is the dispatch-cache entry load), DMA emulation ~8.5%,
    the rain job's loop (cluster 0x47a8) 3.7%, the job command loop 2.5%, everything else under 1.2%.
  - The rain job (workload 3, one SPU, so its time is latency) searches up to 1024 triangles for the one under a point in
    the x/z plane (04824-048cc); only lane 1 of its quads decides. `spu_fast_tri_search` (`runtime/spu_ops.h`, a SKIP in
    `tools/spu_aot.py`) tests eight triangles per pass with AVX2 gathers and the same operations (sat, fused fnms), stops
    at the first hit and lets the translated code run that last pass, so every register comes out exact (only dead lanes
    1-3 of r10 differ). `F1CE_SPU_CULL_CHECK=1/2`: 12k searches compared, 0 differ (also with NaN/infinity input).
    Workload 3: 3.8% -> 0.7% of all SPU samples; 6-CPU heavy rain, 4 pairs: 1% low 23.8 -> 24.1, p99 47.6 -> 46.9 ms,
    4.41 -> 4.32 cores (better in every pair, small). `F1CE_SPU_NOFASTSEARCH=1` = translated.
- **In-game cameras (2026-11-09, `runtime/hle_camera.cpp`):** the player camera is a PlayerCam object (vtable 0x100475f0,
  constructor 0x36fa28, per-frame update 0x36f0e8 hooked). It follows the car of its controller (+0x14 -> car +0x24) and
  cycles through a list of camera ids (0 external, 1 far, 2 TV pod, 3 TV pod offset, 4 cockpit, 5 nose; 0xb-0xd split
  screen), the ids the Lua Camera Options menu knows as `cameranose` .. `cameraexternalfar` (game object +0x6fb4..). Every
  car has a camera set (controller +0x58): a 0x40-byte record per id with the position and look-at point in car space,
  half the vertical fov in radians, near plane and a chase/fixed flag (+0x3c); the update writes the camera's world
  matrix to its output +0x80 and the view matrix to +0xc0. Findings: the fov stored (0.619 for the TV pod) is the half
  angle (the frame's horizon confirms ~71 degrees vertical), the game's TV pod camera already sits on the roll hoop.
  - Onboard TV camera: camera 3 (the user wanted the second TV pod view replaced, the central one kept) is rewritten
    from camera 2's position with `F1CE_TVCAM_*` offsets (defaults up 0.10, back 0.05, tilt 20 degrees, fov 68) matched
    on the Honda against a 2005 BAR Honda onboard shot in four scripted iterations (`dbg/cam2`..`cam6`): a narrow
    lens (50 degrees) made the front wheels far too large, a camera 0.45 m back looked through the airbox. Live tuning
    on the numpad (`F1CE_TVCAM=tune`), values saved to `tvcam_tune.ini`.
  - Chase cameras turn with the right stick (`F1CE_CAM_ORBIT`): the output matrix is rotated about the car position
    (yaw about the world up, pitch about the camera's right axis, limited -15..70 degrees) and the view matrix rebuilt;
    smoothed over ~0.25 s so it springs back. Verified with `F1CE_CAM_ORBIT_TEST=90,20` (`dbg/cam4`). Keyboard I/J/K/L
    act as the right stick.
  - Crash fix (2026-11-10): Time Trial (guest memory fault on its first camera update, read at 0xb6f166d8) and
    leaving a Quick Race crashed with the TV camera on. The hook took the camera set from PlayerCam +0x160 before
    calling the update, but the update refreshes +0x160 itself (when the output's controller +0xc differs from the
    cached +0x14, the set becomes controller +0x58), so after a car change it still pointed at the previous car's freed
    or uninitialised set and camera 3 was read and written there. The set now comes from `out +0xc -> +0x58`.
- **Launcher video options: motion blur, heat haze, car detail, texture and reflection resolution, static reflections
  (2026-11-10, `runtime/hle_gfxopts.cpp`):**
  - Motion blur: the Post Effects settings (`DefaultPostEffects.txt`, built in 0x4583A0) hold `Motion Blur.Enable` at
    +0x418, read only through 0x447704 by foaTrackModel's render; the game itself clears it in some camera modes.
    `F1CE_MOTION_BLUR=0` makes the getter return 0.
  - Heat haze is the particle effect `Effects/EngineHeat.bpe`, index 2 of the effect manager's 28 pools (two per car,
    slots 4 and 5 of 0x322714). `F1CE_HEAT_HAZE=0` makes the pool take 0x2F2CEC return no instance for it, a case the
    game already handles (empty pool).
  - Car detail: car models do not pick their detail level from occlusion counts (counts x0.001 and x1000 changed no draw
    or vertex count). 0x3065F0 / 0x312900 compare the fov-scaled squared camera distance (car +14020) with 15 m (225 at
    TOC 0x70E4A8) and the table 25, 50 m (0x1000E664). `F1CE_CAR_LOD=<k>` scales the three once. Grid vertices: x0.25
    619k, original 653k, x4 744k.
  - `F1CE_TEX_RES=1/2` leaves the largest mip levels out of mipmapped textures (both renderers start the image at that
    guest level), `F1CE_CUBE_RES=<k>` scales the 256x256 cube faces as `F1CE_SHADOW_RES` does the shadow maps,
    `F1CE_CUBE_STATIC=1` renders the cube only during a scene's first 2 s (grid draws 2968 -> 2526).
  - Checked by scripted Silverstone races, Vulkan and OpenGL, everything on at once: no new warnings, image as expected
    (softer textures at quarter size). Not yet checked by the user in play.
- **Modding groundwork (2026-11-10):** asset archives decoded and a run-time override layer for mod packs.
  - `.wad` (Wad class: ctor 0x4A8E4, open 0x4A4B8, LZ stream read 0x41208, name hash 0x1DA20): table of
    `{CRC-32 hash, offset, size, stored}`, hash register starting at 0 over the lower-cased path, entries bit-packed
    LZSS unless `stored == size`. `tools/wad.py` lists/extracts, `tools/wad_names.py` recovers paths from strings
    (935 of 6297 in `tools/wad_names.txt`), `tools/gtf.py` converts GTF textures to/from DDS.
  - `F1CE_MOD_PACK` (launcher: "Season pack (MODS folder)"): an archive the pack touches is served by `fs.cpp` as a
    virtual file (rebuilt table, original bytes shifted behind it, pack files appended as raw entries), loose files are
    redirected; no game code patched. Checked by a scripted run that replaced `Frontend/Textures/New_Border_Top.gtf`
    (menu border shown red). Car textures are embedded in `Models/<Team>06/CarParts.sg`; findings and the plan are in
    `MODDING_IDEAS.md`.
- **Wide format flicker fix (2026-11-11):** with a 21:9 internal resolution, the picture switched between 21:9 and 16:9
  between bars (stretching, black bars coming and going) in career driver tests, worse in rain. `wide_frame()` was
  "this frame has >= 800 draws", and a lone car on track crosses that line. Now (`runtime/hle_aspect.cpp`
  `note_frame_scene`) a scene starts with the first frame that builds a 16:9 picture camera (0x3FB310; every race frame
  builds two, menus and loading screens none and at most ~50 draws) or makes 800 draws, and ends after 15 frames with
  neither; transitions are logged as `aspect: entering/leaving the wide format`. The launcher's window sizes gained
  2560x1080, 3440x1440 and 3840x2160. Checked by a scripted Silverstone race at 3440x1440 (one transition, picture and
  centred HUD right); the driver tests themselves not yet replayed.

**2026-11-11 (later)** – steering wheel support. The game's own Logitech wheel driver now sees a G25 (`hle_usbd.cpp`:
`cellUsbd` with probe/attach/detach, pipes and transfers on a `usbd` host thread); `wheel_sdl.cpp` turns any SDL wheel
into its reports and plays its force feedback, tested on a Thrustmaster TX (SF1000 rim, 044f:b696): attach, steering,
throttle, menus, pause, gear up/down by the wheel's buttons, ~2200 force commands per scripted race, the wheel turned by
the game's forces and centred by its spring. New launcher tab "Steering Wheel" (`launcher/wheel_tab.cpp`, SDL linked
into the launcher). Findings: the send path's byte-0 overwrite (0x558160), the force-feedback flag +0x14, the
controller action tables (+0x44: one button index space in PS3 pad order), a destroyed DirectInput effect created
again at once does not play on the TX (update effects in place). Not tested: real pedals and buttons pressed by hand,
other vendors, unplugging during a race, Linux.

**2026-11-12** – several profiles (save data list dialog). The game already keeps one directory per profile
(`BCES00005455146632P000`, `P001`, ...) and asks the PS3's own save data list to choose one: Manage Profiles -> Load
(`cellSaveDataListLoad`), Create (`cellSaveDataListSave` with a "new data" item, the game's "New profile save" title and
icon), Delete (`cellSaveDataDelete`, every save of the title). The HLE used to pick the first directory itself, so a
second profile could never be loaded and a new one never made. Now `runtime/overlay.cpp` shows that list over the game,
as on the console and in RPCS3: icon, title, subtitle, detail, date and size per entry, sorted as the game asks
(`CellSaveDataSetList`), its fixed list and focus position honoured; Save asks before overwriting an existing entry,
Delete asks before deleting (default "No"), Circle cancels (`CELL_SAVEDATA_RET_CANCEL`). Pad, keyboard (arrows, Z/X,
Enter) and wheel buttons drive it; the game reads a released pad while it is up and until its buttons are let go.
- Drawing: laid out with Dear ImGui's draw lists (the launcher's Exo 2 fonts, built in) and rasterised on the CPU into a
  window-sized premultiplied image (1/16 px fixed point, so shared triangle edges are not blended twice), redrawn only
  when the draw data changes; OpenGL (`overlay_pass`, before the `F1CE_DUMP_WINDOW` capture) and Vulkan
  (`overlay_pass` after the presentation pass) only upload and blend it.
- The save threads wait for the answer; when nothing is presented (headless, no GL) or `F1CE_SAVE_UI=0`, the old
  automatic choice is kept. Log lines: `overlay: dialog N open/answered`, `overlay: input ...`, `savedata: the player
  chose ...`, `savedata: deleted ...`.
- Checked by scripted runs from Manage Profiles with two profiles: load P001, create P002, overwrite question,
  delete P000, cancel; OpenGL and Vulkan. Not yet tried by the user, nor the in-game saves (race weekend, season,
  career, ghosts), which use the same list.

**2026-11-13** – separate USB pedal sets for wheels (testers' request): `[wheel] pedals_separate`/`pedals_device`,
the pedal axes read from a second SDL joystick in `runtime/wheel_sdl.cpp`, launcher Steering Wheel section Pedals
header (on/off, device, calibration on the pedal set's axes; `launcher/wheel_device.cpp` opens it beside the wheel).
Device choice tested with simulated joystick lists and the launcher by screenshots; not yet with a real pedal set.

**2026-11-13** – built-in EBOOT decryption (testers' EBOOT.elf files were often wrong): `runtime/self_decrypt.cpp`
decrypts the disc's `USRDIR/EBOOT.BIN` in memory at every start (SCE header -> metadata info AES-256-CBC with the APP
key of revision 1 -> metadata headers AES-128-CTR -> segments AES-128-CTR + inflate; own AES and inflate, no new
library), ~30 ms. The result is byte-identical to RPCS3's decrypted EBOOT.elf. The executable is checked by
`eboot::image_hash` (FNV-1a of entry point, program headers and segment contents: section headers are left out
because decrypters write them differently) against the 01.00 disc's; another revision, version or a damaged copy gets
a message naming the problem. Order: EBOOT.BIN (encrypted, fake-signed or already a plain ELF), else a correct
`USRDIR/EBOOT.elf`; nothing is written into the game folder. Both launchers run the same check before starting (the
ImGui launcher's game-folder line again only when the files change), AppRun accepts a folder with EBOOT.BIN.
Building still reads `input/EBOOT.elf`.

**2026-11-13** – modding tools, branch `modding` (notes and findings in the repo root's `MODDING_IDEAS.md`):
`tools/sg.py` reads the scene graphs (.sg: Transform/Mesh/Camera/Light tree, meshes as relocatable GPU images with
vertex format, batches and u16 triangle lists, UberShader materials, embedded GTF textures), exports OBJ + MTL for
Blender and replaces embedded textures at any size (the only thing to rewrite is the Texture node's size field);
every car, helmet, wheel, driver and pit crew model parses (tracks and the front-end avatar body use another mesh
storage kind, not decoded). `tools/gtf.py` adds PNG export/import with its own DXT1/3/5 encoder (any size, original
format, rebuilt mips) and DDS imports of any size. `tools/entities.py` decodes `entities.bin` (drivers, teams, cars,
tracks, countries: fixed fields + per-record UTF-8 string pool) to JSON and back; the game reads offline.wad's copy.
`tools/season_pack.py` exports an editable season pack (`CARS/<Team>/textures/*.png`, OBJ models,
`DATABASE/entities.json`) and compiles the edited files into the pack's marker folders. Checked by scripted Quick
Races with `F1CE_MOD_PACK`: a repainted Honda (paint + half-size decal sheet) and a renamed driver on the grid.
Entry names (same branch): the `F1CE_WAD_NAMES` probe logged 716 paths in a Quick Race; with `tools/wad_names_merge.py` (siblings in every database folder and track) and the front-end scripts' UI folders (`Frontend/Textures/TeamLogos/Big/<team>.pct`, `PreRace/Drivers/<driver>`, `Profile/Flags/<country>`, ...; `.pct` is loaded as `.gtf`) `tools/wad_names.txt` went from 935 to 1845 names (of 6297 entries): helmets `drivers/<id>/Helmet/Colour.gtf` / `Specular.gtf`, in-car overalls `teams/<team>/InCarOveralls.gtf`, pit crew, team logos, driver photos, flags. `season_pack.py` now also exports helmets, overalls, crew and menu images (736 PNGs, stored upright); a green helmet for Button showed on the grid.
Model import (same branch): `sg.py objimport` puts edited OBJ geometry back into a scene graph (any vertex / triangle count, new UVs; materials and vertex formats kept; tangents recomputed; decal UVs and occlusion from the nearest original vertex; batches within the game's 77824-byte / 1728-vertex budget). Every non-skinned car mesh image rebuilds byte-identical from its decoded vertices, an unedited OBJ imports to an identical file, and a Honda with a 1.6x rear wing and a subdivided nose showed on the grid. The OBJ export numbered `vt` like `v`, which broke the UVs of every object after one without UVs (windscreen); fixed. `season_pack.py build` imports an edited `CARS/<team>/model/<team>.obj`.
Helmets (same branch): the shell / vent a driver wears are entities.bin driver fields 25 / 26 (`helmet_model`, `helmet_vent`); `season_pack.py template --models` exports the helmet shapes to `HELMETS/`, and the rigid one-bone skinning block is rebuilt, so in-car and garage helmets import (3660 meshes rebuild byte-identical, multi-bone ones refused); an enlarged shell showed on Button. Template time 5 min -> 1 min (models unpacked once, textures decoded in parallel).
Player helmet packs (2026-11-14, same branch): the profile's 45 helmet designs left the season pack for their own pack, `PLAYER_HELMETS/<name>/` next to `MODS` (`season_pack.py helmets` writes it, `build` compiles either kind). `F1CE_HELMET_PACK=<name>` (`F1CE_HELMETS_DIR`, set by both launchers, "Player helmets" combo) is indexed after `F1CE_MOD_PACK`, so its files win over the season pack's. Checked by two scripted Quick Races: Button's helmet green from a season pack alone, red with a helmet pack replacing the same entry on top.
Garage model import (2026-11-14, same branch): `<Team>06_fe.sg` (stream.wad, the Quick Race driver select garage) holds the race model's lod0 under the same node paths, same vertices in node space, but its own baked occlusion and the suspension at rest (race wishbones are posed). `sg.import_obj(ref=race model, only=changed objects)` takes the OBJ back to node space with the race model's transforms and keeps the garage occlusion; `season_pack.py build` applies an edited car OBJ to both models. Checked in game: a 1.6x taller Honda rear wing in the race and in the driver select garage (`menu_test.sh`, IN="9:start,13:cross,17:cross,21:cross,25:down,28:cross" with `F1CE_SKIP_INTRO=1`).
Database and Content Manager (2026-11-14, same branch): points system found (0x1BFC14, table at 0x1000461C, 8 scoring places in the code), hooked (`points_hook`, mods.cpp) to read a season pack's `DATABASE/points.txt`; `tools/dynamics.py` decodes dynamics.bin's sections and exports per-team aero / engine / gearbox / failure values (meanings read from the data); the six driver ratings feed the AI skill block (0x104AD4 x 0.01, 0x1072A4); `F1CE_LAST_LAP=<s>` calls the retail cheat goto_last_lap after the AI takes the car; first Content Manager (`tools/content_manager.py`, Tk): packs, teams, drivers, points, helmet grid, template/build.
Tests (2026-11-14): points hook confirmed in a race (table loaded, points(0) = 25 at the player's finish); a Honda with dynamics.bin section 1/2 words changed (engine w18 x1.9, drag 0.30) raced at the same speeds as the original, so those meanings are unconfirmed; scripted races need `F1CE_WHEEL=0` when a wheel is plugged in (it takes the player's input on Grid setup); `F1CE_LAST_LAP` now calls goto_last_lap's worker 0x1534DC with the player's driver (the retail cheat passes NULL in a Quick Race and crashed).
Content Manager after the first user test (2026-11-14): progress bar and log (season_pack.py PROGRESS lines, unbuffered child); paint / decal / LOD files found from the race model's two-layer material on lod0 (names differ per team; classic cars: the livery mesh's texture) instead of guessed names; WHEELS/ folder and a Rims tab (rims, blurred, normal, sidewall, treads, shared-by list from entities cars fields 62/63/67/68); every picture says where the game uses it. Tested: the garage car takes the race model's base paint.
glTF car models with decals (2026-11-15, branch modding): the decal sheet is the livery material's BaseColour2 slot on the second UV set (uv1; the UberShader's UV-set table says `map2` for that slot), which the OBJ could not carry. `sg.py gltf` / `gltfimport` write and read glTF 2.0 (scene tree, both UV sets, upright PNG textures, decal sheet in material extras); `tools/blender_decals.py` layers the decals over the paint in Blender; `season_pack.py template --models` writes `<team>.glb` next to the OBJ using the pack's livery PNGs, `build` imports an edited `.glb` with its decal UVs into the race and garage models. Checked: byte-identical rebuild after our export and after a Blender 3.6 re-export; a decal UV shift made in Blender shows in a Quick Race.

**2026-11-15** – replays and the Time Trial ghost at 60 fps. How the game does them (for future work):
- Both are *input* recordings re-simulated by the physics, not position recordings. Per tick (60 Hz, in both frame
  rate modes) 0x122960 (from the cars' update 0xD2C08) writes each car's control sample, 8 bytes = car +0x13C..0x143
  (throttle byte, brake byte, steering s16, flag word), into a ring `{index, data, size, wrap}`. Car +0x34 bit 31:
  driven from the ring at +0x130 (replay), bit 30: from +0x134 (ghost); 0x112818 applies the sample to the physics car.
- Replay object (session +0x10, ctor 0x14E4F0(size 7200 ticks, keyframes); per tick 0x14C8FC via 0x13FD38 at the end of
  the session tick): every size/2 ticks a full world snapshot (0x17DF78 save / 0x17E05C load, size 0x17E140); instant
  replay loads the newest snapshot inside the window and rewinds every car's ring to that tick. Session +0x1C is the
  start snapshot. Lua glue: `isReplaying` (0x1F9154, *0x10006C70 +0x28), `stop_replay` / `restart_replay` / `save_replay`.
- Ghost (Time Trial session +0x1510, code 0x5F3D08-0x5F6E30): two rings of 0x2A30 samples (3 min at 60 Hz) swapped at a
  new best lap (0x5F4A7C), plus the car state saved at the lap start (0x5F4C8C, +0x18 / size +0x48) that 0x5F4E54 loads
  into the ghost car; 0x5F62E0 (per tick from the TT tick 0x61FE30) counts +0x28 and hides the ghost after +0x2C
  samples. Save files: 0x140 header + saved state + samples (0x5F653C, limit 0x5A000 bytes).
- The 60 fps fault: the shake filter put the filtered car state into the car objects right after the physics
  (0x17B200), inside the tick, so the snapshots and the ghost's lap-start state saved filtered states (and the cars'
  input / AI code at the start of the next tick saw them). A re-simulation from a state that is not the true one drifts
  off the recorded line. Now the filter is applied only after the frame's last tick (probe 0x249550, before the
  per-frame code) and removed before every tick (probe 0x249518; 0x249B38 / 0x249B40 for the first frame in 0x249950),
  and it skips words that no longer hold the physics result (a snapshot or ghost load since). 60 fps AI race at
  Silverstone ran clean (filter on, no fps change); replay and ghost confirmed working by the user the same day.
Time of day (2026-11-15): the track loader 0x348070 picks the lighting from the session type (game mode object +0xC in 15..27 = time trial / tests -> "dawn"), passing the flag to the environment 0x2F22D4 (tracks/<t>/tt_EnvironmentSettings.txt + tt_PostEffects.txt instead of EnvironmentSettings.txt + PostEffects.txt), the sky 0x2F5950 (Skies/Dawn.ddsn instead of Fair.ddsn for fair weather) and the track model 0x2FE64C (<t>_Timetest.sg scene vs _Normal.sg). Every track has both lighting sets as loose files. Launcher: General "Race environment" (`F1CE_RACE_ENV`) and "Time Trial environment" (`F1CE_TT_ENV`) = afternoon, sunset or a preset folder of `ENVIRONMENTS` (`F1CE_ENV_DIR`; examples + README.txt in launcher/environments, copied by CMake, seeded by AppRun). `runtime/hle_environment.cpp`: hooks on the first two constructors override the flag (scene variant stays the session's); a preset (`Preset.txt` Base=, partial `EnvironmentSettings.txt` / `PostEffects.txt`, optional per-track subfolders) is merged key by key onto the track's (or season pack's) file when fs.cpp opens it, written to %TEMP%/f1ce_env. Checked in Silverstone Quick Races: sunset, Overcast, Golden_Hour, and a test preset with "Picture.Saturation"=0 (greyscale: Picture.* works) plus a key absent from the track file (accepted). Not checked: Time Trial with a preset, rain with a preset. The sky picture stays weather-driven (Fair/Dawn, Cloud, Rain, Storm).

OpenGL 2 s hitch (2026-11-17): in races on OpenGL (the launcher's default renderer) one frame of 70-92 ms came exactly every 60 frames, so the 1% low was 11-14 fps with p50 at 33.4 ms. evict_buffers (every 60 frames) still dropped old index lists in one pass over all ~190-230k of them; the 2026-11-07 fix had moved only Vulkan to per-frame slices. rsx_gl.cpp now calls evict_index_caches(60) every frame as rsx_vk.cpp does. Silverstone Quick Race (race_test DRIVE=1 F1CE_AI_DRIVE=5, RX 6600, 30 fps mode): 1% low 11.4-14.2 -> 27.0-28.8 fps, no frames over 40 ms after the race start (were 2-3 over 60 ms per 5 s). RAM in the same race: working set ~2.4 GB, committed ~3.75 GB.

Video options, step 2 (2026-11-17): launcher choices for MSAA Off, post-processing, and reflection distance / off / 64x64.
- MSAA: `F1CE_MSAA=1` = off (the F1CE_NO_MSAA path) in both renderers.
- Post effects: the Post Effects settings (parser 0x4583A0) keep bytes +0x418 Motion Blur, +0x419 Depth Of Field, +0x41B Bloom, +0x41C Crob Rays (light rays), +0x41D Rain And Muck .Enable; the post-effects render 0x452E08 (r3 = handle, first word = settings) tests them directly. post_effects_hook (hle_gfxopts.cpp) clears the chosen ones at its entry every frame: `F1CE_DOF=0`, `F1CE_BLOOM=0`, `F1CE_LIGHT_RAYS=0`, `F1CE_POSTFX=0` (all three + motion blur). Checked in a Silverstone race: sharper picture, no errors.
- Reflections: the cube pass calls the scene render 0x43B528 per face (lr 0x2F0FB4) with the main camera's near/far (0.1 / 1000 m) in f1/f2. cube_scene_hook: `F1CE_CUBE_DIST=<m>` caps the far plane; `F1CE_REFLECTIONS=0` = static timing + far 0.2 m (faces hold clear colour + sky: plain sheen). F1CE_CUBE_SKIP is not usable as Off (old memory in the faces: purple noise on the car bodies). Silverstone race test (cores in the last three 5 s windows / draws over frames 1801-2401): original 5.2-5.6 / 1.756 M; distance 50 m 4.8-5.2 / 1.695 M; 30 m ~-115 of the pass's ~550 draws per frame; Off 4.25-4.8 / 1.504 M, 0 updates/s in the race (as never rendering it). The 1000.0 stored at r25+0x110 +36 before the call changed nothing. Reflection resolution 64x64 = `F1CE_CUBE_RES=0.25` (already accepted).
- Both launchers: MSAA Off, Post-processing, Bloom, Light rays, Depth of field, Reflection distance, Reflections, 64x64. Not added to the presets.
- Same day, follow-up: "Static reflections" check box and Reflections On/Off merged into one choice `F1CE_REFLECTIONS` = unset (Live) / `static` / `0` (Off); `F1CE_CUBE_STATIC=1` still works. Both launchers group Reflections / Updates / Resolution / Distance under a "Reflections" heading (ImGui: a header at the end of Video; old launcher: its own group box under Video Settings), and an ini's old `F1CE_CUBE_STATIC=1` loads as Static and is dropped on save. Checked: both launchers' pages (window captures, migration shown as Static), static race run (0 updates/s after the first 2 s).
- Same day, Video page grouping: headings / group boxes Display (Full screen, Window size, Stretch to fill), Frame rate (Vertical sync, Up to 60 fps, 60 fps mode cap), Anti-aliasing (MSAA, FXAA), Post-processing (Post-processing, Motion blur, Bloom, Light rays, Depth of field, Heat haze), Reflections. Greyed out but still saved and passed: the post effects while Post-processing is Off (`F1CE_POSTFX=0` now also turns off heat haze), Window size in full screen (it matters after F11). Stretch stays usable in full screen (it fills 16:10 / 21:9 monitors), renamed "Stretch to fill". ImGui launcher: Option off_key/off_value (`greyed()`), row_widget `disabled` (grey, focusable, no change); Win32 launcher: update_enabled() (EnableWindow on box and label) after load and on every combo / check box change. Checked by window captures with Post-processing Off and Full screen on; changing them while the launcher is open not tried.
- Same day: "Detail" group (Shadow maps, Textures, Car detail distance); 60 fps mode cap greyed out without Up to 60 fps (ImGui `greyed(..., "F1CE_60FPS", nullptr)`, Win32 update_enabled). Checked by window captures with Up to 60 fps off.

RAM logging and long session (2026-11-17): new `mem:` / `rsx mem:` log lines every 30 s (`F1CE_MEM_LOG`, `F1CE_MEM_HEAPS`; process_mem_report in core.cpp, mem_report in both renderers). 25 min Silverstone race (30% distance, AI driving, OpenGL, RX 6600, 30 fps): committed RAM 3759 MB at the race start, 3844 MB at the end, levelling off (new textures 440 -> 460, programs 202 -> 211): no leak within a race. The working set is not a growth measure (Windows trimmed it by ~330 MB once).
- Where the RAM went (menus, OpenGL): working set 2.14 GB, of which guest memory only ~0.3 GB; the process heap held 1.3 GB in thousands of 32-256 KB blocks (Vulkan: 245 MB). Cause: the start-up program phase linked all 1088 programs of the database and kept them, and the AMD GL driver keeps ~1.2 MB of RAM per linked program (a race uses ~200). PROGRAM_BINARY_RETRIEVABLE_HINT false changed nothing.
- Now the phase only makes sure every program has a binary in the cache (compiled and stored if not) and get_program loads it when first drawn (`keep_programs`, `F1CE_GL_PRELOAD=1` = old way). Race test, 2 runs each: committed 3744 -> 2703 MB, working set 2.38 -> 1.24-1.35 GB, program phase 2.5-3.3 s -> 0.2 s, 193 binaries loaded in ~310 ms total (~1.7 ms each); the first race frame takes ~400 ms instead of ~167 ms; 1% lows in the race unchanged (26-28 fps).
- used.txt: the program phase ran before used.txt was read, so every start appended all database keys again (430k lines for 2622 keys); it is now read first and rewritten without repeats once.
- Not done (leads): Vulkan keeps ~740 MB of host-visible system memory (uniform ring 16 x 16 MB, staging ring 4 x 72 MB, index arena 96 MB, stream ring 64 MB); the texture caches of both renderers never drop entries (VRAM grows with each new track in a session); the vertex heap (256 MB) peaked at ~26 MB in the race.

Vulkan RAM (2026-11-17): new ring figures in `rsx mem:` (size / largest frame since the last line / waits for a segment the GPU still read). Silverstone race, scale 2, 30 fps: uniforms ~18 MB per frame, texture staging ~4 MB (86 MB in the track's load frame), stream ring ~5 MB (45 MB at load), index ring ~2 MB, no waits. On this PC (no resizable BAR) the uniform ring was in system memory, and the AMD Windows driver charges device memory to the process's committed RAM as well (race entry: +512 MB local, +565 MB private).
- Uniform ring 16 x 16 -> 12 x 8 MB, staging 4 x 72 -> 4 x 32 MB, vertex heap 256 -> 128 MB, image chunks 256 -> 64 MB (an image larger than that gets a chunk of its own, e.g. 241/284 MB at scale 4 with MSAA 4x), chunks empty on two passes are freed.
- Textures not drawn for 3 minutes are released (`F1CE_TEX_EVICT_S=<s>`, 0 = never); tested with 10 s: textures released and uploaded again in the race with no visible fault.
- Result: committed RAM in menus 3167 -> 2586 MB, in the race ~3770 -> ~3120-3185 MB; GPU shared 737 -> 465 MB, local at boot 866 -> 555 MB; 30 fps held, warnings as before. Not done: a multi-track session (eviction across tracks only tested with the 10 s limit); surfaces + depth targets are ~590 MB at scale 2 (26 depth targets, never dropped).

Livery specular maps (2026-11-17): season packs name each car's specular / reflection map (template.json teams `specular`, `specular_lod`) and add a greyscale `<name>_reflection.png` of every Reflectivity map's alpha; build merges an edited mask back into the alpha. Content Manager shows them in the Teams tab (with an Export... button on every picture) and the helmet specular in the Drivers tab. Decal sheets have no specular map in the game. Tested with tools, not yet in game.

Race-start frame rate at 60 fps (2026-11-17): user report "Silverstone sunset, McLaren: 50 fps Vulkan / 38 fps OpenGL at the race start, worse than usual". Sunset and the season pack changed nothing (A/B: afternoon 37-42 vs sunset 32-40 fps on OpenGL, same SPU work). Cause: occlusion reports. Since 2026-11-16 Vulkan waited at every flip for the GPU to finish the frame (F1CE_ZPASS_PRECISE, so that the game reads exact counts), and OpenGL always had (zpass_resolve with blocking GL_QUERY_RESULT before the swap): the RSX thread idled for the GPU's whole frame, ~10-14 ms at the race start, and the game waited for the RSX thread. Now the renderers write reports in order when their queries are done (Vulkan: fence, OpenGL: QUERY_RESULT_AVAILABLE of the last span, queries recycled once the reports issued before a clear are written), and cellGcmSetFlip waits (wait_reports, hle_gcm.cpp) until the reports of frames up to F - 2 are written before the PPU starts frame F + 1 (the game reads a frame's counts two frames later; the PPU is at most one flip ahead, so only the GPU can be behind). The RSX thread writes wanted reports at once (rsx::zpass_service at each draw, idle wait and semaphore wait). Reads do not go through 0x42D6F0 / 0x42D738 in races (hooks on both were never called; probably SPU jobs), hence the wait at the flip. `zpass:` line every 10 s; F1CE_ZPASS_PRECISE=0 no waits, =flip the old way. Also OpenGL got the Vulkan front-end shortcuts (g_plain register stores, g_upload_words vertex program runs, vertex program hash memo g_vp_gen).
Silverstone Quick Race, 60 fps mode, scale 1.5, RX 6600, frames in the 40 s after the race start (race_test DRIVE=1 F1CE_AI_DRIVE=0): OpenGL 37 -> 44 fps average (race-start windows 36-41 -> 44-48), Vulkan 38 -> 55 (= no syncing at all). Waits at the flip 0.1-0.3 ms each (longest 0.7 ms GL, 6.8 ms Vulkan), no timeouts, no errors; frames look as before (glare present).
Still the limit after this: SPU workers ~85-93% busy at the race start (2.5-2.8 G SPU instr/s, w1/w2 ~20 M instructions per frame) and on OpenGL the RSX thread (~0.85 core: textures 4 ms, vertices 5 ms, programs 2 ms per frame). The user's ini has F1CE_CUBE_HZ=0 (shadow flicker workaround): the cube map then renders every frame at 60 fps, ~12-15% of the race-start SPU work.

Race-start SPU load (2026-11-17, later): profile at the Silverstone race start (60 fps, OpenGL, reflections every frame): SPU workers idle 11%, job manager ~27% (mostly MFC: queue PUTLLC 0x2388, job-data GETs 0x1f24/0x1eec, buffers 0x19f8), job code ~62%. Host side: dispatcher SPUThread::run 13% (dispatch-cache entry load / line-version check = memory latency and mispredicted returns), write_ls 5.5% (the GET copy loop, memory-bound), command loop spu_aotc_251 4.4%, triangle cull 3.7%, SpinLock 2.7% (four workers on the same queue line). No new runtime-level item; the game's own work is the lever. Reflections priced (30 s after the start, OpenGL): every frame 46 fps (60.1 M SPU instructions per frame), 30 Hz 48, never drawn 54 (48.3 M).
- The cube pass passes a face mask on its stack to the scene render 0x43B528 (r1 + 112 at 0x2F0FB0, 0x3F = six faces). `F1CE_CUBE_HZ=half` (both launchers: "Every frame, 3 faces at a time"; F1CE_CUBE_SPLIT=1 with any rate) alternates 0x07 / 0x38 in cube_scene_hook after a scene's first 0.5 s, and cube_wait_hook then waits only for the rendered faces' fences (0x2F0390 waits six (index, list) pairs at cube + 16; with all six it hung in 0x551228 on face 5, whose fence never comes). Result: draws 3161 -> 2943 per frame, SPU 60.1 -> 56.7 M per frame (about 30% of the pass; the rest does not depend on the face count), matching 5 s windows 42-47 -> 46-48 fps on OpenGL, Vulkan 56 -> 57 (near the cap). Image as before. The shadow flicker check (period-2 detector on consecutive grid frames) found nothing in any mode, including the known-bad F1CE_CUBE_ALT: the Silverstone grid does not show that fault, so the split is untested against it (a pass still runs every frame, unlike the 30 Hz skip).
- Later: render targets at scale 2 (`F1CE_MEM_TARGETS=1` list): of ~590 MB nearly all is drawn every frame (main target with MSAA 4x 149 MB, eight 1280x720 depth targets of 19 MB); stale in the race only the menu's 1280x720 colour + depth (34 MB), the menu cube faces are still looked up. Vulkan now releases targets neither drawn into nor sampled (flip, copies and cube face copies count) for the eviction time, except main-memory targets and depth images attached to a live colour target. OpenGL got the same texture release (shared evict_cutoff_frame in rsx_common.cpp). 10 s limit tests on both renderers: 30 fps, frames correct, warnings as before.
Tyre makers and tyre models (2026-11-15, branch modding): a car's tyre maker is its sidewall texture set (entities cars field 68 + `_Blur0-3.gtf`; the sidewall normal map has no lettering). `season_pack.py` gets tyre maker helpers and a `tyremaker` command (custom sets `WHEELS/SideWalls/<name>_SideWall_Blur0-3.png`, added by build as new entries of offline.wad and stream.wad: the game's wad lookup 0x4A4B8 scans linearly, so appended entries are found); `template --models` exports the shared wheel model (`wheels.sg`, lod0-2) and the garage wheels (`wheels_fe.sg`) as OBJ + glTF using the pack's WHEELS PNGs; the Content Manager's "Rims and tyres" tab has a Tyre maker choice per team. Checked: Blender round trip byte-identical; 1.3x wider tyres and a red custom maker on Honda in a Quick Race and the driver select garage.
Steering wheels and the live display (2026-11-17): the wheel is `Animations/Driver/Body/` + car field 14 + `SteeringWheel.sg` (low detail drivers: Generic; classics: car field 55 folder), car field 60 is a dash model (McLarenDash, WilliamsFw18Dash) hung on the car's dash / dashboard node; every display mesh uses `Textures/SWDisplay.gtf`, which the loader swaps (0x2DE3D0) for a texture the game redraws each frame (0x2F8CDC) from `LCDDisplaySource.gtf`, tinting each part in code. Season packs get `STEERING/` (textures, glyph sheet, OBJ/glTF models; `season_pack.py steering`), the Content Manager a Steering wheels tab; sg.py nearest-vertex tie fixed (BMW display). Seen in game: a recoloured, enlarged Honda wheel and recoloured digits.

Multiplayer (2026-11-18): the front end's Multiplayer entry exitspawns `/dev_bdvd/PS3_GAME/USRDIR/ONLINE.BIN` (argv
`{0}`; ONLINE.BIN's main takes /app_home from argv[0] and looks for '{' in argv[1]; it returns to EBOOT.BIN the same
way). ONLINE.BIN is a 10 MB SELF (same key revision as EBOOT, image hash 0x3e651d039bca2e80), another build of the
engine plus SCE-RT Unity 3.1 (Medius client 3.01, DME, svoclient, SVML pages in online.wad, 579 of them). Imports
EBOOT does not have: sys_net (22 BSD socket calls, all through one platform layer 0x56D364..0x56F4D0), cellNetCtl (7),
sceNp (22: manager/basic/ticket only, no NP matching), cellRtc, cellSysCacheMount; names added to tools/nid_names.txt.
- `tools/recomp.py online` -> generated_online (22922 functions, no hooks/probes; lswi/stswi added: 48 each, small
  struct copies); CMake builds f1ce and f1ce_online from one runtime object library (`g_online_image` tells them
  apart; runtime functions that call EBOOT code by name get fatal stubs in the online image). The data segment
  window grew to 32 MiB (ONLINE.BIN's .bss ends at 0x110283E8). exitspawn starts the sibling executable
  (`spawn_sibling`, keeps a name suffix) with `--guest-arg`; the ImGui launcher waits for the whole chain (job object /
  child subreaper).
- Fixes found on the way: the RSX flow log read jump targets through IO page 0 (fault on an unmapped target);
  sysutil events are now dispatched to the callbacks registered at delivery (ONLINE.BIN registers its callback right
  after cellNetCtlNetStartDialogLoadAsync, and LAN mode waited forever for FINISHED).
- runtime/hle_net.cpp: virtual LAN 10.13.37.0/24 relayed by a room (Yuzu/Eden style), sockets emulated on it
  (datagrams, broadcasts, streams, poll/select, errno), cellNetCtl connected, sceNp offline (its sign-in state machine
  retries every frame while offline, as it would on a PS3). The LAN session is one UDP socket on port 3658 (SO_BROADCAST,
  non-blocking): 6-byte announcements from a host, 160-byte queries and 476-byte game descriptions, then the DME traffic.
- Tested on one PC, two f1ce_online with a room on 127.0.0.1: the client's Game List shows the host's game, it joins the
  lobby (both players listed), the host starts the race, both load Bahrain and drive with each other in the standings.
  Not tested: two PCs / internet latency, races to the finish, more than two players, Linux.
- Menu script for tests: profile load needs F1CE_SAVE_UI=0; LAN user name with the game keyboard (down, down, right,
  cross = "a" ...; the check mark then focuses Create User Name by itself).

**2026-11-20** – Advanced Replay Mode, phases 1-2 (MODDING_IDEAS.md "Advanced Replay Mode" / Status):
`runtime/hle_replay.cpp` (F1CE_REPLAY_DIRECTOR, launchers "Advanced replay mode"): play / pause and 1/4x-8x through the
main loop's per-frame tick count (probes 0x249504 / 0x249654 rewrite r31; whole ticks, so the input re-simulation stays
exact), car watched with L1 / R1 (world +0x21c / +0x208; entities found by a memory scan), bar in `overlay.cpp` (drawn
when no dialog is up, never takes the pad), director buttons masked in cellPadGetData. The original replay's triangle
(camera) and select (TV mode) are untouched. Scripted tests (Silverstone, AI drive, pause menu -> REPLAY): pause, all
speeds (8x at 30 fps), car changes followed by the camera and the game's caption, replay menu continue / save / back,
watched car restored after BACK. F1CE_REPLAY_LOG=1 dumps the camera stack and cars.

**2026-11-20 (later)** – replay bar with the mouse and silence while paused: host::mouse_state (SDL event positions;
`SDL_GetMouseState` and posted window messages report the real cursor, so tests use `F1CE_MOUSE_INPUT`), overlay hit
tests (timeline click / drag with a time tooltip, play / pause symbol), seek = load the keyframe at or before the target
as the end of playback does + fast ticks (MODDING_IDEAS.md "Advanced Replay Mode" / Status), mixer fade while paused or
seeking. Checked with scripted mouse and seek runs: seeks land on the target, same-keyframe seeks bit-identical.

**2026-11-20 (later)** – replay standard cameras (circle, Advanced Replay Mode): a replay has a PlayerCam of its own
(camera list 17..23 = the replay angles that triangle cycles; F1CE_CAM_LOG) that already follows the watched car with
that car's camera set. `hle_camera.cpp` writes the chosen race camera id (0 chase, 1 far chase, 2 TV pod, 3 onboard TV,
4 cockpit, 5 nose) into its current list entry for the length of each update and restores it; a new choice resets the
smoothing with 0x36f79c (it does not read the list). Bar shows the camera name. Checked with frame / window dumps:
every camera on the player's car and on an AI car (Ferrari: cockpit interior, TV pod, nose), chase on another car
after L1 / R1, triangle and the end of the cycle give the replay cameras back.

**2026-11-20 (later)** - season pack build hang with a new McLaren model (2007 pack): `sg._Nearest.find` searched up
to 64 rings of cells, each ring walking the whole (2r+1)^3 cube, for vertices far from the original part (the edited
`pushrodfl` reaches 90 cells away) - hours per mesh. Now the search starts at the occupied cells' box and compares all
vertices once a shell would hold more cells than there are vertices; results identical where the old search finished.
Build speed: `gtf.read_png` filters whole rows (Up / Sub as integer byte lanes), mip chain by row slices, DXT blocks
memoised, faster palette search (all byte-identical to before); `season_pack build` encodes each changed texture once
per format (race + garage copies shared) in a process pool while the models import. The McLaren pack builds in 21 s.

**2026-11-21** - multiplayer at 60 fps and the launcher's Start in Multiplayer (user's internet test with a friend:
online works, but F1CE_60FPS ran ONLINE.BIN at double speed). The vblank thread doubles its rate in that mode while
ONLINE.BIN's ticks per frame stayed 2: 120 ticks/s. Its main loop is 0x1a2674 (ticks per frame read through TOC-20996
= 0x101dcb5c, value 2), so `loader.cpp` sets adaptive ticks there too. The grid-shake filter is ported as well
(`tools/recomp.py online`: car tick 0x139900 = EBOOT 0x17b200, wheels 0xd6218 = 0x117ed0, tick / frame probes
0x1a26e4 / 0x1a271c): ONLINE.BIN's car object is 0x13c0 bytes with the engine sound ring at +0x11a0 (EBOOT 0x1390,
+0x1170). Functions matched by normalised generated code (substep 0xd575c and sound push 0xcdbf8 are identical apart
from offsets). Not ported (EBOOT addresses only): 30 Hz reflection cube, aspect / cameras, replay director, audio hooks.
f1ce_online started without `--guest-arg` gets `{<F1CE_LANGUAGE code>}`, what the front end's exitspawn passes, and
the ImGui launcher's MULTIPLAYER section has a "Start in Multiplayer" button (bottom right; click, F6, square / Xbox X) that starts
f1ce_online that way (Windows GPU preference set for both executables). Checked: f1ce_online alone at 60 fps, LAN
host with two AI cars in Bahrain: 60.0 ticks/s in menus and racing, shake filter on; the launcher row starts it.

**2026-11-21 (later)** - multiplayer still at double speed at 60 fps (user test): the "60.0 ticks/s" above is only the
value pace_ticks writes. ONLINE.BIN never runs the main loop 0x1a2674: its game loop 0x341e10 (menus and races) does
`li r3,2` and calls 0x2cb404 -> tick loop 0x1a192c with that count (car tick stack 0x1a1998 / 0x2cb4a0 / 0x342218),
so the cars got 120 ticks/s. Measured on a LAN race in Bahrain, first-lap record: 30 fps 1:46.171, 60 fps 0:53.723.
`online_ticks_probe` (hle_gcm.cpp, probe 0x342214) puts the frame's tick count in r3; the shake filter probes moved
to that loop (0x1a1974 / 0x1a19ac; the old 0x1a26e4 / 0x1a271c kept). After: 60 fps lap record 1:46.219. Lesson: count
the game's own calls (a hook on the tick function) instead of trusting the value written.

**2026-11-21 (later)** - Advanced Replay Mode fixes after the user's report (MODDING_IDEAS.md "Advanced Replay Mode" /
Status): F1TV Watch a race replay crash (session +0x18FC is no world pointer there: director without car choice),
bar left alive in the menus after F1TV Watch a replay -> Quit (probe-liveness check, overlay drops a stale bar),
start while paused (menu state now ends only after the position stood still), and frozen effects while paused: the
frame clock's real time (probes after 0x56E738 in 0x345D70 / 0x346A94 / 0x346BB4) and the crowd's per-frame step
(probes 0x2FB998 / 0x2FBCB8) follow the director's speed, camera shakes 0x36DEFC / 0x36C764 / 0x36DA0C / 0x36DC3C rest
while paused. Checked on the user's saved replay (F1TV menu path by script: `down:0.12` presses, the hold time is
in seconds) and a Watch a race session: paused frames differ only by a sub-pixel helmet shimmer.

**2026-11-21** – Handling (`runtime/hle_handling.cpp`, launcher General tab "Handling", both on by default).
- Steering: 0x112818 (called by the driver update 0x122960 with the tick's control sample) slews the steering angle
  +0x4b0 towards input x lock. Lock = max(+0x5d4, +0x5d8 - v +0x5dc), rate = max(+0x5e0, +0x5e4 - v +0x5e8), centring
  +0x5ec; the 8 floats are a record of dynamics.bin section 6 picked by the sample's flags (wheel 0x580da796: rate 20;
  pad 0xe9b1cb9d: 0.6 / 2.4 / 0.025, about 0.9 s to full lock at 180 km/h). AI cars skip the slew (angle = input x
  lock). `F1CE_STEER_RESPONSE` swaps the pad's rate words in for the call only. Measured at 10 m/s: 0.036 -> 0.092
  per tick.
- Kerbs: dry kerbs have no grip penalty (0x119c78's kerb branch sets lane +0xa60 = section 0 word 6 = 0.1, used by
  0x113f90 only in the wet; the kerb bump wave 0x11042c has amplitude 0). A user's Bahrain spin log showed the cause:
  the suspension 0x1177f4's damper (clamp +-24000 N, section 9) makes 10-17 kN at a kerb edge, the rebound pulls the
  loads to 0 for ~10 ticks and the yaw rate rises 39 -> 150 deg/s in the air. Tyre forces (0x11b0dc: +0x4a0 lateral,
  +0x510 longitudinal) scale linearly with +0x4c0, the spring load low-passed 0.99 a substep; +0x530 (raw load) is
  only an output (found by running each substep stage twice from a snapshot with one input halved).
  `F1CE_KERBS` limits the damper to 4500 N during 0x1177f4. Not in f1ce_online (ONLINE.BIN has its own addresses).
- Later: an Imola log with the damper limit showed no flight (max ~4.3 kN, yaw nudge 27 deg/s instead of 150) but a
  spin from full counter-lock plus 2.3 g braking. User asked for a stronger level: `F1CE_KERBS=2` "Improved high"
  adds, for wheels off plain tarmac (+0x920 != 1), a 2500 N damper limit and a 40% softer spring +0x320. AI laps:
  kerb-wheel load change per tick median 440 -> 250 N, p90 1650 -> 1184 N; tarmac unchanged.
- High v2: the user still spun at the Variante Alta with v1. Log: full lock (1.0) held at 200 km/h over the outer kerb
  onto the grass, the rear hung (compression 0) for 12 ticks (v1's soft spring and 2500 N let it spring back in 2
  ticks), and the yaw rate went 39 -> 228 deg/s in the air: the tyres kept 2-3 kN of side force from +0x4c0, the
  spring load smoothed over ~0.5 s. v2 drops v1's spring / damper changes and fades +0x4c0 by 20% a substep for a wheel
  hanging two substeps in a row (+0x690 and +0x3b0 both 0), catching up 20% a substep (not 1%) after touch-down while
  under half the spring load. AI laps: no +0x4c0 lane under 500 N in normal driving.
- User confirmed high v2 (no crazy spins). Added `F1CE_WHEEL_RATIO=1` (launcher "Wheel steering ratio"): a wheel's set
  keeps its full lock at any speed (+0x5dc = 0 during 0x112818); scripted wheel at 36-40 m/s: lock 1.600 (original
  1.6 - 0.011 v), input -0.3 -> angle -0.48.
- Cockpit steering animation (F1CE_CAMERA=4, scripted wheel held at 0 / -0.5 / -1, standing): the wheel turns ~45 deg
  at half and ~90 deg at full game steering, linear, the driver's right arm crossing over the top at full lock (baked
  in Steer.anim). So the game's animation is 180 deg lock to lock; a real wheel set to Steering lock 180 matches it 1:1.

**2026-11-22** - Garage scenes (reflections, tyres, shadows), compared with RPCS3 (`REFERENCE/RPCS3_screenshot/alonso_garage.png`). Three renderer faults, both backends:
- **Cube maps from memory.** The garage reflects a static cube (6 x 256x256 linear ARGB8, `0x09564800`). `cube_texture()` filled faces from render targets only, so it stayed black. A cube none of whose faces was ever a render target is now uploaded from guest memory (`cube_source` / `cube_face_rgba` in rsx_common.cpp; level 0, uncompressed formats, others warn).
- **sRGB output flag.** SHADER_PACKER is `0x1FEC`, not `0x1FD8` (INVALIDATE_L2, the cache flush: always non-zero). With the wrong register the encode was guessed from each draw's textures; materials without a gamma texture (tyres, suspension, chrome) were written linear and came out nearly black. `srgb_output()` now follows `0x1FEC` bit 0 for 8-bit targets and the guesses are gone (gamma texture read, raw target copy, linear cube faces, alpha-only gamma, mirror glass: the real flag agrees with each of them in menus, garage and race). It also covers the per-car lighting table (32x1), so race cars are brighter: Silverstone start against RPCS3, car nose error 31.6 -> 7.5 levels, tyres 16 -> 10, helmet 18 -> 10 (RPCS3 is ~7 brighter everywhere). The driving line is brighter too (no reference with it on).
- **Shadow map depth function.** RenderShadowMap (0x43F620) never sets it and inherits ALWAYS from the post effects' depth reductions when no reflection faces were drawn before it (garage, 60 fps frames that skip the cube). The hook in hle_skipfn.cpp writes LEQUAL first. State checked on the 60 fps skip frames (`0x203` with `F1CE_CUBE_ALT=1`); the flicker itself still needs a play-test.
- Checked: GL and Vulkan garage, GL race, 60 fps race, intro movie, heavy rain (Vulkan). Trace lines (`F1CE_TRACE_FRAME`) now carry the fp hash, sampler registers, depth function and sRGB flag; `F1CE_TRACE_FC=0` prints the constants of every draw.
- The RPCS3 references run update 02.00; its `patch.wad` holds front-end scripts only and the shadow code is the same, so the differences were renderer faults.

**2026-11-22** - Anisotropic filtering (`F1CE_ANISO`, launcher Video page / Detail: Off, 2x, 4x, 8x).
- How the game does it: 0x418480 writes each texture's sampler words (texture object +0x28 address, +0x2c CONTROL0, +0x34 FILTER). Depth and data textures get nearest or bilinear filtering and no anisotropy; the others trilinear, a global LOD bias (-1.5), and max anisotropy = resource flags (+0x24) bits 8-10. Nearly all are 0 (off); a few resources have 1 (2x: a 1024x512 DXT1, a 1024x2048 DXT5, some signs) or 2 (4x). Both renderers already honoured this. The bias is the game's substitute for anisotropic filtering.
- The option raises the anisotropy of the trilinear textures only, at the sampler (no game code touched). Alone, 8x with the -1.5 bias undersamples the far tarmac (grain, rubber streaks lost). So the fragment programs add log2(min(N, footprint ratio)), at most 1.5, to the LOD (`aniso_bias`, flag in u_remap bits 21-22): face-on surfaces keep the bias. The shader text is the same for every level and unchanged with the option off (warm caches stay valid); the first start with it on is cold (~5 min on OpenGL here).
- Silverstone grid, OpenGL 1080p, 60 fps mode, RX 6600: 45-46 fps for off / 2x / 4x / 8x.
- Cold start fault fixed (lv2.cpp): the PPU throttle's 15 s ran during the start-up compile, so it let go as soon as that phase ended, with the RSX still 4 references behind -> frame 1's list rewritten, "unmapped IO offset". The 15 s now start after the phase.

**2026-11-22** - Crowd on / off (`F1CE_CROWD=0`, launcher Video page / Detail "Crowd"; `crowd_hook` in hle_gfxopts.cpp).
- The crowd (sgCrowd.cpp) hangs off the track model at +0x4068, made by the scene loader 0x2FDC18 except in Time Trial / test sessions (+0x4330, also at four densities by session). The track render 0x2FB3A4 is the only user: update 0x4306C4, animation 0x431688, draw 0x433F00, all skipped when the object is null. The option returns from the three, i.e. the null path; the scene and its loading stay the session's own.
- ONLINE.BIN contains the code but no crowd loader and no calls: multiplayer has no crowd.
- Silverstone grid: 3094 -> 2538 draws, balconies empty too; 45.6 -> 47.2 fps (OpenGL 1080p, 60 fps mode). Vulkan checked over 40 s of race.

**2026-11-22** - Order of teams and drivers in season packs (`entities.py` `arrange`, `runtime/lineup.cpp`, Content Manager; MODDING_IDEAS.md "Order of teams and drivers").
- The build now moves the team, car and driver records into the order of the entities.json rows and renumbers team word 23 / driver word 29 with them (before, the records never moved, and two equal `order` numbers made one driver overwrite another on the entry list). A line-up that is not valid (ids twice or missing, a driver with two seats) stops the build; the Content Manager repairs it.
- Probes 0x652494, 0x4C71CC, 0x4BE910 keep engine sounds and spoken names with their team and driver.
- Renderer fix (both): `hash_range` with a step sampled the same word of every 64-byte line = only alpha blocks of DXT5 textures, so the menu photo of a team mate loaded over the other's was not noticed (Alonso shown as Fisichella). The sampled word now moves inside the line.
- Checked in game with a copy of the 2007 pack (Ferrari first, seats swapped): Quick Race team list, team garage, driver select, photos on Vulkan and OpenGL, a Silverstone race start. Not checked: championship / Grand Prix weekend entry lists, career, pit stops, sounds by ear. One OpenGL boot of four died with the known cold-start FIFO fault (PPU throttle 4 s).

**2026-11-24** - Car detail distance "LOD0 only" (`F1CE_CAR_LOD=0`, both launchers; `runtime/hle_gfxopts.cpp`).
- The car's per-frame LOD update 0x312900 also hands its LAST level to the scene every frame, and the shadow maps draw that one. An imported level-0 model with the original lod1/lod2 cast the old 2006 shape onto itself (2007 McLaren front wing; hidden before 0.5.5 at 60 fps by the ALWAYS depth func in the shadow pass).
- LOD0 only sets the level count (car +0x32A0) to 1 at the car's first update, the game's own one-level path; 0x3065F0 returns level 0. A first version set the count only while 0x312900 ran: the patches were gone (user) but the car had no shadow at all, because the car shadow pass 0x6431F0 and the shadow bounds 0x63ED50 read the last level's node themselves and got lod2's, no longer updated.
- Silverstone grid with the 2007 pack: 3090 -> 3696 draws, race runs; chase camera (`F1CE_CAMERA=0`): car shadows present, same places as without the option.
- The sporadic boot fault "RSX: unmapped IO offset 1f800000 (put=00012060 get=0004442c)" happened in 2 of 8 runs today, once without the option: not this change, still open.

**2026-11-24** - Native geometry job, groundwork (branch `native-cpp-geometry-job`).
- The w1/w2 geometry job is one raw SPU blob in the EBOOT data: guest 0x100A1280, loaded at LS 0x4000, 0xEC20 bytes (size word in its header). It is a command interpreter: loop 0x5A28 reads a halfword stream, the low byte is the opcode (handler table LS 0x12180, lengths in halfwords at 0x12230, 41 opcodes); only 15 handlers were ever recorded in play (0 4 6 8 9 12 14 15 23 24 30 32 35 37 40).
- Rewriting the loops 0bd80 (float3 -> float4 shuffle) and 0be00 (strided de-interleave with indirect back edges) instruction for instruction was exact (`F1CE_GEOM_CHECK`: every register, the whole LS and the pc against the interpreter, 1.9 million calls, no difference) but saved no time in any setup: those loops are bound by their own loads, stores and shuffles. Removed; the checker stays.
- Measuring: at 30 fps the SPU workers idle and spin, so their CPU use hides savings; the 60 fps race start is renderer-bound (rsx ~0.93 core); 60 fps with `F1CE_CAR_LOD=0` is SPU-bound (SPU idle 9.5%, main ~50% in job waits) and is the benchmark for this work.
- `SPU_AOT_GEOM_OPS=1 python -I tools/spu_aot.py` (diagnostic build): `geom ops:` calls and worker time per command. 60 fps + LOD0 race start: the handlers take ~2.5 cores; per mesh piece ops 0 4 6 8 9 12 14 30 35 37 run once (~110k/s), ops 23 24 32 40 once per ~11 pieces. op30 (09fd8) ~615 ms/s, op0 (08c80) ~465, op35 (0afd0) ~390, op9 (0b300) ~365, op37 ~165, the rest ~400 together: ops 30 0 35 9 are ~75% of the handler time and come first.

**2026-11-29** - Press Start screen after the attract video (user report: idle at Press Start, the intro video plays again, and after it, or after ✕ during it, the screen showed a frozen, upside-down video frame instead of the logo).
- The logo image sits where the video is rendered. A local render target keeps a sampled fingerprint of its guest memory and goes stale when the CPU rewrites it (2026-10-24), but the GPU's pixels never reach guest memory, so the memory still held the logo from the first load: the game reloading the same bytes changed nothing and the video target stayed in use (stored bottom-up, hence upside down).
- Fix (`mem_mark_rendered`, rsx_common.cpp; both renderers' `bind_target`): when a local target is drawn, the words the fingerprint samples get marker values, so any CPU load there makes it stale. Checked: idle 110 s on OpenGL (video ends by itself) and ✕ during the video on Vulkan, logo back both times; Silverstone race start on both renderers unchanged.

**2026-12-02** - TV broadcast logo (`F1CE_TV_LOGO`, `F1CE_TV_LOGO_POS`; `runtime/overlay.cpp`, launcher General > Mods).
- The PNG files of `TV_LOGOS` next to the launcher (shipped from `launcher/tv_logos`: six 2006 broadcasters) are listed in the launcher when at most 512x512 pixels and 1 MB; the game checks the same limits.
- Drawn in the overlay, right-aligned with the native lap timer (x 1216 at 720p): under it (y 112, clear of the replay TV MODE box; the Fastest Lap pill and MFD move below) or above the rev counter (bottom at y 428). Both corners hold native HUD, so there are no other positions. 21:9: placed in the 16:9 interface area (`rsx::hud_window_rect`).
- Shown while the race clock ticks (grid included); the replay bar hides a bottom logo while it is up.
- Checked hidden on OpenGL: Silverstone race, TF1 top + Fastest Lap pill at 1280x720, Globo bottom at 2560x1080 (21:9). Not checked: pause hiding (the scripted start press did not pause), Vulkan, the launcher list in the UI.

**2026-12-06** - Sky and sun too bright at sunset (user report: Bahrain Time Trial vs a PS3 capture: white sky, no visible sun glow, picture about twice as bright as on the PS3).
- The tone mapping divides every shader's colour by a scene luminance L (`env + 0x414`, the 0.5 + 0.001 divisor; FC6 of the sky shader fp_d0785641ee5a7562). `sub_0043EAB8` measures it every frame: L = (geometry x (pixels - sky) + sky x skyLum + sun x sunLum) / pixels with the track's `HDR.Fixed Geometry / Sky / Sun Luminance` (0.5 / 2 / 10 at the Bahrain sunset), adapted at `HDR.Adaption Rate`. The sky and sun pixel counts are occlusion queries (begin/end GET_REPORTs, query allocator 0x42DB98) that the game copies with an NV0039 transfer (report slots ?7600/?7620 -> 0x31E86100, read by 0x47ECDC into render globals +236/+240).
- Three faults, all needed: (1) since the FIFO parse thread (53ae828, 2026-11-27) `render_method` took GET_REPORT (0x1800) for a plain register write and returned: no report was written at all; (2) the race sets `SET_CONTEXT_DMA_REPORT` to main memory (0xFEED0001) and reports went to the video-memory report area anyway; (3) reports are written lazily (at the flip), after the game's copy of them had run: the copy is now deferred until the reports it reads are written (`rsx::defer_report_copy`, main-memory destinations only).
- Result: L 0.905 on the Bahrain grid (was 0.5 always), the picture darkens towards the sun as on the PS3, clouds around the sun visible. Checked hidden on OpenGL and Vulkan (Bahrain Quick Race with `F1CE_RACE_ENV=sunset`); frame pacing unchanged, report waits ~0.16 ms per flip. Every other occlusion query (light flares, car visibility) gets real counts again too.
- Ruled out on the way: float render targets (all RGBA8), the 320x180 depth buffer the post effects render (nothing reads it on the CPU; writing it back changed nothing).

**2026-12-07** - Random one-frame glitches in races (user report: green triangles across the screen and a distorted picture for a frame or two, a few times per lap, not reproducible by hand; Vulkan, 60 fps, 1080p).
- Cause: the vertex heap and the index arena gave blocks back one frame early. `heaps_end_frame` (Vulkan) and `heap_end_frame` (OpenGL) run in `flip()` after `g_frame++` and recorded the frame's last serial (fence) as the end of the next frame. A block freed during a frame (an index region that grew to cover a later draw's range, a vertex region that changed after earlier draws of the frame had used it) came back as soon as the previous frame was done, before the frame's own command buffer was even submitted at the flip, and the next frame wrote other data into it while the GPU still had to draw those earlier draws. Index blocks are written through the arena's mapping at once: such a draw took another list's indices with its own vertices, triangles across the mesh.
- Measured with `F1CE_HEAP_CHECK=1` (new, Vulkan: the index and vertex-heap bytes each draw reads, with its serial; a block handed out while a draw that reads it is still on the GPU is logged). San Marino Quick Race, 150 s, AI driving, 60 fps at 1080p: 439 index blocks overwritten that way (in bursts, where new parts of the track come into view) and thousands of vertex blocks; with the fix 0 and 0.
- Also fixed: the segmented rings (Vulkan `ring_take`, OpenGL `ring_alloc` / `iring_alloc`) took their segment from pos / seg, so an allocation ending exactly on a segment boundary sent the next one into the following segment without waiting for the GPU, and left its own segment without a serial or fence (~100 times in that race, never into a segment the GPU still read at these settings; a GPU that falls behind would have). Zero-byte heap allocations (quad lists with fewer than four indices) returned the start of a free block, and freeing them later put empty free entries inside other blocks.
- Vertex program jumps (BRI, CAL, RET: scalar ops 9, 10, 12) were dropped (`rsx vp: unsupported scalar op 9` at every start). Two skinning programs loop over a vertex's bones with BRI (bone count from v1.w, matrices at c[40+]): the loop ran once, so vertices with three or four bones lost the last ones and over-weighted the second. A program with jumps now runs as a loop over a switch on the instruction address; every other program's GLSL is unchanged (no recompiles).
- `F1CE_STALE_CHECK=1` now also compares the regions and lists checked earlier in the frame, and textures (Vulkan): nothing stale in a 150 s race, so the renderer's skipped checks were not the cause.

**2026-12-08** - Processors without AVX2, and the renderer's per-draw costs (user request: "cut the remaining costs (should be the renderer)" and "remove the dependence on AVX2").
- `F1CE_ARCH=v2` (CMake) builds the game for SSE4.2 as `f1ce_compat` / `f1ce_online_compat` (`build-compat`, `build-linux-compat`); the default stays x86-64-v3. Both launchers and the Linux AppRun check the CPU and start the compat exe below v3 (error below SSE4.2). `runtime/isa.h` gives the guest's fused multiply-adds the same bits without FMA3 (float: exact double product, round-to-odd fix on the lanes halfway between two floats or below the normal range; double: exact product of short significands or Dekker + round-to-odd, libm at the ends of the range); bit-exact against FMA3 on 144 M float lanes and 12 M doubles, with and without FTZ/DAZ. SPU code uses `_ftz` variants (only the halfway check). SSE versions of every AVX2 path (hashing bit-identical, index conversion, SPU idioms, native transform / rain search, geometry job transform); `recomp.py` emits `fma_f64` (the AVX2 build's code is unchanged). The release script builds, stages and smoke-tests the compat exes. 4-CPU benchmark (Ryzen 5 5600G): compat 40 fps against 48 (-16%), mostly software FMA in SPU code. Checks on the compat exe in heavy rain: SPU transform / cull 97k compared 0 differ, skinning 1.05 M same 0 differ, w0 1.5 M same (2 differ, as in the AVX2 build: game memory changing between the checker's two runs).
- Renderer, measured by line (a `-gline-tables-only` runtime build, `F1CE_HOST_PROFILE_DUMP=1`, `llvm-symbolizer --relative-address`): change-detection hashing 20% of the renderer threads' samples, the FIFO parse/queue pipeline ~28%, timers 3.7%, map lookups ~6%. Done: a draw with the previous draw's texture registers (two of three in a race) copies its texture parameters (only surface resolves / pass ends and cube maps run again); a second-level texture memo shared by the units; a 4096-entry fragment program memo checked against the program's instruction bytes; `bind_target` memo; `resolve_for` skips images no multisampled surface resolves into; `tex_slot` remembers each image's last entry; one region lookup per interleaved vertex group; a small MRU level in front of the region pointer caches; detailed draw timers on one draw in 8 (`perf` lines scaled); the FIFO parser drops register writes that would not change a plain register (~30% of the words, branch-free; `F1CE_RQ_DEDUP=0` off; `perf front:` counts them); vertex program constants copied only over the range the program's GLSL reads (11 -> 2.9 MB per frame, binding offset moved back by the range start); DXT textures with the linear bit get the sparse checks (a 2.6 MB DXT5 of the race, 4096x640, was hashed in full every frame and never changed; also OpenGL).
- Result (5600G, Vulkan 1.5x, 60 fps mode, San Marino, AI driving; 3 alternating pairs each): at the 60 fps cap the renderer thread 9.99 -> 8.97 ms per frame (-10%), its draw calls 7.44 -> 6.59 ms, the process 3.64 -> 3.58 cores; with 4 CPUs 47.2 -> 48.7 fps (+3.1%). With 4 CPUs the main thread's longest wait is still the w0 job running alone (30-34% of its job waits).
- Tried and dropped: blocking the parser at once when the FIFO is empty (no 200 us yield spin) saved parse-thread CPU but cost 5% fps at 4 CPUs (wake-up latency on the PPU/renderer chain). The FP hash memo alone saved little: the walk it replaces was cheap.
- `F1CE_GEOM_NJ_CHECK=1` is broken on main (every job reports "put of 0 bytes (got 0)", also with the exe from before these changes): the checker no longer sees the job's index put.

**2026-12-09** - What the 4-CPU frame waits for, and guest registers as C++ locals (user requests: "go with step 1" = measure w0's per-frame timing, then "go with 1" = the main thread's own code).
- `F1CE_W0_TIMELINE=<s>` (hle_joblist.cpp, `tools/w0_timeline.py`): a TSC timeline of the PPU's job manager waits, sleeps and flips, w0 pushes, grabs, buffer walks, job ends, command loop runs (wall and CPU time), the queue line and every worker's runs. The job manager takes job n+1 before job n's body runs; w0's ready count stays 1, so its ~30 render-list jobs per frame run on one SPU while jobs wait in the queue (90% of main's 2.5 ms per frame of w0 waits). Spreading them over more SPUs (scheduler demand), raising the w0 worker's priority (its bodies were preempted 8% of the time) and an earlier rule-2 join were measured and removed: main's w0 wait fell but its wait for the renderer (libgcm's reference wait) grew as much, and extra SPUs polled the empty queue. Details in W0_JOB.md.
- Host profiler: `F1CE_HOST_PROFILE_MAIN=1` samples the main PPU thread only, `F1CE_HOST_PROFILE_STACKS=1` dumps each sample's unwound stack (`tools/host_stacks.py`: inclusive times, `--cpu` without waits, `--tree`). Main's busy time is mostly shadow rendering's draw-command emission (RenderStaticShadows 18.5%, RenderBlurredShadows 11.5%, through 0x48B058 / 0x504194 writing RSX methods), with no hot loop: ~41% of the sampled instructions were loads and stores of `c.r` (the context escapes into every call, so clang never kept a guest register in a host register), ~10% CR bytes, ~7% vector registers.
- `tools/recomp.py` `localize()`: in each translated function the GPRs, CR bits, VMX registers and CTR used are C++ locals, loaded after the entry hook, written back before every call that takes the context (guest calls, indirect calls, system and HLE calls, hooks, probes, traps, the job wait spin) and before every return, read again after calls. The CR field helpers work on the local bits (`cr_cmp`, `cr_fcmp`, `cr6_vec`, `cr_fp_rc`); mfcr / mtcrf / mcrfs / stwcx. sync the CR only. Generation stops on a call left unsynced. `F1CE_RECOMP_LOCALS=0` / `F1CE_RECOMP_LOCAL_VMX=0` at generation give the old output.
- Also: the job manager's wait for every job of a queue (fn 0x55127C, loop 0x5512B4) blocks like the other two (`SPIN_LOOPS`; it spun 3% of main's busy time); the 60 fps shake filter skips the quadwords no snapshot changed with one SSE2 compare (2.8% of main's busy time before).
- Result (5600G, Vulkan 1.5x, 60 fps mode, San Marino, AI driving, `F1CE_CPUS=4`, 4 alternating rounds each, race windows only): 46.65 fps (GPRs in the context) -> 47.07 (GPR locals) -> 51.23 (+ CR + CTR) -> 51.45 (+ VMX, spin, shake; against 49.62 for the build before it in that series); main thread 9.81 -> 8.15 ms CPU per frame. The race scene appears 10.0 s after the first frame instead of 13.4 s. Menus -> Quick Race (Silverstone) and San Marino races: same draws per frame and images as before; f1ce_online builds.
- Benchmark pitfall: averaging the windows after the first 3D frame counted the Grid setup screen, which a build that loads faster shows for longer (a fake +8%); compare windows from the race start.

**2026-12-14** - Sun exposure range (tester reports after the 2026-12-06 occlusion report fix: the picture is too dark when facing the sun) and the onboard TV camera's exposure (user report: "not affected by HDR").
- Measured (`F1CE_EXPOSURE_LOG=1`, Bahrain sunset Quick Race, AI driving): the target scene luminance is x1.8..2.8 of `HDR.Fixed Geometry Luminance` under open sky and x8..14 with the sun in view, so the sun darkens the picture up to ~7 times more than the sky does.
- `exposure_probe` (`runtime/hle_exposure.cpp`; `PROBES` EBOOT 0x43EBA8, ONLINE.BIN 0x3FC1CC: the fsubs after the target's division in sub_0043EAB8) caps that frame's target at range x the geometry luminance (r31 = env + 0x410, +16); the game adapts towards it at its own rate. Launcher Video > Display > Sun exposure: Original (PS3, unlimited), Balanced (4), Bright (2.5), Custom. F9 / Shift+F9 / Ctrl+F9 in the game (F10 is gamma); each change saved by the game as `F1CE_EXPOSURE=custom` + `F1CE_EXPOSURE_CUSTOM` in `f1ce_launcher.ini` (the launcher's `Ini` class linked into the runtime); the launcher reads them back when the game exits (`opts::game_exited`) and shows the value on its Custom choice.
- Checked hidden: Balanced holds the target at 2.0 with the sun in view, sky scenes unchanged; F9 steps 16 -> 14 -> 12, Shift+F9 14, Ctrl+F9 unlimited, saved 14 and read back at the next start (`F1CE_INPUT` `f9`/`shift+f9`/`ctrl+f9` post real key events, `host::script_keys`).
- The function's r9 (stack +112 -> +40: 3, or 4/5) is not the camera id (3 with every camera): it multiplies the pixel count by 2 or by 4.0 (toc + 12776), apparently the occlusion queries' sample count.
- Onboard TV camera: HDR acts on it, but it is tilted 20 degrees down, so it shows less sky and the low sunset sun sits at the top edge of the frame or above it: grid x1.30 against x1.81..1.85 for cameras 0, 2 and camera 3 with `F1CE_TVCAM=0` (same static scene), sun phase x5..9 against x11..14. Less darkening because it sees less sun, not a missing effect; no change made (tilting it up with the numpad tuning brings the sun into view).

**2026-12-17** - Cockpit field of view hotkey and Steam Input checks.
- Cockpit FOV (`runtime/hle_camera.cpp`): after the PlayerCam update, the cockpit camera's (id 4) output half fov (+0x100) gets `F1CE_COCKPIT_FOV` degrees of vertical field of view added (-40 .. +40, result 20 .. 120). F2 wider, Shift+F2 narrower (one degree, held = repeats), Ctrl+F2 the car's own; the note shows the absolute and original degrees, each change is saved in `f1ce_launcher.ini` [options] and read at the next start. F8 was not used: it is the AI-drive debug key (`AI_TOGGLE`). Checked hidden at Silverstone with `F1CE_CAMERA=4`: +14 shows the mirrors and both front wheels without the cockpit model clipping; `F1CE_INPUT` takes `f2`/`shift+f2`/`ctrl+f2` (scripted key events fire in list order, so they must follow the earlier presses). Scripted F9/F2 events no longer also press pad bits (words 3/4 went through the pad path's `else`).
- Steam Input (`runtime/host_sdl.cpp`, `runtime/wheel_sdl.cpp`): a game started by Steam gets `SDL_GAMECONTROLLER_IGNORE_DEVICES` (the pad VID/PIDs Steam stands in for, which SDL then drops as joysticks too) and `SDL_GAMECONTROLLER_ALLOW_STEAM_VIRTUAL_GAMEPAD=1` (Steam's virtual 28de:11ff pads become visible); both reach f1ce.exe through the launcher. The game now logs that it was started with Steam Input and which pad it opened (`host: pad <name> (vid:pid), Steam Input`), prefers a Steam virtual pad over a physical pad Steam does not manage, picks another connected pad when the active one is removed (it stayed padless before), and warns when the configured wheel's VID/PID is in Steam's ignore list (Steam Input generic gamepad support taking a wheel hides it from SDL). Not yet run from Steam with a real pad.

**2026-12-19** - First launcher setting in the game's own menus: Internal resolution in Options > Display Settings.
- Menu (`kPatch` in `runtime/hle_frontend.cpp`): Display Settings is `Options/DisplaySettings.lua`, a `ClassConfigMenu` titled `MEN_DS` whose `customActivate` rebuilds its rows (`mMenuObjects` + `mHelpText`) and then calls `onActivate`, which config menus take from `gClassConfigMenu`; the wrapped `onActivate` puts an "INTERNAL RESOLUTION" toggle row first (an object delegating to `gClassConfigMenuToggleItem`, as the game's `ClassConfigMenuToggleItem()` does; values = the launcher's non-PS3-mode choices, plus the current value if it is none of them). Left/right call its `setGetFunction` at once and leaving the screen asks CONFIRM / REVERT through the game's own `hasChanged` / `revert`. Texts are passed as they are: `localised.string` answers a string it has no entry for with the string itself (titles and help in the game's six languages, ASCII). Not in the race pause menu (same script, `onActivate` = `gClassPauseMenu.onPauseActivate`) nor when started in a PS3 video mode (480p/576p: the game laid out its buffers for it).
- Host: `os.getenv("F1CE_RES")` answers the current `F1CE_SCALE` value ("1" = 1280x720), `os.getenv("F1CE_RES=<value>")` requests it and saves it in `f1ce_launcher.ini` [options] as the launcher does (no key = 1280x720). `rsx::res_request` / `res_apply` (`runtime/hle_aspect.cpp`): the renderers take the request at the end of a frame and release every render target whose scale no longer matches (`drop_rescaled_targets` in `rsx_gl.cpp` / `rsx_vk.cpp`; fixed-scale shadow/cube targets and main-memory targets stay), so one frame is drawn at one scale. The wide-format state is cleared when x/y scales become equal again. The `os.getenv` string answers now keep one guest copy per distinct text (alternating answers no longer allocate each call).
- Checked hidden: OpenGL 1280x720 -> 1280x800 -> 1440x900 -> 1920x1080 live in the menu, REVERT back to 1280x720 (ini key removed); Vulkan started at 1920x1080, switched to 2560x1080 in the menu, CONFIRM, then Quick Race at Silverstone at 2560x1080 with the wide camera and the 16:9 HUD. Not yet tried by the user.
- Later the same day: GRAPHICS PRESET and ANTI-ALIASING rows, and the three rows in the race pause menu's Display Settings too. Bridge generalised: `os.getenv("F1CE_GET:<key>")` / `("F1CE_SET:<key>=<value>")`, keys `F1CE_SCALE`, `F1CE_MSAA`, `preset` (`runtime/hle_settings.cpp`); the preset table moved to `launcher/graphics_presets.h`, shared by the ImGui launcher and the game, and the game saves `preset` + the eight options + the `[custom preset]` section as the launcher does (the preset row shows what the values match, CUSTOM otherwise). Live in both renderers through `rsx::settings_apply`: MSAA (multisampled images resolved and released), shadow / reflection map sizes and internal resolution (colour targets made again at the new scale with their picture blitted over: the game draws some targets once per track, released they came back as noise (GL) / black (Vulkan) on Silverstone's grandstand windows; depth buffers released), textures (cache emptied, uploaded again with the new levels); reflection updates, motion blur and car detail distance at once, heat haze for effects spawned later. Static/off reflections render their faces again after a change (`cube_rerender`). The pause dialog is activated through `gClassPauseMenu.onPauseActivate` (then `gClassTextMenu.onActivate`, not the config menu's), wrapped before the screen copies it. Checked hidden on both renderers: preset Low/Medium/High in the main menu then a Silverstone race; in a race, pause > Options > Display Settings, 1280x800 + Low + Medium, CONFIRM, race resumed with the grandstand windows intact.

**2026-12-20** - Display Settings: RENDERER row and ADVANCED SETTINGS (the launcher's other video options) in the game's menus.
- Rows: Display Settings now has INTERNAL RESOLUTION, GRAPHICS PRESET, ANTI-ALIASING, RENDERER, ADVANCED SETTINGS, then the game's own rows. ADVANCED SETTINGS (select on it) shows in the same screen GPU, shadow maps, textures, anisotropic filter, car detail distance, crowd, full screen, window size, stretch to fill, sun exposure, vertical sync, up to 60 fps, 60 fps mode cap, FXAA, post-processing, motion blur, bloom, light rays, depth of field, heat haze, reflections, reflection updates / resolution / distance; select or back returns. Main menu and race pause menu, OpenGL and Vulkan, texts in the game's seven languages.
- Live: everything except renderer, GPU, anisotropic filtering and up to 60 fps, which are saved for the next start (their help says so: the renderer is chosen once at boot, `rsx::use_vulkan`; aniso changes the shaders). Heat haze from the next session as before. New live paths: vsync (`rsx::vsync_request`, taken at the frame end: GL swap interval, Vulkan swapchain made again with the new present mode), FXAA and stretch (read per frame), window size / full screen (done by the UI thread), post effects (`hle_gfxopts.cpp`: a switch turned on again gets back the value the game had when it was cleared), crowd, reflection mode / distance (`hle_cubemap.cpp`), sun exposure (`exposure_set`; F9 tells the menu), 60 fps mode cap (`hle_gcm.cpp`). GPUs listed from DXGI (Windows; the row is left out elsewhere). Values: `DEFAULT` = the launcher's default choice, `0`/`1` its check boxes (`OPTIONS` in `runtime/hle_settings.cpp`).
- Screen mechanics (`kSettingsPatch`, `runtime/hle_frontend.cpp`): Display Settings has no scroll frame, so with more rows than fit (8 in the main menu, 7 in the pause dialog) the others are put below the screen's edge and the visible ones follow the selection (the menu's `updateItemHighlight`). The Advanced page swaps `mMenuObjects` / `mHelpText` and runs `ReActivateMenu` (row `mOldValue`s kept for REVERT, which also covers the page not shown; `getNumChanged` too); select / back are the screen script's `onSelect` / `onBack` / `onDeSelect`, wrapped in its globals table. The pause dialog: its title is `Dialog.mDialogTitle`, and its rows are right-aligned again after the re-activation, as the dialog does. The screen's `Menu` holds its class's methods itself (rawget is not nil): wrapped once per menu object.
- The settings Lua is its own chunk, run by the host when `kPatch` asks (`os.getenv("F1CE_SETTINGS_PATCH")`, once the menu classes exist): with its texts inside `kPatch`, which runs after every script, the Lua pool (fixed, no collection on a failed allocation) ran out at the screen's opening (fault in memcpy 0x4DD724 from luaM_realloc). `F1CE_LUA_SETTINGS_PATCH=<file>` replaces it (development).
- Launcher: after the game exits it takes back from the ini every option the game may have changed (it kept only the sun exposure, so in-game changes were shown stale and overwritten on its next save).
- Scroll bar: the game's own (`gClassClipFrame`'s sprites and methods: `onInit`, `setupScrollbar`, `updateMarkerPosition`, `onRender`) on a table standing for the clip and scroll frames, drawn through its own `drawRect` after the menu's render (`G.makeBar` / `G.wrapRender`); in the pause dialog past the rows' right edge as in Driving Aids. Slide: `draw.rectangle(r)` puts the origin at r's corner and clips to it (the game's clip frames draw in their own space through it, and each toggle row calls it with its `mDrawRect`), so the rows share one clip rectangle over the shown window, sit in one column scrolled by the rows above, and a change of the first shown row slides there in 0.2 s linearly as the game's scroll frames (`scrollTimeConst`); the selection arrow sets its own rectangle (screen space). ADVANCED SETTINGS draws no value at all (its `mValueCount` is 0 after activation: the row draws only a value matching `setGetFunction`); `mNoBG` alone still showed the black box once. The next-start rows draw (RESTART GAME) after their title in the small font (`gFonts.Small`, `PenShadow` taken from the row class's globals). Pause dialog: 10 rows drawn as in its Screen Layout (the 10th cut by the dialog's bottom edge), the selection moving in the first 9. Each row has its own clip rectangle (the screen's transition moves each row's `mDrawRect.x`, staggered); the tag is skipped while its row is off to the left, as the row skips itself (it was drawn in place while the rows slid in).
- The next-start rows (renderer, GPU, anisotropic filter, up to 60 fps) are left out of the race pause menu: only the main menu's Display Settings has them (`G.pageRows`, rows marked `restart`).
- Checked hidden: main menu (rows, Advanced page, scrolling, a change reverted on leaving), race pause menu on GL and Vulkan (Advanced page, dialog title and alignment, change + revert), and in a race vsync / FXAA / stretch / window size / bloom / light rays / DoF / crowd off and back on, live, on both renderers. Not yet tried by the user.

## 32:9 resolutions (2026-12-20)

- Internal resolution and window size gained 3840x1080 and 5120x1440 (32:9) in both launchers and the in-game Display Settings (`launcher/options.cpp`, `launcher/f1ce_launcher.cpp`, `runtime/hle_frontend.cpp`). No renderer change: the wide camera (`hle_aspect.cpp`) already takes any aspect ratio; widths above 5120 are capped by the 4x scale limit, so 7680x2160 is not offered.
- Checked hidden: Silverstone Quick Race on OpenGL at 3840x1080, one `aspect: entering` transition, 3D scene across the full width, HUD 16:9 in the middle.

## Trophy room: green squares (2026-12-23)

- Vulkan only: the trophy room's depth of field (fp_e63cdad1877b4599) draws a full-screen quad into 02550000 while it samples 02550000. That feedback loop is undefined in Vulkan; on the RX 6600 it left green 8x8 blocks on the screen's diagonal, where the quad's two triangles meet (RA272: 1008,560 at 1920x1080 in every frame). `feedback_copy` (`runtime/rsx_vk.cpp`): such a draw samples a copy of its target (one copy a frame there; not for antialiased targets, which are drawn in an image of their own).
- Checked hidden: 0 green frames with the fix, 30 and 60 fps before it both had them; OpenGL never did; San Marino races with MSAA 4x and off still 30 fps.
- Open: the reported white flash after re-opening the room was not reproduced (old build, about 15 openings, one of them with every frame captured). The scene luminance is stable there (target 3..7, rate 0.25).
- `F1CE_EXPOSURE_LOG=2` logs every frame, with the adaptation rate.

## Photo Mode (2026-12-25)

- Entry: PHOTO MODE row (second) in the race pause and replay menus (Lua: `G.photoRow` in `kSettingsPatch`, bridge `os.getenv("F1CE_PHOTO:<what>")`), L3 or P in a replay or an F1 TV race, P in the pause menu. Circle, Start, Esc, Backspace or P leaves; its button does not reach the game (`pad_filter`) or the replay bar (`replay_latch`). Scripts that reach a pause menu row by counting: every row after CONTINUE is one further down.
- Freeze: `photo::ticks` in `replay_ticks_probe` makes the main loop run 0 ticks. The cars' matrices and wheel angles are written for each sample and restored on leaving; `F1CE_PHOTO_LOG=1` compares every car's 0x1390 bytes with those before (0 words differ; in a replay +0x1374, the audio thread's read index, may).
- Camera: `photo_view_hook` on 0x2CED34 replaces the PlayerCam's output; the PlayerCam runs as the chase camera (id 0) so that the car is drawn as seen from outside.
- Motion blur and depth of field are a real multiple exposure (40, 96 or 240 frames averaged in linear light), so wheels, turning cars and foreground blur are right without a depth or velocity buffer. The game's own motion blur and depth of field are off meanwhile. While sampling, vblank runs at 240 Hz and most frames are not presented: about 1.4 s for 96 samples.
- Exposure: the scene luminance is set directly (`photo::exposure`), capped at twice the track's, since the game's adaptation made cars against the sun black.
- Hidden: the game's interface (blended draws without depth test on display buffers), the driving line (bit 0x10 of the halfword *(0x101108A4) + 0x58, read only by the track's render 0x2FB3A4) and the water drops on the glass (program 8213ee750eb96053) unless WATER ON LENS is on.
- OpenGL pitfall: the colour surfaces are sRGB textures and `texelFetch` ignores `GL_SKIP_DECODE_EXT`; the exposure shader reads them with `textureLod` at texel centres.
- Checked hidden, both renderers: pause, replay with and without Advanced Replay Mode, F1 TV Watch a race, Time Trial, heavy rain, 30 and 60 fps, 21:9, internal resolution 2x with MSAA 4x, pad, keyboard and mouse, race continued afterwards. User OK 2026-12-25; not tried on a Steam Deck.
- Known: `F1CE_REPLAY_LOG=1` crashed at the start of a replay (`log_world` follows unknown pointers; older than Photo Mode, debug log only).
