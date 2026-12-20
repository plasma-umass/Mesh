# Mesh: compacting memory management for C and C++

[![CI](https://github.com/plasma-umass/Mesh/actions/workflows/main.yml/badge.svg)](https://github.com/plasma-umass/Mesh/actions/workflows/main.yml)
[![License: Apache 2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](LICENSE)
[![Paper: PLDI 2019](https://img.shields.io/badge/paper-PLDI_2019-orange.svg)](mesh-pldi19-powers.pdf)

**Mesh is a drop-in replacement for `malloc` that shrinks the memory footprint
of C and C++ programs by compacting their heaps, without changing a line of
their code.**

Long-running programs fragment their heaps. After enough allocation and
freeing, memory is full of pages that are mostly empty but can't be returned
to the operating system, because a few live objects remain on each.
Allocators for C and C++ can't move those objects: the program holds raw
pointers to them. So the memory stays tied up.

Mesh compacts anyway. It finds pages whose live objects sit at
non-overlapping offsets, copies one page's objects into the other, and points
both virtual pages at the same physical page. Every object keeps its address,
and the freed physical page goes back to the OS. Randomized allocation makes
such pages easy to find, with provable guarantees.

```sh
LD_PRELOAD=libmesh.so your-program      # Linux
```

## Does it help?

On fragmented workloads, it can help a lot. Here is Redis 8 under the Mesh
paper's fragmentation workload, which is Redis's own active-defragmentation
test (details and methodology in [`bench/kv`](bench/kv/README.md)):

| Allocator | Memory at the end of the run |
|---|---|
| Mesh's allocator with meshing turned off | 328 MiB |
| jemalloc (Redis's default) | 215 MiB |
| **Mesh** | **130 MiB** |
| jemalloc with Redis's built-in active defragmentation | 115 MiB |

- **No application changes:** Mesh recovers 85% of what Redis's own
  defragmenter does. That defragmenter works by moving objects, so it needs
  code inside Redis that knows where every pointer to them lives.
- **Earlier and cheaper:** within the paper's 7.5 s measurement window,
  Mesh's average memory is lower than active defragmentation's (243 vs
  274 MiB), and it uses less CPU.
- **When eviction leaves the heap more fragmented,** Mesh ends at 181 MiB
  against active defragmentation's 114 MiB. Meshing can't reclaim spans more
  than half full; only moving objects can
  ([why](bench/kv/README.md#why-mesh-ends-higher-the-non-relocating-limit)).
- **From the paper:** Mesh cut Firefox's memory by 16% and Redis's by 39%.

It won't help everywhere. If a program doesn't fragment its heap (most
short-lived programs don't), there is little to compact. Mesh then behaves
like a conventional allocator, with a small time and space overhead from
randomized allocation. The best way to find out is to try it:
`MALLOCSTATS=1` prints how much Mesh reclaimed (see below).

## Quick start

### Build and install

Mesh needs a 64-bit Linux or macOS system and a C++17 compiler. It has no
runtime dependencies beyond libc.

With [Bazel](https://bazel.build/) (via the Makefile; installs to `/usr` on
Linux, `/usr/local` on macOS):

```sh
git clone https://github.com/plasma-umass/Mesh
cd Mesh
make
sudo make install
```

Or with CMake:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release   # add -DCMAKE_INSTALL_PREFIX=<dir> to install elsewhere
cmake --build build -j
sudo cmake --install build                       # to /usr/local; on Linux, then run sudo ldconfig
```

`cmake --build build --target uninstall` removes what was installed. To use
Mesh without installing it, preload `build/lib/libmesh.so` (or
`libmesh.dylib`) directly.

### Run a program with Mesh

No recompilation needed: preload the library.

```sh
# Linux
LD_PRELOAD=/usr/lib/libmesh.so redis-server

# macOS (System Integrity Protection blocks this for system binaries)
DYLD_INSERT_LIBRARIES=/usr/local/lib/libmesh.dylib ./my-program
```

Or link it in, so Mesh is always the allocator:

```sh
cc -o my-program my-program.c -lmesh
```

### See what it did

Set `MALLOCSTATS=1` and Mesh prints a summary when the program exits. Here,
a program allocates four million 64-byte objects, frees 90% of them at
random, and waits two seconds (macOS, 16 KiB pages):

```
$ MALLOCSTATS=1 DYLD_INSERT_LIBRARIES=libmesh.dylib ./frag
MESH COUNT:         892
Mesh passes:        18 (total 175.5 ms, max 10.65 ms; 2501 pairs deferred until settled)
Background mesher:  18 passes (one size class locked at a time)
Pages reused/new:   0.0 / 274.9 MiB (dirty / clean); released 13.9 MiB
Meshed MB (total):  13.9
...
```

- **`MESH COUNT`** is the number of meshes: each one returned a span's
  physical memory to the OS.
- **`Meshed MB`** is how much memory meshing released.
- **`Mesh passes`** shows how long compaction took, all of it on the
  background thread.

`MALLOCSTATS=2` adds a breakdown of where the heap's resident memory is.

## Configuration

Mesh works out of the box; these environment variables are for tuning and
experiments.

| Variable | Default | Effect |
|---|---|---|
| `MALLOCSTATS` | off | `1`: print statistics at exit; `2`: also an accounting of resident memory |
| `MESH_PERIOD_MS` | `100` | Minimum time between mesh passes; `0` turns meshing off |
| `MESH_BACKGROUND_MESH` | on | Mesh on a background thread, off the application's request path; `0` meshes inline instead |
| `MESH_PASS_BUDGET_MS` | `10` | Time budget for one mesh pass |
| `MESH_MAX_PROBES` | `256` | How hard each pass searches for pages to mesh |
| `MESH_THP` | auto | Back the heap with transparent huge pages where the kernel allows it; `1` forces it on, `0` off ([docs/thp.md](docs/thp.md)) |
| `MESH_BARRIER` | auto | How writes are paused while a page is copied: `uffd`, `uffd-user` or `mprotect` (the best one available is chosen automatically) |

## Programmatic interface

Programs can query and control Mesh through `<mesh/mesh.h>`. The interface
is modeled on jemalloc's `mallctl`:

```c
#include <mesh/mesh.h>

size_t value, len = sizeof value;

// compact now, then return freed memory to the OS
// (every call needs an output buffer, even for actions)
mesh_mallctl("mesh.compact", &value, &len, NULL, 0);

// read a statistic
mesh_mallctl("mesh.pass_count", &value, &len, NULL, 0);
```

Other names include `mesh.scavenge` (return freed memory to the OS now),
`mesh.pass_max_ns`, `mesh.vma_count` and `mesh.thp_intact_regions`.
`mesh_usable_size(ptr)` and `mesh_in_bounds(ptr)` are also available.

## Compatibility

- **Platforms:** Linux and macOS, 64-bit only. Windows is not supported yet.
- **Threads and `fork`** are fully supported.
- **Kernel features (Linux):** Mesh uses `memfd_create`, and `userfaultfd`
  when available (otherwise it falls back to `mprotect`). Huge pages are used
  when `/sys/kernel/mm/transparent_hugepage/shmem_enabled` allows them.
- **Memory mappings:** meshing splits the heap into more kernel memory
  mappings. Mesh stays below `vm.max_map_count` automatically; raising that
  limit lets it mesh more ([docs/mesh-cap-and-pacing.md](docs/mesh-cap-and-pacing.md)).
- **Pointer tricks are fine:** objects never move, so pointers hidden in
  integers, tagged pointers and pointers written to disk all keep working.

## How it works

1. **Randomized allocation.** Each span (a run of pages holding objects of one
   size) hands out its slots in random order, using a fast "shuffle vector".
   Live objects therefore end up at random offsets, which makes pages with
   non-overlapping objects common.
2. **Finding pairs.** A mesh pass looks for spans whose occupied slots don't
   overlap (a bitmap `AND`), using the randomized SplitMesher algorithm.
3. **Meshing.** Mesh copies one span's objects into the other at the same
   offsets, remaps the first span's virtual pages onto the second's physical
   pages, and returns the freed pages to the OS. A write barrier holds back
   writes to the pages being copied, so this is safe while the program runs.
4. **In the background.** Passes run on their own thread, rate-limited and
   time-budgeted, so they stay off the application's critical path
   ([docs/background-mesh.md](docs/background-mesh.md)).

More detail:

- **The paper:** [Mesh: Compacting Memory Management for C/C++ Applications](mesh-pldi19-powers.pdf)
  (PLDI 2019) has the full design and the analysis.
- **The talk:** Bobby Powers's Strange Loop talk is the best introduction.

  [![Compacting the Uncompactable](https://img.youtube.com/vi/c1UBJbfR-H0/0.jpg)](https://www.youtube.com/watch?v=c1UBJbfR-H0)

- **Design notes** in [`docs/`](docs): huge pages, background meshing, the
  mesh cap, the search depth, large allocations.
- **Formal proofs:** [`theory/lean`](theory/lean) has machine-checked
  (Lean 4) proofs of the paper's analysis and of its extensions.
- **Benchmarks:** [`bench/kv`](bench/kv/README.md) is the Redis/Valkey
  fragmentation benchmark, as run in CI.

### Code map

Mesh is built on [Heap Layers](http://heaplayers.org/), a C++ framework for
building fast memory allocators. The entry point is
[`src/libmesh.cc`](src/libmesh.cc), where `malloc`, `free` and friends are
defined.

| Component | What it does |
|---|---|
| [`GlobalHeap`](src/global_heap.h) | Carves the arena into spans and runs mesh passes |
| [`MeshableArena`](src/meshable_arena.h) | The virtual address range all allocations come from, backed by a file so pages can be remapped |
| [`MiniHeap`](src/mini_heap.h) | Metadata for one span, including the bitmap of which slots are in use |
| [`ThreadLocalHeap`](src/thread_local_heap.h) | Per-thread spans, so most `malloc` and `free` calls take no locks |
| [`ShuffleVector`](src/shuffle_vector.h) | Randomized allocation at nearly bump-pointer speed |

## Citing Mesh

```bibtex
@inproceedings{powers2019mesh,
  title     = {Mesh: Compacting Memory Management for {C/C++} Applications},
  author    = {Powers, Bobby and Tench, David and Berger, Emery D. and McGregor, Andrew},
  booktitle = {Proceedings of the 40th ACM SIGPLAN Conference on Programming Language Design and Implementation (PLDI)},
  pages     = {333--346},
  year      = {2019},
  doi       = {10.1145/3314221.3314582}
}
```

## Contributing

Questions, bug reports and pull requests are welcome: please
[open an issue](https://github.com/plasma-umass/Mesh/issues). Mesh is
licensed under the [Apache License 2.0](LICENSE).
