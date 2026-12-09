#!/bin/sh
# Rebuild the Vulkan 3D raster's SPIR-V (src/core/gpu/vk/shaders/*.spv) after editing a shader there or a file
# they include (vk_layout.h, ds_shade.glsl, ds_crack.glsl). The blobs are tracked and linked in: commit them
# beside their sources. GLSLANG=path/to/glslangValidator, else the workspace's ../toolchains/glslang, else PATH.
# gen_lean_shaders.sh DIR writes them to DIR instead (to compare, or for DS_VK_SPV_DIR).
set -e
DIR="$(cd "$(dirname "$0")/.." && pwd)"; src="$DIR/src/core/gpu/vk/shaders"; out="${1:-$src}"
GV="${GLSLANG:-$DIR/../toolchains/glslang/bin/glslangValidator}"; [ -x "$GV" ] || GV=glslangValidator
mkdir -p "$out"
b() { n=$1; f=$2; shift 2; "$GV" -V --target-env vulkan1.1 -I"$src/.." "$@" -o "$out/$n.spv" "$src/$f" >/dev/null || { echo "gen_lean_shaders: $n FAILED" >&2; exit 1; }; }
b lean_vert lean.vert
b lean_frag lean.frag
b lean_frag_early lean.frag -DDS_EARLY=1
b lean_frag_opq lean.frag -DDS_ALPHA_SEL=1
b lean_frag_trans lean.frag -DDS_ALPHA_SEL=2
b lean_frag_fetch lean.frag -DDS_FETCH=1 -DDS_ALPHA_SEL=2
b lean_frag_fetch_ds lean.frag -DDS_FETCH=2 -DDS_ALPHA_SEL=2
b lean_frag_fetch_ds_nd lean.frag -DDS_FETCH=2 -DDS_ALPHA_SEL=2 -DDS_NODISCARD=1
b lean_resolve_frag lean_resolve.frag -DDS_SAMPLES=4
b lean_resolve_1x_frag lean_resolve.frag -DDS_SAMPLES=1
for s in blk crack down fog mark msdec null; do b lean_${s}_frag lean_$s.frag; done
b lean_mark_tile_vert lean_mark_tile.vert
b tri_fs_vert tri_fs.vert
echo "gen_lean_shaders: done -- commit the .spv files beside their sources"
