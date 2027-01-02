// Co-op core: role detection, MP-mode adjustments, per-player registry, the mod's message channel,
// and smoothed replication of each client's ship onto its host-side pawn.
//
// Message channel (strings, because the reliable engine RPCs we borrow carry an FString):
//   client -> host : APlayerController::ServerChangeName   (reliable, server-executed)
//   host  -> client: APlayerController::ClientMessage      (reliable, client-executed)
// Every mod message starts with '$' so a genuine name change is never swallowed.
#include "coop.h"
#include "version.h"
#include "rules.h"
#include "players.h"
#include "console.h"
#include "steamp2p.h"
#include <map>
#include <set>
#include "log.h"
#include "hooks.h"
#include "combat.h"
#include "loadout.h"
#include "story.h"
#include "travel.h"
#include "world_state.h"
#include "loot.h"
#include "respawn.h"
#include "attribution.h"
#include "authority.h"
#include <windows.h>
#include <cmath>
#include <cstring>
#include <cstdlib>

using namespace ue;
using es2coop::Format;

namespace coop {

// ---------------------------------------------------------------- engine fn typedefs
using Fn_ServerChangeName = void (*)(APlayerController*, const FString*);              // client -> server RPC stub
using Fn_ClientMessage = void (*)(APlayerController*, const FString*, FName, float);   // server -> client RPC stub
using Fn_SetPhysicsLinearVelocity = void (*)(void* prim, const FVector* v, bool add, FName bone);
using Fn_GetVelocity = void (*)(const AActor*, FVector* out);
using Fn_GetGameUserSettings = UObject* (*)(UEngine*);
using Fn_Void = void (*)();

static Role g_role = Role::None;
static float g_sendHz = 20.f;
static double g_sendAccum = 0;
static uint64_t g_txCount = 0, g_rxCount = 0;
static bool g_verbose = false;
static double g_now = 0;                 // monotonic seconds accumulated from tick dt
static bool g_welcomed = false;          // client: the host has acknowledged us
static bool g_versionSent = false;       // client: told the host which mod version we run (once per connection)
static std::string g_hostVersion;        // client: the host's, from WELCOME
// A client only has a registry slot for itself, so roster names for everyone else live here.
// Rebuilt from every ROSTER and dropped with the session: a name that outlived its player made the
// lobby overview show an occupied slot nobody could invite into.
static std::map<int, std::string> g_remoteNames;
static void RememberRemoteName(int id, const std::string& n) { g_remoteNames[id] = n; }
std::string RosterName(int id) {
    if (players::Player* p = players::ById(id)) if (!p->name.empty()) return p->name;
    auto it = g_remoteNames.find(id);
    return it == g_remoteNames.end() ? std::string() : it->second;
}
static void ApplyRoster(const std::string& body);
// A name travels inside ROSTER as "id=name|id=name": a Steam persona containing either separator would
// corrupt every entry after it.
static std::string RosterSafe(std::string n) {
    for (char& c : n) if (c == '|' || c == '=') c = '/';
    return n;
}
int RosterCount() {
    int n = players::Count();
    for (auto& [id, nm] : g_remoteNames) if (!players::ById(id)) ++n;
    return n;
}
static int g_localAwardDepth = 0;
void PushLocalAward() { ++g_localAwardDepth; }
void PopLocalAward() { if (g_localAwardDepth > 0) --g_localAwardDepth; }
bool InLocalAward() { return g_localAwardDepth > 0; }
static Fn_Void o_PushPause = nullptr, o_PopPause = nullptr;

// smoothing tunables
static double g_smoothRate = 12.0;       // 1/s, position convergence
static double g_rotRate = 18.0;          // 1/s, rotation convergence
static double g_snapDist = 20000.0;      // uu; beyond this we teleport instead of easing
static double g_maxExtrap = 0.4;         // s of dead-reckoning allowed

Role CurrentRole() {
    int nm = GetNetMode(GetWorld());
    if (nm == 2 || nm == 1) return Role::Host;
    if (nm == 3) return Role::Client;
    return Role::None;
}
bool Welcomed() { return g_welcomed && CurrentRole() == Role::Client; }
static const char* RoleName(Role r) { return r == Role::Host ? "Host" : r == Role::Client ? "Client" : "None"; }

// ---------------------------------------------------------------- small math
static inline double Dot(const FQuat& a, const FQuat& b) { return a.X * b.X + a.Y * b.Y + a.Z * b.Z + a.W * b.W; }
static FQuat Slerp(FQuat a, const FQuat& b, double t) {
    double d = Dot(a, b);
    if (d < 0) { a.X = -a.X; a.Y = -a.Y; a.Z = -a.Z; a.W = -a.W; d = -d; }
    FQuat r;
    if (d > 0.9995) {           // nearly parallel: lerp + normalize
        r.X = a.X + (b.X - a.X) * t; r.Y = a.Y + (b.Y - a.Y) * t;
        r.Z = a.Z + (b.Z - a.Z) * t; r.W = a.W + (b.W - a.W) * t;
    } else {
        double th0 = acos(d), th = th0 * t, s0 = sin(th0);
        double sa = sin(th0 - th) / s0, sb = sin(th) / s0;
        r.X = a.X * sa + b.X * sb; r.Y = a.Y * sa + b.Y * sb;
        r.Z = a.Z * sa + b.Z * sb; r.W = a.W * sa + b.W * sb;
    }
    double n = sqrt(r.X * r.X + r.Y * r.Y + r.Z * r.Z + r.W * r.W);
    if (n > 1e-9) { r.X /= n; r.Y /= n; r.Z /= n; r.W /= n; }
    return r;
}
static inline double Dist(const FVector& a, const FVector& b) {
    double dx = a.X - b.X, dy = a.Y - b.Y, dz = a.Z - b.Z;
    return sqrt(dx * dx + dy * dy + dz * dz);
}

// ---------------------------------------------------------------- helpers
static AActor* LocalPawn() {
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    return pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
}
static void SetPhysVelocity(AActor* pawn, const FVector& v) {
    void* root = UE_FIELD(void*, pawn, es2off::AActor::RootComponent);
    if (root) Rva<std::remove_pointer_t<Fn_SetPhysicsLinearVelocity>>(es2rva::UPrimitiveComponent_SetPhysicsLinearVelocity)(root, &v, false, FName{});
}

static void ApplyNoPause() {
    UEngine* e = GetEngine();
    if (!e) return;
    UObject* gus = Rva<std::remove_pointer_t<Fn_GetGameUserSettings>>(es2rva::UEngine_GetGameUserSettings)(e);
    if (!gus) return;
    for (auto& p : GetProperties((UStruct*)GetClass(gus), true))
        if (p.Name == "bPauseGameWhenFocusLost") { SetPropValueFromString(gus, p, "false"); LOGF("[coop] bPauseGameWhenFocusLost=false"); }
}

// Uncap net relevancy distance so partners stay replicated across a whole location.
static int RelevancySweep() {
    UClass* esPawn = FindClass("/Script/ES2.ESPawn");
    if (!esPawn) return 0;
    int n = 0;
    for (AActor* a : GetAllActorsOfClass(GetWorld(), esPawn)) {
        float& cull = UE_FIELD(float, a, es2off::AActor::NetCullDistanceSquared);
        if (cull < 1e20f) { cull = 1e30f; ++n; }
    }
    return n;
}

// ---------------------------------------------------------------- channel
bool SendToServer(const std::string& msg) {
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    if (!pc) return false;
    FString s("$" + msg);
    Rva<std::remove_pointer_t<Fn_ServerChangeName>>(es2rva::APlayerController_ServerChangeName)(pc, &s);
    ++g_txCount;
    return true;
}
void SendToClient(APlayerController* pc, const std::string& msg) {
    if (!pc) return;
    FString s("$" + msg);
    Rva<std::remove_pointer_t<Fn_ClientMessage>>(es2rva::APlayerController_ClientMessage)(pc, &s, FName{}, 0.f);
    ++g_txCount;
}
void SendToAllClients(const std::string& msg) {
    for (auto* p : players::All()) if (!p->local && p->pc) SendToClient(p->pc, msg);
}

// ---------------------------------------------------------------- transform sync
static void SendLocalTransform() {
    AActor* pawn = LocalPawn();
    if (!pawn) return;
    FTransform t = GetActorTransform(pawn);
    FVector vel{};
    Rva<std::remove_pointer_t<Fn_GetVelocity>>(es2rva::AActor_GetVelocity)(pawn, &vel);
    SendToServer(Format("T|%.1f|%.1f|%.1f|%.5f|%.5f|%.5f|%.5f|%.1f|%.1f|%.1f",
        t.Translation.X, t.Translation.Y, t.Translation.Z,
        t.Rotation.X, t.Rotation.Y, t.Rotation.Z, t.Rotation.W, vel.X, vel.Y, vel.Z));
}

static FTransform g_bring{};            // client: where the host wants us (see KeepTogetherTick)
static bool g_bringDue = false;
// T/PT bodies: 10 doubles. %lf happily parses "nan"/"inf", and one such sample fed to SetActorTransform
// + SetPhysicsLinearVelocity poisons the pawn's physics state for good, so reject non-finite values.
static bool ParseTransform10(const char* s, double* v) {
    if (sscanf(s, "%lf|%lf|%lf|%lf|%lf|%lf|%lf|%lf|%lf|%lf",
               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8], &v[9]) != 10) return false;
    for (int i = 0; i < 10; ++i) if (!std::isfinite(v[i])) return false;
    return true;
}

static bool RecvTransform(APlayerController* pc, const std::string& body) {
    double v[10];
    if (!ParseTransform10(body.c_str(), v)) return false;
    players::Player* pl = players::ByController(pc);
    if (!pl) pl = players::RegisterController(pc);
    if (!pl) return true;
    pl->tgtLoc = FVector{v[0], v[1], v[2]};
    pl->tgtRot = FQuat{v[3], v[4], v[5], v[6]};
    pl->tgtVel = FVector{v[7], v[8], v[9]};
    pl->tgtTime = g_now;
    pl->hasTarget = true;
    if (pl->rxPackets++ == 0) {
        // The first sign that this player is through loading and flying.
        pl->firstRxTime = g_now;
        combat::ResendNpcHp();
    }
    pl->lastRxTime = g_now;
    ++g_rxCount;
    if (g_verbose && (pl->rxPackets % 40 == 1))
        LOGF("[coop] rx T p%d -> (%.0f %.0f %.0f)", pl->id, v[0], v[1], v[2]);
    // Relay to the other clients so they can see this ship move (2-player needs no relay). The host
    // switches movement replication OFF for client-driven pawns (below), so this relay is the ONLY way a
    // third player ever sees this ship move -- and a client has no controller for it, only the replicated
    // pawn, so the relay names that pawn by its NetGUID.
    if (players::Count() > 2) {
        uint64_t guid = pl->pawn ? NetGuidOf((const UObject*)pl->pawn) : 0;
        if (guid) {
            std::string relay = Format("PT|%d|%llu|%s", pl->id, (unsigned long long)guid, body.c_str());
            for (auto* o : players::All())
                if (!o->local && o->pc && o->pc != pc) SendToClient(o->pc, relay);
        }
    }
    return true;
}

// A client-driven ship must NOT have the server's copy of its movement replicated back to the owning
// client: the server transform (which we are writing from the client's own reports, one round-trip late)
// fights the client's local physics and the ship rubberbands. The client is authoritative over its own
// ship; the host mirrors it locally for AI/collision/damage and forwards it to the OTHER clients.
static bool g_ownerAuthoritativeMovement = true;
static void EnforceMovementAuthority() {
    if (!g_ownerAuthoritativeMovement) return;
    for (auto* p : players::All()) {
        if (p->local || !p->pawn) continue;
        if (GetReplicateMovement(p->pawn)) {
            SetReplicateMovement(p->pawn, false);
            LOGF("[coop] p%d: movement replication off (client owns its ship)", p->id);
        }
    }
}

// Host: ease each client-driven pawn toward its last reported state instead of teleporting at packet rate.
static void SmoothRemotePawns(float dt) {
    for (auto* p : players::All()) {
        if (p->local || !p->hasTarget || !p->pawn) continue;
        double age = g_now - p->tgtTime;
        if (age > 5.0) continue;                       // stale: leave the pawn alone
        double ex = age < g_maxExtrap ? age : g_maxExtrap;
        FVector predicted{ p->tgtLoc.X + p->tgtVel.X * ex,
                           p->tgtLoc.Y + p->tgtVel.Y * ex,
                           p->tgtLoc.Z + p->tgtVel.Z * ex };
        FTransform cur = GetActorTransform(p->pawn);
        double err = Dist(cur.Translation, predicted);
        FTransform next = cur;
        if (err > g_snapDist) {
            next.Translation = predicted;
            next.Rotation = p->tgtRot;
        } else {
            double a = dt * g_smoothRate; if (a > 1) a = 1;
            next.Translation = FVector{ cur.Translation.X + (predicted.X - cur.Translation.X) * a,
                                        cur.Translation.Y + (predicted.Y - cur.Translation.Y) * a,
                                        cur.Translation.Z + (predicted.Z - cur.Translation.Z) * a };
            double ra = dt * g_rotRate; if (ra > 1) ra = 1;
            next.Rotation = Slerp(cur.Rotation, p->tgtRot, ra);
        }
        SetActorTransform(p->pawn, next, false, 1 /*TeleportPhysics*/);
        SetPhysVelocity(p->pawn, p->tgtVel);
    }
}

// ---------------------------------------------------------------- notices
// Something the player has to know, put in ES2's own HUD log. It runs Blueprint, so it is queued here and
// shown from the tick, never from a message handler.
struct Notice { std::string text; int left; double at; };
static std::vector<Notice> g_notices;
static std::set<std::string> g_noticed;      // said already in this session (every jump reconnects)
static void Notify(const std::string& text) {
    if (text.empty() || !g_noticed.insert(text).second) return;
    LOGF("[coop] WARNING: %s", text.c_str());
    g_notices.push_back(Notice{text, 3, g_now + 5.0});
}

// AESHUD::AddLogMessage's parameters are not in the generated SDK, so read them from the function itself and
// call it only when every one besides the text is a plain value that zero is valid for.
static bool ShowOnHud(UObject* hud, const std::string& text) {
    static bool refused = false;
    UFunction* fn = refused ? nullptr : FindFunction(hud, "AddLogMessage");
    if (!fn) return false;
    constexpr uint64_t CPF_Parm = 0x80;
    alignas(16) uint8_t parms[256] = {};
    const int size = UE_FIELD(uint16_t, fn, es2off::UFunction::ParmsSize);
    int textAt = -1, texts = 0;
    bool ok = size <= (int)sizeof parms, isText = false;
    std::string sig;
    for (auto& p : GetProperties((UStruct*)fn, false)) {
        if (!(p.Flags & CPF_Parm)) continue;
        sig += (sig.empty() ? "" : ", ") + p.TypeName + " " + p.Name;
        if ((p.TypeName == "TextProperty" || p.TypeName == "StrProperty") && p.ElementSize == 16) {
            ++texts; textAt = p.Offset; isText = p.TypeName == "TextProperty";
            continue;
        }
        bool plain = false;
        for (const char* t : {"BoolProperty", "ByteProperty", "EnumProperty", "IntProperty", "FloatProperty", "DoubleProperty", "NameProperty"})
            if (p.TypeName == t) plain = true;
        if (!plain) ok = false;
    }
    if (!ok || texts != 1 || textAt < 0 || textAt + 16 > size) {
        refused = true;
        LOGF("[coop] cannot show notices on the HUD: AddLogMessage(%s)", sig.c_str());
        return false;
    }
    FString s(text);
    if (isText) Rva<void(void*, const FString*)>(es2rva::FText_FromString)(parms + textAt, &s);
    else memcpy(parms + textAt, &s, sizeof s);
    ProcessEvent(hud, fn, parms);
    return true;
}

static void NoticeTick() {
    if (g_notices.empty()) return;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    UObject* hud = pc ? UE_FIELD(UObject*, pc, es2off::APlayerController::MyHUD) : nullptr;
    if (!hud || !IsValidObject(hud) || !LocalPawn()) {          // still loading: nobody would see it
        for (Notice& n : g_notices) n.at = g_now + 5.0;
        return;
    }
    Notice& n = g_notices.front();
    if (g_now < n.at) return;
    if (!ShowOnHud(hud, n.text)) { g_notices.clear(); return; }  // the log has it
    n.at = g_now + 10.0;                                         // a HUD line fades, so say it three times
    if (--n.left <= 0) g_notices.erase(g_notices.begin());
}

// Host: builds from before the version exchange never report one. Ten seconds after a client's ship is first
// heard from, silence is the answer.
static void HostVersionTick() {
    for (auto* p : players::All()) {
        if (p->local || p->versionChecked || !p->rxPackets || g_now - p->firstRxTime < 10.0) continue;
        p->versionChecked = true;
        Notify(es2coop::VersionMismatch(p->name.empty() ? "a player" : p->name, "", es2coop::Version()));
    }
}

static std::string WelcomeFor(const players::Player* pl) {
    return Format("WELCOME|%d|%d|%s", pl->id, players::Count(), es2coop::Version());
}

// ---------------------------------------------------------------- message dispatch
bool OnServerMessage(APlayerController* fromPC, const std::string& raw) {
    if (raw.empty() || raw[0] != '$') return false;      // not ours
    std::string msg = raw.substr(1);
    size_t bar = msg.find('|');
    std::string op = bar == std::string::npos ? msg : msg.substr(0, bar);
    std::string body = bar == std::string::npos ? "" : msg.substr(bar + 1);
    if (CurrentRole() != Role::Host) return true;        // only the host acts on these
    if (op == "T") { RecvTransform(fromPC, body); return true; }
    if (op == "HELLO") {
        players::Player* pl = players::ByController(fromPC);
        if (!pl) pl = players::RegisterController(fromPC);
        if (pl) {
            if (!body.empty()) pl->name = RosterSafe(body);
            LOGF("[coop] HELLO from %s -> id %d", pl->name.c_str(), pl->id);
            SendToClient(fromPC, WelcomeFor(pl));
            BroadcastRoster();
        }
        return true;
    }
    if (op == "VER") {
        if (players::Player* pl = players::ByController(fromPC)) {
            pl->version = body;
            pl->versionChecked = true;
            LOGF("[coop] player %d runs %s", pl->id, body.c_str());
            Notify(es2coop::VersionMismatch(pl->name.empty() ? "a player" : pl->name, body, es2coop::Version()));
        }
        return true;
    }
    if (op == "SAY") { LOGF("[coop] say(client): %s", body.c_str()); SendToAllClients("SAY|" + body); return true; }
    if (combat::OnServerOp(fromPC, op, body)) return true;
    if (loadout::OnServerOp(fromPC, op, body)) return true;
    if (travel::OnServerOp(fromPC, op, body)) return true;
    if (world_state::OnServerOp(fromPC, op, body)) return true;
    LOGF("[coop] unhandled client op '%s'", op.c_str());
    return true;
}

bool OnClientMessage(APlayerController* toPC, const std::string& raw) {
    if (raw.empty() || raw[0] != '$') return false;
    std::string msg = raw.substr(1);
    size_t bar = msg.find('|');
    std::string op = bar == std::string::npos ? msg : msg.substr(0, bar);
    std::string body = bar == std::string::npos ? "" : msg.substr(bar + 1);
    // A client RPC sent to a LOCALLY controlled PlayerController executes right here on the host, so
    // without this a WELCOME (or a mission snapshot) addressed to the host's own controller would run
    // the client handlers on the host and rename its own slot.
    if (CurrentRole() != Role::Client) return true;
    ++g_rxCount;
    if (op == "WELCOME") {
        int id = atoi(body.c_str());
        players::SetLocalId(id);
        g_welcomed = true;
        APlayerController* me = GetFirstLocalPlayerController(GetWorld());
        if (me) players::RegisterLocalAs(me, id);
        LOGF("[coop] WELCOME: I am player %d (%s)", id, body.c_str());
        // WELCOME|<id>|<players>|<version> -- the version is missing from hosts that predate it
        const size_t b1 = body.find('|'), b2 = b1 == std::string::npos ? b1 : body.find('|', b1 + 1);
        g_hostVersion = b2 == std::string::npos ? std::string() : body.substr(b2 + 1);
        Notify(es2coop::VersionMismatch("the host", g_hostVersion, es2coop::Version()));
        return true;
    }
    if (op == "BRING") {
        double v[10];
        if (ParseTransform10(body.c_str(), v)) {
            g_bring.Translation = FVector{v[0], v[1], v[2]};
            g_bring.Rotation = FQuat{v[3], v[4], v[5], v[6]};
            g_bringDue = true;
        }
        return true;
    }
    if (op == "PT") {
        // PT|<id>|<pawn guid>|<10 doubles> -- another client's ship, relayed by the host. A client has no
        // controller for that player, so the slot is keyed on the replicated pawn the guid names.
        int id = 0; unsigned long long guid = 0;
        size_t b2 = body.find('|');
        size_t b3 = b2 == std::string::npos ? std::string::npos : body.find('|', b2 + 1);
        if (b3 != std::string::npos && sscanf(body.c_str(), "%d|%llu", &id, &guid) == 2 && id != players::LocalId()) {
            players::Player* p = players::ById(id);
            AActor* pawn = guid ? ActorFromNetGuid(guid) : nullptr;
            if (pawn && (!p || p->pawn != pawn)) p = players::RegisterRemoteAs(id, pawn);
            double v[10];
            if (p && p->pawn && ParseTransform10(body.c_str() + b3 + 1, v)) {
                p->tgtLoc = FVector{v[0], v[1], v[2]}; p->tgtRot = FQuat{v[3], v[4], v[5], v[6]};
                p->tgtVel = FVector{v[7], v[8], v[9]}; p->tgtTime = g_now; p->hasTarget = true;
                ++p->rxPackets; p->lastRxTime = g_now;
            }
        }
        return true;
    }
    if (op == "SAY") { LOGF("[coop] say(host): %s", body.c_str()); return true; }
    if (op == "ROSTER") { ApplyRoster(body); return true; }
    if (combat::OnClientOp(op, body)) return true;
    if (loadout::OnClientOp(op, body)) return true;
    if (story::OnClientMessage(op, body)) return true;
    if (travel::OnClientOp(op, body)) return true;
    if (world_state::OnClientOp(op, body)) return true;
    if (loot::OnClientOp(op, body)) return true;
    if (respawn::OnClientOp(op, body)) return true;
    LOGF("[coop] unhandled host op '%s'", op.c_str());
    return true;
}

// ---------------------------------------------------------------- pause hooks
static es2coop::PauseCount g_pauses;      // reset on a world change: a menu that died with its level never pops
static void H_PushPause() {
    if (g_pauses.Push(CurrentRole() != Role::None)) { o_PushPause(); return; }
    static int n = 0;
    if (n++ < 3) LOGF("[coop] PushPause suppressed (MP)");
}
static void H_PopPause() { if (g_pauses.Pop(CurrentRole() != Role::None)) o_PopPause(); }

// ---------------------------------------------------------------- tick
static double g_speedTickAccum = 0;
static bool g_helloSent = false;
static bool g_sawLocalPC = false;
static int  g_helloTries = 0;
static ObjectId g_lastWorld;
static double g_helloAccum = 0;

// The host's own slot. players.cpp labels a local slot "host" (it cannot see Steam), which also meant the
// roster and the lobby overview never showed the host's real name -- label it here.
static void RegisterLocalHost(APlayerController* pc) {
    if (!pc) return;
    if (players::Player* p = players::RegisterController(pc))
        if (p->local) p->name = RosterSafe(LocalPlayerName());
}

static void OnRoleChanged(Role r) {
    LOGF("[coop] role -> %s (world %s)", RoleName(r), WorldName(GetWorld()).c_str());
    players::Reset();
    g_remoteNames.clear();
    loadout::ResetSession();
    loot::Reset();
    if (r == Role::Client) world_state::OnJoining();
    combat::OnWorldChanged();      // per-player aim/lock/target state is per session too (slots get reused)
    respawn::Reset();
    g_helloSent = false; g_welcomed = false; g_helloAccum = 0; g_sawLocalPC = false; g_helloTries = 0;
    g_versionSent = false; g_hostVersion.clear();
    if (r != Role::None) { ApplyNoPause(); travel::ApplyOriginShiftPolicy(true); }
    else travel::ApplyOriginShiftPolicy(false);   // give single-player its origin rebasing back
    combat::SetClientDamageBlock(r == Role::Client);
    // The id is per session. Keeping a client's old one after it left put this player's own name in
    // the wrong lobby slot, and on a rejoin opened every "LocalId() > 0" gate (the ghost query) before
    // the host had even said WELCOME. A client has no id until WELCOME (-1); the host and single
    // player are 0.
    players::SetLocalId(r == Role::Client ? -1 : 0);
    if (r == Role::Host) {
        RegisterLocalHost(GetFirstLocalPlayerController(GetWorld()));
        LOGF("[coop] relevancy sweep: %d pawns", RelevancySweep());
    }
}

static double g_sweepAccum = 0;
// The lobby overview wants real names, so the client introduces itself with its Steam persona name
// and the host echoes the whole roster back out. Falls back to a generic label without Steam.
std::string LocalPlayerName() {
    std::string n = steamp2p::PersonaName();
    if (!n.empty()) return n;
    return CurrentRole() == Role::Host ? "Host" : "Player";
}

void BroadcastRoster() {
    if (CurrentRole() != Role::Host) return;
    // The host's own entry is not in the registry under a name until now; label it from Steam.
    if (players::Player* me = players::ById(0))
        if (me->local && (me->name.empty() || me->name == "host")) me->name = RosterSafe(LocalPlayerName());
    std::string msg = "ROSTER";
    for (auto* p : players::All()) msg += Format("|%d=%s", p->id, p->name.empty() ? "Player" : p->name.c_str());
    SendToAllClients(msg);
}

static void ApplyRoster(const std::string& body) {
    // body: "<id>=<name>|<id>=<name>|..." -- the COMPLETE roster, so anyone not in it has left.
    g_remoteNames.clear();
    uint32_t present = 0;
    size_t pos = 0;
    while (pos < body.size()) {
        size_t bar = body.find('|', pos);
        std::string tok = body.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos);
        size_t eq = tok.find('=');
        if (eq != std::string::npos) {
            int id = atoi(tok.substr(0, eq).c_str());
            std::string name = tok.substr(eq + 1);
            if (id >= 0 && id < players::kMaxPlayers) present |= 1u << id;
            if (players::Player* p = players::ById(id)) p->name = name;
            else RememberRemoteName(id, name);
        }
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }
    for (auto* p : players::All())
        if (!p->local && !(present & (1u << p->id))) players::UnregisterId(p->id);
}

// Missions move the player's ship about by script, and they only know the host's. In S01L11 the opening scene starts at
// the PlayerStart and then drops the host 7 km away, leaving whoever had joined inside scenery nobody is meant to see. So
// the host brings along everyone who was near when its own ship makes a leap, and fetches a joiner who spawns far away.
static constexpr double kLeap = 100000, kTogether = 300000;
static AActor* g_leapPawn = nullptr;
static FVector g_leapFrom{};
struct Arrival { APlayerController* pc = nullptr; AActor* pawn = nullptr; double since = 0, joined = 0; bool done = false, freed = false; };
static Arrival g_arrivals[players::kMaxPlayers];
static uint64_t g_brought = 0;
static double Distance(const FVector& a, const FVector& b) {
    const double x = a.X - b.X, y = a.Y - b.Y, z = a.Z - b.Z;
    return sqrt(x * x + y * y + z * z);
}
// Does a ball of this radius get from one point to the other without touching anything but player ships?
static bool FreePath(const FVector& from, const FVector& to, float radius) {
    static UFunction* fn = nullptr;
    UObject* lib = GetDefaultObject(FindClass("KismetSystemLibrary"));
    if (!fn && lib) fn = FindFunction(lib, "SphereTraceSingle");
    if (!fn) return true;
    std::vector<AActor*> ships;
    for (players::Player* p : players::All()) if (p->pawn) ships.push_back(p->pawn);
    std::vector<uint8_t> parms(UE_FIELD(uint16_t, fn, es2off::UFunction::ParmsSize) + 32, 0);
    bool* hit = nullptr;
    for (auto& f : GetProperties((UStruct*)fn, false)) {
        uint8_t* at = parms.data() + f.Offset;
        if (f.Name == "WorldContextObject") *(UObject**)at = (UObject*)GetWorld();
        else if (f.Name == "Start") *(FVector*)at = from;
        else if (f.Name == "End") *(FVector*)at = to;
        else if (f.Name == "Radius") *(float*)at = radius;
        else if (f.Name == "ActorsToIgnore") *(TArray<AActor*>*)at = TArray<AActor*>{ships.data(), (int32_t)ships.size(), (int32_t)ships.size()};
        else if (f.Name == "ReturnValue") hit = (bool*)at;
    }
    ProcessEvent(lib, fn, parms.data());        // TraceChannel 0: what blocks sight, rocks and stations included
    return !hit || !*hit;
}
struct Axes { FVector fwd, right, up; };
static Axes AxesOf(const FQuat& q) {
    return {{1 - 2 * (q.Y * q.Y + q.Z * q.Z), 2 * (q.X * q.Y + q.W * q.Z), 2 * (q.X * q.Z - q.W * q.Y)},
            {2 * (q.X * q.Y - q.W * q.Z), 1 - 2 * (q.X * q.X + q.Z * q.Z), 2 * (q.Y * q.Z + q.W * q.X)},
            {2 * (q.X * q.Z + q.W * q.Y), 2 * (q.Y * q.Z - q.W * q.X), 1 - 2 * (q.X * q.X + q.Y * q.Y)}};
}
static FVector Along(const FVector& p, const FVector& d, double by) { return {p.X + d.X * by, p.Y + d.Y * by, p.Z + d.Z * by}; }
// Room for a ship there, and for the camera that follows it.
static bool RoomAt(const FVector& at, const Axes& x) {
    return FreePath(at, Along(at, x.fwd, 10), 900) && FreePath(at, Along(Along(at, x.fwd, -2500), x.up, 600), 200);
}
static void Bring(players::Player* p, const FTransform& host, const char* why) {
    const Axes x = AxesOf(host.Rotation);
    const FQuat& q = host.Rotation;
    // Ahead and to one side first: the camera then sits about where the host's ship is, which is open space for certain.
    static const struct { double fwd, right, up; } kSpots[] = {{2500, 1500, 0}, {2500, -1500, 0}, {2500, 0, 1500}, {-2500, 0, 0},
                                                               {0, 2500, 0}, {0, -2500, 0}, {0, 0, 2500}, {0, 0, -2500}};
    constexpr int kCount = sizeof kSpots / sizeof *kSpots;
    const auto spot = [&](int i, double reach) {
        const auto& k = kSpots[i];
        return Along(Along(Along(host.Translation, x.fwd, k.fwd * reach), x.right, k.right * reach), x.up, k.up * reach);
    };
    FVector to = spot((p->id - 1) % 3, 1);
    bool found = false;
    for (double reach = 1; !found && reach < 8; reach += 2)
        for (int n = 0; n < kCount && !found; ++n) {
            const FVector c = spot((n + p->id - 1) % kCount, reach);       // everyone starts looking somewhere else
            if (!RoomAt(c, x) || !FreePath(host.Translation, c, 100)) continue;      // and not on the far side of a wall
            to = c; found = true;
        }
    SendToClient(p->pc, Format("BRING|%.1f|%.1f|%.1f|%.5f|%.5f|%.5f|%.5f|0|0|0", to.X, to.Y, to.Z, q.X, q.Y, q.Z, q.W));
    if (!found) LOGF("[coop] no free spot found for player %d", p->id);
    ++g_brought;
    LOGF("[coop] bringing player %d to the host (%s)", p->id, why);
}
// The way a scene has just flown the host's ship, newest last. Whatever it flew through is open space, and that cannot be
// told otherwise: some of the rock built for a scene has no collision.
static std::vector<FTransform> g_track;
static const FTransform* OnTheTrack() {
    double left = 30000;            // keep out of the picture
    for (size_t i = g_track.size(); i-- > 1; )
        if ((left -= Distance(g_track[i].Translation, g_track[i - 1].Translation)) <= 0) return i > 5 ? &g_track[i - 1] : nullptr;
    return nullptr;
}
static void KeepTogetherTick() {
    players::Player* me = players::Local();
    AActor* pawn = me ? me->pawn : nullptr;
    UClass* ship = FindClass("ESPawn");
    if (!pawn || !ship || !IsA((UObject*)pawn, ship)) { g_leapPawn = nullptr; return; }
    UObject* root = UE_FIELD(UObject*, pawn, es2off::AActor::RootComponent);
    // Held by a station or flown by a scene (S01L11's takes 75 s across the level), both with the controls blocked. What
    // counts is where the ship was before and where the player gets it back; a station gives it back where it took it.
    const bool held = (root && UE_FIELD(UObject*, root, es2off::USceneComponent::AttachParent)) ||
                      (me->pc && UE_FIELD(bool, me->pc, es2off::AESPlayerController::bIsMovementBlocked));
    const FTransform at = GetActorTransform(pawn);
    const bool leapt = !held && pawn == g_leapPawn && Distance(at.Translation, g_leapFrom) > kLeap;
    if (!held) g_track.clear();
    else if (g_track.empty() || Distance(at.Translation, g_track.back().Translation) > 500) {
        if (!g_track.empty() && Distance(at.Translation, g_track.back().Translation) > 8000) g_track.clear();       // a cut, not a flight
        g_track.push_back(at);
        if (g_track.size() > 400) g_track.erase(g_track.begin());
    }
    for (players::Player* p : players::All()) {
        if (p->local || !p->pc || !p->pawn || p->id <= 0 || p->id >= players::kMaxPlayers) continue;
        Arrival& a = g_arrivals[p->id];
        if (a.pc != p->pc) a = Arrival{p->pc, nullptr, g_now, g_now};
        if (a.pawn != p->pawn) { a.pawn = p->pawn; a.since = g_now; }
        const FVector theirs = GetActorTransform(p->pawn).Translation;
        if (leapt && Distance(theirs, g_leapFrom) < kTogether) { Bring(p, at, "the mission moved it"); a.done = loadout::Applied(p->id); }
        // The placeholder is about to be replaced by their own ship, which starts over at the entrance: wait for that.
        if (a.done || !p->rxPackets || g_now - a.since < 3 || (!loadout::Applied(p->id) && g_now - a.joined < 30)) continue;
        if (held) {
            // The host is away in a scene that can take a minute, and where everybody enters need not be a place to stay:
            // in S01L11 the camera is inside a rock there.
            const FTransform* spot = a.freed ? nullptr : OnTheTrack();
            if (spot) { a.freed = true; Bring(p, *spot, "along the way of the scene"); }
            continue;
        }
        a.done = true;
        const double gap = Distance(theirs, at.Translation);
        if (gap > kTogether) Bring(p, at, "joined far away");
        else if (gap < 1500 || !RoomAt(theirs, AxesOf(GetActorTransform(p->pawn).Rotation))) Bring(p, at, "too close to the host or to something else");
    }
    if (!held || pawn != g_leapPawn) { g_leapPawn = pawn; g_leapFrom = at.Translation; }
}
// The game has one name for a player's ship, "Your ship", and put it on everybody's. Use the player's.
static void ShipNameTick(float dt) {
    static float wait = 0;
    static std::map<UObject*, std::string> named;
    if ((wait -= dt) > 0) return;
    wait = 1.f;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* mine = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    UClass* ship = FindClass("ESPawn");
    if (!mine || !ship) return;
    std::map<UObject*, std::string> now;
    for (AActor* a : GetAllActorsOfClass(GetWorld(), ship)) {
        UObject* ps = a && a != mine ? UE_FIELD(UObject*, a, es2off::APawn::PlayerState) : nullptr;
        UObject* marker = ps ? UE_FIELD(UObject*, a, es2off::AESPawn::HUDMarker) : nullptr;
        if (!marker) continue;
        players::Player* p = players::ByPawn(a);
        std::string name = RosterName(p ? p->id : 0);
        if (name.empty()) name = UE_FIELD(FString, ps, es2off::APlayerState::PlayerNamePrivate).ToUtf8();
        if (name.empty()) continue;
        auto it = named.find(marker);
        if (it == named.end() || it->second != name) {
            uint8_t text[16] = {};              // FText; the old one's reference is simply not given back
            FString s(name);
            Rva<void*(void*, const FString*)>(es2rva::FText_FromString)(text, &s);
            memcpy(reinterpret_cast<char*>(marker) + es2off::UHUDMarkerComponent::ScreenName, text, sizeof text);
        }
        now[marker] = name;
    }
    named.swap(now);
}
static void BringTick() {       // client
    if (!g_bringDue) return;
    g_bringDue = false;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    if (!pawn) return;
    FTransform t = GetActorTransform(pawn);
    t.Translation = g_bring.Translation; t.Rotation = g_bring.Rotation;
    SetActorTransform(pawn, t, false, 1 /*TeleportPhysics*/);
    LOGF("[coop] moved to the host's ship");
}

static void Tick(float dt) {
    g_now += dt;
    UWorld* w = GetWorld();
    Role r = CurrentRole();
    if (ObjectChanged(g_lastWorld, (UObject*)w)) {
        // A map load invalidates every actor pointer we hold (and single-player loads fire PostLogin too).
        g_pauses.Reset();
        loot::Reset();
        players::Reset();
        g_remoteNames.clear();
        if (r == Role::Client) {
            authority::PruneWidgetStacks();
            // The dialog queue outlives the map, but the sound the line at its head is waiting for does not: whoever
            // joined out of a scene of their own never heard another word.
            Rva<void(bool)>(es2rva::UDialogManager_ClearDialogQueue)(false);
        }
        ResetGuidLookup();
        combat::OnWorldChanged();     // pointer-keyed caches (NPC state, HUD/pawn latches) must not survive a map
        loadout::OnWorldChanged();
        story::OnWorldChanged();
        respawn::Reset();
        // Back at the front end means the session (and the save it was played from) is over; caches
        // keyed on save content must not leak into the next one.
        { std::string wn = WorldName(w); if (wn == "Map_MainMenu" || wn == "EntryMap") { world_state::ResetSession(); story::ResetSession(); g_notices.clear(); g_noticed.clear(); } }
        g_helloSent = false; g_welcomed = false; g_helloAccum = 0; g_sawLocalPC = false; g_helloTries = 0;
        g_versionSent = false; g_hostVersion.clear();
        if (r == Role::Host) {
            players::SetLocalId(0);
            RegisterLocalHost(GetFirstLocalPlayerController(w));
        }
        if (r != Role::None) travel::ApplyOriginShiftPolicy(true);
        LOGF("[coop] world -> %s (role %s)", WorldName(w).c_str(), RoleName(r));
    }
    if (r != g_role) { g_role = r; OnRoleChanged(r); }
    travel::Tick(dt, r == Role::Host);
    if (r == Role::None) return;
    NoticeTick();
    if (r == Role::Client) BringTick();
    ShipNameTick(dt);
    if (uint32_t freed = players::Refresh()) {
        // A slot that went away is reused by the next joiner: nothing keyed on the id may survive it.
        for (int id = 0; id < players::kMaxPlayers; ++id)
            if (freed & (1u << id)) { combat::OnPlayerLeft(id); respawn::OnPlayerLeft(id); }
    }
    loadout::HudRebindTick();   // the HUD caches the pawn; it must follow every pawn swap
    loadout::CrosshairCategoryTick(dt);   // clients never get ES2's SetWeaponCategory call
    if (r == Role::Host) {
        players::EnforceLimit();
        g_sweepAccum += dt;
        if (g_sweepAccum > 0.5) { g_sweepAccum = 0; RelevancySweep(); }
        EnforceMovementAuthority();
        HostVersionTick();
        SmoothRemotePawns(dt);
        KeepTogetherTick();
        combat::Tick(dt, true);
        loadout::HostTick(dt);
        world_state::Tick(dt, true);
        story::Tick(dt, true);
        loot::HostTick(dt);
        respawn::Tick(dt, true);
    } else if (r == Role::Client) {
        // The first HELLO can be dropped if it beats the connection into steady state; retry until acknowledged.
        // HELLO only needs a local controller — the host registers the joining player by its
        // PlayerController and replies with an id. Requiring a pawn here held the whole handshake
        // (and therefore the loadout transfer behind it) until the host's placeholder ship had been
        // spawned and replicated back, which measured 18-25 s. If we do send during a transition map,
        // the world-change reset below clears g_welcomed and we simply say hello again.
        if (!g_welcomed) {
            // Instrumentation for join latency: the gap between the host's PostLogin and its first HELLO
            // measured ~7 s, and it matters whether that is us waiting for a local PlayerController to
            // exist or our message sitting in the channel. Log both edges once per join.
            const bool havePC = GetFirstLocalPlayerController(GetWorld()) != nullptr;
            if (havePC && !g_sawLocalPC) {
                g_sawLocalPC = true;
                LOGF("[coop] local PlayerController is up -- saying hello");
                // The timers behind menus live in a manager of their own, which ES2 makes tick from the game mode's side.
                // A client has no game mode: station dialogs stayed on their first line. Per world; registering twice is a no-op.
                if (UGameInstance* gi = GetGameInstance())
                    Rva<void(UGameInstance*)>(es2rva::UESGameInstance_RegisterMenuTimerManagerTickFunction)(gi);
            }
            if (havePC) {
                g_helloAccum += dt;
                if (!g_helloSent || g_helloAccum > 0.75) {
                    SendToServer("HELLO|" + LocalPlayerName());
                    LOGF("[coop] HELLO sent (attempt %d)", ++g_helloTries);
                    g_helloSent = true; g_helloAccum = 0;
                }
            }
        }
        // Only after WELCOME: anything sent earlier can reach a host that is not ready and be dropped. An
        // older host just logs an op it does not know.
        if (g_welcomed && !g_versionSent) g_versionSent = SendToServer(std::string("VER|") + es2coop::Version());
        g_sendAccum += dt;
        if (g_sendAccum >= 1.0 / g_sendHz) { g_sendAccum = 0; SendLocalTransform(); }
        SmoothRemotePawns(dt);   // other players' ships, fed by the host's PT relay
        if (g_welcomed) { loadout::MaybeSendOnJoin(); loadout::ClientTick(dt); }
        combat::ClientAimTick(dt);
        loadout::ClientLocalShipTick();
        g_speedTickAccum += dt;
        if (g_speedTickAccum >= 1.0) { g_speedTickAccum = 0; loadout::LocalShipSpeedTick(); }
        loadout::ClientBuildWeaponsTick();
        world_state::Tick(dt, false);
        story::Tick(dt, false);
        loot::ClientTick();
    }
}

// ---------------------------------------------------------------- commands
static void CmdCoop(const console::Args& a, std::string& out) {
    if (a.size() > 2 && a[1] == "hz") { g_sendHz = (float)atof(a[2].c_str()); if (!(g_sendHz >= 1.f)) g_sendHz = 1.f; if (g_sendHz > 120.f) g_sendHz = 120.f; }
    else if (a.size() > 2 && a[1] == "verbose") g_verbose = a[2] == "1";
    else if (a.size() > 2 && a[1] == "smooth") g_smoothRate = atof(a[2].c_str());
    else if (a.size() > 2 && a[1] == "rotrate") g_rotRate = atof(a[2].c_str());
    else if (a.size() > 2 && a[1] == "snap") g_snapDist = atof(a[2].c_str());
    else if (a.size() > 2 && a[1] == "ownermove") g_ownerAuthoritativeMovement = a[2] == "1";
    else if (a.size() > 1 && a[1] == "sweep") out += Format("swept %d\n", RelevancySweep());
    else if (a.size() > 1 && a[1] == "nopause") ApplyNoPause();
    else if (a.size() > 2 && a[1] == "notice") {      // try the HUD line without needing two different builds
        std::string m; for (size_t i = 2; i < a.size(); ++i) m += (i > 2 ? " " : "") + a[i];
        Notify(m);
        out += "queued (shown in ~5 s, only in a session; the log says if the HUD refused it)\n";
    }
    else if (a.size() > 2 && a[1] == "say") {
        std::string m; for (size_t i = 2; i < a.size(); ++i) m += (i > 2 ? " " : "") + a[i];
        if (g_role == Role::Client) SendToServer("SAY|" + m); else SendToAllClients("SAY|" + m);
        out += "sent\n";
    }
    out += Format("role=%s localId=%d players=%d tx=%llu rx=%llu hz=%.0f smooth=%.1f rot=%.1f snap=%.0f ownerMove=%d verbose=%d\n",
                  RoleName(g_role), players::LocalId(), players::Count(),
                  (unsigned long long)g_txCount, (unsigned long long)g_rxCount, g_sendHz, g_smoothRate, g_rotRate, g_snapDist,
                  (int)g_ownerAuthoritativeMovement, (int)g_verbose);
    for (auto* p : players::All())
        if (p->pawn) out += Format("  p%d %-8s repMove=%d hasTarget=%d rx=%llu\n", p->id, p->name.c_str(),
                                   (int)GetReplicateMovement(p->pawn), (int)p->hasTarget, (unsigned long long)p->rxPackets);
    out += Format("version=%s", es2coop::Version());
    if (g_role == Role::Client) out += Format(" host=%s", g_hostVersion.empty() ? "older" : g_hostVersion.c_str());
    for (auto* p : players::All())
        if (!p->local && g_role == Role::Host) out += Format(" p%d=%s", p->id, !p->version.empty() ? p->version.c_str() : p->versionChecked ? "older" : "?");
    out += Format(" notices=%d\n", (int)g_notices.size());
}

static void CmdPlayers(const console::Args& a, std::string& out) {
    if (a.size() > 2 && a[1] == "prune") players::SetPruneDeparted(a[2] == "1");
    out += players::Describe();
    out += Format("pruneDeparted=%d\n", (int)players::PruneDeparted());
}

// push <vx> <vy> <vz> : give the local ship a velocity. Used to verify the owning client keeps control
// of its own movement (no server correction / rubberbanding).
static void CmdPush(const console::Args& a, std::string& out) {
    AActor* pawn = LocalPawn();
    if (!pawn) { out = "no local pawn\n"; return; }
    FVector v{ a.size() > 1 ? atof(a[1].c_str()) : 0.0, a.size() > 2 ? atof(a[2].c_str()) : 0.0, a.size() > 3 ? atof(a[3].c_str()) : 0.0 };
    SetPhysVelocity(pawn, v);
    FTransform t = GetActorTransform(pawn);
    out += Format("pushed (%.0f %.0f %.0f); pos now (%.0f, %.0f, %.0f)\n", v.X, v.Y, v.Z, t.Translation.X, t.Translation.Y, t.Translation.Z);
}

static void CmdWhere(const console::Args&, std::string& out) {
    AActor* pawn = LocalPawn();
    if (!pawn) { out = "no local pawn\n"; return; }
    FTransform t = GetActorTransform(pawn);
    FVector vel{};
    Rva<std::remove_pointer_t<Fn_GetVelocity>>(es2rva::AActor_GetVelocity)(pawn, &vel);
    out += Format("%.0f %.0f %.0f  vel=(%.0f %.0f %.0f) |v|=%.0f\n", t.Translation.X, t.Translation.Y, t.Translation.Z, vel.X, vel.Y, vel.Z,
                  sqrt(vel.X*vel.X + vel.Y*vel.Y + vel.Z*vel.Z));
}

static void CmdTp(const console::Args& a, std::string& out) {
    AActor* pawn = LocalPawn();
    if (!pawn) { out = "no local pawn\n"; return; }
    FTransform t = GetActorTransform(pawn);
    if (a.size() >= 4) { t.Translation = FVector{atof(a[1].c_str()), atof(a[2].c_str()), atof(a[3].c_str())}; SetActorTransform(pawn, t, false, 1); }
    else if (a.size() == 2) {
        // tp <playerId> : jump next to that player's ship
        int id = atoi(a[1].c_str());
        players::Player* p = players::ById(id);
        if (p && p->pawn && p->pawn != pawn) { t = GetActorTransform(p->pawn); t.Translation.X += 3000; SetActorTransform(pawn, t, false, 1); }
        else {
            UClass* esPawn = FindClass("/Script/ES2.ESPawn");
            for (AActor* o : GetAllActorsOfClass(GetWorld(), esPawn))
                if (o != pawn && GetName((UObject*)o).find("Ship_Player") != std::string::npos) { t = GetActorTransform(o); t.Translation.X += 3000; SetActorTransform(pawn, t, false, 1); break; }
        }
    }
    t = GetActorTransform(pawn);
    out += Format("pawn at (%.0f, %.0f, %.0f)\n", t.Translation.X, t.Translation.Y, t.Translation.Z);
}

void Register() {
    console::Register("coop", "coop [hz N|verbose 0/1|smooth R|rotrate R|snap D|sweep|say <text>|notice <text>|nopause] - co-op core", CmdCoop);
    console::Register("players", "players [prune 0/1] - list the player registry (id, controller, pawn, position)", CmdPlayers);
    console::Register("push", "push <vx> <vy> <vz> - set the local ship's velocity (rubberband test)", CmdPush);
    console::Register("where", "local pawn position and velocity", CmdWhere);
    console::Register("tp", "tp <x> <y> <z> | tp <playerId> - teleport the local pawn", CmdTp);
}
void OnInit() {
    hooks::Install("UESGameInstance::PushPause", es2rva::UESGameInstance_PushPause, (void*)&H_PushPause, (void**)&o_PushPause);
    hooks::Install("UESGameInstance::PopPause", es2rva::UESGameInstance_PopPause, (void*)&H_PopPause, (void**)&o_PopPause);
    console::RegisterTick("coop", Tick);
}

// Who is on the other end of a connection, independent of the slot it lands in. The loadout stash is
// keyed on this so a NEW player reusing a freed slot never spawns in the previous occupant's ship.
// WITH the port: for IP play the bare address is shared by everyone behind one NAT (and by two local
// instances), so a newcomer from the same address inherited the last occupant's ship. A same-machine
// rejoin then no longer matches either, which costs nothing -- the rejoining client streams its ship
// again on every connect. For Steam the "address" is the SteamID, stable across reconnects.
static std::string ConnIdentity(UNetConnection* c) {
    if (!c || !IsValidObject((UObject*)c)) return {};
    FString addr;
    VCall<void, FString*, bool>(c, vt::UNetConnection_LowLevelGetRemoteAddress, &addr, true);    // virtual (pure in the base)
    return addr.ToUtf8();
}

// called from the net.cpp login hooks
void OnPostLogin(APlayerController* pc) {
    if (CurrentRole() != Role::Host) return;   // single-player map loads fire PostLogin too
    players::Player* pl = players::RegisterController(pc);
    // PostLogin also fires for the host's OWN controller on a listen-server map load. Nothing below is
    // for that one: a client RPC to a local controller executes locally, so a WELCOME sent to ourselves
    // would run the client handlers on the host.
    if (!pl || pl->local) return;
    world_state::OnPlayerJoined(pc);
    loadout::OnPlayerJoined(pl->id, ConnIdentity(pl->conn));
    // Hand the joiner its id unprompted instead of making it wait for a HELLO round trip. The client
    // sends its first HELLO the moment it has a local PlayerController, which measured 122 ms BEFORE
    // this function finished -- so that one is dropped and the id costs a full retry interval. We
    // already know the id here. HELLO stays as the fallback (and is what carries the player's name),
    // and WELCOME is idempotent on the client, so arriving twice is harmless.
    SendToClient(pc, WelcomeFor(pl));
    BroadcastRoster();
}
void OnSaveLoad() {
    // A different save means different mission records; a snapshot built from the old one must not be
    // replayed to the next joiner.
    world_state::ResetSession();
    travel::OnSaveLoad();
}
}
