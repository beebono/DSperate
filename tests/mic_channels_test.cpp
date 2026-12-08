// SPDX-License-Identifier: GPL-3.0-or-later
// The frontend's stereo-to-mono microphone fold: a side that carries only the
// ADC's noise is dropped, a microphone on both sides is averaged. Levels below
// are the RG DS Plus's, measured: the left channel's room floor about -47 dBFS
// (rms ~150 LSB), the right channel's ADC floor about -75 dBFS (rms ~6), both
// about -430 LSB off zero.
#include "frontend/sdl/mic_channels.h"
#include "check.h"

#include <cmath>
#include <cstdint>
#include <vector>

namespace {

using ds::s16;
using ds::sdl::MicChannels;
constexpr unsigned RATE = 32768;

struct Noise {   // deterministic, roughly Gaussian (sum of four uniforms), unit variance
  uint32_t s;
  explicit Noise(uint32_t seed) : s(seed) {}
  double next() {
    double a = 0;
    for (int i = 0; i < 4; ++i) { s = s * 1664525u + 1013904223u; a += (s >> 8) / double(1u << 24) - 0.5; }
    return a * std::sqrt(3.0);
  }
};

s16 clamp(double v) { return static_cast<s16>(v > 32767 ? 32767 : (v < -32768 ? -32768 : std::lround(v))); }

// `secs` of interleaved stereo: each side DC + noise of the given rms, plus an
// optional voice burst (a 300 Hz tone) on the left from `voice_at` for a second.
std::vector<s16> make(double secs, double dc_l, double rms_l, double dc_r, double rms_r,
                      uint32_t seed, double voice_at = -1, double voice_amp = 0, bool same = false) {
  Noise nl(seed), nr(seed * 7 + 1);
  const size_t n = static_cast<size_t>(secs * RATE);
  std::vector<s16> v(2 * n);
  for (size_t i = 0; i < n; ++i) {
    const double t = double(i) / RATE;
    double l = dc_l + rms_l * nl.next();
    if (voice_at >= 0 && t >= voice_at && t < voice_at + 1) l += voice_amp * std::sin(2 * M_PI * 300 * t);
    const double r = same ? l : dc_r + rms_r * nr.next();
    v[2 * i] = clamp(l);
    v[2 * i + 1] = clamp(r);
  }
  return v;
}

// Folds `in` in capture-sized pieces (1024 frames, as ALSA delivers on the device).
std::vector<s16> fold(MicChannels& m, const std::vector<s16>& in) {
  std::vector<s16> out;
  for (size_t f = 0; f < in.size() / 2; f += 1024) {
    const size_t k = std::min<size_t>(1024, in.size() / 2 - f);
    m.fold(in.data() + 2 * f, k, out);
  }
  CHECK(out.size() == in.size() / 2);
  return out;
}

// Out matches one side of `in` (or their average) over the last `secs`.
bool tail_is(const std::vector<s16>& in, const std::vector<s16>& out, int side, double secs) {
  const size_t n = out.size(), from = n - static_cast<size_t>(secs * RATE);
  for (size_t i = from; i < n; ++i) {
    const double want = side == 0 ? in[2 * i] : side == 1 ? in[2 * i + 1] : (in[2 * i] + in[2 * i + 1]) / 2.0;
    if (std::fabs(out[i] - want) > 0.51) return false;
  }
  return true;
}

void dead_right_is_dropped() {
  MicChannels m(RATE);
  const auto in = make(3, -430, 150, -420, 6, 1);
  const auto out = fold(m, in);
  CHECK(m.pick() == MicChannels::Pick::Left);
  CHECK(m.take_change());
  CHECK(!m.take_change());
  CHECK(m.gap_db() > 20);
  CHECK(tail_is(in, out, 0, 1.5));
}

void dead_left_is_dropped() {
  MicChannels m(RATE);
  const auto in = make(3, -12, 6, -430, 150, 2);
  fold(m, in);
  CHECK(m.pick() == MicChannels::Pick::Right);
}

void mono_duplicated_is_averaged() {   // ALSA's plug on a mono device: both sides the same
  MicChannels m(RATE);
  const auto in = make(3, -430, 150, 0, 0, 3, -1, 0, true);
  const auto out = fold(m, in);
  CHECK(m.pick() == MicChannels::Pick::Both);
  CHECK(!m.take_change());
  CHECK(tail_is(in, out, 2, 3.0));
}

void two_live_sides_are_averaged() {   // a headset, or a real stereo pair, a few dB apart
  MicChannels m(RATE);
  const auto in = make(3, -400, 150, -380, 100, 4);
  fold(m, in);
  CHECK(m.pick() == MicChannels::Pick::Both);
}

void digital_silence_decides_nothing() {
  MicChannels m(RATE);
  const std::vector<s16> in(2 * 3 * RATE, 0);
  fold(m, in);
  CHECK(m.pick() == MicChannels::Pick::Both);
}

void a_voice_does_not_move_the_pick() {   // speech on the live side only widens the gap
  MicChannels m(RATE);
  const auto in = make(4, -430, 150, -420, 6, 5, 1.5, 12000);
  const auto out = fold(m, in);
  CHECK(m.pick() == MicChannels::Pick::Left);
  CHECK(tail_is(in, out, 0, 2.5));
}

void the_pick_holds_with_hysteresis() {
  MicChannels m(RATE);
  fold(m, make(3, -430, 150, -420, 6, 6));
  CHECK(m.pick() == MicChannels::Pick::Left);
  m.take_change();
  fold(m, make(2, -430, 150, -420, 150 / 2.5, 7));   // ~8 dB apart: under DEAD_DB, over KEEP_DB
  CHECK(m.pick() == MicChannels::Pick::Left);
  CHECK(!m.take_change());
  fold(m, make(2, -430, 150, -420, 120, 8));         // ~2 dB apart: both live
  CHECK(m.pick() == MicChannels::Pick::Both);
  CHECK(m.take_change());
}

void a_change_fades() {   // no jump bigger than the signal's own when the pick changes
  MicChannels m(RATE);
  const auto in = make(3, 0, 150, 0, 6, 9);
  const auto out = fold(m, in);
  CHECK(m.pick() == MicChannels::Pick::Left);
  int worst = 0, worst_in = 0;
  for (size_t i = 1; i < out.size(); ++i) {
    worst = std::max(worst, std::abs(out[i] - out[i - 1]));
    worst_in = std::max(worst_in, std::abs(in[2 * i] - in[2 * i - 2]));
  }
  CHECK(worst <= worst_in);
}

}  // namespace

int main() {
  dead_right_is_dropped();
  dead_left_is_dropped();
  mono_duplicated_is_averaged();
  two_live_sides_are_averaged();
  digital_silence_decides_nothing();
  a_voice_does_not_move_the_pick();
  the_pick_holds_with_hysteresis();
  a_change_fades();
  std::puts("mic_channels: ok");
  return 0;
}
