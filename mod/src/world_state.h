#pragma once
#include <string>
#include "ue.h"

// Shared world state: mission/objective progress, dialog, and kill XP.
namespace world_state {
void Register();
void OnInit();
bool OnServerOp(ue::APlayerController* from, const std::string& op, const std::string& body);
bool OnClientOp(const std::string& op, const std::string& body);
void Tick(float dt, bool isHost);
void OnPlayerJoined(ue::APlayerController* pc);   // host: queue a full snapshot for a joiner (paced out in Tick)
void OnJoining();                                 // client: a session starts; missions are compared with the host's afresh
void ResetSession();                              // the save this snapshot describes is gone
bool HudSettled();                      // client: our ship, and with it the HUD, has stayed the same for a moment
bool FinishedWithHost(const std::string& missionId);   // client: completed in this session, by playing along
}
