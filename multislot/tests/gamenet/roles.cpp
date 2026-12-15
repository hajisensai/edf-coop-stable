// What each machine of a game-code test does once EDF.dll and EDF6Coop.dll are in (machine.cpp). Every EOS call
// goes through EDF.dll's import table, as the game makes it, so EDF6Coop's wrappers see it as they do in the game.
#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <functional>
#include <vector>

#include "game.h"
#include "missionsync.h"
#include "machine.h"
#include "net_shared.h"
#include "../../../src/eos_min.h"
#include "../../../src/extension_api.h"
#include "../../src/netplayer.h"
#include "../../src/hitauth.h"
#include "../../src/hitauthgame.h"

namespace gamenet {
namespace {

constexpr const char* kSplitSyncKey = "EDF6MS_SPLITSYNC";  // syncmarker.h
void* const kPlatform = reinterpret_cast<void*>(0x1000);     // what the fake's EOS_Platform_Create hands out
void* const kP2P = reinterpret_cast<void*>(0x2000);          // what the fake's EOS_Platform_GetP2PInterface hands out
void* const kLobbyInterface = reinterpret_cast<void*>(0x3000);

template <typename T>
T Import(const Machine& machine, const char* name) {
    return reinterpret_cast<T>(GameImport(machine, name));
}
template <typename T>
T FakeExport(const char* name) {
    return reinterpret_cast<T>(GetProcAddress(GetModuleHandleW(L"EOSSDK-Win64-Shipping.dll"), name));
}

// One frame of the game's EOS: EOS_Platform_Tick through EDF.dll's import, where EDF6Coop watches the room.
void Tick(const Machine& machine) { Import<void (*)(void*)>(machine, "EOS_Platform_Tick")(kPlatform); }

// Ticks every ~16 ms until `done` or `timeoutMs`.
bool TickUntil(const Machine& machine, unsigned timeoutMs, const std::function<bool()>& done) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;) {
        Tick(machine);
        if (done()) return true;
        if (GetTickCount64() > deadline) return false;
        Sleep(16);
    }
}

const void* Self(const Machine& machine) { return FakeExport<const void* (*)(const char*)>("FakeNet_User")(machine.user.c_str()); }

struct LobbyCallbackInfo {
    std::int32_t ResultCode;
    void* ClientData;
    const char* LobbyId;
};
struct Entered {
    bool done = false;
    std::int32_t result = -1;
    std::string lobby;
};

// The game asks EOS for nothing P2P before it is in a room: EDF.dll's EOS_Platform_GetP2PInterface for its network
// (12C8154, p2p::Manager::Initialize) and its P2P receive loop come with the room it builds once its CreateLobby or
// JoinLobby completed. So does this machine: PollP2P does nothing before (GameEnteredRoom).
const Machine* runningMachine = nullptr;
bool gameNetwork = false;
// A JoinLobby of the game waits for its completion: Epic tells a game nothing of that lobby meanwhile (OnMemberStatus
// reports what it hears then, "status-before-join", and every scenario checks there is none).
bool joinPending = false;

void GameEnteredRoom() {
    if (gameNetwork || !runningMachine) return;
    gameNetwork = true;
    Import<void* (*)(void*)>(*runningMachine, "EOS_Platform_GetP2PInterface")(kPlatform);
}

void OnEntered(const LobbyCallbackInfo* info) {
    auto* entered = static_cast<Entered*>(info->ClientData);
    joinPending = false;
    entered->done = true;
    entered->result = info->ResultCode;
    entered->lobby = info->LobbyId ? info->LobbyId : "";
    if (info->ResultCode == 0) GameEnteredRoom();
}

// The leading fields of EOS_Lobby_CreateLobbyOptions / JoinLobbyOptions; the rest stays zero.
struct CreateOptions {
    std::int32_t ApiVersion = 8;
    const void* LocalUserId = nullptr;
    std::uint32_t MaxLobbyMembers = 0;
    std::uint8_t rest[256]{};
};
struct JoinOptions {
    std::int32_t ApiVersion = 5;
    void* LobbyDetailsHandle = nullptr;
    const void* LocalUserId = nullptr;
    std::uint8_t rest[256]{};
};
using LobbyCall = void (*)(void*, const void*, void*, void (*)(const LobbyCallbackInfo*));

// The game's EOS_Lobby_JoinLobby, through EDF.dll's import.
void GameJoinLobby(const Machine& machine, const JoinOptions& options, void* clientData,
                   void (*callback)(const LobbyCallbackInfo*)) {
    joinPending = true;
    Import<LobbyCall>(machine, "EOS_Lobby_JoinLobby")(kLobbyInterface, &options, clientData, callback);
}

// The room's members as EOS lists them, and whether each publishes the split start message marker.
struct Seen {
    std::vector<std::string> members;
    std::vector<bool> marked;
};
Seen LookAtRoom(const Machine& machine, const std::string& lobby) {
    Seen seen;
    struct CopyOptions {
        std::int32_t ApiVersion;
        const char* LobbyId;
        const void* LocalUserId;
    } copy{1, lobby.c_str(), Self(machine)};
    void* details = nullptr;
    if (FakeExport<std::int32_t (*)(void*, const void*, void**)>("EOS_Lobby_CopyLobbyDetailsHandle")(kLobbyInterface, &copy,
                                                                                                    &details))
        return seen;
    const std::uint32_t count = FakeExport<std::uint32_t (*)(void*, const void*)>("EOS_LobbyDetails_GetMemberCount")(details, nullptr);
    for (std::uint32_t i = 0; i < count; ++i) {
        struct ByIndex {
            std::int32_t ApiVersion;
            std::uint32_t MemberIndex;
        } byIndex{1, i};
        const void* member = FakeExport<const void* (*)(void*, const void*)>("EOS_LobbyDetails_GetMemberByIndex")(details, &byIndex);
        char text[64]{};
        std::int32_t length = sizeof(text);
        FakeExport<std::int32_t (*)(const void*, char*, std::int32_t*)>("EOS_ProductUserId_ToString")(member, text, &length);
        struct ByKey {
            std::int32_t ApiVersion;
            const void* TargetUserId;
            const char* AttrKey;
        } byKey{1, member, kSplitSyncKey};
        // As the plugin reads it (syncmarker.cpp): an int64 of kSplitSyncFormat (1) or more.
        struct AttributeData {
            std::int32_t ApiVersion;
            const char* Key;
            std::int64_t AsInt64;
            std::int32_t ValueType;
        };
        struct Attribute {
            std::int32_t ApiVersion;
            const AttributeData* Data;
            std::int32_t Visibility;
        };
        Attribute* attribute = nullptr;
        const bool marked = FakeExport<std::int32_t (*)(void*, const void*, Attribute**)>(
                                "EOS_LobbyDetails_CopyMemberAttributeByKey")(details, &byKey, &attribute) == 0 &&
                            attribute && attribute->Data && attribute->Data->ValueType == 1 && attribute->Data->AsInt64 >= 1;
        if (attribute) FakeExport<void (*)(void*)>("EOS_Lobby_Attribute_Release")(attribute);
        seen.members.push_back(text);
        seen.marked.push_back(marked);
    }
    FakeExport<void (*)(void*)>("EOS_LobbyDetails_Release")(details);
    return seen;
}

bool AllMarked(const Seen& seen, std::size_t members) {
    if (seen.members.size() != members) return false;
    for (bool marked : seen.marked)
        if (!marked) return false;
    return true;
}

int expectedMembers() {
    char text[16]{};
    // EDF6NET_EPIC_MEMBERS: how many Epic's lobby lists when it holds fewer than the room (joinfull).
    if (GetEnvironmentVariableA("EDF6NET_EPIC_MEMBERS", text, sizeof(text))) return std::atoi(text);
    GetEnvironmentVariableA("EDF6NET_MEMBERS", text, sizeof(text));
    return text[0] ? std::atoi(text) : 2;
}

struct Room {
    std::string lobby;
    std::vector<std::string> members;  // in lobby order, as the game adds them
};

// Creates (host) or joins (guest) the room the way the game does, then waits until every member is in and
// publishes the split start message marker (EDF6Coop does that on its own, from the game's EOS ticks).
void ListenToMembers(const Machine& machine);

bool EnterRoom(Machine& machine, bool host, Room& room) {
    // The game's lobby manager hears every member status (its view of the room, and the room's host's slots, follow them).
    ListenToMembers(machine);
    Entered entered;
    if (host) {
        CreateOptions options;
        options.LocalUserId = Self(machine);
        options.MaxLobbyMembers = gamenet::kMaxMachines;
        Import<LobbyCall>(machine, "EOS_Lobby_CreateLobby")(kLobbyInterface, &options, &entered, &OnEntered);
    } else {
        // Guests come in one after another, in seat order (EDF6NET_SEAT): seat n joins once n are in.
        char seatText[8]{};
        GetEnvironmentVariableA("EDF6NET_SEAT", seatText, sizeof(seatText));
        const std::uint32_t seat = static_cast<std::uint32_t>(std::atoi(seatText));
        void* details = nullptr;
        const auto roomDetails = FakeExport<void* (*)()>("FakeNet_RoomDetails");
        const auto roomCount = FakeExport<std::uint32_t (*)()>("FakeNet_RoomCount");
        if (!TickUntil(machine, 10000, [&] {
                if (roomCount() < seat) return false;
                return (details = roomDetails()) != nullptr;
            })) {
            Result("room", "no room to join");
            return false;
        }
        JoinOptions options;
        options.LobbyDetailsHandle = details;
        options.LocalUserId = Self(machine);
        GameJoinLobby(machine, options, &entered, &OnEntered);
        if (TickUntil(machine, 5000, [&] { return entered.done; })) FakeExport<void (*)(void*)>("EOS_LobbyDetails_Release")(details);
    }
    if (!TickUntil(machine, 5000, [&] { return entered.done; }) || entered.result != 0) {
        Result("room", "%s failed (%d)", host ? "create" : "join", entered.result);
        return false;
    }
    room.lobby = entered.lobby;
    Result("lobby", "%s", room.lobby.c_str());
    const std::size_t members = static_cast<std::size_t>(expectedMembers());
    // EDF6NET_RUSH=1: go on as soon as everyone is in, before their markers can have reached the others (a mission
    // started right after someone joined).
    char rush[4]{};
    GetEnvironmentVariableA("EDF6NET_RUSH", rush, sizeof(rush));
    const bool everyone = TickUntil(machine, 20000, [&] {
        const Seen seen = LookAtRoom(machine, room.lobby);
        return rush[0] == '1' ? seen.members.size() == members : AllMarked(seen, members);
    });
    const Seen seen = LookAtRoom(machine, room.lobby);
    for (std::size_t i = 0; i < seen.members.size(); ++i)
        Result("member", "%s %s", seen.members[i].c_str(), seen.marked[i] ? "marked" : "unmarked");
    room.members = seen.members;
    return everyone;
}

// Starts the game's packet controller for the room and waits until the game's P2P handshake connected every
// other member. `listen` runs between the two and subscribes what the machine receives: a member done with its own
// handshakes sends at once, while this machine may still be waiting for someone else's, and the game's controller
// delivers what arrives on every tick of that wait - to whoever listens then, and nowhere else (it acknowledges the
// record all the same, so its sender never sends it again). In the game the subscribers (the event controller among
// them) exist before the network does.
bool Connect(Machine& machine, const Room& room, Transport& transport, const std::function<bool()>& listen = {}) {
    if (!transport.Start(machine, room.lobby, room.members)) {
        Result("link", "the game's network objects could not be built");
        return false;
    }
    if (listen && !listen()) return false;
    const bool connected = TickUntil(machine, 15000, [&] {
        transport.Tick();
        for (const auto& member : room.members)
            if (member != machine.user && !transport.Connected(member)) return false;
        return true;
    });
    for (const auto& member : room.members)
        Result("network-index", "%s %d%s", member.c_str(), transport.NetworkIndex(member),
               member == machine.user ? " (self)" : transport.Connected(member) ? " connected" : " NOT connected");
    return connected;
}

constexpr std::uint32_t kProbeType = 0x2700;  // a record type nothing in the game subscribes to

// Each machine sends every other one a reliable record through the game's controller and waits for theirs.
// Side packets as EDF6Coop sends them beside a split start message (packetfit.cpp: kSideMagic, index, size, hash,
// the record), through EDF.dll's EOS import, to everyone else: a game without EDF6Coop must take no harm from them.
void SendSidePackets(const Machine& machine, const Room& room, int count) {
    const auto send = Import<std::int32_t (*)(void*, const EOS_P2P_SendPacketOptions*)>(machine, "EOS_P2P_SendPacket");
    EOS_P2P_SocketId socket{1, {}};
    strncpy_s(socket.SocketName, room.lobby.c_str(), _TRUNCATE);  // the game's socket is named after the lobby
    for (const auto& member : room.members) {
        if (member == machine.user) continue;
        for (int i = 0; i < count; ++i) {
            std::vector<std::uint8_t> packet = {'M', 'S', 'l', 'o', 't', 'S', 'i', 'd', 1, 141, 0};
            for (int b = 0; b < 8 + 141; ++b) packet.push_back(static_cast<std::uint8_t>(b * 37 + i));
            EOS_P2P_SendPacketOptions options{};
            options.ApiVersion = 3;
            options.LocalUserId = static_cast<EOS_ProductUserId>(const_cast<void*>(Self(machine)));
            options.RemoteUserId =
                static_cast<EOS_ProductUserId>(const_cast<void*>(FakeExport<const void* (*)(const char*)>("FakeNet_User")(member.c_str())));
            options.SocketId = &socket;
            options.Channel = 0x4D;  // packetfit.h: kSideChannel
            options.DataLengthBytes = static_cast<std::uint32_t>(packet.size());
            options.Data = packet.data();
            options.Reliability = EOS_PR_ReliableOrdered;
            options.bAllowDelayedDelivery = 1;
            Result("side-packet", "to %s: result %d", member.c_str(), send(kP2P, &options));
        }
    }
}

int Link(Machine& machine, bool host, int sidePackets = 0) {
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    Transport transport;
    std::vector<std::string> received;
    const auto listen = [&] {
        transport.Subscribe(kProbeType, [&](int from, const std::uint8_t* data, std::size_t size) {
            received.emplace_back(reinterpret_cast<const char*>(data), size);
            Result("received", "from %d: %.*s", from, static_cast<int>(size), reinterpret_cast<const char*>(data));
        });
        return true;
    };
    if (!Connect(machine, room, transport, listen)) return 1;
    if (host && sidePackets) SendSidePackets(machine, room, sidePackets);
    const std::string probe = "PROBE-PLAINTEXT-FROM-" + machine.user;
    for (const auto& member : room.members)
        if (member != machine.user && !transport.SendReliable(member, kProbeType, probe.data(), probe.size()))
            Result("send", "SendReliable to %s refused", member.c_str());
    const std::size_t others = room.members.size() - 1;
    const bool all = TickUntil(machine, 10000, [&] {
        transport.Tick();
        return received.size() >= others;
    });
    // Keep ticking a little: acknowledgements and resends of the others still need this machine.
    TickUntil(machine, 1500, [&] {
        transport.Tick();
        return false;
    });
    return all ? 0 : 1;
}

constexpr std::int32_t kSyncId = 0x5EED;  // the id the mission script passes (any; every machine the same)
constexpr std::int32_t kHostMission = 7, kHostDifficulty = 3;

// FNV-1a of a record, for comparing machines.
std::uint64_t Fnv(const std::vector<std::uint8_t>& bytes) {
    std::uint64_t hash = 14695981039346656037ull;
    for (std::uint8_t b : bytes) hash = (hash ^ b) * 1099511628211ull;
    return hash;
}

// Keeps the room's network going until every machine is done, as players stay in the room.
void StayUntilEveryoneIsDone(Machine& machine, Transport& transport, const MissionSync& sync, std::size_t members) {
    const auto finish = FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish");
    finish(1);
    const auto frame = [&] {
        transport.Tick();
        sync.EndFrame();
    };
    TickUntil(machine, 15000, [&] {
        frame();
        return finish(0) >= members;
    });
    TickUntil(machine, 300, [&] {
        frame();
        return false;
    });
}

// EDF6NET_CHATTER=<bytes>: every frame, every machine also sends an event message of that size to everyone.
std::size_t ChatterBytes() {
    char text[16]{};
    GetEnvironmentVariableA("EDF6NET_CHATTER", text, sizeof(text));
    return static_cast<std::size_t>(std::atoi(text));
}

// The mission start sync: every machine runs MissionSync_Begin and then MissionSync_Update until it answers 0,
// and reports what its game holds afterwards.
int MissionIn(Machine& machine, bool host, const Room& room, Transport* existing = nullptr);

int Mission(Machine& machine, bool host) {
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    // EDF6NET_SETTLE=<ms>: stay in the room that long first (the lobby beat lets features come on, netfeature.h).
    char settle[16]{};
    if (GetEnvironmentVariableA("EDF6NET_SETTLE", settle, sizeof(settle)))
        TickUntil(machine, static_cast<unsigned>(std::atoi(settle)), [] { return false; });
    return MissionIn(machine, host, room);
}

// The start sync among `room.members` (in the order the game adds them), once everyone is in.
// `existing`: the game's network of the room, its members added as they came (SlotRoom); otherwise it is built here
// with room.members.
int MissionIn(Machine& machine, bool host, const Room& room, Transport* existing) {
    int place = 0;
    while (room.members[static_cast<std::size_t>(place)] != machine.user) ++place;
    Loadout loadout{place % 4, 500 + place, 1000 + 37 * place, 100 + 37 * place};
    // EDF6NET_FIRST_WEAPON / EDF6NET_WEAPON_ROWS: this machine's weapons and its WEAPONTABLE (a mod's, say).
    char setting[16]{};
    if (GetEnvironmentVariableA("EDF6NET_FIRST_WEAPON", setting, sizeof(setting))) loadout.firstWeapon = std::atoi(setting);
    if (GetEnvironmentVariableA("EDF6NET_WEAPON_ROWS", setting, sizeof(setting)))
        loadout.weaponRows = static_cast<std::uint32_t>(std::atoi(setting));
    Transport own;
    Transport& transport = existing ? *existing : own;
    MissionSync sync;
    // The event controller listens before the handshake ends (Connect): a member done with its own handshakes may
    // be in the sync already.
    const auto listen = [&] {
        if (sync.Build(transport, room.members, loadout, host ? kHostMission : 0, host ? kHostDifficulty : 0)) return true;
        Result("mission", "the sync could not be set up");
        return false;
    };
    if (existing) {
        // Connected already: everyone listens before anyone begins.
        if (!listen()) return 1;
        const auto ready = FakeExport<std::uint32_t (*)(int)>("FakeNet_Ready");
        ready(1);
        TickUntil(machine, 15000, [&] {
            transport.Tick();
            return ready(0) >= room.members.size();
        });
    } else if (!Connect(machine, room, transport, listen)) {
        return 1;
    }
    Result("early-messages", "%zu", sync.Received());  // sync messages that came during the handshake
    Result("loadout", "%d class=%d marker=%d armor=%d", place, loadout.soldierClass, loadout.marker, loadout.armor);
    const std::size_t chatter = ChatterBytes();
    // A frame of the game: other messages, the network, the mission script, then the event builders go out.
    sync.Begin(kSyncId);
    sync.EndFrame();
    std::int32_t answer = 1;
    const ULONGLONG start = GetTickCount64();
    const bool done = TickUntil(machine, 30000, [&] {
        if (chatter) sync.Chatter(chatter);
        transport.Tick();
        answer = sync.Update(kSyncId);
        sync.EndFrame();
        return answer == 0;
    });
    Result("sync", "%s after %llu ms (MissionSync_Update answered %d)", done ? "done" : "NOT done",
           GetTickCount64() - start, answer);
    if (!done) sync.Dump();
    const std::int32_t players = sync.Players();
    Result("players", "%d", players);
    Result("mission", "%d %d", sync.Mission(), sync.Difficulty());
    for (int slot = 0; slot < static_cast<int>(room.members.size()); ++slot) {
        const auto record = sync.Record(slot);
        if (record.size() < 0x24) {
            Result("record", "%d unavailable", slot);
            continue;
        }
        std::int32_t soldierClass = 0, marker = 0, armor = 0;
        std::memcpy(&soldierClass, record.data(), 4);
        std::memcpy(&marker, record.data() + 4, 4);
        std::memcpy(&armor, record.data() + 0x20, 4);
        std::int32_t weapons[6]{};
        std::memcpy(weapons, record.data() + 8, sizeof(weapons));  // the six ids (weaponguard.h: kLoadoutWeapons)
        Result("record", "%d class=%d marker=%d armor=%d weapons=%d,%d,%d,%d,%d,%d fnv=%016llx", slot, soldierClass, marker,
               armor, weapons[0], weapons[1], weapons[2], weapons[3], weapons[4], weapons[5], Fnv(record));
    }
    StayUntilEveryoneIsDone(machine, transport, sync, room.members.size());
    return done ? 0 : 1;
}


// Netcode rewrite W1: what the game's controller sends in a room, as the traffic classes see it. Every machine sends
// every other one a state-like record (kStateType, unreliable, every 4th frame, a size no other datagram has) and
// now and then a reliable one, for EDF6NET_SECONDS (default 4) s, with [Netcode] StatsSeconds=1 in its INI.
constexpr std::uint32_t kStateType = 0x2800;
constexpr std::size_t kStateBytes = 77;  // a datagram of only this record: 8 + 4 + 77 = 89 bytes

int Seconds(int fallback) {
    char text[16]{};
    GetEnvironmentVariableA("EDF6NET_SECONDS", text, sizeof(text));
    return text[0] ? std::atoi(text) : fallback;
}

int NetStats(Machine& machine, bool host) {
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    Transport transport;
    struct Count {
        std::size_t states = 0, events = 0;
        ULONGLONG last = 0, gap = 0;
    };
    std::map<int, Count> got;          // by sender's network index
    std::map<std::string, Count> sent;  // by member
    const auto listen = [&] {
        transport.Subscribe(kStateType, [&](int from, const std::uint8_t*, std::size_t) {
            Count& c = got[from];
            const ULONGLONG now = GetTickCount64();
            if (c.last) c.gap = (std::max)(c.gap, now - c.last);
            c.last = now;
            ++c.states;
        });
        transport.Subscribe(kProbeType, [&](int from, const std::uint8_t*, std::size_t) { ++got[from].events; });
        return true;
    };
    if (!Connect(machine, room, transport, listen)) return 1;
    const std::vector<std::uint8_t> state(kStateBytes, 0x5A);
    const std::string probe = "EVENT-" + machine.user;
    int frame = 0;
    TickUntil(machine, static_cast<unsigned>(Seconds(4)) * 1000, [&] {
        for (const auto& member : room.members) {
            if (member == machine.user) continue;
            if (frame % 4 == 0 && transport.SendUnreliable(member, kStateType, state.data(), state.size()))
                ++sent[member].states;
            if (frame % 30 == 15 && transport.SendReliable(member, kProbeType, probe.data(), probe.size()))
                ++sent[member].events;
        }
        ++frame;
        transport.Tick();
        return false;
    });
    // The others still send: keep receiving (and acknowledging) until everyone is done.
    const auto finish = FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish");
    finish(1);
    TickUntil(machine, 15000, [&] {
        transport.Tick();
        return finish(0) >= room.members.size();
    });
    TickUntil(machine, 1500, [&] {
        transport.Tick();
        return false;
    });
    for (const auto& [member, c] : sent) Result("sent-to", "%s states=%zu events=%zu", member.c_str(), c.states, c.events);
    for (const auto& member : room.members) {
        if (member == machine.user) continue;
        const Count& c = got[transport.NetworkIndex(member)];
        Result("got-from", "%s states=%zu events=%zu gap=%llu", member.c_str(), c.states, c.events, c.gap);
    }
    return 0;
}

// Netcode rewrite W1: a message of 1024 loadout records' size (146432 bytes) from the host to every guest, in
// fragments ([Test] BulkEcho=1 logs what arrives).
int Bulk(Machine& machine, bool host) {
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    Transport transport;
    if (!Connect(machine, room, transport)) return 1;
    if (host) {
        std::vector<std::uint8_t> message(1024 * 143);
        for (std::size_t i = 0; i < message.size(); ++i) message[i] = static_cast<std::uint8_t>(i * 31 + (i >> 9));
        Result("bulk-fnv", "%016llx", Fnv(message));
        using SendBulk = bool (*)(const char*, std::uint16_t, const void*, std::size_t);
        const auto send = reinterpret_cast<SendBulk>(GetProcAddress(machine.plugin, "EDF6Coop_SendBulk"));
        std::size_t done = 0;
        // Until the room shows that everyone reads fragments (the lobby beat, once a second).
        TickUntil(machine, 8000, [&] {
            transport.Tick();
            done = 0;
            for (const auto& member : room.members)
                if (member != machine.user && send && send(member.c_str(), 7, message.data(), message.size())) ++done;
            return done == room.members.size() - 1;
        });
        Result("bulk", "%s to %zu", done == room.members.size() - 1 ? "sent" : "NOT sent", done);
    }
    const auto finish = FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish");
    TickUntil(machine, 4000, [&] {
        transport.Tick();
        return false;
    });
    finish(1);
    TickUntil(machine, 10000, [&] {
        transport.Tick();
        return finish(0) >= room.members.size();
    });
    return 0;
}

// Netcode rewrite W1: the version gate. Every machine stays in the room for EDF6NET_SECONDS (default 5) s, ticking,
// and says how many the room has at the end.
int VersionGate(Machine& machine, bool host) {
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    TickUntil(machine, static_cast<unsigned>(Seconds(5)) * 1000, [] { return false; });
    Result("room-count", "%u", FakeExport<std::uint32_t (*)()>("FakeNet_RoomCount")());
    return 0;
}

// W2 player sync (netplayer.h): a player record as EDF6Coop extends it - the game's own fields written with the
// game's writers (mask, a float, the position as the game sends it), then the block as a bin element written by
// EDF6Coop's writer, then the same block written by the game's own bin writer (EDF+12B5200) - goes through the
// game's controller to the other machine, which reads it twice: with the game's readers and EDF6Coop's bin reader,
// and with the game's readers and the game's bin reader (EDF+12B49D0). Both must give back every block exactly.
constexpr std::uint32_t kPlayerType = 0x2701;  // a record type nothing in the game subscribes to
constexpr int kPlayerRecords = 8;
constexpr std::uintptr_t kSerializeWriter = 0x79A460, kSerializeReader = 0x79A430;
constexpr std::uintptr_t kWriteInt16 = 0x12B54E0, kWriteFloat = 0x12B5350, kWriteVec3 = 0x761B20, kWriteBin = 0x12B5200;
constexpr std::uintptr_t kReadInt16 = 0x12B4B80, kReadFloat = 0x12B4AD0, kReadVec3 = 0x760C50, kReadBin = 0x12B49D0;
struct alignas(16) GameSerialize {
    std::uint8_t bytes[0x600];
};

multislot::PlayerSample SampleFor(int seat, int i) {
    multislot::PlayerSample s;
    s.seq = static_cast<std::uint16_t>(100 + i);
    s.senderMs = 0xFFFFFFF0u + static_cast<std::uint32_t>(33 * i);  // across the wrap
    s.position = {700.3f + seat * 11.0f + i * 0.217f, 12.7f + i, -950.55f};
    s.velocity = {6.25f, -9.8f + i, 0.125f * seat};
    return s;
}
bool SameSample(const multislot::PlayerSample& a, const multislot::PlayerSample& b) {
    return a.seq == b.seq && a.senderMs == b.senderMs && !std::memcmp(&a.position, &b.position, sizeof(a.position)) &&
           !std::memcmp(&a.velocity, &b.velocity, sizeof(a.velocity));
}

int PlayerSync(Machine& machine, bool host) {
    using namespace multislot;
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    Transport transport;
    const int seat = host ? 0 : 1;
    int good = 0, bad = 0;
    const auto onRecord = [&](int from, const std::uint8_t* data, std::size_t size) {
        const Game& game = transport.game();
        const int i = static_cast<int>(data[0]);
        const PlayerSample expected = SampleFor(1 - seat, i);
        bool ok = size > 1;
        float halfError = 0.0f;
        for (int pass = 0; ok && pass < 2; ++pass) {
            GameSerialize reader{};
            game.Fn<void* (*)(void*, const void*, std::size_t)>(kSerializeReader)(reader.bytes, data + 1, size - 1);
            const std::uint16_t mask = game.Fn<std::uint16_t (*)(void*)>(kReadInt16)(reader.bytes);
            const float heading = game.Fn<float (*)(void*)>(kReadFloat)(reader.bytes);
            alignas(16) float position[4]{};
            game.Fn<bool (*)(void*, float*)>(kReadVec3)(reader.bytes, position);
            ok = ok && mask == (0x58 | kPlayerBlockBit) && std::fabs(heading - 1.5f) < 0.01f;
            halfError = (std::max)(halfError, std::fabs(position[0] - expected.position.x));
            for (int copy = 0; copy < 2; ++copy) {
                std::uint8_t block[64]{};
                std::size_t got = 0;
                if (pass == 0) {
                    ok = ok && ReadBinElement(reader.bytes, block, sizeof(block), got);
                } else {
                    std::size_t capacity = sizeof(block);
                    ok = ok && game.Fn<bool (*)(void*, void*, std::size_t*)>(kReadBin)(reader.bytes, block, &capacity);
                    got = capacity;
                }
                PlayerSample sample;
                ok = ok && got == kPlayerBlockBytes && DecodePlayerBlock(block, got, sample) && SameSample(sample, expected);
            }
        }
        if (ok)
            ++good;
        else
            ++bad;
        Result("player-record", "from %d #%d %s; the game's half-float position is off by %.3f m", from, i,
               ok ? "ok" : "MISMATCH", halfError);
    };
    const auto listen = [&] {
        transport.Subscribe(kPlayerType, onRecord);
        return true;
    };
    if (!Connect(machine, room, transport, listen)) return 1;
    const Game& game = transport.game();
    for (int i = 0; i < kPlayerRecords; ++i) {
        GameSerialize writer{};
        game.Fn<void* (*)(void*)>(kSerializeWriter)(writer.bytes);
        const PlayerSample sample = SampleFor(seat, i);
        game.Fn<bool (*)(void*, std::int16_t)>(kWriteInt16)(writer.bytes, static_cast<std::int16_t>(0x58 | kPlayerBlockBit));
        game.Fn<bool (*)(void*, float)>(kWriteFloat)(writer.bytes, 1.5f);
        alignas(16) const float position[4] = {sample.position.x, sample.position.y, sample.position.z, 1.0f};
        game.Fn<bool (*)(void*, const float*)>(kWriteVec3)(writer.bytes, position);
        std::uint8_t block[kPlayerBlockBytes];
        EncodePlayerBlock(sample, block, sizeof(block));
        const bool ours = WriteBinElement(writer.bytes, block, sizeof(block));
        game.Fn<bool (*)(void*, const void*, std::size_t)>(kWriteBin)(writer.bytes, block, sizeof(block));
        std::uint64_t length = 0;
        std::memcpy(&length, writer.bytes + kSerializeEnd, sizeof(length));
        std::vector<std::uint8_t> record(1 + length);
        record[0] = static_cast<std::uint8_t>(i);
        std::memcpy(record.data() + 1, writer.bytes + kSerializeData, length);
        for (const auto& member : room.members)
            if (member != machine.user && (!ours || !transport.SendReliable(member, kPlayerType, record.data(), record.size())))
                Result("send", "player record %d to %s refused", i, member.c_str());
        if (i == 0) Result("player-record-bytes", "%llu", static_cast<unsigned long long>(length));
    }
    const bool all = TickUntil(machine, 10000, [&] {
        transport.Tick();
        return good + bad >= kPlayerRecords;
    });
    TickUntil(machine, 1500, [&] {
        transport.Tick();
        return false;
    });
    Result("player-records", "%d ok %d bad", good, bad);
    return all && bad == 0 ? 0 : 1;
}

// I1: rooms above Epic's lobby (EDF6NET_LOBBY_CAP=2 plays Epic's 64 small). The host and the first guest are in
// Epic's lobby; the last guest finds it full and comes in over the direct link to the host, which lets it in by its
// own member list.
// The game's P2P receive, as its network polls it every frame: EDF6Coop learns the local EOS user from it (a direct
// link host welcomes nobody before), and it drains what arrives.
void PollP2P(const Machine& machine) {
    if (!gameNetwork) return;  // no room yet: the game has no P2P interface (GameEnteredRoom)
    EOS_P2P_ReceivePacketOptions options{2, static_cast<EOS_ProductUserId>(const_cast<void*>(Self(machine))), 4096, nullptr};
    std::vector<std::uint8_t> data(4096);
    EOS_ProductUserId peer = nullptr;
    EOS_P2P_SocketId socket{};
    std::uint8_t channel = 0;
    std::uint32_t size = 0;
    const auto receive = Import<EOS_EResult (*)(void*, const EOS_P2P_ReceivePacketOptions*, EOS_ProductUserId*, EOS_P2P_SocketId*,
                                                std::uint8_t*, void*, std::uint32_t*)>(machine, "EOS_P2P_ReceivePacket");
    while (receive(kP2P, &options, &peer, &socket, &channel, data.data(), &size) == EOS_Success) {
    }
}

// The game's lobby manager listens to member statuses (012B3380 registers one handler): what EDF6Coop tells the game
// about members beyond Epic's lobby goes there, and the room the game has follows it. Each one is reported
// ("member-status <id> <status>", EOS_ELobbyMemberStatus: 0 joined, 1 left).
struct MemberStatusInfo {  // EOS_Lobby_LobbyMemberStatusReceivedCallbackInfo
    void* ClientData;
    const char* LobbyId;
    const void* TargetUserId;
    std::int32_t CurrentStatus;
};
// The statuses the game was told, in that order (the member sync of SlotRoom plays them as the game does).
std::vector<std::pair<std::string, std::int32_t>> toldStatuses;
void OnMemberStatus(const MemberStatusInfo* info) {
    char text[64]{};
    std::int32_t length = sizeof(text);
    if (info && info->TargetUserId)
        FakeExport<std::int32_t (*)(const void*, char*, std::int32_t*)>("EOS_ProductUserId_ToString")(info->TargetUserId, text, &length);
    Result("member-status", "%s %d", text, info ? info->CurrentStatus : -1);
    if (joinPending) Result("status-before-join", "%s %d", text, info ? info->CurrentStatus : -1);
    if (info) toldStatuses.emplace_back(text, info->CurrentStatus);
}
void ListenToMembers(const Machine& machine) {
    // Once per machine, as the game's lobby manager registers its one handler (012B3380) at start: each registration
    // would hear every status again.
    static bool listening = false;
    if (listening) return;
    listening = true;
    struct Options {
        std::int32_t ApiVersion;
    } options{1};
    Import<std::uint64_t (*)(void*, const void*, void*, void (*)(const MemberStatusInfo*))>(
        machine, "EOS_Lobby_AddNotifyLobbyMemberStatusReceived")(kLobbyInterface, &options, nullptr, &OnMemberStatus);
}

// The room's members as the game reads them when it is told one joined (12BD460: EOS_Lobby_CopyLobbyDetailsHandle,
// then EOS_LobbyDetails_GetMemberCount / GetMemberByIndex, through EDF.dll's imports - where EDF6Coop's wrappers
// are), in that order: each gets an eos::User (Users::Add) flagged as in the room (User+0x10 bit 2), and those are
// what the room member list (7468C0: the room screen, the voice chat HUD) and the start sync have.
std::vector<std::string> GameRoomMembers(const Machine& machine, const std::string& lobby) {
    struct CopyOptions {
        std::int32_t ApiVersion;
        const char* LobbyId;
        const void* LocalUserId;
    } copy{1, lobby.c_str(), Self(machine)};
    void* details = nullptr;
    std::vector<std::string> members;
    const std::int32_t copied = Import<std::int32_t (*)(void*, const void*, void**)>(machine, "EOS_Lobby_CopyLobbyDetailsHandle")(
        kLobbyInterface, &copy, &details);
    if (copied != 0 || !details) {
        static std::int32_t reported = 0;
        if (copied != reported) Result("copy", "the room's details could not be copied: %d", reported = copied);
        return members;
    }
    struct CountOptions {
        std::int32_t ApiVersion;
    } countOptions{1};
    const std::uint32_t count =
        Import<std::uint32_t (*)(void*, const void*)>(machine, "EOS_LobbyDetails_GetMemberCount")(details, &countOptions);
    for (std::uint32_t i = 0; i < count && i < 64; ++i) {
        struct ByIndex {
            std::int32_t ApiVersion;
            std::uint32_t MemberIndex;
        } byIndex{1, i};
        const void* member = Import<const void* (*)(void*, const void*)>(machine, "EOS_LobbyDetails_GetMemberByIndex")(details, &byIndex);
        char text[64]{};
        std::int32_t length = sizeof(text);
        if (member) FakeExport<std::int32_t (*)(const void*, char*, std::int32_t*)>("EOS_ProductUserId_ToString")(member, text, &length);
        members.push_back(text);
    }
    Import<void (*)(void*)>(machine, "EOS_LobbyDetails_Release")(details);
    return members;
}

// Waits until the game reads `expected` members in the room, reports them ("game-members <n> <ids>"), and plays the
// start sync among them in that order.
int FullRoomMission(Machine& machine, bool host, Room room, std::size_t expected) {
    std::vector<std::string> members;
    TickUntil(machine, 20000, [&] {
        PollP2P(machine);
        members = GameRoomMembers(machine, room.lobby);
        return members.size() >= expected;
    });
    std::string list;
    for (const auto& member : members) list += " " + member;
    Result("game-members", "%zu%s", members.size(), list.c_str());
    Result("room-count", "%u", FakeExport<std::uint32_t (*)()>("FakeNet_RoomCount")());
    if (members.size() < expected) return 1;
    room.members = members;
    return MissionIn(machine, host, room);
}

// EDF6NET_ROOM_MEMBERS: how many the room holds once everyone is in (joinfull: 3).
std::size_t RoomMembers() {
    char text[16]{};
    GetEnvironmentVariableA("EDF6NET_ROOM_MEMBERS", text, sizeof(text));
    return text[0] ? static_cast<std::size_t>(std::atoi(text)) : 3;
}

// --- Member slots (userslots.h): every game has every member in the slot the host's game has it in ---
//
// Each machine plays its game's member sync: the members it reads from the room (GameRoomMembers, as 12BD460 does
// when told a member joined or left) are added to its eos::Users (Users::Add) as they appear and removed as they go.
// How it comes into the room: "host" creates it; "epic" joins through Epic in seat order; "direct" finds Epic's lobby
// full and comes in over the direct link; "late" joins through Epic once a member left the full lobby; "leave" joins
// through Epic and leaves once the room holds EDF6NET_LEAVE_AT members. Those that stay play the start sync once their
// game has exactly the members of EDF6NET_FINAL (comma separated) and is connected to them, in the order of the
// network indices (User+0x40) its game gave them, and report that order ("slots").

std::vector<std::string> SplitList(const std::string& text) {
    std::vector<std::string> out;
    std::size_t at = 0;
    while (at <= text.size()) {
        const std::size_t comma = text.find(',', at);
        const std::string item = text.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        if (!item.empty()) out.push_back(item);
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return out;
}

std::string Variable(const char* name) {
    char text[512]{};
    GetEnvironmentVariableA(name, text, sizeof(text));
    return text;
}

bool JoinThrough(Machine& machine, void* details, Entered& entered, unsigned waitMs = 20000) {
    JoinOptions options;
    options.LobbyDetailsHandle = details;
    options.LocalUserId = Self(machine);
    GameJoinLobby(machine, options, &entered, &OnEntered);
    // A join into a room whose host hosts a direct link completes once its host's member slots are here (eos_hooks).
    TickUntil(machine, waitMs, [&] {
        PollP2P(machine);
        return entered.done;
    });
    FakeExport<void (*)(void*)>("EOS_LobbyDetails_Release")(details);
    return entered.done && entered.result == 0;
}

int SlotRoom(Machine& machine, const std::string& how) {
    ListenToMembers(machine);
    const auto roomDetails = FakeExport<void* (*)()>("FakeNet_RoomDetails");
    const auto roomCount = FakeExport<std::uint32_t (*)()>("FakeNet_RoomCount");
    // "hostleave" creates the room and leaves it like "leave"; "heir" joins like "epic" and is made the room's owner when
    // the first one leaves, so it hosts the start sync.
    const bool creator = how == "host" || how == "hostleave";
    const bool host = how == "host" || how == "heir";
    const auto epic = static_cast<std::uint32_t>(expectedMembers());  // Epic's lobby holds that many (EDF6NET_LOBBY_CAP)
    Entered entered;
    if (creator) {
        CreateOptions options;
        options.LocalUserId = Self(machine);
        options.MaxLobbyMembers = gamenet::kMaxMachines;
        Import<LobbyCall>(machine, "EOS_Lobby_CreateLobby")(kLobbyInterface, &options, &entered, &OnEntered);
        TickUntil(machine, 5000, [&] { return entered.done; });
    } else {
        char seatText[8]{};
        GetEnvironmentVariableA("EDF6NET_SEAT", seatText, sizeof(seatText));
        const auto seat = static_cast<std::uint32_t>(std::atoi(seatText));
        void* details = nullptr;
        bool wasFull = false;
        const bool found = TickUntil(machine, 30000, [&] {
            PollP2P(machine);
            const std::uint32_t count = roomCount();
            wasFull = wasFull || count >= epic;
            if (how == "direct" ? count < epic : how == "late" ? !(wasFull && count < epic) : count < seat) return false;
            if (details) FakeExport<void (*)(void*)>("EOS_LobbyDetails_Release")(details);
            details = roomDetails();
            // "giveup" and "rescued" too: they join once the host's (unreachable) address is on the lobby.
            if (!details || (how != "direct" && how != "giveup" && how != "rescued")) return details != nullptr;
            // Coming in over the direct link needs the host's address on the lobby (FullJoin).
            struct ByKey {
                std::int32_t ApiVersion;
                const char* AttrKey;
            } key{1, "EDF6DN_HOSTADDR"};
            void* attribute = nullptr;
            if (FakeExport<std::int32_t (*)(void*, const void*, void**)>("EOS_LobbyDetails_CopyAttributeByKey")(details, &key,
                                                                                                             &attribute) != 0)
                return false;
            FakeExport<void (*)(void*)>("EOS_Lobby_Attribute_Release")(attribute);
            return true;
        });
        if (!found) {
            Result("room", "no room to join (%s)", how.c_str());
            return 1;
        }
        // "giveup": the host's direct link is out of reach, so the join is given up (eos_hooks parkedEntryTick); then
        // the room must not be offered for coming back (REJOIN): ticks a while longer, so a remembered room would show.
        if (how == "giveup") {
            const bool joined = JoinThrough(machine, details, entered, 60000);
            Result("giveup", "%s %d", entered.done ? (joined ? "joined" : "failed") : "pending", entered.result);
            TickUntil(machine, 5000, [&] {
                PollP2P(machine);
                return false;
            });
            return entered.done && !joined ? 0 : 1;
        }
        if (!JoinThrough(machine, details, entered)) {
            Result("room", "%s join failed (%d)", how.c_str(), entered.result);
            return 1;
        }
    }
    if (!entered.done || entered.result != 0) {
        Result("room", "%s failed (%d)", how.c_str(), entered.result);
        return 1;
    }
    Room room;
    room.lobby = entered.lobby;
    Result("entered", "%s", how.c_str());

    Transport transport;
    bool started = false;
    std::vector<std::string> members;
    std::string seen;
    const auto follow = [&] {
        members = GameRoomMembers(machine, room.lobby);
        std::string now;
        for (const auto& m : members) now += " " + m;
        if (now != seen) Result("seen", "%zu%s", members.size(), (seen = now).c_str());
        if (!started) {
            toldStatuses.clear();  // the start takes the room as it lists it now
            if (std::find(members.begin(), members.end(), machine.user) == members.end()) return;
            started = transport.Start(machine, room.lobby, members);
            return;
        }
        // Each status as the game is told it, in that order (12BD460 adds a member when told it joined, the
        // member-status handler removes one that left): told "joined" before the "left" of the member whose slot it
        // takes, the newcomer gets another slot.
        std::vector<std::pair<std::string, std::int32_t>> told;
        told.swap(toldStatuses);
        for (const auto& [m, status] : told) {
            if (m.empty() || m == machine.user) continue;
            const auto had = transport.Members();
            const bool has = std::find(had.begin(), had.end(), m) != had.end();
            const bool listed = std::find(members.begin(), members.end(), m) != members.end();
            if (status == 0 && !has && listed) transport.Add(m);
            if ((status == 1 || status == 2 || status == 3) && has) transport.Remove(m);
        }
        // Then whatever the room lists that no status said: the game re-reads the room's members only when a status
        // reaches it (12BD460), so this runs only then - reading the room every frame would add a member the room
        // lists before its JOINED (and the LEFT of the member whose slot it takes) reached the game. One that left
        // before one that came after it.
        if (told.empty()) return;
        for (const auto& m : transport.Members())
            if (m != machine.user && std::find(members.begin(), members.end(), m) == members.end()) transport.Remove(m);
        for (const auto& m : members) {
            const auto had = transport.Members();
            if (std::find(had.begin(), had.end(), m) == had.end()) transport.Add(m);
        }
    };
    const auto frame = [&] {
        if (started)
            transport.Tick();
        else
            PollP2P(machine);
        follow();
    };
    if (how == "leave" || how == "hostleave") {
        const auto leaveAt = static_cast<std::size_t>(std::atoi(Variable("EDF6NET_LEAVE_AT").c_str()));
        TickUntil(machine, 30000, [&] {
            frame();
            return members.size() >= leaveAt;
        });
        // EDF6NET_LEAVE_AFTER_MS: stay that much longer (everyone's direct link up and following the host's slots).
        if (const int after = std::atoi(Variable("EDF6NET_LEAVE_AFTER_MS").c_str()); after > 0)
            TickUntil(machine, static_cast<unsigned>(after), [&] {
                frame();
                return false;
            });
        const std::size_t before = members.size();
        struct LeaveOptions {
            std::int32_t ApiVersion;
            const void* LocalUserId;
            const char* LobbyId;
        } leave{1, Self(machine), room.lobby.c_str()};
        Entered left;
        Import<LobbyCall>(machine, "EOS_Lobby_LeaveLobby")(kLobbyInterface, &leave, &left, &OnEntered);
        TickUntil(machine, 5000, [&] {
            frame();
            return left.done;
        });
        Result("left", "%zu members %d", before, left.result);
        return left.done && left.result == 0 ? 0 : 1;
    }
    std::vector<std::string> final = SplitList(Variable("EDF6NET_FINAL"));
    std::sort(final.begin(), final.end());
    // A room whose new host never says its slots holds joins for up to 20 s (eos_hooks kNewHostSlotsMs): room for that.
    const bool everyone = TickUntil(machine, 60000, [&] {
        frame();
        std::vector<std::string> have = transport.Members();
        std::sort(have.begin(), have.end());
        if (!started || have != final) return false;
        for (const auto& m : have)
            if (m != machine.user && !transport.Connected(m)) return false;
        return true;
    });
    // The room as this game numbers it: by network index.
    std::vector<std::string> byIndex = transport.Members();
    std::sort(byIndex.begin(), byIndex.end(),
              [&](const std::string& a, const std::string& b) { return transport.NetworkIndex(a) < transport.NetworkIndex(b); });
    std::string slots;
    for (const auto& m : byIndex) slots += (slots.empty() ? "" : " ") + std::to_string(transport.NetworkIndex(m)) + ":" + m;
    Result("slots", "%s", slots.c_str());
    // Whether this machine follows a host's member slots now (EDF6Coop_HostSlot of itself: -1 when not).
    if (const HMODULE plugin = GetModuleHandleA("EDF6Coop.dll"))
        if (const auto hostSlot = reinterpret_cast<int (*)(const char*)>(
                reinterpret_cast<void*>(GetProcAddress(plugin, "EDF6Coop_HostSlot"))))
            Result("followsHost", "%d", hostSlot(machine.user.c_str()));
    if (!everyone) return 1;
    // EDF6NET_STAY_MS: stay in the room that much longer (a room others try to join).
    if (const int stay = std::atoi(Variable("EDF6NET_STAY_MS").c_str()); stay > 0)
        TickUntil(machine, static_cast<unsigned>(stay), [&] {
            frame();
            return false;
        });
    // EDF6NET_SLOTS_ONLY=1: the numbering is what is checked; a room whose games cannot agree on it plays no start sync.
    if (Variable("EDF6NET_SLOTS_ONLY") == "1") return 0;
    room.members = byIndex;
    return MissionIn(machine, host, room, &transport);
}

struct WorldEntered {
    Entered entered;
    unsigned callbacks = 0;
    const Machine* machine = nullptr;
};

void OnWorldEntered(const LobbyCallbackInfo* info) {
    auto* state = static_cast<WorldEntered*>(info->ClientData);
    ++state->callbacks;
    LobbyCallbackInfo copy = *info;
    copy.ClientData = &state->entered;
    OnEntered(&copy);
    // What the game's join completion does first on success (12B1A30): copy the lobby's details through its import. A
    // lobby that is gone has none, and the game then reads its owner through a null details handle (12AEBF3).
    if (info->ResultCode == 0 && state->machine) {
        struct CopyOptions {
            std::int32_t ApiVersion;
            const char* LobbyId;
            const void* LocalUserId;
        } options{1, info->LobbyId, Self(*state->machine)};
        void* details = nullptr;
        const std::int32_t copied = Import<std::int32_t (*)(void*, const void*, void**)>(
            *state->machine, "EOS_Lobby_CopyLobbyDetailsHandle")(kLobbyInterface, &options, &details);
        Result("world-details", "%d%s", copied, details ? "" : " (no details: the game would read its owner through null)");
        if (details) Import<void (*)(void*)>(*state->machine, "EOS_LobbyDetails_Release")(details);
    }
    // Count all callbacks separately from successful completions. A failed join must never satisfy release.
    if (info->ResultCode == 0) FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish")(1);
    FakeExport<std::uint32_t (*)(int)>("FakeNet_Ready")(1);
}

// Real EDF.dll imports -> production EOS wrappers -> authenticated DirectNet room authority.
// The fake controls only AF's published phase; AF's actual world/lobby lifecycle is tested separately.
// The room feed (src/room_view.h) with All Forces' world admission: the host hosts no direct link (Mode=off) and is in
// its lobby (Lobby phase) from the start. `feed`: the host sends its Room message over EOS, so the guest's parked join
// completes with its slots and world state; without (a host of an older EDF6Coop, [Test] RoomFeed=0) nothing can
// admit the guest, and its join fails with a line saying why. The guest reports how its join ended ("world-callback").
// The guest's game, as every machine's, asks EOS for nothing P2P until its join completed (GameEnteredRoom; "game-p2p").
// EDF6NET_HOST_SEALED=1 (the host): its world is sealed, so the guest waits in its parked join.
// EDF6NET_CLOSE_AFTER_MS=<ms> (the host): that long after the guest is in Epic's lobby the host destroys the lobby.
int WorldFeed(Machine& machine, bool host) {
    ListenToMembers(machine);
    const auto setAdmission = reinterpret_cast<void (EDF6COOP_CALL *)(uint32_t, const char*)>(
        GetProcAddress(GetModuleHandleW(L"EDF6VehicleCrew.dll"), "FakeAF_SetAdmission"));
    if (!setAdmission) {
        Result("world-admission", "missing AF test profile");
        return 1;
    }
    const auto roomCount = FakeExport<std::uint32_t (*)()>("FakeNet_RoomCount");
    const auto finish = FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish");
    const auto callbacks = FakeExport<std::uint32_t (*)(int)>("FakeNet_Ready");
    setAdmission(1, nullptr);
    if (host) {
        if (Variable("EDF6NET_HOST_SEALED") == "1") setAdmission(3, machine.user.c_str());
        Entered entered;
        CreateOptions options;
        options.LocalUserId = Self(machine);
        options.MaxLobbyMembers = gamenet::kMaxMachines;
        Import<LobbyCall>(machine, "EOS_Lobby_CreateLobby")(kLobbyInterface, &options, &entered, &OnEntered);
        if (!TickUntil(machine, 10000, [&] { return entered.done; }) || entered.result != 0) return 1;
        if (!TickUntil(machine, 20000, [&] { return roomCount() == 2; })) {
            Result("world-admission", "guest never reached EOS lobby");
            return 1;
        }
        Transport transport;
        if (!transport.Start(machine, entered.lobby, GameRoomMembers(machine, entered.lobby))) return 1;
        if (const int closeAfter = std::atoi(Variable("EDF6NET_CLOSE_AFTER_MS").c_str()); closeAfter > 0) {
            TickUntil(machine, static_cast<unsigned>(closeAfter), [&] {
                transport.Tick();
                return callbacks(0) != 0;
            });
            struct DestroyOptions {
                std::int32_t ApiVersion;
                const void* LocalUserId;
                const char* LobbyId;
            } destroy{1, Self(machine), entered.lobby.c_str()};
            Entered destroyed;
            Import<LobbyCall>(machine, "EOS_Lobby_DestroyLobby")(kLobbyInterface, &destroy, &destroyed, &OnEntered);
            TickUntil(machine, 5000, [&] {
                transport.Tick();
                return destroyed.done;
            });
            Result("world-closed", "%s %d", callbacks(0) ? "after the guest's join ended" : "while the guest's join waited",
                   destroyed.result);
        }
        // Until the guest's join ended one way or the other (its callback ran), and it saw that we saw it.
        const bool ended = TickUntil(machine, 40000, [&] {
            transport.Tick();
            return callbacks(0) != 0;
        });
        Result("world-host", "%s", ended ? (finish(0) ? "guest joined" : "guest's join failed") : "guest's join never ended");
        finish(1);
        TickUntil(machine, 2000, [&] {
            transport.Tick();
            return false;
        });
        return ended ? 0 : 1;
    }
    const auto roomDetails = FakeExport<void* (*)()>("FakeNet_RoomDetails");
    const auto release = FakeExport<void (*)(void*)>("EOS_LobbyDetails_Release");
    void* details = nullptr;
    const bool found = TickUntil(machine, 20000, [&] {
        details = roomCount() == 1 ? roomDetails() : nullptr;
        return details != nullptr;
    });
    if (!found) {
        Result("world-admission", "no room to join");
        return 1;
    }
    // A room is found by the attributes its owner's game puts on it, and the room feed's goes with them: wait for it a
    // while (a host of an older version never puts it there), as a search would find the room only then.
    struct ByKey { std::int32_t ApiVersion; const char* AttrKey; } key{1, "EDF6DN_ROOMFEED"};
    TickUntil(machine, 5000, [&] {
        release(details);
        details = roomDetails();
        void* attribute = nullptr;
        if (!details || FakeExport<std::int32_t (*)(void*, const void*, void**)>("EOS_LobbyDetails_CopyAttributeByKey")(
                            details, &key, &attribute) != 0)
            return false;
        FakeExport<void (*)(void*)>("EOS_Lobby_Attribute_Release")(attribute);
        return true;
    });
    if (!details) {
        Result("world-admission", "the room went");
        return 1;
    }
    WorldEntered state;
    state.machine = &machine;
    JoinOptions options;
    options.LocalUserId = Self(machine);
    options.LobbyDetailsHandle = details;
    const ULONGLONG start = GetTickCount64();
    GameJoinLobby(machine, options, &state, &OnWorldEntered);
    const bool completed = TickUntil(machine, 50000, [&] {
        PollP2P(machine);
        return state.entered.done;
    });
    const ULONGLONG took = GetTickCount64() - start;
    release(details);
    if (completed && state.entered.result == 0) Result("game-p2p", "%s", gameNetwork ? "taken after the join" : "none");
    const bool acknowledged = completed && TickUntil(machine, 5000, [&] {
        PollP2P(machine);
        return finish(0) >= (state.entered.result == 0 ? 2u : 1u);
    });
    Result("world-callback", "%u result=%d acknowledged=%d", state.callbacks, state.entered.result, acknowledged ? 1 : 0);
    Result("world-took", "%llu", static_cast<unsigned long long>(took));
    return completed && state.callbacks == 1 ? 0 : 1;
}

int WorldAdmission(Machine& machine, bool host) {
    ListenToMembers(machine);
    const auto setAdmission = reinterpret_cast<void (EDF6COOP_CALL *)(uint32_t, const char*)>(
        GetProcAddress(GetModuleHandleW(L"EDF6VehicleCrew.dll"), "FakeAF_SetAdmission"));
    if (!setAdmission) {
        Result("world-admission", "missing AF test profile");
        return 1;
    }
    const auto roomCount = FakeExport<std::uint32_t (*)()>("FakeNet_RoomCount");
    const auto finish = FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish");
    const auto callbacks = FakeExport<std::uint32_t (*)(int)>("FakeNet_Ready");
    if (host) {
        setAdmission(3, machine.user.c_str());  // sealed world contains only the host
        Entered entered;
        CreateOptions options;
        options.LocalUserId = Self(machine);
        options.MaxLobbyMembers = gamenet::kMaxMachines;
        Import<LobbyCall>(machine, "EOS_Lobby_CreateLobby")(kLobbyInterface, &options, &entered, &OnEntered);
        if (!TickUntil(machine, 10000, [&] { return entered.done; }) || entered.result != 0) return 1;
        if (!TickUntil(machine, 20000, [&] { return roomCount() == 2; })) {
            Result("world-admission", "guest never reached EOS lobby");
            return 1;
        }
        // The host publishes its real EDF.dll user slots. Populate those lobby users as SlotRoom does;
        // a loaded game without its lobby transport has no native slots for the guest to adopt.
        Transport transport;
        if (!transport.Start(machine, entered.lobby, GameRoomMembers(machine, entered.lobby))) return 1;
        const ULONGLONG holdUntil = GetTickCount64() + 2000;
        const bool held = TickUntil(machine, 5000, [&] {
            transport.Tick();
            return callbacks(0) != 0 || GetTickCount64() >= holdUntil;
        }) && callbacks(0) == 0 && finish(0) == 0;
        Result("world-held", "%s", held ? "callback pending for 2000ms after EOS join" : "callback escaped sealed world");
        if (!held) return 1;
        // EDF6NET_EPIC_CLOSES=1: Epic closes the lobby under everyone (nobody left it) while the guest's join waits and
        // our direct link to it is up; the guest's join must fail, not wait for a room it can no longer enter.
        if (Variable("EDF6NET_EPIC_CLOSES") == "1") {
            FakeExport<void (*)()>("FakeNet_CloseLobby")();
            const bool ended = TickUntil(machine, 30000, [&] {
                transport.Tick();
                return callbacks(0) != 0;
            });
            Result("world-closed", "%s", !ended ? "the guest's join never ended" : finish(0) ? "the guest joined" : "the guest's join failed");
            finish(1);
            TickUntil(machine, 1000, [&] {
                transport.Tick();
                return false;
            });
            return ended ? 0 : 1;
        }
        setAdmission(1, nullptr);  // verified lobby releases the same parked completion
        const bool released = TickUntil(machine, 15000, [&] {
            transport.Tick();
            return callbacks(0) != 0;
        }) && callbacks(0) == 1 && finish(0) == 1;
        Result("world-released", "%s", released ? "one callback after lobby" : "missing or repeated callback");
        if (!released) return 1;
        finish(1);  // acknowledge the guest's successful release before either process stops ticking
        return 0;
    }
    setAdmission(1, nullptr);
    const auto roomDetails = FakeExport<void* (*)()>("FakeNet_RoomDetails");
    const auto release = FakeExport<void (*)(void*)>("EOS_LobbyDetails_Release");
    void* details = nullptr;
    struct ByKey { std::int32_t ApiVersion; const char* AttrKey; } key{1, "EDF6DN_HOSTADDR"};
    const bool found = TickUntil(machine, 20000, [&] {
        if (details) release(details);
        details = roomCount() == 1 ? roomDetails() : nullptr;
        void* attribute = nullptr;
        if (!details || FakeExport<std::int32_t (*)(void*, const void*, void**)>(
                "EOS_LobbyDetails_CopyAttributeByKey")(details, &key, &attribute) != 0) return false;
        FakeExport<void (*)(void*)>("EOS_Lobby_Attribute_Release")(attribute);
        return true;
    });
    if (!found) {
        if (details) release(details);
        Result("world-admission", "no advertised authenticated host");
        return 1;
    }
    WorldEntered state;
    state.machine = &machine;
    JoinOptions options;
    options.LocalUserId = Self(machine);
    options.LobbyDetailsHandle = details;
    GameJoinLobby(machine, options, &state, &OnWorldEntered);
    const bool completed = TickUntil(machine, 30000, [&] {
        PollP2P(machine);
        return state.entered.done;
    });
    release(details);
    if (Variable("EDF6NET_EPIC_CLOSES") == "1") {
        const bool acknowledgedFailure = completed && TickUntil(machine, 5000, [&] { return finish(0) >= 1; });
        Result("world-callback", "%u result=%d acknowledged=%d", state.callbacks, state.entered.result,
               acknowledgedFailure ? 1 : 0);
        return completed && state.callbacks == 1 && state.entered.result != 0 ? 0 : 1;
    }
    const bool acknowledged = completed && state.entered.result == 0 && TickUntil(machine, 5000, [&] {
        PollP2P(machine);
        return finish(0) >= 2;
    });
    Result("world-callback", "%u result=%d acknowledged=%d", state.callbacks, state.entered.result, acknowledged ? 1 : 0);
    return acknowledged && state.callbacks == 1 && state.entered.result == 0 ? 0 : 1;
}

// Extension ABI v3 with no configuration (DirectNet Mode=off, as every installation starts): All Forces' world is
// the room's two members, at a different world epoch on each machine; each side finds its peer READY over the game's own EOS P2P (path EOS), sends 64 reliable
// messages over the 8 lanes plus one broadcast and one state, and receives the other side's, each lane in order.
// The game's P2P receive runs every frame as it does in the game (PollP2P): extension packets must not be lost to it.
int ExtZero(Machine& machine, bool host) {
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    const Seen seen = LookAtRoom(machine, room.lobby);
    std::string ids;
    for (const auto& id : seen.members) ids += (ids.empty() ? "" : "\n") + id;
    const auto setParticipants = reinterpret_cast<void (EDF6COOP_CALL *)(uint64_t, const char*)>(
        GetProcAddress(GetModuleHandleW(L"EDF6VehicleCrew.dll"), "FakeAF_SetParticipants"));
    const auto getApi = reinterpret_cast<EDF6CoopGetExtensionApiFn>(
        GetProcAddress(GetModuleHandleA("EDF6Coop.dll"), "EDF6CoopGetExtensionApi"));
    EDF6CoopExtensionApi api{};
    if (!setParticipants || !getApi || !getApi(EDF6COOP_EXTENSION_VERSION, sizeof(api), &api)) {
        Result("ext", "no AF test profile or no extension ABI v3");
        return 1;
    }
    // All Forces counts its worlds per process: the two machines' epochs differ (9 and 4), as two players' do when
    // they played a different number of missions before this room.
    setParticipants(host ? 9 : 4, ids.c_str());
    EDF6CoopRoomStatus status{};
    EDF6CoopPeerStatus peer{};
    const ULONGLONG started = GetTickCount64();
    const bool ready = TickUntil(machine, 40000, [&] {
        PollP2P(machine);
        status = {};
        status.size = sizeof(status);
        peer = {};
        peer.size = sizeof(peer);
        return api.room(&status) && status.ready && status.peerCount == 1 && api.peer(status.rosterVersion, 0, &peer) &&
               peer.state == EDF6COOP_PEER_READY;
    });
    Result("ext-ready", "%s path=%u host=%u", ready ? "ready" : "never", peer.path, status.isHost);
    if (!ready) return 1;
    Result("ext-ready-ms", "%llu", GetTickCount64() - started);
    constexpr uint32_t kCount = 64;
    for (uint32_t i = 0; i < kCount; ++i) {
        const uint32_t word[2] = {i % EDF6COOP_EXTENSION_LANES, i / EDF6COOP_EXTENSION_LANES};
        if (api.send(peer.generation, &peer.id, word[0], word, sizeof(word), 0, 0) != EDF6COOP_EXTENSION_SEND_ACCEPTED) {
            Result("ext", "send %u refused", i);
            return 1;
        }
    }
    const uint32_t tag = 0xB0ADCA57;
    const uint32_t broadcast = api.broadcast(status.rosterVersion, 3, &tag, sizeof(tag), 0, 0);
    const uint32_t state = api.sendState(peer.generation, &peer.id, 77, &tag, sizeof(tag));
    api.flush();
    uint32_t next[EDF6COOP_EXTENSION_LANES]{}, reliable = 0, broadcasts = 0, states = 0, disorder = 0;
    std::vector<EDF6CoopExtensionMessage> messages(64);
    std::vector<uint8_t> buffer(64 * EDF6COOP_EXTENSION_MAX_PAYLOAD);
    const bool received = TickUntil(machine, 30000, [&] {
        PollP2P(machine);
        uint32_t count = 0;
        while (api.poll(status.rosterVersion, messages.data(), 64, buffer.data(), static_cast<uint32_t>(buffer.size()), &count) && count) {
            for (uint32_t i = 0; i < count; ++i) {
                const auto& m = messages[i];
                if (m.flags & EDF6COOP_EXTENSION_MESSAGE_STATE) ++states;
                else if (m.flags & EDF6COOP_EXTENSION_MESSAGE_BROADCAST) ++broadcasts;
                else if (m.bytes == 8) {
                    uint32_t word[2];
                    std::memcpy(word, buffer.data() + m.offset, sizeof(word));
                    if (word[0] != m.lane || word[1] != next[m.lane]++) ++disorder;
                    ++reliable;
                }
            }
        }
        return reliable == kCount && broadcasts == 1;
    });
    Result("ext-received", "reliable=%u broadcast=%u state=%u disorder=%u sent-broadcast=%u sent-state=%u", reliable,
           broadcasts, states, disorder, broadcast, state);
    // Keep the session up while the other side may still wait for its retransmissions.
    TickUntil(machine, 3000, [&] {
        PollP2P(machine);
        return false;
    });
    return received && disorder == 0 ? 0 : 1;
}

int FullRoom(Machine& machine, bool host) {
    ListenToMembers(machine);
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    return FullRoomMission(machine, host, room, RoomMembers());
}

int FullJoin(Machine& machine) {
    ListenToMembers(machine);
    const auto roomDetails = FakeExport<void* (*)()>("FakeNet_RoomDetails");
    const auto roomCount = FakeExport<std::uint32_t (*)()>("FakeNet_RoomCount");
    const auto copyByKey = FakeExport<std::int32_t (*)(void*, const void*, void**)>("EOS_LobbyDetails_CopyAttributeByKey");
    const auto release = FakeExport<void (*)(void*)>("EOS_LobbyDetails_Release");
    struct ByKey {
        std::int32_t ApiVersion;
        const char* AttrKey;
    } key{1, "EDF6DN_HOSTADDR"};
    void* details = nullptr;
    // Epic's lobby full, and its host's direct-link address on it.
    const bool ready = TickUntil(machine, 20000, [&] {
        if (details) release(details);
        details = roomCount() >= 2 ? roomDetails() : nullptr;
        void* attribute = nullptr;
        if (!details || copyByKey(details, &key, &attribute) != 0) return false;
        FakeExport<void (*)(void*)>("EOS_Lobby_Attribute_Release")(attribute);
        return true;
    });
    if (!ready) {
        Result("fulljoin", "no full room with its host's address to join");
        return 1;
    }
    Entered entered;
    JoinOptions options;
    options.LobbyDetailsHandle = details;
    options.LocalUserId = Self(machine);
    GameJoinLobby(machine, options, &entered, &OnEntered);
    TickUntil(machine, 30000, [&] {
        PollP2P(machine);
        return entered.done;
    });
    release(details);
    Result("fulljoin", "%s %d", entered.done ? "completed" : "NOT completed", entered.result);
    if (!entered.done || entered.result != 0) return 1;
    Room room;
    room.lobby = entered.lobby;
    return FullRoomMission(machine, false, room, RoomMembers());
}

// --- Hit authority (multislot/src/hitauth.h, docs/net-re/damage.md 6.7): a forwarded hit with its sub-hits ---

// A ragdoll component as 6E3B10 / 6EA430 lay it out (bodies [+0x78], count [+0x88], 0xC0 each, the rigid body [+0x50]
// with its Havok id at +0xF0), with 4 bodies numbered from `firstId`: each machine's physics world numbers its own.
struct StandInRagdoll {
    alignas(16) std::uint8_t component[0x100]{};
    alignas(16) std::uint8_t bodies[4 * multislot::kRagdollBodyBytes]{};
    alignas(16) std::uint8_t rigid[4][0x100]{};
    explicit StandInRagdoll(std::uint32_t firstId) {
        const void* b = bodies;
        std::memcpy(component + multislot::kRagdollBodies, &b, 8);
        const std::size_t count = 4;
        std::memcpy(component + multislot::kRagdollCount, &count, 8);
        for (int i = 0; i < 4; ++i) {
            const void* r = rigid[i];
            std::memcpy(bodies + i * multislot::kRagdollBodyBytes + 0x50, &r, 8);
            const std::uint32_t id = firstId + static_cast<std::uint32_t>(i);
            std::memcpy(rigid[i] + 0xF0, &id, 4);
        }
    }
};
// One UfoCarrier508 as far as its weak-point filter (4F7190) reads it: the ragdoll at +0xB60, the hatch flag +0xD85,
// the core body index +0xD8C (2).
struct StandInCarrier {
    alignas(16) std::uint8_t object[0x1700]{};
    StandInRagdoll ragdoll;
    StandInCarrier(std::uint32_t firstId, const void* vtable) : ragdoll(firstId) {
        std::memcpy(object, &vtable, 8);
        std::memcpy(object + 0xB60 + multislot::kRagdollBodies, ragdoll.component + multislot::kRagdollBodies, 0x18);
        object[0xD85] = 1;
        const std::int32_t core = 2;
        std::memcpy(object + 0xD8C, &core, 4);
    }
};
constexpr std::uint32_t kStreamConstruct = 0x79A460, kStreamFrom = 0x12B4530, kStreamBytes = 0x600;
constexpr std::uint32_t kCarrierAccept = 0x4F7190, kPartsReserve = 0x124190, kPartsRelease = 0x11E9D0;
constexpr std::uint32_t kHitType = 0x2701;  // a record type nothing in the game subscribes to

multislot::DamageEvent ShotAtCarrier(std::uint32_t seq) {
    multislot::DamageEvent e;
    e.seq = seq;
    e.sender = multislot::HitSenderId();
    e.kind = 3;
    e.team = 0;
    e.point[0] = 10.5f, e.point[1] = 2.5f, e.point[2] = -7.0f;
    e.damage = 125.0f;
    e.size = 0.3f;
    e.extra68 = 1.0f;
    e.attackerPos[0] = 100.0f;
    return e;
}

// Machine 1 (the sender) shoots machine 2's UfoCarrier508 at its core: it finds the body the shot touched in its own
// copy (HitBodiesFromGdi: +0xB60, body 2), writes the event with the game's stream code and sends it through the
// game's packet controller, then two forged ones: a sub-hit at +0x1F00 (far into or past the object) and one at +0x7A0
// (aligned, inside the old search range, where no class has a ragdoll). Machine 2 (the owner) reads each with the
// game's stream code, admits it through the owner's gate (HitGate) and rebuilds the sub-hit with its own copy's body
// id, and asks the game's own weak-point filter whether the hit counts.
int HitAuthority(Machine& machine, bool host) {
    using namespace multislot;
    InitHitAuthority(reinterpret_cast<const unsigned char*>(machine.game));
    Room room;
    if (!EnterRoom(machine, host, room)) return 1;
    Transport transport;
    std::vector<std::vector<std::uint8_t>> received;
    const auto listen = [&] {
        transport.Subscribe(kHitType, [&](int, const std::uint8_t* data, std::size_t size) {
            received.emplace_back(data, data + size);
        });
        return true;
    };
    if (!Connect(machine, room, transport, listen)) return 1;
    const auto fn = [&](std::uint32_t rva) { return machine.At<void*>(rva); };
    static const std::uint64_t carrierTable[4]{};
    if (host) {
        static StandInCarrier sender(900, carrierTable);
        alignas(16) std::uint8_t gdi[kGdiBytes]{};
        alignas(16) std::uint8_t hits[2 * kHitRecordBytes]{};
        const float core[4] = {10.5f, 2.5f, -7.0f, 1.0f}, away[4] = {40.0f, 2.5f, -7.0f, 1.0f};
        const std::uint32_t coreId = 902, otherId = 77777;  // the core body of this copy, and another object's body
        std::memcpy(hits, core, 16);
        std::memcpy(hits + kHitRecordBody, &coreId, 4);
        std::memcpy(hits + kHitRecordBytes, away, 16);
        std::memcpy(hits + kHitRecordBytes + kHitRecordBody, &otherId, 4);
        const void* at = hits;
        std::memcpy(gdi + kGdiHits, &at, 8);
        const std::size_t two = 2;
        std::memcpy(gdi + kGdiHitCount, &two, 8);
        DamageEvent shot = ShotAtCarrier(1);
        HitBodiesFromGdi(sender.object, gdi, shot, GetTickCount64());
        Result("hit-sent", "%u sub-hit(s), the first at +0x%X body %u", shot.bodyCount,
               shot.bodyCount ? shot.bodies[0].component : 0u, shot.bodyCount ? shot.bodies[0].index : 0u);
        DamageEvent beyond = ShotAtCarrier(2), stray = ShotAtCarrier(3);
        beyond.bodyCount = stray.bodyCount = 1;
        beyond.bodies[0] = HitBody{0x1F00, 2, {10.5f, 2.5f, -7.0f}};
        stray.bodies[0] = HitBody{0x7A0, 2, {10.5f, 2.5f, -7.0f}};
        std::size_t sent = 0;
        for (const DamageEvent* event : {&shot, &beyond, &stray}) {
            alignas(16) std::uint8_t stream[kStreamBytes]{};
            reinterpret_cast<void*(__fastcall*)(void*, int)>(fn(kStreamConstruct))(stream, 0x40);
            if (!WriteHitEventMessage(stream, *event)) continue;
            std::size_t size = 0;
            std::memcpy(&size, stream + 0x5F0, 8);
            for (const auto& member : room.members)
                if (member != machine.user && transport.SendReliable(member, kHitType, stream + 0x10, size)) ++sent;
        }
        Result("hit-events-sent", "%zu", sent);
        const auto finish = FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish");
        TickUntil(machine, 15000, [&] {
            transport.Tick();
            return finish(0) >= 1;
        });
        TickUntil(machine, 500, [&] {
            transport.Tick();
            return false;
        });
        return sent == 3 ? 0 : 1;
    }
    TickUntil(machine, 10000, [&] {
        transport.Tick();
        return received.size() >= 3;
    });
    static StandInCarrier owner(4000, carrierTable);
    HitGate gate;
    HitView view;
    view.targetLocal = view.targetAlive = true;
    view.targetPos[0] = 12.0f, view.targetPos[2] = -7.0f;
    for (const auto& bytes : received) {
        alignas(16) std::uint8_t stream[kStreamBytes]{};
        reinterpret_cast<void(__fastcall*)(void*, const void*, std::size_t)>(fn(kStreamFrom))(stream, bytes.data(),
                                                                                               bytes.size());
        DamageEvent event;
        if (PeekHitEventMessage(stream, event) != HitMessage::Event) {
            Result("hit-read", "not a damage event (%zu bytes)", bytes.size());
            continue;
        }
        const HitReject reject = gate.Admit(event, view, GetTickCount64());
        if (reject != HitReject::None) {
            Result("hit-refused", "seq %u: %s", event.seq, HitRejectName(reject));
            continue;
        }
        alignas(16) std::uint8_t gdi[kGdiBytes]{};
        const float one = 1.0f;
        std::memcpy(gdi + kGdiExtra68, &one, 4);
        reinterpret_cast<bool(__fastcall*)(void*, std::size_t)>(fn(kPartsReserve))(gdi + kGdiParts, 4);
        EventToGdi(event, gdi);
        HitBodiesToGdi(owner.object, gdi, event);
        std::size_t count = 0;
        std::memcpy(&count, gdi + kGdiHitCount, 8);
        std::uint32_t id = 0;
        const std::uint8_t* entries = nullptr;
        std::memcpy(&entries, gdi + kGdiHits, 8);
        if (count && entries) std::memcpy(&id, entries + kHitRecordBody, 4);
        const bool taken = reinterpret_cast<bool(__fastcall*)(void*, const void*)>(fn(kCarrierAccept))(owner.object, gdi);
        reinterpret_cast<void(__fastcall*)(void*)>(fn(kPartsRelease))(gdi + kGdiParts);
        Result("hit-dealt", "seq %u: %zu sub-hit(s), body id %u, the weak-point filter %s", event.seq, count, id,
               taken ? "takes it" : "refuses it");
    }
    FakeExport<std::uint32_t (*)(int)>("FakeNet_Finish")(1);
    TickUntil(machine, 1000, [&] {
        transport.Tick();
        return false;
    });
    return received.size() == 3 ? 0 : 1;
}

}  // namespace

int RunRole(Machine& machine, const std::string& role) {
    const bool host = role.rfind("host-", 0) == 0;
    const std::string step = role.substr(role.find('-') + 1);
    runningMachine = &machine;
    if (step == "room") {
        Room room;
        return EnterRoom(machine, host, room) ? 0 : 1;
    }
    if (step == "link") return Link(machine, host);
    if (step == "sidelink") return Link(machine, host, 5);
    if (step == "hitauth") return HitAuthority(machine, host);
    if (step == "mission") return Mission(machine, host);
    if (step == "playersync") return PlayerSync(machine, host);
    if (step == "netstats") return NetStats(machine, host);
    if (step == "versiongate") return VersionGate(machine, host);
    if (step == "bulk") return Bulk(machine, host);
    if (step == "fullroom") return FullRoom(machine, host);
    if (step == "fulljoin") return FullJoin(machine);
    if (step == "worldadmission") return WorldAdmission(machine, host);
    if (step == "worldfeed") return WorldFeed(machine, host);
    if (step == "extzero") return ExtZero(machine, host);
    if (step.rfind("slots-", 0) == 0) return SlotRoom(machine, step.substr(6));
    Result("role", "unknown role %s", role.c_str());
    return 2;
}

}  // namespace gamenet
