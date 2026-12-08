// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
#include "core/types.h"

#include <cmath>
#include <cstddef>
#include <vector>

namespace ds::sdl {

// Folds a stereo capture into the DS's one microphone channel. Handhelds wire a
// single microphone to one side of a stereo codec: on the RG DS Plus the left
// channel carries the room (about -45 dBFS in a quiet room) and the right only
// the ADC's own noise (about -75 dBFS). Averaging the two halves the
// microphone and adds the dead side's noise. So each channel's level is
// tracked (after its DC offset is taken out): when one stays more than DEAD_DB
// below the other for DECIDE_S, the live one is used alone (until the gap falls
// under KEEP_DB for as long); otherwise, as with
// a mono device duplicated by ALSA's plug or a headset on both sides, the two
// are averaged. The weights move over FADE samples, so a change does not click.
class MicChannels {
public:
  enum class Pick { Both, Left, Right };

  static constexpr double DEAD_DB = 12.0;      // a channel this far below the other carries no microphone
  static constexpr double KEEP_DB = 6.0;       // the gap a pick of one channel holds down to
  static constexpr double DECIDE_S = 0.5;      // how long a new pick must hold before it is taken
  static constexpr double LEVEL_S = 0.25;      // time constant of the level tracking
  static constexpr double DC_HZ = 5.0;         // corner of the DC tracking, below any voice
  static constexpr double SILENT = 1.0;        // mean square (LSB^2) under which a channel is digital silence
  static constexpr int FADE = 256;             // samples a change of pick fades over

  explicit MicChannels(u32 rate) : rate_(rate ? rate : 32768) { reset(); }

  void reset() {
    dc_[0] = dc_[1] = 0; level_[0] = level_[1] = 0; seen_ = 0;
    pick_ = cand_ = Pick::Both; held_ = 0; changed_ = false;
    w_[0] = w_[1] = 0.5;
  }

  // `in`: n interleaved stereo frames. Appends n mono samples to `out`.
  void fold(const s16* in, size_t n, std::vector<s16>& out) {
    const double dc_k = 1.0 - std::exp(-2.0 * M_PI * DC_HZ / rate_);
    const double lv_k = 1.0 / (LEVEL_S * rate_);
    const double step = 1.0 / FADE;
    const size_t decide = static_cast<size_t>(DECIDE_S * rate_);
    for (size_t i = 0; i < n; ++i) {
      const double l = in[2 * i], r = in[2 * i + 1];
      dc_[0] += (l - dc_[0]) * dc_k;
      dc_[1] += (r - dc_[1]) * dc_k;
      const double al = l - dc_[0], ar = r - dc_[1];
      level_[0] += (al * al - level_[0]) * lv_k;
      level_[1] += (ar * ar - level_[1]) * lv_k;
      if (seen_ < decide) ++seen_;   // the DC and level trackers settle first
      else judge(decide);
      const double tl = pick_ == Pick::Both ? 0.5 : (pick_ == Pick::Left ? 1.0 : 0.0);
      w_[0] += std::fmax(-step, std::fmin(step, tl - w_[0]));
      w_[1] = 1.0 - w_[0];
      const double y = w_[0] * l + w_[1] * r;
      out.push_back(static_cast<s16>(y > 32767 ? 32767 : (y < -32768 ? -32768 : std::lround(y))));
    }
  }

  Pick pick() const { return pick_; }
  // The level gap between the channels, in dB (positive: left louder).
  double gap_db() const { return 10.0 * std::log10((level_[0] + SILENT) / (level_[1] + SILENT)); }
  // True once after each change of pick, for a log line.
  bool take_change() { const bool c = changed_; changed_ = false; return c; }

private:
  void judge(size_t decide) {
    const double gap = gap_db();
    Pick want = Pick::Both;
    // Both digital silence (a muted or idle device) says nothing about the wiring.
    if (level_[0] > SILENT || level_[1] > SILENT) {
      const double left_at = pick_ == Pick::Left ? KEEP_DB : DEAD_DB;
      const double right_at = pick_ == Pick::Right ? KEEP_DB : DEAD_DB;
      if (gap > left_at) want = Pick::Left;
      else if (gap < -right_at) want = Pick::Right;
    }
    if (want == pick_) { cand_ = want; held_ = 0; return; }
    if (want != cand_) { cand_ = want; held_ = 0; }
    if (++held_ >= decide) { pick_ = want; held_ = 0; changed_ = true; }
  }

  double rate_;
  double dc_[2], level_[2], w_[2];
  size_t seen_, held_;
  Pick pick_, cand_;
  bool changed_;
};

} // namespace ds::sdl
