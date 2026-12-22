#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

namespace petit {

// 单个（任务 / 动作 / 模型）分桶的推理耗时汇总（G-10，对齐上游 #638）。
struct ModelTimingSummary {
    std::string task;
    std::string action;
    std::string model;
    std::uint64_t calls = 0;
    std::uint64_t errors = 0;
    std::uint64_t cold_calls = 0;
    double avg_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double min_ms = 0.0;
    double max_ms = 0.0;
    double total_ms = 0.0;
};

// 低锁模型级推理耗时注册表：热路径仅写有界环形样本窗与累加器，动作结束时批量汇总输出 @@PETIT:METRIC@@。
class ModelMetricsRegistry {
public:
    static ModelMetricsRegistry& instance();

    // 默认开启；当环境变量 PETIT_MODEL_METRICS=0 或 MAAPETIT_MODEL_METRICS=0 时关闭。
    static bool is_enabled() noexcept;

    void record(std::string_view model, double elapsed_ms, bool ok);
    void record_scoped(std::string_view task,
                       std::string_view action,
                       std::string_view model,
                       double elapsed_ms,
                       bool ok);

    // 取出并清空指定（task, action）下的全部分桶汇总。
    std::vector<ModelTimingSummary> flush_action(std::string_view task, std::string_view action);

    // 仅快照不清空（供单测与诊断观测）。
    std::vector<ModelTimingSummary> snapshot_all() const;

    // 供单测重置全局状态（含首次冷启动记录）。
    void reset_for_tests();

    // 将单条汇总编码为 @@PETIT:METRIC@@ JSON 行。
    static std::string format_metric_line(const ModelTimingSummary& s);

private:
    ModelMetricsRegistry() = default;
};

// RAII 线程局部作用域：标记当前动作的 (task, action)，离开作用域时自动回调刷新并输出汇总。
class ModelMetricsScope {
public:
    using EmitFn = std::function<void(const std::string&)>;

    ModelMetricsScope(std::string task, std::string action, EmitFn emitter = nullptr);
    ~ModelMetricsScope();

    ModelMetricsScope(const ModelMetricsScope&) = delete;
    ModelMetricsScope& operator=(const ModelMetricsScope&) = delete;

    void set_emitter(EmitFn emitter);
    // 幂等刷新当前作用域的 model_inference_summary（析构仅在未 flush 时兜底调用）。
    void flush();

    static std::pair<std::string_view, std::string_view> current_scope() noexcept;

private:
    std::string task_;
    std::string action_;
    std::string prev_task_;
    std::string prev_action_;
    EmitFn emitter_;
    bool active_ = false;
    bool flushed_ = false;
};

} // namespace petit
