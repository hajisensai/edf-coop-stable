# 全军出击对接说明：扩展 ABI v3

本文写给全军出击（`EDF6VehicleCrew.dll`）的联机层（入口 `src/support_net.cpp`），说明从 ABI v2
迁到 v3 需要改什么。协议本身的设计见 [extension-transport.md](extension-transport.md)，头文件是
`src/extension_api.h`，可原样拷进全军出击仓库。

## 硬前提

- 全员同版本：EDF6Coop 2.11.0+，全军出击导出 `EDF6AF_SupportProtocolVersion() == 3`。
- Coop 只在版本号是 3 时发布 `EDF6DN_EXT = af-support/3`。
- 房主自己装了全军出击时，Coop 会把以下成员踢出房间：
  - 发布了别的 profile 的（`af-support/2`、`disabled` 等）；
  - 30 s 内没有发布 profile 的；
  - 已经收到过它的会话包（任一路径），但从第一次收到起 30 s 内仍没建起会话的世界参与者。还在加载世界、一个包都没发的成员不计时；
    会话超时（`TIMEOUT`）后从它的下一个包重新计时。
  - 踢人没生效（EOS 拒绝或成员仍在房间）时每 5 s 再踢一次。
- v3 没有兼容分支：`EDF6CoopGetExtensionApi(2, ...)` 返回 0，v2 的导出已删除，包括
  `EDF6CoopGetExtensionCapacity`、`EDF6CoopTrySendExtension`、`EDF6CoopPollExtensionBatch`。
- 全军出击这边同样不要写 v2 回退。

## 零配置

- 扩展消息默认走游戏自己的 EOS P2P，不再依赖 `[DirectNet] Mode=host`、端口转发、UPnP 或 IPv6。
- 直连链路建起来、且对端确认收得到我方直连包后，Coop 会自动改走直连；断了或只通单向时自动回到 EOS。换路不换 generation，上层感知不到。
- `worldEpoch` 只在本机有意义（全军出击按进程计数），Coop 不在机器之间比较它：两台机器打过的任务数不同也能正常建会话。
  本机换世界时，本机的所有会话重建，对端看到的是这一个 peer 的 `RESTARTED`。
- 全军出击不需要也不应该提示玩家「去开 Mode=host」。

## 取得 API

```c
#include "extension_api.h"
EDF6CoopExtensionApi api{};
auto get = (EDF6CoopGetExtensionApiFn)GetProcAddress(coop, "EDF6CoopGetExtensionApi");
if (!get || !get(EDF6COOP_EXTENSION_VERSION, sizeof(api), &api)) { /* Coop 太旧：本功能不出动，记一行日志 */ }
```

所有函数都是 `noexcept`、线程安全的，可以在游戏线程直接调用。调用方式是 `EDF6COOP_CALL`，也就是 `__cdecl`。

## 函数签名与语义

```c
uint32_t room(EDF6CoopRoomStatus* out);              // out->size = sizeof 先填；返回 1 = 已填
uint32_t peer(uint64_t rosterVersion, uint32_t index, EDF6CoopPeerStatus* out);
uint32_t send(uint64_t generation, const EDF6CoopPeer* peer, uint32_t lane,
              const void* data, uint32_t bytes, uint32_t maxPendingBytes, uint32_t maxPendingMessages);
uint32_t broadcast(uint64_t rosterVersion, uint32_t lane, const void* data, uint32_t bytes,
                   uint32_t maxPendingBytes, uint32_t maxPendingMessages);
uint32_t sendState(uint64_t generation, const EDF6CoopPeer* peer, uint32_t key, const void* data, uint32_t bytes);
uint32_t poll(uint64_t rosterVersion, EDF6CoopExtensionMessage* messages, uint32_t max,
              void* buffer, uint32_t bufferBytes, uint32_t* outCount);
uint32_t pollEvents(EDF6CoopPeerEvent* events, uint32_t max, uint32_t* outCount);
uint32_t flush(void);
```

### room

`EDF6CoopRoomStatus` 的字段：`ready`、`isHost`、`peerCount`、`rosterVersion`、`worldEpoch`、`local`、`host`。

- `ready = 1` 表示：本机在房间里，房间有全军出击世界，本机和房主都是参与者。
- 这只说明房间成立，不说明任何一个 peer 能发。能不能发要看每个 peer 自己的状态。
- `rosterVersion` 在房间、房主、世界纪元或参与者名单变化时才会变。它是 `peer()` 和 `poll()` 下标空间的版本号。

### peer

对 `index ∈ [0, peerCount)` 逐个查询，得到 `EDF6CoopPeerStatus`。各字段的含义：

| 字段 | 含义 |
|---|---|
| `state` | `UNAVAILABLE`（没有会话，比如不合格或已断开）/ `CONNECTING`（已知但还没就绪）/ `READY` |
| `generation` | 这个 peer 本次会话的代号。只有 `READY` 时才能拿来发消息。代号在进程内唯一，peer 每次重新 `READY` 都换新值，与其他 peer 无关 |
| `path` | `EOS` 或 `DIRECT`，joiner 之间的路径会再带上 `RELAYED`（经房主中转） |
| `rttMs` | 往返时延（ms） |
| `pendingBytes` / `pendingMessages` | 发往该 peer、尚未被确认的积压 |
| `id` | 该 peer 的 EOS ProductUserId 文本 |

`rosterVersion` 对不上时返回 0。

### send（可靠、按 lane 有序）

- `lane` 取 0..7（`EDF6COOP_EXTENSION_LANES`）。各 lane 之间互不阻塞，同一 lane 内严格有序。
- 返回值：

| 返回值 | 含义 |
|---|---|
| `ACCEPTED` | 已接收，保证按序送达，除非这一代结束 |
| `WOULD_BLOCK` | 该 peer 的未确认积压超过了调用方给的上限，消息没被收下。只影响这个 peer。可以下一帧重试，也可以合并或丢弃低优先级消息 |
| `STALE` | `generation` 不是该 peer 的当前代 |
| `UNAVAILABLE` | peer 不是 `READY`，或参数不合法：`bytes` 为 0 或大于 1024、lane 越界、上限大于最大值 |

- `maxPendingBytes` 不超过 1 MiB，`maxPendingMessages` 不超过 8192，传 0 表示用最大值。
- 接收端的 inbox 满了（应用不读）时，发送端看到的就是 `WOULD_BLOCK`。这种情况永远不会让会话或全房进入故障。

### broadcast（扇出）

- 房主调用时，发给所有已建立会话的 peer：要么全部收下，要么返回 `WOULD_BLOCK`。
- 客人调用时，只上行发一份，由房主在本地投递并扇出给其他人。
- 接收端看到的消息带 `EDF6COOP_EXTENSION_MESSAGE_BROADCAST` 标志，发送者是原发者，不是房主。
- `rosterVersion` 不是当前值时返回 `STALE`。

### sendState（只要最新值）

- 状态按 (peer, key) 只保留最新值：还没发出的旧值会被新值覆盖，不重传，过时的值在接收端丢弃。
- 返回值：

| 返回值 | 含义 |
|---|---|
| `SENT` | 已排队发送 |
| `DROPPED` | 被限流，如实返回。该会话的预算是 1 MiB/s，房主转发客人的 state 另有 2 MiB/s |
| `STALE` | `generation` 不是当前代 |
| `UNAVAILABLE` | peer 不可用或参数不合法 |

### poll

- 一次调用取一批消息。每条 `EDF6CoopExtensionMessage` 带这些字段：
  - `peer`：在当前 `rosterVersion` 下的下标；
  - `offset` 和 `bytes`：消息在 `buffer` 里的位置和长度；
  - `flags`：`STATE` 或 `BROADCAST`；
  - `key`：仅 state 消息有；
  - `lane`：仅可靠消息有；
  - `generation`：发送者在发这条消息时所处的代。
- 已经结束的代的消息不会交出来。
- 返回 0 表示 `rosterVersion` 不对，或者没有绑定。返回 1 时 `*outCount` 可能是 0。
- 读完后 inbox 腾出了空间，被压住的发送端会继续往这边发。

### pollEvents

- 事件是按 peer 的，有两种：
  - `READY`：带新 generation；
  - `DOWN`：带结束的 generation 和原因。原因有 `LEFT`、`TIMEOUT`、`RESTARTED`、`STALLED`、`HOST_LOST`、`ROOM`（`OVERFLOW` 保留，不再产生）。
- 返回 1 表示正常。返回 2 表示上次读取之后有事件丢失（队列超过 4096 条），只会返回一次。遇到 2 时，用 `room` 和 `peer`
  重新对一遍全部状态。

### flush

把各 peer 已排队的帧立刻打包发出。不调用 `flush` 时，帧最迟在 2 ms 后发出。合包的上限是 MTU 1170 字节，每个包只付一次包头。
**全军出击在每个游戏 tick 末尾调用一次**，这样同一 tick 内的所有消息会合成尽量少的包。

## 时序与隔离

- 会话的活性、重传和租约都在 Coop 自己的工作线程上运行：
  - 游戏线程卡住 10 s 不会掉会话，因为超时是 20 s。
  - 一个 peer 断开，只会让这个 peer 收到 `DOWN`，其他 peer 的 generation 不变，在途消息不受影响。
- 背压不是故障：
  - 接收方 inbox 满（不 poll）时，发送方只会看到 `WOULD_BLOCK`，会话不会因此 `STALLED`；接收方一读，积压立刻补发。
  - 房主到某个客人的中转积压达到 4 MiB 或 32768 条时，房主拒收发往它的新消息，压住的是**发送方**（它的 `send`
    返回 `WOULD_BLOCK`），不惩罚慢的接收方，谁的会话都不重置。
- 乱序暂存每条 lane 最多 4096 条、每个会话最多 512 KiB。

## 迁移步骤（support_net.cpp）

1. 把 `extension_api.h` 换成 v3 版本。`EDF6AF_SupportProtocolVersion()` 返回 3。
2. 删掉 v2 的部分：
   - `snapshot` 和整房 `generation` 的判断逻辑；
   - 对 `TrySend`、`PollBatch`、`Capacity` 的导出查找。
3. 每帧这样跑：
   1. 先调 `api.room(&r)`。`!r.ready` 时整个功能静默；`r.rosterVersion` 变了就重建 peer 表：对 `i < r.peerCount`
      调 `api.peer(r.rosterVersion, i, &s)`，按 `s.id` 建立映射，记下每个 peer 的 `state`、`generation` 和 `path`。
   2. 再循环调 `api.pollEvents`，按 peer 处理事件：
      - `DOWN` 只重置这一个 peer 的上层会话，比如它的输入流、它的载具或支援状态；
      - `READY` 只为这一个 peer 重新开始会话，比如向它发一次全量快照。
      - 不要再因为某一个 peer 的变化去重置整房。
   3. 用 `api.poll(r.rosterVersion, ...)` 取消息，按 `messages[i].peer` 下标对应到 peer。拿 `messages[i].generation` 和本地记录的
      generation 比对，不一致就丢弃。
   4. 发送时把各通道分到不同 lane，例如：
      - 0：操控输入（30 Hz）；
      - 1：载具和乘员事件；
      - 2：支援呼叫；
      - 3：地图指挥；
      - 4：大块数据或快照；
      - 5–7：其他。

      高频且只要最新值的数据（位置、姿态、瞄准）改用 `sendState`，key 写成「通道 << 16 | 实体」这类形式。
      `DROPPED` 是正常结果，不要重试。
   5. 发给所有人时，用 `api.broadcast(r.rosterVersion, lane, ...)` 代替逐个 `send`。
   6. 背压：给每个通道定 `maxPendingBytes` / `maxPendingMessages`，比如输入用小上限，快照用大上限。
      - 返回 `WOULD_BLOCK` 时，输入类数据合并成最新一帧，事件类数据在本地排队，下一帧再发。
      - 不要因为 `WOULD_BLOCK` 判 peer 故障。
   7. tick 末尾调用一次 `api.flush()`。
4. 准入不用全军出击自己做，Coop 房主侧会处理。全军出击只需要对 `UNAVAILABLE` 的 peer 保持静默。

## 常量

| 常量 | 值 |
|---|---|
| `EDF6COOP_EXTENSION_VERSION` | 3 |
| `EDF6COOP_EXTENSION_MAX_PAYLOAD` | 1024 |
| `EDF6COOP_EXTENSION_LANES` | 8 |
| `EDF6COOP_EXTENSION_MAX_PENDING_BYTES` | 1 MiB |
| `EDF6COOP_EXTENSION_MAX_PENDING_MESSAGES` | 8192 |
| `EDF6COOP_EXTENSION_INBOX_MESSAGES` | 8192 |
| `EDF6COOP_EXTENSION_COALESCE_US` | 2000 |
| `EDF6COOP_EXTENSION_MAX_STATE_KEYS` | 65536（接收端跟踪的 (发送者, key) 上限） |
| `EDF6AF_SUPPORT_PROTOCOL_VERSION` | 3 |
