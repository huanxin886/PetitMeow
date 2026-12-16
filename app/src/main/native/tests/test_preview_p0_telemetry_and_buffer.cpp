#include "preview_contract.h"
#include "preview_telemetry.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <new>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace petit::preview;

// Lightweight global allocation counter scoped to single-threaded zero-alloc assertions.
std::atomic<bool> g_track_allocs{false};
std::atomic<uint64_t> g_alloc_count{0};

}  // namespace

void *operator new(std::size_t size) {
    if (g_track_allocs.load(std::memory_order_relaxed)) {
        g_alloc_count.fetch_add(1, std::memory_order_relaxed);
    }
    void *ptr = std::malloc(size == 0 ? 1 : size);
    if (!ptr) {
        throw std::bad_alloc();
    }
    return ptr;
}

void *operator new[](std::size_t size) {
    return ::operator new(size);
}

void operator delete(void *ptr) noexcept {
    std::free(ptr);
}

void operator delete(void *ptr, std::size_t) noexcept {
    std::free(ptr);
}

void operator delete[](void *ptr) noexcept {
    std::free(ptr);
}

void operator delete[](void *ptr, std::size_t) noexcept {
    std::free(ptr);
}

namespace {

void Fail(const char *file, int line, const std::string &msg) {
    std::ostringstream oss;
    oss << file << ":" << line << ": " << msg;
    throw std::runtime_error(oss.str());
}

#define CHECK_TRUE(cond)                                                               \
    do {                                                                               \
        if (!(cond)) {                                                                 \
            Fail(__FILE__, __LINE__, std::string("CHECK_TRUE failed: ") + #cond);      \
        }                                                                              \
    } while (0)

#define CHECK_EQ(a, b)                                                                 \
    do {                                                                               \
        const auto _va = (a);                                                          \
        const auto _vb = (b);                                                          \
        if (!(_va == _vb)) {                                                           \
            std::ostringstream _oss;                                                   \
            _oss << "CHECK_EQ failed: " << #a << " (" << _va << ") != " << #b          \
                 << " (" << _vb << ")";                                                \
            Fail(__FILE__, __LINE__, _oss.str());                                      \
        }                                                                              \
    } while (0)

uint64_t ComputeBgrHash(const std::vector<uint8_t> &bgr) {
    uint64_t h = 14695981039346656037ULL;
    for (uint8_t v : bgr) {
        h = (h ^ static_cast<uint8_t>(v & 0xF8)) * 1099598103ULL;
    }
    return h;
}

std::vector<uint8_t> MakeSyntheticRgbaFrame(int width, int height, int64_t seq) {
    std::vector<uint8_t> rgba(static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
    const uint8_t tagR = static_cast<uint8_t>((seq * 37 + 17) & 0xFF);
    const uint8_t tagG = static_cast<uint8_t>((seq * 73 + 41) & 0xFF);
    const uint8_t tagB = static_cast<uint8_t>((seq * 113 + 89) & 0xFF);
    for (int y = 0; y < height; ++y) {
        for (int x = 0; x < width; ++x) {
            const size_t idx = (static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)) * 4u;
            rgba[idx + 0] = static_cast<uint8_t>((tagR + x * 3) & 0xFF);
            rgba[idx + 1] = static_cast<uint8_t>((tagG + y * 5) & 0xFF);
            rgba[idx + 2] = static_cast<uint8_t>((tagB + x + y) & 0xFF);
            rgba[idx + 3] = 255;
        }
    }
    return rgba;
}

std::vector<uint8_t> ConvertRgbaToBgr(const std::vector<uint8_t> &rgba) {
    const size_t pixels = rgba.size() / 4u;
    std::vector<uint8_t> bgr(pixels * 3u);
    for (size_t i = 0; i < pixels; ++i) {
        bgr[i * 3u + 0] = rgba[i * 4u + 2];
        bgr[i * 3u + 1] = rgba[i * 4u + 1];
        bgr[i * 3u + 2] = rgba[i * 4u + 0];
    }
    return bgr;
}

// Deterministic simulator mirroring AImageReader(maxImages=5) + 1-slot preview + deferred BGR.
struct SimulatedSlot {
    int slot_id = -1;
    int aimage_refs = 0;
    int extra_hw_refs = 0;
    int64_t written_seq = 0;
    std::vector<uint8_t> rgba_pixels;
};

struct SimulatedImage {
    int slot_id = -1;
    int64_t seq = 0;
    int64_t source_ts_ns = kUnknownInt64;
    FrameIdentity id{};
    bool deleted = false;
};

class SimulatedCapturePipeline {
public:
    SimulatedCapturePipeline(int max_images, int width, int height, PreviewTelemetryCollector &telemetry)
        : width_(width), height_(height), telemetry_(telemetry) {
        slots_.resize(static_cast<size_t>(max_images));
        for (int i = 0; i < max_images; ++i) {
            slots_[static_cast<size_t>(i)].slot_id = i;
        }
    }

    bool ProduceAndCallback(int64_t source_ts_ns, int64_t now_ns, bool allow_overwrite_extra_ref_slot) {
        telemetry_.OnCaptureCallback();
        if (closing_) {
            telemetry_.OnLateCallback();
            return false;
        }

        const int slot_idx = FindWritableSlot(allow_overwrite_extra_ref_slot);
        if (slot_idx < 0) {
            telemetry_.OnCaptureAcquireFailed(DropReason::kAcquireFailed);
            return false;
        }

        ++next_seq_;
        SimulatedSlot &slot = slots_[static_cast<size_t>(slot_idx)];
        const bool was_extra_referenced = (slot.extra_hw_refs > 0);
        slot.written_seq = next_seq_;
        slot.rgba_pixels = MakeSyntheticRgbaFrame(width_, height_, next_seq_);
        if (was_extra_referenced) {
            // Producer reused underlying GraphicBuffer while consumer still held extra AHardwareBuffer ref.
            telemetry_.OnBufferRemovedEvent();
        }

        slot.aimage_refs += 1;
        const int32_t held = telemetry_.OnImageAcquired();
        telemetry_.OnCaptureAcquireSuccess();

        auto *img = new SimulatedImage();
        img->slot_id = slot_idx;
        img->seq = next_seq_;
        img->source_ts_ns = source_ts_ns;
        img->id.run_id = run_id_;
        img->id.display_generation = display_generation_;
        img->id.surface_epoch = surface_epoch_;
        img->id.capture_seq = next_seq_;
        img->id.mode_epoch = mode_epoch_;

        int64_t bgr_publish_ns = kUnknownInt64;
        if (bgr_consumer_active_) {
            last_bgr_pixels_ = ConvertRgbaToBgr(slot.rgba_pixels);
            last_bgr_seq_ = next_seq_;
            bgr_publish_ns = now_ns + 500000;
            telemetry_.OnBgrPublished(false);
        } else {
            if (deferred_slot_idx_ >= 0) {
                slots_[static_cast<size_t>(deferred_slot_idx_)].extra_hw_refs -= 1;
                telemetry_.OnExtraHwBufferRefReleased();
            }
            slot.extra_hw_refs += 1;
            telemetry_.OnExtraHwBufferRefAcquired();
            deferred_slot_idx_ = slot_idx;
            deferred_seq_ = next_seq_;
            deferred_generation_ = display_generation_;
        }

        PreviewFrameRecord rec{};
        rec.id = img->id;
        rec.frame_type = TelemetryFrameType::kReal;
        rec.source_timestamp_ns = source_ts_ns;
        rec.acquire_monotonic_ns = now_ns;
        rec.bgr_publish_monotonic_ns = bgr_publish_ns;
        rec.held_images_at_acquire = held;
        rec.extra_hw_buffer_refs = telemetry_.CurrentExtraHwBufferRefs();

        if (!preview_enabled_) {
            rec.drop_reason = DropReason::kPreviewDisabled;
            telemetry_.RecordFrame(rec);
            ReleaseImage(img);
            return true;
        }

        // 1-slot latest-wins overwrite queue.
        if (queued_image_ != nullptr) {
            queued_record_.drop_reason = DropReason::kQueueOverwritten;
            telemetry_.OnPreviewQueueOverwritten();
            telemetry_.RecordFrame(queued_record_);
            ReleaseImage(queued_image_);
            queued_image_ = nullptr;
        }
        rec.enqueue_monotonic_ns = now_ns + 600000;
        queued_image_ = img;
        queued_record_ = rec;
        telemetry_.OnPreviewEnqueued();
        return true;
    }

    bool StartRenderNext(int64_t now_ns) {
        if (rendering_image_ != nullptr || queued_image_ == nullptr) {
            return false;
        }
        SimulatedImage *img = queued_image_;
        PreviewFrameRecord rec = queued_record_;
        queued_image_ = nullptr;
        telemetry_.OnPreviewDequeued();
        rec.dequeue_monotonic_ns = now_ns;

        if (img->id.display_generation != display_generation_) {
            rec.drop_reason = DropReason::kStaleGeneration;
            telemetry_.OnPreviewDropped(DropReason::kStaleGeneration);
            telemetry_.RecordFrame(rec);
            ReleaseImage(img);
            return false;
        }
        if (img->id.surface_epoch != surface_epoch_) {
            rec.drop_reason = DropReason::kStaleSurfaceEpoch;
            telemetry_.OnPreviewDropped(DropReason::kStaleSurfaceEpoch);
            telemetry_.RecordFrame(rec);
            ReleaseImage(img);
            return false;
        }
        if (img->id.mode_epoch != mode_epoch_) {
            rec.drop_reason = DropReason::kStaleModeEpoch;
            telemetry_.OnPreviewDropped(DropReason::kStaleModeEpoch);
            telemetry_.RecordFrame(rec);
            ReleaseImage(img);
            return false;
        }

        rendering_image_ = img;
        rendering_record_ = rec;
        rendering_record_.swap_start_monotonic_ns = now_ns + 200000;
        return true;
    }

    bool FinishRender(int64_t now_ns, bool has_present_time, int64_t present_ns) {
        if (rendering_image_ == nullptr) {
            return false;
        }
        rendering_record_.swap_end_monotonic_ns = now_ns;
        rendering_record_.actual_present_monotonic_ns = has_present_time ? present_ns : kUnknownInt64;
        telemetry_.OnPreviewRealFrameSubmitted(has_present_time);
        telemetry_.RecordFrame(rendering_record_);
        ReleaseImage(rendering_image_);
        rendering_image_ = nullptr;
        return true;
    }

    bool MaterializeDeferredBgr(int64_t &out_seq, std::vector<uint8_t> &out_bgr) {
        if (deferred_slot_idx_ < 0) {
            return false;
        }
        const int idx = deferred_slot_idx_;
        const int64_t seq = deferred_seq_;
        const int64_t gen = deferred_generation_;
        deferred_slot_idx_ = -1;
        deferred_seq_ = 0;
        deferred_generation_ = 0;

        bool materialized = false;
        if (gen == display_generation_) {
            out_bgr = ConvertRgbaToBgr(slots_[static_cast<size_t>(idx)].rgba_pixels);
            out_seq = seq;
            last_bgr_pixels_ = out_bgr;
            last_bgr_seq_ = seq;
            telemetry_.OnBgrPublished(true);
            materialized = true;
        }
        slots_[static_cast<size_t>(idx)].extra_hw_refs -= 1;
        telemetry_.OnExtraHwBufferRefReleased();
        return materialized;
    }

    void ClearDeferred() {
        if (deferred_slot_idx_ >= 0) {
            slots_[static_cast<size_t>(deferred_slot_idx_)].extra_hw_refs -= 1;
            telemetry_.OnExtraHwBufferRefReleased();
            deferred_slot_idx_ = -1;
            deferred_seq_ = 0;
            deferred_generation_ = 0;
        }
    }

    bool DrainAndReleaseReader(bool render_stalled_past_timeout) {
        closing_ = true;
        ClearDeferred();
        if (queued_image_ != nullptr) {
            queued_record_.drop_reason = DropReason::kDrainOrShutdown;
            telemetry_.OnPreviewDropped(DropReason::kDrainOrShutdown);
            telemetry_.RecordFrame(queued_record_);
            ReleaseImage(queued_image_);
            queued_image_ = nullptr;
        }
        if (rendering_image_ != nullptr && render_stalled_past_timeout) {
            telemetry_.OnDrainTimeout();
            // Reader must be retained while render thread holds AImage to avoid UAF.
            reader_deleted_ = false;
            return false;
        }
        if (rendering_image_ != nullptr) {
            FinishRender(PreviewTelemetryCollector::MonotonicNowNs(), false, kUnknownInt64);
        }
        reader_deleted_ = true;
        return true;
    }

    void SetBgrConsumerActive(bool active) { bgr_consumer_active_ = active; }
    void SetPreviewEnabled(bool enabled) { preview_enabled_ = enabled; }
    void SetDisplayGeneration(int64_t gen) { display_generation_ = gen; }
    void BumpSurfaceEpoch() { ++surface_epoch_; }
    void BumpModeEpoch() { ++mode_epoch_; }
    void SetClosing(bool closing) { closing_ = closing; }
    bool IsReaderDeleted() const { return reader_deleted_; }
    int TotalActiveAImageRefs() const {
        int sum = 0;
        for (const auto &s : slots_) {
            sum += s.aimage_refs;
        }
        return sum;
    }
    int TotalExtraHwRefs() const {
        int sum = 0;
        for (const auto &s : slots_) {
            sum += s.extra_hw_refs;
        }
        return sum;
    }

private:
    int FindWritableSlot(bool allow_overwrite_extra_ref_slot) {
        // First prefer slots with neither AImage nor extra HWB references.
        for (size_t i = 0; i < slots_.size(); ++i) {
            const size_t idx = (next_slot_cursor_ + i) % slots_.size();
            if (slots_[idx].aimage_refs == 0 && slots_[idx].extra_hw_refs == 0) {
                next_slot_cursor_ = (idx + 1) % slots_.size();
                return static_cast<int>(idx);
            }
        }
        if (allow_overwrite_extra_ref_slot) {
            // Models a producer reusing a slot after AImage_delete even if an extra AHardwareBuffer ref exists.
            for (size_t i = 0; i < slots_.size(); ++i) {
                const size_t idx = (next_slot_cursor_ + i) % slots_.size();
                if (slots_[idx].aimage_refs == 0) {
                    next_slot_cursor_ = (idx + 1) % slots_.size();
                    return static_cast<int>(idx);
                }
            }
        }
        return -1;
    }

    void ReleaseImage(SimulatedImage *img) {
        CHECK_TRUE(img != nullptr);
        CHECK_TRUE(!img->deleted);
        img->deleted = true;
        slots_[static_cast<size_t>(img->slot_id)].aimage_refs -= 1;
        CHECK_TRUE(slots_[static_cast<size_t>(img->slot_id)].aimage_refs >= 0);
        telemetry_.OnImageReleased();
        delete img;
    }

    int width_ = 0;
    int height_ = 0;
    PreviewTelemetryCollector &telemetry_;
    std::vector<SimulatedSlot> slots_;
    size_t next_slot_cursor_ = 0;
    uint64_t run_id_ = 1;
    int64_t display_generation_ = 1;
    uint64_t surface_epoch_ = 1;
    uint64_t mode_epoch_ = 1;
    int64_t next_seq_ = 0;
    bool closing_ = false;
    bool bgr_consumer_active_ = true;
    bool preview_enabled_ = true;
    bool reader_deleted_ = false;

    SimulatedImage *queued_image_ = nullptr;
    PreviewFrameRecord queued_record_{};
    SimulatedImage *rendering_image_ = nullptr;
    PreviewFrameRecord rendering_record_{};

    int deferred_slot_idx_ = -1;
    int64_t deferred_seq_ = 0;
    int64_t deferred_generation_ = 0;
    std::vector<uint8_t> last_bgr_pixels_;
    int64_t last_bgr_seq_ = 0;
};

void TestTelemetryDisabledZeroAllocAndOverheadComparison() {
    PreviewTelemetryCollector collector;
    CHECK_TRUE(!collector.IsEnabled());

    PreviewFrameRecord sample{};
    sample.id = FrameIdentity{1, 1, 1, 1, 1};
    sample.acquire_monotonic_ns = 1000000;

    constexpr int kIterations = 20000;
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_release);
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; ++i) {
        collector.OnCaptureCallback();
        collector.OnCaptureAcquireSuccess();
        collector.OnBgrPublished(false);
        collector.OnPreviewEnqueued();
        collector.OnPreviewDequeued();
        collector.OnPreviewRealFrameSubmitted(false);
        sample.id.capture_seq = i + 1;
        collector.RecordFrame(sample);
    }
    const auto t1 = std::chrono::steady_clock::now();
    g_track_allocs.store(false, std::memory_order_release);
    const uint64_t off_allocs = g_alloc_count.load(std::memory_order_relaxed);
    const auto off_us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();

    CHECK_EQ(off_allocs, 0ULL);
    const TelemetrySnapshot off_snap = collector.Snapshot();
    CHECK_EQ(off_snap.ring_capacity, 0u);
    CHECK_EQ(off_snap.frames.size(), 0u);
    CHECK_EQ(off_snap.counters.capture_callbacks, 0ULL);
    CHECK_EQ(off_snap.counters.preview_real_frame_submitted, 0ULL);

    // Enable with bounded ring and verify zero per-frame allocations after initial ring setup.
    collector.SetEnabled(true, 128);
    g_alloc_count.store(0, std::memory_order_relaxed);
    g_track_allocs.store(true, std::memory_order_release);
    const auto t2 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIterations; ++i) {
        collector.OnCaptureCallback();
        collector.OnCaptureAcquireSuccess();
        collector.OnBgrPublished(false);
        collector.OnPreviewEnqueued();
        collector.OnPreviewDequeued();
        collector.OnPreviewRealFrameSubmitted(false);
        sample.id.capture_seq = i + 1;
        collector.RecordFrame(sample);
    }
    const auto t3 = std::chrono::steady_clock::now();
    g_track_allocs.store(false, std::memory_order_release);
    const uint64_t on_allocs = g_alloc_count.load(std::memory_order_relaxed);
    const auto on_us = std::chrono::duration_cast<std::chrono::microseconds>(t3 - t2).count();

    CHECK_EQ(on_allocs, 0ULL);
    const TelemetrySnapshot on_snap = collector.Snapshot();
    CHECK_EQ(on_snap.ring_capacity, 128u);
    CHECK_EQ(on_snap.frames.size(), 128u);
    CHECK_EQ(on_snap.ring_dropped_samples, static_cast<uint64_t>(kIterations - 128));

    std::cout << "[BENCH] telemetry " << kIterations << " frames: OFF=" << off_us
              << "us (allocs=" << off_allocs << "), ON=" << on_us
              << "us (hot-path allocs=" << on_allocs << ")\n";
}

void TestBoundedRingAndDisableCleanup() {
    PreviewTelemetryCollector collector;
    collector.SetEnabled(true, 16);

    for (int i = 1; i <= 45; ++i) {
        PreviewFrameRecord rec{};
        rec.id = FrameIdentity{7, 2, 3, i, 1};
        rec.acquire_monotonic_ns = i * 1000000LL;
        collector.RecordFrame(rec);
    }

    const TelemetrySnapshot snap = collector.Snapshot();
    CHECK_EQ(snap.ring_capacity, 16u);
    CHECK_EQ(snap.frames.size(), 16u);
    CHECK_EQ(snap.ring_dropped_samples, 29ULL);
    CHECK_EQ(snap.frames.front().id.capture_seq, 30LL);
    CHECK_EQ(snap.frames.back().id.capture_seq, 45LL);

    collector.SetEnabled(false);
    CHECK_TRUE(!collector.IsEnabled());
    const TelemetrySnapshot after_off = collector.Snapshot();
    CHECK_EQ(after_off.ring_capacity, 0u);
    CHECK_EQ(after_off.frames.size(), 0u);
}

void TestJsonSchemaAndUnknownFieldsNeverZeroFilled() {
    PreviewTelemetryCollector collector;
    collector.SetEnabled(true, 32);
    collector.SetSessionMetadata(ExperimentGroup::kA1Passthrough, 1280, 720, 0.0, false);
    collector.SetIdentityEpochs(11, 4, 2, 1);
    collector.SetCapabilities(false, false, false);

    collector.OnCaptureCallback();
    collector.OnCaptureAcquireSuccess();
    collector.OnCaptureCallback();
    collector.OnCaptureAcquireSuccess();
    collector.OnBgrPublished(false);  // 2 acquired, 1 BGR published, 1 preview submitted
    collector.OnPreviewEnqueued();
    collector.OnPreviewDequeued();
    collector.OnPreviewRealFrameSubmitted(false);

    PreviewFrameRecord rec{};
    rec.id = FrameIdentity{11, 4, 2, 1, 1};
    rec.frame_type = TelemetryFrameType::kReal;
    rec.source_timestamp_ns = kUnknownInt64;
    rec.acquire_monotonic_ns = 100000000LL;
    rec.bgr_publish_monotonic_ns = 100500000LL;
    rec.enqueue_monotonic_ns = 100600000LL;
    rec.dequeue_monotonic_ns = 101000000LL;
    rec.target_deadline_monotonic_ns = kUnknownInt64;
    rec.swap_start_monotonic_ns = 101100000LL;
    rec.swap_end_monotonic_ns = 102000000LL;
    rec.actual_present_monotonic_ns = kUnknownInt64;
    rec.has_content_hash = false;
    rec.color_dataspace = 0;
    rec.held_images_at_acquire = 1;
    rec.extra_hw_buffer_refs = 0;
    collector.RecordFrame(rec);

    const std::string json = collector.ExportSummaryJson();
    CHECK_TRUE(json.find("\"schemaVersion\":1") != std::string::npos);
    CHECK_TRUE(json.find("\"group\":\"A1\"") != std::string::npos);
    CHECK_TRUE(json.find("\"displayRefreshHz\":null") != std::string::npos);
    CHECK_TRUE(json.find("\"deviceStatus\":\"PENDING_DEVICE\"") != std::string::npos);
    CHECK_TRUE(json.find("\"isRealDevice\":false") != std::string::npos);
    CHECK_TRUE(json.find("\"captureAcquireOk\":2") != std::string::npos);
    CHECK_TRUE(json.find("\"bgrPublished\":1") != std::string::npos);
    CHECK_TRUE(json.find("\"previewRealFrameSubmitted\":1") != std::string::npos);
    CHECK_TRUE(json.find("\"previewSyntheticFrameSubmitted\":0") != std::string::npos);
    CHECK_TRUE(json.find("\"unknownPresentCount\":1") != std::string::npos);
    CHECK_TRUE(json.find("\"sourceTimestampNs\":null") != std::string::npos);
    CHECK_TRUE(json.find("\"targetDeadlineMonotonicNs\":null") != std::string::npos);
    CHECK_TRUE(json.find("\"actualPresentMonotonicNs\":null") != std::string::npos);
    CHECK_TRUE(json.find("\"contentHash\":null") != std::string::npos);
    CHECK_TRUE(json.find("\"colorDataSpace\":\"unknown\"") != std::string::npos);
}

void TestHeldImageBudgetAndLatestWinsOverwrite() {
    PreviewTelemetryCollector collector;
    collector.SetEnabled(true, 64);

    SimulatedCapturePipeline pipe(5, 16, 16, collector);
    // Frame 1 arrives and starts slow render.
    CHECK_TRUE(pipe.ProduceAndCallback(100000000LL, 200000000LL, false));
    CHECK_TRUE(pipe.StartRenderNext(201000000LL));

    // Burst of 4 new frames arrives while frame 1 is still rendering.
    // 1-slot latest-wins queue must overwrite older queued frames so held images never exceed 2.
    for (int i = 2; i <= 5; ++i) {
        CHECK_TRUE(pipe.ProduceAndCallback(i * 33333333LL, 200000000LL + i * 2000000LL, false));
        CHECK_TRUE(collector.CurrentHeldImages() <= 2);
    }

    CHECK_TRUE(pipe.FinishRender(215000000LL, false, kUnknownInt64));
    CHECK_TRUE(pipe.StartRenderNext(216000000LL));
    CHECK_TRUE(pipe.FinishRender(220000000LL, false, kUnknownInt64));

    const TelemetrySnapshot snap = collector.Snapshot();
    CHECK_EQ(snap.counters.capture_acquire_ok, 5ULL);
    CHECK_EQ(snap.counters.preview_queue_overwritten, 3ULL);
    CHECK_EQ(snap.counters.preview_real_frame_submitted, 2ULL);
    // Transient overlap during overwrite is 3 (1 rendering + 1 queued + 1 newly acquired before release),
    // while steady-state held images after each callback stays <= 2 (leaving >= 3 slots in maxImages=5).
    CHECK_EQ(snap.counters.max_concurrent_held_images, 3);
    CHECK_EQ(collector.CurrentHeldImages(), 0);
    CHECK_EQ(pipe.TotalActiveAImageRefs(), 0);
}

void TestDrainTimeoutLateCallbackAndGenerationMismatch() {
    PreviewTelemetryCollector collector;
    collector.SetEnabled(true, 64);

    SimulatedCapturePipeline pipe(5, 16, 16, collector);
    // 1) Generation mismatch dropped before rendering.
    CHECK_TRUE(pipe.ProduceAndCallback(10000000LL, 10000000LL, false));
    pipe.SetDisplayGeneration(2);
    CHECK_TRUE(!pipe.StartRenderNext(12000000LL));

    // 2) Surface epoch mismatch dropped before rendering.
    CHECK_TRUE(pipe.ProduceAndCallback(20000000LL, 20000000LL, false));
    pipe.BumpSurfaceEpoch();
    CHECK_TRUE(!pipe.StartRenderNext(22000000LL));

    // 3) Mode epoch mismatch dropped before rendering.
    CHECK_TRUE(pipe.ProduceAndCallback(30000000LL, 30000000LL, false));
    pipe.BumpModeEpoch();
    CHECK_TRUE(!pipe.StartRenderNext(32000000LL));

    // 4) Stalled render triggers 500ms drain timeout -> reader must NOT be deleted.
    CHECK_TRUE(pipe.ProduceAndCallback(40000000LL, 40000000LL, false));
    CHECK_TRUE(pipe.StartRenderNext(41000000LL));
    CHECK_TRUE(pipe.ProduceAndCallback(50000000LL, 50000000LL, false));  // queued
    CHECK_TRUE(!pipe.DrainAndReleaseReader(true));
    CHECK_TRUE(!pipe.IsReaderDeleted());

    // 5) Late callback after closing rejected without touching reader.
    CHECK_TRUE(!pipe.ProduceAndCallback(60000000LL, 60000000LL, false));

    // 6) Once stalled render finishes, subsequent drain deletes reader cleanly.
    CHECK_TRUE(pipe.FinishRender(600000000LL, false, kUnknownInt64));
    CHECK_TRUE(pipe.DrainAndReleaseReader(false));
    CHECK_TRUE(pipe.IsReaderDeleted());

    const TelemetrySnapshot snap = collector.Snapshot();
    CHECK_EQ(snap.counters.generation_mismatches, 1ULL);
    CHECK_EQ(snap.counters.preview_drain_timeouts, 1ULL);
    CHECK_EQ(snap.counters.late_callbacks, 1ULL);
    CHECK_EQ(snap.counters.drop_reasons[static_cast<size_t>(DropReason::kStaleGeneration)], 1ULL);
    CHECK_EQ(snap.counters.drop_reasons[static_cast<size_t>(DropReason::kStaleSurfaceEpoch)], 1ULL);
    CHECK_EQ(snap.counters.drop_reasons[static_cast<size_t>(DropReason::kStaleModeEpoch)], 1ULL);
    CHECK_EQ(snap.counters.drop_reasons[static_cast<size_t>(DropReason::kDrainTimeout)], 1ULL);
    CHECK_EQ(snap.counters.drop_reasons[static_cast<size_t>(DropReason::kLateCallback)], 1ULL);
    CHECK_EQ(collector.CurrentHeldImages(), 0);
}

void TestDeferredBgrConsistencyAndBufferReuseRiskDetection() {
    // Subcase A: non-reused slot -> deferred BGR materialization preserves exact pixels and seq.
    {
        PreviewTelemetryCollector collector;
        collector.SetEnabled(true, 64);

        SimulatedCapturePipeline pipe(5, 16, 16, collector);
        pipe.SetPreviewEnabled(false);
        pipe.SetBgrConsumerActive(false);

        for (int i = 1; i <= 10; ++i) {
            CHECK_TRUE(pipe.ProduceAndCallback(i * 33333333LL, i * 33333333LL, false));
        }
        CHECK_EQ(collector.CurrentExtraHwBufferRefs(), 1);
        CHECK_EQ(pipe.TotalExtraHwRefs(), 1);

        int64_t materialized_seq = -1;
        std::vector<uint8_t> materialized_bgr;
        CHECK_TRUE(pipe.MaterializeDeferredBgr(materialized_seq, materialized_bgr));
        CHECK_EQ(materialized_seq, 10LL);

        const std::vector<uint8_t> expected_bgr = ConvertRgbaToBgr(MakeSyntheticRgbaFrame(16, 16, 10));
        CHECK_EQ(materialized_bgr.size(), expected_bgr.size());
        CHECK_TRUE(std::memcmp(materialized_bgr.data(), expected_bgr.data(), expected_bgr.size()) == 0);
        CHECK_EQ(ComputeBgrHash(materialized_bgr), ComputeBgrHash(expected_bgr));

        const TelemetrySnapshot snap = collector.Snapshot();
        CHECK_EQ(snap.counters.extra_hw_buffer_refs_peak, 1);
        CHECK_EQ(snap.counters.bgr_published, 0ULL);
        CHECK_EQ(snap.counters.bgr_deferred_materialized, 1ULL);
        CHECK_EQ(collector.CurrentExtraHwBufferRefs(), 0);
        CHECK_EQ(pipe.TotalExtraHwRefs(), 0);
    }

    // Subcase B: simulates producer overwriting slot after AImage_delete while extra HWB ref is held.
    // Confirms our content-hash + sequence invariant detects pixel/seq mismatch and logs bufferRemoved.
    {
        PreviewTelemetryCollector collector;
        collector.SetEnabled(true, 64);

        // Single-slot pool forces reuse on second frame when allow_overwrite_extra_ref_slot == true.
        SimulatedCapturePipeline pipe(1, 16, 16, collector);
        pipe.SetPreviewEnabled(false);
        pipe.SetBgrConsumerActive(false);

        // Frame 1 acquires extra ref on slot 0.
        CHECK_TRUE(pipe.ProduceAndCallback(33333333LL, 33333333LL, false));
        // Switch BGR consumer back to active BEFORE frame 2 overwrites slot 0,
        // modeling a race where deferred slot 0 still holds seq=1 while producer reuses slot 0 for seq=2.
        pipe.SetBgrConsumerActive(true);
        CHECK_TRUE(pipe.ProduceAndCallback(66666666LL, 66666666LL, true));

        int64_t deferred_seq = -1;
        std::vector<uint8_t> deferred_bgr;
        CHECK_TRUE(pipe.MaterializeDeferredBgr(deferred_seq, deferred_bgr));
        CHECK_EQ(deferred_seq, 1LL);

        const std::vector<uint8_t> expected_seq1 = ConvertRgbaToBgr(MakeSyntheticRgbaFrame(16, 16, 1));
        const std::vector<uint8_t> expected_seq2 = ConvertRgbaToBgr(MakeSyntheticRgbaFrame(16, 16, 2));
        const bool mismatch_detected = ComputeBgrHash(deferred_bgr) != ComputeBgrHash(expected_seq1);
        const bool matches_overwritten_seq2 = ComputeBgrHash(deferred_bgr) == ComputeBgrHash(expected_seq2);

        CHECK_TRUE(mismatch_detected);
        CHECK_TRUE(matches_overwritten_seq2);
        const TelemetrySnapshot snap = collector.Snapshot();
        CHECK_EQ(snap.counters.buffer_removed_events, 1ULL);
        CHECK_EQ(collector.CurrentExtraHwBufferRefs(), 0);
    }
}

void TestPendingPresentQueueEpochIsolationAndOldestEviction() {
    // 1) A1 -> Reset -> B on the same surface must NOT leak A1 pending timestamps into B.
    {
        PreviewTelemetryCollector collector;
        PendingPresentQueue pending;
        collector.SetEnabled(true, 64);
        const uint64_t epochA1 = collector.SessionEpoch();

        for (int i = 1; i <= 3; ++i) {
            PreviewFrameRecord rec{};
            rec.id = FrameIdentity{1, 1, 1, i, 1};
            rec.acquire_monotonic_ns = i * 33333333LL;
            pending.Enqueue(static_cast<uint64_t>(100 + i), epochA1, rec, collector);
        }
        CHECK_EQ(pending.ActiveCount(), 3u);

        // Transition to B session via Reset() without detaching surface.
        collector.Reset();
        const uint64_t epochB = collector.SessionEpoch();
        CHECK_TRUE(epochB > epochA1);

        int queriedFrames = 0;
        pending.Poll(collector, [&](uint64_t, int64_t &outNs) {
            ++queriedFrames;
            outNs = 999999999LL;
            return PendingPresentQueue::QueryStatus::kReady;
        });
        CHECK_EQ(queriedFrames, 0);
        CHECK_EQ(pending.ActiveCount(), 0u);
        const TelemetrySnapshot snapAfterReset = collector.Snapshot();
        CHECK_EQ(snapAfterReset.frames.size(), 0u);
        CHECK_EQ(snapAfterReset.counters.preview_real_frame_submitted, 0ULL);

        // Enqueue a B frame, then toggle OFF -> ON and confirm stale B pending frame is also dropped.
        PreviewFrameRecord recB{};
        recB.id = FrameIdentity{1, 1, 1, 10, 2};
        pending.Enqueue(201, epochB, recB, collector);
        CHECK_EQ(pending.ActiveCount(), 1u);

        collector.SetEnabled(false);
        collector.SetEnabled(true, 64);
        pending.FlushAsUnknown(collector);
        CHECK_EQ(pending.ActiveCount(), 0u);
        CHECK_EQ(collector.Snapshot().frames.size(), 0u);
        CHECK_EQ(collector.Snapshot().counters.preview_real_frame_submitted, 0ULL);
    }

    // 2) Full queue evicts the oldest active entry by insert_order, not fixed slot [0].
    {
        PreviewTelemetryCollector collector;
        PendingPresentQueue pending;
        collector.SetEnabled(true, 64);
        const uint64_t epoch = collector.SessionEpoch();

        // Fill all 8 slots with frames 1..8.
        for (int i = 1; i <= 8; ++i) {
            PreviewFrameRecord rec{};
            rec.id = FrameIdentity{2, 1, 1, i, 1};
            pending.Enqueue(static_cast<uint64_t>(i), epoch, rec, collector);
        }
        CHECK_EQ(pending.ActiveCount(), 8u);

        // Retire frame 1 (occupying slot 0) as ready, then enqueue frame 9 into slot 0.
        pending.Poll(collector, [&](uint64_t frameId, int64_t &outNs) {
            if (frameId == 1) {
                outNs = 500000000LL;
                return PendingPresentQueue::QueryStatus::kReady;
            }
            return PendingPresentQueue::QueryStatus::kPending;
        });
        CHECK_EQ(pending.ActiveCount(), 7u);
        PreviewFrameRecord rec9{};
        rec9.id = FrameIdentity{2, 1, 1, 9, 1};
        pending.Enqueue(9, epoch, rec9, collector);
        CHECK_EQ(pending.ActiveCount(), 8u);

        // Enqueue frame 10 while full: slot 0 now holds newer frame 9, so frame 2 (oldest) must be evicted!
        PreviewFrameRecord rec10{};
        rec10.id = FrameIdentity{2, 1, 1, 10, 1};
        pending.Enqueue(10, epoch, rec10, collector);
        CHECK_EQ(pending.ActiveCount(), 8u);

        const TelemetrySnapshot midSnap = collector.Snapshot();
        CHECK_EQ(midSnap.frames.size(), 2u);
        CHECK_EQ(midSnap.frames[0].id.capture_seq, 1LL);
        CHECK_EQ(midSnap.frames[0].actual_present_monotonic_ns, 500000000LL);
        CHECK_EQ(midSnap.frames[1].id.capture_seq, 2LL);
        CHECK_EQ(midSnap.frames[1].actual_present_monotonic_ns, kUnknownInt64);

        // Flush remaining 8 entries (frames 3..10) in chronological insertion order.
        pending.FlushAsUnknown(collector);
        CHECK_EQ(pending.ActiveCount(), 0u);
        const TelemetrySnapshot finalSnap = collector.Snapshot();
        CHECK_EQ(finalSnap.frames.size(), 10u);
        for (size_t i = 0; i < 10; ++i) {
            CHECK_EQ(finalSnap.frames[i].id.capture_seq, static_cast<int64_t>(i + 1));
        }
    }
}

void TestClockDomainCalibrationAndGuardedModeResolution() {
    // 1) SourceClockDomainCalibrator requires 3 consecutive monotonic frames with bounded offset & drift.
    SourceClockDomainCalibrator cal;
    CHECK_EQ(cal.IsCalibrated(), false);
    CHECK_EQ(cal.Observe(1000000000LL, 1005000000LL), false);
    CHECK_EQ(cal.Observe(1033333333LL, 1039000000LL), false);
    CHECK_EQ(cal.Observe(1066666666LL, 1072000000LL), true);
    CHECK_EQ(cal.IsCalibrated(), true);

    // Non-monotonic timestamp resets calibration immediately.
    CHECK_EQ(cal.Observe(1066666666LL, 1100000000LL), false);
    CHECK_EQ(cal.IsCalibrated(), false);

    // Uncalibrated foreign clock domain (> 2s offset) never calibrates.
    CHECK_EQ(cal.Observe(1000000000LL, 9000000000LL), false);
    CHECK_EQ(cal.Observe(1033333333LL, 9033333333LL), false);
    CHECK_EQ(cal.Observe(1066666666LL, 9066666666LL), false);
    CHECK_EQ(cal.IsCalibrated(), false);

    // 2) Fail-closed ResolveGuardedPreviewMode precedence.
    PreviewGuardState clear{};
    auto rOff = ResolveGuardedPreviewMode(PreviewMode::kPassthroughOff, true, false, clear, 60000, true);
    CHECK_EQ(static_cast<int32_t>(rOff.effective_mode), static_cast<int32_t>(PreviewMode::kPassthroughOff));
    CHECK_EQ(static_cast<int32_t>(rOff.effective_reason), static_cast<int32_t>(ActiveModeReason::kDefaultOff));

    // Touch preempts immediately to passthrough.
    auto rTouch = ResolveGuardedPreviewMode(PreviewMode::kOpticalFlow60, true, true, clear, 60000, true);
    CHECK_EQ(static_cast<int32_t>(rTouch.effective_mode), static_cast<int32_t>(PreviewMode::kPassthroughOff));
    CHECK_EQ(static_cast<int32_t>(rTouch.effective_reason), static_cast<int32_t>(ActiveModeReason::kTouchPreempted));

    // Thermal throttle steps optical flow down to real-frame pacing; critical forces passthrough.
    PreviewGuardState throttle{};
    throttle.thermal_throttle = true;
    auto rThrottle = ResolveGuardedPreviewMode(PreviewMode::kOpticalFlow60, true, false, throttle, 60000, true);
    CHECK_EQ(static_cast<int32_t>(rThrottle.effective_mode), static_cast<int32_t>(PreviewMode::kRealFramePacing));
    CHECK_EQ(static_cast<int32_t>(rThrottle.effective_reason), static_cast<int32_t>(ActiveModeReason::kThermalOrBudgetFallback));

    PreviewGuardState critical{};
    critical.thermal_critical = true;
    auto rCritical = ResolveGuardedPreviewMode(PreviewMode::kOpticalFlow60, true, false, critical, 60000, true);
    CHECK_EQ(static_cast<int32_t>(rCritical.effective_mode), static_cast<int32_t>(PreviewMode::kPassthroughOff));
    CHECK_EQ(static_cast<int32_t>(rCritical.effective_reason), static_cast<int32_t>(ActiveModeReason::kThermalOrBudgetFallback));

    // PiP/hidden and stale guard force passthrough.
    PreviewGuardState pip{};
    pip.pip_or_hidden = true;
    auto rPip = ResolveGuardedPreviewMode(PreviewMode::kRealFramePacing, true, false, pip, 60000, true);
    CHECK_EQ(static_cast<int32_t>(rPip.effective_mode), static_cast<int32_t>(PreviewMode::kPassthroughOff));
    CHECK_EQ(static_cast<int32_t>(rPip.effective_reason), static_cast<int32_t>(ActiveModeReason::kPipOrHiddenFallback));

    PreviewGuardState stale{};
    stale.stale_guard_blocked = true;
    auto rStale = ResolveGuardedPreviewMode(PreviewMode::kOpticalFlow60, true, false, stale, 60000, true);
    CHECK_EQ(static_cast<int32_t>(rStale.effective_mode), static_cast<int32_t>(PreviewMode::kPassthroughOff));
    CHECK_EQ(static_cast<int32_t>(rStale.effective_reason), static_cast<int32_t>(ActiveModeReason::kStaleGuardFallback));

    // Missing GLES3 pipeline falls back from optical flow to real-frame pacing when refresh rate is known.
    auto rNoGles3 = ResolveGuardedPreviewMode(PreviewMode::kOpticalFlow60, true, false, clear, 60000, false);
    CHECK_EQ(static_cast<int32_t>(rNoGles3.effective_mode), static_cast<int32_t>(PreviewMode::kRealFramePacing));
    CHECK_EQ(static_cast<int32_t>(rNoGles3.effective_reason), static_cast<int32_t>(ActiveModeReason::kExtensionMissingFallback));

    // Full optical flow ready.
    auto rFlow = ResolveGuardedPreviewMode(PreviewMode::kOpticalFlow60, true, false, clear, 60000, true);
    CHECK_EQ(static_cast<int32_t>(rFlow.effective_mode), static_cast<int32_t>(PreviewMode::kOpticalFlow60));
    CHECK_EQ(static_cast<int32_t>(rFlow.effective_reason), static_cast<int32_t>(ActiveModeReason::kUserEnabled));
}

}  // namespace

int main() {
    struct Case {
        const char *name;
        void (*fn)();
    };
    const Case cases[] = {
            {"TelemetryDisabledZeroAllocAndOverheadComparison", TestTelemetryDisabledZeroAllocAndOverheadComparison},
            {"BoundedRingAndDisableCleanup", TestBoundedRingAndDisableCleanup},
            {"JsonSchemaAndUnknownFieldsNeverZeroFilled", TestJsonSchemaAndUnknownFieldsNeverZeroFilled},
            {"HeldImageBudgetAndLatestWinsOverwrite", TestHeldImageBudgetAndLatestWinsOverwrite},
            {"DrainTimeoutLateCallbackAndGenerationMismatch", TestDrainTimeoutLateCallbackAndGenerationMismatch},
            {"DeferredBgrConsistencyAndBufferReuseRiskDetection", TestDeferredBgrConsistencyAndBufferReuseRiskDetection},
            {"PendingPresentQueueEpochIsolationAndOldestEviction", TestPendingPresentQueueEpochIsolationAndOldestEviction},
            {"ClockDomainCalibrationAndGuardedModeResolution", TestClockDomainCalibrationAndGuardedModeResolution},
    };

    int passed = 0;
    for (const auto &c : cases) {
        try {
            c.fn();
            std::cout << "[PASS] " << c.name << "\n";
            ++passed;
        } catch (const std::exception &e) {
            std::cerr << "[FAIL] " << c.name << ": " << e.what() << "\n";
            return 1;
        }
    }
    std::cout << "ALL " << passed << "/" << (sizeof(cases) / sizeof(cases[0])) << " PASSED\n";
    return 0;
}
