#pragma once
#include <string>
#include <cstdint>

namespace steamp2p {
// Game build 25503461 (UE 5.6.1) ships no USteamNetDriver and no FSocketSubsystemSteam, so there is no
// Steam P2P transport to host or join over: direct IP / LAN only. Identity and presence still work.
constexpr bool kHasTransport = false;
void Register();
void OnInit();
void SetHosting(bool on);

// --- Steam identity / overlay, through steam_api64.dll's flat API ---
uint64_t LocalSteamId();                 // 0 if Steam is unavailable
std::string PersonaName();               // this player's Steam name ("" if unavailable)
std::string FriendName(uint64_t steamId);
// Both take the ADDRESS ("steam.<id>:<port>"); they publish it as the accepting friend's command-line
// argument, adding the "+connect " prefix themselves — Steam appends the string verbatim, so the prefix
// has to be part of it or the invitee's mod never sees a join request.
//
// Opens Steam's invite dialog carrying a connect string, so the friend who accepts is launched
// straight into our session. Falls back to the plain friends list when the dialog is unavailable.
bool OpenInviteOverlay(const std::string& connectString);
// Publishes the same connect string as rich presence, which is what puts "Join Game" on our entry
// in a friend's list. Pass an empty string to clear it.
void SetConnectPresence(const std::string& connectString);
std::string ConnectString();             // "steam.<id>:7777" while hosting, else ""
// A friend's "Join Game" clicked while this game was already running (Steam does not relaunch us, so
// there is no +connect on the command line). Returns the connect string once, then "". Game thread.
std::string TakeJoinRequest();
}
