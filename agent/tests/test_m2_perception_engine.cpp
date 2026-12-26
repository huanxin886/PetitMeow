#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <thread>
#include <vector>

#include "perception/onnx/ort_cache.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/chop_tile_segmenter.hpp"
#include "petit/perception/onnx/ep_policy.hpp"
#include "petit/perception/onnx/model_probe.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"

namespace fs = std::filesystem;

namespace {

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
        if (fs::is_directory(cur / "resource" / "base")) {
            return cur / "resource" / "base";
        }
        if (fs::is_directory(cur / "resource")) {
            return cur / "resource";
        }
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
    // 历史已下线配置值（nnapi / xnnpack）与未知值统一归一化为 Auto；ncnn 显式保留为 Ncnn。
    EXPECT_EQ(parse_inference_ep("nnapi"), InferenceEp::Auto);
    EXPECT_EQ(parse_inference_ep("NNAPI"), InferenceEp::Auto);
    EXPECT_EQ(parse_inference_ep("xnnpack"), InferenceEp::Auto);
    EXPECT_EQ(parse_inference_ep(" XnnPack "), InferenceEp::Auto);
    EXPECT_EQ(parse_inference_ep("ncnn"), InferenceEp::Ncnn);
    EXPECT_EQ(parse_inference_ep("cpu"), InferenceEp::Cpu);
    EXPECT_EQ(parse_inference_ep(" CPU "), InferenceEp::Cpu);
    EXPECT_EQ(parse_inference_ep("bogus"), InferenceEp::Auto);

    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Auto)), "auto");
    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Ncnn)), "ncnn");
    EXPECT_EQ(std::string(inference_ep_to_string(InferenceEp::Cpu)), "cpu");

    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Auto), 0);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Ncnn), 0);
    EXPECT_EQ(inference_ep_to_maa_value(InferenceEp::Cpu), 1);

    // 后端尝试链：Auto -> XNNPACK -> CPU（禁回退时仅 XNNPACK）；Cpu -> 仅 CPU。
    const auto auto_chain = build_ort_ep_chain(InferenceEp::Auto, /*allow_ep_fallback=*/true, /*xnnpack_disabled=*/false);
    EXPECT_EQ(auto_chain.size(), std::size_t{2});
    EXPECT_EQ(auto_chain[0], ActiveExecutionProvider::Xnnpack);
    EXPECT_EQ(auto_chain[1], ActiveExecutionProvider::Cpu);

    const auto auto_strict = build_ort_ep_chain(InferenceEp::Auto, /*allow_ep_fallback=*/false, /*xnnpack_disabled=*/false);
    EXPECT_EQ(auto_strict.size(), std::size_t{1});

    // 回归守卫：sanitize_and_truncate_ep_error 脱敏/去换行/UTF-8 边界截断 + emit_xnnpack_fallback_log_once 防刷屏。
    const std::string sanitized = perception::onnx::sanitize_and_truncate_ep_error(
        "xnnpack init failed\nAuthorization: Bearer secret_dummy_token_123456\r\n中文后缀", 64u);
    EXPECT_EQ(sanitized.find('\n'), std::string::npos);
    EXPECT_EQ(sanitized.find('\r'), std::string::npos);
    EXPECT_EQ(sanitized.find("secret_dummy_token_123456"), std::string::npos);

    int emitted_logs = 0;
    std::string captured_msg;
    perception::onnx::ModelDiagnostics::instance().set_emitter(
        common::ProtocolEmitter([&](std::string_view line) {
            ++emitted_logs;
            captured_msg = std::string(line);
        }));
    EXPECT_TRUE(emit_xnnpack_fallback_log_once("failed\nAuthorization: Bearer dummy_ep_token_999"));
    EXPECT_FALSE(emit_xnnpack_fallback_log_once("second error"));
    EXPECT_FALSE(emit_xnnpack_fallback_log_once("third error"));
    perception::onnx::ModelDiagnostics::instance().clear_emitter();
    EXPECT_EQ(emitted_logs, 1);
    EXPECT_EQ(captured_msg.find("dummy_ep_token_999"), std::string::npos);
    EXPECT_EQ(auto_strict[0], ActiveExecutionProvider::Xnnpack);

    const auto auto_no_xnn = build_ort_ep_chain(InferenceEp::Auto, /*allow_ep_fallback=*/true, /*xnnpack_disabled=*/true);
    EXPECT_EQ(auto_no_xnn.size(), std::size_t{1});
    EXPECT_EQ(auto_no_xnn[0], ActiveExecutionProvider::Cpu);

    const auto cpu_chain = build_ort_ep_chain(InferenceEp::Cpu, /*allow_ep_fallback=*/true, /*xnnpack_disabled=*/false);
    EXPECT_EQ(cpu_chain.size(), std::size_t{1});
    EXPECT_EQ(cpu_chain[0], ActiveExecutionProvider::Cpu);
}

PETIT_TEST(M2UnifiedOpsNchwLetterboxAndBufferReuseEquivalence) {
    using namespace petit;
    using namespace petit::perception::onnx;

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
    set_at(0, 0, 120.0f); set_at(1, 0, 77.0f); set_at(2, 0, 40.0f); set_at(3, 0, 30.0f); set_at(4, 0, 0.80f);
    set_at(0, 1, 121.0f); set_at(1, 1, 77.0f); set_at(2, 1, 40.0f); set_at(3, 1, 30.0f); set_at(4, 1, 0.65f);
    set_at(0, 2, 120.0f); set_at(1, 2, 77.0f); set_at(2, 2, 40.0f); set_at(3, 2, 30.0f); set_at(5, 2, 0.30f);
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

PETIT_TEST(M2ZeroSilentErrorCodesRateLimitingAndPersistentWorker) {
    using namespace petit;
    using namespace petit::perception::onnx;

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
    cfg.inference_ep = InferenceEp::Auto;
    cfg.idle_ttl_s = 60.0;
    for (auto& p : cfg.precision_prefs) p = "fp32";

    ModelRegistry reg;
    reg.configure(resolver, cfg);
    EXPECT_EQ(reg.loaded_count(), std::size_t{0});

    auto* chop = reg.get_chop_tile_seg(10.0);
    auto* inland = reg.get_inland_seg(10.0);
    EXPECT_TRUE(chop != nullptr && chop->ready());
    EXPECT_TRUE(inland != nullptr && inland->ready());
    EXPECT_EQ(reg.loaded_count(), std::size_t{2});
    EXPECT_EQ(chop->intra_threads(), 4);
    EXPECT_EQ(inland->intra_threads(), 4);

    const Image frame = make_gradient_bgr(1280, 720);
    FramePerception fp;
    fp.reset_for_frame(frame.view(), 1u);
    {
        ScopedFramePerception scope(fp);
        EXPECT_TRUE(chop->segment_result(frame.view()).ok());
        EXPECT_TRUE(inland->segment_result(frame.view()).ok());
    }
    EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{1});
    EXPECT_EQ(fp.stats().resize_cache_hits, std::uint64_t{1});

    auto* coastal = reg.get_coastal_seg(20.0);
    auto* beach = reg.get_beach_seg(20.0);
    EXPECT_TRUE(coastal != nullptr && coastal->ready());
    EXPECT_TRUE(beach != nullptr && beach->ready());
    // 轻分割模型 coastal_seg / beach_seg 默认封顶 min(2, budget)，重模型 chop / inland 仍保持 4T。
    EXPECT_EQ(coastal->intra_threads(), 2);
    EXPECT_EQ(beach->intra_threads(), 2);
    EXPECT_EQ(reg.loaded_count(), std::size_t{4});

    fp.reset_for_frame(frame.view(), 2u);
    fp.reset_stats();
    {
        ScopedFramePerception scope(fp);
        EXPECT_TRUE(coastal->segment_result(frame.view(), 320, 180).ok());
        EXPECT_TRUE(beach->segment_result(frame.view(), 320, 192).ok());
    }
    EXPECT_EQ(fp.stats().resize_cache_misses, std::uint64_t{1});
    EXPECT_EQ(fp.stats().resize_cache_hits, std::uint64_t{1});

    const std::size_t evicted = reg.release_idle(75.0, 60.0);
    EXPECT_EQ(evicted, std::size_t{2});
    EXPECT_FALSE(reg.is_loaded(ModelId::ChopTileSeg));
    EXPECT_FALSE(reg.is_loaded(ModelId::InlandSeg));
    EXPECT_TRUE(reg.is_loaded(ModelId::CoastalSeg));
    EXPECT_TRUE(reg.is_loaded(ModelId::BeachSeg));

    reg.prepare_for_action("PetitClaimMail", 80.0);
    EXPECT_EQ(reg.loaded_count(), std::size_t{0});

    reg.prepare_for_action("PetitAutoWoodcutting", 81.0);
    EXPECT_EQ(reg.loaded_count(), std::size_t{2});
    EXPECT_TRUE(reg.is_loaded(ModelId::InlandSeg));
    EXPECT_TRUE(reg.is_loaded(ModelId::ChopTileSeg));

    // 验证重载失败不破坏既有会话，以及 run_float_into_result 零拷贝预分配缓冲地址复用（以真实读盘模型 coastal_seg 验证）。
    const fs::path coastal_path = repo_res / "model/coastal/coastal_seg.onnx";
    OrtSession s;
    EXPECT_TRUE(s.load_result(coastal_path, 2, InferenceEp::Auto).ok());
    const auto bad_reload = s.load_result(repo_res / "model/coastal/does_not_exist_m2.onnx", 2, InferenceEp::Auto);
    EXPECT_FALSE(bad_reload.ok());
    EXPECT_TRUE(s.loaded());

    const std::vector<float> inp(3u * 192u * 320u, 0.5f);
    std::vector<float> out_buf;
    std::vector<int64_t> out_shape;
    EXPECT_TRUE(s.run_float_into_result("images", inp.data(), {1, 3, 192, 320}, "logits", out_buf, out_shape).ok());
    EXPECT_EQ(out_buf.size(), std::size_t{3u * 192u * 320u});
    const std::vector<float> first_vals = out_buf;
    const float* stable_ptr = out_buf.data();
    EXPECT_TRUE(s.run_float_into_result("images", inp.data(), {1, 3, 192, 320}, "logits", out_buf, out_shape).ok());
    EXPECT_EQ(out_buf.data(), stable_ptr);
    for (std::size_t i = 0; i < 64u; ++i) {
        EXPECT_NEAR(out_buf[i], first_vals[i], 1e-6);
    }
}

PETIT_TEST(M2ReticleClsLazyThreadCap) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 1. 纯线程上限表不变量：reticle_cls / coastal_seg / beach_seg 统一封顶 min(2, budget)，重模型用满 budget。
    EXPECT_EQ(default_intra_threads_for_model(ModelId::ReticleCls, 1), 1);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::ReticleCls, 4), 2);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::CoastalSeg, 1), 1);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::CoastalSeg, 2), 2);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::CoastalSeg, 4), 2);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::CoastalSeg, 8), 2);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::BeachSeg, 1), 1);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::BeachSeg, 4), 2);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::BeachSeg, 8), 2);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::FishDet, 4), 4);
    EXPECT_EQ(default_intra_threads_for_model(ModelId::InlandSeg, 4), 4);

    {
        ResourceResolver empty_res;
        ModelRegistry reg_8c;
        ModelRegistryConfig cfg_8c{};
        cfg_8c.inference = InferenceConfig::from_cores(8, 0);
        cfg_8c.inference_ep = InferenceEp::Auto;
        reg_8c.configure(empty_res, cfg_8c);
        reg_8c.prepare_for_action("PetitFixedFishing", 10.0);
        EXPECT_TRUE(reg_8c.is_loaded(ModelId::ReticleCls));
        EXPECT_EQ(reg_8c.status(ModelId::ReticleCls).active_ep, ActiveExecutionProvider::BuiltinTiny);
        EXPECT_EQ(reg_8c.status(ModelId::ReticleCls).filename, std::string("builtin_reticle_tiny"));
        EXPECT_EQ(reg_8c.status(ModelId::ReticleCls).intra_threads, 2);
        EXPECT_EQ(reg_8c.status(ModelId::FishDet).intra_threads, 4);

        // 赶海场景（无 dual_parallel）与 16 核高预算下，coastal_seg / beach_seg 同样封顶 2T。
        reg_8c.prepare_for_action("PetitCoastalPickup", 12.0);
        EXPECT_EQ(reg_8c.status(ModelId::CoastalSeg).intra_threads, 2);
        EXPECT_EQ(reg_8c.status(ModelId::BeachSeg).intra_threads, 2);
        EXPECT_EQ(reg_8c.status(ModelId::BeachcombingDet).intra_threads, 4);

        ModelRegistry reg_16c;
        ModelRegistryConfig cfg_16c{};
        cfg_16c.inference = InferenceConfig::from_cores(16, 0);
        cfg_16c.inference_ep = InferenceEp::Auto;
        reg_16c.configure(empty_res, cfg_16c);
        reg_16c.prepare_for_action("PetitCoastalFishing", 14.0);
        EXPECT_EQ(reg_16c.status(ModelId::ReticleCls).intra_threads, 2);
        EXPECT_EQ(reg_16c.status(ModelId::CoastalSeg).intra_threads, 2);
        EXPECT_EQ(reg_16c.status(ModelId::BeachSeg).intra_threads, 2);
        EXPECT_EQ(reg_16c.status(ModelId::FishDet).intra_threads, 4);

        ModelRegistry reg_1c;
        ModelRegistryConfig cfg_1c{};
        cfg_1c.inference = InferenceConfig::from_cores(1, 0);
        cfg_1c.inference_ep = InferenceEp::Auto;
        reg_1c.configure(empty_res, cfg_1c);
        reg_1c.prepare_for_action("PetitCoastalFishing", 10.0);
        EXPECT_EQ(reg_1c.status(ModelId::ReticleCls).intra_threads, 1);
        EXPECT_EQ(reg_1c.status(ModelId::CoastalSeg).intra_threads, 1);
        EXPECT_EQ(reg_1c.status(ModelId::BeachSeg).intra_threads, 1);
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
    EXPECT_EQ(reg.status(ModelId::FishDet).intra_threads, 4);

    reg.prepare_for_action("PetitCoastalFishing", 20.0);
    EXPECT_TRUE(reg.is_loaded(ModelId::ReticleCls));
    EXPECT_EQ(reg.status(ModelId::ReticleCls).intra_threads, 2);
    EXPECT_EQ(reg.status(ModelId::CoastalSeg).intra_threads, 2);
    EXPECT_EQ(reg.status(ModelId::BeachSeg).intra_threads, 2);
    EXPECT_EQ(reg.status(ModelId::FishDet).intra_threads, 2);

    reg.release_all();
    auto* reticle = reg.get_reticle(30.0);
    auto* coastal = reg.get_coastal_seg(30.0);
    auto* beach = reg.get_beach_seg(30.0);
    EXPECT_TRUE(reticle != nullptr && reticle->ready());
    EXPECT_TRUE(coastal != nullptr && coastal->ready());
    EXPECT_TRUE(beach != nullptr && beach->ready());
    EXPECT_EQ(reticle->intra_threads(), 2);
    EXPECT_EQ(coastal->intra_threads(), 2);
    EXPECT_EQ(beach->intra_threads(), 2);
}

PETIT_TEST(M2XnnpackSafeRoutingAndOrtOptimizedCache) {
    using namespace petit;
    using namespace petit::perception::onnx;

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp_dir = fs::temp_directory_path() / ("petit_ort_probe_cache_" + std::to_string(stamp));
    fs::create_directories(tmp_dir);
    struct TempCleanup {
        fs::path dir;
        ~TempCleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{tmp_dir};

    auto write_minimal_onnx = [](const fs::path& p, const std::string& quant_scheme) {
        std::string bytes;
        // field 1 (ir_version=8): tag 0x08, val 0x08
        bytes.push_back(0x08);
        bytes.push_back(0x08);
        if (!quant_scheme.empty()) {
            const std::string key = "petit.quant_scheme";
            std::string entry;
            entry.push_back(0x0A); // field 1 string key
            entry.push_back(static_cast<char>(key.size()));
            entry.append(key);
            entry.push_back(0x12); // field 2 string value
            entry.push_back(static_cast<char>(quant_scheme.size()));
            entry.append(quant_scheme);
            // field 14 (metadata_props): tag (14<<3)|2 = 0x72
            bytes.push_back(0x72);
            bytes.push_back(static_cast<char>(entry.size()));
            bytes.append(entry);
        }
        std::ofstream ofs(p, std::ios::binary);
        ofs.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    };

    const fs::path fp32_model = tmp_dir / "fish_det.onnx";
    const fs::path fp16_model = tmp_dir / "fish_det_fp16.onnx";
    const fs::path legacy_int8 = tmp_dir / "fish_det_int8.onnx";
    const fs::path s8s8_int8 = tmp_dir / "fish_det_s8_int8.onnx";
    const fs::path u8u8_int8 = tmp_dir / "fish_det_u8_int8.onnx";
    const fs::path u8s8_tagged = tmp_dir / "custom_quant.onnx";
    write_minimal_onnx(fp32_model, "");
    write_minimal_onnx(fp16_model, "");
    write_minimal_onnx(legacy_int8, "");
    write_minimal_onnx(s8s8_int8, "s8s8");
    write_minimal_onnx(u8u8_int8, "u8u8");
    write_minimal_onnx(u8s8_tagged, "u8s8");

    std::string reason;
    EXPECT_TRUE(should_use_xnnpack_for_model(fp32_model, &reason));
    EXPECT_TRUE(should_use_xnnpack_for_model(fp16_model, &reason));
    EXPECT_FALSE(should_use_xnnpack_for_model(legacy_int8, &reason));
    EXPECT_EQ(reason, std::string("legacy_u8s8_int8"));
    EXPECT_TRUE(should_use_xnnpack_for_model(s8s8_int8, &reason));
    EXPECT_FALSE(should_use_xnnpack_for_model(u8u8_int8, &reason));
    EXPECT_EQ(reason, std::string("quant_scheme=u8u8"));
    EXPECT_FALSE(should_use_xnnpack_for_model(u8s8_tagged, &reason));
    EXPECT_EQ(reason, std::string("quant_scheme=u8s8"));

    // CPU MLAS 精度策略：经验证的 s8s8 与 u8s8 均放行优先选用，旧版无元数据 int8 与未验证方案回退 FP32。
    EXPECT_TRUE(should_prefer_int8_for_cpu_mlas(s8s8_int8, &reason));
    EXPECT_TRUE(should_prefer_int8_for_cpu_mlas(u8s8_tagged, &reason));
    EXPECT_FALSE(should_prefer_int8_for_cpu_mlas(legacy_int8, &reason));
    EXPECT_EQ(reason, std::string("untagged_legacy_int8"));
    EXPECT_FALSE(should_prefer_int8_for_cpu_mlas(u8u8_int8, &reason));
    EXPECT_EQ(reason, std::string("unsupported_quant_scheme=u8u8"));
    EXPECT_FALSE(should_prefer_int8_for_cpu_mlas(tmp_dir / "missing.onnx", &reason));
    EXPECT_EQ(reason, std::string("invalid_model_file"));

    // 验证 auto_budget_aware 模型在多核 Auto 下遇到 u8s8 标记的 INT8 不会因旧 XNNPACK 判据误退回 FP32。
    {
        const fs::path synth_res = tmp_dir / "synth_mlas_u8s8";
        fs::create_directories(synth_res / "model/inland");
        write_minimal_onnx(synth_res / "model/inland/inland_seg_v7.onnx", "");
        write_minimal_onnx(synth_res / "model/inland/inland_seg_v7_int8.onnx", "u8s8");
        ResourceResolver synth_resolver(synth_res, fs::path{});
        ModelRegistry synth_reg;
        ModelRegistryConfig synth_cfg{};
        synth_cfg.inference = InferenceConfig::from_cores(/*real_cores=*/8, /*configured=*/4);
        synth_cfg.inference_ep = InferenceEp::Auto;
        synth_reg.configure(synth_resolver, synth_cfg);
        (void)synth_reg.ensure_loaded(ModelId::InlandSeg, 1.0);
        // 占位最小 onnx 会被 ORT 拒载，但 status.filename 反映主选变体必须选中 u8s8 int8 而非退回 fp32。
        EXPECT_EQ(synth_reg.status(ModelId::InlandSeg).filename, std::string("inland_seg_v7_int8.onnx"));
        EXPECT_EQ(synth_reg.status(ModelId::InlandSeg).resolved, ModelPrecision::Int8);
    }

    // 真实仓库模型结构探测：纯 FP16 激活图（beachcombing_det*.onnx）必须跳过 XNNPACK，FP16-B 与 FP32 正常放行。
    const fs::path repo_res = resolve_repo_res_dir();
    if (!repo_res.empty()) {
        const fs::path bc_fp16 = repo_res / "model/detect/beachcombing/beachcombing_det.onnx";
        const fs::path bc_crop_fp16 = repo_res / "model/detect/beachcombing/beachcombing_det_crop.onnx";
        const fs::path inland_fp16b = repo_res / "model/inland/inland_seg_v7.onnx";
        const fs::path coastal_fp32 = repo_res / "model/coastal/coastal_seg.onnx";
        if (fs::is_regular_file(bc_fp16)) {
            const OnnxModelDescriptor d = inspect_onnx_model_descriptor(bc_fp16);
            EXPECT_TRUE(d.has_fp16_activation_cast);
            EXPECT_FALSE(should_use_xnnpack_for_model(bc_fp16, &reason));
            EXPECT_EQ(reason, std::string("fp16_activation_graph"));
        }
        if (fs::is_regular_file(bc_crop_fp16)) {
            EXPECT_FALSE(should_use_xnnpack_for_model(bc_crop_fp16, &reason));
            EXPECT_EQ(reason, std::string("fp16_activation_graph"));
        }
        if (fs::is_regular_file(inland_fp16b)) {
            const OnnxModelDescriptor d = inspect_onnx_model_descriptor(inland_fp16b);
            EXPECT_FALSE(d.has_fp16_activation_cast);
            EXPECT_TRUE(should_use_xnnpack_for_model(inland_fp16b, &reason));
        }
        if (fs::is_regular_file(coastal_fp32)) {
            EXPECT_TRUE(should_use_xnnpack_for_model(coastal_fp32, &reason));
        }
    }

    // 真实 ORT 优化图缓存验证：首载落盘 .opt.onnx，二载命中缓存，同大小改中间字节必换缓存键，损坏缓存安全回退。
    if (repo_res.empty() || !OrtRuntime::instance().available()) {
        return;
    }
    const fs::path cache_dir = tmp_dir / "opt_cache";
    const std::string cache_dir_str = cache_dir.string();
#ifdef _WIN32
    _putenv_s("PETIT_ORT_CACHE_DIR", cache_dir_str.c_str());
#else
    setenv("PETIT_ORT_CACHE_DIR", cache_dir_str.c_str(), 1);
#endif
    struct EnvRestore {
        ~EnvRestore() {
#ifdef _WIN32
            _putenv_s("PETIT_ORT_CACHE_DIR", "");
#else
            unsetenv("PETIT_ORT_CACHE_DIR");
#endif
        }
    } env_restore;

    const fs::path coastal_path = repo_res / "model/coastal/coastal_seg.onnx";
    OrtSession s1;
    EXPECT_TRUE(s1.load_result(coastal_path, 2, InferenceEp::Auto).ok());
    EXPECT_EQ(s1.active_ep(), ActiveExecutionProvider::Cpu);
    EXPECT_FALSE(s1.using_xnnpack());
    EXPECT_FALSE(s1.loaded_from_opt_cache());
    EXPECT_EQ(s1.graph_optimization_level(), ort_graph_opt_level_for_mode(OrtCacheLoadMode::GenerateFromRawModel));
    std::size_t ort_files = 0;
    fs::path created_cache;
    for (const auto& entry : fs::directory_iterator(cache_dir)) {
        const std::string fname = entry.path().filename().string();
        if (fname.size() >= 9u && fname.compare(fname.size() - 9u, 9u, ".opt.onnx") == 0) {
            ++ort_files;
            created_cache = entry.path();
        }
    }
    EXPECT_EQ(ort_files, std::size_t{1});
    const std::string created_fname = created_cache.filename().string();
    EXPECT_TRUE(created_fname.find(std::string(detect_ort_runtime_abi_tag())) != std::string::npos);
    EXPECT_TRUE(created_fname.find(sanitize_ort_cache_token(detect_ort_cpu_isa_fingerprint(), 40u)) != std::string::npos);
    const auto mtime_after_s1 = fs::last_write_time(created_cache);

    OrtSession s2;
    EXPECT_TRUE(s2.load_result(coastal_path, 2, InferenceEp::Auto).ok());
    // 第二次加载必须直接命中现有缓存（不重建覆写），并严格以 ORT_DISABLE_ALL 跳过重复图优化。
    EXPECT_TRUE(s2.loaded_from_opt_cache());
    EXPECT_EQ(s2.graph_optimization_level(), ort_graph_opt_level_for_mode(OrtCacheLoadMode::LoadPreOptimizedCache));
    EXPECT_EQ(fs::last_write_time(created_cache), mtime_after_s1);
    const std::vector<float> inp(3u * 192u * 320u, 0.25f);
    std::vector<float> out1, out2;
    std::vector<int64_t> sh1, sh2;
    EXPECT_TRUE(s1.run_float_into_result("images", inp.data(), {1, 3, 192, 320}, "logits", out1, sh1).ok());
    EXPECT_TRUE(s2.run_float_into_result("images", inp.data(), {1, 3, 192, 320}, "logits", out2, sh2).ok());
    EXPECT_EQ(out1.size(), out2.size());
    for (std::size_t i = 0; i < std::min<std::size_t>(out1.size(), 1024u); ++i) {
        EXPECT_NEAR(out1[i], out2[i], 1e-5);
    }

    // 同大小模型仅修改中间字节（落在首尾 64KiB 之外）：全文件指纹必须失效并生成新缓存文件。
    const fs::path mid_model = tmp_dir / "coastal_mid_mutated.onnx";
    fs::copy_file(coastal_path, mid_model, fs::copy_options::overwrite_existing);
    {
        OrtSession sm1;
        EXPECT_TRUE(sm1.load_result(mid_model, 2, InferenceEp::Auto).ok());
    }
    const auto mid_size = fs::file_size(mid_model);
    EXPECT_TRUE(mid_size > 131072u);
    {
        std::fstream fs_mut(mid_model, std::ios::binary | std::ios::in | std::ios::out);
        const auto mid_off = static_cast<std::streamoff>(mid_size / 2u);
        fs_mut.seekg(mid_off, std::ios::beg);
        char b = 0;
        fs_mut.read(&b, 1);
        b = static_cast<char>(b ^ 0x01);
        fs_mut.seekp(mid_off, std::ios::beg);
        fs_mut.write(&b, 1);
    }
    {
        OrtSession sm2;
        EXPECT_TRUE(sm2.load_result(mid_model, 2, InferenceEp::Auto).ok());
    }
    std::size_t mid_cache_files = 0;
    for (const auto& entry : fs::directory_iterator(cache_dir)) {
        const std::string fname = entry.path().filename().string();
        if (fname.rfind("coastal_mid_mutated_", 0) == 0 &&
            fname.size() >= 9u && fname.compare(fname.size() - 9u, 9u, ".opt.onnx") == 0) {
            ++mid_cache_files;
        }
    }
    EXPECT_EQ(mid_cache_files, std::size_t{2});

    // 破坏缓存内容 -> 必须安全回退加载原模型（恢复 ORT_ENABLE_ALL）并覆盖写回有效缓存，后续再次加载恢复 ORT_DISABLE_ALL 命中。
    {
        std::ofstream corrupt(created_cache, std::ios::binary | std::ios::trunc);
        const char junk[] = {0x08, 0x08, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F, 0x7F};
        corrupt.write(junk, sizeof(junk));
    }
    OrtSession s3;
    EXPECT_TRUE(s3.load_result(coastal_path, 2, InferenceEp::Auto).ok());
    EXPECT_FALSE(s3.loaded_from_opt_cache());
    EXPECT_EQ(s3.graph_optimization_level(), ort_graph_opt_level_for_mode(OrtCacheLoadMode::GenerateFromRawModel));

    OrtSession s4;
    EXPECT_TRUE(s4.load_result(coastal_path, 2, InferenceEp::Auto).ok());
    EXPECT_TRUE(s4.loaded_from_opt_cache());
    EXPECT_EQ(s4.graph_optimization_level(), ort_graph_opt_level_for_mode(OrtCacheLoadMode::LoadPreOptimizedCache));

    // 经 F-05/F-03 双端量化治理后：coastal_seg（防 AVX2 U8S8 33% 溢出）与 beachcombing_det 保留 s8s8，
    // 其余 6 个双端验证过线的模型为 u8s8（fish_det_int8 保持 640x384 #1339 INT8）；全部 8 模型均须通过 CPU MLAS 优先判据。
    const std::vector<fs::path> all_s8s8 = {
        repo_res / "model/coastal/coastal_seg_int8.onnx",
        repo_res / "model/detect/beachcombing/beachcombing_det_int8.onnx",
    };
    for (const auto& mp : all_s8s8) {
        if (fs::is_regular_file(mp)) {
            const OnnxModelDescriptor d = inspect_onnx_model_descriptor(mp);
            EXPECT_EQ(d.quant_scheme, std::string("s8s8"));
            EXPECT_FALSE(d.has_fp16_activation_cast);
            EXPECT_TRUE(should_use_xnnpack_for_model(mp, &reason));
            EXPECT_TRUE(should_prefer_int8_for_cpu_mlas(mp, &reason));
        }
    }
    const std::vector<fs::path> all_u8s8 = {
        repo_res / "model/coastal/beach_seg_int8.onnx",
        repo_res / "model/detect/beachcombing/beachcombing_det_crop_int8.onnx",
        repo_res / "model/inland/inland_seg_v7_int8.onnx",
        repo_res / "model/tree/chop_tile_seg_int8.onnx",
        repo_res / "model/tree/chop_viewgen_seg_int8.onnx",
    };
    for (const auto& mp : all_u8s8) {
        if (fs::is_regular_file(mp)) {
            const OnnxModelDescriptor d = inspect_onnx_model_descriptor(mp);
            EXPECT_EQ(d.quant_scheme, std::string("u8s8"));
            EXPECT_FALSE(d.has_fp16_activation_cast);
            EXPECT_FALSE(should_use_xnnpack_for_model(mp, &reason));
            EXPECT_EQ(reason, std::string("quant_scheme=u8s8"));
            EXPECT_TRUE(should_prefer_int8_for_cpu_mlas(mp, &reason));
        }
    }
    {
        ResourceResolver resolver(repo_res, fs::path{});
        CoastalAiBundle bundle;
        CoastalAiLoadOptions opts{};
        opts.inference = InferenceConfig::from_cores(/*real_cores=*/8, /*configured=*/4);
        opts.inference_ep = InferenceEp::Auto;
        opts.lazy_load = true;
        bundle.configure_lazy(resolver, opts);
        const auto* inland = bundle.resolve_inland_segmenter("v7", &resolver);
        EXPECT_TRUE(inland != nullptr && inland->ready());
        EXPECT_EQ(bundle.load_report().inland_seg.filename, std::string("inland_seg_v7_int8.onnx"));
        EXPECT_EQ(bundle.load_report().inland_seg.resolved, ModelPrecision::Int8);
    }
}

PETIT_TEST(M2ModelDiagnosticsClearEmitterDrainsInFlightAndReentrancySafe) {
    using namespace petit;
    using namespace petit::perception::onnx;

    auto& diag = ModelDiagnostics::instance();
    diag.clear_emitter();
    diag.reset_rate_limiter_for_tests();

    // 1. report_model_error 锁外在途回调期间调用 clear_emitter()：必须等待在途回调完全退出再返回，消除卸载 UAF。
    {
        std::atomic<bool> entered{false};
        std::atomic<bool> user_data_alive{true};
        std::atomic<bool> saw_alive_at_end{false};
        diag.set_emitter(common::ProtocolEmitter([&](std::string_view) {
            entered.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            saw_alive_at_end.store(user_data_alive.load(std::memory_order_acquire),
                                   std::memory_order_release);
        }));
        std::thread worker([&]() {
            diag.report_model_error("fish_det_drain", ErrorCode::ModelInferFailed, "in_flight_metric", 200.0);
        });
        while (!entered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        diag.clear_emitter();
        user_data_alive.store(false, std::memory_order_release);
        worker.join();
        EXPECT_TRUE(saw_alive_at_end.load(std::memory_order_acquire));
    }

    // 2. emit_log 与 emit_ep_summary 同样受在途排空屏障保护。
    {
        std::atomic<bool> entered{false};
        std::atomic<bool> user_data_alive{true};
        std::atomic<bool> saw_alive_at_end{false};
        diag.set_emitter(common::ProtocolEmitter([&](std::string_view) {
            entered.store(true, std::memory_order_release);
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            saw_alive_at_end.store(user_data_alive.load(std::memory_order_acquire),
                                   std::memory_order_release);
        }));
        std::thread worker([&]() {
            diag.emit_ep_summary("coastal_seg_drain", InferenceEp::Auto,
                                 ActiveExecutionProvider::Cpu, 2, "coastal_seg.onnx");
        });
        while (!entered.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        diag.clear_emitter();
        user_data_alive.store(false, std::memory_order_release);
        worker.join();
        EXPECT_TRUE(saw_alive_at_end.load(std::memory_order_acquire));
    }

    // 3. 多线程高频并发上报 + 反复 clear_emitter() 释放上下文压测：绝不允许在 clear_emitter 返回后触碰已释放状态。
    {
        auto& logger = common::Logger::instance();
        logger.set_sink([](common::LogLevel, std::string_view, std::string_view, bool) {});
        std::atomic<bool> stop_workers{false};
        std::atomic<int> uaf_violations{0};
        std::atomic<int> callback_hits{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&, t]() {
                double ts = 300.0 + static_cast<double>(t) * 1000.0;
                int iter = 0;
                while (!stop_workers.load(std::memory_order_acquire)) {
                    ts += 6.0;
                    const std::string model = "stress_m" + std::to_string(t);
                    if ((iter & 1) == 0) {
                        diag.report_model_error(model, ErrorCode::ModelInferFailed, "stress", ts);
                    } else {
                        diag.emit_log(common::LogLevel::Warn, "stress_warn");
                    }
                    ++iter;
                }
            });
        }
        for (int cycle = 0; cycle < 35; ++cycle) {
            std::atomic<bool> local_alive{true};
            diag.set_emitter(common::ProtocolEmitter([&](std::string_view) {
                callback_hits.fetch_add(1, std::memory_order_relaxed);
                if (!local_alive.load(std::memory_order_acquire)) {
                    uaf_violations.fetch_add(1, std::memory_order_relaxed);
                }
                std::this_thread::yield();
                if (!local_alive.load(std::memory_order_acquire)) {
                    uaf_violations.fetch_add(1, std::memory_order_relaxed);
                }
            }));
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
            diag.clear_emitter();
            // clear_emitter() 返回后即刻销毁 local_alive 语义：若仍有在途回调将立即可见违约。
            local_alive.store(false, std::memory_order_release);
        }
        stop_workers.store(true, std::memory_order_release);
        for (auto& w : workers) {
            w.join();
        }
        diag.clear_emitter();
        logger.clear_sink();
        EXPECT_EQ(uaf_violations.load(std::memory_order_acquire), 0);
        EXPECT_TRUE(callback_hits.load(std::memory_order_acquire) > 0);
    }

    // 4. 回调内部重入调用 clear_emitter() 必须立即返回而不死锁，且后续调用不再触发已清空的回调。
    {
        int calls = 0;
        diag.reset_rate_limiter_for_tests();
        diag.set_emitter(common::ProtocolEmitter([&](std::string_view) {
            ++calls;
            diag.clear_emitter();
        }));
        diag.report_model_error("reentrant_model", ErrorCode::ModelInferFailed, "reenter", 500.0);
        EXPECT_EQ(calls, 1);
        EXPECT_FALSE(diag.emitter_copy().valid());
        diag.report_model_error("reentrant_model", ErrorCode::ModelInferFailed, "after_clear", 510.0);
        EXPECT_EQ(calls, 1);
    }

    diag.clear_emitter();
    diag.reset_rate_limiter_for_tests();
}

PETIT_TEST(M2OrtCacheKeyAbiIsaAndBoundedEviction) {
    using namespace petit;
    using namespace petit::perception::onnx;

    // 1. 强类型加载模式与 ORT 优化级别契约：命中缓存严格 ORT_DISABLE_ALL (0)，首次生成使用 ORT_ENABLE_ALL (99)。
    EXPECT_EQ(ort_graph_opt_level_for_mode(OrtCacheLoadMode::LoadPreOptimizedCache), 0);
    EXPECT_EQ(ort_graph_opt_level_for_mode(OrtCacheLoadMode::GenerateFromRawModel), 99);

    // 2. 运行期 ABI 与 CPU ISA 探测非空，且纯函数 ISA 格式化可区分关键指令集组合。
    EXPECT_FALSE(detect_ort_runtime_abi_tag().empty());
    EXPECT_FALSE(detect_ort_cpu_isa_fingerprint().empty());

    Arm64IsaFlags arm_base{};
    Arm64IsaFlags arm_s8g3{};
    arm_s8g3.asimddp = true;
    arm_s8g3.i8mm = true;
    arm_s8g3.asimdhp = true;
    arm_s8g3.bf16 = true;
    EXPECT_EQ(format_arm64_isa_fingerprint(arm_base), std::string("neon"));
    EXPECT_EQ(format_arm64_isa_fingerprint(arm_s8g3), std::string("dp-i8mm-fp16-bf16"));

    X86IsaFlags mumu_no_vnni{};
    mumu_no_vnni.sse42 = true;
    mumu_no_vnni.avx = true;
    mumu_no_vnni.avx2 = true;
    mumu_no_vnni.fma = true;
    mumu_no_vnni.f16c = true;
    X86IsaFlags pc_vnni = mumu_no_vnni;
    pc_vnni.avx512f = true;
    pc_vnni.avx512vnni = true;
    EXPECT_EQ(format_x86_isa_fingerprint(mumu_no_vnni), std::string("avx2-fma-f16c"));
    EXPECT_EQ(format_x86_isa_fingerprint(pc_vnni), std::string("avx512-vnni512-fma-f16c"));

    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path tmp_dir = fs::temp_directory_path() / ("petit_ort_cache_unit_" + std::to_string(stamp));
    fs::create_directories(tmp_dir);
    struct TempCleanup {
        fs::path dir;
        ~TempCleanup() {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    } cleanup{tmp_dir};

    // 3. 同模型不同 ABI / 不同 ISA 必须产出不同缓存键，防止跨架构或跨 SIMD 特征复用脏 .opt.onnx。
    const fs::path dummy_model = tmp_dir / "beach_seg_int8.onnx";
    {
        std::ofstream ofs(dummy_model, std::ios::binary | std::ios::trunc);
        const char stub[16] = {0x08, 0x08, 0x12, 0x04, 't', 'e', 's', 't', 0x28, 0x01, 0, 0, 0, 0, 0, 0};
        ofs.write(stub, sizeof(stub));
    }

    const fs::path cache_dir = tmp_dir / "cache";
    fs::create_directories(cache_dir);
    const OrtCacheContext ctx_mumu{cache_dir, "x86_64", format_x86_isa_fingerprint(mumu_no_vnni)};
    const OrtCacheContext ctx_pc{cache_dir, "x86_64", format_x86_isa_fingerprint(pc_vnni)};
    const OrtCacheContext ctx_arm{cache_dir, "arm64-v8a", format_arm64_isa_fingerprint(arm_s8g3)};

    const fs::path p_mumu = resolve_ort_opt_cache_path_with_context(
        dummy_model, ActiveExecutionProvider::Cpu, "1.29.0", ctx_mumu);
    const fs::path p_mumu_again = resolve_ort_opt_cache_path_with_context(
        dummy_model, ActiveExecutionProvider::Cpu, "1.29.0", ctx_mumu);
    const fs::path p_pc = resolve_ort_opt_cache_path_with_context(
        dummy_model, ActiveExecutionProvider::Cpu, "1.29.0", ctx_pc);
    const fs::path p_arm = resolve_ort_opt_cache_path_with_context(
        dummy_model, ActiveExecutionProvider::Cpu, "1.29.0", ctx_arm);

    EXPECT_FALSE(p_mumu.empty());
    EXPECT_EQ(p_mumu, p_mumu_again);
    EXPECT_TRUE(p_mumu.filename() != p_pc.filename());
    EXPECT_TRUE(p_mumu.filename() != p_arm.filename());
    EXPECT_TRUE(p_pc.filename() != p_arm.filename());
    EXPECT_TRUE(p_mumu.filename().string().find("avx2-fma-f16c") != std::string::npos);
    EXPECT_TRUE(p_pc.filename().string().find("avx512-vnni512-fma-f16c") != std::string::npos);
    EXPECT_TRUE(p_arm.filename().string().find("arm64-v8a") != std::string::npos);
    EXPECT_TRUE(p_arm.filename().string().find("dp-i8mm-fp16-bf16") != std::string::npos);

    // 4. 文件数上限淘汰：5 个 .opt.onnx 设 max_files=3 时淘汰最旧 2 个，绝不碰非缓存文件，
    //    并同步清理过期孤立 .tmp 文件、保留新鲜并发 .tmp 文件。
    const fs::path prune_dir = tmp_dir / "prune";
    fs::create_directories(prune_dir);
    const auto now_ft = fs::file_time_type::clock::now();
    auto write_sized = [&](const fs::path& p, std::size_t nbytes, std::chrono::seconds age) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        std::string payload(nbytes, 'A');
        ofs.write(payload.data(), static_cast<std::streamsize>(payload.size()));
        ofs.close();
        fs::last_write_time(p, now_ft - age);
    };

    const fs::path c0 = prune_dir / "m0_old.opt.onnx";
    const fs::path c1 = prune_dir / "m1_old.opt.onnx";
    const fs::path c2 = prune_dir / "m2_mid.opt.onnx";
    const fs::path c3 = prune_dir / "m3_new.opt.onnx";
    const fs::path c4 = prune_dir / "m4_newest.opt.onnx";
    const fs::path unrelated = prune_dir / "keep_me.txt";
    const fs::path stale_tmp = prune_dir / "m_crash.opt.onnx.tmp.123.1";
    const fs::path fresh_tmp = prune_dir / "m_active.opt.onnx.tmp.456.2";

    write_sized(c0, 1000u, std::chrono::seconds(500));
    write_sized(c1, 1000u, std::chrono::seconds(400));
    write_sized(c2, 1000u, std::chrono::seconds(300));
    write_sized(c3, 1000u, std::chrono::seconds(200));
    write_sized(c4, 1000u, std::chrono::seconds(100));
    write_sized(unrelated, 4096u, std::chrono::seconds(900));
    write_sized(stale_tmp, 512u, std::chrono::seconds(600));
    write_sized(fresh_tmp, 512u, std::chrono::seconds(10));

    OrtCachePruneLimits file_limits{};
    file_limits.max_files = 3u;
    file_limits.max_total_bytes = 1024ull * 1024ull;
    file_limits.stale_tmp_max_age_sec = 300;
    const OrtCachePruneStats st_files = prune_ort_cache_dir(prune_dir, c4, file_limits);
    EXPECT_EQ(st_files.removed_cache_files, std::size_t{2});
    EXPECT_EQ(st_files.removed_stale_tmp_files, std::size_t{1});
    EXPECT_EQ(st_files.remaining_cache_files, std::size_t{3});
    EXPECT_FALSE(fs::exists(c0));
    EXPECT_FALSE(fs::exists(c1));
    EXPECT_TRUE(fs::exists(c2));
    EXPECT_TRUE(fs::exists(c3));
    EXPECT_TRUE(fs::exists(c4));
    EXPECT_TRUE(fs::exists(unrelated));
    EXPECT_FALSE(fs::exists(stale_tmp));
    EXPECT_TRUE(fs::exists(fresh_tmp));

    // 5. 总字节数上限淘汰 + 受保护文件免删校验：保护最旧的 c2，触发 max_total_bytes=2200 时应跳过 c2 淘汰次旧 c3。
    OrtCachePruneLimits byte_limits{};
    byte_limits.max_files = 10u;
    byte_limits.max_total_bytes = 2200u;
    byte_limits.stale_tmp_max_age_sec = 300;
    const OrtCachePruneStats st_bytes = prune_ort_cache_dir(prune_dir, c2, byte_limits);
    EXPECT_EQ(st_bytes.removed_cache_files, std::size_t{1});
    EXPECT_EQ(st_bytes.remaining_cache_files, std::size_t{2});
    EXPECT_EQ(st_bytes.remaining_bytes, std::uint64_t{2000});
    EXPECT_TRUE(fs::exists(c2));  // protected_file 即使最旧也绝不被淘汰
    EXPECT_FALSE(fs::exists(c3)); // 淘汰次旧非受保护文件
    EXPECT_TRUE(fs::exists(c4));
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
