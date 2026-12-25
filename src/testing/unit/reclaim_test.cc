// -*- mode: c++; c-basic-offset: 2; indent-tabs-mode: nil -*-
// Copyright 2026 The Mesh Authors. All rights reserved.
// Use of this source code is governed by the Apache License,
// Version 2.0, that can be found in the LICENSE file.

// Tests for the transitions out of the Full state, which race with lock-free
// frees by other threads.  theory/tla/SpanReclaim.tla models the protocol.

#include <atomic>
#include <thread>
#include <vector>

#include "gtest/gtest.h"

#include "internal.h"
#include "runtime.h"
#include "thread_local_heap.h"

using namespace mesh;

static constexpr uint32_t kObjSize = 256;

#define RUN_FOR_PAGE_SIZE(impl) \
  if (getPageSize() == 4096) {  \
    impl<4096>();               \
  } else {                      \
    impl<16384>();              \
  }

// Runs "remote" on another thread at the same time as "local" on this one.
template <class Setup, class Local, class Remote, class Check>
static void race(int rounds, Setup setup, Local local, Remote remote, Check check) {
  std::atomic<int> start{0};
  std::atomic<int> done{0};
  std::thread other([&]() {
    for (int i = 1; i <= rounds; i++) {
      while (start.load(std::memory_order_acquire) < i) {
      }
      remote();
      done.store(i, std::memory_order_release);
    }
  });
  bool ok = true;
  for (int i = 1; i <= rounds; i++) {
    if (ok) {
      setup();
    }
    start.store(i, std::memory_order_release);
    // vary the overlap
    for (volatile int spin = 0; spin < i % 64; spin = spin + 1) {
    }
    local();
    while (done.load(std::memory_order_acquire) < i) {
    }
    ok = ok && check(i);
  }
  other.join();
  ASSERT_TRUE(ok);
}

template <size_t PageSize>
struct FullSpan {
  GlobalHeap<PageSize> &gheap = runtime<PageSize>().heap();
  const int sizeClass = SizeMap::SizeClass(kObjSize);
  const pid_t tid = gettid();
  FixedArray<MiniHeap<PageSize>, 1> array{};
  MiniHeap<PageSize> *mh;
  void *ptr;

  FullSpan() {
    gheap.setMeshPeriodMs(kZeroMs);
    gheap.allocSmallMiniheaps(sizeClass, kObjSize, array, tid);
    mh = array[0];
    array.clear();
    ptr = mh->mallocAt(gheap.arenaBegin(), 0);
  }

  // Undo whatever the last round did, and make the span Full with one object
  // in use, as when the frees that emptied it began while it was attached.
  void reset() {
    if (!mh->isAttached()) {
      hard_assert(gheap.reclaimForFree(mh, ptr, tid));
    }
    mh->unsetAttached();
    mh->setFreelistId(list::Full);
  }

  ~FullSpan() {
    if (::testing::Test::HasFailure()) {
      return;  // the lists may be corrupt
    }
    reset();
    mh->setAttached(tid, nullptr);
    mh->free(gheap.arenaBegin(), ptr);
    gheap.freeMiniheap(mh);
  }
};

// A span must not be put on a list while a lock-free free makes it pending: the
// next drain would link it a second time.
template <size_t PageSize>
static void postFreeRaceImpl() {
  FullSpan<PageSize> s;
  race(
      200000, [&]() { s.reset(); }, [&]() { s.gheap.postFreeLocked(s.mh, s.sizeClass, 1); },
      [&]() { s.gheap.tryPushPendingPartial(s.mh, s.sizeClass); },
      [&](int round) {
        const bool listed = s.mh->freelistId() == list::Partial;
        EXPECT_NE(listed, s.mh->isPending()) << "round " << round;
        return listed != s.mh->isPending();
      });
}

TEST(ReclaimTest, PostFreeRacesWithPendingPush) {
  RUN_FOR_PAGE_SIZE(postFreeRaceImpl);
}

// The same, for a thread re-attaching a span it owned.
template <size_t PageSize>
static void reclaimRaceImpl() {
  FullSpan<PageSize> s;
  bool reclaimed = false;
  int reclaims = 0;
  race(
      200000, [&]() { s.reset(); }, [&]() { reclaimed = s.gheap.reclaimForFree(s.mh, s.ptr, s.tid); },
      [&]() { s.gheap.tryPushPendingPartial(s.mh, s.sizeClass); },
      [&](int round) {
        // It can be reclaimed even if it was pending, as reclaiming drains.
        const bool ok = reclaimed ? (s.mh->isAttached() && !s.mh->isPending() && s.mh->freelistId() == list::Attached)
                                  : (!s.mh->isAttached() && s.mh->isPending() && s.mh->freelistId() == list::Full);
        EXPECT_TRUE(ok) << "round " << round;
        reclaims += reclaimed;
        return ok;
      });
  EXPECT_GT(reclaims, 0);
}

TEST(ReclaimTest, ReclaimRacesWithPendingPush) {
  RUN_FOR_PAGE_SIZE(reclaimRaceImpl);
}

// A thread that frees into a span it filled gets it back, and only then.
template <size_t PageSize>
static void reclaimOnFreeImpl() {
  GlobalHeap<PageSize> &gheap = runtime<PageSize>().heap();
  gheap.setMeshPeriodMs(kZeroMs);
  auto heap = ThreadLocalHeap<PageSize>::GetHeap();
  const pid_t tid = gettid();
  ASSERT_GT(tid, 0);

  // enough to fill many spans, so the first ones are detached
  std::vector<void *> ptrs;
  for (size_t i = 0; i < 100 * PageSize / kObjSize; i++) {
    ptrs.push_back(heap->malloc(kObjSize));
  }
  size_t detached = 0;
  size_t reclaimed = 0;
  for (void *ptr : ptrs) {
    if (ptr == nullptr) {
      continue;  // freed below
    }
    auto mh = gheap.miniheapFor(ptr);
    if (mh->isAttached() || mh->hasMeshed()) {
      continue;
    }
    detached++;
    ASSERT_EQ(mh->lastOwner(), tid);

    // another thread's free does not take it
    if (detached == 1) {
      void *other = nullptr;
      for (void *&p : ptrs) {
        if (p != ptr && p != nullptr && gheap.miniheapFor(p) == mh) {
          std::swap(other, p);
          break;
        }
      }
      ASSERT_NE(other, nullptr);
      std::thread([&]() { ThreadLocalHeap<PageSize>::GetHeap()->free(other); }).join();
      ASSERT_FALSE(mh->isAttached());
      ASSERT_EQ(mh->lastOwner(), tid);
    }
    heap->free(ptr);
    if (mh->current() == tid) {
      reclaimed++;
    }
    for (void *&p : ptrs) {
      if (p == ptr) {
        p = nullptr;
        break;
      }
    }
    if (reclaimed == 3) {
      break;
    }
  }
  EXPECT_GT(detached, 0UL);
  EXPECT_EQ(reclaimed, 3UL);
  for (void *ptr : ptrs) {
    heap->free(ptr);
  }
  heap->releaseAll();
  // Every span must be findable again, and other tests need an unused heap.
  gheap.lock();
  gheap.drainPendingPartialLocked(SizeMap::SizeClass(kObjSize));
  gheap.flushAllBins();
  gheap.unlock();
  gheap.scavenge(true);
  ASSERT_EQ(gheap.getAllocatedMiniheapCount(), 0UL);
}

TEST(ReclaimTest, OwnerReclaimsOnFree) {
  RUN_FOR_PAGE_SIZE(reclaimOnFreeImpl);
}
