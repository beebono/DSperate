// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// SDL2 frontend: direct boot, both screens stacked, sound, and input from a
// keyboard, a game controller or a touchscreen. Settings come from an INI
// file (config.h) with the command line on top; hotkeys cover what a
// handheld needs (volume, layout, screenshots, save states), and the pause
// key opens a blitted menu over the held frame (menu.h).
#include "core/cpu/timing_mode.h"
#include "core/nds.h"
#include "core/cart/rom_source.h"
#include "core/handoff_stats.h"
#include "core/host_cores.h"
#include "core/cart/zip.h"
#include "core/cart/zip_cache.h"
#include "core/gpu/colour.h"
#include "core/gpu/gpu_raster.h"
#include "core/gpu/vk/vk_device.h"
#include "core/profile.h"
#include "core/frame_report.h"
#include "core/input/input_log.h"
#include "core/state/state.h"
#include "core/safe_file.h"
#include "core/io/dsi_nand_persist.h"
#include "core/io/dsi_title_install.h"
#include "core/io/dsi_nand_launch.h"
#include "core/cheat/database.h"
#include "core/slot2/compat.h"
#include "core/cart/miniz/miniz_tdef.h"
#if DSPERATE_JIT
#include "core/cpu/jit/jit.h"
#endif
#if DSPERATE_CHEEVOS
#include "cheevos/cheevos_client.h"
#include "cheevos/cheevos_hash.h"
#include "cheevos/cheevos_http.h"
#endif
#if DSPERATE_NET
#include "net/lan_mp.h"
#include "net/slirp_driver.h"
#include <arpa/inet.h>
#endif
#include "audio.h"
#include "config.h"
#include "features.h"
#include "core/io/dsi_nand_synth.h"
#include "display.h"
#include "input.h"
#include "lid.h"
#include "host_backlight.h"
#include "host_leds.h"
#include "host_battery.h"
#include "host_clock.h"
#include "volume_keys.h"
#include "headphone_jack.h"
#include "power_key.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include "motion.h"
#include "frontend/camera_image.h"
#include "loader_cart.h"
#include "save_file.h"
#include "frontend/i18n/i18n.h"

using ds::i18n::tr;
using ds::i18n::trf;
#include "menu.h"
#include "cpu_gov.h"
#include "host_hold.h"
#include "rom_ahead.h"
#include "pacer.h"
#include "present_thread.h"
#include "rt_budget.h"

#include <dirent.h>
#include <algorithm>
#include "mic_alsa.h"
#include "mic_queue.h"

#include <SDL2/SDL.h>
#include <sched.h>
#include <cctype>
#include <cerrno>
#include <cstring>
#include <deque>
#include <unistd.h>
#include <sys/stat.h>
#include <algorithm>
#include <cmath>
#include <csignal>
#if !defined(_WIN32)
#include <signal.h>
#endif
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <optional>
#include <mutex>
#include <thread>
#include <atomic>
#include <chrono>
#include <ctime>
#include <string>
#include <random>
#include <vector>

// Nearest tag and short commit hash.
extern const char* const kDsperateVersion;
extern const char* const kDsperateCommit;

namespace {

// Gates startup chatter and hotkey echoes; errors, refusals and disk-touching
// confirmations are never gated. DS_VERBOSE=1 enables.
bool verbose() { static const bool v = std::getenv("DS_VERBOSE") != nullptr; return v; }
#define VLOG(...) do { if (verbose()) std::fprintf(stderr, __VA_ARGS__); } while (0)


using namespace ds;

const char* kUsage =
    "usage: dsperate [rom.nds|rom.zip] [--bios9 F --bios7 F --firmware F] [options]\n"
    "  With no ROM (or a file named BootMenu.nds) the console boots its own\n"
    "  firmware: the DS menu, with the clock set from this machine and PictoChat.\n"
    "  A file named BootMenuDSi.nds is --dsi-mode: the DSi Menu off the NAND.\n"
    "  Neither file has to exist -- the name is the whole instruction.\n"
    "  Without dumps a built-in replacement BIOS and a generated firmware run games\n"
    "  (direct boot only; the DS menu and exact timing need the real files).\n"
    "  --config F      settings file (default ~/.config/dsperate/dsperate.ini; every\n"
    "                  option below has a key there; games/<rom name>.ini and games/<CODE>.ini\n"
    "                  override it per game, the filename one winning)\n"
    "  --version       print the release tag and the commit this was built from, and exit\n"
    "  --write-config F  write the default settings file (all keys commented) to F and exit\n"
    "  --dsi-enhanced / --no-dsi-enhanced  Run a DSi-enhanced game card as a DSi\n"
    "                  (emu.dsi_enhanced; needs the DSi BIOS pair, and runs heavier: the DSi's CPU is\n"
    "                  twice as fast). Off, such a card runs as the DS game it also is\n"
    "  --ds-mode       run a title that works on both consoles (hybrid homebrew) as a DS\n"
    "  --dsi-mode      Boot a DSi from its NAND (boot2, then the DSi Launcher)\n"
    "                  instead of the DS menu. Needs the DSi BIOS pair (--bios9i F --bios7i F, or\n"
    "                  paths.bios9i/bios7i), a NAND dump with its nocash footer (--dsi-nand F, or\n"
    "                  paths.dsi_nand), --bios9/--bios7 as usual, and the DSi's firmware (--firmware,\n"
    "                  or paths.dsi_firmware for every DSi session).\n"
    "                  The NAND is opened read-only; what a session changes is kept as files and put\n"
    "                  back at the next boot: title saves as <GAMECODE>.pub/.prv/.bnr (paths.saves,\n"
    "                  else beside the dump), system settings in <nand>.ovr, photos in <nand>.photos/.\n"
    "                  --dsi-hide-installed (emu.dsi_hide_installed) hides the dump's own DSiWare.\n"
    "                  A DSiWare .nds/.cia given with it is installed into the session (never the dump)\n"
    "                  unless the NAND has it, and starts straight away (--dsi-menu: boot to the DSi\n"
    "                  Menu with it instead). It needs its signed DSi TMD: embedded in the CIA, cached\n"
    "                  beside the saves, downloaded from Nintendo's update CDN (not with --dsi-offline),\n"
    "                  or --dsi-tmd F (default <game>.tmd). With no title, the loader card is in the\n"
    "                  slot as on the DS menu: launching it raises the game list, and a DS game picked\n"
    "                  from it runs on a DS.\n"
    "                  DSiWare without a NAND: a .nds/.dsi/.cia named without --dsi-mode (or with it\n"
    "                  but no --dsi-nand), or picked from the game list (marked [DSi]), runs with only\n"
    "                  the DSi BIOS pair. The launcher's hand-off is emulated, the DSi settings come\n"
    "                  from [user], saves go to paths.saves (else beside the game), and the system font\n"
    "                  is DSperate's own (Noto Sans, WenQuanYi Micro Hei; --dsi-font F or paths.dsi_font\n"
    "                  for a console's /sys/TWLFontTable.dat). When the title leaves (a soft reset), the\n"
    "                  session ends.\n"
    "                  --dsi-sd DIR (paths.dsi_sd) puts a host folder in the DSi's SD card slot; what\n"
    "                  the DSi adds, changes or removes on the card is written back to the folder.\n"
    "  --scale N       window scale (default 2)\n"
    "  --fullscreen    start fullscreen\n"
    "  --lite          the Lite profile (ui.profile = lite): the console and little else. No save states,\n"
    "                  cheats, screenshots, fast forward, frameskip, panel effects, achievements or\n"
    "                  hotkeys, and the menus without them; the pause menu stays unless ui.pause_menu\n"
    "                  = false. Their settings read as off whatever the files say\n"
#if DSPERATE_PI4
    "  --layout L      vertical (default) | horizontal | single | pip | dominant_v | dominant_h | side\n"
#else
    "  --layout L      vertical (default) | horizontal | single | pip | dominant_v | dominant_h\n"
#endif
    "  --screen S      top (default) or bottom: the screen shown alone, large or dominant\n"
    "  --screen-gap N  pixels between the two screens in the stacked, side-by-side and dominant layouts\n"
    "                  (video.screen_gap; any whole number, a negative one overlaps them; auto pushes\n"
    "                  the screens to the edges when the panel leaves room along the pair)\n"
    "  --pip-alpha X   opacity of the PiP inset at rest, 0..1 (default 1; it comes up to opaque\n"
    "                  while the bottom screen is touched)\n"
    "  --dominant-ratio R  the dominant layouts' secondary, relative to the dominant screen: auto\n"
    "                  (default: the dominant screen takes the largest whole scale that leaves the\n"
    "                  secondary at least --dominant-threshold of it, and the secondary the room left)\n"
    "                  or a ratio such as 0.5\n"
    "  --dominant-threshold T  the smallest secondary auto accepts, 0.1..0.99 (default 0.25)\n"
    "  --no-small-screen-fx  the smaller screen of pip and dominant layouts plain: no grid, seams,\n"
    "                  bilinear or chunky (video.small_screen_fx; --small-screen-fx turns them back on)\n"
    "  --integer-scale [M]  whole panel pixels per DS pixel: under (default when bare; the largest\n"
    "                  that fits, letterboxed) | over (the smallest that covers, cropped, keeping the\n"
    "                  edge between the screens) | off\n"
    "  --dual-window   one window per video display, one DS screen each (dual-panel\n"
    "                  handhelds; also what direct scanout needs on them)\n"
    "  --linear        bilinear scaling instead of nearest (takes precedence over the grid, seams\n"
    "                  and chunky)\n"
    "  --lcd-grid S    LCD pixel grid: one dark seam per DS pixel, strength 0 (off, default) .. 1\n"
    "                  (black)\n"
    "  --colour P      colour correction (video.colour): off (default) | nds (DS Phat) | nds_lite\n"
    "  --seam S        dark (default): the LCD grid, dimmed by --lcd-grid | blend: box-filter seams\n"
    "                  (sharp-shimmerless): the one panel pixel/row that straddles two DS pixels is their\n"
    "                  area-weighted blend, all others crisp | blend_linear: the same in linear light\n"
    "  --chunky [M]    draw blocks of DS pixels as one flat cell (size: --chunky-cell; with the grid,\n"
    "                  one seam per cell): lower resolution, for panels at fractional scales.\n"
    "                  M: mean (default; the area-weighted box) | extreme (the mean, unless the\n"
    "                  darkest or brightest pixel stands more than --chunky-threshold N (0..255,\n"
    "                  default 180) from it) | mode (dominant colour, mean when all differ) |\n"
    "                  tl (top-left pixel) | min | max\n"
    "  --chunky-cell C panel pixels per chunky cell: auto (default; the smallest of 4..16 that divides the\n"
    "                  screen, 4 on a 640x480 panel = 160x120 cells) | pair (2x2 DS pixels) | N (N, or\n"
    "                  the nearest smaller size, that divides the screen)\n"
    "  --sink S        where frames go: auto (the default: the best this device has) | disp (the\n"
    "                  display engine's scaler layer, Miyoo A30 class) | fbdev (/dev/fb0, the H700\n"
    "                  handhelds' mali-fbdev SDL2) | kms (page flips) | dmabuf (Wayland zero-copy) |\n"
    "                  surface (SDL's window surface) | renderer (SDL_Renderer). One that won't open\n"
    "                  falls back to the renderer. video.sink. --disp / --fbdev are --sink disp / fbdev\n"
    "  --gpu-present / --no-gpu-present  scale and lay out the picture off the CPU, into the\n"
    "                  scanout buffer, in a Vulkan render pass (video.gpu_present; on by default)\n"
    "  --preload-rom / --no-preload-rom  read the whole ROM into memory at load, or page it in as\n"
    "                  the game reads it (cart.preload = auto | true | false; auto preloads a ROM on a\n"
    "                  network share that fits in memory, where a page read mid-frame is a round trip)\n"
    "  --no-audio      run without sound\n"
    "  --volume N      0..100\n"
    "  --hw-audio      the console's own output stage (audio.hw_filter): a DS's 10 bits and nothing\n"
    "                  above 16.4 kHz, or a DSi's codec filter (flat to 0.45 fs); --no-hw-audio: off\n"
    "  --audio-buffer X  how much sound is held ahead: auto (the default) or milliseconds;\n"
    "                  audio.buffer_size. Lower is less delay and less slack before a\n"
    "                  late frame is heard as a gap\n"
    "  --no-mic        do not open the microphone (M still fakes one)\n"
    "  --no-vsync      present without waiting for the display refresh\n"
    "  --interp        interpreter instead of the recompiler\n"
    "  --timing M      CPU cycle model: fast (default: constant memory and jump costs, much cheaper)\n"
    "                  | exact (melonDS's per-access model) | turbo (fast, the ARM9 charged less than\n"
    "                  the console's: smoother where a game drops frames, may break others); emu.timing\n"
    "  --aa / --no-aa  3D anti-aliasing (video.aa, off by default): the DS's own edge blend on the\n"
    "                  CPU raster; on the GPU raster 4x MSAA under Vulkan, an edge blend under OpenGL ES\n"
    "  --aa-ds         video.aa = ds: as --aa, with the Vulkan raster's the DS's edge blend at 1x too\n"
    "                  (where the game turns it on, an edge pixel blended with the one across the edge)\n"
    "  --gpu3d / --no-gpu3d  the 3D layer drawn on the GPU (video.gpu3d, off by default): Vulkan,\n"
    "                  else OpenGL ES 3.1; the CPU raster where neither works\n"
    "  --gpu3d-scale N the GPU raster's 3D at N times the DS's resolution, 1 to 4 by halves (1.5, 2.5 ...;\n"
    "                  video.gpu3d_scale): Vulkan raster with the Vulkan present only, and no finer\n"
    "                  than the view shows\n"
    "  --frameskip N   skip drawing up to N frames in N+1 (0 = off); emu.frameskip. Skipping runs\n"
    "                  in whole display periods, so on a game that drives its screens on\n"
    "                  alternate frames the limit counts pairs (DS_DEBUG_SKIP=1 shows the period)\n"
    "  --frameskip-mode M  adaptive (default; skip only while the emulator is behind, up to N)\n"
    "                  | fixed (always skip N of every N+1)\n"
    "  --frameskip-capture / --no-frameskip-capture  skip frames that display-capture too\n"
    "                  (on by default; INEXACT: the captured VRAM holds the last drawn frame). Off is\n"
    "                  exact, but a game that captures every frame -- Pokemon B/W, Golden Sun -- then\n"
    "                  skips nothing, so frameskip does nothing at all on it; emu.frameskip_capture\n"
    "  --limiter HZ    the rate the emulator is held to: auto (the console's own 59.8261 Hz, the\n"
    "                  default and the speed a game was written for), 30, 60 (what a player means\n"
    "                  by 60 fps: 0.29 % fast, and in step with a 60 Hz panel), 120, 144, 240, or\n"
    "                  off. emu.limiter\n"
    "  --speed N       run at N percent of that rate (25..400); emu.speed\n"
    "  --pacing M      how the wait for the next frame is spent: auto (default) | sleep | busy.\n"
    "                  A frequency governor that decides by polling how busy the last few\n"
    "                  milliseconds looked reads that sleep as an idle machine and clocks down\n"
    "                  under the emulator (ondemand on ROCKNIX: 4-6x the missed frames and ~20x\n"
    "                  the audio gaps). busy holds the core to the deadline instead, at the price\n"
    "                  of a core that never idles; auto does that only where such a governor is in\n"
    "                  charge. Nothing here changes a system setting. emu.pacing\n"
    "  --frames N      quit after N frames (for repeatable measurements)\n"
    "  --stats-from N  leave the first N frames out of the frame statistics (DS_FRAME_STATS)\n"
    "  --record F      write the played inputs to F (one record per frame)\n"
    "  --replay F      play the inputs in F instead of the controls; quits at its end\n"
    "  --replay-then-play  at the end of the --replay the controls take over instead of the run\n"
    "                  ending (the save stays read-only and the clock frozen, as for the replay)\n"
    "  --rtc-host      run the clock from this machine even under --replay (INEXACT: a game\n"
    "                  that reads the date no longer replays the same, but the firmware's own\n"
    "                  menu needs a real clock to appear at all)\n"
    "  --netplay       local wireless with whoever is on the LAN: join a session heard within\n"
    "                  2.5 s, else host one (melonDS's LAN protocol; a melonDS can be the other end).\n"
    "                  The menu's NETWORK FEATURES row and net.mode do the same without a flag.\n"
    "  --lan-host NAME host a local-wireless session as NAME; --lan-join ADDR joins the one at ADDR;\n"
    "                  --lan-name NAME is our player name (default: the console's nickname)\n"
    "  --internet      the game reaches the real network through the emulated access point, over a\n"
    "                  user-mode TCP/IP stack (no privileges, works on wlan0). Not with local wireless\n"
    "  --dns WHERE     where the game looks up its servers: wiimmfi (the default: Nintendo's own\n"
    "                  servers were switched off in 2014), wiilink (another revival, 5.161.56.11),\n"
    "                  host (this machine's resolver), or an address\n"
    "  --load-state F  start from a save state instead of booting the game\n"
    "  --autosave-png F  with emu.autosave, write a PNG of both screens to F beside the auto state\n"
#if DSPERATE_CHEEVOS
    "  --cheevos         RetroAchievements for this run (Casual mode; needs a sign-in)\n"
    "  --no-cheevos      off for this run, whatever the config says\n"
    "  --cheevos-token F  sign in with the token in F instead of a stored sign-in (the format a\n"
    "                  CFW's PPSSPP helper writes: the token alone, with the account name coming\n"
    "                  from cheevos.username or --cheevos-user). Implies --cheevos\n"
    "  --cheevos-user U  the account that token signs in as, instead of cheevos.username\n"
#endif
    "  --autoload      start from the auto slot (emu.autosave's state) when there is one\n"
    "  --no-autoload   ignore it for this run, whatever emu.autoload says\n"
    "  --saves DIR     battery saves go in DIR (paths.saves; default beside the ROM). A game's\n"
    "                  <rom>.dsv (DraStic) or <rom>.srm (RetroArch) there or beside the ROM is\n"
    "                  used as found; with more than one, the game asks (emu.save_file)\n"
    "  --states DIR    save states and the auto slot go in DIR (paths.states; default beside the ROM)\n"
    "  --save F        battery save to start from, instead of <rom>.sav\n"
    "                  (a --replay never writes the save back, so a scene repeats)\n"
    "  --gba-rom F     the GBA game F in slot 2 for this run, without asking (slot2.gba)\n"
    "  --rumble-pak    the Rumble Pak in slot 2, whatever the controller (slot2.rumble = on)\n"
    "  --no-slot2      slot 2 empty: no GBA game, no prompt, no Rumble Pak\n"
    "  --clear-cache   delete every unpacked zipped game (the .dsperate directories beside the\n"
    "                  games and paths.cache) except the one being launched, and the compiled\n"
    "                  Vulkan pipelines (vk_pipelines.bin in paths.cache, else ~/.cache/dsperate),\n"
    "                  then run as usual\n";

std::string rom_dir_of(const std::string& rom) {
  const size_t slash = rom.find_last_of('/');
  return slash == std::string::npos ? "." : rom.substr(0, slash);
}

std::string rom_stem(const std::string& rom) {
  const size_t dot = rom.find_last_of('.');
  const size_t slash = rom.find_last_of('/');
  if (dot == std::string::npos || (slash != std::string::npos && dot < slash)) return rom;
  return rom.substr(0, dot);
}
std::string base_name(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}
// Lower-cased extension, "" if none.
std::string rom_ext(const std::string& rom) {
  const std::string stem = rom_stem(rom);
  std::string ext = rom.substr(stem.size());
  for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return ext;
}

// A CIA, loose or inside a zip; read_dsiware unwraps it to the SRL the DSi slot takes.
bool is_cia_container(const std::string& rom) {
  const std::string ext = rom_ext(rom);
  if (ext == ".cia") return true;
  return ext == ".zip" && ds::io::zip_holds_cia(rom);
}

// Four-letter game code from a plain .nds header (offset 0x0C), read before
// cfg setup. Zips aren't peeked; they fall back to filename config, merged by code later.
bool peek_game_code(const std::string& rom, char out[4]) {
  if (rom_ext(rom) != ".nds") return false;
  FILE* f = std::fopen(rom.c_str(), "rb");
  if (!f) return false;
  char code[4] = {};
  const bool ok = std::fseek(f, 0x0C, SEEK_SET) == 0 && std::fread(code, 1, 4, f) == 4;
  std::fclose(f);
  // Must be four printable characters.
  for (int i = 0; ok && i < 4; ++i)
    if (code[i] < 0x20 || code[i] >= 0x7f) return false;
  if (!ok) return false;
  std::memcpy(out, code, 4);
  return true;
}

std::string save_path(const std::string& rom, const std::string& dir) {
  return dir.empty() ? rom_stem(rom) + ".sav" : dir + "/" + base_name(rom_stem(rom)) + ".sav";
}

// The battery save's file, and the GBA game's, are chosen when the game
// starts (save_file.h): emu.save_file / slot2.gba_save_file, else the one
// file there is, else the player picks.
std::string strip_ext(const std::string& p) { return p.substr(0, p.size() - 4); }

// video.aa: false / true / ds. On the GPU raster true is 4x MSAA and ds the
// DS's own edge blend at 1x (MSAA above it); the CPU raster shows the
// hardware's blend for both. The older mode words still read: accurate /
// enhanced / smooth as on, off as off.
bool aa_ds(const std::string& v) { return v == "ds"; }
bool aa_on(const std::string& v) {
  return v == "true" || v == "1" || v == "yes" || v == "on" || v == "accurate" || v == "enhanced" || v == "smooth" || aa_ds(v);
}
void apply_aa(NDS& nds, const std::string& v) { nds.gpu3d.renderer().set_aa(aa_on(v), aa_ds(v)); }
void apply_colour(NDS& nds, const std::string& v) {
  ds::gpu::ColourProfile p;
  if (!ds::gpu::parse_colour_profile(v, p)) std::fprintf(stderr, "video.colour: unknown profile '%s' (off | nds | nds_lite), off\n", v.c_str());
  nds.gpu.set_colour_profile(p);
}

// A scale setting (1, 1.5 ... 4) in half units, 2 to 8.
ds::u32 scale2_of(double x) { return static_cast<ds::u32>(std::clamp(static_cast<int>(x * 2.0 + 0.25), 2, 8)); }

// video.gpu3d_scale as the raster should run now, in half units: the setting,
// but 1x where the windows cannot merge the raster's image (anything but the
// Vulkan present, or chunky cells made at the source: the CPU composite then
// shows the 1x record and a finer image would be drawn for nothing), and no
// finer than the half step at or above the largest view (a 640x480 view takes
// 2.5x, its own size; 1024x768 4x).
ds::u32 gpu3d_scale2_now(ds::u32 setting2, const ds::sdl::Display& d1, const ds::sdl::Display& d2, bool dual) {
  const char* const e = std::getenv("DS_GPU3D_SCALE");   // overrides the setting, and is not held to the views' size (measurements; the merge's downsample)
  if (e) setting2 = scale2_of(std::atof(e));
  if (setting2 <= 2 || !d1.merge3d_ok() || (dual && !d2.merge3d_ok())) return 2;
  const int view2 = e ? 8 : std::max(d1.max_view_scale2(), dual ? d2.max_view_scale2() : 2);
  return std::min<ds::u32>(setting2, static_cast<ds::u32>(view2));
}

// What the last write of a save or a state could not do, for the frame
// loop's toast: the player must not go on believing the game is saved.
std::string g_save_failed;

// False when the save file is there and could not be read: the game must not
// start, or its first write would replace a save nobody has seen.
// The DSi cameras' still: emu.dsi_camera_image, a file name in
// paths.dsi_photos (or a path of its own); none, or one that will not
// decode, is the colour bars.
std::string camera_image_path(const ds::sdl::Config& cfg) {
  const std::string name = cfg.str("emu.dsi_camera_image");
  if (name.empty()) return "";
  const std::string dir = cfg.str("paths.dsi_photos");
  return name.find('/') != std::string::npos || dir.empty() ? name : dir + "/" + name;
}
void apply_camera_image(NDS& nds, const ds::sdl::Config& cfg) {
  const ds::sdl::OffRealtime off_rt;   // a decode is a file read and some milliseconds of work
  std::string err;
  if (!ds::frontend::set_camera_image(nds, camera_image_path(cfg), err)) std::fprintf(stderr, "camera: %s; showing the colour bars\n", err.c_str());
}
// The pictures in paths.dsi_photos, by name, for the menu's row.
std::vector<std::string> camera_images(const ds::sdl::Config& cfg) {
  std::vector<std::string> names;
  const std::string dir = cfg.str("paths.dsi_photos");
  std::error_code ec;
  if (dir.empty()) return names;
  for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    if (!it->is_regular_file(ec)) continue;
    std::string ext = it->path().extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp") names.push_back(it->path().filename().string());
  }
  std::sort(names.begin(), names.end());
  return names;
}

// DeSmuME ends a .dsv with a 122-byte footer: a line of text, the chip's
// parameters, a version and a cookie, and DraStic writes it too. The save
// loaded from such a file is written back with it, so the other emulator goes
// on reading the file; a .dsv without one stays bare. Empty for any other save.
std::vector<u8> g_dsv_footer;
constexpr size_t kDsvFooter = 122;

bool load_save(NDS& nds, const std::string& path) {
  const ds::sdl::OffRealtime off_rt;
  g_dsv_footer.clear();
  if (!nds.cart) return true;
  std::vector<u8> data;
  std::string read_err;
  // A read cut short is not a save of another size: nothing is loaded, and no .bak is made from the part read.
  switch (ds::sdl::read_save_file(path, data, read_err)) {
    case ds::sdl::ReadResult::Missing:
      if (!nds.cart->save_type_listed()) VLOG("save: game code not in the save list; the chip is detected on first use\n");
      return true;
    case ds::sdl::ReadResult::Error: std::fprintf(stderr, "save: %s\n", read_err.c_str()); return false;
    case ds::sdl::ReadResult::Ok: break;
  }
  // RetroArch reads a bare .srm whatever its compression setting, so it is written back bare.
  if (ds::sdl::is_rzip_file(path)) std::fprintf(stderr, "save: %s is RetroArch-compressed; it is written back uncompressed, which RetroArch reads\n", path.c_str());
  const ds::cart::Cart::SaveLoad r = nds.cart->load_save(data.data(), data.size());
  if (data.size() >= kDsvFooter && !std::memcmp(data.data() + data.size() - 16, "|-DESMUME SAVE-|", 16)) {
    g_dsv_footer.assign(data.end() - kDsvFooter, data.end());
    // The image will be written at the chip's size: the footer's three size
    // fields (the data's, the padded one's, the memory's) say the same.
    if (!r.fitted && r.chip_bytes) for (size_t at : {size_t{82}, size_t{86}, size_t{98}}) std::memcpy(&g_dsv_footer[at], &r.chip_bytes, 4);
  }
  if (r.fitted) { VLOG("save: loaded %zu bytes from %s\n", data.size(), path.c_str()); return true; }
  // First write resizes to the chip's size, which would cut off/pad the
  // player's original: keep it as .bak.
  const std::string bak = path + ".bak";
  if (r.chip_bytes) std::fprintf(stderr, "save: %s is %zu bytes but the game's save chip holds %u; the original is kept as %s\n", path.c_str(), data.size(), r.chip_bytes, bak.c_str());
  else std::fprintf(stderr, "save: %s is %zu bytes, a size no save chip has; ignored, the original is kept as %s\n", path.c_str(), data.size(), bak.c_str());
  if (FILE* e = std::fopen(bak.c_str(), "rb")) { std::fclose(e); return true; }   // earlier original wins
  std::string err;
  if (!ds::write_file_atomic(bak, data.data(), data.size(), err)) std::fprintf(stderr, "save: %s\n", err.c_str());
  return true;
}

// The save file a state load left behind the game: kept under this name when
// the game's next write replaces it (one deep; the newest replaced file wins).
std::string prestate_bak(const std::string& path) { return path + ".prestate.bak"; }

// Dirty stays set on a failure, so the next flush tries again.
void write_save(NDS& nds, const std::string& path) {
  if (!nds.cart || nds.cart->sram().empty()) return;
  const bool keep = nds.cart->sram_from_state();
  std::string err;
  const std::vector<u8>& sram = nds.cart->sram();
  std::vector<u8> with_footer;
  if (!g_dsv_footer.empty()) {
    with_footer.reserve(sram.size() + g_dsv_footer.size());
    with_footer.assign(sram.begin(), sram.end());
    with_footer.insert(with_footer.end(), g_dsv_footer.begin(), g_dsv_footer.end());
  }
  const std::vector<u8>& out = g_dsv_footer.empty() ? sram : with_footer;
  if (!ds::write_file_atomic(path, out.data(), out.size(), err, keep ? prestate_bak(path) : std::string())) {
    std::fprintf(stderr, "save: %s\n", err.c_str());
    g_save_failed = "GAME SAVE NOT WRITTEN";
    return;
  }
  if (keep) std::fprintf(stderr, "save: the game wrote its save after a state was loaded; the file it replaced is kept as %s\n", prestate_bak(path).c_str());
  nds.cart->clear_sram_from_state();
  nds.cart->clear_sram_dirty();
}

// Slot 2. slot2.gba as a path: a bare file name lives in paths.gba_games;
// empty or "none" is no game.
std::string gba_path(const ds::sdl::Config& cfg) {
  const std::string v = cfg.str("slot2.gba");
  if (v.empty() || v == "none") return "";
  const std::string dir = cfg.str("paths.gba_games");
  return v.find('/') != std::string::npos || dir.empty() ? v : dir + "/" + v;
}
// How a picked game is remembered: by file name when it is in paths.gba_games,
// so the folder can move without the per-game files going stale.
std::string gba_setting(const std::string& path, const ds::sdl::Config& cfg) {
  const std::string dir = cfg.str("paths.gba_games");
  return !dir.empty() && rom_dir_of(path) == dir ? base_name(path) : path;
}
std::string gba_save_path(const std::string& gba, const ds::sdl::Config& cfg) { return save_path(gba, cfg.str("paths.gba_saves")); }

// The GBA games in paths.gba_games that the DS game in slot 1 reads, by
// name; empty for a game that reads none.
std::vector<ds::sdl::Menu::GameEntry> gba_offers(const NDS& nds, const ds::sdl::Config& cfg) {
  std::vector<ds::sdl::Menu::GameEntry> out;
  const std::string dir = cfg.str("paths.gba_games");
  const ds::slot2::Linkage* link = nds.cart && !nds.dsi ? ds::slot2::linkage_for(nds.cart->header().game_code) : nullptr;
  if (!link || dir.empty()) return out;
  DIR* d = opendir(dir.c_str());
  if (!d) { std::fprintf(stderr, "slot2: cannot read %s\n", dir.c_str()); return out; }
  while (dirent* e = readdir(d)) {
    const std::string name = e->d_name;
    if (name.empty() || name[0] == '.' || rom_ext(name) != ".gba") continue;
    char code[5], title[13];
    const std::string path = dir + "/" + name;
    if (ds::slot2::peek_game(path, code, title) && ds::slot2::accepts(*link, code)) out.push_back({rom_stem(name), path});
  }
  closedir(d);
  std::sort(out.begin(), out.end(), [](const ds::sdl::Menu::GameEntry& a, const ds::sdl::Menu::GameEntry& b) { return a.title < b.title; });
  return out;
}

void write_gba_save(NDS& nds, const std::string& path) {
  ds::slot2::GameCart* g = nds.gba_cart();
  if (!g || !g->save_dirty() || path.empty()) return;
  std::string err;
  if (!ds::slot2::write_save(*g, path, err, g->save_from_state() ? prestate_bak(path) : std::string())) {
    std::fprintf(stderr, "slot2: %s\n", err.c_str());
    g_save_failed = "GBA SAVE NOT WRITTEN";
    return;
  }
  g->clear_save_from_state();
  g->clear_save_dirty();
}

// Both screens into one PNG at the layout's natural size. Reads the
// framebuffers directly (or `frames`, e.g. Gpu::raw_frame), so
// grid/chunky/seams/scaler layer are excluded.
bool write_png(NDS& nds, const std::string& path, const ds::sdl::Display::Layout& shown, const u32* const* frames = nullptr) {
  if (!ds::sdl::feat::screenshots()) return false;   // nor a state's thumbnail: there are no states either
  using Disp = ds::sdl::Display;
  int w = 0, h = 0;
  nds.gpu.resolve_split3d();   // a frame split for the present's 3D merge: the file gets the whole picture
  Disp::Layout layout = shown;
  layout.gap = 0; layout.gap_auto = false;   // screen_gap is a panel distance, not part of the game's picture
  Disp::natural_size(layout, 1.0, w, h);
  Disp::View views[Disp::SCREENS];
  Disp::place(layout, w, h, views);
  std::vector<u8> rgba(static_cast<size_t>(w) * h * 4, 0);
  for (int i = 0; i < Disp::SCREENS; ++i) {
    const Disp::View& v = views[i];
    if (!v.shown || v.rect.w <= 0 || v.rect.h <= 0) continue;
    const u32* fb = frames ? frames[v.screen] : nds.gpu.framebuffer(v.screen);
    // Inset at its resting opacity (the touch ramp is live-only).
    const u32 alpha = v.direct ? 255 : static_cast<u32>(std::clamp(layout.pip_alpha, 0.0, 1.0) * 255.0 + 0.5);
    for (int y = 0; y < v.rect.h; ++y) {
      const int dy = v.rect.y + y;
      if (dy < 0 || dy >= h) continue;
      const int sy = static_cast<int>(static_cast<long>(y) * ds::SCREEN_H / v.rect.h);
      u8* dst = rgba.data() + (static_cast<size_t>(dy) * w + v.rect.x) * 4;
      for (int x = 0; x < v.rect.w; ++x) {
        const int dx = v.rect.x + x;
        if (dx < 0 || dx >= w) continue;
        const int sx = static_cast<int>(static_cast<long>(x) * ds::SCREEN_W / v.rect.w);
        u32 c = fb[sy * ds::SCREEN_W + sx];    // ARGB8888
        if (alpha < 255) {
          u32 under = (static_cast<u32>(dst[x * 4 + 0]) << 16) | (static_cast<u32>(dst[x * 4 + 1]) << 8) | dst[x * 4 + 2];
          Disp::blend_row(&under, &c, 1, alpha);
          c = under;
        }
        dst[x * 4 + 0] = (c >> 16) & 0xFF;
        dst[x * 4 + 1] = (c >> 8) & 0xFF;
        dst[x * 4 + 2] = c & 0xFF;
        dst[x * 4 + 3] = 0xFF;
      }
    }
  }
  size_t len = 0;
  void* png = tdefl_write_image_to_png_file_in_memory_ex(rgba.data(), w, h, 4, &len, 6 /* zlib default level */, MZ_FALSE);
  if (!png) { std::fprintf(stderr, "png: cannot encode\n"); return false; }
  const std::string tmp = path + ".tmp";
  FILE* f = std::fopen(tmp.c_str(), "wb");
  const bool ok = f && std::fwrite(png, 1, len, f) == len;
  if (f) std::fclose(f);
  std::free(png);   // miniz allocates with plain malloc (MZ_MALLOC is not overridden)
  if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) { std::fprintf(stderr, "png: cannot write %s\n", path.c_str()); std::remove(tmp.c_str()); return false; }
  return true;
}

std::string code_key(const NDS& nds);

// <GAMECODE>-<timestamp>.png in paths.screenshots (states dir unless set).
bool screenshot(NDS& nds, const std::string& dir, const ds::sdl::Display::Layout& layout, const u32* const* frames = nullptr) {
  ::mkdir(dir.c_str(), 0755);
  char stamp[32];
  const std::time_t now = std::time(nullptr);
  std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&now));
  const std::string path = dir + "/" + code_key(nds) + "-" + stamp + ".png";
  const bool ok = write_png(nds, path, layout, frames);
  if (ok) std::fprintf(stderr, "screenshot: %s\n", path.c_str());
  return ok;
}

// The game code as part of a file name: the header's four bytes are the
// file's word, so anything but a printable character (and '/') becomes '_',
// as Config::game_path_code does.
std::string code_key(const NDS& nds) {
  if (!nds.cart) return "NONE";
  std::string c;
  for (int i = 0; i < 4; ++i) { const char ch = nds.cart->header().game_code[i]; c += (ch >= 0x20 && ch < 0x7f && ch != '/') ? ch : '_'; }
  return c;
}

// The ROM image a state file was made with (NDS::save_state's HEAD: magic,
// version, "HEAD", length, game code, identity). False: not a state.
bool peek_state_ident(const std::string& path, u64& ident) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  u8 h[28];
  const bool ok = std::fread(h, 1, sizeof h, f) == sizeof h && !std::memcmp(h, "DSST", 4) && !std::memcmp(h + 8, "HEAD", 4);
  std::fclose(f);
  if (ok) std::memcpy(&ident, h + 20, 8);
  return ok;
}

// A quick fingerprint of a ROM image's contents, for telling apart images
// whose headers and sizes agree (most hacks): the header and secure area,
// the file tables (a hack that grows a file moves the ones behind it), and
// 256 pages spread over the image. About 2 MB read, whatever the ROM's size.
u64 quick_rom_hash(const NDS& nds) {
  const ds::cart::Cart& c = *nds.cart;
  const u32 size = c.rom_size();
  u64 h = 1469598103934665603ull ^ size;
  std::vector<u8> buf(0x8000);
  const auto mix = [&](u32 off, u32 n) {
    if (off >= size) return;
    n = std::min(n, size - off);
    for (u32 done = 0; done < n;) {
      const u32 take = std::min<u32>(n - done, static_cast<u32>(buf.size()));
      std::fill(buf.begin(), buf.end(), 0);
      c.rom_read(off + done, buf.data(), take);
      for (u32 i = 0; i < take; i += 8) { u64 w; std::memcpy(&w, &buf[i], 8); h = (h ^ w) * 1099511628211ull; }
      done += take;
    }
  };
  mix(0, 0x8000);
  mix(c.header().fat_offset, std::min<u32>(c.header().fat_size, 512u << 10));
  mix(c.header().fnt_offset, std::min<u32>(c.header().fnt_size, 512u << 10));
  for (u32 i = 0; i < 256; ++i) mix(static_cast<u32>(static_cast<u64>(size) * i / 256) & ~0xFFFu, 0x1000);
  return h;
}

// What a game's state files are named by: its code, and for every ROM image
// with that code after the first one seen (a hack, another revision, homebrew
// that shares a code) a ".vN" tag, so each image has slots and an auto state
// of its own. Which image is which is kept in <CODE>.roms beside the states,
// a line an image, first seen first: the header identity a state records
// (NDS::rom_id) and the contents' fingerprint. The file is written when a
// game first has states, and the first image keeps the untagged names.
// An image is fingerprinted at launch only when its code already has states
// or a list to compare with. Set by Session::open.
std::string g_state_key = "NONE";

struct StateOwner {
  struct Image { u64 id = 0, content = 0; bool known = false; };   // known: the fingerprint was taken (not a list or state from before it)
  std::string index;            // <dir>/<CODE>.roms; empty with no cartridge
  std::vector<Image> images;
  u64 id = 0;
  bool listed = false;          // this image is in the file
} g_state_owner;

bool write_state_index(const StateOwner& o) {
  std::string text, err;
  for (const StateOwner::Image& im : o.images) {
    char line[48];
    if (im.known) std::snprintf(line, sizeof line, "%016llx %016llx\n", static_cast<unsigned long long>(im.id), static_cast<unsigned long long>(im.content));
    else std::snprintf(line, sizeof line, "%016llx\n", static_cast<unsigned long long>(im.id));
    text += line;
  }
  if (ds::write_file_atomic(o.index, text.data(), text.size(), err)) return true;
  std::fprintf(stderr, "state: %s\n", err.c_str());
  return false;
}

std::string state_key_for(const NDS& nds, const std::string& dir) {
  const std::string code = code_key(nds);
  StateOwner& o = g_state_owner;
  o = StateOwner{};
  if (!nds.cart) return code;
  o.index = dir + "/" + code + ".roms";
  o.id = nds.rom_id;
  if (FILE* f = std::fopen(o.index.c_str(), "r")) {
    char line[96];
    while (std::fgets(line, sizeof line, f) && o.images.size() < 99) {
      unsigned long long id = 0, content = 0;
      const int n = std::sscanf(line, "%llx %llx", &id, &content);
      if (n >= 1) o.images.push_back({id, content, n == 2});
    }
    std::fclose(f);
  }
  if (o.images.empty()) {
    // No list yet. The untagged states say whose they are, by header: nobody's
    // (nothing to compare with, and nothing to write until a state is made),
    // this header's (taken as this image's: states from before the
    // fingerprint cannot say more), or another's, which is then the first.
    u64 other = 0; bool ours = false, theirs = false; time_t newest = 0;
    std::vector<std::string> names = {dir + "/" + code + ".auto.dss"};
    for (int i = 0; i < 10; ++i) names.push_back(dir + "/" + code + "." + std::to_string(i) + ".dss");
    for (const std::string& n : names) {
      u64 id = 0; struct stat st;
      if (!peek_state_ident(n, id) || stat(n.c_str(), &st) != 0) continue;
      if (id == nds.rom_id) ours = true;
      else if (!theirs || st.st_mtime > newest) { theirs = true; other = id; newest = st.st_mtime; }
    }
    if (!ours && !theirs) return code;
    if (!ours) o.images.push_back({other, 0, false});
  }
  const u64 content = quick_rom_hash(nds);
  size_t at = 0;
  for (; at < o.images.size(); ++at) {
    const StateOwner::Image& im = o.images[at];
    if (im.id == nds.rom_id && (!im.known || im.content == content)) break;
  }
  const bool fresh = at == o.images.size();
  if (fresh) o.images.push_back({nds.rom_id, content, true});
  if (fresh || !o.images[at].known) {
    o.images[at].content = content; o.images[at].known = true;
    if (!write_state_index(o)) {
      // Nowhere to remember it: the shared names, as before, and say so.
      if (at) std::fprintf(stderr, "state: this ROM shares its state slots with another that has the same game code\n");
      return code;
    }
    if (fresh && at) std::fprintf(stderr, "state: another ROM image with the game code %s has states here; this one's are named %s.v%zu.*\n", code.c_str(), code.c_str(), at + 1);
  }
  o.listed = true;
  return at == 0 ? code : code + ".v" + std::to_string(at + 1);
}

// A game's first state: from here on another image with its code has
// something to be told apart from, so this one goes on the list.
void note_state_saved(const NDS& nds) {
  StateOwner& o = g_state_owner;
  if (o.listed || o.index.empty() || !nds.cart || nds.rom_id != o.id) return;
  o.images.push_back({o.id, quick_rom_hash(nds), true});
  o.listed = write_state_index(o);
  if (!o.listed) o.images.pop_back();
}

std::string state_path(NDS&, const std::string& dir, int slot) {
  return dir + "/" + g_state_key + "." + std::to_string(slot) + ".dss";
}

// ".auto" rather than a number so it can't collide with a player slot and
// refresh_slots() (walks 0..9) leaves it off the menu; reached only via --load-state.
std::string auto_state_path(NDS&, const std::string& dir) {
  return dir + "/" + g_state_key + ".auto.dss";
}

// Auto slot as the starting point when emu.autoload is set and it exists.
// Left in place: a SIGKILL can't overwrite it, a clean exit does anyway.
std::string autoload_path(NDS& nds, const std::string& dir, bool enabled) {
  // Never for cart-less boot: auto_state_path() keys on "NONE".
  if (!enabled || !nds.cart) return {};
  const std::string path = auto_state_path(nds, dir);
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return {};
  std::fclose(f);
  return path;
}

// Screen layout rides after the machine's chunks. Frontend-only chunk:
// headless never writes it, an older file just ends before it.
void write_layout_chunk(ds::state::Writer& w, const ds::sdl::Display::Layout& l) {
  w.begin("VIEW");
  w.put(static_cast<u8>(l.mode)); w.put(static_cast<u8>(l.primary)); w.put(static_cast<u8>(l.corner));
  w.put(l.pip); w.put(l.dominant);
  w.end();
}

bool read_layout_chunk(ds::state::Reader& r, ds::sdl::Display::Layout& l) {
  using Disp = ds::sdl::Display;
  if (r.at_end() || !r.begin("VIEW")) return false;
  u8 mode = 0, primary = 0, corner = 0; double pip = l.pip, dominant = l.dominant;
  r.fields(mode, primary, corner);
  if (r.more()) r.fields(pip, dominant);
  r.end();
  if (!r.ok() || mode >= static_cast<u8>(Disp::Mode::Count) || primary > 1 || corner >= static_cast<u8>(Disp::Corner::Count)) return false;
  l.mode = static_cast<Disp::Mode>(mode); l.primary = primary; l.corner = static_cast<Disp::Corner>(corner);
  l.pip = std::clamp(pip, 0.1, 0.9); l.dominant = std::clamp(dominant, 0.1, 0.99);
  return true;
}

// Achievement progress, riding after the layout. Needed since Casual mode
// allows save states, so cheevos runtime state must travel with them.
// File-scope hook (not a parameter) so no save/load call site can skip it.
struct CheevosStateHook {
  virtual ~CheevosStateHook() = default;
  // False: nothing to carry, chunk not written.
  virtual bool save(u32& game_id, std::vector<u8>& blob) = 0;
};
CheevosStateHook* g_cheevos_state = nullptr;

// A state loaded before cheevos sign-in/fetch completes is held here and
// applied once the set arrives; also covers an in-session load mid-fetch.
struct PendingCheevosState {
  bool waiting = false;      // state loaded, not yet accounted for
  u32 game_id = 0;
  std::vector<u8> blob;      // empty: state carried no progress, so reset
} g_cheevos_pending;

void write_cheevos_chunk(ds::state::Writer& w) {
  if (!g_cheevos_state) return;
  u32 game_id = 0;
  std::vector<u8> blob;
  if (!g_cheevos_state->save(game_id, blob) || blob.empty()) return;
  w.begin("CHVO");
  w.put(game_id);
  w.vec(blob);
  w.end();
}

void read_cheevos_chunk(ds::state::Reader& r) {
  // No hook check: the session doesn't exist yet at startup read time.
  // No chunk found: still reset the runtime, or it keeps counting stale progress.
  if (r.at_end() || !r.begin("CHVO")) { g_cheevos_pending = {true, 0, {}}; return; }
  u32 game_id = 0;
  std::vector<u8> blob;
  r.fields(game_id);
  r.vec(blob);
  r.end();
  if (!r.ok() || blob.empty()) { g_cheevos_pending = {true, 0, {}}; return; }
  g_cheevos_pending = {true, game_id, std::move(blob)};
}


bool save_state_file(NDS& nds, const std::string& path, const ds::sdl::Display::Layout& layout) {
  if (!ds::sdl::feat::save_states()) return false;
  const ds::sdl::OffRealtime off_rt;
  ds::state::Writer w; std::string err;
  if (!nds.save_state(w, err)) { std::fprintf(stderr, "state: cannot save: %s\n", err.c_str()); return false; }
  write_layout_chunk(w, layout);
  write_cheevos_chunk(w);
  if (!ds::write_file_atomic(path, w.data().data(), w.data().size(), err)) {
    std::fprintf(stderr, "state: %s\n", err.c_str());
    g_save_failed = "STATE NOT WRITTEN";
    return false;
  }
  std::fprintf(stderr, "state: saved %s (%zu KB)\n", path.c_str(), w.data().size() >> 10);
  note_state_saved(nds);
  return true;
}

// Set when a real state was refused (BIOS mismatch, another ROM, older
// format); not for an empty/unreadable slot. Shown on the slot row.
std::string g_state_refused;

// False if unusable: the machine is as it was (NDS::load_state puts it back
// when a load fails part way). `layout` is set only if the state carries one.
bool load_state_file(NDS& nds, const std::string& path, ds::sdl::Display::Layout& layout, bool& layout_loaded) {
  if (!ds::sdl::feat::save_states()) { layout_loaded = false; return false; }
  const ds::sdl::OffRealtime off_rt;
  layout_loaded = false;
  std::vector<u8> bytes;
  if (FILE* f = std::fopen(path.c_str(), "rb")) {
    std::fseek(f, 0, SEEK_END); const long n = std::ftell(f); std::fseek(f, 0, SEEK_SET);
    if (n > 0) { bytes.resize(static_cast<size_t>(n)); if (std::fread(bytes.data(), 1, bytes.size(), f) != bytes.size()) bytes.clear(); }
    std::fclose(f);
  }
  if (bytes.empty()) { std::fprintf(stderr, "state: no state in slot (%s)\n", path.c_str()); return false; }
  g_state_refused.clear();
  ds::state::Reader r(bytes.data(), bytes.size());
  std::string err;
  if (!nds.load_state(r, err)) {
    std::fprintf(stderr, "state: cannot load %s: %s\n", path.c_str(), err.c_str());
    g_state_refused = tr("REJECTED");
    return false;
  }
  layout_loaded = read_layout_chunk(r, layout);
  read_cheevos_chunk(r);
  std::fprintf(stderr, "state: loaded %s (frame %llu%s)\n", path.c_str(), static_cast<unsigned long long>(nds.frame_count),
               layout_loaded ? (std::string(", layout ") + ds::sdl::Display::mode_name(layout.mode)).c_str() : "");
  return true;
}

// Game library for the loader cart's picker. Row title is the filename
// without extension (the ROM header's 12-byte title is often cryptic).
// paths.dsi_games; paths.dsi_shortcuts is its old name.
std::string dsi_games_dir(const ds::sdl::Config& cfg) {
  const std::string d = cfg.str("paths.dsi_games");
  return d.empty() ? cfg.str("paths.dsi_shortcuts") : d;
}

// NAND title shortcuts: paths.dsi_games, or the games folder if unset.
std::string shortcuts_dir(const ds::sdl::Config& cfg) {
  const std::string d = dsi_games_dir(cfg);
  return d.empty() ? cfg.str("paths.games") : d;
}

// `optional`: a folder that may well not be there (a card that is not in), so nothing is said when it is not.
std::vector<ds::sdl::Menu::GameEntry> enumerate_games(const std::string& dir, bool optional = false) {
  std::vector<ds::sdl::Menu::GameEntry> games;
  if (dir.empty()) return games;
  DIR* d = opendir(dir.c_str());
  if (!d) { if (!optional) std::fprintf(stderr, "games: cannot read %s\n", dir.c_str()); return games; }
  while (dirent* e = readdir(d)) {
    const std::string name = e->d_name;
    if (name.empty() || name[0] == '.') continue;
    const size_t dot = name.find_last_of('.');
    if (dot == std::string::npos) continue;
    std::string ext = name.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (ext != "nds" && ext != "zip" && ext != "dsi" && ext != "cia") continue;
    const std::string path = dir + "/" + name;
    // NAND title shortcut: installed on paths.dsi_nand, started without the DSi Menu.
    if (ds::io::is_shortcut_name(name)) {
      games.push_back({"[DSi] " + name.substr(0, name.size() - std::strlen(ds::io::kShortcutSuffix)), path});
      continue;
    }
    const bool dsi = ds::io::file_is_dsiware(path);
    if (!dsi && ext != "nds" && ext != "zip") continue;
    games.push_back({dsi ? "[DSi] " + rom_stem(name) : rom_stem(name), path});
  }
  closedir(d);
  // Sort by name, [DSi] label aside, so DSiWare titles sit among the rest.
  auto key = [](const std::string& t) { return t.compare(0, 6, "[DSi] ") == 0 ? t.substr(6) : t; };
  std::sort(games.begin(), games.end(), [&](const ds::sdl::Menu::GameEntry& a, const ds::sdl::Menu::GameEntry& b) {
    return key(a.title) < key(b.title);
  });
  return games;
}

// Games folder plus the shortcut folder's titles when that's elsewhere.
std::vector<ds::sdl::Menu::GameEntry> enumerate_library(const ds::sdl::Config& cfg) {
  std::vector<ds::sdl::Menu::GameEntry> games = enumerate_games(cfg.str("paths.games"));
  // paths.games_extra: a second folder, such as a removable card's, listed with the first while it is
  // there. Its NDS subfolder too, which is where a card set up for another handheld keeps them.
  const std::string extra = cfg.str("paths.games_extra");
  const std::string sc = dsi_games_dir(cfg);
  const bool shortcuts_apart = !sc.empty() && sc != cfg.str("paths.games");
  if (extra.empty() && !shortcuts_apart) return games;
  if (!extra.empty() && extra != cfg.str("paths.games")) {
    const auto add = [&](const std::string& dir) {
      for (ds::sdl::Menu::GameEntry& g : enumerate_games(dir, true)) games.push_back(std::move(g));
    };
    add(extra);
    // A file system that ignores case shows the one folder under both spellings.
    struct stat up{}, lo{};
    const bool has_up = stat((extra + "/NDS").c_str(), &up) == 0, has_lo = stat((extra + "/nds").c_str(), &lo) == 0;
    if (has_up) add(extra + "/NDS");
    if (has_lo && !(has_up && up.st_ino == lo.st_ino && up.st_dev == lo.st_dev)) add(extra + "/nds");
  }
  if (shortcuts_apart)
    for (ds::sdl::Menu::GameEntry& g : enumerate_games(sc))
      if (ds::io::is_shortcut_name(g.path)) games.push_back(std::move(g));
  auto key = [](const std::string& t) { return t.compare(0, 6, "[DSi] ") == 0 ? t.substr(6) : t; };
  std::stable_sort(games.begin(), games.end(), [&](const ds::sdl::Menu::GameEntry& a, const ds::sdl::Menu::GameEntry& b) {
    return key(a.title) < key(b.title);
  });
  return games;
}


// Everything keyed to the ROM in the slot: save/states/screenshots/cheats
// paths and the per-game .ini a hotkey writes to. Boot fills this once; the
// loader cart resets the machine and re-opens it. Its one launch per run adds
// the picked game's .ini to a config that has had no game's, since a second
// merge would accumulate, not replace.
struct Session {
  std::string rom_path;         // what is in the slot
  std::string rom_dir;          // its directory: the default home for everything below
  std::string game_ini;         // per-game settings; empty when there is no cart
  std::string states_dir;       // save states (and the autosave's PNG)
  std::string shots_dir;        // manual screenshots (F9); paths.screenshots, else states_dir
  std::string sav;              // battery save: the .sav until the game starts and one is chosen
  bool sav_pinned = false;      // --save named it
  std::string gba_sav;          // the slot-2 GBA game's save; empty with no game in slot 2
  std::string cheats_on_path;   // which cheats are on, one name per line
  ds::cheat::GameCheats cheats; // the database entry for this ROM; the menu points at its groups

  // save_arg is --save: pins the battery save regardless of ROM.
  void open(NDS& nds, const ds::sdl::Config& cfg, const std::string& rom, const char* save_arg);
  void load_enabled(NDS& nds) const;
  void save_enabled(NDS& nds) const;
  // NDS::analog_patch follows pad.analog plus an enabled CPAD cheat.
  void refresh_analog(NDS& nds, const ds::sdl::Config& cfg) const;
};

void Session::open(NDS& nds, const ds::sdl::Config& cfg, const std::string& rom, const char* save_arg) {
  rom_path = rom;
  const size_t slash = rom_path.find_last_of('/');
  rom_dir = slash == std::string::npos ? "." : rom_path.substr(0, slash);
  states_dir = cfg.str("paths.states", rom_dir);
  shots_dir = cfg.str("paths.screenshots", states_dir);
  g_state_key = state_key_for(nds, states_dir);
  sav = save_arg ? std::string(save_arg) : save_path(rom_path, cfg.str("paths.saves"));
  sav_pinned = save_arg != nullptr;
  game_ini.clear();
  if (nds.cart) {
    game_ini = ds::sdl::Config::game_path_rom(rom_path);
    if (game_ini.empty()) game_ini = ds::sdl::Config::game_path_code(nds.cart->header().game_code);
  }

  // usrcheat.dat from paths.cheats, beside the ROM, or the config dir.
  cheats = ds::cheat::GameCheats{};
  nds.cheats.codes.clear();
  nds.cheats.forget_writes();
  cheats_on_path.clear();
  // Header from the loaded cart, not the file at rom_path: a zipped game's
  // file starts with the archive header, so every lookup would miss.
  u8 header[512] = {};
  if (nds.cart) nds.cart->rom_read(0, header, sizeof header);
  if (!ds::sdl::feat::cheats()) return;   // no database is opened, the analog patches' included
  std::string db = cfg.str("paths.cheats");
  // Path may name the file itself or its directory; avoid a double usrcheat.dat.
  if (!db.empty()) {
    auto ends_with_db = [](const std::string& s) {
      static const std::string tail = "usrcheat.dat";
      return s.size() >= tail.size() &&
             s.compare(s.size() - tail.size(), tail.size(), tail) == 0;
    };
    while (db.size() > 1 && (db.back() == '/' || db.back() == '\\')) db.pop_back();
    if (!ends_with_db(db)) {
      std::string joined = db + "/usrcheat.dat";
      if (FILE* f = std::fopen(joined.c_str(), "rb")) { std::fclose(f); db = joined; }
    }
  }
  if (db.empty()) {
    for (const std::string& candidate : {rom_dir + "/usrcheat.dat", ds::sdl::Config::dir() + "/usrcheat.dat"}) {
      if (FILE* f = std::fopen(candidate.c_str(), "rb")) { std::fclose(f); db = candidate; break; }
    }
  }
  if (!db.empty()) {
    std::string err;
    if (nds.cart && ds::cheat::load_for_header(db, header, cheats, err)) {
      VLOG("cheats: %s -- %zu codes in %zu groups\n", cheats.name.c_str(), cheats.codes.size(), cheats.groups.size());
      nds.cheats.codes = cheats.codes;
    } else if (!err.empty()) {
      std::fprintf(stderr, "cheats: %s\n", err.c_str());
    }
  }
  // The analog controls patches keep a database of their own, so a player's
  // usrcheat.dat stays theirs: paths.analog_cheats ("none" for no analog
  // codes), else usrcheat-analog.dat beside the ROM or in the config dir.
  // The copy built in (an empty path) covers a game that file lacks.
  std::string analog_db = cfg.str("paths.analog_cheats");
  if (analog_db.empty()) {
    for (const std::string& candidate : {rom_dir + "/usrcheat-analog.dat", ds::sdl::Config::dir() + "/usrcheat-analog.dat"}) {
      if (FILE* f = std::fopen(candidate.c_str(), "rb")) { std::fclose(f); analog_db = candidate; break; }
    }
  }
  const auto merge_analog_from = [&](const std::string& path) {
    std::string err;
    ds::cheat::GameCheats analog;
    if (!ds::cheat::load_analog_for_header(path, header, analog, err)) {
      if (!err.empty()) std::fprintf(stderr, "cheats: %s\n", err.c_str());
      return false;
    }
    if (!ds::cheat::merge_analog(cheats, std::move(analog), ds::cheat::header_checksum(header))) return false;
    VLOG("cheats: analog codes from %s -- %zu codes in all\n", path.empty() ? "the built-in database" : path.c_str(), cheats.codes.size());
    nds.cheats.codes = cheats.codes;
    return true;
  };
  if (analog_db != "none" && nds.cart) {
    const bool from_file = !analog_db.empty() && merge_analog_from(analog_db);
    if (!from_file) merge_analog_from("");
  }
  // Names, not indices: a database update renumbers; a stale name is dropped.
  if (!cheats.codes.empty())
    cheats_on_path = states_dir + "/" + code_key(nds) + ".cheats";
}

void Session::load_enabled(NDS& nds) const {
  if (cheats_on_path.empty()) return;
  FILE* f = std::fopen(cheats_on_path.c_str(), "rb");
  if (!f) return;
  // The file is the player's choice, and it replaces the database's defaults.
  for (ds::cheat::Code& c : nds.cheats.codes) c.enabled = false;
  char line[512];
  while (std::fgets(line, sizeof line, f)) {
    std::string want(line);
    while (!want.empty() && (want.back() == '\n' || want.back() == '\r')) want.pop_back();
    if (want.empty()) continue;
    for (ds::cheat::Code& c : nds.cheats.codes)
      if (!c.is_note() && c.name == want) c.enabled = true;
  }
  std::fclose(f);
  // A file can name two members of one exclusive group (written before the
  // grouping existed, or by hand).
  ds::cheat::enforce_exclusive(nds.cheats.codes, cheats.groups);
  size_t on = 0;
  for (const ds::cheat::Code& c : nds.cheats.codes) if (c.enabled) ++on;
  if (on) VLOG("cheats: %zu enabled from %s\n", on, cheats_on_path.c_str());
}

// Analog stays live only while the player wants sticks (pad.analog) and a
// CPAD patch is enabled for this game; either one alone does nothing, so an
// unpatched game never sees the 0x027FFDF0 writes.
void Session::refresh_analog(NDS& nds, const ds::sdl::Config& cfg) const {
  const bool wanted = ds::sdl::Input::analog_wanted(cfg);
  const ds::cheat::AnalogRequest req = ds::cheat::analog_request(nds.cheats.codes);
  if (req.schemes && !wanted)
    std::fprintf(stderr, "analog: \"%s\" is enabled but pad.analog = off: the sticks will not reach it\n", req.name);
  // Two schemes for one game install hooks over the same addresses; running
  // both at once corrupts controls. Exclusive cheat groups keep the bundled
  // schemes from ever being on together.
  if (req.schemes > 1)
    std::fprintf(stderr, "analog: %d CPAD codes are enabled at once; their hooks will fight. Enable exactly one.\n", req.schemes);
  const bool on = wanted && req.schemes > 0, full = on && req.nub;
  if (on != nds.analog_patch || full != nds.analog_full)
    VLOG("analog: CPAD patch %s%s\n", on ? "active" : "inactive", full ? " (nub + ZL/ZR)" : "");
  // With no feed, neither the last frame's stick values nor a state's may
  // linger where a hook (or a later re-enable) reads.
  if (!on && (nds.analog_patch || req.schemes)) ds::input::clear_analog(nds);
  nds.analog_patch = on;
  nds.analog_full = full;
  const std::string layout = cfg.str("pad.analog_layout", "auto");
  nds.analog_layout = layout == "extended" || (layout != "packed" && req.extended)
                          ? NDS::AnalogLayout::Extended
                          : NDS::AnalogLayout::Packed;
}

void Session::save_enabled(NDS& nds) const {
  if (cheats_on_path.empty()) return;
  FILE* f = std::fopen(cheats_on_path.c_str(), "wb");
  if (!f) { std::fprintf(stderr, "cheats: cannot write %s\n", cheats_on_path.c_str()); return; }
  for (const ds::cheat::Code& c : nds.cheats.codes)
    if (c.enabled && !c.is_note()) std::fprintf(f, "%s\n", c.name.c_str());
  std::fclose(f);
}

// The stick-driven pen: an outlined crosshair with a red centre, drawn over
// the bottom screen in DS pixel space and mapped onto the destination.
using CursorDst = ds::sdl::Blit;   // px/pitch/h and the DS-column map; xrun null: 1:1

// DS-sized scratch buffer, the fallback for tiers with no panel-resolution
// surface the CPU may write. ui_scale() is 2 at 256x192.
ds::sdl::Canvas ds_canvas(u32* px) {
  return ds::sdl::Canvas{px, ds::SCREEN_W, static_cast<int>(ds::SCREEN_W), static_cast<int>(ds::SCREEN_H)};
}
void draw_cursor(const CursorDst& d, int cx, int cy, int size) {
  auto fill = [&](int x, int y, u32 colour) {
    if (x < 0 || x > 255 || y < 0 || y > 191) return;
    const ds::sdl::BlitRect r = ds::sdl::blit_rect(d, x, y);
    for (u32 yy = r.y0; yy < r.y1; ++yy) for (u32 xx = r.x0; xx < r.x1; ++xx) d.px[yy * d.pitch + xx] = colour;
  };
  // `size` scales the shape: arms `size` wide, 3*size long, size x size centre.
  auto box = [&](int x0, int y0, int w, int h, u32 colour) { for (int y = y0; y < y0 + h; ++y) for (int x = x0; x < x0 + w; ++x) fill(x, y, colour); };
  const u32 outline = 0xFF000000, line = 0xFFFFFFFF, centre = 0xFFFF2020;
  if (size < 1) size = 1;
  const int arm = 3 * size, half = size / 2;          // the centre box spans [cx-half, cx-half+size)
  const int c0 = -half, c1 = -half + size;            // centre extent relative to cx/cy
  box(cx + c0 - arm - 1, cy + c0 - 1, 2 * arm + size + 2, size + 2, outline);   // horizontal bar outline
  box(cx + c0 - 1, cy + c0 - arm - 1, size + 2, 2 * arm + size + 2, outline);   // vertical bar outline
  box(cx + c0 - arm, cy + c0, 2 * arm + size, size, line);
  box(cx + c0, cy + c0 - arm, size, 2 * arm + size, line);
  box(cx + c0, cy + c0, c1 - c0, c1 - c0, centre);
}

// A small white label (3x5 font: digits, capitals, else space) on a black
// box, anchored to a canvas corner. `right` picks right edge vs left, which
// is how the slot field (top-left) and FPS counter (top-right) stay apart.
ds::sdl::Rect draw_label(const ds::sdl::Canvas& d, const char* text, bool right) {
  static const u8 digits[10][5] = {
    {7,5,5,5,7}, {2,6,2,2,7}, {7,1,7,4,7}, {7,1,7,1,7}, {5,5,7,1,1},
    {7,4,7,1,7}, {7,4,7,5,7}, {7,1,1,1,1}, {7,5,7,5,7}, {7,5,7,1,7}};
  static const u8 letters[26][5] = {
    {2,5,7,5,5}, {6,5,6,5,6}, {3,4,4,4,3}, {6,5,5,5,6}, {7,4,6,4,7}, {7,4,6,4,4}, {3,4,5,5,3},
    {5,5,7,5,5}, {7,2,2,2,7}, {1,1,1,5,2}, {5,5,6,5,5}, {4,4,4,4,7}, {5,7,7,5,5}, {6,5,5,5,5},
    {2,5,5,5,2}, {6,5,6,4,4}, {2,5,5,6,3}, {6,5,6,5,5}, {3,4,2,1,6}, {7,2,2,2,2}, {5,5,5,5,7},
    {5,5,5,5,2}, {5,5,7,7,5}, {5,5,2,5,5}, {5,5,2,2,2}, {7,1,2,4,7}};
  static const u8 blank[5] = {0,0,0,0,0};
  auto glyph = [&](char c) -> const u8* {
    if (c >= '0' && c <= '9') return digits[c - '0'];
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    if (c >= 'a' && c <= 'z') return letters[c - 'a'];
    return blank;
  };
  auto fill = [&](int x, int y, u32 colour) {
    if (x < 0 || x >= d.w || y < 0 || y >= d.h) return;
    d.px[static_cast<size_t>(y) * d.pitch + static_cast<size_t>(x)] = colour;
  };
  int n = 0; while (text[n]) ++n;
  if (n == 0) return {};
  // Same measure the menu uses.
  const int S = ds::sdl::ui_scale(d);
  const int pad = S, margin = 2 * S;
  const int w = n * 3 * S + (n - 1) * S + 2 * pad;   // glyphs, one S-wide gap between each, a border
  const int h = 5 * S + 2 * pad;
  const int X = right ? d.w - margin - w : margin;
  const int Y = margin;
  for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x) fill(X + x, Y + y, 0xFF000000);
  for (int g = 0; g < n; ++g) {
    const u8* f = glyph(text[g]);
    for (int r = 0; r < 5; ++r) for (int c = 0; c < 3; ++c)
      if ((f[r] >> (2 - c)) & 1)
        for (int y = 0; y < S; ++y) for (int x = 0; x < S; ++x)
          fill(X + pad + g * 4 * S + c * S + x, Y + pad + r * S + y, 0xFFFFFFFF);
  }
  return ds::sdl::Rect{X, Y, w, h};
}

// Slot digit or status ("STATE 3 SAVED") shown after a state hotkey.
constexpr int SLOT_OSD_FRAMES = 90;

// A launcher's SIGTERM (or Ctrl-C) ends the frame loop as the menu's quit
// does: the auto state and the battery save are written, then it exits 0.
std::atomic<int> g_signalled{0};
#if defined(_WIN32)
void on_signal(int) { g_signalled = 1; }
void take_quit_signals() { std::signal(SIGINT, on_signal); std::signal(SIGTERM, on_signal); }
#else
// Blocked in every thread (set before the first one starts, so all inherit
// it) and taken by one waiter, so a signal never lands in another thread's
// call: a present thread's flip wait or GL call cut short by EINTR.
void take_quit_signals() {
  sigset_t quit;
  sigemptyset(&quit);
  sigaddset(&quit, SIGINT);
  sigaddset(&quit, SIGTERM);
  sigaddset(&quit, SIGHUP);    // the terminal or the session going away ends the run as SIGTERM does, saves written
  sigaddset(&quit, SIGQUIT);
  pthread_sigmask(SIG_BLOCK, &quit, nullptr);
  std::signal(SIGPIPE, SIG_IGN);   // a closed stderr or socket is a failed write, not the end of the process
  std::thread([quit] {
    for (int sig = 0;;)
      if (sigwait(&quit, &sig) == 0) g_signalled = 1;
  }).detach();
}
#endif


#if DSPERATE_PI4
// video.filter_2d as FramePresenter::Params has it.
ds::u8 filter_2d_of(const std::string& v) {
  static const char* const names[] = {"off", "light", "strong", "lcd_grid", "ds_lite", "crt_pi", "crt_ultra"};
  for (ds::u8 i = 0; i < 7; ++i) if (v == names[i]) return i;
  return 0;
}

#endif
// [video] settings, re-read/re-applied from the pause menu, not just at boot.
// parse_video() is pure (no SDL); open_displays() does the set_* calls that
// must precede Display::open. The sink plan and dual-window order are
// boot-only: they can force SDL's video driver, fixed before SDL_Init.
struct VideoSetup {
  int    scale = 2;
  bool   fullscreen = false, linear = false, vsync = true, dual_window = false;
  ds::sdl::Display::IntScale int_scale = ds::sdl::Display::IntScale::Off;
  double grid_s = 0.0;      // 0..1 as configured
  u32    grid = 256;        // brightness kept on a seam, 0..256 (256 = off)
#if DSPERATE_PI4
  u8     filter_2d = 0;     // 1 light, 2 strong, 3-6 a screen's pattern
#endif
  u8     seam_blend = 0;    // 0 dark, 1 blend, 2 blend in linear light
  u8     chunky = 0;
  int    chunky_cell = -1;
  u32    chunky_thresh = 180 * 256;
  ds::sdl::Display::Layout layout;
  bool   small_screen_fx = true;   // video.small_screen_fx: effects on the smaller screen too
  std::vector<ds::sdl::Display::Mode> layout_cycle;
  bool   gpu_present = false;
  // Boot-only, see above.
  ds::frontend::Sink panel_sink = ds::frontend::Sink::Count;   // Disp/Fbdev when one owns the panel (frontend/video/select.h)
  ds::frontend::Sink want_sink = ds::frontend::Sink::Count;    // explicit video.sink among the window sinks
  int    upper_display = 0, lower_display = 1;   // dual-window: SDL display per physical panel
};

#if DSPERATE_PI4
constexpr const char* kDefaultLayoutCycle = "vertical,horizontal,single,pip,dominant_v,dominant_h,side";
#else
constexpr const char* kDefaultLayoutCycle = "vertical,horizontal,single,pip,dominant_v,dominant_h";
#endif

// "vertical, pip" -> modes in file order, duplicates kept. Unknown name
// fails the parse. `out` may come back empty; caller decides what that means.
bool parse_layout_cycle(const std::string& cyc, std::vector<ds::sdl::Display::Mode>& out) {
  using Disp = ds::sdl::Display;
  out.clear();
  for (size_t at = 0; at <= cyc.size();) {
    size_t end = cyc.find(',', at); if (end == std::string::npos) end = cyc.size();
    std::string name = cyc.substr(at, end - at);
    name.erase(0, name.find_first_not_of(' ')); name.erase(name.find_last_not_of(' ') + 1);
    Disp::Mode m;
    if (!name.empty() && !Disp::parse_mode(name, m)) { std::fprintf(stderr, "unknown layout %s in layout_cycle\n", name.c_str()); return false; }
    if (!name.empty()) out.push_back(m);
    at = end + 1;
  }
  return true;
}

std::string layout_cycle_string(const std::vector<ds::sdl::Display::Mode>& cycle) {
  std::string s;
  for (ds::sdl::Display::Mode m : cycle) { if (!s.empty()) s += ','; s += ds::sdl::Display::mode_name(m); }
  return s;
}

bool parse_video(const ds::sdl::Config& cfg, VideoSetup& vs) {
  using Disp = ds::sdl::Display;
  vs.scale = cfg.num("video.scale", 2);
  if (vs.scale < 1) vs.scale = 1;
  vs.fullscreen = cfg.flag("video.fullscreen", false);
  vs.linear = cfg.flag("video.linear", false);
  // GPU present stage, default on. Display falls back to the scanline scaler
  // without dma-buf import, and GpuPresent::open() declines without Vulkan.
  // Read here, not at boot only, so reopening for a menu change keeps it.
  {
    const std::string g = cfg.str("video.gpu_present", "true");
    // "vulkan" and "rga" are values older configs carry (the RGA present is gone): on.
    vs.gpu_present = g == "rga" || g == "vulkan" || g == "true" || g == "auto" || g == "on" || g == "1";
  }
  vs.vsync = cfg.flag("video.vsync", true);
  vs.dual_window = cfg.flag("video.dual_window", false);
  if (!Disp::parse_int_scale(cfg.str("video.integer_scale", "off"), vs.int_scale)) { std::fprintf(stderr, "integer_scale must be off, under or over\n"); return false; }
  vs.grid_s = std::min(1.0, std::max(0.0, cfg.real("video.lcd_grid", 0.0)));
  vs.grid = static_cast<u32>(std::lround((1.0 - vs.grid_s) * 256.0));
  vs.seam_blend = 0;
#if DSPERATE_PI4
  vs.filter_2d = filter_2d_of(cfg.str("video.filter_2d", "off"));
#endif
  {
    const std::string sm = cfg.str("video.seam", "dark");
    if (sm == "blend") vs.seam_blend = 1; else if (sm == "blend_linear") vs.seam_blend = 2;
    else if (sm != "dark") { std::fprintf(stderr, "unknown seam %s (dark | blend | blend_linear)\n", sm.c_str()); return false; }
    if (vs.linear && (vs.grid_s > 0.0 || vs.seam_blend || cfg.str("video.chunky", "false") != "false"))
      std::fprintf(stderr, "video.linear takes precedence over lcd_grid, seam and chunky\n");
  }
  {
    const std::string c = cfg.str("video.chunky_cell", "auto");
    if (c == "auto") vs.chunky_cell = -1; else if (c == "pair" || c == "2x") vs.chunky_cell = 0;
    else { vs.chunky_cell = std::atoi(c.c_str()); if (vs.chunky_cell < 2 || vs.chunky_cell > 64) { std::fprintf(stderr, "chunky_cell %s: auto | pair | 2..64\n", c.c_str()); return false; } }
  }
  vs.chunky_thresh = static_cast<u32>(std::min(255, std::max(0, cfg.num("video.chunky_threshold", 180)))) * 256;
  vs.chunky = 0;
  {
    const std::string c = cfg.str("video.chunky", "false");
    if (c == "tl") vs.chunky = 1; else if (c == "mean" || c == "true" || c == "1" || c == "yes" || c == "on") vs.chunky = 2;
    else if (c == "min") vs.chunky = 4; else if (c == "max") vs.chunky = 5; else if (c == "mode") vs.chunky = 3;
    else if (c == "extreme") vs.chunky = 6;
    else if (!(c == "false" || c == "0" || c == "no" || c == "off" || c.empty())) { std::fprintf(stderr, "unknown chunky %s (mean | extreme | mode | tl | min | max | false)\n", c.c_str()); return false; }
  }
  vs.layout = Disp::Layout{};
  vs.layout_cycle.clear();
  {
    const std::string l = cfg.str("video.layout", "vertical"), sc = cfg.str("video.screen", "top"), co = cfg.str("video.pip_corner", "br");
    if (!Disp::parse_mode(l, vs.layout.mode)) { std::fprintf(stderr, "unknown layout %s\n", l.c_str()); return false; }
    if (sc == "top") vs.layout.primary = 0; else if (sc == "bottom") vs.layout.primary = 1;
    else { std::fprintf(stderr, "unknown screen %s (top | bottom)\n", sc.c_str()); return false; }
    if (!Disp::parse_corner(co, vs.layout.corner)) { std::fprintf(stderr, "unknown pip_corner %s (tl | tr | bl | br)\n", co.c_str()); return false; }
    if (!parse_layout_cycle(cfg.str("video.layout_cycle", kDefaultLayoutCycle), vs.layout_cycle)) return false;
    if (vs.layout_cycle.empty()) vs.layout_cycle.push_back(vs.layout.mode);
    vs.layout.pip = std::clamp(cfg.real("video.pip_scale", 1.0 / 3.0), 0.1, 0.9);
    vs.layout.pip_alpha = std::clamp(cfg.real("video.pip_alpha", 1.0), 0.0, 1.0);
    vs.layout.gap_auto = cfg.str("video.screen_gap", "0") == "auto";   // the pair pushed to the edges
    vs.layout.gap = vs.layout.gap_auto ? 0 : cfg.num("video.screen_gap", 0);   // menu bounds it; file/CLI take anything, overlap included
    const std::string dr = cfg.str("video.dominant_ratio", "auto");
    vs.layout.dominant_auto = dr == "auto";
    if (!vs.layout.dominant_auto) {
      char* end = nullptr; const double v = std::strtod(dr.c_str(), &end);
      if (end == dr.c_str() || *end) { std::fprintf(stderr, "dominant_ratio must be a number or auto\n"); return false; }
      vs.layout.dominant = std::clamp(v, 0.1, 0.99);
    }
    vs.layout.dominant_min = std::clamp(cfg.real("video.dominant_threshold", 0.25), 0.1, 0.99);
    vs.small_screen_fx = cfg.flag("video.small_screen_fx", true);
  }
  return true;
}

// Dual-window: both windows present the same way (the frame loop hands the
// scaled targets to both or draws both). One that could not get or keep GPU
// present, e.g. a dmabuf allocation failing on a CMA pool full of page cache,
// takes the other down to scanline scaling with it. False if still mixed.
bool sync_dual_modes(ds::sdl::Display& a, ds::sdl::Display& b) {
  if (a.scaling() == b.scaling()) return true;
  (a.scaling() ? b : a).drop_gpu_present("dropped to match the other window");
  return a.scaling() == b.scaling();
}

// Split from parse_video so a settings change can close the windows and
// come back through here with new values.
bool open_displays(const VideoSetup& vs, ds::sdl::Display& display, ds::sdl::Display& display2, bool keep = false) {
  display.set_gpu_present(vs.gpu_present); display2.set_gpu_present(vs.gpu_present);
  if (vs.dual_window) {
    display.set_sinks(ds::frontend::Sink::Count, vs.want_sink); display2.set_sinks(ds::frontend::Sink::Count, vs.want_sink);
    display.set_chunky(vs.chunky != 0, vs.chunky_cell); display2.set_chunky(vs.chunky != 0, vs.chunky_cell);
    display.set_grid_strength(vs.linear ? 0.0 : vs.grid_s); display2.set_grid_strength(vs.linear ? 0.0 : vs.grid_s);
    display.set_seam_blend(vs.seam_blend); display2.set_seam_blend(vs.seam_blend);
#if DSPERATE_PI4
    display.set_filter_2d(vs.filter_2d); display2.set_filter_2d(vs.filter_2d);
#endif
    display.set_integer_scale(vs.int_scale); display2.set_integer_scale(vs.int_scale);
    if (keep) { display.set_layout(vs.layout); display2.set_layout(vs.layout); }
    else if (!display.open("DSperate", vs.scale, vs.fullscreen, vs.linear, vs.vsync, vs.layout, 0, vs.upper_display) ||
             !display2.open("DSperate (Bottom)", vs.scale, vs.fullscreen, vs.linear, vs.vsync, vs.layout, 1, vs.lower_display)) return false;
    if (!sync_dual_modes(display, display2)) { std::fprintf(stderr, "dual-window: mixed display modes\n"); return false; }
    // MAIN SCREEN picks the DS screen on the upper panel.
    display.set_only_screen(vs.layout.primary);
    display2.set_only_screen(1 - vs.layout.primary);
    return true;
  }
  display.set_chunky(vs.chunky != 0, vs.chunky_cell);
  display.set_sinks(vs.panel_sink, vs.want_sink);
  display.set_integer_scale(vs.int_scale);
  display.set_grid_strength(vs.linear ? 0.0 : vs.grid_s);
  display.set_seam_blend(vs.seam_blend);
#if DSPERATE_PI4
  display.set_filter_2d(vs.filter_2d);
#endif
  display.set_small_screen_fx(vs.small_screen_fx);
  if (!vs.linear) display.set_disp_grid(static_cast<u8>(((256 - vs.grid) * 255) / 256));
  if (keep) { display.set_layout(vs.layout); return true; }
  return display.open("DSperate", vs.scale, vs.fullscreen, vs.linear, vs.vsync, vs.layout);
}

// Controls page rows that are neither a DS button nor a hotkey.
struct Extra { const char* key_keys; const char* key_pad; const char* label; };
constexpr Extra kExtras[] = {
  {"hotkeys.modifier", "padhotkeys.modifier", N_("MODIFIER")},
  {nullptr,            "pad.stylus_button",   N_("STYLUS TAP")},
  {nullptr,            "pad.stylus_button.alt", N_("STYLUS TAP (2)")},
  {nullptr,            "pad.stylus_axis",     N_("STYLUS STICK")},
  {nullptr,            "pad.stylus_hold",     N_("STYLUS HOLD")},
  {nullptr,            "pad.stick_dpad",      N_("STICK DPAD")},
  {nullptr,            "pad.stick_face",      N_("STICK ABXY")},
  // The Guitar Grip's frets, used only while it is in slot 2.
  {"keys.grip_green",  "pad.grip_green",      N_("GRIP GREEN")},
  {"keys.grip_red",    "pad.grip_red",        N_("GRIP RED")},
  {"keys.grip_yellow", "pad.grip_yellow",     N_("GRIP YELLOW")},
  {"keys.grip_blue",   "pad.grip_blue",       N_("GRIP BLUE")},
  {"keys.strum",       "pad.strum",           N_("GRIP STRUM")},
  {nullptr,            "pad.strum.alt",       N_("GRIP STRUM (2)")},
  // Axis remap: push the control the positive direction reads (stick
  // right/down, trigger pressed); stores physical axis + inverted flag.
  {nullptr,            "pad.axis_leftx",      N_("L STICK RIGHT")},
  {nullptr,            "pad.axis_lefty",      N_("L STICK DOWN")},
  {nullptr,            "pad.axis_rightx",     N_("R STICK RIGHT")},
  {nullptr,            "pad.axis_righty",     N_("R STICK DOWN")},
  {nullptr,            "pad.axis_lefttrigger", N_("L2 AXIS")},
  {nullptr,            "pad.axis_righttrigger", N_("R2 AXIS")},
};
// Rows holding a stick rather than a single control.
bool extra_is_stick(const char* key) { return std::strcmp(key, "pad.stylus_axis") == 0 || std::strcmp(key, "pad.stick_dpad") == 0 || std::strcmp(key, "pad.stick_face") == 0; }
bool extra_is_axis_remap(const char* key) { return std::strncmp(key, "pad.axis_", 9) == 0; }
// e.g. "-righty" -> physical control + whether inverted.
std::string axis_remap_label(const std::string& v0) {
  if (v0 == "none") return tr("NONE");
  const bool inv = !v0.empty() && v0[0] == '-';
  const std::string v = !v0.empty() && (v0[0] == '-' || v0[0] == '+') ? v0.substr(1) : v0;
  std::string n = v == "leftx" ? tr("L STICK X") : v == "lefty" ? tr("L STICK Y") : v == "rightx" ? tr("R STICK X") : v == "righty" ? tr("R STICK Y")
                : v == "lefttrigger" ? "L2" : v == "righttrigger" ? "R2" : v;
  if (v == n) for (char& ch : n) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
  // TRANSLATORS: an inverted axis: {1} is the stick axis, e.g. L STICK X.
  return inv ? trf("{1} INV", {n}) : n;
}
bool extra_in_column(const Extra& e, bool pad) { return pad || e.key_keys; }
int extra_count(bool pad) {
  int n = 0;
  for (const Extra& e : kExtras) n += extra_in_column(e, pad) ? 1 : 0;
  return n;
}
const Extra& extra_at(bool pad, int j) {
  for (const Extra& e : kExtras)
    if (extra_in_column(e, pad) && j-- == 0) return e;
  return kExtras[0];   // unreachable: callers bound j by extra_count()
}
const char* extra_key(const Extra& e, bool pad) { return pad ? e.key_pad : e.key_keys; }

// Same answer Input::configure() would give, one lookup for both display and reset.
const char* extra_default(const char* key, bool pad, const ds::sdl::Config& cfg) {
  if (std::strcmp(key, "pad.stylus_button") == 0) return ds::sdl::Input::stylus_button_default();
  if (std::strcmp(key, "pad.stylus_button.alt") == 0) return "none";   // second binding has no default
  if (std::strcmp(key, "pad.stylus_axis") == 0)   return ds::sdl::Input::stylus_axis_default(cfg);
  if (std::strcmp(key, "pad.stylus_hold") == 0) {
    // pad.stylus_dpad is the old name, and still configures it while unset.
    static std::string old;
    old = cfg.str("pad.stylus_dpad", ds::sdl::Input::stylus_hold_default());
    return old.c_str();
  }
  if (std::strcmp(key, "pad.stick_face") == 0)    return ds::sdl::Input::stick_face_default();
  if (std::strcmp(key, "pad.stick_dpad") == 0)    return ds::sdl::Input::stick_dpad_default();
  if (std::strcmp(key, "keys.strum") == 0) return ds::sdl::Input::strum_key_default();
  if (std::strcmp(key, "pad.strum") == 0) return ds::sdl::Input::strum_pad_default(0);
  if (std::strcmp(key, "pad.strum.alt") == 0) return ds::sdl::Input::strum_pad_default(1);
  for (int i = 0; i < 4; ++i)
    if (std::strcmp(std::strchr(key, '.') + 1, ds::sdl::Input::fret_name(i)) == 0)
      return pad ? ds::sdl::Input::fret_pad_default(i) : ds::sdl::Input::fret_key_default(i);
  if (extra_is_axis_remap(key))
    for (int i = 0; i < ds::sdl::Input::axis_remap_count(); ++i)
      if (ds::sdl::Input::axis_remap_key(i) == key) {
        static std::string defaults[SDL_CONTROLLER_AXIS_MAX];   // stable storage for returned pointer
        defaults[i] = ds::sdl::Input::axis_remap_default(i);
        return defaults[i].c_str();
      }
  return ds::sdl::Input::mod_default(pad);
}

} // namespace

namespace {
// POWER CYCLE and SWAP: main() starts the process over.
bool g_restart = false;
// POWER CYCLE / SWAP: the command line main() starts over with instead of its own.
std::vector<std::string> g_restart_args;
// Under OSperate's supervisor (OSperate/docs/contract.md): OSPERATE=1 and OSPERATE_RUN set. A restart
// is then handed over ($OSPERATE_RUN/next, exit 72) rather than done here, and QUIT powers off.
bool g_supervised = false;
int  g_exit_code = 0;   // what main() returns to the supervisor when nothing restarts here
constexpr int kExitPowerOff = 70, kExitRelaunch = 72;
int  g_control = -1;    // OSPERATE_CONTROL: DSperate's end of the supervisor's control socket

// An in-process restart (POWER CYCLE, SWAP, a game from the list): main() runs run() again with the new command
// line, and SDL and the windows stay open across it, so the panels hold the last picture while the next machine
// starts instead of the process going and the screens with it. DS_RESTART=exec restarts the old way (exec, or
// exit 72 under the supervisor).
struct KeptVideo {
  bool sdl = false;
  std::unique_ptr<ds::sdl::Display> d1, d2;
  VideoSetup vs;
};
KeptVideo g_kept;
unsigned g_run_gen = 0;
// Set for the run() after an in-process restart: the windows keep the last machine's picture, and the backlights stay
// lit, until the new one draws something other than black (a console starts with its screens off and dark).
bool g_hold_picture = false;   // run() calls so far: per-run state kept in statics starts over when it changes
bool in_process_restart() { static const bool exec = [] { const char* e = std::getenv("DS_RESTART"); return e && !std::strcmp(e, "exec"); }(); return !exec; }
// The windows can be kept when nothing open() takes has changed; the rest open_displays() sets again.
bool same_windows(const VideoSetup& a, const VideoSetup& b) {
  return a.scale == b.scale && a.fullscreen == b.fullscreen && a.linear == b.linear && a.vsync == b.vsync &&
         a.dual_window == b.dual_window && a.gpu_present == b.gpu_present && a.panel_sink == b.panel_sink &&
         a.want_sink == b.want_sink && a.upper_display == b.upper_display && a.lower_display == b.lower_display;
}
// keep: an in-process restart follows, so the windows stay (their presents finished: the frames they show belong to
// the machine about to go). Otherwise everything closes, SDL too.
void release_video(bool keep) {
  if (keep && g_kept.d1) { g_kept.d1->wait_idle(); g_kept.d2->wait_idle(); return; }
  if (g_kept.d1) { g_kept.d1->close(); g_kept.d2->close(); }
  if (g_kept.sdl) SDL_Quit();
  g_kept = KeptVideo{};
}

// Start-up timeline, in seconds since the kernel started (CLOCK_BOOTTIME, so it lines up with a boot
// log): logged once, at the first frame shown. 0 = not reached.
double boot_seconds() {
  timespec t{};
  clock_gettime(CLOCK_BOOTTIME, &t);
  return static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) * 1e-9;
}
struct StartupMarks { double start = 0, gate = 0, sdl = 0, displays = 0; bool logged = false; };
StartupMarks g_startup;
void log_first_frame() {
  if (g_startup.logged) return;
  g_startup.logged = true;
  const double now = boot_seconds();
  std::fprintf(stderr, "startup: since boot, process %.3f s, display gate %.3f s, SDL %.3f s, displays %.3f s, first frame %.3f s\n",
               g_startup.start, g_startup.gate, g_startup.sdl, g_startup.displays, now);
}

// OSPERATE_DISPLAY_GATE (contract): files, ':'-separated. Start-up holds before SDL opens the display
// until one of them exists, so that a boot logo still playing keeps the panels until it has finished;
// everything before (settings, the BIOS and the game) loads in the meantime. Never more than 10 s.
void wait_display_gate() {
  const char* g = std::getenv("OSPERATE_DISPLAY_GATE");
  if (!g || !*g) return;
  std::vector<std::string> files;
  for (const char* p = g; *p;) {
    const char* e = std::strchr(p, ':');
    const size_t n = e ? static_cast<size_t>(e - p) : std::strlen(p);
    if (n) files.emplace_back(p, n);
    p += n + (e ? 1 : 0);
  }
  const double t0 = boot_seconds();
  for (;;) {
    for (const std::string& f : files)
      if (::access(f.c_str(), F_OK) == 0) return;
    if (boot_seconds() - t0 > 10.0) { std::fprintf(stderr, "startup: display gate %s never opened; going on\n", g); return; }
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
}

// Asks the supervisor to put the handheld to sleep (contract: control socket). Woken, or woken with the
// battery too low to go on (OSperate's sleep checks it on a timed wake every few hours), or not asleep at all.
enum class Suspend { Woke, BatteryLow, Failed };
std::mutex g_control_mu;   // one request and its reply at a time: the Wi-Fi page asks from a worker thread
Suspend request_suspend() {
  std::lock_guard<std::mutex> lock(g_control_mu);
  if (g_control < 0 || send(g_control, "suspend", 7, MSG_NOSIGNAL) != 7) return Suspend::Failed;
  pollfd p{g_control, POLLIN, 0};
  if (poll(&p, 1, 60000) <= 0) return Suspend::Failed;   // monotonic: the time asleep does not count
  char reply[32];
  const ssize_t n = recv(g_control, reply, sizeof reply, 0);
  if (n == 7 && std::memcmp(reply, "resumed", 7) == 0) return Suspend::Woke;
  if (n == 11 && std::memcmp(reply, "battery-low", 11) == 0) return Suspend::BatteryLow;
  return Suspend::Failed;
}

// Any other request (contract: control socket); empty when the supervisor did not answer in time.
std::string control_request(const std::string& req, int timeout_ms) {
  std::lock_guard<std::mutex> lock(g_control_mu);
  if (g_control < 0 || send(g_control, req.data(), req.size(), MSG_NOSIGNAL) != static_cast<ssize_t>(req.size())) return std::string();
  pollfd p{g_control, POLLIN, 0};
  if (poll(&p, 1, timeout_ms) <= 0) return std::string();
  std::string reply(16384, '\0');
  const ssize_t n = recv(g_control, reply.data(), reply.size(), 0);
  reply.resize(n > 0 ? static_cast<size_t>(n) : 0);
  return reply;
}

// The Wi-Fi page's host under OSperate: the supervisor's wifi-scan, wifi-join and wifi-status requests,
// each of which takes seconds, on a worker thread. The menu sees a state and a revision that moves.
struct WifiMenuHost final : ds::sdl::WifiHost {
  // How the last request went; put into words on the menu's thread (status()).
  enum class Note : u8 { None, Connected, NotConnected, Scanning, Joining, WrongPassphrase, BadPassphrase, NoAnswer, NoAddress, NoRadio, Unavailable };
  mutable std::mutex mu;
  std::thread worker;
  std::atomic<u32> rev{0};
  State st = State::Idle;
  Note note = Note::None;
  std::string who, address;   // the network the note is about, and the handheld's address on it
  std::vector<Network> nets;

  ~WifiMenuHost() override { if (worker.joinable()) worker.join(); }

  static std::vector<std::string> split(const std::string& s, char sep) {
    std::vector<std::string> out;
    size_t at = 0;
    for (;;) {
      const size_t e = s.find(sep, at);
      out.push_back(s.substr(at, e == std::string::npos ? e : e - at));
      if (e == std::string::npos) return out;
      at = e + 1;
    }
  }
  // An SSID as the supervisor writes it (wpa_cli's escapes) into what the screen shows.
  static std::string display_name(const std::string& ssid) {
    std::string out;
    for (size_t i = 0; i < ssid.size(); ++i) {
      if (ssid[i] != '\\' || i + 1 >= ssid.size()) { out += ssid[i]; continue; }
      const char e = ssid[++i];
      if (e == 'x' && i + 2 < ssid.size() && std::isxdigit(static_cast<unsigned char>(ssid[i + 1])) && std::isxdigit(static_cast<unsigned char>(ssid[i + 2]))) {
        out += static_cast<char>(std::stoi(ssid.substr(i + 1, 2), nullptr, 16));
        i += 2;
      } else if (e == '\\' || e == '"') out += e;
      else out += ' ';   // \n, \r, \t, \e: nothing to draw
    }
    return out;
  }
  bool available() {   // false: this supervisor has no Wi-Fi requests
    const std::string r = control_request("wifi-status", 5000);
    return !r.empty() && r != "unknown";
  }
  void set(State s, Note n) { st = s; note = n; ++rev; }
  // What is connected now, read after a scan so the page opens saying where the handheld already is.
  void read_status() {
    const std::vector<std::string> f = split(control_request("wifi-status", 5000), '\t');
    std::lock_guard<std::mutex> lock(mu);
    if (f[0] == "connected" && f.size() >= 3) { who = display_name(f[1]); address = f[2]; set(State::Idle, Note::Connected); }
    else set(State::Idle, f[0] == "off" ? Note::NotConnected : Note::Unavailable);
  }

  State state() const override { std::lock_guard<std::mutex> lock(mu); return st; }
  u32 revision() const override { return rev.load(); }
  int count() const override { std::lock_guard<std::mutex> lock(mu); return static_cast<int>(nets.size()); }
  Network network(int i) const override {
    std::lock_guard<std::mutex> lock(mu);
    return i >= 0 && i < static_cast<int>(nets.size()) ? nets[static_cast<size_t>(i)] : Network{};
  }
  std::string status() const override {
    std::lock_guard<std::mutex> lock(mu);
    switch (note) {
    case Note::Connected:       return trf("CONNECTED TO {1}  {2}", {who, address});
    case Note::NotConnected:    return tr("NOT CONNECTED");
    case Note::Scanning:        return tr("LOOKING FOR NETWORKS...");
    case Note::Joining:         return trf("JOINING {1}...", {who});
    case Note::WrongPassphrase: return trf("{1} DID NOT ACCEPT THE PASSPHRASE", {who});
    case Note::BadPassphrase:   return tr("A PASSPHRASE IS 8 TO 63 CHARACTERS");
    case Note::NoAnswer:        return trf("NO ANSWER FROM {1}", {who});
    case Note::NoAddress:       return trf("JOINED {1}, BUT IT GAVE NO ADDRESS", {who});
    case Note::NoRadio:         return tr("THE WI-FI RADIO DID NOT START");
    case Note::Unavailable:     return tr("WI-FI IS NOT AVAILABLE");
    case Note::None:            break;
    }
    return std::string();
  }
  void scan() override {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (st != State::Idle) return;
      set(State::Scanning, Note::Scanning);
    }
    if (worker.joinable()) worker.join();
    worker = std::thread([this] {
      const std::vector<std::string> lines = split(control_request("wifi-scan", 30000), '\n');
      std::vector<Network> found;
      for (size_t i = 1; i < lines.size(); ++i) {
        const std::vector<std::string> f = split(lines[i], '\t');
        if (f.size() < 3 || f[2].empty()) continue;
        Network n;
        n.signal = std::atoi(f[0].c_str());
        n.security = f[1];
        n.ssid = f[2];
        n.name = display_name(f[2]);
        found.push_back(std::move(n));
      }
      const std::vector<std::string> head = split(lines[0], '\t');
      if (head[0] != "ok") {
        std::lock_guard<std::mutex> lock(mu);
        nets.clear();
        set(State::Idle, head.size() > 1 && head[1] == "radio" ? Note::NoRadio : Note::Unavailable);
        return;
      }
      { std::lock_guard<std::mutex> lock(mu); nets = std::move(found); }
      read_status();
    });
  }
  void join(const Network& n, const std::string& passphrase) override {
    {
      std::lock_guard<std::mutex> lock(mu);
      if (st != State::Idle) return;
      who = n.name;
      set(State::Joining, Note::Joining);
    }
    if (worker.joinable()) worker.join();
    // The request holds the passphrase: it is the thread's own copy, wiped once sent.
    worker = std::thread([this, req = "wifi-join\n" + n.ssid + "\n" + passphrase + "\n" + n.security]() mutable {
      const std::vector<std::string> f = split(control_request(req, 90000), '\t');
      req.assign(req.size(), ' ');
      const std::string why = f.size() > 1 ? f[1] : std::string();
      std::lock_guard<std::mutex> lock(mu);
      if (f[0] == "joined") { address = why; set(State::Idle, Note::Connected); }
      else if (f[0] != "failed") set(State::Idle, Note::Unavailable);
      else set(State::Idle, why == "auth" ? Note::WrongPassphrase : why == "passphrase" ? Note::BadPassphrase : why == "dhcp" ? Note::NoAddress
                            : why == "radio" ? Note::NoRadio : Note::NoAnswer);
    });
  }
};

// The command line the supervisor starts next (contract: one argument a line, no argv[0]).
bool write_next_command(const std::vector<std::string>& args) {
  const std::string dir = std::getenv("OSPERATE_RUN");
  const std::string tmp = dir + "/next.tmp", path = dir + "/next";
  std::FILE* f = std::fopen(tmp.c_str(), "w");
  if (!f) { std::fprintf(stderr, "osperate: cannot write %s: %s\n", tmp.c_str(), std::strerror(errno)); return false; }
  for (size_t i = 1; i < args.size(); ++i) { std::fputs(args[i].c_str(), f); std::fputc('\n', f); }
  const bool ok = std::fflush(f) == 0 && fsync(fileno(f)) == 0;
  std::fclose(f);
  if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) {
    std::fprintf(stderr, "osperate: cannot write %s: %s\n", path.c_str(), std::strerror(errno));
    std::remove(tmp.c_str());
    return false;
  }
  return true;
}

// The command line again without the game: the ROM (argument `rom_argi`) and
// every flag that only means something for it or picks the console, then
// `game`: BootMenu.nds or BootMenuDSi.nds boot that console's own menu.
std::vector<std::string> command_line_for(int argc, char** argv, int rom_argi, const std::string& game) {
  static const char* const kDrop[] = {"--dsi-mode", "--ds-mode", "--dsi-menu", "--dsi-enhanced", "--no-dsi-enhanced"};
  static const char* const kDropWithValue[] = {"--dsi-tmd", "--save", "--load-state", "--gba-rom"};
  std::vector<std::string> out;
  for (int i = 0; i < argc; ++i) {
    if (i == rom_argi) continue;
    if (i > 0 && std::any_of(std::begin(kDrop), std::end(kDrop), [&](const char* f) { return !std::strcmp(argv[i], f); })) continue;
    if (i > 0 && i + 1 < argc && std::any_of(std::begin(kDropWithValue), std::end(kDropWithValue), [&](const char* f) { return !std::strcmp(argv[i], f); })) { ++i; continue; }
    out.emplace_back(argv[i]);
  }
  out.push_back(game);
  return out;
}
std::vector<std::string> firmware_command_line(int argc, char** argv, int rom_argi, bool dsi) {
  return command_line_for(argc, argv, rom_argi, dsi ? "BootMenuDSi.nds" : "BootMenu.nds");
}
}

static int run(int argc, char** argv) {
  if (g_startup.start == 0) g_startup.start = boot_seconds();
  ++g_run_gen;
  take_quit_signals();
  const char* rom = nullptr;
  int rom_argi = -1;                  // argv index of the ROM, for POWER CYCLE / SWAP's command line
  const char* config_arg = nullptr;
  long frame_limit = 0;
  const char *record = nullptr, *replay = nullptr, *save_arg = nullptr, *load_state = nullptr;
  bool clear_cache = false;
  bool rtc_host = false;              // --rtc-host: real clock even under replay
  bool replay_then_play = false;      // --replay-then-play: the controls take over where the replay ends
  const char* lan_host = nullptr; const char* lan_join = nullptr; const char* lan_name = "DSperate"; bool netplay = false;
  bool lan_guest = false;             // net.mode = guest: join only, never host
  bool lan_name_set = false;          // --lan-name given, so nickname must not override it
  bool internet = false;              // --internet / net.mode = internet: emulated AP reaches the real network
  const char* dns_arg = nullptr;      // --dns: host, wiimmfi, or an address
  long stats_from = 0;   // frames run but left out of timing statistics
  bool dsi_mode = false;
  bool ds_mode = false;          // --ds-mode: a title that can run either way runs as a DS
  const char* bios9i = nullptr; const char* bios7i = nullptr; const char* dsi_nand = nullptr;
  const char* dsi_title = nullptr; const char* dsi_tmd = nullptr; bool dsi_offline = false, dsi_hide_installed = false, dsi_menu = false;
  bool dsi_hle = false;          // --dsi-mode with title and no NAND: launcher hand-off, BIOS pair only
  const char* dsi_font = nullptr;
  const char* dsi_sd = nullptr;
  u32 dsi_title_lo = 0;   // title --dsi-mode was given, once on the NAND: what autoload starts
  std::string dsi_title_cheevos_hash;   // RetroAchievements identity; runs from NAND, no cart to hash later

  // Found before options are read, so an optional-value flag like --chunky
  // [M] doesn't swallow `--chunky game.nds` as its mode.
  const char* rom_word = nullptr;
  auto looks_like_rom = [](const char* w) {
    if (w[0] == '-') return false;
    const std::string ext = rom_ext(w);
    if (ext == ".nds" || ext == ".zip") return true;
    struct stat st;
    return ::stat(w, &st) == 0 && S_ISREG(st.st_mode);
  };
  for (int i = 1; i < argc && !rom_word; ++i) if (looks_like_rom(argv[i])) rom_word = argv[i];
  // Command line is one more settings layer, applied after the files.
  ds::sdl::Config cli;
  bool lite_arg = false;   // --lite
  for (int i = 1; i < argc; ++i) {
    auto arg = [&](const char* name) { return !std::strcmp(argv[i], name) && i + 1 < argc; };
    auto flag = [&](const char* name) { return !std::strcmp(argv[i], name); };
    // Next word unless it's another option or the game.
    auto optional = [&](const char* fallback) { return i + 1 < argc && argv[i + 1][0] != '-' && argv[i + 1] != rom_word ? argv[++i] : fallback; };
    if (arg("--bios9")) cli.set("paths.bios9", argv[++i]);
    else if (arg("--bios7")) cli.set("paths.bios7", argv[++i]);
    else if (arg("--firmware")) cli.set("paths.firmware", argv[++i]);
    else if (flag("--dsi-mode")) dsi_mode = true;
    else if (flag("--dsi-enhanced")) cli.set("emu.dsi_enhanced", "true");
    else if (flag("--no-dsi-enhanced")) cli.set("emu.dsi_enhanced", "false");
    else if (flag("--ds-mode")) ds_mode = true;
    else if (arg("--bios9i")) bios9i = argv[++i];
    else if (arg("--bios7i")) bios7i = argv[++i];
    else if (arg("--dsi-nand")) dsi_nand = argv[++i];
    else if (arg("--dsi-tmd")) dsi_tmd = argv[++i];
    else if (arg("--dsi-font")) dsi_font = argv[++i];
    else if (arg("--dsi-sd")) dsi_sd = argv[++i];
    else if (flag("--dsi-offline")) dsi_offline = true;
    else if (flag("--dsi-menu")) dsi_menu = true;
    else if (flag("--dsi-hide-installed")) dsi_hide_installed = true;
    else if (arg("--config")) config_arg = argv[++i];
    else if (arg("--write-config")) { ds::sdl::Config::write_default(argv[++i], true); return 0; }
    else if (arg("--scale")) cli.set("video.scale", argv[++i]);
    else if (flag("--lite")) lite_arg = true;
    else if (flag("--dual-window")) cli.set("video.dual_window", "true");
    else if (arg("--pacing")) cli.set("emu.pacing", argv[++i]);
    else if (arg("--layout")) cli.set("video.layout", argv[++i]);
    else if (arg("--screen")) cli.set("video.screen", argv[++i]);
    else if (arg("--pip-alpha")) cli.set("video.pip_alpha", argv[++i]);
    else if (arg("--screen-gap")) cli.set("video.screen_gap", argv[++i]);
    else if (arg("--dominant-ratio")) cli.set("video.dominant_ratio", argv[++i]);
    else if (arg("--dominant-threshold")) cli.set("video.dominant_threshold", argv[++i]);
    else if (flag("--small-screen-fx")) cli.set("video.small_screen_fx", "true");
    else if (flag("--no-small-screen-fx")) cli.set("video.small_screen_fx", "false");
    else if (flag("--integer-scale")) cli.set("video.integer_scale", optional("under"));
    else if (arg("--frames")) frame_limit = std::atol(argv[++i]);
    else if (flag("--rtc-host")) rtc_host = true;
    else if (arg("--lan-host")) lan_host = argv[++i];
    else if (arg("--lan-join")) lan_join = argv[++i];
    else if (arg("--lan-name")) { lan_name = argv[++i]; lan_name_set = true; }
    else if (flag("--netplay")) netplay = true;   // join a session heard on the LAN, else host one
    else if (flag("--internet")) internet = true;   // exclusive with local wireless
    else if (arg("--dns")) dns_arg = argv[++i];
    else if (flag("--clear-cache")) clear_cache = true;
    else if (arg("--record")) record = argv[++i];
    else if (arg("--replay")) replay = argv[++i];
    else if (flag("--replay-then-play")) replay_then_play = true;
    else if (arg("--save")) save_arg = argv[++i];
    else if (arg("--saves")) cli.set("paths.saves", argv[++i]);
    else if (arg("--gba-rom")) { cli.set("slot2.gba", argv[++i]); cli.set("slot2.ask", "false"); }
    else if (flag("--rumble-pak")) cli.set("slot2.rumble", "on");
    else if (flag("--no-slot2")) { cli.set("slot2.gba", "none"); cli.set("slot2.ask", "false"); cli.set("slot2.rumble", "off"); }
    else if (arg("--states")) cli.set("paths.states", argv[++i]);
    else if (arg("--load-state")) load_state = argv[++i];
    else if (arg("--autosave-png")) cli.set("emu.autosave_png", argv[++i]);
#if DSPERATE_CHEEVOS
    else if (flag("--cheevos")) cli.set("cheevos.enabled", "true");
    else if (flag("--no-cheevos")) cli.set("cheevos.enabled", "false");
    // Implies enabled, but a later --no-cheevos still wins (applied in order).
    else if (arg("--cheevos-token")) { cli.set("cheevos.token_file", argv[++i]); cli.set("cheevos.enabled", "true"); }
    else if (arg("--cheevos-user")) cli.set("cheevos.username", argv[++i]);
#endif
    else if (flag("--autoload")) cli.set("emu.autoload", "true");
    else if (flag("--no-autoload")) cli.set("emu.autoload", "false");
    else if (arg("--stats-from")) stats_from = std::atol(argv[++i]);
    else if (flag("--fullscreen")) cli.set("video.fullscreen", "true");
    else if (flag("--linear")) cli.set("video.linear", "true");
    else if (arg("--lcd-grid")) cli.set("video.lcd_grid", argv[++i]);
    else if (arg("--colour")) cli.set("video.colour", argv[++i]);
    else if (flag("--chunky")) cli.set("video.chunky", optional("mean"));
    else if (arg("--chunky-threshold")) cli.set("video.chunky_threshold", argv[++i]);
    else if (arg("--chunky-cell")) cli.set("video.chunky_cell", argv[++i]);
    else if (arg("--seam")) cli.set("video.seam", argv[++i]);
    else if (arg("--sink")) cli.set("video.sink", argv[++i]);
    else if (flag("--disp")) cli.set("video.sink", "disp");
    else if (flag("--no-disp")) cli.set("video.disp", "false");
    else if (flag("--fbdev")) cli.set("video.sink", "fbdev");
    else if (flag("--no-fbdev")) cli.set("video.fbdev", "false");
    else if (flag("--gpu-present")) cli.set("video.gpu_present", "true");
    else if (flag("--no-gpu-present")) cli.set("video.gpu_present", "false");
    else if (flag("--no-audio")) cli.set("audio.enabled", "false");
    else if (arg("--volume")) cli.set("audio.volume", argv[++i]);
    else if (flag("--hw-audio")) cli.set("audio.hw_filter", "true");
    else if (flag("--no-hw-audio")) cli.set("audio.hw_filter", "false");
    else if (arg("--audio-buffer")) cli.set("audio.buffer_size", argv[++i]);
    else if (arg("--speed")) cli.set("emu.speed", argv[++i]);
    else if (arg("--limiter")) cli.set("emu.limiter", argv[++i]);
    else if (flag("--no-mic")) cli.set("audio.mic", "false");
    else if (flag("--no-vsync")) cli.set("video.vsync", "false");
    else if (flag("--interp")) cli.set("emu.jit", "false");
    else if (arg("--timing")) cli.set("emu.timing", argv[++i]);
    else if (arg("--frameskip")) cli.set("emu.frameskip", argv[++i]);
    else if (arg("--frameskip-mode")) cli.set("emu.frameskip_mode", argv[++i]);
    else if (flag("--frameskip-capture")) cli.set("emu.frameskip_capture", "true");
    else if (flag("--no-frameskip-capture")) cli.set("emu.frameskip_capture", "false");
    else if (flag("--aa")) cli.set("video.aa", "true");
    else if (flag("--aa-ds")) cli.set("video.aa", "ds");
    else if (flag("--aa-enhanced")) cli.set("video.aa", "true");   // the old enhanced mode: now plain --aa
    else if (flag("--no-aa")) cli.set("video.aa", "false");
    else if (flag("--gpu3d")) cli.set("video.gpu3d", "true");
    else if (flag("--preload-rom")) cli.set("cart.preload", "true");
    else if (flag("--no-preload-rom")) cli.set("cart.preload", "false");
    else if (flag("--no-gpu3d")) cli.set("video.gpu3d", "false");
    else if (arg("--gpu3d-scale")) cli.set("video.gpu3d_scale", argv[++i]);
    else if (flag("--version")) { std::printf("DSperate %s (%s)\n", kDsperateVersion, kDsperateCommit); return 0; }
    else if (flag("--help")) { std::fputs(kUsage, stderr); return 0; }
    else if (argv[i][0] == '-' && argv[i][1] == '-') { std::fprintf(stderr, "unknown option %s\n", argv[i]); std::fputs(kUsage, stderr); return 2; }
    else { rom = argv[i]; rom_argi = i; }
  }
  // BootMenuDSi.nds is --dsi-mode, the way BootMenu.nds is a firmware boot;
  // neither file has to exist. ROM is dropped, becoming the cartless DSi boot.
  const char* dsi_mode_by = "--dsi-mode";
  if (rom && rom_stem(base_name(rom)) == "BootMenuDSi") {
    dsi_mode = true;
    dsi_mode_by = "BootMenuDSi.nds";
    rom = nullptr;
  }
  // DSiWare named without --dsi-mode runs the DSi machine too: as a DS it
  // would not start at all.
  const bool dsi_mode_asked = dsi_mode;   // --dsi-mode itself, not implied by a DSiWare title
  const bool rom_shortcut = rom && ds::io::is_shortcut_name(rom);
  if (!dsi_mode && rom && !dsi_nand && (rom_shortcut || ds::io::file_is_dsiware(rom))) dsi_mode = true;
  ds::sdl::Config cfg;
  const std::string global_ini = config_arg ? std::string(config_arg) : ds::sdl::Config::global_path();
  if (!config_arg) ds::sdl::Config::write_default(global_ini);
  if (!cfg.load(global_ini) && config_arg) { std::fprintf(stderr, "cannot read %s\n", config_arg); return 2; }
  // The profile, from the global file alone and before anything else reads a setting (features.h).
  ds::sdl::feat::apply(cfg, lite_arg);
  if (ds::sdl::feat::lite()) std::fprintf(stderr, "profile: lite%s\n", ds::sdl::feat::pause_menu() ? "" : " (no pause menu)");
  // The menus' language: from the global file only, set before anything is
  // drawn (a game's own file is read later). User catalogs sit in lang/
  // beside the config file in use.
  {
    const size_t slash = global_ini.rfind('/');
    ds::i18n::set_user_dir((slash == std::string::npos ? std::string(".") : global_ini.substr(0, slash)) + "/lang");
    // A build without the system fonts (DSPERATE_DSI_FONTS=OFF) has ASCII alone to draw with: English, and no choice of it.
    const bool glyphs = ds::io::have_builtin_dsi_font();
    const std::string lang = glyphs ? cfg.str("ui.language", "auto") : std::string("en");
    if (!ds::i18n::set_language(lang))
      std::fprintf(stderr, "lang: no %s translation, so the menus stay in English\n", lang.c_str());
    else if (ds::i18n::language() != "en")
      std::fprintf(stderr, "lang: %s\n", ds::i18n::language().c_str());
    std::vector<ds::sdl::UiLanguage> langs;
    if (glyphs) for (const ds::i18n::Language& l : ds::i18n::languages()) langs.push_back({l.code, l.name});
    ds::sdl::set_ui_languages(langs);
  }
  ds::sdl::set_camera_images(camera_images(cfg));
  // A ROM that can run on either console. Hybrid homebrew carries a DSiWare
  // title ID and was taken for DSiWare above: without the DSi BIOS (or under
  // --ds-mode) it runs as the DS program it also is. A DSi-enhanced game card
  // runs as a DS game unless emu.dsi_enhanced asks for the DSi; a DSi-only
  // card has no other way to run.
  bool dsi_card = false;
  {
    u8 unit = 0; u32 title_hi = 0;
    const bool header = rom && !rom_shortcut && ds::io::file_dsi_header(rom, unit, title_hi);
    const auto exists = [&](const char* given, const char* key) { const std::string p = given ? std::string(given) : cfg.str(key); return !p.empty() && std::filesystem::exists(p); };
    const bool have_bios = exists(bios9i, "paths.bios9i") && exists(bios7i, "paths.bios7i");
    if (dsi_mode && !dsi_mode_asked && header && unit == 2 && (ds_mode || !have_bios)) {
      dsi_mode = false;
      if (!ds_mode) std::fprintf(stderr, "console: DS (%s also runs as a DSi, with the DSi BIOS pair in paths.bios9i/paths.bios7i)\n", rom);
    } else if (!dsi_mode && !dsi_nand && header && (unit & 2) && title_hi != 0x00030004 && !(ds_mode && unit == 2)) {
      ds::sdl::Config game = cfg;   // the game's own files can turn it on for that game
      char code[4];
      if (peek_game_code(rom, code)) game.load(ds::sdl::Config::game_path_code(code));
      game.load(ds::sdl::Config::game_path_rom(rom));
      const bool want = unit == 3 || (cli.has("emu.dsi_enhanced") ? cli.flag("emu.dsi_enhanced", false) : game.flag("emu.dsi_enhanced", false));
      if (want && have_bios) dsi_mode = dsi_card = true;
      else if (want) std::fprintf(stderr, unit == 3 ? "%s is a DSi-only card and needs the DSi BIOS pair: --bios9i/--bios7i, or paths.bios9i/paths.bios7i\n"
                                                    : "console: DS (emu.dsi_enhanced needs the DSi BIOS pair, paths.bios9i/paths.bios7i, to run %s as a DSi)\n", rom);
      if (want && !have_bios && unit == 3) return 2;
    }
  }
  // paths.dsi_nand stands in for --dsi-nand only under --dsi-mode.
  const std::string dsi_nand_cfg = dsi_mode_asked && !dsi_nand ? cfg.str("paths.dsi_nand") : std::string();
  if (!dsi_nand_cfg.empty()) dsi_nand = dsi_nand_cfg.c_str();
  // Started with nothing named at all: loader.console picks which console's menu boots
  // (the menu's SWAP row sets it). Back to the DS menu when the DSi's files are not all there.
  auto file_ok = [](const std::string& p) { return !p.empty() && std::filesystem::exists(p); };
  const std::string console_nand = dsi_nand ? std::string(dsi_nand) : cfg.str("paths.dsi_nand");
  const bool dsi_files_ok = file_ok(console_nand) &&
                            file_ok(bios9i ? std::string(bios9i) : cfg.str("paths.bios9i")) && file_ok(bios7i ? std::string(bios7i) : cfg.str("paths.bios7i"));
  // off (the default): a CFW's launcher decides where to go, so no POWER CYCLE or SWAP rows either.
  const std::string console_pick = cfg.str("loader.console", "off");
  const bool console_rows = console_pick == "ds" || console_pick == "dsi";
  if (!console_rows && console_pick != "off")
    std::fprintf(stderr, "loader.console = %s: not off, ds or dsi; taken as off\n", console_pick.c_str());
  if (rom_argi < 0 && !dsi_mode && console_pick == "dsi") {
    if (dsi_files_ok) { dsi_mode = true; dsi_mode_by = "loader.console = dsi"; dsi_nand = console_nand.c_str(); }
    else std::fprintf(stderr, "loader.console = dsi, but the DSi BIOS pair or NAND is missing: booting the DS menu\n");
  }
  if (!dsi_hide_installed) dsi_hide_installed = cfg.flag("emu.dsi_hide_installed", false);
  const std::string shortcut_nand = dsi_nand ? std::string(dsi_nand) : cfg.str("paths.dsi_nand");
  if (dsi_mode) {
    // A game named with a NAND is DSiWare, installed into the session's NAND.
    dsi_hle = !dsi_nand && rom && !dsi_card;
    if (!dsi_nand && !rom) { std::fprintf(stderr, "%s needs --dsi-nand (or paths.dsi_nand in %s) or a DSiWare title\n", dsi_mode_by, global_ini.c_str()); return 2; }
    if (dsi_hle && dsi_menu) { std::fprintf(stderr, "--dsi-menu needs --dsi-nand: without one there is no DSi Menu to boot\n"); return 2; }
    // Without a NAND the title goes in the slot (NDS::prepare_dsi_hle).
    if (!dsi_hle && !dsi_card) { dsi_title = rom; rom = nullptr; }
  }
  auto apply_cli = [&] { for (const char* k : {"paths.bios9", "paths.bios7", "paths.firmware", "paths.saves", "paths.states", "video.scale", "video.dual_window", "video.layout", "video.screen", "video.pip_alpha", "video.screen_gap", "video.dominant_ratio", "video.dominant_threshold", "video.small_screen_fx", "video.integer_scale",
#if DSPERATE_PI4
                                              "video.fullscreen", "video.linear", "video.lcd_grid", "video.colour", "video.chunky", "video.chunky_threshold", "video.chunky_cell", "video.seam", "video.filter_2d", "video.sink", "video.disp", "video.fbdev", "video.gpu_present", "video.vsync", "audio.enabled", "audio.volume",
                                              "audio.mic", "emu.jit", "emu.timing", "emu.speed", "emu.limiter", "emu.pacing", "audio.buffer_size", "audio.latency_frames", "audio.hw_filter", "emu.frameskip", "emu.frameskip_mode", "emu.frameskip_capture", "video.aa", "video.gpu3d", "video.gpu3d_scale", "video.gpu3d_textures", "cart.preload", "emu.autosave_png", "emu.autoload", "cheevos.enabled", "cheevos.token_file", "cheevos.username"}) if (cli.has(k)) cfg.set(k, cli.str(k)); };
#else
                                              "video.fullscreen", "video.linear", "video.lcd_grid", "video.colour", "video.chunky", "video.chunky_threshold", "video.chunky_cell", "video.seam", "video.sink", "video.disp", "video.fbdev", "video.gpu_present", "video.vsync", "audio.enabled", "audio.volume",
                                              "audio.mic", "emu.jit", "emu.timing", "emu.speed", "emu.limiter", "emu.pacing", "audio.buffer_size", "audio.latency_frames", "audio.hw_filter", "emu.frameskip", "emu.frameskip_mode", "emu.frameskip_capture", "video.aa", "video.gpu3d", "video.gpu3d_scale", "cart.preload", "emu.autosave_png", "emu.autoload", "cheevos.enabled", "cheevos.token_file", "cheevos.username"}) if (cli.has(k)) cfg.set(k, cli.str(k)); };
#endif
  apply_cli();
  const std::string bios9 = cfg.str("paths.bios9"), bios7 = cfg.str("paths.bios7");
  const std::string dsi_fw = cfg.str("paths.dsi_firmware");
  const bool have_dsi_fw = !dsi_fw.empty() && std::filesystem::exists(dsi_fw);
  const std::string fw = dsi_mode && have_dsi_fw && !cli.has("paths.firmware") ? dsi_fw : cfg.str("paths.firmware");
  // One owner for the DS and the DSi (emu.dsi_user_sync, on by default): both
  // firmware images keep their settings in the same override
  // (paths.firmware_override, else beside the DS dump, else beside the DSi's),
  // and the DSi's TWLCFG follows it (NDS::sync_dsi_owner). Off, the DSi
  // firmware has its own override beside its dump and TWLCFG is left alone.
  const bool owner_sync = cfg.flag("emu.dsi_user_sync", true);
  auto override_for = [&](const std::string& image) -> std::string {
    const bool dsi_image = !dsi_fw.empty() && image == dsi_fw;
    if (!dsi_image || owner_sync) {
      const std::string set = cfg.str("paths.firmware_override");
      if (!set.empty()) return set;
      const std::string ds_fw = cfg.str("paths.firmware");
      if (!ds_fw.empty() && std::filesystem::exists(ds_fw)) return ds_fw + ".ovr";
    }
    return image + ".ovr";
  };
  const std::string dsi_bios9i = bios9i ? std::string(bios9i) : cfg.str("paths.bios9i");
  const std::string dsi_bios7i = bios7i ? std::string(bios7i) : cfg.str("paths.bios7i");
  auto have_dsi_bios = [&] { return !dsi_bios9i.empty() && !dsi_bios7i.empty() && std::filesystem::exists(dsi_bios9i) && std::filesystem::exists(dsi_bios7i); };
  if (dsi_mode && !have_dsi_bios()) {
    std::fprintf(stderr, "%s needs the DSi BIOS pair: --bios9i/--bios7i, or paths.bios9i/paths.bios7i in %s\n",
                 dsi_hle ? (std::string(rom) + " is DSiWare and").c_str() : dsi_mode_by, global_ini.c_str());
    return 2;
  }

  // No ROM (or BootMenu.nds, needn't exist) boots the firmware's own menu.
  // Every per-game path below is derived from this string.
  const bool boot_firmware = !rom || rom_stem(base_name(rom)) == "BootMenu";
  const std::string rom_path = rom ? std::string(rom) : ds::sdl::Config::dir() + "/BootMenu.nds";
  if (boot_firmware) VLOG("no game: booting the firmware\n");

  // Per-game files on top of the global one, CLI on top of both: title ID
  // first, then filename-keyed, so the filename wins. Rerun after the cart
  // loads to cover a zip (game code unreadable until unpacked).
  auto merge_game_config = [&](const char* code, const std::string& game) {
    std::vector<std::string> paths;
    if (code) paths.push_back(ds::sdl::Config::game_path_code(code));
    paths.push_back(ds::sdl::Config::game_path_rom(game));
    for (const std::string& p : paths)
      if (!p.empty() && cfg.load(p)) VLOG("config: %s\n", p.c_str());
    apply_cli();
  };
  if (!boot_firmware) {
    char code[4];
    merge_game_config(peek_game_code(rom_path, code) ? code : nullptr, rom_path);
  }

  // Set before any thread exists so every later thread inherits it. Needs
  // privilege (root, or an rtprio limit); refused quietly otherwise.
  // emu.realtime = off | rr | fifo, emu.rt_priority.
  {
    const std::string rt = cfg.str("emu.realtime", "rr");
    const int prio = cfg.num("emu.rt_priority", 5);
    if (rt == "rr" || rt == "fifo") {
      sched_param sp{}; sp.sched_priority = prio;
      if (sched_setscheduler(0, rt == "rr" ? SCHED_RR : SCHED_FIFO, &sp) != 0)
        VLOG("realtime scheduling (%s %d) not permitted: %s\n", rt.c_str(), prio, std::strerror(errno));
      else { VLOG("realtime scheduling: %s %d\n", rt.c_str(), prio); }
    }
    ds::latch_worker_sched();   // what the video workers run at, whichever thread starts them
  }
  // Latched, the main thread drops back to an ordinary task for the rest of start-up
  // (rt_budget.h): from here to the first frame it never sleeps, and under the 200 ms
  // RLIMIT_RTTIME a PipeWire client passes on to the processes it starts (DSlot's shelf is
  // one), the kernel killed it with a bare SIGKILL between the settings and SDL_Init on a
  // slow clock. The workers take the latched policy themselves; the guard is lifted, with a
  // nap, where emulation begins.
  std::optional<ds::sdl::OffRealtime> startup_off_rt(std::in_place);
  // CPU timing model (core/cpu/timing_mode.h), fixed before anything runs or
  // the recompiler emits its stubs. DS_TIMING wins.
  if (cfg.has("emu.timing") && !std::getenv("DS_TIMING") && !ds::set_timing(cfg.str("emu.timing").c_str()))
    std::fprintf(stderr, "config: emu.timing = %s is not exact, fast or turbo; fast\n", cfg.str("emu.timing").c_str());
  // A DSi session runs on the exact model unless told otherwise: the fast one is tuned on DS games, and
  // DSi system software races it (the DSi Sound app hangs on a white screen entering either of its modes).
  // It costs a DSiWare title 6-8% on an RK3566.
  if (dsi_mode && !cfg.has("emu.timing") && !std::getenv("DS_TIMING")) ds::set_timing("exact");
  VLOG("cpu timing: %s\n", ds::timing_name());
  if (cfg.num("emu.host_cores", 0) > 0) ds::set_host_cores(static_cast<ds::u32>(cfg.num("emu.host_cores", 0)));   // DS_HOST_CORES still wins
  VLOG("host: %u cores\n", ds::host_cores());
  // Thread layout (host_cores.h): before any worker starts, so each places itself.
  {
    const std::string tl = cfg.str("emu.thread_layout", "auto");
    const bool on = (tl == "on" || tl == "auto") && !std::getenv("DS_NO_THREAD_LAYOUT");
    ds::set_thread_layout(on);
    VLOG("thread layout: %s\n", on ? "pinned" : "free");
  }

  NDS nds;
#if DSPERATE_JIT
  // The recompiler's runtime outlives the machine (one per process): let go of this one's CPUs before it goes, for the
  // next run() of an in-process restart to attach its own.
  struct JitDetach { NDS& n; ~JitDetach() { ds::jit::detach(n); } } jit_detach{nds};
#endif
  // After an in-process restart: no present, and the backlights as they are, until the first frame that is not all
  // black (the DS shows black for its first ~63 frames, the DSi ~25), a menu opens, or kHoldMax frames.
  bool hold_picture = g_hold_picture;
  g_hold_picture = false;
  constexpr u64 kHoldMax = 180;
  if (cfg.has("emu.idle_skip") && !std::getenv("DS_IDLE_SKIP")) nds.sched.set_idle_skip(cfg.str("emu.idle_skip").c_str());   // DS_IDLE_SKIP wins
  ds::bios::UserSettings user;
  user.nickname = cfg.str("user.nickname", user.nickname);
  user.message = cfg.str("user.message", user.message);
  user.birthday_month = static_cast<ds::u8>(cfg.num("user.birthday_month", user.birthday_month));
  user.birthday_day = static_cast<ds::u8>(cfg.num("user.birthday_day", user.birthday_day));
  user.favourite_colour = static_cast<ds::u8>(cfg.num("user.colour", user.favourite_colour));
  user.language = static_cast<ds::u8>(cfg.num("user.language", user.language));
  // net.mode: config only speaks when no --netplay/--lan-* flag already decided.
  std::string lan_name_str = lan_name;
  if (!lan_name_set && !user.nickname.empty()) lan_name_str = user.nickname;
  lan_name = lan_name_str.c_str();
  if (!lan_host && !lan_join && !netplay && !internet) {
    const std::string mode = cfg.str("net.mode", "off");
    if (mode == "auto") netplay = true;
    else if (mode == "host") lan_host = lan_name;
    else if (mode == "guest") lan_guest = true;
    else if (mode == "internet") internet = true;
    else if (mode != "off")
      std::fprintf(stderr, "net.mode: \"%s\" is not off, auto, host, guest or internet\n", mode.c_str());
  }
  if (internet && (lan_host || lan_join || netplay || lan_guest)) {
    std::fprintf(stderr, "net: --internet is not local wireless; pick one\n");
    return 1;
  }
  // A bad dump fails the run once the panel is open, to say so there (the
  // substitutes stand in until then).
  std::string bios_error;
  {
    std::string err;
    if (!nds.load_bios(bios9, bios7, fw, user, &err)) {
      std::fprintf(stderr, "bios: %s\n", err.c_str());
      bios_error = err;
      nds.load_bios("", "", "", user);
    }
    if (!nds.firmware_synthetic) VLOG("firmware: %s\n", fw.c_str());
    // A fixed MAC (dump's own, or generated 00:09:BF:11:22:33) collides
    // across instances and breaks PictoChat. Low 3 bytes generated once,
    // kept in config (the only part a DS lets differ; sent as `macadr` identity).
    {
      u32 suffix = static_cast<u32>(cfg.num("net.mac_suffix", -1));
      if (suffix > 0xFFFFFF) {
        std::random_device rd;
        suffix = rd() & 0xFFFFFF;
        if (!ds::sdl::Config::store(global_ini, "net.mac_suffix", std::to_string(suffix)))
          std::fprintf(stderr, "net: could not remember this console's MAC in %s\n", global_ini.c_str());
        cfg.set("net.mac_suffix", std::to_string(suffix));
      }
      nds.set_wifi_mac_suffix(suffix);
    }
  }
  if (!nds.bios_native) std::fprintf(stderr, "bios: %s, using the built-in FreeBIOS (direct boot only; timing is not Nintendo's)\n", bios9.empty() ? "no dumps given" : "dumps not found");
  if (nds.firmware_synthetic) std::fprintf(stderr, "firmware: %s, using a generated one ([user] in %s)\n", fw.empty() ? "no dump given" : "dump not found", global_ini.c_str());
  if (nds.firmware_has_boot_copy())
    std::fprintf(stderr, "firmware: %s is an old hacked dump; its boot code shares Wi-Fi slot 3, which is kept as the dump has it "
                         "(a game's WFC settings in slot 3 last until the next reset)\n", fw.c_str());
  // No menu to boot: the game list stands in for it (games start by direct boot, a pick restarts
  // the process on it), with a notice of what is missing on the other screen.
  const bool no_firmware = boot_firmware && !nds.can_boot_firmware();
  if (no_firmware)
    std::fprintf(stderr, "the DS menu needs real dumps: %s%s%s (--bios9/--bios7/--firmware or [paths] in %s); showing the game list instead\n",
                 nds.bios_native ? "" : "bios9 and bios7", (!nds.bios_native && nds.firmware_synthetic) ? " and " : "",
                 nds.firmware_synthetic ? "firmware" : "", global_ini.c_str());
  // FreeBIOS lacks the Blowfish key table and SWI behaviour the launcher
  // hand-off needs, so a title on it wedges instead of refusing cleanly.
  if (dsi_mode && !nds.bios_native) {
    std::fprintf(stderr, "a DSi session needs the DS BIOS dumps as well as the DSi pair: %s (--bios9/--bios7 or [paths] in %s).\n"
                 "The built-in FreeBIOS cannot boot one.\n",
                 bios9.empty() ? "no dumps given" : "dumps not found", global_ini.c_str());
    return 2;
  }
  // Opened once; a later DSiWare pick from the game list keeps it.
  const std::string dsi_sd_dir = dsi_sd ? std::string(dsi_sd) : cfg.str("paths.dsi_sd");
  auto open_dsi_sd = [&]() -> bool {
    if (dsi_sd_dir.empty() || nds.dsi_sd.valid()) return true;
    ds::io::SdCard::Report r;
    std::string err;
    if (!nds.dsi_sd.open(dsi_sd_dir, &r, &err)) { std::fprintf(stderr, "dsi sd: %s\n", err.c_str()); return false; }
    VLOG("dsi sd: %s, %d files and %d folders on a %llu MB FAT%d card\n", dsi_sd_dir.c_str(), r.files, r.dirs,
         static_cast<unsigned long long>(nds.dsi_sd.length() >> 20), nds.dsi_sd.fat_bits());
    for (const std::string& n : r.notes) std::fprintf(stderr, "dsi sd: %s\n", n.c_str());
    return true;
  };
  if (dsi_hle) {
    std::string err;
    if (!nds.load_dsi_bios(dsi_bios9i, dsi_bios7i, &err)) { std::fprintf(stderr, "dsi bios: %s\n", err.c_str()); return 1; }
    if (!nds.bios_native_dsi) { std::fprintf(stderr, "dsi bios: %s or %s not found\n", dsi_bios9i.c_str(), dsi_bios7i.c_str()); return 1; }
    if (!open_dsi_sd()) return 1;
    if (rom_shortcut) {
      if (shortcut_nand.empty()) { std::fprintf(stderr, "%s is a NAND title shortcut and needs the NAND: --dsi-nand or paths.dsi_nand in %s\n", rom, global_ini.c_str()); return 1; }
      if (!nds.load_dsi_nand(shortcut_nand, &err)) { std::fprintf(stderr, "dsi nand: %s\n", err.c_str()); return 1; }
    }
    nds.set_dsi(true);
    nds.dsi_hle_launch = true;   // NAND and settings made once the title is in the slot
    std::fprintf(stderr, rom_shortcut ? "console: DSi, a title from its NAND without the DSi Menu\n" : "console: DSi without a NAND\n");
  } else if (dsi_card) {
    // A game card in a DSi's slot: no NAND and no launcher, the card booted directly (NDS::setup_direct_boot_dsi).
    std::string err;
    if (!nds.load_dsi_bios(dsi_bios9i, dsi_bios7i, &err)) { std::fprintf(stderr, "dsi bios: %s\n", err.c_str()); return 1; }
    if (!nds.bios_native_dsi) { std::fprintf(stderr, "dsi bios: %s or %s not found\n", dsi_bios9i.c_str(), dsi_bios7i.c_str()); return 1; }
    if (!open_dsi_sd()) return 1;
    nds.set_dsi(true);
    std::fprintf(stderr, "console: DSi, for a DSi-enhanced game card\n");
  } else if (dsi_mode) {
    std::string err;
    if (!nds.load_dsi_bios(dsi_bios9i, dsi_bios7i, &err)) { std::fprintf(stderr, "dsi bios: %s\n", err.c_str()); return 1; }
    if (!nds.bios_native_dsi) { std::fprintf(stderr, "dsi bios: %s or %s not found\n", dsi_bios9i.c_str(), dsi_bios7i.c_str()); return 1; }
    if (!open_dsi_sd()) return 1;
    // Opened read-only: writes held in memory until pulled out as files.
    if (!nds.load_dsi_nand(dsi_nand, &err)) { std::fprintf(stderr, "dsi nand: %s\n", err.c_str()); return 1; }
    VLOG("dsi nand: %s (read-only; writes held in memory)\n", dsi_nand);
    const ds::io::NandPersistPaths pp = ds::io::NandPersistPaths::beside(dsi_nand, cfg.str("paths.saves"));
    if (dsi_hide_installed) {
      const int n = ds::io::nand_hide_installed_dsiware(nds.dsi_nand, nds.bus.bios7i.get(), &err);
      if (n < 0) { std::fprintf(stderr, "dsi: hiding the installed titles: %s\n", err.c_str()); return 1; }
      std::fprintf(stderr, "dsi: %d installed titles hidden for this session\n", n);
    }
    // At most one, skipped if the NAND already has it.
    if (dsi_title) {
      std::vector<ds::u8> srl, embedded;
      if (!ds::io::read_dsiware(dsi_title, srl, &err, &embedded)) { std::fprintf(stderr, "dsi: %s\n", err.c_str()); return 2; }
#if DSPERATE_CHEEVOS
      // Only for autoload: with --dsi-menu the player picks what runs.
      if (cfg.flag("cheevos.enabled", false) && !dsi_menu) {
        const auto src = ds::cart::RomSource::from_memory(srl);
        std::string herr;
        if (!src || !ds::cheevos::rom_hash(*src, dsi_title, dsi_title_cheevos_hash, herr, true))
          std::fprintf(stderr, "cheevos: cannot identify %s: %s\n", dsi_title, herr.c_str());
      }
#endif
      const u32 lo = static_cast<u32>(srl[0x230] | (srl[0x231] << 8) | (srl[0x232] << 16) | (srl[0x233] << 24));
      if (ds::io::nand_has_title(nds.dsi_nand, nds.bus.bios7i.get(), lo)) {
        std::fprintf(stderr, "dsi: %.4s: already installed on the NAND\n", reinterpret_cast<const char*>(&srl[0x0C]));
        dsi_title_lo = lo;
      } else {
        std::string beside = dsi_tmd ? std::string(dsi_tmd) : rom_stem(std::string(dsi_title)) + ".tmd";
        const std::string cache = pp.saves_dir + "/" + std::string(reinterpret_cast<const char*>(&srl[0x0C]), 4) + ".tmd";
        ds::io::TmdFetch fetch;
#if DSPERATE_CHEEVOS
        std::string http_err;
        std::shared_ptr<ds::cheevos::Backend> http = dsi_offline ? nullptr : std::shared_ptr<ds::cheevos::Backend>(ds::cheevos::make_curl_backend(http_err));
        if (http) fetch = [http](const std::string& url, std::vector<ds::u8>& body) {
          const ds::cheevos::Response resp = http->perform({url, {}, {}}, "DSperate");
          if (resp.status != 200) return false;
          body.assign(resp.body.begin(), resp.body.end());
          return true;
        };
#endif
        std::vector<std::string> tmd_log;
        const std::vector<ds::u8> tmd = ds::io::find_signed_tmd(srl, embedded, cache, beside, fetch, tmd_log);
        for (const std::string& l : tmd_log) VLOG("dsi: %s\n", l.c_str());
        if (tmd.empty()) {
          for (const std::string& l : tmd_log) std::fprintf(stderr, "dsi: %s\n", l.c_str());
          std::fprintf(stderr, "dsi: no signed DSi TMD for %.4s; the launcher cannot start it without one (put it at %s%s)\n",
                       reinterpret_cast<const char*>(&srl[0x0C]), beside.c_str(), fetch ? "" : ", or allow the download");
          return 2;
        }
        const ds::io::TitleInstall r = ds::io::nand_install_title(nds.dsi_nand, nds.bus.bios7i.get(), srl, tmd);
        std::fprintf(stderr, "dsi: %.4s: %s\n", reinterpret_cast<const char*>(&srl[0x0C]), r.message.c_str());
        if (r.result == ds::io::TitleInstall::Result::Failed) return 1;
        dsi_title_lo = r.title_lo;
      }
    }
    // Earlier sessions' saves/system sidecar/photos go back in before boot
    // reads the NAND. Not under replay, which must start identically each time.
    // mark_state_base lets a save state carry the NAND's sectors from here.
    nds.dsi_nand.mark_state_base();
    if (!replay) {
      const ds::io::NandPersistReport r = ds::io::nand_import(nds.dsi_nand, nds.bus.bios7i.get(), pp);
      if (r.saves || r.system_files || r.photos) std::fprintf(stderr, "dsi: restored %d title saves, %d system files, %d photos\n", r.saves, r.system_files, r.photos);
      for (const std::string& n : r.notes) std::fprintf(stderr, "dsi: %s\n", n.c_str());
    }
    nds.set_dsi(true);
    nds.dsi_nand_boot = true;   // reset() builds the DSi machine, setup_direct_boot() boots the NAND
    std::fprintf(stderr, "console: DSi\n");
  }
  nds.reset();
  // Sidecar beside the dump, not written into it (override_for above).
  std::string fw_override = nds.firmware_synthetic ? std::string() : override_for(fw);
  u64 fw_saved_writes = 0, fw_writes_seen = 0, fw_quiet_since = 0;
  auto load_fw_settings = [&] {
    if (nds.firmware_synthetic || fw_override.empty()) return;
    std::string err;
    if (!nds.load_firmware_override(fw_override, err)) {
      if (err != "cannot open") std::fprintf(stderr, "firmware settings: %s: %s\n", fw_override.c_str(), err.c_str());
    } else if (err.empty()) {
      VLOG("firmware settings: %s\n", fw_override.c_str());   // loaded cleanly
    } else {
      std::fprintf(stderr, "firmware settings: %s -- warning: %s\n", fw_override.c_str(), err.c_str());
    }
    fw_saved_writes = fw_writes_seen = nds.fw_writes;   // what it holds is on disk already
  };
  auto save_fw_settings = [&] {
    if (replay || fw_override.empty() || nds.fw_writes == fw_saved_writes) return;
    fw_saved_writes = nds.fw_writes;
    std::string err;
    if (!nds.save_firmware_override(fw_override, err)) std::fprintf(stderr, "firmware settings: cannot save %s: %s\n", fw_override.c_str(), err.c_str());
    else VLOG("firmware settings: saved to %s\n", fw_override.c_str());
  };
  // The owner's settings between the firmware and a real NAND's TWLCFG, after
  // the NAND's sidecar is in and before the guest runs. A TWLCFG it rewrites
  // goes out to `nand_paths` first, then the fingerprints saying so.
  auto sync_owner = [&](const ds::io::NandPersistPaths& nand_paths) {
    if (!owner_sync || replay || nds.firmware_synthetic || fw_override.empty() || !nds.dsi_nand.valid() || nds.dsi_nand_synthetic) return;
    const u64 before = nds.dsi_nand.writes;
    std::vector<std::string> notes;
    nds.sync_dsi_owner(notes);
    for (const std::string& n : notes) std::fprintf(stderr, "dsi: %s\n", n.c_str());
    if (nds.dsi_nand.writes != before) {
      const ds::io::NandPersistReport r = ds::io::nand_export(nds.dsi_nand, nds.bus.bios7i.get(), nand_paths);
      for (const std::string& n : r.notes) std::fprintf(stderr, "dsi: %s\n", n.c_str());
    }
    save_fw_settings();
  };
  load_fw_settings();
  if (dsi_mode && nds.dsi_nand_boot && dsi_nand) sync_owner(ds::io::NandPersistPaths::beside(dsi_nand, cfg.str("paths.saves")));
  VideoSetup vs;
  if (!parse_video(cfg, vs)) return 2;
  const u32& grid = vs.grid;
  const u8& seam_blend = vs.seam_blend;
  u8& chunky = vs.chunky;
  const u32& chunky_thresh = vs.chunky_thresh;
  bool audio_on = cfg.flag("audio.enabled", true), mic_on = cfg.flag("audio.mic", true);
  const bool jit = cfg.flag("emu.jit", true);
  const bool& dual_window = vs.dual_window;
  using Disp = ds::sdl::Display;
  using Menu = ds::sdl::Menu;
  Disp::Layout& layout = vs.layout;
  std::vector<Disp::Mode>& layout_cycle = vs.layout_cycle;
  ds::prof::set_level(std::getenv("DS_PROFILE"));

  // Display-engine tier owns the panel: dummy/offscreen video driver keeps
  // window/events/controllers but draws nothing. Decided before SDL_Init.
  auto go_headless = [](const char* tier) {
    if (std::getenv("SDL_VIDEODRIVER")) return;
    const char* pick = nullptr;
    for (const char* want : {"dummy", "offscreen"}) {
      for (int i = 0; i < SDL_GetNumVideoDrivers() && !pick; ++i) if (!std::strcmp(SDL_GetVideoDriver(i), want)) pick = want;
      if (pick) break;
    }
    if (pick) {
      setenv("SDL_VIDEODRIVER", pick, 1);
      // A headless window never has focus, and SDL drops joystick events
      // without focus; let them through since the pad is the only input.
      SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    } else std::fprintf(stderr, "%s: this SDL2 has no headless video driver; its own driver will also open the panel\n", tier);
  };
  // Where frames go (frontend/video/select.h). The panel-owning sinks are
  // decided here, before SDL_Init, since they point SDL at a headless driver.
  {
    ds::frontend::BootProbe probe;
    probe.sink = cfg.str("video.sink");
    probe.disp = cfg.str("video.disp");
    probe.fbdev = cfg.str("video.fbdev");
    probe.dual_window = dual_window;
    if (const char* vd = std::getenv("SDL_VIDEODRIVER")) probe.sdl_videodriver = vd;
    for (int i = 0; i < SDL_GetNumVideoDrivers(); ++i) if (!std::strcmp(SDL_GetVideoDriver(i), "mali")) probe.sdl_has_mali = true;
    probe.display_env = std::getenv("DISPLAY") || std::getenv("WAYLAND_DISPLAY");
    probe.has_dri = ::access("/dev/dri", F_OK) == 0;
    probe.disp_ok = !dual_window && ds::sdl::DispOut::available();
    probe.fb0_ok = !dual_window && ds::sdl::FbdevOut::available();
    const ds::frontend::BootPlan plan = ds::frontend::plan_boot(probe);
    for (const std::string& n : plan.notes) std::fprintf(stderr, "%s\n", n.c_str());
    vs.panel_sink = plan.panel;
    vs.want_sink = plan.want;
    if (plan.unset_videodriver) unsetenv("SDL_VIDEODRIVER");
    if (plan.headless_driver) go_headless(plan.panel == ds::frontend::Sink::Disp ? "video.sink disp" : "video.sink fbdev");
  }
  if (vs.panel_sink == ds::frontend::Sink::Disp && chunky != 0 && chunky != 2) {
    std::fprintf(stderr, "chunky %s: the display-engine tier draws chunky cells in the scaler as their mean; using mean\n", cfg.str("video.chunky").c_str());
    chunky = 2;
  }

  u32 init = SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER;
  if (audio_on || mic_on) init |= SDL_INIT_AUDIO;
  // Prefer SDL's native pipewire backend over Pulse (more daemon/wakeup cost).
  const std::string audio_driver = cfg.str("audio.driver", "pipewire");
  const bool driver_forced = std::getenv("SDL_AUDIODRIVER") != nullptr;
  if ((init & SDL_INIT_AUDIO) && !driver_forced && !audio_driver.empty()) setenv("SDL_AUDIODRIVER", audio_driver.c_str(), 1);
  // SDL3's atomic KMSDRM path (SDL2 programs run on it through sdl2-compat)
  // has no plane for a second panel: with a window on each it crashed in the
  // swap, mid-game or on the way out. The legacy path drives both. Unless the
  // environment says otherwise; SDL2 itself has no atomic path and ignores it.
  if (vs.dual_window) setenv("SDL_KMSDRM_ATOMIC", "0", 0);
#ifdef SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS
  // Pad a/b/x/y are positions (south/east/west/north) everywhere: bindings
  // and the menu's pips assume it. SDL2 otherwise uses labels on Nintendo pads.
  SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");
#endif
  if (g_kept.sdl) goto sdl_ready;   // an in-process restart: SDL is up, and the windows with it
  wait_display_gate();
  if (g_startup.gate == 0) g_startup.gate = boot_seconds();
  if (SDL_Init(init) != 0) {
    if ((init & SDL_INIT_AUDIO) && !driver_forced && !audio_driver.empty()) {
      unsetenv("SDL_AUDIODRIVER");
      if (SDL_Init(init) == 0) goto sdl_ready;
    }
    std::fprintf(stderr, "SDL_Init: %s\n", SDL_GetError());
    if (!(init & SDL_INIT_AUDIO) || SDL_Init(init & ~SDL_INIT_AUDIO) != 0) return 1;
    audio_on = mic_on = false;   // no audio subsystem: run silent
  }
sdl_ready:
  g_kept.sdl = true;
  if ((init & SDL_INIT_AUDIO) && !SDL_WasInit(SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) audio_on = mic_on = false;
  if (!g_kept.d1) { g_kept.d1 = std::make_unique<ds::sdl::Display>(); g_kept.d2 = std::make_unique<ds::sdl::Display>(); }
  ds::sdl::Display& display = *g_kept.d1;
  ds::sdl::Display& display2 = *g_kept.d2;   // dual-window: the lower panel's window
  std::vector<ds::sdl::Input::TouchRoute> touch_routes;   // DS_DUAL_SCREENS
  if (dual_window) {
    if (SDL_GetNumVideoDisplays() < 2) { std::fprintf(stderr, "--dual-window needs two video displays\n"); release_video(false); return 1; }
    // Under KMSDRM display 0 is DSI-1, the lower panel; sway orders the other way.
    const char* vd = SDL_GetCurrentVideoDriver();
    const bool kms = vd && !std::strcmp(vd, "KMSDRM");
    vs.upper_display = kms ? 1 : 0;
    vs.lower_display = kms ? 0 : 1;
    if (const char* map = std::getenv("DS_DUAL_SCREENS"); map && *map) {
      std::string err;
      if (!ds::sdl::Input::parse_dual_screens(map, vs.upper_display, vs.lower_display, touch_routes, err)) {
        std::fprintf(stderr, "DS_DUAL_SCREENS: %s\n", err.c_str()); release_video(false); return 1;
      }
      const int nd = SDL_GetNumVideoDisplays();
      if (vs.upper_display >= nd || vs.lower_display >= nd || vs.upper_display == vs.lower_display) {
        std::fprintf(stderr, "DS_DUAL_SCREENS: displays %d/%d, %d available\n", vs.upper_display, vs.lower_display, nd); release_video(false); return 1;
      }
    }
  }
  // The Vulkan pipeline cache (Device::set_pipeline_cache_file), before the
  // first window opens the device: vk_pipelines.bin in paths.cache, else
  // $XDG_CACHE_HOME/dsperate or ~/.cache/dsperate (never /tmp, RAM on a
  // handheld). The zip cache's sweep only touches unpacked games, so it
  // stays until --clear-cache.
  std::string cache_dir;   // also holds the ROM read-ahead records (rom_reads/)
  {
    std::string dir = cfg.str("paths.cache", "");
    if (dir.empty()) {
      if (const char* x = std::getenv("XDG_CACHE_HOME"); x && *x) dir = std::string(x) + "/dsperate";
      else if (const char* h = std::getenv("HOME"); h && *h) dir = std::string(h) + "/.cache/dsperate";
    }
    if (!dir.empty()) {
      for (size_t i = 1; i <= dir.size(); ++i)
        if (i == dir.size() || dir[i] == '/') ::mkdir(dir.substr(0, i).c_str(), 0755);
      const std::string file = dir + "/vk_pipelines.bin";
      if (clear_cache && std::remove(file.c_str()) == 0) std::fprintf(stderr, "cache: cleared the Vulkan pipeline cache\n");
      ds::gpu::vk::Device::set_pipeline_cache_file(file);
      cache_dir = dir;
    }
  }
  if (g_startup.sdl == 0) g_startup.sdl = boot_seconds();
  // Kept from the run before (an in-process restart) when nothing the windows were opened with has changed.
  const bool windows_kept = display.is_open() && same_windows(g_kept.vs, vs);
  if (display.is_open() && !windows_kept) { display.close(); display2.close(); }
  g_kept.vs = vs;
  if (!open_displays(vs, display, display2, windows_kept)) { release_video(false); return 1; }
  if (g_startup.displays == 0) g_startup.displays = boot_seconds();
  std::string gpu3d_refused;   // set where video.gpu3d is on and no raster starts: told on screen once the frame loop runs
  ds::u32 gpu3d_scale2_asked = 2;   // the scale last given to the raster, half units (it takes it at its next frame: Renderer3D::gpu_scale2() is the one in use)
  // Let fullscreen windows take their final size before the ROM loads (see
  // Display::settle_step); bounded, in case no configure comes.
  {
    static const std::vector<u32> blank(ds::SCREEN_W * ds::SCREEN_H, 0xFF000000u);
    const u32* const bfb[2] = {blank.data(), blank.data()};
    const Uint32 until = SDL_GetTicks() + 1000;
    for (; !windows_kept;) {   // kept windows have settled, and show the last picture until the next one
      bool done = display.settle_step(bfb);
      if (dual_window) { done = display2.settle_step(bfb) && done; sync_dual_modes(display, display2); }
      if (done || SDL_TICKS_PASSED(SDL_GetTicks(), until)) break;
      SDL_Delay(8);
    }
  }
  // The settling frames above are blank: the timeline's first frame is the first with a picture.
  if (!g_startup.logged) ds::sdl::Display::first_shown = log_first_frame;
  // Single-screen layout shows one screen (core skips the other's engine);
  // every other layout, and dual-window, shows both.
  auto apply_visibility = [&] {
    const Disp::Layout& l = display.current_layout();
    const bool single = !dual_window && l.mode == Disp::Mode::Single;
    for (int s = 0; s < 2; ++s) nds.gpu.set_screen_visible(s, !single || s == l.primary);
  };
  apply_visibility();

  // audio.jack: the headphone jack moves the sound between two ALSA PCMs, "speaker" and "headphones", which OSperate
  // defines (on the RG DS Plus they are two sound cards, so the stream itself has to move; no sound server does it
  // there). auto: only under the supervisor; elsewhere the system's own sound server follows the jack.
  ds::sdl::HeadphoneJack headphone_jack;
  const std::string jack_mode = cfg.str("audio.jack", "auto");
  const char* jack_driver = SDL_GetCurrentAudioDriver();
  const bool jack_live = audio_on && (jack_mode == "on" || (jack_mode == "auto" && g_supervised)) && jack_driver &&
                         std::strcmp(jack_driver, "alsa") == 0 && headphone_jack.open();
  const auto jack_pcm = [&] { return std::string(headphone_jack.plugged() ? "headphones" : "speaker"); };
  if (jack_live) setenv("AUDIODEV", jack_pcm().c_str(), 1);
  ds::sdl::Audio audio;
  if (audio_on) audio.open(cfg.flag("audio.native_rate", true));
  audio.set_volume(cfg.num("audio.volume", 100));
  // audio.hw_filter: the output stage in the frontend, the 10 bits in the core (the DS's alone; Spu::set_ten_bit).
  const auto apply_hw_audio = [&](bool on) { audio.set_hw_filter(on); nds.spu.set_ten_bit(on); };
  apply_hw_audio(cfg.flag("audio.hw_filter", false));
  // buffer_size (ms) supersedes latency_frames; the old key is still read
  // when buffer_size is unset.
  auto apply_audio_buffer = [&audio](const std::string& v) {
    if (v.empty() || v == "auto") { audio.set_buffer_auto(); return; }
    audio.set_buffer_ms(std::atof(v.c_str()));
  };
  if (const std::string v = cfg.str("audio.buffer_size"); !v.empty()) apply_audio_buffer(v);
  else if (const int frames = cfg.num("audio.latency_frames", 0); frames > 0)
    audio.set_buffer_ms(frames * ds::sdl::Audio::FRAME_MS);
  else audio.set_buffer_auto();
  // Not during a replay: the log carries the mic.
  ds::sdl::MicAlsa mic_alsa;
  // Opened lazily on first AUX read: on the handhelds the capture PCM
  // shares a DAI with SDL's playback stream, and a failed setup can leave
  // playback stuck. `rejected`: don't poke the same codec twice through SDL.
  bool mic_tried = !(mic_on && !replay);
  auto open_mic = [&] {
    if (mic_tried) return;
    mic_tried = true;
    if (!mic_alsa.open(ds::spu::Spu::SAMPLE_RATE, cfg.str("audio.mic_dev").c_str()) && !mic_alsa.rejected())
      audio.open_capture();
  };

  ds::sdl::Input input;
  input.set_touch_routes(std::move(touch_routes));
  input.configure(cfg);
  input.open_controllers();
  std::vector<u32> menu_fb[2] = {std::vector<u32>(ds::SCREEN_W * ds::SCREEN_H), std::vector<u32>(ds::SCREEN_W * ds::SCREEN_H)};
  {
    const std::string pl = cfg.str("cart.preload", "auto");
    ds::cart::RomSource::set_preload(pl == "true" || pl == "on" || pl == "1" ? ds::cart::RomSource::Preload::On : pl == "false" || pl == "off" || pl == "0" ? ds::cart::RomSource::Preload::Off : ds::cart::RomSource::Preload::Auto);
  }
  nds.rom_cache_dir = cfg.str("paths.cache", "");
  nds.rom_cache_max_bytes = static_cast<u64>(std::max(0, cfg.num("cart.cache_mb", 2048))) << 20;
  // off (and its old name, session): nothing kept. Unpacked into memory when
  // it fits, else to the cache and deleted when the game closes.
  const std::string cache_mode = cfg.str("cart.cache", "keep");
  const bool cache_session = cache_mode == "off" || cache_mode == "session";
  nds.rom_unzip_in_memory = cache_session;
  // Every unpacked image goes except the one this launch is about to use.
  if (clear_cache) {
    std::string keep;
    { std::ifstream f(rom_path, std::ios::binary); u8 magic[4] = {}; f.read(reinterpret_cast<char*>(magic), 4);
      if (f.gcount() == 4 && ds::cart::is_zip(magic, 4)) keep = ds::cart::zip_cache_path(rom_path); }
    u64 freed = 0;
    std::vector<std::string> dirs = {ds::cart::zip_cache_dir(rom_dir_of(rom_path))};
    if (!nds.rom_cache_dir.empty()) dirs.push_back(nds.rom_cache_dir);
    if (!cfg.str("paths.games").empty()) dirs.push_back(ds::cart::zip_cache_dir(cfg.str("paths.games")));
    for (const std::string& d : dirs) freed += ds::cart::clear_cache(d, keep);
    std::fprintf(stderr, "cache: cleared %llu MB of unpacked games\n", static_cast<unsigned long long>(freed >> 20));
  }
  // `plain`: nearest scaling with no picture effects, for text pages (pause
  // menu, loader notice) where grid/chunky/seams would blur glyphs.
  auto set_scale_targets = [&](const ds::sdl::Display::Target target[2], bool scaled, bool plain = false) {
    const bool at_source = display.effects_at_source();
    for (int i = 0; i < 2; ++i) {
      if (!scaled) { nds.gpu.set_scale_target(i, ds::gpu::Gpu::ScaleTarget{}); continue; }
      ds::gpu::Gpu::ScaleTarget st = plain || target[i].plain   // the menu's text pages, or the smaller screen under video.small_screen_fx off
          ? ds::gpu::Gpu::ScaleTarget{target[i].px, target[i].pitch, target[i].h, target[i].xrun_plain}
          : ds::gpu::Gpu::ScaleTarget{target[i].px, target[i].pitch, target[i].h, target[i].xrun, at_source || !target[i].grid ? 256u : grid, display.chunky_on(i) ? chunky : static_cast<u8>(0), chunky_thresh,
                                      at_source ? static_cast<u8>(0) : seam_blend, target[i].seam_w,
                                      static_cast<const ds::gpu::Gpu::CellMap*>((dual_window && display2.only_screen() == i ? display2 : display).cell_map(i)),
                                      vs.linear && !at_source, target[i].lin_sx, target[i].lin_wx};
      st.y_lo = target[i].y_lo; st.y_hi = target[i].y_hi;   // crop window (integer overscale)
      nds.gpu.set_scale_target(i, st);
    }
  };
  // Leaving before the frame loop, once the panels are open: torn down in the
  // same order as at the end (SDL_Quit with a GL context still up can assert).
  auto quit_early = [&](int code) {
    input.close();
    audio.close();
    release_video(false);
    return code;
  };
  // One frame of `paint` over the game's screens, dimmed (black before a
  // game has drawn anything): a notice, or the slot-2 prompt.
  auto draw_overlay_frame = [&](const std::function<void(const ds::sdl::Canvas&)>& paint) {
    const int menu_screen = dual_window ? 0 : display.current_layout().primary;
    const u32* fb[2];
    nds.gpu.resolve_split3d();
    for (int i = 0; i < 2; ++i) {
      std::memcpy(menu_fb[i].data(), nds.gpu.framebuffer(i), menu_fb[i].size() * 4);
      ds::sdl::dim_framebuffer(menu_fb[i].data(), static_cast<u32>(menu_fb[i].size()));
      fb[i] = menu_fb[i].data();
    }
    // Drawn on the panel's own pixels where writable, at panel resolution.
    const bool on_canvas = display.canvas_capable();
    if (!on_canvas) paint(ds_canvas(menu_fb[menu_screen].data()));
    ds::sdl::Display::Target target[2] = {};
    if (dual_window) sync_dual_modes(display, display2);
    bool scaled = display.begin_frame(target);
    if (dual_window) scaled = display2.begin_frame(target) && scaled;
    if (scaled) {
      set_scale_targets(target, true, true);
      for (int i = 0; i < 2; ++i) nds.gpu.scale_image(i, menu_fb[i].data());
      // Before the notice: a PiP inset must not land on top of it.
      display.finish_views();
      if (dual_window) display2.finish_views();
      ds::sdl::Display::CanvasView cv;
      if (on_canvas && display.canvas(cv)) {
        paint(ds::sdl::Canvas{cv.px, cv.pitch, cv.w, cv.h});
        // Whole canvas: nothing else redraws the letterbox around it.
        display.note_canvas_draw_all();
      }
      display.present();
      if (dual_window) display2.present();
      set_scale_targets(target, false);
    } else {
      // GPU present scales on its own: the overlay goes on its plane, as the pause menu's does.
      ds::sdl::Display::CanvasView cv;
      if (on_canvas && display.canvas(cv)) {
        paint(ds::sdl::Canvas{cv.px, cv.pitch, cv.w, cv.h});
        display.note_canvas_draw_all();
      }
      display.draw(fb);
      if (dual_window) display2.draw(fb);
    }
  };
  auto draw_notice_frame = [&](const std::string& title, const char* line2, const char* line3) {
    draw_overlay_frame([&](const ds::sdl::Canvas& c) { ds::sdl::draw_notice(c, title.c_str(), line2, line3); });
  };
  // The Vulkan raster's shaders for (aa, scale), compiled ahead of the raster's own start or rebuild
  // (Raster3D::warm) on a worker, with a notice if it takes more than a moment: the first time a setting is used
  // it is seconds on the Mali-G52, and a frozen picture with no word looked like a hang. `page`: the display is
  // already in page mode (the pause menu is up).
  // `scale2` (half units) and the kinds of raster under it: the raster runs no finer than the largest view shows
  // and at 1x where the windows cannot merge its image (gpu3d_scale2_now), so a 4x setting meets 2x on a change
  // of layout. Without MSAA those are other pipelines (from 2.5x it draws straight into the record; 1.5x and 2x
  // keep a 1x record pass; 1x neither), a second or more on the G52 the first time; with it, or already built,
  // each is a few milliseconds.
  auto warm_gpu3d = [&](bool aa, ds::u32 scale2, bool page) {
    const ds::sdl::OffRealtime off_rt;   // the worker inherits it
    std::atomic<bool> done{false};
    std::thread worker([&] {
      const bool edge = aa && nds.gpu3d.renderer().aa_edge();   // video.aa = ds: the 1x raster's own set
      ds::gpu::Raster3D::warm(aa, scale2, edge);
      if (scale2 >= 5) ds::gpu::Raster3D::warm(aa, 4, edge);
      if (scale2 >= 3) ds::gpu::Raster3D::warm(aa, 2, edge);
      done = true;
    });
    const Uint32 start = SDL_GetTicks();
    Uint32 last_step = start;
    int dots = 0;
    bool shown = false;
    while (!done) {
      SDL_PumpEvents();
      const Uint32 now = SDL_GetTicks();
      if (now - start < 300) { SDL_Delay(10); continue; }   // a setting compiled before never shows it
      if (!shown && !page) display.set_page(true);
      shown = true;
      if (now - last_step >= 250) { dots = (dots + 1) % 4; last_step = now; }
      const std::string line2 = tr("COMPILING SHADERS") + std::string(static_cast<size_t>(dots), '.');
      draw_notice_frame("GPU 3D", line2.c_str(), tr("FIRST TIME ONLY"));
      SDL_Delay(50);
    }
    worker.join();
    if (shown && !page) display.set_page(false);
  };
  // video.gpu3d (DS_GPU3D=1 overrides): the 3D layer on the GPU (Renderer3D::set_gpu).
  // After the displays: the Vulkan device opens the DRM node, and under direct
  // KMS the display must take master first. And once a notice can be drawn.
  {
    const char* g = std::getenv("DS_GPU3D");
    const bool want = g ? std::atoi(g) != 0 : cfg.flag("video.gpu3d", false);
    apply_aa(nds, cfg.str("video.aa", "false"));   // before the raster starts: its MSAA is fixed at creation
    gpu3d_scale2_asked = gpu3d_scale2_now(scale2_of(cfg.real("video.gpu3d_scale", 1.0)), display, display2, dual_window);
    nds.gpu3d.renderer().set_gpu_scale2(gpu3d_scale2_asked);   // and its scale
#if DSPERATE_PI4
    if (!std::getenv("DS_TEX_SCALE")) nds.gpu3d.renderer().set_texture_scale(static_cast<ds::u32>(std::clamp(cfg.real("video.gpu3d_textures", 1.0), 1.0, 4.0)));
#endif
    if (want) warm_gpu3d(nds.gpu3d.renderer().aa(), std::max(gpu3d_scale2_asked, scale2_of(cfg.real("video.gpu3d_scale", 1.0))), false);   // a first launch compiles its shaders: said on screen
    if (want) { std::string why; if (!nds.gpu3d.renderer().set_gpu(true, &why)) { std::fprintf(stderr, "gpu3d: unavailable (%s), drawing on the CPU\n", why.c_str()); gpu3d_refused = why.empty() ? "?" : why; } else std::fprintf(stderr, "gpu3d: on (%s)\n", nds.gpu3d.renderer().gpu_api()); }
  }
  bool rom_cancelled = false;   // the last load_rom_notice was stopped with B
  // Loads a ROM with an "unpacking" notice if it takes more than a moment.
  // Load runs on a worker; this thread pumps events (B/quit cancels) and
  // redraws the notice. Dots advance only on extraction progress.
  // ROM read-ahead (rom_ahead.h): the record of the game in the slot is written when it
  // leaves and at exit; cart.read_ahead = false (or DS_ROM_AHEAD=0) keeps recording but
  // reads nothing ahead, as does a preloaded ROM, which has it all already.
  constexpr ds::u64 kRomAheadCap = 96ull << 20;
  ds::sdl::RomReadAhead rom_ahead;
  std::string rom_ahead_file;
  auto save_rom_record = [&] {
    if (nds.cart && !rom_ahead_file.empty()) ds::sdl::RomReadAhead::save(nds.cart->source(), rom_ahead_file, kRomAheadCap);
  };
  auto start_rom_ahead = [&](const std::string& path) {
    rom_ahead_file.clear();
    if (cache_dir.empty() || !nds.cart || nds.cart->source().file_path().empty()) return;
    const std::string dir = cache_dir + "/rom_reads";
    ::mkdir(dir.c_str(), 0755);
    rom_ahead_file = dir + "/" + rom_stem(base_name(path)) + ".txt";
    const char* e = std::getenv("DS_ROM_AHEAD");
    if (e ? e[0] == '0' : !cfg.flag("cart.read_ahead", true)) return;
    if (ds::cart::RomSource::preload() == ds::cart::RomSource::Preload::On) return;
    rom_ahead.start(nds.cart->source(), ds::sdl::RomReadAhead::load(rom_ahead_file), kRomAheadCap);
  };
  auto load_rom_notice = [&](const std::string& path) -> bool {
    save_rom_record();
    rom_ahead.stop();
    const ds::sdl::OffRealtime off_rt;   // the worker inherits it
    std::atomic<bool> cancel{false}, done{false};
    std::atomic<u64> progress{0};
    bool ok = false;
    nds.rom_cancel = &cancel;
    nds.rom_progress = [](void* u, u64 bytes, u64) { static_cast<std::atomic<u64>*>(u)->store(bytes); };
    nds.rom_progress_user = &progress;
    std::thread worker([&] { ok = nds.load_rom(path); done = true; });
    const std::string title = rom_stem(base_name(path));
    const Uint32 start = SDL_GetTicks();
    Uint32 last_change = start, last_step = start;
    u64 last_progress = 0;
    int dots = 0;
    bool shown = false;
    while (!done) {
      SDL_Event e;
      while (SDL_PollEvent(&e)) input.handle(e, display, dual_window ? &display2 : nullptr);
      if (input.quit() || g_signalled || ((input.take_menu_presses() >> ds::io::Io::Button::BTN_B) & 1)) cancel = true;
      const Uint32 now = SDL_GetTicks();
      const u64 p = progress.load();
      if (p != last_progress) {
        last_progress = p; last_change = now;
        if (now - last_step >= 250) { dots = (dots + 1) % 4; last_step = now; }
      }
      if (!shown && now - start < 300) { SDL_Delay(10); continue; }   // a loose or cached game never shows it
      if (!shown) display.set_page(true);
      shown = true;
      std::string line2;
      if (cancel) line2 = tr("STOPPING");
      else if (now - last_change > 5000) line2 = tr("WAITING ON THE CARD");
      else line2 = tr("UNPACKING") + std::string(static_cast<size_t>(dots), '.');
      draw_notice_frame(title, line2.c_str(), tr("FIRST LAUNCH ONLY    B CANCELS"));
      SDL_Delay(50);
    }
    worker.join();
    if (shown) display.set_page(false);
    nds.rom_cancel = nullptr; nds.rom_progress = nullptr; nds.rom_progress_user = nullptr;
    rom_cancelled = !ok && cancel;
    if (rom_cancelled) VLOG("unpacking cancelled\n");
    if (ok) start_rom_ahead(path);
    return ok;
  };
  // A game that cannot start says why on the panel, not only in the log, and
  // waits for a button (or a minute) before the caller exits: started from a
  // launcher, the player is back in it knowing what went wrong. `why` is the
  // panel's short line (19 characters fit); the log has the details.
  auto start_failed = [&](const std::string& path, const char* why) {
    std::fprintf(stderr, "launch: %s cannot start: %s\n", path.c_str(), why);
    if (g_signalled || input.quit()) return;
    const std::string title = rom_stem(base_name(path));
    display.set_page(true);
    const Uint32 start = SDL_GetTicks();
    while (!g_signalled && !input.quit() && SDL_GetTicks() - start < 60000) {
      SDL_Event e;
      while (SDL_PollEvent(&e)) input.handle(e, display, dual_window ? &display2 : nullptr);
      // Presses in the first half second are the one that launched the game.
      if (input.take_menu_presses() && SDL_GetTicks() - start > 500) break;
      draw_notice_frame(title, why, tr("ANY BUTTON RETURNS"));
      SDL_Delay(50);
    }
    display.set_page(false);
  };
  // The panel's line for a ROM that would not load, from what the loader said.
  auto rom_failure = [](const std::string& path, const std::string& err) -> const char* {
    if (FILE* f = std::fopen(path.c_str(), "rb")) std::fclose(f);
    else return tr("FILE CANNOT BE READ");
    if (err.find("corrupt zip") != std::string::npos || err.find("not a zip") != std::string::npos) return tr("THE ZIP IS DAMAGED");
    if (err.find("no .nds") != std::string::npos) return tr("NO GAME IN THE ZIP");
    if (err.find("in the archive") != std::string::npos || err.find("the archive is") != std::string::npos ||
        err.find("compression method") != std::string::npos) return tr("ZIP NOT SUPPORTED");
    return tr("NOT A DS GAME");
  };
  auto discard_session_cache = [&] {
    if (cache_session && !nds.rom_cache_path.empty()) { ds::cart::remove_cached(nds.rom_cache_path); nds.rom_cache_path.clear(); }
  };
  // ROM goes in after the display is open, so a slow unpack shows the notice.
  const bool rom_is_cia = is_cia_container(rom_path);
  auto load_shortcut_title = [&](const std::string& path) -> bool {
    ds::io::NandShortcut sc;
    std::string err;
    if (!ds::io::read_shortcut(path, sc)) { std::fprintf(stderr, "dsi: %s is not a NAND title shortcut\n", path.c_str()); return false; }
    if (!sc.from(nds.dsi_nand)) { std::fprintf(stderr, "dsi: %s was made from another NAND than %s\n", path.c_str(), shortcut_nand.c_str()); return false; }
    if (!nds.load_dsi_nand_title(sc.title_lo, &err)) { std::fprintf(stderr, "dsi: %s: %s\n", path.c_str(), err.c_str()); return false; }
    return true;
  };
  // From the ROM to the starting state: still off the real-time class (startup_off_rt
  // above). Inflating a big zipped ROM alone can outlast RLIMIT_RTTIME.
  // A bad dump stops a game named on the command line. Not the game list standing in for the menu
  // (its notice names the dump), nor a game picked there (DSPERATE_PICKED, set for the restart):
  // those go on with the stand-ins, as with no dump at all.
  const bool picked_from_list = std::getenv("DSPERATE_PICKED") != nullptr;
  unsetenv("DSPERATE_PICKED");
  if (!bios_error.empty() && !no_firmware && !picked_from_list) {
    start_failed(rom_path, bios_error.find("firmware") != std::string::npos ? tr("FIRMWARE IS BAD") : tr("DS BIOS IS BAD"));
    return quit_early(1);
  }
  if (dsi_hle && rom_shortcut) {
    if (!load_shortcut_title(rom_path)) { return quit_early(1); }
  } else if (dsi_hle && rom_is_cia) {
    std::vector<ds::u8> srl;
    std::string err;
    if (!ds::io::read_dsiware(rom_path, srl, &err) || !nds.load_rom_image(std::move(srl))) { std::fprintf(stderr, "dsi: %s: %s\n", rom_path.c_str(), err.c_str()); return quit_early(1); }
  } else if (!boot_firmware && !load_rom_notice(rom_path)) {
    std::fprintf(stderr, "could not read %s\n", rom_path.c_str());
    if (!rom_cancelled) start_failed(rom_path, rom_failure(rom_path, nds.rom_error));
    return quit_early(1);
  }
  auto prepare_dsiware = [&]() -> bool {
    std::string err;
    std::vector<std::string> made;
    nds.dsi_font_path = dsi_font ? std::string(dsi_font) : cfg.str("paths.dsi_font");
    if (!nds.dsi_font_path.empty() && !std::filesystem::exists(nds.dsi_font_path)) {
      std::fprintf(stderr, "dsi: font %s not found; using DSperate's own\n", nds.dsi_font_path.c_str());
      nds.dsi_font_path.clear();
    }
    ds::bios::UserSettings owner = user;   // [user]; a real firmware's own settings when the two are one owner
    if (owner_sync && !nds.firmware_synthetic) nds.read_user_settings(owner);
    if (!nds.prepare_dsi_hle(owner, &err, &made)) { std::fprintf(stderr, "dsi: %s\n", err.c_str()); return false; }
    for (const std::string& m : made) std::fprintf(stderr, "dsi: %s\n", m.c_str());
    return true;
  };
  if (dsi_hle && !prepare_dsiware()) { return quit_early(1); }
  // Firmware boot: BootMenu.nds beside the config wins if present, else a
  // built-in loader cart is assembled in memory. Not while autoloading DSiWare.
  if (boot_firmware && (!dsi_mode || (!dsi_hle && (!dsi_title || dsi_menu)))) {
    if (nds.load_rom(rom_path.c_str())) {
      VLOG("loader cart: %s\n", rom_path.c_str());
    } else if (cfg.flag("loader.card", true) &&
               nds.load_rom_image(ds::sdl::build_loader_cart(cfg.str("loader.title", "Game Menu"),
                                                             cfg.str("loader.subtitle", "Dariragan! Dagozuban!")))) {
      VLOG("loader cart: built in\n");
    } else {
      VLOG("loader cart: none; the slot stays empty\n");
    }
  }
  // Merge again now the game code is known (first time for a zip).
  if (nds.cart) {
    merge_game_config(nds.cart->header().game_code, rom_path);
    VLOG("game: %.12s [%.4s]\n", nds.cart->header().game_title, nds.cart->header().game_code);
    if (!nds.rom_zip_entry.empty()) VLOG("zip: %s\n", nds.rom_zip_entry.c_str());
  }
  Session session;
  session.open(nds, cfg, rom_path, save_arg);

  cfg.set("video.aa", aa_ds(cfg.str("video.aa", "false")) ? "ds" : aa_on(cfg.str("video.aa", "false")) ? "true" : "false");
  apply_aa(nds, cfg.str("video.aa", "false"));
  apply_colour(nds, cfg.str("video.colour", "off"));
  if (!boot_firmware || nds.dsi) nds.setup_direct_boot();   // on a DSi this is the NAND boot
  if (nds.dsi && dsi_title_lo && !dsi_menu) nds.dsi_autoload(dsi_title_lo);
  // Off in the core by default for reproducibility. Not under --replay: a
  // game reading the date would replay differently each time.
  // The console's own clock: where its settings last set it, as an offset from the host's (emu.rtc_offset, seconds).
  if (!replay) nds.io.set_rtc_offset(std::strtoll(cfg.str("emu.rtc_offset", "0").c_str(), nullptr, 10));
  if (!replay || rtc_host) nds.io.start_rtc_clock();
  else VLOG("rtc: frozen for the replay\n");
  if (replay && rtc_host) std::fprintf(stderr, "rtc: --rtc-host over a replay; this run is not reproducible\n");
#if DSPERATE_JIT
  if (jit && !ds::jit::attach(nds, true, true)) return quit_early(1);
  // The DS menu boots under per-instruction budget checks: block-granularity
  // overshoot can intermittently stop it booting. Dropped once a game
  // launches; not the DSi Menu, which runs fine without it.
  if (jit && boot_firmware && !nds.dsi) { ds::jit::set_strict(true); VLOG("jit: strict timing for the firmware\n"); }
#else
  (void)jit;
#endif
  // Slot 2, before anything runs: a game that reads GBA games looks for one
  // in its first frames. Under --record/--replay nothing is asked and auto
  // rumble stays out, so a run is the same on any controller.
  const bool slot2_fixed = record || replay;
  // What slot 2 holds this session: the GBA game at `gba` (empty: none),
  // else the Rumble Pak when slot2.rumble wants one. Replaces what was there.
  ds::sdl::MotionSource motion;
  apply_camera_image(nds, cfg);   // whatever the console is now: a later launch may be a DSi
  auto rumble_wanted = [&] {
    const std::string r = cfg.str("slot2.rumble", "auto");
    return r == "on" || (r == "auto" && !slot2_fixed && input.has_rumble());
  };
  // A prompt before the game starts: `rows` to pick from, then a "don't ask
  // again" toggle. A picks; B (and a quit) gives `on_back` with nothing kept.
  auto run_picker = [&](const char* title, const char* note, const std::vector<std::string>& rows, int sel,
                        const char* remember_label, const char* hint, int on_back, bool& remember) -> int {
    const int toggle = static_cast<int>(rows.size());
    std::vector<std::string> shown = rows;
    bool moving = false;
    int picked = -1;
    remember = false;
    Uint32 moved_at = SDL_GetTicks(), drawn_at = 0;
    input.set_menu_open(true);
    display.set_page(true);
    for (bool dirty = true; picked < 0;) {
      SDL_Event e;
      while (SDL_PollEvent(&e)) input.handle(e, display, dual_window ? &display2 : nullptr);
      if (input.quit() || g_signalled) { picked = on_back; remember = false; break; }
      using B = ds::io::Io::Button;
      const u32 p = input.take_menu_presses();
      const auto pressed = [&](u32 b) { return ((p >> b) & 1) != 0; };
      if (pressed(B::BTN_UP) || pressed(B::BTN_DOWN)) {
        sel = (sel + (pressed(B::BTN_UP) ? toggle : 1)) % (toggle + 1);
        moved_at = SDL_GetTicks();
        dirty = true;
      }
      if (pressed(B::BTN_A)) {
        if (sel == toggle) { remember = !remember; dirty = true; }
        else picked = sel;
      }
      if (pressed(B::BTN_B)) { picked = on_back; remember = false; }
      // Redrawn now and then even unchanged: right after startup a Wayland
      // window can drop the first frames committed before it is configured.
      if ((dirty || moving || SDL_GetTicks() - drawn_at >= 200) && picked < 0) {
        dirty = false;
        drawn_at = SDL_GetTicks();
        draw_overlay_frame([&](const ds::sdl::Canvas& c) {
          moving = ds::sdl::draw_picker(c, title, note, shown, sel, remember, remember_label, hint, SDL_GetTicks() - moved_at);
        });
        display.flush();
        if (dual_window) display2.flush();
      }
      SDL_Delay(moving ? 30 : 10);
    }
    (void)input.take_actions();   // a hotkey pressed over the prompt is not for the game
    input.set_menu_open(false);
    display.set_page(false);
    return picked;
  };
  // Keeps `key` = `value` in the game's own file ("don't ask again").
  auto remember_for_game = [&](const char* key, const std::string& value) {
    cfg.set(key, value);
    if (session.game_ini.empty()) return;
    if (!ds::sdl::Config::store(session.game_ini, key, value)) std::fprintf(stderr, "settings: cannot write %s\n", session.game_ini.c_str());
    else VLOG("settings: %s = %s kept for this game in %s\n", key, value.c_str(), session.game_ini.c_str());
  };
  // Which save file a game uses (save_file.h). `stems`: the saves folder's
  // <name> first, then the one beside the ROM. `key` forces a kind; under auto
  // the one file there is is used, several are offered (under --record or
  // --replay, the first of `kinds` found, so a run starts the same way).
  auto choose_save_file = [&](const char* key, const std::vector<ds::sdl::SaveKind>& kinds, const std::vector<std::string>& stems,
                              const char* what) -> std::string {
    using ds::sdl::SaveKind;
    const std::string setting = cfg.str(key, "auto");
    const std::vector<ds::sdl::SaveFile> found = ds::sdl::find_saves(stems, kinds);
    SaveKind forced;
    if (ds::sdl::parse_save_kind(setting, forced) && std::find(kinds.begin(), kinds.end(), forced) != kinds.end()) {
      for (const ds::sdl::SaveFile& f : found)
        if (f.kind == forced) return f.path;
      const std::string made = stems[0] + ds::sdl::save_ext(forced);
      VLOG("%s: %s = %s and there is none yet; the first save makes %s\n", what, key, setting.c_str(), made.c_str());
      return made;
    }
    if (setting != "auto") std::fprintf(stderr, "%s: %s = %s is not one of auto | %s; auto\n", what, key, setting.c_str(), kinds.size() == 3 ? "sav | dsv | srm" : "sav | srm");
    if (found.empty()) return stems[0] + ".sav";
    if (found.size() == 1) return found[0].path;
    if (slot2_fixed) {
      std::fprintf(stderr, "%s: several save files; %s for the recording or replay\n", what, found[0].path.c_str());
      return found[0].path;
    }
    const int def = ds::sdl::newest_save(found);
    std::vector<std::string> rows;
    for (const ds::sdl::SaveFile& f : found) {
      const char* tag = f.kind == SaveKind::Dsv ? tr("DRASTIC") : f.kind == SaveKind::Srm ? tr("RETROARCH") : tr("RAW");
      std::string ext = ds::sdl::save_ext(f.kind);
      for (char& c : ext) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      char when[32] = "";
      const std::time_t t = static_cast<std::time_t>(f.mtime);
      if (const std::tm* tm = std::localtime(&t)) std::strftime(when, sizeof when, "%Y-%m-%d %H:%M", tm);
      const uint64_t kb = (f.bytes + 1023) / 1024;
      std::string row = std::string(tag) + " (" + ext + ")  " + when + "  " + std::to_string(kb) + " KB";
      if (f.blank) row += std::string("  ") + tr("BLANK");
      if (f.compressed) row += std::string("  ") + tr("COMPRESSED");
      if (f.beside_rom) row += std::string("  ") + tr("BESIDE THE ROM");
      rows.push_back(row);
    }
    bool remember = false;
    const int picked = run_picker(tr("SAVE FILE"), tr("THIS GAME HAS MORE THAN ONE SAVE"), rows, def, tr("DON'T ASK AGAIN FOR THIS GAME"),
                                  tr("A USE THIS SAVE   B THE NEWEST"), def, remember);
    const ds::sdl::SaveFile& f = found[static_cast<size_t>(picked)];
    std::fprintf(stderr, "%s: using %s; the other save files are left alone\n", what, f.path.c_str());
    if (remember) remember_for_game(key, ds::sdl::save_kind_name(f.kind));
    return f.path;
  };
  auto choose_cart_save = [&]() -> std::string {
    if (session.sav_pinned || !nds.cart) return session.sav;
    using ds::sdl::SaveKind;
    return choose_save_file("emu.save_file", {SaveKind::Sav, SaveKind::Dsv, SaveKind::Srm},
                            {strip_ext(save_path(session.rom_path, cfg.str("paths.saves"))), rom_stem(session.rom_path)}, "save");
  };
  auto fill_slot2 = [&](const std::string& gba) {
    nds.slot2.reset();
    session.gba_sav.clear();
    input.set_guitar_grip(false);
    motion.close();
    input.set_motion_stick("");
    if (nds.dsi || !nds.cart) return;
    if (!gba.empty()) {
      using ds::sdl::SaveKind;
      std::string sav = choose_save_file("slot2.gba_save_file", {SaveKind::Sav, SaveKind::Srm},
                                         {strip_ext(gba_save_path(gba, cfg)), rom_stem(gba)}, "slot2");
      std::vector<u8> save;
      std::string err;
      if (ds::sdl::read_save_file(sav, save, err) == ds::sdl::ReadResult::Error) {
        // Not written to either: the game's first save would replace one nobody has seen.
        std::fprintf(stderr, "slot2: %s; the GBA game runs without its save, and nothing is written\n", err.c_str());
        sav.clear();
        save.clear();
      }
      if (std::unique_ptr<ds::slot2::GameCart> g = ds::slot2::load_game_with_save(gba, std::move(save), err)) {
        g->set_light_level(cfg.num("slot2.solar", 5));
        std::fprintf(stderr, "slot2: %s [%s], save %s%s\n", rom_stem(base_name(gba)).c_str(), g->game_code(),
                     ds::slot2::save_type_name(g->save_type()), g->solar_sensor() ? ", solar sensor" : "");
        session.gba_sav = sav;
        nds.slot2 = std::move(g);
        return;
      }
      std::fprintf(stderr, "slot2: %s\n", err.c_str());
    }
    // The Guitar Hero games refuse to start without their grip. Its frets
    // are in the input log, so it goes in under --record/--replay too.
    if (cfg.str("slot2.guitar_grip", "auto") != "off" && ds::slot2::uses_guitar_grip(nds.cart->header().game_code)) {
      nds.slot2 = std::make_unique<ds::slot2::GuitarGrip>();
      input.set_guitar_grip(true);
      VLOG("slot2: Guitar Grip\n");
      return;
    }
    // A motion accessory: asked for, or the one game that will not start without its pack.
    const std::string mo = cfg.str("slot2.motion", "auto");
    const bool mo_auto = mo == "auto" && !slot2_fixed && ds::slot2::uses_motion_pack(nds.cart->header().game_code);
    if (mo == "retail" || mo == "homebrew" || mo_auto) {
      using MP = ds::slot2::MotionPak;
      nds.slot2 = std::make_unique<MP>(mo == "homebrew" ? MP::Model::Homebrew : MP::Model::Retail);
      motion.open(cfg.str("slot2.motion_source", "auto"), cfg.str("slot2.motion_matrix", ""), input.pad_has_motion());
      // Tilted by a stick, that stick is the accessory's: on a handheld with one stick it is the pen's otherwise.
      const std::string stick = cfg.str("slot2.motion_stick", "right") == "left" ? "left" : "right";
      if (motion.kind() == ds::sdl::MotionSource::Kind::Stick) input.set_motion_stick(stick);
      std::fprintf(stderr, "slot2: %s, tilt from %s\n", mo == "homebrew" ? "DS Motion Card" : "DS Motion Pack",
                   motion.kind() == ds::sdl::MotionSource::Kind::Stick ? ("the " + stick + " stick").c_str() : motion.name().c_str());
      return;
    }
    if (rumble_wanted()) {
      nds.slot2 = std::make_unique<ds::slot2::RumblePak>();
      VLOG("slot2: Rumble Pak\n");
    }
  };
  // The GBA game for slot 2: slot2.gba, unless the game reads GBA games,
  // some are in paths.gba_games and slot2.ask says to offer them first.
  auto choose_slot2 = [&]() -> std::string {
    const std::string fixed = gba_path(cfg);
    if (nds.dsi || !nds.cart || slot2_fixed || !cfg.flag("slot2.ask", true)) return fixed;
    const std::vector<ds::sdl::Menu::GameEntry> offers = gba_offers(nds, cfg);
    if (offers.empty()) return fixed;
    std::vector<std::string> rows;
    int sel = 0;
    for (size_t i = 0; i < offers.size(); ++i) {
      rows.push_back(offers[i].title);
      if (offers[i].path == fixed) sel = static_cast<int>(i);
    }
    rows.push_back(rumble_wanted() ? tr("NO GBA GAME (RUMBLE PAK)") : tr("NO GBA GAME"));
    const int none = static_cast<int>(rows.size()) - 1;
    if (cfg.str("slot2.gba") == "none") sel = none;
    bool remember = false;
    const int picked = run_picker(tr("GBA CARTRIDGE"), tr("THIS GAME SUPPORTS THESE"), rows, sel, tr("DON'T ASK AGAIN FOR THIS GAME"),
                                  tr("A INSERT   B NO GBA GAME"), none, remember);
    const std::string path = picked < none ? offers[static_cast<size_t>(picked)].path : std::string();
    if (remember && !session.game_ini.empty()) {
      remember_for_game("slot2.ask", "false");
      remember_for_game("slot2.gba", path.empty() ? "none" : gba_setting(path, cfg));
    }
    return path;
  };
  fill_slot2(choose_slot2());
  session.sav = choose_cart_save();
  // A replay must start from the same battery save every time, so it's loaded read-only.
  if (!load_save(nds, session.sav)) { start_failed(rom_path, tr("SAVE CANNOT BE READ")); return quit_early(1); }
  const bool save_readonly = replay != nullptr;
  if (save_readonly) VLOG("save: read-only for the replay\n");

  ds::input::Log log;
  if (record && replay) { std::fprintf(stderr, "--record and --replay are exclusive\n"); return quit_early(2); }
  if (record && !log.open_write(record)) { std::fprintf(stderr, "cannot write %s\n", record); return quit_early(1); }
  if (replay) {
    if (!log.open_read(replay)) { std::fprintf(stderr, "cannot read %s\n", replay); return quit_early(1); }
    VLOG("replay: %u frames from %s\n", log.frames(), replay);
  }
  // After the battery save (the game goes on from the state's save memory;
  // the file is left alone until the game writes) and after the replay log
  // opens (can wind forward to the state's frame). Skipped under
  // replay/recording, since the log runs inputs from boot.
  const std::string autoload = load_state || log.reading() || log.writing()
                                   ? std::string()
                                   : autoload_path(nds, session.states_dir, cfg.flag("emu.autoload", false));
  if (load_state || !autoload.empty()) {
    const char* start_state = load_state ? load_state : autoload.c_str();
    bool got_layout = false;
    Disp::Layout state_layout = layout;
    // Unreadable --load-state fails the run; an unreadable auto state just boots normally.
    if (!load_state_file(nds, start_state, state_layout, got_layout)) {
      if (load_state) { start_failed(rom_path, tr("STATE NOT LOADED")); return quit_early(1); }
    } else {
      if (!load_state) std::fprintf(stderr, "state: autoloaded %s\n", start_state);
      // The state's view replaces the config's, dual-window aside, unless video.state_layout is off.
      if (got_layout && cfg.flag("video.state_layout", true)) {
        layout = state_layout;
        if (!dual_window) { display.set_layout(layout); apply_visibility(); }
      }
      // A log made from this state starts at its frame; one from boot winds forward to it.
      if (log.reading() && !log.wind_to(nds.frame_count))
        std::fprintf(stderr, "replay: the log starts at frame %u, after this state's %llu; it will not line up\n", log.start(), static_cast<unsigned long long>(nds.frame_count));
      if (log.writing()) log.set_start(static_cast<u32>(nds.frame_count));
    }
  }
  startup_off_rt.reset();
  // DS_GPU_KWORKERS=N: the kernel's GPU job kworkers at SCHED_FIFO N while the game runs (host_hold.h).
  ds::sdl::GpuJobWorkers gpu_kworkers;
  if (const char* e = std::getenv("DS_GPU_KWORKERS"); e && std::atoi(e) > 0) std::fprintf(stderr, "gpu kworkers: %d raised to SCHED_FIFO %d\n", gpu_kworkers.start(std::atoi(e)), std::atoi(e));
  ds::sdl::Lid lid;
  if (!replay) lid.open();
  // The host's battery, read every 2 s (sysfs; cheap). Never under --record/--replay: the guest would
  // see a level the replay cannot reproduce.
  ds::sdl::HostBattery host_battery;
  const bool battery_live = !replay && !record && cfg.flag("emu.host_battery", true) && host_battery.open();
  if (battery_live) VLOG("battery: %s\n", host_battery.name().c_str());
  u32 battery_wait = 0;   // frames to the next read
  // The panels' backlights follow the console's: its level (emu.brightness, 1-5, the DSi Menu's button and the
  // settings row moving it together) and each screen's on/off. emu.host_backlight: auto runs them only under
  // OSperate's supervisor, where nothing else does; elsewhere the system's own brightness is left alone.
  ds::sdl::HostBacklight host_backlight;
  // The power LED is the console's: green, red blinking once its battery reads low (emu.host_leds).
  ds::sdl::HostLeds host_leds;
  const std::string leds_mode = cfg.str("emu.host_leds", "auto");
  const bool leds_live = !replay && !record && (leds_mode == "on" || (leds_mode == "auto" && g_supervised)) && host_leds.open();
  const std::string backlight_mode = cfg.str("emu.host_backlight", "auto");
  const bool backlight_live = !replay && !record && (backlight_mode == "on" || (backlight_mode == "auto" && g_supervised)) &&
                              host_backlight.open();
  int bl_level = std::clamp(cfg.num("emu.brightness", 4), 1, 5);
  // Which backlight lights which screen: KMS numbers the panels as the backlights are ordered (display 0 is DSI-1),
  // sway the other way (see vs.upper_display). One panel showing both screens is dark only when both are.
  int bl_index[2] = {0, 0};   // upper, lower
  if (backlight_live && dual_window && host_backlight.count() >= 2) {
    const char* vd = SDL_GetCurrentVideoDriver();
    const bool kms = vd && !std::strcmp(vd, "KMSDRM");
    const auto index_of = [&](int d) { return kms ? d : host_backlight.count() - 1 - d; };
    bl_index[0] = index_of(vs.upper_display);
    bl_index[1] = index_of(vs.lower_display);
  }
  if (backlight_live) {
    host_backlight.restore_level = !g_supervised;   // under ROCKNIX, the system's level comes back on quitting
    host_backlight.set_level(bl_level);
    nds.io.set_backlight_level(bl_level);
  }
  // Under the supervisor the volume keys are the console's. On a DSi they press its own keys, and its level (BPTWL
  // 0x40, which it keeps through resets) is what plays; on a DS they walk the same 32 steps. audio.console_volume
  // carries the level from run to run, and from the DSi Menu to a DS game started from it.
  ds::sdl::VolumeKeys volume_keys;
  const bool volume_live = g_supervised && !replay && !record;
  if (volume_live) volume_keys.open();
  int console_volume = std::clamp(cfg.num("audio.console_volume", 20), 0, 31);
  int volume_applied = -1;
  u64 volume_store_at = 0;   // written to the config once the keys have been still a second
  if (volume_live) nds.io.set_dsi_volume(console_volume);
  const auto update_volume = [&] {
    if (!volume_live) return;
    const u64 now = SDL_GetTicks64();
    for (int steps = volume_keys.poll(now); steps; steps += steps > 0 ? -1 : 1) {
      if (nds.dsi) nds.io.dsi_volume_button(steps > 0);
      else console_volume = ds::io::Io::volume_step(console_volume, steps > 0);
    }
    if (nds.dsi) console_volume = nds.io.dsi_volume();
    if (console_volume == volume_applied) {
      if (volume_store_at && now >= volume_store_at) {
        volume_store_at = 0;
        cfg.set("audio.console_volume", std::to_string(console_volume));
        if (!ds::sdl::Config::store(global_ini, "audio.console_volume", std::to_string(console_volume)))
          std::fprintf(stderr, "settings: cannot write %s\n", global_ini.c_str());
      }
      return;
    }
    if (volume_applied >= 0) volume_store_at = now + 1000;
    volume_applied = console_volume;
    audio.set_gain_q16(ds::sdl::console_gain_q16(console_volume));
    VLOG("volume: %d of 31\n", console_volume);
  };
  update_volume();
  const auto update_jack = [&] {
    if (!jack_live || !headphone_jack.poll(SDL_GetTicks64())) return;
    VLOG("audio: headphones %s\n", headphone_jack.plugged() ? "in" : "out");
    audio.reopen(jack_pcm());
  };
  // The console setting its own clock (the firmware's settings, a DSi's System Settings) is kept: as the offset
  // from the host's clock, or under OSperate's supervisor (emu.rtc_system_clock = auto) by moving the handheld's own
  // clock and hardware RTC, the offset going back to 0. Once a frame; never for a replay or a recording.
  const std::string rtc_system_mode = cfg.str("emu.rtc_system_clock", "auto");
  const bool rtc_system = rtc_system_mode == "true" || (rtc_system_mode == "auto" && g_supervised);
  u32 rtc_sets_seen = nds.io.rtc_sets();
  const auto update_clock = [&] {
    if (replay || record || nds.io.rtc_sets() == rtc_sets_seen) return;
    rtc_sets_seen = nds.io.rtc_sets();
    s64 offset = nds.io.rtc_offset_now();
    if (rtc_system && offset != 0) {
      std::string err;
      if (ds::sdl::shift_system_clock(offset, err)) {
        std::fprintf(stderr, "clock: the console set the handheld's clock (%+lld s)\n", static_cast<long long>(offset));
        offset = 0;
      } else {
        std::fprintf(stderr, "clock: %s; kept as an offset\n", err.c_str());
      }
    }
    nds.io.set_rtc_offset(offset);
    VLOG("clock: offset %lld s\n", static_cast<long long>(offset));
    cfg.set("emu.rtc_offset", std::to_string(offset));
    if (!ds::sdl::Config::store(global_ini, "emu.rtc_offset", std::to_string(offset)))
      std::fprintf(stderr, "settings: cannot write %s\n", global_ini.c_str());
  };
  auto bl_seen = nds.io.backlight();   // only the console's changes count: a reset's registers are not a setting
  int bl_off_frames[2] = {0, 0};
  bool lid_dark = false;   // the real lid is shut over a console that may stay awake: both screens dark at once
  // Once a frame, and behind the paused menu. A screen goes dark once the console has kept it off for half a second
  // (the DS firmware blinks both at boot); every screen is lit while a menu is up.
  const auto update_backlight = [&](bool menu_up) {
    if (!backlight_live) return;
    const auto g = nds.io.backlight();
    if (g.level != bl_seen.level) {
      bl_seen.level = g.level;
      if (g.level != bl_level) {   // the console changed it: the DSi Menu's brightness button, a DS Lite's firmware
        bl_level = g.level;
        host_backlight.set_level(bl_level);
        cfg.set("emu.brightness", std::to_string(bl_level));
        if (!ds::sdl::Config::store(global_ini, "emu.brightness", std::to_string(bl_level)))
          std::fprintf(stderr, "settings: cannot write %s\n", global_ini.c_str());
      }
    }
    const bool lit[2] = {g.upper || menu_up || hold_picture, g.lower || menu_up || hold_picture};
    for (int i = 0; i < 2; ++i) bl_off_frames[i] = lit[i] ? 0 : std::min(bl_off_frames[i] + 1, 1000);
    const bool on[2] = {!lid_dark && bl_off_frames[0] < 30, !lid_dark && bl_off_frames[1] < 30};
    if (bl_index[0] == bl_index[1]) host_backlight.set_power(bl_index[0], on[0] || on[1]);
    else for (int i = 0; i < 2; ++i) host_backlight.set_power(bl_index[i], on[i]);
  };
  // Under the supervisor, the lid and the power key put the handheld to sleep, once the console has gone to sleep
  // itself (its lid sound played). OSperate/docs/contract.md, the control socket.
  const bool sleep_ctl = g_supervised && g_control >= 0 && !replay && !record;
  ds::sdl::PowerKey power_key;
  if (sleep_ctl) power_key.open();
  bool host_lid_closed = false;   // the lid as the guest is shown it (a close held for Lid::kMinClosedFrames)
  bool key_closed = false;        // the console's lid is closed for a power-key press, not the real one
  bool entering_sleep = false;
  // A game that stays awake under a closed lid may be played that way (shoulder buttons through the hinge): it
  // runs on in the dark for kLidAwakeMs, counted again whenever it answers a press. Its answer is the one the
  // player could notice: a sound started within kAnswerMs of the press. A power-key press gets kKeyAwakeMs.
  constexpr u64 kLidAwakeMs = 120000, kKeyAwakeMs = 3000, kAnswerMs = 1000;
  u16  sleep_buttons = 0;
  u64  answer_until = 0, answer_key_ons = 0;
  u64  sleep_asked_at = 0, console_asleep_at = 0, suspend_retry_at = 0;
  int battery_pct = -2; bool battery_chg = false;
  std::vector<s16> mic, mic_raw;
  // ADC sits well off zero; one-pole DC blocker, ~25 Hz at 32768 Hz.
  // audio.mic_gain scales what remains (default 0.5).
  double dc = 0.0;
  // Noise gate: floor is the slowest-rising rms seen; a frame under
  // audio.mic_gate times it (default 5, 0 = off) is sent as silence. Only
  // while the game reads the touchscreen controller's AUX input (loudness
  // detection): a recording through the DSi's microphone FIFO or DSP keeps
  // every frame, as gating it cut speech into 16 ms pieces.
  const double mic_gate = cfg.real("audio.mic_gate", 5.0);
  double mic_floor = 1e9;
  const double mic_gain = cfg.real("audio.mic_gain", 0.5);
  ds::sdl::MicQueue mic_queue(double(ds::spu::Spu::SAMPLE_RATE) * ds::CYCLES_PER_FRAME / ds::ARM9_CLOCK_HZ);   // ~547.7 a frame

  // Wall-clock pacing when there is no audio queue to pace against.
  const double frame_ns = 1e9 * ds::CYCLES_PER_FRAME / ds::ARM9_CLOCK_HZ;
  ds::sdl::Pacer pacer(frame_ns);
  // emu.pacing: a polling governor reads "sleep" as idle and clocks down
  // under us; "busy" holds the core to the deadline instead (idle power
  // cost, read-only on sysfs). "auto" (default) is "busy" exactly when a
  // polling governor is in charge.
  {
    const std::string pacing = cfg.str("emu.pacing", "auto");
    std::string gov;
    const bool polls = ds::sdl::host_governor_polls(&gov);
    const bool busy = pacing == "busy" || (pacing != "sleep" && pacing != "off" && polls);
    pacer.set_busy_wait(busy);
    if (busy) VLOG("pacing: busy-wait to the deadline (governor %s%s)\n",
                   polls ? gov.c_str() : ds::sdl::cpu_governor().c_str(),
                   pacing == "busy" ? ", asked for" : ": it decides by polling load");
    else VLOG("pacing: sleep to the deadline (governor %s)\n", ds::sdl::cpu_governor().c_str());
  }
  // emu.rt_relief (default on): stay under the kernel's RT bandwidth cap
  // (sched_rt_runtime_us/period_us). The kernel's lump reclaim would show as
  // a periodic hitch; this gives it back a frame at a time instead.
  if (cfg.flag("emu.rt_relief", true)) {
    const auto sysctl_num = [](const char* path) -> double {
      std::FILE* f = std::fopen(path, "r");
      if (!f) return 0.0;
      double v = 0.0;
      if (std::fscanf(f, "%lf", &v) != 1) v = 0.0;
      std::fclose(f);
      return v;
    };
    const double runtime_us = sysctl_num("/proc/sys/kernel/sched_rt_runtime_us");
    const double period_us = sysctl_num("/proc/sys/kernel/sched_rt_period_us");
    int policy = 0; sched_param sp{};
    const bool rt = pthread_getschedparam(pthread_self(), &policy, &sp) == 0 && (policy == SCHED_RR || policy == SCHED_FIFO);
    if (!rt || std::getenv("DS_EMU_OTHER")) VLOG("rt relief: not needed, this thread is not real-time\n");
    else if (runtime_us < 0 || period_us <= 0) VLOG("rt relief: not needed, the real-time class is uncapped\n");
    else if (runtime_us >= period_us) VLOG("rt relief: not needed, the cap is not a cap (%.0f of %.0f us)\n", runtime_us, period_us);
    else {
      pacer.set_rt_relief(runtime_us / period_us, period_us * 1000.0);
      VLOG("rt relief: the real-time class is capped at %.1f %% of every %.0f ms; giving the rest back a frame at a time\n",
           100.0 * runtime_us / period_us, period_us / 1000.0);
    }
  }
  // "auto" (default): the console's own 59.8261 Hz. 60 is what a player
  // means by "60 fps" (slightly fast; absorbed by rate control). "off" still
  // presents/plays sound, just doesn't pace. emu.speed multiplies the result.
  int speed_pct = cfg.num("emu.speed", 100);
  std::string limiter_mode = cfg.str("emu.limiter", "auto");
  bool limiter_off = false;
  // Limiter, speed percent and fast forward all write this one scale factor.
  double base_scale = 1.0;
  double frame_budget_ms = frame_ns / 1e6;   // one frame at the rate now in force; adaptive frameskip's budget
  auto apply_limiter = [&] {
    // Anything unrecognised falls back to the console's own rate.
    double hz = 0.0;
    if (limiter_mode == "off" || limiter_mode == "unlimited") { limiter_off = true; }
    else {
      limiter_off = false;
      const double parsed = std::atof(limiter_mode.c_str());
      hz = parsed >= 1.0 && parsed <= 1000.0 ? parsed : 0.0;
    }
    const double period_ns = hz > 0.0 ? 1e9 / hz : frame_ns;
    speed_pct = speed_pct > 0 ? std::clamp(speed_pct, 25, 400) : 100;
    const double scale = speed_pct / 100.0;
    base_scale = frame_ns / period_ns * scale;
    frame_budget_ms = period_ns / 1e6 / scale;
    // Unlimited is the exception: audio keeps the console's rate and the
    // drop path deals with the surplus, as for fast forward.
    audio.set_speed(limiter_off ? 1.0 : base_scale);
    pacer.reset();
  };
  apply_limiter();
  const double ticks_per_ns = static_cast<double>(SDL_GetPerformanceFrequency()) / 1e9;

  ds::u32 gpu3d_scale2 = scale2_of(cfg.real("video.gpu3d_scale", 1.0));   // video.gpu3d_scale in half units; what the raster runs at is gpu3d_scale2_now()
  const bool show_fps = std::getenv("DS_FPS") != nullptr;
  // Same 60-frame measurement as the DS_FPS log line; holds the last value between measurements.
  bool fps_osd = cfg.flag("video.fps", false);
  int fps_value = 0;                        // last measured, 0..999
  Uint64 fps_mark = SDL_GetPerformanceCounter();
  Uint64 emu_ticks = 0, draw_ticks = 0, wait_ticks = 0, fps_pace_ticks = 0;   // wait: blocked in begin_frame for a free scanout buffer
  u64 frames = 0;
  // Only run_frame()'s slice goes in: present/vsync blocking would peg
  // every frame at the refresh interval and hide the clusters this finds.
  const double ticks_to_ms = 1e3 / static_cast<double>(SDL_GetPerformanceFrequency());
  std::vector<double> frame_ms, work_ms;   // emu slice; emu + present slice
  std::vector<double> late_ms;             // how far past its deadline each paced frame's work ended (frame_report.h pacing_report)
  double late_lost = 0; u64 late_slips = 0;   // the time over the debt the pacer keeps (lost for good), and the frames that lost some
  bool stats_frame = false, shown_started = false;
  if (frame_limit > 0) { frame_ms.reserve(static_cast<size_t>(frame_limit)); work_ms.reserve(static_cast<size_t>(frame_limit)); }
  Uint64 pace_ticks = 0, draw_ticks_total = 0;
  bool paused = false;
  // Set once the transport has actually started (not from the flags). While
  // live, gates save states, fast forward, frameskip, speed knobs, and pause.
  bool net_live = false;
  int state_slot = 0;
  // Fast forward: ff_speed floors the limiter (0 = uncapped); ff_skip
  // presents one frame in ff_skip+1 and does not draw the rest (the frameskip
  // blocks below); every frame is still emulated exactly.
  // Frameskip: emu.frameskip is the limit N. "fixed" always skips that
  // pattern; "adaptive" (default) skips only while behind real time (a debt
  // in ms, paid down by what a skipped frame saves).
  //
  // A skipped frame leaves out line rendering, 3D raster and scaling; the
  // decision reaches the core one frame early since 3D raster for a frame
  // runs during the frame before it (a display-capturing frame is never skipped).
  int fs_limit = cfg.num("emu.frameskip", 0);            // the menu can change these
  bool fs_adaptive = cfg.str("emu.frameskip_mode", "adaptive") != "fixed";
  const bool fs_capture = cfg.flag("emu.frameskip_capture", true);
  nds.gpu.set_frameskip_capture(fs_capture);
  u64 fs_refused = 0;         // skips the core would not take (capture / display FIFO)
  // Skipping runs in blocks of a whole display period: a game that renders
  // one screen per frame and swaps them needs every phase of a period
  // drawn, or the two screens look like they're swapping (stale vs fresh).
  int fs_left = 0;            // frames left in the current block
  bool fs_in_skip = false;    // that block is a skip block
  int fs_blocks = 0;          // skip blocks run back to back, against the limit
  bool fs_period_warned = false;
  int fs_drawn_run = 0;       // drawn frames since the last skipped one
  u64 fs_skipped = 0;         // reported with the frame statistics
  double fs_debt_ms = 0;      // adaptive: how far behind real time we are
  // One state to the unlisted ".auto" slot when the session ends, so a
  // kill/Ctrl-C can be resumed via --load-state. Nothing written while playing.
  bool autosave = cfg.flag("emu.autosave", false);
  // "true": <GAMECODE>.auto.png beside the state; any other value is the
  // file to write. Only taken when the state is written.
  const std::string autosave_png_cfg = cfg.str("emu.autosave_png", "false");
  const bool autosave_png = autosave_png_cfg != "false" && autosave_png_cfg != "0" && !autosave_png_cfg.empty();
  bool ff_toggle = cfg.flag("emu.fast_forward", false);
  int ff_speed = cfg.num("emu.ff_speed", 0), ff_skip = cfg.num("emu.ff_skip", 3);
  // emu.boot_fast: a console's own menu boot (no game named) fast-forwards, silent, through the
  // console's logo and loading until the player presses or touches something, or its picture has
  // been still for kBootStill frames (the menu, or Health and Safety, waiting), at most kBootMax.
  const std::string boot_fast_cfg = cfg.str("emu.boot_fast", "off");
  bool boot_ff = boot_firmware && !record && !replay &&
                 (boot_fast_cfg == "on" || (boot_fast_cfg == "auto" && g_supervised));
  constexpr u64 kBootStill = 120, kBootMax = 1800;
  static const u32 kBootQuietPixels = [] { const char* e = std::getenv("DS_BOOT_FAST_QUIET"); return e ? static_cast<u32>(std::atoi(e)) : 1024u; }();
  // Of 98304 pixels, per drawn frame (DS_BOOT_FAST_QUIET overrides; DS_BOOT_FAST_LOG prints each count). Measured on
  // the RG DS Plus: waiting, the DS menu's clock changes up to ~110 and the DSi's "touch the screen" line up to 804;
  // the logos and the Health and Safety fade-in change 1,400 to all of them. The longest still stretch before the
  // wait is 60 frames (the DS's black, then its white screen), so kBootStill has room.
  u64 boot_ff_from = nds.frame_count, boot_ff_drawn = 0;
  std::vector<u32> boot_ff_prev(boot_ff ? 2 * 256 * 192 : 0);
  double boot_ff_t0 = boot_seconds();
  bool boot_was_pressing = true;   // a button held from before the start is not a press
  // The DSi's Health and Safety screen waits for a touch, and the DSi Menu then loads for ~2.2 s. Once, a press within
  // kBootRearm frames of the boot fast-forward ending arms a second one, started by the next big change (the screen
  // fading out) and ended the same ways.
  constexpr u64 kBootRearm = 600;
  constexpr u32 kBootTransitionPixels = 4096;   // the fade-out changes ~9,000-10,000 a frame; the waiting menu under 1,024
  bool boot_rearm_ok = boot_ff && nds.dsi, boot_rearm_armed = false;
  u64 boot_rearm_until = 0;
  const auto end_boot_ff = [&](const char* why) {
    if (!boot_ff) return;
    boot_ff = false;
    if (boot_rearm_ok) { boot_rearm_ok = false; boot_rearm_until = nds.frame_count + kBootRearm; }
    std::fprintf(stderr, "boot: fast through %llu frames (%.2f s of console time) in %.2f s, until %s\n",
                 static_cast<unsigned long long>(nds.frame_count - boot_ff_from), (nds.frame_count - boot_ff_from) / 59.8261,
                 boot_seconds() - boot_ff_t0, why);
  };
  bool was_fast = false;
  ds::sdl::RtBudget rt_budget;   // RLIMIT_RTTIME (rt_budget.h)
  int ff_since = 0;           // frames since the last present, for fast forward's ff_skip
  std::vector<u32> cursor_fb(ds::SCREEN_W * ds::SCREEN_H);   // bottom screen with the pen crosshair
  std::vector<u32> osd_fb(ds::SCREEN_W * ds::SCREEN_H);      // primary screen with the slot digit / FPS counter
  // DS_SPLIT_STAT=1: where each split screen went, said at exit.
  struct MergeStat {
    u64 live = 0, shown = 0, windows = 0, drawn_over = 0, gone_live = 0, gone_shown = 0;
    ~MergeStat() {
      if (std::getenv("DS_SPLIT_STAT") && (live || shown || windows || drawn_over || gone_live || gone_shown))
        std::fprintf(stderr, "merge3d: screens merged in the present: %llu with the frame's 3D, %llu showing a captured frame; left at 1x: %llu the windows could not merge, %llu drawn over (cursor, flash, labels), %llu / %llu (3D / captured) whose image was gone\n",
                     static_cast<unsigned long long>(live), static_cast<unsigned long long>(shown), static_cast<unsigned long long>(windows), static_cast<unsigned long long>(drawn_over),
                     static_cast<unsigned long long>(gone_live), static_cast<unsigned long long>(gone_shown));
    }
  } merge_stat;
  std::vector<u32> merge_expect[2];   // DS_MERGE3D_CHECK: each split screen as the CPU merges it
  bool shot_notice = false;                                  // the pending screenshot was asked for by the player: say how it went
  int slot_shown = 0;                                        // frames left to show the slot field
  std::string slot_text;                                     // ... and what it says
  auto show_slot = [&](const std::string& text) { slot_text = text; slot_shown = SLOT_OSD_FRAMES; };
  int pip_touch_hold = std::max(0, cfg.num("video.pip_touch_hold", 60));
  constexpr int PIP_FADE_STEP = 24;                          // ~10 frames rest to opaque
  int pip_alpha = static_cast<int>(layout.pip_alpha * 255.0 + 0.5), pip_hold = 0;
  // The pause menu (menu.h) and the two screen copies it is composited into.
  ds::sdl::Menu menu;
  menu.set_states(ds::sdl::feat::save_states());
  menu.set_cheats(&nds.cheats.codes, &session.cheats.groups);
  session.load_enabled(nds);
  session.refresh_analog(nds, cfg);
  // DSI NAND LINKS: a .dspr.nds shortcut file per DSiWare title on
  // paths.dsi_nand while on, none while off. Refreshed at every start and
  // when the row is toggled. Reads its own NAND copy; session's untouched.
  auto sync_nand_shortcuts = [&](bool on) -> std::string {
    // A folder paths.dsi_games has since moved away from keeps its
    // shortcuts; only the currently-named folder is updated or cleared.
    const std::string dir = shortcuts_dir(cfg);
    if (dir.empty()) return tr("NO SHORTCUT FOLDER");
    ds::io::NandImage nand;
    std::vector<ds::u8> b7;
    if (on) {
      if (shortcut_nand.empty() || !std::filesystem::exists(shortcut_nand)) return tr("NO DSI NAND (PATHS.DSI_NAND)");
      if (!have_dsi_bios()) return tr("NO DSI BIOS");
      if (!nand.open(shortcut_nand)) return tr("THE DSI NAND CANNOT BE READ");
      std::ifstream f(dsi_bios7i, std::ios::binary);
      b7.assign(std::istreambuf_iterator<char>(f), {});
      if (b7.size() < 0x10000) return tr("THE DSI BIOS CANNOT BE READ");
    }
    const ds::io::ShortcutSync r = ds::io::sync_shortcuts(dir, on ? &nand : nullptr, on ? b7.data() : nullptr, on);
    if (r.written || r.removed) std::fprintf(stderr, "dsi shortcuts: %d written, %d removed in %s\n", r.written, r.removed, dir.c_str());
    for (const std::string& n : r.notes) std::fprintf(stderr, "dsi shortcuts: %s\n", n.c_str());
    return trf("{1} ADDED, {2} REMOVED", {std::to_string(r.written), std::to_string(r.removed)});
  };
  if (cfg.flag("emu.dsi_nand_shortcuts", false)) sync_nand_shortcuts(true);
  std::string shortcuts_note;   // what the last change of the row did, for a toast
  bool turbo_note = false, turbo_warned = false;   // emu.timing was set to turbo in the menu: a warning toast, once a session (not at launch: the ini says it)
  std::string gpu3d_note = std::move(gpu3d_refused);   // why GPU 3D did not start (at launch, or from its row), for a toast
  std::vector<ds::sdl::Menu::GameEntry> games =
      boot_firmware && nds.cart ? enumerate_library(cfg) : std::vector<ds::sdl::Menu::GameEntry>{};
  menu.set_games(&games);
  // POWER CYCLE boots this console's own menu, SWAP the other's, each where its files are all there.
  // Not for a DSiWare title run without a NAND: there is no DSi Menu to go back to.
  // The console the session booted as: a game picked from its menu may run on the other machine
  // (a DS game from the DSi Menu runs as a DS), and POWER CYCLE still means that menu.
  const bool boot_dsi = nds.dsi;
  const bool ds_files_ok = !nds.dsi ? nds.can_boot_firmware()
                                    : file_ok(bios9) && file_ok(bios7) && file_ok(cfg.str("paths.firmware"));
  menu.set_quit_powers_off(g_supervised);
  if (console_rows)
    menu.set_console_rows(nds.dsi ? (dsi_files_ok && !dsi_hle) : ds_files_ok,
                          nds.dsi ? (ds_files_ok ? 1 : 0) : (dsi_files_ok ? 2 : 0));
  // Armed until a game is launched: after that the cart in the slot is real.
  bool launcher = boot_firmware && nds.cart != nullptr;
  nds.dsi_loader_watch = launcher && nds.dsi;
  if (launcher) VLOG("launcher: %zu games in %s\n", games.size(), cfg.str("paths.games").c_str());
  bool launching = false;       // the card's launch fade is on screen; the list is going up
  // Under OSperate the console's "Nintendo Wi-Fi USB Connector" button is the way to the host's Wi-Fi: the
  // settings then probe for the connector's network (Wifi::usb_connector_probes), which nothing else
  // does, and the Wi-Fi page goes up. The search goes on behind the page, so only probes after three
  // quiet seconds count as the button being pressed again.
  WifiMenuHost wifi_menu;
  bool wifi_setup = g_supervised && g_control >= 0 && !replay && !record;
  bool wifi_checked = false;    // the supervisor has been asked whether it does Wi-Fi at all
  bool wifi_pending = false;    // the page goes up at the next pause
  u32  usb_probes_seen = nds.io.wifi.usb_connector_probes();
  u64  usb_probe_frame = 0;
  bool usb_probe_any = false;
  constexpr u64 kUsbProbeQuietFrames = 180;
  if (wifi_setup) menu.set_wifi_host(&wifi_menu);
  bool launch_latched = false;  // ... and it has already been raised once for this fade
  // DS Download Play boots through the same fade-to-white a card launch
  // uses. Tracks whether this console has been in a local-wireless exchange
  // since booting; once associated, the next fade is Download Play's, not a
  // card launch. Cleared on the firmware reboot path below.
  bool mp_ever = false;
  bool menu_dirty = false;      // the menu screens need compositing and presenting again
  Uint32 menu_ms = 0;           // SDL_GetTicks at the menu's last tick
  // Pausing waits for one more presented, unscaled frame: scanline tiers
  // write lines straight to the window surface and never fill fb_.
  bool pause_pending = false;
  // Same deferral, opposite reason: a screenshot wants the unadorned
  // picture, taken from fb_ after one deliberately unscaled frame.
  bool shot_pending = false;
  bool shot_raw = false;   // shot_pending under colour correction: waiting on Gpu::raw_frame
  // Slot kAutoSlot is the auto state, which the slot page lists for deletion.
  auto slot_path = [&](int i) { return i == Menu::kAutoSlot ? auto_state_path(nds, session.states_dir) : state_path(nds, session.states_dir, i); };
  auto refresh_slots = [&] { for (int i = 0; i <= Menu::kAutoSlot; ++i) {
    FILE* f = std::fopen(slot_path(i).c_str(), "rb");
    menu.set_slot_used(i, f != nullptr);
    if (f) std::fclose(f);
  }
  menu.set_slot_notice(g_state_refused.empty() ? nullptr : g_state_refused.c_str()); };
  u32 sram_writes_seen = nds.cart ? nds.cart->sram_writes() : 0;
  u64 sram_quiet_since = 0;
  // DSi equivalent: NAND writes go out as title saves/system sidecar/photos
  // once quiet for two seconds. Without a NAND, no system sidecar (DSi
  // settings remade from [user] each start).
  auto hle_paths = [&](const std::string& game) {
    ds::io::NandPersistPaths p;
    p.saves_dir = cfg.str("paths.saves");
    if (p.saves_dir.empty()) { const std::filesystem::path r(game); p.saves_dir = r.has_parent_path() ? r.parent_path().string() : "."; }
    p.photos_dir = p.saves_dir + "/dsi-photos";
    return p;
  };
  ds::io::NandPersistPaths dsi_paths = rom_shortcut ? ds::io::NandPersistPaths::beside(shortcut_nand, cfg.str("paths.saves"))
                                     : dsi_hle ? hle_paths(rom_path)
                                     : dsi_mode && dsi_nand ? ds::io::NandPersistPaths::beside(dsi_nand, cfg.str("paths.saves")) : ds::io::NandPersistPaths{};
  // Earlier saves go back into the made-up NAND; that becomes the export baseline.
  auto import_dsiware_saves = [&] {
    if (replay) return;
    const ds::io::NandPersistReport r = ds::io::nand_import(nds.dsi_nand, nds.bus.bios7i.get(), dsi_paths);
    nds.dsi_nand.mark_baseline();
    if (r.saves || r.photos) std::fprintf(stderr, "dsi: restored %d title saves, %d photos\n", r.saves, r.photos);
    for (const std::string& n : r.notes) std::fprintf(stderr, "dsi: %s\n", n.c_str());
  };
  if (dsi_hle) { import_dsiware_saves(); sync_owner(dsi_paths); }
  u64 nand_writes_seen = nds.dsi_nand.writes, nand_quiet_since = 0, nand_exported = nds.dsi_nand.writes;
  auto flush_dsi = [&] {
    if (!dsi_mode || save_readonly || nds.dsi_nand.writes == nand_exported) return;
    nand_exported = nds.dsi_nand.writes;
    const ds::io::NandPersistReport r = ds::io::nand_export(nds.dsi_nand, nds.bus.bios7i.get(), dsi_paths);
    if (r.saves || r.system_files || r.photos) VLOG("dsi: saved %d title saves, %d system files, %d photos\n", r.saves, r.system_files, r.photos);
    for (const std::string& n : r.notes) std::fprintf(stderr, "dsi: %s\n", n.c_str());
  };
  // SD card changes go back to its folder once writes are quiet for two seconds.
  u64 sd_writes_seen = nds.dsi_sd.writes, sd_quiet_since = 0, sd_synced = nds.dsi_sd.writes;
  auto flush_sd = [&] {
    if (save_readonly || !nds.dsi_sd.valid() || nds.dsi_sd.writes == sd_synced) return;
    sd_synced = nds.dsi_sd.writes;
    const ds::io::SdCard::Report r = nds.dsi_sd.sync();
    if (r.files || r.dirs || r.removed) VLOG("dsi sd: %d files written, %d folders made, %d removed in %s\n", r.files, r.dirs, r.removed, nds.dsi_sd.folder().c_str());
    for (const std::string& n : r.notes) std::fprintf(stderr, "dsi sd: %s\n", n.c_str());
  };
  bool saves_blocked = false;   // the game's save file could not be read: nothing is written beside it, the auto state included
  auto flush_save = [&] {
    if (saves_blocked) return;
    if (!save_readonly && nds.cart && nds.cart->sram_dirty()) write_save(nds, session.sav);
    if (!save_readonly) write_gba_save(nds, session.gba_sav);
    flush_dsi();
    flush_sd();
    save_fw_settings();
  };
  // The slot-2 GBA game's save goes out like the battery save, once writes
  // have stopped for a second. The Rumble Pak's motor follows the game: any
  // change in a frame is a pulse a little over a frame long, so a game
  // toggling it every frame (a steady buzz) never lets it drop between.
  u32 gba_writes_seen = 0, rumble_seen = 0;
  u64 gba_quiet_since = 0;
  // Whether fb_ holds the last run frame's picture (true after an unscaled
  // frame; false after a scanline-tier frame written straight to the panel).
  bool fb_current = false;
  auto autosave_now = [&] {
    // net_live: quitting would otherwise leave a state resuming a dead conversation.
    if (!autosave || save_readonly || saves_blocked || log.writing() || net_live) return;
    // Thumbnail comes from fb_; run one more unscaled frame if stale.
    if (autosave_png && !fb_current) {
      ds::sdl::Display::Target none[2] = {};
      set_scale_targets(none, false);
      nds.run_frame();
      fb_current = true;
    }
    // The battery save first: it is small, and it is what must not be lost
    // if the launcher's patience runs out while the state is being written.
    flush_save();
    if (!save_state_file(nds, auto_state_path(nds, session.states_dir), display.current_layout())) return;
    if (!autosave_png) return;
    const bool beside = autosave_png_cfg == "true" || autosave_png_cfg == "1";
    std::string png = autosave_png_cfg;
    if (beside) { png = auto_state_path(nds, session.states_dir); png.replace(png.size() - 3, 3, "png"); }
    if (write_png(nds, png, display.current_layout())) std::fprintf(stderr, "state: thumbnail %s\n", png.c_str());
  };
  Disp::Layout loaded_layout = layout; bool got_layout = false;   // from `layout`: a state carries no pip_alpha, the config's stays
  auto apply_loaded_layout = [&] {
    if (!got_layout || dual_window || !cfg.flag("video.state_layout", true)) return;   // off: the layout in use stays
    loaded_layout.gap = display.current_layout().gap; loaded_layout.gap_auto = display.current_layout().gap_auto;   // not in a state either, and the menu may have moved it since
    display.set_layout(loaded_layout);
    apply_visibility();
    menu_dirty = true;
  };
  // Tier and dual-window panel order are boot decisions, carried over.
  // Layout is carried over too (hotkeys may have moved it). If new settings
  // won't open, old ones are restored; if those fail too, the session ends.
  auto reopen_display = [&]() -> bool {
    VideoSetup want;
    if (!parse_video(cfg, want)) return false;
    want.panel_sink = vs.panel_sink;
    want.want_sink = vs.want_sink;
    want.upper_display = vs.upper_display;
    want.lower_display = vs.lower_display;
    want.layout = display.current_layout();
    if (dual_window) want.layout.primary = vs.layout.primary;   // the windows' own layouts don't track it
    const VideoSetup before = vs;
    display.close();
    if (dual_window) display2.close();
    vs = want;
    if (!open_displays(vs, display, display2)) {
      std::fprintf(stderr, "video: those settings would not open; keeping the old ones\n");
      display.close();
      if (dual_window) display2.close();
      vs = before;
      if (!open_displays(vs, display, display2)) { std::fprintf(stderr, "video: and neither will the old ones\n"); input.request_quit(); }
      return false;
    }
    apply_visibility();
    // A new window forgets a text page is on it, else the menu's glyphs merge.
    display.set_page(paused);
    menu_dirty = true;
    return true;
  };

  // Pause menu's window onto the settings. Everything that knows what a key
  // means lives here; menu.cpp only knows how to draw a row and step a value.
  struct Host final : ds::sdl::SettingsHost {
    ds::sdl::Config& cfg;
    NDS& nds;
    Disp& display;
    VideoSetup& vs;
    const std::string& global_ini;
    const std::string& game_ini;
    std::function<void(const char*, const std::string&)> apply;
    std::function<void()> reopen;
    bool per_game = false;
    const ds::sdl::Config* cli = nullptr;   // the command line's settings: they stay over any file
    // Pointer, not a copy: transports come up after this host is built.
    const bool* net_live = nullptr;
    bool backlight_live = false;
    const Disp* display2 = nullptr;   // the second window's display under dual_window

    Host(ds::sdl::Config& c, NDS& n, Disp& d, VideoSetup& v, const std::string& gi, const std::string& pi, ds::sdl::Input& in)
        : cfg(c), nds(n), display(d), vs(v), global_ini(gi), game_ini(pi), input(in) {}

    // LAYOUT reads the live layout, not the file: hotkeys and a loaded
    // state move it without writing video.layout.
    std::string pending_mode;
    Disp::Mode effective_mode() const {
      Disp::Mode m;
      if (!pending_mode.empty() && Disp::parse_mode(pending_mode, m)) return m;
      return display.current_layout().mode;
    }
    // Which mode a cycle-checkbox row names, or false for any other key.
    static bool cycle_key(const char* key, Disp::Mode& m) {
      const size_t n = std::strlen(ds::sdl::kLayoutCyclePrefix);
      return std::strncmp(key, ds::sdl::kLayoutCyclePrefix, n) == 0 && Disp::parse_mode(key + n, m);
    }
    bool in_cycle(Disp::Mode m) const {
      return std::find(vs.layout_cycle.begin(), vs.layout_cycle.end(), m) != vs.layout_cycle.end();
    }

    std::string get(const char* key) const override {
      if (is_user_key(key) && user_in_firmware()) return user_get(key);
      if (std::strcmp(key, "video.layout") == 0) return Disp::mode_name(effective_mode());
      Disp::Mode m;
      if (cycle_key(key, m)) return in_cycle(m) ? "true" : "false";
      // Unset, the row shows what is running: a DSi session's default is exact.
      if (std::strcmp(key, "emu.timing") == 0 && !cfg.has(key)) return ds::timing_name();
      return cfg.str(key, "");
    }

    void set(const char* key, const std::string& value) override {
      if (is_user_key(key) && user_in_firmware()) { user_set(key, value); return; }
      // A checkbox edits the ring; ticking a mode reinserts it in Display::Mode order.
      Disp::Mode m;
      if (cycle_key(key, m)) {
        std::vector<Disp::Mode> ring = vs.layout_cycle;
        const bool on = value == "true";
        if (on && !in_cycle(m)) {
          auto at = ring.begin();
          while (at != ring.end() && *at < m) ++at;
          ring.insert(at, m);
        } else if (!on) {
          ring.erase(std::remove(ring.begin(), ring.end(), m), ring.end());
          if (ring.empty()) return;   // never nothing: value_allowed refuses this too
        }
        set("video.layout_cycle", layout_cycle_string(ring));
        return;
      }
      if (std::strcmp(key, "video.layout") == 0) pending_mode = value;
      cfg.set(key, value);
      apply(key, value);
      // The slot-2 prompt's answer is kept per game whatever SAVE PER GAME says;
      // the menu language is global whatever it says (it is set before a game's file is read).
#if DSPERATE_PI4
      keep(key, value);
    }

    static bool game_only(const std::string& key) { return key == "slot2.ask"; }
    static bool global_only(const std::string& key) { return key == "ui.language" || key == "emu.brightness"; }   // the console's, not a game's
    // What this game's own files hold, read once a game and again after the menu has been closed.
    mutable ds::sdl::Config own_cfg;
    mutable std::string own_of;
    ds::sdl::Config& own() const {
      if (own_of != game_ini) {
        own_cfg = ds::sdl::Config();
        for (const std::string& p : game_files()) own_cfg.load(p);
        own_of = game_ini;
      }
      return own_cfg;
    }
    // Where a change of `key` is kept: with the value it changes. A value of this game's own is changed there,
    // whatever the menu's NEW CHANGES row says: kept for all games it would be hidden by it at the next launch.
    void keep(const std::string& key, const std::string& value) {
      const bool game = !game_ini.empty() && !global_only(key) && (per_game || game_only(key) || own().has(key));
      const std::string& path = game ? game_ini : global_ini;
      if (!ds::sdl::Config::store(path, key, value)) { std::fprintf(stderr, "settings: cannot write %s\n", path.c_str()); return; }
      if (game) own().set(key, value);
      VLOG("settings: %s = %s kept in %s\n", key.c_str(), value.c_str(), path.c_str());
    }
    static std::string file_key(const char* key) { Disp::Mode m; return cycle_key(key, m) ? "video.layout_cycle" : key; }
    Scope scope(const char* row) const override {
      const std::string key = file_key(row);
      if (game_ini.empty() || global_only(key) || game_only(key) || (is_user_key(row) && user_in_firmware())) return Scope::None;
      return own().has(key) ? Scope::Game : Scope::All;
    }
    void set_scope(const char* row, Scope to) override {
      if (scope(row) == Scope::None || scope(row) == to) return;
      const std::string key = file_key(row);
      if (to == Scope::Game) {
        const ds::sdl::Setting* s = ds::sdl::find_setting(row);
        std::string v = key == "video.layout_cycle" ? layout_cycle_string(vs.layout_cycle) : get(row);
        if (v.empty() && s && s->def) v = s->def;   // unset so far: the default it runs with
        if (!ds::sdl::Config::store(game_ini, key, v)) { std::fprintf(stderr, "settings: cannot write %s\n", game_ini.c_str()); return; }
        cfg.set(key, v); own().set(key, v);
        return;
      }
      for (const std::string& p : game_files())
        if (!ds::sdl::Config::erase(p, key)) { std::fprintf(stderr, "settings: cannot take %s out of %s\n", key.c_str(), p.c_str()); own_of.clear(); return; }
      own().unset(key);
      ds::sdl::Config global;
      global.load(global_ini);
      fall_back(key, global);
    }
    // `key` back to the value for all games, or the built-in default, applied as a menu change is.
    void fall_back(const std::string& k, const ds::sdl::Config& global) {
      if (cli && cli->has(k)) return;
      if (global.has(k)) cfg.set(k, global.str(k)); else cfg.unset(k);
      const ds::sdl::Setting* s = ds::sdl::find_setting(k.c_str());
      const char* def = k == "video.layout_cycle" ? kDefaultLayoutCycle : s ? s->def : nullptr;
      if (!cfg.has(k) && !def) return;   // no value to go back to here: the next launch reads it
      const std::string v = cfg.str(k, def ? def : "");
      if (k == "video.layout") pending_mode = v;
      apply(k.c_str(), v);
#else
      const bool game_only = std::strcmp(key, "slot2.ask") == 0;
      const bool global_only = std::strcmp(key, "ui.language") == 0 || std::strcmp(key, "emu.brightness") == 0;   // the console's, not a game's
      const std::string& path = (per_game || game_only) && !global_only && !game_ini.empty() ? game_ini : global_ini;
      if (!ds::sdl::Config::store(path, key, value))
        std::fprintf(stderr, "settings: cannot write %s\n", path.c_str());
#endif
    }

    bool reopen_wanted = false, layout_wanted = false, fullscreen_wanted = false;
    std::function<void()> relayout;
    std::function<void()> refullscreen;
    void commit() override {
#if DSPERATE_PI4
      own_of.clear();
#endif
      // Layout first: reopen carries the live layout across.
      if (layout_wanted) { layout_wanted = false; relayout(); }
      if (fullscreen_wanted) { fullscreen_wanted = false; refullscreen(); }
      if (reopen_wanted) { reopen_wanted = false; reopen(); }
    }

    bool has_game() const override { return !game_ini.empty(); }

    // Both files a game's settings are read from (games/<code>.ini, then games/<rom>.ini, which wins).
    std::vector<std::string> game_files() const {
      std::vector<std::string> out;
      if (game_ini.empty()) return out;
      if (nds.cart) out.push_back(ds::sdl::Config::game_path_code(nds.cart->header().game_code));
      if (std::find(out.begin(), out.end(), game_ini) == out.end()) out.push_back(game_ini);
      return out;
    }
    bool game_settings_saved() const override {
      for (const std::string& p : game_files()) if (::access(p.c_str(), F_OK) == 0) return true;
      return false;
    }
    // The files go, and every key they held goes back to the global file's value (or the built-in default),
    // applied as a menu change is: live where it can be, on menu close for the picture, at the next launch
    // for the rest. The command line's own settings stay over everything, as they did.
    bool clear_game_settings() override {
      const std::vector<std::string> files = game_files();
      ds::sdl::Config game, global;
      for (const std::string& p : files) game.load(p);
      global.load(global_ini);
      bool ok = true;
      for (const std::string& p : files)
        if (std::remove(p.c_str()) != 0 && errno != ENOENT) {
          std::fprintf(stderr, "settings: cannot remove %s: %s\n", p.c_str(), std::strerror(errno));
          ok = false;
        } else VLOG("settings: removed %s\n", p.c_str());
      if (!ok) return false;   // what runs stays as it is; the menu says the files are not all gone
      bool input_keys = false;
      for (const std::string& k : game.keys()) {
#if DSPERATE_PI4
        input_keys |= !(cli && cli->has(k)) && (k.rfind("keys.", 0) == 0 || k.rfind("pad.", 0) == 0 || k.rfind("hotkeys.", 0) == 0 || k.rfind("padhotkeys.", 0) == 0);
        fall_back(k, global);
#else
        if (cli && cli->has(k)) continue;
        if (global.has(k)) cfg.set(k, global.str(k)); else cfg.unset(k);
        input_keys |= k.rfind("keys.", 0) == 0 || k.rfind("pad.", 0) == 0 || k.rfind("hotkeys.", 0) == 0 || k.rfind("padhotkeys.", 0) == 0;
        const ds::sdl::Setting* s = ds::sdl::find_setting(k.c_str());
        const char* def = k == "video.layout_cycle" ? kDefaultLayoutCycle : s ? s->def : nullptr;
        if (!cfg.has(k) && !def) continue;   // no value to go back to here: the next launch reads it
        const std::string v = cfg.str(k, def ? def : "");
        if (k == "video.layout") pending_mode = v;
        apply(k.c_str(), v);
#endif
      }
#if DSPERATE_PI4
      own_of.clear();
#endif
      if (input_keys) reconfigure_input();
      return ok;
    }

    // The second card slot, through the supervisor (contract: card-status, card-eject).
    bool second_card() const override {
      return g_supervised && control_request("card-status", 3000).compare(0, 7, "mounted") == 0;
    }
    Eject eject_second_card() override {
      const std::string r = control_request("card-eject", 30000);
      std::fprintf(stderr, "second card: eject %s\n", r.empty() ? "got no answer" : r.c_str());
      // "none": it went by itself (pulled) since the page opened, which is as good as ejected.
      return r == "ejected" || r == "none" ? Eject::Done : r.compare(0, 6, "failed") == 0 ? Eject::Busy : Eject::Failed;
    }

    // --- Controls ---------------------------------------------------------
    ds::sdl::Input& input;
    std::function<void()> reconfigure_input;

    // What a slot of a hotkey holds, defaults included; "none" for unset.
    std::string hot_value(bool pad, int a, int slot) const {
      const std::string key = (pad ? "padhotkeys." : "hotkeys.") + std::string(ds::sdl::action_name(static_cast<ds::sdl::Action>(a)))
                            + ds::sdl::Input::hot_suffix(slot);
      if (slot) return cfg.str(key, "none");   // second binding has no default
      return cfg.str(key, pad ? ds::sdl::Input::pad_hot_default(a) : ds::sdl::Input::key_hot_default(a));
    }
    static bool is_set(const std::string& v) { return !v.empty() && v != "none"; }

    // Second row shown once the player set one, or the first slot is bound
    // (so a second could join it).
    bool alt_row_shown(bool pad, int a) const {
      return is_set(hot_value(pad, a, 1)) || is_set(hot_value(pad, a, 0));
    }

    // DS buttons, then each hotkey (with its second row if shown), then
    // extras. Counting and indexing go through the same rules.
    // A hotkey's rows on the page: none for an action the profile leaves out (features.h).
    int hot_rows(bool pad, int a) const {
      if (!ds::sdl::feat::action(static_cast<ds::sdl::Action>(a))) return 0;
      return alt_row_shown(pad, a) ? 2 : 1;
    }
    int binding_count(bool pad) const override {
      int n = ds::sdl::Input::button_count() + extra_count(pad);
      for (int a = 0; a < ds::sdl::Input::action_count(); ++a) n += hot_rows(pad, a);
      return n;
    }

    // What an extra row holds, and how it reads.
    std::string extra_value(const Extra& e, bool pad) const {
      const char* key = extra_key(e, pad);
      const std::string v = cfg.str(key, extra_default(key, pad, cfg));
      if (extra_is_axis_remap(key)) return axis_remap_label(v);
      if (extra_is_stick(key))   // true/false: stick_dpad's old spellings (Input::parse_stick)
        return v == "left" || v == "true" || v == "1" ? tr("LEFT STICK") : v == "right" ? tr("RIGHT STICK") : tr("NONE");
      return pad ? ds::sdl::Input::pad_label(v) : v == "none" ? std::string(tr("NONE")) : upper(v);
    }

    Binding binding(bool pad, int i) const override {
      const int nb = ds::sdl::Input::button_count();
      Binding out;
      if (i < 0) return out;
      if (i < nb) {
        const char* name = ds::sdl::Input::button_name(i);
        out.key = (pad ? "pad." : "keys.") + std::string(name);
        out.label = upper(name);
        out.value = cfg.str(out.key, pad ? ds::sdl::Input::pad_default(i) : ds::sdl::Input::key_default(i));
      } else {
        int k = i - nb, a = 0, slot = 0;
        for (; a < ds::sdl::Input::action_count(); ++a) {
          const int rows = hot_rows(pad, a);
          if (k < rows) { slot = k; break; }
          k -= rows;
        }
        if (a >= ds::sdl::Input::action_count()) {
          if (k >= extra_count(pad)) return out;   // past the end: no row
          const Extra& e = extra_at(pad, k);
          out.key = extra_key(e, pad);
          out.label = tr(e.label);
          out.value = extra_value(e, pad);
          return out;                              // already in the page's terms
        }
        const char* name = ds::sdl::action_name(static_cast<ds::sdl::Action>(a));
        out.key = (pad ? "padhotkeys." : "hotkeys.") + std::string(name) + ds::sdl::Input::hot_suffix(slot);
        const char* label = tr(ds::sdl::action_label(static_cast<ds::sdl::Action>(a)));
        // TRANSLATORS: a hotkey's second binding: {1} is the hotkey, e.g. SAVE STATE.
        out.label = slot ? trf("{1} (2)", {label}) : std::string(label);
        out.value = hot_value(pad, a, slot);
      }
      // Display only: the file keeps SDL's lower-case names; pad values also
      // get position pips and L1/L2/SELECT spellings (pad_label).
      out.value = pad ? ds::sdl::Input::pad_label(out.value) : out.value == "none" ? std::string(tr("NONE")) : upper(out.value);
      return out;
    }

    bool has_pad() const override { return input.has_pad(); }
    void begin_capture(bool pad) override { input.begin_capture(pad); }
    void cancel_capture() override { input.cancel_capture(); }
    bool capturing() const override { return input.capturing(); }
    std::string take_capture() override { return input.take_capture(); }

    void bind(const std::string& key, const std::string& value0) override {
      std::string value = value0;
      // Stick rows store which stick, not the axis pushed; axis-remap rows
      // store the physical axis moved.
      if (extra_is_axis_remap(key.c_str()) && value != "none") {
        std::string raw = input.captured_raw_axis();
        if (raw.empty()) return;
        if (raw[0] == '+') raw = raw.substr(1);
        value = raw;
      }
      if (extra_is_stick(key.c_str()) && value != "none") {
        const char* stick = ds::sdl::Input::stylus_axis_of(value);
        if (!stick) return;
        value = stick;
      }
      // The modifier captured on its own for a hotkey row is "mod" alone: its
      // own name there would be a hotkey the modifier always swallows.
      {
        const bool pad_hot = key.compare(0, 11, "padhotkeys.") == 0, key_hot = key.compare(0, 8, "hotkeys.") == 0;
        if ((pad_hot || key_hot) && key != "padhotkeys.modifier" && key != "hotkeys.modifier" &&
            value == cfg.str(pad_hot ? "padhotkeys.modifier" : "hotkeys.modifier", ds::sdl::Input::mod_default(pad_hot)))
          value = "mod";
      }
      // A modifier can't be built on itself, nor can the pen's tap.
      if ((key == "hotkeys.modifier" || key == "padhotkeys.modifier" ||
           key == "pad.stylus_button" || key == "pad.stylus_button.alt" || key == "pad.stylus_hold") &&
          value.compare(0, 4, "mod+") == 0)
        value = value.substr(4);
      cfg.set(key, value);
#if DSPERATE_PI4
      keep(key, value);
#else
      const std::string& path = per_game && !game_ini.empty() ? game_ini : global_ini;
      if (!ds::sdl::Config::store(path, key, value))
        std::fprintf(stderr, "settings: cannot write %s\n", path.c_str());
#endif
      // Re-read the lot: configure() resolves the modifier, chords, collisions.
      reconfigure_input();
    }

    void reset_bindings(bool pad) override {
      const int nb = ds::sdl::Input::button_count();
#if !DSPERATE_PI4
      const std::string& path = per_game && !game_ini.empty() ? game_ini : global_ini;
#endif
      for (int i = 0; i < nb; ++i) {
        const std::string k = (pad ? "pad." : "keys.") + std::string(ds::sdl::Input::button_name(i));
        const char* v = pad ? ds::sdl::Input::pad_default(i) : ds::sdl::Input::key_default(i);
        cfg.set(k, v);
#if DSPERATE_PI4
        keep(k, v);
#else
        ds::sdl::Config::store(path, k, v);
#endif
      }
      for (int a = 0; a < ds::sdl::Input::action_count(); ++a)
        for (int slot = 0; slot < ds::sdl::Input::HOT_SLOTS; ++slot) {
          const std::string k = (pad ? "padhotkeys." : "hotkeys.") + std::string(ds::sdl::action_name(static_cast<ds::sdl::Action>(a))) + ds::sdl::Input::hot_suffix(slot);
          const char* v = slot ? "none" : pad ? ds::sdl::Input::pad_hot_default(a) : ds::sdl::Input::key_hot_default(a);
          cfg.set(k, v);
#if DSPERATE_PI4
          keep(k, v);
#else
          ds::sdl::Config::store(path, k, v);
#endif
        }
      for (int j = 0; j < extra_count(pad); ++j) {
        const char* k = extra_key(extra_at(pad, j), pad);
        const char* v = extra_default(k, pad, cfg);
        cfg.set(k, v);
#if DSPERATE_PI4
        keep(k, v);
#else
        ds::sdl::Config::store(path, k, v);
#endif
      }
      reconfigure_input();
    }

    std::vector<std::string> collisions() const override { return input.collisions(); }

    // --- DS Options -------------------------------------------------------
    // Generated firmware: [user] in the config. Real dump: the dump's own
    // settings pages, read/written in memory, persisted to a sidecar.
    std::string fw_override;

    bool user_in_firmware() const { return !nds.firmware_synthetic; }

    const char* user_settings_note() const override {
      return user_in_firmware() ? tr("IN THE FIRMWARE") : nullptr;
    }

    static bool is_user_key(const char* key) { return std::strncmp(key, "user.", 5) == 0; }

    // Which field of the settings block a config key names.
    static bool user_field(const char* key, NDS::UserField& out) {
      const std::string k = key + 5;
      if (k == "nickname")       { out = NDS::UserField::Nickname; return true; }
      if (k == "message")        { out = NDS::UserField::Message; return true; }
      if (k == "colour")         { out = NDS::UserField::Colour; return true; }
      if (k == "birthday_month") { out = NDS::UserField::BirthdayMonth; return true; }
      if (k == "birthday_day")   { out = NDS::UserField::BirthdayDay; return true; }
      if (k == "language")       { out = NDS::UserField::Language; return true; }
      return false;
    }

    std::string user_get(const char* key) const {
      ds::bios::UserSettings u;
      if (!nds.read_user_settings(u)) return "";
      const std::string k = key + 5;
      if (k == "nickname")       return u.nickname;
      if (k == "message")        return u.message;
      if (k == "colour")         return std::to_string(u.favourite_colour);
      if (k == "birthday_month") return std::to_string(u.birthday_month);
      if (k == "birthday_day")   return std::to_string(u.birthday_day);
      if (k == "language")       return std::to_string(u.language);
      return "";
    }

    void user_set(const char* key, const std::string& v) {
      ds::bios::UserSettings u;
      if (!nds.read_user_settings(u)) return;
      NDS::UserField f;
      if (!user_field(key, f)) return;
      const std::string k = key + 5;
      if (k == "nickname")            u.nickname = v;
      else if (k == "message")        u.message = v;
      else if (k == "colour")         u.favourite_colour = static_cast<u8>(std::atoi(v.c_str()) & 15);
      else if (k == "birthday_month") u.birthday_month = static_cast<u8>(std::atoi(v.c_str()));
      else if (k == "birthday_day")   u.birthday_day = static_cast<u8>(std::atoi(v.c_str()));
      else if (k == "language")       u.language = static_cast<u8>(std::atoi(v.c_str()) & 7);
      if (!nds.write_user_settings(f, u)) return;
      // Written out now, not at exit: a kill would lose it otherwise.
      std::string err;
      if (!fw_override.empty() && !nds.save_firmware_override(fw_override, err))
        std::fprintf(stderr, "firmware settings: %s: %s\n", fw_override.c_str(), err.c_str());
    }

    static std::string upper(const std::string& s) {
      std::string out = s;
      for (char& c : out) {
        if (c == '_') c = ' ';
        else c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      }
      return out;
    }
    bool save_per_game() const override { return per_game && has_game(); }
    void set_save_per_game(bool on) override { per_game = on && has_game(); }

    // effects_at_source: DS-resolution draw for a hardware scaler, so
    // grid/seams/bilinear have no panel pixels; chunky still applies as the mean.
    bool panel_effects() const { return !display.effects_at_source(); }

    // A row the profile has no use for, and under Lite one that is switched off for this session too: its
    // menus are the rows that do something.
    bool hidden(const ds::sdl::Setting& s) const override {
      if (!std::strcmp(s.key, "ui.language") && !ds::io::have_builtin_dsi_font()) return true;   // English alone: nothing to choose
      return ds::sdl::feat::hidden(s) || (ds::sdl::feat::lite() && !enabled(s));
    }
    bool value_allowed(const ds::sdl::Setting& s, const char* value) const override {
      if (!ds::sdl::feat::wide_layouts() && !std::strcmp(s.key, "video.layout") && (!std::strcmp(value, "pip") || !std::strncmp(value, "dominant", 8))) return false;
      // Last ticked layout can't be unticked: an empty ring is nowhere for the hotkeys to go.
      Disp::Mode m;
      if (cycle_key(s.key, m))
        return std::strcmp(value, "false") != 0 || !in_cycle(m) || vs.layout_cycle.size() > 1;
      if (std::strcmp(s.key, "video.chunky") != 0 || panel_effects()) return true;
      return !std::strcmp(value, "false") || !std::strcmp(value, "mean");
    }

    bool enabled(const ds::sdl::Setting& s) const override { return !*disabled_reason(s); }

    const char* disabled_reason(const ds::sdl::Setting& s) const override {
      const auto flag = [&](const char* k, bool def) { return cfg.flag(k, def); };
      const Disp::Layout& l = display.current_layout();
      // Mode the page is working towards, so picking PIP lights its rows immediately.
      const Disp::Mode mode = effective_mode();
      const bool pip = mode == Disp::Mode::Pip;
      const bool dominant = mode == Disp::Mode::DominantV || mode == Disp::Mode::DominantH;
      switch (s.depends) {
      case ds::sdl::Dep::None: return "";
      case ds::sdl::Dep::FrameskipMode:
        // Frameskip is forced to 0 for a session, so its mode is moot too.
        if (net_live && *net_live) return tr("NOT DURING A NETWORK SESSION");
        return cfg.num("emu.frameskip", 0) > 0 ? "" : tr("ONLY WITH FRAMESKIP ON");
      case ds::sdl::Dep::PanelEffects:
        return panel_effects() ? "" : tr("THIS SCREEN SCALES IN HARDWARE");
      case ds::sdl::Dep::GridSeam:
        if (!panel_effects()) return tr("THIS SCREEN SCALES IN HARDWARE");
        return flag("video.linear", false) ? tr("BILINEAR IS ON") : "";
      case ds::sdl::Dep::Chunky:
        return flag("video.linear", false) ? tr("BILINEAR IS ON") : "";
      case ds::sdl::Dep::ChunkyCell:
        if (flag("video.linear", false)) return tr("BILINEAR IS ON");
        return cfg.str("video.chunky", "false") == "false" ? tr("ONLY WITH CHUNKY ON") : "";
      case ds::sdl::Dep::Windowed:
        // A tier that owns the panel is already filling it.
        return display.scaling() && !display.window() ? tr("THIS SCREEN IS ALWAYS FULL") : "";
      case ds::sdl::Dep::OneWindow:
        return vs.dual_window ? tr("NOT WITH TWO WINDOWS") : "";
      case ds::sdl::Dep::Pip:
        return pip ? "" : tr("PIP LAYOUT ONLY");
#if DSPERATE_PI4
      case ds::sdl::Dep::Corner:
        return pip || mode == Disp::Mode::Side ? "" : tr("PIP AND SIDE LAYOUTS ONLY");
#endif
      case ds::sdl::Dep::PipTouchHold:
        if (!pip) return tr("PIP LAYOUT ONLY");
        return l.pip_alpha < 1.0 ? "" : tr("ONLY WHEN THE PIP FADES");
      case ds::sdl::Dep::Dominant:
        return dominant ? "" : tr("DOMINANT LAYOUTS ONLY");
      case ds::sdl::Dep::SmallScreen:
#if DSPERATE_PI4
        if (!pip && !dominant && mode != Disp::Mode::Side) return tr("PIP AND DOMINANT LAYOUTS ONLY");
#else
        if (!pip && !dominant) return tr("PIP AND DOMINANT LAYOUTS ONLY");
#endif
        return panel_effects() ? "" : tr("THIS SCREEN SCALES IN HARDWARE");
      case ds::sdl::Dep::DominantThreshold:
        if (!dominant) return tr("DOMINANT LAYOUTS ONLY");
        return cfg.str("video.dominant_ratio", "auto") == "auto" ? "" : tr("ONLY WHEN THE RATIO IS AUTO");
      case ds::sdl::Dep::Net:
#if DSPERATE_NET
        return "";
#else
        return tr("THIS BUILD HAS NO NETWORKING");
#endif
      case ds::sdl::Dep::NetInternet:
        // Reads the config, not the session: the row is restart-only.
        return cfg.str("net.mode", "off") == "internet" ? "" : tr("ONLY WITH NETWORK FEATURES ON INTERNET");
      case ds::sdl::Dep::NetSession:
        return (net_live && *net_live) ? tr("NOT DURING A NETWORK SESSION") : "";
      case ds::sdl::Dep::ShortcutsPath:
        return shortcuts_dir(cfg).empty() ? tr("NEEDS PATHS.DSI_GAMES OR PATHS.GAMES") : "";
      case ds::sdl::Dep::Slot2Link:
        if (nds.dsi) return tr("A DSI HAS NO GBA SLOT");
        if (!nds.cart || !ds::slot2::linkage_for(nds.cart->header().game_code)) return tr("THIS GAME READS NO GBA GAMES");
        return cfg.str("paths.gba_games").empty() ? tr("NEEDS PATHS.GBA_GAMES") : "";
      case ds::sdl::Dep::RumblePak:
        return nds.slot2 && nds.slot2->kind() == ds::slot2::Kind::RumblePak ? "" : tr("NO RUMBLE PAK IN SLOT 2");
      case ds::sdl::Dep::DsiFirmware: {
        const auto have = [&](const char* k) { const std::string p = cfg.str(k); return !p.empty() && std::filesystem::exists(p); };
        return (have("paths.bios9i") && have("paths.bios7i")) || have("paths.dsi_firmware") ? "" : tr("NO DSI BIOS OR FIRMWARE");
      }
      case ds::sdl::Dep::HostBacklight:
        return backlight_live ? "" : tr("ONLY WHEN DSPERATE RUNS THE BACKLIGHTS");
      case ds::sdl::Dep::SolarSensor:
        return nds.gba_cart() && nds.gba_cart()->solar_sensor() ? "" : tr("NO BOKTAI CARTRIDGE IN SLOT 2");
#if DSPERATE_PI4
      case ds::sdl::Dep::Filter2d:
        return display.filter_2d_supported() ? "" : tr("ONLY ON THE RASPBERRY PI'S GPU, WITH THE VULKAN PRESENT");
      case ds::sdl::Dep::Gpu3dTextures:
        if (*nds.gpu3d.renderer().gpu_api() && !nds.gpu3d.renderer().texture_scale_supported()) return tr("ONLY ABOVE 1X, ON THE RASPBERRY PI'S GPU");
        [[fallthrough]];
#endif
      case ds::sdl::Dep::Gpu3dScale: {
        // What gpu3d_scale2_now() holds the raster to 1x for, said on the row. The config for what the menu can
        // change (so a row just set greys this one at once), the display for the rest.
        const char* const api = nds.gpu3d.renderer().gpu_api();
        if (!*api) return flag("video.gpu3d", false) ? tr("GPU 3D IS NOT AVAILABLE HERE") : tr("ONLY WITH GPU 3D ON");
        if (std::strcmp(api, "Vulkan") != 0) return tr("VULKAN ONLY");
        Disp::MergeBlock b = display.merge3d_block();
        if (b == Disp::MergeBlock::None && display2) b = display2->merge3d_block();
        switch (b) {
          case Disp::MergeBlock::NoVulkanPresent: return tr("NEEDS THE VULKAN PRESENT");
          case Disp::MergeBlock::ChunkySource: return tr("NOT WITH CHUNKY ON");
          case Disp::MergeBlock::None: break;
        }
        return "";
      }
      }
      return "";
    }
  };

  Host host(cfg, nds, display, vs, global_ini, session.game_ini, input);
  host.reconfigure_input = [&] { input.configure(cfg); };
  host.fw_override = fw_override;
  host.net_live = &net_live;
  host.backlight_live = backlight_live;
  host.display2 = dual_window ? &display2 : nullptr;
  host.cli = &cli;
  host.reopen = [&] { reopen_display(); };
  // The layout hotkeys keep what they changed where the menu's SAVE TO says, as a menu change would be.
  auto store_hotkey_layout = [&](const char* key, const std::string& value) {
#if DSPERATE_PI4
    host.keep(key, value);
#else
    const std::string& path = host.save_per_game() ? session.game_ini : global_ini;
    if (!ds::sdl::Config::store(path, key, value)) std::fprintf(stderr, "settings: cannot write %s\n", path.c_str());
    else VLOG("settings: %s = %s kept in %s\n", key, value.c_str(), path.c_str());
#endif
  };
  // Whole layout re-read from the config in one go. Mode is the LAYOUT
  // row's pending choice if one was made, else the live one (a hotkey or
  // loaded state may have moved it since the file was read).
  host.relayout = [&] {
    if (dual_window) {   // two windows, one screen each: only which screen is on which panel
      host.pending_mode.clear();
      VideoSetup want;
      if (!parse_video(cfg, want) || want.layout.primary == vs.layout.primary) return;
      vs.layout.primary = want.layout.primary;
      display.set_only_screen(vs.layout.primary);
      display2.set_only_screen(1 - vs.layout.primary);
      menu_dirty = true;
      return;
    }
    VideoSetup want;
    if (!parse_video(cfg, want)) { host.pending_mode.clear(); return; }
    want.layout.mode = host.effective_mode();
    host.pending_mode.clear();
    display.set_layout(want.layout);
    vs.layout = want.layout;
    display.set_small_screen_fx(want.small_screen_fx);
    vs.small_screen_fx = want.small_screen_fx;
    pip_alpha = static_cast<int>(want.layout.pip_alpha * 255.0 + 0.5);
    apply_visibility();
    menu_dirty = true;
  };
  host.refullscreen = [&] {
    if (display.fullscreen() == cfg.flag("video.fullscreen", false)) return;
    display.toggle_fullscreen();
    if (dual_window) display2.toggle_fullscreen();
    menu_dirty = true;
  };
  // Declared here since host.apply needs to call it (NETWORK FEATURES is live).
  std::function<void(const std::string&)> set_net_mode;
  // Push one changed key into the running machine. Anything not named here
  // either needs the display reopened (below) or is only read at startup.
  host.apply = [&](const char* key, const std::string& v) {
    const auto is = [&](const char* k) { return std::strcmp(key, k) == 0; };
    const bool on = v == "1" || v == "true" || v == "yes" || v == "on";
    if (is("pad.stylus_speed")) { host.reconfigure_input(); return; }
    if (is("ui.language")) {
      if (!ds::i18n::set_language(v)) std::fprintf(stderr, "lang: no %s translation, so the menus stay in English\n", v.c_str());
      return;
    }
    if (is("emu.dsi_camera_image")) { apply_camera_image(nds, cfg); return; }
    if (is("emu.brightness")) {
      bl_level = std::clamp(std::atoi(v.c_str()), 1, 5);
      if (backlight_live) {
        host_backlight.set_level(bl_level);
        nds.io.set_backlight_level(bl_level);   // the DSi's own level: its menu shows the same
        bl_seen.level = nds.io.backlight().level;
      }
      return;
    }
    if (is("slot2.solar")) { if (ds::slot2::GameCart* g = nds.gba_cart()) g->set_light_level(std::atoi(v.c_str())); return; }
    if (is("emu.frameskip")) { if (!net_live) fs_limit = std::atoi(v.c_str()); return; }
    if (is("emu.frameskip_mode")) { fs_adaptive = v != "fixed"; return; }
    if (is("emu.timing")) { if (v == "turbo" && !turbo_warned) turbo_warned = turbo_note = true; return; }   // read at launch; the warning is the frame loop's toast
    if (is("emu.dsi_nand_shortcuts")) {
      shortcuts_note = sync_nand_shortcuts(on);   // shown by the frame loop's toast
      if (boot_firmware && nds.cart) games = enumerate_library(cfg);
      return;
    }
    // NETWORK FEATURES: live, so a player can put the radio up and down without quitting.
    if (is("net.mode")) { if (set_net_mode) set_net_mode(v); return; }
    if (is("emu.speed")) { speed_pct = std::atoi(v.c_str()); apply_limiter(); return; }
    if (is("emu.limiter")) { limiter_mode = v; apply_limiter(); return; }
    if (is("audio.buffer_size")) { apply_audio_buffer(v); return; }
    if (is("audio.hw_filter")) { apply_hw_audio(on); return; }
    if (is("audio.latency_frames")) { audio.set_buffer_ms(std::atoi(v.c_str()) * ds::sdl::Audio::FRAME_MS); return; }
    if (is("emu.ff_speed")) { ff_speed = std::atoi(v.c_str()); return; }
    if (is("emu.ff_skip")) { ff_skip = std::atoi(v.c_str()); return; }
    if (is("emu.autosave")) { autosave = on; return; }
    if (is("pad.analog") || is("pad.analog_deadzone") || is("pad.analog_invert_y") || is("pad.analog_layout") ||
        is("pad.analog_sensitivity_left") || is("pad.analog_sensitivity_right")) {
      input.configure(cfg);
      session.refresh_analog(nds, cfg);
      return;
    }
    if (is("video.aa")) {
      ds::gpu::Renderer3D& r3 = nds.gpu3d.renderer();
      const bool was = r3.aa(), was_edge = r3.aa_edge();
      apply_aa(nds, v);
      if (*r3.gpu_api() && (r3.aa() != was || r3.aa_edge() != was_edge)) warm_gpu3d(r3.aa(), gpu3d_scale2, true);   // the raster is rebuilt for it at the next frame
      return;
    }
    if (is("video.colour")) { apply_colour(nds, v); return; }
    if (is("video.gpu3d")) { std::string why; if (on) warm_gpu3d(nds.gpu3d.renderer().aa(), gpu3d_scale2, true); if (!nds.gpu3d.renderer().set_gpu(on, &why)) { std::fprintf(stderr, "gpu3d: unavailable (%s), drawing on the CPU\n", why.c_str()); gpu3d_note = why.empty() ? "?" : why; } return; }
    if (is("video.gpu3d_scale")) {
      gpu3d_scale2 = scale2_of(std::atof(v.c_str()));
      if (*nds.gpu3d.renderer().gpu_api()) warm_gpu3d(nds.gpu3d.renderer().aa(), gpu3d_scale2, true);
      return;
    }
#if DSPERATE_PI4
    if (is("video.gpu3d_textures")) { nds.gpu3d.renderer().set_texture_scale(static_cast<ds::u32>(std::max(1, std::atoi(v.c_str())))); return; }
    if (is("video.filter_2d")) { display.set_filter_2d(filter_2d_of(v)); display2.set_filter_2d(filter_2d_of(v)); return; }
#endif
    if (is("video.gpu_present")) { host.reopen_wanted = true; return; }
    if (is("video.fps")) { fps_osd = on; if (on && !show_fps) { fps_mark = SDL_GetPerformanceCounter(); emu_ticks = draw_ticks = wait_ticks = 0; } return; }
    if (is("video.pip_touch_hold")) { pip_touch_hold = std::max(0, std::atoi(v.c_str())); return; }
    // Everything below moves the picture, so it's applied on menu close (Host::commit).
    if (is("video.fullscreen")) { host.fullscreen_wanted = true; return; }
    if (is("video.layout_cycle")) {
      std::vector<Disp::Mode> ring;
      if (parse_layout_cycle(v, ring) && !ring.empty()) layout_cycle = ring;
      return;
    }
    if (is("video.layout") || is("video.screen") || is("video.pip_corner") || is("video.pip_scale") ||
        is("video.pip_alpha") || is("video.screen_gap") || is("video.dominant_ratio") || is("video.dominant_threshold") ||
        is("video.small_screen_fx")) {
      host.layout_wanted = true;
      return;
    }
    // Baked into the scaler's tables at open, so applying means reopening.
    if (is("video.linear") || is("video.lcd_grid") || is("video.seam") ||
        is("video.chunky") || is("video.chunky_cell") || is("video.integer_scale"))
      host.reopen_wanted = true;
  };
  menu.set_settings_host(&host);
  // Paused, nothing is paced: the emulation thread is an ordinary task
  // (rt_budget.h) until it resumes. The menu's pages are drawn at the
  // panel's resolution, and a run of them outlasts RLIMIT_RTTIME as a
  // real-time thread.
  std::optional<ds::sdl::OffRealtime> paused_off_rt;
  auto set_paused = [&](bool p) {
    if (p == paused) return;
    paused = p;
    if (p) paused_off_rt.emplace(); else paused_off_rt.reset();
    audio.pause(p);
    display.set_page(p);
    if (p) flush_save(); else { pacer.reset(); fs_debt_ms = 0; }
    VLOG("%s\n", p ? "paused" : "resumed");
  };
  // A framed, four-second notice drawn over the game. One at a time.
  struct Toast { const char* header = nullptr; std::string title, detail; u32 points = 0; int frames = 0; bool shot = false; };   // shot: a screenshot's notice (one at a time)
  std::deque<Toast> toast_queue;
  Toast toast_now;
  int toast_left = 0;
  ds::sdl::Rect toast_last{};          // what the canvas has to take back out
  constexpr int TOAST_FRAMES = 240;    // four seconds: long enough to read two lines
  constexpr int TOAST_INFO_FRAMES = 150;
  constexpr int TOAST_SHOT_FRAMES = 90;   // a screenshot's notice: a glance
  // DSi state loaded without an SD card. Twice a toast's time.
  auto sd_note_toast = [&] {
    if (nds.sd_card_note.empty()) return;
    Toast t;
    t.header = tr("SD CARD");
    t.title = tr("LEFT OUT OF THE STATE");
    t.detail = nds.sd_card_note.find("without one") != std::string::npos ? tr("THE STATE HAD NO CARD") : tr("ITS FOLDER HAS CHANGED");
    t.frames = TOAST_FRAMES * 2;
    toast_queue.push_back(std::move(t));
  };
  sd_note_toast();   // covers the state autoloaded at startup
  bool dsp_warned = false;   // the DSP warning below has been shown for this start
  bool dsi_timing_warned = false;   // so has the timing one

  auto toast_step = [&] {
    if (toast_left > 0) { --toast_left; return; }
    if (toast_queue.empty()) return;
    toast_now = std::move(toast_queue.front());
    toast_queue.pop_front();
    toast_left = toast_now.frames;
  };
  const auto toast_on = [&] { return toast_left > 0; };
  auto draw_toast_on = [&](const ds::sdl::Canvas& c) {
    ds::sdl::draw_toast(c, toast_now.header, toast_now.title.c_str(),
                        toast_now.detail.empty() ? nullptr : toast_now.detail.c_str(),
                        toast_now.points);
  };

#if DSPERATE_CHEEVOS
  // RetroAchievements, Casual mode. Off unless asked for; every failure is
  // reported once and then ignored.
  ds::cheevos::Client cheevos;
  const bool cheevos_on = cfg.flag("cheevos.enabled", false);
#endif
#if DSPERATE_NET
  std::unique_ptr<ds::net::LanMp> lan;
  std::unique_ptr<ds::net::SlirpDriver> slirp;
  // One function for starting/stopping a session, used at startup and the
  // menu's NETWORK FEATURES row. `mode` is a net.mode value plus "join" for
  // --lan-join. What a session takes away, it gives back on the way out.
  // Set when a guest heard nobody: see begin_guest_scan below.
  bool guest_retry_armed = false, radio_was_on = false, scanning = false;
  // net.mode = join with no answer yet: keep trying from the frame loop.
  bool join_pending = false;
  Uint32 next_join_ms = 0;
  bool knobs_held = false;
  int held_speed = 100; std::string held_limiter = "auto";
  int  held_fs_limit = 0;
  bool held_ff_toggle = false;
  auto take_away_for_session = [&] {
    if (knobs_held) return;
    knobs_held = true;
    held_fs_limit = fs_limit;
    held_ff_toggle = ff_toggle;
    held_speed = speed_pct;
    held_limiter = limiter_mode;
    // A console in a session runs at the console's rate, full stop: the peer keeps time.
    if (speed_pct != 100 || limiter_mode != "auto") {
      if (speed_pct != 100 || !limiter_off)
        std::fprintf(stderr, "net: the game runs at the console's own rate for this session -- the network keeps time\n");
      speed_pct = 100;
      limiter_mode = "auto";
      apply_limiter();
    }
    if (fs_limit > 0) {
      std::fprintf(stderr, "net: frameskip is off for this session -- the emulator cannot set its own pace while the network keeps time\n");
      fs_limit = 0;
    }
    if (ff_toggle) {
      std::fprintf(stderr, "net: fast forward is off for this session\n");
      ff_toggle = false;
    }
  };
  auto give_back_after_session = [&] {
    if (!knobs_held) return;
    knobs_held = false;
    fs_limit = held_fs_limit;
    ff_toggle = held_ff_toggle;
    if (speed_pct != held_speed || limiter_mode != held_limiter) {
      speed_pct = held_speed;
      limiter_mode = held_limiter;
      apply_limiter();
      std::fprintf(stderr, "net: the frame limiter is back where it was -- the session is over\n");
    }
  };
  // Keep each line to about 24 characters: toast_box truncates past two
  // thirds of the DS screen width.
  auto net_toast = [&](const char* title, const char* detail, int frames) {
    Toast t;
    t.header = tr("LOCAL WIRELESS");
    t.title = title;
    if (detail) t.detail = detail;
    t.frames = frames;
    toast_queue.push_back(std::move(t));
  };
  // net.lan_timeout_ms (DS_LAN_TIMEOUT_MS wins): how long one MP wait may
  // hold the frame. Over a Wi-Fi access point, raise it before the games give up.
  auto make_lan = [&] {
    auto l = std::make_unique<ds::net::LanMp>();
    const char* env = std::getenv("DS_LAN_TIMEOUT_MS");
    l->set_recv_timeout_ms(env ? std::atoi(env) : static_cast<int>(cfg.num("net.lan_timeout_ms", ds::net::LanMp::kDefaultRecvTimeoutMs)));
    // net.lan_horizon (DS_LAN_HORIZON wins): the MP host tells its clients how long it will send nothing, so
    // they keep emulating instead of stopping for its next frame. Only between consoles that both have it on.
    { const char* hz = std::getenv("DS_LAN_HORIZON"); l->set_horizon(hz ? std::atoi(hz) != 0 : cfg.flag("net.lan_horizon", false)); }
    if (l->recv_timeout_ms() != ds::net::LanMp::kDefaultRecvTimeoutMs) VLOG("lan: MP waits bounded at %d ms\n", l->recv_timeout_ms());
    return l;
  };
  set_net_mode = [&](const std::string& mode) {
    // Down first: a guest says goodbye rather than going silent.
    join_pending = false;
    if (lan) { lan->cancel_join(); lan->end_session(); nds.io.wifi.set_transport(nullptr); lan.reset(); }
    if (slirp) { nds.io.set_net_driver(nullptr); slirp->stop(); slirp.reset(); }
    const bool was_live = net_live;
    net_live = false;

    if (mode == "internet") {
      // Wiimmfi's and WiiLink's resolvers answer Nintendo's own hostnames
      // with their own servers. wifi.dns also takes any address, since
      // these have moved before.
      auto dns = ds::net::SlirpDriver::Dns::Custom;
      ds::u32 dns_addr = ds::net::SlirpDriver::kWiimmfiDns;
      const std::string where = dns_arg ? dns_arg : cfg.str("wifi.dns", "wiimmfi");
      if (!ds::net::SlirpDriver::parse_dns(where, dns, dns_addr))
        std::fprintf(stderr, "wifi.dns: \"%s\" is not host, wiimmfi, wiilink or an address; using wiimmfi\n", where.c_str());
      slirp = std::make_unique<ds::net::SlirpDriver>();
      if (!slirp->start(dns, dns_addr)) {
        std::fprintf(stderr, "internet: %s\n", slirp->error().c_str());
        slirp.reset();
      } else {
        nds.io.set_net_driver(slirp.get());
        net_live = true;
        VLOG("internet: up, DNS %s\n", where.c_str());
      }
    } else if (mode == "auto" || mode == "guest" || mode == "host" || mode == "join") {
      lan = make_lan();
      bool up = lan->ok();
      if (up && (mode == "auto" || mode == "guest")) {
        // Same scan either way; auto may fall back to hosting, guest may not.
        const auto role = lan->start_auto(lan_name, 2500, 16, mode == "auto");
        up = role != ds::net::LanMp::Role::None;
        if (up) VLOG("netplay: %s\n", role == ds::net::LanMp::Role::Host ? "no session heard, hosting" : ("joined " + lan->peer_name()).c_str());
      } else if (up && mode == "join") {
        // Not start_client: a guest launched before its host would give up
        // after one try. Wait a moment for a host that is already up, then
        // keep the attempt running from the frame loop (join_pending).
        up = lan->begin_join(lan_name, lan_join) && lan->step_join(2000) == 1;
        if (!up && lan->ok()) {
          join_pending = true;
          next_join_ms = SDL_GetTicks() + 1000;
          std::fprintf(stderr, "lan: %s not answering yet (%s); still trying\n", lan_join, lan->error().c_str());
          net_toast(tr("WAITING FOR HOST"), lan_join, TOAST_INFO_FRAMES);
          return;
        }
      } else if (up) {
        up = lan->start_host(lan_host ? lan_host : lan_name, 16);
      }
      if (!up) {
        std::fprintf(stderr, "lan: %s\n", lan->error().c_str());
        lan.reset();
        // Guest heard nobody: try again when the game asks for its radio.
        if (mode == "guest") guest_retry_armed = true;
      } else {
        VLOG("lan: %s, player %d\n", lan->is_host() ? "hosting" : "joined", lan->my_id());
        nds.io.wifi.set_transport(lan.get());
        // Hosting with nobody in the session is not a live session (LanMp::live). net.mode = auto hosts
        // whenever nobody else is on the LAN yet, so a player alone would otherwise lose save states, fast
        // forward, speed, frameskip, reset and the pausing menu for the whole game. The guest watch in the
        // frame loop makes the host live when the first guest joins and gives it all back when the last leaves.
        net_live = lan->live();
        if (!net_live) std::fprintf(stderr, "lan: hosting, nobody has joined: single play until a guest does\n");
      }
    }

    if (net_live) take_away_for_session();
    else give_back_after_session();
    menu.set_network_session(net_live);
    // Pause menu is a stop with no session, an overlay with one.
    if (menu.open() && net_live != was_live) {
      if (net_live) { set_paused(false); display.set_page(true); }
      else set_paused(true);
      menu_dirty = true;
    }
  };
  // A guest that heard nobody gets one more go when the game first puts a
  // frame on the air. Once only, guest-mode only (auto hosts when it hears
  // nothing). Signal is Wifi::tx_frames(), NOT radio power (fires too
  // early). Spread across frames, unlike start_auto's blocking scan.
  Uint32 scan_began_ms = 0;
  constexpr Uint32 kScanMs = 2500;   // as start_auto: a host beacons once a second
  auto begin_guest_scan = [&] {
    guest_retry_armed = false;
    if (!lan) lan = make_lan();
    if (!lan->ok() || !lan->start_discovery()) {
      std::fprintf(stderr, "lan: %s\n", lan->error().c_str());
      lan.reset();
      net_toast(tr("SCAN FAILED"), tr("THE NETWORK REFUSED IT"), TOAST_FRAMES);
      return;
    }
    scanning = true;
    scan_began_ms = SDL_GetTicks();
    VLOG("lan: the game is on the air; looking for a session\n");
    net_toast(tr("LOOKING FOR A SESSION"), nullptr, static_cast<int>(kScanMs) * 60 / 1000);
  };
  auto finish_guest_scan = [&] {
    scanning = false;
    if (!lan) return;
    if (!lan->scan_join(lan_name)) {
      std::fprintf(stderr, "lan: %s\n", lan->error().c_str());
      lan.reset();
      net_toast(tr("NO SESSION FOUND"), tr("NOBODY IS HOSTING HERE"), TOAST_FRAMES);
      return;
    }
    nds.io.wifi.set_transport(lan.get());
    net_live = true;
    take_away_for_session();
    menu.set_network_session(true);
    VLOG("lan: joined %s as player %d\n", lan->peer_name().c_str(), lan->my_id());
    net_toast(tr("JOINED A SESSION"), lan->peer_name().c_str(), TOAST_INFO_FRAMES);
  };
  {
    // What the flags and net.mode asked for, in the words set_net_mode takes.
    const char* mode = lan_join ? "join" : lan_host ? "host" : netplay ? "auto"
                     : lan_guest ? "guest" : internet ? "internet" : "off";
    if (std::strcmp(mode, "off") != 0) set_net_mode(mode);
  }
#else
  if (lan_host || lan_join || netplay || lan_guest) std::fprintf(stderr, "lan: built without DSPERATE_NET\n");
  if (internet) std::fprintf(stderr, "internet: built without DSPERATE_NET\n");
#endif
#if DSPERATE_CHEEVOS
  std::string cheevos_hash;      // the running game's identity; empty if it could not be hashed
  bool cheevos_set_asked = false;
  // The cart's hash, or for a DSiWare title run from NAND, the one taken
  // when read. The loader cart is not a game and gets none.
  auto cheevos_identify = [&](const std::string& name) {
    cheevos_hash.clear();
    cheevos_set_asked = false;
    std::string err;
    if (!nds.cart) { cheevos_hash = dsi_title_cheevos_hash; return; }
    if (!ds::cheevos::rom_hash(nds.cart->source(), name, cheevos_hash, err, nds.dsi))
      std::fprintf(stderr, "cheevos: cannot identify this ROM: %s\n", err.c_str());
  };

  auto cheevos_show = [&] {
    for (const ds::cheevos::Message& m : cheevos.take_messages()) {
      std::fprintf(stderr, "cheevos: %s%s%s\n", m.text.c_str(),
                   m.detail.empty() ? "" : " -- ", m.detail.c_str());
      // Through shot_pending (hotkey's path): captures the game, not the
      // toast, which is drawn onto the canvas afterwards.
      if (m.kind == ds::cheevos::Message::Kind::Unlock && cfg.flag("cheevos.auto_screenshot", false))
        shot_pending = true;
      if (!cfg.flag("cheevos.toasts", true)) continue;
      Toast t;
      t.header = m.kind == ds::cheevos::Message::Kind::Unlock ? tr("ACHIEVEMENT UNLOCKED")
               : m.kind == ds::cheevos::Message::Kind::Problem ? "RETROACHIEVEMENTS" : nullptr;
      t.title = m.text;
      t.detail = m.detail;
      t.points = m.points;
      t.frames = m.kind == ds::cheevos::Message::Kind::Unlock ? TOAST_FRAMES : TOAST_INFO_FRAMES;
      toast_queue.push_back(std::move(t));
    }
  };
  // Cached rather than rebuilt per frame: rc_client_create_achievement_list allocates.
  struct CheevosMenuHost final : ds::sdl::CheevosHost {
    ds::cheevos::Client* c = nullptr;
    std::vector<ds::cheevos::Client::Achievement> rows;
    ds::cheevos::Client::Summary sum{};
    void refresh() {
      if (!c) return;
      rows = c->achievements();
      sum = c->summary();
    }
    std::string status() const override {
      if (!c) return tr("NOT AVAILABLE IN THIS BUILD");
      switch (c->state()) {
      case ds::cheevos::State::Off:
        return c->unavailable_reason().empty() ? std::string(tr("TURNED OFF")) : c->unavailable_reason();
      case ds::cheevos::State::SignedOut:   return tr("NOT SIGNED IN");
      case ds::cheevos::State::SigningIn:   return tr("SIGNING IN...");
      case ds::cheevos::State::SignedIn:    return trf("SIGNED IN AS {1}", {c->username()});
      case ds::cheevos::State::LoadingGame: return tr("LOADING ACHIEVEMENTS...");
      case ds::cheevos::State::Playing:     return trf("SIGNED IN AS {1}", {c->username()});
      case ds::cheevos::State::EmptySet:
        return tr("NO ACHIEVEMENTS PUBLISHED FOR THIS GAME YET");
      case ds::cheevos::State::NoSet:
        return trf("NO ACHIEVEMENTS FOR THIS ROM - HASH {1}", {c->game_hash()});
      }
      return "";
    }
    std::string progress() const override {
      if (!c || sum.total == 0) return {};
      // Encore explains why an already-earned achievement unlocks again.
      const std::initializer_list<std::string> n = {std::to_string(sum.unlocked), std::to_string(sum.total),
                                                    std::to_string(sum.points_earned), std::to_string(sum.points)};
      return c->encore() ? trf("{1}/{2} EARNED  {3}/{4} POINTS  (ENCORE)", n) : trf("{1}/{2} EARNED  {3}/{4} POINTS", n);
    }
    bool signed_in() const override {
      if (!c) return false;
      const auto st = c->state();
      return st == ds::cheevos::State::SignedIn || st == ds::cheevos::State::Playing ||
             st == ds::cheevos::State::LoadingGame || st == ds::cheevos::State::NoSet ||
             st == ds::cheevos::State::EmptySet;
    }
    bool has_set() const override { return !rows.empty(); }
    int row_count() const override { return static_cast<int>(rows.size()); }
    Row row(int i) const override {
      Row r;
      if (i < 0 || i >= static_cast<int>(rows.size())) return r;
      const auto& a = rows[static_cast<size_t>(i)];
      r.title = a.title;
      r.detail = (!a.unlocked && !a.progress.empty()) ? a.progress + "   " + a.description
                                                     : a.description;
      r.points = a.points;
      r.unlocked = a.unlocked;
      r.unsupported = a.unsupported;
      return r;
    }
    void sign_in(const std::string& user, const std::string& password) override {
      if (c) c->sign_in(user, password);
    }

    ds::sdl::SettingsHost* settings = nullptr;
    static const char* key_of(Option o) {
      switch (o) {
      case Option::Toasts:     return "cheevos.toasts";
      case Option::Screenshot: return "cheevos.auto_screenshot";
      case Option::Encore:     return "cheevos.encore";
      }
      return "";
    }
    bool option(Option o) const override {
      if (!settings) return false;
      const std::string v = settings->get(key_of(o));
      if (v.empty()) return o == Option::Toasts;   // only toasts default on
      return v == "true" || v == "1" || v == "on";
    }
    void set_option(Option o, bool on) override {
      if (!settings) return;
      settings->set(key_of(o), on ? "true" : "false");
      // Encore is read at game load; tell the session now for next load.
      if (o == Option::Encore && c) c->set_encore(on);
    }
    void sign_out() override {
      if (c) c->sign_out();
      rows.clear();
      sum = {};
    }
  } cheevos_menu;
  // Achievement progress in and out of save states.
  struct CheevosState final : CheevosStateHook {
    ds::cheevos::Client* c = nullptr;
    bool save(u32& game_id, std::vector<u8>& blob) override {
      if (!c) return false;
      game_id = c->game_id();
      return c->serialize_progress(blob);
    }
  } cheevos_state;

  // Puts a state's achievement progress in once a set exists for it. Called
  // before rc_client_do_frame, so the runtime never evaluates stale progress.
  auto cheevos_apply_state = [&] {
    if (!g_cheevos_pending.waiting) return;
    if (cheevos.state() == ds::cheevos::State::LoadingGame ||
        cheevos.state() == ds::cheevos::State::SigningIn) return;   // not yet; keep waiting
    if (cheevos.state() != ds::cheevos::State::Playing) {
      g_cheevos_pending = {};
      return;
    }
    // Game id must match, or applying it is how a false unlock happens; a
    // mismatch resets rather than guesses.
    const bool ok = !g_cheevos_pending.blob.empty() && g_cheevos_pending.game_id != 0 &&
                    g_cheevos_pending.game_id == cheevos.game_id() &&
                    cheevos.deserialize_progress(g_cheevos_pending.blob.data(),
                                                 g_cheevos_pending.blob.size());
    if (!ok) cheevos.reset();
    VLOG("cheevos: state progress %s\n", ok ? "restored" : "reset (none carried, or it did not apply)");
    g_cheevos_pending = {};
  };

  if (cheevos_on) {
    cheevos_menu.c = &cheevos;
    cheevos_menu.settings = &host;
    menu.set_cheevos_host(&cheevos_menu);
    cheevos_state.c = &cheevos;
    g_cheevos_state = &cheevos_state;
  }

  // Watches for the moment sign-in (asynchronous) completes, rather than
  // asking for the set at boot and reporting a misleading "Login required".
  // Also what lets signing in from the menu load the set for a running game.
  // Without this the account page sits on "SIGNING IN..." until the player
  // presses something, since the menu only recomposites on a detected change.
  ds::cheevos::State cheevos_drawn_state = ds::cheevos::State::Off;
  auto cheevos_menu_follow = [&] {
    if (cheevos.state() == cheevos_drawn_state) return;
    cheevos_drawn_state = cheevos.state();
    cheevos_menu.refresh();   // the list and the counts move with it
    menu_dirty = true;
  };

  auto cheevos_catch_up = [&] {
    if (cheevos_set_asked || cheevos_hash.empty()) return;
    if (cheevos.state() != ds::cheevos::State::SignedIn) return;
    cheevos_set_asked = true;
    cheevos.load_game(nds, cheevos_hash);
  };
  if (cheevos_on) {
    std::string err;
    if (!cheevos.start(err)) {
      std::fprintf(stderr, "cheevos: %s\n", cheevos.unavailable_reason().c_str());
    } else {
      // Before anything loads: rcheevos evaluates encore at game load and
      // ignores it afterwards.
      cheevos.set_encore(cfg.flag("cheevos.encore", false));
      // A password is never kept; an expired token fails and the player
      // signs in again from the menu.
      ds::cheevos::Credentials creds;
      // A token file named on the command line overrides whatever is
      // stored; nothing is written back, the file isn't ours.
      const std::string token_file = cfg.str("cheevos.token_file");
      if (!token_file.empty()) {
        if (!ds::cheevos::read_token_file(token_file, creds, err)) {
          std::fprintf(stderr, "cheevos: %s\n", err.c_str());
        } else {
          if (creds.username.empty()) creds.username = cfg.str("cheevos.username");
          if (creds.username.empty()) {
            std::fprintf(stderr, "cheevos: %s has a token but no username; pass --cheevos-user or set cheevos.username\n",
                         token_file.c_str());
            creds = ds::cheevos::Credentials{};
          } else {
            std::fprintf(stderr, "cheevos: using the token from %s\n", token_file.c_str());
          }
        }
      }
      if (creds.empty() &&
          !ds::cheevos::load_credentials(ds::sdl::Config::dir(), creds, err) && !err.empty())
        std::fprintf(stderr, "cheevos: %s\n", err.c_str());
      // Failing that, the CFW front end's own sign-in: only the token is
      // read, never the password. Ours wins once we have one.
      if (creds.empty() && cfg.flag("cheevos.use_system_login", true)) {
        std::string from;
        if (ds::cheevos::import_cfw_credentials(creds, from))
          std::fprintf(stderr, "cheevos: using the sign-in from %s\n", from.c_str());
      }
      if (!creds.empty()) cheevos.sign_in_with_token(creds.username, creds.token);
      else std::fprintf(stderr, "cheevos: not signed in\n");

      // Safe to hash the cart's source here: read_unpatched reads past the
      // secure-area rewrite Cart has already done by this point.
      if (!launcher) cheevos_identify(session.rom_path);
    }
    cheevos_show();
  }
#endif
  // Starting a game from the loader cart's picker (and DS_LAUNCH_AT, which
  // does the same from a script).
  bool from_list = false;   // the game running was picked from the list: POWER CYCLE goes back to it
  // Every way out of the menu, and of the session, goes through this. A cheat's enabled flag
  // changes the moment it is toggled, so leaving without it (Reset, Load)
  // runs the code while the stick channel it reads stays off, and a scheme
  // that removes the digital controls then leaves the player with none.
  auto apply_cheat_changes = [&] {
    if (!menu.cheats_dirty()) return;
    session.save_enabled(nds);
    session.refresh_analog(nds, cfg);
    menu.clear_cheats_dirty();
  };
  auto launch_game = [&](const std::string& pick) {
    const ds::sdl::OffRealtime off_rt;   // reset, ROM, save and state: one-shot work
    VLOG("launcher: %s\n", pick.c_str());
    // DSiWare runs with the launcher hand-off and a made-up NAND; no way
    // back to the DS menu, the session ends when the title does.
    const bool pick_shortcut = ds::io::is_shortcut_name(pick);
    const bool pick_dsi = pick_shortcut || ds::io::file_is_dsiware(pick);
    if (pick_shortcut && shortcut_nand.empty()) {
      std::fprintf(stderr, "launcher: %s needs the NAND (paths.dsi_nand in %s)\n", pick.c_str(), global_ini.c_str());
      return;
    }
    bool left_dsi = false;                      // a DS pick leaving the DSi machine
    if (pick_dsi && !have_dsi_bios()) {
      std::fprintf(stderr, "launcher: %s is DSiWare and needs the DSi BIOS pair (paths.bios9i/paths.bios7i in %s)\n", pick.c_str(), global_ini.c_str());
      return;
    }
    if (pick_dsi && !nds.bios_native) {
      std::fprintf(stderr, "launcher: %s is DSiWare and needs the DS BIOS dumps too (paths.bios9/paths.bios7 in %s); the built-in FreeBIOS cannot boot a DSi\n",
                   pick.c_str(), global_ini.c_str());
      return;
    }
    flush_save();
#if DSPERATE_JIT
    // Back off the firmware's strict timing: the game wants the speed.
    if (jit) { ds::jit::set_strict(std::getenv("DS_JIT_STRICT") != nullptr); ds::jit::flush_all(); }
#endif
    if (pick_dsi) {
      std::string err;
      if (!nds.load_dsi_bios(dsi_bios9i, dsi_bios7i, &err) || !nds.bios_native_dsi) {
        std::fprintf(stderr, "launcher: dsi bios: %s\n", err.empty() ? "not found" : err.c_str());
        return;
      }
      if (!open_dsi_sd()) return;
      // Replaces the DS firmware (its settings saved by flush_save above); the DSi's takes its override.
      if (have_dsi_fw && !cli.has("paths.firmware") && fw != dsi_fw) {
        if (!nds.load_bios(bios9, bios7, dsi_fw, user, &err)) {
          std::fprintf(stderr, "launcher: dsi firmware: %s\n", err.c_str());
          input.request_quit();   // the DS firmware is gone: nothing to go back to
          return;
        }
        nds.set_wifi_mac_suffix(static_cast<u32>(cfg.num("net.mac_suffix", 0)));
        fw_override = nds.firmware_synthetic ? std::string() : override_for(dsi_fw);
        host.fw_override = fw_override;
        load_fw_settings();
        VLOG("launcher: DSi firmware %s\n", dsi_fw.c_str());
      }
      nds.dsi_nand.close();
      if (pick_shortcut && !nds.load_dsi_nand(shortcut_nand, &err)) {
        std::fprintf(stderr, "launcher: dsi nand: %s\n", err.c_str());
        input.request_quit();
        return;
      }
      nds.dsi_nand_synthetic = false;
      nds.dsi_nand_boot = false;   // picked from the DSi launcher: made-up NAND is handed over, not booted
      nds.dsi_boot_blobs.clear();
      nds.dsi_loader_watch = false;
      nds.set_dsi(true);
      nds.dsi_hle_launch = true;
      dsi_mode = dsi_hle = true;
    } else if (nds.dsi) {
      // DS game picked on the DSi launcher runs on a DS; DSi firmware stays loaded.
      nds.dsi_nand.close();
      nds.dsi_sd.close();   // synced by the flush_save() above; a DS has no SD slot
      nds.dsi_nand_synthetic = false;
      nds.dsi_nand_boot = false;
      nds.dsi_boot_blobs.clear();
      nds.dsi_loader_watch = false;
      nds.dsi_font_hle = false;
      nds.set_dsi(false);
      dsi_mode = dsi_hle = false;
      left_dsi = true;
    }
    nds.reset();
    discard_session_cache();
    bool loaded;
    if (pick_shortcut) {
      loaded = load_shortcut_title(pick);
    } else if (pick_dsi && is_cia_container(pick)) {
      std::vector<ds::u8> srl;
      std::string err;
      loaded = ds::io::read_dsiware(pick, srl, &err) && nds.load_rom_image(std::move(srl));
      if (!loaded) std::fprintf(stderr, "launcher: %s\n", err.c_str());
    } else {
      loaded = load_rom_notice(pick);
    }
    if (loaded && pick_dsi && !prepare_dsiware()) { input.request_quit(); return; }   // the DS machine is gone: nothing to go back to
    if (!loaded && pick_dsi) { input.request_quit(); return; }
    if (!loaded) {
      // Stay on the list: a cancelled unpacking is a change of mind, not an error.
      std::fprintf(stderr, "launcher: could not read %s\n", pick.c_str());
      return;
    }
    nds.setup_direct_boot();
    if (left_dsi) VLOG("launcher: %s on a DS (%s)\n", pick.c_str(), jit ? "recompiler" : "interpreter");
    if (pick_dsi) {
      dsi_paths = pick_shortcut ? ds::io::NandPersistPaths::beside(shortcut_nand, cfg.str("paths.saves")) : hle_paths(pick);
      import_dsiware_saves();
      sync_owner(dsi_paths);
      nand_writes_seen = nand_exported = nds.dsi_nand.writes;
      std::fprintf(stderr, "launcher: %s on the DSi\n", pick.c_str());
    }
    // --save deliberately not carried over: it pins one file for the command-line ROM.
    launcher = false;
    from_list = true;
    // The way back to the list, where the console rows are not on already (loader.console = off): RESET restarts
    // the game, so POWER CYCLE is it.
    if (!console_rows) menu.set_console_rows(true, 0);
    merge_game_config(nds.cart ? nds.cart->header().game_code : nullptr, pick);
    input.configure(cfg);
    session.open(nds, cfg, pick, nullptr);
#if DSPERATE_CHEEVOS
    if (cheevos_on) { cheevos.unload_game(); cheevos_identify(pick); }
#endif
    menu.set_cheats(&nds.cheats.codes, &session.cheats.groups);
    session.load_enabled(nds);
    session.refresh_analog(nds, cfg);
    fill_slot2(choose_slot2());
    session.sav = choose_cart_save();
    rumble_seen = gba_writes_seen = 0;
    if (!load_save(nds, session.sav)) {
      // Nothing of this game may be written over a save that could not be read.
      start_failed(pick, tr("SAVE CANNOT BE READ"));
      saves_blocked = true;
      input.request_quit();
      return;
    }
    // After the battery save: the game goes on from the state's save memory; never during replay/recording.
    if (const std::string a = log.reading() || log.writing()
                                  ? std::string()
                                  : autoload_path(nds, session.states_dir, cfg.flag("emu.autoload", false));
        !a.empty() && load_state_file(nds, a, loaded_layout, got_layout)) {
      std::fprintf(stderr, "state: autoloaded %s\n", a.c_str());
      nds.io.wifi.retell_transport();
      session.refresh_analog(nds, cfg);
      apply_loaded_layout();
      sd_note_toast();
    }
    sram_writes_seen = nds.cart ? nds.cart->sram_writes() : 0;
    state_slot = 0;
    refresh_slots();
    // The machine's registers are a reset's (or a state's), not the console changing its brightness: a DS reports
    // the DS Lite power chip's level, 1 after a reset, where the DSi it left reported its own. Taken as the console's
    // choice, a DS game picked in DSi mode set the panels to 1 and wrote it to the config.
    bl_seen = nds.io.backlight();
    menu.set_open(false);
    set_paused(false);
  };
  auto pump_menu = [&] {
      if (!menu.open()) return;
      // Ticked every idle pass: held-direction repeat and name scrolling need elapsed time.
      const Uint32 now_ms = SDL_GetTicks();
      const u32 elapsed = static_cast<u32>(now_ms - menu_ms);
      menu_ms = now_ms;
      if (host.capturing()) menu_dirty = true;   // shows "PRESS ANY..." until collected
      menu.face_presses(input.take_menu_faces());
      bool cycle_swap = false;   // SWAP falls through to POWER CYCLE's case
      switch (menu.update(input.take_menu_presses(), input.menu_held(), elapsed)) {
      case Menu::Result::None: break;
      case Menu::Result::Resume:
        state_slot = menu.slot();
        apply_cheat_changes();
        menu.set_open(false);
        display.set_page(false);
        set_paused(false);
        break;
      // Same guards as the save-state hotkeys.
      case Menu::Result::Save:
        if (net_live) std::fprintf(stderr, "state: not during a network session\n");
        else if (save_readonly) std::fprintf(stderr, "state: not during a replay\n");
        else if (save_state_file(nds, state_path(nds, session.states_dir, menu.slot()), display.current_layout())) {
          g_state_refused.clear();   // the slot now holds a state this build made
          flush_save();
        }
        refresh_slots();
        break;
      case Menu::Result::Load:
        if (net_live) { std::fprintf(stderr, "state: not during a network session\n"); break; }
        if (save_readonly) { std::fprintf(stderr, "state: not during a replay\n"); break; }
        if (log.writing()) { std::fprintf(stderr, "state: not while recording\n"); break; }
        apply_cheat_changes();
        flush_save();   // what the game has written so far reaches its file before the state replaces the memory
        // A load leaves the menu too: the player wants to see where they landed.
        if (load_state_file(nds, state_path(nds, session.states_dir, menu.slot()), loaded_layout, got_layout)) {
          nds.io.wifi.retell_transport();   // a host alone may load; the state carries the radio
          session.refresh_analog(nds, cfg);
          apply_loaded_layout();
          sd_note_toast();
          state_slot = menu.slot();
          menu.set_open(false);
          set_paused(false);
          audio.clear();
          pacer.reset();
          fs_debt_ms = 0;
          flush_save();
        } else refresh_slots();
        break;
      case Menu::Result::Launch:
        apply_cheat_changes();
        if (no_firmware) {
          // Nothing ran: the game gets a session of its own, the way a launcher would start it.
          std::fprintf(stderr, "launcher: %s, by direct boot\n", menu.chosen().c_str());
          g_restart_args = command_line_for(argc, argv, rom_argi, menu.chosen());
          setenv("DSPERATE_PICKED", "1", 1);
          g_restart = true;
          input.request_quit();
          break;
        }
        launch_game(menu.chosen());
        break;
      case Menu::Result::Quit:
        apply_cheat_changes();
        if (g_supervised) { std::fprintf(stderr, "power off\n"); g_exit_code = kExitPowerOff; }
        input.request_quit();
        break;
      case Menu::Result::Delete: {
        const std::string path = slot_path(menu.doomed_slot());
        if (std::remove(path.c_str()) != 0) std::fprintf(stderr, "state: cannot delete %s: %s\n", path.c_str(), std::strerror(errno));
        else std::fprintf(stderr, "state: deleted %s\n", path.c_str());
        if (menu.doomed_slot() == Menu::kAutoSlot) { std::string png = path; png.replace(png.size() - 3, 3, "png"); std::remove(png.c_str()); }
        if (menu.doomed_slot() == menu.slot()) g_state_refused.clear();
        refresh_slots();
        break;
      }
      // Same guards as a reset. SWAP keeps the choice for a start with no game named (loader.console).
      case Menu::Result::Swap: cycle_swap = true; [[fallthrough]];
      case Menu::Result::PowerCycle: {
        const bool swap = cycle_swap;
        const char* what = swap ? "swap" : "power cycle";
        if (net_live) { std::fprintf(stderr, "%s: not during a network session\n", what); break; }
        if (save_readonly) { std::fprintf(stderr, "%s: not during a replay\n", what); break; }
        if (log.writing()) { std::fprintf(stderr, "%s: not while recording\n", what); break; }
        apply_cheat_changes();
        const bool to_dsi = swap ? !boot_dsi : boot_dsi;
        if (swap && !ds::sdl::Config::store(global_ini, "loader.console", to_dsi ? "dsi" : "ds"))
          std::fprintf(stderr, "swap: cannot write loader.console to %s\n", global_ini.c_str());
        std::fprintf(stderr, "%s: to the %s\n", what, to_dsi ? "DSi Menu" : "DS menu");
        // Without the console rows (a game off the list under loader.console = off): the start this one had.
        if (console_rows || swap) g_restart_args = firmware_command_line(argc, argv, rom_argi, to_dsi);
        g_restart = true;
        input.request_quit();
        break;
      }
      // Same guards as a load.
      case Menu::Result::Reset:
        if (net_live) { std::fprintf(stderr, "reset: not during a network session\n"); break; }
        if (save_readonly) { std::fprintf(stderr, "reset: not during a replay\n"); break; }
        if (log.writing()) { std::fprintf(stderr, "reset: not while recording\n"); break; }
        apply_cheat_changes();
        // The game starts over, wherever it was started from (POWER CYCLE is the way back to the console's menu).
        // Same as the power-off path below, but no autosave.
        std::fprintf(stderr, "reset\n");
        flush_save();
#if DSPERATE_JIT
        if (jit) ds::jit::flush_all();
#endif
        nds.reset();
        if (!boot_firmware || nds.dsi || from_list) nds.setup_direct_boot();   // a game off the list was booted directly too
        bl_seen = nds.io.backlight();   // a reset's registers are not the console's brightness (see launch_game)
        if (nds.dsi && dsi_title_lo && !dsi_menu) nds.dsi_autoload(dsi_title_lo);
        mp_ever = false;
        nds.io.wifi.retell_transport();   // a host alone may reset; the radio is off again
#if DSPERATE_CHEEVOS
        if (cheevos_on) cheevos.reset();
#endif
        sram_writes_seen = nds.cart ? nds.cart->sram_writes() : 0;
        menu.set_open(false);
        display.set_page(false);
        set_paused(false);
        audio.clear();
        pacer.reset();
        fs_debt_ms = 0;
        break;
      }
  };
  // The emulation thread takes its core; the audio, SDL and driver threads
  // started so far go to the aux core, and once more after the first frames
  // for the ones started lazily.
  ds::place_current_thread(ds::ThreadRole::Emu);
  ds::place_foreign_threads();
  while (!input.quit() && !g_signalled && (frame_limit == 0 || frames < static_cast<u64>(frame_limit))) {
    // Without dumps the game list is all there is: nothing may close it into a machine with no menu.
    if (no_firmware && (!paused || !menu.open())) {
      games = enumerate_library(cfg);
      menu.open_games();
      set_paused(true);
      menu_dirty = true;
    }
    if (frames == 120) ds::place_foreign_threads();
    SDL_Event e;
    input.set_menu_open(menu.open());
    while (SDL_PollEvent(&e)) input.handle(e, display, dual_window ? &display2 : nullptr);
#if DSPERATE_NET
    // Guest watch: a host is live only while a guest is in its session. set_net_mode decides that once,
    // when the session comes up; this follows it. The first guest in takes save states, fast forward,
    // frameskip, speed and reset away as a session from the start would, and an open pause menu stops
    // pausing and becomes the overlay (the machine cannot stop under a peer); the last one out gives it all
    // back. Checked before this frame's hotkeys, so a state saved as the guest arrives is refused.
    if (lan && lan->is_host() && lan->live() != net_live) {
      net_live = !net_live;
      if (net_live) take_away_for_session();
      else give_back_after_session();
      menu.set_network_session(net_live);
      if (menu.open()) {
        if (net_live) { set_paused(false); display.set_page(true); }
        else set_paused(true);
        menu_dirty = true;
      }
      std::fprintf(stderr, net_live ? "lan: a guest joined: no save states, fast forward, speed, frameskip or reset until the last one leaves\n"
                                    : "lan: the last guest left: single play again\n");
      net_toast(net_live ? tr("PLAYER JOINED") : tr("PLAYER LEFT"), net_live ? tr("SAVE STATES ARE OFF") : tr("SAVE STATES ARE BACK"), TOAST_INFO_FRAMES);
    }
#endif
    for (ds::sdl::Action a : input.take_actions()) {
      using A = ds::sdl::Action;
      if (!ds::sdl::feat::action(a)) continue;   // not this profile's (the bindings are none already: Input)
      switch (a) {
      case A::Pause:
        // `paused` is false throughout a network session's menu visit, so
        // this tests "is the menu up", not "is the machine stopped".
        if (paused || menu.open()) {
          state_slot = menu.slot();
          apply_cheat_changes();
          menu.set_open(false);
          display.set_page(false);
          set_paused(false);
        }
        else pause_pending = true;
        break;
      case A::VolumeUp: nds.io.dsi_volume_button(true); audio.set_volume(audio.volume() + 10); audio.set_muted(false); VLOG("volume %d%%\n", audio.volume()); break;
      case A::VolumeDown: nds.io.dsi_volume_button(false); audio.set_volume(audio.volume() - 10); VLOG("volume %d%%\n", audio.volume()); break;
      case A::Mute: audio.set_muted(!audio.muted()); VLOG("%s\n", audio.muted() ? "muted" : "unmuted"); break;
      // Anything moving the screens while paused must recomposite the menu.
      case A::Fullscreen: display.toggle_fullscreen(); if (dual_window) display2.toggle_fullscreen(); menu_dirty = true; break;
      case A::LayoutNext: case A::LayoutPrev: {
        if (dual_window) break;
        Disp::Layout l = display.current_layout();
        const int n = static_cast<int>(layout_cycle.size());
        int at = 0;
        for (int i = 0; i < n; ++i) if (layout_cycle[static_cast<size_t>(i)] == l.mode) { at = a == A::LayoutNext ? (i + 1) % n : (i + n - 1) % n; break; }
        l.mode = layout_cycle[static_cast<size_t>(at)];
        display.set_layout(l);
        apply_visibility();
        menu_dirty = true;
        VLOG("layout: %s\n", Disp::mode_name(l.mode));
        store_hotkey_layout("video.layout", Disp::mode_name(l.mode));
        break;
      }
      case A::ScreenSwap: {
        if (dual_window) {
          vs.layout.primary = 1 - vs.layout.primary;
          display.set_only_screen(vs.layout.primary);
          display2.set_only_screen(1 - vs.layout.primary);
          menu_dirty = true;
          store_hotkey_layout("video.screen", vs.layout.primary ? "bottom" : "top");
          break;
        }
        Disp::Layout l = display.current_layout();
        l.primary = 1 - l.primary;
        display.set_layout(l);
        apply_visibility();
        menu_dirty = true;
        store_hotkey_layout("video.screen", l.primary ? "bottom" : "top");
        break;
      }
      case A::PipCornerNext: {
        if (dual_window) break;
        Disp::Layout l = display.current_layout();
        l.corner = static_cast<Disp::Corner>((static_cast<int>(l.corner) + 1) % static_cast<int>(Disp::Corner::Count));
        display.set_layout(l);
        menu_dirty = true;
        store_hotkey_layout("video.pip_corner", Disp::corner_name(l.corner));
        break;
      }
      case A::Screenshot: if (paused) screenshot(nds, session.shots_dir, display.current_layout()); else { shot_pending = true; shot_notice = true; } break;
      case A::Lid: input.set_lid(!input.lid()); VLOG("lid: %s\n", input.lid() ? "closed" : "open"); if (input.lid()) flush_save(); break;
      case A::SlotNext: state_slot = (state_slot + 1) % 10; show_slot(std::to_string(state_slot)); VLOG("state slot %d\n", state_slot); break;
      case A::SlotPrev: state_slot = (state_slot + 9) % 10; show_slot(std::to_string(state_slot)); VLOG("state slot %d\n", state_slot); break;
      case A::SaveState:
        // A state freezes the machine mid-conversation, but nothing restores a network session.
        if (net_live) { std::fprintf(stderr, "state: not during a network session\n"); break; }
        if (save_readonly) { std::fprintf(stderr, "state: not during a replay\n"); break; }
        if (save_state_file(nds, state_path(nds, session.states_dir, state_slot), display.current_layout())) {
          flush_save();   // the .sav and the state never diverge
          show_slot(trf("STATE {1} SAVED", {std::to_string(state_slot)}));
        }
        break;
      case A::LoadState:
        if (net_live) { std::fprintf(stderr, "state: not during a network session\n"); break; }
        if (save_readonly) { std::fprintf(stderr, "state: not during a replay\n"); break; }
        if (log.writing()) { std::fprintf(stderr, "state: not while recording\n"); break; }
        flush_save();   // as the menu's load
        if (load_state_file(nds, state_path(nds, session.states_dir, state_slot), loaded_layout, got_layout)) {
          nds.io.wifi.retell_transport();   // as the menu's load
          session.refresh_analog(nds, cfg);
          apply_loaded_layout();
          audio.clear();
          pacer.reset();
          fs_debt_ms = 0;
          flush_save();
          show_slot(trf("STATE {1} LOADED", {std::to_string(state_slot)}));
          sd_note_toast();
        }
        break;
      // Without DS_FPS, restart the window or the first number averages over the whole gap.
      case A::FpsToggle:
        fps_osd = !fps_osd;
        if (fps_osd && !show_fps) { fps_mark = SDL_GetPerformanceCounter(); emu_ticks = draw_ticks = wait_ticks = 0; }
        break;
      case A::FastForwardToggle:
        if (net_live) { std::fprintf(stderr, "fast forward: not during a network session\n"); break; }
        ff_toggle = !ff_toggle; VLOG("fast forward %s\n", ff_toggle ? "on" : "off");
        break;
      default: break;
      }
    }
    if (paused) {
      // Nothing runs behind the menu, so composite only on a change.
      pump_menu();
      update_backlight(menu.open());
      if (leds_live) host_leds.set_low(nds.io.battery_low());
      update_volume();
      update_jack();
      if (menu.open() && (menu_dirty || menu.dirty())) {
        menu_dirty = false;
        menu.clear_dirty();
        // Dual-window: `display` is opened with only_screen 0, so it's the
        // top screen. Otherwise the layout's primary screen.
        const int menu_screen = dual_window ? 0 : display.current_layout().primary;
        nds.gpu.resolve_split3d();
        const u32* src[2] = {nds.gpu.framebuffer(0), nds.gpu.framebuffer(1)};
        const u32* fb[2];
        for (int i = 0; i < 2; ++i) {
          std::memcpy(menu_fb[i].data(), src[i], menu_fb[i].size() * 4);
          ds::sdl::dim_framebuffer(menu_fb[i].data(), static_cast<u32>(menu_fb[i].size()));
          fb[i] = menu_fb[i].data();
        }
        // Where panel pixels are writable, drawn there directly. Otherwise
        // a 256x192 scratch goes through the scaler like a frame.
        const bool on_canvas = display.canvas_capable();
        if (!on_canvas) menu.draw(ds_canvas(menu_fb[menu_screen].data()));
        // Without dumps: what is missing, on the screen the list is not on.
        // A dump that failed to load put every part on the stand-ins: that one is named, not "needed".
        if (no_firmware)
          ds::sdl::draw_notice(ds_canvas(menu_fb[1 - menu_screen].data()), tr("NO VALID FIRMWARE"),
                               !bios_error.empty() ? (bios_error.find("firmware") != std::string::npos ? tr("FIRMWARE IS BAD") : tr("DS BIOS IS BAD"))
                               : !nds.bios_native && nds.firmware_synthetic ? tr("BIOS AND FW NEEDED")
                               : !nds.bios_native                           ? tr("DS BIOS NEEDED")
                                                                            : tr("FIRMWARE NEEDED"),
                               tr("GAMES START WITHOUT THE DS MENU"));
        ds::sdl::Display::Target target[2] = {};
        if (dual_window) sync_dual_modes(display, display2);
        bool scaled = display.begin_frame(target);
        if (dual_window) scaled = display2.begin_frame(target) && scaled;
        if (scaled) {
          set_scale_targets(target, true, true);
          for (int i = 0; i < 2; ++i) nds.gpu.scale_image(i, menu_fb[i].data());
          display.finish_views();
          if (dual_window) display2.finish_views();
          ds::sdl::Display::CanvasView cv;
          if (on_canvas && display.canvas(cv)) {
            menu.draw(ds::sdl::Canvas{cv.px, cv.pitch, cv.w, cv.h});
            display.note_canvas_draw_all();
          }
          display.present();
          if (dual_window) display2.present();
          // No frame follows until the menu changes again, so a lazily
          // flipping tier must be pushed now, or the menu shows one press late.
          display.flush();
          if (dual_window) display2.flush();
          set_scale_targets(target, false);
        } else {
          ds::sdl::Display::CanvasView cv;
          if (on_canvas && display.canvas(cv)) {
            menu.draw(ds::sdl::Canvas{cv.px, cv.pitch, cv.w, cv.h});
            display.note_canvas_draw_all();
          }
          display.draw(fb);
          if (dual_window) display2.draw(fb);
          // GPU present pipelines a frame deep: flush now, same as above.
          display.flush();
          if (dual_window) display2.flush();
        }
      }
#if DSPERATE_CHEEVOS
      // Paused: no frame to evaluate, but idle() still works the queue (pending unlock, token refresh).
      if (cheevos_on) { cheevos.idle(); cheevos_catch_up(); cheevos_show(); cheevos_menu_follow(); }
#endif
#if DSPERATE_NET
      // A host alone really stops behind its menu, but keeps its door open: it still beacons and answers
      // a guest joining, and the guest watch above then lifts the pause. Without this a paused host is
      // invisible, and a second player's auto would host a session of its own.
      if (lan && lan->is_host()) lan->process();
#endif
      SDL_Delay(10);
      continue;
    }
    // Menu over a running game (a network session): machine still runs, so
    // the game is handed a frame with nothing pressed.
    const bool menu_over_live = menu.open();
    if (menu_over_live) { pump_menu(); menu_dirty = menu_dirty || menu.dirty(); }
    input.set_analog_patch(nds.analog_patch);
    input.update_stylus();
    ds::input::Frame in = input.frame();
    // A motion accessory feels the handheld (or the stick) as it is now. Not in
    // the input log: a replay holds the console flat.
    if (nds.slot2 && nds.slot2->kind() == ds::slot2::Kind::MotionPak) {
      float sx = 0, sy = 0;
      const bool right = cfg.str("slot2.motion_stick", "right") != "left";
      if (motion.kind() == ds::sdl::MotionSource::Kind::Stick) input.set_motion_stick(right ? "right" : "left");   // the row is live
      if (!menu_over_live && !log.reading()) input.stick_position(right, sx, sy);
      ds::slot2::Motion m;   // flat, for a replay and for a controller that has gone
      if (!log.reading() && !(motion.kind() == ds::sdl::MotionSource::Kind::Pad ? input.pad_motion(m, motion.matrix()) : (m = motion.read(sx, sy), true))) m = ds::slot2::Motion{};
      static_cast<ds::slot2::MotionPak&>(*nds.slot2).set_motion(m);
    }
    if (menu_over_live) {
      const bool lid_was = in.lid;
      in = ds::input::Frame{};
      in.lid = lid_was;   // hinge is console state, not an input
    }
    if (log.reading() && !log.read(in)) {
      if (!replay_then_play) break;   // the controls still quit; the log ends the run
      // The scene is set up: from here it is played. Still a replay's run otherwise (read-only save, frozen
      // clock, no state slots), so the next one starts the same.
      std::fprintf(stderr, "replay: ended at frame %llu; the controls take over\n", static_cast<unsigned long long>(nds.frame_count));
      log.close();
    }
    if (log.reading()) {
      ds::input::apply(nds, in);
    } else {
      bool closed;
      if (lid.poll(closed)) {
        // The guest wakes to the host's time: emulated time stood still while the host slept.
        if (!closed) nds.io.resync_rtc_clock();
        input.set_lid(closed);
        if (closed) flush_save();
      }
      host_lid_closed = closed;
      if (sleep_ctl) {
        const u64 now = SDL_GetTicks64();
        const ds::sdl::PowerPress press = power_key.poll(now);
        if (press == ds::sdl::PowerPress::Long) {
          std::fprintf(stderr, "power off: the power key\n");
          g_exit_code = kExitPowerOff;
          input.request_quit();
        } else if (press == ds::sdl::PowerPress::Short && !input.lid()) {
          VLOG("sleep: the power key\n");
          key_closed = true;
          input.set_lid(true);
          flush_save();
        }
        // The real lid (or a power-key press), not the guest's: a close is held for the guest past a
        // wake, and its still-sleeping console would send the handheld straight back to sleep.
        lid_dark = lid.switch_closed();
        if (!key_closed && !lid.switch_closed()) {
          entering_sleep = false;
        } else if (input.lid() && now >= suspend_retry_at) {
          if (!entering_sleep) { entering_sleep = true; sleep_asked_at = now; console_asleep_at = 0; sleep_buttons = in.buttons; answer_until = 0; }
          if (nds.io.sleeping && !console_asleep_at) console_asleep_at = now;
          // A press the awake console answers with a new sound starts the wait over.
          if (answer_until && nds.spu.key_ons() != answer_key_ons) {
            if (now <= answer_until) { VLOG("sleep: the game answered a press; waiting again\n"); sleep_asked_at = now; }
            answer_until = 0;
          }
          if (in.buttons != sleep_buttons) {
            if (in.buttons & ~sleep_buttons && !nds.io.sleeping && !key_closed) { answer_until = now + kAnswerMs; answer_key_ons = nds.spu.key_ons(); }
            sleep_buttons = in.buttons;
          }
          // Asleep, and the lid sound's tail drained from the audio queue; or a game that never sleeps.
          if ((console_asleep_at && now - console_asleep_at >= 200) || now - sleep_asked_at >= (key_closed ? kKeyAwakeMs : kLidAwakeMs)) {
            std::fprintf(stderr, "sleep: the console is %s; suspending\n", console_asleep_at ? "asleep" : "still awake");
            flush_save();
            audio.close_for_sleep();
            if (leds_live) host_leds.before_sleep();
            const Suspend slept = request_suspend();
            const bool woke = slept != Suspend::Failed;
            audio.open_after_sleep();
            if (leds_live) host_leds.after_sleep();
            pacer.reset();
            fs_debt_ms = 0;
            const u64 after = SDL_GetTicks64();
            power_key.ignore_until_release(after);
            entering_sleep = false;
            if (!woke) { std::fprintf(stderr, "sleep: the supervisor could not suspend\n"); suspend_retry_at = after + 10000; }
            else std::fprintf(stderr, "sleep: woke\n");
            if (slept == Suspend::BatteryLow) {   // as the power key held: the saves are written on the way out
              std::fprintf(stderr, "power off: the battery is low\n");
              g_exit_code = kExitPowerOff;
              input.request_quit();
            }
            nds.io.resync_rtc_clock();
            // A power-key sleep ends with the press that woke it; a closed lid keeps the console asleep (and goes again).
            if (key_closed) { key_closed = false; input.set_lid(lid.switch_closed() || host_lid_closed); }
          }
        }
      }
      if (battery_live && battery_wait-- == 0) {
        battery_wait = 120;
        int pct; bool chg;
        if (host_battery.read(pct, chg)) {
          if (pct != battery_pct || chg != battery_chg) VLOG("battery: %d%%%s\n", pct, chg ? ", charging" : "");
          battery_pct = pct; battery_chg = chg;
          nds.io.set_host_battery(pct, chg);   // every time: a loaded state brought its own registers
        }
      }
      update_backlight(menu_over_live);
      if (leds_live) host_leds.set_low(nds.io.battery_low());
      update_volume();
      update_jack();
      update_clock();
      in.lid = input.lid();
      if (input.fake_mic()) input.fake_mic_frame(mic);
      else {
        if (nds.io.mic_used()) open_mic();
        if (mic_alsa.active()) mic_alsa.capture(mic_raw);
        else if (audio.capturing()) mic_raw = audio.capture();
        else mic_raw.clear();
        for (s16& v : mic_raw) {
          dc += (v - dc) * 0.005;
          const double y = (v - dc) * mic_gain;
          v = static_cast<s16>(y > 32767 ? 32767 : (y < -32768 ? -32768 : y));
        }
        // Capture arrives in bursts (1024 samples every other frame from ALSA
        // on the RG DS Plus); the queue keeps a reserve so every frame gets a
        // whole frame's worth: the core spreads a short frame across the
        // frame, playing it slow.
        mic_queue.frame(mic_raw.data(), mic_raw.size(), mic);
        if (mic_gate > 0 && !mic.empty()) {
          double sq = 0;
          for (s16 v : mic) sq += double(v) * v;
          const double rms = std::sqrt(sq / mic.size());
          mic_floor = rms < mic_floor ? rms : mic_floor + (rms - mic_floor) * 0.002;   // drops at once, creeps up
          if (rms < mic_floor * mic_gate + 16 && nds.io.mic_aux_recent()) std::fill(mic.begin(), mic.end(), 0);
        }
      }
      if (static const bool mic_log = std::getenv("DS_MIC_LOG") != nullptr; mic_log) {
        static u32 mframes = 0, mtotal = 0; static int mpeak = 0; static double msq = 0;
        for (s16 v : mic) { msq += double(v) * v; if (std::abs(int(v)) > mpeak) mpeak = std::abs(int(v)); }
        mtotal += static_cast<u32>(mic.size());
        if (++mframes == 60) {
          std::fprintf(stderr, "[mic] capture: %u samples/60 frames, peak %d, rms %.0f, queue %zu (reserve %.0f), %u underruns, %u overruns, gate %s\n", mtotal, mpeak, mtotal ? std::sqrt(msq / mtotal) : 0.0,
                       mic_queue.level(), mic_queue.target(), mic_queue.underruns(), mic_alsa.xruns(), mic_gate > 0 && nds.io.mic_aux_recent() ? "on" : "off");
          mframes = mtotal = 0; mpeak = 0; msq = 0;
        }
      }
      ds::input::decimate_mic(in, mic.data(), mic.size());
      if (log.writing()) log.write(in);
      ds::input::apply(nds, in, mic.data(), mic.size());
    }

    // With per-scanline scaling the core writes straight into the
    // panel-sized texture, so the scale cost lands inside run_frame()
    // rather than present; DS_FPS's emu/draw split shifts accordingly.
    {
      const bool pressing = in.buttons || in.down || in.lid;
      const bool new_press = pressing && !boot_was_pressing;
      boot_was_pressing = pressing;
      if (boot_ff) {
        if (new_press) end_boot_ff("a press");
        else if (menu_over_live || paused || net_live) end_boot_ff("the menu or a pause");
        else if (nds.frame_count - boot_ff_from >= kBootMax) end_boot_ff("its limit");
      }
      if (!boot_ff && boot_rearm_until) {
        if (nds.frame_count > boot_rearm_until || menu_over_live || paused || net_live) { boot_rearm_until = 0; boot_rearm_armed = false; }
        else if (new_press) boot_rearm_armed = true;
      }
    }
    bool fast = ff_toggle || input.fast_forward_held();
    fast = fast || boot_ff;
    if (net_live && fast) {
      static bool said = false;
      if (!said) { said = true; std::fprintf(stderr, "fast forward: not during a network session\n"); }
      fast = false;
    }
    rt_budget.set_unpaced(fast || limiter_off, verbose());
    if (fast != was_fast) {
      was_fast = fast;
      pacer.reset();
      fs_debt_ms = 0;   // fast forward leaves the debt frozen; the real-time one it left is stale
    }
    // Policy decides for the frame after the one about to run; what the
    // core settled for this one governs the present.
    // Fast forward skips through the same blocks, by ff_skip rather than by
    // the debt: its unpresented frames are not drawn at all, and the block
    // ends in a drawn period that is presented.
    if (fs_limit > 0 || fast) {
      const int period = nds.gpu.display_phase_period();
      // Limit counts blocks, not frames: on a game whose screens take a
      // whole period to come round, frameskip=3 skips three periods per
      // drawn one, the same ratio a period-1 game gets.
      const int max_blocks = fast ? ff_skip : fs_limit;
      if (fs_limit > 0 && period > 1 && !fs_period_warned) {
        fs_period_warned = true;
        std::fprintf(stderr, "frameskip: this game drives its screens over %d frames, so it skips %d of every %d\n",
                     period, fs_limit * period, (fs_limit + 1) * period);
      }
      if (fs_left == 0) {                         // a block ended: pick the next one
        // Fixed skips its blocks whatever the clock says; adaptive skips only
        // while it is behind, and both stop at the limit and draw a period.
        const bool want = fast || !fs_adaptive || fs_debt_ms > frame_budget_ms * 0.5;
        const bool skip = max_blocks > 0 && want && fs_blocks < max_blocks;
        fs_blocks = skip ? fs_blocks + 1 : 0;
        fs_in_skip = skip;
        fs_left = period;
      }
      --fs_left;
      nds.gpu.set_frame_skip(fs_in_skip);
    } else {
      fs_in_skip = false; fs_left = 0; fs_blocks = 0;
      nds.gpu.set_frame_skip(false);
    }
    // Colour correction rides the Vulkan present when every window has one:
    // the frames stay the game's and the present thread corrects them as it
    // uploads them, off the emulation's critical path (~0.6 ms a frame in
    // GS:DD on the RG DS Plus). Anywhere else the core's output stage does.
    // DS_COLOUR_CPU=1 keeps it in the core (A/B).
    {
      static const bool colour_cpu_forced = [] { const char* e = std::getenv("DS_COLOUR_CPU"); return e && std::atoi(e) != 0; }();
      const bool on_gpu = nds.gpu.colour_lut() && !colour_cpu_forced && display.vk_present() && (!dual_window || display2.vk_present());
      nds.gpu.set_colour_on_cpu(!on_gpu);
      display.set_colour(on_gpu ? nds.gpu.colour_lut() : nullptr);
      display2.set_colour(on_gpu ? nds.gpu.colour_lut() : nullptr);
    }
    // A screenshot keeps the game's own colours: when the core corrects, it
    // waits for the next drawn frame, copied before the correction.
    if (shot_pending && !shot_raw && nds.gpu.colour_on_cpu()) { nds.gpu.request_raw_frame(); shot_raw = true; }
    // The 3D merge in the Vulkan present (core/gpu/split3d.h): the GPU
    // raster's frames reach the panel from its own image, with no readback.
    // It is how a raster above 1x (video.gpu3d_scale) reaches the panel. At
    // 1x, where the readback is nearly free, it only costs the present's GPU
    // time, so there it is off unless DS_MERGE3D=1 asks (=0: never, and a
    // finer raster shows as its 1x record), or the raster wants it at 1x
    // (Raster3D::merge_at_1x: Imagination).
    {
      static const int merge_env = [] { const char* e = std::getenv("DS_MERGE3D"); return e && *e ? std::atoi(e) != 0 : -1; }();
      // The raster follows the setting and the windows (rebuilt at its next frame; frames in between show at the old scale).
      {
        ds::gpu::Renderer3D& r3 = nds.gpu3d.renderer();
#if DSPERATE_PI4
        const ds::u32 layer = *r3.gpu_api() ? gpu3d_scale2 : 2;   // the setting: the views are laid out for it, then hold the raster to their size
        display.set_layer_scale2(layer); if (dual_window) display2.set_layer_scale2(layer);
#endif
        const ds::u32 want = gpu3d_scale2_now(gpu3d_scale2, display, display2, dual_window);
        if (want != gpu3d_scale2_asked) {
          if (*r3.gpu_api()) warm_gpu3d(r3.aa(), want, paused);
          gpu3d_scale2_asked = want;
        }
        r3.set_gpu_scale2(want);
      }
      const bool merge3d = merge_env >= 0 ? merge_env != 0 : nds.gpu3d.renderer().gpu_scale2() > 2 || nds.gpu3d.renderer().gpu_merge_at_1x();
      nds.gpu.set_split3d_present(merge3d && display.merge3d_ok() && (!dual_window || display2.merge3d_ok()));
    }
    const bool skipped = nds.gpu.will_skip_frame();
    // Games that render one screen per frame (the other via capture) show one
    // stale screen right after a skip; draw the block through and present its last frame.
    const int fs_period = fs_limit > 0 || fast ? nds.gpu.display_phase_period() : 1;
    if (skipped) { ++fs_skipped; fs_drawn_run = 0; } else ++fs_drawn_run;
    const bool fs_partial = fs_period > 1 && fs_drawn_run < fs_period;
    // Say why frameskip is doing nothing, once, rather than looking broken.
    if (!skipped && fs_in_skip && !fast && ++fs_refused == 120 && !fs_capture)
      std::fprintf(stderr, "frameskip: this game display-captures its frames, which cannot be skipped exactly;\n"
                           "           drop --no-frameskip-capture (or [emu] frameskip_capture = true) to skip them anyway\n");
    // Fast forward counts frames since the last present instead of taking a
    // modulus of the frame number, which a skip pattern could phase-lock
    // against and never land on.
    const bool ff_due = !fast || ff_skip <= 0 || ff_since >= ff_skip;
    const bool present = !hold_picture && (pause_pending || shot_pending ? !skipped
                                                          : (!skipped && !fs_partial && ff_due));
    ff_since = present ? 0 : ff_since + 1;
    // Translucent PiP inset comes up to opaque while touched, holds
    // pip_touch_hold frames, then fades back. Only when the inset IS the bottom screen.
    {
      const Disp::Layout& l = display.current_layout();
      const int rest = static_cast<int>(l.pip_alpha * 255.0 + 0.5);
      const bool inset_is_bottom = l.mode == Disp::Mode::Pip && l.primary == 0;
      if (inset_is_bottom && (in.down || input.stylus_visible())) pip_hold = pip_touch_hold;
      else if (pip_hold > 0) --pip_hold;
      const int want = pip_hold > 0 && pip_touch_hold > 0 ? 255 : rest;
      pip_alpha += std::clamp(want - pip_alpha, -PIP_FADE_STEP, PIP_FADE_STEP);
      display.set_inset_alpha(static_cast<u8>(pip_alpha));
    }
    ds::sdl::Display::Target target[2] = {};
    bool scaled = false;
    bool at_src = false;   // a GPU presenter's chunky: the core draws the cells into the windows' source frames
    if (present && !pause_pending && !shot_pending) {
      // Scanout tiers block here until a buffer is free (DS_FPS "wait").
      const Uint64 tw = SDL_GetPerformanceCounter();
      if (dual_window) sync_dual_modes(display, display2);
      scaled = display.begin_frame(target);
      if (dual_window) scaled = display2.begin_frame(target) && scaled;
      if (!scaled) {
        at_src = display.source_targets(target);
        if (dual_window) at_src = display2.source_targets(target) && at_src;
        if (!at_src) for (auto& t : target) t = {};
      }
      wait_ticks += SDL_GetPerformanceCounter() - tw;
    }
    set_scale_targets(target, scaled || at_src);
    fb_current = present && !scaled && !at_src;   // a skipped frame renders nothing

    const Uint64 t0 = SDL_GetPerformanceCounter();
#if DSPERATE_NET
    if (lan) lan->process();   // ENet and discovery, once per frame, on this thread
    // Under DS_VERBOSE, the MP waits every 600 frames of a live session: the
    // first thing to look at when a game reports a communication error.
    if (lan && lan->active() && verbose() && nds.frame_count % 600 == 0) {
      static unsigned last_n = 0, last_to = 0; static double last_ms = 0; static Uint32 last_tick = 0;
      const Uint32 now_tick = SDL_GetTicks();
      if (last_tick) {
        const Uint32 wall = now_tick - last_tick;
        VLOG("lan pacing: 600 frames in %ums (%.1f fps), %u waits, %.1f ms waiting, %u timeouts (max %.1f ms so far), radios %04x; so far %u stale frames dropped, %u regular kept in a reply round, %u unsent with no radio on\n",
             wall, wall ? 600000.0 / wall : 0.0, lan->wait_count() - last_n, lan->wait_total_ms() - last_ms,
             lan->wait_timeouts() - last_to, lan->wait_max_ms(), lan->connected_mask(), lan->stale_drops(), lan->frames_kept(), lan->frames_unsent());
        {
          const auto c = lan->take_client_turnaround(); const auto h = lan->take_host_turnaround();
          if (c.n) VLOG("lan turn-round (client): %u CMDs answered %.2f ms after they arrived, on average (max %.2f)\n", c.n, c.total_us / c.n / 1000, c.max_us / 1000);
          if (h.n) VLOG("lan turn-round (host): the first reply to %u CMDs came %.2f ms after they were sent, on average (max %.2f)\n", h.n, h.total_us / h.n / 1000, h.max_us / 1000);
        }
        if (lan->horizon_on()) VLOG("lan horizon: %u promises sent, %u syncs ran on instead of blocking (so far)\n", lan->horizons_sent(), lan->horizons_used());
      }
      last_tick = now_tick;
      last_n = lan->wait_count(); last_ms = lan->wait_total_ms(); last_to = lan->wait_timeouts();
    }
    if (slirp) slirp->process();
    // Edge-triggered: the game switching its radio on is when we look too.
    {
      const bool on_air = nds.io.wifi.tx_frames() > 0;
      if (on_air && !radio_was_on && guest_retry_armed && !scanning) begin_guest_scan();
      radio_was_on = on_air;
      if (join_pending && lan) {
        if (!lan->joining()) {
          if (static_cast<Sint32>(SDL_GetTicks() - next_join_ms) >= 0 && !lan->begin_join(lan_name, lan_join))
            next_join_ms = SDL_GetTicks() + 1000;
        } else if (const int r = lan->step_join(0); r > 0) {
          join_pending = false;
          nds.io.wifi.set_transport(lan.get());
          net_live = true;
          take_away_for_session();
          menu.set_network_session(true);
          VLOG("lan: joined %s as player %d\n", lan_join, lan->my_id());
          net_toast(tr("JOINED A SESSION"), lan_join, TOAST_INFO_FRAMES);
        } else if (r < 0) {
          next_join_ms = SDL_GetTicks() + 1000;
        }
      }
      if (scanning) {
        lan->scan_step();
        if (SDL_GetTicks() - scan_began_ms >= kScanMs) finish_guest_scan();
      }
    }
    // LAN session: spread the frame's emulation across its period in 1 ms
    // slices ending just before the pacer's deadline, so a peer's CMD is
    // answered within a slice. Only while live: a host alone has nobody to answer, and the slices (one
    // console frame long whatever emu.speed says) would hold it to 100% speed and run up frameskip's debt.
    if (lan && net_live && !fast) {
      const Uint64 frame_end = std::max(pacer.next(), SDL_GetPerformanceCounter() - static_cast<Uint64>(frame_ns * ticks_per_ns / 2)) + static_cast<Uint64>(frame_ns * ticks_per_ns);
      constexpr u64 slice = ds::ARM9_CLOCK_HZ / 1000;
      constexpr int slices = static_cast<int>(ds::CYCLES_PER_FRAME / slice) + 1;
      for (int k = 1; !nds.run_frame_slice(slice); ++k) {
        if (lan->horizon_on()) lan->send_horizon(nds.io.wifi.mp_host_us());
        const Uint64 due = frame_end - static_cast<Uint64>(frame_ns * ticks_per_ns * (slices - k) / slices);
        const Uint64 now = SDL_GetPerformanceCounter();
        // The pause sleeps on the session's socket, so a host frame ends it, and there is none while a peer
        // waits on this console's emulation (LanMp::idle_wait, Wifi::mp_peer_waiting).
        if (due > now) { const double ms = (due - now) / (ticks_per_ns * 1e6); if (ms >= 0.5 && !nds.io.wifi.mp_peer_waiting() && !lan->host_frame_queued()) lan->idle_wait(ms); }
      }
    } else
#endif
    nds.run_frame();
#if DSPERATE_CHEEVOS
    // Exactly once per emulated frame: rcheevos keeps a delta per memory
    // reference, so a second call collapses delta onto current, stopping
    // single-frame edge triggers. Also drains HTTP completions.
    if (cheevos_on) {
      cheevos_apply_state();
      cheevos.frame();
      cheevos_catch_up();
      cheevos_show();
      cheevos_menu_follow();
    }
#endif
    // Boot fast-forward: quiet once few pixels have changed between drawn frames for kBootStill frames.
    // Never wholly still: the DS menu's clock ticks and the DSi's "touch the screen" line fades in and
    // out, so a few percent may change; a logo or a fade moves far more. The frame's own words (3D not
    // merged in: only how much changed matters here).
    if (boot_ff || boot_rearm_armed) {
      if (present && (scaled || at_src)) { end_boot_ff("a picture it cannot see (scanline scaling)"); boot_rearm_until = 0; boot_rearm_armed = false; }
      else if (fb_current) {
        u32 changed = 0;
        for (int s = 0; s < 2; ++s) {
          const u32* p = nds.gpu.framebuffer(s);
          u32* q = boot_ff_prev.data() + s * 256 * 192;
          for (int i = 0; i < 256 * 192; ++i) { changed += p[i] != q[i]; q[i] = p[i]; }
        }
        static const bool log_boot = std::getenv("DS_BOOT_FAST_LOG") != nullptr;
        if (log_boot) std::fprintf(stderr, "boot fast: frame %llu, %u pixels changed\n", static_cast<unsigned long long>(nds.frame_count - boot_ff_from), changed);
        if (!boot_ff) {   // armed: the press's screen change starts the second fast-forward
          if (changed >= kBootTransitionPixels) {
            boot_rearm_until = 0; boot_rearm_armed = false;
            boot_ff = true; boot_ff_from = nds.frame_count; boot_ff_drawn = 0; boot_ff_t0 = boot_seconds();
            std::fprintf(stderr, "boot: fast again, through the press's change\n");
          }
        } else if (changed > kBootQuietPixels || !boot_ff_drawn) boot_ff_drawn = nds.frame_count;
        else if (nds.frame_count - boot_ff_drawn >= kBootStill) end_boot_ff("a quiet picture");
      }
    }
    if (hold_picture && (!skipped || menu_over_live)) {
      bool shows = menu_over_live || nds.frame_count >= kHoldMax;
      for (int sc = 0; sc < 2 && !shows; ++sc) {
        const u32* p = nds.gpu.framebuffer(sc);
        for (int i = 0; i < 256 * 192; ++i) if (p[i] & 0xFFFFFFu) { shows = true; break; }
      }
      if (shows) {
        hold_picture = false;
        std::fprintf(stderr, "restart: the last picture held for %llu frames\n", static_cast<unsigned long long>(nds.frame_count));
      }
    }
    toast_step();

    if (!gpu3d_note.empty()) {
      // video.gpu3d is on and no raster started: the picture is the CPU's, which would otherwise go unsaid.
      Toast t;
      t.header = tr("GPU 3D UNAVAILABLE");
      t.title = tr("DRAWING 3D ON THE CPU");
      t.detail = std::move(gpu3d_note);   // the raster's own words, in the menu's capitals
      for (char& c : t.detail) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
      t.frames = TOAST_FRAMES;
      toast_queue.push_back(std::move(t));
      gpu3d_note.clear();
    }
    if (!g_save_failed.empty()) {
      Toast t;
      t.header = tr("NOT SAVED");
      t.title = tr(g_save_failed.c_str());
      t.detail = tr("CHECK THE CARD: FULL OR READ-ONLY?");
      t.frames = TOAST_FRAMES * 2;
      toast_queue.push_back(std::move(t));
      g_save_failed.clear();
    }
    if (turbo_note) {
      turbo_note = false;
      Toast t;
      t.header = tr("TURBO TIMING");
      t.title = tr("NOT THE CONSOLE'S SPEED");
      t.detail = tr("GAMES MAY GLITCH OR HANG");
      t.frames = TOAST_FRAMES;
      toast_queue.push_back(std::move(t));
    }
    if (!shortcuts_note.empty()) {
      Toast t;
      t.header = tr("NAND SHORTCUTS");
      t.title = std::move(shortcuts_note);
      t.frames = TOAST_INFO_FRAMES;
      toast_queue.push_back(std::move(t));
      shortcuts_note.clear();
    }
    // DSP is not emulated: say so on screen once per start.
    // A DSi on the fast or turbo timing model: a setting (emu.timing, DS_TIMING) asked for it, or the session
    // began as a DS and the recompiler has that model built in. Most DSiWare runs on it; some system software
    // does not (the DSi Sound app hangs on a white screen), so say it once each time the console becomes a DSi.
    if (const bool off_exact = nds.dsi && std::strcmp(ds::timing_name(), "exact") != 0; off_exact != dsi_timing_warned) {
      dsi_timing_warned = off_exact;
      if (off_exact) {
        std::fprintf(stderr, "dsi: CPU timing is %s, not exact; most DSiWare runs on it, some DSi system apps hang (emu.timing = exact, or leave it unset)\n", ds::timing_name());
        Toast t;
        t.header = tr("DSI");
        t.title = tr("CPU TIMING IS NOT EXACT");   // toast lines hold about 24 characters
        t.detail = tr("SYSTEM APPS MAY HANG");
        t.frames = TOAST_FRAMES * 2;
        toast_queue.push_back(std::move(t));
      }
    }
    if (nds.dsi_dsp_started != dsp_warned) {
      dsp_warned = nds.dsi_dsp_started;
      if (dsp_warned) {
        // Only a DSP program that is not one of the SDK's three gets here: those run at high level, at no cost to speak of.
        std::fprintf(stderr, "dsi: this title runs a DSP program of its own, on the exact DSP core: far slower than real time on a handheld\n");
        Toast t;
        t.header = tr("DSI DSP");
        t.title = tr("UNKNOWN DSP PROGRAM");   // toast lines hold about 24 characters
        t.detail = tr("WILL RUN VERY SLOWLY");
        t.frames = TOAST_FRAMES * 2;
        toast_queue.push_back(std::move(t));
      }
    }

    if (nds.exit_requested && g_supervised) {
      // Back to the menu: no `next`, so the supervisor's own command (the menu loader.console names).
      std::fprintf(stderr, "dsi: the title has left (a soft reset); back to the menu\n");
      g_exit_code = kExitRelaunch;
    }
    if (nds.exit_requested) {
      if (!g_supervised) std::fprintf(stderr, "dsi: the title has left (a soft reset); quitting\n");
      flush_save();
      input.request_quit();
      nds.exit_requested = false;
    }
    if (nds.power_off && g_supervised) {
      nds.power_off = false;
      if (nds.dsi) {
        // The DSi turned itself off (its power button, the DSi Menu's power-off): so does the handheld.
        std::fprintf(stderr, "power off: by the console\n");
        g_exit_code = kExitPowerOff;
      } else {
        // A DS has no power-off of its own to offer: its firmware's programs (PictoChat, Download Play, the
        // settings) close by turning the console off. The handheld's power key is DSperate's, not the guest's,
        // so this is always a program closing: start over, through the supervisor's own command.
        std::fprintf(stderr, "power off: by the console (DS); starting over\n");
        flush_save();
        g_exit_code = kExitRelaunch;
      }
      input.request_quit();
    }
    if (nds.power_off) {
      if (boot_firmware) {
        save_fw_settings();
        std::fprintf(stderr, "power off: rebooting the firmware\n");
        apply_cheat_changes();
        autosave_now();       // the reset below discards the session
#if DSPERATE_JIT
        if (jit) ds::jit::flush_all();
#endif
        nds.reset();          // clears power_off, and re-seeds the clock
        if (nds.dsi) nds.setup_direct_boot();   // the DSi boots from its NAND again
        bl_seen = nds.io.backlight();   // a reset's registers are not the console's brightness (see launch_game)
        mp_ever = false;
#if DSPERATE_CHEEVOS
        if (cheevos_on) cheevos.reset();   // or rcheevos keeps counting the session the reset discarded
#endif
      } else {
        nds.power_off = false;
      }
    }

    const Uint64 t1 = SDL_GetPerformanceCounter();
    if (present) {
      static const bool cursor_env = std::getenv("DS_SHOW_CURSOR") != nullptr;   // debug: the crosshair where the pen rests, with no pad driving it
      const bool cursor = (input.stylus_visible() && !log.reading()) || cursor_env;
      // Crosshair is drawn in DS pixels, so it shrinks with a small view;
      // scale back up by the reduction so it stays findable.
      int cursor_size = input.stylus_size();
      {
        const Disp::Layout& cl = display.current_layout();
        double ratio = 1.0;
        if (!dual_window && cl.mode == Disp::Mode::Pip && cl.primary == 0) ratio = cl.pip;
#if DSPERATE_PI4
        else if (!dual_window && (cl.mode == Disp::Mode::DominantV || cl.mode == Disp::Mode::DominantH || cl.mode == Disp::Mode::Side) && cl.primary == 0) ratio = display.dominant_ratio();
#else
        else if (!dual_window && (cl.mode == Disp::Mode::DominantV || cl.mode == Disp::Mode::DominantH) && cl.primary == 0) ratio = display.dominant_ratio();
#endif
        if (ratio < 1.0) cursor_size *= std::clamp(static_cast<int>(1.0 / ratio + 0.5), 1, 4);
      }
      const bool slot_osd = slot_shown > 0;
      if (slot_shown > 0) --slot_shown;
      // FPS when on, FF while fast forwarding, both together ("FF 120").
      std::string fps_text;
      if (fast) fps_text = "FF";
      if (fps_osd) fps_text += (fast ? " " : "") + std::to_string(std::clamp(fps_value, 0, 999));
      const bool fps_field = !fps_text.empty();
      // Overlays follow Layout::primary to stay where the player's
      // looking. Dual window has no primary, so top screen.
      const Disp::Layout& osd_l = display.current_layout();
      const int osd_screen = dual_window ? 0 : osd_l.primary;
      if (scaled) {
        // Crosshair first, still in DS pixels. Must go down before
        // finish_views(): a PiP-inset bottom screen's target is a side
        // buffer finish_views() then copies into the canvas.
        if (cursor) draw_cursor(CursorDst{target[1].px, target[1].pitch, target[1].h, target[1].xrun}, input.stylus_x(), input.stylus_y(), cursor_size);
        display.finish_views();
        if (dual_window) display2.finish_views();
        ds::sdl::Display::CanvasView cv;
        if (display.canvas_capable() && display.canvas(cv)) {
          const ds::sdl::Canvas c{cv.px, cv.pitch, cv.w, cv.h};
          // Nothing repaints the letterbox, so each overlay must note what it covered.
          const auto note = [&](const ds::sdl::Rect& r) { display.note_canvas_draw(r.x, r.y, r.w, r.h); };
          if (slot_osd) note(draw_label(c, slot_text.c_str(), false));
          if (fps_field) note(draw_label(c, fps_text.c_str(), true));
          if (menu_over_live) { menu.draw(c); display.note_canvas_draw_all(); }
          // Toast's area must be handed back even the frame it stops drawing.
          if (toast_on()) {
            draw_toast_on(c);
            toast_last = ds::sdl::toast_rect(c, toast_now.header, toast_now.title.c_str(),
                                             toast_now.detail.empty() ? nullptr : toast_now.detail.c_str(),
                                             toast_now.points);
          }
          if (toast_last.w) {
            note(toast_last);
            if (!toast_on()) toast_last = {};
          }
        } else if (target[osd_screen].px) {
          const auto tgt_canvas = [](const ds::sdl::Display::Target& t) {
            return ds::sdl::Canvas{t.px, t.pitch, t.xrun ? static_cast<int>(t.xrun[ds::SCREEN_W]) : static_cast<int>(ds::SCREEN_W), static_cast<int>(t.h)};
          };
          const ds::sdl::Canvas c = tgt_canvas(target[osd_screen]);
          if (slot_osd) draw_label(c, slot_text.c_str(), false);
          if (fps_field) draw_label(c, fps_text.c_str(), true);
          if (menu_over_live) menu.draw(c);
          if (toast_on()) draw_toast_on(c);
        }
        display.present();
        if (dual_window) display2.present();
      } else {
        // The 3D merge: a frame the core split (set_split3d_present, below
        // the frame loop's top) goes to the present with the raster's image
        // of its 3D layer. Where this frame cannot be merged there after all
        // (something is drawn into the screen here, the layout changed, the
        // image is gone), the CPU merges it now from the record.
        // The crosshair goes on the overlay plane where the bottom screen's
        // window has one (the Vulkan present), at the panel's resolution,
        // as the labels and notices do: the screen under it stays the
        // core's own frame, and its 3D the raster's image.
        ds::sdl::Display& cursor_win = dual_window && display2.only_screen() == 1 ? display2 : display;
        ds::sdl::Display::CanvasView ccv{};
        ds::frontend::Rect crect{};
        const bool cursor_on_canvas = cursor && !at_src && cursor_win.vk_present() && cursor_win.screen_rect(1, crect) && crect.w > 0 && crect.h > 0 &&
                                      cursor_win.canvas(ccv) && crect.x >= 0 && crect.y >= 0 && crect.x + crect.w <= ccv.w && crect.y + crect.h <= ccv.h && crect.w < 65536;
        // The frame goes to the present thread from the core's own buffers (Gpu::hand_frame), once per frame.
        static const bool hand_on = !(std::getenv("DS_HAND_FRAME") && std::getenv("DS_HAND_FRAME")[0] == '0');
        static ds::u64 handed_frame = ~ds::u64{0};
        static unsigned handed_gen = 0;   // a new machine's frames count from the start again
        if (handed_gen != g_run_gen) { handed_gen = g_run_gen; handed_frame = ~ds::u64{0}; }
        const bool will_async = hand_on && !std::getenv("DS_PRESENT_SYNC") && display.async_present() && (!dual_window || display2.async_present());
        if (will_async && handed_frame != nds.frame_count) { nds.gpu.hand_frame(); handed_frame = nds.frame_count; }
        const ds::u32* const core_fb[2] = {nds.gpu.framebuffer(0), nds.gpu.framebuffer(1)};
        ds::sdl::Merge3D merge;
        {
          const bool osd_drawn = (slot_osd || fps_field || toast_on() || menu_over_live) && !display.canvas_capable();
          const bool windows_ok = !at_src && display.merge3d_ok() && (!dual_window || display2.merge3d_ok());
          static const bool check = std::getenv("DS_MERGE3D_CHECK") != nullptr;
          ds::gpu::Gpu::Split3DScreen sf[2];
          bool have[2] = {nds.gpu.split3d_screen(0, &sf[0]), nds.gpu.split3d_screen(1, &sf[1])};
          bool resolve = false;
          for (int s = 0; s < 2; ++s) {
            if (!have[s]) continue;
            ds::gpu::Layer3D layer;
            const bool drawn_over = (cursor && s == 1 && !cursor_on_canvas) || (osd_drawn && osd_screen == s);
            const bool have_layer = windows_ok && !drawn_over && nds.gpu3d.renderer().gpu_layer(sf[s].gen, &layer);
            ++(!windows_ok ? merge_stat.windows : drawn_over ? merge_stat.drawn_over : !have_layer ? (sf[s].live ? merge_stat.gone_live : merge_stat.gone_shown) : sf[s].live ? merge_stat.live : merge_stat.shown);
            if (!have_layer) {
              // A screen showing a capture is whole as it is (the 1x picture); this frame's 3D has to be merged in.
              resolve |= sf[s].live;
              continue;
            }
            ds::sdl::Merge3D::Screen& m = merge.s[s];
            m.words = sf[s].words; m.coords = sf[s].coords; m.lines = sf[s].lines; m.scrolled = sf[s].scrolled;
            m.view = layer.view; m.scale2 = layer.scale2; m.wait = layer.wait; m.gen = layer.gen; m.drawn = layer.drawn; m.live = sf[s].live;
            m.later = layer.later; m.job = layer.job; m.from = layer.from;
            if (check && layer.scale2 == 2) { merge_expect[s].resize(ds::SCREEN_W * ds::SCREEN_H); nds.gpu.merge_split3d(s, merge_expect[s].data()); m.expect = merge_expect[s].data(); }
          }
          if (resolve) nds.gpu.resolve_split3d();
          static const bool nogpu = std::getenv("DS_MERGE3D_NOGPU") != nullptr;   // debug: the split's CPU side alone (the picture lacks its 3D)
          if (nogpu) merge = ds::sdl::Merge3D{};
        }
        const u32* fb[2] = {nds.gpu.framebuffer(0), nds.gpu.framebuffer(1)};
        if (at_src)   // each screen from the window that shows it
          for (int s = 0; s < 2; ++s) fb[s] = (dual_window && display2.only_screen() == s ? display2 : display).source_frame(s);
        if (cursor_on_canvas) {
          static u16 run[ds::SCREEN_W + 1];   // blit_rect reads the view's width from the last entry
          run[ds::SCREEN_W] = static_cast<u16>(crect.w);
          draw_cursor(CursorDst{ccv.px + static_cast<size_t>(crect.y) * ccv.pitch + crect.x, ccv.pitch, static_cast<u32>(crect.h), run}, input.stylus_x(), input.stylus_y(), cursor_size);
          // What it covered: the arms and their outline, in DS pixels, as the view scales them.
          const int ext = 3 * std::max(1, cursor_size) + std::max(1, cursor_size) + 2;
          const int x0 = std::max(0, input.stylus_x() - ext), x1 = std::min<int>(ds::SCREEN_W, input.stylus_x() + ext + 1);
          const int y0 = std::max(0, input.stylus_y() - ext), y1 = std::min<int>(ds::SCREEN_H, input.stylus_y() + ext + 1);
          if (x1 > x0 && y1 > y0)
            cursor_win.note_canvas_draw(crect.x + crect.w * x0 / static_cast<int>(ds::SCREEN_W), crect.y + crect.h * y0 / static_cast<int>(ds::SCREEN_H),
                                        crect.w * x1 / static_cast<int>(ds::SCREEN_W) - crect.w * x0 / static_cast<int>(ds::SCREEN_W), crect.h * y1 / static_cast<int>(ds::SCREEN_H) - crect.h * y0 / static_cast<int>(ds::SCREEN_H));
        } else if (cursor) {
          std::memcpy(cursor_fb.data(), fb[1], cursor_fb.size() * 4);
          draw_cursor(CursorDst{cursor_fb.data(), ds::SCREEN_W, ds::SCREEN_H, nullptr}, input.stylus_x(), input.stylus_y(), cursor_size);
          fb[1] = cursor_fb.data();
        }
        // Overlay layer where there is one: labels go on the panel's own pixels.
        ds::sdl::Display::CanvasView ocv;
        const bool want_osd = slot_osd || fps_field || toast_on() || menu_over_live;
        const bool osd_on_canvas = display.canvas_capable() && want_osd && display.canvas(ocv);
        if (osd_on_canvas) {
          const ds::sdl::Canvas c{ocv.px, ocv.pitch, ocv.w, ocv.h};
          const auto note = [&](const ds::sdl::Rect& r) { display.note_canvas_draw(r.x, r.y, r.w, r.h); };
          if (slot_osd) note(draw_label(c, slot_text.c_str(), false));
          if (fps_field) note(draw_label(c, fps_text.c_str(), true));
          if (toast_on()) { draw_toast_on(c); display.note_canvas_draw_all(); }
          if (menu_over_live) { menu.draw(c); display.note_canvas_draw_all(); }
        }
        // After the cursor, so overlays on the bottom screen keep the crosshair.
        if (!osd_on_canvas && want_osd) {
          std::memcpy(osd_fb.data(), fb[osd_screen], osd_fb.size() * 4);
          const ds::sdl::Canvas od = ds_canvas(osd_fb.data());
          if (slot_osd) draw_label(od, slot_text.c_str(), false);
          if (fps_field) draw_label(od, fps_text.c_str(), true);
          if (toast_on()) draw_toast_on(od);
          if (menu_over_live) menu.draw(od);
          fb[osd_screen] = osd_fb.data();
        }
        // A GPU present goes to the present thread on the aux core
        // (present_thread.h); DS_PRESENT_SYNC=1 keeps it here.
        static const bool present_sync = std::getenv("DS_PRESENT_SYNC") != nullptr;

        if (!present_sync && display.async_present() && (!dual_window || display2.async_present())) {
          ds::sdl::Display* const ds_[2] = {&display, &display2};
          const bool held[2] = {will_async && fb[0] == core_fb[0], will_async && fb[1] == core_fb[1]};
          ds::sdl::Display::draw_async(ds_, dual_window ? 2 : 1, fb, &merge, held);
        } else {
          // Pinned (thread layout), the emulation thread presents here as a
          // normal task: the kernel work a present queues on this core (a
          // per-CPU kworker) cannot run under an RT thread that has the core
          // to itself, so it piled up until the per-CPU RT cap (950 ms/s, no
          // runtime sharing on ROCKNIX's kernel) idled the thread -- a 20-33 ms
          // stall about once a second on the heavy titles (ST, GS:DD).
          // DS_PRESENT_RT=1 keeps RT.
          static const bool present_nort = ds::thread_layout_on() && !std::getenv("DS_PRESENT_RT");
          int rt_pol = 0; sched_param rt_sp{};
          const bool drop_rt = present_nort && pthread_getschedparam(pthread_self(), &rt_pol, &rt_sp) == 0 && (rt_pol == SCHED_RR || rt_pol == SCHED_FIFO);
          if (drop_rt) { sched_param z{}; sched_setscheduler(0, SCHED_OTHER, &z); }
          display.draw(fb, &merge);
          if (dual_window) display2.draw(fb, &merge);
          if (drop_rt) sched_setscheduler(0, rt_pol, &rt_sp);
        }
      }
    }
    // Unlimited limiter outruns the speakers like fast forward: sheds audio the same way.
    audio.push(nds, fast || limiter_off);
    if (shot_pending && present && (!shot_raw || nds.gpu.raw_frame_ready())) {
      shot_pending = false;
      bool shot_ok = false;
      if (shot_raw) {
        const u32* raw[2] = {nds.gpu.raw_frame(0), nds.gpu.raw_frame(1)};
        shot_ok = screenshot(nds, session.shots_dir, display.current_layout(), raw);
        nds.gpu.release_raw_frame();
        shot_raw = false;
      } else shot_ok = screenshot(nds, session.shots_dir, display.current_layout());
      // A notice instead of the old white flash: it is drawn on the overlay
      // from the next frame, so neither this file nor the game's picture has it.
      if (shot_notice && (toast_queue.empty() || !toast_queue.back().shot)) {
        Toast t;
        t.shot = true;
        t.header = tr("SCREENSHOT");
        t.title = shot_ok ? tr("SAVED") : tr("COULD NOT BE SAVED");
        t.frames = TOAST_SHOT_FRAMES;
        toast_queue.push_back(std::move(t));
      }
      shot_notice = false;
    }
    if (pause_pending && present) {
      pause_pending = false;
      // Raising the picker and the pause menu are the same stop.
      if (launching) {
        launching = false;
        wifi_pending = false;
        // Read again each time it goes up: games copied over since, a second card put in or taken out.
        games = enumerate_library(cfg);
        menu.open_games();
      }
      else if (wifi_pending) { wifi_pending = false; menu.open_wifi(); }
      else {
        menu.set_slot(state_slot);
        refresh_slots();
#if DSPERATE_CHEEVOS
        if (cheevos_on) cheevos_menu.refresh();
#endif
        menu.set_open(true);
      }
      menu_dirty = true;
      menu_ms = SDL_GetTicks();
      // Under a network session the machine cannot stop, so the menu opens as an overlay.
      if (net_live) display.set_page(true);
      else set_paused(true);
    }
    // Loader cart's picker: launching the card drives both engines'
    // MASTER_BRIGHT to white (Gpu::screens_forced_white); mp_ever tells this
    // apart from Download Play booting its program, which also forces white.
    // Latched, since the white stays up.
    if (nds.io.wifi.mp_active()) mp_ever = true;
    if (launcher) {
      // On the DSi launcher only a fade after it hashed the loader's header
      // for its whitelist counts (NDS::dsi_loader_watch).
      const bool white = nds.gpu.screens_forced_white() && (!nds.dsi || nds.dsi_loader_launched);
      if (white && mp_ever) {
        // Download Play's child program: raising the list here would pause
        // the emulator, which the session can't survive.
        if (!launch_latched) {
          launch_latched = true;
          VLOG("launcher: forced white after a local-wireless session -- Download Play booting "
               "its program, not a card launch; the picker stays down\n");
        }
      } else if (white && !launch_latched) {
        launch_latched = true;
        launching = true;
        VLOG("launcher: the card was launched (frame %llu); raising the list\n", static_cast<unsigned long long>(frames));
      } else if (!white) {
        launch_latched = false;
      }
    }
    // Stop only once the fade is up, so the animation plays on the normal scaled path.
    if (launching) pause_pending = true;
    if (wifi_setup) {
      if (const u32 probes = nds.io.wifi.usb_connector_probes(); probes != usb_probes_seen) {
        usb_probes_seen = probes;
        const bool pressed = !usb_probe_any || frames - usb_probe_frame > kUsbProbeQuietFrames;
        usb_probe_any = true;
        usb_probe_frame = frames;
        if (pressed && !net_live && !menu.open() && !pause_pending) {
          if (!wifi_checked) { wifi_checked = true; wifi_setup = wifi_menu.available(); }
          if (wifi_setup) {
            std::fprintf(stderr, "wifi: the console is looking for a USB Connector (frame %llu); raising the Wi-Fi page\n", static_cast<unsigned long long>(frames));
            wifi_pending = true;
            pause_pending = true;
          } else {
            std::fprintf(stderr, "wifi: the supervisor has no Wi-Fi requests; the USB Connector search is left alone\n");
          }
        }
      }
    }
    const Uint64 t2 = SDL_GetPerformanceCounter();
    emu_ticks += t1 - t0;
    draw_ticks += t2 - t1;
    draw_ticks_total += t2 - t1;
    stats_frame = static_cast<long>(frames) >= stats_from;
    if (stats_frame && !shown_started) { shown_started = true; display.shown_reset(); display2.shown_reset(); }
    if (stats_frame) {
      frame_ms.push_back(static_cast<double>(t1 - t0) * ticks_to_ms);
      work_ms.push_back(static_cast<double>(t2 - t0) * ticks_to_ms);
      // DS_FRAME_SERIES=<path>: "emu work start end" per frame in run order:
      // ms, then the emu slice's CLOCK_MONOTONIC bounds in ns, so a
      // `perf record --clockid monotonic` can be cut to chosen frames.
      static FILE* series = [] { const char* p = std::getenv("DS_FRAME_SERIES"); return p ? std::fopen(p, "w") : nullptr; }();
      if (series) {
        timespec ts{};
        clock_gettime(CLOCK_MONOTONIC, &ts);
        const double tick_ns = ticks_to_ms * 1e6;
        const Uint64 tc = SDL_GetPerformanceCounter();   // taken with ts: maps the counter onto CLOCK_MONOTONIC
        const long long now = static_cast<long long>(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
        const long long emu_end = now - static_cast<long long>(static_cast<double>(tc - t1) * tick_ns);
        const long long start = emu_end - static_cast<long long>(static_cast<double>(t1 - t0) * tick_ns);
        std::fprintf(series, "%.3f %.3f %lld %lld\n", frame_ms.back(), work_ms.back(), start, emu_end);
      }
      // DS_HITCH_PNG=<ms>: write what is ON SCREEN for any frame whose work
      // exceeds that, named <index>-<ms>. Capped at DS_HITCH_MAX (default 12).
      static const double hitch_ms = [] { const char* p = std::getenv("DS_HITCH_PNG"); return p ? std::atof(p) : 0.0; }();
      static const long hitch_max = [] { const char* p = std::getenv("DS_HITCH_MAX"); return p ? std::atol(p) : 12; }();
      static long hitch_n = 0;
      if (hitch_ms > 0.0 && work_ms.back() > hitch_ms && hitch_n < hitch_max) {
        ++hitch_n;
        char nm[64];
        std::snprintf(nm, sizeof nm, "/hitch-%05zu-%.1fms.png", work_ms.size() - 1, work_ms.back());
        ::mkdir(session.shots_dir.c_str(), 0755);
        const std::string path = session.shots_dir + nm;
        if (write_png(nds, path, display.current_layout()))
          std::fprintf(stderr, "hitch: frame %zu at %.1f ms -> %s\n", work_ms.size() - 1, work_ms.back(), path.c_str());
      }
    }
    if (fs_adaptive && fs_limit > 0) {
      // Only real-time play has a budget to fall behind: unthrottled fast forward always is.
      const double work = static_cast<double>(t2 - t0) * ticks_to_ms;
      fs_debt_ms += (fast && ff_speed <= 0) ? 0.0 : work - frame_budget_ms;
      if (fs_debt_ms < 0) fs_debt_ms = 0;
      const double cap = frame_budget_ms * (fs_limit + 1);
      if (fs_debt_ms > cap) fs_debt_ms = cap;   // a long stall must not buy a run of skips
    }
    // Auto buffer size needs to know if the machine keeps up; fast forward
    // doesn't get a vote, since it's behind by design.
    if (audio.active() && !(fast && ff_speed <= 0))
      audio.auto_tick(static_cast<double>(t2 - t0) * ticks_to_ms <= frame_budget_ms);
    // DS_AUDIO_QUEUE=<path>: one line a frame -- depth, rate-control ppm,
    // target depth, dry count, SPU output rate.
    if (audio.active()) {
      static FILE* aq = [] { const char* p = std::getenv("DS_AUDIO_QUEUE"); return p ? std::fopen(p, "w") : nullptr; }();
      if (aq) std::fprintf(aq, "%.3f %.0f %.2f %llu %.1f\n", audio.queued_frames(), audio.rate_trim_ppm(), audio.target_frames(),
                           static_cast<unsigned long long>(audio.stats().dry), audio.input_rate());
    }
    ds::prof::frame_mark();   // marks the emu slice: present isn't in a stage, lands in "untimed" of work_ms

    const Uint64 t3 = SDL_GetPerformanceCounter();
    // base_scale is the limiter+emu.speed clock; fast forward floors it
    // rather than multiplying (ff_speed is a multiple of real time). 0 uncaps.
    const double scale = fast && ff_speed > 0 ? std::max(base_scale, static_cast<double>(ff_speed)) : base_scale;
    if ((fast && ff_speed <= 0) || limiter_off) pacer.reset();   // unthrottled: do not bank the time it gains
    else {
      pacer.wait(scale);
      if (stats_frame) { late_ms.push_back(pacer.last_late_ms()); const double lost = pacer.last_lost_ms(); late_lost += lost; late_slips += lost > 0; }
    }

    pace_ticks += SDL_GetPerformanceCounter() - t3;
    fps_pace_ticks += SDL_GetPerformanceCounter() - t3;

    // DS_CADENCE_LOG=<path>: one line per emulated frame -- frame index,
    // SWAP_BUFFERS count (30 Hz alternates 1,0,1,0; 60 Hz reads 1,1,1,1),
    // polygon count, whether presented (so frameskip isn't mistaken for a
    // cadence change). Wall time excluded, varies with the host.
    if (static const char* cad_path = std::getenv("DS_CADENCE_LOG"); cad_path) {
      static std::FILE* cad = [&] {
        std::FILE* f = std::fopen(cad_path, "w");
        if (f) std::fprintf(f, "# frame swaps polygons presented\n");
        else std::fprintf(stderr, "DS_CADENCE_LOG: cannot write %s\n", cad_path);
        return f;
      }();
      static u64 cad_prev = 0;
      if (cad) {
        const u64 now = nds.gpu3d.swap_count();
        std::fprintf(cad, "%llu %llu %u %d\n", static_cast<unsigned long long>(frames),
                     static_cast<unsigned long long>(now - cad_prev),
                     nds.gpu3d.render_polygon_count(), present ? 1 : 0);
        cad_prev = now;
        if (frames % 256 == 0) std::fflush(cad);
      }
    }
    ++frames;
    rt_budget.nap();
    // DS_SHOT_AT=N: a screenshot after frame N, for offscreen/replay runs.
    if (static const long shot_at = [] { const char* v = std::getenv("DS_SHOT_AT"); return v ? std::atol(v) : -1L; }(); shot_at >= 0 && frames == static_cast<u64>(shot_at)) { shot_pending = true; shot_notice = true; }
    // DS_LAUNCH_AT=<frame>:<path>: start that game at that frame, as the picker would.
    if (static const char* la = std::getenv("DS_LAUNCH_AT"); la && std::strchr(la, ':') && frames == std::strtoull(la, nullptr, 10)) launch_game(std::strchr(la, ':') + 1);
    if (nds.cart && nds.cart->sram_dirty()) {
      if (nds.cart->sram_writes() != sram_writes_seen) { sram_writes_seen = nds.cart->sram_writes(); sram_quiet_since = frames; }
      else if (frames - sram_quiet_since >= 60) flush_save();
    }
    if (const ds::slot2::GameCart* g = nds.gba_cart(); g && g->save_dirty()) {
      if (g->save_writes() != gba_writes_seen) { gba_writes_seen = g->save_writes(); gba_quiet_since = frames; }
      else if (frames - gba_quiet_since >= 60) flush_save();
    }
    if (nds.slot2 && nds.slot2->rumble_events() != rumble_seen) {
      rumble_seen = nds.slot2->rumble_events();
      input.rumble(cfg.num("slot2.rumble_strength", 100), 40);
    }
    if (nds.fw_writes != fw_saved_writes) {   // the firmware's own settings menu, or DSi System Settings
      if (nds.fw_writes != fw_writes_seen) { fw_writes_seen = nds.fw_writes; fw_quiet_since = frames; }
      else if (frames - fw_quiet_since >= 60) save_fw_settings();
    }
    if (dsi_mode && nds.dsi_nand.writes != nand_exported) {
      if (nds.dsi_nand.writes != nand_writes_seen) { nand_writes_seen = nds.dsi_nand.writes; nand_quiet_since = frames; }
      else if (frames - nand_quiet_since >= 120) flush_dsi();
    }
    if (nds.dsi_sd.writes != sd_synced) {
      if (nds.dsi_sd.writes != sd_writes_seen) { sd_writes_seen = nds.dsi_sd.writes; sd_quiet_since = frames; }
      else if (frames - sd_quiet_since >= 120) flush_sd();
    }

    if ((show_fps || fps_osd) && frames % 60 == 0) {   // DS_FPS=1 and/or the on-screen counter
      const Uint64 now = SDL_GetPerformanceCounter();
      const double secs = static_cast<double>(now - fps_mark) / SDL_GetPerformanceFrequency();
      const double to_ms = 1e3 / SDL_GetPerformanceFrequency() / 60.0;
      const double fps = secs > 0 ? 60.0 / secs : 0.0;
      fps_value = fps >= 999.0 ? 999 : static_cast<int>(fps + 0.5);
      if (show_fps) {
        const double wall_ms = static_cast<double>(now - fps_mark) * to_ms;   // per frame, same unit as the rest
        std::fprintf(stderr, "%.1f fps (%.0f%%), emu %.1f ms, present %.1f ms, wait %.1f ms, pace %.1f ms (spin %.0f us), other %.1f ms, audio queued %.1f frames (%+.0f ppm, %.1f -> %u Hz)\n",
                     fps, 100.0 * fps / (ds::ARM9_CLOCK_HZ / double(ds::CYCLES_PER_FRAME)),
                     emu_ticks * to_ms, draw_ticks * to_ms, wait_ticks * to_ms, fps_pace_ticks * to_ms, pacer.spin_us(),
                     wall_ms - (emu_ticks + draw_ticks + wait_ticks + fps_pace_ticks) * to_ms, audio.queued_frames(), audio.rate_trim_ppm(),
                     audio.input_rate(), audio.rate());
        if (fs_limit > 0) std::fprintf(stderr, "  frameskip: %llu frames skipped (%s, limit %d)\n",
                                       static_cast<unsigned long long>(fs_skipped), fs_adaptive ? "adaptive" : "fixed", fs_limit);
      }
      fps_mark = now;
      emu_ticks = draw_ticks = wait_ticks = fps_pace_ticks = 0;
    }
  }

  apply_cheat_changes();
  flush_save();
  rom_ahead.stop();
  save_rom_record();
  autosave_now();
  discard_session_cache();
  // Not after a DSiWare session: nothing a DSi title wrote belongs beside the DS firmware.
  if (!fw_override.empty() && nds.firmware_override_dirty() && !nds.dsi) {
    std::string err;
    if (!nds.save_firmware_override(fw_override, err)) std::fprintf(stderr, "firmware settings: cannot save %s: %s\n", fw_override.c_str(), err.c_str());
    else std::fprintf(stderr, "firmware settings: saved to %s\n", fw_override.c_str());
  }
  if (fs_limit > 0)
    VLOG("frameskip (%s, limit %d): %llu of %llu frames not drawn\n", fs_adaptive ? "adaptive" : "fixed", fs_limit,
         static_cast<unsigned long long>(fs_skipped), static_cast<unsigned long long>(frames));
  if (log.writing()) std::fprintf(stderr, "recorded %u frames to %s\n", log.frames(), record);
  // Printed only on request, unlike the headless frontend which always
  // does (its whole job is measuring). DS_PROFILE implies it: the stage
  // breakdown needs the frame series it annotates.
#if DSPERATE_NET
  if (lan) {
    VLOG("lan: reply/host waits %u, total %.1f ms, max %.1f ms, timeouts %u\n", lan->wait_count(), lan->wait_total_ms(), lan->wait_max_ms(), lan->wait_timeouts());
  }
#endif
  // `dry` is the one that matters: queue was empty when a frame looked at
  // it, so the device played silence, the gap a player hears. Drops with
  // no dry frames means fast-forwarding or a lost device, a different fault.
  if (const ds::sdl::Audio::Stats& as = audio.stats(); as.frames) {
    VLOG("audio: queue depth %.2f..%.2f frames over %llu, dry %llu, under 1 frame %llu, under 0.5 %llu, dropped %llu; device buffer %u samples (%.2f frames), ring overruns %llu\n",
         as.min_depth, as.max_depth, static_cast<unsigned long long>(as.frames), static_cast<unsigned long long>(as.dry),
         static_cast<unsigned long long>(as.under_one), static_cast<unsigned long long>(as.under_half),
         static_cast<unsigned long long>(as.dropped), audio.device_samples(), audio.device_buffer_frames(),
         static_cast<unsigned long long>(nds.spu.ring_overruns()));
  }
  if (pacer.rt_relief()) {
    unsigned relief_frames = 0;
    const double relief_us = pacer.relief_us(&relief_frames);
    VLOG("rt relief: %u of %llu frames gave time back, %.0f us each on those\n",
         relief_frames, static_cast<unsigned long long>(frames), relief_us);
  }
  if (std::getenv("DS_FRAME_STATS") || ds::prof::enabled) {
    // Emulation work only; excluded costs named on their own line. Under
    // DS_PROFILE the probes' own cost comes off first.
    ds::prof::deduct_probe_overhead(frame_ms, &work_ms);
    ds::frame_report(frame_ms);
    // Same statistics over emulation + present: what a missed display
    // frame actually is. Only worth reading with --no-vsync (with vsync
    // the present blocks and the tail pins to the refresh).
    ds::frame_report(work_ms, "work");
    // What the two series above cannot say: whether a frame over its budget cost anything. The pacer's deadlines
    // run on, so a long frame after a short one is still in time; and the display tier says what the panel showed.
    ds::pacing_report(late_ms, late_lost, late_slips);
    {
      const ds::sdl::Display* const ds2[2] = {&display, &display2};
      for (int i = 0; i < 2; ++i) {
        const ds::sdl::ScanoutOut::Shown s = ds2[i]->shown();
        if (!s.known) { if (i == 0) std::fprintf(stderr, "shown: this display tier does not say what reached the panel\n"); continue; }
        if (!(s.shown + s.dropped)) continue;
        // The console's 59.83 frames a second on a faster panel leave a refresh without a new frame now and then.
        const double due = s.refresh_hz > 0 ? static_cast<double>(s.shown) * std::max(0.0, s.refresh_hz * ds::kFrameBudgetMs / 1000.0 - 1.0) : 0.0;
        std::fprintf(stderr, "shown (window %d): %llu of %llu frames reached the panel, %llu never did; %llu refreshes showed a frame again (%.0f are due at %.2f Hz); %llu more frames were the picture already shown and not presented\n",
                     i, static_cast<unsigned long long>(s.shown), static_cast<unsigned long long>(s.shown + s.dropped), static_cast<unsigned long long>(s.dropped),
                     static_cast<unsigned long long>(s.repeats), due, s.refresh_hz, static_cast<unsigned long long>(s.skipped));
      }
    }
    ds::prof::frame_breakdown(frame_ms);
    if (!frame_ms.empty())
      std::fprintf(stderr, "  (emulation only; excluded: present %.1f ms, pacing %.1f ms total over %zu frames)\n",
                   static_cast<double>(draw_ticks_total) * ticks_to_ms,
                   static_cast<double>(pace_ticks) * ticks_to_ms, frame_ms.size());
    if (const auto ps = ds::sdl::PresentThread::get().stats(); ps.jobs)
      std::fprintf(stderr, "present thread: %llu frames, %.3f ms mean, %.3f ms max; the emulation thread waited on it %llu times, %.1f ms total, %llu over 0.5 ms\n",
                   static_cast<unsigned long long>(ps.jobs), static_cast<double>(ps.job_ns) / 1e6 / static_cast<double>(ps.jobs),
                   static_cast<double>(ps.job_max_ns) / 1e6, static_cast<unsigned long long>(ps.waits),
                   static_cast<double>(ps.wait_ns) / 1e6, static_cast<unsigned long long>(ps.long_waits));
    ds::handoff::report(stderr);
  }
  log.close();
  ds::prof::report();
  lid.close();
  host_backlight.close();
  host_leds.close();
  volume_keys.close();
  headphone_jack.close();
  mic_alsa.close();
  input.close();
  audio.close();
  release_video(g_restart && in_process_restart());
  return 0;
}

// RESET from a game the list started goes back via re-exec: launch_game is
// a one-way trip (a DSiWare pick swaps BIOS pair, firmware, NAND, machine).
int main(int argc, char** argv) {
#if defined(__linux__)
  // A crash's core without the guest memory's shared mappings (bit 1 of the
  // default 0x33): fastmem lays guest pages into its views as MAP_SHARED
  // mappings of one memfd, some mirrored thousands of times, and each mapping
  // went into the core again -- systemd-coredump took 92 s over one on the
  // RG DS+, the game frozen on screen meanwhile. The heap and the stacks a
  // backtrace needs stay in.
  if (FILE* f = std::fopen("/proc/self/coredump_filter", "w")) { std::fputs("0x31", f); std::fclose(f); }
#endif
  if (const char* v = std::getenv("OSPERATE"); v && !std::strcmp(v, "1") && std::getenv("OSPERATE_RUN")) g_supervised = true;
  if (const char* c = std::getenv("OSPERATE_CONTROL"); g_supervised && c && *c) {
    g_control = std::atoi(c);
    fcntl(g_control, F_SETFD, FD_CLOEXEC);   // not into a restart's process, nor the shaders' helpers
  }
  int rc = run(argc, argv);
  // An in-process restart: run() again with the new command line, SDL and the windows kept (g_kept). The strings
  // outlive the run(), which keeps pointers into its argv.
  std::vector<std::string> restart_args;
  std::vector<char*> restart_argv;
  while (rc == 0 && g_restart && in_process_restart()) {
    restart_args = g_restart_args.empty() ? std::vector<std::string>(argv, argv + argc) : g_restart_args;
    g_restart = false;
    g_restart_args.clear();
    g_exit_code = 0;
    restart_argv.clear();
    for (std::string& s : restart_args) restart_argv.push_back(s.data());
    restart_argv.push_back(nullptr);
    std::fprintf(stderr, "restart: in this process, the windows kept\n");
    g_hold_picture = true;
    rc = run(static_cast<int>(restart_args.size()), restart_argv.data());
  }
  if (g_supervised && rc == 0) {
    if (g_restart) {
      std::vector<std::string> args = g_restart_args;
      if (args.empty()) args.assign(argv, argv + argc);
      write_next_command(args);   // or none: the supervisor's own command, the menu
      return kExitRelaunch;
    }
    return g_exit_code;
  }
  if (g_restart && rc == 0) {
    std::vector<char*> args;
    for (std::string& a : g_restart_args) args.push_back(a.data());
    args.push_back(nullptr);
    execv("/proc/self/exe", g_restart_args.empty() ? argv : args.data());
    std::perror("reset: exec");
    return 1;
  }
  return rc;
}
