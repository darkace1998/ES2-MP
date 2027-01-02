#include "story.h"
#include "console.h"
#include "coop.h"
#include "hooks.h"
#include "loadout.h"
#include "log.h"
#include "text_chunks.h"
#include "ue.h"
#include "world_state.h"
#include <cstring>
#include <deque>
#include <vector>

using namespace ue;
using es2coop::Format;

namespace story {

static constexpr size_t kChunk = 480;
static constexpr int kDelimited = 0x2;              // PPF_Delimited: strings and texts in quotes
static constexpr char kSep = '\x1e';

// ST|<seq>|<total>|<chunk> carries one of:
//   SHIP | DEV|<device id> | TOK|<token>|<value> | ITEM|<list or -1>|<category>|<index>|<FItemState>
//   HINT|<codex id>|<delay> | CARD|<parameter>=<value><sep>...
static std::string g_parts;                         // client
static std::deque<std::string> g_gifts;             // client, waiting for the tick
struct Hint { std::string what; double at; };
static std::deque<Hint> g_hints;
// Close to the action a client's own copy of the mission gets as far as showing the hint itself.
static std::deque<Hint> g_ownHints;
static double g_now = 0;

static void Send(const std::string& text) {
    const auto parts = es2coop::SplitUtf8(text, kChunk);
    for (size_t i = 0; i < parts.size(); ++i) coop::SendToAllClients(Format("ST|%zu|%zu|", i, parts.size()) + parts[i]);
}
static UObject* PlayerData() { return Rva<UObject*()>(es2rva::UGameplayLib_GetPlayerData)(); }
struct RawItems { UObject** Data; int32_t Num; int32_t Max; };
struct RawArray { char* Data; int32_t Num; int32_t Max; };

static UObject* ShipInventory(UObject* pd) {
    const RawArray& ships = UE_FIELD(RawArray, pd, es2off::UPlayerData::Ships);
    const int cur = UE_FIELD(int32_t, pd, es2off::UPlayerData::CurrentShip);
    if (!ships.Data || cur < 0 || cur >= ships.Num) return nullptr;
    return UE_FIELD(UObject*, ships.Data + (size_t)cur * es2off::FShipData::__size, es2off::FShipData::Inventory);
}
static const uint32_t kLists[] = {
    es2off::UInventory::PrimaryWeapons, es2off::UInventory::SecondaryWeapons, es2off::UInventory::EnergyCores,
    es2off::UInventory::Sensors, es2off::UInventory::Shields, es2off::UInventory::CargoUnits, es2off::UInventory::Platings,
    es2off::UInventory::Thrusters, es2off::UInventory::Devices, es2off::UInventory::Consumables};
static constexpr int kListCount = sizeof kLists / sizeof *kLists;
static bool Holds(UObject* inv, uint32_t list, UObject* item) {
    const RawItems& l = UE_FIELD(RawItems, inv, list);
    for (int i = 0; l.Data && i < l.Num; ++i) if (l.Data[i] == item) return true;
    return false;
}
static bool HoldsKind(UObject* inv, uint32_t list, const FName& id) {
    const RawItems& l = UE_FIELD(RawItems, inv, list);
    for (int i = 0; l.Data && i < l.Num; ++i)
        if (l.Data[i] && UE_FIELD(FName, l.Data[i], es2off::UItem::ItemTemplateID) == id) return true;
    return false;
}

// ---------------------------------------------------------------- items as text
// Items are rolled when they are made, so it is the finished item that travels, not its template.
using Fn_StructText = void (*)(UObject* ss, FString* out, const void* value, const void* defaults, UObject* owner, int flags, UObject* root, bool native);
using Fn_StructRead = const wchar_t* (*)(UObject* ss, const wchar_t* in, void* value, UObject* owner, int flags, void* err, const FString* name, bool native);
using Fn_StructInit = void (*)(UObject* ss, void* dest, int dim);
static UObject* ItemStateStruct() { return Rva<UObject*()>(es2rva::FItemState_StaticStruct)(); }
static std::string ItemText(UObject* item) {
    UObject* ss = ItemStateStruct();
    alignas(16) uint8_t state[es2off::FItemState::__size + 32] = {};
    Rva<void*(UObject*, void*)>(es2rva::UItem_GetItemState)(item, state);       // constructs into it
    FString text;
    Rva<std::remove_pointer_t<Fn_StructText>>(es2rva::UScriptStruct_ExportText)(ss, &text, state, nullptr, nullptr, 0, nullptr, true);
    Rva<std::remove_pointer_t<Fn_StructInit>>(es2rva::UScriptStruct_DestroyStruct)(ss, state, 1);
    return text.ToUtf8();
}
static UObject* ItemFromText(const std::string& text) {
    UObject* ss = ItemStateStruct();
    alignas(16) uint8_t state[es2off::FItemState::__size + 32] = {};
    Rva<std::remove_pointer_t<Fn_StructInit>>(es2rva::UScriptStruct_InitializeStruct)(ss, state, 1);
    const std::wstring w = es2coop::Utf8ToWide(text);
    FString name(std::string("ItemState"));
    UObject* item = nullptr;
    if (Rva<std::remove_pointer_t<Fn_StructRead>>(es2rva::UScriptStruct_ImportText)(ss, w.c_str(), state, nullptr, 0, nullptr, &name, true))
        item = Rva<UObject*(const void*)>(es2rva::UItem_CreateItemFromState)(state);
    Rva<std::remove_pointer_t<Fn_StructInit>>(es2rva::UScriptStruct_DestroyStruct)(ss, state, 1);
    return item;
}

// ---------------------------------------------------------------- host: what a mission script hands out
// The exec thunks say whose script is calling, the native functions behind them have the arguments.
static bool g_missionGives = false;
static bool IsMissionScript(void* stack) {
    UObject* script = UE_FIELD(UObject*, stack, es2off::FFrame::Object);
    UClass* task = FindClass("MissionTaskBase");
    return script && task && IsA(script, task);
}
using Fn_Exec = void (*)(UObject* ctx, void* stack, void* result);
static constexpr uint32_t kThunks[] = {es2rva::UInventory_execReplaceItemAtIndex, es2rva::UInventory_execAddItem,
    es2rva::UInventoryLib_execAddItemToRespectiveInventory, es2rva::UPlayerData_execUnlockDevice,
    es2rva::UGameplayLib_execAddProgressToken, es2rva::UGameplayLib_execAddProgressTokens};
static constexpr int kThunkCount = sizeof kThunks / sizeof *kThunks;
static Fn_Exec o_Thunk[kThunkCount];
template <int N> static void H_Thunk(UObject* ctx, void* stack, void* result) {
    const bool before = g_missionGives;
    g_missionGives = coop::CurrentRole() == coop::Role::Host && IsMissionScript(stack);
    o_Thunk[N](ctx, stack, result);
    g_missionGives = before;
}
template <int N = 0> static void InstallThunks() {
    if constexpr (N < kThunkCount) {
        static const std::string name = Format("mission gift thunk %d", N);
        hooks::Install(name.c_str(), kThunks[N], (void*)&H_Thunk<N>, (void**)&o_Thunk[N]);
        InstallThunks<N + 1>();
    }
}

static bool Mine(UObject* inv) {
    UObject* pd = PlayerData();
    if (!pd || !inv) return false;
    if (inv == ShipInventory(pd) || inv == UE_FIELD(UObject*, pd, es2off::UPlayerData::CraftingResources)) return true;
    APlayerController* pc = GetFirstLocalPlayerController(GetWorld());
    AActor* pawn = pc ? UE_FIELD(AActor*, pc, es2off::AController::Pawn) : nullptr;
    UClass* ship = FindClass("ESPawn");
    return pawn && ship && IsA((UObject*)pawn, ship) &&
           UE_FIELD(UObject*, reinterpret_cast<char*>(pawn) + es2off::AESPawn::ShipData, es2off::FShipData::Inventory) == inv;
}
// An item that is already in there is being moved, not given.
static bool IsGift(UObject* inv, UObject* item) {
    if (!g_missionGives || !item || !Mine(inv) || Holds(inv, es2off::UInventory::Cargo, item)) return false;
    for (uint32_t l : kLists) if (Holds(inv, l, item)) return false;
    return true;
}
static void Give(UObject* inv, UObject* item, int cat, int index, const std::string& text) {
    int list = -1;
    for (int i = 0; i < kListCount && index >= 0; ++i) if (Holds(inv, kLists[i], item)) list = i;
    Send(Format("ITEM|%d|%d|%d|", list, cat, index) + text);
    LOGF("[story] the mission gave %s -> clients", UE_FIELD(FName, item, es2off::UItem::ItemTemplateID).ToString().c_str());
}
static bool (*o_ReplaceItemAtIndex)(UObject*, uint8_t, int, UObject*) = nullptr;
static bool H_ReplaceItemAtIndex(UObject* inv, uint8_t cat, int index, UObject* item) {
    const bool gift = IsGift(inv, item);
    const std::string text = gift ? ItemText(item) : std::string();      // before: adding can split or merge a stack
    g_missionGives = g_missionGives && !gift;                            // one gift, whatever it calls on the way
    const bool ok = o_ReplaceItemAtIndex(inv, cat, index, item);
    if (gift) { if (ok) Give(inv, item, cat, index, text); g_missionGives = true; }
    return ok;
}
static int (*o_AddItem)(UObject*, UObject*, uint8_t, int, bool, bool) = nullptr;
static int H_AddItem(UObject* inv, UObject* item, uint8_t cat, int index, bool a, bool b) {
    const bool gift = IsGift(inv, item);
    const std::string text = gift ? ItemText(item) : std::string();
    g_missionGives = g_missionGives && !gift;
    const int at = o_AddItem(inv, item, cat, index, a, b);
    if (gift) { Give(inv, item, cat, at, text); g_missionGives = true; }
    return at;
}
static bool (*o_UnlockDevice)(UObject*, FName, bool) = nullptr;
static bool H_UnlockDevice(UObject* pd, FName id, bool b) {
    if (g_missionGives) Send("DEV|" + id.ToString());
    return o_UnlockDevice(pd, id, b);
}
static bool (*o_AddProgressToken)(UObject*, FName, float) = nullptr;
static bool H_AddProgressToken(UObject* pd, FName id, float value) {
    if (g_missionGives) Send(Format("TOK|%s|%g", id.ToString().c_str(), value));
    return o_AddProgressToken(pd, id, value);
}
// End of the first mission: the player escapes in a stolen ship. It replaces every ship they own.
static void (*o_StolenShip)(UObject*) = nullptr;
static void H_StolenShip(UObject* pd) {
    if (coop::CurrentRole() == coop::Role::Host) { Send("SHIP"); LOGF("[story] the story changes our ship -> clients"); }
    o_StolenShip(pd);
}

// ---------------------------------------------------------------- host: tutorial hints
// Two kinds: a page shown by BP_HUD_Ingame.AddTutorialPrompt, and a card (WG_Tutorial_Message) that any script can put
// up. Blueprint calls of the second never leave the VM, but every card runs its own Construct.
static void (*o_ProcessInternal)(UObject*, void*, void*) = nullptr;
static UObject *g_hintFn = nullptr, *g_cardFn = nullptr;
static std::vector<UObject*> g_newCards;
struct SeenCard { UObject* card; double at; };
static std::vector<SeenCard> g_seenCards;
static double g_lookAt = 0;
static bool g_showing = false;                      // client: what runs now is the host's hint
// Every Blueprint function runs through here: nothing but the comparison may happen for the others.
static void H_ProcessInternal(UObject* ctx, void* stack, void* result) {
    UObject* node = UE_FIELD(UObject*, stack, es2off::FFrame::Node);
    if (node && (node == g_hintFn || node == g_cardFn) && !g_showing) {
        const bool host = coop::CurrentRole() == coop::Role::Host;
        if (node == g_cardFn) g_newCards.push_back(UE_FIELD(UObject*, stack, es2off::FFrame::Object));
        else if (const char* args = UE_FIELD(const char*, stack, es2off::FFrame::Locals)) {
            const FName id = *(const FName*)args;
            if (!id.IsNone() && !host) g_ownHints.push_back({id.ToString(), g_now});
            else if (!id.IsNone()) {
                Send(Format("HINT|%s|%.2f", id.ToString().c_str(), *(const float*)(args + 8)));
                LOGF("[story] hint %s -> clients", id.ToString().c_str());
            }
        }
    }
    o_ProcessInternal(ctx, stack, result);
}
// ShowTutorialMessage's parameter, and where the card keeps it.
static const struct { const char *param, *field; } kCard[] = {
    {"TitleText", "TitleText"}, {"ContentText", "ContentText"}, {"DisplayDuration", "DisplayDuration"}, {"MinWidth", "MinWidth"},
    {"MaxWidth", "MaxWidth"}, {"HorizontalAlignment", "HorizontalAlignment"}, {"VerticalAlignment", "VerticalAlignment"},
    {"Padding", "CustomPadding"}, {"InputActionsReplaceMap", "InputActionReplaceMap"}};
static std::string CardText(UObject* card) {
    std::string out;
    for (auto& k : kCard) {
        FProperty* p = FindProperty((UStruct*)GetClass(card), k.field);
        if (!p) continue;
        FString v;
        const void* at = reinterpret_cast<const char*>(card) + UE_FIELD(int32_t, p, es2off::FProperty::Offset_Internal);
        Rva<bool(FProperty*, FString*, const void*, const void*, UObject*, int, UObject*)>(es2rva::FProperty_ExportText_Direct)(
            p, &v, at, nullptr, nullptr, kDelimited, nullptr);
        out += std::string(k.param) + "=" + v.ToUtf8() + kSep;
    }
    return out;
}
// Title and text together: most cards have no title.
static std::string CardKey(const std::string& text) {
    const size_t title = text.find(kSep);
    return text.substr(0, title == std::string::npos ? title : text.find(kSep, title + 1));
}
static void HintTick(bool isHost) {
    if (g_now >= g_lookAt) {
        g_lookAt = g_now + 2.0;
        UObject* hud = Rva<UObject*(const UObject*)>(es2rva::UGameplayLib_GetESHUD)((const UObject*)GetWorld());
        g_hintFn = hud ? (UObject*)FindFunction(hud, "AddTutorialPrompt") : nullptr;
        UClass* card = FindClass("/Game/Blueprints/UI/WG_Tutorial_Message.WG_Tutorial_Message_C");
        UObject* cdo = card ? GetDefaultObject(card) : nullptr;
        g_cardFn = cdo ? (UObject*)FindFunction(cdo, "ExecuteUbergraph_WG_Tutorial_Message") : nullptr;
    }
    std::vector<UObject*> cards;
    cards.swap(g_newCards);
    for (UObject* c : cards) {
        bool seen = !c || !IsValidObject(c);
        // A card runs its script again and again; much later the same address is another card.
        for (size_t i = g_seenCards.size(); i-- > 0; ) {
            if (g_now - g_seenCards[i].at > 45) { g_seenCards.erase(g_seenCards.begin() + i); continue; }
            if (g_seenCards[i].card == c) { g_seenCards[i].at = g_now; seen = true; }
        }
        if (seen) continue;
        g_seenCards.push_back({c, g_now});
        if (g_seenCards.size() > 32) g_seenCards.erase(g_seenCards.begin());
        const std::string text = CardText(c);
        if (!isHost) { g_ownHints.push_back({CardKey(text), g_now}); continue; }
        Send("CARD|" + text);
        LOGF("[story] hint card -> clients: %s", CardKey(text).c_str());
    }
}

// ---------------------------------------------------------------- client
static std::string Cut(std::string& s, char at = '|') {
    const size_t p = s.find(at);
    std::string head = s.substr(0, p);
    s = p == std::string::npos ? std::string() : s.substr(p + 1);
    return head;
}
// The story takes every ship and the cargo away. Right for whoever plays the beginning along with the host; a player
// who came over with a career of their own must never lose a thing to it.
static void StolenShip() {
    UObject* pd = PlayerData();
    if (!pd) return;
    int ships = 0;
    const RawArray& own = UE_FIELD(RawArray, pd, es2off::UPlayerData::Ships);
    for (int i = 0; own.Data && i < own.Num; ++i)
        ships += UE_FIELD(UObject*, own.Data + (size_t)i * es2off::FShipData::__size, es2off::FShipData::ShipItemInstance) != nullptr;
    const int level = UE_FIELD(int32_t, pd, es2off::UPlayerData::PlayerLevel);
    bool done = false;
    const TArray<FName>& missions = UE_FIELD(TArray<FName>, pd, es2off::UPlayerData::CompletedMissions);
    for (int i = 0; i < missions.Num; ++i) done = done || missions.Data[i].ToString() == "M001";
    done = done && !world_state::FinishedWithHost("M001");        // the completion travels just ahead of the ship
    if (ships > 1 || level > 2 || done) {
        LOGF("[story] the host's story changes ships; we keep ours (ships=%d level=%d first mission done=%d)", ships, level, (int)done);
        return;
    }
    o_StolenShip(pd);
    LOGF("[story] we got the story's ship too");
    loadout::CheckForNewGear();
}
static void TakeItem(std::string body) {
    const int list = atoi(Cut(body).c_str()), cat = atoi(Cut(body).c_str()), index = atoi(Cut(body).c_str());
    UObject* pd = PlayerData();
    UObject* inv = pd ? ShipInventory(pd) : nullptr;
    UObject* item = inv ? ItemFromText(body) : nullptr;
    if (!item) { LOGF("[story] could not take over an item (%zu chars)", body.size()); return; }
    const FName id = UE_FIELD(FName, item, es2off::UItem::ItemTemplateID);
    const bool fits = list >= 0 && list < kListCount;
    if (fits && (HoldsKind(inv, kLists[list], id) || HoldsKind(inv, es2off::UInventory::Cargo, id))) {
        LOGF("[story] the mission gives %s; we have one", id.ToString().c_str());
        loadout::CheckForNewGear();             // maybe only just, from our own copy of the mission
        return;
    }
    bool fitted = false;
    if (fits) {
        const RawItems& l = UE_FIELD(RawItems, inv, kLists[list]);
        if (l.Data && index >= 0 && index < l.Num && !l.Data[index]) fitted = o_ReplaceItemAtIndex(inv, (uint8_t)cat, index, item);
    }
    if (!fitted) Rva<bool(UObject*, bool)>(es2rva::UInventoryLib_AddItemToRespectiveInventory)(item, true);
    LOGF("[story] the mission gave us %s%s", id.ToString().c_str(), fitted ? " (fitted)" : "");
    loadout::CheckForNewGear();
}
static void TakeGift(std::string msg) {
    const std::string kind = Cut(msg);
    UObject* pd = PlayerData();
    if (kind == "ITEM") TakeItem(msg);
    else if (kind == "DEV") o_UnlockDevice(pd, FName::Make(msg), false);
    else if (kind == "TOK") { const std::string id = Cut(msg); o_AddProgressToken(pd, FName::Make(id), (float)atof(msg.c_str())); }
}
static void ShowCard(std::string body) {
    UClass* lib = FindClass("/Game/Blueprints/FunctionLibraries/LIB_F_UI.LIB_F_UI_C");
    UObject* cdo = lib ? GetDefaultObject(lib) : nullptr;
    UFunction* fn = cdo ? FindFunction(cdo, "ShowTutorialMessage") : nullptr;
    if (!fn) { LOGF("[story] cannot show a hint card here"); return; }
    std::vector<uint8_t> parms(UE_FIELD(uint16_t, fn, es2off::UFunction::ParmsSize) + 64, 0);
    for (auto& p : GetProperties((UStruct*)fn, false)) {
        if (!(p.Flags & 0x80 /*CPF_Parm*/)) continue;
        uint8_t* at = parms.data() + p.Offset;
        if (p.Name == "__WorldContext") *(UObject**)at = (UObject*)GetWorld();
        if (p.TypeName == "MapProperty") { *(int32_t*)(at + 0x2C) = 128; *(int32_t*)(at + 0x30) = -1; }   // an empty TMap
    }
    while (!body.empty()) {
        std::string value = Cut(body, kSep);
        const std::string name = Cut(value, '=');
        for (auto& p : GetProperties((UStruct*)fn, false)) {
            if (!(p.Flags & 0x80) || p.Name != name) continue;
            const std::wstring w = es2coop::Utf8ToWide(value);
            Rva<const wchar_t*(FProperty*, const wchar_t*, void*, UObject*, int, void*)>(es2rva::FProperty_ImportText_Direct)(
                p.Prop, w.c_str(), parms.data() + p.Offset, nullptr, kDelimited, nullptr);
            // IsModal stays false: the host stopping to read must not take the controls from somebody in a fight.
            if (name == "DisplayDuration") { double& d = *(double*)(parms.data() + p.Offset); if (d < 10.0) d = 10.0; }
        }
    }
    g_showing = true;
    ProcessEvent(cdo, fn, parms.data());             // the few texts in parms are not given back
    g_showing = false;
    LOGF("[story] hint card shown");
}
static void ShowHint(std::string body) {
    const std::string kind = Cut(body);
    const std::string key = kind == "CARD" ? CardKey(body) : body.substr(0, body.find('|'));
    for (const Hint& h : g_ownHints) if (h.what == key) { LOGF("[story] hint already on our screen: %s", key.c_str()); return; }
    if (kind == "CARD") { ShowCard(body); return; }
    UObject* hud = Rva<UObject*(const UObject*)>(es2rva::UGameplayLib_GetESHUD)((const UObject*)GetWorld());
    UFunction* fn = hud ? FindFunction(hud, "AddTutorialPrompt") : nullptr;
    if (!fn) return;
    struct { FName id; float delay; uint8_t pad[32]; } parms{};
    parms.id = FName::Make(Cut(body)); parms.delay = (float)atof(body.c_str());
    g_showing = true;
    ProcessEvent(hud, fn, &parms);
    g_showing = false;
    LOGF("[story] hint %s shown", parms.id.ToString().c_str());
}

bool OnClientMessage(const std::string& op, const std::string& body) {
    if (op != "ST") return false;
    std::string rest = body;
    const size_t seq = strtoul(Cut(rest).c_str(), nullptr, 10), total = strtoul(Cut(rest).c_str(), nullptr, 10);
    if (seq == 0) g_parts.clear();
    g_parts += rest;
    if (seq + 1 != total) return true;
    const std::string kind = g_parts.substr(0, g_parts.find('|'));
    // At once: the film that follows takes us out of the session, and the ship we come back with is sent on joining.
    if (kind == "SHIP") StolenShip();
    else if (kind == "HINT" || kind == "CARD") { if (g_hints.size() < 16) g_hints.push_back({g_parts, g_now}); }
    else if (g_gifts.size() < 256) g_gifts.push_back(g_parts);
    g_parts.clear();
    return true;
}
void Tick(float dt, bool isHost) {
    g_now += dt;
    HintTick(isHost);
    if (isHost) return;
    while (!g_ownHints.empty() && g_now - g_ownHints.front().at > 30) g_ownHints.pop_front();
    while (!g_gifts.empty() && PlayerData()) { std::string m = g_gifts.front(); g_gifts.pop_front(); TakeGift(m); }
    // A moment's wait: our own copy may be about to show the same.
    if (!g_hints.empty() && g_now - g_hints.front().at > 1.5 && world_state::HudSettled()) {
        const std::string m = g_hints.front().what;
        g_hints.pop_front();
        ShowHint(m);
    }
}
void OnWorldChanged() { g_hints.clear(); g_ownHints.clear(); g_parts.clear(); g_newCards.clear(); g_seenCards.clear(); g_hintFn = g_cardFn = nullptr; g_lookAt = 0; }
void ResetSession() { g_gifts.clear(); OnWorldChanged(); }

// Test aid for what only a mission does: hand the clients a copy of something we carry, or put a hint card up for them.
static void CmdStory(const console::Args& a, std::string& out) {
    UObject* pd = PlayerData();
    UObject* inv = pd ? ShipInventory(pd) : nullptr;
    if (coop::CurrentRole() != coop::Role::Host || !inv) { out += "host only, in a session\n"; return; }
    if (a.size() > 2 && a[1] == "card") { Send(Format("CARD|TitleText=INVTEXT(\"%s\")%cContentText=INVTEXT(\"%s\")%cDisplayDuration=10%cMinWidth=700%cMaxWidth=700%cVerticalAlignment=VAlign_Top%c",
                                                     a[2].c_str(), kSep, a.size() > 3 ? a[3].c_str() : "", kSep, kSep, kSep, kSep, kSep)); out += "sent\n"; return; }
    if (a.size() > 4 && a[1] == "give") {
        const int list = atoi(a[2].c_str()), index = atoi(a[3].c_str());
        const RawItems* l = list >= 0 && list < kListCount ? &UE_FIELD(RawItems, inv, kLists[list]) : nullptr;
        if (!l || index < 0 || index >= l->Num || !l->Data[index]) { out += "nothing there\n"; return; }
        Give(inv, l->Data[index], atoi(a[4].c_str()), index, ItemText(l->Data[index]));
        out += "sent\n";
        return;
    }
    out += "usage: story card <title> [text] | story give <list 0-9> <index> <EInventoryCategory>\n";
}

void OnInit() {
    console::Register("story", "story card <title> [text] | give <list> <index> <category> - send clients a hint card or a copy of our item [dev]", CmdStory);
    InstallThunks();
    hooks::Install("UInventory::ReplaceItemAtIndex", es2rva::UInventory_ReplaceItemAtIndex, (void*)&H_ReplaceItemAtIndex, (void**)&o_ReplaceItemAtIndex);
    hooks::Install("UInventory::AddItem", es2rva::UInventory_AddItem, (void*)&H_AddItem, (void**)&o_AddItem);
    hooks::Install("UPlayerData::UnlockDevice", es2rva::UPlayerData_UnlockDevice, (void*)&H_UnlockDevice, (void**)&o_UnlockDevice);
    hooks::Install("UPlayerData::AddProgressToken", es2rva::UPlayerData_AddProgressToken, (void*)&H_AddProgressToken, (void**)&o_AddProgressToken);
    hooks::Install("UPlayerData::ChangeToStolenOutlawShip", es2rva::UPlayerData_ChangeToStolenOutlawShip, (void*)&H_StolenShip, (void**)&o_StolenShip);
    hooks::Install("UObject::ProcessInternal", es2rva::UObject_ProcessInternal, (void*)&H_ProcessInternal, (void**)&o_ProcessInternal);
}
}
