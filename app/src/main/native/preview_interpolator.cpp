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
    synthetics_emitted_for_pair_ = 0;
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
            const int64_t minValidDelta =
                    std::min(cfg_.min_source_interval_ns, cfg_.high_fps_min_source_interval_ns) / 2;
            if (srcDelta >= minValidDelta &&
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
    synthetics_emitted_for_pair_ = 0;
}

InterpDecision InterpolationScheduler::Evaluate(const InterpScheduleInput &input) const {
    InterpDecision decision{};
    if (!IsOpticalFlowMode(input.effective_mode) ||
        !input.has_valid_history_pair ||
        input.queue_has_real_frame ||
        input.touch_active ||
        input.blank_pending ||
        input.detach_or_stop_pending ||
        gpu_budget_tripped_) {
        return decision;
    }
    if (!has_prev_real_ || !has_curr_real_) {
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

    const bool is120Cap = (input.effective_mode == PreviewMode::kOpticalFlow120);
    const int64_t minSrcIntervalNs =
            is120Cap ? cfg_.high_fps_min_source_interval_ns : cfg_.min_source_interval_ns;
    if (estimated_interval_ns_ < minSrcIntervalNs ||
        estimated_interval_ns_ > cfg_.max_source_interval_ns) {
        return decision;
    }

    double targetCapFps = is120Cap ? cfg_.high_fps_max_output_fps : cfg_.max_output_fps;
    if (targetCapFps <= 0.0) {
        targetCapFps = is120Cap ? 120.0 : 60.0;
    }
    if (input.display_refresh_milli_hz > 0) {
        const double displayHz = static_cast<double>(input.display_refresh_milli_hz) / 1000.0;
        if (displayHz > 0.0) {
            targetCapFps = std::min(targetCapFps, displayHz);
        }
    }

    const int64_t minOutputPeriodNs = static_cast<int64_t>(std::llround(1000000000.0 / targetCapFps));
    int32_t maxSyntheticsForPair = 1;
    if (is120Cap) {
        // 按目标帧率上限与源帧率估算子帧数量（如 30->120 为 3 帧，30->90 为 2 帧，60->120 为 1 帧）
        const double sourceFps = 1000000000.0 / static_cast<double>(estimated_interval_ns_);
        const int32_t desiredSlots = static_cast<int32_t>(std::floor(targetCapFps / sourceFps + 0.15)) - 1;
        if (desiredSlots <= 0) {
            return decision;
        }
        const int32_t hardCap = std::clamp(cfg_.max_synthetics_per_pair_120, 1, 3);
        maxSyntheticsForPair = std::clamp(desiredSlots, 1, hardCap);
    }

    if (synthetics_emitted_for_pair_ >= maxSyntheticsForPair) {
        return decision;
    }

    const int32_t nextSlot = synthetics_emitted_for_pair_ + 1;  // 1..maxSyntheticsForPair
    const int32_t totalSegments = maxSyntheticsForPair + 1;
    const float alpha = static_cast<float>(nextSlot) / static_cast<float>(totalSegments);
    const int64_t idealOffsetNs =
            (estimated_interval_ns_ * static_cast<int64_t>(nextSlot)) /
            static_cast<int64_t>(totalSegments);
    const int64_t minOffsetNs = minOutputPeriodNs * static_cast<int64_t>(nextSlot);
    const int64_t targetNs = curr_real_present_ns_ + std::max(idealOffsetNs, minOffsetNs);

    // 接近下一真实帧（超过 85% 周期）绝不强行补帧，避免挤压真帧上屏
    const int64_t lateCutoffNs = curr_real_present_ns_ + (estimated_interval_ns_ * 85) / 100;
    if (input.now_monotonic_ns >= lateCutoffNs || targetNs >= lateCutoffNs) {
        return decision;
    }

    decision.target_present_monotonic_ns = targetNs;
    decision.alpha = alpha;
    decision.reuse_cached_flow = (synthetics_emitted_for_pair_ > 0);
    if (input.now_monotonic_ns + cfg_.midpoint_lead_margin_ns >= targetNs) {
        decision.action = InterpAction::kEmitSyntheticMidpoint;
    } else {
        decision.action = InterpAction::kWaitUntilMidpoint;
        decision.wait_until_monotonic_ns = targetNs - cfg_.midpoint_lead_margin_ns;
    }
    return decision;
}

void InterpolationScheduler::OnSyntheticFrameEmitted(int64_t /*presentMonotonicNs*/) {
    ++synthetics_emitted_for_pair_;
    ++total_synthetic_emitted_;
}

void InterpolationScheduler::AbortCurrentPair() {
    synthetics_emitted_for_pair_ = std::max(cfg_.max_synthetics_per_pair_120, 1) + 1;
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
