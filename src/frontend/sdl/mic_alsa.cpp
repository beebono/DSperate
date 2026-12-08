// SPDX-License-Identifier: GPL-3.0-or-later
#include "mic_alsa.h"

#include <cerrno>
#include <cmath>
#include <cstdio>
#ifdef __linux__
#include <dlfcn.h>
#endif

namespace ds::sdl {

bool MicAlsa::open(u32 rate, const char* device) {
#ifdef __linux__
  const char* dev = device && *device ? device : "plughw:0,0";
  lib_ = dlopen("libasound.so.2", RTLD_NOW);
  if (!lib_) return false;
  auto sym = [&](const char* n) { return dlsym(lib_, n); };
  auto pcm_open = reinterpret_cast<int (*)(void**, const char*, int, int)>(sym("snd_pcm_open"));
  auto strerr = reinterpret_cast<const char* (*)(int)>(sym("snd_strerror"));
  using Hw = void*;
  auto hw_malloc = reinterpret_cast<int (*)(Hw*)>(sym("snd_pcm_hw_params_malloc"));
  auto hw_free = reinterpret_cast<void (*)(Hw)>(sym("snd_pcm_hw_params_free"));
  auto hw_any = reinterpret_cast<int (*)(void*, Hw)>(sym("snd_pcm_hw_params_any"));
  auto hw_access = reinterpret_cast<int (*)(void*, Hw, int)>(sym("snd_pcm_hw_params_set_access"));
  auto hw_format = reinterpret_cast<int (*)(void*, Hw, int)>(sym("snd_pcm_hw_params_set_format"));
  auto hw_channels = reinterpret_cast<int (*)(void*, Hw, unsigned)>(sym("snd_pcm_hw_params_set_channels"));
  auto hw_resample = reinterpret_cast<int (*)(void*, Hw, unsigned)>(sym("snd_pcm_hw_params_set_rate_resample"));
  auto hw_rate = reinterpret_cast<int (*)(void*, Hw, unsigned*, int*)>(sym("snd_pcm_hw_params_set_rate_near"));
  auto hw_buffer = reinterpret_cast<int (*)(void*, Hw, unsigned*, int*)>(sym("snd_pcm_hw_params_set_buffer_time_near"));
  auto hw_period = reinterpret_cast<int (*)(void*, Hw, unsigned*, int*)>(sym("snd_pcm_hw_params_set_period_time_near"));
  auto hw_apply = reinterpret_cast<int (*)(void*, Hw)>(sym("snd_pcm_hw_params"));
  readi_ = reinterpret_cast<long (*)(void*, void*, unsigned long)>(sym("snd_pcm_readi"));
  recover_ = reinterpret_cast<int (*)(void*, int, int)>(sym("snd_pcm_recover"));
  close_ = reinterpret_cast<int (*)(void*)>(sym("snd_pcm_close"));
  if (!hw_malloc || !hw_free || !hw_any || !hw_access || !hw_format || !hw_channels || !hw_resample || !hw_rate ||
      !hw_buffer || !hw_period || !hw_apply || !readi_ || !recover_ || !close_) { close(); return false; }
  // args: SND_PCM_STREAM_CAPTURE, SND_PCM_NONBLOCK
  int err = pcm_open(&pcm_, dev, 1, 1);
  if (err < 0) { std::fprintf(stderr, "mic: alsa %s: %s\n", dev, strerr ? strerr(err) : "?"); pcm_ = nullptr; close(); return false; }
  // S16_LE, interleaved, resampled to exactly `rate`. A long buffer, so a stall
  // of the emulation thread (a save written to the card, a slow frame) is read
  // late instead of overrunning, which throws the whole buffer away; a short
  // period, so what is captured is readable soon. Stereo first, so a
  // microphone wired to one side is not averaged with the other.
  unsigned buffer_us = BUFFER_US, period_us = PERIOD_US;
  auto configure = [&](unsigned ch) {
    Hw hw = nullptr;
    if (int e = hw_malloc(&hw); e < 0) return e;
    unsigned r = rate; int dir = 0;
    buffer_us = BUFFER_US; period_us = PERIOD_US;
    int e = hw_any(pcm_, hw);
    if (e >= 0) e = hw_access(pcm_, hw, 3);          // SND_PCM_ACCESS_RW_INTERLEAVED
    if (e >= 0) e = hw_format(pcm_, hw, 2);          // SND_PCM_FORMAT_S16_LE
    if (e >= 0) e = hw_channels(pcm_, hw, ch);
    if (e >= 0) e = hw_resample(pcm_, hw, 1);
    if (e >= 0) e = hw_rate(pcm_, hw, &r, &dir);
    if (e >= 0 && r != rate) e = -EINVAL;            // the core reads at exactly `rate`
    if (e >= 0) e = hw_buffer(pcm_, hw, &buffer_us, &dir);
    if (e >= 0) e = hw_period(pcm_, hw, &period_us, &dir);
    if (e >= 0) e = hw_apply(pcm_, hw);
    hw_free(hw);
    return e;
  };
  channels_ = 2;
  err = configure(channels_);
  if (err < 0) { channels_ = 1; err = configure(channels_); }
  if (err < 0) {
    std::fprintf(stderr, "mic: alsa %s: %s\n", dev, strerr ? strerr(err) : "?");
    rejected_ = true;   // device exists but busy/restricted; don't let SDL retry it
    close();
    return false;
  }
  xruns_ = 0;
  fold_ = MicChannels(rate);
  std::fprintf(stderr, "mic: alsa %s, %s, buffer %u ms, period %u ms\n", dev, channels_ == 2 ? "stereo" : "mono",
               buffer_us / 1000, period_us / 1000);
  return true;
#else
  (void)rate;
  return false;
#endif
}

void MicAlsa::close() {
#ifdef __linux__
  if (pcm_ && close_) close_(pcm_);
  pcm_ = nullptr;
  // not dlclose'd: SDL's ALSA backend may hold the same library
  lib_ = nullptr;
#endif
}

void MicAlsa::capture(std::vector<s16>& out) {
  out.clear();
  if (!pcm_) return;
  s16 buf[2 * 1024];
  for (int rounds = 0; rounds < 8; ++rounds) {     // ~0.25s a call; the rest is read next frame
    long n = readi_(pcm_, buf, 1024);
    if (n == -EAGAIN) break;
    if (n < 0) {
      if (n == -EPIPE) ++xruns_;   // an overrun: ALSA dropped what it held
      if (recover_(pcm_, static_cast<int>(n), 1) < 0) break;
      continue;
    }
    if (n == 0) break;
    if (channels_ == 1) out.insert(out.end(), buf, buf + n);
    else fold_.fold(buf, static_cast<size_t>(n), out);
  }
  if (channels_ == 2 && fold_.take_change()) {
    const auto p = fold_.pick();
    std::fprintf(stderr, "mic: %s (channels %.0f dB apart)\n",
                 p == MicChannels::Pick::Both ? "both channels" : (p == MicChannels::Pick::Left ? "left channel only" : "right channel only"),
                 std::fabs(fold_.gap_db()));
  }
}

} // namespace ds::sdl
