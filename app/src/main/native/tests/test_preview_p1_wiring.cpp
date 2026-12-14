#include "preview_contract.h"
#include "preview_pacer.h"
#include "preview_telemetry.h"

#include <algorithm>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <queue>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

using namespace petit::preview;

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

struct FakeImage {
    int64_t seq = 0;
    bool deleted = false;
};

struct QueuedItem {
    FakeImage *image = nullptr;
    PreviewFrameRecord record{};
};

// Mirrors the exact bridge_preview.cpp peek-evaluate-then-pop wiring invariant.
class P1WiredRenderHarness {
public:
    explicit P1WiredRenderHarness(PreviewTelemetryCollector &telemetry)
        : telemetry_(telemetry) {
        epoch_.run_id = 1;
        epoch_.display_generation = 1;
        epoch_.surface_epoch = 1;
        epoch_.mode_epoch = 1;
    }

    ~P1WiredRenderHarness() {
        DrainQueue();
    }

    void SetPacingEnabled(bool enabled, double refresh_hz) {
        if (pacing_enabled_ != enabled) {
            ++epoch_.mode_epoch;
        }
        pacing_enabled_ = enabled;
        PacerConfig cfg{};
        cfg.enabled = enabled;
        cfg.display_refresh_hz = refresh_hz;
        pacer_.SetConfig(cfg);
        telemetry_.SetDisplayRefreshHz(refresh_hz);
        telemetry_.SetModeState(
                enabled ? PreviewMode::kRealFramePacing : PreviewMode::kPassthroughOff,
                enabled && refresh_hz > 0.0 ? PreviewMode::kRealFramePacing : PreviewMode::kPassthroughOff,
                enabled ? (refresh_hz > 0.0 ? ActiveModeReason::kDebugSwitchEnabled
                                            : ActiveModeReason::kRefreshRateUnsupported)
                        : ActiveModeReason::kDefaultOff,
                epoch_.mode_epoch);
        telemetry_.SetIdentityEpochs(epoch_.run_id, epoch_.display_generation,
                                     epoch_.surface_epoch, epoch_.mode_epoch);
    }

    void SetTouchActive(bool active) {
        if (active && !touch_active_) {
            telemetry_.OnPreviewTouchPreempted();
        }
        touch_active_ = active;
    }

    void DispatchFrame(int64_t seq, int64_t source_ts_ns, int64_t now_ns) {
        telemetry_.OnCaptureCallback();
        const int32_t held = telemetry_.OnImageAcquired();
        telemetry_.OnCaptureAcquireSuccess();
        telemetry_.OnBgrPublished(false);

        QueuedItem incoming{};
        incoming.image = new FakeImage{seq, false};
        incoming.record.id = epoch_;
        incoming.record.id.capture_seq = seq;
        incoming.record.frame_type = TelemetryFrameType::kReal;
        incoming.record.source_timestamp_ns = source_ts_ns;
        incoming.record.acquire_monotonic_ns = now_ns;
        incoming.record.bgr_publish_monotonic_ns = now_ns + 400000;
        incoming.record.enqueue_monotonic_ns = now_ns + 500000;
        incoming.record.held_images_at_acquire = held;
        incoming.record.extra_hw_buffer_refs = 0;

        if (!queue_.empty()) {
            QueuedItem old = queue_.front();
            queue_.pop();
            old.record.drop_reason = DropReason::kQueueOverwritten;
            telemetry_.OnPreviewQueueOverwritten();
            telemetry_.RecordFrame(old.record);
            Release(old.image);
        }
        queue_.push(incoming);
        telemetry_.OnPreviewEnqueued();
    }

    PacerDecision StepAt(int64_t now_ns, int64_t last_vsync_ns, int64_t next_vsync_ns) {
        PacerDecision decision{};
        if (queue_.empty()) {
            decision.action = PacerAction::kWaitForFrame;
            return decision;
        }
        if (!pacing_enabled_) {
            QueuedItem item = queue_.front();
            queue_.pop();
            rendering_image_ = item.image;
            telemetry_.OnPreviewDequeued();
            item.record.dequeue_monotonic_ns = now_ns;
            item.record.swap_start_monotonic_ns = now_ns + 200000;
            item.record.swap_end_monotonic_ns = now_ns + 1000000;
            item.record.actual_present_monotonic_ns = kUnknownInt64;
            telemetry_.OnPreviewRealFrameSubmitted(false);
            telemetry_.RecordFrame(item.record);
            Release(item.image);
            rendering_image_ = nullptr;
            decision.action = PacerAction::kPresentNow;
            decision.effective_mode = PreviewMode::kPassthroughOff;
            decision.effective_reason = ActiveModeReason::kDefaultOff;
            decision.accepted_capture_seq = item.record.id.capture_seq;
            return decision;
        }

        const QueuedItem &front = queue_.front();
        PacerInput input{};
        input.now_monotonic_ns = now_ns;
        input.last_vsync_monotonic_ns = last_vsync_ns;
        input.next_vsync_monotonic_ns = next_vsync_ns;
        input.has_candidate = true;
        input.candidate.id = front.record.id;
        input.candidate.source_timestamp_ns = front.record.source_timestamp_ns;
        input.candidate.acquire_monotonic_ns = front.record.acquire_monotonic_ns;
        input.candidate.enqueue_monotonic_ns = front.record.enqueue_monotonic_ns;
        input.candidate.valid = true;
        input.touch_active = touch_active_;
        input.active_epoch = epoch_;

        decision = pacer_.Evaluate(input);
        telemetry_.SetModeState(PreviewMode::kRealFramePacing, decision.effective_mode,
                                decision.effective_reason, epoch_.mode_epoch);

        if (decision.action == PacerAction::kPresentNow) {
            QueuedItem item = queue_.front();
            queue_.pop();
            rendering_image_ = item.image;
            telemetry_.OnPreviewDequeued();
            item.record.dequeue_monotonic_ns = now_ns;
            item.record.target_deadline_monotonic_ns = decision.target_present_monotonic_ns;
            item.record.swap_start_monotonic_ns = now_ns + 200000;
            item.record.swap_end_monotonic_ns = now_ns + 1000000;
            item.record.actual_present_monotonic_ns = kUnknownInt64;
            pacer_.NotifyPresented(input.candidate, item.record.swap_end_monotonic_ns);
            telemetry_.OnPreviewRealFrameSubmitted(false);
            telemetry_.RecordFrame(item.record);
            Release(item.image);
            rendering_image_ = nullptr;
        } else if (decision.action == PacerAction::kDropCandidate) {
            QueuedItem item = queue_.front();
            queue_.pop();
            item.record.drop_reason = decision.drop_reason;
            telemetry_.OnPreviewDropped(decision.drop_reason);
            telemetry_.RecordFrame(item.record);
            Release(item.image);
        }
        return decision;
    }

    bool DrainQueue() {
        while (!queue_.empty()) {
            QueuedItem item = queue_.front();
            queue_.pop();
            item.record.drop_reason = DropReason::kDrainOrShutdown;
            telemetry_.OnPreviewDropped(DropReason::kDrainOrShutdown);
            telemetry_.RecordFrame(item.record);
            Release(item.image);
        }
        return rendering_image_ == nullptr;
    }

    bool IsHoldingRenderingImage() const { return rendering_image_ != nullptr; }
    bool PacerHasActiveState() const { return pacer_.HasActiveState(); }
    size_t QueuedCount() const { return queue_.size(); }

private:
    void Release(FakeImage *img) {
        CHECK_TRUE(img != nullptr && !img->deleted);
        img->deleted = true;
        telemetry_.OnImageReleased();
        delete img;
    }

    PreviewTelemetryCollector &telemetry_;
    RealFramePacer pacer_{};
    FrameIdentity epoch_{};
    bool pacing_enabled_ = false;
    bool touch_active_ = false;
    std::queue<QueuedItem> queue_;
    FakeImage *rendering_image_ = nullptr;
};

void TestPacingNeverPreDequeuesImageAndCancelsImmediately() {
    PreviewTelemetryCollector telemetry;
    telemetry.SetEnabled(true, 128);
    telemetry.SetSessionMetadata(ExperimentGroup::kBPacing, 1280, 720, 60.0, false);

    P1WiredRenderHarness harness(telemetry);
    harness.SetPacingEnabled(true, 60.0);

    constexpr int64_t kVsyncNs = 16666667LL;
    constexpr int64_t kSrcNs = 33333333LL;

    // Warm up 4 steady 30fps frames so pacer locks 2-vsync cadence.
    for (int i = 1; i <= 4; ++i) {
        const int64_t t = i * kSrcNs;
        const int64_t vsync = (t / kVsyncNs) * kVsyncNs;
        harness.DispatchFrame(i, t, t);
        PacerDecision d = harness.StepAt(t + 500000, vsync, vsync + kVsyncNs);
        if (d.action == PacerAction::kWaitUntilDeadline) {
            CHECK_TRUE(!harness.IsHoldingRenderingImage());
            CHECK_EQ(harness.QueuedCount(), 1u);
            d = harness.StepAt(d.wait_until_monotonic_ns, vsync + kVsyncNs, vsync + 2 * kVsyncNs);
        }
        CHECK_EQ(static_cast<int>(d.action), static_cast<int>(PacerAction::kPresentNow));
    }

    // Frame 5 arrives early -> pacer asks to wait, AImage MUST remain in queue (not in rendering slot).
    const int64_t t5 = 5 * kSrcNs - 10000000LL;
    const int64_t vsync5 = (t5 / kVsyncNs) * kVsyncNs;
    harness.DispatchFrame(5, 5 * kSrcNs, t5);
    const PacerDecision waitDec = harness.StepAt(t5 + 500000, vsync5, vsync5 + kVsyncNs);
    CHECK_EQ(static_cast<int>(waitDec.action), static_cast<int>(PacerAction::kWaitUntilDeadline));
    CHECK_TRUE(!harness.IsHoldingRenderingImage());
    CHECK_EQ(harness.QueuedCount(), 1u);
    CHECK_EQ(telemetry.CurrentHeldImages(), 1);

    // Touch preempts during pending wait -> immediate passthrough without waiting for deadline.
    harness.SetTouchActive(true);
    const PacerDecision touchDec = harness.StepAt(t5 + 1000000, vsync5, vsync5 + kVsyncNs);
    CHECK_EQ(static_cast<int>(touchDec.action), static_cast<int>(PacerAction::kPresentNow));
    CHECK_EQ(static_cast<int>(touchDec.effective_mode), static_cast<int>(PreviewMode::kPassthroughOff));
    CHECK_EQ(static_cast<int>(touchDec.effective_reason), static_cast<int>(ActiveModeReason::kTouchPreempted));
    CHECK_EQ(telemetry.CurrentHeldImages(), 0);

    // Next wait interrupted by immediate DrainQueue (simulating capture teardown) returns idle immediately.
    harness.SetTouchActive(false);
    const int64_t t6 = 6 * kSrcNs;
    harness.DispatchFrame(6, 6 * kSrcNs, t6);
    CHECK_TRUE(harness.DrainQueue());
    CHECK_EQ(telemetry.CurrentHeldImages(), 0);

    // Disabling pacing leaves zero residual pacer state.
    harness.SetPacingEnabled(false, 60.0);
    CHECK_TRUE(!harness.PacerHasActiveState());
}

void RunPairedJitterSequenceAndExport(const std::string &a1_path, const std::string &b_path) {
    constexpr int64_t kVsyncNs = 16666667LL;
    constexpr int64_t kSrcNs = 33333333LL;
    // Deterministic alternating callback jitter around 30fps.
    const int64_t jitterOffsetsNs[] = {0, -9000000, 6000000, -8000000, 7000000, -7500000};

    auto runMode = [&](bool pacing_on, ExperimentGroup group) -> std::string {
        PreviewTelemetryCollector telemetry;
        telemetry.SetEnabled(true, 128);
        telemetry.SetSessionMetadata(group, 1280, 720, 60.0, false);

        P1WiredRenderHarness harness(telemetry);
        harness.SetPacingEnabled(pacing_on, 60.0);

        for (int i = 1; i <= 36; ++i) {
            const int64_t srcTs = i * kSrcNs;
            const int64_t jitter = (i <= 4) ? 0 : jitterOffsetsNs[static_cast<size_t>(i % 6)];
            const int64_t arriveNs = 100000000LL + srcTs + jitter;
            const int64_t vsync = (arriveNs / kVsyncNs) * kVsyncNs;
            harness.DispatchFrame(i, srcTs, arriveNs);
            PacerDecision d = harness.StepAt(arriveNs + 600000, vsync, vsync + kVsyncNs);
            if (d.action == PacerAction::kWaitUntilDeadline) {
                const int64_t wakeNs = d.wait_until_monotonic_ns;
                const int64_t wakeVsync = (wakeNs / kVsyncNs) * kVsyncNs;
                d = harness.StepAt(wakeNs, wakeVsync, wakeVsync + kVsyncNs);
            }
            CHECK_EQ(static_cast<int>(d.action), static_cast<int>(PacerAction::kPresentNow));
        }

        const TelemetrySnapshot snap = telemetry.Snapshot();
        CHECK_EQ(snap.counters.preview_real_frame_submitted, 36ULL);
        CHECK_EQ(snap.counters.preview_synthetic_frame_submitted, 0ULL);
        CHECK_EQ(telemetry.CurrentHeldImages(), 0);
        return telemetry.ExportSummaryJson();
    };

    const std::string a1Json = runMode(false, ExperimentGroup::kA1Passthrough);
    const std::string bJson = runMode(true, ExperimentGroup::kBPacing);

    CHECK_TRUE(a1Json.find("\"group\":\"A1\"") != std::string::npos);
    CHECK_TRUE(bJson.find("\"group\":\"B\"") != std::string::npos);
    CHECK_TRUE(bJson.find("\"effectiveMode\":\"real_frame_pacing\"") != std::string::npos);

    if (!a1_path.empty() && !b_path.empty()) {
        std::ofstream fa1(a1_path, std::ios::binary);
        fa1 << a1Json;
        std::ofstream fb(b_path, std::ios::binary);
        fb << bJson;
    }
}

}  // namespace

int main(int argc, char **argv) {
    std::string a1_out;
    std::string b_out;
    if (argc == 4 && std::string(argv[1]) == "--export-pair") {
        a1_out = argv[2];
        b_out = argv[3];
    }

    try {
        TestPacingNeverPreDequeuesImageAndCancelsImmediately();
        std::cout << "[PASS] PacingNeverPreDequeuesImageAndCancelsImmediately\n";
        RunPairedJitterSequenceAndExport(a1_out, b_out);
        std::cout << "[PASS] PairedJitterSequenceAndExport\n";
    } catch (const std::exception &e) {
        std::cerr << "[FAIL] " << e.what() << "\n";
        return 1;
    }
    std::cout << "ALL 2/2 PASSED\n";
    return 0;
}
