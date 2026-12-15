#pragma once
// The rooms GameNetTests plays (included by gamenet_test.cpp, after Spawned, Check and Result).

struct Seat {
    std::string user;  // EOS ProductUserId text
    std::string role;  // roles.cpp
    std::string ini;   // its EDF6Coop.ini
    std::vector<std::pair<std::string, std::string>> env = {};  // this machine's own (roles.cpp: EDF6NET_*_WEAPON*)
};

struct Scenario {
    std::string name;
    std::vector<Seat> seats;
    DWORD timeoutMs;  // above the longest any role waits, so a machine reports its own failure first
    void (*check)(const std::vector<Spawned>& machines, const gamenet::Network& network);
    // Imperfections of the network (net_shared.h: EDF6NET_DELAY, EDF6NET_DROP; roles.cpp: EDF6NET_CHATTER).
    std::vector<std::pair<std::string, std::string>> network = {};
};

// What every machine runs with: the room part on, no update checks, and the direct link's EOS hooks as players
// have them (Mode=off: no direct link, but its reliable layer and lobby glue sit on the game's EOS calls) - or,
// with `directLink` false, the game's EOS calls alone.
inline std::string BaseIni(const std::string& extra = "", bool directLink = true) {
    return "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n" +
           std::string(directLink ? "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\n" : "[DirectNet]\r\nEnabled=0\r\n") +
           "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n" + extra;
}

// EOS refused nothing: no packet above its 1170 bytes, no inbox full.
inline void CheckEosAcceptedAll(const gamenet::Network& network) {
    Check(network.refused == 0, std::to_string(network.refused) + " packet(s) above EOS's 1170 bytes");
    Check(network.overflowed == 0, std::to_string(network.overflowed) + " packet(s) refused for a full inbox");
    Check(network.wire.dropped == 0, "the wire log kept every packet");
    std::uint32_t largest = 0;
    for (std::uint64_t at = 0; at + sizeof(gamenet::PacketHeader) <= network.wire.used;) {
        gamenet::PacketHeader header{};
        std::memcpy(&header, network.wire.bytes + at, sizeof(header));
        largest = (std::max)(largest, header.size);
        at += sizeof(header) + header.size;
    }
    std::printf("INFO: the largest packet on the wire had %u bytes\n", largest);
}

inline void CheckRoom(const std::vector<Spawned>& machines, const gamenet::Network& network, bool marked = true) {
    for (const auto& machine : machines) {
        int seen = 0;
        for (auto it = machine.results.equal_range("member"); it.first != it.second; ++it.first)
            seen += !marked || it.first->second.find(" marked") != std::string::npos ? 1 : 0;
        Check(seen == static_cast<int>(machines.size()),
              machine.user + " sees all " + std::to_string(machines.size()) + " members" +
                  (marked ? " with the split sync marker" : ""));
        Check(machine.results.count("unimplemented-eos") == 0, machine.user +
                                                                   " reached no EOS function the fake only stubs (first: " +
                                                                   Result(machine, "unimplemented-eos") + ")");
    }
    Check(network.lobby.count == machines.size(), "EOS has every machine in the room");
}

inline void CheckLink(const std::vector<Spawned>& machines, const gamenet::Network& network, bool marked);
inline void CheckMarkedLink(const std::vector<Spawned>& m, const gamenet::Network& n) { CheckLink(m, n, true); }
inline void CheckMarkedRoom(const std::vector<Spawned>& m, const gamenet::Network& n) { CheckRoom(m, n); }

// Every packet that crossed the fake EOS, in order.
struct WirePacket {
    gamenet::PacketHeader header;
    std::string data;
};
inline std::vector<WirePacket> Wire(const gamenet::Network& network) {
    std::vector<WirePacket> packets;
    for (std::uint64_t at = 0; at + sizeof(gamenet::PacketHeader) <= network.wire.used;) {
        WirePacket packet;
        std::memcpy(&packet.header, network.wire.bytes + at, sizeof(packet.header));
        packet.data.assign(reinterpret_cast<const char*>(network.wire.bytes + at + sizeof(packet.header)),
                           packet.header.size);
        at += sizeof(packet.header) + packet.header.size;
        packets.push_back(std::move(packet));
    }
    return packets;
}

inline void CheckLink(const std::vector<Spawned>& machines, const gamenet::Network& network, bool marked = true) {
    CheckRoom(machines, network, marked);
    for (const auto& machine : machines) {
        int received = 0;
        for (auto it = machine.results.equal_range("received"); it.first != it.second; ++it.first)
            received += it.first->second.find("PROBE-PLAINTEXT-FROM-") != std::string::npos ? 1 : 0;
        Check(received == static_cast<int>(machines.size()) - 1,
              machine.user + " got every other machine's record through the game's controller");
    }
    const auto wire = Wire(network);
    bool plaintext = false;
    for (const auto& packet : wire) plaintext = plaintext || packet.data.find("PROBE-PLAINTEXT") != std::string::npos;
    Check(!wire.empty(), std::to_string(wire.size()) + " packets crossed EOS");
    Check(!plaintext, "no record crossed EOS in plaintext (the game encrypts every datagram)");
    CheckEosAcceptedAll(network);
}

struct MissionExpect {
    bool split;  // records go beside the start message
    bool late;   // they arrive after it, and the guests wait for them
    bool lossy;  // the network lost start messages, and the game resent them
    bool rushed = false;  // the sync started before the members' markers reached the others
    bool bulk = false;    // every record went in one bulk message (the room reads fragments, packetfit.h)
};

// The mission start sync: everyone ends up with every player's record, byte for byte the same.
inline void CheckMission(const std::vector<Spawned>& machines, const gamenet::Network& network, MissionExpect expect) {
    CheckRoom(machines, network, !expect.rushed);
    const int members = static_cast<int>(machines.size());
    for (const auto& machine : machines) {
        Check(Result(machine, "sync").rfind("done", 0) == 0, machine.user + " finished the sync: " + Result(machine, "sync"));
        Check(Result(machine, "players") == std::to_string(members),
              machine.user + " has " + std::to_string(members) + " players (has " + Result(machine, "players") + ")");
        Check(Result(machine, "mission") == "7 3",
              machine.user + " starts the host's mission 7 on difficulty 3 (has " + Result(machine, "mission") + ")");
    }
    for (int slot = 0; slot < members; ++slot) {
        const std::string expected = std::to_string(slot) + " class=" + std::to_string(slot % 4) +
                                     " marker=" + std::to_string(500 + slot) + " armor=" + std::to_string(1000 + 37 * slot);
        std::string first;
        bool same = true;
        for (const auto& machine : machines) {
            std::string record;
            for (auto it = machine.results.equal_range("record"); it.first != it.second; ++it.first)
                if (it.first->second.rfind(std::to_string(slot) + " ", 0) == 0) record = it.first->second;
            Check(record.rfind(expected + " ", 0) == 0,
                  machine.user + " has player " + std::to_string(slot + 1) + "'s own loadout (" + record + ")");
            if (first.empty()) first = record;
            same = same && record == first;
        }
        Check(same, "every machine holds the same bytes for player " + std::to_string(slot + 1));
    }
    CheckEosAcceptedAll(network);
    const auto& host = machines.front();
    const bool sentBeside = host.text.find("sent beside the start message: result 0") != std::string::npos;
    const bool sentBulk = host.text.find("sent in bulk ahead of the start message: sent") != std::string::npos;
    Check(sentBulk == expect.bulk, expect.bulk ? "the host sent every loadout record in bulk" : "nothing went in bulk");
    Check(sentBeside == (expect.split && !expect.bulk), expect.split && !expect.bulk ? "the host sent loadout records beside the start message"
                                                   : "nothing was sent beside the start message");
    int waited = 0;
    for (std::size_t i = 1; i < machines.size(); ++i) {
        const std::string& log = machines[i].text;
        const bool arrived = log.find("arrived beside the start message") != std::string::npos;
        Check(arrived == (expect.split && !expect.bulk),
              machines[i].user + (expect.split && !expect.bulk ? " got records beside the start message" : " needed no records beside it"));
        if (expect.bulk) {
            Check(log.find("loadout records arrived in bulk") != std::string::npos, machines[i].user + " got the records in bulk");
            // The game's packets from the host waited while the records came (packetfit.h BulkIncoming): its frame
            // never waited for them inside the start message.
            Check(log.find("for the " + std::to_string(members) + " loadout records in bulk") == std::string::npos,
                  machines[i].user + " never waited inside the start message for the records");
        }
        Check(log.find("never arrived") == std::string::npos, machines[i].user + " missed no record");
        const std::size_t wait = log.find("MISSION sync: waited ");
        waited += wait != std::string::npos && log.find(": here", wait) != std::string::npos ? 1 : 0;
    }
    if (expect.late)
        Check(waited == members - 1, std::to_string(waited) + " of " + std::to_string(members - 1) +
                                         " guests read the start message before its records came and waited for them");
    if (expect.lossy)
        Check(network.dropped > 0, std::to_string(network.dropped) + " start message datagram(s) lost and resent by the game");
}
inline void CheckWholeMission(const std::vector<Spawned>& m, const gamenet::Network& n) { CheckMission(m, n, {false, false, false}); }
inline void CheckSplitMission(const std::vector<Spawned>& m, const gamenet::Network& n) { CheckMission(m, n, {true, false, false}); }
inline void CheckLateRecords(const std::vector<Spawned>& m, const gamenet::Network& n) { CheckMission(m, n, {true, true, false}); }
inline void CheckLossyMission(const std::vector<Spawned>& m, const gamenet::Network& n) { CheckMission(m, n, {true, false, true}); }
// Player 2's packets from player 4 come 1.5 s late, so its P2P handshake with player 4 ends late, while the host is
// done with its own handshakes and sends its sync message at once: player 2's controller hands that message over
// (and acknowledges it, so the host never sends it again) while player 2 still waits for player 4.
inline void CheckSlowPeerMission(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckMission(machines, network, {false, false, false});
    const std::string early = Result(machines[1], "early-messages");
    Check(std::atoi(early.c_str()) > 0, machines[1].user + " got a sync message while its handshake with player 4 still ran (" +
                                            early + ")");
}
inline void CheckRushedMission(const std::vector<Spawned>& m, const gamenet::Network& n) {
    CheckMission(m, n, {true, false, false, true});
}
// A member without EDF6Coop gets side packets as EDF6Coop sends them beside a split start message (it gets them
// since the fix of mission8rushed: they go to everyone). Its game must drop them and run on. (A start message that
// is split is another matter: the game without EDF6Coop cannot read one and writes past its player records, which
// is why a room of five or more needs EDF6Coop, and why [Test] SplitSyncBudget is for rooms where everyone runs it.)
inline void CheckPlainSidePackets(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckLink(machines, network, false);
    const auto& host = machines.front();
    int sent = 0;
    for (auto it = host.results.equal_range("side-packet"); it.first != it.second; ++it.first)
        sent += it.first->second.find("result 0") != std::string::npos ? 1 : 0;
    Check(sent == 5, std::to_string(sent) + " side packets went to the guest without EDF6Coop");
    Check(Result(machines.back(), "plugin").rfind("none", 0) == 0, "the guest runs the game without EDF6Coop");
}

// Player 4 has a mod's longer weapon table and two weapons past the stock one: its own machine keeps them, every
// other machine replaces them with its own weapon of that class and slot (EDF6Coop's weapon guard, weaponguard.h),
// before the game builds that soldier.
inline void CheckModWeapons(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEosAcceptedAll(network);
    for (std::size_t i = 0; i < machines.size(); ++i) {
        const auto& machine = machines[i];
        Check(Result(machine, "sync").rfind("done", 0) == 0, machine.user + " finished the sync: " + Result(machine, "sync"));
        std::string record;
        for (auto it = machine.results.equal_range("record"); it.first != it.second; ++it.first)
            if (it.first->second.rfind("3 ", 0) == 0) record = it.first->second;
        const bool own = i == 3;
        const std::string weapons = own ? "weapons=1530,1541,1552,1563,1574,1585 " : "weapons=1530,1541,1552,1563,0,0 ";
        Check(record.find(weapons) != std::string::npos,
              machine.user + (own ? " keeps its own mod weapons" : " replaced player 4's two unknown weapons") + " (" +
                  record + ")");
        const bool logged = machine.text.find("names weapon 1574 (slot 5)") != std::string::npos &&
                            machine.text.find("names weapon 1585 (slot 6)") != std::string::npos;
        Check(logged != own, machine.user + (own ? " replaced none of its own" : " logged both replacements"));
    }
}

inline void CheckBusyMission(const std::vector<Spawned>& m, const gamenet::Network& n) {
    CheckMission(m, n, {true, false, false});
    Check(m.front().results.count("shared-batch") > 0,
          "the start message shared a controller record with a background message (" + Result(m.front(), "shared-batch") + ")");
}

// W2 player sync: every machine installed its hooks on the real EDF.dll (every checked byte and slot matched), and
// every extended player record crossed the game's controller and read back exactly, with EDF6Coop's bin reader and
// with the game's own.
inline void CheckPlayerSync(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEosAcceptedAll(network);
    for (const auto& machine : machines) {
        Check(machine.text.find("PLAYER sync: hooks installed (20 vtable slots + flush interval)") != std::string::npos,
              machine.user + " installed the player sync hooks against EDF.dll");
        Check(Result(machine, "player-records") == "8 ok 0 bad",
              machine.user + " read every player record back exactly (" + Result(machine, "player-records") + ")");
    }
}

// host0...01 hosts; guest...02 and on join one after another, in that order (roles.cpp: EDF6NET_SEAT), so seat n
// is player n+1.
inline std::vector<Seat> Seats(int count, const std::string& step, const std::string& ini) {
    std::vector<Seat> seats;
    for (int i = 0; i < count; ++i) {
        char user[33];
        std::snprintf(user, sizeof(user), "%s%027d", i ? "guest" : "host0", i + 1);
        seats.push_back({user, std::string(i ? "guest-" : "host-") + step, ini});
    }
    return seats;
}

// A forwarded hit on a weak point between two machines (roles.cpp HitAuthority): the sub-hit the sender found in its copy
// crosses the game's packet controller, the owner rebuilds it with its own copy's body and the game's UfoCarrier508
// filter takes the hit; the two forged events whose sub-hit names a place where no class has a ragdoll are refused by
// the owner's gate before it reads anything there.
inline void CheckHitAuth(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    const auto& sender = machines[0];
    const auto& owner = machines[1];
    Check(Result(sender, "hit-sent") == "1 sub-hit(s), the first at +0xB60 body 2",
          "the sender found the core body in its ragdoll (+0xB60) and left the other object's body out (" +
              Result(sender, "hit-sent") + ")");
    Check(Result(sender, "hit-events-sent") == "3", "the three events went through the game's controller");
    Check(Result(owner, "hit-dealt") == "seq 1: 1 sub-hit(s), body id 4002, the weak-point filter takes it",
          "the owner rebuilt the sub-hit with its own copy's body and the game's filter took the hit (" +
              Result(owner, "hit-dealt") + ")");
    Check(owner.results.count("hit-dealt") == 1, "only the true event was dealt");
    std::vector<std::string> refused;
    for (auto it = owner.results.equal_range("hit-refused"); it.first != it.second; ++it.first)
        refused.push_back(it.first->second);
    const std::string why = "sub-hit at no known ragdoll place";  // HitRejectName(HitReject::BodyPlace)
    Check(refused.size() == 2 && refused[0] == "seq 2: " + why && refused[1] == "seq 3: " + why,
          "the sub-hits at +0x1F00 and +0x7A0 were refused for their place (" +
              (refused.empty() ? std::string("none") : refused[0]) + ")");
}

inline const std::vector<Scenario>& Scenarios() {
    static const std::vector<Scenario> all = {
        {"room", Seats(2, "room", BaseIni()), 60000, &CheckMarkedRoom},
        {"hitauth", Seats(2, "hitauth", BaseIni()), 90000, &CheckHitAuth},
        {"link", Seats(2, "link", BaseIni()), 90000, &CheckMarkedLink},
        // Two players, a test budget small enough that the second record goes beside the start message: what two
        // people testing the split by hand ran (SplitSyncBudget).
        {"mission2", Seats(2, "mission", BaseIni("[Test]\r\nSplitSyncBudget=200\r\n[Netcode]\r\nFragments=0\r\n")), 150000, &CheckSplitMission},
        // Four players: the start message fits and is the game's own.
        {"mission4", Seats(4, "mission", BaseIni()), 150000, &CheckWholeMission},
        // Eight players: their records make the start message 1132 bytes, above the 1100 it may have, so one goes
        // beside it.
        {"mission8", Seats(8, "mission", BaseIni("[Netcode]\r\nFragments=0\r\n")), 150000, &CheckSplitMission},
        // The records travel on a channel of their own, and EOS keeps no order between channels: here they come
        // 400 ms after the start message, which every guest reads first and has to wait at.
        {"mission8late", Seats(8, "mission", BaseIni("[Netcode]\r\nFragments=0\r\n")), 150000, &CheckLateRecords, {{"EDF6NET_DELAY", "77:400"}}},
        // Without the direct link's reliable layer the game's datagrams are unreliable: the network loses the first
        // start message, and the game's own resend has to bring it.
        {"mission8lossy", Seats(8, "mission", BaseIni("", false)), 150000, &CheckLossyMission, {{"EDF6NET_DROP", "900:1"}}},
        // Every frame every machine says something else too (an event message of 16 bytes), which shares the
        // controller record with the start message: the room the plugin leaves for it (kBatchedAllowance).
        {"mission8busy", Seats(8, "mission", BaseIni("[Netcode]\r\nFragments=0\r\n")), 150000, &CheckBusyMission, {{"EDF6NET_CHATTER", "16"}}},
        {"sidelink", {Seats(2, "sidelink", BaseIni()).front(), Seats(2, "sidelink", "")[1]}, 90000,
         &CheckPlainSidePackets, {{"EDF6NET_RUSH", "1"}}},
        {"mission4modweapon",
         [] {
             auto seats = Seats(4, "mission", BaseIni());
             seats[3].env = {{"EDF6NET_FIRST_WEAPON", "1530"}, {"EDF6NET_WEAPON_ROWS", "1590"}};
             return seats;
         }(),
         150000, &CheckModWeapons},
        {"mission4slowpeer",
         [] {
             auto seats = Seats(4, "mission", BaseIni());
             seats[1].env = {{"EDF6NET_DELAY_FROM", seats[3].user + ":1500"}};
             return seats;
         }(),
         150000, &CheckSlowPeerMission},
        // A mission started the moment the last player is in, while Epic takes 2.5 s to relay each member's lobby
        // attributes (the split sync marker among them) to the others.
        {"mission8rushed", Seats(8, "mission", BaseIni("[Netcode]\r\nFragments=0\r\n")), 150000, &CheckRushedMission,
         {{"EDF6NET_RUSH", "1"}, {"EDF6NET_LOBBY_DELAY", "2500"}}},
        {"playersync", Seats(2, "playersync", BaseIni()), 90000, &CheckPlayerSync},
        // Rooms past eight (docs/net-re/roomsize.md): 16 and 32 players, each record beside the start message but
        // the few that fit, every machine with every player's bytes.
        {"mission16", Seats(16, "mission", BaseIni("[Netcode]\r\nFragments=0\r\n")), 240000, &CheckSplitMission},
        {"mission32", Seats(32, "mission", BaseIni("[Netcode]\r\nFragments=0\r\n")), 400000, &CheckSplitMission},
    };
    return all;
}


// --- Netcode rewrite W1 (transport) ---

// The last line of `log` that starts with `prefix` ("" when none).
inline std::string LastLine(const std::string& log, const std::string& prefix) {
    std::string found;
    for (std::size_t at = log.find(prefix); at != std::string::npos; at = log.find(prefix, at + 1)) {
        const std::size_t end = log.find('\n', at);
        found = log.substr(at, end == std::string::npos ? std::string::npos : end - at);
    }
    return found;
}

// NetStats keeps ticking after its send loop finishes, so the last interval can contain only control traffic.
// Count state datagrams across the run rather than requiring them in that final idle interval.
inline std::size_t StateDatagrams(const std::string& log) {
    const std::string prefix = "NETCLASS datagrams: state ";
    std::size_t total = 0;
    for (std::size_t at = log.find(prefix); at != std::string::npos; at = log.find(prefix, at + prefix.size()))
        total += static_cast<std::size_t>(std::strtoull(log.c_str() + at + prefix.size(), nullptr, 10));
    return total;
}

// The kbps a PATHS line gives after `label` (e.g. "direct "), summed over every PATHS line of `log`.
inline double PathKbps(const std::string& log, const std::string& label) {
    double total = 0;
    for (std::size_t at = log.find("PATHS last "); at != std::string::npos; at = log.find("PATHS last ", at + 1)) {
        const std::size_t end = log.find('\n', at);
        const std::size_t where = log.find(label, at);
        if (where == std::string::npos || where > end) continue;
        total += std::atof(log.c_str() + where + label.size());
    }
    return total;
}

// Every "got-from <user> states=<n> events=<n> gap=<ms>" a machine reported, by sender.
struct Got {
    std::size_t states = 0, events = 0, gapMs = 0;
};
inline std::map<std::string, Got> GotFrom(const Spawned& machine) {
    std::map<std::string, Got> got;
    for (auto it = machine.results.equal_range("got-from"); it.first != it.second; ++it.first) {
        char user[64]{};
        Got g;
        if (sscanf_s(it.first->second.c_str(), "%63s states=%zu events=%zu gap=%zu", user, static_cast<unsigned>(sizeof(user)),
                       &g.states, &g.events, &g.gapMs) == 4)
            got[user] = g;
    }
    return got;
}
inline std::map<std::string, Got> SentTo(const Spawned& machine) {
    std::map<std::string, Got> sent;
    for (auto it = machine.results.equal_range("sent-to"); it.first != it.second; ++it.first) {
        char user[64]{};
        Got g;
        if (sscanf_s(it.first->second.c_str(), "%63s states=%zu events=%zu", user, static_cast<unsigned>(sizeof(user)), &g.states,
                       &g.events) == 3)
            sent[user] = g;
    }
    return sent;
}

// Every reliable record one machine sent another arrived exactly once (the game's controller and the copies the
// transport sends over a second path must not make one count twice, nor lose one), and state kept arriving.
inline void CheckEveryRecord(const std::vector<Spawned>& machines, std::size_t maxGapMs) {
    for (const auto& to : machines) {
        const auto got = GotFrom(to);
        for (const auto& from : machines) {
            if (&from == &to) continue;
            const auto sent = SentTo(from);
            const auto s = sent.find(to.user);
            const auto g = got.find(from.user);
            if (s == sent.end() || g == got.end()) {
                Check(false, from.user + " -> " + to.user + ": no counts reported");
                continue;
            }
            Check(g->second.events == s->second.events,
                  from.user + " -> " + to.user + ": " + std::to_string(g->second.events) + " of " +
                      std::to_string(s->second.events) + " reliable records, each once");
            Check(g->second.states > 0, from.user + " -> " + to.user + ": state arrived");
            Check(g->second.gapMs <= maxGapMs, from.user + " -> " + to.user + ": state never stopped for more than " +
                                                   std::to_string(maxGapMs) + " ms (longest gap " +
                                                   std::to_string(g->second.gapMs) + " ms)");
        }
    }
}

// The game's datagrams as the transport classes them (netstats role, [Netcode] StatsSeconds=1): the plaintext tap
// saw them, the per-type log names the state-like and the reliable record type, and the state datagrams (89
// bytes: nothing else is that size) went to EOS unreliably once their type was learnt.
inline void CheckNetStats(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEosAcceptedAll(network);
    for (const auto& machine : machines) {
        const std::string& log = machine.text;
        const std::string state = LastLine(log, "NETTYPE 0x02800");
        Check(!state.empty() && state.find(" 0 reliable") != std::string::npos,
              machine.user + " logs the state record type, sent unreliably (" + state + ")");
        const std::string probe = LastLine(log, "NETTYPE 0x02700");
        Check(!probe.empty() && probe.find(" 0 reliable") == std::string::npos,
              machine.user + " logs the probe record type, sent reliably (" + probe + ")");
        const std::size_t states = StateDatagrams(log);
        Check(states > 0,
              machine.user + " learnt the state type: " + std::to_string(states) + " state datagrams counted");
        Check(LastLine(log, "NETCODE features in room").find(" on: TrafficClasses,Mesh,Fragments") != std::string::npos,
              machine.user + " sees every member run the same netcode");
    }
    CheckEveryRecord(machines, 1000);
    std::vector<bool> reliable;  // the state datagrams in wire order: sent reliably?
    for (const auto& packet : Wire(network))
        if (packet.header.channel == 0 && packet.header.size == 89) reliable.push_back(packet.header.reliability != 0);
    std::size_t unreliable = 0;
    for (bool r : reliable) unreliable += r ? 0 : 1;
    std::printf("INFO: %zu state datagrams on the wire, %zu of them unreliable\n", reliable.size(), unreliable);
    Check(reliable.size() > 20 && unreliable > 0, "state datagrams crossed EOS, unreliably once learnt");
    // Before a type is learnt (StateLearner::kSamples updates in a row) its datagrams are Unknown and go reliably, as
    // before. From the period after the one it was learnt in, no datagram of the run is Unknown any more.
    for (const auto& machine : machines) {
        const std::string& log = machine.text;
        const std::size_t learnt = log.find("NETCLASS record type 0x02800 behaves as state");
        Check(learnt != std::string::npos, machine.user + " learnt that record type 0x02800 is state");
        if (learnt == std::string::npos) continue;
        std::size_t at = log.find("NETCLASS datagrams: ", learnt);
        if (at != std::string::npos) at = log.find("NETCLASS datagrams: ", at + 1);  // the period it was learnt in may straddle
        std::size_t unknownLater = 0;
        for (; at != std::string::npos; at = log.find("NETCLASS datagrams: ", at + 1)) {
            const std::size_t u = log.find(" unknown ", at);
            if (u != std::string::npos) unknownLater += std::strtoull(log.c_str() + u + 9, nullptr, 10);
        }
        Check(unknownLater == 0, machine.user + ": once learnt, every datagram has a class (" + std::to_string(unknownLater) +
                                     " unknown later)");
        // Sending stopped: the last state datagram to each member went once more, reliably (nothing replaces it).
        std::size_t trails = 0;
        for (std::size_t p = log.find("PATHS last "); p != std::string::npos; p = log.find("PATHS last ", p + 1)) {
            const std::size_t c = log.find(" last state datagrams sent again reliably", p);
            const std::size_t start = log.rfind(", ", c);
            if (c != std::string::npos && start != std::string::npos && start > p) trails += std::strtoull(log.c_str() + start + 2, nullptr, 10);
        }
        Check(trails >= 2, machine.user + ": the last state datagram to each of the others went again reliably (" +
                               std::to_string(trails) + ")");
    }
}

// One member has the traffic classes off: the room runs without them. Every state datagram goes as before this
// existed - reliably, nothing held back - while the log still names its class.
inline void CheckNetStatsMixed(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEveryRecord(machines, 1000);
    std::size_t states = 0, unreliable = 0;
    for (const auto& packet : Wire(network))
        if (packet.header.channel == 0 && packet.header.size == 89) {
            ++states;
            unreliable += packet.header.reliability == 0 ? 1 : 0;
        }
    std::printf("INFO: %zu state datagrams on the wire, %zu of them unreliable\n", states, unreliable);
    Check(states > 20 && unreliable == 0, "with one member without the classes every state datagram went reliably");
    for (const auto& machine : machines)
        Check(LastLine(machine.text, "NETCODE features in room").find(" on: TrafficClasses") == std::string::npos,
              machine.user + " does not run the classes (" + LastLine(machine.text, "NETCODE features in room") + ")");
}

// [Netcode] Mesh=0 at the joiners: the room runs without the mesh, everything between them goes through the host.
inline void CheckMeshOff(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEveryRecord(machines, 1000);
    for (std::size_t i = 1; i < machines.size(); ++i)
        Check(machines[i].text.find("linked directly") == std::string::npos, machines[i].user + " never linked directly");
    Check(PathKbps(machines.front().text, "relayed for others ") > 0, "the host relayed the joiners' traffic");
}

// A member of another netcode protocol ([Test] NetProtocol=99) is refused by the host: removed from the room, both
// logs say why, and the members that stay run the new netcode once it is gone.
inline void CheckVersionGate(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    const auto& host = machines.front();
    const auto& odd = machines.back();
    Check(host.text.find("NETCODE REFUSED " + odd.user) != std::string::npos, "the host refused the member of protocol 99");
    Check(network.lobby.count == machines.size() - 1, "it is out of the room (" + std::to_string(network.lobby.count) + ")");
    Check(odd.text.find("the room's host " + host.user + " runs netcode protocol " + std::to_string(multislot::kNetProtocol) +
                        ", this machine 99") != std::string::npos,
          "the refused member says why its netcode is off");
    for (std::size_t i = 0; i + 1 < machines.size(); ++i) {
        const std::string& log = machines[i].text;
        const std::string last = LastLine(log, "NETCODE features in room");
        Check(last.find(" on: TrafficClasses,Mesh,Fragments") != std::string::npos,
              machines[i].user + " runs the new netcode once the odd member is gone (" + last + ")");
        Check(log.find(" off: ") != std::string::npos, machines[i].user + " had it off while the odd member was in");
    }
}

// A message of 1024 loadout records' size from the host to each guest, in fragments, whole on arrival.
inline void CheckBulk(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEosAcceptedAll(network);
    const auto& host = machines.front();
    Check(Result(host, "bulk").rfind("sent", 0) == 0, "the host sent the message: " + Result(host, "bulk"));
    const std::string expected = Result(host, "bulk-fnv");
    for (std::size_t i = 1; i < machines.size(); ++i)
        Check(machines[i].text.find("NETCODE bulk message from " + host.user + ": tag 7, 146432 bytes, fnv " + expected) !=
                  std::string::npos,
              machines[i].user + " got the 146432-byte message whole");
}

// The direct link (Mode=host, joiners Mode=join to it over loopback): the joiners link to each other and their
// traffic goes directly, not through the host.
inline void CheckMesh(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEveryRecord(machines, 1000);
    for (std::size_t i = 1; i < machines.size(); ++i) {
        const std::string& log = machines[i].text;
        Check(log.find("linked directly") != std::string::npos, machines[i].user + " linked directly to another joiner");
        Check(PathKbps(log, ": direct ") > 0,
              machines[i].user + " sent game data directly (" + LastLine(log, "PATHS last ") + ")");
    }
}

// The joiners cannot reach each other: everything between them goes through the host, and nothing is lost.
inline void CheckMeshBlocked(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEveryRecord(machines, 1000);
    for (std::size_t i = 1; i < machines.size(); ++i)
        Check(machines[i].text.find("linked directly") == std::string::npos, machines[i].user + " never linked directly");
    Check(PathKbps(machines.front().text, "relayed for others ") > 0,
          "the host relayed the joiners' traffic (" + LastLine(machines.front().text, "PATHS last ") + ")");
}

// The joiners' direct link breaks for 1.5 s mid-game and comes back: state keeps arriving (the relay takes over,
// with copies while the direct link is in doubt), every reliable record arrives exactly once, copies are dropped on
// arrival, and the direct link carries again afterwards.
inline void CheckMeshFlap(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    CheckEveryRecord(machines, 1000);
    for (std::size_t i = 1; i < machines.size(); ++i) {
        const std::string& log = machines[i].text;
        Check(log.find("linked directly") != std::string::npos, machines[i].user + " linked directly");
        Check(PathKbps(log, "through the host ") > 0 && PathKbps(log, ": direct ") > 0,
              machines[i].user + " used both the relay and the direct link");
    }
    std::size_t copies = 0;
    for (std::size_t i = 1; i < machines.size(); ++i)
        for (std::size_t at = machines[i].text.find("PATHS last "); at != std::string::npos;
             at = machines[i].text.find("PATHS last ", at + 1)) {
            const std::size_t end = machines[i].text.find('\n', at);
            const std::size_t c = machines[i].text.rfind(" copies dropped on arrival", end);
            const std::size_t start = machines[i].text.rfind(", ", c);
            if (c != std::string::npos && c > at) copies += std::strtoull(machines[i].text.c_str() + start + 2, nullptr, 10);
        }
    Check(copies > 0, std::to_string(copies) + " copies (event over two paths) dropped on arrival by the joiners");
}

// A room on the direct link: the host listens on a port of this run, the joiners dial it over loopback. `extra`
// goes to every machine.
inline std::vector<Seat> DirectSeats(int count, const std::string& step, const std::string& extra, const std::string& guestExtra = "") {
    auto seats = Seats(count, step, "");
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Netcode]\r\nStatsSeconds=1\r\n";
    for (std::size_t i = 0; i < seats.size(); ++i)
        seats[i].ini = common + extra + (i ? guestExtra : "") +
                       (i ? "[DirectNet]\r\nEnabled=1\r\nMode=join\r\nHostAddress=127.0.0.1:@PORT@\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n"
                          : "[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT@\r\nUPnP=0\r\nBindPhysicalInterface=0\r\nPublicAddress=127.0.0.1:@PORT@\r\n");
    return seats;
}

// XPRESS on the game's plaintext (netcompress.h): eight players start a mission while every machine also sends a
// 16-byte event every frame (more would not fit beside the start message, kBatchedAllowance). Datagrams are packed once the room shows that everyone unpacks them, and
// the start sync and every record still arrive as sent.
inline void CheckXpressMission(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckMission(machines, network, {true, false, false, false, true});
    std::size_t packing = 0, unpacking = 0;
    for (const auto& machine : machines) {
        const std::string line = LastLine(machine.text, "NETCODE XPRESS: ");
        if (line.empty()) continue;
        packing += line.find("XPRESS: 0 datagrams packed") == std::string::npos ? 1 : 0;
        unpacking += line.find(", 0 unpacked") == std::string::npos ? 1 : 0;
    }
    Check(packing > 0 && unpacking > 0, std::to_string(packing) + " machines packed datagrams, " +
                                            std::to_string(unpacking) + " unpacked them");
    // A packed datagram keeps its class: the send finds the records of its flush by the packed size.
    for (const auto& machine : machines)
        for (std::size_t at = machine.text.find("NETCLASS datagrams: "); at != std::string::npos;
             at = machine.text.find("NETCLASS datagrams: ", at + 1)) {
            const std::size_t end = machine.text.find('\n', at);
            const std::string line = machine.text.substr(at, end - at);
            Check(line.find(", 0 without their plaintext") != std::string::npos, machine.user + ": every datagram had its plaintext (" + line + ")");
        }
}


// Epic's lobby full (EDF6NET_LOBBY_CAP=2 stands for its 64), the room larger (8): the host puts its direct-link address
// and identity on the lobby, the third player is turned away by Epic and comes in over the direct link instead, and the
// host lets it in by its own member list.
inline void CheckJoinFull(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    const auto& host = machines.front();
    const auto& late = machines.back();
    Check(network.lobby.count == 2, "Epic's lobby holds its 2 (" + std::to_string(network.lobby.count) + ")");
    Check(Result(late, "fulljoin") == "completed 0", late.user + " is in the room: " + Result(late, "fulljoin"));
    Check(late.text.find("is full") != std::string::npos && late.text.find("coming in over the direct link") != std::string::npos,
          late.user + " was turned away by Epic and came in over the direct link");
    Check(host.text.find("members outside it may come in over the direct link") != std::string::npos,
          "the host admits members beyond Epic's lobby once it is full");
    // Not on its word: its first hello is refused until it proved its EOS id over EOS itself.
    const std::size_t refused = host.text.find("refused hello for " + late.user.substr(0, 8));
    const std::size_t proved = host.text.find(late.user.substr(0, 8) + " proved its EOS id over EOS");
    Check(proved != std::string::npos && (refused == std::string::npos || refused < proved),
          "the third player came in only after proving its EOS id over EOS");
    Check(host.text.find("DIRECT client " + late.user.substr(0, 8) + " connected") != std::string::npos,
          "the host linked the third player");
    Check(host.text.find("ROOM " + late.user.substr(0, 8) + " -> JOINED for the game") != std::string::npos,
          "the host's game was told the third player joined");
    // Every game has all three in its room, in one order (the network index each adds them with), and the start
    // sync gives each of them every player's own record.
    std::string order;
    for (const auto& machine : machines) order += " " + machine.user;
    const std::string everyone = std::to_string(machines.size()) + order;
    for (std::size_t i = 0; i < machines.size(); ++i) {
        const auto& machine = machines[i];
        Check(Result(machine, "game-members") == everyone,
              machine.user + "'s game has everyone in the room in the host's order (" + Result(machine, "game-members") + ")");
        if (i + 1 < machines.size()) {
            bool told = false;
            for (auto it = machine.results.equal_range("member-status"); it.first != it.second; ++it.first)
                told = told || it.first->second == late.user + " 0";
            // Or it entered the room after the third did, with its host's member slots (eos_hooks parked entry).
            const bool enteredWith = machine.text.find("with its host's member slots") != std::string::npos;
            Check(told || enteredWith, machine.user + "'s game was told " + late.user + " joined, or entered with it");
        }
        Check(Result(machine, "sync").rfind("done", 0) == 0, machine.user + " finished the start sync: " + Result(machine, "sync"));
        Check(Result(machine, "players") == std::to_string(machines.size()),
              machine.user + " has " + std::to_string(machines.size()) + " players (has " + Result(machine, "players") + ")");
        for (std::size_t slot = 0; slot < machines.size(); ++slot) {
            const std::string expected = std::to_string(slot) + " class=" + std::to_string(slot % 4) +
                                         " marker=" + std::to_string(500 + slot) + " armor=" + std::to_string(1000 + 37 * slot);
            std::string record;
            for (auto it = machine.results.equal_range("record"); it.first != it.second; ++it.first)
                if (it.first->second.rfind(std::to_string(slot) + " ", 0) == 0) record = it.first->second;
            Check(record.rfind(expected + " ", 0) == 0,
                  machine.user + " has player " + std::to_string(slot + 1) + "'s own loadout (" + record + ")");
        }
    }
}

inline std::vector<Seat> JoinFullSeats() {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    auto seats = Seats(3, "fullroom", "");
    seats[0].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT@\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n"
                            "PublicAddress=127.0.0.1:@PORT@\r\n";
    seats[1].ini = common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    seats[2].ini = seats[1].ini;
    seats[2].role = "guest-fulljoin";
    return seats;
}


// The host's bulk of records never leaves ([Test] DropRecordsBulk=1): every guest waits for it once, then leaves the
// records out at once - not once per record (32 records would freeze a guest's frame for minutes).
inline void CheckBulkLost(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    for (std::size_t i = 1; i < machines.size(); ++i) {
        const std::string& log = machines[i].text;
        std::size_t waits = 0;
        for (std::size_t at = log.find("loadout records in bulk: still missing"); at != std::string::npos;
             at = log.find("loadout records in bulk: still missing", at + 1))
            ++waits;
        Check(waits == 1, machines[i].user + " waited for the lost bulk once (" + std::to_string(waits) + ")");
        Check(Result(machines[i], "sync").rfind("done", 0) == 0, machines[i].user + " finished the sync: " + Result(machines[i], "sync"));
        unsigned long long ms = 0;
        sscanf_s(Result(machines[i], "sync").c_str(), "done after %llu", &ms);
        Check(ms < 15000, machines[i].user + " was not held for long (" + std::to_string(ms) + " ms)");
    }
}

// Only the first fragment of the host's bulk of records ever leaves ([Test] BulkFragmentsSent=1, every resend the
// same): each guest holds the host's game packets behind the bulk (packetfit.h BulkIncoming) for at most BulkHoldMs,
// then lets the bulk go - once, not again when a resend starts it over - and every packet it held reaches its game
// in order (EOS acknowledged them; one thrown away would be gone for good).
inline std::size_t Occurrences(const std::string& text, const std::string& what) {
    std::size_t n = 0;
    for (std::size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) ++n;
    return n;
}

inline void CheckBulkCut(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckRoom(machines, network);
    Check(machines.front().text.find("resending a bulk message") != std::string::npos,
          "the host resent the bulk its guests never acknowledged");
    for (std::size_t i = 1; i < machines.size(); ++i) {
        const std::string& log = machines[i].text;
        const std::string& user = machines[i].user;
        Check(Occurrences(log, "its game packets wait behind it") == 1, user + " held the host's packets behind the bulk once");
        Check(log.find("they waited as long as the bulk takes at 32 KiB/s") != std::string::npos,
              user + " let the bulk go after BulkHoldMs");
        unsigned long long heldN = 0, deliveredN = 0;
        const std::size_t at = log.rfind("every held game packet reached the game (");
        if (at != std::string::npos)
            sscanf_s(log.c_str() + at, "every held game packet reached the game (%llu held, %llu delivered", &heldN, &deliveredN);
        Check(at != std::string::npos && heldN > 0 && heldN == deliveredN,
              user + " handed every held packet to the game (" + std::to_string(heldN) + " held, " +
                  std::to_string(deliveredN) + " delivered)");
        Check(Occurrences(log, "loadout records in bulk: still missing") == 1, user + " waited for the cut bulk once");
        Check(Result(machines[i], "sync").rfind("done", 0) == 0, user + " finished the sync: " + Result(machines[i], "sync"));
        Check(Result(machines[i], "mission") == "7 3", user + " read the host's start message (" + Result(machines[i], "mission") + ")");
    }
}

// Member slots (multislot userslots.h): Epic's lobby of 3 (EDF6NET_LOBBY_CAP stands for its 64), a room of 8. A and B
// join through Epic, D comes in over the direct link (Epic's lobby full), A leaves and X takes its place in Epic's
// lobby. The host's game gave A slot 1, D slot 3; A's slot is empty after it left and X takes it - so X, which reads
// Epic's lobby as host, B, X and D beyond it, must still have X in 1 and B in 2. Every game numbers the four the same
// way, and the start sync among them gives every machine every player's own record.
inline void CheckSlotOrder(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& a = machines[1];
    const auto& b = machines[2];
    const auto& d = machines[3];
    const auto& x = machines[4];
    Check(Result(a, "left").rfind("4 members 0", 0) == 0, a.user + " saw the room of four and left it (" + Result(a, "left") + ")");
    Check(d.text.find("coming in over the direct link") != std::string::npos, d.user + " came in over the direct link");
    // X takes A's slot 1 - unless the host's direct-link resilience still held Epic's LEFT of A (A's link not yet
    // down) when X's JOINED reached the host's game: then slot 1 was still A's there, the game gave X the next empty
    // one, 4, and every other game must follow that, not Epic's order.
    const bool leaveHeld = h.text.find("held lobby status handed to the game") != std::string::npos &&
                           Result(h, "slots") == "0:" + h.user + " 2:" + b.user + " 3:" + d.user + " 4:" + x.user;
    const std::string expected = leaveHeld ? Result(h, "slots")
                                           : "0:" + h.user + " 1:" + x.user + " 2:" + b.user + " 3:" + d.user;
    const std::vector<const Spawned*> stay = {&h, &x, &b, &d};  // in slot order
    for (const Spawned* machine : stay) {
        Check(Result(*machine, "slots") == expected,
              machine->user + "'s game numbers the members as the host's does (" + Result(*machine, "slots") + ")");
        Check(Result(*machine, "sync").rfind("done", 0) == 0, machine->user + " finished the start sync: " + Result(*machine, "sync"));
        Check(Result(*machine, "players") == "4", machine->user + " has 4 players (has " + Result(*machine, "players") + ")");
        for (std::size_t slot = 0; slot < stay.size(); ++slot) {
            const std::string want = std::to_string(slot) + " class=" + std::to_string(slot % 4) + " marker=" +
                                     std::to_string(500 + slot) + " armor=" + std::to_string(1000 + 37 * slot);
            std::string record;
            for (auto it = machine->results.equal_range("record"); it.first != it.second; ++it.first)
                if (it.first->second.rfind(std::to_string(slot) + " ", 0) == 0) record = it.first->second;
            Check(record.rfind(want + " ", 0) == 0,
                  machine->user + " has " + stay[slot]->user + "'s own loadout in slot " + std::to_string(slot) + " (" + record + ")");
        }
    }
    Check(x.text.find("with its host's member slots") != std::string::npos,
          x.user + "'s game entered the room with its host's member slots, not Epic's order");
    Check(b.text.find(x.user.substr(0, 8) + " JOINED: held back until the room's host's game has it") != std::string::npos,
          b.user + " held Epic's word of " + x.user + " back until the host's game had it");
}

inline std::vector<Seat> SlotSeats() {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    const std::string member = common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    auto seats = Seats(5, "slots", member);
    seats[0].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT@\r\nUPnP=0\r\n"
                            "BindPhysicalInterface=0\r\nPublicAddress=127.0.0.1:@PORT@\r\n";
    seats[0].role = "host-slots-host";
    seats[1].role = "guest-slots-leave";
    seats[2].role = "guest-slots-epic";
    seats[3].role = "guest-slots-direct";
    seats[4].role = "guest-slots-late";
    const std::string final = seats[0].user + "," + seats[2].user + "," + seats[3].user + "," + seats[4].user;
    for (auto& seat : seats) {
        seat.env.push_back({"EDF6NET_FINAL", final});
        seat.env.push_back({"EDF6NET_LEAVE_AT", "4"});
    }
    return seats;
}

// The room's host changes (review 3, item 1): H creates the room, A, B and C join through Epic (slots 1-3 in H's game),
// H leaves and Epic makes A the owner. A hosts a direct link too (Mode=host) and its game's slots are the room's now:
// D joins afterwards and takes the slot H left (0) in A's game, so every game must have D in 0 - none may keep holding
// D back by H's old slots, nor number it by Epic's order. Then A hosts the start sync among the four.
inline std::vector<Seat> MigrateSeats() {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    const std::string member = common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    auto seats = Seats(5, "slots", member);
    seats[0].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT@\r\nUPnP=0\r\n"
                            "BindPhysicalInterface=0\r\nPublicAddress=127.0.0.1:@PORT@\r\n";
    seats[1].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT2@\r\nUPnP=0\r\n"
                            "BindPhysicalInterface=0\r\nPublicAddress=127.0.0.1:@PORT2@\r\n";
    seats[0].role = "host-slots-hostleave";
    seats[1].role = "guest-slots-heir";
    seats[2].role = "guest-slots-epic";
    seats[3].role = "guest-slots-epic";
    seats[4].role = "guest-slots-late";
    const std::string final = seats[1].user + "," + seats[2].user + "," + seats[3].user + "," + seats[4].user;
    for (auto& seat : seats) {
        seat.env.push_back({"EDF6NET_FINAL", final});
        seat.env.push_back({"EDF6NET_LEAVE_AT", "4"});
        seat.env.push_back({"EDF6NET_LEAVE_AFTER_MS", "8000"});
    }
    return seats;
}

// Every game of `stay` (in slot order) numbers them that way (no start sync played: EDF6NET_SLOTS_ONLY).
inline void CheckSameSlotsOnly(const std::vector<const Spawned*>& stay) {
    std::string expected;
    for (std::size_t slot = 0; slot < stay.size(); ++slot)
        expected += (slot ? " " : "") + std::to_string(slot) + ":" + stay[slot]->user;
    for (const Spawned* machine : stay)
        Check(Result(*machine, "slots") == expected,
              machine->user + "'s game numbers the members " + expected + " (" + Result(*machine, "slots") + ")");
}

// Every game of `stay` (in slot order) numbers them that way, and the start sync among them gives every machine every
// player's own record.
inline void CheckSameSlots(const std::vector<const Spawned*>& stay) {
    std::string expected;
    for (std::size_t slot = 0; slot < stay.size(); ++slot)
        expected += (slot ? " " : "") + std::to_string(slot) + ":" + stay[slot]->user;
    for (const Spawned* machine : stay) {
        Check(Result(*machine, "slots") == expected,
              machine->user + "'s game numbers the members " + expected + " (" + Result(*machine, "slots") + ")");
        Check(Result(*machine, "sync").rfind("done", 0) == 0, machine->user + " finished the start sync: " + Result(*machine, "sync"));
        Check(Result(*machine, "players") == std::to_string(stay.size()),
              machine->user + " has " + std::to_string(stay.size()) + " players (has " + Result(*machine, "players") + ")");
        for (std::size_t slot = 0; slot < stay.size(); ++slot) {
            const std::string want = std::to_string(slot) + " class=" + std::to_string(slot % 4) + " marker=" +
                                     std::to_string(500 + slot) + " armor=" + std::to_string(1000 + 37 * slot);
            std::string record;
            for (auto it = machine->results.equal_range("record"); it.first != it.second; ++it.first)
                if (it.first->second.rfind(std::to_string(slot) + " ", 0) == 0) record = it.first->second;
            Check(record.rfind(want + " ", 0) == 0,
                  machine->user + " has " + stay[slot]->user + "'s own loadout in slot " + std::to_string(slot) + " (" + record + ")");
        }
    }
}

// The new host has no direct link and runs an EDF6Coop from before the room feed (review 4, item 1; [Test] RoomFeed=0):
// it never says its slots. The members that followed H's hold D's JOINED for the new host's, and when it does not come
// in time they give it to their games in the order it came - never lose it - so every game has D in H's old slot 0, as
// A's game does.
inline std::vector<Seat> MigrateNoDirectSeats() {
    auto seats = MigrateSeats();
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    seats[1].ini = common + "RoomFeed=0\r\n[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    // D's game cannot be told the room's numbering here (see the check), so there is no start sync to agree on.
    for (auto& seat : seats) seat.env.push_back({"EDF6NET_SLOTS_ONLY", "1"});
    return seats;
}

// The new host's first list reaches B before Epic's PROMOTED does (review 4, item 4): B gets PROMOTED only once it
// follows A's list with D in it (EDF6NET_PROMOTED_AFTER_SLOT), and A's list does not change after that. B must hear it
// again from A after PROMOTED and follow A's slots to the end, not wait out the new host's slots it already has.
inline std::vector<Seat> MigrateEarlyRoomSeats() {
    auto seats = MigrateSeats();
    seats[2].env.push_back({"EDF6NET_PROMOTED_AFTER_SLOT", seats[4].user});
    return seats;
}

inline void CheckSlotMigrateNoDirect(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& a = machines[1];
    const auto& d = machines[4];
    Check(Result(h, "left").rfind("4 members 0", 0) == 0, h.user + " saw the room of four and left it (" + Result(h, "left") + ")");
    Check(a.text.find(a.user.substr(0, 8) + " -> PROMOTED") != std::string::npos, a.user + " was made the room's owner");
    // A's game took D in H's old slot 0; B's and C's games, given D's held join, the same. D's own game entered without
    // slots (nobody says them in this room): it numbers the members as it reads them, as without the plugin - no game
    // can tell it otherwise here, so its numbering is not checked.
    const std::string expected = "0:" + d.user + " 1:" + a.user + " 2:" + machines[2].user + " 3:" + machines[3].user;
    for (const Spawned* machine : {&a, &machines[2], &machines[3]})
        Check(Result(*machine, "slots") == expected,
              machine->user + "'s game numbers the members " + expected + " (" + Result(*machine, "slots") + ")");
    Check(d.text.find("without member slots: its host sends them neither over EOS nor over a direct link") != std::string::npos,
          d.user + " entered once the new host turned out to say no slots at all, instead of failing its join");
    for (const Spawned* guest : {&machines[2], &machines[3]}) {
        Check(guest->text.find("held join(s) go to the game in the order they came: the room's new host did not say its "
                               "member slots in time") != std::string::npos,
              guest->user + " gave D's held join to its game once the new host's slots did not come");
        Check(guest->text.find(d.user.substr(0, 8) + " -> JOINED for the game: held back too long") != std::string::npos,
              guest->user + "'s game got D's join it had held");
    }
}

inline void CheckSlotMigrate(const std::vector<Spawned>& machines, const gamenet::Network&);

inline void CheckSlotMigrateEarlyRoom(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckSlotMigrate(machines, network);
    const auto& b = machines[2];
    Check(Result(b, "promoted-after-slot") == "released",
          b.user + " got Epic's PROMOTED only after it followed the new host's list (" + Result(b, "promoted-after-slot") + ")");
    Check(Result(b, "followsHost") == "2", b.user + " follows the new host's slots after its late PROMOTED (slot " +
                                               Result(b, "followsHost") + ")");
}

inline void CheckSlotMigrate(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& a = machines[1];
    const auto& d = machines[4];
    Check(Result(h, "left").rfind("4 members 0", 0) == 0, h.user + " saw the room of four and left it (" + Result(h, "left") + ")");
    Check(a.text.find(a.user.substr(0, 8) + " -> PROMOTED") != std::string::npos, a.user + " was made the room's owner");
    CheckSameSlots({&d, &a, &machines[2], &machines[3]});
    Check(d.text.find("with its host's member slots") != std::string::npos,
          d.user + "'s game entered the room with its new host's member slots");
}

// One member leaves and another takes its slot in the host's game (review 3, item 2): H hosts, X joins in slot 1 and
// leaves, Y comes and takes slot 1 in H's game. B gets Epic's JOINED of Y once its plugin knows Y's slot from the host,
// and Epic's LEFT of X only after it (EDF6NET_JOIN_WHEN_SLOTTED: the test makes that order, timing does not): Y must
// wait for slot 1 to be empty, not take another. C hears every join and leave 8 s late (the host's say brings X's
// departure and Y's join in one round: departure first). Every game has H 0, Y 1, B 2, C 3.
inline std::vector<Seat> ChurnSeats(bool late) {
    auto seats = SlotSeats();
    seats[1].role = "guest-slots-leave";
    seats[2].role = "guest-slots-epic";
    seats[3].role = "guest-slots-epic";
    seats[4].role = "guest-slots-late";
    const std::string final = seats[0].user + "," + seats[2].user + "," + seats[3].user + "," + seats[4].user;
    for (auto& seat : seats) {
        for (auto& variable : seat.env)
            if (variable.first == "EDF6NET_FINAL") variable.second = final;
        seat.env.push_back({"EDF6NET_LEAVE_AFTER_MS", "8000"});
    }
    if (late) {
        // The host's game hears X's LEFT only with Y's JOINED: its first list without X has Y in X's slot, so B's game
        // still has X when B learns Y's slot (the host's say of X's departure comes 5 s after that list).
        seats[0].env.push_back({"EDF6NET_STATUS_PAIR", "1"});
        seats[2].env.push_back({"EDF6NET_JOIN_WHEN_SLOTTED", "1"});
        seats[2].env.push_back({"EDF6NET_STATUS_DELAY_AFTER", "4"});
        seats[3].env.push_back({"EDF6NET_STATUS_DELAY", "0,1:8000"});
    } else {
        // The same round: the host's game hears X's LEFT only with Y's JOINED, so it frees X's slot and gives it to Y
        // in one tick and its next room message has both; the guests hear Epic's statuses long after that message, so
        // the host's say is what brings both to their games, in one round of followHost.
        seats[0].env.push_back({"EDF6NET_STATUS_PAIR", "1"});
        for (const int guest : {2, 3}) {
            seats[guest].env.push_back({"EDF6NET_STATUS_DELAY", "0,1:20000"});
            seats[guest].env.push_back({"EDF6NET_STATUS_DELAY_AFTER", "4"});
        }
    }
    return seats;
}

inline void CheckSlotChurn(const std::vector<Spawned>& machines, const gamenet::Network&, bool late) {
    const auto& h = machines[0];
    const auto& x = machines[1];
    const auto& b = machines[2];
    const auto& y = machines[4];
    Check(Result(x, "left").rfind("4 members 0", 0) == 0, x.user + " saw the room of four and left it (" + Result(x, "left") + ")");
    CheckSameSlots({&h, &y, &b, &machines[3]});
    if (late) {
        Check(b.text.find(y.user.substr(0, 8) + " JOINED: held back until its slot is empty in our game") != std::string::npos,
              b.user + " held Y back until X, whose slot it takes, had left its game");
        return;
    }
    // X's departure and Y's arrival reached each guest's game in one round of the host's say, X first.
    const std::string round = "ROOM following the host: 1 departure(s) and 1 join(s) in one round (LEFT " +
                              x.user.substr(0, 8) + ", JOINED " + y.user.substr(0, 8) + ")";
    for (const Spawned* guest : {&b, &machines[3]})
        Check(guest->text.find(round) != std::string::npos,
              guest->user + " followed X leaving and Y taking its slot in one round, the departure first");
}

// A join given up (review 4, item 5): H hosts a direct link but advertises an address nobody answers on, so G's join
// waits for H's member slots, gets nowhere and is given up (the join fails, G leaves Epic's lobby). G must forget the
// room then: it is nothing to come back into, and must not show up as REJOIN in the room list.
inline std::vector<Seat> GiveUpSeats() {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    auto seats = Seats(2, "slots", common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n");
    // A host of an EDF6Coop from before the room feed ([Test] RoomFeed=0): the direct link is its only way to say slots.
    seats[0].ini = common + "RoomCapacity=8\r\nRoomFeed=0\r\n[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT@\r\n"
                            "UPnP=0\r\nBindPhysicalInterface=0\r\nPublicAddress=127.0.0.1:9\r\n";
    seats[0].role = "host-slots-host";
    seats[1].role = "guest-slots-giveup";
    for (auto& seat : seats) {
        seat.env.push_back({"EDF6NET_FINAL", seats[0].user});
        seat.env.push_back({"EDF6NET_SLOTS_ONLY", "1"});
    }
    seats[0].env.push_back({"EDF6NET_STAY_MS", "40000"});
    return seats;
}

inline void CheckGiveUp(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& g = machines[1];
    Check(Result(g, "giveup").rfind("failed", 0) == 0, g.user + "'s join failed (" + Result(g, "giveup") + ")");
    Check(g.text.find("ROOM NOT entering room") != std::string::npos, g.user + " gave its join up, and said why");
    Check(g.text.find("its host sends them only over the direct link it hosts (an EDF6Coop from before the room feed), "
                      "and that link got nowhere") != std::string::npos,
          g.user + " said its host's version sends slots only over the direct link, which got nowhere");
    Check(g.text.find("REJOIN remembering room") != std::string::npos, g.user + " had noted the room while it waited");
    Check(g.text.find("REJOIN forgetting room") != std::string::npos && g.text.find(": the join was given up") != std::string::npos,
          g.user + " forgot the room it could not enter (no REJOIN entry for it)");
}

// --- The room feed (src/room_view.h): the host's Room message over EOS P2P, which every member has ---

// A host without a direct link (Mode=off) - the room of the player report of 2026-10-17 - in the churn of slotchurn: X
// joins in slot 1 and leaves, Y takes slot 1 in H's game, B and C hear Epic's statuses only 20 s late. The host's say
// comes over EOS alone: B and C follow X leaving and Y joining from it, and Y enters with H's slots.
inline std::vector<Seat> FeedChurnSeats() {
    auto seats = ChurnSeats(false);
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    seats[0].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    return seats;
}

inline void CheckSlotFeed(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckSlotChurn(machines, network, false);
    const auto& h = machines[0];
    const auto& y = machines[4];
    Check(h.text.find("went over EOS to") != std::string::npos, h.user + " sent its member slots over EOS");
    Check(h.text.find("DIRECT started") == std::string::npos, h.user + " hosts no direct link");
    for (const Spawned* guest : {&machines[2], &machines[3], &y})
        Check(guest->text.find("member slots of " + h.user.substr(0, 8) + " came over EOS") != std::string::npos,
              guest->user + " got the host's member slots over EOS");
    Check(y.text.find("they come over EOS)") != std::string::npos && y.text.find("with its host's member slots") != std::string::npos,
          y.user + "'s join waited for the host's slots over EOS and entered with them");
}

// The host advertises a direct link nobody can reach (slotgiveup), but sends its slots over EOS too: the guest's join
// no longer depends on the direct link and enters with them.
inline std::vector<Seat> FeedRescueSeats() {
    auto seats = GiveUpSeats();
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    seats[0].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT@\r\nUPnP=0\r\n"
                            "BindPhysicalInterface=0\r\nPublicAddress=127.0.0.1:9\r\n";
    seats[1].role = "guest-slots-rescued";
    const std::string final = seats[0].user + "," + seats[1].user;
    for (auto& seat : seats) {
        for (auto& variable : seat.env)
            if (variable.first == "EDF6NET_FINAL") variable.second = final;
        for (auto& variable : seat.env)
            if (variable.first == "EDF6NET_STAY_MS") variable.second = "3000";
    }
    return seats;
}

inline void CheckFeedRescue(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& g = machines[1];
    CheckSameSlotsOnly({&h, &g});
    Check(g.text.find("they come over EOS and the direct link)") != std::string::npos,
          g.user + "'s join waited for slots over both paths");
    Check(g.text.find("member slots of " + h.user.substr(0, 8) + " came over EOS") != std::string::npos,
          g.user + " got the host's member slots over EOS");
    Check(g.text.find("DIRECT connected to host") == std::string::npos, g.user + " never reached the host's direct link");
    Check(g.text.find("with its host's member slots") != std::string::npos && g.text.find("ROOM NOT entering") == std::string::npos,
          g.user + " entered with its host's member slots although the direct link got nowhere");
}

// A host of an EDF6Coop from before the room feed and without a direct link ([Test] RoomFeed=0, Mode=off): nobody says
// slots in its room. A guest enters at once, numbering the members as without the plugin, and says why.
inline std::vector<Seat> FeedOldHostSeats() {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    auto seats = Seats(2, "slots", common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n");
    seats[0].ini = common + "RoomCapacity=8\r\nRoomFeed=0\r\n[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\n"
                            "BindPhysicalInterface=0\r\n";
    seats[0].role = "host-slots-host";
    seats[1].role = "guest-slots-epic";
    for (auto& seat : seats) {
        seat.env.push_back({"EDF6NET_FINAL", seats[0].user + "," + seats[1].user});
        seat.env.push_back({"EDF6NET_SLOTS_ONLY", "1"});
        seat.env.push_back({"EDF6NET_STAY_MS", "3000"});
    }
    return seats;
}

inline void CheckFeedOldHost(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& g = machines[1];
    Check(Result(g, "entered") == "epic", g.user + " is in the room (" + Result(g, "entered") + ")");
    Check(g.text.find("without waiting for member slots: its host " + h.user.substr(0, 8) +
                      " says on the lobby neither that it sends them over EOS nor a direct-link address") != std::string::npos,
          g.user + " entered at once and said that its host says no slots");
    Check(g.text.find("once its host's member slots are here") == std::string::npos, g.user + "'s join did not wait");
    Check(h.text.find("went over EOS") == std::string::npos, h.user + " (an older version) sent nothing over EOS");
    CheckSameSlotsOnly({&h, &g});
}

// The host begins a new hosting session of the same room (as after starting its game again into it) whose epoch is
// lower than the first one's - what a clock set back gave when the epoch was the wall clock: the guest follows the new
// session from its first message instead of dropping every message of it.
inline std::vector<Seat> FeedSessionSeats() {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    auto seats = Seats(2, "slots", common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n");
    seats[0].ini = common + "RoomCapacity=8\r\nRoomFeedEpochs=900,100\r\nRoomFeedRestartMs=5000\r\n[DirectNet]\r\nEnabled=1\r\n"
                            "Mode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    seats[0].role = "host-slots-host";
    seats[1].role = "guest-slots-epic";
    for (auto& seat : seats) {
        seat.env.push_back({"EDF6NET_FINAL", seats[0].user + "," + seats[1].user});
        seat.env.push_back({"EDF6NET_SLOTS_ONLY", "1"});
        seat.env.push_back({"EDF6NET_STAY_MS", "9000"});
    }
    return seats;
}

inline void CheckFeedSession(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& g = machines[1];
    const std::string from = "member slots of " + h.user.substr(0, 8) + " came over EOS (message ";
    const std::size_t first = g.text.find(from), second = g.text.find(from + "1 of session 100,");
    Check(h.text.find("TEST RoomFeedRestartMs: a new hosting session of room") != std::string::npos,
          h.user + " began a second hosting session of its room");
    Check(first != std::string::npos && g.text.find("of session 900,", first) != std::string::npos,
          g.user + " followed the host's first session (900) over EOS");
    Check(second != std::string::npos && second > first,
          g.user + " then took the first message of the host's new session (100), lower as its epoch is");
    CheckSameSlotsOnly({&h, &g});
}

// A host with a direct link the guest reaches and the room feed: the same stamped slots come both ways.
inline std::vector<Seat> FeedBothSeats() {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    auto seats = Seats(3, "slots", common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n");
    seats[0].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=host\r\nListenPort=@PORT@\r\nUPnP=0\r\n"
                            "BindPhysicalInterface=0\r\nPublicAddress=127.0.0.1:@PORT@\r\n";
    seats[0].role = "host-slots-host";
    seats[1].role = "guest-slots-rescued";  // waits for the host's address on the lobby, then joins
    seats[2].role = "guest-slots-epic";
    for (auto& seat : seats) seat.env.push_back({"EDF6NET_FINAL", seats[0].user + "," + seats[1].user + "," + seats[2].user});
    return seats;
}

inline void CheckFeedBoth(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    CheckSameSlots({&h, &machines[1], &machines[2]});
    for (const Spawned* guest : {&machines[1], &machines[2]}) {
        Check(guest->text.find("member slots of " + h.user.substr(0, 8) + " came over EOS") != std::string::npos,
              guest->user + " got the host's member slots over EOS");
        Check(guest->text.find("DIRECT connected to host") != std::string::npos, guest->user + " is on the host's direct link too");
        Check(guest->text.find("with its host's member slots") != std::string::npos, guest->user + " entered with them");
    }
}

// The room's new host has no direct link but sends its slots over EOS (slotmigratenodirect with the room feed): every
// member follows A's slots from it, D enters with them, and they play the start sync.
inline std::vector<Seat> MigrateFeedSeats() {
    auto seats = MigrateSeats();
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    seats[1].ini = common + "RoomCapacity=8\r\n[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    return seats;
}

inline void CheckSlotMigrateFeed(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckSlotMigrate(machines, network);
    const auto& a = machines[1];
    Check(a.text.find("went over EOS to") != std::string::npos, a.user + ", the new host, sent its member slots over EOS");
    for (const Spawned* member : {&machines[2], &machines[3], &machines[4]})
        Check(member->text.find("member slots of " + a.user.substr(0, 8) + " came over EOS") != std::string::npos,
              member->user + " got the new host's member slots over EOS");
}

// All Forces: the player report of 2026-10-17. A guest with EDF6VehicleCrew joins a host without a direct link. With the
// room feed its world state and slots come over EOS and it enters; from a host of an older version nothing can admit it,
// and the join fails at once with a line that says the host must update.
inline std::vector<Seat> WorldFeedSeats(bool feed) {
    const std::string common = "[MultiSlot]\r\nEnabled=1\r\nEightPlayerRooms=1\r\nMaxPlayers=8\r\nCrashLog=0\r\nNetLog=1\r\n"
                               "[Update]\r\nAutoUpdate=0\r\nCheckEDF6VR=0\r\n[Test]\r\nLoopbackHosts=1\r\n";
    auto seats = Seats(2, "worldfeed", common + "[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n");
    if (!feed)
        seats[0].ini = common + "RoomFeed=0\r\n[DirectNet]\r\nEnabled=1\r\nMode=off\r\nUPnP=0\r\nBindPhysicalInterface=0\r\n";
    return seats;
}

inline void CheckWorldFeed(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    const auto& h = machines[0];
    const auto& g = machines[1];
    for (const auto& machine : machines) Check(Result(machine, "af-profile") == "loaded", machine.user + " loaded the AF test fixture");
    Check(Result(g, "world-callback") == "1 result=0 acknowledged=1",
          g.user + "'s join completed once, successfully (" + Result(g, "world-callback") + ")");
    Check(Result(h, "world-host") == "guest joined", h.user + " saw the guest in (" + Result(h, "world-host") + ")");
    Check(g.text.find("they come over EOS); All Forces also needs its host's world state") != std::string::npos,
          g.user + "'s join waited for the host's slots and world state over EOS");
    Check(g.text.find("member slots of " + h.user.substr(0, 8) + " came over EOS") != std::string::npos,
          g.user + " got them over EOS");
    Check(g.text.find("with its host's member slots") != std::string::npos, g.user + " entered with them");
    Check(network.lobby.count == 2, "both members are in the EOS lobby");
}

inline void CheckWorldFeedOld(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& g = machines[1];
    Check(Result(g, "world-callback").rfind("1 result=", 0) == 0 && Result(g, "world-callback").find("result=0") == std::string::npos,
          g.user + "'s join failed once (" + Result(g, "world-callback") + ")");
    Check(g.text.find("All Forces (EDF6VehicleCrew) admits us only on its host's world state, which did not come; its host's "
                      "EDF6Coop sends no world state at all: the host must update EDF6Coop") != std::string::npos,
          g.user + " said why: its host's EDF6Coop sends no world state");
    const unsigned long long took = std::strtoull(Result(g, "world-took").c_str(), nullptr, 10);
    Check(took < 15000, g.user + "'s join ended within the wait for a host that says nothing (" + Result(g, "world-took") + " ms)");
}

// The player report of 2026-10-24 (both joins waited 45 s and failed; the second crashed). The game asks EOS for its P2P
// interface only once its join completed (EDF.dll 12C8154, p2p::Manager::Initialize), so a parked join must not wait for
// the game to have one before the host's member slots can come in over EOS.
inline std::vector<Seat> WorldFeedLateP2PSeats() { return WorldFeedSeats(true); }

inline void CheckWorldFeedLateP2P(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    CheckWorldFeed(machines, network);
    const auto& g = machines[1];
    Check(Result(g, "game-p2p") == "taken after the join", g.user + "'s game took its P2P interface after its join");
    Check(g.text.find("EOS P2P interface taken for the room feed, before the game asked for it") != std::string::npos,
          g.user + " took the P2P interface itself while its join waited");
    std::size_t tuned = 0;
    for (std::size_t at = g.text.find("EOS packet queues in"); at != std::string::npos;
         at = g.text.find("EOS packet queues in", at + 1))
        ++tuned;
    Check(tuned == 1, g.user + " tuned its P2P interface once, not again when the game took the same one (" +
                          std::to_string(tuned) + " times)");
    const std::size_t slots = g.text.find("came over EOS"), entering = g.text.find("with its host's member slots");
    Check(slots != std::string::npos && entering != std::string::npos && slots < entering,
          g.user + "'s slots came over EOS before its join completed");
    Check(Result(g, "world-details").rfind("0", 0) == 0, g.user + "'s game could read the room it entered (" +
                                                              Result(g, "world-details") + ")");
}

// The second join of that report: the host closed its room while the guest's join waited. The join must fail (the lobby
// is gone: the game's completion would read its details, and there are none), never complete as entered.
inline std::vector<Seat> WorldFeedClosedSeats() {
    auto seats = WorldFeedSeats(true);
    seats[0].env.emplace_back("EDF6NET_HOST_SEALED", "1");
    seats[0].env.emplace_back("EDF6NET_CLOSE_AFTER_MS", "3000");
    return seats;
}

inline void CheckWorldFeedClosed(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& g = machines[1];
    for (const auto& machine : machines) Check(Result(machine, "af-profile") == "loaded", machine.user + " loaded the AF test fixture");
    Check(Result(h, "world-closed") == "while the guest's join waited 0",
          h.user + " closed its room while the guest's join waited (" + Result(h, "world-closed") + ")");
    Check(Result(g, "world-callback").rfind("1 result=", 0) == 0 && Result(g, "world-callback").find("result=0") == std::string::npos,
          g.user + "'s join failed once (" + Result(g, "world-callback") + ")");
    Check(g.results.count("world-details") == 0,
          g.user + "'s game was not sent into a room that is gone (" + Result(g, "world-details") + ")");
    Check(g.text.find("the room went while the join waited") != std::string::npos, g.user + " said why its join failed");
    Check(g.text.find("(the room is gone)") == std::string::npos, g.user + " did not enter the room that is gone");
}

// Epic closes the room while the guest's join waits for a sealed world and the host's direct link to it is up: the
// resilience hold (holdLobbyStatus: Epic closed the room but the host's link is up) must not keep a join that is not
// in the room yet waiting, nor let it complete into the closed lobby.
inline void CheckWorldAdmissionClosed(const std::vector<Spawned>& machines, const gamenet::Network&) {
    const auto& h = machines[0];
    const auto& g = machines[1];
    Check(Result(h, "world-held") == "callback pending for 2000ms after EOS join", g.user + "'s join waited for the sealed world");
    Check(Result(h, "world-closed") == "the guest's join failed",
          "Epic closed the room and " + g.user + "'s join failed (" + Result(h, "world-closed") + ")");
    Check(Result(g, "world-callback").rfind("1 result=", 0) == 0 && Result(g, "world-callback").find("result=0") == std::string::npos,
          g.user + "'s join failed once (" + Result(g, "world-callback") + ")");
    Check(g.results.count("world-details") == 0, g.user + "'s game was not sent into the closed room");
    const std::size_t linked = g.text.find("DIRECT connected to host"), closed = g.text.find("-> CLOSED");
    Check(linked != std::string::npos && closed != std::string::npos && linked < closed,
          g.user + "'s direct link to the host was up when Epic closed the room");
    Check(g.text.find("ROOM world admission waiting") != std::string::npos,
          g.user + " had the host's slots over the direct link and waited for its world");
    Check(g.text.find("Epic closed the room but the host's direct link is up: hidden from the game") == std::string::npos,
          g.user + " did not hide the closing from a join that waits");
    Check(g.text.find("the room went while the join waited") != std::string::npos, g.user + " said why its join failed");
}

// Extension ABI v3 with nothing configured (roles.cpp ExtZero): both machines' peers READY over EOS, everything arrives
// in lane order, the game's own P2P traffic unharmed.
inline void CheckExtZero(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    for (const auto& machine : machines) {
        Check(Result(machine, "ext-ready").rfind("ready path=1 ", 0) == 0,
              machine.user + "'s peer became READY over the game's EOS P2P with DirectNet off (" + Result(machine, "ext-ready") + ")");
        Check(Result(machine, "ext-received") == "reliable=64 broadcast=1 state=1 disorder=0 sent-broadcast=1 sent-state=1" ||
                  Result(machine, "ext-received") == "reliable=64 broadcast=1 state=0 disorder=0 sent-broadcast=1 sent-state=1",
              machine.user + " received the other side's 64 messages in lane order and its broadcast (" +
                  Result(machine, "ext-received") + ")");
        Check(machine.text.find("EXT REFUSED") == std::string::npos, machine.user + " was not refused by the host");
    }
    CheckEosAcceptedAll(network);
}

inline std::vector<Seat> WorldAdmissionSeats() {
    // Use the established loopback socket setup; the real EOS callback still passes through the production gate.
    auto seats = DirectSeats(2, "worldadmission", "[Test]\r\nLoopbackHosts=1\r\n");
    for (auto& seat : seats) seat.ini += "Key=world-admission-test\r\n";
    return seats;
}

inline void CheckWorldAdmission(const std::vector<Spawned>& machines, const gamenet::Network& network) {
    Check(Result(machines[0], "world-held") == "callback pending for 2000ms after EOS join",
          "EOS lobby membership did not complete the guest's join into a sealed world");
    Check(Result(machines[0], "world-released") == "one callback after lobby",
          "the verified lobby phase released exactly one completion");
    Check(Result(machines[1], "world-callback") == "1 result=0 acknowledged=1",
          "the guest's original EOS callback succeeded once and the host acknowledged it");
    const auto& log = machines[1].text;
    Check(log.find("once its host's member slots are here") != std::string::npos,
          "the production lobbyEnteredWrapper parked the guest's callback");
    Check(log.find("ROOM world admission waiting: host epoch 11 phase 3, 1 frozen participants") != std::string::npos,
          "the guest already had host slots and was blocked specifically by the sealed world authority");
    Check(log.find("with its host's member slots") != std::string::npos,
          "the production parkedEntryTick released the callback through the authenticated host room");
    Check(network.lobby.count == 2, "both members stayed in the EOS lobby");
    for (const auto& machine : machines) {
        Check(Result(machine, "af-profile") == "loaded", machine.user + " loaded the explicit AF test fixture");
        Check(machine.results.count("unimplemented-eos") == 0, machine.user + " used implemented EOS calls only");
    }
    CheckEosAcceptedAll(network);
}

inline const std::vector<Scenario>& NetScenarios() {
    static const std::vector<Scenario> all = {
        {"worldadmission", WorldAdmissionSeats(), 90000, &CheckWorldAdmission},
        {"extzero", Seats(2, "extzero", BaseIni()), 120000, &CheckExtZero},
        {"worldadmissionclosed", WorldAdmissionSeats(), 90000, &CheckWorldAdmissionClosed, {{"EDF6NET_EPIC_CLOSES", "1"}}},
        {"netstats", Seats(3, "netstats", BaseIni("[Netcode]\r\nStatsSeconds=1\r\n")), 90000, &CheckNetStats,
         {{"EDF6NET_SECONDS", "8"}}},
        {"versiongate",
         [] {
             auto seats = Seats(3, "versiongate", BaseIni());
             seats[2].ini = BaseIni("[Test]\r\nNetProtocol=99\r\n");
             return seats;
         }(),
         90000, &CheckVersionGate},
        {"bulk", Seats(3, "bulk", BaseIni("[Test]\r\nBulkEcho=1\r\n")), 90000, &CheckBulk},
        {"mesh", DirectSeats(3, "netstats", ""), 120000, &CheckMesh, {{"EDF6NET_SECONDS", "8"}}},
        {"meshblocked", DirectSeats(3, "netstats", "", "[Test]\r\nPeerBlockAfterMs=0\r\n"), 120000, &CheckMeshBlocked,
         {{"EDF6NET_SECONDS", "8"}}},
        {"meshflap", DirectSeats(3, "netstats", "", "[Test]\r\nPeerBlockAfterMs=7000\r\nPeerBlockForMs=1500\r\n"), 120000,
         &CheckMeshFlap, {{"EDF6NET_SECONDS", "10"}}},
        {"netstatsmixed",
         [] {
             auto seats = Seats(3, "netstats", BaseIni("[Netcode]\r\nStatsSeconds=1\r\n"));
             seats[2].ini = BaseIni("[Netcode]\r\nStatsSeconds=1\r\nTrafficClasses=0\r\n");
             return seats;
         }(),
         90000, &CheckNetStatsMixed, {{"EDF6NET_SECONDS", "8"}}},
        {"slotorder", SlotSeats(), 150000, &CheckSlotOrder, {{"EDF6NET_LOBBY_CAP", "3"}, {"EDF6NET_EPIC_MEMBERS", "3"}}},
        {"slotmigrate", MigrateSeats(), 180000, &CheckSlotMigrate, {{"EDF6NET_EPIC_MEMBERS", "4"}}},
        {"slotmigratenodirect", MigrateNoDirectSeats(), 200000, &CheckSlotMigrateNoDirect, {{"EDF6NET_EPIC_MEMBERS", "4"}}},
        {"slotmigrateearlyroom", MigrateEarlyRoomSeats(), 180000, &CheckSlotMigrateEarlyRoom, {{"EDF6NET_EPIC_MEMBERS", "4"}}},
        {"slotgiveup", GiveUpSeats(), 120000, &CheckGiveUp},
        {"slotfeed", FeedChurnSeats(), 150000, &CheckSlotFeed, {{"EDF6NET_EPIC_MEMBERS", "4"}}},
        {"slotfeedrescue", FeedRescueSeats(), 120000, &CheckFeedRescue},
        {"slotfeedold", FeedOldHostSeats(), 120000, &CheckFeedOldHost},
        {"slotfeedsession", FeedSessionSeats(), 120000, &CheckFeedSession},
        {"slotfeedboth", FeedBothSeats(), 150000, &CheckFeedBoth},
        {"slotmigratefeed", MigrateFeedSeats(), 180000, &CheckSlotMigrateFeed, {{"EDF6NET_EPIC_MEMBERS", "4"}}},
        {"worldfeed", WorldFeedSeats(true), 90000, &CheckWorldFeed},
        {"worldfeedold", WorldFeedSeats(false), 90000, &CheckWorldFeedOld},
        {"worldfeedlatep2p", WorldFeedLateP2PSeats(), 90000, &CheckWorldFeedLateP2P},
        {"worldfeedclosed", WorldFeedClosedSeats(), 90000, &CheckWorldFeedClosed},
        {"slotchurn", ChurnSeats(false), 150000,
         [](const std::vector<Spawned>& m, const gamenet::Network& n) { CheckSlotChurn(m, n, false); },
         {{"EDF6NET_EPIC_MEMBERS", "4"}}},
        {"slotchurnlate", ChurnSeats(true), 180000,
         [](const std::vector<Spawned>& m, const gamenet::Network& n) { CheckSlotChurn(m, n, true); },
         {{"EDF6NET_EPIC_MEMBERS", "4"}}},
        {"joinfull", JoinFullSeats(), 120000, &CheckJoinFull,
         {{"EDF6NET_LOBBY_CAP", "2"}, {"EDF6NET_EPIC_MEMBERS", "2"}, {"EDF6NET_SECONDS", "12"}}},
        {"meshoff", DirectSeats(3, "netstats", "", "Mesh=0\r\n"), 120000, &CheckMeshOff, {{"EDF6NET_SECONDS", "6"}}},
        // 32 players once the room shows that everyone reads fragments: the start message carries a bulk marker only,
        // every record goes in one bulk message.
        {"mission32bulk", Seats(32, "mission", BaseIni("[Netcode]\r\nStatsSeconds=1\r\n")), 400000,
         [](const std::vector<Spawned>& m, const gamenet::Network& n) { CheckMission(m, n, {true, false, false, false, true}); },
         {{"EDF6NET_SETTLE", "4000"}}},
        {"mission8bulklost",
         [] {
             auto seats = Seats(8, "mission", BaseIni("[Netcode]\r\nStatsSeconds=1\r\n"));
             seats[0].ini = BaseIni("[Netcode]\r\nStatsSeconds=1\r\n[Test]\r\nDropRecordsBulk=1\r\n");
             return seats;
         }(),
         150000, &CheckBulkLost, {{"EDF6NET_SETTLE", "2500"}}},
        {"mission8bulkcut",
         [] {
             auto seats = Seats(8, "mission", BaseIni("[Netcode]\r\nStatsSeconds=1\r\n"));
             seats[0].ini = BaseIni("[Netcode]\r\nStatsSeconds=1\r\n[Test]\r\nBulkFragmentsSent=1\r\n");
             return seats;
         }(),
         150000, &CheckBulkCut, {{"EDF6NET_SETTLE", "2500"}}},
        {"mission8xpress", Seats(8, "mission", BaseIni("[Netcode]\r\nStatsSeconds=1\r\n")), 150000,
         &CheckXpressMission, {{"EDF6NET_CHATTER", "16"}, {"EDF6NET_SETTLE", "2500"}}},
    };
    return all;
}

inline const Scenario* FindScenario(const std::string& name) {
    for (const auto& scenario : Scenarios())
        if (scenario.name == name) return &scenario;
    for (const auto& scenario : NetScenarios())
        if (scenario.name == name) return &scenario;
    return nullptr;
}
