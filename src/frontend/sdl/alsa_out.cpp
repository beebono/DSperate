// SPDX-License-Identifier: GPL-3.0-or-later
#include "alsa_out.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#ifdef __linux__
#include <dlfcn.h>
#endif

namespace ds::sdl {

bool AlsaOut::open(const char* device, u32 rate) {
#ifdef __linux__
  const char* dev = device && *device ? device : "default";
  gone_ = false;
  lib_ = dlopen("libasound.so.2", RTLD_NOW);
  if (!lib_) return false;
  auto sym = [&](const char* n) { return dlsym(lib_, n); };
  auto pcm_open = reinterpret_cast<int (*)(void**, const char*, int, int)>(sym("snd_pcm_open"));
  auto strerr = reinterpret_cast<const char* (*)(int)>(sym("snd_strerror"));
  using P = void*;
  auto hw_malloc = reinterpret_cast<int (*)(P*)>(sym("snd_pcm_hw_params_malloc"));
  auto hw_free = reinterpret_cast<void (*)(P)>(sym("snd_pcm_hw_params_free"));
  auto hw_any = reinterpret_cast<int (*)(void*, P)>(sym("snd_pcm_hw_params_any"));
  auto hw_access = reinterpret_cast<int (*)(void*, P, int)>(sym("snd_pcm_hw_params_set_access"));
  auto hw_format = reinterpret_cast<int (*)(void*, P, int)>(sym("snd_pcm_hw_params_set_format"));
  auto hw_channels = reinterpret_cast<int (*)(void*, P, unsigned)>(sym("snd_pcm_hw_params_set_channels"));
  auto hw_rate = reinterpret_cast<int (*)(void*, P, unsigned*, int*)>(sym("snd_pcm_hw_params_set_rate_near"));
  auto hw_buffer = reinterpret_cast<int (*)(void*, P, unsigned*, int*)>(sym("snd_pcm_hw_params_set_buffer_time_near"));
  auto hw_period = reinterpret_cast<int (*)(void*, P, unsigned*, int*)>(sym("snd_pcm_hw_params_set_period_time_near"));
  auto hw_apply = reinterpret_cast<int (*)(void*, P)>(sym("snd_pcm_hw_params"));
  auto hw_get_buffer = reinterpret_cast<int (*)(P, unsigned long*)>(sym("snd_pcm_hw_params_get_buffer_size"));
  auto hw_get_period = reinterpret_cast<int (*)(P, unsigned long*, int*)>(sym("snd_pcm_hw_params_get_period_size"));
  auto sw_malloc = reinterpret_cast<int (*)(P*)>(sym("snd_pcm_sw_params_malloc"));
  auto sw_free = reinterpret_cast<void (*)(P)>(sym("snd_pcm_sw_params_free"));
  auto sw_current = reinterpret_cast<int (*)(void*, P)>(sym("snd_pcm_sw_params_current"));
  auto sw_start = reinterpret_cast<int (*)(void*, P, unsigned long)>(sym("snd_pcm_sw_params_set_start_threshold"));
  auto sw_apply = reinterpret_cast<int (*)(void*, P)>(sym("snd_pcm_sw_params"));
  writei_ = reinterpret_cast<long (*)(void*, const void*, unsigned long)>(sym("snd_pcm_writei"));
  delay_ = reinterpret_cast<int (*)(void*, long*)>(sym("snd_pcm_delay"));
  recover_ = reinterpret_cast<int (*)(void*, int, int)>(sym("snd_pcm_recover"));
  drop_ = reinterpret_cast<int (*)(void*)>(sym("snd_pcm_drop"));
  prepare_ = reinterpret_cast<int (*)(void*)>(sym("snd_pcm_prepare"));
  close_ = reinterpret_cast<int (*)(void*)>(sym("snd_pcm_close"));
  if (!pcm_open || !hw_malloc || !hw_free || !hw_any || !hw_access || !hw_format || !hw_channels || !hw_rate || !hw_buffer ||
      !hw_period || !hw_apply || !hw_get_buffer || !hw_get_period || !sw_malloc || !sw_free || !sw_current || !sw_start ||
      !sw_apply || !writei_ || !delay_ || !recover_ || !drop_ || !prepare_ || !close_) { close(); return false; }
  // args: SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK: a write never waits.
  int err = pcm_open(&pcm_, dev, 0, 1);
  if (err < 0) { std::fprintf(stderr, "audio: alsa %s: %s\n", dev, strerr ? strerr(err) : "?"); pcm_ = nullptr; close(); return false; }
  P hw = nullptr;
  unsigned r = rate, buffer_us = BUFFER_US, period_us = PERIOD_US;
  unsigned long buffer = 0, period = 0;
  int dir = 0;
  err = hw_malloc(&hw);
  if (err >= 0) {
    err = hw_any(pcm_, hw);
    if (err >= 0) err = hw_access(pcm_, hw, 3);       // SND_PCM_ACCESS_RW_INTERLEAVED
    if (err >= 0) err = hw_format(pcm_, hw, 2);       // SND_PCM_FORMAT_S16_LE
    if (err >= 0) err = hw_channels(pcm_, hw, 2);
    if (err >= 0) err = hw_rate(pcm_, hw, &r, &dir);
    if (err >= 0) err = hw_buffer(pcm_, hw, &buffer_us, &dir);
    if (err >= 0) err = hw_period(pcm_, hw, &period_us, &dir);
    if (err >= 0) err = hw_apply(pcm_, hw);
    if (err >= 0) { hw_get_buffer(hw, &buffer); hw_get_period(hw, &period, &dir); }
    hw_free(hw);
  }
  // The stream starts with the first frame written, as SDL's does.
  P sw = nullptr;
  if (err >= 0) err = sw_malloc(&sw);
  if (err >= 0) {
    err = sw_current(pcm_, sw);
    if (err >= 0) err = sw_start(pcm_, sw, 1);
    if (err >= 0) err = sw_apply(pcm_, sw);
    sw_free(sw);
  }
  if (err < 0 || !r || !buffer) {
    std::fprintf(stderr, "audio: alsa %s: %s\n", dev, err < 0 && strerr ? strerr(err) : "no usable configuration");
    close();
    return false;
  }
  rate_ = r; buffer_ = static_cast<u32>(buffer); period_ = static_cast<u32>(period);
  return true;
#else
  (void)device; (void)rate;
  return false;
#endif
}

void AlsaOut::close() {
#ifdef __linux__
  if (pcm_ && close_) close_(pcm_);
  pcm_ = nullptr;
  lib_ = nullptr;   // not dlclose'd: SDL's ALSA backend and the microphone may hold the same library
#endif
}

u32 AlsaOut::queued(bool* ran_dry) {
  if (ran_dry) *ran_dry = false;
  if (!pcm_) return 0;
  long d = 0;
  const int e = delay_(pcm_, &d);
  if (e < 0) {
    // -EPIPE: it ran dry and stopped. Prepared again here; the next write starts it.
    if (ran_dry) *ran_dry = true;
    if (recover_(pcm_, e, 1) < 0) gone_ = true;
    return 0;
  }
  return d > 0 ? static_cast<u32>(d) : 0;
}

bool AlsaOut::write(const s16* frames, size_t n) {
  if (!pcm_ || gone_) return false;
  int recovered = 0;
  while (n) {
    const long w = writei_(pcm_, frames, n);
    if (w == -EAGAIN) break;          // full: the rest is dropped
    if (w < 0) {
      if (++recovered > 2 || recover_(pcm_, static_cast<int>(w), 1) < 0) { gone_ = true; return false; }
      continue;
    }
    if (w == 0) break;
    frames += w * 2;
    n -= static_cast<size_t>(w);
  }
  return true;
}

bool AlsaOut::silence(size_t n) {
  s16 zero[512 * 2];
  std::memset(zero, 0, sizeof zero);
  while (n) {
    const size_t m = n < 512 ? n : 512;
    if (!write(zero, m)) return false;
    n -= m;
  }
  return true;
}

void AlsaOut::flush() {
  if (!pcm_) return;
  drop_(pcm_);
  if (prepare_(pcm_) < 0) gone_ = true;
}

} // namespace ds::sdl
