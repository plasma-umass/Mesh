// -*- mode: c++; c-basic-offset: 2; indent-tabs-mode: nil -*-
// Copyright 2026 The Mesh Authors. All rights reserved.
// Use of this source code is governed by the Apache License,
// Version 2.0, that can be found in the LICENSE file.
//
// Background meshing (MESH_BACKGROUND_MESH=1): passes run on the mesher
// thread, and maybeMesh never meshes inline.

#include <chrono>
#include <thread>

#include "gtest/gtest.h"

#include "internal.h"
#include "runtime.h"

using namespace mesh;

namespace {

template <size_t PageSize>
void backgroundImpl() {
  if (!kMeshingEnabled) {
    GTEST_SKIP();
  }
  auto &gheap = runtime<PageSize>().heap();
  const bool wasOn = gheap.backgroundMesh();
  gheap.setMeshPeriodMs(std::chrono::milliseconds{1});
  gheap.enableBackgroundMesh();
  ASSERT_TRUE(gheap.backgroundMesh());

  // inline: maybeMesh returns without running a pass on this thread
  const size_t before = gheap.stats().meshPassCount;
  std::this_thread::sleep_for(std::chrono::milliseconds{5});
  // a pass is due and requested; the mesher, not this thread, runs it
  gheap.markMeshWantedForTesting();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds{5};
  while (gheap.stats().meshPassesBackground == 0 && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds{2});
  }
  EXPECT_GT(gheap.stats().meshPassesBackground, 0UL);
  EXPECT_GT(gheap.stats().meshPassCount, before);

  if (!wasOn) {
    gheap.disableBackgroundMeshForTesting();
    std::this_thread::sleep_for(std::chrono::milliseconds{20});
  }
  gheap.setMeshPeriodMs(kZeroMs);
}

}  // namespace

TEST(BackgroundMeshTest, PassesRunOnTheMesher) {
  if (getPageSize() == 4096) {
    backgroundImpl<4096>();
  } else {
    backgroundImpl<16384>();
  }
}
