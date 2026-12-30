// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
#include "core/types.h"

#include <string>
#include <vector>

namespace ds::sdl {

// Pause menu settings, as data tables: the menu knows nothing about what any
// row means. Deliberately a subset of the config file -- one-time, debug-only,
// or invisible-effect keys stay ini-only.

// An ini value and what the player reads ("mean" -> DEFAULT, "linear" -> BILINEAR).
struct Choice { const char* value; const char* label; };

enum Flag : u8 {
  FlagLive    = 0,        // takes effect as soon as it is set
  FlagDeferred = 1u << 0, // applied when the menu closes, not per-step (layout changes)
  FlagRestart = 1u << 1,  // only read at startup; the row says so
  FlagVerbatim = 1u << 2, // choice labels are names, not translated (the menu language row; its AUTO is)
};

// Why a row might be switched off; the menu asks the host rather than
// resolving these itself since some depend on live state, not just another key.
enum class Dep : u8 {
  None,
  FrameskipMode,      // emu.frameskip > 0: adaptive-or-fixed means nothing at 0
  PanelEffects,       // the tier has panel pixels at all (not the display engine)
  GridSeam,           // PanelEffects, and video.linear off, which overrides them
  Chunky,             // video.linear off (chunky survives at DS resolution)
  ChunkyCell,         // Chunky, and video.chunky not off
  Windowed,           // the tier does not own the panel outright
  OneWindow,          // not dual-window: two panels show one screen each, so there is no layout
  Pip,                // the layout is pip
#if DSPERATE_PI4
  Corner,             // pip or side: the small screen sits in a corner
#endif
  PipTouchHold,       // Pip, and the inset is not fully opaque (it is a fade timer)
  Dominant,           // the layout is dominant_v or dominant_h
  DominantThreshold,  // Dominant, and dominant_ratio is auto
  SmallScreen,        // pip or dominant (there is a smaller screen), on a tier with panel effects
  Net,                // the build has the Wi-Fi transports (DSPERATE_NET)
  NetInternet,        // net.mode is internet: the DNS choice means nothing otherwise
  // No network session is up (not just none requested): frameskip, fast
  // forward, speed and limiter are meaningless once pacing is controlled by
  // a peer or server instead of the emulator.
  NetSession,
  ShortcutsPath,      // a folder for NAND title shortcuts: paths.dsi_games, else paths.games
  Slot2Link,          // the game reads GBA games (slot2/compat.h), and paths.gba_games is set
  RumblePak,          // the Rumble Pak is in slot 2 this session
  SolarSensor,        // a Boktai cartridge is in slot 2
  DsiFirmware,        // DSi BIOS or firmware dumps are configured: the row is about the DSi
  HostBacklight,      // DSperate runs the panels' backlights (emu.host_backlight)
  Gpu3dScale,         // GPU 3D is on, on the Vulkan raster, and the windows can merge its image (the Vulkan present, no chunky cells)
#if DSPERATE_PI4
  Filter2d,           // the present that has the 2D filter (FramePresenter::filter_2d)
  Gpu3dTextures,      // as Gpu3dScale, on a raster above 1x that takes textures larger than the game's (Raster3D::large_textures)
#endif
};

struct Setting {
  const char* key;                 // "video.linear"
  // Label, choice labels, sentinel label and note are English, marked N_()
  // and translated where drawn; a choice marked NC_(key, ...) takes the key
  // as its context. Keys, values and suffixes (units) are not translated.
  const char* label;               // "BILINEAR"
  enum class Type : u8 { Bool, Pick, Int, Percent, Text } type;   // Text: `lo` is max chars kept
  const Choice* choices; u8 nchoices;
  // Int/Percent: menu bounds, not the file's -- a value outside this range is
  // shown as-is and left alone until the row is moved.
  int lo, hi, step;
  const char* sentinel_value;      // value below `lo` meaning something else, e.g. "auto"/"0"
  const char* sentinel_label;      // shown for the sentinel, e.g. "AUTO"/"UNLIMITED"
  const char* suffix;              // appended when shown, e.g. "x" on FAST FORWARD SPEED
  const char* def;                 // used when the key is absent; must match what the frontend actually runs with
  u8 flags;
  Dep depends;
  const char* note;                // one line, shown under the list
};

// What the menu needs from the frontend. Implemented in main.cpp, keeping
// menu.cpp free of the NDS/Display/config-file types.
struct SettingsHost {
  virtual ~SettingsHost() = default;
  virtual std::string get(const char* key) const = 0;   // "" if unset; caller falls back to table default
  virtual void set(const char* key, const std::string& value) = 0;
  virtual bool enabled(const Setting& s) const = 0;
  virtual const char* disabled_reason(const Setting& s) const = 0;   // "" when enabled; already translated
  // A row that is not shown at all (the Lite profile's menus, features.h): asked as a page opens. A page
  // with no row left is not listed.
  virtual bool hidden(const Setting&) const { return false; }
  // Whether a choice is offered at all, e.g. the display-engine tier can only
  // do the mean of chunky cells, so the others aren't shown rather than shown and ignored.
  virtual bool value_allowed(const Setting& s, const char* value) const = 0;
  // Apply everything deferred; called once when the menu closes, not per-step,
  // to avoid flickering the display on each intermediate value.
  virtual void commit() = 0;
  virtual bool save_per_game() const = 0;
  virtual void set_save_per_game(bool on) = 0;
  virtual bool has_game() const = 0;   // false: no per-game file to save to
#if DSPERATE_PI4
  // Whose a row's value is: every game's, or this game's own (which wins over the other). None: neither can be
  // chosen (no game, or a setting of the console's). A change is kept where the value is; set_scope moves it:
  // to Game as it stands, to All by dropping the game's own, and the value for all games is then the one in use.
  enum class Scope : u8 { None, All, Game };
  virtual Scope scope(const char* key) const { (void)key; return Scope::None; }
  virtual void set_scope(const char* key, Scope to) { (void)key; (void)to; }
#endif
  // This game's own settings (games/<code>.ini and games/<rom>.ini): whether any are saved, and deleting them.
  // A per-game value always wins over the global one; this is the way back to the global settings. What
  // can change live does so at once (the rest at the next launch); false: a file could not be removed.
  virtual bool game_settings_saved() const { return false; }
  virtual bool clear_game_settings() { return false; }
  // A card in a second slot, where the system mounts one for its games (OSperate): whether one is
  // mounted, and unmounting it so it can be pulled. Busy: something on it is open (the running game).
  enum class Eject : u8 { Done, Busy, Failed };
  virtual bool second_card() const { return false; }
  virtual Eject eject_second_card() { return Eject::Failed; }

  // The Controls page. Bindings have no range/choices; the value comes from
  // a key press rather than stepping through possibilities. `pad` picks the
  // column, defaulting to it when a controller is plugged in.
  struct Binding { std::string key, label, value; };
  virtual int binding_count(bool pad) const = 0;
  virtual Binding binding(bool pad, int i) const = 0;
  virtual bool has_pad() const = 0;
  virtual void begin_capture(bool pad) = 0;   // frontend swallows the next input rather than acting on it
  virtual void cancel_capture() = 0;
  virtual bool capturing() const = 0;
  virtual std::string take_capture() = 0;   // non-empty once something was pressed; ends the capture
  virtual void bind(const std::string& key, const std::string& value) = 0;
  virtual void reset_bindings(bool pad) = 0;
  virtual std::vector<std::string> collisions() const = 0;   // shadowing bindings, one line each

  // Where DS Options page changes are saved: [user] in the config for
  // generated firmware, or the dump's sidecar for a real one. Null if nothing to say.
  virtual const char* user_settings_note() const = 0;
};

// Layout page hotkey-cycle rows are one checkbox per Display::Mode, keyed
// "video.layout_cycle.<mode>", backed by the ini's single `video.layout_cycle`
// list. The host refuses to remove the last mode.
constexpr const char* kLayoutCyclePrefix = "video.layout_cycle.";

// The pages. Each is terminated by a row with a null key.
extern const Setting kEmuSettings[];
extern const Setting kAnalogSettings[];
extern const Setting kVideoSettings[];
extern const Setting kLayoutSettings[];
extern const Setting kUserSettings[];
int settings_count(const Setting* table);
const Setting* find_setting(const char* key);   // the row of any page that edits `key`, or null

// The MENU LANGUAGE row's choices are the languages found at startup (built
// in, plus the user's lang directory): AUTO, then each by its own name.
// Slots past the last stay empty and are never offered.
constexpr int kMaxUiLanguages = 32;
struct UiLanguage { std::string code, name; };
void set_ui_languages(const std::vector<UiLanguage>& languages);
// The pictures emu.dsi_camera_image can name: the files in paths.dsi_photos.
// The first choice, always there, is the test pattern (an empty value).
constexpr int kMaxCameraImages = 64;
void set_camera_images(const std::vector<std::string>& names);

std::string display_value(const Setting& s, const std::string& value);
// Value one step in `dir`: clamped at the ends for numbers, wraps for choices.
// Skips choices the host disallows.
std::string step_value(const Setting& s, const std::string& value, int dir, const SettingsHost& host);
std::string default_value(const Setting& s);

} // namespace ds::sdl
