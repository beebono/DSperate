// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
#pragma once
#include "frontend/sdl/gpu_present.h"
#include "frontend/sdl/video/presenter.h"
#include "core/gpu/gpu.h"
#include "frontend/video/layout.h"
#include "frontend/video/select.h"
#include "core/types.h"
#include "display_disp.h"
#include "display_drm.h"  // complete types for the unique_ptr
#include "display_fbdev.h"
#include "display_wl.h"

#include <SDL2/SDL.h>
#include <algorithm>
#include <atomic>

#include <memory>
#include <string>
#include <vector>

namespace ds::sdl {

// One window showing some of the DS screens, drawn as a list of views
// (which screen goes in which rectangle). Textures belong to a renderer and
// can't be shared between windows, so they live here rather than in the app.
class Display {
public:
  static constexpr int SCREENS = 2;

  // Screen layout (frontend/video/layout.h), under the names callers use.
  using Mode = frontend::Mode;
  using Corner = frontend::Corner;
  using Layout = frontend::Layout;
  using IntScale = frontend::IntScale;
  static const char* int_scale_name(IntScale m) { return frontend::int_scale_name(m); }
  static bool parse_int_scale(const std::string& s, IntScale& m) { return frontend::parse_int_scale(s, m); }
  static double snap_scale(double s, IntScale m) { return frontend::snap_scale(s, m); }
  void set_integer_scale(IntScale m) { int_scale_ = m; }
  IntScale integer_scale() const { return int_scale_; }
  static const char* mode_name(Mode m) { return frontend::mode_name(m); }
  static bool parse_mode(const std::string& s, Mode& m) { return frontend::parse_mode(s, m); }
  static const char* corner_name(Corner c) { return frontend::corner_name(c); }
  static bool parse_corner(const std::string& s, Corner& c) { return frontend::parse_corner(s, c); }
  static void natural_size(const Layout& l, double scale, int& w, int& h) { frontend::natural_size(l, scale, w, h); }

  ~Display() { sync(); }
  bool open(const char* title, int scale, bool fullscreen, bool linear, bool vsync, const Layout& layout, int only_screen = -1, int display_index = 0);
  void close();
  bool is_open() const { return win_ != nullptr; }
  void wait_idle() const { sync(); }   // its presents finished (before what they read goes)

  // `merge`: the 3D merge for fb (video/presenter.h), or null; only for a
  // window merge3d_ok() said yes to before the frame was drawn.
  void draw(const u32* const fb[SCREENS], const Merge3D* merge = nullptr);
  // The frame loop's present: each GPU-presenting window of `ds` takes the
  // frame on the present thread (present_thread.h) and this returns once the
  // frame is copied out, so `fb` may change straight after. The others draw
  // here, as draw() does. Every other call on a window waits for its present
  // first, so none of them sees one half done.
  // `held`: per screen, fb[s] (and the merge's words for it) stay as they are until the draw_async after next
  // (the core's handed frame, Gpu::hand_frame): shown from where they are instead of from a copy.
  static void draw_async(Display* const ds[], int n, const u32* const fb[SCREENS], const Merge3D* merge = nullptr, const bool* held = nullptr);
  // Called once, by whichever of draw(), draw_async() or present() first puts a frame out (the start-up
  // timeline in main.cpp); then cleared.
  static inline std::atomic<void (*)()> first_shown{nullptr};
  static void note_shown() { if (auto f = first_shown.exchange(nullptr, std::memory_order_relaxed)) f(); }

  // Per-scanline scaling: the core scales each line into place as it's
  // produced, straight into the window surface or a scanout tier's buffer
  // (dropping SDL_Renderer, since the destination must be what's actually
  // presented). draw() is unavailable while this is on. Destination tiers
  // tried in order at open(): (1) a scanout tier (scanout.h) -- DmabufOut
  // under Wayland, DrmOut under KMSDRM; DS_DMABUF=0/1 disables/requires it;
  // (2) the window surface (SDL shm under a compositor; on KMSDRM this is
  // secretly a hidden GLES renderer, see display_drm.h).
  // `grid`: full grid needs >=2x (or a >=4px chunky cell) to fit a lit pixel
  // beside a seam, so small views (PiP inset, dominant secondary) go plain;
  // a dimmed grid applies from 1x instead. See grid_on().
  // `xrun_plain`: the nearest map before chunky rewrote it into pairs/cells.
  // `y_lo`/`y_hi`: rect rows inside the buffer; only cropped under integer overscale.
  // plain: this screen is scaled nearest with no picture effects (video.small_screen_fx off on the smaller view).
  struct Target { u32* px; u32 pitch; u32 h; const u16* xrun; const u8* seam_w; const u16* lin_sx; const u8* lin_wx; bool grid; const u16* xrun_plain; u32 y_lo = 0, y_hi = 0; bool plain = false; };

  bool scaling() const { return scaled_; }
  // Leave GPU present for scanline scaling (dual-window: when the other window
  // could not keep it, both must scale). False if this window was not presenting.
  bool drop_gpu_present(const char* why);
  // Fullscreen scanout: commit one blank frame and follow a resize. True once
  // the compositor's configure has arrived (or there is nothing to wait for).
  // Called before the ROM loads, so the buffers reach their final size while
  // the CMA pool is not yet full of the ROM's page cache.
  bool settle_step(const u32* const blank[SCREENS]);
  // Panel rotation on the scanline tiers (0/90/180/270, same DS_ROTATE the
  // display-engine tier reads). Drawing works in the logical (unrotated)
  // frame into a staging buffer; present() rotates that into the presented
  // buffer as one pass. Set before open() (open() also reads DS_ROTATE). No
  // effect on the SDL_Renderer fallback.
  void set_rotation(int rot) { rot_wanted_ = rot; }
  int rotation() const { return rot_; }
  // Chunky: each 2x2 block of DS pixels drawn as one cell from its top-left
  // pixel. Set before open(). cell: 0 = 2x2 pair path; N = panel pixels per
  // cell when N divides both screen dims (else pair path); -1 = auto (smallest N>=4 that does).
  void set_chunky(bool on, int cell = 0) { chunky_ = on; chunky_cell_ = cell; }
  bool chunky() const { return chunky_; }
  // Where frames go (frontend/video/select.h): `panel` is the boot plan's
  // panel-owning sink (Disp, Fbdev) or Count; `want` an explicit window sink
  // or Count for auto. open() tries them, then the window plan in order.
  // Set before open().
  using Sink = frontend::Sink;
  void set_sinks(Sink panel, Sink want) { panel_ = panel; want_ = want; }
  Sink sink() const { return sink_; }   // the one open() settled on
  // LCD grid on the display-engine tier, as its overlay layer (DispOut::set_grid). Set before open().
  void set_disp_grid(u8 alpha) { disp_grid_ = alpha; }
  bool disp() const { return disp_ != nullptr; }
  // Display-engine tier: suspend the scaler's chunky divisor while a text
  // page (pause menu, loader notice) is on the panel, since it would merge
  // glyphs the way it merges DS pixels. No-op on the other tiers.
  void set_page(bool on);
  // On the display-engine tier, chunky is applied by the scanline scaler at
  // 1:1 then rotated; grid/seams/bilinear need panel pixels and are off there.
  // The GPU presenter takes chunky the same way: the core draws
  // the cells at 1:1 into src_side_ (source_targets), presented in place of
  // the core's frame (source_frame); their grid, seams and bilinear are their own.
  bool effects_at_source() const { return (disp_ != nullptr && scaled_) || src_gpu_; }
  bool source_targets(Target out[SCREENS]);   // false: no chunky source on this window
  const u32* source_frame(int screen) const { return src_side_[screen].data(); }
  bool source_chunky() const { return src_gpu_; }
  // video.seam for the Vulkan present: 0 dark (the grid), 1 blend, 2 blend in linear light.
  void set_seam_blend(u8 mode) { seam_blend_ = mode; }
#if DSPERATE_PI4
  void set_filter_2d(u8 level) { filter_2d_ = level; }   // video.filter_2d, from the next frame on
  bool filter_2d_supported() const { return gpu_ && gpu_->filter_2d(); }
#endif
  // Chunky is left plain on a view shown smaller than the screen (PiP inset, dominant secondary).
  bool chunky_on(int screen) const { return src_chunky_[screen]; }
  void set_grid_strength(double s) { grid_strength_ = s; }
  // video.small_screen_fx: false shows the smaller of two screens (the PiP inset, a dominant layout's second
  // screen) plain, nearest with no grid, seams, bilinear or chunky. Colour correction stays on both: it is the
  // screens' colours, not an effect of the panel. No effect on the display-engine tier (one layer, one filter).
  void set_small_screen_fx(bool on);
  bool plain_screen(int screen) const {
    if (small_fx_ || disp_) return false;
    const View* me = nullptr; const View* other = nullptr;
    for (int i = 0; i < nviews_; ++i) (views_[i].screen == screen ? me : other) = &views_[i];
    return me && other && me->shown && other->shown && static_cast<long>(me->rect.w) * me->rect.h < static_cast<long>(other->rect.w) * other->rect.h;
  }   // 0..1; dimmed grid is an overlay, needs no seam-adjacent room
  // Whether the LCD grid applies to `screen`'s view: panel cells, or >=2x
  // for the full grid and >=1x for a dimmed one (see Target::grid).
  bool grid_on(int screen) const {
    if (plain_screen(screen)) return false;
    if (cells_[screen].x.cells) return true;
    const int need = grid_strength_ >= 1.0 ? 2 : 1;
    for (int i = 0; i < nviews_; ++i) if (views_[i].screen == screen) return views_[i].rect.w >= need * static_cast<int>(SCREEN_W);
    return true;
  }
  // GPU present stage (gpu_present.h): on a dma-buf scanout tier, a compute
  // dispatch lays 256x192 frames into the tier's buffer via Vulkan, replacing
  // the scanline scaler where the import works. Set before open().
  void set_gpu_present(bool on) { gpu_wanted_ = on; }
  bool gpu_present() const { return gpu_ != nullptr; }
  // A present the present thread can take: a GPU presenter, or the renderer
  // with its GL context handed to that thread (open_renderer).
  bool async_present() const { return gpu_ != nullptr || ren_threaded_; }
  bool vk_present() const { return gpu_ && gpu_->kind() == FramePresenter::Kind::Vulkan; }
  // The Vulkan present can put the 3D layer into any screen this window
  // shows (Merge3D): its views sample nearest and nothing corrects colours
  // or draws cells before the merge.
  bool merge3d_ok() const;
  // What keeps the window from merging it, for the menu's GPU 3D SCALE row.
  enum class MergeBlock : u8 { None, NoVulkanPresent, ChunkySource };
  MergeBlock merge3d_block() const;
  // Where `screen` shows in this window, in the canvas's coordinates; false if it does not.
  bool screen_rect(int screen, frontend::Rect& out) const {
    for (int i = 0; i < nviews_; ++i) if (views_[i].shown && views_[i].screen == screen) { out = views_[i].rect; return true; }
    return false;
  }
  // The largest scale a shown view reaches in half units, rounded up (a 640x480 view: 5, 2.5x): no finer 3D image shows more on this window.
  int max_view_scale2() const {
    int m = 2;
    for (int i = 0; i < nviews_; ++i) if (views_[i].shown) m = std::max({m, (2 * views_[i].rect.w + static_cast<int>(SCREEN_W) - 1) / static_cast<int>(SCREEN_W), (2 * views_[i].rect.h + static_cast<int>(SCREEN_H) - 1) / static_cast<int>(SCREEN_H)});
    return m;
  }
  // Colour correction for the Vulkan present to apply as it uploads the
  // frames (Gpu::colour_lut), or null; ignored by every other route, where
  // the core corrects.
  void set_colour(std::shared_ptr<const gpu::kern::ColourLut> lut) { colour_ = std::move(lut); }
  const void* cell_map(int screen) const { return cells_[screen].x.cells ? &cells_[screen] : nullptr; }
  // Locks the panel-sized texture and fills in one target per screen. False
  // if the lock failed, in which case the caller must fall back to draw().
  bool begin_frame(Target out[SCREENS]);
  void end_frame();   // unlock and present
  void on_resize() { sync(); layout(); build_scale(); margins_dirty_ = true; }
  // Dual-window: which DS screen this window shows. The window stays on its
  // panel (and keeps that panel's hinge-side alignment); only the screen moves.
  void set_only_screen(int screen) { if (only_screen_ < 0 || screen == only_screen_) return; only_screen_ = screen; on_resize(); }
  int  only_screen() const { return only_screen_; }
  void toggle_fullscreen();
  bool fullscreen() const { return fullscreen_; }
  // Resizes a windowed window to the new mode's natural size at the current
  // scale. Ignored on a single-screen (dual-window) display.
  void set_layout(const Layout& l);
  const Layout& current_layout() const { return layout_; }
  double dominant_ratio() const;   // secondary/primary size as placed; 1 outside the dominant layouts
  // Inset opacity for the coming frame, 0..255 (frontend ramps it between
  // Layout::pip_alpha and opaque while the bottom screen is touched).
  void set_inset_alpha(u8 a) { inset_alpha_ = a; }
  u8   inset_alpha() const { return inset_alpha_; }
  // dst[i] = dst[i] + (src[i] - dst[i]) * alpha / 255 per channel, alpha
  // forced opaque. Shared with the screenshot writer.
  static void blend_row(u32* dst, const u32* src, size_t n, u32 alpha);
  bool across() const { return layout_.mode == Mode::Horizontal || layout_.mode == Mode::DominantH; }

  // Window point -> pixel in `screen`. False if the point is not on a screen.
  bool map_point(int wx, int wy, int& screen, int& sx, int& sy) const;

  // Renderer output size, what map_point's coordinates are in. NOT uniformly
  // panel resolution: on the display-engine tier it's the DS-space canvas;
  // under scanline-tier rotation it's the presented (panel) size. For
  // drawing, ask canvas() instead.
  void output_size(int& w, int& h) const;
#if DSPERATE_PI4
  // A window point as map_point() takes it, where the scanout is of another size than the window (scale_canvas).
  void from_window(int& x, int& y) const;
  // The 3D layer's scale the views should hold whole, in half units (scale_canvas).
  void set_layer_scale2(u32 s) { layer_scale2_ = s; }
#endif

  // The whole output buffer for the frontend's own drawing (pause menu,
  // overlays), in panel pixels. Valid between begin_frame() and present();
  // draw after finish_views() so an inset doesn't land on top. On the
  // display-engine tier it's instead the overlay layer's own transparent
  // surface, valid whether or not that tier is scaling.
  struct CanvasView { u32* px; u32 pitch; int w, h; };
#if DSPERATE_PI4
  // For the frontend's own pages and labels. DS_UI_UPRIGHT=1: the rotation turns the game alone (one that is held
  // sideways, on a television), so on the GPU present these are drawn unturned, on a canvas of the panel's own shape,
  // and note_canvas_draw() puts what was drawn on the overlay. Otherwise panel_canvas() as it is.
  bool canvas(CanvasView& out);
  bool panel_canvas(CanvasView& out) const;
#else
  bool canvas(CanvasView& out) const;
#endif
  // True on the scanline tiers and on the display-engine tier with its
  // overlay layer; false on SDL_Renderer, which has no buffer of its own.
  bool canvas_capable() const;

  // end_frame() in two halves: finish_views() copies insets into place,
  // present() puts it on screen. finish_views() is idempotent.
  void finish_views();
  void present();
  // After a present with no frame following (the pause menu): make sure the
  // scanout tier has put it on its way. See ScanoutOut::flush.
  void flush() { sync(); if (gpu_) gpu_->flush(); else if (out_) out_->flush(); }

  // Where the frontend drew on the canvas this frame, so a scanout tier's
  // other buffers get it cleaned up too before reuse (an overlay isn't
  // repainted by the emulator, so it would otherwise persist as fragments).
  // Rects accumulate into one for the frame; passing nothing is harmless.
  void note_canvas_draw(int x, int y, int w, int h);
#if DSPERATE_PI4
  void note_canvas_draw_all() { if (ui_turned_) note_canvas_draw(0, 0, frame_h_, frame_w_); else note_canvas_draw(0, 0, frame_w_, frame_h_); }
  void note_panel_draw(int x, int y, int w, int h);   // the same, of panel_canvas()
#else
  void note_canvas_draw_all() { note_canvas_draw(0, 0, frame_w_, frame_h_); }
#endif
  SDL_Window* window() const { return win_; }
  u32 window_id() const { return win_ ? SDL_GetWindowID(win_) : 0; }

  // `direct`: the core scales straight into the window at `rect`. Otherwise
  // into side_[screen] (an inset or hidden screen needs its own target),
  // which end_frame() copies into place if `shown`.
  using View = frontend::View;
  static void place(const Layout& l, int w, int h, View out[SCREENS], IntScale snap = IntScale::Off) { frontend::place(l, w, h, out, snap); }

private:
  // One per sink; true when the window is ready to present through it.
  bool open_disp(bool linear, bool vsync, int rot);
  bool open_fbdev(bool vsync, int rot);
  bool open_kms(int rot);
  bool open_dmabuf(int rot);
  bool open_surface(int rot);
  bool open_surface_scaling(int rot);   // Dmabuf and Surface's shared setup
  bool open_renderer(bool linear, bool vsync, int rot);
  void layout();         // layout_views(), then the GPU presenters' chunky source (refresh_source)
  void layout_views();
  void refresh_source();
  void build_source_scale();   // display-engine tier w/ chunky: 1:1 run tables and source-side cell maps
  void build_scale();          // pick up the window surface and rebuild the x-map
  bool out_size(int& w, int& h) const;   // renderer output, or the surface in scaled mode (logical under rotation)
  bool rotated() const { return rot_ == 90 || rot_ == 270; }   // logical and presented sizes differ
  // The window's size as it is presented. SDL's own, but under an SDL that reports the panel turned (turned_)
  // the window is the logical side and the scanout buffer the panel's.
  void presented_size(int& w, int& h) const;
#if DSPERATE_PI4
  // The Vulkan present on a sink that scales as it scans out: the size to draw a w x h panel at, so that the largest
  // view is the DS's screen a whole number of times the 3D layer's scale. The enlargement from there on costs the GPU
  // nothing, and it is most of what a frame costs a Raspberry Pi 4 at 1080p.
  void scale_canvas(int& w, int& h) const;
#endif
  // Points the frame at the logical staging buffer under rotation, clearing
  // what the last frame left; the presented buffer is kept for present().
  void take_frame(u32* px, u32 stride, int w, int h, int idx, Target out[SCREENS]);
  void rotate_out(u32* dst, u32 dst_pitch) const;
  void clear_margins(u32* px, u32 pitch, int w, int h) const;
  void targets(u32* px, u32 stride, int w, int h, Target out[SCREENS]);
  void blit_insets();

  SDL_Window*   win_ = nullptr;
  SDL_Renderer* ren_ = nullptr;
  bool ren_threaded_ = false;           // every renderer call runs on the present thread
  bool ren_fallback_ = false;           // the renderer stands in for a scanout sink that would not open
  void draw_renderer(const u32* const fb[SCREENS]);
  SDL_Texture*  tex_[SCREENS] = {nullptr, nullptr};
  View          views_[SCREENS] = {};
  bool          small_fx_ = true;      // video.small_screen_fx
  int           nviews_ = SCREENS;
  int           only_screen_ = -1;
  bool          upper_panel_ = false;   // dual-window: this window is the upper panel
  IntScale      int_scale_ = IntScale::Off;
  int           display_index_ = 0;
  bool          fullscreen_ = false;
  bool          linear_ = false;      // as opened: the GPU presenters filter by it
  u8            seam_blend_ = 0;      // set_seam_blend
#if DSPERATE_PI4
  u8            filter_2d_ = 0;
#endif
  bool          src_gpu_ = false;     // a GPU presenter shows chunky cells the core draws into src_side_
  int           open_w_ = 0, open_h_ = 0;   // window size when the scanout sink opened (settle_step)
  Layout        layout_;
  u8            inset_alpha_ = 255;

  bool              scaled_ = false;
  int               rot_wanted_ = 0;      // set_rotation(); DS_ROTATE otherwise
  int               rot_ = 0;             // in effect on the scanline tiers
  bool              turned_ = false;      // KMS under an SDL that reports the panel turned: rot_ is SDL's turn plus the one asked for
#if DSPERATE_PI4
  u32               layer_scale2_ = 2;
#endif
  int               ptr_rot_ = 0;         // under turned_, the turn asked for: the one between SDL's pointer frame and ours
  int               phys_w_ = 0, phys_h_ = 0;   // the presented buffer's size (scaled_w_/h_ are logical)
  std::vector<u32>  stage_;               // the logical frame under rotation
#if DSPERATE_PI4
  bool              ui_turned_ = false;   // canvas() gave the upright canvas below, for the overlay in ui_view_
  CanvasView        ui_view_{};
  std::vector<u32>  ui_stage_;            // clear between frames
#endif
  u32*              phys_px_ = nullptr;   // the presented buffer this frame, under rotation
  u32               phys_pitch_ = 0;
  Sink              panel_ = Sink::Count, want_ = Sink::Count;
  Sink              sink_ = Sink::Count;
  u8                disp_grid_ = 0;
  std::unique_ptr<DispOut> disp_;       // display-engine tier; null otherwise
  bool              chunky_ = false;
  double            grid_strength_ = 0.0;
  std::shared_ptr<const gpu::kern::ColourLut> colour_;   // set_colour
  int               chunky_cell_ = 0;
  int               disp_divisor_ = 1;   // the divisor build_source_scale chose, restored after a page
  bool              page_ = false;
  std::unique_ptr<ScanoutOut> out_;     // tier 1; null on the surface tier
public:
  // What reached the panel, as the scanout tier is told (ScanoutOut::shown).
  ScanoutOut::Shown shown() const { return out_ ? out_->panel_shown() : ScanoutOut::Shown{}; }
  void shown_reset() { if (out_) out_->panel_shown_reset(); }
private:
  bool              gpu_wanted_ = false;
  std::unique_ptr<FramePresenter> gpu_; // a GPU presenter (on top of out_ for the import one); null: software
  bool try_gpu_present();               // after out_ opened: import its buffers, switch draw() over
  // One frame for gpu_, taken on this thread (the window's size, the views,
  // the overlay's rect) so it can be presented on another.
  struct GpuFrame { FramePresenter* p = nullptr; FramePresenter::View v[SCREENS]; int n = 0; FramePresenter::Params params; };
#if DSPERATE_PI4
  bool fit_gpu();
#endif
  bool prepare_gpu(GpuFrame& f);        // false: nothing to present (the presenter was lost)
#if DSPERATE_PI4
  void split_views(GpuFrame& f) const;  // each screen at its own size, placed by the display controller
#endif
  void draw_gpu(const u32* const fb[SCREENS], const Merge3D* merge);
  mutable u64       job_ = 0;             // present thread ticket of this window's last frame; 0 once waited for
  void sync() const;                    // wait for it
  SDL_Surface*      surf_ = nullptr;    // window surface; owned by SDL
  bool              margins_dirty_ = true;
  u32               out_clean_ = 0;       // scanout buffers (by index) whose letterbox is cleared
  // What the frontend drew on the canvas: this frame, and the last time each
  // buffer was used. More buffers than any tier keeps (drm 3, dmabuf 4).
  static constexpr int kMaxBufs = 8;
  mutable bool      canvas_taken_ = false;   // canvas() was handed out this frame (the overlay tier)
  SDL_Rect          canvas_drawn_{0, 0, 0, 0};
  SDL_Rect          canvas_prev_[kMaxBufs] = {};
  void clear_rect(u32* px, u32 pitch, int w, int h, const SDL_Rect& r) const;
  bool              out_frame_ = false;   // current begin_frame targeted the scanout tier
  int               scaled_w_ = 0, scaled_h_ = 0;
  std::vector<u16>  xrun_[SCREENS];   // per screen, 257 entries; see kern::scale_row
  std::vector<u16>  xrun_plain_[SCREENS];   // the same before chunky's pair/cell rewrite
  std::vector<u8>   seam_w_[SCREENS]; // per screen, 256 entries: box-filter weight of pixel s+1 in run s's last pixel
  std::vector<u16>  lin_sx_[SCREENS]; // per screen, rect.w entries: bilinear source column per destination column
  std::vector<u8>   lin_wx_[SCREENS]; // per screen, rect.w entries: weight of column lin_sx+1, 0..255
  ds::gpu::Gpu::CellMap cells_[SCREENS];   // chunky cell tables; x.cells == 0 when the pair path is in use
  std::vector<u32>  side_[SCREENS];   // scaled pixels of a non-direct view
  std::vector<u32>  src_side_[SCREENS];  // display-engine tier: the 1:1 scaler output per screen (effects_at_source)
  bool              src_chunky_[SCREENS] = {true, true};   // chunky applies to this screen's view there
  u32*              frame_px_ = nullptr;   // the buffer begin_frame handed out, for end_frame's insets
  int               frame_w_ = 0, frame_h_ = 0;   // ... and its size, for clipping an inset at the edge
  u32               frame_pitch_ = 0;
  bool              insets_done_ = false;   // finish_views() ran for this frame
};

} // namespace ds::sdl
