// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once

#include <string>
#include <vector>

namespace ds::sdl {

// The panels' own backlights, from /sys/class/backlight, for when DSperate
// runs them (emu.host_backlight; under OSperate nothing else does). Ordered
// by the display controller each one's panel hangs off (the device tree's
// panel `backlight` phandles, controllers by address), which is the order
// KMS numbers their connectors in: on the RG DS Plus, backlight0 on DSI-1,
// the lower panel. Without that, by name.
class HostBacklight {
public:
  bool open();   // false: none that can be written
  void close();  // every panel lit again; the level put back as found if `restore_level`
  int count() const { return static_cast<int>(lights_.size()); }
  void set_level(int level);                // 1-5, every panel
  void set_power(int index, bool on);       // one panel, in the order above
  bool restore_level = false;

private:
  struct Light { std::string dir; int max = 0; int found = -1; bool on = true; };
  std::vector<Light> lights_;
};

// Pure halves, for tests.
namespace host_backlight {
// Level 1-5 as a raw value out of `max`: even steps in perceived brightness
// from 30% to full, on a raw PWM duty (light out, so gamma 2.2), never 0.
int raw_for_level(int level, int max);
// "/proc/device-tree/dsi@fe070000/panel@0" -> its controller's address, for ordering; -1 if none.
long long controller_address(const std::string& panel_path);
}

} // namespace ds::sdl
