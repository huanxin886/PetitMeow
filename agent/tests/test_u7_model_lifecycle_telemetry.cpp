#include "test_framework.hpp"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/resource_resolver.hpp"

namespace {

namespace fs = std::filesystem;
using petit::ActiveExecutionProvider;
using petit::CoastalAiBundle;
using petit::CoastalAiLoadOptions;
using petit::InferenceConfig;
using petit::InferenceEp;
using petit::JsonValue;
using petit::ResourceResolver;
using petit::common::LogLevel;
using petit::common::OpCategory;
using petit::common::OperationTracer;
using petit::common::ProtocolEmitter;
using petit::common::ScopedOpTracerBinding;
using petit::perception::onnx::ModelDiagnostics;
using petit::perception::onnx::ModelId;
using petit::perception::onnx::ModelRegistry;
using petit::perception::onnx::ModelRegistryConfig;
using petit::perception::onnx::NnapiProbeCache;
using petit::perception::onnx::NnapiProbeConfig;
using petit::perception::onnx::ProbeRunOutput;

struct ScopedLogLevelReset {
    LogLevel prev;
    explicit ScopedLogLevelReset(LogLevel target) : prev(petit::common::runtime_log_level()) {
        petit::common::set_runtime_log_level(target);
    }
    ~ScopedLogLevelReset() { petit::common::set_runtime_log_level(prev); }
};

struct ScopedDiagEmitter {
    std::vector<std::string> lines;
    ScopedDiagEmitter() {
        ModelDiagnostics::instance().reset_rate_limiter_for_tests();
        ModelDiagnostics::instance().set_emitter(ProtocolEmitter([this](std::string_view line) {
            lines.emplace_back(line);
        }));
    }
    ~ScopedDiagEmitter() {
        ModelDiagnostics::instance().clear_emitter();
        ModelDiagnostics::instance().reset_rate_limiter_for_tests();
    }
};

std::optional<fs::path> find_repo_resource_dir() {
    fs::path cur = fs::current_path();
    for (int depth = 0; depth < 8; ++depth) {
        const fs::path cand_nested = cur / "resource" / "resource";
        std::error_code ec;
        if (fs::is_directory(cand_nested / "model/coastal", ec) && !ec) {
            return cand_nested;
        }
        const fs::path cand = cur / "resource";
        ec.clear();
        if (fs::is_directory(cand / "model/coastal", ec) && !ec) {
            return cand;
        }
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return std::nullopt;
}

double read_fake_clock(void* ctx) noexcept {
    return *static_cast<const double*>(ctx);
}

bool contains_substr(const std::vector<std::string>& lines, std::string_view needle) {
    for (const auto& s : lines) {
        if (s.find(needle) != std::string::npos) return true;
    }
    return false;
}

std::optional<JsonValue> find_metric_event(const std::vector<std::string>& lines,
                                           std::string_view event_name,
                                           std::string_view model_name = {}) {
    constexpr std::string_view kPrefix = "@@PETIT:METRIC@@ ";
    for (const auto& s : lines) {
        if (s.rfind(kPrefix, 0) != 0) continue;
        auto parsed = petit::parse_json(std::string_view(s).substr(kPrefix.size()));
        if (!parsed.ok() || !parsed.value.is_object()) continue;
        const auto* ev = parsed.value.find("event");
        if (!ev || !ev->is_string() || ev->as_string() != event_name) continue;
        if (!model_name.empty()) {
            const auto* m = parsed.value.find("model");
            if (!m || !m->is_string() || m->as_string() != model_name) continue;
        }
        return parsed.value;
    }
    return std::nullopt;
}

} // namespace

PETIT_TEST(U7RequiredModelsForActionPreciseMinimalSets) {
    // 零 ONNX 依赖或按需分支加载的任务必须返回空预热集。
    EXPECT_TRUE(ModelRegistry::required_models_for_action("PetitAutoReel").empty());
    EXPECT_TRUE(ModelRegistry::required_models_for_action("PetitExplorationAssist").empty());
    EXPECT_TRUE(ModelRegistry::required_models_for_action("PetitAutoRecovery").empty());
    EXPECT_TRUE(ModelRegistry::required_models_for_action("PetitAutoNavigate").empty());
    EXPECT_TRUE(ModelRegistry::required_models_for_action("PetitInspectUI").empty());
    EXPECT_TRUE(ModelRegistry::required_models_for_action("PetitClaimMail").empty());

    // 定点钓鱼开局仅预热通用鱼影 + 浮标，不预热海岸/沙滩/内陆分割模型。
    bool dual_par = true;
    const auto fixed = ModelRegistry::required_models_for_action("PetitFixedFishing", &dual_par);
    EXPECT_FALSE(dual_par);
    EXPECT_EQ(fixed.size(), std::size_t{2});
    EXPECT_TRUE(std::find(fixed.begin(), fixed.end(), ModelId::FishDet) != fixed.end());
    EXPECT_TRUE(std::find(fixed.begin(), fixed.end(), ModelId::ReticleCls) != fixed.end());
    EXPECT_TRUE(std::find(fixed.begin(), fixed.end(), ModelId::CoastalSeg) == fixed.end());
    EXPECT_TRUE(std::find(fixed.begin(), fixed.end(), ModelId::BeachSeg) == fixed.end());
    EXPECT_TRUE(std::find(fixed.begin(), fixed.end(), ModelId::InlandSeg) == fixed.end());

    // 河钓与街市桥钓开局不预载 InlandSeg（仅 white_line 转鱼塘时懒加载）；鱼塘仍预载 InlandSeg。
    for (const char* act : {"PetitRiverFishing", "PetitBazaarBridgeFishing"}) {
        const auto m = ModelRegistry::required_models_for_action(act, &dual_par);
        EXPECT_FALSE(dual_par);
        EXPECT_EQ(m.size(), std::size_t{2});
        EXPECT_TRUE(std::find(m.begin(), m.end(), ModelId::FishDet) != m.end());
        EXPECT_TRUE(std::find(m.begin(), m.end(), ModelId::ReticleCls) != m.end());
        EXPECT_TRUE(std::find(m.begin(), m.end(), ModelId::InlandSeg) == m.end());
    }
    const auto pond = ModelRegistry::required_models_for_action("PetitInlandLakeFishing", &dual_par);
    EXPECT_TRUE(std::find(pond.begin(), pond.end(), ModelId::InlandSeg) != pond.end());
}

PETIT_TEST(U7LoadTelemetryDebugGateAutoTouchAndReLoadAfterEvict) {
    const auto res_dir = find_repo_resource_dir();
    EXPECT_TRUE(res_dir.has_value());
    if (!res_dir.has_value() || !petit::OrtRuntime::instance().available()) {
        return;
    }

    ScopedDiagEmitter diag;
    std::vector<std::string> tracer_lines;
    OperationTracer tracer(
        "PetitFixedFishing", "PetitFixedFishing", "fishing",
        ProtocolEmitter([&](std::string_view line) { tracer_lines.emplace_back(line); }));
    ScopedOpTracerBinding bind(&tracer);

    ResourceResolver resolver(*res_dir, fs::path{});
    double fake_now = 10.0;

    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(4, 2);
    cfg.inference_ep = InferenceEp::Xnnpack;
    cfg.idle_ttl_s = 60.0;
    for (auto& p : cfg.precision_prefs) p = "fp32";

    ModelRegistry reg;
    reg.configure(resolver, cfg);
    reg.set_clock(&read_fake_clock, &fake_now);

    // 1. Info 模式下冷加载 ReticleCls 与 CoastalSeg：发出 model_ep_status(load_ms/reused=false) 与 INFO 日志，无 DEBUG 复用日志。
    {
        ScopedLogLevelReset lvl(LogLevel::Info);
        EXPECT_TRUE(reg.ensure_loaded(ModelId::ReticleCls, -1.0).ok());
        EXPECT_TRUE(reg.ensure_loaded(ModelId::CoastalSeg, -1.0).ok());

        const auto st = reg.status(ModelId::ReticleCls);
        EXPECT_TRUE(st.ready);
        EXPECT_EQ(st.load_count, std::uint64_t{1});
        EXPECT_EQ(st.reuse_count, std::uint64_t{0});
        EXPECT_TRUE(st.last_load_ms >= 0.0);
        EXPECT_NEAR(st.last_used_s, 10.0, 1e-6);

        const auto ev = find_metric_event(diag.lines, "model_ep_status", "reticle_cls");
        EXPECT_TRUE(ev.has_value());
        EXPECT_TRUE(ev->find("load_ms") != nullptr && ev->find("load_ms")->is_number());
        EXPECT_TRUE(ev->find("session_ms") != nullptr && ev->find("session_ms")->is_number());
        EXPECT_TRUE(ev->find("reused") != nullptr && ev->find("reused")->as_bool() == false);
        EXPECT_TRUE(contains_substr(diag.lines, "@@PETIT:INFO@@ 模型加载完成: reticle_cls"));

        // 复用命中（Info 级别短路不输出 DEBUG）。
        diag.lines.clear();
        EXPECT_TRUE(reg.ensure_loaded(ModelId::ReticleCls, -1.0).ok());
        EXPECT_EQ(reg.status(ModelId::ReticleCls).reuse_count, std::uint64_t{1});
        EXPECT_EQ(reg.status(ModelId::ReticleCls).load_count, std::uint64_t{1});
        EXPECT_FALSE(contains_substr(diag.lines, "@@PETIT:DEBUG@@ 模型复用命中:"));
    }

    // 2. 开启 Debug 后复用命中输出 DEBUG 日志。
    {
        ScopedLogLevelReset lvl(LogLevel::Debug);
        diag.lines.clear();
        fake_now = 15.0;
        EXPECT_TRUE(reg.ensure_loaded(ModelId::ReticleCls, -1.0).ok());
        EXPECT_EQ(reg.status(ModelId::ReticleCls).reuse_count, std::uint64_t{2});
        EXPECT_NEAR(reg.last_used_s(ModelId::ReticleCls), 15.0, 1e-6);
        EXPECT_TRUE(contains_substr(diag.lines, "@@PETIT:DEBUG@@ 模型复用命中: reticle_cls"));
    }

    // 3. 模拟长任务运行至 t=50s：仅 ReticleCls 在 XNNPACK 推理触发自动保活，CoastalSeg 保持 t=10s 空闲。
    fake_now = 50.0;
    EXPECT_FALSE(reg.record_runtime_outcome(ModelId::ReticleCls, true, 1.5));
    EXPECT_NEAR(reg.last_used_s(ModelId::ReticleCls), 50.0, 1e-6);
    EXPECT_NEAR(reg.last_used_s(ModelId::CoastalSeg), 10.0, 1e-6);

    // 4. t=75s 执行 release_idle(ttl=60s)：CoastalSeg 被淘汰并打 INFO 日志，ReticleCls 靠推理保活留存！
    {
        ScopedLogLevelReset lvl(LogLevel::Info);
        diag.lines.clear();
        fake_now = 75.0;
        const std::size_t evicted = reg.release_idle(-1.0, 60.0);
        EXPECT_EQ(evicted, std::size_t{1});
        EXPECT_TRUE(reg.is_loaded(ModelId::ReticleCls));
        EXPECT_FALSE(reg.is_loaded(ModelId::CoastalSeg));
        const auto evicted_st = reg.status(ModelId::CoastalSeg);
        EXPECT_EQ(evicted_st.evict_count, std::uint64_t{1});
        // 卸载后必须复位 load_attempted，允许后续按需任务重新加载。
        EXPECT_FALSE(evicted_st.load_attempted);
        EXPECT_TRUE(contains_substr(diag.lines, "@@PETIT:INFO@@ 空闲卸载 1 个模型"));
        EXPECT_TRUE(contains_substr(diag.lines, "coastal_seg"));
    }

    // 5. 验证卸载后的 CoastalSeg 可以再次成功加载，且 OperationTracer 捕获到 2 次 ModelLoad。
    fake_now = 80.0;
    EXPECT_TRUE(reg.ensure_loaded(ModelId::CoastalSeg, -1.0).ok());
    EXPECT_EQ(reg.status(ModelId::CoastalSeg).load_count, std::uint64_t{2});

    const auto snap = tracer.snapshot_task_timing();
    bool saw_reticle_load = false;
    bool saw_coastal_load = false;
    for (const auto& op : snap.ops) {
        if (op.category == OpCategory::ModelLoad && op.tag == "load_reticle_cls") {
            saw_reticle_load = true;
            EXPECT_EQ(op.count, std::uint64_t{1});
            EXPECT_EQ(op.cold_calls, std::uint64_t{1});
            EXPECT_EQ(op.errors, std::uint64_t{0});
        }
        if (op.category == OpCategory::ModelLoad && op.tag == "load_coastal_seg") {
            saw_coastal_load = true;
            EXPECT_EQ(op.count, std::uint64_t{2});
            EXPECT_EQ(op.cold_calls, std::uint64_t{2});
        }
    }
    EXPECT_TRUE(saw_reticle_load);
    EXPECT_TRUE(saw_coastal_load);
}

PETIT_TEST(U7CoastalBundleLazyResolveSingleFailureMemoryAndActionSwitch) {
    const auto res_dir = find_repo_resource_dir();
    EXPECT_TRUE(res_dir.has_value());
    if (!res_dir.has_value() || !petit::OrtRuntime::instance().available()) {
        return;
    }

    // 1. 空目录缺模型场景：首次按需解析失败后记住 load_attempted，第二次直接短路不重复触发加载 span。
    {
        ScopedDiagEmitter diag;
        ScopedLogLevelReset lvl(LogLevel::Info);
        OperationTracer tracer("PetitAutoNavigate", "PetitAutoNavigate", "explore");
        ScopedOpTracerBinding bind(&tracer);

        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        const fs::path empty_dir =
            fs::temp_directory_path() / ("petit_u7_empty_res_test_" + std::to_string(stamp));
        std::error_code ec;
        fs::create_directories(empty_dir, ec);
        ResourceResolver empty_res(empty_dir, fs::path{});

        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts = CoastalAiLoadOptions::from_env();
        opts.lazy_load = true;
        opts.inference_ep = InferenceEp::Xnnpack;
        bundle.configure_lazy(empty_res, opts);

        EXPECT_TRUE(bundle.resolve_coastal_segmenter(&empty_res) == nullptr);
        EXPECT_TRUE(bundle.registry().status(ModelId::CoastalSeg).load_attempted);
        EXPECT_TRUE(contains_substr(diag.lines, "@@PETIT:WARN@@ 模型加载缺失: coastal_seg"));

        // 第二次调用不再重试，ModelLoad bucket count 仍为 1。
        EXPECT_TRUE(bundle.resolve_coastal_segmenter(&empty_res) == nullptr);
        const auto snap = tracer.snapshot_task_timing();
        std::uint64_t load_attempts = 0;
        std::uint64_t load_errors = 0;
        for (const auto& op : snap.ops) {
            if (op.category == OpCategory::ModelLoad && op.tag == "load_coastal_seg") {
                load_attempts = op.count;
                load_errors = op.errors;
            }
        }
        EXPECT_EQ(load_attempts, std::uint64_t{1});
        EXPECT_EQ(load_errors, std::uint64_t{1});
        fs::remove_all(empty_dir, ec);
    }

    // 2. 真实资源目录：PetitFixedFishing 开局仅载 2 模，按需 resolve_coastal_segmenter 拉起第 3 模并记真实时间戳，
    //    随后切至 PetitAutoReel 全部释放。
    {
        ScopedDiagEmitter diag;
        ScopedLogLevelReset lvl(LogLevel::Debug);
        ResourceResolver resolver(*res_dir, fs::path{});
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts = CoastalAiLoadOptions::from_env();
        opts.lazy_load = true;
        opts.inference_ep = InferenceEp::Xnnpack;
        opts.fish_det_precision = "fp32";
        opts.reticle_cls_precision = "fp32";
        opts.coastal_seg_precision = "fp32";
        bundle.configure_lazy(resolver, opts);
        EXPECT_EQ(bundle.registry().loaded_count(), std::size_t{0});

        bundle.prepare_for_action("PetitFixedFishing", ModelRegistry::steady_now_s());
        EXPECT_EQ(bundle.registry().loaded_count(), std::size_t{2});
        EXPECT_TRUE(bundle.fish.ready());
        EXPECT_TRUE(bundle.reticle.ready());
        EXPECT_FALSE(bundle.segmenter.ready());
        EXPECT_FALSE(bundle.beach_seg.ready());
        EXPECT_FALSE(bundle.inland_seg.ready());

        const auto* seg = bundle.resolve_coastal_segmenter(&resolver);
        EXPECT_TRUE(seg != nullptr && seg->ready());
        EXPECT_EQ(bundle.registry().loaded_count(), std::size_t{3});
        // 必须打上真实正数时间戳，严禁再写死 0.0。
        EXPECT_TRUE(bundle.registry().last_used_s(ModelId::CoastalSeg) > 0.0);

        // 线程预算守门回归：PetitFixedFishing 全预算 FishDet + 懒加载全预算 CoastalSeg 在预算为 2 时
        // 线程总和 2+2 > 2，segment_and_detect_fish_parallel 必须自动降级串行，严禁 2x 超订。
        {
            petit::Image frame(320, 180, petit::PixelFormat::BGR24);
            const auto par = bundle.segment_and_detect_fish_parallel(frame.view());
            EXPECT_FALSE(par.ran_in_parallel);
        }

        diag.lines.clear();
        bundle.prepare_for_action("PetitAutoReel", ModelRegistry::steady_now_s());
        EXPECT_EQ(bundle.registry().loaded_count(), std::size_t{0});
        EXPECT_TRUE(contains_substr(diag.lines, "@@PETIT:DEBUG@@ 切任务卸载 3 个非必需模型:"));
    }
}

PETIT_TEST(U7NnapiProbeEmitsInfoOnApprovalAndWarnOnFallback) {
    ScopedLogLevelReset lvl(LogLevel::Info);
    ScopedDiagEmitter diag;
    NnapiProbeConfig cfg{};
    cfg.probe_warmup = 0;
    cfg.probe_iters = 1;
    cfg.max_latency_ratio = 1.0;

    // 通过分支 -> 纯指标 emitter 保持为空，全局日志通道收到 INFO 探针通过日志。
    {
        diag.lines.clear();
        std::vector<std::string> metric_lines;
        ProtocolEmitter emitter([&](std::string_view l) { metric_lines.emplace_back(l); });
        NnapiProbeCache cache;
        auto xnn = []() {
            return petit::Result<ProbeRunOutput>::success(ProbeRunOutput{{0.1f, 0.9f}, {1, 2}, 20.0});
        };
        auto nnapi = []() {
            return petit::Result<ProbeRunOutput>::success(ProbeRunOutput{{0.11f, 0.89f}, {1, 2}, 10.0});
        };
        const auto v = cache.probe_or_get("reticle_cls", "fp_ok", xnn, nnapi, cfg, &emitter, 0);
        EXPECT_TRUE(v.enable_nnapi);
        EXPECT_TRUE(metric_lines.empty());
        EXPECT_TRUE(contains_substr(diag.lines, "@@PETIT:INFO@@ NNAPI 首次自检通过: model=reticle_cls"));
    }

    // 慢于 XNNPACK 回退分支 -> 指标 emitter 收到 model_ep_fallback，全局日志通道收到 WARN 探针回退日志。
    {
        diag.lines.clear();
        std::vector<std::string> metric_lines;
        ProtocolEmitter emitter([&](std::string_view l) { metric_lines.emplace_back(l); });
        NnapiProbeCache cache;
        auto xnn = []() {
            return petit::Result<ProbeRunOutput>::success(ProbeRunOutput{{0.1f, 0.9f}, {1, 2}, 10.0});
        };
        auto nnapi = []() {
            return petit::Result<ProbeRunOutput>::success(ProbeRunOutput{{0.1f, 0.9f}, {1, 2}, 30.0});
        };
        const auto v = cache.probe_or_get("coastal_seg", "fp_slow", xnn, nnapi, cfg, &emitter, 0);
        EXPECT_FALSE(v.enable_nnapi);
        EXPECT_EQ(v.reason, "slower_than_xnnpack");
        EXPECT_TRUE(find_metric_event(metric_lines, "model_ep_fallback", "coastal_seg").has_value());
        EXPECT_TRUE(contains_substr(diag.lines, "@@PETIT:WARN@@ NNAPI 首次自检回退 XNNPACK: model=coastal_seg"));
    }
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_u7_model_lifecycle_telemetry] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
