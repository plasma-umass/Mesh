# The span lifecycle in TLA+

`SpanReclaim.tla` models one size class: spans and their lists, shuffle
vectors, lock-free frees by other threads, mesh passes, and reclaim-on-free
(`GlobalHeap::reclaimForFree`). Each action is one access that another thread
could observe. To check it, with `tla2tools.jar` from the
[TLA+ releases](https://github.com/tlaplus/tlaplus/releases):

    java -XX:+UseParallelGC -cp tla2tools.jar tlc2.TLC -workers auto \
      -config Mesh2.cfg SpanReclaim.tla

| Configuration | Result |
|---|---|
| `Mesh2.cfg`: 2 threads, 2 spans, 1 mesh pass | passes: 32,459,912 states, exhaustive |
| `Threads3.cfg`: 3 threads, 1 span, no meshing | passes: 29,107,396 states, exhaustive |
| `OldPostFree.cfg`: as `postFreeLocked` was | fails: it lists a span that a free has just made pending |

It checks that no object is handed out twice, that objects in use are marked,
that an attached span belongs to one thread and is on no list, that a span is
never linked twice, that attached spans are never meshed, and that no span is
lost. Setting `Bug` to `"no-mesh-check"` or `"plain-claim"` breaks the reclaim
on purpose, and TLC reports it.

**Limits:**
- Spans have 2 slots, and memory is sequentially consistent.
- There is one size class, so it does not cover a span being freed and reused
  for another class while a free is in progress (see the TODOs in `freeFor`).
- A span can be lost if every object in it is freed by frees that began before
  it was detached. This does not depend on reclaiming. A real span is detached
  as full only with 7 or more objects in use, so it takes that many
  simultaneous frees; `NoStranded` is therefore checked only with 2 threads.

`theory/lean/MeshTheory/Reclaim.lean` proves the core of this, that a span is
never attached or listed while pending, for any number of threads.
