// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// Local wireless over the LAN: MpTransport carrying DS frames between
// instances, in melonDS's wire format (interoperable with real melonDS). One
// host, up to fifteen clients; discovery is UDP broadcast on port 7063, game
// traffic is ENet on port 7064.
//
// Runs on the emulation thread: process() drives ENet/discovery once a
// frame, sends are immediate, recvs poll; recv_replies blocks up to
// recv_timeout_ms -- the one place a session can stall a frame.
#pragma once

#include "core/io/wifi_transport.h"
#include <array>
#include <chrono>
#include <map>
#include <mutex>
#include <queue>
#include <string>
#include <vector>

struct _ENetHost; struct _ENetPeer; struct _ENetPacket; struct _ENetEvent;

namespace ds::net {

class LanMp final : public io::MpTransport {
public:
  LanMp();
  ~LanMp() override;
  LanMp(const LanMp&) = delete;
  LanMp& operator=(const LanMp&) = delete;

  enum class PlayerStatus : u32 { None = 0, Client, Host, Connecting, Disconnected };
  // melonDS's Player, byte for byte (travels in the player-list command).
  struct Player {
    s32  id = 0;
    char name[32] = {};
    PlayerStatus status = PlayerStatus::None;
    u32  address = 0;         // IPv4, network order as ENet holds it
    bool is_local = false;
    u32  ping = 0;
  };
  static_assert(sizeof(Player) == 52, "melonDS wire layout");
  struct Session {           // one host seen by discovery
    u32 first_seen_ms = 0;
    u32 tick = 0;
    std::string name;
    u8 num_players = 0, max_players = 0, status = 0;
  };

  bool ok() const { return inited_; }
  bool active() const { return active_; }
  // A session somebody else is in. A guest is in one from the moment it joins; a host with nobody in its
  // session is playing alone with the door open, and a frontend need take nothing away from it yet
  // (save states, fast forward, the pausing menu). After Squirbie's "hbfam".
  bool live() const { return active_ && (!is_host_ || num_players_ > 1); }
  bool is_host() const { return is_host_; }
  const std::string& error() const { return err_; }

  bool start_discovery();
  void end_discovery();
  bool start_host(const std::string& player_name, int max_players);
  // Listen for beacons up to scan_ms; join the first heard, else host unless
  // host_fallback is false (menu GUEST: never silently becomes the host).
  enum class Role { None, Host, Guest };
  Role start_auto(const std::string& player_name, int scan_ms = 2500, int max_players = 16,
                  bool host_fallback = true);
  std::string peer_name() const { return peer_name_; }   // the session joined by start_auto
  bool start_client(const std::string& player_name, const std::string& host);
  // start_client without the wait: begin_join sends the connect, step_join
  // services it for up to wait_ms and returns 1 joined, 0 still trying, -1
  // failed (the attempt is torn down; begin_join again to retry).
  bool begin_join(const std::string& player_name, const std::string& host);
  int  step_join(int wait_ms);
  bool joining() const { return join_peer_ != nullptr; }
  void cancel_join();
  void end_session();
  std::map<u32, Session> sessions();      // keyed by host IPv4 (host order)
  std::vector<Player> players();
  int num_players() const { return num_players_; }
  int max_players() const { return max_players_; }
  int my_id() const { return me_.id; }

  void process();                          // once per frame
  void scan_step();                        // discovery-only scan; call between start_discovery()/end_discovery()
  // Ends a scan_step() scan: joins the first session with room if any, ends
  // discovery either way. Non-blocking counterpart to start_auto; guest only, no host fallback.
  bool scan_join(const std::string& player_name);
  // Time the emulation thread has blocked in the MP reply/host-packet waits.
  unsigned wait_count() const { return wait_count_; }
  double wait_total_ms() const { return wait_total_ms_; }
  double wait_max_ms() const { return wait_max_ms_; }
  unsigned wait_timeouts() const { return wait_timeouts_; }   // waits that ran the whole recv timeout
  unsigned stale_drops() const { return stale_drops_; }       // queued frames dropped as older than the stale window
  unsigned frames_kept() const { return kept_; }              // regular frames that came during a reply round, kept
  unsigned frames_unsent() const { return unsent_; }          // MP frames with no radio on to hear them
  u32 stale_ms() const { return stale_ms_; }
  // Where a reply round's time goes, in microseconds since the last call (which resets them): a client's
  // CMD off the wire -> its reply sent (its own catch-up to the CMD's time), and a host's CMD sent -> the
  // first reply off the wire (that, plus the way there and back).
  struct Turnaround { unsigned n = 0; double total_us = 0, max_us = 0; };
  Turnaround take_client_turnaround() { const Turnaround t = cru_; cru_ = {}; return t; }
  Turnaround take_host_turnaround() { const Turnaround t = h2r_; h2r_ = {}; return t; }
  // The bound on one reply/host-packet wait, in milliseconds (clamped to 5..250).
  static constexpr int kDefaultRecvTimeoutMs = 25;
  void set_recv_timeout_ms(int ms);
  int recv_timeout_ms() const { return recv_timeout_ms_; }
  u16 connected_mask() const { return connected_mask_; }   // players whose radio is on, by id
  // The pause between two slices of a session's frame. A blind sleep leaves a CMD or ACK that lands in it
  // waiting out the rest while its sender stands blocked on us; this one sleeps on the ENet socket and
  // returns true as soon as a host frame (CMD or ACK) is queued for the core, else after `ms`.
  // host_frame_queued(): one is there already. Scheduling only: what the core receives is unchanged.
  bool idle_wait(double ms);
  bool host_frame_queued() const;
  // The horizon (off unless set_horizon(true) on both consoles; agreed per peer with a hello on the command
  // channel, which a build without it and melonDS drop as an unknown command). An MP host calls
  // send_horizon(its wireless clock) between slices: once its last frame no longer covers the clients (past
  // an ACK's run-ahead, or after a regular frame), each peer that said hello is told "nothing from me before
  // t", with the count and last stamp of the frames sent so far. A client takes a promise only when it holds
  // those frames (host_horizon), and its core runs on to t instead of stopping for the next CMD.
  // Wire-compatible with the handheld-link-cores DSperate build (Squirbie, "hbmp horizon"), whose design it is.
  void set_horizon(bool on) { horizon_on_ = on; }
  bool horizon_on() const { return horizon_on_; }
  void send_horizon(u64 host_us);
  u64  host_horizon() override;
  unsigned horizons_sent() const { return hz_tx_; }
  unsigned horizons_used() const { return hz_use_; }   // client: syncs that ran on instead of blocking

  // MpTransport
  void begin() override;
  void end() override;
  int  send_packet(const u8* data, int len, u64 timestamp) override;
  int  recv_packet(u8* data, u64* timestamp) override;
  int  send_cmd(const u8* data, int len, u64 timestamp) override;
  int  send_reply(const u8* data, int len, u64 timestamp, u16 aid) override;
  int  send_ack(const u8* data, int len, u64 timestamp) override;
  int  recv_host_packet(u8* data, u64* timestamp) override;
  int  peek_host_packet(u8* data, u64* timestamp) override;
  u16  recv_replies(u8* data, u64 timestamp, u16 aidmask) override;

private:
  void process_discovery();
  u32  first_with_room(std::string* name);   // the first session heard with a free slot
  void poll_discovery(u32 tick);          // read every beacon waiting on the socket
  int  slot_of(const Player* p) const;
  void host_update_player_list();
  void process_host_event(_ENetEvent& ev);
  void process_client_event(_ENetEvent& ev);
  void process_lan(int type, int wait_ms = -1);   // 0 = poll, 1 = drop stale non-regular, 2 = wait (wait_ms, or the whole timeout)
  int  send_generic(u32 type, const u8* data, int len, u64 timestamp);
  int  recv_generic(u8* data, bool block, u64* timestamp);

  bool inited_ = false, active_ = false, is_host_ = false;
  std::string err_;
  _ENetHost* host_ = nullptr;
  std::array<_ENetPeer*, 16> peers_{};
  int discovery_fd_ = -1;
  u32 discovery_last_ms_ = 0;
  std::map<u32, Session> sessions_;
  std::mutex sessions_mutex_;
  std::array<Player, 16> players_{};
  int num_players_ = 0, max_players_ = 0;
  std::mutex players_mutex_;
  Player me_;
  u32 host_address_ = 0;
  u16 connected_mask_ = 0;
  // How long a reply/host-packet wait may block the emulation thread. 25 ms
  // suits a wired LAN; a Wi-Fi access point's jitter can exceed it often, and
  // every miss is a dropped MP exchange the game may give up on.
  int recv_timeout_ms_ = kDefaultRecvTimeoutMs;
  // Stale-packet window (melonDS uses 16). A queued frame stays usable for as long as its sender may still
  // be waiting on the answer, so the window follows the wait: set_recv_timeout_ms.
  static constexpr u32 kMinStaleMs = 128;
  u32 stale_ms_ = kMinStaleMs;
  unsigned stale_drops_ = 0, kept_ = 0, unsent_ = 0;
  int last_host_id_ = -1;
  _ENetPeer* last_host_peer_ = nullptr;
  std::queue<_ENetPacket*> rx_;
  u32 frame_count_ = 0;
  std::string peer_name_;
  _ENetPeer* join_peer_ = nullptr;   // a begin_join in flight
  std::string join_host_;
  u32 join_addr_ = 0, join_start_ms_ = 0;
  int join_state_ = 0;               // 0 connecting, 1 connected, awaiting ClientInit
  bool horizon_on_ = false;
  u16  horizon_peers_ = 0;                  // player slots that said hello
  u64  sent_n_ = 0, sent_last_ts_ = 0;      // frames we sent (regular, CMD, ACK) and the last one's stamp
  u64  granted_ = ~u64{0};                  // how far our last frame lets a client run (~0: it waits for our ACK)
  u64  horizon_sent_ = 0, last_cmd_ts_ = 0; // our last promise; our last CMD (promises only while CMDs flow)
  std::array<u64, 16> recv_n_{}, recv_last_ts_{};   // frames in from each sender, the last one's stamp
  u64  horizon_t_ = 0;                      // the promise in force, from horizon_from_
  int  horizon_from_ = -1;
  bool horizon_wake_ = false, horizon_woke_ = false;   // a blocking host-frame wait ends on a newer promise
  unsigned hz_tx_ = 0, hz_use_ = 0;
  void send_hello(_ENetPeer* peer);
  bool take_horizon(const u8* body, u32 len, u32 sender);
  void horizon_forget(int slot);
  Turnaround cru_, h2r_;
  std::chrono::steady_clock::time_point cmd_rx_tp_{}, cmd_take_tp_{}, cmd_sent_tp_{};
  bool cmd_pending_ = false, h2r_armed_ = false;
  unsigned wait_count_ = 0, wait_timeouts_ = 0;
  double wait_total_ms_ = 0, wait_max_ms_ = 0;
};

} // namespace ds::net
