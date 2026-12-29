# 联机底层同步三项根因修复（netsync）

2026-12-29。对象：Steam 版 `EDF.dll`（TimeDateStamp `0x678CCB46`）。实现：`multislot/src/netsync.h`、`multislot/src/netsync.cpp`、`multislot/src/netplayer_game.cpp`，测试：`multislot/tests/netsync_test.cpp`。所有地址与指令字节均直接核对 `EDF.dll` 汇编（证据级别 H）。

## 1. `SendReliable` / `SendUnreliable` 固定 `0x484` 缓冲堆越界（`0xC0000374`）

- `SendReliable`（`0x12D0AC0`，全 DLL 唯一调用点 `0x12C2E95`）：
  - `0x12D0B7B`：`mov edx, 0x484`（1156 字节）调 `0x74B0A0` 分配缓冲。
  - `0x12D0B96..0x12D0BB3` 写 12 字节包头，随后 `0x12D0BCF` 直接 `memcpy(buf + 12, payload, size)`。
  - `0x12D0BE6` 才检查 `size + 12 <= 0x578`（1400 字节），`0x12D0BFB` 再按实际长度 `resize`。
  - 结果：载荷 > 1144 字节时在检查前即越界写穿堆。
- `SendUnreliable`（`0x12D1040`，全 DLL 唯一调用点 `0x12C307D`）：
  - `0x12D108B`：`mov edx, 0x484` 调 `0x7498E0` 分配缓冲，写 4 字节包头后直接 `memcpy(buf + 4, payload, size)`，**全程无长度检查**。
  - 结果：载荷 > 1152 字节必写穿堆。
- **修法**：
  1. 两处 `0x484` 补为 `0x578`（1400 字节，与 `0x12D0BE6` 上限和接收路径上限一致，可靠包仍在 `0x12D0BFB` 缩回实际长度）；
  2. 重定向唯一调用点 `0x12C2E95` / `0x12C307D` 到 `SendReliableGuard` / `SendUnreliableGuard`，在进入拷贝前拒收 `> 1388` / `> 1396` 字节的载荷并限频记日志。

## 2. `0x75D2E0` 状态同步单包硬截断与 `< 20` 跳过接收消费

- 调用链：`Application::Update` `0x705693` → `0x788460` → `0x789D30` → `0x735D10` → `0x7370D0` → `0x7375C0` → `0x75D2E0`（由 `eosCore+0x18` 每 tick 门控，60 Hz）。
- 原版两处硬伤：
  1. `0x75D713..0x75D75D`：基础预算 `450` 字节减去 `max(0, otherBytes + [rsi+0x164] + [rsi+0x168] - 150)`，超出 `350` 的部分滚存到 `[rsi+0x168]`。`0x75D759` 执行 `cmp r9d, 0x14; jl 0x75DB6B`，而接收端应用循环 `0x75D8F4 call 0x758060` 落在跳转区间内——重火力事件流量把预算压到 `< 20` 时，**不仅不发状态，连收到的状态更新也不消费**。
  2. `0x75DA63`：`cmp qword ptr [rbp + 0x640], 1; jae 0x75DB32`（`rbp + 0x640` = `0x761E60` 发包计数 `+0x630`）。`0x75DB06` 本已为下一包写好序号头，但发满 1 包后所有剩余优先级桶里的对象全部跳过。
- **修法**：
  1. `0x75D752` 中段钩子（`SyncBudgetHandler`）：给状态同步设保底预算（默认 `[Netcode] StateSyncMinBudget=450`，硬下限 `20`），同时夹紧滚存欠债 `[rsi+0x168]`，并把单包刷出阈值提到 `[Netcode] StateSyncThreshold=850`（单包仍稳在 EOS 1170 字节上限内不触发分片）；同时回写 `r9d` 和 `[rsp+0x40]`（`0x75D97F` 重载处）。
  2. `0x75DA63` 中段钩子（`SyncPacketCapHandler`，`displacedSize=0`，通过 `rflags` CF 驱动紧随其后的 `jae 0x75DB32`）：把每 tick 发包上限放到 `[Netcode] StateSyncPackets=4`（1..16 可配）。

## 3. `0x757EC0` 接收端覆盖丢记录与玩家朝向补齐

- `0x7378F0` 在 `0x737CC2`（唯一调用点）调 `0x757EC0(recvSlot, &peer, seq, sharedStream, subKey)`，把流存进 per-`(peer, subKey)` 的 `unordered_map` 并**直接覆盖旧记录**；`0x75D8F4`（唯一调用点）调 `0x758060` 消费。
- 玩家 `subKey` 恒为 0：原版位置（`0x0001`）每 6 帧发、朝向（`0x0002`）每 6 帧发，EDF6Coop 的 `0x1000` 块默认每 2 帧发。在 45 ms（~2.7 帧）或 90 ms 合包下，只要后一条记录不含这些位，前一条记录就被覆盖丢弃。
- **修法**：
  1. 重定向 `0x737CC2`（`RecvStoreHook`）和 `0x75D8F4`（`RecvConsumeHook`）：有界队列记录每槽到达的流字节（按对象控制块指针防 ABA 复用，定期清理已释放控制块）；若同 `(peer, subKey)` 在一次消费前到达多条，则在原版 `0x758060` 之前按到达顺序用原版读流 `0x79A430` / `0x12B45A0` 逐条调 `NetworkObject::vtable[6]`（`+0x30`）重放被覆盖的旧记录，最后仍交原版 `0x758060` 执行一次 `vtable[18]`（`+0x90` 接收间隔平滑）、重放末条并清空原生表。无重复记录时零额外回放开销。
  2. `netplayer_game.cpp` 的 `MaskHook` 在发出 W2 玩家块时同时置原版位置位 `0x0001`，且在徒步存活态（原版已置 `0x0010`）下同步置朝向位 `0x0002`，把非开火时的朝向更新从 10 Hz 提到 30 Hz。

## 4. 验证

- 离线单测与原生指令测试：`NetSyncFundamental`、`NetSyncSitesMatchEDF`（核对真实 `EDF.dll` 全部补丁/调用/钩子字节，并在私有可执行页实跑两个中段钩子 thunk）、`DefaultIniKeys`、`PatchTablesMatchEDF`、`PluginLoad_*`、`GameNet_playersync`、`GameNet_mission4`、`GameNet_mission8`。
- 待双机实机验证：500+ 敌群下多包状态同步实际带宽、远端玩家 30 Hz 朝向手感与高负载事件风暴下的零不同步确认。
