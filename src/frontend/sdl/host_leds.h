// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once

#include <string>

namespace ds::sdl {

// The handheld's power LED as the console's (emu.host_leds; under OSperate nothing else runs it): green while
// the console's battery is fine, red blinking once the console reads its battery as low (the DS power chip's
// battery-low bit, set below the console's own threshold from the host battery). A green "*:power" LED and a
// red one from /sys/class/leds; the charge LED is the kernel's (its battery-charging trigger), as a DS's is the
// hardware's. A blink cannot run through a suspend: the red is steady while the handheld sleeps.
class HostLeds {
public:
  bool open();                // false: no green power LED and red one to run
  void close();               // green on, red off: as the handheld boots
  void set_low(bool low);     // once a frame; writes only on a change
  void before_sleep();        // a blinking red made steady
  void after_sleep();         // the blink again, if low
  enum class State { Green, RedBlink, RedSteady };

private:
  void apply(State s);
  std::string green_, red_;
  int green_max_ = 1, red_max_ = 1;
  bool low_ = false, known_ = false;
};

namespace host_leds {
HostLeds::State state_for(bool low, bool asleep);   // pure, for tests
}

} // namespace ds::sdl
