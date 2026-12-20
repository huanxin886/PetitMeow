#pragma once

#include "petit/tasks.hpp"

#include <optional>
#include <string>
#include <string_view>

namespace petit::detail {

/**
 * 自动进食停止原因细分枚举（对齐上游 #699，并扩展本仓全部钓鱼模式）。
 * 仅用于诊断归因与统计透传，不改变现有自动进食点击、重试与恢复策略。
 */
enum class EatStopReason {
    None,
    Disabled,            // 未开启自动吃食物
    FoodNotConfigured,   // 快捷栏未配置食物
    FoodExhausted,       // 快捷栏已无食物
    PreWaitTimeout,      // 进食前等待工具空闲或界面恢复超时
    Unconfirmed,         // 进食后未能确认体力恢复
    ClickFailed,         // 进食点击发送失败
    StateBlocked,        // 当前状态无法进食
    BagMisopened,        // 进食误开食物背包
    BagCloseUnconfirmed, // 退出食物背包后未确认快捷栏恢复
    BagCircuitBroken,    // 连续误开食物背包，自动进食已暂停
    MaxAttemptsReached,  // 体力恢复尝试次数已达上限
};

struct EatDiagnostics {
    EatStopReason reason = EatStopReason::None;

    void set(EatStopReason r) {
        if (r != EatStopReason::None) {
            reason = r;
        }
    }

    bool has_reason() const { return reason != EatStopReason::None; }
};

/** 返回写入 `@@PETIT:METRIC@@` 的稳定英文原因码；None 返回空串。 */
const char* eat_stop_reason_code(EatStopReason reason);

/** 返回面向中文运行日志的停止原因说明；None 返回空串。 */
const char* eat_stop_reason_cn(EatStopReason reason);

/** 将稳定英文原因码解析为枚举；未知或空串返回 None。 */
EatStopReason parse_eat_stop_reason(std::string_view code);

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
