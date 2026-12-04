// SPDX-License-Identifier: GPL-3.0-or-later
// DSperate - Nintendo DS emulator. Copyright (C) 2026 DSperate contributors.
//
// Port of melonDS's net/LAN.cpp (GPL-3.0-or-later, melonDS team); wire
// format must stay byte-identical to interoperate with a real melonDS.
#include "net/lan_mp.h"

#include <algorithm>
#include <enet/enet.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <poll.h>
#include <cerrno>
#include <ctime>
#include <sys/socket.h>
#include <unistd.h>
#include <chrono>
#include <vector>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ds::net {

namespace {
constexpr u32 kDiscoveryMagic = 0x444E414C;   // "LAND"
constexpr u32 kLanMagic       = 0x504E414C;   // "LANP"
constexpr u32 kPacketMagic    = 0x4946494E;   // "NIFI"
constexpr u32 kProtocolVersion = 1;
constexpr u32 kLocalhost = 0x0100007F;        // 127.0.0.1 in network order
constexpr u16 kDiscoveryPort = 7063, kLanPort = 7064;
enum { Chan_Cmd = 0, Chan_MP = 1 };
enum : u8 { Cmd_ClientInit = 1, Cmd_PlayerInfo, Cmd_PlayerList, Cmd_PlayerConnect, Cmd_PlayerDisconnect };
// The horizon's own (lan_mp.h): values shared with the handheld-link-cores build.
constexpr u8  Cmd_Hello = 0x48;           // "H": the peer speaks the horizon
constexpr u32 kHelloMagic = 0x504D4248;   // "HBMP"
constexpr u32 kTypeHorizon = 4;           // an MP-channel promise, sent only to peers that said hello

struct DiscoveryData {          // melonDS's, byte for byte
  u32 magic, version, tick;
  char session_name[64];
  u8 num_players, max_players, status;
  u8 pad_;
};
static_assert(sizeof(DiscoveryData) == 80, "melonDS wire layout");
struct MpPacketHeader {         // melonDS's MPPacketHeader
  u32 magic, sender_id, type, length;
  u64 timestamp;
};
static_assert(sizeof(MpPacketHeader) == 24, "melonDS wire layout");

u32 ms_now() {
  using namespace std::chrono;
  return static_cast<u32>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}
bool lan_log() { static const bool on = std::getenv("DS_WIFI_LOG") != nullptr || std::getenv("DS_LAN_LOG") != nullptr; return on; }
#define LAN_LOG(...) do { if (lan_log()) std::fprintf(stderr, "[lan] " __VA_ARGS__); } while (0)
void put32(u8* p, u32 v) { p[0] = u8(v); p[1] = u8(v >> 8); p[2] = u8(v >> 16); p[3] = u8(v >> 24); }
u32 get32(const u8* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (u32(p[3]) << 24); }
} // namespace

// A player's id is its place in the table, never the number in the entry:
// on a guest the entries are the host's bytes.
int LanMp::slot_of(const Player* p) const { return static_cast<int>(p - players_.data()); }

LanMp::LanMp() {
  if (enet_initialize() != 0) { err_ = "enet_initialize failed"; return; }
  inited_ = true;
}
// ENet drops unreliable packets at random once a peer's packet throttle falls below full scale
// (enet_protocol_check_outgoing_commands), and lowers the throttle whenever a ping's round trip comes back
// slower than its recent best. Every MP frame is unreliable, and a console services ENet between bursts of
// emulation, so one slow frame was enough to cost CMDs, replies and ACKs. With a deceleration of zero the
// throttle never falls; the command also sets the peer's side, whichever build it runs. After the
// handheld-link-cores DSperate patch ("lanfix", Squirbie), which found the drops.
static void no_throttle(ENetPeer* peer) {
  if (peer) enet_peer_throttle_configure(peer, ENET_PEER_PACKET_THROTTLE_INTERVAL, ENET_PEER_PACKET_THROTTLE_SCALE, 0);
}

void LanMp::set_recv_timeout_ms(int ms) { recv_timeout_ms_ = std::clamp(ms, 5, 250); stale_ms_ = std::max<u32>(kMinStaleMs, static_cast<u32>(recv_timeout_ms_) + 100); }

LanMp::~LanMp() {
  cancel_join();
  end_session();
  if (inited_) enet_deinitialize();
}

std::map<u32, LanMp::Session> LanMp::sessions() { std::lock_guard<std::mutex> l(sessions_mutex_); return sessions_; }

std::vector<LanMp::Player> LanMp::players() {
  std::lock_guard<std::mutex> l(players_mutex_);
  std::vector<Player> out;
  for (const Player& p : players_) {
    if (p.status == PlayerStatus::None) continue;
    Player q = p;
    if (q.id == me_.id) { q.is_local = true; q.address = kLocalhost; }
    else { q.is_local = false; if (q.status == PlayerStatus::Host) q.address = host_address_; }
    out.push_back(q);
  }
  return out;
}

// ---- discovery ---------------------------------------------------------------
bool LanMp::start_discovery() {
  if (!inited_) return false;
  discovery_fd_ = ::socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  if (discovery_fd_ < 0) { err_ = "discovery socket"; return false; }
  int one = 1;
  ::setsockopt(discovery_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  sockaddr_in sa{}; sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_ANY); sa.sin_port = htons(kDiscoveryPort);
  if (::bind(discovery_fd_, reinterpret_cast<sockaddr*>(&sa), sizeof sa) < 0 ||
      ::setsockopt(discovery_fd_, SOL_SOCKET, SO_BROADCAST, &one, sizeof one) < 0) {
    err_ = "discovery bind"; ::close(discovery_fd_); discovery_fd_ = -1; return false;
  }
  discovery_last_ms_ = ms_now();
  { std::lock_guard<std::mutex> l(sessions_mutex_); sessions_.clear(); }
  active_ = true;
  return true;
}
void LanMp::end_discovery() {
  if (discovery_fd_ >= 0) { ::close(discovery_fd_); discovery_fd_ = -1; }
  if (!is_host_) active_ = false;
}

void LanMp::process_discovery() {
  if (discovery_fd_ < 0) return;
  const u32 tick = ms_now();
  if (tick - discovery_last_ms_ < 1000) return;
  discovery_last_ms_ = tick;
  if (is_host_) {
    DiscoveryData b{};
    b.magic = kDiscoveryMagic; b.version = kProtocolVersion; b.tick = tick;
    std::snprintf(b.session_name, sizeof b.session_name, "%s's game", me_.name);
    b.num_players = static_cast<u8>(num_players_); b.max_players = static_cast<u8>(max_players_); b.status = 0;
    sockaddr_in sa{}; sa.sin_family = AF_INET; sa.sin_addr.s_addr = htonl(INADDR_BROADCAST); sa.sin_port = htons(kDiscoveryPort);
    ::sendto(discovery_fd_, &b, sizeof b, 0, reinterpret_cast<sockaddr*>(&sa), sizeof sa);
    return;
  }
  poll_discovery(tick);
}

void LanMp::poll_discovery(u32 tick) {
  std::lock_guard<std::mutex> l(sessions_mutex_);
  for (;;) {
    fd_set fd; FD_ZERO(&fd); FD_SET(discovery_fd_, &fd);
    timeval tv{0, 0};
    if (::select(discovery_fd_ + 1, &fd, nullptr, nullptr, &tv) <= 0) break;
    DiscoveryData b;
    sockaddr_in ra{}; socklen_t ralen = sizeof ra;
    const ssize_t n = ::recvfrom(discovery_fd_, &b, sizeof b, 0, reinterpret_cast<sockaddr*>(&ra), &ralen);
    if (n < static_cast<ssize_t>(sizeof b)) continue;
    if (b.magic != kDiscoveryMagic || b.version != kProtocolVersion) continue;
    if (b.max_players > 16 || b.num_players > b.max_players) continue;
    const u32 key = ntohl(ra.sin_addr.s_addr);
    auto it = sessions_.find(key);
    if (it != sessions_.end() && b.tick <= it->second.tick) continue;
    b.session_name[63] = '\0';
    Session& s = sessions_[key];
    s.first_seen_ms = tick; s.tick = b.tick; s.name = b.session_name;
    s.num_players = b.num_players; s.max_players = b.max_players; s.status = b.status;
  }
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (tick - it->second.first_seen_ms >= 5000) it = sessions_.erase(it); else ++it;
  }
}

LanMp::Role LanMp::start_auto(const std::string& player_name, int scan_ms, int max_players,
                              bool host_fallback) {
  if (!start_discovery()) return Role::None;
  const u32 start = ms_now();
  u32 found = 0; std::string found_name;
  while (static_cast<int>(ms_now() - start) < scan_ms) {
    poll_discovery(ms_now());
    found = first_with_room(&found_name);
    if (found) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  end_discovery();
  if (found) {
    char ip[32]; std::snprintf(ip, sizeof ip, "%u.%u.%u.%u", found >> 24, (found >> 16) & 255, (found >> 8) & 255, found & 255);
    LAN_LOG("found \"%s\" at %s\n", found_name.c_str(), ip);
    if (start_client(player_name, ip)) { peer_name_ = found_name; return Role::Guest; }
    LAN_LOG("join failed (%s)%s\n", err_.c_str(), host_fallback ? "; hosting instead" : "");
  }
  if (!host_fallback) {
    if (err_.empty()) err_ = "no session heard on the LAN";
    return Role::None;
  }
  return start_host(player_name, max_players) ? Role::Host : Role::None;
}

// ---- session -----------------------------------------------------------------
bool LanMp::start_host(const std::string& player_name, int max_players) {
  if (!inited_ || max_players > 16 || max_players < 1) return false;
  ENetAddress addr; addr.host = ENET_HOST_ANY; addr.port = kLanPort;
  host_ = enet_host_create(&addr, 16, 2, 0, 0);
  if (!host_) { err_ = "enet_host_create (port 7064 busy?)"; return false; }
  {
    std::lock_guard<std::mutex> l(players_mutex_);
    players_.fill(Player{});
    Player& p = players_[0];
    p.id = 0; std::strncpy(p.name, player_name.c_str(), 31); p.status = PlayerStatus::Host; p.address = kLocalhost;
    num_players_ = 1; max_players_ = max_players;
    me_ = p;
  }
  host_address_ = kLocalhost;
  last_host_id_ = -1; last_host_peer_ = nullptr;
  active_ = true; is_host_ = true;
  start_discovery();
  LAN_LOG("hosting as \"%s\", up to %d players\n", me_.name, max_players);
  return true;
}

bool LanMp::start_client(const std::string& player_name, const std::string& hostname) {
  if (!begin_join(player_name, hostname)) return false;
  for (;;) {
    const int r = step_join(5000);
    if (r != 0) return r > 0;
  }
}

// The join, split so a frontend can keep it running across frames: begin_join
// sends the connect, step_join services it (blocking up to wait_ms) and says
// whether it finished. A guest that starts before its host keeps calling
// step_join(0) every frame and restarting on failure, with no hitch.
bool LanMp::begin_join(const std::string& player_name, const std::string& hostname) {
  if (!inited_ || active_ || host_) return false;
  ENetAddress addr;
  if (enet_address_set_host(&addr, hostname.c_str()) != 0) { err_ = "unknown host " + hostname; return false; }
  addr.port = kLanPort;
  {
    // Guests dial each other at the LAN port (the addresses in Cmd_PlayerList), so a guest listens there
    // as well: with any other port, as before, three consoles never got their guest-to-guest link and the
    // third heard only the host (Squirbie, "hbmesh"). Not when the host is this machine (a loopback
    // address): a guest started first would hold the port its host needs. Where the port is taken (a
    // second instance here) any port does: the host still reaches us, other guests only if we dial them.
    const bool same_machine = (addr.host & 0xFF) == 127;   // network byte order: the first octet
    ENetAddress any; any.host = ENET_HOST_ANY; any.port = kLanPort;
    host_ = same_machine ? nullptr : enet_host_create(&any, 16, 2, 0, 0);
    if (!host_) { if (!same_machine) LAN_LOG("port %d is taken here: other guests cannot dial this one\n", kLanPort); host_ = enet_host_create(nullptr, 16, 2, 0, 0); }
  }
  if (!host_) { err_ = "enet_host_create"; return false; }
  join_peer_ = enet_host_connect(host_, &addr, 2, 0);
  if (!join_peer_) { err_ = "enet_host_connect"; enet_host_destroy(host_); host_ = nullptr; return false; }
  {
    std::lock_guard<std::mutex> l(players_mutex_);
    me_ = Player{};
    std::strncpy(me_.name, player_name.c_str(), 31); me_.status = PlayerStatus::Connecting;
  }
  join_host_ = hostname;
  join_addr_ = addr.host;
  join_state_ = 0;
  join_start_ms_ = ms_now();
  return true;
}

int LanMp::step_join(int wait_ms) {
  if (!host_ || !join_peer_) return -1;
  constexpr int kConnTimeoutMs = 5000;
  ENetEvent ev;
  const u32 call_start = ms_now();
  for (;;) {
    const u32 now = ms_now();
    const int left = kConnTimeoutMs - static_cast<int>(now - join_start_ms_);
    if (left < 0) break;
    const int wait = std::min(wait_ms - static_cast<int>(now - call_start), left);
    if (wait < 0) return 0;   // this call's budget is spent; the attempt goes on
    if (enet_host_service(host_, &ev, static_cast<u32>(wait)) <= 0) {
      if (static_cast<int>(ms_now() - join_start_ms_) < kConnTimeoutMs) return 0;
      break;
    }
    if (join_state_ == 0 && ev.type == ENET_EVENT_TYPE_CONNECT) { join_state_ = 1; no_throttle(ev.peer); continue; }
    if (join_state_ == 1 && ev.type == ENET_EVENT_TYPE_RECEIVE) {
      const u8* d = ev.packet->data;
      const bool init = ev.channelID == Chan_Cmd && ev.packet->dataLength == 11 && d[0] == Cmd_ClientInit &&
                        get32(d + 1) == kLanMagic && get32(d + 5) == kProtocolVersion &&
                        d[9] >= 1 && d[9] < 16 && d[10] >= 1 && d[10] <= 16;   // our id indexes tables and shifts masks
      if (!init) { enet_packet_destroy(ev.packet); continue; }
      max_players_ = d[10];
      me_.id = d[9];
      enet_packet_destroy(ev.packet);
      u8 cmd[9 + sizeof(Player)];
      cmd[0] = Cmd_PlayerInfo; put32(cmd + 1, kLanMagic); put32(cmd + 5, kProtocolVersion);
      std::memcpy(cmd + 9, &me_, sizeof(Player));
      enet_peer_send(ev.peer, Chan_Cmd, enet_packet_create(cmd, sizeof cmd, ENET_PACKET_FLAG_RELIABLE));
      send_hello(ev.peer);
      host_address_ = join_addr_;
      last_host_id_ = -1; last_host_peer_ = nullptr;
      peers_[0] = join_peer_;
      join_peer_->data = &players_[0];
      join_peer_ = nullptr;
      active_ = true; is_host_ = false;
      LAN_LOG("joined %s as player %d \"%s\"\n", join_host_.c_str(), me_.id, me_.name);
      return 1;
    }
    if (ev.type == ENET_EVENT_TYPE_DISCONNECT) { join_state_ = 0; break; }
    if (ev.type == ENET_EVENT_TYPE_RECEIVE) enet_packet_destroy(ev.packet);
  }
  err_ = join_state_ == 0 ? "no answer from " + join_host_ : "host refused";
  cancel_join();
  return -1;
}

void LanMp::cancel_join() {
  if (join_peer_) { enet_peer_reset(join_peer_); join_peer_ = nullptr; }
  if (host_ && !active_) { enet_host_destroy(host_); host_ = nullptr; }
}

void LanMp::end_session() {
  if (!active_) return;
  if (is_host_) end_discovery();
  active_ = false;
  while (!rx_.empty()) { enet_packet_destroy(rx_.front()); rx_.pop(); }
  for (int i = 0; i < 16; ++i) {
    if (i == me_.id) continue;
    if (peers_[i]) enet_peer_disconnect(peers_[i], 0);
    peers_[i] = nullptr;
  }
  if (host_) { enet_host_flush(host_); enet_host_destroy(host_); host_ = nullptr; }
  is_host_ = false;
  // nothing of the horizon carries over to the next session
  horizon_peers_ = 0; sent_n_ = 0; sent_last_ts_ = 0; granted_ = ~u64{0}; horizon_sent_ = 0; last_cmd_ts_ = 0;
  recv_n_.fill(0); recv_last_ts_.fill(0); horizon_t_ = 0; horizon_from_ = -1;
}

void LanMp::host_update_player_list() {
  u8 cmd[2 + sizeof(players_)];
  cmd[0] = Cmd_PlayerList; cmd[1] = static_cast<u8>(num_players_);
  std::memcpy(cmd + 2, players_.data(), sizeof(players_));
  enet_host_broadcast(host_, Chan_Cmd, enet_packet_create(cmd, sizeof cmd, ENET_PACKET_FLAG_RELIABLE));
}

void LanMp::process_host_event(ENetEvent& ev) {
  switch (ev.type) {
  case ENET_EVENT_TYPE_CONNECT: {
    if (num_players_ >= max_players_ || num_players_ >= 16) { enet_peer_disconnect(ev.peer, 0); break; }
    int id = 0;
    for (; id < 16; ++id) { if (id >= num_players_) break; if (players_[id].status == PlayerStatus::None) break; }
    if (id >= 16) { enet_peer_disconnect(ev.peer, 0); break; }
    u8 cmd[11];
    cmd[0] = Cmd_ClientInit; put32(cmd + 1, kLanMagic); put32(cmd + 5, kProtocolVersion);
    cmd[9] = static_cast<u8>(id); cmd[10] = static_cast<u8>(max_players_);
    enet_peer_send(ev.peer, Chan_Cmd, enet_packet_create(cmd, 11, ENET_PACKET_FLAG_RELIABLE));
    {
      std::lock_guard<std::mutex> l(players_mutex_);
      players_[id].id = id; players_[id].status = PlayerStatus::Connecting; players_[id].address = ev.peer->address.host;
      ev.peer->data = &players_[id];
      num_players_++;
    }
    peers_[id] = ev.peer;
    no_throttle(ev.peer);
    LAN_LOG("client %d connecting\n", id);
    break;
  }
  case ENET_EVENT_TYPE_DISCONNECT: {
    Player* p = static_cast<Player*>(ev.peer->data);
    if (!p) break;
    const int id = slot_of(p);
    connected_mask_ &= static_cast<u16>(~(1 << id));
    peers_[id] = nullptr;
    horizon_forget(id);
    LAN_LOG("client %d left\n", id);
    p->id = 0; p->status = PlayerStatus::None;
    num_players_--;
    host_update_player_list();
    break;
  }
  case ENET_EVENT_TYPE_RECEIVE: {
    if (ev.packet->dataLength < 1) break;
    const u8* d = ev.packet->data;
    switch (d[0]) {
    case Cmd_PlayerInfo: {
      if (ev.packet->dataLength != 9 + sizeof(Player)) break;
      if (get32(d + 1) != kLanMagic || get32(d + 5) != kProtocolVersion) { enet_peer_disconnect(ev.peer, 0); break; }
      Player p; std::memcpy(&p, d + 9, sizeof p); p.name[31] = '\0';
      Player* mine = static_cast<Player*>(ev.peer->data);
      if (!mine || p.id != slot_of(mine)) { enet_peer_disconnect(ev.peer, 0); break; }
      {
        std::lock_guard<std::mutex> l(players_mutex_);
        p.status = PlayerStatus::Client; p.address = ev.peer->address.host;
        *mine = p;
      }
      LAN_LOG("client %d is \"%s\"\n", p.id, p.name);
      host_update_player_list();
      send_hello(ev.peer);
      // catch up a late joiner that missed the power-on connect broadcast
      if (connected_mask_ & (1 << me_.id)) { const u8 c = Cmd_PlayerConnect; enet_peer_send(ev.peer, Chan_Cmd, enet_packet_create(&c, 1, ENET_PACKET_FLAG_RELIABLE)); }
      break;
    }
    case Cmd_Hello:   // the peer speaks the horizon; it counts only where we do too
      if (horizon_on_ && ev.packet->dataLength == 9 && get32(d + 1) == kHelloMagic)
        if (Player* p = static_cast<Player*>(ev.peer->data)) horizon_peers_ |= static_cast<u16>(1u << slot_of(p));
      break;
    case Cmd_PlayerConnect: if (ev.packet->dataLength == 1) if (Player* p = static_cast<Player*>(ev.peer->data)) { connected_mask_ |= static_cast<u16>(1 << slot_of(p)); LAN_LOG("player %d radio on (mask %04x)\n", slot_of(p), connected_mask_); } break;
    case Cmd_PlayerDisconnect: if (ev.packet->dataLength == 1) if (Player* p = static_cast<Player*>(ev.peer->data)) { connected_mask_ &= static_cast<u16>(~(1 << slot_of(p))); LAN_LOG("player %d radio off (mask %04x)\n", slot_of(p), connected_mask_); } break;
    default: break;
    }
    enet_packet_destroy(ev.packet);
    break;
  }
  default: break;
  }
}

void LanMp::process_client_event(ENetEvent& ev) {
  switch (ev.type) {
  case ENET_EVENT_TYPE_CONNECT: {
    int pid = -1;
    for (int i = 0; i < 16; ++i) {
      if (i == me_.id || players_[i].status != PlayerStatus::Client) continue;
      if (players_[i].address == ev.peer->address.host) { pid = i; break; }
    }
    if (pid < 0) { enet_peer_disconnect(ev.peer, 0); break; }
    if (!peers_[pid]) LAN_LOG("linked with guest %d\n", pid);
    peers_[pid] = ev.peer;
    ev.peer->data = &players_[pid];
    no_throttle(ev.peer);
    send_hello(ev.peer);   // between guests too: a guest can be the DS parent
    if (connected_mask_ & (1 << me_.id)) { const u8 c = Cmd_PlayerConnect; enet_peer_send(ev.peer, Chan_Cmd, enet_packet_create(&c, 1, ENET_PACKET_FLAG_RELIABLE)); }
    break;
  }
  case ENET_EVENT_TYPE_DISCONNECT: {
    Player* p = static_cast<Player*>(ev.peer->data);
    if (!p) break;
    const int id = slot_of(p);
    connected_mask_ &= static_cast<u16>(~(1 << id));
    peers_[id] = nullptr;
    horizon_forget(id);
    { std::lock_guard<std::mutex> l(players_mutex_); p->status = PlayerStatus::Disconnected; }
    break;
  }
  case ENET_EVENT_TYPE_RECEIVE: {
    if (ev.packet->dataLength < 1) break;
    const u8* d = ev.packet->data;
    switch (d[0]) {
    case Cmd_PlayerList: {
      if (ev.packet->dataLength != 2 + sizeof(players_) || d[1] > 16) break;
      {
        std::lock_guard<std::mutex> l(players_mutex_);
        num_players_ = d[1];
        std::memcpy(players_.data(), d + 2, sizeof(players_));
        for (int i = 0; i < 16; ++i) {
          players_[i].name[31] = '\0';
          if (players_[i].status != PlayerStatus::None) players_[i].id = i;   // the host's number is not trusted with our tables
        }
      }
      // clients connect directly to each other; host only introduces them
      for (int i = 0; i < 16; ++i) {
        if (i == me_.id || players_[i].status != PlayerStatus::Client || peers_[i]) continue;
        ENetAddress pa; pa.host = players_[i].address; pa.port = kLanPort;
        enet_host_connect(host_, &pa, 2, 0);
      }
      break;
    }
    case Cmd_Hello:   // the peer speaks the horizon; it counts only where we do too
      if (horizon_on_ && ev.packet->dataLength == 9 && get32(d + 1) == kHelloMagic)
        if (Player* p = static_cast<Player*>(ev.peer->data)) horizon_peers_ |= static_cast<u16>(1u << slot_of(p));
      break;
    case Cmd_PlayerConnect: if (ev.packet->dataLength == 1) if (Player* p = static_cast<Player*>(ev.peer->data)) { connected_mask_ |= static_cast<u16>(1 << slot_of(p)); LAN_LOG("player %d radio on (mask %04x)\n", slot_of(p), connected_mask_); } break;
    case Cmd_PlayerDisconnect: if (ev.packet->dataLength == 1) if (Player* p = static_cast<Player*>(ev.peer->data)) { connected_mask_ &= static_cast<u16>(~(1 << slot_of(p))); LAN_LOG("player %d radio off (mask %04x)\n", slot_of(p), connected_mask_); } break;
    default: break;
    }
    enet_packet_destroy(ev.packet);
    break;
  }
  default: break;
  }
}

void LanMp::process_lan(int type, int wait_ms) {
  if (!host_) return;
  struct WaitClock {
    LanMp& l; int type; std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
    ~WaitClock() { if (type != 2) return; const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count(); l.wait_count_++; l.wait_total_ms_ += ms; if (ms > l.wait_max_ms_) l.wait_max_ms_ = ms; }
  } wait_clock{*this, type};
  u32 time_last = ms_now();
  while (!rx_.empty()) {
    ENetPacket* pkt = rx_.front();
    auto* h = reinterpret_cast<MpPacketHeader*>(pkt->data);
    const u32 packettime = h->magic;   // overwritten with the receive time on arrival
    // Bounds the backlog rather than dropping on real-time lag.
    if (packettime > time_last || time_last - packettime > stale_ms_) { stale_drops_++; rx_.pop(); enet_packet_destroy(pkt); continue; }
    if (type == 2) return;
    if (type == 1) {
      if (h->type == 0) return;
      rx_.pop(); enet_packet_destroy(pkt);
    }
    break;
  }
  int timeout = type != 2 ? 0 : wait_ms >= 0 ? wait_ms : recv_timeout_ms_;
  time_last = ms_now();
  ENetEvent ev;
  // Every MP frame ENet holds is taken, not one a call: while its dispatch queue has frames already read,
  // enet_host_service hands one back and returns without reading the socket, acknowledging or pinging, so a
  // console that polled once a frame behind a backlog left ENet standing until the link timed out. Frames
  // are stamped as they come off, so the stale window still drops what is old. Only the first frame is
  // waited for. (Squirbie's handheld-link-cores patch, "hbguest2".)
  constexpr int kDrainMax = 4096;
  int taken = 0;
  while (enet_host_service(host_, &ev, static_cast<u32>(timeout)) > 0) {
    if (ev.type == ENET_EVENT_TYPE_RECEIVE && ev.channelID == Chan_MP) {
      auto* h = reinterpret_cast<MpPacketHeader*>(ev.packet->data);
      // Everything read from a queued packet later is checked here, once: the
      // sender indexes masks, the length is the payload really carried.
      const bool good = ev.packet->dataLength >= sizeof(MpPacketHeader) && h->magic == kPacketMagic &&
                        h->sender_id < 16 && h->sender_id != static_cast<u32>(me_.id) &&
                        h->length <= ev.packet->dataLength - sizeof(MpPacketHeader);
      if (!good) { enet_packet_destroy(ev.packet); }
      else if ((h->type & 0xFFFF) == kTypeHorizon) {   // a promise, not a frame: never queued
        const bool newer = horizon_on_ && take_horizon(ev.packet->data + sizeof(MpPacketHeader), h->length, h->sender_id);
        enet_packet_destroy(ev.packet);
        if (newer && horizon_wake_) { horizon_woke_ = true; return; }
      }
      else {
        // What a sender's promise counts: its frames to every console (not replies, which go to the MP host alone).
        if ((h->type & 0xFFFF) != 2) { recv_n_[h->sender_id]++; recv_last_ts_[h->sender_id] = h->timestamp; }
        h->magic = ms_now();
        ev.packet->userData = ev.peer;
        rx_.push(ev.packet);
        if ((h->type & 0xFFFF) == 1) cmd_rx_tp_ = std::chrono::steady_clock::now();
        else if ((h->type & 0xFFFF) == 2 && h2r_armed_) {
          h2r_armed_ = false;
          const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - cmd_sent_tp_).count();
          h2r_.n++; h2r_.total_us += us; h2r_.max_us = std::max(h2r_.max_us, us);
        }
        if (++taken >= kDrainMax) return;
        timeout = 0;
        continue;
      }
    } else {
      if (is_host_) process_host_event(ev); else process_client_event(ev);
    }
    if (type == 2 && !taken) {
      const u32 t = ms_now();
      if (t < time_last) return;
      timeout -= static_cast<int>(t - time_last);
      if (timeout <= 0) return;
      time_last = t;
    }
  }
}

u32 LanMp::first_with_room(std::string* name) {
  std::lock_guard<std::mutex> l(sessions_mutex_);
  for (const auto& [ip, s] : sessions_)
    if (s.num_players < s.max_players) { if (name) *name = s.name; return ip; }
  return 0;
}

bool LanMp::scan_join(const std::string& player_name) {
  std::string found_name;
  const u32 found = first_with_room(&found_name);
  end_discovery();
  if (!found) { err_ = "no session heard on the LAN"; return false; }
  char ip[32]; std::snprintf(ip, sizeof ip, "%u.%u.%u.%u", found >> 24, (found >> 16) & 255, (found >> 8) & 255, found & 255);
  LAN_LOG("found \"%s\" at %s\n", found_name.c_str(), ip);
  if (!start_client(player_name, ip)) return false;
  peer_name_ = found_name;
  return true;
}

void LanMp::scan_step() {
  if (!active_) process_discovery();
}

void LanMp::process() {
  if (!active_) return;
  process_discovery();
  process_lan(0);
  if (++frame_count_ >= 60) {
    frame_count_ = 0;
    std::lock_guard<std::mutex> l(players_mutex_);
    for (int i = 0; i < 16; ++i) {
      if (players_[i].status == PlayerStatus::None || i == me_.id || !peers_[i]) continue;
      players_[i].ping = peers_[i]->roundTripTime;
    }
  }
}

// ---- the pause between slices (lan_mp.h; after Squirbie's handheld-link-cores patch, "hbmp") ----
bool LanMp::host_frame_queued() const {
  if (!active_ || rx_.empty()) return false;
  const u32 kind = reinterpret_cast<const MpPacketHeader*>(rx_.front()->data)->type & 0xFFFF;
  return kind == 1 || kind == 3;   // CMD or ACK: only an MP client receives these
}

bool LanMp::idle_wait(double ms) {
  using clock = std::chrono::steady_clock;
  const auto until = clock::now() + std::chrono::duration_cast<clock::duration>(std::chrono::duration<double, std::milli>(ms > 0 ? ms : 0));
  // Not in a session (a join still in flight has an ENet host, and its events are step_join's): a plain sleep.
  if (!host_ || !active_) { std::this_thread::sleep_until(until); return false; }
  for (int n = 0;; ++n) {
    process_lan(0);   // ENet's own traffic and every MP frame that has come, stamped as process() does
    if (host_frame_queued()) return true;
    const auto now = clock::now();
    if (now >= until) return false;
    if (n >= 64) { std::this_thread::sleep_until(until); return false; }   // a flood of other traffic: sleep it out
    const long long left = std::chrono::duration_cast<std::chrono::nanoseconds>(until - now).count();
    timespec ts{static_cast<time_t>(left / 1000000000LL), static_cast<long>(left % 1000000000LL)};
    pollfd p{static_cast<int>(host_->socket), POLLIN, 0};
    if (::ppoll(&p, 1, &ts, nullptr) < 0 && errno != EINTR) { std::this_thread::sleep_until(until); return false; }
  }
}

// ---- the horizon (lan_mp.h) ----
void LanMp::send_hello(ENetPeer* peer) {
  if (!horizon_on_ || !peer) return;
  u8 cmd[9];
  cmd[0] = Cmd_Hello; put32(cmd + 1, kHelloMagic); put32(cmd + 5, 1);
  enet_peer_send(peer, Chan_Cmd, enet_packet_create(cmd, sizeof cmd, ENET_PACKET_FLAG_RELIABLE));
}

void LanMp::horizon_forget(int slot) {
  if (slot < 0 || slot >= 16) return;
  horizon_peers_ &= static_cast<u16>(~(1u << slot));
  recv_n_[slot] = 0; recv_last_ts_[slot] = 0;
  if (horizon_from_ == slot) { horizon_from_ = -1; horizon_t_ = 0; }
}

void LanMp::send_horizon(u64 t) {
  if (!horizon_on_ || !host_ || !horizon_peers_ || !t) return;
  // Our last frame still covers the clients (a CMD's reply window: they wait for our ACK; an ACK's
  // run-ahead), or the last promise is under half a millisecond old: nothing to add.
  if (granted_ == ~u64{0} || t <= granted_ || t < horizon_sent_ + 500) return;
  if (!last_cmd_ts_ || t > last_cmd_ts_ + 100000) return;   // no CMD for 100 ms: no client keeps step with us
  u8 body[24];
  std::memcpy(body, &t, 8); std::memcpy(body + 8, &sent_n_, 8); std::memcpy(body + 16, &sent_last_ts_, 8);
  ENetPacket* pkt = enet_packet_create(nullptr, sizeof(MpPacketHeader) + sizeof body, ENET_PACKET_FLAG_UNSEQUENCED);
  const MpPacketHeader h{kPacketMagic, static_cast<u32>(me_.id), kTypeHorizon, static_cast<u32>(sizeof body), t};
  std::memcpy(pkt->data, &h, sizeof h);
  std::memcpy(pkt->data + sizeof h, body, sizeof body);
  bool sent = false;
  for (int i = 0; i < 16; ++i) {
    if (i == me_.id || !peers_[i] || !(horizon_peers_ & (1u << i)) || !(connected_mask_ & (1 << i))) continue;
    if (enet_peer_send(peers_[i], Chan_MP, pkt) == 0) sent = true;
  }
  if (!sent) { enet_packet_destroy(pkt); return; }
  enet_host_flush(host_);
  horizon_sent_ = t;
  hz_tx_++;
}

// A promise from `sender`: its clock t, the frames it has sent n, the last one's stamp. Kept only when the
// last frame it sent is the last we got from it: everything before is then in, or lost for good (frames go
// out in order). Fewer counted here than it sent were lost on the way, or sent before we joined: count as
// it does.
bool LanMp::take_horizon(const u8* b, u32 len, u32 sender) {
  if (len < 24 || sender >= 16 || !(horizon_peers_ & (1u << sender))) return false;
  u64 t, n, last;
  std::memcpy(&t, b, 8); std::memcpy(&n, b + 8, 8); std::memcpy(&last, b + 16, 8);
  if (recv_last_ts_[sender] != last || recv_n_[sender] > n) return false;   // its frames are still on the way
  recv_n_[sender] = n;
  if (horizon_from_ != static_cast<int>(sender)) { horizon_from_ = static_cast<int>(sender); horizon_t_ = 0; }
  if (t <= horizon_t_) return false;
  horizon_t_ = t;
  return true;
}

u64 LanMp::host_horizon() {
  if (!horizon_on_ || !host_ || last_host_id_ < 0 || last_host_id_ >= 16 || !(horizon_peers_ & (1u << last_host_id_))) return 0;
  process_lan(0);   // what has come: a frame is queued (the core takes it first, as without this), a promise is noted
  if (!rx_.empty() || horizon_from_ != last_host_id_ || !horizon_t_) return 0;
  hz_use_++;
  return horizon_t_;
}

// ---- MpTransport -------------------------------------------------------------
void LanMp::begin() {
  if (!host_) return;
  connected_mask_ |= static_cast<u16>(1 << me_.id);
  LAN_LOG("radio on: telling the session (mask %04x)\n", connected_mask_);
  last_host_id_ = -1; last_host_peer_ = nullptr;
  const u8 cmd = Cmd_PlayerConnect;
  enet_host_broadcast(host_, Chan_Cmd, enet_packet_create(&cmd, 1, ENET_PACKET_FLAG_RELIABLE));
}
void LanMp::end() {
  if (!host_) return;
  connected_mask_ &= static_cast<u16>(~(1 << me_.id));
  LAN_LOG("radio off: telling the session (mask %04x)\n", connected_mask_);
  const u8 cmd = Cmd_PlayerDisconnect;
  enet_host_broadcast(host_, Chan_Cmd, enet_packet_create(&cmd, 1, ENET_PACKET_FLAG_RELIABLE));
}

int LanMp::send_generic(u32 type, const u8* data, int len, u64 timestamp) {
  if (!host_) return 0;
  ENetPacket* pkt = enet_packet_create(nullptr, sizeof(MpPacketHeader) + len, ENET_PACKET_FLAG_UNSEQUENCED);
  MpPacketHeader h{kPacketMagic, static_cast<u32>(me_.id), type, static_cast<u32>(len), timestamp};
  std::memcpy(pkt->data, &h, sizeof h);
  if (len) std::memcpy(pkt->data + sizeof h, data, static_cast<size_t>(len));
  if ((type & 0xFFFF) != 2) {   // what our promises count, and how far this frame lets a client run
    const u32 kind = type & 0xFFFF;
    sent_n_++; sent_last_ts_ = timestamp;
    granted_ = kind == 1 ? ~u64{0} : kind == 3 && len >= 4 ? timestamp + get32(data) : timestamp;
    if (kind == 1) last_cmd_ts_ = timestamp;
  }
  if ((type & 0xFFFF) == 2 && last_host_peer_) enet_peer_send(last_host_peer_, Chan_MP, pkt);
  else {
    // To the consoles whose radio is on, as on the air: one that said its radio is off (or has not said it
    // is on yet) hears nothing. A host whose guest was booting a Download Play child polled it some 1,700
    // times a second with nobody listening, and the flood cost the guest its link (Squirbie, "hbguest2").
    bool sent = false;
    for (int i = 0; i < 16; ++i) {
      if (i == me_.id || !peers_[i] || !(connected_mask_ & (1 << i))) continue;
      if (enet_peer_send(peers_[i], Chan_MP, pkt) == 0) sent = true;
    }
    if (!sent) { unsent_++; enet_packet_destroy(pkt); return len; }
  }
  enet_host_flush(host_);
  return len;
}

int LanMp::recv_generic(u8* data, bool block, u64* timestamp) {
  if (!host_) return 0;
  horizon_wake_ = block && horizon_on_; horizon_woke_ = false;   // a newer promise ends a blocking wait too
  process_lan(block ? 2 : 1);
  horizon_wake_ = false;
  if (rx_.empty()) { if (block && !horizon_woke_) wait_timeouts_++; return 0; }
  ENetPacket* pkt = rx_.front(); rx_.pop();
  auto* h = reinterpret_cast<MpPacketHeader*>(pkt->data);
  u32 len = h->length;
  if (len) {
    if (len > 2048) len = 2048;
    std::memcpy(data, pkt->data + sizeof(MpPacketHeader), len);
    if (h->type == 1) { last_host_id_ = static_cast<int>(h->sender_id); last_host_peer_ = static_cast<ENetPeer*>(pkt->userData); }
  }
  if (h->type == 1) { cmd_take_tp_ = cmd_rx_tp_; cmd_pending_ = true; }
  if (timestamp) *timestamp = h->timestamp;
  enet_packet_destroy(pkt);
  return static_cast<int>(len);
}

int LanMp::send_packet(const u8* data, int len, u64 timestamp) { return send_generic(0, data, len, timestamp); }
int LanMp::recv_packet(u8* data, u64* timestamp) { return recv_generic(data, false, timestamp); }
int LanMp::send_cmd(const u8* data, int len, u64 timestamp) {
  // drop stale queued replies so they aren't mistaken for an answer to this CMD
  std::queue<ENetPacket*> keep;
  while (!rx_.empty()) {
    ENetPacket* pkt = rx_.front(); rx_.pop();
    if ((reinterpret_cast<MpPacketHeader*>(pkt->data)->type & 0xFFFF) == 2) enet_packet_destroy(pkt);
    else keep.push(pkt);
  }
  rx_.swap(keep);
  cmd_sent_tp_ = std::chrono::steady_clock::now(); h2r_armed_ = true;
  return send_generic(1, data, len, timestamp);
}
int LanMp::send_reply(const u8* data, int len, u64 timestamp, u16 aid) {
  if (cmd_pending_) {
    cmd_pending_ = false;
    const double us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - cmd_take_tp_).count();
    cru_.n++; cru_.total_us += us; cru_.max_us = std::max(cru_.max_us, us);
  }
  return send_generic(2 | (u32(aid) << 16), data, len, timestamp);
}
int LanMp::send_ack(const u8* data, int len, u64 timestamp) { return send_generic(3, data, len, timestamp); }
int LanMp::peek_host_packet(u8* data, u64* timestamp) {
  if (!host_) return 0;
  if (last_host_id_ != -1 && !(connected_mask_ & (1 << last_host_id_))) return -1;
  process_lan(0);
  if (rx_.empty()) return 0;
  if (reinterpret_cast<MpPacketHeader*>(rx_.front()->data)->type == 0) return 0;   // regular frame: leave for the client's own poll
  ENetPacket* pkt = rx_.front(); rx_.pop();
  auto* h = reinterpret_cast<MpPacketHeader*>(pkt->data);
  u32 len = h->length;
  if (len) {
    if (len > 2048) len = 2048;
    std::memcpy(data, pkt->data + sizeof(MpPacketHeader), len);
    if (h->type == 1) { last_host_id_ = static_cast<int>(h->sender_id); last_host_peer_ = static_cast<ENetPeer*>(pkt->userData); }
  }
  if (h->type == 1) { cmd_take_tp_ = cmd_rx_tp_; cmd_pending_ = true; }
  if (timestamp) *timestamp = h->timestamp;
  enet_packet_destroy(pkt);
  return static_cast<int>(len);
}

int LanMp::recv_host_packet(u8* data, u64* timestamp) {
  if (last_host_id_ != -1 && !(connected_mask_ & (1 << last_host_id_))) return -1;
  return recv_generic(data, true, timestamp);
}

// One budget of recv_timeout_ms_ for the whole round: a frame that is not a reply awaited does not start the
// wait again, so a peer that keeps sending anything else cannot hold the emulation thread here. A regular
// frame that comes during the wait is the core's to take at its own poll, and goes back to the head of the
// queue; it used to be destroyed. (The round's shape after Squirbie's handheld-link-cores patch, "lanfix".)
u16 LanMp::recv_replies(u8* packets, u64 timestamp, u16 aidmask) {
  if (!host_) return 0;
  u16 ret = 0;
  u16 seen = static_cast<u16>(1 << me_.id);
  if ((seen & connected_mask_) == connected_mask_) return 0;
  const auto t0 = std::chrono::steady_clock::now();
  std::vector<ENetPacket*> keep;
  bool done = false;
  for (int spent = 0;; ) {
    if ((seen & connected_mask_) == connected_mask_) { done = true; break; }   // a peer that left or turned its radio off owes nothing
    const int left = recv_timeout_ms_ - static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());
    if (left <= 0 && ++spent > 32) break;   // past the budget: what has already arrived, no more waiting
    process_lan(2, std::max(left, 0));
    if (rx_.empty()) break;
    ENetPacket* pkt = rx_.front(); rx_.pop();
    auto* h = reinterpret_cast<MpPacketHeader*>(pkt->data);
    const u32 kind = h->type & 0xFFFF;
    if (kind == 0) { keep.push_back(pkt); kept_++; continue; }
    if (kind != 2 || h->timestamp + 32 < timestamp) { enet_packet_destroy(pkt); continue; }   // not a reply, or one to an earlier CMD
    u32 len = h->length;
    if (len) {
      if (len > 1024) len = 1024;
      const u32 aid = h->type >> 16;
      if (aid >= 1 && aid <= 15) { std::memcpy(&packets[(aid - 1) * 1024], pkt->data + sizeof(MpPacketHeader), len); ret |= static_cast<u16>(1 << aid); }
    }
    seen |= static_cast<u16>(1 << h->sender_id);
    enet_packet_destroy(pkt);
    if ((seen & connected_mask_) == connected_mask_ || (ret & aidmask) == aidmask) { done = true; break; }
  }
  if (!keep.empty()) {   // back to the head, in arrival order
    std::queue<ENetPacket*> q;
    for (ENetPacket* p : keep) q.push(p);
    while (!rx_.empty()) { q.push(rx_.front()); rx_.pop(); }
    rx_.swap(q);
  }
  if (!done) wait_timeouts_++;
  return ret;
}

} // namespace ds::net
