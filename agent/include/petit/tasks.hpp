#pragma once

#include <array>
#include <atomic>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/cast_strategy.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/clock.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/fishing_audio.hpp"
#include "petit/food_vision.hpp"
#include "petit/footprints_scheduler.hpp"
#include "petit/frame_stamp.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/radiant_screenshot.hpp"
#include "petit/redline_detector.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/touch_guard.hpp"
#include "petit/types.hpp"

namespace petit {

// 各任务活动阶段的基础节拍常量。
enum class ActivityPhase {
    Idle,
    Dialogue,
    WaitBite,
    Reel,
};

inline constexpr double kFpsIdle = 2.5;
inline constexpr double kFpsDialogue = 2.5;
inline constexpr double kFpsWaitBite = 18.0;
inline constexpr double kFpsReel = 26.0;
// WaitBite 30Hz Deadline 极速轮询步长（保留 kFpsWaitBite=18.0 兼容既有遥测/单测契约）。
inline constexpr double kWaitBiteFastPollS = 1.0 / 30.0;

inline constexpr double base_fps(ActivityPhase phase) {
    switch (phase) {
    case ActivityPhase::Idle: return kFpsIdle;
    case ActivityPhase::Dialogue: return kFpsDialogue;
    case ActivityPhase::WaitBite: return kFpsWaitBite;
    case ActivityPhase::Reel: return kFpsReel;
    }
    return kFpsIdle;
}

inline constexpr double base_frame_interval_s(ActivityPhase phase) {
    const double fps = base_fps(phase);
    return (fps > 0.0) ? (1.0 / fps) : 0.0;
}

struct StampedFrame {
    Image image;
    FrameStamp stamp;
};

// 纯接口解耦：便于生产环境对接 MaaAgentServer，离线单元测试注入确定性 Mock。
class IFrameSource {
public:
    virtual ~IFrameSource() = default;
    virtual Result<Image> capture() = 0;

    // 跨桥帧代次透传入口：旧实现默认回落为未知 FrameStamp，保证向后兼容。
    virtual Result<StampedFrame> capture_stamped() {
        auto img = capture();
        if (!img.ok()) {
            return Result<StampedFrame>::failure(img.error);
        }
        return Result<StampedFrame>::success(StampedFrame{std::move(img.value), FrameStamp::unknown()});
    }

    // 关键判断点（如等咬钩、收线确认）按新鲜度策略过滤超时旧帧/旧代次帧。
    virtual Result<StampedFrame> capture_fresh(
        std::int64_t now_monotonic_ns,
        const FrameFreshnessPolicy& policy) {
        auto stamped = capture_stamped();
        if (!stamped.ok()) return stamped;
        const auto verdict = evaluate_frame_freshness(stamped.value.stamp, now_monotonic_ns, policy);
        if (!verdict.accepted()) {
            return Result<StampedFrame>::failure(
                std::string("stale_frame:") + frame_freshness_name(verdict.status));
        }
        return stamped;
    }
};

class IOcrProvider {
public:
    virtual ~IOcrProvider() = default;
    virtual std::vector<OcrHit> recognize(const ImageView& frame, const Rect& roi) = 0;
    // 默认转发至传统 2 参接口，确保既有离线单测 Mock 与调用方零破坏；生产 MaaOcrProvider 覆写此方法透传 only_rec/model。
    virtual std::vector<OcrHit> recognize(const ImageView& frame,
                                          const Rect& roi,
                                          const OcrOptions& options) {
        (void)options;
        return recognize(frame, roi);
    }
};

class IInputTextProvider {
public:
    virtual ~IInputTextProvider() = default;
    virtual bool input_text(std::string_view text) = 0;
};

class IAppLauncher {
public:
    virtual ~IAppLauncher() = default;
    virtual bool start_app(std::string_view package_or_intent) = 0;
};

class FishDetector;
class AsyncCatchSettler;
struct VisionBundle;

// 可选 HUD 状态探针：移动端严禁使用 PC `tool_tab.png`，
// 默认由 `rod_action_icon.png` (CC >= 0.62) 判定持竿/空闲 HUD，单测亦可注入自定义探针。
class IHudProbe {
public:
    virtual ~IHudProbe() = default;
    virtual bool is_idle_hud(const ImageView& frame, const CoordMapper& mapper) = 0;
    virtual bool is_rod_equipped(const ImageView& frame, const CoordMapper& mapper) = 0;
};

class TemplateHudProbe : public IHudProbe {
public:
    static constexpr double kRodCcThreshold = 0.62;

    Result<bool> load_from_resolver(const ResourceResolver& resolver);
    void set_rod_action_template(const Image& img);
    bool has_rod_template() const { return !rod_gray_.empty(); }

    double rod_match_score(const ImageView& frame, const CoordMapper& mapper) const;
    bool is_idle_hud(const ImageView& frame, const CoordMapper& mapper) override;
    bool is_rod_equipped(const ImageView& frame, const CoordMapper& mapper) override;
    // 校验右侧工具轮外缘 16 射线是否呈均匀米白圆环，防止自然界浅黄石边/草地单侧擦亮误判为空闲 HUD。
    static bool is_tool_wheel_cream_rim_uniform(const std::array<int, 16>& rim_luma,
                                                const std::array<int, 16>& rim_sat) noexcept;
    // 校验右侧 tool_wheel 是否呈现空闲态实心米白圆钮（内亮低饱和、外圈明显更暗且中心含深色图标笔画）。
    static bool has_tool_wheel_cream_badge(const ImageView& frame, const CoordMapper& mapper);
    // 强正向活跃垂钓特征：仅采信咬钩黄环 / 长线收线轮盘，或「主钮弯竿 + 无工具轮米白圆环 + 冲刺/跳跃隐藏且非关闭X弹窗」，
    // 绝不回退无钓竿的顶角暖色弱兜底，供取消抛竿收尾与鱼塘巡航抢跑守门防反甩空竿。
    static bool is_positive_active_fishing_hud(const ImageView& frame, const CoordMapper& mapper) noexcept;
    // 活跃垂钓态特征：优先命中强正向特征，保留「顶角双图标可见但工具轮隐藏」兼容兜底供遮挡守卫/旧单测使用。
    static bool is_active_fishing_hud_signature(const ImageView& frame, const CoordMapper& mapper) noexcept;

private:
    Image rod_gray_;
    double rod_tpl_scale_ = 1.0;
};

// 停止归因上下文：区分用户主动停止与画面守护熔断/业务失败停止。
struct TaskStopAttribution {
    bool is_user_cancel = false;
    std::string stop_origin;
    std::string error_code;
    std::string reason;
};

struct TaskContext {
    IFrameSource* frames = nullptr;
    TouchGuard* touch = nullptr;
    IOcrProvider* ocr = nullptr;
    IClock* clock = nullptr;
    CoordMapper* mapper = nullptr;
    BiteDetector* bite = nullptr;
    FoodVision* food = nullptr;
    DialogueDetector* dialogue = nullptr;
    IHudProbe* hud_probe = nullptr;
    // v0.2 可选扩展依赖（默认 nullptr，保持既有单测零破坏）。
    IInputTextProvider* text_input = nullptr;
    IAppLauncher* app_launcher = nullptr;
    const FishDetector* fish_detector = nullptr;
    const ResourceResolver* resolver = nullptr;
    VisionBundle* vision = nullptr;
    const CoastalAiBundle* coastal_ai = nullptr;
    IKnockGate* knock_gate = nullptr;
    AsyncCatchSettler* async_catch_settler = nullptr;
    common::OperationTracer* tracer = nullptr;
    std::filesystem::path debug_root;
    std::function<void()> request_task_stop;
    std::function<bool()> is_stopping;
    std::function<bool()> is_stopping_fresh;
    std::function<std::optional<TaskStopAttribution>()> stop_attribution;
    std::function<void(std::string_view)> log;

    bool should_stop() const;
    // 绕过任何会话侧短暂缓存，实时复查停止标志（用于截帧取消、动作返回 false 与异常收口防误判失败）。
    bool recheck_stopped() const;
    void emit_log(std::string_view msg) const;
    common::ProtocolEmitter protocol_emitter() const {
        return common::ProtocolEmitter(log);
    }
    void emit_level_log(common::LogLevel level, std::string_view msg) const {
        if (!common::is_log_enabled(level)) {
            return;
        }
        const auto emitter = protocol_emitter();
        if (emitter.valid()) {
            emitter.emit_level_log(level, msg);
        }
    }
    void emit_metric(std::string_view json_payload) const {
        if (log) log(common::ProtocolEmitter::format_metric(json_payload));
    }
    void emit_metric_json(const JsonValue& payload) const {
        if (log) log(common::ProtocolEmitter::format_metric_json(payload));
    }
    void emit_shot(std::string_view payload) const {
        if (log) log(common::ProtocolEmitter::format_shot(payload));
    }
    void emit_gallery(std::string_view payload) const {
        if (log) log(common::ProtocolEmitter::format_gallery(payload));
    }
    void emit_config_ack(std::string_view json_payload) const {
        if (log) log(common::ProtocolEmitter::format_config_ack(json_payload));
    }
    void emit_config_ack_json(const JsonValue& payload) const {
        if (log) log(common::ProtocolEmitter::format_config_ack_json(payload));
    }
    void emit_task_result(std::string_view json_payload) const {
        if (log) log(common::ProtocolEmitter::format_task_result(json_payload));
    }
    void emit_task_result_json(const JsonValue& payload) const {
        if (log) log(common::ProtocolEmitter::format_task_result_json(payload));
    }
    void emit_risk(std::string_view category, std::string_view detail = {}) const {
        if (log) log(common::ProtocolEmitter::format_risk(category, detail));
    }
    void post_stop() const {
        if (request_task_stop) {
            request_task_stop();
        }
    }
};

// 渔获名提取与统计汇总（UTF-8 安全）。
// min_cp_len 默认 2：OCR 常把图标边缘或滑入动画边缘切成单字（"虹" 0.96、
// "鱼" 0.99），单字不可能是完整鱼种名，当成名字用会让统计落到伪键上。
// 鱼种名归一：繁转简 + 实测 OCR 错字修正。不归一的话同一鱼种的不同
// OCR 变体会落成不同键，同一轮汇总里被拆成两条。
std::string normalize_fish_name(std::string_view raw);
std::optional<std::string> extract_catch_name(const std::vector<std::string>& texts,
                                              bool dialogue_only = false,
                                              std::size_t min_cp_len = 2);
// 带分数/位置的版本：直接拒掉低分碎片、整块 ROI 与贴左边框的单字碎片。
std::optional<std::string> extract_catch_name(const std::vector<OcrHit>& hits,
                                              const Rect& roi,
                                              bool dialogue_only = false);
std::string format_harvest_summary(const std::map<std::string, int>& counts, int total_catches);

// ---- PetitAutoEat ----

struct AutoEatConfig {
    int max_eat_attempts = kMaxEatAttempts; // 裁剪到 [1, 5]
    double settle_timeout_s = kEatSettleTimeoutS;
    double poll_interval_s = kEatPollIntervalS;
    double overeat_cooldown_s = kOvereatToastCooldownS;
    int food_bag_circuit_limit = FoodBagBackoff::kDefaultLimit; // 连续误开便携餐食包熔断上限，默认 3
    double slot_reappear_timeout_s = 1.2; // 移动端挥斧/挥工具短暂隐藏快捷食物槽时的最大等待显现时长
    // 仅伐木/采集等挥工具短暂隐藏快捷食物槽的场景允许超时后 0 点击暂缓；
    // 钓鱼等已明确检出低体力且快捷栏常驻的场景应设为 false，超时后仍按需点击食槽。
    bool defer_when_slot_hidden = true;
    // 快捷食物槽为空（NoFoodConfigured）时是否自动打开背包进入便携餐食包补充食物（默认关闭，由任务开关显式启用）。
    bool auto_refill_food_bag = false;

    static AutoEatConfig from_json(std::string_view json_text);
};

enum class EatOutcome {
    NotNeeded,
    AteRestored,
    OvereatDismissed,
    NoFoodConfigured,
    CircuitBroken, // 达到 max_eat_attempts 仍未恢复或连续误开便携餐食包触发熔断
    Stopped,
    CaptureFailed,
};

struct AutoEatResult {
    EatOutcome outcome = EatOutcome::NotNeeded;
    int attempts = 0;
    bool overeat_cancelled = false;
    bool food_bag_misopened = false;
    bool food_bag_circuit_broken = false;
    bool slot_hidden_deferred = false;
    std::string stop_reason_code; // 细分进食停止原因码（eat_*），成功时为空
    std::string message;
};

bool confirm_miracle_food_modal(TaskContext& ctx, const ImageView& initial_frame = {});
bool dismiss_overeat_confirm(TaskContext& ctx, const ImageView& initial_frame = {});
AutoEatResult run_auto_eat(TaskContext& ctx, const AutoEatConfig& cfg, bool force_attempt = false);

// ---- PetitAutoDialogue ----

struct AutoDialogueConfig {
    bool pause_on_choice = true;
    bool tap_while_typing = true;
    bool skip_npc_menu = true; // 自动选择选项时默认避开敏感/功能菜单黑名单（#224/#300）
    std::string choice_blacklist; // 自定义对话排除关键词（逗号/顿号/空格分隔）
    int max_steps = 400;
    double step_delay_s = 0.45;
    double clear_confirm_delay_s = 0.35;
    int clear_confirm_frames = 2;

    static AutoDialogueConfig from_json(std::string_view json_text);
};

enum class DialogueStopReason {
    Completed,
    PausedOnChoice,
    WaitingDotsLimit,
    MaxStepsReached,
    Stopped,
    CaptureFailed,
};

struct AutoDialogueResult {
    DialogueStopReason reason = DialogueStopReason::Completed;
    int taps = 0;
    int waiting_dots_polls = 0;
    std::string message;
};

AutoDialogueResult run_auto_dialogue(TaskContext& ctx, const AutoDialogueConfig& cfg);

// ---- PetitFixedFishing ----

struct FixedFishingConfig {
    int max_casts = 20;           // [1, 200]
    double cast_hold_s = 0.35;    // [0.08, 1.5]
    double bite_timeout_s = 20.0; // [8.0, 40.0] 抛钩等咬超时（黄钩咬钩图标出现前）
    double reel_timeout_s = 60.0; // [15.0, 120.0] 咬钩后拉鱼收线超时
    bool auto_eat = true;
    bool auto_refill_food_bag = false;
    bool auto_claim_footprints = true;
    FootprintsScheduleConfig footprints_schedule{};
    bool custom_stop = false;
    int custom_target_catches = 0;            // 0 = 不限
    double custom_max_duration_minutes = 0.0; // 0 = 不限
    bool ocr_catch_name = true;
    RadiantScreenshotConfig radiant_screenshot{};
    bool gentle_redline = true;
    bool use_knock_audio = true;
    bool auto_aim = false;            // 兼容 v0.1 单测直抛默认；from_json 按 #19 默认 true
    bool require_fish_shadow = false; // 结构体默认 false 兼容旧单测；from_json 随 auto_aim 默认 true
    bool recenter_water_after_catch = false; // 结构体默认 false 兼容旧单测；from_json 随 auto_aim 默认 true
    double wait_fish_poll_s = 0.25;   // [0.05, 2.0] 无鱼原地等待轮询周期
    double recenter_tol_norm = 0.045; // [0.02, 0.25] 钓后回正水面质心归一化容差（约水平 ±58px@720p）
    std::string target_quality = "all";
    bool use_onnx = true;
    CastStrategy cast_strategy = CastStrategy::V040Adaptive;
    int max_eat_attempts = kMaxEatAttempts;
    double initial_lift_hold_s = 1.10;
    double idle_confirm_min_s = 0.80;
    double cast_confirm_timeout_s = 2.2;
    double cast_confirm_poll_s = 0.04;
    double bite_cancel_grace_s = 1.8;

    static FixedFishingConfig from_json(std::string_view json_text);
};

enum class FishingStopReason {
    CompletedMaxCasts,
    CustomTargetCatchesReached,
    CustomDurationReached,
    InvalidCustomStop,
    BagFullOrToolBroken,
    RejectCastSpot,
    OutOfStaminaNoFood,
    EatCircuitBroken,
    Stopped,
    LoopLimitReached,
    CaptureFailed,
    NetworkFatal,
};

// 统一归类钓鱼停止原因的致命性与用户日志级别（OK/WARN/ERR），防止早停或非法配置误报为成功。
inline bool fishing_stop_reason_is_fatal(FishingStopReason reason) noexcept {
    return reason == FishingStopReason::CaptureFailed ||
           reason == FishingStopReason::InvalidCustomStop ||
           reason == FishingStopReason::NetworkFatal;
}

inline const char* fishing_stop_reason_log_level(FishingStopReason reason) noexcept {
    switch (reason) {
    case FishingStopReason::CompletedMaxCasts:
    case FishingStopReason::CustomTargetCatchesReached:
    case FishingStopReason::CustomDurationReached:
        return "OK";
    case FishingStopReason::CaptureFailed:
    case FishingStopReason::InvalidCustomStop:
    case FishingStopReason::NetworkFatal:
        return "ERR";
    case FishingStopReason::Stopped:
    case FishingStopReason::BagFullOrToolBroken:
    case FishingStopReason::RejectCastSpot:
    case FishingStopReason::OutOfStaminaNoFood:
    case FishingStopReason::EatCircuitBroken:
    case FishingStopReason::LoopLimitReached:
    default:
        return "WARN";
    }
}

enum class ReelOutcome {
    Caught,
    NewCatch,
    Timeout,
    Stopped,
    CaptureFailed,
    NetworkRecovered,
    NetworkFatal,
};

/**
 * 渔获弹窗的缓存区：catch_toast 主区 + 向左上扩展的宽区（包含鱼种名与小字）
 *
 * 主区和宽区两套 ROI 都落在这个矩形内，所以裁一次就能同时服务两路 OCR。
 */
inline Rect catch_toast_capture_roi(const Rect& primary, int frame_w, int frame_h) {
    const Rect wide{
        std::max(0, primary.x - primary.w / 6),
        std::max(0, primary.y - primary.h),
        primary.w + primary.w / 3,
        primary.h * 2 + primary.h / 2,
    };
    return wide.clamped(frame_w, frame_h);
}

/// 把全帧坐标的 ROI 换算到裁剪图坐标；超出裁剪图的部分由 OCR 侧自行 clamp
inline Rect roi_in_crop(const Rect& roi, const Rect& origin) {
    return Rect{roi.x - origin.x, roi.y - origin.y, roi.w, roi.h};
}

/**
 * 收线末段缓存的渔获弹窗帧
 *
 * 只存弹窗那一块（[origin] 是裁剪区在全帧中的位置），不存整帧：720p 下 9 份整帧
 * 常驻 25 MB，竖屏 31 MB，而 OCR 永远只读 catch_toast 附近。
 */
struct CatchToastFrame {
    Image img;
    Rect origin{0, 0, 0, 0};

    bool empty() const { return img.empty(); }
};

struct ReelResult {
    ReelOutcome outcome = ReelOutcome::Timeout;
    int red_events = 0;
    int pulse_taps = 0;
    Image dialogue_frame;
    Image end_frame;
    Image best_toast_full_frame; // 仅在开启焕彩鱼获自动截图时记录高分弹窗对应的全帧，默认为空零开销
    std::vector<CatchToastFrame> catch_toast_frames;
    bool had_stale_baseline_toast = false; // 起竿首帧左栏已存在上一竿残余气泡/常驻白字（#1092 防残余气泡误计钓获）
    bool saw_toast_visual_pop_in = false; // 相对起竿基线新弹出左侧暗底白字战利品横幅（区分 recent_reel_frames 盲兜底）
    bool ended_near_red_tension = false;  // 退出前 1.2s 内存在红线紧绷或高张力脉冲区间
    std::vector<Image> snap_check_crops;  // 最多 3 帧扩展 center_toast 裁剪（idle_streak==1 / end_frame / pre_idle）
    std::string network_error_code;       // 仅 outcome == NetworkFatal 时填充
    std::string network_message;          // 仅 outcome == NetworkFatal 时填充
};

struct FixedFishingResult {
    FishingStopReason reason = FishingStopReason::CompletedMaxCasts;
    int casts_attempted = 0;
    int total_catches = 0;
    int new_catches = 0;
    int bite_timeouts = 0; // 抛钩等咬超时（未出现黄钩咬钩图标）
    int reel_timeouts = 0; // 咬钩后拉鱼收线超时
    int escaped = 0;       // 断线或未确认渔获脱钩
    int cancelled_casts = 0;
    int eat_attempts = 0;
    int red_events = 0;
    int pulse_taps = 0;
    int footprints_claimed = 0;
    std::map<std::string, int> harvest_counts;
    std::string summary;
    std::string message;
    std::string error_code;
};

struct ReelButtonVisual {
    double bright_yellow_ratio = 0.0;
    double white_ratio = 0.0;
    double spool_core_fill = 0.0;
    bool has_yellow_ripple = false;
    bool has_reel_spool = false;
    bool soft_reel_spool = false;
    bool ml_veto_yellow_ripple = false;
    float ml_wheel_prob = 0.0f;
    float ml_yellow_prob = 0.0f;
};

ReelButtonVisual inspect_reel_button_visual(const ImageView& fv,
                                            const CoordMapper& mapper,
                                            const ImageView& calm_baseline = {});

class NetworkReconnectGuard;

ReelResult run_reel_loop(TaskContext& ctx,
                         const FixedFishingConfig& cfg,
                         IlluminantCache& illum_cache,
                         const ImageView& calm_button_baseline = {},
                         NetworkReconnectGuard* net_guard = nullptr);

FixedFishingResult run_fixed_fishing(TaskContext& ctx, const FixedFishingConfig& cfg);

/**
 * 自定义停止条件开了、两项阈值又都是 0
 *
 * UI 上 0 表示「不限」：这种组合按不限执行（最长 [kUnboundedStopMinutes] 分钟兜底），
 * 只提一句警告，不能当成配置错误拒绝启动——想跑通宵的用户会被直接掉
 */
constexpr double kUnboundedStopMinutes = 1440.0;

inline bool custom_stop_is_unbounded(bool custom_stop, int target_catches, double max_duration_minutes) {
    return custom_stop && target_catches <= 0 && max_duration_minutes <= 0.0;
}

} // namespace petit
