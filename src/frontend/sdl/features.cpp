// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "frontend/sdl/features.h"

#include "frontend/sdl/config.h"
#include "frontend/sdl/settings.h"

#include <cstdio>
#include <string>

namespace ds::sdl::feat {

namespace {
// What Lite pins, and to what: the value each key has when its feature is off. A key here is also a menu row
// Lite hides.
constexpr struct { const char* key; const char* value; } kPins[] = {
  {"emu.frameskip", "0"}, {"emu.frameskip_mode", "adaptive"}, {"emu.limiter", "auto"}, {"emu.speed", "100"},
  {"emu.fast_forward", "false"}, {"emu.ff_speed", "0"}, {"emu.ff_skip", "3"}, {"emu.boot_fast", "off"},
  {"emu.autosave", "false"}, {"emu.autoload", "false"}, {"emu.autosave_png", "false"},
  {"audio.hw_filter", "false"},
  {"emu.save_file", "auto"},   // whichever of a game's save files is there (an imported one too); no choice of type
  {"video.integer_scale", "off"}, {"video.linear", "false"}, {"video.lcd_grid", "0"}, {"video.seam", "dark"},
  {"video.chunky", "false"}, {"video.chunky_cell", "auto"}, {"video.colour", "off"}, {"video.small_screen_fx", "true"},
#if DSPERATE_PI4
  {"video.gpu3d_scale", "1"}, {"video.gpu3d_textures", "1"}, {"video.filter_2d", "off"}, {"video.fps", "false"}, {"video.layout_cycle", "vertical,horizontal,single"},
#else
  {"video.gpu3d_scale", "1"}, {"video.fps", "false"}, {"video.layout_cycle", "vertical,horizontal,single"},
#endif
  {"video.pip_corner", "br"}, {"video.pip_scale", "0.33"}, {"video.pip_alpha", "1.0"}, {"video.pip_touch_hold", "60"},
  {"video.dominant_ratio", "auto"}, {"video.dominant_threshold", "0.25"},
  {"pad.analog", "off"},
  {"cheevos.enabled", "false"},
};
// Lite's own defaults, for a key the files leave unset: the DS's anti-aliasing as the DS does it, on the GPU
// (the lighter raster on the RG DS Plus: notes/perf/LITE-POWER-BASELINE.md).
constexpr struct { const char* key; const char* value; } kDefaults[] = {
  {"video.aa", "ds"}, {"video.gpu3d", "true"},
};
}

void apply(const Config& global, bool force) {
  const std::string profile = global.str("ui.profile", "full");
  if (profile != "full" && profile != "lite") std::fprintf(stderr, "ui.profile = %s: not full or lite; taken as full\n", profile.c_str());
  set_lite(force || profile == "lite");
  if (!lite()) return;
  // A layout Lite does not have, in the file: the plain one.
  const std::string layout = global.str("video.layout", "vertical");
  if (layout == "pip" || layout.compare(0, 8, "dominant") == 0) Config::pin("video.layout", "vertical");
  detail::g_pause_menu = global.flag("ui.pause_menu", true);
  for (const auto& p : kPins) Config::pin(p.key, p.value);
  for (const auto& d : kDefaults) Config::set_default(d.key, d.value);
}

bool hidden(const Setting& s) {
  if (!lite() || !s.key) return false;
  for (const auto& p : kPins) if (!std::strcmp(p.key, s.key)) return true;
  // The rows that are one key each in the file's lists, or belong to a feature without a key of its own.
  return !std::strncmp(s.key, kLayoutCyclePrefix, std::strlen(kLayoutCyclePrefix)) || !std::strncmp(s.key, "pad.analog", 10);
}

} // namespace ds::sdl::feat
