# The Raspberry Pi 4 build

`-DDSPERATE_PI4=ON` adds a raster path, a present and a KMS output written for
the Pi 4's GPU (Broadcom V3D) and display controller. It is off by default, and
nothing of it is compiled then.

- In C++ it is behind `#if DSPERATE_PI4`, in `lean.vert` behind `DS_V3D`, in
  CMake behind `if(DSPERATE_PI4)`. Where a block replaces existing code, that
  code stays as it was in the `#else`.
- What stands by itself is in files of its own: `tex_upscale`, `lean_hide.h`,
  `pi4_layout.h`, `gpu_present_pi4.inc`, `config_pi4.h`, the `*_v3d*` shaders
  and `tools/pi4`.

## Building

On the Pi: `cmake --preset host -DDSPERATE_PI4=ON && cmake --build --preset host`.
From an x86 PC, with a copy of the Pi's system: `tools/pi4/build.sh`.
After an edit of a shader or of `vk_layout.h`: `tools/pi4/gen_shaders.sh`.

`tools/pi4/dsperate-kms.sh` starts a game from a console or RetroPie, and
`tools/pi4/dsperate.ini` holds the settings worth turning on.

## Settings

Under `[video]`, and in the menu:

| Key | Values |
|---|---|
| `gpu3d_scale` | 1 to 4, by halves |
| `gpu3d_textures` | 1 (off), 2 or 4: the 3D textures redrawn larger, once, and kept in memory |
| `filter_2d` | `off`; `light` or `strong` smooth the 2D; `lcd_grid`, `ds_lite`, `crt_pi`, `crt_ultra` give the look of a screen |
| `layout` | `side` as well: the main screen at full height, the other small beside it |

## Switches to compare with

Environment variables; 0 turns each off.

| Variable | What it is |
|---|---|
| `DS_LEAN_V3D` | The 3D raster path for V3D |
| `DS_PRESENT_V3D` | The final picture's path for V3D |
| `DS_LEAN_HIDE` | Translucent 3D behind something solid is not sent to the GPU |
| `DS_KMS_SCALE` | The GPU draws a smaller picture and the KMS plane stretches it to the panel |
| `DS_KMS_PARTS` | Each DS screen on a KMS plane of its own, changed in one atomic commit |
