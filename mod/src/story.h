#pragma once
#include <string>
// What a mission's script does to "the player": gifts, unlocks, the story's ship change and tutorial hints. Missions
// run on the host only, so a client saw and got none of it.
namespace story {
void OnInit();
bool OnClientMessage(const std::string& op, const std::string& body);
void Tick(float dt, bool isHost);
void OnWorldChanged();
void ResetSession();
}
