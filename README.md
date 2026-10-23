# BlazeDB

BlazeDB is an in-memory key-value database written from scratch in C++23. It speaks the
Redis protocol (RESP), so `redis-cli`, `redis-benchmark` and Redis client libraries work
with it unchanged. It also reads and writes real Redis RDB files and can replicate to and
from real Redis servers.

I built it to learn how a database server works: the event loop, the data structures,
persistence and replication. I followed the stages of the
[CodeCrafters Redis course](https://app.codecrafters.io/courses/redis) as a guide, and
then went past them (for example, writing RDB snapshots and BGSAVE). I tested against a
real Redis 8 server instead of the course's test runner.

## Features

| Area | What is there |
|---|---|
| Server | Single-threaded `poll()` event loop, non-blocking sockets, pipelining, up to 10,000 concurrent clients |
| Strings | `SET` (with `EX`, `PX`, `EXAT`, `PXAT`), `GET`, `INCR`, `KEYS`, `TYPE`, key expiry |
| Lists | `RPUSH`, `LPUSH`, `LRANGE`, `LLEN`, `LPOP`, blocking `BLPOP` |
| Streams | `XADD` (auto IDs), `XRANGE`, `XREAD` with `BLOCK` and `$` |
| Sorted sets | `ZADD`, `ZRANK`, `ZRANGE`, `ZCARD`, `ZSCORE`, `ZREM` (skip list with spans) |
| Geospatial | `GEOADD`, `GEOPOS`, `GEODIST`, `GEOSEARCH` (52-bit geohash on a sorted set) |
| Transactions | `MULTI`, `EXEC`, `DISCARD`, optimistic locking with `WATCH` / `UNWATCH` |
| Authentication | `AUTH`, `ACL WHOAMI`, `ACL GETUSER`, `ACL SETUSER` (passwords stored as SHA-256 hashes) |
| Persistence | RDB load, `SAVE`, `BGSAVE` (fork + copy-on-write), AOF with replay and `appendfsync` |
| Replication | Replica handshake, full sync with an RDB snapshot, write propagation, `WAIT`, `REPLCONF ACK` |

## Architecture

```mermaid
flowchart LR
    C1[Client] & C2[Client] & C3[Client] -->|RESP over TCP| EL

    subgraph Server["BlazeDB process (one thread)"]
        EL["Event loop<br/>poll() on all sockets"] --> P["RESP parser<br/>(one per client, resumes<br/>across partial reads)"]
        P --> X["Command executor"]
        X --> TX["Transactions<br/>MULTI queue, WATCH index"]
        X --> BL["Blocked clients<br/>BLPOP, XREAD BLOCK"]
        X --> DB[("Database<br/>key → string | list |<br/>stream | sorted set")]
        X --> PR["Propagation<br/>(replay-safe form)"]
    end

    PR --> AOF[(appendonly.aof)]
    PR -->|commands| R1[Replica]
    DB -->|SAVE / BGSAVE| RDB[(dump.rdb)]
    RDB -->|startup| DB
    AOF -->|startup replay| DB
```

**One thread, no locks.** All clients share one event loop, like Redis. A command runs
from start to end with no other command in between, so commands are atomic without
locks. Slow work goes outside the loop: `BGSAVE` forks a child process.

**Every write takes one path.** After a write, the executor creates a "replay-safe" form
of it and sends that to the AOF file and to the replicas. For example, `SET k v PX 500`
becomes `PXAT <absolute time>`, `XADD s *` gets its real ID, and a `BLPOP` that was served
becomes `LPOP`. Replaying the log or applying it on a replica gives the same data.

### Request lifecycle

1. `poll()` reports that a socket can be read.
2. The bytes go to that client's RESP parser. A command that came in pieces waits for
   the rest; several pipelined commands are run in order.
3. The executor runs the command. Inside `MULTI` it only queues the command. A blocking
   command with no data parks the client and sets a deadline.
4. The reply goes to the client's output buffer and is sent when the socket can take
   more bytes.
5. Writes go to the AOF and to the replicas, and touch the keys that `WATCH` follows.

## Design notes

- **Sorted sets** use a skip list with spans plus a hash map, the same design as Redis.
  The span of each link counts the elements it jumps over, so `ZRANK` and range by
  position are O(log n). Score formatting follows Redis, so replies match byte for byte.
- **Streams** are kept in a sorted vector, because new IDs are always larger. Range
  queries use binary search.
- **WATCH** keeps a reverse index from key to watching clients, so a write marks the
  affected transactions in O(watchers) and not O(all clients).
- **Blocking commands** keep a FIFO queue of waiting clients for each key and a sorted
  set of deadlines. The loop's `poll()` timeout is the nearest deadline.
- **RDB files** use the real Redis format: listpacks, LZF compression, the quicklist
  and stream encodings of Redis 8, and a CRC-64 checksum. The file is written to a
  temporary file (`O_EXCL | O_NOFOLLOW`, mode 0600), synced, and renamed over the old one.
- **Passwords** are kept only as SHA-256 hashes and compared in constant time, so the
  time that `AUTH` takes does not show how much of a hash matched. A wrong user and a
  wrong password give the same error.
- **Limits against bad clients**: a maximum line and bulk length, a 1 GB limit on unread
  input, backpressure when a client does not read its replies, a limit on the number of
  clients, and a 256 MB output limit for replicas.

## Benchmarks

`redis-benchmark -n 200000 -c 50 -q` on an Apple M3 Pro. BlazeDB built with
`RelWithDebInfo`, Redis 8.10.2 with persistence off. Both on the same machine.

| Command | BlazeDB | Redis 8 | BlazeDB, pipeline 16 | Redis 8, pipeline 16 |
|---|---:|---:|---:|---:|
| SET | 160k/s | 152k/s | 2.13M/s | 1.20M/s |
| GET | 162k/s | 156k/s | 2.17M/s | 1.46M/s |
| INCR | 163k/s | 154k/s | 1.87M/s | 1.41M/s |
| LPUSH | 164k/s | 149k/s | 1.89M/s | 1.22M/s |
| LPOP | 164k/s | 152k/s | 1.56M/s | 1.18M/s |
| ZADD | 167k/s | 152k/s | 1.30M/s | 1.16M/s |

These numbers show that the design is in the same class as Redis. They do not show that
BlazeDB is faster: Redis does more work for each command (ACLs, statistics, eviction,
keyspace events) and supports far more features.

Other measurements:

- Loading a 193 MB RDB file: 0.5 s.
- `BGSAVE` on a large database replied in 48 ms, and other commands waited at most 20 ms
  while the child process wrote the file. A blocking `SAVE` of the same data took about 1 s.

## Build and run

Requirements: a C++23 compiler and CMake 3.20+. Tested with Apple Clang 21 on macOS.

```bash
cmake -S . -B build
cmake --build build
./build/blazedb --port 6379
```

```bash
redis-cli SET greeting hello
redis-cli GET greeting
```

Options:

| Option | Default | Meaning |
|---|---|---|
| `--port` | `6379` | TCP port |
| `--dir` | current directory | Directory for `dump.rdb` and the AOF |
| `--dbfilename` | `dump.rdb` | RDB file name |
| `--appendonly` | `no` | `yes` turns on the AOF |
| `--appendfsync` | `everysec` | `always`, `everysec` or `no` |
| `--replicaof` | none | `"<host> <port>"` of a master |

Example: a master and a replica.

```bash
./build/blazedb --port 6379 --appendonly yes
./build/blazedb --port 6380 --replicaof "localhost 6379"
```

## Testing

I tested BlazeDB by sending the same commands to BlazeDB and to a real Redis 8 server,
and comparing the replies byte for byte. The comparison covers lists, streams,
transactions, WATCH, blocking reads, sorted sets, number formatting and geospatial
search (for example, 300 random `GEOSEARCH` queries gave the same results as Redis).

For persistence and replication:

- Real Redis 8 loads BlazeDB's RDB files, also with `sanitize-dump-payload yes`, and
  BlazeDB loads the files that Redis 8 writes.
- A real Redis replica can sync from a BlazeDB master.
- 600 damaged RDB files (random bit flips and cut files) were loaded without a crash.
  Each one gave a clear error.

## Project layout

```
src/
  main.cpp                 Startup: config, load RDB or replay AOF, start the server
  server.*                 Event loop, client buffers, backpressure
  connection.*             Socket reads and writes
  resp.*                   RESP parser and reply encoding
  commands.*               Command executor, transactions, WATCH, propagation
  command_helpers.*        Strict number parsing and Redis number formatting
  database.*               Keys, values and expiry
  blocked_clients.*        BLPOP and XREAD BLOCK waiters and deadlines
  stream.*                 Stream IDs and range queries
  sorted_set.*             Skip list with spans
  geo.*, geo_commands.cpp  Geohash, distance and search
  rdb.*                    RDB reader and writer
  listpack.*               Listpack encoder and decoder
  aof.*                    AOF manifest, writer and replay
  replication.*            Handshake, full sync, ACK and WAIT
  access_control.*, acl_commands.cpp, sha256.*
                           Users, passwords, AUTH and ACL
  files.*                  Safe atomic file writes, whole-file reads
  config.*, glob.*         Options; glob patterns for KEYS
```

## Not supported

Hashes, sets, Pub/Sub, ACL users other than `default` and command or key permissions,
Lua scripts, clustering, consumer groups for streams,
partial resync (a replica always does a full sync), and automatic saves ("save after N
changes"). Passwords set with `ACL SETUSER` are not saved, and a replica cannot log in
to a master that has a password.
