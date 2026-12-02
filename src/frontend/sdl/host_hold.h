// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// GpuJobWorkers, from melonds-nano's frontend (GammaOS, GPLv3,
// https://github.com/TheGammaSqueeze/melonds-nano, frontend/main.cpp), puts the
// kernel's high-priority unbound kworkers (nice -20, kworker/uN:M; the Mali kbase
// job-done work runs there) at the lowest SCHED_FIFO level while a game runs.
// Woken by the GPU interrupt on a core that one of our SCHED_RR threads holds, a
// normal kworker waits for the next balance tick with the GPU idle; at FIFO 1 it
// still never takes a core from us. Kworkers come and go, so a helper at the
// normal policy looks again every few seconds, and stop() puts back the ones it
// changed.
//
// RG DS Plus, 2026-12-01: at 4x (GPU-bound) GS:DD's GPU time per frame went from
// 21.7 to 20.0 ms; at 2x + MSAA 0.2-0.5 ms less GPU time and no change in late
// frames. Off unless DS_GPU_KWORKERS asks for it, until the larger GPU changes
// show whether it is still needed. (Nano's other hold, /dev/cpu_dma_latency to
// keep the cores out of cpu-sleep, measured nothing here at either scale.)
#pragma once

#if defined(__linux__)
#include <dirent.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace ds::sdl {

class GpuJobWorkers {
public:
  ~GpuJobWorkers() { stop(); }

  // Raises the pool now and keeps looking for new kworkers until stop(); returns how many now.
  int start(int prio) {
#if defined(__linux__)
    if (prio <= 0 || helper_.joinable()) return 0;
    prio_ = prio;
    const int n = raise();
    helper_ = std::thread([this] {
      pthread_setname_np(pthread_self(), "gpu-kworkers");
      sched_param sp{};
      sched_setscheduler(0, SCHED_OTHER, &sp);   // not the real-time policy it was started under
      setpriority(PRIO_PROCESS, 0, 10);
      std::unique_lock<std::mutex> lk(m_);
      while (!quit_) {
        if (cv_.wait_for(lk, std::chrono::seconds(5), [this] { return quit_; })) break;
        lk.unlock();
        raise();
        lk.lock();
      }
    });
    return n;
#else
    (void)prio;
    return 0;
#endif
  }

  void stop() {
    if (helper_.joinable()) {
      { std::lock_guard<std::mutex> lk(m_); quit_ = true; }
      cv_.notify_all();
      helper_.join();
    }
    restore();
  }

private:
#if defined(__linux__)
  // the pool's kworkers still at the normal policy, raised; returns how many
  int raise() {
    DIR* d = opendir("/proc");
    if (!d) return 0;
    std::lock_guard<std::mutex> lk(list_m_);
    int n = 0;
    while (dirent* e = readdir(d)) {
      const int pid = std::atoi(e->d_name);
      if (pid <= 0) continue;
      char path[64], name[48] = {};
      std::snprintf(path, sizeof path, "/proc/%d/comm", pid);
      std::FILE* f = std::fopen(path, "r");
      if (!f) continue;
      if (!std::fgets(name, sizeof name, f)) name[0] = 0;
      std::fclose(f);
      if (std::strncmp(name, "kworker/u", 9) != 0) continue;
      errno = 0;
      if (getpriority(PRIO_PROCESS, static_cast<id_t>(pid)) != -20 || errno != 0) continue;
      if (sched_getscheduler(pid) != SCHED_OTHER) continue;
      sched_param sp{};
      sp.sched_priority = prio_;
      if (sched_setscheduler(pid, SCHED_FIFO, &sp) != 0) continue;
      raised_.push_back(pid);
      ++n;
    }
    closedir(d);
    return n;
  }
  // back to the normal policy for each one raised that is still at our level
  void restore() {
    std::lock_guard<std::mutex> lk(list_m_);
    for (const int pid : raised_) {
      sched_param cur{};
      if (sched_getscheduler(pid) != SCHED_FIFO || sched_getparam(pid, &cur) != 0 || cur.sched_priority != prio_) continue;
      sched_param sp{};
      sched_setscheduler(pid, SCHED_OTHER, &sp);
    }
    raised_.clear();
  }
#else
  void restore() {}
#endif

  int prio_ = 0;
  std::vector<int> raised_;
  std::mutex list_m_;
  std::thread helper_;
  std::mutex m_;
  std::condition_variable cv_;
  bool quit_ = false;
};

} // namespace ds::sdl
