// Tests for netsync (SendReliable/SendUnreliable bounds, 75D2E0 budget/multi-packet hooks, 757EC0 receiver
// record preservation). With EDF.dll on disk, also verifies every hook/patch site and executes the mid-hook
// thunks against copied native instructions.
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>

#include "../src/code.h"
#include "../src/midhook.h"
#include "../src/netsync.h"
#include "../src/patches.h"

using namespace multislot;

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++failures;
        std::printf("FAIL: %s\n", what);
    }
}

void TestPayloadLimits() {
    const std::uint8_t dummy = 1;
    Check(ReliablePayloadFits(nullptr, 0), "null reliable payload with 0 size fits");
    Check(ReliablePayloadFits(nullptr, 99999), "null reliable payload skipped by game check fits");
    Check(ReliablePayloadFits(&dummy, 1144), "vanilla reliable boundary 1144 fits");
    Check(ReliablePayloadFits(&dummy, 1145), "previously overflowing reliable 1145 fits with 0x578 buffer");
    Check(ReliablePayloadFits(&dummy, kMaxReliablePayload), "max reliable 1388 fits");
    Check(!ReliablePayloadFits(&dummy, kMaxReliablePayload + 1), "reliable 1389 refused before memcpy");

    Check(UnreliablePayloadFits(&dummy, 1152), "vanilla unreliable boundary 1152 fits");
    Check(UnreliablePayloadFits(&dummy, 1153), "previously overflowing unreliable 1153 fits with 0x578 buffer");
    Check(UnreliablePayloadFits(&dummy, kMaxUnreliablePayload), "max unreliable 1396 fits");
    Check(!UnreliablePayloadFits(&dummy, kMaxUnreliablePayload + 1), "unreliable 1397 refused before memcpy");
}

void TestSyncBudget() {
    StateSyncSettings cfg;
    cfg.targetThresholdBytes = 850;
    cfg.minBudgetBytes = 450;
    cfg.maxCarryDebtBytes = 350;
    cfg.maxPacketsPerTick = 4;

    // Quiet frame: full target threshold, zero debt.
    auto r = ComputeSyncBudget(450, 0, cfg);
    Check(r.budget == 850 && r.carryDebt == 0, "quiet frame uses target threshold 850");

    // Moderate attack load: vanilla budget dropped by 200 -> threshold reduced gently to 650.
    r = ComputeSyncBudget(250, 100, cfg);
    Check(r.budget == 650 && r.carryDebt == 100, "moderate event load scales threshold smoothly");

    // Extreme attack storm: vanilla budget went deeply negative (< 20) and carryover debt blew up.
    // Must stay at minBudgetBytes (>= 20 so 758060 is never skipped!) and clamp carryover debt.
    r = ComputeSyncBudget(-5000, 40000, cfg);
    Check(r.budget == 450 && r.budget >= 20, "extreme event storm never starves budget below floor or 20");
    Check(r.carryDebt == 350, "runaway carryover debt clamped");

    // Even if user sets minBudgetBytes below 20, floor clamps at 20 so 758060 is never skipped.
    StateSyncSettings lowCfg = cfg;
    lowCfg.minBudgetBytes = 0;
    r = ComputeSyncBudget(-1000, 0, lowCfg);
    Check(r.budget == 20, "floor never drops below 20 (receive apply safety)");

    // Multi-packet cap.
    Check(AllowSyncPacket(0, cfg), "packet 0 allowed");
    Check(AllowSyncPacket(3, cfg), "packet 3 allowed with cap 4");
    Check(!AllowSyncPacket(4, cfg), "packet 4 stopped at cap 4");
}

void TestRecvQueuePreservation() {
    RecvRecordQueue q;
    int slotA = 0, slotB = 0;
    int ctrl1 = 1, ctrl2 = 1;
    const std::uint8_t p1[] = {1, 2, 3};
    const std::uint8_t p2[] = {4, 5};
    const std::uint8_t p3[] = {6, 7, 8, 9};
    const std::uint8_t pOtherKey[] = {0xAA};

    // Single record: nothing superseded -> zero replay overhead.
    Check(q.Push(&slotA, &ctrl1, 0, 0, p1, sizeof(p1)), "single push succeeds");
    auto out = q.TakeSuperseded(&slotA, &ctrl1);
    Check(out.empty(), "single record produces no superseded replay");

    // Three records on same (peer=0, subKey=0) interleaved with (peer=0, subKey=1):
    // p1 and p2 are superseded by p3; pOtherKey survives in game map.
    Check(q.Push(&slotA, &ctrl1, 0, 0, p1, sizeof(p1)), "push p1");
    Check(q.Push(&slotA, &ctrl1, 0, 1, pOtherKey, sizeof(pOtherKey)), "push other key");
    Check(q.Push(&slotA, &ctrl1, 0, 0, p2, sizeof(p2)), "push p2");
    Check(q.Push(&slotA, &ctrl1, 0, 0, p3, sizeof(p3)), "push p3");
    out = q.TakeSuperseded(&slotA, &ctrl1);
    Check(out.size() == 2, "two superseded records extracted");
    Check(out[0].subKey == 0 && out[0].bytes == std::vector<std::uint8_t>({1, 2, 3}), "first superseded is p1");
    Check(out[1].subKey == 0 && out[1].bytes == std::vector<std::uint8_t>({4, 5}), "second superseded is p2");

    // Slot pointer reuse with a new control block discards old queued records.
    q.Push(&slotA, &ctrl1, 0, 0, p1, sizeof(p1));
    q.Push(&slotA, &ctrl2, 0, 0, p2, sizeof(p2));
    out = q.TakeSuperseded(&slotA, &ctrl2);
    Check(out.empty(), "slot reuse with new control block resets stale records");

    // Dead-slot pruning removes entries whose control block reports dead.
    q.Push(&slotA, &ctrl1, 0, 0, p1, sizeof(p1));
    q.Push(&slotB, &ctrl2, 1, 0, p2, sizeof(p2));
    const std::size_t pruned = q.PruneDead([&](const void* c) { return c == &ctrl2; });
    Check(pruned == 1 && q.TrackedSlots() == 1, "PruneDead removes only dead slots");

    // Per-slot bound drops oldest rather than growing unboundedly.
    q.Clear();
    bool dropped = false;
    for (std::size_t i = 0; i < RecvRecordQueue::kMaxRecordsPerSlot + 5; ++i) {
        const std::uint8_t b = static_cast<std::uint8_t>(i);
        if (!q.Push(&slotA, &ctrl1, 0, 0, &b, 1)) dropped = true;
    }
    Check(dropped, "queue enforces kMaxRecordsPerSlot bound");
    out = q.TakeSuperseded(&slotA, &ctrl1);
    Check(out.size() == RecvRecordQueue::kMaxRecordsPerSlot - 1, "bounded queue preserves latest records");
    Check(out.front().bytes[0] == 5, "oldest 5 dropped, record 5 is earliest kept");
}

void TestPacketCapMidHookExecution() {
    // Execute a real MidThunk with displacedSize=0 directly in front of `jae skip` (identical to 0x75DA63/0x75DA6B)
    // to prove CF in rflags survives MidThunk's `popfq; pop ...; lea rsp,[rsp+8]; jmp resume`.
    StateSyncSettings cfg;
    cfg.maxPacketsPerTick = 3;
    ResetNetSyncForTest(cfg);

    ThunkPage page;
    Check(page.Allocate(reinterpret_cast<const unsigned char*>(&TestPacketCapMidHookExecution)), "allocate thunk page");
    // Tiny function: int probe(uint64_t sent) -> puts `sent` at [rbp+0x640] (using fake frame buffer),
    // runs the hooked 8-byte cmp site + `jae skip`, returns 1 if allowed, 0 if skipped.
    // rcx = fakeRbp (pointing so [rcx+0x640] is sentCount).
    //   push rbp
    //   mov rbp, rcx
    //   <8-byte hook site: cmp qword ptr [rbp+0x640], 1>
    //   jae skip (0F 83 07 00 00 00)
    //   mov eax, 1 (B8 01 00 00 00)
    //   jmp done (EB 02)
    // skip:
    //   xor eax, eax (31 C0)
    // done:
    //   pop rbp
    //   ret
    std::uint8_t fn[] = {
        0x55,                                            // push rbp
        0x48, 0x89, 0xCD,                                // mov rbp, rcx
        0x48, 0x83, 0xBD, 0x40, 0x06, 0x00, 0x00, 0x01,  // offset 4: cmp qword ptr [rbp+0x640], 1
        0x0F, 0x83, 0x07, 0x00, 0x00, 0x00,              // offset 12: jae skip (+7 -> offset 25)
        0xB8, 0x01, 0x00, 0x00, 0x00,                    // mov eax, 1
        0xEB, 0x02,                                      // jmp done (+2 -> offset 27)
        0x31, 0xC0,                                      // offset 25: xor eax, eax
        0x5D,                                            // offset 27: pop rbp
        0xC3,                                            // ret
    };
    unsigned char* const code = page.Emit(fn, sizeof(fn));
    Check(code != nullptr, "emit probe function");
    unsigned char* const site = code + 4;
    const auto resume = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(code + 12));
    unsigned char* const thunk = EmitMidThunk(page, NetSyncHookHandler(kSyncPacketCapSite), nullptr, 0, resume);
    Check(thunk != nullptr, "emit packet-cap mid thunk");
    const auto jmp = JumpBytes(site, thunk, 8);
    Check(jmp.size() == 8, "jump bytes to packet-cap thunk");
    std::memcpy(site, jmp.data(), jmp.size());
    Check(page.Seal(), "seal probe page");

    alignas(16) std::uint8_t fakeFrame[0x660]{};
    auto* const sentPtr = reinterpret_cast<std::uint64_t*>(fakeFrame + 0x640);
    using ProbeFn = int(__fastcall*)(void*);
    const auto probe = reinterpret_cast<ProbeFn>(code);

    *sentPtr = 0;
    Check(probe(fakeFrame) == 1, "midhook allows sent=0 when cap=3");
    *sentPtr = 1;
    Check(probe(fakeFrame) == 1, "midhook allows sent=1 when cap=3 (vanilla would skip)");
    *sentPtr = 2;
    Check(probe(fakeFrame) == 1, "midhook allows sent=2 when cap=3");
    *sentPtr = 3;
    Check(probe(fakeFrame) == 0, "midhook skips sent=3 when cap=3");
    *sentPtr = 99;
    Check(probe(fakeFrame) == 0, "midhook skips sent=99 when cap=3");
    Check(GetNetSyncCounters().extraPacketsAllowed == 2, "counted 2 extra packets beyond vanilla cap 1");

    page.Release();
}

void TestSyncBudgetMidHookExecution() {
    // Execute SyncBudgetHandler via a real MidThunk in front of `cmp r9d, 0x14; jl skip` (0x75D752..0x75D762),
    // verifying that r9d, [rsp+0x40] (reloaded at 0x75D97F), [rsi+0x164] (cleared), and [rsi+0x168] (carryDebt)
    // all update accurately and `jl skip` never fires even when vanillaBudget is deeply negative.
    StateSyncSettings cfg;
    cfg.targetThresholdBytes = 850;
    cfg.minBudgetBytes = 450;
    cfg.maxCarryDebtBytes = 350;
    ResetNetSyncForTest(cfg);

    ThunkPage page;
    Check(page.Allocate(reinterpret_cast<const unsigned char*>(&TestSyncBudgetMidHookExecution)), "allocate budget thunk page");
    // Probe layout: int probe(void* fakeRsi, int vanillaBudget, int* outStackBudget)
    //   push rsi; push r15; sub rsp, 0x58
    //   mov rsi, rcx; mov r9d, edx; xor r15d, r15d
    //   mov [rsp+0x40], r9d
    //   <7-byte hook site: mov dword ptr [rsi+0x164], r15d>
    //   cmp r9d, 0x14 (41 83 F9 14)
    //   jl skip       (0F 8C 09 00 00 00)
    //   mov eax, r9d  (44 89 C8)
    //   jmp done      (EB 05)
    // skip:
    //   mov eax, -1   (B8 FF FF FF FF)
    // done:
    //   mov edx, [rsp+0x40]; mov [r8], edx
    //   add rsp, 0x58; pop r15; pop rsi; ret
    std::uint8_t fn[] = {
        0x56,                                      // push rsi
        0x41, 0x57,                                // push r15
        0x48, 0x83, 0xEC, 0x58,                    // sub rsp, 0x58
        0x48, 0x89, 0xCE,                          // mov rsi, rcx
        0x41, 0x89, 0xD1,                          // mov r9d, edx
        0x45, 0x31, 0xFF,                          // xor r15d, r15d
        0x44, 0x89, 0x4C, 0x24, 0x40,              // mov [rsp+0x40], r9d
        0x44, 0x89, 0xBE, 0x64, 0x01, 0x00, 0x00,  // offset 21: mov dword ptr [rsi+0x164], r15d (7 bytes)
        0x41, 0x83, 0xF9, 0x14,                    // offset 28: cmp r9d, 0x14
        0x0F, 0x8C, 0x05, 0x00, 0x00, 0x00,        // offset 32: jl skip (+5 -> offset 43)
        0x44, 0x89, 0xC8,                          // offset 38: mov eax, r9d (3)
        0xEB, 0x05,                                // offset 41: jmp done (+5 -> offset 48)
        0xB8, 0xFF, 0xFF, 0xFF, 0xFF,              // offset 43: mov eax, -1 (5)
        0x8B, 0x54, 0x24, 0x40,                    // offset 48: mov edx, [rsp+0x40]
        0x41, 0x89, 0x10,                          // mov [r8], edx
        0x48, 0x83, 0xC4, 0x58,                    // add rsp, 0x58
        0x41, 0x5F,                                // pop r15
        0x5E,                                      // pop rsi
        0xC3,                                      // ret
    };
    unsigned char* const code = page.Emit(fn, sizeof(fn));
    Check(code != nullptr, "emit budget probe function");
    unsigned char* const site = code + 21;
    const auto resume = static_cast<std::uint64_t>(reinterpret_cast<std::uintptr_t>(code + 28));
    unsigned char* const thunk = EmitMidThunk(page, NetSyncHookHandler(kSyncBudgetSite), site, 7, resume);
    Check(thunk != nullptr, "emit budget mid thunk");
    const auto jmp = JumpBytes(site, thunk, 7);
    Check(jmp.size() == 7, "jump bytes to budget thunk");
    std::memcpy(site, jmp.data(), jmp.size());
    Check(page.Seal(), "seal budget probe page");

    alignas(16) std::uint8_t fakeRsi[0x180]{};
    auto* const field164 = reinterpret_cast<std::int32_t*>(fakeRsi + 0x164);
    auto* const field168 = reinterpret_cast<std::int32_t*>(fakeRsi + 0x168);
    using ProbeFn = int(__fastcall*)(void*, int, int*);
    const auto probe = reinterpret_cast<ProbeFn>(code);

    *field164 = 123;
    *field168 = 50000;
    int stackBudget = 0;
    const int ret = probe(fakeRsi, -900, &stackBudget);
    Check(ret == 450, "budget midhook prevented <20 skip and returned floor 450");
    Check(stackBudget == 450, "budget midhook updated [rsp+0x40] to 450");
    Check(*field164 == 0, "displaced instruction cleared [rsi+0x164]");
    Check(*field168 == 350, "carryover debt [rsi+0x168] clamped to 350");
    Check(GetNetSyncCounters().recvStarvationPrevented == 1, "counted 1 prevented receive starvation");

    page.Release();
}

int VerifyAgainstEdf(const char* edfPath) {
    std::ifstream in(edfPath, std::ios::binary);
    if (!in) {
        std::printf("SKIP: no EDF.dll at %s\n", edfPath);
        return 77;
    }
    const std::vector<std::uint8_t> raw((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (raw.size() < sizeof(IMAGE_DOS_HEADER)) return 1;
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(raw.data());
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(raw.data() + dos->e_lfanew);
    Check(nt->FileHeader.TimeDateStamp == kImageTimeDateStamp, "EDF.dll TimeDateStamp matches 0x678CCB46");
    Check(nt->OptionalHeader.SizeOfImage == kImageSize, "EDF.dll SizeOfImage matches");

    // Map sections into a virtual-layout image buffer (read-only verification).
    std::vector<std::uint8_t> image(kImageSize, 0);
    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (unsigned i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++sec) {
        const std::size_t copy = std::min<std::size_t>(sec->SizeOfRawData, image.size() - sec->VirtualAddress);
        if (sec->PointerToRawData + copy <= raw.size())
            std::memcpy(image.data() + sec->VirtualAddress, raw.data() + sec->PointerToRawData, copy);
    }

    StateSyncSettings cfg;
    InitNetSync(image.data(), cfg);
    const auto patches = VerifiedNetSyncPatches(image.data());
    const auto calls = VerifiedNetSyncCalls(image.data());
    const auto hooks = VerifiedNetSyncHooks(image.data());
    Check(patches.size() == 2, "both SendReliable and SendUnreliable 0x484 buffer patches match EDF.dll");
    Check(calls.size() == 4, "all 4 NetSync call sites (SendReliable/Unreliable + RecvStore/Consume) match EDF.dll");
    Check(hooks.size() == 2, "both 75D2E0 budget and multi-packet cap mid-hooks match EDF.dll");
    for (const auto& call : calls) Check(NetSyncCallHandler(call.rva) != nullptr, "every call site has a handler");
    for (const auto& hook : hooks) Check(NetSyncHookHandler(hook.rva) != nullptr, "every mid-hook has a handler");
    return failures ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    TestPayloadLimits();
    TestSyncBudget();
    TestRecvQueuePreservation();
    TestPacketCapMidHookExecution();
    TestSyncBudgetMidHookExecution();
    if (argc >= 2 && argv[1][0] != '\0') {
        const int rc = VerifyAgainstEdf(argv[1]);
        if (rc == 77) return failures ? 1 : 77;
    }
    if (failures) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::printf("netsync tests passed\n");
    return 0;
}
