#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/water_vision.hpp"

namespace petit {

struct TaskContext;

// 跨竿抛竿倍率校准边界常量（与上游 PR #536/#603 对齐）。
inline constexpr double kCastCalibMinGain = 0.5;
inline constexpr double kCastCalibMaxGain = 10.0;
inline constexpr double kCastCalibMobileMinGain = 1.0;
inline constexpr double kCastCalibMobileMaxGain = 8.0;
inline constexpr std::size_t kCastCalibWindowSize = 5;
inline constexpr double kCastCalibMaxStepRatio = 0.08;
inline constexpr int kCastCalibSchemaVersion = 1;

// 持久化隔离键：不同抛竿策略、画面分辨率与物理显示规格（短边/DPI）互不串扰。
struct CastCalibrationKey {
    std::string strategy;
    int width = 0;
    int height = 0;
    int short_side = 0;
    int dpi = 0;

    static CastCalibrationKey make(CastStrategy strategy,
                                   int width,
                                   int height,
                                   int short_side = 0,
                                   int dpi = 0);

    bool valid() const noexcept;
    std::string entry_key() const;
    bool operator==(const CastCalibrationKey&) const = default;
};

struct CastGainPair {
    std::optional<double> kx;
    std::optional<double> ky;

    bool has_any() const noexcept { return kx.has_value() || ky.has_value(); }
    bool operator==(const CastGainPair&) const = default;
};

// 5-sample 滚动中位数 + <= 8% 单次更新限幅滤波器：
// 每竿至多提交 1 个样本/轴，拒绝单次异常观测拉飞稳定倍率。
class RollingMedianGainFilter {
public:
    explicit RollingMedianGainFilter(const CastGainPair& seed = {});

    void reset(const CastGainPair& seed = {});
    double accept(int axis, double sample, double current_stable);
    std::size_t sample_count(int axis) const noexcept;
    const std::vector<double>& samples(int axis) const noexcept;

private:
    std::array<std::vector<double>, 2> windows_{};
};

// 单竿临时校准态：隔离本竿实时调整与跨竿稳定倍率，仅命中松手且未拒绝时才允许晋升。
struct CastTrialState {
    double live_kx = 1.0 / kReticleBaseInvGain720;
    double live_ky = 1.0 / kReticleBaseInvGain720;
    CastGainPair provisional{};
    int corrections = 0;
    bool rejected = false;
    std::string reject_reason;

    void record_motion(bool is_direct, bool is_probing, bool is_retry);
    void record_rebound(double prev_gap_720, double cur_gap_720);
    void record_axis_observation(int axis, double live_gain);
    void reject(std::string_view reason);
};

// 按 (strategy, width, height) 持久化抛竿稳定倍率 JSON（临时文件原子替换，容错只读/缺失/损坏）。
class CastCalibrationStore {
public:
    explicit CastCalibrationStore(std::filesystem::path file_path = {});

    const std::filesystem::path& path() const noexcept { return file_path_; }
    bool has_path() const noexcept { return !file_path_.empty(); }

    // 优先使用 TaskContext::resolver->overrides_root()，其次 debug_root；两者均空则退回纯内存模式。
    static std::filesystem::path resolve_cache_path(const TaskContext& ctx);

    std::optional<CastGainPair> load(const CastCalibrationKey& key) const;
    // 仅覆写 observed_gain 中存在观测值的轴，绝不把未观测轴的默认值或失败竿临时值写盘。
    bool save(const CastCalibrationKey& key, const CastGainPair& observed_gain) const;

private:
    std::filesystem::path file_path_;
};

// 跨竿自适应抛竿倍率状态机：
// - 严格分离单竿临时倍率 (live_kx/live_ky) 与跨竿稳定倍率 (stable_kx/stable_ky)；
// - 集成 #536 连续 2 次首段过冲降级保护与分轴置信度；
// - 集成 #603 5-sample 滚动中位数 + <= 8% 步进限幅 + CastCalibrationStore 持久化。
class CastAdaptiveCalibrator {
public:
    static constexpr int kOvershootFallbackThreshold = 2;

    void reset_for_test(double kx, double ky, int n);

    void begin_cast(const CastCalibrationKey& key,
                    double default_kx,
                    double default_ky,
                    const CastCalibrationStore* store = nullptr);

    // #536 连续 2 次首段过冲后返回 false 降级为分段瞄准并重置置信度，拒绝污染稳定倍率。
    bool consume_allow_flick();
    void record_flick_result(bool overshot);
    bool flick_overran() const noexcept { return flick_overshoots_ > 0; }
    int flick_overshoots() const noexcept { return flick_overshoots_; }

    // 按主/次轴分别评估直达置信度（次轴未观测不拖累已标定主轴）。
    int direct_confidence(double ex_720, double ey_720) const noexcept;
    double direct_fraction(double ex_720, double ey_720) const noexcept;

    // 仅更新本竿临时倍率与临时样本，不提前污染跨竿稳定倍率。
    void observe_live_axis(int axis, double sent_720, double observed_720);
    void record_trial_motion(bool is_direct, bool is_probing, bool is_retry);
    void record_trial_rebound(double prev_gap_720, double cur_gap_720);
    void reject_trial(std::string_view reason);

    // 仅真实命中松手且未停止、未被拒绝时将本竿样本提交至 5-sample 滚动中位数并持久化。
    bool commit_cast(bool hit_cast_success,
                     bool stopped,
                     std::string_view cancel_reason = {},
                     const CastCalibrationStore* store = nullptr);

    double stable_kx() const noexcept { return stable_kx_; }
    double stable_ky() const noexcept { return stable_ky_; }
    double live_kx() const noexcept { return active_trial_ ? active_trial_->live_kx : stable_kx_; }
    double live_ky() const noexcept { return active_trial_ ? active_trial_->live_ky : stable_ky_; }
    int total_samples() const noexcept { return total_samples_; }
    int axis_samples(int axis) const noexcept { return (axis == 0) ? samples_x_ : samples_y_; }
    bool has_active_trial() const noexcept { return active_trial_.has_value(); }
    const CastTrialState* active_trial() const noexcept {
        return active_trial_ ? &(*active_trial_) : nullptr;
    }

private:
    CastCalibrationKey active_key_{};
    std::filesystem::path loaded_store_path_{};
    bool has_loaded_key_ = false;
    bool explicit_test_override_ = false;

    double stable_kx_ = 1.0 / kReticleBaseInvGain720;
    double stable_ky_ = 1.0 / kReticleBaseInvGain720;
    int samples_x_ = 0;
    int samples_y_ = 0;
    int total_samples_ = 0;
    int flick_overshoots_ = 0;

    RollingMedianGainFilter filter_{};
    std::optional<CastTrialState> active_trial_{};
};

// #603 越界后沿既有巡逻路线小步接近再补抛 1 次的状态追踪器（零 I/O，不新增独立追鱼路径）。
class RouteRecastTracker {
public:
    static constexpr double kMaxWalkS = 1.6;
    static constexpr double kMaxWallS = 4.0;
    static constexpr double kMinWalkBeforeRetryS = 0.10;
    static constexpr double kMinCloserPx720 = 15.0;
    static constexpr double kMatchRadiusPx720 = 145.0;

    RouteRecastTracker() = default;

    void arm(const FishShadow& target,
             double start_dist_720,
             double start_walk_s,
             double started_at_s);
    void reset() noexcept;

    bool active() const noexcept { return active_; }
    bool ready() const noexcept { return ready_; }
    const FishShadow& target() const noexcept { return target_; }
    double start_dist_720() const noexcept { return start_dist_720_; }

    bool expired(double walk_s, double now_s) const noexcept;

    // 在巡逻视角下用同品质近邻距离重新匹配原鱼影；仅在确实接近 >= 15px 且步行 >= 0.10s 后返回目标。
    std::optional<FishShadow> observe(
        const std::vector<FishShadow>& fishes,
        double scale,
        double walk_s,
        const std::function<double(const FishShadow&)>& dist_720_fn);

private:
    bool active_ = false;
    bool ready_ = false;
    FishShadow target_{};
    double start_dist_720_ = 0.0;
    double start_walk_s_ = 0.0;
    double started_at_s_ = 0.0;
};

} // namespace petit
