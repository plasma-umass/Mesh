# Background meshing

Mesh runs mesh passes on a dedicated thread instead of inline on an
application thread.  This is the default; `MESH_BACKGROUND_MESH=0` turns it
off.  If the thread can't be created (a sandbox, say), Mesh meshes inline.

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

## No allocation during a pass

A pass used to build its callbacks with `std::function`, which can allocate,
while it holds the class and arena locks.  On the mesher thread that
allocation goes through Mesh: the first one builds the thread's heap, and any
of them may need a refill, which takes another size class's lock while the
arena lock is held.  That is the wrong lock order: Valkey deadlocked against
its own allocations during `DEBUG POPULATE`.  Inline passes didn't hit it
because the application thread's allocations were served from its warm fast
path.  The callbacks are now `FunctionRef`s, non-owning and never allocating,
and the mesher builds its thread heap before taking any lock.

## Deeper search in slices (opt-in, not the default)

`MESH_CLASS_SLICES=N` searches each size class up to `N` times per pass.  Each
run is a fresh split, under its own short hold of the class lock: at most
`kSliceProbes` (2^16) probes and `kSliceMerges` (64) merges, with a 100 us
pause between holds so waiting threads get the lock.  With one slice, the
default, a class keeps the full limits.

Measured with `MESH_CLASS_SLICES=16 MESH_MAX_PROBES=1024 MESH_PASS_BUDGET_MS=50`
(3 interleaved trials):

| high-key | default mesher | sliced |
|---|---|---|
| Redis: final / mean | 181.9 / 220.1 MiB | 178.3 / 205.4 |
| Valkey: final / mean | 163.6 / 193.0 | 161.2 / 189.9 |
| p99.9 (Redis / Valkey) | 10.3 / 9.0 ms | 26.3 / 30.3 |

The memory gain is 1.5–2% final and 2–7% mean, for a 2.5–3× worse p99.9, so
slicing stays off by default.  A deeper search fills each pass budget, and the
class locks it takes in turn still delay requests.

On the way: without the per-slice limits, slices made p99.9 track the pass
budget (55–200 ms).  The merge phase, copying and remapping found pairs, ran
under one lock hold.  A 64-merge cap that also applied with a single slice
crippled the default mesher (about 1,000 meshes per run instead of about 24,000);
the limits now apply only when slicing.

## On by default

mimalloc-bench (17 workloads, 8 threads, EC2, 3 interleaved repetitions): the
background mesher matches inline meshing everywhere.  No failures in 153 runs.

| | glibc | Mesh, inline | Mesh, background |
|---|---|---|---|
| larson (ops/s) | 63.6M | 35.0M | 34.5M |
| xmalloc (frees/s) | 22.2M | 39.1M | 38.5M |
| glibc-thread (iterations) | 230M | 244M | 242M |
| rptest (memory ops/CPU-s) | 1.42M | 2.72M | 2.74M |
| malloc-large (s) | 5.5 | 18.3 | 18.3 |
| mstress peak RSS (MiB) | 237 | 176 | 173 |

The remaining 11 workloads are within 1–2% between inline and background.

## Not yet
- **Deeper probe search.**  With passes off the request path, the pass budget
  and `MESH_MAX_PROBES` can grow (see `docs/probe-limit.md`); not yet measured.
