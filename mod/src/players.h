// Per-player registry (N-player from the start; max 4).
#pragma once
#include <string>
#include <vector>
#include "ue.h"

namespace players {

constexpr int kMaxPlayers = 4;

struct Player {
    int id = -1;                       // 0 = host, 1..3 = clients (assigned by the host in join order)
    ue::APlayerController* pc = nullptr;
    ue::UNetConnection* conn = nullptr;   // null for the host's own local player
    ue::AActor* pawn = nullptr;
    bool local = false;                // this player is driven by this process
    bool alive = false;
    std::string name;
    std::string version;               // host: the mod version this client reported
    bool versionChecked = false;       // host: compared (or given up on: older builds never report one)
    double firstRxTime = 0;            // host: when its ship was first heard from

    // --- remote ship smoothing state (host side, for a client-driven pawn) ---
    ue::FVector tgtLoc{};
    ue::FQuat   tgtRot{};
    ue::FVector tgtVel{};
    double      tgtTime = 0;           // GFrameCounter-independent seconds when the sample arrived
    bool        hasTarget = false;
    uint64_t    rxPackets = 0;
    double      lastRxTime = 0;
};

// How many may play at once, the host included. Never above kMaxPlayers, the slots there are.
int  Limit();
void SetLimit(int n);
// Host, every tick: hand the limit to the engine, which then turns a surplus joiner away at login ("Server
// full.") before it has a controller or a ship.
void EnforceLimit();
void Reset();
// Host: register a joining controller, assign the next free id. Returns the player.
Player* RegisterController(ue::APlayerController* pc);
// Client side: record our own controller under the id the host assigned us.
Player* RegisterLocalAs(ue::APlayerController* pc, int id);
// Client side: another player's ship, known only by the pawn the host's PT relay named (no controller
// exists here). The slot is dropped again as soon as that pawn goes away.
Player* RegisterRemoteAs(int id, ue::AActor* pawn);
void UnregisterController(ue::APlayerController* pc);
void UnregisterId(int id);
void SetPruneDeparted(bool on);   // free a remote slot as soon as its controller is pending-kill
bool PruneDeparted();
Player* ByController(ue::APlayerController* pc);
Player* ByPawn(ue::AActor* pawn);
Player* ById(int id);
Player* Local();
int Count();
std::vector<Player*> All();
// Refresh pawn pointers / drop dead entries. Call from the game thread each tick. Returns a bitmask of
// the ids whose slot was freed this call, so per-player state elsewhere can be dropped with it.
uint32_t Refresh();
std::string Describe();
// The id this process believes it is (host = 0; client learns it from the host's WELCOME).
int LocalId();
void SetLocalId(int id);
}
