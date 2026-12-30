cmake_minimum_required(VERSION 3.20)
project(f1ce_recomp C CXX)

# Static recompilation of Formula One: Championship Edition (PS3) for x86-64 Windows/Linux.
# Generated sources come from tools/recomp.py (run it first); game data is read at runtime.

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

set(F1CE_HOST SDL CACHE STRING "Host backend: SDL (window/audio/input) or NULL (headless)")
option(F1CE_VULKAN "Vulkan renderer next to OpenGL, the default when built in, F1CE_RENDERER=opengl selects the other (needs third_party/glslang)" OFF)
option(F1CE_TRACE_PC "Track the guest PC of memory accesses and F1CE_WATCH_LINE stores (debugging, slower)" OFF)
if(F1CE_TRACE_PC)
  add_compile_definitions(F1CE_TRACE_PC)
endif()

# Profile-guided and link-time optimisation (clang; applies to the game and its SDL/glslang, not the launcher).
# GEN = instrumented training build, writes <F1CE_PGO_DIR>/default_<id>.profraw when the game exits;
# USE = optimised with F1CE_PGO_PROFILE (tools/pgo_train.sh runs the training and merges the profile).
set(F1CE_PGO OFF CACHE STRING "Profile-guided optimisation: OFF, GEN (training build) or USE")
set_property(CACHE F1CE_PGO PROPERTY STRINGS OFF GEN USE)
set(F1CE_PGO_DIR "${CMAKE_SOURCE_DIR}/pgo/raw" CACHE PATH "Where the F1CE_PGO=GEN build writes its raw profiles")
set(F1CE_PGO_PROFILE "${CMAKE_SOURCE_DIR}/pgo/f1ce.profdata" CACHE FILEPATH "Merged profile for F1CE_PGO=USE")
option(F1CE_LTO "ThinLTO across the game, SDL and glslang" OFF)
set(F1CE_OPT_COMPILE)
set(F1CE_OPT_LINK)
if(F1CE_PGO STREQUAL "GEN")
  list(APPEND F1CE_OPT_COMPILE -fprofile-generate=${F1CE_PGO_DIR})
  list(APPEND F1CE_OPT_LINK -fprofile-generate=${F1CE_PGO_DIR})
  add_compile_definitions(F1CE_PGO_GEN)
elseif(F1CE_PGO STREQUAL "USE")
  if(NOT EXISTS "${F1CE_PGO_PROFILE}")
    message(FATAL_ERROR "F1CE_PGO=USE: no profile at ${F1CE_PGO_PROFILE} (run tools/pgo_train.sh)")
  endif()
  # functions changed since the training (recomp.py, runtime edits) just lose their profile
  list(APPEND F1CE_OPT_COMPILE -fprofile-use=${F1CE_PGO_PROFILE} -Wno-profile-instr-unprofiled
    -Wno-profile-instr-out-of-date -Wno-profile-instr-missing -Wno-backend-plugin)
elseif(F1CE_PGO)
  message(FATAL_ERROR "F1CE_PGO must be OFF, GEN or USE")
endif()
if(F1CE_LTO)
  list(APPEND F1CE_OPT_COMPILE -flto=thin)
  list(APPEND F1CE_OPT_LINK -flto=thin -Wl,--thinlto-cache-dir=${CMAKE_BINARY_DIR}/lto_cache)
endif()
add_compile_options(${F1CE_OPT_COMPILE})
add_link_options(${F1CE_OPT_LINK})

file(GLOB GENERATED_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/ppu_*.cpp)
if(NOT GENERATED_SOURCES)
  message(FATAL_ERROR "No generated sources: run 'python tools/recomp.py' first")
endif()

set(RUNTIME_SOURCES
  runtime/core.cpp
  runtime/write_watch.cpp
  runtime/thread_place.cpp
  runtime/loader.cpp
  runtime/self_decrypt.cpp
  runtime/lv2.cpp
  runtime/fs.cpp
  runtime/mods.cpp
  runtime/lineup.cpp
  runtime/extra_tracks.cpp
  runtime/grid.cpp
  runtime/classic_race.cpp
  runtime/career_start.cpp
  runtime/car_log.cpp
  runtime/ai_skill.cpp
  runtime/hle_sys.cpp
  runtime/hle_misc.cpp
  runtime/hle_aspect.cpp
  runtime/hle_cubemap.cpp
  runtime/hle_environment.cpp
  runtime/hle_exposure.cpp
  launcher/ini.cpp
  runtime/hle_gfxopts.cpp
  runtime/hle_skipfn.cpp
  runtime/hle_joblist.cpp
  runtime/hle_quickrace.cpp
  runtime/hle_boot.cpp
  runtime/hle_frontend.cpp
  runtime/hle_settings.cpp
  runtime/hle_physics.cpp
  runtime/hle_handling.cpp
  runtime/hle_ai.cpp
  runtime/hle_soft_tyres.cpp
  runtime/hle_penalties.cpp
  runtime/hle_mfd.cpp
  runtime/hle_career_suspend.cpp
  runtime/hle_discord.cpp
  runtime/hle_replay.cpp
  runtime/hle_photo.cpp
  runtime/custom_env.cpp runtime/custom_light.cpp
  runtime/hle_rumble.cpp
  runtime/hle_aidrive.cpp
  runtime/hle_usbd.cpp
  runtime/hle_net.cpp
  runtime/hle_camera.cpp
  runtime/hle_gcm.cpp
  runtime/hle_gfxmem.cpp
  runtime/hle_spurs.cpp
  runtime/hle_savedata.cpp
  runtime/spu.cpp
  runtime/spu_pm.cpp
  runtime/hle_geom.cpp
  runtime/geom_native_job.cpp
  runtime/geom_skin_job.cpp
  runtime/geom_op0.cpp
  runtime/geom_direct.cpp
  runtime/w0_cmd.cpp
  runtime/w0_loop.cpp
)
if(F1CE_HOST STREQUAL "SDL")
  list(APPEND RUNTIME_SOURCES runtime/host_sdl.cpp runtime/wheel_sdl.cpp runtime/rsx.cpp runtime/rsx_common.cpp runtime/rsx_gl.cpp)
  # system dialogs over the game (runtime/overlay.cpp): Dear ImGui layout, the launcher's fonts built in; the controllers' pictures (runtime/buttons.cpp)
  set(OVERLAY_GEN ${CMAKE_CURRENT_BINARY_DIR}/overlay_gen)
  foreach(embed font_black_italic|third_party/exo2/Exo2-BlackItalic.ttf
                font_semibold_italic|third_party/exo2/Exo2-SemiBoldItalic.ttf
                font_medium|third_party/exo2/Exo2-Medium.ttf
                pad_xbox_png|runtime/controllers/xbox.png
                pad_switch_png|runtime/controllers/switch.png
                pad_dualsense_png|runtime/controllers/dualsense.png
                pad_wheel_png|runtime/controllers/wheel.png)
    string(REPLACE "|" ";" embed ${embed})
    list(GET embed 0 name)
    list(GET embed 1 src)
    add_custom_command(OUTPUT ${OVERLAY_GEN}/${name}.h
      COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/${src} -DOUT=${OVERLAY_GEN}/${name}.h -DNAME=${name}
              -P ${CMAKE_CURRENT_SOURCE_DIR}/launcher/embed.cmake
      DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${src} ${CMAKE_CURRENT_SOURCE_DIR}/launcher/embed.cmake)
    list(APPEND RUNTIME_SOURCES ${OVERLAY_GEN}/${name}.h)
  endforeach()
  set(OVERLAY_IMGUI third_party/imgui-1.93.0)
  list(APPEND RUNTIME_SOURCES runtime/overlay.cpp runtime/buttons.cpp ${OVERLAY_IMGUI}/imgui.cpp ${OVERLAY_IMGUI}/imgui_draw.cpp
    ${OVERLAY_IMGUI}/imgui_tables.cpp ${OVERLAY_IMGUI}/imgui_widgets.cpp)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
  add_subdirectory(third_party/SDL3-3.4.18 EXCLUDE_FROM_ALL)
  if(F1CE_VULKAN)
    # GLSL -> SPIR-V for the Vulkan renderer: its programs are translated from guest microcode at run time
    foreach(opt ENABLE_OPT ENABLE_HLSL ENABLE_GLSLANG_BINARIES ENABLE_SPVREMAPPER GLSLANG_TESTS BUILD_EXTERNAL ENABLE_PCH)
      set(${opt} OFF CACHE BOOL "" FORCE)
    endforeach()
    add_subdirectory(third_party/glslang EXCLUDE_FROM_ALL)
    list(APPEND RUNTIME_SOURCES runtime/rsx_vk.cpp runtime/rsx_vk_spirv.cpp)
  endif()
else()
  list(APPEND RUNTIME_SOURCES runtime/host_null.cpp runtime/rsx_null.cpp)
endif()

# x86-64 level (runtime/isa.h): v3 = AVX2/FMA, the default (fused multiply-add and fast byte swaps in hardware); v2 =
# SSE4.2 for processors without AVX2, built as f1ce_compat / f1ce_online_compat (the launchers start them on such a CPU;
# fused multiply-add in software, same results). Spelled out as features because zig's driver does not accept -march.
set(F1CE_ARCH v3 CACHE STRING "x86-64 level: v3 (AVX2, the default) or v2 (SSE4.2: f1ce_compat for CPUs without AVX2)")
set_property(CACHE F1CE_ARCH PROPERTY STRINGS v3 v2)
if(F1CE_ARCH STREQUAL "v3")
  set(ARCH_FLAGS -msse4.2 -mpopcnt -mavx -mavx2 -mfma -mbmi -mbmi2 -mlzcnt -mmovbe -mf16c)
elseif(F1CE_ARCH STREQUAL "v2")
  set(ARCH_FLAGS -msse4.2 -mpopcnt)
else()
  message(FATAL_ERROR "F1CE_ARCH must be v3 or v2")
endif()

add_library(ppu_generated OBJECT ${GENERATED_SOURCES})
# files whose giant functions (up to ~14k lines) take hours to compile instrumented: trained without a profile
set(F1CE_PGO_SKIP ppu_030 ppu_035 ppu_045 CACHE STRING "Generated files built without PGO instrumentation")
if(F1CE_PGO STREQUAL "GEN")
  foreach(f ${F1CE_PGO_SKIP})
    set_property(SOURCE ${CMAKE_SOURCE_DIR}/generated/${f}.cpp APPEND PROPERTY COMPILE_OPTIONS -fno-profile-generate)
  endforeach()
endif()
target_include_directories(ppu_generated PRIVATE runtime generated)
target_compile_options(ppu_generated PRIVATE ${ARCH_FLAGS} -O2 -fno-strict-aliasing -Wno-unused-label
  -Wno-unused-variable -Wno-parentheses-equality -fwrapv)

# Ahead-of-time translated SPU blocks (tools/spu_aot.py): straight-line calls of the instruction handlers with
# constant words; -O2 folds the decoding away. The table file always exists (empty without translations).
file(GLOB SPU_AOT_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/spu/*.cpp)
if(NOT SPU_AOT_SOURCES)
  file(WRITE ${CMAKE_SOURCE_DIR}/generated/spu/spu_aot_table.cpp
    "#include \"spu.h\"
const SpuAotBlock g_spu_aot[1] = {{0, nullptr, -1}};
const u32 g_spu_aot_count = 0;
const SpuAotCluster g_spu_aot_clusters[1] = {{0, 0, 0, nullptr, 0, nullptr, nullptr, 0}};
const u32 g_spu_aot_cluster_count = 0;
")
  set(SPU_AOT_SOURCES ${CMAKE_SOURCE_DIR}/generated/spu/spu_aot_table.cpp)
endif()
# the geometry job's call trees as native functions (tools/spu_native_fn.py, GEOMETRY_JOB.md); a folder of their own:
# spu_aot.py clears generated/spu
file(GLOB SPU_GEOM_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated/spu_geom/*.cpp)
list(APPEND SPU_AOT_SOURCES ${SPU_GEOM_SOURCES})
add_library(spu_aot OBJECT ${SPU_AOT_SOURCES})
target_include_directories(spu_aot PRIVATE runtime generated)
target_compile_options(spu_aot PRIVATE ${ARCH_FLAGS} -O2 -fno-strict-aliasing -fwrapv -Wno-unused-function -Wno-unused-label)

# The runtime is shared by the game (f1ce: EBOOT.BIN) and the multiplayer executable the game exitspawns into
# (f1ce_online: ONLINE.BIN, translated by 'tools/recomp.py online' into generated_online; built when that exists).
add_library(f1ce_runtime OBJECT ${RUNTIME_SOURCES})
target_include_directories(f1ce_runtime PRIVATE runtime generated)
target_compile_options(f1ce_runtime PRIVATE ${ARCH_FLAGS} -fno-strict-aliasing -fwrapv)
if(F1CE_PGO STREQUAL "USE")   # a new profile recompiles the game's own sources
  set_property(SOURCE ${RUNTIME_SOURCES} ${GENERATED_SOURCES} ${SPU_AOT_SOURCES} APPEND PROPERTY OBJECT_DEPENDS
    ${F1CE_PGO_PROFILE})
endif()
if(F1CE_HOST STREQUAL "SDL")
  target_link_libraries(f1ce_runtime PRIVATE SDL3::SDL3-static)
  target_include_directories(f1ce_runtime PRIVATE ${OVERLAY_GEN} ${OVERLAY_IMGUI})
  if(F1CE_VULKAN)
    target_compile_definitions(f1ce_runtime PRIVATE F1CE_VULKAN)
    target_link_libraries(f1ce_runtime PRIVATE glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits)
    target_include_directories(f1ce_runtime PRIVATE third_party/SDL3-3.4.18/src/video/khronos)   # Vulkan headers
  endif()
endif()

file(GLOB ONLINE_SOURCES CONFIGURE_DEPENDS ${CMAKE_SOURCE_DIR}/generated_online/ppu_*.cpp)
if(ONLINE_SOURCES)
  add_library(ppu_generated_online OBJECT ${ONLINE_SOURCES})
  target_include_directories(ppu_generated_online PRIVATE runtime generated_online)
  target_compile_options(ppu_generated_online PRIVATE ${ARCH_FLAGS} -O2 -fno-strict-aliasing -Wno-unused-label
    -Wno-unused-variable -Wno-parentheses-equality -fwrapv)
endif()

function(f1ce_game target generated)
  add_executable(${target} $<TARGET_OBJECTS:f1ce_runtime> $<TARGET_OBJECTS:${generated}> $<TARGET_OBJECTS:spu_aot>)
  if(F1CE_ARCH STREQUAL "v2")
    set_target_properties(${target} PROPERTIES OUTPUT_NAME ${target}_compat)   # (exitspawn keeps the suffix: loader.cpp)
  endif()
  if(F1CE_HOST STREQUAL "SDL")
    target_link_libraries(${target} PRIVATE SDL3::SDL3-static)
    if(F1CE_VULKAN)
      target_link_libraries(${target} PRIVATE glslang::glslang glslang::SPIRV glslang::glslang-default-resource-limits)
    endif()
    if(WIN32)
      target_link_libraries(${target} PRIVATE opengl32 winmm synchronization shell32 psapi dxgi ws2_32)
    endif()
  endif()
  if(WIN32)
    target_link_options(${target} PRIVATE -static -Wl,--stack,8388608 -Wl,-Map=${target}.map)
  else()
    find_package(Threads REQUIRED)
    target_link_libraries(${target} PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    # native builds (linux/build.sh): libstdc++/libgcc linked in, so the AppImage needs only the build machine's glibc
    # or newer (the zig cross build links libc++ statically and targets glibc 2.28)
    if(NOT CMAKE_CROSSCOMPILING)
      target_link_options(${target} PRIVATE -static-libstdc++ -static-libgcc)
    endif()
  endif()
endfunction()
f1ce_game(f1ce ppu_generated)
if(ONLINE_SOURCES)
  f1ce_game(f1ce_online ppu_generated_online)
endif()

if(WIN32)
  enable_language(RC)
  # the resource compiler's include is not tracked: rebuild the version resource when version.h changes
  set_source_files_properties(launcher/f1ce_launcher.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/launcher/version.h;${CMAKE_CURRENT_SOURCE_DIR}/launcher/cm/content_manager.ico")
  add_executable(f1ce_launcher WIN32 launcher/f1ce_launcher.cpp launcher/wheel_tab.cpp runtime/self_decrypt.cpp launcher/f1ce_launcher.rc)
  set_target_properties(f1ce_launcher PROPERTIES COMPILE_OPTIONS "" LINK_OPTIONS "")   # no PGO/LTO
  target_compile_definitions(f1ce_launcher PRIVATE UNICODE _UNICODE _WIN32_WINNT=0x0A00)
  target_link_options(f1ce_launcher PRIVATE -static -municode)
  # (SDL: the Steering Wheel tab reads the wheel as the game does)
  target_link_libraries(f1ce_launcher PRIVATE shell32 ole32 comctl32 uxtheme dxgi SDL3::SDL3-static)
  # the built-in wheel profiles (Steering Wheel tab) and example environment presets, next to the launcher
  add_custom_command(TARGET f1ce_launcher POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/launcher/wheels $<TARGET_FILE_DIR:f1ce_launcher>/wheels
    COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/launcher/environments $<TARGET_FILE_DIR:f1ce_launcher>/ENVIRONMENTS)
endif()
# the new launcher (Dear ImGui on SDL3's renderer; Windows and Linux): its fonts and logo built into it
if(F1CE_HOST STREQUAL "SDL")
  set(LAUNCHER_GEN ${CMAKE_CURRENT_BINARY_DIR}/launcher_gen)
  set(LAUNCHER_EMBEDS)
  foreach(embed font_black_italic|third_party/exo2/Exo2-BlackItalic.ttf
                font_extrabold_italic|third_party/exo2/Exo2-ExtraBoldItalic.ttf
                font_semibold_italic|third_party/exo2/Exo2-SemiBoldItalic.ttf
                font_medium|third_party/exo2/Exo2-Medium.ttf
                logo_png|launcher/logo.png
                base_player_helmet_png|launcher/base_player_helmet.png)
    string(REPLACE "|" ";" embed ${embed})
    list(GET embed 0 name)
    list(GET embed 1 src)
    add_custom_command(OUTPUT ${LAUNCHER_GEN}/${name}.h
      COMMAND ${CMAKE_COMMAND} -DIN=${CMAKE_CURRENT_SOURCE_DIR}/${src} -DOUT=${LAUNCHER_GEN}/${name}.h -DNAME=${name}
              -P ${CMAKE_CURRENT_SOURCE_DIR}/launcher/embed.cmake
      DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${src} ${CMAKE_CURRENT_SOURCE_DIR}/launcher/embed.cmake)
    list(APPEND LAUNCHER_EMBEDS ${LAUNCHER_GEN}/${name}.h)
  endforeach()
  set(IMGUI_DIR third_party/imgui-1.93.0)
  add_executable(f1ce_launcher_new launcher/ui.cpp launcher/options.cpp launcher/ini.cpp launcher/wheel_device.cpp runtime/self_decrypt.cpp
    launcher/wheel_page.cpp launcher/input_page.cpp ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp ${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp ${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp
    ${LAUNCHER_EMBEDS})
  set_target_properties(f1ce_launcher_new PROPERTIES COMPILE_OPTIONS "" LINK_OPTIONS "")   # no PGO/LTO
  target_include_directories(f1ce_launcher_new PRIVATE ${LAUNCHER_GEN} ${IMGUI_DIR})
  target_link_libraries(f1ce_launcher_new PRIVATE SDL3::SDL3-static)
  if(WIN32)
    set_target_properties(f1ce_launcher_new PROPERTIES WIN32_EXECUTABLE ON)
    target_sources(f1ce_launcher_new PRIVATE launcher/f1ce_launcher.rc)
    target_compile_definitions(f1ce_launcher_new PRIVATE _WIN32_WINNT=0x0A00)
    target_link_options(f1ce_launcher_new PRIVATE -static)
    target_link_libraries(f1ce_launcher_new PRIVATE dxgi)
    add_custom_command(TARGET f1ce_launcher_new POST_BUILD
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/launcher/wheels $<TARGET_FILE_DIR:f1ce_launcher_new>/wheels
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/launcher/environments $<TARGET_FILE_DIR:f1ce_launcher_new>/ENVIRONMENTS
      COMMAND ${CMAKE_COMMAND} -E copy_directory ${CMAKE_CURRENT_SOURCE_DIR}/launcher/tv_logos $<TARGET_FILE_DIR:f1ce_launcher_new>/TV_LOGOS)
  else()
    find_package(Threads REQUIRED)
    target_link_libraries(f1ce_launcher_new PRIVATE Threads::Threads)
  endif()
  # Quick Launch: the game with the launcher's settings, without the launcher's window (launcher/quick_launch.cpp)
  add_executable(f1ce_quick_launch launcher/quick_launch.cpp launcher/options.cpp launcher/ini.cpp runtime/self_decrypt.cpp)
  set_target_properties(f1ce_quick_launch PROPERTIES COMPILE_OPTIONS "" LINK_OPTIONS "")   # no PGO/LTO
  target_link_libraries(f1ce_quick_launch PRIVATE SDL3::SDL3-static)
  if(WIN32)
    set_source_files_properties(launcher/quick_launch.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/launcher/version.h")
    set_target_properties(f1ce_quick_launch PROPERTIES WIN32_EXECUTABLE ON)
    target_sources(f1ce_quick_launch PRIVATE launcher/quick_launch.rc)
    target_compile_definitions(f1ce_quick_launch PRIVATE _WIN32_WINNT=0x0A00)
    target_link_options(f1ce_quick_launch PRIVATE -static)
    target_link_libraries(f1ce_quick_launch PRIVATE dxgi)
  else()
    target_link_libraries(f1ce_quick_launch PRIVATE Threads::Threads)
  endif()
  # the Content Manager (season packs, helmet packs): the launcher's look; its Python tools run on the Python shipped
  # next to it (tools/cm_bundle.py stages python/ and cm_tools/), else the repository's tools/
  add_executable(f1ce_content_manager launcher/cm/main.cpp launcher/cm/widgets.cpp launcher/cm/pages.cpp launcher/cm/preview.cpp
    launcher/cm/model3d.cpp launcher/cm/livery.cpp launcher/cm/mtl.cpp launcher/cm/engine_editor.cpp launcher/cm/engine_set.cpp
    launcher/cm/backend.cpp launcher/cm/images.cpp launcher/cm/json.cpp launcher/cm/fs.cpp launcher/ini.cpp
    ${IMGUI_DIR}/imgui.cpp ${IMGUI_DIR}/imgui_draw.cpp ${IMGUI_DIR}/imgui_tables.cpp ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp ${IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp ${LAUNCHER_EMBEDS})
  set_target_properties(f1ce_content_manager PROPERTIES COMPILE_OPTIONS "" LINK_OPTIONS "")   # no PGO/LTO
  set_source_files_properties(launcher/cm/model3d.cpp launcher/cm/livery.cpp launcher/cm/engine_editor.cpp launcher/cm/engine_set.cpp
    PROPERTIES COMPILE_OPTIONS "-O2")   # (the 3D viewer and the livery editor draw on the CPU; the engine editor makes sound)
  target_include_directories(f1ce_content_manager PRIVATE ${LAUNCHER_GEN} ${IMGUI_DIR})
  target_link_libraries(f1ce_content_manager PRIVATE SDL3::SDL3-static)
  if(WIN32)
    set_target_properties(f1ce_content_manager PROPERTIES WIN32_EXECUTABLE ON)
    set_source_files_properties(launcher/cm/content_manager.rc PROPERTIES OBJECT_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/launcher/version.h;${CMAKE_CURRENT_SOURCE_DIR}/launcher/cm/content_manager.ico")
    target_sources(f1ce_content_manager PRIVATE launcher/cm/content_manager.rc)
    target_compile_definitions(f1ce_content_manager PRIVATE _WIN32_WINNT=0x0A00)
    target_link_options(f1ce_content_manager PRIVATE -static)
  else()
    target_link_libraries(f1ce_content_manager PRIVATE Threads::Threads)
  endif()
endif()
