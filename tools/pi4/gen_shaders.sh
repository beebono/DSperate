#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Rebuilds the SPIR-V of DSPERATE_PI4 (lean_v3d_*.spv, present_v3d_*.spv) after an edit of its sources or of what they
# share with the original (lean.vert, vk_layout.h, ds_shade.glsl). As tools/gen_lean_shaders.sh does for the original's.
#   tools/pi4/gen_shaders.sh [DIR]     into DIR instead, to compare
set -e
top=$(cd "$(dirname "$0")/../.." && pwd); lean=$top/src/core/gpu/vk/shaders; pres=$top/src/frontend/sdl/shaders
GV=${GLSLANG:-glslangValidator}; [ -z "${1:-}" ] || mkdir -p "$1"
b() { d=$1; n=$2; f=$3; o=${out:-$d}; shift 3; "$GV" -V --target-env vulkan1.1 -I"$lean/.." "$@" -o "$o/$n.spv" "$d/$f" >/dev/null || { echo "gen_shaders: $n FAILED" >&2; exit 1; }; }
out=${1:-}
b "$lean" lean_v3d_vert lean.vert -DDS_V3D=1
b "$lean" lean_v3d_frag lean_v3d.frag
b "$lean" lean_v3d_frag_early lean_v3d.frag -DDS_EARLY=1
b "$lean" lean_v3d_frag_opq lean_v3d.frag -DDS_ALPHA_SEL=1
b "$lean" lean_v3d_frag_trans lean_v3d.frag -DDS_ALPHA_SEL=2
b "$lean" lean_v3d_final_frag lean_v3d_final.frag
b "$pres" present_v3d_vert present_v3d.vert
b "$pres" present_v3d_frag present_v3d.frag
echo "gen_shaders: done -- commit the .spv files beside their sources"
