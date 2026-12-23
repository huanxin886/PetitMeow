#pragma once

#include "petit/services/eat_service.hpp"
#include "petit/tasks.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace petit::detail {

/**
 * 自动进食停止原因细分枚举：直接复用 L2 petit::services::EatStopReason 单一真源，消除双轨枚举漂移。
 */
using EatStopReason = services::EatStopReason;

struct EatDiagnostics {
    EatStopReason reason = EatStopReason::None;

    void set(EatStopReason r) {
        if (r != EatStopReason::None) {
            reason = r;
        }
    }

    bool has_reason() const { return reason != EatStopReason::None; }
};

/** 返回写入 `@@PETIT:METRIC@@` 的稳定英文原因码；None 返回空串（复用 L2 services 单一实现）。 */
using services::eat_stop_reason_code;

/** 返回面向中文运行日志的停止原因说明；None 返回空串（复用 L2 services 单一实现）。 */
using services::eat_stop_reason_cn;

/** 将稳定英文原因码解析为枚举；未知或空串返回 None（复用 L2 services 单一实现）。 */
using services::parse_eat_stop_reason;

/** 根据单次自动进食结果与外层上下文归类细分停止原因。 */
EatStopReason classify_eat_stop_reason(const AutoEatResult& res,
                                       bool pre_blocked,
                                       bool auto_eat_enabled,
                                       bool exhausted_attempts = false);

/**
 * 将钓鱼任务停止枚举与细分进食原因合并为 `FishSessionEndMetric.interrupt_reason`。
 * 非进食停机保留原有原因码（如 network_fatal / bag_full），无特定原因返回空串。
 */
std::string_view resolve_fishing_interrupt_reason(FishingStopReason stop_reason,
                                                  EatStopReason eat_reason);

/**
 * PR #1026：自动进食失败/超时细化诊断上下文（阻塞线索、触发源、快捷栏/食物/零值状态、已发按键与重试进度）。
 */
struct EatFailureDiagContext {
    std::string trigger_source;            // 如 "力气不足提示" / "体力归零" / "强制补食"
    std::optional<std::string> popup_cue;  // 如 "友邻摘要" / "好友完成星标" / "友邻来电"
    bool map_overlay = false;
    bool dialogue_active = false;
    bool food_bag_open = false;
    bool cast_active = false;
    bool hud_idle = false;
    bool has_hud_probe = false;
    bool slot_visible = false;
    bool food_configured = false;
    bool hunger_zero = false;
    int eat_clicks_sent = 0;
    int active_contacts = 0;
    double pre_wait_s = 0.0;
    int retry_count = 0;
    int max_retries = 0;
};

/** 格式化 PR #1026 风格的自动进食失败/超时中文诊断摘要。 */
std::string format_eat_failure_summary(const EatFailureDiagContext& diag,
                                       std::string_view next_action = {});

} // namespace petit::detail
