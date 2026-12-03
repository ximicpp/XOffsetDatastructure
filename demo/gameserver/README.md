# Game server demo

A multi-process SLG / MMO back end built on XBuffer. It shows how the patterns in
[docs/GAME_SERVER_ARCHITECTURE.md](../../docs/GAME_SERVER_ARCHITECTURE.md) look with real TCP links, several
logic nodes, Redis as the store, and a load generator that measures them:

```
 gs_bot (N clients)          gs_gateway                       gs_logic node 0..M-1                    Redis
 ------------------          ----------                       --------------------                    -----
 TCP, length-prefixed  --->  handshake, login, ticket  --->   shard threads, one event loop each:     gs:player:<id>
 frames                      heartbeat, rate limit            a link from every gateway, owned        gs:city:<id>
 replica per player    <---  route: home node, then    <---   players, cities and alliances           gs:alliance:<id>
                             redirect / l_moved;              IO thread: accept, node <-> node links  gs:owner:<kind>:<id>
                             one link per node shard          write-behind thread (save scripts)      gs:node:<i>
                                                              loader threads (claim scripts)   --->
```

Everything that crosses a process boundary is XBuffer bytes inside a small frame: a client command is the
command's wire, a downlink is a delta, a save is the arena image, a migration is the player's and city's
images. Nothing is encoded or decoded per field anywhere. On a logic node a command is read where it
landed in the receive buffer, changed in place, and its delta is written straight into the send buffer:
no thread hand-off on the way, no copy of the delta, and no allocation once the buffers have grown.

The schema is the one of [`examples/game_server/game_schema.hpp`](../../examples/game_server/game_schema.hpp):
one root type per entity (`Player`, `City`, `Alliance`), the client `Command`, and the `ConfigTable`.

## The four guarantees

Each guarantee has fault scenarios ([Fault scenarios](#fault-scenarios)) that check it.

1. **Saves are not lost silently.** While Redis is reachable every change reaches it within
   `--flush-ms` (1 s). While it is not, the node keeps the newest save of every dirty entity in memory,
   reports the backlog in its metrics, refuses new logins once the oldest change waited 5 x `--flush-ms`,
   and writes everything when Redis is back. A shutdown returns 0 only when everything is written;
   otherwise the saves go to a local spill file and the status is not 0. A node that crashes loses at
   most the last `--flush-ms` of changes. (`redis-restart`, `redis-down`, `redis-down-shutdown`,
   `node-kill`)
2. **One writer per entity.** Each entity has one owner record in Redis, checked by the same Lua script
   that writes its saves; a player and its city are written by one script. A node that lost the owner
   record writes nothing and gives the entity up at once. A migration ends with one holder whichever
   side dies: the source keeps the player until the target confirms, and Redis settles a migration with
   no answer. (`fencing`, `migrate-kill`)
3. **Clients never hang.** Every command ends with an effect (the ack on its delta), a refusal with a
   reason code, or a resynchronized session (key deltas). After a node restart, a dropped link or a
   gateway restart the client is consistent again within a bounded time. A drain, a rebalance and a
   rolling upgrade move players without closing a connection. (`node-kill`, `gateway-kill`, `overload`,
   `slow-client`, `drain`, `rolling-upgrade`, and every scenario's "no command without an answer")
4. **A command runs at most once.** Commands carry a sequence number per session, the node runs only
   seqs above `last_seq`, and `last_seq` moves with a migration. After a node crash the state goes back,
   and the client gets key deltas with `rolled_back` and drops its in-flight commands instead of sending
   them again. Commands during a migration get `retry_later` on the source and run only after the target
   took the player over. (`baseline` replays a seq, `node-kill`, `migrate-under-load`)

The scenarios also check two properties a client release depends on:

- **Two releases play together.** Clients of the previous release (`game_v1::Player`) and of the
  current one share the gateways, the nodes and the saves, before, during and after a rolling upgrade
  of the servers. A previous-release client never sees `vip_level` and its replica stays equal to the
  save in every field it has; a current-release client sees `vip_level` once a current-release node
  set it. (`rolling-upgrade`; in every scenario 30% of the bots are previous-release clients)
- **The Windows client is the same client.** `gs_client` built by MSVC without exceptions logs in,
  plays, resumes its session and ends with replicas equal to the saves. (`windows-client`)

Not covered: moving a dead node's players to another node when it does not come back (a process
supervisor restarts it), Redis's own availability (replication, failover), transport encryption. A node
that dies loses its players' changes since their last save, migrated or not.

## 1. What production game servers do, and where this demo stands

The common shape of SLG and MMO back ends (cloudwu's Skynet, Pitaya, Nakama, Orleans and Akka based
services, and the in-house stacks they inspired):

| Concern | Common practice | This demo | XBuffer's part |
| --- | --- | --- | --- |
| Client connections | Gateway processes hold long-lived TCP (or WebSocket / KCP) connections, length-prefixed frames, never run game logic | `gs_gateway`, one event loop, frames of at most 4 KiB from clients | The gateway forwards the client's command bytes unchanged |
| Version checks | A protocol version at login; mismatched clients are told to update | The first frame carries the protocol version and the schema hello (`accept_schema_hello`) | Add-only families pass, other generations are refused |
| Login and reconnect | A ticket from the login service; a session token; a dropped connection may resume within a grace period, then the client gets a full state | An HMAC-SHA-256 ticket the gateway checks without state; `g_login_ok` only once the node has the player; reconnect within 15 s resumes and brings key deltas | A key delta is the full state; the client keeps one receive path |
| Exactly what happened | Sequence numbers per command, idempotent retries, an answer for every request | `u32 seq` on every command, deduplicated by the node; every command ends in an ack on its delta or a result code | — |
| Liveness, abuse | Heartbeats, per-session rate limits, frame size caps | Ping every 2 s, closed after 10 s of silence; token bucket per session; length checked before buffering | `XReceiver<XLink::from_client>` (bounds tier, default `XBUFFER_CHECK_UPLINK=1`) checks the structure, game rules the values |
| Game logic | Entities sharded by id over nodes; inside a node, actors or single-threaded services own entities (no locks) | `gs_logic`: N shard threads, each with its own event loop and its own link from every gateway; one `XBuffer` per entity, owned by one shard; messages between shards are jobs posted to their loops | Commands read in place (`view`), changed in place (proxies, `edit()`), every change touched (`touch`, `touch_set`); no object model to keep in sync with a wire format |
| Ownership | One owner per entity, decided by a store or a coordinator (Redis, etcd, ZooKeeper); a node that lost an entity must not write it | An owner record per entity in Redis (`gs:owner:<kind>:<id>`), checked by the same Lua script that writes the save; a login goes to the home node, which claims the player or answers `redirect` | — |
| State to clients | Snapshot on login, then deltas or events; full resync on gaps | Key delta at login and resume; after a command, small deltas for the entities it changed, written straight into the link's send buffer | `try_save_delta_into` a span with `touched_only`: the touched bytes that changed (about 23 B per command here); a digest in Debug and sanitizer builds catches a change nobody touched |
| Persistence | Redis as the hot store, MySQL / MongoDB as cold storage; one blob per player (often a protobuf blob); dirty flags, periodic write-back, a write on logout | Write-behind thread, pipelined save scripts, dirty entities saved every second and on logout; a backlog that keeps the newest save per entity while Redis is away; a spill file at shutdown | The blob is the arena image (`save_verified_into`), loaded with `reload` at the trusted tier |
| Cross-server moves | Serialize the player, send it to the target, switch the owner, resync the client; drain a server before a restart | Two-step handoff: `n_migrate` (both images, the source's owner token) -> owner record moved (`transfer`) -> `n_migrate_ack` to the source and `l_moved` to the gateway -> key deltas; the source keeps the player until the ack, and Redis decides when none comes. `POST /drain`, `POST /rebalance` | The images are sent as they are |
| Cross-entity requests | Messages between actors by id (alliance, mail, trade) | Joining an alliance: player's shard -> alliance's shard (on any node) -> back, by id | — |
| Scenes and AOI | Grid or cross-linked-list AOI on scene servers, viewport updates | Not repeated here: see shared deltas ([SHARED_DELTA.md](../../docs/SHARED_DELTA.md)) and [`demo/mapstate`](../mapstate/README.md) | Shared deltas per viewport |
| Hot update | Scripts or config tables reloaded without a restart; rolling upgrades of the servers | Config table as an XBuffer image each shard loads; `POST /reload-config` gives every shard the new bytes in turn. A rolling upgrade from `gs_logic_v1` (the previous release's `Player`) to `gs_logic`: drain, stop, start, rebalance, node by node | Add-only schema evolution lets clients and servers update in any order: both releases share links, saves and migrations |
| Client platforms | Engines build Windows, iOS and Android clients, often without exceptions (MSVC `/EHs-c-`, `-fno-exceptions`); the protocol code is shared by the client and the bots | The client core (`client_core.hpp`): protocol, replicas and sequence rules with no socket and no exception; `gs_bot` and `gs_client` (POSIX or Winsock) are built on it; `gs_client` builds with MSVC `/EHs-c-` and plays against the Linux servers | Every entry the client uses reports failures as values (`try_*`, `XStatus` / `XResult`); `edit()` fails softly |
| Monitoring, load tests | Metrics per process, bots that replay player behavior | Prometheus `/metrics` per process; `gs_bot` with latency percentiles, byte counts, CPU per process; a same-machine A/B script | — |

## 2. Processes and threads

**`gs_gateway`** (one event loop thread)

- Accepts clients. Per connection: `c_hello` (protocol version, schema hello) -> `g_ack`; `c_login`
  (player id, resume token, login ticket) -> `l_login` to the node -> `l_login_ok` -> `g_login_ok`
  (token, node, `last_seq`, flags); then `c_command`, `c_resync`, `c_ping`, `c_logout`. A frame out of
  order closes the connection.
- Tickets: `--auth-secret-file` holds the secret the login service signs with; the gateway checks the
  HMAC in constant time and the expiry, and keeps nothing per ticket. Session tokens come from
  `getrandom`.
- Sessions by player: one connection per player (a newer login closes the older one), a token for
  resuming, a grace period after a drop, then `l_logout` to the node. Logins go to the nodes at
  `--login-rate` (2,000 per second by default, 100 ms of burst). A login the node does not answer within
  5 s is sent again; a client whose login no node took within 5 s gets `g_login_fail(unavailable)`.
- Links to the logic nodes: one per shard of each node. The link to shard 0 connects first and learns the
  node's shard count and incarnation from `l_ack`; then the links to the other shards connect. A
  player's frames travel on the link to its shard (`(id / nodes) % shards`), so the node reads them on
  the thread that holds the player. The node counts as linked while the links to all its shards are
  verified with the same incarnation; when one of them drops, the gateway closes the others and treats
  the node as down.
- Routing: a login goes to the player's home node (`id % nodes`); a node that does not hold the player
  (or is draining) answers `l_login_fail(redirect, node)` with the node that does (at most 3 redirects).
  `l_moved` (from both ends of a migration, once the target holds the player) moves the session's route
  from the old node to the new one, and a login in flight to the old node goes to the new one instead;
  `l_unknown` (the node does not hold the player) logs the session in again. A session that moves back
  while a notice of its first move is still in flight (the move back came within the lag of one node
  link) can be routed to the former owner again until that link's next notice, and takes one resync.
  Downlinks from a node that is no longer the session's (deltas the former owner sent before the move,
  still in flight on its link) are dropped (`gs_gateway_former_owner_downlinks_total`): the new owner's
  key deltas replace them, and their `last_seq` ends the commands acknowledged on the dropped deltas
  (sequence rule 3). Results still go through. The gateway does not connect to Redis.
- Answers a command itself when it cannot forward it: `rate_limited` over the session's rate (resync
  requests count against it too), `retry_later` without verified links to the node or while the
  session logs in again, `busy` while the link to the player's shard has 4 MiB unsent.
- Never parses a command; the bytes go to the node as the client sent them.
- Failures and limits: see [Failures and limits](#failures-and-limits).

**`gs_logic`** (N shard threads, each with its own event loop; an IO thread; a write-behind thread; two
loader threads)

- The IO thread accepts every link and checks its hello. A gateway's link (`l_hello` with the gateway id,
  the shard index and a server-role schema hello) is handed to the shard it names, with the socket and
  any bytes already read, and that shard's loop reads and writes it from then on. Links to and from the
  other nodes (`n_hello`) stay on the IO thread. A link that has not passed the handshake gets no other
  frame through.
- A shard owns players (with their cities) and alliances, `(id / nodes) % shards`: one `XBuffer`
  each, plus a delta baseline per client stream and `last_seq`. A command runs on the shard's thread from
  the receive buffer to the send buffer ([The command path](#the-command-path)).
- Messages between shards and nodes (alliance joins, migrations) and the answers of the storage threads
  are jobs posted to a shard's loop. A job carries ids and bytes, never a reference into another
  thread's buffers.
- Storage and ownership: see [Storage and ownership](#storage-and-ownership). A shard thread never waits
  for Redis: a login hands a claim to the loader threads and is answered when the claim comes back;
  saves go to the write-behind thread.
- Saves: every second for dirty entities, on logout and unload (a save that also releases the owner
  record), and for every entity at shutdown (`SIGTERM`). The shard saves a round in slices of up to
  2 ms between the wakeups of its loop, so a round over 10,000 dirty players never holds the shard for
  tens of milliseconds.
- Migration, a two-step handoff (`include/gs/migrate.hpp`), only while the link to the target is
  verified. The source shard marks the player migrating and sends `n_migrate` with both images,
  `last_seq` and its owner token; the player stays on the source, and its commands get `retry_later`
  (nodes never forward commands). The target reloads the images at the trusted tier and moves the owner
  record from the source's token to its own (`transfer`). Then it takes the player over, answers
  `n_migrate_ack(ok)`, tells the gateway (`l_moved`) and sends key deltas; if it cannot (no memory,
  images refused, draining, or the owner record is not the source's) it answers `n_migrate_ack(fail)`
  and the source serves the player again. The source drops the player only at the ok, and sends
  `l_moved` too. With no answer within 2 s, or when the link to the target drops, the source moves the
  owner record from its token to a new one of its own (the same `transfer` script) and Redis decides:
  still the source's (the target never moved it, and now cannot) -> served here again; the target's ->
  the migration happened. A login, logout or resync that arrives meanwhile is answered when the
  migration ends. Operator actions: [Operations](#operations).
- Drain and rebalance: `POST /drain` migrates every player of the node to the other nodes (each to its
  home node when that is another live node), at most 64 in progress per shard, and redirects new logins
  there; a detached player is saved and unloaded instead. `POST /rebalance` migrates each player whose
  home node is another live node back there. Alliances do not migrate: a stopping node saves and
  releases them, the restarted one claims them again, and joins meanwhile get `retry_later`.
- Configuration: the `ConfigTable` image from `--config-file` (written by `gs_logic --write-config
  PATH`, the stand-in for an offline tool), or a built-in one. `POST /reload-config` reads the file again,
  checks it with the receiver, and has each shard take it in turn between its jobs.
- `gs_logic_v1` is built from the same source with the previous release's `game_v1::Player` (no
  `vip_level`, which `gs_logic`'s `collect` raises by one): the old server of the `rolling-upgrade`
  scenario.
- Joining an alliance is idempotent (a member joining its alliance again is accepted) and is answered
  when the alliance's shard answered; with no answer within `--join-timeout-ms` (2 s), or while the
  alliance is not loaded on its node, the command gets `retry_later`.

**`gs_bot`** (one event loop thread)

- N clients, each with a replica of its player and city (`XReceiver<from_server>::apply_delta`). Each
  picks a command its replica says the rules accept (collect, upgrade the farm when it has the gold,
  rename, join a random alliance once) and keeps one command in flight at the target rate
  (`--window N`: up to N, sent at the rate without waiting for answers; the extra ones are always
  `collect`, valid in any state). Latency is from the first send of a command to its answer (the ack on
  its delta, or `accepted`). After `busy`, `retry_later` or `rate_limited` it sends the command again
  with a new seq. The protocol is the client core's (below); the bot keeps the sockets and the
  measurements. `--v1-share F`: that share of the bots are clients of the previous release
  (`game_v1::Player`); the fault scenarios use 0.3.
- For the fault scenarios: `--schedule RATE:SECONDS,...` (load segments, latency per segment),
  `--switch N --gateway2 H:P` (N bots log in through a second gateway and leave their first connection
  open), `--slow N` (clients that ask for key deltas and never read), `--expect-login-fail REASON` (every
  login must be refused so).
- During the run: session resumes (drop the connection, reconnect with the token), migrations of players
  to another node (`POST /migrate` on the gateway's admin port), and before the run a set of
  hostile-client checks: frames out of order or too long, a bad schema hello, another protocol version,
  a forged ticket, an expired ticket, another player's ticket, malformed and refused commands, a replayed
  seq, a resync request, and a burst over the rate limit in which every command must be answered.
- At the end every bot logs out, and the bot reads a sample of saves from Redis and compares them with
  the replicas (`--verify N`, 200 players by default). Every sampled save must be read and match: a
  Redis the check cannot reach fails the run. `--verify 0` skips the check and does not contact Redis
  (`tools/test_bot_save_check.sh`). The report also counts the connections the servers closed while the bots played, the
  saves with `vip_level` set, and the farm upgrade price per level each segment saw (gold before and
  after an upgrade that was alone in flight).

**The client core and `gs_client`**

- `include/gs/client_core.hpp` is the protocol side of a game client, with no socket and no exception:
  the handshake, the login with a ticket and the resume with the token, the replicas of the player and
  the city (key deltas at login, small deltas after; a delta that does not apply asks for key deltas),
  and the commands in flight under the sequence rules below, each with one outcome (applied, accepted,
  duplicate, ran with its answer unseen (settled by `last_seq` at a resume or a key delta), rolled back,
  refused, timed out). Its owner feeds it the bytes the
  gateway sent and writes out the bytes it queued. It uses only the library's entries that report
  failures as values (`try_create`, `try_save_verified_into`, `XReceiver::apply_delta`, the handshake
  functions) and `edit()`, so it builds with `-fno-exceptions` and with MSVC `/EHs-c-`, the way game
  engines build. `ClientCore<game::Player>` is the current release; `ClientCore<game_v1::Player>` is
  the previous one, which keeps the bytes of `vip_level` spare and applies the current release's deltas
  all the same.
- `gs_client` is one console client over a blocking socket, POSIX or Winsock: the login, `--commands`
  commands (100) chosen from its replica, the connection dropped once with a command in flight
  (`--resume-at`, 50) and the session resumed with its token, the logout; `--replica-out DIR` writes
  its replicas, which `gs_bot --check-replica DIR` compares with the player's saves in Redis field by
  field. `--release 1` plays the previous release. `gs_client_noexc` is the same program without
  exceptions. On Windows the CMake project builds only `gs_client_noexc` and the client core's unit
  tests (`gs_client_tests_noexc`).

### The command path

What a logic node does with one `c_command`, all on the thread of the player's shard:

1. The gateway forwards the client's bytes as `l_command` on the link to the player's shard. Server frames
   have an 8-byte header and the command wire starts 16 bytes into the body, so the wire is 8-byte
   aligned in the link's receive buffer.
2. The shard's loop reads its links (at most 256 KiB per link per wakeup, so one busy gateway cannot
   starve the others) and handles each frame where it lies: the sequence rules, then
   `XReceiver<XLink::from_client>::view` on the wire in place (a wire that is not aligned is copied
   first; the frame layout makes that not happen), then the game rules.
3. The rules change the player and the city in place and touch what they change: `touch_set(field,
   value)` for a field, `touch(container)` after an insert. A delta then compares only the touched blocks
   (`XDeltaOptions::touched_only`) instead of the whole player.
4. Deltas go only to the streams the command changed (a rename changes the player, an upgrade the player
   and the city). Each is written straight into the link's send buffer: the shard opens a frame there and
   `try_save_delta_into` writes into that span; a delta that does not fit stays pending in its baseline
   and is written into a frame of the size it needs. The last delta carries the command's ack.
5. The loop writes each link once per wakeup, with every frame its jobs queued.

Two switches choose what a client's baseline keeps:

- `--baseline copy|touches`. `copy` (the default) keeps a copy of what each client holds and sends the
  touched bytes that differ from it. `touches` keeps no copy and sends the touched bytes as they are
  (`XDeltaRecord::touches`): a few bytes more per delta (a touched byte that did not change still
  travels), and no copy of each player and city in memory ([Results](#5-results) has the numbers).
- `--delta-digest on|off` (default on in Debug and sanitizer builds, off in Release). Each delta carries
  the digest of the state it produces (8 bytes). A rule that changes a field and forgets to touch it
  leaves the client with a state whose digest does not match: the client counts a
  `digest_mismatch`, asks for key deltas, and the bots fail the run. The fault scenarios run under the
  sanitizers with it on.

A shard that falls behind reads its links more slowly; the bytes it has not read wait in the kernel's
socket buffers and then in the gateway's send buffer for that link, and the gateway answers `busy` at
4 MiB. There is no mailbox between threads on this path to bound.

### Storage and ownership

Redis decides who owns an entity (a player with its city, or an alliance); the code is in
`include/gs/store.hpp` and `src/store.cpp`.

| Key | Holds |
| --- | --- |
| `gs:player:<id>`, `gs:city:<id>`, `gs:alliance:<id>` | The saves: arena images |
| `gs:owner:<kind>:<id>` | The owner token `<node>:<incarnation>:<claim>` (kind `player` or `alliance`) |
| `gs:ver:<kind>:<id>` | The version of the save Redis holds, for the current owner |
| `gs:incarnation` | Taken (`INCR`) by every logic node when it starts |
| `gs:node:<i>` | Node i's current incarnation |

Every access is one Lua script (loaded with `SCRIPT LOAD` after every connect, called with `EVALSHA`
in pipelines), so the owner check and the write are one step:

- `claim` takes the entity when nobody owns it, when this incarnation of the node owns it, or when its
  owner's incarnation is no longer that node's current one (the node restarted), and returns the saves:
  a load and a claim are one round trip. Otherwise it returns the owner, and the login gets `redirect`
  to that node.
- `save` writes the saves (a player and its city together) when the token is the owner and the version
  is newer than the one Redis holds. A save from another token writes nothing, and the node gives the
  entity up (the session is logged in again where the entity is). A save older than the one Redis holds,
  sent before a timeout and run after a newer one, writes nothing either.
- `save_release` does the same and then drops the owner record: logout, unload and shutdown.
- `transfer` moves the owner record from one token to another when it is still the first: the target
  of a migration takes it from the source's token, and a source that got no answer moves it to a new
  token of its own, so one of the two wins and the other's transfer fails.

The write-behind thread keeps a backlog with the newest save of each entity: a newer save replaces one
not written yet, so the backlog holds at most one save per entity whatever the outage. A round that
fails stays in the backlog and the thread retries with a backoff (100 ms to 2 s); connects, sends and
receives time out after 1 s, so a Redis that hangs looks like one that is down. When the oldest change
has waited more than 5 x `--flush-ms` the node is degraded: new logins get
`g_login_fail(storage_unavailable)`, `/healthz` answers 503, and loaded players keep playing. A player
that logs out and back in is claimed again only after Redis confirmed the node's saves of it, so the
claim reads the newest save.

Two loader threads, each with its own connection, run the claims in pipelines of up to 64 and post the
answers back to the shards as jobs.

At `SIGTERM` every entity is saved and released, and the node waits up to `--shutdown-timeout-ms`
(10 s) for Redis to confirm them. What Redis did not confirm goes to `--spill-file` (default
`gs_logic.<node>.spill` in the working directory) and the node exits with 4; at its next start it writes
the spill file before it serves, through the same scripts, so a save is written only while its token
still owns the entity, and removes the file. At start the node waits up to 10 s for Redis.

A node whose incarnation is no longer `gs:node:<i>` (another process started as node i while this one
was stopped or cut off) learns it within a second (the write-behind thread reads `gs:node:<i>` with
every round), stops serving, saves and releases what it still owns (saves of entities the new
incarnation claimed are refused), and exits with 3: `superseded by a newer incarnation`.

## 3. Frames (protocol 2)

Client connections use `u32 length | u8 type | body` (little-endian): every byte counts on a mobile
link. Server links (gateway to node, node to node) use `u32 length | u8 type | u8 pad | u16 0 | body`
with the body padded to a multiple of 8, and their fixed fields add up to a multiple of 8, so the XBuffer
bytes inside start 8-byte aligned in the receive buffer. The full list is in `include/gs/protocol.hpp`.
Limits close a connection before its body is buffered: 4 KiB on client connections, 1 MiB on server
links.

| Flow | Frames |
| --- | --- |
| Connect | `c_hello` (protocol version, schema hello) -> `g_ack`, or `g_error` and close |
| Server links | Gateway -> node, one link per shard: `l_hello` (gateway id, shard index, schema hello) -> the IO thread checks it and hands the link to that shard -> `l_ack` (shard count, incarnation); shard 0's link first, then the others. Node -> node: `n_hello` -> `n_ack` |
| Login | `c_login` (ticket) -> `l_login` to the home node -> (claim and load, or create) -> `l_login_ok` -> `g_login_ok`; then `l_downlink` x2 (key deltas, with `last_seq`) -> `g_downlink` x2. Another node owns the player: `l_login_fail(redirect, node)` -> `l_login` there. A refusal: `g_login_fail` with a reason, and close |
| Command | `c_command` (`seq`) -> `l_command` on the link to the player's shard -> (sequence rules, view in place, rules, change, touch) -> `l_downlink` for each entity it changed, written into that link's send buffer -> `g_downlink`, the last one with the ack flag; or `l_result` -> `g_result` (`seq`, code) |
| Resume | new connection, `c_hello`, `c_login` with the token -> `l_login` (resume) -> `l_login_ok` -> `g_login_ok` -> key deltas |
| Resync | `c_resync` (a delta did not apply) -> `l_resync` -> key deltas |
| Join an alliance | `c_command`; the player's shard asks the alliance's shard (a job on the same node, `n_join` to another node) -> the answer comes back the same way (`n_joined`) -> delta with the ack (or `g_result(accepted)` when nothing changed) |
| Migrate | `POST /migrate` -> `l_migrate` -> source: `n_migrate` (images, `last_seq`, owner token; commands meanwhile `retry_later`) -> target: `transfer` in Redis -> `n_migrate_ack(ok)` to the source, `l_moved` -> key deltas; the source drops the player and sends `l_moved`. `n_migrate_ack(fail)`: the source serves it again. No answer in 2 s: the source asks Redis (`transfer` to a new token of its own) |
| Drain | `POST /drain` on a node -> a migration for each player; logins there `l_login_fail(redirect, node)`. `POST /rebalance` on another node -> migrations home |
| Not here | `l_command` to a node that does not hold the player -> `l_result(retry_later)` + `l_unknown` -> `l_login` (resume, with the highest seq forwarded) where the player is |
| Logout | `c_logout` -> `l_logout` -> save and release (write-behind) |
| Taken over | `c_login` through another gateway -> the node binds the player there -> `l_kick` to the old gateway -> `g_error` and close of the old connection |

### Sequence numbers and results

Every command carries a `u32 seq` outside the command wire, and every command gets exactly one answer:
the ack flag on its last delta when it changed something, or `g_result` with a code: `accepted` (it ran;
nothing changed yet, as for an alliance join), `malformed`, `refused`, `rate_limited`, `busy`,
`retry_later` or `duplicate`. The node keeps `last_seq` (the highest seq it handled) while the player is
loaded and moves it with a migration:

1. A command with `seq <= last_seq` does not run again: `duplicate`.
2. Only commands from the gateway the player is bound to run; others get `retry_later`.
3. `g_login_ok` and every key delta carry `last_seq`. After a reconnect the client drops in-flight
   commands with `seq <= last_seq` (they ran) and sends the others again with the same seq (they never
   arrived). On a live session a key delta does the same for the commands that wait for an answer:
   those with `seq <= last_seq` ran, and their answers were on deltas the client did not apply (a
   former owner's that the gateway dropped after a migration, or ones skipped while resyncing); the
   others keep waiting, and one that was turned away is still sent again. The `rolled_back` flag says
   the node had to load the player again (from storage); it then starts `last_seq` at the highest seq
   the gateway had forwarded, so in-flight commands up to it did not apply and never will, and the
   client reports them so. Seqs never go down. A `g_login_ok` on a live connection means the same: the
   gateway logged the session in again after its node link failed, and commands in flight on the old
   link are settled by its `last_seq`. With several commands in flight, "handled" also covers one that
   was turned away and whose answer was lost with the connection, or still in flight on a former
   owner's link; the key deltas show the state either way.
4. `busy`, `retry_later` and `rate_limited` leave `last_seq` alone; the client sends the command again
   with a new seq. After a `rolled_back` key delta it drops such a command instead: it was chosen from
   a state that is gone. The bots count a `refused` for a command that was in flight across a rollback
   separately, not as an error.
5. Nodes never forward commands to each other. A node that does not hold the player answers
   `retry_later` and sends `l_unknown`; the gateway logs the session in again where the player is.

`l_hello` names the shard the link is for, and `l_ack` carries the node's shard count and its
incarnation (from `gs:incarnation`), new at every start: a gateway sees that a node restarted, and that
the links to all its shards reach the same process (links that answer with different incarnations or
shard counts are all closed and connected again).

### Failures and limits

| Failure or load | What the servers do | What the client sees |
| --- | --- | --- |
| A logic node dies and restarts | The gateway suspends the node's sessions (commands get `retry_later`), reconnects the links to its shards with backoff (100 ms doubling to 2 s, 3 s for the handshake) and, once the links are verified, logs every session in again at `--login-rate`; the node loads the players from storage | `g_login_ok` on its live connection with `rolled_back`, key deltas; in-flight commands up to `last_seq` reported as not applied |
| A link to a node drops, the node lives | The same; the node still holds the players and answers with their `last_seq` | `g_login_ok` on its live connection, no rollback; commands that ran are settled by `last_seq`, the others sent again |
| A gateway dies | The nodes detach its players and save and unload them after `--detach-grace-ms` (30 s) unless a gateway binds them again | Reconnects (to any gateway) and logs in; the node takes the player over |
| A player logs in through another gateway | The node binds the player there and sends `l_kick` to the old gateway | The old connection gets `g_error` and is closed |
| A client does not read | Its output stops at 64 KiB in the kernel (a fixed send buffer) and 256 KiB in the gateway; then the gateway closes the connection and keeps the session | A closed connection; a resume with the token |
| A client sends too fast | Token bucket per session (`--rate`, burst twice that), resyncs included | `rate_limited`; the command is sent again with a new seq |
| A link to a node's shard with 4 MiB unsent / 64 MiB unsent | New commands for that shard get `busy` / the node's links are closed as for a failed node | `busy` / as for a dead node |
| A shard falls behind | It reads each link at most 256 KiB per wakeup; what it has not read waits in the kernel and in the gateway, which answers `busy` at 4 MiB | `busy` |
| Too many connections or players | `--max-connections` (50,000) closes new connections at accept; `--max-players` refuses logins | A closed connection / `g_login_fail(full)` |
| Redis is down, or hangs | Saves wait in the backlog (one per entity), retried with a backoff; after 5 x `--flush-ms` the node is degraded (`/healthz` 503); loaded players are served | Commands work; a new login gets `g_login_fail(storage_unavailable)` |
| Redis restarts | The scripts are loaded again on the new connection and the backlog is written | Nothing (AOF keeps Redis's data) |
| `SIGTERM` while Redis is down | The saves Redis did not confirm within `--shutdown-timeout-ms` go to the spill file, exit status 4; the next start writes them | As for a node restart |
| A node is superseded (a newer incarnation of it started) | Its saves of entities the new incarnation claimed are refused; it stops serving and exits with 3 | As for a node restart |
| A save finds another owner | The node gives the entity up without saving and sends `l_unknown` | `g_login_ok` on its live connection from the node that owns it |
| The target of a migration dies, or does not answer within 2 s | The source moves the owner record to a new token of its own in Redis; the target never moved it, so the source serves the player again (a target that comes back later cannot move it) | `retry_later` for up to about 2 s, then commands run on the source |
| The source of a migration dies | The target moves the owner record (the source's token is still in it), takes the player over and sends `l_moved`; the gateway logs the session in there; the source's other players load again when it restarts | `g_login_ok` on its live connection, no rollback for the migrated players |
| A node is drained, stopped and started (or upgraded) | Its players migrate to the other nodes and back after `/rebalance`; its alliances are saved, released and claimed again | Nothing but key deltas; joins with that node's alliances get `retry_later` while it is down |
| A rule changes bytes it did not touch (a bug) | With `--delta-digest on` (Debug and sanitizer builds) every delta carries the digest of its result | The apply fails with `digest_mismatch`; the client asks for key deltas and is consistent again |
| A library call fails on a shard (out of memory, a buffer at its limit) | Shards use the `try_*` entry points; a failed save keeps the entity dirty, a failed delta sends key deltas next; a job that throws anyway is logged, counted and dropped | The command's result; the node keeps running |

A player buffer may grow to 128 KiB less the 64-byte slot header, a city to 64 KiB less it: at their
limit they still fit the slot class below the next (`XBUFFER_SLOT_MAX_BYTES` is 256 KiB), so they stay
in pinned slots inside 4 MiB chunks and never take a memory mapping of their own. A buffer past the slot
classes gets its own mapping, and Linux allows 65,530 per process by default (`vm.max_map_count`): with
a 256 KiB player limit (one mapping per player) the node aborted at about 28,500 players. With these
limits 40,000 players use about 2,000 mappings.

## 4. Build, run and operate

The demo sources are in the Git repository, not in the release source archive (which ships only this
README); build from a checkout. Linux or macOS, with Redis (`redis-server`, `redis-cli`) installed:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DXBUFFER_CXX_STANDARD=20 -DXBUFFER_BUILD_GAMESERVER_DEMO=ON
cmake --build build --target gs_logic gs_logic_v1 gs_gateway gs_bot gs_client gs_client_noexc
# bots, seconds, commands per second per bot, logic nodes, shards per node
demo/gameserver/tools/run_demo.sh build/bin/Release 1000 30 10 2 4
```

The script writes a new ticket secret (`auth.key`, 32 random bytes) that the gateway
(`--auth-secret-file`) and the bots share, and allows 100 commands per second per session.
It starts a Redis of its own (AOF with an fsync every second) on 127.0.0.1 in a new data directory under
`OUT_DIR`, on the first free port from 6390 (`REDIS_PORT` names one instead; a port already in use is then
an error). It checks that the Redis answering there is the process it started, so it never writes to a
server that was already running. Then it starts the logic nodes, waits until each listens, starts a
gateway, runs the bots, and prints their report, the CPU time each server used during the run, and each
server's last metrics line. The servers listen on 127.0.0.1 (both take `--bind IPv4` when started by hand).
`RECONNECTS` and `MIGRATIONS` (20 each by default) set the events during the run. CTest (`ctest -L demo`)
runs the unit tests (`gameserver_unit`: frames, RESP replies, the metrics format, the hand-over of a link
between event loops, the listen address; `gameserver_client` and `gameserver_client_noexc`: the client
core against an in-memory gateway, with and without exceptions), the script's startup checks
(`gameserver_run_demo_startup`, `tools/test_run_demo.sh`: a Redis it did not start is never written to,
also a real one when `redis-server` is found) and, with `redis-server` and `redis-cli` found at configure
time, a short version of this run (`gameserver_demo`) and the fault scenarios below (`gameserver_faults`).

One client against a gateway (it signs its ticket with the gateway's secret file, as the login service
would; `run_demo.sh` starts the gateway on port 7100 and writes the secret to its `OUT_DIR`):

```sh
build/bin/Release/gs_client --gateway 127.0.0.1:7100 --auth-secret-file OUT_DIR/auth.key --player 900001
```

The client on Windows: `demo/gameserver/tools/windows_client.sh BIN_DIR` builds `gs_client_noexc.exe`
and the client core's unit tests with the real MSVC on Linux (`cl.exe` under wine,
`cmake/toolchains/msvc-wine-x86_64.cmake`, C++20, `/EHs-c-`), checks that every compile command has
`/EHs-c-` and none `/EHsc`, runs the unit tests under wine and then the `windows-client` scenario with
that `.exe` against the Linux servers in `BIN_DIR`. On Windows itself:

```sh
cmake -S . -B build -DXBUFFER_CXX_STANDARD=20 -DXBUFFER_BUILD_GAMESERVER_DEMO=ON
cmake --build build --config Release --target gs_client_noexc
```

### Operations

**Options.** `gs_logic`:

| Option | Default | What it sets |
| --- | --- | --- |
| `--node I`, `--nodes h:p,...` | required | This node's index and every node's address (this one included) |
| `--shards N` | 4 | Shard threads; every gateway opens one link per shard |
| `--bind IPv4` | `127.0.0.1` | The address the node port listens on (`0.0.0.0`: every interface, for nodes and gateways on other machines) |
| `--redis h:p` | `127.0.0.1:6379` | The store |
| `--flush-ms MS` | 1000 | Save rounds; degraded once the oldest change waited 5 x this |
| `--max-players N` | no limit | Players loaded; the next login gets `full` |
| `--detach-grace-ms MS` | 30000 | A player whose gateway link dropped is saved and unloaded after this |
| `--join-timeout-ms MS` | 2000 | An alliance join not answered in time gets `retry_later` |
| `--shutdown-timeout-ms MS`, `--spill-file PATH` | 10000, `gs_logic.<node>.spill` | How long `SIGTERM` waits for Redis, and where the rest goes |
| `--config-file PATH` | built-in table | The `ConfigTable` image (`gs_logic --write-config PATH` writes one) |
| `--new-player-profile minimal\|slg` | `minimal` | `slg`: 40 heroes and 200 kinds of items per new player (about 5 KiB saved instead of 264 bytes), and `collect` also adds an item |
| `--baseline copy\|touches` | `copy` | What a client's delta baseline keeps ([The command path](#the-command-path)) |
| `--delta-digest on\|off` | on in Debug and sanitizer builds | A digest of the result in every delta |
| `--admin-port P` | none | The admin port (below) |

`gs_gateway`: `--port`, `--nodes h:p,...` and `--auth-secret-file` (required), `--id` (1; unique per
gateway), `--bind` (`127.0.0.1`: the client port's address; `0.0.0.0` for clients on other machines), `--rate` (50 commands per second per session, burst twice that), `--login-rate` (2,000),
`--heartbeat-ms` (10,000), `--grace-ms` (15,000: how long a session waits for its client to resume),
`--login-timeout-ms` (5,000), `--max-connections` (50,000), `--admin-port`.

**Admin port.** `gs_logic` and `gs_gateway` take `--admin-port P`: a small HTTP server on 127.0.0.1 only
(never on a public interface).

| Request | On | Does |
| --- | --- | --- |
| `GET /metrics` | both | Prometheus text format (below) |
| `GET /healthz` | both | 200; a logic node answers 503 while it is degraded |
| `POST /migrate?player=ID&to=NODE` | gateway | Moves one player (counts only from the gateway the player is bound to) |
| `POST /migrate?to=NODE&player=ID` or `&count=N` | logic node | Moves one player, or N of its players |
| `POST /drain` | logic node | Every player to the other nodes, new logins redirected: before a stop |
| `POST /rebalance` | logic node | Every player whose home is another live node goes there: after a restart |
| `POST /reload-config` | logic node | Reads `--config-file` again, checks it, and has each shard take it in turn |

A rolling upgrade, node by node: `POST /drain` on the node, `SIGTERM` (exit status 0 when every save is
written), start the new release, `POST /rebalance` on another node. A node that crashed or was
superseded is restarted by its supervisor; its players log in again as soon as its links are back.

**Metrics.** For a logic node: players, commands, deltas, key deltas and delta bytes, the shard time per
command, each shard's jobs waiting (`gs_node_shard_queue_depth`), longest loop wakeup
(`gs_node_shard_max_stall_seconds`), how long it took to take the last configuration table
(`gs_node_shard_config_reload_seconds`), bytes waiting to be written to its gateway links
(`gs_node_shard_pending_out_bytes`) and gateway links (`gs_node_shard_gateways`); the save backlog
(entities and bytes not yet confirmed by Redis, the age of the oldest change, degraded or not), failed
save rounds, saves the owner check refused, stale saves, claims, transfers, reconnects to Redis, the
incarnation, links to gateways and other nodes, migrations started, handed over, taken over, kept,
decided by Redis, refused and in progress, draining or not, the configuration table's version per shard,
results by code, `l_unknown` sent and rolled-back sessions, and the library's slot storage
(`gs_slot_chunks`, `gs_slot_carved_bytes`, `gs_slot_free_slots`, `gs_slot_free_dirty_bytes`: the
process keeps its slot chunks and free slots for reuse). For a gateway: sessions, logins, resumes,
commands in and out, results by code, refused hellos and logins by reason, logins sent again after
`l_unknown`, the state of each node link and the bytes queued for writing. For both: CPU seconds,
resident memory, memory mappings and open files.

```sh
curl -s 127.0.0.1:9100/metrics | grep gs_node_players
```

**TLS.** The servers speak plain TCP. Client links are meant to be terminated by the load balancer or a
TLS proxy in front of the gateways (the gateway sees the proxy's connections; one per client, so
sessions, rate limits and heartbeats work unchanged); server links belong on a private network or
behind mTLS sidecars, which the trusted receive tier between servers assumes.

### Fault scenarios

`tools/run_faults.sh BIN_DIR SCENARIO...` (or `all`, or `required`) starts its own Redis, logic nodes,
gateways and bots for each scenario, injects a fault, and checks the outcome through the bots' exit
status and the servers' `/metrics`. In every scenario the bots must exit with 0, no server may stop on
its own, and every server must exit with 0 after `SIGTERM`. `gs_bot` fails a run when a command times
out or ends without an answer, when the servers refuse a command the replica says is valid, when a delta
fails its digest, when fewer than 95% of the target commands complete (bots x rate x seconds, less the
outage window of the scenario), or when one of 200 players picked at random over all nodes has a player
or city save in Redis that differs from the bot's replica in any field. 30% of the bots are clients of
the previous release (`V1_SHARE`, `gs_bot --v1-share`). `GS_NODE_ARGS` adds options to every logic node
(for example `--baseline touches`).

| Scenario | Fault | Extra checks |
| --- | --- | --- |
| `baseline` | none: 1,000 bots x 10 cmd/s for 20 s, with resumes, migrations and hostile clients | the servers counted each hostile input: refused hellos, forged and expired tickets, `rate_limited`, `duplicate`, `malformed` and `refused` results |
| `node-kill` | `kill -9` of logic node 1 at second 4, restart at second 5 | node 1 holds its players again within 5 s |
| `gateway-kill` | `kill -9` of the gateway at second 4, restart at second 10 | both nodes unload its players within the grace period (3 s) + 2 s |
| `multi-gateway` | two gateways; 50 bots log in through the second while their first connection stays open; the second takes at most 52 connections | the first gateway closes the 50 old connections at `l_kick`; one session per player on the nodes; connections over `--max-connections` refused |
| `slow-client` | 20 clients send 200 resync requests a second and never read, while 200 bots play | the gateway closes all 20; its RSS grows less than 20 MiB; the other bots' p99 while they send stays under twice normal (the median p99 of the 4-second windows without them) |
| `overload` | 1,000 bots ask for 200 cmd/s each for 10 s (`--window 64`, the gateway's default rate of 50), then 10 cmd/s | no process exits; RSS under 512 MiB (gateway) and 1 GiB (nodes); the excess gets `rate_limited` or `busy`; from 5 s after the load drops, p99 is under twice normal (medians of the 3-second windows after and before) |
| `redis-restart` | `kill -9` of Redis at second 4, restart at second 5 (AOF) | failed save rounds are counted; the backlog is empty within 5 s |
| `redis-down` | Redis stopped (`SIGSTOP`) for 10 s | both nodes answer 503 on `/healthz`; new logins get `storage_unavailable`; the backlog holds at most one save per loaded entity; it is empty within 5 s of Redis coming back; loaded players complete 95% of their commands |
| `redis-down-shutdown` | Redis shut down, then `SIGTERM` to logic node 1 (`--shutdown-timeout-ms 3000`); then Redis and node 1 start again | node 1 exits with 4 and leaves its spill file; at its start it writes the file and removes it; the saves equal the replicas (exempt from "exits with 0") |
| `fencing` | `SIGSTOP` of logic node 1; the script takes 10 of its players over in Redis as a new incarnation of node 1 and writes their saves of 2 s before; `SIGCONT` | the old process exits with 3 (superseded), its saves of those players were refused, Redis holds the takeover's saves; node 1 starts again |
| `capacity` | 40,000 players on one logic node (`--max-players 40000`) through 3 gateways | all of them loaded; the next login gets `full`; fewer than 20,000 memory mappings |
| `login-storm` | 40,000 bots log in at once | all in within 30 s; no heartbeat closes; no shard stall over 50 ms up to 3 s after the last login (read before the bots close their 40,000 sockets) |
| `migrate-under-load` | 200 bots x 10 cmd/s (2,000 cmd/s) while 20 players a second migrate for 10 s (200 migrations through the gateway) | all 200 handed over; `l_unknown` sent at most once per migration |
| `migrate-kill` | 200 migrations from node 0 to node 1 in progress (node 1 stopped with `SIGSTOP`, `POST /migrate?count=200` on node 0), then (a) `kill -9` of the target, or (b) `kill -9` of the source and `SIGCONT` of the target; the dead node starts again | (a) node 0 asked Redis about all 200 and kept them; (b) node 1 took all 200 over; after each, every bot's owner record in Redis names one live node, and each node holds as many players as the records name it |
| `migrate-bounce` | 200 bots x 10 cmd/s while 100 players migrate, each sent back to its source as soon as the gateway routes the session to the target (`gs_bot --bounce`): the `l_moved` notices of both moves cross on the two nodes' links | every move and move back completes; every moved session has downlinks again within 2 s; reports the former owners' downlinks the gateway dropped, apply failures, resyncs and the longest downlink gap |
| `migrate-redis-refuses` | under load Redis refuses writes (`CONFIG SET maxmemory 1`) for 5 s while node 0 migrates 50 players to node 1 and node 1 50 to node 0 | no migration loses a player: each ends handed over or served by its source again; the backlog drains within 10 s of Redis accepting writes; 50 more migrations then complete; every owner record names the node that holds the player |
| `migrate-lagging-link` | the gateway reaches node 0 through `tools/delay_link.py`, which delivers node 0's bytes 50 ms late; 200 bots x 10 cmd/s, 100 migrations | the gateway drops former owners' downlinks (more than 0: node 0's last deltas arrive after node 1's `l_moved`); no delta fails to apply and no session resyncs; the commands acknowledged on the dropped deltas end by the new owner's key deltas (no timeout); every moved session has downlinks again within 2 s |
| `drain` | `POST /drain` on node 1 under load (400 bots x 10 cmd/s), then `SIGTERM`, a new start, `POST /rebalance` on node 0 | node 1 holds no players within 10 s and exits with 0; it holds its 200 players again after the rebalance; no bot connection is closed |
| `rolling-upgrade` | both nodes start as `gs_logic_v1`; under load each one is drained, stopped, started as `gs_logic` and given its players back | each step completes; no bot connection is closed; `vip_level` (a release-2 rule) is set in the saves and the current-release bots' replicas show it; every save of a previous-release bot checked equals its replica |
| `windows-client` | none: `gs_client` next to 200 bots, with `GS_CLIENT_EXE` the MSVC `/EHs-c-` build under wine (`tools/windows_client.sh`), otherwise the native `gs_client_noexc` | the login, 100 commands, each answered, the connection dropped with a command in flight and the session resumed; after the logout its replicas equal the player's saves in Redis field by field |
| `config-reload` | under load a new table (farm upgrades 60 gold per level instead of 100) is written to `--config-file` and `POST /reload-config` sent to both nodes | every shard uses the new version; the bots saw 100 per level in every upgrade of the windows before and 60 in every one after; every shard takes the table in under 10 ms (`gs_node_shard_config_reload_seconds`: one job of its loop, what the reload adds to the wait of the frames behind it); reports the p99 of every 3-second window (a histogram bucket that moves by 2x between windows on a loaded machine, so it is not a check) |
| `perf` (by name only) | none: 2,000 bots x 10 cmd/s (a fixed 20,000 commands a second) for 20 s | reports the logic nodes' CPU per command (`process_cpu_seconds_total` over commands, from 3 s into the run to 3 s before its end), p50, p99 and RSS in `perf.tsv`; `tools/perf_ab.sh A_BIN B_BIN` runs it for two sets of binaries in turns (A B A B A B) and prints the medians and B / A |
| `soak` (by name only, 30 minutes: `GS_SOAK_SECONDS`) | 1,000 bots x 5 cmd/s with session resumes all along; before minute 5, 100 players migrated from each node to the other and back (so each node holds its slot chunks for migrated-in players); from minute 6 to minute 27 a fault every 90 to 150 s, the four kinds in a random order (`GS_SOAK_SEED`) and then again: a logic node killed, a logic node stopped (`SIGTERM`), each started again, Redis killed and started again, 100 players migrated and rebalanced back | every command answered, saves equal to the replicas, each server's RSS grows less than 5% from minute 5 to the end (Redis's is reported) |

The scenarios run with Redis in AOF mode (`appendfsync everysec`), so a Redis restart tests the
nodes, not Redis's own losses. The scenarios in `tools/faults_required.txt` must pass (the exit status
says whether they did); the others report only, until the change that fixes them adds them to the list.
All the scenarios above are required but `perf` and `soak`, which run only when named: `perf` is a
measurement for comparisons, `soak` takes 30 minutes.

## 5. Results

One 4-core cloud container runs everything: Redis, two logic nodes with 4 shards each, the gateway and the
bots, over loopback. The bots and the gateway compete with the logic nodes for the same 4 cores, so these
are numbers for this setup, not for a server fleet. GCC 13, Release, C++20 build, `--baseline copy`,
2026-11-29.

| | 1,000 bots x 10 cmd/s, 30 s | 2,000 bots x 50 cmd/s, 20 s |
| --- | --- | --- |
| Commands completed | 300,014 (9,998/s) | 1,935,500 (96,657/s; the target was 100,000/s) |
| Latency command -> delta, p50 / p99 / p99.9 / max | 1.0 / 3.1 / 9.2 / 67 ms | 14.3 / 36.9 / 41.0 / 112 ms |
| Small deltas, average size | 22.9 B | 23.5 B |
| Key deltas (login, resume, migration), average size | 75.5 B | 75.4 B |
| Client link bytes per command, up / down (frames, pings included) | 97.7 / 36.4 B | 97.1 / 35.2 B |
| Shard time per command (view, rules, change, delta) | 2.2-2.3 us | 1.3 us |
| CPU per command, logic nodes / gateway | 12.4 / 17.5 us | 3.1 / 9.4 us |
| Session resumes, resume -> key deltas p50 | 20, 6.7 ms | 20, 33 ms |
| Migrations, request -> new owner's key deltas p50 / max | 20 of 20, 1.5 / 2.3 ms | 20 of 20, 11 / 26 ms |
| Saves written to Redis (write-behind; a player and its city are one save) | 30,864 (12.1 MB) | 42,626 (16.8 MB) |
| Timeouts, errors, delta apply failures | 0 | 0 |
| Saves read back and compared with the replicas | 200 of 200 match | 200 of 200 match |
| Hostile-client checks | all passed | all passed |

What the numbers say:

- The game logic itself is a small part of the cost: about 1.3 us of shard time per command at load,
  for the uplink check, the rules, the change in place and writing the delta into the send buffer. The
  rest is system calls and the network, as in any server. At 100,000 commands per second the 4 cores are
  saturated, mostly by the gateway (two client socket operations per command) and the bots, and latency
  grows from queueing.
- A command costs about 23 bytes downstream because only the changed bytes travel; the whole player is
  75 bytes as a key delta.
- Login, resume and migration need no extra code paths on the client: each ends in key deltas, which the
  same `apply_delta` call takes.

### The command path, before and after

The same machine, the previous step of this demo (one IO thread per node that decoded every frame and
posted it to a shard mailbox, and posted the shard's frames back) against the current one:

| | Before | After |
| --- | --- | --- |
| Logic-node CPU per command at a fixed 20,000 cmd/s, 2 nodes x 2 shards (`tools/perf_ab.sh`, A B A B A B, medians) | 13.2 us | 7.1 us (0.54x) |
| Gateway CPU per command, the same runs | 12.9 us | 13.2 us (1.03x) |
| p50 / p99, the same runs | 1.66 / 6.7 ms | 1.66 / 3.8 ms |
| 1,000 bots x 10 cmd/s, 2 nodes x 4 shards (one run each): shard time / node CPU / gateway CPU per command | 5.3 / 18.3 / 13.8 us | 2.2 / 12.4 / 17.5 us |
| 2,000 bots x 50 cmd/s, the same | 3.2 / 6.7 / 8.1 us | 1.3 / 3.1 / 9.4 us |
| RSS per player, 40,000 players on one node (`capacity`), `minimal` profile, `--baseline copy` / `touches` | 10.2 KiB | 11.1 / 10.4 KiB |
| The same, `slg` profile (about 5 KiB per player) | 20.8 KiB | 22.9 / 16.7 KiB |

- A logic node spends about half the CPU per command: no frame changes threads, and a delta compares only
  the touched blocks and is written where it is sent from.
- The gateway pays for the links: with 4 shards per node it holds 8 node links instead of 2 and makes
  more, smaller sends and receives on them (1.27x per command at 10,000 cmd/s, 1.15x at 100,000; no
  change with 2 shards). The nodes save more than it spends.
- `touched_only` keeps a touch log of 256 bytes per player and city buffer, which the `copy` baseline
  pays on top of its copy (+0.9 KiB per player here). `--baseline touches` drops the copy: for an
  SLG-sized player it saves a quarter of the node's memory, for the cost of a few bytes per delta (touched
  bytes that did not change still travel).

### Soak and sanitizers

The `soak` scenario, 30 minutes run once by hand (1,000 bots x 5 cmd/s, 2 nodes x 2 shards, seed 7):
11 faults (3 node kills, 3 node restarts by `SIGTERM`, 2 Redis kills, 3 rounds of 100 migrations), 900
session resumes; 8,988,452 of 9,000,000 commands completed, none without an answer, no timeout, and 200
of 200 saves equal the replicas. RSS from minute 5 to the end: node 0 -7.6% (killed in minute 27 and
started again, it took no migrated players in after that), node 1 +1.3%, the gateway +2.0%, Redis
+1.0%. Before minute 5 the scenario moves 100 players from each node to the other and back: the library
keeps a process's slot chunks and free slots for reuse (the `gs_slot_*` metrics), so a node's first
intake of migrated players is a step up to its working set (six 4 MiB chunks here), not growth. Without
that warm-up, the same faults measured node 1 at +11.0%, almost all of it at its first intake.

Checked with AddressSanitizer + UndefinedBehaviorSanitizer and with ThreadSanitizer builds of all the
programs (GCC 13), every fault scenario, with `--delta-digest on` (their default): no sanitizer report,
and none of the 3.9 million digested deltas failed its digest. The instrumented builds run several times
slower, so a few load checks are for Release builds only: under ASan, `slow-client`'s gateway RSS
(ASan's quarantine keeps freed memory); under TSan, `slow-client`'s p99, `overload`'s rate limiting (the
bots cannot send faster than the limit) and `login-storm`'s 50 ms stall.

Builds on macOS too (Apple clang 21 in C++20, P2996 Clang in C++26 with reflection), where the loop
uses poll(); the runs above are Linux only.

### Hostile-client checks (`gs_bot`, before the load)

| Input | Result |
| --- | --- |
| A login frame before the schema hello | Connection closed |
| A frame header claiming 1 GiB | Connection closed before anything is buffered |
| A malformed schema hello | Refused and closed |
| A truncated command wire | Refused by the bounds check, no delta |
| A command naming another player | Refused by the node (the session is the authority), no delta |
| An unknown command kind | Refused by the rules, no delta |
| 200 bytes of garbage as a command | Refused by the bounds check, no delta |
| A valid command afterwards | Applied on the same connection |

## 6. What this demo leaves out

Only what the four guarantees need is in; these are out, on purpose:

| Left out | Why |
| --- | --- |
| Changes to the library, the wire header or `game_schema.hpp` | Every gap this demo closed was in the application layer: sequence numbers, owner records and tickets live in the frames and in Redis |
| TLS | Terminated at the load balancer or a proxy in production, independent of XBuffer; [Operations](#operations) says where it goes |
| Cold storage, Redis availability (Sentinel, Cluster) | Storage operations; the design relies only on Redis's compare-then-write scripts |
| Moving a dead node's players to other nodes on its own | Needs membership management (an etcd-like service); a supervisor restarts the node, and its players get `retry_later` for those seconds |
| Alliance migration | Alliances stay on their home node; joins get `retry_later` while it restarts |
| View and alliance broadcast | A new feature for a next round; it would show shared baselines ([SHARED_DELTA.md](../../docs/SHARED_DELTA.md)) |
| Saves as a delta log | The first follow-up to consider: a save round would write each entity's deltas instead of its image |
| Client link compression, game timers, GM tools, billing | Unrelated to the four guarantees |
| The fault scenarios in the `pr` tier of `tools/local_validate.sh` | They take minutes; the `gameserver` step runs them in the daily and release tiers |

Also outside the demo: the login service (the gateway checks tickets signed with a shared secret; here
the bots and `gs_client` sign their own), scenes and AOI (see shared deltas and
[`demo/mapstate`](../mapstate/README.md)), and a balancer in front of several gateways (`run_demo.sh`
starts one gateway; the `multi-gateway` scenario starts two).
