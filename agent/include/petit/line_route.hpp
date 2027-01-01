#pragma once

#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "petit/tasks.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

enum class RouteStatus { Follow, End, Ambiguous, Lost };

enum class RouteMotionStatus {
    Progress,
    NoProgress,
    Unknown,
};

struct RouteMotionSample {
    RouteMotionStatus status = RouteMotionStatus::Unknown;
    bool frame_changed = false;
    bool low_texture_vo = false;
    double vo_dx_px = 0.0;
    double vo_dy_px = 0.0;
    double texture_score = 0.0;
    int inlier_cells = 0;
};

struct LineObservation {
    RouteStatus status = RouteStatus::Lost;
    Point feet{};
    Point nearest{};
    double angle = 0.0;     // 屏幕弧度，+Y 向下
    bool bend = false;
    int station_side = 0;   // -1 左侧，+1 右侧
    Image mask;             // 全图路面掩膜，不作为追踪器输入
    Point station{};
    double heading = 0.0;   // 路线切向，独立于纠偏摇杆角
    std::optional<Point> target_xy;   // 近端前瞻点（near arm），供拐点斜率估计使用
    std::optional<Point> preview_xy;  // 远端前瞻点（far arm），供拐点斜率估计使用
    int leg_rows = 0;                 // 竖直主腿拟合有效行数（720p 归一化，供大角偏斜回正判据）
    int line_px = 0;                  // 掩膜白线像素总数（720p 归一化，供正交试探与偏斜回正判据）
};

// 直角弯前出腿浮点坐标点（供鱼塘与通用白线拐角几何共用）。
struct CornerPoint {
    double x = 0.0;
    double y = 0.0;
};

// 对齐上游 #758：计算前方直角弯前出腿屏幕斜率 (far.y - near.y) / (far.x - near.x)；
// 横跨 < min_run_px、方向与玩家相背或斜率超限时返回 nullopt。
std::optional<double> corner_leg_slope(CornerPoint near_xy,
                                       CornerPoint far_xy,
                                       CornerPoint player_xy,
                                       double min_run_px = 36.0,
                                       double max_slope = 0.65) noexcept;

// 对齐上游 #758：计算玩家脚下直行到前方拐点延长线的屏幕距离（像素，走过拐点后为负）。
// 若传入 leg_slope_override（多帧中值斜率），则用其替代单帧斜率抑制浅色地面/花丛误读。
std::optional<double> corner_ahead_px(CornerPoint near_xy,
                                      CornerPoint far_xy,
                                      CornerPoint player_xy,
                                      std::optional<double> leg_slope_override = std::nullopt,
                                      double min_run_px = 36.0,
                                      double max_slope = 0.65) noexcept;

// 对齐上游 #758：计算前方直角弯下一段白线的屏幕斜率（dy/dx）；无有效前方拐点时返回 nullopt。
std::optional<double> white_line_corner_leg_slope(const LineObservation& obs,
                                                  std::optional<Point> player_xy = std::nullopt,
                                                  double min_run_px = 36.0,
                                                  double max_slope = 0.65);

// 对齐上游 #758：计算角色脚下直行到前方拐点交线的屏幕距离（像素，走过拐点后为负）。
// 若提供 leg_slope（多帧中值斜率），则用该斜率替代单帧斜率，消除沙地/花丛单帧误读。
std::optional<double> white_line_corner_ahead_px(const LineObservation& obs,
                                                 std::optional<Point> player_xy = std::nullopt,
                                                 std::optional<double> leg_slope = std::nullopt,
                                                 double min_run_px = 36.0,
                                                 double max_slope = 0.65);

// 统一上游 #758 / #1791 直角弯双向逼近与过冲回退守卫：
// 1. 多帧斜率自带水平 0.0 先验中值平滑（median([*slopes, 0.0])），单帧沙地/花丛误读自动衰减、真实斜坡 2 帧收敛；
// 2. 连续 >= 2 次无进展 (< min_progress) 或总步数达到上限才放弃逼近并交回常规转向；
// 3. #1791 滑行补偿短点按 + 在线学习最小步长下限 + 有界后退回位（最多 2 步，严禁前进/后退振荡）+ 暂停上升沿清旧计数；
// 4. 同时保留原有 evaluate_step(...) 与新增 plan_bidirectional_step(...) 双入口。
struct CornerStepDecision {
    enum class Action {
        PassThrough,
        StopAndSettle,
        ForwardTap,
        BackwardTap,
        PivotAtCorner,
    };

    Action action = Action::PassThrough;
    double held_s = 0.0;
    double est_px = 0.0;
    double ahead_px = 0.0;
};

struct CornerApproachGuard {
    static constexpr double kDefaultTapPxPerS = 120.0;
    static constexpr double kMinTapPxPerS = 40.0;
    static constexpr double kMaxTapPxPerS = 320.0;
    static constexpr double kMaxAheadPx720 = 200.0;
    static constexpr double kMinProgressPx720 = 8.0;
    static constexpr double kAtCornerThresholdPx720 = 18.0;
    static constexpr int kStallTapsLimit = 2;
    static constexpr int kMaxSteps = 6;
    static constexpr std::size_t kMaxSlopeHistory = 32;

    // 上游 #1791 双向防过冲物理常量（720p 归一化基准）
    static constexpr double kCornerTapPxPerS720 = 300.0;
    static constexpr double kCornerTapPxPerSMin720 = 150.0;
    static constexpr double kCornerTapPxPerSMax720 = 450.0;
    static constexpr double kCornerTapMinS = 0.08;
    static constexpr double kCornerTapMaxS = 0.30;
    static constexpr double kCornerTapGlidePx720 = 12.0;
    static constexpr double kCornerMinTapMaxPx720 = 56.0;
    static constexpr double kCornerArrivedPx720 = 25.0;
    static constexpr double kCornerOvershootBackPx720 = 15.0;
    static constexpr double kCornerOvershootSideArmBackPx720 = 35.0;
    static constexpr double kCornerBackTurnS = 0.135;
    static constexpr double kCornerBackMinS = 0.14;
    static constexpr double kCornerBackMaxS = 0.35;
    static constexpr int kCornerMaxBackSteps = 2;
    static constexpr double kCornerSettleS = 0.10;
    static constexpr double kCornerTapFreshS = 1.5;
    static constexpr double kCornerPauseS = 1.0;
    static constexpr double kCornerSideArmMinBearingDeg = 60.0;

    double tap_px_per_s = kDefaultTapPxPerS;
    int corner_steps = 0;
    int corner_stalls = 0;
    bool corner_skip = false;
    bool at_corner = false;
    std::vector<double> corner_slopes;
    std::optional<double> last_tap_ahead_px;
    double last_tap_held_s = 0.0;

    // #1791 会话级学习与双向过冲回退状态（min_tap_px_720 与 bidir_tap_px_per_s_720 跨拐角保留）
    double bidir_tap_px_per_s_720 = kCornerTapPxPerS720;
    std::optional<double> min_tap_px_720;
    int back_steps = 0;
    bool bank_rejoin = false;
    std::optional<double> last_step_at_s;
    double last_step_cost_s = 0.0;
    bool after_pause = false;
    bool pause_reset_corner = false;
    std::optional<double> last_tap_at_s;
    bool last_tap_after_pause = false;

    void reset() noexcept;
    void reset_on_lost_or_dead_end() noexcept;
    void reset_after_pause() noexcept;

    void update_pause_edge(double now_s) noexcept;
    void learn_bidirectional_tap(double moved_px_720, double held_s, bool learn_min_tap = true) noexcept;
    [[nodiscard]] double estimate_bidirectional_tap_px_720(double held_s) const noexcept;

    void observe_slope(std::optional<double> slope);
    [[nodiscard]] double effective_slope() const;

    // 记录一次接近点按前后的 ahead_px，返回 true 表示可继续逼近，false 表示应放弃回退。
    bool record_tap_progress(double prev_ahead_px,
                             double cur_ahead_px,
                             double min_progress_px = kMinProgressPx720,
                             int stall_taps_limit = kStallTapsLimit,
                             int max_steps = kMaxSteps) noexcept;

    // 返回本帧需要直行逼近拐点的估算剩余像素（> 0）；返回 nullopt 表示交由常规转向/跟线。
    std::optional<double> evaluate_step(const LineObservation& obs,
                                        bool align_camera,
                                        bool pivoting,
                                        bool after_pause,
                                        double scale = 1.0,
                                        double held_s = 0.12);

    // #1791 完整双向拐角规划（停步稳帧 / 滑行补偿短前步 / 有界后退回位 / 拐点原地转向）。
    CornerStepDecision plan_bidirectional_step(const LineObservation& obs,
                                               bool align_camera,
                                               bool pivoting,
                                               bool walking,
                                               double now_s,
                                               double scale = 1.0,
                                               double settle_s = kCornerSettleS);

    [[nodiscard]] bool is_in_corner_approach() const noexcept {
        return at_corner || last_tap_ahead_px.has_value() || back_steps > 0;
    }
    [[nodiscard]] bool skipped() const noexcept { return corner_skip; }
    [[nodiscard]] int stall_taps() const noexcept { return corner_stalls; }
    [[nodiscard]] int steps() const noexcept { return corner_steps; }
    [[nodiscard]] std::size_t slope_count() const noexcept { return corner_slopes.size(); }
};

Point route_feet(const CoordMapper& mapper);

// 480x270 神经土壤掩膜引导的亮度无关白线亮脊提取（对齐上游 #578 extract_soil_guided_white_line）。
// 严格限制在神经 tilled_soil 闭运算走廊内做 Lab L 19x19 白顶帽，天然排斥瀑布、家具与木桥，兼容夜景冷蓝白线。
Image extract_soil_guided_white_line(const ImageView& bgr_frame,
                                     const ImageView& soil_mask,
                                     const ImageView& water_mask = {},
                                     const ImageView& seed_line_mask = {},
                                     const CoordMapper* mapper = nullptr);

// 480x270 几何引导 Lab 土壤夹心白线提取（纯 CV 兜底；若提供充足 soil_mask 则自动转交 extract_soil_guided_white_line）。
// 返回与 bgr_frame 同尺寸的 Gray8 二值白线掩膜（0/255）；water_mask 可为空或任意尺寸 Gray8 水域掩膜。
Image extract_soil_sandwich_white_line(const ImageView& bgr_frame,
                                       const ImageView& water_mask = {},
                                       const CoordMapper* mapper = nullptr,
                                       const ImageView& soil_mask = {});

// 神经白线种子空间门控（对齐上游 #578 _gate_cv_components_by_neural_seed）：
// 仅保留与神经白线 33x33 膨胀晕圈相交的 CV 连通域，丢弃木桥/台阶等孤立误检岛同时桥接 90°/Z 字弯断口。
Image gate_cv_components_by_neural_seed(const ImageView& wl_cv,
                                        const ImageView& wl_nn);

// 融合 4 类神经白线/耕土语义引导亮脊与神经种子门控，并用 water_mask 强制擦除水上像素：
// 停止盲目将未门控 CV 顶帽按位或到神经白线，防木桥与白浪污染。
Image fuse_inland_white_line_mask(const ImageView& bgr_frame,
                                  const ImageView& neural_white_line_mask = {},
                                  const ImageView& water_mask = {},
                                  const CoordMapper* mapper = nullptr,
                                  bool include_soil_sandwich = true,
                                  const ImageView& neural_soil_mask = {});

// 拐弯冲出草地脱线重获规划（对齐上游 #578 _check_offtrack_reacquire）：
// 严格区分真死路（脚下窄直尾 dmin < 85px 或 bw < 180px）与拐弯冲出草地（dmin ∈ [85, 280]px 且横向宽 bw >= 180px）。
struct OfftrackReacquirePlan {
    bool found = false;
    bool at_dead_end = false;
    double bearing_deg = 0.0;   // 正向右、负向左（典型 ±95°）
    double dist_to_line_px = 0.0;
    double reach_px = 0.0;
    Point seed_xy{};
    Point target_xy{};
    double angle = 0.0;         // 屏幕弧度，+Y 向下（朝继续弯臂侧重获方向）
    int side_sign = 0;          // -1 左，+1 右
};

std::optional<OfftrackReacquirePlan> check_offtrack_reacquire(const ImageView& line_mask,
                                                              Point feet,
                                                              double scale,
                                                              double heading,
                                                              int preferred_side_sign = 0,
                                                              const CoordMapper* mapper = nullptr);

LineObservation observe_route(const ImageView& frame,
                              const CoordMapper& mapper,
                              double heading,
                              std::string_view material = "white_line",
                              std::string_view custom_hsv = {},
                              int server_minute = -1,
                              int sunrise = 420,
                              int sunset = 960,
                              bool wood_stations = true,
                              bool returning = false,
                              const ImageView& neural_white_line_mask = {},
                              const ImageView& water_mask = {},
                              const ImageView& neural_soil_mask = {},
                              bool prefer_neural_white_line = false,
                              bool pre_fused_white_line = false);

struct GuideBackConfig {
    // 挂线半径之外仍允许朝最近路线走回去（对齐上游 PR #517 guide_back_to_line）。
    double max_dist_px_720 = 420.0;
    // 已经贴着线时不抢原始规划器分支，避免干扰正常终点停步与过弯。
    double min_off_px_720 = 45.0;
    // 过滤零星反光噪点的最小连通域面积（720P 归一化像素）。
    int min_area_px_720 = 120;
};

struct GuideBackPlan {
    bool found = false;
    Point target{};             // 最近可信路线像素（输入帧坐标）
    double dist_px = 0.0;       // 脚下到 target 的像素距离
    double angle = 0.0;         // 屏幕弧度，+Y 向下（指向 target 的回线方向）
    LineObservation synthetic{}; // 合成 Follow 观察结果（保留原 heading，bend=true）
};

// 当鱼塘抛竿/退岸后偏离白线或铺路导致 observe_route 失锁（Lost / 抛竿后误判 End）时，
// 在宽窗内寻找最近可信路线连通域并生成朝向该点的合成回线规划，防止原地 180° 来回折返死循环。
// - 若 current_obs 已为 Follow 或 Ambiguous，返回 std::nullopt；
// - 若距线过近 (< min_off_px_720) 或过远 (> max_dist_px_720) 或无线，返回 std::nullopt；
// - 保留 current_heading 不被横向回线角覆写，回到线上后继续沿原巡逻方向前行。
std::optional<GuideBackPlan> guide_back_to_line(const ImageView& frame,
                                                const CoordMapper& mapper,
                                                const LineObservation& current_obs,
                                                double current_heading,
                                                std::string_view material = "white_line",
                                                std::string_view custom_hsv = {},
                                                int server_minute = -1,
                                                int sunrise = 420,
                                                int sunset = 960,
                                                const ImageView& precomputed_line_mask = {},
                                                const GuideBackConfig& cfg = {});

bool route_step(TaskContext& ctx, VirtualJoystick& joy, const LineObservation& route);
// 连续持杆跟线推进（与疾跑点击解耦）：多指后端通过 drive_cruise 持续更新角度与幅值不每帧抬指，单指无障碍自动降级至 route_step。
bool route_cruise(TaskContext& ctx,
                  VirtualJoystick& joy,
                  const LineObservation& route,
                  bool smooth_bend_mode = false,
                  bool sprint_requested = false);
bool route_frame_changed(const ImageView& prev, const ImageView& cur) noexcept;
RouteMotionSample route_motion_detail(const ImageView& prev,
                                      const ImageView& cur,
                                      const ImageView& exclude_mask = {});
RouteMotionStatus route_motion(const ImageView& prev, const ImageView& cur);

// 对齐上游 #1047/#1061：会话级水平转镜灵敏度估计器（px / deg）与 4 折偏角解缠闭环转向引擎。
inline constexpr double kYawDefaultPxPerDeg = 17.2;
inline constexpr double kYawMinPxPerDeg = 1.0;
inline constexpr double kYawMaxPxPerDeg = 80.0;
inline constexpr int kYawProbeDx = 80;
inline constexpr int kYawLowSensProbeMaxDx = 260;
inline constexpr double kYawUnscaledAlignPxPerDeg = 8.0;
inline constexpr int kYawSampleMinDx = 32;
inline constexpr double kYawSampleMinDeg = 3.5;
inline constexpr double kYawLocalSampleMinDeg = 1.5;
inline constexpr double kYawTurnStepMaxDeg = 35.0;
inline constexpr double kYawTurnApproachDeg = 15.0;
inline constexpr double kYawTurnWrapNegTolDeg = 15.0;
inline constexpr int kYawTurnMaxSteps = 18;
inline constexpr double kYawAlignDamping = 0.80;
inline constexpr double kYawAlignTolDeg = 2.0;
inline constexpr double kYawCameraSettleS = 0.18;
inline constexpr std::size_t kYawSensitivityWindow = 8;
inline constexpr double kYawSensitivityResetRatio = 1.45;
inline constexpr double kYawLegGoesOnPx = 150.0;

class YawSensitivity {
public:
    explicit YawSensitivity(std::optional<double> initial_px_per_deg = std::nullopt);

    std::optional<double> px_per_deg() const noexcept;
    void reset() noexcept;
    std::optional<double> record(int dx, double step_deg);
    std::size_t sample_count() const noexcept { return samples_.size(); }

private:
    std::vector<double> samples_;
};

// 将 4 折路网偏角 (-45, 45] 解缠为本次水平拖拽 dx 引起的真实有符号偏航角增量（度）。
double unwrap_yaw_step_deg(double skew_before, double skew_after, int dx) noexcept;

// 从白线及其近邻路面的 4 折边缘梯度估计任意角度路网偏航角 (-45, 45] 度。
// clock_free=true 时按白线与近邻对比自动多光照兜底（供侧向平移使用，不依赖日照时间）。
std::optional<double> estimate_route_yaw_deg(const ImageView& frame,
                                             const CoordMapper* mapper = nullptr,
                                             bool clock_free = false);

using SkewMeasureFn = std::function<std::optional<double>(const ImageView&)>;
using YawDragFn = std::function<bool(int dx)>;

// 灵敏度自适应闭环回正镜头至 4 折路网偏角容差内。
std::optional<double> align_camera_to_line_closed_loop(TaskContext& ctx,
                                                       VirtualJoystick& joy,
                                                       YawSensitivity& cal,
                                                       const SkewMeasureFn& skew_fn,
                                                       int max_iters = 7,
                                                       double tol_deg = kYawAlignTolDeg,
                                                       const YawDragFn& drag_fn = {},
                                                       bool pitch_restore = true);

// 分步增量闭环转镜 k * 90°（+1 右转/东朝上，-1 左转/西朝上，±2 掉头 180°），
// 在线标定 px/deg 并消除高灵敏度过冲成 180° 调头或低灵敏度欠转。
std::optional<double> turn_quarter_closed_loop(TaskContext& ctx,
                                               VirtualJoystick& joy,
                                               int quarter_turns,
                                               YawSensitivity& cal,
                                               const SkewMeasureFn& skew_fn,
                                               const YawDragFn& drag_fn = {},
                                               bool pitch_restore = true);

// L 形拐角 180° 过冲结构特征判定（上游 #1047 _looks_like_corner_180_overshoot）。
bool looks_like_corner_180_overshoot(double ahead_px,
                                     double behind_px,
                                     bool opposite_branch_at_feet,
                                     bool expected_back_branch_at_feet,
                                     int quarter_turn,
                                     double leg_goes_on_px = kYawLegGoesOnPx) noexcept;

} // namespace petit
