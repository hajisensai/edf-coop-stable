#pragma once
// Fundamental state-sync and packet-builder fixes in EDF.dll (Steam build 0x678CCB46):
//
// 1. SendReliable (12D0AC0) / SendUnreliable (12D1040) heap corruption (STATUS_HEAP_CORRUPTION 0xC0000374):
//    Both allocate a fixed 0x484 (1156) byte buffer (12D0B7B / 12D108B), write a 12-byte or 4-byte header, and
//    memcpy the caller's payload BEFORE any bounds check (12D0BE6 checks <= 0x578 = 1400 only after the copy;
//    12D1040 never checks at all). Reliable payloads > 1144 bytes and unreliable payloads > 1152 bytes overwrite
//    past the heap block.
//    Fix: raise both allocations to 0x578 (1400 bytes, matching 12D0BE6 and shrunk to actual size at 12D0BFB)
//    and guard their sole callers (12C2E95 / 12C307D) to refuse oversized payloads before the copy runs.
//
// 2. State-sync loop (75D2E0) single-packet hard stop and receive-consumption starvation:
//    - At 75D759 (`cmp r9d, 0x14; jl 75DB6B`), when reliable/event traffic pushes the 450-byte budget below 20,
//      the jump skips BOTH sending AND the received-state apply loop (`call 758060` at 75D8F4).
//    - At 75DA63 (`cmp qword [rbp+0x640], 1; jae 75DB32`), once 761E60 emits a single packet (`sentCount >= 1`),
//      all remaining objects across all 17 priority buckets are skipped for the rest of the tick.
//    Fix: guarantee a floor budget >= 20 (so 758060 is never skipped and enemy updates are never starved), cap
//    runaway carryover debt ([rsi+0x168]), raise the per-packet flush threshold while keeping each datagram under
//    EOS_P2P_MAX_PACKET_SIZE (1170), and raise the per-tick packet cap at 75DA63.
//
// 3. Receiver per-object record overwrite (7378F0 -> 757EC0 -> 758060):
//    757EC0 stores incoming state records into a per-(peer, subKey) map, overwriting any earlier record that
//    arrived in the same datagram or before the next 758060 consume pass. Because players send position (bit 0)
//    at cnt%6==3, facing (bit 1) at cnt%6==0, and EDF6Coop's W2 block (0x1000) every SendIntervalFrames, a 45 ms
//    or 90 ms datagram carrying 2-6 frames silently drops earlier records whenever a later frame omits those bits.
//    Fix: intercept 737CC2 (sole caller of 757EC0) and 75D8F4 (sole caller of 758060) to queue superseded records
//    per slot and replay them in arrival order before 758060 applies the surviving final record and clears the map.
#include <cstddef>
#include <cstdint>
#include <vector>

#include "midhook.h"
#include "patches.h"

namespace multislot {

// Maximum record size the game's SendReliable check (12D0BE6) and receiver datagram path support.
constexpr std::size_t kMaxControllerRecord = 0x578;  // 1400 bytes
constexpr std::size_t kReliableHeaderBytes = 12;
constexpr std::size_t kUnreliableHeaderBytes = 4;
constexpr std::size_t kMaxReliablePayload = kMaxControllerRecord - kReliableHeaderBytes;      // 1388
constexpr std::size_t kMaxUnreliablePayload = kMaxControllerRecord - kUnreliableHeaderBytes;  // 1396

// EDF.dll RVAs (TimeDateStamp 0x678CCB46).
constexpr std::uint32_t kSendReliableCallSite = 0x12C2E95;
constexpr std::uint32_t kSendReliableTarget = 0x12D0AC0;
constexpr std::uint32_t kSendReliableAllocSite = 0x12D0B7B;  // mov edx, 0x484
constexpr std::uint32_t kSendReliableCheckSite = 0x12D0BE6;  // cmp rax, 0x578

constexpr std::uint32_t kSendUnreliableCallSite = 0x12C307D;
constexpr std::uint32_t kSendUnreliableTarget = 0x12D1040;
constexpr std::uint32_t kSendUnreliableAllocSite = 0x12D108B;  // mov edx, 0x484

constexpr std::uint32_t kSyncBudgetSite = 0x75D752;     // mov dword ptr [rsi+0x164], r15d (7 bytes)
constexpr std::uint32_t kSyncPacketCapSite = 0x75DA63;  // cmp qword ptr [rbp+0x640], 1 (8 bytes)

constexpr std::uint32_t kRecvStoreCallSite = 0x737CC2;
constexpr std::uint32_t kRecvStoreTarget = 0x757EC0;
constexpr std::uint32_t kRecvConsumeCallSite = 0x75D8F4;
constexpr std::uint32_t kRecvConsumeTarget = 0x758060;
constexpr std::uint32_t kReadStreamCtor = 0x79A430;
constexpr std::uint32_t kReadStreamDtor = 0x12B45A0;

constexpr std::size_t kReadStreamObjectSize = 0x5F8;
constexpr std::size_t kReadStreamDataOffset = 0x10;
constexpr std::size_t kReadStreamCapacity = 0x5E0;
constexpr std::size_t kReadStreamSizeOffset = 0x5F0;

struct StateSyncSettings {
    int maxPacketsPerTick = 4;      // 1 = vanilla single-packet cap; 1..16
    int targetThresholdBytes = 850; // per-packet flush threshold (bytes); 0 = leave vanilla 450
    int minBudgetBytes = 450;       // floor budget under heavy event load (>= 20 so 758060 is never skipped)
    int maxCarryDebtBytes = 350;    // clamp on [rsi+0x168] carryover debt
    bool preserveRecvRecords = true;
};

struct SyncBudgetResult {
    std::int32_t budget = 450;
    std::int32_t carryDebt = 0;
};

struct RecvRecord {
    int peer = -1;
    std::uint8_t subKey = 0;
    std::vector<std::uint8_t> bytes;
};

struct NetSyncCounters {
    std::uint64_t refusedReliable = 0;
    std::uint64_t refusedUnreliable = 0;
    std::uint64_t recvStarvationPrevented = 0;
    std::uint64_t extraPacketsAllowed = 0;
    std::uint64_t recvSupersededReplayed = 0;
    std::uint64_t recvQueueDropped = 0;
};

// Pure logic (tested without EDF.dll).
bool ReliablePayloadFits(const void* payload, std::size_t size);
bool UnreliablePayloadFits(const void* payload, std::size_t size);
SyncBudgetResult ComputeSyncBudget(std::int32_t vanillaBudget, std::int32_t carryDebt, const StateSyncSettings& settings);
bool AllowSyncPacket(std::uint64_t sentCount, const StateSyncSettings& settings);

// Bounded per-slot queue of incoming records before 758060 drains them.
class RecvRecordQueue {
public:
    static constexpr std::size_t kMaxRecordsPerSlot = 32;
    static constexpr std::size_t kMaxTrackedSlots = 4096;

    // Appends a record for `slot` (identified by `controlBlock` to detect slot pointer reuse).
    // Returns false if the queue hit kMaxRecordsPerSlot and had to drop the oldest entry.
    bool Push(const void* slot, const void* controlBlock, int peer, std::uint8_t subKey,
              const std::uint8_t* data, std::size_t size);
    // Returns earlier records superseded by a later record with the same (peer, subKey), in arrival order,
    // and clears `slot`'s queue. Empty in the common case where no (peer, subKey) arrived more than once.
    std::vector<RecvRecord> TakeSuperseded(const void* slot, const void* controlBlock);
    void Erase(const void* slot);
    void Clear();
    std::size_t TrackedSlots() const;
    // Removes entries whose control block predicate returns false (dead weak_ptr).
    template <typename AliveFn>
    std::size_t PruneDead(AliveFn&& alive);

private:
    struct Entry {
        const void* slot = nullptr;
        const void* controlBlock = nullptr;
        std::vector<RecvRecord> records;
    };
    std::vector<Entry> entries_;
};

template <typename AliveFn>
std::size_t RecvRecordQueue::PruneDead(AliveFn&& alive) {
    std::size_t removed = 0;
    std::size_t write = 0;
    for (std::size_t read = 0; read < entries_.size(); ++read) {
        if (entries_[read].controlBlock && alive(entries_[read].controlBlock)) {
            if (write != read) entries_[write] = std::move(entries_[read]);
            ++write;
        } else {
            ++removed;
        }
    }
    entries_.resize(write);
    return removed;
}

// INI and installation wiring (called from plugin.cpp).
StateSyncSettings ReadStateSyncSettings(const wchar_t* iniPath);
void InitNetSync(const unsigned char* gameBase, const StateSyncSettings& settings);
const StateSyncSettings& ActiveStateSyncSettings();

// Unconditional site tables (used by PatchTablesMatchEDF overlap / VR checks) and verified versions
// (each group checked independently against `base` so a mismatch disables only that group and logs why).
std::vector<Patch> NetSyncPatches();
std::vector<CallSite> NetSyncCalls();
std::vector<MidSite> NetSyncHooks();
std::vector<Patch> VerifiedNetSyncPatches(const unsigned char* base);
std::vector<CallSite> VerifiedNetSyncCalls(const unsigned char* base);
void* NetSyncCallHandler(std::uint32_t rva);
std::vector<MidSite> VerifiedNetSyncHooks(const unsigned char* base);
MidHandler NetSyncHookHandler(std::uint32_t rva);

NetSyncCounters GetNetSyncCounters();
void ResetNetSyncForTest(const StateSyncSettings& settings);

}  // namespace multislot
