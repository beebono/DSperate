// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once

#include "core/types.h"

namespace ds::sdl {

enum class PowerPress { None, Short, Long };

// What the key's events mean, apart from the device: Short on a release
// before kLongMs, Long once when a hold reaches it. After a wake nothing
// counts until the key is up and kSettleMs have passed, so the press that
// woke the handheld (and its release) is not taken for a new one.
struct PowerKeyState {
  static constexpr u64 kLongMs = 2000;
  static constexpr u64 kSettleMs = 1000;

  bool down = false, long_sent = false, ignoring = false;
  u64 down_at = 0, ignore_until = 0;

  PowerPress event(bool pressed, u64 now_ms);   // a KEY_POWER press (true) or release
  PowerPress tick(u64 now_ms);                  // no event: a hold reaching kLongMs
  void ignore_until_release(u64 now_ms) { ignoring = true; ignore_until = now_ms + kSettleMs; long_sent = false; }
};

// The handheld's own power key: evdev KEY_POWER on a device that is neither
// a keyboard nor a pad (the RG DS Plus's "rk805 pwrkey"). Read only under
// OSperate's supervisor; anywhere else the system owns it.
class PowerKey {
public:
  bool open();
  void close();
  PowerPress poll(u64 now_ms);   // once a frame
  void ignore_until_release(u64 now_ms);
  bool is_open() const { return fd_ >= 0; }

private:
  int fd_ = -1;
  PowerKeyState st_;
};

} // namespace ds::sdl
