#include "ext_net.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "auth.h"
#include "log.h"

namespace dn::ext {
namespace {
std::atomic<uint64_t> nextGeneration{1};  // generations and roster versions: unique in the process

enum Frame : uint8_t { kHello = 1, kPing = 2, kPong = 3, kAck = 4, kMsg = 5, kState = 6 };
constexpr uint32_t kProtocol = 3;
constexpr size_t kMsgHeader = 14;    // type, lane, flags, seq u32, slot u16, epoch u32, len u16
constexpr size_t kStateHeader = 21;  // type, slot u16, epoch u32, key u32, seq u64, len u16
constexpr size_t kMaxAckRanges = 16;
constexpr uint32_t kMaxHeld = 4096;  // per lane, above the next expected
enum Control : uint8_t { kIntro = 1, kGone = 2 };
constexpr uint8_t kFlagBroadcast = 1;
constexpr uint8_t kAckBusy = 0x80;         // ACK lane byte: the receiver refuses this lane's next frame (backpressure)
constexpr uint8_t kPingHeardDirect = 1;    // PING flag: your direct packets reached me within kDirectProofUs
constexpr uint64_t kDirectProofUs = 3000000;
constexpr uint64_t kBusyGraceUs = 5000000;  // a lane said busy this recently: its backlog is backpressure, not a stall

struct Writer {
    std::vector<uint8_t>& b;
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 2); }
    void u32(uint32_t v) { b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 4); }
    void u64(uint64_t v) { b.insert(b.end(), reinterpret_cast<uint8_t*>(&v), reinterpret_cast<uint8_t*>(&v) + 8); }
    void bytes(const uint8_t* p, size_t n) { b.insert(b.end(), p, p + n); }
};
struct Reader {
    const uint8_t* p;
    size_t n;
    bool ok = true;
    bool need(size_t k) {
        if (!ok || n < k) ok = false;
        return ok;
    }
    template <class T> T get() {
        T v{};
        if (!need(sizeof(T))) return v;
        memcpy(&v, p, sizeof(T));
        p += sizeof(T);
        n -= sizeof(T);
        return v;
    }
    const uint8_t* take(size_t k) {
        if (!need(k)) return nullptr;
        const uint8_t* r = p;
        p += k;
        n -= k;
        return r;
    }
};

std::vector<uint8_t> msgFrame(uint32_t lane, uint8_t flags, uint32_t seq, uint16_t slot, uint32_t epoch,
                              const uint8_t* data, size_t bytes) {
    std::vector<uint8_t> f;
    f.reserve(kMsgHeader + bytes);
    Writer w{f};
    w.u8(kMsg);
    w.u8(static_cast<uint8_t>(lane));
    w.u8(flags);
    w.u32(seq);
    w.u16(slot);
    w.u32(epoch);
    w.u16(static_cast<uint16_t>(bytes));
    w.bytes(data, bytes);
    return f;
}

void copyPeer(EDF6CoopPeer& out, const std::string& id) {
    out = {};
    if (!id.empty() && id.size() < sizeof(out.id)) memcpy(out.id, id.data(), id.size());
}
}  // namespace

const char* viaName(Via v) {
    switch (v) {
        case Via::Eos: return "EOS";
        case Via::Direct: return "direct";
        default: return "none";
    }
}

// --- EOS queue ---

bool EosQueue::usable(const std::string&) {
    if (!available_) return false;
    std::lock_guard<std::mutex> lock(mu_);
    return queue_.size() < kMaxPackets && bytes_ < kMaxBytes;
}

bool EosQueue::send(const std::string& peer, const uint8_t* data, size_t size) {
    std::lock_guard<std::mutex> lock(mu_);
    if (!available_ || queue_.size() >= kMaxPackets || bytes_ + size > kMaxBytes) {
        ++dropped_;
        return false;
    }
    queue_.push_back({peer, std::vector<uint8_t>(data, data + size)});
    bytes_ += size;
    return true;
}

std::vector<EosQueue::Packet> EosQueue::drain() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<Packet> out(std::make_move_iterator(queue_.begin()), std::make_move_iterator(queue_.end()));
    queue_.clear();
    bytes_ = 0;
    return out;
}

// --- ExtNet ---

ExtNet::ExtNet(Options options) : opt_(options) {}

ExtNet::~ExtNet() { stop(); }

void ExtNet::start() {
    std::lock_guard<std::mutex> lock(mu_);
    if (running_) return;
    running_ = true;
    thread_ = std::thread([this] { run(); });
}

void ExtNet::stop() {
    {
        std::lock_guard<std::mutex> lock(mu_);
        if (!running_) return;
        running_ = false;
        wake_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

uint64_t ExtNet::nowUs() const {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Larger than every id this process drew, and (steady clock) than any an earlier process on this machine drew: a peer
// always tells a newer session of ours from an older one.
uint64_t ExtNet::newSessionId() {
    lastSessionId_ = std::max(lastSessionId_ + 1, nowUs());
    return lastSessionId_;
}

void ExtNet::setCarrier(Via via, std::shared_ptr<Carrier> carrier) {
    std::lock_guard<std::mutex> lock(carrierMu_);
    (via == Via::Direct ? direct_ : eos_) = std::move(carrier);
}

void ExtNet::setLocalUser(const std::string& puid) {
    std::lock_guard<std::mutex> lock(mu_);
    if (puid == local_) return;
    if (!local_.empty()) resetAllLocked(EDF6COOP_PEER_REASON_ROOM);
    local_ = puid;
    // The room's facts are taken again with the next setRoom (whether we are in it depends on who we are).
    room_.clear();
    host_.clear();
    participants_.clear();
    eligible_.clear();
    rebuildPeersLocked();
}

bool ExtNet::ours(const uint8_t* data, size_t size) {
    return data && size >= kPacketHeader && data[0] == kMagic && data[1] == kWireVersion;
}

ExtNet::Session* ExtNet::sessionFor(const std::string& peer) {
    auto it = sessions_.find(peer);
    return it == sessions_.end() ? nullptr : &it->second;
}

ExtNet::Session* ExtNet::routeTo(const std::string& peer) {
    return sessionFor(isHostLocked() ? peer : host_);
}

ExtNet::Peer* ExtNet::peerById(const std::string& id) {
    auto it = peers_.find(id);
    return it == peers_.end() ? nullptr : &it->second;
}

ExtNet::Peer* ExtNet::peerBySlot(uint16_t slot) {
    for (auto& [id, p] : peers_)
        if (p.slot == slot && p.epoch) return &p;
    return nullptr;
}

void ExtNet::event(uint32_t kind, uint32_t reason, const Peer& p) {
    if (events_.size() >= 4096) {
        events_.clear();
        eventsLost_ = true;
    }
    EDF6CoopPeerEvent e{};
    e.kind = kind;
    e.reason = reason;
    e.generation = p.generation;
    copyPeer(e.id, p.id);
    events_.push_back(e);
}

void ExtNet::peerReady(Peer& p, uint64_t) {
    if (p.state == EDF6COOP_PEER_UNAVAILABLE) {
        p.generation = nextGeneration.fetch_add(1);
        p.stateSeen.clear();
    }
    p.state = EDF6COOP_PEER_READY;
    p.everReady = true;
    event(EDF6COOP_PEER_EVENT_READY, EDF6COOP_PEER_REASON_NONE, p);
}

// Everything of the generation that ended goes: its queued messages are marked dead (poll drops them) and no longer
// count against the inbox.
void ExtNet::peerDown(Peer& p, uint32_t reason) {
    if (p.state == EDF6COOP_PEER_UNAVAILABLE) return;
    const bool wasReady = p.state == EDF6COOP_PEER_READY;
    p.state = EDF6COOP_PEER_UNAVAILABLE;
    for (Queued& q : inbox_) {
        if (q.src != p.id || q.dead || q.generation != p.generation) continue;
        q.dead = true;
        if (q.flags & EDF6COOP_EXTENSION_MESSAGE_STATE) stateQueued_.erase({q.src, q.key});
        else --inboxReliable_;
    }
    stateKeys_ -= std::min(stateKeys_, p.stateSeen.size());
    p.stateSeen.clear();
    if (wasReady || p.generation) event(EDF6COOP_PEER_EVENT_DOWN, reason, p);
    logf("EXT peer %s generation %llu down (reason %u)", p.id.c_str(), static_cast<unsigned long long>(p.generation),
         reason);
}

void ExtNet::createSession(const std::string& peer, uint64_t now) {
    Session& s = sessions_[peer];
    s = {};
    s.peer = peer;
    s.local = newSessionId();
    s.createdUs = now;
    s.flushAtUs = now;
    if (isHostLocked()) {
        auto slot = slots_.find(peer);
        if (slot == slots_.end()) slot = slots_.emplace(peer, nextSlot_++).first;
        s.slot = slot->second;
    }
    wake_ = true;
    cv_.notify_all();
}

// Ends what a session held (its peer, or for a joiner's host session every peer); the session itself goes on under a
// new local id, saying HELLO, unless the caller erases it.
void ExtNet::endSession(Session& s, uint32_t reason, bool keepRemote) {
    const bool host = isHostLocked();
    const bool wasEstablished = s.established;
    if (host) {
        if (Peer* p = peerById(s.peer)) {
            peerDown(*p, reason);
            p->epoch = 0;
        }
        // Every other session that was told about this one hears that it is gone (its epoch ended).
        for (auto& [id, other] : sessions_) {
            if (&other == &s) continue;
            auto intro = other.intros.find(s.slot);
            if (intro == other.intros.end()) continue;
            if (other.established) {
                std::vector<uint8_t> c;
                Writer w{c};
                w.u8(kGone);
                w.u16(s.slot);
                w.u32(intro->second.epoch);
                w.u8(static_cast<uint8_t>(reason));
                queueMsg(other, kControlLane, kHostSlot, 0, 0, c.data(), c.size(), false, nowUs());
            }
            other.intros.erase(intro);
        }
        s.intros.clear();
        // Counted again from the next packet heard of it (not from now: a TIMEOUT means it went silent).
        heardSinceUs_.erase(s.peer);
    } else {
        const uint32_t why = reason == EDF6COOP_PEER_REASON_ROOM ? reason : EDF6COOP_PEER_REASON_HOST_LOST;
        for (auto& [id, p] : peers_) {
            peerDown(p, id == s.peer ? reason : why);
            if (id != s.peer) p.epoch = 0;
        }
    }
    const uint64_t now = nowUs();
    const uint64_t remote = s.remote;
    const uint16_t slot = s.slot;
    const std::string peer = s.peer;
    s = {};
    s.peer = peer;
    s.slot = slot;
    s.remote = keepRemote ? remote : 0;
    s.local = newSessionId();
    s.createdUs = now;
    s.flushAtUs = now;
    if (wasEstablished) ++stats_.resets;
    wake_ = true;
    cv_.notify_all();
}

void ExtNet::establish(Session& s, uint64_t now) {
    s.established = true;
    s.establishedUs = now;
    s.lastPingUs = 0;  // a PING right away: the peer establishes on it too
    s.flushAtUs = now;
    if (isHostLocked()) {
        s.epoch = ++epochs_[s.peer];
        heardSinceUs_.erase(s.peer);
        Peer& p = peers_[s.peer];
        p.id = s.peer;
        p.slot = s.slot;
        p.epoch = s.epoch;
        peerReady(p, now);
        introduceLocked(now);
    } else {
        Peer& p = peers_[s.peer];
        p.id = s.peer;
        p.slot = kHostSlot;
        p.epoch = 1;
        peerReady(p, now);
    }
    logf("EXT session with %s established (%s)", s.peer.c_str(), isHostLocked() ? "we host" : "our host");
}

void ExtNet::resetAllLocked(uint32_t reason) {
    for (auto& [id, p] : peers_) peerDown(p, reason);
    sessions_.clear();
    peers_.clear();
    slots_.clear();
    nextSlot_ = 1;
    epochs_.clear();
    heardSinceUs_.clear();
    inbox_.clear();
    inboxBase_ = 0;
    inboxReliable_ = 0;
    stateQueued_.clear();
    stateKeys_ = 0;
}

// Peer entries for the roster (UNAVAILABLE until a session or an introduction makes them something else).
void ExtNet::rebuildPeersLocked() {
    roster_.clear();
    for (const auto& id : participants_)
        if (id != local_) roster_.push_back(id);
    for (const auto& id : roster_) {
        Peer& p = peers_[id];
        p.id = id;
    }
    for (auto it = peers_.begin(); it != peers_.end();) {
        const bool listed = std::binary_search(roster_.begin(), roster_.end(), it->first);
        const bool live = sessions_.count(it->first) || it->second.epoch;
        if (!listed && !live) it = peers_.erase(it);
        else ++it;
    }
}

void ExtNet::setRoom(const std::string& room, const std::string& host, std::vector<std::string> participants,
                     std::vector<std::string> eligible, uint64_t worldEpoch) {
    std::sort(participants.begin(), participants.end());
    participants.erase(std::unique(participants.begin(), participants.end()), participants.end());
    std::set<std::string> elig(eligible.begin(), eligible.end());
    std::lock_guard<std::mutex> lock(mu_);
    const bool roomChanged = room != room_ || host != host_ || worldEpoch != worldEpoch_;
    if (!roomChanged && participants == participants_ && elig == eligible_) return;
    const uint64_t now = nowUs();
    if (roomChanged) {
        resetAllLocked(EDF6COOP_PEER_REASON_ROOM);
        logf("EXT room %s, host %s, world %llu, %zu participant(s)", room.c_str(), host.c_str(),
             static_cast<unsigned long long>(worldEpoch), participants.size());
    }
    if (roomChanged || participants != participants_) rosterVersion_ = nextGeneration.fetch_add(1);
    room_ = room;
    host_ = host;
    worldEpoch_ = worldEpoch;
    participants_ = std::move(participants);
    eligible_ = std::move(elig);
    const bool in = !local_.empty() && std::binary_search(participants_.begin(), participants_.end(), local_);
    auto wanted = [&](const std::string& id) {
        if (!in || id == local_ || !eligible_.count(id) ||
            !std::binary_search(participants_.begin(), participants_.end(), id)) return false;
        return isHostLocked() || id == host_;
    };
    for (auto it = sessions_.begin(); it != sessions_.end();) {
        if (wanted(it->first)) { ++it; continue; }
        endSession(it->second, EDF6COOP_PEER_REASON_LEFT, false);
        heardSinceUs_.erase(it->first);
        it = sessions_.erase(it);
    }
    for (const auto& id : participants_)
        if (wanted(id) && !sessions_.count(id)) createSession(id, now);
    for (auto it = heardSinceUs_.begin(); it != heardSinceUs_.end();)
        it = sessions_.count(it->first) ? std::next(it) : heardSinceUs_.erase(it);
    rebuildPeersLocked();
    if (isHostLocked()) introduceLocked(now);
}

void ExtNet::clearRoom(const char* why) {
    std::lock_guard<std::mutex> lock(mu_);
    if (room_.empty() && sessions_.empty()) return;
    logf("EXT room %s left: %s", room_.c_str(), why ? why : "");
    resetAllLocked(EDF6COOP_PEER_REASON_ROOM);
    room_.clear();
    host_.clear();
    worldEpoch_ = 0;
    participants_.clear();
    eligible_.clear();
    roster_.clear();
    rosterVersion_ = nextGeneration.fetch_add(1);
}

void ExtNet::dropParticipant(const std::string& peer) {
    std::lock_guard<std::mutex> lock(mu_);
    eligible_.erase(peer);
    auto it = sessions_.find(peer);
    if (it == sessions_.end()) return;
    endSession(it->second, EDF6COOP_PEER_REASON_LEFT, false);
    heardSinceUs_.erase(peer);
    sessions_.erase(it);
}

// --- receiving ---

void ExtNet::onDatagram(Via via, const std::string& src, const uint8_t* data, size_t size) {
    if (!ours(data, size) || size > kMtu) return;
    Reader r{data, size};
    r.get<uint8_t>();
    r.get<uint8_t>();
    r.get<uint16_t>();
    const uint64_t srcSession = r.get<uint64_t>();
    const uint64_t dstSession = r.get<uint64_t>();
    std::lock_guard<std::mutex> lock(mu_);
    ++stats_.packetsIn;
    stats_.bytesIn += size;
    Session* s = sessionFor(src);
    if (!s || !srcSession) return;
    // A HELLO for this room: the only way to name a new session of the peer. Not for a world: All Forces numbers its
    // worlds per process (two machines' epochs differ), so a world is never compared between machines - a side that
    // enters another world starts all its sessions again (setRoom), which its peers take for a restart.
    bool hello = false;
    {
        Reader f{r.p, r.n};
        while (f.ok && f.n) {
            const uint8_t type = f.get<uint8_t>();
            if (type != kHello) break;  // HELLO is always first
            const uint32_t proto = f.get<uint32_t>();
            const uint8_t len = f.get<uint8_t>();
            const uint8_t* room = f.take(len);
            hello = f.ok && proto == kProtocol && std::string(reinterpret_cast<const char*>(room), len) == room_;
            break;
        }
    }
    const uint64_t now = nowUs();
    // Admission counts from the first packet heard of a session that is not established (a member still loading its
    // world sends nothing, and is not counted against).
    if (isHostLocked() && !s->established) heardSinceUs_.emplace(src, now);
    if (via == Via::Direct) s->heardDirectUs = now;
    if (srcSession < s->remote) return;  // an older session of the peer
    if (srcSession > s->remote) {
        if (!hello) return;
        // Only an established session ends: one still saying HELLO just learns the peer's new id (ending it too
        // would give it a new id of its own, which the peer would take for a restart in turn).
        if (s->established) {
            logf("EXT %s began a new session: ours with it starts again", src.c_str());
            endSession(*s, EDF6COOP_PEER_REASON_RESTARTED, false);
        }
        s->remote = srcSession;
        s->flushAtUs = now;  // tell it our id right away
        wake_ = true;
        cv_.notify_all();
    }
    s->lastRecvUs = now;
    if (dstSession != s->local) {
        // It does not know our current id yet: our HELLO tells it.
        if (!s->established) {
            s->flushAtUs = std::min(s->flushAtUs ? s->flushAtUs : now, now);
            wake_ = true;
            cv_.notify_all();
        }
        return;
    }
    if (!s->established) establish(*s, now);
    onFrames(*s, r.p, r.n, now);
}

void ExtNet::onFrames(Session& s, const uint8_t* p, size_t n, uint64_t now) {
    Reader r{p, n};
    while (r.ok && r.n) {
        const uint8_t type = r.get<uint8_t>();
        switch (type) {
            case kHello: {
                r.get<uint32_t>();
                r.take(r.get<uint8_t>());
                break;
            }
            case kPing: {
                s.pongTime = r.get<uint64_t>();
                const uint8_t flags = r.get<uint8_t>();
                s.pongDue = r.ok;
                // The peer heard our direct packets lately: the direct link carries this way.
                if (r.ok && (flags & kPingHeardDirect)) s.directProvenUs = now;
                wantFlush(s, now + opt_.coalesceUs);
                break;
            }
            case kPong: {
                const uint64_t t = r.get<uint64_t>();
                if (!r.ok || t > now) break;
                const double sample = static_cast<double>(now - t) / 1000.0;
                if (!s.rttKnown) {
                    s.srttMs = sample;
                    s.rttvarMs = sample / 2;
                    s.rttKnown = true;
                } else {
                    s.rttvarMs = 0.75 * s.rttvarMs + 0.25 * std::abs(s.srttMs - sample);
                    s.srttMs = 0.875 * s.srttMs + 0.125 * sample;
                }
                break;
            }
            case kAck: {
                const uint8_t laneByte = r.get<uint8_t>();
                const uint8_t lane = laneByte & static_cast<uint8_t>(~kAckBusy);
                if (r.ok && lane <= kControlLane) {
                    LaneTx& t = s.tx[lane];
                    if (laneByte & kAckBusy) {
                        t.busyUs = now;
                        t.busyEndUs = now;
                    } else if (t.busyUs) {
                        // It takes again: what waits in flight goes now, not after its (backed-off) RTO, and the
                        // stall time counts from here (the wait was backpressure).
                        t.busyUs = 0;
                        t.busyEndUs = now;
                        for (OutMsg& m : t.queue)
                            if (m.sentUs) m.sentUs = 1;
                        wantFlush(s, now);
                    }
                }
                const uint32_t cumulative = r.get<uint32_t>();
                const uint8_t count = r.get<uint8_t>();
                std::vector<std::pair<uint32_t, uint16_t>> ranges;
                for (uint8_t i = 0; i < count && r.ok; ++i) {
                    const uint32_t first = r.get<uint32_t>();
                    ranges.emplace_back(first, r.get<uint16_t>());
                }
                if (r.ok && lane <= kControlLane) onAck(s, lane, cumulative, ranges, now);
                break;
            }
            case kMsg: {
                const uint8_t lane = r.get<uint8_t>();
                InMsg m;
                m.flags = r.get<uint8_t>();
                const uint32_t seq = r.get<uint32_t>();
                m.slot = r.get<uint16_t>();
                m.epoch = r.get<uint32_t>();
                const uint16_t len = r.get<uint16_t>();
                const uint8_t* d = r.take(len);
                if (!r.ok || !seq || lane > kControlLane || !len || len > EDF6COOP_EXTENSION_MAX_PAYLOAD) return;
                m.payload.assign(d, d + len);
                onMsg(s, lane, seq, std::move(m), now);
                break;
            }
            case kState: {
                const uint16_t slot = r.get<uint16_t>();
                const uint32_t epoch = r.get<uint32_t>();
                const uint32_t key = r.get<uint32_t>();
                const uint64_t seq = r.get<uint64_t>();
                const uint16_t len = r.get<uint16_t>();
                const uint8_t* d = r.take(len);
                if (!r.ok || !len || len > EDF6COOP_EXTENSION_MAX_PAYLOAD) return;
                onState(s, slot, epoch, key, seq, d, len, now);
                break;
            }
            default:
                return;  // nothing after an unknown frame can be read
        }
    }
}

void ExtNet::onAck(Session& s, uint32_t lane, uint32_t cumulative,
                   const std::vector<std::pair<uint32_t, uint16_t>>& ranges, uint64_t now) {
    LaneTx& t = s.tx[lane];
    auto acked = [&](uint32_t seq) {
        if (seq <= cumulative) return true;
        for (const auto& [first, count] : ranges)
            if (seq >= first && uint64_t{seq} < uint64_t{first} + count) return true;
        return false;
    };
    uint32_t highest = cumulative;
    for (const auto& [first, count] : ranges)
        if (count) highest = std::max<uint32_t>(highest, first + count - 1);
    // One pass, keeping the order of what stays (no erase from the middle of the deque per frame).
    auto keep = t.queue.begin();
    bool relayFreed = false;
    for (auto it = t.queue.begin(); it != t.queue.end(); ++it) {
        if (!it->sentUs || !acked(it->seq)) {
            if (keep != it) *keep = std::move(*it);
            ++keep;
            continue;
        }
        if (it->sends == 1) {  // Karn: only a frame sent once times the round trip
            const double sample = static_cast<double>(now - it->sentUs) / 1000.0;
            if (!s.rttKnown) {
                s.srttMs = sample;
                s.rttvarMs = sample / 2;
                s.rttKnown = true;
            } else {
                s.rttvarMs = 0.75 * s.rttvarMs + 0.25 * std::abs(s.srttMs - sample);
                s.srttMs = 0.875 * s.srttMs + 0.125 * sample;
            }
        }
        t.bytes -= it->frame.size();
        if (it->relayed) {
            s.relayBytes -= std::min(s.relayBytes, it->frame.size());
            s.relayMessages -= std::min<size_t>(s.relayMessages, 1);
            relayFreed = true;
        }
    }
    t.queue.erase(keep, t.queue.end());
    // Room again in this session's relay backlog: the senders it held back (busy) hear so at once.
    if (relayFreed && isHostLocked()) {
        for (auto& [id, other] : sessions_) {
            if (&other == &s) continue;
            for (LaneRx& rx : other.rx)
                if (rx.busy) {
                    rx.busy = false;
                    rx.ackDue = true;
                    wantFlush(other, now);
                }
        }
    }
    if (highest > t.highestAcked) {
        t.highestAcked = highest;
        // A frame three or more below one the peer holds was lost: sent again at once (not after its RTO).
        bool any = false;
        for (OutMsg& m : t.queue)
            if (m.sentUs && m.seq + 3 <= highest && now - m.sentUs >= static_cast<uint64_t>(s.srttMs * 500)) {
                m.sentUs = 1;  // due
                any = true;
            }
        if (any) wantFlush(s, now);
    }
    // Room in the window again: queued messages may go.
    if (!t.queue.empty()) wantFlush(s, now + opt_.coalesceUs);
}

void ExtNet::onMsg(Session& s, uint32_t lane, uint32_t seq, InMsg msg, uint64_t now) {
    LaneRx& rx = s.rx[lane];
    rx.ackDue = true;
    wantFlush(s, now + opt_.coalesceUs);
    if (seq < rx.expected) return;  // a copy: acknowledged again
    // While the application's inbox is full nothing new is taken - delivered or held out of order - and so nothing
    // new is acknowledged: the sender's backlog grows and its sends answer WOULD_BLOCK (backpressure, never a fault).
    // It comes again with the sender's retransmission.
    // Held out of order: at most kMaxHeld per lane and the receive window's bytes per session.
    const bool full = lane != kControlLane && (inboxReliable_ >= opt_.inboxMessages || rx.busy);
    if (seq > rx.expected) {
        if (!full && seq - rx.expected <= kMaxHeld && !rx.held.count(seq) &&
            s.heldBytes + msg.payload.size() <= opt_.windowBytes) {
            s.heldBytes += msg.payload.size();
            rx.held.emplace(seq, std::move(msg));
        }
        return;
    }
    // Refused (our inbox, or the relay backlog to its target, is full): the ACK says so (busy), and the sender
    // counts its backlog as backpressure, not as a stalled session.
    if (!deliverMsg(s, lane, msg, now)) {
        rx.busy = true;
        return;
    }
    rx.busy = false;
    ++rx.expected;
    drainHeld(s, lane, now);
}

// What waits behind the next expected one, while the inbox takes it.
void ExtNet::drainHeld(Session& s, uint32_t lane, uint64_t now) {
    LaneRx& rx = s.rx[lane];
    for (auto it = rx.held.find(rx.expected); it != rx.held.end(); it = rx.held.find(rx.expected)) {
        if (!deliverMsg(s, lane, it->second, now)) {
            rx.busy = true;
            return;
        }
        rx.busy = false;
        s.heldBytes -= std::min(s.heldBytes, it->second.payload.size());
        rx.held.erase(it);
        ++rx.expected;
    }
}

bool ExtNet::deliverMsg(Session& s, uint32_t lane, InMsg& msg, uint64_t now) {
    if (lane == kControlLane) {
        if (!isHostLocked()) onControl(s, msg.payload, now);
        return true;
    }
    if (isHostLocked()) {
        Peer* from = peerById(s.peer);
        if (!from) return true;
        // Not taken while a session it goes to holds the relay limit: the sender is held back (its own backlog grows
        // and its sends answer WOULD_BLOCK), never the slow receiver punished.
        if (!relayRoom(s, msg)) return false;
        if (msg.slot == kHostSlot || msg.slot == kAllSlots) {
            if (inboxReliable_ >= opt_.inboxMessages) return false;
            const uint32_t flags = msg.slot == kAllSlots ? EDF6COOP_EXTENSION_MESSAGE_BROADCAST : 0u;
            if (msg.slot == kAllSlots) relay(s, lane, msg, now);
            pushInbox(*from, lane, flags, 0, std::move(msg.payload));
            return true;
        }
        relay(s, lane, msg, now);
        return true;
    }
    // Joiner: from the host, or relayed by it from the peer it introduced under that slot and epoch.
    Peer* from = msg.slot == kHostSlot ? peerById(s.peer) : peerBySlot(msg.slot);
    if (!from || from->state == EDF6COOP_PEER_UNAVAILABLE || (msg.slot != kHostSlot && from->epoch != msg.epoch))
        return true;  // of a generation that ended: taken and dropped
    if (inboxReliable_ >= opt_.inboxMessages) return false;
    pushInbox(*from, lane, (msg.flags & kFlagBroadcast) ? EDF6COOP_EXTENSION_MESSAGE_BROADCAST : 0u, 0,
              std::move(msg.payload));
    return true;
}

// Host: whether every session `msg` is relayed to has room under the relay limit for it.
bool ExtNet::relayRoom(const Session& from, const InMsg& msg) const {
    if (msg.slot == kHostSlot) return true;
    auto full = [&](const Session& to) {
        return to.relayBytes + msg.payload.size() + kMsgHeader > opt_.relayCeilingBytes ||
               to.relayMessages + 1 > opt_.relayCeilingMessages;
    };
    for (const auto& [id, to] : sessions_) {
        if (&to == &from || !to.established) continue;
        if (msg.slot == kAllSlots ? full(to) : (to.slot == msg.slot && to.epoch == msg.epoch && full(to))) return false;
    }
    return true;
}

// Host: a joiner's message for another joiner (slot), or for everyone (kAllSlots), into that one's session on the
// same lane: the order per (sender, lane) holds end to end. Only to a session that acknowledged the sender's
// introduction for its current epoch (so it can name the sender); a stale target epoch is dropped (its sender learns
// of the change through its own introductions).
void ExtNet::relay(Session& from, uint32_t lane, InMsg& msg, uint64_t now) {
    auto relayTo = [&](Session& to) {
        if (&to == &from) return;
        auto intro = to.intros.find(from.slot);
        if (!to.established || intro == to.intros.end() || !intro->second.known || intro->second.epoch != from.epoch)
            return;
        queueMsg(to, lane, from.slot, from.epoch, msg.slot == kAllSlots ? kFlagBroadcast : 0, msg.payload.data(),
                 msg.payload.size(), true, now);
        ++stats_.relayed;
    };
    if (msg.slot == kAllSlots) {
        for (auto& [id, to] : sessions_)
            if (&to != &from) relayTo(to);
        return;
    }
    for (auto& [id, to] : sessions_)
        if (to.slot == msg.slot) {
            if (to.epoch == msg.epoch) relayTo(to);
            return;
        }
}

void ExtNet::onControl(Session&, const std::vector<uint8_t>& payload, uint64_t now) {
    Reader r{payload.data(), payload.size()};
    const uint8_t op = r.get<uint8_t>();
    const uint16_t slot = r.get<uint16_t>();
    const uint32_t epoch = r.get<uint32_t>();
    if (op == kIntro) {
        const uint8_t ready = r.get<uint8_t>();
        const uint8_t len = r.get<uint8_t>();
        const uint8_t* id = r.take(len);
        if (!r.ok || !len || len >= sizeof(EDF6CoopPeer::id) || slot == kHostSlot || slot == kAllSlots || !epoch) return;
        const std::string who(reinterpret_cast<const char*>(id), len);
        if (who == local_ || who == host_) return;
        Peer& p = peers_[who];
        p.id = who;
        if (p.slot != slot || p.epoch != epoch) {
            peerDown(p, EDF6COOP_PEER_REASON_RESTARTED);
            p.slot = slot;
            p.epoch = epoch;
            p.generation = nextGeneration.fetch_add(1);
            p.stateSeen.clear();
            p.state = EDF6COOP_PEER_CONNECTING;
        }
        if (ready && p.state != EDF6COOP_PEER_READY) peerReady(p, now);
    } else if (op == kGone) {
        const uint8_t reason = r.get<uint8_t>();
        if (!r.ok) return;
        for (auto& [id, p] : peers_)
            if (p.slot == slot && p.epoch == epoch) {
                peerDown(p, reason ? reason : EDF6COOP_PEER_REASON_LEFT);
                p.epoch = 0;
            }
    }
}

void ExtNet::onState(Session& s, uint16_t slot, uint32_t epoch, uint32_t key, uint64_t seq, const uint8_t* data,
                     size_t n, uint64_t now) {
    Peer* from = nullptr;
    if (isHostLocked()) {
        from = peerById(s.peer);
        if (slot != kHostSlot) {
            // Relayed as it came (its sender's sequence), within the host's relay budget: the next one replaces it.
            for (auto& [id, to] : sessions_) {
                if (to.slot != slot || to.epoch != epoch) continue;
                auto intro = to.intros.find(s.slot);
                if (!to.established || intro == to.intros.end() || !intro->second.known) return;
                const double rate = static_cast<double>(opt_.relayStateBytesPerSecond);
                if (!relayTokensUs_) relayTokens_ = rate / 4;
                relayTokens_ = std::min(rate / 4, relayTokens_ + static_cast<double>(now - relayTokensUs_) * rate / 1e6);
                relayTokensUs_ = now;
                if (relayTokens_ < static_cast<double>(n + kStateHeader)) { ++stats_.statesDropped; return; }
                relayTokens_ -= static_cast<double>(n + kStateHeader);
                std::vector<uint8_t> f;
                Writer w{f};
                w.u8(kState);
                w.u16(s.slot);
                w.u32(s.epoch);
                w.u32(key);
                w.u64(seq);
                w.u16(static_cast<uint16_t>(n));
                w.bytes(data, n);
                to.stateOut[{s.slot, key}] = std::move(f);
                wantFlush(to, now + opt_.coalesceUs);
                return;
            }
            return;
        }
    } else {
        from = slot == kHostSlot ? peerById(s.peer) : peerBySlot(slot);
        if (from && slot != kHostSlot && from->epoch != epoch) from = nullptr;
    }
    if (!from || from->state == EDF6COOP_PEER_UNAVAILABLE) return;
    auto seen = from->stateSeen.find(key);
    if (seen != from->stateSeen.end()) {
        if (seq <= seen->second) return;  // older than (or a copy of) one taken
        seen->second = seq;
    } else {
        if (stateKeys_ >= EDF6COOP_EXTENSION_MAX_STATE_KEYS) {
            logRateLimited("ext-state-keys", 10000, "EXT state key %u of %s dropped: %u (sender, key) pairs tracked",
                           key, from->id.c_str(), EDF6COOP_EXTENSION_MAX_STATE_KEYS);
            return;
        }
        from->stateSeen.emplace(key, seq);
        ++stateKeys_;
    }
    auto queued = stateQueued_.find({from->id, key});
    if (queued != stateQueued_.end() && queued->second >= inboxBase_ && queued->second - inboxBase_ < inbox_.size()) {
        inbox_[queued->second - inboxBase_].data.assign(data, data + n);  // the unread one replaced in place
        return;
    }
    pushInbox(*from, 0, EDF6COOP_EXTENSION_MESSAGE_STATE, key, std::vector<uint8_t>(data, data + n));
}

void ExtNet::pushInbox(const Peer& from, uint32_t lane, uint32_t flags, uint32_t key, std::vector<uint8_t> data) {
    Queued q;
    q.src = from.id;
    q.generation = from.generation;
    q.lane = lane;
    q.flags = flags;
    q.key = key;
    q.data = std::move(data);
    if (flags & EDF6COOP_EXTENSION_MESSAGE_STATE) stateQueued_[{from.id, key}] = inboxBase_ + inbox_.size();
    else ++inboxReliable_;
    inbox_.push_back(std::move(q));
}

// --- introductions (host) ---

// Every pair of established joiners is introduced to each other (INTRO, not ready) on the control lane; once both
// acknowledged theirs (each can name the other), both are told READY. A joiner sends to another only once READY, so
// whatever the host relays reaches a joiner that can name its sender.
void ExtNet::introduceLocked(uint64_t now) {
    if (!isHostLocked()) return;
    auto acked = [](const Session& s, uint32_t seq) {
        const LaneTx& t = s.tx[kControlLane];
        if (seq >= t.next) return false;
        return std::none_of(t.queue.begin(), t.queue.end(), [&](const OutMsg& m) { return m.seq == seq; });
    };
    auto intro = [&](Session& to, const Session& about, bool ready) {
        std::vector<uint8_t> c;
        Writer w{c};
        w.u8(kIntro);
        w.u16(about.slot);
        w.u32(about.epoch);
        w.u8(ready ? 1 : 0);
        w.u8(static_cast<uint8_t>(about.peer.size()));
        w.bytes(reinterpret_cast<const uint8_t*>(about.peer.data()), about.peer.size());
        const uint32_t seq = to.tx[kControlLane].next;
        queueMsg(to, kControlLane, kHostSlot, 0, 0, c.data(), c.size(), false, now);
        return seq;
    };
    for (auto& [xid, x] : sessions_) {
        if (!x.established) continue;
        for (auto& [aid, a] : sessions_) {
            if (&a == &x || !a.established) continue;
            Intro& i = x.intros[a.slot];
            if (i.epoch != a.epoch) {
                i = {};
                i.epoch = a.epoch;
                i.knownSeq = intro(x, a, false);
            }
            if (!i.known && acked(x, i.knownSeq)) i.known = true;
        }
    }
    for (auto& [xid, x] : sessions_) {
        if (!x.established) continue;
        for (auto& [slot, i] : x.intros) {
            if (i.readySent || !i.known) continue;
            for (auto& [aid, a] : sessions_) {
                if (a.slot != slot || !a.established || a.epoch != i.epoch) continue;
                auto back = a.intros.find(x.slot);
                if (back == a.intros.end() || !back->second.known || back->second.epoch != x.epoch) break;
                intro(x, a, true);
                i.readySent = true;
                break;
            }
        }
    }
}

// --- sending ---

size_t ExtNet::backlogBytes(const Session& s) const {
    size_t n = 0;
    for (uint32_t l = 0; l < kLanes; ++l) n += s.tx[l].bytes;
    return n;
}

size_t ExtNet::backlogMessages(const Session& s) const {
    size_t n = 0;
    for (uint32_t l = 0; l < kLanes; ++l) n += s.tx[l].queue.size();
    return n;
}

bool ExtNet::admit(const Session& s, size_t frameBytes, uint32_t maxBytes, uint32_t maxMessages) const {
    return backlogBytes(s) + frameBytes <= maxBytes && backlogMessages(s) + 1 <= maxMessages;
}

void ExtNet::wantFlush(Session& s, uint64_t at) {
    if (s.flushAtUs && s.flushAtUs <= at) return;
    s.flushAtUs = at;
    wake_ = true;
    cv_.notify_all();
}

void ExtNet::queueMsg(Session& s, uint32_t lane, uint16_t slot, uint32_t epoch, uint8_t flags, const uint8_t* data,
                      size_t bytes, bool relayed, uint64_t now) {
    LaneTx& t = s.tx[lane];
    OutMsg m;
    m.seq = t.next++;
    m.frame = msgFrame(lane, flags, m.seq, slot, epoch, data, bytes);
    m.relayed = relayed;
    t.bytes += m.frame.size();
    if (relayed) {
        s.relayBytes += m.frame.size();
        ++s.relayMessages;
    }
    t.queue.push_back(std::move(m));
    wantFlush(s, now + opt_.coalesceUs);
}

uint32_t ExtNet::send(uint64_t generation, const std::string& peer, uint32_t lane, const uint8_t* data, uint32_t bytes,
                      uint32_t maxPendingBytes, uint32_t maxPendingMessages) {
    if (!data || !bytes || bytes > EDF6COOP_EXTENSION_MAX_PAYLOAD || lane >= kLanes ||
        maxPendingBytes > EDF6COOP_EXTENSION_MAX_PENDING_BYTES ||
        maxPendingMessages > EDF6COOP_EXTENSION_MAX_PENDING_MESSAGES)
        return EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    if (!maxPendingBytes) maxPendingBytes = EDF6COOP_EXTENSION_MAX_PENDING_BYTES;
    if (!maxPendingMessages) maxPendingMessages = EDF6COOP_EXTENSION_MAX_PENDING_MESSAGES;
    std::lock_guard<std::mutex> lock(mu_);
    Peer* p = peerById(peer);
    if (!p || !generation) return EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    if (p->generation != generation) return EDF6COOP_EXTENSION_SEND_STALE;
    Session* s = routeTo(peer);
    if (p->state != EDF6COOP_PEER_READY || !s || !s->established) return EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    if (!admit(*s, kMsgHeader + bytes, maxPendingBytes, maxPendingMessages)) return EDF6COOP_EXTENSION_SEND_WOULD_BLOCK;
    const bool viaHost = !isHostLocked() && peer != host_;
    queueMsg(*s, lane, viaHost ? p->slot : kHostSlot, viaHost ? p->epoch : 0, 0, data, bytes, false, nowUs());
    ++stats_.messagesOut;
    return EDF6COOP_EXTENSION_SEND_ACCEPTED;
}

uint32_t ExtNet::broadcast(uint64_t rosterVersion, uint32_t lane, const uint8_t* data, uint32_t bytes,
                           uint32_t maxPendingBytes, uint32_t maxPendingMessages) {
    if (!data || !bytes || bytes > EDF6COOP_EXTENSION_MAX_PAYLOAD || lane >= kLanes ||
        maxPendingBytes > EDF6COOP_EXTENSION_MAX_PENDING_BYTES ||
        maxPendingMessages > EDF6COOP_EXTENSION_MAX_PENDING_MESSAGES)
        return EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    if (!maxPendingBytes) maxPendingBytes = EDF6COOP_EXTENSION_MAX_PENDING_BYTES;
    if (!maxPendingMessages) maxPendingMessages = EDF6COOP_EXTENSION_MAX_PENDING_MESSAGES;
    std::lock_guard<std::mutex> lock(mu_);
    if (!rosterVersion || rosterVersion != rosterVersion_) return EDF6COOP_EXTENSION_SEND_STALE;
    const uint64_t now = nowUs();
    if (isHostLocked()) {
        std::vector<Session*> targets;
        for (auto& [id, s] : sessions_)
            if (s.established) targets.push_back(&s);
        if (targets.empty()) return EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
        for (Session* s : targets)
            if (!admit(*s, kMsgHeader + bytes, maxPendingBytes, maxPendingMessages))
                return EDF6COOP_EXTENSION_SEND_WOULD_BLOCK;
        for (Session* s : targets) queueMsg(*s, lane, kHostSlot, 0, kFlagBroadcast, data, bytes, false, now);
        stats_.messagesOut += targets.size();
        return EDF6COOP_EXTENSION_SEND_ACCEPTED;
    }
    Session* s = sessionFor(host_);
    if (!s || !s->established) return EDF6COOP_EXTENSION_SEND_UNAVAILABLE;
    if (!admit(*s, kMsgHeader + bytes, maxPendingBytes, maxPendingMessages)) return EDF6COOP_EXTENSION_SEND_WOULD_BLOCK;
    queueMsg(*s, lane, kAllSlots, 0, kFlagBroadcast, data, bytes, false, now);
    ++stats_.messagesOut;
    return EDF6COOP_EXTENSION_SEND_ACCEPTED;
}

uint32_t ExtNet::sendState(uint64_t generation, const std::string& peer, uint32_t key, const uint8_t* data,
                           uint32_t bytes) {
    if (!data || !bytes || bytes > EDF6COOP_EXTENSION_MAX_PAYLOAD) return EDF6COOP_EXTENSION_STATE_UNAVAILABLE;
    std::lock_guard<std::mutex> lock(mu_);
    Peer* p = peerById(peer);
    if (!p || !generation) return EDF6COOP_EXTENSION_STATE_UNAVAILABLE;
    if (p->generation != generation) return EDF6COOP_EXTENSION_STATE_STALE;
    Session* s = routeTo(peer);
    if (p->state != EDF6COOP_PEER_READY || !s || !s->established) return EDF6COOP_EXTENSION_STATE_UNAVAILABLE;
    const uint64_t now = nowUs();
    const double rate = static_cast<double>(opt_.stateBytesPerSecond);
    if (!s->stateTokensUs) s->stateTokens = rate / 4;
    s->stateTokens = std::min(rate / 4, s->stateTokens + static_cast<double>(now - s->stateTokensUs) * rate / 1e6);
    s->stateTokensUs = now;
    if (s->stateTokens < static_cast<double>(kStateHeader + bytes)) {
        ++stats_.statesDropped;
        return EDF6COOP_EXTENSION_STATE_DROPPED;
    }
    s->stateTokens -= static_cast<double>(kStateHeader + bytes);
    stateSeq_ = std::max(stateSeq_ + 1, now);
    const bool viaHost = !isHostLocked() && peer != host_;
    const uint16_t slot = viaHost ? p->slot : kHostSlot;
    std::vector<uint8_t> f;
    Writer w{f};
    w.u8(kState);
    w.u16(slot);
    w.u32(viaHost ? p->epoch : 0);
    w.u32(key);
    w.u64(stateSeq_);
    w.u16(static_cast<uint16_t>(bytes));
    w.bytes(data, bytes);
    s->stateOut[{slot, key}] = std::move(f);  // a newer one still unsent replaces it
    ++stats_.statesOut;
    wantFlush(*s, now + opt_.coalesceUs);
    return EDF6COOP_EXTENSION_STATE_SENT;
}

void ExtNet::flush() {
    std::lock_guard<std::mutex> lock(mu_);
    const uint64_t now = nowUs();
    for (auto& [id, s] : sessions_)
        if (s.flushAtUs) s.flushAtUs = now;
    wake_ = true;
    cv_.notify_all();
}

// --- the application's side ---

void ExtNet::roomStatus(EDF6CoopRoomStatus& out) {
    std::lock_guard<std::mutex> lock(mu_);
    out = {};
    out.size = sizeof(out);
    const bool in = !room_.empty() && !local_.empty() &&
                    std::binary_search(participants_.begin(), participants_.end(), local_) &&
                    std::binary_search(participants_.begin(), participants_.end(), host_);
    out.ready = in && running_ ? 1u : 0u;
    out.isHost = isHostLocked() ? 1u : 0u;
    out.peerCount = in ? static_cast<uint32_t>(roster_.size()) : 0u;
    out.rosterVersion = rosterVersion_;
    out.worldEpoch = worldEpoch_;
    copyPeer(out.local, local_);
    copyPeer(out.host, host_);
}

bool ExtNet::laneBusy(const LaneTx& t, uint64_t now) const { return t.busyUs && now - t.busyUs < kBusyGraceUs; }

uint32_t ExtNet::rttMs(const Session& s) const { return s.rttKnown ? static_cast<uint32_t>(s.srttMs + 0.5) : 0; }

uint32_t ExtNet::rtoMs(const Session& s, uint32_t sends) const {
    double base = s.rttKnown ? s.srttMs + std::max(4 * s.rttvarMs, 10.0) + opt_.coalesceUs / 1000.0
                             : static_cast<double>(opt_.initialRtoMs);
    base = std::clamp(base, static_cast<double>(opt_.minRtoMs), static_cast<double>(opt_.maxRtoMs));
    const uint32_t shift = std::min<uint32_t>(sends ? sends - 1 : 0, 5);
    return static_cast<uint32_t>(std::min(base * (1u << shift), static_cast<double>(opt_.maxRtoMs)));
}

bool ExtNet::peerStatus(uint64_t rosterVersion, uint32_t index, EDF6CoopPeerStatus& out) {
    std::lock_guard<std::mutex> lock(mu_);
    out = {};
    out.size = sizeof(out);
    if (rosterVersion != rosterVersion_ || index >= roster_.size()) return false;
    const std::string& id = roster_[index];
    copyPeer(out.id, id);
    const Peer* p = peerById(id);
    if (p) {
        out.state = p->state;
        out.generation = p->generation;
    }
    if (const Session* s = routeTo(id); s && s->established) {
        out.path = s->via == Via::Direct ? EDF6COOP_PATH_DIRECT : s->via == Via::Eos ? EDF6COOP_PATH_EOS : 0u;
        if (!isHostLocked() && id != host_) out.path |= EDF6COOP_PATH_RELAYED;
        out.rttMs = rttMs(*s);
        out.pendingBytes = static_cast<uint32_t>(backlogBytes(*s));
        out.pendingMessages = static_cast<uint32_t>(backlogMessages(*s));
    }
    return true;
}

bool ExtNet::poll(uint64_t rosterVersion, EDF6CoopExtensionMessage* messages, uint32_t maxMessages, uint8_t* buffer,
                  uint32_t bufferBytes, uint32_t& count) {
    count = 0;
    if (!messages || !buffer) return false;
    std::lock_guard<std::mutex> lock(mu_);
    if (rosterVersion != rosterVersion_) return false;
    uint32_t used = 0;
    const bool wasFull = inboxReliable_ >= opt_.inboxMessages;
    auto pop = [&] {
        const Queued& q = inbox_.front();
        if (!q.dead) {
            if (q.flags & EDF6COOP_EXTENSION_MESSAGE_STATE) stateQueued_.erase({q.src, q.key});
            else --inboxReliable_;
        }
        inbox_.pop_front();
        ++inboxBase_;
    };
    while (count < maxMessages && !inbox_.empty()) {
        const Queued& q = inbox_.front();
        const Peer* p = q.dead ? nullptr : peerById(q.src);
        const auto index = std::lower_bound(roster_.begin(), roster_.end(), q.src);
        if (!p || p->generation != q.generation || p->state == EDF6COOP_PEER_UNAVAILABLE || index == roster_.end() ||
            *index != q.src) {
            pop();
            continue;
        }
        const auto size = static_cast<uint32_t>(q.data.size());
        if (size > bufferBytes - used) break;
        memcpy(buffer + used, q.data.data(), size);
        messages[count] = {static_cast<uint32_t>(index - roster_.begin()), used, size, q.flags, q.key, q.lane,
                           q.generation};
        used += size;
        ++count;
        pop();
    }
    // The inbox had stopped taking messages: what waits at the senders may come now.
    if (wasFull && inboxReliable_ < opt_.inboxMessages) {
        const uint64_t now = nowUs();
        for (auto& [id, s] : sessions_)
            for (uint32_t lane = 0; lane <= kControlLane; ++lane) {
                s.rx[lane].busy = false;  // room again: the next ACK says so, and the sender resends at once
                drainHeld(s, lane, now);
                s.rx[lane].ackDue = true;
            }
        wake_ = true;
        cv_.notify_all();
    }
    return true;
}

uint32_t ExtNet::pollEvents(EDF6CoopPeerEvent* events, uint32_t maxEvents, uint32_t& count) {
    count = 0;
    if (!events) return 0;
    std::lock_guard<std::mutex> lock(mu_);
    if (eventsLost_) {
        eventsLost_ = false;
        return 2;
    }
    while (count < maxEvents && !events_.empty()) {
        events[count++] = events_.front();
        events_.pop_front();
    }
    return 1;
}

std::vector<std::string> ExtNet::unreachable() {
    std::lock_guard<std::mutex> lock(mu_);
    std::vector<std::string> out;
    if (!isHostLocked()) return out;
    const uint64_t now = nowUs();
    for (const auto& [id, since] : heardSinceUs_)
        if (now - since >= uint64_t{opt_.admitTimeoutMs} * 1000) out.push_back(id);
    return out;
}

Stats ExtNet::stats() {
    std::lock_guard<std::mutex> lock(mu_);
    return stats_;
}

uint64_t ExtNet::generationOf(const std::string& peer) {
    std::lock_guard<std::mutex> lock(mu_);
    const Peer* p = peerById(peer);
    return p && p->state != EDF6COOP_PEER_UNAVAILABLE ? p->generation : 0;
}

// --- the worker ---

void ExtNet::buildPackets(Session& s, uint64_t now, bool force, std::vector<Outgoing>& out) {
    std::vector<uint8_t> cur;
    size_t frames = 0;
    bool probe = false;  // this packet carries a HELLO or PING: also sent over an unproven direct link
    const bool directProven = s.directProvenUs && now - s.directProvenUs <= kDirectProofUs;
    auto begin = [&] {
        cur.clear();
        cur.reserve(kMtu);
        Writer w{cur};
        w.u8(kMagic);
        w.u8(kWireVersion);
        w.u16(0);
        w.u64(s.local);
        w.u64(s.remote);
        frames = 0;
    };
    auto finish = [&] {
        if (frames) out.push_back({s.peer, cur, s.local, probe, directProven});
        probe = false;
        begin();
    };
    auto add = [&](const uint8_t* f, size_t n) {
        if (cur.size() + n > kMtu) finish();
        cur.insert(cur.end(), f, f + n);
        ++frames;
    };
    begin();
    if (!s.established) {
        // Every helloIntervalMs, and at once when the peer just spoke to us (force) and must learn our id.
        if (!force && s.lastHelloUs && now - s.lastHelloUs < uint64_t{opt_.helloIntervalMs} * 1000) {
            s.flushAtUs = 0;
            return;
        }
        std::vector<uint8_t> f;
        Writer w{f};
        w.u8(kHello);
        w.u32(kProtocol);
        w.u8(static_cast<uint8_t>(std::min<size_t>(room_.size(), 255)));
        w.bytes(reinterpret_cast<const uint8_t*>(room_.data()), std::min<size_t>(room_.size(), 255));
        add(f.data(), f.size());
        s.lastHelloUs = now;
        probe = true;
        finish();
        s.flushAtUs = 0;
        return;
    }
    if (s.pongDue) {
        uint8_t f[9] = {kPong};
        memcpy(f + 1, &s.pongTime, 8);
        add(f, sizeof(f));
        s.pongDue = false;
    }
    if (!s.lastPingUs || now - s.lastPingUs >= uint64_t{opt_.pingIntervalMs} * 1000) {
        uint8_t f[10] = {kPing};
        memcpy(f + 1, &now, 8);
        f[9] = s.heardDirectUs && now - s.heardDirectUs <= kDirectProofUs ? kPingHeardDirect : 0;
        add(f, sizeof(f));
        s.lastPingUs = now;
        probe = true;
        // A lane that refuses says so again with every PING, so its sender knows it is busy, not stalled.
        for (LaneRx& rx : s.rx)
            if (rx.busy) rx.ackDue = true;
    }
    for (uint32_t lane = 0; lane <= kControlLane; ++lane) {
        LaneRx& rx = s.rx[lane];
        if (!rx.ackDue) continue;
        rx.ackDue = false;
        std::vector<uint8_t> f;
        Writer w{f};
        w.u8(kAck);
        w.u8(static_cast<uint8_t>(lane | (rx.busy ? kAckBusy : 0)));
        w.u32(rx.expected - 1);
        std::vector<std::pair<uint32_t, uint16_t>> ranges;
        for (const auto& [seq, m] : rx.held) {
            if (!ranges.empty() && ranges.back().first + ranges.back().second == seq && ranges.back().second < 0xFFFF)
                ++ranges.back().second;
            else if (ranges.size() < kMaxAckRanges)
                ranges.emplace_back(seq, uint16_t{1});
            else
                break;
        }
        w.u8(static_cast<uint8_t>(ranges.size()));
        for (const auto& [first, count] : ranges) {
            w.u32(first);
            w.u16(count);
        }
        add(f.data(), f.size());
    }
    // Reliable frames: those due again first, then new ones while the window has room, lanes taking turns.
    size_t inflightBytes = 0, inflightMessages = 0;
    for (const LaneTx& t : s.tx)
        for (const OutMsg& m : t.queue)
            if (m.sentUs) {
                inflightBytes += m.frame.size();
                ++inflightMessages;
            }
    auto sendFrame = [&](uint32_t lane, OutMsg& m) {
        const bool first = !m.sentUs;
        m.sentUs = now;
        if (first) m.firstUs = now;
        ++m.sends;
        if (!first) ++stats_.retransmits;
        if (first && opt_.testDropLaneOnce == static_cast<int>(lane) && testDropped_.insert({lane, m.seq}).second)
            return;  // tests: this frame's first transmission is lost
        add(m.frame.data(), m.frame.size());
    };
    // Sent frames are a prefix of each lane's queue, unsent ones the rest: one pass each, no rescans. A lane whose
    // receiver says busy sends only its oldest frame again (a probe), and nothing new.
    std::array<size_t, kLanes + 1> unsent{};
    for (uint32_t lane = 0; lane <= kControlLane; ++lane) {
        auto& q = s.tx[lane].queue;
        const bool busy = laneBusy(s.tx[lane], now);
        size_t i = 0;
        for (; i < q.size() && q[i].sentUs; ++i)
            if ((!busy || i == 0) && now - q[i].sentUs >= uint64_t{rtoMs(s, q[i].sends)} * 1000) sendFrame(lane, q[i]);
        unsent[lane] = busy ? q.size() : i;
    }
    bool more = true;
    while (more) {
        more = false;
        for (uint32_t lane = 0; lane <= kControlLane; ++lane) {
            auto& q = s.tx[lane].queue;
            if (unsent[lane] >= q.size()) continue;
            OutMsg& m = q[unsent[lane]];
            if (inflightMessages >= opt_.windowMessages || inflightBytes + m.frame.size() > opt_.windowBytes) continue;
            inflightBytes += m.frame.size();
            ++inflightMessages;
            sendFrame(lane, m);
            ++unsent[lane];
            more = true;  // one per lane per turn
        }
    }
    for (auto& [key, f] : s.stateOut) add(f.data(), f.size());
    s.stateOut.clear();
    finish();
    s.flushAtUs = 0;
}

uint64_t ExtNet::tickLocked(uint64_t now, std::vector<Outgoing>& out) {
    uint64_t next = now + 100000;  // at least every 100 ms
    introduceLocked(now);
    for (auto& [id, s] : sessions_) {
        if (s.established && s.lastRecvUs && now - s.lastRecvUs > uint64_t{opt_.peerTimeoutMs} * 1000) {
            logf("EXT nothing heard from %s for %u ms: its session ends", id.c_str(), opt_.peerTimeoutMs);
            endSession(s, EDF6COOP_PEER_REASON_TIMEOUT, true);
        }
        if (s.established) {
            // A lane whose oldest frame is unacknowledged this long ends the session (STALLED), unless its receiver
            // said lately that it refuses more (busy): backpressure from a receiver that does not read is not a fault.
            bool stalled = false;
            for (const LaneTx& t : s.tx) {
                if (t.queue.empty() || !t.queue.front().firstUs) continue;
                if (laneBusy(t, now)) continue;  // said busy lately (repeated with every PING while it lasts)
                const uint64_t since = std::max(t.queue.front().firstUs, t.busyEndUs);
                stalled = stalled || now - since > uint64_t{opt_.stallTimeoutMs} * 1000;
            }
            if (stalled) {
                logf("EXT %s acknowledged nothing for %u ms while it was heard: its session starts again", id.c_str(),
                     opt_.stallTimeoutMs);
                endSession(s, EDF6COOP_PEER_REASON_STALLED, true);
            }
        }
        bool due = s.flushAtUs && s.flushAtUs <= now;
        if (!s.established) {
            const uint64_t at = s.lastHelloUs + uint64_t{opt_.helloIntervalMs} * 1000;
            due = due || !s.lastHelloUs || at <= now;
        } else {
            due = due || !s.lastPingUs || s.lastPingUs + uint64_t{opt_.pingIntervalMs} * 1000 <= now;
            for (uint32_t lane = 0; lane <= kControlLane && !due; ++lane) {
                const bool busy = laneBusy(s.tx[lane], now);
                for (const OutMsg& m : s.tx[lane].queue) {
                    if (!m.sentUs) break;
                    if (m.sentUs + uint64_t{rtoMs(s, m.sends)} * 1000 <= now) { due = true; break; }
                    if (busy) break;
                }
            }
        }
        if (due) buildPackets(s, now, s.flushAtUs && s.flushAtUs <= now, out);
        // When to look again.
        if (s.flushAtUs) next = std::min(next, s.flushAtUs);
        if (!s.established) {
            next = std::min(next, s.lastHelloUs + uint64_t{opt_.helloIntervalMs} * 1000);
        } else {
            next = std::min(next, s.lastPingUs + uint64_t{opt_.pingIntervalMs} * 1000);
            for (const LaneTx& t : s.tx) {
                const bool busy = laneBusy(t, now);
                for (const OutMsg& m : t.queue) {
                    if (!m.sentUs) break;
                    next = std::min(next, m.sentUs + uint64_t{rtoMs(s, m.sends)} * 1000);
                    if (busy) break;
                }
            }
        }
    }
    return std::max(next, now + 200);
}

void ExtNet::run() {
    std::unique_lock<std::mutex> lock(mu_);
    while (running_) {
        const uint64_t now = nowUs();
        std::vector<Outgoing> out;
        const uint64_t next = tickLocked(now, out);
        if (!out.empty()) {
            lock.unlock();
            std::shared_ptr<Carrier> eos, direct;
            {
                std::lock_guard<std::mutex> c(carrierMu_);
                eos = eos_;
                direct = direct_;
            }
            std::vector<Via> used(out.size(), Via::None);
            for (size_t i = 0; i < out.size(); ++i) {
                const Outgoing& o = out[i];
                if (opt_.testDropRate > 0) {
                    dropRng_ = dropRng_ * 1664525u + 1013904223u;
                    if ((dropRng_ >> 8) % 1000000 < static_cast<uint32_t>(opt_.testDropRate * 1000000)) {
                        used[i] = Via::Eos;  // lost on the way (counted as sent)
                        continue;
                    }
                }
                // Direct only once the peer said it hears our direct packets (a link that carries one way only
                // stays on EOS), or when EOS is not there. Until then a HELLO / PING also goes over the direct
                // link as a probe, so the peer can say so.
                const bool directUp = direct && direct->usable(o.peer);
                const bool eosUp = eos && eos->usable(o.peer);
                if (directUp && (o.directProven || !eosUp) && direct->send(o.peer, o.data.data(), o.data.size())) {
                    used[i] = Via::Direct;
                } else if (eosUp && eos->send(o.peer, o.data.data(), o.data.size())) {
                    used[i] = Via::Eos;
                    if (directUp && o.probe && !o.directProven) direct->send(o.peer, o.data.data(), o.data.size());
                }
            }
            lock.lock();
            for (size_t i = 0; i < out.size(); ++i) {
                ++stats_.packetsOut;
                stats_.bytesOut += out[i].data.size();
                if (used[i] == Via::Direct) ++stats_.packetsDirect;
                else if (used[i] == Via::Eos) ++stats_.packetsEos;
                else ++stats_.packetsLost;
                Session* s = sessionFor(out[i].peer);
                if (s && s->local == out[i].local && used[i] != Via::None) {
                    if (s->via != used[i])
                        logf("EXT route to %s: %s", out[i].peer.c_str(), viaName(used[i]));
                    s->via = used[i];
                    s->lastSendUs = nowUs();
                }
            }
            continue;
        }
        wake_ = false;
        cv_.wait_until(lock,
                       std::chrono::steady_clock::time_point(std::chrono::duration_cast<
                           std::chrono::steady_clock::duration>(std::chrono::microseconds(next))),
                       [&] { return wake_ || !running_; });
    }
}

// --- the bound instance ---

namespace {
// Never freed: an instance it still held would join its worker at unload, under the loader lock.
std::atomic<std::shared_ptr<ExtNet>>& bound() {
    static auto* slot = new std::atomic<std::shared_ptr<ExtNet>>();
    return *slot;
}
}  // namespace
void bindExtNet(std::shared_ptr<ExtNet> net) { bound().store(std::move(net)); }
std::shared_ptr<ExtNet> boundExtNet() { return bound().load(); }

}  // namespace dn::ext
