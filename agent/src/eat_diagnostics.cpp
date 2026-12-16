#include "eat_diagnostics.hpp"

namespace petit::detail {

const char* eat_stop_reason_code(EatStopReason reason) {
    switch (reason) {
    case EatStopReason::Disabled: return "eat_disabled";
    case EatStopReason::FoodNotConfigured: return "eat_food_not_configured";
    case EatStopReason::FoodExhausted: return "eat_food_exhausted";
    case EatStopReason::PreWaitTimeout: return "eat_pre_wait_timeout";
    case EatStopReason::Unconfirmed: return "eat_unconfirmed";
    case EatStopReason::ClickFailed: return "eat_click_failed";
    case EatStopReason::StateBlocked: return "eat_state_blocked";
    case EatStopReason::BagMisopened: return "eat_bag_misopened";
    case EatStopReason::BagCloseUnconfirmed: return "eat_bag_close_unconfirmed";
    case EatStopReason::BagCircuitBroken: return "eat_bag_circuit_broken";
    case EatStopReason::MaxAttemptsReached: return "eat_max_attempts";
    case EatStopReason::None:
    default: return "";
    }
}

const char* eat_stop_reason_cn(EatStopReason reason) {
    switch (reason) {
    case EatStopReason::Disabled: return "未开启自动吃食物";
    case EatStopReason::FoodNotConfigured: return "快捷栏未配置食物";
    case EatStopReason::FoodExhausted: return "快捷栏已无食物";
    case EatStopReason::PreWaitTimeout: return "进食前等待工具空闲或界面恢复超时";
    case EatStopReason::Unconfirmed: return "进食后未能确认体力恢复";
    case EatStopReason::ClickFailed: return "进食点击发送失败";
    case EatStopReason::StateBlocked: return "当前状态无法进食";
    case EatStopReason::BagMisopened: return "进食误开食物背包";
    case EatStopReason::BagCloseUnconfirmed: return "退出食物背包后未确认快捷栏恢复";
    case EatStopReason::BagCircuitBroken: return "连续误开食物背包，自动进食已暂停";
    case EatStopReason::MaxAttemptsReached: return "体力恢复尝试次数已达上限";
    case EatStopReason::None:
    default: return "";
    }
}

EatStopReason parse_eat_stop_reason(std::string_view code) {
    if (code == "eat_disabled") return EatStopReason::Disabled;
    if (code == "eat_food_not_configured") return EatStopReason::FoodNotConfigured;
    if (code == "eat_food_exhausted") return EatStopReason::FoodExhausted;
    if (code == "eat_pre_wait_timeout") return EatStopReason::PreWaitTimeout;
    if (code == "eat_unconfirmed") return EatStopReason::Unconfirmed;
    if (code == "eat_click_failed") return EatStopReason::ClickFailed;
    if (code == "eat_state_blocked") return EatStopReason::StateBlocked;
    if (code == "eat_bag_misopened") return EatStopReason::BagMisopened;
    if (code == "eat_bag_close_unconfirmed") return EatStopReason::BagCloseUnconfirmed;
    if (code == "eat_bag_circuit_broken") return EatStopReason::BagCircuitBroken;
    if (code == "eat_max_attempts") return EatStopReason::MaxAttemptsReached;
    return EatStopReason::None;
}

EatStopReason classify_eat_stop_reason(const AutoEatResult& res,
                                       bool pre_blocked,
                                       bool auto_eat_enabled,
                                       bool exhausted_attempts) {
    if (!auto_eat_enabled) {
        return EatStopReason::Disabled;
    }
    if (exhausted_attempts) {
        return EatStopReason::MaxAttemptsReached;
    }
    if (pre_blocked) {
        return EatStopReason::PreWaitTimeout;
    }
    if (const EatStopReason explicit_reason = parse_eat_stop_reason(res.stop_reason_code);
        explicit_reason != EatStopReason::None) {
        return explicit_reason;
    }
    if (res.food_bag_circuit_broken) {
        return EatStopReason::BagCircuitBroken;
    }
    switch (res.outcome) {
    case EatOutcome::NoFoodConfigured:
        return res.attempts > 0 ? EatStopReason::FoodExhausted : EatStopReason::FoodNotConfigured;
    case EatOutcome::CircuitBroken:
        if (res.slot_hidden_deferred) {
            return EatStopReason::PreWaitTimeout;
        }
        if (res.food_bag_misopened) {
            return EatStopReason::BagMisopened;
        }
        return EatStopReason::Unconfirmed;
    case EatOutcome::NotNeeded:
        return res.slot_hidden_deferred ? EatStopReason::PreWaitTimeout : EatStopReason::Unconfirmed;
    case EatOutcome::AteRestored:
    case EatOutcome::OvereatDismissed:
    case EatOutcome::Stopped:
    case EatOutcome::CaptureFailed:
    default:
        return EatStopReason::None;
    }
}

std::string_view resolve_fishing_interrupt_reason(FishingStopReason stop_reason,
                                                  EatStopReason eat_reason) {
    if (eat_reason != EatStopReason::None &&
        (stop_reason == FishingStopReason::OutOfStaminaNoFood ||
         stop_reason == FishingStopReason::EatCircuitBroken)) {
        return eat_stop_reason_code(eat_reason);
    }
    switch (stop_reason) {
    case FishingStopReason::NetworkFatal:
        return "network_fatal";
    case FishingStopReason::BagFullOrToolBroken:
        return "bag_full";
    case FishingStopReason::OutOfStaminaNoFood:
        return eat_stop_reason_code(EatStopReason::FoodExhausted);
    case FishingStopReason::EatCircuitBroken:
        return eat_stop_reason_code(EatStopReason::Unconfirmed);
    default:
        return {};
    }
}

} // namespace petit::detail
