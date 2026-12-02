// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// ROM read-ahead from the last runs' record, after melonds-nano's card read
// record (GammaOS, GPLv3, https://github.com/TheGammaSqueeze/melonds-nano,
// patches/0006-cartridge.patch). A mapped ROM pages in from storage the first
// time the game reads each part of it; on the RG DS Plus's SD card a scene
// change of Golden Sun: Dark Dawn paged in some 200 faults inside one burst of
// 16 late frames (51 ms worst). Preloading the whole ROM avoids it at the cost
// of the whole image in the page cache (256 MB on a 1 GB console). Instead the
// pieces the game read in earlier runs (RomSource::read_record, kept per game
// in paths.cache) are read into the page cache at launch, off the emulation
// thread, at a low CPU priority and the idle I/O class, so the game's own
// reads go first; its later faults on them are minor.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "core/cart/rom_source.h"

namespace ds::sdl {

class RomReadAhead {
public:
  ~RomReadAhead() { stop(); }

  // the record kept in `file` ("" when none)
  static std::string load(const std::string& file) {
    std::string s;
    if (std::FILE* f = std::fopen(file.c_str(), "rb")) {
      char buf[4096];
      size_t n;
      while ((n = std::fread(buf, 1, sizeof buf, f)) > 0 && s.size() < (1u << 20)) s.append(buf, n);
      std::fclose(f);
    }
    return s;
  }
  // this run's reads merged into the record at `file` (at most `cap` bytes of ROM in it)
  static void save(const cart::RomSource& src, const std::string& file, u64 cap) {
    if (file.empty() || src.file_path().empty()) return;
    const std::string prev = load(file);
    const std::string rec = src.read_record(prev, cap);
    if (rec.empty() || rec == prev) return;
    const std::string tmp = file + ".tmp";
    std::FILE* f = std::fopen(tmp.c_str(), "wb");
    if (!f) return;
    const bool ok = std::fwrite(rec.data(), 1, rec.size(), f) == rec.size();
    if (std::fclose(f) == 0 && ok) std::rename(tmp.c_str(), file.c_str());
    else std::remove(tmp.c_str());
  }

  // Reads the record's ranges of `src`'s file into the page cache on a thread of its own.
  void start(const cart::RomSource& src, const std::string& record, u64 cap) {
#if defined(__linux__)
    stop();
    std::vector<std::pair<u64, u64>> ranges = cart::RomSource::record_ranges(record, src.size());
    if (ranges.empty() || src.file_path().empty()) return;
    const int fd = open(src.file_path().c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    quit_ = false;
    thread_ = std::thread([this, fd, ranges = std::move(ranges), base = src.file_offset(), cap] {
      pthread_setname_np(pthread_self(), "rom-ahead");
      sched_param sp{};
      sched_setscheduler(0, SCHED_OTHER, &sp);   // not the real-time policy it may have been started under
      setpriority(PRIO_PROCESS, 0, 10);
#if defined(SYS_ioprio_set)
      syscall(SYS_ioprio_set, 1 /* IOPRIO_WHO_PROCESS */, 0, 3 << 13 /* IOPRIO_CLASS_IDLE */);
#endif
      const auto t0 = std::chrono::steady_clock::now();
      constexpr u64 kStep = 1u << 20;
      u64 bytes = 0;
      for (const auto& r : ranges) {
        for (u64 pos = r.first; pos < r.second && bytes < cap; pos += kStep) {
          if (quit_.load(std::memory_order_relaxed)) { close(fd); return; }
          const u64 n = std::min<u64>(kStep, r.second - pos);
          if (readahead(fd, static_cast<off64_t>(base + pos), static_cast<size_t>(n)) != 0) break;
          bytes += n;
        }
      }
      close(fd);
      std::fprintf(stderr, "rom: %llu KB of the last runs' reads read ahead in %.0f ms\n", static_cast<unsigned long long>(bytes >> 10),
                   std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
    });
#else
    (void)src; (void)record; (void)cap;
#endif
  }

  void stop() {
    quit_ = true;
    if (thread_.joinable()) thread_.join();
  }

private:
  std::thread thread_;
  std::atomic<bool> quit_{false};
};

} // namespace ds::sdl
