// -*- mode: c++; c-basic-offset: 2; indent-tabs-mode: nil -*-
// Copyright 2019 The Mesh Authors. All rights reserved.
// Use of this source code is governed by the Apache License,
// Version 2.0, that can be found in the LICENSE file.

#pragma once
#ifndef MESH_GLOBAL_HEAP_H
#define MESH_GLOBAL_HEAP_H

#include <cerrno>
#include <algorithm>
#include <array>
#include <mutex>

#include "internal.h"
#include "meshable_arena.h"
#include "mini_heap.h"

#include "heaplayers.h"

using namespace HL;

namespace mesh {

// Cache-line-padded atomic MiniHeapID to avoid false sharing in _pendingPartialHead array.
// Without padding, multiple size classes share the same cache line, causing severe
// contention when multiple threads perform lock-free operations on different size classes.
struct alignas(CACHELINE_SIZE) CachelinePaddedAtomicMiniHeapID {
  std::atomic<MiniHeapID> head{};
};
static_assert(sizeof(CachelinePaddedAtomicMiniHeapID) == CACHELINE_SIZE,
              "CachelinePaddedAtomicMiniHeapID must be exactly one cache line");
static_assert(alignof(CachelinePaddedAtomicMiniHeapID) == CACHELINE_SIZE,
              "CachelinePaddedAtomicMiniHeapID must be cache-line aligned");

class EpochLock {
private:
  DISALLOW_COPY_AND_ASSIGN(EpochLock);

public:
  EpochLock() {
  }

  inline size_t ATTRIBUTE_ALWAYS_INLINE current() const noexcept {
    // Acquire ordering: if we read a value stored with release, we see all
    // operations that happened-before that store. This ensures readers see
    // all meshing work that completed before the epoch was updated.
    return _epoch.load(std::memory_order_acquire);
  }

  inline size_t ATTRIBUTE_ALWAYS_INLINE isSame(size_t startEpoch) const noexcept {
    return current() == startEpoch;
  }

  inline void ATTRIBUTE_ALWAYS_INLINE lock() noexcept {
    // Release ordering: all subsequent meshing operations will be ordered
    // after this store. Readers with acquire loads will see this update.
    // The old value is only used for assertion, so relaxed read is fine.
    const auto old = _epoch.fetch_add(1, std::memory_order_release);
    hard_assert(old % 2 == 0);
  }

  inline void ATTRIBUTE_ALWAYS_INLINE unlock() noexcept {
    // Release ordering: all prior meshing operations are ordered before this
    // store. Readers with acquire loads will see all meshing work completed.
#ifndef NDEBUG
    const auto old = _epoch.fetch_add(1, std::memory_order_release);
    d_assert(old % 2 == 1);
#else
    _epoch.fetch_add(1, std::memory_order_release);
#endif
  }

private:
  atomic_size_t _epoch{0};
};

class GlobalHeapStats {
public:
  atomic_size_t meshCount;
  size_t mhFreeCount;
  size_t mhAllocCount;
  size_t mhHighWaterMark;
  // mesh passes (meshAllSizeClassesLocked calls): each holds every heap
  // lock, so its duration is a pause for any thread that allocates or frees
  atomic_size_t meshPassCount;
  atomic_size_t meshPassesBackground;  // passes run by the background mesher
  atomic_size_t mhReclaimed;           // spans re-attached by their last owner on free
  atomic_size_t meshPassTotalNs;
  atomic_size_t meshPassMaxNs;
  // meshable pairs skipped because a span's occupancy was still changing
  atomic_size_t meshPairsDeferred;
  // THP mode: meshable pairs skipped because both sides would split an
  // intact, dense huge page
  atomic_size_t meshPairsProtected;
};

template <size_t PageSize>
class GlobalHeap : public MeshableArena<PageSize> {
private:
  DISALLOW_COPY_AND_ASSIGN(GlobalHeap);
  typedef MeshableArena<PageSize> Super;

public:
  enum { Alignment = 16 };

  static_assert(HL::gcd<MmapHeap::Alignment, Alignment>::value == Alignment,
                "expected MmapHeap to have 16-byte alignment");
  using MiniHeapT = MiniHeap<PageSize>;
  using MiniHeapListEntryT = MiniHeapListEntry<PageSize>;

  // RAII guard to acquire all locks in consistent order (for meshing)
  class AllLocksGuard {
  private:
    DISALLOW_COPY_AND_ASSIGN(AllLocksGuard);
    std::array<mutex, kNumBins> &_locks;
    mutex &_largeLock;
    mutex &_arenaLockRef;

  public:
    AllLocksGuard(std::array<mutex, kNumBins> &locks, mutex &largeLock, mutex &arenaLockRef)
        : _locks(locks), _largeLock(largeLock), _arenaLockRef(arenaLockRef) {
      // Lock ordering: size-classes[0..N-1] -> large -> arena
      // This allows the fast path (reusing miniheaps) to only acquire size-class lock,
      // then optionally acquire arena lock later if new allocation is needed.
      for (size_t i = 0; i < kNumBins; i++) {
        _locks[i].lock();
      }
      _largeLock.lock();
      _arenaLockRef.lock();
    }

    ~AllLocksGuard() {
      // Release in reverse order
      _arenaLockRef.unlock();
      _largeLock.unlock();
      for (size_t i = kNumBins; i > 0; i--) {
        _locks[i - 1].unlock();
      }
    }
  };

  GlobalHeap() : Super(), _maxObjectSize(SizeMap::ByteSizeForClass(kNumBins - 1)), _lastMesh{time::now()} {
    auto budgetNs = [](const char *env, std::chrono::milliseconds dflt) -> uint64_t {
      const char *s = getenv(env);
      const auto ms = s ? std::chrono::milliseconds{strtoull(s, nullptr, 10)} : dflt;
      return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(ms).count());
    };
    _passBudgetNs = budgetNs("MESH_PASS_BUDGET_MS", kMeshPassBudget);
    if (const char *s = getenv("MESH_MAX_PROBES")) {
      _maxProbes = std::max<size_t>(1, strtoull(s, nullptr, 10));
    }
    if (const char *s = getenv("MESH_CLASS_SLICES")) {
      _classSlices = std::max<size_t>(1, strtoull(s, nullptr, 10));
    }
    // searching in slices: bound each lock hold (merges and probes per slice).
    // One slice per class (the default) keeps the full limits.
    if (_classSlices > 1) {
      _sliceMerges = kSliceMerges;
      _maxClassProbes = kSliceProbes;
    }
    if (const char *s = getenv("MESH_SLICE_MERGES")) {
      _sliceMerges = std::max<size_t>(1, strtoull(s, nullptr, 10));
    }
    if (const char *s = getenv("MESH_MAX_CLASS_PROBES")) {
      _maxClassProbes = std::max<size_t>(1, strtoull(s, nullptr, 10));
    }
    Super::setScavengeBudgetNs(budgetNs("MESH_SCAVENGE_BUDGET_MS", kScavengeBudget));
  }

  inline void dumpStrings() const {
    AllLocksGuard allLocks(_miniheapLocks, _largeAllocLock, _arenaLock);

    mesh::debug("TODO: reimplement printOccupancy\n");
    // for (size_t i = 0; i < kNumBins; i++) {
    //   _littleheaps[i].printOccupancy();
    // }
  }

  inline void flushAllBins() {
    for (size_t sizeClass = 0; sizeClass < kNumBins; sizeClass++) {
      flushBinLocked(sizeClass);
    }
  }

  void scavenge(bool force = false) {
    AllLocksGuard allLocks(_miniheapLocks, _largeAllocLock, _arenaLock);

    Super::scavenge(force);
  }

  void dumpStats(int level, bool beDetailed) const;
  // MALLOCSTATS=2: where the arena's resident memory is (see dumpStats)
  void dumpAccounting() const;

  // must be called with _arenaLock AND appropriate size-class lock held
  inline MiniHeapT *ATTRIBUTE_ALWAYS_INLINE allocMiniheapLocked(int sizeClass, size_t pageCount, size_t objectCount,
                                                                size_t objectSize, size_t pageAlignment = 1) {
    d_assert(0 < pageCount);

    void *buf = this->_mhAllocator.alloc();
    d_assert(buf != nullptr);

    // allocate out of the arena
    Span span{0, 0};
    // THP mode: 512 B+ size classes and large allocations get their own 2 MiB
    // regions (zone 1); they tend to stay dense, so their huge pages stay intact
    const int zone = (sizeClass < 0 || objectSize >= kThpBigClassBytes) ? 1 : 0;
    char *spanBegin = Super::pageAlloc(span, pageCount, pageAlignment, zone);
    d_assert(spanBegin != nullptr);
    d_assert((reinterpret_cast<uintptr_t>(spanBegin) / getPageSize()) % pageAlignment == 0);

    MiniHeapT *mh = new (buf) MiniHeapT(this->arenaBegin(), span, objectCount, objectSize);

    const auto miniheapID = MiniHeapID{this->_mhAllocator.offsetFor(buf)};
    Super::trackMiniHeap(span, miniheapID);
    _lastInUse[miniheapID.value()] = 0;  // a new miniheap has not settled

    // mesh::debug("%p (%u) created!\n", mh, GetMiniHeapID(mh));

    _miniheapCount++;
    _stats.mhAllocCount++;
    const size_t count = _miniheapCount.load(std::memory_order_relaxed);
    _stats.mhHighWaterMark = max(count, _stats.mhHighWaterMark);

    return mh;
  }

  inline void *pageAlignedAlloc(size_t pageAlignment, size_t pageCount) {
    // if given a very large allocation size (e.g. (uint64_t)-8), it is possible
    // the pageCount calculation overflowed.  An allocation that big is impossible
    // to satisfy anyway, so just fail early.
    if (unlikely(pageCount == 0)) {
      errno = ENOMEM;
      return nullptr;
    }

    // Lock ordering: large alloc lock -> arena lock
    lock_guard<mutex> lock(_largeAllocLock);
    lock_guard<mutex> arenaLock(_arenaLock);

    // large allocations are in zone 1; see allocMiniheapLocked
    if (unlikely(!Super::hasRoomFor(pageCount, pageAlignment, 1))) {
      errno = ENOMEM;
      return nullptr;
    }

    const size_t pageSize = getPageSize();
    MiniHeapT *mh = allocMiniheapLocked(-1, pageCount, 1, pageCount * pageSize, pageAlignment);
    Super::noteLargeLive(static_cast<ssize_t>(pageCount));

    d_assert(mh->isLargeAlloc());
    d_assert(mh->spanSize() == pageCount * pageSize);
    // d_assert(mh->objectSize() == pageCount * pageSize);

    void *ptr = mh->mallocAt(this->arenaBegin(), 0);

    return ptr;
  }

  inline MiniHeapListEntryT *freelistFor(uint8_t freelistId, int sizeClass) {
    switch (freelistId) {
    case list::Empty:
      return &_emptyFreelist[sizeClass].first;
    case list::Partial:
      return &_partialFreelist[sizeClass].first;
    case list::Full:
      // Full miniheaps are not on any list (lock-free transition path)
      return nullptr;
    }
    // remaining case is 'attached', for which there is no freelist
    return nullptr;
  }

  // Drain the lock-free pending partial list into the actual partial freelist.
  // Must be called with _miniheapLocks[sizeClass] held.
  inline void drainPendingPartialLocked(int sizeClass) {
    MiniHeapID head = _pendingPartialHead[sizeClass].head.exchange(MiniHeapID{}, std::memory_order_acquire);

    while (head.hasValue() && head != list::Head) {
      MiniHeapT *mh = GetMiniHeap<MiniHeapT>(head);
      // Use dedicated _pendingNext field for pending list traversal.
      // This is separate from _freelist._next to prevent races where a processed
      // miniheap is reallocated, freed, and pushed to a NEW pending list (which
      // would overwrite _freelist._next) while we're still iterating the OLD list.
      MiniHeapID next = mh->pendingNext();

      // Clear the pending link
      mh->setPendingNext(MiniHeapID{});

      // Check current state - inUse may have changed since queuing
      auto inUse = mh->inUseCount();
      auto max = mh->maxCount();

      // IMPORTANT: add() sets freelistId BEFORE we clear pending.
      // This prevents races where another thread could push the same miniheap
      // back to pending between clearing pending and changing freelistId.
      // Once freelistId != Full, trySetPendingFromFull will fail.
      if (inUse == 0) {
        _emptyFreelist[sizeClass].first.add(nullptr, list::Empty, list::Head, mh);
        _emptyFreelist[sizeClass].second++;
      } else if (inUse == max) {
        // Rare: became full again. Keep freelistId=Full, but we MUST clear pending
        // before the loop continues. We set freelistId explicitly to mark the
        // transition complete even though it's already Full.
      } else {
        // Common case: add to partial freelist
        _partialFreelist[sizeClass].first.add(nullptr, list::Partial, list::Head, mh);
        _partialFreelist[sizeClass].second++;
      }

      // Clear pending AFTER freelistId is updated. This closes the race window.
      mh->clearPending();

      head = next;
    }
  }

  // Push a miniheap onto the pending partial list (lock-free).
  // Atomically sets pending flag if Full, then pushes to pending list.
  // FreelisId remains Full until drained. If not Full, this is a no-op.
  inline void tryPushPendingPartial(MiniHeapT *mh, int sizeClass) {
    // Atomically set pending flag if Full
    if (!mh->trySetPendingFromFull()) {
      return;
    }

    // Push onto pending list using dedicated _pendingNext field for linking.
    // This is separate from _freelist._next to prevent races during drain iteration.
    MiniHeapID myId = GetMiniHeapID(mh);
    MiniHeapID oldHead = _pendingPartialHead[sizeClass].head.load(std::memory_order_relaxed);
    do {
      mh->setPendingNext(oldHead);
    } while (!_pendingPartialHead[sizeClass].head.compare_exchange_weak(oldHead, myId, std::memory_order_release,
                                                                        std::memory_order_relaxed));
  }

  // Must call drainPendingPartialLocked before this if not already drained.
  inline bool postFreeLocked(MiniHeapT *mh, int sizeClass, size_t inUse) {
    // its possible we raced between reading isAttached + grabbing a lock.
    // just check here to avoid having to play whack-a-mole at each call site.
    if (mh->isAttached()) {
      return false;
    }

    // If miniheap is pending (on lock-free pending list), don't manipulate it.
    // The drain will handle it on next lock acquisition.
    if (mh->isPending()) {
      return false;
    }

    const auto currFreelistId = mh->freelistId();
    auto currFreelist = freelistFor(currFreelistId, sizeClass);
    const auto max = mh->maxCount();

    std::pair<MiniHeapListEntryT, size_t> *list;
    uint8_t newListId;

    if (inUse == 0) {
      // if the miniheap is already in the right list there is nothing to do
      if (currFreelistId == list::Empty) {
        return false;
      }
      newListId = list::Empty;
      list = &_emptyFreelist[sizeClass];
    } else if (inUse == max || !isBelowPartialThreshold(inUse, max)) {
      // Full or above 80% threshold - not on any list
      if (currFreelistId == list::Full) {
        return false;
      }
      // Remove from current list and set to Full state
      if (currFreelist != nullptr) {
        mh->getFreelist()->remove(currFreelist);
      }
      mh->setFreelistId(list::Full);
      // Clear freelist pointers so they're known to be unlinked
      mh->getFreelist()->setNext(MiniHeapID{});
      mh->getFreelist()->setPrev(MiniHeapID{});
      return false;
    } else {
      if (currFreelistId == list::Partial) {
        return false;
      }
      newListId = list::Partial;
      list = &_partialFreelist[sizeClass];
    }

    // A lock-free free can make a Full span pending at any time, including since
    // the check above.  If it did, the drain will list the span; otherwise,
    // claiming the span first keeps it off the pending list.
    if (currFreelistId == list::Full && !mh->tryClaimFromFull()) {
      return false;
    }

    list->first.add(currFreelist, newListId, list::Head, mh);
    list->second++;

    return _emptyFreelist[sizeClass].second > kBinnedTrackerMaxEmpty;
  }

  inline void releaseMiniheapLocked(MiniHeapT *mh, int sizeClass) {
    // ensure this flag is always set with the miniheap lock held
    mh->unsetAttached();
    const auto inUse = mh->inUseCount();
    postFreeLocked(mh, sizeClass, inUse);
  }

  // A thread frees into a span it owned until the span filled: re-attach it,
  // so this and later frees by the owner take the local fast path.  False
  // if anything changed since the unlocked check (attached elsewhere,
  // meshed, or ptr now maps elsewhere); then the caller frees normally.
  bool reclaimForFree(MiniHeapT *mh, const void *ptr, pid_t me) {
    const int sizeClass = mh->sizeClass();
    if (sizeClass < 0 || sizeClass >= kNumBins) {
      return false;
    }
    lock_guard<mutex> lock(_miniheapLocks[sizeClass]);
    drainPendingPartialLocked(sizeClass);
    // A span on the partial list is attached as refills do.  A Full span is on
    // no list; it is claimed with one atomic Full->Attached transition, so a
    // concurrent lock-free free (tryPushPendingPartial) can't also push it on
    // the pending list.  Pending spans were just drained above.
    if (miniheapFor(ptr) != mh || mh->lastOwner() != me || mh->isMeshed() || mh->hasMeshed() ||
        mh->isLargeAlloc() || mh->sizeClass() != sizeClass || mh->isPending()) {
      return false;
    }
    if (mh->freelistId() == list::Partial) {
      mh->setAttached(me, &_partialFreelist[sizeClass].first);
      d_assert(_partialFreelist[sizeClass].second > 0);
      _partialFreelist[sizeClass].second--;
    } else if (mh->freelistId() == list::Full) {
      // not on any list; claim it atomically against a concurrent pending push
      if (!mh->tryClaimFromFull()) {
        return false;
      }
      mh->setAttached(me, nullptr);
    } else {
      return false;
    }
    _stats.mhReclaimed++;
    return true;
  }

  template <uint32_t Size>
  inline void releaseMiniheaps(FixedArray<MiniHeapT, Size> &miniheaps) {
    if (miniheaps.size() == 0) {
      return;
    }

    // All miniheaps in the array are from the same size class
    const int sizeClass = miniheaps[0]->sizeClass();
    d_assert(sizeClass >= 0 && sizeClass < kNumBins);

    lock_guard<mutex> lock(_miniheapLocks[sizeClass]);
    drainPendingPartialLocked(sizeClass);
    for (auto mh : miniheaps) {
      d_assert(mh->sizeClass() == sizeClass);
      releaseMiniheapLocked(mh, sizeClass);
    }
    miniheaps.clear();
  }

  template <uint32_t Size>
  size_t fillFromList(FixedArray<MiniHeapT, Size> &miniheaps, pid_t current,
                      std::pair<MiniHeapListEntryT, size_t> &freelist, size_t bytesFree) {
    if (freelist.first.empty()) {
      return bytesFree;
    }

    auto nextId = freelist.first.next();
    while (nextId != list::Head && bytesFree < kMiniheapRefillGoalSize && !miniheaps.full()) {
      auto mh = GetMiniHeap<MiniHeapT>(nextId);
      d_assert(mh != nullptr);
      nextId = mh->getFreelist()->next();

      // TODO: we can eventually remove this
      d_assert(!(mh->isFull() || mh->isAttached() || mh->isMeshed()));

      // TODO: this is commented out to match a bug in the previous implementation;
      // it turns out if you don't track bytes free and give more memory to the
      // thread-local cache, things perform better!
      // bytesFree += mh->bytesFree();
      d_assert(!mh->isAttached());
      mh->setAttached(current, freelistFor(mh->freelistId(), mh->sizeClass()));
      d_assert(mh->isAttached() && mh->current() == current);
      hard_assert(!miniheaps.full());
      miniheaps.append(mh);
      d_assert(freelist.second > 0);
      freelist.second--;
    }

    return bytesFree;
  }

  template <uint32_t Size>
  size_t selectForReuse(int sizeClass, FixedArray<MiniHeapT, Size> &miniheaps, pid_t current) {
    size_t bytesFree = fillFromList(miniheaps, current, _partialFreelist[sizeClass], 0);

    if (bytesFree >= kMiniheapRefillGoalSize || miniheaps.full()) {
      return bytesFree;
    }

    // we've exhausted all of our partially full MiniHeaps, but there
    // might still be empty ones we could reuse.
    return fillFromList(miniheaps, current, _emptyFreelist[sizeClass], bytesFree);
  }

  template <uint32_t Size>
  inline void allocSmallMiniheaps(int sizeClass, uint32_t objectSize, FixedArray<MiniHeapT, Size> &miniheaps,
                                  pid_t current) {
    d_assert(sizeClass >= 0);
    d_assert(sizeClass < kNumBins);
    d_assert(objectSize <= _maxObjectSize);

#ifndef NDEBUG
    const size_t classMaxSize = SizeMap::ByteSizeForClass(sizeClass);
    d_assert_msg(objectSize == classMaxSize, "sz(%zu) shouldn't be greater than %zu (class %d)", objectSize,
                 classMaxSize, sizeClass);
#endif

    // Lock ordering: size-class lock -> arena lock
    // We acquire size-class lock first and try to reuse existing miniheaps.
    // Only if we need new miniheaps do we acquire the arena lock.
    lock_guard<mutex> lock(_miniheapLocks[sizeClass]);

    // Drain pending partial list so freed miniheaps are immediately available
    drainPendingPartialLocked(sizeClass);

    for (MiniHeapT *oldMH : miniheaps) {
      releaseMiniheapLocked(oldMH, sizeClass);
    }
    miniheaps.clear();

    d_assert(miniheaps.size() == 0);

    // Fast path: check our bins for a miniheap to reuse (no arena lock needed)
    auto bytesFree = selectForReuse(sizeClass, miniheaps, current);
    if (bytesFree >= kMiniheapRefillGoalSize || miniheaps.full()) {
      return;
    }

    // Slow path: need to allocate new miniheaps, acquire arena lock
    lock_guard<mutex> arenaLock(_arenaLock);

    // if we have objects bigger than the size of a page, allocate
    // multiple pages to amortize the cost of creating a
    // miniheap/globally locking the heap.  For example, asking for
    // 2048 byte objects would allocate 4 4KB pages (or 16KB pages on Apple Silicon).
    // Cap at 1024 to fit within the MiniHeap bitmap size limit (128 bytes = 1024 bits)
    const size_t bitmapLimit = PageSize / kMinObjectSize;
    const size_t objectCount =
        min(max(getPageSize() / objectSize, static_cast<size_t>(kMinStringLen)), static_cast<size_t>(bitmapLimit));
    const size_t pageCount = PageCount(objectSize * objectCount);

    while (bytesFree < kMiniheapRefillGoalSize && !miniheaps.full()) {
      auto mh = allocMiniheapLocked(sizeClass, pageCount, objectCount, objectSize);
      d_assert(!mh->isAttached());
      mh->setAttached(current, freelistFor(mh->freelistId(), sizeClass));
      d_assert(mh->isAttached() && mh->current() == current);
      miniheaps.append(mh);
      bytesFree += mh->bytesFree();
    }

    return;
  }

  // large, page-multiple allocations
  void *ATTRIBUTE_NEVER_INLINE malloc(size_t sz);

  inline MiniHeapT *ATTRIBUTE_ALWAYS_INLINE miniheapForWithEpoch(const void *ptr, size_t &currentEpoch) const {
    currentEpoch = _meshEpoch.current();
    return miniheapFor(ptr);
  }

  inline MiniHeapT *ATTRIBUTE_ALWAYS_INLINE miniheapFor(const void *ptr) const {
    auto mh = reinterpret_cast<MiniHeapT *>(Super::lookupMiniheap(ptr));
    return mh;
  }

  inline MiniHeapT *ATTRIBUTE_ALWAYS_INLINE miniheapForID(const MiniHeapID id) const {
    auto mh = reinterpret_cast<MiniHeapT *>(this->_mhAllocator.ptrFromOffset(id.value()));
    __builtin_prefetch(mh, 1, 2);
    return mh;
  }

  inline MiniHeapID miniheapIDFor(const MiniHeapT *mh) const {
    return MiniHeapID{this->_mhAllocator.offsetFor(mh)};
  }

  void untrackMiniheapLocked(MiniHeapT *mh) {
    // mesh::debug("%p (%u) untracked!\n", mh, GetMiniHeapID(mh));
    _stats.mhAllocCount -= 1;
    mh->getFreelist()->remove(freelistFor(mh->freelistId(), mh->sizeClass()));
  }

  void freeFor(MiniHeapT *mh, void *ptr, size_t startEpoch);

  // called with lock held
  void freeMiniheapAfterMeshLocked(MiniHeapT *mh, bool untrack = true) {
    // don't untrack a meshed miniheap -- it has already been untracked
    if (untrack && !mh->isMeshed()) {
      untrackMiniheapLocked(mh);
    }

    d_assert(!mh->getFreelist()->prev().hasValue());
    d_assert(!mh->getFreelist()->next().hasValue());
    mh->MiniHeapT::~MiniHeap();
    // memset(reinterpret_cast<char *>(mh), 0x77, sizeof(MiniHeap));
    this->_mhAllocator.free(mh);
    _miniheapCount--;
  }

  void freeMiniheap(MiniHeapT *&mh, bool untrack = true) {
    const int sizeClass = mh->sizeClass();
    // Lock ordering: size-class/large lock -> arena lock
    if (sizeClass >= 0) {
      lock_guard<mutex> lock(_miniheapLocks[sizeClass]);
      lock_guard<mutex> arenaLock(_arenaLock);
      freeMiniheapLocked(mh, untrack);
    } else {
      // Large allocation
      lock_guard<mutex> lock(_largeAllocLock);
      lock_guard<mutex> arenaLock(_arenaLock);
      freeMiniheapLocked(mh, untrack);
    }
  }

  // must be called with _arenaLock AND appropriate size-class lock held
  void freeMiniheapLocked(MiniHeapT *&mh, bool untrack) {
    const auto spanSize = mh->spanSize();
    MiniHeapT *toFree[kMaxMeshes];
    size_t last = 0;

    memset(toFree, 0, sizeof(*toFree) * kMaxMeshes);

    // avoid use after frees while freeing
    mh->forEachMeshed([&](MiniHeapT *mh) {
      toFree[last++] = mh;
      return false;
    });

    for (size_t i = 0; i < last; i++) {
      MiniHeapT *mh = toFree[i];
      const bool isMeshed = mh->isMeshed();
      const auto type = isMeshed ? internal::PageType::Meshed : internal::PageType::Dirty;
      Super::free(reinterpret_cast<void *>(mh->getSpanStart(this->arenaBegin())), spanSize, type);
      _stats.mhFreeCount++;
      freeMiniheapAfterMeshLocked(mh, untrack);
    }

    mh = nullptr;
  }

  // flushBinLocked empties _emptyFreelist[sizeClass]
  inline void flushBinLocked(size_t sizeClass) {
    // mesh::debug("flush bin %zu\n", sizeClass);
    d_assert(!_emptyFreelist[sizeClass].first.empty());
    if (_emptyFreelist[sizeClass].first.next() == list::Head) {
      return;
    }

    std::pair<MiniHeapListEntryT, size_t> &empty = _emptyFreelist[sizeClass];
    MiniHeapID nextId = empty.first.next();
    while (nextId != list::Head) {
      auto mh = GetMiniHeap<MiniHeapT>(nextId);
      nextId = mh->getFreelist()->next();
      freeMiniheapLocked(mh, true);
      empty.second--;
    }

    d_assert(empty.first.next() == list::Head);
    d_assert(empty.first.prev() == list::Head);
  }

  void ATTRIBUTE_NEVER_INLINE free(void *ptr);

  inline size_t getSize(void *ptr) const {
    if (unlikely(ptr == nullptr))
      return 0;

    // Look up miniheap first (doesn't require lock)
    auto mh = miniheapFor(ptr);
    if (unlikely(!mh)) {
      return 0;
    }

    const int sizeClass = mh->sizeClass();
    if (sizeClass >= 0) {
      lock_guard<mutex> lock(_miniheapLocks[sizeClass]);
      // Re-verify miniheap is still valid after acquiring lock
      mh = miniheapFor(ptr);
      if (likely(mh)) {
        return mh->objectSize();
      }
    } else {
      // Large allocation
      lock_guard<mutex> lock(_largeAllocLock);
      mh = miniheapFor(ptr);
      if (likely(mh)) {
        return mh->objectSize();
      }
    }
    return 0;
  }

  int mallctl(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);

  size_t getAllocatedMiniheapCount() const {
    AllLocksGuard allLocks(_miniheapLocks, _largeAllocLock, _arenaLock);
    return _miniheapCount.load(std::memory_order_relaxed);
  }

  void setMeshPeriodMs(std::chrono::milliseconds period) {
    _meshPeriodMs.store(period, std::memory_order_release);
    if (period == kZeroMs && _bgMesh.load(std::memory_order_acquire)) {
      // meshing off: wait out a background pass in flight
      lock_guard<mutex> passLock(_meshPassLock);
    }
  }

  void lock() {
    // the pass lock first: a fork (prepareForFork) waits for the background
    // mesher's pass to finish, so the child never inherits a pass in flight
    _meshPassLock.lock();
    // Acquire all locks in consistent order: size-classes -> large -> arena
    for (size_t i = 0; i < kNumBins; i++) {
      _miniheapLocks[i].lock();
    }
    _largeAllocLock.lock();
    _arenaLock.lock();
  }

  void unlock() {
    // Release in reverse order
    _arenaLock.unlock();
    _largeAllocLock.unlock();
    for (size_t i = kNumBins; i > 0; i--) {
      _miniheapLocks[i - 1].unlock();
    }
    _meshPassLock.unlock();
  }

  // PUBLIC ONLY FOR TESTING
  // after call to meshLocked() completes src is a nullptr
  void ATTRIBUTE_NEVER_INLINE meshLocked(MiniHeapT *dst, MiniHeapT *&src);

  // PUBLIC ONLY FOR TESTING
  // called by meshLocked() after src's spans are write-protected and before
  // any objects are copied, so tests can exercise writers racing a mesh.
  using MeshHookFn = void (*)(void *arg);
  void setMeshHookForTesting(MeshHookFn fn, void *arg) {
    _meshHookArg = arg;
    _meshHookForTesting = fn;
  }

  inline void ATTRIBUTE_ALWAYS_INLINE maybeMesh() {
    if (!kMeshingEnabled) {
      return;
    }

    if (_meshPeriod == 0) {
      return;
    }

    const auto meshPeriodMs = _meshPeriodMs.load(std::memory_order_acquire);
    if (meshPeriodMs == kZeroMs) {
      return;
    }

    // background mesher running in this process: nothing to do here (and no
    // clock read on every free into a detached span)
    if (likely(_bgMesh.load(std::memory_order_relaxed) &&
               _mesherPid.load(std::memory_order_relaxed) == Super::pid())) {
      return;
    }

    const auto now = time::now();
    const auto lastMesh = _lastMesh.load(std::memory_order_acquire);
    auto duration = chrono::duration_cast<chrono::milliseconds>(now - lastMesh);

    if (likely(duration < meshPeriodMs)) {
      return;
    }

    // background mesher (MESH_BACKGROUND_MESH=1): never mesh inline; just make
    // sure the thread exists in this process (it isn't inherited across fork)
    if (_bgMesh.load(std::memory_order_relaxed)) {
      ensureMesher();
      return;
    }

    lock_guard<mutex> passLock(_meshPassLock);
    AllLocksGuard allLocks(_miniheapLocks, _largeAllocLock, _arenaLock);

    {
      // ensure if two threads tried to grab the mesh lock at the same
      // time, the second one bows out gracefully without meshing
      // twice in a row.
      const auto lockedNow = time::now();
      const auto lockedLastMesh = _lastMesh.load(std::memory_order_relaxed);
      auto duration = chrono::duration_cast<chrono::milliseconds>(lockedNow - lockedLastMesh);

      if (unlikely(duration < meshPeriodMs)) {
        return;
      }
    }

    _lastMesh.store(now, std::memory_order_release);

    meshAllSizeClassesLocked();
  }

  inline bool okToProceed(void *ptr) const {
    if (ptr == nullptr) {
      return false;
    }

    // Look up miniheap first (doesn't require lock)
    auto mh = miniheapFor(ptr);
    if (!mh) {
      return false;
    }

    const int sizeClass = mh->sizeClass();
    if (sizeClass >= 0) {
      lock_guard<mutex> lock(_miniheapLocks[sizeClass]);
      return miniheapFor(ptr) != nullptr;
    } else {
      lock_guard<mutex> lock(_largeAllocLock);
      return miniheapFor(ptr) != nullptr;
    }
  }

  inline internal::vector<MiniHeapT *> meshingCandidatesLocked(int sizeClass) const {
    // FIXME: duplicated with code in halfSplit
    internal::vector<MiniHeapT *> bucket{};

    auto nextId = _partialFreelist[sizeClass].first.next();
    while (nextId != list::Head) {
      auto mh = GetMiniHeap<MiniHeapT>(nextId);
      if (mh->isMeshingCandidate() && (mh->fullness() < kOccupancyCutoff)) {
        bucket.push_back(mh);
      }
      nextId = mh->getFreelist()->next();
    }

    return bucket;
  }

private:
  // check for meshes in all size classes -- must be called LOCKED
  void meshAllSizeClassesLocked();
  template <typename WithClass, typename WithArena>
  void meshPass(WithClass &&withClass, WithArena &&withArena, size_t slices, size_t sliceMerges);
  // one pass from the background mesher: one size class locked at a time
  void meshPassBackground();
  static void *mesherMain(void *arg);
  bool startMesher();

public:
  // background meshing: a thread runs mesh passes, so application threads
  // never mesh inline (MESH_BACKGROUND_MESH=1)
  // startNow = false (library constructor): the thread starts on the first
  // maybeMesh, outside the constructor.
  void enableBackgroundMesh(bool startNow = true) {
    if (!kMeshingEnabled) {
      return;
    }
    _bgMesh.store(true, std::memory_order_release);
    if (startNow) {
      ensureMesher();
    }
  }
  // start the mesher in this process if it isn't running (it isn't inherited
  // across fork).  No lock is held: pthread_create allocates (TLS) through
  // this heap, and the heap lock includes the pass lock.
  void ensureMesher() {
    const pid_t me = Super::pid();
    pid_t seen = _mesherPid.load(std::memory_order_acquire);
    if (likely(seen == me)) {
      return;
    }
    if (_mesherPid.compare_exchange_strong(seen, me, std::memory_order_acq_rel)) {
      if (!startMesher()) {
        // no thread (e.g. a sandbox forbids it): mesh inline instead
        _mesherPid.store(0, std::memory_order_release);
        _bgMesh.store(false, std::memory_order_release);
        debug("mesh: couldn't start the background mesher; meshing inline\n");
      }
    }
  }
  void disableBackgroundMeshForTesting() {
    _bgMesh.store(false, std::memory_order_release);  // the thread exits after its sleep
  }
  bool backgroundMesh() const {
    return _bgMesh.load(std::memory_order_relaxed);
  }
  const GlobalHeapStats &stats() const {
    return _stats;
  }
  void markMeshWantedForTesting() {
    _lastMeshEffective.store(1, std::memory_order_release);
  }

private:
  // Bounds one mesh pass, and so the pause it imposes on every thread that
  // allocates or frees: no new mesh (or size class) once the deadline passes.
  struct PassBudget {
    uint64_t deadlineNs{0};  // 0 = unbounded
    bool exhausted{false};
    bool allows() {
      if (!exhausted && deadlineNs != 0 &&
          static_cast<uint64_t>(
              std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
                  .count()) >= deadlineNs) {
        exhausted = true;
      }
      return !exhausted;
    }
  };

  // meshSizeClassLocked returns the number of meshes performed
  // THP mode: would remapping mh's spans (meshing it away) split a dense intact region?
  bool meshSplitsDenseRegion(const MiniHeapT *mh) const {
    bool hit = false;
    mh->forEachMeshed([&](const MiniHeapT *m) {
      hit = Super::spanInDenseIntactRegion(m->span());
      return hit;
    });
    return hit;
  }

  size_t meshSizeClassLocked(size_t sizeClass, MergeSetArray<PageSize> &mergeSets, SplitArray<PageSize> &left,
                             SplitArray<PageSize> &right, PassBudget &budget, size_t maxMerges = kMaxMergeSets);

  uint64_t _passBudgetNs{0};
  size_t _maxProbes{kDefaultMaxProbes};
  size_t _maxClassProbes{kMaxProbesPerClass};
  // background mesher: SplitMesher runs per size class per pass, each under
  // its own short hold of the class lock (MESH_CLASS_SLICES)
  size_t _classSlices{1};
  size_t _sliceMerges{kMaxMergeSets};  // pairs meshed per slice (MESH_SLICE_MERGES)
  // serializes mesh passes (inline, background, mallctl) and fork
  mutable mutex _meshPassLock{};
  atomic<bool> _bgMesh{false};
  atomic<pid_t> _mesherPid{0};
  // Settledness (see kMaxMeshDeferral): per miniheap ID, 1 + its in-use
  // count when a pass last looked at it (0 = not seen yet).  Indexed like
  // _mhAllocator; touched lazily.
  static constexpr size_t kMaxMiniheaps = kArenaSize / PageSize;
  uint16_t *_lastInUse{reinterpret_cast<uint16_t *>(OneWayMmapHeap().malloc(sizeof(uint16_t) * kMaxMiniheaps))};
  bool _unsettled[kNumBins]{};
  time::time_point _unsettledSince[kNumBins]{};

  inline bool settled(const MiniHeapT *mh) const {
    return _lastInUse[miniheapIDFor(mh).value()] == mh->inUseCount() + 1;
  }
  // size class the next pass starts from: a pass cut short by its budget
  // resumes where it stopped, so every class gets meshed
  size_t _nextMeshSizeClass{0};

  const size_t _maxObjectSize;
  MeshHookFn _meshHookForTesting{nullptr};
  void *_meshHookArg{nullptr};
  atomic_size_t _meshPeriod{kDefaultMeshPeriod};
  std::atomic<std::chrono::milliseconds> _meshPeriodMs{kMeshPeriodMs};

  atomic_size_t ATTRIBUTE_ALIGNED(CACHELINE_SIZE) _lastMeshEffective{0};

  // we want this on its own cacheline
  EpochLock ATTRIBUTE_ALIGNED(CACHELINE_SIZE) _meshEpoch{};

  // Atomic count of miniheaps - accessed under different size-class locks
  // Cacheline aligned to avoid sharing cacheline with _meshEpoch
  atomic_size_t ATTRIBUTE_ALIGNED(CACHELINE_SIZE) _miniheapCount{0};

  static constexpr std::pair<MiniHeapListEntryT, size_t> Head{MiniHeapListEntryT{list::Head, list::Head}, 0};

  // these must only be accessed or modified with the appropriate _miniheapLocks[sizeClass] held
  std::array<std::pair<MiniHeapListEntryT, size_t>, kNumBins> _emptyFreelist{
      Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head,
      Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head};
  std::array<std::pair<MiniHeapListEntryT, size_t>, kNumBins> _partialFreelist{
      Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head,
      Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head, Head};

  // Lock-free pending partial list: miniheaps transitioning from Full to Partial
  // are pushed here without holding locks. Drained to _partialFreelist under lock.
  // Each entry is cache-line-padded to avoid false sharing between size classes.
  std::array<CachelinePaddedAtomicMiniHeapID, kNumBins> _pendingPartialHead{};

  // Per-size-class locks to reduce contention on freelists
  mutable std::array<mutex, kNumBins> _miniheapLocks{};
  // Separate lock for large allocations (sizeClass == -1)
  mutable mutex _largeAllocLock{};
  // Lock for shared arena/allocator state (pageAlloc, trackMiniHeap, _mhAllocator)
  mutable mutex _arenaLock{};

  GlobalHeapStats _stats{};

  // XXX: should be atomic, but has exception spec?
  std::atomic<time::time_point> _lastMesh;
};

static_assert(kNumBins == 25, "if this changes, add more 'Head's above");
static_assert(sizeof(std::array<MiniHeapListEntry<4096>, kNumBins>) == kNumBins * 8, "list size is right");
// GlobalHeap size includes: kNumBins * CACHELINE_SIZE for cache-line-padded _pendingPartialHead
static_assert(sizeof(GlobalHeap<4096>) < (kNumBins * 8 * 2 + kNumBins * CACHELINE_SIZE + 64 * 7 + 100000),
              "gh small enough");
}  // namespace mesh

#endif  // MESH_GLOBAL_HEAP_H
