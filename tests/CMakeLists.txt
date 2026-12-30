# SPDX-License-Identifier: GPL-3.0-or-later
add_executable(test_page_table page_table_test.cpp)
target_link_libraries(test_page_table PRIVATE dsperate_core)
add_test(NAME page_table COMMAND test_page_table)

add_executable(test_timing_share timing_share_test.cpp)
target_link_libraries(test_timing_share PRIVATE dsperate_core)
add_test(NAME timing_share COMMAND test_timing_share)

add_executable(test_scheduler scheduler_test.cpp)
target_link_libraries(test_scheduler PRIVATE dsperate_core)
add_test(NAME scheduler COMMAND test_scheduler)

add_executable(test_timer timer_test.cpp)
target_link_libraries(test_timer PRIVATE dsperate_core)
add_test(NAME timer COMMAND test_timer)

add_executable(test_interp interp_test.cpp)
target_link_libraries(test_interp PRIVATE dsperate_core)
add_test(NAME interp COMMAND test_interp)

add_executable(test_gpu gpu_test.cpp)
target_link_libraries(test_gpu PRIVATE dsperate_core)
add_test(NAME gpu COMMAND test_gpu)

add_executable(test_layout layout_test.cpp)
target_link_libraries(test_layout PRIVATE dsperate_frontend_video)
add_test(NAME layout COMMAND test_layout)

add_executable(test_select select_test.cpp)
target_link_libraries(test_select PRIVATE dsperate_frontend_video)
add_test(NAME select COMMAND test_select)

add_executable(test_io io_test.cpp ../src/frontend/sdl/host_battery.cpp ../src/frontend/sdl/power_key.cpp ../src/frontend/sdl/host_backlight.cpp ../src/frontend/sdl/host_leds.cpp ../src/frontend/sdl/volume_keys.cpp ../src/frontend/sdl/headphone_jack.cpp)
target_link_libraries(test_io PRIVATE dsperate_core)
add_test(NAME io COMMAND test_io)

add_executable(test_sleep sleep_test.cpp)
target_link_libraries(test_sleep PRIVATE dsperate_core)
add_test(NAME sleep COMMAND test_sleep)

add_executable(test_dsp_aac dsp_aac_test.cpp)
target_link_libraries(test_dsp_aac PRIVATE dsperate_core)
add_test(NAME dsp_aac COMMAND test_dsp_aac)
add_executable(test_cart_save cart_save_test.cpp)
target_link_libraries(test_cart_save PRIVATE dsperate_core)
add_test(NAME cart_save COMMAND test_cart_save)

add_executable(test_state_load state_load_test.cpp)
target_link_libraries(test_state_load PRIVATE dsperate_core)
add_test(NAME state_load COMMAND test_state_load)

add_executable(test_state_roundtrip state_roundtrip_test.cpp)
target_link_libraries(test_state_roundtrip PRIVATE dsperate_core)
add_test(NAME state_roundtrip COMMAND test_state_roundtrip)

add_executable(test_slot2 slot2_test.cpp)
target_link_libraries(test_slot2 PRIVATE dsperate_core)
add_test(NAME slot2 COMMAND test_slot2)

add_executable(test_gpu3d gpu3d_test.cpp)
target_link_libraries(test_gpu3d PRIVATE dsperate_core)
add_test(NAME gpu3d COMMAND test_gpu3d)

add_executable(test_fastmem fastmem_test.cpp)
target_link_libraries(test_fastmem PRIVATE dsperate_core)
add_test(NAME fastmem COMMAND test_fastmem)
set_tests_properties(fastmem PROPERTIES SKIP_RETURN_CODE 77)   # no shared memory on the host: reported as skipped

add_executable(test_div64 div64_test.cpp)
target_link_libraries(test_div64 PRIVATE dsperate_core)
add_test(NAME div64 COMMAND test_div64)

add_executable(test_kernels kernels_test.cpp)
target_link_libraries(test_kernels PRIVATE dsperate_core)
add_test(NAME kernels COMMAND test_kernels)

if(DSPERATE_JIT)
  add_executable(test_jit jit_test.cpp)
  target_link_libraries(test_jit PRIVATE dsperate_core)
  add_test(NAME jit COMMAND test_jit)
endif()

add_executable(test_spu spu_test.cpp)
target_link_libraries(test_spu PRIVATE dsperate_core)
add_test(NAME spu COMMAND test_spu)
add_executable(test_output_filter output_filter_test.cpp)
target_link_libraries(test_output_filter PRIVATE dsperate_core)
add_test(NAME output_filter COMMAND test_output_filter)

add_executable(test_aes aes_test.cpp)
target_link_libraries(test_aes PRIVATE dsperate_core)
add_test(NAME aes COMMAND test_aes)

add_executable(test_texcache texcache_test.cpp)
target_link_libraries(test_texcache PRIVATE dsperate_core)
add_test(NAME texcache COMMAND test_texcache)

if(DSPERATE_PI4)
  add_executable(test_lean_hide lean_hide_test.cpp)
  target_link_libraries(test_lean_hide PRIVATE dsperate_core)
  add_test(NAME lean_hide COMMAND test_lean_hide)
endif()
# The pause menu is frontend code; the test links the one translation unit it
# needs rather than the SDL frontend (which is an executable, and needs a
# display to do anything).
add_executable(test_menu menu_test.cpp ../src/frontend/sdl/menu.cpp ../src/frontend/sdl/ui_font.cpp ../src/frontend/sdl/settings.cpp)
target_link_libraries(test_menu PRIVATE dsperate_core dsperate_i18n)
add_test(NAME menu COMMAND test_menu)

# The settings file, likewise frontend code: the menu and the layout hotkeys
# both rewrite single keys in it, and it had no tests at all.
add_executable(test_config config_test.cpp ../src/frontend/sdl/config.cpp)
target_link_libraries(test_config PRIVATE dsperate_core)
add_test(NAME config COMMAND test_config)

# Which file a battery save is in (.sav / .dsv / .srm), and RetroArch's rzip.
add_executable(test_save_file save_file_test.cpp ../src/frontend/sdl/save_file.cpp)
target_link_libraries(test_save_file PRIVATE dsperate_core)
add_test(NAME save_file COMMAND test_save_file)

# The microphone queue, also frontend code (header only): bursty capture in,
# one steady frame of samples out.
add_executable(test_mic_queue mic_queue_test.cpp)
target_link_libraries(test_mic_queue PRIVATE dsperate_core)
add_test(NAME mic_queue COMMAND test_mic_queue)
# The microphone's stereo fold: a side with no microphone on it is dropped.
add_executable(test_mic_channels mic_channels_test.cpp)
target_link_libraries(test_mic_channels PRIVATE dsperate_core)
add_test(NAME mic_channels COMMAND test_mic_channels)

# Input, for the menu's way back from a broken binding: the fallback layer and
# the reachability warning both have to stay silent under the defaults, which
# only a test will keep true. Guarded because it needs SDL2's headers, which
# the core tests do not.
if(DSPERATE_SDL)
  add_executable(test_input input_test.cpp ../src/frontend/sdl/input.cpp ../src/frontend/sdl/pad_faces.cpp ../src/frontend/sdl/config.cpp)
  target_link_libraries(test_input PRIVATE dsperate_core dsperate_i18n ${SDL2_LIBRARIES})
  target_include_directories(test_input PRIVATE ${SDL2_INCLUDE_DIRS})
  add_test(NAME input COMMAND test_input)
endif()

# The console's own settings inside a firmware image, and the sidecar they are
# kept in when the firmware is a dump the emulator must not write to.
add_executable(test_firmware firmware_test.cpp)
target_link_libraries(test_firmware PRIVATE dsperate_core)
add_test(NAME firmware COMMAND test_firmware)

add_executable(test_cheat cheat_test.cpp)
target_link_libraries(test_cheat PRIVATE dsperate_core)
add_test(NAME cheat COMMAND test_cheat)

add_executable(test_cheat_db cheat_db_test.cpp)
target_link_libraries(test_cheat_db PRIVATE dsperate_core)
add_test(NAME cheat_db COMMAND test_cheat_db)

add_executable(test_zip zip_test.cpp)
target_link_libraries(test_zip PRIVATE dsperate_core)
target_include_directories(test_zip PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
add_test(NAME zip COMMAND test_zip)

add_executable(test_rom_source rom_source_test.cpp)
target_link_libraries(test_rom_source PRIVATE dsperate_core)
add_test(NAME rom_source COMMAND test_rom_source)

# The RetroAchievements hash.
# Guarded because the vendored rcheevos is only built with the feature.
if(DSPERATE_CHEEVOS)
  add_executable(test_cheevos_hash cheevos_hash_test.cpp)
  target_link_libraries(test_cheevos_hash PRIVATE dsperate_cheevos)
  add_test(NAME cheevos_hash COMMAND test_cheevos_hash)

  # The memory window and the condition runtime (phase 2). Reaches rcheevos'
  # own headers to drive rc_runtime directly, which the library does not expose
  # to its users, so the include path is added here rather than made PUBLIC.
  add_executable(test_cheevos_memory cheevos_memory_test.cpp)
  target_link_libraries(test_cheevos_memory PRIVATE dsperate_cheevos)
  target_include_directories(test_cheevos_memory PRIVATE ${CMAKE_SOURCE_DIR}/src/cheevos/rcheevos/include)
  add_test(NAME cheevos_memory COMMAND test_cheevos_memory)

  # The credential sidecar (phase 3). No network.
  add_executable(test_cheevos_client cheevos_client_test.cpp)
  target_link_libraries(test_cheevos_client PRIVATE dsperate_cheevos)
  add_test(NAME cheevos_client COMMAND test_cheevos_client)
endif()

# The internet driver: the DNS rewrite's
# checksum arithmetic, and the DS's first conversation with the user-mode
# stack. Guarded because libslirp is only vendored in with the feature; no
# traffic leaves the machine.
if(DSPERATE_NET)
  add_executable(test_slirp_driver slirp_driver_test.cpp)
  target_link_libraries(test_slirp_driver PRIVATE dsperate_net)
  add_test(NAME slirp_driver COMMAND test_slirp_driver)
  add_executable(test_lan_mp lan_mp_test.cpp)
  target_link_libraries(test_lan_mp PRIVATE dsperate_net)
  add_test(NAME lan_mp COMMAND test_lan_mp)
endif()

add_executable(test_nand_fs nand_fs_test.cpp)
target_link_libraries(test_nand_fs PRIVATE dsperate_core)
add_test(NAME nand_fs COMMAND test_nand_fs)

# The owner's settings between a DSi firmware and its NAND's TWLCFG, on a made-up NAND.
add_executable(test_dsi_user_sync dsi_user_sync_test.cpp)
target_link_libraries(test_dsi_user_sync PRIVATE dsperate_core)
add_test(NAME dsi_user_sync COMMAND test_dsi_user_sync)

add_executable(test_sd_card sd_card_test.cpp)
target_link_libraries(test_sd_card PRIVATE dsperate_core)
add_test(NAME sd_card COMMAND test_sd_card)

# DSPERATE_HWCPIPE_DIR=<HWCPipe checkout>: Mali hardware counters in the
# raster probes (hwc_probe.h, DS_PROBE_HWC=1). Off unless given.
set(DSPERATE_HWCPIPE_DIR "" CACHE PATH "HWCPipe source tree for the probes' Mali counters (optional)")
if(DSPERATE_HWCPIPE_DIR)
  set(HWCPIPE_WERROR OFF CACHE BOOL "" FORCE)
  add_subdirectory(${DSPERATE_HWCPIPE_DIR} hwcpipe EXCLUDE_FROM_ALL)
endif()
function(dsperate_probe_hwc target)
  if(DSPERATE_HWCPIPE_DIR)
    target_link_libraries(${target} PRIVATE hwcpipe)
    target_compile_definitions(${target} PRIVATE DSPERATE_HWCPIPE=1)
  endif()
endfunction()

# The same probe on the OpenGL ES raster (gl/gl_lean.h), for Vulkan-less devices (the RG35XX SP). Not a test.
if(DSPERATE_GLES)
  add_executable(gles_probe gles_probe.cpp)
  target_link_libraries(gles_probe PRIVATE dsperate_core ${CMAKE_DL_LIBS})   # libEGL / libGLESv2 are dlopen'd
  dsperate_probe_hwc(gles_probe)
endif()

# GPU raster probe (gpu-raster branch): times a recorded frame on the Vulkan raster. Not a test.
if(DSPERATE_VULKAN AND DSPERATE_VULKAN_INCLUDE)   # the headers may be missing on a build host (CI), which switches the raster off
  add_executable(vk_probe vk_probe.cpp)
  target_link_libraries(vk_probe PRIVATE dsperate_core ${CMAKE_DL_LIBS})   # the Vulkan loader is dlopen'd; a static-libstdc++ toolchain needs dl named here
  target_include_directories(vk_probe PRIVATE ${DSPERATE_VULKAN_INCLUDE})
  dsperate_probe_hwc(vk_probe)
endif()

include(CheckIncludeFileCXX)
check_include_file_cxx(linux/dma-buf.h DSPERATE_HAVE_DMABUF_H)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  # Per-source costs of the scanout dma-bufs (every /dev/dma_heap/*, udmabuf, DRM dumb): allocation, CPU
  # writes, cache sync, KMS import. Device-only, not a test.
  add_executable(dmabuf_probe dmabuf_probe.cpp ${PROJECT_SOURCE_DIR}/src/frontend/sdl/dmaheap.cpp)
  target_include_directories(dmabuf_probe PRIVATE ${PROJECT_SOURCE_DIR}/src)
endif()

# GPU present probe: the fragment present against a nearest blit into imported dma-bufs. Device-only, not a test.
if(DSPERATE_VULKAN AND DSPERATE_VULKAN_INCLUDE AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND DSPERATE_HAVE_DMABUF_H)
  add_executable(vk_present_probe vk_present_probe.cpp ${PROJECT_SOURCE_DIR}/src/frontend/sdl/dmaheap.cpp)
  target_link_libraries(vk_present_probe PRIVATE dsperate_core ${CMAKE_DL_LIBS})
  target_include_directories(vk_present_probe PRIVATE ${DSPERATE_VULKAN_INCLUDE})
  target_compile_definitions(vk_present_probe PRIVATE DSPERATE_PRESENT_SHADER_DIR="${PROJECT_SOURCE_DIR}/src/frontend/sdl/shaders")
endif()

# GpuPresent end to end into dma-heap buffers, against a CPU model of the compute present it replaced. Device-only, not a test.
if(DSPERATE_VULKAN AND DSPERATE_VULKAN_INCLUDE AND SDL2_FOUND AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND DSPERATE_HAVE_DMABUF_H)
  add_executable(gpu_present_probe gpu_present_probe.cpp ${PROJECT_SOURCE_DIR}/src/frontend/sdl/gpu_present.cpp ${PROJECT_SOURCE_DIR}/src/frontend/sdl/dmaheap.cpp)
  target_link_libraries(gpu_present_probe PRIVATE dsperate_core ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
  target_include_directories(gpu_present_probe PRIVATE ${DSPERATE_VULKAN_INCLUDE} ${SDL2_INCLUDE_DIRS} ${PROJECT_SOURCE_DIR})
  target_compile_definitions(gpu_present_probe PRIVATE DSPERATE_PRESENT_SHADER_DIR="${PROJECT_SOURCE_DIR}/src/frontend/sdl/shaders")
  if(DSPERATE_PI4 AND DSPERATE_JIT)
    # A whole frame's GPU work (raster, merge, 1080p present) from a save state, off screen. Device-only, not a test.
    add_executable(frame_bench frame_bench.cpp ${PROJECT_SOURCE_DIR}/src/frontend/sdl/gpu_present.cpp ${PROJECT_SOURCE_DIR}/src/frontend/sdl/dmaheap.cpp)
    target_link_libraries(frame_bench PRIVATE dsperate_core ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS})
    target_include_directories(frame_bench PRIVATE ${DSPERATE_VULKAN_INCLUDE} ${SDL2_INCLUDE_DIRS} ${PROJECT_SOURCE_DIR})
    target_compile_definitions(frame_bench PRIVATE DSPERATE_PRESENT_SHADER_DIR="${PROJECT_SOURCE_DIR}/src/frontend/sdl/shaders")
  endif()
endif()

# The frontend's translations: the .po reader, locale names, user catalogs,
# and every built-in po/*.po loading cleanly.
add_executable(test_i18n i18n_test.cpp)
target_link_libraries(test_i18n PRIVATE dsperate_i18n)
add_test(NAME i18n COMMAND test_i18n)
