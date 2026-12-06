// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once

#include "core/types.h"

namespace ds::sdl {

// What the keys' events mean, apart from the device: a step for each press,
// and while one is held, a step every kRepeatMs from kDelayMs on (the
// kernel's own autorepeat is ignored: it runs at 30 a second).
struct VolumeKeysState {
  static constexpr u64 kDelayMs = 400;
  static constexpr u64 kRepeatMs = 120;

  int held = 0;   // +1 up, -1 down, 0 none
  u64 next_at = 0;

  int event(bool up, bool pressed, u64 now_ms);   // a press or release: the steps it makes
  int tick(u64 now_ms);                           // a hold's steps
};

// The handheld's volume keys: evdev KEY_VOLUMEUP/KEY_VOLUMEDOWN on a device
// that is neither a keyboard nor a pad (the RG DS Plus's gpio-keys-volume).
// Read only under OSperate's supervisor; anywhere else the system owns them.
class VolumeKeys {
public:
  bool open();
  void close();
  int poll(u64 now_ms);   // once a frame: steps up (positive) or down
  bool is_open() const { return fd_ >= 0; }

private:
  int fd_ = -1;
  VolumeKeysState st_;
};

// The console's volume, 0-31 (a DSi's 32 steps), as a Q16 gain: even steps of
// 1.25 dB from full at 31 down to -37.5 dB at 1, and silence at 0.
u32 console_gain_q16(int level);

} // namespace ds::sdl
