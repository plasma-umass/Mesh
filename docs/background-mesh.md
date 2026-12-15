# Background meshing

`MESH_BACKGROUND_MESH=1` runs mesh passes on a dedicated thread instead of
inline on an application thread.

## Before

A pass ran on whichever thread noticed it was due: in `free`, or in the
`epoll_wait` hook.  It held every allocator lock for up to the pass budget
(10 ms).  For a single-threaded server like Redis, that thread was the server
itself, so requests waiting on it were delayed by the whole pass.

## Design

- **The mesher thread** sleeps for the mesh period (`MESH_PERIOD_MS`, default
  100 ms).  When frees have asked for a pass, it runs one.  Application
  threads no longer mesh inline.
- **One size class locked at a time.**  The pass takes a size class's lock and
  the arena lock only while it works on that class, so other classes stay
  usable.  Frees racing with a pass use the existing epoch protocol, the same
  as frees on other threads today.
- **A pass mutex** serializes passes: the mesher, inline passes when the mesher
  is off, and `mallctl("mesh.compact")`.  It is also taken first by the heap's
  `lock()`, so `fork` waits for an in-flight pass and the child never inherits
  a held lock or an odd epoch.
- **Lazy start.**  The thread starts on the first `maybeMesh`, never in the
  library constructor, with no lock held.  `pthread_create` allocates the
  new thread's TLS through this heap, and starting it under the pass lock
  deadlocked.  After `fork`, the child starts its own thread the same way.

## Measured (`bench/kv`, EC2 t3.2xlarge, mstat, 3 interleaved trials)

| | probe p99, inline → background | p99.9 | final memory |
|---|---|---|---|
| Redis high-key | 4.72 → 1.67 ms | 11.0 → 11.4 | 181.1 → 181.9 MiB |
| Valkey high-key | 4.59 → 1.55 | 9.35 → 6.14 | 164.1 → 164.4 |
| Redis low-key | 2.10 → 1.72 | 14.6 → 13.0 | 128.8 → 129.2 |
| Valkey low-key | 2.41 → 1.63 | 11.3 → 9.3 | 127.1 → 127.2 |

- **Memory, median latency, insertion time and idle CPU** are unchanged.
- **p99.9 and max** (about 6–14 ms) are still set by the time a request
  waits for a lock the mesher holds within one size class, and by the write
  barrier.

## Tests

- **`BackgroundMeshTest`:** a pass runs on the mesher while the test thread
  only sleeps.
- **The whole unit suite** passes with `MESH_BACKGROUND_MESH=1`.
- **A fork stress test** with the mesher running every 1 ms passes: 200 forks
  while three threads churn allocations, under `LD_PRELOAD` on Linux.

## Not yet

- **On by default.**  It's opt-in here.
- **Deeper probe search.**  With passes off the request path, the pass budget
  and `MESH_MAX_PROBES` can grow (see `docs/probe-limit.md`); not yet measured.
