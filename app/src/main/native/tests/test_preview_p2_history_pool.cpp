#include "preview_history_pool.h"

#include <cassert>
#include <iostream>

using namespace petit::preview;

namespace {

void TestDualHistoryPingPongAndEpochInvalidation() {
    DualHistoryPoolState pool;
    assert(!pool.IsAllocated());
    assert(!pool.HasCurrentFrame());
    assert(!pool.HasValidHistoryPair());

    // First frame allocates and writes slot 0.
    const HistorySlotPlan p1 = pool.BeginFrameCopy(1280, 720, 1, 10, 2);
    assert(p1.needs_reallocate);
    assert(p1.history_invalidated);
    assert(p1.write_slot == 0);
    assert(pool.IsAllocated());

    HistoryFrameMeta m1{};
    m1.width = 1280;
    m1.height = 720;
    m1.display_generation = 1;
    m1.surface_epoch = 10;
    m1.mode_epoch = 2;
    m1.source_timestamp_ns = 1000000000LL;
    m1.present_monotonic_ns = 1005000000LL;
    m1.capture_seq = 1;
    pool.CommitFrameCopy(p1.write_slot, m1);

    assert(pool.HasCurrentFrame());
    assert(!pool.HasValidHistoryPair());
    assert(pool.CurrSlot() == 0);
    assert(pool.PrevSlot() == -1);

    // Second frame reuses allocation and writes slot 1 -> valid pair (T_{n-1}=0, T_n=1).
    const HistorySlotPlan p2 = pool.BeginFrameCopy(1280, 720, 1, 10, 2);
    assert(!p2.needs_reallocate);
    assert(!p2.history_invalidated);
    assert(p2.write_slot == 1);

    HistoryFrameMeta m2 = m1;
    m2.source_timestamp_ns = 1033333333LL;
    m2.present_monotonic_ns = 1038333333LL;
    m2.capture_seq = 2;
    pool.CommitFrameCopy(p2.write_slot, m2);

    assert(pool.HasValidHistoryPair());
    assert(pool.PrevSlot() == 0);
    assert(pool.CurrSlot() == 1);
    assert(pool.PreviousMeta()->capture_seq == 1);
    assert(pool.CurrentMeta()->capture_seq == 2);

    // Third frame ping-pongs back to slot 0 (T_{n-1}=1, T_n=0).
    const HistorySlotPlan p3 = pool.BeginFrameCopy(1280, 720, 1, 10, 2);
    assert(!p3.needs_reallocate);
    assert(p3.write_slot == 0);
    HistoryFrameMeta m3 = m2;
    m3.capture_seq = 3;
    pool.CommitFrameCopy(p3.write_slot, m3);
    assert(pool.HasValidHistoryPair());
    assert(pool.PrevSlot() == 1);
    assert(pool.CurrSlot() == 0);

    // Display generation change invalidates history without reallocating same dims.
    const HistorySlotPlan p4 = pool.BeginFrameCopy(1280, 720, 2, 10, 2);
    assert(!p4.needs_reallocate);
    assert(p4.history_invalidated);
    assert(!pool.HasValidHistoryPair());
    assert(!pool.HasCurrentFrame());
    assert(p4.write_slot == 0);

    // Resolution change invalidates and requests reallocation.
    const HistorySlotPlan p5 = pool.BeginFrameCopy(1920, 1080, 2, 10, 2);
    assert(p5.needs_reallocate);
    assert(p5.history_invalidated);
    assert(pool.Width() == 1920);
    assert(pool.Height() == 1080);

    // ReleaseResources (e.g., OFF switch or surface detach) clears everything cleanly.
    pool.ReleaseResources();
    assert(!pool.IsAllocated());
    assert(!pool.HasCurrentFrame());
    assert(!pool.HasValidHistoryPair());
    assert(pool.Width() == 0);
    assert(pool.Height() == 0);
}

void TestNativeFenceReleasePolicy() {
    // Supported + AImage_deleteAsync + valid fd -> async handoff (no close by caller).
    assert(DecideFenceReleaseAction(true, true, 42) ==
           FenceReleaseAction::kDeleteAsyncWithFence);

    // Valid fd but missing AImage_deleteAsync -> close fd + sync delete.
    assert(DecideFenceReleaseAction(true, false, 42) ==
           FenceReleaseAction::kCloseFenceAndSyncDelete);

    // Valid fd but native fence flag false -> close fd + sync delete.
    assert(DecideFenceReleaseAction(false, true, 42) ==
           FenceReleaseAction::kCloseFenceAndSyncDelete);

    // Invalid fd (-1) -> sync delete only.
    assert(DecideFenceReleaseAction(true, true, -1) ==
           FenceReleaseAction::kSyncDeleteOnly);
    assert(DecideFenceReleaseAction(false, false, -1) ==
           FenceReleaseAction::kSyncDeleteOnly);
}

}  // namespace

int main() {
    TestDualHistoryPingPongAndEpochInvalidation();
    TestNativeFenceReleasePolicy();
    std::cout << "test_preview_p2_history_pool: ALL PASSED\n";
    return 0;
}
