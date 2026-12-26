#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/ort_session.hpp"
#include "petit/reticle_tiny_classifier.hpp"

namespace fs = std::filesystem;

namespace {

fs::path resolve_repo_resource_dir_reticle() {
    if (const char* env_dir = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_dir != nullptr && env_dir[0] != '\0') {
        return fs::path(env_dir);
    }
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

class ScopedEnvVarReticle {
public:
    ScopedEnvVarReticle(const char* name, std::optional<std::string> new_val) : name_(name) {
        if (const char* old = std::getenv(name); old != nullptr) {
            old_val_ = std::string(old);
        }
        apply(new_val);
    }
    ~ScopedEnvVarReticle() { apply(old_val_); }

private:
    void apply(const std::optional<std::string>& val) {
#ifdef _WIN32
        _putenv_s(name_.c_str(), val.has_value() ? val->c_str() : "");
#else
        if (val.has_value()) {
            setenv(name_.c_str(), val->c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
#endif
    }
    std::string name_;
    std::optional<std::string> old_val_;
};

petit::Image make_coastal_scene_1280x720() {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < 1280; ++x) {
            if (y < 240) {
                row[x * 3 + 0] = 210;
                row[x * 3 + 1] = 175;
                row[x * 3 + 2] = 140;
            } else {
                const int wave = ((x * 7 + y * 13) % 11) - 5;
                row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(168 + wave, 0, 255));
                row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(124 + wave, 0, 255));
                row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(48 + wave, 0, 255));
            }
        }
    }
    return img;
}

} // namespace

PETIT_TEST(ReticleTinyClassifierBoundariesAndZeroOrtLifecycle) {
    // 1. 静态权重规模合理且远小于原 FP32 ONNX (224 KB) 与 ORT Session RSS (~26 MB)
    const std::size_t bytes = petit::ReticleTinyClassifier::static_weight_bytes();
    EXPECT_TRUE(bytes > 0u && bytes < 70u * 1024u);

    // 2. 非法输入与完全越界裁窗返回明确错误码，零崩溃
    petit::Image empty_img;
    auto r_empty = petit::ReticleTinyClassifier::classify_result(empty_img.view(), 64, 64);
    EXPECT_FALSE(r_empty.ok());
    EXPECT_EQ(r_empty.code, petit::ErrorCode::PerceptionEmptyFrame);

    petit::Image tiny_img(16, 16, petit::PixelFormat::BGR24, 128);
    auto r_tiny = petit::ReticleTinyClassifier::classify_result(tiny_img.view(), 8, 8);
    EXPECT_FALSE(r_tiny.ok());

    petit::Image frame = make_coastal_scene_1280x720();
    auto r_oob = petit::ReticleTinyClassifier::classify_result(frame.view(), -500, -500);
    EXPECT_FALSE(r_oob.ok());

    // 3. 零磁盘文件直接启用内置极速分类器，不依赖 ORT 运行时
    petit::ReticleClassifierAI ai;
    EXPECT_FALSE(ai.ready());
    EXPECT_EQ(ai.configured_backend(), petit::ReticleClassifierAI::Backend::BuiltinTiny);
    EXPECT_FALSE(ai.classify(frame.view(), 640, 360).has_value());

    int hook_calls = 0;
    double last_ms = -1.0;
    bool last_ok = false;
    struct HookState {
        int* calls;
        double* ms;
        bool* ok;
    } hs{&hook_calls, &last_ms, &last_ok};
    ai.set_outcome_hook(
        [](void* ctx, bool ok, double ms) {
            auto* st = static_cast<HookState*>(ctx);
            (*st->calls)++;
            *st->ms = ms;
            *st->ok = ok;
        },
        &hs);

    ai.load_builtin(2);
    EXPECT_TRUE(ai.ready());
    EXPECT_EQ(ai.active_backend(), petit::ReticleClassifierAI::Backend::BuiltinTiny);
    EXPECT_EQ(ai.intra_threads(), 2);
    EXPECT_EQ(ai.active_ep(), petit::ActiveExecutionProvider::BuiltinTiny);

    const auto res = ai.classify_result(frame.view(), 820, 400, 1.0, 1.0);
    EXPECT_TRUE(res.ok());
    EXPECT_EQ(res.value.label, petit::ReticleClass::None);
    EXPECT_TRUE(res.value.probs[static_cast<std::size_t>(petit::ReticleClass::None)] >= 0.90);
    EXPECT_EQ(hook_calls, 1);
    EXPECT_TRUE(last_ok);
    EXPECT_TRUE(last_ms >= 0.0);

    // 4. BGRA32 四通道输入与 BGR24 逐概率完全一致
    petit::Image bgra(frame.width(), frame.height(), petit::PixelFormat::BGRA32);
    for (int y = 0; y < frame.height(); ++y) {
        const std::uint8_t* sr = frame.row(y);
        std::uint8_t* dr = bgra.row(y);
        for (int x = 0; x < frame.width(); ++x) {
            dr[x * 4 + 0] = sr[x * 3 + 0];
            dr[x * 4 + 1] = sr[x * 3 + 1];
            dr[x * 4 + 2] = sr[x * 3 + 2];
            dr[x * 4 + 3] = 255u;
        }
    }
    const auto res_bgra = ai.classify_result(bgra.view(), 820, 400, 1.0, 1.0);
    EXPECT_TRUE(res_bgra.ok());
    for (std::size_t k = 0; k < 4u; ++k) {
        EXPECT_NEAR(res_bgra.value.probs[k], res.value.probs[k], 1e-6);
    }

    // 5. reset() 完整清理状态
    ai.reset();
    EXPECT_FALSE(ai.ready());
    EXPECT_EQ(ai.intra_threads(), 0);

    // 6. 环境变量回退开关验证（PETIT_RETICLE_CLS_BACKEND=ort）
    {
        ScopedEnvVarReticle env("PETIT_RETICLE_CLS_BACKEND", std::string("ort"));
        petit::ReticleClassifierAI ai_ort;
        EXPECT_EQ(ai_ort.configured_backend(), petit::ReticleClassifierAI::Backend::Ort);
    }

    // 7. 零磁盘 .onnx 场景：默认 BuiltinTiny 通过 ReticleClassifierAI::load 与 ModelRegistry::ensure_loaded 直接就绪
    {
        petit::ReticleClassifierAI ai_nodisk;
        std::string err = "stale";
        EXPECT_TRUE(ai_nodisk.load(fs::path("nonexistent_reticle_cls.onnx"), 2, &err));
        EXPECT_TRUE(ai_nodisk.ready());
        EXPECT_TRUE(err.empty());
        EXPECT_EQ(ai_nodisk.active_backend(), petit::ReticleClassifierAI::Backend::BuiltinTiny);
        EXPECT_EQ(ai_nodisk.active_ep(), petit::ActiveExecutionProvider::BuiltinTiny);
        EXPECT_EQ(ai_nodisk.intra_threads(), 2);

        const fs::path empty_dir = fs::temp_directory_path() / "petit_reticle_zero_disk_registry_test";
        std::error_code ec;
        fs::remove_all(empty_dir, ec);
        fs::create_directories(empty_dir, ec);
        petit::ResourceResolver empty_res(empty_dir, fs::path{});

        petit::perception::onnx::ModelRegistry reg;
        petit::perception::onnx::ModelRegistryConfig cfg{};
        cfg.inference = petit::InferenceConfig::from_cores(8, 4);
        cfg.inference_ep = petit::InferenceEp::Auto;
        reg.configure(empty_res, cfg);

        const auto load_res = reg.ensure_loaded(petit::perception::onnx::ModelId::ReticleCls, 10.0);
        EXPECT_TRUE(load_res.ok());
        EXPECT_TRUE(reg.is_loaded(petit::perception::onnx::ModelId::ReticleCls));
        const auto st = reg.status(petit::perception::onnx::ModelId::ReticleCls);
        EXPECT_TRUE(st.ready);
        EXPECT_EQ(st.active_ep, petit::ActiveExecutionProvider::BuiltinTiny);
        EXPECT_EQ(st.resolved, petit::ModelPrecision::Int8);
        EXPECT_EQ(st.filename, std::string("builtin_reticle_tiny"));
        EXPECT_EQ(st.rel_path, std::string("builtin://reticle_tiny"));
        EXPECT_EQ(st.intra_threads, 2);
        EXPECT_EQ(st.load_count, std::uint64_t{1});

        const auto* ret = reg.get_reticle(12.0);
        EXPECT_TRUE(ret != nullptr && ret->ready());
        const auto cls_res = ret->classify_result(frame.view(), 820, 400, 1.0, 1.0);
        EXPECT_TRUE(cls_res.ok());
        EXPECT_EQ(cls_res.value.label, petit::ReticleClass::None);
        fs::remove_all(empty_dir, ec);
    }
}

PETIT_TEST(ReticleTinyClassifierSunsetNegativesAndL1Speed) {
    // 暖红夕阳沙滩、粉紫渐变沙滩与暗红斑块严格零误报（p_red 远低于业务确认门槛 0.35）
    petit::Image warm_sand(1280, 720, petit::PixelFormat::BGR24);
    warm_sand.fill_bgr(95, 125, 190);

    petit::Image plum_sand(1280, 720, petit::PixelFormat::BGR24);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = plum_sand.row(y);
        for (int x = 0; x < 1280; ++x) {
            const double t = static_cast<double>(x) / 1280.0;
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::lround(104.0 - 16.0 * t));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::lround(80.0 + 48.0 * t));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::lround(126.0 + 68.0 * t));
        }
    }
    petit::Image blotch_sand = plum_sand.clone();
    blotch_sand.fill_rect_bgr({580, 280, 64, 48}, 82, 74, 146);

    const std::array<const petit::Image*, 3> negs = {&warm_sand, &plum_sand, &blotch_sand};
    for (const petit::Image* img : negs) {
        const auto r = petit::ReticleTinyClassifier::classify_result(img->view(), 612, 304, 1.0, 1.0);
        EXPECT_TRUE(r.ok());
        EXPECT_EQ(r.value.label, petit::ReticleClass::None);
        EXPECT_TRUE(r.value.probs[static_cast<std::size_t>(petit::ReticleClass::Red)] < 0.05);
    }

    // L1 微基准：验证单次零堆分配推理速度极快（实测 ~0.011 ms）
    double sink = 0.0;
    for (int i = 0; i < 100; ++i) {
        auto r = petit::ReticleTinyClassifier::classify_l1_only(warm_sand.view(), 640, 360, 1.0, 1.0);
        EXPECT_TRUE(r.ok());
        sink += r.value.confidence;
    }
    constexpr int kIters = 1000;
    const auto t0 = std::chrono::steady_clock::now();
    for (int i = 0; i < kIters; ++i) {
        auto r = petit::ReticleTinyClassifier::classify_l1_only(warm_sand.view(), 640, 360, 1.0, 1.0);
        sink += r.value.confidence;
    }
    const double l1_us =
        std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t0).count() /
        static_cast<double>(kIters);
    std::cout << "  [BENCH] ReticleTinyClassifier L1-only 1T avg = " << l1_us << " us ("
              << (l1_us / 1000.0) << " ms) [sink=" << sink << "]\n";
    // 给不同宿主机/无 AVX2 调试构建筑底上限，Release AVX2 实测 < 20 us
    EXPECT_TRUE(l1_us < 200.0);
}

PETIT_TEST(ReticleTinyClassifierLazyUnpackThreadSafetyAndDeterminism) {
    // 多线程并发执行 L1 与 L2 推理，验证惰性权重解包（std::call_once）线程安全且输出逐比特确定。
    const petit::Image frame = make_coastal_scene_1280x720();
    const auto ref_l1 = petit::ReticleTinyClassifier::classify_l1_only(frame.view(), 820, 400, 1.0, 1.0);
    const auto ref_l2 = petit::ReticleTinyClassifier::classify_l2_exact(frame.view(), 820, 400, 1.0, 1.0);
    EXPECT_TRUE(ref_l1.ok());
    EXPECT_TRUE(ref_l2.ok());

    constexpr int kThreads = 8;
    std::array<bool, kThreads> ok_flags{};
    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        workers.emplace_back([&, t]() {
            bool all_ok = true;
            for (int i = 0; i < 16; ++i) {
                const auto r1 = petit::ReticleTinyClassifier::classify_l1_only(frame.view(), 820, 400, 1.0, 1.0);
                const auto r2 = petit::ReticleTinyClassifier::classify_l2_exact(frame.view(), 820, 400, 1.0, 1.0);
                if (!r1.ok() || !r2.ok() ||
                    r1.value.label != ref_l1.value.label ||
                    r2.value.label != ref_l2.value.label) {
                    all_ok = false;
                    break;
                }
                for (std::size_t k = 0; k < 4u; ++k) {
                    if (std::abs(r1.value.probs[k] - ref_l1.value.probs[k]) > 1e-7 ||
                        std::abs(r2.value.probs[k] - ref_l2.value.probs[k]) > 1e-7) {
                        all_ok = false;
                        break;
                    }
                }
            }
            ok_flags[static_cast<std::size_t>(t)] = all_ok;
        });
    }
    for (auto& th : workers) {
        th.join();
    }
    for (int t = 0; t < kThreads; ++t) {
        EXPECT_TRUE(ok_flags[static_cast<std::size_t>(t)]);
    }
}

PETIT_TEST(ReticleTinyClassifierRealEvalParityAndOrtAbBenchmark) {
    // 1. 显式 ORT 后端仍严格拒收残缺 protobuf stub（默认 BuiltinTiny 不再依赖磁盘文件）。
    {
        const fs::path bad_stub = fs::temp_directory_path() / "petit_reticle_tiny_bad_stub.onnx";
        {
            std::ofstream ofs(bad_stub, std::ios::binary | std::ios::trunc);
            const std::uint8_t stub[] = {0x08u, 0x07u, 0x12u, 0x04u, 't', 'e', 's', 't'};
            ofs.write(reinterpret_cast<const char*>(stub), sizeof(stub));
        }
        petit::ReticleClassifierAI ai_ort_bad;
        ai_ort_bad.set_backend(petit::ReticleClassifierAI::Backend::Ort);
        std::string bad_err;
        EXPECT_FALSE(ai_ort_bad.load(bad_stub, 2, &bad_err));
        EXPECT_FALSE(ai_ort_bad.ready());
        std::error_code ec;
        fs::remove(bad_stub, ec);
    }

    const fs::path repo_res = resolve_repo_resource_dir_reticle();
    const fs::path fp32_path = repo_res / "model/coastal/reticle_cls.onnx";
    if (!fs::is_regular_file(fp32_path)) {
        std::cout << "  [INFO] reticle_cls.onnx retired; skipping optional ORT A/B parity.\n";
        return;
    }

    // 2. 若 ORT 可用且本地保留历史 reticle_cls.onnx，做 BuiltinTiny vs ORT 端到端一致性验证
    if (!petit::OrtRuntime::instance().available()) {
        std::cout << "  [INFO] ORT DLL not present; skipping ORT A/B parity.\n";
        return;
    }

    petit::ReticleClassifierAI ai_ort;
    ai_ort.set_backend(petit::ReticleClassifierAI::Backend::Ort);
    std::string ort_err;
    EXPECT_TRUE(ai_ort.load(fp32_path, 1, &ort_err));
    EXPECT_EQ(ai_ort.active_backend(), petit::ReticleClassifierAI::Backend::Ort);

    petit::ReticleClassifierAI ai_tiny;
    EXPECT_TRUE(ai_tiny.load(fp32_path, 1, &ort_err));
    EXPECT_EQ(ai_tiny.active_backend(), petit::ReticleClassifierAI::Backend::BuiltinTiny);

    {
        const petit::Image synth = make_coastal_scene_1280x720();
        const auto ref = ai_ort.classify_result(synth.view(), 820, 400, 1.0, 1.0);
        const auto cand = ai_tiny.classify_result(synth.view(), 820, 400, 1.0, 1.0);
        EXPECT_TRUE(ref.ok());
        EXPECT_TRUE(cand.ok());
        EXPECT_EQ(cand.value.label, ref.value.label);
    }

    // 3. 若显式指定 PETIT_RETICLE_EVAL_FULLFRAMES_BIN，运行 132 帧真实 Eval 集全量 A/B 精度与速度门禁
    const char* eval_env = std::getenv("PETIT_RETICLE_EVAL_FULLFRAMES_BIN");
    if (eval_env == nullptr || eval_env[0] == '\0') {
        std::cout << "  [INFO] PETIT_RETICLE_EVAL_FULLFRAMES_BIN not set; skipping external 132-frame A/B parity.\n";
        return;
    }
    const fs::path eval_bin(eval_env);
    if (!fs::is_regular_file(eval_bin)) {
        std::cout << "  [INFO] External eval fixture missing (" << eval_bin.string() << "); skipping.\n";
        return;
    }

    std::ifstream ifs(eval_bin, std::ios::binary);
    EXPECT_TRUE(ifs.good());
    std::int32_t n_samples = 0;
    ifs.read(reinterpret_cast<char*>(&n_samples), 4);
    EXPECT_EQ(n_samples, 132);

    int agree_cascade = 0;
    int agree_l2 = 0;
    int l1_fast_count = 0;
    int solid_total = 0;
    int solid_ok = 0;
    int red_total = 0;
    int red_ok = 0;
    double sum_dp = 0.0;
    double max_dp = 0.0;
    double tiny_total_us = 0.0;
    double ort_total_us = 0.0;
    double l1_fast_us = 0.0;

    for (int i = 0; i < n_samples; ++i) {
        std::int32_t w = 0, h = 0, cx = 0, cy = 0;
        float us = 1.0f, vs = 1.0f;
        ifs.read(reinterpret_cast<char*>(&w), 4);
        ifs.read(reinterpret_cast<char*>(&h), 4);
        ifs.read(reinterpret_cast<char*>(&cx), 4);
        ifs.read(reinterpret_cast<char*>(&cy), 4);
        ifs.read(reinterpret_cast<char*>(&us), 4);
        ifs.read(reinterpret_cast<char*>(&vs), 4);
        petit::Image img(w, h, petit::PixelFormat::BGR24);
        ifs.read(reinterpret_cast<char*>(img.data()), static_cast<std::streamsize>(w) * h * 3);
        EXPECT_TRUE(ifs.good());

        const auto to0 = std::chrono::steady_clock::now();
        const auto ref = ai_ort.classify_result(img.view(), cx, cy, us, vs);
        const auto to1 = std::chrono::steady_clock::now();
        EXPECT_TRUE(ref.ok());
        ort_total_us += std::chrono::duration<double, std::micro>(to1 - to0).count();

        const auto tt0 = std::chrono::steady_clock::now();
        const auto det = petit::ReticleTinyClassifier::classify_with_detail(img.view(), cx, cy, us, vs);
        const auto tt1 = std::chrono::steady_clock::now();
        EXPECT_TRUE(det.ok());
        const double cur_us = std::chrono::duration<double, std::micro>(tt1 - tt0).count();
        tiny_total_us += cur_us;
        if (det.value.early_exited_l1) {
            ++l1_fast_count;
            l1_fast_us += cur_us;
        }

        const auto l2 = petit::ReticleTinyClassifier::classify_l2_exact(img.view(), cx, cy, us, vs);
        EXPECT_TRUE(l2.ok());
        if (l2.value.label == ref.value.label) ++agree_l2;

        const auto& cand = det.value.result;
        if (cand.label == ref.value.label) ++agree_cascade;
        if (ref.value.label == petit::ReticleClass::Solid) {
            ++solid_total;
            if (cand.label == petit::ReticleClass::Solid) ++solid_ok;
        }
        if (ref.value.label == petit::ReticleClass::Red) {
            ++red_total;
            if (cand.label == petit::ReticleClass::Red) ++red_ok;
        }
        for (std::size_t k = 0; k < 4u; ++k) {
            const double d = std::abs(cand.probs[k] - ref.value.probs[k]);
            sum_dp += d;
            max_dp = std::max(max_dp, d);
        }
    }

    const double parity_cascade = static_cast<double>(agree_cascade) / static_cast<double>(n_samples);
    const double parity_l2 = static_cast<double>(agree_l2) / static_cast<double>(n_samples);
    const double mean_dp = sum_dp / (4.0 * static_cast<double>(n_samples));
    const double avg_ort_us = ort_total_us / static_cast<double>(n_samples);
    const double avg_tiny_us = tiny_total_us / static_cast<double>(n_samples);
    const double avg_l1_fast_us = (l1_fast_count > 0) ? (l1_fast_us / static_cast<double>(l1_fast_count)) : 0.0;

    std::cout << "  [EVAL 132 PARITY] cascade=" << agree_cascade << "/" << n_samples
              << " (" << (parity_cascade * 100.0) << "%)"
              << " | l2_exact=" << agree_l2 << "/" << n_samples
              << " (" << (parity_l2 * 100.0) << "%)"
              << " | solid=" << solid_ok << "/" << solid_total
              << " | l1_early_exit=" << l1_fast_count << "/" << n_samples
              << " (" << (100.0 * l1_fast_count / n_samples) << "%)"
              << " | mean_dp=" << mean_dp << " max_dp=" << max_dp << "\n";
    std::cout << "  [EVAL 132 SPEED ] ORT_FP32_1T=" << avg_ort_us << " us"
              << " | TinyCascade_1T=" << avg_tiny_us << " us (" << (avg_ort_us / std::max(1.0, avg_tiny_us)) << "x)"
              << " | L1_fast_path=" << avg_l1_fast_us << " us (" << (avg_ort_us / std::max(1.0, avg_l1_fast_us)) << "x)\n";

    // 硬精度门禁：独立 Eval 132 样本一致率 >= 99.0%（目标 >= 99.5%），solid/red 零误判！
    EXPECT_TRUE(parity_cascade >= 0.990);
    EXPECT_TRUE(parity_l2 >= 0.995);
    EXPECT_EQ(solid_ok, solid_total);
    EXPECT_EQ(red_ok, red_total);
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
    std::cout << "[test_reticle_tiny_classifier] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
