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

}  // namespace

int main() {
    TestStrictMidpointAndMaxOneSyntheticPerPair();
    TestImmediateCancellationOnTouchGuardOrRealFrame();
    Test60FpsCapAndFastSourceBypass();
    TestQualityGuardsAndW3cSrgbLinearBlend();
    TestGpuBudgetTripAndRecovery();
    TestShaderCompileFallbackDegradesToRealFramePacing();
    std::cout << "test_preview_p3_interpolator: ALL PASSED\n";
    return 0;
}
