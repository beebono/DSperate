// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#include "host_leds.h"

#include <cstdio>
#include <cstring>
#include <fstream>
#ifdef __linux__
#include <dirent.h>
#include <unistd.h>
#endif

namespace ds::sdl {

namespace host_leds {
HostLeds::State state_for(bool low, bool asleep) {
  if (!low) return HostLeds::State::Green;
  return asleep ? HostLeds::State::RedSteady : HostLeds::State::RedBlink;
}
} // namespace host_leds

namespace {
const char* kDir = "/sys/class/leds/";

bool put(const std::string& path, const std::string& v) {
  std::ofstream f(path);
  return static_cast<bool>(f << v) && static_cast<bool>(f.flush());
}

int max_of(const std::string& led) {
  std::ifstream f(kDir + led + "/max_brightness");
  int m = 1;
  return (f >> m) && m > 0 ? m : 1;
}
} // namespace

bool HostLeds::open() {
#ifdef __linux__
  DIR* d = opendir(kDir);
  if (!d) return false;
  while (dirent* e = readdir(d)) {
    const std::string n = e->d_name;
    // "colour:function" (the kernel's LED naming): the green power LED, and a red one beside it.
    if (n.rfind("green:", 0) == 0 && n.find(":power") != std::string::npos) green_ = n;
    else if (n.rfind("red:", 0) == 0 && red_.empty()) red_ = n;
  }
  closedir(d);
  if (green_.empty() || red_.empty() || access((kDir + green_ + "/brightness").c_str(), W_OK) != 0 ||
      access((kDir + red_ + "/brightness").c_str(), W_OK) != 0) {
    green_.clear(); red_.clear();
    return false;
  }
  green_max_ = max_of(green_);
  red_max_ = max_of(red_);
  std::fprintf(stderr, "power led: %s, %s\n", green_.c_str(), red_.c_str());
  known_ = false;
  return true;
#else
  return false;
#endif
}

void HostLeds::apply(State s) {
  const bool green = s == State::Green;
  put(kDir + green_ + "/trigger", "none");
  put(kDir + green_ + "/brightness", std::to_string(green ? green_max_ : 0));
  if (s == State::RedBlink) {
    put(kDir + red_ + "/trigger", "timer");   // the kernel blinks it: delay_on/delay_off appear with the trigger
    put(kDir + red_ + "/delay_on", "500");
    put(kDir + red_ + "/delay_off", "500");
  } else {
    put(kDir + red_ + "/trigger", "none");
    put(kDir + red_ + "/brightness", std::to_string(green ? 0 : red_max_));
  }
}

void HostLeds::set_low(bool low) {
  if (green_.empty() || (known_ && low == low_)) return;
  low_ = low; known_ = true;
  apply(host_leds::state_for(low, false));
}

void HostLeds::before_sleep() {
  if (!green_.empty() && known_ && low_) apply(host_leds::state_for(true, true));
}

void HostLeds::after_sleep() {
  if (!green_.empty() && known_ && low_) apply(host_leds::state_for(true, false));
}

void HostLeds::close() {
  if (green_.empty()) return;
  apply(State::Green);
  green_.clear(); red_.clear();
}

} // namespace ds::sdl
