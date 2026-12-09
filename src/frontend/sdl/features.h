// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
#include "frontend/sdl/input.h"

#include <cstring>

// Which of the frontend's extras this run offers. The Lite profile (ui.profile = lite, --lite) is the console and
// little else: no save states, cheats, screenshots, fast forward, frameskip, speed or limiter choices, autosave,
// fast boot, panel effects, picture-in-picture or dominant layouts, hardware-audio filter, analog cheats,
// RetroAchievements, hotkeys or choice of save-file type; what is left of the menus is the rows that still mean something. Wi-Fi stays.
// One place says so: every feature below is a question the frontend asks before it offers or runs the thing,
// and the settings a profile takes away are pinned in the config (apply(), features.cpp) so nothing reads them on.
//
// Built with DSPERATE_LITE the profile is fixed and the answers are constants: the code behind a feature that is
// off is unreachable and the linker drops it.
namespace ds::sdl { class Config; struct Setting; }

namespace ds::sdl::feat {

#if DSPERATE_LITE
#define DS_FEAT constexpr
constexpr bool lite() { return true; }
inline void set_lite(bool) {}
#else
#define DS_FEAT inline
namespace detail { inline bool g_lite = false; }
inline bool lite() { return detail::g_lite; }
inline void set_lite(bool on) { detail::g_lite = on; }
#endif
// Lite's pause menu (ui.pause_menu, true by default): false, and there is no menu at all; the console's own
// buttons are all there is. Read by apply().
namespace detail { inline bool g_pause_menu = true; }
inline bool pause_menu() { return !lite() || detail::g_pause_menu; }

DS_FEAT bool save_states()   { return !lite(); }   // slots, the auto slot, autosave and autoload
DS_FEAT bool cheats()        { return !lite(); }   // the Action Replay database, and the analog-control codes with it
DS_FEAT bool screenshots()   { return !lite(); }
DS_FEAT bool fast_forward()  { return !lite(); }   // and the speed, limiter and frameskip choices, and fast boot
DS_FEAT bool panel_effects() { return !lite(); }   // grid, seams, chunky, bilinear, colour profiles, integer scale
DS_FEAT bool wide_layouts()  { return !lite(); }   // picture-in-picture and the dominant layouts
DS_FEAT bool gpu3d_scale()   { return !lite(); }   // the GPU raster above 1x
DS_FEAT bool audio_filter()  { return !lite(); }
DS_FEAT bool cheevos()       { return !lite(); }
DS_FEAT bool fps_counter()   { return !lite(); }

// A hotkey action this run answers. Lite keeps the pause menu's alone: volume, lid and microphone are the
// handheld's own controls there, not bindings.
inline bool action(Action a) { return !lite() ? true : a == Action::Pause && pause_menu(); }

// The profile from the global settings (ui.profile, ui.pause_menu) and `force` (--lite): sets lite(), pins the
// settings Lite takes away to their plain values and gives it its own defaults (Config::pin, Config::set_default).
// Once, before anything else reads the config.
void apply(const Config& global, bool force);
// A settings-menu row that Lite has no use for (by its key).
bool hidden(const Setting& s);

} // namespace ds::sdl::feat
