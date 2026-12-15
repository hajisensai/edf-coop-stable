// The extension transport (ABI v3, extension_api.h): reliable lanes, latest-only state, per-peer sessions, over any
// carrier that reaches another member.
//
// Sessions. The room's host keeps one session with every participant; a joiner keeps one, with the host. Everything a
// joiner sends to another joiner goes through the host (one stable, ordered route). A session is identified on both
// ends by a session id each side draws from its steady clock (so a restarted side always draws a larger one); a
// packet names its sender's id and the id it believes the receiver has. A side adopts a larger id of its peer only
// from a HELLO, and resets what it held for the older one. A session is established once both ids are known both ways.
//
// Carriers. A packet is a datagram of at most kMtu bytes; a Carrier moves it to the peer and reports who sent what
// arrived (the carrier authenticates that: EOS P2P its ProductUserId, the direct link its signed handshake). Two exist:
// the game's EOS P2P (always there, carried on the game thread: EosQueue) and EDF6Coop's direct UDP link (DirectNet,
// its own thread), which is preferred while it is up. Reliability and ordering live here, end to end, so a session
// survives any switch between carriers.
//
// Threads. Every public call takes the one mutex. Coop's own worker thread (not the game's) builds the packets, keeps
// sessions alive (PING), retransmits and times sessions out; it hands packets to carriers without holding the mutex,
// so a carrier may call onDatagram from inside its own locks.
#pragma once
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "extension_api.h"

namespace dn::ext {

constexpr size_t kMtu = 1170;  // EOS_P2P_MAX_PACKET_SIZE; the direct link carries the same
constexpr uint8_t kMagic = 0xE6;
constexpr uint8_t kWireVersion = 3;
constexpr size_t kPacketHeader = 20;  // magic, version, flags u16, sender session u64, receiver session u64
constexpr uint32_t kLanes = EDF6COOP_EXTENSION_LANES;
constexpr uint32_t kControlLane = kLanes;  // host -> joiner peer introductions; never seen by the application
constexpr uint16_t kHostSlot = 0;
constexpr uint16_t kAllSlots = 0xFFFF;  // joiner -> host: fan out (broadcast)

enum class Via : uint8_t { None = 0, Eos = 1, Direct = 2 };
const char* viaName(Via v);

// A way to another member's ExtNet. Called by the worker, never with ExtNet's mutex held.
class Carrier {
public:
    virtual ~Carrier() = default;
    // Whether a packet to `peer` can leave over this carrier now.
    virtual bool usable(const std::string& peer) = 0;
    // False: it did not leave (the packet is lost; reliable frames in it are sent again).
    virtual bool send(const std::string& peer, const uint8_t* data, size_t size) = 0;
};

// The EOS carrier's queue: the worker puts packets in, the EOS tick (game thread: every EOS P2P call runs there) takes
// them out with drain and sends them. Bounded: while the game thread stands still the queue fills and further packets
// are lost (the sessions' retransmission and PINGs make up for it once it runs again).
class EosQueue : public Carrier {
public:
    static constexpr size_t kMaxPackets = 2048;
    static constexpr size_t kMaxBytes = 2u << 20;
    struct Packet {
        std::string peer;
        std::vector<uint8_t> data;
    };
    // Set by the EOS tick: whether EOS can send now (a P2P interface and our user are there).
    void setAvailable(bool on) { available_ = on; }
    bool usable(const std::string& peer) override;
    bool send(const std::string& peer, const uint8_t* data, size_t size) override;
    std::vector<Packet> drain();
    uint64_t dropped() const { return dropped_; }

private:
    std::atomic<bool> available_{false};
    std::mutex mu_;
    std::deque<Packet> queue_;
    size_t bytes_ = 0;
    std::atomic<uint64_t> dropped_{0};
};

struct Options {
    uint32_t coalesceUs = EDF6COOP_EXTENSION_COALESCE_US;
    uint32_t helloIntervalMs = 250;
    uint32_t pingIntervalMs = 1000;
    // A session nothing was heard on for this long ends (TIMEOUT). Long on purpose: a game thread that stands still
    // for 10 s stops the EOS carrier on that machine, and must not end anyone's session.
    uint32_t peerTimeoutMs = 20000;
    // A reliable message unacknowledged this long while the peer is heard ends the session (STALLED).
    uint32_t stallTimeoutMs = 20000;
    // Host: a participant heard (any packet) but with no established session for this long is reported by
    // unreachable() (admission). One that sends nothing (still loading its world) is not counted.
    uint32_t admitTimeoutMs = 30000;
    uint32_t initialRtoMs = 300, minRtoMs = 60, maxRtoMs = 2000;
    // In flight (sent, unacknowledged) per session; more waits queued (and counts as backlog).
    size_t windowBytes = 512u << 10;
    size_t windowMessages = 2048;
    // Host: a relayed backlog to one peer at this holds back the senders (their frames are not taken: backpressure).
    size_t relayCeilingBytes = 4u << 20;
    size_t relayCeilingMessages = 4 * EDF6COOP_EXTENSION_MAX_PENDING_MESSAGES;
    size_t inboxMessages = EDF6COOP_EXTENSION_INBOX_MESSAGES;
    // State budget per session, and the host's for relaying joiners' state.
    uint64_t stateBytesPerSecond = 1u << 20;
    uint64_t relayStateBytesPerSecond = 2u << 20;
    // Tests: drop outgoing packets with this probability / drop the first transmission of reliable frames on a lane.
    double testDropRate = 0.0;
    int testDropLaneOnce = -1;
};

struct Stats {
    uint64_t packetsOut = 0, bytesOut = 0;  // packets handed to a carrier, their bytes
    uint64_t packetsIn = 0, bytesIn = 0;
    uint64_t messagesOut = 0;    // reliable messages sent for the first time
    uint64_t retransmits = 0;    // reliable frames sent again
    uint64_t statesOut = 0, statesDropped = 0;
    uint64_t packetsEos = 0, packetsDirect = 0, packetsLost = 0;  // by carrier; lost: no carrier took it
    uint64_t resets = 0;
    uint64_t relayed = 0;
};

class ExtNet {
public:
    explicit ExtNet(Options options = {});
    ~ExtNet();
    ExtNet(const ExtNet&) = delete;
    ExtNet& operator=(const ExtNet&) = delete;

    void start();
    void stop();  // joins the worker: never under the loader lock

    void setCarrier(Via via, std::shared_ptr<Carrier> carrier);
    void setLocalUser(const std::string& puid);
    // The room's facts, from the EOS tick: the participants (local and host among them), and those eligible for a
    // session (published the matching profile; the rest stay UNAVAILABLE). Unchanged facts change nothing; there is no
    // lease: the game thread may stand still for any time without ending a session.
    void setRoom(const std::string& room, const std::string& host, std::vector<std::string> participants,
                 std::vector<std::string> eligible, uint64_t worldEpoch);
    void clearRoom(const char* why);
    // A participant left the room (lobby status): its session ends now, the others' do not.
    void dropParticipant(const std::string& peer);
    // A packet a carrier took from `src` (the carrier authenticated `src`).
    void onDatagram(Via via, const std::string& src, const uint8_t* data, size_t size);
    // Whether a packet from a carrier looks like ours (magic and version), before any session is known.
    static bool ours(const uint8_t* data, size_t size);

    // ABI v3 (extension_api.h); ids are EOS ProductUserId strings.
    void roomStatus(EDF6CoopRoomStatus& out);
    bool peerStatus(uint64_t rosterVersion, uint32_t index, EDF6CoopPeerStatus& out);
    uint32_t send(uint64_t generation, const std::string& peer, uint32_t lane, const uint8_t* data, uint32_t bytes,
                  uint32_t maxPendingBytes, uint32_t maxPendingMessages);
    uint32_t broadcast(uint64_t rosterVersion, uint32_t lane, const uint8_t* data, uint32_t bytes,
                       uint32_t maxPendingBytes, uint32_t maxPendingMessages);
    uint32_t sendState(uint64_t generation, const std::string& peer, uint32_t key, const uint8_t* data, uint32_t bytes);
    bool poll(uint64_t rosterVersion, EDF6CoopExtensionMessage* messages, uint32_t maxMessages, uint8_t* buffer,
              uint32_t bufferBytes, uint32_t& count);
    uint32_t pollEvents(EDF6CoopPeerEvent* events, uint32_t maxEvents, uint32_t& count);
    void flush();

    // Host: participants eligible for a session that had none established for admitTimeoutMs (in this room).
    std::vector<std::string> unreachable();
    Stats stats();
    // Tests: the generation `peer` has now (0: none).
    uint64_t generationOf(const std::string& peer);

private:
    struct OutMsg {
        uint32_t seq = 0;
        std::vector<uint8_t> frame;  // the encoded MSG frame
        uint64_t sentUs = 0;         // 0: not sent yet
        uint64_t firstUs = 0;
        uint32_t sends = 0;
        bool relayed = false;
    };
    struct LaneTx {
        uint32_t next = 1;
        std::deque<OutMsg> queue;  // by seq: unacknowledged, sent or not
        size_t bytes = 0;
        uint32_t highestAcked = 0;  // largest seq acknowledged (selective acks included)
        uint64_t busyUs = 0;        // the receiver last said it refuses this lane's next frame (backpressure)
        uint64_t busyEndUs = 0;     // last busy news (busy, or taking again): a stall counts from no earlier
    };
    struct InMsg {
        uint16_t slot = 0;
        uint32_t epoch = 0;
        uint8_t flags = 0;
        std::vector<uint8_t> payload;
    };
    struct LaneRx {
        uint32_t expected = 1;
        std::map<uint32_t, InMsg> held;  // arrived above expected
        bool ackDue = false;
        bool busy = false;  // the next frame was refused (inbox or relay backlog full): our ACKs say so
    };
    // One other member's view in the host's introductions (host side, per session).
    struct Intro {
        uint32_t epoch = 0;
        uint32_t knownSeq = 0;  // control-lane seq of the introduction; acknowledged: the session knows the peer
        bool known = false;     // acknowledged
        bool readySent = false;
    };
    struct Session {
        std::string peer;
        uint64_t local = 0, remote = 0;
        bool established = false;
        uint64_t createdUs = 0, lastRecvUs = 0, lastSendUs = 0, lastHelloUs = 0, lastPingUs = 0, establishedUs = 0;
        double srttMs = 0, rttvarMs = 0;
        bool rttKnown = false;
        bool pongDue = false;
        uint64_t pongTime = 0;
        std::array<LaneTx, kLanes + 1> tx;
        std::array<LaneRx, kLanes + 1> rx;
        // Unsent state frames, latest per (slot, key).
        std::map<std::pair<uint16_t, uint32_t>, std::vector<uint8_t>> stateOut;
        double stateTokens = 0;
        uint64_t stateTokensUs = 0;
        uint64_t flushAtUs = 0;  // coalescing deadline (0: nothing waiting)
        Via via = Via::None;
        uint64_t heardDirectUs = 0;   // a packet of it came over the direct link
        uint64_t directProvenUs = 0;  // its PING said our direct packets reach it
        size_t heldBytes = 0;         // payload bytes held out of order, all lanes (at most the window's bytes)
        // Host side.
        uint16_t slot = 0;
        uint32_t epoch = 0;  // this participant's session incarnation, as the host numbers them
        std::map<uint16_t, Intro> intros;
        size_t relayBytes = 0, relayMessages = 0;
    };
    // A remote participant as the application sees it.
    struct Peer {
        std::string id;
        uint16_t slot = 0;
        uint32_t epoch = 0;   // joiner: the epoch the host introduced it with
        uint64_t generation = 0;
        uint32_t state = EDF6COOP_PEER_UNAVAILABLE;
        bool everReady = false;
        // State sequences taken from it this generation.
        std::map<uint32_t, uint64_t> stateSeen;
    };
    struct Queued {
        std::string src;
        uint64_t generation = 0;
        uint32_t lane = 0;
        uint32_t flags = 0;
        uint32_t key = 0;
        std::vector<uint8_t> data;
        bool dead = false;  // its generation ended: dropped when it reaches the front
    };
    struct Outgoing {
        std::string peer;
        std::vector<uint8_t> data;
        uint64_t local = 0;  // the session id it was built for (the carrier used is noted only for that one)
        bool probe = false;         // carries a HELLO or PING
        bool directProven = false;  // the peer hears our direct packets
    };

    bool isHostLocked() const { return !host_.empty() && host_ == local_; }
    Session* sessionFor(const std::string& peer);
    // The session a message to `peer` goes over (host: its own; joiner: the host's).
    Session* routeTo(const std::string& peer);
    Peer* peerById(const std::string& id);
    Peer* peerBySlot(uint16_t slot);
    uint64_t nowUs() const;
    uint64_t newSessionId();
    void createSession(const std::string& peer, uint64_t now);
    void endSession(Session& s, uint32_t reason, bool keepRemote);
    void establish(Session& s, uint64_t now);
    void peerReady(Peer& p, uint64_t now);
    void peerDown(Peer& p, uint32_t reason);
    void event(uint32_t kind, uint32_t reason, const Peer& p);
    void resetAllLocked(uint32_t reason);
    void rebuildPeersLocked();
    bool laneBusy(const LaneTx& t, uint64_t now) const;
    bool relayRoom(const Session& from, const InMsg& msg) const;
    uint32_t rttMs(const Session& s) const;
    uint32_t rtoMs(const Session& s, uint32_t sends) const;
    size_t backlogBytes(const Session& s) const;
    size_t backlogMessages(const Session& s) const;
    bool admit(const Session& s, size_t frameBytes, uint32_t maxBytes, uint32_t maxMessages) const;
    void queueMsg(Session& s, uint32_t lane, uint16_t slot, uint32_t epoch, uint8_t flags, const uint8_t* data,
                  size_t bytes, bool relayed, uint64_t now);
    void wantFlush(Session& s, uint64_t at);
    void onFrames(Session& s, const uint8_t* p, size_t n, uint64_t now);
    void onMsg(Session& s, uint32_t lane, uint32_t seq, InMsg msg, uint64_t now);
    void drainHeld(Session& s, uint32_t lane, uint64_t now);
    bool deliverMsg(Session& s, uint32_t lane, InMsg& msg, uint64_t now);  // false: inbox full (not taken)
    void onState(Session& s, uint16_t slot, uint32_t epoch, uint32_t key, uint64_t seq, const uint8_t* data, size_t n,
                 uint64_t now);
    void onAck(Session& s, uint32_t lane, uint32_t cumulative, const std::vector<std::pair<uint32_t, uint16_t>>& ranges,
               uint64_t now);
    void onControl(Session& s, const std::vector<uint8_t>& payload, uint64_t now);
    void relay(Session& from, uint32_t lane, InMsg& msg, uint64_t now);
    void introduceLocked(uint64_t now);  // host: introductions and READYs
    void pushInbox(const Peer& from, uint32_t lane, uint32_t flags, uint32_t key, std::vector<uint8_t> data);
    // Worker.
    void run();
    uint64_t tickLocked(uint64_t now, std::vector<Outgoing>& out);  // next wake (us)
    void buildPackets(Session& s, uint64_t now, bool force, std::vector<Outgoing>& out);

    Options opt_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::thread thread_;
    bool running_ = false, wake_ = false;
    std::shared_ptr<Carrier> eos_, direct_;
    std::mutex carrierMu_;

    std::string local_, room_, host_;
    uint64_t worldEpoch_ = 0;
    std::vector<std::string> participants_;  // sorted, local included
    std::set<std::string> eligible_;
    std::vector<std::string> roster_;        // participants_ minus local: the ABI's peer indexes
    uint64_t rosterVersion_ = 0;
    std::map<std::string, Session> sessions_;
    std::map<std::string, Peer> peers_;      // every remote member we hold anything for (roster or introduced)
    // Host: when a participant whose session is not established was first heard (admission counts from there).
    std::map<std::string, uint64_t> heardSinceUs_;
    std::map<std::string, uint16_t> slots_;  // host: participant -> slot (stable for the room)
    uint16_t nextSlot_ = 1;
    std::map<std::string, uint32_t> epochs_; // host: participant -> its current session incarnation
    uint64_t lastSessionId_ = 0;
    uint64_t stateSeq_ = 0;
    double relayTokens_ = 0;
    uint64_t relayTokensUs_ = 0;

    std::deque<Queued> inbox_;
    size_t inboxReliable_ = 0;
    std::map<std::pair<std::string, uint32_t>, size_t> stateQueued_;  // (src, key) -> index in inbox_ + inboxBase_
    size_t inboxBase_ = 0;  // inbox_ indexes popped so far (stateQueued_ positions are absolute)
    size_t stateKeys_ = 0;
    std::deque<EDF6CoopPeerEvent> events_;
    bool eventsLost_ = false;
    Stats stats_;
    uint32_t dropRng_ = 12345;
    std::set<std::pair<uint32_t, uint32_t>> testDropped_;  // (lane, seq) dropped once already
};

// The process's transport (EDF6Coop) or a test's: what the ABI exports serve.
void bindExtNet(std::shared_ptr<ExtNet> net);
std::shared_ptr<ExtNet> boundExtNet();

}  // namespace dn::ext
