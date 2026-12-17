#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "petit/task_recovery.hpp"
#include "petit/tasks.hpp"

namespace petit {

// 独立「自动复位」任务的执行流程模式（对齐上游 #724）。
enum class AutoRecoveryFlow {
    VisitReturnMove, // 拜访好友星球 -> 回家 -> 等待主世界 HUD -> 按需执行自定义步进
    InPlaceMove,     // 原地脱困：跳过手机/拜访/回家，直接按自定义步进脱离卡位（适合鱼塘卡视角等场景）
};

struct AutoRecoveryConfig {
    AutoRecoveryFlow flow = AutoRecoveryFlow::VisitReturnMove;
    std::string movements_json = R"([["backward",2.0],["right",0.7],["backward",2.5],["right",2.0]])";
    std::vector<PostHomeMovementStep> steps;
    int max_steps = 20;
    double max_step_duration_s = 30.0;
    double stall_mad_threshold = 2.8;   // 原地脱困单步画面中心区域平均绝对差阈值（低于此值视为无位移）
    int stall_consecutive_limit = 2;    // 连续无位移步数达到上限后提前中止并日志告警
    bool enable_displacement_check = true;

    // 严格前置校验 flow、方向、时长范围、步数上限；任一非法项在发起任何触控/拜访前即报错返回。
    static Result<AutoRecoveryConfig> from_json(std::string_view json_text);
};

struct AutoRecoveryResult {
    bool ok = false;
    bool escaped = false;
    bool precheck_failed = false;
    bool stalled_early_stop = false;
    bool network_fatal = false;
    AutoRecoveryFlow flow = AutoRecoveryFlow::VisitReturnMove;
    int steps_executed = 0;
    int total_steps = 0;
    int stall_steps = 0;
    double total_duration_s = 0.0;
    std::string error_code;
    std::string summary; // 单行摘要（含模式、执行步数、是否脱困），同时写入运行日志与通知/指标
    std::string message;
};

// 返回流程模式的中文名称（用于日志与通知卡片摘要）。
const char* auto_recovery_flow_label_cn(AutoRecoveryFlow flow) noexcept;

// 计算两帧中心世界区域（避开边缘 HUD）的灰度平均绝对差（0~255），供原地脱困位移检测使用。
double compute_recovery_frame_displacement_mad(const ImageView& before_bgr,
                                               const ImageView& after_bgr) noexcept;

// 执行独立「自动复位」任务：先做参数前置校验，再按流程执行拜访回家或原地脱困，并输出单行结果摘要。
AutoRecoveryResult run_auto_recovery(TaskContext& ctx, std::string_view json_param);
AutoRecoveryResult run_auto_recovery(TaskContext& ctx, const AutoRecoveryConfig& cfg);

} // namespace petit
