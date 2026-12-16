# Large allocations: reuse freed memory

Allocations over 16 KiB are spans of their own.  When one was freed, its pages
were returned to the OS soon afterwards, and the next large allocation faulted
fresh pages in.  On mimalloc-bench's malloc-large (5–25 MiB buffers, 20
live), Mesh took 26–30 s against glibc's 8–9 s.  Two-fifths of the time went
to punching holes on the free path, the rest to page faults on reuse.

## Changes

- **Release only the excess.**  `partialScavenge` used to release every dirty
  page once the threshold was crossed, emptying the pool each time.  It now
  releases oldest first and keeps a warm pool.
- **Warm pool for large spans.**  Freed large spans stay resident, newest
  first, up to as many pages as live large allocations hold (at least 32 MiB,
  at most 1 GiB).  Automatic scavenges keep it; explicit ones
  (`mallctl("mesh.scavenge")`, tests) still release everything.  The scavenge
  trigger sits above the pool.
- **Released when idle.**  After 1 s with no large allocation, the background
  mesher releases the pool, so an idle server returns to its footprint.
- **Best fit and coalescing.**  The large-span bin is searched best-fit, and a
  freed large span absorbs adjacent large dirty spans, so a big request finds
  a span that fits.
- **Statistics.**  `MALLOCSTATS` prints pages reused (dirty) vs new (clean)
  and pages released.

## Measured (EC2 t3.2xlarge)

| malloc-large | time | peak RSS | pages reused |
|---|---|---|---|
| glibc | 8.3 s | 534 MB | |
| Mesh before | 26–30 s | 450 MB | 39% |
| Mesh now | 5.6 s | 630–676 MB | 92% |

Redis/Valkey (`bench/kv`, 3 interleaved trials): final memory within 0–1.1 MiB
of master in both eviction states, and p99 unchanged.  Without the idle
release, Redis kept up to 4 MiB more.

With `MESH_BACKGROUND_MESH=0` nothing releases an idle pool; it is released
when the next scavenge runs.
