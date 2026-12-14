#pragma once
#include <map>
#include <string>
#include "lobby_marker.h"
namespace dn {
class RoomView;
namespace ext { class ExtNet; }
// The room's facts for the extension sessions (ext_net.h), from All Forces' world participants, the lobby's
// extension profiles and the game's room. EOS tick only; caller holds the RoomView lock. `profiles` gets every
// lobby member's profile (empty when they could not be read), for the host's admission (eos_hooks).
// This is the production publisher used by eos_hooks and exercised with the real marker/AF ABI in its test.
void publishExtensionRoom(ext::ExtNet& net, LobbyMarker& marker, const RoomView& view, const std::string& room,
                          bool parked, std::map<std::string, LobbyMarker::ExtensionProfile>* profiles = nullptr);
}
