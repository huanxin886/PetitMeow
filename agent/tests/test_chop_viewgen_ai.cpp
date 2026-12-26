#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/model_metrics.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/vision_telemetry_observer.hpp"
#include "petit/resource_resolver.hpp"

namespace {

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond ")\n"; \
            ++g_failures;                                                                         \
        }                                                                                         \
    } while (0)

#define EXPECT_EQ(a, b)                                                                          \
    do {                                                                                         \
        if ((a) != (b)) {                                                                        \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b    \
                      << ") got " << (a) << " vs " << (b) << "\n";                               \
            ++g_failures;                                                                        \
        }                                                                                        \
    } while (0)

#define EXPECT_NEAR(a, b, eps)                                                                    \
    do {                                                                                          \
        if (std::abs((a) - (b)) > (eps)) {                                                        \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_NEAR(" #a ", " #b   \
                      << ") got " << (a) << " vs " << (b) << "\n";                                \
            ++g_failures;                                                                         \
        }                                                                                         \
    } while (0)

std::filesystem::path find_repo_resource_root() {
    namespace fs = std::filesystem;
    std::vector<fs::path> candidates;
    if (const char* env_dir = std::getenv("PETIT_REPO_RESOURCE_DIR"); env_dir != nullptr && *env_dir != '\0') {
        candidates.emplace_back(env_dir);
    }
    candidates.push_back(fs::current_path() / "resource" / "resource");
    candidates.push_back(fs::current_path() / ".." / "resource" / "resource");
    candidates.push_back(fs::current_path() / ".." / ".." / "resource" / "resource");
    for (const auto& p : candidates) {
        std::error_code ec;
        if (fs::exists(p / "model" / "tree" / "chop_viewgen_seg.onnx", ec)) {
            return fs::weakly_canonical(p, ec);
        }
    }
    return {};
}

void fill_rect(petit::Image& img, int x0, int y0, int x1, int y1, std::uint8_t val = 255) {
    const int cx0 = std::clamp(x0, 0, img.width());
    const int cy0 = std::clamp(y0, 0, img.height());
    const int cx1 = std::clamp(x1, cx0, img.width());
    const int cy1 = std::clamp(y1, cy0, img.height());
    for (int y = cy0; y < cy1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = cx0; x < cx1; ++x) {
            row[x] = val;
        }
    }
}

void test_pitch_u_parsing() {
    using namespace petit;
    EXPECT_TRUE(parse_low_angle_pitch_u("0").has_value());
    EXPECT_NEAR(*parse_low_angle_pitch_u("0"), 0.0, 1e-6);
    EXPECT_NEAR(*parse_low_angle_pitch_u("0.55"), 0.55, 1e-6);
    EXPECT_NEAR(*parse_low_angle_pitch_u("55"), 0.55, 1e-6);
    EXPECT_NEAR(*parse_low_angle_pitch_u("924"), 924.0 / 1680.0, 1e-6);
    EXPECT_TRUE(!parse_low_angle_pitch_u("0.05").has_value());
    EXPECT_TRUE(!parse_low_angle_pitch_u("0.99").has_value());
    EXPECT_TRUE(!parse_low_angle_pitch_u("abc").has_value());
}

void test_postprocess_5class_and_masks() {
    using namespace petit;
    constexpr int gw = 80;
    constexpr int gh = 48;
    constexpr std::size_t hw = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
    std::vector<float> logits(5u * hw, -2.0f);
    for (std::size_t i = 0; i < hw; ++i) logits[i] = 3.0f;

    // white_line at bottom center (outside player mask y > 0.808).
    for (int y = 40; y < 46; ++y) {
        for (int x = 38; x < 42; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + static_cast<std::size_t>(x);
            logits[0u * hw + idx] = -2.0f;
            logits[1u * hw + idx] = 5.0f;
        }
    }
    // chop_tile inside player cutout (x ~ 0.50, y ~ 0.50) -> must be masked out.
    for (int y = 22; y < 26; ++y) {
        for (int x = 38; x < 42; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + static_cast<std::size_t>(x);
            logits[0u * hw + idx] = -2.0f;
            logits[4u * hw + idx] = 5.0f;
        }
    }
    // chop_tile on right side inside chop ROI.
    for (int y = 34; y < 38; ++y) {
        for (int x = 52; x < 58; ++x) {
            const std::size_t idx = static_cast<std::size_t>(y) * gw + static_cast<std::size_t>(x);
            logits[0u * hw + idx] = -2.0f;
            logits[4u * hw + idx] = 5.0f;
        }
    }

    const auto res = ChopViewGenSegmenterAI::postprocess_logits(
        logits.data(), gw, gh, 1280, 720, 0.45, 0.50, 0.45, 0.48, /*apply_roi_and_hud=*/true, nullptr);
    EXPECT_TRUE(res.has_value());
    EXPECT_TRUE(res->white_line_px > 0);
    EXPECT_TRUE(res->chop_tile_px > 0);
    EXPECT_EQ(res->chop_tile_mask.row(360)[640], 0);
}

void test_rail_fit_corner_deadend_and_tiles() {
    using namespace petit;
    Image wl(1280, 720, PixelFormat::Gray8, 0);
    Image soil(1280, 720, PixelFormat::Gray8, 0);
    Image tiles(1280, 720, PixelFormat::Gray8, 0);

    fill_rect(wl, 646, 585, 655, 715);
    fill_rect(soil, 600, 585, 700, 715);
    fill_rect(tiles, 790, 535, 830, 565);
    fill_rect(tiles, 845, 537, 885, 565);
    fill_rect(tiles, 440, 605, 500, 635);

    const LowAngleObs obs1 = analyze_low_angle_masks(wl.view(), soil.view(), tiles.view(), nullptr);
    EXPECT_TRUE(obs1.valid_rail);
    EXPECT_TRUE(obs1.bottom_continues);
    EXPECT_NEAR(obs1.rail_x_at_feet, 650.0, 2.0);
    EXPECT_NEAR(obs1.rail_angle_deg, 0.0, 1.0);
    EXPECT_TRUE(!obs1.dead_end);
    EXPECT_EQ(obs1.branch_side, 0);
    EXPECT_TRUE(obs1.ready_tile.has_value());
    EXPECT_EQ(obs1.ready_tile->side, +1);
    EXPECT_TRUE(obs1.approach_tile.has_value());
    EXPECT_EQ(obs1.approach_tile->side, -1);

    BackwardChopMemory mem;
    mem.remember_chopped(*obs1.ready_tile);
    const LowAngleObs obs_after_mem = analyze_low_angle_masks(wl.view(), soil.view(), tiles.view(), &mem);
    EXPECT_TRUE(!obs_after_mem.ready_tile.has_value());
    mem.advance_backward(62.0);
    mem.advance_backward(62.0);
    mem.advance_backward(62.0);
    EXPECT_EQ(mem.size(), 0u);

    Image wl_corner(1280, 720, PixelFormat::Gray8, 0);
    fill_rect(wl_corner, 640, 580, 960, 615);
    const LowAngleObs obs_corner = analyze_low_angle_masks(wl_corner.view(), soil.view(), tiles.view(), nullptr);
    EXPECT_EQ(obs_corner.branch_side, +1);
    EXPECT_EQ(obs_corner.turn_sign, -1);

    Image wl_end(1280, 720, PixelFormat::Gray8, 0);
    Image soil_empty(1280, 720, PixelFormat::Gray8, 0);
    fill_rect(wl_end, 635, 590, 645, 650);
    const LowAngleObs obs_end = analyze_low_angle_masks(wl_end.view(), soil_empty.view(), tiles.view(), nullptr);
    EXPECT_TRUE(obs_end.dead_end);
}

void fill_scaled_rect(petit::Image& img, int x0, int y0, int x1, int y1, std::uint8_t val = 255) {
    const double sx = static_cast<double>(img.width()) / 1280.0;
    const double sy = static_cast<double>(img.height()) / 720.0;
    fill_rect(
        img,
        static_cast<int>(std::lround(static_cast<double>(x0) * sx)),
        static_cast<int>(std::lround(static_cast<double>(y0) * sy)),
        static_cast<int>(std::lround(static_cast<double>(x1) * sx)),
        static_cast<int>(std::lround(static_cast<double>(y1) * sy)),
        val);
}

void test_low_angle_masks_480x288_parity() {
    using namespace petit;
    constexpr int kSmallW = ChopViewGenSegmenterAI::kInputW;
    constexpr int kSmallH = ChopViewGenSegmenterAI::kInputH;

    // 1. 直行白线 + 沙土 + 缝隙双段就绪砍树砖（验证 7x3 闭运算合并）+ 待进站砖。
    Image wl_ref(1280, 720, PixelFormat::Gray8, 0);
    Image soil_ref(1280, 720, PixelFormat::Gray8, 0);
    Image tiles_ref(1280, 720, PixelFormat::Gray8, 0);
    Image wl_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);
    Image soil_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);
    Image tiles_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);

    auto draw_scene = [](Image& wl, Image& soil, Image& tiles) {
        fill_scaled_rect(wl, 646, 585, 655, 715);
        fill_scaled_rect(soil, 600, 585, 700, 715);
        fill_scaled_rect(tiles, 790, 535, 830, 565);
        fill_scaled_rect(tiles, 845, 537, 885, 565);
        fill_scaled_rect(tiles, 440, 605, 500, 635);
    };
    draw_scene(wl_ref, soil_ref, tiles_ref);
    draw_scene(wl_small, soil_small, tiles_small);

    const LowAngleObs obs_ref = analyze_low_angle_masks(wl_ref.view(), soil_ref.view(), tiles_ref.view(), nullptr);
    const LowAngleObs obs_small = analyze_low_angle_masks(wl_small.view(), soil_small.view(), tiles_small.view(), nullptr);

    EXPECT_EQ(obs_small.valid_rail, obs_ref.valid_rail);
    EXPECT_EQ(obs_small.bottom_continues, obs_ref.bottom_continues);
    EXPECT_NEAR(obs_small.rail_x_at_feet, obs_ref.rail_x_at_feet, 2.5);
    EXPECT_NEAR(obs_small.rail_angle_deg, obs_ref.rail_angle_deg, 1.0);
    EXPECT_EQ(obs_small.dead_end, obs_ref.dead_end);
    EXPECT_EQ(obs_small.branch_side, obs_ref.branch_side);
    EXPECT_EQ(obs_small.tiles.size(), obs_ref.tiles.size());
    EXPECT_TRUE(obs_small.ready_tile.has_value());
    EXPECT_TRUE(obs_small.approach_tile.has_value());
    if (obs_ref.ready_tile.has_value() && obs_small.ready_tile.has_value()) {
        EXPECT_EQ(obs_small.ready_tile->side, obs_ref.ready_tile->side);
        EXPECT_NEAR(obs_small.ready_tile->cx, obs_ref.ready_tile->cx, 5.0);
        EXPECT_NEAR(obs_small.ready_tile->cy, obs_ref.ready_tile->cy, 5.0);
        EXPECT_TRUE(obs_small.ready_tile->bbox.y >= 390);
    }
    if (obs_ref.approach_tile.has_value() && obs_small.approach_tile.has_value()) {
        EXPECT_EQ(obs_small.approach_tile->side, obs_ref.approach_tile->side);
        EXPECT_NEAR(obs_small.approach_tile->cx, obs_ref.approach_tile->cx, 5.0);
        EXPECT_NEAR(obs_small.approach_tile->cy, obs_ref.approach_tile->cy, 5.0);
        EXPECT_TRUE(obs_small.approach_tile->bbox.y >= 390);
    }

    // 2. 90° 拐角分支（右侧）。
    Image wl_corner_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);
    fill_scaled_rect(wl_corner_small, 640, 580, 960, 615);
    const LowAngleObs obs_corner =
        analyze_low_angle_masks(wl_corner_small.view(), soil_small.view(), tiles_small.view(), nullptr);
    EXPECT_EQ(obs_corner.branch_side, +1);
    EXPECT_EQ(obs_corner.turn_sign, -1);

    // 3. 白线终点（空土壤 + wl_y_max < 692）。
    Image wl_end_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);
    Image soil_empty_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);
    fill_scaled_rect(wl_end_small, 635, 590, 645, 650);
    const LowAngleObs obs_end =
        analyze_low_angle_masks(wl_end_small.view(), soil_empty_small.view(), tiles_small.view(), nullptr);
    EXPECT_TRUE(obs_end.dead_end);
    EXPECT_TRUE(!obs_end.bottom_continues);
    EXPECT_EQ(obs_end.branch_side, 0);
    EXPECT_TRUE(obs_end.wl_y_max < 692);

    // 4. y < 390 噪声隔离不变量（对齐 test_d3_l0l1l2_services 4d）。
    Image wl_empty_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);
    Image tile_iso_small(kSmallW, kSmallH, PixelFormat::Gray8, 0);
    fill_scaled_rect(tile_iso_small, 450, 510, 510, 560);
    fill_scaled_rect(tile_iso_small, 450, 200, 510, 390);
    fill_scaled_rect(tile_iso_small, 478, 385, 482, 512);
    const LowAngleObs obs_iso =
        analyze_low_angle_masks(wl_empty_small.view(), soil_empty_small.view(), tile_iso_small.view(), nullptr);
    EXPECT_EQ(obs_iso.tiles.size(), 1u);
    if (obs_iso.tiles.size() == 1u) {
        EXPECT_TRUE(obs_iso.tiles[0].bbox.y >= 390);
        EXPECT_TRUE(obs_iso.tiles[0].cy >= 500.0 && obs_iso.tiles[0].cy <= 545.0);
    }
}

void test_classify_low_angle_route_end() {
    using namespace petit;
    auto fill_bgr = [](Image& img, int x0, int y0, int x1, int y1, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
        const int cx0 = std::clamp(x0, 0, img.width());
        const int cy0 = std::clamp(y0, 0, img.height());
        const int cx1 = std::clamp(x1, cx0, img.width());
        const int cy1 = std::clamp(y1, cy0, img.height());
        for (int y = cy0; y < cy1; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = cx0; x < cx1; ++x) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    };

    LowAngleObs obs{};
    obs.valid_rail = true;
    obs.rail_x_at_feet = 640.0;
    obs.rail_angle_deg = 0.0;
    obs.wl_y_max = 650;
    obs.dead_end = true;

    Image frame_cont(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_cont, 0, 0, 1280, 720, 40, 80, 120);
    fill_bgr(frame_cont, 628, 678, 652, 720, 225, 225, 225);
    EXPECT_TRUE(classify_low_angle_route_end(frame_cont.view(), obs) == LowAngleRouteEndKind::Continuation);

    Image frame_grass(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_grass, 0, 0, 1280, 720, 40, 145, 55);
    EXPECT_TRUE(classify_low_angle_route_end(frame_grass.view(), obs) == LowAngleRouteEndKind::ClearEnd);

    Image frame_snow(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_snow, 0, 0, 1280, 720, 220, 225, 220);
    EXPECT_TRUE(classify_low_angle_route_end(frame_snow.view(), obs) == LowAngleRouteEndKind::ClearEnd);

    Image frame_occluded(1280, 720, PixelFormat::BGR24, 0);
    fill_bgr(frame_occluded, 0, 0, 1280, 720, 40, 145, 55);
    fill_bgr(frame_occluded, 615, 678, 665, 720, 25, 55, 215);
    EXPECT_TRUE(classify_low_angle_route_end(frame_occluded.view(), obs) == LowAngleRouteEndKind::Uncertain);

    LowAngleObs no_rail{};
    EXPECT_TRUE(classify_low_angle_route_end(frame_grass.view(), no_rail) == LowAngleRouteEndKind::Uncertain);
}

void test_model_registry_and_live_onnx() {
    using namespace petit;
    const auto res_root = find_repo_resource_root();
    if (res_root.empty() || !OrtRuntime::instance().available()) {
        std::cout << "[INFO] resource/model/tree or ORT unavailable, skipping live ONNX & ModelRegistry tests.\n";
        return;
    }

    // 1. 直接验证 FP32 与 INT8 两种真实模型文件加载与前向尺寸。
    const char* filenames[] = {
        "chop_viewgen_seg.onnx",
        "chop_viewgen_seg_int8.onnx",
    };
    for (const char* fname : filenames) {
        const auto model_path = res_root / "model" / "tree" / fname;
        if (!std::filesystem::exists(model_path)) continue;
        ChopViewGenSegmenterAI ai;
        std::string err;
        EXPECT_TRUE(ai.load(model_path, 1, &err));
        if (ai.ready()) {
            Image dummy(1280, 720, PixelFormat::BGR24, 64);
            const auto seg = ai.segment(dummy.view(), 1280, 720);
            EXPECT_TRUE(seg.has_value());
            if (seg.has_value()) {
                EXPECT_EQ(seg->white_line_mask.width(), 1280);
                EXPECT_EQ(seg->white_line_mask.height(), 720);
                EXPECT_EQ(seg->grid_width, 480);
                EXPECT_EQ(seg->grid_height, 288);
            }
        }
    }

    // 2. 验证统一 L1 ModelRegistry 懒加载、空闲卸载、ModelMetrics 与 FramePerception resize 缓存复用。
    ModelMetricsRegistry::instance().reset_for_tests();
    ResourceResolver resolver(res_root, {});
    perception::onnx::ModelRegistryConfig reg_cfg{};
    reg_cfg.inference = InferenceConfig::from_cores(4, 2);
    reg_cfg.idle_ttl_s = 1.0;

    perception::onnx::ModelRegistry reg;
    reg.configure(resolver, reg_cfg);
    EXPECT_EQ(reg.loaded_count(), 0u);
    EXPECT_TRUE(!reg.is_loaded(perception::onnx::ModelId::ChopViewgenSeg));

    auto* vg = reg.get_chop_viewgen_seg(100.0);
    EXPECT_TRUE(vg != nullptr && vg->ready());
    EXPECT_TRUE(reg.is_loaded(perception::onnx::ModelId::ChopViewgenSeg));
    EXPECT_EQ(reg.loaded_count(), 1u);

    Image dummy(1280, 720, PixelFormat::BGR24, 64);
    {
        perception::FramePerception fp;
        fp.reset_for_frame(dummy.view(), /*frame_id=*/1u);
        perception::onnx::ScopedFramePerception scope(fp);
        const auto seg = vg->segment(dummy.view(), 1280, 720);
        EXPECT_TRUE(seg.has_value());
        EXPECT_EQ(fp.stats().resize_cache_misses, 1u);
        const auto seg2 = vg->segment(dummy.view(), 1280, 720);
        EXPECT_TRUE(seg2.has_value());
        EXPECT_TRUE(fp.stats().resize_cache_hits >= 1u);
    }

    const auto summaries = ModelMetricsRegistry::instance().snapshot_all();
    bool saw_viewgen_metric = false;
    for (const auto& s : summaries) {
        if ((s.model == "tree/chop_viewgen_seg" || s.model == "tree/chop_viewgen_seg_int8") && s.calls >= 2u) {
            saw_viewgen_metric = true;
            break;
        }
    }
    EXPECT_TRUE(saw_viewgen_metric);

    // 3. 验证空闲驱逐。
    EXPECT_EQ(reg.release_idle(105.0), 1u);
    EXPECT_TRUE(!reg.is_loaded(perception::onnx::ModelId::ChopViewgenSeg));

    // 4. 验证 CoastalAiBundle 按需 resolve_chop_viewgen_segmenter 统一走 ModelRegistry。
    CoastalAiBundle bundle;
    CoastalAiLoadOptions opts{};
    opts.inference = InferenceConfig::from_cores(4, 2);
    opts.enable_beach_seg = false;
    opts.load_beachcombing_detectors = false;
    EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts, nullptr));
    const auto* resolved_vg = bundle.resolve_chop_viewgen_segmenter(&resolver, nullptr);
    EXPECT_TRUE(resolved_vg != nullptr && resolved_vg->ready());

    // 5. 验证 ChopViewgenAI 借用已配置共享 ModelRegistry 时，load_from_resolver 不覆盖全局 EP/线程预算，
    //    不重置其余模型槽位状态，同时仅对 ChopViewgenSeg 槽位生效精度偏好与精度切换重载。
    {
        using namespace perception::onnx;
        ModelRegistry shared_reg;
        ModelRegistryConfig shared_cfg{};
        shared_cfg.inference = InferenceConfig::from_cores(4, 2);
        shared_cfg.inference_ep = InferenceEp::Auto;
        shared_cfg.precision_prefs[model_id_index(ModelId::CoastalSeg)] = "int8";
        shared_cfg.precision_prefs[model_id_index(ModelId::InlandSeg)] = "fp32";
        shared_reg.configure(resolver, shared_cfg);

        const auto coastal_res = shared_reg.ensure_loaded(ModelId::CoastalSeg, 10.0);
        const bool coastal_loaded = coastal_res.ok() && shared_reg.is_loaded(ModelId::CoastalSeg);
        if (std::filesystem::exists(res_root / "model" / "fishing" / "coastal_seg.onnx") ||
            std::filesystem::exists(res_root / "model" / "fishing" / "coastal_seg_int8.onnx")) {
            EXPECT_TRUE(coastal_loaded);
        }

        ChopViewgenAI vg_shared(&shared_reg);
        std::vector<std::string> warns;
        std::string fname_fp32;
        EXPECT_TRUE(vg_shared.load_from_resolver(
            resolver, "fp32", 1, &warns, &fname_fp32, InferenceEp::Cpu, 20.0));
        EXPECT_TRUE(vg_shared.ready());
        EXPECT_EQ(fname_fp32, std::string("chop_viewgen_seg.onnx"));

        const auto after_cfg = shared_reg.config();
        EXPECT_TRUE(after_cfg.inference_ep == InferenceEp::Auto);
        EXPECT_EQ(after_cfg.inference.configured_threads, 2);
        EXPECT_EQ(after_cfg.precision_prefs[model_id_index(ModelId::CoastalSeg)], std::string("int8"));
        EXPECT_EQ(after_cfg.precision_prefs[model_id_index(ModelId::InlandSeg)], std::string("fp32"));
        if (coastal_loaded) {
            EXPECT_TRUE(shared_reg.is_loaded(ModelId::CoastalSeg));
            EXPECT_TRUE(shared_reg.status(ModelId::CoastalSeg).load_attempted);
        }

        // 同一共享注册表上切换 ChopViewgenSeg 精度至 int8，仅重载该槽位，其余槽位与全局策略仍不受干扰。
        if (std::filesystem::exists(res_root / "model" / "tree" / "chop_viewgen_seg_int8.onnx")) {
            std::string fname_int8;
            EXPECT_TRUE(vg_shared.load_from_resolver(
                resolver, "int8", 1, &warns, &fname_int8, InferenceEp::Cpu, 25.0));
            EXPECT_TRUE(vg_shared.ready());
            EXPECT_EQ(fname_int8, std::string("chop_viewgen_seg_int8.onnx"));
            EXPECT_TRUE(shared_reg.config().inference_ep == InferenceEp::Auto);
            if (coastal_loaded) {
                EXPECT_TRUE(shared_reg.is_loaded(ModelId::CoastalSeg));
                EXPECT_TRUE(shared_reg.status(ModelId::CoastalSeg).load_attempted);
            }
        }
    }

    // 6. 验证独立兜底 ChopViewgenAI::load_from_resolver（未预配置 owned_registry_）通过 from_env() 继承
    //    PETIT_VISION_TELEMETRY_CAPTURE 等环境变量，同时正确覆写显式传入的 ep 与 precision_pref。
    {
        struct ScopedTelemetryEnv {
            bool had_prev = false;
            std::string prev;
            explicit ScopedTelemetryEnv(const char* val) {
                if (const char* cur = std::getenv("PETIT_VISION_TELEMETRY_CAPTURE"); cur != nullptr) {
                    had_prev = true;
                    prev = cur;
                }
#ifdef _WIN32
                (void)_putenv_s("PETIT_VISION_TELEMETRY_CAPTURE", val != nullptr ? val : "");
#else
                if (val == nullptr || val[0] == '\0') {
                    (void)unsetenv("PETIT_VISION_TELEMETRY_CAPTURE");
                } else {
                    (void)setenv("PETIT_VISION_TELEMETRY_CAPTURE", val, 1);
                }
#endif
            }
            ~ScopedTelemetryEnv() {
#ifdef _WIN32
                (void)_putenv_s("PETIT_VISION_TELEMETRY_CAPTURE", had_prev ? prev.c_str() : "");
#else
                if (had_prev) {
                    (void)setenv("PETIT_VISION_TELEMETRY_CAPTURE", prev.c_str(), 1);
                } else {
                    (void)unsetenv("PETIT_VISION_TELEMETRY_CAPTURE");
                }
#endif
            }
        } env_guard("1");

        ChopViewgenAI vg_standalone;
        std::vector<std::string> warns;
        std::string fname;
        EXPECT_TRUE(vg_standalone.load_from_resolver(
            resolver, "fp32", 2, &warns, &fname, InferenceEp::Cpu, 30.0));
        EXPECT_TRUE(vg_standalone.ready());
        EXPECT_EQ(fname, std::string("chop_viewgen_seg.onnx"));
        EXPECT_TRUE(vg_standalone.registry().config().vision_telemetry_capture);
        EXPECT_TRUE(vg_standalone.registry().telemetry_observer().is_enabled());
        EXPECT_TRUE(vg_standalone.registry().config().inference_ep == InferenceEp::Cpu);
    }
}

} // namespace

int main() {
    test_pitch_u_parsing();
    test_postprocess_5class_and_masks();
    test_rail_fit_corner_deadend_and_tiles();
    test_low_angle_masks_480x288_parity();
    test_classify_low_angle_route_end();
    test_model_registry_and_live_onnx();
    if (g_failures > 0) {
        std::cerr << "test_chop_viewgen_ai FAILED with " << g_failures << " failure(s)\n";
        return 1;
    }
    std::cout << "test_chop_viewgen_ai PASSED\n";
    return 0;
}
