// -*- mode: c++; c-basic-offset: 2; indent-tabs-mode: nil -*-
// Copyright 2019 The Mesh Authors. All rights reserved.
// Use of this source code is governed by the Apache License,
// Version 2.0, that can be found in the LICENSE file.

#pragma once
#ifndef MESH_MESHABLE_ARENA_H
#define MESH_MESHABLE_ARENA_H

#if defined(_WIN32)
#error "TODO"
#include <windows.h>
#else
// UNIX
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#ifdef __linux__
#define USE_MEMFD 1
#include <linux/fs.h>
#include <sys/syscall.h>
#include <linux/memfd.h>
#endif

#if defined(__APPLE__)
#include <copyfile.h>
#include <mach/mach.h>
#include <mach/mach_vm.h>
#include <mach/vm_map.h>
#elif defined(__linux__)
#include <sys/sendfile.h>
#endif

#if defined(__FreeBSD__)
#define MADV_DONTDUMP MADV_NOCORE
#define MADV_DUMP MADV_CORE
#endif

#include <sys/ioctl.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>

#include "internal.h"

#include "cheap_heap.h"

#include "bitmap.h"

#include "mmap_heap.h"

#include "mini_heap.h"

#include "write_barrier.h"

#ifndef MADV_DONTDUMP
#define MADV_DONTDUMP 0
#endif

#ifndef MADV_DODUMP
#define MADV_DODUMP 0
#endif

namespace mesh {

namespace internal {
template <size_t PageSize>
constexpr off_t pageOffsetToFileOffset(Offset pageOffset) {
  static_assert(
      static_cast<uint64_t>(kArenaSize - PageSize) <= static_cast<uint64_t>(std::numeric_limits<off_t>::max()),
      "off_t cannot represent Mesh arena offsets");
  return static_cast<off_t>(pageOffset) * static_cast<off_t>(PageSize);
}
}  // namespace internal

namespace {
const char *const TMP_DIRS[] = {
    "/dev/shm",
    "/tmp",
};

inline char *uintToStr(char *dst, uint32_t i) {
  constexpr size_t maxLen = sizeof("4294967295") + 1;
  char buf[maxLen];
  memset(buf, 0, sizeof(buf));

  char *digit = buf + maxLen - 2;
  *digit = '0';
  while (i > 0) {
    hard_assert(reinterpret_cast<uintptr_t>(digit) >= reinterpret_cast<uintptr_t>(buf));
    const char c = '0' + (i % 10);
    *digit = c;
    digit--;
    i /= 10;
  }
  if (*digit == '\0') {
    digit++;
  }

  return strcat(dst, digit);
}

template <typename Func>
inline void forEachFree(const internal::vector<Span> freeSpans[kSpanClassCount], const Func func) {
  for (size_t i = 0; i < kSpanClassCount; i++) {
    if (freeSpans[i].empty())
      continue;

    for (size_t j = 0; j < freeSpans[i].size(); j++) {
      auto span = freeSpans[i][j];
      func(span);
    }
  }
}

#ifdef USE_MEMFD
inline int sys_memfd_create(const char *name, unsigned int flags) {
  return syscall(__NR_memfd_create, name, flags);
}
#endif
}  // namespace

template <size_t PageSize>
inline void *&getArenaInstance() {
  static void *instance = nullptr;
  return instance;
}

template <size_t PageSize>
class MeshableArena : public mesh::OneWayMmapHeap {
private:
  DISALLOW_COPY_AND_ASSIGN(MeshableArena);
  typedef OneWayMmapHeap SuperHeap;

public:
  static constexpr size_t kPageSizeVal = PageSize;
  static constexpr unsigned kPageShift = __builtin_ctzl(PageSize);
  enum { Alignment = PageSize };

  explicit MeshableArena();

  inline bool contains(const void *ptr) const {
    auto arena = reinterpret_cast<uintptr_t>(_arenaBegin);
    auto ptrval = reinterpret_cast<uintptr_t>(ptr);
    return arena <= ptrval && ptrval < arena + kArenaSize;
  }

  // zone: see kThpZones -- spans of small size classes (0) vs. 512 B+ classes
  // and large allocations (1); always 0 unless THP mode is on
  char *pageAlloc(Span &result, size_t pageCount, size_t pageAlignment = 1, int zone = 0);

  // Whether pageAlloc is sure to find room for this request. pageAlloc aborts
  // if there is none. Must be called with the arena lock held.
  bool hasRoomFor(size_t pageCount, size_t pageAlignment, int zone) const;

  void free(void *ptr, size_t sz, internal::PageType type);

  inline void trackMiniHeap(const Span span, MiniHeapID id) {
    // now that we know they are available, set the empty pages to
    // in-use.  This is safe because this whole function is called
    // under the GlobalHeap lock, so there is no chance of concurrent
    // modification between the loop above and the one below.
    for (size_t i = 0; i < span.length; i++) {
#ifndef NDEBUG
      d_assert(!_mhIndex[span.offset + i].load(std::memory_order_acquire).hasValue());
      // auto mh = reinterpret_cast<MiniHeap *>(miniheapForArenaOffset(span.offset + i));
      // mh->dumpDebug();
#endif
      setIndex(span.offset + i, id);
    }
  }

  inline void *ATTRIBUTE_ALWAYS_INLINE miniheapForArenaOffset(Offset arenaOff) const {
    const MiniHeapID mhOff = _mhIndex[arenaOff].load(std::memory_order_acquire);
    if (likely(mhOff.hasValue())) {
      return _mhAllocator.ptrFromOffset(mhOff.value());
    }

    return nullptr;
  }

  inline void *ATTRIBUTE_ALWAYS_INLINE lookupMiniheap(const void *ptr) const {
    if (unlikely(!contains(ptr))) {
      return nullptr;
    }

    // we've already checked contains, so we know this offset is
    // within bounds
    const auto arenaOff = offsetFor(ptr);
    return miniheapForArenaOffset(arenaOff);
  }

  void beginMesh(void *keep, void *remove, size_t sz);
  void finalizeMesh(void *keep, void *remove, size_t sz);

  // bracket every mesh pass: all beginMesh/finalizeMesh calls must happen
  // between these (see write_barrier.h for the protocol).
  inline void beginMeshPass() {
    _barrier.passBegin(_arenaBegin, kArenaSize);
  }
  inline void endMeshPass() {
    _barrier.passEnd(_arenaBegin, kArenaSize);
  }

  inline const WriteBarrier &writeBarrier() const {
    return _barrier;
  }

  inline void setBarrierFallbackHook(WriteBarrier::FallbackHook hook) {
    _barrier.setFallbackHook(hook);
  }

  inline void noteBarrierSignalStall() {
    _barrier.noteSignalStall();
  }

  // The mesh cap.  Every remapped (meshed) span is its own kernel mapping
  // (VMA) unless it happens to continue its neighbor's file offsets, and
  // exceeding vm.max_map_count makes mmap fail.  On Linux we track the
  // arena's VMA count (see retrackVmaBoundaries) and allow a mesh of a chain
  // of `spans` virtual spans only if, in the worst case -- each armed span
  // split off by the write barrier, then remapped -- the process stays under
  // the limit, minus a reserve for the application's own mappings.
  // Elsewhere (no max_map_count), fall back to a cap on meshed pages.
  inline bool meshWouldExceedMapLimit(size_t spans) const {
    if (_maxMapCount == 0) {
      return _meshedPageCount > _maxMeshCount;
    }
    return arenaVmaCount() + 2 * spans + _mapCountReserve > _maxMapCount;
  }

  inline bool aboveMeshThreshold() const {
    return meshWouldExceedMapLimit(1);
  }

  // Linux: the process's vm.max_map_count
  inline void setMaxMapCount(size_t maxMapCount) {
    _maxMapCount = maxMapCount;
    _mapCountReserve = std::max<size_t>(kMinMapCountReserve, maxMapCount / kMapCountReserveDivisor);
  }

  inline size_t maxMapCount() const {
    return _maxMapCount;
  }

  // the most VMAs meshing may use (0 if not tracking VMAs)
  inline size_t arenaVmaLimit() const {
    return _maxMapCount > _mapCountReserve ? _maxMapCount - _mapCountReserve : 0;
  }

  // kernel mappings the arena currently occupies (an upper bound; exact
  // whenever every remapped neighbor's owner is known)
  inline size_t arenaVmaCount() const {
    return 1 + _vmaBoundaryCount;
  }

  // non-Linux fallback cap, in meshed pages
  inline void setMaxMeshCount(size_t maxMeshCount) {
    _maxMeshCount = maxMeshCount;
  }

  // Bound the time scavenge()/partialScavenge() spend releasing memory
  // (0 = unbounded).  Unfinished work stays queued for the next call.
  inline void setScavengeBudgetNs(uint64_t ns) {
    _scavengeBudgetNs = ns;
  }

  // While a mesh pass runs it scavenges on its own schedule; frees during
  // the pass must not trigger extra (unbudgeted-in-aggregate) scavenges.
  // ---- THP mode ----------------------------------------------------------
  // Huge pages for the arena need shmem THP enabled for madvise:
  // /sys/kernel/mm/transparent_hugepage/shmem_enabled = advise (or always).
  // (again: all but the pages remapped since, which stay unadvised)
  inline void adviseHugePages() {
#ifdef MADV_HUGEPAGE
    if (_advised) {
      adviseHugePagesExceptRemapped();
      return;
    }
    madvise(_arenaBegin, kArenaSize, MADV_HUGEPAGE);
    _advised = true;
#endif
  }
  // has the arena been MADV_HUGEPAGE'd (so remaps change VMA flags)?
  inline bool hugePagesAdvised() const {
    return _advised;
  }
  // after fork's remap: advise every page except those remapped since the
  // arena was created (see markUnadvised), so the VMA flags match _unadvised
  void adviseHugePagesExceptRemapped() {
#ifdef MADV_HUGEPAGE
    size_t runStart = 0;
    for (auto const &page : _unadvised) {
      if (page > runStart)
        madvise(ptrFromOffset(runStart), (page - runStart) << kPageShift, MADV_HUGEPAGE);
      runStart = page + 1;
    }
    const size_t arenaPages = kArenaSize / PageSize;
    if (arenaPages > runStart)
      madvise(ptrFromOffset(runStart), (arenaPages - runStart) << kPageShift, MADV_HUGEPAGE);
#endif
  }
  // for tests: zones and the protect rule apply to spans allocated afterwards
  inline void setThpForTesting(bool on, double protect = kThpProtectDefault) {
    _thp = on;
    _thpProtect = protect;
  }
  inline bool thpEnabled() const {
    return _thp;
  }
  inline double thpProtect() const {
    return _thpProtect;
  }
  inline int zoneOf(size_t offset) const {
    return _regionZone[offset / kRegionPages];
  }
  // would remapping or punching span (as meshing does) split an intact huge
  // page that is at least thpProtect() full?
  // /sys/kernel/mm/transparent_hugepage/shmem_enabled selects (in brackets)
  // advise, always, within_size or force.  (Raw syscalls: this runs while
  // the allocator is being constructed, so nothing here may call malloc.)
  static bool kernelShmemThpAvailable() {
    const int fd = open("/sys/kernel/mm/transparent_hugepage/shmem_enabled", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      return false;
    char buf[128];
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
      return false;
    buf[n] = '\0';
    const char *sel = strchr(buf, '[');
    if (sel == nullptr)
      return false;
    for (const char *mode : {"[advise]", "[always]", "[within_size]", "[force]"})
      if (strncmp(sel, mode, strlen(mode)) == 0)
        return true;
    return false;
  }

  // touched and never punched or remapped: still on one huge page
  inline bool regionIntact(size_t r) const {
    return (_regionFlags[r] & (kRegionTouched | kRegionSplit)) == kRegionTouched;
  }
  inline bool spanInDenseIntactRegion(const Span &span) const {
    for (size_t r = span.offset / kRegionPages; r <= (span.offset + span.length - 1) / kRegionPages; r++) {
      if (regionIntact(r) && _regionUsed[r] >= _thpProtect * kRegionPages)
        return true;
    }
    return false;
  }
  struct ThpStats {
    size_t regions, intact, intactPages, split, splitPages;
    size_t intactSlackPages() const {
      return intact * kRegionPages - intactPages;  // resident (one huge page each) but unused
    }
  };
  ThpStats thpStats() const {
    ThpStats st{};
    for (size_t r = 0; r < kRegions && r * kRegionPages < _end; r++) {
      if (!(_regionFlags[r] & kRegionTouched))
        continue;
      st.regions++;
      if (_regionFlags[r] & kRegionSplit) {
        st.split++;
        st.splitPages += _regionUsed[r];
      } else {
        st.intact++;
        st.intactPages += _regionUsed[r];
      }
    }
    return st;
  }

  // read-only views for GlobalHeap::dumpAccounting
  inline size_t arenaEndPages() const {
    return _end;
  }
  template <typename F>
  void forEachFreeSpan(F f) const {
    for (int z = 0; z < kThpZones; z++) {
      forEachFree(_clean[z], [&](const Span &s) { f(s, false); });
      forEachFree(_dirty[z], [&](const Span &s) { f(s, true); });
    }
  }
  inline void *pagePointer(size_t off) const {
    return ptrFromOffset(off);
  }

  inline void setInMeshPass(bool inPass) {
    _inMeshPass = inPass;
  }

  // pages freed but not yet released to the OS
  inline size_t dirtyPageCount() const {
    return _dirtyPageCount;
  }

  // protected:
  // public for testing
  static constexpr size_t kLargeWarmPages = kLargeWarmBytes / PageSize;
  static constexpr size_t kLargeWarmMaxPages = (size_t{1} << 30) / PageSize;
  // the warm pool's size: as many pages as live large allocations hold, at
  // least kLargeWarmBytes and at most 1 GiB.  (glibc keeps freed memory in its
  // heap; a fixed 32 MiB pool left malloc-large faulting half its pages, half
  // the live size 15%.  At the live size, about 8%.)
  inline size_t largeWarmPages() const {
    return std::min(kLargeWarmMaxPages, std::max(kLargeWarmPages, _largeLivePages));
  }
  // called with the arena lock held
  inline void noteLargeLive(ssize_t pages) {
    _largeLivePages = static_cast<size_t>(static_cast<ssize_t>(_largeLivePages) + pages);
    if (pages > 0) {
      _lastLargeAlloc = time::now();
    }
  }
  // the warm pool only lasts while large allocations keep coming: idle for
  // kLargeWarmIdle, it is released (an idle server returns to its footprint)
  inline bool warmActive() const {
    return time::now() - _lastLargeAlloc < kLargeWarmIdle;
  }
  // background mesher, arena lock held: release a warm pool gone idle
  inline void releaseIdleWarm() {
    if (_warmHeld && !warmActive()) {
      _warmHeld = false;
      partialScavenge();
    }
  }
  // keepWarm: leave up to kLargeWarmPages of the newest large dirty spans
  // resident (automatic scavenges); explicit ones release everything
  void scavenge(bool force, bool keepWarm = false);
  // like a scavenge, but we only MADV_FREE
  void partialScavenge();

  // return the maximum number of pages we've had meshed (and thus our
  // savings) at any point in time.
  inline size_t meshedPageHighWaterMark() const {
    return _meshedPageCountHWM;
  }

  inline size_t pagesFromDirty() const {
    return _pagesFromDirty;
  }
  inline size_t pagesFromClean() const {
    return _pagesFromClean;
  }
  inline size_t pagesReleased() const {
    return _pagesReleased;
  }

  inline size_t RSSAtHighWaterMark() const {
    return _rssKbAtHWM;
  }

  // this process's pid, refreshed after fork (getpid is a system call)
  inline pid_t pid() const {
    return _pid;
  }

  char *arenaBegin() const {
    return reinterpret_cast<char *>(_arenaBegin);
  }
  void *arenaEnd() const {
    return reinterpret_cast<char *>(_arenaBegin) + kArenaSize;
  }

  void doAfterForkChild();

  void freePhys(void *ptr, size_t sz);

private:
  void expandArena(size_t minPagesAdded, int zone);
  bool findPages(size_t pageCount, Span &result, internal::PageType &type, int zone);
  bool ATTRIBUTE_NEVER_INLINE findPagesInner(internal::vector<Span> freeSpans[kSpanClassCount], size_t i,
                                             size_t pageCount, Span &result);
  Span reservePages(size_t pageCount, size_t pageAlignment, int zone);
  internal::RelaxedBitmap allocatedBitmap(bool includeDirty = true) const;

  void *malloc(size_t sz) = delete;

  inline bool isAligned(const Span &span, const size_t pageAlignment) const {
    return ptrvalFromOffset(span.offset) % (pageAlignment << kPageShift) == 0;
  }

  static constexpr size_t indexSize() {
    return sizeof(Offset) * (kArenaSize / PageSize);
  }

  inline void clearIndex(const Span &span) {
    for (size_t i = 0; i < span.length; i++) {
      // clear the miniheap pointers we were tracking
      setIndex(span.offset + i, MiniHeapID{0});
    }
  }

  inline void freeSpan(const Span &span, const internal::PageType flags) {
    if (span.length == 0) {
      return;
    }

    // this happens when we are trying to get an aligned allocation
    // and returning excess back to the arena
    if (flags == internal::PageType::Clean) {
      _clean[zoneOf(span.offset)][span.spanClass()].push_back(span);
      return;
    }

    clearIndex(span);
    addRegionUse(span, -1);

    if (flags == internal::PageType::Dirty) {
      if (kAdviseDump) {
        madvise(ptrFromOffset(span.offset), static_cast<size_t>(span.length) << kPageShift, MADV_DONTDUMP);
      }
      d_assert(span.length > 0);
      const Span merged = coalesceDirty(span);
      _dirty[zoneOf(merged.offset)][merged.spanClass()].push_back(merged);
      _dirtyPageCount += span.length;

      const size_t maxDirtyPageThreshold = (kMaxDirtyPageThreshold * kPageSize4K) / PageSize;

      // (a mesh pass scavenges on its own; and since scavenges are time
      // budgeted, don't let a run of frees chain them back to back)
      if (_dirtyPageCount > maxDirtyPageThreshold + largeWarmPages() && !_inMeshPass) {
        const auto now = time::now();
        if (now - _lastFreeScavenge >= kFreeScavengeInterval) {
          _lastFreeScavenge = now;
          // do a full scavenge with a probability 1/10
          if (_fastPrng.inRange(0, 9) == 9) {
            scavenge(true, true);
          } else {
            partialScavenge();
          }
        }
      }
    } else if (flags == internal::PageType::Meshed) {
      // delay restoring the identity mapping
      _toReset.push_back(span);
    }
  }

  // A large dirty span absorbs adjacent large dirty spans of its zone (the
  // last bin holds few spans, so the scan is cheap), so later large requests
  // find a span that fits instead of faulting in fresh pages.  Returns the
  // merged span.
  Span coalesceDirty(Span span) {
    const int zone = zoneOf(span.offset);
    if (span.spanClass() == kSpanClassCount - 1) {
      auto &bin = _dirty[zone][kSpanClassCount - 1];
      bool merged = true;
      while (merged) {
        merged = false;
        for (size_t j = 0; j < bin.size(); j++) {
          const Span other = bin[j];
          if (other.offset + other.length == span.offset || span.offset + span.length == other.offset) {
            span = Span(std::min(span.offset, other.offset), span.length + other.length);
            bin[j] = bin.back();
            bin.pop_back();
            merged = true;
            break;
          }
        }
      }
    }
    return span;
  }

  int openShmSpanFile(size_t sz);
  int openSpanFile(size_t sz);
  char *openSpanDir(int pid);

  // pointer must already have been checked by `contains()` for bounds
  inline Offset offsetFor(const void *ptr) const {
    const uintptr_t ptrval = reinterpret_cast<uintptr_t>(ptr);
    const uintptr_t arena = reinterpret_cast<uintptr_t>(_arenaBegin);

    d_assert(ptrval >= arena);

    return (ptrval - arena) >> kPageShift;
  }

  inline uintptr_t ptrvalFromOffset(size_t off) const {
    return reinterpret_cast<uintptr_t>(_arenaBegin) + (off << kPageShift);
  }

  inline void *ptrFromOffset(size_t off) const {
    return reinterpret_cast<void *>(ptrvalFromOffset(off));
  }

  inline void setIndex(size_t off, MiniHeapID val) {
    d_assert(off < indexSize());
    _mhIndex[off].store(val, std::memory_order_release);
  }

  static void staticAtExit();

public:
  // Public so mac_wrapper.cc can call these from _malloc_fork_* handlers
  static void staticPrepareForFork();
  static void staticAfterForkParent();
  static void staticAfterForkChild();

private:
  void exit() {
    // FIXME: do this from the destructor, and test that destructor is
    // called.  Also don't leak _spanDir
    if (_spanDir != nullptr) {
      rmdir(_spanDir);
      _spanDir = nullptr;
    }
  }

  inline void trackMeshed(const Span &span) {
    for (size_t i = 0; i < span.length; i++) {
      // this may already be 1 if it was a meshed virtual span that is
      // now being re-meshed to a new owning miniheap
      _meshedBitmap.tryToSet(span.offset + i);
    }
  }

  inline void untrackMeshed(const Span &span) {
    for (size_t i = 0; i < span.length; i++) {
      d_assert(_meshedBitmap.isSet(span.offset + i));
      _meshedBitmap.unset(span.offset + i);
    }
  }

  inline void resetSpanMapping(const Span &span) {
    auto ptr = ptrFromOffset(span.offset);
    auto sz = static_cast<size_t>(span.length) << kPageShift;
    mmap(ptr, sz, HL_MMAP_PROTECTION_MASK, kMapShared | MAP_FIXED, _fd,
         internal::pageOffsetToFileOffset<PageSize>(span.offset));
    markUnadvised(span.offset, span.length);
    retrackVmaBoundaries(span.offset, span.length, span.offset);
  }

  // ---- THP region bookkeeping --------------------------------------------
  inline void addRegionUse(const Span &span, int sign) {
    size_t off = span.offset, left = span.length;
    while (left > 0) {
      const size_t r = off / kRegionPages;
      const size_t n = std::min(left, (r + 1) * kRegionPages - off);
      _regionUsed[r] = static_cast<uint16_t>(_regionUsed[r] + sign * static_cast<int>(n));
      if (sign > 0)
        _regionFlags[r] |= kRegionTouched;
      off += n;
      left -= n;
    }
  }
  // a page in these regions was punched or remapped: the kernel splits the huge page
  inline void markRegionsSplit(size_t offset, size_t length) {
    for (size_t r = offset / kRegionPages; r <= (offset + length - 1) / kRegionPages; r++)
      _regionFlags[r] |= kRegionSplit;
  }

  // --- VMA tracking ---------------------------------------------------
  //
  // The arena is one MAP_SHARED mapping of the memfd; the kernel splits it
  // into a new VMA wherever consecutive virtual pages stop mapping
  // consecutive file pages (and merges VMAs again when they line up).  We
  // keep one bit per arena page: set if a VMA starts there.  Arena VMAs =
  // 1 + boundaries.
  //
  // A span is always mapped as a unit onto consecutive file pages, so when
  // span [a, a+n) is (re)mapped only the boundaries at a and a+n can change.
  // Page a-1 is the *last* page of whatever span precedes ours and a+n the
  // *first* page of the next, so their file pages follow from their owning
  // miniheap's physical span.  If a neighbor is meshed but its owner is gone
  // (freed, waiting in _toReset), count a boundary: the estimate may run
  // high until that span is reset, never low.

  // file page mapped at arena page `page`, which is the last (isLast) or
  // first page of its span; false if unknown
  bool neighborFilePage(size_t page, bool isLast, size_t &filePage) const {
    if (!_meshedBitmap.isSet(page)) {
      filePage = page;  // identity
      return true;
    }
    auto mh = reinterpret_cast<const MiniHeap<PageSize> *>(miniheapForArenaOffset(page));
    if (mh == nullptr) {
      return false;
    }
    const Span phys = mh->span();
    filePage = phys.offset + (isLast ? phys.length - 1 : 0);
    return true;
  }

  inline void setVmaBoundary(size_t page, bool boundary) {
    if (boundary) {
      if (!_vmaBoundaries.isSet(page)) {
        _vmaBoundaries.tryToSet(page);
        _vmaBoundaryCount++;
      }
    } else if (_vmaBoundaries.isSet(page)) {
      _vmaBoundaries.unset(page);
      _vmaBoundaryCount--;
    }
  }

  inline void markUnadvised(size_t start, size_t length) {
    if (!_advised)
      return;
    for (size_t i = 0; i < length; i++)
      _unadvised.tryToSet(start + i);
  }
  // do pages p-1 and p differ in MADV_HUGEPAGE (and so can't share a VMA)?
  inline bool adviceChangesAt(size_t page) const {
    return _unadvised.isSet(page - 1) != _unadvised.isSet(page);
  }

  // span [start, start+length) now maps file pages [filePage, filePage+length)
  void retrackVmaBoundaries(size_t start, size_t length, size_t filePage) {
    constexpr size_t arenaPages = kArenaSize / PageSize;
    for (size_t i = 1; i < length; i++) {
      setVmaBoundary(start + i, adviceChangesAt(start + i));
    }
    size_t neighbor = 0;
    if (start > 0) {
      const bool known = neighborFilePage(start - 1, true, neighbor);
      setVmaBoundary(start, !known || neighbor + 1 != filePage || adviceChangesAt(start));
    }
    const size_t end = start + length;
    if (end < arenaPages) {
      const bool known = neighborFilePage(end, false, neighbor);
      setVmaBoundary(end, !known || neighbor != filePage + length || adviceChangesAt(end));
    }
  }

  inline bool pastDeadline(uint64_t deadlineNs) const {
    return deadlineNs != 0 && static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                                        std::chrono::steady_clock::now().time_since_epoch())
                                                        .count()) >= deadlineNs;
  }

  inline uint64_t scavengeDeadlineNs() const {
    if (_scavengeBudgetNs == 0) {
      return 0;
    }
    return static_cast<uint64_t>(
               std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                   .count()) +
           _scavengeBudgetNs;
  }

  void prepareForFork();
  void afterForkParent();
  void afterForkChild();

  void *_arenaBegin{nullptr};
  atomic<MiniHeapID> *_mhIndex{nullptr};

protected:
  CheapHeap<MiniHeapSizeFor<PageSize>(), kArenaSize / PageSize> _mhAllocator{};
  MWC _fastPrng;

private:
  Offset _end{};  // in pages

  // spans that had been meshed, have been freed, and need to be reset
  // to identity mappings in the page tables.
  internal::vector<Span> _toReset;

  internal::vector<Span> _clean[kThpZones][kSpanClassCount];
  internal::vector<Span> _dirty[kThpZones][kSpanClassCount];

  // THP mode (MESH_THP=1): the arena is 2 MiB aligned and MADV_HUGEPAGE, and
  // the kernel backs each 2 MiB region with a huge page while no page of it
  // has been punched or remapped.  Regions are owned by one zone each.
  static constexpr size_t kRegionPages = kThpRegionBytes / PageSize;
  static constexpr size_t kRegions = kArenaSize / kThpRegionBytes;
  bool _thp{false};
  bool _advised{false};  // see hugePagesAdvised
  double _thpProtect{kThpProtectDefault};
  // per 2 MiB region (mmap'd: zeroed, touched only as the arena grows)
  uint8_t *_regionZone{reinterpret_cast<uint8_t *>(OneWayMmapHeap().malloc(kRegions))};
  // pages of live (or meshed-away) spans
  uint16_t *_regionUsed{reinterpret_cast<uint16_t *>(OneWayMmapHeap().malloc(kRegions * sizeof(uint16_t)))};
  // kRegionTouched | kRegionSplit
  uint8_t *_regionFlags{reinterpret_cast<uint8_t *>(OneWayMmapHeap().malloc(kRegions))};
  static constexpr uint8_t kRegionTouched = 1, kRegionSplit = 2;

  size_t _dirtyPageCount{0};

  internal::RelaxedBitmap _meshedBitmap{
      kArenaSize / PageSize,
      reinterpret_cast<char *>(OneWayMmapHeap().malloc(bitmap::representationSize(kArenaSize / PageSize))), false};
  size_t _meshedPageCount{0};
  size_t _meshedPageCountHWM{0};
  size_t _rssKbAtHWM{0};
  size_t _maxMeshCount{kDefaultMaxMeshCount};

  // VMA tracking (see retrackVmaBoundaries) and the map-count cap
  internal::RelaxedBitmap _vmaBoundaries{
      kArenaSize / PageSize,
      reinterpret_cast<char *>(OneWayMmapHeap().malloc(bitmap::representationSize(kArenaSize / PageSize))), false};
  pid_t _pid{getpid()};
  size_t _vmaBoundaryCount{0};
  // page sources and releases (MALLOCSTATS)
  size_t _pagesFromDirty{0};
  size_t _pagesFromClean{0};
  size_t _pagesReleased{0};
  size_t _largeLivePages{0};
  time::time_point _lastLargeAlloc{};
  bool _warmHeld{false};  // warm spans were kept by a scavenge
  // THP mode: pages remapped (meshed, or reset to identity) at some point.
  // A MAP_FIXED remap makes a fresh VMA without MADV_HUGEPAGE; we leave it
  // that way, so the kernel never collapses (and refills) memory meshing
  // released.  Its flags differ from advised neighbors, so the kernel can't
  // merge them: a VMA boundary.
  internal::RelaxedBitmap _unadvised{
      kArenaSize / PageSize,
      reinterpret_cast<char *>(OneWayMmapHeap().malloc(bitmap::representationSize(kArenaSize / PageSize))), false};
  size_t _maxMapCount{0};  // 0: not on Linux / unknown -> page-based cap
  size_t _mapCountReserve{0};

  uint64_t _scavengeBudgetNs{0};
  bool _inMeshPass{false};
  time::time_point _lastFreeScavenge{};

  int _fd;
  int _forkPipe[2]{-1, -1};  // used for signaling during fork
  WriteBarrier _barrier{};
  char *_spanDir{nullptr};
};

// Implementation

template <size_t PageSize>
MeshableArena<PageSize>::MeshableArena() : SuperHeap(), _fastPrng(internal::seed(), internal::seed()) {
  d_assert(getArenaInstance<PageSize>() == nullptr);
  getArenaInstance<PageSize>() = this;

  int fd = -1;
  if (kMeshingEnabled) {
    fd = openSpanFile(kArenaSize);
    if (fd < 0) {
      debug("mesh: opening arena file failed.\n");
      abort();
    }
  }
  _fd = fd;

#ifdef __APPLE__
  if (kMeshingEnabled) {
    debug("mesh: using file-backed memory for arena (macOS) - enables F_PUNCHHOLE\n");
  }
  _arenaBegin = SuperHeap::map(kArenaSize, kMapShared, fd);
#else
  {
    // 2 MiB aligned, so each 2 MiB region of the arena can be one huge page
    // (and file offsets line up with virtual addresses)
    const int flags = kMapShared;
    void *reserve =
        mmap(nullptr, kArenaSize + kThpRegionBytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    hard_assert(reserve != MAP_FAILED);
    const uintptr_t aligned =
        (reinterpret_cast<uintptr_t>(reserve) + kThpRegionBytes - 1) & ~(uintptr_t)(kThpRegionBytes - 1);
    _arenaBegin =
        mmap(reinterpret_cast<void *>(aligned), kArenaSize, HL_MMAP_PROTECTION_MASK, flags | MAP_FIXED, fd, 0);
    hard_assert(_arenaBegin != MAP_FAILED);
    // return the unused ends of the reservation
    const size_t head = aligned - reinterpret_cast<uintptr_t>(reserve);
    if (head > 0)
      munmap(reserve, head);
    if (kThpRegionBytes - head > 0)
      munmap(reinterpret_cast<char *>(aligned) + kArenaSize, kThpRegionBytes - head);
  }
  if (kMeshingEnabled) {
    // MESH_THP=1 forces THP mode on, MESH_THP=0 off; by default it is on
    // when the kernel will give a madvised memfd huge pages
    if (const char *thp = getenv("MESH_THP")) {
      _thp = strcmp(thp, "1") == 0;
    } else {
      _thp = kernelShmemThpAvailable();
    }
    if (const char *prot = getenv("MESH_THP_PROTECT")) {
      _thpProtect = strtod(prot, nullptr);
    }
    if (_thp) {
      adviseHugePages();
    }
  }
#endif

  _mhIndex = reinterpret_cast<atomic<MiniHeapID> *>(SuperHeap::malloc(indexSize()));

  hard_assert(_arenaBegin != nullptr);
  hard_assert(_mhIndex != nullptr);

  if (kMeshingEnabled) {
    _barrier.init();
  }

  if (kAdviseDump) {
    madvise(_arenaBegin, kArenaSize, MADV_DONTDUMP);
  }

  atexit(staticAtExit);
#ifndef __APPLE__
  // On macOS, fork handling is done via _malloc_fork_prepare/parent/child
  // interposition in mac_wrapper.cc. Registering pthread_atfork here too
  // causes a deadlock: pthread_atfork handlers run first (locking mutexes),
  // then _malloc_fork_prepare tries to lock the same mutexes again.
  pthread_atfork(staticPrepareForFork, staticAfterForkParent, staticAfterForkChild);
#endif
}

template <size_t PageSize>
char *MeshableArena<PageSize>::openSpanDir(int pid) {
  constexpr size_t buf_len = 128;

  for (auto tmpDir : TMP_DIRS) {
    for (size_t i = 0; i < 1024; i++) {
      char buf[buf_len];
      memset(buf, 0, buf_len);

      char *next = buf;
      hard_assert(strlen(tmpDir) < buf_len);
      next = strcat(next, tmpDir);
      next = strcat(next, "/alloc-mesh-");
      next = uintToStr(next, pid);
      next = strcat(next, ".");
      next = uintToStr(next, i);

      hard_assert(reinterpret_cast<uintptr_t>(next) <= reinterpret_cast<uintptr_t>(buf) + buf_len);

      int result = mkdir(buf, 0755);
      if (result != 0) {
        if (errno == EEXIST) {
          continue;
        } else {
          break;
        }
      }

      char *spanDir = reinterpret_cast<char *>(internal::Heap().malloc(strlen(buf) + 1));
      strcpy(spanDir, buf);
      return spanDir;
    }
  }

  return nullptr;
}

template <size_t PageSize>
void MeshableArena<PageSize>::expandArena(size_t minPagesAdded, int zone) {
  // whole 2 MiB regions, so each region belongs to one zone
  size_t pageCount = std::max(minPagesAdded, kMinArenaExpansion);
  pageCount = (pageCount + kRegionPages - 1) / kRegionPages * kRegionPages;

  Span expansion(_end, pageCount);
  _end += pageCount;

  const size_t maxPages = kArenaSize >> kPageShift;
  if (unlikely(_end >= maxPages)) {
    debug("Mesh: arena exhausted: current arena size is %.1f GB; recompile with larger arena size.",
          kArenaSize / 1024.0 / 1024.0 / 1024.0);
    abort();
  }

  for (size_t r = expansion.offset / kRegionPages; r < _end / kRegionPages; r++)
    _regionZone[r] = static_cast<uint8_t>(zone);
  _clean[zone][expansion.spanClass()].push_back(expansion);
}

template <size_t PageSize>
bool MeshableArena<PageSize>::hasRoomFor(size_t pageCount, size_t pageAlignment, int zone) const {
  constexpr size_t maxPages = kArenaSize / PageSize;
  if (pageCount >= maxPages || pageAlignment >= maxPages) {
    return false;
  }

  // Mirrors reservePages: an aligned request may first take pageCount pages,
  // find them misaligned, and then need a second, larger span.
  const size_t alignedPages = pageAlignment > 1 ? pageCount + 2 * pageAlignment : 0;

  // the pages expandArena would add
  auto expansion = [](size_t pages) {
    return (std::max(pages, kMinArenaExpansion) + kRegionPages - 1) / kRegionPages * kRegionPages;
  };
  const size_t expandedPages = expansion(pageCount) + (alignedPages > 0 ? expansion(alignedPages) : 0);
  if (_end + expandedPages < maxPages) {
    return true;
  }

  // The arena cannot grow enough, but a free span may be large enough.
  const size_t needed = pageCount + alignedPages;
  bool found = false;
  auto check = [&](const Span &span) { found = found || span.length >= needed; };
  zone = _thp ? zone : 0;
  forEachFree(_dirty[zone], check);
  forEachFree(_clean[zone], check);
  return found;
}

template <size_t PageSize>
bool MeshableArena<PageSize>::findPagesInner(internal::vector<Span> freeSpans[kSpanClassCount], const size_t i,
                                             const size_t pageCount, Span &result) {
  internal::vector<Span> &spanList = freeSpans[i];
  if (spanList.empty())
    return false;

  size_t oldLen = spanList.size();

  if (i == kSpanClassCount - 1) {
    // the last bin holds every large span: best fit (the smallest that fits),
    // so big free spans stay available for big requests
    size_t best = spanList.size();
    for (size_t j = 0; j < spanList.size(); j++) {
      if (spanList[j].length >= pageCount && (best == spanList.size() || spanList[j].length < spanList[best].length)) {
        best = j;
        if (spanList[j].length == pageCount) {
          break;
        }
      }
    }
    if (best == spanList.size()) {
      return false;
    }
    std::swap(spanList[best], spanList.back());
  }

  Span span = spanList.back();
  spanList.pop_back();

#ifndef NDEBUG
  d_assert_msg(oldLen == spanList.size() + 1, "pageCount:%zu,%zu -- %zu/%zu", pageCount, i, oldLen, spanList.size());
  for (size_t j = 0; j < spanList.size(); j++) {
    d_assert(spanList[j] != span);
  }
#endif

  d_assert(span.length >= i + 1);
  d_assert(span.length >= pageCount);

  Span rest = span.splitAfter(pageCount);
  if (!rest.empty()) {
    freeSpans[rest.spanClass()].push_back(rest);
  }
  d_assert(span.length == pageCount);

  result = span;
  return true;
}

template <size_t PageSize>
bool MeshableArena<PageSize>::findPages(const size_t pageCount, Span &result, internal::PageType &type, int zone) {
  for (size_t i = Span(0, pageCount).spanClass(); i < kSpanClassCount; i++) {
    if (findPagesInner(_dirty[zone], i, pageCount, result)) {
      type = internal::PageType::Dirty;
      return true;
    }
  }

  for (size_t i = Span(0, pageCount).spanClass(); i < kSpanClassCount; i++) {
    if (findPagesInner(_clean[zone], i, pageCount, result)) {
      type = internal::PageType::Clean;
      return true;
    }
  }

  return false;
}

template <size_t PageSize>
Span MeshableArena<PageSize>::reservePages(const size_t pageCount, const size_t pageAlignment, int zone) {
  d_assert(pageCount >= 1);

  internal::PageType flags(internal::PageType::Unknown);
  Span result(0, 0);
  auto ok = findPages(pageCount, result, flags, zone);
  if (!ok) {
    expandArena(pageCount, zone);
    ok = findPages(pageCount, result, flags, zone);
    hard_assert(ok);
  }

  d_assert(!result.empty());
  d_assert(flags != internal::PageType::Unknown);
  // reused (already resident) vs clean (faults on first touch)
  if (flags == internal::PageType::Dirty) {
    _pagesFromDirty += result.length;
  } else {
    _pagesFromClean += result.length;
  }

  if (unlikely(pageAlignment > 1 && ((ptrvalFromOffset(result.offset) >> kPageShift) % pageAlignment != 0))) {
    freeSpan(result, flags);
    result = reservePages(pageCount + 2 * pageAlignment, 1, zone);

    const size_t alignment = pageAlignment << kPageShift;
    const uintptr_t alignedPtr = (ptrvalFromOffset(result.offset) + alignment - 1) & ~(alignment - 1);
    const auto alignedOff = offsetFor(reinterpret_cast<void *>(alignedPtr));
    d_assert(alignedOff >= result.offset);
    d_assert(alignedOff < result.offset + result.length);
    const auto unwantedPageCount = alignedOff - result.offset;
    auto alignedResult = result.splitAfter(unwantedPageCount);
    d_assert(alignedResult.offset == alignedOff);
    freeSpan(result, flags);
    const auto excess = alignedResult.splitAfter(pageCount);
    freeSpan(excess, flags);
    result = alignedResult;
  }

  return result;
}

template <size_t PageSize>
internal::RelaxedBitmap MeshableArena<PageSize>::allocatedBitmap(bool includeDirty) const {
  internal::RelaxedBitmap bitmap(_end);

  bitmap.setAll(_end);

  auto unmarkPages = [&](const Span &span) {
    for (size_t k = 0; k < span.length; k++) {
#ifndef NDEBUG
      if (!bitmap.isSet(span.offset + k)) {
        debug("arena: bit %zu already unset 1 (%zu/%zu)\n", k, span.offset, span.length);
      }
#endif
      bitmap.unset(span.offset + k);
    }
  };

  for (int z = 0; z < kThpZones; z++) {
    if (includeDirty)
      forEachFree(_dirty[z], unmarkPages);
    forEachFree(_clean[z], unmarkPages);
  }

  return bitmap;
}

template <size_t PageSize>
char *MeshableArena<PageSize>::pageAlloc(Span &result, size_t pageCount, size_t pageAlignment, int zone) {
  if (pageCount == 0) {
    return nullptr;
  }

  d_assert(_arenaBegin != nullptr);

  d_assert(pageCount >= 1);
  d_assert(pageCount < std::numeric_limits<Length>::max());

  auto span = reservePages(pageCount, pageAlignment, _thp ? zone : 0);
  d_assert(isAligned(span, pageAlignment));
  addRegionUse(span, +1);

  d_assert(contains(ptrFromOffset(span.offset)));
#ifndef NDEBUG
  if (_mhIndex[span.offset].load().hasValue()) {
    mesh::debug("----\n");
    void *mh_void = miniheapForArenaOffset(span.offset);
    reinterpret_cast<MiniHeap<PageSize> *>(mh_void)->dumpDebug();
  }
#endif

  char *ptr = reinterpret_cast<char *>(ptrFromOffset(span.offset));

  if (kAdviseDump) {
    madvise(ptr, pageCount << kPageShift, MADV_DODUMP);
  }

  result = span;
  return ptr;
}

template <size_t PageSize>
void MeshableArena<PageSize>::free(void *ptr, size_t sz, internal::PageType type) {
  if (unlikely(!contains(ptr))) {
    debug("invalid free of %p/%zu", ptr, sz);
    return;
  }
  d_assert(sz > 0);

  d_assert((sz >> kPageShift) > 0);
  d_assert((sz & (PageSize - 1)) == 0);

  const Span span(offsetFor(ptr), sz >> kPageShift);
  freeSpan(span, type);
}

template <size_t PageSize>
void MeshableArena<PageSize>::partialScavenge() {
  // release dirty spans until the scavenge budget runs out; the rest stay
  // dirty for the next call.  Up to kLargeWarmPages of the newest large spans
  // stay resident: a warm pool, so large allocations reuse memory instead of
  // faulting fresh pages in (and releasing them again) on every cycle.
  const uint64_t deadline = scavengeDeadlineNs();
  size_t keptPages = 0;
  bool overBudget = false;
  size_t warm = warmActive() ? largeWarmPages() : 0;
  for (int z = 0; z < kThpZones; z++) {
    for (size_t i = 0; i < kSpanClassCount; i++) {
      internal::vector<Span> kept{};
      auto &bin = _dirty[z][i];
      for (size_t jj = bin.size(); jj > 0; jj--) {
        const size_t j = jj - 1;
        const Span span = bin[j];
        const bool keepWarmSpan = i == kSpanClassCount - 1 && span.length <= warm;
        // once over budget keep everything else; check the clock every 16 spans
        if (!overBudget && (j & 15) == 0 && pastDeadline(deadline)) {
          overBudget = true;
        }
        if (keepWarmSpan || overBudget) {
          if (keepWarmSpan) {
            warm -= span.length;
            _warmHeld = true;
          }
          kept.push_back(span);
          keptPages += span.length;
          continue;
        }
        auto ptr = ptrFromOffset(span.offset);
        auto sz = span.byteLength();
        madvise(ptr, sz, MADV_DONTNEED);
        freePhys(ptr, sz);
        _clean[z][span.spanClass()].push_back(span);
      }
      std::reverse(kept.begin(), kept.end());
      bin = std::move(kept);
    }
  }

  _dirtyPageCount = keptPages;
}

template <size_t PageSize>
void MeshableArena<PageSize>::scavenge(bool force, bool keepWarm) {
  const size_t minDirtyPageThreshold = (kMinDirtyPageThreshold * kPageSize4K) / PageSize;

  if (!force && _dirtyPageCount < minDirtyPageThreshold) {
    return;
  }

  auto bitmap = allocatedBitmap(false);
  bitmap.invert();

  auto markPages = [&](const Span &span) {
    for (size_t k = 0; k < span.length; k++) {
#ifndef NDEBUG
      if (bitmap.isSet(span.offset + k)) {
        debug("arena: bit %zu already set (%zu/%zu) %zu\n", k, span.offset, span.length, bitmap.bitCount());
      }
#endif
      bitmap.tryToSet(span.offset + k);
    }
  };

  // Bounded by the scavenge budget (as is releasing dirty spans below).
  // Spans left in _toReset or _dirty are treated as allocated by the bitmap
  // above, so they stay off the clean lists until a later scavenge.
  const uint64_t deadline = scavengeDeadlineNs();

  internal::vector<Span> notReset{};
  for (size_t j = 0; j < _toReset.size(); j++) {
    const Span span = _toReset[j];
    if (!notReset.empty() || ((j & 15) == 0 && pastDeadline(deadline))) {
      notReset.push_back(span);
      continue;
    }
    untrackMeshed(span);
    markPages(span);
    resetSpanMapping(span);
  }
  _toReset = std::move(notReset);

  _meshedPageCount = _meshedBitmap.inUseCount();
  if (_meshedPageCount > _meshedPageCountHWM) {
    _meshedPageCountHWM = _meshedPageCount;
  }

  size_t keptPages = 0;
  bool overBudget = false;
  size_t warm = keepWarm && warmActive() ? largeWarmPages() : 0;
  for (int z = 0; z < kThpZones; z++) {
    for (size_t i = 0; i < kSpanClassCount; i++) {
      internal::vector<Span> kept{};
      auto &bin = _dirty[z][i];
      // newest first (the end of the bin), so the warm pool keeps recent spans
      for (size_t jj = bin.size(); jj > 0; jj--) {
        const size_t j = jj - 1;
        const Span span = bin[j];
        const bool keepWarmSpan = i == kSpanClassCount - 1 && span.length <= warm;
        if (!overBudget && (j & 15) == 0 && pastDeadline(deadline)) {
          overBudget = true;  // once over budget keep everything else
        }
        if (keepWarmSpan || overBudget) {
          if (keepWarmSpan) {
            warm -= span.length;
            _warmHeld = true;
          }
          kept.push_back(span);
          keptPages += span.length;
          continue;
        }
        auto ptr = ptrFromOffset(span.offset);
        auto sz = span.byteLength();
        madvise(ptr, sz, MADV_DONTNEED);
        freePhys(ptr, sz);
        markPages(span);
      }
      std::reverse(kept.begin(), kept.end());
      bin = std::move(kept);
    }
  }

  _dirtyPageCount = keptPages;

  for (int z = 0; z < kThpZones; z++) {
    for (size_t i = 0; i < kSpanClassCount; i++) {
      _clean[z][i] = internal::vector<Span>{};
    }
  }

  // rebuild the clean lists from the free pages; a free run never crosses
  // from one zone's region into another's
  Span current(0, 0);
  for (auto const &i : bitmap) {
    if (i == current.offset + current.length && zoneOf(i) == zoneOf(current.offset)) {
      current.length++;
      continue;
    }

    if (!current.empty()) {
      _clean[zoneOf(current.offset)][current.spanClass()].push_back(current);
    }

    current = Span(i, 1);
  }

  if (!current.empty()) {
    _clean[zoneOf(current.offset)][current.spanClass()].push_back(current);
  }
#ifndef NDEBUG
  // spans the budget left dirty are still off the clean lists, so compare
  // with dirty spans counted as allocated -- as `bitmap` above treats them
  auto newBitmap = allocatedBitmap(false);
  newBitmap.invert();

  const size_t *bits1 = bitmap.bits();
  const size_t *bits2 = newBitmap.bits();
  for (size_t i = 0; i < bitmap.byteCount() / sizeof(size_t); i++) {
    if (bits1[i] != bits2[i]) {
      debug("bitmaps don't match %zu:\n", i);
      hard_assert(false);
    }
  }
#endif
}

template <size_t PageSize>
void MeshableArena<PageSize>::freePhys(void *ptr, size_t sz) {
  d_assert(contains(ptr));
  d_assert(sz > 0);
  _pagesReleased += sz >> kPageShift;
  markRegionsSplit(offsetFor(ptr), sz >> kPageShift);

  d_assert(sz / CPUInfo::PageSize > 0);
  d_assert(sz % CPUInfo::PageSize == 0);

  if (!kMeshingEnabled) {
    return;
  }

  if (_fd == -1) {
    return;
  }

  const off_t off = reinterpret_cast<char *>(ptr) - reinterpret_cast<char *>(_arenaBegin);

#ifdef __FreeBSD__
#if __FreeBSD_version >= 1400000
  struct spacectl_range range = {off, static_cast<off_t>(sz)};
  int result = fspacectl(_fd, SPACECTL_DEALLOC, &range, 0, NULL);
  d_assert_msg(result == 0, "fspacectl(fd %d): %d errno %d (%s)\n", _fd, result, errno, strerror(errno));
#else
#warning "space deallocation unsupported on FreeBSD < 14"
#endif
#elif defined(__APPLE__)
  fpunchhole_t punch;
  memset(&punch, 0, sizeof(punch));
  punch.fp_offset = off;
  punch.fp_length = sz;

  int result = fcntl(_fd, F_PUNCHHOLE, &punch);
  if (result != 0) {
    debug("F_PUNCHHOLE failed (fd %d, off %lld, sz %zu): errno %d (%s)\n", _fd, (long long)off, sz, errno,
          strerror(errno));
  }
#else
  int result = fallocate(_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, off, sz);
  d_assert_msg(result == 0, "fallocate(fd %d): %d errno %d (%s)\n", _fd, result, errno, strerror(errno));
#endif
}

template <size_t PageSize>
void MeshableArena<PageSize>::beginMesh(void *keep, void *remove, size_t sz) {
  _barrier.arm(remove, sz);
}

template <size_t PageSize>
void MeshableArena<PageSize>::finalizeMesh(void *keep, void *remove, size_t sz) {
  const auto keepOff = offsetFor(keep);
  const auto removeOff = offsetFor(remove);

  const size_t pageCount = sz >> kPageShift;

  const MiniHeapID keepID = _mhIndex[keepOff].load(std::memory_order_acquire);
  for (size_t i = 0; i < pageCount; i++) {
    setIndex(removeOff + i, keepID);
  }

  hard_assert(pageCount < std::numeric_limits<Length>::max());
  const Span removedSpan{removeOff, static_cast<Length>(pageCount)};
  trackMeshed(removedSpan);

  hard_assert(_fd >= 0);
  void *ptr = mmap(remove, sz, HL_MMAP_PROTECTION_MASK, kMapShared | MAP_FIXED, _fd,
                   internal::pageOffsetToFileOffset<PageSize>(keepOff));
  hard_assert_msg(ptr != MAP_FAILED, "mesh remap failed: %d", errno);
  markUnadvised(removeOff, pageCount);
  retrackVmaBoundaries(removeOff, pageCount, keepOff);
  markRegionsSplit(removeOff, pageCount);  // remapped: the kernel splits its huge page

  // writers blocked by beginMesh retry against the new mapping
  _barrier.commit(remove, sz);
}

template <size_t PageSize>
int MeshableArena<PageSize>::openShmSpanFile(size_t sz) {
  constexpr size_t buf_len = 64;
  char buf[buf_len];
  memset(buf, 0, buf_len);

  _spanDir = openSpanDir(getpid());
  d_assert(_spanDir != nullptr);

  char *next = strcat(buf, _spanDir);
  strcat(next, "/XXXXXX");

  int fd = mkstemp(buf);
  if (fd < 0) {
    debug("mkstemp: %d (%s)\n", errno, strerror(errno));
    abort();
  }

  int err = unlink(buf);
  if (err != 0) {
    debug("unlink: %d\n", errno);
    abort();
  }

  err = ftruncate(fd, sz);
  if (err != 0) {
    debug("ftruncate: %d\n", errno);
    abort();
  }

  err = fcntl(fd, F_SETFD, FD_CLOEXEC);
  if (err != 0) {
    debug("fcntl: %d\n", errno);
    abort();
  }

  return fd;
}

#ifdef USE_MEMFD
template <size_t PageSize>
int MeshableArena<PageSize>::openSpanFile(size_t sz) {
  errno = 0;
  int fd = sys_memfd_create("mesh_arena", MFD_CLOEXEC);

  if (fd < 0) {
    return openShmSpanFile(sz);
  }

  int err = ftruncate(fd, sz);
  if (err != 0) {
    debug("ftruncate: %d\n", errno);
    abort();
  }

  return fd;
}
#else
template <size_t PageSize>
int MeshableArena<PageSize>::openSpanFile(size_t sz) {
  return openShmSpanFile(sz);
}
#endif  // USE_MEMFD

template <size_t PageSize>
void MeshableArena<PageSize>::staticAtExit() {
  d_assert(getArenaInstance<PageSize>() != nullptr);
  if (getArenaInstance<PageSize>() != nullptr)
    reinterpret_cast<MeshableArena<PageSize> *>(getArenaInstance<PageSize>())->exit();
}

template <size_t PageSize>
void MeshableArena<PageSize>::staticPrepareForFork() {
  d_assert(getArenaInstance<PageSize>() != nullptr);
  reinterpret_cast<MeshableArena<PageSize> *>(getArenaInstance<PageSize>())->prepareForFork();
}

template <size_t PageSize>
void MeshableArena<PageSize>::staticAfterForkParent() {
  d_assert(getArenaInstance<PageSize>() != nullptr);
  reinterpret_cast<MeshableArena<PageSize> *>(getArenaInstance<PageSize>())->afterForkParent();
}

template <size_t PageSize>
void MeshableArena<PageSize>::staticAfterForkChild() {
  d_assert(getArenaInstance<PageSize>() != nullptr);
  reinterpret_cast<MeshableArena<PageSize> *>(getArenaInstance<PageSize>())->afterForkChild();
}

}  // namespace mesh

#endif  // MESH_MESHABLE_ARENA_H
