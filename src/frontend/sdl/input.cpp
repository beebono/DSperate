// SPDX-License-Identifier: GPL-3.0-or-later
#include "input.h"
#include "config.h"
#include "features.h"
#include "display.h"
#include "pad_faces.h"
#include "core/nds.h"
#include "frontend/i18n/i18n.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstring>
#include <cmath>
#include <string>

namespace ds::sdl {

using B = io::Io::Button;

namespace {

const char* const kButtonNames[B::BTN_COUNT] = {"a", "b", "select", "start", "right", "left", "up", "down", "r", "l", "x", "y"};
// Keyboard defaults follow the usual emulator layout (arrows + ZX/AS).
const char* const kKeyDefaults[B::BTN_COUNT] = {"x", "z", "Right Shift", "Return", "Right", "Left", "Up", "Down", "w", "q", "s", "a"};
// SDL's controller buttons are named by position, so the DS's B (bottom) is
// SDL's A and the DS's A (right) is SDL's B.
const char* const kPadDefaults[B::BTN_COUNT] = {"b", "a", "back", "start", "dpright", "dpleft", "dpup", "dpdown", "rightshoulder", "leftshoulder", "y", "x"};

const char* const kActionNames[static_cast<int>(Action::Count)] = {
  "quit", "pause", "fast_forward", "fast_forward_toggle", "save_state", "load_state", "slot_next", "slot_prev",
  "volume_up", "volume_down", "mute", "layout_next", "layout_prev", "screen_swap", "pip_corner_next", "fullscreen", "screenshot", "lid", "mic", "fps"};
const char* const kKeyHotDefaults[static_cast<int>(Action::Count)] = {
  "Escape", "p", "Tab", "none", "F5", "F7", "F3", "F2", "=", "-", "0", "F4", "F10", "F6", "F8", "f", "F9", "l", "m", "none"};
const char* const kPadHotDefaults[static_cast<int>(Action::Count)] = {
  "mod+start+back", "mod+start", "mod++righttrigger", "none", "mod+rightshoulder", "mod+leftshoulder", "mod+dpright", "mod+dpleft",
  "none", "none", "none", "mod+back", "mod+x", "mod+y", "none", "none", "none", "none", "leftstick", "none"};

// Controls that are neither a DS button nor a hotkey: hotkey modifier and
// the pad-driven pen. Kept as one copy readable from both configure() and
// the Controls page.
const char* const kModDefaultKey = "none";       // hotkeys.modifier
const char* const kModDefaultPad = "guide";      // padhotkeys.modifier: the pad's mode/home button
const char* const kStylusButtonDefault = "rightstick";
const char* const kStylusAxisDefault = "right";
const char* const kStylusHoldDefault = "none";
const char* const kStickFaceDefault = "none";
const char* const kStickDpadDefault = "left";
// The Guitar Grip's frets, top to bottom: the shoulders and triggers on a pad.
const char* const kFretNames[4] = {"grip_green", "grip_red", "grip_yellow", "grip_blue"};
const char* const kFretKeyDefaults[4] = {"1", "2", "3", "4"};
const char* const kFretPadDefaults[4] = {"leftshoulder", "+lefttrigger", "+righttrigger", "rightshoulder"};
// Strum: the d-pad's vertical pair, as a guitar controller's strum bar.
const char* const kStrumKeyDefault = "Space";
const char* const kStrumPadDefaults[2] = {"dpdown", "dpup"};

// Held actions: an edge on both press and release.
bool is_hold(Action a) { return a == Action::FastForward || a == Action::Mic; }

// Spelling in the config file and label the menu shows, one table for both.
// SDL names face buttons by Xbox letters, meaningless on these pads, so the
// menu draws the position pip and compass name instead; `sdl` is always
// written back.
struct PadName {
  const char* sdl;      // canonical, as SDL spells it (what we store)
  const char* label;    // what the menu draws
  const char* alias1;   // extra spellings accepted from the config file
  const char* alias2;
};
const PadName kPadNames[] = {
  {"a",             "\x01 SOUTH", "south", nullptr},
  {"b",             "\x02 EAST",  "east",  nullptr},
  {"x",             "\x03 WEST",  "west",  nullptr},
  {"y",             "\x04 NORTH", "north", nullptr},
  {"back",          "SELECT",     "select", nullptr},
  {"guide",         "FUNC BTN",   "func",  "funcbtn"},
  {"start",         "START",      nullptr, nullptr},
  {"leftshoulder",  "L1",         "l1",    nullptr},
  {"rightshoulder", "R1",         "r1",    nullptr},
  {"+lefttrigger",  "L2",         "l2",    nullptr},
  {"+righttrigger", "R2",         "r2",    nullptr},
  {"leftstick",     "L3",         "l3",    nullptr},
  {"rightstick",    "R3",         "r3",    nullptr},
  {"dpup",          "UP",         nullptr, nullptr},
  {"dpdown",        "DOWN",       nullptr, nullptr},
  {"dpleft",        "LEFT",       nullptr, nullptr},
  {"dpright",       "RIGHT",      nullptr, nullptr},
};

// One token of a binding (no "mod+", no chord); axis sign is part of the
// name ("+lefttrigger" is L2, "-lefttrigger" is not a thing any pad has).
std::string canon_pad_token(const std::string& s) {
  for (const PadName& p : kPadNames) {
    if (s == p.sdl) return s;
    if ((p.alias1 && s == p.alias1) || (p.alias2 && s == p.alias2)) return p.sdl;
  }
  return s;   // not an alias: hand it to SDL unchanged, errors and all
}

const char* pad_token_label(const std::string& s) {
  for (const PadName& p : kPadNames)
    if (s == p.sdl) return p.label;
  return nullptr;
}

} // namespace

const char* action_name(Action a) { return kActionNames[static_cast<int>(a)]; }

// What the Controls page calls each hotkey, in English (translated where drawn).
const char* const kActionLabels[static_cast<int>(Action::Count)] = {
  N_("QUIT"), N_("PAUSE"), N_("FAST FORWARD"),
  N_("FF TOGGLE"),   // "FAST FORWARD TOGGLE" doesn't fit the row at the menu's size
  N_("SAVE STATE"), N_("LOAD STATE"), N_("SLOT NEXT"), N_("SLOT PREV"),
  N_("VOLUME UP"), N_("VOLUME DOWN"), N_("MUTE"), N_("LAYOUT NEXT"), N_("LAYOUT PREV"), N_("SCREEN SWAP"),
  N_("PIP CORNER NEXT"), N_("FULLSCREEN"), N_("SCREENSHOT"), N_("LID"), N_("MIC"), N_("FPS")};
const char* action_label(Action a) { return kActionLabels[static_cast<int>(a)]; }

Input::Bind Input::parse_key(const std::string& s0) {
  Bind b;
  if (s0 == "mod") { b.kind = Bind::ModAlone; return b; }
  std::string s = s0;
  if (s.compare(0, 4, "mod+") == 0) { b.mod = true; s = s.substr(4); }
  if (s.empty() || s == "none") return b;
  const SDL_Keycode k = SDL_GetKeyFromName(s.c_str());
  if (k == SDLK_UNKNOWN) { std::fprintf(stderr, "config: unknown key \"%s\"\n", s0.c_str()); return b; }
  b.kind = Bind::Key; b.code = k;
  return b;
}

Input::Bind Input::parse_pad(const std::string& s0) {
  Bind b;
  if (s0 == "mod") { b.kind = Bind::ModAlone; return b; }
  std::string s = s0;
  if (s.compare(0, 4, "mod+") == 0) { b.mod = true; s = s.substr(4); }
  if (s.empty() || s == "none" || s == "null") return b;
  // Chord: "start+select" is start with select held.
  if (const size_t plus = s.find('+', 1); plus != std::string::npos && s[0] != '+' && s[0] != '-') {
    const SDL_GameControllerButton w = SDL_GameControllerGetButtonFromString(canon_pad_token(s.substr(plus + 1)).c_str());
    if (w == SDL_CONTROLLER_BUTTON_INVALID) { std::fprintf(stderr, "config: unknown controller button in \"%s\"\n", s0.c_str()); return b; }
    b.with = w;
    s = s.substr(0, plus);
  }
  // After the split, so an alias expanding to an axis ("l2" -> "+lefttrigger")
  // still meets the sign test below.
  s = canon_pad_token(s);
  if (s[0] == '+' || s[0] == '-') {
    const SDL_GameControllerAxis a = SDL_GameControllerGetAxisFromString(s.c_str() + 1);
    if (a == SDL_CONTROLLER_AXIS_INVALID) { std::fprintf(stderr, "config: unknown axis \"%s\"\n", s0.c_str()); return b; }
    b.kind = Bind::PadAxis; b.code = a; b.neg = s[0] == '-';
    return b;
  }
  const SDL_GameControllerButton bt = SDL_GameControllerGetButtonFromString(s.c_str());
  if (bt == SDL_CONTROLLER_BUTTON_INVALID) { std::fprintf(stderr, "config: unknown controller button \"%s\"\n", s0.c_str()); return b; }
  b.kind = Bind::PadButton; b.code = bt;
  return b;
}

std::string Input::axis_remap_key(int i) {
  return std::string("pad.axis_") + SDL_GameControllerGetStringForAxis(static_cast<SDL_GameControllerAxis>(i));
}
std::string Input::axis_remap_default(int i) {
  return SDL_GameControllerGetStringForAxis(static_cast<SDL_GameControllerAxis>(i));
}

Input::AnalogMode Input::analog_mode_of(const std::string& s) {
  return s == "auto" ? AnalogMode::Auto : s == "left" ? AnalogMode::Left : s == "right" ? AnalogMode::Right
       : s == "dual" ? AnalogMode::Dual : AnalogMode::Off;
}

bool Input::analog_wanted(const Config& cfg) { return analog_mode_of(cfg.str("pad.analog", "auto")) != AnalogMode::Off; }

// A pad with no right stick (or none open yet) still has a left one.
Input::AnalogMode Input::analog_mode() const {
  if (analog_mode_ != AnalogMode::Auto) return analog_mode_;
  return pad_ && !SDL_GameControllerHasAxis(pad_, SDL_CONTROLLER_AXIS_RIGHTX) ? AnalogMode::Left : AnalogMode::Dual;
}

bool Input::analog_claims(StylusAxis s) const {
  if (s != StylusAxis::None && s == motion_stick_) return true;
  if (!analog_patch_ || s == StylusAxis::None) return false;
  const AnalogMode m = analog_mode();
  if (m == AnalogMode::Dual) return true;
  return s == (m == AnalogMode::Left ? StylusAxis::Left : m == AnalogMode::Right ? StylusAxis::Right : StylusAxis::None);
}

void Input::set_motion_stick(const std::string& which) {
  const StylusAxis s = which == "left" ? StylusAxis::Left : which == "right" ? StylusAxis::Right : StylusAxis::None;
  if (s == motion_stick_) return;
  motion_stick_ = s;
  // As set_analog_patch: directions the claimed stick was holding would otherwise stay held.
  if (analog_claims(stick_dpad_)) { stick_ = 0; stick_prev_ = 0; dstick_x_ = dstick_y_ = 0; }
  if (analog_claims(stick_face_)) face_stick_ = 0;
}

void Input::set_analog_patch(bool on) {
  if (on == analog_patch_) return;
  analog_patch_ = on;
  // Directions the claimed sticks were holding would otherwise stay held:
  // SDL reports only changes. Released sticks come back on their next event.
  if (analog_claims(stick_dpad_)) { stick_ = 0; stick_prev_ = 0; dstick_x_ = dstick_y_ = 0; }
  if (analog_claims(stick_face_)) face_stick_ = 0;
}

void Input::configure(const Config& cfg) {
  for (int i = 0; i < SDL_CONTROLLER_AXIS_MAX; ++i) {
    const std::string v0 = cfg.str(axis_remap_key(i), axis_remap_default(i));
    std::string v = v0;
    axis_inv_[i] = false; axis_src_[i] = i;
    if (v == "none") { axis_src_[i] = -1; continue; }
    if (!v.empty() && (v[0] == '+' || v[0] == '-')) { axis_inv_[i] = v[0] == '-'; v = v.substr(1); }
    const SDL_GameControllerAxis a = SDL_GameControllerGetAxisFromString(v.c_str());
    if (a == SDL_CONTROLLER_AXIS_INVALID) {
      std::fprintf(stderr, "config: %s = \"%s\" is not [-]<axis> or none; keeping %s\n", axis_remap_key(i).c_str(), v0.c_str(), axis_remap_default(i).c_str());
      axis_inv_[i] = false;
      continue;
    }
    axis_src_[i] = a;
  }
  for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i) {
    key_map_[i] = parse_key(cfg.str(std::string("keys.") + kButtonNames[i], kKeyDefaults[i]));
    pad_map_[i] = parse_pad(cfg.str(std::string("pad.") + kButtonNames[i], kPadDefaults[i]));
  }
  for (int i = 0; i < static_cast<int>(Action::Count); ++i) {
    if (!feat::action(static_cast<Action>(i))) {   // not this profile's (features.h): unbound, whatever the file says
      key_hot_[i][0] = key_hot_[i][1] = parse_key("none"); pad_hot_[i][0] = pad_hot_[i][1] = parse_pad("none");
      continue;
    }
    key_hot_[i][0] = parse_key(cfg.str(std::string("hotkeys.") + kActionNames[i], kKeyHotDefaults[i]));
    pad_hot_[i][0] = parse_pad(cfg.str(std::string("padhotkeys.") + kActionNames[i], kPadHotDefaults[i]));
    // Second binding, if set; no default.
    key_hot_[i][1] = parse_key(cfg.str(std::string("hotkeys.") + kActionNames[i] + ".alt", "none"));
    pad_hot_[i][1] = parse_pad(cfg.str(std::string("padhotkeys.") + kActionNames[i] + ".alt", "none"));
  }
  key_mod_ = parse_key(cfg.str("hotkeys.modifier", kModDefaultKey));
  pad_mod_ = parse_pad(cfg.str("padhotkeys.modifier", kModDefaultPad));   // BTN_MODE
  stylus_button_[0] = parse_pad(cfg.str("pad.stylus_button", kStylusButtonDefault));
  stylus_button_[1] = parse_pad(cfg.str("pad.stylus_button.alt", "none"));
  stylus_speed_ = cfg.real("pad.stylus_speed", 4.0);
  stylus_size_ = cfg.num("pad.stylus_size", 2);
  stylus_hide_ = cfg.num("pad.stylus_hide", 90);
  // Which DS button the pad modifier doubles as, delivered as a tap on release alone.
  pad_mod_button_ = -1;
  if (pad_mod_.kind == Bind::PadButton)
    for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i)
      if (pad_map_[i].kind == Bind::PadButton && pad_map_[i].code == pad_mod_.code) pad_mod_button_ = i;
  // "mod" alone: hotkeys only, one-shot actions only, one per device.
  for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i) {
    for (Bind* b : {&key_map_[i], &pad_map_[i]})
      if (b->kind == Bind::ModAlone) {
        std::fprintf(stderr, "config: %s = mod: only a hotkey can be the modifier alone\n", kButtonNames[i]);
        *b = Bind{};
      }
  }
  key_mod_alone_ = pad_mod_alone_ = -1;
  for (int a = 0; a < static_cast<int>(Action::Count); ++a)
    for (int sl = 0; sl < HOT_SLOTS; ++sl)
      for (const bool pad : {false, true}) {
        Bind& b = pad ? pad_hot_[a][sl] : key_hot_[a][sl];
        if (b.kind != Bind::ModAlone) continue;
        const char* sec = pad ? "padhotkeys" : "hotkeys";
        int& slot = pad ? pad_mod_alone_ : key_mod_alone_;
        if (is_hold(static_cast<Action>(a))) {
          std::fprintf(stderr, "config: %s.%s%s = mod: a held action can't fire on release\n", sec, kActionNames[a], hot_suffix(sl));
          b = Bind{};
        } else if (slot >= 0) {
          std::fprintf(stderr, "config: %s.%s%s = mod: already %s.%s; only that one will fire\n", sec, kActionNames[a], hot_suffix(sl), sec, kActionNames[slot]);
          b = Bind{};
        } else slot = a;
      }
  if (key_mod_alone_ >= 0 && key_mod_.kind == Bind::None)
    std::fprintf(stderr, "config: hotkeys.%s = mod, but hotkeys.modifier is none\n", kActionNames[key_mod_alone_]);
  if (pad_mod_alone_ >= 0 && pad_mod_.kind == Bind::None)
    std::fprintf(stderr, "config: padhotkeys.%s = mod, but padhotkeys.modifier is none\n", kActionNames[pad_mod_alone_]);
  if (pad_mod_alone_ >= 0 && pad_mod_button_ >= 0)
    std::fprintf(stderr, "config: padhotkeys.%s = mod takes the modifier's lone press from pad.%s\n", kActionNames[pad_mod_alone_], kButtonNames[pad_mod_button_]);
  {
    // stylus_axis: right (default) | left | none; stylus_stick = false is old spelling of none.
    const std::string ax = cfg.str("pad.stylus_axis", stylus_axis_default(cfg));
    if (ax == "right") stylus_axis_ = StylusAxis::Right;
    else if (ax == "left") stylus_axis_ = StylusAxis::Left;
    else if (ax == "none") stylus_axis_ = StylusAxis::None;
    else { std::fprintf(stderr, "config: stylus_axis \"%s\" is not right | left | none\n", ax.c_str()); stylus_axis_ = StylusAxis::Right; }
  }
  // stylus_hold; pad.stylus_dpad is its old name, from when it only took the d-pad.
  stylus_chord_ = parse_pad(cfg.str("pad.stylus_hold", cfg.str("pad.stylus_dpad", kStylusHoldDefault)));
  for (int i = 0; i < FRETS; ++i) {
    key_fret_[i] = parse_key(cfg.str(std::string("keys.") + kFretNames[i], kFretKeyDefaults[i]));
    pad_fret_[i] = parse_pad(cfg.str(std::string("pad.") + kFretNames[i], kFretPadDefaults[i]));
  }
  key_strum_ = parse_key(cfg.str("keys.strum", kStrumKeyDefault));
  for (int sl = 0; sl < HOT_SLOTS; ++sl) pad_strum_[sl] = parse_pad(cfg.str(std::string("pad.strum") + hot_suffix(sl), kStrumPadDefaults[sl]));
  {
    // stick_dpad: left (default)|right|none, also works d-pad. stick_face:
    // none (default)|left|right, directions X(up)/B(down)/Y(left)/A(right).
    const std::string sd = cfg.str("pad.stick_dpad", kStickDpadDefault), sf = cfg.str("pad.stick_face", kStickFaceDefault);
    if (!parse_stick(sd, stick_dpad_)) { std::fprintf(stderr, "config: stick_dpad \"%s\" is not none | left | right\n", sd.c_str()); stick_dpad_ = StylusAxis::Left; }
    if (!parse_stick(sf, stick_face_)) { std::fprintf(stderr, "config: stick_face \"%s\" is not none | left | right\n", sf.c_str()); stick_face_ = StylusAxis::None; }
    if (stick_dpad_ != StylusAxis::None && stick_dpad_ == stylus_axis_)
      std::fprintf(stderr, "config: pad.stick_dpad and pad.stylus_axis are both the %s stick; the pen keeps it\n", sd.c_str());
    if (stick_face_ != StylusAxis::None && stick_face_ == stylus_axis_)
      std::fprintf(stderr, "config: pad.stick_face and pad.stylus_axis are both the %s stick; the pen keeps it\n", sf.c_str());
    if (stick_face_ != StylusAxis::None && stick_face_ == stick_dpad_ && stick_face_ != stylus_axis_)
      std::fprintf(stderr, "config: pad.stick_dpad and pad.stick_face are both the %s stick; it will work both the d-pad and X/B/Y/A\n", sf.c_str());
  }
  deadzone_ = cfg.num("pad.stick_deadzone", 12000);
  {
    // analog: auto (default) | off | left | right | dual -- sticks for a CPAD
    // patch. A stick it shares with the pen or stick_dpad/stick_face is the
    // patch's while one runs (set_analog_patch), so no warning is needed.
    const std::string an = cfg.str("pad.analog", "auto");
    analog_mode_ = analog_mode_of(an);
    if (analog_mode_ == AnalogMode::Off && an != "off")
      std::fprintf(stderr, "config: pad.analog \"%s\" is not auto | off | left | right | dual\n", an.c_str());
    const std::string layout = cfg.str("pad.analog_layout", "auto");
    if (layout != "auto" && layout != "packed" && layout != "extended")
      std::fprintf(stderr, "config: pad.analog_layout \"%s\" is not auto | packed | extended\n", layout.c_str());
  }
  analog_deadzone_ = cfg.num("pad.analog_deadzone", 6000);
  if (analog_deadzone_ < 0) analog_deadzone_ = 0;
  if (analog_deadzone_ > 30000) analog_deadzone_ = 30000;
  analog_invert_y_ = cfg.flag("pad.analog_invert_y", false);
  analog_sens_left_ = std::clamp(cfg.num("pad.analog_sensitivity_left", 100), 10, 300);
  analog_sens_right_ = std::clamp(cfg.num("pad.analog_sensitivity_right", 100), 10, 300);
  {
    const std::string ff = cfg.str("pad.face_fix", "auto");
    if (ff != "auto" && ff != "off") std::fprintf(stderr, "config: pad.face_fix \"%s\" is not auto | off\n", ff.c_str());
    // Only a change of the key re-checks: configure() reruns on every binding
    // edit, and opening/unplugging a pad checks for itself.
    const bool was = face_fix_;
    face_fix_ = ff != "off";
    if (face_fix_ != was) detect_faces();
  }
  stick_ = stick_prev_ = face_stick_ = 0;   // a held stick re-asserts on its next motion
  dstick_x_ = dstick_y_ = 0;
  stylus_x_ = stylus_y_ = 0;
  warn_collisions();
}

// A physical control feeds one binding per edge: the first match in
// pad_down()'s / key_down()'s order wins and the rest never fire. Say so at
// launch rather than letting the player discover a dead button.
void Input::warn_collisions() const {
  auto same = [](const Bind& x, const Bind& y) {
    return x.kind != Bind::None && x.kind == y.kind && x.code == y.code && (x.kind != Bind::PadAxis || x.neg == y.neg);
  };
  auto exact = [&](const Bind& x, const Bind& y) { return same(x, y) && x.mod == y.mod && x.with == y.with; };
  auto pad_name = [](const Bind& b) {
    std::string s = b.mod ? "mod+" : "";
    if (b.kind == Bind::PadAxis) s += (b.neg ? "-" : "+") + std::string(SDL_GameControllerGetStringForAxis(static_cast<SDL_GameControllerAxis>(b.code)));
    else s += SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(b.code));
    if (b.with >= 0) s += std::string("+") + SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(b.with));
    return s;
  };
  auto key_name = [](const Bind& b) { return std::string(b.mod ? "mod+" : "") + SDL_GetKeyName(b.code); };
  const int nb = static_cast<int>(B::BTN_COUNT), na = static_cast<int>(Action::Count);

  // Keyboard.
  for (int i = 0; i < nb; ++i) {
    for (int j = 0; j < i; ++j)
      if (exact(key_map_[i], key_map_[j]))
        std::fprintf(stderr, "config: keys.%s = %s is already keys.%s; only %s will fire\n", kButtonNames[i], key_name(key_map_[i]).c_str(), kButtonNames[j], kButtonNames[j]);
    for (int a = 0; a < na; ++a)
      for (int sl = 0; sl < HOT_SLOTS; ++sl)
        if (same(key_hot_[a][sl], key_map_[i]) && !key_hot_[a][sl].mod)
          std::fprintf(stderr, "config: hotkeys.%s%s = %s shadows keys.%s; the game will never see it\n", kActionNames[a], hot_suffix(sl), key_name(key_hot_[a][sl]).c_str(), kButtonNames[i]);
    if (same(key_mod_, key_map_[i]))
      std::fprintf(stderr, "config: hotkeys.modifier = %s shadows keys.%s\n", key_name(key_mod_).c_str(), kButtonNames[i]);
  }
  // Every binding against every earlier one; key_down()'s match order is
  // action then slot.
  for (int a = 0; a < na * HOT_SLOTS; ++a)
    for (int b = 0; b < a; ++b)
      if (exact(key_hot_[a / HOT_SLOTS][a % HOT_SLOTS], key_hot_[b / HOT_SLOTS][b % HOT_SLOTS]))
        std::fprintf(stderr, "config: hotkeys.%s%s = %s is already hotkeys.%s%s; only %s will fire\n",
                     kActionNames[a / HOT_SLOTS], hot_suffix(a % HOT_SLOTS), key_name(key_hot_[a / HOT_SLOTS][a % HOT_SLOTS]).c_str(),
                     kActionNames[b / HOT_SLOTS], hot_suffix(b % HOT_SLOTS), kActionNames[b / HOT_SLOTS]);

  // The modifier doubling as a DS button (lone release = tap) is by design,
  // not a collision.
  for (int i = 0; i < nb; ++i) {
    for (int j = 0; j < i; ++j)
      if (exact(pad_map_[i], pad_map_[j]))
        std::fprintf(stderr, "config: pad.%s = %s is already pad.%s; only %s will fire\n", kButtonNames[i], pad_name(pad_map_[i]).c_str(), kButtonNames[j], kButtonNames[j]);
    for (int a = 0; a < na; ++a)
      for (int sl = 0; sl < HOT_SLOTS; ++sl)
        if (same(pad_hot_[a][sl], pad_map_[i]) && !pad_hot_[a][sl].mod && pad_hot_[a][sl].with < 0)
          std::fprintf(stderr, "config: padhotkeys.%s%s = %s shadows pad.%s; the game will never see it\n", kActionNames[a], hot_suffix(sl), pad_name(pad_hot_[a][sl]).c_str(), kButtonNames[i]);
    for (int sl = 0; sl < HOT_SLOTS; ++sl)
      if (stylus_visible_binding() && same(stylus_button_[sl], pad_map_[i]))
        std::fprintf(stderr, "config: pad.stylus_button%s = %s shadows pad.%s; the game will never see it\n", hot_suffix(sl), pad_name(stylus_button_[sl]).c_str(), kButtonNames[i]);
    if (same(stylus_chord_, pad_map_[i]))
      std::fprintf(stderr, "config: pad.stylus_hold = %s shadows pad.%s; the game will never see it\n", pad_name(stylus_chord_).c_str(), kButtonNames[i]);
  }
  for (int k = 0; k < na * HOT_SLOTS; ++k) {
    const int a = k / HOT_SLOTS, sl = k % HOT_SLOTS;
    const Bind& h = pad_hot_[a][sl];
    for (int b = 0; b < k; ++b)
      if (exact(h, pad_hot_[b / HOT_SLOTS][b % HOT_SLOTS]))
        std::fprintf(stderr, "config: padhotkeys.%s%s = %s is already padhotkeys.%s%s; only %s will fire\n",
                     kActionNames[a], hot_suffix(sl), pad_name(h).c_str(),
                     kActionNames[b / HOT_SLOTS], hot_suffix(b % HOT_SLOTS), kActionNames[b / HOT_SLOTS]);
    // The pen claims its button unless the modifier is held.
    if (!h.mod) {
      for (int tb = 0; tb < HOT_SLOTS; ++tb)
        if (stylus_visible_binding() && same(h, stylus_button_[tb]))
          std::fprintf(stderr, "config: padhotkeys.%s%s = %s is pad.stylus_button%s; bind it as mod+%s or it will never fire\n", kActionNames[a], hot_suffix(sl), pad_name(h).c_str(), hot_suffix(tb), pad_name(h).c_str());
      if (same(h, stylus_chord_))
        std::fprintf(stderr, "config: padhotkeys.%s%s = %s is pad.stylus_hold; bind it as mod+%s or it will never fire\n", kActionNames[a], hot_suffix(sl), pad_name(h).c_str(), pad_name(h).c_str());
    }
    if (same(h, pad_mod_) && h.with < 0)
      std::fprintf(stderr, "config: padhotkeys.%s%s = %s is the modifier; it will never fire\n", kActionNames[a], hot_suffix(sl), pad_name(h).c_str());
  }
  for (int sl = 0; sl < HOT_SLOTS; ++sl)
    if (stylus_visible_binding() && same(stylus_button_[sl], stylus_chord_))
      std::fprintf(stderr, "config: pad.stylus_button%s and pad.stylus_hold are both %s; the hold will never engage\n", hot_suffix(sl), pad_name(stylus_button_[sl]).c_str());
  if (stylus_visible_binding() && exact(stylus_button_[0], stylus_button_[1]))
    std::fprintf(stderr, "config: pad.stylus_button.alt = %s is already pad.stylus_button\n", pad_name(stylus_button_[1]).c_str());
}

void Input::open_controllers() {
  for (int i = 0; i < SDL_NumJoysticks() && !pad_; ++i) {
    if (!SDL_IsGameController(i)) continue;
    pad_ = SDL_GameControllerOpen(i);
    if (pad_) std::fprintf(stderr, "controller: %s\n", SDL_GameControllerName(pad_));
  }
  detect_faces();
}

void Input::detect_faces() {
  for (u8 f = 0; f < 4; ++f) face_remap_[f] = f;
  int phys[4];
  if (!face_fix_ || !face_positions(pad_, phys)) return;
  for (int f = 0; f < 4; ++f) face_remap_[f] = static_cast<u8>(phys[f]);
  std::fprintf(stderr, "controller: SDL mapping has %s swapped against the kernel's button positions; correcting (pad.face_fix = off to keep it)\n",
               phys[0] != 0 && phys[2] != 2 ? "a/b and x/y" : phys[0] != 0 ? "a/b" : "x/y");
}

// SDL's sensors arrived in 2.0.14; an older library has none to offer.
bool Input::pad_has_motion() const {
#if SDL_VERSION_ATLEAST(2, 0, 14)
  return pad_ && SDL_GameControllerHasSensor(pad_, SDL_SENSOR_ACCEL) == SDL_TRUE;
#else
  return false;
#endif
}

bool Input::pad_motion(slot2::Motion& m, const float* r) {
#if SDL_VERSION_ATLEAST(2, 0, 14)
  if (!pad_has_motion()) return false;
  if (!SDL_GameControllerIsSensorEnabled(pad_, SDL_SENSOR_ACCEL)) {
    SDL_GameControllerSetSensorEnabled(pad_, SDL_SENSOR_ACCEL, SDL_TRUE);
    if (SDL_GameControllerHasSensor(pad_, SDL_SENSOR_GYRO)) SDL_GameControllerSetSensorEnabled(pad_, SDL_SENSOR_GYRO, SDL_TRUE);
  }
  float a[3];
  if (SDL_GameControllerGetSensorData(pad_, SDL_SENSOR_ACCEL, a, 3) != 0) return false;
  // SDL's frame as is: right for a handheld. Other ways of holding a
  // controller are slot2.motion_matrix's to correct.
  m.ax = r[0] * a[0] + r[1] * a[1] + r[2] * a[2];
  m.ay = r[3] * a[0] + r[4] * a[1] + r[5] * a[2];
  m.az = r[6] * a[0] + r[7] * a[1] + r[8] * a[2];
  float g[3];
  m.gz = SDL_GameControllerIsSensorEnabled(pad_, SDL_SENSOR_GYRO) && SDL_GameControllerGetSensorData(pad_, SDL_SENSOR_GYRO, g, 3) == 0
             ? r[6] * g[0] + r[7] * g[1] + r[8] * g[2]
             : 0;
  return true;
#else
  (void)m; (void)r; return false;
#endif
}

bool Input::has_rumble() const {
  return pad_ && SDL_GameControllerHasRumble(pad_);
}

void Input::rumble(int strength, u32 ms) {
  if (!pad_) return;
  const Uint16 level = static_cast<Uint16>(0xFFFF * std::clamp(strength, 0, 100) / 100);
  static bool warned = false;
  if (SDL_GameControllerRumble(pad_, level, level, ms) != 0 && !warned) {
    warned = true;
    std::fprintf(stderr, "rumble: %s\n", SDL_GetError());
  }
}

void Input::close() {
  if (pad_) { SDL_GameControllerClose(pad_); pad_ = nullptr; }
}

void Input::fake_mic_frame(std::vector<s16>& out) {
  out.resize(spu::Spu::SAMPLE_RATE / 60 + 1);
  for (s16& v : out) {                          // xorshift white noise, +/-80% full scale
    noise_ ^= noise_ << 13; noise_ ^= noise_ >> 17; noise_ ^= noise_ << 5;
    v = static_cast<s16>((static_cast<int>(noise_ & 0xFFFF) - 0x8000) * 4 / 5);
  }
}

bool Input::parse_dual_screens(const char* s, int& upper, int& lower, std::vector<TouchRoute>& routes, std::string& err) {
  const std::string all = s;
  size_t at = 0;
  while (at <= all.size()) {
    const size_t comma = std::min(all.find(',', at), all.size());
    const std::string entry = all.substr(at, comma - at);
    at = comma + 1;
    if (entry.empty()) continue;
    const size_t eq = entry.find('=');
    if (eq == std::string::npos) { err = "\"" + entry + "\" is not <panel>=..."; return false; }
    const std::string name = entry.substr(0, eq);
    Panel panel;
    if (name == "upper") panel = Panel::Upper;
    else if (name == "lower") panel = Panel::Lower;
    else if (name == "none") panel = Panel::None;
    else { err = "panel \"" + name + "\" is not upper | lower | none"; return false; }
    std::string rest = entry.substr(eq + 1);
    // Leading digits: the SDL display index. Then ':'-separated touch devices.
    size_t d = 0;
    while (d < rest.size() && std::isdigit(static_cast<unsigned char>(rest[d]))) ++d;
    if (d > 0 && (d == rest.size() || rest[d] == ':')) {
      if (panel == Panel::None) { err = "none takes touch devices only"; return false; }
      (panel == Panel::Upper ? upper : lower) = std::atoi(rest.substr(0, d).c_str());
      rest = rest.substr(d);
    }
    size_t t = 0;
    while (t <= rest.size()) {
      const size_t colon = std::min(rest.find(':', t), rest.size());
      std::string tok = rest.substr(t, colon - t);
      t = colon + 1;
      if (tok.empty()) continue;
      TouchRoute r;
      r.panel = panel;
      if (tok[0] == '#') r.index = std::atoi(tok.c_str() + 1);
      else { for (char& ch : tok) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch))); r.match = tok; }
      routes.push_back(std::move(r));
    }
  }
  return true;
}

Input::Panel Input::touch_panel(SDL_TouchID id) {
  for (const auto& [tid, p] : touch_cache_) if (tid == id) return p;
  int index = -1;
  std::string name;
  for (int i = 0; i < SDL_GetNumTouchDevices(); ++i)
    if (SDL_GetTouchDevice(i) == id) {
      index = i;
#if SDL_VERSION_ATLEAST(2, 0, 22)
      if (const char* n = SDL_GetTouchName(i)) name = n;
#endif
      break;
    }
  std::string lname = name;
  for (char& ch : lname) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
  Panel p = Panel::Unmapped;
  for (const TouchRoute& r : touch_routes_)
    if (r.index >= 0 ? r.index == index : (!r.match.empty() && lname.find(r.match) != std::string::npos)) { p = r.panel; break; }
  static const char* const kPanelNames[] = {"upper", "lower", "none"};
  std::fprintf(stderr, "touch: #%d \"%s\" -> %s\n", index, name.c_str(), p == Panel::Unmapped ? "unmapped" : kPanelNames[static_cast<int>(p)]);
  touch_cache_.emplace_back(id, p);
  return p;
}

// DS_TOUCH_DEBUG: each finger down/up through the mapping, for panels we can't test on.
static bool touch_debug() { static const bool on = std::getenv("DS_TOUCH_DEBUG") != nullptr; return on; }

// Dual-window: the window a finger belongs to. SDL's evdev backend (KMSDRM)
// attaches no window to touches, so an unmapped one goes to the lower panel.
Display* Input::finger_target(const SDL_TouchFingerEvent& f, Display& display, Display* second) {
  if (!second) return &display;
  switch (touch_panel(f.touchId)) {
  case Panel::None:  return nullptr;
  case Panel::Upper: return &display;
  case Panel::Lower: return second;
  case Panel::Unmapped: break;
  }
  if (f.windowID == 0) return second;
  return f.windowID == second->window_id() ? second : &display;
}

#if DSPERATE_PI4
void Input::mouse_at(int wx, int wy, Display& display) { display.from_window(wx, wy); touch_at(wx, wy, display); }

#endif
void Input::touch_at(int wx, int wy, Display& display) {
  int screen = 0, sx = 0, sy = 0;
  if (!display.map_point(wx, wy, screen, sx, sy) || screen != 1) return;   // bottom screen only
  touching_ = true; touched_ = true; touch_x_ = sx; touch_y_ = sy;
}

void Input::fire(Action a, bool down) {
  if (a == Action::Quit && down) { quit_ = true; return; }
  if (is_hold(a)) return;   // the caller tracks held state
  if (down) actions_.push_back(a);
}

// Keyboard: hotkeys first (with the modifier when bound), then DS buttons.
bool Input::key_down(SDL_Keycode k, bool down) {
  if (key_mod_.kind == Bind::Key && key_mod_.code == k) {
    if (down) { key_mod_down_ = true; key_mod_used_ = false; }
    else {
      key_mod_down_ = false;
      if (!key_mod_used_ && key_mod_alone_ >= 0 && hotkey_live(static_cast<Action>(key_mod_alone_), true)) fire(static_cast<Action>(key_mod_alone_), true);
    }
    return true;
  }
  if (down && key_mod_down_) key_mod_used_ = true;
  for (int i = 0; i < static_cast<int>(Action::Count) * HOT_SLOTS; ++i) {
    const Bind& b = key_hot_[i / HOT_SLOTS][i % HOT_SLOTS];
    if (b.kind != Bind::Key || b.code != k || (b.mod && !key_mod_down_)) continue;
    const Action a = static_cast<Action>(i / HOT_SLOTS);
    if (!hotkey_live(a, down)) continue;
    if (a == Action::FastForward) ff_key_ = down;
    else if (a == Action::Mic) mic_key_ = down;
    else fire(a, down);
    return true;
  }
  if (grip_on_ && !menu_open_) {   // the menu navigates with these controls
    for (int i = 0; i < FRETS; ++i)
      if (key_fret_[i].kind == Bind::Key && key_fret_[i].code == k) { set_fret(i, down); return true; }
    if (key_strum_.kind == Bind::Key && key_strum_.code == k && (down ? frets_ != 0 : (strum_held_ & 1) != 0)) {
      if (down) { strum_held_ |= 1; strum_press(); } else strum_held_ &= static_cast<u8>(~1u);
      return true;
    }
  }
  for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i)
    if (key_map_[i].kind == Bind::Key && key_map_[i].code == k) { set(static_cast<B>(i), down); return true; }
  return false;
}

// Menu fallback controls (input.h). Pad table follows the console layout,
// not SDL's letters: DS A is on the right (pad.a = b default), so east
// confirms and south cancels.
void Input::menu_fallback_pad(const Bind& b, bool down) {
  if (b.kind != Bind::PadButton) return;   // buttons only: an axis is nobody's idea of a menu key
  switch (b.code) {
  case SDL_CONTROLLER_BUTTON_B:         menu_fallback(B::BTN_A, down); break;      // east
  case SDL_CONTROLLER_BUTTON_A:         menu_fallback(B::BTN_B, down); break;      // south
  case SDL_CONTROLLER_BUTTON_START:     menu_fallback(B::BTN_START, down); break;
  case SDL_CONTROLLER_BUTTON_DPAD_UP:   menu_fallback(B::BTN_UP, down); break;
  case SDL_CONTROLLER_BUTTON_DPAD_DOWN: menu_fallback(B::BTN_DOWN, down); break;
  case SDL_CONTROLLER_BUTTON_DPAD_LEFT: menu_fallback(B::BTN_LEFT, down); break;
  case SDL_CONTROLLER_BUTTON_DPAD_RIGHT:menu_fallback(B::BTN_RIGHT, down); break;
  default: break;
  }
}

void Input::menu_fallback_key(SDL_Keycode k, bool down) {
  switch (k) {
  case SDLK_RETURN: case SDLK_KP_ENTER: menu_fallback(B::BTN_A, down); break;
  case SDLK_ESCAPE:    menu_fallback(B::BTN_B, down); break;   // only reached if quit was rebound off it
  case SDLK_UP:        menu_fallback(B::BTN_UP, down); break;
  case SDLK_DOWN:      menu_fallback(B::BTN_DOWN, down); break;
  case SDLK_LEFT:      menu_fallback(B::BTN_LEFT, down); break;
  case SDLK_RIGHT:     menu_fallback(B::BTN_RIGHT, down); break;
  default: break;
  }
}

// Controller: `b` is the button or axis edge that just changed.
bool Input::pad_down(const Bind& b, bool down) {
  if (menu_open_ && down && b.kind == Bind::PadButton && b.code <= SDL_CONTROLLER_BUTTON_Y) menu_faces_ |= 1u << b.code;
  // Anything else pressed under the modifier means it wasn't alone.
  if (down && pad_mod_down_ && !(b.kind == pad_mod_.kind && b.code == pad_mod_.code)) pad_mod_used_ = true;
  auto same = [&](const Bind& x) { return x.kind == b.kind && x.code == b.code && (x.kind != Bind::PadAxis || x.neg == b.neg); };
  if (b.kind == Bind::PadButton) { if (down) held_ |= 1u << b.code; else held_ &= ~(1u << b.code); }
  // With the Guitar Grip in, a fret beats the pen's tap and hold on the same
  // control (an L2 stylus hold would otherwise eat the red fret); under the
  // modifier a press is left for the hotkeys. A release always lets go.
  if (grip_on_ && !menu_open_) {   // the menu navigates with these controls
    for (int i = 0; i < FRETS; ++i)
      if (same(pad_fret_[i]) && (!down || !pad_mod_down_ || ((frets_ >> i) & 1))) { set_fret(i, down); return true; }
    for (int sl = 0; sl < HOT_SLOTS; ++sl) {
      const u8 bit = static_cast<u8>(2u << sl);
      if (same(pad_strum_[sl]) && (down ? frets_ != 0 && !pad_mod_down_ : (strum_held_ & bit) != 0)) {
        if (down) { strum_held_ |= bit; strum_press(); } else strum_held_ &= static_cast<u8>(~bit);
        return true;
      }
    }
  }
  // Tap button and d-pad chord yield to the pad modifier: mod+<tap button>
  // can be a hotkey. A release always ends an in-progress tap or chord.
  for (int sl = 0; sl < HOT_SLOTS; ++sl) {
    const u8 bit = static_cast<u8>(1u << sl);
    if (stylus_visible_binding() && same(stylus_button_[sl]) && ((stylus_down_ & bit) || (down && !pad_mod_down_))) {
      if (down) { stylus_down_ |= bit; touched_ = true; } else stylus_down_ &= static_cast<u8>(~bit);
      return true;
    }
  }
  // Chord button is withheld from the game; while held, the four directions
  // move the pen instead.
  if (same(stylus_chord_) && (stylus_chord_down_ || (down && !pad_mod_down_))) {
    stylus_chord_down_ = down;
    if (!down) stylus_dpad_ = 0;
    // D-pad stick is the pen's under the chord (update_stylus); back to the
    // game on release.
    stick_ = 0;
    if (!down && stick_dpad_ != StylusAxis::None && stick_dpad_ != stylus_axis_) {
      stick_as_buttons(stick_, static_cast<Sint16>(dstick_x_), B::BTN_LEFT, B::BTN_RIGHT);
      stick_as_buttons(stick_, static_cast<Sint16>(dstick_y_), B::BTN_UP, B::BTN_DOWN);
    }
    stick_prev_ = stick_;
    return true;
  }
  if (stylus_chord_down_) {
    for (const B d : {B::BTN_UP, B::BTN_DOWN, B::BTN_LEFT, B::BTN_RIGHT})
      if (same(pad_map_[d])) {
        if (down) stylus_dpad_ |= 1u << d; else stylus_dpad_ &= ~(1u << d);
        buttons_ &= ~(1u << d);   // in case it was down before the chord
        return true;
      }
  }
  if (same(pad_mod_)) {
    if (down) { pad_mod_down_ = true; pad_mod_used_ = false; }
    else {
      pad_mod_down_ = false;
      // Released alone: the "mod" hotkey if there is one, else its button for one frame.
      if (!pad_mod_used_ && pad_mod_alone_ >= 0) {
        if (hotkey_live(static_cast<Action>(pad_mod_alone_), true)) fire(static_cast<Action>(pad_mod_alone_), true);
      } else if (!pad_mod_used_ && pad_mod_button_ >= 0) pressed_ |= 1u << pad_mod_button_;
    }
    return true;
  }
  // A chord's partner may be pressed in either order; most specific binding wins.
  int best = -1, best_score = -1;
  for (int i = 0; i < static_cast<int>(Action::Count) * HOT_SLOTS; ++i) {
    const Bind& h = pad_hot_[i / HOT_SLOTS][i % HOT_SLOTS];
    if (h.kind == Bind::None || (h.mod && !pad_mod_down_)) continue;
    if (!hotkey_live(static_cast<Action>(i / HOT_SLOTS), down)) continue;
    const bool own = same(h) && (h.with < 0 || (held_ >> h.with) & 1);
    const bool partner = h.with >= 0 && b.kind == Bind::PadButton && b.code == h.with && h.kind == Bind::PadButton && ((held_ >> h.code) & 1);
    if (!own && !partner) continue;
    const int score = (h.mod ? 1 : 0) + (h.with >= 0 ? 1 : 0);
    if (score > best_score) { best = i; best_score = score; }
  }
  if (best >= 0) {
    const Bind& h = pad_hot_[best / HOT_SLOTS][best % HOT_SLOTS];
    if (h.mod && down) pad_mod_used_ = true;
    const Action a = static_cast<Action>(best / HOT_SLOTS);
    if (a == Action::FastForward) ff_pad_ = down;
    else if (a == Action::Mic) mic_pad_ = down;
    else fire(a, down);
    return true;
  }
  // A release that completes no binding still ends a held action.
  if (!down)
    for (int sl = 0; sl < HOT_SLOTS; ++sl) {
      if (same(pad_hot_[static_cast<int>(Action::FastForward)][sl])) ff_pad_ = false;
      if (same(pad_hot_[static_cast<int>(Action::Mic)][sl])) mic_pad_ = false;
    }
  for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i)
    if (same(pad_map_[i])) { set(static_cast<B>(i), down); return true; }
  return false;
}

// Radial deadzone and clamp for one stick: inside the deadzone the stick is
// centred; outside it the remaining travel is rescaled to full range and the
// magnitude is capped at 1, so a diagonal is full speed, not sqrt(2) times it.
// Sensitivity, a percentage, applies before that cap: under 100 lowers the top
// speed, and over 100 reaches it with less travel without raising it.
static void scale_stick(Sint16 x, Sint16 y, int deadzone, int sensitivity, bool invert_y, s16& ox, s16& oy) {
  const double dx = x, dy = y;
  const double mag = std::sqrt(dx * dx + dy * dy);
  if (mag <= deadzone || mag == 0.0) { ox = 0; oy = 0; return; }
  double scaled = (mag - deadzone) / (32767.0 - deadzone) * sensitivity / 100.0;
  if (scaled > 1.0) scaled = 1.0;
  const double k = scaled * 32767.0 / mag;
  ox = static_cast<s16>(dx * k);
  oy = static_cast<s16>(dy * k);
  // SDL's up is negative; the patches take the 3DS's, where up is positive.
  if (!invert_y) oy = static_cast<s16>(-oy);
}

void Input::fill_analog(input::Frame& f) const {
  const AnalogMode mode = analog_mode();
  if (mode == AnalogMode::Off) return;
  // Under stylus_hold the pen has its stick back (update_stylus), and the
  // patch sees that stick centred rather than both following it.
  const auto pen_on = [&](StylusAxis s) { return analog_patch_ && pen_borrows_stick() && stylus_axis_ == s; };
  if ((mode == AnalogMode::Left || mode == AnalogMode::Dual) && !pen_on(StylusAxis::Left))
    scale_stick(raw_lx_, raw_ly_, analog_deadzone_, analog_sens_left_, analog_invert_y_, f.cpad_x, f.cpad_y);
  if (mode == AnalogMode::Right && !pen_on(StylusAxis::Right))
    scale_stick(raw_rx_, raw_ry_, analog_deadzone_, analog_sens_right_, analog_invert_y_, f.cpad_x, f.cpad_y);
  if (mode == AnalogMode::Dual && !pen_on(StylusAxis::Right))
    scale_stick(raw_rx_, raw_ry_, analog_deadzone_, analog_sens_right_, analog_invert_y_, f.cstick_x, f.cstick_y);
  // Triggers: the same past-3/4-travel rule axis() uses for trigger bindings.
  // A button-mapped trigger (H700) synthesises 0/32767, so this covers both.
  // Two sticks only, as the setting says, and never under a hotkey chord. A
  // trigger that is stylus_hold is the pen's, not ZL/ZR.
  if (mode != AnalogMode::Dual || pad_mod_down_) return;
  const auto pen_hold = [&](int axis) { return stylus_chord_.kind == Bind::PadAxis && stylus_chord_.code == axis && !stylus_chord_.neg; };
  f.zl = raw_lt_ > trigger_threshold() && !pen_hold(SDL_CONTROLLER_AXIS_TRIGGERLEFT);
  f.zr = raw_rt_ > trigger_threshold() && !pen_hold(SDL_CONTROLLER_AXIS_TRIGGERRIGHT);
}

void Input::axis(Uint8 which, Sint16 value) {
  switch (which) {
  case SDL_CONTROLLER_AXIS_LEFTX: raw_lx_ = value; break;
  case SDL_CONTROLLER_AXIS_LEFTY: raw_ly_ = value; break;
  case SDL_CONTROLLER_AXIS_RIGHTX: raw_rx_ = value; break;
  case SDL_CONTROLLER_AXIS_RIGHTY: raw_ry_ = value; break;
  case SDL_CONTROLLER_AXIS_TRIGGERLEFT: raw_lt_ = value; break;
  case SDL_CONTROLLER_AXIS_TRIGGERRIGHT: raw_rt_ = value; break;
  default: break;
  }
  // Axis directions bound as buttons: edge detection with a threshold. Some
  // pads map triggers to a centred axis (SDL rescales rest to 16384), so a
  // stick deadzone would see release as still pressed; triggers need 3/4 travel.
  const bool trigger = which == SDL_CONTROLLER_AXIS_TRIGGERLEFT || which == SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
  const int threshold = trigger ? trigger_threshold() : deadzone_;
  for (int dir = 0; dir < 2; ++dir) {
    const bool past = dir ? value > threshold : value < -threshold;
    if (past != axis_state_[which][dir]) {
      axis_state_[which][dir] = past;
      Bind b; b.kind = Bind::PadAxis; b.code = which; b.neg = dir == 0;
      pad_down(b, past);
    }
  }
  const bool pen_left = stylus_axis_ == StylusAxis::Left;
  const bool left_x = which == SDL_CONTROLLER_AXIS_LEFTX, left_y = which == SDL_CONTROLLER_AXIS_LEFTY;
  const bool right_x = which == SDL_CONTROLLER_AXIS_RIGHTX, right_y = which == SDL_CONTROLLER_AXIS_RIGHTY;
  const bool x_axis = left_x || right_x;
  // Is this axis on the named stick, and is that stick neither the pen's nor
  // an analog patch's?
  const auto on_stick = [&](StylusAxis s) {
    return s != stylus_axis_ && !analog_claims(s) && (s == StylusAxis::Left ? (left_x || left_y) : s == StylusAxis::Right ? (right_x || right_y) : false);
  };
  if (on_stick(stick_dpad_)) { if (x_axis) dstick_x_ = value; else dstick_y_ = value; }
  if (on_stick(stick_dpad_) && !stylus_chord_down_) stick_as_buttons(stick_, value, x_axis ? B::BTN_LEFT : B::BTN_UP, x_axis ? B::BTN_RIGHT : B::BTN_DOWN);
  if (on_stick(stick_face_)) stick_as_buttons(face_stick_, value, x_axis ? B::BTN_Y : B::BTN_X, x_axis ? B::BTN_A : B::BTN_B);
  const Uint8 px = pen_left ? SDL_CONTROLLER_AXIS_LEFTX : SDL_CONTROLLER_AXIS_RIGHTX, py = pen_left ? SDL_CONTROLLER_AXIS_LEFTY : SDL_CONTROLLER_AXIS_RIGHTY;
  if (stylus_axis_ != StylusAxis::None && (which == px || which == py)) {
    if (which == px) stylus_x_ = value; else stylus_y_ = value;   // integrated by update_stylus()
  }
}

// A physical axis may feed any number of remapped ones. Negation is clamped
// (inverting -32768 would overflow).
void Input::physical_axis(Uint8 which, Sint16 value) {
  for (int l = 0; l < SDL_CONTROLLER_AXIS_MAX; ++l)
    if (axis_src_[l] == which)
      axis(static_cast<Uint8>(l), axis_inv_[l] ? static_cast<Sint16>(std::min(32767, -static_cast<int>(value))) : value);
}

int Input::logical_of(int physical, Sint16& value) const {
  for (int l = 0; l < SDL_CONTROLLER_AXIS_MAX; ++l)
    if (axis_src_[l] == physical) {
      if (axis_inv_[l]) value = static_cast<Sint16>(std::min(32767, -static_cast<int>(value)));
      return l;
    }
  return -1;
}

void Input::stick_as_buttons(u32& held, Sint16 value, B neg, B pos) {
  held &= ~((1u << neg) | (1u << pos));
  if (value < -deadzone_) held |= 1u << neg;
  else if (value > deadzone_) held |= 1u << pos;
  if (&held != &stick_) return;               // the face stick is the game's only (input.h)
  stick_pressed_ |= stick_ & ~stick_prev_;   // edges, for the pause menu
  stick_prev_ = stick_;
}

// stylus_hold, or the modifier where stylus_hold is unbound.
bool Input::pen_borrows_stick() const { return stylus_chord_.kind != Bind::None ? stylus_chord_down_ : pad_mod_down_; }

bool Input::stylus_visible_binding() const { return stylus_axis_ != StylusAxis::None || stylus_chord_.kind != Bind::None; }

void Input::update_stylus() {
  if (!stylus_visible_binding()) return;
  auto axis = [&](int v) { return (v > deadzone_ || v < -deadzone_) ? static_cast<double>(v) / 32767.0 : 0.0; };
  const double ddx = ((stylus_dpad_ >> B::BTN_RIGHT) & 1) - static_cast<double>((stylus_dpad_ >> B::BTN_LEFT) & 1);
  const double ddy = ((stylus_dpad_ >> B::BTN_DOWN) & 1) - static_cast<double>((stylus_dpad_ >> B::BTN_UP) & 1);
  const double sdx = stylus_chord_down_ ? axis(dstick_x_) : 0.0, sdy = stylus_chord_down_ ? axis(dstick_y_) : 0.0;
  // An analog patch has the pen's stick unless stylus_hold is held.
  const bool pen_stick = !analog_claims(stylus_axis_) || pen_borrows_stick();
  const double px = pen_stick ? axis(stylus_x_) : 0.0, py = pen_stick ? axis(stylus_y_) : 0.0;
  const double dx = (px + ddx + sdx) * stylus_speed_, dy = (py + ddy + sdy) * stylus_speed_;
  if (dx != 0 || dy != 0 || stylus_down_) stylus_idle_ = 0; else if (stylus_idle_ < (1 << 30)) ++stylus_idle_;
  stylus_fx_ += dx;
  stylus_fy_ += dy;
  stylus_fx_ = std::clamp(stylus_fx_, 0.0, 255.0);
  stylus_fy_ = std::clamp(stylus_fy_, 0.0, 191.0);
  if (stylus_down_) { touch_x_ = stylus_x(); touch_y_ = stylus_y(); }
}

// "mod+leftshoulder" -> "MOD+L1", "mod+start+back" -> "MOD+START+SELECT".
// Falls back to upper case for anything with no table entry.
std::string Input::pad_label(const std::string& s0) {
  std::string s = s0, out;
  if (s.compare(0, 4, "mod+") == 0) { out = "MOD+"; s = s.substr(4); }
  if (s.empty() || s == "none" || s == "null") return out + i18n::tr("NONE");
  std::string head = s, with;
  if (const size_t plus = s.find('+', 1); plus != std::string::npos && s[0] != '+' && s[0] != '-') {
    head = s.substr(0, plus);
    with = s.substr(plus + 1);
  }
  auto one = [](const std::string& t) {
    const std::string c = canon_pad_token(t);
    if (const char* l = pad_token_label(c)) return std::string(l);
    std::string u = c;
    for (char& ch : u) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return u;
  };
  out += one(head);
  if (!with.empty()) out += "+" + one(with);
  return out;
}

const char* Input::mod_default(bool pad) { return pad ? kModDefaultPad : kModDefaultKey; }
const char* Input::stylus_button_default() { return kStylusButtonDefault; }
const char* Input::stylus_hold_default() { return kStylusHoldDefault; }
const char* Input::fret_name(int i) { return kFretNames[i]; }
const char* Input::strum_key_default() { return kStrumKeyDefault; }
const char* Input::strum_pad_default(int slot) { return kStrumPadDefaults[slot]; }

// A stroke across the strings Guitar Hero: On Tour draws on the touch screen:
// four frames down (or up) a line through the middle of the guitar body,
// crossing all six strings, then a frame lifted before a queued one starts.
// Measured headless: strokes like this score; a touch that doesn't move doesn't.
void Input::strum_frame(input::Frame& f) {
  if (!grip_on_ || !strum_step_) return;
  static constexpr u8 kX = 150, kY[4] = {50, 85, 120, 155};
  if (strum_step_ <= 4) {
    const int i = strum_step_ - 1;
    f.x = kX;
    f.y = kY[strum_up_ ? 3 - i : i];
    f.down = true;
    ++strum_step_;
    return;
  }
  // Fifth frame: lifted, so a queued stroke starts as a new touch.
  f.down = false;
  strum_up_ = !strum_up_;
  strum_step_ = strum_queued_ ? 1 : 0;
  strum_queued_ = false;
}
const char* Input::fret_key_default(int i) { return kFretKeyDefaults[i]; }
const char* Input::fret_pad_default(int i) { return kFretPadDefaults[i]; }
const char* Input::stick_face_default() { return kStickFaceDefault; }
const char* Input::stick_dpad_default() { return kStickDpadDefault; }
bool Input::parse_stick(const std::string& s, StylusAxis& out) {
  if (s == "none" || s == "false" || s == "0") out = StylusAxis::None;
  else if (s == "left" || s == "true" || s == "1") out = StylusAxis::Left;   // true: the left stick, as it always was
  else if (s == "right") out = StylusAxis::Right;
  else return false;
  return true;
}
// "pad.stylus_stick = false" is the old spelling of "none"; the page's
// default must go through the same fallback configure() uses.
const char* Input::stylus_axis_default(const Config& cfg) {
  return cfg.flag("pad.stylus_stick", true) ? kStylusAxisDefault : "none";
}

// Which stick a captured axis belongs to: the pen follows a stick, not one
// of its two axes, so either direction gives the same answer.
const char* Input::stylus_axis_of(const std::string& captured) {
  const std::string a = captured.size() > 1 && (captured[0] == '+' || captured[0] == '-') ? captured.substr(1) : captured;
  if (a == "leftx" || a == "lefty") return "left";
  if (a == "rightx" || a == "righty") return "right";
  return nullptr;   // not a stick: a trigger or a button says nothing about which
}

const char* Input::button_name(int i) { return kButtonNames[i]; }
int Input::button_count() { return static_cast<int>(B::BTN_COUNT); }
const char* Input::key_default(int i) { return kKeyDefaults[i]; }
const char* Input::pad_default(int i) { return kPadDefaults[i]; }
int Input::action_count() { return static_cast<int>(Action::Count); }
const char* Input::key_hot_default(int i) { return kKeyHotDefaults[i]; }
const char* Input::pad_hot_default(int i) { return kPadHotDefaults[i]; }

void Input::begin_capture(bool pad) {
  capturing_ = true;
  capture_pad_ = pad;
  captured_.clear();
  captured_raw_axis_.clear();
  capture_swallow_ = false;
  capture_mod_ = false;
}

std::string Input::take_capture() {
  if (captured_.empty()) return "";
  std::string out;
  out.swap(captured_);
  capturing_ = false;
  return out;
}

// Same raised bar as in play (see axis()): rest reports small motion.
bool Input::axis_moved(int axis, int value) const {
  const bool trigger = axis == SDL_CONTROLLER_AXIS_TRIGGERLEFT || axis == SDL_CONTROLLER_AXIS_TRIGGERRIGHT;
  return std::abs(value) >= (trigger ? std::max(deadzone_, 24576) : std::max(deadzone_, 16384));
}

bool Input::is_pad_mod_button(int sdl_button) const {
  return pad_mod_.kind == Bind::PadButton && pad_mod_.code == sdl_button;
}
bool Input::is_key_mod(SDL_Keycode k) const { return key_mod_.kind == Bind::Key && key_mod_.code == k; }

// True when the event was swallowed. Only the device being listened to is taken.
bool Input::capture_event(const SDL_Event& e) {
  // The modifier is not taken on press (it's the first half of a chord like
  // "mod+start"); read on release instead -- if nothing followed, it binds itself.
  if (e.type == SDL_CONTROLLERBUTTONUP && capture_pad_ && capture_mod_ && is_pad_mod_button(e.cbutton.button)) {
    capture_mod_ = false;
    if (captured_.empty()) if (const char* n = SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(e.cbutton.button))) captured_ = n;
    return true;
  }
  if (e.type == SDL_KEYUP && !capture_pad_ && capture_mod_ && is_key_mod(e.key.keysym.sym)) {
    capture_mod_ = false;
    if (captured_.empty()) if (const char* n = SDL_GetKeyName(e.key.keysym.sym)) captured_ = n;
    return true;
  }
  if (e.type == SDL_KEYUP || e.type == SDL_CONTROLLERBUTTONUP) return true;
  if (!captured_.empty()) return true;   // waiting to be collected
  if (!capture_pad_) {
    // A controller button can't be written into [keys]; back out of the bind
    // and swallow the event so it doesn't also act on the row just left.
    if (e.type == SDL_CONTROLLERBUTTONDOWN) { capturing_ = false; return true; }
    if (e.type == SDL_CONTROLLERAXISMOTION) {
      if (axis_moved(e.caxis.axis, e.caxis.value)) capturing_ = false;
      return true;   // resting-stick noise is eaten either way
    }
    if (e.type != SDL_KEYDOWN || e.key.repeat) return e.type == SDL_KEYDOWN;
    // Escape cancels rather than binding itself (would otherwise be a trap).
    if (e.key.keysym.sym == SDLK_ESCAPE) { capturing_ = false; return true; }
    // Marked used: capture ends before its release, which must not fire "mod" alone.
    if (is_key_mod(e.key.keysym.sym)) { capture_mod_ = true; key_mod_used_ = true; return true; }
    const char* n = SDL_GetKeyName(e.key.keysym.sym);
    captured_ = (capture_mod_ ? "mod+" : "") + std::string(n && *n ? n : "none");
    return true;
  }
  // A key pressed while the pad column is listening is not a name to write
  // down, but it must not act either: without this it falls through to the
  // ordinary handler and Escape -- the one key a player will try to get out of
  // here -- fires the quit hotkey and takes the emulator with it. Escape
  // cancels, as it does for the keyboard column; every other key is eaten.
  if (e.type == SDL_KEYDOWN) {
    if (!e.key.repeat && e.key.keysym.sym == SDLK_ESCAPE) capturing_ = false;
    return true;
  }
  if (e.type == SDL_CONTROLLERBUTTONDOWN) {
    if (is_pad_mod_button(e.cbutton.button)) { capture_mod_ = true; pad_mod_used_ = true; return true; }
    if (const char* n = SDL_GameControllerGetStringForButton(static_cast<SDL_GameControllerButton>(e.cbutton.button)))
      captured_ = (capture_mod_ ? "mod+" : "") + std::string(n);
    return true;
  }
  if (e.type == SDL_CONTROLLERAXISMOTION) {
    const int raw = e.caxis.axis;
    if (!axis_moved(raw, e.caxis.value)) return true;
    const char* rn = SDL_GameControllerGetStringForAxis(static_cast<SDL_GameControllerAxis>(raw));
    if (!rn) return true;
    captured_raw_axis_ = (e.caxis.value < 0 ? "-" : "+") + std::string(rn);
    // A binding names the axis as play sees it, after the remap.
    Sint16 v = e.caxis.value;
    const int l = logical_of(raw, v);
    const char* n = l >= 0 ? SDL_GameControllerGetStringForAxis(static_cast<SDL_GameControllerAxis>(l)) : rn;
    captured_ = std::string(capture_mod_ ? "mod+" : "") + ((l >= 0 ? v : e.caxis.value) < 0 ? "-" : "+") + n;
    return true;
  }
  // Everything else (mouse, touch, window) still goes through: closing the
  // window while a capture is open must still close it.
  return false;
}

// Is any binding sitting on this pad button? A chord partner is not: it is
// only consumed while the chord's own button is held, so a lone press still
// falls through to the menu fallback.
bool Input::pad_control_free(int sdl_button) const {
  const auto on = [&](const Bind& b) { return b.kind == Bind::PadButton && b.code == sdl_button; };
  if (on(pad_mod_) || on(stylus_button_[0]) || on(stylus_button_[1]) || on(stylus_chord_)) return false;
  for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i) if (on(pad_map_[i])) return false;
  for (int a = 0; a < static_cast<int>(Action::Count); ++a)
    for (int sl = 0; sl < HOT_SLOTS; ++sl) if (on(pad_hot_[a][sl])) return false;
  return true;
}

bool Input::key_control_free(SDL_Keycode k) const {
  const auto on = [&](const Bind& b) { return b.kind == Bind::Key && b.code == k; };
  if (on(key_mod_)) return false;
  for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i) if (on(key_map_[i])) return false;
  for (int a = 0; a < static_cast<int>(Action::Count); ++a)
    for (int sl = 0; sl < HOT_SLOTS; ++sl) if (on(key_hot_[a][sl])) return false;
  return true;
}

// Has this DS button a binding on a control the hardware in hand actually
// has? With a pad open, a keyboard-only binding is not a way out.
bool Input::bound_and_present(int ds_button) const {
  const Bind& b = pad_ ? pad_map_[ds_button] : key_map_[ds_button];
  if (!pad_) return b.kind == Bind::Key;
#if SDL_VERSION_ATLEAST(2, 0, 14)
  if (b.kind == Bind::PadButton)
    return SDL_GameControllerHasButton(pad_, static_cast<SDL_GameControllerButton>(b.code)) == SDL_TRUE;
  if (b.kind == Bind::PadAxis)
    return SDL_GameControllerHasAxis(pad_, static_cast<SDL_GameControllerAxis>(b.code)) == SDL_TRUE;
  return false;
#else
  return b.kind != Bind::None;
#endif
}

bool Input::shadowed_in_menu(int ds_button) const {
  const Bind& b = pad_ ? pad_map_[ds_button] : key_map_[ds_button];
  const auto on = [&](const Bind& x) {
    return x.kind != Bind::None && x.kind == b.kind && x.code == b.code && (x.kind != Bind::PadAxis || x.neg == b.neg);
  };
  if (on(pad_ ? pad_mod_ : key_mod_) && !(pad_ && pad_mod_button_ == ds_button && pad_mod_alone_ < 0)) return true;   // a pad modifier released alone presses it, unless "mod" is a hotkey
  for (const Action a : {Action::Pause, Action::Quit})
    for (int sl = 0; sl < HOT_SLOTS; ++sl) {
      const Bind& h = pad_ ? pad_hot_[static_cast<int>(a)][sl] : key_hot_[static_cast<int>(a)][sl];
      if (on(h) && !h.mod && h.with < 0) return true;
    }
  return false;
}

bool Input::reachable(int ds_button) const {
  if (bound_and_present(ds_button) && !shadowed_in_menu(ds_button)) return true;
  // The menu's own fallback also counts as a way to press it.
  if (ds_button == B::BTN_A && (pad_ ? pad_control_free(SDL_CONTROLLER_BUTTON_B) : key_control_free(SDLK_RETURN))) return true;
  if (ds_button == B::BTN_B && (pad_ ? pad_control_free(SDL_CONTROLLER_BUTTON_A) : key_control_free(SDLK_ESCAPE))) return true;
  // START confirms on every page but this one, so it's still a way in to the
  // reset page; not offered for B, whose way out is the pause hotkey.
  if (ds_button == B::BTN_A)
    return (bound_and_present(B::BTN_START) && !shadowed_in_menu(B::BTN_START)) || (pad_ && pad_control_free(SDL_CONTROLLER_BUTTON_START));
  return false;
}

std::vector<std::string> Input::collisions() const {
  std::vector<std::string> out;
  // First: this one cannot be recovered from without a text editor.
  for (const int i : {static_cast<int>(B::BTN_A), static_cast<int>(B::BTN_B)})
    if (!reachable(i))
      // TRANSLATORS: {1} is a DS button (A or B), {2} the button that resets the bindings.
      out.push_back(i18n::trf("{1} IS UNREACHABLE; {2} TWICE RESETS", {kButtonNames[i], pad_ ? "\x04" : "X"}));
  const auto same = [](const Bind& a, const Bind& b) {
    return a.kind != Bind::None && a.kind == b.kind && a.code == b.code &&
           a.neg == b.neg && a.mod == b.mod && a.with == b.with;
  };
  // Two DS buttons on one control: the second never fires.
  for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i)
    for (int j = i + 1; j < static_cast<int>(B::BTN_COUNT); ++j) {
      // TRANSLATORS: {1} and {2} are DS buttons (A, B, SELECT...).
      if (same(key_map_[i], key_map_[j])) out.push_back(i18n::trf("{1} AND {2} SHARE A KEY", {kButtonNames[i], kButtonNames[j]}));
      if (same(pad_map_[i], pad_map_[j])) out.push_back(i18n::trf("{1} AND {2} SHARE A BUTTON", {kButtonNames[i], kButtonNames[j]}));
    }
  if (pad_mod_alone_ >= 0 && pad_mod_button_ >= 0)
    out.push_back(i18n::trf("{1} HIDES PAD {2}", {i18n::tr(kActionLabels[pad_mod_alone_]), kButtonNames[pad_mod_button_]}));
  // A hotkey on the same control as a DS button: hotkey tried first, button dead.
  for (int a = 0; a < static_cast<int>(Action::Count); ++a)
    for (int i = 0; i < static_cast<int>(B::BTN_COUNT); ++i) {
      for (int sl = 0; sl < HOT_SLOTS; ++sl) {
        // TRANSLATORS: {1} is a hotkey (SAVE STATE...), {2} a DS button (A, B, SELECT...).
        if (same(key_hot_[a][sl], key_map_[i])) out.push_back(i18n::trf("{1} HIDES KEY {2}", {i18n::tr(kActionLabels[a]), kButtonNames[i]}));
        if (same(pad_hot_[a][sl], pad_map_[i])) out.push_back(i18n::trf("{1} HIDES PAD {2}", {i18n::tr(kActionLabels[a]), kButtonNames[i]}));
      }
    }
  return out;
}

void Input::handle(const SDL_Event& e0, Display& display, Display* second) {
  // Face buttons by position (pad.face_fix), before capture, bindings or the menu see them.
  SDL_Event e = e0;
  if ((e.type == SDL_CONTROLLERBUTTONDOWN || e.type == SDL_CONTROLLERBUTTONUP) && e.cbutton.button < 4)
    e.cbutton.button = face_remap_[e.cbutton.button];
  // Route window-addressed events to the window they happened on; keyboard
  // and controller input is global.
  auto owner = [&](u32 wid) -> Display& {
    return (second && wid == second->window_id()) ? *second : display;
  };
  // Rebinding: taken before anything else looks at it, or rebinding quit
  // would quit and rebinding A would press A.
  if (capturing_ && capture_event(e)) return;
  switch (e.type) {
  case SDL_QUIT: quit_ = true; break;

  case SDL_KEYDOWN:
  case SDL_KEYUP:
    if (e.key.repeat) break;
    if (!key_down(e.key.keysym.sym, e.type == SDL_KEYDOWN))
      menu_fallback_key(e.key.keysym.sym, e.type == SDL_KEYDOWN);
    break;

  case SDL_CONTROLLERBUTTONDOWN:
  case SDL_CONTROLLERBUTTONUP: {
    Bind b; b.kind = Bind::PadButton; b.code = e.cbutton.button;
    if (!pad_down(b, e.type == SDL_CONTROLLERBUTTONDOWN))
      menu_fallback_pad(b, e.type == SDL_CONTROLLERBUTTONDOWN);
    break;
  }
  case SDL_CONTROLLERAXISMOTION:
    if (e.caxis.axis < SDL_CONTROLLER_AXIS_MAX) physical_axis(e.caxis.axis, e.caxis.value);
    break;

  case SDL_CONTROLLERDEVICEADDED:
    if (!pad_) open_controllers();
    break;
  case SDL_CONTROLLERDEVICEREMOVED:
    if (pad_ && e.cdevice.which == SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad_))) {
      SDL_GameControllerClose(pad_); pad_ = nullptr;
      detect_faces();
      raw_lx_ = raw_ly_ = raw_rx_ = raw_ry_ = raw_lt_ = raw_rt_ = 0;   // no release will come
    }
    break;

  // Mouse copies of touches (SDL_TOUCH_MOUSEID) are skipped: the finger
  // events carry the touch, and the copy goes to whichever window has focus.
  case SDL_MOUSEBUTTONDOWN:
#if DSPERATE_PI4
    if (e.button.which != SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT) mouse_at(e.button.x, e.button.y, owner(e.button.windowID));
#else
    if (e.button.which != SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT) touch_at(e.button.x, e.button.y, owner(e.button.windowID));
#endif
    break;
  case SDL_MOUSEMOTION:
#if DSPERATE_PI4
    if (e.motion.which != SDL_TOUCH_MOUSEID && (e.motion.state & SDL_BUTTON_LMASK)) mouse_at(e.motion.x, e.motion.y, owner(e.motion.windowID));
#else
    if (e.motion.which != SDL_TOUCH_MOUSEID && (e.motion.state & SDL_BUTTON_LMASK)) touch_at(e.motion.x, e.motion.y, owner(e.motion.windowID));
#endif
    break;
  case SDL_MOUSEBUTTONUP:
    if (e.button.which != SDL_TOUCH_MOUSEID && e.button.button == SDL_BUTTON_LEFT) touching_ = false;
    break;

  // SDL reports touch normalised to the window, or to the device when it
  // attaches none; either way it spans the target panel.
  case SDL_FINGERDOWN:
  case SDL_FINGERMOTION: {
    Display* d = finger_target(e.tfinger, display, second);
    if (!d) break;
    int w = 0, h = 0;
    d->output_size(w, h);
    const int wx = static_cast<int>(e.tfinger.x * w), wy = static_cast<int>(e.tfinger.y * h);
    if (touch_debug() && e.type == SDL_FINGERDOWN) {
      int ww = 0, wh = 0;
      if (SDL_Window* sw = SDL_GetWindowFromID(d->window_id())) SDL_GetWindowSize(sw, &ww, &wh);
      int scr = -1, sx = -1, sy = -1;
      const bool hit = d->map_point(wx, wy, scr, sx, sy);
      std::fprintf(stderr, "touch-dbg: down norm %.4f,%.4f ev-win %u -> %s win %u (window %dx%d, output %dx%d) px %d,%d -> %s screen %d ds %d,%d\n",
                   static_cast<double>(e.tfinger.x), static_cast<double>(e.tfinger.y), e.tfinger.windowID,
                   d == second ? "lower" : "upper", d->window_id(), ww, wh, w, h, wx, wy, hit ? "hit" : "miss", scr, sx, sy);
    }
    touch_at(wx, wy, *d);
    break;
  }
  case SDL_FINGERUP:
    if (touch_debug()) std::fprintf(stderr, "touch-dbg: up ev-win %u\n", e.tfinger.windowID);
    if (finger_target(e.tfinger, display, second)) touching_ = false;
    break;

  case SDL_WINDOWEVENT:
    if (e.window.event == SDL_WINDOWEVENT_SIZE_CHANGED) owner(e.window.windowID).on_resize();
    else if (e.window.event == SDL_WINDOWEVENT_CLOSE) quit_ = true;
    break;

  default: break;
  }
}

} // namespace ds::sdl
