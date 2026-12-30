// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "core/gpu/gpu_timeline.h"
#include "core/gpu/render3d.h"
#if DSPERATE_PI4
#include "core/gpu/vk/pi4_layout.h"
#endif
#include "core/gpu/vk/vk_dump.h"
#include "core/gpu/gpu_raster.h"
#include "core/gpu/alpha_grid.h"
#include <unordered_map>
#include "core/handoff_stats.h"
#include "core/div64.h"
#include "core/state/state.h"

#include <type_traits>
#include <atomic>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include "core/gpu/kernels.h"
#include "core/gpu/gpu3d.h"
#include "core/host_cores.h"
#include "core/gpu/vram_map.h"
#include "core/nds.h"
#include "core/profile.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <cstring>
#include <cstdio>
#if DSPERATE_NEON
#include <arm_neon.h>
#include "core/gpu/neon_compat.h"
#endif

namespace ds::gpu {

#if DSPERATE_NEON
// The A64-only NEON intrinsics the kernels use, in both spellings.
namespace compat = kern::compat;
#endif

// ---- interpolation --------------------------------------------------------------
//
// Perspective-correct factor (9 fractional bits along Y, 8 along X) between
// endpoints; skipped for plain linear interpolation when w0 == w1 (low bits clear).

template <int dir>
void Renderer3D::Interp<dir>::setup(s32 x0_, s32 x1_, s32 w0, s32 w1, bool wbuf) {
  x0 = x0_; x1 = x1_; xdiff = x1_ - x0_; wbuffer = wbuf;
  xrecip_z = xdiff != 0 ? (1 << 22) / xdiff : 0;
  recip = xdiff >= 2 ? recip_ceil32(static_cast<u32>(xdiff)) : 0;
  const u32 mask = dir ? 0x7E : 0x7F;
  linear = (w0 == w1) && !(w0 & mask) && !(w1 & mask);
  if (dir) { w0n = w0 >> 1; w0d = (w0 + ((w0 & ~w1) & 1)) >> 1; w1d = w1 >> 1; shift = 9; }
  else { w0n = w0; w0d = w0; w1d = w1; shift = 8; }
}

template <int dir>
void Renderer3D::Interp<dir>::set_x(s32 xv) {
  xv -= x0;
  x = xv;
  if (xdiff != 0 && (!linear || wbuffer)) {
    const u32 num = static_cast<u32>(xv * w0n) << shift;
    const u32 den = static_cast<u32>(xv * w0d) + static_cast<u32>((xdiff - xv) * w1d);
    yfactor = den == 0 ? 0 : num / den;
  }
}

template <int dir>
[[gnu::always_inline]] inline s32 Renderer3D::Interp<dir>::interpolate(s32 y0, s32 y1) const {
  if (xdiff == 0 || y0 == y1) return y0;
  if (!linear) {
    if (y0 < y1) return y0 + static_cast<s32>((static_cast<s64>(y1 - y0) * yfactor) >> shift);
    return y1 + static_cast<s32>((static_cast<s64>(y0 - y1) * ((1 << shift) - yfactor)) >> shift);
  }
  // d*f/xdiff via reciprocal (d<2^17, f<=xdiff<2^9 so product fits 32 bits);
  // q may be one too many, corrected by the compare below.
  const u32 d = static_cast<u32>(y0 < y1 ? y1 - y0 : y0 - y1), f = static_cast<u32>(y0 < y1 ? x : xdiff - x);
  u32 q;
  if (recip) {
    const u32 n = d * f;
    q = static_cast<u32>((static_cast<u64>(n) * recip) >> 32);
    if (q * static_cast<u32>(xdiff) > n) --q;
  } else if (xdiff == 1) q = d * f;
  else q = static_cast<u32>(static_cast<s64>(d) * f / xdiff);
  return (y0 < y1 ? y0 : y1) + static_cast<s32>(q);
}

template <int dir>
s32 Renderer3D::Interp<dir>::interpolate_z(s32 z0, s32 z1) const {
  if (xdiff == 0 || z0 == z1) return z0;
  if (wbuffer) {
    if (z0 < z1) return z0 + static_cast<s32>((static_cast<s64>(z1 - z0) * yfactor) >> shift);
    return z1 + static_cast<s32>((static_cast<s64>(z0 - z1) * ((1 << shift) - yfactor)) >> shift);
  }
  // Z-buffering interpolates linearly with a reciprocal of the span.
  s32 base, disp, factor;
  if (z0 < z1) { base = z0; disp = z1 - z0; factor = x; }
  else { base = z1; disp = z0 - z1; factor = xdiff - x; }
  if (dir) {
    int sh = 0;
    while (disp > 0x3FF) { disp >>= 1; ++sh; }
    return base + static_cast<s32>(((static_cast<s64>(disp) * factor * xrecip_z) >> 22) << sh);
  }
  disp >>= 9;
  return base + static_cast<s32>((static_cast<s64>(disp) * factor * xrecip_z) >> 13);
}

// ---- edges ------------------------------------------------------------------------

template <int side>
s32 Renderer3D::Slope<side>::setup_dummy(s32 x0_, bool wbuf) {
  dx = 0; x0 = x0_; xmin = x0_; xmax = x0_;
  increment = 0; xmajor = false;
  interp.setup(0, 0, 0, 0, wbuf);
  interp.set_x(0);
  xcov_incr = 0;
  return x0_;
}

// The slope has an 18-bit fraction and is computed as (x1-x0) * (1/ylen),
// not as a direct division, which is what the hardware does.
template <int side>
s32 Renderer3D::Slope<side>::setup(s32 x0_, s32 x1_, s32 y0, s32 y1, s32 w0, s32 w1, s32 y_, bool wbuf) {
  x0 = x0_; y = y_;
  if (x1_ > x0_) { xmin = x0_; xmax = x1_ - 1; negative = false; }
  else if (x1_ < x0_) { xmin = x1_; xmax = x0_ - 1; negative = true; }
  else { xmin = x0_; xmax = xmin; negative = false; }
  xlen = xmax + 1 - xmin;
  ylen = y1 - y0;
  if (ylen == 0) increment = 0;
  else if (ylen == xlen && xlen != 1) increment = 0x40000;
  else {
    const s32 yrecip = (1 << 18) / ylen;
    increment = (x1_ - x0_) * yrecip;
    if (increment < 0) increment = -increment;
  }
  xmajor = increment > 0x40000;
  if (side) {
    if (xmajor) dx = negative ? (0x20000 + 0x40000) : (increment - 0x20000);
    else if (increment != 0) dx = negative ? 0x40000 : 0;
    else dx = 0;
  } else {
    if (xmajor) dx = negative ? ((increment - 0x20000) + 0x40000) : 0x20000;
    else if (increment != 0) dx = negative ? 0x40000 : 0;
    else dx = 0;
  }
  dx += (y_ - y0) * increment;
  const s32 x = xval();
  const int interpoffset = (increment >= 0x40000) && (side ^ static_cast<int>(negative));
  interp.setup(y0 - interpoffset, y1 - interpoffset, w0, w1, wbuf);
  interp.set_x(y_);
  if (xmajor) xcov_incr = (ylen << 10) / xlen;
  return x;
}

template <int side>
s32 Renderer3D::Slope<side>::step() {
  dx += increment;
  ++y;
  const s32 x = xval();
  interp.set_x(y);
  return x;
}

template <int side>
s32 Renderer3D::Slope<side>::xval() const {
  s32 r = negative ? x0 - (dx >> 18) : x0 + (dx >> 18);
  if (r < xmin) r = xmin; else if (r > xmax) r = xmax;
  return r;
}

// Length of the edge's run on this scanline and its anti-aliasing coverage.
// X-major edges return the first pixel's coverage plus a per-pixel increment
// (flagged by bit 31); Y-major edges a single 5-bit coverage.
template <int side>
template <bool swapped>
void Renderer3D::Slope<side>::edge_params(bool aa, s32* length, s32* coverage) const {
  if (xmajor) {
    if (!swapped || side) {
      if (side ^ static_cast<int>(negative)) *length = (dx >> 18) - ((dx - increment) >> 18);
      else *length = ((dx + increment) >> 18) - (dx >> 18);
    }
    if (aa) {
      s32 startx = dx >> 18;
      if (negative) startx = xlen - startx;
      if (side) startx = startx - *length + 1;
      const s32 startcov = (((startx << 10) + 0x1FF) * ylen) / xlen;
      *coverage = static_cast<s32>(0x80000000u) | ((startcov & 0x3FF) << 12) | (xcov_incr & 0x3FF);
    } else *coverage = 0;
    if (swapped) *length = 1;
    return;
  }
  *length = 1;
  if (!aa) { *coverage = 0; return; }
  if (increment == 0) { *coverage = swapped ? 0 : 31; return; }
  s32 cov = ((dx >> 9) + (increment >> 10)) >> 4;
  // Saturated (mid-line position spills into the next pixel): hardware treats this
  // pixel as fully covered.
  if ((cov >> 5) != (dx >> 18)) cov = 31;
  cov &= 0x1F;
  if (swapped) { if (side ^ static_cast<int>(negative)) cov = 0x1F - cov; }
  else { if (!(side ^ static_cast<int>(negative))) cov = 0x1F - cov; }
  *coverage = cov;
}

// ---- pixel pipeline ---------------------------------------------------------------

// Fixed pool of band workers, parked on a condition variable between frames.
// dispatch() only publishes the job and notifies; the emulation thread never
// rasters a band itself, it blocks on sync_line only when it needs one.
// Pool(n) is n threads in addition to the emulation thread; when band_count
// is 0, render() rasters inline with no pool.
struct Renderer3D::Pool {
  explicit Pool(u32 n) : start_(new std::condition_variable[n]) {
    threads_.reserve(n);
    for (u32 i = 0; i < n; ++i) threads_.emplace_back([this, i] { loop(i); });
  }
  ~Pool() {
    { std::lock_guard<std::mutex> lk(m_); stop_ = true; generation_.fetch_add(1, std::memory_order_relaxed); }
    for (u32 i = 0; i < workers(); ++i) start_[i].notify_one();
    for (auto& t : threads_) t.join();
  }
  u32 workers() const { return static_cast<u32>(threads_.size()); }

  // Hands bands to workers and returns; caller blocks per-band in sync_line
  // at the line each band's output is first read. Returns this dispatch's
  // generation (see wait_bits).
  u64 dispatch(const std::function<void(u32)>& fn, u32 jobs, u32 bins) {
    u64 gen;
    {
      std::lock_guard<std::mutex> lk(m_);
      // Cap to actual workers: a frame given fewer jobs than the pool holds
      // must not wake idle threads.
      if (jobs > workers()) jobs = workers();
      job_ = &fn; jobs_ = jobs; remaining_.store(jobs, std::memory_order_relaxed);
      done_bits_.store(0, std::memory_order_relaxed);
      nbins_ = bins;
      // next_bin_ reset must precede the generation bump, or a worker waking
      // on the new generation could see the old exhausted counter.
      next_bin_.store(0, std::memory_order_relaxed);
      if (handoff::enabled) disp_ns_ = handoff::now_ns();
      gen = generation_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    for (u32 i = 0; i < jobs; ++i) start_[i].notify_one();
    return gen;
  }

  // Next unclaimed bin (>= nbins once exhausted). Handed out in ascending Y,
  // matching the deadline order: band b is first read at display line bin_y_[b].
  u32 claim() { return next_bin_.fetch_add(1, std::memory_order_acq_rel); }
  u32 bins() const { return nbins_; }

  void mark_done(u32 bin) {
    if (handoff::enabled) bin_done_ns_[bin].store(handoff::now_ns(), std::memory_order_relaxed);
    { std::lock_guard<std::mutex> lk(m_); done_bits_.fetch_or(u64{1} << bin, std::memory_order_release); }
    done_.notify_all();
  }

  // Blocks until `mask`'s bins of dispatch `gen` are done.
  // Fast path (bin already drawn) takes no lock. A stale `gen` (superseded by
  // a later dispatch) returns immediately, since every bin of a generation is
  // done before the next dispatch -- without this check a wait for frame N
  // could hang on N+1's bits if N+1 has fewer bins.
  void wait_bits(u64 gen, u64 mask) {
    if (!mask) return;
    if (generation_.load(std::memory_order_acquire) != gen) return;
    if ((done_bits_.load(std::memory_order_acquire) & mask) == mask) return;
    const u64 t0 = handoff::enabled ? handoff::now_ns() : 0;
    {
      std::unique_lock<std::mutex> lk(m_);
      done_.wait(lk, [this, gen, mask] {
        return generation_.load(std::memory_order_relaxed) != gen || (done_bits_.load(std::memory_order_relaxed) & mask) == mask;
      });
    }
    if (handoff::enabled) {
      const u64 t1 = handoff::now_ns();
      handoff::stats().wait[handoff::Band].add(t1 - t0);
      u64 done = 0;
      for (u64 m = mask; m; m &= m - 1) done = std::max(done, bin_done_ns_[__builtin_ctzll(m)].load(std::memory_order_relaxed));
      if (done > t0 && done <= t1) handoff::stats().back[handoff::Band].add(t1 - done);
    }
  }

  // Every worker has returned from the job, not merely finished its bins:
  // mark_done fires from inside the job, so the last bin can be marked while
  // its worker still runs, before the caller may reassign job_ (a std::function
  // reference). Bin bits gate a display line; this gates the frame boundary.
  u64 wait_idle() {
    if (remaining_.load(std::memory_order_acquire) == 0 && thieves_.load(std::memory_order_acquire) == 0) return 0;
    const u64 t0 = prof::now_ns();
    const u64 h0 = handoff::enabled ? handoff::now_ns() : 0;
    {
      std::unique_lock<std::mutex> lk(m_);
      done_.wait(lk, [this] { return remaining_.load(std::memory_order_relaxed) == 0 && thieves_.load(std::memory_order_relaxed) == 0; });
    }
    if (handoff::enabled) {
      const u64 t1 = handoff::now_ns(), done = idle_ns_.load(std::memory_order_relaxed);
      handoff::stats().wait[handoff::Band].add(t1 - h0);
      if (done > h0 && done <= t1) handoff::stats().back[handoff::Band].add(t1 - done);
    }
    return prof::now_ns() - t0;
  }
  // A thief's claim: only if `gen` is still the dispatch in flight, atomically
  // with that check (dispatch resets the cursor under the lock), and counted
  // as in flight until thief_done so wait_idle covers it.
  u32 claim_if(u64 gen) {
    std::lock_guard<std::mutex> lk(m_);
    if (generation_.load(std::memory_order_relaxed) != gen) return ~0u;
    const u32 b = next_bin_.fetch_add(1, std::memory_order_acq_rel);
    if (b < nbins_) thieves_.fetch_add(1, std::memory_order_acq_rel);
    return b;
  }
  void thief_done(u32 bin) {
    if (handoff::enabled) { const u64 t = handoff::now_ns(); bin_done_ns_[bin].store(t, std::memory_order_relaxed); idle_ns_.store(t, std::memory_order_relaxed); }
    { std::lock_guard<std::mutex> lk(m_); done_bits_.fetch_or(u64{1} << bin, std::memory_order_release); thieves_.fetch_sub(1, std::memory_order_acq_rel); }
    done_.notify_all();
  }
  bool idle() const { return remaining_.load(std::memory_order_acquire) == 0 && thieves_.load(std::memory_order_acquire) == 0; }
  bool done(u64 gen, u64 mask) const {
    return generation_.load(std::memory_order_acquire) != gen || (done_bits_.load(std::memory_order_acquire) & mask) == mask;
  }

private:
  void loop(u32 index) {
    char name[16];
    std::snprintf(name, sizeof name, "r3d-band%u", index);
    name_current_thread(name);
    place_current_thread(ThreadRole::Band, index);
    u64 seen = 0;
    for (;;) {
      std::unique_lock<std::mutex> lk(m_);
      // A generation this worker is not part of (index >= jobs) is skipped
      // without waking; it takes the next one that includes it.
      start_[index].wait(lk, [this, index, &seen] { return stop_ || (generation_.load(std::memory_order_relaxed) != seen && index < jobs_); });
      if (stop_) return;
      seen = generation_.load(std::memory_order_relaxed);
      const std::function<void(u32)>* fn = job_;
      if (handoff::enabled) handoff::stats().wake_parked[handoff::Band].add(handoff::now_ns() - disp_ns_);
      lk.unlock();
      if (fn) (*fn)(index);
      if (handoff::enabled) idle_ns_.store(handoff::now_ns(), std::memory_order_relaxed);
      lk.lock();
      remaining_.fetch_sub(1, std::memory_order_release);
      done_.notify_all();
    }
  }
public:
  void debug_dump(FILE* f) {
    std::fprintf(f, "  band pool: workers %zu generation %llu jobs %u nbins %u next_bin %u remaining %u done_bits %016llx stop %d\n",
                 threads_.size(), (unsigned long long)generation_.load(std::memory_order_relaxed), jobs_, nbins_, next_bin_.load(std::memory_order_relaxed),
                 remaining_.load(std::memory_order_relaxed), (unsigned long long)done_bits_.load(std::memory_order_relaxed), stop_ ? 1 : 0);
  }
  std::vector<std::thread> threads_;
  std::mutex m_;
  std::unique_ptr<std::condition_variable[]> start_;   // one per worker: a dispatch wakes only its jobs
  std::condition_variable done_;
  const std::function<void(u32)>* job_ = nullptr;
  std::atomic<u64> generation_{0};   // bumped under m_; read lock-free by wait_bits
  std::atomic<u64> done_bits_{0};
  std::atomic<u32> next_bin_{0};
  std::atomic<u32> thieves_{0};      // bins claimed by waiting threads and not yet done
  // DS_HANDOFF_STATS: last dispatch (under m_), each bin's and the last job's end.
  u64 disp_ns_ = 0;
  std::atomic<u64> bin_done_ns_[64]{};
  std::atomic<u64> idle_ns_{0};
  std::atomic<u32> remaining_{0};
  u32 jobs_ = 0, nbins_ = 0;
  bool stop_ = false;
};

Renderer3D::Renderer3D(NDS& nds) : nds_(nds) { out_dst_ = out_[0].data(); reset(); }
Renderer3D::~Renderer3D() {
  if (gpu_job_) { { std::lock_guard<std::mutex> lk(gpu_job_->m); gpu_job_->quit = true; } gpu_job_->cv.notify_all(); if (gpu_job_->thread.joinable()) gpu_job_->thread.join(); }
}

void Renderer3D::gpu_job_start() {
  if (gpu_job_) return;
  gpu_job_ = std::make_unique<GpuJob>();
  GpuJob* j = gpu_job_.get();
  j->thread = std::thread([this, j] {
    place_current_thread(ThreadRole::Band, 1);   // a band core: the band workers idle while the GPU draws
    std::unique_lock<std::mutex> lk(j->m);
    for (;;) {
      j->cv.wait(lk, [j] { return j->pending || j->list || j->quit; });
      if (j->quit) return;
      if (j->list) {   // a list alone, ahead of its frame's submit
        Gpu3D* const gx = j->list_gx; const u32 lbank = j->list_bank;
        j->list = false; j->list_busy = true;
        lk.unlock();
        pre_serial_ = 0;
        const u64 serial = gx->stream_serial(lbank);
        pre_n_ = gx->stream_list(lbank, job_polys_); pre_bank_ = lbank; pre_serial_ = serial;
        lk.lock();
        j->list_busy = false;
        j->cv.notify_all();
        continue;
      }
      const u32 np = j->np, nv = j->nv, ntex = j->ntex; const vk::GpuFrame f = j->f;
      const bool cpu = j->cpu; const u32 bank = j->bank; const u64 jframe = j->frame;
      lk.unlock();
      bool ok;
      // DS_GPU_JOB_FAIL_AT=N (debug): the Nth job is not submitted, as a failed submit.
      static const u64 fail_at = std::getenv("DS_GPU_JOB_FAIL_AT") ? std::strtoull(std::getenv("DS_GPU_JOB_FAIL_AT"), nullptr, 10) : 0;
      static u64 job_n = 0;
      if (fail_at && ++job_n == fail_at) ok = false;
      else if (cpu) ok = gpu_stream_job(bank, jframe);
      else ok = lean_->submit(np, nv, ntex, f);
      if (!ok) gpu_gen_base_.fetch_add(1, std::memory_order_relaxed);   // see gpu_gen_base_
      lk.lock();
      j->ok = ok; j->pending = false; ++j->done;
      j->cv.notify_all();
    }
  });
}
void Renderer3D::gpu_job_post(u32 np, u32 nv, u32 ntex, const vk::GpuFrame& f) {
  GpuJob* j = gpu_job_.get();
  { std::lock_guard<std::mutex> lk(j->m); j->np = np; j->nv = nv; j->ntex = ntex; j->f = f; j->cpu = false; j->pending = true; ++j->posted; }
  j->cv.notify_all();
}
void Renderer3D::gpu_stream_prelist(Gpu3D& gx, u32 bank) {
  static const bool off = std::getenv("DS_GPU_PRELIST") && std::atoi(std::getenv("DS_GPU_PRELIST")) == 0;   // debug: the list with the submit, as before
  GpuJob* j = gpu_job_.get();
  if (!j || !gpu_on_ || !lean_ || off) return;
  {
    std::lock_guard<std::mutex> lk(j->m);
    if (j->pending || j->list || j->list_busy) return;
    j->list = true; j->list_gx = &gx; j->list_bank = bank;
  }
  j->cv.notify_all();
}
void Renderer3D::gpu_prelist_wait() {
  GpuJob* j = gpu_job_.get();
  if (!j) return;
  std::unique_lock<std::mutex> lk(j->m);
  j->cv.wait(lk, [j] { return !j->list && !j->list_busy; });
}
bool Renderer3D::gpu_job_wait() {
  GpuJob* j = gpu_job_.get();
  if (!j) return false;
  std::unique_lock<std::mutex> lk(j->m);
  j->cv.wait(lk, [j] { return !j->pending; });
  return j->ok;
}
// By count, not by `pending`: the emulation thread may post the next job before this waiter runs.
void Renderer3D::layer_job_wait(u64 job) {
  GpuJob* j = gpu_job_.get();
  if (!j) return;
  std::unique_lock<std::mutex> lk(j->m);
  j->cv.wait(lk, [j, job] { return j->done >= job || j->quit; });
}

void Renderer3D::reset() {
  color_.fill(0); depth_.fill(0); attr_.fill(0); out_[0].fill(0); out_[1].fill(0);
  stencil_.fill(0);
  prev_shadow_mask_.fill(false);
  display_ = 0;
  out_dst_ = out_[0].data();
  pending_bands_ = 0; gen_ = 0;
  for (auto& b : bands_) b->reset();
}

u8 Renderer3D::tex8(u32 addr) const {
  addr &= texv_->addr_mask();
  const u8* p = texv_->ptr[addr / VramView::BLOCK];
  return p ? p[addr & (VramView::BLOCK - 1)] : vm_->read8(*texv_, addr);
}
u16 Renderer3D::tex16(u32 addr) const {
  addr &= texv_->addr_mask();
  const u8* p = texv_->ptr[addr / VramView::BLOCK];
  if (p) { u16 v; std::memcpy(&v, p + (addr & (VramView::BLOCK - 1)), 2); return v; }
  return vm_->read16(*texv_, addr);
}
u16 Renderer3D::pal16(u32 addr) const {
  addr &= palv_->addr_mask();
  const u8* p = palv_->ptr[addr / VramView::BLOCK];
  if (p) { u16 v; std::memcpy(&v, p + (addr & (VramView::BLOCK - 1)), 2); return v; }
  return vm_->read16(*palv_, addr);
}

// ---- pixel pipeline ------------------------------------------------------------
//
// Span stage buffers: one entry per pixel of the span, index 0 at screen x `x0`.

namespace {
inline u32 c15_to_18(u16 c, u32 shift) { u32 v = (shift == 0 ? (c << 1) : (c >> shift)) & 0x3E; if (v) ++v; return v; }
inline void rgb15_to_666(u16 c, u32& r, u32& g, u32& b) { r = c15_to_18(c, 0); g = c15_to_18(c, 4); b = c15_to_18(c, 9); }
}

void Renderer3D::expand_toon() {
  for (u32 i = 0; i < 32; ++i) {
    u32 r, g, b; rgb15_to_666(rs_->toon[i], r, g, b);
    toon6_[0][i] = static_cast<u8>(r); toon6_[1][i] = static_cast<u8>(g); toon6_[2][i] = static_cast<u8>(b);
  }
  for (u32 i = 0; i < 8; ++i) {
    u32 r, g, b; rgb15_to_666(rs_->edge[i], r, g, b);
    edge6_[0][i] = static_cast<u8>(r); edge6_[1][i] = static_cast<u8>(g); edge6_[2][i] = static_cast<u8>(b);
  }
}

// Texel at 12.4 coordinates (s, t): RGB555 colour, 5-bit alpha.
[[gnu::always_inline]] inline u32 Renderer3D::texture_sample(const Shade& sh, s32 s, s32 t, u32* alpha) const {
  u32 addr = sh.base;
  const s32 width = sh.width, height = sh.height;
  s >>= 4; t >>= 4;
  if (sh.srep) { if (sh.sflip && (s & width)) s = (width - 1) - (s & (width - 1)); else s &= width - 1; }
  else { if (s < 0) s = 0; else if (s >= width) s = width - 1; }
  if (sh.trep) { if (sh.tflip && (t & height)) t = (height - 1) - (t & (height - 1)); else t &= height - 1; }
  else { if (t < 0) t = 0; else if (t >= height) t = height - 1; }
  const u32 texpal = sh.texpal, alpha0 = sh.alpha0;
  // Cached texels (from setup_shade) already hold decoded RGB555+alpha; reuse
  // in the scalar sampler too, or non-NEON builds pay the full lookup anyway.
  if (sh.texels) {
    const u32 packed = sh.texels[static_cast<u32>(t * width + s)];
    *alpha = packed >> 16;
    return packed & 0xFFFF;
  }
  if (sh.tex_ptr) {
    const u8* tp = sh.tex_ptr; const u16* pp = sh.pal_ptr;
    const u32 off = static_cast<u32>(t * width + s);
    switch (sh.fmt) {
    case 1: { const u8 px = tp[off]; *alpha = ((px >> 3) & 0x1C) + (px >> 6); return pp[px & 0x1F]; }
    case 2: { const u8 px = (tp[off >> 2] >> ((s & 3) << 1)) & 3; *alpha = px == 0 ? alpha0 : 31; return pp[px]; }
    case 3: { u8 px = tp[off >> 1]; px = (s & 1) ? (px >> 4) : (px & 0xF); *alpha = px == 0 ? alpha0 : 31; return pp[px]; }
    case 4: { const u8 px = tp[off]; *alpha = px == 0 ? alpha0 : 31; return pp[px]; }
    case 6: { const u8 px = tp[off]; *alpha = px >> 3; return pp[px & 7]; }
    case 7: { u16 c; std::memcpy(&c, tp + off * 2, 2); *alpha = (c & 0x8000) ? 31 : 0; return c; }
    default: break;
    }
  }
  switch (sh.fmt) {
  case 1: {   // A3I5
    const u8 px = tex8(addr + (t * width + s));
    *alpha = ((px >> 3) & 0x1C) + (px >> 6);
    return pal16((texpal << 4) + ((px & 0x1F) << 1));
  }
  case 2: {   // 4 colours
    u8 px = tex8(addr + ((t * width + s) >> 2));
    px = (px >> ((s & 3) << 1)) & 3;
    *alpha = px == 0 ? alpha0 : 31;
    return pal16((texpal << 3) + (px << 1));
  }
  case 3: {   // 16 colours
    u8 px = tex8(addr + ((t * width + s) >> 1));
    px = (s & 1) ? (px >> 4) : (px & 0xF);
    *alpha = px == 0 ? alpha0 : 31;
    return pal16((texpal << 4) + (px << 1));
  }
  case 4: {   // 256 colours
    const u8 px = tex8(addr + (t * width + s));
    *alpha = px == 0 ? alpha0 : 31;
    return pal16((texpal << 4) + (px << 1));
  }
  case 5: {   // 4x4 compressed
    addr += ((t & 0x3FC) * (width >> 2)) + (s & 0x3FC) + (t & 3);
    addr &= 0x7FFFF;
    u32 slot1 = 0x20000 + ((addr & 0x1FFFC) >> 1);
    if (addr >= 0x40000) slot1 += 0x10000;
    u8 val;
    if (addr >= 0x20000 && addr < 0x40000) val = 0;      // texels can't live in slot 1
    else val = tex8(addr) >> (2 * (s & 3));
    const u16 palinfo = tex16(slot1);
    const u32 paloff = (palinfo & 0x3FFF) << 2;
    const u32 base = (texpal << 4) + paloff;
    auto mix = [&](u32 ma, u32 mb, u32 sh_) -> u16 {
      const u16 c0 = pal16(base), c1 = pal16(base + 2);
      const u32 r = ((c0 & 0x1F) * ma + (c1 & 0x1F) * mb) >> sh_;
      const u32 g = (((c0 & 0x3E0) * ma + (c1 & 0x3E0) * mb) >> sh_) & 0x3E0;
      const u32 b = (((c0 & 0x7C00) * ma + (c1 & 0x7C00) * mb) >> sh_) & 0x7C00;
      return static_cast<u16>(r | g | b);
    };
    *alpha = 31;
    switch (val & 3) {
    case 0: return pal16(base);
    case 1: return pal16(base + 2);
    case 2:
      if ((palinfo >> 14) == 1) return mix(1, 1, 1);
      if ((palinfo >> 14) == 3) return mix(5, 3, 3);
      return pal16(base + 4);
    default:
      if ((palinfo >> 14) == 2) return pal16(base + 6);
      if ((palinfo >> 14) == 3) return mix(3, 5, 3);
      *alpha = 0; return 0;
    }
  }
  case 6: {   // A5I3
    const u8 px = tex8(addr + (t * width + s));
    *alpha = px >> 3;
    return pal16((texpal << 4) + ((px & 7) << 1));
  }
  case 7: {   // direct colour
    const u16 c = tex16(addr + ((t * width + s) << 1));
    *alpha = (c & 0x8000) ? 31 : 0;
    return c;
  }
  default: *alpha = 0; return 0;
  }
}


// mode 0: less-than. mode 1: less-or-equal for front-facing over opaque
// back-facing. mode 2/3: equal-depth tolerance, ±0x200 Z-buffered / ±0xFF W-buffered.
template <int mode>
[[gnu::always_inline]] inline bool Renderer3D::depth_pass(u32 addr, s32 z, u32 dstattr) const {
  const s32 dstz = static_cast<s32>(depth_[addr]);
  if constexpr (mode == 0) return z < dstz;
  else if constexpr (mode == 1) return (dstattr & 0x00400010) == 0x00000010 ? z <= dstz : z < dstz;
  else if constexpr (mode == 2) return static_cast<u32>((dstz - z) + 0x200) <= 0x400;
  else return static_cast<u32>((dstz - z) + 0xFF) <= 0x1FE;
}
namespace {
inline int pick_depth_mode(const Polygon& p) {
  if (p.attr & (1 << 14)) return p.wbuffer ? 3 : 2;
  return p.facing ? 1 : 0;
}
}

[[gnu::always_inline]] inline u32 Renderer3D::alpha_blend(u32 dispcnt, u32 src, u32 dst, u32 alpha) {
  u32 dsta = dst >> 24;
  if (dsta == 0) return src;
  u32 r = src & 0x3F, g = (src >> 8) & 0x3F, b = (src >> 16) & 0x3F;
  if (dispcnt & (1 << 3)) {
    const u32 a1 = alpha + 1;
    r = ((r * a1) + ((dst & 0x3F) * (32 - a1))) >> 5;
    g = ((g * a1) + (((dst >> 8) & 0x3F) * (32 - a1))) >> 5;
    b = ((b * a1) + (((dst >> 16) & 0x3F) * (32 - a1))) >> 5;
  }
  if (alpha > dsta) dsta = alpha;
  return r | (g << 8) | (b << 16) | (dsta << 24);
}

// DS_R3D_POLYDUMP=1 (debug, tools/polydump.sh): each drawn pixel's colour is the number of the polygon that drew it,
// from both rasters, so two 3D layer dumps (headless --dump-3d) tell which polygon won a pixel: red the number's
// low six bits, green the next six, blue 0; the alpha stays the pixel's own. The number counts the frame's list
// without its degenerate polygons, as gpu_submit numbers its records (it then drops none). Fog and edge
// marking are left out of both pictures (the polygons are still filled as with them on). The CPU raster does it
// in its scalar shading alone: a build without NEON, i.e. the host. The Vulkan raster needs the fragment stages
// built with -DDS_POLY_DEBUG=1 (DS_VK_SPV_DIR). Translucent pixels blend the numbers and mean nothing.
// DS_R3D_POLYDUMP=2: the pixel's texture coordinates instead (the fragment stages built with -DDS_POLY_DEBUG=2):
// red and green the texel column and row's low six bits, blue their quarter-texel fractions (s | t << 2).
static int poly_dump_mode() { static const int m = std::getenv("DS_R3D_POLYDUMP") ? std::atoi(std::getenv("DS_R3D_POLYDUMP")) : 0; return m; }
static bool poly_dump() { return poly_dump_mode() != 0; }

template <bool textured>
[[gnu::always_inline]] inline u32 Renderer3D::shade_pixel(const Shade& sh, u32 vr, u32 vg, u32 vb, s32 s, s32 t) const {
  u32 r, g, b, a;
  const u32 blendmode = sh.blendmode;
  if (blendmode == 2) {
    if (sh.highlight) { vg = vr; vb = vr; }        // highlight: g/b from red; toon colour added below
    else { u32 tr, tg, tb; rgb15_to_666(sh.toon[vr >> 1], tr, tg, tb); vr = tr; vg = tg; vb = tb; }
  }
  if constexpr (textured) {
    u32 talpha;
    const u16 tcolor = static_cast<u16>(texture_sample(sh, s, t, &talpha));
    u32 tr, tg, tb; rgb15_to_666(tcolor, tr, tg, tb);
    if (blendmode & 1) {   // decal
      if (talpha == 0) { r = vr; g = vg; b = vb; }
      else if (talpha == 31) { r = tr; g = tg; b = tb; }
      else {
        r = ((tr * talpha) + (vr * (31 - talpha))) >> 5;
        g = ((tg * talpha) + (vg * (31 - talpha))) >> 5;
        b = ((tb * talpha) + (vb * (31 - talpha))) >> 5;
      }
      a = sh.polyalpha;
    } else {               // modulate
      r = ((tr + 1) * (vr + 1) - 1) >> 6;
      g = ((tg + 1) * (vg + 1) - 1) >> 6;
      b = ((tb + 1) * (vb + 1) - 1) >> 6;
      a = ((talpha + 1) * (sh.polyalpha + 1) - 1) >> 5;
    }
  } else { r = vr; g = vg; b = vb; a = sh.polyalpha; }
  if (blendmode == 2 && sh.highlight) {
    u32 tr, tg, tb; rgb15_to_666(sh.toon[vr >> 1], tr, tg, tb);
    r += tr; g += tg; b += tb;
    if (r > 63) r = 63;
    if (g > 63) g = 63;
    if (b > 63) b = 63;
  }
  if (sh.wireframe) a = 31;
  if (sh.polydump) [[unlikely]] {
    if (sh.polydump & 0x40000000u) return ((static_cast<u32>(s) >> 4) & 63u) | (((static_cast<u32>(t) >> 4) & 63u) << 8) | ((((static_cast<u32>(s) >> 2) & 3u) | (((static_cast<u32>(t) >> 2) & 3u) << 2)) << 16) | (a << 24);
    return (sh.polydump & 0xFFFFFFu) | (a << 24);
  }
  return r | (g << 8) | (b << 16) | (a << 24);
}

[[gnu::always_inline]] inline void Renderer3D::plot_translucent(u32 addr, u32 color, u32 z, u32 polyattr, bool shadow) {
  const u32 dstattr = attr_[addr];
  u32 attr = (polyattr & 0xE0F0) | ((polyattr >> 8) & 0xFF0000) | (1u << 22) | (dstattr & 0xFF007F0F);   // the destination keeps its edge flags, coverage and edge direction
  if (shadow) {
    // Shadows skip pixels of their own polygon id, opaque or translucent.
    if (dstattr & (1u << 22)) { if ((dstattr & 0x007F0000) == (attr & 0x007F0000)) return; }
    else if ((dstattr & 0x3F000000) == (polyattr & 0x3F000000)) return;
  } else if ((dstattr & 0x007F0000) == (attr & 0x007F0000)) return;   // equal translucent ids don't blend
  if (!(dstattr & (1u << 15))) attr &= ~(1u << 15);
  color = alpha_blend(dispcnt_, color, color_[addr], color >> 24);
  if (z != 0xFFFFFFFFu) depth_[addr] = z;
  color_[addr] = color;
  attr_[addr] = attr;
}

// ---- polygon setup ------------------------------------------------------------------

void Renderer3D::refresh_edge_state(Edge& e) const {
  const Polygon& p = *e.poly;
  e.vcl = &gx_->vertex(p.vtx[e.cur_vl]); e.vnl = &gx_->vertex(p.vtx[e.next_vl]);
  e.vcr = &gx_->vertex(p.vtx[e.cur_vr]); e.vnr = &gx_->vertex(p.vtx[e.next_vr]);
  e.wcl = p.w[e.cur_vl]; e.wnl = p.w[e.next_vl];
  e.wcr = p.w[e.cur_vr]; e.wnr = p.w[e.next_vr];
  e.zcl = p.z[e.cur_vl]; e.znl = p.z[e.next_vl];
  e.zcr = p.z[e.cur_vr]; e.znr = p.z[e.next_vr];
  e.nx_l = e.left.negative  || !e.left.xmajor;
  e.nx_r = e.right.negative || !e.right.xmajor;
  e.px_l = !e.left.negative  && e.left.xmajor;
  e.px_r = !e.right.negative && e.right.xmajor;
  e.lneg_xm = e.left.negative && e.left.xmajor;
  e.lxm = e.left.xmajor; e.rxm = e.right.xmajor;
  e.same_incr = e.left.increment == e.right.increment;
  e.l_incr0 = e.left.increment == 0;
  e.r_incr0 = e.right.increment == 0;
  e.next_sx_differ = e.vnl->sx != e.vnr->sx;
}

void Renderer3D::setup_left_edge(Edge& e, s32 y) const {
  const Polygon& p = *e.poly;
  while (y >= gx_->vertex(p.vtx[e.next_vl]).sy && e.cur_vl != p.vbot) {
    e.cur_vl = e.next_vl;
    if (p.facing) { e.next_vl = e.cur_vl + 1; if (e.next_vl >= p.nverts) e.next_vl = 0; }
    else { e.next_vl = e.cur_vl - 1; if (static_cast<s32>(e.next_vl) < 0) e.next_vl = p.nverts - 1; }
  }
  const Vertex &a = gx_->vertex(p.vtx[e.cur_vl]), &b = gx_->vertex(p.vtx[e.next_vl]);
  e.xl = e.left.setup(a.sx, b.sx, a.sy, b.sy, p.w[e.cur_vl], p.w[e.next_vl], y, p.wbuffer);
  refresh_edge_state(e);
}

void Renderer3D::setup_right_edge(Edge& e, s32 y) const {
  const Polygon& p = *e.poly;
  while (y >= gx_->vertex(p.vtx[e.next_vr]).sy && e.cur_vr != p.vbot) {
    e.cur_vr = e.next_vr;
    if (p.facing) { e.next_vr = e.cur_vr - 1; if (static_cast<s32>(e.next_vr) < 0) e.next_vr = p.nverts - 1; }
    else { e.next_vr = e.cur_vr + 1; if (e.next_vr >= p.nverts) e.next_vr = 0; }
  }
  const Vertex &a = gx_->vertex(p.vtx[e.cur_vr]), &b = gx_->vertex(p.vtx[e.next_vr]);
  e.xr = e.right.setup(a.sx, b.sx, a.sy, b.sy, p.w[e.cur_vr], p.w[e.next_vr], y, p.wbuffer);
  refresh_edge_state(e);
}

// Reset a polygon's edge cursors to its top line (as setup_polygon leaves
// them). Needed because a polygon whose ytop falls in the overlap between
// two bins claimed by the same worker gets entered twice.
void Renderer3D::rewind_edge(Edge& e) {
  const Polygon& p = *e.poly;
  const u32 n = p.nverts;
  u32 vtop = p.vtop, vbot = p.vbot;
  e.cur_vl = vtop; e.cur_vr = vtop;
  if (p.facing) {
    e.next_vl = e.cur_vl + 1; if (e.next_vl >= n) e.next_vl = 0;
    e.next_vr = e.cur_vr - 1; if (static_cast<s32>(e.next_vr) < 0) e.next_vr = n - 1;
  } else {
    e.next_vl = e.cur_vl - 1; if (static_cast<s32>(e.next_vl) < 0) e.next_vl = n - 1;
    e.next_vr = e.cur_vr + 1; if (e.next_vr >= n) e.next_vr = 0;
  }
  if (p.ybot == p.ytop) {
    // Flat polygon: a single span from the leftmost to the rightmost vertex.
    vtop = 0; vbot = 0;
    for (u32 i : {1u, n - 1}) {
      if (gx_->vertex(p.vtx[i]).sx < gx_->vertex(p.vtx[vtop]).sx) vtop = i;
      if (gx_->vertex(p.vtx[i]).sx > gx_->vertex(p.vtx[vbot]).sx) vbot = i;
    }
    e.cur_vl = vtop; e.next_vl = vtop; e.cur_vr = vbot; e.next_vr = vbot;
    e.xl = e.left.setup_dummy(gx_->vertex(p.vtx[e.cur_vl]).sx, p.wbuffer);
    e.xr = e.right.setup_dummy(gx_->vertex(p.vtx[e.cur_vr]).sx, p.wbuffer);
  } else {
    setup_left_edge(e, p.ytop);
    setup_right_edge(e, p.ytop);
  }
  refresh_edge_state(e);
}

void Renderer3D::setup_polygon(Edge& e, const Polygon& p) {
  setup_shade(e.sh, p);
  init_edges(e, p);
}

void Renderer3D::init_edges(Edge& e, const Polygon& p) {
  const u32 n = p.nverts;
  u32 vtop = p.vtop, vbot = p.vbot;
  e.poly = &p;
  e.cur_vl = vtop; e.cur_vr = vtop;
  if (p.facing) {
    e.next_vl = e.cur_vl + 1; if (e.next_vl >= n) e.next_vl = 0;
    e.next_vr = e.cur_vr - 1; if (static_cast<s32>(e.next_vr) < 0) e.next_vr = n - 1;
  } else {
    e.next_vl = e.cur_vl - 1; if (static_cast<s32>(e.next_vl) < 0) e.next_vl = n - 1;
    e.next_vr = e.cur_vr + 1; if (e.next_vr >= n) e.next_vr = 0;
  }
  if (p.ybot == p.ytop) {
    // Flat polygon: a single span from the leftmost to the rightmost vertex.
    vtop = 0; vbot = 0;
    for (u32 i : {1u, n - 1}) {
      if (gx_->vertex(p.vtx[i]).sx < gx_->vertex(p.vtx[vtop]).sx) vtop = i;
      if (gx_->vertex(p.vtx[i]).sx > gx_->vertex(p.vtx[vbot]).sx) vbot = i;
    }
    e.cur_vl = vtop; e.next_vl = vtop; e.cur_vr = vbot; e.next_vr = vbot;
    e.xl = e.left.setup_dummy(gx_->vertex(p.vtx[e.cur_vl]).sx, p.wbuffer);
    e.xr = e.right.setup_dummy(gx_->vertex(p.vtx[e.cur_vr]).sx, p.wbuffer);
  } else {
    setup_left_edge(e, p.ytop);
    setup_right_edge(e, p.ytop);
  }
  refresh_edge_state(e);
}

// ---- scanline rendering ------------------------------------------------------------

// Span stage: perspective factor, depth, and (optionally) attributes for
// [xa, xb) of span [xstart, xend], via kern::active (Interp<0> batched).
// fac_bound: upper bound on span_factor's output over 0<=xv<xdiff, used by
// the attribute kernels' multiply (kernels.h). 256 when xdiff*max(wl,wr) <
// 2^24 (no wraparound in the numerator/denominator); otherwise unbounded (~0u).
u32 Renderer3D::fac_bound(s32 xdiff, s32 wl, s32 wr) {
#if defined(__arm__)
  const u64 wmax = std::max(static_cast<u32>(wl), static_cast<u32>(wr));
  return static_cast<u64>(static_cast<u32>(xdiff)) * wmax < (u64{1} << 24) ? 256u : ~0u;
#else
  (void)xdiff; (void)wl; (void)wr;
  return ~0u;   // only ARMv7 kernels use a bound
#endif
}

bool Renderer3D::span_stage(SpanBuf& sb, s32 xstart, s32 xend, s32 xa, s32 xb, s32 wl, s32 wr, s32 zl, s32 zr, bool wbuffer,
                            const s32* al, const s32* ar, bool with_attrs, u32 off) const {
  // x0 is the screen x mapping to buffer index 0; offset by `off` for a
  // span staged at a batch offset.
  sb.x0 = xa - static_cast<s32>(off);
  const u32 n = static_cast<u32>(xb - xa);
  const s32 xdiff = (xend + 1) - xstart;
  const s32 xv0 = xa - xstart;
  // Factor feeds span_attr_persp (w-buffer depth) and perspective attribute
  // kernels. ARMv7 only computes it over the whole span when w-buffered and
  // depths differ; AArch64 always keeps it over the whole span.
#if defined(__arm__)
  const bool use_factor = xdiff != 0 && wbuffer && zl != zr;
#else
  const bool linear = (wl == wr) && !(wl & 0x7F) && !(wr & 0x7F);
  const bool use_factor = xdiff != 0 && (!linear || (wbuffer && zl != zr));
#endif
  if (use_factor) kern::active::span_factor(xv0, n, xdiff, wl, wl, wr, sb.fac + off);
  if (xdiff == 0 || zl == zr) kern::active::span_z_const(zl, n, sb.z + off);
  else if (wbuffer) kern::active::span_attr_persp(zl, zr, sb.fac + off, n, sb.z + off, fac_bound(xdiff, wl, wr));
  else kern::active::span_z_linear(zl, zr, xv0, n, xdiff, (1 << 22) / xdiff, sb.z + off);
  if (with_attrs) span_attrs(sb, xstart, xend, xa, xb, wl, wr, al, ar, false, false, use_factor);
  return use_factor;
}

// Constant-attribute fills for span_attrs. Buffers carry 16 entries of slack
// past any staged span, so `n` is rounded up for whole-vector stores.
namespace {
[[gnu::always_inline]] inline void fill_rgb_const(u8* vr, u8* vg, u8* vb, u32 n, const s32* a) {
#if DSPERATE_NEON
  const uint8x16_t r = vdupq_n_u8(static_cast<u8>(static_cast<u32>(a[0]) >> 3));
  const uint8x16_t g = vdupq_n_u8(static_cast<u8>(static_cast<u32>(a[1]) >> 3));
  const uint8x16_t b = vdupq_n_u8(static_cast<u8>(static_cast<u32>(a[2]) >> 3));
  for (u32 i = 0; i < n; i += 16) { vst1q_u8(vr + i, r); vst1q_u8(vg + i, g); vst1q_u8(vb + i, b); }
#else
  const u32 fill = (n + 7) & ~7u;
  std::memset(vr, static_cast<u8>((static_cast<u32>(a[0]) >> 3) & 0xFF), fill);
  std::memset(vg, static_cast<u8>((static_cast<u32>(a[1]) >> 3) & 0xFF), fill);
  std::memset(vb, static_cast<u8>((static_cast<u32>(a[2]) >> 3) & 0xFF), fill);
#endif
}
[[gnu::always_inline]] inline void fill_st_const(s16* sc, s16* tc, u32 n, const s32* a) {
#if DSPERATE_NEON
  const int16x8_t s = vdupq_n_s16(static_cast<s16>(a[3])), t = vdupq_n_s16(static_cast<s16>(a[4]));
  for (u32 i = 0; i < n; i += 8) { vst1q_s16(sc + i, s); vst1q_s16(tc + i, t); }
#else
  for (u32 i = 0; i < n; ++i) { sc[i] = static_cast<s16>(a[3]); tc[i] = static_cast<s16>(a[4]); }
#endif
}
} // namespace

// Live 16-pixel groups of the pass plane over [0, n): fn(k, len) once per
// maximal run of groups holding any candidate. The per-pixel stages only feed
// the resolve, which never reads a pixel whose pass byte is zero, and every
// kernel here computes each pixel from its own position, so the dead groups
// (occluded pixels inside the candidate range: about a third of GS:DD's
// texel work) can be left unstaged. Reads up to 15 bytes past n (buffer slack).
template <typename Fn>
[[gnu::always_inline]] inline void live_runs(const u8* pass, u32 n, Fn&& fn) {
  auto dead = [pass](u32 k) { u64 a, b; std::memcpy(&a, pass + k, 8); std::memcpy(&b, pass + k + 8, 8); return (a | b) == 0; };
  u32 k = 0;
  while (k < n) {
    if (dead(k)) { k += 16; continue; }
    const u32 start = k;
    for (k += 16; k < n && !dead(k); k += 16) {}
    fn(start, std::min(k, n) - start);
  }
}

// The five attributes for screen pixels [ca, cb) of the span (a sub-range of
// the staged span, normally the depth pre-pass's candidate range).
void Renderer3D::span_attrs(SpanBuf& sb, s32 xstart, s32 xend, s32 ca, s32 cb, s32 wl, s32 wr, const s32* al, const s32* ar, bool attrs_constant, bool rgb_constant, bool fac_ready) const {
  const u32 off = static_cast<u32>(ca - sb.x0), n = static_cast<u32>(cb - ca);
  const s32 xdiff = (xend + 1) - xstart;
  const s32 xv0 = ca - xstart;

  if (attrs_constant || (al[0] == ar[0] && al[1] == ar[1] && al[2] == ar[2] &&
      al[3] == ar[3] && al[4] == ar[4])) {
    fill_rgb_const(sb.vr + off, sb.vg + off, sb.vb + off, n, al);
    fill_st_const(sb.sc + off, sb.tc + off, n, al);
    return;
  }
  const bool linear = (wl == wr) && !(wl & 0x7F) && !(wr & 0x7F);
  if (xdiff != 0 && !linear) {
#if defined(__arm__)
    if (!fac_ready) kern::active::span_factor(xv0, n, xdiff, wl, wl, wr, sb.fac + off);
#else
    (void)fac_ready;   // span_stage staged it (ARMv7 alone defers it to here)
#endif
    if (rgb_constant || (al[0] == ar[0] && al[1] == ar[1] && al[2] == ar[2])) {
      prof::add(prof::C_SPAN_FLAT_RGB, 1);
      fill_rgb_const(sb.vr + off, sb.vg + off, sb.vb + off, n, al);
      const u32 fmax = fac_bound(xdiff, wl, wr);
      live_runs(sb.pass + off, n, [&](u32 k, u32 len) { kern::active::span_attrs2n(al, ar, sb.fac + off + k, len, sb.sc + off + k, sb.tc + off + k, fmax); });
      return;
    }
    prof::add(prof::C_SPAN_LERP_RGB, 1);
    const u32 fmax = fac_bound(xdiff, wl, wr);
    live_runs(sb.pass + off, n, [&](u32 k, u32 len) {
      kern::active::span_attrs5n(al, ar, sb.fac + off + k, len, sb.vr + off + k, sb.vg + off + k, sb.vb + off + k, sb.sc + off + k, sb.tc + off + k, fmax);
    });
    return;
  }
  if (xdiff == 0) {
    fill_rgb_const(sb.vr + off, sb.vg + off, sb.vb + off, n, al);
    fill_st_const(sb.sc + off, sb.tc + off, n, al);
    return;
  }
  if (rgb_constant || (al[0] == ar[0] && al[1] == ar[1] && al[2] == ar[2])) {
    prof::add(prof::C_SPAN_FLAT_RGB, 1);
    fill_rgb_const(sb.vr + off, sb.vg + off, sb.vb + off, n, al);
    live_runs(sb.pass + off, n, [&](u32 k, u32 len) { kern::active::span_attrs2n_lin(al, ar, xv0 + static_cast<s32>(k), len, xdiff, sb.sc + off + k, sb.tc + off + k); });
    return;
  }
  prof::add(prof::C_SPAN_LERP_RGB, 1);
  live_runs(sb.pass + off, n, [&](u32 k, u32 len) {
    kern::active::span_attrs5n_lin(al, ar, xv0 + static_cast<s32>(k), len, xdiff, sb.vr + off + k, sb.vg + off + k, sb.vb + off + k, sb.sc + off + k, sb.tc + off + k);
  });
}

void Renderer3D::render_shadow_mask_line(Edge& e, s32 y) {
  const Polygon& p = *e.poly;
  u32 polyalpha = (p.attr >> 16) & 0x1F;
  const bool wireframe = polyalpha == 0;

  const u32 srow = static_cast<u32>((y + 1) & (RING - 1));
  u8* const shadow_stencil = &stencil_[256 * srow];
  if (!prev_shadow_mask_[srow]) std::memset(shadow_stencil, 0, 256);
  prev_shadow_mask_[srow] = true;

  if (p.ytop != p.ybot) {
    if (y >= gx_->vertex(p.vtx[e.next_vl]).sy && e.cur_vl != p.vbot) setup_left_edge(e, y);
    if (y >= gx_->vertex(p.vtx[e.next_vr]).sy && e.cur_vr != p.vbot) setup_right_edge(e, y);
  }
  s32 xstart = e.xl, xend = e.xr;
  s32 wl = e.left.interp.interpolate(p.w[e.cur_vl], p.w[e.next_vl]);
  s32 wr = e.right.interp.interpolate(p.w[e.cur_vr], p.w[e.next_vr]);
  s32 zl = e.left.interp.interpolate_z(p.z[e.cur_vl], p.z[e.next_vl]);
  s32 zr = e.right.interp.interpolate_z(p.z[e.cur_vr], p.z[e.next_vr]);
  if (e.right.increment == 0 && (e.left.increment != 0 || xstart != xend) && xend != 0) --xend;

  bool l_fill, r_fill; s32 l_len, r_len, l_cov, r_cov;
  const bool always_fill = (dispcnt_ & ((1 << 4) | (1 << 5))) || (polyalpha < 31 && (dispcnt_ & (1 << 3))) || wireframe;
  if (xstart > xend) {
    const Vertex &vlnext = gx_->vertex(p.vtx[e.next_vr]), &vrnext = gx_->vertex(p.vtx[e.next_vl]);
    e.right.edge_params<true>(false, &l_len, &l_cov);
    e.left.edge_params<true>(false, &r_len, &r_cov);
    std::swap(xstart, xend); std::swap(wl, wr); std::swap(zl, zr);
    if (always_fill) { l_fill = r_fill = true; }
    else {
      l_fill = (e.right.negative || !e.right.xmajor) || ((y == p.ybot - 1) && e.right.xmajor && (vlnext.sx != vrnext.sx));
      r_fill = (!e.left.negative && e.left.xmajor) || (!(e.left.negative && e.left.xmajor) && e.right.increment == 0) ||
               ((y == p.ybot - 1) && e.left.xmajor && (vlnext.sx != vrnext.sx));
    }
  } else {
    const Vertex &vlnext = gx_->vertex(p.vtx[e.next_vl]), &vrnext = gx_->vertex(p.vtx[e.next_vr]);
    e.left.edge_params<false>(false, &l_len, &l_cov);
    e.right.edge_params<false>(false, &r_len, &r_cov);
    if (always_fill) { l_fill = r_fill = true; }
    else {
      l_fill = ((e.left.negative || !e.left.xmajor) || ((y == p.ybot - 1) && e.left.xmajor && (vlnext.sx != vrnext.sx))) ||
               ((e.left.increment == e.right.increment) && (xstart + l_len == xend + 1));
      r_fill = (!e.right.negative && e.right.xmajor) || (e.right.increment == 0) ||
               ((y == p.ybot - 1) && e.right.xmajor && (vlnext.sx != vrnext.sx));
    }
  }

  if (wireframe) polyalpha = 31;
  if (polyalpha <= rs_->alpha_ref) { e.xl = e.left.step(); e.xr = e.right.step(); return; }

  int yedge = 0;
  if (y == p.ytop) yedge = 0x4; else if (y == p.ybot - 1) yedge = 0x8;
  s32 x = xstart;
  if (x < 0) x = 0;
  const s32 xa = x, xb = std::min(xend + 1, 256);
  SpanBuf sb;
  if (xb > xa) span_stage(sb, xstart, xend, xa, xb, wl, wr, zl, zr, p.wbuffer, nullptr, nullptr, false, 0);
  const int mode = pick_depth_mode(p);

  // Set stencil bits where the depth test fails; draw nothing. Bit 2 (the
  // pixel underneath) only ever steers writes to the under layer, which is
  // dead without AA -- see dispcnt_.
  const bool under = dispcnt_ & (1 << 4);
  const u32 row = row_of(y) + 1;
  auto stencil_span = [&](s32 xlimit) {
    for (; x < xlimit; ++x) {
      u32 addr = row + static_cast<u32>(x);
      const s32 z = sb.z[x - sb.x0];
      const u32 dstattr = attr_[addr];
      auto fails = [&](u32 a, u32 da) {
        switch (mode) {
        case 0: return !depth_pass<0>(a, z, da);
        case 1: return !depth_pass<1>(a, z, da);
        case 2: return !depth_pass<2>(a, z, da);
        default: return !depth_pass<3>(a, z, da);
        }
      };
      if (fails(addr, dstattr)) shadow_stencil[x] = 1;
      if (under && (dstattr & 0xF)) {
        addr += RSIZE;
        if (fails(addr, attr_[addr])) shadow_stencil[x] |= 2;
      }
    }
  };
  s32 xlimit = std::min({xstart + l_len, xend + 1, 256});
  if (!l_fill) x = xlimit; else stencil_span(xlimit);
  xlimit = std::min({xend - r_len + 1, xend + 1, 256});
  if (wireframe && !yedge) x = std::max(x, xlimit); else stencil_span(xlimit);
  xlimit = std::min(xend + 1, 256);
  if (r_fill) stencil_span(xlimit);

  e.xl = e.left.step();
  e.xr = e.right.step();
}

// Per-pixel resolve of [xa, xb): stencil, depth test (top then under pixel),
// shading, alpha test, opaque/translucent writes. part: 0=left edge, 1=inside, 2=right edge.
template <int mode, bool textured, bool aa, bool shadow>
void Renderer3D::resolve_span(const Shade& sh, const SpanBuf& sb, s32 y, s32 xa, s32 xb, int part, int edge, s32 l_cov, s32 r_cov, s32& xcov) {
  const u32 polyattr = sh.polyattr;
  const u8* stencil = &stencil_[256 * static_cast<u32>((y + 1) & (RING - 1))];
  const u32 row = row_of(y) + 1;
  const u8* ra = sb.vr; const u8* ga = sb.vg; const u8* ba = sb.vb;
  const s16* sa = sb.sc; const s16* ta = sb.tc;
  u32 resolved = 0;                // counted once after the loop, not per pixel
  for (s32 x = xa; x < xb; ++x) {
    const u32 i = static_cast<u32>(x - sb.x0);
    if (!sb.pass[i]) continue;    // neither the top pixel nor the one underneath can take it
    u32 addr = row + static_cast<u32>(x);
    u32 dstattr = attr_[addr];
    if (shadow) {
      const u8 st = stencil[x];
      if (!st) continue;
      if (!(st & 1)) { if (!aa) continue; addr += RSIZE; }   // under layer only: dead without AA
      if (!(st & 2)) dstattr &= ~0xFu;      // no shadow under anti-aliased edges
    }
    const s32 z = sb.z[i];
    if (!depth_pass<mode>(addr, z, dstattr)) {
      if (!aa || !(dstattr & 0xF) || addr >= static_cast<u32>(RSIZE)) continue;
      addr += RSIZE;
      dstattr = attr_[addr];
      if (!depth_pass<mode>(addr, z, dstattr)) continue;
    }
    const u32 vr = ra[i], vg = ga[i], vb = ba[i];
    const s32 s = sa[i], t = ta[i];
    const u32 color = shade_pixel<textured>(sh, vr, vg, vb, s, t);
    ++resolved;
    const u32 alpha = color >> 24;
    if (alpha <= sh.alpha_ref) continue;
    if (alpha == 31) {
      u32 attr = polyattr | edge;
      bool push = false;
      if (aa) {
        if (part == 1) { if (attr & 0xF) { attr |= (0x1F << 8); push = true; } }
        else {
          s32 cov = part == 0 ? l_cov : r_cov;
          if (cov & static_cast<s32>(0x80000000u)) {
            if (part == 0) { cov = xcov >> 5; if (cov > 31) cov = 31; xcov += (l_cov & 0x3FF); }
            else { cov = 0x1F - (xcov >> 5); if (cov < 0) cov = 0; xcov += (r_cov & 0x3FF); }
          }
          attr |= ((cov & 0x1F) << 8);
          push = true;
        }
      }
      if (push && addr < static_cast<u32>(RSIZE)) {
        color_[addr + RSIZE] = color_[addr]; depth_[addr + RSIZE] = depth_[addr]; attr_[addr + RSIZE] = attr_[addr];
      }
      depth_[addr] = z; color_[addr] = color; attr_[addr] = attr;
    } else {
      const u32 zz = (sh.polyattr_z) ? static_cast<u32>(z) : 0xFFFFFFFFu;
      plot_translucent(addr, color, zz, polyattr, shadow);
      if (aa && (dstattr & 0xF) && addr < static_cast<u32>(RSIZE)) plot_translucent(addr + RSIZE, color, zz, polyattr, shadow);
    }
  }
  if (resolved) prof::add(prof::C_RESOLVED_PIXELS, resolved);
}

// Texture half of a Shade: format, size, VRAM addressing, direct host
// pointers. Returns whether the polygon needs the decoded cache, which only
// the emulation thread may resolve (TextureCache::lookup mutates its map);
// render() records pointers once and workers just read them back.
bool Renderer3D::texture_fields(Shade& sh, const Polygon& p) const {
  sh.fmt = (p.texparam >> 26) & 7;
  sh.textured = (dispcnt_ & 1) && sh.fmt != 0;
  sh.base = (p.texparam & 0xFFFF) << 3;
  sh.width = 8 << ((p.texparam >> 20) & 7);
  sh.height = 8 << ((p.texparam >> 23) & 7);
  sh.srep = p.texparam & (1 << 16); sh.sflip = p.texparam & (1 << 18);
  sh.trep = p.texparam & (1 << 17); sh.tflip = p.texparam & (1 << 19);
  sh.alpha0 = (p.texparam & (1 << 29)) ? 0 : 31;
  sh.texpal = p.texpal;
  // Direct pointers: every 16 KB block of the texture's range must be mapped
  // to one bank and follow the previous one in host memory.
  auto direct_range = [](const VramView& v, u32 addr, u32 len) -> const u8* {
    addr &= v.addr_mask();
    if (addr + len > v.size) return nullptr;
    const u8* p0 = v.ptr[addr / VramView::BLOCK];
    if (!p0) return nullptr;
    for (u32 b = addr / VramView::BLOCK + 1; b <= (addr + len - 1) / VramView::BLOCK; ++b)
      if (v.ptr[b] != p0 + (b - addr / VramView::BLOCK) * VramView::BLOCK) return nullptr;
    return p0 + (addr & (VramView::BLOCK - 1));
  };
  sh.tex_ptr = nullptr; sh.pal_ptr = nullptr; sh.texels = nullptr;
  sh.texv = texv_; sh.palv = palv_; sh.vm = vm_;
  if (sh.textured && sh.fmt != 5) {
    static const u32 bpp_num[8] = {0, 8, 2, 4, 8, 0, 8, 16};   // bits per texel
    const u32 bytes = (static_cast<u32>(sh.width * sh.height) * bpp_num[sh.fmt]) / 8;
    sh.tex_ptr = direct_range(*texv_, sh.base, bytes);
    const u32 pal_bytes = sh.fmt == 2 ? 8 : (sh.fmt == 3 ? 32 : (sh.fmt == 6 ? 16 : (sh.fmt == 1 ? 64 : 512)));
    const u32 pal_addr = sh.fmt == 2 ? (sh.texpal << 3) : (sh.texpal << 4);
    sh.pal_ptr = reinterpret_cast<const u16*>(direct_range(*palv_, pal_addr, pal_bytes));
  }
  // Decoded cache wins for the compressed format and any texture the direct
  // pointers can't cover; other formats keep the cheaper direct path.
  return sh.textured && (sh.fmt == 5 || !sh.tex_ptr || !sh.pal_ptr);
}

void Renderer3D::setup_shade(Shade& sh, const Polygon& p) {
  sh.polyattr = p.attr & 0x3F008000;
  if (!p.facing) sh.polyattr |= (1 << 4);
  sh.polyattr_z = (p.attr & (1 << 11)) != 0;
  sh.polyalpha = (p.attr >> 16) & 0x1F;
  sh.wireframe = sh.polyalpha == 0;
  sh.shadow = p.shadow;
  sh.dispcnt = dispcnt_;   // AA bit as the raster honours it, not as written
  sh.alpha_ref = rs_->alpha_ref;
  sh.blendmode = (p.attr >> 4) & 3;
  sh.highlight = sh.dispcnt & (1 << 1);
  sh.toon = rs_->toon.data();
  const bool cached = texture_fields(sh, p);
  // Decided once here so span_attrs can skip the comparison every scanline.
  sh.attrs_constant = true;
  sh.rgb_constant = true;
  const Vertex& v0 = gx_->vertex(p.vtx[0]);
  for (u32 i = 1; i < p.nverts; ++i) {
    const Vertex& v = gx_->vertex(p.vtx[i]);
    for (int c = 0; c < 3; ++c) {
      if (v.fcol[c] != v0.fcol[c]) sh.rgb_constant = false;
    }
    if (v.tex[0] != v0.tex[0] || v.tex[1] != v0.tex[1]) sh.attrs_constant = false;
  }
  sh.attrs_constant = sh.rgb_constant && sh.attrs_constant;
  // Cache resolved on the emulation thread (render()); band workers only read the pointer.
  if (cached && texels_in_) sh.texels = setup_poly_ < texels_in_->size() ? (*texels_in_)[setup_poly_] : nullptr;
#if DSPERATE_NEON
  sh.gather4 = select_gather4(sh);
  sh.vec = !sh.wireframe;   // toon / highlight (blendmode 2) are vector stages in flush_batch; shadows via their pre-pass
#else
  sh.gather4 = nullptr;
  sh.vec = false;
#endif
  sh.always_fill = (sh.dispcnt & ((1 << 4) | (1 << 5))) || (sh.polyalpha < 31 && (sh.dispcnt & (1 << 3))) || sh.wireframe;
  // Provably all-opaque: alpha 31 + (decal, or a format whose texel alpha is
  // only 0-or-31); alpha-0 lanes never reach the resolve (span_shade narrows
  // the pass plane), so the opaque resolve skips alpha logic entirely.
  sh.opaque = sh.polyalpha == 31 && (!sh.textured || (sh.blendmode & 1) || (sh.fmt != 1 && sh.fmt != 6));
  sh.polydump = 0;
  if (poly_dump() && list_polys_) {
    u32 n = 0;
    for (u32 i = 0; i < setup_poly_ && i < list_count_; ++i) n += !list_polys_[i]->degenerate;
    sh.polydump = 0x80000000u | (poly_dump_mode() == 2 ? 0x40000000u : 0u) | (n & 63u) | (((n >> 6) & 63u) << 8);
  }
  sh.mode = pick_depth_mode(p);
  sh.resolve = select_resolve(sh);
}


#if DSPERATE_NEON
namespace {
// Exclusive prefix count of set lanes, and the total.
inline uint32x4_t prefix_exclusive(uint32x4_t ones, u32* total) {
  const uint32x4_t zero = vdupq_n_u32(0);
  uint32x4_t s1 = vaddq_u32(ones, vextq_u32(zero, ones, 3));
  s1 = vaddq_u32(s1, vextq_u32(zero, s1, 2));          // inclusive scan
  *total = vgetq_lane_u32(s1, 3);
  return vsubq_u32(s1, ones);
}
}

// Four texels for one (format, S wrap, T wrap) combination, chosen once per
// polygon (Shade::gather4), wrap/decode resolved at compile time. Direct host
// pointers only; the compressed format and non-contiguous textures take the
// per-lane sampler below.
namespace {
enum Wrap { CLAMP = 0, REPEAT = 1, FLIP = 2 };
// Compressed format caches the last decoded 4x4 block's colour table in
// `scratch` (adjacent lanes usually share one); other formats ignore it.
struct Tex5Block { u32 key; u32 colour[4]; u32 alpha[4]; };

template <int wrap> inline int32x4_t wrap_lanes(int32x4_t v, int32x4_t size, int32x4_t size1) {
  if constexpr (wrap == REPEAT) return vandq_s32(v, size1);
  else if constexpr (wrap == FLIP) { const int32x4_t m = vandq_s32(v, size1); return vbslq_s32(vtstq_s32(v, size), vsubq_s32(size1, m), m); }
  else return vminq_s32(vmaxq_s32(v, vdupq_n_s32(0)), size1);
}

// One 4x4 block of the compressed format: its palette-info halfword lives
// in texture slot 1 at half the block's offset, and picks the palette base
// and one of four colour modes (GBATEK "Texture Format 5").
inline void tex5_decode_block(const Renderer3D::Shade& sh, u32 block, Tex5Block& b) {
  b.key = block;
  u32 slot1 = 0x20000 + ((block & 0x1FFFC) >> 1);
  if (block >= 0x40000) slot1 += 0x10000;
  const u16 palinfo = vram_fetch16(*sh.vm, *sh.texv, slot1);
  const u32 base = (sh.texpal << 4) + ((palinfo & 0x3FFF) << 2), mode = palinfo >> 14;
  const u32 c0 = vram_fetch16(*sh.vm, *sh.palv, base), c1 = vram_fetch16(*sh.vm, *sh.palv, base + 2);
  auto mix = [&](u32 ma, u32 mb, u32 shift) -> u32 {
    const u32 r = ((c0 & 0x1F) * ma + (c1 & 0x1F) * mb) >> shift;
    const u32 g = (((c0 & 0x3E0) * ma + (c1 & 0x3E0) * mb) >> shift) & 0x3E0;
    const u32 bl = (((c0 & 0x7C00) * ma + (c1 & 0x7C00) * mb) >> shift) & 0x7C00;
    return r | g | bl;
  };
  b.colour[0] = c0; b.colour[1] = c1;
  b.alpha[0] = b.alpha[1] = b.alpha[2] = 31;
  switch (mode) {
  case 0:  b.colour[2] = vram_fetch16(*sh.vm, *sh.palv, base + 4); b.colour[3] = 0; b.alpha[3] = 0; break;
  case 1:  b.colour[2] = mix(1, 1, 1);                              b.colour[3] = 0; b.alpha[3] = 0; break;
  case 2:  b.colour[2] = vram_fetch16(*sh.vm, *sh.palv, base + 4); b.colour[3] = vram_fetch16(*sh.vm, *sh.palv, base + 6); b.alpha[3] = 31; break;
  default: b.colour[2] = mix(5, 3, 3);                              b.colour[3] = mix(3, 5, 3); b.alpha[3] = 31; break;
  }
}

template <int fmt, int swrap, int twrap>
void gather4_impl(const Renderer3D::Shade& sh, const s16* sa, const s16* ta, uint32x4_t& colour, uint32x4_t& alpha, Tex5Block* scratch) {
  const int32x4_t w = vdupq_n_s32(sh.width), h = vdupq_n_s32(sh.height);
  const int32x4_t w1 = vdupq_n_s32(sh.width - 1), h1 = vdupq_n_s32(sh.height - 1);
  // (s16)coord >> 4, as the hardware truncates the interpolated coordinate.
  const int32x4_t sv = wrap_lanes<swrap>(vshrq_n_s32(vmovl_s16(vld1_s16(sa)), 4), w, w1);
  const int32x4_t tv = wrap_lanes<twrap>(vshrq_n_s32(vmovl_s16(vld1_s16(ta)), 4), h, h1);
  const uint32x4_t offv = vreinterpretq_u32_s32(vmlaq_s32(sv, tv, w));
  const u32 o0 = vgetq_lane_u32(offv, 0), o1 = vgetq_lane_u32(offv, 1), o2 = vgetq_lane_u32(offv, 2), o3 = vgetq_lane_u32(offv, 3);
  const u8* tp = sh.tex_ptr; const u16* pp = sh.pal_ptr;
  (void)o0; (void)o1; (void)o2; (void)o3; (void)tp; (void)pp; (void)scratch;
  u32 c0, c1, c2, c3, a0, a1, a2, a3;
  if constexpr (fmt == 1) {          // A3I5
    const u32 p0 = tp[o0], p1 = tp[o1], p2 = tp[o2], p3 = tp[o3];
    a0 = ((p0 >> 3) & 0x1C) + (p0 >> 6); a1 = ((p1 >> 3) & 0x1C) + (p1 >> 6); a2 = ((p2 >> 3) & 0x1C) + (p2 >> 6); a3 = ((p3 >> 3) & 0x1C) + (p3 >> 6);
    c0 = pp[p0 & 0x1F]; c1 = pp[p1 & 0x1F]; c2 = pp[p2 & 0x1F]; c3 = pp[p3 & 0x1F];
  } else if constexpr (fmt == 2) {   // 4 colours, 2 bits per texel
    const uint32x4_t sl = vreinterpretq_u32_s32(sv);
    const u32 alpha0 = sh.alpha0;
    const u32 p0 = (tp[o0 >> 2] >> ((vgetq_lane_u32(sl, 0) & 3) << 1)) & 3, p1 = (tp[o1 >> 2] >> ((vgetq_lane_u32(sl, 1) & 3) << 1)) & 3;
    const u32 p2 = (tp[o2 >> 2] >> ((vgetq_lane_u32(sl, 2) & 3) << 1)) & 3, p3 = (tp[o3 >> 2] >> ((vgetq_lane_u32(sl, 3) & 3) << 1)) & 3;
    a0 = p0 ? 31 : alpha0; a1 = p1 ? 31 : alpha0; a2 = p2 ? 31 : alpha0; a3 = p3 ? 31 : alpha0;
    c0 = pp[p0]; c1 = pp[p1]; c2 = pp[p2]; c3 = pp[p3];
  } else if constexpr (fmt == 3) {   // 16 colours, 4 bits per texel
    const uint32x4_t sl = vreinterpretq_u32_s32(sv);
    const u32 alpha0 = sh.alpha0;
    const u32 p0 = (tp[o0 >> 1] >> ((vgetq_lane_u32(sl, 0) & 1) << 2)) & 0xF, p1 = (tp[o1 >> 1] >> ((vgetq_lane_u32(sl, 1) & 1) << 2)) & 0xF;
    const u32 p2 = (tp[o2 >> 1] >> ((vgetq_lane_u32(sl, 2) & 1) << 2)) & 0xF, p3 = (tp[o3 >> 1] >> ((vgetq_lane_u32(sl, 3) & 1) << 2)) & 0xF;
    a0 = p0 ? 31 : alpha0; a1 = p1 ? 31 : alpha0; a2 = p2 ? 31 : alpha0; a3 = p3 ? 31 : alpha0;
    c0 = pp[p0]; c1 = pp[p1]; c2 = pp[p2]; c3 = pp[p3];
  } else if constexpr (fmt == 4) {   // 256 colours
    const u32 alpha0 = sh.alpha0;
    const u32 p0 = tp[o0], p1 = tp[o1], p2 = tp[o2], p3 = tp[o3];
    a0 = p0 ? 31 : alpha0; a1 = p1 ? 31 : alpha0; a2 = p2 ? 31 : alpha0; a3 = p3 ? 31 : alpha0;
    c0 = pp[p0]; c1 = pp[p1]; c2 = pp[p2]; c3 = pp[p3];
  } else if constexpr (fmt == 6) {   // A5I3
    const u32 p0 = tp[o0], p1 = tp[o1], p2 = tp[o2], p3 = tp[o3];
    a0 = p0 >> 3; a1 = p1 >> 3; a2 = p2 >> 3; a3 = p3 >> 3;
    c0 = pp[p0 & 7]; c1 = pp[p1 & 7]; c2 = pp[p2 & 7]; c3 = pp[p3 & 7];
  } else if constexpr (fmt == 5) {   // 4x4 compressed: per lane, block table cached
    alignas(16) u32 sl[4], tl[4];
    vst1q_u32(sl, vreinterpretq_u32_s32(sv)); vst1q_u32(tl, vreinterpretq_u32_s32(tv));
    u32 cs[4], as[4];
    for (int k = 0; k < 4; ++k) {
      const u32 ss = sl[k], tt = tl[k];
      const u32 addr = (sh.base + ((tt & 0x3FC) * (static_cast<u32>(sh.width) >> 2)) + (ss & 0x3FC) + (tt & 3)) & 0x7FFFF;
      const u32 block = addr & ~3u;
      if (scratch->key != block) tex5_decode_block(sh, block, *scratch);
      // Texels cannot live in slot 1: the hardware reads zero there.
      const u32 val = (addr >= 0x20000 && addr < 0x40000) ? 0 : ((vram_fetch8(*sh.vm, *sh.texv, addr) >> (2 * (ss & 3))) & 3);
      cs[k] = scratch->colour[val]; as[k] = scratch->alpha[val];
    }
    c0 = cs[0]; c1 = cs[1]; c2 = cs[2]; c3 = cs[3];
    a0 = as[0]; a1 = as[1]; a2 = as[2]; a3 = as[3];
  } else {                           // direct colour
    u16 t0, t1, t2, t3;
    std::memcpy(&t0, tp + o0 * 2, 2); std::memcpy(&t1, tp + o1 * 2, 2); std::memcpy(&t2, tp + o2 * 2, 2); std::memcpy(&t3, tp + o3 * 2, 2);
    a0 = (t0 >> 15) * 31; a1 = (t1 >> 15) * 31; a2 = (t2 >> 15) * 31; a3 = (t3 >> 15) * 31;
    c0 = t0; c1 = t1; c2 = t2; c3 = t3;
  }
  colour = vcombine_u32(vcreate_u32(c0 | (static_cast<u64>(c1) << 32)), vcreate_u32(c2 | (static_cast<u64>(c3) << 32)));
  alpha  = vcombine_u32(vcreate_u32(a0 | (static_cast<u64>(a1) << 32)), vcreate_u32(a2 | (static_cast<u64>(a3) << 32)));
}

template <int swrap, int twrap>
void gather4_cached(const Renderer3D::Shade& sh, const s16* sa, const s16* ta, uint32x4_t& colour, uint32x4_t& alpha, Tex5Block*) {
  const int32x4_t w = vdupq_n_s32(sh.width), h = vdupq_n_s32(sh.height);
  const int32x4_t w1 = vdupq_n_s32(sh.width - 1), h1 = vdupq_n_s32(sh.height - 1);
  const int32x4_t sv = wrap_lanes<swrap>(vshrq_n_s32(vmovl_s16(vld1_s16(sa)), 4), w, w1);
  const int32x4_t tv = wrap_lanes<twrap>(vshrq_n_s32(vmovl_s16(vld1_s16(ta)), 4), h, h1);
  const uint32x4_t offv = vreinterpretq_u32_s32(vmlaq_s32(sv, tv, w));
  const u32* tp = sh.texels;
  const u32 v0 = tp[vgetq_lane_u32(offv, 0)], v1 = tp[vgetq_lane_u32(offv, 1)], v2 = tp[vgetq_lane_u32(offv, 2)], v3 = tp[vgetq_lane_u32(offv, 3)];
  const uint32x4_t v = vcombine_u32(vcreate_u32(v0 | (static_cast<u64>(v1) << 32)), vcreate_u32(v2 | (static_cast<u64>(v3) << 32)));
  colour = vandq_u32(v, vdupq_n_u32(0xFFFF));
  alpha = vshrq_n_u32(v, 16);
}
// Whole span's texels in one call (loop over the four-lane bodies above), so
// the resolve loop makes no indirect call per four pixels. `n` rounded up to 4 by caller.
using GatherNFn = void (*)(const Renderer3D::Shade&, const s16*, const s16*, u32, u32*, u32*);
template <int fmt, int swrap, int twrap>
void gatherN_impl(const Renderer3D::Shade& sh, const s16* sa, const s16* ta, u32 n, u32* col, u32* alp) {
  Tex5Block scratch{0xFFFFFFFFu, {}, {}};
  for (u32 i = 0; i < n; i += 4) {
    uint32x4_t c, a;
    gather4_impl<fmt, swrap, twrap>(sh, sa + i, ta + i, c, a, &scratch);
    vst1q_u32(col + i, c); vst1q_u32(alp + i, a);
  }
}
template <int swrap, int twrap>
void gatherN_cached(const Renderer3D::Shade& sh, const s16* sa, const s16* ta, u32 n, u32* col, u32* alp) {
  for (u32 i = 0; i < n; i += 4) {
    uint32x4_t c, a;
    gather4_cached<swrap, twrap>(sh, sa + i, ta + i, c, a, nullptr);
    vst1q_u32(col + i, c); vst1q_u32(alp + i, a);
  }
}
constexpr GatherNFn gatherN_cached_wraps(int swrap, int twrap) {
  constexpr GatherNFn t[3][3] = {
    {gatherN_cached<CLAMP, CLAMP>,  gatherN_cached<CLAMP, REPEAT>,  gatherN_cached<CLAMP, FLIP>},
    {gatherN_cached<REPEAT, CLAMP>, gatherN_cached<REPEAT, REPEAT>, gatherN_cached<REPEAT, FLIP>},
    {gatherN_cached<FLIP, CLAMP>,   gatherN_cached<FLIP, REPEAT>,   gatherN_cached<FLIP, FLIP>},
  };
  return t[swrap][twrap];
}
template <int fmt> constexpr GatherNFn gatherN_wraps(int swrap, int twrap) {
  constexpr GatherNFn t[3][3] = {
    {gatherN_impl<fmt, CLAMP, CLAMP>,  gatherN_impl<fmt, CLAMP, REPEAT>,  gatherN_impl<fmt, CLAMP, FLIP>},
    {gatherN_impl<fmt, REPEAT, CLAMP>, gatherN_impl<fmt, REPEAT, REPEAT>, gatherN_impl<fmt, REPEAT, FLIP>},
    {gatherN_impl<fmt, FLIP, CLAMP>,   gatherN_impl<fmt, FLIP, REPEAT>,   gatherN_impl<fmt, FLIP, FLIP>},
  };
  return t[swrap][twrap];
}
} // namespace

const void* Renderer3D::select_gather4(const Shade& sh) {
  const int sw = sh.srep ? (sh.sflip ? FLIP : REPEAT) : CLAMP, tw = sh.trep ? (sh.tflip ? FLIP : REPEAT) : CLAMP;
  if (sh.texels) return reinterpret_cast<const void*>(gatherN_cached_wraps(sw, tw));
  if (sh.fmt == 5) return reinterpret_cast<const void*>(gatherN_wraps<5>(sw, tw));
  if (!sh.tex_ptr || !sh.pal_ptr) return nullptr;
  switch (sh.fmt) {
  case 1: return reinterpret_cast<const void*>(gatherN_wraps<1>(sw, tw));
  case 2: return reinterpret_cast<const void*>(gatherN_wraps<2>(sw, tw));
  case 3: return reinterpret_cast<const void*>(gatherN_wraps<3>(sw, tw));
  case 4: return reinterpret_cast<const void*>(gatherN_wraps<4>(sw, tw));
  case 6: return reinterpret_cast<const void*>(gatherN_wraps<6>(sw, tw));
  case 7: return reinterpret_cast<const void*>(gatherN_wraps<7>(sw, tw));
  default: return nullptr;
  }
}

// Four texels through the per-lane sampler (compressed format, or non-contiguous texture/palette).
inline void Renderer3D::texture_gather4(const Shade& sh, const s16* sa, const s16* ta, u32* colour, u32* alpha) const {
  for (int k = 0; k < 4; ++k) colour[k] = texture_sample(sh, sa[k], ta[k], &alpha[k]);
}

// One call per span; resolve loop then loads texels from the span buffer.
void Renderer3D::span_texels(const Shade& sh, SpanBuf& sb, s32 ca, s32 cb) const {
  const u32 off = static_cast<u32>(ca - sb.x0);
  // Two roundings, deliberately different: the gather (real per-texel work)
  // rounds to 4 to avoid fetching unread texels on typically-short spans;
  // the repack below is cheap ALU so it keeps its 16-wide step.
  const u32 n = static_cast<u32>(cb - ca);
  const u32 n4 = (n + 3) & ~3u;
  const u32 n16 = (n + 15) & ~15u;                         // the buffers carry sixteen entries of slack
  const s16* sa = sb.sc + off; const s16* ta = sb.tc + off;
  u32* col = sb.tcol + off; u32* alp = sb.talp + off;
  // Only the live groups of the pass plane (see live_runs): a dead group's
  // texels are never read, by the shader (which skips it too) or the resolve.
  if (const GatherNFn g = reinterpret_cast<GatherNFn>(sh.gather4)) {
    const prof::Counter c = sh.texels ? prof::C_TEX_FAST : (sh.fmt == 5 ? prof::C_TEX_SLOW_FMT5 : prof::C_TEX_FAST);
    live_runs(sb.pass + off, n, [&](u32 k, u32 len) {
      const u32 len4 = (len + 3) & ~3u;
      g(sh, sa + k, ta + k, len4, col + k, alp + k);
      prof::add(c, len4);
    });
  } else {
    live_runs(sb.pass + off, n, [&](u32 k, u32 len) {
      const u32 len4 = (len + 3) & ~3u;
      prof::add(prof::C_TEX_SLOW_VIEWS, len4);
      for (u32 i = 0; i < len4; i += 4) texture_gather4(sh, sa + k + i, ta + k + i, col + k + i, alp + k + i);
    });
  }
  // The shader reads whole sixteens; the tail past the gather is padding it
  // never looks at, but it has to be a defined value.
  const uint32x4_t zero = vdupq_n_u32(0);
  for (u32 i = n4; i < n16; i += 4) { vst1q_u32(col + i, zero); vst1q_u32(alp + i, zero); }
}

// A texel vector unpacked to the four 6-bit byte planes the shader wants:
// RGB555 in `col`, 5-bit alpha in `alp`, sixteen pixels at a time. Lives here
// rather than in a span plane because span_shade is its only consumer.
[[gnu::always_inline]] inline void texels16(const u32* col, const u32* alp, uint8x16_t out[4]) {
  const uint16x8_t m3e = vdupq_n_u16(0x3E), one16 = vdupq_n_u16(1);
  auto chan = [&](uint16x8_t c, int shift) {
    uint16x8_t v = shift == 0 ? vshlq_n_u16(c, 1) : (shift == 4 ? vshrq_n_u16(c, 4) : vshrq_n_u16(c, 9));
    v = vandq_u16(v, m3e);
    return vaddq_u16(v, vandq_u16(vtstq_u16(v, v), one16));
  };
  const uint16x8_t c0 = vcombine_u16(vmovn_u32(vld1q_u32(col)),     vmovn_u32(vld1q_u32(col + 4)));
  const uint16x8_t c1 = vcombine_u16(vmovn_u32(vld1q_u32(col + 8)), vmovn_u32(vld1q_u32(col + 12)));
  const uint16x8_t a0 = vcombine_u16(vmovn_u32(vld1q_u32(alp)),     vmovn_u32(vld1q_u32(alp + 4)));
  const uint16x8_t a1 = vcombine_u16(vmovn_u32(vld1q_u32(alp + 8)), vmovn_u32(vld1q_u32(alp + 12)));
  out[0] = vcombine_u8(vmovn_u16(chan(c0, 0)), vmovn_u16(chan(c1, 0)));
  out[1] = vcombine_u8(vmovn_u16(chan(c0, 4)), vmovn_u16(chan(c1, 4)));
  out[2] = vcombine_u8(vmovn_u16(chan(c0, 9)), vmovn_u16(chan(c1, 9)));
  out[3] = vcombine_u8(vmovn_u16(a0), vmovn_u16(a1));
}

// Span's shaded colours; decal vs modulate decided once here, not per group.
// Also narrows the pass plane by the alpha test here (alpha isn't known until
// shading), folding in a compare + RMW of the pass byte per 16 pixels so the
// resolve's `pass` pre-test skips whole groups the alpha test would kill.
// Masks both pass bits since resolve gates `m1 | m2` on alpha the same way.
// Vector path only (flush_batch, under sh.vec); other resolves test alpha themselves.
template <bool textured>
void Renderer3D::span_shade(const Shade& sh, SpanBuf& sb, s32 ca, s32 cb) const {
  const u32 off = static_cast<u32>(ca - sb.x0);
  const u32 n = (static_cast<u32>(cb - ca) + 15) & ~15u;
  const u8* ra = sb.vr + off; const u8* ga = sb.vg + off; const u8* ba = sb.vb + off;
  u32* out = sb.col + off;
  u8* pa = sb.pass + off;
  const uint8x16_t vpa = vdupq_n_u8(static_cast<u8>(sh.polyalpha));
  const uint8x16_t vref = vdupq_n_u8(static_cast<u8>(sh.alpha_ref));
  // Keep the alpha lanes and the pass byte together: one compare, one and.
  auto narrow = [&](u32 i, uint8x16_t a) __attribute__((always_inline)) {
    vst1q_u8(pa + i, vandq_u8(vld1q_u8(pa + i), vcgtq_u8(a, vref)));
  };
  // A pixel record is r | g << 8 | b << 16 | a << 24, so four byte planes
  // stored interleaved (st4) are the records themselves.
  // Dead 16-pixel groups of the pass plane (no candidate lane) are skipped:
  // nothing reads their records, and narrow() would only AND zeros.
  auto dead16 = [pa](u32 i) { u64 a, b; std::memcpy(&a, pa + i, 8); std::memcpy(&b, pa + i + 8, 8); return (a | b) == 0; };
  if constexpr (!textured) {
    for (u32 i = 0; i < n; i += 16) {
      if (dead16(i)) continue;
      const uint8x16x4_t rec = {vld1q_u8(ra + i), vld1q_u8(ga + i), vld1q_u8(ba + i), vpa};
      vst4q_u8(reinterpret_cast<u8*>(out + i), rec);
    }
    return;
  }
  const u32* tca = sb.tcol + off; const u32* taca = sb.talp + off;
  const bool decal = sh.blendmode & 1;
  if (!decal) {
    // Modulate: ((t + 1) * (v + 1) - 1) >> 6 is t + v + t*v >> 6, which is an
    // add-long plus a multiply-accumulate-long in byte lanes (both channels
    // are 6-bit, so the product cannot leave 16 bits).
    for (u32 i = 0; i < n; i += 16) {
      if (dead16(i)) continue;
      uint8x16_t ch[4], tv[4];
      texels16(tca + i, taca + i, tv);
      const uint8x16_t vv[4] = {vld1q_u8(ra + i), vld1q_u8(ga + i), vld1q_u8(ba + i), vpa};
      for (int k = 0; k < 4; ++k) {
        uint16x8_t lo = vaddl_u8(vget_low_u8(tv[k]), vget_low_u8(vv[k]));
        uint16x8_t hi = compat::addl_high_u8(tv[k], vv[k]);
        lo = vmlal_u8(lo, vget_low_u8(tv[k]), vget_low_u8(vv[k]));
        hi = compat::mlal_high_u8(hi, tv[k], vv[k]);
        ch[k] = k == 3 ? vcombine_u8(vshrn_n_u16(lo, 5), vshrn_n_u16(hi, 5))
                       : vcombine_u8(vshrn_n_u16(lo, 6), vshrn_n_u16(hi, 6));
      }
      const uint8x16x4_t rec = {ch[0], ch[1], ch[2], ch[3]};
      vst4q_u8(reinterpret_cast<u8*>(out + i), rec);
      narrow(i, ch[3]);
    }
    return;
  }
  // Decal: (t * ta + v * (31 - ta)) >> 5, with the two ends taken whole.
  //
  // The record's alpha is the polygon's here, not the texel's, so the alpha
  // test is one decision for the whole batch: either every pixel survives it
  // and the pass plane is already right, or none does and the batch is dead.
  if (sh.polyalpha <= sh.alpha_ref) { std::memset(pa, 0, n); return; }
  const uint8x16_t v31 = vdupq_n_u8(31), v0 = vdupq_n_u8(0);
  for (u32 i = 0; i < n; i += 16) {
    if (dead16(i)) continue;
    uint8x16_t tx[4];
    texels16(tca + i, taca + i, tx);
    const uint8x16_t tal = tx[3];
    const uint8x16_t inv = vsubq_u8(v31, tal);
    const uint8x16_t at0 = vceqq_u8(tal, v0), at31 = vceqq_u8(tal, v31);
    uint8x16_t ch[4];
    const uint8x16_t tv[3] = {tx[0], tx[1], tx[2]};
    const uint8x16_t vv[3] = {vld1q_u8(ra + i), vld1q_u8(ga + i), vld1q_u8(ba + i)};
    for (int k = 0; k < 3; ++k) {
      uint16x8_t lo = vmull_u8(vget_low_u8(tv[k]), vget_low_u8(tal));
      uint16x8_t hi = compat::mull_high_u8(tv[k], tal);
      lo = vmlal_u8(lo, vget_low_u8(vv[k]), vget_low_u8(inv));
      hi = compat::mlal_high_u8(hi, vv[k], inv);
      const uint8x16_t m = vcombine_u8(vshrn_n_u16(lo, 5), vshrn_n_u16(hi, 5));
      ch[k] = vbslq_u8(at0, vv[k], vbslq_u8(at31, tv[k], m));
    }
    const uint8x16x4_t rec = {ch[0], ch[1], ch[2], vpa};
    vst4q_u8(reinterpret_cast<u8*>(out + i), rec);
  }
}

// Census (DS_PROFILE only): classify one eight-pixel group's kind codes and
// fold the result into the batch-level accumulators. Deliberately scalar and
// out of line -- it never runs in a measured build.
void Renderer3D::rk_census(u64 kinds, u64 p8) {
  prof::add(prof::C_RK_GROUPS, 1);
  if (!kinds) {
    prof::add(prof::C_RK_EMPTY, 1);
    prof::add((p8 & 0x0101010101010101ull) ? prof::C_RK_EMPTY_TOP : prof::C_RK_EMPTY_UNDER, 1);
    return;
  }
  u32 seen = 0, first = 0;
  bool mixed = false;
  for (u32 l = 0; l < 8; ++l) {
    const u32 k = static_cast<u32>((kinds >> (8 * l)) & 0xFF);
    if (!k) continue;
    seen |= k;
    if (!first) first = k; else if (k != first) mixed = true;
  }
  prof::add(mixed ? prof::C_RK_MIXED : prof::C_RK_UNIFORM, 1);
  // Every lane drawing and opaque: the store-only case. Counted for both
  // widths, so a four-lane group needs only its own four bytes set.
  if (kinds == 0x0101010101010101ull) { prof::add(prof::C_RK_FULL_OPAQUE, 1); prof::add(prof::C_RK_FULL_OPAQUE_PX, 8); }
  else if (kinds == 0x0000000001010101ull) { prof::add(prof::C_RK_FULL_OPAQUE, 1); prof::add(prof::C_RK_FULL_OPAQUE_PX, 4); }
  if (seen == 1) prof::add(prof::C_RK_OPAQUE, 1);
  else if (!(seen & 0x09)) prof::add(prof::C_RK_TRANS, 1);
  if (seen & 0x18) prof::add(prof::C_RK_UNDER, 1);
  rk_or_ |= seen;
  rk_mixed_ = rk_mixed_ || mixed;
  ++rk_groups_;
}

template <int mode, bool textured, bool aa, bool opq>
[[gnu::always_inline]] inline void Renderer3D::resolve_span_vec(const Shade& sh, const SpanBuf& sb, s32 y, s32 xa, s32 xb, int part, int edge, s32 l_cov, s32 r_cov, s32& xcov) {
  // The profiling flag is read once per span, not once per eight-pixel
  // group: prof::add tests the global inside the innermost loop otherwise
  // (two loads and a branch per group, as stage_line already hoists).
  const bool pe = prof::heavy;
  u32 resolved_px = 0;
  const u32 polyattr = sh.polyattr;
  const uint32x4_t lane = {0, 1, 2, 3};
  const uint32x4_t v_alpha_ref = vdupq_n_u32(sh.alpha_ref), v31 = vdupq_n_u32(31), v0 = vdupq_n_u32(0);
  (void)v_alpha_ref;
  // Opaque attribute word for this part (coverage added per lane on the edge parts).
  u32 attr_base = polyattr | edge;
  bool push = false;
  s32 cov_sel = part == 0 ? l_cov : r_cov;
  bool cov_accum = false;
  if (aa) {
    if (part == 1) { if (attr_base & 0xF) { attr_base |= (0x1F << 8); push = true; } }
    else {
      push = true; cov_accum = cov_sel & static_cast<s32>(0x80000000u); if (!cov_accum) attr_base |= ((cov_sel & 0x1F) << 8);
    }
  }
  const s32 cov_step = cov_sel & 0x3FF;
  const bool blend_on = sh.dispcnt & (1 << 3);
  const u32 row0 = row_of(y) + 1;
  u8* const cb = reinterpret_cast<u8*>(color_.data());
  u8* const ab = reinterpret_cast<u8*>(attr_.data());

  // plot_translucent on eight lanes, in byte planes (vld4/vst4 + 16-bit MLA).
  // Attribute of the translucent pixel: byte 0 = polygon bits 4-7 | dest
  // bits 0-3 (edge flags), byte 1 = polygon bits 13-15 (fog only where the
  // destination has it) | dest coverage bits 0-4, byte 2 = polygon id | the
  // translucent bit, byte 3 = the destination's.
  const uint8x8_t pa0 = vdup_n_u8(static_cast<u8>(polyattr & 0xF0));
  const uint8x8_t pa1 = vdup_n_u8(static_cast<u8>((polyattr >> 8) & 0xE0));
  const uint8x8_t pa2 = vdup_n_u8(static_cast<u8>((polyattr >> 24) | 0x40));
  const uint8x8_t pa2id = vand_u8(pa2, vdup_n_u8(0x7F));
  const uint8x8_t pa3id = vdup_n_u8(static_cast<u8>((polyattr >> 24) & 0x3F)), v40_8 = vdup_n_u8(0x40);
  const uint8x8_t v7f8 = vdup_n_u8(0x7F), v0f8 = vdup_n_u8(0x0F), v3f8 = vdup_n_u8(0x3F);
  const uint8x8_t one8 = vdup_n_u8(1), v32_8 = vdup_n_u8(32), zero8 = vdup_n_u8(0);
  auto plot8 = [&](u32 base, const uint32x4_t* m, const uint8x8x4_t& src, const int32x4_t* z) __attribute__((always_inline)) {
    const uint8x8x4_t da = vld4_u8(ab + base * 4), dc = vld4_u8(cb + base * 4);
    uint8x8_t m8 = vmovn_u16(vcombine_u16(vmovn_u32(m[0]), vmovn_u32(m[1])));
    if (sh.shadow) {
      // Shadows skip pixels of their own polygon id, translucent (byte 2 id) or opaque (byte 3 id).
      const uint8x8_t same_t = vceq_u8(vand_u8(da.val[2], v7f8), pa2id);
      const uint8x8_t same_o = vceq_u8(vand_u8(da.val[3], v3f8), pa3id);
      m8 = vbic_u8(m8, vbsl_u8(vtst_u8(da.val[2], v40_8), same_t, same_o));
    } else m8 = vbic_u8(m8, vceq_u8(vand_u8(da.val[2], v7f8), pa2id));   // equal translucent ids don't blend
    const uint8x8_t sa = src.val[3], dsta = dc.val[3];
    uint8x8_t r = src.val[0], g = src.val[1], b = src.val[2];
    if (blend_on) {
      const uint8x8_t a1 = vadd_u8(sa, one8), a2 = vsub_u8(v32_8, a1);
      r = vshrn_n_u16(vmlal_u8(vmull_u8(vand_u8(r, v3f8), a1), vand_u8(dc.val[0], v3f8), a2), 5);
      g = vshrn_n_u16(vmlal_u8(vmull_u8(vand_u8(g, v3f8), a1), vand_u8(dc.val[1], v3f8), a2), 5);
      b = vshrn_n_u16(vmlal_u8(vmull_u8(vand_u8(b, v3f8), a1), vand_u8(dc.val[2], v3f8), a2), 5);
    }
    const uint8x8_t none = vceq_u8(dsta, zero8);                  // nothing underneath: source as is
    uint8x8x4_t oc;
    oc.val[0] = vbsl_u8(m8, vbsl_u8(none, src.val[0], r), dc.val[0]);
    oc.val[1] = vbsl_u8(m8, vbsl_u8(none, src.val[1], g), dc.val[1]);
    oc.val[2] = vbsl_u8(m8, vbsl_u8(none, src.val[2], b), dc.val[2]);
    oc.val[3] = vbsl_u8(m8, vbsl_u8(none, sa, vmax_u8(sa, dsta)), dc.val[3]);
    vst4_u8(cb + base * 4, oc);
    uint8x8x4_t oa;
    oa.val[0] = vbsl_u8(m8, vorr_u8(pa0, vand_u8(da.val[0], v0f8)), da.val[0]);
    oa.val[1] = vbsl_u8(m8, vorr_u8(vand_u8(pa1, vorr_u8(da.val[1], v7f8)), vand_u8(da.val[1], v7f8)), da.val[1]);
    oa.val[2] = vbsl_u8(m8, pa2, da.val[2]);
    oa.val[3] = da.val[3];
    vst4_u8(ab + base * 4, oa);
    if (sh.polyattr_z) {
      const int16x8_t mw = vmovl_s8(vreinterpret_s8_u8(m8));
      const uint32x4_t mz[2] = {vreinterpretq_u32_s32(vmovl_s16(vget_low_s16(mw))), vreinterpretq_u32_s32(compat::movl_high_s16(mw))};
      for (u32 k = 0; k < 2; ++k)
        vst1q_s32(reinterpret_cast<s32*>(&depth_[base + k * 4]), vbslq_s32(mz[k], z[k], vld1q_s32(reinterpret_cast<const s32*>(&depth_[base + k * 4]))));
    }
  };

  // Eight pixels a step (two four-lane halves), matching the byte-plane
  // stages' width (vld4_u8). Lane masks tested via one 64-bit transfer of
  // narrowed lanes to avoid a per-test cross-lane reduction.
  auto lanes8 = [](uint32x4_t a, uint32x4_t b) __attribute__((always_inline)) {
    return static_cast<u64>(vget_lane_u64(vreinterpret_u64_u8(vmovn_u16(vcombine_u16(vmovn_u32(a), vmovn_u32(b)))), 0));
  };
  constexpr u64 HALF[2] = {0x00000000FFFFFFFFull, 0xFFFFFFFF00000000ull};
  const bool untextured_passes = !textured && sh.polyalpha > sh.alpha_ref;
  if (!textured && !untextured_passes) return;   // alpha test fails for every pixel
  // Edge runs (1-3 pixels wide, handed separately by the three-part walk)
  // take a single half; an eight-lane group there would be wasted work.
  auto step = [&](auto nh_c, s32 x, s32 rem) __attribute__((always_inline)) {
    constexpr u32 NH = decltype(nh_c)::value;
    const u32 i = static_cast<u32>(x - sb.x0);
    u64 p8; std::memcpy(&p8, sb.pass + i, 8);
    if (rem < 8) p8 &= (1ull << (8 * rem)) - 1;    // lanes past the end
    if (!(p8 & 0x0303030303030303ull)) return;
    const uint16x8_t p16 = vmovl_u8(vld1_u8(sb.pass + i));
    uint32x4_t pv[2] = {vmovl_u16(vget_low_u16(p16)), compat::movl_high_u16(p16)};
    if (rem < 8) {
      const uint32x4_t vr = vdupq_n_u32(static_cast<u32>(rem));
      pv[0] = vandq_u32(pv[0], vcltq_u32(lane, vr));
      pv[1] = vandq_u32(pv[1], vcltq_u32(vaddq_u32(lane, vdupq_n_u32(4)), vr));
    }
    const u32 addr = row0 + static_cast<u32>(x), under = addr + RSIZE;
    uint32x4_t m1[2] = {v0, v0}; int32x4_t z[2] = {vdupq_n_s32(0), vdupq_n_s32(0)};
    for (u32 k = 0; k < NH; ++k) { m1[k] = vtstq_u32(pv[k], vdupq_n_u32(1)); z[k] = vld1q_s32(sb.z + i + k * 4); }
    // Pre-pass bit 1: top pixel failed depth but carries edge flags, so the
    // under pixel is a candidate; tested here since the pre-pass only checks
    // the top layer. Such lanes take the same writes as top lanes, at the
    // under address, without a push or second translucent plot.
    // Two instantiations rather than one zero-masked body, to keep the
    // no-under path free of extra lane operations.
    auto group = [&](auto two_c, const uint32x4_t* m2) __attribute__((always_inline)) {
      constexpr bool two = decltype(two_c)::value;
      uint32x4_t colour[2], mo[2] = {v0, v0}, mo1[2] = {v0, v0}, mt1[2] = {v0, v0}, mo2[2] = {v0, v0}, mt2[2] = {v0, v0}, dstattr[2], mb[2] = {v0, v0}, kv[2] = {v0, v0};
      resolved_px += NH * 4;
      for (u32 k = 0; k < NH; ++k) {
        colour[k] = vld1q_u32(sb.col + i + k * 4);
        dstattr[k] = vld1q_u32(&attr_[addr + k * 4]);
        if constexpr (opq) {
          // Shade::opaque: alpha test, opaque/translucent split, underneath
          // probe and translucent plot below all compile out.
          mo1[k] = m1[k]; mo[k] = m1[k];
          kv[k] = vandq_u32(m1[k], vdupq_n_u32(1));
          if constexpr (two) {
            mo[k] = vorrq_u32(m1[k], m2[k]); mo2[k] = m2[k];
            kv[k] = vorrq_u32(kv[k], vandq_u32(m2[k], vdupq_n_u32(8)));
          }
        } else {
          const uint32x4_t a = vshrq_n_u32(colour[k], 24);
          uint32x4_t m = m1[k];
          if constexpr (two) m = vorrq_u32(m1[k], m2[k]);
          if constexpr (textured) m = vandq_u32(m, vcgtq_u32(a, v_alpha_ref));
          mo[k] = vandq_u32(m, vceqq_u32(a, v31));
          const uint32x4_t mt = vbicq_u32(m, mo[k]);
          mo1[k] = mo[k]; mt1[k] = mt; mo2[k] = v0; mt2[k] = v0;
          if constexpr (two) { mo1[k] = vandq_u32(mo[k], m1[k]); mt1[k] = vandq_u32(mt, m1[k]); mo2[k] = vandq_u32(mo[k], m2[k]); mt2[k] = vandq_u32(mt, m2[k]); }
          // bit 0 per lane: opaque, bit 1: translucent, bit 2: translucent with a pixel underneath;
          // bits 3 and 4: the same opaque / translucent, landing on the pixel underneath.
          // The under layer is dead without AA (dispcnt_), so bit 2 is off there.
          if constexpr (aa) {
            mb[k] = vandq_u32(mt1[k], vtstq_u32(dstattr[k], vdupq_n_u32(0xF)));
            if (sh.shadow) mb[k] = vandq_u32(mb[k], vtstq_u32(pv[k], vdupq_n_u32(4)));   // no shadow under anti-aliased edges (stencil bit 1)
          }
          kv[k] = vorrq_u32(vorrq_u32(vandq_u32(mo1[k], vdupq_n_u32(1)), vandq_u32(mt1[k], vdupq_n_u32(2))), vandq_u32(mb[k], vdupq_n_u32(4)));
          if constexpr (two) kv[k] = vorrq_u32(kv[k], vorrq_u32(vandq_u32(mo2[k], vdupq_n_u32(8)), vandq_u32(mt2[k], vdupq_n_u32(16))));
        }
      }
      const u64 kinds = lanes8(kv[0], kv[1]);
      if (pe) rk_census(kinds, p8);
      if (!kinds) return;
      if (opq || (kinds & 0x0909090909090909ull)) {
        // One attribute word for both layers: coverage accumulates in x order
        // over every opaque pixel of the span, whichever layer it lands on.
        uint32x4_t attr[2] = {vdupq_n_u32(attr_base), vdupq_n_u32(attr_base)};
        if (aa && cov_accum) {
          u32 t0, t1 = 0;
          uint32x4_t pre[2];
          pre[0] = prefix_exclusive(vandq_u32(mo[0], vdupq_n_u32(1)), &t0);
          if constexpr (decltype(nh_c)::value == 2) pre[1] = vaddq_u32(prefix_exclusive(vandq_u32(mo[1], vdupq_n_u32(1)), &t1), vdupq_n_u32(t0));
          for (u32 k = 0; k < NH; ++k) {
            const uint32x4_t xc = vshrq_n_u32(vmlaq_u32(vdupq_n_u32(static_cast<u32>(xcov)), pre[k], vdupq_n_u32(static_cast<u32>(cov_step))), 5);
            uint32x4_t cov;
            if (part == 0) cov = vminq_u32(xc, v31);
            else cov = vreinterpretq_u32_s32(vmaxq_s32(vsubq_s32(vdupq_n_s32(0x1F), vreinterpretq_s32_u32(xc)), vdupq_n_s32(0)));
            attr[k] = vorrq_u32(attr[k], vshlq_n_u32(cov, 8));
          }
          xcov += cov_step * static_cast<s32>(t0 + t1);
        }
        for (u32 k = 0; k < NH; ++k) {
          const u32 ak = addr + k * 4, uk = under + k * 4;
          if (kinds & (0x0101010101010101ull & HALF[k])) {
            const uint32x4_t dstcol = vld1q_u32(&color_[ak]);
            const int32x4_t dstz = vld1q_s32(reinterpret_cast<const s32*>(&depth_[ak]));
            if (push) {
              vst1q_u32(&color_[uk], vbslq_u32(mo1[k], dstcol, vld1q_u32(&color_[uk])));
              vst1q_s32(reinterpret_cast<s32*>(&depth_[uk]), vbslq_s32(mo1[k], dstz, vld1q_s32(reinterpret_cast<const s32*>(&depth_[uk]))));
              vst1q_u32(&attr_[uk], vbslq_u32(mo1[k], dstattr[k], vld1q_u32(&attr_[uk])));
            }
            vst1q_s32(reinterpret_cast<s32*>(&depth_[ak]), vbslq_s32(mo1[k], z[k], dstz));
            vst1q_u32(&color_[ak], vbslq_u32(mo1[k], colour[k], dstcol));
            vst1q_u32(&attr_[ak], vbslq_u32(mo1[k], attr[k], dstattr[k]));
          }
          if constexpr (two) {
            if (kinds & (0x0808080808080808ull & HALF[k])) {
              vst1q_s32(reinterpret_cast<s32*>(&depth_[uk]), vbslq_s32(mo2[k], z[k], vld1q_s32(reinterpret_cast<const s32*>(&depth_[uk]))));
              vst1q_u32(&color_[uk], vbslq_u32(mo2[k], colour[k], vld1q_u32(&color_[uk])));
              vst1q_u32(&attr_[uk], vbslq_u32(mo2[k], attr[k], vld1q_u32(&attr_[uk])));
            }
          }
        }
      }
      if constexpr (!opq) {
        if (kinds & 0x1212121212121212ull) {
          const uint8x8x4_t src = vld4_u8(reinterpret_cast<const u8*>(sb.col + i));
          if (kinds & 0x0202020202020202ull) {
            plot8(addr, mt1, src, z);
            if (kinds & 0x0404040404040404ull) plot8(under, mb, src, z);
          }
          if constexpr (two) { if (kinds & 0x1010101010101010ull) plot8(under, mt2, src, z); }
        }
      }
    };
    // Without AA the pre-pass never sets bit 1 (the under layer is dead), so
    // the two-layer group compiles out of that instantiation.
    if (aa && (p8 & 0x0202020202020202ull)) {
      uint32x4_t m2[2] = {v0, v0};
      for (u32 k = 0; k < NH; ++k) {
        const int32x4_t dz = vld1q_s32(reinterpret_cast<const s32*>(&depth_[under + k * 4]));
        uint32x4_t ok;
        if constexpr (mode == 0) ok = vcltq_s32(z[k], dz);
        else if constexpr (mode == 1) {
          const uint32x4_t back = vceqq_u32(vandq_u32(vld1q_u32(&attr_[under + k * 4]), vdupq_n_u32(0x00400010)), vdupq_n_u32(0x10));
          ok = vbslq_u32(back, vcleq_s32(z[k], dz), vcltq_s32(z[k], dz));
        } else if constexpr (mode == 2) ok = vcleq_u32(vreinterpretq_u32_s32(vaddq_s32(vsubq_s32(dz, z[k]), vdupq_n_s32(0x200))), vdupq_n_u32(0x400));
        else ok = vcleq_u32(vreinterpretq_u32_s32(vaddq_s32(vsubq_s32(dz, z[k]), vdupq_n_s32(0xFF))), vdupq_n_u32(0x1FE));
        m2[k] = vtstq_u32(pv[k], vdupq_n_u32(2));
        if (!sh.shadow) m2[k] = vandq_u32(m2[k], ok);   // shadows: the pre-pass tested it, partly with the top's attributes
      }
      group(std::true_type{}, m2);
    } else {
      if (!(p8 & 0x0101010101010101ull)) return;
      group(std::false_type{}, nullptr);
    }
  };
  for (s32 x = xa; x < xb;) {
    const s32 rem = xb - x;
    if (rem <= 4) { step(std::integral_constant<u32, 1>{}, x, rem); x += 4; }
    else { step(std::integral_constant<u32, 2>{}, x, rem); x += 8; }
  }
  if (pe) prof::add(prof::C_RESOLVED_PIXELS, resolved_px);
}
#endif
// Derive scanlines [y0, y1) of the polygon on `e` into lines_[]. Everything
// here is a function of the polygon and y alone (edge walk, interpolations,
// fill rules) and reads no framebuffer, so it can leave the per-scanline path.
// Fourteen Interp::interpolate calls plus edge setup, paid once per run
// instead of per line; constant fields stay in registers across the run.
#if DSPERATE_NEON && defined(__arm__)
// One edge's w and five attributes (r g b s t) at the current scanline, as
// Interp<1>::interpolate computes each, but batched in 32-bit lanes. Exact
// when f <= 512 and differences stay below 2^23 (true for every perspective
// edge a game draws). Returns false (writes nothing) for a linear edge or a
// rejected guard; caller falls back to scalar interpolate. ARMv7 only.
[[gnu::always_inline]] inline bool Renderer3D::edge_values_vec(const Interp<1>& in, s32 w0, s32 w1, const Vertex& vc, const Vertex& vn,
                                                               s32* w, s32* a) {
  if (in.xdiff == 0) {
    *w = w0;
    for (int k = 0; k < 3; ++k) a[k] = vc.fcol[k];
    a[3] = vc.tex[0]; a[4] = vc.tex[1];
    return true;
  }
  if (in.linear || in.yfactor > 512) return false;
  const s32 c0[4] = {w0, vc.fcol[0], vc.fcol[1], vc.fcol[2]};
  const s32 c1[4] = {w1, vn.fcol[0], vn.fcol[1], vn.fcol[2]};
  const int32x4_t lo = vld1q_s32(c0), hi = vld1q_s32(c1);
  // Four s16 from tex[] (the last two are the next field, discarded).
  const int32x2_t tlo = vget_low_s32(vmovl_s16(vld1_s16(vc.tex)));
  const int32x2_t thi = vget_low_s32(vmovl_s16(vld1_s16(vn.tex)));
  const uint32x4_t d = vreinterpretq_u32_s32(vabdq_s32(hi, lo));
  const uint32x2_t td = vreinterpret_u32_s32(vabd_s32(thi, tlo));
  // |d| < 2^23 on all six: the lane difference of two s32 is exact as a u32.
  const uint32x4_t lim = vdupq_n_u32(1u << 23);
  if (compat::maxv_u32(vcgeq_u32(d, lim)) | vget_lane_u32(vpmax_u32(vcge_u32(td, vget_low_u32(lim)), vcge_u32(td, vget_low_u32(lim))), 0)) return false;
  const uint32x4_t fu = vdupq_n_u32(in.yfactor), fd = vdupq_n_u32(512 - in.yfactor);
  const uint32x4_t rising = vcltq_s32(lo, hi);
  const uint32x4_t q = vshrq_n_u32(vmulq_u32(d, vbslq_u32(rising, fu, fd)), 9);
  const int32x4_t r = vaddq_s32(vminq_s32(lo, hi), vreinterpretq_s32_u32(q));
  const uint32x2_t trising = vclt_s32(tlo, thi);
  const uint32x2_t tq = vshr_n_u32(vmul_u32(td, vbsl_u32(trising, vget_low_u32(fu), vget_low_u32(fd))), 9);
  const int32x2_t tr = vadd_s32(vmin_s32(tlo, thi), vreinterpret_s32_u32(tq));
  s32 out4[4];
  vst1q_s32(out4, r);
  *w = out4[0]; a[0] = out4[1]; a[1] = out4[2]; a[2] = out4[3];
  a[3] = vget_lane_s32(tr, 0); a[4] = vget_lane_s32(tr, 1);
  return true;
}
#endif

#if DSPERATE_NEON && defined(__arm__)
void Renderer3D::precompute_lines(Edge& e, s32 y0, s32 y1) {
  const Polygon& p = *e.poly;
  const Shade& sh = e.sh;
  const bool always_fill = sh.always_fill;
  const bool wireframe = sh.wireframe;
  const bool aa = sh.dispcnt & (1 << 4);   // coverage is only read by the AA resolve
  const bool flat = p.ytop == p.ybot;
  const s32 ybot1 = p.ybot - 1;
  const s32 ytop = p.ytop;

  for (s32 y = y0; y < y1; ++y) {
    LineSpan& ls = lines_[static_cast<u32>(y - y0)];
    if (!flat) {
      if (y >= gx_->vertex(p.vtx[e.next_vl]).sy && e.cur_vl != p.vbot) setup_left_edge(e, y);
      if (y >= gx_->vertex(p.vtx[e.next_vr]).sy && e.cur_vr != p.vbot) setup_right_edge(e, y);
    }
    s32 xstart = e.xl, xend = e.xr;
    // Both edges' w and attributes, computed per edge (the swap below only
    // changes which edge's values sit on which end).
    s32 wl, wr, av[2][5];
#if DSPERATE_NEON && defined(__arm__)
    const bool lvec = edge_values_vec(e.left.interp, e.wcl, e.wnl, *e.vcl, *e.vnl, &wl, av[0]);
    const bool rvec = edge_values_vec(e.right.interp, e.wcr, e.wnr, *e.vcr, *e.vnr, &wr, av[1]);
#else
    constexpr bool lvec = false, rvec = false;
#endif
    if (!lvec) {
      wl = e.left.interp.interpolate(e.wcl, e.wnl);
      const Interp<1>& in = e.left.interp; const Vertex& vc = *e.vcl; const Vertex& vn = *e.vnl;
      for (int k = 0; k < 3; ++k) av[0][k] = in.interpolate(vc.fcol[k], vn.fcol[k]);
      av[0][3] = in.interpolate(vc.tex[0], vn.tex[0]); av[0][4] = in.interpolate(vc.tex[1], vn.tex[1]);
    }
    if (!rvec) {
      wr = e.right.interp.interpolate(e.wcr, e.wnr);
      const Interp<1>& in = e.right.interp; const Vertex& vc = *e.vcr; const Vertex& vn = *e.vnr;
      for (int k = 0; k < 3; ++k) av[1][k] = in.interpolate(vc.fcol[k], vn.fcol[k]);
      av[1][3] = in.interpolate(vc.tex[0], vn.tex[0]); av[1][4] = in.interpolate(vc.tex[1], vn.tex[1]);
    }
    s32 zl = e.left.interp.interpolate_z(e.zcl, e.znl);
    s32 zr = e.right.interp.interpolate_z(e.zcr, e.znr);
    // Right vertical edges are pushed one pixel left unless the span is a
    // single pixel at the screen's left edge.
    if (e.r_incr0 && (!e.l_incr0 || xstart != xend) && xend != 0) --xend;

    int astart = 0;   // which edge's attributes are the span's left end
    bool l_fill, r_fill; s32 l_len, r_len, l_cov, r_cov;
    // Everything below that is not a function of y comes out of the Edge; only
    // the bottom-line test and the edge_params (which walk dx) are per scanline.
    const bool ybot_line = y == ybot1;
    const bool bottom_fill = ybot_line && e.next_sx_differ;
    if (xstart > xend) {
      // Swapped edges: hardware walks them backwards, breaking X-major edge lengths/AA in a specific way.
      astart = 1;
      e.right.edge_params<true>(aa, &l_len, &l_cov);
      e.left.edge_params<true>(aa, &r_len, &r_cov);
      std::swap(xstart, xend); std::swap(wl, wr); std::swap(zl, zr);
      if (always_fill) { l_fill = r_fill = true; }
      else {
        l_fill = e.nx_r || (bottom_fill && e.rxm);
        r_fill = e.px_l || (!e.lneg_xm && e.r_incr0) || (bottom_fill && e.lxm);
      }
    } else {
      e.left.edge_params<false>(aa, &l_len, &l_cov);
      e.right.edge_params<false>(aa, &r_len, &r_cov);
      // Fill rules: left edge fills when slope<=1, right when >1/vertical; negative
      // X-major edge's bottom pixel fills next to a flat bottom; overlapping edges fill.
      if (always_fill) { l_fill = r_fill = true; }
      else {
        l_fill = e.nx_l || (bottom_fill && e.lxm) ||
                 (e.same_incr && (xstart + l_len == xend + 1));
        r_fill = e.px_r || e.r_incr0 || (bottom_fill && e.rxm);
      }
    }

    int yedge = 0;
    if (y == ytop) yedge = 0x4; else if (ybot_line) yedge = 0x8;
    s32 x = xstart;
    if (x < 0) x = 0;

    ls.xstart = xstart; ls.xend = xend;
    ls.wl = wl; ls.wr = wr; ls.zl = zl; ls.zr = zr;
    ls.l_len = l_len; ls.r_len = r_len; ls.l_cov = l_cov; ls.r_cov = r_cov;
    ls.xa = x; ls.xb = std::min(xend + 1, 256);
    ls.yedge = yedge;
    ls.l_fill = l_fill; ls.r_fill = r_fill;
    ls.wf_skip = wireframe && !yedge;
    // r g b s t at both ends; computed even for lines the depth pre-pass will kill,
    // since the interpolants are already live in registers here.
    std::memcpy(ls.al, av[astart], sizeof ls.al);
    std::memcpy(ls.ar, av[1 - astart], sizeof ls.ar);

    e.xl = e.left.step();
    e.xr = e.right.step();
  }
}
#else
// The AArch64 and portable body.
void Renderer3D::precompute_lines(Edge& e, s32 y0, s32 y1) {
  const Polygon& p = *e.poly;
  const Shade& sh = e.sh;
  const bool always_fill = sh.always_fill;
  const bool wireframe = sh.wireframe;
  const bool aa = sh.dispcnt & (1 << 4);   // coverage is only read by the AA resolve
  const bool flat = p.ytop == p.ybot;
  const s32 ybot1 = p.ybot - 1;
  const s32 ytop = p.ytop;

  for (s32 y = y0; y < y1; ++y) {
    LineSpan& ls = lines_[static_cast<u32>(y - y0)];
    if (!flat) {
      if (y >= gx_->vertex(p.vtx[e.next_vl]).sy && e.cur_vl != p.vbot) setup_left_edge(e, y);
      if (y >= gx_->vertex(p.vtx[e.next_vr]).sy && e.cur_vr != p.vbot) setup_right_edge(e, y);
    }
    s32 xstart = e.xl, xend = e.xr;
    s32 wl = e.left.interp.interpolate(e.wcl, e.wnl);
    s32 wr = e.right.interp.interpolate(e.wcr, e.wnr);
    s32 zl = e.left.interp.interpolate_z(e.zcl, e.znl);
    s32 zr = e.right.interp.interpolate_z(e.zcr, e.znr);
    // Right vertical edges are pushed one pixel left unless the span is a
    // single pixel at the screen's left edge.
    if (e.r_incr0 && (!e.l_incr0 || xstart != xend) && xend != 0) --xend;

    const Vertex *vlcur, *vlnext, *vrcur, *vrnext;
    const Interp<1>* istart; const Interp<1>* iend;
    bool l_fill, r_fill; s32 l_len, r_len, l_cov, r_cov;
    // Everything below that is not a function of y comes out of the Edge; only
    // the bottom-line test and the edge_params (which walk dx) are per scanline.
    const bool ybot_line = y == ybot1;
    const bool bottom_fill = ybot_line && e.next_sx_differ;
    if (xstart > xend) {
      vlcur = e.vcr; vlnext = e.vnr;
      vrcur = e.vcl; vrnext = e.vnl;
      istart = &e.right.interp; iend = &e.left.interp;
      e.right.edge_params<true>(aa, &l_len, &l_cov);
      e.left.edge_params<true>(aa, &r_len, &r_cov);
      std::swap(xstart, xend); std::swap(wl, wr); std::swap(zl, zr);
      if (always_fill) { l_fill = r_fill = true; }
      else {
        l_fill = e.nx_r || (bottom_fill && e.rxm);
        r_fill = e.px_l || (!e.lneg_xm && e.r_incr0) || (bottom_fill && e.lxm);
      }
    } else {
      vlcur = e.vcl; vlnext = e.vnl;
      vrcur = e.vcr; vrnext = e.vnr;
      istart = &e.left.interp; iend = &e.right.interp;
      e.left.edge_params<false>(aa, &l_len, &l_cov);
      e.right.edge_params<false>(aa, &r_len, &r_cov);
      if (always_fill) { l_fill = r_fill = true; }
      else {
        l_fill = e.nx_l || (bottom_fill && e.lxm) ||
                 (e.same_incr && (xstart + l_len == xend + 1));
        r_fill = e.px_r || e.r_incr0 || (bottom_fill && e.rxm);
      }
    }

    int yedge = 0;
    if (y == ytop) yedge = 0x4; else if (ybot_line) yedge = 0x8;
    s32 x = xstart;
    if (x < 0) x = 0;

    ls.xstart = xstart; ls.xend = xend;
    ls.wl = wl; ls.wr = wr; ls.zl = zl; ls.zr = zr;
    ls.l_len = l_len; ls.r_len = r_len; ls.l_cov = l_cov; ls.r_cov = r_cov;
    ls.xa = x; ls.xb = std::min(xend + 1, 256);
    ls.yedge = yedge;
    ls.l_fill = l_fill; ls.r_fill = r_fill;
    ls.wf_skip = wireframe && !yedge;
    ls.al[0] = istart->interpolate(vlcur->fcol[0], vlnext->fcol[0]);
    ls.al[1] = istart->interpolate(vlcur->fcol[1], vlnext->fcol[1]);
    ls.al[2] = istart->interpolate(vlcur->fcol[2], vlnext->fcol[2]);
    ls.al[3] = istart->interpolate(vlcur->tex[0], vlnext->tex[0]);
    ls.al[4] = istart->interpolate(vlcur->tex[1], vlnext->tex[1]);
    ls.ar[0] = iend->interpolate(vrcur->fcol[0], vrnext->fcol[0]);
    ls.ar[1] = iend->interpolate(vrcur->fcol[1], vrnext->fcol[1]);
    ls.ar[2] = iend->interpolate(vrcur->fcol[2], vrnext->fcol[2]);
    ls.ar[3] = iend->interpolate(vrcur->tex[0], vrnext->tex[0]);
    ls.ar[4] = iend->interpolate(vrcur->tex[1], vrnext->tex[1]);

    e.xl = e.left.step();
    e.xr = e.right.step();
  }
}
#endif

// Stage one precomputed scanline into the batch: depth pre-pass against live
// depth_/attr_, attribute staging into the span buffer, and the batch job.
// Pixel stages and the resolve wait for flush_batch.
void Renderer3D::stage_line(Edge& e, s32 y, const LineSpan& ls) {
  const Polygon& p = *e.poly;
  const Shade& sh = e.sh;
  prev_shadow_mask_[static_cast<u32>((y + 1) & (RING - 1))] = false;

  const s32 xa = ls.xa, xb = ls.xb;
  // One load of the profiling flag for the whole line: the kernels between
  // the checks are opaque to the compiler, so every test would otherwise
  // re-read it.
  const bool pe = prof::heavy;
  const int mode = sh.mode;
  if (pe) { prof::add(prof::C_POLY_LINES, 1); prof::add(prof::C_SPAN_PIXELS, xb > xa ? static_cast<u64>(xb - xa) : 0); }
  if (pe) {
    const u32 len = xb > xa ? static_cast<u32>(xb - xa) : 0;
    const u32 b = len <= 4 ? 0 : len <= 8 ? 1 : len <= 16 ? 2 : len <= 32 ? 3 : len <= 64 ? 4 : len <= 128 ? 5 : 6;
    prof::add(static_cast<prof::Counter>(prof::C_SL0 + b), 1);
    prof::add(static_cast<prof::Counter>(prof::C_SLPX0 + b), len);
  }
  if (pe && prof::census_same_list) {   // work a content check would have skipped
    prof::add(prof::C_POLY_LINES_SAME, 1);
    prof::add(prof::C_SPAN_PIXELS_SAME, xb > xa ? static_cast<u64>(xb - xa) : 0);
  }
  // Depth first: the pre-pass finds the pixels the span can still write
  // (against the top pixel, or the one underneath where the top carries
  // edge flags); attributes are interpolated and the span resolved only
  // within that range, and an occluded span costs its depth stage alone.
  SpanBuf& sb = spanbuf_;
  const u32 off = batch_px_;
  s32 ca = xa, cb = xa;
#if defined(__arm__)
  bool fac_ready = false;
#else
  constexpr bool fac_ready = true;
#endif
  if (xb > xa) {
#if defined(__arm__)
    fac_ready = span_stage(sb, ls.xstart, ls.xend, xa, xb, ls.wl, ls.wr, ls.zl, ls.zr, p.wbuffer, nullptr, nullptr, false, off);
#else
    span_stage(sb, ls.xstart, ls.xend, xa, xb, ls.wl, ls.wr, ls.zl, ls.zr, p.wbuffer, nullptr, nullptr, false, off);
#endif
    const u32 row = row_of(y) + 1 + xa;
    const u32 under_off = (sh.dispcnt & (1u << 4)) ? RSIZE : 0;
    u32 r;
    if (sh.shadow) {
      // Shadow polygons test against whichever pixel their stencil names. The
      // stencil row is stable from here to the flush: masks flush the batch
      // before drawing, and the ring holds a whole chunk.
      const u8* stencil = &stencil_[256 * static_cast<u32>((y + 1) & (RING - 1)) + static_cast<u32>(xa)];
      r = kern::active::depth_candidates_shadow(mode, sb.z + off, &depth_[row], &attr_[row], stencil, static_cast<u32>(xb - xa), sb.pass + off, under_off);
    } else {
      r = kern::active::depth_candidates(mode, sb.z + off, &depth_[row], &attr_[row], static_cast<u32>(xb - xa), sb.pass + off, under_off);
    }
    if (r) { ca = xa + static_cast<s32>(r >> 16); cb = xa + static_cast<s32>(r & 0xFFFF); }
  }
  if (pe) prof::add(cb > ca ? prof::C_SPAN_DRAWN : (xb > xa ? prof::C_SPAN_OCCLUDED : prof::C_SPAN_EMPTY), 1);
  if (cb <= ca) return;
  if (pe) {
    // Keyed on the reason, not sh.vec, so the census reads the same on a host build.
    const prof::Counter c = sh.shadow ? prof::C_RES_SHADOW_SPANS : sh.wireframe ? prof::C_RES_WIRE_SPANS
                          : sh.blendmode == 2 ? prof::C_RES_TOON_SPANS : prof::C_RES_VEC_SPANS;
    prof::add(c, 1); prof::add(static_cast<prof::Counter>(c + 1), static_cast<u64>(cb - ca));
  }
  span_attrs(sb, ls.xstart, ls.xend, ca, cb, ls.wl, ls.wr, ls.al, ls.ar, sh.attrs_constant, sh.rgb_constant, fac_ready);

  SpanJob& j = jobs_[njobs_++];
  j.y = y; j.ca = ca; j.cb = cb; j.off = off + static_cast<u32>(ca - xa);
  j.xdraw = xa; j.yedge = ls.yedge; j.l_cov = ls.l_cov; j.r_cov = ls.r_cov;
  j.lim0 = std::min({ls.xstart + ls.l_len, ls.xend + 1, 256});
  j.lim1 = std::min({ls.xend - ls.r_len + 1, ls.xend + 1, 256});
  j.lim2 = std::min(ls.xend + 1, 256);
  j.l_fill = ls.l_fill; j.r_fill = ls.r_fill; j.wf_skip = ls.wf_skip;

  batch_px_ += static_cast<u32>(xb - xa);
}

// The resolve kernel for a decoded Shade.
Renderer3D::ResolveFn Renderer3D::select_resolve(const Shade& sh) {
  static constexpr ResolveFn kResolve[4][2][2][2] = {
#define DS_R(m) {{{&Renderer3D::resolve_batch<m, false, false, false>, &Renderer3D::resolve_batch<m, false, false, true>},   \
                  {&Renderer3D::resolve_batch<m, false, true, false>,  &Renderer3D::resolve_batch<m, false, true, true>}},  \
                 {{&Renderer3D::resolve_batch<m, true, false, false>,  &Renderer3D::resolve_batch<m, true, false, true>},   \
                  {&Renderer3D::resolve_batch<m, true, true, false>,   &Renderer3D::resolve_batch<m, true, true, true>}}}
    DS_R(0), DS_R(1), DS_R(2), DS_R(3)
#undef DS_R
  };
#if DSPERATE_NEON
  static constexpr ResolveFn kResolveVec[4][2][2][2] = {
#define DS_V(m) {{{&Renderer3D::resolve_batch_vec<m, false, false, false>, &Renderer3D::resolve_batch_vec<m, false, false, true>},  \
                  {&Renderer3D::resolve_batch_vec<m, false, true, false>,  &Renderer3D::resolve_batch_vec<m, false, true, true>}},  \
                 {{&Renderer3D::resolve_batch_vec<m, true, false, false>,  &Renderer3D::resolve_batch_vec<m, true, false, true>},   \
                  {&Renderer3D::resolve_batch_vec<m, true, true, false>,   &Renderer3D::resolve_batch_vec<m, true, true, true>}}}
    DS_V(0), DS_V(1), DS_V(2), DS_V(3)
#undef DS_V
  };
  if (sh.vec) return kResolveVec[sh.mode][sh.textured][(sh.dispcnt >> 4) & 1][sh.opaque];
#endif
  return kResolve[sh.mode][sh.textured][(sh.dispcnt >> 4) & 1][sh.shadow];
}

// One span's three-part walk: the left edge run, the interior, the right edge
// run, each clipped to the range the depth pre-pass left alive. `range` draws
// one clipped run; the batch kernels pass their own body, which inlines here.
template <typename Range>
[[gnu::always_inline]] inline void Renderer3D::walk_span(const SpanJob& j, Range&& range) {
  // Put the origin back where this span's pixels are: buffer index for
  // screen x is j.off + (x - j.ca).
  spanbuf_.x0 = j.ca - static_cast<s32>(j.off);
  s32 x = j.xdraw, xcov = 0;
  auto draw_span = [&](s32 xlimit, int part, int edge) {
    if (x >= xlimit) return;
    const s32 lo = std::max(x, j.ca), hi = std::min(xlimit, j.cb);
    if (lo < hi) range(j.y, lo, hi, part, edge, j.l_cov, j.r_cov, xcov);
    x = xlimit;
  };
  if (j.l_cov & static_cast<s32>(0x80000000u)) { xcov = (j.l_cov >> 12) & 0x3FF; if (xcov == 0x3FF) xcov = 0; }
  if (!j.l_fill) x = j.lim0; else draw_span(j.lim0, 0, j.yedge | 0x1);
  if (j.wf_skip) x = std::max(x, j.lim1); else draw_span(j.lim1, 1, j.yedge);
  if (j.r_cov & static_cast<s32>(0x80000000u)) { xcov = (j.r_cov >> 12) & 0x3FF; if (xcov == 0x3FF) xcov = 0; }
  if (j.r_fill) draw_span(j.lim2, 2, j.yedge | 0x2);
}

// One call per batch instead of per span. The range body inlines into the
// job loop, so the kernel's 272-byte frame, its twelve register-pair saves
// and every piece of setup that depends only on the Shade are paid once for
// the whole batch and lifted out of the loop by the compiler.
template <int mode, bool textured, bool aa, bool shadow>
void Renderer3D::resolve_batch(const Shade& sh, const SpanJob* jobs, u32 n) {
  const SpanBuf& sb = spanbuf_;
  for (u32 k = 0; k < n; ++k)
    walk_span(jobs[k], [&](s32 y, s32 lo, s32 hi, int part, int edge, s32 lc, s32 rc, s32& xc) {
      resolve_span<mode, textured, aa, shadow>(sh, sb, y, lo, hi, part, edge, lc, rc, xc);
    });
}

#if DSPERATE_NEON
template <int mode, bool textured, bool aa, bool opq>
void Renderer3D::resolve_batch_vec(const Shade& sh, const SpanJob* jobs, u32 n) {
  const SpanBuf& sb = spanbuf_;
  rk_or_ = 0; rk_mixed_ = false; rk_groups_ = 0;
  for (u32 k = 0; k < n; ++k)
    walk_span(jobs[k], [&](s32 y, s32 lo, s32 hi, int part, int edge, s32 lc, s32 rc, s32& xc) {
      resolve_span_vec<mode, textured, aa, opq>(sh, sb, y, lo, hi, part, edge, lc, rc, xc);
    });
  if (prof::enabled) {
    prof::add(prof::C_RK_BATCHES, 1);
    if (!rk_or_) prof::add(prof::C_RK_BATCH_EMPTY, 1);
    else {
      const bool one = !rk_mixed_ && (rk_or_ & (rk_or_ - 1)) == 0;
      prof::add(one ? prof::C_RK_BATCH_UNIFORM : prof::C_RK_BATCH_MIXED, 1);
      prof::add(prof::C_RK_BATCH_GRP, rk_groups_);
      prof::add(one ? prof::C_RK_BATCH_UNIFORM_GRP : prof::C_RK_BATCH_MIXED_GRP, rk_groups_);
      if (rk_or_ == 1) prof::add(prof::C_RK_BATCH_OPAQUE, 1);
    }
  }
}
#endif

// Runs the pixel stages once over everything staged, then resolves span by
// span: span_texels/span_shade called once per batch (up to BATCH_PX pixels)
// instead of per span, amortising their setup. Safe across one polygon's
// spans since they lie on distinct scanlines.
void Renderer3D::flush_batch(const Shade& sh) {
  if (!njobs_) { batch_px_ = 0; return; }
  prof::add(prof::C_BATCHES, 1); prof::add(prof::C_BATCH_SPANS, njobs_); prof::add(prof::C_BATCH_PX, batch_px_);
#if DSPERATE_NEON
  if (sh.vec) {
    SpanBuf& sb = spanbuf_;
    sb.x0 = 0;   // buffer index == screen x for this call; [0, batch_px_) addresses everything staged
    const u32 n16 = (batch_px_ + 15) & ~15u;
    // Toon: vertex colour replaced by toon[vr>>1] before texturing. Highlight:
    // all three planes take vr, toon colour added to the result (clamped at 63, below).
    const bool toonmode = sh.blendmode == 2;
    if (toonmode) {
      if (!sh.highlight) {
        const uint8x16x2_t tr = {vld1q_u8(toon6_[0]), vld1q_u8(toon6_[0] + 16)};
        const uint8x16x2_t tg = {vld1q_u8(toon6_[1]), vld1q_u8(toon6_[1] + 16)};
        const uint8x16x2_t tb = {vld1q_u8(toon6_[2]), vld1q_u8(toon6_[2] + 16)};
        for (u32 i = 0; i < n16; i += 16) {
          const uint8x16_t idx = vshrq_n_u8(vld1q_u8(sb.vr + i), 1);
          vst1q_u8(sb.vr + i, compat::tbl2q_u8(tr, idx));
          vst1q_u8(sb.vg + i, compat::tbl2q_u8(tg, idx));
          vst1q_u8(sb.vb + i, compat::tbl2q_u8(tb, idx));
        }
      } else {
        for (u32 i = 0; i < n16; i += 16) { const uint8x16_t r = vld1q_u8(sb.vr + i); vst1q_u8(sb.vg + i, r); vst1q_u8(sb.vb + i, r); }
      }
    }
    if (sh.textured) { span_texels(sh, sb, 0, static_cast<s32>(batch_px_)); span_shade<true>(sh, sb, 0, static_cast<s32>(batch_px_)); }
    else span_shade<false>(sh, sb, 0, static_cast<s32>(batch_px_));
    if (toonmode && sh.highlight) {
      // vr still holds the vertex red (span_shade only reads the planes).
      const uint8x16x2_t tr = {vld1q_u8(toon6_[0]), vld1q_u8(toon6_[0] + 16)};
      const uint8x16x2_t tg = {vld1q_u8(toon6_[1]), vld1q_u8(toon6_[1] + 16)};
      const uint8x16x2_t tb = {vld1q_u8(toon6_[2]), vld1q_u8(toon6_[2] + 16)};
      const uint8x16_t v63 = vdupq_n_u8(63);
      for (u32 i = 0; i < n16; i += 16) {
        const uint8x16_t idx = vshrq_n_u8(vld1q_u8(sb.vr + i), 1);
        u8* rec = reinterpret_cast<u8*>(sb.col + i);
        uint8x16x4_t c = vld4q_u8(rec);
        c.val[0] = vminq_u8(vaddq_u8(c.val[0], compat::tbl2q_u8(tr, idx)), v63);
        c.val[1] = vminq_u8(vaddq_u8(c.val[1], compat::tbl2q_u8(tg, idx)), v63);
        c.val[2] = vminq_u8(vaddq_u8(c.val[2], compat::tbl2q_u8(tb, idx)), v63);
        vst4q_u8(rec, c);
      }
    }
  }
#endif
  (this->*sh.resolve)(sh, jobs_.data(), njobs_);
  njobs_ = 0; batch_px_ = 0;
}

// Rasterise lines [ya, yb) polygon at a time: active set merged once for the
// chunk, then each polygon in list order draws every line it covers inside.
// Same per-pixel order as line-at-a-time (list order, required by the
// translucent blend rules, polygon-id stencil, and depth interactions);
// Slope::step still advances one line at a time via the Edge's own cursors.
void Renderer3D::render_chunk(s32 ya, s32 yb) {
  // A line's stencil row starts empty: a shadow polygon on a line no mask
  // was drawn on shadows nothing there, instead of reading what another line
  // (whichever last used the ring's row) left behind.
  for (s32 y = ya; y < yb; ++y) {
    clear_line(y); line_touched_[y] = false;
    const u32 srow = static_cast<u32>((y + 1) & (RING - 1));
    prev_shadow_mask_[srow] = false;
    std::memset(&stencil_[256 * srow], 0, 256);
  }
  // order_ is bucketed by ytop then list index, so a whole chunk's slice spans
  // several buckets and is NOT in list order; sort it by index first (at most
  // polygon count, once per chunk) before merging into the active list.
  {
    const u32 nin = bucket_[yb] - bucket_[ya];
    if (nin < 32) {
      std::copy(&order_[bucket_[ya]], &order_[bucket_[ya]] + nin, enter_.begin());
      std::sort(enter_.begin(), enter_.begin() + nin);
    } else {
      // Busy tile: mark local entries and materialise in edge/list order,
      // linear in the fixed 2048-polygon list, avoiding the sort's log(n).
      for (u32 i = bucket_[ya]; i < bucket_[yb]; ++i) {
        const u32 id = order_[i];
        enter_bits_[id >> 6] |= u64{1} << (id & 63);
      }
      u32 out = 0;
      for (u32 id = 0; id < edge_count_; ++id) {
        const u64 bit = u64{1} << (id & 63);
        if (enter_bits_[id >> 6] & bit) {
          enter_[out++] = static_cast<u16>(id);
          enter_bits_[id >> 6] &= ~bit;
        }
      }
    }
    const u16* in = enter_.data();
    u32 a = 0, b = 0, n = 0;
    while (a < active_count_ || b < nin) {
      if (b >= nin || (a < active_count_ && active_[a] < in[b])) active_next_[n++] = active_[a++];
      else active_next_[n++] = in[b++];
    }
    std::swap(active_, active_next_);
    active_count_ = n;
  }
  u32 keep = 0;
  for (u32 k = 0; k < active_count_; ++k) {
    Edge& e = built_edge(active_[k]);
    const Polygon& p = *e.poly;
    const s32 lo = p.ytop > ya ? p.ytop : ya;
    const s32 hi = p.ybot < yb ? p.ybot : yb;
    // One batch per polygon, flushed when full; a polygon whose spans are too
    // narrow to pay for batching skips it (stage_line resolves it directly).
    prof::add(prof::C_CHUNK_ENTRIES, 1);
    // Flat polygons (ybot == ytop) draw their single line at ytop; every other
    // polygon draws [lo, hi). Either way the run is one contiguous stretch of
    // scanlines, which is what precompute_lines walks.
    const bool flat = p.ybot == p.ytop;
    const s32 ry0 = flat ? p.ytop : lo;
    const s32 ry1 = flat ? (p.ytop >= ya && p.ytop < yb ? p.ytop + 1 : p.ytop) : hi;
    if (p.shadow_mask) {
      // The stencil pass walks and steps the edges itself and stages nothing.
      for (s32 y = ry0; y < ry1; ++y) {
        line_touched_[y] = true;
        flush_batch(e.sh);
        render_shadow_mask_line(e, y);
      }
    } else if (ry1 > ry0) {
      precompute_lines(e, ry0, ry1);
      for (s32 y = ry0; y < ry1; ++y) {
        line_touched_[y] = true;
        // A span can be 256 pixels wide, so flush before staging one that might
        // not fit rather than after overrunning.
        if (batch_px_ >= BATCH_PX || njobs_ == jobs_.size()) flush_batch(e.sh);
        stage_line(e, y, lines_[static_cast<u32>(y - ry0)]);
        // Batching only pays where the pixel stages are worth amortising. An
        // untextured polygon's shading is a handful of NEON ops over a dozen
        // pixels, so those flush immediately.
        if (!e.sh.textured) flush_batch(e.sh);
      }
    }
    flush_batch(e.sh);
    if (p.ybot > yb) active_[keep++] = active_[k];
  }
  active_count_ = keep;
}

// ---- final pass -----------------------------------------------------------------------

u32 Renderer3D::fog_density(u32 addr) const {
  u32 z = depth_[addr];
  u32 id, frac;
  if (z < rs_->fog_offset) { id = 0; frac = 0; }
  else {
    // (Z - offset) >> 2 << shift: bits 0-16 fraction, 17+ table index. The
    // value can wrap in 32 bits for large shifts, as on hardware.
    z -= rs_->fog_offset;
    z = (z >> 2) << rs_->fog_shift;
    id = z >> 17;
    if (id >= 32) { id = 32; frac = 0; } else frac = z & 0x1FFFF;
  }
  u32 d = ((rs_->fog_density[id] * (0x20000 - frac)) + (rs_->fog_density[id + 1] * frac)) >> 17;
  if (d >= 127) d = 128;
  return d;
}

// Whether two depths lie on one surface (a depth-scaled tolerance); reused by the targeted AA.
[[maybe_unused]] static inline bool same_surface(s32 za, s32 zb) { const s32 d = za > zb ? za - zb : zb - za; return d <= (std::min(za, zb) >> 6) + 0x200; }

// The scalar passes: the specification the NEON final_pass is checked against
// (selftest_final_pass), and the whole of final_pass on non-NEON builds.
void Renderer3D::final_pass_ref(s32 y) {
  const u32 dispcnt = poly_dump() ? dispcnt_ & ~0xA0u : dispcnt_;   // the polygon numbers as drawn: no edge marking, no fog
  // Edge marking and anti-aliasing act on polygon pixels (edge flags); fog
  // on the fog bit, which the clear can set too. A line nothing touched
  // needs none of it unless the clear carries fog.
  bool work = line_touched_[y];
  if (!work) {
    const bool clear_fog = (rs_->dispcnt & (1 << 14)) || (rs_->clear_attr1 & 0x8000);
    work = (dispcnt & (1 << 7)) && clear_fog;
  }
  if (!work) { std::memcpy(&out_dst_[y * 256], &color_[row_of(y) + 1], 256 * sizeof(u32)); return; }
  if (dispcnt & (1 << 5)) {
    // Edge marking on the topmost pixels, against the four neighbours.
    const u32 up = row_of(y - 1) + 1, dn = row_of(y + 1) + 1;
    for (int x = 0; x < 256; ++x) {
      const u32 addr = row_of(y) + 1 + x;
      const u32 attr = attr_[addr];
      if (!(attr & 0xF)) continue;
      const u32 id = attr >> 24;
      const u32 z = depth_[addr];
      if ((id != (attr_[addr - 1] >> 24) && z < depth_[addr - 1]) || (id != (attr_[addr + 1] >> 24) && z < depth_[addr + 1]) ||
          (id != (attr_[up + x] >> 24) && z < depth_[up + x]) || (id != (attr_[dn + x] >> 24) && z < depth_[dn + x])) {
        u32 r, g, b; rgb15_to_666(rs_->edge[id >> 3], r, g, b);
        color_[addr] = r | (g << 8) | (b << 16) | (color_[addr] & 0xFF000000);
        attr_[addr] = (attr & 0xFFFFE0FF) | 0x00001000;    // coverage broken for the AA pass
      }
    }
  }
  if (dispcnt & (1 << 7)) {
    // Fog on the top two pixels (the lower one feeds anti-aliasing).
    const bool fogcolor = !(dispcnt & (1 << 6));
    u32 fr, fg, fb; rgb15_to_666(static_cast<u16>(rs_->fog_color), fr, fg, fb);
    const u32 fa = (rs_->fog_color >> 16) & 0x1F;
    auto apply = [&](u32 addr) {
      const u32 d = fog_density(addr);
      const u32 c = color_[addr];
      u32 r = c & 0x3F, g = (c >> 8) & 0x3F, b = (c >> 16) & 0x3F, a = (c >> 24) & 0x1F;
      if (fogcolor) {
        r = ((fr * d) + (r * (128 - d))) >> 7;
        g = ((fg * d) + (g * (128 - d))) >> 7;
        b = ((fb * d) + (b * (128 - d))) >> 7;
      }
      a = ((fa * d) + (a * (128 - d))) >> 7;
      color_[addr] = r | (g << 8) | (b << 16) | (a << 24);
    };
    const bool under = dispcnt & (1 << 4);   // the lower pixel is only read by the AA blend
    for (int x = 0; x < 256; ++x) {
      u32 addr = row_of(y) + 1 + x;
      const u32 attr = attr_[addr];
      if (attr & (1 << 15)) apply(addr);
      if (!under || !(attr & 0xF)) continue;
      addr += RSIZE;
      if (attr_[addr] & (1 << 15)) apply(addr);
    }
  }
  if (game_aa_) {
    // Anti-aliasing: blend edge pixels with the pixel underneath by coverage.
    for (int x = 0; x < 256; ++x) {
      const u32 addr = row_of(y) + 1 + x;
      const u32 attr = attr_[addr];
      if (!(attr & 0xF)) continue;
      u32 cov = (attr >> 8) & 0x1F;
      if (cov == 0x1F) continue;
      if (cov == 0) { color_[addr] = color_[addr + RSIZE]; continue; }
      const u32 top = color_[addr], bot = color_[addr + RSIZE];
      u32 tr = top & 0x3F, tg = (top >> 8) & 0x3F, tb = (top >> 16) & 0x3F, ta = (top >> 24) & 0x1F;
      const u32 br = bot & 0x3F, bg = (bot >> 8) & 0x3F, bb = (bot >> 16) & 0x3F, ba = (bot >> 24) & 0x1F;
      ++cov;
      if (ba > 0) {
        tr = ((tr * cov) + (br * (32 - cov))) >> 5;
        tg = ((tg * cov) + (bg * (32 - cov))) >> 5;
        tb = ((tb * cov) + (bb * (32 - cov))) >> 5;
      }
      ta = ((ta * cov) + (ba * (32 - cov))) >> 5;
      color_[addr] = tr | (tg << 8) | (tb << 16) | (ta << 24);
    }
  }
  std::memcpy(&out_dst_[y * 256], &color_[row_of(y) + 1], 256 * sizeof(u32));
}

#if DSPERATE_NEON
void Renderer3D::final_pass(s32 y) {
  const u32 dispcnt = dispcnt_;
  // Edge marking and anti-aliasing act on polygon pixels (edge flags); fog
  // on the fog bit, which the clear can set too. A line nothing touched
  // needs none of it unless the clear carries fog.
  bool work = line_touched_[y];
  if (!work) {
    const bool clear_fog = (rs_->dispcnt & (1 << 14)) || (rs_->clear_attr1 & 0x8000);
    work = (dispcnt & (1 << 7)) && clear_fog;
  }
  if (!work) { std::memcpy(&out_dst_[y * 256], &color_[row_of(y) + 1], 256 * sizeof(u32)); return; }
  // Three passes as 16-pixel byte-plane kernels (ld4/st4), matching the
  // scalar loops below bit for bit.
  u8* const cb = reinterpret_cast<u8*>(color_.data());
  u8* const ab = reinterpret_cast<u8*>(attr_.data());
  const u32 base = row_of(y) + 1;
  if (dispcnt & (1 << 5)) {
    // Edge marking: a marked pixel whose id differs from and is in front of a
    // neighbour takes that id group's edge colour. Only reads ids/depths from
    // neighbours (never written here), so lanes are independent.
    const u32 up = row_of(y - 1) + 1, dn = row_of(y + 1) + 1;
    const uint8x16_t er = vld1q_u8(edge6_[0]), eg = vld1q_u8(edge6_[1]), ebl = vld1q_u8(edge6_[2]);
    for (u32 x = 0; x < 256; x += 16) {
      const u32 addr = base + x;
      uint8x16x4_t at = vld4q_u8(ab + addr * 4);
      const uint8x16_t edge = vtstq_u8(at.val[0], vdupq_n_u8(0xF));
      if (compat::maxv_u8(edge) == 0) continue;
      const uint8x16_t id = at.val[3];
      uint32x4_t z[4];
      for (u32 k = 0; k < 4; ++k) z[k] = vld1q_u32(&depth_[addr + k * 4]);
      // One neighbour: the id differs and z < neighbour z, as a byte mask.
      auto nb = [&](u32 naddr) -> uint8x16_t {
        const uint8x16_t nid = vld4q_u8(ab + naddr * 4).val[3];
        uint32x4_t lt[4];
        for (u32 k = 0; k < 4; ++k) lt[k] = vcltq_u32(z[k], vld1q_u32(&depth_[naddr + k * 4]));
        const uint8x16_t lt8 = vcombine_u8(vmovn_u16(vcombine_u16(vmovn_u32(lt[0]), vmovn_u32(lt[1]))),
                                           vmovn_u16(vcombine_u16(vmovn_u32(lt[2]), vmovn_u32(lt[3]))));
        return vbicq_u8(lt8, vceqq_u8(id, nid));
      };
      uint8x16_t mark = vorrq_u8(vorrq_u8(nb(addr - 1), nb(addr + 1)), vorrq_u8(nb(up + x), nb(dn + x)));
      mark = vandq_u8(mark, edge);
      if (compat::maxv_u8(mark) == 0) continue;
      const uint8x16_t idx = vshrq_n_u8(id, 3);
      uint8x16x4_t c = vld4q_u8(cb + addr * 4);
      c.val[0] = vbslq_u8(mark, compat::tbl1q_u8(er, idx), c.val[0]);
      c.val[1] = vbslq_u8(mark, compat::tbl1q_u8(eg, idx), c.val[1]);
      c.val[2] = vbslq_u8(mark, compat::tbl1q_u8(ebl, idx), c.val[2]);
      vst4q_u8(cb + addr * 4, c);
      // attr = (attr & 0xFFFFE0FF) | 0x1000: byte 1 keeps bits 5-7, coverage 0x10.
      at.val[1] = vbslq_u8(mark, vorrq_u8(vandq_u8(at.val[1], vdupq_n_u8(0xE0)), vdupq_n_u8(0x10)), at.val[1]);
      vst4q_u8(ab + addr * 4, at);
    }
  }
  if (dispcnt & (1 << 7)) {
    // Fog on the top two pixels (the lower one feeds anti-aliasing).
    const bool fogcolor = !(dispcnt & (1 << 6));
    u32 fr, fg, fb; rgb15_to_666(static_cast<u16>(rs_->fog_color), fr, fg, fb);
    const u32 fa = (rs_->fog_color >> 16) & 0x1F;
    const uint8x8_t vfr = vdup_n_u8(static_cast<u8>(fr)), vfg = vdup_n_u8(static_cast<u8>(fg)), vfb = vdup_n_u8(static_cast<u8>(fb)), vfa = vdup_n_u8(static_cast<u8>(fa));
    // The 34-entry density table in a 64-byte lookup (indices 0..33 reach it).
    alignas(16) u8 dt[64] = {};
    std::memcpy(dt, rs_->fog_density.data(), 34);
    const uint8x16x4_t dens = {vld1q_u8(dt), vld1q_u8(dt + 16), vld1q_u8(dt + 32), vld1q_u8(dt + 48)};
    const uint32x4_t voff = vdupq_n_u32(rs_->fog_offset), v32 = vdupq_n_u32(32), vfrac = vdupq_n_u32(0x1FFFF);
    const int32x4_t vshift = vdupq_n_s32(static_cast<s32>(rs_->fog_shift));
    // fog_density on 16 lanes: table index and 17-bit fraction from the
    // depth, the two table entries by lookup, and the interpolation as
    // d0 + ((d1 - d0) * frac >> 17) with an arithmetic shift, which is the
    // scalar (d0 * (2^17 - frac) + d1 * frac) >> 17 exactly.
    auto density16 = [&](u32 addr) -> uint8x16_t {
      uint32x4_t id[4], frac[4];
      for (u32 k = 0; k < 4; ++k) {
        uint32x4_t zz = vld1q_u32(&depth_[addr + k * 4]);
        const uint32x4_t below = vcltq_u32(zz, voff);
        zz = vshlq_u32(vshrq_n_u32(vsubq_u32(zz, voff), 2), vshift);
        uint32x4_t i = vshrq_n_u32(zz, 17);
        const uint32x4_t ge32 = vcgeq_u32(i, v32);
        id[k] = vbicq_u32(vminq_u32(i, v32), below);
        frac[k] = vbicq_u32(vandq_u32(zz, vfrac), vorrq_u32(ge32, below));
      }
      const uint8x16_t i8 = vcombine_u8(vmovn_u16(vcombine_u16(vmovn_u32(id[0]), vmovn_u32(id[1]))),
                                        vmovn_u16(vcombine_u16(vmovn_u32(id[2]), vmovn_u32(id[3]))));
      const uint8x16_t d0 = compat::tbl4q_u8(dens, i8), d1 = compat::tbl4q_u8(dens, vaddq_u8(i8, vdupq_n_u8(1)));
      const int16x8_t dlo = vreinterpretq_s16_u16(vsubl_u8(vget_low_u8(d1), vget_low_u8(d0)));
      const int16x8_t dhi = vreinterpretq_s16_u16(compat::subl_high_u8(d1, d0));
      const int32x4_t dd[4] = {vmovl_s16(vget_low_s16(dlo)), compat::movl_high_s16(dlo), vmovl_s16(vget_low_s16(dhi)), compat::movl_high_s16(dhi)};
      const uint16x8_t d0lo = vmovl_u8(vget_low_u8(d0)), d0hi = compat::movl_high_u8(d0);
      const int32x4_t b[4] = {vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(d0lo))), vreinterpretq_s32_u32(compat::movl_high_u16(d0lo)),
                              vreinterpretq_s32_u32(vmovl_u16(vget_low_u16(d0hi))), vreinterpretq_s32_u32(compat::movl_high_u16(d0hi))};
      uint32x4_t d[4];
      for (u32 k = 0; k < 4; ++k) {
        int32x4_t v = vaddq_s32(b[k], vshrq_n_s32(vmulq_s32(dd[k], vreinterpretq_s32_u32(frac[k])), 17));
        const uint32x4_t sat = vcgeq_u32(vreinterpretq_u32_s32(v), vdupq_n_u32(127));
        d[k] = vbslq_u32(sat, vdupq_n_u32(128), vreinterpretq_u32_s32(v));
      }
      return vcombine_u8(vmovn_u16(vcombine_u16(vmovn_u32(d[0]), vmovn_u32(d[1]))),
                         vmovn_u16(vcombine_u16(vmovn_u32(d[2]), vmovn_u32(d[3]))));
    };
    // (f * d + c * (128 - d)) >> 7 on 16 lanes; d <= 128 so 128 - d is a byte.
    auto mix = [](uint8x16_t c, uint8x8_t f, uint8x16_t d, uint8x16_t inv) -> uint8x16_t {
      const uint16x8_t lo = vmlal_u8(vmull_u8(f, vget_low_u8(d)), vget_low_u8(c), vget_low_u8(inv));
      const uint16x8_t hi = vmlal_u8(vmull_u8(f, vget_high_u8(d)), vget_high_u8(c), vget_high_u8(inv));
      return vcombine_u8(vshrn_n_u16(lo, 7), vshrn_n_u16(hi, 7));
    };
    auto apply16 = [&](u32 addr, uint8x16_t m) {
      const uint8x16_t d = density16(addr), inv = vsubq_u8(vdupq_n_u8(128), d);
      uint8x16x4_t c = vld4q_u8(cb + addr * 4);
      if (fogcolor) {
        c.val[0] = vbslq_u8(m, mix(c.val[0], vfr, d, inv), c.val[0]);
        c.val[1] = vbslq_u8(m, mix(c.val[1], vfg, d, inv), c.val[1]);
        c.val[2] = vbslq_u8(m, mix(c.val[2], vfb, d, inv), c.val[2]);
      }
      c.val[3] = vbslq_u8(m, mix(vandq_u8(c.val[3], vdupq_n_u8(0x1F)), vfa, d, inv), c.val[3]);
      vst4q_u8(cb + addr * 4, c);
    };
    const bool under = dispcnt & (1 << 4);   // the lower pixel is only read by the AA blend
    for (u32 x = 0; x < 256; x += 16) {
      const u32 addr = base + x;
      const uint8x16x4_t at = vld4q_u8(ab + addr * 4);
      const uint8x16_t fog = vtstq_u8(at.val[1], vdupq_n_u8(0x80));
      if (compat::maxv_u8(fog)) apply16(addr, fog);
      if (!under) continue;
      const uint8x16_t edge = vtstq_u8(at.val[0], vdupq_n_u8(0xF));
      if (compat::maxv_u8(edge) == 0) continue;
      const u32 under = addr + RSIZE;
      const uint8x16_t ufog = vandq_u8(edge, vtstq_u8(vld4q_u8(ab + under * 4).val[1], vdupq_n_u8(0x80)));
      if (compat::maxv_u8(ufog)) apply16(under, ufog);
    }
  }
  if (game_aa_) {
    // Anti-aliasing: blend edge pixels with the pixel underneath by coverage.
    // Coverage 31 keeps the top pixel, 0 takes the one underneath whole;
    // otherwise (cov + 1) / 32 of the top over the rest of the bottom, the
    // colour only when something is underneath, the alpha always.
    const uint8x16_t v31 = vdupq_n_u8(31), v32 = vdupq_n_u8(32), v0 = vdupq_n_u8(0), a5 = vdupq_n_u8(0x1F);
    auto blend = [](uint8x16_t t, uint8x16_t b, uint8x16_t c1, uint8x16_t c2) -> uint8x16_t {
      const uint16x8_t lo = vmlal_u8(vmull_u8(vget_low_u8(t), vget_low_u8(c1)), vget_low_u8(b), vget_low_u8(c2));
      const uint16x8_t hi = vmlal_u8(vmull_u8(vget_high_u8(t), vget_high_u8(c1)), vget_high_u8(b), vget_high_u8(c2));
      return vcombine_u8(vshrn_n_u16(lo, 5), vshrn_n_u16(hi, 5));
    };
    for (u32 x = 0; x < 256; x += 16) {
      const u32 addr = base + x;
      const uint8x16x4_t at = vld4q_u8(ab + addr * 4);
      const uint8x16_t cov = vandq_u8(at.val[1], a5);
      const uint8x16_t m = vbicq_u8(vtstq_u8(at.val[0], vdupq_n_u8(0xF)), vceqq_u8(cov, v31));
      if (compat::maxv_u8(m) == 0) continue;
      const uint8x16x4_t top = vld4q_u8(cb + addr * 4), bot = vld4q_u8(cb + (addr + RSIZE) * 4);
      const uint8x16_t c1 = vaddq_u8(cov, vdupq_n_u8(1)), c2 = vsubq_u8(v32, c1);
      const uint8x16_t ta = vandq_u8(top.val[3], a5), ba = vandq_u8(bot.val[3], a5);
      const uint8x16_t under = vtstq_u8(ba, ba), whole = vceqq_u8(cov, v0);
      uint8x16x4_t o;
      for (u32 k = 0; k < 3; ++k) o.val[k] = vbslq_u8(under, blend(top.val[k], bot.val[k], c1, c2), top.val[k]);
      o.val[3] = blend(ta, ba, c1, c2);
      for (u32 k = 0; k < 4; ++k) o.val[k] = vbslq_u8(m, vbslq_u8(whole, bot.val[k], o.val[k]), top.val[k]);
      vst4q_u8(cb + addr * 4, o);
    }
  }
  std::memcpy(&out_dst_[y * 256], &color_[row_of(y) + 1], 256 * sizeof(u32));
}
#else
void Renderer3D::final_pass(s32 y) { final_pass_ref(y); }
#endif

// Randomised buffers through final_pass and final_pass_ref with every pass
// enabled (edge marking, fog with and without colour, anti-aliasing), the
// three planes compared afterwards. Returns the number of differing words.
u32 Renderer3D::selftest_final_pass(u32 seed, u32 dispcnt) {
  RenderState rs;
  rs.dispcnt = dispcnt;
  u32 st = seed * 2654435761u + 1;
  auto rnd = [&]() { st ^= st << 13; st ^= st >> 17; st ^= st << 5; return st; };
  for (auto& e : rs.edge) e = static_cast<u16>(rnd());
  for (auto& d : rs.fog_density) d = static_cast<u8>(rnd() & 0x7F);
  rs.fog_color = rnd() & 0x1F7FFF;
  rs.fog_offset = rnd() & 0x7FFF; rs.fog_shift = rnd() & 0xF;
  const RenderState* saved = rs_;
  const u32 saved_dispcnt = dispcnt_;
  rs_ = &rs; dispcnt_ = dispcnt; game_aa_ = dispcnt & (1u << 4);
  expand_toon();   // the edge colour planes come from rs_
  u32 diffs = 0;
  for (s32 y = 0; y < 8; ++y) {
    for (u32 i = 0; i < RSIZE * 2; ++i) {
      const u32 r = rnd();
      color_[i] = (r & 0x3F3F3F) | ((r >> 3) & 0x1F000000);
      depth_[i] = (rnd() >> 8) & ((seed & 2) ? 0xFFFFFF : 0xFFFF);
      // Edge flags on most lanes, coverage over the full range, fog bit half the time.
      const u32 a = rnd();
      attr_[i] = (a & 0x3F000000) | (a & 0x7F0000) | ((a >> 20) & 0x1F00) | ((a & 0x100) ? 0x8000 : 0) | (((a >> 4) & 7) ? (a & 0xF) : 0) | (a & 0x10);
    }
    line_touched_[y] = true;
    auto c0 = color_, d0 = depth_, a0 = attr_;
    std::vector<u32> o0(256 * 8), o1(256 * 8);   // final_pass writes out_dst_[y * 256 ..]
    out_dst_ = o0.data(); final_pass_ref(y);
    auto c1 = color_, a1 = attr_;
    color_ = c0; depth_ = d0; attr_ = a0;
    out_dst_ = o1.data(); final_pass(y);
    for (u32 i = 0; i < RSIZE * 2; ++i) {
      if (color_[i] != c1[i] && !diffs) fprintf(stderr, "final_pass y=%d colour[%u] (x=%d, %s) neon %08x ref %08x attr %08x depth %08x\n", y, i, static_cast<int>(i % W) - 1, i >= RSIZE ? "under" : "top", color_[i], c1[i], a0[i], d0[i]);
      if (attr_[i] != a1[i] && !diffs) fprintf(stderr, "final_pass y=%d attr[%u] neon %08x ref %08x\n", y, i, attr_[i], a1[i]);
      diffs += (color_[i] != c1[i]) + (attr_[i] != a1[i]);
    }
    for (u32 i = 0; i < 256; ++i) diffs += o0[y * 256 + i] != o1[y * 256 + i];
  }
  out_dst_ = out_[display_].data();
  rs_ = saved; dispcnt_ = saved_dispcnt;
  return diffs;
}

// The clear is done per line, just before the line is rendered (the final
// pass of line y-1 runs after line y, so the neighbours it reads are ready);
// the one-pixel border rows (y = -1 and 192) are written into the ring just
// before the final pass of the line that reads them. The lower pixel
// buffers (AA) are never cleared, as on the reference renderer.
void Renderer3D::clear_border(s32 y) {
  const u32 clearz = ((rs_->clear_attr2 & 0x7FFF) * 0x200) + 0x1FF;
  const u32 polyid = rs_->clear_attr1 & 0x3F000000;
  const u32 row = row_of(y);
  // The border is a constant row. Bulk fills avoid three scalar stores per
  // pixel and keep the clear in the same cache-friendly shape as the tile
  // buffers used by the rasteriser.
  std::fill(color_.begin() + row, color_.begin() + row + W, 0u);
  std::fill(depth_.begin() + row, depth_.begin() + row + W, clearz);
  std::fill(attr_.begin() + row, attr_.begin() + row + W, polyid);
}

void Renderer3D::clear_line(s32 y) {
  const u32 clearz = ((rs_->clear_attr2 & 0x7FFF) * 0x200) + 0x1FF;
  u32 polyid = rs_->clear_attr1 & 0x3F000000;
  const u32 row = row_of(y);
  color_[row] = 0; depth_[row] = clearz; attr_[row] = polyid;
  color_[row + 257] = 0; depth_[row + 257] = clearz; attr_[row + 257] = polyid;
  u32* color = &color_[row + 1]; u32* depth = &depth_[row + 1]; u32* attr = &attr_[row + 1];
  if (rs_->dispcnt & (1 << 14)) {
    // Clear image from texture slots 2 (colour) and 3 (depth), scrolled. The
    // source line is 512 bytes, 512-aligned, so it never crosses a 16 KB
    // block: when both slots map to one bank each, the line is two contiguous
    // runs (the wrap at column 256) through the kernels instead of two
    // view lookups per pixel. A slot mapped to several banks (or none) keeps
    // the per-pixel path, which reads through the view.
    const u8 yoff = static_cast<u8>(((rs_->clear_attr2 >> 24) & 0xFF) + y);
    const u32 xoff = (rs_->clear_attr2 >> 16) & 0xFF;
    const u8* crow = texv_->direct(0x40000 + (yoff << 9), 512);
    const u8* drow = texv_->direct(0x60000 + (yoff << 9), 512);
    if (crow && drow) {
      const u16* c16 = reinterpret_cast<const u16*>(crow);
      const u16* d16 = reinterpret_cast<const u16*>(drow);
      const u32 n0 = 256 - xoff;
      kern::active::clear_image_run(c16 + xoff, d16 + xoff, n0, polyid, color, depth, attr);
      if (xoff) kern::active::clear_image_run(c16, d16, xoff, polyid, color + n0, depth + n0, attr + n0);
    } else {
      u8 xo = static_cast<u8>(xoff);
      for (int x = 0; x < 256; ++x, ++xo) {
        const u16 v2 = tex16(0x40000 + (yoff << 9) + (xo << 1));
        const u16 v3 = tex16(0x60000 + (yoff << 9) + (xo << 1));
        u32 r, g, b; rgb15_to_666(v2, r, g, b);
        const u32 a = (v2 & 0x8000) ? 0x1F000000 : 0;
        color[x] = r | (g << 8) | (b << 16) | a;
        depth[x] = ((v3 & 0x7FFF) * 0x200) + 0x1FF;
        attr[x] = polyid | (v3 & 0x8000);
      }
    }
  } else {
    u32 r, g, b; rgb15_to_666(static_cast<u16>(rs_->clear_attr1), r, g, b);
    const u32 a = (rs_->clear_attr1 >> 16) & 0x1F;
    const u32 c = r | (g << 8) | (b << 16) | (a << 24);
    polyid |= (rs_->clear_attr1 & 0x8000);
    // Most frames use a solid clear. Keep this path bulk-oriented: unlike the
    // image clear above, every destination value is uniform and needs no per
    // pixel address or VRAM lookup.
    std::fill(color, color + 256, c);
    std::fill(depth, depth + 256, clearz);
    std::fill(attr, attr + 256, polyid);
  }
}

// A large polygon drawn only over the part of the screen where its texture has anything in it. A game that
// draws a 2D layer as a screen-sized polygon (GS: Dark Dawn's title: three of them, a texel a pixel, 68-84% of
// the texels of alpha 0) has the raster shade and discard the empty part in every pass the polygon takes, at
// about 1.2 ms a screen of area at 2x on the Mali-G52. The texels in the polygon's texcoord range are scanned
// once per texture version and range for the box of those with any alpha; the polygon is clipped to that box, a
// texel wider, in texture space (the cut placed as the perspective-correct interpolation places that
// texcoord), and the clipped polygon's bounds on the screen become the draw's scissor (Raster3D::scissor_buffer).
// The polygon itself goes out as it is, so every pixel still drawn is the same; an alpha-0 texel draws nothing
// in every blend mode but decal, so only empty pixels are left out. Returns 1: nothing to do; 2: `rect` (x0, y0,
// x1, y1 in DS pixels, the last two exclusive) is the scissor; 0: no texel of the range has alpha.
// DS_PF_SPRITE (vk_layout.h). Smaller than what gpu_tex_clip cuts, so the two never meet.
static u32 gpu_sprite(const vk::GpuPoly& o, const vk::GpuVert* v) {
  using namespace ds::gpu::vk;
  static const bool on = !(std::getenv("DS_GPU_SPRITE") && std::getenv("DS_GPU_SPRITE")[0] == '0');   // DS_GPU_SPRITE=0: every polygon as the game's own triangles (A/B)
  if (!on) return 0;
  if (o.nverts != 4 || (o.flags & (DS_PF_SHADOW | DS_PF_SHADOW_MASK)) || v[1].w != v[0].w || v[2].w != v[0].w || v[3].w != v[0].w) return 0;
  const s32 ax = v[1].sx - v[0].sx, ay = v[1].sy - v[0].sy, bx = v[2].sx - v[1].sx, by = v[2].sy - v[1].sy;
  if (!((ax != 0 && ay == 0 && bx == 0 && by != 0) || (ax == 0 && ay != 0 && bx != 0 && by == 0))) return 0;
  if (v[3].sx != v[0].sx + bx || v[3].sy != v[0].sy + by) return 0;
  if (v[3].s != v[0].s + v[2].s - v[1].s || v[3].t != v[0].t + v[2].t - v[1].t) return 0;   // the texture on one plane
  s32 x0 = v[0].fx, x1 = x0, y0 = v[0].fy, y1 = y0;
  for (u32 k = 1; k < 4; ++k) { x0 = std::min(x0, v[k].fx); x1 = std::max(x1, v[k].fx); y0 = std::min(y0, v[k].fy); y1 = std::max(y1, v[k].fy); }
  if (s64{x1 - x0} * (y1 - y0) >= s64{64 * 16} * (48 * 16)) return 0;
  // Texels a pixel along each side, in 12.4 over whole pixels: 3/4 to 4/3.
  const s32 la = std::abs(ax + ay) * 16, lb = std::abs(bx + by) * 16;
  const s32 ta = std::max(std::abs(v[1].s - v[0].s), std::abs(v[1].t - v[0].t)), tb = std::max(std::abs(v[2].s - v[1].s), std::abs(v[2].t - v[1].t));
  if (ta * 4 < la * 3 || ta * 3 > la * 4 || tb * 4 < lb * 3 || tb * 3 > lb * 4) return 0;
  return DS_PF_SPRITE;
}

// A sprite (DS_PF_SPRITE) goes onto whole pixels, which is the DS's own place for it; a polygon of the 3D world
// stays on its 28.4 position. A small flat tile of a mesh can pass gpu_sprite's test beside a larger one that does
// not, and the two then cover the row (column) between them by different rules: Pokémon Platinum's floor, a tile
// 112 x 12 px beside one 112 x 67 along y = 73.875, the row between drawn by neither and edge-marked black on both
// sides, a seam that opened and closed as the camera moved. So a sprite joined through a shared vertex (the
// same 28.4 position), directly or through other sprites, to a polygon that is not one is not a sprite either: its
// mesh keeps one rule. Sprites that only meet each other (a HUD's tiles) stay on whole pixels.
static void gpu_sprite_mesh(vk::GpuPoly* gp, u32 np, const vk::GpuVert* gv) {
  using namespace ds::gpu::vk;
  std::vector<u32> parent;   // union-find over the sprites, by index into gp
  std::unordered_map<u64, u32> at;   // a sprite's vertex position -> a sprite there
  for (u32 i = 0; i < np; ++i) if (gp[i].flags & DS_PF_SPRITE) { if (parent.empty()) { parent.resize(np); at.reserve(64); } parent[i] = i; }
  if (parent.empty()) return;
  auto find = [&](u32 x) { while (parent[x] != x) { parent[x] = parent[parent[x]]; x = parent[x]; } return x; };
  auto key = [&](const GpuVert& v) { return (u64(u32(v.fx)) << 32) | u32(v.fy); };
  for (u32 i = 0; i < np; ++i) {
    if (!(gp[i].flags & DS_PF_SPRITE)) continue;
    for (u32 k = 0; k < gp[i].nverts; ++k) {
      auto [it, fresh] = at.try_emplace(key(gv[gp[i].first_vert + k]), i);
      if (!fresh) { const u32 a = find(i), b = find(it->second); if (a != b) parent[a] = b; }
    }
  }
  std::vector<u8> meshed(np, 0);   // by root
  bool any = false;
  for (u32 i = 0; i < np; ++i) {
    if (gp[i].flags & DS_PF_SPRITE) continue;
    for (u32 k = 0; k < gp[i].nverts; ++k) {
      const auto it = at.find(key(gv[gp[i].first_vert + k]));
      if (it != at.end()) { meshed[find(it->second)] = 1; any = true; }
    }
  }
  if (any) for (u32 i = 0; i < np; ++i) if ((gp[i].flags & DS_PF_SPRITE) && meshed[find(i)]) gp[i].flags &= ~DS_PF_SPRITE;
}

static u32 gpu_tex_clip(const TextureCache::Ref& r, const vk::GpuPoly& o, const vk::GpuVert* v, s32 rect[4]) {
  using namespace ds::gpu::vk;
  const u32 n = o.nverts;
  if (!r.transparent || n < 3 || n > 6 || ((o.attr >> 4) & 3u) == 1u || (o.flags & (DS_PF_SHADOW | DS_PF_SHADOW_MASK)) || o.span_base != DS_SPAN_NONE) return 1;
  const s32 w = static_cast<s32>(o.tex_w), h = static_cast<s32>(o.tex_h);
  s32 s0 = 0x7FFFFFFF, s1 = -0x7FFFFFFF, t0 = s0, t1 = s1, x0 = s0, x1 = s1, y0 = s0, y1 = s1;
  for (u32 k = 0; k < n; ++k) {
    s0 = std::min(s0, v[k].s); s1 = std::max(s1, v[k].s); t0 = std::min(t0, v[k].t); t1 = std::max(t1, v[k].t);
    x0 = std::min(x0, v[k].fx); x1 = std::max(x1, v[k].fx); y0 = std::min(y0, v[k].fy); y1 = std::max(y1, v[k].fy);
    if (v[k].w <= 0) return 1;
  }
  // Worth it on a polygon of a sixteenth of the screen or more, whose texcoords stay on the texture itself
  // (no wrap to follow). A coordinate on the far edge itself takes the last texel under a clamp and texel 0
  // under a repeat: there the first column (row) of the range must be empty too, or nothing is cut.
  if (s64{x1 - x0} * (y1 - y0) < s64{64 * 16} * (48 * 16)) return 1;
  if (s0 < 0 || t0 < 0 || s1 > w * 16 || t1 > h * 16 || s1 <= s0 || t1 <= t0 || static_cast<u32>(w * h) > r.words) return 1;
  const s32 ts0 = s0 >> 4, ts1 = std::min(s1 >> 4, w - 1), tt0 = t0 >> 4, tt1 = std::min(t1 >> 4, h - 1);   // texels a pixel of the polygon can take, inclusive
  if (s1 == w * 16 && (o.texparam & 0x10000u)) { for (s32 t = tt0; t <= tt1; ++t) if ((r.texels[t * w] >> 16) & 0x1Fu) return 1; }
  if (t1 == h * 16 && (o.texparam & 0x20000u)) { for (s32 x = ts0; x <= ts1; ++x) if ((r.texels[x] >> 16) & 0x1Fu) return 1; }
  struct Box { s32 s0, s1, t0, t1; };
  static std::unordered_map<u64, std::pair<u64, Box>> cache;   // texture and version -> range, box (the emulation thread alone)
  const u64 key = (u64{r.id} << 32) | r.version, range = (u64(ts0) << 48) | (u64(ts1) << 32) | (u64(tt0) << 16) | u64(tt1);
  Box b;
  if (auto it = cache.find(key); it != cache.end() && it->second.first == range) b = it->second.second;
  else {
    b = Box{0x7FFF, -1, 0x7FFF, -1};
    for (s32 t = tt0; t <= tt1; ++t) {
      const u32* row = r.texels + t * w;
      for (s32 x = ts0; x <= ts1; ++x) if ((row[x] >> 16) & 0x1Fu) { b.s0 = std::min(b.s0, x); b.s1 = std::max(b.s1, x); b.t0 = std::min(b.t0, t); b.t1 = std::max(b.t1, t); }
    }
    if (cache.size() > 512) cache.clear();
    cache[key] = {range, b};
  }
  if (b.s1 < 0) return 0;
  if (s64{b.s1 - b.s0 + 1} * (b.t1 - b.t0 + 1) * 5 > s64{ts1 - ts0 + 1} * (tt1 - tt0 + 1) * 4) return 1;   // under a fifth to gain
  // The four cuts, in 12.4 texcoords, a texel outside the box (rounding of the new vertices stays in empty texels).
  const double cut[4] = {(b.s0 - 1) * 16.0, (b.s1 + 2) * 16.0, (b.t0 - 1) * 16.0, (b.t1 + 2) * 16.0};
  struct V { double x, y, z, iw, s, t, r, g, b; };   // screen position, depth, 1/w; the attributes as they are
  V a[16], c[16]; u32 na = n;
  for (u32 k = 0; k < n; ++k) a[k] = V{double(v[k].fx), double(v[k].fy), double(v[k].z), 1.0 / v[k].w, double(v[k].s), double(v[k].t), double(v[k].r), double(v[k].g), double(v[k].b)};
  const bool wdepth = (o.flags & DS_PF_WBUFFER) != 0;
  for (u32 side = 0; side < 4 && na >= 3; ++side) {
    const bool on_s = side < 2, upper = side & 1; const double lim = cut[side];
    auto coord = [&](const V& q) { return on_s ? q.s : q.t; };
    auto inside = [&](const V& q) { return upper ? coord(q) <= lim : coord(q) >= lim; };
    bool any_out = false; for (u32 k = 0; k < na; ++k) any_out = any_out || !inside(a[k]);
    if (!any_out) continue;
    u32 nc = 0;
    for (u32 k = 0; k < na; ++k) {
      const V& p0 = a[k]; const V& p1 = a[(k + 1) % na];
      const bool in0 = inside(p0), in1 = inside(p1);
      if (in0) c[nc++] = p0;
      if (in0 != in1) {
        // Where along the edge, on the screen, the texcoord (interpolated over w) is the cut.
        const double A = coord(p0) * p0.iw, B = coord(p1) * p1.iw, den = (B - A) - lim * (p1.iw - p0.iw);
        const double u = den != 0.0 ? std::clamp((lim * p0.iw - A) / den, 0.0, 1.0) : 0.5;
        V q; q.x = p0.x + (p1.x - p0.x) * u; q.y = p0.y + (p1.y - p0.y) * u; q.iw = p0.iw + (p1.iw - p0.iw) * u;
        auto persp = [&](double f0, double f1) { return (f0 * p0.iw + (f1 * p1.iw - f0 * p0.iw) * u) / q.iw; };
        q.s = persp(p0.s, p1.s); q.t = persp(p0.t, p1.t); q.r = persp(p0.r, p1.r); q.g = persp(p0.g, p1.g); q.b = persp(p0.b, p1.b);
        q.z = wdepth ? persp(p0.z, p1.z) : p0.z + (p1.z - p0.z) * u;
        (on_s ? q.s : q.t) = lim;
        c[nc++] = q;
      }
    }
    na = nc; std::copy(c, c + nc, a);
  }
  if (na < 3) return 0;
  double bx0 = 1e30, bx1 = -1e30, by0 = 1e30, by1 = -1e30;
  for (u32 k = 0; k < na; ++k) { bx0 = std::min(bx0, a[k].x); bx1 = std::max(bx1, a[k].x); by0 = std::min(by0, a[k].y); by1 = std::max(by1, a[k].y); }
  rect[0] = std::clamp(static_cast<s32>(std::floor(bx0 / 16.0)) - 1, 0, 256); rect[1] = std::clamp(static_cast<s32>(std::floor(by0 / 16.0)) - 1, 0, 192);
  rect[2] = std::clamp(static_cast<s32>(std::ceil(bx1 / 16.0)) + 1, 0, 256);  rect[3] = std::clamp(static_cast<s32>(std::ceil(by1 / 16.0)) + 1, 0, 192);
  if (rect[2] <= rect[0] || rect[3] <= rect[1]) return 0;
  // Worth a draw of its own only if the box is well inside the polygon's.
  const s64 full = s64{std::min(x1 >> 4, 256) - std::max(x0 >> 4, 0)} * (std::min(y1 >> 4, 192) - std::max(y0 >> 4, 0));
  if (s64{rect[2] - rect[0]} * (rect[3] - rect[1]) * 5 > full * 4) return 1;
  return 2;
}

// Whether an opaque polygon of texture `r` can fail the alpha test, i.e.
// draws in the GPU raster's discard pass, not its early-depth one: the
// texture has alpha-0 texels and the polygon's texcoord range reaches a
// block of them (alpha_grid.h). The fragment stage clamps a pixel's
// texcoords to that range.
static bool gpu_alpha_tested(const TextureCache::Ref& r, const vk::GpuPoly& o, const vk::GpuVert* v) {
  if (!r.transparent) return false;
  s32 s0 = 0x7FFF, s1 = -0x8000, t0 = 0x7FFF, t1 = -0x8000;
  for (u32 k = 0; k < o.nverts; ++k) { s0 = std::min(s0, v[k].s); s1 = std::max(s1, v[k].s); t0 = std::min(t0, v[k].t); t1 = std::max(t1, v[k].t); }
  return alpha_grid_tested(r.alpha_grid, o.attr, o.texparam, o.tex_w, o.tex_h, s0, s1, t0, t1);
}
// Which of a translucent polygon's two passes its pixels cannot reach (DS_PF_A31_NONE, DS_PF_A31_ALL:
// alpha_grid.h alpha_pass_flags), so the rasters leave that pass out for it: Golden Sun: Dark Dawn and
// Phantom Hourglass draw full layers through textures of the alpha formats that are opaque nearly
// everywhere, or nowhere.
static u32 gpu_alpha_passes(const TextureCache::Ref* r, const vk::GpuPoly& o, const vk::GpuVert* v) {
  if ((o.flags & (DS_PF_TRANSLUCENT | DS_PF_SHADOW | DS_PF_SHADOW_MASK)) != DS_PF_TRANSLUCENT) return 0u;
  s32 s0 = 0x7FFF, s1 = -0x8000, t0 = 0x7FFF, t1 = -0x8000;
  for (u32 k = 0; k < o.nverts; ++k) { s0 = std::min(s0, v[k].s); s1 = std::max(s1, v[k].s); t0 = std::min(t0, v[k].t); t1 = std::max(t1, v[k].t); }
  return alpha_pass_flags(r ? r->grid31 : 0, r ? r->grid_part : 0, o.attr, o.texparam, (o.flags & DS_PF_TEXTURED) != 0u, o.tex_w, o.tex_h, s0, s1, t0, t1, true);
}
void Renderer3D::gpu_dump(const Gpu3D& gx, const Polygon* const* polys, u32 npoly) {
  using namespace ds::gpu::vk;
  std::FILE* f = std::fopen(gpu_dump_path_, "wb");
  if (!f) { std::fprintf(stderr, "gpu dump: could not open %s\n", gpu_dump_path_); return; }
  std::vector<GpuPoly> gp; std::vector<GpuVert> gv; std::vector<u32> tex, shrun, texpals;
  std::vector<u8> line_mask(192, 0); std::vector<u32> line_run(192, 0);
  std::unordered_map<const u32*, u32> arena;   // decoded texture -> word offset
  bool any_mask = false;
  for (u32 i = 0; i < npoly; ++i) any_mask = any_mask || (polys[i]->shadow_mask && !polys[i]->degenerate);
  u32 first_ordered = ~0u, nsprite = 0;
  const bool alpha_all_fail = rs_->alpha_ref >= 31;
  for (u32 i = 0; i < npoly; ++i) {
    const Polygon& p = *polys[i];
    if (p.degenerate) continue;
    if (first_ordered == ~0u && (alpha_all_fail || p.translucent || p.shadow_mask || p.shadow)) first_ordered = static_cast<u32>(gp.size());
    GpuPoly o{};
    o.first_vert = static_cast<u32>(gv.size()); o.nverts = p.nverts; o.attr = p.attr; o.texparam = p.texparam;
    o.ytop = p.ytop; o.ybot = p.ybot; o.span_base = DS_SPAN_NONE; o.vbot = p.vbot;
    o.flags = (p.translucent ? DS_PF_TRANSLUCENT : 0u) | (p.wbuffer ? DS_PF_WBUFFER : 0u) | (p.facing ? DS_PF_FRONTFACING : 0u) |
              (p.shadow_mask ? DS_PF_SHADOW_MASK : 0u) | (p.shadow ? DS_PF_SHADOW : 0u);
    std::vector<u32> run(DS_SHRUN_LINES, 0);
    if (any_mask) {
      const s32 y0 = p.ytop < 0 ? 0 : p.ytop, y1 = p.ybot > 191 ? 191 : p.ybot;
      if (p.shadow_mask) { for (s32 y = y0; y <= y1; ++y) { const u32 u = static_cast<u32>(y); if (!line_mask[u]) { ++line_run[u]; line_mask[u] = 1; } run[u] = line_run[u]; } }
      else for (s32 y = y0; y <= y1; ++y) line_mask[static_cast<u32>(y)] = 0;
    }
    s32 xmin = 0x7FFFFFFF, xmax = -0x7FFFFFFF;
    for (u32 j = 0; j < p.nverts; ++j) {
      const Vertex& v = gx.vertex(p.vtx[j]);
      GpuVert d{}; d.sx = v.sx; d.sy = v.sy; d.z = p.z[j]; d.w = p.w[j]; d.r = v.fcol[0]; d.g = v.fcol[1]; d.b = v.fcol[2]; d.s = v.tex[0]; d.t = v.tex[1]; d.fx = v.fx; d.fy = v.fy;
      gv.push_back(d);
      xmin = std::min(xmin, d.sx); xmax = std::max(xmax, d.sx);
    }
    o.xmin = xmin; o.xmax = xmax;
    const u32 fmt = (p.texparam >> 26) & 7;
    if ((dispcnt_ & 1) && fmt != 0) {
      Shade sh; texture_fields(sh, p);
      const TextureCache::Ref r = texcache_.lookup_ref(*vm_, sh.fmt, sh.base, static_cast<u32>(sh.width), static_cast<u32>(sh.height), sh.texpal, sh.alpha0);
      if (r.texels) {
        auto it = arena.find(r.texels);
        u32 off;
        if (it == arena.end()) { off = static_cast<u32>(tex.size()); tex.insert(tex.end(), r.texels, r.texels + r.words); arena.emplace(r.texels, off); }
        else off = it->second;
        o.tex_offset = off; o.tex_w = static_cast<u32>(sh.width); o.tex_h = static_cast<u32>(sh.height); o.flags |= DS_PF_TEXTURED;
        const bool may_alpha = (p.texparam & (1u << 29)) || fmt == 5 || fmt == 7 || fmt == 1 || fmt == 6;   // as gpu_submit
        if (may_alpha && gpu_alpha_tested(r, o, gv.data() + o.first_vert)) o.flags |= DS_PF_TEX_ALPHA;
        o.flags |= gpu_alpha_passes(&r, o, gv.data() + o.first_vert);
        o.flags |= gpu_sprite(o, gv.data() + o.first_vert); nsprite += (o.flags & DS_PF_SPRITE) != 0;
      }
    }
    if (!(o.flags & DS_PF_TEXTURED)) o.flags |= gpu_alpha_passes(nullptr, o, gv.data() + o.first_vert);
    gp.push_back(o);
    texpals.push_back(p.texpal);
    shrun.insert(shrun.end(), run.begin(), run.end());
  }
  if (first_ordered == ~0u) first_ordered = static_cast<u32>(gp.size());
  if (nsprite) gpu_sprite_mesh(gp.data(), static_cast<u32>(gp.size()), gv.data());
  GpuDumpHeader h;
  h.npoly = static_cast<u32>(gp.size()); h.nvert = static_cast<u32>(gv.size()); h.ntexels = static_cast<u32>(tex.size()); h.frame = nds_.frame_count;
  h.f.npoly = h.npoly; h.f.scale2 = 2; h.f.dispcnt = dispcnt_; h.f.alpha_ref = rs_->alpha_ref;
  h.f.first_ordered = first_ordered;
  for (u32 i = 0; i < npoly; ++i) if (!polys[i]->degenerate) { if (polys[i]->wbuffer) h.f.flags |= DS_FF_WBUFFER; break; }
  {
    const u16 c = static_cast<u16>(rs_->clear_attr1);
    auto ch = [](u16 v, u32 shift) { u32 x = (shift == 0 ? (v << 1) : (v >> shift)) & 0x3E; return x ? x + 1 : x; };
    h.f.clear_color = ch(c, 0) | (ch(c, 4) << 8) | (ch(c, 9) << 16) | (((rs_->clear_attr1 >> 16) & 0x1F) << 24);
    h.f.clear_depth = ((rs_->clear_attr2 & 0x7FFF) * 0x200) + 0x1FF;
    h.f.clear_attr = (rs_->clear_attr1 & 0x3F000000) | (rs_->clear_attr1 & 0x8000);
  }
  h.post.fog_color = rs_->fog_color; h.post.fog_offset = rs_->fog_offset; h.post.fog_shift = rs_->fog_shift;
  for (u32 i = 0; i < rs_->fog_density.size() && i < 34; ++i) h.post.density[i] = rs_->fog_density[i];
  for (u32 i = 0; i < rs_->edge.size() && i < 8; ++i) h.post.edge[i] = rs_->edge[i];
  for (u32 i = 0; i < rs_->toon.size() && i < 32; ++i) h.post.toon[i] = rs_->toon[i];
  std::fwrite(&h, sizeof h, 1, f);
  std::fwrite(gp.data(), sizeof(GpuPoly), gp.size(), f);
  std::fwrite(gv.data(), sizeof(GpuVert), gv.size(), f);
  std::fwrite(tex.data(), sizeof(u32), tex.size(), f);
  std::fwrite(shrun.data(), sizeof(u32), shrun.size(), f);
  std::fclose(f);
  std::fprintf(stderr, "gpu dump: frame %llu -> %s: %u polygons (%u opaque prefix), %u vertices, %u texel words\n",
               (unsigned long long)nds_.frame_count, gpu_dump_path_, h.npoly, first_ordered, h.nvert, h.ntexels);
  // Sidecar FILE.vram: the undecoded texture state (the reference renderer reads it: tools/upscale_pics.sh).
  // "VRAW" magic, version 1, npoly, texture bytes, palette bytes; then u32
  // texpal[npoly] (PLTT_BASE per dumped polygon, in GpuPoly order), the texture
  // VRAM and the texture palette VRAM as the raster reads them now.
  {
    const std::string vp = std::string(gpu_dump_path_) + ".vram";
    if (std::FILE* vf = std::fopen(vp.c_str(), "wb")) {
      auto view_bytes = [&](const VramView& v) {
        std::vector<u8> out(v.size);
        for (u32 a = 0; a < v.size; ++a) { const u8* b = v.ptr[a / VramView::BLOCK]; out[a] = b ? b[a & (VramView::BLOCK - 1)] : vm_->read8(v, a); }
        return out;
      };
      const std::vector<u8> tv = view_bytes(vm_->texture), pv = view_bytes(vm_->texpal);
      const u32 vh[5] = {0x57415256u, 1u, h.npoly, static_cast<u32>(tv.size()), static_cast<u32>(pv.size())};
      std::fwrite(vh, sizeof vh, 1, vf);
      std::fwrite(texpals.data(), sizeof(u32), texpals.size(), vf);
      std::fwrite(tv.data(), 1, tv.size(), vf);
      std::fwrite(pv.data(), 1, pv.size(), vf);
      std::fclose(vf);
      std::fprintf(stderr, "gpu dump: raw texture state -> %s: %u KB texture VRAM, %u KB palette VRAM\n", vp.c_str(), static_cast<u32>(tv.size() >> 10), static_cast<u32>(pv.size() >> 10));
    }
  }
  gpu_dump_path_ = nullptr;
}

void Renderer3D::render(const Gpu3D& gx) {
  // Before anything: the previous frame's bands read the texture cache and
  // this object's state, and the identical-frame path below mutates the cache
  // even when it renders nothing.
  sync_all();
  // From here to band dispatch (identical-frame check, texcache validation,
  // resolve) is R3D_PREP; band dispatch accounts separately.
  const u64 t_prep0 = prof::enabled ? prof::now_ns() : 0;
  struct PrepEnd { u64 t0; bool* done; ~PrepEnd() { if (prof::enabled && !*done) { prof::add_timed(prof::R3D_PREP, prof::now_ns() - t0); *done = true; } } };
  bool prep_done = false;
  PrepEnd prep_end{t_prep0, &prep_done};
  gx_ = &gx;
  // Sum over workers (not the slowest): the serial raster cost, which doesn't
  // move with worker count, so the band-count choice below can't self-oscillate.
  { u64 sum = 0; for (u32 w = 0; w < last_nb_ && w < 8; ++w) sum += band_ns_[w]; band_sum_ns_[1] = band_sum_ns_[0]; band_sum_ns_[0] = sum; }
  rs_frame_ = gx.render_state();
  rs_ = &rs_frame_;
  game_aa_ = aa_ && (rs_->dispcnt & (1u << 4));
  dispcnt_ = rs_->dispcnt & (aa_ ? ~0u : ~(1u << 4));
  expand_toon();
  vm_ = &nds_.bus.vram_map();
  texv_ = &vm_->texture;
  palv_ = &vm_->texpal;
  texcache_.begin_frame(nds_.frame_count);
  // A frame recorded as a stream has no polygon list: the raster's submit
  // thread builds it from the stream (gpu_stream_job). A refused one keeps the
  // last picture (the caller rebuilds the list from the stream and renders again).
  if (gx.render_stream()) {
    lean_retired_.reset();
    if (gpu_on_ && lean_ && (lean_aa_ != aa_ || lean_edge_ != aa_edge() || lean_scale2_ != gpu_scale2_)) gpu_rebuild();
    if (!geom_ready()) { geom_refused_ = true; geom_drawn_ = false; return; }
    // The vertex stage on the submit thread. The same stream and registers as the frame drawn last and the
    // same decodes of its textures: that picture stands.
    bool same_tex = false;
    if (!gpu_stream_post(&same_tex)) { geom_refused_ = true; geom_drawn_ = false; return; }
#if DSPERATE_PI4
    if (same_tex && !tex_stale() && gx.render_identical() && geom_drawn_ && gpu_frame_ && aa_ == aa_rendered_) { prof::add(prof::C_R3D_FRAMES_KEPT, 1); tl::ev("J_kept", gpu_gen_ - gpu_gen_base_, nds_.frame_count); return; }
#else
    if (same_tex && gx.render_identical() && geom_drawn_ && gpu_frame_ && aa_ == aa_rendered_) { prof::add(prof::C_R3D_FRAMES_KEPT, 1); tl::ev("J_kept", gpu_gen_ - gpu_gen_base_, nds_.frame_count); return; }
#endif
    rendered_once_ = true; aa_rendered_ = aa_;
    {
      GpuJob* j = gpu_job_.get();
      { std::lock_guard<std::mutex> lk(j->m); j->cpu = true; j->bank = gx.stream_bank(); j->frame = nds_.frame_count; j->pending = true; ++j->posted; }
      j->cv.notify_all();
      tl::ev("J_post", gpu_gen_ + 1 - gpu_gen_base_, nds_.frame_count);
    }
    gpu_frame_ = true; ++gpu_gen_; pending_bands_ = 0; geom_drawn_ = true;
    return;
  }
  geom_drawn_ = false;
  const Polygon* const* polys = gx.render_polygons();
  list_polys_ = polys; list_count_ = gx.render_polygon_count();
  // An unchanged polygon list + registers still needs every texture it uses
  // validated (a memcmp each) in case VRAM changed underneath; the previous
  // colour buffer is kept only if nothing needed re-decoding.
  // Not with a rear-plane bitmap: its picture and depth are texture VRAM (and
  // an offset register) that nothing here watches.
  if (gx.render_identical() && rendered_once_ && aa_ == aa_rendered_ && !(rs_->dispcnt & (1u << 14))) {
    for (u32 i = 0; i < gx.render_polygon_count(); ++i) {
      const Polygon& p = *polys[i];
      const u32 fmt = (p.texparam >> 26) & 7;
      if (p.degenerate || !(rs_->dispcnt & 1) || fmt == 0) continue;
      texcache_.lookup(*vm_, fmt, (p.texparam & 0xFFFF) << 3, 8u << ((p.texparam >> 20) & 7), 8u << ((p.texparam >> 23) & 7),
                       p.texpal, (p.texparam & (1 << 29)) ? 0 : 31);
    }
#if DSPERATE_PI4
    if (texcache_.decodes_this_frame() == 0 && !(gpu_frame_ && tex_stale())) { prof::add(prof::C_R3D_FRAMES_KEPT, 1); return; }
#else
    if (texcache_.decodes_this_frame() == 0) { prof::add(prof::C_R3D_FRAMES_KEPT, 1); return; }
#endif
  }
  rendered_once_ = true;
  aa_rendered_ = aa_;
  // Emulation thread only does what it must: resolve the (non-thread-safe)
  // texture cache to plain pointers and count drawing polygons. Edge setup
  // moved off it; job 0 builds its own edges on its pool thread like workers 1..n.
  const u32 npoly = gx.render_polygon_count();
  poly_texels_.assign(npoly, nullptr);
  u32 live = 0;
  for (u32 i = 0; i < npoly; ++i) {
    const Polygon& p = *polys[i];
    if (p.degenerate) continue;
    ++live;
    Shade sh;
    // texture_fields: does the sampler need the decoded cache here (no when
    // direct VRAM pointers suffice)?
    if (texture_fields(sh, p)) {
      const TextureCache::Ref r = texcache_.lookup_ref(*vm_, sh.fmt, sh.base, static_cast<u32>(sh.width), static_cast<u32>(sh.height), sh.texpal, sh.alpha0);
      poly_texels_[i] = r.texels;
    }
  }
  texels_in_ = &poly_texels_;
  // DS_R3D_POLYLIST=FILE (debug, with DS_R3D_POLYDUMP's numbering): each rendered frame's polygons as text, a line a
  // polygon: its number, attributes, then each vertex's whole-pixel position, 28.4 position, depth, w and texcoords.
  if (static const char* const list_path = std::getenv("DS_R3D_POLYLIST"); list_path) {
    static std::FILE* const lf = std::fopen(list_path, "w");
    if (lf) {
      std::fprintf(lf, "frame %llu\n", static_cast<unsigned long long>(nds_.frame_count));
      u32 n = 0;
      for (u32 i = 0; i < npoly; ++i) {
        const Polygon& q = *polys[i];
        if (q.degenerate) continue;
        std::fprintf(lf, "%u attr %08x tex %08x %s%s", n++, q.attr, q.texparam, q.facing ? "front" : "back", q.translucent ? " translucent" : "");
        for (u32 j = 0; j < q.nverts; ++j) { const Vertex& v = gx.vertex(q.vtx[j]); std::fprintf(lf, " | %d,%d %d,%d z %d w %d st %d,%d", v.sx, v.sy, v.fx, v.fy, q.z[j], q.w[j], v.tex[0], v.tex[1]); }
        std::fputc('\n', lf);
      }
      std::fflush(lf);
    }
  }
  if (gpu_dump_path_ && nds_.frame_count >= gpu_dump_frame_) gpu_dump(gx, polys, npoly);   // the first frame rendered at or after the one asked for (identical lists are skipped above)
  lean_retired_.reset();
  if (gpu_on_ && lean_ && (lean_aa_ != aa_ || lean_edge_ != aa_edge() || lean_scale2_ != gpu_scale2_)) gpu_rebuild();
  // The texel arena filled (it is append-only: a game that rewrites its textures gets there in time) and was
  // started over: the frame is laid out again from empty, as the stream path does, and goes to the CPU only if it
  // overflows the arena alone.
  gpu_arena_reset_ = false;
  if (gpu_on_ && (gpu_submit(gx, polys, npoly) || (gpu_arena_reset_ && gpu_submit(gx, polys, npoly)))) { gpu_frame_ = true; ++gpu_gen_; pending_bands_ = 0; return; }
  gpu_frame_ = false;
  if (prof::enabled && !prep_done) { prof::add_timed(prof::R3D_PREP, prof::now_ns() - t_prep0); prep_done = true; }

  u32 nb = band_count(live);
  // Gpu lag mode: the compositor thread contends for the fourth core, so drop
  // to 2 workers if the recent raster cost (max of the last two frames, since
  // its workload alternates by phase) fits within 2 workers' budget.
  if (nb > 2 && nds_.gpu.lag_active()) {
    const u64 recent = band_sum_ns_[0] > band_sum_ns_[1] ? band_sum_ns_[0] : band_sum_ns_[1];
    if (recent < kLagBandThresholdNs) nb = 2;
  }
  // Buffer the display isn't reading; becomes the displayed one after dispatch.
  u32* const dst = out_[display_ ^ 1].data();
  // DS_DEBUG_R3D_BINS=fwd|each: with DS_HOST_CORES=1, draw inline as 8 bins in ascending order, on this
  // one instance (fwd) or a fresh one per bin (each) -- the band path's seeding and overlap, reproducibly.
  // Must equal one band. DS_DEBUG_R3D_BINS_LOG=1 prints the cuts.
  static const char* const dbg_bins = std::getenv("DS_DEBUG_R3D_BINS");
  if (nb == 0 && dbg_bins && live >= 2) {
    pending_bands_ = 0; build_edges();
    compute_bins(8, 1);
    static const bool log = std::getenv("DS_DEBUG_R3D_BINS_LOG") != nullptr;
    if (log) { std::fprintf(stderr, "[bins] frame %llu", (unsigned long long)nds_.frame_count); for (u32 b = 0; b <= 8; ++b) std::fprintf(stderr, " %d", bin_y_[b]); std::fputc('\n', stderr); }
    static std::unique_ptr<Renderer3D> fresh;
    for (u32 b = 0; b < 8; ++b) {
      if (bin_y_[b] >= bin_y_[b + 1]) continue;
      Renderer3D* r = this;
      if (dbg_bins[0] == 'e' && b > 0) {
        if (!fresh) fresh = std::make_unique<Renderer3D>(nds_);
        fresh->aa_ = aa_;
        fresh->prepare_worker(gx, list_polys_, list_count_, &poly_texels_, &rs_frame_);
        r = fresh.get();
      }
      r->render_band(bin_y_[b], bin_y_[b + 1], dst);
    }
    display_ ^= 1; return;
  }
  if (nb == 0) { pending_bands_ = 0; build_edges(); render_band(0, 192, dst); display_ ^= 1; return; }

  // Pool is never shrunk; only `nb` gets work, so the lag cut costs a
  // dispatch flag rather than creating/joining threads mid-scene.
  if (bands_.size() < nb - 1) {
    while (bands_.size() < nb - 1) bands_.push_back(std::make_unique<Renderer3D>(nds_));
  }
  for (auto& b : bands_) b->aa_ = aa_;
  // Never replaced once big enough: the compositor may still be waiting on it
  // for the previous frame's bands (sync_line). Sized for 3 by default (the
  // usual max); unused workers are never woken (Pool::dispatch).
  if (!pool_ || pool_->workers() < nb) pool_ = std::make_unique<Pool>(thread_layout_on() || nb > 3 ? nb : 3);

  last_nb_ = nb;
  nbins_ = bin_count(nb);
  compute_bins(nbins_, nb);
  const Gpu3D& gxr = gx;
  // job_fn_ is a member since the job outlives this call. Workers claim bins
  // until exhausted (not one band each), so an uneven split costs nothing.
  job_fn_ = [this, &gxr, dst](u32 w) {
    const u64 t0 = prof::now_ns();
    Renderer3D* r = this;
    if (w != 0) { r = bands_[w - 1].get(); r->prepare_worker(gxr, list_polys_, list_count_, &poly_texels_, &rs_frame_); }
    else build_edges();   // this instance's render state is already latched
    for (;;) {
      const u32 b = pool_->claim();
      if (b >= nbins_) break;
      const s32 y0 = bin_y_[b], y1 = bin_y_[b + 1];
      if (y0 < y1) r->render_band(y0, y1, dst);
      pool_->mark_done(b);
    }
    // Per worker, own slot, no synchronisation; read next frame after sync_all.
    if (w < 8) band_ns_[w] = prof::now_ns() - t0;
  };
  pending_bands_ = nbins_;
  // Set once: engine A's deferred lines (a 2D worker) read it through
  // steal_bins while this runs at line 215, and it never changes.
  if (owner_ == std::thread::id{}) owner_ = std::this_thread::get_id();
  {
    // Next generation's slot; sync_all above guarantees no thief two back is still reading it.
    DispatchCtx& c = ctx_[(gen_ + 1) & 1];
    c.gx = &gx; c.polys = list_polys_; c.npoly = list_count_; c.texels = poly_texels_; c.rs = rs_frame_;
    c.bin_y = bin_y_; c.nbins = nbins_; c.dst = dst; c.aa = aa_;
  }
  gen_ = pool_->dispatch(job_fn_, nb, nbins_);
  display_ ^= 1;
  // Emulation thread waits for the slowest band (not the sum); both recorded
  // so the gap shows what balancing the bands could recover.
  if (prof::enabled) {
    u64 mx = 0, sum = 0;
    for (u32 i = 0; i < nb && i < 8; ++i) {
      if (i < 4) prof::add(static_cast<prof::Counter>(prof::C_BAND0_NS + i), band_ns_[i]);
      if (band_ns_[i] > mx) mx = band_ns_[i];
      sum += band_ns_[i];
    }
    prof::add(prof::C_BAND_MAX_NS, mx);
    prof::add(prof::C_BAND_SUM_NS, sum);
  }
}

// How many bins to cut the frame into for `workers` threads.
// More bins than workers lets a heavy strip be absorbed by threads that
// finish early, but every boundary duplicates two scanlines (final_pass reads
// one line above/below) and re-runs seed_active. 8, or one per worker if more.
u32 Renderer3D::bin_count(u32 workers) {
  u32 n = 8;
  if (n < workers) n = workers;
  if (n > MAX_BINS) n = MAX_BINS;
  return n;
}

// Cut points for `nbins` bins. Cost model: polygons per line, +1 for the
// unavoidable clear/final pass. Shares follow deadlines, not equal work
// (raster dispatches at line 215, bin b first read at bin_y_[b] next frame),
// solved once from the equal-work split then refined. Difference array +
// prefix sum over ytop/ybot; needs no edge setup.
void Renderer3D::compute_bins(u32 nbins, u32 workers) {
  std::array<s32, 194> delta{};
  const Polygon* const* polys = list_polys_;
  for (u32 i = 0; i < list_count_; ++i) {
    const Polygon& p = *polys[i];
    if (p.degenerate) continue;
    const s32 y0 = p.ytop < 0 ? 0 : p.ytop;
    const s32 y1 = p.ybot > 191 ? 191 : p.ybot;
    if (y0 > 191 || y1 < y0) continue;
    ++delta[y0]; --delta[y1 + 1];
  }
  std::array<u32, 193> cum{};   // cum[y] = cost of lines [0, y)
  s32 active = 0;
  for (s32 y = 0; y < 192; ++y) {
    active += delta[y];
    cum[y + 1] = cum[y] + static_cast<u32>(active) + 1;
  }
  const u32 total = cum[192];
  bin_y_[0] = 0;
  bin_y_[nbins] = 192;
  auto split_with = [&](const std::array<u32, MAX_BINS + 1>& weight, u32 wsum) {
    u32 acc = 0;
    for (u32 b = 1; b < nbins; ++b) {
      acc += weight[b - 1];
      const u32 target = static_cast<u32>((static_cast<u64>(total) * acc) / wsum);
      s32 y = bin_y_[b - 1];
      while (y < 192 && cum[static_cast<u32>(y)] < target) ++y;
      bin_y_[b] = y;
    }
  };
  std::array<u32, MAX_BINS + 1> weight{};
  u32 wsum = 0;
  for (u32 b = 0; b < nbins; ++b) { weight[b] = 1; ++wsum; }
  split_with(weight, wsum);                       // equal work, to get deadlines

  // Taper, refined twice since deadlines depend on the split: head bins keep
  // the deadline ramp while they can all start at once, the tail stays flat
  // so no bin strands a worker.
  for (int pass = 0; pass < 2; ++pass) {
    wsum = 0;
    for (u32 b = 0; b < nbins; ++b) {
      const u32 w = 48 + static_cast<u32>(bin_y_[b < workers ? b : workers - 1]);
      weight[b] = w; wsum += w;
    }
    split_with(weight, wsum);
  }
}

void Renderer3D::debug_dump(FILE* f) {
  std::fprintf(f, "  raster: pending_bands %u gen %llu nbins %u display %u\n", pending_bands_, (unsigned long long)gen_, nbins_, display_);
  if (pool_) pool_->debug_dump(f);
}

Renderer3D::FrameRef Renderer3D::frame_ref(bool allow_lag) const {
  FrameRef f;
  f.gen = gen_;
  if (gpu_frame_ && lean_ && lean_->has_frame()) {
    // A GPU frame: no bands to wait for; the record (the newest the GPU has
    // finished, or, allowed, the one before) is picked at the first line
    // read.
    f.nbins = 0; f.gpu = true; f.allow_lag = allow_lag; f.out = nullptr; f.gpu_gen = gpu_gen_;
    return f;
  }
  f.nbins = pending_bands_;
  if (pending_bands_) f.bin_y = bin_y_;
  f.out = out_[display_].data();
  return f;
}

void Renderer3D::set_aa(bool on, bool edge) {
  aa_edge_ = edge;   // the GPU raster's alone: gpu_rebuild, as for aa_ below
  if (aa_ == on) return;
  aa_ = on;
  // The GPU raster's MSAA is fixed at its creation: render() swaps in a Lean for
  // the new setting at the next frame (gpu_rebuild). Not here: the display still
  // holds refs into this frame's record, and a fresh Lean has none to give.
}

// Replace the Lean whose MSAA no longer matches aa_. Runs at the top of a render,
// where the new Lean is handed a frame at once, so no ref ever meets one without
// a record. The old one is retired, not freed: the display may still be reading
// the previous frame's record from it; the next render lets it go.
void Renderer3D::gpu_rebuild() {
  sync_all(); gpu_job_wait(); lean_->wait_all();
  std::string why;
  std::unique_ptr<Raster3D> fresh = Raster3D::create(aa_, gpu_scale2_, &why, aa_edge());
  if ((!fresh || !fresh->ready()) && gpu_scale2_ > 2) { std::fprintf(stderr, "gpu3d: no raster at %.1fx (%s), drawing at 1x\n", gpu_scale2_ * 0.5, why.c_str()); gpu_scale2_ = 2; fresh = Raster3D::create(aa_, 2, &why, aa_edge()); }
  lean_retired_ = std::move(lean_);
  if (!fresh || !fresh->ready()) {
    std::fprintf(stderr, "gpu3d: rebuild for AA %s failed (%s), drawing on the CPU\n", aa_ ? "on" : "off", why.c_str());
    gpu_on_ = false;
    return;
  }
  lean_ = std::move(fresh); lean_aa_ = aa_; lean_edge_ = aa_edge(); lean_scale2_ = gpu_scale2_;
  gpu_resident_.clear(); gpu_arena_top_ = 0; gpu_gen_base_ = gpu_gen_;   // frame numbers go on: one from before the rebuild never names a frame of the new raster
}

void Renderer3D::gpu_pin(u64 a, u64 b) {
  if (!gpu_on_ || !lean_) return;
  lean_->pin(a > gpu_gen_base_ ? a - gpu_gen_base_ : 0, b > gpu_gen_base_ ? b - gpu_gen_base_ : 0);
}
u32 Renderer3D::gpu_scale2() const { return gpu_on_ && lean_ && lean_->has_layers() ? lean_->scale2() : 2; }
bool Renderer3D::gpu_layers() const { return gpu_on_ && lean_ && lean_->has_layers(); }
bool Renderer3D::gpu_layer(u64 gen, Layer3D* out) {
  if (!gpu_on_ || !lean_ || gen <= gpu_gen_base_) return false;
  if (GpuJob* j = gpu_job_.get(); j && lean_->has_layers()) {
    std::lock_guard<std::mutex> lk(j->m);
    if (j->pending) {   // which image, and whether an older frame's outlives this submit, is known when the job is done
      *out = Layer3D{};
      out->scale2 = lean_->scale2(); out->gen = gen - gpu_gen_base_; out->later = this; out->job = j->posted; out->from = lean_.get();
      return true;
    }
  }
  gpu_job_wait();
  return lean_->layer(gen - gpu_gen_base_, out);
}

const char* Renderer3D::gpu_api() const { return gpu_on_ && lean_ ? lean_->api() : ""; }
bool Renderer3D::gpu_merge_at_1x() const { return gpu_on_ && lean_ && lean_->has_layers() && lean_->merge_at_1x(); }
bool Renderer3D::geom_ready() const { return gpu_on_ && lean_ && lean_->takes_streams(); }

bool Renderer3D::set_gpu(bool on, std::string* why) {
  if (!on) { sync_all(); gpu_job_wait(); if (lean_) lean_->wait(); gpu_on_ = false; return true; }
  if (gpu_on_) return true;
  std::string reason;
  if (!lean_) {
    lean_ = Raster3D::create(aa_, gpu_scale2_, &reason, aa_edge());
    if ((!lean_ || !lean_->ready()) && gpu_scale2_ > 2) { std::fprintf(stderr, "gpu3d: no raster at %.1fx (%s), drawing at 1x\n", gpu_scale2_ * 0.5, reason.c_str()); gpu_scale2_ = 2; lean_ = Raster3D::create(aa_, 2, &reason, aa_edge()); }
    lean_aa_ = aa_; lean_edge_ = aa_edge(); lean_scale2_ = gpu_scale2_;
  }
  if (!lean_ || !lean_->ready()) { lean_.reset(); if (why) *why = reason; return false; }
  lean_->wait_all(); gpu_resident_.clear(); gpu_arena_top_ = 0;
  gpu_job_start();
  gpu_on_ = true;
  return true;
}

// The frame in the raster's layout, straight into its mapped buffers (the
// same conversion as gpu_dump, with the decoded textures kept resident in
// the arena across frames: a texture is copied when new or re-decoded).
// A refusal (arena full, list past the buffers) sends the frame to the CPU;
// the arena starts over on the next frame after a fill.
// DS_GPU_TRACE=1: per-600-frame stderr summary of the GPU path's CPU cost
// (submit build, submit call, the compositor's wait) and the lag rule's outcomes;
// DS_GPU_TRACE=N (N > 1): every N submitted frames instead.
namespace {
struct GpuTrace {
  bool on = std::getenv("DS_GPU_TRACE") && std::atoi(std::getenv("DS_GPU_TRACE")) != 0;
  u32 window = on && std::atoi(std::getenv("DS_GPU_TRACE")) > 1 ? static_cast<u32>(std::atoi(std::getenv("DS_GPU_TRACE"))) : 600u;
  double build_ms = 0, submit_ms = 0, wait_ms = 0, wait_max = 0; u32 frames = 0, waited = 0, refused = 0, draws = 0;
  void tick(Raster3D& lean) {
    if (++frames < window) return;
    const Raster3D::Stats st = lean.stats(true);
    std::fprintf(stderr, "gpu3d trace: build %.2f ms/frame, submit %.2f (slot wait %.2f, prep %.2f, record %.2f, queue %.2f), compositor wait %.2f (max %.2f), waits %u/%u, refused %u; newest %u lagged %u stalled %u nolag %u, late records %u, reused %u; gpu %.2f ms (%u timed); latency %.2f ms (%u exact); read gap %.2f ms; %.0f draws/frame; %u W-buffered\n",
                 build_ms / frames, submit_ms / frames, st.slot_wait_ms / frames, st.prep_ms / frames, st.record_ms / frames, st.queue_ms / frames, wait_ms / frames, wait_max, waited, window, refused, st.newest, st.lagged, st.stalled, st.nolag, st.rec_late, st.reused, st.timed ? st.gpu_ms / st.timed : 0.0, st.timed, st.lat_n ? st.lat_ms / st.lat_n : 0.0, st.lat_n, st.gap_n ? st.gap_ms / st.gap_n : 0.0, static_cast<double>(draws) / frames, st.wbuf);
    if (st.timed && (st.stage_ms[0] + st.stage_ms[1] + st.stage_ms[2] + st.stage_ms[3]) > 0.0)   // DS_VK_TIMING=2
      std::fprintf(stderr, "gpu3d stages (ms/frame, worst): before the pass %.2f (%.2f), main pass %.2f (%.2f), edge mark %.2f (%.2f), down+copy %.2f (%.2f)\n",
                   st.stage_ms[0] / st.timed, st.stage_max[0], st.stage_ms[1] / st.timed, st.stage_max[1], st.stage_ms[2] / st.timed, st.stage_max[2], st.stage_ms[3] / st.timed, st.stage_max[3]);
    build_ms = submit_ms = wait_ms = wait_max = 0; frames = waited = refused = draws = 0;
  }
};
GpuTrace g_gpu_trace;
inline double now_ms() { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
}

#if DSPERATE_PI4
// Above 1x, a narrow polygon that is part of a surface is no line: it shares a side with a polygon that is not
// narrow, or with a narrow one that does. As a line on whole DS pixels it left its own place undrawn, and what is
// behind the surface showed there: dots of the hair behind the head around the mouth and eyes of Style Savvy's
// characters, whose faces are full of slivers. Sides are told by their ends' 28.4 positions. One no wider than an
// eighth of a pixel (a thread) may be a line drawn along a surface's edge (The Dark Spire's walls): it is part of the
// surface only with two sides of it there, or one in the same colours at both ends. The jaws of Style Savvy's
// characters come and go as threads while they move.
struct NarrowSurface {
  std::vector<u64> tab;        // open addressing: the sides of the polygons drawn as they are; 0 is free
  std::vector<u32> cols;       // per side in tab: its ends' colours, of the last polygon with it
  std::vector<u8> state;       // per polygon: 1 narrow and undecided, 2 part of a surface, 3 a thread, undecided
  static u64 side(const Vertex& a, const Vertex& b) {
    const u32 p = (static_cast<u32>(a.fx) & 0xFFFFu) << 16 | (static_cast<u32>(a.fy) & 0xFFFFu), q = (static_cast<u32>(b.fx) & 0xFFFFu) << 16 | (static_cast<u32>(b.fy) & 0xFFFFu);
    return p == q ? 0 : p < q ? static_cast<u64>(p) << 32 | q : static_cast<u64>(q) << 32 | p;
  }
  // The colours at a side's ends, each with its end, whichever way round.
  static u32 colours(const Vertex& a, const Vertex& b) {
    const auto one = [](const Vertex& v) { u32 h = (static_cast<u32>(v.fx) & 0xFFFFu) << 16 | (static_cast<u32>(v.fy) & 0xFFFFu); for (u32 c = 0; c < 3; ++c) h = (h ^ static_cast<u32>(v.fcol[c])) * 0x01000193u; return h; };
    return one(a) + one(b);
  }
  static bool longer_than_a_pixel(const Vertex& a, const Vertex& b) { const s64 ex = a.fx - b.fx, ey = a.fy - b.fy; return ex * ex + ey * ey > 256; }
  size_t slot(u64 k) const { size_t i = static_cast<size_t>((k * 0x9E3779B97F4A7C15ull) >> 40) & (tab.size() - 1); while (tab[i] && tab[i] != k) i = (i + 1) & (tab.size() - 1); return i; }
  // Width over the line through the two vertices farthest apart, squared, times that length squared (gpu_line_quad's).
  static bool narrow(const Gpu3D& gx, const Polygon& p, bool* thread) {
    s64 far = -1, wide = 0; u32 ia = 0, ib = 0;
    for (u32 j = 0; j < p.nverts; ++j) for (u32 k = j + 1; k < p.nverts; ++k) {
      const Vertex &a = gx.vertex(p.vtx[j]), &b = gx.vertex(p.vtx[k]);
      const s64 ex = a.fx - b.fx, ey = a.fy - b.fy, d = ex * ex + ey * ey;
      if (d > far) { far = d; ia = j; ib = k; }
    }
    const Vertex &a = gx.vertex(p.vtx[ia]), &b = gx.vertex(p.vtx[ib]);
    for (u32 j = 0; j < p.nverts; ++j) {
      const Vertex& c = gx.vertex(p.vtx[j]);
      const s64 cross = static_cast<s64>(b.fx - a.fx) * (c.fy - a.fy) - static_cast<s64>(b.fy - a.fy) * (c.fx - a.fx);
      wide = std::max(wide, cross * cross);
    }
    *thread = wide <= 4 * far;
    return wide < 256 * far;
  }
  void build(const Gpu3D& gx, const Polygon* const* polys, u32 npoly) {
    state.assign(npoly, 0);
    size_t sides = 0;
    for (u32 i = 0; i < npoly; ++i) sides += polys[i]->nverts;
    size_t cap = 64;
    while (cap < sides * 2 + 2) cap *= 2;
    tab.assign(cap, 0); cols.assign(cap, 0);
    std::vector<u32>& left = left_; left.clear();
    const auto add = [&](const Polygon& p) {
      for (u32 j = 0; j < p.nverts; ++j) {
        const Vertex &a = gx.vertex(p.vtx[j]), &b = gx.vertex(p.vtx[j + 1 == p.nverts ? 0 : j + 1]);
        if (const u64 k = side(a, b)) { const size_t at = slot(k); tab[at] = k; cols[at] = colours(a, b); }
      }
    };
    for (u32 i = 0; i < npoly; ++i) {
      const Polygon& p = *polys[i];
      if (p.degenerate || p.shadow_mask || p.shadow || ((p.attr >> 16) & 0x1F) == 0) continue;
      bool thread = false;
      if (((p.texparam >> 26) & 7) == 0 && narrow(gx, p, &thread)) { state[i] = thread ? 3 : 1; left.push_back(i); }
      else add(p);
    }
    for (bool more = true; more;) {   // surfaces made of several narrow ones side by side
      more = false;
      for (u32 i : left) {
        if (state[i] == 2) continue;
        const Polygon& p = *polys[i];
        const bool thread = state[i] == 3;
        u32 shared = 0;
        for (u32 j = 0; j < p.nverts && shared < 2; ++j) {
          const Vertex &a = gx.vertex(p.vtx[j]), &b = gx.vertex(p.vtx[j + 1 == p.nverts ? 0 : j + 1]);
          const u64 k = side(a, b);
          if (!k || (thread && !longer_than_a_pixel(a, b))) continue;
          const size_t at = slot(k);
          if (tab[at] == k) shared += !thread || cols[at] == colours(a, b) ? 2 : 1;
        }
        if (shared >= 2) { state[i] = 2; add(p); more = true; }
      }
    }
  }
private:
  std::vector<u32> left_;
};

#endif
// A polygon narrower than a pixel: its vertices all on one line, or nearly. The DS's raster
// fills at least a pixel a row between a polygon's edges, so such a polygon
// is a line one pixel wide (The Dark Spire draws its wireframe dungeon with
// opaque quads squeezed flat); a GPU's triangle fill covers no pixel centre
// of it and drew nothing. It becomes the quad that covers what the DS does:
// a pixel a row along a steep line (rows top to bottom, the last one left
// out as for any polygon), a pixel a column along a shallow one. Both
// rasters draw the list, so both get it. Untextured polygons only, as
// DeSmuME's line detection (gfx3d.cpp GeneratePolygon), whose OpenGL
// renderer draws these as GL lines: a textured polygon seen edge-on is left
// to the triangle fill. False: not a line, nothing changed.
static bool gpu_line_quad(vk::GpuPoly& o, vk::GpuVert* v) {
  using vk::GpuVert;
  const u32 n = o.nverts;
  u32 ia = 0, ib = 0;
  s64 far = -1;
  for (u32 j = 0; j < n; ++j) for (u32 k = j + 1; k < n; ++k) {   // the two ends: the pair farthest apart
    const s64 ex = v[j].fx - v[k].fx, ey = v[j].fy - v[k].fy, dist = ex * ex + ey * ey;
    if (dist > far) { far = dist; ia = j; ib = k; }
  }
  // Every vertex within a pixel of the line through the ends, in the 28.4
  // positions: narrower than a pixel all along, it is on the DS a pixel a row
  // (or a column) whatever its width. The Dark Spire's two "sides" are a
  // sixteenth apart; X-Scape's lines are slivers of every width, a third of
  // them under a pixel.
  {
    const s64 ex = v[ib].fx - v[ia].fx, ey = v[ib].fy - v[ia].fy;
    for (u32 j = 0; j < n; ++j) {
      const s64 cross = ex * (v[j].fy - v[ia].fy) - ey * (v[j].fx - v[ia].fx);
      if (cross * cross >= 256 * far) return false;
    }
    if (far == 0) return false;   // a point: left as it is
  }
  const s32 dx = v[ib].sx - v[ia].sx, dy = v[ib].sy - v[ia].sy;
  const bool steep = std::abs(dy) >= std::abs(dx);
  if (steep ? v[ia].sy > v[ib].sy : v[ia].sx > v[ib].sx) std::swap(ia, ib);
  const GpuVert a = v[ia], b = v[ib];
  GpuVert q[4] = {a, a, b, b};
  if (steep) {
    const s32 y1 = b.sy > a.sy ? b.sy : a.sy + 1;   // a flat one is still a row
    q[0].sx = a.sx; q[1].sx = a.sx + 1; q[2].sx = b.sx + 1; q[3].sx = b.sx;
    q[0].sy = q[1].sy = a.sy; q[2].sy = q[3].sy = y1;
  } else {
    q[0].sy = a.sy; q[1].sy = a.sy + 1; q[2].sy = b.sy + 1; q[3].sy = b.sy;
    // Rising to the right, each row's run on the DS stops short of where the row above begins: a pixel to the left.
    const s32 lean = b.sy < a.sy ? -1 : 0;
    q[0].sx = q[1].sx = a.sx + lean; q[2].sx = q[3].sx = b.sx + 1 + lean;
    std::swap(q[1], q[3]);   // left end top, right end top, right end bottom, left end bottom: xmin from q[0]/q[3]
  }
  for (GpuVert& c : q) { c.fx = c.sx * 16; c.fy = c.sy * 16; }
  for (u32 j = 0; j < 4; ++j) v[j] = q[j];
  o.nverts = 4;
  s32 ytop = q[0].sy, ybot = q[0].sy; u32 vb = 0;
  for (u32 j = 1; j < 4; ++j) { ytop = std::min(ytop, q[j].sy); if (q[j].sy > ybot) { ybot = q[j].sy; vb = j; } }
  o.ytop = ytop; o.ybot = std::max(ytop, ybot - 1); o.vbot = (o.vbot & ~0xFFFFu) | vb;
  return true;
}

#if DSPERATE_PI4
// Textures larger than the game's (tex_upscale.h). A frame copies at most two megabytes of them into the arena: a new
// place's arrive over a few frames, the game's own standing in until then.
static constexpr u32 kTexCopyWords = 512u << 10;
bool Renderer3D::tex_stale() const {
  const u32 want = lean_ && lean_->large_textures() ? tex_level_wanted_.load(std::memory_order_relaxed) : 0;
  if (want != tex_level_drawn_.load(std::memory_order_relaxed)) return true;
  return want && tex_up_ && (tex_owed_.load(std::memory_order_relaxed) || tex_up_->made() != tex_made_seen_.load(std::memory_order_relaxed));
}
void Renderer3D::tex_begin() {
  tex_level_ = lean_->large_textures() ? tex_level_wanted_.load(std::memory_order_relaxed) : 0;
  tex_level_drawn_.store(tex_level_, std::memory_order_relaxed);
  tex_owed_.store(false, std::memory_order_relaxed);
  tex_budget_ = kTexCopyWords;
  if (!tex_level_) return;
  if (!tex_up_) { const char* e = std::getenv("DS_TEX_SYNC"); tex_up_ = std::make_unique<TexUpscaler>(e && std::atoi(e) != 0); }   // DS_TEX_SYNC=1: made and copied on the spot (comparisons)
  if (tex_up_->sync()) tex_budget_ = ~0u;
  tex_made_seen_.store(tex_up_->made(), std::memory_order_relaxed);
}
// The texture at 1 << `level` times its size, in the arena at *off; null: not yet, or not this one.
const UpTexture* Renderer3D::tex_larger(GpuResident& res, const TextureCache::Ref& r, u32 level, u32 fmt, u32 w, u32 h, const TexCell* cell, u32* arena, u32 cap, u32* off) {
  if (w * h > TexUpscaler::MAX_TEXELS || w * h != r.words) return nullptr;
  if (res.up_version != r.version) {   // new contents
    res.up_version = r.version; res.up_key = 0;
    for (GpuResident::Up& u : res.up) u = GpuResident::Up{};
    res.cells.clear();
    if (tex_churn_.size() > 4096) tex_churn_.clear();   // ids the cache has long let go
    const TexChurn& c = tex_churn_[r.id];
    if (c.made <= 24 || c.made <= 2 * c.known) res.up_key = TexUpscaler::key(r.texels, w, h) | 1;   // else one the game draws into: always new, so left as it is
  }
  if (!res.up_key) return nullptr;
  GpuResident::Up& u = cell ? res.cells[u64{cell->s} | u64{cell->t} << 12 | u64{cell->w} << 24 | u64{cell->h} << 36 | u64{level} << 48] : res.up[level - 1];
  if (!u.t && (!u.asked || u.made != tex_up_->made())) {
    bool fresh = false;
    u.made = tex_up_->made();
    const u32* from = r.texels;
    if (cell) {
      tex_cell_.resize(size_t{cell->w} * cell->h);
      for (u32 y = 0; y < cell->h; ++y) std::memcpy(&tex_cell_[size_t{y} * cell->w], r.texels + size_t{cell->t + y} * w + cell->s, cell->w * sizeof(u32));
      from = tex_cell_.data(); w = cell->w; h = cell->h;
    }
    if (!u.key) u.key = cell ? TexUpscaler::key(from, w, h) | 1 : res.up_key;
    u.t = tex_up_->get(u.key, from, w, h, level, fmt == 1 || fmt == 6, &fresh);
    if (!u.asked) { TexChurn& c = tex_churn_[r.id]; ++(fresh ? c.made : c.known); u.asked = true; }
  }
  if (!u.t) return nullptr;
  const u32 n = static_cast<u32>(u.t->texels.size());
  if (u.off == ~0u) {
    if (gpu_arena_top_ + n > cap) return nullptr;   // until the arena starts over
    u.off = gpu_arena_top_; gpu_arena_top_ += n;
  }
  if (u.done < n) {   // (written behind the arena's flushed end from the second frame on: this memory is coherent wherever the raster takes them)
    const u32 now = std::min(n - u.done, tex_budget_);
    std::memcpy(arena + u.off + u.done, u.t->texels.data() + u.done, size_t{now} * sizeof(u32));
    u.done += now; tex_budget_ -= now;
    if (u.done < n) { tex_owed_.store(true, std::memory_order_relaxed); return nullptr; }
  }
  *off = u.off;
  return u.t.get();
}
// A rectangle of the screen that shows a rectangle of the texture, not all of it: what a game draws its 2D from (the
// Castlevanias' menus and rooms, text).
bool Renderer3D::tex_cell(const vk::GpuPoly& o, const vk::GpuVert* v, TexCell* c) {
  if (o.nverts != 4 || v[1].w != v[0].w || v[2].w != v[0].w || v[3].w != v[0].w) return false;
  const auto rect = [](s32 ax, s32 ay, s32 bx, s32 by, s32 cx, s32 cy, s32 dx, s32 dy) {
    return (ay == by && bx == cx && cy == dy && dx == ax) || (ax == bx && by == cy && cx == dx && dy == ay);
  };
  if (!rect(v[0].fx, v[0].fy, v[1].fx, v[1].fy, v[2].fx, v[2].fy, v[3].fx, v[3].fy) || !rect(v[0].s, v[0].t, v[1].s, v[1].t, v[2].s, v[2].t, v[3].s, v[3].t)) return false;
  // A sixteenth of a texel either way is not another texel: a mirrored one is given from -1 to 2047, say, for 0 to 2048.
  const s32 s0 = (std::min(v[0].s, v[2].s) + 1) >> 4, s1 = (std::max(v[0].s, v[2].s) + 14) >> 4;
  const s32 t0 = (std::min(v[0].t, v[2].t) + 1) >> 4, t1 = (std::max(v[0].t, v[2].t) + 14) >> 4;
  if (s0 < 0 || t0 < 0 || s1 <= s0 || t1 <= t0 || s1 > static_cast<s32>(o.tex_w) || t1 > static_cast<s32>(o.tex_h)) return false;
  *c = TexCell{static_cast<u32>(s0), static_cast<u32>(t0), static_cast<u32>(s1 - s0), static_cast<u32>(t1 - t0)};
  return c->w != o.tex_w || c->h != o.tex_h;
}
// How much finer than the game's a texture is seen on a polygon: the level whose texels are about the raster's pixels,
// or larger. One farther off reads the game's own, which is to the finer ones what a mipmap is.
static u32 gpu_texture_level(const vk::GpuPoly& o, const vk::GpuVert* v, u32 scale2, u32 most) {
  s64 xy = 0, st = 0;
  for (u32 n = 1; n + 1 < o.nverts; ++n) {
    xy += std::abs(s64{v[n].fx - v[0].fx} * (v[n + 1].fy - v[0].fy) - s64{v[n].fy - v[0].fy} * (v[n + 1].fx - v[0].fx));
    st += std::abs(s64{v[n].s - v[0].s} * (v[n + 1].t - v[0].t) - s64{v[n].t - v[0].t} * (v[n + 1].s - v[0].s));
  }
  xy *= scale2 * scale2; st *= 4;   // texels and pixels of the raster
  return st * 4 < xy ? most : st < xy ? std::min(most, 1u) : 0;
}

#endif
bool Renderer3D::gpu_submit(const Gpu3D& gx, const Polygon* const* polys, u32 npoly) {
  using namespace ds::gpu::vk;
  const double t0 = g_gpu_trace.on ? now_ms() : 0;
  struct Done { double t0; Raster3D& lean; bool ok = false; ~Done() { if (g_gpu_trace.on) { if (!ok) ++g_gpu_trace.refused; g_gpu_trace.tick(lean); } } } done{t0, *lean_};
  if (!on_job_) gpu_job_wait();   // the previous submit is done with the staging buffers (long since: it takes ~1 ms)
  GpuPoly* const gp = lean_->poly_buffer();
  GpuVert* const gv = lean_->vert_buffer();
  u32 texcap = 0; u32* const tex = lean_->texel_buffer(&texcap);
  GpuPost* const ps = lean_->post_buffer();
  u32 np = 0, nv = 0, first_ordered = ~0u, nsprite = 0;
  u32 sc_cap = 0, nsc = 0; Raster3D::Scissor* const sc_buf = lean_->scissor_buffer(&sc_cap);
  lean_->scissor_count(0);
  const bool alpha_all_fail = rs_->alpha_ref >= 31;
#if DSPERATE_PI4
  tex_begin();
  static thread_local NarrowSurface surface;
  bool surface_built = false;
#endif
  for (u32 i = 0; i < npoly; ++i) {
    const Polygon& p = *polys[i];
    if (p.degenerate) continue;
    // A wireframe polygon (alpha 0): the DS draws its outline alone. Each edge
    // goes into the list as the one-pixel quad along it (gpu_line_quad), an
    // opaque polygon with the wireframe's attributes otherwise, so both
    // rasters draw it with what they have. (tools/homebrew/wiretest is the
    // test: no game on hand draws one.)
    const bool wire = ((p.attr >> 16) & 0x1F) == 0 && !p.shadow_mask && !p.shadow;
    for (u32 piece = 0, pieces = wire ? p.nverts : 1; piece < pieces; ++piece) {
    if (np >= DS_MAX_POLYS || nv + std::max<u32>(p.nverts, 4) > DS_MAX_VERTS) return false;
    if (first_ordered == ~0u && (alpha_all_fail || p.translucent || p.shadow_mask || p.shadow)) first_ordered = np;
    GpuPoly& o = gp[np];
    o = GpuPoly{};
    o.first_vert = nv; o.nverts = wire ? 2 : p.nverts; o.attr = wire ? p.attr | 0x001F0000u : p.attr; o.texparam = p.texparam;
    o.ytop = p.ytop; o.ybot = p.ybot; o.span_base = DS_SPAN_NONE; o.vbot = p.vbot;
    if (poly_dump()) o.vbot |= np << 16;   // the raster reorders the opaque records: the number travels with the record (lean.frag DS_POLY_DEBUG)
    o.flags = (p.translucent ? DS_PF_TRANSLUCENT : 0u) | (p.wbuffer ? DS_PF_WBUFFER : 0u) | (p.facing ? DS_PF_FRONTFACING : 0u) |
              (p.shadow_mask ? DS_PF_SHADOW_MASK : 0u) | (p.shadow ? DS_PF_SHADOW : 0u);
    s32 xmin = 0x7FFFFFFF, xmax = -0x7FFFFFFF;
    for (u32 j = 0; j < o.nverts; ++j) {
      const u32 src = wire ? (piece + j) % p.nverts : j;
      const Vertex& v = gx.vertex(p.vtx[src]);
      GpuVert& d = gv[nv + j];
      d.sx = v.sx; d.sy = v.sy; d.z = p.z[src]; d.w = p.w[src]; d.r = v.fcol[0]; d.g = v.fcol[1]; d.b = v.fcol[2]; d.s = v.tex[0]; d.t = v.tex[1]; d.fx = v.fx; d.fy = v.fy;
      d.pad_ = 0;
      xmin = std::min(xmin, d.sx); xmax = std::max(xmax, d.sx);
    }
    o.xmin = xmin; o.xmax = xmax;
#if DSPERATE_PI4
    bool as_line = wire || (!p.shadow_mask && !p.shadow && ((p.texparam >> 26) & 7) == 0);
#else
    const bool as_line = wire || (!p.shadow_mask && !p.shadow && ((p.texparam >> 26) & 7) == 0);
#endif
    s32 mid2x = 0, mid2y = 0; bool steep_edge = false;
    if (wire) { mid2x = gv[nv].sx + gv[nv + 1].sx; mid2y = gv[nv].sy + gv[nv + 1].sy; steep_edge = std::abs(gv[nv + 1].sy - gv[nv].sy) >= std::abs(gv[nv + 1].sx - gv[nv].sx); }
#if DSPERATE_PI4
    if (as_line && !wire && lean_->scale2() > 2) {   // a narrow polygon of a surface is drawn as it is
      bool thread = false;
      if (NarrowSurface::narrow(gx, p, &thread)) {
        if (!surface_built) { surface.build(gx, polys, npoly); surface_built = true; }
        as_line = surface.state[i] != 2;
      }
    }
#endif
    if (as_line && gpu_line_quad(o, gv + nv)) {
      if (wire) {
        // The outline is the polygon's own outermost pixels: its right side
        // and its bottom stop a pixel short of the edge, as its fill does.
        s64 cx = 0, cy = 0;
        for (u32 j = 0; j < p.nverts; ++j) { const Vertex& v = gx.vertex(p.vtx[j]); cx += v.sx; cy += v.sy; }
        const s32 inx = (steep_edge && static_cast<s64>(mid2x) * p.nverts > 2 * cx) ? -1 : 0;
        const s32 iny = (!steep_edge && static_cast<s64>(mid2y) * p.nverts > 2 * cy) ? -1 : 0;
        for (u32 j = 0; j < 4; ++j) { GpuVert& d = gv[nv + j]; d.sx += inx; d.sy += iny; d.fx = d.sx * 16; d.fy = d.sy * 16; }
        // ... and a top or bottom run ends a pixel short of the right corner, which the right side's own pixel is.
        if (!steep_edge && gv[nv + 1].sx - gv[nv].sx > 1) for (u32 j = 1; j <= 2; ++j) { GpuVert& d = gv[nv + j]; d.sx -= 1; d.fx = d.sx * 16; }
        o.ytop += iny; o.ybot += iny;
      }
      o.xmin = std::min(gv[nv].sx, gv[nv + 3].sx); o.xmax = std::max(gv[nv + 1].sx, gv[nv + 2].sx);
    }
    else if (wire) continue;   // an edge with both ends on one point
    nv += o.nverts;
    const u32 fmt = (p.texparam >> 26) & 7;
    if ((dispcnt_ & 1) && fmt != 0) {
      Shade sh; texture_fields(sh, p);
      TextureCache::Ref r;
      if (!on_job_) r = texcache_.lookup_ref(*vm_, sh.fmt, sh.base, static_cast<u32>(sh.width), static_cast<u32>(sh.height), sh.texpal, sh.alpha0);
      else { r = job_texcache_.lookup_ref(job_vm_, sh.fmt, sh.base, static_cast<u32>(sh.width), static_cast<u32>(sh.height), sh.texpal, sh.alpha0); r.id |= 0x80000000u; }   // from the frame's copy of VRAM; its ids apart from the other cache's
      if (!r.texels) return false;
      GpuResident& res = gpu_resident_[r.id];
      if (res.words != r.words || res.version != r.version) {
        if (gpu_arena_top_ + r.words > texcap) { if (!on_job_) gpu_job_wait(); lean_->wait_all(); gpu_arena_reset_ = gpu_arena_top_ > r.words; gpu_resident_.clear(); gpu_arena_top_ = 0; return false; }
        std::memcpy(tex + gpu_arena_top_, r.texels, static_cast<size_t>(r.words) * sizeof(u32));
        res.off = gpu_arena_top_; res.words = r.words; res.version = r.version;
        gpu_arena_top_ += r.words;
      }
      o.tex_offset = res.off; o.tex_w = static_cast<u32>(sh.width); o.tex_h = static_cast<u32>(sh.height); o.flags |= DS_PF_TEXTURED;
#if DSPERATE_PI4
      bool tex_part = false;
      if (u32 level = tex_level_ ? gpu_texture_level(o, gv + o.first_vert, lean_->scale2(), tex_level_) : 0; level) {
        u32 off = 0;
        TexCell cell;
        const bool part = tex_cell(o, gv + o.first_vert, &cell);
        const UpTexture* const up = tex_larger(res, r, level, fmt, o.tex_w, o.tex_h, part ? &cell : nullptr, tex, texcap, &off);
        if (up && part) {   // from here on the polygon's texture is the cell
          for (u32 j = 0; j < 4; ++j) { GpuVert& d = gv[o.first_vert + j]; d.s -= static_cast<s32>(cell.s * 16); d.t -= static_cast<s32>(cell.t * 16); }
          o.tex_w = cell.w; o.tex_h = cell.h; o.texparam &= ~0xF0000u;
        }
        tex_part = up && part;
        if (up) {
          o.tex_offset = off; o.flags |= level > 1 ? DS_PF_TEX4X : DS_PF_TEX2X;
          r.transparent = up->transparent; r.alpha_grid = up->alpha_grid; r.grid31 = up->grid31; r.grid_part = up->grid_part;   // where it cuts out and where it does not
        }
      }
#endif
      const bool may_alpha = (p.texparam & (1u << 29)) || fmt == 5 || fmt == 7 || fmt == 1 || fmt == 6;
#if DSPERATE_PI4
      if (may_alpha && sc_buf && !tex_part) {   // drawn over what its texture has in it alone; nothing at all: not in the list
#else
      if (may_alpha && sc_buf) {   // drawn over what its texture has in it alone; nothing at all: not in the list
#endif
        s32 rect[4];
        const u32 how = gpu_tex_clip(r, o, gv + o.first_vert, rect);
        if (!how && !poly_dump()) { nv = o.first_vert; continue; }   // (kept under DS_R3D_POLYDUMP: the index is the list's)
        if (how == 2 && nsc < sc_cap) sc_buf[nsc++] = Raster3D::Scissor{np, static_cast<u16>(rect[0]), static_cast<u16>(rect[1]), static_cast<u16>(rect[2]), static_cast<u16>(rect[3])};
      }
      if (may_alpha && gpu_alpha_tested(r, o, gv + o.first_vert)) o.flags |= DS_PF_TEX_ALPHA;
      o.flags |= gpu_alpha_passes(&r, o, gv + o.first_vert);
      o.flags |= gpu_sprite(o, gv + o.first_vert); nsprite += (o.flags & DS_PF_SPRITE) != 0;
    }
    if (!(o.flags & DS_PF_TEXTURED)) o.flags |= gpu_alpha_passes(nullptr, o, gv + o.first_vert);
    ++np;
    }
  }
  if (first_ordered == ~0u) first_ordered = np;
  if (nsprite) gpu_sprite_mesh(gp, np, gv);
  *ps = GpuPost{};
  ps->fog_color = rs_->fog_color; ps->fog_offset = rs_->fog_offset; ps->fog_shift = rs_->fog_shift;
  for (u32 i = 0; i < rs_->fog_density.size() && i < 34; ++i) ps->density[i] = rs_->fog_density[i];
  for (u32 i = 0; i < rs_->edge.size() && i < 8; ++i) ps->edge[i] = rs_->edge[i];
  for (u32 i = 0; i < rs_->toon.size() && i < 32; ++i) ps->toon[i] = rs_->toon[i];
  GpuFrame f{};
  f.npoly = np; f.scale2 = 2; f.dispcnt = poly_dump() ? dispcnt_ & ~0xA0u : dispcnt_; f.alpha_ref = rs_->alpha_ref;
  f.first_ordered = first_ordered;
  for (u32 i = 0; i < npoly; ++i) if (!polys[i]->degenerate) { if (polys[i]->wbuffer) f.flags |= DS_FF_WBUFFER; break; }
  if (lean_->msaa()) f.flags2 |= DS_FF2_MSAA;
  if (dispcnt_ & 0x10u) f.flags2 |= DS_FF2_GAME_AA;   // edge marks at half coverage, as the CPU raster's: the game's bit under video.aa (off: marks at full strength)
  {
    const u16 c = static_cast<u16>(rs_->clear_attr1);
    auto ch = [](u16 v, u32 shift) { u32 x = (shift == 0 ? (v << 1) : (v >> shift)) & 0x3E; return x ? x + 1 : x; };
    f.clear_color = ch(c, 0) | (ch(c, 4) << 8) | (ch(c, 9) << 16) | (((rs_->clear_attr1 >> 16) & 0x1F) << 24);
    f.clear_depth = ((rs_->clear_attr2 & 0x7FFF) * 0x200) + 0x1FF;
    f.clear_attr = (rs_->clear_attr1 & 0x3F000000) | (rs_->clear_attr1 & 0x8000);
  }
  if (rs_->dispcnt & (1u << 14)) return false;   // rear-plane bitmap: the CPU draws it
  // A frame the lean raster cannot take (too many polygons / vertices) is
  // refused here, synchronously, so the CPU bands draw it; the submit itself
  // goes to the GPU job thread. Its own failure (a driver error) shows as a
  // dropped frame at the next read, never as a CPU fallback.
  if (np > DS_MAX_POLYS || nv > DS_MAX_VERTS) return false;
  const double t1 = g_gpu_trace.on ? now_ms() : 0;
  lean_->scissor_count(nsc);
  if (on_job_) { done.ok = lean_->submit(np, nv, gpu_arena_top_, f); return done.ok; }   // this is the submit thread
  gpu_job_post(np, nv, gpu_arena_top_, f);
  done.ok = true;
  if (g_gpu_trace.on) { g_gpu_trace.draws += lean_->draws(); const double t2 = now_ms(); g_gpu_trace.build_ms += t1 - t0; g_gpu_trace.submit_ms += t2 - t1; }   // draws: the frame before's
  return done.ok;
}

// The copy of texture and palette VRAM the submit thread decodes from, brought up to the live views: where the
// map's generation moved, each 16 KB block compared with the copy unless it is still on the same bank bytes and
// the CPU could not have reached that bank since (VramMap::bank_writable_gen, the texture cache's rule: a game
// that remaps other banks every frame moves the generation without touching its textures), and the changed ones copied.
void Renderer3D::job_snapshot(u32* tdirty, u32* pdirty) {
  constexpr u32 TB = 0x80000, PB = 0x20000, BLK = VramView::BLOCK;
  *tdirty = *pdirty = 0;
  if (job_snap_.size() != TB + PB) { job_snap_.assign(TB + PB, 0); job_have_snap_ = false; job_vm_.over_copy(job_snap_.data(), job_snap_.data() + TB); }
  if (job_have_snap_ && vm_->generation() == job_vram_gen_) return;
  const bool had = job_have_snap_;
  u8 tmp[BLK];
  auto pass = [&](const VramView& v, u32 size, u32 base, u32& mask) {
    u8* const snap = job_snap_.data() + base;
    const u8** const from = job_blk_src_ + base / BLK;
    for (u32 b = 0; b < size / BLK; ++b) {
      const u8* src = b < v.blocks() ? v.ptr[b] : nullptr;
      if (had && src && src == from[b] && vm_->bank_writable_gen(__builtin_ctz(v.mask[b])) <= job_vram_gen_) continue;
      from[b] = src;
      if (!src) {   // several banks (OR-read) or none
        if (b < v.blocks() && v.mask[b]) for (u32 i = 0; i < BLK; ++i) tmp[i] = vm_->read8(v, b * BLK + i);
        else std::memset(tmp, 0, BLK);
        src = tmp;
      }
      if (had && std::memcmp(snap + b * BLK, src, BLK) == 0) continue;
      std::memcpy(snap + b * BLK, src, BLK);
      mask |= 1u << b;
    }
  };
  pass(vm_->texture, TB, 0, *tdirty);
  pass(vm_->texpal, PB, TB, *pdirty);
  job_have_snap_ = true; job_vram_gen_ = vm_->generation();
  if (*tdirty | *pdirty) job_vm_.copy_changed(*tdirty, *pdirty);
}

// Emulation thread: the copy of VRAM the frame's textures are decoded from, then the frame to the submit
// thread. `same_textures`: no byte of texture or palette VRAM changed since the frame before.
bool Renderer3D::gpu_stream_post(bool* same_textures) {
  gpu_job_wait();   // the previous job is done with the copy
  if (rs_->dispcnt & (1u << 14)) return false;   // rear-plane bitmap: the CPU draws it
  u32 td = 0, pd = 0;
  const bool had = job_have_snap_;
  job_snapshot(&td, &pd);
  *same_textures = had && !(td | pd);
  return true;
}

// Submit thread: the list from the stream, then filled and submitted as any list frame.
bool Renderer3D::gpu_stream_job(u32 bank, u64 frame) {
  tl::ev("J_start");
  job_texcache_.begin_frame(frame);
  // The list built ahead, if it is this bank's stream still; else here (the bank's RAM is this frame's alone: Gpu3D::StreamEmit).
  const bool pre = pre_serial_ && pre_bank_ == bank && pre_serial_ == gx_->stream_serial(bank);
  const u32 n = pre ? pre_n_ : const_cast<Gpu3D*>(gx_)->stream_list(bank, job_polys_);
  pre_serial_ = 0;
  tl::ev("J_list", n);
  on_job_ = true; gpu_arena_reset_ = false;
  bool ok = gpu_submit(*gx_, job_polys_.data(), n);
  if (!ok && gpu_arena_reset_) ok = gpu_submit(*gx_, job_polys_.data(), n);   // the arena was full and is empty now
  on_job_ = false;
  return ok;
}

const u32* Renderer3D::gpu_fine(const FrameRef& f, u32* scale2) const {
  if (!f.gpu || !f.out || !lean_) return nullptr;
  if (scale2) *scale2 = lean_->scale2();
  return lean_->fine_for(f.out);
}

// Wait only for the band that owns display line `y` of frame `f`: bands are
// independent, so the compositor can read the top while the bottom still
// draws. Reads nothing render() changes (the ref carries the cut/generation),
// so it can run on the compositor thread while emulation dispatches the next frame.
void Renderer3D::sync_line(const FrameRef& f, s32 y, int why) {
  if (f.gpu) {
    if (!f.out) {
      const u64 tl_g = f.gpu_gen > gpu_gen_base_ ? f.gpu_gen - gpu_gen_base_ : 1;
      tl::ev("N_ask", tl_g, f.allow_lag, static_cast<unsigned>(why));
      const double t0 = g_gpu_trace.on ? now_ms() : 0;
      // The frame before this one serves under the lag rule while the job
      // thread is still recording this one, with no wait on it.
      f.out = lean_ ? lean_->frame_ready(f.gpu_gen > gpu_gen_base_ ? f.gpu_gen - gpu_gen_base_ : 1, f.allow_lag) : nullptr;
      if (!f.out) { gpu_job_wait(); f.out = lean_ ? lean_->frame_ready(f.gpu_gen > gpu_gen_base_ ? f.gpu_gen - gpu_gen_base_ : 1, f.allow_lag) : nullptr; }
      if (!f.out) f.out = out_[display_].data();   // a Lean with no frame yet: a stale picture, not a null read
      tl::ev("N_got", tl_g, f.allow_lag, static_cast<unsigned>(why));
      if (g_gpu_trace.on) { const double w = now_ms() - t0; g_gpu_trace.wait_ms += w; g_gpu_trace.wait_max = std::max(g_gpu_trace.wait_max, w); if (w > 0.2) ++g_gpu_trace.waited; }
    }
    return;
  }
  if (!f.nbins || !pool_) return;
  u32 b = 0;
  while (b + 1 < f.nbins && y >= f.bin_y[b + 1]) ++b;
  if (pool_->done(f.gen, u64{1} << b)) return;   // fast path: one atomic load
  if (!steal_bins(f.gen, b)) {
    DS_PROF(R3D_WAIT);
    pool_->wait_bits(f.gen, u64{1} << b);
  }
}
// Waits for all bands: before the next frame's raster, and before anything
// that changes what workers are reading (Bus::update_vram is the only way
// texture VRAM/banking can move).
void Renderer3D::sync_all() {
  // A GPU frame's job thread may still be reading the raster bank's polygons.
  if (gpu_frame_) gpu_job_wait();
  // Unconditional, not just while bins are outstanding: a worker can still be
  // inside the job after pending_bands_ clears (marks its last bin from in
  // there). Waiting on an idle pool costs one uncontended lock.
  u64 ns = 0;
  if (pool_ && (pending_bands_ || !pool_->idle())) {
    if (pending_bands_) steal_bins(gen_, nbins_ - 1);
    { DS_PROF(R3D_WAIT); ns = pool_->wait_idle(); }
  }
  if (!pending_bands_) return;
  if (ns) prof::add(prof::C_R3D_SYNC_ALL, 1);   // bands were still running: something waited for the whole raster
  pending_bands_ = 0;
}

// Draw unclaimed bins on the calling thread until bin `upto` is done. Bins
// are handed out in ascending Y, so an unclaimed bin is never below one a
// worker still has to reach; whatever is claimed here is on the display's
// path anyway. Returns true if `upto` is done -- without having waited.
bool Renderer3D::steal_bins(u64 gen, u32 upto) {
  const u64 mask = u64{1} << upto;
  if (pool_->done(gen, mask)) return true;   // fast path: one atomic load
  if (std::this_thread::get_id() != owner_) return false;   // only the dispatching thread steals
  // A band of this thread's own for the duration; none free means two
  // thieves are already at it, and this one waits like before.
  StealBand* sb = nullptr;
  for (StealBand& c : steal_) if (!c.busy.exchange(true, std::memory_order_acq_rel)) { sb = &c; break; }
  if (!sb) return false;
  // Below the fast-path early-outs on purpose: only this loop draws anything.
  DS_PROF(R3D_STEAL);
  const DispatchCtx& cx = ctx_[gen & 1];
  bool result = false;
  for (;;) {
    if (pool_->done(gen, mask)) { result = true; break; }
    const u32 c = pool_->claim_if(gen);
    if (c >= cx.nbins) { result = pool_->done(gen, mask); break; }
    if (sb->gen != gen) {
      if (!sb->band) sb->band = std::make_unique<Renderer3D>(nds_);
      sb->band->aa_ = cx.aa;
      sb->band->prepare_worker(*cx.gx, cx.polys, cx.npoly, &cx.texels, &cx.rs);
      sb->gen = gen;
    }
    const s32 y0 = cx.bin_y[c], y1 = cx.bin_y[c + 1];
    if (y0 < y1) sb->band->render_band(y0, y1, cx.dst);
    pool_->thief_done(c);
    prof::add(prof::C_R3D_STOLEN, 1);
  }
  sb->busy.store(false, std::memory_order_release);
  return result;
}

// How many band workers the frame gets; 0 draws it inline on the emulation
// thread. Only near-empty frames stay inline: polygon *count* says nothing
// about raster cost (a skybox or a full-screen quad is a full frame of spans).
u32 Renderer3D::band_count(u32 polygons) {
  if (polygons < 2) return 0;
  // Three on three+ cores, two on two; a single core draws inline. The thread
  // layout pins one beside each 2D engine and the third on the aux core; the
  // emulation thread steals bins as it reaches them. The third matters when
  // the raster has a deadline: Guitar Hero: On Tour reads its capture of the
  // 3D layer back at every VBlank, and with CPU AA two bands missed it in 16%
  // of frames (RG DS Plus), three in 0.8%; scenes without that deadline are
  // unchanged, audio on the aux core unaffected.
  const u32 cores = host_cores();
  // DS_R3D_BANDS=n: that many (1..8), for measuring the split.
  static const u32 forced = [] { const char* e = std::getenv("DS_R3D_BANDS"); const int n = e ? std::atoi(e) : 0; return n >= 1 && n <= 8 ? static_cast<u32>(n) : 0u; }();
  if (forced) return forced;
  return cores >= 3 ? 3 : cores >= 2 ? 2 : 0;
}

// Set up a worker to render a band of the frame the coordinator has latched.
void Renderer3D::prepare_worker(const Gpu3D& gx, const Polygon* const* polys, u32 npoly, const std::vector<const u32*>* texels, const RenderState* rs) {
  gx_ = &gx;
  list_polys_ = polys; list_count_ = npoly;
  rs_ = rs;
  game_aa_ = aa_ && (rs_->dispcnt & (1u << 4));
  dispcnt_ = rs_->dispcnt & (aa_ ? ~0u : ~(1u << 4));
  expand_toon();
  vm_ = &nds_.bus.vram_map();
  texv_ = &vm_->texture;
  palv_ = &vm_->texpal;
  texels_in_ = texels;
  build_edges();
}

// Lists the live polygons, bucketed by top line. Every instance repeats this
// since edge cursors are walked per line; edges are built on first use.
void Renderer3D::build_edges() {
  const Polygon* const* polys = list_polys_;
  u32 n = 0;
  for (u32 i = 0; i < list_count_; ++i) {
    if (polys[i]->degenerate) continue;
    edges_[n].poly = polys[i];
    edge_list_[n++] = static_cast<u16>(i);
  }
  edge_built_.fill(0);
  edge_count_ = n;
  rendered_upto_ = 0;   // cursors are fresh at ytop again; nothing re-entered yet
  // Bucket the polygons by their top line (counting sort, list order kept).
  // A polygon above the screen starts at line 0; one below it is dropped.
  auto top_line = [&](const Polygon& p) { return p.ytop < 0 ? 0 : p.ytop; };
  bucket_.fill(0);
  for (u32 i = 0; i < n; ++i) { const s32 t = top_line(*edges_[i].poly); if (t < 192) ++bucket_[t + 1]; }
  for (int y = 0; y < 193; ++y) bucket_[y + 1] = static_cast<u16>(bucket_[y + 1] + bucket_[y]);
  std::array<u16, 194> fill = bucket_;
  for (u32 i = 0; i < n; ++i) { const s32 t = top_line(*edges_[i].poly); if (t < 192) order_[fill[t]++] = static_cast<u16>(i); }
}

// The active set as it stands at the *start* of line y: every polygon that
// began strictly above y and is still alive there, in list order (which the
// blending rules depend on). Polygons whose top line is y itself are merged
// in by render_line, exactly as in the sequential walk. Their edges are
// positioned directly at y, which Slope::setup supports.
void Renderer3D::seed_active(s32 y) {
  active_ = active_buf_[0].data();
  active_next_ = active_buf_[1].data();
  active_count_ = 0;
  if (y <= 0) return;
  for (u32 i = 0; i < edge_count_; ++i) {
    const Polygon& p = *edges_[i].poly;
    const s32 t = p.ytop < 0 ? 0 : p.ytop;
    if (t >= y || y >= p.ybot) continue;
    active_[active_count_++] = static_cast<u16>(i);
    Edge& e = built_edge(i);
    if (p.ytop != p.ybot) {
      // Cursors only walk down. This instance may have stepped the edge past y
      // already (the previous bin's overlap lines, across a vertex): restart it
      // from the top, or its segment starts below y and extrapolates garbage.
      if (gx_->vertex(p.vtx[e.cur_vl]).sy > y || gx_->vertex(p.vtx[e.cur_vr]).sy > y) rewind_edge(e);
      setup_left_edge(e, y); setup_right_edge(e, y);
    }
  }
}

// Rasterise output lines [y0, y1) into dst. The final pass of a line reads
// the lines either side of it, so one extra line above is rasterised (and
// the border row stands in at the top and bottom of the screen).
void Renderer3D::render_band(s32 y0, s32 y1, u32* dst) {
  out_dst_ = dst;
  const s32 first = y0 > 0 ? y0 - 1 : 0;
  const s32 last = y1 + 1 < 192 ? y1 + 1 : 192;
  // Bins overlap by the line or two final_pass needs either side of a
  // boundary, so a polygon starting in the overlap is entered twice when the
  // same instance draws both bins. seed_active only re-seeds polygons that
  // began strictly above `first`; the ones starting inside the overlap are
  // merged by render_chunk, which expects their cursors still at ytop. Put
  // them back. order_ is bucketed by ytop, so this is exactly that slice.
  if (rendered_upto_ > first) {
    const s32 hi = rendered_upto_ < last ? rendered_upto_ : last;
    for (u32 i = bucket_[first]; i < bucket_[hi]; ++i)
      if (edge_is_built(order_[i])) rewind_edge(edges_[order_[i]]);   // an unbuilt edge is built at ytop when entered
  }
  if (last > rendered_upto_) rendered_upto_ = last;
  seed_active(first);
  if (y0 == 0) { DS_PROF(R3D_CLEAR); clear_border(-1); }
  // The stage timers are accumulated in locals and flushed once per band
  // rather than scoped per line: a scope per line is two clock reads per
  // stage per line per band, which is a measurable share of what it measures.
  const bool timing = prof::enabled;
  u64 spans_ns = 0, final_ns = 0;
  auto now = [] { return prof::now_ns(); };
  u64 t = timing ? now() : 0;
  auto lap = [&](u64& into) { if (!timing) return; const u64 n = now(); into += n - t; t = n; };

  // Rasterise a chunk at a time, then run the final pass over every line the
  // chunk completed. A line's final pass reads its two neighbours, so it lags
  // the raster by one line; CHUNK is two short of RING so the two lines still
  // waiting on it are never the ones the next chunk overwrites.
  s32 rasterised = first;   // lines [first, rasterised) are drawn
  s32 done = y0;            // next line still needing its final pass
  while (done < y1) {
    if (rasterised < 192) {
      // Stop at the last line this band can use. final_pass(y1-1) reads y1, so
      // y1 + 1 is the exclusive bound; rounding up to a whole CHUNK instead
      // rasterises lines that belong to the next band, which draws them
      // again. That overlap grows with CHUNK.
      const s32 want = y1 + 1 < 192 ? y1 + 1 : 192;
      s32 end = rasterised + CHUNK < 192 ? rasterised + CHUNK : 192;
      if (end > want) end = want;
      render_chunk(rasterised, end);
      rasterised = end;
      lap(spans_ns);
    }
    s32 upto = rasterised - 1;
    if (rasterised >= 192) {
      // The border row shares a ring slot with line 192 - RING: finish every
      // line whose final pass still reads that line before overwriting it.
      const s32 pre = y1 < 192 - RING + 2 ? y1 : 192 - RING + 2;
      while (done < pre) { final_pass(done); ++done; }
      clear_border(192); upto = 192; lap(final_ns);
    }
    if (upto > y1) upto = y1;
    while (done < upto) { final_pass(done); ++done; }
    lap(final_ns);
  }
  prof::add_ns(prof::R3D_SPANS, spans_ns);
  prof::add_ns(prof::R3D_FINAL, final_ns);
}

template <class S> void Renderer3D::sync_output(S& s) {
  sync_all();
  if constexpr (S::reading) {
    if (gpu_frame_) gpu_job_wait();
    reset(); texcache_.clear(); job_have_snap_ = false;   // the banks' bytes are the state's now
    // The picture is the state's (out_ below), not the one the GPU raster of
    // the session being replaced drew last; its next frame is a new one.
    gpu_frame_ = false; geom_drawn_ = false;
  }
  if constexpr (!S::reading) { if (gpu_frame_ && lean_) { gpu_job_wait(); if (const u32* g = lean_->newest_ready(false)) std::memcpy(out_[display_].data(), g, sizeof(u32) * 256 * 192); } }
  s.begin("R3DO");
  s.fields(rendered_once_, out_[display_]);   // reset() above leaves display_ at 0 on a load
  s.end();
}
template void Renderer3D::sync_output<state::Writer>(state::Writer&);
template void Renderer3D::sync_output<state::Reader>(state::Reader&);

} // namespace ds::gpu
