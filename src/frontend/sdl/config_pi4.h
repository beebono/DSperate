// SPDX-License-Identifier: GPL-3.0-or-later
// What DSPERATE_PI4 adds to the settings file a first run writes. The text itself (Config::write_default) stays the
// original's and is added to here by the lines it goes beside: a raw string takes no #if.
#pragma once
#include <string>

namespace ds::sdl::pi4 {

// Puts the additions in `text`. False: a line they go beside is no longer there (config_test.cpp), and those are left out.
inline bool default_settings(std::string& text) {
  bool all = true;
  const auto after = [&](const char* from, const char* mark, const char* add) {   // the first `mark` from `from` on
    size_t at = text.find(from);
    if (at != std::string::npos) at = text.find(mark, at);
    if (at == std::string::npos) { all = false; return; }
    text.insert(at + std::string(mark).size(), add);
  };
  after("\n# layout = ", "| dominant_h", " | side");
  after("\n# layout_cycle = ", ",dominant_h", ",side");
  if (const size_t at = text.find("the menu's SAVE TO row"); at != std::string::npos) text.replace(at, 22, "the menu: \"only this game\"");
  else all = false;
  const size_t colour = text.find("\n# colour = off");   // [video]'s: [firmware] has a colour too
  if (colour == std::string::npos) return false;
  text.insert(colour + 1,
R"(# gpu3d_textures = 1            # above 1x, the 3D's textures redrawn at up to 2 or 4 times their size, any game's:
                                # edges followed, gradients smoothed. Each is made once, on a thread of
                                # its own, and kept in memory; until then the game's own shows. The
                                # Vulkan raster on Broadcom's V3D (Raspberry Pi 4) alone
# filter_2d = off               # the 2D art's steps smoothed as the frame is shown, any game's: off | light (45 degree
                                # edges) | strong (flatter slopes too). The 3D keeps its own picture. Or, instead of
                                # that, the look of a screen over the whole picture: lcd_grid (a dark line round each
                                # pixel) | ds_lite (its three-colour stripes and its colours; heavier) | crt_pi (a flat
                                # television's soft lines) | crt_ultra (its beams, mask and glow; heavier). It stands
                                # in for grid, seam and linear. Vulkan present on Broadcom's V3D (Raspberry Pi 4) alone
)");
  return all;
}

} // namespace ds::sdl::pi4
