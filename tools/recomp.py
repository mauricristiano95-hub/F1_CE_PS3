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
HOOKS = {0x5EEF70: "classification_append_hook", 0x109BF4: "pit_fuel_hook",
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
         0x25B6DC: "career_start_hook", 0x25B24C: "career_bin_reconcile_hook", 0x2AC0B4: "career_trial_offer_hook",   # career_start.cpp: new career's offers & roster reconcile
         0x1C90B4: "season_get_max_drivers_hook", 0x1C90BC: "season_set_in_round_hook",
         0x1C90D4: "season_get_max_teams_hook", 0x1C90DC: "season_get_rounds_hook",
         0x1C90E4: "season_is_round_hook", 0x1C91DC: "season_has_driver_hook",
         0x1C9294: "season_driver_in_round_hook", 0x1C946C: "season_set_fl_hook",
         0x1C94A4: "season_reset_hook", 0x1C9668: "season_round_winner_drv_hook",
         0x1C9758: "season_round_drv_at_pos_hook", 0x1C9850: "season_serialize_hook",
         0x1C9E2C: "season_deserialize_hook", 0x1CA408: "season_round_winner_team_hook",
         0x1CA4C8: "season_team_by_rank_hook", 0x1CA528: "season_driver_by_rank_hook",
         0x1CA5E0: "season_team_points_hook", 0x1CA65C: "season_team_rank_hook",
         0x1CA6D0: "season_team_prev_rank_hook", 0x1CA908: "season_set_grid_pos_hook",
         0x1CAAC8: "season_get_grid_pos_hook", 0x1CAB74: "season_get_race_pos_hook",
         0x1CAC20: "season_round_drv_pts_hook", 0x1CB088: "season_round_team_pts_hook",
         0x1CB9D8: "season_round_team_by_rank_hook", 0x1CC14C: "season_init_hook",
         0x1CC4D8: "season_record_result_hook", 0x1CC818: "season_driver_points_hook",
         0x1CC8C0: "season_driver_rank_hook", 0x1CC968: "season_driver_prev_rank_hook",
         0x1CD250: "season_finish_round_hook", 0x1CD2A4: "season_start_round_hook",   # season_stats.cpp: 20/24-car standings
         0x3574C0: "controller_update_hook",   # hle_rumble.cpp
         0x36F0E8: "playercam_update_hook", 0x36F79C: "playercam_setcam_hook",   # hle_camera.cpp
         0x36DEFC: "camshake_hook", 0x36C764: "camshake2_hook", 0x36DA0C: "camshake3_hook", 0x36DC3C: "camshake3_hook",
         0x5C8260: "audio_src_hook",   # hle_misc.cpp: 3D update of a sound source (distance, pan, Doppler)
         0x4C6280: "engine_snd_hook",   # hle_misc.cpp: a car's engine sound (grain engine inputs and update)
         0x5A9120: "lua_os_exit_hook", 0x5A566C: "lua_print_hook",
         0x58DE18: "lua_rawrunprotected_hook", 0x58DDA4: "lua_throw_hook",
         0x5A8EF0: "lua_os_getenv_hook", 0x585A54: "lua_pool_hook",   # hle_frontend.cpp
         0x551FC4: "job_queue_hook", 0x54FEF0: "job_pool_hook", 0x54FF0C: "pool_reset_hook",   # hle_geom.cpp: the frame job buffers get more room
         0x4F6128: "geom_ring_alloc_hook",   # hle_geom.cpp: the geometry jobs' output ring (its allocation only)
         0x438E10: "dl_setup_hook", 0x438790: "dl_data_end_hook",   # hle_geom.cpp: the recorded draws' buffers
         0x1BFC14: "points_hook",   # mods.cpp: championship points for a finishing position (season pack)
         0x1D241C: "standings_sort_hook",   # mods.cpp (22-car totals >255; 20/24-car delegated via season_stats.cpp)
         0x52D504: "gfx_pool_setup_hook", 0x4EEADC: "gfx_main_alloc_hook",   # hle_gfxmem.cpp: graphics memory
         0x4EEC20: "gfx_local_alloc_hook",
         0x2CED34: "photo_view_hook",   # hle_photo.cpp: the view of the frame (camera matrix, field of view)
         0x154624: "replay_tv_world_hook",   # hle_replay.cpp: TV/replay world capture + keep camera on pitting car
         0x1E1784: "race_settings_set_hook", 0x1E17F8: "race_settings_get_drv_hook",   # extra_cars.cpp
         0x1E181C: "race_settings_get_team_hook", 0x4C5E60: "engine_sound_idx_hook"}
# debug probes: runtime code called with the context before the instruction at that address
PROBES = {0x37BAAC: "classification_rows_probe", 0x37BDC0: "classification_release_probe",
          0x37CA1C: "classification_pages_probe",
          0x1187EC: "probe_1187ec", 0x11B05C: "probe_11b05c",   # hle_physics.cpp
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
          0x236D24: "garage_set_teams_probe",     # extra_cars.cpp: expand 3D Garage team list for 10/12-team grids
          0x1E1B54: "find_team_fallback_probe",   # extra_cars.cpp: fallback to TEAMS[0] when a deleted team is looked up
          0x1E1BC4: "find_driver_fallback_probe", # extra_cars.cpp: fallback to TEAMS[0].driver1 when a deleted driver is looked up
          0x1E1A9C: "find_driver_fallback_probe",
          0x1FF65C: "playerteam_get_probe",       # extra_cars.cpp: remap deleted/stale regional default playerteam
          0x1FF6B4: "playerteam_set_probe",
          0x1FF778: "playerdriver_get_probe",     # extra_cars.cpp: remap deleted/stale regional default playerdriver
          0x1FF7D0: "playerdriver_set_probe",
          0x24A160: "sim_race_entrylist_probe",   # extra_cars.cpp: full 26-entry Session+0x530 copy for Career sim GP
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
          0x48AA68: "geom_ring_map_probe", 0x48AE0C: "geom_ring_reset_probe",   # the job output ring's size
          0x1E1D18: "race_settings_clear_probe", 0x1E2000: "race_settings_clear_probe",   # extra_cars.cpp
          0x1E1934: "race_settings_find_probe",
          0x1F956C: "num_teams_probe",
          0xCD5F4: "pit_slot_cmp_cd5f0_probe", 0xCD620: "pit_slot_cmp_cd5f0_probe",
          0xCCBDC: "pit_slot_max_cc8cc_probe", 0xCCF24: "pit_slot_max_cc8cc_probe",
          0x1D6F3C: "track_tbf_alias_probe",
          0x1C15DC: "session_sort_tmp_begin_probe",   # extra_cars.cpp: sub_001C15B0 tmp[26] buffer
          0x1C1918: "session_sort_tmp_end_probe",
          0x16C274: "phys_16c168_flags_probe",        # extra_cars.cpp: sub_0016C168 / sub_0016EBAC stack redirects
          0x16C2AC: "phys_16c168_r14_probe",
          0x16C62C: "phys_16c168_r27_probe",
          0x16EC68: "phys_16ebac_r9_probe",
          0x16EC7C: "phys_16ebac_r16_probe",
          0x1351A0: "reloc_100db674_probe"}
# Exact-PC 16-bit signed immediate overrides for Phase 1 24-car / 12-team tail-relocations (extra_cars.cpp).
# Applies to addi/li (op 14), cmpwi (op 11), and non-indexed integer loads/stores ONLY at verified PCs.
# Offline TV classification: twelve native 0x818-byte widgets per page.
# The footer, containing object and final flag move by one widget stride.
CLASSIFICATION_LAYOUT = {
    # Weekend lap ranking reads the time field at results +20.
    0x5FEC48: 7604,
    0x5FF37C: 7604,
    # Seventh knockout widget. Shift the following label and session fields.
    0x3694E8: 13320,
    0x36950C: 13320,
    0x376100: 12440,
    0x3762E0: 12440,
    0x3764D8: 13296,
    0x376570: 13308,
    0x376574: 13312,
    0x37663C: 13300,
    0x376654: 13304,
    0x3766D0: 13300,
    0x376768: 13308,
    0x37683C: 13308,
    0x376858: 13308,
    0x376894: 13296,
    0x376898: 13300,
    0x3768A4: 13304,
    0x37691C: 12440,
    0x37692C: 13312,
    0x376930: 13300,
    0x376AF0: 13308,
    0x376AF4: 13312,
    0x376B80: 13308,
    0x376B84: 13312,
    0x376C30: 12440,
    0x376C7C: 8568,
    0x376C8C: 7344,
    0x376FB8: 12440,
    0x377004: 8568,
    0x377014: 7344,
    0x377334: 12440,
    0x377380: 8568,
    0x377390: 7344,
    0x377824: 12440,
    0x3779F0: 12440,
    0x377A70: 8568,
    0x377A80: 7344,
    0x37809C: 8568,
    0x3780AC: 7344,
    0x378200: 12440,
    0x3783E0: 12440,
    0x3785E0: 13296,
    0x378648: 13296,
    0x378654: 13308,
    0x37871C: 13300,
    0x378734: 13304,
    0x3787B0: 13300,
    0x378848: 13308,
    0x378914: 13308,
    0x378930: 13308,
    0x37896C: 13296,
    0x378970: 13300,
    0x37897C: 13304,
    0x3789F4: 12440,
    0x378A04: 13300,
    0x378B74: 13296,
    0x378B88: 13308,
    0x378B8C: 13312,
    0x378BF8: 12440,
    0x378C44: 8568,
    0x378C54: 7344,
    0x378F80: 12440,
    0x378FCC: 8568,
    0x378FDC: 7344,
    0x3792FC: 12440,
    0x379348: 8568,
    0x379358: 7344,
    0x3797EC: 12440,
    0x3799B8: 12440,
    0x379A38: 8568,
    0x379A48: 7344,
    0x379B7C: 8568,
    0x379B8C: 7344,
    # Construct and destroy all seven knockout rows (AddChild loops are in WEEKEND_GRID).
    0x376C94: 7,
    0x37701C: 7,
    0x377398: 7,
    0x3776BC: 7,
    0x377888: 7,
    0x377A88: 7,
    0x3780B4: 7,
    0x378C5C: 7,
    0x378FE4: 7,
    0x379360: 7,
    0x379684: 7,
    0x379850: 7,
    0x379A50: 7,
    0x379B94: 7,
    # TV starting grid: two additional 2072-byte entries before the trailing controls.
    0x3696A4: 60928,
    0x3696E8: 60064,
    0x369708: 60920,
    0x36B3FC: 60064,
    0x36B464: 60064,
    0x36B904: 60064,
    0x36B998: 60920,
    0x36B9B4: 60064,
    0x38591C: 56808,
    0x385AAC: 52052,
    0x385C40: 55008,
    0x385C50: 56808,
    0x385C60: 57968,
    0x385C64: 51784,
    0x385C88: 53512,
    0x385C8C: 55008,
    0x385CA0: 52320,
    0x385CC0: 56808,
    0x385CCC: 57968,
    0x385D10: 52052,
    0x385D14: 53512,
    0x385D38: 52320,
    0x385D44: 51784,
    0x385E40: 52320,
    0x386148: 50928,
    0x3861D4: 55008,
    0x386214: 51784,
    0x38625C: 57968,
    0x386490: 52052,
    0x386508: 51784,
    0x386554: 53512,
    0x386650: 51784,
    0x386688: 53512,
    0x3866D4: 55008,
    0x386720: 57968,
    0x3867B4: 52052,
    0x38692C: 50928,
    0x386C20: 53512,
    0x386CD8: 55008,
    0x386D98: 60040,
    0x3875F0: 51784,
    0x387600: 52052,
    0x387610: 52320,
    0x387620: 53512,
    0x387630: 55008,
    0x387640: 56808,
    0x387644: 57968,
    0x387688: 60040,
    0x387BCC: 60040,
    0x387BE8: 57968,
    0x387BF8: 56808,
    0x387CC0: 55008,
    0x387CD0: 53512,
    0x387DAC: 52320,
    0x387E70: 52052,
    0x387E8C: 51784,
    0x387EA8: 50928,
    0x387ED8: 49728,
    0x387EE8: 47656,
    0x388158: 55008,
    0x3881D0: 52052,
    0x388200: 52320,
    0x388258: 60040,
    0x388274: 57968,
    0x388284: 56808,
    0x38834C: 55008,
    0x38835C: 53512,
    0x388438: 52320,
    0x3884FC: 52052,
    0x388518: 51784,
    0x388534: 50928,
    0x388564: 49728,
    0x388574: 47656,
    0x3887D8: 55008,
    0x388850: 52052,
    0x388880: 52320,
    0x3888D8: 60040,
    0x3888F4: 57968,
    0x388904: 56808,
    0x3889CC: 55008,
    0x3889DC: 53512,
    0x388AB8: 52320,
    0x388B7C: 52052,
    0x388B98: 51784,
    0x388BB4: 50928,
    0x388BE4: 49728,
    0x388BF4: 47656,
    0x388E58: 55008,
    0x388ED0: 52052,
    0x388F00: 52320,
    0x389160: 50928,
    0x38917C: 51784,
    0x38918C: 52052,
    0x38919C: 52320,
    0x3891AC: 53512,
    0x3891BC: 55008,
    0x3891CC: 56808,
    0x3891DC: 57968,
    0x3891E0: 60040,
    0x389298: 60040,
    0x389510: 50928,
    0x38952C: 51784,
    0x38953C: 52052,
    0x38954C: 52320,
    0x38955C: 53512,
    0x38956C: 55008,
    0x38957C: 56808,
    0x38958C: 57968,
    0x389590: 60040,
    0x389648: 60040,
    0x389A70: 49728,
    0x389A80: 47656,
    0x389BC4: 49728,
    0x389BD4: 47656,
    # Grid widget construction and destruction (AddChild loops are in WEEKEND_GRID).
    0x387EF0: 24,
    0x38857C: 24,
    0x388BFC: 24,
    0x388F54: 24,
    0x389304: 24,
    0x389A88: 24,
    0x389BDC: 24,
    0x369484: 0x6A68,
    0x3694C0: 0x6708, 0x36B81C: 0x6708, 0x36B880: 0x6708,
    0x36BE18: 0x6708, 0x36BF30: 0x6708,
    0x3694E0: 0x6A60, 0x36BF18: 0x6A60,
    0x37C4EC: 0x65C8, 0x37C9E0: 0x65C8, 0x37CF68: 0x65C8,
    0x37D2C8: 0x65C8, 0x37D520: 0x65C8, 0x37D76C: 0x65C8, 0x37D9B8: 0x65C8,
    # Page start, visible row count, render loops and constructors.
    0x37BA74: 12, 0x37BAA4: 12, 0x37BD74: 12, 0x37C04C: 12,
    0x37CE90: 12, 0x37CF60: 12, 0x37D1F0: 12, 0x37D2C0: 12,
    # Destructors walk the widget array backwards.
    0x37D594: 12, 0x37D7E0: 12, 0x37DA2C: 12,
    0x37D57C: 0x6120, 0x37D7C8: 0x6120, 0x37DA14: 0x6120,
    0x37D58C: 0x5908, 0x37D7D8: 0x5908, 0x37DA24: 0x5908,
    # Last page index = ((count - 1) * 0xAAAAAAAB) >> 35.
    0x37CA04: 0xAAAA, 0x37CA0C: 0xAAAB,
}

# Weekend field size and knockout rules: pc -> (20-car value, 24-car value); stock ELF is 22-car.
WEEKEND_GRID = {
    0x600664: (20, 24), 0x60068C: (15, 17), 0x6007AC: (20, 24), 0x600848: (19, 23),
    0x60BB84: (19, 23), 0x60BBE0: (20, 24), 0x60BCF8: (19, 23),
    0x5FEC64: (20, 24), 0x5FECCC: (20, 24), 0x5FF3B0: (20, 24), 0x5FF3E4: (20, 24), 0x5FF400: (20, 24),
    # Qualifying classification pages: 20-car 10+10 (P1-10, P11-20); 22-car 10+12; 24-car 12+12.
    0x375274: (9, 11), 0x37540C: (9, 11), 0x374F00: (19, 23), 0x374F08: (10, 12),
    # Eliminated drivers, zero based, plus Q1/Q2 knockout AddChild loops (5 / 6 / 7 rows).
    0x376AE8: (15, 17), 0x376AEC: (19, 23), 0x376B7C: (14, 16), 0x376888: (5, 7), 0x378960: (5, 7), 0x378B84: (14, 16),
    0x3AD21C: (15, 17), 0x3B0CC4: (15, 17),
    0x3777F4: (5, 7), 0x3779C0: (5, 7), 0x3797BC: (5, 7), 0x379988: (5, 7),
    # TV grid visibility, animation, and AddChild loops (20 / 22 / 24 cars).
    0x385AF4: (20, 24), 0x386BA8: (19, 23), 0x386C14: (19, 23), 0x3879AC: (20, 24),
    0x389098: (20, 24), 0x389448: (20, 24),
    # World Championship CSeasonStats init (sub_00247A04): drivers & teams loops (20/10, 22/11, 24/12).
    0x247A58: (20, 24), 0x247A60: (0x50, 0x60), 0x247AC8: (20, 24), 0x247B94: (20, 24),
    0x247BCC: (10, 12), 0x247C98: (10, 12),
    # Career initial CSeasonStats setup (sub_002558B8): drivers+player & teams loops.
    0x255940: (21, 25), 0x255948: (0x54, 0x64), 0x2559B0: (20, 24), 0x255A84: (20, 24),
    0x255AFC: (10, 12), 0x255BC8: (10, 12),
    # Career end-of-season CSeasonStats rollover (sub_00255DD4): 1-based rank loops (1..N+1 drivers, 1..T teams).
    0x255DF4: (21, 25), 0x255DFC: (0x54, 0x64), 0x255E78: (22, 26), 0x255F48: (22, 26),
    0x255FAC: (11, 13), 0x256120: (11, 13),
    # Career GP / RaceWeekend entry-list builders (sub_0025CDE0, sub_002AFE20): participant counts & team/driver loops.
    0x25CF40: (20, 24), 0x25CF80: (19, 23), 0x25D240: (10, 12), 0x25D2B8: (20, 24), 0x25D388: (10, 12),
    0x2AFF88: (20, 24), 0x2AFFC0: (19, 23), 0x2B02D0: (10, 12), 0x2B0348: (20, 24), 0x2B0404: (10, 12),
    # Career standings/news driver count (sub_00277310) & Career driver market finish-position clamps (0x2A45D0..0x2A5008).
    0x277370: (21, 25), 0x2778E0: (20, 24),
    0x2A4600: (20, 24), 0x2A460C: (20, 24), 0x2A46BC: (20, 24), 0x2A4768: (20, 24),
    0x2A4CCC: (20, 24), 0x2A4E54: (20, 24), 0x2A4EE0: (20, 24),
    0x2A4F40: (21, 25), 0x2A4FA0: (21, 25), 0x2A5008: (21, 25),
}

IMM_OVERRIDES = {
    # Weekend results: put 24 x 28 bytes plus count after the session state. Keep save I/O sizes unchanged.
    0x2475D4: 0x2050,
    0x24767C: 0x2050,
    0x2476AC: 0x2050,
    0x24773C: 0x2050,
    # Career GP entry-list vector reserve capacity (sub_0025CDE0, sub_002AFE20): 22*24 (0x210) -> 26*24 (0x270).
    0x25D6D8: 0x270, 0x25D798: 0x270, 0x2B0908: 0x270, 0x2B09C8: 0x270,
    0x5FD548: 0x1DA0,
    0x5FE954: 0x1DA0,
    0x5FEF98: 0x1DA0,
    0x60074C: 0x1DA0,
    0x602C08: 0x1DA0,
    0x602C68: 0x1DA8,
    0x603998: 0x1DA8,
    0x603BDC: 0x1DA0,
    0x60509C: 0x1DA0,
    0x6051B8: 0x1DA0,
    0x6092A8: 0x1DA0,
    0x6093B8: 0x1DA0,
    0x6094B0: 0x1DA0,
    0x6095C0: 0x1DA0,
    0x609864: 0x1DA0,
    0x609CC4: 0x1DA0,
    0x60B888: 0x1DA0,
    0x60B8D4: 0x1DA8,
    0x60BE18: 0x1DA0,
    0x60C6D8: 0x1DA0,
    0x60C968: 0x1DA0,
    0x60C990: 0x1DA0,
    0x60C994: 0x1DA8,
    0x60DE48: 0x1DA0,
    0x60E0F0: 0x1DA0,
    0x60E3B8: 0x1DA0,
    0x60E6C4: 0x1DA0,
    0x60EAF4: 0x1DA0,
    0x60EF3C: 0x1DA0,
    0x60DEA0: 0x17,
    0x60E148: 0x17,
    0x60EB50: 0x17,
    0x60EF98: 0x17,
    0x60DF00: 0x2A4,
    0x60E1A8: 0x2A4,
    0x60EBAC: 0x2A4,
    0x60EFF4: 0x2A4,
    # Position text caches its last value. 23 is a real position on expanded grids.
    0x3AE220: 27, 0x3AE29C: 27,
    # Pit crew texture pairs at +0xCAD0. The next vector starts at +0xCB30,
    # leaving room for 12 x 8 bytes. Clear and release all twelve pairs.
    0x317784: 11, 0x3179B8: 11,
    0x3171A0: 96, 0x317378: 96, 0x317550: 96,
    0x3171B0: 12, 0x317388: 12, 0x317560: 12,
    # PitCrewManager: bump alloc 0xCB50 -> 0xCF60 (sub_003473D8), relocate pit_matrix[11] from
    # +0xC810 (-0x37F0) to +0xCC00 (-0x3400, 64-byte aligned, fits 13 x 64 B -> 0xCC00..0xCF3F),
    # and init 12 identity matrices in ctors (sub_003176E0 / sub_00317914).
    0x3473F8: 0xCF60,
    0x316244: -0x3400, 0x316404: -0x3400, 0x3169B4: -0x3400,
    0x3177D4: -0x3400, 0x317A08: -0x3400, 0x317C54: -0x3400,
    0x317800: 0x0C, 0x317A34: 0x0C,
    # Finish sequence: the 22 x 48-byte records at +0x10 end at the
    # selection vector (+0x430). Keep the vector and flags in place.
    # Both factories reserve +0x470..+0x94f for 26 records.
    0x36A624: 0x950, 0x36ABA8: 0x950,
    0x3B7848: 0x470, 0x3B79D4: 0x470,
    0x3B7864: 25, 0x3B79F0: 25,  # inclusive constructor countdown
    0x3B5EB0: 0x470, 0x3B64E4: 0x470, 0x3B6990: 0x470,
    0x3B6E98: 0x470, 0x3B6FE4: 0x470, 0x3B70BC: 0x470,
    0x3B7788: 0x470,
    # Expanded commentary rule object: keep the speech channel at +0x194
    # and move the three per-car arrays into new storage for 26 entries each.
    0x6536C0: 0x320, 0x6539F4: 0x320,
    0x6607EC: 0x1C0, 0x660A70: 0x1C0, 0x661C48: 0x1C0,
    0x661CEC: 0x1C0, 0x661F44: 0x1C0, 0x662170: 0x1C0,
    0x6607E8: 0x230, 0x660AAC: 0x230, 0x661C9C: 0x230,
    0x661CF8: 0x230, 0x661F40: 0x230, 0x66216C: 0x230,
    0x6607F0: 0x2A0, 0x661F48: 0x2A0, 0x662174: 0x2A0,
    # TrackLogic allocation (sub_00141678): 0x1C50 -> 0x1E00 (+432 B tail for controller_type[26] & teams[13])
    0x141BE0: 0x1E00,
    # TrackLogic controller_type[22] (+0x1A5C) -> tail (+0x1C50, 26 x 4 B = 0x68 -> 0x1C50..0x1CB7)
    0x0C4A28: 0x1C50, 0x0C4B14: 0x1C50, 0x0C4BDC: 0x1C50, 0x0C4D24: 0x1C50,
    0x0E0C5C: 0x1C50, 0x0E2074: 0x1C50, 0x0FAF3C: 0x1C50, 0x0FB12C: 0x1C50,
    0x0FE740: 0x1C50, 0x0FEABC: 0x1C50, 0x0FFA60: 0x1C50, 0x0FFD24: 0x1C50,
    0x1087D4: 0x1C50, 0x10D4C4: 0x1C50, 0x10E90C: 0x1C50, 0x10ECAC: 0x1C50,
    0x1126F8: 0x1C50, 0x11292C: 0x1C50, 0x112A38: 0x1C50, 0x112B34: 0x1C50,
    0x112CC4: 0x1C50, 0x1152B8: 0x1C50, 0x11F7E8: 0x1C50, 0x12017C: 0x1C50,
    0x120208: 0x1C50, 0x120B80: 0x1C50, 0x122994: 0x1C50, 0x122E3C: 0x1C50,
    0x1230F4: 0x1C50, 0x123494: 0x1C50, 0x12397C: 0x1C50, 0x125A3C: 0x1C50,
    0x125D6C: 0x1C50, 0x129B54: 0x1C50, 0x129DA0: 0x1C50, 0x12A2F8: 0x1C50,
    0x12ACF4: 0x1C50, 0x12AF40: 0x1C50, 0x12B498: 0x1C50, 0x12D8B4: 0x1C50,
    0x12DD6C: 0x1C50, 0x12E250: 0x1C50, 0x130C2C: 0x1C50, 0x134880: 0x1C50,
    0x135384: 0x1C50, 0x136094: 0x1C50, 0x13715C: 0x1C50, 0x137910: 0x1C50,
    0x145ADC: 0x1C50, 0x145E5C: 0x1C50, 0x1470E0: 0x1C50, 0x147E58: 0x1C50,
    0x153A00: 0x1C50, 0x153B84: 0x1C50, 0x368EC0: 0x1C50, 0x4C699C: 0x1C50,
    # TrackLogic teams[11] (+0x1AC8) -> tail (+0x1CC0, 13 x 12 B = 0x9C -> 0x1CC0..0x1D5B)
    0x0C11B4: 0x1CC0, 0x0C1764: 0x1CC0, 0x0C524C: 0x1CC0, 0x0C54F8: 0x1CC0,
    0x0C630C: 0x1CC0, 0x0C6EB8: 0x1CC0, 0x0C7A64: 0x1CC0, 0x0C8940: 0x1CC0,
    0x0C9730: 0x1CC0, 0x0CB238: 0x1CC0, 0x0CCB88: 0x1CC0, 0x0CCEDC: 0x1CC0,
    0x0CD438: 0x1CC0,
    # TrackLogic sorted_car_ids header (+0x44 count) -> tail (+0x1D5C, paired with ids[26] at +0x1D60..+0x1DC7)
    0x0C87B4: 0x1D5C, 0x0C95A4: 0x1D5C, 0x0CCCEC: 0x1D5C, 0x0CD03C: 0x1D5C,
    0x137E88: 0x1D5C, 0x1386A8: 0x1D5C,
    # TrackLogic sorted_car_ids[22] (+0x48) -> tail (+0x1D60, 26 x 4 B = 0x68 -> 0x1D60..0x1DC7)
    0x0D1238: 0x1D60, 0x138724: 0x1D60, 0x139080: 0x1D60,
    # TrackLogic teams ctors/dtors (11 -> 12) and team-table loop bounds (11 -> 12)
    0x0C632C: 0x0C, 0x0C6ED8: 0x0C, 0x0C7A84: 0x0C,   # dtors sub_000C5DEC/C6998/C7544
    0x0C88AC: 0x0C, 0x0C969C: 0x0C,                     # ctors sub_000C8650/C9440
    0x0C1204: 0x0C,                                     # sub_000C11B4
    0x0C17A8: 0x0C, 0x0C17FC: 0x0C,                     # sub_000C175C
    0x0C529C: 0x0C, 0x0C536C: 0x0C, 0x0C5404: 0x0C, 0x0C5428: 0x0C,  # sub_000C51E8
    0x0C5560: 0x0C, 0x0C563C: 0x0C,                     # sub_000C5434
    0x0CB680: 0x0C, 0x0CB850: 0x0C,                     # sub_000CB0E4
    # HUD Manager (sub_003692C4): 0x5BA8 -> 0xB440 (tail holds 24 x 944 B = 0x5880 starting at hud+0x5BB0, r28+0x5828)
    0x369B2C: 0xB440, 0x369BC0: 0xB440,
    # HUD Manager 22 x 944 B array (+0x118 -> +0x5828, 22 -> 24, 0x15 -> 0x17, 0x5120 -> 0x5880, 0x4D70 -> 0x54D0)
    0x3BAA10: 0x5828,
    0x3BB6BC: 0x5828, 0x3BB6CC: 0x18, 0x3BB718: 0x5828,
    0x3BC7C0: 0x17, 0x3BC820: 0x5828, 0x3BC8C8: 0x5828, 0x3BC92C: 0x18,
    0x3BCAB0: 0x17, 0x3BCB10: 0x5828, 0x3BCBB8: 0x5828, 0x3BCC1C: 0x18,
    0x3BCE14: 0x5828, 0x3BCE9C: 0x5828, 0x3BCEAC: 0x5880, 0x3BCEBC: 0x54D0, 0x3BCEC4: 0x18, 0x3BCF9C: 0x5828,
    0x3BD198: 0x5828, 0x3BD220: 0x5828, 0x3BD230: 0x5880, 0x3BD240: 0x54D0, 0x3BD248: 0x18, 0x3BD320: 0x5828,
    0x3BD51C: 0x5828, 0x3BD5A4: 0x5828, 0x3BD5B4: 0x5880, 0x3BD5C4: 0x54D0, 0x3BD5CC: 0x18, 0x3BD6A4: 0x5828,
    0x3BD824: 0x5828, 0x3BD84C: 0x5880, 0x3BD85C: 0x54D0, 0x3BD864: 0x18,
    0x3BD974: 0x5828, 0x3BD99C: 0x5880, 0x3BD9AC: 0x54D0, 0x3BD9B4: 0x18,
    # TrackTbf alloc (sub_00141678): 0x18E0 -> 0x1D00 (tail holds pitstop[13], ingarage[26], pitbox[13], garage_spline_idx[26], car_grid_field[26])
    0x141B18: 0x1D00, 0x142128: 0x1D00,
    # TrackTbf pitstop[13] (+0x14 -> +0x18E0, 13 x 4 B = 52 B)
    0x0E712C: 0x18E0, 0x0E7A24: 0x18E0, 0x316104: 0x18E0,
    # TrackTbf ingarage[26] (+0x40 -> +0x1920, 26 x 4 B = 104 B)
    0x0E7130: 0x1920, 0x0E7A28: 0x1920,
    # TrackTbf pitbox[13] (+0x15E0 -> +0x19A0, 13 x 48 B = 0x270, 32-byte aligned for vmx::lvx)
    0x0DD76C: 0x19A0, 0x0EC31C: 0x19A0, 0x0EE5B0: 0x19A0, 0x0EF7CC: 0x19A0,
    0x0EFD70: 0x19A0, 0x0EFEEC: 0x19A0, 0x0F02E4: 0x19A0, 0x0F03F4: 0x19A0,
    0x0F06A4: 0x19A0, 0x0F1548: 0x19A0, 0x0F1834: 0x19A0, 0x15104C: 0x19A0,
    0x1510A0: 0x19A0, 0x151AB0: 0x19A0, 0x151B38: 0x19A0, 0x151C58: 0x19A0,
    0x151D40: 0x19A0, 0x152020: 0x19A0, 0x1524F4: 0x19A0, 0x3161F4: 0x19A0,
    # TrackTbf garage_spline_idx[26] (+0x17F0 -> +0x1C10, 26 x 2 B = 52 B)
    0x150988: 0x1C10, 0x151F78: 0x1C10,
    # TrackTbf car_grid_field[26] (+0x181C -> +0x1C50, 26 x 4 B = 104 B)
    0x124D98: 0x1C50,
    # Session (0x101108A4) allocation (sub_001C4368): 0x524 -> 0xA60 (tail holds listA[26] @ +0x530, listB[26] @ +0x7B0)
    0x1C43FC: 0xA60,
    # Session + 0xE0 (listA base) -> +0x530 (addi + lwz)
    0x0C8B28: 0x530, 0x0C9918: 0x530, 0x1C0C88: 0x530, 0x1C0D54: 0x530,
    0x1C2460: 0x530, 0x1C41B4: 0x530, 0x1C4498: 0x530, 0x24A154: 0x530,
    0x1416C0: 0x530, 0x1C2530: 0x530, 0x1C3194: 0x530, 0x1C384C: 0x530,
    0x1C401C: 0x530, 0x1C47F0: 0x530, 0x2476FC: 0x530, 0x3539FC: 0x530,
    0x61EC6C: 0x530, 0x61FC50: 0x530, 0x6210D4: 0x530, 0x6215DC: 0x530,
    0x6218C8: 0x530,
    # Session + 0xE4 (listA.entries) -> +0x534 (addi)
    0x0C054C: 0x534, 0x0CD520: 0x534, 0x0CD59C: 0x534, 0x0D3CA8: 0x534,
    0x1C1158: 0x534, 0x1C1300: 0x534, 0x1C1368: 0x534, 0x1C15C0: 0x534,
    0x1C2558: 0x534, 0x1C2650: 0x534, 0x1C26B0: 0x534, 0x1C30E4: 0x534,
    0x1C3714: 0x534, 0x1C3EF8: 0x534, 0x1C43D0: 0x534, 0x1C46FC: 0x534,
    0x200528: 0x534, 0x200554: 0x534, 0x2007E8: 0x534, 0x200810: 0x534,
    0x2115B0: 0x534, 0x211660: 0x534, 0x247F74: 0x534, 0x2480AC: 0x534,
    0x248130: 0x534, 0x248274: 0x534, 0x2EB9C8: 0x534, 0x2EBDB8: 0x534,
    0x317B84: 0x534, 0x3483C4: 0x534, 0x351EE0: 0x534, 0x3535E4: 0x534,
    0x365168: 0x534, 0x36FE58: 0x534, 0x370510: 0x534, 0x37CAE8: 0x534,
    0x37EF68: 0x534, 0x5ECE6C: 0x534, 0x6031CC: 0x534, 0x60D3FC: 0x534,
    0x6185B0: 0x534, 0x6189E0: 0x534, 0x61EC20: 0x534, 0x61FC0C: 0x534,
    0x61FCF4: 0x534, 0x62090C: 0x534, 0x6210A8: 0x534, 0x62156C: 0x534,
    0x6216A8: 0x534,
    # Session + 0x2F4 (listA.count direct) -> +0x7A4 (lwz/stw)
    0x1C0BE8: 0x7A4, 0x1C0BF8: 0x7A4, 0x1C0C04: 0x7A4, 0x1C0C14: 0x7A4,
    0x1C4304: 0x7A4, 0x1C45E8: 0x7A4,
    # Session + 0x2F8 (listB base) -> +0x7B0 (addi)
    0x1C23F8: 0x7B0, 0x1C4288: 0x7B0, 0x1C456C: 0x7B0, 0x3BA994: 0x7B0,
    0x3BAE3C: 0x7B0, 0x3BB530: 0x7B0, 0x3BB9A8: 0x7B0, 0x3BBA78: 0x7B0,
    0x3BBD68: 0x7B0, 0x3BC170: 0x7B0, 0x3DA29C: 0x7B0,
    # Session + 0x2FC (listB.entries) -> +0x7B4 (addi)
    0x1C1050: 0x7B4, 0x1C117C: 0x7B4, 0x1C12C4: 0x7B4, 0x1C132C: 0x7B4,
    0x1C184C: 0x7B4, 0x1C2568: 0x7B4, 0x1C2654: 0x7B4, 0x1C26B8: 0x7B4,
    0x1C4398: 0x7B4, 0x3BA9F4: 0x7B4, 0x3BAE40: 0x7B4, 0x3BB5B8: 0x7B4,
    0x3BB6F8: 0x7B4, 0x3BB9BC: 0x7B4, 0x5ED378: 0x7B4, 0x616FCC: 0x7B4,
    # Session + 0x50C (listB.count direct) -> +0xA24 (lwz/stw)
    0x1C0BEC: 0xA24, 0x1C0BFC: 0xA24, 0x1C0C08: 0xA24, 0x1C0C18: 0xA24,
    0x1C4300: 0xA24, 0x1C45E4: 0xA24,
    # EntryList.entries + 528 (count) -> +624 (lwz/stw + sub_1C15B0 tmp end ptr)
    0x0C0554: 624, 0x0CD528: 624, 0x0CD5A8: 624, 0x0D3CB0: 624,
    0x1C1174: 624, 0x1C1190: 624, 0x1C1618: 624, 0x1C28B8: 624, 0x1C28D0: 624,
    0x200538: 624, 0x20055C: 624, 0x2006A4: 624, 0x2007F8: 624, 0x200818: 624,
    0x200998: 624, 0x2115B8: 624, 0x211668: 624, 0x2EB9D8: 624, 0x2EBDC0: 624,
    0x317B8C: 624, 0x3483F0: 624, 0x351F10: 624, 0x352070: 624, 0x353618: 624,
    0x36517C: 624, 0x36FE68: 624, 0x370520: 624, 0x37CAF0: 624, 0x37EF70: 624,
    0x5ECE74: 624, 0x6031D4: 624, 0x60D404: 624, 0x6185B8: 624, 0x6189E8: 624,
    0x620914: 624,
    0x1C11F0: 624, 0x1C1204: 624, 0x1C292C: 624, 0x1C2940: 624,
    0x3BAF04: 624, 0x3BAFBC: 624, 0x3BB074: 624, 0x3BB12C: 624, 0x3BB1E4: 624,
    0x3BB29C: 624, 0x3BB354: 624, 0x3BB40C: 624, 0x5ED3A4: 624, 0x5ED798: 624,
    0x5ED884: 624, 0x616FF8: 624, 0x617174: 624,
    0x1C1628: 624,
    # EntryList + 532 (count from list base) -> +628 (lwz)
    0x0C8B3C: 628, 0x0C992C: 628,
    0x3BA9BC: 628, 0x3BAE4C: 628, 0x3BB54C: 628, 0x3BB9B0: 628, 0x3BBA80: 628,
    0x3BBD74: 628, 0x3BC178: 628,
    # sub_1C15B0 copy loop end ptr: 552 (23*24) -> 648 (27*24)
    0x1C1784: 648,
    # Session listA/listB ctor/dtor/search loop bounds: 22 -> 26
    0x1C12EC: 26, 0x1C1310: 26, 0x1C1354: 26, 0x1C1378: 26,
    0x1C25A4: 26,
    0x1C4218: 26, 0x1C4294: 26,
    0x1C43BC: 26, 0x1C43E0: 26,
    0x1C44FC: 26, 0x1C4578: 26,
    # CarPool (0x100DB5F4) init params in sub_00141678: max_cars 22 -> 26, max_rigid_bodies 550 -> 650
    0x141978: 26, 0x141F88: 26,
    0x141998: 650, 0x141FA8: 650,
    # All 9 per-car bitmap object pools: capacity 22 -> 26 (still <= 32, 1 bitmap word)
    0x0DC33C: 26,   # 0x100DB3BC (sub_0DC0F4)
    0x0F2394: 26,   # 0x100DB460 (sub_0F1B74)
    0x0FBD6C: 26,   # 0x100DB480 & 0x100DB490 (sub_0FBA64 / sub_0FB8C4)
    0x1043C8: 26,   # 0x100DB4E8 (sub_104180)
    0x107FA0: 26,   # 0x100DB4F8 (sub_107D6C)
    0x129254: 26,   # 0x100DB64C (sub_11ED34, 448 B CarVisual)
    0x145254: 26,   # 0x100DE2B8 (sub_14500C)
    0x15A3E8: 26,   # 0x100DE2FC (sub_15A1A0)
    # Audio Manager (0x10C3D5D0) alloc (sub_00011110): 0x130 -> 0x1C0 (tail holds cars[26] @ +0x130, count stays @ +0x90)
    0x0116D0: 0x1C0,
    # Audio Manager cars[22] (+0x38) -> tail (+0x130)
    0x4BA77C: 0x130, 0x4BA7C4: 0x130, 0x4BA828: 0x130, 0x4BB0B8: 0x130,
    0x4BB550: 0x130, 0x4BBA34: 0x130, 0x4BC908: 0x130, 0x4BCBD0: 0x130,
    0x4BE818: 0x130, 0x4BECB0: 0x130, 0x4BF1E4: 0x130, 0x4BF940: 0x130,
    # Skidmark/wheel-trail emitter config (sub_0031BD48): 88 (22 x 4 wheels) -> 104 (26 x 4 wheels)
    0x31BDCC: 104,
    # sub_0016C168 loop bound: 22 -> 26
    0x16C638: 0x1A,
    # TrackLogic + 320 (race-order car_ids list): alloc 0x78 -> 0x100, relocate {u32 count; u32 car_ids[26]} +0x4 -> +0x80
    # (avoids colliding with floats at +0x60..+0x77; +0x80..+0xEB < 0x100)
    0x0C8C68: 0x100, 0x0C9A58: 0x100,
    0x134450: 0x80, 0x134558: 0x80, 0x1351FC: 0x80, 0x135324: 0x80,
    0x136034: 0x80, 0x136EC4: 0x80, 0x137D48: 0x80,
    # Relocated 0x100DB674 (via TOC[0x0070982C]): 26x8 B header @ +0x00, 26x504 B structs @ +0x100 (+0xB0 -> +0x100)
    # (excludes 0x13443C/134468/13453C/134550 replay snapshot 0xB0 packet sizes; never touches TOC[0x00709888] float)
    0x1335F4: 0x100, 0x134158: 0x100, 0x134188: 0x100, 0x1346DC: 0x100,
    0x134914: 0x100, 0x134998: 0x100, 0x134CFC: 0x100, 0x134D74: 0x100,
    0x134EC0: 0x100, 0x136F74: 0x100, 0x13732C: 0x100, 0x137508: 0x100,
    0x137BE8: 0x100, 0x137BF0: 0x100, 0x137E00: 0x100, 0x137FC8: 0x100,
    0x138078: 0x100, 0x138084: 0x100, 0x138114: 0x100, 0x138120: 0x100,
    0x1381B8: 0x100, 0x1386EC: 0x100, 0x138844: 0x100, 0x138970: 0x100,
    0x1389A0: 0x100, 0x138FC4: 0x100, 0x13919C: 0x100, 0x13925C: 0x100,
    0x1392F8: 0x100, 0x139354: 0x100, 0x139400: 0x100, 0x1394A8: 0x100,
    # sub_001352AC & sub_00135FC8 scratchpad (0x10CE1000, 16 KB) quicksort arrays:
    # keys[26] @ +0x000..+0x33F; perm[26] +0x2C0 -> +0x400; stack +0x2EC -> +0x440; inv_perm[26] +0x346 -> +0x4C0; swap_tmp +0x374 -> +0x500
    0x1352CC: 0x400, 0x135750: 0x400, 0x13575C: 0x400,
    0x135FE8: 0x400, 0x1368B0: 0x400, 0x1368BC: 0x400,
    0x135328: 0x440, 0x136038: 0x440,
    0x13556C: 0x4C0, 0x135D18: 0x4C0, 0x136CF8: 0x4C0, 0x136D08: 0x4C0,
    0x135D7C: 0x500, 0x135D9C: 0x500, 0x136D64: 0x500, 0x136D84: 0x500,
    0x13531C: 0x1A,  0x13602C: 0x1A,
    # 0x100DB65C[1] (sub_0013346C / sub_001476F8): alloc 0x11C -> 0x300;
    # Array 0 stays @ +0x000..+0x06B (26 ptrs); relocate Array 1 (+0x5C -> +0x140) and Array 2 (+0xB8 -> +0x1C0)
    0x1334BC: 0x300,
    0x1334D8: 0x140, 0x147704: 0x140,
    0x1334DC: 0x1C0, 0x14774C: 0x1C0,
}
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
        if a in WEEKEND_GRID and OUT.name == 'generated':
            v20, v24 = WEEKEND_GRID[a]
            s20 = self.translate(-1, (w & 0xffff0000) | (v20 & 0xffff), m)
            s24 = self.translate(-1, (w & 0xffff0000) | (v24 & 0xffff), m)
            stock = self.translate(-1, w, m)
            return "switch ([](){ extern u32 extra_cars_count(); return extra_cars_count(); }()) { case 20: { " + s20 + " } break; case 24: { " + s24 + " } break; default: { " + stock + " } break; }"
        if a in CLASSIFICATION_LAYOUT:
            w = (w & 0xFFFF0000) | CLASSIFICATION_LAYOUT[a]
        d, s, ra, rb = RD(w), RS(w), RA(w), RB(w)
        r = lambda n: f"c.r[{n}]"  # noqa: E731
        rc_ = Rc(w)

        # ---- integer arithmetic (immediate)
        # Grid scroll travels six paired rows on stock (22 cars), seven on 24 cars, five on 20 cars.
        if a == 0x387978 and OUT.name == 'generated':
            return "c.f[30].d = (double)(float)(c.f[30].d * c.f[0].d * ([](){ extern u32 extra_cars_count(); u32 n = extra_cars_count(); return n == 24 ? 7.0/6.0 : (n == 20 ? 5.0/6.0 : 1.0); }()));"
        # Full-screen session monitor: compact only the expanded 128-byte row vector.
        if a == 0x243480 and OUT.name == 'generated':
            return "c.f[31].d = (double)(float)(c.f[31].d - c.f[0].d * (ld32(c.r[29]+8) - ld32(c.r[29]+4) > 22u*128u ? 0.91 : 1.0));"
        if m == "addi":
            if a == 0x232F44 and OUT.name == 'generated':
                return f"c.r[{d}] = {self.ra0(w)} - ([](){{ extern u32 extra_cars_teams(); return (u64)(extra_cars_teams() + 1u); }}());"
            imm = IMM_OVERRIDES.get(a, SIMM(w))
            return f"c.r[{d}] = {self.ra0(w)} + {hx(imm)};"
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
            imm = IMM_OVERRIDES.get(a, UIMM(w)) << (16 if m.endswith("s") else 0)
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
            other = hx(IMM_OVERRIDES.get(a, SIMM(w))) if m == "cmpi" else (hx(UIMM(w)) if m == "cmpli" else r(rb))
            if a == 0x3170E4 and m == "cmpi" and OUT.name == 'generated':
                other = "([](){ extern u32 extra_cars_teams(); u32 t = extra_cars_teams(); return t > 12u ? 12u : t; }())"
            elif a == 0x316274 and m == "cmpi" and OUT.name == 'generated':
                other = "([](u32 arr){ extern u32 extra_cars_pit_crew_limit(u32); return extra_cars_pit_crew_limit(arr); }((u32)c.r[24]))"
            elif a in (0x2024C0, 0x232DBC, 0x233D48, 0x234900, 0x235AE0, 0x236674, 0x239A44, 0x23C108, 0x23C26C, 0x23E4E8, 0x23E534) and m == "cmpli" and OUT.name == 'generated':
                other = "([](){ extern u32 extra_cars_teams(); return extra_cars_teams() - 1u; }())"
            elif a == 0x232F3C and m == "cmpli" and OUT.name == 'generated':
                other = "([](){ extern u32 extra_cars_teams(); return extra_cars_teams(); }())"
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
            if not idx:
                disp = IMM_OVERRIDES.get(a, disp)
            ea = self.ea_x(w) if idx else self.ea_d(w, disp)
            fn = {1: "ld8", 2: "ld16", 4: "ld32", 8: "ld64"}[size]
            cast = {1: "s8", 2: "s16", 4: "s32"}.get(size) if signed else None
            val = f"(u64)(s64)({cast}){fn}(ea)" if cast else f"(u64){fn}(ea)"
            return f"{{ u32 ea = {ea}; c.r[{d}] = {val};" + (f" c.r[{ra}] = ea;" if upd else "") + " }"
        if m in STORE_INT:
            size, upd, idx = STORE_INT[m]
            disp = DS(w) if m in ("std", "stdu") else SIMM(w)
            if not idx:
                disp = IMM_OVERRIDES.get(a, disp)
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
        CLASSIFICATION_LAYOUT = {}
        OUT = ROOT / "generated_online"
        HOOKS = {0x139900: "car_tick_hook", 0xD6218: "wheel_update_hook",   # hle_physics.cpp: 60 fps shake filter
                 0x6C5464: "rain_droplet_hook"}   # hle_gfxopts.cpp (EBOOT 0x64F3F0, the same code)
        # game loop 0x341e10 -> tick loop 0x1a192c (the main loop 0x1a2674 is not used): ticks per frame (hle_gcm.cpp),
        # shake filter before each tick and after the frame's last one
        PROBES = {0x342214: "online_ticks_probe", 0x1A1974: "shake_tick_probe", 0x1A19AC: "shake_frame_probe",
                  0x1A26E4: "shake_tick_probe", 0x1A271C: "shake_frame_probe",
                  0x3FC1CC: "exposure_probe"}   # hle_exposure.cpp (EBOOT 0x43EBA8)
        SPIN_LOOPS = set()
        Recompiler(ps3elf.load(ROOT / "input" / "ONLINE.elf")).run()
    else:
        Recompiler(ps3elf.load(ROOT / "input" / "EBOOT.elf")).run()
