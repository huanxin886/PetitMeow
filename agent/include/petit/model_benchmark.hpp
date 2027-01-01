#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/json_lite.hpp"

namespace petit {

// PR #1649 模型推理基准报告协议版本与默认采样次数。
inline constexpr int kBenchmarkSchemaVersion = 1;
inline constexpr int kDefaultBenchmarkIterations = 20;
inline constexpr int kDefaultBenchmarkWarmup = 3;

// 鱼塘双模型合并 p50 参考评级阈值（ms）：仅作设备间原始推理速度横向参照。
inline constexpr double kBenchmarkGradeExcellentMaxMs = 40.0;
inline constexpr double kBenchmarkGradeGoodMaxMs = 75.0;
inline constexpr double kBenchmarkGradeFairMaxMs = 120.0;

enum class BenchmarkGrade : std::uint8_t {
    Excellent = 0,
    Good = 1,
    Fair = 2,
    Slow = 3,
};

[[nodiscard]] BenchmarkGrade grade_combined_p50_ms(double combined_p50_ms) noexcept;
[[nodiscard]] const char* benchmark_grade_to_string(BenchmarkGrade grade) noexcept;
[[nodiscard]] const char* benchmark_grade_to_zh(BenchmarkGrade grade) noexcept;

// 延迟样本统计摘要（毫秒，分位数采用与 numpy/upstream 一致的线性插值算法）。
struct LatencySummary {
    double mean_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double min_ms = 0.0;
    double max_ms = 0.0;
};

[[nodiscard]] LatencySummary summarize_latency_samples(const std::vector<double>& samples);

// 脱敏基准测试报错文本：剥离 Windows 盘符路径、UNC 路径与 POSIX 绝对路径（替换为 <path>），
// 并压缩换行与敏感凭据，避免本机目录结构泄漏至日志或前端报告。
[[nodiscard]] std::string sanitize_benchmark_error(std::string_view raw);

// 生成确定性 [0, 1) float32 测试输入张量（默认 seed=0，跨编译器/STL 位级一致）。
[[nodiscard]] std::vector<float> make_deterministic_benchmark_input(std::size_t element_count,
                                                                    std::uint64_t seed = 0u);

// 单模型推理基准结果（含 CPU / XNNPACK 实际生效 EP、回退诊断与 schema v1 序列化）。
struct ModelBenchmarkMetrics {
    double load_ms = 0.0;
    double mean_ms = 0.0;
    double p50_ms = 0.0;
    double p95_ms = 0.0;
    double p99_ms = 0.0;
    double min_ms = 0.0;
    double max_ms = 0.0;
    std::string requested_backend;
    std::string actual_backend;
    std::string execution_provider;
    bool fallback_to_cpu = false;
    std::string fallback_reason;
    std::string error_code;

    [[nodiscard]] bool ok() const noexcept { return error_code.empty(); }
    [[nodiscard]] JsonValue to_json_value() const;
    [[nodiscard]] std::string to_json() const;
};

[[nodiscard]] std::string to_json(const ModelBenchmarkMetrics& metrics);

struct ModelBenchmarkOptions {
    std::string requested_backend = "cpu"; // "cpu" | "xnnpack"
    int iterations = kDefaultBenchmarkIterations;
    int warmup = kDefaultBenchmarkWarmup;
    int intra_threads = 2;
    // 可选显式输入形状；为空时自动读取模型 input_shape(0) 并将动态维度 <= 0 归一化为 1。
    std::vector<std::int64_t> input_shape;
};

// 对单个 ONNX 模型执行 CPU 或 XNNPACK 作用域内单模型隔离基准测试（退出作用域立即销毁会话）。
// 若当前宿主未加载 ONNX Runtime 动态库，安全返回 error_code == "ORT_UNAVAILABLE"。
[[nodiscard]] ModelBenchmarkMetrics run_model_benchmark_onnx(
    const std::filesystem::path& model_path,
    const ModelBenchmarkOptions& options = {});

[[nodiscard]] ModelBenchmarkMetrics run_model_benchmark_onnx(
    const std::filesystem::path& model_path,
    std::string_view requested_backend,
    int iterations = kDefaultBenchmarkIterations,
    int warmup = kDefaultBenchmarkWarmup,
    int intra_threads = 2,
    const std::vector<std::int64_t>& input_shape = {});

struct ModelBenchmarkEntry {
    std::string model_key;
    ModelBenchmarkMetrics metrics;
};

// 多模型汇总基准报告（schema v1）。
struct ModelBenchmarkReport {
    int schema_version = kBenchmarkSchemaVersion;
    int iterations = kDefaultBenchmarkIterations;
    int warmup = kDefaultBenchmarkWarmup;
    bool ok = true;
    std::string error_code;
    std::string error;
    std::vector<ModelBenchmarkEntry> entries;
    std::optional<double> combined_p50_ms;

    [[nodiscard]] JsonValue to_json_value() const;
    [[nodiscard]] std::string to_json() const;
};

// 扫描指定模型目录并逐个执行作用域隔离 ONNX 推理基准测试（优先 *_int8.onnx，自动汇总 combined_p50_ms 与评级）。
[[nodiscard]] ModelBenchmarkReport run_onnx_models_benchmark_dir(
    const std::filesystem::path& models_dir,
    int intra_threads = 2,
    int warmup = kDefaultBenchmarkWarmup,
    int iterations = kDefaultBenchmarkIterations,
    std::string_view requested_backend = "xnnpack");

} // namespace petit
