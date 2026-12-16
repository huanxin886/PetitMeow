#ifndef PETIT_PREVIEW_HISTORY_POOL_H
#define PETIT_PREVIEW_HISTORY_POOL_H

#include "preview_contract.h"

#include <cstdint>

namespace petit::preview {

// Pure C++17 dual-history FBO ring & Native Fence release policy (Host-testable, no GL headers).
// Guarantees:
// 1. Strict 2-slot history (T_{n-1}, T_n) with 0 AImage retention across frames (maxImages < 5).
// 2. Immediate invalidation on resolution, display_generation, surface_epoch, blank, or OFF switch.
// 3. Single-owner fence fd handoff to AImage_deleteAsync (or deterministic sync fallback).

struct HistoryFrameMeta {
    int32_t width = 0;
    int32_t height = 0;
    int64_t display_generation = 0;
    uint64_t surface_epoch = 0;
    uint64_t mode_epoch = 0;
    int64_t source_timestamp_ns = kUnknownInt64;
    int64_t present_monotonic_ns = kUnknownInt64;
    int64_t capture_seq = kUnknownInt64;
    bool valid = false;
};

struct HistorySlotPlan {
    int write_slot = 0;
    bool needs_reallocate = false;
    bool history_invalidated = false;
};

enum class FenceReleaseAction : int32_t {
    kDeleteAsyncWithFence = 0,  // Pass fence_fd to AImage_deleteAsync; caller must NOT close fd.
    kCloseFenceAndSyncDelete = 1,  // Close fence_fd, glFinish/wait, then AImage_delete.
    kSyncDeleteOnly = 2,        // No valid fd; glFinish (if FBO read) then AImage_delete.
};

inline FenceReleaseAction DecideFenceReleaseAction(bool nativeFenceSupported,
                                                   bool hasDeleteAsyncFn,
                                                   int fenceFd) {
    if (nativeFenceSupported && hasDeleteAsyncFn && fenceFd >= 0) {
        return FenceReleaseAction::kDeleteAsyncWithFence;
    }
    if (fenceFd >= 0) {
        return FenceReleaseAction::kCloseFenceAndSyncDelete;
    }
    return FenceReleaseAction::kSyncDeleteOnly;
}

class DualHistoryPoolState {
public:
    static constexpr int kSlotCount = 2;

    HistorySlotPlan BeginFrameCopy(int32_t width,
                                   int32_t height,
                                   int64_t displayGeneration,
                                   uint64_t surfaceEpoch,
                                   uint64_t modeEpoch) {
        HistorySlotPlan plan{};
        if (width <= 0 || height <= 0) {
            return plan;
        }
        const bool dimChanged = (!allocated_ || width != width_ || height != height_);
        const bool epochChanged = (displayGeneration != display_generation_ ||
                                   surfaceEpoch != surface_epoch_ ||
                                   modeEpoch != mode_epoch_);
        if (dimChanged || epochChanged) {
            InvalidateHistory();
            plan.history_invalidated = true;
            if (dimChanged) {
                width_ = width;
                height_ = height;
                allocated_ = true;
                plan.needs_reallocate = true;
            }
            display_generation_ = displayGeneration;
            surface_epoch_ = surfaceEpoch;
            mode_epoch_ = modeEpoch;
        }
        plan.write_slot = next_write_slot_;
        return plan;
    }

    void CommitFrameCopy(int writeSlot, const HistoryFrameMeta &meta) {
        if (writeSlot < 0 || writeSlot >= kSlotCount) {
            return;
        }
        if (curr_slot_ >= 0 && curr_slot_ != writeSlot && slots_[curr_slot_].valid) {
            prev_slot_ = curr_slot_;
        } else if (curr_slot_ == writeSlot) {
            prev_slot_ = -1;
        }
        slots_[writeSlot] = meta;
        slots_[writeSlot].valid = true;
        curr_slot_ = writeSlot;
        next_write_slot_ = 1 - writeSlot;
        ++committed_frames_;
    }

    void InvalidateHistory() {
        slots_[0] = HistoryFrameMeta{};
        slots_[1] = HistoryFrameMeta{};
        prev_slot_ = -1;
        curr_slot_ = -1;
        next_write_slot_ = 0;
    }

    void ReleaseResources() {
        InvalidateHistory();
        allocated_ = false;
        width_ = 0;
        height_ = 0;
        display_generation_ = 0;
        surface_epoch_ = 0;
        mode_epoch_ = 0;
    }

    bool IsAllocated() const { return allocated_; }
    int32_t Width() const { return width_; }
    int32_t Height() const { return height_; }
    int CurrSlot() const { return curr_slot_; }
    int PrevSlot() const { return prev_slot_; }
    uint64_t CommittedFrames() const { return committed_frames_; }

    bool HasCurrentFrame() const {
        return curr_slot_ >= 0 && curr_slot_ < kSlotCount && slots_[curr_slot_].valid;
    }

    bool HasValidHistoryPair() const {
        if (prev_slot_ < 0 || curr_slot_ < 0 || prev_slot_ == curr_slot_) {
            return false;
        }
        const auto &prev = slots_[prev_slot_];
        const auto &curr = slots_[curr_slot_];
        if (!prev.valid || !curr.valid) {
            return false;
        }
        if (prev.width != curr.width || prev.height != curr.height ||
            prev.display_generation != curr.display_generation ||
            prev.surface_epoch != curr.surface_epoch ||
            prev.mode_epoch != curr.mode_epoch) {
            return false;
        }
        return true;
    }

    const HistoryFrameMeta *CurrentMeta() const {
        return HasCurrentFrame() ? &slots_[curr_slot_] : nullptr;
    }

    const HistoryFrameMeta *PreviousMeta() const {
        return (prev_slot_ >= 0 && prev_slot_ < kSlotCount && slots_[prev_slot_].valid)
                ? &slots_[prev_slot_]
                : nullptr;
    }

private:
    HistoryFrameMeta slots_[kSlotCount]{};
    bool allocated_ = false;
    int32_t width_ = 0;
    int32_t height_ = 0;
    int64_t display_generation_ = 0;
    uint64_t surface_epoch_ = 0;
    uint64_t mode_epoch_ = 0;
    int prev_slot_ = -1;
    int curr_slot_ = -1;
    int next_write_slot_ = 0;
    uint64_t committed_frames_ = 0;
};

}  // namespace petit::preview

#endif  // PETIT_PREVIEW_HISTORY_POOL_H
