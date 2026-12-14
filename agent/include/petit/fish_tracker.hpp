#pragma once

#include <cmath>
#include <optional>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit {

struct FishTrackerConfig {
    double max_assoc_dist_720 = 135.0;       // 帧间关联最大门控距离（720p 基准）
    double min_iou_rescue = 0.15;            // 框重叠达到此 IoU 时给予关联距离优惠
    double process_accel_std_720 = 85.0;     // 恒速卡尔曼连续白噪声加速度标准差（720p px/s^2）
    double meas_pos_std_720 = 6.0;           // 鱼影中心观测噪声标准差（720p px）
    double max_speed_720 = 220.0;            // 物理游速上限（720p px/s）
    double min_reliable_speed_720 = 4.0;     // 低于此速度视为近静止抖动，不输出预判游速
    int min_confirm_streak = 2;              // 过滤瞬时浪花闪斑所需连续观测帧数
    double high_conf_instant_score = 0.62;   // 单帧高置信保护门限（防漏选清晰真鱼与单帧回归）
    double jitter_deadzone_px_720 = 1.5;     // 亚像素/框抖动死区，不计入有效游动位移
    double stationary_radius_px_720 = 8.0;   // 判定原地静止驻留的半径门限（720p px）
    double stationary_penalty_start_s = 2.5; // 静止驻留满 2.5s 后才开始降权，绝不误杀刚刷出或短停真鱼
    double stationary_full_penalty_s = 6.0;  // 静止驻留达 6.0s 时施加满额降权
    double moving_travel_px_720 = 12.0;      // 累计游动位移达到此值视为确认活体微动
    int max_miss_frames = 3;                 // 连续漏检超过此帧数注销轨迹
    double max_track_age_s = 1.8;            // 距末次真实观测超过此时长注销轨迹
};

struct TrackedFish {
    int track_id = 0;
    FishShadow latest{};
    double x = 0.0;
    double y = 0.0;
    double vx = 0.0;
    double vy = 0.0;
    double speed_720 = 0.0;
    double vel_std_720 = 120.0;
    int confirm_streak = 0;
    int total_hits = 0;
    int miss_streak = 0;
    double first_seen_s = 0.0;
    double last_seen_s = 0.0;
    double total_travel_px = 0.0;     // 720p 归一化累计有效游动位移
    double net_displacement_px = 0.0; // 720p 归一化相对首帧锚点的净位移
    double stationary_age_s = 0.0;    // 静止驻留时长（移动出静止半径即清零）
    bool near_shore = false;
    bool confirmed = false;
    bool is_moving = false;
    bool is_stationary_suspect = false;
    double liveness_score = 0.5;

    bool has_reliable_velocity(double min_speed_720 = 4.0) const noexcept {
        return confirm_streak >= 2 && miss_streak == 0 && speed_720 >= min_speed_720 && vel_std_720 <= 65.0;
    }

    std::pair<double, double> predict_at(double dt_s, double scale = 1.0) const noexcept;
};

// 纯 C++ 零外部依赖多目标鱼影卡尔曼追踪器：
// - 最近邻 + IoU 数据关联 + 恒速 2D 卡尔曼滤波器 (x, y, vx, vy)（Joseph 对称正定更新，掉头瞬时放宽速度协方差）；
// - 通过 confirm_streak / 高置信即时保护过滤单帧瞬时浪花闪斑；
// - 结合 total_travel_px / stationary_age_s / 近岸状态给出活体评分，对岸边长时间纹丝不动的疑似暗斑平滑降权，
//   优先锁定真实游动鱼，绝不误杀刚刷出或短停真鱼。
class FishShadowTracker {
public:
    explicit FishShadowTracker(FishTrackerConfig cfg = FishTrackerConfig{});

    void reset() noexcept;
    const FishTrackerConfig& config() const noexcept { return cfg_; }

    // 输入本帧检测结果与时间戳，返回当前全部活跃轨迹快照。
    // frame_w / frame_h 仅在提供 water_mask_small 时用于判定近岸边缘带；为 0 时跳过近岸检测。
    std::vector<TrackedFish> update(double now_s,
                                    const std::vector<FishShadow>& detections,
                                    double scale = 1.0,
                                    const ImageView& water_mask_small = {},
                                    int frame_w = 0,
                                    int frame_h = 0);

    std::vector<TrackedFish> active_tracks() const;
    std::vector<TrackedFish> confirmed_tracks(bool include_high_conf_first_frame = true) const;
    std::optional<TrackedFish> find_track(int track_id) const;

    // 返回距 anchor_xy 最近的有效轨迹（供瞄准期连续锁定同一条目标鱼并提取卡尔曼游速）。
    std::optional<TrackedFish> match_near(Point anchor_xy,
                                          double max_dist_px_720 = 150.0,
                                          double scale = 1.0,
                                          bool require_confirmed = false) const;

    // 结合品质过滤、角色距离、体型与活体微动/静止暗斑降权排序输出选鱼列表。
    std::vector<FishShadow> ranked_shadows(const Point& player_pt,
                                           std::string_view target_quality = "all",
                                           bool require_confirmed = true,
                                           bool include_high_conf_first_frame = true,
                                           double scale = 1.0) const;

    // 与 ranked_shadows 同排序口径，返回首推完整轨迹（含可靠游速 (vx, vy) 与活体统计）。
    std::optional<TrackedFish> select_best_track(const Point& player_pt,
                                                 std::string_view target_quality = "all",
                                                 bool require_confirmed = true,
                                                 bool include_high_conf_first_frame = true,
                                                 double scale = 1.0) const;

    std::optional<std::pair<double, double>> velocity_for(int track_id) const;
    std::optional<std::pair<double, double>> predict_position(int track_id,
                                                              double future_t_s,
                                                              double scale = 1.0) const;

private:
    struct KalmanAxis1D {
        double pos = 0.0;
        double vel = 0.0;
        double p00 = 100.0;
        double p01 = 0.0;
        double p11 = 14400.0;

        void init(double p, double s);
        void predict(double dt, double sigma_a_px);
        void boost_velocity_cov(double s);
        void update(double meas, double meas_var);
    };

    struct InternalTrack {
        int id = 0;
        KalmanAxis1D kf_x{};
        KalmanAxis1D kf_y{};
        FishShadow latest{};
        double first_seen_s = 0.0;
        double last_seen_s = 0.0;
        double last_predict_s = 0.0;
        double origin_x = 0.0;
        double origin_y = 0.0;
        double stationary_anchor_x = 0.0;
        double stationary_anchor_y = 0.0;
        double prev_filt_x = 0.0;
        double prev_filt_y = 0.0;
        double total_travel_px = 0.0;
        double stationary_age_s = 0.0;
        int confirm_streak = 0;
        int total_hits = 0;
        int miss_streak = 0;
        bool near_shore = false;
        double last_scale = 1.0;
    };

    TrackedFish make_snapshot(const InternalTrack& tr, double scale) const;
    static double rect_iou(const Rect& a, const Rect& b) noexcept;
    static bool check_near_shore(double x,
                                 double y,
                                 const ImageView& water_mask_small,
                                 int frame_w,
                                 int frame_h) noexcept;

    FishTrackerConfig cfg_{};
    std::vector<InternalTrack> tracks_;
    int next_track_id_ = 1;
    double last_update_s_ = -1e12;
};

} // namespace petit
