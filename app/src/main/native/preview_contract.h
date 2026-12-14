#ifndef PETIT_PREVIEW_CONTRACT_H
#define PETIT_PREVIEW_CONTRACT_H

#include <cstddef>
#include <cstdint>

namespace petit::preview {

// Sentinel values for unavailable or uncalibrated fields.
// Telemetry export must serialize these as JSON null / "unknown" and never fabricate zero.
inline constexpr int64_t kUnknownInt64 = -1;
inline constexpr int32_t kUnknownInt32 = -1;
inline constexpr uint64_t kUnknownHash = 0;

// Shared identity tuple tracking a frame across capture, BGR publication, pacing, and preview swap.
// Synthetic frames (future phases) must keep capture_seq == kUnknownInt64.
struct FrameIdentity {
    uint64_t run_id = 0;
    int64_t display_generation = 0;
    uint64_t surface_epoch = 0;
    int64_t capture_seq = kUnknownInt64;
    uint64_t mode_epoch = 0;
};

inline bool SameEpoch(const FrameIdentity &a, const FrameIdentity &b) {
    return a.run_id == b.run_id &&
           a.display_generation == b.display_generation &&
           a.surface_epoch == b.surface_epoch &&
           a.mode_epoch == b.mode_epoch;
}

// Runtime preview mode. Default is strictly kPassthroughOff (A1).
enum class PreviewMode : int32_t {
    kPassthroughOff = 0,
    kRealFramePacing = 1,
};

// Reason explaining the active effective mode reported from the current generation.
enum class ActiveModeReason : int32_t {
    kDefaultOff = 0,
    kDebugSwitchEnabled = 1,
    kTouchPreempted = 2,
    kSurfaceDetached = 3,
    kGenerationChanged = 4,
    kRefreshRateUnsupported = 5,
    kEglOrSyncFallback = 6,
    kColorMetadataUnknown = 7,
    kThermalOrBudgetFallback = 8,
    kShutdown = 9,
};

// Canonical drop / skip / failure reasons across capture, pacing, and EGL preview.
enum class DropReason : int32_t {
    kNone = 0,
    kAcquireFailed = 1,
    kNoHardwareBuffer = 2,
    kPreviewDisabled = 3,
    kQueueOverwritten = 4,
    kStaleGeneration = 5,
    kStaleSurfaceEpoch = 6,
    kStaleModeEpoch = 7,
    kNonMonotonicTimestamp = 8,
    kDuplicateFrameNoNewImage = 9,
    kMissedDeadline = 10,
    kTouchPreemptCancel = 11,
    kBlankRequested = 12,
    kDrainOrShutdown = 13,
    kEglSurfaceUnavailable = 14,
    kEglImportFailed = 15,
    kEglSwapFailed = 16,
    kDrainTimeout = 17,
    kLateCallback = 18,
    kCount = 19,
};

// Frame provenance for P0/P1 telemetry records.
enum class TelemetryFrameType : int32_t {
    kReal = 0,
    kSynthetic = 1,
};

// Bounded per-frame P0 observation record. Local timestamps use CLOCK_MONOTONIC (ns).
// source_timestamp_ns stays in the producer domain (AImage_getTimestamp) until calibrated.
struct PreviewFrameRecord {
    FrameIdentity id{};
    TelemetryFrameType frame_type = TelemetryFrameType::kReal;
    int64_t source_timestamp_ns = kUnknownInt64;
    int64_t acquire_monotonic_ns = kUnknownInt64;
    int64_t bgr_publish_monotonic_ns = kUnknownInt64;
    int64_t enqueue_monotonic_ns = kUnknownInt64;
    int64_t dequeue_monotonic_ns = kUnknownInt64;
    int64_t target_deadline_monotonic_ns = kUnknownInt64;
    int64_t swap_start_monotonic_ns = kUnknownInt64;
    int64_t swap_end_monotonic_ns = kUnknownInt64;
    int64_t actual_present_monotonic_ns = kUnknownInt64;
    uint64_t content_hash = kUnknownHash;
    bool has_content_hash = false;
    int32_t color_dataspace = 0;  // 0 == ADATASPACE_UNKNOWN -> exported as "unknown"
    int32_t held_images_at_acquire = kUnknownInt32;
    int32_t extra_hw_buffer_refs = kUnknownInt32;
    DropReason drop_reason = DropReason::kNone;
    int32_t egl_error = 0;
};

// P1 real-frame pacing state machine contract (no EGL, Binder, or real sleep dependencies).
enum class PacerAction : int32_t {
    kWaitForFrame = 0,
    kPresentNow = 1,
    kWaitUntilDeadline = 2,
    kDropCandidate = 3,
    kReset = 4,
};

enum class ResetTrigger : int32_t {
    kNone = 0,
    kDisabled = 1,
    kShutdown = 2,
    kBlank = 3,
    kSurfaceDetachOrSwap = 4,
    kDisplayGenerationChanged = 5,
    kModeEpochChanged = 6,
    kTouchPreempt = 7,
    kRefreshRateChanged = 8,
    kStreamGapOrStall = 9,
};

// Metadata-only descriptor passed into the pacer; the pacer never owns AImage handles.
struct CandidateFrameMeta {
    FrameIdentity id{};
    int64_t source_timestamp_ns = kUnknownInt64;
    int64_t acquire_monotonic_ns = kUnknownInt64;
    int64_t enqueue_monotonic_ns = kUnknownInt64;
    bool valid = false;
};

struct PacerConfig {
    bool enabled = false;
    double display_refresh_hz = 0.0;
    int64_t display_period_ns = kUnknownInt64;
    int64_t max_hold_ns = 25000000LL;
    int64_t stream_gap_reset_ns = 150000000LL;
    int64_t safety_margin_ns = 1000000LL;
};

struct PacerInput {
    int64_t now_monotonic_ns = 0;
    int64_t last_vsync_monotonic_ns = kUnknownInt64;
    int64_t next_vsync_monotonic_ns = kUnknownInt64;
    bool has_candidate = false;
    CandidateFrameMeta candidate{};
    bool touch_active = false;
    bool blank_pending = false;
    bool detach_or_stop_pending = false;
    FrameIdentity active_epoch{};
};

struct PacerDecision {
    PacerAction action = PacerAction::kWaitForFrame;
    DropReason drop_reason = DropReason::kNone;
    ActiveModeReason effective_reason = ActiveModeReason::kDefaultOff;
    PreviewMode effective_mode = PreviewMode::kPassthroughOff;
    int64_t target_present_monotonic_ns = kUnknownInt64;
    int64_t wait_until_monotonic_ns = kUnknownInt64;
    int64_t accepted_capture_seq = kUnknownInt64;
    bool wake_immediately = false;
};

inline const char *PreviewModeName(PreviewMode mode) {
    switch (mode) {
        case PreviewMode::kPassthroughOff:
            return "passthrough_off";
        case PreviewMode::kRealFramePacing:
            return "real_frame_pacing";
    }
    return "unknown";
}

inline const char *ActiveModeReasonName(ActiveModeReason reason) {
    switch (reason) {
        case ActiveModeReason::kDefaultOff:
            return "default_off";
        case ActiveModeReason::kDebugSwitchEnabled:
            return "debug_switch_enabled";
        case ActiveModeReason::kTouchPreempted:
            return "touch_preempted";
        case ActiveModeReason::kSurfaceDetached:
            return "surface_detached";
        case ActiveModeReason::kGenerationChanged:
            return "generation_changed";
        case ActiveModeReason::kRefreshRateUnsupported:
            return "refresh_rate_unsupported";
        case ActiveModeReason::kEglOrSyncFallback:
            return "egl_or_sync_fallback";
        case ActiveModeReason::kColorMetadataUnknown:
            return "color_metadata_unknown";
        case ActiveModeReason::kThermalOrBudgetFallback:
            return "thermal_or_budget_fallback";
        case ActiveModeReason::kShutdown:
            return "shutdown";
    }
    return "unknown";
}

inline const char *DropReasonName(DropReason reason) {
    switch (reason) {
        case DropReason::kNone:
            return "none";
        case DropReason::kAcquireFailed:
            return "acquire_failed";
        case DropReason::kNoHardwareBuffer:
            return "no_hardware_buffer";
        case DropReason::kPreviewDisabled:
            return "preview_disabled";
        case DropReason::kQueueOverwritten:
            return "queue_overwritten";
        case DropReason::kStaleGeneration:
            return "stale_generation";
        case DropReason::kStaleSurfaceEpoch:
            return "stale_surface_epoch";
        case DropReason::kStaleModeEpoch:
            return "stale_mode_epoch";
        case DropReason::kNonMonotonicTimestamp:
            return "non_monotonic_timestamp";
        case DropReason::kDuplicateFrameNoNewImage:
            return "duplicate_frame_no_new_image";
        case DropReason::kMissedDeadline:
            return "missed_deadline";
        case DropReason::kTouchPreemptCancel:
            return "touch_preempt_cancel";
        case DropReason::kBlankRequested:
            return "blank_requested";
        case DropReason::kDrainOrShutdown:
            return "drain_or_shutdown";
        case DropReason::kEglSurfaceUnavailable:
            return "egl_surface_unavailable";
        case DropReason::kEglImportFailed:
            return "egl_import_failed";
        case DropReason::kEglSwapFailed:
            return "egl_swap_failed";
        case DropReason::kDrainTimeout:
            return "drain_timeout";
        case DropReason::kLateCallback:
            return "late_callback";
        case DropReason::kCount:
            break;
    }
    return "unknown";
}

inline const char *TelemetryFrameTypeName(TelemetryFrameType type) {
    switch (type) {
        case TelemetryFrameType::kReal:
            return "real";
        case TelemetryFrameType::kSynthetic:
            return "synthetic";
    }
    return "unknown";
}

}  // namespace petit::preview

#endif  // PETIT_PREVIEW_CONTRACT_H
