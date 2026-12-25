#pragma once

#include <functional>
#include <optional>
#include <string>

#include "cooking_vision.hpp"
#include "petit/network_recovery.hpp"

namespace petit::detail::cook {

// 3 阶段移动端出锅加速器（Stage 1 点击跳过图标 -> Stage 2 空白处连点 -> Stage 3 奖励淡入与确认），绝不发 keyevent 4。
class MobileCookingSkipController {
public:
    enum class Action { None, ClickSkip, ClickContinue };
    enum class Kind { Idle, Skip, Stage2, Reward, RewardFade, RewardClosing, Done };

    struct Decision {
        Action action = Action::None;
        Kind kind = Kind::Idle;
        Point click_pt{};
        double cooldown_s = 0.0;
    };

    MobileCookingSkipController(const MobileCookingVision& vision,
                                bool require_menu_gate,
                                bool enable_skip,
                                bool enable_confirm,
                                bool require_full_reward = false,
                                double post_skip_window_s = kPostSkipWindowS,
                                double skip_cooldown_s = kSkipCooldownS,
                                double stage2_cooldown_s = kStage2CooldownS,
                                double reward_cooldown_s = kRewardCooldownS,
                                double reward_fade_hold_s = kRewardFadeHoldS);

    [[nodiscard]] bool in_stage2() const noexcept { return phase_ == Phase::Stage2; }

    void arm_from_cook_menu(double now_s) noexcept {
        cook_menu_armed_until_ = now_s + kCookMenuArmWindowS;
    }

    [[nodiscard]] bool is_menu_armed(double now_s) const noexcept {
        return (!require_menu_gate_) || (now_s <= cook_menu_armed_until_);
    }

    void disarm_sequence() noexcept;

    [[nodiscard]] Decision step(const ImageView& frame,
                                const CoordMapper& mapper,
                                double now_s,
                                bool allow_standalone_reward);

    void on_acted(const Decision& d, double now_s) noexcept;

private:
    enum class Phase { Idle, Stage2, RewardClosing };

    const MobileCookingVision& vision_;
    bool require_menu_gate_ = true;
    bool enable_skip_ = true;
    bool enable_confirm_ = true;
    bool require_full_reward_ = false;
    double post_skip_window_s_ = kPostSkipWindowS;
    double skip_cooldown_s_ = kSkipCooldownS;
    double stage2_cooldown_s_ = kStage2CooldownS;
    double reward_cooldown_s_ = kRewardCooldownS;
    double reward_fade_hold_s_ = kRewardFadeHoldS;
    Phase phase_ = Phase::Idle;
    double cook_menu_armed_until_ = 0.0;
    double armed_until_ = 0.0;
    int reward_miss_ = 0;
    int reward_presses_ = 0;
    std::optional<double> reward_fade_since_;
    std::optional<double> reward_ready_since_;
};

struct MiracleFeastRoundTracker {
    bool enabled = false;
    bool handled = false;
    std::string dir;
    bool mask_uid = true;
    double pause_s = 1.5;

    bool try_capture(TaskContext& ctx,
                     const ImageView& frame,
                     AutoCookTaskResult& res,
                     const MobileCookingVision* vision = nullptr);
};

struct MaximizeBatchOutcome {
    Image frame;
    std::optional<CookStartButtonHit> btn;
    int clicks = 0;
    std::optional<int> count;
    BatchQuantityState state = BatchQuantityState::Unread;
    std::optional<HighQualityWarningHit> hq_hit;
    bool capture_failed = false;
    std::string capture_error;
};

using BatchQuantityReadFn =
    std::function<std::optional<int>(const ImageView&, const CookStartButtonHit&)>;
using BatchControlCheckFn =
    std::function<bool(const ImageView&, const CookStartButtonHit&)>;

void dismiss_hq_warning(TaskContext& ctx,
                        const MobileCookingVision& vision,
                        const Point& cancel_pt);

// #1687：按目标份数 [1..5] 调节数量条；漏读份数先等一拍重看，仅初始漏读允许一次盲退到底并盲加，
// 绝不基于上一轮之前的旧读数重复发加/减量点击。
[[nodiscard]] MaximizeBatchOutcome set_batch_quantity(TaskContext& ctx,
                                                      const MobileCookingVision& vision,
                                                      Image frame,
                                                      CookStartButtonHit btn,
                                                      int target,
                                                      double click_delay_s,
                                                      BatchQuantityReadFn quantity_reader = {},
                                                      BatchControlCheckFn has_bar_fn = {});

[[nodiscard]] MaximizeBatchOutcome maximize_batch_quantity(TaskContext& ctx,
                                                           const MobileCookingVision& vision,
                                                           Image frame,
                                                           CookStartButtonHit btn,
                                                           double click_delay_s,
                                                           int target_batch = MobileCookingVision::kCookMaxBatch);

[[nodiscard]] int check_cook_network_guard(TaskContext& ctx,
                                           NetworkReconnectGuard& net_guard,
                                           const ImageView& fv,
                                           bool require_visual_hint,
                                           AutoCookTaskResult& res);

// Preflight：等待进入烹饪主界面（若中途启动在过场/结算则先安全清理）；返回 true 表示已就绪可进入主循环。
[[nodiscard]] bool run_cook_preflight(TaskContext& ctx,
                                      const AutoCookTaskConfig& cfg,
                                      const MobileCookingVision& vision,
                                      NetworkReconnectGuard& net_guard,
                                      AutoCookTaskResult& res);

[[nodiscard]] AutoCookTaskResult run_assist_only_loop(TaskContext& ctx,
                                                      const AutoCookTaskConfig& cfg,
                                                      const MobileCookingVision& vision);

} // namespace petit::detail::cook
