#include "ext_net.h"
#include "extension_room.h"
#include "extension_bridge.h"
#include "lobby_marker.h"
#include "room_view.h"
#include <algorithm>

namespace dn {
// Every participant of All Forces' world is a peer of the room's roster; the sessions go to those of them that
// are in the game's room and publish the extension profile under their current identity (eligible). One that is
// not stays UNAVAILABLE without holding anybody else back (the host removes it: eos_hooks).
void publishExtensionRoom(ext::ExtNet& net, LobbyMarker& marker, const RoomView& view, const std::string& room,
                          bool parked, std::map<std::string, LobbyMarker::ExtensionProfile>* profiles) {
    std::map<std::string, LobbyMarker::ExtensionProfile> seen;
    const bool read = marker.extensionProfiles(seen);
    if (profiles) *profiles = seen;
    uint64_t worldEpoch = 0;
    std::vector<std::string> participants;
    const bool known = readMissionParticipants(worldEpoch, participants);
    const auto owner = marker.ownerId();
    const char* why = !read ? "no extension profiles (our All Forces is not loaded, or no copy of the lobby)"
                      : !known ? "All Forces has no world"
                      : owner.empty() ? "no room owner"
                      : parked ? "our entry waits for the host"
                      : !view.active() || view.awaitingHost() || room.empty() ? "not in a room"
                      : nullptr;
    if (why) {
        net.clearRoom(why);
        return;
    }
    auto gameMembers = view.members();
    std::sort(gameMembers.begin(), gameMembers.end());
    std::vector<std::string> eligible;
    for (const auto& id : participants) {
        const auto profile = seen.find(id);
        if (profile != seen.end() && profile->second == LobbyMarker::ExtensionProfile::Compatible &&
            std::binary_search(gameMembers.begin(), gameMembers.end(), id))
            eligible.push_back(id);
    }
    net.setRoom(room, owner, std::move(participants), std::move(eligible), worldEpoch);
}
}
