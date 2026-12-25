#pragma once
#include <string>
namespace loot {
void Register();
void OnInit();
bool OnClientOp(const std::string& op, const std::string& body);
void HostTick(float dt);  // send the queued announcements at a steady rate
void Reset();           // the world or the session changed
void ClientTick();      // spawn the mirrored pickups queued by OnClientOp (never from the receive path)
}
