#ifndef PETIT_PREVIEW_TELEMETRY_H
#define PETIT_PREVIEW_TELEMETRY_H

#include "preview_contract.h"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace petit::preview {

inline constexpr size_t kDefaultTelemetryRingCapacity = 256;
inline constexpr size_t kMinTelemetryRingCapacity = 16;
inline constexpr size_t kMaxTelemetryRingCapacity = 4096;

enum class ExperimentGroup : int32_t {
    kA0NoPreview = 0,
    kA1Passthrough = 1,
    kBPacing = 2,
    kCTransparentCopy = 3,
    kDOpticalFlow60 = 4,
    kEOpticalFlow120 = 5,
};

inline const char *ExperimentGroupName(ExperimentGroup group) {
    switch (group) {
        case ExperimentGroup::kA0NoPreview:
            return "A0";
        case ExperimentGroup::kA1Passthrough:
            return "A1";
        case ExperimentGroup::kBPacing:
            return "B";
        case ExperimentGroup::kCTransparentCopy:
            return "C";
        case ExperimentGroup::kDOpticalFlow60:
            return "D";
        case ExperimentGroup::kEOpticalFlow120:
            return "E";
    }
    return "unknown";
}

struct TelemetryCounters {
    uint64_t capture_callbacks = 0;
    uint64_t capture_acquire_ok = 0;
    uint64_t capture_acquire_failed = 0;
    uint64_t bgr_published = 0;
    uint64_t bgr_deferred_materialized = 0;
    uint64_t preview_enqueued = 0;
    uint64_t preview_queue_overwritten = 0;
    uint64_t preview_dequeued = 0;
    uint64_t preview_real_frame_submitted = 0;
    uint64_t preview_synthetic_frame_submitted = 0;
    uint64_t preview_dropped = 0;
    uint64_t preview_missed_deadline = 0;
    uint64_t preview_touch_preempted = 0;
    uint64_t preview_drain_timeouts = 0;
    uint64_t late_callbacks = 0;
    uint64_t generation_mismatches = 0;
    int32_t max_concurrent_held_images = 0;
    int32_t extra_hw_buffer_refs_peak = 0;
    uint64_t unknown_present_count = 0;
    uint64_t egl_errors = 0;
    uint64_t buffer_removed_events = 0;
    std::array<uint64_t, static_cast<size_t>(DropReason::kCount)> drop_reasons{};
};

struct TelemetrySnapshot {
    ExperimentGroup group = ExperimentGroup::kA1Passthrough;
    int32_t width = 0;
    int32_t height = 0;
    double display_refresh_hz = 0.0;  // <= 0 serialized as JSON null
    PreviewMode requested_mode = PreviewMode::kPassthroughOff;
    PreviewMode effective_mode = PreviewMode::kPassthroughOff;
    ActiveModeReason effective_reason = ActiveModeReason::kDefaultOff;
    FrameIdentity identity{};
    bool source_domain_calibrated = false;
    bool is_real_device = false;
    bool present_time_available = false;
    bool gpu_timer_query_available = false;
    TelemetryCounters counters{};
    size_t ring_capacity = 0;
    uint64_t ring_dropped_samples = 0;
    std::vector<PreviewFrameRecord> frames;
};

// Default-OFF bounded P0 observation collector.
// When disabled, hot-path methods check a single atomic bool and return immediately
// with zero heap allocations, zero mutex acquisitions, and zero logging.
class PreviewTelemetryCollector {
public:
    PreviewTelemetryCollector() = default;

    // Fast lock-free check used on all capture/preview hot paths.
    bool IsEnabled() const {
        return enabled_.load(std::memory_order_acquire);
    }

    // Monotonic session epoch bumped on every SetEnabled/Reset to isolate paired A1/B runs.
    uint64_t SessionEpoch() const {
        return session_epoch_.load(std::memory_order_acquire);
    }

    // Enables bounded ring storage (allocated once) or disables and releases storage.
    void SetEnabled(bool enabled, size_t ring_capacity = kDefaultTelemetryRingCapacity);

    // Resets counters and ring entries while preserving current enable state and capacity.
    void Reset();

    // Runtime provenance & session metadata updates (safe when disabled or enabled).
    void SetSessionMetadata(
            ExperimentGroup group,
            int32_t width,
            int32_t height,
            double display_refresh_hz,
            bool is_real_device);
    void SetResolution(int32_t width, int32_t height);
    void SetDisplayRefreshHz(double refresh_hz);
    void SetModeState(
            PreviewMode requested_mode,
            PreviewMode effective_mode,
            ActiveModeReason effective_reason,
            uint64_t mode_epoch);
    void SetIdentityEpochs(uint64_t run_id, int64_t display_generation, uint64_t surface_epoch, uint64_t mode_epoch);
    void SetCapabilities(bool present_time_available, bool gpu_timer_query_available, bool source_domain_calibrated);
    void SetIsRealDevice(bool is_real_device);

    // Hot-path event hooks: no-op when disabled.
    void OnCaptureCallback();
    void OnCaptureAcquireSuccess();
    void OnCaptureAcquireFailed(DropReason reason = DropReason::kAcquireFailed);
    void OnBgrPublished(bool deferred_materialized);
    void OnPreviewEnqueued();
    void OnPreviewQueueOverwritten();
    void OnPreviewDequeued();
    void OnPreviewRealFrameSubmitted(bool has_actual_present_time);
    void OnPreviewSyntheticFrameSubmitted(bool has_actual_present_time);
    void OnPreviewDropped(DropReason reason);
    void OnPreviewMissedDeadline();
    void OnPreviewTouchPreempted();
    void OnDrainTimeout();
    void OnLateCallback();
    void OnGenerationMismatch();
    void OnEglError();
    void OnBufferRemovedEvent();

    // Tracks live held AImage count and peak without allocating.
    // Returns current held count when enabled, or kUnknownInt32 when disabled.
    int32_t OnImageAcquired();
    void OnImageReleased();
    int32_t CurrentHeldImages() const {
        return current_held_images_.load(std::memory_order_acquire);
    }

    // Tracks extra AHardwareBuffer references (e.g., deferred BGR path) and peak.
    int32_t OnExtraHwBufferRefAcquired();
    void OnExtraHwBufferRefReleased();
    int32_t CurrentExtraHwBufferRefs() const {
        return current_extra_hw_refs_.load(std::memory_order_acquire);
    }

    // Records a completed or dropped frame into the bounded ring buffer. No-op when disabled.
    void RecordFrame(const PreviewFrameRecord &record);

    // Controlled snapshot and JSON summary export (never called per frame).
    TelemetrySnapshot Snapshot() const;
    std::string ExportSummaryJson() const;

    // Monotonic clock helper (CLOCK_MONOTONIC in nanoseconds).
    static int64_t MonotonicNowNs();

    // Converts Android ADataSpace bitmask to readable name or "unknown".
    static const char *DataSpaceName(int32_t dataspace);

private:
    static size_t ClampRingCapacity(size_t requested);
    static void UpdatePeak(std::atomic<int32_t> &peak, int32_t candidate);

    std::atomic<bool> enabled_{false};
    std::atomic<uint64_t> session_epoch_{1};
    std::atomic<int32_t> current_held_images_{0};
    std::atomic<int32_t> peak_held_images_{0};
    std::atomic<int32_t> current_extra_hw_refs_{0};
    std::atomic<int32_t> peak_extra_hw_refs_{0};

    mutable std::mutex mutex_;
    ExperimentGroup group_ = ExperimentGroup::kA1Passthrough;
    int32_t width_ = 0;
    int32_t height_ = 0;
    double display_refresh_hz_ = 0.0;
    PreviewMode requested_mode_ = PreviewMode::kPassthroughOff;
    PreviewMode effective_mode_ = PreviewMode::kPassthroughOff;
    ActiveModeReason effective_reason_ = ActiveModeReason::kDefaultOff;
    FrameIdentity identity_{};
    bool source_domain_calibrated_ = false;
    bool is_real_device_ = false;
    bool present_time_available_ = false;
    bool gpu_timer_query_available_ = false;

    TelemetryCounters counters_{};
    std::vector<PreviewFrameRecord> ring_;
    size_t ring_capacity_ = 0;
    size_t ring_head_ = 0;
    size_t ring_size_ = 0;
    uint64_t ring_dropped_samples_ = 0;
};

// Bounded queue tracking pending EGL frame-timestamp queries on the render thread.
// Isolates entries by telemetry SessionEpoch and evicts the oldest active entry when full.
class PendingPresentQueue {
public:
    static constexpr size_t kCapacity = 8;
    static constexpr int kMaxRetries = 6;

    enum class QueryStatus : int32_t {
        kReady = 0,
        kPending = 1,
        kUnavailable = 2,
    };

    struct Entry {
        bool active = false;
        uint64_t frame_id = 0;
        uint64_t session_epoch = 0;
        uint64_t insert_order = 0;
        int retries = 0;
        PreviewFrameRecord record{};
    };

    void Enqueue(uint64_t frame_id,
                 uint64_t session_epoch,
                 const PreviewFrameRecord &record,
                 PreviewTelemetryCollector &telemetry);

    template <typename QueryFn>
    void Poll(PreviewTelemetryCollector &telemetry, QueryFn &&query_fn) {
        const uint64_t current_epoch = telemetry.SessionEpoch();
        const bool telemetry_on = telemetry.IsEnabled();

        // Process in insertion order so completed ring entries remain chronological.
        size_t order_idx[kCapacity]{};
        size_t active_count = CollectActiveIndicesSorted(order_idx);
        for (size_t i = 0; i < active_count; ++i) {
            Entry &entry = entries_[order_idx[i]];
            if (entry.session_epoch != current_epoch) {
                entry.active = false;
                continue;
            }
            int64_t present_ns = kUnknownInt64;
            const QueryStatus status = query_fn(entry.frame_id, present_ns);
            if (status == QueryStatus::kReady && present_ns > 0) {
                entry.active = false;
                if (telemetry_on && telemetry.SessionEpoch() == entry.session_epoch) {
                    entry.record.actual_present_monotonic_ns = present_ns;
                    telemetry.OnPreviewRealFrameSubmitted(true);
                    telemetry.RecordFrame(entry.record);
                }
                continue;
            }
            ++entry.retries;
            if (status != QueryStatus::kPending || entry.retries >= kMaxRetries) {
                entry.active = false;
                if (telemetry_on && telemetry.SessionEpoch() == entry.session_epoch) {
                    entry.record.actual_present_monotonic_ns = kUnknownInt64;
                    telemetry.OnPreviewRealFrameSubmitted(false);
                    telemetry.RecordFrame(entry.record);
                }
            }
        }
    }

    void FlushAsUnknown(PreviewTelemetryCollector &telemetry);
    void ClearAll();
    size_t ActiveCount() const;

private:
    size_t CollectActiveIndicesSorted(size_t out_indices[kCapacity]) const;

    std::array<Entry, kCapacity> entries_{};
    uint64_t next_insert_order_ = 1;
};

// Process-wide singleton used by bridge_capture / bridge_preview / bridge.cpp.
PreviewTelemetryCollector &GetPreviewTelemetry();

}  // namespace petit::preview

#endif  // PETIT_PREVIEW_TELEMETRY_H
