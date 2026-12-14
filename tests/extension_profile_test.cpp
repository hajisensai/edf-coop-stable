#include "../src/ext_net.h"
#include "../src/lobby_marker.h"
#include "../src/extension_bridge.h"
#include "../src/extension_room.h"
#include "../src/room_view.h"
#include <cstdio>
#include <string>
#include <chrono>
#include <thread>
#include "loopback_guard.h"
namespace {
int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
template<typename T> T function(HMODULE module, const char* name) {
    return reinterpret_cast<T>(GetProcAddress(module, name));
}
using Profile = dn::LobbyMarker::ExtensionProfile;
// Whether our own profile is ready (the marker read the lobby), and `peer`'s profile as the marker sees it.
bool ready(dn::LobbyMarker& marker) {
    std::map<std::string, Profile> out;
    return marker.extensionProfiles(out);
}
Profile profile(dn::LobbyMarker& marker, const char* peer) {
    std::map<std::string, Profile> out;
    if (!marker.extensionProfiles(out)) return Profile::Unknown;
    const auto it = out.find(peer);
    return it == out.end() ? Profile::Unknown : it->second;
}
// A carrier that loses everything: the publisher test needs the room's facts, not traffic.
class Nowhere final : public dn::ext::Carrier {
public:
    bool usable(const std::string&) override { return false; }
    bool send(const std::string&, const uint8_t*, size_t) override { return false; }
};
}
int main(int argc, char** argv) {
    testguard::LoopbackGuard loopbackGuard;  // every UDP socket of this test on loopback (loopback_guard.h)
    if (argc != 3 && argc != 4) return 2;
    HMODULE eos = LoadLibraryA(argv[1]);
    if (!eos) return 2;
    const auto reset = function<void(*)(const char*)>(eos, "FakeEos_Reset");
    const auto lobby = function<void(*)(const char*, const char*)>(eos, "FakeEos_EnterLobby");
    const auto user = function<EOS_ProductUserId(*)(const char*)>(eos, "FakeEos_User");
    const auto tick = function<void(*)(void*)>(eos, "EOS_Platform_Tick");
    const auto text = function<const char*(*)(const char*, const char*)>(eos, "FakeEos_Text");
    const auto setText = function<void(*)(const char*, const char*, const char*)>(eos, "FakeEos_SetText");
    const auto clear = function<void(*)(const char*)>(eos, "FakeEos_ClearTexts");
    const auto add = function<void(*)(const char*)>(eos, "FakeEos_AddMember");
    const auto remove = function<void(*)(const char*)>(eos, "FakeEos_RemoveMember");
    const auto owner = function<void(*)(const char*)>(eos, "FakeEos_SetOwner");
    const auto copyFails = function<void(*)(int)>(eos, "FakeEos_SetCopyFails");
    if (!reset || !lobby || !user || !tick || !text || !setText || !clear || !add || !remove || !owner || !copyFails) return 2;
    reset("self"); lobby("room", "self");
    dn::LobbyMarker marker;
    CHECK(marker.init(eos));
    marker.entered(reinterpret_cast<EOS_HLobby>(1), "room", user("self"), true);
    marker.setIdentity("0123456789abcdef0123456789abcdef");
    marker.tick(); tick(nullptr);
    auto published = [&](const char* key) { const char* value = text("self", key); return value ? std::string(value) : ""; };
    // EOS rejects empty text attributes atomically: disabled extensions must not
    // break vanilla Coop's identity/host-address publication.
    CHECK(published("EDF6DN_EXT") == "disabled");
    CHECK(published("EDF6DN_ID") == "0123456789abcdef0123456789abcdef");
    CHECK(!ready(marker));
    uint64_t worldEpoch = 0;
    std::vector<std::string> participants;
    CHECK(!dn::readMissionParticipants(worldEpoch, participants));
    HMODULE af = LoadLibraryA(argv[2]);
    if (!af) return 2;
    const auto afReady = function<void(*)(bool)>(af, "FakeAF_SetReady");
    const auto version = function<void(*)(unsigned)>(af, "FakeAF_SetVersion");
    const auto mission = function<void(*)(unsigned)>(af, "FakeAF_SetMission");
    if (!afReady || !version || !mission) return 2;
    CHECK(!dn::readMissionParticipants(worldEpoch, participants)); // patched native gate mandatory
    dn::setExtensionMissionGateReady(true);
    CHECK(dn::readMissionParticipants(worldEpoch, participants) && worldEpoch == 7 &&
        participants == std::vector<std::string>({"peer", "self"}));
    for (unsigned malformed = 1; malformed <= 6; ++malformed) {
        mission(malformed);
        CHECK(!dn::readMissionParticipants(worldEpoch, participants) && worldEpoch == 0 && participants.empty());
    }
    mission(0);
    marker.memberJoined(); marker.tick(); tick(nullptr);
    CHECK(published("EDF6DN_EXT") == "af-support/3");
    // The owner running All Forces says what its room requires.
    CHECK(published("EDF6DN_EXT_REQUIRED") == dn::LobbyMarker::kExtensionRequired);
    CHECK(ready(marker));
    version(2); CHECK(!ready(marker)); version(EDF6AF_SUPPORT_PROTOCOL_VERSION);
    add("peer");
    setText("peer", "EDF6DN_ID", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    CHECK(profile(marker, "peer") == Profile::Unknown); // nothing published yet (no Coop of this version)
    setText("peer", "EDF6DN_EXT", "af-support/2");
    CHECK(profile(marker, "peer") == Profile::Incompatible); // the previous ABI
    setText("peer", "EDF6DN_EXT", "af-support/1");
    CHECK(profile(marker, "peer") == Profile::Incompatible);
    setText("peer", "EDF6DN_EXT", "af-support/3");
    CHECK(profile(marker, "peer") == Profile::Compatible);
    clear("peer");
    CHECK(profile(marker, "peer") == Profile::Compatible); // the same observed identity survives an incomplete EOS snapshot
    setText("peer", "EDF6DN_EXT", "disabled"); CHECK(profile(marker, "peer") == Profile::Incompatible);
    clear("peer"); CHECK(profile(marker, "peer") == Profile::Incompatible); // a missing snapshot does not lift a refusal
    setText("peer", "EDF6DN_EXT", "af-support/3");
    copyFails(1); CHECK(!ready(marker)); copyFails(0);
    afReady(false); CHECK(!ready(marker));
    marker.memberJoined(); marker.tick(); tick(nullptr);
    CHECK(published("EDF6DN_EXT") == "disabled");
    afReady(true); CHECK(ready(marker)); // actual local module, not its stale EOS marker, decides local capability
    marker.memberJoined(); marker.tick(); tick(nullptr);
    CHECK(profile(marker, "peer") == Profile::Compatible);
    // Same PUID, replacement process identity: an absent profile cannot inherit the old grant.
    clear("peer"); setText("peer", "EDF6DN_ID", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    marker.memberIdentities(); CHECK(profile(marker, "peer") == Profile::Unknown);
    setText("peer", "EDF6DN_EXT", "af-support/3"); CHECK(profile(marker, "peer") == Profile::Compatible);
    setText("peer", "EDF6DN_ID", "invalid"); CHECK(profile(marker, "peer") != Profile::Compatible);
    setText("peer", "EDF6DN_ID", "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb");
    CHECK(profile(marker, "peer") == Profile::Compatible);
    marker.memberGone("peer"); clear("peer"); CHECK(profile(marker, "peer") == Profile::Unknown);
    setText("peer", "EDF6DN_ID", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    setText("peer", "EDF6DN_EXT", "af-support/3");
    marker.memberIdentities(); CHECK(profile(marker, "peer") == Profile::Compatible);
    // A new room starts with nothing observed.
    lobby("replacement-room", "self"); add("peer");
    marker.entered(reinterpret_cast<EOS_HLobby>(1), "replacement-room", user("self"), true);
    clear("peer"); CHECK(profile(marker, "peer") == Profile::Unknown);
    marker.left(); lobby("room", "self"); add("peer");
    marker.entered(reinterpret_cast<EOS_HLobby>(1), "room", user("self"), true);
    setText("peer", "EDF6DN_ID", "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    setText("peer", "EDF6DN_EXT", "af-support/3");
    marker.memberIdentities(); CHECK(profile(marker, "peer") == Profile::Compatible);

    // The actual EOS-tick publisher against the real marker, AF ABI and extension sessions: the room's facts, per
    // peer. A member that is not compatible is UNAVAILABLE without holding the others back.
    dn::ext::ExtNet net;
    net.setCarrier(dn::ext::Via::Eos, std::make_shared<Nowhere>());
    net.setLocalUser("self");
    net.start();
    dn::RoomView view; view.reset("self", {"self", "peer"});
    std::map<std::string, Profile> seen;
    auto publish = [&] {
        dn::publishExtensionRoom(net, marker, view, "room", false, &seen);
        EDF6CoopRoomStatus room{}; room.size = sizeof(room); net.roomStatus(room); return room;
    };
    auto first = publish();
    CHECK(first.ready && first.isHost && first.peerCount == 1 && first.worldEpoch == 7);
    CHECK(seen.size() == 1 && seen["peer"] == Profile::Compatible);
    CHECK(net.unreachable().empty()); // just listed: within the admission time
    add("lobby-only"); view.admit("lobby-only", dn::kJoined);
    auto after = publish();
    CHECK(after.ready && after.rosterVersion == first.rosterVersion); // a lobby-only member is not in the world
    CHECK(seen.count("lobby-only") && seen["lobby-only"] == Profile::Unknown); // admission sees it all the same
    setText("lobby-only", "EDF6DN_EXT", "af-support/2");
    publish(); CHECK(seen["lobby-only"] == Profile::Incompatible);
    remove("lobby-only"); view.admit("lobby-only", dn::kLeft);
    after = publish(); CHECK(after.ready && after.rosterVersion == first.rosterVersion);
    setText("peer", "EDF6DN_EXT", "disabled");
    after = publish();
    CHECK(after.ready && after.peerCount == 1 && seen["peer"] == Profile::Incompatible); // the room stays; the peer is out
    setText("peer", "EDF6DN_EXT", "af-support/3"); publish(); CHECK(seen["peer"] == Profile::Compatible);
    owner("peer"); view.promoted("peer", GetTickCount64());
    after = publish();
    CHECK(after.rosterVersion != first.rosterVersion && !after.isHost); // a new host is a new room
    afReady(false); CHECK(!publish().ready); afReady(true);
    marker.left(); CHECK(!ready(marker));
    FreeLibrary(af);
    if (argc == 4) {
        const HMODULE legacy = LoadLibraryA(argv[3]);
        CHECK(legacy != nullptr);
        if (legacy) {
            marker.entered(reinterpret_cast<EOS_HLobby>(1), "room", user("self"), true);
            marker.tick(); tick(nullptr);
            // Without the successful-creation observer the profile is not offered.
            CHECK(published("EDF6DN_EXT") == "disabled" && !ready(marker));
            FreeLibrary(legacy);
        }
    }
    FreeLibrary(eos);
    printf("extension profile: %d checks, %d failures\n", checks, failures);
    if (!loopbackGuard.report("ExtensionProfileTests")) ++failures;
    return failures ? 1 : 0;
}
