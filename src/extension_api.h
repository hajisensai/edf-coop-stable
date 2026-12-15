#pragma once
#include <stddef.h>
#include <stdint.h>

// EDF6Coop extension transport, ABI version 3 (EDF6Coop 2.11.0, extension wire protocol 3, direct-link protocol 9).
// Versioned Windows x64 C ABI. Copy this header into consumers; never link C++ types. No callback throws across
// the ABI. Version 2 (and 1) are no longer served: EDF6CoopGetExtensionApi(2, ...) returns 0, and a room member
// whose EDF6Coop or All Forces speaks another version is refused by the room's host (docs/extension-transport.md).
//
// What changed from version 2 (docs/extension-abi-v3.md is the consumer's migration guide):
//   - Zero configuration. Messages travel over the game's own EOS P2P (always there) and, when a direct UDP link to
//     the room's host is up, over that instead; switching between the two never changes a generation.
//   - Per peer. Readiness, generation and inbox belong to each peer. A peer's trouble (timeout, restart, stall) ends
//     that peer's generation only, and is reported as an event naming it. The room as a whole only changes when the
//     participant list, the host, the room or this machine's world changes (rosterVersion). World epochs are each
//     machine's own (All Forces numbers its worlds per process) and are never compared between machines.
//   - Lanes. Reliable messages are ordered per (sender, lane); EDF6COOP_EXTENSION_LANES independent lanes, so a lost
//     message on one lane never holds back another lane.
//   - Messages to one destination are coalesced into one datagram (flush at the end of a frame, or by Coop's worker
//     within EDF6COOP_EXTENSION_COALESCE_US).
//   - broadcast: a joiner uploads one copy; the host fans it out.
//   - Honest results: sendState says whether it was dropped; a reliable backlog over the caller's limit answers
//     WOULD_BLOCK for that peer only, it never faults the room.
#define EDF6COOP_EXTENSION_VERSION 3u
#define EDF6COOP_EXTENSION_MAX_PAYLOAD 1024u
#define EDF6COOP_EXTENSION_MAX_PEERS 1024u
#define EDF6COOP_EXTENSION_LANES 8u
// Default (and largest) per-peer reliable backlog a send may leave behind: maxPendingBytes / maxPendingMessages 0.
#define EDF6COOP_EXTENSION_MAX_PENDING_BYTES (1024u * 1024u)
#define EDF6COOP_EXTENSION_MAX_PENDING_MESSAGES 8192u
// Reliable messages queued for the application before Coop stops acknowledging more (the senders then see their
// backlog grow and get WOULD_BLOCK): backpressure, never a reset.
#define EDF6COOP_EXTENSION_INBOX_MESSAGES 8192u
// Longest a message waits in Coop's coalescing buffer when the application does not call flush.
#define EDF6COOP_EXTENSION_COALESCE_US 2000u
// (sender, key) pairs one receiver tracks; state of a further pair is dropped until that sender's generation ends.
#define EDF6COOP_EXTENSION_MAX_STATE_KEYS 65536u
// All Forces' EDF6AF_SupportProtocolVersion() that this ABI pairs with; the lobby marker is "af-support/3".
#define EDF6AF_SUPPORT_PROTOCOL_VERSION 3u
#if defined(_WIN32)
#define EDF6COOP_CALL __cdecl
#else
#define EDF6COOP_CALL
#endif

#pragma pack(push, 8)
typedef struct EDF6CoopPeer { char id[65]; } EDF6CoopPeer;  // EOS ProductUserId text, NUL-terminated

// The room as this machine sees it. ready: in a room whose participant list is known (peers may still be
// connecting: see each peer's state). rosterVersion changes only when the participant list, the host, the room or
// the world (worldEpoch) changes; peer indexes (api.peer, EDF6CoopExtensionMessage.peer) are valid for one
// rosterVersion. A peer's own trouble never changes it.
typedef struct EDF6CoopRoomStatus {
    uint32_t size;  // caller sets sizeof(EDF6CoopRoomStatus)
    uint32_t ready;
    uint32_t isHost;
    uint32_t peerCount;  // remote participants (local excluded), sorted by id
    uint64_t rosterVersion;
    uint64_t worldEpoch;
    EDF6CoopPeer local;
    EDF6CoopPeer host;
} EDF6CoopRoomStatus;

#define EDF6COOP_PEER_UNAVAILABLE 0u  // no session (connecting for the first time, or down)
#define EDF6COOP_PEER_CONNECTING 1u   // joiner only: the host introduced this peer; its messages may arrive, send waits
#define EDF6COOP_PEER_READY 2u        // send / sendState / broadcast reach it
#define EDF6COOP_PATH_NONE 0u
#define EDF6COOP_PATH_EOS 1u          // the game's EOS P2P
#define EDF6COOP_PATH_DIRECT 2u       // EDF6Coop's direct UDP link
#define EDF6COOP_PATH_RELAYED 0x100u  // joiner-to-joiner: through the host, over the host route's path (bit or'ed)
typedef struct EDF6CoopPeerStatus {
    uint32_t size;  // caller sets sizeof(EDF6CoopPeerStatus)
    uint32_t state;
    // Nonzero once the peer was first reachable. A new value (unique in this process) every time this peer's session
    // starts again; everything of an older generation is gone (queued messages dropped, sends refused as STALE).
    uint64_t generation;
    uint32_t path;
    uint32_t rttMs;
    uint32_t pendingBytes;     // reliable bytes queued or unacknowledged on the route to this peer
    uint32_t pendingMessages;
    EDF6CoopPeer id;
} EDF6CoopPeerStatus;

#define EDF6COOP_PEER_EVENT_READY 1u  // generation: the new one
#define EDF6COOP_PEER_EVENT_DOWN 2u   // generation: the one that ended
#define EDF6COOP_PEER_REASON_NONE 0u
#define EDF6COOP_PEER_REASON_LEFT 1u         // no longer a participant (left, removed)
#define EDF6COOP_PEER_REASON_TIMEOUT 2u      // nothing heard for the liveness timeout (20 s)
#define EDF6COOP_PEER_REASON_RESTARTED 3u    // the peer began a new session (its process or its side reset)
#define EDF6COOP_PEER_REASON_STALLED 4u      // a reliable message went unacknowledged for 20 s while the peer was heard
#define EDF6COOP_PEER_REASON_OVERFLOW 5u     // reserved, never reported: a relay backlog holds the senders back
#define EDF6COOP_PEER_REASON_HOST_LOST 6u    // joiner: the session with the host ended, so every relayed peer did
#define EDF6COOP_PEER_REASON_ROOM 7u         // room, host or world changed
typedef struct EDF6CoopPeerEvent {
    uint32_t kind;
    uint32_t reason;
    uint64_t generation;
    EDF6CoopPeer id;
} EDF6CoopPeerEvent;

// One delivered message. peer: its sender's index for the rosterVersion poll was called with; generation: the
// sender's generation it came in (drop it when it is not the one you hold for that peer). offset/bytes: where its
// payload is in the buffer. flags: STATE (a sendState message, key is its key), BROADCAST (sent with broadcast).
#define EDF6COOP_EXTENSION_MESSAGE_STATE 1u
#define EDF6COOP_EXTENSION_MESSAGE_BROADCAST 2u
typedef struct EDF6CoopExtensionMessage {
    uint32_t peer, offset, bytes, flags, key, lane;
    uint64_t generation;
} EDF6CoopExtensionMessage;

// send / broadcast results.
#define EDF6COOP_EXTENSION_SEND_UNAVAILABLE 0u  // bad arguments, not in a room, peer not READY
#define EDF6COOP_EXTENSION_SEND_ACCEPTED 1u     // queued reliably (not: delivered)
#define EDF6COOP_EXTENSION_SEND_WOULD_BLOCK 2u  // over the given backlog limit for that peer: nothing queued, retry later
#define EDF6COOP_EXTENSION_SEND_STALE 3u        // generation / rosterVersion is not the current one
// sendState results.
#define EDF6COOP_EXTENSION_STATE_UNAVAILABLE 0u
#define EDF6COOP_EXTENSION_STATE_SENT 1u      // queued for the next datagram (it may still be lost: state is unreliable)
#define EDF6COOP_EXTENSION_STATE_DROPPED 2u   // dropped now, over the route's state budget; send the next one
#define EDF6COOP_EXTENSION_STATE_STALE 3u

typedef struct EDF6CoopExtensionApi {
    uint32_t size;
    uint32_t version;
    // 1 with *out filled (ready may be 0); 0 for bad arguments.
    uint32_t (EDF6COOP_CALL *room)(EDF6CoopRoomStatus* out);
    // 1 with the peer at index (0..peerCount-1) of rosterVersion; 0 when the index or rosterVersion is not current.
    uint32_t (EDF6COOP_CALL *peer)(uint64_t rosterVersion, uint32_t index, EDF6CoopPeerStatus* out);
    // A reliable message on lane (0..LANES-1), ordered per (sender, lane), to a READY peer of that generation.
    // maxPendingBytes / maxPendingMessages: the backlog to that peer this send may leave (0: the defaults above, also
    // the largest allowed). Over it: WOULD_BLOCK, nothing changes.
    uint32_t (EDF6COOP_CALL *send)(uint64_t generation, const EDF6CoopPeer* peer, uint32_t lane, const void* data,
                                  uint32_t bytes, uint32_t maxPendingBytes, uint32_t maxPendingMessages);
    // The same message to every READY peer. A joiner sends one copy to the host, which delivers it to itself and
    // relays it to every other participant that is READY there. Host: admitted only when every READY peer is within
    // the limits (else WOULD_BLOCK, nothing queued). UNAVAILABLE when no peer is READY.
    uint32_t (EDF6COOP_CALL *broadcast)(uint64_t rosterVersion, uint32_t lane, const void* data, uint32_t bytes,
                                       uint32_t maxPendingBytes, uint32_t maxPendingMessages);
    // "The latest replaces the previous" under a caller-chosen key: unreliable, never retransmitted, outside the
    // reliable backlog. A newer one still in the coalescing buffer replaces the older in place. Keys are per sender.
    uint32_t (EDF6COOP_CALL *sendState)(uint64_t generation, const EDF6CoopPeer* peer, uint32_t key, const void* data,
                                       uint32_t bytes);
    // Up to maxMessages queued messages (reliable and state, arrival order) under one lock; payloads packed into
    // buffer. A message that does not fit stays queued (pass at least MAX_PAYLOAD bytes). Messages of a generation
    // that ended are dropped, never returned. 1 with *outCount (possibly 0); 0 when rosterVersion is not current
    // (re-enumerate; nothing is lost) or the arguments are bad.
    uint32_t (EDF6COOP_CALL *poll)(uint64_t rosterVersion, EDF6CoopExtensionMessage* messages, uint32_t maxMessages,
                                  void* buffer, uint32_t bufferBytes, uint32_t* outCount);
    // Peer READY / DOWN events in order (at most 4096 kept; when more were dropped, *outCount is 0 and the call
    // returns 2 once: re-read every peer's status). 1 with *outCount otherwise, 0 for bad arguments.
    uint32_t (EDF6COOP_CALL *pollEvents)(EDF6CoopPeerEvent* events, uint32_t maxEvents, uint32_t* outCount);
    // Sends what this frame queued now instead of within COALESCE_US. Call once at the end of the frame's sends.
    uint32_t (EDF6COOP_CALL *flush)(void);
} EDF6CoopExtensionApi;
typedef uint32_t (EDF6COOP_CALL *EDF6CoopGetExtensionApiFn)(
    uint32_t version, uint32_t outSize, EDF6CoopExtensionApi* out);

// The layout is the ABI (Windows x64): a change to any of these is a new EDF6COOP_EXTENSION_VERSION.
#if defined(_WIN64)
#if defined(__cplusplus)
#define EDF6COOP_ABI_ASSERT(c, m) static_assert(c, m)
#else
#define EDF6COOP_ABI_ASSERT(c, m) _Static_assert(c, m)
#endif
EDF6COOP_ABI_ASSERT(sizeof(EDF6CoopPeer) == 65, "EDF6CoopPeer");
EDF6COOP_ABI_ASSERT(sizeof(EDF6CoopRoomStatus) == 168 && offsetof(EDF6CoopRoomStatus, rosterVersion) == 16 &&
                        offsetof(EDF6CoopRoomStatus, worldEpoch) == 24 && offsetof(EDF6CoopRoomStatus, local) == 32 &&
                        offsetof(EDF6CoopRoomStatus, host) == 97, "EDF6CoopRoomStatus");
EDF6COOP_ABI_ASSERT(sizeof(EDF6CoopPeerStatus) == 104 && offsetof(EDF6CoopPeerStatus, generation) == 8 &&
                        offsetof(EDF6CoopPeerStatus, path) == 16 && offsetof(EDF6CoopPeerStatus, pendingMessages) == 28 &&
                        offsetof(EDF6CoopPeerStatus, id) == 32, "EDF6CoopPeerStatus");
EDF6COOP_ABI_ASSERT(sizeof(EDF6CoopPeerEvent) == 88 && offsetof(EDF6CoopPeerEvent, generation) == 8 &&
                        offsetof(EDF6CoopPeerEvent, id) == 16, "EDF6CoopPeerEvent");
EDF6COOP_ABI_ASSERT(sizeof(EDF6CoopExtensionMessage) == 32 && offsetof(EDF6CoopExtensionMessage, lane) == 20 &&
                        offsetof(EDF6CoopExtensionMessage, generation) == 24, "EDF6CoopExtensionMessage");
EDF6COOP_ABI_ASSERT(sizeof(EDF6CoopExtensionApi) == 72 && offsetof(EDF6CoopExtensionApi, room) == 8 &&
                        offsetof(EDF6CoopExtensionApi, peer) == 16 && offsetof(EDF6CoopExtensionApi, send) == 24 &&
                        offsetof(EDF6CoopExtensionApi, broadcast) == 32 && offsetof(EDF6CoopExtensionApi, sendState) == 40 &&
                        offsetof(EDF6CoopExtensionApi, poll) == 48 && offsetof(EDF6CoopExtensionApi, pollEvents) == 56 &&
                        offsetof(EDF6CoopExtensionApi, flush) == 64, "EDF6CoopExtensionApi");
#undef EDF6COOP_ABI_ASSERT
#endif

// AF -> Coop, in-process only. The producer snapshots actual current-world player
// PUIDs atomically. Lobby users alone are not participants. ready is 0 while the
// world is loading, after an unknown player enters it without catch-up, or outside
// a mission. worldEpoch identifies a world lifetime, including pointer reuse.
#define EDF6AF_MISSION_PARTICIPANTS_VERSION 1u
#define EDF6AF_MISSION_MAX_PARTICIPANTS 1024u
typedef struct EDF6AFMissionParticipants {
    uint32_t size;
    uint32_t ready;
    uint32_t participantCount;
    uint32_t reserved;
    uint64_t worldEpoch;
    EDF6CoopPeer participants[EDF6AF_MISSION_MAX_PARTICIPANTS];
} EDF6AFMissionParticipants;
typedef uint32_t (EDF6COOP_CALL *EDF6AFGetMissionParticipantsFn)(
    uint32_t version, uint32_t outSize, EDF6AFMissionParticipants* out);
typedef uint32_t (EDF6COOP_CALL *EDF6AFAllowMissionPlayerFn)(int32_t missionIndex);
typedef uint32_t (EDF6COOP_CALL *EDF6CoopResolveMissionPlayerPuidFn)(int32_t missionIndex, EDF6CoopPeer* out);
typedef uint32_t (EDF6COOP_CALL *EDF6CoopMissionAdmissionReadyFn)(void);

// World lifecycle authority, independent of whether extension transport/quorum is ready.
// phase: 0 unknown, 1 verified lobby, 2 loading, 3 sealed, 4 invalid.
#define EDF6AF_MISSION_ADMISSION_VERSION 1u
typedef struct EDF6AFMissionAdmissionState {
    uint32_t size;
    uint32_t phase;
    uint32_t participantCount;
    uint32_t reserved;
    uint64_t worldEpoch;
    EDF6CoopPeer participants[EDF6AF_MISSION_MAX_PARTICIPANTS];
} EDF6AFMissionAdmissionState;
typedef uint32_t (EDF6COOP_CALL *EDF6AFGetMissionAdmissionStateFn)(
    uint32_t version, uint32_t outSize, EDF6AFMissionAdmissionState* out);
typedef void (EDF6COOP_CALL *EDF6AFMissionPlayerCreatedFn)(int32_t missionIndex, const void* object, const void* control);
#pragma pack(pop)
