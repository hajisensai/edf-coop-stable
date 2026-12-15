#include <windows.h>
#include "ext_net.h"
#include "extension_bridge.h"
#include "room_view.h"
#include <cstring>
#include <algorithm>

namespace {
using dn::ext::ExtNet;
std::atomic<bool> stopped{false};
std::atomic<bool> missionGateReady{false};
bool peerId(const EDF6CoopPeer* peer) { return peer && memchr(peer->id, '\0', sizeof(peer->id)) && peer->id[0]; }
std::shared_ptr<ExtNet> net() { return stopped.load() ? nullptr : dn::ext::boundExtNet(); }

uint32_t EDF6COOP_CALL room(EDF6CoopRoomStatus* out) noexcept {
    if (!out || out->size != sizeof(*out)) return 0;
    try {
        if (auto n = net()) n->roomStatus(*out);
        else { *out = {}; out->size = sizeof(*out); }
        return 1;
    } catch (...) { *out = {}; out->size = sizeof(*out); return 0; }
}
uint32_t EDF6COOP_CALL peer(uint64_t rosterVersion, uint32_t index, EDF6CoopPeerStatus* out) noexcept {
    if (!out || out->size != sizeof(*out)) return 0;
    try {
        auto n = net();
        if (n && n->peerStatus(rosterVersion, index, *out)) return 1;
        *out = {}; out->size = sizeof(*out);
        return 0;
    } catch (...) { *out = {}; out->size = sizeof(*out); return 0; }
}
uint32_t EDF6COOP_CALL send(uint64_t generation, const EDF6CoopPeer* target, uint32_t lane, const void* data,
                            uint32_t bytes, uint32_t maxPendingBytes, uint32_t maxPendingMessages) noexcept {
    if (!peerId(target)) return EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    try {
        auto n = net();
        return n ? n->send(generation, target->id, lane, static_cast<const uint8_t*>(data), bytes, maxPendingBytes,
                           maxPendingMessages) : EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    } catch (...) { return EDF6COOP_EXTENSION_SEND_UNAVAILABLE; }
}
uint32_t EDF6COOP_CALL broadcast(uint64_t rosterVersion, uint32_t lane, const void* data, uint32_t bytes,
                                 uint32_t maxPendingBytes, uint32_t maxPendingMessages) noexcept {
    try {
        auto n = net();
        return n ? n->broadcast(rosterVersion, lane, static_cast<const uint8_t*>(data), bytes, maxPendingBytes,
                                maxPendingMessages) : EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    } catch (...) { return EDF6COOP_EXTENSION_SEND_UNAVAILABLE; }
}
uint32_t EDF6COOP_CALL sendState(uint64_t generation, const EDF6CoopPeer* target, uint32_t key, const void* data,
                                 uint32_t bytes) noexcept {
    if (!peerId(target)) return EDF6COOP_EXTENSION_STATE_UNAVAILABLE;
    try {
        auto n = net();
        return n ? n->sendState(generation, target->id, key, static_cast<const uint8_t*>(data), bytes)
                 : EDF6COOP_EXTENSION_STATE_UNAVAILABLE;
    } catch (...) { return EDF6COOP_EXTENSION_STATE_UNAVAILABLE; }
}
uint32_t EDF6COOP_CALL poll(uint64_t rosterVersion, EDF6CoopExtensionMessage* messages, uint32_t maxMessages,
                            void* buffer, uint32_t bufferBytes, uint32_t* outCount) noexcept {
    if (outCount) *outCount = 0;
    if (!messages || !buffer || !outCount) return 0;
    try {
        auto n = net();
        uint32_t count = 0;
        if (!n || !n->poll(rosterVersion, messages, maxMessages, static_cast<uint8_t*>(buffer), bufferBytes, count))
            return 0;
        *outCount = count;
        return 1;
    } catch (...) { return 0; }
}
uint32_t EDF6COOP_CALL pollEvents(EDF6CoopPeerEvent* events, uint32_t maxEvents, uint32_t* outCount) noexcept {
    if (outCount) *outCount = 0;
    if (!events || !outCount) return 0;
    try {
        auto n = net();
        if (!n) return 1;
        uint32_t count = 0;
        const uint32_t r = n->pollEvents(events, maxEvents, count);
        *outCount = count;
        return r;
    } catch (...) { return 0; }
}
uint32_t EDF6COOP_CALL flush() noexcept {
    try {
        if (auto n = net()) { n->flush(); return 1; }
        return 0;
    } catch (...) { return 0; }
}
}
namespace dn {
bool missionAdmissionRequired() { return GetModuleHandleW(L"EDF6VehicleCrew.dll") != nullptr; }
WorldAdmission readMissionAdmission() {
    WorldAdmission out;
    out.present = missionAdmissionRequired();
    if (!out.present || !missionGateReady.load()) return out;
    const auto module = GetModuleHandleW(L"EDF6VehicleCrew.dll");
    const auto read = reinterpret_cast<EDF6AFGetMissionAdmissionStateFn>(
        GetProcAddress(module, "EDF6AF_GetMissionAdmissionState"));
    if (!read) return out;
    auto snapshot = std::make_unique<EDF6AFMissionAdmissionState>();
    snapshot->size = sizeof(*snapshot);
    if (read(EDF6AF_MISSION_ADMISSION_VERSION, sizeof(*snapshot), snapshot.get()) != 1 ||
        snapshot->size != sizeof(*snapshot) || snapshot->reserved || snapshot->phase > 4 ||
        snapshot->participantCount > EDF6AF_MISSION_MAX_PARTICIPANTS) return out;
    WorldAdmission candidate;
    candidate.present = true;
    candidate.phase = static_cast<WorldPhase>(snapshot->phase);
    candidate.epoch = snapshot->worldEpoch;
    for (uint32_t i = 0; i < snapshot->participantCount; ++i) {
        const auto& peer = snapshot->participants[i];
        const auto end = static_cast<const char*>(memchr(peer.id, '\0', sizeof(peer.id)));
        if (!end || end == peer.id || peer.id[0] == '#') return out;
        candidate.participants.emplace_back(peer.id, static_cast<size_t>(end - peer.id));
    }
    std::vector<std::string> encoded;
    appendWorldAdmission(encoded, candidate);
    candidate = parseWorldAdmission(encoded);
    return candidate.present ? candidate : out;
}
void shutdownExtensionTransport() noexcept { stopped.store(true); }
bool readMissionParticipants(uint64_t& epoch, std::vector<std::string>& members) {
    epoch = 0;
    members.clear();
    if (!missionGateReady.load()) return false;
    const auto module = GetModuleHandleW(L"EDF6VehicleCrew.dll");
    if (!module) return false;
    const auto read = reinterpret_cast<EDF6AFGetMissionParticipantsFn>(GetProcAddress(module, "EDF6AF_GetMissionParticipants"));
    if (!read) return false;
    auto snapshot = std::make_unique<EDF6AFMissionParticipants>();
    snapshot->size = sizeof(*snapshot);
    if (read(EDF6AF_MISSION_PARTICIPANTS_VERSION, sizeof(*snapshot), snapshot.get()) != 1 ||
        snapshot->size != sizeof(*snapshot) || snapshot->ready != 1 || snapshot->reserved ||
        !snapshot->worldEpoch || !snapshot->participantCount ||
        snapshot->participantCount > EDF6AF_MISSION_MAX_PARTICIPANTS) return false;
    for (uint32_t i = 0; i < snapshot->participantCount; ++i) {
        const auto& peer = snapshot->participants[i];
        const auto end = static_cast<const char*>(memchr(peer.id, '\0', sizeof(peer.id)));
        if (!end || end == peer.id) { members.clear(); return false; }
        members.emplace_back(peer.id, static_cast<size_t>(end - peer.id));
    }
    std::sort(members.begin(), members.end());
    if (std::adjacent_find(members.begin(), members.end()) != members.end()) { members.clear(); return false; }
    epoch = snapshot->worldEpoch;
    return true;
}
void setExtensionMissionGateReady(bool ready) noexcept { missionGateReady.store(ready); }
}

extern "C" __declspec(dllexport) uint32_t EDF6COOP_CALL EDF6Coop_MissionAdmissionReady() noexcept {
    return !stopped.load() && missionGateReady.load() ? 1u : 0u;
}

extern "C" __declspec(dllexport) uint32_t EDF6COOP_CALL EDF6CoopGetExtensionApi(
    uint32_t version, uint32_t outSize, EDF6CoopExtensionApi* out) noexcept {
    if (!out || version != EDF6COOP_EXTENSION_VERSION || outSize != sizeof(*out)) return 0;
    *out = {sizeof(*out), EDF6COOP_EXTENSION_VERSION, room, peer, send, broadcast, sendState, poll, pollEvents, flush};
    return 1;
}
