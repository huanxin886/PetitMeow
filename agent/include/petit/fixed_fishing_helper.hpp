#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/fish_tracker.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

enum class FixedWaterKind {
    Unknown = 0,
    Ocean = 1,
    BazaarCanal = 2,
    InlandRiverOrPond = 3,
};

const char* fixed_water_kind_to_string(FixedWaterKind kind) noexcept;

struct FixedWaterScene {
    FixedWaterKind kind = FixedWaterKind::Unknown;
    CoastalSceneSegment coastal_scene{};
    RiverSegmentResult river_water{};
    Image water_mask_small;     // 320x180 单通道水域掩膜
    Image pier_mask_small;      // Ocean 栈桥排斥掩膜
    Image route_exclusion_mask; // Inland 白线排斥掩膜
    double water_ratio = 0.0;
    double centroid_x_norm = 0.5;
    double centroid_y_norm = 0.35;
    bool from_onnx = false;
};

struct FixedWaterAnchor {
    bool initialized = false;
    FixedWaterKind anchor_kind = FixedWaterKind::Unknown;
    double water_ratio = 0.0;
    double target_cx_norm = 0.50;
    double target_cy_norm = 0.34;
};

FixedWaterAnchor build_fixed_water_anchor(const FixedWaterScene& scene) noexcept;

struct FixedSpotDetection {
    FixedWaterScene scene{};
    std::vector<FishShadow> shadows;
    bool missing_fish_model_fallback = false;
};

// 超距触限失败的临时暂避鱼点（默认 3s 内优先选其他更近鱼影，避免在同一点反复 Clamped）。
struct FixedAvoidSpot {
    Point pt{};
    double expire_at_s = 0.0;
};

// 仅测当前帧水域分类与质心（供钓后视角回正循环零鱼影模型开销调用）。
FixedWaterScene detect_fixed_spot_scene_only(const TaskContext& ctx,
                                             const ImageView& frame_bgr,
                                             bool use_onnx,
                                             FixedWaterKind preferred_kind = FixedWaterKind::Unknown);

// 统一四水域（Ocean / BazaarCanal / InlandRiverOrPond）场景识别与鱼影检测。
FixedSpotDetection detect_fixed_spot_scene_and_fish(const TaskContext& ctx,
                                                    const ImageView& frame_bgr,
                                                    bool use_onnx,
                                                    std::string_view target_quality,
                                                    FixedWaterKind preferred_kind = FixedWaterKind::Unknown,
                                                    bool confirming = false);

// 瞄准期零重跑分割回调构造器：复用本轮已确立的水域掩膜，仅运行鱼影检测。
std::function<std::vector<FishShadow>(const ImageView&)> make_fixed_spot_live_fish_fn(
    const TaskContext& ctx,
    const FixedWaterScene& cached_scene,
    bool use_onnx,
    std::string_view target_quality);

LocalFishDetectFn make_fixed_spot_local_fish_fn(const TaskContext& ctx,
                                                const FixedWaterScene& cached_scene,
                                                bool use_onnx,
                                                std::string_view target_quality);

// 金鱼优先 + 定点正前可抛扇区（d ∈ [173, 510] px@720, |bearing| <= 55°）亲和度择优选鱼。
std::optional<TrackedFish> select_fixed_spot_target_fish(const FishShadowTracker& tracker,
                                                         Point player_pt,
                                                         std::string_view target_quality,
                                                         double scale,
                                                         bool require_confirmed,
                                                         bool include_high_conf_first_frame,
                                                         const std::vector<FixedAvoidSpot>& avoid_spots = {},
                                                         double now_s = 0.0);

// 发出缺失 fish_det.onnx 时的明确告警文案（绝不静默假装有鱼盲抛）。
void emit_fixed_missing_fish_model_warning(TaskContext& ctx);

// ---- 纯右侧镜头对齐与钓后水面回正（绝对禁止左摇杆位移） ----

// 定点钓鱼专用的纯镜头偏航对齐：只调用 drag_camera(..., resume_move=false)，严禁调用 step_move / push。
void center_camera_yaw_only(TaskContext& ctx,
                            VirtualJoystick& stick,
                            FishShadow& target,
                            const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
                            double& io_total_cam_dx,
                            double max_total_cam_dx = 260.0,
                            int max_iters = 2,
                            CastStrategy cast_strategy = CastStrategy::V034Classic);

struct FixedRecenterResult {
    bool attempted = false;
    bool aligned = false;
    bool water_lost = false;
    bool stopped_early_static = false;
    int steps_taken = 0;
    double total_abs_dx_720 = 0.0;
    double total_abs_dy_720 = 0.0;
    double final_water_ratio = 0.0;
    double final_cx_norm = 0.5;
    double final_cy_norm = 0.35;
};

// 钓后纯右侧镜头平滑回正对准水面：
// - 先反拉已知瞄准偏航 aim_cam_dx_720；
// - 单步限幅 |dx|<=160, |dy|<=95（触点严锁 [500..820]x[195..385]@720p 净空区，避开所有 UI 与左下摇杆）；
// - 含总行程上限、丢水有限浅探与静态帧早停保护；退出保证释放相机触点。
FixedRecenterResult recenter_camera_on_water(TaskContext& ctx,
                                             VirtualJoystick& stick,
                                             FixedWaterAnchor& anchor,
                                             double aim_cam_dx_720,
                                             bool use_onnx,
                                             double tol_norm = 0.075,
                                             const Image* initial_frame = nullptr);

// ---- 独立等鱼状态机（不消耗外层 max_loop_steps，全程严格 0 左摇杆位移） ----

enum class FixedWaitFootprintsStatus {
    NotTriggered = 0,
    ClaimedReturnedHud = 1,
    FailedReturnHud = 2,
};

struct FixedWaitCallbacks {
    // 返回 0=正常，1=断线重连恢复，-1=致命错误或停止（已填写 out_reason/out_error_code/out_message）。
    std::function<int(const ImageView&, bool /*require_visual_hint*/,
                      FishingStopReason& /*out_reason*/,
                      std::string& /*out_error_code*/,
                      std::string& /*out_message*/)> check_network;
    // 返回 std::nullopt 表示补食完成可继续，否则返回对应停机原因。
    std::function<std::optional<FishingStopReason>(bool /*force*/, const ImageView& /*ref*/)> try_eat;
    // 空闲边界（Startup / PatrolGap）尝试领足迹。
    std::function<FixedWaitFootprintsStatus(const ImageView&, bool /*is_startup*/)> claim_footprints;
    // 首次抛竿前准备（持竿/清备忘录）；返回 true 表示触发了界面操作需重抓帧。
    std::function<bool(const ImageView&)> prepare_before_first_cast;
};

struct FixedWaitFishState {
    double last_call_check_t = -1e9;
    double last_fp_poll_t = -1e9;
    bool startup_fp_checked = false;
    bool warned_missing_model = false;
    bool first_cast_prepared = false;
};

enum class FixedWaitStatus {
    Found = 0,
    AlreadyCast = 1,
    Stopped = 2,
    CustomDurationReached = 3,
    BagFullOrToolBroken = 4,
    OutOfStaminaNoFood = 5,
    EatCircuitBroken = 6,
    NetworkFatal = 7,
    CaptureFailed = 8,
};

struct FixedWaitFishResult {
    FixedWaitStatus status = FixedWaitStatus::Stopped;
    FixedWaterScene scene{};
    TrackedFish target_track{};
    std::optional<std::pair<double, double>> init_vel;
    Image confirm_frame;
    double confirm_t_s = 0.0;
    int visible_shadow_count = 0;
    int poll_iterations = 0;
    std::string message;
    std::string error_code;
};

FixedWaitFishResult wait_for_fish_shadow(TaskContext& ctx,
                                         const FixedFishingConfig& cfg,
                                         VirtualJoystick& stick,
                                         FixedWaterAnchor& anchor,
                                         FishShadowTracker& tracker,
                                         const std::vector<FixedAvoidSpot>& avoid_spots,
                                         bool use_custom_stop,
                                         double custom_deadline_s,
                                         FixedWaitFishState& state,
                                         const FixedWaitCallbacks& cbs);

} // namespace petit
