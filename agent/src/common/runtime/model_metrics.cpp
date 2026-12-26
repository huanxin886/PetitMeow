#include "petit/model_metrics.hpp"

#include "petit/common/runtime/op_tracer.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/common/runtime/telemetry.hpp"
#include "petit/json_lite.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <tuple>

namespace petit {

namespace {

constexpr std::size_t kMaxLatencySamples = 512;

struct BucketKey {
    std::string task;
    std::string action;
    std::string model;

    bool operator<(const BucketKey& o) const {
        return std::tie(task, action, model) < std::tie(o.task, o.action, o.model);
    }
};

struct BucketState {
    std::uint64_t calls = 0;
    std::uint64_t errors = 0;
    std::uint64_t cold_calls = 0;
    double total_ms = 0.0;
    double min_ms = std::numeric_limits<double>::infinity();
    double max_ms = 0.0;
    std::vector<double> samples;
    std::size_t ring_pos = 0;

    void add(double ms, bool ok, bool is_cold) {
        const double clamped = (std::isfinite(ms) && ms >= 0.0) ? ms : 0.0;
        ++calls;
        if (!ok) ++errors;
        if (is_cold) ++cold_calls;
        total_ms += clamped;
        if (clamped < min_ms) min_ms = clamped;
        if (clamped > max_ms) max_ms = clamped;
        if (samples.size() < kMaxLatencySamples) {
            samples.push_back(clamped);
        } else {
            samples[ring_pos] = clamped;
            ring_pos = (ring_pos + 1u) % kMaxLatencySamples;
        }
    }

    ModelTimingSummary to_summary(const BucketKey& k) const {
        ModelTimingSummary s{};
        s.task = k.task;
        s.action = k.action;
        s.model = k.model;
        s.calls = calls;
        s.errors = errors;
        s.cold_calls = cold_calls;
        s.total_ms = total_ms;
        s.avg_ms = (calls > 0) ? (total_ms / static_cast<double>(calls)) : 0.0;
        s.min_ms = std::isfinite(min_ms) ? min_ms : 0.0;
        s.max_ms = max_ms;
        if (!samples.empty()) {
            std::vector<double> sorted = samples;
            std::sort(sorted.begin(), sorted.end());
            auto pct = [&sorted](double q) -> double {
                const double pos = (q / 100.0) * static_cast<double>(sorted.size() - 1u);
                const auto lo = static_cast<std::size_t>(std::floor(pos));
                const auto hi = static_cast<std::size_t>(std::ceil(pos));
                if (lo == hi) return sorted[lo];
                const double frac = pos - static_cast<double>(lo);
                return sorted[lo] + frac * (sorted[hi] - sorted[lo]);
            };
            s.p50_ms = pct(50.0);
            s.p95_ms = pct(95.0);
        }
        return s;
    }
};

struct RegistryData {
    mutable std::mutex mu;
    std::map<BucketKey, BucketState> buckets;
    std::set<std::string> seen_models;
};

RegistryData& registry_data() {
    static RegistryData data;
    return data;
}

// 缓存 PETIT_MODEL_METRICS / MAAPETIT_MODEL_METRICS 解析结果，消除每帧两次环境变量查询开销。
// -1=未初始化, 0=禁用, 1=启用；reset_for_tests() 时重置以便单测动态切换环境变量。
std::atomic<int> g_metrics_enabled_cache{-1};

bool probe_metrics_enabled_env() noexcept {
    if (const auto v = common::get_runtime_env("PETIT_MODEL_METRICS");
        v.has_value() && *v == "0") {
        return false;
    }
    if (const auto v = common::get_runtime_env("MAAPETIT_MODEL_METRICS");
        v.has_value() && *v == "0") {
        return false;
    }
    return true;
}

// 使用定长 POD 线程局部指针栈替代 thread_local std::string：
// 避免 MinGW UCRT 静态链接下多线程并发退出时触发 __cxa_thread_atexit / run_dtor_list 堆竞态（0xc0000374）。
constexpr std::size_t kMaxMetricsScopeDepth = 16;
struct ScopeSlot {
    const std::string* task = nullptr;
    const std::string* action = nullptr;
};
thread_local std::size_t g_tls_scope_depth = 0;
thread_local ScopeSlot g_tls_scope_stack[kMaxMetricsScopeDepth]{};

double round2(double v) {
    return std::round(v * 100.0) / 100.0;
}

} // namespace

ModelMetricsRegistry& ModelMetricsRegistry::instance() {
    static ModelMetricsRegistry inst;
    return inst;
}

bool ModelMetricsRegistry::is_enabled() noexcept {
    int cached = g_metrics_enabled_cache.load(std::memory_order_relaxed);
    if (cached < 0) {
        cached = probe_metrics_enabled_env() ? 1 : 0;
        g_metrics_enabled_cache.store(cached, std::memory_order_relaxed);
    }
    return cached != 0;
}

void ModelMetricsRegistry::record(std::string_view model, double elapsed_ms, bool ok) {
    if (!is_enabled() || model.empty()) return;
    const auto [task, action] = ModelMetricsScope::current_scope();
    record_scoped(task.empty() ? "global" : task,
                  action.empty() ? "unscoped" : action,
                  model,
                  elapsed_ms,
                  ok);
}

void ModelMetricsRegistry::record_scoped(std::string_view task,
                                         std::string_view action,
                                         std::string_view model,
                                         double elapsed_ms,
                                         bool ok) {
    if (!is_enabled() || model.empty()) return;
    BucketKey key{
        task.empty() ? std::string("global") : std::string(task),
        action.empty() ? std::string("unscoped") : std::string(action),
        std::string(model),
    };
    auto& d = registry_data();
    std::lock_guard<std::mutex> lock(d.mu);
    const bool is_cold = d.seen_models.insert(key.model).second;
    d.buckets[key].add(elapsed_ms, ok, is_cold);
}

std::vector<ModelTimingSummary> ModelMetricsRegistry::flush_action(std::string_view task,
                                                                   std::string_view action) {
    std::vector<ModelTimingSummary> out;
    auto& d = registry_data();
    std::lock_guard<std::mutex> lock(d.mu);
    for (auto it = d.buckets.begin(); it != d.buckets.end();) {
        if (it->first.task == task && it->first.action == action) {
            out.push_back(it->second.to_summary(it->first));
            it = d.buckets.erase(it);
        } else {
            ++it;
        }
    }
    return out;
}

std::vector<ModelTimingSummary> ModelMetricsRegistry::snapshot_all() const {
    std::vector<ModelTimingSummary> out;
    auto& d = registry_data();
    std::lock_guard<std::mutex> lock(d.mu);
    out.reserve(d.buckets.size());
    for (const auto& [k, v] : d.buckets) {
        out.push_back(v.to_summary(k));
    }
    return out;
}

void ModelMetricsRegistry::reset_for_tests() {
    g_metrics_enabled_cache.store(-1, std::memory_order_relaxed);
    auto& d = registry_data();
    std::lock_guard<std::mutex> lock(d.mu);
    d.buckets.clear();
    d.seen_models.clear();
}

std::string ModelMetricsRegistry::format_metric_line(const ModelTimingSummary& s) {
    JsonValue obj = JsonValue::object();
    obj.set("event", "model_inference_summary");
    obj.set("task", s.task);
    obj.set("action", s.action);
    obj.set("model", s.model);
    obj.set("calls", static_cast<std::int64_t>(s.calls));
    obj.set("errors", static_cast<std::int64_t>(s.errors));
    obj.set("cold_calls", static_cast<std::int64_t>(s.cold_calls));
    obj.set("avg_ms", round2(s.avg_ms));
    obj.set("p50_ms", round2(s.p50_ms));
    obj.set("p95_ms", round2(s.p95_ms));
    obj.set("min_ms", round2(s.min_ms));
    obj.set("max_ms", round2(s.max_ms));
    obj.set("total_ms", round2(s.total_ms));
    common::attach_trace_context_fields(obj);
    return common::ProtocolEmitter::format_metric_json(obj);
}

ModelMetricsScope::ModelMetricsScope(std::string task, std::string action, EmitFn emitter)
    : task_(std::move(task)),
      action_(std::move(action)),
      emitter_(std::move(emitter)),
      active_(true),
      flushed_(false) {
    if (g_tls_scope_depth < kMaxMetricsScopeDepth) {
        g_tls_scope_stack[g_tls_scope_depth] = ScopeSlot{&task_, &action_};
    }
    ++g_tls_scope_depth;
}

void ModelMetricsScope::set_emitter(EmitFn emitter) {
    emitter_ = std::move(emitter);
}

void ModelMetricsScope::flush() {
    if (!active_ || flushed_) return;
    if (!emitter_) return;
    flushed_ = true;
    const auto summaries = ModelMetricsRegistry::instance().flush_action(task_, action_);
    for (const auto& s : summaries) {
        emitter_(ModelMetricsRegistry::format_metric_line(s));
    }
}

ModelMetricsScope::~ModelMetricsScope() {
    if (!active_) return;
    if (!flushed_) {
        flush();
    }
    if (g_tls_scope_depth > 0) {
        --g_tls_scope_depth;
        if (g_tls_scope_depth < kMaxMetricsScopeDepth) {
            g_tls_scope_stack[g_tls_scope_depth] = ScopeSlot{};
        }
    }
}

std::pair<std::string_view, std::string_view> ModelMetricsScope::current_scope() noexcept {
    if (g_tls_scope_depth == 0) {
        return {{}, {}};
    }
    const std::size_t idx = std::min(g_tls_scope_depth, kMaxMetricsScopeDepth) - 1u;
    const ScopeSlot& slot = g_tls_scope_stack[idx];
    return {
        slot.task != nullptr ? std::string_view(*slot.task) : std::string_view{},
        slot.action != nullptr ? std::string_view(*slot.action) : std::string_view{},
    };
}

} // namespace petit
