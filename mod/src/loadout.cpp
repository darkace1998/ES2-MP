// Per-player ship loadout.
//
// ES2 builds a spawned player pawn from ONE piece of state: AESPawn::ShipData (FShipData @ +0x538),
// which AESGameModeBase::SpawnDefaultPawnAtTransform_Implementation fills from
// UInventoryLib::GetCurrentShip() — and that reads the single process-global UPlayerData. On a host,
// every joining client therefore gets the HOST's ship.
//
// Fix: each client serializes its own ship (FShipData -> FShipDataState -> engine text via
// UScriptStruct::ExportText) and ships it to the host. While the host spawns that client's pawn we
// substitute GetCurrentShip()'s return value with their ship, so ShipData *and* everything downstream
// of it (StaticRestoreState of the saved component state, weapon spawning, colours, decals) all use
// the client's own data — no post-hoc patching.
//
// ABI note (verified by disassembly): MSVC x64 returns large structs through a hidden pointer. For a
// static/free function it is the first argument, (sret, ...); for a MEMBER function `this` stays in RCX
// and the sret pointer follows it, (this, sret, ...) — see FShipData::GetShipDataState below.
// GetCurrentShip is static, so it is simply (sret).
#include "ship_text.h"
#include "loadout.h"
#include "text_chunks.h"
#include "coop.h"
#include "players.h"
#include "console.h"
#include "log.h"
#include "hooks.h"
#include <windows.h>
#include <map>
#include <vector>
#include <cstdlib>

using namespace ue;
using es2coop::Format;

namespace loadout {

// ---------------------------------------------------------------- engine bindings
using Fn_GetCurrentShip   = void* (*)(void* sretShipData);                       // static, returns FShipData
using Fn_GetShipDataState = void* (*)(void* thisShipData, void* sretState);      // member: RCX=this, RDX=sret (verified at call site 06058a48)
using Fn_CreateShipDataFromState = void* (*)(void* sretShipData, void* state);   // static, returns FShipData
using Fn_StaticStruct     = UObject* (*)();
using Fn_InitializeStruct = void (*)(UObject* scriptStruct, void* dest, int arrayDim);
using Fn_DestroyStruct    = void (*)(UObject* scriptStruct, void* dest, int arrayDim);
using Fn_ExportText       = void (*)(UObject* scriptStruct, FString* out, const void* value, const void* defaults, UObject* owner, int portFlags, UObject* exportRootScope, bool allowNativeOverride);
using Fn_ImportText       = const wchar_t* (*)(UObject* scriptStruct, const wchar_t* buffer, void* value, UObject* owner, int portFlags, void* errorText, const FString* structName, bool allowNativeOverride);
using Fn_Void             = void (*)();
using Fn_ShipDataAssign   = void* (*)(void* dstShipData, const void* srcShipData);
using Fn_UpdateShipModules= void (*)(AActor* pawn, bool respawnWeapons);
using Fn_ReinitShip       = void (*)();
using Fn_PawnVoid         = void (*)(AActor* pawn);
using Fn_CreateWeaponInfo = void (*)(UObject* item, void* outWeaponInfo);
using Fn_SpawnWeapons     = void (*)(UObject* weaponComponent);
using Fn_EquipWeapon      = void (*)(UObject* weaponComponent, int slot, bool a, bool b, bool c);
using Fn_WeaponInfoCtor   = void* (*)(void* weaponInfo);

static Fn_GetCurrentShip o_GetCurrentShip = nullptr;

// FShipData is 976 bytes, FShipDataState is 1592 — both taken from the PDB.
static constexpr size_t kShipDataSize = es2off::FShipData::__size;
static constexpr size_t kShipDataStateSize = 1592;
static_assert(kShipDataSize == 976, "FShipData size changed — re-check every raw-buffer use in this file");

static UObject* ShipDataStateStruct() { return Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FShipDataState_StaticStruct)(); }
static void InitStruct(UObject* ss, void* p) { Rva<std::remove_pointer_t<Fn_InitializeStruct>>(es2rva::UScriptStruct_InitializeStruct)(ss, p, 1); }
static void DestroyStructAt(UObject* ss, void* p) { Rva<std::remove_pointer_t<Fn_DestroyStruct>>(es2rva::UScriptStruct_DestroyStruct)(ss, p, 1); }

// ---------------------------------------------------------------- state
static std::map<int, std::string> g_stash;        // host: playerId -> serialized ship
static int g_substituting = -1;                   // host: player whose ship replaces GetCurrentShip()
static std::vector<uint8_t> g_subState;           // host: constructed FShipDataState for that player
static bool g_enabled = true;
static uint64_t g_subCalls = 0;
// UInventory::CreateShipDataFromState itself calls back into UInventoryLib::GetCurrentShip (it consults
// the local UPlayerData while rebuilding an inventory). Without this guard our hook re-enters it forever
// and the process dies with "Maximum number of UObjects exceeded".
static bool g_inMaterialise = false;
// Only the call made from inside AESGameModeBase::SpawnDefaultPawnAtTransform_Implementation is the one
// that becomes AESPawn::ShipData. The same function (and unrelated HUD/inventory code) calls
// GetCurrentShip hundreds of times per spawn; substituting them all rebuilds an entire inventory each
// time and exhausts the UObject array. Filter on the return address, and cap it.
static constexpr uint32_t kSpawnFnLo = es2rva::AESGameModeBase_SpawnDefaultPawnAtTransform_Implementation, kSpawnFnHi = 0x6049EE7;   // [start, end) of that function
static_assert(kSpawnFnLo == 0x60476C0, "SpawnDefaultPawnAtTransform moved — re-derive kSpawnFnHi (the function's end) from the PDB");
static constexpr uint64_t kMaxSubstitutions = 4;

// client-side send state (the blob is far larger than one reliable RPC, so it is chunked)
static std::vector<std::string> g_sendChunks;
static size_t g_sendNext = 0;                     // index of the next chunk to go out
// The host answers a complete ship with SDOK. Without one the player flies a placeholder built from the
// HOST's ship and nothing on either side says so, so an unanswered ship is sent again.
static bool g_awaitAck = false;
static double g_ackWait = 0;
static int g_resends = 0;
static constexpr double kAckTimeout = 10.0;
static constexpr int kMaxResends = 3;
static constexpr size_t kChunk = 480;             // conservative: stays well inside one reliable bunch
static bool g_sentThisSession = false;
static std::string g_sentShip;                    // the ship as last sent, to tell whether it changed since
static std::string g_tweakFrom, g_tweakTo;   // provenance test: rewrite the blob before sending

// host-side receive state
struct ShipReceive { std::string text; int next = 0; };   // next = the piece expected; -1 = refused, wait for a new ship
static std::map<int, ShipReceive> g_recvBuf;
static constexpr size_t kMaxShipText = 512 * 1024;       // real ships are 15-25 KB
// host-side respawn scheduling: a client's ship blob only arrives after its pawn was already spawned,
// so once it lands we rebuild that player's pawn with the substitution armed.
struct Respawn { double at = 0; bool armed = false; int tries = 0; bool refit = false; };   // refit: same place, same condition
static std::map<int, Respawn> g_respawn;
static std::map<int, bool> g_applied;
// Who the stash in each slot belongs to (see OnPlayerJoined).
static std::map<int, std::string> g_stashOwner;
// Set by EndSubstitution: did the spawn that just finished actually take the substitute ship?
static bool g_lastSpawnSubstituted = false;
static constexpr int kRespawnTries = 20;          // ~10 s of retries before a respawn attempt is dropped
// The client's own hull/armour condition, parsed out of its blob (see ApplyClientCondition).
struct Condition { float health = -1.f, armor = -1.f; };
static std::map<int, Condition> g_condition;
// Off by default: a joiner arrives in the condition its OWN save says, damage included. Turn it on
// (`shipdata repairjoin 1` on the host) to hand every joining player a repaired hull instead -- useful
// when the saves involved are parked at near-zero hull and a session would start one hit from death.
static bool g_repairOnJoin = false;
static double g_hostNow = 0;

// ---------------------------------------------------------------- export / import
// The source of truth for "my ship" is the player's OWN UPlayerData, not the pawn: on a client the pawn
// arrives through the actor channel and its FShipData (which ES2 never replicates) is empty.
// UInventoryLib::GetCurrentShip() reads this process's UPlayerData, i.e. exactly this player's ship.
bool ExportLocalShip(std::string& out, std::string& err) {
    UObject* ss = ShipDataStateStruct();
    UObject* sd = Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FShipData_StaticStruct)();
    if (!ss || !sd) { err = "StaticStruct() null"; return false; }

    // Both calls CONSTRUCT into their sret buffer, so the buffers must be raw (not pre-initialised),
    // and we own the results.
    std::vector<uint8_t> ship(kShipDataSize + 32, 0);
    void* shipData = ship.data();
    if (o_GetCurrentShip) o_GetCurrentShip(shipData);
    else Rva<std::remove_pointer_t<Fn_GetCurrentShip>>(es2rva::UInventoryLib_GetCurrentShip)(shipData);

    std::vector<uint8_t> state(kShipDataStateSize + 32, 0);
    void* sp = state.data();
    Rva<std::remove_pointer_t<Fn_GetShipDataState>>(es2rva::FShipData_GetShipDataState)(shipData, sp);

    FString text;
    Rva<std::remove_pointer_t<Fn_ExportText>>(es2rva::UScriptStruct_ExportText)(ss, &text, sp, nullptr, nullptr, 0, nullptr, true);
    out = text.ToUtf8();
    DestroyStructAt(ss, sp);
    DestroyStructAt(sd, shipData);
    if (out.empty()) { err = "ExportText produced nothing"; return false; }
    return true;
}

// Host: parse a client's text blob into a constructed FShipDataState we keep for the whole spawn.
static bool ImportState(const std::string& text, std::vector<uint8_t>& outState, std::string& err) {
    UObject* ss = ShipDataStateStruct();
    if (!ss) { err = "no FShipDataState struct"; return false; }
    outState.assign(kShipDataStateSize + 32, 0);
    void* sp = outState.data();
    InitStruct(ss, sp);                                  // ImportText needs a CONSTRUCTED target
    std::wstring w = es2coop::Utf8ToWide(text);
    FString name(std::string("ShipDataState"));
    const wchar_t* rest = Rva<std::remove_pointer_t<Fn_ImportText>>(es2rva::UScriptStruct_ImportText)(
        ss, w.c_str(), sp, nullptr, 0, nullptr, &name, true);
    if (!rest) { DestroyStructAt(ss, sp); outState.clear(); err = "ImportText failed"; return false; }
    return true;
}

// ---------------------------------------------------------------- GetCurrentShip substitution
static void* H_GetCurrentShip(void* sret) {
    uintptr_t retRva = reinterpret_cast<uintptr_t>(__builtin_return_address(0)) - g_base;   // clang/zig equivalent of MSVC _ReturnAddress()
    bool fromSpawner = retRva >= kSpawnFnLo && retRva < kSpawnFnHi;
    if (g_substituting >= 0 && !g_subState.empty() && !g_inMaterialise && fromSpawner && g_subCalls < kMaxSubstitutions) {
        // Build a FRESH FShipData for every call: the caller destroys whatever it receives, and the
        // spawner calls GetCurrentShip from more than one site, so a shared buffer would be double-freed.
        g_inMaterialise = true;
        Rva<std::remove_pointer_t<Fn_CreateShipDataFromState>>(es2rva::UInventory_CreateShipDataFromState)(sret, g_subState.data());
        g_inMaterialise = false;
        ++g_subCalls;
        LOGF("[loadout] substituted GetCurrentShip() for player %d (call %llu, ret +0x%llX)",
             g_substituting, (unsigned long long)g_subCalls, (unsigned long long)retRva);
        return sret;
    }
    return o_GetCurrentShip(sret);
}

bool HasStash(int playerId) { return g_stash.count(playerId) != 0; }

bool BeginSubstitution(int playerId) {
    if (!g_enabled) return false;
    auto it = g_stash.find(playerId);
    if (it == g_stash.end()) return false;
    std::string err;
    if (!ImportState(it->second, g_subState, err)) {
        LOGF("[loadout] player %d: could not import ship state (%s)", playerId, err.c_str());
        return false;
    }
    g_substituting = playerId;
    g_subCalls = 0;
    g_lastSpawnSubstituted = false;
    LOGF("[loadout] player %d: ship state imported, substituting for this spawn", playerId);
    return true;
}
void EndSubstitution() {
    if (!g_subState.empty()) {
        UObject* ss = ShipDataStateStruct();
        if (ss) DestroyStructAt(ss, g_subState.data());
        g_subState.clear();
    }
    if (g_substituting >= 0) LOGF("[loadout] substitution for player %d ended after %llu call(s)", g_substituting, (unsigned long long)g_subCalls);
    g_lastSpawnSubstituted = g_subCalls > 0;
    g_substituting = -1;
}

// The exported FShipDataState carries the client's own ship condition as `Health=` (hull ratio) and
// `ArmorRatio=`, but the spawn does not use them: a joining client's ship comes up with the HOST's saved
// condition instead. Verified by provenance -- a blob rewritten to `Health=1.000000` still produced 0.01
// on the host, which is the host's own UPlayerData value, and changing the host's LIVE hull to 0.6 did
// not move it either. So a joiner's bars read whatever the host's saved ship was (near-zero here), and
// the first thing that ever corrects them is dying, because respawn restores to full. Keep the client's
// numbers when we stash the blob so the pawn we spawn for them can be set to their own condition.
static UObject* ComponentOfClass(AActor* pawn, const char* clsName) {
    UClass* want = FindClass(clsName);
    if (!want || !pawn) return nullptr;
    for (auto& pr : GetProperties((UStruct*)GetClass((UObject*)pawn), true)) {
        if (pr.TypeName != "ObjectProperty") continue;
        UObject* v = UE_FIELD(UObject*, pawn, pr.Offset);
        if (v && IsValidObject(v) && IsA(v, want)) return v;
    }
    return nullptr;
}

static float ParseRatio(const std::string& text, const char* key) {
    size_t at = text.find(key);
    if (at == std::string::npos) return -1.f;
    float v = (float)atof(text.c_str() + at + strlen(key));
    return (v >= 0.f && v <= 1.f) ? v : -1.f;
}

// A player that logs in again must have its ship applied again. `g_applied` is what stops the host
// re-substituting on every blob, but it is keyed by player id, and a rejoin reuses the id: after a dock
// (which is a disconnect and a reconnect, see travel.cpp) the flag was still set from the first join, so
// no substitution respawn was armed and the client kept flying the placeholder the host had built from
// its OWN UPlayerData -- the host's ship model, the host's stats, a near-empty shield. Being destroyed
// was the only way out, because that respawn spawns through the substitution again.
// ---------------------------------------------------------------- the local ship's speed
//
// A second player's pawn initialising resets three of OUR movement stats: MaxSpeedBackward,
// MaxSpeedStrafe and MaxSpeedHover (measured 7650 -> 4500 on a Sentinel, host and client alike -- ES2
// treats "the player's ship" as a singleton). MaxSpeedForward is item-driven and survives, which is why
// reversing, strafing and hovering go wrong while forward flight looks right, and why the OTHER player
// looks permanently in cruise: they are simply at the correct speed.
//
// ES2 derives those three from forward speed in exactly one place,
// UShipMovementComponent::SetStrafeHoverBackwardFromForwardSpeed (0x19F34C8):
//     unless bAllowOnlyForwardBoost:  Backward = Strafe = Hover =
//         MaxSpeedForward.AttributeValueFromItem->Value.CurrentValue * StrafeHoverBackwardSpeedFactor
// so the right value is always computable. The first version of this guard remembered the HIGHEST value
// it had seen and restored that instead -- which locked in transient values: a ship arriving from a jump
// starts at 35000 (cruise_speed boosted during the jump-in) and vanilla settles to 4500 some 15-20 s
// later, but the guard put 35000 back for the rest of the session. Now: when our stats disagree with the
// formula, run ES2's own function on our component. It follows every legitimate change (jump-in, cruise,
// refits, buffs) because it reads the same inputs ES2 does.
static uint64_t g_speedRestored = 0;
static double g_speedCheckAt = 0;
static float g_speedExpected = -1.f;          // for `shipdata stash`

static UObject* ShipMovementOf(AActor* pawn) {
    if (!pawn || !IsValidObject((UObject*)pawn)) return nullptr;
    UObject* c = UE_FIELD(UObject*, pawn, es2off::AESPawn::ShipMovement);
    return (c && IsValidObject(c)) ? c : nullptr;
}

// What SetStrafeHoverBackwardFromForwardSpeed would write right now, or -1 when it would not run (or
// its inputs are mid-update -- then we leave it to ES2 rather than act on a stale CurrentValue).
static float ExpectedSideSpeed(UObject* mv) {
    if (UE_FIELD(bool, mv, es2off::UShipMovementComponent::bAllowOnlyForwardBoost)) return -1.f;
    UObject* attr = UE_FIELD(UObject*, mv, es2off::UShipMovementComponent::MaxSpeedForward + es2off::FAttributeAccess::AttributeValueFromItem);
    if (!attr || !IsValidObject(attr)) return -1.f;
    const char* value = reinterpret_cast<const char*>(attr) + es2off::UItemAttribute::Value;
    if (UE_FIELDC(bool, value, es2off::FBuffableFloat::bIsDirty)) return -1.f;
    return UE_FIELDC(float, value, es2off::FBuffableFloat::CurrentValue) *
           UE_FIELD(float, mv, es2off::UShipMovementComponent::StrafeHoverBackwardSpeedFactor);
}

void LocalShipSpeedTick() {
    players::Player* me = players::Local();
    UObject* mv = me ? ShipMovementOf(me->pawn) : nullptr;
    if (!mv) return;
    const float want = ExpectedSideSpeed(mv);
    g_speedExpected = want;
    if (want <= 0.f) return;
    static const uint32_t kFields[3] = {es2off::UShipMovementComponent::MaxSpeedBackward,
                                        es2off::UShipMovementComponent::MaxSpeedStrafe,
                                        es2off::UShipMovementComponent::MaxSpeedHover};
    bool wrong = false;
    for (uint32_t off : kFields)
        if (fabsf(UE_FIELD(float, mv, off + es2off::FBuffableFloat::BaseValue) - want) > 1.f) wrong = true;
    if (!wrong) return;
    LOGF("[loadout] our side/back/hover speed is %.0f, ES2's own formula says %.0f -- recomputing",
         UE_FIELD(float, mv, es2off::UShipMovementComponent::MaxSpeedBackward + es2off::FBuffableFloat::BaseValue), want);
    using Fn_CompVoid = void (*)(UObject*);
    Rva<std::remove_pointer_t<Fn_CompVoid>>(es2rva::UShipMovementComponent_SetStrafeHoverBackwardFromForwardSpeed)(mv);
    ++g_speedRestored;
}

// ...and the reason a ship can be stuck FAST in the first place. Arriving from a jump puts the ship in
// cruise mode (UJumpDriveComponent::CruiseModeModifiers: 6 speed modifiers, cruise_speed 9000 -> 70000,
// so 35000 sideways) until ES2 ends it some 15-20 s later. Those modifiers live on the ship's item
// attributes, which belong to the process-wide UPlayerData and outlive the pawn; only the jump drive that
// added them holds their handles. Tear the world down inside that window -- a client connecting right
// after loading a save, the reconnect travel, a respawn -- and nobody ever removes them: measured, a client
// that connected mid-arrival flew the whole session at cruise speed (MaxSpeedBackward 35000 vs vanilla
// 4500). So a player ship leaving play while still in cruise mode leaves cruise through ES2's own
// SetCruiseMode(false) first, which removes the modifiers by their handles.
static bool LooksLikeOurShip(AActor* pawn);
using Fn_PawnEndPlay = void (*)(AActor* pawn, int reason);   // EEndPlayReason::Type, forwarded whole
static Fn_PawnEndPlay o_PawnEndPlay = nullptr;
static uint64_t g_cruiseLeftAtEndPlay = 0;
static void H_PawnEndPlay(AActor* pawn, int reason) {
    if (pawn && LooksLikeOurShip(pawn)) {
        UObject* jd = UE_FIELD(UObject*, pawn, es2off::AESPawn::JumpDrive);
        if (jd && IsValidObject(jd) && UE_FIELD(bool, jd, es2off::UJumpDriveComponent::bIsInCruiseMode)) {
            using Fn_SetCruise = void (*)(UObject*, bool);
            Rva<std::remove_pointer_t<Fn_SetCruise>>(es2rva::UJumpDriveComponent_SetCruiseMode)(jd, false);
            ++g_cruiseLeftAtEndPlay;
            LOGF("[loadout] %s left play in cruise mode (reason %d) -- ended cruise so its speed modifiers go with it",
                 GetName((UObject*)pawn).c_str(), reason);
        }
    }
    o_PawnEndPlay(pawn, reason);
}

static void ForgetShown(int playerId);
void OnPlayerJoined(int playerId, const std::string& identity) {
    g_applied.erase(playerId);
    g_respawn.erase(playerId);
    g_recvBuf.erase(playerId);
    ForgetShown(playerId);
    // The stash is kept across a rejoin on purpose (docking is a disconnect + reconnect and the ship has
    // not changed), but a slot is also what the NEXT player to join gets: with the previous occupant's
    // blob still in it, they spawned in that player's ship until their own arrived -- or for good, if it
    // never did. So the stash belongs to an identity, not a slot.
    auto owner = g_stashOwner.find(playerId);
    const bool sameOwner = owner != g_stashOwner.end() && !identity.empty() && owner->second == identity;
    if (!sameOwner && g_stash.count(playerId)) {
        LOGF("[loadout] player %d: slot reused by a different player (%s) — dropping the previous occupant's ship",
             playerId, identity.empty() ? "unknown identity" : identity.c_str());
        g_stash.erase(playerId);
        g_condition.erase(playerId);
    }
    if (!identity.empty()) g_stashOwner[playerId] = identity;
    LOGF("[loadout] player %d (re)joined — their ship will be applied again", playerId);
}

void StashForPlayer(int playerId, const std::string& text) {
    g_condition[playerId] = Condition{ParseRatio(text, "Health="), ParseRatio(text, "ArmorRatio=")};
    LOGF("[loadout] player %d ship condition: hull=%.3f armor=%.3f",
         playerId, g_condition[playerId].health, g_condition[playerId].armor);
    g_stash[playerId] = text;
    LOGF("[loadout] stashed ship for player %d (%zu chars)", playerId, text.size());
}

// ---------------------------------------------------------------- client-local ship
//
// AESPawn::ShipData does not replicate. The host builds the client's server-side pawn correctly (that is
// what the loadout substitution is for), but the client's LOCAL copy of its own ship arrives through the
// actor channel with a default, empty FShipData — no weapons, no modules, nothing for the equipment UI
// to show. The client already owns the right data in its own UPlayerData, so materialising it locally
// costs nothing and is purely cosmetic/local: it is what makes the client able to see its guns fire and
// to open its ship/equipment screens.
static uint64_t g_localApplied = 0;
static bool g_autoLocalShip = true;
static Fn_PawnVoid o_BeginPlay = nullptr;
static Fn_PawnVoid o_PostInitComponents = nullptr;
static uint64_t g_preBeginPlay = 0, g_prePostInit = 0;

// Copy this machine's own current ship into a pawn's FShipData. Returns false if we have no ship.
static bool CopyOwnShipInto(AActor* pawn) {
    UObject* sdStruct = Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FShipData_StaticStruct)();
    if (!sdStruct || !pawn) return false;
    std::vector<uint8_t> ship(kShipDataSize + 32, 0);
    void* tmp = ship.data();
    if (o_GetCurrentShip) o_GetCurrentShip(tmp);
    else Rva<std::remove_pointer_t<Fn_GetCurrentShip>>(es2rva::UInventoryLib_GetCurrentShip)(tmp);
    bool ok = UE_FIELD(UObject*, tmp, es2off::FShipData::ShipItemInstance) != nullptr;
    if (ok) {
        void* dst = reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData;
        Rva<std::remove_pointer_t<Fn_ShipDataAssign>>(es2rva::FShipData_Assign)(dst, tmp);
    }
    DestroyStructAt(sdStruct, tmp);
    return ok;
}

// Is this (client-side) pawn our own ship? At PostInitializeComponents time there is no controller yet
// and the net role is not settled, so use the class's own flag: AESPawn::bIsPlayerPawn is set on the
// player-ship Blueprint and false for every NPC ship.
static bool LooksLikeOurShip(AActor* pawn) {
    if (!pawn) return false;
    UClass* esPawn = FindClass("/Script/ES2.ESPawn");
    if (!esPawn || !IsA((UObject*)pawn, esPawn)) return false;
    return UE_FIELD(bool, pawn, es2off::AESPawn::bIsPlayerPawn);
}

// THE fix for "the client cannot shoot / cannot equip".
//
// ES2 never replicates AESPawn::ShipData, so a client's own ship arrives empty. The build that turns
// ShipData into weapons, devices and consumables is NOT authority-gated — it is
// UWeaponComponent::InitializeComponent (and UDeviceComponent::Init, UConsumableComponent::InitializeComponent),
// each gated only on `Owner->ShipData.Inventory != null` — no authority check is involved anywhere.
//
// Ordering matters and is easy to get wrong. AActor::PostActorConstruction (0x1715E08) runs:
//     PreInitializeComponents   (vtable +0x540)
//     AActor::InitializeComponents()      <-- every component's InitializeComponent runs HERE
//     PostInitializeComponents  (vtable +0x548)
// so filling ShipData "before PostInitializeComponents" is still ONE STEP TOO LATE: the device and
// consumable components have already looked at a null Inventory and left their slot arrays empty.
// Weapons only appeared to work because the mod rebuilds those explicitly (ClientBuildWeaponsTick).
// H_PreInitComponents below is the earliest point that fixes all three through the vanilla path;
// this PostInit hook stays as a backstop and no-ops once ShipItemInstance is set.
// INSTRUMENTATION for an open question. LooksLikeOurShip is a class-flag test, and at PreInitialize
// time nothing distinguishes our own incoming pawn from ANOTHER player's replicated pawn (both are
// remote-owned SimulatedProxy at that point; ours only becomes AutonomousProxy on possession). So the
// fill above may also be putting this client's ship into the host's remote pawn -- which would run
// ES2's singleton "player ship" init on it, the very mechanism docs/NOTES.md blames for the speed-stat
// theft. Not changed blind: filling the wrong pawn is a hypothesis, breaking our own would be certain.
// Every pawn we fill is remembered, and BeginPlay (where the role IS known) counts the ones that turned
// out not to be ours: `shipdata local` -> remoteFilled. A non-zero count confirms it.
static std::vector<AActor*> g_filledPawns;
static uint64_t g_remoteFilled = 0;
static void NoteFilled(AActor* pawn) { if (g_filledPawns.size() < 64) g_filledPawns.push_back(pawn); }

static void H_PostInitComponents(AActor* pawn) {
    if (pawn && coop::CurrentRole() == coop::Role::Client && g_autoLocalShip && LooksLikeOurShip(pawn)) {
        void* sd = reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData;
        if (UE_FIELD(UObject*, sd, es2off::FShipData::ShipItemInstance) == nullptr && CopyOwnShipInto(pawn)) {
            ++g_prePostInit;
            NoteFilled(pawn);
            LOGF("[loadout] filled our own ShipData on %s before PostInitializeComponents", GetName((UObject*)pawn).c_str());
        }
    }
    o_PostInitComponents(pawn);
}

// The real fix for devices and consumables: fill ShipData before AActor::InitializeComponents runs,
// so UDeviceComponent::Init and UConsumableComponent::InitializeComponent see a populated Inventory
// and build their slot arrays the vanilla way.
static Fn_PawnVoid o_PreInitComponents = nullptr;
static uint64_t g_prePreInit = 0;
static void H_PreInitComponents(AActor* pawn) {
    if (pawn && coop::CurrentRole() == coop::Role::Client && g_autoLocalShip && LooksLikeOurShip(pawn)) {
        void* sd = reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData;
        if (UE_FIELD(UObject*, sd, es2off::FShipData::ShipItemInstance) == nullptr && CopyOwnShipInto(pawn)) {
            ++g_prePreInit;
            NoteFilled(pawn);
            LOGF("[loadout] filled our own ShipData on %s before PreInitializeComponents", GetName((UObject*)pawn).c_str());
        }
    }
    o_PreInitComponents(pawn);
}

// Kept as a late backstop for pawns that somehow slipped past the above (e.g. a pawn that existed before
// the mod decided we were a client).
static void H_BeginPlay(AActor* pawn) {
    if (pawn && coop::CurrentRole() == coop::Role::Client && g_autoLocalShip) {
        uint8_t role = UE_FIELD(uint8_t, pawn, es2off::AActor::Role);
        void* sd = reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData;
        bool empty = UE_FIELD(UObject*, sd, es2off::FShipData::ShipItemInstance) == nullptr;
        for (auto it = g_filledPawns.begin(); it != g_filledPawns.end(); ++it) {
            if (*it != pawn) continue;
            g_filledPawns.erase(it);
            if (role != 2) {
                ++g_remoteFilled;
                LOGF("[loadout] NOTE: %s was filled with OUR ship but is role %d (not our own pawn) — see `shipdata local` remoteFilled",
                     GetName((UObject*)pawn).c_str(), (int)role);
            }
            break;
        }
        if (role == 2 /*ROLE_AutonomousProxy = our own ship*/ && empty) {
            if (CopyOwnShipInto(pawn)) {
                ++g_preBeginPlay;
                LOGF("[loadout] filled our own ShipData on %s before BeginPlay", GetName((UObject*)pawn).c_str());
            }
        }
    }
    o_BeginPlay(pawn);
}

static bool LocalShipIsEmpty(AActor* pawn) {
    if (!pawn) return false;
    void* sd = reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData;
    return UE_FIELD(UObject*, sd, es2off::FShipData::ShipItemInstance) == nullptr;
}

bool ApplyOwnShipLocally(AActor* pawn, std::string& err) {
    if (!pawn || !IsValidObject((UObject*)pawn)) { err = "no pawn"; return false; }
    UObject* sdStruct = Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FShipData_StaticStruct)();
    if (!sdStruct) { err = "no FShipData struct"; return false; }

    std::vector<uint8_t> ship(kShipDataSize + 32, 0);
    void* tmp = ship.data();
    if (o_GetCurrentShip) o_GetCurrentShip(tmp);                       // constructs into tmp; we own it
    else Rva<std::remove_pointer_t<Fn_GetCurrentShip>>(es2rva::UInventoryLib_GetCurrentShip)(tmp);

    if (UE_FIELD(UObject*, tmp, es2off::FShipData::ShipItemInstance) == nullptr) {
        DestroyStructAt(sdStruct, tmp);
        err = "this machine's UPlayerData has no current ship";
        return false;
    }
    void* dst = reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData;
    Rva<std::remove_pointer_t<Fn_ShipDataAssign>>(es2rva::FShipData_Assign)(dst, tmp);   // deep copy
    DestroyStructAt(sdStruct, tmp);

    // ...and make the pawn actually build itself from it. UpdateShipModules(true) rebuilds the modules
    // and respawns the weapon ACTORS, but the weapon SLOTS (FWeaponInfo::WeaponItem) are filled from the
    // ship's inventory by ReinitShipAfterPotentialChanges, which resolves the local UPlayerData and
    // GetPlayerPawn(0) — on a client that is exactly this pawn.
    Rva<std::remove_pointer_t<Fn_UpdateShipModules>>(es2rva::AESPawn_UpdateShipModules)(pawn, true);
    Rva<std::remove_pointer_t<Fn_ReinitShip>>(es2rva::UInventoryLib_ReinitShipAfterPotentialChanges)();
    Rva<std::remove_pointer_t<Fn_UpdateShipModules>>(es2rva::AESPawn_UpdateShipModules)(pawn, true);
    ++g_localApplied;
    LOGF("[loadout] materialised our own ship on the local pawn %s", GetName((UObject*)pawn).c_str());
    return true;
}

// The vanilla "build my ship from ShipData" path is authority-gated, so on a client nothing fills
// UWeaponComponent::WeaponSlots. Do it explicitly from the ship's own inventory: each slot's FWeaponInfo
// is built from the corresponding UItem, then the component spawns the weapon actors.
static constexpr size_t kWeaponInfoSize = es2off::FWeaponInfo::__size;    // sizeof(FWeaponInfo), from the PDB
struct RawPtrArray { UObject** Data; int32_t Num; int32_t Max; };

int BuildWeaponsLocally(AActor* pawn, std::string& log) {
    if (!pawn || !IsValidObject((UObject*)pawn)) { log += "no pawn\n"; return 0; }
    UObject* inv = UE_FIELD(UObject*, reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData, es2off::FShipData::Inventory);
    if (!inv || !IsValidObject(inv)) { log += "pawn has no ship inventory\n"; return 0; }

    struct Slot { const char* prop; uint32_t invOff; } kinds[2] = {
        {"PrimaryWeapons",   es2off::UInventory::PrimaryWeapons},
        {"SecondaryWeapons", es2off::UInventory::SecondaryWeapons},
    };
    int filled = 0;
    for (auto& k : kinds) {
        UObject* wc = nullptr;
        for (auto& p : GetProperties((UStruct*)GetClass((UObject*)pawn), true))
            if (p.Name == k.prop) { wc = UE_FIELD(UObject*, pawn, p.Offset); break; }
        if (!wc || !IsValidObject(wc)) { log += Format("%s: no component\n", k.prop); continue; }

        RawPtrArray& items = UE_FIELD(RawPtrArray, inv, k.invOff);
        struct RawArr { char* Data; int32_t Num; int32_t Max; };
        RawArr& slots = UE_FIELD(RawArr, wc, es2off::UWeaponComponent::WeaponSlots);
        RawPtrArray& sockets = UE_FIELD(RawPtrArray, wc, es2off::UWeaponComponent::WeaponSockets);
        log += Format("%s: %d slot(s), %d socket(s), %d item(s) in inventory\n", k.prop, slots.Num, sockets.Num, items.Num);
        if (!items.Data || items.Num <= 0) continue;

        // The client's secondary component often arrives with sockets but ZERO slots, because the array is
        // sized by the authority-only setup. Grow it here: FWeaponInfo is non-POD (soft class ptr, arrays),
        // so every element must be default-constructed, not memset.
        // Another player's ship was first built from ours and may carry more weapons: keep what is there, add the rest.
        const int want = sockets.Num < items.Num ? sockets.Num : items.Num;
        if (slots.Num < want) {
            const int had = slots.Data && slots.Num > 0 ? slots.Num : 0;
            void* mem = Malloc(kWeaponInfoSize * want, 0);
            if (mem) {
                memset(mem, 0, kWeaponInfoSize * want);
                if (had) memcpy(mem, slots.Data, kWeaponInfoSize * had);       // engine containers may be moved as bytes
                for (int i = had; i < want; ++i)
                    Rva<std::remove_pointer_t<Fn_WeaponInfoCtor>>(es2rva::FWeaponInfo_Ctor)(reinterpret_cast<char*>(mem) + (size_t)i * kWeaponInfoSize);
                // The old block's elements live on in the new one (or it was empty): only the block goes.
                if (slots.Data) Free(slots.Data);
                slots.Data = reinterpret_cast<char*>(mem);
                slots.Num = want;
                slots.Max = want;
                log += Format("  grew %s to %d slot(s)\n", k.prop, want);
            }
        }
        if (!slots.Data || slots.Num <= 0) continue;

        int n = slots.Num < items.Num ? slots.Num : items.Num;
        for (int i = 0; i < n; ++i) {
            UObject* item = items.Data[i];
            if (!item || !IsValidObject(item)) continue;
            void* slot = slots.Data + (size_t)i * kWeaponInfoSize;
            Rva<std::remove_pointer_t<Fn_CreateWeaponInfo>>(es2rva::UWeaponComponent_CreateWeaponInfoFromItem)(item, slot);
            ++filled;
            log += Format("  slot %d <- %s\n", i, UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString().c_str());
        }
        Rva<std::remove_pointer_t<Fn_SpawnWeapons>>(es2rva::UWeaponComponent_SpawnWeapons)(wc);
    }
    return filled;
}

void ClientLocalShipTick() {
    if (!g_autoLocalShip) return;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    if (!pawn) return;
    UClass* esPawn = FindClass("/Script/ES2.ESPawn");
    if (!esPawn || !IsA((UObject*)pawn, esPawn)) return;
    if (!LocalShipIsEmpty(pawn)) return;
    std::string err;
    if (!ApplyOwnShipLocally(pawn, err)) {
        static int warned = 0;
        if (warned++ < 5) LOGF("[loadout] could not materialise local ship: %s", err.c_str());
    }
}

// The hull parts, colours and decals are put together from ShipData by the game mode's side too: on a client every player
// ship, its own included, showed the Blueprint's stock parts.
static void BuildLook(AActor* pawn) {
    // Parts, colours and decals; then fresh materials for the new parts (without that the old ones' stay on and glow).
    for (const char* name : {"ApplyShipData", "UpdateShip"})
        if (UFunction* fn = FindFunction((UObject*)pawn, name)) ProcessEvent((UObject*)pawn, fn, nullptr);
}

// Even with ShipData in place the client's weapon slots stay empty (the vanilla build is authority-gated),
// so build them explicitly once per pawn.
static AActor* g_builtFor = nullptr;
void ClientBuildWeaponsTick() {
    if (!g_autoLocalShip) return;
    if (coop::CurrentRole() != coop::Role::Client) return;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    if (!pawn || pawn == g_builtFor) return;
    UClass* esPawn = FindClass("/Script/ES2.ESPawn");
    if (!esPawn || !IsA((UObject*)pawn, esPawn)) return;
    UObject* inv = UE_FIELD(UObject*, reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData, es2off::FShipData::Inventory);
    if (!inv || !IsValidObject(inv)) return;          // ship data not materialised yet
    std::string log;
    BuildLook(pawn);
    int n = BuildWeaponsLocally(pawn, log);
    g_builtFor = pawn;
    LOGF("[loadout] built %d local weapon slot(s) on %s\n%s", n, GetName((UObject*)pawn).c_str(), log.c_str());
}

// ---------------------------------------------------------------- transport
// The host never looks into a client's cargo hold, and a full one can dwarf the ship (4000 parts that ES2 split into
// stacks: 358 KB, close to kMaxShipText), so a big one stays home.
static constexpr size_t kTrimCargoAbove = 64 * 1024;
static bool StartSend() {
    std::string text, err;
    if (!ExportLocalShip(text, err)) { LOGF("[loadout] export failed: %s", err.c_str()); return false; }
    g_sentShip = text;
    if (text.size() > kTrimCargoAbove) text = es2coop::WithoutExportField(text, "Cargo");
    if (!g_tweakFrom.empty()) {
        size_t n = 0, pos = 0;
        while ((pos = text.find(g_tweakFrom, pos)) != std::string::npos) { text.replace(pos, g_tweakFrom.size(), g_tweakTo); pos += g_tweakTo.size(); ++n; }
        LOGF("[loadout] tweak applied to outgoing ship: '%s' -> '%s' x%zu", g_tweakFrom.c_str(), g_tweakTo.c_str(), n);
    }
    // Split up front so the announced total is the exact chunk count. The host completes on
    // `seq + 1 >= total`: too low and it stashes a truncated blob, too high and it never completes.
    g_sendChunks = es2coop::SplitUtf8(text, kChunk);
    g_sendNext = 0;
    g_awaitAck = true;                             // from the start: the answer may not wait for our bookkeeping
    LOGF("[loadout] sending ship: %zu chars in %zu chunks", text.size(), g_sendChunks.size());
    return true;
}

// One chunk per 50 ms meant the 60-chunk ship blob took ~3.9 s of the join -- and on a machine running at
// ~21 FPS the accumulator often needed two ticks per chunk, so it was closer to 15 chunks/s than 20.
// Several chunks per tick is well within UE's reliable window (256 bunches per channel; the whole blob is
// 60), and it turns the transfer into a rounding error next to the rest of the join.
static int g_chunksPerTick = 8;

// ---------------------------------------------------------------- refit (client)
//
// The ship used to be sent once per session, so whatever a client bought, fitted or restocked afterwards existed on its
// own screen only: the host, which decides what every shot does, went on with the ship from the join. Gear changes in
// menus, so when one closes -- after a station visit, once the launch is over -- compare, and send a changed ship.
static bool g_menuOpen = false, g_visitedStation = false;
static float g_menuClosedFor = 0;
static uint64_t g_refitsSent = 0;
// True once after a menu or station visit has ended. `supplies`: it was a station, so consumables may have changed too.
static bool GearMayHaveChanged(float dt, bool& supplies) {
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    UObject* pd = Rva<UObject*()>(es2rva::UGameplayLib_GetPlayerData)();
    if (!pc || !pd || !UE_FIELD(AActor*, pc, es2off::AController::Pawn)) return false;
    const bool docked = !UE_FIELD(FName, pd, es2off::UPlayerData::CurrentDockingPoint).IsNone() ||
                        UE_FIELD(bool, pd, es2off::UPlayerData::bDockingInProgress);
    const bool menu = (UE_FIELD(uint8_t, pc, es2off::APlayerController::bShowMouseCursor_off) & es2off::APlayerController::bShowMouseCursor_mask) != 0;
    if (docked) g_visitedStation = true;
    if (docked || menu || UE_FIELD(bool, pc, es2off::AESPlayerController::bIsMovementBlocked)) {
        g_menuOpen = g_menuOpen || docked || menu;
        g_menuClosedFor = 0;
        return false;
    }
    if (!g_menuOpen) return false;
    g_menuClosedFor += dt;
    if (g_menuClosedFor < 1.f) return false;
    supplies = g_visitedStation;
    g_menuOpen = g_visitedStation = false;
    return true;
}
void CheckForNewGear() { g_menuOpen = true; g_menuClosedFor = 0; }
static void RefitTick(float dt) {
    if (!g_sentThisSession || g_sentShip.empty() || g_awaitAck || !g_sendChunks.empty()) return;
    bool supplies = false;
    if (!GearMayHaveChanged(dt, supplies)) return;
    std::string now, err;
    if (!ExportLocalShip(now, err)) { LOGF("[loadout] could not check our ship for changes: %s", err.c_str()); return; }
    if (es2coop::ShipKey(now, supplies) == es2coop::ShipKey(g_sentShip, supplies)) return;
    LOGF("[loadout] our ship changed (%s) -- telling the host", supplies ? "station visit" : "inventory");
    if (StartSend()) ++g_refitsSent;
}

// Repairs: ES2 repairs this machine's ship, but the host owns everyone's hitpoints and its next update undid it.
using Fn_RepairShip = void (*)(const UObject* wco, float hull, float armor, int hullCredits, int armorCredits);
using Fn_RepairCompletely = bool (*)(const UObject* wco, int hullCredits, int armorCredits);
static Fn_RepairShip o_RepairShip = nullptr;
static Fn_RepairCompletely o_RepairCompletely = nullptr;
static void ReportRepair() {
    if (coop::CurrentRole() != coop::Role::Client) return;
    std::string text, err;
    if (!ExportLocalShip(text, err)) { LOGF("[loadout] repair not reported: %s", err.c_str()); return; }
    const size_t at = text.rfind(",Health=");           // the ship's own, behind its inventory; a full one is left out
    const std::string tail = at == std::string::npos ? std::string() : text.substr(at);
    const float hull = ParseRatio(tail, "Health="), armor = ParseRatio(text, "ArmorRatio=");
    LOGF("[loadout] repaired: hull=%.3f armor=%.3f -- telling the host", hull, armor);
    coop::SendToServer(Format("FIX|%.4f|%.4f", hull < 0.f ? 1.f : hull, armor < 0.f ? 1.f : armor));
}
static void H_RepairShip(const UObject* wco, float hull, float armor, int hullCredits, int armorCredits) {
    o_RepairShip(wco, hull, armor, hullCredits, armorCredits);
    ReportRepair();
}
static bool H_RepairCompletely(const UObject* wco, int hullCredits, int armorCredits) {
    const bool ok = o_RepairCompletely(wco, hullCredits, armorCredits);
    if (ok) ReportRepair();
    return ok;
}
// Host: repairs to carry out. Setting hitpoints runs Blueprint, so it waits for the tick.
static std::map<int, Condition> g_repairs;

// Ammunition. Both machines count down for every shot, but a refill in flight (a pickup, crafting) reaches the client's
// ship only: the host's launcher stayed empty, so the client saw missiles leave that never existed. The client reports
// its secondaries' ammo once it has held still for a moment -- mid-salvo the host has shots of its own to catch up on --
// and again now and then, which covers a ship the host replaced.
static UObject* SecondaryAt(AActor* pawn, int i) {
    struct RawArray { UObject** Data; int32_t Num; int32_t Max; };
    UClass* ship = FindClass("ESPawn");            // a story film and the front end give the player a DefaultPawn
    if (!pawn || !ship || !IsA((UObject*)pawn, ship)) return nullptr;
    UObject* inv = UE_FIELD(UObject*, reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData, es2off::FShipData::Inventory);
    if (!inv) return nullptr;
    RawArray& w = UE_FIELD(RawArray, inv, es2off::UInventory::SecondaryWeapons);
    return i < w.Num ? w.Data[i] : nullptr;
}
static constexpr int kMaxSecondaries = 8;
static std::string g_ammoSeen, g_ammoSent;
static float g_ammoStillFor = 0, g_ammoSentAgo = 0;
static void AmmoTick(float dt) {
    if (!g_sentThisSession || g_awaitAck) return;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    std::string now;
    bool any = false;
    for (int i = 0; i < kMaxSecondaries; ++i) {
        UObject* item = SecondaryAt(pawn, i);
        any = any || item;
        now += Format("%d|", item ? UE_FIELD(int32_t, item, es2off::UItem::Ammo) : -1);
    }
    if (!any) return;
    g_ammoSentAgo += dt;
    if (now != g_ammoSeen) { g_ammoSeen = now; g_ammoStillFor = 0; return; }
    g_ammoStillFor += dt;
    if (g_ammoStillFor < 0.5f || (now == g_ammoSent && g_ammoSentAgo < 10.f)) return;
    g_ammoSent = now; g_ammoSentAgo = 0;
    coop::SendToServer("AMMO|" + now);
}
static void SetAmmo(AActor* pawn, const std::string& counts) {
    size_t at = 0;
    for (int i = 0; i < kMaxSecondaries && at < counts.size(); ++i) {
        const int n = atoi(counts.c_str() + at);
        UObject* item = SecondaryAt(pawn, i);
        if (item && n >= 0 && n <= 9999) UE_FIELD(int32_t, item, es2off::UItem::Ammo) = n;
        at = counts.find('|', at);
        if (at == std::string::npos) break;
        ++at;
    }
}
static void SetRatio(AActor* pawn, const char* cls, float ratio) {
    UObject* comp = ComponentOfClass(pawn, cls);
    UFunction* fn = comp ? FindFunction(comp, "SetCurrentHitpointsWithRatio") : nullptr;
    if (fn) { float r = ratio; ProcessEvent(comp, fn, &r); }
}
static float RatioOf(AActor* pawn, const char* cls) {
    UObject* comp = ComponentOfClass(pawn, cls);
    return comp ? UE_FIELD(float, comp, es2off::UHealthComponent::HitpointRatio) : -1.f;
}
static void RepairTick() {
    std::map<int, Condition> due;
    due.swap(g_repairs);
    for (auto& [id, c] : due) {
        players::Player* pl = players::ById(id);
        AActor* pawn = pl && pl->pc ? UE_FIELD(AActor*, pl->pc, es2off::AController::Pawn) : nullptr;
        if (!pawn || RatioOf(pawn, "HealthComponent") <= 0.f) continue;      // destroyed meanwhile: the respawn repairs
        if (c.health > RatioOf(pawn, "HealthComponent")) SetRatio(pawn, "HealthComponent", c.health);
        if (c.armor > RatioOf(pawn, "ArmorComponent")) SetRatio(pawn, "ArmorComponent", c.armor);
        LOGF("[loadout] player %d repaired their ship (hull=%.3f armor=%.3f)", id, c.health, c.armor);
    }
}

static void DressOthersTick(float dt);
void ClientTick(float dt) {
    DressOthersTick(dt);
    RefitTick(dt);
    AmmoTick(dt);
    if (g_sendChunks.empty()) {
        if (!g_awaitAck) return;
        g_ackWait += dt < 0.25f ? dt : 0.25f;      // one long loading frame is not ten seconds of silence
        if (g_ackWait < kAckTimeout) return;
        g_ackWait = 0;
        if (g_resends >= kMaxResends) {
            g_awaitAck = false;
            LOGF("[loadout] ERROR: the host never acknowledged our ship (%d resends) -- flying a placeholder", g_resends);
            return;
        }
        ++g_resends;
        LOGF("[loadout] no acknowledgement for our ship after %.0fs -- sending it again (%d/%d)", kAckTimeout, g_resends, kMaxResends);
        StartSend();                               // if the export fails, the wait simply runs again
        return;
    }
    for (int i = 0; i < g_chunksPerTick && g_sendNext < g_sendChunks.size(); ++i) {
        // Nothing goes out without a local controller; advancing anyway sent the host a blob with a hole
        // in it (ImportText then failed) while this side logged "ship sent".
        if (!coop::SendToServer(Format("SD|%zu|%zu|", g_sendNext, g_sendChunks.size()) + g_sendChunks[g_sendNext])) break;
        ++g_sendNext;
    }
    if (g_sendNext >= g_sendChunks.size()) {
        LOGF("[loadout] ship sent (%zu chunks)", g_sendChunks.size());
        g_sendChunks.clear();
        g_sendNext = 0;
        g_ackWait = 0;
    }
}

// ---------------------------------------------------------------- other players' ships
//
// Nobody's ShipData replicates, and a client filled every player ship it saw with its own: the host looked like a copy
// of it and fired its guns. The host sends each player the ships of the others, SHIPOF|<PlayerState id>|<seq>|<total>|
// <chunk>, and again when one changes. The id is the engine's own, so a pawn names its ship by itself.
struct Outgoing { std::string head; std::vector<std::string> parts; size_t next = 0; };
static std::map<int, std::vector<Outgoing>> g_showQueue;             // host: by recipient
static std::map<int, std::map<int, std::string>> g_shown;            // host: recipient -> (PlayerState id -> ship as sent)
static std::string g_hostShip;
static AActor* g_hostShipPawn = nullptr;
static float g_showWait = 0;
static int StateId(APlayerController* pc) {
    UObject* ps = pc ? UE_FIELD(UObject*, pc, es2off::AController::PlayerState) : nullptr;
    return ps ? UE_FIELD(int32_t, ps, es2off::APlayerState::PlayerId) : -1;
}
bool Applied(int playerId) { auto it = g_applied.find(playerId); return it != g_applied.end() && it->second; }
static void ShowShipsTick(float dt) {
    players::Player* me = players::Local();
    if (!me || !me->pc || players::Count() < 2) return;
    bool supplies = false;
    const bool gear = GearMayHaveChanged(dt, supplies);
    AActor* pawn = UE_FIELD(AActor*, me->pc, es2off::AController::Pawn);
    UClass* ship = FindClass("ESPawn");
    if (pawn && ship && IsA((UObject*)pawn, ship) && (gear || pawn != g_hostShipPawn)) {
        std::string now, err;
        if (ExportLocalShip(now, err)) {
            g_hostShipPawn = pawn;
            now = es2coop::WithoutExportField(now, "Cargo");
            if (es2coop::ShipKey(now, false) != es2coop::ShipKey(g_hostShip, false)) g_hostShip = now;
        }
    }
    for (auto& [id, queue] : g_showQueue) {
        players::Player* to = players::ById(id);
        if (!to || !to->pc || queue.empty()) continue;
        Outgoing& o = queue.front();
        for (int i = 0; i < 4 && o.next < o.parts.size(); ++i, ++o.next)
            coop::SendToClient(to->pc, o.head + Format("%zu|%zu|", o.next, o.parts.size()) + o.parts[o.next]);
        if (o.next >= o.parts.size()) queue.erase(queue.begin());
    }
    if ((g_showWait -= dt) > 0) return;
    g_showWait = 0.5f;
    for (players::Player* to : players::All()) {
        if (to->local || !to->pc || !Applied(to->id)) continue;      // their own ship first
        for (players::Player* of : players::All()) {
            if (of == to || !of->pc) continue;
            const auto stash = g_stash.find(of->id);
            if (!of->local && stash == g_stash.end()) continue;
            const std::string text = of->local ? g_hostShip : es2coop::WithoutExportField(stash->second, "Cargo");
            const int state = StateId(of->pc);
            if (text.empty() || state < 0 || g_shown[to->id][state] == text) continue;
            g_shown[to->id][state] = text;
            g_showQueue[to->id].push_back(Outgoing{Format("SHIPOF|%d|", state), es2coop::SplitUtf8(text, kChunk)});
            LOGF("[loadout] showing player %d the ship of player %d (%zu chars)", to->id, of->id, text.size());
        }
    }
}
static void ForgetShown(int playerId) { g_showQueue.erase(playerId); g_shown.erase(playerId); }

struct OtherShip { std::string coming, text; int version = 0; };
struct Dressed { UObject* inventory = nullptr; int version = 0; };
static std::map<int, OtherShip> g_others;                            // client: PlayerState id -> ship
static std::map<AActor*, Dressed> g_dressed;
static float g_dressWait = 0;
static void ReceiveOtherShip(const std::string& body) {
    int state = -1, seq = 0, total = 0, at = 0;
    if (sscanf(body.c_str(), "%d|%d|%d|%n", &state, &seq, &total, &at) != 3 || at <= 0 || state < 0) return;
    OtherShip& o = g_others[state];
    if (seq == 0) o.coming.clear();
    if (o.coming.size() > kMaxShipText) return;
    o.coming += body.substr(at);
    if (seq + 1 != total) return;
    o.text.swap(o.coming); o.coming.clear();
    ++o.version;
}
static bool DressAs(AActor* pawn, const std::string& text) {
    std::vector<uint8_t> state;
    std::string err, log;
    if (!ImportState(text, state, err)) { LOGF("[loadout] another player's ship is unreadable (%s)", err.c_str()); return false; }
    std::vector<uint8_t> ship(kShipDataSize + 32, 0);
    g_inMaterialise = true;
    Rva<std::remove_pointer_t<Fn_CreateShipDataFromState>>(es2rva::UInventory_CreateShipDataFromState)(ship.data(), state.data());
    g_inMaterialise = false;
    Rva<std::remove_pointer_t<Fn_ShipDataAssign>>(es2rva::FShipData_Assign)(reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData, ship.data());
    DestroyStructAt(Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FShipData_StaticStruct)(), ship.data());
    DestroyStructAt(ShipDataStateStruct(), state.data());
    BuildLook(pawn);
    const int guns = BuildWeaponsLocally(pawn, log);
    LOGF("[loadout] %s now looks like its player's ship (%d weapon(s))", GetName((UObject*)pawn).c_str(), guns);
    return true;
}
static void DressOthersTick(float dt) {
    if ((g_dressWait -= dt) > 0) return;
    g_dressWait = 0.5f;
    if (g_others.empty()) return;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* mine = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    UClass* ship = FindClass("ESPawn");
    if (!mine || !ship) return;
    std::map<AActor*, Dressed> now;
    for (AActor* a : GetAllActorsOfClass(GetWorld(), ship)) {
        UObject* ps = a && a != mine && LooksLikeOurShip(a) ? UE_FIELD(UObject*, a, es2off::APawn::PlayerState) : nullptr;
        auto o = ps ? g_others.find(UE_FIELD(int32_t, ps, es2off::APlayerState::PlayerId)) : g_others.end();
        if (o == g_others.end() || !o->second.version) continue;
        UObject*& inv = UE_FIELD(UObject*, reinterpret_cast<char*>(a) + es2off::AESPawn::ShipData, es2off::FShipData::Inventory);
        const auto was = g_dressed.find(a);
        if (was != g_dressed.end() && was->second.version == o->second.version && was->second.inventory == inv) { now[a] = was->second; continue; }
        DressAs(a, o->second.text);             // unreadable stays unreadable: not again until the next version
        now[a] = Dressed{inv, o->second.version};
        LocalShipSpeedTick();                   // building a player ship resets three of OUR speeds
    }
    g_dressed.swap(now);
}

bool OnServerOp(APlayerController* from, const std::string& op, const std::string& body) {
    if (op == "AMMO") {
        if (players::ByController(from)) SetAmmo(UE_FIELD(AActor*, from, es2off::AController::Pawn), body);
        return true;
    }
    if (op == "FIX") {
        float hull = -1.f, armor = -1.f;
        players::Player* pl = players::ByController(from);
        if (pl && sscanf(body.c_str(), "%f|%f", &hull, &armor) == 2 && hull >= 0.f && hull <= 1.f && armor >= 0.f && armor <= 1.f)
            g_repairs[pl->id] = Condition{hull, armor};
        return true;
    }
    if (op != "SD") return false;
    int seq = 0, total = 0;
    size_t p1 = body.find('|'); if (p1 == std::string::npos) return true;
    size_t p2 = body.find('|', p1 + 1); if (p2 == std::string::npos) return true;
    seq = atoi(body.substr(0, p1).c_str());
    total = atoi(body.substr(p1 + 1, p2 - p1 - 1).c_str());
    std::string payload = body.substr(p2 + 1);
    players::Player* pl = players::ByController(from);
    if (!pl) return true;
    ShipReceive& rx = g_recvBuf[pl->id];
    if (seq == 0) rx = ShipReceive{};
    if (seq != rx.next) return true;                     // the rest of a refused ship, or one whose start we never saw
    if (rx.text.size() + payload.size() > kMaxShipText) {
        LOGF("[loadout] ship from player %d is over %zu bytes — refused", pl->id, kMaxShipText);
        rx = ShipReceive{{}, -1};
        return true;
    }
    rx.text += payload;
    ++rx.next;
    if (seq + 1 >= total) {
        const auto had = g_stash.find(pl->id);
        const bool changed = had == g_stash.end() || had->second != rx.text;      // not merely sent again for want of an answer
        StashForPlayer(pl->id, rx.text);
        rx = ShipReceive{{}, -1};
        coop::SendToClient(from, "SDOK|1");
        if (g_enabled && !g_applied[pl->id]) g_respawn[pl->id] = Respawn{g_hostNow + 0.2, true};
        else if (g_enabled && changed) g_respawn[pl->id] = Respawn{g_hostNow + 0.2, true, 0, true};
    }
    return true;
}

bool OnClientOp(const std::string& op, const std::string& body) {
    if (op == "SHIPOF") { ReceiveOtherShip(body); return true; }
    if (op != "SDOK") return false;
    g_awaitAck = false;
    g_resends = 0;
    LOGF("[loadout] host acknowledged our ship (%s)", body.c_str());
    return true;
}

// Host: rebuild a player's pawn now that we have their real ship.
using Fn_RestartPlayer = void (*)(void* gameMode, void* controller);
using Fn_UnPossess = void (*)(void* controller);
using Fn_Possess = void (*)(void* controller, AActor* pawn);
// ---------------------------------------------------------------- HUD rebinding
//
// ES2's ingame HUD widget is created under the GameInstance, not the pawn, so it outlives both a
// ClientTravel into the host's world and the placeholder swap below. It resolves the player pawn and
// its weapon/device/consumable components once, when it is constructed, and ES2 never rebinds it —
// a single-player game never replaces the player pawn out from under the HUD.
//
// The result on a client: after we retire the placeholder ship (and after any respawn), the widget
// still points at the destroyed pawn, so weapon swaps, the travel/cruise drive charge and the
// device/consumable slots all stop updating while the underlying state moves normally.
//
// ES2 already ships the cure: WG_Ingame_HUD_C::ReInit, reachable as PC -> MyHUD -> IngameHudWidget.

// ReInit re-resolves what the top-level HUD widget caches, but its children bind the pawn's components
// in their own Construct and ReInit does not cascade into them. After a pawn swap the crosshair
// (WG_Crosshair_C::PlayerWeaponComponent) and the equipment bar (WG_HUD_Equipment_C::WeaponComponent)
// still point at the RETIRED pawn's components, so a weapon switch fires OnWeaponSwitched on a component
// nothing on screen listens to and the reticle never changes shape. Re-running Construct on just those
// children rebinds the pointers and re-subscribes their delegates; children already correct are skipped,
// and this only runs on a pawn change, so no widget is reconstructed on a normal frame.
static void RebindStaleChildWidgets(UObject* widget, AActor* pawn) {
    UClass* compCls = FindClass("ActorComponent");
    if (!compCls) return;
    for (auto& p : GetProperties((UStruct*)GetClass(widget), true)) {
        if (p.TypeName != "ObjectProperty") continue;
        UObject* child = UE_FIELD(UObject*, widget, p.Offset);
        if (!child || !IsValidObject(child)) continue;
        UFunction* ctor = FindFunction(child, "Construct");
        if (!ctor) continue;                       // no init graph of its own -- nothing to redo
        bool stale = false;
        for (auto& q : GetProperties((UStruct*)GetClass(child), true)) {
            if (q.TypeName != "ObjectProperty") continue;
            UObject* v = UE_FIELD(UObject*, child, q.Offset);
            if (!v || !IsValidObject(v) || !IsA(v, compCls)) continue;
            AActor* owner = UE_FIELD(AActor*, v, es2off::UActorComponent::OwnerPrivate);
            if (owner && owner != pawn) { stale = true; break; }
        }
        if (!stale) continue;
        ProcessEvent(child, ctor, nullptr);
        LOGF("[loadout] re-Construct %s (held a component from a retired pawn)", GetName(child).c_str());
    }
}

// Calling the game's own function re-resolves everything the TOP-LEVEL widget cached. Its children
// keep their own cached component pointers and ReInit does not reach them, so RebindStaleChildWidgets
// above finishes the job. The widget property is looked up by reflection rather than a fixed offset so
// this keeps working across HUD Blueprint variants.
// Runs for host and client alike: the host's pawn is swapped on respawn too.
static AActor* g_lastHudPawn = nullptr;
void HudRebindTick() {
    UWorld* w = GetWorld();
    APlayerController* pc = w ? GetFirstLocalPlayerController(w) : nullptr;
    AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    if (!pawn || pawn == g_lastHudPawn || !IsValidObject((UObject*)pawn)) return;
    UObject* hud = UE_FIELD(UObject*, pc, es2off::APlayerController::MyHUD);
    if (!hud || !IsValidObject(hud)) return;          // no HUD yet: retry next tick, pawn not latched
    UObject* widget = nullptr;
    for (auto& p : GetProperties((UStruct*)GetClass(hud), true)) {
        if (p.Name != "IngameHudWidget" || p.TypeName != "ObjectProperty") continue;
        widget = UE_FIELD(UObject*, hud, p.Offset);
        break;
    }
    if (!widget || !IsValidObject(widget)) return;
    UFunction* fn = FindFunction(widget, "ReInit");
    if (!fn) return;
    g_lastHudPawn = pawn;
    ProcessEvent(widget, fn, nullptr);
    RebindStaleChildWidgets(widget, pawn);
    LOGF("[loadout] HUD rebound to %s", GetName((UObject*)pawn).c_str());
}

// ---------------------------------------------------------------- crosshair reticle
// ES2 keeps the reticle's shape in WG_Crosshair_C::WeaponCategory -- an item sub-category id such as
// cat_coil_gun -- and changes it by calling that widget's SetWeaponCategory when the player switches
// weapon. On a client that call never arrives. Everything upstream of it works: the weapon component's
// EquippedSlotIndex moves and the HUD's slot highlight follows, so the client ends up firing a thermo
// gun with a coil gun's reticle still on screen. Push the value ourselves from whatever is equipped,
// which also repairs the mismatch a client starts with after its ship is rebuilt locally.

// PC -> MyHUD -> IngameHudWidget -> Crosshair, plus the two fields we need off it.
struct CrosshairRef {
    UObject* widget = nullptr;      // WG_Crosshair_C
    UObject* weaponComp = nullptr;  // its cached PlayerWeaponComponent
    uint32_t catOff = 0;            // offset of its WeaponCategory FName
    explicit operator bool() const { return widget && weaponComp && catOff; }
};

static CrosshairRef FindCrosshair() {
    CrosshairRef r;
    UWorld* w = GetWorld();
    APlayerController* pc = w ? GetFirstLocalPlayerController(w) : nullptr;
    UObject* hud = pc ? UE_FIELD(UObject*, pc, es2off::APlayerController::MyHUD) : nullptr;
    if (!hud || !IsValidObject(hud)) return r;
    UObject* root = nullptr;
    for (auto& p : GetProperties((UStruct*)GetClass(hud), true))
        if (p.Name == "IngameHudWidget" && p.TypeName == "ObjectProperty") { root = UE_FIELD(UObject*, hud, p.Offset); break; }
    if (!root || !IsValidObject(root)) return r;
    for (auto& p : GetProperties((UStruct*)GetClass(root), true))
        if (p.Name == "Crosshair" && p.TypeName == "ObjectProperty") { r.widget = UE_FIELD(UObject*, root, p.Offset); break; }
    if (!r.widget || !IsValidObject(r.widget)) { r.widget = nullptr; return r; }
    for (auto& p : GetProperties((UStruct*)GetClass(r.widget), true)) {
        if (p.Name == "PlayerWeaponComponent" && p.TypeName == "ObjectProperty") r.weaponComp = UE_FIELD(UObject*, r.widget, p.Offset);
        else if (p.Name == "WeaponCategory" && p.TypeName == "NameProperty") r.catOff = p.Offset;
    }
    return r;
}

// Read an FName out of a UFunction, or pass one in. ES2 exposes both halves we need this way:
// UItem::GetSubCategoryID returns the id, WG_Crosshair_C::SetWeaponCategory consumes it.
static bool CallNameFn(UObject* obj, const char* fnName, FName* inOut, bool isSetter) {
    UFunction* fn = obj ? FindFunction(obj, fnName) : nullptr;
    if (!fn) return false;
    std::vector<char> parms(UE_FIELD(uint16_t, fn, es2off::UFunction::ParmsSize) + 16, 0);
    for (auto& p : GetProperties((UStruct*)fn, false)) {
        // A UFunction's property list also holds its LOCAL variables, past ParmsSize: only CPF_Parm
        // properties are part of the block (a Blueprint local FName first would have been written to).
        if (!(p.Flags & 0x80 /*CPF_Parm*/)) continue;
        const bool isReturn = (p.Flags & 0x400 /*CPF_ReturnParm*/) != 0;
        if (isSetter == isReturn || p.TypeName != "NameProperty") continue;
        if (isSetter) *(FName*)(parms.data() + p.Offset) = *inOut;
        ProcessEvent(obj, fn, parms.data());
        if (!isSetter) *inOut = *(FName*)(parms.data() + p.Offset);
        return true;
    }
    return false;
}

// The UItem equipped in a weapon component's active slot, or null.
static UObject* EquippedItem(UObject* wc) {
    if (!wc || !IsValidObject(wc)) return nullptr;
    struct RawArray { char* Data; int32_t Num; int32_t Max; };
    RawArray& slots = UE_FIELD(RawArray, wc, es2off::UWeaponComponent::WeaponSlots);
    int32_t idx = UE_FIELD(int32_t, wc, es2off::UWeaponComponent::EquippedSlotIndex);
    if (idx < 0 || idx >= slots.Num || !slots.Data) return nullptr;
    UObject* item = *(UObject**)(slots.Data + (size_t)idx * es2off::FWeaponInfo::__size
                                            + es2off::FWeaponInfo::WeaponItem);
    return (item && IsValidObject(item)) ? item : nullptr;
}

static double g_reticleNext = 0;
void CrosshairCategoryTick(float dt) {
    if (coop::CurrentRole() != coop::Role::Client) return;   // only the client misses ES2's own call
    g_reticleNext -= dt;
    if (g_reticleNext > 0) return;
    g_reticleNext = 0.2;                                     // 5 Hz is well under a human weapon swap
    CrosshairRef c = FindCrosshair();
    if (!c) return;
    UObject* item = EquippedItem(c.weaponComp);
    if (!item) return;
    FName want{};
    if (!CallNameFn(item, "GetSubCategoryID", &want, false) || want.IsNone()) return;
    if (UE_FIELD(FName, c.widget, c.catOff) == want) return; // already right: no call, no churn
    CallNameFn(c.widget, "SetWeaponCategory", &want, true);
    LOGF("[loadout] reticle -> %s", want.ToString().c_str());
}

// Reports each stage of the lookup above, so a silent bail-out can be located.
static void CmdReticle(const console::Args&, std::string& out) {
    out += Format("role=%d (client=%d)\n", (int)coop::CurrentRole(), (int)coop::Role::Client);
    CrosshairRef c = FindCrosshair();
    out += Format("crosshair=%p weaponComp=%p catOff=0x%X cur=%s\n", (void*)c.widget, (void*)c.weaponComp,
                  c.catOff, c.catOff ? UE_FIELD(FName, c.widget, c.catOff).ToString().c_str() : "?");
    if (!c) return;
    out += Format("equippedSlotIndex=%d\n", UE_FIELD(int32_t, c.weaponComp, es2off::UWeaponComponent::EquippedSlotIndex));
    UObject* item = EquippedItem(c.weaponComp);
    out += Format("item=%p %s\n", (void*)item, item ? GetFullName(item).c_str() : "");
    if (!item) return;
    FName want{};
    bool ok = CallNameFn(item, "GetSubCategoryID", &want, false);
    out += Format("GetSubCategoryID ok=%d -> %s\n", (int)ok, want.ToString().c_str());
}

void HostTick(float dt) {
    g_hostNow += dt;
    if (g_hostNow >= g_speedCheckAt) { g_speedCheckAt = g_hostNow + 1.0; LocalShipSpeedTick(); }
    RepairTick();
    ShowShipsTick(dt);
    if (g_respawn.empty()) return;
    for (auto it = g_respawn.begin(); it != g_respawn.end(); ) {
        if (!it->second.armed || g_hostNow < it->second.at) { ++it; continue; }
        int id = it->first;
        players::Player* pl = players::ById(id);
        AGameModeBase* gm = GetGameMode(GetWorld());
        // Not now (slot mid-refresh, controller not there, world in transition): retry, bounded. This
        // used to drop the entry outright, and the client then kept the placeholder for good.
        auto retryLater = [&](const char* why) {
            if (++it->second.tries >= kRespawnTries) {
                LOGF("[loadout] player %d: giving up on the loadout respawn (%s)", id, why);
                it = g_respawn.erase(it);
            } else {
                it->second.at = g_hostNow + 0.5;
                ++it;
            }
        };
        if (!pl || !pl->pc || !gm) { retryLater(!gm ? "no game mode" : "no player/controller"); continue; }
        if (!HasStash(id)) { LOGF("[loadout] player %d: nothing stashed to respawn with", id); it = g_respawn.erase(it); continue; }
        {
            // Spawn + possess the new ship FIRST, then retire the placeholder: the controller must never
            // be left without a pawn, or the client's HUD tick faults.
            AActor* oldPawn = UE_FIELD(AActor*, pl->pc, es2off::AController::Pawn);
            // A refit happens in mid-flight: the new ship takes over where the old one is, as damaged as it is.
            const bool refit = it->second.refit;
            FTransform where{};
            Condition live{}; float shield = 1.f;
            if (refit) {
                if (!oldPawn || RatioOf(oldPawn, "HealthComponent") <= 0.f) {
                    LOGF("[loadout] player %d: no flying ship to refit — the next one will have the new gear", id);
                    it = g_respawn.erase(it);
                    continue;
                }
                where = GetActorTransform(oldPawn);
                live = Condition{RatioOf(oldPawn, "HealthComponent"), RatioOf(oldPawn, "ArmorComponent")};
                shield = RatioOf(oldPawn, "ShieldComponent");
            }
            LOGF("[loadout] player %d: restarting with their own ship (old pawn %s)", id, GetName((UObject*)oldPawn).c_str());
            // AGameModeBase::RestartPlayerAtTransform only spawns when the controller has NO pawn
            // (`if (NewPlayer->GetPawn() == nullptr && ...)`), so unpossess first. Both calls happen in
            // this one frame, so nothing ticks while the controller is pawn-less.
            g_lastSpawnSubstituted = false;
            if (oldPawn) Rva<std::remove_pointer_t<Fn_UnPossess>>(es2rva::AController_UnPossess)(pl->pc);
            Rva<std::remove_pointer_t<Fn_RestartPlayer>>(es2rva::AGameModeBase_RestartPlayer)(gm, pl->pc);
            AActor* newPawn = UE_FIELD(AActor*, pl->pc, es2off::AController::Pawn);
            if (!newPawn) {
                // RestartPlayer produced nothing: the controller is pawn-less, which is the one state
                // this must never leave behind. Put the placeholder back and try again later.
                if (oldPawn && IsValidObject((UObject*)oldPawn))
                    Rva<std::remove_pointer_t<Fn_Possess>>(es2rva::AController_Possess)(pl->pc, oldPawn);
                LOGF("[loadout] player %d: RestartPlayer produced no pawn — re-possessed %s", id, GetName((UObject*)oldPawn).c_str());
                retryLater("RestartPlayer produced no pawn");
                continue;
            }
            if (newPawn != oldPawn && oldPawn && IsValidObject((UObject*)oldPawn)) {
                UFunction* destroy = FindFunction((UObject*)oldPawn, "K2_DestroyActor");
                if (destroy) ProcessEvent((UObject*)oldPawn, destroy, nullptr);
                LOGF("[loadout] player %d: placeholder retired, now flying %s", id, GetName((UObject*)newPawn).c_str());
            }
            // Their ship, their condition -- not the host's. Through ES2's own setter so the bars and
            // delegates follow (a raw field write leaves the HUD stale).
            Condition c = refit ? live : g_condition[id];
            if (refit) {
                FTransform t = GetActorTransform(newPawn);
                t.Translation = where.Translation; t.Rotation = where.Rotation;
                SetActorTransform(newPawn, t, false, 1 /*TeleportPhysics*/);
            }
            if (!refit && g_repairOnJoin) { c.health = 1.f; c.armor = 1.f; }
            // The blob carries no shield ratio -- shields are not saved condition, they regenerate --
            // so bring it up with the hull, which is what the death respawn already does. Left alone it
            // comes up near empty and reads as "my shield is broken" on a freshly joined ship.
            for (auto& [cls, ratio] : {std::pair<const char*, float>{"HealthComponent", c.health},
                                       std::pair<const char*, float>{"ArmorComponent", c.armor},
                                       std::pair<const char*, float>{"ShieldComponent", shield}}) {
                if (ratio < 0.f) continue;
                if (UObject* comp = ComponentOfClass(newPawn, cls)) {
                    if (UFunction* fn = FindFunction(comp, "SetCurrentHitpointsWithRatio")) {
                        float r = ratio; ProcessEvent(comp, fn, &r);
                    }
                }
            }
            if (c.health >= 0.f) {
                LOGF("[loadout] player %d: restored their own condition (hull=%.3f armor=%.3f)",
                     id, c.health, c.armor);
            } else {
                LOGF("[loadout] player %d: restart produced pawn=%s (old=%s)", id, GetName((UObject*)newPawn).c_str(), GetName((UObject*)oldPawn).c_str());
            }
            // "Applied" only when the spawner actually took the substitute. A failed import (blob
            // truncated / mismatched build) still respawns -- into another placeholder -- and marking
            // that as applied made the client fly the host's ship until it died.
            g_applied[id] = g_lastSpawnSubstituted;
            if (!g_lastSpawnSubstituted)
                LOGF("[loadout] player %d: the spawn did NOT take their ship (import failed?) — will apply again on the next blob", id);
        }
        it = g_respawn.erase(it);
    }
}

// ---------------------------------------------------------------- owned ships
using Fn_GetPlayerData = UObject* (*)();
struct ShipInfo { int index; std::string templateId; bool current; };
static std::vector<ShipInfo> ListOwnedShips(int* currentOut) {
    std::vector<ShipInfo> out;
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    if (!pd) return out;
    struct RawArray { char* Data; int32_t Num; int32_t Max; };
    RawArray& ships = UE_FIELD(RawArray, pd, es2off::UPlayerData::Ships);
    int cur = UE_FIELD(int32_t, pd, es2off::UPlayerData::CurrentShip);
    if (currentOut) *currentOut = cur;
    if (!ships.Data || ships.Num < 0 || ships.Num > 64) return out;
    for (int i = 0; i < ships.Num; ++i) {
        char* sd = ships.Data + (size_t)i * kShipDataSize;
        UObject* item = UE_FIELD(UObject*, sd, es2off::FShipData::ShipItemInstance);
        std::string tid = "(none)";
        if (item && IsValidObject(item)) tid = UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString();
        out.push_back(ShipInfo{i, tid, i == cur});
    }
    return out;
}
static bool SetCurrentShipIndex(int idx) {
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    if (!pd) return false;
    struct RawArray { char* Data; int32_t Num; int32_t Max; };
    RawArray& ships = UE_FIELD(RawArray, pd, es2off::UPlayerData::Ships);
    if (idx < 0 || idx >= ships.Num) return false;
    UE_FIELD(int32_t, pd, es2off::UPlayerData::CurrentShip) = idx;
    LOGF("[loadout] CurrentShip -> %d", idx);
    return true;
}

// Test aid: what the "buy ship" button of the station we are docked at does. ES2 takes the whole FShipData by value,
// which `call` cannot pass.
static void BuyShip(int n, int mode, std::string& out) {
    UObject* sdStruct = Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FShipData_StaticStruct)();
    UClass* stationCls = FindClass("DockableStation");
    auto stations = stationCls ? GetAllActorsOfClass(GetWorld(), stationCls) : std::vector<AActor*>{};
    UObject* lib = GetDefaultObject(FindClass("InventoryLib"));
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    if (!sdStruct || stations.empty() || !lib || !pc || !pd) { out += "no station here\n"; return; }
    UFunction* list = FindFunction((UObject*)stations[0], "GetShipsForSale");
    UFunction* buy = FindFunction(lib, "BuyShip");
    if (!list || !buy) { out += "functions not found\n"; return; }
    struct RawArray { char* Data; int32_t Num; int32_t Max; } ships{};
    ProcessEvent((UObject*)stations[0], list, &ships);
    for (int i = 0; i < ships.Num; ++i) {
        UObject* item = UE_FIELD(UObject*, ships.Data + (size_t)i * kShipDataSize, es2off::FShipData::ShipItemInstance);
        out += Format("  for sale [%d] %s\n", i, item ? UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString().c_str() : "?");
    }
    if (n >= 0 && n < ships.Num) {
        // BuyShip(FShipData NewShipData, EShipBuyMode @0x3D0, FName StationID @0x3D4, AESPawn* @0x3E0) -> uint8 @0x3E8
        alignas(16) uint8_t parms[1008] = {};
        InitStruct(sdStruct, parms);
        Rva<std::remove_pointer_t<Fn_ShipDataAssign>>(es2rva::FShipData_Assign)(parms, ships.Data + (size_t)n * kShipDataSize);
        parms[0x3D0] = (uint8_t)mode;
        *reinterpret_cast<FName*>(parms + 0x3D4) = UE_FIELD(FName, pd, es2off::UPlayerData::CurrentDockingPoint);
        *reinterpret_cast<AActor**>(parms + 0x3E0) = UE_FIELD(AActor*, pc, es2off::AController::Pawn);
        ProcessEvent(lib, buy, parms);
        out += Format("BuyShip(%d, mode %d) -> %d\n", n, mode, (int)parms[0x3E8]);
        DestroyStructAt(sdStruct, parms);
    }
    for (int i = 0; i < ships.Num; ++i) DestroyStructAt(sdStruct, ships.Data + (size_t)i * kShipDataSize);
    if (ships.Data) Free(ships.Data);
}

// Test aid: what the "sell ship" button does, for one of our own ships.
static void SellShip(int n, std::string& out) {
    UObject* lib = GetDefaultObject(FindClass("InventoryLib"));
    UFunction* sell = lib ? FindFunction(lib, "SellShip") : nullptr;
    UObject* sdStruct = Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FShipData_StaticStruct)();
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    if (!sell || !sdStruct || !pd) { out += "functions not found\n"; return; }
    int cur = -1;
    bool owned = false;
    for (auto& s : ListOwnedShips(&cur)) owned = owned || (s.index == n && !s.templateId.empty() && s.templateId != "(none)");
    if (!owned || n == cur) { out += "not a ship we can sell\n"; return; }
    struct RawArray { char* Data; int32_t Num; int32_t Max; };
    RawArray& ships = UE_FIELD(RawArray, pd, es2off::UPlayerData::Ships);
    // SellShip(UObject* world, FShipData& @0x8, FName StationID @0x3D8) -> uint8 @0x3E0
    alignas(16) uint8_t parms[1008] = {};
    *reinterpret_cast<UObject**>(parms) = (UObject*)GetWorld();
    InitStruct(sdStruct, parms + 8);
    Rva<std::remove_pointer_t<Fn_ShipDataAssign>>(es2rva::FShipData_Assign)(parms + 8, ships.Data + (size_t)n * kShipDataSize);
    *reinterpret_cast<FName*>(parms + 0x3D8) = UE_FIELD(FName, pd, es2off::UPlayerData::CurrentDockingPoint);
    ProcessEvent(lib, sell, parms);
    out += Format("SellShip(%d) -> %d\n", n, (int)parms[0x3E0]);
    DestroyStructAt(sdStruct, parms + 8);
}

static void CmdShips(const console::Args& a, std::string& out) {
    if (a.size() > 1 && a[1] == "buy") BuyShip(a.size() > 2 ? atoi(a[2].c_str()) : -1, a.size() > 3 ? atoi(a[3].c_str()) : 0, out);
    else if (a.size() > 2 && a[1] == "sell") SellShip(atoi(a[2].c_str()), out);
    else if (a.size() > 1) {
        int idx = atoi(a[1].c_str());
        out += SetCurrentShipIndex(idx) ? Format("current ship set to %d\n", idx) : "invalid ship index\n";
    }
    int cur = -1;
    auto ships = ListOwnedShips(&cur);
    out += Format("owned ships: %d (current=%d)\n", (int)ships.size(), cur);
    for (auto& s : ships) out += Format("  [%d]%s %s\n", s.index, s.current ? " *" : "  ", s.templateId.c_str());
}

// ---------------------------------------------------------------- commands
static void CmdShipData(const console::Args& a, std::string& out) {
    std::string sub = a.size() > 1 ? a[1] : "info";
    if (sub == "export" || sub == "info") {
        std::string text, err;
        if (!ExportLocalShip(text, err)) { out += "export failed: " + err + "\n"; return; }
        out += Format("exported ship state: %zu chars, %d chunks of %zu\n", text.size(),
                      (int)es2coop::SplitUtf8(text, kChunk).size(), kChunk);
        out += "head: " + text.substr(0, 300) + "\n";
        if (sub == "export") {
            std::wstring path = es2coop::GetModDir() + L"\\shipdata.txt";
            FILE* f = _wfopen(path.c_str(), L"w");
            if (f) { fwrite(text.data(), 1, text.size(), f); fclose(f); out += "written to ES2Coop\\shipdata.txt\n"; }
        }
    } else if (sub == "send") {
        StartSend(); out += "queued\n";
    } else if (sub == "local") {
        APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
        AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
        std::string err;
        if (a.size() > 2 && a[2] == "auto") { g_autoLocalShip = a.size() > 3 ? a[3] == "1" : true; }
        else if (a.size() > 2 && a[2] == "build") { std::string log; int n = BuildWeaponsLocally(pawn, log); out += log + Format("filled %d slot(s)\n", n); }
        else out += ApplyOwnShipLocally(pawn, err) ? "applied our own ship to the local pawn\n" : ("failed: " + err + "\n");
        out += Format("autoLocalShip=%d applied=%llu prePreInit=%llu prePostInit=%llu preBeginPlay=%llu localShipEmpty=%d remoteFilled=%llu\n", (int)g_autoLocalShip,
                      (unsigned long long)g_localApplied, (unsigned long long)g_prePreInit,
                      (unsigned long long)g_prePostInit,
                      (unsigned long long)g_preBeginPlay, (int)LocalShipIsEmpty(pawn), (unsigned long long)g_remoteFilled);
    } else if (sub == "stash") {
        out += Format("  repairOnJoin=%d | side speed expected=%.0f recomputed=%llu cruiseEndedAtEndPlay=%llu\n", (int)g_repairOnJoin,
                      g_speedExpected, (unsigned long long)g_speedRestored, (unsigned long long)g_cruiseLeftAtEndPlay);
        for (auto& [id, s] : g_stash)
            out += Format("  player %d: %zu chars applied=%d hull=%.3f armor=%.3f\n", id, s.size(),
                          (int)g_applied[id], g_condition[id].health, g_condition[id].armor);
        if (g_stash.empty()) out += "  (none)\n";
    } else if (sub == "apply") {
        int id = a.size() > 2 ? atoi(a[2].c_str()) : 1;
        g_applied[id] = false;
        g_respawn[id] = Respawn{g_hostNow, true};
        out += Format("queued respawn of player %d with their ship\n", id);
    } else if (sub == "tweak") {
        if (a.size() > 3) { g_tweakFrom = a[2]; g_tweakTo = a[3]; out += Format("outgoing blob will rewrite '%s' -> '%s'\n", g_tweakFrom.c_str(), g_tweakTo.c_str()); }
        else { g_tweakFrom.clear(); g_tweakTo.clear(); out += "tweak cleared\n"; }
    } else if (sub == "weapons") {
        // list the equipped weapon items of a pawn: shipdata weapons <0xPawnAddr|pawn>
        APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
        AActor* pawn = nullptr;
        if (a.size() > 2 && a[2].rfind("0x", 0) == 0) pawn = (AActor*)strtoull(a[2].c_str(), nullptr, 16);
        else if (pc) pawn = UE_FIELD(AActor*, pc, es2off::AController::Pawn);
        if (!pawn || !IsValidObject((UObject*)pawn)) { out += "no pawn\n"; return; }
        out += Format("pawn %s\n", GetName((UObject*)pawn).c_str());
        for (const char* slot : {"PrimaryWeapons", "SecondaryWeapons"}) {
            UObject* wc = nullptr;
            for (auto& pr : GetProperties((UStruct*)GetClass((UObject*)pawn), true))
                if (pr.Name == slot) { wc = UE_FIELD(UObject*, pawn, pr.Offset); break; }
            if (!wc) continue;
            struct RawArray { char* Data; int32_t Num; int32_t Max; };
            RawArray& slots = UE_FIELD(RawArray, wc, es2off::UWeaponComponent::WeaponSlots);
            // EquippedSlotIndex is the "which weapon am I holding" the HUD highlights — the one that
            // has to move when a swap happens.
            out += Format("  %s: %d slot(s), equipped=%d\n", slot, slots.Num,
                          UE_FIELD(int32_t, wc, es2off::UWeaponComponent::EquippedSlotIndex));
            for (int i = 0; i < slots.Num && i < 8; ++i) {
                char* wi = slots.Data + (size_t)i * es2off::FWeaponInfo::__size;
                UObject* item = UE_FIELD(UObject*, wi, es2off::FWeaponInfo::WeaponItem);
                if (item && IsValidObject(item))
                    out += Format("    [%d] %-22s level=%d rarity=%d seed=%d\n", i,
                                  UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString().c_str(),
                                  UE_FIELD(int32_t, item, es2off::UItem::ItemLevel),
                                  (int)UE_FIELD(uint8_t, item, es2off::UItem::Rarity),
                                  UE_FIELD(int32_t, item, es2off::UItem::Seed));
                else out += Format("    [%d] (empty)\n", i);
            }
        }
    } else if (sub == "devices") {
        // The equipment half of "the client can't equip anything": UDeviceComponent::Init and
        // UConsumableComponent::InitializeComponent fill these from ShipData.Inventory during
        // PostInitializeComponents. Empty slots here mean the ship data arrived too late.
        APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
        AActor* pawn = nullptr;
        if (a.size() > 2 && a[2].rfind("0x", 0) == 0) pawn = (AActor*)strtoull(a[2].c_str(), nullptr, 16);
        else if (pc) pawn = UE_FIELD(AActor*, pc, es2off::AController::Pawn);
        if (!pawn || !IsValidObject((UObject*)pawn)) { out += "no pawn\n"; return; }
        out += Format("pawn %s\n", GetName((UObject*)pawn).c_str());

        struct RawArray { char* Data; int32_t Num; int32_t Max; };
        auto listSlots = [&](const char* label, UObject* comp, uint32_t arrOff, uint32_t itemOff, uint32_t stride) {
            if (!comp) { out += Format("  %s: (no component)\n", label); return; }
            RawArray& slots = UE_FIELD(RawArray, comp, arrOff);
            out += Format("  %s: %d slot(s)\n", label, slots.Num);
            for (int i = 0; i < slots.Num && i < 8; ++i) {
                UObject* item = UE_FIELD(UObject*, slots.Data + (size_t)i * stride, itemOff);
                if (item && IsValidObject(item))
                    out += Format("    [%d] %-22s level=%d rarity=%d\n", i,
                                  UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString().c_str(),
                                  UE_FIELD(int32_t, item, es2off::UItem::ItemLevel),
                                  (int)UE_FIELD(uint8_t, item, es2off::UItem::Rarity));
                else out += Format("    [%d] (empty)\n", i);
            }
        };
        // Find the components by class rather than by property name, so this does not depend on
        // which Blueprint ship variant the player is flying.
        UObject *dev = nullptr, *con = nullptr;
        for (auto& pr : GetProperties((UStruct*)GetClass((UObject*)pawn), true)) {
            // Only real object properties: reading an arbitrary offset as a UObject* and
            // validating it dereferences garbage and takes the process down.
            if (pr.TypeName.find("ObjectProperty") == std::string::npos || pr.ElementSize != 8) continue;
            UObject* v = UE_FIELD(UObject*, pawn, pr.Offset);
            if (!v || !IsValidObject(v)) continue;
            std::string cn = ue::GetObjectClassName(v);
            if (!dev && cn.find("DeviceComponent") != std::string::npos) dev = v;
            if (!con && cn.find("ConsumableComponent") != std::string::npos) con = v;
        }
        listSlots("Devices", dev, es2off::UDeviceComponent::DeviceSlots, es2off::FDeviceInfo::DeviceItem, es2off::FDeviceInfo::__size);
        listSlots("Consumables", con, es2off::UConsumableComponent::ConsumableSlots, es2off::FConsumableInfo::ConsumableItem, es2off::FConsumableInfo::__size);

        // and the ship item itself, which is what the equipment UI hangs everything off
        void* sd = reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData;
        UObject* shipItem = UE_FIELD(UObject*, sd, es2off::FShipData::ShipItemInstance);
        UObject* inv = UE_FIELD(UObject*, sd, es2off::FShipData::Inventory);
        // What the components were *supposed* to read: the inventory arrays themselves.
        if (inv && IsValidObject(inv)) {
            RawArray& d = UE_FIELD(RawArray, inv, es2off::UInventory::Devices);
            RawArray& c = UE_FIELD(RawArray, inv, es2off::UInventory::Consumables);
            out += Format("  Inventory.Devices=%d Consumables=%d\n", d.Num, c.Num);
            for (int i = 0; i < d.Num && i < 8; ++i) {
                UObject* it = ((UObject**)d.Data)[i];
                out += Format("    inv.dev[%d] %s\n", i, it && IsValidObject(it)
                              ? UE_FIELD(FName, it, es2off::UItem::ItemTemplateID).ToString().c_str() : "NULL");
            }
            for (int i = 0; i < c.Num && i < 8; ++i) {
                UObject* it = ((UObject**)c.Data)[i];
                out += Format("    inv.con[%d] %s\n", i, it && IsValidObject(it)
                              ? UE_FIELD(FName, it, es2off::UItem::ItemTemplateID).ToString().c_str() : "NULL");
            }
        }
        out += Format("  ShipItemInstance: %s | Inventory: %s\n",
                      shipItem && IsValidObject(shipItem) ? UE_FIELD(FName, shipItem, es2off::UItem::ItemTemplateID).ToString().c_str() : "NULL",
                      inv && IsValidObject(inv) ? GetName(inv).c_str() : "NULL");
    } else if (sub == "repair") {
        // Hull does not regenerate in ES2, so a save parked at 1% starts every session one hit from
        // death. Run on the HOST: it owns every player's pawn, and repairing a client's own copy would
        // just be overwritten by the next HP mirror a tenth of a second later.
        if (coop::CurrentRole() == coop::Role::Client) { out += "run this on the host — it owns every pawn\n"; return; }
        std::string who = a.size() > 2 ? a[2] : "all";
        for (auto* pl : players::All()) {
            if (who != "all" && pl->id != atoi(who.c_str())) continue;
            if (!pl->pawn) continue;
            for (const char* cls : {"HealthComponent", "ArmorComponent", "ShieldComponent"}) {
                if (UObject* comp = ComponentOfClass(pl->pawn, cls)) {
                    if (UFunction* fn = FindFunction(comp, "SetCurrentHitpointsWithRatio")) {
                        float r = 1.f; ProcessEvent(comp, fn, &r);
                    }
                }
            }
            out += Format("repaired player %d (%s)\n", pl->id, GetName((UObject*)pl->pawn).c_str());
        }
    } else if (sub == "repairjoin") {
        if (a.size() > 2) g_repairOnJoin = a[2] == "1";
        out += Format("repairOnJoin=%d\n", (int)g_repairOnJoin);
    } else if (sub == "rate") {
        if (a.size() > 2 && atoi(a[2].c_str()) > 0) g_chunksPerTick = atoi(a[2].c_str());
        out += Format("chunksPerTick=%d\n", g_chunksPerTick);
    } else if (sub == "on")  { g_enabled = true;  out += "loadout substitution ON\n"; }
    else if (sub == "off") { g_enabled = false; out += "loadout substitution OFF\n"; }
    else out += "usage: shipdata [info|export|send|stash|apply <id>|weapons|devices|local|tweak <a> <b>|repair [id|all]|repairjoin 0/1|rate N|on|off]\n";
}

void Register() {
    console::Register("reticle", "reticle - why the client's reticle is or is not updating", CmdReticle);
    console::Register("shipdata", "shipdata [info|export|send|stash|apply <id>|weapons|devices|local|repair [id|all]|repairjoin 0/1|rate N|on|off] - per-player ship loadout", CmdShipData);
    console::Register("ships", "ships [index|buy [n] [mode]|sell n] - list the ships this player owns / pick the one to fly", CmdShips);
}

void OnInit() {
    hooks::Install("UInventoryLib::GetCurrentShip", es2rva::UInventoryLib_GetCurrentShip, (void*)&H_GetCurrentShip, (void**)&o_GetCurrentShip);
    hooks::Install("AESPawn::PreInitializeComponents", es2rva::AESPawn_PreInitializeComponents,
                   (void*)&H_PreInitComponents, (void**)&o_PreInitComponents);
    hooks::Install("AESPawn::PostInitializeComponents", es2rva::AESPawn_PostInitializeComponents,
                   (void*)&H_PostInitComponents, (void**)&o_PostInitComponents);
    hooks::Install("AESPawn::BeginPlay", es2rva::AESPawn_BeginPlay, (void*)&H_BeginPlay, (void**)&o_BeginPlay);
    hooks::Install("UGameplayLib::RepairCurrentPlayerShip", es2rva::UGameplayLib_RepairCurrentPlayerShip, (void*)&H_RepairShip, (void**)&o_RepairShip);
    hooks::Install("UGameplayLib::RepairCurrentPlayerShipCompletely", es2rva::UGameplayLib_RepairCurrentPlayerShipCompletely,
                   (void*)&H_RepairCompletely, (void**)&o_RepairCompletely);
    hooks::Install("APawn::EndPlay", es2rva::APawn_EndPlay, (void*)&H_PawnEndPlay, (void**)&o_PawnEndPlay);
}

// client: send our ship once we are connected and flying
void MaybeSendOnJoin() {
    if (g_sentThisSession) return;
    // Don't wait for a pawn: the export reads this process's UPlayerData (via GetCurrentShip), not the
    // pawn, so a pawn is not a precondition — and waiting for one delayed the whole loadout by the time
    // it took the host to spawn and replicate a placeholder ship. The real precondition is simply that
    // the export succeeds, so gate on that and retry next tick if the player data is not ready yet.
    // Latching before the attempt (as this used to) meant a single early failure was never retried.
    if (!StartSend()) return;
    g_sentThisSession = true;
}
void ResetSession() {
    g_sentThisSession = false; g_sendChunks.clear(); g_sendNext = 0;
    g_awaitAck = false; g_ackWait = 0; g_resends = 0;
    g_sentShip.clear(); g_menuOpen = g_visitedStation = false; g_menuClosedFor = 0; g_repairs.clear();
    g_ammoSeen.clear(); g_ammoSent.clear(); g_ammoStillFor = g_ammoSentAgo = 0;
    g_stash.clear(); g_stashOwner.clear(); g_recvBuf.clear(); g_respawn.clear(); g_applied.clear(); g_condition.clear();
}
// The "done for this pawn" latches compare raw pointers. After a map change the allocator can hand
// the new pawn the old address, and the HUD (which lives under the GameInstance and survives the
// travel) would then never be rebound, nor the weapons rebuilt.
void OnWorldChanged() {
    g_showQueue.clear(); g_shown.clear(); g_hostShipPawn = nullptr; g_others.clear(); g_dressed.clear();   // new PlayerStates
    g_builtFor = nullptr;
    g_lastHudPawn = nullptr;
    g_reticleNext = 0;
    g_filledPawns.clear();
}
}
