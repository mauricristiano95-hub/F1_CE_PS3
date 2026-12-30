"""Static recompiler: translates every PPU function of EBOOT.elf into C++.
`python tools/recomp.py online` translates ONLINE.elf (the multiplayer executable) into ../generated_online instead.

Output (in ../generated):
  ppu_funcs.h          declarations of every translated function
  ppu_NNN.cpp          function bodies (chunks)
  ppu_table.cpp        guest address -> host function table
  ppu_imports.cpp      import stub table (library, name, nid)
  recomp_report.txt    statistics, unresolved jump tables, unsupported instructions
"""
import bisect
import collections
import os
import re
import struct
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).parent))
import ppc  # noqa: E402
import ps3elf  # noqa: E402
from functions import CODE_SECTIONS, discover  # noqa: E402
from ppc import (RA, RB, RC, RD, RS, SIMM, UIMM, DS, BO, BI, BD, LI, AA, LK, CRFD, CRFS, L, SH, MB, ME,  # noqa: E402
                 SH64, MB64, SPR, CRM, VD, VA, VB, VC, VSIMM, VUIMM, VSH, Rc)

ROOT = Path(__file__).resolve().parents[1]
OUT = ROOT / "generated"
CHUNK = 400
HOOKS = {0x109BF4: "pit_fuel_hook",
         0x3FB310: "camera_projection_hook",   # camera projection and frustum, see runtime/hle_aspect.cpp
         0x10E54C: "opening_laps_failure_hook",
         0x2B5F60: "career_engine_article_hook",
         0x2AFAE4: "career_engine_review_hook",
         0x2A5A90: "career_engine_history_hook",
         0x2B5C98: "career_crash_article_hook", 0x2BE308: "career_crash_article_hook",
         0x2F0D14: "cube_render_hook", 0x2F3B34: "cube_render2_hook", 0x2F0390: "cube_wait_hook", 0x43B528: "cube_scene_hook",   # hle_cubemap.cpp
         0x2F141C: "skip_2f141c_hook", 0x2F1BEC: "skip_2f1bec_hook", 0x43F620: "skip_43f620_hook",   # hle_skipfn.cpp
         0x43FFA0: "skip_43ffa0_hook", 0x30388C: "skip_30388c_hook",
         0x447704: "motion_blur_get_hook", 0x452E08: "post_effects_hook", 0x2F2CEC: "effect_take_hook",   # hle_gfxopts.cpp
         0x3065F0: "car_lod_hook", 0x312900: "car_lod_hook",
         0x433F00: "crowd_hook", 0x431688: "crowd_hook", 0x4306C4: "crowd_hook",
         0x64F3F0: "rain_droplet_hook",
         0x2F22D4: "environment_env_hook", 0x2F5950: "environment_sky_hook",   # hle_environment.cpp
         0x48F88: "boot_language_hook", 0x1FE0EC: "boot_init_hook",   # hle_boot.cpp
         0x1F9EBC: "boot_attract_hook",
         0x11C150: "tyre_forces_hook", 0x117ED0: "wheel_update_hook",
         0x17B200: "car_tick_hook",   # hle_physics.cpp
         0x112818: "steer_input_hook", 0x1177F4: "suspension_hook",   # hle_handling.cpp
         0x1D5F50: "track_ai_speeds_hook", 0x1C04DC: "ai_faketimes_hook", 0x1C06C0: "ai_faketimes_query_hook", 0xCB0E4: "ai_pit_strategies_hook",
         0xE22B0: "ai_wet_speed_hook", 0x113F90: "tyre_wear_hook", 0x62761C: "career_trial_target_hook",
         0xBF5C8: "weather_forecast_hook", 0x151640: "ai_pit_stop_hook",
         0x14ECE4: "oil_slick_alloc_hook",   # hle_ai.cpp
         0x12E6D4: "penalty_tick_hook", 0x130EAC: "penalty_flags_hook",
         0x5EBF30: "penalty_line_hook", 0x607120: "penalty_line_hook", 0x614574: "penalty_results_hook",
         0x120658: "penalty_issue_hook", 0x151BDC: "penalty_pitbox_hook",
         0x10CBBC: "mechanical_failures_hook",   # hle_penalties.cpp
         0x10D3E8: "tyre_mount_hook", 0x5F833C: "interactive_pit_tick_hook",   # hle_mfd.cpp
         0x2E639C: "wheel_tex_load_hook", 0x2E3ED4: "wheel_tex_destroy_hook", 0x3082DC: "wheel_tex_update_hook",   # hle_soft_tyres.cpp
         0x6032A4: "career_save_enabled_hook", 0x1EBF2C: "career_resume_dispatch_hook",
         0x24777C: "career_resume_loader_hook", 0x3EBB2C: "ingame_save_host_hook",
         0x1E7EA8: "ingame_delete_host_hook", 0x24D870: "career_resume_loop_hook",
         0x24DBBC: "career_resume_cleanup_hook",   # hle_career_suspend.cpp
         0x25B6DC: "career_start_hook", 0x2AC0B4: "career_trial_offer_hook",   # career_start.cpp: new career's offers
         0x3574C0: "controller_update_hook",   # hle_rumble.cpp
         0x36F0E8: "playercam_update_hook", 0x36F79C: "playercam_setcam_hook",   # hle_camera.cpp
         0x36DEFC: "camshake_hook", 0x36C764: "camshake2_hook", 0x36DA0C: "camshake3_hook", 0x36DC3C: "camshake3_hook",
         0x5C8260: "audio_src_hook",   # hle_misc.cpp: 3D update of a sound source (distance, pan, Doppler)
         0x4C6280: "engine_snd_hook",   # hle_misc.cpp: a car's engine sound (grain engine inputs and update)
         0x5A9120: "lua_os_exit_hook", 0x5A566C: "lua_print_hook",
         0x58DE18: "lua_rawrunprotected_hook", 0x58DDA4: "lua_throw_hook",
         0x5A8EF0: "lua_os_getenv_hook", 0x585A54: "lua_pool_hook",   # hle_frontend.cpp
         0x3B268: "localised_text_hook",   # hle_frontend.cpp: the controller's name in the menus
         0x551FC4: "job_queue_hook", 0x54FEF0: "job_pool_hook", 0x54FF0C: "pool_reset_hook",   # hle_geom.cpp: the frame job buffers get more room
         0x4F6128: "geom_ring_alloc_hook",   # hle_geom.cpp: the geometry jobs' output ring (its allocation only)
         0x438E10: "dl_setup_hook", 0x438790: "dl_data_end_hook",   # hle_geom.cpp: the recorded draws' buffers
         0x1BFC14: "points_hook",   # mods.cpp: championship points for a finishing position (season pack)
         0x1CC818: "standings_driver_points_hook", 0x1CA5E0: "standings_team_points_hook",   # and the totals
         0x1D241C: "standings_sort_hook",
         0x52D504: "gfx_pool_setup_hook", 0x4EEADC: "gfx_main_alloc_hook",   # hle_gfxmem.cpp: graphics memory
         0x4EEC20: "gfx_local_alloc_hook",
         0x2CED34: "photo_view_hook",   # hle_photo.cpp: the view of the frame (camera matrix, field of view)
         0x154624: "replay_tv_world_hook"}   # hle_replay.cpp: TV/replay world capture + keep camera on pitting car
# debug probes: runtime code called with the context before the instruction at that address
PROBES = {0x1187EC: "probe_1187ec", 0x11B05C: "probe_11b05c",   # hle_physics.cpp
          0x43EBA8: "exposure_probe",   # hle_exposure.cpp: the scene luminance's target, before its adaptation
          0x10E6F8: "engine_blowout_probe",  # scheduled failure sets engine power to zero
          0x249518: "shake_tick_probe", 0x249B38: "shake_tick_probe",   # hle_physics.cpp: before a main loop tick
          0x249550: "shake_frame_probe", 0x249B40: "shake_frame_probe",   # and after the frame's last tick
          0x249504: "replay_ticks_probe", 0x249654: "replay_ticks_probe",   # hle_replay.cpp: the frame's tick count
          0x345DDC: "replay_clock_probe", 0x346B28: "replay_clock_probe", 0x346C48: "replay_clock_probe",   # real time
          0x2FB998: "replay_crowd_probe", 0x2FBCB8: "replay_crowd_probe",   # the crowd's animation step
          0x489AAC: "flip_label_written",   # hle_gcm.cpp: the flip handler set a label the RSX may wait for
          0x48B054: "put_written",   # hle_gcm.cpp: libgcm wrote PUT
          0x55165C: "joblist_job", 0x5516F0: "joblist_job", 0x551780: "joblist_entry",   # hle_joblist.cpp
          0x5517F8: "joblist_entry", 0x551878: "joblist_wait", 0x5515D0: "joblist_reserve", 0x550F7C: "joblist_pad",
          0x48ACC8: "joblist_compact", 0x489CB8: "joblist_w0_drained", 0x48ACA8: "joblist_prev_done",
          0x5514A4: "joblist_push",
          0x551278: "jobwait_551228", 0x551354: "jobwait_55127c", 0x55140C: "jobwait_5513b8",   # spu_pm.cpp: taken jobs
          0x5514A0: "jobpoll_551410",   # spu_pm.cpp: the MP3 decoder's "queue done?" poll
          0x536E7C: "mp3_result_536e7c",   # spu_pm.cpp: negative MP3 decode results (music ring overrun)
          0x5BBBB4: "audio_cmd",   # hle_misc.cpp: the sound engine's command dispatch (F1CE_AUDIO_CMD_LOG)
          0x75348: "lua_script_pre_load", 0x7534C: "lua_script_loaded", 0x75428: "lua_script_ran",   # hle_frontend.cpp: front-end script loader
          0x2036C4: "extra_overall_2036c4_probe", 0x1FCBF4: "extra_overall_1fcbf4_probe",   # extra_tracks.cpp
          0x248518: "extra_overall_248518_probe", 0x202A28: "extra_tt_202a28_probe",
          0x247F0C: "extra_tt_247f0c_probe", 0x61EFEC: "extra_tt_61efec_probe", 0x621AEC: "extra_tt_621aec_probe",
          0x2011B8: "extra_trophy_save1_probe", 0x2011D0: "extra_trophy_skip1_probe",
          0x201274: "extra_trophy_query_probe",
          0x1FE460: "extra_trophy_save3_probe", 0x1FE474: "extra_trophy_skip3_probe",
          0x249FDC: "wc_calendar_start_probe", 0x24A030: "wc_calendar_after_race_probe",
          0x24A004: "wc_calendar_next_track_probe", 0x1FD34C: "wc_calendar_wincheck_probe",
          0x28D768: "career_len_28d768_probe", 0x28EC74: "career_len_28ec74_probe",
          0x2B1DBC: "career_len_2b1dbc_probe",
          0x26BA30: "career_len_cseason_probe", 0x26BBF0: "career_len_cseason_probe",
          0x1EB0B8: "extra_setup_save_probe", 0x1EB154: "extra_setup_load1_probe",
          0x1EB180: "extra_setup_load2_save_probe", 0x1EB194: "extra_setup_load2_probe",
          0x652494: "lineup_speech", 0x4C71CC: "lineup_engine", 0x4BE910: "lineup_player",   # lineup.cpp: season packs
          0x5B488: "lineup_engine_sets",   # lineup.cpp: before a race loads its cars' engine recordings
          0x4A528: "wad_entry_name",   # mods.cpp: archive entry names asked for (F1CE_WAD_NAMES)
          0x1F8220: "grid_entrants_probe",   # grid.cpp: Quick Race grid from the season pack
          0x334674: "prop_mount_probe",   # classic_race.cpp: pit crew props on a node the classic cars lack
          0x1C3F30: "classic_aids_probe", 0x1C3FC0: "classic_aids_probe",   # and the player's driving aids
          0x1C374C: "classic_aids_probe", 0x1C37DC: "classic_aids_probe",
          0x1C4734: "classic_aids_probe", 0x1C47C4: "classic_aids_probe",
          0xDDF10: "ai_skill_ddf10_probe", 0x1072A4: "ai_skill_setup_probe",   # ai_skill.cpp: AI driver ratings
          0x107A48: "ai_skill_tick_probe",
          0x4EF4F0: "gfx_pool_counter_probe",   # hle_gfxmem.cpp: the main heap's seam guard and free bytes,
          0x4EF8C8: "gfx_cmdlist_size_probe", 0x4EF8F4: "gfx_cmdlist_probe",   # bigger command lists
          0x48ABC0: "frame_buf_reset_probe", 0x48A524: "frame_buf_reset_probe", 0x48AF0C: "frame_buf_reset_probe",
          0x48ADAC: "frame_buf_used_probe",   # hle_geom.cpp: the frame lists' data buffers (and the ring's use)
          0x48AA68: "geom_ring_map_probe", 0x48AE0C: "geom_ring_reset_probe"}   # the job output ring's size
# the job manager's waits: they only poll counters the SPUs write (0x5512B4: fn 0x55127C, the wait for every job of a
# queue, 3% of the main thread's busy time spinning at 4 CPUs before it blocked too)
SPIN_LOOPS = {0x551228, 0x5513BC, 0x5512B4}

# Guest GPRs, CR bits, VMX registers and CTR live in locals inside each translated function (F1CE_RECOMP_LOCALS=0: in
# the context, as before). The context escapes into every call, so the C++ compiler kept each access a load or store of
# it (GPRs ~40% of the instructions in the main thread's hottest functions, CR bytes ~10%, vectors ~7%, 2026-12-09;
# with GPRs, CR and CTR local: 4 CPUs +9.8% fps, main -14% CPU per frame). The locals go back to the context
# before anything that may read or write them (calls, indirect calls, system and HLE calls, hooks, probes, traps, the job
# wait spin) and are read again after it, and before every return. The CR field helpers get the local bits; helpers
# that read or write the whole CR (mfcr, mtcrf, mcrfs, stwcx./stdcx.) sync the CR only, and the ones that only touch
# XER, FPSCR, VSCR or the reservation keep everything.
LOCAL_REGS = os.environ.get("F1CE_RECOMP_LOCALS", "1") != "0"
LOCAL_VMX = os.environ.get("F1CE_RECOMP_LOCAL_VMX", "1") != "0"   # VMX registers too (c.v[n] -> vn)
CTX_SAFE = {"cr_cmp", "cr_cmp_s", "cr_fcmp", "cr_fp_rc", "cr6_vec", "ppu_get_cr", "ppu_set_cr", "ppu_mcrfs",
            "ppu_get_xer", "ppu_set_xer", "mtvscr", "mfvscr", "ppu_lwarx", "ppu_ldarx", "ppu_stwcx", "ppu_stdcx"}
CR_WHOLE = re.compile(r"\b(ppu_get_cr|ppu_set_cr|ppu_mcrfs|ppu_stwcx|ppu_stdcx)\(c[,)]")
CALL_STMT = re.compile(r"\b([A-Za-z_]\w*)\(c(\)|, [^;]*?\))\s*;")
CTX_CALL = re.compile(r"(@SA? )?\b([A-Za-z_]\w*)\(c[,)]")
GPR = re.compile(r"c\.r\[(\d+)\]")
CRB = re.compile(r"c\.cr\[(\d+)\]")
VR = re.compile(r"c\.v\[(\d+)\]")

# Calls by the PPU ABI (F1CE_RECOMP_ABI=0: every call syncs everything, as above). A direct call of a translated function
# (call_target, marked ABI_MARK) writes back only what the callee may read: r1, r2, the argument registers r3-r12 and
# v2-v13; afterwards only the results r3, r4 and v2 are read again. The caller keeps its locals of the registers a callee
# preserves (r14-r31, CR fields 2-4, v20-v31; r13 is never written) and the compiled code never reads the volatile ones
# (r0, r5-r12, CR fields 0/1/5-7, CTR, the other vectors) after a call without writing them first. A return writes back
# the results, r1, r2 and the preserved registers the function uses: callers that sync everything (indirect calls, calls
# of hooks and stubs, the runtime) read them all again, and the epilogue has restored them by then. Everything that may
# read or write other registers keeps the full sync: calls of import stubs (HLE), of functions with a hook or a probe and
# of NON_ABI, indirect calls, tail jumps and fall-throughs into the next function (shared code may continue with the
# caller's registers), probes, system calls, traps, the job wait spin.
# F1CE_RECOMP_ABI_CHECK=1 (test builds): before each ABI call the context slots of the caller's preserved GPRs get a poison
# value, and after it the caller's volatile GPR locals and CTR, so code that reads one across a call instead of a value it
# set uses 0xDEADBExx (an address fault there names it); the generator also lists call sites whose next instructions read
# a volatile register or CR bit before writing it (recomp_report.txt).
ABI = LOCAL_REGS and os.environ.get("F1CE_RECOMP_ABI", "1") != "0"
ABI_CHECK = ABI and os.environ.get("F1CE_RECOMP_ABI_CHECK") == "1"
ABI_MARK = " /*abi*/"
ABI_STMT = re.compile(r"\b([A-Za-z_]\w*\(c\));" + re.escape(ABI_MARK))
NON_ABI = set()   # translated functions called with the full sync (found by the checks above)
ABI_ARG_GPRS, ABI_RES_GPRS = set(range(1, 13)), {3, 4}
ABI_RET_GPRS = {1, 2, 3, 4} | set(range(13, 32))
ABI_ARG_VRS, ABI_RES_VRS, ABI_RET_VRS = set(range(2, 14)), {2}, {2} | set(range(20, 32))
ABI_KEPT_CRS = set(range(8, 20))
VOLATILE_GPRS, VOLATILE_CRS = {0} | set(range(5, 13)), set(range(0, 8)) | set(range(20, 32))
POISON = "0xDEADBEEFDEADBE00ull"
CR_OUT = re.compile(r"\b(?:cr_cmp|cr_cmp_s|cr_fcmp|cr6_vec|cr_fp_rc)\(((?:c\.cr\[\d+\], ){3}c\.cr\[\d+\])")
ASSIGN = re.compile(r"\bc\.(r|cr)\[(\d+)\] = (?!=)")


def abi_scan(name, lines, report):
    """ABI_CHECK: call sites whose following instructions (up to a label, branch or the next call) read a volatile GPR
    or CR bit before writing it: a callee that returns something there, or a caller that assumes the callee left it."""
    for i, line in enumerate(lines):
        m = ABI_STMT.search(line)
        if not m:
            continue
        written = set()
        for nxt in [line[m.end():]] + lines[i + 1:i + 40]:
            if nxt.lstrip().startswith("L_"):
                break
            calls = [cm for cm in CTX_CALL.finditer(nxt) if cm[2] not in CTX_SAFE]
            if calls:   # (up to the next call: what it reads is its own business)
                nxt = nxt[:calls[0].start()]
            for st in nxt.split(";"):
                # assignment targets and the four bits a CR field helper gets first are written; the rest is read
                outs = {(k, int(n)) for k, n in ASSIGN.findall(st)}
                src = ASSIGN.sub("", st)
                if "ppu_set_cr(c" in st or "ppu_mcrfs(c" in st or "ppu_stwcx(c" in st or "ppu_stdcx(c" in st:
                    outs |= {("cr", n) for n in range(32)}   # (mtcrf & co.: the fields they write, or more)
                if "ppu_trap_cond(31," in st:   # (an unconditional trap: its operands do not matter)
                    src = ""
                h = CR_OUT.search(src)
                if h:
                    outs |= {("cr", int(n)) for n in CRB.findall(h[1])}
                    src = src.replace(h[1], "")
                for kind, rx, vol in (("r", GPR, VOLATILE_GPRS), ("cr", CRB, VOLATILE_CRS)):
                    for n in map(int, rx.findall(src)):
                        if (kind, n) not in written and n in vol:
                            report.append(f"{name}: {m[1]} then {kind}{n} read: {nxt.strip()[:100]}")
                            written.add((kind, n))
                written |= outs
            if calls or "goto " in nxt or "return" in nxt or "switch" in nxt:   # (the end of the block)
                break


def cr_field(f):
    return ", ".join(f"c.cr[{4 * int(f) + k}]" for k in range(4))


def cr_helpers(line):
    """The CR field helpers on the bits (c.cr[n], renamed with the rest when localized)."""
    line = re.sub(r"\bset_cr_cmp\(c, (\d), ", lambda m: f"cr_cmp({cr_field(m[1])}, c.xer_so, ", line)
    line = re.sub(r"\bset_cr_s\(c, (\d), ", lambda m: f"cr_cmp_s({cr_field(m[1])}, c.xer_so, ", line)
    line = re.sub(r"\bset_cr_fcmp\(c, (\d), ", lambda m: f"cr_fcmp({cr_field(m[1])}, ", line)
    line = line.replace("vmx::set_cr6(c, ", f"vmx::cr6_vec({cr_field(6)}, ")
    line = line.replace("ppu_fp_rc(c)", f"cr_fp_rc({cr_field(1)}, c.fpscr)")

    def mcrf(m):
        d, s_ = int(m[1]), int(m[2])
        tmp = " ".join(f"u8 t{k} = c.cr[{4 * s_ + k}];" for k in range(4))
        return "{ " + tmp + " " + " ".join(f"c.cr[{4 * d + k}] = t{k};" for k in range(4)) + " }"
    return re.sub(r"\bppu_mcrf\(c, (\d), (\d)\);", mcrf, line)


def localize(name, lines, report=None):
    """Body lines with c.r[n], c.cr[n], c.v[n] and c.ctr as locals, synced as above; returns (entry line, body lines)."""
    lines = [cr_helpers(line) for line in lines]
    if ABI_CHECK and report is not None:
        abi_scan(name, lines, report)
    gprs = sorted({int(n) for line in lines for n in GPR.findall(line)})
    crs = sorted({int(n) for line in lines for n in CRB.findall(line)})
    vrs = sorted({int(n) for line in lines for n in VR.findall(line)}) if LOCAL_VMX else []
    ctr = any("c.ctr" in line for line in lines)
    if not gprs and not crs and not vrs and not ctr:
        return None, [line.replace(ABI_MARK, "") for line in lines]
    out = []
    for line in lines:
        abi = []   # (ABI calls stand aside while the other calls get the full sync)
        line = ABI_STMT.sub(lambda m: abi.append(m[1]) or f"@A{len(abi) - 1}@", line)
        line = CALL_STMT.sub(lambda m: m[0] if m[1] in CTX_SAFE else f"@S {m[0]} @L", line)
        line = re.sub(r"@A(\d+)@", lambda m: f"@SA {abi[int(m[1])]}; @LA", line)
        line = line.replace("PPU_SPIN();", "@S PPU_SPIN(); @L")
        line = re.sub(r"\breturn;", "{ @R return; }", line)
        for m in CTX_CALL.finditer(line):
            if m[2] not in CTX_SAFE and not m[1]:
                raise SystemExit(f"localize: {name}: call not synced: {line.strip()}")
        if CR_WHOLE.search(line):   # (nothing before the call on its line changes the CR)
            line = f"@C {line} @c"
        line = GPR.sub(r"r\1", CRB.sub(r"cr\1", line)).replace("c.ctr", "ctr_")
        if LOCAL_VMX:
            line = VR.sub(r"v\1", line)
        out.append(line)
    cr_store = " ".join(f"c.cr[{n}] = cr{n};" for n in crs)
    cr_load = " ".join(f"cr{n} = c.cr[{n}];" for n in crs)
    store = " ".join([f"c.r[{n}] = r{n};" for n in gprs] + ([cr_store] if crs else []) +
                     [f"c.v[{n}] = v{n};" for n in vrs] + (["c.ctr = ctr_;"] if ctr else []))
    load = " ".join([f"r{n} = c.r[{n}];" for n in gprs] + ([cr_load] if crs else []) +
                    [f"v{n} = c.v[{n}];" for n in vrs] + (["ctr_ = c.ctr;"] if ctr else []))
    if ABI:
        abi_store = " ".join([f"c.r[{n}] = r{n};" for n in gprs if n in ABI_ARG_GPRS] +
                             [f"c.v[{n}] = v{n};" for n in vrs if n in ABI_ARG_VRS])
        abi_load = " ".join([f"r{n} = c.r[{n}];" for n in gprs if n in ABI_RES_GPRS] +
                            [f"v{n} = c.v[{n}];" for n in vrs if n in ABI_RES_VRS])
        if ABI_CHECK:
            abi_store += " " + " ".join(f"c.r[{n}] = {POISON} | {n};" for n in gprs if 14 <= n <= 31)
            abi_load += " " + " ".join([f"r{n} = {POISON} | {n};" for n in gprs if n in VOLATILE_GPRS] +
                                       ([f"ctr_ = {POISON};"] if ctr else []))
        ret_store = " ".join([f"c.r[{n}] = r{n};" for n in gprs if n in ABI_RET_GPRS] +
                             [f"c.cr[{n}] = cr{n};" for n in crs if n in ABI_KEPT_CRS] +
                             [f"c.v[{n}] = v{n};" for n in vrs if n in ABI_RET_VRS])
    else:
        abi_store, abi_load, ret_store = store, load, store
    out = [line.replace("@SA", abi_store).replace("@LA", abi_load).replace("@R", ret_store).replace("@S", store)
           .replace("@L", load).replace("@C", cr_store).replace("@c", cr_load) for line in out]
    out.append(f"\t{ret_store}")   # (falling off the end)
    entry = ([f"u64 r{n} = c.r[{n}];" for n in gprs] + [f"u8 cr{n} = c.cr[{n}];" for n in crs] +
             [f"v128 v{n} = c.v[{n}];" for n in vrs] + (["u64 ctr_ = c.ctr;"] if ctr else []))
    return "\t" + " ".join(entry), out

LOAD_INT = {  # mnemonic: (size, signed, update, indexed)
    "lbz": (1, 0, 0, 0), "lbzu": (1, 0, 1, 0), "lbzx": (1, 0, 0, 1), "lbzux": (1, 0, 1, 1),
    "lhz": (2, 0, 0, 0), "lhzu": (2, 0, 1, 0), "lhzx": (2, 0, 0, 1), "lhzux": (2, 0, 1, 1),
    "lha": (2, 1, 0, 0), "lhau": (2, 1, 1, 0), "lhax": (2, 1, 0, 1), "lhaux": (2, 1, 1, 1),
    "lwz": (4, 0, 0, 0), "lwzu": (4, 0, 1, 0), "lwzx": (4, 0, 0, 1), "lwzux": (4, 0, 1, 1),
    "lwa": (4, 1, 0, 0), "lwax": (4, 1, 0, 1), "lwaux": (4, 1, 1, 1),
    "ld": (8, 0, 0, 0), "ldu": (8, 0, 1, 0), "ldx": (8, 0, 0, 1), "ldux": (8, 0, 1, 1),
}
STORE_INT = {
    "stb": (1, 0, 0), "stbu": (1, 1, 0), "stbx": (1, 0, 1), "stbux": (1, 1, 1),
    "sth": (2, 0, 0), "sthu": (2, 1, 0), "sthx": (2, 0, 1), "sthux": (2, 1, 1),
    "stw": (4, 0, 0), "stwu": (4, 1, 0), "stwx": (4, 0, 1), "stwux": (4, 1, 1),
    "std": (8, 0, 0), "stdu": (8, 1, 0), "stdx": (8, 0, 1), "stdux": (8, 1, 1),
}
LOAD_FP = {"lfs": (4, 0, 0), "lfsu": (4, 1, 0), "lfsx": (4, 0, 1), "lfsux": (4, 1, 1),
           "lfd": (8, 0, 0), "lfdu": (8, 1, 0), "lfdx": (8, 0, 1), "lfdux": (8, 1, 1)}
STORE_FP = {"stfs": (4, 0, 0), "stfsu": (4, 1, 0), "stfsx": (4, 0, 1), "stfsux": (4, 1, 1),
            "stfd": (8, 0, 0), "stfdu": (8, 1, 0), "stfdx": (8, 0, 1), "stfdux": (8, 1, 1)}
NOPS = {"dcbt", "dcbst", "dcbf", "dcbtst", "icbi", "dcbi", "dst", "dstst", "dss"}
# Memory barriers must survive translation: other host threads (PPU threads, SPU interpreters, the RSX
# front end) observe guest memory, so the C++ compiler may not reorder accesses across them.
BARRIERS = {"sync": "PPU_SYNC();", "eieio": "PPU_EIEIO();", "isync": "PPU_EIEIO();"}

# VMX ops that map 1:1 onto a runtime helper taking register operands
VMX_VA_VB = {"vaddfp", "vsubfp", "vxor", "vor", "vand", "vandc", "vnor", "vmaxfp", "vminfp", "vslw", "vsrw",
             "vsraw", "vslh", "vsrh", "vsrah", "vrlw", "vrlb", "vrlh", "vadduwm", "vadduhm", "vaddubm",
             "vsubuwm", "vsubuhm", "vsububm", "vmrghw", "vmrglw", "vmrghh", "vmrglh", "vmrghb", "vmrglb",
             "vpkswss", "vpkshss", "vpkswus", "vpkshus", "vpkuwum", "vpkuhum", "vsumsws", "vmulouh",
             "vmuleuh", "vmulosh", "vmulesh", "vcmpeqfp", "vcmpgtfp", "vcmpgefp", "vcmpbfp", "vcmpequw",
             "vcmpequh", "vcmpequb", "vcmpgtsw", "vcmpgtuw", "vcmpgtsh", "vcmpgtuh", "vcmpgtsb", "vcmpgtub",
             "vaddsws", "vaddshs", "vsubsws", "vsubshs", "vmaxsw", "vminsw", "vmaxsh", "vminsh",
             "vavgub", "vslo", "vsro", "vsl", "vsr"}
VMX_VB = {"vrefp", "vrsqrtefp", "vexptefp", "vlogefp", "vrfin", "vrfiz", "vrfip", "vrfim",
          "vupkhsb", "vupkhsh", "vupklsb", "vupklsh"}
VMX_VA_VB_VC = {"vmaddfp", "vnmsubfp", "vsel", "vperm", "vmsumuhm", "vmsumshm", "vmhaddshs", "vmladduhm"}


def mask64(mb: int, me: int) -> int:
    """IBM-numbered mask with bits mb..me set (bit 0 = MSB), wrapping if mb > me."""
    def ones_from(b):            # bits b..63
        return (1 << (64 - b)) - 1
    if mb <= me:
        return ones_from(mb) & ~ones_from(me + 1) & 0xFFFFFFFFFFFFFFFF if me < 63 else ones_from(mb)
    return (ones_from(mb) | (~ones_from(me + 1) & 0xFFFFFFFFFFFFFFFF)) & 0xFFFFFFFFFFFFFFFF


def hx(v: int) -> str:
    return f"0x{v & 0xFFFFFFFFFFFFFFFF:X}ull"


class FuncGen:
    def __init__(self, rc, start, end):
        self.rc, self.start, self.end = rc, start, end
        self.elf = rc.elf
        self.labels = set()
        self.loop_heads = set()   # targets of backward branches: guest memory must be read again (spin loops)
        self.cur = self.start
        self.lines = []
        self.dispatch_all = False

    # ---------------------------------------------------------- helpers
    def ra0(self, w):
        return "0" if RA(w) == 0 else f"c.r[{RA(w)}]"

    def ea_d(self, w, disp):
        return f"(u32)({self.ra0(w)} + {disp})" if RA(w) else f"(u32){disp & 0xFFFFFFFF}u"

    def ea_x(self, w):
        return f"(u32)({self.ra0(w)} + c.r[{RB(w)}])" if RA(w) else f"(u32)c.r[{RB(w)}]"

    def cr0(self, expr):
        return f"set_cr_s(c, 0, (s64)({expr}));"

    def in_func(self, t):
        return self.start <= t < self.end

    def call_target(self, t, ret_addr):
        name = self.rc.func_name(t)
        if name is None:
            self.rc.report["bad call target"].append(f"{t:#x}")
            return f"call_indirect(c, 0x{t:X});"
        abi = ABI and t in self.rc.starts and t not in HOOKS and t not in self.rc.probe_funcs and t not in NON_ABI
        return f"c.lr = 0x{ret_addr:X}; {name}(c);{ABI_MARK if abi else ''} c.cur_fn = 0x{self.start:X};"

    def jump(self, t):
        """Unconditional transfer to t (no link)."""
        if self.in_func(t):
            self.labels.add(t)
            if t <= self.cur:
                self.loop_heads.add(t)
            return f"goto L_{t:X};"
        name = self.rc.func_name(t)
        if name is None:
            self.rc.report["bad jump target"].append(f"{t:#x}")
            return f"call_indirect(c, 0x{t:X}); return;"
        return f"{name}(c); return;"

    def bc_cond(self, bo, bi):
        pre, parts = "", []
        if not bo & 4:
            pre = "c.ctr--; "
            parts.append("c.ctr == 0" if bo & 2 else "c.ctr != 0")
        if not bo & 16:
            parts.append(f"c.cr[{bi}]" if bo & 8 else f"!c.cr[{bi}]")
        return pre, (" && ".join(parts) if parts else "true")

    # ---------------------------------------------------------- body
    def generate(self):
        body = []
        a = self.start
        last_m = None
        while a < self.end:
            w = self.elf.u32(a)
            m = ppc.decode(w)
            self.cur = a
            code = self.translate(a, w, m) if m else None
            if code is None:
                if m is None:
                    code = f"trap_invalid(c, 0x{a:X}, 0x{w:08X}u); return;"
                else:
                    self.rc.report["unsupported"][m] += 1
                    code = f"trap_unsupported(c, 0x{a:X}, \"{m}\"); return;"
            if m and (m in LOAD_INT or m in STORE_INT or m in LOAD_FP or m in STORE_FP or m.startswith(("lv", "stv"))
                      or (m in ("b", "bc", "bcctr", "bclr") and LK(w))):
                code = f"PPU_PC(0x{a:X}); {code}"
            body.append((a, code, m))
            last_m = (m, w)
            a += 4
        # fall-through into the next function
        tail = None
        m, w = last_m
        ends_flow = m in ("b",) and not LK(w) or (m == "bclr" and BO(w) & 0x14 == 0x14) or \
            (m == "bcctr" and BO(w) & 0x14 == 0x14 and not LK(w)) or (m is None)
        if not ends_flow:
            nxt = self.rc.func_name(self.end)
            tail = f"{nxt}(c); return;" if nxt else "return;"

        out = [f"PPU_FUNC({self.rc.func_name(self.start)}) {{", f"\tc.cur_fn = 0x{self.start:X};"]
        if self.start in HOOKS:   # runtime code that may take the function over
            out.insert(0, f"bool {HOOKS[self.start]}(PPUContext& c);")
            out.append(f"\tif ({HOOKS[self.start]}(c)) return;")
        for pa in sorted(PROBES):
            if self.start <= pa < self.end:
                out.insert(0, f"void {PROBES[pa]}(PPUContext& c);")
        lines = []
        for a, code, m in body:
            if a in self.labels or self.dispatch_all:
                lines.append(f"L_{a:X}:")
            if a in SPIN_LOOPS:
                lines.append("\tPPU_SPIN();")
            elif a in self.loop_heads or self.dispatch_all:
                lines.append("\tPPU_LOOP();")
            if a in PROBES:
                lines.append(f"\t{PROBES[a]}(c);")
            lines.append(f"\t{code}")
        if tail:
            lines.append(f"\t{tail}")
        if LOCAL_REGS:   # (after the hook: it may change the arguments)
            entry, lines = localize(self.rc.func_name(self.start), lines, self.rc.report["abi check"])
            if entry:
                out.append(entry)
        out += lines
        out.append("}")
        return "\n".join(out)

    # ---------------------------------------------------------- translation
    def translate(self, a, w, m):
        d, s, ra, rb = RD(w), RS(w), RA(w), RB(w)
        r = lambda n: f"c.r[{n}]"  # noqa: E731
        rc_ = Rc(w)

        # ---- integer arithmetic (immediate)
        if m == "addi":
            return f"c.r[{d}] = {self.ra0(w)} + {hx(SIMM(w))};"
        if m == "addis":
            return f"c.r[{d}] = {self.ra0(w)} + {hx(SIMM(w) << 16)};"
        if m in ("addic", "addic."):
            code = f"{{ u64 x = {r(ra)}; c.r[{d}] = x + {hx(SIMM(w))}; c.xer_ca = c.r[{d}] < x; }}"
            return code + (self.cr0(r(d)) if m == "addic." else "")
        if m == "subfic":
            return f"{{ u64 x = {r(ra)}; c.r[{d}] = {hx(SIMM(w))} - x; c.xer_ca = x <= {hx(SIMM(w))}; }}"
        if m == "mulli":
            return f"c.r[{d}] = (u64)((s64){r(ra)} * {SIMM(w)}ll);"
        if m in ("ori", "oris", "xori", "xoris"):
            imm = UIMM(w) << (16 if m.endswith("s") else 0)
            op = "|" if m.startswith("o") else "^"
            if m == "ori" and s == ra and imm == 0:
                return ";"
            return f"c.r[{ra}] = {r(s)} {op} {hx(imm)};"
        if m in ("andi.", "andis."):
            imm = UIMM(w) << (16 if m == "andis." else 0)
            return f"c.r[{ra}] = {r(s)} & {hx(imm)}; " + self.cr0(r(ra))

        # ---- compares
        if m in ("cmpi", "cmp", "cmpli", "cmpl"):
            f = CRFD(w)
            other = hx(SIMM(w)) if m == "cmpi" else (hx(UIMM(w)) if m == "cmpli" else r(rb))
            if m in ("cmpi", "cmp"):
                if L(w):
                    return f"set_cr_cmp(c, {f}, (s64){r(ra)}, (s64){other});"
                return f"set_cr_cmp(c, {f}, (s64)(s32){r(ra)}, (s64)(s32){other});"
            if L(w):
                return f"set_cr_cmp(c, {f}, (u64){r(ra)}, (u64){other});"
            return f"set_cr_cmp(c, {f}, (u64)(u32){r(ra)}, (u64)(u32){other});"

        # ---- XO-form arithmetic
        if m in ppc.OP31_XO.values():
            if ppc.OE(w):
                return None
            A, B, D = r(ra), r(rb), f"c.r[{d}]"
            e = {
                "add": f"{D} = {A} + {B};",
                "subf": f"{D} = {B} - {A};",
                "neg": f"{D} = (u64)(-(s64){A});",
                "mullw": f"{D} = (u64)((s64)(s32){A} * (s64)(s32){B});",
                "mulld": f"{D} = (u64)((s64){A} * (s64){B});",
                "mulhw": f"{D} = (u64)(((s64)(s32){A} * (s64)(s32){B}) >> 32);",
                "mulhwu": f"{D} = (u64)(((u64)(u32){A} * (u64)(u32){B}) >> 32);",
                "mulhd": f"{D} = (u64)(((__int128)(s64){A} * (__int128)(s64){B}) >> 64);",
                "mulhdu": f"{D} = (u64)(((unsigned __int128){A} * (unsigned __int128){B}) >> 64);",
                "divw": f"{D} = (u64)(u32)ppu_divw((s32){A}, (s32){B});",
                "divwu": f"{D} = (u32){B} ? (u64)((u32){A} / (u32){B}) : 0;",
                "divd": f"{D} = (u64)ppu_divd((s64){A}, (s64){B});",
                "divdu": f"{D} = {B} ? {A} / {B} : 0;",
                "addc": f"{{ u64 x = {A}, y = {B}; {D} = x + y; c.xer_ca = {D} < x; }}",
                "subfc": f"{{ u64 x = {A}, y = {B}; {D} = y - x; c.xer_ca = y >= x; }}",
                "adde": f"{{ u64 x = {A}, y = {B}; u64 t = x + y; u8 c1 = t < x; {D} = t + c.xer_ca; c.xer_ca = c1 | ({D} < t); }}",
                "subfe": f"{{ u64 x = ~{A}, y = {B}; u64 t = x + y; u8 c1 = t < x; {D} = t + c.xer_ca; c.xer_ca = c1 | ({D} < t); }}",
                "addze": f"{{ u64 x = {A}; {D} = x + c.xer_ca; c.xer_ca = {D} < x; }}",
                "subfze": f"{{ u64 x = ~{A}; {D} = x + c.xer_ca; c.xer_ca = {D} < x; }}",
                "addme": f"{{ u64 x = {A}; {D} = x + c.xer_ca - 1; c.xer_ca = (x != 0) | c.xer_ca; }}",
                "subfme": f"{{ u64 x = ~{A}; {D} = x + c.xer_ca - 1; c.xer_ca = (x != 0) | c.xer_ca; }}",
            }[m]
            return e + (self.cr0(D) if rc_ else "")

        # ---- logical / shifts (X-form, result in RA)
        A, S, B = f"c.r[{ra}]", r(s), r(rb)
        logic = {
            "and": f"{A} = {S} & {B};", "or": f"{A} = {S} | {B};", "xor": f"{A} = {S} ^ {B};",
            "nor": f"{A} = ~({S} | {B});", "andc": f"{A} = {S} & ~{B};", "orc": f"{A} = {S} | ~{B};",
            "nand": f"{A} = ~({S} & {B});", "eqv": f"{A} = ~({S} ^ {B});",
            "extsb": f"{A} = (u64)(s64)(s8){S};", "extsh": f"{A} = (u64)(s64)(s16){S};",
            "extsw": f"{A} = (u64)(s64)(s32){S};",
            "cntlzw": f"{A} = clz32((u32){S});", "cntlzd": f"{A} = clz64({S});",
            "slw": f"{{ u64 n = {B} & 63; {A} = n > 31 ? 0 : (u64)(u32)((u32){S} << n); }}",
            "srw": f"{{ u64 n = {B} & 63; {A} = n > 31 ? 0 : (u64)((u32){S} >> n); }}",
            "sld": f"{{ u64 n = {B} & 127; {A} = n > 63 ? 0 : {S} << n; }}",
            "srd": f"{{ u64 n = {B} & 127; {A} = n > 63 ? 0 : {S} >> n; }}",
            "sraw": f"{{ s32 x = (s32){S}; u64 n = {B} & 63; if (n > 31) {{ {A} = (u64)(s64)(x >> 31); c.xer_ca = x < 0; }} "
                    f"else {{ {A} = (u64)(s64)(x >> n); c.xer_ca = x < 0 && (x & ((1u << n) - 1)); }} }}",
            "srad": f"{{ s64 x = (s64){S}; u64 n = {B} & 127; if (n > 63) {{ {A} = (u64)(x >> 63); c.xer_ca = x < 0; }} "
                    f"else {{ {A} = (u64)(x >> n); c.xer_ca = x < 0 && (n && ((u64)x << (64 - n))); }} }}",
        }
        if m in logic:
            if m == "or" and s == rb:
                code = f"{A} = {S};" if s != ra else ";"
            else:
                code = logic[m]
            return code + (self.cr0(A) if rc_ else "")
        if m == "srawi":
            n = SH(w)
            ca = f"x < 0 && (x & 0x{(1 << n) - 1:X})" if n else "0"
            return f"{{ s32 x = (s32){S}; {A} = (u64)(s64)(x >> {n}); c.xer_ca = {ca}; }}" + (self.cr0(A) if rc_ else "")
        if m == "sradi":
            n = SH64(w)
            ca = f"x < 0 && (x & 0x{(1 << n) - 1:X}ll)" if n else "0"
            return f"{{ s64 x = (s64){S}; {A} = (u64)(x >> {n}); c.xer_ca = {ca}; }}" + (self.cr0(A) if rc_ else "")

        # ---- rotates
        if m in ("rlwinm", "rlwimi", "rlwnm"):
            msk = mask64(MB(w) + 32, ME(w) + 32)
            rot = f"rotl32x((u32){S}, {SH(w)})" if m != "rlwnm" else f"rotl32x((u32){S}, (u32){B} & 31)"
            if m == "rlwimi":
                code = f"{A} = ({rot} & {hx(msk)}) | ({A} & {hx(~msk)});"
            else:
                code = f"{A} = {rot} & {hx(msk)};"
            return code + (self.cr0(A) if rc_ else "")
        if m in ("rldicl", "rldicr", "rldic", "rldimi"):
            sh, mb = SH64(w), MB64(w)
            msk = {"rldicl": mask64(mb, 63), "rldicr": mask64(0, mb), "rldic": mask64(mb, 63 - sh),
                   "rldimi": mask64(mb, 63 - sh)}[m]
            rot = f"rotl64({S}, {sh})" if sh else S
            if m == "rldimi":
                code = f"{A} = ({rot} & {hx(msk)}) | ({A} & {hx(~msk)});"
            else:
                code = f"{A} = {rot} & {hx(msk)};"
            return code + (self.cr0(A) if rc_ else "")
        if m in ("rldcl", "rldcr"):
            mb = MB64(w)
            msk = mask64(mb, 63) if m == "rldcl" else mask64(0, mb)
            return f"{A} = rotl64({S}, {B} & 63) & {hx(msk)};" + (self.cr0(A) if rc_ else "")

        # ---- loads / stores
        if m in LOAD_INT:
            size, signed, upd, idx = LOAD_INT[m]
            disp = DS(w) if m in ("ld", "ldu", "lwa") else SIMM(w)
            ea = self.ea_x(w) if idx else self.ea_d(w, disp)
            fn = {1: "ld8", 2: "ld16", 4: "ld32", 8: "ld64"}[size]
            cast = {1: "s8", 2: "s16", 4: "s32"}.get(size) if signed else None
            val = f"(u64)(s64)({cast}){fn}(ea)" if cast else f"(u64){fn}(ea)"
            return f"{{ u32 ea = {ea}; c.r[{d}] = {val};" + (f" c.r[{ra}] = ea;" if upd else "") + " }"
        if m in STORE_INT:
            size, upd, idx = STORE_INT[m]
            disp = DS(w) if m in ("std", "stdu") else SIMM(w)
            ea = self.ea_x(w) if idx else self.ea_d(w, disp)
            fn = {1: "st8", 2: "st16", 4: "st32", 8: "st64"}[size]
            cast = {1: "u8", 2: "u16", 4: "u32", 8: "u64"}[size]
            return f"{{ u32 ea = {ea}; {fn}(ea, ({cast}){r(s)});" + (f" c.r[{ra}] = ea;" if upd else "") + " }"
        if m in LOAD_FP:
            size, upd, idx = LOAD_FP[m]
            ea = self.ea_x(w) if idx else self.ea_d(w, SIMM(w))
            val = f"c.f[{d}].d = (double)ldf32(ea);" if size == 4 else f"c.f[{d}].u = ld64(ea);"
            return f"{{ u32 ea = {ea}; {val}" + (f" c.r[{ra}] = ea;" if upd else "") + " }"
        if m in STORE_FP:
            size, upd, idx = STORE_FP[m]
            ea = self.ea_x(w) if idx else self.ea_d(w, SIMM(w))
            val = f"stf32(ea, (float)c.f[{s}].d);" if size == 4 else f"st64(ea, c.f[{s}].u);"
            return f"{{ u32 ea = {ea}; {val}" + (f" c.r[{ra}] = ea;" if upd else "") + " }"
        if m == "stfiwx":
            return f"st32({self.ea_x(w)}, (u32)c.f[{s}].u);"
        if m in ("lswi", "stswi"):   # (ONLINE.BIN's small struct copies) NB bytes, 4 per register from rD/rS on
            n = RB(w) or 32
            ea = f"(u32)c.r[{ra}]" if ra else "0u"
            reg = d if m == "lswi" else s
            out = [f"{{ u32 ea = {ea};"]
            if m == "lswi":
                for k in range((n + 3) // 4):
                    out.append(f"c.r[{(reg + k) % 32}] = 0;")
            for k in range(n):
                rr, sh = (reg + k // 4) % 32, 24 - 8 * (k % 4)
                if m == "lswi":
                    out.append(f"c.r[{rr}] |= (u64)ld8(ea + {k}) << {sh};")
                else:
                    out.append(f"st8(ea + {k}, (u8)(c.r[{rr}] >> {sh}));")
            return " ".join(out) + " }"
        if m in ("lwbrx", "lhbrx", "ldbrx"):
            fn = {"lwbrx": "ld32le", "lhbrx": "ld16le", "ldbrx": "ld64le"}[m]
            return f"c.r[{d}] = (u64){fn}({self.ea_x(w)});"
        if m in ("stwbrx", "sthbrx", "stdbrx"):
            fn, cast = {"stwbrx": ("st32le", "u32"), "sthbrx": ("st16le", "u16"), "stdbrx": ("st64le", "u64")}[m]
            return f"{fn}({self.ea_x(w)}, ({cast}){r(s)});"
        if m == "lwarx":
            return f"c.r[{d}] = ppu_lwarx(c, {self.ea_x(w)});"
        if m == "ldarx":
            return f"c.r[{d}] = ppu_ldarx(c, {self.ea_x(w)});"
        if m == "stwcx.":
            return f"ppu_stwcx(c, {self.ea_x(w)}, (u32){r(s)});"
        if m == "stdcx.":
            return f"ppu_stdcx(c, {self.ea_x(w)}, {r(s)});"
        if m in NOPS:
            return ";"
        if m in BARRIERS:
            return BARRIERS[m]
        if m == "dcbz":
            return f"ppu_dcbz({self.ea_x(w)});"

        # ---- special registers / CR
        if m == "mfspr":
            spr = SPR(w)
            src = {1: "ppu_get_xer(c)", 8: "c.lr", 9: "c.ctr", 256: "c.vrsave"}.get(spr)
            if src is None:
                return f"trap_unsupported(c, 0x{a:X}, \"mfspr {spr}\"); return;"
            return f"c.r[{d}] = {src};"
        if m == "mtspr":
            spr = SPR(w)
            dst = {1: f"ppu_set_xer(c, {r(s)});", 8: f"c.lr = {r(s)};", 9: f"c.ctr = {r(s)};",
                   256: f"c.vrsave = (u32){r(s)};"}.get(spr)
            return dst or f"trap_unsupported(c, 0x{a:X}, \"mtspr {spr}\"); return;"
        if m == "mftb":
            return f"c.r[{d}] = ppu_timebase();"
        if m == "mfcr":
            if w & (1 << 20):    # mfocrf: only the selected field is defined, full value is fine
                pass
            return f"c.r[{d}] = ppu_get_cr(c);"
        if m == "mtcrf":
            return f"ppu_set_cr(c, (u32){r(s)}, 0x{CRM(w):02X});"
        if m == "mcrf":
            return f"ppu_mcrf(c, {CRFD(w)}, {CRFS(w)});"
        cr_ops = {"crnor": "!(A | B)", "crxor": "A ^ B", "cror": "A | B", "crandc": "A & !B", "crand": "A & B",
                  "crnand": "!(A & B)", "creqv": "!(A ^ B)", "crorc": "A | !B"}
        if m in cr_ops:
            e = cr_ops[m].replace("A", f"c.cr[{ra}]").replace("B", f"c.cr[{rb}]")
            return f"c.cr[{d}] = (u8)({e});"

        # ---- traps / syscalls
        if m in ("tw", "twi", "td", "tdi"):
            to = d
            wide = m.startswith("td")
            x = f"(s64){r(ra)}" if wide else f"(s64)(s32){r(ra)}"
            y = (hx(SIMM(w)) if m.endswith("i") else r(rb))
            y = f"(s64){y}" if wide else f"(s64)(s32){y}"
            return f"if (ppu_trap_cond({to}, {x}, {y})) {{ trap_hit(c, 0x{a:X}); return; }}"
        if m == "sc":
            return f"c.pc = 0x{a:X}; ppu_syscall(c);"

        # ---- branches
        if m == "b":
            t = (LI(w) if AA(w) else a + LI(w)) & 0xFFFFFFFF
            if LK(w):
                return self.call_target(t, a + 4) if t != a + 4 else f"c.lr = 0x{a + 4:X};"
            return self.jump(t)
        if m == "bc":
            t = (BD(w) if AA(w) else a + BD(w)) & 0xFFFFFFFF
            pre, cond = self.bc_cond(BO(w), BI(w))
            if LK(w):
                if t == a + 4:
                    return f"{pre}c.lr = 0x{a + 4:X};"
                return f"{pre}if ({cond}) {{ {self.call_target(t, a + 4)} }}"
            return f"{pre}if ({cond}) {{ {self.jump(t)} }}"
        if m == "bclr":
            pre, cond = self.bc_cond(BO(w), BI(w))
            if LK(w):
                return f"{pre}if ({cond}) {{ u32 t = (u32)c.lr; c.lr = 0x{a + 4:X}; call_indirect(c, t); }}"
            return f"{pre}if ({cond}) return;"
        if m == "bcctr":
            pre, cond = self.bc_cond(BO(w) | 4, BI(w))  # bcctr never decrements CTR
            if LK(w):
                return f"if ({cond}) {{ c.lr = 0x{a + 4:X}; call_indirect(c, (u32)c.ctr); c.cur_fn = 0x{self.start:X}; }}"
            return f"if ({cond}) {{ {self.switch_jump(a)} }}"

        # ---- floating point
        fd, fa, fb, fc = d, ra, rb, RC(w)
        F = lambda n: f"c.f[{n}].d"  # noqa: E731
        fp_a = {
            "fadd": f"{F(fa)} + {F(fb)}", "fsub": f"{F(fa)} - {F(fb)}", "fmul": f"{F(fa)} * {F(fc)}",
            "fdiv": f"{F(fa)} / {F(fb)}", "fmadd": f"fma_f64({F(fa)}, {F(fc)}, {F(fb)})",
            "fmsub": f"fma_f64({F(fa)}, {F(fc)}, -{F(fb)})", "fnmadd": f"-fma_f64({F(fa)}, {F(fc)}, {F(fb)})",
            "fnmsub": f"-fma_f64({F(fa)}, {F(fc)}, -{F(fb)})", "fsqrt": f"std::sqrt({F(fb)})",
            "fre": f"1.0 / {F(fb)}", "frsqrte": f"1.0 / std::sqrt({F(fb)})",
            "fsel": f"({F(fa)} >= 0.0) ? {F(fc)} : {F(fb)}",
        }
        if m in fp_a:
            return f"{F(fd)} = {fp_a[m]};" + self.fp_rc(rc_)
        if m in ("fadds", "fsubs", "fmuls", "fdivs", "fmadds", "fmsubs", "fnmadds", "fnmsubs", "fsqrts", "fres",
                 "frsqrtes"):
            base = m[:-1]
            return f"{F(fd)} = (double)(float)({fp_a[base]});" + self.fp_rc(rc_)
        fp_x = {
            "fmr": f"c.f[{fd}].u = c.f[{fb}].u;",
            "fneg": f"c.f[{fd}].u = c.f[{fb}].u ^ 0x8000000000000000ull;",
            "fabs": f"c.f[{fd}].u = c.f[{fb}].u & 0x7FFFFFFFFFFFFFFFull;",
            "fnabs": f"c.f[{fd}].u = c.f[{fb}].u | 0x8000000000000000ull;",
            "frsp": f"{F(fd)} = (double)(float){F(fb)};",
            "fctiwz": f"c.f[{fd}].u = (u64)(u32)ppu_fctiw({F(fb)}, true);",
            "fctiw": f"c.f[{fd}].u = (u64)(u32)ppu_fctiw({F(fb)}, false);",
            "fctidz": f"c.f[{fd}].u = (u64)ppu_fctid({F(fb)}, true);",
            "fctid": f"c.f[{fd}].u = (u64)ppu_fctid({F(fb)}, false);",
            "fcfid": f"{F(fd)} = (double)(s64)c.f[{fb}].u;",
            "mffs": f"c.f[{fd}].u = c.fpscr;",
            "mtfsf": f"c.fpscr = ppu_mtfsf(c.fpscr, (u32)c.f[{fb}].u, 0x{ppc.FM(w):02X});",
            "mtfsb0": f"c.fpscr &= ~(0x80000000u >> {fd});", "mtfsb1": f"c.fpscr |= (0x80000000u >> {fd});",
            "mtfsfi": f"c.fpscr = ppu_mtfsfi(c.fpscr, {CRFD(w)}, {(w >> 12) & 15});",
        }
        if m in fp_x:
            return fp_x[m] + self.fp_rc(rc_)
        if m in ("fcmpu", "fcmpo"):
            return f"set_cr_fcmp(c, {CRFD(w)}, {F(fa)}, {F(fb)});"
        if m == "mcrfs":
            return f"ppu_mcrfs(c, {CRFD(w)}, {CRFS(w)});"

        # ---- VMX
        V = lambda n: f"c.v[{n}]"  # noqa: E731
        vd, va, vb, vc = VD(w), VA(w), VB(w), VC(w)
        if m in ("lvx", "lvxl"):
            return f"vmx::lvx({V(vd)}, {self.ea_x(w)});"
        if m in ("stvx", "stvxl"):
            return f"vmx::stvx({V(vd)}, {self.ea_x(w)});"
        if m in ("lvsl", "lvsr", "lvebx", "lvehx", "lvewx", "stvebx", "stvehx", "stvewx", "lvlx", "lvrx",
                 "stvlx", "stvrx"):
            return f"vmx::{m}({V(vd)}, {self.ea_x(w)});"
        base = m.rstrip(".")
        rec = m.endswith(".")
        if base in VMX_VA_VB:
            if base.startswith("vcmp"):
                return f"vmx::{base}({V(vd)}, {V(va)}, {V(vb)});" + (f" vmx::set_cr6(c, {V(vd)});" if rec else "")
            return f"vmx::{base}({V(vd)}, {V(va)}, {V(vb)});"
        if base in VMX_VB:
            return f"vmx::{base}({V(vd)}, {V(vb)});"
        if base in VMX_VA_VB_VC:
            return f"vmx::{base}({V(vd)}, {V(va)}, {V(vb)}, {V(vc)});"
        if base == "vsldoi":
            return f"vmx::vsldoi({V(vd)}, {V(va)}, {V(vb)}, {VSH(w)});"
        if base in ("vspltw", "vsplth", "vspltb"):
            return f"vmx::{base}({V(vd)}, {V(vb)}, {VUIMM(w)});"
        if base in ("vspltisw", "vspltish", "vspltisb"):
            return f"vmx::{base}({V(vd)}, {VSIMM(w)});"
        if base in ("vcfsx", "vcfux", "vctsxs", "vctuxs"):
            return f"vmx::{base}({V(vd)}, {V(vb)}, {VUIMM(w)});"
        if base == "mfvscr":
            return f"vmx::mfvscr(c, {V(vd)});"
        if base == "mtvscr":
            return f"vmx::mtvscr(c, {V(vb)});"
        return None

    def fp_rc(self, rc_):
        return " ppu_fp_rc(c);" if rc_ else ""

    # ---------------------------------------------------------- jump tables
    def switch_jump(self, a):
        targets = self.rc.jump_tables.get(a)
        if targets is not None:
            cases = []
            for t in sorted(set(targets)):
                if self.in_func(t):
                    self.labels.add(t)
                    if t <= self.cur:
                        self.loop_heads.add(t)
                    cases.append(f"case 0x{t:X}: goto L_{t:X};")
                else:
                    name = self.rc.func_name(t)
                    if name:
                        cases.append(f"case 0x{t:X}: {name}(c); return;")
            return f"switch ((u32)c.ctr) {{ {' '.join(cases)} default: call_indirect(c, (u32)c.ctr); return; }}"
        # indirect tail call (function pointer) or unresolved jump table
        if self.rc.looks_like_tail_call(a):
            return "call_indirect(c, (u32)c.ctr); return;"
        self.rc.report["unresolved bctr"].append(f"{a:#x} in {self.start:#x}")
        self.dispatch_all = True
        cases = " ".join(f"case 0x{t:X}: goto L_{t:X};" for t in range(self.start, self.end, 4))
        return f"switch ((u32)c.ctr) {{ {cases} default: call_indirect(c, (u32)c.ctr); return; }}"


class Recompiler:
    def __init__(self, elf):
        self.elf = elf
        self.report = {"unsupported": collections.Counter(), "unresolved bctr": [], "bad call target": [],
                       "bad jump target": [], "split": 0, "abi check": []}
        funcs, self.stubs = discover(elf)
        self.starts = {s for s, _, _ in funcs}
        self.code_ranges = [(elf.section(i)[0], elf.section(i)[0] + elf.section(i)[2]) for i in CODE_SECTIONS]
        self.jump_tables = {}
        self.find_jump_tables()
        self.split_on_external_branches()
        self.build_bounds()
        # functions with a probe: called with the full sync (a probe may read what the caller left in any register)
        self.probe_funcs = {s for s, e in self.bounds if any(s <= p < e for p in PROBES)}

    # ---------------------------------------------------------- analysis
    def in_code(self, t):
        return any(lo <= t < hi for lo, hi in self.code_ranges)

    def func_name(self, t):
        if t in self.starts:
            return f"sub_{t:08X}"
        if t in self.stubs:
            return f"stub_{t:08X}"
        return None

    def find_jump_tables(self):
        """Resolve GCC-style switch tables preceding each bctr via a tiny constant tracker.

        Pattern: cmplwi crN,rI,max ; bgt ... ; (lis/addi | ld rT,x(r2)) ; slwi rX,rI,2 ; lwzx rO,rT,rX ;
                 add rO,rO,rT ; mtctr rO ; bctr        (entries are s32 offsets from the table base)
        """
        toc = self.elf.toc
        ordered = sorted(self.starts)
        for idx in CODE_SECTIONS:
            addr, off, size = self.elf.section(idx)
            for i in range(0, size, 4):
                a = addr + i
                w = self.elf.u32(a)
                if w != 0x4E800420:                 # bctr
                    continue
                window = [(b, self.elf.u32(b)) for b in range(max(addr, a - 4 * 24), a, 4)]
                regs = {2: toc}
                bound = None
                table = None
                # index register: source of the shift (slwi / sldi) that scales it before the lwzx
                idx_reg = None
                for b, x in window:
                    if ppc.decode(x) in ("rlwinm", "rldicr", "rldic") and SH(x) == 2:
                        idx_reg = RS(x)
                # the bounds check (cmplwi on the index register) sits in the switch header block, possibly far
                # before the bctr; without a known index register take the nearest cmplwi
                nearest = None
                for b in range(a - 4, max(addr, a - 4 * 256), -4):
                    x = self.elf.u32(b)
                    if ppc.decode(x) != "cmpli":
                        continue
                    if nearest is None and b >= a - 4 * 64:
                        nearest = UIMM(x)
                    if idx_reg is not None and RA(x) == idx_reg:
                        bound = UIMM(x)
                        break
                # a cmplwi on another register says nothing about this table (e.g. an index set by li in each
                # path): then the table is read up to the first entry that leaves the function
                trusted = bound is not None
                if bound is None and idx_reg is None:
                    bound, trusted = nearest, nearest is not None
                for b, x in window:
                    mm = ppc.decode(x)
                    if mm in ("addis", "addi"):
                        base = 0 if RA(x) == 0 else regs.get(RA(x))
                        imm = SIMM(x) << 16 if mm == "addis" else SIMM(x)
                        regs[RD(x)] = (base + imm) & 0xFFFFFFFF if base is not None else None
                    elif mm == "ori" and regs.get(RS(x)) is not None:
                        regs[RA(x)] = regs[RS(x)] | UIMM(x)
                    elif mm in ("ld", "lwz") and RA(x) in regs and regs[RA(x)] is not None:
                        ea = (regs[RA(x)] + (DS(x) if mm == "ld" else SIMM(x))) & 0xFFFFFFFF
                        o = self.elf.v2o(ea)
                        regs[RD(x)] = (struct.unpack(">Q", self.elf.data[o:o + 8])[0] & 0xFFFFFFFF if mm == "ld"
                                       else self.elf.u32(ea)) if o is not None else None
                    elif mm == "lwzx":
                        table = [v for v in (regs.get(RB(x)), regs.get(RA(x))) if v is not None] or None
                    elif mm is not None and mm not in ("rlwinm", "rldicr", "rldic", "rldicl", "add", "mtspr",
                                                       "bc", "extsw", "cmpi", "or"):
                        if RD(x) in regs and mm not in ("stw", "std", "stb", "sth", "stfs", "stfd"):
                            regs[RD(x)] = None
                if table is None:
                    continue
                # targets must stay inside the function enclosing the bctr
                k = bisect.bisect_right(ordered, a) - 1
                lo = ordered[k]
                hi = ordered[k + 1] if k + 1 < len(ordered) else a + 0x100000
                limit = bound + 1 if trusted and bound <= 4096 else 4096
                for base in table:
                    targets = []
                    for n in range(limit):
                        o = self.elf.v2o(base + 4 * n)
                        if o is None:
                            break
                        t = (base + struct.unpack(">i", self.elf.data[o:o + 4])[0]) & 0xFFFFFFFF
                        if not (lo <= t < hi) or t & 3:
                            break
                        targets.append(t)
                    if targets and (not trusted or len(targets) == bound + 1):
                        self.jump_tables[a] = targets
                        break

    def looks_like_tail_call(self, a):
        """bctr fed by a function-descriptor load (lwz rX,0(rY) ; lwz r2,4(rY) ; mtctr rX)."""
        for b in range(a - 4, a - 4 * 8, -4):
            x = self.elf.u32(b)
            if ppc.decode(x) in ("lwz", "ld") and RD(x) == 2:
                return True
        return False

    def split_on_external_branches(self):
        """Branches that land in the middle of another function create new function starts."""
        changed = True
        while changed:
            changed = False
            ordered = sorted(self.starts)
            import bisect
            new = set()
            for idx in CODE_SECTIONS:
                addr, off, size = self.elf.section(idx)
                for i in range(0, size, 4):
                    a = addr + i
                    w = self.elf.u32(a)
                    m = ppc.decode(w)
                    if m == "b" and not LK(w):
                        t = (LI(w) if AA(w) else a + LI(w)) & 0xFFFFFFFF
                    elif m == "bc" and not LK(w):
                        t = (BD(w) if AA(w) else a + BD(w)) & 0xFFFFFFFF
                    else:
                        continue
                    if not self.in_code(t) or t in self.starts:
                        continue
                    k = bisect.bisect_right(ordered, a) - 1
                    lo = ordered[k] if k >= 0 else 0
                    hi = ordered[k + 1] if k + 1 < len(ordered) else 1 << 32
                    if not (lo <= t < hi):
                        new.add(t)
            for a, targets in self.jump_tables.items():
                k = bisect.bisect_right(ordered, a) - 1
                lo = ordered[k]
                hi = ordered[k + 1] if k + 1 < len(ordered) else 1 << 32
                new.update(t for t in targets if not (lo <= t < hi) and t not in self.starts)
            if new:
                self.report["split"] += len(new)
                self.starts |= new
                changed = True

    def build_bounds(self):
        ordered = sorted(self.starts)
        self.bounds = []
        for i, a in enumerate(ordered):
            sec_end = next(hi for lo, hi in self.code_ranges if lo <= a < hi)
            end = min(ordered[i + 1] if i + 1 < len(ordered) else sec_end, sec_end)
            self.bounds.append((a, end))

    # ---------------------------------------------------------- output
    def run(self):
        OUT.mkdir(exist_ok=True)
        stale = {p.name for p in OUT.glob("ppu_*.cpp")}
        def write(name, text):   # unchanged files keep their time stamp (no rebuild)
            stale.discard(name)
            p = OUT / name
            if not p.exists() or p.read_text() != text:
                p.write_text(text)
        names = []
        chunk, n = [], 0
        for i, (s, e) in enumerate(self.bounds):
            chunk.append(FuncGen(self, s, e).generate())
            names.append((s, f"sub_{s:08X}"))
            if len(chunk) == CHUNK or i == len(self.bounds) - 1:
                write(f"ppu_{n:03d}.cpp", '#include "ppu_funcs.h"\n\n' + "\n\n".join(chunk) + "\n")
                chunk, n = [], n + 1
        stub_names = []
        for s, imp in sorted(self.stubs.items()):
            stub_names.append((s, f"stub_{s:08X}", imp))

        decls = ['#pragma once', '#include "ppu_runtime.h"', ""]
        decls += [f"PPU_DECL({nm});" for _, nm in names]
        decls += [f"PPU_DECL({nm});" for _, nm, _ in stub_names]
        write("ppu_funcs.h", "\n".join(decls) + "\n")

        # stubs call into the HLE dispatcher by import index
        imp_index = {id(imp): i for i, imp in enumerate(self.elf.imports)}
        stub_src = ['#include "ppu_funcs.h"', ""]
        for s, nm, imp in stub_names:
            # the original stub saves the caller's TOC at 40(r1); callers reload r2 from there
            stub_src.append(f"PPU_FUNC({nm}) {{ st64((u32)c.r[1] + 40, c.r[2]); hle_call(c, {imp_index[id(imp)]}); }}")
        # the runtime calls a few guest functions by name from its hooks (each only from its own image): defined
        # here when this image has no function at that address, so the shared runtime links
        defined = {nm for _, nm in names}
        refs = set()
        import re
        for src in sorted((ROOT / "runtime").glob("*.cpp")):
            refs |= set(re.findall(r"void (sub_[0-9A-F]{8})\(PPUContext", src.read_text(errors="replace")))
        if refs - defined:
            stub_src.append("[[noreturn]] void fatal(const char* fmt, ...);")
        for nm in sorted(refs - defined):
            stub_src.append(f'PPU_FUNC({nm}) {{ fatal("{nm}: a function of the other executable, not in this one"); }}')
        stub_src.append("")
        stub_src.append("const ImportInfo g_imports[] = {")
        for imp in self.elf.imports:
            stub_src.append(f'\t{{ "{imp.library}", "{imp.name}", 0x{imp.nid:08X}u, 0x{imp.stub_slot:X}u }},')
        stub_src.append("};")
        stub_src.append(f"const u32 g_import_count = {len(self.elf.imports)};")
        stub_src.append(f"const bool g_online_image = {'true' if OUT.name == 'generated_online' else 'false'};")
        write("ppu_imports.cpp", "\n".join(stub_src) + "\n")

        table = ['#include "ppu_funcs.h"', "", "const FuncEntry g_func_table[] = {"]
        table += [f"\t{{ 0x{s:X}u, {nm} }}," for s, nm in names]
        table += [f"\t{{ 0x{s:X}u, {nm} }}," for s, nm, _ in stub_names]
        table.append("};")
        table.append(f"const u32 g_func_count = {len(names) + len(stub_names)};")
        write("ppu_table.cpp", "\n".join(table) + "\n")
        for name in stale:
            (OUT / name).unlink()

        rep = [f"functions: {len(self.bounds)} (+{len(stub_names)} import stubs), split starts added: {self.report['split']}",
               f"jump tables resolved: {len(self.jump_tables)}",
               f"unresolved bctr (full dispatch): {len(self.report['unresolved bctr'])}",
               f"bad call targets: {len(self.report['bad call target'])}, bad jump targets: {len(self.report['bad jump target'])}",
               f"unsupported instructions: {dict(self.report['unsupported'])}",
               "", "unresolved bctr sites:"] + self.report["unresolved bctr"][:200]
        if ABI_CHECK:
            rep += ["", f"ABI check: {len(self.report['abi check'])} volatile registers read after a call before a write:"]
            rep += self.report["abi check"]
        (OUT / "recomp_report.txt").write_text("\n".join(rep) + "\n")
        print("\n".join(rep[:5]))
        print(f"wrote {n} chunk files")


if __name__ == "__main__":
    if sys.argv[1:] == ["online"]:
        # ONLINE.BIN, the multiplayer executable the game exitspawns into (built as f1ce_online): another build
        # of the engine, so none of EBOOT's hook, probe or spin-loop addresses apply to it; its own are below
        OUT = ROOT / "generated_online"
        HOOKS = {0x139900: "car_tick_hook", 0xD6218: "wheel_update_hook",   # hle_physics.cpp: 60 fps shake filter
                 0x6C5464: "rain_droplet_hook",   # hle_gfxopts.cpp (EBOOT 0x64F3F0, the same code)
                 0x3BDC0: "localised_text_hook"}   # hle_frontend.cpp (EBOOT 0x3B268, the same code)
        # game loop 0x341e10 -> tick loop 0x1a192c (the main loop 0x1a2674 is not used): ticks per frame (hle_gcm.cpp),
        # shake filter before each tick and after the frame's last one
        PROBES = {0x342214: "online_ticks_probe", 0x1A1974: "shake_tick_probe", 0x1A19AC: "shake_frame_probe",
                  0x1A26E4: "shake_tick_probe", 0x1A271C: "shake_frame_probe",
                  0x3FC1CC: "exposure_probe"}   # hle_exposure.cpp (EBOOT 0x43EBA8)
        SPIN_LOOPS = set()
        Recompiler(ps3elf.load(ROOT / "input" / "ONLINE.elf")).run()
    else:
        Recompiler(ps3elf.load(ROOT / "input" / "EBOOT.elf")).run()
