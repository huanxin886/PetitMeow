#include "preview_pacer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {

using petit::preview::ActiveModeReason;
using petit::preview::CandidateFrameMeta;
using petit::preview::DropReason;
using petit::preview::FrameIdentity;
using petit::preview::kUnknownInt64;
using petit::preview::PacerAction;
using petit::preview::PacerConfig;
using petit::preview::PacerDecision;
using petit::preview::PacerInput;
using petit::preview::PreviewMode;
using petit::preview::RealFramePacer;
using petit::preview::ResetTrigger;

constexpr int64_t kMs = 1000000LL;

int g_failures = 0;

void CheckImpl(bool cond, const char *expr, const char *file, int line,
               const std::string &detail = {}) {
    if (!cond) {
        ++g_failures;
        std::cerr << "[FAIL] " << file << ":" << line << " (" << expr << ")";
        if (!detail.empty()) {
            std::cerr << " - " << detail;
        }
        std::cerr << "\n";
    }
}

#define CHECK(expr) CheckImpl((expr), #expr, __FILE__, __LINE__)
#define CHECK_MSG(expr, msg) CheckImpl((expr), #expr, __FILE__, __LINE__, (msg))

FrameIdentity MakeEpoch(uint64_t run_id = 1,
                        int64_t display_gen = 1,
                        uint64_t surface_epoch = 1,
                        uint64_t mode_epoch = 1) {
    FrameIdentity id{};
    id.run_id = run_id;
    id.display_generation = display_gen;
    id.surface_epoch = surface_epoch;
    id.capture_seq = kUnknownInt64;
    id.mode_epoch = mode_epoch;
    return id;
}

CandidateFrameMeta MakeFrame(const FrameIdentity &epoch,
                             int64_t seq,
                             int64_t source_ts_ns,
                             int64_t acquire_ns,
                             bool valid = true) {
    CandidateFrameMeta meta{};
    meta.id = epoch;
    meta.id.capture_seq = seq;
    meta.source_timestamp_ns = source_ts_ns;
    meta.acquire_monotonic_ns = acquire_ns;
    meta.enqueue_monotonic_ns = acquire_ns;
    meta.valid = valid;
    return meta;
}

void FillVsyncWindow(PacerInput &input, int64_t now_ns, int64_t display_period_ns) {
    const int64_t idx = now_ns / display_period_ns;
    input.last_vsync_monotonic_ns = idx * display_period_ns;
    input.next_vsync_monotonic_ns = (idx + 1) * display_period_ns;
}

int64_t LatchVsyncAfterSubmit(int64_t submit_ns, int64_t display_period_ns, int64_t margin_ns) {
    const int64_t min_present = submit_ns + margin_ns;
    const int64_t k = (min_present + display_period_ns - 1) / display_period_ns;
    return k * display_period_ns;
}

int64_t Percentile95(std::vector<int64_t> values) {
    if (values.empty()) {
        return 0;
    }
    std::sort(values.begin(), values.end());
    const size_t idx = (values.size() * 95 + 99) / 100;
    return values[std::min(values.size() - 1, idx > 0 ? idx - 1 : 0)];
}

void TestDefaultOffPassthroughAndZeroState() {
    RealFramePacer pacer{};
    CHECK(!pacer.GetConfig().enabled);
    CHECK(!pacer.HasActiveState());
    CHECK(pacer.LastPresentedCaptureSeq() == kUnknownInt64);
    CHECK(pacer.LastPresentedSourceTimestampNs() == kUnknownInt64);
    CHECK(pacer.EstimatedSourcePeriodNs() == kUnknownInt64);
    CHECK(pacer.ActiveDisplayPeriodNs() == kUnknownInt64);

    const FrameIdentity epoch = MakeEpoch(1, 1, 1, 1);
    PacerInput idle{};
    idle.now_monotonic_ns = 10 * kMs;
    idle.active_epoch = epoch;
    const PacerDecision idle_dec = pacer.Evaluate(idle);
    CHECK(idle_dec.action == PacerAction::kWaitForFrame);
    CHECK(idle_dec.effective_mode == PreviewMode::kPassthroughOff);
    CHECK(idle_dec.effective_reason == ActiveModeReason::kDefaultOff);
    CHECK(!pacer.HasActiveState());

    PacerInput in{};
    in.now_monotonic_ns = 20 * kMs;
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = MakeFrame(epoch, 1, 100 * kMs, 20 * kMs);
    const PacerDecision dec = pacer.Evaluate(in);
    CHECK(dec.action == PacerAction::kPresentNow);
    CHECK(dec.drop_reason == DropReason::kNone);
    CHECK(dec.effective_mode == PreviewMode::kPassthroughOff);
    CHECK(dec.effective_reason == ActiveModeReason::kDefaultOff);
    CHECK(dec.accepted_capture_seq == 1);
    CHECK(dec.wake_immediately);

    pacer.NotifyPresented(in.candidate, 21 * kMs);
    CHECK(!pacer.HasActiveState());
    CHECK(pacer.LastPresentedCaptureSeq() == kUnknownInt64);

    // Even when OFF, stale epochs must be rejected with exact reasons.
    PacerInput stale_gen = in;
    stale_gen.candidate = MakeFrame(MakeEpoch(1, 0, 1, 1), 2, 133 * kMs, 30 * kMs);
    const PacerDecision d_gen = pacer.Evaluate(stale_gen);
    CHECK(d_gen.action == PacerAction::kDropCandidate);
    CHECK(d_gen.drop_reason == DropReason::kStaleGeneration);

    PacerInput stale_surf = in;
    stale_surf.candidate = MakeFrame(MakeEpoch(1, 1, 0, 1), 2, 133 * kMs, 30 * kMs);
    const PacerDecision d_surf = pacer.Evaluate(stale_surf);
    CHECK(d_surf.action == PacerAction::kDropCandidate);
    CHECK(d_surf.drop_reason == DropReason::kStaleSurfaceEpoch);

    PacerInput stale_mode = in;
    stale_mode.candidate = MakeFrame(MakeEpoch(1, 1, 1, 0), 2, 133 * kMs, 30 * kMs);
    const PacerDecision d_mode = pacer.Evaluate(stale_mode);
    CHECK(d_mode.action == PacerAction::kDropCandidate);
    CHECK(d_mode.drop_reason == DropReason::kStaleModeEpoch);
}

void TestDynamicDisplayPeriodsAndUnsupportedRefreshFallback() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    RealFramePacer pacer(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 16666667LL);

    cfg.display_refresh_hz = 59.94;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 16683350LL);

    cfg.display_refresh_hz = 90.0;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 11111111LL);

    cfg.display_refresh_hz = 120.0;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 8333333LL);

    cfg.display_refresh_hz = 144.0;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 6944444LL);

    // Explicit display_period_ns takes precedence over display_refresh_hz.
    cfg.display_period_ns = 11111111LL;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 11111111LL);

    // Unsupported refresh rates fall back to passthrough without fabricating 16.67 ms.
    const double invalid_rates[] = {0.0, -60.0, 5.0, 500.0,
                                    std::numeric_limits<double>::quiet_NaN()};
    const FrameIdentity epoch = MakeEpoch();
    for (int i = 0; i < 5; ++i) {
        PacerConfig bad{};
        bad.enabled = true;
        bad.display_refresh_hz = invalid_rates[i];
        bad.display_period_ns = kUnknownInt64;
        RealFramePacer fallback_pacer(bad);
        CHECK(fallback_pacer.ActiveDisplayPeriodNs() == kUnknownInt64);

        PacerInput in{};
        in.now_monotonic_ns = (i + 1) * 50 * kMs;
        in.active_epoch = epoch;
        in.has_candidate = true;
        in.candidate = MakeFrame(epoch, i + 1, (i + 1) * 33333333LL, in.now_monotonic_ns);
        const PacerDecision dec = fallback_pacer.Evaluate(in);
        CHECK(dec.action == PacerAction::kPresentNow);
        CHECK(dec.effective_mode == PreviewMode::kPassthroughOff);
        CHECK(dec.effective_reason == ActiveModeReason::kRefreshRateUnsupported);
        CHECK(fallback_pacer.ActiveDisplayPeriodNs() == kUnknownInt64);
    }

    // When config leaves both unset, valid VSync deltas supply the dynamic period.
    PacerConfig vsync_only{};
    vsync_only.enabled = true;
    RealFramePacer vsync_pacer(vsync_only);
    CHECK(vsync_pacer.ActiveDisplayPeriodNs() == kUnknownInt64);
    PacerInput in{};
    in.now_monotonic_ns = 100 * kMs;
    in.last_vsync_monotonic_ns = 95 * kMs;
    in.next_vsync_monotonic_ns = 95 * kMs + 11111111LL;  // 90 Hz
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = MakeFrame(epoch, 1, 100 * kMs, 100 * kMs);
    const PacerDecision dec = vsync_pacer.Evaluate(in);
    CHECK(dec.action == PacerAction::kPresentNow);
    CHECK(dec.effective_mode == PreviewMode::kRealFramePacing);
    CHECK(vsync_pacer.ActiveDisplayPeriodNs() == 11111111LL);
}

struct StreamMetrics {
    int64_t p95_abs_interval_dev_ns = 0;
    int64_t p95_added_latency_ns = 0;
    size_t presented_count = 0;
};

StreamMetrics Simulate30FpsJitteredStream(double refresh_hz, bool pacing_enabled, bool with_vsync) {
    const int64_t display_period_ns =
        static_cast<int64_t>(std::llround(1000000000.0 / refresh_hz));
    const int64_t source_period_ns = 33333333LL;
    const int64_t margin_ns = 1 * kMs;

    PacerConfig cfg{};
    cfg.enabled = pacing_enabled;
    cfg.display_refresh_hz = refresh_hz;
    cfg.safety_margin_ns = margin_ns;
    cfg.max_hold_ns = 25 * kMs;
    RealFramePacer pacer(cfg);

    const FrameIdentity epoch = MakeEpoch(10, 2, 1, 1);
    // Deterministic alternating callback jitter around 30 fps that triggers
    // classic 1-3-1-3 micro-stutter on passthrough at 60/90/120 Hz.
    const int64_t jitter_pattern_ms[] = {0, -7, +6, -6, +5, -7, +6, -5};

    std::vector<int64_t> latched_present_ns;
    std::vector<int64_t> capture_to_present_ns;
    int64_t prev_src_ts = kUnknownInt64;
    int64_t prev_seq = kUnknownInt64;

    constexpr int kNumFrames = 80;
    for (int i = 0; i < kNumFrames; ++i) {
        const int64_t src_ts = 1000 * kMs + i * source_period_ns;
        const int64_t arrival_ns =
            100 * kMs + i * source_period_ns + jitter_pattern_ms[i % 8] * kMs;
        const CandidateFrameMeta frame = MakeFrame(epoch, i + 1, src_ts, arrival_ns);

        int64_t now_ns = arrival_ns;
        int guard = 0;
        while (guard++ < 4) {
            PacerInput in{};
            in.now_monotonic_ns = now_ns;
            if (with_vsync) {
                FillVsyncWindow(in, now_ns, display_period_ns);
            }
            in.active_epoch = epoch;
            in.has_candidate = true;
            in.candidate = frame;

            const PacerDecision dec = pacer.Evaluate(in);
            if (dec.action == PacerAction::kWaitUntilDeadline) {
                CHECK(dec.wait_until_monotonic_ns > now_ns);
                CHECK(dec.wait_until_monotonic_ns - arrival_ns <= cfg.max_hold_ns);
                now_ns = dec.wait_until_monotonic_ns;
                continue;
            }
            CHECK(dec.action == PacerAction::kPresentNow);
            CHECK(dec.accepted_capture_seq == frame.id.capture_seq);
            CHECK(prev_seq == kUnknownInt64 || frame.id.capture_seq > prev_seq);
            CHECK(prev_src_ts == kUnknownInt64 || frame.source_timestamp_ns > prev_src_ts);
            prev_seq = frame.id.capture_seq;
            prev_src_ts = frame.source_timestamp_ns;

            const int64_t actual_present =
                with_vsync ? LatchVsyncAfterSubmit(now_ns, display_period_ns, margin_ns) : now_ns;
            pacer.NotifyPresented(frame, now_ns);
            latched_present_ns.push_back(actual_present);
            capture_to_present_ns.push_back(actual_present - arrival_ns);
            break;
        }
        CHECK(guard <= 4);
    }

    std::vector<int64_t> abs_devs;
    for (size_t i = 5; i < latched_present_ns.size(); ++i) {
        const int64_t delta = latched_present_ns[i] - latched_present_ns[i - 1];
        abs_devs.push_back(std::llabs(delta - source_period_ns));
    }

    StreamMetrics metrics{};
    metrics.p95_abs_interval_dev_ns = Percentile95(abs_devs);
    metrics.p95_added_latency_ns = Percentile95(capture_to_present_ns);
    metrics.presented_count = latched_present_ns.size();
    return metrics;
}

void TestOrderedJitteredStreamsAt60_90_120Hz() {
    const double rates[] = {60.0, 90.0, 120.0};
    for (double hz : rates) {
        const int64_t display_period_ns = static_cast<int64_t>(std::llround(1000000000.0 / hz));
        for (bool with_vsync : {true, false}) {
            const StreamMetrics a1 = Simulate30FpsJitteredStream(hz, false, with_vsync);
            const StreamMetrics b = Simulate30FpsJitteredStream(hz, true, with_vsync);

            CHECK(a1.presented_count == 80);
            CHECK(b.presented_count == 80);
            // P1 acceptance gate: P95 interval deviation improves by >= 20% over A1.
            CHECK_MSG(b.p95_abs_interval_dev_ns * 100 <= a1.p95_abs_interval_dev_ns * 80,
                      "hz=" + std::to_string(hz) +
                          " vsync=" + std::to_string(with_vsync) +
                          " a1_dev=" + std::to_string(a1.p95_abs_interval_dev_ns) +
                          " b_dev=" + std::to_string(b.p95_abs_interval_dev_ns));
            // P1 acceptance gate: added capture-to-present latency P95 <= 1 display refresh period.
            const int64_t added_latency_p95 = b.p95_added_latency_ns - a1.p95_added_latency_ns;
            CHECK_MSG(added_latency_p95 <= display_period_ns,
                      "hz=" + std::to_string(hz) +
                          " vsync=" + std::to_string(with_vsync) +
                          " added_p95=" + std::to_string(added_latency_p95) +
                          " disp=" + std::to_string(display_period_ns));
        }
    }
}

void TestNoDuplicateSwapAndDuplicateFrameRejection() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch();

    // Present frame A once.
    const CandidateFrameMeta frame_a = MakeFrame(epoch, 10, 500 * kMs, 100 * kMs);
    PacerInput in{};
    in.now_monotonic_ns = 100 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = frame_a;
    const PacerDecision dec_a = pacer.Evaluate(in);
    CHECK(dec_a.action == PacerAction::kPresentNow);
    pacer.NotifyPresented(frame_a, 101 * kMs);

    // No frame B arrives while 30 VSyncs pass -> zero repeat swaps.
    for (int tick = 1; tick <= 30; ++tick) {
        PacerInput no_frame{};
        no_frame.now_monotonic_ns = 100 * kMs + tick * 16666667LL;
        FillVsyncWindow(no_frame, no_frame.now_monotonic_ns, 16666667LL);
        no_frame.active_epoch = epoch;
        no_frame.has_candidate = false;
        const PacerDecision d = pacer.Evaluate(no_frame);
        CHECK(d.action == PacerAction::kWaitForFrame);
        CHECK(d.drop_reason == DropReason::kNone);
    }

    // Re-evaluating the same capture_seq must be dropped as duplicate.
    PacerInput dup_seq = in;
    dup_seq.now_monotonic_ns = 133 * kMs;
    const PacerDecision d_dup_seq = pacer.Evaluate(dup_seq);
    CHECK(d_dup_seq.action == PacerAction::kDropCandidate);
    CHECK(d_dup_seq.drop_reason == DropReason::kDuplicateFrameNoNewImage);

    // Bumped capture_seq with identical source_timestamp_ns must also be dropped as duplicate.
    PacerInput dup_ts = in;
    dup_ts.now_monotonic_ns = 134 * kMs;
    dup_ts.candidate = MakeFrame(epoch, 11, 500 * kMs, 134 * kMs);
    const PacerDecision d_dup_ts = pacer.Evaluate(dup_ts);
    CHECK(d_dup_ts.action == PacerAction::kDropCandidate);
    CHECK(d_dup_ts.drop_reason == DropReason::kDuplicateFrameNoNewImage);

    // Synthetic frame (capture_seq == kUnknownInt64) or invalid descriptor must be dropped.
    PacerInput synthetic = in;
    synthetic.now_monotonic_ns = 140 * kMs;
    synthetic.candidate = MakeFrame(epoch, kUnknownInt64, 533 * kMs, 140 * kMs, true);
    const PacerDecision d_synth = pacer.Evaluate(synthetic);
    CHECK(d_synth.action == PacerAction::kDropCandidate);
    CHECK(d_synth.drop_reason == DropReason::kAcquireFailed);

    PacerInput invalid_meta = in;
    invalid_meta.now_monotonic_ns = 141 * kMs;
    invalid_meta.candidate = MakeFrame(epoch, 12, 533 * kMs, 141 * kMs, false);
    const PacerDecision d_invalid = pacer.Evaluate(invalid_meta);
    CHECK(d_invalid.action == PacerAction::kDropCandidate);
    CHECK(d_invalid.drop_reason == DropReason::kAcquireFailed);
}

void TestReverseAndNonMonotonicTimestamps() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch();

    const CandidateFrameMeta f1 = MakeFrame(epoch, 5, 200 * kMs, 100 * kMs);
    PacerInput in{};
    in.now_monotonic_ns = 100 * kMs;
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = f1;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f1, 101 * kMs);

    // Reverse source timestamp with higher capture_seq.
    in.now_monotonic_ns = 133 * kMs;
    in.candidate = MakeFrame(epoch, 6, 190 * kMs, 133 * kMs);
    const PacerDecision d_rev_ts = pacer.Evaluate(in);
    CHECK(d_rev_ts.action == PacerAction::kDropCandidate);
    CHECK(d_rev_ts.drop_reason == DropReason::kNonMonotonicTimestamp);

    // Reverse capture_seq with higher source timestamp.
    in.now_monotonic_ns = 134 * kMs;
    in.candidate = MakeFrame(epoch, 4, 233 * kMs, 134 * kMs);
    const PacerDecision d_rev_seq = pacer.Evaluate(in);
    CHECK(d_rev_seq.action == PacerAction::kDropCandidate);
    CHECK(d_rev_seq.drop_reason == DropReason::kNonMonotonicTimestamp);

    // Valid strictly increasing frame still succeeds.
    in.now_monotonic_ns = 135 * kMs;
    in.candidate = MakeFrame(epoch, 7, 233333333LL, 135 * kMs);
    const PacerDecision d_ok = pacer.Evaluate(in);
    CHECK(d_ok.action == PacerAction::kPresentNow);
    pacer.NotifyPresented(in.candidate, 136 * kMs);
    CHECK(pacer.LastPresentedCaptureSeq() == 7);
    CHECK(pacer.LastPresentedSourceTimestampNs() == 233333333LL);

    // Unknown source timestamp domain still tracks sequence monotonicity without fabricating 0.
    RealFramePacer unknown_ts_pacer(cfg);
    PacerInput u{};
    u.now_monotonic_ns = 10 * kMs;
    u.active_epoch = epoch;
    u.has_candidate = true;
    u.candidate = MakeFrame(epoch, 1, kUnknownInt64, 10 * kMs);
    CHECK(unknown_ts_pacer.Evaluate(u).action == PacerAction::kPresentNow);
    unknown_ts_pacer.NotifyPresented(u.candidate, 10 * kMs);
    CHECK(unknown_ts_pacer.LastPresentedSourceTimestampNs() == kUnknownInt64);

    u.now_monotonic_ns = 44 * kMs;
    u.candidate = MakeFrame(epoch, 1, kUnknownInt64, 44 * kMs);
    CHECK(unknown_ts_pacer.Evaluate(u).drop_reason == DropReason::kDuplicateFrameNoNewImage);

    u.candidate = MakeFrame(epoch, 2, kUnknownInt64, 44 * kMs);
    CHECK(unknown_ts_pacer.Evaluate(u).action == PacerAction::kPresentNow);
}

void TestBurstLatestCandidateOnlyAndQueueOverwrite() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    cfg.safety_margin_ns = 1 * kMs;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch();

    // Anchor frame 0 at t=2 ms -> target VSync 16.67 ms.
    const CandidateFrameMeta f0 = MakeFrame(epoch, 10, 0, 2 * kMs);
    PacerInput in{};
    in.now_monotonic_ns = 2 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = f0;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f0, 3 * kMs);

    // Burst: frames A(11), B(12), C(13) arrive before one wakeup deadline.
    // Simulated 1-slot latest-wins queue retains only the newest candidate.
    const CandidateFrameMeta fa = MakeFrame(epoch, 11, 33333333LL, 22 * kMs);
    const CandidateFrameMeta fb = MakeFrame(epoch, 12, 66666666LL, 26 * kMs);
    const CandidateFrameMeta fc = MakeFrame(epoch, 13, 99999999LL, 30 * kMs);

    in.now_monotonic_ns = 22 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = fa;
    const PacerDecision da = pacer.Evaluate(in);
    CHECK(da.action == PacerAction::kWaitUntilDeadline);
    CHECK(da.accepted_capture_seq == 11);

    // B overwrites A in the 1-slot queue.
    in.now_monotonic_ns = 26 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = fb;
    const PacerDecision db = pacer.Evaluate(in);
    CHECK(db.action == PacerAction::kWaitUntilDeadline);
    CHECK(db.accepted_capture_seq == 12);

    // C overwrites B in the 1-slot queue.
    in.now_monotonic_ns = 30 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = fc;
    const PacerDecision dc = pacer.Evaluate(in);
    CHECK(dc.action == PacerAction::kWaitUntilDeadline);
    CHECK(dc.accepted_capture_seq == 13);

    // Wake up at C's deadline: present C directly, never A or B.
    in.now_monotonic_ns = dc.wait_until_monotonic_ns;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = fc;
    const PacerDecision dc_now = pacer.Evaluate(in);
    CHECK(dc_now.action == PacerAction::kPresentNow);
    CHECK(dc_now.accepted_capture_seq == 13);
    pacer.NotifyPresented(fc, in.now_monotonic_ns + 1 * kMs);

    // Source period estimator normalizes by seq_delta (3), keeping 33.33 ms accurate!
    CHECK(std::llabs(pacer.EstimatedSourcePeriodNs() - 33333333LL) <= 10LL);

    // Delayed A or B arriving after C must be rejected as non-monotonic.
    in.now_monotonic_ns += 5 * kMs;
    in.candidate = fa;
    CHECK(pacer.Evaluate(in).drop_reason == DropReason::kNonMonotonicTimestamp);
    in.candidate = fb;
    CHECK(pacer.Evaluate(in).drop_reason == DropReason::kNonMonotonicTimestamp);
}

void TestStreamGapStallAndCleanRecovery() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    cfg.stream_gap_reset_ns = 150 * kMs;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch();

    // Establish steady 30 fps cadence.
    for (int i = 0; i < 4; ++i) {
        const int64_t t = 100 * kMs + i * 33333333LL;
        const CandidateFrameMeta f = MakeFrame(epoch, i + 1, t, t);
        PacerInput in{};
        in.now_monotonic_ns = t;
        FillVsyncWindow(in, t, 16666667LL);
        in.active_epoch = epoch;
        in.has_candidate = true;
        in.candidate = f;
        const PacerDecision dec = pacer.Evaluate(in);
        if (dec.action == PacerAction::kWaitUntilDeadline) {
            in.now_monotonic_ns = dec.wait_until_monotonic_ns;
            FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
            CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
        }
        pacer.NotifyPresented(f, in.now_monotonic_ns + 1 * kMs);
    }
    CHECK(std::llabs(pacer.EstimatedSourcePeriodNs() - 33333333LL) <= 10LL);

    // 300 ms stream stall (> 150 ms threshold): zero swaps while stalled.
    const int64_t last_t = 100 * kMs + 3 * 33333333LL;
    for (int tick = 1; tick <= 15; ++tick) {
        PacerInput idle{};
        idle.now_monotonic_ns = last_t + tick * 16666667LL;
        FillVsyncWindow(idle, idle.now_monotonic_ns, 16666667LL);
        idle.active_epoch = epoch;
        idle.has_candidate = false;
        CHECK(pacer.Evaluate(idle).action == PacerAction::kWaitForFrame);
    }

    // First frame after stall must present immediately and NOT poison EstimatedSourcePeriodNs.
    const int64_t resume_t = last_t + 300 * kMs;
    const CandidateFrameMeta resumed = MakeFrame(epoch, 5, resume_t, resume_t);
    PacerInput in{};
    in.now_monotonic_ns = resume_t;
    FillVsyncWindow(in, resume_t, 16666667LL);
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = resumed;
    const PacerDecision d_res = pacer.Evaluate(in);
    CHECK(d_res.action == PacerAction::kPresentNow);
    CHECK(d_res.wake_immediately);
    pacer.NotifyPresented(resumed, resume_t + 1 * kMs);
    CHECK(pacer.EstimatedSourcePeriodNs() == kUnknownInt64);

    // Pre-stall stale frame is still rejected after gap recovery.
    in.now_monotonic_ns = resume_t + 10 * kMs;
    in.candidate = MakeFrame(epoch, 4, last_t, in.now_monotonic_ns);
    CHECK(pacer.Evaluate(in).drop_reason == DropReason::kNonMonotonicTimestamp);
}

void TestSlowCallbackAndSustainedLagPullback() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 120.0;  // 8.33 ms
    cfg.max_hold_ns = 20 * kMs;
    cfg.safety_margin_ns = 1 * kMs;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch();
    const int64_t disp = 8333333LL;
    const int64_t src_period = 33333333LL;

    // 1. Slow callback already aged past max_hold_ns presents immediately.
    const CandidateFrameMeta f1 = MakeFrame(epoch, 1, 0, 2 * kMs);
    PacerInput in{};
    in.now_monotonic_ns = 2 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, disp);
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = f1;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f1, 3 * kMs);

    // Frame 2 acquired early at 4 ms, but callback arrived 24 ms later (now = 28 ms > 4+20).
    const CandidateFrameMeta f2 = MakeFrame(epoch, 2, src_period, 4 * kMs);
    in.now_monotonic_ns = 28 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, disp);
    in.candidate = f2;
    const PacerDecision d_slow = pacer.Evaluate(in);
    CHECK(d_slow.action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f2, 29 * kMs);

    // 2. One slow callback shifts phase behind by 1 VSync on 120 Hz; verify pullback recovers.
    RealFramePacer pullback_pacer(cfg);
    int64_t steady_holds_after_recovery = 0;
    for (int i = 0; i < 15; ++i) {
        const int64_t src_ts = i * src_period;
        // Frame 2 suffers a 12 ms callback stall; all subsequent frames return to nominal phase.
        const int64_t arrival =
            2 * kMs + i * src_period + (i == 2 ? 12 * kMs : 0);
        const CandidateFrameMeta f = MakeFrame(epoch, i + 1, src_ts, arrival);

        int64_t now_ns = arrival;
        for (int iter = 0; iter < 3; ++iter) {
            PacerInput pin{};
            pin.now_monotonic_ns = now_ns;
            FillVsyncWindow(pin, now_ns, disp);
            pin.active_epoch = epoch;
            pin.has_candidate = true;
            pin.candidate = f;
            const PacerDecision dec = pullback_pacer.Evaluate(pin);
            if (dec.action == PacerAction::kWaitUntilDeadline) {
                now_ns = dec.wait_until_monotonic_ns;
                continue;
            }
            CHECK(dec.action == PacerAction::kPresentNow);
            if (i >= 10) {
                steady_holds_after_recovery += (now_ns - arrival);
            }
            pullback_pacer.NotifyPresented(f, now_ns);
            break;
        }
    }
    // After pullback recovery, steady-state frames must no longer suffer permanent VSync lag.
    CHECK_MSG(steady_holds_after_recovery == 0,
              "steady_holds_after_recovery=" + std::to_string(steady_holds_after_recovery));
}

void TestMidStreamRefreshRateTransitions60To90To120To60() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    cfg.safety_margin_ns = 1 * kMs;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch();

    // Anchor at 60 Hz with 2 frames to establish 30 fps source period.
    const CandidateFrameMeta f1 = MakeFrame(epoch, 1, 0, 2 * kMs);
    PacerInput in{};
    in.now_monotonic_ns = 2 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = f1;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f1, 3 * kMs);

    const CandidateFrameMeta f2 = MakeFrame(epoch, 2, 33333333LL, 35 * kMs);
    in.now_monotonic_ns = 35 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = f2;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f2, 36 * kMs);

    // Frame 3 arrives early at 60 Hz -> waiting on 60 Hz deadline.
    const CandidateFrameMeta f3 = MakeFrame(epoch, 3, 66666666LL, 58 * kMs);
    in.now_monotonic_ns = 58 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = f3;
    CHECK(pacer.Evaluate(in).action == PacerAction::kWaitUntilDeadline);

    // Mid-wait switch: 60 Hz -> 90 Hz invalidates old 60 Hz plan immediately!
    cfg.display_refresh_hz = 90.0;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 11111111LL);
    in.now_monotonic_ns = 59 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 11111111LL);
    const PacerDecision d_90 = pacer.Evaluate(in);
    CHECK(d_90.action == PacerAction::kPresentNow);
    CHECK(d_90.effective_mode == PreviewMode::kRealFramePacing);
    pacer.NotifyPresented(f3, 60 * kMs);

    // Stale frame right after refresh rate change is still rejected.
    in.candidate = f2;
    CHECK(pacer.Evaluate(in).drop_reason == DropReason::kNonMonotonicTimestamp);

    // Next early frame at 90 Hz paces on 3-VSync (33.33 ms) grid.
    const CandidateFrameMeta f4 = MakeFrame(epoch, 4, 99999999LL, 84 * kMs);
    in.now_monotonic_ns = 84 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 11111111LL);
    in.candidate = f4;
    const PacerDecision d_90_wait = pacer.Evaluate(in);
    CHECK(d_90_wait.action == PacerAction::kWaitUntilDeadline);
    CHECK(std::llabs((d_90_wait.target_present_monotonic_ns - d_90.target_present_monotonic_ns) -
                     3 * 11111111LL) <= 2LL);

    // Mid-wait switch: 90 Hz -> 120 Hz -> immediate re-anchor.
    cfg.display_refresh_hz = 120.0;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 8333333LL);
    in.now_monotonic_ns = 85 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 8333333LL);
    const PacerDecision d_120 = pacer.Evaluate(in);
    CHECK(d_120.action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f4, 86 * kMs);

    // Next early frame at 120 Hz paces on 4-VSync (33.33 ms) grid.
    const CandidateFrameMeta f5 = MakeFrame(epoch, 5, 133333332LL, 110 * kMs);
    in.now_monotonic_ns = 110 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 8333333LL);
    in.candidate = f5;
    const PacerDecision d_120_wait = pacer.Evaluate(in);
    CHECK(d_120_wait.action == PacerAction::kWaitUntilDeadline);
    CHECK(std::llabs((d_120_wait.target_present_monotonic_ns - d_120.target_present_monotonic_ns) -
                     4 * 8333333LL) <= 2LL);

    // Switch back 120 Hz -> 60 Hz.
    cfg.display_refresh_hz = 60.0;
    pacer.SetConfig(cfg);
    CHECK(pacer.ActiveDisplayPeriodNs() == 16666667LL);
    in.now_monotonic_ns = 111 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
}

void TestMultiRate24_30_60FpsNonDivisibleCadence() {
    const FrameIdentity epoch = MakeEpoch();

    // 60 fps source on 90 Hz display must NOT be throttled down to 45 fps (2 VSyncs = 22.22 ms).
    {
        PacerConfig cfg{};
        cfg.enabled = true;
        cfg.display_refresh_hz = 90.0;
        RealFramePacer pacer(cfg);
        const int64_t disp = 11111111LL;
        const int64_t src_p = 16666667LL;
        int64_t presented = 0;
        for (int i = 0; i < 20; ++i) {
            const int64_t t = 50 * kMs + i * src_p;
            const CandidateFrameMeta f = MakeFrame(epoch, i + 1, t, t);
            PacerInput in{};
            in.now_monotonic_ns = t;
            FillVsyncWindow(in, t, disp);
            in.active_epoch = epoch;
            in.has_candidate = true;
            in.candidate = f;
            const PacerDecision d = pacer.Evaluate(in);
            // 16.67 ms > 11.11 ms (1 VSync), so 60 fps on 90 Hz presents without waiting 22.22 ms.
            CHECK(d.action == PacerAction::kPresentNow);
            pacer.NotifyPresented(f, t);
            ++presented;
        }
        CHECK(presented == 20);
    }

    // 24 fps source on 60 Hz display must NOT throttle to 20 fps (3 VSyncs = 50 ms).
    {
        PacerConfig cfg{};
        cfg.enabled = true;
        cfg.display_refresh_hz = 60.0;
        RealFramePacer pacer(cfg);
        const int64_t disp = 16666667LL;
        const int64_t src_p = 41666667LL;
        for (int i = 0; i < 15; ++i) {
            const int64_t t = 50 * kMs + i * src_p;
            const CandidateFrameMeta f = MakeFrame(epoch, i + 1, t, t);
            PacerInput in{};
            in.now_monotonic_ns = t;
            FillVsyncWindow(in, t, disp);
            in.active_epoch = epoch;
            in.has_candidate = true;
            in.candidate = f;
            const PacerDecision d = pacer.Evaluate(in);
            CHECK(d.action == PacerAction::kPresentNow);
            pacer.NotifyPresented(f, t);
        }
    }

    // 60 fps source on 120 Hz display paces cleanly at 2 VSyncs (16.67 ms).
    {
        PacerConfig cfg{};
        cfg.enabled = true;
        cfg.display_refresh_hz = 120.0;
        cfg.safety_margin_ns = 1 * kMs;
        RealFramePacer pacer(cfg);
        const int64_t disp = 8333333LL;
        const int64_t src_p = 16666667LL;

        const CandidateFrameMeta f1 = MakeFrame(epoch, 1, 0, 1 * kMs);
        PacerInput in{};
        in.now_monotonic_ns = 1 * kMs;
        FillVsyncWindow(in, in.now_monotonic_ns, disp);
        in.active_epoch = epoch;
        in.has_candidate = true;
        in.candidate = f1;
        const PacerDecision d1 = pacer.Evaluate(in);
        CHECK(d1.action == PacerAction::kPresentNow);
        pacer.NotifyPresented(f1, 2 * kMs);

        // Early frame 2 at t = 12 ms (< 16.67 ms cadence) waits for 2nd VSync slot.
        const CandidateFrameMeta f2 = MakeFrame(epoch, 2, src_p, 12 * kMs);
        in.now_monotonic_ns = 12 * kMs;
        FillVsyncWindow(in, in.now_monotonic_ns, disp);
        in.candidate = f2;
        const PacerDecision d2 = pacer.Evaluate(in);
        CHECK(d2.action == PacerAction::kWaitUntilDeadline);
        CHECK(std::llabs((d2.target_present_monotonic_ns - d1.target_present_monotonic_ns) -
                         2 * disp) <= 2LL);
    }
}

void TestTouchPreemptionImmediateWakeAndResume() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    cfg.safety_margin_ns = 1 * kMs;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch();

    // Anchor frame 1 -> target 16.67 ms.
    const CandidateFrameMeta f1 = MakeFrame(epoch, 1, 0, 2 * kMs);
    PacerInput in{};
    in.now_monotonic_ns = 2 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = f1;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f1, 3 * kMs);

    // Frame 2 arrives early -> waiting on deadline.
    const CandidateFrameMeta f2 = MakeFrame(epoch, 2, 33333333LL, 24 * kMs);
    in.now_monotonic_ns = 24 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = f2;
    CHECK(pacer.Evaluate(in).action == PacerAction::kWaitUntilDeadline);

    // Touch starts mid-wait while candidate is present -> immediate passthrough wake!
    in.now_monotonic_ns = 25 * kMs;
    in.touch_active = true;
    const PacerDecision d_touch_cand = pacer.Evaluate(in);
    CHECK(d_touch_cand.action == PacerAction::kPresentNow);
    CHECK(d_touch_cand.drop_reason == DropReason::kNone);
    CHECK(d_touch_cand.effective_mode == PreviewMode::kPassthroughOff);
    CHECK(d_touch_cand.effective_reason == ActiveModeReason::kTouchPreempted);
    CHECK(d_touch_cand.wake_immediately);
    CHECK(d_touch_cand.accepted_capture_seq == 2);
    pacer.NotifyPresented(f2, 26 * kMs);

    // Subsequent early frame while touch remains active still presents immediately.
    const CandidateFrameMeta f3 = MakeFrame(epoch, 3, 66666666LL, 40 * kMs);
    in.now_monotonic_ns = 40 * kMs;
    in.candidate = f3;
    const PacerDecision d_touch_next = pacer.Evaluate(in);
    CHECK(d_touch_next.action == PacerAction::kPresentNow);
    CHECK(d_touch_next.effective_reason == ActiveModeReason::kTouchPreempted);
    CHECK(d_touch_next.wake_immediately);
    pacer.NotifyPresented(f3, 41 * kMs);

    // Duplicate/non-monotonic frames are still blocked during touch preemption.
    in.candidate = f2;
    CHECK(pacer.Evaluate(in).drop_reason == DropReason::kNonMonotonicTimestamp);

    // Touch release -> pacing cleanly resumes.
    in.touch_active = false;
    const CandidateFrameMeta f4 = MakeFrame(epoch, 4, 99999999LL, 74 * kMs);
    in.now_monotonic_ns = 74 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = f4;
    const PacerDecision d_resume = pacer.Evaluate(in);
    CHECK(d_resume.action == PacerAction::kPresentNow);
    CHECK(d_resume.effective_mode == PreviewMode::kRealFramePacing);
    pacer.NotifyPresented(f4, 75 * kMs);

    // Next early frame after touch release re-enters deadline wait.
    const CandidateFrameMeta f5 = MakeFrame(epoch, 5, 133333332LL, 96 * kMs);
    in.now_monotonic_ns = 96 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = f5;
    CHECK(pacer.Evaluate(in).action == PacerAction::kWaitUntilDeadline);

    // Touch preempt while waiting WITHOUT a candidate -> kReset + kTouchPreemptCancel!
    in.now_monotonic_ns = 97 * kMs;
    in.has_candidate = false;
    in.touch_active = true;
    const PacerDecision d_touch_cancel = pacer.Evaluate(in);
    CHECK(d_touch_cancel.action == PacerAction::kReset);
    CHECK(d_touch_cancel.drop_reason == DropReason::kTouchPreemptCancel);
    CHECK(d_touch_cancel.effective_reason == ActiveModeReason::kTouchPreempted);
    CHECK(d_touch_cancel.wake_immediately);
}

void TestControlResetsStopBlankAndEpochChanges() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 60.0;
    RealFramePacer pacer(cfg);
    FrameIdentity epoch = MakeEpoch(1, 1, 1, 1);

    // Present frame 1, then enter wait on frame 2.
    const CandidateFrameMeta f1 = MakeFrame(epoch, 1, 0, 2 * kMs);
    PacerInput in{};
    in.now_monotonic_ns = 2 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.active_epoch = epoch;
    in.has_candidate = true;
    in.candidate = f1;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f1, 3 * kMs);

    const CandidateFrameMeta f2 = MakeFrame(epoch, 2, 33333333LL, 22 * kMs);
    in.now_monotonic_ns = 22 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
    in.candidate = f2;
    CHECK(pacer.Evaluate(in).action == PacerAction::kWaitUntilDeadline);

    // Blank pending immediately wakes and resets pacing wait.
    PacerInput blank_in = in;
    blank_in.now_monotonic_ns = 23 * kMs;
    blank_in.blank_pending = true;
    const PacerDecision d_blank = pacer.Evaluate(blank_in);
    CHECK(d_blank.action == PacerAction::kReset);
    CHECK(d_blank.drop_reason == DropReason::kBlankRequested);
    CHECK(d_blank.wake_immediately);

    // Stale pre-blank frame (seq 1) must NEVER flash back after blank!
    in.now_monotonic_ns = 24 * kMs;
    in.candidate = f1;
    CHECK(pacer.Evaluate(in).drop_reason == DropReason::kDuplicateFrameNoNewImage);

    // New post-blank frame (seq 2) presents immediately.
    in.candidate = f2;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f2, 25 * kMs);

    // Display generation change cancels wait and drops old-generation candidate.
    const FrameIdentity epoch_gen2 = MakeEpoch(1, 2, 1, 1);
    PacerInput gen_switch{};
    gen_switch.now_monotonic_ns = 40 * kMs;
    gen_switch.active_epoch = epoch_gen2;
    gen_switch.has_candidate = false;
    const PacerDecision d_gen_reset = pacer.Evaluate(gen_switch);
    CHECK(d_gen_reset.action == PacerAction::kReset);
    CHECK(d_gen_reset.effective_reason == ActiveModeReason::kGenerationChanged);
    CHECK(d_gen_reset.wake_immediately);

    // Old-generation candidate arriving after switch is dropped.
    gen_switch.has_candidate = true;
    gen_switch.candidate = MakeFrame(epoch, 3, 66666666LL, 41 * kMs);
    const PacerDecision d_old_gen = pacer.Evaluate(gen_switch);
    CHECK(d_old_gen.action == PacerAction::kDropCandidate);
    CHECK(d_old_gen.drop_reason == DropReason::kStaleGeneration);

    // Fresh generation can restart capture_seq from 1 cleanly without cross-gen rejection.
    gen_switch.candidate = MakeFrame(epoch_gen2, 1, 10 * kMs, 42 * kMs);
    const PacerDecision d_new_gen = pacer.Evaluate(gen_switch);
    CHECK(d_new_gen.action == PacerAction::kPresentNow);
    CHECK(d_new_gen.accepted_capture_seq == 1);
    pacer.NotifyPresented(gen_switch.candidate, 43 * kMs);

    // Surface epoch swap rejects stale surface frame and accepts new surface frame.
    const FrameIdentity epoch_surf2 = MakeEpoch(1, 2, 2, 1);
    PacerInput surf_in{};
    surf_in.now_monotonic_ns = 60 * kMs;
    surf_in.active_epoch = epoch_surf2;
    surf_in.has_candidate = true;
    surf_in.candidate = MakeFrame(epoch_gen2, 2, 43 * kMs, 60 * kMs);
    CHECK(pacer.Evaluate(surf_in).drop_reason == DropReason::kStaleSurfaceEpoch);

    surf_in.candidate = MakeFrame(epoch_surf2, 2, 43 * kMs, 61 * kMs);
    CHECK(pacer.Evaluate(surf_in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(surf_in.candidate, 62 * kMs);

    // Mode epoch change rejects stale mode candidate.
    const FrameIdentity epoch_mode2 = MakeEpoch(1, 2, 2, 2);
    PacerInput mode_in{};
    mode_in.now_monotonic_ns = 80 * kMs;
    mode_in.active_epoch = epoch_mode2;
    mode_in.has_candidate = true;
    mode_in.candidate = MakeFrame(epoch_surf2, 3, 76 * kMs, 80 * kMs);
    CHECK(pacer.Evaluate(mode_in).drop_reason == DropReason::kStaleModeEpoch);

    // Detach / stop pending wakes immediately with kDrainOrShutdown.
    PacerInput stop_in{};
    stop_in.now_monotonic_ns = 85 * kMs;
    stop_in.active_epoch = epoch_mode2;
    stop_in.detach_or_stop_pending = true;
    const PacerDecision d_stop = pacer.Evaluate(stop_in);
    CHECK(d_stop.action == PacerAction::kReset);
    CHECK(d_stop.drop_reason == DropReason::kDrainOrShutdown);
    CHECK(d_stop.wake_immediately);
}

void TestDisableAndShutdownZeroResidualState() {
    PacerConfig cfg{};
    cfg.enabled = true;
    cfg.display_refresh_hz = 90.0;
    RealFramePacer pacer(cfg);
    const FrameIdentity epoch = MakeEpoch(7, 3, 2, 1);

    // Populate every piece of active state (epoch, presented seq/ts, source median, pending wait).
    const CandidateFrameMeta f1 = MakeFrame(epoch, 1, 100 * kMs, 10 * kMs);
    const CandidateFrameMeta f2 = MakeFrame(epoch, 2, 133333333LL, 44 * kMs);
    const CandidateFrameMeta f3 = MakeFrame(epoch, 3, 166666666LL, 62 * kMs);

    PacerInput in{};
    in.active_epoch = epoch;
    in.has_candidate = true;

    in.now_monotonic_ns = 10 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 11111111LL);
    in.candidate = f1;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f1, 11 * kMs);

    in.now_monotonic_ns = 44 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 11111111LL);
    in.candidate = f2;
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(f2, 45 * kMs);

    in.now_monotonic_ns = 62 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 11111111LL);
    in.candidate = f3;
    CHECK(pacer.Evaluate(in).action == PacerAction::kWaitUntilDeadline);
    CHECK(pacer.HasActiveState());
    CHECK(pacer.LastPresentedCaptureSeq() == 2);
    CHECK(pacer.EstimatedSourcePeriodNs() != kUnknownInt64);

    // 1. Reset(kShutdown) leaves zero residual state.
    pacer.Reset(ResetTrigger::kShutdown, 70 * kMs);
    CHECK(!pacer.HasActiveState());
    CHECK(pacer.LastPresentedCaptureSeq() == kUnknownInt64);
    CHECK(pacer.LastPresentedSourceTimestampNs() == kUnknownInt64);
    CHECK(pacer.EstimatedSourcePeriodNs() == kUnknownInt64);
    CHECK(pacer.ActiveDisplayPeriodNs() == kUnknownInt64);

    // 2. Re-using after shutdown cleanly restores display period and starts fresh.
    in.now_monotonic_ns = 200 * kMs;
    FillVsyncWindow(in, in.now_monotonic_ns, 11111111LL);
    in.candidate = MakeFrame(epoch, 1, 100 * kMs, 200 * kMs);
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    CHECK(pacer.ActiveDisplayPeriodNs() == 11111111LL);
    pacer.NotifyPresented(in.candidate, 201 * kMs);
    CHECK(pacer.HasActiveState());

    // 3. Reset(kDisabled) leaves zero residual state.
    pacer.Reset(ResetTrigger::kDisabled, 210 * kMs);
    CHECK(!pacer.HasActiveState());
    CHECK(pacer.LastPresentedCaptureSeq() == kUnknownInt64);
    CHECK(pacer.LastPresentedSourceTimestampNs() == kUnknownInt64);
    CHECK(pacer.EstimatedSourcePeriodNs() == kUnknownInt64);
    CHECK(pacer.ActiveDisplayPeriodNs() == kUnknownInt64);

    // 4. Disabling via SetConfig also leaves zero residual state.
    in.now_monotonic_ns = 300 * kMs;
    in.candidate = MakeFrame(epoch, 1, 100 * kMs, 300 * kMs);
    CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    pacer.NotifyPresented(in.candidate, 301 * kMs);
    CHECK(pacer.HasActiveState());

    cfg.enabled = false;
    pacer.SetConfig(cfg);
    CHECK(!pacer.HasActiveState());
    CHECK(pacer.LastPresentedCaptureSeq() == kUnknownInt64);
    CHECK(pacer.LastPresentedSourceTimestampNs() == kUnknownInt64);
    CHECK(pacer.EstimatedSourcePeriodNs() == kUnknownInt64);
    CHECK(pacer.ActiveDisplayPeriodNs() == kUnknownInt64);
}

void TestVsyncOnlySwitchSpuriousWakeupsAnd100CycleStress() {
    // 1. VSync-only dynamic 60 -> 90 -> 120 Hz switch (no explicit Hz/period in config).
    {
        PacerConfig cfg{};
        cfg.enabled = true;
        RealFramePacer pacer(cfg);
        const FrameIdentity epoch = MakeEpoch(3, 1, 1, 1);

        const int64_t periods[] = {16666667LL, 11111111LL, 8333333LL};
        int64_t now_ns = 1200000000000000LL;  // ~13.8 days uptime (large int64_t safety check).
        for (int idx = 0; idx < 3; ++idx) {
            PacerInput in{};
            in.now_monotonic_ns = now_ns;
            in.last_vsync_monotonic_ns = now_ns - periods[idx] / 2;
            in.next_vsync_monotonic_ns = in.last_vsync_monotonic_ns + periods[idx];
            in.active_epoch = epoch;
            in.has_candidate = true;
            in.candidate = MakeFrame(epoch, idx + 1, (idx + 1) * 33333333LL, now_ns);
            const PacerDecision d = pacer.Evaluate(in);
            CHECK(d.action == PacerAction::kPresentNow);
            CHECK(pacer.ActiveDisplayPeriodNs() == periods[idx]);
            pacer.NotifyPresented(in.candidate, now_ns + 1 * kMs);
            now_ns += 33333333LL;
        }
    }

    // 2. Spurious wakeups before deadline keep deterministic wait_until without early present.
    {
        PacerConfig cfg{};
        cfg.enabled = true;
        cfg.display_refresh_hz = 60.0;
        cfg.safety_margin_ns = 1 * kMs;
        RealFramePacer pacer(cfg);
        const FrameIdentity epoch = MakeEpoch(4, 1, 1, 1);

        const CandidateFrameMeta f1 = MakeFrame(epoch, 1, 0, 2 * kMs);
        PacerInput in{};
        in.now_monotonic_ns = 2 * kMs;
        FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
        in.active_epoch = epoch;
        in.has_candidate = true;
        in.candidate = f1;
        CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
        pacer.NotifyPresented(f1, 3 * kMs);

        const CandidateFrameMeta f2 = MakeFrame(epoch, 2, 33333333LL, 22 * kMs);
        in.now_monotonic_ns = 22 * kMs;
        FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
        in.candidate = f2;
        const PacerDecision first_wait = pacer.Evaluate(in);
        CHECK(first_wait.action == PacerAction::kWaitUntilDeadline);

        for (int step = 1; step <= 4; ++step) {
            in.now_monotonic_ns = 22 * kMs + step * 2 * kMs;
            FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
            const PacerDecision again = pacer.Evaluate(in);
            CHECK(again.action == PacerAction::kWaitUntilDeadline);
            CHECK(again.wait_until_monotonic_ns == first_wait.wait_until_monotonic_ns);
            CHECK(again.target_present_monotonic_ns == first_wait.target_present_monotonic_ns);
        }

        in.now_monotonic_ns = first_wait.wait_until_monotonic_ns;
        FillVsyncWindow(in, in.now_monotonic_ns, 16666667LL);
        CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
    }

    // 3. 100-cycle attach / present / blank / surface-swap / generation-change / shutdown stress.
    {
        PacerConfig cfg{};
        cfg.enabled = true;
        cfg.display_refresh_hz = 59.94;
        RealFramePacer pacer(cfg);

        int64_t t_ns = 50 * kMs;
        for (uint64_t cycle = 1; cycle <= 100; ++cycle) {
            const FrameIdentity ep = MakeEpoch(cycle, static_cast<int64_t>(cycle), cycle, 1);
            const CandidateFrameMeta f1 = MakeFrame(ep, 1, 100 * kMs, t_ns);
            PacerInput in{};
            in.now_monotonic_ns = t_ns;
            FillVsyncWindow(in, t_ns, 16683350LL);
            in.active_epoch = ep;
            in.has_candidate = true;
            in.candidate = f1;
            CHECK(pacer.Evaluate(in).action == PacerAction::kPresentNow);
            pacer.NotifyPresented(f1, t_ns + 1 * kMs);

            // Stale NotifyPresented from previous generation must not overwrite current seq.
            if (cycle > 1) {
                const FrameIdentity prev_ep =
                    MakeEpoch(cycle - 1, static_cast<int64_t>(cycle - 1), cycle - 1, 1);
                pacer.NotifyPresented(MakeFrame(prev_ep, 99, 999 * kMs, t_ns), t_ns);
                CHECK(pacer.LastPresentedCaptureSeq() == 1);
            }

            // Blank then verify stale frame 1 cannot flash back.
            PacerInput blank = in;
            blank.now_monotonic_ns = t_ns + 10 * kMs;
            blank.blank_pending = true;
            CHECK(pacer.Evaluate(blank).action == PacerAction::kReset);

            in.now_monotonic_ns = t_ns + 12 * kMs;
            CHECK(pacer.Evaluate(in).drop_reason == DropReason::kDuplicateFrameNoNewImage);

            // Shutdown leaves zero residual state on every cycle.
            pacer.Reset(ResetTrigger::kShutdown, t_ns + 15 * kMs);
            CHECK(!pacer.HasActiveState());
            CHECK(pacer.LastPresentedCaptureSeq() == kUnknownInt64);
            CHECK(pacer.ActiveDisplayPeriodNs() == kUnknownInt64);

            t_ns += 50 * kMs;
        }
    }
}

}  // namespace

int main() {
    TestDefaultOffPassthroughAndZeroState();
    TestDynamicDisplayPeriodsAndUnsupportedRefreshFallback();
    TestOrderedJitteredStreamsAt60_90_120Hz();
    TestNoDuplicateSwapAndDuplicateFrameRejection();
    TestReverseAndNonMonotonicTimestamps();
    TestBurstLatestCandidateOnlyAndQueueOverwrite();
    TestStreamGapStallAndCleanRecovery();
    TestSlowCallbackAndSustainedLagPullback();
    TestMidStreamRefreshRateTransitions60To90To120To60();
    TestMultiRate24_30_60FpsNonDivisibleCadence();
    TestTouchPreemptionImmediateWakeAndResume();
    TestControlResetsStopBlankAndEpochChanges();
    TestDisableAndShutdownZeroResidualState();
    TestVsyncOnlySwitchSpuriousWakeupsAnd100CycleStress();

    if (g_failures != 0) {
        std::cerr << "test_preview_pacer FAILED with " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "test_preview_pacer PASSED (14/14 test suites)\n";
    return 0;
}
