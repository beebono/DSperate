// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
#include <map>
#include <string>
#include <vector>

namespace ds::sdl {

// INI-style settings ("section.key" -> value, strings typed at point of use).
// Later loads win: global file, then per-game override, then command line.
class Config {
public:
  static std::string dir();                        // config directory, created on demand
  static std::string global_path() { return dir() + "/dsperate.ini"; }
  // Per-game files, in load order (filename wins): games/<GAMECODE>.ini then
  // games/<rom basename>.ini.
  static std::string game_path_code(const char code[4]);
  static std::string game_path_rom(const std::string& rom);

  bool load(const std::string& path);              // merge a file; false if it does not exist
  void set(const std::string& key, const std::string& value) { kv_[key] = value; }
  bool has(const std::string& key) const { return kv_.count(key) != 0; }
  void unset(const std::string& key) { kv_.erase(key); }
  std::vector<std::string> keys() const;          // every key the loads and sets gave

  std::string str(const std::string& key, const std::string& def = "") const;
  int    num(const std::string& key, int def) const;
  double real(const std::string& key, double def) const;
  bool   flag(const std::string& key, bool def) const;

  // A profile's hold on the settings (features.h), for every Config of the process: a pinned key reads as its
  // pinned value whatever the files and the command line say, and a default stands in for the caller's own
  // when the key is unset.
  static void pin(const std::string& key, const std::string& value);
  static void set_default(const std::string& key, const std::string& value);
  static bool pinned(const std::string& key);

  // Rewrites one `key = value` in `path`, adding the section/file if needed.
  static bool store(const std::string& path, const std::string& key, const std::string& value);
#if DSPERATE_PI4
  // Takes `key` out of `path`; the file goes too when it holds no other. True where it was not there.
  static bool erase(const std::string& path, const std::string& key);
#endif
  static void write_default(const std::string& path, bool force = false);

private:
  // The value a read of `key` goes by: the pin, else the file's, else the profile's default; null: the caller's.
  const std::string* find(const std::string& key) const;
  std::map<std::string, std::string> kv_;
};

} // namespace ds::sdl
