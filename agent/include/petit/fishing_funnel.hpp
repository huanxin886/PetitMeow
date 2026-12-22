#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <random>
#include <string>
#include <string_view>
#include <vector>

namespace petit {

struct TaskContext;

// #563 钓鱼诊断漏斗的阶段耗时枚举（追加阶段放在 Count 之前，保持既有枚举值不变）。
enum class FunnelStage : std::size_t {
    Capture = 0,
    Recognition = 1,
    Aim = 2,
    WaitBite = 3,
    Reel = 4,
    Cycle = 5,
    PatrolNav = 6,
    FindFish = 7,
    AlignApproach = 8,
    AimFirstLocate = 9,
    AimSecondVerify = 10,
    Count = 11,
};

struct StageLatencyStats {
    std::uint64_t count = 0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double avg_ms = 0.0;
    double max_ms = 0.0;
};

// 固定容量 Reservoir Sampling（Vitter Algorithm R）：
// 长时间挂机数万次采样仍保持 O(K) 常量内存，输出稳定的 p50 / p95 毫秒分位。
class ReservoirLatencyTracker {
public:
    static constexpr std::size_t kDefaultCapacity = 256;

    explicit ReservoirLatencyTracker(std::size_t capacity = kDefaultCapacity,
                                     std::uint64_t seed = 0x563A1F2B9D4E7C11ULL);

    void record(double value_ms);
    void reset();

    std::uint64_t count() const noexcept { return seen_; }
    std::size_t sample_size() const noexcept { return samples_.size(); }
    std::size_t capacity() const noexcept { return capacity_; }
    StageLatencyStats stats() const;

private:
    std::size_t capacity_ = kDefaultCapacity;
    std::uint64_t seen_ = 0;
    double sum_ms_ = 0.0;
    double max_ms_ = 0.0;
    std::vector<double> samples_;
    std::mt19937_64 rng_;
};

// #563 钓鱼漏斗计数器与阶段耗时诊断汇总器：
// 纯内存统计，收尾与周期摘要输出干净中文诊断行，不落盘、零前端契约侵入。
class FishingFunnel {
public:
    explicit FishingFunnel(std::size_t reservoir_capacity = ReservoirLatencyTracker::kDefaultCapacity,
                           std::uint64_t seed = 0x563A1F2B9D4E7C11ULL);

    void record_cast() noexcept { ++casts_; }
    void record_catch() noexcept { ++catches_; }
    void record_pre_bite_escape() noexcept { ++pre_bite_escape_; }
    void record_hooked_lost() noexcept { ++hooked_lost_; }
    void record_empty_cast() noexcept { ++empty_casts_; }
    void record_verify_reject() noexcept { ++verify_rejects_; }
    void record_aim_cancel() noexcept { ++aim_cancels_; }

    void record_stage_ms(FunnelStage stage, double ms);
    void record_stage_s(FunnelStage stage, double seconds) { record_stage_ms(stage, seconds * 1000.0); }

    int casts() const noexcept { return casts_; }
    int catches() const noexcept { return catches_; }
    int pre_bite_escape() const noexcept { return pre_bite_escape_; }
    int hooked_lost() const noexcept { return hooked_lost_; }
    int empty_casts() const noexcept { return empty_casts_; }
    int verify_rejects() const noexcept { return verify_rejects_; }
    int aim_cancels() const noexcept { return aim_cancels_; }

    StageLatencyStats stage_stats(FunnelStage stage) const;

    // 是否已到达周期摘要输出点（默认每 10 竿输出一次，且不重复输出同一竿数）。
    bool should_emit_periodic(int every_n_casts = 10) const noexcept;
    void mark_periodic_emitted() noexcept { last_periodic_casts_ = casts_; }

    // 输出干净中文漏斗统计行（含阶段 p50/p95 耗时）。
    std::string format_summary_cn(double session_elapsed_s) const;
    std::string format_periodic_cn(double session_elapsed_s) const;

    // 输出结构化 fishing_funnel_summary 指标 JSON 并经 TaskContext::emit_metric_json 发射。
    std::string format_summary_metric_json(std::string_view task_name) const;
    void emit_summary_metric(const TaskContext& ctx, std::string_view task_name) const;

private:
    static std::string_view stage_label_cn(FunnelStage stage) noexcept;
    std::string format_stage_latencies_cn() const;

    int casts_ = 0;
    int catches_ = 0;
    int pre_bite_escape_ = 0;
    int hooked_lost_ = 0;
    int empty_casts_ = 0;
    int verify_rejects_ = 0;
    int aim_cancels_ = 0;
    int last_periodic_casts_ = 0;

    std::array<ReservoirLatencyTracker, static_cast<std::size_t>(FunnelStage::Count)> stages_;
};

// 线程局部活动漏斗绑定：便于底层瞄准/收线等公共函数自动向当前钓鱼任务的漏斗写入阶段耗时与算法标签，无需改动公开签名。
FishingFunnel* active_fishing_funnel() noexcept;
std::string_view active_fishing_algo() noexcept;

class ScopedFishingFunnelBinding {
public:
    explicit ScopedFishingFunnelBinding(FishingFunnel* funnel,
                                        std::string_view algo = "unknown") noexcept;
    ~ScopedFishingFunnelBinding() noexcept;
    ScopedFishingFunnelBinding(const ScopedFishingFunnelBinding&) = delete;
    ScopedFishingFunnelBinding& operator=(const ScopedFishingFunnelBinding&) = delete;

private:
    FishingFunnel* prev_ = nullptr;
    std::string_view prev_algo_ = "unknown";
};

} // namespace petit
