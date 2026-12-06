// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once

#include "core/types.h"

namespace ds::sdl {

// What the jack's switch events mean, apart from the device: the plug's
// state once it has held still kSettleMs (a plug going in makes and breaks
// the contact a few times), and whether that is news.
struct HeadphoneJackState {
  static constexpr u64 kSettleMs = 250;

  bool settled = false;    // the state outputs follow
  bool raw = false;        // the last state the switch reported
  u64 changed_at = 0;      // when it did

  void reset(bool in) { settled = raw = in; changed_at = 0; }
  void event(bool in, u64 now_ms);
  bool tick(u64 now_ms);   // true when the settled state changes
};

// The handheld's headphone jack: the evdev switch (SW_HEADPHONE_INSERT) an
// ASoC sound card makes for it ("rk817_hp Headphones" on the RG DS Plus).
// A switch on a game pad (a controller's headset jack) is left alone.
class HeadphoneJack {
public:
  bool open();
  void close();
  bool is_open() const { return fd_ >= 0; }
  bool plugged() const { return st_.settled; }
  bool poll(u64 now_ms);   // once a frame: true when plugged() changed

private:
  int fd_ = -1;
  HeadphoneJackState st_;
};

} // namespace ds::sdl
