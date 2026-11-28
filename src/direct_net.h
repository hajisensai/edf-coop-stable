// Direct UDP transport between EDF6 players, used instead of EOS P2P for peers that run the plugin.
//
// The host listens on a public UDP port; every joining player opens one link to the host, so only the host
// needs a reachable address (public IPv4 + port forward/UPnP, or public IPv6). Two joining players also link to
// each other (protocol 7, DirectOptions::mesh): when one has game data for the other, it asks the host where the
// other is (PeerQuery); the host tells both where the other one is as it sees them (PeerInfo), the one with the
// lower EOS id dials the other's address while the other opens its NAT towards it (Punch), and the two shake
// hands as a joiner and a host do (each proves the identity it published in the room). Until that link is up,
// and whenever it fails, their packets go through the host as before.
//
// Paths between two joiners (multipath): the direct link, the relay through the host, and EOS (whatever the
// direct link does not take falls back to it in eos_hooks.cpp). Every link measures itself with what it carries
// anyway - its pings (see pingIntervalFor: often while it carries game data, less often the more links there
// are), their answers (round trip, loss) - and its RateController (congestion.h) turns that into a budget. Which
// path carries a datagram depends on its class (netclass.h):
//   State    the best path only, never resent: the direct link while it is healthy(), otherwise the relay. A
//            state datagram over the path's budget is dropped (the next replaces it). While the direct link is
//            congested() state goes through the relay.
//   Event,   the direct link and the relay at once, untracked (the game resends them, and the receiver takes the
//   Control  first copy: DuplicateFilter in eos_hooks.cpp). With one path, eos_hooks sends the second copy over EOS.
//   Unknown  the best path, repaired until ReliableSender::kExpireMs as before this classification existed.
// A direct link that went unhealthy is used again once it has been healthy for kPathRecoverMs; the relay carried
// everything meanwhile, so the switch loses nothing.
#pragma once
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "auth.h"
#include "list_pages.h"
#include "congestion.h"
#include "reliable.h"
#include "wire.h"
#include "extension_api.h"

namespace dn {

enum class Mode { Off, Host, Join };

struct DirectOptions {
    Mode mode = Mode::Off;
    uint16_t listenPort = 27015;  // host: UDP port to listen on; join: local port (0 = any)
    std::string hostAddress;      // join: "1.2.3.4:27015", "[2408::1]:27015" or "name.ddns.net:27015"
    // join: hostAddress was advertised by a room host (AutoJoin), not typed in by this player. Then it
    // must name a real remote machine: loopback, unspecified, multicast, broadcast and link-local
    // targets are refused, also after DNS, so a host cannot aim its joiners at themselves or others.
    bool advertisedHost = false;
    std::string key;              // optional shared secret; must be identical for everyone
    // Proves our EOS id: a joiner's to the host (see setMemberIdentities), a host's to its joiners (see
    // setRoomOwner). null: processIdentity(), the one this process publishes in the room.
    std::shared_ptr<const Identity> identity;
    // join: the room owner's EOS id and the identity commitment it published; setRoomOwner() replaces
    // them.
    std::string roomOwner;
    std::string roomOwnerIdentity;
    // host: the room members' published identity commitments (EOS id -> Identity::commitment()) to
    // start with; setMemberIdentities() replaces them.
    std::map<std::string, std::string> memberIds;
    uint32_t ifIndexV4 = 0;       // IP_UNICAST_IF: force egress through this adapter (0 = OS routing)
    uint32_t ifIndexV6 = 0;
    // A link closes when nothing authentic arrived from the peer for this long ("silent").
    uint32_t linkTimeoutMs = 60000;
    // ...or when a packet the game sent reliably has been unacknowledged this long while the peer is
    // still heard ("stalled"). Kept short on purpose: while game data is stuck in a stalled link the
    // other players may be waiting for it at a sync point. Unreliable game packets never stall a link:
    // they are given up after ReliableSender::kExpireMs.
    uint32_t stallTimeoutMs = 60000;
    uint32_t pingIntervalMs = 1000;
    // host: the member list sent to joiners names only clients heard from within this long, so every
    // joiner learns within seconds (not after linkTimeoutMs) that a member's link went quiet.
    uint32_t rosterFreshMs = 10000;
    // EDF6 sends all game data UnreliableUnordered, also data whose loss breaks the game. Carrying it
    // with a sequence number repairs loss (delivered at most once, possibly reordered: a pattern the
    // unreliable transport can produce anyway, so the game handles it) until ReliableSender::kExpireMs;
    // a packet the network still has not let through by then is given up, as EOS would have lost it.
    bool upgradeUnreliable = true;
    // Retransmission allowance shared with other links; null: the one of this process.
    std::shared_ptr<RetransmitBudget> retransmitBudget;
    double testDropRate = 0.0;  // tests only: drop this fraction of outgoing datagrams
    // Tests only: an uplink of this many bytes per second (0 = unlimited) with a 100 ms queue; what does
    // not fit is dropped, as a full router queue does.
    uint64_t testUplinkBytesPerSecond = 0;
    // Tests only ([Test] BindLoopback): the socket is bound to a loopback address of one family instead of every
    // address of the machine (V4: 127.0.0.1 only, V6: ::1 only, no IPv4 then). Nothing outside this machine can reach
    // it, so Windows Defender Firewall has nothing to ask about (it asks the first time a program listens on an address
    // others can reach). Off in the game.
    enum class Loopback : uint8_t { Off, V4, V6 };
    Loopback testBindLoopback = Loopback::Off;
    // join: link to the room's other joiners directly (protocol 7), the host relaying only what that cannot carry.
    bool mesh = true;
    // host: what the host forwards between joiners comes out of its own uplink. State datagrams relayed beyond
    // this many bytes a second are dropped (the next one replaces them); events and the rest always go.
    uint64_t relayBytesPerSecond = 2u << 20;
    // A state datagram over the path's budget (linkBudget) is dropped instead of sent into a queue.
    bool shedState = true;
    // Our netcode protocol and features for our hellos, and whether a host refuses another protocol (setNetcode).
    uint32_t netProtocol = 0, netCaps = 0;
    bool refuseOtherProtocols = false;
};

// The paths a datagram can take to another member (see the file comment).
enum class Path : uint8_t { None, Direct, Relay };
const char* pathName(Path p);

// What one send did: whether the direct transport took it, and over how many paths a copy left (0: dropped
// as intended - a state datagram over its path's budget).
struct SendReport {
    bool sent = false;
    int paths = 0;
};

// UDP payload bytes on our socket since the last takeWireTraffic(), retransmits and pings included.
struct WireTraffic {
    uint64_t out = 0;
    uint64_t in = 0;
    uint64_t relayed = 0;  // host: game data forwarded from one client to another
    // Game data bytes we sent, by path: over a link to the member itself (a joiner's to the host included),
    // and through the host for another member.
    uint64_t direct = 0;
    uint64_t viaRelay = 0;
    uint64_t stateShed = 0;  // state datagrams dropped for the path's budget (count)
    uint64_t relayShed = 0;  // host: state datagrams of others not relayed for the relay budget (count)
};

struct Delivered {
    std::string src;
    std::string socketName;
    uint8_t channel = 0;
    std::vector<uint8_t> data;
    uint8_t cls = 0;  // TrafficClass it was sent as: a classified datagram may come over two paths (a copy)
    // Extension inbox only: a state message (extension ABI v2 sendState) and its key.
    bool state = false;
    uint32_t key = 0;
};

class DirectNet {
public:
    DirectNet() = default;
    ~DirectNet();
    DirectNet(const DirectNet&) = delete;
    DirectNet& operator=(const DirectNet&) = delete;

    bool start(const DirectOptions& options);
    void stop();
    bool running() const { return running_; }
    uint16_t boundPort() const { return boundPort_; }

    // The local EOS ProductUserId as a string. Joining players say hello once it is known.
    void setLocalUser(const std::string& puid);
    // host: who may connect. A hello claiming EOS id X is accepted only when it is signed by the
    // identity whose commitment X published in the room (EOS id -> commitment): only X itself can set
    // X's lobby member attributes. Members that published none (vanilla players, plugin 0.3.6 and
    // older) can never be claimed; their traffic stays on EOS.
    void setMemberIdentities(std::map<std::string, std::string> commitments);
    // join: which host to accept. A welcome counts only when it comes from the room owner `puid`,
    // signed by the identity whose commitment it published in the room: the address we dial was
    // advertised by the room (or typed in), which proves nothing about who answers on it.
    void setRoomOwner(const std::string& puid, const std::string& commitment);
    // True when packets to `remote` can go over the direct transport right now.
    bool canRoute(const std::string& remote);
    // Sends a game packet over the direct transport. Returns false when `remote` is not routable.
    bool send(const std::string& remote, const std::string& socketName, uint8_t channel, uint8_t reliability,
              const uint8_t* data, size_t size);
    // The same, for a datagram of class `cls` (netclass.h TrafficClass): over the path(s) its class takes.
    SendReport sendClassified(const std::string& remote, const std::string& socketName, uint8_t channel,
                              uint8_t reliability, const uint8_t* data, size_t size, uint8_t cls);
    // Bytes per second the path a state datagram to `remote` takes now carries (its congestion controller); 0 when
    // `remote` is not routable.
    uint32_t linkBudget(const std::string& remote);
    // The path a state datagram to `remote` takes now.
    Path pathTo(const std::string& remote);
    // join: whether a direct link to the joiner `remote` is up (not through the host).
    bool peerLinked(const std::string& remote);
    // Tests only: every datagram to and from member `puid` over a link of our own to it (not through the host) is
    // lost, as when the NAT between two joiners stops letting it through.
    void setTestBlockPeer(const std::string& puid, bool blocked);
    // Tests only: the same for every joiner, from `afterMs` from now for `forMs` (UINT64_MAX: for good).
    void setTestBlockPeers(uint64_t afterMs, uint64_t forMs);
    // [Netcode] Mesh (and whether the room runs it) and ShedState, after start: DirectOptions::mesh / shedState.
    void setMesh(bool on);
    // Our netcode protocol and features, said in every hello; a host refuses a hello of another protocol when
    // `refuseOthers` (multislot netfeature.h RejectMismatched). 0: nothing said, nothing checked.
    void setNetcode(uint32_t protocol, uint32_t caps, bool refuseOthers);
    // host: members beyond Epic's lobby (rooms above its 64). Only while `lobbyFull` (Epic's lobby holds all it can
    // and the room holds more) does a hello of an EOS id Epic does not list count at all, and then only from an id
    // that is not a lobby member (`lobby`: every EOS id Epic lists now, with or without the plugin), was not removed
    // from this room (`banned`), and proved over EOS itself that it holds the key its hello brings (proveEosIdentity).
    // An EOS id cannot be proven by a key it signs itself; EOS's P2P layer authenticates the sender of every packet
    // (the ProductUserId a packet arrives from is the one Epic signed in), so a proof that arrives over EOS P2P from
    // that id, naming the key's commitment, binds the key to the id. A newer proof rebinds it (a new process, a new key).
    void setUnlistedPolicy(bool lobbyFull, std::set<std::string> lobby, std::set<std::string> banned);
    // host: an EOS P2P packet from `puid` named `commitment` as its direct-link key (eos_hooks.cpp reads it).
    void proveEosIdentity(const std::string& puid, const std::string& commitment);
    // host: the EOS ids that said hello without a proof yet: eos_hooks.cpp accepts their EOS connection on the proof
    // socket so that the proof can arrive. Taken (cleared) by the call.
    std::vector<std::string> takeProofRequests();
    // host: the netcode protocol and features each linked client said in its hello.
    struct MemberNetcode {
        uint32_t protocol = 0;
        uint32_t caps = 0;
    };
    std::map<std::string, MemberNetcode> clientNetcode();
    void setShedState(bool on);
    bool mesh();
    // host: asked before a joiner's state datagram is relayed to another (observer = the receiver, subject = the
    // sender); false drops it (interest management: the next one replaces it). Null: always relayed.
    using RelayStateFilter = bool (*)(const std::string& observer, const std::string& subject, uint32_t bytes, uint32_t budget,
                                      uint64_t nowMs);
    void setRelayStateFilter(RelayStateFilter filter) { relayFilter_ = filter; }
    // Pops the next packet for the local player; `channel` filters like EOS RequestedChannel.
    bool pop(const uint8_t* channel, uint32_t maxSize, Delivered& out);

    // Dedicated extension inbox: never visible through the game's pop(), including
    // wildcard channel reads. Room facts are refreshed on the EOS tick only.
    static constexpr const char* kExtensionSocket = "EDF6CoopExt1";
    static constexpr uint8_t kExtensionChannel = 0xAF;
    // A state message's payload on the wire: u32 key, u64 sender sequence, then the extension's bytes.
    static constexpr size_t kExtensionStateHeader = 12;
    // Data in the extension namespace that carries a sequence number belongs to the link's extension ordered
    // domain (Link::xtx / xrx), never to the game's: both ends decide it from the same fields.
    static bool extensionOrdered(const DataMsg& msg) {
        return msg.seq != 0 && msg.socketName == kExtensionSocket && msg.channel == kExtensionChannel;
    }
    void setExtensionRoom(std::string room, std::string host, std::vector<std::string> members, uint64_t worldEpoch = 1);
    void clearExtensionRoom();
    bool extensionParticipant(const std::string& peer);
    void extensionSnapshot(EDF6CoopSnapshot& out);
    bool extensionPeer(uint64_t generation, uint32_t index, EDF6CoopPeer& out);
    bool extensionSend(uint64_t generation, const std::string& peer, const uint8_t* data, uint32_t bytes);
    uint32_t extensionTrySend(uint64_t generation, const std::string& peer, const uint8_t* data, uint32_t bytes,
                              uint32_t pendingBytesLimit, uint32_t pendingPacketsLimit);
    // Latest-only state (extension ABI v2 sendState): unsequenced on the link, never retransmitted.
    bool extensionSendState(uint64_t generation, const std::string& peer, uint32_t key, const uint8_t* data,
                            uint32_t bytes);
    // `peerIndex`: the sender's index in this generation's peer list.
    bool extensionPoll(uint64_t generation, uint32_t capacity, Delivered& out, uint32_t* peerIndex = nullptr);
    // One lock and one refresh for a frame's worth of queued messages (EDF6CoopPollExtensionBatch).
    // False: unavailable or another generation. Otherwise `count` messages, possibly zero.
    bool extensionPollBatch(uint64_t generation, EDF6CoopExtensionMessage* messages, uint32_t maxMessages,
                            uint8_t* buffer, uint32_t bufferBytes, uint32_t& count);

    // True when a game packet from `remote` arrived over the direct link within `windowMs`.
    bool heardFromRecently(const std::string& remote, uint64_t windowMs);
    // True when the direct link that carries `remote`'s traffic answered within `windowMs` (links
    // ping every second, in menus too). A joiner reaches other members through the host, which drops
    // them from its roster once their own link to it times out.
    bool linkAlive(const std::string& remote, uint64_t windowMs);
    // Which link carries `remote`'s traffic: a new number for every link that comes up (a player that
    // reconnects gets a new one), 0 while none is up.
    uint64_t linkId(const std::string& remote);
    // True when any of our direct links answered within `windowMs`.
    bool anyLinkAlive(uint64_t windowMs);
    // Direct links belong to the room we are in. Inactive (not in a room): every link is closed with a
    // BYE, a host welcomes nobody and a joiner dials nobody, so a player back at the title screen whose
    // plugin still runs cannot look like someone still playing. Active by default.
    void setActive(bool active);

    std::vector<std::string> directMembers();
    // host: who our game has in the room (us included), sent to every joiner with the roster.
    void setRoomMembers(std::vector<std::string> members);
    // join: who the host's game has in the room, as last heard; `version` goes up whenever it changes.
    // Empty until the host first said (a host of protocol 6 says it right after welcoming us).
    // `from`: the host that sent it.
    std::vector<std::string> hostRoom(uint64_t* version, std::string* from = nullptr);
    std::string statusLine();
    WireTraffic takeWireTraffic();
    // Link datagrams dropped since start because they failed authentication: a bad tag (forged,
    // modified, or of an earlier session), or a counter already seen (replayed).
    uint64_t rejectedPackets() const { return rejected_; }
    // Datagrams the socket refused to send since start (its buffer full, or no route).
    uint64_t sendFailures() const { return sendFailures_; }

    // Tests only: silently drop every outgoing datagram (simulates a total network outage).
    void setTestBlackhole(bool on) { testBlackhole_ = on; }

private:
    friend struct ExtensionTransportTestAccess;
    struct Link {
        sockaddr_storage addr{};
        int addrLen = 0;
        std::string puid;
        std::string identityCommitment; // authenticated handshake identity, for extension revalidation
        uint32_t peerNonce = 0;
        uint64_t session = 0;  // host: the client's HelloMsg::session
        uint32_t epoch = 0;  // linkEpoch(client nonce, host nonce)
        // A joiner's link is up once the host's welcome verified. A host's link is up once the client
        // sent a datagram with the link keys (proof it got the welcome): until then data sent to it
        // would be dropped unread.
        bool up = false;
        bool peer = false;  // a link between two joiners (mesh), not to or from the host
        uint64_t id = 0;  // linkId(): set when it comes up
        uint64_t lastRecvMs = 0;
        uint64_t lastPingMs = 0;
        uint32_t rttMs = 0;
        ReliableSender tx;
        ReliableReceiver rx;
        // The extension ordered domain (protocol 8): its own sequence space, acknowledgements (ExtAck) and
        // in-order delivery, so extension messages never wait behind a lost game packet and game packets never
        // wait behind them. Nothing in it expires: an unacknowledged one stalls the link as a reliable game
        // packet does.
        ReliableSender xtx;
        ReliableReceiver xrx;
        LinkMac txMac, rxMac;  // our direction's key, the peer's
        uint64_t txCounter = 0;
        ReplayWindow replay;
        uint64_t rosterCounter = 0;  // joiner: counter of the newest member list applied
        uint64_t roomCounter = 0;    // joiner: counter of the newest room list applied
        PublicKey peerEcdh{};  // host: the client's ECDH key of this session
        WelcomeMsg welcome;  // host: what we answer this session's hellos with (signed on demand)
        std::vector<uint8_t> welcomeDatagram;  // ...and its last encoding, reused while the roster stays
        // Path measurements (see the file comment).
        RateController cc;
        double loss = 0.0;            // share of pings lost, smoothed
        uint64_t pingOutMs = 0;       // the ping still unanswered (its time), 0: none
        uint64_t lastDataMs = 0;      // game data sent or received over it
        uint64_t healthySinceMs = 0;  // healthy without a break since (0: not healthy)
        double stateTokens = 0.0;     // state bytes it may send now (its budget, 250 ms worth at most)
        uint64_t stateTokensMs = 0;
    };

    // A handshake we make with another joiner (mesh): we dial its address as a joiner dials the host.
    struct Dial {
        sockaddr_storage addr{};
        int addrLen = 0;
        uint32_t nonce = 0;
        uint64_t session = 0;
        std::shared_ptr<EcdhKey> ecdh;
        std::optional<Cookie> cookie;
        uint64_t startMs = 0, lastHelloMs = 0;
        std::optional<Link> link;
    };
    // Asking the host to introduce another joiner (PeerQuery), per joiner.
    struct Intro {
        uint64_t lastQueryMs = 0;
        uint32_t failures = 0;      // introductions in a row that gave no link
        uint64_t retryAfterMs = 0;  // after kIntroFailures of them, not before this
    };
    // A member list (Roster or Room) arriving in pages.
    using Pages = ListPages;

    // A link that carries game packets now: up, and not being closed for an unacknowledged backlog.
    static bool usable(const Link& link) { return link.up && !link.tx.overloaded() && !link.xtx.overloaded(); }
    // Usable, heard lately, losing few pings and not congested (see the file comment).
    bool healthy(const Link& link, uint64_t now) const;
    bool congested(const Link& link) const;
    bool sendExtensionDataLocked(Link& link, DataMsg msg, uint64_t now);
    uint32_t admitExtensionDataLocked(Link& link, DataMsg msg, uint64_t now, uint32_t bytesLimit,
                                     uint32_t packetsLimit, bool failClosed);
    uint32_t extensionSendWithLimits(uint64_t generation, const std::string& peer, const uint8_t* data,
                                    uint32_t bytes, uint32_t bytesLimit, uint32_t packetsLimit, bool failClosed);
    uint64_t pingIntervalFor(const Link& link, uint64_t now) const;
    // join: our own link to joiner `remote` (either direction of the handshake), when it is up.
    Link* peerLink(const std::string& remote);
    // The link a datagram of `cls` to `remote` takes first, and the second one for Event/Control (null: none).
    struct Route {
        Link* first = nullptr;
        Link* second = nullptr;
        Path path = Path::None;
    };
    Route routeFor(const std::string& remote, uint8_t cls, uint64_t now);
    bool takeStateBudget(Link& link, size_t bytes, uint64_t now);
    // host: takes `bytes` of the relay budget (DirectOptions::relayBytesPerSecond); false when it is used up.
    bool takeRelayBudget(size_t bytes, uint64_t now);
    void wantPeer(const std::string& remote, uint64_t now);
    void onPeerQuery(Link& from, const std::string& wanted, uint64_t now);
    void onPeerInfo(const PeerMsg& info, uint64_t now);
    void onPeerHello(const HelloMsg& h, const sockaddr_storage& from, int fromLen, uint64_t now);
    void onPeerWelcome(const std::string& puid, Dial& dial, const WelcomeMsg& w, uint64_t now);
    void sendPeerHello(const std::string& puid, Dial& dial, uint64_t now);
    void tickPeers(uint64_t now);
    void dropPeer(const std::string& puid, const char* why);
    // Takes a page of a member list; true (and the list in `out`) once every page of a newer version is in.
    bool applyPage(Pages& pages, uint32_t version, uint16_t total, uint16_t offset, const std::vector<std::string>& entries,
                   std::vector<std::string>& out);
    void sendListPages(Link& link, MsgType type, const std::vector<std::string>& list, uint32_t version);
    void measure(Link& link, uint64_t now);
    bool blockedPeer(const std::string& puid) const;
    void run();
    // A received datagram: its bytes (a link message's tag is checked against them) and decoding.
    struct Received {
        const uint8_t* data;
        size_t size;
        const Message& msg;
    };

    // A datagram for one of our joiner-to-joiner links; false when it is for none of them.
    bool onPeerDatagram(const Received& r, const sockaddr_storage& from, int fromLen, uint64_t now);
    void processDatagram(const uint8_t* data, size_t size, const sockaddr_storage& from, int fromLen, uint64_t now);
    void onHostDatagram(const Received& r, const sockaddr_storage& from, int fromLen, uint64_t now);
    void onHostHello(const HelloMsg& h, const sockaddr_storage& from, int fromLen, uint64_t now);
    bool openHostLink(Link& link, const HelloMsg& h);
    void sendWelcome(Link& link, const sockaddr_storage& to, int toLen);
    std::optional<Cookie> cookieFor(const HelloMsg& h, const sockaddr_storage& from, int fromLen, uint64_t bucket);
    const char* identityRefusal(const HelloMsg& h);
    const char* welcomeRefusal(const WelcomeMsg& w);
    void sendHello(uint64_t now);
    void newLocalSession();
    void onClientDatagram(const Received& r, const sockaddr_storage& from, int fromLen, uint64_t now);
    void onClientWelcome(const WelcomeMsg& w, const sockaddr_storage& from, int fromLen, uint64_t now);
    void dropHostLink(const char* why);
    const char* linkRefusal(Link& link, const Received& r);
    bool authentic(Link& link, const Received& r, const sockaddr_storage& from, int fromLen);
    void onLinkCommon(Link& link, const Message& m, uint64_t now);
    void routeData(DataMsg msg);
    void deliverLocal(DataMsg msg);
    void sendData(Link& link, DataMsg msg, uint64_t now);
    void sendMsg(const Message& m, const sockaddr_storage& to, int toLen);
    void sendLink(Link& link, Message m);
    bool sendSealed(Link& link, std::vector<uint8_t>& dg);
    void sendBye();
    bool sendRaw(const std::vector<uint8_t>& dg, const sockaddr_storage& to, int toLen);
    void tick(uint64_t now);
    void broadcastRoster();
    void sendRoom(Link& link);
    void rosterChanged();
    std::vector<std::string> rosterLocked() const;
    Link* hostClientByAddr(const sockaddr_storage& addr, int len);
    bool resolveHost();
    bool openSocket(int family, uint16_t port);

    DirectOptions opt_;
    SOCKET sock_ = INVALID_SOCKET;
    int family_ = AF_INET6;
    uint16_t boundPort_ = 0;
    std::atomic<bool> running_{false};
    std::atomic<bool> testBlackhole_{false};
    std::atomic<bool> testDropAcks_{false}; // tests: data/application replies still travel
    std::atomic<uint64_t> wireOut_{0}, wireIn_{0}, relayed_{0}, rejected_{0}, sendFailures_{0};
    std::atomic<uint64_t> directOut_{0}, viaRelayOut_{0}, stateShed_{0}, relayShed_{0};
    std::shared_ptr<RetransmitBudget> retransmitBudget_;
    double testUplinkTokens_ = 0;  // bytes, see DirectOptions::testUplinkBytesPerSecond
    uint64_t testUplinkMs_ = 0;
    std::thread thread_;
    std::mutex mu_;

    std::string localPuid_;
    uint32_t localNonce_ = 0;
    std::shared_ptr<const Identity> identity_;
    std::deque<Delivered> inbox_;
    std::deque<Delivered> extensionInbox_;
    size_t extensionReliableQueued_ = 0;  // reliable messages in extensionInbox_ (what kInboxMessages bounds)
    // An unread state message per (sender, key), in extensionInbox_ (deque elements keep their address while
    // others are pushed at the back or popped at the front), and the newest sequence taken per (sender, key).
    std::map<std::pair<std::string, uint32_t>, Delivered*> extensionStateQueued_;
    std::map<std::pair<std::string, uint32_t>, uint64_t> extensionStateSeen_;
    uint64_t extensionStateSeq_ = 0;  // the last sequence our state messages carried (see extensionSendState)
    void popExtensionFrontLocked();
    std::string extensionRoom_, extensionHost_;
    std::vector<std::string> extensionMembers_, extensionPeers_;
    std::vector<uint64_t> extensionLinks_;
    uint64_t extensionGeneration_ = 0, extensionUpdatedMs_ = 0;
    uint64_t extensionWorldEpoch_ = 0;
    // A backlog/inbox overflow: the generation is renewed at once; readiness returns only after the
    // participant links drain to half the ceiling (extensionDrainedLocked). Never latched for the room.
    bool extensionReady_ = false, extensionFault_ = false;
    uint64_t extensionFaults_ = 0;
    uint64_t extensionFaultLogMs_ = 0, extensionFaultsUnlogged_ = 0; // one fault line per 10 s at most
    void faultExtensionLocked(const char* why);
    bool extensionDrainedLocked() const;
    void resetExtensionLocked();
    bool refreshExtensionLocked();
    bool extensionPacket(const DataMsg& msg);
    std::map<std::string, uint64_t> lastDataMs_;  // per source: last game packet received

    // Host mode.
    std::map<std::string, Link> clients_;
    std::string cookieSecret_;  // random per instance: cookies need no state and cannot be forged
    std::map<std::string, std::string> memberIds_;  // see setMemberIdentities
    struct Seen {
        std::string commitment;
        uint64_t session = 0;
    };
    std::map<std::string, Seen> seen_;  // newest session accepted per member: older hellos are replays
    uint64_t lastRosterMs_ = 0;
    std::vector<std::string> lastRoster_;  // what the clients were last told
    bool active_ = true;
    uint64_t rosterBurstUntilMs_ = 0;
    std::vector<std::string> roomMembers_;  // see setRoomMembers
    bool roomSet_ = false;
    uint32_t rosterVersion_ = 0, roomVersion_ = 0;  // bumped when the list sent changes (its pages carry it)
    double relayTokens_ = 0.0;  // state bytes we may relay now (relayBytesPerSecond)
    uint64_t relayTokensMs_ = 0;
    std::map<std::pair<std::string, std::string>, uint64_t> introduced_;  // pair -> last PeerInfo sent

    // Join mode.
    std::optional<Link> hostLink_;
    uint64_t localSession_ = 0;  // HelloMsg::session of our current session
    std::unique_ptr<EcdhKey> localEcdh_;  // our ECDH key of the current session
    std::optional<Cookie> cookie_;  // the host's cookie for our current session
    std::string roomOwner_, roomOwnerId_;  // see setRoomOwner
    std::vector<std::string> roster_;
    std::vector<std::string> hostRoom_;  // see hostRoom
    uint64_t hostRoomVersion_ = 0;
    std::string hostRoomFrom_;  // whose hostRoom_ is
    Pages rosterPages_, roomPages_;
    // Mesh: links other joiners dialled (we answered as a host does), our dials to them, introductions.
    std::map<std::string, Link> peerLinks_;
    std::map<std::string, Seen> peerSeen_;
    std::map<std::string, Dial> dials_;
    std::map<std::string, Intro> intros_;
    std::map<std::string, bool> testBlocked_;
    uint64_t testBlockFromMs_ = 0, testBlockToMs_ = 0;  // setTestBlockPeers, on nowMs()
    std::atomic<RelayStateFilter> relayFilter_{nullptr};
    uint32_t netProtocol_ = 0, netCaps_ = 0;
    bool refuseOtherProtocols_ = false;
    bool lobbyFull_ = false;
    std::set<std::string> lobbyIds_, bannedIds_;
    std::map<std::string, std::string> provenIds_;  // host: EOS id -> commitment proven over EOS (bounded)
    std::deque<std::string> provenOrder_;           // oldest first, for the bound
    std::set<std::string> proofRequests_;
    std::map<std::string, MemberNetcode> clientNetcode_;  // host: as said in each client's hello

    std::atomic<uint64_t> relayFiltered_{0};
    uint64_t linkIds_ = 0;  // the last Link::id handed out
    sockaddr_storage hostAddr_{};  // where we send: the address we dialled
    int hostAddrLen_ = 0;
    sockaddr_storage hostReplyAddr_{};  // where the host's Welcome came from (may differ, see onClientDatagram)
    int hostReplyAddrLen_ = 0;
    uint64_t lastHelloMs_ = 0;
    uint64_t lastResolveMs_ = 0;
};

std::string shortId(const std::string& puid);
std::string addrToString(const sockaddr_storage& addr, int len);

// Splits a host's advertised address list ("v4:port [v6]:port ...") into the order to try:
// IPv4 and host names first, IPv6 last. Anything a joiner must not dial is left out (see
// DirectOptions::advertisedHost; numeric-looking names like "127.1" count as addresses, not names),
// and at most kMaxHostCandidates entries are kept, which also bounds the DNS lookups a host can cause.
constexpr size_t kMaxHostCandidates = 4;
std::vector<std::string> orderHostCandidates(const std::string& advertised);

// The addresses to dial for a room's host (AutoJoin): `invited` first - the ones the player was handed with the
// room's invite (EDF6Coop_DirectJoinAddresses: a host's LAN address, which the lobby never carries) - then the
// host's advertised list; each once, every one through orderHostCandidates, at most kMaxHostCandidates. Who answers
// is still checked against the identity the room owner published in the room: an invite naming a wrong address only
// costs an attempt.
std::vector<std::string> joinCandidates(const std::string& invited, const std::string& advertised);

// What an invite to our room tells joiners to dial (EDF6Coop_DirectShareAddresses): the advertised list (the
// lobby's EDF6DN_ADDR: ours when we host, the host's when we are a member) and, when we host, our LAN address
// `lan` ("192.168.1.5:27015", "" none) after it; each once, space-separated, at most kMaxHostCandidates. "" when
// neither names a dialable address.
std::string shareAddresses(const std::string& advertised, const std::string& lan);

}  // namespace dn
