# SPDX-License-Identifier: GPL-3.0-or-later
add_library(dsperate_core STATIC
  nds.cpp
  nds_dsi.cpp
  crypto/aes.c
  crypto/sha1.cpp
  bios/freebios_data.cpp
  bios/firmware_gen.cpp
  profile.cpp
  handoff_stats.cpp
  host_cores.cpp
  pc_sampler.cpp
  mem/page_table.cpp
  mem/fastmem_census.cpp
  mem/fastmem.cpp
  mem/bus.cpp
  mem/timing.cpp
  dma/dma.cpp
  dma/ndma.cpp
  cart/cart.cpp
  cart/rom_source.cpp
  cart/zip.cpp
  cart/zip_cache.cpp
  cart/miniz/miniz_tinfl.c
  cart/miniz/miniz_tdef.c
  cart/miniz/miniz.c
  slot2/slot2.cpp
  slot2/compat.cpp
  cheat/ar_engine.cpp
  cheat/analog_db.cpp
  cheat/database.cpp
  sched/scheduler.cpp
  cpu/cpu.cpp
  cpu/cp15.cpp
  cpu/idle_loop.cpp
  cpu/wait_loop.cpp
  cpu/interp/interp.cpp
  cpu/interp/interp_arm.cpp
  cpu/interp/interp_thumb.cpp
  gpu/gpu.cpp
  gpu/pow_compat.c
  gpu/engine2d.cpp
  gpu/engine2d_regs.cpp
  gpu/vram_map.cpp
  gpu/gpu3d.cpp
  gpu/render3d.cpp
  gpu/texcache.cpp
  gpu/kernels_ref.cpp
  gpu/colour.cpp
  spu/spu.cpp
  spu/output_filter.cpp
  input/input_log.cpp
  io/io.cpp
  io/wifi.cpp
  io/dsi_aes.cpp
  io/dsi_dsp.cpp
  dsp/DSP_HLE/UcodeBase.cpp
  dsp/DSP_HLE/AACUcode.cpp
  dsp/DSP_HLE/G711Ucode.cpp
  dsp/DSP_HLE/GraphicsUcode.cpp
  dsp/aac_decoder.cpp
  dsp/faad2/libfaad/bits.c
  dsp/faad2/libfaad/cfft.c
  dsp/faad2/libfaad/common.c
  dsp/faad2/libfaad/decoder.c
  dsp/faad2/libfaad/drc.c
  dsp/faad2/libfaad/error.c
  dsp/faad2/libfaad/filtbank.c
  dsp/faad2/libfaad/huffman.c
  dsp/faad2/libfaad/is.c
  dsp/faad2/libfaad/mdct.c
  dsp/faad2/libfaad/mp4.c
  dsp/faad2/libfaad/ms.c
  dsp/faad2/libfaad/output.c
  dsp/faad2/libfaad/pns.c
  dsp/faad2/libfaad/pulse.c
  dsp/faad2/libfaad/specrec.c
  dsp/faad2/libfaad/syntax.c
  dsp/faad2/libfaad/tns.c
  dsp/teakra/src/ahbm.cpp
  dsp/teakra/src/apbp.cpp
  dsp/teakra/src/btdmp.cpp
  dsp/teakra/src/dma.cpp
  dsp/teakra/src/timer.cpp
  dsp/teakra/src/memory_interface.cpp
  dsp/teakra/src/mmio.cpp
  dsp/teakra/src/processor.cpp
  dsp/teakra/src/teakra.cpp
  io/dsi_camera.cpp
  io/dsi_sd.cpp
  io/dsi_nand_fs.cpp
  io/dsi_nand_persist.cpp
  io/dsi_title_install.cpp
  io/dsi_nand_launch.cpp
  io/dsi_nand_synth.cpp
  io/dsi_user_sync.cpp
  io/dsi_sd_card.cpp
  io/dsi_font.cpp
  io/dsi_nwifi.cpp
)
# GCC < 9 keeps C++17 std::filesystem (io/dsi_*) in a separate library. PUBLIC,
# so every executable linking the core gets it, the tests included (#24).
if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND CMAKE_CXX_COMPILER_VERSION VERSION_LESS 9)
  target_link_libraries(dsperate_core PUBLIC stdc++fs)
endif()
target_include_directories(dsperate_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/..)

# The .symver in pow_compat.c only reaches the binary if this TU is kept out
# of LTO; see the file's comment.
set_source_files_properties(gpu/pow_compat.c PROPERTIES
  COMPILE_OPTIONS "-fno-lto")

# The vendored miniz DEFLATE cores (cart/miniz/README.md): inflate for the
# ZIP reader (the archive parsing in cart/zip.cpp is ours) and deflate for the
# PNG writer the frontend's auto-save thumbnail uses. miniz's own ZIP reader
# is not vendored. miniz.c is compiled without its zlib-style API, which
# leaves the CRC-32/Adler-32 and mz_free the PNG writer calls.
set_source_files_properties(cart/miniz/miniz_tinfl.c PROPERTIES
  COMPILE_DEFINITIONS "MINIZ_NO_DEFLATE_APIS;MINIZ_NO_STDIO;MINIZ_NO_TIME"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/cart/miniz")
set_source_files_properties(cart/miniz/miniz.c PROPERTIES
  COMPILE_DEFINITIONS "MINIZ_NO_ZLIB_APIS;MINIZ_NO_STDIO;MINIZ_NO_TIME"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/cart/miniz")
set_source_files_properties(cart/miniz/miniz_tdef.c PROPERTIES
  COMPILE_DEFINITIONS "MINIZ_NO_INFLATE_APIS;MINIZ_NO_STDIO;MINIZ_NO_TIME"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/cart/miniz")

if(DSPERATE_JIT)
  # The runtime is host-agnostic; the backend directory is the host's.
  target_sources(dsperate_core PRIVATE cpu/jit/runtime.cpp cpu/jit/bios_sha1.cpp)
  if(DSPERATE_HOST_AARCH64)
    target_sources(dsperate_core PRIVATE cpu/jit/a64/stubs.cpp cpu/jit/a64/translate.cpp)
  elseif(DSPERATE_HOST_ARM32)
    target_sources(dsperate_core PRIVATE cpu/jit/a32/stubs.cpp cpu/jit/a32/translate.cpp)
    target_compile_definitions(dsperate_core PUBLIC DSPERATE_JIT_A32=1)
  endif()
  target_compile_definitions(dsperate_core PUBLIC DSPERATE_JIT=1)
endif()
if(DSPERATE_NEON)
  target_sources(dsperate_core PRIVATE gpu/kernels_neon.cpp)
  target_compile_definitions(dsperate_core PUBLIC DSPERATE_NEON=1)
  # The kernels reach A64-only intrinsics through gpu/neon_compat.h; on an
  # ARMv7 host that header switches to bodies the A32 encoding can express.
  if(DSPERATE_HOST_ARM32)
    target_compile_definitions(dsperate_core PUBLIC DS_A32_SUBSET=1)
    message(STATUS "DSperate: NEON kernels restricted to the ARMv7-expressible subset")
  endif()
endif()

# DSperate's DSi system fonts are linked in with .incbin (io/dsi_font.cpp):
# the normal table, and China's and Korea's. DSPERATE_DSI_FONTS=OFF leaves them out.
if(DSPERATE_DSI_FONTS)
  set_property(SOURCE io/dsi_font.cpp APPEND PROPERTY COMPILE_DEFINITIONS
               DSPERATE_DSI_FONTS=1 DSPERATE_DSI_FONT_DIR="${CMAKE_CURRENT_SOURCE_DIR}/io/dsi_font")
  set_property(SOURCE io/dsi_font.cpp APPEND PROPERTY OBJECT_DEPENDS
               "${CMAKE_CURRENT_SOURCE_DIR}/io/dsi_font/TWLFontTable.dat"
               "${CMAKE_CURRENT_SOURCE_DIR}/io/dsi_font/TWLFontTable-cn.dat"
               "${CMAKE_CURRENT_SOURCE_DIR}/io/dsi_font/TWLFontTable-kr.dat")
endif()
# The analog controls database is linked in the same way (cheat/analog_db.cpp).
set_property(SOURCE cheat/analog_db.cpp APPEND PROPERTY COMPILE_DEFINITIONS
             DSPERATE_ANALOG_DB_DIR="${CMAKE_CURRENT_SOURCE_DIR}/cheat/analog_db")
set_property(SOURCE cheat/analog_db.cpp APPEND PROPERTY OBJECT_DEPENDS
             "${CMAKE_CURRENT_SOURCE_DIR}/cheat/analog_db/usrcheat-analog.dat")
# The Vulkan device layer behind the frontend's dma-buf import presenter
# (frontend/sdl/gpu_present.cpp). Opt-in at build time and at run time both:
# libvulkan is loaded with dlopen, so a build with this on still starts on a
# device with no driver -- Device::create returns null and the frontend
# presents on the CPU. 3D is always drawn on the CPU.
if(DSPERATE_PI4)
  target_sources(dsperate_core PRIVATE gpu/tex_upscale.cpp)
endif()
option(DSPERATE_VULKAN "Build the Vulkan dma-buf import presenter and the GPU 3D raster" ON)
# Always compiled: without the headers they are stubs that decline, so the
# renderer and the presenters build the same everywhere.
target_sources(dsperate_core PRIVATE gpu/vk/vk_device.cpp gpu/vk/vk_lean.cpp gpu/gpu_raster.cpp)
# The OpenGL ES 3.1 raster (gpu/gl/gl_lean.cpp): libEGL / libGLESv2 are
# dlopen'd and the GLSL ES sources linked in as text (gl_shaders.cpp), so it
# builds everywhere with no headers; Raster3D::create tries it after Vulkan.
option(DSPERATE_GLES "Build the OpenGL ES 3D raster (for devices without Vulkan)" ON)
if(DSPERATE_GLES)
  target_sources(dsperate_core PRIVATE gpu/gl/gl_api.cpp gpu/gl/gl_shaders.cpp gpu/gl/gl_lean.cpp)
  set_property(SOURCE gpu/gl/gl_shaders.cpp APPEND PROPERTY COMPILE_DEFINITIONS
               DSPERATE_GL_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/gpu/gl/shaders"
               DSPERATE_VK_DIR="${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk")
  file(GLOB DSPERATE_GL_GLSL "${CMAKE_CURRENT_SOURCE_DIR}/gpu/gl/shaders/*")
  set_property(SOURCE gpu/gl/gl_shaders.cpp APPEND PROPERTY OBJECT_DEPENDS ${DSPERATE_GL_GLSL}
               "${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/vk_layout.h" "${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/ds_shade.glsl" "${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/ds_crack.glsl")
  target_compile_definitions(dsperate_core PUBLIC DSPERATE_GLES=1)
  target_link_libraries(dsperate_core PUBLIC ${CMAKE_DL_LIBS})
else()
  target_sources(dsperate_core PRIVATE gpu/gl/gl_lean_stub.cpp)
endif()
if(DSPERATE_VULKAN)
  # The Vulkan headers are architecture-independent and nothing is linked
  # against (vk_device.cpp dlopens libvulkan on the device), so a cross build
  # may use the host's copy: without NO_CMAKE_FIND_ROOT_PATH the aarch64
  # toolchain looks only inside its sysroot and silently builds the handhelds
  # without the presenter.
  find_path(DSPERATE_VULKAN_INCLUDE vulkan/vulkan.h)
  if(NOT DSPERATE_VULKAN_INCLUDE AND CMAKE_CROSSCOMPILING)
    find_path(DSPERATE_VULKAN_INCLUDE vulkan/vulkan.h NO_CMAKE_FIND_ROOT_PATH)
  endif()
  if(DSPERATE_VULKAN_INCLUDE)
    target_sources(dsperate_core PRIVATE gpu/vk/vk_shaders.cpp)
    # GPU 3D raster (gpu-raster branch): SPIR-V is checked in and .incbin'd by
    # vk_shaders.cpp (no shader compiler needed at build time); re-link when a blob changes.
    set_property(SOURCE gpu/vk/vk_shaders.cpp APPEND PROPERTY COMPILE_DEFINITIONS
                 DSPERATE_VK_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/shaders")
    file(GLOB DSPERATE_VK_SPV "${CMAKE_CURRENT_SOURCE_DIR}/gpu/vk/shaders/*.spv")
    set_property(SOURCE gpu/vk/vk_shaders.cpp APPEND PROPERTY OBJECT_DEPENDS ${DSPERATE_VK_SPV})
    target_include_directories(dsperate_core PRIVATE ${DSPERATE_VULKAN_INCLUDE})
    target_compile_definitions(dsperate_core PUBLIC DSPERATE_VULKAN=1)
    # No link against libvulkan on purpose: vk_device.cpp dlopens it.
    message(STATUS "DSperate: Vulkan presenter and 3D raster enabled (headers at ${DSPERATE_VULKAN_INCLUDE})")
  else()
    set(DSPERATE_VULKAN OFF)
    message(STATUS "DSperate: Vulkan headers not found, Vulkan presenter disabled")
  endif()
endif()

# The vendored teakra (dsp/teakra, MIT; melonDS's copy, unchanged): the DSi's
# TeakLite II core. Its headers find one another through these directories,
# and it is not held to this project's warnings.
set_source_files_properties(dsp/teakra/src/ahbm.cpp dsp/teakra/src/apbp.cpp dsp/teakra/src/btdmp.cpp dsp/teakra/src/dma.cpp dsp/teakra/src/timer.cpp dsp/teakra/src/memory_interface.cpp dsp/teakra/src/mmio.cpp dsp/teakra/src/processor.cpp dsp/teakra/src/teakra.cpp PROPERTIES
  COMPILE_OPTIONS "-w"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/dsp/teakra/include;${CMAKE_CURRENT_SOURCE_DIR}/dsp/teakra/src")

# melonDS's high-level DSP programs (dsp/DSP_HLE, GPLv3; unchanged): not held to this project's warnings either.
set_source_files_properties(dsp/DSP_HLE/UcodeBase.cpp dsp/DSP_HLE/AACUcode.cpp dsp/DSP_HLE/G711Ucode.cpp dsp/DSP_HLE/GraphicsUcode.cpp
  PROPERTIES COMPILE_OPTIONS "-w")

# The vendored FAAD2 (dsp/faad2, GPL-2.0-or-later; release 2.11.2, the AAC-LC
# decoder alone: no SBR, parametric stereo, DRM, main/LTP/SSR profiles or
# error-resilient tools, and those sources are not in the tree). It decodes
# for the DSP's AAC program (the DSi Sound app).
set_source_files_properties(dsp/faad2/libfaad/bits.c dsp/faad2/libfaad/cfft.c dsp/faad2/libfaad/common.c dsp/faad2/libfaad/decoder.c dsp/faad2/libfaad/drc.c dsp/faad2/libfaad/error.c dsp/faad2/libfaad/filtbank.c dsp/faad2/libfaad/huffman.c dsp/faad2/libfaad/is.c dsp/faad2/libfaad/mdct.c dsp/faad2/libfaad/mp4.c dsp/faad2/libfaad/ms.c dsp/faad2/libfaad/output.c dsp/faad2/libfaad/pns.c dsp/faad2/libfaad/pulse.c dsp/faad2/libfaad/specrec.c dsp/faad2/libfaad/syntax.c dsp/faad2/libfaad/tns.c PROPERTIES
  COMPILE_OPTIONS "-w"
  COMPILE_DEFINITIONS "LC_ONLY_DECODER;DISABLE_SBR;PACKAGE_VERSION=\"2.11.2\";HAVE_STDINT_H;HAVE_INTTYPES_H;HAVE_STRING_H;HAVE_MEMCPY;HAVE_LRINTF"
  INCLUDE_DIRECTORIES "${CMAKE_CURRENT_SOURCE_DIR}/dsp/faad2/libfaad;${CMAKE_CURRENT_SOURCE_DIR}/dsp/faad2/include")
