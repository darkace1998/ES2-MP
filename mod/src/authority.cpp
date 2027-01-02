// Host authority enforcement on the client side:
//   * instrument every actor spawn (which class, and whether it came from replication)
//   * optionally block the client's own gameplay code from spawning NPCs/projectiles,
//     so only the host's replicated actors exist.
//
// UWorld::SpawnActor(UClass*, const FTransform*, const FActorSpawnParameters&) is THE funnel:
// the (vector,rotator) overload and SpawnActorAbsolute both forward into it (verified by disassembly).
// Replication-driven spawns (UActorChannel) set FActorSpawnParameters::bRemoteOwned; gameplay spawns do not.
#include "authority.h"
#include "console.h"
#include "ue.h"
#include "log.h"
#include "hooks.h"
#include <windows.h>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdlib>

using namespace ue;
using es2coop::Format;

namespace authority {

using Fn_SpawnActor_T = AActor* (*)(UWorld*, UClass*, const FTransform*, const void* params);
static Fn_SpawnActor_T o_SpawnActor = nullptr;

// AESHUD::Tick dereferences the local player pawn without a null check. In multiplayer the pawn is
// briefly absent (respawn with a different ship, death, travel), which crashed the client. Skip the
// tick during those gaps instead of letting it fault.
using Fn_HudTick = void (*)(void* hud, float dt);
static Fn_HudTick o_HudTick = nullptr;
static uint64_t g_hudSkipped = 0;
static void H_HudTick(void* hud, float dt) {
    UWorld* w = GetWorld();
    if (w) {
        APlayerController* pc = GetFirstLocalPlayerController(w);
        if (!pc || UE_FIELD(void*, pc, es2off::AController::Pawn) == nullptr) {
            if (++g_hudSkipped % 120 == 1) LOGF("[authority] HUD tick skipped (no local pawn) x%llu", (unsigned long long)g_hudSkipped);
            return;
        }
    }
    o_HudTick(hud, dt);
}

// HUD markers on a client. ES2 updates them through HUDMarkerOptimization: markers register with it and a
// worker thread (FHUDMarkerRunner) runs TickInternalBlueprintLogic on each. It hangs off AESGameModeBase,
// which a client does not have, and all three entry points read it without a null check -- the first marker
// to register killed the client. Without a game mode, do the same work here on the game thread: keep the
// widgets RegisterForAsync caches, and run both ticks from TickAsyncMaybe, which each marker's graph calls
// every frame.
using Fn_MarkerRegister = void (*)(UObject* w, UObject* speaker, UObject* bg, UObject* grade, UObject* risk, UObject* influence, bool elite);
using Fn_MarkerVoid = void (*)(UObject* w);
static Fn_MarkerRegister o_MarkerRegister = nullptr;
static Fn_MarkerVoid o_MarkerUnregister = nullptr, o_MarkerTick = nullptr;
static uint64_t g_markersRegistered = 0, g_markerTicks = 0;
static bool HasESGameMode(UObject* ctx) {
    using Fn = void* (*)(const UObject*);
    return Rva<std::remove_pointer_t<Fn>>(es2rva::AESGameModeBase_GetESGameMode)(ctx) != nullptr;
}
static void H_MarkerRegister(UObject* w, UObject* speaker, UObject* bg, UObject* grade, UObject* risk, UObject* influence, bool elite) {
    if (HasESGameMode(w)) { o_MarkerRegister(w, speaker, bg, grade, risk, influence, elite); return; }
    namespace off = es2off::UHUDMarkerDefaultWidget;
    UE_FIELD(UObject*, w, off::CachedSpeakerIndicator) = speaker;
    UE_FIELD(UObject*, w, off::CachedMarkerBG) = bg;
    UE_FIELD(UObject*, w, off::CachedItemGradeEffect) = grade;
    UE_FIELD(UObject*, w, off::CachedLocationRiskiness) = risk;
    UE_FIELD(UObject*, w, off::CachedInfluenceIndicator) = influence;
    UE_FIELD(bool, w, off::CachedIsElite) = elite;
    if (++g_markersRegistered == 1) LOGF("[authority] no game mode: updating HUD markers on the game thread");
}
static void H_MarkerUnregister(UObject* w) { if (HasESGameMode(w)) o_MarkerUnregister(w); }
static void H_MarkerTick(UObject* w) {
    if (HasESGameMode(w)) { o_MarkerTick(w); return; }
    UWorld* world = GetWorld();
    if (!world) return;
    using Fn_TickFloat = void (*)(UObject*, float);
    Rva<std::remove_pointer_t<Fn_MarkerVoid>>(es2rva::UHUDMarkerDefaultWidget_TickInternalBlueprintLogic)(w);
    Rva<std::remove_pointer_t<Fn_TickFloat>>(es2rva::UHUDMarkerDefaultWidget_TickMissileLock)(w, UE_FIELD(float, world, es2off::UWorld::DeltaTimeSeconds));
    ++g_markerTicks;
}

static bool g_log = false;         // record a per-class spawn census
static bool g_guard = false;       // actually block client-side gameplay spawns
static bool g_guardVerbose = false;

struct Stat { uint64_t remote = 0, local = 0, blocked = 0; };
static std::map<std::string, Stat> g_stats;
static std::mutex g_statsMutex;

// class-name -> resolved once (FName::ToString allocates; the hook is hot)
static std::map<UClass*, std::string> g_nameCache;
static const std::string& ClassName(UClass* c) {
    auto it = g_nameCache.find(c);
    if (it != g_nameCache.end()) return it->second;
    return g_nameCache.emplace(c, GetName((UObject*)c)).first->second;
}

// Classes whose client-side gameplay spawns are suppressed when the guard is on.
// Matched against the class and all of its parents, so Blueprint children are covered.
static std::vector<std::string> g_blockBases = {
    "ESPawn",          // every ship: NPCs, drones, turrets  (the local player ship arrives via replication)
    "ProjectileBase",  // host-authoritative projectiles
    // NOT PickupBase: ES2's pickups never replicate, so loot.cpp spawns each client's own copy of every
    // drop the host announces -- a local, non-remote-owned spawn this guard would have blocked.
    "POISpawner",
    "SpawnComposition",
    "MissionBase",
    "MissionTaskBase",
    "MapEventManager",
    "WantedLevelManager",
    "BattleSimulator",
};
static std::vector<UClass*> g_blockClasses;    // resolved lazily from g_blockBases
static bool g_blockResolved = false;

static void ResolveBlockClasses() {
    g_blockClasses.clear();
    for (auto& n : g_blockBases) {
        UClass* c = FindClass(n);
        if (c) g_blockClasses.push_back(c);
        else LOGF("[authority] block base '%s' not found (yet)", n.c_str());
    }
    g_blockResolved = !g_blockClasses.empty();
}

static bool ShouldBlock(UClass* cls) {
    if (!g_blockResolved) ResolveBlockClasses();
    for (UClass* b : g_blockClasses) if (IsChildOf((const UStruct*)cls, (const UStruct*)b)) return true;
    return false;
}

static AActor* H_SpawnActor(UWorld* world, UClass* cls, const FTransform* t, const void* params) {
    // Fast path: only clients are policed, and only when something is enabled.
    if ((g_log || g_guard) && cls && world) {
        int nm = GetNetMode(world);
        if (nm == 3 /*NM_Client*/) {
            bool remoteOwned = params && (UE_FIELDC(uint8_t, params, es2off::FActorSpawnParameters::bRemoteOwned_off)
                                          & es2off::FActorSpawnParameters::bRemoteOwned_mask) != 0;
            bool block = false;
            if (g_guard && !remoteOwned) block = ShouldBlock(cls);
            if (g_log || block) {
                const std::string& n = ClassName(cls);
                std::lock_guard<std::mutex> lk(g_statsMutex);
                Stat& s = g_stats[n];
                if (block) ++s.blocked; else if (remoteOwned) ++s.remote; else ++s.local;
                if (block && g_guardVerbose && s.blocked < 5) LOGF("[authority] blocked client spawn of %s", n.c_str());
            }
            if (block) return nullptr;
        }
    }
    return o_SpawnActor(world, cls, t, params);
}

// ---------------------------------------------------------------- commands
static void CmdSpawnLog(const console::Args& a, std::string& out) {
    std::string sub = a.size() > 1 ? a[1] : "dump";
    if (sub == "on") { g_log = true; out += "spawn census ON\n"; }
    else if (sub == "off") { g_log = false; out += "spawn census OFF\n"; }
    else if (sub == "clear") { std::lock_guard<std::mutex> lk(g_statsMutex); g_stats.clear(); out += "cleared\n"; }
    if (sub == "dump" || sub == "on" || sub == "clear") {
        std::lock_guard<std::mutex> lk(g_statsMutex);
        out += Format("%-52s %8s %8s %8s\n", "class", "replic", "local", "blocked");
        std::vector<std::pair<std::string, Stat>> rows(g_stats.begin(), g_stats.end());
        std::sort(rows.begin(), rows.end(), [](auto& x, auto& y) { return (x.second.local + x.second.blocked) > (y.second.local + y.second.blocked); });
        for (auto& [n, s] : rows) out += Format("%-52s %8llu %8llu %8llu\n", n.c_str(), (unsigned long long)s.remote, (unsigned long long)s.local, (unsigned long long)s.blocked);
        out += Format("(%d distinct classes; log=%d guard=%d)\n", (int)rows.size(), (int)g_log, (int)g_guard);
    }
}

static void CmdGuard(const console::Args& a, std::string& out) {
    if (a.size() > 1) {
        if (a[1] == "on") { g_guard = true; ResolveBlockClasses(); }
        else if (a[1] == "off") g_guard = false;
        else if (a[1] == "verbose") g_guardVerbose = (a.size() > 2 && a[2] == "1");
        else if (a[1] == "add" && a.size() > 2) { g_blockBases.push_back(a[2]); ResolveBlockClasses(); }
        else if (a[1] == "del" && a.size() > 2) { g_blockBases.erase(std::remove(g_blockBases.begin(), g_blockBases.end(), a[2]), g_blockBases.end()); ResolveBlockClasses(); }
    }
    if (!g_blockResolved) ResolveBlockClasses();
    out += Format("guard=%s verbose=%d (client-side gameplay spawns of these bases are blocked)\n", g_guard ? "ON" : "off", (int)g_guardVerbose);
    for (size_t i = 0; i < g_blockBases.size(); ++i) {
        UClass* c = FindClass(g_blockBases[i]);        // g_blockClasses skips the unresolved ones, so its indexes differ
        out += Format("  %-24s %s\n", g_blockBases[i].c_str(), c ? GetPathName((UObject*)c).c_str() : "(unresolved)");
    }
}

// ---------------------------------------------------------------- remote-player UI census
//
// A listen server builds a full ES2 UI for EVERY player controller it owns, including the remote ones it
// will never draw: one client join adds ~500k widget objects to the host (measured: Image +75k,
// OverlaySlot +70k, HorizontalBoxSlot +56k, and thousands of WG_Inventory_Slot_C / WG_ItemAttribute_C /
// WG_Placement_Hint_C), and a forced GC frees none of it -- they stay referenced. Two joins put the host
// over UE's 2,162,688 UObject ceiling and it dies with "Maximum number of UObjects exceeded".
//
// UWidgetBlueprintLibrary::Create is the Blueprint "Create Widget" node and takes the owning controller,
// so it can tell a remote player's UI from the host's own. ABI (verified at 0x188A740): rcx = world
// context, rdx = POINTER to the TSubclassOf (the callee does `mov rbp, [rdx]`), r8 = APlayerController*.
using Fn_WBLCreate = UObject* (*)(UObject* worldCtx, const void* widgetClass, void* pc);
static Fn_WBLCreate o_WBLCreate = nullptr;
using Fn_SpawnPCCommon = void* (*)(void* gm, int role, const void* loc, const void* rot, void* pcClass);
static Fn_SpawnPCCommon o_SpawnPCCommon = nullptr;
static bool g_uiWatch = false;
static std::map<std::string, int> g_uiCounts;
static int g_uiLocal = 0, g_uiRemote = 0, g_uiNoPC = 0;
static std::map<uint64_t, int> g_uiByFrame;   // GFrameCounter -> creations, to see if a burst is one frame
static int g_uiTrace = 0;                    // capture a backtrace for the next N creations
static bool g_uiBlockRemote = true;          // the fix: no UI for a remote player's controller
static bool g_uiSuppress = false;            // set only while a remote PC's BeginPlay runs
static uint64_t g_uiBlocked = 0;

static UObject* H_WBLCreate(UObject* worldCtx, const void* widgetClass, void* pc) {
    if (g_uiWatch) {
        UClass* cls = widgetClass ? *(UClass**)widgetClass : nullptr;
        ++g_uiCounts[cls ? GetName((UObject*)cls) : "(null class)"];
        if (!pc) ++g_uiNoPC;
        else if (UE_FIELD(void*, pc, es2off::APlayerController::NetConnection)) ++g_uiRemote;
        else ++g_uiLocal;
        // A burst that runs into the object limit kills the game inside this very frame, so report it as it grows.
        const int inFrame = ++g_uiByFrame[*Rva<uint64_t>(es2rva::GFrameCounter)];
        if (inFrame % 1000 == 0) {
            std::vector<std::pair<int, std::string>> top;
            for (const auto& [name, count] : g_uiCounts) top.push_back({count, name});
            std::sort(top.rbegin(), top.rend());
            std::string line = Format("[uiwatch] %d widgets in one frame:", inFrame);
            for (size_t i = 0; i < top.size() && i < 8; ++i) line += Format(" %s=%d", top[i].second.c_str(), top[i].first);
            LOGF("%s", line.c_str());
        }
        if (g_uiTrace > 0) {
            --g_uiTrace;
            void* fr[16] = {};
            USHORT n = RtlCaptureStackBackTrace(1, 16, fr, nullptr);
            std::string line = Format("[uiwatch] create %s stack:", cls ? GetName((UObject*)cls).c_str() : "?");
            for (USHORT i = 0; i < n; ++i) {
                uintptr_t a = reinterpret_cast<uintptr_t>(fr[i]);
                if (a > g_base && a - g_base < 0xB000000) line += Format(" +%llX", (unsigned long long)(a - g_base));
            }
            LOGF("%s", line.c_str());
        }
    }
    if (g_uiSuppress) {
        ++g_uiBlocked;
        return nullptr;                       // the joining player's menu is never drawn on this machine
    }
    return o_WBLCreate(worldCtx, widgetClass, pc);
}

// A listen server spawns a PlayerController for every joining client, and ES2's BP_PlayerController
// BeginPlay graph builds the whole in-game menu (WG_Menu_Ingame_C plus its map / inventory / perk tabs)
// with no IsLocalController check -- there was never a second player to check for. That is ~1700 widgets,
// ~500k UObjects, per join, and they stay referenced: a forced GC frees none of them. Two joins put the
// host over UE's 2,162,688 object ceiling and it dies with "Maximum number of UObjects exceeded".
//
// SpawnPlayerControllerCommon is the funnel (both SpawnPlayerController overloads reach it) and it calls
// FinishSpawningActor itself, so BeginPlay -- and the whole widget burst -- happens inside this one call.
// Its ENetRole argument is the signal: ROLE_SimulatedProxy(1) is the listen server's own local player,
// ROLE_AutonomousProxy(2) is a remote joiner. The controller's NetConnection is NOT usable here; UE only
// assigns it after Login returns, so at BeginPlay time it is still null for everyone.
static void* H_SpawnPCCommon(void* gm, int role, const void* loc, const void* rot, void* pcClass) {
    const bool remote = g_uiBlockRemote && role == 2 /*ROLE_AutonomousProxy*/
                        && GetNetMode(GetWorld()) == 2 /*ListenServer*/;
    if (!remote) {
        LOGF("[uiwatch] spawning a player controller (role %d) -- keeping its UI", role);
        return o_SpawnPCCommon(gm, role, loc, rot, pcClass);
    }
    const uint64_t before = g_uiBlocked;
    g_uiSuppress = true;
    void* pc = o_SpawnPCCommon(gm, role, loc, rot, pcClass);
    g_uiSuppress = false;
    LOGF("[uiwatch] remote player controller %s (role %d): suppressed %llu menu widget(s) on the host",
         GetName((UObject*)pc).c_str(), role, (unsigned long long)(g_uiBlocked - before));
    return pc;
}

static void CmdUiWatch(const console::Args& a, std::string& out) {
    out += Format("hudMarkers without a game mode: registered=%llu ticks=%llu\n", (unsigned long long)g_markersRegistered, (unsigned long long)g_markerTicks);
    if (a.size() > 1 && (a[1] == "on" || a[1] == "off")) g_uiWatch = a[1] == "on";
    if (a.size() > 2 && a[1] == "block") g_uiBlockRemote = a[2] == "1";
    if (a.size() > 2 && a[1] == "trace") g_uiTrace = atoi(a[2].c_str());
    if (a.size() > 1 && a[1] == "clear") { g_uiCounts.clear(); g_uiByFrame.clear(); g_uiLocal = g_uiRemote = g_uiNoPC = 0; }
    out += Format("uiwatch=%d blockRemoteUI=%d (blocked %llu)  createdFor: local=%d remote=%d noController=%d  (%zu classes)\n",
                  (int)g_uiWatch, (int)g_uiBlockRemote, (unsigned long long)g_uiBlocked,
                  g_uiLocal, g_uiRemote, g_uiNoPC, g_uiCounts.size());
    std::vector<std::pair<std::string, int>> v(g_uiCounts.begin(), g_uiCounts.end());
    std::sort(v.begin(), v.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    int n = a.size() > 2 ? atoi(a[2].c_str()) : 15;
    for (int i = 0; i < (int)v.size() && i < n; ++i) out += Format("  %6d  %s\n", v[i].second, v[i].first.c_str());
    std::vector<std::pair<uint64_t, int>> f(g_uiByFrame.begin(), g_uiByFrame.end());
    std::sort(f.begin(), f.end(), [](const auto& x, const auto& y) { return x.second > y.second; });
    out += Format("busiest frames (%zu frames created widgets):\n", f.size());
    for (int i = 0; i < (int)f.size() && i < 6; ++i) out += Format("  frame %llu: %d\n", (unsigned long long)f[i].first, f[i].second);
}

// ES2 keeps the open menus in UESGameInstance::WidgetStacksInstance, which outlives every map, and empties it in
// AESGameModeBase::EndPlay. A client has no game mode, so each map it follows the host out of leaves entries behind
// whose widgets are gone. DestroyAllWidgets does not check for that and calls through null: after a single jump, a
// client that quit to the main menu crashed. Drop the dead entries before ES2 walks the list, and on arrival.
//
// WidgetStacks starts with TArray<WidgetStackEntry> m_stacks[8]; an entry is 40 bytes and starts with the widget's
// FWeakObjectPtr. Removing one leaks its TWeakPtr's reference on a dead Slate control block: a few bytes per jump.
static constexpr int kWidgetStackCount = 8, kWidgetStackEntrySize = 40;
static int DropDeadWidgets(void* stacks) {
    struct RawArray { char* Data; int32_t Num; int32_t Max; };
    int dropped = 0;
    for (int i = 0; i < kWidgetStackCount; ++i) {
        RawArray& st = reinterpret_cast<RawArray*>(stacks)[i];
        int kept = 0;
        for (int e = 0; e < st.Num; ++e) {
            char* entry = st.Data + (size_t)e * kWidgetStackEntrySize;
            const int32_t index = UE_FIELD(int32_t, entry, 0), serial = UE_FIELD(int32_t, entry, 4);
            UObject* w = serial != 0 && index >= 0 && index < NumObjects() ? ObjectAt(index) : nullptr;
            if (!w || IdOf(w).serial != serial || IsGarbage(w)) { ++dropped; continue; }
            if (kept != e) memcpy(st.Data + (size_t)kept * kWidgetStackEntrySize, entry, kWidgetStackEntrySize);
            ++kept;
        }
        st.Num = kept;
    }
    if (dropped) LOGF("[ui] dropped %d menu entr%s left over from an earlier map", dropped, dropped == 1 ? "y" : "ies");
    return dropped;
}
void PruneWidgetStacks() {
    if (UGameInstance* gi = GetGameInstance())
        DropDeadWidgets(reinterpret_cast<char*>(gi) + es2off::UESGameInstance::WidgetStacksInstance);
}
using Fn_DestroyAllWidgets = void (*)(void* stacks);
static Fn_DestroyAllWidgets o_DestroyAllWidgets = nullptr;
static void H_DestroyAllWidgets(void* stacks) {
    DropDeadWidgets(stacks);
    o_DestroyAllWidgets(stacks);
}

// And what is still open must not come along: the next map's player controller pushes its own screen in BeginPlay, ES2
// then asks the one on top for its player, who is gone, and crashes. Seen with a hint card up when a story film began.
void CloseWidgets() {
    UGameInstance* gi = GetGameInstance();
    if (!gi || !o_DestroyAllWidgets) return;
    char* stacks = reinterpret_cast<char*>(gi) + es2off::UESGameInstance::WidgetStacksInstance;
    DropDeadWidgets(stacks);
    int open = 0;
    for (int i = 0; i < kWidgetStackCount; ++i) open += UE_FIELD(int32_t, stacks, i * 16 + 8);
    if (!open) return;
    LOGF("[ui] closing %d open screen(s) before leaving the map", open);
    o_DestroyAllWidgets(stacks);
}

void Register() {
    console::Register("spawnlog", "spawnlog [on|off|dump|clear] - census of client-side actor spawns (replicated vs local)", CmdSpawnLog);
    console::Register("guard", "guard [on|off|verbose 0/1|add <Class>|del <Class>] - block client-side gameplay spawns", CmdGuard);
    console::Register("uiwatch", "uiwatch [on|off|block 0/1|clear|trace N] [topN] - census of Blueprint-created widgets, by owning controller", CmdUiWatch);
}
void OnInit() {
    hooks::Install("UWorld::SpawnActor(Transform)", es2rva::UWorld_SpawnActor_Transform, (void*)&H_SpawnActor, (void**)&o_SpawnActor);
    hooks::Install("WidgetStacks::DestroyAllWidgets", es2rva::WidgetStacks_DestroyAllWidgets, (void*)&H_DestroyAllWidgets, (void**)&o_DestroyAllWidgets);
    hooks::Install("AESHUD::Tick", es2rva::AESHUD_Tick, (void*)&H_HudTick, (void**)&o_HudTick);
    hooks::Install("UHUDMarkerDefaultWidget::RegisterForAsync", es2rva::UHUDMarkerDefaultWidget_RegisterForAsync, (void*)&H_MarkerRegister, (void**)&o_MarkerRegister);
    hooks::Install("UHUDMarkerDefaultWidget::UnregisterForAsync", es2rva::UHUDMarkerDefaultWidget_UnregisterForAsync, (void*)&H_MarkerUnregister, (void**)&o_MarkerUnregister);
    hooks::Install("UHUDMarkerDefaultWidget::TickAsyncMaybe", es2rva::UHUDMarkerDefaultWidget_TickAsyncMaybe, (void*)&H_MarkerTick, (void**)&o_MarkerTick);
    hooks::Install("UWidgetBlueprintLibrary::Create", es2rva::UWidgetBlueprintLibrary_Create,
                   (void*)&H_WBLCreate, (void**)&o_WBLCreate);
    hooks::Install("AGameModeBase::SpawnPlayerControllerCommon", es2rva::AGameModeBase_SpawnPlayerControllerCommon,
                   (void*)&H_SpawnPCCommon, (void**)&o_SpawnPCCommon);
}
bool GuardEnabled() { return g_guard; }
}
