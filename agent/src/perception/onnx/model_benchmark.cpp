#include "petit/model_benchmark.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_probe.hpp"

namespace petit {
namespace {

double round3(double v) noexcept {
    if (!std::isfinite(v)) {
        return 0.0;
    }
    return std::round(v * 1000.0) / 1000.0;
}

double linear_percentile_sorted(const std::vector<double>& sorted, double fraction) noexcept {
    if (sorted.empty()) {
        return 0.0;
    }
    if (sorted.size() == 1u) {
        return sorted[0];
    }
    const double clamped = std::clamp(fraction, 0.0, 1.0);
    const double pos = static_cast<double>(sorted.size() - 1u) * clamped;
    const auto lower = static_cast<std::size_t>(std::floor(pos));
    const auto upper = static_cast<std::size_t>(std::ceil(pos));
    if (lower == upper) {
        return sorted[lower];
    }
    const double weight = pos - static_cast<double>(lower);
    return sorted[lower] * (1.0 - weight) + sorted[upper] * weight;
}

bool is_ascii_alpha(unsigned char ch) noexcept {
    return (ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z');
}

bool is_ascii_alnum(unsigned char ch) noexcept {
    return is_ascii_alpha(ch) || (ch >= '0' && ch <= '9');
}

bool is_path_hard_delim(unsigned char ch) noexcept {
    return ch == '\r' || ch == '\n' || ch == '"' || ch == '<' || ch == '>' || ch == '|' ||
           ch == ',' || ch == ';' || ch == ')' || ch == ']' || ch == '}';
}

// 扫描路径尾部：引号包裹时允许内部空格直到对应闭合引号；未包裹时支持 O'Neil 内部撇号，
// 并对 Windows/UNC 路径延续包含 '\' 的含空格目录段（如 C:\Program Files\App\m.onnx）。
std::size_t scan_path_end(std::string_view text,
                          std::size_t start,
                          char enclosing_quote,
                          bool allow_windows_space_continuation) noexcept {
    const std::size_t n = text.size();
    std::size_t i = start;
    while (i < n) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        if (ch == '\r' || ch == '\n' || ch == '<' || ch == '>' || ch == '|') {
            break;
        }
        if (enclosing_quote != '\0') {
            if (text[i] == enclosing_quote) {
                // 仅当单引号紧贴非空白字符（如 O'Neil）时视为路径内部撇号，否则为闭合引号。
                if (enclosing_quote == '\'' && (i + 1u) < n &&
                    !common::is_ascii_space(static_cast<unsigned char>(text[i + 1u])) &&
                    !is_path_hard_delim(static_cast<unsigned char>(text[i + 1u])) &&
                    text[i + 1u] != ':') {
                    ++i;
                    continue;
                }
                break;
            }
            if (ch == '"') {
                break;
            }
            ++i;
            continue;
        }

        if (is_path_hard_delim(ch)) {
            break;
        }
        if (ch == '\'') {
            if ((i + 1u) < n && !common::is_ascii_space(static_cast<unsigned char>(text[i + 1u])) &&
                !is_path_hard_delim(static_cast<unsigned char>(text[i + 1u]))) {
                ++i;
                continue;
            }
            break;
        }
        // 路径末尾紧跟 ": " 或行尾 ':' 通常是报错分隔符（如 /a/b.onnx: not found），保留 ':'。
        if (ch == ':' && i > start) {
            if ((i + 1u) >= n || common::is_ascii_space(static_cast<unsigned char>(text[i + 1u]))) {
                break;
            }
        }
        if (common::is_ascii_space(ch)) {
            if (allow_windows_space_continuation) {
                std::size_t probe = i;
                while (probe < n && (text[probe] == ' ' || text[probe] == '\t')) {
                    ++probe;
                }
                bool next_token_has_backslash = false;
                while (probe < n) {
                    const unsigned char pc = static_cast<unsigned char>(text[probe]);
                    if (common::is_ascii_space(pc) || is_path_hard_delim(pc) || pc == '\'') {
                        break;
                    }
                    if (pc == '\\') {
                        next_token_has_backslash = true;
                        break;
                    }
                    ++probe;
                }
                if (next_token_has_backslash) {
                    ++i;
                    continue;
                }
            }
            break;
        }
        ++i;
    }
    return i;
}

std::string redact_absolute_paths(std::string_view text) {
    const std::size_t n = text.size();
    std::string out;
    out.reserve(n);
    std::size_t i = 0u;
    while (i < n) {
        const unsigned char ch = static_cast<unsigned char>(text[i]);
        const char prev_quote = (i > 0u && (text[i - 1u] == '"' || text[i - 1u] == '\'')) ? text[i - 1u] : '\0';

        // 1. Windows 盘符绝对路径：[A-Za-z]:[\/]...，前导不得为 ASCII 字母或数字。
        if (is_ascii_alpha(ch) && (i + 2u) < n && text[i + 1u] == ':' &&
            (text[i + 2u] == '\\' || text[i + 2u] == '/')) {
            const bool prev_blocks = (i > 0u) && is_ascii_alnum(static_cast<unsigned char>(text[i - 1u]));
            if (!prev_blocks) {
                const std::size_t end = scan_path_end(
                    text, i + 3u, prev_quote, /*allow_windows_space_continuation=*/true);
                out.append("<path>");
                i = end;
                continue;
            }
        }

        // 2. Windows UNC 路径：\\server\share...
        if (ch == '\\' && (i + 2u) < n && text[i + 1u] == '\\') {
            const unsigned char next = static_cast<unsigned char>(text[i + 2u]);
            if (!common::is_ascii_space(next) && !is_path_hard_delim(next) && next != '\\') {
                const std::size_t end = scan_path_end(
                    text, i + 2u, prev_quote, /*allow_windows_space_continuation=*/true);
                out.append("<path>");
                i = end;
                continue;
            }
        }

        // 3. POSIX 绝对路径：/...，前导不得为 ASCII 字母/数字/_/./:/斜杠（CJK 字节 >= 0x80 允许紧邻），
        // 且 '/' 后必须紧跟有效路径字符（排除孤立 '/' 或 "A / B"）。
        if (ch == '/' && (i + 1u) < n) {
            const unsigned char next = static_cast<unsigned char>(text[i + 1u]);
            const bool valid_start = !common::is_ascii_space(next) && !is_path_hard_delim(next) &&
                                     next != '/' && next != '\'' && next != ':';
            bool prev_blocks = false;
            if (i > 0u) {
                const unsigned char prev = static_cast<unsigned char>(text[i - 1u]);
                prev_blocks = is_ascii_alnum(prev) || prev == '_' || prev == '.' || prev == ':' || prev == '/';
            }
            if (valid_start && !prev_blocks) {
                const std::size_t end = scan_path_end(
                    text, i + 1u, prev_quote, /*allow_windows_space_continuation=*/false);
                out.append("<path>");
                i = end;
                continue;
            }
        }

        out.push_back(text[i]);
        ++i;
    }
    return out;
}

// 仅在基准加载 XNNPACK 会话的极短临界区内临时放开进程托管 XNNPACK 开关，
// 析构时仅精准还原或擦除这两个键，绝不调用 clear_managed_runtime_env() 误伤其它无关托管键。
class ScopedXnnpackBenchmarkEnv {
public:
    explicit ScopedXnnpackBenchmarkEnv(bool enable_xnnpack)
        : active_(enable_xnnpack) {
        if (!active_) {
            return;
        }
        lock_ = std::unique_lock<std::mutex>(env_mutex());
        had_managed_enable_ =
            common::try_get_managed_runtime_env("PETIT_ORT_ENABLE_XNNPACK", prev_enable_);
        had_managed_disable_ =
            common::try_get_managed_runtime_env("PETIT_ORT_DISABLE_XNNPACK", prev_disable_);
        common::patch_managed_runtime_env({
            {"PETIT_ORT_ENABLE_XNNPACK", std::string("1")},
            {"PETIT_ORT_DISABLE_XNNPACK", std::nullopt},
        });
    }

    ~ScopedXnnpackBenchmarkEnv() {
        if (!active_) {
            return;
        }
        std::map<std::string, std::optional<std::string>> restore_updates;
        if (had_managed_enable_) {
            restore_updates.emplace("PETIT_ORT_ENABLE_XNNPACK", prev_enable_);
        }
        if (had_managed_disable_) {
            restore_updates.emplace("PETIT_ORT_DISABLE_XNNPACK", prev_disable_);
        }
        if (!restore_updates.empty()) {
            common::patch_managed_runtime_env(restore_updates);
        }
        if (!had_managed_enable_ && !had_managed_disable_) {
            common::erase_managed_runtime_env_keys(
                {"PETIT_ORT_ENABLE_XNNPACK", "PETIT_ORT_DISABLE_XNNPACK"});
        } else if (!had_managed_enable_) {
            common::erase_managed_runtime_env_keys({"PETIT_ORT_ENABLE_XNNPACK"});
        } else if (!had_managed_disable_) {
            common::erase_managed_runtime_env_keys({"PETIT_ORT_DISABLE_XNNPACK"});
        }
    }

    ScopedXnnpackBenchmarkEnv(const ScopedXnnpackBenchmarkEnv&) = delete;
    ScopedXnnpackBenchmarkEnv& operator=(const ScopedXnnpackBenchmarkEnv&) = delete;

private:
    static std::mutex& env_mutex() {
        static std::mutex mu;
        return mu;
    }

    bool active_ = false;
    bool had_managed_enable_ = false;
    bool had_managed_disable_ = false;
    std::optional<std::string> prev_enable_;
    std::optional<std::string> prev_disable_;
    std::unique_lock<std::mutex> lock_;
};

const char* execution_provider_name(ActiveExecutionProvider ep) noexcept {
    switch (ep) {
    case ActiveExecutionProvider::Xnnpack:
        return "XnnpackExecutionProvider";
    case ActiveExecutionProvider::Ncnn:
        return "NcnnExecutionProvider";
    case ActiveExecutionProvider::BuiltinTiny:
        return "BuiltinTinyExecutionProvider";
    case ActiveExecutionProvider::Cpu:
    default:
        return "CPUExecutionProvider";
    }
}

} // namespace

namespace detail {

// 仅供离线单测演练 ScopedXnnpackBenchmarkEnv 析构精确还原逻辑（不扩展公共头文件 ABI）。
void run_in_scoped_xnnpack_benchmark_env_for_test(bool enable_xnnpack,
                                                  void (*body)(void*),
                                                  void* ctx) {
    ScopedXnnpackBenchmarkEnv guard(enable_xnnpack);
    if (body != nullptr) {
        body(ctx);
    }
}

} // namespace detail

BenchmarkGrade grade_combined_p50_ms(double combined_p50_ms) noexcept {
    if (!std::isfinite(combined_p50_ms)) {
        return BenchmarkGrade::Slow;
    }
    if (combined_p50_ms <= kBenchmarkGradeExcellentMaxMs) {
        return BenchmarkGrade::Excellent;
    }
    if (combined_p50_ms <= kBenchmarkGradeGoodMaxMs) {
        return BenchmarkGrade::Good;
    }
    if (combined_p50_ms <= kBenchmarkGradeFairMaxMs) {
        return BenchmarkGrade::Fair;
    }
    return BenchmarkGrade::Slow;
}

const char* benchmark_grade_to_string(BenchmarkGrade grade) noexcept {
    switch (grade) {
    case BenchmarkGrade::Excellent: return "excellent";
    case BenchmarkGrade::Good: return "good";
    case BenchmarkGrade::Fair: return "fair";
    case BenchmarkGrade::Slow:
    default: return "slow";
    }
}

const char* benchmark_grade_to_zh(BenchmarkGrade grade) noexcept {
    switch (grade) {
    case BenchmarkGrade::Excellent: return "优秀";
    case BenchmarkGrade::Good: return "良好";
    case BenchmarkGrade::Fair: return "一般";
    case BenchmarkGrade::Slow:
    default: return "偏慢";
    }
}

LatencySummary summarize_latency_samples(const std::vector<double>& samples) {
    LatencySummary out{};
    if (samples.empty()) {
        return out;
    }
    std::vector<double> ordered;
    ordered.reserve(samples.size());
    double sum = 0.0;
    for (double v : samples) {
        if (std::isfinite(v)) {
            ordered.push_back(v);
            sum += v;
        }
    }
    if (ordered.empty()) {
        return out;
    }
    std::sort(ordered.begin(), ordered.end());
    out.mean_ms = sum / static_cast<double>(ordered.size());
    out.min_ms = ordered.front();
    out.max_ms = ordered.back();
    out.p50_ms = linear_percentile_sorted(ordered, 0.50);
    out.p95_ms = linear_percentile_sorted(ordered, 0.95);
    out.p99_ms = linear_percentile_sorted(ordered, 0.99);
    return out;
}

std::string sanitize_benchmark_error(std::string_view raw) {
    if (raw.empty()) {
        return {};
    }
    const std::string single = common::sanitize_single_line(raw);
    const std::string path_redacted = redact_absolute_paths(single);
    const std::string secret_redacted = common::sanitize_sensitive_text(path_redacted);
    return std::string(common::trim_ascii_view(secret_redacted));
}

std::vector<float> make_deterministic_benchmark_input(std::size_t element_count, std::uint64_t seed) {
    std::vector<float> out(element_count, 0.0f);
    // SplitMix64 取高 24 位尾数映射到 [0, 1)，保证 GCC/Clang/MSVC 与 Android NDK 位级完全一致。
    std::uint64_t state = seed;
    constexpr float kInv2Pow24 = 1.0f / 16777216.0f;
    for (std::size_t i = 0u; i < element_count; ++i) {
        state += 0x9E3779B97F4A7C15ULL;
        std::uint64_t z = state;
        z = (z ^ (z >> 30u)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27u)) * 0x94D049BB133111EBULL;
        z = z ^ (z >> 31u);
        out[i] = static_cast<float>(z >> 40u) * kInv2Pow24;
    }
    return out;
}

JsonValue ModelBenchmarkMetrics::to_json_value() const {
    JsonValue obj = JsonValue::object();
    obj.set("schema_version", kBenchmarkSchemaVersion);
    obj.set("ok", ok());
    obj.set("load_ms", round3(load_ms));
    obj.set("mean_ms", round3(mean_ms));
    obj.set("p50_ms", round3(p50_ms));
    obj.set("p95_ms", round3(p95_ms));
    obj.set("p99_ms", round3(p99_ms));
    obj.set("min_ms", round3(min_ms));
    obj.set("max_ms", round3(max_ms));
    obj.set("requested_backend", requested_backend);
    obj.set("actual_backend", actual_backend);
    obj.set("execution_provider", execution_provider);
    obj.set("fallback_to_cpu", fallback_to_cpu);
    obj.set("fallback_reason", sanitize_benchmark_error(fallback_reason));
    obj.set("error_code", error_code);
    return obj;
}

std::string ModelBenchmarkMetrics::to_json() const {
    return to_json_value().dump();
}

std::string to_json(const ModelBenchmarkMetrics& metrics) {
    return metrics.to_json();
}

JsonValue ModelBenchmarkReport::to_json_value() const {
    JsonValue obj = JsonValue::object();
    obj.set("schema_version", schema_version);
    obj.set("tool", "petit.benchmark");
    obj.set("ok", ok);
    if (!error_code.empty()) {
        obj.set("error_code", error_code);
    }
    if (!error.empty()) {
        obj.set("error", sanitize_benchmark_error(error));
    }
    obj.set("iterations", iterations);
    obj.set("warmup", warmup);

    JsonValue arr = JsonValue::array();
    for (const auto& entry : entries) {
        JsonValue item = entry.metrics.to_json_value();
        item.set("model_key", entry.model_key);
        arr.push_back(std::move(item));
    }
    obj.set("models", std::move(arr));

    JsonValue thresholds = JsonValue::object();
    thresholds.set("excellent", kBenchmarkGradeExcellentMaxMs);
    thresholds.set("good", kBenchmarkGradeGoodMaxMs);
    thresholds.set("fair", kBenchmarkGradeFairMaxMs);
    obj.set("thresholds_ms", std::move(thresholds));

    if (combined_p50_ms.has_value() && std::isfinite(*combined_p50_ms)) {
        const BenchmarkGrade grade = grade_combined_p50_ms(*combined_p50_ms);
        obj.set("combined_p50_ms", round3(*combined_p50_ms));
        obj.set("grade", benchmark_grade_to_string(grade));
        obj.set("grade_zh", benchmark_grade_to_zh(grade));
    }
    return obj;
}

std::string ModelBenchmarkReport::to_json() const {
    return to_json_value().dump();
}

ModelBenchmarkMetrics run_model_benchmark_onnx(const std::filesystem::path& model_path,
                                               const ModelBenchmarkOptions& options) {
    ModelBenchmarkMetrics metrics{};
    const std::string normalized_backend =
        common::to_lower_ascii(common::trim_ascii_view(options.requested_backend));
    metrics.requested_backend = normalized_backend.empty() ? std::string("cpu") : normalized_backend;

    if (metrics.requested_backend != "cpu" && metrics.requested_backend != "xnnpack") {
        metrics.error_code = "UNSUPPORTED_BACKEND";
        return metrics;
    }
    if (options.iterations < 1) {
        metrics.error_code = "INVALID_ITERATIONS";
        return metrics;
    }
    if (options.warmup < 0) {
        metrics.error_code = "INVALID_WARMUP";
        return metrics;
    }
    if (model_path.empty()) {
        metrics.error_code = "MODEL_MISSING";
        return metrics;
    }
    if (!OrtRuntime::instance().available()) {
        metrics.error_code = "ORT_UNAVAILABLE";
        return metrics;
    }

    std::error_code ec;
    if (!std::filesystem::is_regular_file(model_path, ec) || ec) {
        metrics.error_code = "MODEL_MISSING";
        return metrics;
    }
    const auto file_bytes = std::filesystem::file_size(model_path, ec);
    if (ec || file_bytes == 0u) {
        metrics.error_code = "MODEL_EMPTY";
        return metrics;
    }

    const bool want_xnnpack = (metrics.requested_backend == "xnnpack");
    const int threads = std::max(1, options.intra_threads);
    std::string probe_skip_reason;
    if (want_xnnpack) {
        (void)should_use_xnnpack_for_model(model_path, &probe_skip_reason);
    }

    // 单模型作用域隔离：离开本块自动析构 OrtSession，保证连续测多模型时不堆积会话内存。
    {
        OrtSession session;
        const auto load_t0 = std::chrono::steady_clock::now();
        Result<void> load_res = Result<void>::failure("uninitialized");
        {
            ScopedXnnpackBenchmarkEnv env_guard(want_xnnpack);
            load_res = session.load_result(
                model_path,
                threads,
                want_xnnpack ? InferenceEp::Auto : InferenceEp::Cpu,
                /*allow_ep_fallback=*/true);
        }
        const auto load_t1 = std::chrono::steady_clock::now();
        metrics.load_ms = std::max(0.0, std::chrono::duration<double, std::milli>(load_t1 - load_t0).count());

        if (!load_res.ok() || !session.loaded()) {
            metrics.error_code = "SESSION_LOAD_FAILED";
            const std::string clean_err = sanitize_benchmark_error(load_res.error);
            if (!clean_err.empty()) {
                perception::onnx::ModelDiagnostics::instance().emit_log(
                    common::LogLevel::Warn,
                    "[benchmark] model session load failed: " + clean_err);
            }
            return metrics;
        }

        const ActiveExecutionProvider ep = session.active_ep();
        metrics.actual_backend = active_ep_to_string(ep);
        metrics.execution_provider = execution_provider_name(ep);
        if (want_xnnpack && ep != ActiveExecutionProvider::Xnnpack) {
            metrics.fallback_to_cpu = true;
            metrics.fallback_reason =
                probe_skip_reason.empty() ? std::string("xnnpack_init_failed")
                                          : sanitize_benchmark_error(probe_skip_reason);
        }

        const std::string in_name = session.input_name(0u);
        const std::string out_name = session.output_name(0u);
        std::vector<std::int64_t> shape =
            options.input_shape.empty() ? session.input_shape(0u) : options.input_shape;
        if (in_name.empty() || out_name.empty() || shape.empty()) {
            metrics.error_code = "INVALID_MODEL_IO";
            return metrics;
        }

        std::size_t elem_count = 1u;
        for (std::int64_t& dim : shape) {
            if (dim <= 0) {
                dim = 1;
            }
            const auto udim = static_cast<std::size_t>(dim);
            if (elem_count > std::numeric_limits<std::size_t>::max() / udim) {
                metrics.error_code = "INVALID_MODEL_IO";
                return metrics;
            }
            elem_count *= udim;
        }
        if (elem_count == 0u || elem_count > std::numeric_limits<std::size_t>::max() / sizeof(float)) {
            metrics.error_code = "INVALID_MODEL_IO";
            return metrics;
        }

        const std::vector<float> input = make_deterministic_benchmark_input(elem_count, /*seed=*/0u);
        std::vector<float> out_buf;
        std::vector<std::int64_t> out_shape;

        for (int w = 0; w < options.warmup; ++w) {
            const auto wr = session.run_float_into_result(
                in_name.c_str(), input.data(), shape, out_name.c_str(), out_buf, out_shape);
            if (!wr.ok()) {
                metrics.error_code = "INFERENCE_FAILED";
                const std::string clean_err = sanitize_benchmark_error(wr.error);
                if (!clean_err.empty()) {
                    perception::onnx::ModelDiagnostics::instance().emit_log(
                        common::LogLevel::Warn,
                        "[benchmark] warmup inference failed: " + clean_err);
                }
                return metrics;
            }
        }

        std::vector<double> timings;
        timings.reserve(static_cast<std::size_t>(options.iterations));
        for (int it = 0; it < options.iterations; ++it) {
            const auto t0 = std::chrono::steady_clock::now();
            const auto rr = session.run_float_into_result(
                in_name.c_str(), input.data(), shape, out_name.c_str(), out_buf, out_shape);
            const auto t1 = std::chrono::steady_clock::now();
            if (!rr.ok()) {
                metrics.error_code = "INFERENCE_FAILED";
                const std::string clean_err = sanitize_benchmark_error(rr.error);
                if (!clean_err.empty()) {
                    perception::onnx::ModelDiagnostics::instance().emit_log(
                        common::LogLevel::Warn,
                        "[benchmark] timed inference failed: " + clean_err);
                }
                return metrics;
            }
            timings.push_back(std::max(0.0, std::chrono::duration<double, std::milli>(t1 - t0).count()));
        }

        const LatencySummary stats = summarize_latency_samples(timings);
        metrics.mean_ms = stats.mean_ms;
        metrics.p50_ms = stats.p50_ms;
        metrics.p95_ms = stats.p95_ms;
        metrics.p99_ms = stats.p99_ms;
        metrics.min_ms = stats.min_ms;
        metrics.max_ms = stats.max_ms;
        session.reset();
    }

    return metrics;
}

ModelBenchmarkMetrics run_model_benchmark_onnx(const std::filesystem::path& model_path,
                                               std::string_view requested_backend,
                                               int iterations,
                                               int warmup,
                                               int intra_threads,
                                               const std::vector<std::int64_t>& input_shape) {
    ModelBenchmarkOptions opts{};
    opts.requested_backend = std::string(requested_backend);
    opts.iterations = iterations;
    opts.warmup = warmup;
    opts.intra_threads = intra_threads;
    opts.input_shape = input_shape;
    return run_model_benchmark_onnx(model_path, opts);
}

ModelBenchmarkReport run_onnx_models_benchmark_dir(const std::filesystem::path& models_dir,
                                                   int intra_threads,
                                                   int warmup,
                                                   int iterations,
                                                   std::string_view requested_backend) {
    ModelBenchmarkReport report{};
    report.iterations = std::clamp(iterations, 1, 200);
    report.warmup = std::clamp(warmup, 0, 100);
    const int safe_threads = std::clamp(intra_threads, 1, 16);

    if (models_dir.empty()) {
        report.ok = false;
        report.error_code = "MODELS_DIR_EMPTY";
        report.error = "models_dir is empty";
        return report;
    }

    std::error_code ec;
    if (!std::filesystem::exists(models_dir, ec) || ec || !std::filesystem::is_directory(models_dir, ec) || ec) {
        report.ok = false;
        report.error_code = "MODELS_DIR_NOT_FOUND";
        report.error = "models directory does not exist";
        return report;
    }

    if (!OrtRuntime::instance().available()) {
        report.ok = false;
        report.error_code = "ORT_UNAVAILABLE";
        report.error = "ONNX Runtime library is not loaded";
        return report;
    }

    // 优先定位项目现役主力 ONNX 模型（优先 *_int8.onnx，未找到再回退 FP 模型）。
    struct KnownModelSpec {
        const char* key;
        std::array<const char*, 4> candidates;
    };
    static constexpr std::array<KnownModelSpec, 8> kKnownModels = {{
        {"fish_det", {"fish_det_int8.onnx", "fish_det.onnx", "coastal/fish_det_int8.onnx", "coastal/fish_det.onnx"}},
        {"inland_seg_v7", {"inland/inland_seg_v7_int8.onnx", "inland/inland_seg_v7.onnx", "inland_seg_v7_int8.onnx", "inland_seg_v7.onnx"}},
        {"coastal_seg", {"coastal/coastal_seg_int8.onnx", "coastal/coastal_seg.onnx", "coastal_seg_int8.onnx", "coastal_seg.onnx"}},
        {"beach_seg", {"coastal/beach_seg_int8.onnx", "coastal/beach_seg.onnx", "beach_seg_int8.onnx", "beach_seg.onnx"}},
        {"chop_tile_seg", {"woodcutting/chop_tile_seg_int8.onnx", "woodcutting/chop_tile_seg.onnx", "chop_tile_seg_int8.onnx", "chop_tile_seg.onnx"}},
        {"chop_viewgen_seg", {"woodcutting/chop_viewgen_seg_int8.onnx", "woodcutting/chop_viewgen_seg.onnx", "chop_viewgen_seg_int8.onnx", "chop_viewgen_seg.onnx"}},
        {"reticle_cls", {"coastal/reticle_cls.onnx", "reticle_cls.onnx", nullptr, nullptr}},
        {"backpack_item_embed", {"mobile_exp/backpack_item_embed.onnx", "backpack_item_embed.onnx", nullptr, nullptr}},
    }};

    std::vector<std::pair<std::string, std::filesystem::path>> targets;
    for (const auto& spec : kKnownModels) {
        for (const char* rel : spec.candidates) {
            if (rel == nullptr) continue;
            const std::filesystem::path cand = models_dir / rel;
            std::error_code fec;
            if (std::filesystem::is_regular_file(cand, fec) && !fec) {
                targets.emplace_back(spec.key, cand);
                break;
            }
        }
    }

    // 若目录中无标准目录结构（如单测或自定义目录），回退扫描最多 16 个 *.onnx 文件。
    if (targets.empty()) {
        std::vector<std::filesystem::path> found;
        auto scan_dir = [&](const std::filesystem::path& dir) {
            std::error_code it_ec;
            for (const auto& entry : std::filesystem::directory_iterator(dir, it_ec)) {
                if (it_ec) break;
                std::error_code st_ec;
                if (entry.is_regular_file(st_ec) && !st_ec) {
                    const std::string ext = common::to_lower_ascii(entry.path().extension().string());
                    if (ext == ".onnx") {
                        found.push_back(entry.path());
                    }
                }
            }
        };
        scan_dir(models_dir);
        std::error_code sub_ec;
        for (const auto& entry : std::filesystem::directory_iterator(models_dir, sub_ec)) {
            if (sub_ec) break;
            std::error_code st_ec;
            if (entry.is_directory(st_ec) && !st_ec) {
                scan_dir(entry.path());
            }
        }
        std::sort(found.begin(), found.end());
        if (found.size() > 16u) {
            found.resize(16u);
        }
        for (const auto& p : found) {
            targets.emplace_back(p.stem().string(), p);
        }
    }

    if (targets.empty()) {
        report.ok = false;
        report.error_code = "NO_MODELS_FOUND";
        report.error = "no .onnx model files found in models_dir";
        return report;
    }

    ModelBenchmarkOptions opts{};
    opts.requested_backend = requested_backend.empty() ? std::string("xnnpack") : std::string(requested_backend);
    opts.iterations = report.iterations;
    opts.warmup = report.warmup;
    opts.intra_threads = safe_threads;

    std::map<std::string, double> ok_p50_by_key;
    std::vector<double> ok_p50_order;
    for (const auto& [key, path] : targets) {
        ModelBenchmarkMetrics m = run_model_benchmark_onnx(path, opts);
        if (m.ok()) {
            ok_p50_by_key[key] = m.p50_ms;
            ok_p50_order.push_back(m.p50_ms);
        }
        report.entries.push_back(ModelBenchmarkEntry{key, std::move(m)});
    }

    // 合并 p50 评级：优先采用鱼塘双主力模型（fish_det + inland_seg_v7），其次海岸双模型或首个/前两个可用模型。
    if (ok_p50_by_key.count("fish_det") && ok_p50_by_key.count("inland_seg_v7")) {
        report.combined_p50_ms = ok_p50_by_key["fish_det"] + ok_p50_by_key["inland_seg_v7"];
    } else if (ok_p50_by_key.count("fish_det") && ok_p50_by_key.count("coastal_seg")) {
        report.combined_p50_ms = ok_p50_by_key["fish_det"] + ok_p50_by_key["coastal_seg"];
    } else if (ok_p50_order.size() >= 2u) {
        report.combined_p50_ms = ok_p50_order[0] + ok_p50_order[1];
    } else if (ok_p50_order.size() == 1u) {
        report.combined_p50_ms = ok_p50_order[0];
    }

    report.ok = !ok_p50_order.empty();
    if (!report.ok) {
        report.error_code = "ALL_MODELS_FAILED";
        report.error = "all discovered ONNX models failed to benchmark";
    }
    return report;
}

} // namespace petit
