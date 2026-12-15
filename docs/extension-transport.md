# Extension transport, ABI v3

EDF6Coop carries messages for an in-process extension (All Forces, `EDF6VehicleCrew.dll`) between the members of a
room. The ABI is declared in `src/extension_api.h`. All Forces' migration guide (in Chinese) is
[extension-abi-v3.md](extension-abi-v3.md).

## What changed from v2, and why

v2 rode on the direct link's own reliable domain. That design had these problems:

- It worked only when the room host had set `[DirectNet] Mode=host` and every guest had a live direct link. Without
  port forwarding, UPnP or IPv6, nothing worked, and nothing said so.
- The whole room was judged at once. When one member went 3 s without a packet, or the game thread stalled for 2 s
  (the room lease was renewed on every frame), the generation changed. That emptied every inbox and lost every
  message in flight for everyone.
- Each link had one ordered domain, so a lost input packet held up every other channel by one RTO.
- Every message was its own UDP packet, with about 140 B of overhead.
- There was no host fan-out.
- `sendState` reported success even when it was shed. A backlog over its limit faulted the whole room.

v3 replaces all of this with **extension sessions** (`src/ext_net.h`, `ext::ExtNet`). They sit above any carrier and
are independent of the direct link's game traffic.

## Topology and carriers

- The sessions form a star: the room host holds one session with each participant, and a joiner holds one with the
  host. Joiner-to-joiner messages are relayed by the host, which keeps ordering per (sender, lane) end to end.
- There are two carriers. A session uses whichever carrier is usable for each packet it sends, and switching
  carriers never changes a generation.
  - **EOS** is the base path and always present. It uses the game's own P2P interface, on socket `EDF6CoopX3`,
    channel `0xAE`, unreliable and unordered (the sessions handle repair and ordering themselves). Coop sends and
    reads this socket on the EOS tick. The game's own receive never sees these packets: `hookReceivePacket` takes
    everything on socket `EDF6CoopX3` first, on any channel. Coop's own receive asks for channel `0xAE` only and drops
    what comes on it from any other socket, so nothing else may use channel `0xAE`. Coop accepts a connection from
    every room member.
  - **Direct** is preferred whenever it is usable and proven: an authenticated direct link to that peer that has been
    heard from within 3 s and is not congested, **and** the peer's last PING (within 3 s) says our direct packets reach
    it. Until then, and on a link that carries one way only, packets go over EOS, and every HELLO / PING also goes over
    the direct link as a probe. Without an EOS carrier a usable direct link is used unproven. One session packet travels in one `MsgType::Ext` datagram (direct-link protocol
    9). It is unnumbered on the link, and only flows host↔client, never between joiners.
- No configuration is needed. With `Mode=off` and no reachable UDP, everything runs over EOS.

## Sessions

- Each side draws its session id from the steady clock in µs, so the ids only ever grow. A packet header is 20 bytes:
  `0xE6`, version 3, flags, the source session id and the destination session id.
- A peer's new session id is adopted only from a HELLO for the same room and protocol. HELLO carries no world: All
  Forces numbers its worlds per process, so two machines' world epochs differ and are never compared. A machine that
  enters another world starts all its sessions again, which its peers see as `RESTARTED` for that one peer.
- A session becomes established when a packet arrives that is addressed to our current id.
- If a peer starts a new session while ours is established, our session ends (`RESTARTED`) and is rebuilt.
- Liveness and timers run on Coop's own worker thread, never on the game thread:
  - 1 s pings.
  - A session ends after 20 s of silence (`TIMEOUT`).
  - A session ends if a reliable message on a lane stays unacknowledged for 20 s while the peer is still heard
    (`STALLED`). A lane whose receiver says it refuses more (busy, below) is not stalled: the receiver repeats that
    with every PING, and the 20 s count from its last busy news.
  - A game thread that stalls for 10 s stops only that machine's EOS carrier, and every session survives it.

## Peers, generations, events

- The peer list is All Forces' world participants, minus ourselves.
- A participant gets a session only if it is **eligible**: it is in the game's room and has published `EDF6DN_EXT =
  af-support/3` under its current identity commitment. A participant that is not eligible stays `UNAVAILABLE` and
  holds nobody else back.
- Each peer has its own state (`UNAVAILABLE`, `CONNECTING`, `READY`) and its own **generation**:
  - A generation is unique within the process.
  - It is new every time the peer becomes `READY` again after being down.
  - When it ends, everything queued from that generation is dropped, and sends that name it return `STALE`.
  - Nothing that happens to one peer changes another peer's generation.
- A joiner learns about the other joiners from the host on an internal control lane. The host introduces each pair to
  each other. Only after both sides have acknowledged knowing each other does the host tell them `READY`. So anything
  the host relays always reaches a joiner that can name its sender.
- When a session ends, the host tells everyone who had been introduced to that peer.
- Every change produces an event: `READY`, or `DOWN` with a reason (`LEFT`, `TIMEOUT`, `RESTARTED`, `STALLED`,
  `HOST_LOST`, `ROOM`; `OVERFLOW` is reserved and no longer produced). The ABI reports any loss of events.
- `rosterVersion` changes only when the room, the host, this machine's world epoch or the participant list changes. It
  identifies the peer index space that `peer()` and `poll()` use.

## Messages

- **Reliable**: `send(generation, peer, lane, ...)`.
  - There are 8 lanes, each ordered on its own, so a loss on one lane holds back nothing on another.
  - Frames are retransmitted after an RTO, taken from the session's RTT and clamped to 60–2000 ms with backoff. A
    frame is also retransmitted at once when three later frames have been acknowledged.
  - Acknowledgements are cumulative plus up to 16 ranges.
- **State**: `sendState(generation, peer, key, ...)`.
  - Only the latest value counts. A newer value for the same (peer, key) replaces an older one that has not been sent
    yet.
  - Values are never retransmitted, and older ones are discarded on arrival.
  - Each session has a token bucket of 1 MiB/s, and the host has 2 MiB/s for relayed state. When the bucket is empty
    the call returns `DROPPED`.
- **Broadcast**: `broadcast(rosterVersion, lane, ...)`.
  - The host sends to every established peer, all or nothing (`WOULD_BLOCK` if any of them is over the limits).
  - A joiner sends one copy to the host, which delivers it locally and fans it out. Receivers see
    `EDF6COOP_EXTENSION_MESSAGE_BROADCAST`.
- **Coalescing**:
  - Every frame bound for one peer (messages, acknowledgements, pings, state) is packed into packets of up to
    1170 bytes.
  - A packet leaves 2 ms after the first frame was queued, or as soon as `flush()` is called. All Forces calls it once
    per game tick.

## Backpressure and isolation

- `send` takes the caller's limits on that peer's unacknowledged backlog: bytes ≤ 1 MiB and messages ≤ 8192, where 0
  means the maximum. Over the limit it returns `WOULD_BLOCK`. The message was not taken, and nothing else changes.
- The receiver's inbox holds at most 8192 reliable messages. When it is full, the next frame of a lane is refused:
  it is not acknowledged, and the lane's ACKs carry a busy bit (repeated with every PING). The sender's backlog grows
  and its sends answer `WOULD_BLOCK`; it retransmits only the lane's oldest frame as a probe, and sends everything
  again at once when the receiver takes again. This never ends a session.
- Frames held out of order are capped at 4096 per lane and 512 KiB (the receive window) per session.
- The host relays a joiner's message only while every session it goes to has less than 4 MiB / 32768 relayed
  messages waiting. Otherwise the message is refused like a full inbox (busy): the **sender** is held back, the slow
  receiver keeps its session.
- A packet that the EOS queue cannot take is lost and repaired like any other loss. The queue holds 2048 packets or
  2 MiB and is drained every EOS tick.

## Admission

These rules apply to a host whose own All Forces is loaded. All of them are logged as `EXT REFUSED`. The host removes
a member when:

- the member published another extension profile (an older or newer ABI, or `disabled`): removed at once;
- the member published no profile within 30 s of being seen in the lobby, meaning it has no Coop of this version;
- the member is an eligible world participant, was heard (any session packet over either carrier), and has no
  established session 30 s after it was first heard. A member that sends nothing - still loading its world - is not
  counted; a session that ended (`TIMEOUT`) counts again only from its next packet.

A removal that did not take (EOS refused the kick, or the member is still listed) is asked for again every 5 s.

The host also publishes `EDF6DN_EXT_REQUIRED`, which names what the room needs. The netcode protocol is 5 and the
direct-link protocol is 9, so older builds are refused by the existing gates as well.
