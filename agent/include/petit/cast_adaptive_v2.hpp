#pragma once

#include <array>
#include <cstddef>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit {

// ============================================================================
// Unit 7 (#793, #884, #887, #896, #905, #937, #983)
// ============================================================================

// #937 两步直抛 40px 安全门禁常数（720p 归一化像素）。
inline constexpr double kDirectCastSafetyGatePx720 = 40.0;
// #896 闭环移动鱼提前量上限（720p 归一化像素）。
inline constexpr double kCastLeadMaxPx720 = 28.0;
// #983 抛竿确认轮询间隔与巡逻生机 OCR 节流常数。
inline constexpr double kConfirmCastPollFastS = 0.050;
inline constexpr double kPatrolStaminaOcrFallbackIntervalS = 30.0;
inline constexpr double kCenterToastOcrCooldownS = 1.0;
// #1053 独立标定瞄准（IndependentReticle）瞄准窗口与等咬超时上限。
inline constexpr double kDefaultAimWindowS = 4.5;
inline constexpr double kIndependentAimWindowDefaultS = 10.0;
inline constexpr double kBiteTimeoutDefaultS = 20.0;
inline constexpr double kBiteTimeoutMinS = 8.0;
inline constexpr double kBiteTimeoutMaxS = 40.0;
inline constexpr double kIndependentBiteTimeoutCapS = 10.0;

// #1053 仅对 IndependentReticle 放宽默认瞄准窗口至 10.0s，其余策略维持 4.5s。
double resolve_aim_window_default_s(CastStrategy strategy) noexcept;

// #1053 内陆/鱼塘等咬超时解析：钳位到 [8, 40]s，仅 IndependentReticle 封顶 10.0s。
double resolve_inland_bite_timeout_s(double configured_bite_timeout_s, CastStrategy strategy) noexcept;

// #1053 提前量探测步/帧/截止时间预算守卫，中止时记录明确原因。
struct LeadProbeBudgetDecision {
    bool allowed = true;
    std::string stop_reason;
};

struct LeadProbeBudgetGuard {
    int max_steps = 4;
    int max_frames = 12;
    double deadline_s = 0.0;

    static LeadProbeBudgetGuard create(double now_s,
                                       double budget_s,
                                       double estimated_frame_s = 0.12,
                                       int max_steps = 4,
                                       int max_frames = 12) noexcept;

    LeadProbeBudgetDecision check(int steps_used, int frames_used, double now_s) const noexcept;
};
// #896 鱼塘白线防回头路劫持阈值。
inline constexpr double kPondPreferredSideTriggerDeg = 42.0;
inline constexpr double kPondPreferredSidePenaltyDeg = 38.0;
inline constexpr double kPondPivotUnlockAlignedDeg = 20.0;
inline constexpr double kPondPivotUnlockLegacyDeg = 38.0;

// ----------------------------------------------------------------------------
// 1. #884 甩狙 2.0（AdaptiveFlick）：分轴独立校准、镜头补偿、近岸内移与运动预判
// ----------------------------------------------------------------------------

struct AdaptiveFlickCalibKey {
    std::string scene;  // "coastal" / "pond"
    int width = 1280;
    int height = 720;

    bool operator<(const AdaptiveFlickCalibKey& o) const noexcept {
        if (scene != o.scene) return scene < o.scene;
        if (width != o.width) return width < o.width;
        return height < o.height;
    }
};

struct AdaptiveFlickGainSnapshot {
    double kx = 1.72;
    double ky = 1.72;
    bool calibrated_x = false;
    bool calibrated_y = false;
    int samples_x = 0;
    int samples_y = 0;
};

// 独立于 flick_cast 的自适应倍率校准缓存（按 scene + 分辨率隔离，横纵轴独立学习与重置）。
class AdaptiveFlickCalibrationStore {
public:
    static constexpr std::size_t kWindow = 7;
    static constexpr double kMinGain = 0.45;
    static constexpr double kMaxGain = 8.0;
    static constexpr int kMinSamplesForCalibrated = 2;

    AdaptiveFlickGainSnapshot get(const AdaptiveFlickCalibKey& key,
                                  double fallback_kx = 1.72,
                                  double fallback_ky = 1.72) const;

    // 单轴独立喂样：outlier 过滤（相对当前中位数偏离 > 2.2x 或越界即拒收），不污染另一轴。
    bool observe_x(const AdaptiveFlickCalibKey& key, double raw_kx);
    bool observe_y(const AdaptiveFlickCalibKey& key, double raw_ky);

    // 独立重置接口：仅清除甩狙 2.0 缓存，绝不影响原有 flick_cast 校准。
    void reset_scene(std::string_view scene);
    void reset_all();

private:
    struct Entry {
        std::deque<double> xs;
        std::deque<double> ys;
        int rejects_x = 0;
        int rejects_y = 0;
    };

    static bool push_filtered(std::deque<double>& dq, int& consecutive_rejects, double val);
    static double median_of(const std::deque<double>& dq);

    std::map<AdaptiveFlickCalibKey, Entry> store_;
};

struct CameraPanCompensation {
    double net_dx_720 = 0.0;
    double net_dy_720 = 0.0;
    bool used_background_flow = false;
    bool used_fish_relative = false;
};

// #884 镜头跟随位移补偿：背景光流有效时优先扣除镜头偏移；背景特征不足时回退鱼影相对位移。
CameraPanCompensation compensate_camera_pan(double raw_reticle_dx_720,
                                            double raw_reticle_dy_720,
                                            double bg_flow_dx_720,
                                            double bg_flow_dy_720,
                                            bool bg_flow_confident,
                                            double fish_rel_dx_720 = 0.0,
                                            double fish_rel_dy_720 = 0.0,
                                            bool fish_rel_valid = false) noexcept;

// #884 鱼塘近岸鱼影向水域内部微偏移：基于局部水域掩膜计算水域质心方向并小幅内移，避免贴岸难瞄。
Point compute_near_shore_inward_offset(const ImageView& water_mask,
                                       Size frame_size,
                                       Point fish_pt,
                                       double scale = 1.0,
                                       double max_shift_720 = 18.0) noexcept;

struct MotionLeadPrediction {
    double lead_x_720 = 0.0;
    double lead_y_720 = 0.0;
    double speed_px_s_720 = 0.0;
    bool applied = false;
    std::string skip_reason;
};

// #884 / #896 鱼影运动预判跟踪器（默认关闭，仅在显式开启 motion_lead 时启用）。
class AdaptiveMotionLeadTracker {
public:
    void reset() noexcept;

    // 记录一帧鱼影观测（720p 坐标与时间戳）；返回是否与上帧延续同一目标身份。
    bool observe(double now_s, double x_720, double y_720, double max_match_dist_720 = 75.0) noexcept;

    // 复核失败时在目标身份可信范围内延续追踪，不丢失已建立的速度趋势。
    bool continue_after_recheck_miss(double now_s, double x_720, double y_720,
                                     double max_match_dist_720 = 85.0) noexcept;

    MotionLeadPrediction predict(bool enabled,
                                 bool solid_line_locked,
                                 bool crowded,
                                 bool near_shore,
                                 double feedback_interval_s = 0.12) const noexcept;

    double speed_px_s_720() const noexcept { return speed_px_s_; }
    int consistent_dir_streak() const noexcept { return consistent_streak_; }
    bool has_track() const noexcept { return has_prev_; }

private:
    bool has_prev_ = false;
    double prev_t_ = 0.0;
    double prev_x_ = 0.0;
    double prev_y_ = 0.0;
    double vx_ = 0.0;
    double vy_ = 0.0;
    double speed_px_s_ = 0.0;
    int consistent_streak_ = 0;
    bool sharp_turn_ = false;
};

// ----------------------------------------------------------------------------
// 2. #887 + #937 独立标定瞄准（IndependentReticle）：8 方向可达椭圆、速度分档与 40px 安全门禁
// ----------------------------------------------------------------------------

// 8 方向扇区索引（0=E, 1=NE, 2=N, 3=NW, 4=W, 5=SW, 6=S, 7=SE）。
int reticle_direction_sector_8(double dx_720, double dy_720) noexcept;

// #937 8 方向可达范围椭圆（样本 >= 5 拟合椭圆，不足 5 回退旧扇形半径；默认内置 1280x720 鱼塘实测快照）。
class ReticleReachEllipse {
public:
    static constexpr int kNumDirs = 8;

    ReticleReachEllipse();

    // 返回 #937 内置 1280x720 鱼塘八方向实测快照：锚点 (804, 537) 与 8 个端点。
    static ReticleReachEllipse default_pond_720();

    void set_anchor(double ax_720, double ay_720) noexcept;
    void set_player_center(double px_720, double py_720) noexcept;
    void set_endpoint(int dir_idx, double ex_720, double ey_720) noexcept;
    void clear_endpoints() noexcept;

    int valid_endpoint_count() const noexcept;
    bool using_ellipse_fit() const noexcept;
    double inner_radius() const noexcept;
    bool is_reachable(double x_720, double y_720, double margin_px_720 = 0.0) const noexcept;
    std::pair<double, double> clamp_to_reachable(double x_720, double y_720) const noexcept;

    double anchor_x() const noexcept { return anchor_x_; }
    double anchor_y() const noexcept { return anchor_y_; }
    double player_center_x() const noexcept { return player_cx_; }
    double player_center_y() const noexcept { return player_cy_; }
    double radius_x() const noexcept { return rx_; }
    double radius_y() const noexcept { return ry_; }

private:
    void refit() noexcept;

    double anchor_x_ = 804.0;
    double anchor_y_ = 537.0;
    double player_cx_ = 640.0;
    double player_cy_ = 420.0;
    std::array<bool, kNumDirs> has_pt_{};
    std::array<double, kNumDirs> px_{};
    std::array<double, kNumDirs> py_{};
    std::array<double, kNumDirs> dir_dist_{};
    double rx_ = 320.0;
    double ry_ = 220.0;
    double fallback_radius_ = 300.0;
    double inner_radius_ = 0.0;
    bool ellipse_valid_ = false;
};

enum class ReticleSpeedTier {
    Direct = 0,      // 直接档：瞄准后直接放线
    Predict = 1,     // 预判档：允许有上限提前量放线
    FollowWait = 2,  // 跟随档：不抛竿，仅锁定跟随等待减速
};

enum class ReticleCastOutcome {
    Caught = 0,
    Escaped = 1,
    EmptyOrCancelled = 2,
};

// #887 + #937 按 8 方向隔离的两档表观速度自学习（学习上限 [18, 220] px/s）。
class DirectionSpeedTiers {
public:
    static constexpr int kNumSectors = 8;
    static constexpr double kMinSpeedPxS = 18.0;
    static constexpr double kMaxSpeedPxS = 220.0;
    static constexpr double kDefaultDirectPxS = 38.0;
    static constexpr double kDefaultPredictPxS = 95.0;
    static constexpr double kDefaultNwDirectPxS = 20.4809;

    DirectionSpeedTiers();

    ReticleSpeedTier classify(int sector, double speed_px_s, bool motion_lead_enabled) const noexcept;

    // 仅真实钓获/明确逃逸提交反馈；空竿与取消直接忽略。
    void record_outcome(int sector,
                        ReticleSpeedTier used_tier,
                        double speed_px_s,
                        ReticleCastOutcome outcome) noexcept;

    double direct_limit(int sector) const noexcept;
    double predict_limit(int sector) const noexcept;
    void reset() noexcept;

private:
    struct SectorState {
        double direct_max = kDefaultDirectPxS;
        double predict_max = kDefaultPredictPxS;
        int direct_clean_streak = 0;
        int predict_clean_streak = 0;
    };
    std::array<SectorState, kNumSectors> sectors_{};
};

// #937 两步直抛与 40px 安全门禁决策。
enum class ReleaseSafetyAction {
    ReleaseDirect = 0,       // 直接松手抛竿
    Recenter = 1,            // 继续执行受限收心
    ContinueAimOrCancel = 2, // 偏移 >= 40px 或无收心预算，继续闭环瞄准或交由超时/限幅取消
};

struct ReleaseSafetyGateInput {
    bool has_fish = true;
    bool solid_line_stable = true;
    double offset_720 = 0.0;
    bool clamped_at_edge = false;
    bool in_direct_or_predict_tier = false;
    bool tracked_target = false;
    int recenter_count = 0;
    double min_offset_720 = kCastCenterMinOffset720;
    bool has_time_budget = true;
};

struct ReleaseSafetyGateDecision {
    ReleaseSafetyAction action = ReleaseSafetyAction::ReleaseDirect;
    int max_recenter_allowed = 1;
    std::string reason;
};

ReleaseSafetyGateDecision evaluate_release_safety_gate(const ReleaseSafetyGateInput& in) noexcept;

// ----------------------------------------------------------------------------
// 3. #896 + #905 鱼塘白线巡逻控制、旧版回退与拐弯外侧抢钓
// ----------------------------------------------------------------------------

struct WhiteLineCorridorPlan {
    bool use_lateral_strafe = false;
    double strafe_sign = 0.0;        // -1 左移，+1 右移
    bool use_single_step_90_turn = false;
    double turn_sign = 0.0;
    double pivot_unlock_deg = kPondPivotUnlockAlignedDeg;
    double preferred_side_trigger_deg = kPondPreferredSideTriggerDeg;
    double preferred_side_penalty_deg = kPondPreferredSidePenaltyDeg;
};

WhiteLineCorridorPlan plan_white_line_corridor_step(double bearing_deg,
                                                    double lateral_err_720,
                                                    bool sharp_corner_90,
                                                    bool legacy_white_line) noexcept;

bool should_grab_outer_corner_fish(double turn_bearing_deg,
                                   Point feet,
                                   Point fish,
                                   const ImageView& water_mask,
                                   Size frame_size,
                                   double scale,
                                   bool legacy_white_line) noexcept;

// ----------------------------------------------------------------------------
// 4. #983 直推快瞄与鱼塘 OCR 门控、分级收心阈值
// ----------------------------------------------------------------------------

// 抛竿确认阶段是否允许跳过冗余体力 OCR（仅当 food_vision 就绪、无中心提示胶囊、且体力健康或持竿激活）。
bool should_skip_confirm_stamina_ocr(bool food_vision_ready,
                                     bool toast_ready,
                                     bool has_center_toast_pill,
                                     bool stamina_healthy,
                                     bool rod_active) noexcept;

// 瞄准阶段 center_toast 胶囊触发同步 OCR 门控：
// 体力健康且抛竿圈可见或首 2 帧淡入未见圈时，屏蔽浅滩白浪/水面反光误触中心白胶囊，
// 仅在体力异常、红圈、见圈后骤失或连续 >=2 帧无圈时放行 pill 触发 OCR。
bool should_trigger_aim_toast_pill_ocr(bool has_toast_pill,
                                       bool reticle_visible,
                                       bool reticle_is_red,
                                       bool stamina_healthy,
                                       bool reticle_ever_seen,
                                       int none_streak) noexcept;

// 瞄准循环体力 OCR 门控（#983：flick_cast 引入 reticle_ever_seen + food_vision 门控）。
bool should_run_aim_stamina_ocr(CastStrategy strategy,
                                bool reticle_ever_seen,
                                bool food_vision_ready,
                                bool toast_ready,
                                bool has_center_toast_pill,
                                bool stamina_healthy,
                                int none_streak,
                                int red_streak,
                                double dt_since_last_ocr_s) noexcept;

// 瞄准阶段居中提示胶囊触发同步 OCR 门控：
// 抛竿圈已可见（Hit/Miss）或起手首帧尚未显形（None 且 none_streak==0 且体力健康）时，
// 夜间白线/水面白圈易在 center_toast 触发 has_center_toast_pill 误报；
// 仅在连续 >=2 帧未见圈（none_streak>=1）、红圈（Red）或体力异常时放行 pill 触发同步 OCR。
[[nodiscard]] bool should_trigger_aim_toast_pill_ocr(bool has_center_toast_pill,
                                                     bool is_none_state,
                                                     bool is_red_state,
                                                     int none_streak,
                                                     bool stamina_healthy) noexcept;

// #983 / #896 分级收心最小偏移门槛（720p px）：flick_cast 一/二次为 23/25px，其余策略为 17/18px。
double resolve_recenter_min_offset_720(CastStrategy strategy, int recenter_attempt) noexcept;

// ----------------------------------------------------------------------------
// 5. #793 七格鱼塘试投模式与裁剪复核坐标修正
// ----------------------------------------------------------------------------

class PondTrialCastController {
public:
    static constexpr int kGridCells = 7;

    PondTrialCastController() = default;

    void reset() noexcept { next_idx_ = 0; }
    int current_grid_index() const noexcept { return next_idx_; }

    // 生成当前格子的 720p 试投目标点并推进到下一格（7 格循环：-3..+3）。
    Point next_trial_target(Point feet, Size frame_size, double scale = 1.0) noexcept;

    // #793 修复：将局部裁剪 ROI 内检出的鱼影/落点坐标准确映射回整帧坐标，消除裁剪复核坐标偏移失效。
    static Point remap_crop_recheck_point(const Rect& crop_roi,
                                          Point local_pt,
                                          Size frame_size) noexcept;

private:
    int next_idx_ = 0;
};

} // namespace petit
