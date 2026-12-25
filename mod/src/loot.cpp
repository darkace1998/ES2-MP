// Instanced co-op loot.
//
// ES2's pickups do not replicate at all (APickupBase never sets bReplicates), and the whole collection
// pipeline is hard-wired to local player 0: ULootCollectComponent::OnBeginOverlapCollect and
// APickupBase::OnCollect both compare the collector against UGameplayStatics::GetPlayerPawn(world, 0).
// So on a client, loot simply does not exist.
//
// Rather than fight that, we mirror the *drop* and let every machine run the untouched vanilla pipeline
// on its own local copy: the host announces "this item dropped here", each client spawns its own pickup,
// and each player's collection lands in their own UPlayerData. That is instanced loot — nobody can take
// another player's drop, which is also the friendlier co-op behaviour.
//
// WHAT is announced matters. ES2 items are procedural: two machines generating from the same template
// and level roll different stats, affixes and rarity, so "a level-12 coil gun dropped" gave the client a
// different gun from the one the host saw drop. The host therefore sends the generated item's whole
// FItemState (UItem::GetItemState -> UScriptStruct::ExportText, the same pattern loadout.cpp uses for
// ships) and the client rebuilds that exact item with UItem::CreateItemFromState before spawning its
// pickup. The template/level announcement (LOOT) stays as the fallback when the state cannot be exported.
#include "loot.h"
#include "coop.h"
#include "players.h"
#include "console.h"
#include "log.h"
#include "hooks.h"
#include "rules.h"
#include "text_chunks.h"
#include <windows.h>
#include <cstdlib>
#include <cstdio>
#include <deque>
#include <map>
#include <vector>

using namespace ue;
using es2coop::Format;

namespace loot {

using Fn_SpawnPickupFromItem   = AActor* (*)(UObject* wco, UObject* item, const FVector* loc, const FRotator* rot, bool* outOk);
using Fn_SpawnPickupFromItemID = AActor* (*)(UObject* wco, FName itemId, const FVector* loc, int level, const FRotator* rot, bool* outOk);
using Fn_SpawnPickups          = bool (*)(UObject* wco, const void* entries, const FVector* loc, const FRotator* rot, void* outPickups);
using Fn_GetFirstCargoItem     = UObject* (*)(UObject* inventory);
// Item state. GetItemState is a member returning a non-trivial struct: (this=RCX, sret=RDX), and it
// constructs into the sret buffer (verified at 0x5E9B958: `mov rcx, rdx` -> FItemState::FItemState).
using Fn_StaticStruct          = UObject* (*)();
using Fn_GetItemState          = void* (*)(UObject* item, void* sretState);
using Fn_CreateItemFromState   = UObject* (*)(const void* state);
using Fn_InitializeStruct      = void (*)(UObject* scriptStruct, void* dest, int arrayDim);
using Fn_DestroyStruct         = void (*)(UObject* scriptStruct, void* dest, int arrayDim);
using Fn_ExportText            = void (*)(UObject* scriptStruct, FString* out, const void* value, const void* defaults, UObject* owner, int portFlags, UObject* exportRootScope, bool allowNativeOverride);
using Fn_ImportText            = const wchar_t* (*)(UObject* scriptStruct, const wchar_t* buffer, void* value, UObject* owner, int portFlags, void* errorText, const FString* structName, bool allowNativeOverride);

static Fn_SpawnPickupFromItem o_SpawnPickupFromItem = nullptr;
static Fn_SpawnPickups        o_SpawnPickups = nullptr;
static Fn_SpawnPickupFromItemID o_SpawnPickupFromItemID = nullptr;

static bool g_enabled = true;
static bool g_sendState = true;          // host: announce the generated item (LOOTS), not just its template
static bool g_applying = false;          // client: we are spawning a mirrored pickup, do not re-broadcast
// SpawnPickups and SpawnPickupFromItemID both end up calling SpawnPickupFromItem, so a single drop would
// otherwise be announced several times. Only the OUTERMOST spawn call announces.
static int g_spawnDepth = 0;
struct SpawnScope { SpawnScope() { ++g_spawnDepth; } ~SpawnScope() { --g_spawnDepth; } bool outermost() const { return g_spawnDepth == 1; } };
static uint64_t g_sent = 0, g_sentState = 0, g_applied = 0, g_appliedState = 0, g_stateFailed = 0, g_skipped = 0;
// Client: drops announced by the host, waiting for the tick. Spawning a pickup runs its Blueprint
// (construction script, BeginPlay), which must never happen inside the net receive path OnClientOp is
// called on -- the same rule every other mirrored effect in the mod follows. `state` is the exported
// FItemState when the host sent one; empty means "template + level only".
struct PendingDrop { std::string tid; int level; int amount; FVector loc; std::string state; };
static std::vector<PendingDrop> g_pending;

// ---------------------------------------------------------------- item state <-> text
static constexpr size_t kStateBuf = es2off::FItemState::__size + 32;
static_assert(es2off::FItemState::__size == 464, "FItemState size changed — re-check the raw-buffer use in loot.cpp");

static UObject* ItemStateStruct() { return Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FItemState_StaticStruct)(); }

static bool ExportItemState(UObject* item, std::string& out) {
    UObject* ss = ItemStateStruct();
    if (!ss || !item || !IsValidObject(item)) return false;
    std::vector<uint8_t> buf(kStateBuf, 0);
    Rva<std::remove_pointer_t<Fn_GetItemState>>(es2rva::UItem_GetItemState)(item, buf.data());   // constructs; we own it
    FString text;
    Rva<std::remove_pointer_t<Fn_ExportText>>(es2rva::UScriptStruct_ExportText)(ss, &text, buf.data(), nullptr, nullptr, 0, nullptr, true);
    out = text.ToUtf8();
    Rva<std::remove_pointer_t<Fn_DestroyStruct>>(es2rva::UScriptStruct_DestroyStruct)(ss, buf.data(), 1);
    return !out.empty();
}

// Client: text -> a constructed FItemState -> a fresh UItem with exactly the host's rolls.
static UObject* ItemFromStateText(const std::string& text) {
    UObject* ss = ItemStateStruct();
    if (!ss) return nullptr;
    std::vector<uint8_t> buf(kStateBuf, 0);
    Rva<std::remove_pointer_t<Fn_InitializeStruct>>(es2rva::UScriptStruct_InitializeStruct)(ss, buf.data(), 1);   // ImportText needs a constructed target
    std::wstring w = es2coop::Utf8ToWide(text);
    FString name(std::string("ItemState"));
    const wchar_t* rest = Rva<std::remove_pointer_t<Fn_ImportText>>(es2rva::UScriptStruct_ImportText)(
        ss, w.c_str(), buf.data(), nullptr, 0, nullptr, &name, true);
    UObject* item = nullptr;
    if (rest && !UE_FIELD(FName, buf.data(), es2off::FItemState::ItemTemplateID).IsNone())
        item = Rva<std::remove_pointer_t<Fn_CreateItemFromState>>(es2rva::UItem_CreateItemFromState)(buf.data());
    Rva<std::remove_pointer_t<Fn_DestroyStruct>>(es2rva::UScriptStruct_DestroyStruct)(ss, buf.data(), 1);
    return (item && IsValidObject(item)) ? item : nullptr;
}

// ---------------------------------------------------------------- wire
// The exported state is far bigger than the template line (TArrays and TMaps of attributes), so it is
// chunked like loadout's ship blob: LOOTS|<drop>|<seq>|<total>|<x>|<y>|<z>|<chunk>. Location rides in
// every chunk so a chunk carries everything it needs; the last one completes the drop.
static constexpr size_t kChunk = 480;
static uint32_t g_dropSeq = 0;

// Every message is a reliable bunch, and a big kill drops many items at once, each of them several chunks:
// sent in one frame they can pass the 256 in flight that make UE drop the connection. So each player has a
// line, paced like the join snapshot (es2coop::Pacer).
struct Line { APlayerController* pc = nullptr; es2coop::Pacer pace; std::deque<std::string> msgs; };
static Line g_lines[players::kMaxPlayers];
static constexpr size_t kMaxQueued = 2000;     // per player, over half a minute's worth; beyond it whole drops are skipped
static uint64_t g_queueFull = 0;
static size_t g_largestState = 0;
static double g_now = 0;

static void Queue(const std::vector<std::string>& msgs) {
    for (auto* p : players::All()) {
        if (p->local || !p->pc) continue;
        Line& l = g_lines[p->id];
        if (l.pc != p->pc) { l = Line{}; l.pc = p->pc; }
        if (l.msgs.size() + msgs.size() > kMaxQueued) {      // never part of a drop
            if (g_queueFull++ == 0) LOGF("[loot] player %d has %zu messages waiting — skipping drops until they are through", p->id, l.msgs.size());
            continue;
        }
        l.msgs.insert(l.msgs.end(), msgs.begin(), msgs.end());
    }
}

void HostTick(float dt) {
    g_now += dt;
    for (int id = 0; id < players::kMaxPlayers; ++id) {
        Line& l = g_lines[id];
        if (!l.pc) continue;
        players::Player* p = players::ById(id);
        if (!p || p->pc != l.pc) { l = Line{}; continue; }   // gone, or the slot has a new owner
        l.pace.Tick(dt, g_now, p->rxPackets);
        for (; l.pace.Ready() && !l.msgs.empty(); l.pace.Spend()) { coop::SendToClient(l.pc, l.msgs.front()); l.msgs.pop_front(); }
    }
}

static void SendState(const std::string& state, const FVector& loc) {
    const uint32_t drop = ++g_dropSeq;
    std::vector<std::string> msgs;
    const std::vector<std::string> chunks = es2coop::SplitUtf8(state, kChunk);
    for (size_t i = 0; i < chunks.size(); ++i)
        msgs.push_back(Format("LOOTS|%u|%zu|%zu|%.1f|%.1f|%.1f|", drop, i, chunks.size(), loc.X, loc.Y, loc.Z) + chunks[i]);
    if (state.size() > g_largestState) {
        g_largestState = state.size();
        LOGF("[loot] largest item so far: %zu bytes in %zu messages", state.size(), chunks.size());
    }
    Queue(msgs);
}

static void SendTemplate(const std::string& tid, int level, int amount, const FVector& loc) {
    Queue({Format("LOOT|%s|%d|%d|%.1f|%.1f|%.1f", tid.c_str(), level, amount, loc.X, loc.Y, loc.Z)});
}

// ---------------------------------------------------------------- helpers
// The item a pickup carries: APickupBase::PickupEntry.PickupInventory -> first cargo item.
static UObject* PickupItem(AActor* pickup) {
    if (!pickup || !IsValidObject((UObject*)pickup)) return nullptr;
    UObject* inv = UE_FIELD(UObject*, pickup, es2off::APickupBase::PickupEntry + es2off::FPickupEntry::PickupInventory);
    if (!inv || !IsValidObject(inv)) return nullptr;
    UObject* item = Rva<std::remove_pointer_t<Fn_GetFirstCargoItem>>(es2rva::UInventory_GetFirstCargoItem)(inv);
    return (item && IsValidObject(item)) ? item : nullptr;
}

// Announce one drop: the exact generated item when we can, the template otherwise.
static void BroadcastItem(UObject* item, const FVector& loc) {
    if (!item || !IsValidObject(item)) return;
    std::string tid = UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString();
    if (tid.empty() || tid == "None") { ++g_skipped; return; }
    ++g_sent;
    std::string state;
    if (g_sendState && ExportItemState(item, state)) {
        SendState(state, loc);
        ++g_sentState;
        return;
    }
    SendTemplate(tid, UE_FIELD(int32_t, item, es2off::UItem::ItemLevel), UE_FIELD(int32_t, item, es2off::UItem::Amount), loc);
}

// ---------------------------------------------------------------- host hooks
// The third drop entry point, and the one ore and crystal nodes use: they drop by resource ID rather
// than from a UItem instance. It was never hooked, so mining dropped nothing on a client even though the
// client already calls this very function to spawn its own copy of a mirrored drop -- measured after
// mining a node: host 3 pickups, client 0, with the loot module reporting sent=0.
static AActor* H_SpawnPickupFromItemID(UObject* wco, FName itemId, const FVector* loc, int level,
                                       const FRotator* rot, bool* outOk) {
    SpawnScope scope;
    AActor* r = o_SpawnPickupFromItemID(wco, itemId, loc, level, rot, outOk);
    if (scope.outermost() && g_enabled && !g_applying && coop::CurrentRole() == coop::Role::Host && r && loc) {
        std::string tid = itemId.ToString();
        if (tid.empty() || tid == "None") { ++g_skipped; return r; }
        // The pickup's generated item is the drop (its amount included -- ore stacks); the id alone is
        // only what to roll from.
        if (UObject* item = PickupItem(r)) { BroadcastItem(item, *loc); return r; }
        ++g_sent;
        SendTemplate(tid, level, 1, *loc);
    }
    return r;
}

static AActor* H_SpawnPickupFromItem(UObject* wco, UObject* item, const FVector* loc, const FRotator* rot, bool* outOk) {
    SpawnScope scope;
    AActor* r = o_SpawnPickupFromItem(wco, item, loc, rot, outOk);
    if (scope.outermost() && g_enabled && !g_applying && coop::CurrentRole() == coop::Role::Host && r && loc)
        BroadcastItem(item, *loc);
    return r;
}

static bool H_SpawnPickups(UObject* wco, const void* entries, const FVector* loc, const FRotator* rot, void* outPickups) {
    SpawnScope scope;
    bool r = o_SpawnPickups(wco, entries, loc, rot, outPickups);
    if (!scope.outermost() || !g_enabled || g_applying || coop::CurrentRole() != coop::Role::Host || !r || !outPickups) return r;
    struct RawArray { AActor** Data; int32_t Num; int32_t Max; };
    RawArray& out = *reinterpret_cast<RawArray*>(outPickups);
    if (!out.Data || out.Num <= 0 || out.Num > 512) return r;
    for (int i = 0; i < out.Num; ++i) {
        AActor* p = out.Data[i];
        UObject* item = PickupItem(p);
        if (!item) continue;
        FTransform t = GetActorTransform(p);
        BroadcastItem(item, t.Translation);
    }
    return r;
}

// ---------------------------------------------------------------- client receive
// Chunks of a state announcement still being assembled, by the host's drop number.
struct PartialDrop { std::string text; size_t next = 0; };
static std::map<uint32_t, PartialDrop> g_partial;

static bool ReceiveStateChunk(const std::string& body) {
    // <drop>|<seq>|<total>|<x>|<y>|<z>|<chunk>  -- the chunk is everything after the 6th bar
    unsigned drop = 0; size_t seq = 0, total = 0; double x = 0, y = 0, z = 0;
    if (sscanf(body.c_str(), "%u|%zu|%zu|%lf|%lf|%lf|", &drop, &seq, &total, &x, &y, &z) != 6) return true;
    size_t pos = 0;
    for (int bars = 0; bars < 6; ++bars) {
        pos = body.find('|', pos);
        if (pos == std::string::npos) return true;
        ++pos;
    }
    if (g_partial.size() > 64) g_partial.clear();             // a drop that never completed: do not grow forever
    PartialDrop& d = g_partial[drop];
    if (seq == 0) d = PartialDrop{};                          // a restarted host counts from 1 again
    if (seq != d.next) { g_partial.erase(drop); return true; } // the channel is reliable+ordered; anything else is a restart
    d.text += body.substr(pos);
    ++d.next;
    if (d.next < total) return true;
    if (g_pending.size() < 256) g_pending.push_back(PendingDrop{std::string(), 0, 1, FVector{x, y, z}, std::move(d.text)});
    g_partial.erase(drop);
    return true;
}

// New world or new session: what was on its way belonged to the old one.
void Reset() {
    g_partial.clear();
    g_pending.clear();
    for (Line& l : g_lines) l = Line{};
}

bool OnClientOp(const std::string& op, const std::string& body) {
    if (op == "LOOTS") return g_enabled ? ReceiveStateChunk(body) : true;
    if (op != "LOOT") return false;
    if (!g_enabled) return true;
    char tid[128] = {0};
    int level = 0, amount = 1;
    double x = 0, y = 0, z = 0;
    if (sscanf(body.c_str(), "%127[^|]|%d|%d|%lf|%lf|%lf", tid, &level, &amount, &x, &y, &z) < 6) return true;
    if (g_pending.size() < 256) g_pending.push_back(PendingDrop{tid, level, amount, FVector{x, y, z}, std::string()});
    return true;
}

// Client, on the game thread: spawn our own copy of each announced drop through the vanilla path.
void ClientTick() {
    if (g_pending.empty()) return;
    std::vector<PendingDrop> due;
    due.swap(g_pending);
    UWorld* w = GetWorld();
    if (!w) return;
    for (const PendingDrop& d : due) {
        FVector loc = d.loc;
        FRotator rot{};
        bool ok = false;
        AActor* p = nullptr;
        std::string what = d.tid;
        g_applying = true;
        if (!d.state.empty()) {
            // The host's exact item: same rolls, same rarity, same amount.
            if (UObject* item = ItemFromStateText(d.state)) {
                what = UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString();
                p = Rva<std::remove_pointer_t<Fn_SpawnPickupFromItem>>(es2rva::UGameplayLib_SpawnPickupFromItem)(
                    (UObject*)w, item, &loc, &rot, &ok);
                if (p) ++g_appliedState;
            } else {
                ++g_stateFailed;
                LOGF("[loot] could not rebuild a mirrored item from its state (%zu chars) — dropped", d.state.size());
            }
        } else {
            p = Rva<std::remove_pointer_t<Fn_SpawnPickupFromItemID>>(es2rva::UGameplayLib_SpawnPickupFromItemID)(
                (UObject*)w, FName::Make(d.tid), &loc, d.level, &rot, &ok);
            // A stacked drop (ore) is one pickup carrying N: the id-based spawn generates a single one,
            // so put the host's count on the generated item.
            if (p && d.amount > 1) if (UObject* item = PickupItem(p)) UE_FIELD(int32_t, item, es2off::UItem::Amount) = d.amount;
        }
        g_applying = false;
        if (p) {
            SetActorTransform(p, [&]{ FTransform t = GetActorTransform(p); t.Translation = loc; return t; }(), false, 1);
            ++g_applied;
        }
        static int logged = 0;
        if (logged++ < 12)
            LOGF("[loot] mirrored '%s' (%s) at (%.0f %.0f %.0f) -> %s", what.c_str(),
                 d.state.empty() ? Format("template lvl %d x%d", d.level, d.amount).c_str() : "exact item",
                 loc.X, loc.Y, loc.Z, p ? GetName((UObject*)p).c_str() : "FAILED");
    }
}

// ---------------------------------------------------------------- commands
// loot item [n] -- the first n cargo items of the pickups in this world, with the rolls that must agree
// between the host and a client: template, level, rarity, seed, amount. Run it on both machines.
static void ListPickupItems(int max, std::string& out) {
    UClass* c = FindClass("/Script/ES2.PickupBase");
    if (!c) { out += "no PickupBase class\n"; return; }
    int shown = 0;
    for (AActor* p : GetAllActorsOfClass(GetWorld(), c)) {
        if (shown >= max) break;
        UObject* item = PickupItem(p);
        if (!item) continue;
        FTransform t = GetActorTransform(p);
        out += Format("  %-22s lvl=%d rarity=%d seed=%d amount=%d at (%.0f %.0f %.0f)\n",
                      UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString().c_str(),
                      UE_FIELD(int32_t, item, es2off::UItem::ItemLevel), (int)UE_FIELD(uint8_t, item, es2off::UItem::Rarity),
                      UE_FIELD(int32_t, item, es2off::UItem::Seed), UE_FIELD(int32_t, item, es2off::UItem::Amount),
                      t.Translation.X, t.Translation.Y, t.Translation.Z);
        ++shown;
    }
    if (!shown) out += "  (no pickups with an item)\n";
}

static void CmdLoot(const console::Args& a, std::string& out) {
    if (a.size() > 2 && a[1] == "on")  g_enabled = a[2] == "1";
    if (a.size() > 1 && a[1] == "off") g_enabled = false;
    if (a.size() > 2 && a[1] == "state") g_sendState = a[2] == "1";
    if (a.size() > 1 && a[1] == "items") { ListPickupItems(a.size() > 2 ? atoi(a[2].c_str()) : 20, out); return; }
    if (a.size() > 3 && a[1] == "test") {
        // loot test <templateId> <level> : spawn one locally (host will mirror it to clients)
        UWorld* w = GetWorld();
        APlayerController* pc = GetFirstLocalPlayerController(w);
        AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
        if (!w || !pawn) { out = "no pawn\n"; return; }
        FTransform t = GetActorTransform(pawn);
        FVector loc{t.Translation.X + 1500, t.Translation.Y, t.Translation.Z};
        FRotator rot{};
        bool ok = false;
        AActor* p = Rva<std::remove_pointer_t<Fn_SpawnPickupFromItemID>>(es2rva::UGameplayLib_SpawnPickupFromItemID)(
            (UObject*)w, FName::Make(a[2]), &loc, atoi(a[3].c_str()), &rot, &ok);
        out += Format("spawned %s ok=%d at (%.0f %.0f %.0f)\n", p ? GetName((UObject*)p).c_str() : "nothing", (int)ok, loc.X, loc.Y, loc.Z);
        if (UObject* item = PickupItem(p))
            out += Format("  item seed=%d rarity=%d lvl=%d\n", UE_FIELD(int32_t, item, es2off::UItem::Seed),
                          (int)UE_FIELD(uint8_t, item, es2off::UItem::Rarity), UE_FIELD(int32_t, item, es2off::UItem::ItemLevel));
        // no explicit broadcast here: the spawn hook inside this call already announced it
    }
    UClass* c = FindClass("/Script/ES2.PickupBase");
    int n = c ? (int)GetAllActorsOfClass(GetWorld(), c).size() : -1;
    out += Format("loot mirroring=%d sendState=%d | sent=%llu (exact %llu) applied=%llu (exact %llu) stateFailed=%llu skipped=%llu | pickups in this world: %d\n"
                  "  largest item=%zu bytes queueFull=%llu waiting=",
                  (int)g_enabled, (int)g_sendState, (unsigned long long)g_sent, (unsigned long long)g_sentState,
                  (unsigned long long)g_applied, (unsigned long long)g_appliedState, (unsigned long long)g_stateFailed,
                  (unsigned long long)g_skipped, n, g_largestState, (unsigned long long)g_queueFull);
    size_t waiting = 0;
    for (const Line& l : g_lines) waiting += l.msgs.size();
    out += Format("%zu\n", waiting);
}

void Register() {
    console::Register("loot", "loot [on 0/1|off|state 0/1|items [n]|test <templateId> <level>] - instanced co-op loot status", CmdLoot);
}
void OnInit() {
    hooks::Install("UGameplayLib::SpawnPickupFromItem", es2rva::UGameplayLib_SpawnPickupFromItem,
                   (void*)&H_SpawnPickupFromItem, (void**)&o_SpawnPickupFromItem);
    hooks::Install("UGameplayLib::SpawnPickupFromItemID", es2rva::UGameplayLib_SpawnPickupFromItemID,
                   (void*)&H_SpawnPickupFromItemID, (void**)&o_SpawnPickupFromItemID);
    hooks::Install("UGameplayLib::SpawnPickups", es2rva::UGameplayLib_SpawnPickups,
                   (void*)&H_SpawnPickups, (void**)&o_SpawnPickups);
}
}
