#include "lobby_marker.h"
#include "mod_room_compat.h"

#include <algorithm>
#include <cstdio>
#include <set>

#include "extension_api.h"
#include "log.h"
#include "room_view.h"

namespace dn {
namespace {

template <typename T>
bool resolve(HMODULE eos, const char* name, T& out) {
    out = reinterpret_cast<T>(GetProcAddress(eos, name));
    if (!out) logf("EOS export %s not found; lobby plugin detection and direct auto-connect are disabled", name);
    return out != nullptr;
}

constexpr uint32_t kMaxMembersRead = 64;  // EOS lobbies hold at most 64 members

bool supportProfileReady() {
    if (!AllForcesActive() || !RoomIsolationAvailable()) return false;
    const auto module = GetModuleHandleW(L"EDF6VehicleCrew.dll");
    using Version = uint32_t (__cdecl*)();
    const auto version = reinterpret_cast<Version>(GetProcAddress(module, "EDF6AF_SupportProtocolVersion"));
    return version && version() == EDF6AF_SUPPORT_PROTOCOL_VERSION && GetProcAddress(module, "EDF6AF_MissionPlayerCreated");
}

// What Identity::commitment() looks like: 32 lowercase hex digits.
bool isCommitment(const std::string& s) {
    return s.size() == 32 &&
           std::all_of(s.begin(), s.end(), [](char c) { return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'); });
}

void onPublished(const EOS_Lobby_LobbyIdCallbackInfo* i) {
    bool ok = i->ResultCode == EOS_Success;
    logf("LOBBY published our plugin info: %s (result %d)", ok ? "ok" : "FAILED, other players treat us as vanilla",
         i->ResultCode);
}

}  // namespace

bool LobbyMarker::init(HMODULE eos) {
    bool ok = resolve(eos, "EOS_Lobby_UpdateLobbyModification", updateModification_);
    ok &= resolve(eos, "EOS_Lobby_UpdateLobby", update_);
    ok &= resolve(eos, "EOS_LobbyModification_AddMemberAttribute", addMemberAttribute_);
    ok &= resolve(eos, "EOS_LobbyModification_Release", releaseModification_);
    ok &= resolve(eos, "EOS_Lobby_CopyLobbyDetailsHandle", copyDetails_);
    ok &= resolve(eos, "EOS_LobbyDetails_CopyMemberAttributeByKey", copyMemberAttribute_);
    ok &= resolve(eos, "EOS_LobbyDetails_GetLobbyOwner", getOwner_);
    ok &= resolve(eos, "EOS_LobbyDetails_Release", releaseDetails_);
    ok &= resolve(eos, "EOS_Lobby_Attribute_Release", releaseAttribute_);
    getMemberAttributeCount_ = reinterpret_cast<PFN_EOS_LobbyDetails_GetMemberAttributeCount>(
        GetProcAddress(eos, "EOS_LobbyDetails_GetMemberAttributeCount"));
    getMemberCount_ = reinterpret_cast<PFN_EOS_LobbyDetails_GetMemberCount>(
        GetProcAddress(eos, "EOS_LobbyDetails_GetMemberCount"));
    copyMemberAttributeByIndex_ = reinterpret_cast<PFN_EOS_LobbyDetails_CopyMemberAttributeByIndex>(
        GetProcAddress(eos, "EOS_LobbyDetails_CopyMemberAttributeByIndex"));
    getMemberByIndex_ = reinterpret_cast<PFN_EOS_LobbyDetails_GetMemberByIndex>(
        GetProcAddress(eos, "EOS_LobbyDetails_GetMemberByIndex"));
    if (!getMemberCount_ || !getMemberByIndex_)
        logf("EOS export EOS_LobbyDetails_GetMemberCount/GetMemberByIndex not found; as a direct-link host we "
             "cannot check who connects, so nobody can connect to us directly");
    ok &= resolve(eos, "EOS_ProductUserId_ToString", idToString_);
    ready_ = ok;
    return ok;
}

void LobbyMarker::entered(EOS_HLobby lobby, const char* lobbyId, EOS_ProductUserId localUser, bool owner) {
    if (!lobby || !lobbyId || !localUser) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (lobby_ != lobby || lobbyId_ != lobbyId || localUser_ != localUser) {
        marked_.clear();roomFeed_.clear();identities_.clear();extensionIdentities_.clear();extensionRefused_.clear();extensionProblem_.clear();
        knownOwner_.clear();knownOwnerAddress_.clear();
    }
    lobby_ = lobby;
    lobbyId_ = lobbyId;
    localUser_ = localUser;
    owner_ = owner;
    dirty_ = true;
}

void LobbyMarker::left() {
    std::lock_guard<std::mutex> lock(mu_);
    lobbyId_.clear();
    marked_.clear();
    roomFeed_.clear();
    identities_.clear();
    extensionIdentities_.clear();
    extensionRefused_.clear();
    extensionProblem_.clear();
    knownOwner_.clear();
    knownOwnerAddress_.clear();
    owner_ = false;
    dirty_ = false;
}

void LobbyMarker::promoted() {
    std::lock_guard<std::mutex> lock(mu_);
    if (lobbyId_.empty() || owner_) return;
    owner_ = true;
    dirty_ = !address_.empty();  // now we advertise our address, if we host one
}

void LobbyMarker::memberJoined() {
    std::lock_guard<std::mutex> lock(mu_);
    if (!lobbyId_.empty()) dirty_ = true;
}

void LobbyMarker::memberGone(const std::string& member) {
    std::lock_guard<std::mutex> lock(mu_);
    marked_.erase(member);
    roomFeed_.erase(member);
    identities_.erase(member);
    extensionIdentities_.erase(member);
    extensionRefused_.erase(member);
    if (member == knownOwner_) {
        knownOwner_.clear();
        knownOwnerAddress_.clear();
    }
}

void LobbyMarker::setAddress(const std::string& address) {
    std::lock_guard<std::mutex> lock(mu_);
    if (address_ == address) return;
    address_ = address;
    dirty_ = !lobbyId_.empty();
}

void LobbyMarker::setIdentity(const std::string& commitment) {
    std::lock_guard<std::mutex> lock(mu_);
    if (identity_ == commitment) return;
    identity_ = commitment;
    dirty_ = !lobbyId_.empty();
}

void LobbyMarker::setRoomFeed(bool on) {
    std::lock_guard<std::mutex> lock(mu_);
    if (roomFeedOn_ == on) return;
    roomFeedOn_ = on;
    dirty_ = !lobbyId_.empty();
}

void LobbyMarker::tick() {
    if (!ready_) return;
    std::lock_guard<std::mutex> lock(mu_);
    if (!dirty_ || lobbyId_.empty()) return;
    dirty_ = false;
    EOS_Lobby_UpdateLobbyModificationOptions mo{1, localUser_, lobbyId_.c_str()};
    EOS_HLobbyModification mod = nullptr;
    EOS_EResult r = updateModification_(lobby_, &mo, &mod);
    if (r != EOS_Success || !mod) {
        logf("LOBBY cannot edit our lobby member (result %d); other players treat us as vanilla", r);
        return;
    }
    EOS_Lobby_AttributeData marker{};
    marker.ApiVersion = 1;
    marker.Key = kKey;
    marker.Value.AsInt64 = kVersion;
    marker.ValueType = 1;  // int64
    EOS_LobbyModification_AddMemberAttributeOptions ao{1, &marker, 0 /* public */};
    r = addMemberAttribute_(mod, &ao);
    EOS_Lobby_AttributeData seq{};
    seq.ApiVersion = 1;
    seq.Key = kSeqKey;
    seq.Value.AsInt64 = ++seq_;
    seq.ValueType = 1;  // int64
    EOS_LobbyModification_AddMemberAttributeOptions as{1, &seq, 0};
    if (r == EOS_Success) r = addMemberAttribute_(mod, &as);
    if (r == EOS_Success) {
        EOS_Lobby_AttributeData extension{};
        extension.ApiVersion = 1;
        extension.Key = "EDF6DN_EXT";
        extension.Value.AsUtf8 = supportProfileReady() ? kExtensionProfile : "disabled";
        extension.ValueType = 3;
        EOS_LobbyModification_AddMemberAttributeOptions option{1, &extension, 0};
        r = addMemberAttribute_(mod, &option);
    }
    // A host that runs All Forces says what its room requires: members without it are removed (eos_hooks).
    if (r == EOS_Success && owner_ && supportProfileReady()) {
        EOS_Lobby_AttributeData required{};
        required.ApiVersion = 1;
        required.Key = kExtensionRequiredKey;
        required.Value.AsUtf8 = kExtensionRequired;
        required.ValueType = 3;
        EOS_LobbyModification_AddMemberAttributeOptions option{1, &required, 0};
        r = addMemberAttribute_(mod, &option);
    }
    if (r == EOS_Success && roomFeedOn_) {
        EOS_Lobby_AttributeData feed{};
        feed.ApiVersion = 1;
        feed.Key = kRoomFeedKey;
        feed.Value.AsInt64 = kRoomFeedFormat;
        feed.ValueType = 1;  // int64
        EOS_LobbyModification_AddMemberAttributeOptions af{1, &feed, 0};
        r = addMemberAttribute_(mod, &af);
    }
    if (r == EOS_Success && !identity_.empty()) {
        EOS_Lobby_AttributeData id{};
        id.ApiVersion = 1;
        id.Key = kIdentityKey;
        id.Value.AsUtf8 = identity_.c_str();
        id.ValueType = 3;  // string
        EOS_LobbyModification_AddMemberAttributeOptions ai{1, &id, 0};
        r = addMemberAttribute_(mod, &ai);
    }
    // Only a host advertises an address; a player hosting nothing publishes none.
    if (r == EOS_Success && owner_ && !address_.empty()) {
        EOS_Lobby_AttributeData addr{};
        addr.ApiVersion = 1;
        addr.Key = kAddressKey;
        addr.Value.AsUtf8 = address_.c_str();
        addr.ValueType = 3;  // string
        EOS_LobbyModification_AddMemberAttributeOptions aa{1, &addr, 0};
        r = addMemberAttribute_(mod, &aa);
    }
    if (r == EOS_Success) {
        EOS_Lobby_UpdateLobbyOptions uo{1, mod};
        update_(lobby_, &uo, nullptr, onPublished);  // EOS copies the modification
        if (owner_ && !address_.empty()) logf("LOBBY advertising our direct-link address: %s", address_.c_str());
    } else {
        logf("LOBBY cannot set our plugin info (result %d); other players treat us as vanilla", r);
    }
    releaseModification_(mod);
}

bool LobbyMarker::inLobby() const {
    std::lock_guard<std::mutex> lock(mu_);
    return !lobbyId_.empty();
}

bool LobbyMarker::extensionProfiles(std::map<std::string, ExtensionProfile>& out) {
    out.clear();
    std::lock_guard<std::mutex> lock(mu_);
    if (!supportProfileReady()) return extensionResultLocked(false, "local AF dependency not ready");
    EOS_HLobbyDetails details = getMemberCount_ && getMemberByIndex_ ? copyDetailsLocked() : nullptr;
    if (!details) return extensionResultLocked(false, "no current EOS member roster");
    EOS_LobbyDetails_GetMemberCountOptions countOption{1};
    const uint32_t count = std::min(getMemberCount_(details, &countOption), kMaxMembersRead);
    const std::string ours = idString(localUser_);
    for (uint32_t i = 0; i < count; ++i) {
        EOS_LobbyDetails_GetMemberByIndexOptions memberOption{1, i};
        const auto member = getMemberByIndex_(details, &memberOption);
        const std::string id = idString(member);
        // Our own loaded module is authoritative, even when EOS loses our member attributes too.
        if (id.empty() || id == ours) continue;
        observeExtensionLocked(details, member);
        const auto identity = identities_.find(id);
        const auto profile = extensionIdentities_.find(id);
        if (identity != identities_.end() && profile != extensionIdentities_.end() && identity->second == profile->second)
            out[id] = ExtensionProfile::Compatible;
        else
            out[id] = extensionRefused_.count(id) ? ExtensionProfile::Incompatible : ExtensionProfile::Unknown;
    }
    releaseDetails_(details);
    return extensionResultLocked(true, "current-room profiles read");
}

bool LobbyMarker::extensionResultLocked(bool ready, const char* reason) {
    if (extensionProblem_ != reason) {
        extensionProblem_ = reason;
        logf("EXTENSION profile: %s",reason);
    }
    return ready;
}

void LobbyMarker::observeExtensionLocked(EOS_HLobbyDetails details, EOS_ProductUserId member) {
    const std::string id = idString(member);
    if (id.empty()) return;
    if (std::string identity; readAttribute(details, member, kIdentityKey, &identity)) {
        const auto prior = identities_.find(id);
        if (!isCommitment(identity)) {
            identities_.erase(id);extensionIdentities_.erase(id);return;
        }
        if (prior == identities_.end() || prior->second != identity) extensionIdentities_.erase(id);
        identities_[id] = identity;
    }
    std::string profile;
    if (!readAttribute(details, member, "EDF6DN_EXT", &profile)) return; // absence is not a revocation
    const auto known = identities_.find(id);
    if (profile == kExtensionProfile) {
        extensionRefused_.erase(id);
        if (known != identities_.end()) extensionIdentities_[id] = known->second;
    } else {
        extensionIdentities_.erase(id); // explicit disabled/foreign profile revokes immediately
        extensionRefused_.insert(id);
    }
}

bool LobbyMarker::isOwner() const {
    std::lock_guard<std::mutex> lock(mu_);
    return owner_;
}

std::string LobbyMarker::idString(EOS_ProductUserId id) const {
    if (!id || !idToString_) return {};
    char buf[EOS_PRODUCTUSERID_MAX_LENGTH + 1] = {};
    int32_t len = sizeof(buf);
    return idToString_(id, buf, &len) == EOS_Success ? std::string(buf) : std::string();
}

EOS_HLobbyDetails LobbyMarker::copyDetailsLocked() const {
    if (!ready_ || !lobby_ || lobbyId_.empty()) return nullptr;
    EOS_Lobby_CopyLobbyDetailsHandleOptions o{1, lobbyId_.c_str(), localUser_};
    EOS_HLobbyDetails details = nullptr;
    return copyDetails_(lobby_, &o, &details) == EOS_Success ? details : nullptr;
}

bool LobbyMarker::readAttribute(EOS_HLobbyDetails details, EOS_ProductUserId member, const char* key,
                                std::string* value) const {
    EOS_LobbyDetails_CopyMemberAttributeByKeyOptions ko{1, member, key};
    EOS_Lobby_Attribute* attr = nullptr;
    bool found = copyMemberAttribute_(details, &ko, &attr) == EOS_Success && attr && attr->Data;
    if (found && value && attr->Data->ValueType == 3 && attr->Data->Value.AsUtf8) *value = attr->Data->Value.AsUtf8;
    if (attr) releaseAttribute_(attr);
    return found;
}

bool LobbyMarker::hasMarker(EOS_ProductUserId remote) {
    if (!remote) return false;
    std::string id = idString(remote);
    std::lock_guard<std::mutex> lock(mu_);
    EOS_HLobbyDetails details = copyDetailsLocked();
    if (!details) return false;
    bool found = readAttribute(details, remote, kKey, nullptr);
    releaseDetails_(details);
    if (id.empty()) return found;
    if (found) marked_.insert(id);
    return marked_.count(id) != 0;
}

std::string LobbyMarker::describeOwner() const {
    std::lock_guard<std::mutex> lock(mu_);
    EOS_HLobbyDetails details = copyDetailsLocked();
    if (!details) return "no local copy of the lobby";
    EOS_LobbyDetails_GetLobbyOwnerOptions oo{1};
    EOS_ProductUserId id = getOwner_(details, &oo);
    bool marker = id && readAttribute(details, id, kKey, nullptr);
    EOS_LobbyDetails_GetMemberAttributeCountOptions ac{1, id};
    EOS_LobbyDetails_GetMemberCountOptions mc{1};
    long attrs = id && getMemberAttributeCount_ ? static_cast<long>(getMemberAttributeCount_(details, &ac)) : -1;
    long members = getMemberCount_ ? static_cast<long>(getMemberCount_(details, &mc)) : -1;
    std::string keys;
    for (long n = 0; id && copyMemberAttributeByIndex_ && n < attrs; ++n) {
        EOS_LobbyDetails_CopyMemberAttributeByIndexOptions io{1, id, static_cast<uint32_t>(n)};
        EOS_Lobby_Attribute* attr = nullptr;
        if (copyMemberAttributeByIndex_(details, &io, &attr) == EOS_Success && attr && attr->Data && attr->Data->Key)
            keys += std::string(keys.empty() ? "" : " ") + attr->Data->Key;
        if (attr) releaseAttribute_(attr);
    }
    releaseDetails_(details);
    char buf[160];
    snprintf(buf, sizeof(buf), "owner %s, plugin marker %s, owner attributes visible %ld [%s], members %ld",
             id ? "known" : "UNKNOWN", marker ? "yes" : "no", attrs, keys.c_str(), members);
    return buf;
}

std::map<std::string, std::string> LobbyMarker::memberIdentities() {
    std::lock_guard<std::mutex> lock(mu_);
    EOS_HLobbyDetails details = copyDetailsLocked();
    if (!details) return identities_;
    EOS_LobbyDetails_GetMemberCountOptions mc{1};
    uint32_t members = getMemberCount_ && getMemberByIndex_ ? getMemberCount_(details, &mc) : 0;
    for (uint32_t i = 0; i < members && i < kMaxMembersRead; ++i) {
        EOS_LobbyDetails_GetMemberByIndexOptions mo{1, i};
        EOS_ProductUserId member = getMemberByIndex_(details, &mo);
        // Observe capability with the identity during discovery, before world sealing; the initial complete
        // snapshot may be the only time EOS exposes these attributes to a joiner.
        observeExtensionLocked(details, member);
    }
    releaseDetails_(details);
    return identities_;
}

std::vector<std::string> LobbyMarker::roomFeedMembers() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> out;
    EOS_HLobbyDetails details = getMemberCount_ && getMemberByIndex_ ? copyDetailsLocked() : nullptr;
    if (!details) return out;
    const std::string ours = idString(localUser_);
    EOS_LobbyDetails_GetMemberCountOptions mc{1};
    const uint32_t count = getMemberCount_(details, &mc);
    for (uint32_t i = 0; i < count && i < kMaxMembersRead; ++i) {
        EOS_LobbyDetails_GetMemberByIndexOptions mo{1, i};
        EOS_ProductUserId member = getMemberByIndex_(details, &mo);
        const std::string id = idString(member);
        if (id.empty() || id == ours) continue;
        if (readAttribute(details, member, kRoomFeedKey, nullptr)) roomFeed_.insert(id);
        if (roomFeed_.count(id)) out.push_back(id);
    }
    releaseDetails_(details);
    return out;
}

bool LobbyMarker::readsRoomFeed(const std::string& member) const {
    std::lock_guard<std::mutex> lock(mu_);
    return roomFeed_.count(member) != 0;
}

std::vector<std::string> LobbyMarker::members(bool* known) {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> out;
    EOS_HLobbyDetails details = getMemberCount_ && getMemberByIndex_ ? copyDetailsLocked() : nullptr;
    if (known) *known = details != nullptr;
    if (!details) return out;
    EOS_LobbyDetails_GetMemberCountOptions mc{1};
    uint32_t count = getMemberCount_(details, &mc);
    for (uint32_t i = 0; i < count && i < kMaxMembersRead; ++i) {
        EOS_LobbyDetails_GetMemberByIndexOptions mo{1, i};
        std::string id = idString(getMemberByIndex_(details, &mo));
        if (!id.empty()) out.push_back(id);
    }
    releaseDetails_(details);
    return out;
}

std::string LobbyMarker::ownAddress() const {
    std::lock_guard<std::mutex> lock(mu_);
    return address_;
}

std::string LobbyMarker::ownIdentity() const {
    std::lock_guard<std::mutex> lock(mu_);
    return identity_;
}

std::string LobbyMarker::ownerAddress(EOS_ProductUserId* owner) {
    std::lock_guard<std::mutex> lock(mu_);
    EOS_HLobbyDetails details = copyDetailsLocked();
    if (!details) return {};
    EOS_LobbyDetails_GetLobbyOwnerOptions oo{1};
    EOS_ProductUserId id = getOwner_(details, &oo);
    std::string address;
    if (id) readAttribute(details, id, kAddressKey, &address);
    releaseDetails_(details);
    if (owner) *owner = id;
    std::string ownerId = idString(id);
    if (!address.empty() && !ownerId.empty()) {
        knownOwner_ = ownerId;
        knownOwnerAddress_ = address;
    } else if (address.empty() && !ownerId.empty() && ownerId == knownOwner_) {
        address = knownOwnerAddress_;  // our copy lost it; the owner still advertises it
    }
    return address;
}

std::string LobbyMarker::ownerId() {
    EOS_ProductUserId owner = nullptr;
    ownerAddress(&owner);
    return idString(owner);
}

}  // namespace dn
