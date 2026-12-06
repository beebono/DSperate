// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once

#include <string>

namespace ds::sdl {

// The host's own battery and charger, from /sys/class/power_supply: the
// system battery (type Battery, not a "Device"-scope one such as a paired
// controller's) and any mains/USB supply that is online. DS_BATTERY=PCT[,c]
// stands in for it (c: on the charger), for hosts without one.
class HostBattery {
public:
  // False when the host has no system battery (a desktop): the guest keeps
  // its full battery on the charger.
  bool open();
  // Percent 0-100 and whether a charger is in; false if it cannot be read.
  bool read(int& percent, bool& charging) const;
  const std::string& name() const { return battery_; }

private:
  std::string battery_;    // /sys/class/power_supply/<name>, empty if none
  std::string chargers_;   // ':'-separated supply directories whose `online` says plugged in
  int fake_pct_ = -1;
  bool fake_charging_ = false;
};

// Pure halves, for tests: a supply's uevent-style fields.
namespace host_battery {
bool is_system_battery(const std::string& type, const std::string& scope);
bool is_charger(const std::string& type);
// `status` is the battery's own (Charging, Discharging, Full, Not charging);
// a charger node that is online wins either way.
bool charging(const std::string& status, bool charger_online, bool have_charger);
}

} // namespace ds::sdl
