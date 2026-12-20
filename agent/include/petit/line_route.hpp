#pragma once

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
};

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

// 对齐上游 #758：直角弯直行逼近状态机（多帧斜率含 0.0 中值平滑 + 连续 2 次无进展才跳过）。
struct WhiteLineCornerApproachState {
    static constexpr double kDefaultTapPxPerS = 120.0;
    static constexpr double kMinTapPxPerS = 40.0;
    static constexpr double kMaxTapPxPerS = 320.0;
    static constexpr double kMaxAheadPx720 = 200.0;
    static constexpr double kMinProgressPx720 = 8.0;
    static constexpr double kAtCornerThresholdPx720 = 18.0;
    static constexpr int kStallTapsLimit = 2;
    static constexpr int kMaxSteps = 6;

    double tap_px_per_s = kDefaultTapPxPerS;
    int corner_steps = 0;
    int corner_stalls = 0;
    bool corner_skip = false;
    bool at_corner = false;
    std::vector<double> corner_slopes;
    std::optional<double> last_tap_ahead_px;
    double last_tap_held_s = 0.0;

    void reset_on_lost_or_dead_end() noexcept;
    void reset_after_pause() noexcept;

    // 返回本帧需要直行逼近拐点的估算剩余像素（> 0）；返回 nullopt 表示交由常规转向/跟线。
    std::optional<double> evaluate_step(const LineObservation& obs,
                                        bool align_camera,
                                        bool pivoting,
                                        bool after_pause,
                                        double scale = 1.0,
                                        double held_s = 0.12);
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
                              bool prefer_neural_white_line = false);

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

} // namespace petit
