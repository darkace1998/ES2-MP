#pragma once
#include <string>
#include <vector>

// LAN game discovery: a host on an IP listen server announces itself by UDP broadcast, and any
// instance that is not in a session lists what it hears -- so a LAN join needs no typed address.
namespace lan {
struct Host {
    std::string addr;      // "<ip>:<port>", ready for `connect`
    std::string name;      // the host's player name
    std::string world;     // the map it is in
    int players = 0, maxPlayers = 0;
};
void Register();
void OnInit();
std::vector<Host> Hosts();  // games heard in the last few seconds, oldest first; game thread
}
