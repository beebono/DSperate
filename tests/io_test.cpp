// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// ARM9 I/O block tests: hardware divider / square root, VRAMCNT register
// layout, GXSTAT placeholder, and the frontend input path (buttons, KEYCNT
// interrupts, touchscreen samples over SPI).
#include "core/nds.h"
#include "core/input/input_log.h"
#include "frontend/sdl/host_backlight.h"
#include "frontend/sdl/host_battery.h"
#include "frontend/sdl/power_key.h"
#include "frontend/sdl/volume_keys.h"
#include "frontend/sdl/headphone_jack.h"
#include "frontend/sdl/host_leds.h"

#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <vector>
#include <cstring>
#include <memory>

using namespace ds;

static int failures = 0;
#define CHECK(cond) do { if (!(cond)) { std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)
#define CHECK_EQ(a, b) do { auto va_ = (a); auto vb_ = (b); if (static_cast<unsigned long long>(va_) != static_cast<unsigned long long>(vb_)) { std::fprintf(stderr, "FAIL %s:%d: %s = %llx, expected %llx\n", __FILE__, __LINE__, #a, (unsigned long long)va_, (unsigned long long)vb_); ++failures; } } while (0)

static void w32(NDS& nds, u32 a, u32 v) { nds.bus.dma_write32(Cpu::ARM9, a, v); }
static u32  r32(NDS& nds, u32 a) { return nds.bus.dma_read32(Cpu::ARM9, a); }
static void w16(NDS& nds, u32 a, u16 v) { nds.bus.dma_write16(Cpu::ARM9, a, v); }
static u16  r16(NDS& nds, u32 a) { return nds.bus.dma_read16(Cpu::ARM9, a); }

// Let scheduled events (the unit's latency) fire.
static void settle(NDS& nds) { nds.sched.run_until(nds.sched.now() + 400); }

static void test_div() {
  NDS nds;
  // 32/32: 100 / 7 = 14 r 2.
  w32(nds, 0x04000280, 0);
  w32(nds, 0x04000290, 100); w32(nds, 0x04000298, 7);
  CHECK_EQ(r16(nds, 0x04000280) & 0x8000, 0x8000u);          // busy
  settle(nds);
  CHECK_EQ(r16(nds, 0x04000280) & 0xC000, 0u);
  CHECK_EQ(r32(nds, 0x040002A0), 14u); CHECK_EQ(r32(nds, 0x040002A4), 0u);
  CHECK_EQ(r32(nds, 0x040002A8), 2u);
  // Negative 32-bit: -100 / 7 = -14 r -2, sign-extended into 64 bits.
  w32(nds, 0x04000290, static_cast<u32>(-100)); settle(nds);
  CHECK_EQ(r32(nds, 0x040002A0), static_cast<u32>(-14)); CHECK_EQ(r32(nds, 0x040002A4), 0xFFFFFFFFu);
  CHECK_EQ(r32(nds, 0x040002A8), static_cast<u32>(-2)); CHECK_EQ(r32(nds, 0x040002AC), 0xFFFFFFFFu);
  // Division by zero (32-bit mode): quotient +/-1 with the odd upper half, remainder = numerator, flag set.
  w32(nds, 0x04000290, 5); w32(nds, 0x04000298, 0); settle(nds);
  CHECK_EQ(r32(nds, 0x040002A0), 0xFFFFFFFFu); CHECK_EQ(r32(nds, 0x040002A4), 0u);
  CHECK_EQ(r32(nds, 0x040002A8), 5u);
  CHECK_EQ(r16(nds, 0x04000280) & 0x4000, 0x4000u);
  // 64/32: 0x1_0000_0000 / 2.
  w32(nds, 0x04000280, 1);
  w32(nds, 0x04000290, 0); w32(nds, 0x04000294, 1); w32(nds, 0x04000298, 2); settle(nds);
  CHECK_EQ(r32(nds, 0x040002A0), 0x80000000u); CHECK_EQ(r32(nds, 0x040002A4), 0u);
  CHECK_EQ(r16(nds, 0x04000280) & 0x4000, 0u);
  // 64/64 overflow: INT64_MIN / -1.
  w32(nds, 0x04000280, 2);
  w32(nds, 0x04000290, 0); w32(nds, 0x04000294, 0x80000000); w32(nds, 0x04000298, 0xFFFFFFFF); w32(nds, 0x0400029C, 0xFFFFFFFF); settle(nds);
  CHECK_EQ(r32(nds, 0x040002A0), 0u); CHECK_EQ(r32(nds, 0x040002A4), 0x80000000u);
  CHECK_EQ(r32(nds, 0x040002A8), 0u);
  // 16-bit halves of the operand registers are writable too.
  w32(nds, 0x04000280, 0);
  w16(nds, 0x04000290, 81); w16(nds, 0x04000292, 0); w16(nds, 0x04000298, 9); w16(nds, 0x0400029A, 0); settle(nds);
  CHECK_EQ(r16(nds, 0x040002A0), 9u);
}

static void test_sqrt() {
  NDS nds;
  w32(nds, 0x040002B0, 0);
  w32(nds, 0x040002B8, 1024); settle(nds);
  CHECK_EQ(r32(nds, 0x040002B4), 32u);
  w32(nds, 0x040002B8, 0xFFFFFFFF); settle(nds);
  CHECK_EQ(r32(nds, 0x040002B4), 65535u);
  w32(nds, 0x040002B0, 1);                                  // 64-bit
  w32(nds, 0x040002B8, 0); w32(nds, 0x040002BC, 1); settle(nds);   // sqrt(2^32) = 65536
  CHECK_EQ(r32(nds, 0x040002B4), 65536u);
  w32(nds, 0x040002B8, 0xFFFFFFFF); w32(nds, 0x040002BC, 0xFFFFFFFF); settle(nds);
  CHECK_EQ(r32(nds, 0x040002B4), 0xFFFFFFFFu);
  CHECK_EQ(r16(nds, 0x040002B0) & 0x8000, 0u);
}

static void test_vramcnt_layout() {
  NDS nds;
  // 0x247 is WRAMCNT; 0x248/0x249 are banks H and I.
  w16(nds, 0x04000248, 0x8382);
  CHECK_EQ(nds.io.vramcnt[7], 0x82u); CHECK_EQ(nds.io.vramcnt[8], 0x83u);
  CHECK_EQ(r16(nds, 0x04000248), 0x8382u);
  nds.bus.dma_write16(Cpu::ARM9, 0x04000246, 0x0381);        // G = 0x81, WRAMCNT = 3
  CHECK_EQ(nds.io.vramcnt[6], 0x81u); CHECK_EQ(static_cast<u32>(nds.io.wramcnt), 3u);
  CHECK_EQ(nds.io.powcnt1, 0u);                             // untouched by the neighbouring writes
}

static void test_gxstat_irq() {
  NDS nds;
  nds.io.cpu_io[0].ie = 1u << 21; nds.io.cpu_io[0].ime = 1;
  w32(nds, 0x04000600, 0x40000000);                         // ignored: geometry engine powered down
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 21), 0u);
  w16(nds, 0x04000304, 0x820F);
  w32(nds, 0x04000600, 0x40000000);                         // IRQ while the FIFO is less than half full
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 21), 1u << 21);
  CHECK_EQ(r32(nds, 0x04000600) & 0x06000000, 0x06000000u); // FIFO empty + less than half
  w32(nds, 0x04000214, 1u << 21);                           // level-sensitive: acknowledging re-raises it
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 21), 1u << 21);
  w32(nds, 0x04000600, 0);
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 21), 0u);
}

// Reads one 12-bit sample from the touchscreen controller the way a game
// does: control byte with the channel, then two data bytes.
static u16 tsc_read(NDS& nds, u32 channel, bool bits8 = false) {
  auto spi = [&](u8 v) {
    nds.io.write(Cpu::ARM7, 0x040001C0, 16, 0x8000 | 0x0800 | 0x0200);   // enable, hold, device 2
    nds.io.write(Cpu::ARM7, 0x040001C2, 8, v);
    nds.sched.run_until(nds.sched.now() + 4000);                         // transfer latency
    return static_cast<u8>(nds.io.read(Cpu::ARM7, 0x040001C2, 8));
  };
  spi(static_cast<u8>(0x80 | (channel << 4) | (bits8 ? 0x08 : 0)));
  const u8 hi = spi(0), lo = spi(0);
  nds.io.write(Cpu::ARM7, 0x040001C0, 16, 0);                            // deselect
  return bits8 ? static_cast<u16>((hi << 1) | (lo >> 7)) : static_cast<u16>((hi << 5) | (lo >> 3));
}

// Microphone through the PMIC amplifier and the TSC's AUX channel, and the
// hinge bit with its wake-up interrupt.
static void test_mic_and_lid() {
  NDS nds;
  static const s16 buf[4] = {0, 1024, -2048, 32767};
  nds.io.set_mic(buf, 4);
  CHECK_EQ(tsc_read(nds, 6), 0x800u);                       // first quarter of the frame: sample 0, gain x20
  nds.sched.run_until(nds.sched.now() + CYCLES_PER_FRAME / 4);
  CHECK_EQ(tsc_read(nds, 6), 0x800u + 64);                  // 1024 >> 4
  nds.sched.run_until(nds.sched.now() + CYCLES_PER_FRAME / 4);
  CHECK_EQ(tsc_read(nds, 6), 0x800u - 128);
  CHECK_EQ(tsc_read(nds, 6, true), (0x800u - 128) >> 4);    // 8-bit conversion
  nds.io.spi_pm.regs[3] = 3;                                // x160: 8x the x20 level, clipped
  CHECK_EQ(tsc_read(nds, 6), 0x800u - 1024);
  nds.sched.run_until(nds.sched.now() + CYCLES_PER_FRAME / 4);
  CHECK_EQ(tsc_read(nds, 6), 0xFFFu);
  nds.io.set_mic(nullptr, 0);                               // silence
  CHECK_EQ(tsc_read(nds, 6), 0x800u);

  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16) & 0x80, 0u);        // open
  nds.io.cpu_io[1].if_ = 0;
  nds.io.set_lid(true);
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16) & 0x80, 0x80u);
  CHECK_EQ(nds.io.cpu_io[1].if_ & (1u << 22), 0u);                     // closing is not an IRQ
  nds.io.set_lid(false);
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16) & 0x80, 0u);
  CHECK_EQ(nds.io.cpu_io[1].if_ & (1u << 22), 1u << 22);               // opening is
  CHECK_EQ(nds.io.read(Cpu::ARM9, 0x04000136, 16), 0u);
}

static void test_input() {
  NDS nds;
  using B = io::Io::Button;
  CHECK_EQ(r16(nds, 0x04000130), 0x03FFu);                 // nothing held
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16), 0x007Fu);

  nds.io.set_buttons((1u << B::BTN_A) | (1u << B::BTN_DOWN) | (1u << B::BTN_X));
  CHECK_EQ(r16(nds, 0x04000130), 0x03FFu & ~((1u << 0) | (1u << 7)));
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16), 0x007Eu);   // X held, pen up
  nds.io.set_buttons(0);
  CHECK_EQ(r16(nds, 0x04000130), 0x03FFu);
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16), 0x007Fu);

  // KEYCNT: IRQ when any selected key is held (bit 14 on, bit 15 off).
  nds.cpu(Cpu::ARM9).hot.regs[15] = 0;
  w16(nds, 0x04000132, 0x4000 | (1u << 1));                // B
  nds.io.cpu_io[0].if_ = 0;
  nds.io.set_buttons(1u << B::BTN_A);
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 12), 0u);         // A is not selected
  nds.io.set_buttons(1u << B::BTN_B);
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 12), 1u << 12);
  // AND condition: both selected keys must be held.
  nds.io.cpu_io[0].if_ = 0;
  w16(nds, 0x04000132, 0xC000 | (1u << 0) | (1u << 1));
  nds.io.set_buttons(1u << B::BTN_A);
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 12), 0u);
  nds.io.set_buttons((1u << B::BTN_A) | (1u << B::BTN_B));
  CHECK_EQ(nds.io.cpu_io[0].if_ & (1u << 12), 1u << 12);
  w16(nds, 0x04000132, 0);
  nds.io.set_buttons(0);

  // Touchscreen: calibration is normalised at load, so ADC = pixel << 4.
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16) & 0x40, 0x40u);   // pen up
  nds.io.set_touch(100, 50, true);
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16) & 0x40, 0u);      // pen down
  CHECK_EQ(tsc_read(nds, 5), 100u << 4);                            // X
  CHECK_EQ(tsc_read(nds, 1), 50u << 4);                             // Y
  nds.io.set_touch(400, -8, true);                                  // clamped to the screen
  CHECK_EQ(tsc_read(nds, 5), 255u << 4);
  CHECK_EQ(tsc_read(nds, 1), 0u);
  // Chained conversions: the control byte of the next sample clocks out the
  // low byte of the one before; an unwired channel reads full scale.
  {
    nds.io.set_touch(100, 50, true);
    auto spi = [&](u8 v) {
      nds.io.write(Cpu::ARM7, 0x040001C0, 16, 0x8000 | 0x0800 | 0x0200);
      nds.io.write(Cpu::ARM7, 0x040001C2, 8, v);
      nds.sched.run_until(nds.sched.now() + 4000);
      return static_cast<u8>(nds.io.read(Cpu::ARM7, 0x040001C2, 8));
    };
    spi(0xD0);                                    // X
    const u8 xhi = spi(0), xlo = spi(0x90);       // ... its low byte comes back under the Y control byte
    const u8 yhi = spi(0), ylo = spi(0);
    CHECK_EQ(static_cast<u32>((xhi << 5) | (xlo >> 3)), 100u << 4);
    CHECK_EQ(static_cast<u32>((yhi << 5) | (ylo >> 3)), 50u << 4);
    CHECK_EQ(spi(0), 0u);                         // past the sample: zeros
    nds.io.write(Cpu::ARM7, 0x040001C0, 16, 0);
    CHECK_EQ(tsc_read(nds, 2), 0xFFFu);           // battery channel
  }
  nds.io.set_touch(0, 0, false);
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16) & 0x40, 0x40u);

  // RTC: the hour in both modes, and the alarm and per-minute interrupts.
  {
    io::Rtc& r = nds.io.rtc;
    const io::Rtc keep = r;
    const u8 t2359[7] = {0x26, 0x11, 0x21, 6, 0x23 | 0x40, 0x59, 0x59};
    r.status1 = 0x02; std::memcpy(r.datetime, t2359, 7);
    nds.io.rtc_step_second();
    CHECK(r.datetime[4] == 0x00 && r.datetime[2] == 0x22 && r.datetime[3] == 0);      // midnight: next day, flag clear
    r.datetime[4] = 0x11; r.datetime[5] = 0x59; r.datetime[6] = 0x59;
    nds.io.rtc_step_second();
    CHECK(r.datetime[4] == (0x12 | 0x40));                                             // noon: the PM flag in 24-hour mode
    r.status1 = 0x00; r.datetime[4] = 0x11; r.datetime[5] = 0x59; r.datetime[6] = 0x59;   // 12-hour mode, 11:59:59 AM
    nds.io.rtc_step_second();
    CHECK(r.datetime[4] == 0x40 && r.datetime[2] == 0x22);                             // 0 PM, same day
    r.datetime[4] = 0x11 | 0x40; r.datetime[5] = 0x59; r.datetime[6] = 0x59;
    nds.io.rtc_step_second();
    CHECK(r.datetime[4] == 0x00 && r.datetime[2] == 0x23);                             // 0 AM, next day

    io::CpuIo& c7 = nds.io.cpu_io[1];
    nds.io.rcnt = 0x8100; c7.if_ = 0;
    r.status1 = 0x02; r.status2 = 0x04; r.irq_flag = 0;                                // INT1: alarm 1
    r.alarm1[0] = 0; r.alarm1[1] = 0x80 | 0x07; r.alarm1[2] = 0x80 | 0x30;             // 07:30, any day
    r.datetime[4] = 0x07; r.datetime[5] = 0x28; r.datetime[6] = 0x59;
    nds.io.rtc_step_second();
    CHECK(!(c7.if_ & (1u << io::IRQ_RTC)));                                            // 07:29
    r.datetime[6] = 0x59;
    nds.io.rtc_step_second();
    CHECK(c7.if_ & (1u << io::IRQ_RTC));                                               // 07:30
    CHECK(r.status1 & 0x10);
    c7.if_ = 0; r.datetime[6] = 0x59;
    nds.io.rtc_step_second();
    CHECK(!(c7.if_ & (1u << io::IRQ_RTC)) && !(r.irq_flag & 0x10));                    // 07:31: the line drops
    r.status2 = 0x02; r.datetime[6] = 0x59;                                            // per-minute edge
    nds.io.rtc_step_second();
    CHECK(c7.if_ & (1u << io::IRQ_RTC));
    nds.io.rcnt = 0; c7.if_ = 0;
    r = keep;
  }

  // ROMCTRL by halves and bytes reads what the 32-bit access reads.
  nds.io.write(Cpu::ARM9, 0x040001A4, 32, 0x00416657);
  CHECK_EQ(nds.io.read(Cpu::ARM9, 0x040001A4, 16), nds.io.read(Cpu::ARM9, 0x040001A4, 32) & 0xFFFF);
  CHECK_EQ(nds.io.read(Cpu::ARM9, 0x040001A6, 16), nds.io.read(Cpu::ARM9, 0x040001A4, 32) >> 16);
  CHECK_EQ(nds.io.read(Cpu::ARM9, 0x040001A5, 8), 0x66u);
  nds.io.write(Cpu::ARM9, 0x040001A4, 16, 0x1234);
  CHECK_EQ(nds.io.read(Cpu::ARM9, 0x040001A4, 32) & 0x1FFF, 0x1234u & 0x1FFF);
  CHECK_EQ(nds.io.read(Cpu::ARM9, 0x040001A6, 16) & 0x003F, 0x0041u & 0x003F);   // the other half kept

  // EXMEMCNT: bits 0-6 are one copy per CPU, the rest the ARM9's.
  nds.io.write(Cpu::ARM9, 0x04000204, 16, 0x0015);
  nds.io.write(Cpu::ARM7, 0x04000204, 16, 0xFF6A);
  CHECK_EQ(nds.io.read(Cpu::ARM9, 0x04000204, 16) & 0x7F, 0x15u);
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000204, 16) & 0x7F, 0x6Au);
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000204, 16) & 0xFF80, nds.io.read(Cpu::ARM9, 0x04000204, 16) & 0xFF80);

  // A byte written to IF acknowledges that byte's bits only.
  nds.io.cpu_io[0].if_ = 0x00010101;
  nds.io.write(Cpu::ARM9, 0x04000214, 8, 0x01);
  CHECK_EQ(nds.io.cpu_io[0].if_, 0x00010100u);
  nds.io.write(Cpu::ARM9, 0x04000216, 8, 0x01);
  CHECK_EQ(nds.io.cpu_io[0].if_, 0x00000100u);
  nds.io.cpu_io[0].if_ = 0;
  // A byte written to a timer's reload keeps the reload's other byte, not the counter's.
  nds.io.write(Cpu::ARM9, 0x0400010C, 16, 0xAB00);
  nds.io.write(Cpu::ARM9, 0x0400010C, 8, 0xCD);
  CHECK_EQ(nds.io.cpu_io[0].timers[3].reload, 0xABCDu);
  CHECK_EQ(tsc_read(nds, 1), 0xFFFu);
}

static void test_input_log() {
  const char* path = "/tmp/dsperate_input_log_test.bin";
  {
    input::Log w;
    CHECK_EQ(w.open_write(path), true);
    for (u32 i = 0; i < 1000; ++i) {
      input::Frame f{static_cast<u16>(i * 7), static_cast<u8>(i), static_cast<u8>(255 - i), (i & 3) == 0, (i & 7) == 1};
      for (int k = 0; k < input::Frame::MIC_SAMPLES; ++k) f.mic[k] = static_cast<s8>(i + k);
      w.write(f);
    }
  }
  input::Log r;
  CHECK_EQ(r.open_read(path), true);
  CHECK_EQ(r.frames(), 1000u);
  input::Frame f; u32 n = 0;
  while (r.read(f)) {
    input::Frame want{static_cast<u16>(n * 7), static_cast<u8>(n), static_cast<u8>(255 - n), (n & 3) == 0, (n & 7) == 1};
    for (int k = 0; k < input::Frame::MIC_SAMPLES; ++k) want.mic[k] = static_cast<s8>(n + k);
    CHECK_EQ(f == want, true);
    ++n;
  }
  CHECK_EQ(n, 1000u);
  // Applying a frame drives the registers the games read.
  NDS nds;
  input::Frame fr{1u << io::Io::BTN_START, 10, 20, true, true};
  fr.mic[2] = 16;
  input::apply(nds, fr);
  CHECK_EQ(r16(nds, 0x04000130), 0x03FFu & ~(1u << 3));
  CHECK_EQ(nds.io.read(Cpu::ARM7, 0x04000136, 16) & 0xC0, 0x80u);   // pen down, lid closed
  nds.sched.run_until(nds.sched.now() + CYCLES_PER_FRAME * 5 / 16);   // slot 2 of 8
  CHECK_EQ(tsc_read(nds, 6), 0x800u + 256);                           // 16 * 256 >> 4
  // A version-1 log (8-byte records, no mic or lid) still reads.
  {
    FILE* v1 = std::fopen(path, "wb");
    const u8 h[16] = {'D', 'S', 'I', 'N', 1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0};
    const u8 r[16] = {3, 0, 5, 6, 1, 0, 0, 0,  0, 0, 7, 8, 0, 0, 0, 0};
    std::fwrite(h, 1, 16, v1); std::fwrite(r, 1, 16, v1); std::fclose(v1);
  }
  input::Log old;
  CHECK_EQ(old.open_read(path), true);
  CHECK_EQ(old.frames(), 2u);
  CHECK_EQ(old.read(f), true);
  CHECK_EQ((f == input::Frame{3, 5, 6, true}), true);
  CHECK_EQ(old.read(f), true);
  CHECK_EQ((f == input::Frame{0, 7, 8, false}), true);
  CHECK_EQ(old.read(f), false);
  // Decimation keeps the loudest sample of each span.
  s16 cap[80] = {};
  cap[25] = -12800; cap[27] = 3000; cap[79] = 25600;
  input::decimate_mic(fr, cap, 80);
  CHECK_EQ(fr.mic[0], 0); CHECK_EQ(fr.mic[2], -50); CHECK_EQ(fr.mic[7], 100);
  std::remove(path);
}

// The analog patch channel: with NDS::analog_patch set, apply() leaves the
// frame's sticks and ZL/ZR at 0x027FFDF0 in the layout the ARM9 hook reads;
// without it, guest RAM is untouched. The nub is written unrotated (the
// relay's 45-degree rotation compensates the New 3DS C-Stick's diagonal
// sensor mounting, which host sticks do not have).
static void test_analog_apply() {
  constexpr u32 kOut = 0x027FFDF0;
  { // No patch: nothing is written, however the sticks are pushed.
    NDS nds;
    input::Frame f;
    f.cpad_x = 32767; f.cpad_y = 32767; f.zl = true;
    input::apply(nds, f);
    CHECK_EQ(r32(nds, kOut), 0u);
    CHECK_EQ(r32(nds, kOut + 4), 0u);
  }
  NDS nds;
  nds.analog_patch = true;
  input::Frame f;
  f.cpad_x = 32767;    // +127
  f.cpad_y = -32768;   // -128
  f.cstick_x = 32767;  // nub +X only: written through as (+127, 0)
  f.cstick_y = 0;
  f.zl = true;
  f.zr = false;
  // The plain CPAD variant leaves the nub/ZL/ZR word zero, as its 3DS
  // patch does: the same ARM9 hook would otherwise turn the camera.
  input::apply(nds, f);
  CHECK_EQ(r32(nds, kOut), 0x807Fu);        // CPadY<<8 | CPadX
  CHECK_EQ(r32(nds, kOut + 4), 0u);
  // The nub variant makes the second word live.
  nds.analog_full = true;
  input::apply(nds, f);
  CHECK_EQ(r32(nds, kOut), 0x807Fu);
  const u32 nub = r32(nds, kOut + 4);
  CHECK_EQ(nub & 0xFF, 4u);                 // ZL set (bit 2), ZR clear (bit 1)
  CHECK_EQ((nub >> 8) & 0xFF, 127u);        // no 45-degree rotation on host sticks:
  CHECK_EQ((nub >> 16) & 0xFF, 0u);         // a pure right push stays pure right
  // The extended (Metroid) layout: ZL/ZR byte at +4, nub as s16 at
  // +6/+8, gyro words zero at +10. (Regression: this code's hook read
  // the packed layout's Y byte as its X and a never-written +8 as Y,
  // so the camera turned one way and never pitched.)
  nds.analog_layout = NDS::AnalogLayout::Extended;
  input::apply(nds, f);
  CHECK_EQ(r32(nds, kOut), 0x807Fu);
  CHECK_EQ(r32(nds, kOut + 4), 0x007F0004u); // ZL byte at +4, (s16)nub_x low byte at +6
  CHECK_EQ(r16(nds, kOut + 6), 127);         // (s16)nub_x, unrotated
  CHECK_EQ(r16(nds, kOut + 8), 0);           // (s16)nub_y
  CHECK_EQ(r32(nds, kOut + 12), 0u);         // gyro words stay zero
  // Centred sticks and released triggers clear the words again.
  nds.analog_layout = NDS::AnalogLayout::Packed;
  input::apply(nds, input::Frame{});
  CHECK_EQ(r32(nds, kOut), 0u);
  CHECK_EQ(r32(nds, kOut + 4), 0u);
  // The log round-trips the analog fields (DSIN v3).
  const char* path = "/tmp/dsperate_input_log_test.bin";
  {
    input::Log w;
    CHECK_EQ(w.open_write(path), true);
    w.write(f);
  }
  input::Log r;
  CHECK_EQ(r.open_read(path), true);
  input::Frame got;
  CHECK_EQ(r.read(got), true);
  CHECK_EQ(got == f, true);
  std::remove(path);
}

// ---- RTC free-running clock ------------------------------------------------
// The clock only runs when a frontend asks for it; what is tested here is the
// carry, because a game may have written its own date into the chip and
// whatever it wrote has to advance correctly from there.
// Fire the one-second event directly rather than running a whole second of
// emulation for each tick: what is under test is the carry, not the schedule.
static void advance_seconds(NDS& nds, u32 n) {
  for (u32 i = 0; i < n; ++i) { nds.io.rtc.next_tick = nds.sched.now(); nds.io.rtc_event(); }
}

static void set_date(NDS& nds, u8 yy, u8 mm, u8 dd, u8 dow, u8 hh, u8 mi, u8 ss) {
  const u8 d[7] = {yy, mm, dd, dow, hh, mi, ss};
  std::memcpy(nds.io.rtc.datetime, d, 7);
}

static void check_date(NDS& nds, u8 yy, u8 mm, u8 dd, u8 hh, u8 mi, u8 ss, int line) {
  const u8* d = nds.io.rtc.datetime;
  const u8 want[7] = {yy, mm, dd, d[3], hh, mi, ss};
  for (int i = 0; i < 7; ++i)
    if (d[i] != want[i]) {
      std::fprintf(stderr, "FAIL %s:%d: rtc %02x-%02x-%02x %02x:%02x:%02x, expected %02x-%02x-%02x %02x:%02x:%02x\n",
                   __FILE__, line, d[0], d[1], d[2], d[4], d[5], d[6], yy, mm, dd, hh, mi, ss);
      ++failures;
      return;
    }
}
#define CHECK_DATE(nds, ...) check_date(nds, __VA_ARGS__, __LINE__)

static void test_rtc_clock() {
  NDS nds;
  // Off by default: the harness compares runs against each other and against
  // melonDS, so time must not move on its own.
  CHECK_EQ(nds.io.rtc.ticking, false);
  advance_seconds(nds, 5);
  CHECK_DATE(nds, 0x00, 0x01, 0x01, 0x00, 0x00, 0x00);
  CHECK_EQ(nds.io.rtc.status1 & 0x80, 0x80u);       // power lost, as melonDS resets it

  nds.io.start_rtc_clock();
  // Seeded from the wall, so the value is not fixed -- but the power-lost bit
  // has to be gone, because that bit is what sends the firmware into its
  // first-boot setup wizard instead of the menu.
  CHECK_EQ(nds.io.rtc.status1 & 0x80, 0u);
  CHECK_EQ(nds.io.rtc.ticking, true);

  // Second, minute and hour carry.
  set_date(nds, 0x26, 0x09, 0x02, 3, 0x11, 0x59, 0x59);
  advance_seconds(nds, 1);
  CHECK_DATE(nds, 0x26, 0x09, 0x02, 0x12 | 0x40, 0x00, 0x00);   // the PM flag is set from noon in 24-hour mode too
  set_date(nds, 0x26, 0x09, 0x02, 3, 0x23, 0x59, 0x59);
  advance_seconds(nds, 1);
  CHECK_DATE(nds, 0x26, 0x09, 0x03, 0x00, 0x00, 0x00);
  CHECK_EQ(nds.io.rtc.datetime[3], 4u);             // and the day of the week with it

  // Month end, year end, and the leap day. Years are two digits from 2000, so
  // every year divisible by four in range is a leap year -- 2024 has a 29th
  // of February and 2026 does not.
  set_date(nds, 0x26, 0x09, 0x30, 3, 0x23, 0x59, 0x59);
  advance_seconds(nds, 1);
  CHECK_DATE(nds, 0x26, 0x10, 0x01, 0x00, 0x00, 0x00);
  set_date(nds, 0x26, 0x12, 0x31, 4, 0x23, 0x59, 0x59);
  advance_seconds(nds, 1);
  CHECK_DATE(nds, 0x27, 0x01, 0x01, 0x00, 0x00, 0x00);
  set_date(nds, 0x26, 0x02, 0x28, 6, 0x23, 0x59, 0x59);
  advance_seconds(nds, 1);
  CHECK_DATE(nds, 0x26, 0x03, 0x01, 0x00, 0x00, 0x00);
  set_date(nds, 0x24, 0x02, 0x28, 3, 0x23, 0x59, 0x59);
  advance_seconds(nds, 1);
  CHECK_DATE(nds, 0x24, 0x02, 0x29, 0x00, 0x00, 0x00);
  set_date(nds, 0x24, 0x02, 0x29, 4, 0x23, 0x59, 0x59);
  advance_seconds(nds, 1);
  CHECK_DATE(nds, 0x24, 0x03, 0x01, 0x00, 0x00, 0x00);

  // A slice that overruns the due time still lands on the right second: the
  // event catches up whole seconds rather than dropping them. Ten seconds
  // late here, so ten carries out of one event.
  // Ten seconds of scheduler time have to have passed for the mark to be able
  // to sit that far back, so this is the one place that runs real cycles.
  nds.sched.run_until(10 * static_cast<u64>(ARM9_CLOCK_HZ));
  set_date(nds, 0x26, 0x09, 0x02, 3, 0x00, 0x00, 0x00);
  nds.io.rtc.next_tick = nds.sched.now() - 9 * static_cast<u64>(ARM9_CLOCK_HZ);
  nds.io.rtc_event();
  CHECK_DATE(nds, 0x26, 0x09, 0x02, 0x00, 0x00, 0x10);
}

// ---- firmware settings sidecar --------------------------------------------
// The firmware saves the console's name, birthday and so on by writing its own
// flash. Those pages go to a file beside the firmware, never into the dump.
// SPICNT and SPIDATA are the ARM7's; device 1 (bits 8-9) is the firmware
// flash, bit 11 holds the chip select for the next byte. The transfer takes
// time and a byte written while the bus is busy is dropped, exactly as on
// hardware, so each byte is given its cycles.
static void fw_spi(NDS& nds, u8 byte, bool hold) {
  nds.bus.dma_write16(Cpu::ARM7, 0x040001C0, static_cast<u16>(0x8000 | (hold ? 0x0800 : 0) | 0x0100));
  nds.bus.dma_write8(Cpu::ARM7, 0x040001C2, byte);
  settle(nds);
}

static void test_firmware_override() {
  // Each NDS carries the console's memory, so they go on the heap and one at
  // a time -- five of them at once overflows the stack.
  auto fresh = [] {
    auto p = std::make_unique<NDS>();
    p->firmware.assign(0x40000, 0xFF);
    p->firmware_id = 0x1234;
    p->fw_page_dirty.assign(p->firmware.size() / NDS::FW_PAGE, 0);
    p->fw_dirty_pages = 0;
    return p;
  };
  const char* path = "test_fw_override.ovr";
  std::string err;

  {
    auto nds = fresh();
    // Write "Hi" at 0x3FE06 the way the firmware does: WREN, then a page
    // write with a three-byte address.
    fw_spi(*nds, 0x06, false);                      // WREN
    const u8 seq[] = {0x0A, 0x03, 0xFE, 0x06, 'H', 'i'};
    for (size_t i = 0; i < sizeof seq; ++i) fw_spi(*nds, seq[i], i + 1 < sizeof seq);
    CHECK_EQ(nds->firmware[0x3FE06], 'H');
    CHECK_EQ(nds->firmware[0x3FE07], 'i');
    CHECK_EQ(nds->firmware_override_dirty(), true);
    CHECK_EQ(nds->save_firmware_override(path, err), true);
  }
  {
    // Without WREN nothing is written and no page is marked.
    auto nds = fresh();
    const u8 seq[] = {0x0A, 0x03, 0xFE, 0x06, 'X'};
    for (size_t i = 0; i < sizeof seq; ++i) fw_spi(*nds, seq[i], i + 1 < sizeof seq);
    CHECK_EQ(nds->firmware[0x3FE06], 0xFFu);
    CHECK_EQ(nds->firmware_override_dirty(), false);
  }
  {
    // Round trip: the sidecar carries the changed page and nothing else.
    auto nds = fresh();
    CHECK_EQ(nds->load_firmware_override(path, err), true);
    CHECK_EQ(err.empty(), true);                    // same dump, so no warning
    CHECK_EQ(nds->firmware[0x3FE06], 'H');
    CHECK_EQ(nds->firmware[0x3FE07], 'i');
    CHECK_EQ(nds->firmware[0x3FD00], 0xFFu);        // a page it never touched
    // A loaded page stays dirty, so a session that changes nothing still
    // writes the settings from the session before it back out.
    CHECK_EQ(nds->firmware_override_dirty(), true);
  }
  {
    // A sidecar made from a different dump warns but still applies: retail
    // firmwares put the settings in the same place, and refusing to boot
    // because someone re-dumped their console would be the worse failure.
    auto nds = fresh();
    nds->firmware_id = 0x9999;
    CHECK_EQ(nds->load_firmware_override(path, err), true);
    CHECK_EQ(err.empty(), false);
    CHECK_EQ(nds->firmware[0x3FE06], 'H');
  }
  {
    // A firmware of another size shares only the settings tail, and only when
    // its own settings sit there too (a retail DS/DSi pair: firmware_test).
    // This one has no settings block: nothing goes in, and the pages are
    // carried through its saves for the image they came from.
    auto nds = fresh();
    nds->firmware.assign(0x20000, 0xFF);
    nds->fw_page_dirty.assign(nds->firmware.size() / NDS::FW_PAGE, 0);
    CHECK_EQ(nds->load_firmware_override(path, err), true);
    CHECK_EQ(nds->fw_dirty_pages, 0u);
    CHECK_EQ(nds->fw_foreign_pages.empty(), false);
    CHECK_EQ(nds->firmware[0x1FE06], 0xFF);
  }
  std::remove(path);
}

// ---- power off, and the power-lost bit across a reboot ---------------------
// The ARM7 shuts the console down by setting bit 6 of power-management
// register 0. The firmware does it on the way out of its settings pages,
// which is how a frontend knows the settings it just wrote are complete.
static void pmic_write(NDS& nds, u8 reg, u8 value) {
  nds.bus.dma_write16(Cpu::ARM7, 0x040001C0, 0x8800);        // enabled, device 0, hold
  nds.bus.dma_write8(Cpu::ARM7, 0x040001C2, reg);            // command: write this register
  settle(nds);
  nds.bus.dma_write16(Cpu::ARM7, 0x040001C0, 0x8000);        // last byte, drop the select
  nds.bus.dma_write8(Cpu::ARM7, 0x040001C2, value);
  settle(nds);
}

// The RTC is bit-banged a bit at a time on 0x04000138: CS high to start,
// then a value per clock edge, the host driving SIO for a write.
static void rtc_send(NDS& nds, u8 v) {
  for (int i = 0; i < 8; ++i) {
    const u16 base = static_cast<u16>(0x0004 | 0x0010 | ((v >> i) & 1));
    nds.bus.dma_write16(Cpu::ARM7, 0x04000138, static_cast<u16>(base | 0x0002));   // clock high
    nds.bus.dma_write16(Cpu::ARM7, 0x04000138, base);                              // clock low: shift
  }
}

static u8 rtc_recv(NDS& nds) {
  u8 v = 0;
  for (int i = 0; i < 8; ++i) {
    nds.bus.dma_write16(Cpu::ARM7, 0x04000138, 0x0006);
    nds.bus.dma_write16(Cpu::ARM7, 0x04000138, 0x0004);
    if (nds.bus.dma_read16(Cpu::ARM7, 0x04000138) & 1) v |= static_cast<u8>(1u << i);
  }
  return v;
}

// Command 0x86: read (bit 7), register 0 (bits 6-4) = status1, 6 in the low
// nibble as the chip requires.
static u8 read_status1(NDS& nds) {
  nds.bus.dma_write16(Cpu::ARM7, 0x04000138, 0x0000);
  nds.bus.dma_write16(Cpu::ARM7, 0x04000138, 0x0004);   // CS rising: start
  rtc_send(nds, 0x86);
  return rtc_recv(nds);
}

static void test_generated_firmware() {
  // A generated firmware: valid checksums, the settings asked for, and no
  // persistence (nothing on disk to persist against).
  ds::bios::UserSettings user;
  user.nickname = "Player"; user.birthday_month = 7; user.birthday_day = 23; user.favourite_colour = 10; user.language = 2;
  auto nds = std::make_unique<NDS>();
  CHECK_EQ(nds->load_bios("", "", "", user), true);
  CHECK_EQ(nds->bios_native, false);
  CHECK_EQ(nds->firmware_synthetic, true);
  CHECK_EQ(nds->can_boot_firmware(), false);
  CHECK_EQ(nds->firmware.size(), 0x40000u);
  const u32 off = static_cast<u32>(nds->firmware[0x20] | (nds->firmware[0x21] << 8)) << 3;
  CHECK_EQ(off, 0x3FE00u);
  const u8* u = nds->firmware.data() + off;
  CHECK_EQ(u[0x03], 7u); CHECK_EQ(u[0x04], 23u); CHECK_EQ(u[0x02], 10u);
  CHECK_EQ(u[0x06], 'P'); CHECK_EQ(u[0x08], 'l'); CHECK_EQ(u[0x1A], 6u);
  CHECK_EQ(u[0x64] & 7, 2u);
  CHECK_EQ(static_cast<u32>(u[0x72] | (u[0x73] << 8)), static_cast<u32>(ds::bios::crc16(u, 0x70, 0xFFFF)));
  CHECK_EQ(std::memcmp(u, u + 0x100, 0x100), 0);
  // The FreeBIOS vectors are in place: the SWI vector at 8 is a branch.
  CHECK_EQ(nds->bus.bios9.get()[0x0B], 0xEAu);
  CHECK_EQ(nds->bus.bios7.get()[0x0B], 0xEAu);
  // A page write lands but marks nothing dirty.
  fw_spi(*nds, 0x06, false);
  const u8 seq[] = {0x0A, 0x03, 0xFE, 0x06, 'Q'};
  for (size_t i = 0; i < sizeof seq; ++i) fw_spi(*nds, seq[i], i + 1 < sizeof seq);
  CHECK_EQ(nds->firmware[0x3FE06], 'Q');
  CHECK_EQ(nds->firmware_override_dirty(), false);
  std::string err;
  CHECK_EQ(nds->load_firmware_override("nonexistent.ovr", err), false);
  // A path naming no file falls back; a file that exists but is wrong fails.
  CHECK_EQ(nds->load_bios("/nonexistent/bios9.bin", "/nonexistent/bios7.bin", "/nonexistent/firmware.bin", user), true);
  CHECK_EQ(nds->bios_native, false);
  CHECK_EQ(nds->load_bios("/dev/null", "/dev/null", "", user, &err), false);
  CHECK_EQ(err.empty(), false);
  CHECK_EQ(nds->load_bios("/dev/null", "/nonexistent/bios7.bin", "", user, &err), false);   // one half only
  // A firmware of no real image size (a mis-saved download) is refused, not
  // booted on: the game would get a settings block it rejects.
  {
    std::ofstream f("io_test_badfw.bin", std::ios::binary);
    std::vector<char> junk(0x30000, 'x');
    f.write(junk.data(), static_cast<std::streamsize>(junk.size()));
  }
  err.clear();
  CHECK_EQ(nds->load_bios("", "", "io_test_badfw.bin", user, &err), false);
  CHECK_EQ(err.find("not a firmware dump") != std::string::npos, true);
  std::remove("io_test_badfw.bin");
}

static void test_power_off() {
  auto nds = std::make_unique<NDS>();
  CHECK_EQ(nds->power_off, false);
  pmic_write(*nds, 0x00, 0x0D);                  // backlights and the amplifier: not a shutdown
  CHECK_EQ(nds->power_off, false);
  pmic_write(*nds, 0x00, 0x4D);                  // bit 6: the power line drops
  CHECK_EQ(nds->power_off, true);
  nds->reset();
  CHECK_EQ(nds->power_off, false);               // a reboot starts with the line up

  // status1 bit 7 says the clock lost power, and it is what sends the
  // firmware into its first-boot setup wizard. The chip clears it when the
  // console reads it, and only a flat battery sets it again -- so a reboot
  // (which is what reset() is) must not bring it back, or every power-off
  // would land in the wizard again.
  CHECK_EQ(read_status1(*nds) & 0x80, 0x80u);    // first boot: reported once
  CHECK_EQ(read_status1(*nds) & 0x80, 0u);       // and cleared by that read
  nds->reset();
  CHECK_EQ(read_status1(*nds) & 0x80, 0u);       // still clear after the reboot

  // A fresh console is a fresh battery.
  auto cold = std::make_unique<NDS>();
  CHECK_EQ(read_status1(*cold) & 0x80, 0x80u);
}

// A DMA channel is a system-bus master and the ARM9's TCM is not on that bus:
// a copy into ITCM goes nowhere (Picross DS does this by accident, with the
// destination left at 0), a copy out of it reads open bus, and under the DTCM
// window the DMA reaches the main RAM the CPU cannot see.
static void test_dma_ignores_tcm() {
  NDS nds;
  CpuContext& cpu9 = nds.cpu(Cpu::ARM9);
  cpu9.cp15_itcm = 0x0000000C;                                     // base 0, 32 KiB
  cpu9.cp15_dtcm = 0x027C000A;                                     // 0x027C0000, 16 KiB: the SDK layout
  cpu9.cp15_control |= (1u << 18) | (1u << 16);
  nds.bus.update_tcm(cpu9, true);
  const u32 dtcm = cpu9.dtcm_base;
  CHECK_EQ(cpu9.itcm_size, 0x8000u);
  // Preconditions: both windows are live for the CPU.
  w32(nds, 0x00000100, 0xAAAA5555u);
  CHECK_EQ(r32(nds, 0x00000100), 0xAAAA5555u);
  CHECK(dtcm != 0xFFFFFFFFu);
  const u32 under = dtcm + 0x40, alias = (under ^ 0x00400000) ;   // the same main RAM byte, outside the window
  w32(nds, alias, 0x12345678u);
  w32(nds, under, 0xDEADBEEFu);                                    // the CPU's DTCM word
  auto dma3 = [&](u32 src, u32 dst, u32 words) {
    w32(nds, 0x040000D4, src); w32(nds, 0x040000D8, dst);
    w32(nds, 0x040000DC, 0x84000000u | words);                     // enable, 32-bit, immediate
    nds.sched.run_until(nds.sched.now() + 4000);
  };
  for (u32 i = 0; i < 8; ++i) w32(nds, 0x02000000 + i * 4, 0x11111111u);
  dma3(0x02000000, 0x00000100, 8);                                 // into ITCM
  CHECK_EQ(r32(nds, 0x00000100), 0xAAAA5555u);                     // dropped
  w32(nds, 0x02000100, 0x77777777u);
  dma3(0x00000100, 0x02000100, 1);                                 // out of ITCM
  CHECK_EQ(r32(nds, 0x02000100), 0u);                              // open bus
  dma3(alias, 0x02000200, 1);                                      // main RAM under DTCM -> main RAM
  CHECK_EQ(r32(nds, 0x02000200), 0x12345678u);                     // not the DTCM word
  dma3(0x02000000, under, 1);                                      // main RAM -> under DTCM
  CHECK_EQ(r32(nds, under), 0xDEADBEEFu);                          // the CPU's DTCM is untouched
  CHECK_EQ(r32(nds, alias), 0x11111111u);                          // the RAM beneath took it
}

// What the DSi cameras look at: a frame of YUV pairs, from the built-in bars or any RGB picture.
static void test_camera_frames() {
  using C = ds::io::DsiCamera;
  std::vector<u32> f(C::W * C::H / 2);
  C::colour_bars(f.data());
  CHECK((f[0] & 0xFF) == 191 && ((f[0] >> 8) & 0xFF) == 128 && (f[0] >> 24) == 128);             // the grey bar: no colour
  const u32 blue = f[C::W / 2 - 1];                                                              // the last bar
  CHECK((blue & 0xFF) < 40 && ((blue >> 8) & 0xFF) > 200 && (blue >> 24) < 128);
  CHECK((f[(C::H - 1) * (C::W / 2)] & 0xFF) == 0 && ((f[C::H * (C::W / 2) - 1] >> 16) & 0xFF) == 255);   // the ramp's ends
  // A wide picture loses its sides, not its shape: red, a white middle third, red.
  std::vector<u8> rgb(900 * 100 * 3);
  for (int y = 0; y < 100; ++y) for (int x = 0; x < 900; ++x) { u8* p = &rgb[(y * 900 + x) * 3]; const bool mid = x >= 400 && x < 500; p[0] = 255; p[1] = p[2] = mid ? 255 : 0; }
  C::frame_from_rgb(rgb.data(), 900, 100, f.data());
  const u32 centre = f[240 * (C::W / 2) + 160], edge = f[240 * (C::W / 2)];
  CHECK((centre & 0xFF) == 255 && (edge & 0xFF) < 100 && (edge >> 24) > 200);                    // white in the middle, red (high V) at the edge
  u32 white = 0; for (int x = 0; x < C::W / 2; ++x) white += (f[x] & 0xFF) == 255;
  CHECK(white > 220 && white < 260);                                                             // 100 of the 133 columns kept: three quarters
  C::frame_from_rgb(nullptr, 0, 0, f.data());
  CHECK((f[0] & 0xFF) == 191);                                                                   // nothing to show: the bars
}

// A command to an empty SD slot ends in a response timeout instead of never
// ending: the DSi Menu polls for it after waking from sleep.
static void test_sd_empty_slot_times_out() {
  NDS nds;
  nds.io.sd.reset();                      // port 0 selected, no card attached
  CHECK((nds.io.sd.read(0x01C) & 0x0020) == 0);   // the slot reads empty
  nds.io.sd.write(0x000, 13);             // CMD13 (SEND_STATUS)
  CHECK(nds.io.sd.read(0x01E) & 0x0040);  // ERR6: response timeout
  CHECK((nds.io.sd.read(0x01C) & 1) == 0);
}

// The console's backlights as the frontend reads them: PM register 0's screen bits,
// a DS Lite's register 4 levels, a DSi's BPTWL 0x41 kept through a reset.
static void test_backlight() {
  auto np = std::make_unique<NDS>();
  NDS& nds = *np;
  pmic_write(nds, 0x00, 0x0D);                       // sound on, both backlights
  auto b = nds.io.backlight();
  CHECK(b.upper && b.lower);
  pmic_write(nds, 0x00, 0x05);                       // upper off
  b = nds.io.backlight();
  CHECK(!b.upper && b.lower);
  const int lite[4] = {1, 2, 4, 5};
  for (u8 v = 0; v < 4; ++v) { pmic_write(nds, 0x04, v); CHECK_EQ(nds.io.backlight().level, lite[v]); }

  auto dp = std::make_unique<NDS>();
  NDS& d = *dp;
  d.dsi = true;
  d.io.bptwl_reset();
  CHECK_EQ(d.io.backlight().level, 5);               // the reset's 0x41 = 4
  d.io.set_backlight_level(2);
  CHECK_EQ(d.io.dsi.bptwl_regs[0x41], 1);
  d.io.bptwl_reset();
  CHECK_EQ(d.io.backlight().level, 2);               // kept, as the BPTWL keeps it
  d.io.set_backlight_level(9);
  CHECK_EQ(d.io.backlight().level, 5);

  using namespace ds::sdl::host_backlight;
  CHECK_EQ(raw_for_level(5, 1666), 1666);
  CHECK(raw_for_level(1, 1666) > 0 && raw_for_level(1, 1666) < raw_for_level(2, 1666));
  for (int l = 1; l < 5; ++l) CHECK(raw_for_level(l, 1666) < raw_for_level(l + 1, 1666));
  CHECK_EQ(raw_for_level(0, 1666), raw_for_level(1, 1666));
  CHECK(raw_for_level(1, 7) >= 1);
  CHECK_EQ(controller_address("/proc/device-tree/dsi@fe070000/panel@0"), 0xfe070000LL);
  CHECK(controller_address("/proc/device-tree/dsi@fe060000/panel@0") < controller_address("/proc/device-tree/dsi@fe070000/panel@0"));
  CHECK_EQ(controller_address("/proc/device-tree/panel/x"), -1LL);
}

// The DSi's volume kept through a reset; the keys' steps and holds; the console gain's curve.
// The headphone jack: a plug's bouncing contact settles before the sound moves, once.
// The power LED follows the console's battery-low bit: green, red blinking when low, steady red asleep.
static void test_power_led() {
  auto np = std::make_unique<NDS>();
  NDS& nds = *np;
  nds.io.set_host_battery(80, false);
  CHECK(!nds.io.battery_low());
  nds.io.set_host_battery(30, false);
  CHECK(!nds.io.battery_low());                      // still "half"
  nds.io.set_host_battery(29, false);
  CHECK(nds.io.battery_low());                       // the console's own low threshold
  nds.io.set_host_battery(29, true);
  CHECK(nds.io.battery_low());                       // charging does not clear it
  nds.io.set_host_battery(-1, false);
  CHECK(!nds.io.battery_low());                      // no host battery: full
  using S = ds::sdl::HostLeds::State;
  CHECK(ds::sdl::host_leds::state_for(false, false) == S::Green);
  CHECK(ds::sdl::host_leds::state_for(false, true) == S::Green);
  CHECK(ds::sdl::host_leds::state_for(true, false) == S::RedBlink);
  CHECK(ds::sdl::host_leds::state_for(true, true) == S::RedSteady);
}

static void test_headphone_jack() {
  using J = ds::sdl::HeadphoneJackState;
  J j;
  j.reset(false);
  CHECK(!j.tick(1000));
  j.event(true, 1000);
  j.event(false, 1010);                       // the contact breaks...
  j.event(true, 1030);                        // ...and makes again
  CHECK(!j.tick(1030 + J::kSettleMs - 1));    // not yet still long enough
  CHECK(j.tick(1030 + J::kSettleMs));
  CHECK(j.settled);
  CHECK(!j.tick(5000));                       // news once
  j.event(false, 6000);
  j.event(true, 6050);                        // pulled and pushed back in: no change in the end
  CHECK(!j.tick(7000));
  CHECK(j.settled);
  j.event(false, 8000);
  CHECK(j.tick(8000 + J::kSettleMs));
  CHECK(!j.settled);
}

static void test_console_volume() {
  auto dp = std::make_unique<NDS>();
  NDS& d = *dp;
  d.dsi = true;
  d.io.set_dsi_volume(12);
  d.io.bptwl_reset();
  CHECK_EQ(d.io.dsi_volume(), 12);
  d.io.dsi_volume_button(true);
  CHECK_EQ(d.io.dsi_volume(), 0x11);                 // the hardware's walk from 12
  d.io.bptwl_reset();
  CHECK_EQ(d.io.dsi_volume(), 0x11);
  CHECK_EQ(ds::io::Io::volume_step(31, true), 31);
  CHECK_EQ(ds::io::Io::volume_step(1, false), 0);
  CHECK_EQ(ds::io::Io::volume_step(0, true), 2);

  ds::sdl::VolumeKeysState k;
  CHECK_EQ(k.event(true, true, 1000), 1);           // a press is a step
  CHECK_EQ(k.tick(1200), 0);                          // before the delay
  CHECK_EQ(k.tick(1400), 1);                          // the first repeat
  CHECK_EQ(k.tick(1450), 0);
  CHECK_EQ(k.tick(1520), 1);
  CHECK_EQ(k.tick(5000), 1);                          // a stall is one step
  CHECK_EQ(k.tick(5050), 0);
  CHECK_EQ(k.event(true, false, 5060), 0);
  CHECK_EQ(k.tick(9000), 0);                          // released
  CHECK_EQ(k.event(false, true, 9000), -1);
  CHECK_EQ(k.event(true, false, 9010), 0);           // the other key's release leaves this hold
  CHECK_EQ(k.tick(9400), -1);

  using ds::sdl::console_gain_q16;
  CHECK_EQ(console_gain_q16(0), 0u);
  CHECK_EQ(console_gain_q16(31), 65536u);
  CHECK(console_gain_q16(1) > 0);
  for (int l = 1; l < 31; ++l) CHECK(console_gain_q16(l) < console_gain_q16(l + 1));
}

// The console's clock as an offset from the host's: seeded with it, measured back, and a whole date and time
// written by the console counted (a read is not).
static void test_rtc_offset() {
  auto np = std::make_unique<NDS>();
  NDS& nds = *np;
  nds.io.start_rtc_clock();
  CHECK(std::llabs(static_cast<long long>(nds.io.rtc_offset_now())) <= 1);
  nds.io.set_rtc_offset(3 * 86400 + 125);
  nds.io.resync_rtc_clock();
  CHECK(std::llabs(static_cast<long long>(nds.io.rtc_offset_now()) - (3 * 86400 + 125)) <= 1);

  const u32 sets = nds.io.rtc_sets();
  read_status1(nds);
  CHECK_EQ(nds.io.rtc_sets(), sets);
  nds.bus.dma_write16(Cpu::ARM7, 0x04000138, 0x0000);
  nds.bus.dma_write16(Cpu::ARM7, 0x04000138, 0x0004);   // CS rising: start
  rtc_send(nds, 0x26);                                    // write the date and time
  for (u8 b : {0x30, 0x01, 0x15, 0x02, 0x10, 0x20, 0x00}) rtc_send(nds, b);   // 2030-01-15, Tuesday, 10:20:00
  nds.bus.dma_write16(Cpu::ARM7, 0x04000138, 0x0000);
  CHECK_EQ(nds.io.rtc_sets(), sets + 1);
  std::tm g{};
  g.tm_year = 130; g.tm_mon = 0; g.tm_mday = 15; g.tm_hour = 10; g.tm_min = 20;
  const std::time_t now = std::time(nullptr);
  std::tm lt{};
  localtime_r(&now, &lt);
  const long long want = static_cast<long long>(timegm(&g)) - static_cast<long long>(timegm(&lt));
  CHECK(std::llabs(static_cast<long long>(nds.io.rtc_offset_now()) - want) <= 1);
}

int main() {
  test_backlight();
  test_rtc_offset();
  test_console_volume();
  test_headphone_jack();
  test_power_led();
  test_sd_empty_slot_times_out();
  test_camera_frames();
  test_div();
  test_sqrt();
  test_vramcnt_layout();
  test_gxstat_irq();
  test_input();
  test_mic_and_lid();
  test_input_log();
  test_analog_apply();
  test_rtc_clock();
  test_firmware_override();
  test_generated_firmware();
  test_power_off();
  test_dma_ignores_tcm();
  // ARM7 BIOS read protection: all ones to code outside the BIOS, and below
  // BIOSPROT to BIOS code above it; code fetch is not a data read.
  {
    mem::Bus::bios7_protect = true;
    NDS n2;
    u32 word = 0x12345678; std::memcpy(n2.bus.bios7.get() + 0x100, &word, 4); std::memcpy(n2.bus.bios7.get() + 0x2000, &word, 4);
    n2.io.arm7_bios_prot = 0x1204;
    CpuContext& a7 = n2.cpu(Cpu::ARM7);
    a7.hot.regs[15] = 0x02380008;
    CHECK_EQ(n2.bus.read32(Cpu::ARM7, 0x2000), 0xFFFFFFFFu);
    CHECK_EQ(n2.bus.read16(Cpu::ARM7, 0x2000), 0xFFFFu);
    CHECK_EQ(n2.bus.read8(Cpu::ARM7, 0x100), 0xFFu);
    a7.hot.regs[15] = 0x00002008;                       // BIOS code above the protected part
    CHECK_EQ(n2.bus.read32(Cpu::ARM7, 0x2000), 0x12345678u);
    CHECK_EQ(n2.bus.read32(Cpu::ARM7, 0x100), 0xFFFFFFFFu);
    a7.hot.regs[15] = 0x00000208;                       // and inside it
    CHECK_EQ(n2.bus.read32(Cpu::ARM7, 0x100), 0x12345678u);
    CHECK_EQ(n2.bus.read8(Cpu::ARM7, 0x101), 0x56u);
    a7.hot.regs[15] = 0x02380008;
    CHECK_EQ(n2.bus.fetch(Cpu::ARM7, 0x100, 32), 0x12345678u);
  }
  // DSi power button and volume keys: BPTWL flags, and IRQ2 bit 6 once register 0x12 enables it.
  {
    NDS d;
    d.dsi = true;
    d.io.bptwl_reset();
    u8* r = d.io.dsi.bptwl_regs;
    d.io.dsi.if2 = 0;
    r[0x40] = 0x10;
    d.io.dsi_volume_button(true);
    CHECK(r[0x40] == 0x15 && (r[0x10] & 0x40) && !(d.io.dsi.if2 & (1u << io::IRQ2_BPTWL)));   // flagged, interrupt off
    r[0x12] = 0x01; r[0x10] = 0;
    d.io.dsi_volume_button(false);
    CHECK(r[0x40] == 0x10 && (d.io.dsi.if2 & (1u << io::IRQ2_BPTWL)));
    d.io.dsi.if2 = 0; r[0x10] = 0;
    d.io.dsi_power_button(true);
    CHECK(r[0x10] == 0x08);                                   // pressed
    d.io.dsi_power_button(false);
    CHECK(r[0x10] == 0x09 && !d.dsi_soft_reset_pending);      // a tap: reset, left to software
    r[0x10] = 0;
    d.io.dsi_power_button(true);
    d.sched.run_until(d.sched.now() + ARM9_CLOCK_HZ);
    d.io.dsi_power_button(true);
    d.io.dsi_power_button(true);
    CHECK(r[0x10] == 0x0A && !d.power_off);                   // held: shutdown, flagged once
    d.io.dsi_power_button(false);
    CHECK(r[0x10] == 0x0A);
    r[0x12] = 0x00;                                           // interrupt off: the controller acts itself
    d.io.dsi_power_button(true);
    d.io.dsi_power_button(false);
    CHECK(d.dsi_soft_reset_pending);
  }
  // The host's battery: BPTWL register 0x20 on a DSi, the power chip's low bit on a DS; kept over a reset.
  {
    NDS d;
    d.dsi = true;
    d.io.bptwl_reset();
    u8* r = d.io.dsi.bptwl_regs;
    CHECK(r[0x20] == 0x8F && d.io.spi_pm.regs[1] == 0);      // no host battery: full, on the charger
    d.io.set_host_battery(64, false);
    CHECK(r[0x20] == 0x0B && d.io.spi_pm.regs[1] == 0);
    d.io.set_host_battery(64, true);
    CHECK(r[0x20] == 0x8B);
    r[0x12] = 0x01; r[0x10] = 0; d.io.dsi.if2 = 0;
    d.io.set_host_battery(8, false);                          // almost empty: the low interrupt
    CHECK(r[0x20] == 0x01 && r[0x10] == 0x20 && (d.io.dsi.if2 & (1u << io::IRQ2_BPTWL)) && d.io.spi_pm.regs[1] == 1);
    r[0x10] = 0;
    d.io.set_host_battery(7, false);                          // same level: raised once
    CHECK(r[0x10] == 0);
    d.io.set_host_battery(2, false);
    CHECK(r[0x20] == 0x00 && r[0x10] == 0x10);                // empty
    d.io.reset();
    CHECK(r[0x20] == 0x00 && d.io.spi_pm.regs[1] == 1);      // the reset keeps the host's level
    d.io.set_host_battery(-1, false);
    CHECK(r[0x20] == 0x8F && d.io.spi_pm.regs[1] == 0);
  }
  {
    using namespace ds::sdl::host_battery;
    CHECK(is_system_battery("Battery", "") && is_system_battery("Battery", "System") && !is_system_battery("Battery", "Device"));
    CHECK(is_charger("USB") && is_charger("Mains") && is_charger("USB_PD") && !is_charger("Battery"));
    CHECK(charging("Full", true, true) && !charging("Charging", false, true));   // a charger node decides
    CHECK(charging("Charging", false, false) && charging("Full", false, false) && !charging("Discharging", false, false));
  }
  // The power key under OSperate: a tap is a sleep, a 2 s hold a power off (once), and a wake's own press is neither.
  {
    using ds::sdl::PowerPress;
    ds::sdl::PowerKeyState k;
    CHECK(k.event(true, 0) == PowerPress::None);
    CHECK(k.tick(400) == PowerPress::None);
    CHECK(k.event(false, 500) == PowerPress::Short);
    CHECK(k.event(true, 1000) == PowerPress::None);
    CHECK(k.tick(2999) == PowerPress::None);
    CHECK(k.tick(3000) == PowerPress::Long);
    CHECK(k.tick(3500) == PowerPress::None);
    CHECK(k.event(false, 4000) == PowerPress::None);           // the hold's release is not a tap
    k.down = true;                                            // woke by a press still held
    k.ignore_until_release(5000);
    CHECK(k.event(false, 5100) == PowerPress::None);           // its release
    CHECK(k.event(true, 5500) == PowerPress::None);            // still settling
    CHECK(k.event(false, 5600) == PowerPress::None);
    CHECK(k.tick(6000) == PowerPress::None);                   // settled, key up
    CHECK(k.event(true, 7000) == PowerPress::None);
    CHECK(k.event(false, 7100) == PowerPress::Short);
  }
  if (failures) { std::fprintf(stderr, "%d failure(s)\n", failures); return 1; }
  std::puts("io: ok");
  return 0;
}
