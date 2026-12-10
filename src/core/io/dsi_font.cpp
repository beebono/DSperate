// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// DSperate's own DSi system fonts, linked in whole.
#include "core/io/dsi_nand_synth.h"

#include <cstring>

#if DSPERATE_DSI_FONTS
// The directory comes from CMake (DSPERATE_DSI_FONT_DIR), absolute.
#define DSPERATE_FONT_BLOB(sym, file)          \
  "\t.balign 4\n"                              \
  "\t.globl " sym "_begin\n" sym "_begin:\n"    \
  "\t.incbin \"" DSPERATE_DSI_FONT_DIR "/" file "\"\n" \
  "\t.globl " sym "_end\n" sym "_end:\n"
__asm__(
  "\t.section .rodata.dsperate_dsi_font,\"a\",%progbits\n"
  DSPERATE_FONT_BLOB("dsperate_dsi_font", "TWLFontTable.dat")
  DSPERATE_FONT_BLOB("dsperate_dsi_font_cn", "TWLFontTable-cn.dat")
  DSPERATE_FONT_BLOB("dsperate_dsi_font_kr", "TWLFontTable-kr.dat")
  "\t.previous\n");
extern "C" const ds::u8 dsperate_dsi_font_begin[], dsperate_dsi_font_end[];
extern "C" const ds::u8 dsperate_dsi_font_cn_begin[], dsperate_dsi_font_cn_end[];
extern "C" const ds::u8 dsperate_dsi_font_kr_begin[], dsperate_dsi_font_kr_end[];

namespace ds::io {

bool have_builtin_dsi_font() { return true; }


FontBlob builtin_dsi_font_view(u8 region) {
  const u8 *b = dsperate_dsi_font_begin, *e = dsperate_dsi_font_end;
  if (region == 4) { b = dsperate_dsi_font_cn_begin; e = dsperate_dsi_font_cn_end; }
  if (region == 5) { b = dsperate_dsi_font_kr_begin; e = dsperate_dsi_font_kr_end; }
  return FontBlob{b, static_cast<size_t>(e - b)};
}

std::vector<u8> builtin_dsi_font(u8 region) {
  const FontBlob f = builtin_dsi_font_view(region);
  return std::vector<u8>(f.data, f.data + f.size);
}

bool is_builtin_font_signature(const u8 sig[0x80]) {
  // The three tables carry the same marker.
  return dsperate_dsi_font_end - dsperate_dsi_font_begin >= 0xA0 && std::memcmp(sig, dsperate_dsi_font_begin, 0x80) == 0;
}

}  // namespace ds::io
#else
// Built without them (DSPERATE_DSI_FONTS=OFF): there is no table of any region.
namespace ds::io {

bool have_builtin_dsi_font() { return false; }
FontBlob builtin_dsi_font_view(u8) { return FontBlob{nullptr, 0}; }
std::vector<u8> builtin_dsi_font(u8) { return {}; }
bool is_builtin_font_signature(const u8[0x80]) { return false; }

}  // namespace ds::io
#endif

namespace ds::io {

int font_table_region(const std::vector<u8>& table) {
  if (table.size() < 0xA0) return -1;
  if (table[0x84] == 3 && table[0x86] == 0) return 0;
  if (table[0x84] == 9 && (table[0x86] == 4 || table[0x86] == 5)) return table[0x86];
  return -1;
}

}  // namespace ds::io
