// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_clock.h"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <ctime>
#ifdef __linux__
#include <fcntl.h>
#include <linux/rtc.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <unistd.h>
#endif

namespace ds::sdl {

bool shift_system_clock(s64 seconds, std::string& err) {
#ifdef __linux__
  timespec now{};
  clock_gettime(CLOCK_REALTIME, &now);
  now.tv_sec += static_cast<time_t>(seconds);
  if (clock_settime(CLOCK_REALTIME, &now) != 0) {
    err = std::string("system clock: ") + std::strerror(errno);
    return false;
  }
  const int fd = ::open("/dev/rtc0", O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    std::fprintf(stderr, "clock: no hardware RTC (%s); the time lasts until power-off\n", std::strerror(errno));
    return true;
  }
  std::tm utc{};
  gmtime_r(&now.tv_sec, &utc);
  rtc_time rt{};
  rt.tm_sec = utc.tm_sec; rt.tm_min = utc.tm_min; rt.tm_hour = utc.tm_hour;
  rt.tm_mday = utc.tm_mday; rt.tm_mon = utc.tm_mon; rt.tm_year = utc.tm_year;
  if (ioctl(fd, RTC_SET_TIME, &rt) != 0)
    std::fprintf(stderr, "clock: the hardware RTC refused the time (%s); it lasts until power-off\n", std::strerror(errno));
  ::close(fd);
  return true;
#else
  (void)seconds;
  err = "system clock: not on this platform";
  return false;
#endif
}

} // namespace ds::sdl
