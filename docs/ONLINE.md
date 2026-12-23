# Online co-op (experimental: the games drift apart)

Online co-op lets two players on different machines play the [two-player co-op](COOP.md) together. It uses **lockstep of
inputs**: each machine runs the whole game, and the only thing that crosses the network is each player's controller state for each
frame. Both machines apply the same inputs at the same frames, so, if the game is deterministic, they compute the same game.

The parts: the **relay server** in [`server/`](../server) and the **runtime client** in `runtime/net.c`.

## Playing

1. Run the relay somewhere both players can reach (UDP port 27015 open): `cd server && go run . -listen :27015`.
2. In the launcher, Game and display tab, turn on "Play online with a friend through a relay" and type the relay's `host:port` and
   a room name; the other player types the same. Or set `STW_ONLINE=host:port STW_ROOM=name` (co-op is turned on by itself).
3. Start the game on both machines. Each waits for the other (the console says so), and both start together. The first to join is
   player 1 and drives the menus; each machine's controller (port 1, or keyboard and mouse) drives its own player.

## Status

Tested on one PC with two game instances and the relay on 127.0.0.1 (scripted pads): both instances go through the menus together,
load level 1 and show both Spartans moving the same way, at 58 fps, with almost no waiting for inputs (about 25 ms in 600 frames).

**The games do not stay identical yet.** The state hash (both players' positions and health) differs from about frame 2260, when
the level is loaded, and the difference grows. The likely reason: the game's simulation follows the real clock (the time it reads
from the kernel's timers and performance counter), so two machines that render at slightly different moments step it by slightly
different amounts, and loading threads finish at different frames. Next steps: give the guest a clock that advances by exactly one
frame per lockstep frame while online, hold the frame count still during loads, then widen the hash (enemies, random seed) to find
what else differs.

How the client works: the frame boundary is the game's present (Swap), which runs in menus and during play. At each one the client
samples this machine's controller, sends it for frame N + 3, and waits until it holds both players' inputs for frame N; the game's
reads of ports 0 and 1 then return those. A thread receives packets and repeats the unacknowledged window every 30 ms.

## Running the relay

The relay is a small Go program (standard library only) in `server/`.

```sh
cd server
go run . -listen :27015 -log info      # or: go build -o phalanx-relay . && ./phalanx-relay
```

| Flag | Default | Meaning |
| --- | --- | --- |
| `-listen` | `:27015` | UDP address to listen on |
| `-log` | `info` | `debug`, `info`, `warn` or `error` |
| `-timeout` | `5s` | a player with no packet for this long times out and enters its grace period |
| `-grace` | `10s` | how long a timed-out player's slot is held for a rejoin before the room closes |
| `-maxsave` | `4194304` | largest save, in bytes, a host may send through the relay (4 MiB) |

Open UDP port 27015 (or the one chosen) on the machine that runs it. The relay never simulates anything and never looks inside the
inputs or the save; it pairs two players in a room, forwards the host's save to the guest, starts both at frame 0 and forwards
their inputs.

To check a relay, `go run ./cmd/fakeclient -server HOST:27015 -loss 0.2` plays two fake clients through it with 20 % packet loss in
each direction: the host sends a 300 KB synthetic save (`-save`, 0 for none) that the guest checks byte for byte, then both play
and the check fails if any frame's inputs arrive wrong, missing or out of order. `go test ./...` runs the unit tests and the
same check on localhost.

## Sessions and rooms

* A room holds exactly two players. Players find each other by a **room name** they agree on: 1 to 32 bytes of printable ASCII
  without spaces (0x21..0x7E), case-sensitive.
* The first to join is the host, **slot 0** (player 1); the second is the guest, **slot 1** (player 2). A third player is refused
  (room full).
* A player is in at most one room. The game starts at START (see [Starting a game](#starting-a-game)), not when the second player
  joins.
* Keepalive: a client sends a packet at least once a second. During play the INPUT packets (one per frame) are enough; before START
  the save and READY packets count, and otherwise the client sends PING and the relay answers with STATE.

### Session token

* On a successful JOIN the relay draws a random **16-byte token** (from the operating system's secure random source) and returns it
  in STATE. Every later client packet (everything but JOIN) carries the token right after the header.
* The relay identifies a player **by token, not by address**. A packet with a known token from a new address (the player's NAT
  rebound its port, or the player moved to another network) moves the player to that address; the relay answers there from then on.
* A packet with an unknown token is answered with REJECT reason 7 (unknown session): the room was closed, or the relay restarted.
  The client must JOIN again.
* A JOIN repeated from the address the relay already has for a player of the same room (because the STATE was lost) is answered
  with that player's STATE and the same token. A JOIN from that address for a different room gets REJECT reason 5.
* Anyone who learns the token can act as that player. The token travels in the clear, like the rest of the protocol: it guards
  against stray packets and address changes, not against an attacker on the path.

### Timeout, grace period and rejoin

* If the relay hears nothing from a player for the **timeout** (5 s, `-timeout`), the player is *away*: its slot is held for the
  **grace period** (10 s, `-grace`) and the room keeps everything (the inputs, the acknowledgements, the save transfer state, READY).
* While a player is away the other player gets **PEER_WAITING** at once and then once a second, with the milliseconds left before
  the room closes. Its STATE packets have the "peer away" flag. The present player keeps sending INPUT (the relay stores it and
  answers with INPUTS to the present player only); the game stalls by itself, since the away player's inputs stop.
* **Rejoin:** an away player comes back by sending any packet with its token, from any address. The relay then sends STATE to both
  players (flag cleared) and handles the packet as usual. Nothing is resent from scratch: each side's INPUTS window starts at that
  client's own acknowledgement, so play resumes with no frame lost. A client that comes back simply keeps doing what it did
  (INPUT with its unacknowledged window, or READY / save packets before START).
* If the grace period runs out (nothing for timeout + grace, 15 s by default), the room closes: the other player gets CLOSED
  (reason 2) and both tokens become unknown. A room with only one player closes the same way, with no one to tell.
* LEAVE closes the room at once: the other player gets CLOSED (reason 1). There is no rejoin after LEAVE.

### Build ID

JOIN carries a 32-byte **build ID**, opaque to the relay: the runtime computes it (for example a SHA-256 over its own build and
the identity of the game disc in use) so that two games that would not run the same simulation never meet. The first player's
build ID becomes the room's; a later JOIN with a different one gets REJECT reason 8 (build mismatch), and the room is unchanged.

## Frames and input delay

* Frames are numbered from 0, counted in game frames (the game's fixed update; at 60 fps, 60 per second), as `uint32`.
* **Input delay is fixed at 3 frames.** The controller state sampled at local frame N applies at frame **N + 3**. Every frame number in
  the packets is the frame at which an input *applies*, not the frame it was sampled at.
* Frames 0, 1 and 2 have no sampled input: both players' inputs for them are the neutral (all-zero) blob, implicitly. The first frame
  that carries real input, and the first frame in the packets, is frame 3.
* A client may simulate frame N only when it holds both players' inputs for N. If they have not arrived, the game waits (the frame
  stalls); the 3 frames of delay hide up to about 50 ms of network delay before that happens.

## The input blob

One player's controller state for one frame is a **32-byte opaque blob**. The relay never interprets it; only the clients do. The C
client packs into it the Xbox pad state the runtime already produces (`PadState` in `runtime/pad.h`), little-endian:

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 2 | `buttons` (XINPUT_GAMEPAD_* bits: d-pad, Start, Back, thumb clicks) |
| 2 | 8 | `analog[8]`: A, B, X, Y, Black, White, left trigger, right trigger (0..255) |
| 10 | 8 | `lx`, `ly`, `rx`, `ry` (int16 each) |
| 18 | 14 | reserved, zero |

The layout of the blob belongs to the client; changing it needs no relay change (but both players must use the same one, so it
should go with the protocol version).

## Packets

UDP datagrams, one packet each. All integers are **little-endian**. Every packet starts with a 6-byte header:

| Offset | Size | Field |
| --- | --- | --- |
| 0 | 4 | magic: the ASCII bytes `PHLX` |
| 4 | 1 | protocol version, currently **2** |
| 5 | 1 | packet type |

A packet with another magic is dropped silently. A packet with the right magic and another version is answered with REJECT (reason 1)
and otherwise ignored; version 1 clients therefore learn they must update. A packet whose length does not match its type exactly is
dropped. Client packets have types below 0x80, relay packets 0x80 and above.

Every client packet except JOIN carries the session token right after the header, so its own fields start at offset 22:

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 16 | session token (from STATE) |

### Client to relay

**JOIN (0x01)**: enter a room. Repeat it (every 50 to 250 ms) until a STATE arrives; a repeated JOIN to the same room is harmless.
No token. 39 + L bytes.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 32 | build ID |
| 38 | 1 | name length L (1..32) |
| 39 | L | room name |

**PING (0x02)**: keepalive, just the token (22 bytes). Answered with STATE.

**LEAVE (0x03)**: leave the room, just the token (22 bytes). The room is closed and the other player gets CLOSED (reason 1). Not
answered.

**INPUT (0x04)**: the sender's inputs and its acknowledgement. 44 bytes + 32 per entry (at most 556 bytes). Before START it is
ignored and answered with STATE.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 16 | token |
| 22 | 4 | `ack`: the client holds both players' inputs for every frame below `ack` (starts at 3) |
| 26 | 4 | `first`: the frame the first entry applies at |
| 30 | 1 | `count`: number of entries, 0..16 |
| 31 | 1 | flags: bit 0 = the hash fields are valid; other bits zero |
| 32 | 4 | `hash_frame`: the frame the hash is for |
| 36 | 8 | `hash`: the client's hash of its game state after simulating `hash_frame` |
| 44 | 32 × count | the blobs for frames `first` .. `first + count - 1` |

**READY (0x05)**: the client can start frame 0. 54 bytes. Repeat it (every 10 to 100 ms) until START arrives.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 16 | token |
| 22 | 32 | SHA-256 of the save the client will start from; all zero = a new game |

**SAVE_BEGIN (0x06)**, host only, before START: announces the save. 58 bytes. Repeat it until the first SAVE_ACK arrives.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 16 | token |
| 22 | 4 | total size in bytes (1 .. the relay's `-maxsave`) |
| 26 | 32 | SHA-256 of the whole save |

**SAVE_CHUNK (0x07)**, host only, before START: save bytes. 28 bytes + data (at most 1052 bytes).

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 16 | token |
| 22 | 4 | `offset` of the first byte in the save |
| 26 | 2 | `length` of the data, 1..1024; `offset + length` ≤ total size |
| 28 | length | data |

**SAVE_ACK (0x08)**, guest only, before START: the guest holds every save byte below `next`. 26 bytes. Sent in answer to every
SAVE_BEGIN and SAVE_CHUNK the guest receives (also repeated ones, also after the save is complete).

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 16 | token |
| 22 | 4 | `next`: highest contiguous offset received (0 before any data; the total size when complete) |

### Relay to client

**STATE (0x81)**: the recipient's room and session. 26 bytes. Sent in answer to JOIN and PING, to both players when the second one
joins and when an away player rejoins, and in answer to INPUT before START.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 1 | slot: 0 = host (player 1), 1 = guest (player 2) |
| 7 | 1 | players in the room: 1 or 2 (an away player still counts) |
| 8 | 1 | input delay in frames (3) |
| 9 | 1 | flags: bit 0 = started (START was sent), bit 1 = the other player is away (grace period); other bits zero |
| 10 | 16 | the recipient's session token |

**REJECT (0x82)**: the packet was refused. 7 bytes. Its layout is the same in every protocol version, so a client always reads it
whatever the version byte says.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 1 | reason (below) |

| Reason | Meaning |
| --- | --- |
| 1 | version mismatch: update the game |
| 2 | room full |
| 3 | bad room name |
| 4 | (version 1 only: not in a room; no longer sent) |
| 5 | this address is already in another room |
| 6 | the relay has too many rooms |
| 7 | unknown session token: JOIN again (the room was closed or the relay restarted) |
| 8 | build mismatch: the other player runs a different build or disc |
| 9 | the save is over the relay's size limit |

**INPUTS (0x83)**: both players' inputs and the relay's acknowledgement. 15 bytes + 64 per entry (at most 1039 bytes).

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 4 | `ack`: the relay holds every blob of *this client* below frame `ack` |
| 10 | 4 | `first`: the frame of the first entry |
| 14 | 1 | `count`: 0..16 |
| 15 | 64 × count | per frame: slot 0's blob (32 bytes), then slot 1's blob (32 bytes) |

**DESYNC (0x84)**: the two players' state hashes differ. 26 bytes.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 4 | frame |
| 10 | 8 | slot 0's hash |
| 18 | 8 | slot 1's hash |

**CLOSED (0x85)**: the room is gone; the client must stop and JOIN again to play again. 7 bytes.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 1 | reason: 1 the other player left, 2 the other player's grace period ran out |

**PEER_WAITING (0x86)**: the other player timed out; its slot is held. 11 bytes. Sent when it happens and once a second after.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 1 | slot of the away player |
| 7 | 4 | milliseconds left before the room closes |

**START (0x87)**: both players are ready; frame 0 begins now. 38 bytes. Sent to both once, then again in answer to any READY.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 32 | SHA-256 of the save both start from; all zero = a new game |

**SAVE_BEGIN (0x88)**, to the guest: the host's SAVE_BEGIN, forwarded. 42 bytes.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 4 | total size |
| 10 | 32 | SHA-256 of the whole save |

**SAVE_CHUNK (0x89)**, to the guest: the host's SAVE_CHUNK, forwarded. 12 bytes + data (at most 1036 bytes).

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 4 | `offset` |
| 10 | 2 | `length`, 1..1024 |
| 12 | length | data |

**SAVE_ACK (0x8A)**, to the host: the guest's SAVE_ACK, forwarded (lowered to the total size if above it). 10 bytes.

| Offset | Size | Field |
| --- | --- | --- |
| 6 | 4 | `next` |

## Starting a game

Both games must start from the same state at the same frame 0. Before START the host may send its save to the guest through the
relay; then both send READY and the relay starts both.

### Save transfer

The save is opaque to the relay (it is whatever the runtime needs to put both games in the same state: a memory card save, for
example). The transfer is chunked and acknowledged over UDP:

1. The host sends SAVE_BEGIN (size, SHA-256) until the first SAVE_ACK comes back. The relay accepts one save per room, from the
   host, before START, with a size from 1 to `-maxsave` (4 MiB; larger: REJECT reason 9). A SAVE_BEGIN with a different size or
   hash than the room's accepted one is dropped. Before the guest joins there is no one to forward to, so the host just repeats.
2. The host sends SAVE_CHUNKs at fixed boundaries (offsets that are multiples of 1024; each chunk 1024 bytes except the last), in a
   window past the guest's `next` (the fake client keeps 64 chunks in flight and cycles through the window, 16 chunks per frame
   step). Chunks the guest already has are harmless.
3. The guest keeps every chunk inside the save (also out of order), and answers every SAVE_BEGIN and SAVE_CHUNK with SAVE_ACK
   carrying `next`, the end of the contiguous bytes it holds. The host moves its window forward as `next` grows and resends what is
   past `next`; a chunk lost in either direction is resent when the window cycles back to it.
4. When `next` equals the size, the guest checks the SHA-256 of what it received against SAVE_BEGIN's. A guest whose check fails
   must not start: it sends LEAVE and reports the error (this means a bug, not packet loss).

The relay keeps only the transfer's size, hash and the highest `next` it has forwarded; it never stores the save. Chunks go to the
guest as they arrive; a chunk outside the save, or from the guest, is dropped.

### READY and START

* Each client repeats READY with the SHA-256 of the save it will start from: the host, of the save it sent (zero if it sends none);
  the guest, of the save it received and verified (zero until then). The relay keeps the latest READY of each player.
* The relay sends START to both when: both players are in the room, both are READY with the **same** hash, and if that hash is
  not zero, it is the room's save transfer and the guest acknowledged all of it. A guest's READY with a save hash therefore means
  the guest has verified that save.
* A host that wants a new game sends READY with zero directly; the guest, still at zero, starts fresh too. If the host sends a save
  the guest's early READY (zero) no longer matches, and START waits until the guest's READY carries the save's hash.
* START carries the agreed hash. A client that receives START begins frame 0 (from the save if the hash is not zero) and starts
  sending INPUT. INPUT before START is ignored (answered with STATE). If START is lost, the client's next READY gets START again;
  meanwhile the other player's INPUTs are kept by the relay and reach it by redundancy.

## Redundancy and acknowledgements

UDP loses packets; instead of resending on a timer, every packet repeats what the other side has not acknowledged yet, so the next
packet covers a lost one.

Client to relay:

* The client keeps its own blobs from the relay's last `ack` (the INPUTS `ack`) up to the newest frame it has sampled.
* Every INPUT carries the **oldest** unacknowledged blobs, up to 16, from `first = ` the relay's `ack`. When the relay's `ack` moves
  past a frame, the client forgets that blob.
* The relay stores blobs at frames it does not hold yet, ignores duplicates, and its `ack` is the first frame it is missing (it may
  hold later frames after a gap; the gap is filled by the client's next packet, which starts at the `ack`).

Relay to client:

* For each room the relay holds both players' blobs per frame; a frame is *complete* when it holds both. The complete frames are
  those below `min(ack of slot 0's blobs, ack of slot 1's blobs)`.
* Each INPUTS to a client carries the oldest complete frames that client has not acknowledged (from its INPUT `ack`), up to 16.
* Whenever the relay receives an INPUT from either player of a started room, it sends an INPUTS to both (only to the present one
  while the other is away). So each client gets at least one INPUTS per INPUT it sends, and new frames reach the other player as soon as they are complete.
* Once both players acknowledge a frame, the relay deletes it. It refuses blobs 1024 frames or more past the slower player's
  acknowledgement (a client that far ahead is broken; lockstep cannot get there).
* A client `ack` beyond the complete frames is lowered to the first incomplete frame; an `ack` never moves back.

The window of 16 frames covers about a quarter second of consecutive loss at 60 fps. After that the client still sends the oldest
16 unacknowledged frames; newer frames go out as the old ones are acknowledged, and the game stalls meanwhile.

## Desync hash

Optional, for the determinism work. An INPUT may carry a 64-bit hash of the client's game state after simulating `hash_frame`
(normally the last frame it simulated). How the hash is computed is up to the client; both players must compute it the same way.

The relay keeps the last 256 frames of hashes of each player. When it has both players' hashes for the same frame and they differ,
it sends DESYNC (frame, both hashes) to both players. Only the first desync of a room is reported; the relay repeats that DESYNC
once a second while the room lives, in case it was lost. Hashes are best effort: a lost INPUT may mean a frame is never compared,
but once two games drift apart every later frame differs, so a desync is caught a few frames later.

## What the runtime client will need to do

Not written yet. A C client in the runtime would:

1. Compute the build ID (a SHA-256 over the runtime build and the game disc identity). Open a UDP socket to the relay, send JOIN
   with the build ID and room name every ~100 ms until STATE arrives, keep its token, then PING once a second until STATE says
   `players = 2`. Its `slot` says which player it is: slot 0 plays player 1, slot 1 player 2 (the co-op hooks drive player 2 from
   the slot 1 input instead of controller 2).
2. Agree on the starting state: the host sends its save (or none), both send READY, and both begin frame 0 at START (see
   [Starting a game](#starting-a-game)). The settings that affect play must also match; the build ID covers the build and the
   disc, not the settings.
3. Each frame N: sample the local pad (as `PadState`), pack it into the 32-byte blob, store it for frame N + 3, and send INPUT with
   `ack`, the unacknowledged window and the hash of the last simulated frame.
4. Read every INPUTS: forget own blobs below its `ack`, store new frames, and advance its own `ack` over contiguous frames.
5. Simulate frame N only with both blobs for N (neutral blobs for frames 0..2), feeding slot 0's blob to player 1 and slot 1's to
   player 2 on both machines, so both run the same inputs. If they have not arrived, stall the frame (keep the window responsive,
   keep sending INPUT).
6. Never let anything local that the other machine does not have change the simulation: wall-clock time, frame time, random seeds,
   the local controller read directly, the window size. This is the determinism work.
7. Show DESYNC, CLOSED, REJECT and PEER_WAITING to the player; send LEAVE on quitting. After a network outage, keep sending with
   the same token (from whatever address the socket now has): the relay picks the session up again within the grace period.

`server/fakeclient` is a Go version of steps 1 to 5 (with a synthetic save) and can serve as a reference.
