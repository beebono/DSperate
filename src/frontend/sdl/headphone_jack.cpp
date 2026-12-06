// SPDX-License-Identifier: GPL-3.0-or-later
#include "headphone_jack.h"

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

void HeadphoneJackState::event(bool in, u64 now_ms) {
  if (in == raw) return;
  raw = in;
  changed_at = now_ms;
}

bool HeadphoneJackState::tick(u64 now_ms) {
  if (raw == settled || now_ms < changed_at + kSettleMs) return false;
  settled = raw;
  return true;
}

#ifdef __linux__
namespace {
bool has_bit(const unsigned long* bits, int bit) {
  return (bits[bit / (8 * sizeof(long))] >> (bit % (8 * sizeof(long)))) & 1;
}
} // namespace
#endif

bool HeadphoneJack::open() {
#ifdef __linux__
  DIR* d = opendir("/dev/input");
  if (!d) return false;
  while (dirent* e = readdir(d)) {
    if (std::strncmp(e->d_name, "event", 5) != 0) continue;
    const std::string path = std::string("/dev/input/") + e->d_name;
    const int fd = ::open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) continue;
    unsigned long sw[(SW_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
    char phys[64] = "";
    ioctl(fd, EVIOCGPHYS(sizeof phys), phys);
    // A sound card's jack (ASoC names its input's phys "ALSA"), not a controller's.
    if (ioctl(fd, EVIOCGBIT(EV_SW, sizeof sw), sw) >= 0 && has_bit(sw, SW_HEADPHONE_INSERT) &&
        std::strcmp(phys, "ALSA") == 0) {
      unsigned long state[(SW_MAX + 8 * sizeof(long)) / (8 * sizeof(long))] = {};
      ioctl(fd, EVIOCGSW(sizeof state), state);
      st_.reset(has_bit(state, SW_HEADPHONE_INSERT));
      char name[64] = "?";
      ioctl(fd, EVIOCGNAME(sizeof name), name);
      fd_ = fd;
      std::fprintf(stderr, "headphone jack: %s (%s), %s\n", path.c_str(), name, st_.settled ? "plugged" : "empty");
      break;
    }
    ::close(fd);
  }
  closedir(d);
#endif
  return fd_ >= 0;
}

void HeadphoneJack::close() {
#ifdef __linux__
  if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
#endif
}

bool HeadphoneJack::poll(u64 now_ms) {
#ifdef __linux__
  if (fd_ < 0) return false;
  input_event ev;
  while (read(fd_, &ev, sizeof ev) == static_cast<ssize_t>(sizeof ev))
    if (ev.type == EV_SW && ev.code == SW_HEADPHONE_INSERT) st_.event(ev.value != 0, now_ms);
#endif
  return st_.tick(now_ms);
}

} // namespace ds::sdl
