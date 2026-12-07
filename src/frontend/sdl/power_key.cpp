// SPDX-License-Identifier: GPL-3.0-or-later
#include "power_key.h"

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

PowerPress PowerKeyState::event(bool pressed, u64 now_ms) {
  if (ignoring) {
    // Still settling from a wake: wait for the key to be up and the settle time to pass.
    down = pressed;
    if (!pressed && now_ms >= ignore_until) ignoring = false;
    return PowerPress::None;
  }
  if (pressed) {
    if (!down) { down = true; down_at = now_ms; long_sent = false; }
    return PowerPress::None;
  }
  if (!down) return PowerPress::None;
  down = false;
  return long_sent ? PowerPress::None : PowerPress::Short;
}

PowerPress PowerKeyState::tick(u64 now_ms) {
  if (ignoring) {
    if (!down && now_ms >= ignore_until) ignoring = false;
    return PowerPress::None;
  }
  if (down && !long_sent && now_ms - down_at >= kLongMs) { long_sent = true; return PowerPress::Long; }
  return PowerPress::None;
}

#ifdef __linux__
namespace {
bool has_bit(const unsigned long* bits, int bit) {
  return (bits[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long)))) & 1;
}
} // namespace
#endif

bool PowerKey::open() {
#ifdef __linux__
  DIR* d = opendir("/dev/input");
  if (!d) return false;
  while (dirent* e = readdir(d)) {
    if (std::strncmp(e->d_name, "event", 5) != 0) continue;
    const std::string path = std::string("/dev/input/") + e->d_name;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    unsigned long keys[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
    // KEY_POWER, and not a keyboard (KEY_A) or a pad (BTN_GAMEPAD, the south face button: headers before Linux 4.x have no BTN_SOUTH): those have their own uses for it.
    if (ioctl(fd, EVIOCGBIT(EV_KEY, sizeof keys), keys) >= 0 && has_bit(keys, KEY_POWER) && !has_bit(keys, KEY_A) &&
        !has_bit(keys, BTN_GAMEPAD)) {
      char name[64] = "?";
      ioctl(fd, EVIOCGNAME(sizeof name), name);
      fd_ = fd;
      std::fprintf(stderr, "power key: %s (%s)\n", path.c_str(), name);
      break;
    }
    ::close(fd);
  }
  closedir(d);
#endif
  return fd_ >= 0;
}

void PowerKey::close() {
#ifdef __linux__
  if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
#endif
}

PowerPress PowerKey::poll(u64 now_ms) {
  PowerPress out = PowerPress::None;
#ifdef __linux__
  if (fd_ < 0) return out;
  input_event ev;
  while (read(fd_, &ev, sizeof ev) == static_cast<ssize_t>(sizeof ev))
    if (ev.type == EV_KEY && ev.code == KEY_POWER && ev.value != 2) {   // 2: autorepeat
      const PowerPress p = st_.event(ev.value == 1, now_ms);
      if (p != PowerPress::None) out = p;
    }
  if (out == PowerPress::None) out = st_.tick(now_ms);
#else
  (void)now_ms;
#endif
  return out;
}

void PowerKey::ignore_until_release(u64 now_ms) {
#ifdef __linux__
  // The key as it is now (it may still be held from the press that woke us), then the settle.
  if (fd_ >= 0) {
    input_event ev;
    while (read(fd_, &ev, sizeof ev) == static_cast<ssize_t>(sizeof ev)) {}
    unsigned long keys[(KEY_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
    st_.down = ioctl(fd_, EVIOCGKEY(sizeof keys), keys) >= 0 && has_bit(keys, KEY_POWER);
  }
#endif
  st_.ignore_until_release(now_ms);
}

} // namespace ds::sdl
