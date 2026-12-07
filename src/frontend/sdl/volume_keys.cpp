// SPDX-License-Identifier: GPL-3.0-or-later
#include "volume_keys.h"

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#ifdef __linux__
#include <dirent.h>
#include <fcntl.h>
#include <linux/input.h>
#include <sys/ioctl.h>
#include <unistd.h>
#endif

namespace ds::sdl {

u32 console_gain_q16(int level) {
  if (level <= 0) return 0;
  if (level >= 31) return 65536;
  return static_cast<u32>(std::lround(65536.0 * std::pow(10.0, (level - 31) * 1.25 / 20.0)));
}

int VolumeKeysState::event(bool up, bool pressed, u64 now_ms) {
  const int dir = up ? 1 : -1;
  if (pressed) {
    held = dir;
    next_at = now_ms + kDelayMs;
    return dir;
  }
  if (held == dir) held = 0;
  return 0;
}

int VolumeKeysState::tick(u64 now_ms) {
  if (!held || now_ms < next_at) return 0;
  next_at += kRepeatMs;
  if (next_at <= now_ms) next_at = now_ms + kRepeatMs;   // a stall (a long frame) is one step, not a burst
  return held;
}

#ifdef __linux__
namespace {
bool has_bit(const unsigned long* bits, int bit) {
  return (bits[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long)))) & 1;
}
} // namespace
#endif

bool VolumeKeys::open() {
#ifdef __linux__
  DIR* d = opendir("/dev/input");
  if (!d) return false;
  while (dirent* e = readdir(d)) {
    if (std::strncmp(e->d_name, "event", 5) != 0) continue;
    const std::string path = std::string("/dev/input/") + e->d_name;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    unsigned long keys[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
    // Both volume keys, and not a keyboard (KEY_A) or a pad (BTN_GAMEPAD, the south face button: headers before Linux 4.x have no BTN_SOUTH): those have their own uses for them.
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0 && has_bit(keys, KEY_VOLUMEUP) && has_bit(keys, KEY_VOLUMEDOWN) &&
        !has_bit(keys, KEY_A) && !has_bit(keys, BTN_GAMEPAD)) {
      char name[64] = "?";
      ioctl(fd, EVIOCGNAME(sizeof name), name);
      fd_ = fd;
      std::fprintf(stderr, "volume keys: %s (%s)\n", path.c_str(), name);
      break;
    }
    ::close(fd);
  }
  closedir(d);
#endif
  return fd_ >= 0;
}

void VolumeKeys::close() {
#ifdef __linux__
  if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
#endif
}

int VolumeKeys::poll(u64 now_ms) {
  int steps = 0;
#ifdef __linux__
  if (fd_ < 0) return 0;
  input_event ev;
  while (read(fd_, &ev, sizeof ev) == static_cast<ssize_t>(sizeof ev))
    if (ev.type == EV_KEY && (ev.code == KEY_VOLUMEUP || ev.code == KEY_VOLUMEDOWN) && ev.value != 2)   // 2: autorepeat
      steps += st_.event(ev.code == KEY_VOLUMEUP, ev.value == 1, now_ms);
  steps += st_.tick(now_ms);
#else
  (void)now_ms;
#endif
  return steps;
}

} // namespace ds::sdl
