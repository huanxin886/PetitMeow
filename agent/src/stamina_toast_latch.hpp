#pragma once

#include "petit/tasks.hpp"

namespace petit::detail {

// 体力不足吐司单次吃食锁存器（对齐上游 #729）：
// 一次低体力吐司仅触发一次自动补食，避免 3.2s~7.0s 吐司停留期间重复进食；
// 仅在清晰空闲 HUD 且饥饿非零、吐司已消退时解锁，进食动画遮挡 HUD 期间严禁误解锁；
// 保留饥饿归零直通补食与显式拒食/首次便携餐食包误开的快速重试语义。
struct StaminaToastEatLatch {
    bool toast_consumed = false;

    bool consumed() const noexcept { return toast_consumed; }

    void observe(bool hud_clear, bool food_slot_visible, bool hunger_zero, bool low_stamina_toast) noexcept {
        if (toast_consumed && hud_clear && food_slot_visible && !hunger_zero && !low_stamina_toast) {
            toast_consumed = false;
        }
    }

    bool should_trigger(bool hunger_zero, bool low_stamina_toast) const noexcept {
        if (hunger_zero) return true;
        if (low_stamina_toast) return !toast_consumed;
        return false;
    }

    void on_eat_result(bool triggered_by_toast, const AutoEatResult& er, int bag_openings) noexcept {
        // 首次便携餐食包误开时不消耗吐司锁存，允许短退避后重试。
        if (er.food_bag_misopened && bag_openings == 1) {
            toast_consumed = false;
            return;
        }
        if (!triggered_by_toast) return;
        if (er.outcome == EatOutcome::AteRestored ||
            er.outcome == EatOutcome::OvereatDismissed ||
            er.outcome == EatOutcome::NoFoodConfigured) {
            toast_consumed = true;
        }
    }
};

} // namespace petit::detail
