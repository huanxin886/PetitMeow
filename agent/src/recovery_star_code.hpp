#pragma once

#include <string>
#include <string_view>

#include "petit/tasks.hpp"

namespace petit {

struct StarCodeValidationResult {
    bool valid = false;
    std::string normalized;     // 合法时为去空白后的 8 位星空码（严禁输出至日志/遥测）
    std::string error_message;  // 仅包含脱敏错误描述，严禁回显原始星空码
};

// 校验指定星空码格式：8 位字母与数字组合，且至少包含 1 位字母。
StarCodeValidationResult validate_auto_recovery_star_code(std::string_view raw);

struct AutoRecoveryStarCodeConfig {
    bool use_star_code = false;      // 默认关闭（走好友列表）；开启后与好友列表严格互斥
    std::string star_code;           // 仅 use_star_code == true 时有效，严禁写入日志/诊断/遥测/通知
    std::string movements_raw;       // 可选回家后自定义移动步骤
    bool exit_dock_to_coast = false; // 独立自动复位默认回家即可，不强制走巡海出码头
    bool valid = true;
    std::string error_message;       // 脱敏校验错误（不含星空码原文）

    static AutoRecoveryStarCodeConfig from_json(std::string_view json_text);
};

struct AutoRecoveryStarCodeResult {
    bool ok = false;
    std::string visit_mode;           // "star_code" | "friend_list"
    std::string failure_reason_code;  // 独立失败原因机器码（如 client_version_mismatch / invalid_star_code）
    std::string failure_reason_label; // 独立失败原因可读标签
    int movement_steps_executed = 0;
    std::string summary;              // 单行脱敏运行摘要（严禁包含星空码原文）
};

// 独立自动复位入口（支持开启指定星空码拜访；失败即停，绝不回退好友列表，不影响海岸巡逻内部复位）。
AutoRecoveryStarCodeResult run_auto_recovery_with_star_code(TaskContext& ctx,
                                                            const AutoRecoveryStarCodeConfig& cfg);

} // namespace petit
