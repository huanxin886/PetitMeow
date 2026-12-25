#pragma once

#include <array>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/common/runtime/error.hpp"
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

// #1532 回锚收敛容差与过冲增益校正参数：
// 准星像素量化存在数像素抖动，将回距容差从 3px 放宽到 5px 避免 4px 残余误判失败；
// 过冲越过目标且未缩小误差时按 1.35x 阻尼校正增益，防止反复跨目标震荡。
inline constexpr double kCastCalibRangeReturnTolerancePx720 = 5.0;
inline constexpr double kCastCalibReturnGainAdjustRatio = 1.35;
inline constexpr double kCastCalibReturnMinTravelPx720 = 10.0;
inline constexpr double kCastCalibReturnMinObservedPx720 = 5.0;

[[nodiscard]] inline bool is_within_range_return_tolerance_720(
    double dist_720,
    double tolerance_px_720 = kCastCalibRangeReturnTolerancePx720) noexcept {
    return std::isfinite(dist_720) && dist_720 >= 0.0 &&
           std::isfinite(tolerance_px_720) && tolerance_px_720 >= 0.0 &&
           dist_720 <= tolerance_px_720;
}

struct ReturnGainUpdateResult {
    double next_gain = 0.0;
    std::optional<double> measured_gain;
    bool updated = false;
};

// #1532 标定回锚/过冲单步增益更新（移动端正向增益 k = observed_720 / sent_720）：
// - 误差缩小或跨目标过冲（prev_err * new_err < 0）均允许校正明显失配（超出 [1/1.35, 1.35]）的增益；
// - 过冲且误差未缩小时可能被远边界裁剪低估了实测位移，按 1.35 倍步进上调（受限于 max_gain），防止持续跨锚震荡。
[[nodiscard]] ReturnGainUpdateResult update_range_return_gain_720(
    double current_gain,
    double sent_720,
    double observed_720,
    double prev_err_720,
    double new_err_720,
    double min_gain = kCastCalibMobileMinGain,
    double max_gain = kCastCalibMobileMaxGain) noexcept;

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

// ---- #1578 统一抛竿校准目录安全校验与分辨率字符串判断 ----

// 严格校验正整数分辨率分量（仅 ASCII 数字且禁止前导 0、符号、空白与全角数字）。
[[nodiscard]] bool is_calibration_dimension(std::string_view value) noexcept;

// 严格校验 "<W>x<H>" 分辨率标记（仅单一小写 'x' 分隔两个合法正整数分量）。
[[nodiscard]] bool is_calibration_resolution(std::string_view value) noexcept;

// 解析严格 "<W>x<H>" 分辨率标记，非法或溢出返回 nullopt。
[[nodiscard]] std::optional<std::pair<int, int>> parse_calibration_resolution(std::string_view value) noexcept;

// 严格校验单级校准子目录名（禁止空串、"."、".."、路径分隔符与非法路径字符）。
[[nodiscard]] bool is_safe_calibration_subdir_name(std::string_view subdir) noexcept;

// 校验校准目录/文件路径规范（参照 radiant_screenshot.cpp：防 UNC、路径穿越 ".."、非法字符与受限系统目录）。
[[nodiscard]] bool is_safe_calibration_path_spec(std::string_view raw_path);

// 检测已存在路径是否为符号链接或 Windows 重解析点（含目录联接点 Junction）。
[[nodiscard]] bool is_reparse_or_symlink_path(const std::filesystem::path& path) noexcept;

// 校验待读写校准文件路径是否安全（路径规范合法；若目标文件或上级校准目录已存在则严禁为符号链接/重解析点或错误类型）。
[[nodiscard]] bool validate_safe_calibration_file_path(const std::filesystem::path& file_path,
                                                       const std::filesystem::path& allowed_root = {});

// 统一解析并校验 <root>/<config_parent>/<subdir> 校准目录：
// - 目录不存在返回 success(nullopt)；
// - 任一组件穿越、为符号链接/重解析点或非目录返回 failure(TaskInvalidConfig)。
[[nodiscard]] Result<std::optional<std::filesystem::path>> resolve_safe_calibration_dir(
    const std::filesystem::path& root,
    std::string_view subdir,
    std::string_view config_parent = "config");

// 在统一目录安全与分辨率校验护栏下清理指定模式的校准 JSON 文件（支持 "cast_aim_v2" 与 "flick_calibration"）。
[[nodiscard]] Result<std::size_t> clear_calibration_files(const std::filesystem::path& root,
                                                          std::string_view subdir,
                                                          std::string_view mode);

// 分辨率或物理显示规格变化时生成的抛竿校准切换提示。
struct CastCalibrationChangeNotice {
    bool resolution_changed = false;
    bool display_spec_changed = false;
    bool loaded_from_store = false;
    int prev_width = 0;
    int prev_height = 0;
    int cur_width = 0;
    int cur_height = 0;
    std::string message_cn;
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
    [[nodiscard]] bool validate_path() const;

    // 优先使用 TaskContext::resolver->overrides_root()，其次 debug_root；两者均空或未通过安全校验则退回纯内存模式。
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
    const std::optional<CastCalibrationChangeNotice>& last_change_notice() const noexcept {
        return last_change_notice_;
    }
    std::optional<CastCalibrationChangeNotice> consume_change_notice();

private:
    CastCalibrationKey active_key_{};
    std::filesystem::path loaded_store_path_{};
    bool has_loaded_key_ = false;
    bool explicit_test_override_ = false;
    std::optional<CastCalibrationChangeNotice> last_change_notice_{};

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
