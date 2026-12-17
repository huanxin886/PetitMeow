#include "preview_interpolator.h"

#include <cassert>
#include <cmath>
#include <iostream>

using namespace petit::preview;

namespace {

void TestStrictMidpointAndMaxOneSyntheticPerPair() {
    InterpolationScheduler sched;
    const int64_t t0 = 1000000000LL;
    const int64_t interval30 = 33333333LL;  // 30 FPS

    sched.OnRealFramePresented(t0, t0, 1, 10, 3);
    InterpScheduleInput in{};
    in.now_monotonic_ns = t0 + 16666667LL;
    in.effective_mode = PreviewMode::kOpticalFlow60;
    in.has_valid_history_pair = true;
    in.display_generation = 1;
    in.surface_epoch = 10;
    in.mode_epoch = 3;

    // Only 1 real frame seen -> cannot synthesize yet.
    assert(sched.Evaluate(in).action == InterpAction::kNone);

    // Second real frame arrives -> pair ready.
    const int64_t t1 = t0 + interval30;
    sched.OnRealFramePresented(t1, t1, 1, 10, 3);

    // Immediately after t1 -> should wait until midpoint.
    in.now_monotonic_ns = t1 + 2000000LL;
    const InterpDecision waitDec = sched.Evaluate(in);
    assert(waitDec.action == InterpAction::kWaitUntilMidpoint);
    assert(std::fabs(waitDec.alpha - 0.5f) < 1e-6f);
    assert(waitDec.target_present_monotonic_ns >= t1 + 16666666LL);

    // At midpoint -> should emit exactly one synthetic midpoint frame.
    in.now_monotonic_ns = waitDec.target_present_monotonic_ns;
    const InterpDecision emitDec = sched.Evaluate(in);
    assert(emitDec.action == InterpAction::kEmitSyntheticMidpoint);
    assert(std::fabs(emitDec.alpha - 0.5f) < 1e-6f);

    sched.OnSyntheticFrameEmitted(in.now_monotonic_ns);
    assert(sched.SyntheticEmittedForPair());
    assert(sched.TotalSyntheticEmitted() == 1);

    // Hard invariant: NEVER emit a second synthetic frame for the same real pair!
    in.now_monotonic_ns += 5000000LL;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
}

void TestImmediateCancellationOnTouchGuardOrRealFrame() {
    InterpolationScheduler sched;
    const int64_t t0 = 2000000000LL;
    const int64_t t1 = t0 + 33333333LL;
    sched.OnRealFramePresented(t0, t0, 1, 20, 4);
    sched.OnRealFramePresented(t1, t1, 1, 20, 4);

    InterpScheduleInput in{};
    in.now_monotonic_ns = t1 + 16666667LL;
    in.effective_mode = PreviewMode::kOpticalFlow60;
    in.has_valid_history_pair = true;
    in.display_generation = 1;
    in.surface_epoch = 20;
    in.mode_epoch = 4;
    assert(sched.Evaluate(in).action == InterpAction::kEmitSyntheticMidpoint);

    // Touch active -> immediate cancel.
    in.touch_active = true;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
    in.touch_active = false;

    // New real frame queued -> immediate cancel.
    in.queue_has_real_frame = true;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
    in.queue_has_real_frame = false;

    // Degraded mode (e.g., thermal throttle -> kRealFramePacing, or OFF) -> immediate cancel.
    in.effective_mode = PreviewMode::kRealFramePacing;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
    in.effective_mode = PreviewMode::kPassthroughOff;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
    in.effective_mode = PreviewMode::kOpticalFlow60;

    // Generation or surface epoch mismatch -> immediate cancel.
    in.display_generation = 2;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
    in.display_generation = 1;
    in.surface_epoch = 21;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
    in.surface_epoch = 20;

    // Blank or detach -> immediate cancel.
    in.blank_pending = true;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
    in.blank_pending = false;
    in.detach_or_stop_pending = true;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
}

void Test60FpsCapAndFastSourceBypass() {
    InterpolationScheduler sched;
    const int64_t t0 = 3000000000LL;
    // Source already running at 60 FPS (16.67 ms interval) -> skip synthesis.
    sched.OnRealFramePresented(t0, t0, 1, 1, 1);
    sched.OnRealFramePresented(t0 + 16666667LL, t0 + 16666667LL, 1, 1, 1);

    InterpScheduleInput in{};
    in.now_monotonic_ns = t0 + 25000000LL;
    in.effective_mode = PreviewMode::kOpticalFlow60;
    in.has_valid_history_pair = true;
    in.display_generation = 1;
    in.surface_epoch = 1;
    in.mode_epoch = 1;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
}

void TestQualityGuardsAndW3cSrgbLinearBlend() {
    // Scene cut guard.
    assert(!ShouldFallbackSceneCut(0.05f));
    assert(ShouldFallbackSceneCut(0.25f));
    assert(ShouldFallbackSceneCut(-0.1f));

    // HUD & confidence guard.
    assert(!ShouldLockPixelToCurrent(0.1f, 0.8f));
    assert(ShouldLockPixelToCurrent(0.75f, 0.9f));   // Static HUD locked to T_n
    assert(ShouldLockPixelToCurrent(0.0f, 0.2f));    // Low confidence/occlusion locked to T_n

    // W3C sRGB linear midpoint blend of 0.0 and 1.0 must equal LinearToSrgb(0.5) ~= 0.7353569,
    // NOT naive gamma-space 0.5!
    const float mid = BlendSrgbLinear(0.0f, 1.0f, 0.5f);
    assert(std::fabs(mid - 0.7353569f) < 0.001f);
    // Identical endpoints stay lossless.
    const float same = BlendSrgbLinear(0.42f, 0.42f, 0.5f);
    assert(std::fabs(same - 0.42f) < 1e-5f);
}

void TestGpuBudgetTripAndRecovery() {
    InterpolationScheduler sched;
    const int64_t t0 = 4000000000LL;
    const int64_t t1 = t0 + 33333333LL;
    sched.OnRealFramePresented(t0, t0, 1, 1, 1);
    sched.OnRealFramePresented(t1, t1, 1, 1, 1);

    for (int i = 0; i < 4; ++i) {
        assert(!sched.ObserveGpuTimeNs(8000000LL));  // 8ms > 6ms budget
    }
    assert(sched.ObserveGpuTimeNs(8000000LL));  // 5th consecutive -> tripped
    assert(sched.IsGpuBudgetExceeded());

    InterpScheduleInput in{};
    in.now_monotonic_ns = t1 + 16666667LL;
    in.effective_mode = PreviewMode::kOpticalFlow60;
    in.has_valid_history_pair = true;
    in.display_generation = 1;
    in.surface_epoch = 1;
    in.mode_epoch = 1;
    assert(sched.Evaluate(in).action == InterpAction::kNone);

    sched.ClearGpuBudgetTrip();
    assert(!sched.IsGpuBudgetExceeded());
    assert(sched.Evaluate(in).action == InterpAction::kEmitSyntheticMidpoint);
}

void TestShaderCompileFallbackDegradesToRealFramePacing() {
    PreviewGuardState guard{};
    const auto withRefresh = ResolveGuardedPreviewMode(
            PreviewMode::kOpticalFlow60,
            true,
            false,
            guard,
            60000,
            true,
            true);
    assert(withRefresh.effective_mode == PreviewMode::kRealFramePacing);
    assert(withRefresh.effective_reason == ActiveModeReason::kShaderCompileFallback);

    const auto noRefresh = ResolveGuardedPreviewMode(
            PreviewMode::kOpticalFlow60,
            true,
            false,
            guard,
            0,
            true,
            true);
    assert(noRefresh.effective_mode == PreviewMode::kPassthroughOff);
    assert(noRefresh.effective_reason == ActiveModeReason::kShaderCompileFallback);
}

void Test120FpsCap60To120Midpoint() {
    InterpolationScheduler sched;
    const int64_t t0 = 5000000000LL;
    const int64_t interval60 = 16666667LL;  // 60 FPS real source
    sched.OnRealFramePresented(t0, t0, 1, 30, 5);
    sched.OnRealFramePresented(t0 + interval60, t0 + interval60, 1, 30, 5);

    InterpScheduleInput in{};
    in.now_monotonic_ns = t0 + interval60 + 2000000LL;
    in.effective_mode = PreviewMode::kOpticalFlow120;
    in.has_valid_history_pair = true;
    in.display_generation = 1;
    in.surface_epoch = 30;
    in.mode_epoch = 5;
    in.display_refresh_milli_hz = 120000;

    // 60 FPS source on 120 Hz screen -> wait for 1 midpoint (alpha = 0.5).
    const InterpDecision waitDec = sched.Evaluate(in);
    assert(waitDec.action == InterpAction::kWaitUntilMidpoint);
    assert(std::fabs(waitDec.alpha - 0.5f) < 1e-5f);
    assert(!waitDec.reuse_cached_flow);

    in.now_monotonic_ns = waitDec.target_present_monotonic_ns;
    const InterpDecision emitDec = sched.Evaluate(in);
    assert(emitDec.action == InterpAction::kEmitSyntheticMidpoint);
    assert(std::fabs(emitDec.alpha - 0.5f) < 1e-5f);
    assert(!emitDec.reuse_cached_flow);

    sched.OnSyntheticFrameEmitted(in.now_monotonic_ns);
    // Must not emit a 2nd synthetic frame for a 60 FPS pair.
    in.now_monotonic_ns += 4000000LL;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
}

void Test120FpsCap30To120MultiSubframeAndFlowReuse() {
    InterpolationScheduler sched;
    const int64_t t0 = 6000000000LL;
    const int64_t interval30 = 33333333LL;  // 30 FPS real source
    sched.OnRealFramePresented(t0, t0, 1, 31, 6);
    sched.OnRealFramePresented(t0 + interval30, t0 + interval30, 1, 31, 6);

    InterpScheduleInput in{};
    in.effective_mode = PreviewMode::kOpticalFlow120;
    in.has_valid_history_pair = true;
    in.display_generation = 1;
    in.surface_epoch = 31;
    in.mode_epoch = 6;
    in.display_refresh_milli_hz = 120000;

    // 30 FPS -> 120 FPS: 3 subframes at alpha = 0.25, 0.50, 0.75.
    const float expectedAlphas[3] = {0.25f, 0.50f, 0.75f};
    const bool expectedReuse[3] = {false, true, true};
    int64_t cursorNs = t0 + interval30 + 1000000LL;

    for (int i = 0; i < 3; ++i) {
        in.now_monotonic_ns = cursorNs;
        const InterpDecision waitDec = sched.Evaluate(in);
        assert(waitDec.action == InterpAction::kWaitUntilMidpoint);
        assert(std::fabs(waitDec.alpha - expectedAlphas[i]) < 1e-4f);
        assert(waitDec.reuse_cached_flow == expectedReuse[i]);

        in.now_monotonic_ns = waitDec.target_present_monotonic_ns;
        const InterpDecision emitDec = sched.Evaluate(in);
        assert(emitDec.action == InterpAction::kEmitSyntheticMidpoint);
        assert(std::fabs(emitDec.alpha - expectedAlphas[i]) < 1e-4f);
        assert(emitDec.reuse_cached_flow == expectedReuse[i]);

        sched.OnSyntheticFrameEmitted(in.now_monotonic_ns);
        cursorNs = in.now_monotonic_ns + 1000000LL;
    }

    assert(sched.TotalSyntheticEmitted() == 3);
    // Hard cap: no 4th synthetic frame for this real pair.
    in.now_monotonic_ns = cursorNs + 2000000LL;
    assert(sched.Evaluate(in).action == InterpAction::kNone);
}

void Test120FpsGuardedSteppedFallback() {
    PreviewGuardState guard{};
    // Normal 120 Hz screen -> kOpticalFlow120 active.
    const auto active120 = ResolveGuardedPreviewMode(
            PreviewMode::kOpticalFlow120, true, false, guard, 120000, true, false);
    assert(active120.effective_mode == PreviewMode::kOpticalFlow120);
    assert(active120.effective_reason == ActiveModeReason::kUserEnabled);

    // 60 Hz screen (< 90 Hz) -> stepped fallback to kOpticalFlow60.
    const auto lowRefresh = ResolveGuardedPreviewMode(
            PreviewMode::kOpticalFlow120, true, false, guard, 60000, true, false);
    assert(lowRefresh.effective_mode == PreviewMode::kOpticalFlow60);
    assert(lowRefresh.effective_reason == ActiveModeReason::kRefreshRateUnsupported);

    // Thermal throttle (42°C) -> stepped fallback from 120 FPS to 60 FPS.
    guard.thermal_throttle = true;
    const auto throttled120 = ResolveGuardedPreviewMode(
            PreviewMode::kOpticalFlow120, true, false, guard, 120000, true, false);
    assert(throttled120.effective_mode == PreviewMode::kOpticalFlow60);
    assert(throttled120.effective_reason == ActiveModeReason::kThermalOrBudgetFallback);

    // Thermal critical (45°C) -> immediate passthrough OFF.
    guard.thermal_critical = true;
    const auto critical120 = ResolveGuardedPreviewMode(
            PreviewMode::kOpticalFlow120, true, false, guard, 120000, true, false);
    assert(critical120.effective_mode == PreviewMode::kPassthroughOff);
    assert(critical120.effective_reason == ActiveModeReason::kThermalOrBudgetFallback);

    // Touch preempt -> immediate passthrough OFF.
    guard = PreviewGuardState{};
    const auto touched120 = ResolveGuardedPreviewMode(
            PreviewMode::kOpticalFlow120, true, true, guard, 120000, true, false);
    assert(touched120.effective_mode == PreviewMode::kPassthroughOff);
    assert(touched120.effective_reason == ActiveModeReason::kTouchPreempted);
}

void Test120FpsBypassWhenDesiredSlotsZeroAndAbortCurrentPair() {
    InterpolationScheduler sched;
    const int64_t t0 = 20000000000LL;
    const int64_t interval60 = 16666667LL;  // 60 FPS source
    sched.OnRealFramePresented(t0, t0, 1, 1, 1);
    sched.OnRealFramePresented(t0 + interval60, t0 + interval60, 1, 1, 1);

    InterpScheduleInput in{};
    in.effective_mode = PreviewMode::kOpticalFlow120;
    in.has_valid_history_pair = true;
    in.display_generation = 1;
    in.surface_epoch = 1;
    in.mode_epoch = 1;
    in.display_refresh_milli_hz = 90000;  // 90 Hz screen + 60 FPS source -> desiredSlots == 0
    in.now_monotonic_ns = t0 + interval60 + interval60 / 2;
    const auto d90 = sched.Evaluate(in);
    assert(d90.action == InterpAction::kNone);

    // 120 Hz screen + 90 FPS source -> desiredSlots == 0 -> kNone
    sched.Reset();
    const int64_t interval90 = 11111111LL;
    sched.OnRealFramePresented(t0, t0, 1, 1, 1);
    sched.OnRealFramePresented(t0 + interval90, t0 + interval90, 1, 1, 1);
    in.display_refresh_milli_hz = 120000;
    in.now_monotonic_ns = t0 + interval90 + interval90 / 2;
    const auto d120_90 = sched.Evaluate(in);
    assert(d120_90.action == InterpAction::kNone);

    // AbortCurrentPair() blocks remaining subframes for the pair without incrementing TotalSyntheticEmitted()
    sched.Reset();
    const int64_t interval30 = 33333333LL;
    sched.OnRealFramePresented(t0, t0, 1, 1, 1);
    sched.OnRealFramePresented(t0 + interval30, t0 + interval30, 1, 1, 1);
    in.now_monotonic_ns = t0 + interval30 + interval30 / 4;
    const auto beforeAbort = sched.Evaluate(in);
    assert(beforeAbort.action == InterpAction::kEmitSyntheticMidpoint);
    const uint64_t countBefore = sched.TotalSyntheticEmitted();
    sched.AbortCurrentPair();
    assert(sched.TotalSyntheticEmitted() == countBefore);
    const auto afterAbort = sched.Evaluate(in);
    assert(afterAbort.action == InterpAction::kNone);
}

}  // namespace

int main() {
    TestStrictMidpointAndMaxOneSyntheticPerPair();
    TestImmediateCancellationOnTouchGuardOrRealFrame();
    Test60FpsCapAndFastSourceBypass();
    TestQualityGuardsAndW3cSrgbLinearBlend();
    TestGpuBudgetTripAndRecovery();
    TestShaderCompileFallbackDegradesToRealFramePacing();
    Test120FpsCap60To120Midpoint();
    Test120FpsCap30To120MultiSubframeAndFlowReuse();
    Test120FpsGuardedSteppedFallback();
    Test120FpsBypassWhenDesiredSlotsZeroAndAbortCurrentPair();
    std::cout << "test_preview_p3_interpolator: ALL PASSED\n";
    return 0;
}
