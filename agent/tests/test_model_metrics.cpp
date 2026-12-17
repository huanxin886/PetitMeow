#include "petit/model_metrics.hpp"
#include "petit/json_lite.hpp"

#include <cmath>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {

void expect(bool cond, const std::string& msg) {
    if (!cond) throw std::runtime_error(msg);
}

void test_bucketing_and_percentiles() {
    auto& reg = petit::ModelMetricsRegistry::instance();
    reg.reset_for_tests();

    // 20 次样本：10, 20, ..., 200 ms；第 1 次记为 cold_calls=1，含 2 次错误。
    for (int i = 1; i <= 20; ++i) {
        reg.record_scoped("PetitCoastalFishing", "PetitCoastalFishing", "fish_det",
                          static_cast<double>(i * 10), i % 10 != 0);
    }
    reg.record_scoped("PetitCoastalFishing", "PetitCoastalFishing", "coastal_seg", 15.0, true);
    reg.record_scoped("PetitFixedFishing", "PetitFixedFishing", "fish_det", 5.0, true);

    const auto coastal = reg.flush_action("PetitCoastalFishing", "PetitCoastalFishing");
    expect(coastal.size() == 2u, "expected 2 model buckets for coastal action");

    const auto& seg = coastal[0];
    const auto& det = coastal[1];
    expect(seg.model == "coastal_seg" && seg.calls == 1u && seg.cold_calls == 1u, "coastal_seg bucket mismatch");
    expect(det.model == "fish_det" && det.calls == 20u && det.errors == 2u && det.cold_calls == 1u,
           "fish_det count/error/cold mismatch");
    expect(std::abs(det.avg_ms - 105.0) < 1e-6, "fish_det avg_ms mismatch");
    expect(std::abs(det.p50_ms - 105.0) < 1e-6, "fish_det p50_ms mismatch");
    expect(det.p95_ms >= 190.0 && det.p95_ms <= 200.0, "fish_det p95_ms out of range");
    expect(std::abs(det.max_ms - 200.0) < 1e-6, "fish_det max_ms mismatch");

    // flush 后同桶应清空，而其他动作桶不受影响。
    expect(reg.flush_action("PetitCoastalFishing", "PetitCoastalFishing").empty(), "coastal bucket not cleared");
    const auto fixed = reg.flush_action("PetitFixedFishing", "PetitFixedFishing");
    expect(fixed.size() == 1u && fixed[0].cold_calls == 0u, "fixed fish_det should be warm (cold_calls=0)");
}

void test_scope_emit_and_json_format() {
    auto& reg = petit::ModelMetricsRegistry::instance();
    reg.reset_for_tests();

    std::vector<std::string> emitted;
    {
        petit::ModelMetricsScope scope("PetitPondFishing", "PetitPondFishing",
                                       [&](const std::string& line) { emitted.push_back(line); });
        reg.record("reticle_cls", 2.5, true);
        reg.record("reticle_cls", 7.5, true);
    }

    expect(emitted.size() == 1u, "expected 1 emitted metric line");
    constexpr std::string_view kPrefix = "@@PETIT:METRIC@@ ";
    expect(emitted[0].rfind(kPrefix, 0) == 0, "missing @@PETIT:METRIC@@ prefix");
    const auto parsed = petit::parse_json(emitted[0].substr(kPrefix.size()));
    expect(parsed.ok() && parsed.value.is_object(), "emitted JSON invalid");
    const auto& o = parsed.value;
    expect(o.find("event")->as_string_or("") == "model_inference_summary", "event mismatch");
    expect(o.find("model")->as_string_or("") == "reticle_cls", "model mismatch");
    expect(o.find("calls")->as_int64(0) == 2, "calls mismatch");
    expect(std::abs(o.find("avg_ms")->as_double(0.0) - 5.0) < 1e-6, "avg_ms mismatch");
}

void test_bounded_ring_and_concurrency() {
    auto& reg = petit::ModelMetricsRegistry::instance();
    reg.reset_for_tests();

    constexpr int kThreads = 4;
    constexpr int kPerThread = 200;
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            petit::ModelMetricsScope scope("ConcurrentTask", "ConcurrentAction");
            for (int i = 0; i < kPerThread; ++i) {
                reg.record("inland_seg", static_cast<double>(10 + (t + i) % 30), true);
            }
        });
    }
    for (auto& w : workers) w.join();

    const auto flushed = reg.flush_action("ConcurrentTask", "ConcurrentAction");
    expect(flushed.size() == 1u, "expected single concurrent bucket");
    expect(flushed[0].calls == static_cast<std::uint64_t>(kThreads * kPerThread), "concurrent call count mismatch");
    expect(flushed[0].cold_calls == 1u, "concurrent cold_calls should be exactly 1");
    expect(flushed[0].p95_ms >= flushed[0].p50_ms && flushed[0].max_ms >= flushed[0].p95_ms,
           "quantile ordering violated");
}

} // namespace

int main() {
    try {
        test_bucketing_and_percentiles();
        test_scope_emit_and_json_format();
        test_bounded_ring_and_concurrency();
        std::cout << "[PASS] test_model_metrics (3/3)\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "[FAIL] test_model_metrics: " << e.what() << "\n";
        return 1;
    }
}
