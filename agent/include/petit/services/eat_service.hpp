#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>

#include "petit/common/runtime/error.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/types.hpp"

namespace petit::services {

// 自动进食细分停止原因（统一收编原 eat_diagnostics.hpp，全任务共享一致归因码）。
enum class EatStopReason : std::uint8_t {
    None = 0,
    Disabled,            // 未开启自动吃食物（策略禁止）
    FoodNotConfigured,   // 快捷栏未配置食物
    FoodExhausted,       // 快捷栏已无食物
    PreWaitTimeout,      // 进食前等待工具空闲或食槽恢复超时
    Unconfirmed,         // 进食后未能确认体力恢复
    ClickFailed,         // 进食点击发送失败
    StateBlocked,        // 当前 HUD/对话/弹窗状态无法进食
    BagMisopened,        // 进食误开便携餐食包/普通背包
    BagCloseUnconfirmed, // 退出食物背包后未确认界面恢复
    BagCircuitBroken,    // 连续误开食物背包达到上限，自动进食已熔断暂停
    MaxAttemptsReached,  // 体力恢复尝试次数已达上限
    SlotHidden,          // 快捷食物栏不可见或按键坐标可能偏移（与已点击食槽仍未恢复的 Unconfirmed 分离）
};

[[nodiscard]] const char* eat_stop_reason_code(EatStopReason reason) noexcept;
[[nodiscard]] const char* eat_stop_reason_cn(EatStopReason reason) noexcept;
[[nodiscard]] EatStopReason parse_eat_stop_reason(std::string_view code) noexcept;

// 补食/低体力触发源（强类型区分瞄准纯视觉、瞄准 OCR、收线与上鱼后零值，供诊断上下文透传）。
enum class EatTriggerSource : std::uint8_t {
    None = 0,
    AimHungerZero,      // 瞄准期纯视觉识别体力归零（aim_hunger_zero）
    AimLowStaminaToast, // 瞄准期纯视觉识别低体力提示（aim_low_stamina_toast）
    AimOcrNoStamina,    // 瞄准期 OCR 证实低体力提示（aim_ocr_no_stamina）
    ReelStamina,        // 等咬/收线阶段低体力提示（reel_stamina）
    PostCatchZero,      // 钓获上鱼后快检体力归零（post_catch_zero）
    PortableGauge,      // 便携低体力读数触发（portable_gauge）
    Forced,             // 未细分来源的强制补食（forced）
};

[[nodiscard]] const char* eat_trigger_source_code(EatTriggerSource source) noexcept;
[[nodiscard]] const char* eat_trigger_source_cn(EatTriggerSource source) noexcept;
[[nodiscard]] constexpr bool is_visual_only_aim_trigger(EatTriggerSource source) noexcept {
    return source == EatTriggerSource::AimHungerZero ||
           source == EatTriggerSource::AimLowStaminaToast;
}

// 仅当存在权威体力耗尽实锤（瞄准期 OCR 明确读出「没有力气」）时，
// 稳态帧上「快捷食物栏不可见且无低体力/零值指示」才应按 SlotHidden 停机防止 0 体力死循环；
// 其余场景按游戏真实机制判定为体力充足（快捷食物栏自动隐藏），零盲点返回 NotNeeded。
[[nodiscard]] constexpr bool is_authoritative_stamina_empty_trigger(EatTriggerSource source) noexcept {
    return source == EatTriggerSource::AimOcrNoStamina;
}

// 瞄准阶段低体力中断的结构化诊断快照，供鱼塘等上层调用方消费。
struct AimStaminaAbortRecord {
    EatTriggerSource trigger = EatTriggerSource::None;
    double zero_score = 0.0;
    bool zero_geom_ok = false;
    double toast_score = 0.0;
    bool slot_visible = false;
    bool food_configured = false;
    Point eat_pt{};

    [[nodiscard]] bool valid() const noexcept { return trigger != EatTriggerSource::None; }
};

void set_last_aim_stamina_abort_record(const AimStaminaAbortRecord& record) noexcept;
void clear_last_aim_stamina_abort_record() noexcept;
[[nodiscard]] AimStaminaAbortRecord last_aim_stamina_abort_record() noexcept;

// RAII 作用域：为当前线程内的 run_auto_eat 透传真实补食触发源，析构时自动恢复旧值防跨调用串台。
class ScopedEatTriggerSource {
public:
    explicit ScopedEatTriggerSource(EatTriggerSource source) noexcept;
    ~ScopedEatTriggerSource() noexcept;
    ScopedEatTriggerSource(const ScopedEatTriggerSource&) = delete;
    ScopedEatTriggerSource& operator=(const ScopedEatTriggerSource&) = delete;

private:
    EatTriggerSource prev_ = EatTriggerSource::None;
};

[[nodiscard]] EatTriggerSource current_scoped_eat_trigger_source() noexcept;

// 自动进食执行结果枚举。
enum class EatOutcome : std::uint8_t {
    NotNeeded = 0,
    Deferred,          // 高危/抛竿蓄力延迟、冷却中、吐司锁存抑制或槽位短暂隐藏暂缓
    AteRestored,       // 成功补食并确认体力恢复
    OvereatDismissed,  // 命中过饱/重复食用确认弹窗并安全取消
    NoFoodConfigured,  // 快捷食物槽未配置或已耗尽（伴随 ErrorCode::GuardEatBlocked）
    CircuitBroken,     // 连续误开背包熔断或多次补食未确认恢复（伴随 ErrorCode::GuardEatBlocked）
    PolicyDisabled,    // GuardPolicy::allow_eat == false
    Stopped,           // 收到外部停止信号
    CaptureFailed,     // 抓帧或必要依赖缺失
};

[[nodiscard]] const char* eat_outcome_cn(EatOutcome outcome) noexcept;

// 自动进食弹窗闭环处理结果枚举（区分未检出、已关闭并复核消失、升级尝试后仍未关闭）。
enum class EatModalActionStatus : std::uint8_t {
    NotDetected = 0,
    DismissedVerified,
    StillOpenFailed,
};

// 自动进食诊断归因值对象（供全任务共享上报至遥测/日志）。
struct EatDiagnostics {
    EatStopReason reason = EatStopReason::None;
    ErrorCode error_code = ErrorCode::None;
    int bag_misopens = 0;
    int no_gain_streak = 0;
    double cooldown_until_s = -1e9;
    std::string detail;

    void set(EatStopReason r, ErrorCode ec = ErrorCode::None, std::string msg = {}) {
        if (r != EatStopReason::None) {
            reason = r;
        }
        if (ec != ErrorCode::None) {
            error_code = ec;
        }
        if (!msg.empty()) {
            detail = std::move(msg);
        }
    }

    [[nodiscard]] bool has_reason() const noexcept { return reason != EatStopReason::None; }
    [[nodiscard]] const char* code() const noexcept { return eat_stop_reason_code(reason); }
};

// 低体力吐司单次锁存器（对齐 #729，全任务统一启用）：
// - 一条 3.2s~7.0s 低体力吐司仅触发一次进食；
// - 仅当清晰空闲 HUD 且食物槽可见、非零饥饿且吐司已消退时解锁（动画遮挡 HUD 期间严禁误解锁）；
// - 保留饥饿归零直通补食与首次误开便携餐食包的短冷却重试语义。
class StaminaToastLatch {
public:
    [[nodiscard]] bool consumed() const noexcept { return toast_consumed_; }

    void observe(bool hud_clear,
                 bool food_slot_visible,
                 bool hunger_zero,
                 bool low_stamina_toast) noexcept {
        if (toast_consumed_ && hud_clear && food_slot_visible && !hunger_zero && !low_stamina_toast) {
            toast_consumed_ = false;
        }
    }

    [[nodiscard]] bool should_trigger(bool hunger_zero, bool low_stamina_toast) const noexcept {
        if (hunger_zero) return true;
        if (low_stamina_toast) return !toast_consumed_;
        return false;
    }

    void on_eat_result(bool triggered_by_toast,
                       EatOutcome outcome,
                       bool food_bag_misopened,
                       int bag_openings) noexcept {
        if (food_bag_misopened && bag_openings == 1) {
            toast_consumed_ = false;
            return;
        }
        if (!triggered_by_toast) {
            return;
        }
        if (outcome == EatOutcome::AteRestored ||
            outcome == EatOutcome::OvereatDismissed ||
            outcome == EatOutcome::NoFoodConfigured) {
            toast_consumed_ = true;
        }
    }

    void reset() noexcept { toast_consumed_ = false; }

private:
    bool toast_consumed_ = false;
};

// 自动进食服务配置值对象。
struct AutoEatServiceConfig {
    int max_eat_attempts = kMaxEatAttempts;                        // 裁剪到 [1, 5]
    double settle_timeout_s = kEatSettleTimeoutS;                  // 补食结算最大等待（默认 5.5s）
    double poll_interval_s = kEatPollIntervalS;                    // 结算轮询间隔（默认 0.45s）
    double overeat_cooldown_s = kOvereatToastCooldownS;            // 过饱取消后吐司冷却（默认 1.2s）
    int food_bag_circuit_limit = FoodBagBackoff::kDefaultLimit;    // 连续误开背包熔断上限（默认 3）
    double slot_reappear_timeout_s = 1.2;                          // 挥工具隐藏快捷食物槽最大等待时长
    bool defer_when_slot_hidden = true;                            // 槽位隐藏超时是否 0 点击暂缓
    bool require_idle_hud = true;                                  // 是否要求空闲 HUD 就绪
    bool respect_cooldown = true;                                  // 是否启用 1.0s/4.2s/8.0s 阶梯冷却退避
};

// 可选食物感知探测钩子（为空时默认委托 ctx.food / 内建像素差分，便于离线单测与自定义观测）。
struct FoodProbeHooks {
    std::function<perception::FoodPerception(const ImageView&, const CoordMapper&)> inspect_food;
    std::function<FoodBagHit(const ImageView&, const CoordMapper&)> detect_food_bag;
    std::function<bool(const ImageView&, const CoordMapper&)> is_slot_visible;
    std::function<bool(const ImageView&, const ImageView&, const CoordMapper&)> has_hud_feedback;
};

// 纯判定结论枚举。
enum class StaminaDecision : std::uint8_t {
    NotNeeded = 0,      // 体力充足，无需补食
    NeedEat,            // 需要且允许执行补食
    BagOpenNeedsClose,  // 当前停留在误开背包界面，需安全关包
    DeferredCasting,    // 抛竿蓄力或高危期延迟进食，绝不抢触控
    DisabledByPolicy,   // policy.allow_eat == false
    CooldownActive,     // 处于冷却退避期（1.0s / 4.2s / 8.0s）
    LatchSuppressed,    // 低体力吐司单次锁存抑制防重吃
    SlotHiddenDeferred, // 挥工具短暂隐藏快捷食物槽，暂缓不误判耗尽
    HudNotReady,        // 对话/来电/好友总结/遮挡弹窗/非空闲 HUD 阻断
    NoFoodConfigured,   // 快捷食物槽为空（ErrorCode::GuardEatBlocked）
    CircuitBroken,      // 连续误开背包已熔断（ErrorCode::GuardEatBlocked）
};

// 纯只读体力/进食评估结果。
struct StaminaVerdict {
    StaminaDecision decision = StaminaDecision::NotNeeded;
    ErrorCode error_code = ErrorCode::None;
    EatStopReason stop_reason = EatStopReason::None;
    bool hunger_zero = false;
    bool low_stamina_toast = false;
    bool triggered_by_toast = false;
    bool food_slot_visible = false;
    bool food_configured = true;
    bool food_bag_open = false;
    bool hud_ready = false;
    double retry_after_s = 0.0;
    std::string reason;

    [[nodiscard]] bool should_execute() const noexcept {
        return decision == StaminaDecision::NeedEat ||
               decision == StaminaDecision::BagOpenNeedsClose;
    }

    [[nodiscard]] bool is_blocked() const noexcept {
        return error_code == ErrorCode::GuardEatBlocked;
    }
};

// 进食前等待 HUD 就绪与前置清理选项（收编自 fishing_eat_rod 便携餐食包 3 步升级关包与过饱弹窗清理）。
struct PreEatGuardOptions {
    double timeout_s = 0.0;                    // >0 时轮询等待空闲 HUD 就绪
    double settle_s = 0.0;                     // HUD 就绪后二次稳定确认时长
    bool close_portable_bag_before_eat = true; // 发现便携餐食包/背包打开时执行 close_pt -> 高位 X -> BACK 3 步升级关闭
    bool dismiss_overeat_before_eat = true;    // 发现过饱确认弹窗时立即安全取消并提前返回 OvereatDismissed
};

// 进食前等待与前置清理结果值对象。
struct PreEatGuardResult {
    bool hud_ready = false;
    bool overeat_dismissed = false;
    bool stopped = false;
    bool capture_failed = false;
    int bag_close_attempts = 0;
    ErrorCode error_code = ErrorCode::None;
    std::string message;
    Image ready_frame;
};

// 受控进食执行结果值对象。
struct AutoEatExecutionResult {
    EatOutcome outcome = EatOutcome::NotNeeded;
    ErrorCode error_code = ErrorCode::None;
    EatDiagnostics diagnostics{};
    int attempts = 0;
    bool overeat_cancelled = false;
    bool food_bag_misopened = false;
    bool food_bag_circuit_broken = false;
    bool slot_hidden_deferred = false;
    bool hud_pre_blocked = false;
    std::string message;

    [[nodiscard]] bool ok() const noexcept {
        return error_code == ErrorCode::None &&
               (outcome == EatOutcome::NotNeeded ||
                outcome == EatOutcome::Deferred ||
                outcome == EatOutcome::AteRestored ||
                outcome == EatOutcome::OvereatDismissed ||
                outcome == EatOutcome::PolicyDisabled);
    }
};

// L2 统一食物进食与体力策略服务（全任务共享，零反向依赖 tasks.hpp / task_internal.hpp）：
// - 从 FoodVision 解耦并统一持有跨帧 FoodBagBackoff、StaminaToastLatch、EatDiagnostics 与 1.0/4.2/8.0s 阶梯冷却；
// - 消费 FramePerception 缓存消灭 is_pre_eat_hud_ready 与 FoodVision::inspect 同帧重复判饥饿/对话；
// - 严格遵守 GuardPolicy（defer_eat_while_casting / high_risk_no_touch / allow_eat / allow_back_key / release_joystick）。
class AutoEatService {
public:
    explicit AutoEatService(AutoEatServiceConfig config = {});

    void configure(const AutoEatServiceConfig& config) noexcept;
    [[nodiscard]] const AutoEatServiceConfig& config() const noexcept { return config_; }
    void set_probe_hooks(FoodProbeHooks hooks) { hooks_ = std::move(hooks); }

    // 懒求值感知当前帧食物状态并写入 FramePerception::FoodPerception 槽位（同帧仅调 1 次视觉检测）。
    [[nodiscard]] const perception::FoodPerception& perceive_food(const ServiceContext& ctx,
                                                                  perception::FramePerception& fp);

    // 同帧复用 FramePerception 缓存校验进食前 HUD 就绪态（零重复判饥饿/对话/来电/总结）。
    [[nodiscard]] bool is_pre_eat_hud_ready(const ServiceContext& ctx,
                                            perception::FramePerception& fp,
                                            const GuardPolicy& policy);

    // 纯判定（仅消费 FramePerception 已缓存槽位，零视觉重算与零副作用；可选传 mapper 以支持 policy.is_workbench_ui）。
    [[nodiscard]] StaminaVerdict evaluate_stamina(const perception::FramePerception& fp,
                                                  const GuardPolicy& policy,
                                                  double now_s,
                                                  const CoordMapper* mapper = nullptr) const;

    // 懒感知 + 吐司锁存观测 + 策略判定的统一评估入口（同帧复用缓存不重算）。
    [[nodiscard]] StaminaVerdict evaluate_stamina(const ServiceContext& ctx,
                                                  perception::FramePerception& fp,
                                                  const GuardPolicy& policy,
                                                  double now_s);

    // 受 GuardPolicy 约束的统一进食执行器（含安全关包高点 X 纠偏 + BACK 兜底、过饱取消与统一 EatDiagnostics 归因）。
    [[nodiscard]] AutoEatExecutionResult execute_eat(ServiceContext& ctx,
                                                     perception::FramePerception& fp,
                                                     const GuardPolicy& policy,
                                                     double now_s,
                                                     bool force_attempt = false);

    // 便携餐食包/背包单步升级关闭（第 1 步点 close_pt -> 第 2 步点高位 X (-66, 35) -> 第 3 步发 BACK 键兜底）。
    [[nodiscard]] bool dismiss_portable_food_bag_step(ServiceContext& ctx,
                                                      const GuardPolicy& policy,
                                                      const FoodBagHit& bag_hit,
                                                      int attempt_index) const;

    // 进食前等待空闲 HUD 就绪（内置便携餐食包 3 步升级关闭 + 过饱确认弹窗清理，供 fishing_eat_rod 直接委托）。
    [[nodiscard]] PreEatGuardResult wait_pre_eat_ready(ServiceContext& ctx,
                                                       const GuardPolicy& policy,
                                                       const PreEatGuardOptions& opts);

    // 一站式前置守卫（等待就绪 + 关便携餐食包 3 步升级 + 过饱清理）+ 受控进食执行。
    [[nodiscard]] AutoEatExecutionResult execute_eat_guarded(ServiceContext& ctx,
                                                             perception::FramePerception& fp,
                                                             const GuardPolicy& policy,
                                                             double now_s,
                                                             const PreEatGuardOptions& pre_opts,
                                                             bool force_attempt = false);

    // 识别并自动确认「奇迹料理」使用确认弹窗（走 FramePerception 单帧 ROI OCR 缓存，带闭环核验）。
    [[nodiscard]] bool try_confirm_miracle_modal(ServiceContext& ctx,
                                                 perception::FramePerception& fp) const;
    [[nodiscard]] EatModalActionStatus try_confirm_miracle_modal_checked(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const GuardPolicy& policy,
        bool fast_small_roi_only = false) const;

    // 识别并安全取消「过饱/重复食用」确认弹窗（走 FramePerception 单帧 ROI OCR 缓存，带闭环核验与有界升级）。
    [[nodiscard]] bool dismiss_overeat_confirm(ServiceContext& ctx,
                                               perception::FramePerception& fp) const;
    [[nodiscard]] EatModalActionStatus dismiss_overeat_confirm_checked(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const GuardPolicy& policy,
        bool fast_small_roi_only = false) const;

    // 全屏模态暗幕覆盖检测：比较点击前后全屏亮度分布，防止暗幕压暗食槽区域被误判为真实吃食反馈。
    [[nodiscard]] static bool is_fullscreen_modal_dimmed(const ImageView& before,
                                                         const ImageView& after) noexcept;

    // ---- 跨帧状态查询与复位 ----
    [[nodiscard]] const FoodBagBackoff& bag_backoff() const noexcept { return bag_backoff_; }
    [[nodiscard]] FoodBagBackoff& bag_backoff() noexcept { return bag_backoff_; }
    [[nodiscard]] const StaminaToastLatch& toast_latch() const noexcept { return toast_latch_; }
    [[nodiscard]] const EatDiagnostics& last_diagnostics() const noexcept { return last_diagnostics_; }
    [[nodiscard]] double cooldown_until_s() const noexcept { return cooldown_until_s_; }
    [[nodiscard]] double last_eat_succeeded_s() const noexcept { return last_eat_succeeded_s_; }
    [[nodiscard]] bool in_eat_guard(double now_s) const noexcept { return now_s < guard_until_s_; }
    [[nodiscard]] int no_gain_streak() const noexcept { return no_gain_streak_; }
    [[nodiscard]] std::uint64_t food_inspect_calls() const noexcept { return food_inspect_calls_; }

    void reset_session_state() noexcept;

    // 对比进食前后食槽内切圆与饥饿数字中心区的像素变化（防短时吐司自然消退伪造恢复）。
    [[nodiscard]] static bool has_eat_hud_feedback(const ImageView& before,
                                                   const ImageView& after,
                                                   const CoordMapper& mapper);

private:
    [[nodiscard]] StaminaVerdict evaluate_from_snapshot(const perception::FoodPerception& food,
                                                        bool hud_ready,
                                                        const GuardPolicy& policy,
                                                        double now_s) const;
    [[nodiscard]] bool evaluate_cached_hud_ready(const perception::FramePerception& fp,
                                                 const GuardPolicy& policy,
                                                 const CoordMapper* mapper = nullptr) const;
    [[nodiscard]] FoodBagHit detect_bag_open(const ServiceContext& ctx, const ImageView& frame) const;
    [[nodiscard]] bool check_slot_visible(const ServiceContext& ctx, const ImageView& frame) const;
    [[nodiscard]] bool close_misopened_bag(ServiceContext& ctx,
                                           const GuardPolicy& policy,
                                           const FoodBagHit& initial_hit,
                                           FoodBagGuard& bag_guard,
                                           AutoEatExecutionResult& res,
                                           Image& out_settled);
    void apply_post_eat_backoff(bool triggered_by_toast,
                                const AutoEatExecutionResult& res,
                                double now_s) noexcept;

    AutoEatServiceConfig config_{};
    FoodProbeHooks hooks_{};
    FoodBagBackoff bag_backoff_{};
    StaminaToastLatch toast_latch_{};
    EatDiagnostics last_diagnostics_{};

    double cooldown_until_s_ = -1e9;
    double last_eat_succeeded_s_ = -1e9;
    double guard_until_s_ = -1e9;
    int no_gain_streak_ = 0;
    int total_eat_actions_ = 0;
    int total_bag_misopens_ = 0;
    std::uint64_t food_inspect_calls_ = 0;
};

} // namespace petit::services
