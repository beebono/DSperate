// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// Register values a block's own instructions make known: immediates, pc-relative
// literals, and what simple arithmetic makes of them. Host-independent; a step per
// guest instruction, in block order. Today it feeds DS_JIT_CENSUS (how many
// executed memory accesses have an address known at translation).
#pragma once
#include "core/cpu/arm_decode.h"
#include "core/types.h"

namespace ds::jit {

struct ConstState {
  u32 val[16] = {};
  u16 known = 0;
  bool has(u32 r) const { return (known >> r) & 1; }
  void set(u32 r, u32 v) { val[r] = v; known = static_cast<u16>(known | (1u << r)); }
  void kill(u32 mask) { known = static_cast<u16>(known & ~mask); }
};

struct ConstMem {
  bool mem = false;      // the instruction accesses memory
  bool known = false;    // ... at an address known at translation (`addr`; a block transfer's base)
  bool multi = false;    // LDM/STM/PUSH/POP
  bool load = false;
  bool literal = false;  // pc-relative
  u32  addr = 0;
};

// `writes`: the registers the instruction writes (the backend's reg-use decode). `read32(addr, out)`: the word
// at a literal's address, false if it cannot be read now.
template <class R> ConstMem const_step_arm(ConstState& s, u32 instr, u32 pc, u16 writes, R&& read32) {
  using arm::AOp;
  ConstMem m;
  const bool al = (instr >> 28) == 0xE;
  const u32 rn = (instr >> 16) & 0xF, rd = (instr >> 12) & 0xF, rm = instr & 0xF;
  auto get = [&](u32 r, u32& v) { if (r == 15) { v = pc + 8; return true; } if (!s.has(r)) return false; v = s.val[r]; return true; };
  bool set = false, set2 = false; u32 sr = 0, sv = 0, sr2 = 0, sv2 = 0;
  auto dp = [&](u32 b) {
    const u32 op = (instr >> 21) & 0xF;
    u32 a = 0; const bool ka = get(rn, a);
    u32 r = 0; bool ok = true;
    switch (op) {
    case 0x0: ok = ka; r = a & b; break;
    case 0x1: ok = ka; r = a ^ b; break;
    case 0x2: ok = ka; r = a - b; break;
    case 0x3: ok = ka; r = b - a; break;
    case 0x4: ok = ka; r = a + b; break;
    case 0xC: ok = ka; r = a | b; break;
    case 0xE: ok = ka; r = a & ~b; break;
    case 0xD: r = b; break;
    case 0xF: r = ~b; break;
    default: ok = false; break;
    }
    if (ok && rd != 15) { set = true; sr = rd; sv = r; }
  };
  auto single = [&](bool known_off, u32 off, bool load, bool word) {
    const bool p = instr & (1u << 24), u = instr & (1u << 23), w = instr & (1u << 21);
    u32 base = 0; const bool kb = get(rn, base);
    m.mem = true; m.load = load;
    if (kb && (known_off || !p)) {
      const u32 moved = u ? base + off : base - off;
      m.known = true; m.addr = p ? moved : base; m.literal = rn == 15;
    }
    if ((!p || w) && rn != 15 && kb && known_off) { set2 = true; sr2 = rn; sv2 = u ? base + off : base - off; }
    if (load && word && rn == 15 && m.known && rd != 15) { u32 v; if (read32(m.addr & ~3u, v)) { set = true; sr = rd; sv = v; } }
    if (load && rd == rn) set2 = false;   // the loaded value wins
  };
  switch (arm::decode_arm(instr)) {
  case AOp::DpImm: { const u32 rot = ((instr >> 8) & 0xF) * 2, i8 = instr & 0xFF; dp(rot ? (i8 >> rot) | (i8 << (32 - rot)) : i8); break; }
  case AOp::DpImmShift: {
    u32 b = 0;
    if (((instr >> 5) & 3) == 0 && get(rm, b)) dp(b << ((instr >> 7) & 0x1F));
    break;
  }
  case AOp::LdrStrImm: single(true, instr & 0xFFF, instr & (1u << 20), !(instr & (1u << 22))); break;
  case AOp::LdrStrReg: {
    u32 b = 0; const bool k = ((instr >> 5) & 3) == 0 && get(rm, b);
    single(k, k ? b << ((instr >> 7) & 0x1F) : 0, instr & (1u << 20), false);
    break;
  }
  case AOp::LdrStrHImm: single(true, ((instr >> 4) & 0xF0) | (instr & 0xF), instr & (1u << 20), false); break;
  case AOp::LdrStrHReg: { u32 b = 0; const bool k = get(rm, b); single(k, b, instr & (1u << 20), false); break; }
  case AOp::Ldm: case AOp::Stm: { u32 b = 0; m.mem = m.multi = true; m.load = instr & (1u << 20); if (get(rn, b)) { m.known = true; m.addr = b; } break; }
  case AOp::Swp: case AOp::Swpb: { u32 b = 0; m.mem = true; m.load = true; if (get(rn, b)) { m.known = true; m.addr = b; } break; }
  default: break;
  }
  s.kill(writes);
  if (al) { if (set2) s.set(sr2, sv2); if (set) s.set(sr, sv); }
  return m;
}

template <class R> ConstMem const_step_thumb(ConstState& s, u16 i, u32 pc, u16 writes, R&& read32) {
  using arm::TOp;
  ConstMem m;
  bool set = false; u32 sr = 0, sv = 0;
  auto put = [&](u32 r, u32 v) { if (r != 15) { set = true; sr = r; sv = v; } };
  auto get = [&](u32 r, u32& v) { if (r == 15) { v = pc + 4; return true; } if (!s.has(r)) return false; v = s.val[r]; return true; };
  auto access = [&](u32 rb, bool koff, u32 off, bool load) { u32 b = 0; m.mem = true; m.load = load; if (koff && get(rb, b)) { m.known = true; m.addr = b + off; } };
  const u32 rd = i & 7, rs = (i >> 3) & 7;
  switch (arm::decode_thumb(i)) {
  case TOp::ShiftImm: {
    u32 v = 0; const u32 op = (i >> 11) & 3, n = (i >> 6) & 31;
    if (get(rs, v)) put(rd, op == 0 ? v << n : op == 1 ? (n ? v >> n : 0) : static_cast<u32>(static_cast<s32>(v) >> (n ? n : 31)));
    break;
  }
  case TOp::AddSubReg: { u32 a = 0, b = 0; if (get(rs, a) && get((i >> 6) & 7, b)) put(rd, (i & (1u << 9)) ? a - b : a + b); break; }
  case TOp::AddSubImm3: { u32 a = 0; const u32 b = (i >> 6) & 7; if (get(rs, a)) put(rd, (i & (1u << 9)) ? a - b : a + b); break; }
  case TOp::MovCmpAddSubImm8: {
    const u32 op = (i >> 11) & 3, r = (i >> 8) & 7, imm = i & 0xFF; u32 a = 0;
    if (op == 0) put(r, imm);
    else if (op >= 2 && get(r, a)) put(r, op == 2 ? a + imm : a - imm);
    break;
  }
  case TOp::Alu: {
    const u32 op = (i >> 6) & 0xF; u32 a = 0, b = 0;
    const bool ka = get(rd, a), kb = get(rs, b);
    if (op == 0x0 && ka && kb) put(rd, a & b);
    else if (op == 0x1 && ka && kb) put(rd, a ^ b);
    else if (op == 0xC && ka && kb) put(rd, a | b);
    else if (op == 0xE && ka && kb) put(rd, a & ~b);
    else if (op == 0xD && ka && kb) put(rd, a * b);
    else if (op == 0xF && kb) put(rd, ~b);
    else if (op == 0x9 && kb) put(rd, 0u - b);
    break;
  }
  case TOp::HiRegOp: {
    const u32 op = (i >> 8) & 3, hd = (i & 7) | ((i >> 4) & 8), hs = (i >> 3) & 0xF; u32 a = 0, b = 0;
    if (op == 2 && get(hs, b)) put(hd, b);
    else if (op == 0 && get(hd, a) && get(hs, b)) put(hd, a + b);
    break;
  }
  case TOp::LdrPcRel: {
    const u32 addr = ((pc + 4) & ~3u) + ((i & 0xFFu) << 2); u32 v;
    m.mem = m.known = m.load = m.literal = true; m.addr = addr;
    if (read32(addr, v)) put((i >> 8) & 7, v);
    break;
  }
  case TOp::LdrStrReg: { u32 o = 0; const bool k = get((i >> 6) & 7, o); access(rs, k, o, ((i >> 9) & 7) >= 3); break; }
  case TOp::LdrStrImm5: access(rs, true, (i & (1u << 12)) ? (i >> 6) & 31 : ((i >> 6) & 31) << 2, i & (1u << 11)); break;
  case TOp::LdrStrHImm5: access(rs, true, ((i >> 6) & 31) << 1, i & (1u << 11)); break;
  case TOp::LdrStrSpRel: access(13, true, (i & 0xFFu) << 2, i & (1u << 11)); break;
  case TOp::AddPcSp: { u32 b = 0; if (!(i & (1u << 11))) put((i >> 8) & 7, ((pc + 4) & ~3u) + ((i & 0xFFu) << 2)); else if (get(13, b)) put((i >> 8) & 7, b + ((i & 0xFFu) << 2)); break; }
  case TOp::AdjustSp: { u32 b = 0; if (get(13, b)) put(13, (i & 0x80) ? b - ((i & 0x7Fu) << 2) : b + ((i & 0x7Fu) << 2)); break; }
  case TOp::PushPop: { u32 b = 0; m.mem = m.multi = true; m.load = i & (1u << 11); if (get(13, b)) { m.known = true; m.addr = b; } break; }
  case TOp::StmLdm: { u32 b = 0; m.mem = m.multi = true; m.load = i & (1u << 11); if (get((i >> 8) & 7, b)) { m.known = true; m.addr = b; } break; }
  default: break;
  }
  s.kill(writes);
  if (set) s.set(sr, sv);
  return m;
}

} // namespace ds::jit
