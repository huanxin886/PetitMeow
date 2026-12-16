#include "preview_interpolator.h"

#include <algorithm>
#include <cmath>

namespace petit::preview {

bool ShouldFallbackSceneCut(float globalMeanAbsDiff, float threshold) {
    if (!std::isfinite(globalMeanAbsDiff) || globalMeanAbsDiff < 0.0f) {
        return true;
    }
    return globalMeanAbsDiff >= threshold;
}

bool ShouldLockPixelToCurrent(float hudMask, float confidence, float minConfidence) {
    if (!std::isfinite(hudMask) || !std::isfinite(confidence)) {
        return true;
    }
    if (hudMask >= 0.5f) {
        return true;
    }
    return confidence < minConfidence;
}

float SrgbToLinear(float c) {
    const float x = std::clamp(c, 0.0f, 1.0f);
    if (x <= 0.04045f) {
        return x / 12.92f;
    }
    return std::pow((x + 0.055f) / 1.055f, 2.4f);
}

float LinearToSrgb(float l) {
    const float x = std::clamp(l, 0.0f, 1.0f);
    if (x <= 0.0031308f) {
        return x * 12.92f;
    }
    return 1.055f * std::pow(x, 1.0f / 2.4f) - 0.055f;
}

float BlendSrgbLinear(float srgbA, float srgbB, float t) {
    const float alpha = std::clamp(t, 0.0f, 1.0f);
    const float linA = SrgbToLinear(srgbA);
    const float linB = SrgbToLinear(srgbB);
    return LinearToSrgb(linA + (linB - linA) * alpha);
}

InterpolationScheduler::InterpolationScheduler(const InterpolationConfig &cfg)
        : cfg_(cfg) {}

void InterpolationScheduler::SetConfig(const InterpolationConfig &cfg) {
    cfg_ = cfg;
}

void InterpolationScheduler::Reset() {
    has_prev_real_ = false;
    has_curr_real_ = false;
    prev_real_present_ns_ = kUnknownInt64;
    curr_real_present_ns_ = kUnknownInt64;
    prev_source_ts_ns_ = kUnknownInt64;
    curr_source_ts_ns_ = kUnknownInt64;
    estimated_interval_ns_ = kUnknownInt64;
    display_generation_ = 0;
    surface_epoch_ = 0;
    mode_epoch_ = 0;
    synthetic_emitted_for_pair_ = false;
}

void InterpolationScheduler::OnRealFramePresented(int64_t presentMonotonicNs,
                                                  int64_t sourceTimestampNs,
                                                  int64_t displayGeneration,
                                                  uint64_t surfaceEpoch,
                                                  uint64_t modeEpoch) {
    if (presentMonotonicNs <= 0) {
        return;
    }
    if (has_curr_real_ &&
        (displayGeneration != display_generation_ ||
         surfaceEpoch != surface_epoch_ ||
         modeEpoch != mode_epoch_)) {
        Reset();
    }

    display_generation_ = displayGeneration;
    surface_epoch_ = surfaceEpoch;
    mode_epoch_ = modeEpoch;

    if (has_curr_real_) {
        prev_real_present_ns_ = curr_real_present_ns_;
        prev_source_ts_ns_ = curr_source_ts_ns_;
        has_prev_real_ = true;

        int64_t intervalNs = presentMonotonicNs - prev_real_present_ns_;
        if (sourceTimestampNs > 0 && prev_source_ts_ns_ > 0) {
            const int64_t srcDelta = sourceTimestampNs - prev_source_ts_ns_;
            if (srcDelta >= cfg_.min_source_interval_ns / 2 &&
                srcDelta <= cfg_.max_source_interval_ns * 2) {
                intervalNs = srcDelta;
            }
        }
        if (intervalNs > 0) {
            if (estimated_interval_ns_ == kUnknownInt64) {
                estimated_interval_ns_ = intervalNs;
            } else {
                // Smooth EMA (0.75 prev + 0.25 new) to absorb minor jitter.
                estimated_interval_ns_ =
                        (estimated_interval_ns_ * 3 + intervalNs) / 4;
            }
        }
    }

    curr_real_present_ns_ = presentMonotonicNs;
    curr_source_ts_ns_ = sourceTimestampNs;
    has_curr_real_ = true;
    synthetic_emitted_for_pair_ = false;
}

InterpDecision InterpolationScheduler::Evaluate(const InterpScheduleInput &input) const {
    InterpDecision decision{};
    if (input.effective_mode != PreviewMode::kOpticalFlow60 ||
        !input.has_valid_history_pair ||
        input.queue_has_real_frame ||
        input.touch_active ||
        input.blank_pending ||
        input.detach_or_stop_pending ||
        gpu_budget_tripped_) {
        return decision;
    }
    if (!has_prev_real_ || !has_curr_real_ || synthetic_emitted_for_pair_) {
        return decision;
    }
    if (input.display_generation != display_generation_ ||
        input.surface_epoch != surface_epoch_ ||
        input.mode_epoch != mode_epoch_) {
        return decision;
    }
    if (input.now_monotonic_ns <= 0 || estimated_interval_ns_ == kUnknownInt64) {
        return decision;
    }
    if (estimated_interval_ns_ < cfg_.min_source_interval_ns ||
        estimated_interval_ns_ > cfg_.max_source_interval_ns) {
        return decision;
    }

    const int64_t minOutputPeriodNs = (cfg_.max_output_fps > 0.0)
            ? static_cast<int64_t>(std::llround(1000000000.0 / cfg_.max_output_fps))
            : 16666667LL;
    const int64_t halfIntervalNs = std::max(estimated_interval_ns_ / 2, minOutputPeriodNs);
    const int64_t targetNs = curr_real_present_ns_ + halfIntervalNs;

    // Never emit if we are already past ~85% of the interval (next real frame is imminent).
    const int64_t lateCutoffNs = curr_real_present_ns_ + (estimated_interval_ns_ * 85) / 100;
    if (input.now_monotonic_ns >= lateCutoffNs) {
        return decision;
    }

    decision.target_present_monotonic_ns = targetNs;
    decision.alpha = 0.5f;
    if (input.now_monotonic_ns + cfg_.midpoint_lead_margin_ns >= targetNs) {
        decision.action = InterpAction::kEmitSyntheticMidpoint;
    } else {
        decision.action = InterpAction::kWaitUntilMidpoint;
        decision.wait_until_monotonic_ns = targetNs - cfg_.midpoint_lead_margin_ns;
    }
    return decision;
}

void InterpolationScheduler::OnSyntheticFrameEmitted(int64_t /*presentMonotonicNs*/) {
    synthetic_emitted_for_pair_ = true;
    ++total_synthetic_emitted_;
}

bool InterpolationScheduler::ObserveGpuTimeNs(int64_t gpuTimeNs) {
    if (gpuTimeNs <= 0) {
        return gpu_budget_tripped_;
    }
    if (gpuTimeNs > cfg_.gpu_budget_ns) {
        ++consecutive_over_budget_;
        if (consecutive_over_budget_ >= cfg_.gpu_over_budget_limit) {
            gpu_budget_tripped_ = true;
        }
    } else {
        consecutive_over_budget_ = 0;
    }
    return gpu_budget_tripped_;
}

void InterpolationScheduler::ClearGpuBudgetTrip() {
    consecutive_over_budget_ = 0;
    gpu_budget_tripped_ = false;
}

}  // namespace petit::preview
