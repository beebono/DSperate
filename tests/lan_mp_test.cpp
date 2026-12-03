// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// Two LanMp transports in one process over loopback: what the MP rounds do with the frames around them.
#include "net/lan_mp.h"
#include "check.h"
#include <chrono>
#include <cstring>
#include <thread>

using ds::net::LanMp;
using ds::u8; using ds::u16; using ds::u64;

namespace {
void nap(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }
void pump(LanMp& a, LanMp& b, int rounds = 6) { for (int i = 0; i < rounds; ++i) { a.process(); b.process(); nap(2); } }
}

int main() {
  LanMp host, guest;
  CHECK(host.ok() && guest.ok());
  if (!host.start_host("host", 4)) { std::fprintf(stderr, "lan_mp: port 7064 is taken here, skipped (%s)\n", host.error().c_str()); return 0; }
  CHECK(guest.begin_join("guest", "127.0.0.1"));
  int joined = 0;
  for (int i = 0; i < 500 && joined == 0; ++i) { host.process(); joined = guest.step_join(2); }
  CHECK(joined == 1);
  CHECK(guest.my_id() == 1);
  pump(host, guest);

  u8 buf[2048], replies[15 * 1024];
  u64 ts = 0;

  // A console whose radio is off hears nothing: the frame is not sent to it at all.
  host.begin();
  pump(host, guest);
  const u8 early[4] = {1, 2, 3, 4};
  host.send_packet(early, 4, 100);
  pump(host, guest);
  guest.begin();
  pump(host, guest);
  CHECK(guest.recv_packet(buf, &ts) == 0);
  CHECK((host.connected_mask() & 3) == 3 && (guest.connected_mask() & 3) == 3);

  // Several frames sent in a row are all there after one poll.
  for (u8 i = 0; i < 3; ++i) { const u8 d[2] = {0x10, i}; host.send_packet(d, 2, 200 + i); }
  nap(10);
  guest.process();
  for (u8 i = 0; i < 3; ++i) { CHECK(guest.recv_packet(buf, &ts) == 2); CHECK(buf[1] == i && ts == 200u + i); }
  CHECK(guest.recv_packet(buf, &ts) == 0);

  // A reply round: the guest's regular frame, sent before its reply, is still the host's to take afterwards.
  const u8 cmd[6] = {0xC0, 0, 0, 0, 0, 0};
  host.send_cmd(cmd, 6, 1000);
  int got = 0;
  for (int i = 0; i < 100 && got == 0; ++i) { nap(1); got = guest.peek_host_packet(buf, &ts); }
  CHECK(got == 6 && ts == 1000);
  const u8 regular[3] = {0x55, 0x66, 0x77};
  guest.send_packet(regular, 3, 1001);
  const u8 reply[5] = {9, 8, 7, 6, 5};
  guest.send_reply(reply, 5, 1002, 1);
  const unsigned timeouts = host.wait_timeouts();
  CHECK(host.recv_replies(replies, 1000, 1 << 1) == (1 << 1));
  CHECK(std::memcmp(replies, reply, 5) == 0);
  CHECK(host.wait_timeouts() == timeouts);
  CHECK(host.recv_packet(buf, &ts) == 3);
  CHECK(std::memcmp(buf, regular, 3) == 0 && ts == 1001);

  // No reply: the round ends within its one budget, and says it ran out.
  host.set_recv_timeout_ms(20);
  host.send_cmd(cmd, 6, 2000);
  const auto t0 = std::chrono::steady_clock::now();
  CHECK(host.recv_replies(replies, 2000, 1 << 1) == 0);
  const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count();
  CHECK(ms >= 15 && ms < 60);
  CHECK(host.wait_timeouts() == timeouts + 1);

  // A reply to an earlier CMD is not an answer to this one.
  for (int i = 0; i < 100 && guest.peek_host_packet(buf, &ts) == 0; ++i) nap(1);
  guest.send_reply(reply, 5, 2001, 1);
  nap(10);
  host.send_cmd(cmd, 6, 3000);
  CHECK(host.recv_replies(replies, 3000, 1 << 1) == 0);

  // The guest's radio goes off: nothing is owed, so a round does not wait.
  guest.end();
  pump(host, guest);
  host.send_cmd(cmd, 6, 4000);
  const auto t1 = std::chrono::steady_clock::now();
  CHECK(host.recv_replies(replies, 4000, 1 << 1) == 0);
  CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t1).count() < 10);

  guest.end_session();
  host.end_session();
  std::puts("lan_mp: ok");
  return 0;
}
