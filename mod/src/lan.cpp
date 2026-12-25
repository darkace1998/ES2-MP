// LAN game discovery.
//
// Joining over Steam has a button (the lobby rows open the invite dialog); joining over a LAN had only the
// console (`connect <ip>`). So a host on an IP listen server broadcasts a small beacon every couple of
// seconds, and any instance that is not in a session collects them; menu.cpp shows what it heard as
// "JOIN ..." rows in the main menu.
//
// Beacon (UDP, port kBeaconPort): ES2COOP1|<nonce>|<game port>|<players>|<max>|<world>|<name>
//   * sent to 255.255.255.255 (other machines) AND to 127.0.0.1 (another instance on this machine --
//     a host does not reliably hear its own broadcast);
//   * the nonce is per process, so an instance ignores its own beacon and a host heard twice (broadcast
//     and loopback) is one entry;
//   * the address to join is the packet's SOURCE address plus the announced port.
// Steam hosts do not beacon: a SteamNetDriver is not reachable by IP.
#include <winsock2.h>
#include <ws2tcpip.h>
#include "lan.h"
#include "coop.h"
#include "players.h"
#include "travel.h"
#include "console.h"
#include "log.h"
#include "ue.h"
#include <windows.h>
#include <map>
#include <algorithm>
#include <cstdio>
#include <cstdlib>

using namespace ue;
using es2coop::Format;

namespace lan {

static constexpr u_short kBeaconPort = 27200;
static constexpr double kBeaconEvery = 2.0;      // s
static constexpr uint64_t kHostTimeoutMs = 7000; // three missed beacons and it is gone

static SOCKET g_sock = INVALID_SOCKET;
static uint32_t g_nonce = 0;
static bool g_enabled = true;
static double g_sendAccum = 0;
static uint64_t g_sent = 0, g_heard = 0;

struct Seen { Host host; uint64_t lastMs = 0, firstMs = 0; bool loopback = false; };
static std::map<uint32_t, Seen> g_seen;          // by the host's nonce

static uint64_t g_retryAtMs = 0;                 // after a failed open: not again before this
static constexpr uint64_t kRetryMs = 30000;

static bool OpenSocket() {
    if (g_sock != INVALID_SOCKET) return true;
    const uint64_t now = GetTickCount64();
    if (now < g_retryAtMs) return false;
    const bool firstTry = g_retryAtMs == 0;          // one log line, not one every half minute
    g_retryAtMs = now + kRetryMs;
    static bool wsaUp = false;                       // refcounted; the console may or may not have started it
    if (!wsaUp) { WSADATA wsa; wsaUp = WSAStartup(MAKEWORD(2, 2), &wsa) == 0; }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) { if (firstTry) LOGF("[lan] socket() failed %d — LAN discovery off, retrying every 30 s", WSAGetLastError()); return false; }
    BOOL one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char*)&one, sizeof one);   // two instances on one machine
    setsockopt(s, SOL_SOCKET, SO_BROADCAST, (const char*)&one, sizeof one);
    sockaddr_in addr{}; addr.sin_family = AF_INET; addr.sin_addr.s_addr = htonl(INADDR_ANY); addr.sin_port = htons(kBeaconPort);
    if (bind(s, (sockaddr*)&addr, sizeof addr) != 0) {
        if (firstTry) LOGF("[lan] bind to udp %d failed (%d) — LAN discovery off, retrying every 30 s", kBeaconPort, WSAGetLastError());
        closesocket(s); return false;
    }
    u_long nb = 1; ioctlsocket(s, FIONBIO, &nb);
    g_sock = s;
    LOGF("[lan] discovery on udp %d (nonce %08X)", kBeaconPort, g_nonce);
    return true;
}

static std::string Clean(std::string s) {
    for (char& c : s) if (c == '|' || c == '\n' || c == '\r') c = '/';
    return s;
}

// Host: announce ourselves while we are an IP listen server.
static void MaybeBeacon(float dt) {
    if (coop::CurrentRole() != coop::Role::Host) { g_sendAccum = kBeaconEvery; return; }   // first beacon right away
    UNetDriver* nd = GetNetDriver(GetWorld());
    if (!nd || GetObjectClassName((UObject*)nd) != "IpNetDriver") return;
    g_sendAccum += dt;
    if (g_sendAccum < kBeaconEvery) return;
    g_sendAccum = 0;
    std::string msg = Format("ES2COOP1|%u|%d|%d|%d|%s|%s", g_nonce, travel::ListenPort(), players::Count(),
                             players::Limit(), Clean(WorldName(GetWorld())).c_str(), Clean(coop::LocalPlayerName()).c_str());
    sockaddr_in to{}; to.sin_family = AF_INET; to.sin_port = htons(kBeaconPort);
    for (u_long ip : {INADDR_BROADCAST, (u_long)INADDR_LOOPBACK}) {
        to.sin_addr.s_addr = htonl(ip);
        sendto(g_sock, msg.data(), (int)msg.size(), 0, (sockaddr*)&to, sizeof to);
    }
    ++g_sent;
}

static void Drain() {
    char buf[512];
    for (;;) {
        sockaddr_in from{}; int fl = sizeof from;
        int n = recvfrom(g_sock, buf, sizeof buf - 1, 0, (sockaddr*)&from, &fl);
        if (n <= 0) break;
        buf[n] = 0;
        unsigned nonce = 0; int port = 0, pl = 0, mx = 0; char world[128] = {0};
        int used = 0;
        if (sscanf(buf, "ES2COOP1|%u|%d|%d|%d|%127[^|]|%n", &nonce, &port, &pl, &mx, world, &used) < 5 || !used) continue;
        if (nonce == g_nonce || port <= 0 || port > 65535) continue;               // our own beacon
        char ip[64] = {0};
        inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
        const bool loop = (ntohl(from.sin_addr.s_addr) >> 24) == 127;
        const uint64_t now = GetTickCount64();
        Seen& s = g_seen[nonce];
        if (!s.firstMs) s.firstMs = now;
        // The loopback copy only exists for a host on this same machine, where it is also the most
        // reliable address; otherwise keep the LAN address the broadcast came from.
        if (s.host.addr.empty() || loop || !s.loopback) {
            s.host.addr = Format("%s:%d", ip, port);
            s.loopback = loop;
        }
        s.host.name = buf + used;
        s.host.world = world;
        s.host.players = pl; s.host.maxPlayers = mx;
        s.lastMs = now;
        ++g_heard;
    }
}

static void Tick(float dt) {
    if (!g_enabled || !OpenSocket()) return;
    MaybeBeacon(dt);
    Drain();
    const uint64_t now = GetTickCount64();
    for (auto it = g_seen.begin(); it != g_seen.end(); )
        it = (now - it->second.lastMs > kHostTimeoutMs) ? g_seen.erase(it) : std::next(it);
}

std::vector<Host> Hosts() {
    std::vector<std::pair<uint64_t, Host>> v;
    for (auto& [nonce, s] : g_seen) v.emplace_back(s.firstMs, s.host);
    std::sort(v.begin(), v.end(), [](const auto& a, const auto& b) { return a.first < b.first; });   // stable rows
    std::vector<Host> out;
    for (auto& [t, h] : v) out.push_back(h);
    return out;
}

bool IsFull(const std::string& addr) {
    for (auto& [nonce, s] : g_seen) if (s.host.addr == addr) return s.host.Full();
    return false;
}

static void CmdLan(const console::Args& a, std::string& out) {
    if (a.size() > 2 && a[1] == "on") g_enabled = a[2] == "1";
    out += Format("lan discovery=%d socket=%s nonce=%08X beaconsSent=%llu heard=%llu\n", (int)g_enabled,
                  g_sock != INVALID_SOCKET ? "open" : "closed", g_nonce, (unsigned long long)g_sent, (unsigned long long)g_heard);
    auto hs = Hosts();
    for (size_t i = 0; i < hs.size(); ++i)
        out += Format("  [%zu] %-22s %s  %d/%d  in %s\n", i, hs[i].addr.c_str(), hs[i].name.c_str(),
                      hs[i].players, hs[i].maxPlayers, hs[i].world.c_str());
    if (hs.empty()) out += "  (no LAN games heard)\n";
}

void Register() {
    console::Register("lan", "lan [on 0/1] - LAN game discovery: beacon state and the games heard", CmdLan);
}
void OnInit() {
    g_nonce = (uint32_t)GetCurrentProcessId() * 2654435761u ^ (uint32_t)GetTickCount64();
    if (!g_nonce) g_nonce = 1;
    console::RegisterTick("lan", Tick);
}
}
