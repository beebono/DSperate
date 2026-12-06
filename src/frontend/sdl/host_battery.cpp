// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_battery.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#ifdef __linux__
#include <dirent.h>
#endif

namespace ds::sdl {

namespace {
constexpr const char* kRoot = "/sys/class/power_supply/";

std::string read_line(const std::string& path) {
  std::string out;
  if (std::FILE* f = std::fopen(path.c_str(), "r")) {
    char buf[64];
    if (std::fgets(buf, sizeof buf, f)) out = buf;
    std::fclose(f);
  }
  while (!out.empty() && (out.back() == '\n' || out.back() == '\r' || out.back() == ' ')) out.pop_back();
  return out;
}
} // namespace

namespace host_battery {
bool is_system_battery(const std::string& type, const std::string& scope) {
  return type == "Battery" && scope != "Device";
}
bool is_charger(const std::string& type) {
  return type == "Mains" || type == "USB" || type.rfind("USB_", 0) == 0 || type == "Wireless";
}
bool charging(const std::string& status, bool charger_online, bool have_charger) {
  if (have_charger) return charger_online;
  // No charger node: the battery's status is all there is. Full only happens on the charger.
  return status == "Charging" || status == "Full";
}
} // namespace host_battery

bool HostBattery::open() {
  battery_.clear();
  chargers_.clear();
  if (const char* e = std::getenv("DS_BATTERY"); e && *e) {
    fake_pct_ = std::atoi(e);
    fake_charging_ = std::strchr(e, 'c') != nullptr;
    battery_ = "DS_BATTERY";
    return true;
  }
#ifdef __linux__
  DIR* d = opendir(kRoot);
  if (!d) return false;
  while (dirent* e = readdir(d)) {
    if (e->d_name[0] == '.') continue;
    const std::string dir = std::string(kRoot) + e->d_name + "/";
    const std::string type = read_line(dir + "type");
    if (battery_.empty() && host_battery::is_system_battery(type, read_line(dir + "scope")) && !read_line(dir + "capacity").empty())
      battery_ = dir;
    else if (host_battery::is_charger(type) && read_line(dir + "scope") != "Device")
      chargers_ += dir + ":";
  }
  closedir(d);
#endif
  return !battery_.empty();
}

bool HostBattery::read(int& percent, bool& charging) const {
  if (battery_.empty()) return false;
  if (fake_pct_ >= 0) { percent = fake_pct_; charging = fake_charging_; return true; }
  const std::string cap = read_line(battery_ + "capacity");
  if (cap.empty()) return false;
  percent = std::atoi(cap.c_str());
  bool online = false;
  for (size_t at = 0; at < chargers_.size();) {
    const size_t end = chargers_.find(':', at);
    if (read_line(chargers_.substr(at, end - at) + "online") == "1") online = true;
    at = end + 1;
  }
  charging = host_battery::charging(read_line(battery_ + "status"), online, !chargers_.empty());
  return true;
}

} // namespace ds::sdl
