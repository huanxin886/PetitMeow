#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/tasks_v2.hpp"

namespace petit {

// 对齐上游 #578：连续 3 帧终点确认才声明真死路停步，防止单/双帧弯角抖动误判终点。
inline constexpr int kPondDeadEndConfirmTicks = 3;
// 对齐上游 #547：模糊月卡/季卡遮挡连续 3 帧触发安全恢复（<= kMaxLostFrames，抢在丢线熔断前介入）。
inline constexpr int kPondBlurredRodOccludedTicks = 3;

struct PondFishingConfig {
    PatrolFishingConfig fishing{};
    std::string route_material = "white_line";
    std::string patrol_source = "white_line"; // #707/#727 巡逻路线来源："white_line"(默认) / "water_edge"(贴岸水缘)
    bool water_edge_fallback = true;          // 贴岸路线丢失时允许按配置回退白线并写日志
    std::string line_model = "v7";           // #734 内陆白线分割模型："v7"(4 类多光照 480x288 默认) / "v6"(4 类 480x288) / "v4"(3 类轻量经典 320x192)
    std::string custom_hsv;
    bool enable_sprint = false;              // #507 鱼塘巡逻直道可选自动疾跑（默认关闭，保护小路防冲出岸线）
    bool auto_lock_pitch = true;             // 开局与钓完鱼返回主世界后自动压至俯视角，防止 3/4 视角导致白线与鱼影失真
    int sunrise = 420;                       // UTC+8 日出分钟（默认 07:00）
    int sunset = 960;                        // UTC+8 日落分钟（默认 16:00）
    std::int64_t now_epoch_sec_override = 0; // 仅离线单测注入，0 使用系统当前时间
    std::string error;

    static PondFishingConfig from_json(std::string_view json);
};

std::string normalize_inland_line_model(std::string_view raw);

PatrolFishingResult run_pond_fishing(TaskContext& ctx, const PondFishingConfig& cfg);

namespace detail {

// 内陆鱼塘单帧场景分割：优先使用 4 类 inland_seg.onnx（同帧输出白线+水域+耕土），未加载或水域不足时回退 segment_river_water。
struct PondSceneSegment {
    Image white_line_mask;      // 原图尺寸白线掩膜（模型未就绪时为空）
    Image soil_mask;            // 原图尺寸耕种土路掩膜（4 类模型产出，3 类/纯 CV 时为空）
    RiverSegmentResult water;   // 统一水域结果（mask_small 为 320x180）
    Image hud_valid;
    Size size{};
    bool from_onnx = false;
    int water_px = 0;           // 原图尺度有效水域像素数
    int soil_px = 0;            // 原图尺度耕种土路非零像素数
};

PondSceneSegment segment_pond_scene(const ImageView& frame,
                                    const CoordMapper& mapper,
                                    const InlandSegmenterAI* inland_seg = nullptr,
                                    bool allow_onnx = true);

// #578 侧方靠鱼纯横移策略：横向接近即可够到岸边时不提前前移，避免底部/侧方鱼影滑出视野。
struct PondShoreApproach {
    bool left = false;
    bool right = false;
    bool forward = false;
    bool backward = false;
    double move_angle = 0.0; // 屏幕弧度，+Y 向下
};

PondShoreApproach choose_pond_shore_approach(Point feet, Point fish, double scale = 1.0) noexcept;

// #578 拐弯单调转向锁（带累计偏航预算 _pivot_cum_dx）：
// 仅在对称 80-90° 水平线且预算未耗尽（cum_dx < 700, ticks <= 5）时防左右震荡；
// 超出预算或 Z 字弯 / 过冲（|bearing| < 75°）立即解锁换向，杜绝 180° 过度自转。
struct PondPivotLockState {
    int lock_sign = 0;    // -1 左，+1 右，0 未锁
    int lock_ticks = 0;
    double cum_dx = 0.0;

    void reset() noexcept {
        lock_sign = 0;
        lock_ticks = 0;
        cum_dx = 0.0;
    }

    // 回正阈值放宽至 38°（对齐 #578）。
    void maybe_unlock_aligned(double bearing_deg) noexcept {
        if (std::abs(bearing_deg) <= 38.0) {
            reset();
        }
    }

    double resolve_yaw_dx(double bearing_deg, double raw_yaw_dx) noexcept;
};

// #547 模糊月卡/季卡遮挡判定：工具栏尚在模糊背景可见（is_idle_hud）但右下钓竿图标消失（!is_rod_equipped）。
bool is_blurred_rod_occluded(IHudProbe& hud, const ImageView& frame, const CoordMapper& mapper);

struct PondPopupGuardState {
    int consecutive_skip_ticks = 0;
    int dialogue_recovery_failures = 0;
    int blurred_rod_occluded_streak = 0;
    double next_blurred_recovery_at = -1e9;
    int hidden_hud_miss_streak = 0;
    bool hidden_hud_diag_logged = false;
    double last_call_check_s = -1e9;
    double next_popup_check_at = -1e9;

    void reset_after_overlay() noexcept {
        consecutive_skip_ticks = 0;
        dialogue_recovery_failures = 0;
        blurred_rod_occluded_streak = 0;
        hidden_hud_miss_streak = 0;
        hidden_hud_diag_logged = false;
    }
};

enum class PondPopupGuardOutcome {
    Ok,
    Continue,
    OverlayBlocked,
    Stopped,
};

// #547 鱼塘巡逻遮挡/月卡/季卡/模糊弹窗统一安全恢复（纯触控移动端实现，零键盘 M/Esc 依赖）。
// out_rod_equipped 非空时透出本帧在 allow_blurred_rod_hint 分支已探测的持竿结果，避免主循环同帧重复调用。
PondPopupGuardOutcome guard_pond_patrol_overlay(TaskContext& ctx,
                                                VirtualJoystick& stick,
                                                const ImageView& frame,
                                                PondPopupGuardState& state,
                                                bool allow_blurred_rod_hint = true,
                                                std::optional<bool>* out_rod_equipped = nullptr);

// 单岸跨越校验：从脚下到目标点仅允许进入水面一次（拒绝水->陆->水），且首段入水前陆地跨度
// land_span_px_720 > 180.0 时判半岛隔离拒绝跨塘抛竿。
bool pond_has_single_shore(const ImageView& water, Size frame, Point feet, Point target, double scale);

// 结合 water_mask 质心与目标方位，估算瞄准取消/失线后朝向水线靠岸的重定朝向提示（屏幕弧度，+Y 向下）。
std::optional<double> infer_pond_cancel_hint(const ImageView& water_mask,
                                             Size frame,
                                             Point feet,
                                             std::optional<Point> target = std::nullopt);

// 水上真实红白浮漂 4 正交边围水联合校验：
// 56px 环水 >= 0.52、上下左右 4 正交扇区均 >= 0.22、48x48 白色浮帽 >= 40 px (S<=70 && V>=155)、
// 面积 area_720 in [35, 380]、剔除角色 78px 半径。
std::vector<Point> find_inland_red_white_bobber(const ImageView& frame,
                                                const ImageView& water_mask,
                                                const CoordMapper& mapper,
                                                Point feet,
                                                std::optional<Point> landing_hint = std::nullopt,
                                                double search_radius_720 = 0.0);

// 双帧无歧义同品质鱼影匹配。
std::optional<FishShadow> match_pond_fish(const FishShadow& target,
                                          const std::vector<FishShadow>& candidates,
                                          double radius);

bool active_pond_float(TaskContext& ctx, const ImageView& frame, Point expected);

enum class PondReelOutcome { Caught, Miss, Stamina, Stopped, CaptureFailed };
PondReelOutcome reel_pond_cast(TaskContext& ctx,
                               const PatrolFishingConfig& cfg,
                               IlluminantCache& illuminant,
                               PatrolFishingResult& result,
                               double& last_call_check_s,
                               double deadline,
                               Point bobber,
                               bool gold,
                               const std::string& session_id,
                               double session_start_s,
                               int& escaped,
                               int& timeouts,
                               bool already_bitten = false);

} // namespace detail
} // namespace petit
