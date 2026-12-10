// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
#include "core/types.h"

#include <cstddef>

namespace ds::sdl {

// Sound output straight to an ALSA PCM, written from the emulation thread:
// the device's own ring buffer is the queue, so there is no audio thread at
// all. SDL's ALSA driver keeps one that, where a PCM opened non-blocking
// stays so (the RG DS Plus under dsOS: snd_pcm_nonblock(pcm, 0) changes
// nothing), sleeps a millisecond and tries again for as long as the buffer is
// full: ~870 wake-ups a second and 1 ms of CPU a frame for a queue the device
// could hold itself. libasound is dlopen'd; where open() fails SDL's device is
// used.
class AlsaOut {
public:
  // The ring buffer asked for: room for the deepest queue the controller is
  // allowed (Audio::MAX_MS) and the frames that may sit over it.
  static constexpr unsigned BUFFER_US = 700000;
  static constexpr unsigned PERIOD_US = 40000;    // only how often the driver interrupts; nothing waits on it

  bool open(const char* device, u32 rate);   // null/empty device: "default"
  void close();
  bool active() const { return pcm_ != nullptr; }
  u32  rate() const { return rate_; }
  u32  period_frames() const { return period_; }
  u32  buffer_frames() const { return buffer_; }

  // Frames written and not yet played. An underrun is recovered here and
  // reads as 0, with `ran_dry` set.
  u32  queued(bool* ran_dry = nullptr);
  // Writes what fits; the rest is dropped (the caller's depth logic keeps the
  // buffer far from full). False once the device is gone.
  bool write(const s16* frames, size_t n);
  bool silence(size_t n);
  void flush();               // drop what is queued; the next write starts the stream again

private:
  void* lib_ = nullptr;
  void* pcm_ = nullptr;
  u32 rate_ = 0, period_ = 0, buffer_ = 0;
  bool gone_ = false;
  long (*writei_)(void*, const void*, unsigned long) = nullptr;
  int  (*delay_)(void*, long*) = nullptr;
  int  (*recover_)(void*, int, int) = nullptr;
  int  (*drop_)(void*) = nullptr;
  int  (*prepare_)(void*) = nullptr;
  int  (*close_)(void*) = nullptr;
};

} // namespace ds::sdl
