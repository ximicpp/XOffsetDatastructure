# Game server demo

A multi-process SLG / MMO back end built on XOffset. It shows how the patterns in
[docs/GAME_SERVER_ARCHITECTURE.md](../../docs/GAME_SERVER_ARCHITECTURE.md) look with real TCP links, several
logic nodes, Redis as the store, and a load generator that measures them:

```
 gs_bot (N clients)          gs_gateway                      gs_logic node 0..M-1                Redis
 ------------------          ----------                      --------------------                -----
 TCP, length-prefixed  --->  handshake, login, token   --->  IO thread (epoll)                   gs:player:<id>
 frames                      heartbeat, rate limit           shard threads (actors) ---------->  gs:city:<id>
 replica per player    <---  route by session          <---  write-behind thread (batched SET)   gs:alliance:<id>
                             directory lookup  <---------------------------------------------    gs:route:<id>
                                                             node <-> node links (join, migrate)
```

Everything that crosses a process boundary is XOffset bytes inside a small frame: a client command is the
command's wire, a downlink is a delta, a save is the arena image, a migration is the player's and city's
images. Nothing is encoded or decoded per field anywhere.

The schema is the one of [`examples/game_server/game_schema.hpp`](../../examples/game_server/game_schema.hpp):
one root type per entity (`Player`, `City`, `Alliance`), the client `Command`, and the `ConfigTable`.

## 1. What production game servers do, and where this demo stands

The common shape of SLG and MMO back ends (cloudwu's Skynet, Pitaya, Nakama, Orleans and Akka based
services, and the in-house stacks they inspired):

| Concern | Common practice | This demo | XOffset's part |
| --- | --- | --- | --- |
| Client connections | Gateway processes hold long-lived TCP (or WebSocket / KCP) connections, length-prefixed frames, never run game logic | `gs_gateway`, one event loop, frames of at most 4 KiB from clients | The gateway forwards the client's command bytes unchanged |
| Version checks | A protocol version at login; mismatched clients are told to update | The first frame carries the protocol version and the schema hello (`accept_schema_hello`) | Add-only families pass, other generations are refused |
| Login and reconnect | A ticket from the login service; a session token; a dropped connection may resume within a grace period, then the client gets a full state | An HMAC-SHA-256 ticket the gateway checks without state; `g_login_ok` only once the node has the player; reconnect within 15 s resumes and brings key deltas | A key delta is the full state; the client keeps one receive path |
| Exactly what happened | Sequence numbers per command, idempotent retries, an answer for every request | `u32 seq` on every command, deduplicated by the node; every command ends in an ack on its delta or a result code | — |
| Liveness, abuse | Heartbeats, per-session rate limits, frame size caps | Ping every 2 s, closed after 10 s of silence; token bucket per session; length checked before buffering | `XReceiver<XLink::from_client>` (bounds tier, default `XOFFSET_CHECK_UPLINK=1`) checks the structure, game rules the values |
| Game logic | Entities sharded by id over nodes; inside a node, actors or single-threaded services own entities (no locks) | `gs_logic`: an IO thread, N shard threads with mailboxes; one `TypedXBuffer` per entity, owned by one shard | Changes in place (proxies, `edit()`), no object model to keep in sync with a wire format |
| Entity directory | A routing table (Redis, etcd, ZooKeeper) for entities that moved off their home node | `gs:route:<id>` in Redis, written by the node that receives a migrated player | — |
| State to clients | Snapshot on login, then deltas or events; full resync on gaps | Key delta at login and resume, small deltas after every change | `save_delta_into` / `apply_delta`: changed bytes only (about 21 B per command here) |
| Persistence | Redis as the hot store, MySQL / MongoDB as cold storage; one blob per player (often a protobuf blob); dirty flags, periodic write-back, a write on logout | Write-behind thread, one pipelined batch per round, dirty entities saved every second and on logout; a load first looks at saves not yet written | The blob is the arena image (`save_verified_into`), loaded with `reload` at the trusted tier |
| Cross-server moves | Serialize the player, send it to the target, switch the route, resync the client | `l_migrate` -> `n_migrate` (both images) -> route in Redis -> `l_moved` to the gateway -> key deltas | The images are sent as they are |
| Cross-entity requests | Messages between actors by id (alliance, mail, trade) | Joining an alliance: player's node -> alliance's node -> back, by id | — |
| Scenes and AOI | Grid or cross-linked-list AOI on scene servers, viewport updates | Not repeated here: see shared deltas ([SHARED_DELTA.md](../../docs/SHARED_DELTA.md)) and [`demo/mapstate`](../mapstate/README.md) | Shared deltas per viewport |
| Hot update | Scripts or config tables reloaded without a restart | Config table as an XOffset image each shard loads; reloading means loading new bytes | Add-only schema evolution lets clients and servers update in any order |
| Monitoring, load tests | Metrics per process, bots that replay player behavior | Metrics line every 5 s per process; `gs_bot` with latency percentiles, byte counts, CPU per process | — |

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
- Routing: `gs:route:<id>` in Redis, else the home node (`id % nodes`). `l_moved` from a node updates the
  session's route; `l_unknown` (the node does not hold the player) logs the session in again.
- Answers a command itself when it cannot forward it: `rate_limited` over the session's rate (resync
  requests count against it too), `retry_later` without a verified link to the node or while the
  session logs in again, `busy` while the node link has 4 MiB unsent.
- Never parses a command; the bytes go to the node as the client sent them.
- Failures and limits: see [Failures and limits](#failures-and-limits).

**`gs_logic`** (an IO thread, N shard threads, a write-behind thread)

- Links: one from each gateway (`l_hello` with the gateway id and a server-role schema hello), one to each
  other node (`n_hello`). A link that has not passed the handshake gets no other frame through.
- The IO thread decodes the frame header and posts the job to the shard that owns the entity
  (`(id / nodes) % shards`). Shards post outgoing frames back to the IO thread. A job carries ids and
  bytes, never a reference into a buffer.
- A shard owns players (with their cities) and alliances: one `TypedXBuffer` each, plus a delta baseline
  per client stream and `last_seq`. Commands: the sequence rules (below), `XReceiver<from_client>::view`,
  then the game rules, then the change in place and `save_delta_into` for the client, the last delta
  carrying the ack.
- Saves: every second for dirty entities, on logout, and for every loaded entity at shutdown (`SIGTERM`). The shard
  hands the image to the write-behind thread and goes on; the thread writes all pending saves in one
  pipelined Redis round. Loads check the pending saves first, so a player who logs out and straight back
  in sees the save not yet written.
- Migration (an operator action: `POST /migrate?player=ID&to=NODE` on the gateway's admin port): the
  source shard saves both images, erases the player, remembers where it went (commands that still arrive
  get `retry_later`; nodes never forward commands) and sends `n_migrate` with `last_seq`. The target
  reloads the images at the trusted tier, writes the directory, tells the gateway (`l_moved`), and sends
  key deltas. Logout, resync and migration requests count only from the gateway the player is bound to.
- Joining an alliance is idempotent (a member joining its alliance again is accepted) and is answered
  when the alliance's node answered; with no answer within `--join-timeout-ms` (2 s) the command gets
  `retry_later`.

**`gs_bot`** (one event loop thread)

- N clients, each with a replica of its player and city (`XReceiver<from_server>::apply_delta`). Each
  picks a command its replica says the rules accept (collect, upgrade the farm when it has the gold,
  rename, join a random alliance once) and keeps one command in flight at the target rate
  (`--window N`: up to N, sent at the rate without waiting for answers; the extra ones are always
  `collect`, valid in any state). Latency is from the first send of a command to its answer (the ack on
  its delta, or `accepted`). After `busy`, `retry_later` or `rate_limited` it sends the command again
  with a new seq. The protocol state (`ClientSession`) is apart from the sockets.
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
  the replicas.

## 3. Frames (protocol 2)

Client connections use `u32 length | u8 type | body` (little-endian): every byte counts on a mobile
link. Server links (gateway to node, node to node) use `u32 length | u8 type | u8 pad | u16 0 | body`
with the body padded to a multiple of 8, and their fixed fields add up to a multiple of 8, so the XOffset
bytes inside start 8-byte aligned in the receive buffer. The full list is in `include/gs/protocol.hpp`.
Limits close a connection before its body is buffered: 4 KiB on client connections, 1 MiB on server
links.

| Flow | Frames |
| --- | --- |
| Connect | `c_hello` (protocol version, schema hello) -> `g_ack`, or `g_error` and close |
| Login | `c_login` (ticket) -> `l_login` -> (load or create) -> `l_login_ok` -> `g_login_ok`; then `l_downlink` x2 (key deltas, with `last_seq`) -> `g_downlink` x2. A refusal: `g_login_fail` with a reason, and close |
| Command | `c_command` (`seq`) -> `l_command` -> (sequence rules, view, rules, change) -> `l_downlink` -> `g_downlink`, the last one with the ack flag; or `l_result` -> `g_result` (`seq`, code) |
| Resume | new connection, `c_hello`, `c_login` with the token -> `l_login` (resume) -> `l_login_ok` -> `g_login_ok` -> key deltas |
| Resync | `c_resync` (a delta did not apply) -> `l_resync` -> key deltas |
| Join an alliance | `c_command`; player's node `n_join` -> alliance's node -> `n_joined` -> player's node -> delta with the ack (or `g_result(accepted)` when nothing changed) |
| Migrate | `POST /migrate` -> `l_migrate` -> `n_migrate` (images, `last_seq`) -> Redis route -> `l_moved` -> key deltas |
| Not here | `l_command` to a node that does not hold the player -> `l_result(retry_later)` + `l_unknown` -> `l_login` (resume, with the highest seq forwarded) where the player is |
| Logout | `c_logout` -> `l_logout` -> save (write-behind) |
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
   arrived). The `rolled_back` flag says the node had to load the player again (from storage); it then
   starts `last_seq` at the highest seq the gateway had forwarded, so in-flight commands up to it did
   not apply and never will, and the client reports them so. Seqs never go down. A `g_login_ok` on a
   live connection means the same: the gateway logged the session in again after its node link
   failed, and commands in flight on the old link are settled by its `last_seq`. With several commands
   in flight, "handled" also covers one that was turned away and whose answer was lost with the
   connection; the key deltas show the state either way.
4. `busy`, `retry_later` and `rate_limited` leave `last_seq` alone; the client sends the command again
   with a new seq. After a `rolled_back` key delta it drops such a command instead: it was chosen from
   a state that is gone. The bots count a `refused` for a command that was in flight across a rollback
   separately, not as an error.
5. Nodes never forward commands to each other. A node that does not hold the player answers
   `retry_later` and sends `l_unknown`; the gateway logs the session in again where the player is.

`l_ack` carries the node's shard count and an incarnation number that changes at every start, so a
gateway sees that a node restarted.

### Failures and limits

| Failure or load | What the servers do | What the client sees |
| --- | --- | --- |
| A logic node dies and restarts | The gateway suspends the node's sessions (commands get `retry_later`), reconnects with backoff (100 ms doubling to 2 s, 3 s for the handshake) and, once the link is verified, logs every session in again at `--login-rate`; the node loads the players from storage | `g_login_ok` on its live connection with `rolled_back`, key deltas; in-flight commands up to `last_seq` reported as not applied |
| The link to a node drops, the node lives | The same; the node still holds the players and answers with their `last_seq` | `g_login_ok` on its live connection, no rollback; commands that ran are settled by `last_seq`, the others sent again |
| A gateway dies | The nodes detach its players and save and unload them after `--detach-grace-ms` (30 s) unless a gateway binds them again | Reconnects (to any gateway) and logs in; the node takes the player over |
| A player logs in through another gateway | The node binds the player there and sends `l_kick` to the old gateway | The old connection gets `g_error` and is closed |
| A client does not read | Its output stops at 64 KiB in the kernel (a fixed send buffer) and 256 KiB in the gateway; then the gateway closes the connection and keeps the session | A closed connection; a resume with the token |
| A client sends too fast | Token bucket per session (`--rate`, burst twice that), resyncs included | `rate_limited`; the command is sent again with a new seq |
| A node link with 4 MiB unsent / 64 MiB unsent | New commands to that node get `busy` / the link is closed like a failed one | `busy` / as for a dead node |
| A shard mailbox over `--max-queue` (10,000) | The IO thread answers `busy` without posting the job | `busy` |
| Too many connections or players | `--max-connections` (50,000) closes new connections at accept; `--max-players` refuses logins | A closed connection / `g_login_fail(full)` |
| A library call fails on a shard (out of memory, a buffer at its limit) | Shards use the `try_*` entry points; a failed save keeps the entity dirty, a failed delta sends key deltas next; a job that throws anyway is logged, counted and dropped | The command's result; the node keeps running |

A player buffer may grow to 128 KiB less the 64-byte slot header, a city to 64 KiB less it: at their
limit they still fit the slot class below the next (`XOFFSET_SLOT_MAX_BYTES` is 256 KiB), so they stay
in pinned slots inside 4 MiB chunks and never take a memory mapping of their own. A buffer past the slot
classes gets its own mapping, and Linux allows 65,530 per process by default (`vm.max_map_count`): with
a 256 KiB player limit (one mapping per player) the node aborted at about 28,500 players. With these
limits 40,000 players use about 2,000 mappings.

## 4. Build and run

The demo sources are in the Git repository, not in the release source archive (which ships only this
README); build from a checkout. Linux or macOS, with Redis (`redis-server`, `redis-cli`) installed:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DXOFFSET_CXX_STANDARD=20 -DXOFFSET_BUILD_GAMESERVER_DEMO=ON
cmake --build build --target gs_logic gs_gateway gs_bot
# bots, seconds, commands per second per bot, logic nodes, shards per node
demo/gameserver/tools/run_demo.sh build/bin/Release 1000 30 10 2 4
```

The script writes a new ticket secret (`auth.key`, 32 random bytes) that the gateway
(`--auth-secret-file`) and the bots share, and allows 100 commands per second per session.
It starts Redis (port 6390, no persistence), the logic nodes and a gateway, runs the bots, and
prints their report, the CPU time each server used during the run, and each server's last metrics line.
`RECONNECTS` and `MIGRATIONS` (20 each by default) set the events during the run. CTest (`ctest -L demo`)
runs the unit tests (`gameserver_unit`: frames, RESP replies, the metrics format) and, with
`redis-server` found at configure time, a short version of this run (`gameserver_demo`) and the fault
scenarios below (`gameserver_faults`).

### Admin port and metrics

`gs_logic` and `gs_gateway` take `--admin-port P`: a small HTTP server on 127.0.0.1 only (never on a
public interface), with `GET /metrics` in the Prometheus text format and `GET /healthz`; the gateway's
also takes `POST /migrate?player=ID&to=NODE`, the operator action that moves a player. The metrics
include, for a logic node: players, commands, deltas and delta bytes per shard, each shard's mailbox
depth and longest job, the IO loop's longest iteration, the save backlog (entities and bytes not yet
confirmed by Redis), failed save rounds, links to gateways and other nodes; for a gateway: sessions,
logins, resumes, commands in and out, results by code, refused hellos and logins by reason, logins sent
again after `l_unknown`, the state of each node link and the bytes queued for writing; for a node also
results by code, `l_unknown` sent and rolled-back sessions; for both: CPU seconds, resident memory,
memory mappings and open files.

```sh
curl -s 127.0.0.1:9100/metrics | grep gs_node_players
```

`gs_logic --new-player-profile slg` gives new players 40 heroes and 200 kinds of items (about 5 KiB
saved instead of 264 bytes), and `collect` then also adds one item, so the sizes of saves and key deltas
are closer to a real SLG account. The default `minimal` profile is the one of the results below.

### Fault scenarios

`tools/run_faults.sh BIN_DIR SCENARIO...` (or `all`, or `required`) starts its own Redis, logic nodes,
gateways and bots for each scenario, injects a fault, and checks the outcome through the bots' exit
status and the servers' `/metrics`. In every scenario the bots must exit with 0, no server may stop on
its own, and every server must exit with 0 after `SIGTERM`. `gs_bot` fails a run when a command times
out or ends without an answer, when the servers refuse a command the replica says is valid, when fewer
than 95% of the target commands complete (bots x rate x seconds, less the outage window
of the scenario), or when one of 200 players picked at random over all nodes has a player or city save
in Redis that differs from the bot's replica in any field.

| Scenario | Fault | Extra checks |
| --- | --- | --- |
| `baseline` | none: 1,000 bots x 10 cmd/s for 20 s, with resumes, migrations and hostile clients | the servers counted each hostile input: refused hellos, forged and expired tickets, `rate_limited`, `duplicate`, `malformed` and `refused` results |
| `node-kill` | `kill -9` of logic node 1 at second 4, restart at second 5 | node 1 holds its players again within 5 s |
| `gateway-kill` | `kill -9` of the gateway at second 4, restart at second 10 | both nodes unload its players within the grace period (3 s) + 2 s |
| `multi-gateway` | two gateways; 50 bots log in through the second while their first connection stays open; the second takes at most 52 connections | the first gateway closes the 50 old connections at `l_kick`; one session per player on the nodes; connections over `--max-connections` refused |
| `slow-client` | 20 clients send 200 resync requests a second and never read, while 200 bots play | the gateway closes all 20; its RSS grows less than 20 MiB; the other bots' p99 stays under twice the one before |
| `overload` | 1,000 bots ask for 200 cmd/s each for 10 s (`--window 64`, the gateway's default rate of 50), then 10 cmd/s | no process exits; RSS under 512 MiB (gateway) and 1 GiB (nodes); the excess gets `rate_limited` or `busy`; 5 s after the load drops, p99 is under twice the one before |
| `redis-restart` | `kill -9` of Redis at second 4, restart at second 5 | failed save rounds are counted; the backlog is empty within 5 s |
| `capacity` | 40,000 players on one logic node (`--max-players 40000`) through 3 gateways | all of them loaded; the next login gets `full`; fewer than 20,000 memory mappings |
| `login-storm` | 40,000 bots log in at once | all in within 30 s; no heartbeat closes; no shard stall over 50 ms |

The scenarios in `tools/faults_required.txt` must pass (the exit status says whether they did); the
others report only, until the change that fixes them adds them to the list. Required today: `baseline`,
`node-kill`, `gateway-kill`, `multi-gateway`, `slow-client`, `overload` and `capacity`. `redis-restart`
and `login-storm` show what the next change fixes (a Redis restart stops all saves, and loads block the
shard threads).

## 5. Results

One 4-core cloud container runs everything: Redis, two logic nodes with 4 shards each, the gateway and the
bots, over loopback. The bots and the gateway compete with the logic nodes for the same 4 cores, so these
are numbers for this setup, not for a server fleet. GCC 13, Release, C++20 build, 2026-11-27.

| | 1,000 bots x 10 cmd/s, 30 s | 2,000 bots x 50 cmd/s, 20 s |
| --- | --- | --- |
| Commands completed | 300,027 (9,998/s) | 2,000,378 (99,954/s) |
| Latency command -> delta, p50 / p99 / p99.9 / max | 0.64 / 1.9 / 4.6 / 14 ms | 4.6 / 12.3 / 20.5 / 29 ms |
| Small deltas, average size | 21.3 B | 21.8 B |
| Key deltas (login, resume, migration), average size | 75.4 B | 75.4 B |
| Client link bytes per command, up / down (frames, pings included) | 93.6 / 30.8 B | 93.1 / 29.5 B |
| Shard time per command (view, rules, change, delta) | 3.7-3.9 us | 2.2-2.3 us |
| CPU per command, logic nodes / gateway | 14 / 9.8 us | 5.4 / 5.6 us |
| Session resumes, resume -> key deltas p50 | 20, 7.2 ms | 20, 14 ms |
| Migrations, request -> new owner's key deltas p50 / max | 20 of 20, 1.0 / 5.0 ms | 20 of 20, 5.1 / 12 ms |
| Saves written to Redis (write-behind) | 62,270 (12.3 MB) | 84,116 (16.6 MB) |
| Timeouts, errors, delta apply failures | 0 | 0 |
| Saves read back and compared with the replicas | 50 of 50 match | 50 of 50 match |
| Hostile-client checks | all passed | all passed |

What the numbers say:

- The game logic itself is a small part of the cost: about 2.3 us of shard time per command at load,
  including the uplink check, the rules, the change in place and writing the delta. The rest is system
  calls, thread hand-offs and the network, as in any server; at 100,000 commands per second the 4 cores
  are saturated, mostly by the gateway and the bots, and latency grows from queueing.
- A command costs about 21 bytes downstream because only the changed bytes travel; the whole player is
  75 bytes as a key delta.
- Login, resume and migration need no extra code paths on the client: each ends in key deltas, which the
  same `apply_delta` call takes.

Builds on macOS too (Apple clang 21 in C++20, P2996 Clang in C++26 with reflection), where the loop
uses poll(); the runs above are Linux only.

Checked with ThreadSanitizer and with AddressSanitizer + UndefinedBehaviorSanitizer builds of all three
programs (three logic nodes, 200 bots, resumes and migrations): no reports.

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

- **Authentication**: any player id may log in. A login service issues the player id and the gateway checks
  its signature.
- **Transport security**: TLS on client links; mTLS or a private network on server links (the trusted tier
  between servers assumes one).
- **Node failure**: a logic node that dies loses at most the changes since its last save round (1 s by
  default); the gateways log its sessions in again when it is back, and the clients hear `rolled_back`.
  Production adds health checks and takeover by another node (and often a write-ahead log of
  commands).
- **Cold storage**: saves stay in Redis; a production system also writes them to a database.
- **Scenes, AOI, battles**: see shared deltas and `demo/mapstate`; a battle service receives entity images
  and returns results the way migration does here.
- **Several gateways**: links carry the gateway id, nodes route downlinks by it and take a player over
  from another gateway (`multi-gateway`), but `run_demo.sh` starts one and no balancer spreads clients.
- **Async Redis on the IO paths**: the gateway's directory lookup at login and the shard's loads are
  blocking calls; production uses an async client or a cache.
