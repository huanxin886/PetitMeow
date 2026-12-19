#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

#include "petit/common/runtime/error.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/overlay_guard.hpp"

namespace petit::services {

// 仲裁器统一中断类型（数值从小到大即严格处置优先级，断网 > 强阻塞弹窗 > 来电/总结 > 对话 > 进食）。
enum class InterruptKind : std::uint8_t {
    None = 0,
    NetworkFatal,       // 人工登录/异地顶号/验证码/会话级断网熔断（0 点击 + 停机）
    PaymentRiskBlocked, // 月卡/通行证/弹窗命中付费/开通/进阶/纯退出（0 点击 + GUARD_PAYMENT_RISK_BLOCKED）
    NetworkDisconnect,  // 断网重连弹窗
    BlockingOverlay,    // 月卡/通行证免费领/领奖/教学「知道了」/唯一空白处关闭
    SocialOverlay,      // 友邻来电 / 好友互动总结
    Dialogue,           // 对话气泡 / 选项胶囊 / 暗色播报框
    EatNeeded,          // 体力耗尽 / 零饥饿需要补食
};

constexpr std::string_view interrupt_kind_to_string(InterruptKind kind) noexcept {
    switch (kind) {
    case InterruptKind::None: return "none";
    case InterruptKind::NetworkFatal: return "network_fatal";
    case InterruptKind::PaymentRiskBlocked: return "payment_risk_blocked";
    case InterruptKind::NetworkDisconnect: return "network_disconnect";
    case InterruptKind::BlockingOverlay: return "blocking_overlay";
    case InterruptKind::SocialOverlay: return "social_overlay";
    case InterruptKind::Dialogue: return "dialogue";
    case InterruptKind::EatNeeded: return "eat_needed";
    }
    return "none";
}

// 仲裁器评估扩展选项（允许按场景开启/关闭进食评估或自定义进食探测钩子）。
struct GuardEvalOptions {
    OverlayEvalOptions overlay{};
    bool check_dialogue = true;
    bool check_eat = true;
    // 可选进食只读探测钩子（可接入 AutoEatService::evaluate_stamina；未提供时消费 FramePerception::FoodPerception / ctx.food）。
    std::function<bool(perception::FramePerception&, const ServiceContext&, const GuardPolicy&, double)> evaluate_eat;
};

// 仲裁器执行扩展选项（允许传入进食执行回调，例如绑定 AutoEatService::execute_eat）。
struct GuardRunOptions {
    GuardEvalOptions eval{};
    std::function<Result<bool>(ServiceContext&, perception::FramePerception&, const GuardPolicy&, double)> execute_eat;
};

// 仲裁器纯只读评估结论（零触控）。
struct GuardVerdict {
    InterruptKind kind = InterruptKind::None;
    ErrorCode error_code = ErrorCode::None;
    bool requires_stop = false;
    bool permitted_by_policy = false;
    bool deferred_by_policy = false;
    OverlayVerdict overlay{};
    DialogueVerdict dialogue{};
    bool eat_needed = false;
    std::string summary;

    [[nodiscard]] bool has_interrupt() const noexcept { return kind != InterruptKind::None; }
};

// 仲裁器受控执行状态枚举。
enum class GuardActionOutcome : std::uint8_t {
    None = 0,          // 无中断需要处理
    Handled,           // 已在策略许可下安全完成处置
    DeferredByPolicy,  // 命中高危/蓄力/禁用策略，0 点击延迟等待安全点
    Blocked,           // 命中付费风险/人工登录/敏感选项/断网熔断，0 点击阻断
    Failed,            // 触控或运行时异常失败
};

// 仲裁器受控执行结果。
struct GuardActionResult {
    GuardActionOutcome outcome = GuardActionOutcome::None;
    InterruptKind kind = InterruptKind::None;
    ErrorCode error_code = ErrorCode::None;
    bool requires_stop = false;
    bool joystick_released = false;
    GuardVerdict verdict{};
    OverlayHandleResult overlay_result{};
    DialogueAdvanceResult dialogue_result{};
    std::string message;

    [[nodiscard]] bool acted() const noexcept { return outcome == GuardActionOutcome::Handled; }
    [[nodiscard]] bool blocked() const noexcept { return outcome == GuardActionOutcome::Blocked; }
    [[nodiscard]] bool deferred() const noexcept { return outcome == GuardActionOutcome::DeferredByPolicy; }
};

// L2 统一守卫仲裁器（三段式契约：FramePerception -> evaluate -> run_guards）：
// - evaluate() 纯只读、零触控，严格按优先级（断网 > 月卡/通行证/强阻塞弹窗 > 来电/好友总结 > 对话 > 进食）返回最高优先级中断项；
// - run_guards() 严格遵守 GuardPolicy（高危禁触绝不抢触控；允许行动前先释放摇杆），委托对应 L2 服务执行标准处置。
class GuardArbiter {
public:
    explicit GuardArbiter(SessionNetworkQuota* shared_quota = nullptr);

    [[nodiscard]] OverlayGuard& overlay_guard() noexcept { return overlay_guard_; }
    [[nodiscard]] const OverlayGuard& overlay_guard() const noexcept { return overlay_guard_; }
    [[nodiscard]] DialogueService& dialogue_service() noexcept { return dialogue_service_; }
    [[nodiscard]] const DialogueService& dialogue_service() const noexcept { return dialogue_service_; }

    // 纯只读评估（绝不下发任何触控）。
    [[nodiscard]] GuardVerdict evaluate(
        perception::FramePerception& fp,
        const ServiceContext& ctx,
        const GuardPolicy& policy,
        double now_s,
        const GuardEvalOptions& opts = {});

    // 在 GuardPolicy 许可下安全释放摇杆并执行最高优先级中断处置。
    [[nodiscard]] GuardActionResult run_guards(
        ServiceContext& ctx,
        perception::FramePerception& fp,
        const GuardPolicy& policy,
        const GuardRunOptions& opts = {});

    void reset() noexcept;

private:
    [[nodiscard]] static InterruptKind classify_overlay_interrupt(const OverlayVerdict& ov) noexcept;
    [[nodiscard]] static bool evaluate_eat_need(
        perception::FramePerception& fp,
        const ServiceContext& ctx,
        const GuardPolicy& policy,
        double now_s,
        const GuardEvalOptions& opts);

    OverlayGuard overlay_guard_;
    DialogueService dialogue_service_{};
};

} // namespace petit::services
