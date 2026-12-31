#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/types.hpp"

namespace petit {

namespace six_pond {

// ============================================================================
// 1. 静态站点路由与核心常量（双排六池顺时针拓扑）
// ============================================================================

inline constexpr int kRefWidth = 1280;
inline constexpr int kRefHeight = 720;
inline constexpr int kStationCount = 4;
inline constexpr int kMaxCatchesPerPond = 2;
inline constexpr int kMaxCatchesPerSide = 4;
inline constexpr int kMaxStalledRetriesDefault = 5;
inline constexpr double kEfficiencyPeriodS = 1800.0;

// 移动端 720p 默认水平转镜比例（px720 / deg，对应 VirtualJoystick::kCameraBaseDegPerPx720 = 0.215 deg/px720）。
inline constexpr double kDefaultMobilePpd = 1.0 / 0.215;
inline constexpr double kMinValidPpd = 1.5;
inline constexpr double kMaxValidPpd = 60.0;

struct SixPondStation {
    std::string_view name;
    std::string_view heading_zh;
    std::array<std::string_view, 2> ponds{};
    int pond_count = 1;

    constexpr bool is_double() const noexcept { return pond_count == 2; }
    constexpr bool has_pond(std::string_view pond) const noexcept {
        for (int i = 0; i < pond_count; ++i) {
            if (ponds[static_cast<std::size_t>(i)] == pond) {
                return true;
            }
        }
        return false;
    }
};

// 顺时针矩形路线：a1(A3,A2 西) -> a2(A1 北) -> b1(B3,B2 东) -> b2(B1 南)。
inline constexpr std::array<SixPondStation, kStationCount> kSixPondRoute = {{
    {"a1", "西", {"A3", "A2"}, 2},
    {"a2", "北", {"A1", ""}, 1},
    {"b1", "东", {"B3", "B2"}, 2},
    {"b2", "南", {"B1", ""}, 1},
}};

inline constexpr const SixPondStation& station_at(int index) noexcept {
    const int mod = ((index % kStationCount) + kStationCount) % kStationCount;
    return kSixPondRoute[static_cast<std::size_t>(mod)];
}

// 池号侧向标识：3 号池在左(-1)，2 号池在右(+1)，1 号池居中(0)。非法池名返回 std::nullopt。
inline std::optional<int> target_side_for_pond(std::string_view pond_id) noexcept {
    if (pond_id.size() < 2) {
        return std::nullopt;
    }
    switch (pond_id[1]) {
    case '3': return -1;
    case '2': return 1;
    case '1': return 0;
    default: return std::nullopt;
    }
}

inline int pool_number_from_pond(std::string_view pond_id) noexcept {
    if (pond_id.size() < 2) {
        return 0;
    }
    const char c = pond_id[1];
    return (c >= '1' && c <= '3') ? (c - '0') : 0;
}

// ============================================================================
// 2. 配置结构与 JSON 解析（免校准开箱即用，默认启用六池 4.0 特调极速路径）
// ============================================================================

struct SixPondFishingConfig {
    int laps = 0;                             // [0, 9999]，0 = 持续巡回（route_only=true 时强制 1 圈，除非显式传入 laps>0）
    int max_catches = 0;                      // [0, 500]，0 = 不限
    bool custom_stop = false;                 // 兼容本仓通用停止策略字段
    int custom_target_catches = 0;            // [0, 500]
    double custom_max_duration_minutes = 0.0; // [0, 1440]
    bool route_only = false;                  // 仅测试顺时针寻路（不抛竿、不进食）
    bool auto_eat = true;                     // 自动补食
    bool auto_refill_food_bag = false;        // 空槽自动打开背包进入便携餐食包补食
    bool travel_food = true;                  // 换边长跨途中提前检查低体力并安全补食
    bool six_pond_turbo_v4 = true;            // 六池专属 4.0 特调极速抛竿开关（默认开启，零影响其他任务）
    CastStrategy cast_strategy = CastStrategy::V040Adaptive;
    std::string raw_cast_strategy = "v040_adaptive";
    std::string target_quality = "all";       // "all" | "gold_priority" | "gold_only"
    bool fast_aim = true;                     // 允许相邻静止帧水域复用与快速双帧确认
    bool fast_bite = true;                    // 浮漂局部优先咬钩检测
    bool use_onnx = true;
    bool use_knock_audio = true;
    bool gentle_redline = true;
    bool ocr_catch_name = true;
    bool enable_sprint = true;                // 移动触控自动维持奔跑
    double bite_timeout_s = 20.0;             // [8.0, 40.0]
    double reel_timeout_s = 60.0;             // [15.0, 120.0]
    bool auto_claim_footprints = false;
    FootprintsScheduleConfig footprints_schedule{};
    RadiantScreenshotConfig radiant_screenshot{};
    bool six_debug = false;
    int max_stalled_retries = kMaxStalledRetriesDefault; // [1, 20]
    std::int64_t now_epoch_sec_override = 0;             // 仅单测注入，0 使用系统当前时间
    std::string error;

    int effective_laps() const noexcept;
    int effective_max_catches() const noexcept;
    double effective_max_duration_s() const noexcept;

    static SixPondFishingConfig from_json(std::string_view json_text);
};

// ============================================================================
// 3. 全天候零固定色值视觉与几何算子（纯 C++20 零 OpenCV 依赖）
// ============================================================================

struct WaterFractions {
    double left = 0.0;
    double right = 0.0;
};

enum class HeadingSource : std::uint8_t {
    None = 0,
    WaterMask = 1,
    WhiteLine = 2,
    AdaptiveLumaGradient = 3,
};

// 360° 有向水岸法向 + 正交岸线细偏航（零硬编码色值，全天气/全时段通用）。
struct DirectedWaterHeading {
    // 正交细偏航 (-45°, +45°]：正值表示需顺时针右转回正（与旧 yaw 符号约定完全一致）。
    std::optional<double> fine_yaw_deg;
    // 360° 有向水体主方向 (-180°, +180°]：0°=正前方，+90°=正右侧，-90°=正左侧，±180°=身后。
    std::optional<double> water_normal_deg;
    double water_coverage = 0.0; // 水域占全图有效区比例 [0, 1]
    double confidence = 0.0;     // 航向峰值集中度 [0, 1]
    HeadingSource source = HeadingSource::None;
};

// 当前活动池水体在 1280x720 下的稳健包围盒（2%-98% 分位）与水体质心，
// 用于池内归一化坐标 (u, v) SkipZone 与朝真实水心微转（零写死屏幕像素框）。
struct SixPondPoolBox {
    bool valid = false;
    double x0 = 0.0;
    double y0 = 0.0;
    double x1 = 0.0;
    double y1 = 0.0;
    double cx = 0.0;
    double cy = 0.0;

    [[nodiscard]] std::pair<double, double> to_uv(double x_720, double y_720) const noexcept {
        if (!valid) {
            return {std::clamp(x_720 / static_cast<double>(kRefWidth), 0.0, 1.0),
                    std::clamp(y_720 / static_cast<double>(kRefHeight), 0.0, 1.0)};
        }
        const double w = std::max(40.0, x1 - x0);
        const double h = std::max(40.0, y1 - y0);
        return {std::clamp((x_720 - x0) / w, 0.0, 1.0), std::clamp((y_720 - y0) / h, 0.0, 1.0)};
    }
};

// 320x180 水体掩膜欧氏近似距离场（EDT/SDF，单帧 CPU <0.4ms，取代 720p 像素边界硬编码）。
struct SixPondWaterSdf {
    static constexpr int kW = 320;
    static constexpr int kH = 180;
    // 水面内 > 0（到最近非水边界的 320x180 像素距离），非水或越界 = 0。
    std::vector<float> dist_small;

    [[nodiscard]] bool valid() const noexcept {
        return dist_small.size() == static_cast<std::size_t>(kW * kH);
    }

    // 查询 1280x720 坐标 (x_720, y_720) 到最近池壁/隔堤/非水边界的距离（单位：720p 像素，水面外返回 0）。
    [[nodiscard]] double dist_720(double x_720, double y_720) const noexcept;

    // 检索双池正视状态下左右两大水域之间的干隔堤谷底横坐标 x_720（未找到清晰低谷返回 nullopt）。
    [[nodiscard]] std::optional<double> find_double_divider_x_720() const noexcept;

    // 测量巡航期左侧池岸边缘 x_720（y_720 ∈ [180, 320] 中位数，用于横向水沿连续比例伺服）。
    [[nodiscard]] std::optional<double> measure_left_bank_edge_x_720() const noexcept;

    // 提取指定池（pond_side ∈ {-1, 0, +1}）实时水体稳健包围盒与几何水心（720p 坐标）。
    [[nodiscard]] SixPondPoolBox compute_pool_water_box_720(
        int pond_side,
        double yaw_bias_deg,
        std::optional<double> divider_x_720 = std::nullopt) const noexcept;

    // 依据实时水掩膜定位最近干燥撤竿目标点（优先朝角色脚下干步道，避开底部与右侧摇杆限幅）。
    [[nodiscard]] std::optional<Point> find_nearest_dry_cancel_target_720(
        Point origin_720,
        Point feet_720,
        int min_dry_margin_720 = 16) const noexcept;
};

struct PolarSignature {
    static constexpr int kRings = 31; // r = 160..460 step 10
    static constexpr int kAngles = 360;
    // 布局：[ring][angle][3]，按环自归一化 (v - mean) / max(std, 4.0) 裁剪至 [-2.2, 2.2]。
    std::vector<float> data;
    double norm = 0.0;

    bool valid() const noexcept {
        return data.size() == static_cast<std::size_t>(kRings * kAngles * 3) && norm > 1e-6;
    }
};

struct PolarShiftResult {
    int delta_deg = 0; // [-180, 179]
    double quality = 0.0;
};

// 画面 16:9 比例校验（允许 1px 舍入如 1366x768）。
[[nodiscard]] bool is_supported_aspect(int width, int height) noexcept;

// 将任意 16:9 画面统一归一至 1280x720（若已是 1280x720 则零缩放直通）。
[[nodiscard]] Image normalize_frame_to_720(const ImageView& frame_bgr);

// 池区直线俯视边界归属判断（严禁跨池分界或越过后岸）。
[[nodiscard]] bool fish_belongs_to_pond(std::string_view pond_id, double cx_720, double cy_720) noexcept;

// 结合站内右侧池顺时针预偏角（yaw_bias_deg > 5°）的精确斜视多边形边界归属判断。
[[nodiscard]] bool fish_belongs_to_pond_with_bias(std::string_view pond_id,
                                                  double cx_720,
                                                  double cy_720,
                                                  double yaw_bias_deg) noexcept;

// 支持 1280x720 或 320x180 水域掩膜计算当前站位左右池水体覆盖率。
[[nodiscard]] WaterFractions compute_station_water_fractions(const ImageView& water_mask,
                                                             const SixPondStation& station) noexcept;
[[nodiscard]] bool is_valid_station_water(const SixPondStation& station, WaterFractions f) noexcept;

// 实时计算 320x180 水域掩膜欧氏近似距离场（EDT/SDF）。
[[nodiscard]] SixPondWaterSdf compute_water_sdf_small(const ImageView& water_mask) noexcept;

// 基于实时水掩膜拓扑构建防隔堤干岸撤竿掩膜（320x180）：桥接双池间窄干隔堤并屏蔽上半区狭缝，
// 仅保留脚下与外侧宽阔安全干步道供 cancel_cast 一步直拉，杜绝跨隔堤落水空收竿（act_fish=1）。
[[nodiscard]] Image build_six_pond_cancel_mask_small(const ImageView& water_mask_small,
                                                     int pond_side,
                                                     double yaw_bias_deg);

// 全天候零固定色值航向与有向水岸法向估计：
// 优先级 1：inland_seg_v7 water_mask 边线；优先级 2：white_line_mask 边线；优先级 3：自适应分位数灰度梯度。
[[nodiscard]] DirectedWaterHeading estimate_directed_water_heading(
    const ImageView& water_mask,
    const ImageView& white_line_mask = {},
    const ImageView& fallback_bgr_720 = {});

// 便捷航向封装：返回 (-45°, +45°] 正交偏航角（底层完全由 estimate_directed_water_heading 驱动）。
[[nodiscard]] std::optional<double> estimate_six_pond_yaw(const ImageView& frame_bgr,
                                                          const ImageView& water_mask = {},
                                                          const ImageView& white_line_mask = {});

// 基于水体分割掩膜识别当前视野正前方的钓位拓扑类型（0 = 双池，1 = 单池，无有效池水返回 nullopt）。
[[nodiscard]] std::optional<int> classify_visible_water_station(const ImageView& water_mask) noexcept;

// 纯水体掩膜拓扑岸位判定（零像素色值读取，全天气/昼夜/雪地/全皮肤一致）：
// 双池返回隔堤干谷 x_720 ∈ [516, 712]；单池返回下岸沿 y_720 ∈ [370, 485]。
[[nodiscard]] std::optional<int> detect_water_topology_pose(const SixPondStation& station,
                                                            const ImageView& water_mask,
                                                            std::optional<double> yaw_deg,
                                                            bool allow_station_relaxed = false) noexcept;

// 纯水体与航向的池水有效性校验（零白线角点回退、零色值依赖）。
[[nodiscard]] bool is_pond_water_ok(const SixPondStation& station,
                                    std::string_view pond_id,
                                    WaterFractions coverage,
                                    std::optional<double> yaw_deg = std::nullopt,
                                    bool reel = false) noexcept;

// 自归一化极坐标透视采样与圆周互相关角度估计 + 周期解卷（对线性光照缩放严格不变）。
[[nodiscard]] PolarSignature compute_polar_signature(const ImageView& frame_bgr);
[[nodiscard]] PolarShiftResult estimate_polar_rotation_shift(const PolarSignature& prev,
                                                             const PolarSignature& now);
[[nodiscard]] double unwrap_grid_angle(double before_deg,
                                       double after_deg,
                                       double measured_deg,
                                       double period_deg = 90.0) noexcept;

// 无 HUD 右上区域零均值归一化互相关（ZNCC ∈ [-1, 1]），免疫暗夜低对比与雪花噪点。
[[nodiscard]] double compute_roi_zncc(const ImageView& prev_720, const ImageView& cur_720) noexcept;

// 水域自适应分位数对比度拉伸（按水掩膜内 P5/P95 动态构建单调 LUT，零硬编码夕阳/夜晚色温阈值）；
// 水体对比度正常时返回空 Image 避免多余复制。
[[nodiscard]] Image normalize_six_pond_frame_adaptive(const ImageView& raw_frame,
                                                      const ImageView& water_mask_small);

// 零绝对色值的疾跑光环相对对比度判定（仅限六池内部使用，零跨任务影响）。
[[nodiscard]] bool detect_six_pond_sprinting_relative(const ImageView& frame_bgr,
                                                      const CoordMapper& mapper) noexcept;

// ============================================================================
// 4. 六池巡回状态机与半小时效率计量器（高内聚可单测）
// ============================================================================

struct SixPondEfficiencySnapshot {
    bool is_final = false;
    double elapsed_s = 0.0;
    int total_casts = 0;
    int total_catches = 0;
    double catches_per_hour = 0.0;
    int recent_30m_catches = 0;
    std::array<int, 3> pool_casts{};
    std::array<int, 3> pool_hits{};
    int recasts = 0;
    int recoveries = 0;
    double recovery_s = 0.0;
    int meal_events = 0;
    int meal_resumes = 0;
};

class SixPondEfficiencyMeter {
public:
    explicit SixPondEfficiencyMeter(double start_s = 0.0) noexcept;

    void reset(double start_s) noexcept;
    void record_cast_result(std::string_view pond_id, int casts, int hits, double now_s);
    void record_meal(int eats_added, bool resumed_directly) noexcept;
    void begin_recovery(double now_s) noexcept;
    void end_recovery(double now_s) noexcept;

    [[nodiscard]] bool should_report(double now_s, bool is_final = false) const noexcept;
    [[nodiscard]] SixPondEfficiencySnapshot take_report(double now_s,
                                                        int total_casts,
                                                        int total_catches,
                                                        bool is_final = false);
    [[nodiscard]] static std::string format_report_cn(const SixPondEfficiencySnapshot& snap);

private:
    double started_s_ = 0.0;
    double next_due_s_ = kEfficiencyPeriodS;
    std::deque<std::pair<double, int>> recent_;
    std::array<int, 3> pool_casts_{};
    std::array<int, 3> pool_hits_{};
    int recasts_ = 0;
    int meals_ = 0;
    int meal_resumes_ = 0;
    int recoveries_ = 0;
    std::optional<double> recovering_since_s_;
    double recovery_total_s_ = 0.0;
};

// 巡回状态机：集中管理当前站点、圈数、每池/每侧上限与失位重试预算。
class SixPondRouteStateMachine {
public:
    explicit SixPondRouteStateMachine(int start_index = 0,
                                      int target_laps = 0,
                                      int max_catches = 0,
                                      int max_stalled_retries = kMaxStalledRetriesDefault) noexcept;

    void reset(int start_index = 0) noexcept;
    void set_start_index(int start_index) noexcept;
    void set_catch_caps(int per_pond, int per_side) noexcept;
    [[nodiscard]] int max_catches_per_pond() const noexcept { return max_catches_per_pond_; }
    [[nodiscard]] int max_catches_per_side() const noexcept { return max_catches_per_side_; }
    [[nodiscard]] int start_index() const noexcept { return start_index_; }
    [[nodiscard]] int leg() const noexcept { return leg_; }
    [[nodiscard]] int completed_laps() const noexcept { return leg_ / kStationCount; }
    [[nodiscard]] const SixPondStation& current_station() const noexcept {
        return station_at(start_index_ + leg_);
    }
    [[nodiscard]] const SixPondStation& next_station() const noexcept {
        return station_at(start_index_ + leg_ + 1);
    }

    void begin_visit(std::string_view pond_id, int current_total_catches);
    [[nodiscard]] std::optional<std::string_view> limit_reason(int current_total_catches,
                                                               int pending = 0) const noexcept;
    [[nodiscard]] int remaining_room(int current_total_catches,
                                     std::string_view query_pond = {}) const noexcept;

    bool advance_leg() noexcept;
    [[nodiscard]] bool reached_lap_limit() const noexcept;
    [[nodiscard]] bool reached_catch_limit(int total_catches) const noexcept;

    [[nodiscard]] bool record_recovery_failure(int total_catches) noexcept;
    [[nodiscard]] int stalled_failures() const noexcept { return stalled_failures_; }
    [[nodiscard]] double recovery_backoff_s() const noexcept;

    [[nodiscard]] std::string_view active_pond() const noexcept { return visit_pond_; }
    [[nodiscard]] int active_visit_leg() const noexcept { return visit_leg_; }

private:
    int start_index_ = 0;
    int leg_ = 0;
    int target_laps_ = 0;
    int max_catches_ = 0;
    int max_stalled_retries_ = kMaxStalledRetriesDefault;
    int max_catches_per_pond_ = kMaxCatchesPerPond;
    int max_catches_per_side_ = kMaxCatchesPerSide;

    char side_char_ = '\0';
    int side_leg_anchor_ = -1;
    int side_start_catches_ = 0;
    std::string visit_pond_;
    int visit_leg_ = -1;
    int visit_start_catches_ = 0;

    std::pair<int, int> last_progress_{-1, -1};
    int stalled_failures_ = 0;
};

// ============================================================================
// 5. 顶层任务结果与入口（PetitSixPondFishing）
// ============================================================================

struct SixPondFishingResult {
    bool ok = true;
    bool stopped_by_user = false;
    bool completed_target = false;
    bool network_fatal = false;
    int laps_completed = 0;
    int legs_completed = 0;
    int casts_attempted = 0;
    int total_catches = 0;
    int new_catches = 0;
    int radiant_catches = 0;
    int bite_timeouts = 0;
    int reel_timeouts = 0;
    int escaped = 0;
    int red_events = 0;
    int eat_attempts = 0;
    int travel_eat_attempts = 0;
    int recoveries = 0;
    int footprints_claimed = 0;
    std::map<std::string, int> harvest_counts;
    std::string error_code;
    std::string message;
    std::string summary;
};

SixPondFishingResult run_six_pond_fishing(TaskContext& ctx, const SixPondFishingConfig& cfg);

std::string format_six_pond_fishing_summary_cn(const SixPondFishingResult& r);

// UTC+8 每日 06:00 跨日键（用于巡回中检测每日刷新弹窗窗口）。
[[nodiscard]] std::int64_t server_day_key_utc8_06(std::int64_t epoch_sec) noexcept;

} // namespace six_pond

// 向 petit 根命名空间导出顶层任务入口与配置，便于 maa_agent_actions.cpp 统一调用。
using six_pond::SixPondFishingConfig;
using six_pond::SixPondFishingResult;
using six_pond::format_six_pond_fishing_summary_cn;
using six_pond::run_six_pond_fishing;

} // namespace petit
