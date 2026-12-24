#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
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
    Image water_mask_small;              // 320x180 单通道水域掩膜
    Image pier_mask_small;               // Ocean 栈桥排斥掩膜
    Image non_fish_exclusion_mask_small; // Ocean 320x180 浅滩/沙滩/码头硬排斥掩膜（含无 beach_seg 暖沙兜底）
    Image route_exclusion_mask;          // Inland 白线排斥掩膜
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
    int last_recovery_dir = 0; // 上次丢水探寻找回水面的水平方向（+1=向右，-1=向左，0=未记录）
};

FixedWaterAnchor build_fixed_water_anchor(const FixedWaterScene& scene) noexcept;

struct FixedSpotDetection {
    FixedWaterScene scene{};
    std::vector<FishShadow> shadows;
    bool missing_fish_model_fallback = false;
    bool reused_seg_cache = false;
};

// 定点钓鱼静止机位水域分割缓存（默认值 18s 周期自动刷新；弹窗/转镜/回正/切场景/帧差超阈值时立即失效）。
inline constexpr double kFixedWaitSegCacheTtlS = 18.0;
struct FixedWaitSegCache {
    static constexpr int kThumbW = 32;
    static constexpr int kThumbH = 18;
    static constexpr double kDefaultMaxThumbMad = 14.0;

    FixedWaterScene scene{};
    CoastalSegResult coastal_raw{};
    bool has_coastal_raw = false;
    bool valid = false;
    double cached_at_s = -1e9;
    int cached_w = 0;
    int cached_h = 0;
    bool has_thumb = false;
    std::array<std::uint8_t, static_cast<std::size_t>(kThumbW * kThumbH)> thumb_luma{};

    static bool sample_thumb_luma(const ImageView& frame_bgr,
                                  std::array<std::uint8_t, static_cast<std::size_t>(kThumbW * kThumbH)>& out) noexcept {
        if (frame_bgr.empty() || frame_bgr.channels() < 3 || frame_bgr.width() <= 0 || frame_bgr.height() <= 0) {
            return false;
        }
        const int fw = frame_bgr.width();
        const int fh = frame_bgr.height();
        const int ch = frame_bgr.channels();
        for (int ty = 0; ty < kThumbH; ++ty) {
            const int sy = std::clamp((ty * 2 + 1) * fh / (kThumbH * 2), 0, fh - 1);
            const std::uint8_t* row = frame_bgr.row(sy);
            for (int tx = 0; tx < kThumbW; ++tx) {
                const int sx = std::clamp((tx * 2 + 1) * fw / (kThumbW * 2), 0, fw - 1);
                const std::uint8_t* p = row + sx * ch;
                const int luma = (p[0] * 29 + p[1] * 150 + p[2] * 77) >> 8;
                out[static_cast<std::size_t>(ty * kThumbW + tx)] = static_cast<std::uint8_t>(luma);
            }
        }
        return true;
    }

    void invalidate() noexcept {
        scene = {};
        coastal_raw = {};
        has_coastal_raw = false;
        valid = false;
        cached_at_s = -1e9;
        cached_w = 0;
        cached_h = 0;
        has_thumb = false;
    }

    [[nodiscard]] bool thumb_matches(const ImageView& frame_bgr,
                                     double max_mad = kDefaultMaxThumbMad) const noexcept {
        if (!has_thumb || frame_bgr.empty() || frame_bgr.channels() < 3) {
            return true;
        }
        std::array<std::uint8_t, static_cast<std::size_t>(kThumbW * kThumbH)> cur{};
        if (!sample_thumb_luma(frame_bgr, cur)) {
            return false;
        }
        std::uint64_t sum_abs = 0u;
        for (std::size_t i = 0; i < cur.size(); ++i) {
            const int d = static_cast<int>(cur[i]) - static_cast<int>(thumb_luma[i]);
            sum_abs += static_cast<std::uint64_t>(d < 0 ? -d : d);
        }
        const double mad = static_cast<double>(sum_abs) / static_cast<double>(cur.size());
        return mad <= max_mad;
    }

    [[nodiscard]] bool usable(double now_s, int w, int h,
                              FixedWaterKind expected_kind = FixedWaterKind::Unknown,
                              const ImageView& frame_bgr = {},
                              double ttl_s = kFixedWaitSegCacheTtlS) const noexcept {
        if (!valid || scene.kind == FixedWaterKind::Unknown || scene.water_mask_small.empty()) {
            return false;
        }
        if (cached_w != w || cached_h != h) return false;
        if (expected_kind != FixedWaterKind::Unknown && scene.kind != expected_kind) return false;
        const double age_s = now_s - cached_at_s;
        if (!(age_s >= 0.0 && age_s < ttl_s)) return false;
        return thumb_matches(frame_bgr);
    }

    void store(double now_s, int w, int h, const FixedWaterScene& s,
               const CoastalSegResult* raw_coastal = nullptr,
               const ImageView& frame_bgr = {}) {
        scene = s;
        if (raw_coastal != nullptr && !raw_coastal->ocean_mask.empty()) {
            coastal_raw = *raw_coastal;
            has_coastal_raw = true;
        } else {
            coastal_raw = {};
            has_coastal_raw = false;
        }
        valid = true;
        cached_at_s = now_s;
        cached_w = w;
        cached_h = h;
        has_thumb = sample_thumb_luma(frame_bgr, thumb_luma);
    }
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
// 传入仍有效的 cached_scene/cached_coastal_seg 时跳过重分割，仅跑鱼影检测。
FixedSpotDetection detect_fixed_spot_scene_and_fish(const TaskContext& ctx,
                                                    const ImageView& frame_bgr,
                                                    bool use_onnx,
                                                    std::string_view target_quality,
                                                    FixedWaterKind preferred_kind = FixedWaterKind::Unknown,
                                                    bool confirming = false,
                                                    const FixedWaterScene* cached_scene = nullptr,
                                                    const CoastalSegResult* cached_coastal_seg = nullptr,
                                                    CoastalSegResult* out_coastal_seg = nullptr);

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

// 金鱼优先 + 定点正前可抛扇区（d ∈ [173, 510] px@720, |bearing| <= 55°）亲和度择优选鱼；
// 硬拦截角色背后（dy_up <= 0）与超 ±max_fish_bearing_deg（默认 ±65°）极端侧方鱼影，防止侧抛持续扭歪 3D 躯干。
std::optional<TrackedFish> select_fixed_spot_target_fish(const FishShadowTracker& tracker,
                                                         Point player_pt,
                                                         std::string_view target_quality,
                                                         double scale,
                                                         bool require_confirmed,
                                                         bool include_high_conf_first_frame,
                                                         const std::vector<FixedAvoidSpot>& avoid_spots = {},
                                                         double now_s = 0.0,
                                                         double max_fish_bearing_deg = 65.0);

// 发出缺失 fish_det.onnx 时的明确告警文案（绝不静默假装有鱼盲抛）。
void emit_fixed_missing_fish_model_warning(TaskContext& ctx);

// ---- 镜头对齐、钓后水面回正与受控原地躯干朝向对齐 ----

// 定点钓鱼专用的纯镜头偏航对齐：只调用 drag_camera(..., resume_move=false)，严禁调用 step_move / push。
void center_camera_yaw_only(TaskContext& ctx,
                            VirtualJoystick& stick,
                            FishShadow& target,
                            const std::function<std::vector<FishShadow>(const ImageView&)>& detect_fn,
                            double& io_total_cam_dx,
                            double max_total_cam_dx = 260.0,
                            int max_iters = 2,
                            CastStrategy cast_strategy = CastStrategy::V040Adaptive);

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
// - 锁定同源水域锚点分割器，单步限幅 |dx|<=160, |dy|<=95 且最小有效步长 >=28px 克服 touchSlop；
// - 含总行程上限、分级有界扇区探寻（覆盖 ±340px≈±73° + 方向记忆）与连续 >=2 步静态早停保护；退出保证释放相机触点。
FixedRecenterResult recenter_camera_on_water(TaskContext& ctx,
                                             VirtualJoystick& stick,
                                             FixedWaterAnchor& anchor,
                                             double aim_cam_dx_720,
                                             bool use_onnx,
                                             double tol_norm = 0.045,
                                             const Image* initial_frame = nullptr);

// 触发受控原地轻拨对齐 3D 躯干的水平回正偏航门槛（720p px）。
inline constexpr double kFixedBodyAlignLargeYawDx720 = 65.0;

struct FixedBodyAlignState {
    double last_align_t_s = -1e9;
    int last_align_cast_epoch = -1;
    int aligns_in_current_epoch = 0;
};

struct FixedBodyAlignResult {
    bool triggered = false;
    bool skipped_cooldown = false;
    bool skipped_unsafe_water = false;
    double duration_s = 0.0;
    double magnitude = 0.0;
};

// 当镜头已由 recenter_camera_on_water 确认对准水面正前方且本轮存在躯干偏斜诱因时，
// 执行一次极短低幅左摇杆向前微拨（0.06s / 0.35）将角色 3D 躯干扭回面向水面；
// 内置水面安全门控、时间冷却与单竿配额，严防空转反复前走落水。
FixedBodyAlignResult align_fixed_spot_body_to_camera(TaskContext& ctx,
                                                     VirtualJoystick& stick,
                                                     const FixedRecenterResult& recenter,
                                                     const FixedWaterAnchor& anchor,
                                                     bool trigger_reason_met,
                                                     int cast_epoch,
                                                     FixedBodyAlignState& state);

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
