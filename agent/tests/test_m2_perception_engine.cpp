#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/json_lite.hpp"
#include "petit/model_metrics.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"

namespace fs = std::filesystem;

namespace {

struct ScopedTempDir {
    fs::path path;
    explicit ScopedTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_m2_engine_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

petit::Image make_gradient_bgr(int w, int h) {
    petit::Image img(w, h, petit::PixelFormat::BGR24);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = static_cast<std::uint8_t>((x * 7 + y * 3) & 0xFF);
            row[x * 3 + 1] = static_cast<std::uint8_t>((x * 5 + y * 11 + 40) & 0xFF);
            row[x * 3 + 2] = static_cast<std::uint8_t>((x * 13 + y * 2 + 90) & 0xFF);
        }
    }
    return img;
}

fs::path resolve_repo_res_dir() {
    const std::string from_env = PETIT_REPO_RESOURCE_DIR;
    if (!from_env.empty() && fs::is_directory(from_env)) {
        return fs::path(from_env);
    }
    fs::path cur = fs::current_path();
    for (int i = 0; i < 6; ++i) {
        const fs::path cand = cur / "resource" / "resource";
        if (fs::is_directory(cand / "model")) return cand;
        if (!cur.has_parent_path() || cur.parent_path() == cur) break;
        cur = cur.parent_path();
    }
    return {};
}

} // namespace

PETIT_TEST(M2InferenceEpParsingAndMaaMapping) {
    using namespace petit;
    EXPECT_EQ(parse_inference_ep("auto"), InferenceEp::Auto);
    EXPECT_EQ(parse_inference_ep("  AUTO "), InferenceEp::Auto);
    EXPECT_EQ(parse_inference_ep("nnapi"), InferenceEp::Nnapi);
    EXPECT_EQ(parse_inference_ep("NNAPI"), InferenceEp::Nnapi);
    EXPECT_EQ(parse_inference_ep("xnnpack"), InferenceEp::Xnnpack);
    EXPECT_EQ(parse_inference_ep(" XnnPack "), InferenceEp::Xnnpack);
    EXPECT_EQ(parse_inference_ep("cpu"), InferenceEp::Cpu);
    EXPECT_EQ(parse_inference_ep("ncnn"), InferenceEp::Ncnn);
    EXPECT_EQ(parse_inference_ep("bogus"), InferenceEp::Auto);

    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Auto)), "auto");
    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Nnapi)), "nnapi");
    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Xnnpack)), "xnnpack");
    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Cpu)), "cpu");
    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Ncnn)), "ncnn");

    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Auto), 0);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Nnapi), 0);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Xnnpack), 0);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Cpu), 1);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Ncnn), 6);
}

PETIT_TEST(M2UnifiedOpsNchwLetterboxAndBufferReuseEquivalence) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 1. NCHW BGR->RGB /255 精度等价 + 预分配缓冲零重分配复用。
    const Image src = make_gradient_bgr(97, 53);
    std::vector<float> buf;
    EXPECT_TRUE(pack_bgr_to_nchw_rgb_into(src.view(), buf));
    EXPECT_EQ(buf.size(), static_cast<std::size_t>(3 * 97 * 53));
    const float* first_ptr = buf.data();
    const std::size_t plane = static_cast<std::size_t>(97 * 53);
    for (int y = 0; y < 53; ++y) {
        const std::uint8_t* row = src.row(y);
        for (int x = 0; x < 97; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y * 97 + x);
            EXPECT_NEAR(buf[idx], static_cast<float>(row[x * 3 + 2]) / 255.0f, 1e-6);
            EXPECT_NEAR(buf[plane + idx], static_cast<float>(row[x * 3 + 1]) / 255.0f, 1e-6);
            EXPECT_NEAR(buf[2u * plane + idx], static_cast<float>(row[x * 3 + 0]) / 255.0f, 1e-6);
        }
    }
    EXPECT_TRUE(pack_bgr_to_nchw_rgb_into(src.view(), buf));
    EXPECT_EQ(buf.data(), first_ptr);

    // 2. 融合 Q11 定点双线性 Letterbox 与参考双精度双线性误差 <= 1/255，且灰边严格等于 114/255。
    const Image frame = make_gradient_bgr(640, 360);
    std::vector<float> lb_buf;
    LetterboxGeometry geom{};
    EXPECT_TRUE(letterbox_bgr_to_nchw_into(frame.view(), 320, 192, lb_buf, &geom));
    EXPECT_EQ(geom.resized_w, 320);
    EXPECT_EQ(geom.resized_h, 180);
    EXPECT_EQ(geom.pad_x, 0);
    EXPECT_EQ(geom.pad_y, 6);
    const float* lb_ptr = lb_buf.data();
    EXPECT_TRUE(letterbox_bgr_to_nchw_into(frame.view(), 320, 192, lb_buf, &geom));
    EXPECT_EQ(lb_buf.data(), lb_ptr);

    const std::size_t lb_plane = static_cast<std::size_t>(320 * 192);
    // 顶部/底部 6 行 padding 必须精确等于 114/255。
    EXPECT_NEAR(lb_buf[0], 114.0f / 255.0f, 1e-6);
    EXPECT_NEAR(lb_buf[lb_plane + 319], 114.0f / 255.0f, 1e-6);
    EXPECT_NEAR(lb_buf[2u * lb_plane + static_cast<std::size_t>(191 * 320 + 160)], 114.0f / 255.0f, 1e-6);

    const Image ref_resized = resize(frame.view(), 320, 180, InterpMode::Bilinear);
    float max_diff = 0.0f;
    for (int y = 0; y < 180; ++y) {
        const std::uint8_t* rr = ref_resized.row(y);
        const std::size_t dst_row = static_cast<std::size_t>(6 + y) * 320u;
        for (int x = 0; x < 320; ++x) {
            const float dr = std::fabs(lb_buf[dst_row + x] - static_cast<float>(rr[x * 3 + 2]) / 255.0f);
            const float dg = std::fabs(lb_buf[lb_plane + dst_row + x] - static_cast<float>(rr[x * 3 + 1]) / 255.0f);
            const float db = std::fabs(lb_buf[2u * lb_plane + dst_row + x] - static_cast<float>(rr[x * 3 + 0]) / 255.0f);
            max_diff = std::max({max_diff, dr, dg, db});
        }
    }
    EXPECT_TRUE(max_diff <= (1.0f / 255.0f) + 1e-5f);
}

PETIT_TEST(M2UnifiedOpsSoftmaxLogitGapAndYoloNmsEquivalence) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 1. 全区间扫描 4 类 logits，验证 logit-gap 零 exp 快路径与 double std::exp 100% 分类等价。
    constexpr int gw = 64;
    constexpr int gh = 48;
    const std::size_t hw = static_cast<std::size_t>(gw * gh);
    std::vector<float> logits(4u * hw, 0.0f);
    for (std::size_t i = 0; i < hw; ++i) {
        const float phase = static_cast<float>(i % 257u) * 0.07f - 8.5f;
        logits[0u * hw + i] = std::sin(phase) * 4.0f;
        logits[1u * hw + i] = std::cos(phase * 1.3f) * 4.0f;
        logits[2u * hw + i] = std::sin(phase * 0.7f + 1.1f) * 4.0f;
        logits[3u * hw + i] = std::cos(phase * 0.5f - 0.8f) * 4.0f;
    }
    // 注入 NaN/Inf 防御用例。
    logits[10] = std::numeric_limits<float>::quiet_NaN();
    logits[hw + 20] = std::numeric_limits<float>::infinity();

    Image wl_fast, wa_fast, so_fast;
    softmax_threshold_inland(logits.data(), gw, gh, 4, 0.42, 0.50, 0.45, wl_fast, wa_fast, so_fast);

    int mismatches = 0;
    for (int y = 0; y < gh; ++y) {
        for (int x = 0; x < gw; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y * gw + x);
            const double l0 = logits[0u * hw + idx];
            const double l1 = logits[1u * hw + idx];
            const double l2 = logits[2u * hw + idx];
            const double l3 = logits[3u * hw + idx];
            std::uint8_t exp_wl = 0, exp_wa = 0, exp_so = 0;
            if (std::isfinite(l0) && std::isfinite(l1) && std::isfinite(l2) && std::isfinite(l3)) {
                const double m = std::max({l0, l1, l2, l3});
                const double e0 = std::exp(l0 - m);
                const double e1 = std::exp(l1 - m);
                const double e2 = std::exp(l2 - m);
                const double e3 = std::exp(l3 - m);
                const double inv = 1.0 / (e0 + e1 + e2 + e3);
                if (e1 * inv >= 0.42) exp_wl = 255;
                if (e2 * inv >= 0.50) exp_wa = 255;
                if (e3 * inv >= 0.45) exp_so = 255;
            }
            if (wl_fast.row(y)[x] != exp_wl || wa_fast.row(y)[x] != exp_wa || so_fast.row(y)[x] != exp_so) {
                ++mismatches;
            }
        }
    }
    EXPECT_EQ(mismatches, 0);

    // 2. 统一 YOLO 解码 + 按类 NMS（验证跨类重叠保留、同类高 IoU 抑制、类别独立阈值）。
    LetterboxGeometry geom{};
    geom.input_w = 640;
    geom.input_h = 384;
    geom.resized_w = 640;
    geom.resized_h = 360;
    geom.pad_x = 0;
    geom.pad_y = 12;
    geom.scale = 0.5;
    geom.src_w = 1280;
    geom.src_h = 720;
    geom.roi_w = 1280;
    geom.roi_h = 720;
    geom.clip_w = 1280;
    geom.clip_h = 720;

    constexpr int kN = 4;
    std::vector<float> raw(6u * kN, 0.0f);
    auto set_at = [&](int attr, int a, float v) { raw[static_cast<std::size_t>(attr * kN + a)] = v; };
    // a0: cls0 score=0.80 -> [200, 100, 280, 160]
    set_at(0, 0, 120.0f); set_at(1, 0, 77.0f); set_at(2, 0, 40.0f); set_at(3, 0, 30.0f); set_at(4, 0, 0.80f);
    // a1: cls0 高重叠 score=0.65 -> 被 NMS 抑制
    set_at(0, 1, 121.0f); set_at(1, 1, 77.0f); set_at(2, 1, 40.0f); set_at(3, 1, 30.0f); set_at(4, 1, 0.65f);
    // a2: cls1 跨类同框 score=0.30 (>=0.26) -> 跨类保留
    set_at(0, 2, 120.0f); set_at(1, 2, 77.0f); set_at(2, 2, 40.0f); set_at(3, 2, 30.0f); set_at(5, 2, 0.30f);
    // a3: cls1 低于 gold 阈值 (0.24 < 0.26) -> 过滤
    set_at(0, 3, 300.0f); set_at(1, 3, 150.0f); set_at(2, 3, 40.0f); set_at(3, 3, 30.0f); set_at(5, 3, 0.24f);

    const int64_t shape[3] = {1, 6, kN};
    const float thr[2] = {0.20f, 0.26f};
    const auto boxes = decode_yolo_ultralytics(raw.data(), shape, geom, 0.20f, 0.45, 2, thr, true);
    EXPECT_EQ(boxes.size(), std::size_t{2});
    EXPECT_EQ(boxes[0].class_id, 0);
    EXPECT_EQ(boxes[1].class_id, 1);
    EXPECT_NEAR(boxes[0].x1, 200.0, 1e-4);
    EXPECT_NEAR(boxes[0].x2, 280.0, 1e-4);
}

PETIT_TEST(M2NnapiProbeApprovalFallbackCircuitBreakerAndPersistence) {
    using namespace petit;
    using namespace petit::perception::onnx;

    ScopedTempDir tmp("nnapi_probe");
    const fs::path cache_file = tmp.path / "nnapi_probe_cache.json";
    NnapiProbeCache cache(cache_file);

    std::vector<std::string> emitted;
    common::ProtocolEmitter emitter([&](std::string_view line) { emitted.emplace_back(line); });

    NnapiProbeConfig cfg{};
    cfg.max_abs_diff_limit = 0.15f;
    cfg.min_mask_agreement = 0.98;
    cfg.max_latency_ratio = 1.00;
    cfg.probe_warmup = 1;
    cfg.probe_iters = 3;

    // 场景 A：NNAPI 精度达标且快于 XNNPACK -> 自检通过并落盘；重载后命中缓存零重复探测。
    int xnn_calls = 0;
    int nnapi_calls = 0;
    auto xnn_good = [&]() -> Result<ProbeRunOutput> {
        ++xnn_calls;
        return Result<ProbeRunOutput>::success(
            ProbeRunOutput{{2.0f, -1.0f, -2.0f, -1.0f, 3.0f, -2.0f}, {1, 3, 1, 2}, 12.0});
    };
    auto nnapi_good = [&]() -> Result<ProbeRunOutput> {
        ++nnapi_calls;
        return Result<ProbeRunOutput>::success(
            ProbeRunOutput{{1.95f, -0.98f, -2.02f, -1.03f, 2.96f, -1.97f}, {1, 3, 1, 2}, 6.5});
    };
    const std::string fp_a = NnapiProbeCache::make_fingerprint("coastal_seg_int8.onnx", 2048, "1.22.0", "devA");
    const auto v_a = cache.probe_or_get("coastal_seg", fp_a, xnn_good, nnapi_good, cfg, &emitter, 3);
    EXPECT_TRUE(v_a.probed);
    EXPECT_TRUE(v_a.enable_nnapi);
    EXPECT_FALSE(v_a.from_cache);
    EXPECT_EQ(v_a.reason, std::string("approved"));
    EXPECT_TRUE(emitted.empty());
    EXPECT_EQ(xnn_calls, 4);
    EXPECT_EQ(nnapi_calls, 4);

    // 重新从磁盘加载缓存，必须命中缓存且不再触发 runner。
    NnapiProbeCache reloaded(cache_file);
    EXPECT_TRUE(reloaded.load_from_disk().ok());
    const auto v_a_cached = reloaded.probe_or_get("coastal_seg", fp_a, xnn_good, nnapi_good, cfg, &emitter, 3);
    EXPECT_TRUE(v_a_cached.enable_nnapi);
    EXPECT_TRUE(v_a_cached.from_cache);
    EXPECT_EQ(xnn_calls, 4);
    EXPECT_EQ(nnapi_calls, 4);

    // 场景 B：NNAPI 输出误差超标 -> 自动回退 XNNPACK 并上报 MODEL_EP_FALLBACK。
    emitted.clear();
    auto nnapi_bad_acc = [&]() -> Result<ProbeRunOutput> {
        return Result<ProbeRunOutput>::success(
            ProbeRunOutput{{0.5f, 1.5f, -2.0f, 2.5f, 0.0f, -2.0f}, {1, 3, 1, 2}, 5.0});
    };
    const std::string fp_b = NnapiProbeCache::make_fingerprint("inland_seg_v7.onnx", 4096, "1.22.0", "devA");
    const auto v_b = cache.probe_or_get("inland_seg_v7", fp_b, xnn_good, nnapi_bad_acc, cfg, &emitter, 3);
    EXPECT_FALSE(v_b.enable_nnapi);
    EXPECT_EQ(v_b.reason, std::string("accuracy_exceeded"));
    EXPECT_EQ(emitted.size(), std::size_t{1});
    EXPECT_TRUE(emitted[0].find("@@PETIT:METRIC@@ ") == 0);
    EXPECT_TRUE(emitted[0].find("\"MODEL_EP_FALLBACK\"") != std::string::npos);
    EXPECT_TRUE(emitted[0].find("\"actual_ep\":\"xnnpack\"") != std::string::npos);
    EXPECT_TRUE(emitted[0].find("\"accuracy_exceeded\"") != std::string::npos);

    // 场景 C：NNAPI 慢于 XNNPACK -> 自动回退 XNNPACK 并上报 MODEL_EP_FALLBACK。
    emitted.clear();
    auto nnapi_slow = [&]() -> Result<ProbeRunOutput> {
        return Result<ProbeRunOutput>::success(
            ProbeRunOutput{{2.0f, -1.0f, -2.0f, -1.0f, 3.0f, -2.0f}, {1, 3, 1, 2}, 18.0});
    };
    const auto v_c = cache.probe_or_get("fish_det", "fp_slow", xnn_good, nnapi_slow, cfg, &emitter, 3);
    EXPECT_FALSE(v_c.enable_nnapi);
    EXPECT_EQ(v_c.reason, std::string("slower_than_xnnpack"));
    EXPECT_EQ(emitted.size(), std::size_t{1});
    EXPECT_TRUE(emitted[0].find("\"slower_than_xnnpack\"") != std::string::npos);

    // 场景 D：NNAPI 推理崩溃/失败 -> 回退 XNNPACK 并上报 probe_failed。
    emitted.clear();
    auto nnapi_crash = [&]() -> Result<ProbeRunOutput> {
        return Result<ProbeRunOutput>::failure(ErrorCode::ModelInferFailed, "nnapi driver error");
    };
    const auto v_d = cache.probe_or_get("beach_seg", "fp_crash", xnn_good, nnapi_crash, cfg, &emitter, 3);
    EXPECT_FALSE(v_d.enable_nnapi);
    EXPECT_EQ(v_d.reason, std::string("probe_failed"));
    EXPECT_EQ(emitted.size(), std::size_t{1});
    EXPECT_TRUE(emitted[0].find("\"MODEL_EP_FALLBACK\"") != std::string::npos);

    // 场景 E：运行期连续失败 3 次触发熔断 + 连续慢帧 5 次触发熔断并上报 MODEL_EP_CIRCUIT_OPEN。
    EpCircuitBreaker cb_err(3, 5, 100.0);
    std::string reason;
    EXPECT_FALSE(cb_err.record_outcome(false, 10.0, &reason));
    EXPECT_FALSE(cb_err.record_outcome(false, 10.0, &reason));
    EXPECT_TRUE(cb_err.record_outcome(false, 10.0, &reason));
    EXPECT_TRUE(cb_err.is_open());
    EXPECT_EQ(reason, std::string("consecutive_infer_errors"));

    emitted.clear();
    ModelDiagnostics::emit_ep_circuit_open(emitter, "coastal_seg", ActiveExecutionProvider::Xnnpack, reason, 3, 10.0);
    EXPECT_EQ(emitted.size(), std::size_t{1});
    EXPECT_TRUE(emitted[0].find("\"MODEL_EP_CIRCUIT_OPEN\"") != std::string::npos);
    EXPECT_TRUE(emitted[0].find("\"actual_ep\":\"xnnpack\"") != std::string::npos);

    EpCircuitBreaker cb_slow(3, 4, 80.0);
    EXPECT_FALSE(cb_slow.record_outcome(true, 95.0, &reason));
    EXPECT_FALSE(cb_slow.record_outcome(true, 95.0, &reason));
    EXPECT_FALSE(cb_slow.record_outcome(true, 40.0, &reason)); // 正常帧打断慢帧计数
    EXPECT_EQ(cb_slow.consecutive_slow(), 0);
    EXPECT_FALSE(cb_slow.record_outcome(true, 95.0, &reason));
    EXPECT_FALSE(cb_slow.record_outcome(true, 95.0, &reason));
    EXPECT_FALSE(cb_slow.record_outcome(true, 95.0, &reason));
    EXPECT_TRUE(cb_slow.record_outcome(true, 95.0, &reason));
    EXPECT_EQ(reason, std::string("consecutive_slow_frames"));
}

PETIT_TEST(M2ZeroSilentErrorCodesRateLimitingAndPersistentWorker) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 1. OrtSession 显式错误码（绝不静默吞错）。
    OrtSession sess;
    auto missing_res = sess.load_result(fs::path("nonexistent_model_xyz_m2.onnx"), 1);
    EXPECT_FALSE(missing_res.ok());
    EXPECT_EQ(missing_res.code, ErrorCode::ModelFileMissing);

    std::vector<float> dummy_in(16, 0.0f);
    std::vector<float> out_buf;
    std::vector<int64_t> out_shape;
    auto unloaded_res = sess.run_float_into_result("input", dummy_in.data(), {1, 16}, "logits", out_buf, out_shape);
    EXPECT_FALSE(unloaded_res.ok());
    EXPECT_EQ(unloaded_res.code, ErrorCode::ModelLoadFailed);

    auto bad_shape_res = sess.run_float_into_result("input", dummy_in.data(), {1, -4}, "logits", out_buf, out_shape);
    EXPECT_FALSE(bad_shape_res.ok());
    EXPECT_EQ(bad_shape_res.code, ErrorCode::ModelShapeMismatch);

    // 2. ModelDiagnostics 5s 窗口聚合节流验证。
    std::vector<std::string> err_lines;
    auto& diag = ModelDiagnostics::instance();
    diag.reset_rate_limiter_for_tests();
    diag.set_emitter(common::ProtocolEmitter([&](std::string_view line) { err_lines.emplace_back(line); }));
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "boom", 100.0);
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "boom", 101.0);
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "boom", 102.0);
    EXPECT_EQ(err_lines.size(), std::size_t{1});
    diag.report_model_error("fish_det", ErrorCode::ModelInferFailed, "boom", 106.0);
    EXPECT_EQ(err_lines.size(), std::size_t{2});
    EXPECT_TRUE(err_lines[1].find("\"repeat_count\":3") != std::string::npos);
    diag.clear_emitter();

    // 3. 常驻轻量工作线程复跑 12 次必须复用同一工作线程 ID，零 OS 线程反复创建/销毁。
    SingleWorkerExecutor executor;
    std::thread::id first_worker_tid{};
    for (int i = 0; i < 12; ++i) {
        std::thread::id iter_tid{};
        int main_ran = 0;
        executor.run_parallel(
            [&]() { iter_tid = std::this_thread::get_id(); },
            [&]() { main_ran = 1; });
        EXPECT_EQ(main_ran, 1);
        if (i == 0) {
            first_worker_tid = iter_tid;
        } else {
            EXPECT_EQ(iter_tid, first_worker_tid);
        }
        EXPECT_TRUE(iter_tid != std::this_thread::get_id());
    }
}

PETIT_TEST(M2ModelRegistryLazyLoadIdleEvictionAndFramePerceptionSharing) {
    using namespace petit;
    using namespace petit::perception;
    using namespace petit::perception::onnx;

    const fs::path repo_res = resolve_repo_res_dir();
    if (repo_res.empty() || !OrtRuntime::instance().available()) {
        std::cout << "  [M2] repo resource or ORT unavailable, skipping real ORT registry test\n";
        return;
    }

    ResourceResolver resolver(repo_res, fs::path{});
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(/*real_cores=*/8, /*configured=*/4);
    cfg.inference_ep = InferenceEp::Xnnpack;
    cfg.idle_ttl_s = 60.0;
    for (auto& p : cfg.precision_prefs) p = "fp32";

    ModelRegistry reg;
    reg.configure(resolver, cfg);
    // 1. 刚配置完必须 0 模型常驻内存（彻底按需懒加载）。
    EXPECT_EQ(reg.loaded_count(), std::size_t{0});

    // 2. 按需加载砍树双模型（chop_tile_seg + inland_seg_v7）：单跑满预算 4 核！
    auto* chop = reg.get_chop_tile_seg(10.0);
    auto* inland = reg.get_inland_seg(10.0);
    EXPECT_TRUE(chop != nullptr && chop->ready());
    EXPECT_TRUE(inland != nullptr && inland->ready());
    EXPECT_EQ(reg.loaded_count(), std::size_t{2});
    EXPECT_EQ(chop->intra_threads(), 4);
    EXPECT_EQ(inland->intra_threads(), 4);

    // 3. 绑定 FramePerception：同帧连续运行 chop_tile_seg + inland_seg_v7 仅缩放 1 次 480x288！
    const Image frame = make_gradient_bgr(1280, 720);
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 1u);
    {
        ScopedFramePerception scope(fp);
        auto r_chop = chop->segment_result(frame.view());
        auto r_inland = inland->segment_result(frame.view());
        EXPECT_TRUE(r_chop.ok());
        EXPECT_TRUE(r_inland.ok());
    }
    EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{1});
    EXPECT_EQ(fp.stats().resize_cache_hits, std::uint64_t{1});

    // 4. 同帧连续运行 coastal_seg + beach_seg 仅缩放 1 次 320x192！
    auto* coastal = reg.get_coastal_seg(20.0);
    auto* beach = reg.get_beach_seg(20.0);
    EXPECT_TRUE(coastal != nullptr && coastal->ready());
    EXPECT_TRUE(beach != nullptr && beach->ready());
    EXPECT_EQ(coastal->intra_threads(), 4); // 单跑不浪费半核！
    EXPECT_EQ(reg.loaded_count(), std::size_t{4});

    fp.reset_for_frame(frame.view(), 2u);
    fp.reset_stats();
    {
        ScopedFramePerception scope(fp);
        auto r_coastal = coastal->segment_result(frame.view(), 320, 180);
        auto r_beach = beach->segment_result(frame.view(), 320, 192);
        EXPECT_TRUE(r_coastal.ok());
        EXPECT_TRUE(r_beach.ok());
    }
    EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{1});
    EXPECT_EQ(fp.stats().resize_cache_hits, std::uint64_t{1});

    // 5. 空闲超时卸载：t=75s 时 t=10s 加载的 chop+inland 超出 60s TTL 被自动释放，t=20s 的 coastal+beach 保留！
    const std::size_t evicted = reg.release_idle(75.0, 60.0);
    EXPECT_EQ(evicted, std::size_t{2});
    EXPECT_FALSE(reg.is_loaded(ModelId::ChopTileSeg));
    EXPECT_FALSE(reg.is_loaded(ModelId::InlandSeg));
    EXPECT_TRUE(reg.is_loaded(ModelId::CoastalSeg));
    EXPECT_TRUE(reg.is_loaded(ModelId::BeachSeg));
    EXPECT_EQ(reg.loaded_count(), std::size_t{2});

    // 6. 任务切换释放：切换到无模型日常任务 PetitClaimMail -> 全部释放至 0。
    reg.prepare_for_action("PetitClaimMail", 80.0);
    EXPECT_EQ(reg.loaded_count(), std::size_t{0});

    // 7. 切换到砍树任务 PetitAutoWoodcutting -> 仅加载 InlandSeg + ChopTileSeg 2 个模型。
    reg.prepare_for_action("PetitAutoWoodcutting", 81.0);
    EXPECT_EQ(reg.loaded_count(), std::size_t{2});
    EXPECT_TRUE(reg.is_loaded(ModelId::InlandSeg));
    EXPECT_TRUE(reg.is_loaded(ModelId::ChopTileSeg));

    // 8. 验证 OrtSession::run_float_into_result 零拷贝预分配输出缓冲地址复用与输出确定性。
    const fs::path reticle_path = repo_res / "model/coastal/reticle_cls.onnx";
    OrtSession s;
    EXPECT_TRUE(s.load_result(reticle_path, 2, InferenceEp::Xnnpack).ok());
    const std::vector<float> inp(3u * 96u * 96u, 0.5f);
    std::vector<float> out_buf;
    std::vector<int64_t> out_shape;
    EXPECT_TRUE(s.run_float_into_result("input", inp.data(), {1, 3, 96, 96}, "logits", out_buf, out_shape).ok());
    EXPECT_EQ(out_buf.size(), std::size_t{4});
    const std::vector<float> first_vals = out_buf;
    const float* stable_ptr = out_buf.data();
    EXPECT_TRUE(s.run_float_into_result("input", inp.data(), {1, 3, 96, 96}, "logits", out_buf, out_shape).ok());
    EXPECT_EQ(out_buf.data(), stable_ptr);
    for (std::size_t i = 0; i < 4u; ++i) {
        EXPECT_NEAR(out_buf[i], first_vals[i], 1e-6);
    }
}

PETIT_TEST(M2ProbeStrictNoSilentFallbackRollbackAndWorkerExceptions) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 1. NnapiProbeCache::probe_or_get 必须校验张量维度序列（即使元素总数同为 4，shape 不一致也必判 shape_or_nan）。
    {
        std::vector<std::string> emitted;
        common::ProtocolEmitter emitter([&](std::string_view line) { emitted.emplace_back(line); });
        NnapiProbeCache cache;
        NnapiProbeConfig cfg{};
        cfg.probe_warmup = 0;
        cfg.probe_iters = 1;
        auto xnn_runner = []() -> Result<ProbeRunOutput> {
            ProbeRunOutput o{};
            o.tensor = {1.0f, 2.0f, 3.0f, 4.0f};
            o.shape = {1, 4};
            o.elapsed_ms = 2.0;
            return Result<ProbeRunOutput>::success(std::move(o));
        };
        auto nnapi_shape_bad = []() -> Result<ProbeRunOutput> {
            ProbeRunOutput o{};
            o.tensor = {1.0f, 2.0f, 3.0f, 4.0f};
            o.shape = {2, 2};
            o.elapsed_ms = 1.0;
            return Result<ProbeRunOutput>::success(std::move(o));
        };
        const auto v = cache.probe_or_get("shape_model", "fp_shape", xnn_runner, nnapi_shape_bad, cfg, &emitter, 0);
        EXPECT_FALSE(v.enable_nnapi);
        EXPECT_EQ(v.reason, std::string("shape_or_nan"));
        EXPECT_FALSE(emitted.empty());
        EXPECT_TRUE(emitted.back().find("MODEL_EP_FALLBACK") != std::string::npos);
    }

    // 2. NnapiProbeCache::load_from_disk 拒绝超过 1 MiB 上限的异常文件。
    {
        const fs::path big_path = fs::temp_directory_path() / "petit_m2_oversize_probe_cache.json";
        std::error_code ec;
        fs::remove(big_path, ec);
        {
            std::ofstream ofs(big_path, std::ios::binary | std::ios::trunc);
            const std::string block(4096u, ' ');
            for (int i = 0; i < 260; ++i) ofs.write(block.data(), static_cast<std::streamsize>(block.size()));
        }
        NnapiProbeCache cache(big_path);
        const auto lr = cache.load_from_disk();
        EXPECT_FALSE(lr.ok());
        EXPECT_EQ(lr.code, ErrorCode::StorageIoFailed);
        fs::remove(big_path, ec);
    }

    // 3. SingleWorkerExecutor::run_parallel 异常安全与 RAII 等满 worker 防栈引用 UAF。
    {
        SingleWorkerExecutor exec;
        bool caught_worker_exc = false;
        try {
            exec.run_parallel([]() { throw std::runtime_error("worker_boom"); }, []() {});
        } catch (const std::runtime_error& e) {
            caught_worker_exc = (std::string(e.what()) == "worker_boom");
        }
        EXPECT_TRUE(caught_worker_exc);

        std::atomic<bool> worker_finished{false};
        bool caught_main_exc = false;
        try {
            exec.run_parallel(
                [&]() {
                    std::this_thread::sleep_for(std::chrono::milliseconds(15));
                    worker_finished.store(true, std::memory_order_release);
                },
                []() { throw std::runtime_error("main_boom"); });
        } catch (const std::runtime_error& e) {
            caught_main_exc = (std::string(e.what()) == "main_boom");
        }
        EXPECT_TRUE(caught_main_exc);
        // 退栈后 worker_finished 必须已置 true，证明 RAII 守卫等满工作线程后才展开调用栈。
        EXPECT_TRUE(worker_finished.load(std::memory_order_acquire));
    }

    // 4. ModelDiagnostics::clear_emitter 注销后不再调用旧回调（杜绝进程内注销 UAF）。
    {
        int calls = 0;
        ModelDiagnostics::instance().set_emitter(
            common::ProtocolEmitter([&](std::string_view) { ++calls; }));
        ModelDiagnostics::instance().clear_emitter();
        ModelDiagnostics::instance().report_model_error("clear_test", ErrorCode::ModelInferFailed, "should_not_emit", 100.0);
        EXPECT_EQ(calls, 0);
    }

    // 5. Shift Left：NNAPI 运行期安全门控、前置探测判定与惰性单次探针状态机单测。
    EXPECT_FALSE(OrtRuntime::is_nnapi_runtime_safe_for_abi(false, true, true, 2u, false));
    EXPECT_FALSE(OrtRuntime::is_nnapi_runtime_safe_for_abi(true, true, true, 2u, true));
    EXPECT_FALSE(OrtRuntime::is_nnapi_runtime_safe_for_abi(true, false, false, 0u, false));
    EXPECT_FALSE(OrtRuntime::is_nnapi_runtime_safe_for_abi(true, true, false, 2u, false));
    EXPECT_FALSE(OrtRuntime::is_nnapi_runtime_safe_for_abi(true, true, true, 0u, false));
    EXPECT_TRUE(OrtRuntime::is_nnapi_runtime_safe_for_abi(true, true, true, 1u, false));

    EXPECT_FALSE(should_probe_android_nnapi(/*append_symbol_found=*/false, /*is_x86_abi=*/false, /*env_disabled=*/false));
    EXPECT_FALSE(should_probe_android_nnapi(/*append_symbol_found=*/true, /*is_x86_abi=*/true, /*env_disabled=*/false));
    EXPECT_FALSE(should_probe_android_nnapi(/*append_symbol_found=*/true, /*is_x86_abi=*/false, /*env_disabled=*/true));
    EXPECT_FALSE(should_probe_android_nnapi(/*append_symbol_found=*/true, /*is_x86_abi=*/true, /*env_disabled=*/true));
    EXPECT_TRUE(should_probe_android_nnapi(/*append_symbol_found=*/true, /*is_x86_abi=*/false, /*env_disabled=*/false));

    EXPECT_TRUE(is_nnapi_disabled_env_value("1"));
    EXPECT_TRUE(is_nnapi_disabled_env_value("true"));
    EXPECT_TRUE(is_nnapi_disabled_env_value("TRUE"));
    EXPECT_TRUE(is_nnapi_disabled_env_value("Yes"));
    EXPECT_TRUE(is_nnapi_disabled_env_value("  yes \t"));
    EXPECT_FALSE(is_nnapi_disabled_env_value(""));
    EXPECT_FALSE(is_nnapi_disabled_env_value("0"));
    EXPECT_FALSE(is_nnapi_disabled_env_value("false"));
    EXPECT_FALSE(is_nnapi_disabled_env_value("no"));

    // 5b. 过滤纯软件 nnapi-reference 与纯 CPU 设备，仅放行具备硬件加速能力的 NNAPI 设备。
    EXPECT_FALSE(is_nnapi_hardware_device("nnapi-reference", kNnapiDeviceTypeCpu));
    EXPECT_FALSE(is_nnapi_hardware_device("nnapi-reference", std::nullopt));
    EXPECT_FALSE(is_nnapi_hardware_device("NNAPI-Reference-Fallback", kNnapiDeviceTypeAccelerator));
    EXPECT_FALSE(is_nnapi_hardware_device("vendor-cpu", kNnapiDeviceTypeCpu));
    EXPECT_TRUE(is_nnapi_hardware_device("qti-dsp", kNnapiDeviceTypeAccelerator));
    EXPECT_TRUE(is_nnapi_hardware_device("qti-gpu", kNnapiDeviceTypeGpu));
    EXPECT_TRUE(is_nnapi_hardware_device("mtk-neuron", kNnapiDeviceTypeOther));
    EXPECT_TRUE(is_nnapi_hardware_device("qti-hta", std::nullopt));

    // 5c. 动态 env 开关前置门控：禁止冻结在 LazyOnceBool 内部，运行期切换即时生效且硬件探针至多执行 1 次。
    {
        LazyOnceBool hw_cache;
        std::atomic<int> hw_probe_calls{0};
        auto hw_probe = [&]() noexcept {
            hw_probe_calls.fetch_add(1, std::memory_order_relaxed);
            return true;
        };
        // 首次禁用时短路返回 false，绝不触发也不冻结底层硬件探针。
        EXPECT_FALSE(evaluate_nnapi_availability(true, /*env_disabled=*/true, hw_cache, hw_probe));
        EXPECT_FALSE(hw_cache.evaluated());
        EXPECT_EQ(hw_probe_calls.load(), 0);
        // 动态取消禁用后执行唯一一次硬件探针并返回 true。
        EXPECT_TRUE(evaluate_nnapi_availability(true, /*env_disabled=*/false, hw_cache, hw_probe));
        EXPECT_TRUE(hw_cache.evaluated());
        EXPECT_EQ(hw_probe_calls.load(), 1);
        // 再次禁用必须即时生效返回 false，而非被缓存冻结为 true。
        EXPECT_FALSE(evaluate_nnapi_availability(true, /*env_disabled=*/true, hw_cache, hw_probe));
        // 重新启用直接命中缓存 true，不重复探测底层硬件。
        EXPECT_TRUE(evaluate_nnapi_availability(true, /*env_disabled=*/false, hw_cache, hw_probe));
        EXPECT_EQ(hw_probe_calls.load(), 1);
    }

    // 5d. NNAPI 探针单会话复用：每个候选 EP 仅创建 1 个会话跑完 warmup+iters，且 XNNPACK 跑完先释放再建 NNAPI。
    {
        NnapiProbeCache cache;
        NnapiProbeConfig cfg{};
        cfg.probe_warmup = 1;
        cfg.probe_iters = 3;
        const int total_runs = cfg.probe_warmup + cfg.probe_iters;

        int xnn_creates = 0, xnn_runs = 0, xnn_resets = 0;
        int nnapi_creates = 0, nnapi_runs = 0, nnapi_resets = 0;
        bool xnn_already_released_before_nnapi_create = false;

        struct FakeSession {
            bool active = false;
        };

        auto xnn_runner = make_reused_probe_runner<FakeSession>(
            total_runs,
            [&](FakeSession& s) -> Result<void> {
                ++xnn_creates;
                s.active = true;
                return Result<void>::success();
            },
            [&](FakeSession& s) -> Result<ProbeRunOutput> {
                EXPECT_TRUE(s.active);
                ++xnn_runs;
                return Result<ProbeRunOutput>::success(ProbeRunOutput{{0.1f, 0.9f, 0.2f, 0.8f}, {1, 2, 1, 2}, 10.0});
            },
            [&](FakeSession& s) noexcept {
                if (s.active) {
                    s.active = false;
                    ++xnn_resets;
                }
            });

        auto nnapi_runner = make_reused_probe_runner<FakeSession>(
            total_runs,
            [&](FakeSession& s) -> Result<void> {
                xnn_already_released_before_nnapi_create = (xnn_resets == 1);
                ++nnapi_creates;
                s.active = true;
                return Result<void>::success();
            },
            [&](FakeSession& s) -> Result<ProbeRunOutput> {
                EXPECT_TRUE(s.active);
                ++nnapi_runs;
                return Result<ProbeRunOutput>::success(ProbeRunOutput{{0.11f, 0.89f, 0.21f, 0.79f}, {1, 2, 1, 2}, 6.0});
            },
            [&](FakeSession& s) noexcept {
                if (s.active) {
                    s.active = false;
                    ++nnapi_resets;
                }
            });

        const auto v = cache.probe_or_get("reuse_model", "fp_reuse_1", xnn_runner, nnapi_runner, cfg, nullptr, 2);
        EXPECT_TRUE(v.enable_nnapi);
        EXPECT_EQ(xnn_creates, 1);
        EXPECT_EQ(xnn_runs, total_runs);
        EXPECT_EQ(xnn_resets, 1);
        EXPECT_EQ(nnapi_creates, 1);
        EXPECT_EQ(nnapi_runs, total_runs);
        EXPECT_EQ(nnapi_resets, 1);
        EXPECT_TRUE(xnn_already_released_before_nnapi_create);

        // 初始化失败时仅尝试创建 1 次，绝不重复建毁会话。
        int fail_creates = 0;
        int fail_runs = 0;
        auto failing_runner = make_reused_probe_runner<FakeSession>(
            total_runs,
            [&](FakeSession&) -> Result<void> {
                ++fail_creates;
                return Result<void>::failure(ErrorCode::ModelEpFallback, "nnapi init failed");
            },
            [&](FakeSession&) -> Result<ProbeRunOutput> {
                ++fail_runs;
                return Result<ProbeRunOutput>::failure(ErrorCode::ModelInferFailed, "unreachable");
            },
            [](FakeSession&) noexcept {});
        EXPECT_FALSE(failing_runner().ok());
        EXPECT_FALSE(failing_runner().ok());
        EXPECT_EQ(fail_creates, 1);
        EXPECT_EQ(fail_runs, 0);
    }

    // 惰性单次探针：构造期零探测；重复及并发调用仅触发一次并缓存真/假结果；无符号时恒零探测。
    {
        LazyOnceBool probe_ok;
        std::atomic<int> ok_calls{0};
        EXPECT_FALSE(probe_ok.evaluated());
        EXPECT_EQ(ok_calls.load(), 0);
        auto eval_ok = [&]() {
            return probe_ok.evaluate([&]() noexcept {
                ok_calls.fetch_add(1, std::memory_order_relaxed);
                return true;
            });
        };
        std::thread t1([&]() { EXPECT_TRUE(eval_ok()); });
        std::thread t2([&]() { EXPECT_TRUE(eval_ok()); });
        EXPECT_TRUE(eval_ok());
        t1.join();
        t2.join();
        EXPECT_TRUE(probe_ok.evaluated());
        EXPECT_EQ(ok_calls.load(), 1);

        LazyOnceBool probe_fail;
        std::atomic<int> fail_calls{0};
        for (int i = 0; i < 4; ++i) {
            EXPECT_FALSE(probe_fail.evaluate([&]() noexcept {
                fail_calls.fetch_add(1, std::memory_order_relaxed);
                return false;
            }));
        }
        EXPECT_TRUE(probe_fail.evaluated());
        EXPECT_EQ(fail_calls.load(), 1);

        LazyOnceBool probe_gated;
        std::atomic<int> gated_calls{0};
        auto check_gated = [&](bool sym_present) {
            return sym_present && probe_gated.evaluate([&]() noexcept {
                gated_calls.fetch_add(1, std::memory_order_relaxed);
                return true;
            });
        };
        EXPECT_FALSE(check_gated(false));
        EXPECT_FALSE(check_gated(false));
        EXPECT_FALSE(probe_gated.evaluated());
        EXPECT_EQ(gated_calls.load(), 0);
    }

    if (!OrtRuntime::instance().nnapi_symbol_present()) {
        EXPECT_FALSE(OrtRuntime::instance().nnapi_available());
    }

    // 6. 宿主机真实 ORT：禁止 NNAPI 探针静默回退 + 重载失败保护既有会话不丢失。
    const fs::path repo_res = resolve_repo_res_dir();
    if (repo_res.empty() || !OrtRuntime::instance().available()) {
        return;
    }
    const fs::path reticle_path = repo_res / "model/coastal/reticle_cls.onnx";
    OrtSession s;
    if (!OrtRuntime::instance().nnapi_available()) {
        const auto strict_nnapi = s.load_result(reticle_path, 2, InferenceEp::Nnapi, 0u, /*allow_ep_fallback=*/false);
        EXPECT_FALSE(strict_nnapi.ok());
        EXPECT_EQ(strict_nnapi.code, ErrorCode::ModelEpFallback);
        EXPECT_FALSE(s.loaded());
    }
    EXPECT_TRUE(s.load_result(reticle_path, 2, InferenceEp::Xnnpack).ok());
    EXPECT_TRUE(s.loaded());
    const auto bad_reload = s.load_result(repo_res / "model/coastal/does_not_exist_m2.onnx", 2, InferenceEp::Xnnpack);
    EXPECT_FALSE(bad_reload.ok());
    // 重载失败不得破坏原本可用的已加载会话！
    EXPECT_TRUE(s.loaded());
    const std::vector<float> inp(3u * 96u * 96u, 0.25f);
    std::vector<float> out_buf;
    std::vector<int64_t> out_shape;
    EXPECT_TRUE(s.run_float_into_result("input", inp.data(), {1, 3, 96, 96}, "logits", out_buf, out_shape).ok());
    EXPECT_EQ(out_buf.size(), std::size_t{4});
}

PETIT_TEST(M2EndToEndCircuitBreakerReloadAndCoastalAiBundleFacade) {
    using namespace petit;
    using namespace petit::perception::onnx;

    const fs::path repo_res = resolve_repo_res_dir();
    if (repo_res.empty() || !OrtRuntime::instance().available()) {
        return;
    }
    const fs::path reticle_path = repo_res / "model/coastal/reticle_cls.onnx";
    const fs::path tmp_cache = fs::temp_directory_path() / "petit_m2_cb_e2e_cache.json";
    std::error_code ec;
    fs::remove(tmp_cache, ec);

    std::vector<std::string> emitted;
    ModelDiagnostics::instance().set_emitter(
        common::ProtocolEmitter([&](std::string_view line) { emitted.emplace_back(line); }));

    ResourceResolver resolver(repo_res, fs::path{});
    CoastalAiBundle bundle;
    CoastalAiLoadOptions opts{};
    opts.inference = InferenceConfig::from_cores(8, 2);
    opts.inference_ep = InferenceEp::Xnnpack;
    opts.reticle_cls_precision = "fp32";
    opts.nnapi_cache_path = tmp_cache;
    opts.lazy_load = true;
    bundle.configure_lazy(resolver, opts);
    EXPECT_EQ(bundle.registry().loaded_count(), std::size_t{0});
    EXPECT_TRUE(bundle.registry().ensure_loaded(ModelId::ReticleCls, 1.0).ok());
    EXPECT_TRUE(bundle.reticle.ready());

    // 路径 A：通过真实 CoastalAiBundle::reticle.classify_result -> OrtSession 钩子 -> ModelRegistry::record_runtime_outcome
    // 连续慢帧触发端到端熔断 -> 自动切回 XNNPACK/CPU 重载 -> 持久化降级缓存 -> 上报 MODEL_EP_CIRCUIT_OPEN。
    emitted.clear();
    bundle.registry().set_nnapi_runtime_state_for_tests(
        ModelId::ReticleCls, reticle_path, "reticle_e2e_ok", /*failure_threshold=*/3, /*slow_threshold=*/2,
        /*slow_limit_ms=*/0.00001);
    const Image frame = make_gradient_bgr(1280, 720);
    auto r1 = bundle.reticle.classify_result(frame.view(), 640, 360);
    EXPECT_TRUE(r1.ok());
    EXPECT_EQ(bundle.registry().status(ModelId::ReticleCls).active_ep, ActiveExecutionProvider::Nnapi);

    auto r2 = bundle.reticle.classify_result(frame.view(), 640, 360);
    EXPECT_TRUE(r2.ok());
    const auto st_after_trip = bundle.registry().status(ModelId::ReticleCls);
    EXPECT_TRUE(st_after_trip.ready);
    EXPECT_TRUE(st_after_trip.active_ep != ActiveExecutionProvider::Nnapi);
    EXPECT_TRUE(st_after_trip.fell_back);
    EXPECT_TRUE(st_after_trip.fallback_reason.find("circuit_open:") == 0u);
    auto cached = bundle.registry().nnapi_cache().lookup("reticle_cls", "reticle_e2e_ok");
    EXPECT_TRUE(cached.has_value() && !cached->enable_nnapi);
    bool saw_circuit_open = false;
    for (const auto& line : emitted) {
        if (line.find("MODEL_EP_CIRCUIT_OPEN") != std::string::npos) saw_circuit_open = true;
    }
    EXPECT_TRUE(saw_circuit_open);

    // 路径 B：熔断后重载 XNNPACK 失败时，必须卸载残损会话、上报 MODEL_LOAD_FAILED，严禁残留 Nnapi 状态。
    emitted.clear();
    bundle.registry().set_nnapi_runtime_state_for_tests(
        ModelId::ReticleCls, repo_res / "model/coastal/missing_cb_reload.onnx", "reticle_e2e_fail",
        /*failure_threshold=*/3, /*slow_threshold=*/1, /*slow_limit_ms=*/0.00001);
    auto r3 = bundle.reticle.classify_result(frame.view(), 640, 360);
    EXPECT_TRUE(r3.ok());
    const auto st_after_fail = bundle.registry().status(ModelId::ReticleCls);
    EXPECT_FALSE(st_after_fail.ready);
    EXPECT_TRUE(st_after_fail.active_ep != ActiveExecutionProvider::Nnapi);
    EXPECT_FALSE(st_after_fail.load_error.empty());
    EXPECT_TRUE(st_after_fail.fallback_reason.find("circuit_open_reload_failed:") == 0u);
    bool saw_cb_fail_event = false;
    bool saw_reload_err_event = false;
    for (const auto& line : emitted) {
        if (line.find("MODEL_EP_CIRCUIT_OPEN") != std::string::npos) saw_cb_fail_event = true;
        if (line.find("MODEL_LOAD_FAILED") != std::string::npos) saw_reload_err_event = true;
    }
    EXPECT_TRUE(saw_cb_fail_event);
    EXPECT_TRUE(saw_reload_err_event);

    ModelDiagnostics::instance().clear_emitter();
    fs::remove(tmp_cache, ec);
}

PETIT_TEST(M2PlanANnapiPolicyCacheFirstPendingSentinelAndErrorLogging) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 1. Auto 与 Nnapi 允许尝试 NNAPI（Auto 走缓存前置 + 隔离子进程裁决），仅 Cpu / Xnnpack / Ncnn 彻底跳过；
    //    OrtSession::load_result 层的 build_ort_ep_chain 保持 Auto / Xnnpack / Ncnn 仅 XNNPACK -> CPU，
    //    仅上层裁决后显式传入 InferenceEp::Nnapi 时才包含 NNAPI。
    EXPECT_TRUE(should_attempt_nnapi_for_policy(InferenceEp::Auto));
    EXPECT_FALSE(should_attempt_nnapi_for_policy(InferenceEp::Cpu));
    EXPECT_FALSE(should_attempt_nnapi_for_policy(InferenceEp::Xnnpack));
    EXPECT_FALSE(should_attempt_nnapi_for_policy(InferenceEp::Ncnn));
    EXPECT_TRUE(should_attempt_nnapi_for_policy(InferenceEp::Nnapi));

    {
        const auto auto_chain = build_ort_ep_chain(InferenceEp::Auto, true, /*nnapi_available=*/true, /*xnnpack_disabled=*/false);
        EXPECT_EQ(auto_chain.size(), std::size_t{2});
        EXPECT_EQ(auto_chain[0], ActiveExecutionProvider::Xnnpack);
        EXPECT_EQ(auto_chain[1], ActiveExecutionProvider::Cpu);

        const auto auto_strict = build_ort_ep_chain(InferenceEp::Auto, false, /*nnapi_available=*/true, /*xnnpack_disabled=*/false);
        EXPECT_EQ(auto_strict.size(), std::size_t{2});
        EXPECT_EQ(auto_strict[0], ActiveExecutionProvider::Xnnpack);
        EXPECT_EQ(auto_strict[1], ActiveExecutionProvider::Cpu);

        const auto auto_no_xnn = build_ort_ep_chain(InferenceEp::Auto, true, /*nnapi_available=*/true, /*xnnpack_disabled=*/true);
        EXPECT_EQ(auto_no_xnn.size(), std::size_t{1});
        EXPECT_EQ(auto_no_xnn[0], ActiveExecutionProvider::Cpu);

        const auto nnapi_chain = build_ort_ep_chain(InferenceEp::Nnapi, true, /*nnapi_available=*/true, /*xnnpack_disabled=*/false);
        EXPECT_EQ(nnapi_chain.size(), std::size_t{3});
        EXPECT_EQ(nnapi_chain[0], ActiveExecutionProvider::Nnapi);
        EXPECT_EQ(nnapi_chain[1], ActiveExecutionProvider::Xnnpack);
        EXPECT_EQ(nnapi_chain[2], ActiveExecutionProvider::Cpu);

        const auto nnapi_strict = build_ort_ep_chain(InferenceEp::Nnapi, false, /*nnapi_available=*/true, /*xnnpack_disabled=*/false);
        EXPECT_EQ(nnapi_strict.size(), std::size_t{1});
        EXPECT_EQ(nnapi_strict[0], ActiveExecutionProvider::Nnapi);

        const auto cpu_chain = build_ort_ep_chain(InferenceEp::Cpu, true, /*nnapi_available=*/true, /*xnnpack_disabled=*/false);
        EXPECT_EQ(cpu_chain.size(), std::size_t{1});
        EXPECT_EQ(cpu_chain[0], ActiveExecutionProvider::Cpu);
    }

    {
        NnapiProbeCache cache;
        for (InferenceEp ep : {InferenceEp::Cpu, InferenceEp::Xnnpack, InferenceEp::Ncnn}) {
            int fp_calls = 0;
            int hw_calls = 0;
            int probe_calls = 0;
            int iso_calls = 0;
            const auto res = resolve_nnapi_ep_with_cache(
                ep, "coastal_seg", cache,
                [&]() { ++fp_calls; return std::string("fp_unused"); },
                [&]() { ++hw_calls; return true; },
                [&](std::string_view) {
                    ++probe_calls;
                    return NnapiProbeVerdict{};
                },
                [&](std::string_view) {
                    ++iso_calls;
                    return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}};
                });
            EXPECT_EQ(fp_calls, 0);
            EXPECT_EQ(hw_calls, 0);
            EXPECT_EQ(probe_calls, 0);
            EXPECT_EQ(iso_calls, 0);
            EXPECT_FALSE(res.ran_probe);
            EXPECT_EQ(res.effective_ep, (ep == InferenceEp::Cpu) ? InferenceEp::Cpu : InferenceEp::Xnnpack);
        }
    }

    // 2. 显式 InferenceEp::Nnapi 查缓存先于硬件探测：命中 enable_nnapi=false（含 probe_crashed）时零硬件探测。
    {
        NnapiProbeCache cache;
        NnapiProbeVerdict demoted{};
        demoted.probed = true;
        demoted.enable_nnapi = false;
        demoted.reason = "probe_crashed";
        demoted.baseline_ep = ActiveExecutionProvider::Cpu;
        demoted.baseline_p50_ms = 9.5;
        demoted.xnnpack_p50_ms = 9.5;
        demoted.fingerprint = "fp_demoted";
        cache.store("inland_seg_v7", demoted);

        int hw_calls = 0;
        int probe_calls = 0;
        const auto res = resolve_nnapi_ep_with_cache(
            InferenceEp::Nnapi, "inland_seg_v7", cache,
            []() { return std::string("fp_demoted"); },
            [&]() { ++hw_calls; return true; },
            [&](std::string_view) { ++probe_calls; return NnapiProbeVerdict{}; });
        EXPECT_TRUE(res.probe_hit_cache);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(probe_calls, 0);
        EXPECT_EQ(res.effective_ep, InferenceEp::Xnnpack);
        EXPECT_FALSE(res.emit_unavailable_fallback);
        EXPECT_NEAR(res.baseline_p50_ms, 9.5, 1e-6);

        // 缓存命中 enable_nnapi=true 时仅复核硬件开关，不复跑探针。
        NnapiProbeVerdict ok_v{};
        ok_v.probed = true;
        ok_v.enable_nnapi = true;
        ok_v.reason = "approved";
        ok_v.fingerprint = "fp_ok";
        cache.store("fish_det", ok_v);

        int hw_ok_calls = 0;
        int probe_ok_calls = 0;
        const auto res_ok = resolve_nnapi_ep_with_cache(
            InferenceEp::Nnapi, "fish_det", cache,
            []() { return std::string("fp_ok"); },
            [&]() { ++hw_ok_calls; return true; },
            [&](std::string_view) { ++probe_ok_calls; return NnapiProbeVerdict{}; });
        EXPECT_TRUE(res_ok.probe_hit_cache);
        EXPECT_EQ(hw_ok_calls, 1);
        EXPECT_EQ(probe_ok_calls, 0);
        EXPECT_EQ(res_ok.effective_ep, InferenceEp::Nnapi);

        // 缓存未命中且硬件不可用时，不执行探针并要求上报 nnapi_unavailable。
        int hw_miss_calls = 0;
        int probe_miss_calls = 0;
        const auto res_unavail = resolve_nnapi_ep_with_cache(
            InferenceEp::Nnapi, "beach_seg", cache,
            []() { return std::string("fp_miss"); },
            [&]() { ++hw_miss_calls; return false; },
            [&](std::string_view) { ++probe_miss_calls; return NnapiProbeVerdict{}; });
        EXPECT_FALSE(res_unavail.probe_hit_cache);
        EXPECT_EQ(hw_miss_calls, 1);
        EXPECT_EQ(probe_miss_calls, 0);
        EXPECT_TRUE(res_unavail.emit_unavailable_fallback);
        EXPECT_EQ(res_unavail.effective_ep, InferenceEp::Xnnpack);
    }

    // 3. "pending_probe" 哨兵落盘后模拟崩溃重启：下次启动直接判定 probe_crashed 永久跳过，且旧版 JSON 100% 兼容。
    {
        struct SimulatedNnapiCrash {};
        ScopedTempDir tmp("pending_sentinel");
        const fs::path crash_cache_file = tmp.path / "crash_cache.json";
        NnapiProbeCache cache(crash_cache_file);
        NnapiProbeConfig cfg{};
        cfg.probe_warmup = 0;
        cfg.probe_iters = 1;

        auto cpu_baseline = []() -> Result<ProbeRunOutput> {
            return Result<ProbeRunOutput>::success(
                ProbeRunOutput{{1.0f, 2.0f}, {1, 2}, 11.0, ActiveExecutionProvider::Cpu});
        };
        bool saw_pending_on_disk_before_crash = false;
        auto crashing_nnapi = [&]() -> Result<ProbeRunOutput> {
            std::ifstream ifs(crash_cache_file, std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            saw_pending_on_disk_before_crash =
                raw.find("\"pending_probe\":true") != std::string::npos &&
                raw.find("\"reason\":\"pending_probe\"") != std::string::npos &&
                raw.find("\"enable_nnapi\":false") != std::string::npos &&
                raw.find("\"baseline_ep\":\"cpu\"") != std::string::npos;
            throw SimulatedNnapiCrash{};
        };

        bool caught_crash = false;
        try {
            (void)cache.probe_or_get("crash_model", "fp_crash_1", cpu_baseline, crashing_nnapi, cfg, nullptr, 0);
        } catch (const SimulatedNnapiCrash&) {
            caught_crash = true;
        }
        EXPECT_TRUE(caught_crash);
        EXPECT_TRUE(saw_pending_on_disk_before_crash);

        // 模拟进程重启重新加载磁盘缓存。
        NnapiProbeCache restarted(crash_cache_file);
        EXPECT_TRUE(restarted.load_from_disk().ok());
        const auto after_restart = restarted.lookup("crash_model", "fp_crash_1");
        EXPECT_TRUE(after_restart.has_value());
        EXPECT_FALSE(after_restart->enable_nnapi);
        EXPECT_FALSE(after_restart->pending_probe);
        EXPECT_EQ(after_restart->reason, std::string("probe_crashed"));
        EXPECT_EQ(after_restart->baseline_ep, ActiveExecutionProvider::Cpu);

        int hw_calls = 0;
        int runner_calls = 0;
        const auto ep_after = resolve_nnapi_ep_with_cache(
            InferenceEp::Nnapi, "crash_model", restarted,
            []() { return std::string("fp_crash_1"); },
            [&]() { ++hw_calls; return true; },
            [&](std::string_view) { ++runner_calls; return NnapiProbeVerdict{}; });
        EXPECT_TRUE(ep_after.probe_hit_cache);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(runner_calls, 0);
        EXPECT_EQ(ep_after.effective_ep, InferenceEp::Xnnpack);

        // 旧版 JSON 缓存文件（无 pending_probe / baseline_ep / baseline_p50_ms）100% 向后兼容读取。
        const fs::path legacy_file = tmp.path / "legacy_cache.json";
        {
            std::ofstream ofs(legacy_file, std::ios::binary | std::ios::trunc);
            ofs << R"({"schema_version":1,"entries":{"reticle_cls":{"enable_nnapi":true,"reason":"approved","fingerprint":"fp_old","max_abs_diff":0.01,"mask_agreement":1.0,"nnapi_p50_ms":3.2,"xnnpack_p50_ms":6.4}}})";
        }
        NnapiProbeCache legacy(legacy_file);
        EXPECT_TRUE(legacy.load_from_disk().ok());
        const auto legacy_v = legacy.lookup("reticle_cls", "fp_old");
        EXPECT_TRUE(legacy_v.has_value());
        EXPECT_TRUE(legacy_v->enable_nnapi);
        EXPECT_FALSE(legacy_v->pending_probe);
        EXPECT_EQ(legacy_v->reason, std::string("approved"));
        EXPECT_EQ(legacy_v->baseline_ep, ActiveExecutionProvider::Xnnpack);
        EXPECT_NEAR(legacy_v->baseline_p50_ms, 6.4, 1e-6);
        EXPECT_NEAR(legacy_v->xnnpack_p50_ms, 6.4, 1e-6);
    }

    // 4. 探针正常完成覆盖哨兵为真实结果。
    {
        ScopedTempDir tmp("sentinel_overwrite");
        const fs::path ok_cache_file = tmp.path / "ok_cache.json";
        NnapiProbeCache cache(ok_cache_file);
        NnapiProbeConfig cfg{};
        cfg.probe_warmup = 0;
        cfg.probe_iters = 2;

        bool saw_sentinel_during_probe = false;
        auto base_runner = []() -> Result<ProbeRunOutput> {
            return Result<ProbeRunOutput>::success(
                ProbeRunOutput{{2.0f, -1.0f}, {1, 2}, 14.0, ActiveExecutionProvider::Cpu});
        };
        auto ok_nnapi = [&]() -> Result<ProbeRunOutput> {
            std::ifstream ifs(ok_cache_file, std::ios::binary);
            std::string raw((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            if (raw.find("\"reason\":\"pending_probe\"") != std::string::npos) {
                saw_sentinel_during_probe = true;
            }
            return Result<ProbeRunOutput>::success(
                ProbeRunOutput{{1.98f, -0.99f}, {1, 2}, 5.5, ActiveExecutionProvider::Nnapi});
        };
        const auto v = cache.probe_or_get("ok_model", "fp_ok_2", base_runner, ok_nnapi, cfg, nullptr, 0);
        EXPECT_TRUE(saw_sentinel_during_probe);
        EXPECT_TRUE(v.enable_nnapi);
        EXPECT_FALSE(v.pending_probe);
        EXPECT_EQ(v.reason, std::string("approved"));
        EXPECT_EQ(v.baseline_ep, ActiveExecutionProvider::Cpu);
        EXPECT_NEAR(v.baseline_p50_ms, 14.0, 1e-6);

        NnapiProbeCache reloaded(ok_cache_file);
        EXPECT_TRUE(reloaded.load_from_disk().ok());
        const auto rv = reloaded.lookup("ok_model", "fp_ok_2");
        EXPECT_TRUE(rv.has_value());
        EXPECT_TRUE(rv->enable_nnapi);
        EXPECT_FALSE(rv->pending_probe);
        EXPECT_EQ(rv->reason, std::string("approved"));
        EXPECT_EQ(rv->baseline_ep, ActiveExecutionProvider::Cpu);
        EXPECT_NEAR(rv->nnapi_p50_ms, 5.5, 1e-3);
        EXPECT_NEAR(rv->baseline_p50_ms, 14.0, 1e-3);
    }

    // 5. probe_failed 日志携带真实脱敏截断错误原文与真实回退后端名（CPU），且 XNNPACK 降级日志进程内仅打一次。
    {
        const auto prev_lvl = common::runtime_log_level();
        common::set_runtime_log_level(common::LogLevel::Info);
        std::vector<std::string> diag_lines;
        std::vector<std::string> metric_lines;
        ModelDiagnostics::instance().set_emitter(
            common::ProtocolEmitter([&](std::string_view line) { diag_lines.emplace_back(line); }));
        common::ProtocolEmitter metric_emitter([&](std::string_view line) { metric_lines.emplace_back(line); });

        NnapiProbeCache cache;
        NnapiProbeConfig cfg{};
        cfg.probe_warmup = 0;
        cfg.probe_iters = 1;
        const std::string long_tail(320u, 'Z');
        const std::string raw_err =
            "NNAPI compile failed\nBearer secret_nnapi_tok_999888 detail=" + long_tail;

        auto cpu_runner = []() -> Result<ProbeRunOutput> {
            return Result<ProbeRunOutput>::success(
                ProbeRunOutput{{0.2f, 0.8f}, {1, 2}, 10.0, ActiveExecutionProvider::Cpu});
        };
        auto fail_nnapi = [&]() -> Result<ProbeRunOutput> {
            return Result<ProbeRunOutput>::failure(ErrorCode::ModelInferFailed, raw_err);
        };
        const auto v = cache.probe_or_get("fail_model", "fp_fail_err", cpu_runner, fail_nnapi, cfg, &metric_emitter, 0,
                                          InferenceEp::Auto);
        EXPECT_FALSE(v.enable_nnapi);
        EXPECT_EQ(v.reason, std::string("probe_failed"));
        EXPECT_EQ(v.baseline_ep, ActiveExecutionProvider::Cpu);

        EXPECT_EQ(metric_lines.size(), std::size_t{1});
        EXPECT_TRUE(metric_lines[0].find("\"requested_ep\":\"auto\"") != std::string::npos);
        EXPECT_TRUE(metric_lines[0].find("\"actual_ep\":\"cpu\"") != std::string::npos);
        EXPECT_TRUE(metric_lines[0].find("\"baseline_ep\":\"cpu\"") != std::string::npos);

        bool saw_cpu_fallback_log = false;
        for (const auto& line : diag_lines) {
            if (line.find("NNAPI 首次自检回退 CPU: model=fail_model") != std::string::npos) {
                saw_cpu_fallback_log = true;
                EXPECT_TRUE(line.find("reason=probe_failed") != std::string::npos);
                EXPECT_TRUE(line.find("baseline_ep=cpu") != std::string::npos);
                EXPECT_TRUE(line.find("err=") != std::string::npos);
                EXPECT_TRUE(line.find("[REDACTED_SECRET]") != std::string::npos);
                EXPECT_TRUE(line.find("secret_nnapi_tok_999888") == std::string::npos);
                EXPECT_TRUE(line.find('\n') == std::string::npos);
                EXPECT_TRUE(line.find("...") != std::string::npos);
            }
        }
        EXPECT_TRUE(saw_cpu_fallback_log);

        // XNNPACK 注册失败降级至 CPU 的一次性提示：连续触发 3 次仅打印 1 条日志。
        diag_lines.clear();
        reset_xnnpack_fallback_log_once_for_test();
        EXPECT_TRUE(emit_xnnpack_fallback_log_once("XNNPACK EP unavailable\nBearer tok_abc_123456"));
        EXPECT_FALSE(emit_xnnpack_fallback_log_once("second call suppressed"));
        EXPECT_FALSE(emit_xnnpack_fallback_log_once("third call suppressed"));
        EXPECT_EQ(diag_lines.size(), std::size_t{1});
        EXPECT_TRUE(diag_lines[0].find("XNNPACK") != std::string::npos);
        EXPECT_TRUE(diag_lines[0].find("CPU") != std::string::npos);
        EXPECT_TRUE(diag_lines[0].find("[REDACTED_SECRET]") != std::string::npos);
        EXPECT_TRUE(diag_lines[0].find("tok_abc_123456") == std::string::npos);

        ModelDiagnostics::instance().clear_emitter();
        common::set_runtime_log_level(prev_lvl);
    }
}

PETIT_TEST(M2PlanAReticleClsLazyThreadCapAndAutoNoNnapiProbe) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 6. 懒加载 prepare_for_action 下 ReticleCls 线程数严格 <= 2（含无模型文件离线状态与真实 ORT 双验证）。
    {
        ResourceResolver empty_res;
        ModelRegistry reg_8c;
        ModelRegistryConfig cfg_8c{};
        cfg_8c.inference = InferenceConfig::from_cores(8, 0); // single_model_threads == 4
        cfg_8c.inference_ep = InferenceEp::Auto;
        reg_8c.configure(empty_res, cfg_8c);
        reg_8c.prepare_for_action("PetitFixedFishing", 10.0);
        EXPECT_EQ(reg_8c.status(ModelId::ReticleCls).intra_threads, 2);
        EXPECT_EQ(reg_8c.status(ModelId::FishDet).intra_threads, 4);

        ModelRegistry reg_1c;
        ModelRegistryConfig cfg_1c{};
        cfg_1c.inference = InferenceConfig::from_cores(1, 0);
        cfg_1c.inference_ep = InferenceEp::Auto;
        reg_1c.configure(empty_res, cfg_1c);
        reg_1c.prepare_for_action("PetitFixedFishing", 10.0);
        EXPECT_EQ(reg_1c.status(ModelId::ReticleCls).intra_threads, 1);
    }

    const fs::path repo_res = resolve_repo_res_dir();
    if (repo_res.empty() || !OrtRuntime::instance().available()) {
        return;
    }

    ResourceResolver resolver(repo_res, fs::path{});
    ModelRegistry reg;
    ModelRegistryConfig cfg{};
    cfg.inference = InferenceConfig::from_cores(/*real_cores=*/8, /*configured=*/0);
    cfg.inference_ep = InferenceEp::Auto;
    for (auto& p : cfg.precision_prefs) p = "fp32";
    reg.configure(resolver, cfg);

    reg.prepare_for_action("PetitFixedFishing", 10.0);
    EXPECT_TRUE(reg.is_loaded(ModelId::ReticleCls));
    EXPECT_TRUE(reg.is_loaded(ModelId::FishDet));
    EXPECT_EQ(reg.status(ModelId::ReticleCls).intra_threads, 2);
    EXPECT_TRUE(reg.status(ModelId::ReticleCls).active_ep != ActiveExecutionProvider::Nnapi);
    EXPECT_NEAR(reg.status(ModelId::ReticleCls).last_probe_ms, 0.0, 1e-9);
    EXPECT_EQ(reg.status(ModelId::FishDet).intra_threads, 4);

    reg.prepare_for_action("PetitCoastalFishing", 20.0);
    EXPECT_TRUE(reg.is_loaded(ModelId::ReticleCls));
    EXPECT_EQ(reg.status(ModelId::ReticleCls).intra_threads, 2);
    EXPECT_EQ(reg.status(ModelId::CoastalSeg).intra_threads, 2);
    EXPECT_EQ(reg.status(ModelId::FishDet).intra_threads, 2);

    // 直接通过 get_reticle() 懒加载同样受 #836 2 线程封顶保护。
    reg.release_all();
    auto* reticle = reg.get_reticle(30.0);
    EXPECT_TRUE(reticle != nullptr && reticle->ready());
    EXPECT_EQ(reticle->intra_threads(), 2);
}

PETIT_TEST(M2AutoIsolatedNnapiSubprocessProbeAndFirstRunSentinel) {
    using namespace petit;
    using namespace petit::perception::onnx;

    const auto prev_lvl = common::runtime_log_level();
    common::set_runtime_log_level(common::LogLevel::Info);

    // 1. 隔离子进程 SIGSEGV / SIGABRT 崩溃：父进程不崩、不调父进程 hw_available_fn、缓存固化 probe_crashed、
    //    同轮无缝返回 Xnnpack，且后续同指纹调用命中缓存绝不重复拉起子进程。
    {
        ScopedTempDir tmp("iso_crash");
        const fs::path cache_file = tmp.path / "nnapi_iso_crash.json";
        NnapiProbeCache cache(cache_file);

        std::vector<std::string> diag_lines;
        std::vector<std::string> metric_lines;
        ModelDiagnostics::instance().set_emitter(
            common::ProtocolEmitter([&](std::string_view line) { diag_lines.emplace_back(line); }));
        common::ProtocolEmitter metric_emitter([&](std::string_view line) { metric_lines.emplace_back(line); });

        // 1a. Auto 策略下子进程 SIGSEGV(11)
        int hw_calls = 0;
        int inproc_calls = 0;
        int iso_calls = 0;
        const auto r_segv = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "coastal_seg", cache,
            []() { return std::string("fp_segv_1"); },
            [&]() { ++hw_calls; return true; },
            [&](std::string_view) { ++inproc_calls; return NnapiProbeVerdict{}; },
            [&](std::string_view) {
                ++iso_calls;
                return IsolatedProbeOutcome{IsolatedProbeStatus::Crashed, 0, 11, "killed by signal 11"};
            },
            &metric_emitter);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(inproc_calls, 0);
        EXPECT_EQ(iso_calls, 1);
        EXPECT_TRUE(r_segv.ran_probe);
        EXPECT_TRUE(r_segv.used_isolated_probe);
        EXPECT_EQ(r_segv.effective_ep, InferenceEp::Xnnpack);
        EXPECT_EQ(r_segv.fallback_reason, std::string("probe_crashed"));
        EXPECT_EQ(metric_lines.size(), std::size_t{1});
        EXPECT_TRUE(metric_lines[0].find("\"MODEL_EP_FALLBACK\"") != std::string::npos);
        EXPECT_TRUE(metric_lines[0].find("\"requested_ep\":\"auto\"") != std::string::npos);
        EXPECT_TRUE(metric_lines[0].find("\"probe_crashed\"") != std::string::npos);
        bool saw_warn_sig11 = false;
        for (const auto& l : diag_lines) {
            if (l.find("reason=probe_crashed") != std::string::npos && l.find("sig=11") != std::string::npos) {
                saw_warn_sig11 = true;
            }
        }
        EXPECT_TRUE(saw_warn_sig11);

        // 重启后从磁盘读回，必须命中 probe_crashed 且不再拉起子进程或调父进程 hw_available_fn。
        NnapiProbeCache restarted(cache_file);
        EXPECT_TRUE(restarted.load_from_disk().ok());
        const auto persisted = restarted.lookup("coastal_seg", "fp_segv_1");
        EXPECT_TRUE(persisted.has_value());
        EXPECT_FALSE(persisted->enable_nnapi);
        EXPECT_EQ(persisted->reason, std::string("probe_crashed"));

        const auto r_cached = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "coastal_seg", restarted,
            []() { return std::string("fp_segv_1"); },
            [&]() { ++hw_calls; return true; },
            [&](std::string_view) { ++inproc_calls; return NnapiProbeVerdict{}; },
            [&](std::string_view) {
                ++iso_calls;
                return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}};
            },
            &metric_emitter);
        EXPECT_TRUE(r_cached.probe_hit_cache);
        EXPECT_FALSE(r_cached.ran_probe);
        EXPECT_EQ(r_cached.effective_ep, InferenceEp::Xnnpack);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(inproc_calls, 0);
        EXPECT_EQ(iso_calls, 1);

        // 1b. Nnapi 策略下子进程 SIGABRT(6)
        metric_lines.clear();
        const auto r_abrt = resolve_nnapi_ep_with_cache(
            InferenceEp::Nnapi, "inland_seg_v7", cache,
            []() { return std::string("fp_abrt_1"); },
            [&]() { ++hw_calls; return true; },
            [&](std::string_view) { ++inproc_calls; return NnapiProbeVerdict{}; },
            [&](std::string_view) {
                return IsolatedProbeOutcome{IsolatedProbeStatus::Crashed, 0, 6, "killed by signal 6"};
            },
            &metric_emitter);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(r_abrt.effective_ep, InferenceEp::Xnnpack);
        EXPECT_EQ(r_abrt.fallback_reason, std::string("probe_crashed"));
        EXPECT_EQ(metric_lines.size(), std::size_t{1});
        EXPECT_TRUE(metric_lines[0].find("\"requested_ep\":\"nnapi\"") != std::string::npos);

        ModelDiagnostics::instance().clear_emitter();
    }

    // 2. 隔离子进程超时：固化 probe_timeout 并落盘，同轮无缝回退 Xnnpack，后续命中缓存不重拉。
    {
        ScopedTempDir tmp("iso_timeout");
        const fs::path cache_file = tmp.path / "nnapi_iso_timeout.json";
        NnapiProbeCache cache(cache_file);

        std::vector<std::string> metric_lines;
        common::ProtocolEmitter metric_emitter([&](std::string_view line) { metric_lines.emplace_back(line); });

        int hw_calls = 0;
        int iso_calls = 0;
        const auto r_to = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "fish_det", cache,
            []() { return std::string("fp_to_1"); },
            [&]() { ++hw_calls; return true; },
            [](std::string_view) { return NnapiProbeVerdict{}; },
            [&](std::string_view) {
                ++iso_calls;
                return IsolatedProbeOutcome{IsolatedProbeStatus::TimedOut, 0, 9, "timed out after 10000ms"};
            },
            &metric_emitter);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(iso_calls, 1);
        EXPECT_EQ(r_to.effective_ep, InferenceEp::Xnnpack);
        EXPECT_EQ(r_to.fallback_reason, std::string("probe_timeout"));
        EXPECT_EQ(metric_lines.size(), std::size_t{1});
        EXPECT_TRUE(metric_lines[0].find("\"probe_timeout\"") != std::string::npos);

        NnapiProbeCache restarted(cache_file);
        EXPECT_TRUE(restarted.load_from_disk().ok());
        const auto v = restarted.lookup("fish_det", "fp_to_1");
        EXPECT_TRUE(v.has_value());
        EXPECT_FALSE(v->enable_nnapi);
        EXPECT_EQ(v->reason, std::string("probe_timeout"));
    }

    // 3. 隔离子进程正常返回 approved / slower / 缺条目：父进程重读磁盘缓存按裁决返回 Nnapi 或 Xnnpack。
    {
        ScopedTempDir tmp("iso_ok");
        const fs::path cache_file = tmp.path / "nnapi_iso_ok.json";
        NnapiProbeCache parent_cache(cache_file);

        int hw_calls = 0;
        const auto r_approved = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "beach_seg", parent_cache,
            []() { return std::string("fp_ok_iso"); },
            [&]() { ++hw_calls; return true; },
            [](std::string_view) { return NnapiProbeVerdict{}; },
            [&](std::string_view fp) {
                // 模拟独立子进程将 approved 结果写入共享缓存文件。
                NnapiProbeCache child_cache(cache_file);
                (void)child_cache.load_from_disk(/*normalize_crash_sentinels=*/false);
                NnapiProbeVerdict v{};
                v.probed = true;
                v.enable_nnapi = true;
                v.baseline_ep = ActiveExecutionProvider::Xnnpack;
                v.reason = "approved";
                v.nnapi_p50_ms = 5.2;
                v.baseline_p50_ms = 13.8;
                v.xnnpack_p50_ms = 13.8;
                v.fingerprint = std::string(fp);
                child_cache.store("beach_seg", v);
                EXPECT_TRUE(child_cache.save_to_disk().ok());
                return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}};
            });
        EXPECT_EQ(hw_calls, 0);
        EXPECT_TRUE(r_approved.used_isolated_probe);
        EXPECT_EQ(r_approved.effective_ep, InferenceEp::Nnapi);
        EXPECT_TRUE(r_approved.needs_first_run_guard);
        EXPECT_NEAR(r_approved.baseline_p50_ms, 13.8, 1e-3);

        // 模型 beach_seg 正处于首 3 帧 first_run_pending=true 期间，紧接着探测另一模型 chop_tile_seg 返回 slower：
        // 不得把同进程内仍在活跃跑首 3 帧的 beach_seg 误杀为 runtime_crashed！
        EXPECT_TRUE(parent_cache.mark_first_run_pending("beach_seg", "fp_ok_iso").ok());
        std::vector<std::string> metric_lines;
        common::ProtocolEmitter metric_emitter([&](std::string_view line) { metric_lines.emplace_back(line); });
        const auto r_slower = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "chop_tile_seg", parent_cache,
            []() { return std::string("fp_slow_iso"); },
            [&]() { ++hw_calls; return true; },
            [](std::string_view) { return NnapiProbeVerdict{}; },
            [&](std::string_view fp) {
                NnapiProbeCache child_cache(cache_file);
                (void)child_cache.load_from_disk(/*normalize_crash_sentinels=*/false);
                NnapiProbeVerdict v{};
                v.probed = true;
                v.enable_nnapi = false;
                v.baseline_ep = ActiveExecutionProvider::Xnnpack;
                v.reason = "slower_than_xnnpack";
                v.nnapi_p50_ms = 22.0;
                v.baseline_p50_ms = 11.0;
                v.xnnpack_p50_ms = 11.0;
                v.fingerprint = std::string(fp);
                child_cache.store("chop_tile_seg", v);
                EXPECT_TRUE(child_cache.save_to_disk().ok());
                return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}};
            },
            &metric_emitter);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(r_slower.effective_ep, InferenceEp::Xnnpack);
        EXPECT_EQ(r_slower.fallback_reason, std::string("slower_than_xnnpack"));
        EXPECT_EQ(metric_lines.size(), std::size_t{1});
        EXPECT_TRUE(metric_lines[0].find("\"slower_than_xnnpack\"") != std::string::npos);

        // 核验 beach_seg 仍完好保持 enable_nnapi=true & first_run_pending=true，未被邻模型子进程误杀！
        const auto peer_live = parent_cache.lookup("beach_seg", "fp_ok_iso");
        EXPECT_TRUE(peer_live.has_value());
        EXPECT_TRUE(peer_live->enable_nnapi);
        EXPECT_TRUE(peer_live->first_run_pending);
        EXPECT_EQ(peer_live->reason, std::string("approved"));

        // 子进程退出 0 但磁盘未写入目标条目 -> 记 probe_failed 并回退 Xnnpack。
        const auto r_missing = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "reticle_cls", parent_cache,
            []() { return std::string("fp_empty_exit0"); },
            [&]() { ++hw_calls; return true; },
            [](std::string_view) { return NnapiProbeVerdict{}; },
            [](std::string_view) { return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}}; });
        EXPECT_EQ(r_missing.effective_ep, InferenceEp::Xnnpack);
        EXPECT_EQ(r_missing.fallback_reason, std::string("probe_failed"));
        const auto missing_cached = parent_cache.lookup("reticle_cls", "fp_empty_exit0");
        EXPECT_TRUE(missing_cached.has_value() && !missing_cached->enable_nnapi &&
                    missing_cached->reason == "probe_failed");
    }

    // 4. first_run_pending 实机首 3 帧防崩哨兵：未满 3 帧崩溃重启归一 runtime_crashed；
    //    连续成功 3 帧清除哨兵后重启仍保持 enable_nnapi=true 且不再重复写盘。
    {
        ScopedTempDir tmp("first_run_sentinel");
        const fs::path cache_file = tmp.path / "first_run_cache.json";
        NnapiProbeCache cache(cache_file);

        NnapiProbeVerdict approved{};
        approved.probed = true;
        approved.enable_nnapi = true;
        approved.reason = "approved";
        approved.fingerprint = "fp_fr_crash";
        approved.baseline_ep = ActiveExecutionProvider::Xnnpack;
        approved.baseline_p50_ms = 12.0;
        approved.xnnpack_p50_ms = 12.0;
        approved.nnapi_p50_ms = 5.0;
        cache.store("coastal_seg", approved);
        EXPECT_TRUE(cache.mark_first_run_pending("coastal_seg", "fp_fr_crash").ok());

        // 模拟进程在前 3 帧内崩溃重启 -> load_from_disk() 自动归一为 runtime_crashed 永久降级。
        NnapiProbeCache after_crash(cache_file);
        EXPECT_TRUE(after_crash.load_from_disk().ok());
        const auto crashed_v = after_crash.lookup("coastal_seg", "fp_fr_crash");
        EXPECT_TRUE(crashed_v.has_value());
        EXPECT_FALSE(crashed_v->enable_nnapi);
        EXPECT_FALSE(crashed_v->first_run_pending);
        EXPECT_FALSE(crashed_v->first_run_verified);
        EXPECT_EQ(crashed_v->reason, std::string("runtime_crashed"));

        // 崩溃重启后 Auto / Nnapi 均直接命中缓存回退 Xnnpack，零硬件探测零子进程。
        int hw_calls = 0;
        int iso_calls = 0;
        const auto ep_after = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "coastal_seg", after_crash,
            []() { return std::string("fp_fr_crash"); },
            [&]() { ++hw_calls; return true; },
            [](std::string_view) { return NnapiProbeVerdict{}; },
            [&](std::string_view) {
                ++iso_calls;
                return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}};
            });
        EXPECT_TRUE(ep_after.probe_hit_cache);
        EXPECT_EQ(ep_after.effective_ep, InferenceEp::Xnnpack);
        EXPECT_EQ(hw_calls, 0);
        EXPECT_EQ(iso_calls, 0);

        // 正常场景：mark_first_run_pending -> clear_first_run_pending 后重启仍保持 enable_nnapi=true 且 first_run_verified=true。
        NnapiProbeVerdict ok2 = approved;
        ok2.fingerprint = "fp_fr_ok";
        cache.store("fish_det", ok2);
        EXPECT_TRUE(cache.mark_first_run_pending("fish_det", "fp_fr_ok").ok());
        EXPECT_TRUE(cache.clear_first_run_pending("fish_det", "fp_fr_ok").ok());

        NnapiProbeCache after_ok(cache_file);
        EXPECT_TRUE(after_ok.load_from_disk().ok());
        const auto ok_v = after_ok.lookup("fish_det", "fp_fr_ok");
        EXPECT_TRUE(ok_v.has_value());
        EXPECT_TRUE(ok_v->enable_nnapi);
        EXPECT_FALSE(ok_v->first_run_pending);
        EXPECT_TRUE(ok_v->first_run_verified);
        EXPECT_EQ(ok_v->reason, std::string("approved"));

        const auto ep_verified = resolve_nnapi_ep_with_cache(
            InferenceEp::Auto, "fish_det", after_ok,
            []() { return std::string("fp_fr_ok"); },
            []() { return true; },
            [](std::string_view) { return NnapiProbeVerdict{}; });
        EXPECT_EQ(ep_verified.effective_ep, InferenceEp::Nnapi);
        EXPECT_FALSE(ep_verified.needs_first_run_guard);
    }

    // 5. parse_model_id 与 --probe-nnapi CLI 参数校验 / 无 NNAPI 写盘行为校验。
    {
        for (std::size_t i = 0; i < kActiveModelCount; ++i) {
            const auto id = static_cast<ModelId>(i);
            const auto& d = model_descriptor(id);
            const auto parsed = parse_model_id(d.name);
            EXPECT_TRUE(parsed.has_value() && *parsed == id);
            EXPECT_TRUE(d.default_input_name != nullptr && d.default_input_name[0] != '\0');
            EXPECT_TRUE(d.output_tensor_name != nullptr && d.output_tensor_name[0] != '\0');
        }
        EXPECT_FALSE(parse_model_id("nonexistent_model").has_value());

        auto run_cli = [](std::vector<std::string> args) {
            std::vector<char*> argv;
            argv.reserve(args.size());
            for (auto& a : args) argv.push_back(a.data());
            return run_nnapi_probe_cli(static_cast<int>(argv.size()), argv.data());
        };
        EXPECT_EQ(run_cli({"libpetit_agent.so", "--probe-nnapi"}), 2);
        EXPECT_EQ(run_cli({"libpetit_agent.so", "--probe-nnapi", "--model-id", "bogus",
                           "--model-path", "a.onnx", "--cache-path", "c.json"}), 2);
        EXPECT_EQ(run_cli({"libpetit_agent.so", "--probe-nnapi", "--model-id", "reticle_cls",
                           "--model-path", "a.onnx", "--threads", "0", "--cache-path", "c.json"}), 2);

        const fs::path repo_res = resolve_repo_res_dir();
        if (!repo_res.empty() && OrtRuntime::instance().available() && !OrtRuntime::instance().nnapi_available()) {
            ScopedTempDir tmp("cli_probe_nnapi");
            const fs::path cache_file = tmp.path / "cli_cache.json";
            const fs::path reticle_path = repo_res / "model/coastal/reticle_cls.onnx";
            // 预先在缓存中放一条其他模型的活跃 first_run_pending 记录，确认 --probe-nnapi 不会误杀邻条目。
            {
                NnapiProbeCache seed(cache_file);
                EXPECT_TRUE(seed.mark_first_run_pending("coastal_seg", "fp_peer_live").ok());
            }
            const int rc = run_cli({
                "libpetit_agent.so", "--probe-nnapi",
                "--model-id", "reticle_cls",
                "--model-path", reticle_path.string(),
                "--threads", "2",
                "--cache-path", cache_file.string(),
                "--fingerprint", "fp_cli_reticle",
            });
            EXPECT_EQ(rc, 0);

            NnapiProbeCache raw_check(cache_file);
            EXPECT_TRUE(raw_check.load_from_disk(/*normalize_crash_sentinels=*/false).ok());
            const auto cli_v = raw_check.lookup("reticle_cls", "fp_cli_reticle");
            EXPECT_TRUE(cli_v.has_value());
            EXPECT_FALSE(cli_v->enable_nnapi);
            EXPECT_EQ(cli_v->reason, std::string("nnapi_unavailable"));
            const auto peer_v = raw_check.lookup("coastal_seg", "fp_peer_live");
            EXPECT_TRUE(peer_v.has_value() && peer_v->enable_nnapi && peer_v->first_run_pending);
        }
    }

    // 6. 端到端 ModelRegistry：实例级 IsolatedNnapiProbeHook 捕获 SIGSEGV 无缝降级 +
    //    真实推理 3 帧闭环清除 first_run_pending 哨兵（未满 3 帧崩溃重启自动归一 runtime_crashed）。
    const fs::path repo_res = resolve_repo_res_dir();
    if (!repo_res.empty() && OrtRuntime::instance().available()) {
        ScopedTempDir tmp("reg_iso_e2e");
        const fs::path cache_file = tmp.path / "reg_iso_cache.json";
        ResourceResolver resolver(repo_res, fs::path{});

        ModelRegistry reg;
        ModelRegistryConfig cfg{};
        cfg.inference = InferenceConfig::from_cores(8, 2);
        cfg.inference_ep = InferenceEp::Auto;
        cfg.nnapi_cache_path = cache_file;
        cfg.precision_prefs[model_id_index(ModelId::ReticleCls)] = "fp32";
        reg.configure(resolver, cfg);

        int hook_calls = 0;
        fs::path last_ephem_path;
        reg.set_isolated_nnapi_probe_hook([&](const IsolatedNnapiProbeRequest& req) {
            ++hook_calls;
            last_ephem_path = req.cache_path;
            EXPECT_EQ(req.model_id, std::string("reticle_cls"));
            EXPECT_TRUE(!req.cache_path.empty());
            EXPECT_TRUE(req.cache_path != cache_file);
            EXPECT_EQ(req.cache_path.parent_path(), cache_file.parent_path());
            return IsolatedProbeOutcome{IsolatedProbeStatus::Crashed, 0, 11, "simulated SIGSEGV"};
        });

        EXPECT_TRUE(reg.ensure_loaded(ModelId::ReticleCls, 1.0).ok());
        EXPECT_EQ(hook_calls, 1);
        EXPECT_TRUE(!fs::exists(last_ephem_path));
        EXPECT_TRUE(reg.is_loaded(ModelId::ReticleCls));
        EXPECT_TRUE(reg.status(ModelId::ReticleCls).active_ep != ActiveExecutionProvider::Nnapi);

        // 卸载后再次加载，必须命中磁盘 probe_crashed 缓存，不再拉起隔离探针。
        EXPECT_TRUE(reg.release(ModelId::ReticleCls));
        EXPECT_TRUE(reg.ensure_loaded(ModelId::ReticleCls, 2.0).ok());
        EXPECT_EQ(hook_calls, 1);

        // Single-Writer 并发保护回归：模拟子进程在专属临时文件探测期间，父进程并发更新邻模型为 first_run_verified=true；
        // 子进程退出后父进程仅合并当前模型结果，绝不覆盖邻模型的最新落盘状态，且自动清理临时文件。
        {
            const fs::path sw_cache_file = tmp.path / "single_writer_cache.json";
            ModelRegistry sw_reg;
            ModelRegistryConfig sw_cfg{};
            sw_cfg.inference = InferenceConfig::from_cores(8, 2);
            sw_cfg.inference_ep = InferenceEp::Auto;
            sw_cfg.nnapi_cache_path = sw_cache_file;
            sw_cfg.precision_prefs[model_id_index(ModelId::ReticleCls)] = "fp32";
            sw_reg.configure(resolver, sw_cfg);

            // 预置邻模型 coastal_seg 处于 first_run_pending 状态。
            EXPECT_TRUE(sw_reg.nnapi_cache().mark_first_run_pending("coastal_seg", "fp_peer_sw").ok());

            fs::path sw_ephem_path;
            std::string sw_reticle_fp;
            sw_reg.set_isolated_nnapi_probe_hook([&](const IsolatedNnapiProbeRequest& req) {
                sw_ephem_path = req.cache_path;
                sw_reticle_fp = req.fingerprint;
                EXPECT_TRUE(req.cache_path != sw_cache_file);
                EXPECT_EQ(req.cache_path.parent_path(), sw_cache_file.parent_path());

                // 模拟子进程运行期间，父进程在另一个模型上完成了首 3 帧验证并落盘。
                EXPECT_TRUE(sw_reg.nnapi_cache().clear_first_run_pending("coastal_seg", "fp_peer_sw").ok());

                // 子进程仅向专属临时文件写入 reticle_cls 裁决，绝不触碰共享缓存文件。
                NnapiProbeCache child_tmp(req.cache_path);
                EXPECT_TRUE(child_tmp.record_probe_failure(
                    req.model_id, req.fingerprint, "slower_than_xnnpack",
                    ActiveExecutionProvider::Xnnpack, 12.5).ok());
                return IsolatedProbeOutcome{IsolatedProbeStatus::ExitedOk, 0, 0, {}};
            });

            EXPECT_TRUE(sw_reg.ensure_loaded(ModelId::ReticleCls, 1.0).ok());
            EXPECT_TRUE(!sw_ephem_path.empty() && !fs::exists(sw_ephem_path));
            EXPECT_TRUE(!sw_reticle_fp.empty());

            // 重读共享磁盘缓存：reticle_cls 已合并，且 coastal_seg 的 first_run_verified=true 未被 Lost Update 覆盖！
            NnapiProbeCache verify_sw(sw_cache_file);
            EXPECT_TRUE(verify_sw.load_from_disk().ok());
            const auto peer_after = verify_sw.lookup("coastal_seg", "fp_peer_sw");
            EXPECT_TRUE(peer_after.has_value());
            EXPECT_TRUE(peer_after->enable_nnapi);
            EXPECT_FALSE(peer_after->first_run_pending);
            EXPECT_TRUE(peer_after->first_run_verified);

            const auto self_after = verify_sw.lookup("reticle_cls", sw_reticle_fp);
            EXPECT_TRUE(self_after.has_value());
            EXPECT_FALSE(self_after->enable_nnapi);
            EXPECT_EQ(self_after->reason, std::string("slower_than_xnnpack"));
        }

        // 端到端首 3 帧真实推理清除 first_run_pending：
        // 第 1、2 帧成功后仍处于 pending（模拟未满 3 帧崩溃重启归一 runtime_crashed）；
        // 中途失败 1 帧重置连续计数；连续成功 3 帧后自动清除哨兵并落盘，重启仍保持 enable_nnapi=true。
        const fs::path reticle_path = repo_res / "model/coastal/reticle_cls.onnx";
        reg.set_nnapi_runtime_state_for_tests(
            ModelId::ReticleCls, reticle_path, "fp_e2e_3frames",
            /*failure_threshold=*/5, /*slow_threshold=*/10, /*slow_limit_ms=*/5000.0,
            /*mark_first_run_pending=*/true);

        const Image frame = make_gradient_bgr(1280, 720);
        auto* reticle = reg.get_reticle(3.0);
        EXPECT_TRUE(reticle != nullptr && reticle->ready());
        EXPECT_TRUE(reticle->classify_result(frame.view(), 640, 360).ok()); // 成功第 1 帧
        EXPECT_TRUE(reticle->classify_result(frame.view(), 640, 360).ok()); // 成功第 2 帧

        // 未满 3 帧此时模拟崩溃重启（直接重开新 cache 读盘），必须判定 runtime_crashed！
        {
            NnapiProbeCache crash_reloaded(cache_file);
            EXPECT_TRUE(crash_reloaded.load_from_disk().ok());
            const auto cv = crash_reloaded.lookup("reticle_cls", "fp_e2e_3frames");
            EXPECT_TRUE(cv.has_value() && !cv->enable_nnapi && cv->reason == "runtime_crashed");
        }

        // 注入 1 次失败打断连续计数，再跑 2 帧仍不清除，第 3 帧连续成功才清除并落盘！
        EXPECT_FALSE(reg.record_runtime_outcome(ModelId::ReticleCls, false, 5.0));
        EXPECT_TRUE(reticle->classify_result(frame.view(), 640, 360).ok()); // 连续成功 1
        EXPECT_TRUE(reticle->classify_result(frame.view(), 640, 360).ok()); // 连续成功 2
        {
            NnapiProbeCache still_pending(cache_file);
            EXPECT_TRUE(still_pending.load_from_disk(/*normalize_crash_sentinels=*/false).ok());
            const auto pv = still_pending.lookup("reticle_cls", "fp_e2e_3frames");
            EXPECT_TRUE(pv.has_value() && pv->first_run_pending);
        }
        EXPECT_TRUE(reticle->classify_result(frame.view(), 640, 360).ok()); // 连续成功 3 -> 清除并落盘！

        NnapiProbeCache verified_reloaded(cache_file);
        EXPECT_TRUE(verified_reloaded.load_from_disk().ok());
        const auto vv = verified_reloaded.lookup("reticle_cls", "fp_e2e_3frames");
        EXPECT_TRUE(vv.has_value());
        EXPECT_TRUE(vv->enable_nnapi);
        EXPECT_FALSE(vv->first_run_pending);
        EXPECT_TRUE(vv->first_run_verified);
        EXPECT_EQ(vv->reason, std::string("approved"));
    }

    common::set_runtime_log_level(prev_lvl);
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
    std::cout << "[test_m2_perception_engine] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
