#include "preview_telemetry.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <sstream>

#if defined(__ANDROID__) || defined(__linux__)
#include <ctime>
#endif

namespace petit::preview {

namespace {

void AppendInt64OrNull(std::ostringstream &oss, int64_t value) {
    if (value == kUnknownInt64) {
        oss << "null";
    } else {
        oss << value;
    }
}

void AppendInt32OrNull(std::ostringstream &oss, int32_t value) {
    if (value == kUnknownInt32) {
        oss << "null";
    } else {
        oss << value;
    }
}

void AppendDoubleOrNull(std::ostringstream &oss, double value) {
    if (!std::isfinite(value) || value <= 0.0) {
        oss << "null";
        return;
    }
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.3f", value);
    oss << buf;
}

void AppendJsonString(std::ostringstream &oss, const char *str) {
    oss << '"';
    if (str) {
        for (const unsigned char *p = reinterpret_cast<const unsigned char *>(str); *p != '\0'; ++p) {
            switch (*p) {
                case '"':
                    oss << "\\\"";
                    break;
                case '\\':
                    oss << "\\\\";
                    break;
                case '\n':
                    oss << "\\n";
                    break;
                case '\r':
                    oss << "\\r";
                    break;
                case '\t':
                    oss << "\\t";
                    break;
                default:
                    if (*p < 0x20) {
                        char esc[8];
                        std::snprintf(esc, sizeof(esc), "\\u%04x", static_cast<unsigned int>(*p));
                        oss << esc;
                    } else {
                        oss << static_cast<char>(*p);
                    }
                    break;
            }
        }
    }
    oss << '"';
}

size_t DropReasonIndex(DropReason reason) {
    const auto idx = static_cast<size_t>(reason);
    if (idx >= static_cast<size_t>(DropReason::kCount)) {
        return 0;
    }
    return idx;
}

}  // namespace

size_t PreviewTelemetryCollector::ClampRingCapacity(size_t requested) {
    if (requested < kMinTelemetryRingCapacity) {
        return kMinTelemetryRingCapacity;
    }
    if (requested > kMaxTelemetryRingCapacity) {
        return kMaxTelemetryRingCapacity;
    }
    return requested;
}

void PreviewTelemetryCollector::UpdatePeak(std::atomic<int32_t> &peak, int32_t candidate) {
    int32_t prev = peak.load(std::memory_order_relaxed);
    while (candidate > prev &&
           !peak.compare_exchange_weak(prev, candidate, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

int64_t PreviewTelemetryCollector::MonotonicNowNs() {
#if defined(__ANDROID__) || defined(__linux__)
    struct timespec ts{};
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return static_cast<int64_t>(ts.tv_sec) * 1000000000LL + static_cast<int64_t>(ts.tv_nsec);
    }
#endif
    using namespace std::chrono;
    return duration_cast<nanoseconds>(steady_clock::now().time_since_epoch()).count();
}

const char *PreviewTelemetryCollector::DataSpaceName(int32_t dataspace) {
    // Matches Android ADataSpace constants without requiring API 34 headers.
    constexpr int32_t kDataSpaceUnknown = 0;
    constexpr int32_t kDataSpaceSrgb = 142671872;            // ADATASPACE_SRGB
    constexpr int32_t kDataSpaceSrgbLinear = 138477568;      // ADATASPACE_SRGB_LINEAR
    constexpr int32_t kDataSpaceDisplayP3 = 143261696;       // ADATASPACE_DISPLAY_P3
    constexpr int32_t kDataSpaceBt2020Pq = 163971072;        // ADATASPACE_BT2020_PQ
    constexpr int32_t kDataSpaceBt2020Hlg = 168165376;       // ADATASPACE_BT2020_HLG
    constexpr int32_t kDataSpaceBt709 = 281083904;           // ADATASPACE_BT709
    constexpr int32_t kDataSpaceJfif = 146931712;            // ADATASPACE_JFIF

    switch (dataspace) {
        case kDataSpaceUnknown:
            return "unknown";
        case kDataSpaceSrgb:
            return "srgb_full";
        case kDataSpaceSrgbLinear:
            return "srgb_linear_full";
        case kDataSpaceDisplayP3:
            return "display_p3";
        case kDataSpaceBt2020Pq:
            return "bt2020_pq";
        case kDataSpaceBt2020Hlg:
            return "bt2020_hlg";
        case kDataSpaceBt709:
            return "bt709_limited";
        case kDataSpaceJfif:
            return "jfif_full";
        default:
            return "other_unverified";
    }
}

void PreviewTelemetryCollector::SetEnabled(bool enabled, size_t ring_capacity) {
    std::lock_guard<std::mutex> lock(mutex_);
    session_epoch_.fetch_add(1, std::memory_order_acq_rel);
    if (!enabled) {
        enabled_.store(false, std::memory_order_release);
        std::vector<PreviewFrameRecord>().swap(ring_);
        ring_capacity_ = 0;
        ring_head_ = 0;
        ring_size_ = 0;
        ring_dropped_samples_ = 0;
        return;
    }

    const size_t clamped = ClampRingCapacity(ring_capacity);
    if (ring_capacity_ != clamped || ring_.size() != clamped) {
        ring_.assign(clamped, PreviewFrameRecord{});
        ring_capacity_ = clamped;
        ring_head_ = 0;
        ring_size_ = 0;
        ring_dropped_samples_ = 0;
    }
    enabled_.store(true, std::memory_order_release);
}

void PreviewTelemetryCollector::Reset() {
    std::lock_guard<std::mutex> lock(mutex_);
    session_epoch_.fetch_add(1, std::memory_order_acq_rel);
    counters_ = TelemetryCounters{};
    ring_head_ = 0;
    ring_size_ = 0;
    ring_dropped_samples_ = 0;
    const int32_t held = std::max(0, current_held_images_.load(std::memory_order_acquire));
    const int32_t extra = std::max(0, current_extra_hw_refs_.load(std::memory_order_acquire));
    peak_held_images_.store(held, std::memory_order_release);
    peak_extra_hw_refs_.store(extra, std::memory_order_release);
}

void PreviewTelemetryCollector::SetSessionMetadata(
        ExperimentGroup group,
        int32_t width,
        int32_t height,
        double display_refresh_hz,
        bool is_real_device) {
    std::lock_guard<std::mutex> lock(mutex_);
    group_ = group;
    width_ = width > 0 ? width : 0;
    height_ = height > 0 ? height : 0;
    display_refresh_hz_ = (std::isfinite(display_refresh_hz) && display_refresh_hz > 0.0)
                          ? display_refresh_hz
                          : 0.0;
    is_real_device_ = is_real_device;
}

void PreviewTelemetryCollector::SetResolution(int32_t width, int32_t height) {
    std::lock_guard<std::mutex> lock(mutex_);
    width_ = width > 0 ? width : 0;
    height_ = height > 0 ? height : 0;
}

void PreviewTelemetryCollector::SetDisplayRefreshHz(double refresh_hz) {
    std::lock_guard<std::mutex> lock(mutex_);
    display_refresh_hz_ = (std::isfinite(refresh_hz) && refresh_hz > 0.0) ? refresh_hz : 0.0;
}

void PreviewTelemetryCollector::SetModeState(
        PreviewMode requested_mode,
        PreviewMode effective_mode,
        ActiveModeReason effective_reason,
        uint64_t mode_epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    requested_mode_ = requested_mode;
    effective_mode_ = effective_mode;
    effective_reason_ = effective_reason;
    identity_.mode_epoch = mode_epoch;
    if (effective_reason == ActiveModeReason::kSurfaceDetached ||
        effective_reason == ActiveModeReason::kShutdown) {
        group_ = ExperimentGroup::kA0NoPreview;
    } else if (effective_mode == PreviewMode::kRealFramePacing) {
        group_ = ExperimentGroup::kBPacing;
    } else if (effective_mode == PreviewMode::kTransparentCopy) {
        group_ = ExperimentGroup::kCTransparentCopy;
    } else if (effective_mode == PreviewMode::kOpticalFlow60) {
        group_ = ExperimentGroup::kDOpticalFlow60;
    } else if (effective_mode == PreviewMode::kOpticalFlow120) {
        group_ = ExperimentGroup::kEOpticalFlow120;
    } else {
        group_ = ExperimentGroup::kA1Passthrough;
    }
}

void PreviewTelemetryCollector::SetIdentityEpochs(
        uint64_t run_id,
        int64_t display_generation,
        uint64_t surface_epoch,
        uint64_t mode_epoch) {
    std::lock_guard<std::mutex> lock(mutex_);
    identity_.run_id = run_id;
    identity_.display_generation = display_generation;
    identity_.surface_epoch = surface_epoch;
    identity_.mode_epoch = mode_epoch;
}

void PreviewTelemetryCollector::SetCapabilities(
        bool present_time_available,
        bool gpu_timer_query_available,
        bool source_domain_calibrated) {
    std::lock_guard<std::mutex> lock(mutex_);
    present_time_available_ = present_time_available;
    gpu_timer_query_available_ = gpu_timer_query_available;
    source_domain_calibrated_ = source_domain_calibrated;
}

void PreviewTelemetryCollector::SetIsRealDevice(bool is_real_device) {
    std::lock_guard<std::mutex> lock(mutex_);
    is_real_device_ = is_real_device;
}

void PreviewTelemetryCollector::OnCaptureCallback() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.capture_callbacks;
}

void PreviewTelemetryCollector::OnCaptureAcquireSuccess() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.capture_acquire_ok;
}

void PreviewTelemetryCollector::OnCaptureAcquireFailed(DropReason reason) {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.capture_acquire_failed;
    ++counters_.drop_reasons[DropReasonIndex(reason)];
}

void PreviewTelemetryCollector::OnBgrPublished(bool deferred_materialized) {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (deferred_materialized) {
        ++counters_.bgr_deferred_materialized;
    } else {
        ++counters_.bgr_published;
    }
}

void PreviewTelemetryCollector::OnPreviewEnqueued() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_enqueued;
}

void PreviewTelemetryCollector::OnPreviewQueueOverwritten() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_queue_overwritten;
    ++counters_.preview_dropped;
    ++counters_.drop_reasons[DropReasonIndex(DropReason::kQueueOverwritten)];
}

void PreviewTelemetryCollector::OnPreviewDequeued() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_dequeued;
}

void PreviewTelemetryCollector::OnPreviewRealFrameSubmitted(bool has_actual_present_time) {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_real_frame_submitted;
    if (!has_actual_present_time) {
        ++counters_.unknown_present_count;
    }
}

void PreviewTelemetryCollector::OnPreviewSyntheticFrameSubmitted(bool has_actual_present_time) {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_synthetic_frame_submitted;
    if (!has_actual_present_time) {
        ++counters_.unknown_present_count;
    }
}

void PreviewTelemetryCollector::OnPreviewDropped(DropReason reason) {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_dropped;
    if (reason != DropReason::kNone) {
        ++counters_.drop_reasons[DropReasonIndex(reason)];
    }
    if (reason == DropReason::kStaleGeneration) {
        ++counters_.generation_mismatches;
    } else if (reason == DropReason::kMissedDeadline) {
        ++counters_.preview_missed_deadline;
    } else if (reason == DropReason::kTouchPreemptCancel) {
        ++counters_.preview_touch_preempted;
    }
}

void PreviewTelemetryCollector::OnPreviewMissedDeadline() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_missed_deadline;
    ++counters_.drop_reasons[DropReasonIndex(DropReason::kMissedDeadline)];
}

void PreviewTelemetryCollector::OnPreviewTouchPreempted() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_touch_preempted;
}

void PreviewTelemetryCollector::OnDrainTimeout() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.preview_drain_timeouts;
    ++counters_.drop_reasons[DropReasonIndex(DropReason::kDrainTimeout)];
}

void PreviewTelemetryCollector::OnLateCallback() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.late_callbacks;
    ++counters_.drop_reasons[DropReasonIndex(DropReason::kLateCallback)];
}

void PreviewTelemetryCollector::OnGenerationMismatch() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.generation_mismatches;
    ++counters_.drop_reasons[DropReasonIndex(DropReason::kStaleGeneration)];
}

void PreviewTelemetryCollector::OnEglError() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.egl_errors;
}

void PreviewTelemetryCollector::OnBufferRemovedEvent() {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    ++counters_.buffer_removed_events;
}

int32_t PreviewTelemetryCollector::OnImageAcquired() {
    const int32_t held = current_held_images_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (IsEnabled()) {
        UpdatePeak(peak_held_images_, held);
        return held;
    }
    return kUnknownInt32;
}

void PreviewTelemetryCollector::OnImageReleased() {
    int32_t prev = current_held_images_.load(std::memory_order_relaxed);
    while (prev > 0 &&
           !current_held_images_.compare_exchange_weak(
                   prev, prev - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

int32_t PreviewTelemetryCollector::OnExtraHwBufferRefAcquired() {
    const int32_t refs = current_extra_hw_refs_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (IsEnabled()) {
        UpdatePeak(peak_extra_hw_refs_, refs);
        return refs;
    }
    return kUnknownInt32;
}

void PreviewTelemetryCollector::OnExtraHwBufferRefReleased() {
    int32_t prev = current_extra_hw_refs_.load(std::memory_order_relaxed);
    while (prev > 0 &&
           !current_extra_hw_refs_.compare_exchange_weak(
                   prev, prev - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
}

void PreviewTelemetryCollector::RecordFrame(const PreviewFrameRecord &record) {
    if (!IsEnabled()) {
        return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!enabled_.load(std::memory_order_relaxed) || ring_capacity_ == 0 || ring_.empty()) {
        return;
    }
    ring_[ring_head_] = record;
    ring_head_ = (ring_head_ + 1) % ring_capacity_;
    if (ring_size_ < ring_capacity_) {
        ++ring_size_;
    } else {
        ++ring_dropped_samples_;
    }
}

TelemetrySnapshot PreviewTelemetryCollector::Snapshot() const {
    TelemetrySnapshot snap{};
    std::lock_guard<std::mutex> lock(mutex_);
    snap.group = group_;
    snap.width = width_;
    snap.height = height_;
    snap.display_refresh_hz = display_refresh_hz_;
    snap.requested_mode = requested_mode_;
    snap.effective_mode = effective_mode_;
    snap.effective_reason = effective_reason_;
    snap.identity = identity_;
    snap.source_domain_calibrated = source_domain_calibrated_;
    snap.is_real_device = is_real_device_;
    snap.present_time_available = present_time_available_;
    snap.gpu_timer_query_available = gpu_timer_query_available_;
    snap.counters = counters_;
    snap.counters.max_concurrent_held_images = std::max(
            counters_.max_concurrent_held_images,
            peak_held_images_.load(std::memory_order_acquire));
    snap.counters.extra_hw_buffer_refs_peak = std::max(
            counters_.extra_hw_buffer_refs_peak,
            peak_extra_hw_refs_.load(std::memory_order_acquire));
    snap.ring_capacity = ring_capacity_;
    snap.ring_dropped_samples = ring_dropped_samples_;
    snap.frames.reserve(ring_size_);
    if (ring_size_ > 0 && ring_capacity_ > 0) {
        const size_t start = (ring_size_ == ring_capacity_) ? ring_head_ : 0;
        for (size_t i = 0; i < ring_size_; ++i) {
            snap.frames.push_back(ring_[(start + i) % ring_capacity_]);
        }
    }
    return snap;
}

std::string PreviewTelemetryCollector::ExportSummaryJson() const {
    const TelemetrySnapshot snap = Snapshot();
    std::ostringstream oss;
    oss << '{';
    oss << "\"schemaVersion\":1,";
    oss << "\"group\":";
    AppendJsonString(oss, ExperimentGroupName(snap.group));
    oss << ',';
    oss << "\"resolution\":{\"width\":";
    if (snap.width > 0) oss << snap.width; else oss << "null";
    oss << ",\"height\":";
    if (snap.height > 0) oss << snap.height; else oss << "null";
    oss << "},";
    oss << "\"displayRefreshHz\":";
    AppendDoubleOrNull(oss, snap.display_refresh_hz);
    oss << ',';
    oss << "\"requestedMode\":";
    AppendJsonString(oss, PreviewModeName(snap.requested_mode));
    oss << ',';
    oss << "\"effectiveMode\":";
    AppendJsonString(oss, PreviewModeName(snap.effective_mode));
    oss << ',';
    oss << "\"effectiveReason\":";
    AppendJsonString(oss, ActiveModeReasonName(snap.effective_reason));
    oss << ',';
    oss << "\"identity\":{\"runId\":" << snap.identity.run_id
        << ",\"displayGeneration\":" << snap.identity.display_generation
        << ",\"surfaceEpoch\":" << snap.identity.surface_epoch
        << ",\"modeEpoch\":" << snap.identity.mode_epoch << "},";
    oss << "\"clock\":{\"localDomain\":\"CLOCK_MONOTONIC\",\"sourceDomainCalibrated\":"
        << (snap.source_domain_calibrated ? "true" : "false")
        << ",\"unit\":\"ns\"},";
    oss << "\"deviceProvenance\":{\"isRealDevice\":"
        << (snap.is_real_device ? "true" : "false")
        << ",\"deviceStatus\":"
        << (snap.is_real_device ? "\"VERIFIED\"" : "\"PENDING_DEVICE\"")
        << ",\"presentTimeAvailable\":"
        << (snap.present_time_available ? "true" : "false")
        << ",\"gpuTimerQueryAvailable\":"
        << (snap.gpu_timer_query_available ? "true" : "false") << "},";

    const TelemetryCounters &c = snap.counters;
    oss << "\"counters\":{";
    oss << "\"captureCallbacks\":" << c.capture_callbacks << ',';
    oss << "\"captureAcquireOk\":" << c.capture_acquire_ok << ',';
    oss << "\"captureAcquireFailed\":" << c.capture_acquire_failed << ',';
    oss << "\"bgrPublished\":" << c.bgr_published << ',';
    oss << "\"bgrDeferredMaterialized\":" << c.bgr_deferred_materialized << ',';
    oss << "\"previewEnqueued\":" << c.preview_enqueued << ',';
    oss << "\"previewQueueOverwritten\":" << c.preview_queue_overwritten << ',';
    oss << "\"previewDequeued\":" << c.preview_dequeued << ',';
    oss << "\"previewRealFrameSubmitted\":" << c.preview_real_frame_submitted << ',';
    oss << "\"previewSyntheticFrameSubmitted\":" << c.preview_synthetic_frame_submitted << ',';
    oss << "\"previewDropped\":" << c.preview_dropped << ',';
    oss << "\"previewMissedDeadline\":" << c.preview_missed_deadline << ',';
    oss << "\"previewTouchPreempted\":" << c.preview_touch_preempted << ',';
    oss << "\"previewDrainTimeouts\":" << c.preview_drain_timeouts << ',';
    oss << "\"lateCallbacks\":" << c.late_callbacks << ',';
    oss << "\"generationMismatches\":" << c.generation_mismatches << ',';
    oss << "\"maxConcurrentHeldImages\":" << c.max_concurrent_held_images << ',';
    oss << "\"extraHardwareBufferRefsPeak\":" << c.extra_hw_buffer_refs_peak << ',';
    oss << "\"unknownPresentCount\":" << c.unknown_present_count << ',';
    oss << "\"eglErrors\":" << c.egl_errors << ',';
    oss << "\"bufferRemovedEvents\":" << c.buffer_removed_events << ',';
    oss << "\"dropReasons\":{";
    bool firstReason = true;
    for (size_t i = 1; i < static_cast<size_t>(DropReason::kCount); ++i) {
        if (c.drop_reasons[i] == 0) {
            continue;
        }
        if (!firstReason) {
            oss << ',';
        }
        firstReason = false;
        AppendJsonString(oss, DropReasonName(static_cast<DropReason>(i)));
        oss << ':' << c.drop_reasons[i];
    }
    oss << "}},";

    oss << "\"ringBuffer\":{\"capacity\":" << snap.ring_capacity
        << ",\"recordedCount\":" << snap.frames.size()
        << ",\"droppedSamples\":" << snap.ring_dropped_samples << "},";

    oss << "\"frames\":[";
    for (size_t i = 0; i < snap.frames.size(); ++i) {
        const PreviewFrameRecord &r = snap.frames[i];
        if (i > 0) {
            oss << ',';
        }
        oss << '{';
        oss << "\"runId\":" << r.id.run_id << ',';
        oss << "\"displayGeneration\":" << r.id.display_generation << ',';
        oss << "\"surfaceEpoch\":" << r.id.surface_epoch << ',';
        oss << "\"captureSeq\":";
        AppendInt64OrNull(oss, r.id.capture_seq);
        oss << ',';
        oss << "\"modeEpoch\":" << r.id.mode_epoch << ',';
        oss << "\"frameType\":";
        AppendJsonString(oss, TelemetryFrameTypeName(r.frame_type));
        oss << ',';
        oss << "\"sourceTimestampNs\":";
        AppendInt64OrNull(oss, r.source_timestamp_ns);
        oss << ',';
        oss << "\"acquireMonotonicNs\":";
        AppendInt64OrNull(oss, r.acquire_monotonic_ns);
        oss << ',';
        oss << "\"bgrPublishMonotonicNs\":";
        AppendInt64OrNull(oss, r.bgr_publish_monotonic_ns);
        oss << ',';
        oss << "\"enqueueMonotonicNs\":";
        AppendInt64OrNull(oss, r.enqueue_monotonic_ns);
        oss << ',';
        oss << "\"dequeueMonotonicNs\":";
        AppendInt64OrNull(oss, r.dequeue_monotonic_ns);
        oss << ',';
        oss << "\"targetDeadlineMonotonicNs\":";
        AppendInt64OrNull(oss, r.target_deadline_monotonic_ns);
        oss << ',';
        oss << "\"swapStartMonotonicNs\":";
        AppendInt64OrNull(oss, r.swap_start_monotonic_ns);
        oss << ',';
        oss << "\"swapEndMonotonicNs\":";
        AppendInt64OrNull(oss, r.swap_end_monotonic_ns);
        oss << ',';
        oss << "\"actualPresentMonotonicNs\":";
        AppendInt64OrNull(oss, r.actual_present_monotonic_ns);
        oss << ',';
        oss << "\"contentHash\":";
        if (r.has_content_hash) {
            char hexBuf[24];
            std::snprintf(hexBuf, sizeof(hexBuf), "0x%016llx",
                          static_cast<unsigned long long>(r.content_hash));
            AppendJsonString(oss, hexBuf);
        } else {
            oss << "null";
        }
        oss << ',';
        oss << "\"colorDataSpace\":";
        AppendJsonString(oss, DataSpaceName(r.color_dataspace));
        oss << ',';
        oss << "\"heldImagesAtAcquire\":";
        AppendInt32OrNull(oss, r.held_images_at_acquire);
        oss << ',';
        oss << "\"extraHwBufferRefs\":";
        AppendInt32OrNull(oss, r.extra_hw_buffer_refs);
        oss << ',';
        oss << "\"dropReason\":";
        AppendJsonString(oss, DropReasonName(r.drop_reason));
        oss << ',';
        oss << "\"eglError\":" << r.egl_error;
        oss << '}';
    }
    oss << "]}";
    return oss.str();
}

size_t PendingPresentQueue::CollectActiveIndicesSorted(size_t out_indices[kCapacity]) const {
    size_t count = 0;
    for (size_t i = 0; i < kCapacity; ++i) {
        if (!entries_[i].active) {
            continue;
        }
        size_t pos = count;
        while (pos > 0 && entries_[out_indices[pos - 1]].insert_order > entries_[i].insert_order) {
            out_indices[pos] = out_indices[pos - 1];
            --pos;
        }
        out_indices[pos] = i;
        ++count;
    }
    return count;
}

void PendingPresentQueue::Enqueue(uint64_t frame_id,
                                  uint64_t session_epoch,
                                  const PreviewFrameRecord &record,
                                  PreviewTelemetryCollector &telemetry) {
    const uint64_t current_epoch = telemetry.SessionEpoch();
    if (session_epoch != current_epoch) {
        return;
    }

    // Prefer an empty slot or any slot belonging to a stale telemetry session (drop without logging).
    size_t target_idx = kCapacity;
    for (size_t i = 0; i < kCapacity; ++i) {
        if (!entries_[i].active) {
            target_idx = i;
            break;
        }
        if (entries_[i].session_epoch != current_epoch) {
            entries_[i].active = false;
            target_idx = i;
            break;
        }
    }

    if (target_idx == kCapacity) {
        // All slots belong to the current session: evict the oldest entry by insert_order.
        size_t oldest_idx = 0;
        for (size_t i = 1; i < kCapacity; ++i) {
            if (entries_[i].insert_order < entries_[oldest_idx].insert_order) {
                oldest_idx = i;
            }
        }
        if (telemetry.IsEnabled() && telemetry.SessionEpoch() == entries_[oldest_idx].session_epoch) {
            entries_[oldest_idx].record.actual_present_monotonic_ns = kUnknownInt64;
            telemetry.OnPreviewRealFrameSubmitted(false);
            telemetry.RecordFrame(entries_[oldest_idx].record);
        }
        target_idx = oldest_idx;
    }

    Entry &slot = entries_[target_idx];
    slot.active = true;
    slot.frame_id = frame_id;
    slot.session_epoch = session_epoch;
    slot.insert_order = next_insert_order_++;
    slot.retries = 0;
    slot.record = record;
}

void PendingPresentQueue::FlushAsUnknown(PreviewTelemetryCollector &telemetry) {
    const uint64_t current_epoch = telemetry.SessionEpoch();
    const bool telemetry_on = telemetry.IsEnabled();

    size_t order_idx[kCapacity]{};
    const size_t active_count = CollectActiveIndicesSorted(order_idx);
    for (size_t i = 0; i < active_count; ++i) {
        Entry &entry = entries_[order_idx[i]];
        const uint64_t entry_epoch = entry.session_epoch;
        entry.active = false;
        if (telemetry_on && entry_epoch == current_epoch && telemetry.SessionEpoch() == entry_epoch) {
            entry.record.actual_present_monotonic_ns = kUnknownInt64;
            telemetry.OnPreviewRealFrameSubmitted(false);
            telemetry.RecordFrame(entry.record);
        }
    }
}

void PendingPresentQueue::ClearAll() {
    for (auto &entry : entries_) {
        entry.active = false;
    }
}

size_t PendingPresentQueue::ActiveCount() const {
    size_t count = 0;
    for (const auto &entry : entries_) {
        if (entry.active) {
            ++count;
        }
    }
    return count;
}

PreviewTelemetryCollector &GetPreviewTelemetry() {
    static PreviewTelemetryCollector instance;
    return instance;
}

}  // namespace petit::preview
