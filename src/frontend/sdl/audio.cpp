// SPDX-License-Identifier: GPL-3.0-or-later
#include "audio.h"
#include "core/nds.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ds::sdl {

bool Audio::open(bool native_rate) {
  native_rate_ = native_rate;
  dbg_auto_ = std::getenv("DS_AUDIO_AUTO") != nullptr;   // log every buffer-size decision
  SDL_AudioSpec want{}, got{};
  want.freq = static_cast<int>(spu::Spu::SAMPLE_RATE);
  if (native_rate) {
    // Ask for the device's own rate explicitly: a daemon-backed device
    // accepts and converts any rate, so "allow a change" alone changes
    // nothing. 48 kHz is the daemon default before SDL 2.24's query exists.
    int freq = 48000;
#if SDL_VERSION_ATLEAST(2, 24, 0)
    // Only daemon backends implement the query; some ALSA backends crash in it.
    const char* drv = SDL_GetCurrentAudioDriver();
    if (drv && (std::strcmp(drv, "pipewire") == 0 || std::strcmp(drv, "pulseaudio") == 0)) {
      SDL_AudioSpec def{};
      if (SDL_GetDefaultAudioInfo(nullptr, &def, 0) == 0 && def.freq > 0) freq = def.freq;
    }
#endif
    want.freq = freq;
  }
  want.format = AUDIO_S16SYS;
  want.channels = 2;
  want.samples = 2048;      // queue granularity only (no callback); fewer, larger device writes
  want.callback = nullptr;
  // SDL's ALSA driver polls a full device a thousand times a second (alsa_out.h): ALSA directly instead.
  const char* cur = SDL_GetCurrentAudioDriver();
  if (cur && std::strcmp(cur, "alsa") == 0 && !std::getenv("DS_AUDIO_SDL") &&
      alsa_.open(std::getenv("AUDIODEV"), static_cast<u32>(want.freq))) {
    rate_ = alsa_.rate();
    dev_samples_ = alsa_.period_frames();
    frame_bytes_ = static_cast<u32>(static_cast<u64>(rate_) * 4 * CYCLES_PER_FRAME / ARM9_CLOCK_HZ);
    cushion_ = static_cast<u32>(static_cast<u64>(CUSHION_48K) * rate_ / 48000);
    prev_l_ = prev_r_ = 0; phase_ = 0;
    stats_ = Stats{};
    primed_ = false;
    std::fprintf(stderr, "audio: alsa direct, %u Hz, 2 channels, %u-frame buffer, %u-frame period, no audio thread\n",
                 rate_, alsa_.buffer_frames(), alsa_.period_frames());
    return true;
  }
  dev_ = SDL_OpenAudioDevice(nullptr, 0, &want, &got, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);
  if (!dev_) { if (!quiet_open_) std::fprintf(stderr, "audio: %s (continuing without sound)\n", SDL_GetError()); return false; }
  rate_ = got.freq > 0 ? static_cast<u32>(got.freq) : spu::Spu::SAMPLE_RATE;
  dev_samples_ = got.samples;
  frame_bytes_ = static_cast<u32>(static_cast<u64>(rate_) * 4 * CYCLES_PER_FRAME / ARM9_CLOCK_HZ);
  prev_l_ = prev_r_ = 0; phase_ = 0;
  stats_ = Stats{};
  SDL_PauseAudioDevice(dev_, paused_ ? 1 : 0);
  std::fprintf(stderr, "audio: %s driver, %d Hz, %d channels, %u-sample buffer (%.2f frames)\n",
               SDL_GetCurrentAudioDriver() ? SDL_GetCurrentAudioDriver() : "?",
               got.freq, got.channels, got.samples, device_buffer_frames());
  return true;
}

void Audio::close_out() {
  if (dev_) { SDL_CloseAudioDevice(dev_); dev_ = 0; }
  alsa_.close();
}

u32 Audio::out_queued(bool* ran_dry) {
  if (ran_dry) *ran_dry = false;
  if (dev_) return SDL_GetQueuedAudioSize(dev_);
  if (!alsa_.active()) return 0;
  const u32 q = alsa_.queued(ran_dry);
  return q > cushion_ ? (q - cushion_) * 4 : 0;
}

void Audio::out_write(const s16* frames, size_t n) {
  if (dev_) { SDL_QueueAudio(dev_, frames, static_cast<u32>(n * 4)); return; }
  if (alsa_.active()) alsa_.write(frames, n);
}

void Audio::clear() {
  if (dev_) SDL_ClearQueuedAudio(dev_);
  if (alsa_.active()) { alsa_.flush(); primed_ = false; }
  depth_ = -1.0; trim_ = 0.0;
}

bool Audio::reopen(const std::string& alsa_pcm) {
  close_out();
  // SDL's ALSA driver opens AUDIODEV when asked for the default device.
  if (alsa_pcm.empty()) unsetenv("AUDIODEV");
  else setenv("AUDIODEV", alsa_pcm.c_str(), 1);
  depth_ = -1.0; trim_ = 0.0; over_ = false;
  lost_ = !open(native_rate_);
  lost_retry_ = 0;
  return !lost_;
}

void Audio::close_for_sleep() {
  slept_ = active();
  close_out();
}

void Audio::open_after_sleep() {
  if (!slept_) return;
  slept_ = false;
  const char* pcm = std::getenv("AUDIODEV");   // the headphone jack's choice, as reopen() left it
  reopen(pcm ? pcm : "");
}

void Audio::close() {
  close_out();
  if (cap_) { SDL_CloseAudioDevice(cap_); cap_ = 0; }
}

bool Audio::open_capture() {
  if (SDL_GetNumAudioDevices(1) <= 0) { std::fprintf(stderr, "mic: no capture device\n"); return false; }
  SDL_AudioSpec want{}, got{};
  want.freq = static_cast<int>(spu::Spu::SAMPLE_RATE);
  want.format = AUDIO_S16SYS;
  want.channels = 1;
  want.samples = 512;
  cap_ = SDL_OpenAudioDevice(nullptr, 1, &want, &got, 0);
  if (!cap_) { std::fprintf(stderr, "mic: %s (no microphone)\n", SDL_GetError()); return false; }
  SDL_PauseAudioDevice(cap_, 0);
  std::fprintf(stderr, "mic: %s\n", SDL_GetAudioDeviceName(0, 1) ? SDL_GetAudioDeviceName(0, 1) : "default");
  return true;
}

const std::vector<s16>& Audio::capture() {
  mic_.clear();
  if (!cap_) return mic_;
  const u32 per_frame = spu::Spu::SAMPLE_RATE / 60 + 1;
  u32 avail = SDL_GetQueuedAudioSize(cap_) / 2;
  if (avail > per_frame * 4) {                   // stale backlog: keep the newest
    std::vector<s16> junk(avail - per_frame * 2);
    SDL_DequeueAudio(cap_, junk.data(), static_cast<u32>(junk.size() * 2));
    avail = per_frame * 2;
  }
  mic_.resize(avail);
  const u32 got = SDL_DequeueAudio(cap_, mic_.data(), avail * 2) / 2;
  mic_.resize(got);
  return mic_;
}

void Audio::push(NDS& nds, bool drop) {
  in_rate_ = nds.spu.output_rate_hz();   // live: a DSi title can move it to 47.6 kHz via SNDEXCNT

  // A device SDL has stopped is one that was removed (we never stop ours; a pause reads as paused).
  if (dev_ && SDL_GetAudioDeviceStatus(dev_) == SDL_AUDIO_STOPPED) {
    std::fprintf(stderr, "audio: the output device is gone; waiting for one\n");
    SDL_CloseAudioDevice(dev_); dev_ = 0;
    lost_ = true; lost_retry_ = 0; depth_ = -1;
  }
  if (alsa_.active() && !alsa_.write(nullptr, 0)) {   // a write or a recovery failed for good
    std::fprintf(stderr, "audio: the output device is gone; waiting for one\n");
    alsa_.close();
    lost_ = true; lost_retry_ = 0; depth_ = -1;
  }
  if (!active() && lost_ && ++lost_retry_ >= 60) {
    lost_retry_ = 0;
    quiet_open_ = true;
    if (open(native_rate_)) lost_ = false;
    quiet_open_ = false;
  }

  // Measure before queueing: depth is what's left to play, not plus this frame.
  if (alsa_.active() && paused_) { nds.spu.drain(); return; }   // SDL's device keeps a paused queue; this one has none
  const bool have_out = active();
  if (have_out) {
    bool ran_dry = false;
    u32 queued = out_queued(&ran_dry);
    if (alsa_.active()) {
      if (!primed_) {
        // An empty stream (just opened, or flushed) starts at its depth instead of creeping up to it.
        alsa_.silence(cushion_ + static_cast<size_t>(target_frames_ * frame_bytes_ / 4));
        primed_ = true;
        queued = out_queued();
      } else if (ran_dry) {
        // The time it sat empty, as silence: what follows then lands where it would have.
        const double gap = static_cast<double>(SDL_GetPerformanceCounter() - last_push_) / SDL_GetPerformanceFrequency();
        const double dry = gap * rate_ - last_queued_;
        if (dry > 0) alsa_.silence(static_cast<size_t>(std::min(dry, rate_ * 0.5)));
        queued = 0;
      }
    }
    const bool empty = alsa_.active() ? ran_dry : queued == 0;
    const double now = static_cast<double>(queued) / frame_bytes_;
    depth_ = depth_ < 0 ? now : depth_ + (now - depth_) * DRC_SMOOTH;
    if (now > target_frames_ + MAX_FRAMES) over_ = true;
    else if (now <= target_frames_) over_ = false;
    ++stats_.frames;
    if (empty) ++stats_.dry;
    if (now < 0.5) ++stats_.under_half;
    if (now < 1.0) ++stats_.under_one;
    if (now < stats_.min_depth) stats_.min_depth = now;
    if (now > stats_.max_depth) stats_.max_depth = now;
  }

  if (over_ || (drop && (!have_out || out_queued() > frame_bytes_ * target_frames_))) {
    ++stats_.dropped;
    nds.spu.drain();
    return;
  }

  // Steer the queue back to the target. Positive trim plays out faster than
  // nominal, which drains a deep queue; negative fills a shallow one.
  if (have_out && depth_ >= 0) {
    const double err = depth_ - target_frames_;
    trim_ = err * DRC_GAIN;
    if (trim_ > DRC_CLAMP) trim_ = DRC_CLAMP;
    else if (trim_ < -DRC_CLAMP) trim_ = -DRC_CLAMP;
  }

  s16 buf[2048 * 2];
  size_t n;
  while ((n = nds.spu.take(buf, 2048)) != 0) {
    if (!have_out) continue;
    // Always resampled, even at matching rates, since the trim is applied
    // here. Step is input frames per output frame, 16.16.
    const double ratio = in_rate_ / rate_ * speed_ * (1.0 + trim_);
    size_t m = 0;
    if (hw_filter_) {
      out_.clear();
      m = filter_.process(nds.dsi ? spu::OutputFilter::Model::Dsi : spu::OutputFilter::Model::Ds, buf, n, ratio, rate_, out_);
    } else {
      const u32 step = static_cast<u32>(ratio * 65536.0 + 0.5);
      out_.resize((static_cast<size_t>(n / ratio) + 2) * 2);
      for (size_t i = 0; i < n; ++i) {
        const s16 cl = buf[i * 2], cr = buf[i * 2 + 1];
        while (phase_ < 0x10000) {
          const u32 f = phase_;
          if ((m + 1) * 2 > out_.size()) out_.resize(out_.size() * 2);
          out_[m * 2]     = static_cast<s16>(prev_l_ + (((cl - prev_l_) * static_cast<s32>(f)) >> 16));
          out_[m * 2 + 1] = static_cast<s16>(prev_r_ + (((cr - prev_r_) * static_cast<s32>(f)) >> 16));
          ++m;
          phase_ += step;
        }
        phase_ -= 0x10000;
        prev_l_ = cl; prev_r_ = cr;
      }
    }
    s16* out = out_.data();
    if (muted_) std::memset(out, 0, m * 4);
    else if (volume_ != 100 || gain_q16_ != 65536) {
      const s32 g = static_cast<s32>(static_cast<u64>(gain_q16_) * volume_ / 100);   // Q16
      for (size_t i = 0; i < m * 2; ++i) out[i] = static_cast<s16>((out[i] * g) >> 16);
    }
    out_write(out, m);
  }
  if (alsa_.active()) { last_queued_ = alsa_.queued(); last_push_ = SDL_GetPerformanceCounter(); }
}

void Audio::set_speed(double factor) {
  speed_ = factor > 0.05 ? (factor < 20.0 ? factor : 20.0) : 0.05;
}

void Audio::apply_target_ms(double ms) {
  target_frames_ = std::clamp(ms, MIN_MS, MAX_MS) / FRAME_MS;
  depth_ = -1.0;      // target moved: measure again rather than chase the old error
  trim_ = 0.0;
}

void Audio::set_buffer_ms(double ms) {
  if (!(ms > 0.0)) ms = DEFAULT_MS;      // unset, unparseable, or a NaN out of atof
  auto_ = false;
  apply_target_ms(ms);
}

void Audio::set_buffer_auto() {
  auto_ = true;
  auto_frames_ = auto_on_time_ = auto_calm_ = 0;
  auto_settle_ = AUTO_SETTLE;
  auto_dry_mark_ = stats_.dry;
  apply_target_ms(DEFAULT_MS);
}

void Audio::queue_silence(double ms) {
  if (!active() || ms <= 0.0) return;
  const size_t frames = static_cast<size_t>(ms / 1000.0 * rate_);
  if (!frames) return;
  const std::vector<s16> zero(frames * 2, 0);
  out_write(zero.data(), frames);
}

void Audio::auto_tick(bool on_time) {
  if (!auto_ || !active()) return;
  // Ignore right after a step, and at startup (queue filling from empty
  // would otherwise read as underruns and grow the target needlessly).
  if (auto_settle_ > 0) { --auto_settle_; auto_dry_mark_ = stats_.dry; return; }

  ++auto_frames_;
  if (on_time) ++auto_on_time_;
  if (auto_frames_ < AUTO_WINDOW) return;

  const u64 dry = stats_.dry - auto_dry_mark_;
  const bool keeping_up = auto_on_time_ * 100 >= auto_frames_ * AUTO_ON_TIME_PCT;
  const double now = buffer_ms();

  if (dbg_auto_)
    std::fprintf(stderr, "[audio] auto: %.0f ms, %llu dry, %d/%d frames on time -> %s\n", now,
                 static_cast<unsigned long long>(dry), auto_on_time_, auto_frames_,
                 !keeping_up ? "behind, leaving it" : dry ? "grow" : "clean");
  if (!keeping_up) {
    auto_calm_ = 0;
  } else if (dry) {
    if (now < AUTO_MAX_MS) {
      const double want = std::min(now + AUTO_STEP_MS, AUTO_MAX_MS);
      queue_silence(want - now);
      apply_target_ms(want);
      auto_settle_ = AUTO_SETTLE;
    }
    auto_calm_ = 0;
  } else if (++auto_calm_ >= AUTO_CALM_WINDOWS) {
    if (now > AUTO_MIN_MS) { apply_target_ms(now - AUTO_STEP_MS); auto_settle_ = AUTO_SETTLE; }
    auto_calm_ = 0;
  }
  auto_frames_ = auto_on_time_ = 0;
  auto_dry_mark_ = stats_.dry;
}

void Audio::set_volume(int percent) {
  volume_ = percent < 0 ? 0 : (percent > 100 ? 100 : percent);
}

void Audio::pause(bool p) {
  paused_ = p;
  if (alsa_.active()) { alsa_.flush(); primed_ = false; over_ = false; depth_ = -1.0; trim_ = 0.0; return; }
  if (!dev_) return;
  SDL_PauseAudioDevice(dev_, p ? 1 : 0);
  if (p) { SDL_ClearQueuedAudio(dev_); over_ = false; depth_ = -1.0; trim_ = 0.0; }
}

double Audio::queued_frames() const {
  if (alsa_.active()) return static_cast<double>(const_cast<Audio*>(this)->out_queued()) / frame_bytes_;
  return dev_ ? static_cast<double>(SDL_GetQueuedAudioSize(dev_)) / frame_bytes_ : 0.0;
}

double Audio::device_buffer_frames() const {
  return frame_bytes_ ? static_cast<double>(dev_samples_) * 4 / frame_bytes_ : 0.0;
}

} // namespace ds::sdl
