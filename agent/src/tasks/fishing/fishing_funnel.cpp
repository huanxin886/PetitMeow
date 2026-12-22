#include "petit/fishing_funnel.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "petit/json_lite.hpp"
#include "petit/tasks.hpp"

namespace petit {

namespace {

double compute_percentile_sorted(const std::vector<double>& sorted, double q) {
    if (sorted.empty()) return 0.0;
    if (sorted.size() == 1) return sorted.front();
    const double clamped_q = std::clamp(q, 0.0, 1.0);
    const double pos = clamped_q * static_cast<double>(sorted.size() - 1);
    const std::size_t lo = static_cast<std::size_t>(std::floor(pos));
    const std::size_t hi = std::min(sorted.size() - 1, lo + 1);
    const double frac = pos - static_cast<double>(lo);
    return sorted[lo] + (sorted[hi] - sorted[lo]) * frac;
}

std::string format_ms_pair(double p50_ms, double p95_ms) {
    char buf[64];
    std::snprintf(buf, sizeof(buf), "%.0f/%.0fms", std::max(0.0, p50_ms), std::max(0.0, p95_ms));
    return std::string(buf);
}

std::string format_minutes_1dp(double elapsed_s) {
    char buf[32];
    const double mins = std::max(0.0, elapsed_s) / 60.0;
    std::snprintf(buf, sizeof(buf), "%.1f", mins);
    return std::string(buf);
}

} // namespace

ReservoirLatencyTracker::ReservoirLatencyTracker(std::size_t capacity, std::uint64_t seed)
    : capacity_(std::max<std::size_t>(1, capacity)), rng_(seed) {
    samples_.reserve(capacity_);
}

void ReservoirLatencyTracker::record(double value_ms) {
    if (!std::isfinite(value_ms) || value_ms < 0.0) return;
    ++seen_;
    sum_ms_ += value_ms;
    if (seen_ == 1 || value_ms > max_ms_) {
        max_ms_ = value_ms;
    }
    if (samples_.size() < capacity_) {
        samples_.push_back(value_ms);
        return;
    }
    std::uniform_int_distribution<std::uint64_t> dist(0, seen_ - 1);
    const std::uint64_t slot = dist(rng_);
    if (slot < capacity_) {
        samples_[static_cast<std::size_t>(slot)] = value_ms;
    }
}

void ReservoirLatencyTracker::reset() {
    seen_ = 0;
    sum_ms_ = 0.0;
    max_ms_ = 0.0;
    samples_.clear();
}

StageLatencyStats ReservoirLatencyTracker::stats() const {
    StageLatencyStats out{};
    out.count = seen_;
    if (seen_ == 0 || samples_.empty()) return out;
    out.avg_ms = sum_ms_ / static_cast<double>(seen_);
    out.max_ms = max_ms_;
    std::vector<double> sorted = samples_;
    std::sort(sorted.begin(), sorted.end());
    out.p50_ms = compute_percentile_sorted(sorted, 0.50);
    out.p95_ms = compute_percentile_sorted(sorted, 0.95);
    return out;
}

FishingFunnel::FishingFunnel(std::size_t reservoir_capacity, std::uint64_t seed)
    : stages_{{
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x11ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x22ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x33ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x44ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x55ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x66ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x77ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x88ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0x99ULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0xAAULL),
          ReservoirLatencyTracker(reservoir_capacity, seed ^ 0xBBULL),
      }} {}

namespace {
thread_local FishingFunnel* g_active_fishing_funnel = nullptr;
thread_local std::string_view g_active_fishing_algo = "unknown";
} // namespace

FishingFunnel* active_fishing_funnel() noexcept {
    return g_active_fishing_funnel;
}

std::string_view active_fishing_algo() noexcept {
    return g_active_fishing_algo;
}

ScopedFishingFunnelBinding::ScopedFishingFunnelBinding(FishingFunnel* funnel,
                                                       std::string_view algo) noexcept
    : prev_(g_active_fishing_funnel), prev_algo_(g_active_fishing_algo) {
    g_active_fishing_funnel = funnel;
    g_active_fishing_algo = algo.empty() ? std::string_view("unknown") : algo;
}

ScopedFishingFunnelBinding::~ScopedFishingFunnelBinding() noexcept {
    g_active_fishing_funnel = prev_;
    g_active_fishing_algo = prev_algo_;
}

void FishingFunnel::record_stage_ms(FunnelStage stage, double ms) {
    const std::size_t idx = static_cast<std::size_t>(stage);
    if (idx >= stages_.size()) return;
    stages_[idx].record(ms);
}

StageLatencyStats FishingFunnel::stage_stats(FunnelStage stage) const {
    const std::size_t idx = static_cast<std::size_t>(stage);
    if (idx >= stages_.size()) return {};
    return stages_[idx].stats();
}

bool FishingFunnel::should_emit_periodic(int every_n_casts) const noexcept {
    const int step = std::max(1, every_n_casts);
    return casts_ > 0 && (casts_ - last_periodic_casts_) >= step;
}

std::string_view FishingFunnel::stage_label_cn(FunnelStage stage) noexcept {
    switch (stage) {
    case FunnelStage::Capture: return "截屏";
    case FunnelStage::Recognition: return "识别";
    case FunnelStage::Aim: return "瞄准";
    case FunnelStage::WaitBite: return "等咬";
    case FunnelStage::Reel: return "收线";
    case FunnelStage::Cycle: return "单竿";
    case FunnelStage::PatrolNav: return "寻路";
    case FunnelStage::FindFish: return "找鱼";
    case FunnelStage::AlignApproach: return "对准靠岸";
    case FunnelStage::AimFirstLocate: return "1次定位";
    case FunnelStage::AimSecondVerify: return "2次定位";
    case FunnelStage::Count: break;
    }
    return "阶段";
}

std::string FishingFunnel::format_stage_latencies_cn() const {
    std::string out;
    for (std::size_t i = 0; i < stages_.size(); ++i) {
        const StageLatencyStats st = stages_[i].stats();
        if (st.count == 0) continue;
        if (!out.empty()) out += "、";
        out += std::string(stage_label_cn(static_cast<FunnelStage>(i)));
        out += " ";
        out += format_ms_pair(st.p50_ms, st.p95_ms);
    }
    return out;
}

std::string FishingFunnel::format_summary_cn(double session_elapsed_s) const {
    std::string line = "钓鱼诊断漏斗（耗时 " + format_minutes_1dp(session_elapsed_s) + " 分钟）：";
    line += "抛竿 " + std::to_string(casts_);
    line += "｜上鱼 " + std::to_string(catches_);
    line += "｜咬前逃逸 " + std::to_string(pre_bite_escape_);
    line += "｜脱钩断线 " + std::to_string(hooked_lost_);
    line += "｜空竿超时 " + std::to_string(empty_casts_);
    line += "｜校验拒收 " + std::to_string(verify_rejects_);
    if (aim_cancels_ > 0) {
        line += "｜瞄准取消 " + std::to_string(aim_cancels_);
    }
    const std::string lat = format_stage_latencies_cn();
    if (!lat.empty()) {
        line += "；阶段耗时(p50/p95)：" + lat;
    }
    return line;
}

std::string FishingFunnel::format_periodic_cn(double session_elapsed_s) const {
    std::string line = "阶段诊断摘要（已运行 " + format_minutes_1dp(session_elapsed_s) + " 分钟）：";
    line += "抛竿 " + std::to_string(casts_);
    line += " / 上鱼 " + std::to_string(catches_);
    line += " / 咬前逃逸 " + std::to_string(pre_bite_escape_);
    line += " / 脱钩 " + std::to_string(hooked_lost_);
    line += " / 空竿 " + std::to_string(empty_casts_);
    line += " / 校验拒收 " + std::to_string(verify_rejects_);
    const std::string lat = format_stage_latencies_cn();
    if (!lat.empty()) {
        line += "｜耗时(p50/p95)：" + lat;
    }
    return line;
}

std::string FishingFunnel::format_summary_metric_json(std::string_view task_name) const {
    JsonValue obj = JsonValue::object();
    obj.set("event", "fishing_funnel_summary");
    obj.set("schema_version", 2);
    obj.set("task", std::string(task_name.empty() ? std::string_view("unknown") : task_name));
    obj.set("casts", casts_);
    obj.set("catches", catches_);
    obj.set("pre_bite_escape", pre_bite_escape_);
    obj.set("hooked_lost", hooked_lost_);
    obj.set("empty_casts", empty_casts_);
    obj.set("verify_rejects", verify_rejects_);
    obj.set("aim_cancels", aim_cancels_);
    return obj.dump();
}

void FishingFunnel::emit_summary_metric(const TaskContext& ctx, std::string_view task_name) const {
    ctx.emit_metric(format_summary_metric_json(task_name));
}

} // namespace petit
