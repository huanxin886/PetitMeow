#pragma once

#include <string>
#include <string_view>

#include "petit/tasks.hpp"

namespace petit {

/// 独立星码拜访任务配置（#567）。
struct StarVisitConfig {
    std::string star_code;          ///< 目标星球星码（日志中恒脱敏）
    bool skip_animation = true;     ///< 自动跳过星空飞行动画
    int max_wait_s = 30;            ///< 最大等待到达秒数（5..120）

    static StarVisitConfig from_json(std::string_view json);
};

/// 星码拜访状态枚举。
enum class StarVisitStatus {
    InvalidCode,
    Stopped,
    AlreadyOnTarget,
    Visited,
    HostOfflineOrFull,
    Failed,
};

/// 独立星码拜访结果。
struct StarVisitResult {
    bool ok = false;
    StarVisitStatus status = StarVisitStatus::Failed;
    std::string masked_code;
    std::string message;
};

/// 清洗并校验星码（去除空白与连字符，仅保留 ASCII 字母数字，长度 4..32）。
[[nodiscard]] std::string normalize_star_code(std::string_view raw);

/// 脱敏展示星码，严禁在日志中输出完整明文星码。
[[nodiscard]] std::string mask_star_code(std::string_view normalized_code);

/// 根据界面提示文本判定拜访状态。
[[nodiscard]] StarVisitStatus classify_star_visit_notice(std::string_view ocr_text);

/// 执行独立星码拜访任务。
StarVisitResult run_star_code_visit(TaskContext& ctx, const StarVisitConfig& cfg);

} // namespace petit
