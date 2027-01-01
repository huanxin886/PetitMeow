#pragma once

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/touch_guard.hpp"
#include "petit/types.hpp"

namespace petit {

class IClock;

// 零固定色值相对亮度/暖色度疾跑光环判定（支持黑夜/黄昏/阴雪/晴雪/强光沙滩与白浪，零绝对 RGB/HSV 阈值）。
bool detect_sprint_ring_relative(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;

bool detect_is_sprinting(const ImageView& frame_bgr, const CoordMapper& mapper);

// 触控时间线事件类型（覆盖 0/1/2 号触点全生命周期）。
enum class TouchEventKind {
    Down,
    Move,
    Up,
    Cancel,
    Click,
    Swipe,
};

const char* touch_event_kind_to_string(TouchEventKind kind) noexcept;

// 摇杆/镜头松杆原因分类（对齐 B.S4 时间线观测契约）。
enum class TouchReleaseReason {
    None,
    NormalHold,
    SharpTurn,
    Interact,
    StaleFrame,
    Risk,
    UserStop,
    BoundaryReset,
};

const char* touch_release_reason_to_string(TouchReleaseReason reason) noexcept;

// 统一触控与转镜时间线快照：记录帧龄、运动意图、触点事件、指针 ID、半径与转镜耗时。
struct TouchTimelineSample {
    double timestamp_s = 0.0;
    double frame_age_ms = 0.0;
    std::string motion_intent;
    TouchEventKind event_kind = TouchEventKind::Move;
    int contact_id = 0;
    int pointer_id = 0;
    Point stick_center{};
    Point touch_point{};
    double target_radius_px = 0.0;
    double actual_radius_px = 0.0;
    double outer_radius_px = 0.0;
    bool sprinting = false;
    TouchReleaseReason release_reason = TouchReleaseReason::None;
    double expected_yaw_deg = 0.0;
    double actual_segment_ms = 0.0;
    double command_latency_ms = 0.0;
};

// 连续前推与弧线转弯控制参数：保证正常满推外圈 >= 95%，疾跑单独显式处理。
struct CruiseControlOptions {
    bool enforce_outer_ring = true;
    double min_outer_ratio = 0.95;
    double deadband_angle_rad = 4.0 * 3.14159265358979323846 / 180.0;
    double sharp_turn_angle_rad = 150.0 * 3.14159265358979323846 / 180.0;
    bool sprint_requested = false;
};

// 冲刺触点 (contact=2) 持指 / 视觉闭环点按状态机配置：
// - HoldLatch（自动寻路/标定）：多指按住 contact=2 满 latch_hold_s (3.2s) 常亮锁存后自动松开，
//   暗灭或重新请求时重按；无障碍单指模式自动降级为 tap_slot。
// - VisualTap（鱼塘巡航）：等待左摇杆满推稳态 >= full_hold_settle_s 后按视觉光环闭环决定防抖点按，
//   同一次左指持杆代次暗点次数严格封顶 <= max_dark_taps_per_gen。
enum class SprintControlMode {
    HoldLatch,
    VisualTap,
};

struct SprintHoldConfig {
    SprintControlMode mode = SprintControlMode::HoldLatch;
    std::string_view slot = "sprint_button";
    double latch_hold_s = 3.2;
    double full_hold_settle_s = 0.055;
    double tap_debounce_s = 1.5;
    double tap_hold_s = 0.04;
    int max_dark_taps_per_gen = 2;
    bool resume_move_on_tap = true;
};

// Issue #10 恒定像素速度转镜与 DPI 补偿默认转向灵敏度（基于 720P@240dpi / 1080P@280dpi 108 笔真机标定）：
// - 物理速度硬封顶 <= 650 px/s（远低于实测 ~800-880 px/s Fling Boost 拐点，且位于实测 <=680 px/s 零甩屏线性平台）；
// - 720P 巡航 540 px720/s (540 px/s，位于实测 <=600 px720/s 线性区并守住 R9 掉头 <12s 硬时限)，1080P 巡航 420 px720/s (630 px/s)；
// - DPI 补偿斜率在 720P@240dpi 对齐 0.215 deg/px720，1080P@280dpi 对齐 0.264 deg/px720。
inline constexpr double kCameraBaseDegPerPx720 = 0.215;
inline constexpr double kCameraCruiseSpeed720 = 540.0;
inline constexpr double kCameraCruiseMaxPhysSpeedPxS = 630.0;
inline constexpr double kCameraHardMaxPhysSpeedPxS = 650.0;
inline constexpr double kCameraMinMoveDurS = 0.015;
inline constexpr double kCameraTickIntervalS = 0.016;

// 物理显示短边解析：显式参数 > 环境变量 PETIT_DISPLAY_SHORT_SIDE (clamp 360..4320) > frame_height (回退 720)。
// 框架固定 display_short_side=720 缩放截帧时，供物理比例公式与无甩屏速度限幅还原真实物理短边。
int resolve_display_short_side(int frame_height, int explicit_short_side = 0) noexcept;

// 未知 DPI 时按分辨率高度兜底：<=800 -> 240，<=1200 -> 280，否则 320。
int fallback_display_dpi_for_height(int height) noexcept;

// 解析当前显示 DPI：显式参数 > 环境变量 PETIT_DISPLAY_DPI > 物理短边分辨率兜底。
int resolve_display_dpi(int frame_height, int explicit_dpi = 0) noexcept;

// DPI 补偿默认水平转镜灵敏度（deg / 720p px），优先读取物理短边（PETIT_DISPLAY_SHORT_SIDE）与显式/环境 DPI。
double default_deg_per_camera_px720(int height, int dpi = 0) noexcept;

// 计算给定缩放比 scale (= H / 720) 下的恒定像素巡航速度（px720/s），确保物理速度 <= 650 px/s；
// 当显式短边或环境变量 PETIT_DISPLAY_SHORT_SIDE 生效时，优先按物理短边缩放比限速。
double camera_cruise_speed_px720_s(double scale, int explicit_short_side = 0) noexcept;

// 全域线程安全在线转镜灵敏度缓存（由 NavSession / 对称多角度校准器写入，供 VirtualJoystick / CastStrategy / task_patrol 统一消费）。
void set_global_calibrated_deg_per_camera_px720(std::optional<double> deg_per_px_720) noexcept;
std::optional<double> global_calibrated_deg_per_camera_px720() noexcept;

// 统一解析有效水平转镜灵敏度（deg / 720p px）：
// 优先级：会话显式在线标定 > 全域在线标定缓存 > DPI 补偿默认公式 default_deg_per_camera_px720(height, dpi)。
double resolve_effective_deg_per_camera_px720(int frame_height,
                                              int explicit_dpi = 0,
                                              std::optional<double> session_calibrated = std::nullopt) noexcept;

// 连续镜头指平滑动参数：底层强制钳位保留 25ms 起手、20ms 尾驻留与 120ms 段间保护。
// 注：slew_camera 用于 R6-R20 海岸巡逻闭环连续追正（持指不抬指），保持既有基线默认 1100 px720/s 零破坏巡逻控制律；
// 离散开环转镜 drag_camera 严格按物理速度硬封顶 <= 650 px/s 恒速执行。
struct CameraSlewConfig {
    double start_dwell_s = 0.025;
    double end_dwell_s = 0.020;
    double segment_gap_s = 0.120;
    double max_yaw_rate_px720_s = 1100.0;
    double max_yaw_accel_px720_s2 = 4200.0;
    double deg_per_px_720 = 0.0; // <= 0 时自动使用 DPI 补偿默认斜率或在线标定值
    double safe_margin_px_720 = 28.0;
};

// 连续镜头指单次平滑修正执行摘要。
struct CameraSlewResult {
    bool ok = false;
    double applied_dx_720 = 0.0;
    double applied_dy_720 = 0.0;
    double expected_yaw_deg = 0.0;
    double actual_segment_ms = 0.0;
    int boundary_resets = 0;
    bool merged_in_contact = false;
    bool camera_still_held = false;
};

// 视觉识别抖动迟滞与过期上限配置：短时噪声不误松杆，超限必须安全释放。
struct VisionHysteresisConfig {
    double jitter_hysteresis_s = 0.36;
    double stale_frame_limit_s = 1.00;
    int max_jitter_ticks = 3;
};

enum class VisionTrustState {
    Trusted,
    JitterHold,
    StaleExpired,
};

// 识别抖动迟滞与帧龄过期守卫：区分单帧噪声保持与不可信画面安全松杆。
class VisionHysteresisGuard {
public:
    explicit VisionHysteresisGuard(VisionHysteresisConfig cfg = {}) noexcept : cfg_(cfg) {}

    const VisionHysteresisConfig& config() const noexcept { return cfg_; }
    void set_config(VisionHysteresisConfig cfg) noexcept { cfg_ = cfg; }
    void reset(double now_s = 0.0) noexcept;

    VisionTrustState evaluate(double now_s, double frame_age_s, bool observation_valid) noexcept;
    int jitter_ticks() const noexcept { return jitter_ticks_; }
    VisionTrustState last_state() const noexcept { return last_state_; }

private:
    VisionHysteresisConfig cfg_{};
    double last_trusted_s_ = 0.0;
    bool has_trusted_ = false;
    double jitter_start_s_ = 0.0;
    bool in_jitter_ = false;
    int jitter_ticks_ = 0;
    VisionTrustState last_state_ = VisionTrustState::Trusted;
};

// 多指并发虚拟摇杆与视角控制器（单一触控执行者，基于 TouchGuard RAII 安全守卫）：
// - Native (Shizuku / Root): contact 0 左手摇杆持续满推、contact 1 右手视角连续平滑滑动、contact 2 动作点击并发。
// - Accessibility (无障碍): 自动降级为分段单指短步走 / 停步转视角，绝不发出冲突的 contact >= 1。
class VirtualJoystick {
public:
    static constexpr int kMoveContact = 0;
    static constexpr int kCameraContact = 1;
    static constexpr int kActionContact = 2;
    // 真机 1280x720 物理 A/B 实测：r=96px 落入内圈慢走区 (~0.77 tiles/s)，
    // r=152px 触达外圈满速奔走 (~1.31 tiles/s，+71% 提速) 且与底边/右视角区留足安全裕度。
    static constexpr double kDefaultRadius720 = 152.0;
    static constexpr double kMinOuterRingRatio = 0.95;
    static constexpr double kPi = 3.14159265358979323846;

    // 实机 1280x720 闭环验证的转镜防吞手势保护边界，严禁低于以下下限：
    static constexpr double kCameraStartDwellS = 0.025;          // 25ms 起手驻留
    static constexpr double kCameraEndDwellS = 0.020;            // 20ms 尾驻留
    static constexpr double kCameraSegmentGapS = 0.120;          // 120ms 段间保护
    static constexpr double kMoveStartDwellS = 0.065;            // 65ms 默认左摇杆落指驻留（稳定跨过 30 FPS 完整 2 帧防同帧合并吞触）
    static constexpr double kMoveStartDwellReseatStep1S = 0.080; // 80ms 首次重按/低帧阶梯驻留（跨 15 FPS 66.7ms 帧窗）
    static constexpr double kMoveStartDwellReseatStep2S = 0.100; // 100ms 连续重按阶梯驻留上限（跨 ~10 FPS 帧窗）
    static constexpr double kMoveStartDwellMaxS = 0.250;         // 可配置低帧驻留硬上限
    static constexpr double kReseatDwellDecayStableWindowS = 45.0; // 连续稳定满推超过 45s 后自动回落 1 档防整局迟钝
    static constexpr double kCameraDegPerPx720 = kCameraBaseDegPerPx720;
    static constexpr double kMaxCameraSegDx720 = 280.0;
    static constexpr double kMaxCameraSegDy720 = 130.0;
    static constexpr double kSprintLatchHoldS = 3.2;

    using TimelineSink = std::function<void(const TouchTimelineSample&)>;
    using StopProbe = std::function<bool()>;

    VirtualJoystick(TouchGuard& touch,
                    const CoordMapper& mapper,
                    IClock& clock,
                    double radius_720 = kDefaultRadius720);
    ~VirtualJoystick() noexcept;

    VirtualJoystick(const VirtualJoystick&) = delete;
    VirtualJoystick& operator=(const VirtualJoystick&) = delete;

    bool is_multitouch() const;
    bool is_moving() const { return moving_; }
    bool is_move_held() const noexcept { return moving_ && touch_.is_pressed(kMoveContact); }
    bool is_move_outer_ring_held(double min_ratio = kMinOuterRingRatio) const noexcept {
        return is_move_held() && current_mag_ >= min_ratio;
    }
    std::uint64_t move_hold_generation() const noexcept { return move_hold_generation_; }
    double move_full_outer_since_s() const noexcept { return move_full_outer_since_s_; }
    bool is_camera_held() const noexcept { return camera_held_; }
    double last_camera_up_s() const noexcept { return touch_.last_contact_up_s(kCameraContact); }
    bool is_stop_locked() const noexcept { return stop_locked_ || touch_.is_stopped(); }
    double current_angle_rad() const { return current_angle_; }
    double current_magnitude() const { return current_mag_; }
    Point center() const;
    double radius_px() const;

    // 统一时间线观测与外部停止探针配置（全部可选，不破坏既有调用方）。
    void set_timeline_sink(TimelineSink sink);
    void set_timeline_capacity(std::size_t capacity);
    std::vector<TouchTimelineSample> timeline_snapshot() const;
    void clear_timeline() noexcept;
    void set_frame_age_ms(double frame_age_ms) noexcept { frame_age_ms_ = std::max(0.0, frame_age_ms); }
    double frame_age_ms() const noexcept { return frame_age_ms_; }
    void set_motion_intent(std::string_view intent);
    void set_sprinting_state(bool sprinting) noexcept { sprinting_ = sprinting; }
    bool sprinting_state() const noexcept { return sprinting_; }
    // 配置左摇杆低帧 DOWN->MOVE 最低驻留（<=0 表示自动按默认/重按阶梯推导，>0 钳位至 [kMoveStartDwellS, kMoveStartDwellMaxS]）。
    void set_move_start_dwell_s(double dwell_s) noexcept;
    double effective_move_start_dwell_s() const noexcept;
    int reseat_dwell_level() const noexcept { return reseat_dwell_level_; }
    void reset_reseat_dwell() noexcept { reseat_dwell_level_ = 0; }
    TouchReleaseReason last_release_reason() const noexcept { return last_release_reason_; }
    int active_pointer_id(int contact) const noexcept;
    void set_external_stop_probe(StopProbe probe);

    // 停止锁止：立即释放 contact 0/1/2 全部触点并禁止后续发出任何 DOWN/MOVE/CLICK/SWIPE。
    void stop_and_lock(TouchReleaseReason reason = TouchReleaseReason::UserStop) noexcept;
    void clear_stop_lock() noexcept;

    // 运行期左下 HUD 摇杆圆环视觉自校准与触点重按自愈。
    void set_calibrated_center(std::optional<Point> pt) noexcept;
    std::optional<Point> calibrated_center() const noexcept { return calibrated_center_; }
    static std::optional<Point> detect_hud_joystick_center(const ImageView& frame_bgr,
                                                           const CoordMapper& mapper) noexcept;
    // 检测左下虚拟摇杆是否仍呈静止空心圆盘（中心亮盘未偏移至外圈），用于识别左指断触/未推起自愈。
    static bool is_hud_joystick_idle(const ImageView& frame_bgr,
                                     const CoordMapper& mapper,
                                     std::optional<Point> center_hint = std::nullopt) noexcept;
    bool calibrate_from_frame(const ImageView& frame_bgr) noexcept;
    bool reseat(double angle_rad, double magnitude = 1.0, double settle_s = 0.06);

    // 推杆至任意屏幕角 (angle_rad: 0=右, +PI/2=下, -PI/2=上, PI=左; magnitude ∈ [0, 1])。
    // 保留既有签名与单测语义；正常连续巡航推荐优先使用 drive_cruise / step_cruise 强制外圈满推。
    bool push(double angle_rad, double magnitude = 1.0);
    bool push_direction(double dx_norm, double dy_norm);
    bool walk_forward(double magnitude = 1.0) { return push(-kPi * 0.5, magnitude); }
    bool walk_backward(double magnitude = 1.0) { return push(kPi * 0.5, magnitude); }
    bool strafe_left(double magnitude = 1.0) { return push(kPi, magnitude); }
    bool strafe_right(double magnitude = 1.0) { return push(0.0, magnitude); }

    // 连续前推与弧线转弯：普通直行与 <=150° 弧线只更新方向并维持 >=95% 外圈半径，禁止无故 UP/CANCEL 或回中。
    bool drive_cruise(double angle_rad,
                      double magnitude = 1.0,
                      const CruiseControlOptions& opts = {});
    bool step_cruise(double angle_rad,
                     double duration_s,
                     const CruiseControlOptions& opts = {},
                     bool release_after = false);

    // 带松杆原因分类的显式释放（无参调用兼容既有代码）。
    void release_move(TouchReleaseReason reason = TouchReleaseReason::UserStop) noexcept;
    void release_camera(TouchReleaseReason reason = TouchReleaseReason::NormalHold,
                        double min_end_dwell_s = kCameraEndDwellS) noexcept;
    void release_all(TouchReleaseReason reason = TouchReleaseReason::UserStop) noexcept;

    // 固定时长移动：Native 持续推杆，Accessibility 拆分为 <= 0.45s 单指短步 swipe。
    bool step_move(double angle_rad, double magnitude, double duration_s, bool release_after = true);

    // 会话/实例级在线转镜灵敏度绑定（优先级：调用显式值 > 实例绑定值 > 全域在线标定 > DPI 补偿默认值）。
    void set_calibrated_deg_per_camera_px720(std::optional<double> deg_per_px_720) noexcept;
    std::optional<double> calibrated_deg_per_camera_px720() const noexcept { return calibrated_deg_per_px_720_; }
    double effective_deg_per_camera_px720(std::optional<double> override_calibrated = std::nullopt) const noexcept;

    // 连续镜头指平滑动：小幅同向修正合并在同一次 contact 1 接触内，限速限加速度；
    // 临近安全区边界时仅重置镜头指（绝不中断 contact 0 移动指），严格保留 25ms/20ms/120ms 保护边界。
    CameraSlewResult slew_camera(double dx_720,
                                 double dy_720,
                                 bool keep_contact_held = true,
                                 const CameraSlewConfig& cfg = {});

    // 右手视角滑动（dx_720 / dy_720 为 720p 基准像素增量），步进插值防视角跳变。
    // Accessibility 模式下自动先松开摇杆，用 contact 0 滑动后再按 resume_move 决定是否恢复。
    bool drag_camera(double dx_720,
                     double dy_720,
                     int steps = 8,
                     double step_delay_s = 0.025,
                     bool resume_move = true);

    // 动作/跳跃/冲刺/拾取点击：Native 走 contact 2 并发，Accessibility 暂释摇杆后走 contact 0。
    bool tap_action(const Point& pt, double hold_s = 0.04, bool resume_move = true);
    bool tap_slot(std::string_view point_slot, double hold_s = 0.04, bool resume_move = true);

    // 冲刺 contact=2 持指状态机：统一管理按下、3.2s 常亮松开、暗灭重按、单指降级与 release_all 联动复位。
    bool is_sprint_held() const noexcept { return sprint_holding_ && touch_.is_pressed(kActionContact); }
    double sprint_hold_started_s() const noexcept { return sprint_hold_started_s_; }
    bool last_visual_sprinting() const noexcept { return sprint_last_visual_sprinting_; }
    bool begin_sprint_hold(std::string_view slot = "sprint_button",
                           double tap_hold_s = 0.04,
                           bool resume_move = true);
    // 仅释放冲刺持指（不中断左摇杆 contact=0）；clear_sprinting=true 时同步清除 sprinting_。
    void release_sprint_hold(TouchReleaseReason reason = TouchReleaseReason::NormalHold,
                             bool clear_sprinting = true) noexcept;
    // 检查 contact=2 持指是否已满 latch_hold_s (3.2s) 常亮锁存，满足时安全抬起 contact=2 并保持 sprinting_。
    void poll_sprint_hold_latch(double latch_hold_s = kSprintLatchHoldS) noexcept;
    // 周期维护冲刺状态机（支持 HoldLatch 持指锁存与 VisualTap 视觉闭环点按两种模式）。
    bool maintain_sprint_hold(bool want_sprint,
                              std::optional<bool> visual_sprinting = std::nullopt,
                              const SprintHoldConfig& cfg = {});
    // 主动取消当前冲刺：持指中直接抬起 contact=2；已常亮锁存则按 cancel_debounce_s 防抖点按关闭。
    bool cancel_sprint_if_active(double cancel_debounce_s = 0.45,
                                 std::string_view slot = "sprint_button",
                                 bool resume_move = true);
    void reset_sprint_tracking() noexcept;

private:
    Point stick_target(double angle_rad, double magnitude) const;
    void sync_move_outer_hold_state(bool force_rearm = false) noexcept;
    void wait_accessibility_gap();
    static double angle_diff_abs(double a, double b);

    bool check_stop_and_cleanup() noexcept;
    bool sleep_guarded(double seconds) noexcept;
    void emit_timeline(TouchEventKind kind,
                       int contact,
                       Point touch_pt,
                       double target_radius_px,
                       double actual_radius_px,
                       TouchReleaseReason reason,
                       double expected_yaw_deg = 0.0,
                       double actual_segment_ms = 0.0,
                       double command_latency_ms = 0.0) noexcept;
    bool tracked_down(int contact,
                      int x,
                      int y,
                      double target_radius_px,
                      TouchReleaseReason reason = TouchReleaseReason::NormalHold,
                      double expected_yaw_deg = 0.0);
    bool tracked_move(int contact,
                      int x,
                      int y,
                      double target_radius_px,
                      TouchReleaseReason reason = TouchReleaseReason::NormalHold,
                      double expected_yaw_deg = 0.0,
                      double actual_segment_ms = 0.0);
    bool tracked_up(int contact, TouchReleaseReason reason, double actual_segment_ms = 0.0) noexcept;
    Rect camera_safe_bounds(double safe_margin_px_720, Point& out_origin) const;
    bool wait_contact_gap_guarded(int contact, double min_gap_s);
    bool begin_camera_contact(Point origin, double start_dwell_s, double segment_gap_s);
    bool end_camera_contact_for_reset(double end_dwell_s, double seg_ms) noexcept;

    TouchGuard& touch_;
    const CoordMapper& mapper_;
    IClock& clock_;
    bool attached_guard_clock_ = false;
    double radius_720_ = kDefaultRadius720;

    bool moving_ = false;
    double current_angle_ = -kPi * 0.5;
    double current_mag_ = 0.0;
    std::uint64_t move_hold_generation_ = 0;
    double move_full_outer_since_s_ = -1.0;
    double reseat_stable_since_s_ = -1.0;
    double move_start_dwell_override_s_ = 0.0;
    int reseat_dwell_level_ = 0;
    std::optional<Point> calibrated_center_;
    std::optional<double> calibrated_deg_per_px_720_;

    // 连续镜头指接触状态（严格独立于 contact 0 移动指；触点冷却时间统一由 L0 TouchGuard 维护）
    bool camera_held_ = false;
    Point camera_pos_{};
    double camera_rate_px720_s_ = 0.0;
    double camera_last_move_s_ = -1.0;
    double camera_segment_start_s_ = 0.0;

    // 停止锁止与外部停止探针
    bool stop_locked_ = false;
    TouchReleaseReason stop_lock_reason_ = TouchReleaseReason::None;
    StopProbe external_stop_probe_;

    // 统一时间线观测状态
    double frame_age_ms_ = 0.0;
    std::string motion_intent_ = "idle";
    bool sprinting_ = false;
    // 冲刺 contact=2 持指与视觉闭环防抖状态（随 release_all / stop_and_lock 联动复位）
    bool sprint_holding_ = false;
    double sprint_hold_started_s_ = -1e9;
    double sprint_last_cancel_s_ = -1e9;
    std::uint64_t sprint_last_hold_gen_ = 0;
    double sprint_last_tap_s_ = -1e9;
    int sprint_same_gen_dark_taps_ = 0;
    bool sprint_last_visual_sprinting_ = false;
    TouchReleaseReason last_release_reason_ = TouchReleaseReason::None;
    int next_pointer_id_ = 0;
    std::array<int, TouchGuard::kMaxContacts> pointer_ids_{};
    std::deque<TouchTimelineSample> timeline_buffer_;
    std::size_t timeline_capacity_ = 2048;
    TimelineSink timeline_sink_;
};

} // namespace petit
