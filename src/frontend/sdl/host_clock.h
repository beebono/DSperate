// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once

#include "core/types.h"

#include <string>

namespace ds::sdl {

// Moves the handheld's own clock by `seconds`: the system clock, then the
// hardware RTC (/dev/rtc0, in UTC as Linux keeps it) so the time survives a
// power-off. Under OSperate a clock set on the console is the handheld's
// clock (emu.rtc_system_clock). False with `err` set if the system clock
// could not be set (not root); a missing or refusing RTC only warns.
bool shift_system_clock(s64 seconds, std::string& err);

} // namespace ds::sdl
