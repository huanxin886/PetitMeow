#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/services/dialogue_service.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/task_recovery.hpp"
#include "petit/tasks_v2.hpp"

namespace petit {

// 对齐上游 #578：连续 3 帧终点确认才声明真死路停步，防止单/双帧弯角抖动误判终点。
inline constexpr int kPondDeadEndConfirmTicks = 3;
// 对齐上游 #547：模糊月卡/季卡遮挡连续 3 帧触发安全恢复（<= kMaxLostFrames，抢在丢线熔断前介入）。
inline constexpr int kPondBlurredRodOccludedTicks = 3;

// 白线/鱼塘可热重载调优配置：统一由 TaskProfile (fishing.json) 分层热更驱动，
// 支持通过 MCP param_override 内联覆写；仅 Android Debug 构建保留本地 debug/pond_tuning.json 调试兜底。
struct PondTuningConfig {
    // 1. 热重载控制
    std::string tuning_file;               // Release 默认走 TaskProfile 单轨热更；仅 Debug 构建或显式路径读盘
    double hot_reload_interval_s = 1.0;    // 运行中 mtime 轮询热重载间隔（秒）

    // 2. 持续水体算法找鱼与刹停
    bool water_watch_enabled = true;
    int water_watch_slice_ms = 30;         // 巡航切片内水体抓帧间隔（ms）
    double water_watch_min_score = 36.0;   // 非金鱼影最低水体差分评分（兼顾游动真鱼与抗弱水纹误刹）
    double water_watch_false_brake_cooldown_s = 0.45;
    double water_watch_confirm_fail_cooldown_s = 0.40;
    bool water_watch_during_guide_back = true;
    bool allow_fish_during_turn = true;    // 弯道/回线时是否允许找鱼

    // 3. 候选鱼影排序与可达包络（白线 V037FastPrecise 对齐真实鱼竿抛距，不再漏掉近中岸与上半池真鱼）
    bool prefer_closest_fish = true;       // 优先锁定距脚底最近的可达鱼影
    bool skip_confirm_when_still = true;   // 静止态且全量检鱼高分命中时复用当前分割直锁（省 ~0.85s + 消 confirm_failed）
    bool direct_turn_to_fish_on_sight = true; // 见鱼直接低幅值转向面水并开钓（消除停下不转身原地 confirm_failed）
    double confirm_min_score = 40.0;       // 直锁最低鱼影分（实测过滤 21–35 分低置信虚影，保住真鱼高命中）
    double confirm_match_radius_720 = 200.0; // 复核跨帧匹配半径（720p px，防游动/刹停偏移误拒）
    double turn_to_fish_mag = 0.42;        // 见鱼原地转向面水左摇杆幅值（只转身少前冲，防脱线回线）
    int corner_red_sidestep_ms = 280;      // 红球卡角时沿白线切线侧移脱角时长（ms，0 禁用）
    double wl_min_fish_cy_720 = 220.0;     // 白线高吞吐模式最小 720p Y（过滤对岸墙根不可达远影）
    double wl_max_fish_cy_720 = 545.0;     // 白线高吞吐模式最大 720p Y（过滤底部近脚限幅/遮挡区）
    double wl_max_fish_dist_720 = 425.0;   // 白线高吞吐模式最大 720p 脚距（对齐全屏拖拽高命中包络）
    double confirm_settle_moving_s = 0.05;
    double confirm_settle_still_s = 0.03;

    // 4. 巡逻步长、尖角恢复与视角链式衔接
    int post_move_lost_recoveries = 6;
    bool skip_pitch_after_catch_if_fish = true;
    int post_fish_pitch_passes = 0;        // 钓获后压俯视角次数（0~3；实机验证 0 提速连钓）
    double cruise_step_s = 0.16;           // >0 时覆写直道巡航步长（秒；0.16s 实测零失线与防弯角红球过冲最优）

    // 5. 等咬超时与收竿结算
    double wl_fast_bite_timeout_s = 9.0;   // 白线+V037FastPrecise 默认 20s 时的实机加速等咬超时
    double wl_knock_silence_s = 6.8;       // 白线高吞吐无碰钩静默提前收竿阈值（秒；6.8s 覆盖实测 6.0~6.6s 慢鱼首碰/静默咬钩且仍早于 9s 止损）
    bool fast_bite = false;                // #1068 鱼塘可选快速咬钩识别（保持默认关闭对齐既有默认契约）
    bool allow_visual_toast_catch_fallback = true; // OCR 漏检鱼名但无红线/断线且实证左栏弹出时按钓获结算
    double post_reel_wait_s = 0.15;        // 收线后 OCR/视觉补等上限（秒；配合异步渔获结算零卡顿连钓）

    // 6. 跑步模式（只巡逻不钓鱼，专用于纯左/右锁水、强转镜与单向前进多圈验证）
    bool running_mode = false;
    int running_mode_target_laps = 0;      // >0 时按累计转角每 360° 计 1 圈，跑满后自动汇总停机

    // 7. 单次任务/MCP 内联 JSON 原文（仅用于保证 profile < legacy_file < inline 覆写优先级）。
    bool has_inline_override = false;
    std::string inline_override_json;
};

struct PondFishingConfig {
    PatrolFishingConfig fishing{};
    PondTuningConfig tuning{};
    std::string nav_mode = "white_line";      // "white_line"（默认白线/地砖）| "map_patrol"（地图寻路巡逻）
    bool map_nav_to_start = false;            // 启用地图寻路到开始点（到点看到白线自动走上并停用地图寻路）
    bool init_start_point = false;            // 初始化导航点（标定当前位置为鱼塘开始点后自动关闭）
    std::string map_checkpoint_density = "medium"; // 寻路检查点密度（"low" | "medium" | "high"）
    double map_nav_timeout_s = 90.0;               // 地图寻路前往开始点超时（秒，[15, 600]）
    std::string island_id;
    std::string route_material = "white_line";
    std::string patrol_source = "white_line"; // #707/#727/#885/#890/#905 巡逻路线来源："white_line"(默认) / "white_line_legacy"(旧版白线) / "water_edge"(贴岸水缘) / "inner_bank"(分段环塘内岸)
    bool water_edge_fallback = true;          // 贴岸路线丢失时允许按配置回退白线并写日志（连续 3 次丢岸自动回退，岸线恢复自动切回）
    bool trial_cast_mode = false;             // #793 七格鱼塘试投模式（默认关闭）
    std::string line_model = "v7";           // #734 内陆白线分割模型："v7"(4 类多光照 480x288 默认) / "cv"(纯视觉无 ONNX)
    bool nn_white_line_fast_path = false;    // 低配防卡顿选项：true 时白线直道优先纯神经掩膜直通，false 默认走完整 CV+NN 融合保稳
    std::string custom_hsv;
    bool enable_sprint = true;               // #507 鱼塘巡逻直道自动疾跑（默认开启，配合弯前自动降速与 ±28° 直道航向门控防冲出岸线）
    bool auto_lock_pitch = true;             // 开局与钓完鱼返回主世界后自动压至俯视角，防止 3/4 视角导致白线与鱼影失真
    bool no_catch_notify = true;             // 5 分钟无渔获提醒通知开关（默认开启，直通 NoCatchAlertTracker）
    bool auto_accept_visit = false;          // #1518 鱼塘巡逻安全时机自动通过白名单好友的拜访星球申请（默认关闭，纯触控）
    std::string visit_whitelist;             // #1518 拜访申请白名单完整好友昵称（仅以全角「；」或半角「;」分隔）
    int sunrise = 420;                       // UTC+8 日出分钟（默认 07:00）
    int sunset = 960;                        // UTC+8 日落分钟（默认 16:00）
    std::int64_t now_epoch_sec_override = 0; // 仅离线单测注入，0 使用系统当前时间
    std::string error;

    static PondFishingConfig from_json(std::string_view json);
};

std::string normalize_inland_line_model(std::string_view raw);

PatrolFishingResult run_pond_fishing(TaskContext& ctx, const PondFishingConfig& cfg);

struct PondNavProfile;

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

// 过滤水域掩膜中被误判为水体的亮青色发光圆点瓷砖广场（"蓝灯"地砖），保留真实早/白/昏/夜池塘水体。
// 返回被剔除的 small-mask 像素数，并同步更新 water_px（原图尺度近似像素数）。
int filter_decorative_tiled_water_mask(const ImageView& frame,
                                       Image& water_mask_small,
                                       int& water_px);

// #578 侧方靠鱼纯横移策略：横向接近即可够到岸边时不提前前移，避免底部/侧方鱼影滑出视野。
struct PondShoreApproach {
    bool left = false;
    bool right = false;
    bool forward = false;
    bool backward = false;
    double move_angle = 0.0; // 屏幕弧度，+Y 向下
};

PondShoreApproach choose_pond_shore_approach(Point feet, Point fish, double scale = 1.0) noexcept;

// #900 鱼塘贴岸早退前轻点朝水面转身常数与决策计划：
// 当角色已贴近水边（init_shore_dist <= 95px）或无水掩膜但已近鱼（<= 260px）触发 0 步靠岸早退，
// 且目标方位含 left/right/backward 时，轻点 0.10s 朝水面转身再开抛；目标在正前方时 0 按键直接抛竿。
inline constexpr double kShoreAlreadyAtEdgePx720 = 95.0;
inline constexpr double kShoreFaceTurnPulseS = 0.10;
inline constexpr double kShoreApproachCloseFishPx720 = 260.0;

struct PondShoreFaceTurnPlan {
    PondShoreApproach approach{};
    std::optional<double> init_shore_dist_px_720;
    bool already_at_edge = false;
    bool already_close_no_mask = false;
    bool needs_face_turn = false;
    double turn_pulse_s = 0.0;
    double turn_angle = 0.0;
};

PondShoreFaceTurnPlan plan_pond_shore_face_turn(Point feet,
                                                Point fish,
                                                const ImageView& water_mask,
                                                Size frame_size,
                                                double scale = 1.0) noexcept;

// Run 88：抛竿前 / 红球早停后的贴岸靠水步进计划。
// 白线巡逻常沿距水岸 70-145px 的内陆砖道行走，直接举竿会被游戏判为内陆禁抛（起手红球）；
// 基于水体掩膜多射线量取脚底距最近水缘距离，超过 trigger_px_720 时先垂直迈步贴上临水石坎。
struct PondPreCastShoreApproachPlan {
    std::optional<double> shore_dist_px_720;
    bool needs_step = false;
    double step_angle = 0.0;
    double step_mag = 0.74;
    double step_dur_s = 0.0;
};

PondPreCastShoreApproachPlan plan_pond_pre_cast_shore_approach(
    Point feet,
    Point fish,
    const ImageView& water_mask,
    Size frame_size,
    double scale = 1.0,
    std::optional<double> water_normal_ang = std::nullopt,
    double trigger_px_720 = 58.0,
    double target_px_720 = 36.0) noexcept;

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

    // 回正解锁：默认 38°（兼容旧单测与 white_line_legacy），#896 标准白线传入 20°。
    void maybe_unlock_aligned(double bearing_deg, double unlock_deg = 38.0) noexcept {
        if (std::abs(bearing_deg) <= unlock_deg) {
            reset();
        }
    }

    double resolve_yaw_dx(double bearing_deg, double raw_yaw_dx) noexcept;
};

// #547 模糊月卡/季卡遮挡判定：工具栏尚在模糊背景可见（is_idle_hud）但右下钓竿图标消失（!is_rod_equipped）。
bool is_blurred_rod_occluded(IHudProbe& hud, const ImageView& frame, const CoordMapper& mapper);

// #1518 拜访星球申请纯触控双帧确认与防重锁存常量/状态。
inline constexpr double kPondVisitRequestCheckIntervalS = 1.0;
inline constexpr double kPondVisitRequestConfirmWindowS = 3.0;
inline constexpr double kPondVisitRequestClickCooldownS = 1.5;
inline constexpr double kPondVisitRequestPostClickDelayS = 0.45;
inline constexpr double kPondVisitRequestOcrMinScore = 0.85;

struct PondVisitRequestState {
    double last_check_at_s = -1e9;
    std::string pending_nickname;
    double seen_at_s = -1e9;
    double last_click_at_s = -1e9;
    std::string clicked_nickname;
};

enum class PondVisitRequestStatus {
    None,
    Ignored,
    Pending,
    Latched,
    Clicked,
    Stopped,
};

// #1518 识别并规范化拜访申请胶囊中的好友昵称（置信度不足或为空返回空串，严禁输出明文昵称到日志）。
std::string read_pond_visit_request_nickname(TaskContext& ctx,
                                             const ImageView& frame,
                                             const VisitRequestHit& hit);

// #1518 在非瞄准/非收线的安全抓帧时机检测并纯触控同意白名单好友的拜访星球申请。
PondVisitRequestStatus handle_pond_visit_request(
    TaskContext& ctx,
    const ImageView& frame,
    PondVisitRequestState& state,
    bool auto_accept_visit,
    std::string_view visit_whitelist,
    const std::function<void()>& before_click = {},
    std::optional<double> now_override_s = std::nullopt);

struct PondPopupGuardState {
    int consecutive_skip_ticks = 0;
    int dialogue_recovery_failures = 0;
    int blurred_rod_occluded_streak = 0;
    double next_blurred_recovery_at = -1e9;
    int hidden_hud_miss_streak = 0;
    int game_restart_splash_streak = 0;
    bool hidden_hud_diag_logged = false;
    double last_call_check_s = -1e9;
    double next_popup_check_at = -1e9;
    std::uint64_t frame_seq = 0;
    PondVisitRequestState visit_request{};
    PhotoModeDismissBudget photo_mode_budget{};
    services::OverlayGuard fallback_overlay_guard{};
    services::DialogueService fallback_dialogue_service{};

    void reset_after_overlay() noexcept {
        consecutive_skip_ticks = 0;
        dialogue_recovery_failures = 0;
        blurred_rod_occluded_streak = 0;
        hidden_hud_miss_streak = 0;
        game_restart_splash_streak = 0;
        hidden_hud_diag_logged = false;
    }
};

enum class PondPopupGuardOutcome {
    Ok,
    Continue,
    OverlayBlocked,
    GameRestarted,
    Stopped,
};

// #547 / #1518 / #1630 鱼塘巡逻遮挡/拜访申请/月卡/模糊弹窗统一安全恢复（纯触控移动端实现，零键盘依赖）。
// out_rod_equipped 非空时透出本帧在 allow_blurred_rod_hint 分支已探测的持竿结果，避免主循环同帧重复调用；
// overlay_guard / dialogue_service 应传入会话级实例，未传时自动复用 state 内置跨帧实例。
PondPopupGuardOutcome guard_pond_patrol_overlay(TaskContext& ctx,
                                                VirtualJoystick& stick,
                                                const ImageView& frame,
                                                PondPopupGuardState& state,
                                                bool allow_blurred_rod_hint = true,
                                                std::optional<bool>* out_rod_equipped = nullptr,
                                                services::OverlayGuard* overlay_guard = nullptr,
                                                services::DialogueService* dialogue_service = nullptr,
                                                bool auto_accept_visit = false,
                                                std::string_view visit_whitelist = {},
                                                bool jump_recovering_grace = false);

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
                                                double search_radius_720 = 0.0,
                                                const PondNavProfile* nav_profile = nullptr);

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
                               bool already_bitten = false,
                               bool allow_visual_toast_fallback = false,
                               double max_post_wait_s = 1.20,
                               bool fast_bite = false,
                               const ImageView& pre_calm_button_baseline = {},
                               std::function<bool(const ImageView&)> passive_frame_poll = {},
                               double knock_silence_timeout_s = 0.0,
                               NetworkReconnectGuard* net_guard = nullptr);

} // namespace detail
} // namespace petit
