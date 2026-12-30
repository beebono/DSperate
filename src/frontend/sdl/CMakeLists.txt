# SPDX-License-Identifier: GPL-3.0-or-later
add_executable(dsperate main.cpp save_file.cpp config.cpp features.cpp display.cpp audio.cpp input.cpp pad_faces.cpp menu.cpp ui_font.cpp settings.cpp lid.cpp host_battery.cpp power_key.cpp host_backlight.cpp host_leds.cpp volume_keys.cpp headphone_jack.cpp host_clock.cpp motion.cpp mic_alsa.cpp alsa_out.cpp loader_cart.cpp dmaheap.cpp
  display_drm.cpp display_disp.cpp display_fbdev.cpp)
# Required on older glibc toolchains where pthread symbols are not in libc.
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
target_link_libraries(dsperate PRIVATE dsperate_core dsperate_frontend_video dsperate_i18n ${SDL2_LIBRARIES} ${CMAKE_DL_LIBS} Threads::Threads)
# Restamped on every build; its own translation unit so a commit recompiles nothing else.
set(_ds_version_cpp ${CMAKE_CURRENT_BINARY_DIR}/version.cpp)
add_custom_target(dsperate_version
  COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_SOURCE_DIR} -DOUT=${_ds_version_cpp} -DDSPERATE_VERSION=${DSPERATE_VERSION} -P ${CMAKE_SOURCE_DIR}/cmake/version.cmake
  BYPRODUCTS ${_ds_version_cpp} VERBATIM)
target_sources(dsperate PRIVATE ${_ds_version_cpp})
add_dependencies(dsperate dsperate_version)
if(DSPERATE_LITE)
  target_compile_definitions(dsperate PRIVATE DSPERATE_LITE=1)
endif()
if(DSPERATE_CHEEVOS)
  target_link_libraries(dsperate PRIVATE dsperate_cheevos)
  target_compile_definitions(dsperate PRIVATE DSPERATE_CHEEVOS=1)
endif()
target_include_directories(dsperate PRIVATE ${SDL2_INCLUDE_DIRS} ${CMAKE_CURRENT_SOURCE_DIR}/../../..)
if(DSPERATE_WAYLAND)
  target_sources(dsperate PRIVATE display_wl.cpp wl_dyn.cpp wl/wayland-protocol.c wl/linux-dmabuf-v1.c wl/xdg-shell.c wl/presentation-time.c)
  target_compile_definitions(dsperate PRIVATE DSPERATE_WAYLAND=1)
  # Vendored protocol code marshals through dlopen'd pointers; force-include the macro layer, no linked wayland.
  set_source_files_properties(wl/wayland-protocol.c wl/linux-dmabuf-v1.c wl/xdg-shell.c wl/presentation-time.c PROPERTIES
    COMPILE_OPTIONS "-include;${CMAKE_CURRENT_SOURCE_DIR}/wl_dyn.h;-I${CMAKE_CURRENT_SOURCE_DIR}/wl")
else()
  target_sources(dsperate PRIVATE display_wl_stub.cpp)
endif()
if(DSPERATE_NET)
  target_link_libraries(dsperate PRIVATE dsperate_net)
  target_compile_definitions(dsperate PRIVATE DSPERATE_NET=1)
endif()
target_sources(dsperate PRIVATE gpu_present.cpp video/present_vk_import.cpp)
if(DSPERATE_VULKAN AND DSPERATE_VULKAN_INCLUDE)
  target_include_directories(dsperate PRIVATE ${DSPERATE_VULKAN_INCLUDE})
  set_property(SOURCE gpu_present.cpp APPEND PROPERTY COMPILE_DEFINITIONS
               DSPERATE_PRESENT_SHADER_DIR="${CMAKE_CURRENT_SOURCE_DIR}/shaders")
  set_property(SOURCE gpu_present.cpp APPEND PROPERTY OBJECT_DEPENDS
               "${CMAKE_CURRENT_SOURCE_DIR}/shaders/present_vert.spv" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/present_frag.spv")
  if(DSPERATE_PI4)
    set_property(SOURCE gpu_present.cpp APPEND PROPERTY OBJECT_DEPENDS
                 "${CMAKE_CURRENT_SOURCE_DIR}/shaders/present_v3d_vert.spv" "${CMAKE_CURRENT_SOURCE_DIR}/shaders/present_v3d_frag.spv")
  endif()
endif()
