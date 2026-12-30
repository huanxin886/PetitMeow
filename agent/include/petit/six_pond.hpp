#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/types.hpp"

namespace petit {

namespace six_pond {

// ============================================================================
// 1. 静态站点路由与核心常量（严格对齐上游 #1608 双排六池布局）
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
inline constexpr double kMinValidScale = 0.30;
inline constexpr double kMaxValidScale = 3.00;
inline constexpr int kCalibrationCheckPx = 18;
inline constexpr int kCalibrationSoftCheckPx = 21;
inline constexpr int kCalibrationMaxProbes = 16;
inline constexpr int kCalibrationMaxStepDx = 1700;
inline constexpr int kCalibrationMaxStepDy = 1800;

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
// 2. 校准模式、配置结构与 JSON 解析
// ============================================================================

enum class SixPondCalibrateMode {
    AutoAll, // 一键三池：a1 出发，转向 -> 3 号池 -> 2 号池 -> 自动右转走到 a2 校准 1 号池
    Both,    // 原地转向 + 当前钓位可见池
    Camera,  // 仅原地转向
    Aim,     // 仅原地抛竿（当前钓位可见池）
    Pool1,   // 仅 1 号池（a2 / b2）
    Pool2,   // 仅 2 号池（a1 / b1 右侧）
    Pool3,   // 仅 3 号池（a1 / b1 左侧）
};

const char* calibrate_mode_to_string(SixPondCalibrateMode mode) noexcept;
std::optional<SixPondCalibrateMode> parse_calibrate_mode(std::string_view raw) noexcept;

// 计算给定校准模式与起始站位下允许校准的池号列表；若站位与模式冲突返回空并写入错误原因。
std::vector<int> usable_calibration_pools(SixPondCalibrateMode mode,
                                          const SixPondStation& station,
                                          std::string* err_out = nullptr);

struct SixPondFishingConfig {
    int laps = 0;                          // [0, 9999]，0 = 持续巡回（route_only=true 时强制 1 圈）
    int max_catches = 0;                   // [0, 500]，0 = 不限
    bool custom_stop = false;              // 兼容本仓通用停止策略字段
    int custom_target_catches = 0;         // [0, 500]
    double custom_max_duration_minutes = 0.0; // [0, 1440]
    bool route_only = false;               // 仅测试顺时针寻路 1 圈（不抛竿、不进食）
    bool auto_eat = true;                  // 自动补食
    bool auto_refill_food_bag = false;     // 空槽自动打开背包进入便携餐食包补食
    bool travel_food = true;               // 换边长跨途中提前检查低体力并安全补食
    bool six_pond_turbo_v4 = false;        // 六池专属 4.0 特调极速抛竿开关（开启后替代原 cast_strategy，零影响其他任务）
    CastStrategy cast_strategy = CastStrategy::V040Adaptive; // 移动端默认复用 v040_adaptive，兼容上游策略名
    std::string raw_cast_strategy = "v040_adaptive";
    std::string target_quality = "all";    // "all" | "gold_priority" | "gold_only"
    bool fast_aim = true;                  // 允许相邻静止帧水域复用与快速双帧确认
    bool fast_bite = true;                 // 浮漂局部优先咬钩检测
    bool use_onnx = true;
    bool use_knock_audio = true;
    bool gentle_redline = true;
    bool ocr_catch_name = true;
    bool enable_sprint = true;             // 移动触控自动维持奔跑（contact=2 / 无障碍降级）
    double bite_timeout_s = 20.0;          // [8.0, 40.0]
    double reel_timeout_s = 60.0;          // [15.0, 120.0]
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

struct SixPondCalibrateConfig {
    SixPondCalibrateMode mode = SixPondCalibrateMode::AutoAll;
    bool six_debug = false;
    bool use_onnx = true;
    std::string error;

    static SixPondCalibrateConfig from_json(std::string_view json_text);
};

// ============================================================================
// 3. 标定种子模型（flick_v16_pool{1,2,3}_1280x720.json）与安全持久化
// ============================================================================

struct SixPondFlickAxis {
    double weight = 0.0;
    double weight_sq = 0.0;
    double az = 0.0;
    double azz = 0.0;
    double b = 0.0;
    double bz = 0.0;
    double residual_scale = 0.0;
    int accepted_casts = 0;
    double x_second = 0.0;

    // 校验数值合法性与联合半正定约束（对齐上游 Axis.decode）。
    [[nodiscard]] bool validate(bool vertical) const noexcept;
    [[nodiscard]] double effective_samples() const noexcept;
    [[nodiscard]] double coupling() const noexcept;
    // 返回 {predicted_px_per_unit, uncertainty}；gain = 1 / predicted_px_per_unit。
    [[nodiscard]] std::pair<double, double> predict(double z) const noexcept;
    [[nodiscard]] double gain(double z) const noexcept;
    // 按设备倍率 scale 联立缩放响应与视角二阶矩（保持有效样本数与 X-Y 耦合不变量）。
    [[nodiscard]] SixPondFlickAxis scaled_by(double scale) const noexcept;
};

struct SixPondFlickSeed {
    int version = 5;
    std::string observer = "fish_relative_v1";
    std::string model = "response_affine_xy_v1";
    std::string mode = "pond";
    int content_width = kRefWidth;
    int content_height = kRefHeight;
    SixPondFlickAxis x{};
    SixPondFlickAxis y{};

    [[nodiscard]] bool validate() const noexcept;
    [[nodiscard]] SixPondFlickSeed scaled_by(double scale_x, double scale_y) const noexcept;
    [[nodiscard]] static Result<SixPondFlickSeed> from_json(std::string_view json_text);
};

inline double plan_z(double start_y, double aim_y, double frame_h = static_cast<double>(kRefHeight)) noexcept {
    if (!(frame_h > 0.0) || !std::isfinite(start_y) || !std::isfinite(aim_y)) {
        return 0.0;
    }
    const double y_norm = std::clamp((start_y + aim_y) / (2.0 * frame_h), 0.0, 1.0);
    return 0.5 - y_norm;
}

struct SixPondPoolScale {
    double x = 1.0;
    double y = 1.0;
    std::string id; // 12 位小写 hex token

    [[nodiscard]] bool valid() const noexcept;
    bool operator==(const SixPondPoolScale&) const = default;
};

struct SixPondDeviceProfile {
    int version = 2;
    int width = kRefWidth;
    int height = kRefHeight;
    std::optional<double> ppd;
    std::optional<SixPondPoolScale> legacy;
    std::map<int, SixPondPoolScale> pools; // key ∈ {1, 2, 3}

    [[nodiscard]] bool valid_for(int expected_w, int expected_h) const noexcept;
    [[nodiscard]] std::pair<double, double> scales_for_pool(int pool_number) const noexcept;
    [[nodiscard]] std::optional<SixPondPoolScale> entry_for_pool(int pool_number) const;
    [[nodiscard]] std::string to_json() const;
    [[nodiscard]] static Result<SixPondDeviceProfile> from_json(std::string_view json_text,
                                                                int expected_w,
                                                                int expected_h);
};

// 严格路径安全校验：阻止路径穿越（.. / 盘符跳转 / 空字符）与任意层级符号链接逃逸。
[[nodiscard]] bool is_safe_profile_write_path(const std::filesystem::path& allowed_root,
                                              const std::filesystem::path& candidate_path,
                                              std::string* reason_out = nullptr);

// 标定资产与设备剖面读写管理器：通过 ResourceResolver 支持 overrides 覆盖，写盘执行路径安全检验 + 原子替换 + 回读复核。
class SixPondCalibrationStore {
public:
    SixPondCalibrationStore() = default;
    explicit SixPondCalibrationStore(const ResourceResolver* resolver,
                                     std::filesystem::path writable_root_override = {});

    static std::string seed_relative_path(int pool_number);
    static std::string profile_filename(int width, int height);

    // 经 ResourceResolver 解析并加载 1/2/3 号池内置标定表（支持 overrides/data/six_pond/... 覆盖）。
    [[nodiscard]] Result<SixPondFlickSeed> load_seed(int pool_number) const;

    // 返回设备剖面持久化目标路径（校验通过才返回非空路径）。
    [[nodiscard]] std::optional<std::filesystem::path> resolve_profile_path(
        int width, int height, std::string* err_out = nullptr) const;

    [[nodiscard]] std::optional<SixPondDeviceProfile> load_profile(int width, int height) const;
    [[nodiscard]] Result<bool> save_profile(const SixPondDeviceProfile& profile) const;

private:
    const ResourceResolver* resolver_ = nullptr;
    std::filesystem::path writable_root_;
};

// ============================================================================
// 4. 双排六池视觉与几何算子（纯 C++20 零 OpenCV 依赖）
// ============================================================================

struct WaterFractions {
    double left = 0.0;
    double right = 0.0;
};

struct PavementCorner {
    int x = 0;      // 1280x720 坐标
    int y = 0;      // 1280x720 坐标
    double yaw = 0.0; // 度
};

struct PolarSignature {
    static constexpr int kRings = 31;  // r = 160..460 step 10
    static constexpr int kAngles = 360;
    // 布局：[ring][angle][3]，按环零均值归一化并裁剪至 [-1.6, 1.6]，无效区为 0。
    std::vector<float> data;
    double norm = 0.0;

    bool valid() const noexcept { return data.size() == static_cast<std::size_t>(kRings * kAngles * 3) && norm > 1e-6; }
};

struct PolarShiftResult {
    int delta_deg = 0;   // [-180, 179]
    double quality = 0.0;
};

struct DividerDetectInfo {
    std::vector<int> candidates;
    std::map<int, double> bright_rows;
    std::map<int, std::pair<double, double>> water_sides;
    std::optional<int> selected;
    std::string method;
};

struct SceneShiftInfo {
    std::string method;
    double score = 0.0;
    double reverse_error = 0.0;
};

struct ProbeCommand {
    int dx = 0;
    int dy = 0;
    double gx = 0.0;
    double gy = 0.0;
    double slope = 0.0;
};

struct ProbeMeasurement {
    double rx = 1.0;
    double ry = 1.0;
    double error_px = 0.0;
};

// 画面 16:9 比例校验（允许 1px 舍入如 1366x768）。
[[nodiscard]] bool is_supported_aspect(int width, int height) noexcept;

// 将任意 16:9 画面统一归一至 1280x720（若已是 1280x720 则零缩放拷贝/直通）。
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

// 瀑布水花地标（双池返回纵向水花 x ∈ [538, 661]；单池返回横向水花 y ∈ [425, 483]）。
[[nodiscard]] std::optional<int> detect_waterfall_landmark(const ImageView& frame_bgr,
                                                           const SixPondStation& station);

// 白色直角路面角点检测（主侧与水平镜像左侧）。
[[nodiscard]] std::optional<PavementCorner> detect_white_pavement_corner(const ImageView& frame_bgr);
[[nodiscard]] std::optional<PavementCorner> detect_left_pavement_corner(const ImageView& frame_bgr);
[[nodiscard]] bool is_corner_centered(const SixPondStation& station,
                                      const std::optional<PavementCorner>& corner) noexcept;

// 独立双岸边 Canny 边缘支持校验（min(a, b) >= 0.80）。
[[nodiscard]] bool check_bank_edges(const ImageView& frame_bgr,
                                    const SixPondStation& station,
                                    int mark_720);

// 正交路面网格精密航向角估计（返回 (-45, 45] 度）。
[[nodiscard]] std::optional<double> estimate_pair_grid_yaw(const ImageView& frame_bgr);

// 综合瀑布地标与白色路面角点互证岸位。
[[nodiscard]] std::optional<int> detect_bank_pose(const SixPondStation& station,
                                                  const ImageView& frame_bgr,
                                                  std::optional<double> yaw_deg,
                                                  std::optional<PavementCorner>* io_corner = nullptr);

// 钓鱼/收线期池水有效校验（双池在单侧掩膜退化时需白线角点 + 岸边边缘双重互证）。
[[nodiscard]] bool is_pond_water_ok(const ImageView& frame_bgr,
                                    const SixPondStation& station,
                                    std::string_view pond_id,
                                    WaterFractions coverage,
                                    bool reel = false);

// 极坐标透视采样与圆周互相关角度估计 + 周期解卷。
[[nodiscard]] PolarSignature compute_polar_signature(const ImageView& frame_bgr);
[[nodiscard]] PolarShiftResult estimate_polar_rotation_shift(const PolarSignature& prev,
                                                             const PolarSignature& now);
[[nodiscard]] double unwrap_grid_angle(double before_deg,
                                       double after_deg,
                                       double measured_deg,
                                       double period_deg = 90.0) noexcept;

// 校准期专用：双池分界瀑布定位、反光排斥、池区掩膜裁剪、目标点规划与场景位移互逆匹配。
[[nodiscard]] std::vector<int> detect_divider_candidates(const ImageView& frame_bgr,
                                                         std::map<int, double>* out_strength = nullptr);
[[nodiscard]] std::optional<int> detect_divider_x(const ImageView& frame_bgr,
                                                  const ImageView& water_mask = {},
                                                  std::optional<int> previous = std::nullopt,
                                                  DividerDetectInfo* out_info = nullptr);
[[nodiscard]] Image build_pool_zone_mask(const ImageView& frame_bgr,
                                         int pool_number,
                                         const ImageView& water_mask = {},
                                         std::optional<int> previous = std::nullopt,
                                         DividerDetectInfo* out_info = nullptr);
[[nodiscard]] std::optional<Point> choose_calibration_target(const ImageView& water_mask_720,
                                                             Point reticle_720,
                                                             int step,
                                                             bool weak = false,
                                                             int pool_number = 0);
[[nodiscard]] std::optional<Point> choose_recovery_target(const ImageView& water_mask_720,
                                                          bool is_double,
                                                          const std::optional<BobberHit>& red_720,
                                                          int attempt,
                                                          int pool_number = 0);
[[nodiscard]] std::optional<std::pair<double, double>> estimate_scene_shift(
    const ImageView& before_bgr,
    const ImageView& after_bgr,
    Point before_reticle_720,
    std::optional<Point> after_reticle_720 = std::nullopt,
    SceneShiftInfo* out_info = nullptr);
[[nodiscard]] std::optional<BobberHit> detect_partial_red_reticle(
    const ImageView& frame_bgr,
    double vertical_scale = 1.0,
    const ReticleClassifierAI* reticle_ai = nullptr);

// 校准拟合纯函数（对齐上游 response / measurement / robust_scale / exceeds_step_limit）。
[[nodiscard]] bool exceeds_calibration_step_limit(int dx, int dy) noexcept;
[[nodiscard]] ProbeCommand compute_probe_response(const SixPondFlickSeed& seed,
                                                  Point reticle_720,
                                                  Point target_720,
                                                  double vertical_scale,
                                                  std::pair<double, double> scales) noexcept;
[[nodiscard]] std::optional<ProbeMeasurement> evaluate_probe_measurement(
    Point before_reticle_720,
    Point after_reticle_720,
    Point target_720,
    std::pair<double, double> scene_shift_xy,
    const ProbeCommand& sent,
    double vertical_scale) noexcept;
[[nodiscard]] std::optional<double> robust_calibration_scale(const std::vector<double>& values,
                                                             int minimum);
[[nodiscard]] std::string format_calibration_failure_cn(int samples,
                                                        const std::vector<double>& checks,
                                                        int missing_bg,
                                                        int rejected,
                                                        int rebased);

// ============================================================================
// 5. 六池巡回状态机与半小时效率计量器（高内聚可单测）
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

// 巡回状态机：集中管理当前站点、圈数、每池(2条)/每侧(4条)上限与失位重试预算。
class SixPondRouteStateMachine {
public:
    explicit SixPondRouteStateMachine(int start_index = 0,
                                      int target_laps = 0,
                                      int max_catches = 0,
                                      int max_stalled_retries = kMaxStalledRetriesDefault) noexcept;

    void reset(int start_index = 0) noexcept;
    void set_start_index(int start_index) noexcept;
    // 调整每池/每侧钓获上限（默认保持 kMaxCatchesPerPond=2 / kMaxCatchesPerSide=4；六池 Turbo 可放宽以清光可见鱼）。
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

    // 开始访问当前站的指定池：自动维护本侧（双池站 + 紧随单池站）与本池基准计数。
    void begin_visit(std::string_view pond_id, int current_total_catches);
    [[nodiscard]] std::optional<std::string_view> limit_reason(int current_total_catches,
                                                               int pending = 0) const noexcept;
    [[nodiscard]] int remaining_room(int current_total_catches,
                                     std::string_view query_pond = {}) const noexcept;

    // 推进到下一站（返回推进后是否已达成圈数目标）。
    bool advance_leg() noexcept;
    [[nodiscard]] bool reached_lap_limit() const noexcept;
    [[nodiscard]] bool reached_catch_limit(int total_catches) const noexcept;

    // 失位恢复计数：进度 (leg, total_catches) 有推进则归零；无进展递增并在超过上限时返回 false。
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

    // 侧/池计数基线
    char side_char_ = '\0';
    int side_leg_anchor_ = -1;
    int side_start_catches_ = 0;
    std::string visit_pond_;
    int visit_leg_ = -1;
    int visit_start_catches_ = 0;

    // 失位恢复进度追踪
    std::pair<int, int> last_progress_{-1, -1};
    int stalled_failures_ = 0;
};

// ============================================================================
// 6. 顶层任务结果与入口（PetitSixPondFishing / PetitSixPondCalibrate）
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

struct SixPondCalibrateResult {
    bool ok = false;
    bool stopped_by_user = false;
    bool camera_calibrated = false;
    std::optional<double> calibrated_ppd;
    std::map<int, SixPondPoolScale> calibrated_pools;
    std::vector<int> failed_pools;
    std::string saved_profile_path;
    std::string error_code;
    std::string message;
};

SixPondFishingResult run_six_pond_fishing(TaskContext& ctx, const SixPondFishingConfig& cfg);
SixPondCalibrateResult run_six_pond_calibrate(TaskContext& ctx, const SixPondCalibrateConfig& cfg);

std::string format_six_pond_fishing_summary_cn(const SixPondFishingResult& r);
std::string format_six_pond_calibrate_summary_cn(const SixPondCalibrateResult& r);

// UTC+8 每日 06:00 跨日键（用于巡回中检测每日刷新弹窗窗口）。
[[nodiscard]] std::int64_t server_day_key_utc8_06(std::int64_t epoch_sec) noexcept;

} // namespace six_pond

// 向 petit 根命名空间导出顶层任务入口与配置，便于 maa_agent_actions.cpp 统一调用。
using six_pond::SixPondCalibrateConfig;
using six_pond::SixPondCalibrateMode;
using six_pond::SixPondCalibrateResult;
using six_pond::SixPondFishingConfig;
using six_pond::SixPondFishingResult;
using six_pond::format_six_pond_calibrate_summary_cn;
using six_pond::format_six_pond_fishing_summary_cn;
using six_pond::run_six_pond_calibrate;
using six_pond::run_six_pond_fishing;

} // namespace petit
