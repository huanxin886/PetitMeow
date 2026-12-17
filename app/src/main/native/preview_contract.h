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
    kTransparentCopy = 2,
    kOpticalFlow60 = 3,
    kOpticalFlow120 = 4,
};

inline bool IsOpticalFlowMode(PreviewMode mode) {
    return mode == PreviewMode::kOpticalFlow60 || mode == PreviewMode::kOpticalFlow120;
}

inline double OpticalFlowMaxOutputFps(PreviewMode mode) {
    switch (mode) {
        case PreviewMode::kOpticalFlow120:
            return 120.0;
        case PreviewMode::kOpticalFlow60:
            return 60.0;
        default:
            return 0.0;
    }
}

inline PreviewMode PreviewModeFromInt(int32_t raw) {
    switch (raw) {
        case 1:
            return PreviewMode::kRealFramePacing;
        case 2:
            return PreviewMode::kTransparentCopy;
        case 3:
            return PreviewMode::kOpticalFlow60;
        case 4:
            return PreviewMode::kOpticalFlow120;
        case 0:
        default:
            return PreviewMode::kPassthroughOff;
    }
}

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
    kUserEnabled = 10,
    kPipOrHiddenFallback = 11,
    kExtensionMissingFallback = 12,
    kShaderCompileFallback = 13,
    kSceneCutFallback = 14,
    kLowConfidenceFallback = 15,
    kStaleGuardFallback = 16,
};

// Runtime safety guard flags forwarded from Android app/service layer.
struct PreviewGuardState {
    bool thermal_throttle = false;
    bool thermal_critical = false;
    bool pip_or_hidden = false;
    bool stale_guard_blocked = false;
};

struct GuardedModeResult {
    PreviewMode effective_mode = PreviewMode::kPassthroughOff;
    ActiveModeReason effective_reason = ActiveModeReason::kDefaultOff;
};

// Fail-closed guard resolution: touch, shutdown, detach, critical thermal, PiP/hidden,
// and stale-frame guard always force immediate passthrough; thermal throttle steps
// optical flow down to real-frame pacing (or passthrough if refresh rate is unsupported).
inline GuardedModeResult ResolveGuardedPreviewMode(
        PreviewMode requested,
        bool surface_attached,
        bool touch_active,
        const PreviewGuardState &guard,
        int32_t display_refresh_milli_hz,
        bool gles3_pipeline_ready,
        bool memc_shader_failed = false) {
    if (!surface_attached) {
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kSurfaceDetached};
    }
    if (requested == PreviewMode::kPassthroughOff) {
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kDefaultOff};
    }
    if (touch_active) {
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kTouchPreempted};
    }
    if (guard.thermal_critical) {
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kThermalOrBudgetFallback};
    }
    if (guard.pip_or_hidden) {
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kPipOrHiddenFallback};
    }
    if (guard.stale_guard_blocked) {
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kStaleGuardFallback};
    }

    PreviewMode candidate = requested;
    ActiveModeReason reason = ActiveModeReason::kUserEnabled;

    // 120 FPS 档位需要 >= 90Hz 屏幕才具备超 60 FPS 呈现能力，否则平滑降级到 60 FPS
    if (candidate == PreviewMode::kOpticalFlow120 &&
        display_refresh_milli_hz > 0 && display_refresh_milli_hz < 90000) {
        candidate = PreviewMode::kOpticalFlow60;
        reason = ActiveModeReason::kRefreshRateUnsupported;
    }

    // 温控节流阶梯降级：120 FPS -> 60 FPS，60 FPS -> 真帧稳帧（45°C 以上已在上方强退直通）
    if (guard.thermal_throttle) {
        if (candidate == PreviewMode::kOpticalFlow120) {
            candidate = PreviewMode::kOpticalFlow60;
            reason = ActiveModeReason::kThermalOrBudgetFallback;
        } else if (candidate == PreviewMode::kOpticalFlow60) {
            candidate = PreviewMode::kRealFramePacing;
            reason = ActiveModeReason::kThermalOrBudgetFallback;
        }
    }

    if (IsOpticalFlowMode(candidate) && memc_shader_failed) {
        if (display_refresh_milli_hz > 0) {
            return {PreviewMode::kRealFramePacing, ActiveModeReason::kShaderCompileFallback};
        }
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kShaderCompileFallback};
    }

    if ((candidate == PreviewMode::kTransparentCopy || IsOpticalFlowMode(candidate)) &&
        !gles3_pipeline_ready) {
        if (display_refresh_milli_hz > 0 && IsOpticalFlowMode(candidate)) {
            return {PreviewMode::kRealFramePacing, ActiveModeReason::kExtensionMissingFallback};
        }
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kExtensionMissingFallback};
    }

    if ((candidate == PreviewMode::kRealFramePacing || IsOpticalFlowMode(candidate)) &&
        display_refresh_milli_hz <= 0) {
        return {PreviewMode::kPassthroughOff, ActiveModeReason::kRefreshRateUnsupported};
    }

    return {candidate, reason};
}

// Pure C++17 source-to-local clock domain calibrator.
// Marks source_domain_calibrated=true only after 3 consecutive monotonic frames whose
// (acquire_monotonic_ns - source_timestamp_ns) offset stays within +/-2s and drifts <=50ms.
class SourceClockDomainCalibrator {
public:
    static constexpr int64_t kMaxAbsOffsetNs = 2000000000LL;
    static constexpr int64_t kMaxOffsetDriftNs = 50000000LL;
    static constexpr int32_t kRequiredConsecutiveMatches = 3;

    void Reset() {
        calibrated_ = false;
        consecutive_matches_ = 0;
        last_source_ts_ns_ = kUnknownInt64;
        baseline_offset_ns_ = 0;
        has_baseline_ = false;
    }

    bool Observe(int64_t source_ts_ns, int64_t acquire_monotonic_ns) {
        if (source_ts_ns <= 0 || acquire_monotonic_ns <= 0) {
            return calibrated_;
        }
        if (last_source_ts_ns_ != kUnknownInt64 && source_ts_ns <= last_source_ts_ns_) {
            Reset();
            return false;
        }
        last_source_ts_ns_ = source_ts_ns;

        const int64_t offset = acquire_monotonic_ns - source_ts_ns;
        const int64_t abs_offset = offset < 0 ? -offset : offset;
        if (abs_offset > kMaxAbsOffsetNs) {
            calibrated_ = false;
            consecutive_matches_ = 0;
            has_baseline_ = false;
            return false;
        }
        if (!has_baseline_) {
            baseline_offset_ns_ = offset;
            has_baseline_ = true;
            consecutive_matches_ = 1;
            return calibrated_;
        }
        const int64_t drift = offset - baseline_offset_ns_;
        const int64_t abs_drift = drift < 0 ? -drift : drift;
        if (abs_drift <= kMaxOffsetDriftNs) {
            ++consecutive_matches_;
            if (consecutive_matches_ >= kRequiredConsecutiveMatches) {
                calibrated_ = true;
            }
        } else {
            baseline_offset_ns_ = offset;
            consecutive_matches_ = 1;
            calibrated_ = false;
        }
        return calibrated_;
    }

    bool IsCalibrated() const { return calibrated_; }
    int64_t BaselineOffsetNs() const { return has_baseline_ ? baseline_offset_ns_ : kUnknownInt64; }

private:
    bool calibrated_ = false;
    int32_t consecutive_matches_ = 0;
    int64_t last_source_ts_ns_ = kUnknownInt64;
    int64_t baseline_offset_ns_ = 0;
    bool has_baseline_ = false;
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
        case PreviewMode::kTransparentCopy:
            return "transparent_copy";
        case PreviewMode::kOpticalFlow60:
            return "optical_flow_60fps";
        case PreviewMode::kOpticalFlow120:
            return "optical_flow_120fps";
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
        case ActiveModeReason::kUserEnabled:
            return "user_enabled";
        case ActiveModeReason::kPipOrHiddenFallback:
            return "pip_or_hidden_fallback";
        case ActiveModeReason::kExtensionMissingFallback:
            return "extension_missing_fallback";
        case ActiveModeReason::kShaderCompileFallback:
            return "shader_compile_fallback";
        case ActiveModeReason::kSceneCutFallback:
            return "scene_cut_fallback";
        case ActiveModeReason::kLowConfidenceFallback:
            return "low_confidence_fallback";
        case ActiveModeReason::kStaleGuardFallback:
            return "stale_guard_fallback";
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
