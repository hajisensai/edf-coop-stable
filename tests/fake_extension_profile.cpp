// Test-only AF presence/readiness exports, isolated from the real game/plugin.
#include "../src/extension_api.h"
#include <cstring>
#include <algorithm>
#include <mutex>
#include <string>
static bool ready = true;
static unsigned version = EDF6AF_SUPPORT_PROTOCOL_VERSION;
static unsigned missionMode = 0;
static std::mutex admissionMutex;
static EDF6AFMissionAdmissionState admission = {sizeof(EDF6AFMissionAdmissionState), 1};
// Test-controlled world authority; this fixture does not model AF's game lifecycle.
extern "C" __declspec(dllexport) void EDF6COOP_CALL FakeAF_SetAdmission(uint32_t phase, const char* participant) {
    const std::lock_guard<std::mutex> lock(admissionMutex);
    admission = {};
    admission.size = sizeof(admission);
    admission.phase = phase;
    if (phase != 1) admission.worldEpoch = 11;
    if (participant && *participant) {
        admission.participantCount = 1;
        strncpy_s(admission.participants[0].id, participant, _TRUNCATE);
    }
}
extern "C" __declspec(dllexport) uint32_t EDF6COOP_CALL EDF6AF_GetMissionAdmissionState(
    uint32_t apiVersion, uint32_t outSize, EDF6AFMissionAdmissionState* out) {
    if (!out || apiVersion != EDF6AF_MISSION_ADMISSION_VERSION || outSize != sizeof(*out)) return 0;
    const std::lock_guard<std::mutex> lock(admissionMutex);
    *out = admission;
    return 1;
}
static unsigned creationCount = 0;
static int32_t creationIndex = -1;
static const void* creationObject = nullptr;
static const void* creationControl = nullptr;
extern "C" __declspec(dllexport) unsigned FakeAF_CreationCount() { return creationCount; }
extern "C" __declspec(dllexport) int32_t FakeAF_CreationIndex() { return creationIndex; }
extern "C" __declspec(dllexport) const void* FakeAF_CreationObject() { return creationObject; }
extern "C" __declspec(dllexport) const void* FakeAF_CreationControl() { return creationControl; }
#ifndef FAKE_AF_NO_OBSERVER
extern "C" __declspec(dllexport) void EDF6COOP_CALL EDF6AF_MissionPlayerCreated(
    int32_t index, const void* object, const void* control) {
    ++creationCount; creationIndex = index; creationObject = object; creationControl = control;
}
#endif
extern "C" __declspec(dllexport) void EDF6AF_DecodeRoomType() {}
#ifndef FAKE_AF_NO_NAMESPACE
// All Forces' room namespace (its mod_room.h, room protocol 2): SEARCH_TYPE prefix and the AF_PROFILE value. Without
// them (FAKE_AF_NO_NAMESPACE) this is an All Forces of room protocol 1, every release up to 2026-10.
extern "C" __declspec(dllexport) int64_t EDF6AF_RoomPrefix() { return 0x41460200; }
extern "C" __declspec(dllexport) int64_t EDF6AF_RoomProfile() { return 2; }
#endif
#ifndef FAKE_AF_NO_PACKS
// All Forces' mission-pack check (EDF6AF_RoomPackCompatible): this fixture's one installed pack is content 65 with
// identity "P65"; every other content id is no pack of ours. The last call is kept for the test.
static int64_t lastPackContent = -2;
static char lastPack[64] = "(none)";
extern "C" __declspec(dllexport) int EDF6AF_RoomPackCompatible(int64_t dlc, const char* afPack) {
    lastPackContent = dlc;
    strncpy_s(lastPack, afPack ? afPack : "(null)", _TRUNCATE);
    if (dlc < 65 || dlc > 71) return 1;
    return dlc == 65 && afPack && !strcmp(afPack, "P65") ? 1 : 0;
}
extern "C" __declspec(dllexport) int64_t FakeAF_LastPackContent() { return lastPackContent; }
extern "C" __declspec(dllexport) const char* FakeAF_LastPack() { return lastPack; }
#endif
extern "C" __declspec(dllexport) bool EDF6AF_RoomIsolationReady() { return ready; }
extern "C" __declspec(dllexport) void FakeAF_SetReady(bool value) { ready = value; }
extern "C" __declspec(dllexport) unsigned EDF6AF_SupportProtocolVersion() { return version; }
extern "C" __declspec(dllexport) void FakeAF_SetVersion(unsigned value) { version = value; }
extern "C" __declspec(dllexport) void FakeAF_SetMission(unsigned value) { missionMode = value; }
extern "C" __declspec(dllexport) uint32_t EDF6COOP_CALL EDF6AF_AllowMissionPlayer(int32_t index) {
    return index == 1 ? 1u : 0u;
}
// SetMission(7): All Forces' world is these participants (ids separated by '\n'), at this world epoch: a GameNet room's
// real members, for the extension transport between machines.
static std::mutex participantMutex;
static std::string fakeParticipants;
static uint64_t fakeEpoch = 0;
extern "C" __declspec(dllexport) void EDF6COOP_CALL FakeAF_SetParticipants(uint64_t epoch, const char* ids) {
    const std::lock_guard<std::mutex> lock(participantMutex);
    fakeEpoch = epoch;
    fakeParticipants = ids ? ids : "";
    missionMode = 7;
}
extern "C" __declspec(dllexport) uint32_t EDF6COOP_CALL EDF6AF_GetMissionParticipants(
    uint32_t apiVersion, uint32_t outSize, EDF6AFMissionParticipants* out) {
    if (!out || apiVersion != 1 || outSize != sizeof(*out)) return 0;
    *out = {};
    out->size = sizeof(*out);
    if (missionMode == 7) {
        const std::lock_guard<std::mutex> lock(participantMutex);
        out->ready = 1;
        out->worldEpoch = fakeEpoch;
        size_t at = 0;
        while (at < fakeParticipants.size() && out->participantCount < 1024) {
            const size_t end = std::min(fakeParticipants.find('\n', at), fakeParticipants.size());
            strncpy_s(out->participants[out->participantCount++].id, fakeParticipants.substr(at, end - at).c_str(), _TRUNCATE);
            at = end + 1;
        }
        return 1;
    }
    out->ready = missionMode == 1 ? 0u : 1u;
    out->worldEpoch = missionMode == 5 ? 0u : 7u;
    out->participantCount = missionMode == 2 ? 1025u : 2u;
    out->reserved = missionMode == 6 ? 1u : 0u;
    memcpy(out->participants[0].id, "self", 5);
    memcpy(out->participants[1].id, missionMode == 3 ? "self" : "peer", 5);
    if (missionMode == 4) memset(out->participants[1].id, 'x', 65);
    return 1;
}
