#pragma once

#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"
#include "petit/tasks_v2.hpp"

#include <atomic>

namespace petit {

// 任务启动前一次性钉死所属轮次、实例与尝试序号，防止迟到的 stdout 批被误归并到后续任务。
inline void bind_task_metrics(TaskContext& task, const ActiveTaskContext& owner) {
    if (!task.log || owner.execution_id.empty() || owner.task_instance_id.empty() || owner.task_attempt < 1) return;
    task.log = [sink = task.log, owner](std::string_view line) {
        constexpr std::string_view prefix = common::kPrefixMetric;
        if (!line.starts_with(prefix)) return sink(line);
        auto obj = parse_json(line.substr(prefix.size()));
        if (!obj.ok() || !obj.value.is_object()) return;
        static std::atomic<std::uint64_t> sequence{0};
        obj.value.set("metric_run", owner.execution_id);
        obj.value.set("metric_instance", owner.task_instance_id);
        obj.value.set("metric_attempt", std::to_string(owner.task_attempt));
        obj.value.set("metric_seq", std::to_string(++sequence));
        sink(std::string(prefix) + obj.value.dump());
    };
}

// 校验当前活跃任务描述符与显示代次是否仍匹配，避免跨代次或跨重试复用归属。
inline bool same_capture_owner(const ActiveTaskContext& expected,
                               const std::optional<ActiveTaskContext>& current) {
    return current && expected.execution_id == current->execution_id &&
           expected.task_instance_id == current->task_instance_id &&
           expected.task_attempt == current->task_attempt &&
           expected.display_generation == current->display_generation &&
           expected.task_name == current->task_name && expected.entry == current->entry;
}

} // namespace petit
