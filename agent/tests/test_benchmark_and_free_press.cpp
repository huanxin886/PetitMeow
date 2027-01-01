#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/model_benchmark.hpp"
#include "petit/ort_session.hpp"
#include "petit/rhythm_free_press.hpp"
#include "petit/types.hpp"

namespace petit::detail {
void run_in_scoped_xnnpack_benchmark_env_for_test(bool enable_xnnpack,
                                                  void (*body)(void*),
                                                  void* ctx);
} // namespace petit::detail

namespace {

// 构造带清晰双色 W 胶囊纹路的合成 BGRA32 模板（四角透明 alpha=0，胶囊内部 alpha=255）。
petit::Image make_synthetic_free_press_bgra(int w, int h) {
    petit::Image tpl(w, h, 4, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const bool corner = (x < 4 || x >= w - 4) && (y < 4 || y >= h - 4);
            if (corner) {
                tpl.set_bgra(x, y, 0, 0, 0, 0);
                continue;
            }
            // 深炭棕底色 + 左侧米白键帽框 + 内部 'W' 高对比笔画。
            std::uint8_t b = 46;
            std::uint8_t g = 50;
            std::uint8_t r = 58;
            if (x >= 8 && x < 30 && y >= 6 && y < h - 6) {
                b = 225;
                g = 232;
                r = 240;
                const int lx = x - 8;
                const int ly = y - 6;
                const bool stroke =
                    (lx == 3 || lx == 4 || lx == 17 || lx == 18) ||
                    (ly >= 10 && (lx == 10 || lx == 11)) ||
                    (ly >= 14 && ((lx >= 5 && lx <= 9) || (lx >= 12 && lx <= 16)));
                if (stroke) {
                    b = 35;
                    g = 40;
                    r = 48;
                }
            } else if (x >= 36 && x < w - 8 && (y == 12 || y == 13 || y == 20 || y == 21)) {
                // 模拟右侧提示文字横纹。
                if (((x - 36) / 4) % 2 == 0) {
                    b = 235;
                    g = 240;
                    r = 245;
                }
            }
            tpl.set_bgra(x, y, b, g, r, 255);
        }
    }
    return tpl;
}

void paste_bgra_into_bgr(petit::Image& frame_bgr, const petit::Image& tpl_bgra, int dst_x, int dst_y) {
    for (int y = 0; y < tpl_bgra.height(); ++y) {
        const int fy = dst_y + y;
        if (fy < 0 || fy >= frame_bgr.height()) continue;
        for (int x = 0; x < tpl_bgra.width(); ++x) {
            const int fx = dst_x + x;
            if (fx < 0 || fx >= frame_bgr.width()) continue;
            const std::uint8_t* p = tpl_bgra.ptr(x, y);
            if (p[3] > 0) {
                frame_bgr.set_bgr(fx, fy, p[0], p[1], p[2]);
            }
        }
    }
}

void paste_bgr_into_bgr(petit::Image& frame_bgr, const petit::Image& tpl_bgr, int dst_x, int dst_y) {
    for (int y = 0; y < tpl_bgr.height(); ++y) {
        const int fy = dst_y + y;
        if (fy < 0 || fy >= frame_bgr.height()) continue;
        for (int x = 0; x < tpl_bgr.width(); ++x) {
            const int fx = dst_x + x;
            if (fx < 0 || fx >= frame_bgr.width()) continue;
            const std::uint8_t* p = tpl_bgr.ptr(x, y);
            frame_bgr.set_bgr(fx, fy, p[0], p[1], p[2]);
        }
    }
}

petit::Image make_textured_720_frame() {
    petit::Image frame(1280, 720, 3, 40);
    for (int y = 0; y < frame.height(); ++y) {
        for (int x = 0; x < frame.width(); ++x) {
            const auto v = static_cast<std::uint8_t>(30 + ((x * 3 + y * 5) % 24));
            frame.set_bgr(x, y, v, static_cast<std::uint8_t>(v + 6), static_cast<std::uint8_t>(v + 12));
        }
    }
    return frame;
}

const petit::JsonValue& require_json_field(const petit::JsonValue& obj, std::string_view key) {
    const petit::JsonValue* field = obj.find(key);
    EXPECT_TRUE(field != nullptr);
    return *field;
}

} // namespace

// ---- PR #1649: Benchmark Stats, Grading, Sanitization & JSON Schema v1 ----

PETIT_TEST(BenchmarkPercentileStatsAndDeterministicInput) {
    using namespace petit;

    EXPECT_EQ(kBenchmarkSchemaVersion, 1);
    EXPECT_EQ(kDefaultBenchmarkIterations, 20);
    EXPECT_EQ(kDefaultBenchmarkWarmup, 3);

    {
        const LatencySummary empty = summarize_latency_samples({});
        EXPECT_NEAR(empty.mean_ms, 0.0, 1e-12);
        EXPECT_NEAR(empty.p50_ms, 0.0, 1e-12);
        EXPECT_NEAR(empty.p95_ms, 0.0, 1e-12);
        EXPECT_NEAR(empty.p99_ms, 0.0, 1e-12);
        EXPECT_NEAR(empty.min_ms, 0.0, 1e-12);
        EXPECT_NEAR(empty.max_ms, 0.0, 1e-12);
    }

    {
        const LatencySummary single = summarize_latency_samples({14.25});
        EXPECT_NEAR(single.mean_ms, 14.25, 1e-12);
        EXPECT_NEAR(single.p50_ms, 14.25, 1e-12);
        EXPECT_NEAR(single.p95_ms, 14.25, 1e-12);
        EXPECT_NEAR(single.p99_ms, 14.25, 1e-12);
        EXPECT_NEAR(single.min_ms, 14.25, 1e-12);
        EXPECT_NEAR(single.max_ms, 14.25, 1e-12);
    }

    {
        // 非排序输入 [40, 10, 30, 20] -> 线性插值 p50=25, p95=38.5, p99=39.7。
        const LatencySummary s = summarize_latency_samples({40.0, 10.0, 30.0, 20.0});
        EXPECT_NEAR(s.min_ms, 10.0, 1e-9);
        EXPECT_NEAR(s.max_ms, 40.0, 1e-9);
        EXPECT_NEAR(s.mean_ms, 25.0, 1e-9);
        EXPECT_NEAR(s.p50_ms, 25.0, 1e-9);
        EXPECT_NEAR(s.p95_ms, 38.5, 1e-9);
        EXPECT_NEAR(s.p99_ms, 39.7, 1e-9);
    }

    {
        std::vector<double> vals;
        vals.reserve(100u);
        for (int i = 100; i >= 1; --i) {
            vals.push_back(static_cast<double>(i));
        }
        const LatencySummary s = summarize_latency_samples(vals);
        EXPECT_NEAR(s.min_ms, 1.0, 1e-9);
        EXPECT_NEAR(s.max_ms, 100.0, 1e-9);
        EXPECT_NEAR(s.mean_ms, 50.5, 1e-9);
        EXPECT_NEAR(s.p50_ms, 50.5, 1e-9);
        EXPECT_NEAR(s.p95_ms, 95.05, 1e-9);
        EXPECT_NEAR(s.p99_ms, 99.01, 1e-9);
    }

    {
        const auto a = make_deterministic_benchmark_input(32u, 0u);
        const auto b = make_deterministic_benchmark_input(32u, 0u);
        EXPECT_EQ(a.size(), std::size_t{32});
        EXPECT_TRUE(a == b);
        bool has_diff = false;
        for (std::size_t i = 0u; i < a.size(); ++i) {
            EXPECT_TRUE(a[i] >= 0.0f && a[i] < 1.0f);
            if (i > 0u && a[i] != a[0]) {
                has_diff = true;
            }
        }
        EXPECT_TRUE(has_diff);
    }
}

PETIT_TEST(BenchmarkGradingBoundaries) {
    using namespace petit;

    EXPECT_EQ(grade_combined_p50_ms(0.0), BenchmarkGrade::Excellent);
    EXPECT_EQ(grade_combined_p50_ms(28.5), BenchmarkGrade::Excellent);
    EXPECT_EQ(grade_combined_p50_ms(40.0), BenchmarkGrade::Excellent);

    EXPECT_EQ(grade_combined_p50_ms(40.001), BenchmarkGrade::Good);
    EXPECT_EQ(grade_combined_p50_ms(60.0), BenchmarkGrade::Good);
    EXPECT_EQ(grade_combined_p50_ms(75.0), BenchmarkGrade::Good);

    EXPECT_EQ(grade_combined_p50_ms(75.001), BenchmarkGrade::Fair);
    EXPECT_EQ(grade_combined_p50_ms(100.0), BenchmarkGrade::Fair);
    EXPECT_EQ(grade_combined_p50_ms(120.0), BenchmarkGrade::Fair);

    EXPECT_EQ(grade_combined_p50_ms(120.001), BenchmarkGrade::Slow);
    EXPECT_EQ(grade_combined_p50_ms(250.0), BenchmarkGrade::Slow);
    EXPECT_EQ(grade_combined_p50_ms(std::numeric_limits<double>::infinity()), BenchmarkGrade::Slow);
    EXPECT_EQ(grade_combined_p50_ms(std::numeric_limits<double>::quiet_NaN()), BenchmarkGrade::Slow);

    EXPECT_EQ(std::string(benchmark_grade_to_string(BenchmarkGrade::Excellent)), "excellent");
    EXPECT_EQ(std::string(benchmark_grade_to_string(BenchmarkGrade::Good)), "good");
    EXPECT_EQ(std::string(benchmark_grade_to_string(BenchmarkGrade::Fair)), "fair");
    EXPECT_EQ(std::string(benchmark_grade_to_string(BenchmarkGrade::Slow)), "slow");
}

PETIT_TEST(BenchmarkErrorPathSanitization) {
    using namespace petit;

    {
        const std::string s = sanitize_benchmark_error(
            "Load failed: C:\\Users\\Alice\\models\\fish_det.onnx: access denied");
        EXPECT_TRUE(s.find("<path>") != std::string::npos);
        EXPECT_TRUE(s.find("Alice") == std::string::npos);
        EXPECT_TRUE(s.find("fish_det.onnx") == std::string::npos);
        EXPECT_TRUE(s.find("access denied") != std::string::npos);
    }

    {
        const std::string s = sanitize_benchmark_error(
            "Cannot open \"D:/Private Dir/O'Neil/inland_seg.onnx\" (ENOENT)");
        EXPECT_TRUE(s.find("<path>") != std::string::npos);
        EXPECT_TRUE(s.find("Private") == std::string::npos);
        EXPECT_TRUE(s.find("O'Neil") == std::string::npos);
        EXPECT_TRUE(s.find("inland_seg.onnx") == std::string::npos);
        EXPECT_TRUE(s.find("(ENOENT)") != std::string::npos);
    }

    {
        const std::string s = sanitize_benchmark_error(
            "Open C:\\Program Files\\My App\\model.onnx failed");
        EXPECT_TRUE(s.find("<path>") != std::string::npos);
        EXPECT_TRUE(s.find("Program Files") == std::string::npos);
        EXPECT_TRUE(s.find("model.onnx") == std::string::npos);
        EXPECT_TRUE(s.find("failed") != std::string::npos);
    }

    {
        const std::string s = sanitize_benchmark_error(
            "UNC error \\\\fileserver\\secret\\model.onnx unavailable");
        EXPECT_TRUE(s.find("<path>") != std::string::npos);
        EXPECT_TRUE(s.find("fileserver") == std::string::npos);
        EXPECT_TRUE(s.find("secret") == std::string::npos);
        EXPECT_TRUE(s.find("unavailable") != std::string::npos);
    }

    {
        const std::string s = sanitize_benchmark_error(
            "模型加载失败：/data/user/0/com.example.secret/files/libonnxruntime.so: missing symbol");
        EXPECT_TRUE(s.find("<path>") != std::string::npos);
        EXPECT_TRUE(s.find("/data") == std::string::npos);
        EXPECT_TRUE(s.find("com.example.secret") == std::string::npos);
        EXPECT_TRUE(s.find("missing symbol") != std::string::npos);
    }

    {
        // 非路径斜杠（如后端名 CPU/XNNPACK 或分数 3/4）不得误替换。
        const std::string s = sanitize_benchmark_error("CPU/XNNPACK ratio 3/4 ok");
        EXPECT_EQ(s, "CPU/XNNPACK ratio 3/4 ok");
    }
}

PETIT_TEST(BenchmarkJsonSchemaV1AndGracefulGuards) {
    using namespace petit;

    ModelBenchmarkMetrics m{};
    m.load_ms = 12.3456;
    m.mean_ms = 18.25;
    m.p50_ms = 17.5;
    m.p95_ms = 21.125;
    m.p99_ms = 22.0;
    m.min_ms = 16.0;
    m.max_ms = 23.0;
    m.requested_backend = "xnnpack";
    m.actual_backend = "cpu";
    m.execution_provider = "CPUExecutionProvider";
    m.fallback_to_cpu = true;
    m.fallback_reason = "failed loading C:\\Users\\Secret\\xnn.so";
    m.error_code = "";

    const std::string raw_json = m.to_json();
    EXPECT_EQ(raw_json, to_json(m));
    EXPECT_TRUE(raw_json.find("Secret") == std::string::npos);

    const auto parsed = parse_json(raw_json);
    EXPECT_TRUE(parsed.ok());
    EXPECT_TRUE(parsed.value.is_object());
    const auto& obj = parsed.value;
    EXPECT_EQ(require_json_field(obj, "schema_version").as_int(), 1);
    EXPECT_TRUE(require_json_field(obj, "ok").as_bool());
    EXPECT_NEAR(require_json_field(obj, "load_ms").as_double(), 12.346, 1e-6);
    EXPECT_NEAR(require_json_field(obj, "p50_ms").as_double(), 17.5, 1e-6);
    EXPECT_NEAR(require_json_field(obj, "p95_ms").as_double(), 21.125, 1e-6);
    EXPECT_NEAR(require_json_field(obj, "p99_ms").as_double(), 22.0, 1e-6);
    EXPECT_EQ(require_json_field(obj, "requested_backend").as_string(), "xnnpack");
    EXPECT_EQ(require_json_field(obj, "actual_backend").as_string(), "cpu");
    EXPECT_EQ(require_json_field(obj, "execution_provider").as_string(), "CPUExecutionProvider");
    EXPECT_TRUE(require_json_field(obj, "fallback_to_cpu").as_bool());
    EXPECT_TRUE(require_json_field(obj, "fallback_reason").as_string().find("<path>") != std::string::npos);
    EXPECT_EQ(require_json_field(obj, "error_code").as_string(), "");

    ModelBenchmarkReport report{};
    report.entries.push_back(ModelBenchmarkEntry{"fish_det", m});
    report.combined_p50_ms = 39.5;
    const auto rparsed = parse_json(report.to_json());
    EXPECT_TRUE(rparsed.ok());
    EXPECT_EQ(require_json_field(rparsed.value, "schema_version").as_int(), 1);
    EXPECT_EQ(require_json_field(rparsed.value, "grade").as_string(), "excellent");
    EXPECT_EQ(require_json_field(rparsed.value, "models").as_array().size(), std::size_t{1});

    // 运行入口参数护栏与无 ORT 优雅降级校验。
    EXPECT_EQ(run_model_benchmark_onnx("dummy.onnx", "cpu", 0, 0).error_code, "INVALID_ITERATIONS");
    EXPECT_EQ(run_model_benchmark_onnx("dummy.onnx", "cpu", 5, -1).error_code, "INVALID_WARMUP");
    EXPECT_EQ(run_model_benchmark_onnx("dummy.onnx", "vulkan", 5, 0).error_code, "UNSUPPORTED_BACKEND");
    EXPECT_EQ(run_model_benchmark_onnx(std::filesystem::path{}, "cpu", 5, 0).error_code, "MODEL_MISSING");

    const auto probe = run_model_benchmark_onnx("nonexistent_benchmark_model_1649.onnx", "cpu", 5, 1);
    if (!OrtRuntime::instance().available()) {
        EXPECT_EQ(probe.error_code, "ORT_UNAVAILABLE");
    } else {
        EXPECT_EQ(probe.error_code, "MODEL_MISSING");
    }
    EXPECT_FALSE(probe.ok());
}

PETIT_TEST(BenchmarkScopedXnnpackEnvPreservesUnrelatedManagedKeys) {
    using namespace petit;

    struct ManagedEnvResetGuard {
        ManagedEnvResetGuard() { common::clear_managed_runtime_env(); }
        ~ManagedEnvResetGuard() { common::clear_managed_runtime_env(); }
    } reset_guard;

    // 1. A6-6 核心回归：从 !has_managed_runtime_env() 进入 XNNPACK 作用域，期间写入无关托管键，
    //    退出作用域后无关托管键必须保留，同时 XNNPACK 开关精确恢复原状。
    EXPECT_FALSE(common::has_managed_runtime_env());
    const std::optional<std::string> prior_enable = common::get_runtime_env("PETIT_ORT_ENABLE_XNNPACK");
    const std::optional<std::string> prior_disable = common::get_runtime_env("PETIT_ORT_DISABLE_XNNPACK");

    bool body_ran = false;
    detail::run_in_scoped_xnnpack_benchmark_env_for_test(
        true,
        [](void* raw) {
            auto* ran = static_cast<bool*>(raw);
            *ran = true;
            EXPECT_EQ(common::get_runtime_env("PETIT_ORT_ENABLE_XNNPACK"),
                      std::optional<std::string>("1"));
            EXPECT_FALSE(common::get_runtime_env("PETIT_ORT_DISABLE_XNNPACK").has_value());
            common::patch_managed_runtime_env({
                {"PETIT_TEST_UNRELATED_KEY", std::string("keep_me")},
            });
        },
        &body_ran);

    EXPECT_TRUE(body_ran);
    EXPECT_TRUE(common::has_managed_runtime_env());
    EXPECT_EQ(common::get_runtime_env("PETIT_TEST_UNRELATED_KEY"),
              std::optional<std::string>("keep_me"));
    EXPECT_EQ(common::get_runtime_env("PETIT_ORT_ENABLE_XNNPACK"), prior_enable);
    EXPECT_EQ(common::get_runtime_env("PETIT_ORT_DISABLE_XNNPACK"), prior_disable);
    std::optional<std::string> managed_probe;
    EXPECT_FALSE(common::try_get_managed_runtime_env("PETIT_ORT_ENABLE_XNNPACK", managed_probe));
    EXPECT_FALSE(common::try_get_managed_runtime_env("PETIT_ORT_DISABLE_XNNPACK", managed_probe));

    // 2. 无其它托管键写入时，退出作用域自动清空快照使 has_managed_runtime_env() 回到 false。
    common::clear_managed_runtime_env();
    EXPECT_FALSE(common::has_managed_runtime_env());
    detail::run_in_scoped_xnnpack_benchmark_env_for_test(true, nullptr, nullptr);
    EXPECT_FALSE(common::has_managed_runtime_env());

    // 3. 既有托管值与 tombstone 均须按原语义精确还原，且不破坏同快照中其它键。
    common::patch_managed_runtime_env({
        {"PETIT_ORT_ENABLE_XNNPACK", std::string("0")},
        {"PETIT_ORT_DISABLE_XNNPACK", std::nullopt},
        {"PETIT_TEST_UNRELATED_KEY", std::string("before_scope")},
    });
    detail::run_in_scoped_xnnpack_benchmark_env_for_test(true, nullptr, nullptr);
    EXPECT_EQ(common::get_runtime_env("PETIT_ORT_ENABLE_XNNPACK"),
              std::optional<std::string>("0"));
    EXPECT_TRUE(common::try_get_managed_runtime_env("PETIT_ORT_DISABLE_XNNPACK", managed_probe));
    EXPECT_FALSE(managed_probe.has_value());
    EXPECT_EQ(common::get_runtime_env("PETIT_TEST_UNRELATED_KEY"),
              std::optional<std::string>("before_scope"));

    // 4. erase_managed_runtime_env_keys 仅移除指定托管键，清空全部托管条目后自动重置快照。
    common::erase_managed_runtime_env_keys(
        {"PETIT_ORT_ENABLE_XNNPACK", "PETIT_ORT_DISABLE_XNNPACK", "UNMANAGED_KEY"});
    EXPECT_TRUE(common::has_managed_runtime_env());
    EXPECT_EQ(common::get_runtime_env("PETIT_TEST_UNRELATED_KEY"),
              std::optional<std::string>("before_scope"));
    common::erase_managed_runtime_env_keys({"PETIT_TEST_UNRELATED_KEY"});
    EXPECT_FALSE(common::has_managed_runtime_env());
}

// ---- PR #1712: RhythmFreePressController & Vision Hard-Guard ----

PETIT_TEST(RhythmFreePressActivationDebounceAndBannerReset) {
    using namespace petit;

    EXPECT_EQ(RhythmFreePressController::kConfirmPolls, 2);
    EXPECT_NEAR(RhythmFreePressController::kExitDebounceS, 1.5, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kFirstDelayMinS, 0.2, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kFirstDelayMaxS, 0.5, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kIntervalMinS, 0.6, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kIntervalMaxS, 1.4, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kComboGapMinS, 0.10, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kComboGapMaxS, 0.18, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kSingleChance, 0.55, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kTripleChance, 0.18, 1e-12);
    EXPECT_NEAR(RhythmFreePressController::kRepeatChance, 0.50, 1e-12);

    RhythmFreePressController ctrl;
    std::uint32_t rng = 7u;

    // 单帧命中不激活；漏检清零连续计数。
    EXPECT_TRUE(ctrl.step(0.0, true, false, rng).empty());
    EXPECT_FALSE(ctrl.active());
    EXPECT_TRUE(ctrl.step(0.1, false, false, rng).empty());
    EXPECT_FALSE(ctrl.active());
    EXPECT_EQ(ctrl.confirm_streak(), 0);

    // 连续 2 帧命中激活，并安排 [0.2s, 0.5s] 首按延迟（激活当帧不按键）。
    EXPECT_TRUE(ctrl.step(0.2, true, false, rng).empty());
    EXPECT_FALSE(ctrl.active());
    EXPECT_TRUE(ctrl.step(0.3, true, false, rng).empty());
    EXPECT_TRUE(ctrl.active());
    EXPECT_TRUE(ctrl.next_press_at_s() >= 0.5 - 1e-9 && ctrl.next_press_at_s() <= 0.8 + 1e-9);

    // 超过首按时间点后，若当前帧为漏检帧（仍在 1.5s 防抖窗内）：必须维持 active 但严禁输出任何按键。
    EXPECT_TRUE(ctrl.step(0.9, false, false, rng).empty());
    EXPECT_TRUE(ctrl.active());
    EXPECT_TRUE(ctrl.step(1.4, false, false, rng).empty());
    EXPECT_TRUE(ctrl.active());
    EXPECT_TRUE(ctrl.step(1.75, false, false, rng).empty());
    EXPECT_TRUE(ctrl.active());

    // 在防抖窗内重新命中且已到点：立刻触发首轮手势并刷新间隔 [0.6s, 1.4s]。
    const auto emitted = ctrl.step(1.79, true, false, rng);
    EXPECT_TRUE(emitted.size() >= 1u && emitted.size() <= 3u);
    EXPECT_TRUE(ctrl.next_press_at_s() >= 1.79 + 0.6 - 1e-9 &&
                ctrl.next_press_at_s() <= 1.79 + 1.4 + 1e-9);

    // 连续漏检满 1.5s（1.79 + 1.5 = 3.29）：退出并复位。
    EXPECT_TRUE(ctrl.step(3.28, false, false, rng).empty());
    EXPECT_TRUE(ctrl.active());
    EXPECT_TRUE(ctrl.step(3.29, false, false, rng).empty());
    EXPECT_FALSE(ctrl.active());

    // 重新激活后遇正式横幅（banner_active=true）：即便 detected=true 且已过 next_press_at_s 也必须立刻复位且零按键。
    EXPECT_TRUE(ctrl.step(4.0, true, false, rng).empty());
    EXPECT_TRUE(ctrl.step(4.1, true, false, rng).empty());
    EXPECT_TRUE(ctrl.active());
    EXPECT_TRUE(ctrl.step(5.5, true, /*banner_active=*/true, rng).empty());
    EXPECT_FALSE(ctrl.active());
    EXPECT_EQ(ctrl.confirm_streak(), 0);
    // 验证确实彻底复位：单帧命中不能直接重新激活。
    EXPECT_TRUE(ctrl.step(5.6, true, false, rng).empty());
    EXPECT_FALSE(ctrl.active());
}

PETIT_TEST(RhythmFreePressBagShuffleWCoverageAndDistribution) {
    using namespace petit;

    // 覆盖 rng_state=0 与多个非零种子，确认洗牌袋严格保证每 3 轮内覆盖 W 且统计分布贴合上游常量。
    const std::array<std::uint32_t, 3> seeds = {0u, 11u, 20260412u};
    for (std::uint32_t seed : seeds) {
        RhythmFreePressController ctrl;
        std::uint32_t rng = seed;
        double now_s = 0.0;
        (void)ctrl.step(now_s, true, false, rng);
        now_s += 0.1;
        (void)ctrl.step(now_s, true, false, rng);
        EXPECT_TRUE(ctrl.active());

        constexpr int kRounds = 1800;
        int len_counts[4] = {0, 0, 0, 0};
        int repeat_pairs = 0;
        int diff_pairs = 0;
        std::vector<RhythmFreeKey> first_keys;
        first_keys.reserve(static_cast<std::size_t>(kRounds));

        for (int r = 0; r < kRounds; ++r) {
            now_s = ctrl.next_press_at_s();
            const auto keys = ctrl.step(now_s, true, false, rng);
            EXPECT_TRUE(keys.size() >= 1u && keys.size() <= 3u);
            ++len_counts[keys.size()];
            first_keys.push_back(keys.front());
            for (std::size_t i = 1u; i < keys.size(); ++i) {
                if (keys[i] == keys[i - 1u]) {
                    ++repeat_pairs;
                } else {
                    ++diff_pairs;
                }
            }
            const double gap = RhythmFreePressController::sample_combo_gap_s(rng);
            EXPECT_TRUE(gap >= RhythmFreePressController::kComboGapMinS - 1e-12 &&
                        gap <= RhythmFreePressController::kComboGapMaxS + 1e-12);
        }

        // 每 3 轮一个洗牌袋周期：周期内首键必同时包含 A / W / D（100% 保证 W 在 3 轮内出现）。
        for (int b = 0; b + 3 <= kRounds; b += 3) {
            bool seen_a = false;
            bool seen_w = false;
            bool seen_d = false;
            for (int k = 0; k < 3; ++k) {
                const RhythmFreeKey fk = first_keys[static_cast<std::size_t>(b + k)];
                if (fk == RhythmFreeKey::A) seen_a = true;
                if (fk == RhythmFreeKey::W) seen_w = true;
                if (fk == RhythmFreeKey::D) seen_d = true;
            }
            EXPECT_TRUE(seen_a && seen_w && seen_d);
        }

        const double p1 = static_cast<double>(len_counts[1]) / static_cast<double>(kRounds);
        const double p2 = static_cast<double>(len_counts[2]) / static_cast<double>(kRounds);
        const double p3 = static_cast<double>(len_counts[3]) / static_cast<double>(kRounds);
        EXPECT_NEAR(p1, 0.55, 0.05);
        EXPECT_NEAR(p2, 0.27, 0.05);
        EXPECT_NEAR(p3, 0.18, 0.05);
        EXPECT_TRUE(repeat_pairs > 100);
        EXPECT_TRUE(diff_pairs > 100);
    }
}

PETIT_TEST(RhythmFreePressVisionScoreAndBannerHardGuard) {
    using namespace petit;

    const Rect expected_roi{520, 495, 240, 95};
    EXPECT_EQ(kFreePressRoi, expected_roi);
    EXPECT_NEAR(kFreePressMatchThreshold, 0.85, 1e-12);

    const Image tpl_bgra = make_synthetic_free_press_bgra(120, 36);
    const Image tpl_bgr = to_bgr24(tpl_bgra.view());

    // 空白/无提示帧不命中。
    const Image blank_frame = make_textured_720_frame();
    const double blank_score = detect_free_press_score(blank_frame.view(), tpl_bgra.view(), false);
    EXPECT_TRUE(blank_score < kFreePressMatchThreshold);
    EXPECT_FALSE(detect_free_press(blank_frame.view(), tpl_bgra.view(), false));

    // BGRA32 模板贴入 kFreePressRoi 内：掩膜 NCC >= 0.85，且 banner_fast_hit=true 硬守卫返回 0.0。
    Image hit_frame_bgra = make_textured_720_frame();
    paste_bgra_into_bgr(hit_frame_bgra, tpl_bgra, 560, 520);
    const double hit_score = detect_free_press_score(hit_frame_bgra.view(), tpl_bgra.view(), false);
    EXPECT_TRUE(hit_score >= kFreePressMatchThreshold);
    EXPECT_TRUE(detect_free_press(hit_frame_bgra.view(), tpl_bgra.view(), false));
    EXPECT_NEAR(detect_free_press_score(hit_frame_bgra.view(), tpl_bgra.view(), /*banner_fast_hit=*/true),
                0.0,
                1e-12);
    EXPECT_FALSE(detect_free_press(hit_frame_bgra.view(), tpl_bgra.view(), /*banner_fast_hit=*/true));

    // 传入 1280x720 CoordMapper 保持一致命中。
    CoordMapper mapper_720(1280, 720);
    EXPECT_TRUE(detect_free_press_score(hit_frame_bgra.view(), tpl_bgra.view(), false, &mapper_720) >=
                kFreePressMatchThreshold);

    // BGR24 无 Alpha 模板同样支持 >= 0.85 命中与横幅硬守卫。
    Image hit_frame_bgr = make_textured_720_frame();
    paste_bgr_into_bgr(hit_frame_bgr, tpl_bgr, 560, 520);
    EXPECT_TRUE(detect_free_press_score(hit_frame_bgr.view(), tpl_bgr.view(), false) >=
                kFreePressMatchThreshold);
    EXPECT_NEAR(detect_free_press_score(hit_frame_bgr.view(), tpl_bgr.view(), true), 0.0, 1e-12);

    // 模板贴在 kFreePressRoi 之外不得误触发。
    Image outside_frame = make_textured_720_frame();
    paste_bgra_into_bgr(outside_frame, tpl_bgra, 80, 80);
    EXPECT_TRUE(detect_free_press_score(outside_frame.view(), tpl_bgra.view(), false) <
                kFreePressMatchThreshold);

    // 空图像与空模板安全返回 0.0。
    EXPECT_NEAR(detect_free_press_score(ImageView{}, tpl_bgra.view(), false), 0.0, 1e-12);
    EXPECT_NEAR(detect_free_press_score(hit_frame_bgra.view(), ImageView{}, false), 0.0, 1e-12);
}

PETIT_TEST(BenchmarkDirRunnerSchemaAndGuards) {
    using namespace petit;

    // 空路径与不存在目录均须安全返回结构化 schema v1 错误报告（零崩溃、脱敏无路径泄漏）。
    const auto empty_rep = run_onnx_models_benchmark_dir(std::filesystem::path{}, 2, 1, 5);
    EXPECT_FALSE(empty_rep.ok);
    EXPECT_EQ(empty_rep.error_code, std::string("MODELS_DIR_EMPTY"));
    const auto empty_json = parse_json(empty_rep.to_json());
    EXPECT_TRUE(empty_json.ok() && empty_json.value.is_object());
    EXPECT_EQ(require_json_field(empty_json.value, "schema_version").as_int(), 1);
    EXPECT_FALSE(require_json_field(empty_json.value, "ok").as_bool());
    EXPECT_EQ(require_json_field(empty_json.value, "error_code").as_string(), "MODELS_DIR_EMPTY");

    const auto missing_rep =
        run_onnx_models_benchmark_dir(std::filesystem::path("/nonexistent/petit_models_dir_404"), 2, 1, 5);
    EXPECT_FALSE(missing_rep.ok);
    EXPECT_EQ(missing_rep.error_code, std::string("MODELS_DIR_NOT_FOUND"));
    const std::string missing_dump = missing_rep.to_json();
    EXPECT_TRUE(missing_dump.find("petit_models_dir_404") == std::string::npos);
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
    std::cout << "[test_benchmark_and_free_press] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
