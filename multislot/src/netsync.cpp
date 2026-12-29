#include "netsync.h"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include "crashlog.h"
#include "log.h"

namespace multislot {
namespace {

constexpr std::uint8_t kAlloc484[5] = {0xBA, 0x84, 0x04, 0x00, 0x00};       // mov edx, 0x484
constexpr std::uint8_t kAlloc578[5] = {0xBA, 0x78, 0x05, 0x00, 0x00};       // mov edx, 0x578
constexpr std::uint8_t kReliableCheckSig[6] = {0x48, 0x3D, 0x78, 0x05, 0x00, 0x00};  // cmp rax, 0x578
constexpr std::uint8_t kBudgetSiteSig[17] = {
    0x44, 0x89, 0xBE, 0x64, 0x01, 0x00, 0x00,  // mov dword ptr [rsi+0x164], r15d
    0x41, 0x83, 0xF9, 0x14,                    // cmp r9d, 0x14
    0x0F, 0x8C, 0x08, 0x04, 0x00, 0x00,        // jl 0x75db6b
};
constexpr std::uint8_t kPacketCapSiteSig[14] = {
    0x48, 0x83, 0xBD, 0x40, 0x06, 0x00, 0x00, 0x01,  // cmp qword ptr [rbp+0x640], 1
    0x0F, 0x83, 0xC1, 0x00, 0x00, 0x00,              // jae 0x75db32
};
constexpr std::uint8_t kReadStreamCtorSig[14] = {
    0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0xE8, 0xE2, 0x5C, 0xFC, 0xFF,
};
constexpr std::uint8_t kReadStreamDtorSig[11] = {
    0x48, 0x8D, 0x05, 0x29, 0xFC, 0x83, 0x00, 0x48, 0x89, 0x01, 0xC3,
};

using SendReliableFn = bool(__fastcall*)(void* controller, void* peers, std::uint32_t type, const void* payload,
                                         std::size_t size, std::uint32_t retries);
using SendUnreliableFn = void(__fastcall*)(void* controller, void* peers, std::uint32_t type, const void* payload,
                                           std::size_t size);
using RecvStoreFn = void(__fastcall*)(void* recvSlot, const int* senderPeer, std::uint16_t seq, void* sharedStream,
                                      std::uint8_t subKey);
using RecvConsumeFn = void(__fastcall*)(void* recvSlot);
using ReadStreamCtorFn = void*(__fastcall*)(void* stream, const void* data, std::size_t size);
using ReadStreamDtorFn = void(__fastcall*)(void* stream);

const unsigned char* game = nullptr;
StateSyncSettings settings;

std::atomic<std::uint64_t> refusedReliable{0};
std::atomic<std::uint64_t> refusedUnreliable{0};
std::atomic<std::uint64_t> recvStarvationPrevented{0};
std::atomic<std::uint64_t> extraPacketsAllowed{0};
std::atomic<std::uint64_t> recvSupersededReplayed{0};
std::atomic<std::uint64_t> recvQueueDropped{0};

std::atomic<int> reliableRefusalLogs{0};
std::atomic<int> unreliableRefusalLogs{0};
constexpr int kMaxRefusalLogs = 20;

SRWLOCK recvLock = SRWLOCK_INIT;
RecvRecordQueue recvQueue;
std::uint64_t lastPruneTick = 0;

template <typename F>
F Fn(std::uint32_t rva) {
    return reinterpret_cast<F>(const_cast<unsigned char*>(game) + rva);
}

bool BytesMatch(const unsigned char* base, std::uint32_t rva, const std::uint8_t* expected, std::size_t size) {
    if (!base || rva + size > kImageSize) return false;
    return std::memcmp(base + rva, expected, size) == 0;
}

bool ReliableGroupVerified(const unsigned char* base) {
    return base && BytesMatch(base, kSendReliableAllocSite, kAlloc484, sizeof(kAlloc484)) &&
           BytesMatch(base, kSendReliableCheckSite, kReliableCheckSig, sizeof(kReliableCheckSig)) &&
           CallTargets(base + kSendReliableCallSite, kSendReliableCallSite, kSendReliableTarget);
}

bool UnreliableGroupVerified(const unsigned char* base) {
    return base && BytesMatch(base, kSendUnreliableAllocSite, kAlloc484, sizeof(kAlloc484)) &&
           CallTargets(base + kSendUnreliableCallSite, kSendUnreliableCallSite, kSendUnreliableTarget);
}

bool SyncBudgetGroupVerified(const unsigned char* base) {
    return base && BytesMatch(base, kSyncBudgetSite, kBudgetSiteSig, sizeof(kBudgetSiteSig)) &&
           BytesMatch(base, kSyncPacketCapSite, kPacketCapSiteSig, sizeof(kPacketCapSiteSig));
}

bool RecvPreserveGroupVerified(const unsigned char* base) {
    if (!base || !settings.preserveRecvRecords) return false;
    if (!CallTargets(base + kRecvStoreCallSite, kRecvStoreCallSite, kRecvStoreTarget)) return false;
    if (!CallTargets(base + kRecvConsumeCallSite, kRecvConsumeCallSite, kRecvConsumeTarget)) return false;
    // Verify 737C77 calls kReadStreamCtor and the ctor/dtor match the expected bytes.
    if (!CallTargets(base + 0x737C77, 0x737C77, kReadStreamCtor)) return false;
    if (!BytesMatch(base, kReadStreamCtor, kReadStreamCtorSig, sizeof(kReadStreamCtorSig))) return false;
    if (!BytesMatch(base, kReadStreamDtor, kReadStreamDtorSig, sizeof(kReadStreamDtorSig))) return false;
    return true;
}

bool __fastcall SendReliableGuard(void* controller, void* peers, std::uint32_t type, const void* payload,
                                  std::size_t size, std::uint32_t retries) {
    if (!ReliablePayloadFits(payload, size)) {
        const auto count = refusedReliable.fetch_add(1, std::memory_order_relaxed) + 1;
        if (reliableRefusalLogs.fetch_add(1, std::memory_order_relaxed) < kMaxRefusalLogs)
            Log("NETSYNC: refused oversized reliable payload (%zu bytes > %zu, type 0x%X, count %llu) before memcpy",
                size, kMaxReliablePayload, type, static_cast<unsigned long long>(count));
        return false;
    }
    return Fn<SendReliableFn>(kSendReliableTarget)(controller, peers, type, payload, size, retries);
}

void __fastcall SendUnreliableGuard(void* controller, void* peers, std::uint32_t type, const void* payload,
                                    std::size_t size) {
    if (!UnreliablePayloadFits(payload, size)) {
        const auto count = refusedUnreliable.fetch_add(1, std::memory_order_relaxed) + 1;
        if (unreliableRefusalLogs.fetch_add(1, std::memory_order_relaxed) < kMaxRefusalLogs)
            Log("NETSYNC: refused oversized unreliable payload (%zu bytes > %zu, type 0x%X, count %llu) before memcpy",
                size, kMaxUnreliablePayload, type, static_cast<unsigned long long>(count));
        return;
    }
    Fn<SendUnreliableFn>(kSendUnreliableTarget)(controller, peers, type, payload, size);
}

void SyncBudgetHandler(CpuContext* context) {
    const auto vanillaBudget = static_cast<std::int32_t>(static_cast<std::uint32_t>(context->r9));
    auto* const carryDebtPtr = reinterpret_cast<std::int32_t*>(static_cast<std::uintptr_t>(context->rsi + 0x168));
    auto* const stackBudgetPtr = reinterpret_cast<std::int32_t*>(static_cast<std::uintptr_t>(SiteRsp(context) + 0x40));
    const std::int32_t carryDebt = *carryDebtPtr;
    const SyncBudgetResult result = ComputeSyncBudget(vanillaBudget, carryDebt, settings);
    if (vanillaBudget < 20 && result.budget >= 20)
        recvStarvationPrevented.fetch_add(1, std::memory_order_relaxed);
    context->r9 = static_cast<std::uint64_t>(static_cast<std::uint32_t>(result.budget));
    *stackBudgetPtr = result.budget;
    *carryDebtPtr = result.carryDebt;
}

void SyncPacketCapHandler(CpuContext* context) {
    const auto sent = *reinterpret_cast<const std::uint64_t*>(static_cast<std::uintptr_t>(context->rbp + 0x640));
    const bool allow = AllowSyncPacket(sent, settings);
    if (allow && sent >= 1)
        extraPacketsAllowed.fetch_add(1, std::memory_order_relaxed);
    // 0x75DA6B is `jae 0x75db32` (jumps to skip when CF == 0). Set CF=1 to allow, CF=0 to skip.
    if (allow)
        context->rflags |= 1ULL;
    else
        context->rflags &= ~1ULL;
}

// Reads the weak_ptr control block and object pointer from a receive slot (`recvSlot+0x28`), matching 0x758060.
bool ReadSlotOwner(const void* recvSlot, const void*& controlBlock, void*& netObject) {
    controlBlock = nullptr;
    netObject = nullptr;
    if (!recvSlot) return false;
    return Probing([&]() -> bool {
        __try {
            const auto* const slot = static_cast<const std::uint8_t*>(recvSlot);
            const std::uint8_t* holder = nullptr;
            std::memcpy(&holder, slot + 0x28, sizeof(holder));
            if (!holder) return false;
            const std::uint8_t* ctrl = nullptr;
            std::memcpy(&ctrl, holder + 0x18, sizeof(ctrl));
            controlBlock = ctrl;
            if (!ctrl) return true;
            std::int32_t uses = 0;
            std::memcpy(&uses, ctrl + 8, sizeof(uses));
            if (uses == 0) return true;
            std::memcpy(&netObject, holder + 8, sizeof(netObject));
            return true;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            controlBlock = nullptr;
            netObject = nullptr;
            return false;
        }
    });
}

bool ControlBlockAlive(const void* controlBlock) {
    return Probing([&]() -> bool {
        __try {
            std::int32_t uses = 0;
            std::memcpy(&uses, static_cast<const std::uint8_t*>(controlBlock) + 8, sizeof(uses));
            return uses > 0;
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return false;
        }
    });
}

void __fastcall RecvStoreHook(void* recvSlot, const int* senderPeer, std::uint16_t seq, void* sharedStream,
                              std::uint8_t subKey) {
    if (recvSlot && senderPeer && sharedStream) {
        const void* ctrl = nullptr;
        void* netObj = nullptr;
        if (ReadSlotOwner(recvSlot, ctrl, netObj) && ctrl) {
            const std::uint8_t* stream = nullptr;
            std::memcpy(&stream, sharedStream, sizeof(stream));
            if (stream) {
                std::size_t size = 0;
                std::memcpy(&size, stream + kReadStreamSizeOffset, sizeof(size));
                if (size > 0 && size <= kReadStreamCapacity) {
                    const int peer = *senderPeer;
                    AcquireSRWLockExclusive(&recvLock);
                    const std::uint64_t now = GetTickCount64();
                    if (now - lastPruneTick >= 5000 || recvQueue.TrackedSlots() >= RecvRecordQueue::kMaxTrackedSlots) {
                        lastPruneTick = now;
                        recvQueue.PruneDead(&ControlBlockAlive);
                    }
                    const bool keptAll =
                        recvQueue.Push(recvSlot, ctrl, peer, subKey, stream + kReadStreamDataOffset, size);
                    ReleaseSRWLockExclusive(&recvLock);
                    if (!keptAll) recvQueueDropped.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    Fn<RecvStoreFn>(kRecvStoreTarget)(recvSlot, senderPeer, seq, sharedStream, subKey);
}

void __fastcall RecvConsumeHook(void* recvSlot) {
    if (recvSlot) {
        const void* ctrl = nullptr;
        void* netObj = nullptr;
        const bool ownerReadable = ReadSlotOwner(recvSlot, ctrl, netObj);
        std::vector<RecvRecord> superseded;
        AcquireSRWLockExclusive(&recvLock);
        if (ownerReadable && ctrl)
            superseded = recvQueue.TakeSuperseded(recvSlot, ctrl);
        else
            recvQueue.Erase(recvSlot);
        ReleaseSRWLockExclusive(&recvLock);

        if (!superseded.empty()) {
            const auto dirty = *(static_cast<const std::uint8_t*>(recvSlot) + 0x20);
            if (dirty != 0) {
                for (const RecvRecord& record : superseded) {
                    const void* liveCtrl = nullptr;
                    void* liveObj = nullptr;
                    if (!ReadSlotOwner(recvSlot, liveCtrl, liveObj) || !liveObj || liveCtrl != ctrl) break;
                    auto* const vtable = *reinterpret_cast<void***>(liveObj);
                    using CanReceiveFn = bool(__fastcall*)(void*);
                    using ReadStateFn = void(__fastcall*)(void*, void*, std::uint8_t);
                    if (!reinterpret_cast<CanReceiveFn>(vtable[4])(liveObj)) break;

                    alignas(16) std::uint8_t streamBuf[kReadStreamObjectSize]{};
                    Fn<ReadStreamCtorFn>(kReadStreamCtor)(streamBuf, record.bytes.data(), record.bytes.size());
                    // Call slot 6 (+0x30 ReadState) only; let original 758060 call slot 18 (+0x90) once on the
                    // final surviving record so the smoothed receive-interval estimator is not skewed.
                    reinterpret_cast<ReadStateFn>(vtable[6])(liveObj, streamBuf, record.subKey);
                    Fn<ReadStreamDtorFn>(kReadStreamDtor)(streamBuf);
                    recvSupersededReplayed.fetch_add(1, std::memory_order_relaxed);
                }
            }
        }
    }
    Fn<RecvConsumeFn>(kRecvConsumeTarget)(recvSlot);
}

}  // namespace

bool ReliablePayloadFits(const void* payload, std::size_t size) {
    return !payload || size <= kMaxReliablePayload;
}

bool UnreliablePayloadFits(const void* payload, std::size_t size) {
    return !payload || size <= kMaxUnreliablePayload;
}

SyncBudgetResult ComputeSyncBudget(std::int32_t vanillaBudget, std::int32_t carryDebt, const StateSyncSettings& cfg) {
    const int target = cfg.targetThresholdBytes > 0 ? std::clamp(cfg.targetThresholdBytes, 200, 1050) : 450;
    const int floor = std::clamp(cfg.minBudgetBytes, 20, target);
    const int maxDebt = std::clamp(cfg.maxCarryDebtBytes, 0, 1000);
    const std::int32_t clampedDebt = std::clamp(carryDebt, 0, maxDebt);
    // Gentle reduction under heavy event traffic, but never below floor (and never below 20).
    const std::int32_t deficit = vanillaBudget < 450 ? (450 - vanillaBudget) : 0;
    const std::int32_t reduced = target - std::min(deficit, target - floor);
    return {std::clamp(reduced, floor, target), clampedDebt};
}

bool AllowSyncPacket(std::uint64_t sentCount, const StateSyncSettings& cfg) {
    const auto limit = static_cast<std::uint64_t>(std::clamp(cfg.maxPacketsPerTick, 1, 16));
    return sentCount < limit;
}

bool RecvRecordQueue::Push(const void* slot, const void* controlBlock, int peer, std::uint8_t subKey,
                           const std::uint8_t* data, std::size_t size) {
    if (!slot || !controlBlock || !data || size == 0 || size > kReadStreamCapacity) return true;
    Entry* entry = nullptr;
    for (Entry& existing : entries_) {
        if (existing.slot == slot) {
            entry = &existing;
            break;
        }
    }
    if (!entry) {
        if (entries_.size() >= kMaxTrackedSlots) entries_.erase(entries_.begin());
        entries_.push_back({slot, controlBlock, {}});
        entry = &entries_.back();
    } else if (entry->controlBlock != controlBlock) {
        entry->controlBlock = controlBlock;
        entry->records.clear();
    }
    bool keptAll = true;
    if (entry->records.size() >= kMaxRecordsPerSlot) {
        entry->records.erase(entry->records.begin());
        keptAll = false;
    }
    RecvRecord rec;
    rec.peer = peer;
    rec.subKey = subKey;
    rec.bytes.assign(data, data + size);
    entry->records.push_back(std::move(rec));
    return keptAll;
}

std::vector<RecvRecord> RecvRecordQueue::TakeSuperseded(const void* slot, const void* controlBlock) {
    std::vector<RecvRecord> superseded;
    for (std::size_t idx = 0; idx < entries_.size(); ++idx) {
        if (entries_[idx].slot != slot) continue;
        Entry entry = std::move(entries_[idx]);
        entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(idx));
        if (entry.controlBlock != controlBlock || entry.records.size() <= 1) return superseded;
        // Record i is superseded iff a later record j > i has the exact same (peer, subKey).
        for (std::size_t i = 0; i + 1 < entry.records.size(); ++i) {
            bool laterSameKey = false;
            for (std::size_t j = i + 1; j < entry.records.size(); ++j) {
                if (entry.records[j].peer == entry.records[i].peer &&
                    entry.records[j].subKey == entry.records[i].subKey) {
                    laterSameKey = true;
                    break;
                }
            }
            if (laterSameKey) superseded.push_back(std::move(entry.records[i]));
        }
        return superseded;
    }
    return superseded;
}

void RecvRecordQueue::Erase(const void* slot) {
    for (std::size_t i = 0; i < entries_.size(); ++i) {
        if (entries_[i].slot == slot) {
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(i));
            return;
        }
    }
}

void RecvRecordQueue::Clear() { entries_.clear(); }
std::size_t RecvRecordQueue::TrackedSlots() const { return entries_.size(); }

StateSyncSettings ReadStateSyncSettings(const wchar_t* iniPath) {
    StateSyncSettings s;
    const int packets = static_cast<int>(GetPrivateProfileIntW(L"Netcode", L"StateSyncPackets", s.maxPacketsPerTick, iniPath));
    s.maxPacketsPerTick = packets <= 0 ? 1 : std::clamp(packets, 1, 16);
    const int threshold =
        static_cast<int>(GetPrivateProfileIntW(L"Netcode", L"StateSyncThreshold", s.targetThresholdBytes, iniPath));
    s.targetThresholdBytes = threshold <= 0 ? 0 : std::clamp(threshold, 200, 1050);
    const int minBudget =
        static_cast<int>(GetPrivateProfileIntW(L"Netcode", L"StateSyncMinBudget", s.minBudgetBytes, iniPath));
    s.minBudgetBytes = std::clamp(minBudget, 20, s.targetThresholdBytes > 0 ? s.targetThresholdBytes : 450);
    s.preserveRecvRecords = GetPrivateProfileIntW(L"Netcode", L"PreserveRecvRecords", 1, iniPath) != 0;
    return s;
}

void InitNetSync(const unsigned char* gameBase, const StateSyncSettings& s) {
    game = gameBase;
    settings = s;
    AcquireSRWLockExclusive(&recvLock);
    recvQueue.Clear();
    lastPruneTick = 0;
    ReleaseSRWLockExclusive(&recvLock);
}

const StateSyncSettings& ActiveStateSyncSettings() { return settings; }

std::vector<Patch> NetSyncPatches() {
    return {
        {"SendReliable buffer 0x484 -> 0x578", kSendReliableAllocSite,
         {kAlloc484, kAlloc484 + sizeof(kAlloc484)}, {kAlloc578, kAlloc578 + sizeof(kAlloc578)}},
        {"SendUnreliable buffer 0x484 -> 0x578", kSendUnreliableAllocSite,
         {kAlloc484, kAlloc484 + sizeof(kAlloc484)}, {kAlloc578, kAlloc578 + sizeof(kAlloc578)}},
    };
}

std::vector<CallSite> NetSyncCalls() {
    return {
        {"SendReliable pre-copy size guard", kSendReliableCallSite, kSendReliableTarget},
        {"SendUnreliable pre-copy size guard", kSendUnreliableCallSite, kSendUnreliableTarget},
        {"state sync receiver store (queue superseded)", kRecvStoreCallSite, kRecvStoreTarget},
        {"state sync receiver consume (replay superseded)", kRecvConsumeCallSite, kRecvConsumeTarget},
    };
}

std::vector<MidSite> NetSyncHooks() {
    return {
        {"state sync budget floor and receive decoupling", kSyncBudgetSite,
         {kBudgetSiteSig, kBudgetSiteSig + 7}, 0, 7},
        {"state sync multi-packet per-tick cap", kSyncPacketCapSite,
         {kPacketCapSiteSig, kPacketCapSiteSig + 8}, 0, 0},
    };
}

std::vector<Patch> VerifiedNetSyncPatches(const unsigned char* base) {
    std::vector<Patch> patches;
    const auto all = NetSyncPatches();
    if (ReliableGroupVerified(base)) {
        patches.push_back(all[0]);
    } else if (base) {
        Log("NETSYNC: SendReliable sites (EDF+%X/%X/%X) do not match this build; leaving 0x484 untouched",
            kSendReliableCallSite, kSendReliableAllocSite, kSendReliableCheckSite);
    }
    if (UnreliableGroupVerified(base)) {
        patches.push_back(all[1]);
    } else if (base) {
        Log("NETSYNC: SendUnreliable sites (EDF+%X/%X) do not match this build; leaving 0x484 untouched",
            kSendUnreliableCallSite, kSendUnreliableAllocSite);
    }
    return patches;
}

std::vector<CallSite> VerifiedNetSyncCalls(const unsigned char* base) {
    std::vector<CallSite> calls;
    const auto all = NetSyncCalls();
    if (ReliableGroupVerified(base)) calls.push_back(all[0]);
    if (UnreliableGroupVerified(base)) calls.push_back(all[1]);
    if (RecvPreserveGroupVerified(base)) {
        calls.push_back(all[2]);
        calls.push_back(all[3]);
    } else if (base && settings.preserveRecvRecords) {
        Log("NETSYNC: receiver preserve sites (EDF+%X/%X) do not match this build; leaving 757EC0 overwrite untouched",
            kRecvStoreCallSite, kRecvConsumeCallSite);
    }
    return calls;
}

void* NetSyncCallHandler(std::uint32_t rva) {
    switch (rva) {
        case kSendReliableCallSite: return reinterpret_cast<void*>(&SendReliableGuard);
        case kSendUnreliableCallSite: return reinterpret_cast<void*>(&SendUnreliableGuard);
        case kRecvStoreCallSite: return reinterpret_cast<void*>(&RecvStoreHook);
        case kRecvConsumeCallSite: return reinterpret_cast<void*>(&RecvConsumeHook);
        default: return nullptr;
    }
}

std::vector<MidSite> VerifiedNetSyncHooks(const unsigned char* base) {
    if (!SyncBudgetGroupVerified(base)) {
        if (base)
            Log("NETSYNC: state sync budget/cap sites (EDF+%X/%X) do not match this build; leaving 450B/1-packet cap",
                kSyncBudgetSite, kSyncPacketCapSite);
        return {};
    }
    return NetSyncHooks();
}

MidHandler NetSyncHookHandler(std::uint32_t rva) {
    switch (rva) {
        case kSyncBudgetSite: return &SyncBudgetHandler;
        case kSyncPacketCapSite: return &SyncPacketCapHandler;
        default: return nullptr;
    }
}

NetSyncCounters GetNetSyncCounters() {
    return {
        refusedReliable.load(std::memory_order_relaxed),
        refusedUnreliable.load(std::memory_order_relaxed),
        recvStarvationPrevented.load(std::memory_order_relaxed),
        extraPacketsAllowed.load(std::memory_order_relaxed),
        recvSupersededReplayed.load(std::memory_order_relaxed),
        recvQueueDropped.load(std::memory_order_relaxed),
    };
}

void ResetNetSyncForTest(const StateSyncSettings& s) {
    settings = s;
    refusedReliable.store(0, std::memory_order_relaxed);
    refusedUnreliable.store(0, std::memory_order_relaxed);
    recvStarvationPrevented.store(0, std::memory_order_relaxed);
    extraPacketsAllowed.store(0, std::memory_order_relaxed);
    recvSupersededReplayed.store(0, std::memory_order_relaxed);
    recvQueueDropped.store(0, std::memory_order_relaxed);
    AcquireSRWLockExclusive(&recvLock);
    recvQueue.Clear();
    lastPruneTick = 0;
    ReleaseSRWLockExclusive(&recvLock);
}

}  // namespace multislot
