#pragma once
#include <memory>
#include <string>
#include <vector>
#include <cstdint>
namespace dn {
class DirectNet;
struct WorldAdmission;
bool missionAdmissionRequired();
WorldAdmission readMissionAdmission();
// The ABI exports serve dn::ext::boundExtNet() (ext_net.h) until this: loader-lock safe, atomics only.
void shutdownExtensionTransport() noexcept;
bool readMissionParticipants(uint64_t& epoch, std::vector<std::string>& members);
void setExtensionMissionGateReady(bool ready) noexcept;
}
