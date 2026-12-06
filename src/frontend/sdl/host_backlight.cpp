// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_backlight.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>

namespace ds::sdl {

namespace host_backlight {

int raw_for_level(int level, int max) {
  if (max <= 0) return 0;
  level = level < 1 ? 1 : level > 5 ? 5 : level;
  const double f = 0.3 + 0.7 * (level - 1) / 4.0;
  const int raw = static_cast<int>(std::lround(std::pow(f, 2.2) * max));
  return raw < 1 ? 1 : raw > max ? max : raw;
}

long long controller_address(const std::string& panel_path) {
  const std::string parent = std::filesystem::path(panel_path).parent_path().filename().string();
  const size_t at = parent.find('@');
  if (at == std::string::npos || at + 1 >= parent.size()) return -1;
  char* end = nullptr;
  const long long a = std::strtoll(parent.c_str() + at + 1, &end, 16);
  return end && *end == 0 ? a : -1;
}

} // namespace host_backlight

namespace {

namespace fs = std::filesystem;

std::string read_line(const std::string& path) {
  std::ifstream f(path);
  std::string s;
  std::getline(f, s);
  return s;
}

bool write_value(const std::string& path, int v) {
  std::ofstream f(path);
  f << v;
  f.flush();
  return static_cast<bool>(f);
}

// A device-tree phandle property (4 bytes, big-endian), or 0.
unsigned phandle_at(const std::string& path) {
  std::ifstream f(path, std::ios::binary);
  unsigned char b[4];
  if (!f.read(reinterpret_cast<char*>(b), 4)) return 0;
  return static_cast<unsigned>(b[0]) << 24 | b[1] << 16 | b[2] << 8 | b[3];
}

// Each panel's backlight phandle -> its display controller's address, from nodes
// two levels down (controller/panel) that name a backlight.
std::map<unsigned, long long> panel_controllers() {
  std::map<unsigned, long long> out;
  std::error_code ec;
  const fs::path base = "/proc/device-tree";
  for (const auto& ctl : fs::directory_iterator(base, ec)) {
    if (!ctl.is_directory(ec)) continue;
    for (const auto& node : fs::directory_iterator(ctl.path(), ec)) {
      if (!node.is_directory(ec) || !fs::exists(node.path() / "backlight", ec)) continue;
      if (const unsigned ph = phandle_at((node.path() / "backlight").string()))
        out[ph] = host_backlight::controller_address(node.path().string());
    }
  }
  return out;
}

} // namespace

bool HostBacklight::open() {
  lights_.clear();
  std::error_code ec;
  const std::map<unsigned, long long> controllers = panel_controllers();
  std::vector<std::pair<std::pair<long long, std::string>, Light>> found;
  for (const auto& e : fs::directory_iterator("/sys/class/backlight", ec)) {
    Light l;
    l.dir = e.path().string() + "/";
    l.max = std::atoi(read_line(l.dir + "max_brightness").c_str());
    const std::string cur = read_line(l.dir + "brightness");
    if (l.max <= 0 || cur.empty()) continue;
    l.found = std::atoi(cur.c_str());
    if (!write_value(l.dir + "brightness", l.found)) continue;   // not ours to write
    const auto c = controllers.find(phandle_at(l.dir + "device/of_node/phandle"));
    const long long order = c != controllers.end() && c->second >= 0 ? c->second : 0x7FFFFFFFFFFFLL;
    found.push_back({{order, e.path().filename().string()}, l});
  }
  std::sort(found.begin(), found.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
  for (auto& f : found) {
    std::fprintf(stderr, "backlight: %s (max %d, at %d)\n", f.first.second.c_str(), f.second.max, f.second.found);
    lights_.push_back(f.second);
  }
  return !lights_.empty();
}

void HostBacklight::close() {
  for (int i = 0; i < count(); ++i) {
    set_power(i, true);
    if (restore_level) write_value(lights_[i].dir + "brightness", lights_[i].found);
  }
  lights_.clear();
}

void HostBacklight::set_level(int level) {
  for (const Light& l : lights_) write_value(l.dir + "brightness", host_backlight::raw_for_level(level, l.max));
}

void HostBacklight::set_power(int index, bool on) {
  if (index < 0 || index >= count() || lights_[index].on == on) return;
  lights_[index].on = on;
  write_value(lights_[index].dir + "bl_power", on ? 0 : 4);   // FB_BLANK_UNBLANK / FB_BLANK_POWERDOWN
}

} // namespace ds::sdl
