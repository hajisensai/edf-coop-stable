// The extension sessions (src/ext_net.h, extension ABI v3): per-peer readiness and generations over any carrier,
// lanes, coalescing, host fan-out and backpressure, between real ExtNet instances. The carriers are an in-memory
// fabric (delay, loss, carriers going down) and the real DirectNet over loopback UDP (the direct carrier and the
// wire numbers). Prints the numbers the PR quotes ("NUMBERS ...").
#include "../src/direct_net.h"
#include "../src/ext_net.h"
#include "../src/extension_bridge.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <thread>
#include <tuple>
#include <vector>
#include "loopback_guard.h"

extern "C" uint32_t EDF6COOP_CALL EDF6CoopGetExtensionApi(uint32_t, uint32_t, EDF6CoopExtensionApi*) noexcept;

namespace {
using dn::ext::ExtNet;
using dn::ext::Via;
int failures = 0, checks = 0;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL line %d: %s\n", __LINE__, #x); fflush(stdout); } } while (0)
const std::string H = "0002aaaaaaaaaaaaaaaaaaaaaaaaaaaa";
const std::string A = "0002bbbbbbbbbbbbbbbbbbbbbbbbbbbb";
const std::string B = "0002cccccccccccccccccccccccccccc";

uint64_t nowUs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool waitFor(const std::function<bool()>& predicate, unsigned timeoutMs = 5000) {
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    do {
        if (predicate()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    } while (std::chrono::steady_clock::now() < end);
    return predicate();
}
void sleepMs(unsigned ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

// --- the in-memory fabric: every node's carriers, with delay, loss and carriers that go down ---
class Fabric {
public:
    explicit Fabric(uint32_t delayUs = 0) : delayUs_(delayUs) { thread_ = std::thread([this] { run(); }); }
    ~Fabric() {
        {
            std::lock_guard<std::mutex> lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        thread_.join();
    }
    void attach(const std::string& id, ExtNet* net) {
        std::lock_guard<std::mutex> lock(mu_);
        nodes_[id] = net;
    }
    void detach(const std::string& id) {
        std::unique_lock<std::mutex> lock(mu_);
        nodes_.erase(id);
        cv_.wait(lock, [&] { return !delivering_; });  // nothing is handed to it any more
    }
    // A carrier `via` is down between the two (usable() false both ways).
    void down(Via via, const std::string& a, const std::string& b, bool on) {
        std::lock_guard<std::mutex> lock(mu_);
        auto key = std::make_tuple(via, std::min(a, b), std::max(a, b));
        if (on) down_.insert(key);
        else down_.erase(key);
    }
    // Everything between the two is lost (on every carrier), and the carriers do not know it (as EOS would not).
    void cut(const std::string& a, const std::string& b, bool on) {
        std::lock_guard<std::mutex> lock(mu_);
        auto key = std::make_pair(std::min(a, b), std::max(a, b));
        if (on) cut_.insert(key);
        else cut_.erase(key);
    }
    // One direction only.
    void cutOneWay(const std::string& from, const std::string& to, bool on) {
        std::lock_guard<std::mutex> lock(mu_);
        if (on) oneWay_.insert({from, to});
        else oneWay_.erase({from, to});
    }
    // One direction of one carrier only (UDP that leaves one side but not the other): usable() still says yes.
    void cutOneWayVia(Via via, const std::string& from, const std::string& to, bool on) {
        std::lock_guard<std::mutex> lock(mu_);
        if (on) oneWayVia_.insert(std::make_tuple(via, from, to));
        else oneWayVia_.erase(std::make_tuple(via, from, to));
    }
    bool usable(Via via, const std::string& self, const std::string& peer) {
        std::lock_guard<std::mutex> lock(mu_);
        return nodes_.count(peer) && !down_.count(std::make_tuple(via, std::min(self, peer), std::max(self, peer)));
    }
    bool send(Via via, const std::string& self, const std::string& peer, const uint8_t* data, size_t size) {
        std::lock_guard<std::mutex> lock(mu_);
        if (!nodes_.count(peer) || down_.count(std::make_tuple(via, std::min(self, peer), std::max(self, peer))))
            return false;
        ++packets_[{self, peer}];
        bytes_[{self, peer}] += size;
        if (cut_.count({std::min(self, peer), std::max(self, peer)}) || oneWay_.count({self, peer}) ||
            oneWayVia_.count(std::make_tuple(via, self, peer)))
            return true;
        queue_.emplace(nowUs() + delayUs_, Packet{via, self, peer, std::vector<uint8_t>(data, data + size)});
        cv_.notify_all();
        return true;
    }
    uint64_t packets(const std::string& from, const std::string& to) {
        std::lock_guard<std::mutex> lock(mu_);
        return packets_[{from, to}];
    }
    uint64_t bytes(const std::string& from, const std::string& to) {
        std::lock_guard<std::mutex> lock(mu_);
        return bytes_[{from, to}];
    }

private:
    struct Packet {
        Via via;
        std::string src, dst;
        std::vector<uint8_t> data;
    };
    void run() {
        std::unique_lock<std::mutex> lock(mu_);
        while (!stop_) {
            if (queue_.empty()) {
                cv_.wait(lock);
                continue;
            }
            const uint64_t at = queue_.begin()->first;
            const uint64_t now = nowUs();
            if (at > now) {
                cv_.wait_for(lock, std::chrono::microseconds(at - now));
                continue;
            }
            Packet p = std::move(queue_.begin()->second);
            queue_.erase(queue_.begin());
            auto node = nodes_.find(p.dst);
            if (node == nodes_.end()) continue;
            ExtNet* net = node->second;
            delivering_ = true;
            lock.unlock();
            net->onDatagram(p.via, p.src, p.data.data(), p.data.size());
            lock.lock();
            delivering_ = false;
            cv_.notify_all();
        }
    }
    uint32_t delayUs_;
    std::mutex mu_;
    std::condition_variable cv_;
    std::multimap<uint64_t, Packet> queue_;
    std::map<std::string, ExtNet*> nodes_;
    std::set<std::tuple<Via, std::string, std::string>> down_;
    std::set<std::pair<std::string, std::string>> cut_, oneWay_;
    std::set<std::tuple<Via, std::string, std::string>> oneWayVia_;
    std::map<std::pair<std::string, std::string>, uint64_t> packets_, bytes_;
    bool delivering_ = false;
    bool stop_ = false;
    std::thread thread_;
};

class FabricCarrier final : public dn::ext::Carrier {
public:
    FabricCarrier(Fabric& fabric, Via via, std::string self) : fabric_(fabric), via_(via), self_(std::move(self)) {}
    bool usable(const std::string& peer) override { return fabric_.usable(via_, self_, peer); }
    bool send(const std::string& peer, const uint8_t* data, size_t size) override {
        return fabric_.send(via_, self_, peer, data, size);
    }

private:
    Fabric& fabric_;
    Via via_;
    std::string self_;
};

struct Got {
    std::string peer;
    uint32_t lane = 0, flags = 0, key = 0;
    uint64_t generation = 0;
    std::vector<uint8_t> data;
};

// One member: its ExtNet and what the application side would do with the ABI.
struct Node {
    std::string id;
    std::unique_ptr<ExtNet> net;
    Fabric* fabric = nullptr;
    Node(const std::string& who, Fabric& f, dn::ext::Options options = {}, bool direct = false) : id(who), fabric(&f) {
        net = std::make_unique<ExtNet>(options);
        net->setCarrier(Via::Eos, std::make_shared<FabricCarrier>(f, Via::Eos, id));
        if (direct) net->setCarrier(Via::Direct, std::make_shared<FabricCarrier>(f, Via::Direct, id));
        net->setLocalUser(id);
        f.attach(id, net.get());
        net->start();
    }
    ~Node() {
        fabric->detach(id);
        net->stop();
    }
    EDF6CoopRoomStatus room() {
        EDF6CoopRoomStatus r{};
        r.size = sizeof(r);
        net->roomStatus(r);
        return r;
    }
    EDF6CoopPeerStatus status(const std::string& peer) {
        const auto r = room();
        for (uint32_t i = 0; i < r.peerCount; ++i) {
            EDF6CoopPeerStatus s{};
            s.size = sizeof(s);
            if (net->peerStatus(r.rosterVersion, i, s) && peer == s.id.id) return s;
        }
        return {};
    }
    bool ready(const std::string& peer) { return status(peer).state == EDF6COOP_PEER_READY; }
    uint64_t gen(const std::string& peer) { return status(peer).generation; }
    uint32_t send(const std::string& peer, uint32_t lane, const std::vector<uint8_t>& data, uint32_t maxMessages = 0,
                  uint32_t maxBytes = 0) {
        return net->send(gen(peer), peer, lane, data.data(), static_cast<uint32_t>(data.size()), maxBytes,
                         maxMessages);
    }
    uint32_t state(const std::string& peer, uint32_t key, const std::vector<uint8_t>& data) {
        return net->sendState(gen(peer), peer, key, data.data(), static_cast<uint32_t>(data.size()));
    }
    std::vector<Got> poll() {
        std::vector<Got> out;
        const auto r = room();
        std::vector<EDF6CoopExtensionMessage> m(256);
        std::vector<uint8_t> buffer(256 * 1024);
        for (;;) {
            uint32_t count = 0;
            if (!net->poll(r.rosterVersion, m.data(), static_cast<uint32_t>(m.size()), buffer.data(),
                           static_cast<uint32_t>(buffer.size()), count) || !count)
                break;
            for (uint32_t i = 0; i < count; ++i) {
                EDF6CoopPeerStatus s{};
                s.size = sizeof(s);
                net->peerStatus(r.rosterVersion, m[i].peer, s);
                out.push_back({s.id.id, m[i].lane, m[i].flags, m[i].key, m[i].generation,
                               std::vector<uint8_t>(buffer.begin() + m[i].offset,
                                                    buffer.begin() + m[i].offset + m[i].bytes)});
            }
        }
        return out;
    }
    std::vector<EDF6CoopPeerEvent> events() {
        std::vector<EDF6CoopPeerEvent> out(64);
        uint32_t count = 0;
        net->pollEvents(out.data(), static_cast<uint32_t>(out.size()), count);
        out.resize(count);
        return out;
    }
};

void enterRoom(std::initializer_list<Node*> nodes, const std::string& host, uint64_t world = 1) {
    std::vector<std::string> ids;
    for (Node* n : nodes) ids.push_back(n->id);
    for (Node* n : nodes) n->net->setRoom("room-1", host, ids, ids, world);
}
bool allReady(std::initializer_list<Node*> nodes) {
    for (Node* a : nodes)
        for (Node* b : nodes)
            if (a != b && !a->ready(b->id)) return false;
    return true;
}
std::vector<uint8_t> bytesOf(uint32_t v, size_t size = 4) {
    std::vector<uint8_t> out(std::max<size_t>(size, 4));
    memcpy(out.data(), &v, 4);
    return out;
}
uint32_t valueOf(const std::vector<uint8_t>& d) {
    uint32_t v = 0;
    if (d.size() >= 4) memcpy(&v, d.data(), 4);
    return v;
}
// Polls `node` until `want` messages from `peer` came (in order), collecting them.
std::vector<Got> collect(Node& node, size_t want, unsigned timeoutMs = 5000) {
    std::vector<Got> out;
    waitFor([&] {
        for (auto& g : node.poll()) out.push_back(std::move(g));
        return out.size() >= want;
    }, timeoutMs);
    return out;
}

// --- 1. zero configuration: everything over EOS alone (no direct link anywhere) ---
void zeroConfigOverEos() {
    Fabric fabric(2000);
    Node h(H, fabric), a(A, fabric), b(B, fabric);
    enterRoom({&h, &a, &b}, H);
    CHECK(waitFor([&] { return allReady({&h, &a, &b}); }));
    CHECK(h.room().ready && h.room().isHost && !a.room().isHost && a.room().peerCount == 2);
    CHECK(h.status(A).path == EDF6COOP_PATH_EOS);
    CHECK(a.status(B).path == (EDF6COOP_PATH_EOS | EDF6COOP_PATH_RELAYED));
    // Host to joiner, joiner to host, joiner to joiner (relayed by the host), in order per lane.
    for (uint32_t i = 0; i < 50; ++i) {
        CHECK(h.send(A, 0, bytesOf(i)) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
        CHECK(a.send(H, 1, bytesOf(1000 + i)) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
        CHECK(a.send(B, 2, bytesOf(2000 + i)) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    }
    auto atA = collect(a, 50), atH = collect(h, 50), atB = collect(b, 50);
    CHECK(atA.size() == 50 && atH.size() == 50 && atB.size() == 50);
    bool ordered = true;
    for (uint32_t i = 0; i < 50 && i < atA.size() && i < atH.size() && i < atB.size(); ++i) {
        ordered = ordered && valueOf(atA[i].data) == i && atA[i].peer == H && atA[i].lane == 0;
        ordered = ordered && valueOf(atH[i].data) == 1000 + i && atH[i].peer == A && atH[i].lane == 1;
        ordered = ordered && valueOf(atB[i].data) == 2000 + i && atB[i].peer == A && atB[i].lane == 2;
        ordered = ordered && atB[i].generation == b.gen(A);
    }
    CHECK(ordered);
    // Fan-out: a joiner sends one copy, the host delivers it and fans it out.
    const uint64_t before = fabric.packets(A, H);
    CHECK(a.net->broadcast(a.room().rosterVersion, 3, bytesOf(77).data(), 4, 0, 0) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    auto bh = collect(h, 1), bb = collect(b, 1);
    CHECK(bh.size() == 1 && bh[0].peer == A && (bh[0].flags & EDF6COOP_EXTENSION_MESSAGE_BROADCAST) && valueOf(bh[0].data) == 77);
    CHECK(bb.size() == 1 && bb[0].peer == A && (bb[0].flags & EDF6COOP_EXTENSION_MESSAGE_BROADCAST) && bb[0].lane == 3);
    CHECK(fabric.packets(A, H) - before <= 3);  // one copy up (and acknowledgements), not one per member
    CHECK(h.net->broadcast(h.room().rosterVersion, 0, bytesOf(88).data(), 4, 0, 0) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    CHECK(collect(a, 1).size() == 1 && collect(b, 1).size() == 1);
    CHECK(h.net->broadcast(h.room().rosterVersion + 1, 0, bytesOf(1).data(), 4, 0, 0) == EDF6COOP_EXTENSION_SEND_STALE);
    printf("zero config over EOS: ready, relayed, fan-out\n");
}

// --- 2. the direct link is the better path when it is up; switching never changes a generation ---
void directPreferredWithoutReset() {
    Fabric fabric(1000);
    Node h(H, fabric, {}, true), a(A, fabric, {}, true);
    fabric.down(Via::Direct, H, A, true);  // UDP does not get through: the base path carries everything
    enterRoom({&h, &a}, H);
    CHECK(waitFor([&] { return allReady({&h, &a}); }));
    const uint64_t g = a.gen(H), gh = h.gen(A);
    CHECK(h.send(A, 0, bytesOf(1)) == EDF6COOP_EXTENSION_SEND_ACCEPTED && collect(a, 1).size() == 1);
    CHECK(a.status(H).path == EDF6COOP_PATH_EOS);
    fabric.down(Via::Direct, H, A, false);  // the direct link came up
    CHECK(h.send(A, 0, bytesOf(2)) == EDF6COOP_EXTENSION_SEND_ACCEPTED && collect(a, 1).size() == 1);
    CHECK(waitFor([&] { return h.status(A).path == EDF6COOP_PATH_DIRECT && a.status(H).path == EDF6COOP_PATH_DIRECT; }));
    fabric.down(Via::Direct, H, A, true);  // ...and went down again
    for (uint32_t i = 0; i < 20; ++i) CHECK(h.send(A, 0, bytesOf(100 + i)) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    auto got = collect(a, 20);
    CHECK(got.size() == 20 && valueOf(got.front().data) == 100 && valueOf(got.back().data) == 119);
    CHECK(waitFor([&] { return h.status(A).path == EDF6COOP_PATH_EOS; }));
    CHECK(a.gen(H) == g && h.gen(A) == gh);
    CHECK(a.events().size() == 1 && h.events().size() == 1);  // READY once each, nothing else
    printf("direct preferred, EOS fallback, generations kept\n");
}

// --- 3. one peer's link failing resets that peer only ---
void onePeerFailsAlone() {
    Fabric fabric(1000);
    dn::ext::Options o;
    o.peerTimeoutMs = 1500;
    Node h(H, fabric, o), a(A, fabric, o), b(B, fabric, o);
    enterRoom({&h, &a, &b}, H);
    CHECK(waitFor([&] { return allReady({&h, &a, &b}); }));
    h.events(); a.events(); b.events();
    const uint64_t hA = h.gen(A), aH = a.gen(H), aB = a.gen(B);
    fabric.cut(H, B, true);
    // H and A keep talking the whole time.
    uint32_t sent = 0;
    std::vector<Got> atA;
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(2500);
    while (std::chrono::steady_clock::now() < end) {
        if (h.send(A, 0, bytesOf(sent)) == EDF6COOP_EXTENSION_SEND_ACCEPTED) ++sent;
        for (auto& g : a.poll()) atA.push_back(std::move(g));
        sleepMs(20);
    }
    for (auto& g : collect(a, sent - atA.size())) atA.push_back(std::move(g));
    CHECK(atA.size() == sent && sent > 50);
    CHECK(h.gen(A) == hA && a.gen(H) == aH && h.ready(A) && a.ready(H));
    CHECK(!h.ready(B) && !a.ready(B));
    auto he = h.events();
    CHECK(he.size() == 1 && he[0].kind == EDF6COOP_PEER_EVENT_DOWN && he[0].reason == EDF6COOP_PEER_REASON_TIMEOUT &&
          B == he[0].id.id);
    auto ae = a.events();
    CHECK(ae.size() == 1 && ae[0].kind == EDF6COOP_PEER_EVENT_DOWN && B == ae[0].id.id && ae[0].generation == aB);
    // A message to B of the generation that ended is STALE, not lost silently.
    CHECK(a.net->send(aB, B, 0, bytesOf(1).data(), 4, 0, 0) != EDF6COOP_EXTENSION_SEND_ACCEPTED);
    fabric.cut(H, B, false);
    CHECK(waitFor([&] { return allReady({&h, &a, &b}); }));
    CHECK(a.gen(B) != aB && a.gen(H) == aH && h.gen(A) == hA);
    CHECK(a.net->send(aB, B, 0, bytesOf(1).data(), 4, 0, 0) == EDF6COOP_EXTENSION_SEND_STALE);
    CHECK(a.send(B, 0, bytesOf(9)) == EDF6COOP_EXTENSION_SEND_ACCEPTED && collect(b, 1).size() == 1);
    printf("one peer down: %u messages H->A meanwhile, A and H untouched\n", sent);
}

// --- 4. a member whose game thread stands still for 10 s (EOS neither sends nor reads) keeps its sessions ---
void tenSecondStall() {
    Fabric fabric(1000);
    Node h(H, fabric), a(A, fabric), b(B, fabric);  // default timeouts
    enterRoom({&h, &a, &b}, H);
    CHECK(waitFor([&] { return allReady({&h, &a, &b}); }));
    h.events(); a.events(); b.events();
    const uint64_t g1 = h.gen(A), g2 = a.gen(H), g3 = b.gen(A);
    fabric.cut(H, A, true);
    for (uint32_t i = 0; i < 100; ++i) CHECK(h.send(A, 0, bytesOf(i)) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    sleepMs(10000);
    CHECK(h.ready(A) && a.ready(H) && b.ready(A));
    fabric.cut(H, A, false);
    auto got = collect(a, 100, 8000);
    CHECK(got.size() == 100 && !got.empty() && valueOf(got.back().data) == 99);
    CHECK(h.gen(A) == g1 && a.gen(H) == g2 && b.gen(A) == g3);
    CHECK(h.events().empty() && a.events().empty() && b.events().empty());
    printf("10 s stall: sessions kept, 100 queued messages delivered afterwards\n");
}

// --- 5. lanes: a loss on one lane holds back nothing on another ---
struct Latency {
    double p50 = 0, p95 = 0, p99 = 0, max = 0;
    size_t n = 0;
};
Latency summarize(std::vector<double> v) {
    Latency l;
    if (v.empty()) return l;
    std::sort(v.begin(), v.end());
    auto at = [&](double q) { return v[std::min(v.size() - 1, static_cast<size_t>(q * static_cast<double>(v.size())))]; };
    l = {at(0.5), at(0.95), at(0.99), v.back(), v.size()};
    return l;
}
// Two 30 Hz streams H->A for `ms`; stream 2 on `laneB`. Returns the two streams' latencies.
std::pair<Latency, Latency> streams(dn::ext::Options o, uint32_t laneB, unsigned ms) {
    Fabric fabric(0);
    Node h(H, fabric, o), a(A, fabric);
    enterRoom({&h, &a}, H);
    waitFor([&] { return allReady({&h, &a}); });
    std::vector<double> l1, l2;
    std::atomic<bool> done{false};
    std::thread reader([&] {
        while (!done) {
            for (auto& g : a.poll()) {
                uint64_t t = 0;
                memcpy(&t, g.data.data() + 4, 8);
                (g.lane == 0 ? l1 : l2).push_back(static_cast<double>(nowUs() - t) / 1000.0);
            }
            sleepMs(1);
        }
    });
    const auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
    while (std::chrono::steady_clock::now() < end) {
        for (uint32_t lane : {0u, laneB}) {
            std::vector<uint8_t> d(32);
            const uint64_t t = nowUs();
            const uint32_t tag = lane;
            memcpy(d.data(), &tag, 4);
            memcpy(d.data() + 4, &t, 8);
            // Two streams on one lane are told apart by the reader by their lane only: mark the second.
            h.net->send(h.gen(A), A, lane == laneB && laneB == 0 ? 0 : lane, d.data(), 32, 0, 0);
        }
        h.net->flush();
        sleepMs(33);
    }
    sleepMs(1500);
    done = true;
    reader.join();
    if (laneB == 0) {  // one lane: split by order (they alternate)
        std::vector<double> all = l1;
        l1.clear();
        l2.clear();
        for (size_t i = 0; i < all.size(); ++i) (i % 2 ? l2 : l1).push_back(all[i]);
    }
    return {summarize(l1), summarize(l2)};
}
void lanesWithoutHeadOfLine() {
    // Every first transmission on lane 0 is lost: lane 0 waits for repairs, lane 1 must not.
    dn::ext::Options lossy;
    lossy.testDropLaneOnce = 0;
    auto [a0, b1] = streams(lossy, 1, 3000);
    auto [a0s, b0s] = streams(lossy, 0, 3000);
    printf("NUMBERS lanes (lane 0 loses every first send): stream on lane 0 p50 %.1f p95 %.1f ms; other stream on "
           "lane 1 p50 %.1f p95 %.1f p99 %.1f max %.1f ms (n=%zu); same two streams both on lane 0: second p50 %.1f "
           "p95 %.1f ms\n",
           a0.p50, a0.p95, b1.p50, b1.p95, b1.p99, b1.max, b1.n, b0s.p50, b0s.p95);
    CHECK(b1.n > 40 && a0.n > 40);
    CHECK(b1.p95 < 20.0);          // nothing held back
    CHECK(a0.p50 > 40.0);          // ...while lane 0 waited for every repair
    CHECK(b0s.p50 > 40.0);         // the same stream on the lossy lane waits too (what one ordered domain did)
    // The v2 baseline's condition: 5% of packets lost, two 30 Hz streams.
    dn::ext::Options five;
    five.testDropRate = 0.05;
    auto [r0, r1] = streams(five, 1, 6000);
    printf("NUMBERS 5%% loss, two 30 Hz streams on two lanes: A p50 %.1f p95 %.1f p99 %.1f max %.1f (n=%zu); "
           "B p50 %.1f p95 %.1f p99 %.1f max %.1f (n=%zu) ms\n",
           r0.p50, r0.p95, r0.p99, r0.max, r0.n, r1.p50, r1.p95, r1.p99, r1.max, r1.n);
    CHECK(r0.n > 80 && r1.n > 80);
}

// --- 6. coalescing: many small messages share packets ---
void coalescing() {
    Fabric fabric(0);
    Node h(H, fabric), a(A, fabric);
    enterRoom({&h, &a}, H);
    CHECK(waitFor([&] { return allReady({&h, &a}); }));
    sleepMs(50);
    const uint64_t p0 = fabric.packets(H, A), b0 = fabric.bytes(H, A);
    const uint64_t q0 = fabric.packets(A, H), c0 = fabric.bytes(A, H);
    std::vector<uint8_t> d(32, 7);
    for (uint32_t i = 0; i < 1000; ++i) CHECK(h.net->send(h.gen(A), A, i % 8, d.data(), 32, 0, 0) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    auto got = collect(a, 1000);
    CHECK(got.size() == 1000);
    sleepMs(100);
    const uint64_t packets = fabric.packets(H, A) - p0, bytes = fabric.bytes(H, A) - b0;
    printf("NUMBERS coalescing (in memory, 1000 x 32 B, 8 lanes): sender %llu packets %llu bytes; receiver acks %llu "
           "packets %llu bytes\n",
           static_cast<unsigned long long>(packets), static_cast<unsigned long long>(bytes),
           static_cast<unsigned long long>(fabric.packets(A, H) - q0), static_cast<unsigned long long>(fabric.bytes(A, H) - c0));
    CHECK(packets < 100 && bytes < 60000);
}

// --- 7. backpressure: WOULD_BLOCK for one peer, nobody else touched; sendState says when it drops ---
void backpressure() {
    Fabric fabric(1000);
    dn::ext::Options o;
    o.inboxMessages = 64;
    o.stateBytesPerSecond = 20000;
    o.relayCeilingMessages = 200;
    Node h(H, fabric, o), a(A, fabric, o), b(B, fabric, o);
    enterRoom({&h, &a, &b}, H);
    CHECK(waitFor([&] { return allReady({&h, &a, &b}); }));
    h.events(); a.events(); b.events();
    const uint64_t gA = h.gen(A), gB = h.gen(B);
    // B's application reads nothing: its inbox fills, its acknowledgements stop, H's sends to it block.
    uint32_t accepted = 0, blocked = 0;
    for (uint32_t i = 0; i < 400; ++i) {
        const uint32_t r = h.send(B, 0, bytesOf(i), 100);
        if (r == EDF6COOP_EXTENSION_SEND_ACCEPTED) ++accepted;
        else if (r == EDF6COOP_EXTENSION_SEND_WOULD_BLOCK) ++blocked;
        if (i % 50 == 0) sleepMs(20);
    }
    CHECK(blocked > 0 && accepted >= 100);
    // A is not held back by it.
    for (uint32_t i = 0; i < 200; ++i) CHECK(h.send(A, 0, bytesOf(i), 100) != EDF6COOP_EXTENSION_SEND_UNAVAILABLE);
    CHECK(collect(a, 1).size() >= 1);
    CHECK(h.gen(A) == gA && h.gen(B) == gB && h.events().empty());
    // Once B reads, everything accepted arrives in order.
    std::vector<Got> atB;
    waitFor([&] {
        for (auto& g : b.poll()) atB.push_back(std::move(g));
        return atB.size() >= accepted;
    }, 8000);
    bool ordered = atB.size() == accepted;
    for (size_t i = 1; ordered && i < atB.size(); ++i) ordered = valueOf(atB[i].data) > valueOf(atB[i - 1].data);
    CHECK(ordered);
    CHECK(h.gen(B) == gB);
    // State: over budget it says DROPPED; the newest one still comes.
    uint32_t sent = 0, dropped = 0;
    for (uint32_t i = 1; i <= 200; ++i) {
        const uint32_t r = h.state(A, 5, bytesOf(i, 400));
        if (r == EDF6COOP_EXTENSION_STATE_SENT) ++sent;
        else if (r == EDF6COOP_EXTENSION_STATE_DROPPED) ++dropped;
    }
    CHECK(dropped > 0 && sent > 0);
    sleepMs(300);
    CHECK(h.state(A, 5, bytesOf(999, 32)) == EDF6COOP_EXTENSION_STATE_SENT);
    uint32_t newest = 0;
    waitFor([&] {
        for (auto& g : a.poll())
            if (g.flags & EDF6COOP_EXTENSION_MESSAGE_STATE) newest = valueOf(g.data);
        return newest == 999;
    });
    CHECK(newest == 999);
    // Relayed traffic a joiner does not take: the sender is held back (WOULD_BLOCK), nobody's session ends -
    // neither the slow receiver's (its backlog at the host is the sender's to carry) nor the sender's.
    const uint64_t aB = a.gen(B), bA = b.gen(A);
    uint32_t relayAccepted = 0, relayBlocked = 0;
    const ULONGLONG until = GetTickCount64() + 3000;
    while (GetTickCount64() < until && !relayBlocked) {
        const uint32_t r = a.send(B, 1, bytesOf(relayAccepted), 1000);
        if (r == EDF6COOP_EXTENSION_SEND_ACCEPTED) ++relayAccepted;
        else if (r == EDF6COOP_EXTENSION_SEND_WOULD_BLOCK) ++relayBlocked;
        else sleepMs(1);
    }
    CHECK(relayBlocked > 0);
    sleepMs(500);
    CHECK(h.events().empty() && a.events().empty() && b.events().empty());
    CHECK(h.gen(A) == gA && h.gen(B) == gB && a.gen(B) == aB && b.gen(A) == bA);
    std::vector<Got> relayed;
    waitFor([&] {
        for (auto& g : b.poll()) relayed.push_back(std::move(g));
        return relayed.size() >= relayAccepted;
    }, 10000);
    bool relayOrdered = relayed.size() == relayAccepted;
    for (size_t i = 0; relayOrdered && i < relayed.size(); ++i)
        relayOrdered = valueOf(relayed[i].data) == i && relayed[i].peer == A;
    CHECK(relayOrdered);
    printf("NUMBERS backpressure: %u accepted / %u WOULD_BLOCK to a peer that reads nothing; state %u sent / %u "
           "dropped (reported); relayed: %u accepted, then WOULD_BLOCK at the sender, no session ended\n", accepted,
           blocked, sent, dropped, relayAccepted);
}

// --- 8. a member that restarts its session: only its generation changes ---
void restartedMember() {
    Fabric fabric(1000);
    Node h(H, fabric), b(B, fabric);
    auto a = std::make_unique<Node>(A, fabric);
    enterRoom({&h, a.get(), &b}, H);
    CHECK(waitFor([&] { return allReady({&h, a.get(), &b}); }));
    h.events(); b.events();
    const uint64_t hA = h.gen(A), hB = h.gen(B), bA = b.gen(A), bH = b.gen(H);
    a.reset();
    a = std::make_unique<Node>(A, fabric);
    enterRoom({&h, a.get(), &b}, H);
    CHECK(waitFor([&] { return allReady({&h, a.get(), &b}) && h.gen(A) != hA && b.gen(A) != bA; }));
    CHECK(h.gen(B) == hB && b.gen(H) == bH);
    bool restarted = false;
    for (const auto& e : h.events()) restarted = restarted || (e.kind == EDF6COOP_PEER_EVENT_DOWN && e.reason == EDF6COOP_PEER_REASON_RESTARTED);
    CHECK(restarted);
    CHECK(a->send(B, 0, bytesOf(5)) == EDF6COOP_EXTENSION_SEND_ACCEPTED && collect(b, 1).size() == 1);
    printf("restarted member: new generation for it alone\n");
}

// --- 9. admission: a participant that sends nothing (still loading) is not counted; not eligible: no session ---
void admission() {
    Fabric fabric(0);
    dn::ext::Options o;
    o.admitTimeoutMs = 300;
    Node h(H, fabric, o), a(A, fabric, o);
    // B is a participant and eligible, but never answers.
    for (Node* n : {&h, &a}) n->net->setRoom("room-1", H, {H, A, B}, {H, A, B}, 1);
    CHECK(waitFor([&] { return allReady({&h, &a}); }));
    // B sends nothing (a member still loading its world): not counted against it (admitheard covers the rest).
    sleepMs(900);
    CHECK(h.net->unreachable().empty());
    CHECK(a.net->unreachable().empty());  // only the host decides
    CHECK(!h.ready(B) && h.ready(A));
    // Not eligible (no profile): no session, UNAVAILABLE, never holding the others back.
    h.net->setRoom("room-1", H, {H, A, B}, {H, A}, 1);
    CHECK(h.net->unreachable().empty() && h.ready(A));
}

// --- 10. the ABI: version 3 only, bound to the running instance ---
void abi() {
    EDF6CoopExtensionApi api{};
    CHECK(!EDF6CoopGetExtensionApi(2, sizeof(api), &api));
    CHECK(!EDF6CoopGetExtensionApi(3, sizeof(api) - 8, &api));
    CHECK(EDF6CoopGetExtensionApi(3, sizeof(api), &api) && api.version == 3 && api.size == sizeof(api));
    EDF6CoopRoomStatus room{};
    room.size = sizeof(room);
    CHECK(api.room(&room) && !room.ready);  // nothing bound
    Fabric fabric(0);
    Node h(H, fabric), a(A, fabric);
    enterRoom({&h, &a}, H);
    CHECK(waitFor([&] { return allReady({&h, &a}); }));
    dn::ext::bindExtNet(std::shared_ptr<ExtNet>(h.net.get(), [](ExtNet*) {}));
    CHECK(api.room(&room) && room.ready && room.isHost && room.peerCount == 1);
    EDF6CoopPeerStatus peer{};
    peer.size = sizeof(peer);
    CHECK(api.peer(room.rosterVersion, 0, &peer) && peer.state == EDF6COOP_PEER_READY && A == peer.id.id);
    EDF6CoopPeerStatus other{};
    other.size = sizeof(other);
    CHECK(!api.peer(room.rosterVersion + 1, 0, &other));
    const uint8_t byte = 5;
    CHECK(api.send(peer.generation, &peer.id, 0, &byte, 1, 0, 0) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    CHECK(api.send(peer.generation, &peer.id, 8, &byte, 1, 0, 0) == EDF6COOP_EXTENSION_SEND_UNAVAILABLE);  // lanes 0..7
    CHECK(api.send(peer.generation + 1, &peer.id, 0, &byte, 1, 0, 0) == EDF6COOP_EXTENSION_SEND_STALE);
    CHECK(api.sendState(peer.generation, &peer.id, 1, &byte, 1) == EDF6COOP_EXTENSION_STATE_SENT);
    CHECK(api.flush());
    EDF6CoopPeerEvent events[8];
    uint32_t count = 0;
    CHECK(api.pollEvents(events, 8, &count) == 1 && count == 1 && events[0].kind == EDF6COOP_PEER_EVENT_READY);
    CHECK(collect(a, 2).size() == 2);
    dn::ext::bindExtNet(nullptr);
    CHECK(api.room(&room) && !room.ready);
}

// --- 11. the real direct carrier: DirectNet over loopback UDP, and the wire numbers ---
class DirectCarrier final : public dn::ext::Carrier {
public:
    explicit DirectCarrier(dn::DirectNet& net) : net_(net) {}
    bool usable(const std::string& peer) override { return net_.extRoute(peer, 3000); }
    bool send(const std::string& peer, const uint8_t* data, size_t size) override { return net_.sendExt(peer, data, size); }

private:
    dn::DirectNet& net_;
};
class Nowhere final : public dn::ext::Carrier {
public:
    bool usable(const std::string&) override { return false; }
    bool send(const std::string&, const uint8_t*, size_t) override { return false; }
};
void realDirectLink() {
    dn::DirectNet host, join;
    dn::DirectOptions ho;
    ho.mode = dn::Mode::Host;
    ho.listenPort = 0;
    ho.pingIntervalMs = 100;
    ho.testBindLoopback = dn::DirectOptions::Loopback::V4;  // loopback only: no firewall prompt
    ho.identity = dn::Identity::generate();
    auto joinIdentity = dn::Identity::generate();
    ho.memberIds = {{A, joinIdentity->commitment()}};
    CHECK(host.start(ho));
    host.setLocalUser(H);
    dn::DirectOptions jo;
    jo.mode = dn::Mode::Join;
    jo.listenPort = 0;
    jo.pingIntervalMs = 100;
    jo.testBindLoopback = dn::DirectOptions::Loopback::V4;
    jo.identity = joinIdentity;
    jo.roomOwner = H;
    jo.roomOwnerIdentity = ho.identity->commitment();
    jo.hostAddress = "127.0.0.1:" + std::to_string(host.boundPort());
    CHECK(join.start(jo));
    join.setLocalUser(A);
    CHECK(waitFor([&] { return host.extRoute(A, 3000) && join.extRoute(H, 3000); }));
    ExtNet h, a;
    h.setCarrier(Via::Eos, std::make_shared<Nowhere>());
    a.setCarrier(Via::Eos, std::make_shared<Nowhere>());
    h.setCarrier(Via::Direct, std::make_shared<DirectCarrier>(host));
    a.setCarrier(Via::Direct, std::make_shared<DirectCarrier>(join));
    host.setExtSink([&](const std::string& src, const uint8_t* d, size_t n) { h.onDatagram(Via::Direct, src, d, n); });
    join.setExtSink([&](const std::string& src, const uint8_t* d, size_t n) { a.onDatagram(Via::Direct, src, d, n); });
    h.setLocalUser(H);
    a.setLocalUser(A);
    h.start();
    a.start();
    h.setRoom("room-1", H, {H, A}, {H, A}, 1);
    a.setRoom("room-1", H, {H, A}, {H, A}, 1);
    CHECK(waitFor([&] { return h.generationOf(A) && a.generationOf(H); }));
    sleepMs(300);
    host.takeWireTraffic();
    join.takeWireTraffic();
    std::vector<uint8_t> d(32, 3);
    const uint64_t g = h.generationOf(A);
    for (uint32_t i = 0; i < 1000; ++i) CHECK(h.send(g, A, 0, d.data(), 32, 0, 0) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    size_t got = 0;
    EDF6CoopRoomStatus r{};
    r.size = sizeof(r);
    a.roomStatus(r);
    std::vector<EDF6CoopExtensionMessage> m(1024);
    std::vector<uint8_t> buffer(1 << 20);
    const auto start = std::chrono::steady_clock::now();
    waitFor([&] {
        uint32_t count = 0;
        a.poll(r.rosterVersion, m.data(), 1024, buffer.data(), static_cast<uint32_t>(buffer.size()), count);
        got += count;
        return got >= 1000;
    });
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    CHECK(got == 1000);
    const auto sender = host.takeWireTraffic(), receiver = join.takeWireTraffic();
    printf("NUMBERS coalescing over real DirectNet UDP (1000 x 32 B host->joiner, %.0f ms, pings included): sender %llu "
           "datagrams %llu bytes; receiver %llu datagrams %llu bytes (v2 baseline: 1008 datagrams 156494 bytes; "
           "1006 / 41264)\n",
           ms, static_cast<unsigned long long>(sender.packetsOut), static_cast<unsigned long long>(sender.out),
           static_cast<unsigned long long>(receiver.packetsOut), static_cast<unsigned long long>(receiver.out));
    CHECK(sender.packetsOut < 100 && sender.out < 60000);
    h.stop();
    a.stop();
    host.setExtSink(nullptr);
    join.setExtSink(nullptr);
    join.stop();
    host.stop();
}
}  // namespace

// --- 12. world epochs are each machine's own (All Forces counts its worlds per process): never compared ---
void localWorldEpochs() {
    Fabric fabric(1000);
    Node h(H, fabric), a(A, fabric), b(B, fabric);
    const std::vector<std::string> ids = {H, A, B};
    h.net->setRoom("room-1", H, ids, ids, 5);
    a.net->setRoom("room-1", H, ids, ids, 9);
    b.net->setRoom("room-1", H, ids, ids, 2);
    CHECK(waitFor([&] { return allReady({&h, &a, &b}); }));
    CHECK(a.room().worldEpoch == 9 && h.room().worldEpoch == 5);
    h.events(); a.events(); b.events();
    const uint64_t hB = h.gen(B), bH = b.gen(H), hA = h.gen(A);
    // A enters its next world: A's sessions start again, nobody else's.
    a.net->setRoom("room-1", H, ids, ids, 10);
    CHECK(waitFor([&] { return allReady({&h, &a, &b}) && h.gen(A) != hA; }));
    CHECK(h.gen(B) == hB && b.gen(H) == bH);
    CHECK(a.send(B, 0, bytesOf(3)) == EDF6COOP_EXTENSION_SEND_ACCEPTED && collect(b, 1).size() == 1);
    printf("world epochs: 5 / 9 / 2 on three machines, ready; one machine's next world restarts its sessions alone\n");
}

// --- 13. admission counts from the first packet heard: a member still loading (silent) is never refused ---
void admissionFromFirstPacket() {
    Fabric fabric(0);
    dn::ext::Options o;
    o.admitTimeoutMs = 300;
    o.peerTimeoutMs = 300;
    Node h(H, fabric, o), a(A, fabric, o);
    for (Node* n : {&h, &a}) n->net->setRoom("room-1", H, {H, A, B}, {H, A, B}, 1);
    CHECK(waitFor([&] { return allReady({&h, &a}); }));
    sleepMs(1000);  // B loads its world: not a packet from it in three admission times
    CHECK(h.net->unreachable().empty());
    {
        // B speaks, but nothing reaches it from the host: heard, never established - refused after the time.
        fabric.cutOneWay(H, B, true);
        Node b(B, fabric, o);
        b.net->setRoom("room-1", H, {H, A, B}, {H, A, B}, 1);
        CHECK(waitFor([&] { auto u = h.net->unreachable(); return u.size() == 1 && u[0] == B; }));
        fabric.cutOneWay(H, B, false);
        CHECK(waitFor([&] { return h.ready(B); }) && h.net->unreachable().empty());
        // It goes silent (TIMEOUT): its session waits for it again without counting until it is heard.
        fabric.cut(H, B, true);
        CHECK(waitFor([&] { return !h.ready(B); }));
        sleepMs(700);
        CHECK(h.net->unreachable().empty());
        fabric.cut(H, B, false);
    }
    CHECK(h.ready(A));
    printf("admission: a silent (loading) member is not counted; heard but never established: refused\n");
}

// --- 14. a receiver whose application does not read is backpressure, not a fault (no STALLED) ---
void busyReceiverIsNotStalled() {
    Fabric fabric(1000);
    dn::ext::Options o;
    o.inboxMessages = 16;
    o.stallTimeoutMs = 800;
    Node h(H, fabric, o), a(A, fabric, o);
    enterRoom({&h, &a}, H);
    CHECK(waitFor([&] { return allReady({&h, &a}); }));
    h.events(); a.events();
    const uint64_t g = h.gen(A);
    uint32_t accepted = 0;
    for (uint32_t i = 0; i < 100; ++i)
        if (h.send(A, 0, bytesOf(i), 64) == EDF6COOP_EXTENSION_SEND_ACCEPTED) ++accepted;
    sleepMs(3000);  // more than three stall times with A's inbox full
    CHECK(h.events().empty() && h.gen(A) == g);
    auto got = collect(a, accepted, 8000);
    CHECK(got.size() == accepted && accepted > 16);
    CHECK(h.events().empty() && h.gen(A) == g);  // nor once it reads again
    if (got.size() != accepted) {
        const auto hs = h.net->stats(), as = a.net->stats();
        printf("busy: got %zu of %u; H pending %u retx %llu out %llu; A in %llu out %llu\n", got.size(), accepted,
               h.status(A).pendingMessages, (unsigned long long)hs.retransmits, (unsigned long long)hs.packetsOut,
               (unsigned long long)as.packetsIn, (unsigned long long)as.packetsOut);
    }
    printf("busy receiver: %u accepted, inbox of 16 full for 3 s (stall time 0.8 s): no session ended\n", accepted);
}

// --- 15. a direct link that carries one way only: the path falls back to EOS, nothing is lost ---
void oneWayDirect() {
    Fabric fabric(1000);
    dn::ext::Options o;
    o.stallTimeoutMs = 3000;
    Node h(H, fabric, o, true), a(A, fabric, o, true);
    fabric.cutOneWayVia(Via::Direct, H, A, true);  // H's UDP never reaches A; A's reaches H
    enterRoom({&h, &a}, H);
    CHECK(waitFor([&] { return allReady({&h, &a}); }));
    h.events(); a.events();
    const uint64_t g = h.gen(A);
    for (uint32_t i = 0; i < 50; ++i) CHECK(h.send(A, 0, bytesOf(i)) == EDF6COOP_EXTENSION_SEND_ACCEPTED);
    auto got = collect(a, 50, 3000);
    CHECK(got.size() == 50);
    CHECK(h.status(A).path == EDF6COOP_PATH_EOS);
    sleepMs(4000);
    CHECK(h.events().empty() && h.gen(A) == g);
    // Both ways again: the direct link takes over.
    fabric.cutOneWayVia(Via::Direct, H, A, false);
    CHECK(waitFor([&] { return h.status(A).path == EDF6COOP_PATH_DIRECT; }, 8000));
    CHECK(h.gen(A) == g);
    printf("one-way direct link: H->A over EOS while A->H UDP works; direct again once both ways work\n");
}

int main(int argc, char** argv) {
    testguard::LoopbackGuard loopbackGuard;  // every UDP socket of this test on loopback (loopback_guard.h)
    const std::string only = argc > 1 ? argv[1] : "";
    const std::pair<const char*, void (*)()> cases[] = {
        {"zeroconfig", zeroConfigOverEos}, {"direct", directPreferredWithoutReset}, {"onepeer", onePeerFailsAlone},
        {"stall", tenSecondStall},         {"lanes", lanesWithoutHeadOfLine},       {"coalesce", coalescing},
        {"backpressure", backpressure},    {"restart", restartedMember},            {"admission", admission},
        {"abi", abi},                      {"udp", realDirectLink},
        {"epochs", localWorldEpochs},      {"admitheard", admissionFromFirstPacket},
        {"busy", busyReceiverIsNotStalled}, {"oneway", oneWayDirect},
    };
    for (const auto& [name, fn] : cases) {
        if (!only.empty() && only != name) continue;
        const int before = failures;
        fn();
        printf("[%s] %s\n", failures == before ? "ok" : "FAILED", name);
        fflush(stdout);
    }
    printf("ext net: %d checks, %d failures\n", checks, failures);
    if (!loopbackGuard.report("ExtNetTests")) ++failures;
    return failures ? 1 : 0;
}
