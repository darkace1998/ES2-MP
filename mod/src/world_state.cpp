// Shared world state for co-op: mission/objective progress, dialog lines, and kill XP.
//
// Architecture (derived from the PDB, see docs/research/05-missions-loot.md):
//
//  * Mission actors and all mission Blueprint logic only ever exist on the HOST, because AESGameModeBase
//    is null on a network client. There is nothing to suppress client-side.
//  * Mission state does not live in those actors: it lives in UPlayerData::MissionSaveState, an array of
//    FTaskSaveGameData. Each machine has its own UPlayerData (it is a per-process singleton).
//  * Every mutation of that state funnels through UMissionLib::UpdateTaskInPlayerData, so one host-side
//    hook observes all mission progress.
//  * The client's mission log and world indicators are 100% data-driven from its own UPlayerData, so
//    mirroring the records and then calling UMapLib::RefreshMissionAndWaypointIndicators is enough — no
//    mission actor has to exist on the client.
//  * Dialog funnels through UDialogManager::EnqueueDialog; XP-on-kill through UXPComponent::OwnerHealthDepleted.
#include "world_state.h"
#include "coop.h"
#include "players.h"
#include "console.h"
#include "log.h"
#include "hooks.h"
#include "rules.h"
#include <windows.h>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <cstring>

using namespace ue;
using es2coop::Format;

namespace world_state {

// ---------------------------------------------------------------- engine bindings
using Fn_UpdateTaskInPlayerData = void (*)(void* task, bool a, bool b);
using Fn_FindTaskInPlayerData   = void* (*)(FName taskId);                       // -> FTaskSaveGameData*
using Fn_RefreshIndicators      = void (*)();
using Fn_EnqueueDialogMember    = bool (*)(void* self, FName dialogId, const void* finishedDelegate, float delay, int type, int behavior, bool playOnce);
using Fn_EnqueueDialogStatic    = void (*)(bool* outOk, FName dialogId, float delay, int type, int behavior, bool playOnce);
using Fn_AddXP                  = bool (*)(float xp, bool a, bool b, float c);
using Fn_OnMissionCompleted     = void (*)(void* playerData, void* mission);
using Fn_ChangeTrackedMission   = void (*)(FName missionId, bool track);
using Fn_GetPlayerData          = UObject* (*)();
using Fn_DialogGetSingleton     = UObject* (*)(bool bMenu);
using Fn_AddNonItemRewards      = void (*)(const void* rewards, const void* missionType, const void* factionGroup, const void* name);
using Fn_ChangeCredits          = void (*)(int delta, int transferType, bool a, bool b);
using Fn_IncJobScore            = void (*)(int amount);
using Fn_AddItemToInventory     = bool (*)(UObject* item, bool b);

static Fn_UpdateTaskInPlayerData o_UpdateTask = nullptr;
static Fn_EnqueueDialogMember    o_EnqueueDialog = nullptr;
static Fn_OnMissionCompleted     o_OnMissionCompleted = nullptr;
static Fn_ChangeTrackedMission   o_ChangeTrackedMission = nullptr;
static Fn_AddNonItemRewards      o_AddNonItemRewards = nullptr;
static Fn_AddItemToInventory     o_AddItemToInventory = nullptr;

// ---------------------------------------------------------------- state
struct TaskSnapshot { int state = -1, stage = -1, progress = -1; uint64_t loc = 0, station = 0; std::string id, locStr, stationStr; };
// Keyed by the FName's raw 64-bit value: this hook runs on the per-frame mission paths, so the hot path
// must not build a std::string on every call.
static std::map<uint64_t, TaskSnapshot> g_taskCache;
static inline uint64_t NameKey(const FName& n) { return ((uint64_t)n.ComparisonIndex << 32) | n.Number; }

static bool g_syncMissions = true;
static bool g_syncDialog = true;
static bool g_syncXP = true;
static bool g_syncRewards = true;
static bool g_logItems = false;      // observability only: who grants items, and on which machine
static uint64_t g_rewardSent = 0, g_rewardApplied = 0;
static bool g_applying = false;          // re-entrancy guard for our own writes
static uint64_t g_taskSent = 0, g_taskApplied = 0, g_dlgSent = 0, g_dlgApplied = 0;
static float g_xpApplied = 0;
static bool g_indicatorsDirty = false;
static double g_refreshAccum = 0;
// Join snapshots, paced: every entry is one reliable ClientMessage bunch on the joiner's controller
// channel, and UE drops a connection whose channel has more than 256 reliable bunches in flight. So what
// counts is how many go out per round trip, and not per frame (8 a tick was 1900/s at 240 fps). A joiner
// also acknowledges nothing for the seconds its level takes to load, when any rate piles up. Its ship's
// transforms (20 a second) show that it is awake: no transforms, no snapshot.
struct JoinSnapshot {
    APlayerController* pc;
    std::vector<std::string> msgs;
    size_t next = 0;
    es2coop::Pacer pace;
};
static std::vector<JoinSnapshot> g_joinQueue;
static uint64_t g_snapshotSent = 0;

// Client ops replayed on the tick instead of in the receive path (see OnClientOp).
static std::vector<std::pair<std::string, std::string>> g_deferred;
// ---------------------------------------------------------------- records the client does not have
// A client only applies MT deltas to task records its own save already holds; a task the host's save has
// and the client's does not (the players are at different points of the campaign) used to be skipped for
// the whole session. The client now asks for it (MREQ|<id>), the host exports its FTaskSaveGameData
// (UScriptStruct::ExportText -- the record carries TArray/TMap members, so text is the safe transport,
// as for ships and loot) and sends it chunked behind the join snapshot (MREC|<id>|<seq>|<total>|<chunk>),
// and the client imports it and appends it to UPlayerData::MissionSaveState through ES2's own
// TArray<FTaskSaveGameData>::Insert, which allocates and copy-constructs properly.
using Fn_StaticStruct     = UObject* (*)();
using Fn_InitializeStruct = void (*)(UObject* scriptStruct, void* dest, int arrayDim);
using Fn_DestroyStruct    = void (*)(UObject* scriptStruct, void* dest, int arrayDim);
using Fn_ExportText       = void (*)(UObject* scriptStruct, FString* out, const void* value, const void* defaults, UObject* owner, int portFlags, UObject* exportRootScope, bool allowNativeOverride);
using Fn_ImportText       = const wchar_t* (*)(UObject* scriptStruct, const wchar_t* buffer, void* value, UObject* owner, int portFlags, void* errorText, const FString* structName, bool allowNativeOverride);
using Fn_TaskArrayInsert  = int (*)(void* thisArray, const void* items, int index);   // (this, items, index), verified at 0x5FE9954
static constexpr size_t kRecordChunk = 480;
static constexpr double kRequestRetry = 30.0;     // s before the same missing record is asked for again
static double g_wsNow = 0;
static std::map<std::string, double> g_requested;         // client: id -> when we asked
static std::map<std::string, std::string> g_latestMT;     // client: newest MT body per requested id
static std::map<std::string, std::string> g_recordParts;  // client: id -> chunks so far
static std::vector<std::pair<std::string, std::string>> g_recordsDue;   // client: (id, text) for the tick
static uint64_t g_recordsRequested = 0, g_recordsServed = 0, g_recordsAdded = 0, g_recordsFailed = 0;

static UObject* TaskStruct() { return Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FTaskSaveGameData_StaticStruct)(); }
static void* FindRecord(const std::string& id) {
    return Rva<std::remove_pointer_t<Fn_FindTaskInPlayerData>>(es2rva::UMissionLib_FindTaskInPlayerData)(FName::Make(id));
}

// Client: ask once per kRequestRetry for a record we lack, remembering the update that prompted it.
static void RequestRecord(const std::string& id, const std::string& mtBody) {
    g_latestMT[id] = mtBody;
    auto it = g_requested.find(id);
    if (it != g_requested.end() && g_wsNow - it->second < kRequestRetry) return;
    if (g_requested.size() > 2048) g_requested.clear();
    g_requested[id] = g_wsNow;
    if (coop::SendToServer("MREQ|" + id)) ++g_recordsRequested;
}

static JoinSnapshot* QueueFor(APlayerController* pc) {
    for (auto& e : g_joinQueue) if (e.pc == pc) return &e;
    g_joinQueue.push_back(JoinSnapshot{pc, {}});
    return &g_joinQueue.back();
}

// Host: export our record and queue it for that player behind anything already queued for them.
static void ServeRecord(APlayerController* pc, const std::string& id) {
    void* rec = FindRecord(id);
    UObject* ss = TaskStruct();
    if (!rec || !ss) { LOGF("[world] %s asked for task '%s', which this save has no record of", GetName((UObject*)pc).c_str(), id.c_str()); return; }
    FString text;
    Rva<std::remove_pointer_t<Fn_ExportText>>(es2rva::UScriptStruct_ExportText)(ss, &text, rec, nullptr, nullptr, 0, nullptr, true);
    const std::string t = text.ToUtf8();
    if (t.empty()) return;
    std::vector<std::string> parts;
    for (size_t off = 0; off < t.size(); ) {
        size_t n = t.size() - off;
        if (n > kRecordChunk) n = kRecordChunk;
        if (off + n < t.size()) while (n > 1 && ((unsigned char)t[off + n] & 0xC0) == 0x80) --n;   // UTF-8 boundary
        parts.push_back(t.substr(off, n));
        off += n;
    }
    JoinSnapshot* q = QueueFor(pc);
    for (size_t i = 0; i < parts.size(); ++i)
        q->msgs.push_back(Format("MREC|%s|%zu|%zu|", id.c_str(), i, parts.size()) + parts[i]);
    ++g_recordsServed;
}

// Client: a chunk of a record. The id has no '|' (it is an FName), the chunk is everything after the 4th.
static bool ReceiveRecordChunk(const std::string& body) {
    size_t b1 = body.find('|'); if (b1 == std::string::npos) return true;
    size_t b2 = body.find('|', b1 + 1); if (b2 == std::string::npos) return true;
    size_t b3 = body.find('|', b2 + 1); if (b3 == std::string::npos) return true;
    const std::string id = body.substr(0, b1);
    const size_t seq = strtoul(body.c_str() + b1 + 1, nullptr, 10), total = strtoul(body.c_str() + b2 + 1, nullptr, 10);
    std::string& acc = g_recordParts[id];
    if (seq == 0) acc.clear();
    acc += body.substr(b3 + 1);
    if (seq + 1 < total) return true;
    if (g_recordsDue.size() < 512) g_recordsDue.emplace_back(id, std::move(acc));
    g_recordParts.erase(id);
    return true;
}

static bool ApplyTask(const std::string& body);
static bool ApplyCutscene(const std::string& body, bool play);   // cutscenes section, below
static void DrainCutscenes();
static void WatchHostCutscene();
static void ResetCutscenes();

// Client, on the tick: build the record and append it to our own save state.
static bool AddRecord(const std::string& id, const std::string& text) {
    if (FindRecord(id)) return true;                         // appeared meanwhile: nothing to add
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    UObject* ss = TaskStruct();
    if (!pd || !ss) return false;
    void* mem = Malloc(es2off::FTaskSaveGameData::__size, 16);
    memset(mem, 0, es2off::FTaskSaveGameData::__size);
    Rva<std::remove_pointer_t<Fn_InitializeStruct>>(es2rva::UScriptStruct_InitializeStruct)(ss, mem, 1);
    std::wstring w = es2coop::Utf8ToWide(text);
    FString name(std::string("TaskSaveGameData"));
    const wchar_t* rest = Rva<std::remove_pointer_t<Fn_ImportText>>(es2rva::UScriptStruct_ImportText)(ss, w.c_str(), mem, nullptr, 0, nullptr, &name, true);
    bool ok = rest && UE_FIELD(FName, mem, es2off::FTaskSaveGameData::TaskID) == FName::Make(id);
    if (ok) {
        struct { void* Data; int32_t Num, Max; } one{mem, 1, 1};
        g_applying = true;
        Rva<std::remove_pointer_t<Fn_TaskArrayInsert>>(es2rva::TArray_FTaskSaveGameData_Insert)(
            reinterpret_cast<char*>(pd) + es2off::UPlayerData::MissionSaveState, &one,
            UE_FIELD(TArray<char>, pd, es2off::UPlayerData::MissionSaveState).Num);
        g_applying = false;
    }
    Rva<std::remove_pointer_t<Fn_DestroyStruct>>(es2rva::UScriptStruct_DestroyStruct)(ss, mem, 1);
    Free(mem);
    return ok;
}

static void DrainRecords() {
    if (g_recordsDue.empty()) return;
    std::vector<std::pair<std::string, std::string>> due;
    due.swap(g_recordsDue);
    for (auto& [id, text] : due) {
        if (!AddRecord(id, text)) { ++g_recordsFailed; LOGF("[world] could not add task record '%s' (%zu chars)", id.c_str(), text.size()); continue; }
        ++g_recordsAdded;
        g_requested.erase(id);
        LOGF("[world] added task record '%s' from the host's save", id.c_str());
        // An MT newer than the host's export can overtake the queued record; it was parked, apply it now.
        auto mt = g_latestMT.find(id);
        if (mt != g_latestMT.end()) { ApplyTask(mt->second); g_latestMT.erase(mt); }
        g_indicatorsDirty = true;
    }
}

static void ResetHudMirror();
static std::vector<std::string> g_doneWithHost;      // client: missions we did not have finished before this session
void ResetSession() {
    ResetHudMirror();
    g_taskCache.clear(); g_joinQueue.clear(); g_deferred.clear(); g_indicatorsDirty = false;
    g_requested.clear(); g_latestMT.clear(); g_recordParts.clear(); g_recordsDue.clear();
    ResetCutscenes();
    g_doneWithHost.clear();
}

// ---------------------------------------------------------------- mission mirroring
// Everyone, joiners included, is about to get this task's current values. A snapshot still waiting to go out
// has the ones from the moment of joining, and arriving second they would put the joiner's copy back.
static void DropQueuedTask(const std::string& id) {
    const std::string prefix = "MT|" + id + "|";
    for (auto& q : g_joinQueue)
        for (size_t i = q.msgs.size(); i-- > q.next; )
            if (q.msgs[i].compare(0, prefix.size(), prefix) == 0) q.msgs.erase(q.msgs.begin() + i);
}

static void BroadcastTask(void* task) {
    if (!task) return;
    FName idName = UE_FIELD(FName, task, es2off::AMissionTaskBase::MissionTaskID);
    if (idName.IsNone()) return;
    uint64_t key = NameKey(idName);
    int state    = (int)UE_FIELD(uint8_t, task, es2off::AMissionTaskBase::TaskState);
    int stage    = UE_FIELD(int32_t, task, es2off::AMissionTaskBase::StageValue);
    int progress = UE_FIELD(int32_t, task, es2off::AMissionTaskBase::ProgressValue);
    uint64_t loc = NameKey(UE_FIELD(FName, task, es2off::AMissionTaskBase::LocationID));
    uint64_t sta = NameKey(UE_FIELD(FName, task, es2off::AMissionTaskBase::StationID));

    auto it = g_taskCache.find(key);
    if (it != g_taskCache.end()) {
        const TaskSnapshot& p = it->second;
        if (p.state == state && p.stage == stage && p.progress == progress && p.loc == loc && p.station == sta)
            return;                                    // nothing changed: no allocation, no message
    }
    // Something changed: only now is it worth resolving the names to strings.
    TaskSnapshot now;
    now.state = state; now.stage = stage; now.progress = progress; now.loc = loc; now.station = sta;
    now.id = idName.ToString();
    now.locStr = UE_FIELD(FName, task, es2off::AMissionTaskBase::LocationID).ToString();
    now.stationStr = UE_FIELD(FName, task, es2off::AMissionTaskBase::StationID).ToString();
    g_taskCache[key] = now;
    ++g_taskSent;
    DropQueuedTask(now.id);
    coop::SendToAllClients(Format("MT|%s|%d|%d|%d|%s|%s", now.id.c_str(), state, stage, progress,
                                  now.locStr.c_str(), now.stationStr.c_str()));
}

static void H_UpdateTaskInPlayerData(void* task, bool a, bool b) {
    o_UpdateTask(task, a, b);
    if (!g_syncMissions || g_applying) return;
    if (coop::CurrentRole() != coop::Role::Host) return;
    if (!IsValidObject((UObject*)task)) return;
    BroadcastTask(task);
}

// Client: write the mirrored values into our own UPlayerData record for that task.
static std::set<std::string> g_following;     // client: tasks whose record here has met the host's
static uint64_t g_taskKept = 0;
void OnJoining() { g_following.clear(); }      // solo play since the last session may have moved them on
static bool ApplyTask(const std::string& body) {
    // MT|<taskId>|<state>|<stage>|<progress>|<locationId>|<stationId>
    // Split by hand: a `%[^|]` scanset fails on an EMPTY field, and an empty location (common) then
    // stopped sscanf before the station, which was silently never applied.
    std::vector<std::string> f;
    for (size_t pos = 0;;) {
        size_t bar = body.find('|', pos);
        f.push_back(body.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos));
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }
    if (f.size() < 4 || f[0].empty()) return false;
    const std::string& id = f[0];
    int state = atoi(f[1].c_str()), stage = atoi(f[2].c_str()), progress = atoi(f[3].c_str());
    const std::string loc = f.size() > 4 ? f[4] : "", station = f.size() > 5 ? f[5] : "";
    FName taskId = FName::Make(id);
    void* rec = Rva<std::remove_pointer_t<Fn_FindTaskInPlayerData>>(es2rva::UMissionLib_FindTaskInPlayerData)(taskId);
    if (!rec) {
        // The players' saves differ: ask the host for its whole record (see RequestRecord). This update
        // is parked and re-applied once the record exists.
        RequestRecord(id, body);
        return true;
    }
    // The host's save may be behind this player's. Its first word on a task must not take progress away;
    // that task stays as it is here until the host has caught up, and follows from then on -- backwards too,
    // since from there on it is this session's own mission failing or restarting.
    if (!g_following.count(id)) {
        const es2coop::TaskProgress own{UE_FIELD(uint8_t, rec, es2off::FTaskSaveGameData::TaskState),
                                        UE_FIELD(int32_t, rec, es2off::FTaskSaveGameData::Stage),
                                        UE_FIELD(int32_t, rec, es2off::FTaskSaveGameData::Progress)};
        if (es2coop::IsAhead(own, es2coop::TaskProgress{state, stage, progress})) { ++g_taskKept; return true; }
        g_following.insert(id);
    }
    g_applying = true;
    UE_FIELD(uint8_t, rec, es2off::FTaskSaveGameData::TaskState) = (uint8_t)state;
    UE_FIELD(int32_t, rec, es2off::FTaskSaveGameData::Stage) = stage;
    UE_FIELD(int32_t, rec, es2off::FTaskSaveGameData::Progress) = progress;
    if (!loc.empty())     UE_FIELD(FName, rec, es2off::FTaskSaveGameData::LocationID) = FName::Make(loc);
    if (!station.empty()) UE_FIELD(FName, rec, es2off::FTaskSaveGameData::StationID) = FName::Make(station);
    g_applying = false;
    ++g_taskApplied;
    g_indicatorsDirty = true;
    return true;
}

// UPlayerData::MissionSaveState deltas do not cover CompletedMissions, which is written only here.
static void H_OnMissionCompleted(void* playerData, void* mission) {
    o_OnMissionCompleted(playerData, mission);
    if (!g_syncMissions || g_applying || coop::CurrentRole() != coop::Role::Host) return;
    if (!mission || !IsValidObject((UObject*)mission)) return;
    FName id = UE_FIELD(FName, mission, es2off::AMissionBase::MissionTaskID);
    if (id.IsNone()) return;
    coop::SendToAllClients("MC|" + id.ToString());
}

// ...nor the tracked-mission FNames, written only here. Replaying the same call on the client lets the
// game decide which of TrackedMainMission / TrackedSideMission / TrackedJob to write.
static void H_ChangeTrackedMission(FName missionId, bool track) {
    o_ChangeTrackedMission(missionId, track);
    if (!g_syncMissions || g_applying || coop::CurrentRole() != coop::Role::Host) return;
    if (missionId.IsNone()) return;
    coop::SendToAllClients(Format("TRK|%s|%d", missionId.ToString().c_str(), (int)track));
}

bool FinishedWithHost(const std::string& id) { return std::find(g_doneWithHost.begin(), g_doneWithHost.end(), id) != g_doneWithHost.end(); }
static bool ApplyMissionCompleted(const std::string& body) {
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    if (!pd || body.empty()) return true;
    FName id = FName::Make(body);
    TArray<FName>& done = UE_FIELD(TArray<FName>, pd, es2off::UPlayerData::CompletedMissions);
    for (int i = 0; i < done.Num; ++i) if (done[i] == id) return true;      // already recorded
    g_doneWithHost.push_back(body);
    g_applying = true;
    done.Add(id);
    g_applying = false;
    g_indicatorsDirty = true;
    LOGF("[world] mission '%s' recorded as completed locally (%d total)", body.c_str(), done.Num);
    return true;
}

static bool ApplyTrackedMission(const std::string& body) {
    char id[128] = {0}; int track = 1;
    if (sscanf(body.c_str(), "%127[^|]|%d", id, &track) < 1) return true;
    g_applying = true;
    Rva<std::remove_pointer_t<Fn_ChangeTrackedMission>>(es2rva::ChangeTrackedMission_Internal)(
        FName::Make(std::string(id)), track != 0);
    g_applying = false;
    g_indicatorsDirty = true;
    return true;
}

// ---------------------------------------------------------------- dialog
static bool H_EnqueueDialog(void* self, FName dialogId, const void* finishedDelegate, float delay,
                            int type, int behavior, bool playOnce) {
    bool r = o_EnqueueDialog(self, dialogId, finishedDelegate, delay, type, behavior, playOnce);
    // Menu chatter goes through a SECOND UDialogManager singleton; only mirror the in-game one.
    UObject* gameMgr = Rva<std::remove_pointer_t<Fn_DialogGetSingleton>>(es2rva::UDialogManager_GetSingleton_Bool)(false);
    if (g_syncDialog && !g_applying && coop::CurrentRole() == coop::Role::Host && r && self == gameMgr) {
        std::string id = dialogId.ToString();
        if (!id.empty() && id != "None") {
            ++g_dlgSent;
            coop::SendToAllClients(Format("DLG|%s|%.3f|%d|%d|%d", id.c_str(), delay, type, behavior, (int)playOnce));
        }
    }
    return r;
}

static bool ApplyDialog(const std::string& body) {
    char id[128] = {0};
    float delay = 0; int type = 0, behavior = 0, playOnce = 0;
    if (sscanf(body.c_str(), "%127[^|]|%f|%d|%d|%d", id, &delay, &type, &behavior, &playOnce) < 3) return false;
    bool ok = false;
    g_applying = true;
    Rva<std::remove_pointer_t<Fn_EnqueueDialogStatic>>(es2rva::UDialogManager_EnqueueDialog_Static)(
        &ok, FName::Make(std::string(id)), delay, type, behavior, playOnce != 0);
    g_applying = false;
    ++g_dlgApplied;
    return true;
}

// ---------------------------------------------------------------- kill XP
// The award itself is owned by attribution.cpp: it scopes each kill to the player who caused it and
// redirects UGameplayLib::AddXP to that player. All that remains here is applying an incoming award.

static bool ApplyXP(const std::string& body) {
    if (!g_syncXP) return true;                 // `world xp 0` -- was set but never consulted
    float xp = (float)atof(body.c_str());
    if (xp <= 0.f) return true;
    Rva<std::remove_pointer_t<Fn_AddXP>>(es2rva::UGameplayLib_AddXP)(xp, false, false, 0.f);
    g_xpApplied += xp;
    return true;
}

// ---------------------------------------------------------------- mission rewards
//
// Only the host runs mission logic, so only the host reaches UMissionLib::AddNonItemRewards: without
// this a client finishes a mission alongside the host and is paid nothing. The grant set was read off
// the disassembly at 0x60C1374 rather than taken from docs/research/05 (which claims faction standing
// and OkkarCredits -- it grants neither):
//
//   Rewards.XP       +0x00  int32  -> AddXP.  `cvtdq2ps xmm0, xmm0` -- it is an INT, and reading it as
//                                    a float hands AddXP a denormal.
//   Rewards.Credits  +0x04  int32  -> ChangeCredits(credits, *MissionType == Job(2) ? JobReward(5)
//                                    : Undefined(0), true, false)
//   Rewards.Standing +0x0C  int32  -> IncJobScore, and only when *FactionGroup != 0
//
// (+0x08 OkkarCredits is read by nothing here.) ABI: RCX = const FMissionRewards* by hidden pointer,
// RDX / R8 = pointers to single enum bytes, R9 = const FName*.
//
// Rewards are per-player: each machine applies them to its OWN UPlayerData, which is what keeps the
// separate saves consistent. The host's own grant is the real call; the client replays the three
// primitives rather than AddNonItemRewards itself, so it never depends on having the mission's task
// record (the real function looks one up for its decal unlocks).
//
// A client has copies of the mission actors, and once its dialogs run they get as far as paying too. The host's message
// is what pays a client, exactly once; its own copy pays nothing but keeps the rest (decal unlocks).
static void H_AddNonItemRewards(const void* rewards, const void* missionType, const void* factionGroup, const void* name) {
    if (g_syncRewards && rewards && coop::CurrentRole() == coop::Role::Client) {
        alignas(16) uint8_t unpaid[es2off::FMissionRewards::__size];      // read-only to the callee: a shallow copy will do
        memcpy(unpaid, rewards, sizeof unpaid);
        *(int*)(unpaid + 0x00) = *(int*)(unpaid + 0x04) = *(int*)(unpaid + 0x0C) = 0;
        o_AddNonItemRewards(unpaid, missionType, factionGroup, name);
        return;
    }
    // The host's own payout. If a client's killing blow completed the task, this runs INSIDE that
    // player's kill scope, where attribution redirects every AddXP to the killer -- who is about to get
    // the same XP again from the MR broadcast below, while the host got none. Mark it as ours.
    coop::PushLocalAward();
    o_AddNonItemRewards(rewards, missionType, factionGroup, name);
    coop::PopLocalAward();
    if (!g_syncRewards || g_applying || !rewards) return;
    if (coop::CurrentRole() != coop::Role::Host) return;
    const uint8_t* r = (const uint8_t*)rewards;
    const int xp = *(const int*)(r + 0x00), credits = *(const int*)(r + 0x04), standing = *(const int*)(r + 0x0C);
    const unsigned mt = missionType ? *(const uint8_t*)missionType : 0u;
    const unsigned fg = factionGroup ? *(const uint8_t*)factionGroup : 0u;
    if (!xp && !credits && !standing) return;
    coop::SendToAllClients(Format("MR|%d|%d|%d|%u|%u", xp, credits, standing, mt, fg));
    ++g_rewardSent;
    LOGF("[world] mission rewards -> clients: xp=%d credits=%d standing=%d (missionType=%u faction=%u)",
         xp, credits, standing, mt, fg);
}

// Some missions skip AddNonItemRewards and pay from their own Blueprint (S001: 3500 credits when the trader has been
// told), which only runs on the host. Every Blueprint payment enters through this thunk, and FFrame::Object says whose
// script is running. Only what a mission task pays OUT is shared; what it charges is the host's business.
static void (*o_ExecChangeCredits)(UObject* ctx, void* stack, void* result) = nullptr;
static int MyCredits() {
    UObject* pd = Rva<UObject*()>(es2rva::UGameplayLib_GetPlayerData)();
    return pd ? UE_FIELD(int32_t, pd, es2off::UPlayerData::Credits) : 0;
}
static bool g_ownTaskPays = false;      // client: a local mission script is inside ChangeCredits
static void (*o_ChangeCredits)(UObject* pd, int delta, int type, bool a, bool b) = nullptr;
static void H_ChangeCredits(UObject* pd, int delta, int type, bool a, bool b) {
    if (g_ownTaskPays && delta > 0) { LOGF("[world] our own copy of a mission wanted to pay %d credits; the host pays", delta); return; }
    o_ChangeCredits(pd, delta, type, a, b);
}
static void H_ExecChangeCredits(UObject* ctx, void* stack, void* result) {
    const bool host = g_syncRewards && !g_applying && coop::CurrentRole() == coop::Role::Host;
    const int before = host ? MyCredits() : 0;
    UObject* script = UE_FIELD(UObject*, stack, es2off::FFrame::Object);
    UClass* task = FindClass("MissionTaskBase");
    const bool mission = task && script && IsA(script, task);
    g_ownTaskPays = mission && g_syncRewards && !g_applying && coop::CurrentRole() == coop::Role::Client;
    o_ExecChangeCredits(ctx, stack, result);
    g_ownTaskPays = false;
    const int paid = host ? MyCredits() - before : 0;
    if (!mission || paid <= 0) return;
    coop::SendToAllClients(Format("MR|0|%d|0|0|0", paid));
    ++g_rewardSent;
    LOGF("[world] %s paid %d credits -> clients", GetName(script).c_str(), paid);
}

// Mission ITEM rewards are not granted by any native funnel -- AddNonItemRewards deliberately skips them
// (hence the name) and the payout is Blueprint-driven at a station's claim UI. Two facts decide the
// design, and only a real mission completion can settle which applies:
//   * FTaskSaveGameData carries the whole FMissionRewards -- Items included -- at +0xD8, and this module
//     already mirrors that record to clients, so a client may already know what it is owed.
//   * With solo docking each player visits the station in their own session, so each could simply claim
//     their own copy locally, and no item would need to cross the wire at all.
// ES2 items are procedurally generated, so if a transfer IS needed it has to carry the generated item's
// state (the pattern loadout.cpp already uses for ships), not the descriptor. Until that is observed,
// this hook only watches: `world items 1` logs every inventory grant on whichever machine runs it.
static bool H_AddItemToInventory(UObject* item, bool b) {
    if (g_logItems)
        LOGF("[world] item -> inventory: %s (%s)", GetName(item).c_str(), ue::GetObjectClassName(item).c_str());
    return o_AddItemToInventory(item, b);
}

static bool ApplyRewards(const std::string& body) {
    int xp = 0, credits = 0, standing = 0; unsigned mt = 0, fg = 0;
    if (sscanf(body.c_str(), "%d|%d|%d|%u|%u", &xp, &credits, &standing, &mt, &fg) < 5) return true;
    g_applying = true;
    if (xp)      Rva<std::remove_pointer_t<Fn_AddXP>>(es2rva::UGameplayLib_AddXP)((float)xp, false, false, 0.f);
    if (credits) Rva<std::remove_pointer_t<Fn_ChangeCredits>>(es2rva::UGameplayLib_ChangeCredits)(
                     credits, mt == 2 ? 5 /*JobReward*/ : 0 /*Undefined*/, true, false);
    if (standing && fg != 0) Rva<std::remove_pointer_t<Fn_IncJobScore>>(es2rva::UMissionLib_IncJobScore)(standing);
    g_applying = false;
    ++g_rewardApplied;
    LOGF("[world] mission rewards applied: xp=%d credits=%d standing=%d", xp, credits, standing);
    return true;
}

// ---------------------------------------------------------------- objectives on the HUD
// ES2 creates the steps of a mission as actors while it runs, on the host only, and it is those that tell the HUD what
// to show: a client had the records but no objective. Everything the objective display gets passes through
// AESHUD::ShowMissionTaskUpdate, so the host sends that (HUDT|<seq>|<total>|<chunk>, exported text; FText keeps its
// localisation key) and a client shows it.
// Tutorial hints, mission gifts and the story's ship are in story.cpp.
using Fn_ShowTaskUpdate = void (*)(UObject* hud, const void* data);
static Fn_ShowTaskUpdate o_ShowTaskUpdate = nullptr;
static APlayerController* g_hudFor = nullptr;      // host: only collecting what is on the HUD now, for this joiner
static std::vector<std::string> g_hudDue;              // client
static std::string g_hudParts;
static AActor* g_hudPawn = nullptr;
static double g_hudPawnSince = 0;
static bool g_hudSettled = false;
bool HudSettled() { return g_hudSettled; }
static uint64_t g_hudSent = 0, g_hudShown = 0;

static UObject* Hud() {
    UWorld* w = GetWorld();
    return w ? Rva<UObject*(const UObject*)>(es2rva::UGameplayLib_GetESHUD)((const UObject*)w) : nullptr;
}
static UObject* HudTaskStruct() { return Rva<std::remove_pointer_t<Fn_StaticStruct>>(es2rva::FHUDTaskData_StaticStruct)(); }
static void ResetHudMirror() { g_hudDue.clear(); g_hudParts.clear(); g_hudPawn = nullptr; }

static void QueueHud(const void* data) {
    UObject* ss = HudTaskStruct();
    if (!ss) return;
    FString text;
    Rva<std::remove_pointer_t<Fn_ExportText>>(es2rva::UScriptStruct_ExportText)(ss, &text, data, nullptr, nullptr, 0, nullptr, true);
    const std::string t = text.ToUtf8();
    std::vector<std::string> parts;
    for (size_t off = 0; off < t.size(); ) {
        size_t n = t.size() - off;
        if (n > kRecordChunk) n = kRecordChunk;
        if (off + n < t.size()) while (n > 1 && ((unsigned char)t[off + n] & 0xC0) == 0x80) --n;
        parts.push_back(t.substr(off, n));
        off += n;
    }
    for (players::Player* p : players::All()) {
        if (p->local || !p->pc || (g_hudFor && p->pc != g_hudFor)) continue;
        JoinSnapshot* q = QueueFor(p->pc);
        for (size_t i = 0; i < parts.size(); ++i) q->msgs.push_back(Format("HUDT|%zu|%zu|", i, parts.size()) + parts[i]);
        ++g_hudSent;
    }
}
static void H_ShowTaskUpdate(UObject* hud, const void* data) {
    const auto role = coop::CurrentRole();
    if (g_syncMissions && role == coop::Role::Host && data) {
        QueueHud(data);
        if (g_hudFor) return;
    }
    // A client's own mission copies lag behind or sit still; what its HUD shows is the host's word.
    if (g_syncMissions && role == coop::Role::Client && coop::Welcomed() && !g_applying) return;
    o_ShowTaskUpdate(hud, data);
}
// Host: what the HUD shows at this moment, for somebody who just arrived.
static void SendCurrentObjectives(APlayerController* pc) {
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    UClass* c = FindClass("/Script/ES2.MissionBase");
    if (!pd || !c || !Hud()) return;
    const FName tracked[] = { UE_FIELD(FName, pd, es2off::UPlayerData::TrackedMainMission),
                              UE_FIELD(FName, pd, es2off::UPlayerData::TrackedSideMission),
                              UE_FIELD(FName, pd, es2off::UPlayerData::TrackedJob) };
    g_hudFor = pc;
    for (AActor* m : GetAllActorsOfClass(GetWorld(), c)) {
        const FName id = UE_FIELD(FName, m, es2off::AMissionTaskBase::MissionTaskID);
        if (id.IsNone() || UE_FIELD(uint8_t, m, es2off::AMissionTaskBase::TaskState) != 4 /*active*/) continue;
        for (const FName& t : tracked)
            if (t == id) { Rva<void(AActor*)>(es2rva::UMissionLib_ShowActiveMissionObjectivesInHUD)(m); break; }
    }
    g_hudFor = nullptr;
}
static bool ReceiveHud(const std::string& body) {
    size_t b1 = body.find('|'), b2 = b1 == std::string::npos ? b1 : body.find('|', b1 + 1);
    if (b2 == std::string::npos) return true;
    const size_t seq = strtoul(body.c_str(), nullptr, 10), total = strtoul(body.c_str() + b1 + 1, nullptr, 10);
    if (seq == 0) g_hudParts.clear();
    g_hudParts += body.substr(b2 + 1);
    if (seq + 1 == total && g_hudDue.size() < 128) g_hudDue.push_back(std::move(g_hudParts));
    return true;
}
static void ShowHudItem(UObject* hud, const std::string& body) {
    UObject* ss = HudTaskStruct();
    if (!ss) return;
    void* mem = Malloc(es2off::FHUDTaskData::__size, 16);
    memset(mem, 0, es2off::FHUDTaskData::__size);
    Rva<std::remove_pointer_t<Fn_InitializeStruct>>(es2rva::UScriptStruct_InitializeStruct)(ss, mem, 1);
    std::wstring w = es2coop::Utf8ToWide(body);
    FString name(std::string("HUDTaskData"));
    if (Rva<std::remove_pointer_t<Fn_ImportText>>(es2rva::UScriptStruct_ImportText)(ss, w.c_str(), mem, nullptr, 0, nullptr, &name, true)) {
        g_applying = true;
        Rva<std::remove_pointer_t<Fn_ShowTaskUpdate>>(es2rva::AESHUD_ShowMissionTaskUpdate)(hud, mem);
        g_applying = false;
        ++g_hudShown;
    } else LOGF("[world] could not read an objective update (%zu chars)", body.size());
    Rva<std::remove_pointer_t<Fn_DestroyStruct>>(es2rva::UScriptStruct_DestroyStruct)(ss, mem, 1);
    Free(mem);
}
// Client. Joining swaps the placeholder ship for our own, which rebuilds the HUD: wait until the ship has stayed the same.
static void DrainHud() {
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    if (pawn != g_hudPawn) { g_hudPawn = pawn; g_hudPawnSince = g_wsNow; }
    g_hudSettled = pawn && g_wsNow - g_hudPawnSince >= 3.0;
    if (g_hudDue.empty() || !g_hudSettled) return;
    UObject* hud = Hud();
    if (!hud) return;
    std::vector<std::string> due;
    due.swap(g_hudDue);
    for (const std::string& body : due) ShowHudItem(hud, body);
}

// ---------------------------------------------------------------- snapshot on join
void OnPlayerJoined(APlayerController* pc) {
    if (!g_syncMissions || coop::CurrentRole() != coop::Role::Host || !pc) return;
    for (auto& q : g_joinQueue) if (q.pc == pc) return;    // already queued for this controller
    // Built from the host's own save records, not from g_taskCache: the cache only holds what changed
    // while we were hosting, so progress made before `listen` -- and every finished task -- never
    // reached a joiner whose save was behind.
    UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)();
    if (!pd) return;
    JoinSnapshot snap; snap.pc = pc;
    struct RawArray { char* Data; int32_t Num; int32_t Max; };
    const RawArray& recs = UE_FIELD(RawArray, pd, es2off::UPlayerData::MissionSaveState);
    int tasks = 0;
    if (recs.Data && recs.Num > 0 && recs.Num < 100000) {
        for (int i = 0; i < recs.Num; ++i) {
            const char* r = recs.Data + (size_t)i * es2off::FTaskSaveGameData::__size;
            FName id = UE_FIELDC(FName, r, es2off::FTaskSaveGameData::TaskID);
            if (id.IsNone()) continue;
            snap.msgs.push_back(Format("MT|%s|%d|%d|%d|%s|%s", id.ToString().c_str(),
                                       (int)UE_FIELDC(uint8_t, r, es2off::FTaskSaveGameData::TaskState),
                                       UE_FIELDC(int32_t, r, es2off::FTaskSaveGameData::Stage),
                                       UE_FIELDC(int32_t, r, es2off::FTaskSaveGameData::Progress),
                                       UE_FIELDC(FName, r, es2off::FTaskSaveGameData::LocationID).ToString().c_str(),
                                       UE_FIELDC(FName, r, es2off::FTaskSaveGameData::StationID).ToString().c_str()));
            ++tasks;
        }
    }
    const TArray<FName>& done = UE_FIELD(TArray<FName>, pd, es2off::UPlayerData::CompletedMissions);
    for (int i = 0; i < done.Num; ++i)
        if (!done[i].IsNone()) snap.msgs.push_back("MC|" + done[i].ToString());
    LOGF("[world] queued %d mission task(s) + %d completed mission(s) for joiner %s", tasks,
         (int)snap.msgs.size() - tasks, GetName((UObject*)pc).c_str());
    if (!snap.msgs.empty()) g_joinQueue.push_back(std::move(snap));
    SendCurrentObjectives(pc);
}

static void DrainJoinQueue(float dt) {
    for (auto it = g_joinQueue.begin(); it != g_joinQueue.end(); ) {
        JoinSnapshot& q = *it;
        // The joiner may be gone again before its snapshot is through (docking rejoins are quick).
        players::Player* pl = IsValidObject((UObject*)q.pc) ? players::ByController(q.pc) : nullptr;
        if (!pl) { it = g_joinQueue.erase(it); continue; }
        q.pace.Tick(dt, g_wsNow, pl->rxPackets);
        for (; q.pace.Ready() && q.next < q.msgs.size(); q.pace.Spend(), ++q.next) { coop::SendToClient(q.pc, q.msgs[q.next]); ++g_snapshotSent; }
        if (q.next < q.msgs.size()) { ++it; continue; }
        LOGF("[world] %d queued message(s) sent to %s", (int)q.msgs.size(), GetName((UObject*)q.pc).c_str());
        it = g_joinQueue.erase(it);
    }
}

// ---------------------------------------------------------------- dispatch
bool OnServerOp(APlayerController* from, const std::string& op, const std::string& body) {
    if (op != "MREQ") return false;
    if (g_syncMissions && coop::CurrentRole() == coop::Role::Host && from && !body.empty() && body.size() < 256)
        ServeRecord(from, body);
    return true;
}

// TRK, DLG, XP and MR call into ES2 code that fires delegates the HUD's Blueprints are bound to (the
// XP bar animation, the dialog widget, the tracker), and handlers run inside the net receive path where
// no Blueprint may run. They are queued here and replayed on the tick, in arrival order. MT and MC are
// plain writes into UPlayerData and stay inline.

bool OnClientOp(const std::string& op, const std::string& body) {
    if (op == "MT")  return ApplyTask(body);
    if (op == "MC")  return ApplyMissionCompleted(body);
    if (op == "MREC") return ReceiveRecordChunk(body);
    if (op == "HUDT") return ReceiveHud(body);
    if (op == "CSP") return ApplyCutscene(body, true);
    if (op == "CSF") return ApplyCutscene(body, false);
    if (op == "TRK" || op == "DLG" || op == "XP" || op == "MR") {
        if (g_deferred.size() < 256) g_deferred.emplace_back(op, body);
        return true;
    }
    return false;
}

static void DrainDeferred() {
    if (g_deferred.empty()) return;
    std::vector<std::pair<std::string, std::string>> due;
    due.swap(g_deferred);
    for (auto& [op, body] : due) {
        if (op == "TRK")      ApplyTrackedMission(body);
        else if (op == "DLG") ApplyDialog(body);
        else if (op == "XP")  ApplyXP(body);
        else if (op == "MR")  ApplyRewards(body);
    }
}

void Tick(float dt, bool isHost) {
    g_wsNow += dt;
    if (isHost) { DrainJoinQueue(dt); WatchHostCutscene(); return; }
    DrainDeferred();
    DrainRecords();
    DrainHud();
    DrainCutscenes();
    if (!g_indicatorsDirty) return;
    // Refreshing walks every registered marker and does path-finding, so coalesce it.
    g_refreshAccum += dt;
    if (g_refreshAccum < 1.0) return;
    g_refreshAccum = 0;
    g_indicatorsDirty = false;
    Rva<std::remove_pointer_t<Fn_RefreshIndicators>>(es2rva::UMapLib_RefreshMissionAndWaypointIndicators)();
}

// ---------------------------------------------------------------- commands
static void CmdWorld(const console::Args& a, std::string& out) {
    if (a.size() > 2 && a[1] == "missions") g_syncMissions = a[2] == "1";
    if (a.size() > 2 && a[1] == "dialog")   g_syncDialog = a[2] == "1";
    if (a.size() > 2 && a[1] == "xp")       g_syncXP = a[2] == "1";
    if (a.size() > 2 && a[1] == "rewards")  g_syncRewards = a[2] == "1";
    if (a.size() > 2 && a[1] == "items") { g_logItems = a[2] == "1"; hooks::Enable("UInventoryLib::AddItemToRespectiveInventory", g_logItems); }
    // grant <xp> <credits> <standing> [missionType=2] [factionGroup=1]: run a real mission payout through
    // the game's own function, so the host hook and the client replay are exercised end to end. Safe with
    // a None task name -- AddNonItemRewards null-checks the FindTaskInPlayerData result before its decal
    // path (`test rax,rax / je`).
    if (a.size() > 4 && a[1] == "grant") {
        uint8_t rewards[32] = {};
        *(int*)(rewards + 0x00) = atoi(a[2].c_str());
        *(int*)(rewards + 0x04) = atoi(a[3].c_str());
        *(int*)(rewards + 0x0C) = atoi(a[4].c_str());
        uint8_t mt = a.size() > 5 ? (uint8_t)atoi(a[5].c_str()) : 2;
        uint8_t fg = a.size() > 6 ? (uint8_t)atoi(a[6].c_str()) : 1;
        FName none{};
        Rva<std::remove_pointer_t<Fn_AddNonItemRewards>>(es2rva::UMissionLib_AddNonItemRewards)(rewards, &mt, &fg, &none);
        out += "granted\n";
    }
    // record <taskId>: this machine's whole record as exported text -- size and FNV-1a hash, so the host's
    // and a client's copy can be compared field for field without shipping the text around.
    if (a.size() > 2 && a[1] == "record") {
        void* rec = FindRecord(a[2]);
        UObject* ss = TaskStruct();
        if (!rec || !ss) { out += "no record " + a[2] + "\n"; return; }
        FString text;
        Rva<std::remove_pointer_t<Fn_ExportText>>(es2rva::UScriptStruct_ExportText)(ss, &text, rec, nullptr, nullptr, 0, nullptr, true);
        const std::string t = text.ToUtf8();
        uint32_t h = 2166136261u; for (unsigned char c : t) { h ^= c; h *= 16777619u; }
        out += Format("record %s: %zu chars hash=%08X\n  %s\n", a[2].c_str(), t.size(), h, t.substr(0, 240).c_str());
        return;
    }
    if (a.size() > 1 && a[1] == "refresh")  { Rva<std::remove_pointer_t<Fn_RefreshIndicators>>(es2rva::UMapLib_RefreshMissionAndWaypointIndicators)(); out += "indicators refreshed\n"; }
    // (XP is SENT by attribution.cpp -- see `attribution` for that counter; only the apply side is here.)
    out += Format("missions=%d dialog=%d xp=%d | sent: tasks=%llu dialog=%llu snapshot=%llu | applied: tasks=%llu dialog=%llu xp=%.1f | kept ours=%llu\n",
                  (int)g_syncMissions, (int)g_syncDialog, (int)g_syncXP,
                  (unsigned long long)g_taskSent, (unsigned long long)g_dlgSent, (unsigned long long)g_snapshotSent,
                  (unsigned long long)g_taskApplied, (unsigned long long)g_dlgApplied, g_xpApplied, (unsigned long long)g_taskKept);
    out += Format("rewards=%d logItems=%d | sent=%llu applied=%llu\n", (int)g_syncRewards, (int)g_logItems,
                  (unsigned long long)g_rewardSent, (unsigned long long)g_rewardApplied);
    if (UObject* pd = Rva<std::remove_pointer_t<Fn_GetPlayerData>>(es2rva::UGameplayLib_GetPlayerData)())
        out += Format("local player: credits=%d level=%d xp=%.0f\n",
                      UE_FIELD(int, pd, es2off::UPlayerData::Credits),
                      UE_FIELD(int, pd, es2off::UPlayerData::PlayerLevel),
                      UE_FIELD(float, pd, es2off::UPlayerData::XP));
    out += Format("records: requested=%llu served=%llu added=%llu failed=%llu pending=%d\n",
                  (unsigned long long)g_recordsRequested, (unsigned long long)g_recordsServed,
                  (unsigned long long)g_recordsAdded, (unsigned long long)g_recordsFailed, (int)g_requested.size());
    out += Format("hud: sent=%llu shown=%llu waiting=%zu\n", (unsigned long long)g_hudSent, (unsigned long long)g_hudShown, g_hudDue.size());
    out += Format("cached tasks: %d\n", (int)g_taskCache.size());
    int n = 0;
    for (auto& [key, s] : g_taskCache) {
        if (n++ >= 20) { out += "  ...\n"; break; }
        out += Format("  %-28s state=%d stage=%d progress=%d loc=%s\n", s.id.c_str(), s.state, s.stage, s.progress, s.locStr.c_str());
    }
}

// Inspect this machine's own mission records (works on host and client).
static void CmdMissions(const console::Args& a, std::string& out) {
    std::string filter = a.size() > 1 ? a[1] : "";
    UClass* c = FindClass("/Script/ES2.MissionTaskBase");
    if (c) {
        auto actors = GetAllActorsOfClass(GetWorld(), c);
        out += Format("mission task actors in world: %d\n", (int)actors.size());
        for (AActor* act : actors) {
            std::string id = UE_FIELD(FName, act, es2off::AMissionTaskBase::MissionTaskID).ToString();
            if (!filter.empty() && id.find(filter) == std::string::npos) continue;
            out += Format("  %-28s state=%d stage=%d progress=%d\n", id.c_str(),
                          (int)UE_FIELD(uint8_t, act, es2off::AMissionTaskBase::TaskState),
                          UE_FIELD(int32_t, act, es2off::AMissionTaskBase::StageValue),
                          UE_FIELD(int32_t, act, es2off::AMissionTaskBase::ProgressValue));
        }
    }
    // and the records in our own UPlayerData, which is what the mission log actually reads
    if (!filter.empty()) {
        void* rec = Rva<std::remove_pointer_t<Fn_FindTaskInPlayerData>>(es2rva::UMissionLib_FindTaskInPlayerData)(FName::Make(filter));
        out += rec ? Format("PlayerData record '%s': state=%d stage=%d progress=%d loc=%s\n", filter.c_str(),
                            (int)UE_FIELD(uint8_t, rec, es2off::FTaskSaveGameData::TaskState),
                            UE_FIELD(int32_t, rec, es2off::FTaskSaveGameData::Stage),
                            UE_FIELD(int32_t, rec, es2off::FTaskSaveGameData::Progress),
                            UE_FIELD(FName, rec, es2off::FTaskSaveGameData::LocationID).ToString().c_str())
                  : Format("PlayerData record '%s': not found\n", filter.c_str());
    }
}


// ---------------------------------------------------------------- cutscenes
// A cutscene in ES2 is a STREAMED SUB-LEVEL, identified end to end by an FName (`cutsceneLevelName`)
// whose level script actor derives from ACutsceneLevelScriptActor. UCutsceneSubSystem drives it:
//   LoadCutscene(name, attachToProxies, params, readyCb, finishedCb)
//     -> NotifyCutsceneLoaded(name, params) -> NotifyCutsceneReady(scriptActor, name)
//     -> NotifyPlayCutscene(name, proxies)  -> NotifyCutsceneFinished(name)
// The subsystem is per-WORLD and a client has its own instance, and every one of those entry points is
// a reflected UFunction, so a client can be driven through exactly the same sequence.
//
// The one genuinely hard part is `attachToProxies`, a TMap<FName, AActor*>: the cutscene binds real
// actors into the scene by role name. The KEYS are FNames both machines share; the VALUES are pointers
// that mean nothing on the other machine, so a client has to rebuild the map against its own actors.
//
// What was observed live (S01L04_Cutscene_M007_004, driven by hand on the host):
//   * LoadCutscene on the host streams the cutscene level in, and UE's level-streaming replication brings
//     the same level -- and its ACutsceneLevelScriptActor -- into the client. Nothing to forward there.
//   * Playback starts in the level script's PlayCutscene (a Blueprint function, no native body), which
//     calls UCutsceneSubSystem::NotifyPlayCutscene with the level's PACKAGE PATH
//     (/Game/Video/Cutscene/...) and its helper proxies (BP_CutsceneHelper_ESPawnProxy_C, 3 here). On the
//     client nothing calls it: the sequence sat Stopped while the host's played.
//   * Calling PlayCutscene on the client's own copy plays it there, dialog included.
// So the host forwards the start (CSP|<package path>) and the client plays its own copy on the tick; a
// host-side finish/skip (CSF|<name>) ends the client's copy if it is still running. The proxies are the
// cutscene level's own helper actors, present on both machines -- no actor pointer crosses the wire.
static uint64_t g_csLoad = 0, g_csPlay = 0, g_csFinish = 0;
struct CutsceneSighting { std::string what; std::string name; int proxies = -1; };
static std::vector<CutsceneSighting> g_csSeen;

// TMap is a TSet of tuples over a sparse array; its element count sits at the same offset a TArray's
// would (Data, ArrayNum). Read only the count -- enough to know whether proxies are even in play.
static int MapNum(const void* map) {
    if (!map) return -1;
    struct RawArray { void* Data; int32_t Num; int32_t Max; };
    const RawArray& a = *(const RawArray*)map;
    return (a.Num >= 0 && a.Num < 4096) ? a.Num : -1;
}

static void NoteCutscene(const char* what, FName name, const void* proxies) {
    if (g_csSeen.size() < 64)
        g_csSeen.push_back({what, name.ToString(), MapNum(proxies)});
    LOGF("[cutscene] %s name=%s proxies=%d role=%s", what, name.ToString().c_str(), MapNum(proxies),
         coop::CurrentRole() == coop::Role::Client ? "client" : "host");
}

using Fn_LoadCutscene   = void (*)(UObject*, FName, void*, UObject*, const void*, const void*);
using Fn_NotifyPlay     = void (*)(UObject*, FName, void*);
using Fn_NotifyFinished = void (*)(UObject*, FName);
static Fn_LoadCutscene   o_LoadCutscene = nullptr;
static Fn_NotifyPlay     o_NotifyPlay = nullptr;
static Fn_NotifyFinished o_NotifyFinished = nullptr;

static void H_LoadCutscene(UObject* self, FName name, void* proxies, UObject* params,
                           const void* readyCb, const void* finishedCb) {
    ++g_csLoad; NoteCutscene("load", name, proxies);
    o_LoadCutscene(self, name, proxies, params, readyCb, finishedCb);
}
// The level script actor of a cutscene, by either name form ES2 uses: the short level name
// ("S01L04_Cutscene_M007_004") or the package path ("/Game/Video/Cutscene/M007/M007_004/S01L04_...").
static UObject* FindCutsceneScript(const std::string& name) {
    const std::string shortName = name.substr(name.rfind('/') == std::string::npos ? 0 : name.rfind('/') + 1);
    UClass* c = FindClass("CutsceneLevelScriptActor");
    if (!c || shortName.empty()) return nullptr;
    const std::string needle = "/" + shortName + "." + shortName + ":";
    for (UObject* o : FindObjectsOfClass(c))
        if (!IsGarbage(o) && GetPathName(o).find(needle) != std::string::npos) return o;
    return nullptr;
}
// The running sequence player of that cutscene's level here, or null when nothing in it is playing.
static UObject* PlayingCutscenePlayer(UObject* script) {
    UClass* c = FindClass("LevelSequencePlayer");
    if (!script || !c) return nullptr;
    const std::string path = GetPathName(script);
    const std::string level = path.substr(0, path.find(":PersistentLevel") + 16);   // "...:PersistentLevel"
    for (UObject* p : FindObjectsOfClass(c)) {
        if (IsGarbage(p) || GetPathName(p).rfind(level, 0) != 0) continue;
        for (auto& pr : GetProperties((UStruct*)GetClass(p), true))
            if (pr.Name == "Status" && PropValueToString(p, pr).rfind("Playing", 0) == 0) return p;
    }
    return nullptr;
}
static bool CutsceneIsPlaying(UObject* script) { return PlayingCutscenePlayer(script) != nullptr; }

static uint64_t g_csForwarded = 0, g_csMirrored = 0, g_csMirrorFailed = 0, g_csEnded = 0;
static std::string g_csLastSent; static double g_csLastSentAt = -100;
struct PendingCutscene { std::string name; bool play; double until; };
static std::vector<PendingCutscene> g_csPending;     // client
static double g_csNextTry = 0;                       // client: looking for the level scans every object
// Host: the cutscene we forwarded, watched until its sequence stops -- by finishing or by a skip. Neither
// path reliably calls NotifyCutsceneFinished (measured: GoToEndAndStop on the host's player did not), so
// the end is read off the sequence player itself.
static std::string g_csHostRunning;
static double g_csHostCheckAt = 0;
static int g_csHostSeenPlaying = 0;

static void H_NotifyPlayCutscene(UObject* self, FName name, void* proxies) {
    ++g_csPlay; NoteCutscene("play", name, proxies);
    o_NotifyPlay(self, name, proxies);
    // The level script's own PlayCutscene passes the package path; a mission poking the subsystem passes
    // the short name before that. Forward the real start, once.
    const std::string n = name.ToString();
    if (coop::CurrentRole() == coop::Role::Host && players::Count() > 1 && !n.empty() && n[0] == '/' &&
        !(n == g_csLastSent && g_wsNow - g_csLastSentAt < 3.0)) {
        g_csLastSent = n; g_csLastSentAt = g_wsNow;
        coop::SendToAllClients("CSP|" + n);
        ++g_csForwarded;
        g_csHostRunning = n; g_csHostSeenPlaying = 0;
    }
}
static void H_NotifyCutsceneFinished(UObject* self, FName name) {
    ++g_csFinish; NoteCutscene("finish", name, nullptr);
    o_NotifyFinished(self, name);
}

// Host, on the tick: tell clients when the forwarded cutscene's sequence stops here.
static void WatchHostCutscene() {
    if (g_csHostRunning.empty() || g_wsNow < g_csHostCheckAt) return;
    g_csHostCheckAt = g_wsNow + 0.25;
    UObject* script = FindCutsceneScript(g_csHostRunning);
    const bool playing = script && CutsceneIsPlaying(script);
    if (playing) { ++g_csHostSeenPlaying; return; }
    // Allow the first checks to miss: the Blueprint may start the player a moment after notifying us.
    if (g_csHostSeenPlaying == 0 && g_wsNow - g_csLastSentAt < 3.0) return;
    if (players::Count() > 1) coop::SendToAllClients("CSF|" + g_csHostRunning);
    LOGF("[cutscene] '%s' ended on the host — telling clients", g_csHostRunning.c_str());
    g_csHostRunning.clear();
}

// Client, on the tick (PlayCutscene is a Blueprint graph): start or end our own copy. The level may still
// be streaming in when the start arrives, so a start keeps trying for a few seconds.
static void DrainCutscenes() {
    if (g_csPending.empty() || g_wsNow < g_csNextTry) return;
    g_csNextTry = g_wsNow + 0.25;
    std::vector<PendingCutscene> keep;
    for (auto& p : g_csPending) {
        UObject* script = FindCutsceneScript(p.name);
        if (p.play) {
            if (!script) {
                if (g_wsNow < p.until) keep.push_back(p);
                else { ++g_csMirrorFailed; LOGF("[cutscene] '%s' never arrived here — not played", p.name.c_str()); }
                continue;
            }
            if (CutsceneIsPlaying(script)) continue;               // already running (a repeat start)
            if (UFunction* fn = FindFunction(script, "PlayCutscene"); fn && UE_FIELD(uint8_t, fn, es2off::UFunction::NumParms) == 0) {
                ProcessEvent(script, fn, nullptr);
                ++g_csMirrored;
                LOGF("[cutscene] playing '%s' with the host", p.name.c_str());
            }
        } else if (UObject* player = PlayingCutscenePlayer(script)) {
            // The host's ended (finished or skipped) while ours still runs: end it the way a sequence
            // ends, so its own end-of-sequence events and the level script's cleanup run here too.
            // (Calling the level script's NotifyCutsceneFinished does not stop the sequence -- measured.)
            if (UFunction* fn = FindFunction(player, "GoToEndAndStop"); fn && UE_FIELD(uint8_t, fn, es2off::UFunction::NumParms) == 0) {
                ProcessEvent(player, fn, nullptr);
                ++g_csEnded;
                LOGF("[cutscene] host finished '%s' — ended ours too", p.name.c_str());
            }
        }
    }
    g_csPending.swap(keep);
}

static void ResetCutscenes() { g_csPending.clear(); g_csHostRunning.clear(); }

static bool ApplyCutscene(const std::string& body, bool play) {
    if (body.empty()) return true;
    // Over on the host before our copy of the level arrived: a start still waiting for it must not play now.
    if (!play) std::erase_if(g_csPending, [&](const PendingCutscene& p) { return p.play && p.name == body; });
    if (g_csPending.size() >= 16) return true;
    g_csNextTry = 0;
    g_csPending.push_back(PendingCutscene{body, play, g_wsNow + 10.0});
    return true;
}

static void CmdCutscene(const console::Args&, std::string& out) {
    out += Format("load=%llu play=%llu finish=%llu | host forwarded=%llu | client mirrored=%llu ended=%llu failed=%llu pending=%d\n",
                  (unsigned long long)g_csLoad, (unsigned long long)g_csPlay, (unsigned long long)g_csFinish,
                  (unsigned long long)g_csForwarded, (unsigned long long)g_csMirrored, (unsigned long long)g_csEnded,
                  (unsigned long long)g_csMirrorFailed, (int)g_csPending.size());
    if (g_csSeen.empty()) { out += "no cutscene has been observed on this machine yet\n"; return; }
    for (auto& c : g_csSeen) out += Format("  %-7s %-40s proxies=%d\n", c.what.c_str(), c.name.c_str(), c.proxies);
}

void Register() {
    console::Register("world", "world [missions 0/1|dialog 0/1|xp 0/1|rewards 0/1|grant <xp> <cr> <standing>|items 0/1|refresh|record <taskId>] - shared world-state sync status", CmdWorld);
    console::Register("missions", "missions [taskIdFilter] - mission task actors and this machine's PlayerData records", CmdMissions);
    console::Register("cutscene", "cutscene - cutscenes this machine has seen (name + proxy count)", CmdCutscene);
}

void OnInit() {
    hooks::Install("UMissionLib::UpdateTaskInPlayerData", es2rva::UMissionLib_UpdateTaskInPlayerData,
                   (void*)&H_UpdateTaskInPlayerData, (void**)&o_UpdateTask);
    hooks::Install("UDialogManager::EnqueueDialog", es2rva::UDialogManager_EnqueueDialog_Member,
                   (void*)&H_EnqueueDialog, (void**)&o_EnqueueDialog);
    hooks::Install("UPlayerData::OnMissionCompleted", es2rva::UPlayerData_OnMissionCompleted,
                   (void*)&H_OnMissionCompleted, (void**)&o_OnMissionCompleted);
    hooks::Install("ChangeTrackedMission_Internal", es2rva::ChangeTrackedMission_Internal,
                   (void*)&H_ChangeTrackedMission, (void**)&o_ChangeTrackedMission);
    hooks::Install("AESHUD::ShowMissionTaskUpdate", es2rva::AESHUD_ShowMissionTaskUpdate, (void*)&H_ShowTaskUpdate, (void**)&o_ShowTaskUpdate);
    hooks::Install("UPlayerData::ChangeCredits", es2rva::UPlayerData_ChangeCredits, (void*)&H_ChangeCredits, (void**)&o_ChangeCredits);
    hooks::Install("UGameplayLib::execChangeCredits", es2rva::UGameplayLib_execChangeCredits, (void*)&H_ExecChangeCredits, (void**)&o_ExecChangeCredits);
    hooks::Install("UMissionLib::AddNonItemRewards", es2rva::UMissionLib_AddNonItemRewards,
                   (void*)&H_AddNonItemRewards, (void**)&o_AddNonItemRewards);
    hooks::Install("UInventoryLib::AddItemToRespectiveInventory", es2rva::UInventoryLib_AddItemToRespectiveInventory,
                   (void*)&H_AddItemToInventory, (void**)&o_AddItemToInventory);
    hooks::Enable("UInventoryLib::AddItemToRespectiveInventory", false);    // observability, off by default
    hooks::Install("UCutsceneSubSystem::LoadCutscene", es2rva::UCutsceneSubSystem_LoadCutscene,
                   (void*)&H_LoadCutscene, (void**)&o_LoadCutscene);
    hooks::Install("UCutsceneSubSystem::NotifyPlayCutscene", es2rva::UCutsceneSubSystem_NotifyPlayCutscene,
                   (void*)&H_NotifyPlayCutscene, (void**)&o_NotifyPlay);
    hooks::Install("UCutsceneSubSystem::NotifyCutsceneFinished", es2rva::UCutsceneSubSystem_NotifyCutsceneFinished,
                   (void*)&H_NotifyCutsceneFinished, (void**)&o_NotifyFinished);
}
}
