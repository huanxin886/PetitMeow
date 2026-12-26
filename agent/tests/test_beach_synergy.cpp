#include "test_framework.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/fixed_fishing_helper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/probe_runner.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/water_vision.hpp"

namespace fs = std::filesystem;

namespace {

fs::path resolve_repo_resource_dir_beach() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

struct ScopedTempDirBeach {
    fs::path path;

    explicit ScopedTempDirBeach(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_beach_synergy_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }

    ~ScopedTempDirBeach() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void fill_gray_rect(petit::Image& img, int x0, int y0, int x1, int y1, std::uint8_t val) {
    const int cx0 = std::max(0, x0);
    const int cy0 = std::max(0, y0);
    const int cx1 = std::min(img.width(), x1);
    const int cy1 = std::min(img.height(), y1);
    for (int y = cy0; y < cy1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = cx0; x < cx1; ++x) {
            row[x] = val;
        }
    }
}

int count_nonzero_in_rect(const petit::ImageView& mask, int x0, int y0, int x1, int y1) {
    const int cx0 = std::max(0, x0);
    const int cy0 = std::max(0, y0);
    const int cx1 = std::min(mask.width(), x1);
    const int cy1 = std::min(mask.height(), y1);
    int cnt = 0;
    for (int y = cy0; y < cy1; ++y) {
        const std::uint8_t* row = mask.row(y);
        for (int x = cx0; x < cx1; ++x) {
            if (row[x] != 0) ++cnt;
        }
    }
    return cnt;
}

petit::CoastalSegResult make_synthetic_coastal_seg(const petit::Image& ocean_320x180,
                                                   const petit::Image& pier_320x180) {
    petit::CoastalSegResult seg{};
    seg.ocean_mask = ocean_320x180.clone();
    seg.pier_mask = pier_320x180.clone();
    const double total = static_cast<double>(ocean_320x180.width()) * static_cast<double>(ocean_320x180.height());
    seg.ocean_ratio = static_cast<double>(petit::count_nonzero(ocean_320x180.view())) / total;
    seg.pier_ratio = static_cast<double>(petit::count_nonzero(pier_320x180.view())) / total;
    seg.land_ratio = std::max(0.0, 1.0 - seg.ocean_ratio - seg.pier_ratio);
    seg.src_width = 1280;
    seg.src_height = 720;
    seg.grid_width = petit::CoastalSegmenterAI::kInputW;
    seg.grid_height = petit::CoastalSegmenterAI::kInputH;
    seg.from_onnx = true;
    return seg;
}

petit::BeachSegResult make_synthetic_beach_seg(const petit::Image& cls_320x192) {
    petit::BeachSegResult res{};
    res.class_mask = cls_320x192.clone();
    res.src_width = 1280;
    res.src_height = 720;
    res.grid_width = cls_320x192.width();
    res.grid_height = cls_320x192.height();
    res.from_onnx = true;
    int counts[4] = {0, 0, 0, 0};
    for (int y = 0; y < cls_320x192.height(); ++y) {
        const std::uint8_t* row = cls_320x192.row(y);
        for (int x = 0; x < cls_320x192.width(); ++x) {
            if (row[x] < 4u) ++counts[row[x]];
        }
    }
    const double total = static_cast<double>(cls_320x192.width()) * static_cast<double>(cls_320x192.height());
    res.other_ratio = counts[0] / total;
    res.deep_ocean_ratio = counts[1] / total;
    res.shallow_shoal_ratio = counts[2] / total;
    res.beach_sand_ratio = counts[3] / total;
    return res;
}

petit::Image make_clear_open_ocean_frame_1280x720() {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
    // 左暖干沙滩 + 右大片深蓝开阔海面（coastal_seg 稳健检出深海 >= 35%）
    img.fill_bgr(148, 184, 212);
    img.fill_rect_bgr({580, 0, 700, 720}, 202, 130, 16);
    img.fill_rect_bgr({0, 0, 1280, 90}, 225, 195, 155);
    return img;
}

petit::Image make_anemone_shoal_frame_1280x720() {
    // 仿阳光海葵浅滩：青绿/绿松石浅水底色 + 橙红海葵斑块 + 顶部暖褐礁石（无绿草）
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(178, 168, 56);
    img.fill_rect_bgr({0, 0, 1280, 120}, 82, 118, 158);
    for (int y = 200; y < 600; y += 64) {
        for (int x = 220; x < 1040; x += 88) {
            img.fill_rect_bgr({x, y, 22, 18}, 48, 122, 218);
        }
    }
    return img;
}

} // namespace

PETIT_TEST(BeachSegPreprocessAndPostprocessArgmax) {
    // 1. 预处理严格输出 [1,3,192,320] INTER_AREA RGB / 255（禁止重复 ImageNet 减均值除方差）。
    petit::Image solid(640, 360, petit::PixelFormat::BGR24, 0);
    solid.fill_bgr(51, 102, 204);
    const std::vector<float> tensor = petit::BeachSegmenterAI::preprocess_frame(solid.view());
    constexpr std::size_t kPlane =
        static_cast<std::size_t>(petit::BeachSegmenterAI::kInputW) *
        static_cast<std::size_t>(petit::BeachSegmenterAI::kInputH);
    EXPECT_EQ(tensor.size(), 3u * kPlane);
    EXPECT_NEAR(tensor[0], 204.0 / 255.0, 1e-5);          // R
    EXPECT_NEAR(tensor[kPlane], 102.0 / 255.0, 1e-5);     // G
    EXPECT_NEAR(tensor[2u * kPlane], 51.0 / 255.0, 1e-5); // B

    // 2. 4 类直接 argmax：不设 0.50 阈值、不做强制开运算（1px 浅滩/沙滩点完整保留），NaN 退回 SEG_OTHER。
    constexpr int kGW = 16;
    constexpr int kGH = 12;
    constexpr std::size_t kP = static_cast<std::size_t>(kGW * kGH);
    std::vector<float> logits(4u * kP, -1.0f);
    auto set_pixel = [&](int x, int y, float l0, float l1, float l2, float l3) {
        const std::size_t idx = static_cast<std::size_t>(y * kGW + x);
        logits[idx] = l0;
        logits[kP + idx] = l1;
        logits[2u * kP + idx] = l2;
        logits[3u * kP + idx] = l3;
    };
    for (int y = 0; y < kGH; ++y) {
        for (int x = 0; x < kGW; ++x) {
            set_pixel(x, y, 2.0f, 0.0f, 0.0f, 0.0f);
        }
    }
    // 四个类在微弱优势（softmax 概率 < 0.50）下仍应被直接 argmax 选中，且单像素不因开运算被抹除。
    set_pixel(2, 2, 0.10f, 0.15f, 0.12f, 0.11f); // class 1: DEEP_OCEAN
    set_pixel(5, 5, 0.10f, 0.11f, 0.18f, 0.12f); // class 2: SHALLOW_SHOAL (1px)
    set_pixel(9, 7, 0.10f, 0.11f, 0.12f, 0.20f); // class 3: BEACH_SAND (1px)
    set_pixel(11, 9, 0.0f, std::numeric_limits<float>::quiet_NaN(), 5.0f, 0.0f); // NaN -> SEG_OTHER

    const auto res = petit::BeachSegmenterAI::postprocess_logits(logits.data(), kGW, kGH);
    EXPECT_TRUE(res.has_value());
    EXPECT_TRUE(res->from_onnx);
    EXPECT_EQ(res->class_mask.width(), kGW);
    EXPECT_EQ(res->class_mask.height(), kGH);
    EXPECT_EQ(res->class_mask.row(0)[0], petit::kBeachSegOther);
    EXPECT_EQ(res->class_mask.row(2)[2], petit::kBeachSegDeepOcean);
    EXPECT_EQ(res->class_mask.row(5)[5], petit::kBeachSegShallowShoal);
    EXPECT_EQ(res->class_mask.row(7)[9], petit::kBeachSegBeachSand);
    EXPECT_EQ(res->class_mask.row(9)[11], petit::kBeachSegOther);
    EXPECT_NEAR(res->other_ratio + res->deep_ocean_ratio + res->shallow_shoal_ratio + res->beach_sand_ratio,
                1.0, 1e-9);
}

PETIT_TEST(BeachSegRealModelFp32Int8LegacyDirAndProbeStatus) {
    const fs::path repo_res = resolve_repo_resource_dir_beach();
    const fs::path fp32_path = repo_res / "model/coastal/beach_seg.onnx";
    const fs::path int8_path = repo_res / "model/coastal/beach_seg_int8.onnx";
    EXPECT_TRUE(fs::is_regular_file(fp32_path));
    EXPECT_TRUE(fs::is_regular_file(int8_path));
    if (!petit::OrtRuntime::instance().available()) {
        return;
    }

    petit::ResourceResolver resolver(repo_res, fs::path{});
    const petit::Image frame = make_anemone_shoal_frame_1280x720();

    // 1. enable_beach_seg 默认启用；FP32 与 INT8 均可加载推理，且在 2 核单核预算 (budget == 1) 下严守串行门禁（兼容 <=20% 与 <=50% 上限）。
    for (const char* pref : {"fp32", "int8"}) {
        petit::CoastalAiBundle bundle;
        petit::CoastalAiLoadOptions opts{};
        EXPECT_TRUE(opts.enable_beach_seg);
        opts.inference = petit::InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/0);
        opts.beach_seg_precision = pref;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
        EXPECT_FALSE(bundle.allow_parallel());
        EXPECT_TRUE(bundle.beach_seg.ready());
        EXPECT_EQ(bundle.beach_seg.intra_threads(), 1);
        EXPECT_EQ(bundle.segmenter.intra_threads(), 1);

        const auto& rep = bundle.load_report().beach_seg;
        EXPECT_TRUE(rep.ready);
        if (std::string(pref) == "fp32") {
            EXPECT_FALSE(rep.fell_back);
            EXPECT_EQ(rep.filename, std::string("beach_seg.onnx"));
            EXPECT_EQ(rep.resolved, petit::ModelPrecision::Fp32);
        } else {
            const bool old_host_opset_limit =
                rep.fell_back && rep.fallback_reason == "ort_load_failed" &&
                rep.load_error.find("ai.onnx.ml") != std::string::npos;
            if (old_host_opset_limit) {
                EXPECT_EQ(rep.filename, std::string("beach_seg.onnx"));
                EXPECT_EQ(rep.resolved, petit::ModelPrecision::Fp32);
            } else {
                EXPECT_FALSE(rep.fell_back);
                EXPECT_EQ(rep.filename, std::string("beach_seg_int8.onnx"));
                EXPECT_EQ(rep.resolved, petit::ModelPrecision::Int8);
            }
        }

        const auto seg = bundle.beach_seg.segment(frame.view());
        EXPECT_TRUE(seg.has_value());
        EXPECT_TRUE(seg->from_onnx);
        EXPECT_EQ(seg->class_mask.width(), petit::BeachSegmenterAI::kInputW);
        EXPECT_EQ(seg->class_mask.height(), petit::BeachSegmenterAI::kInputH);
        EXPECT_EQ(seg->src_width, 1280);
        EXPECT_EQ(seg->src_height, 720);
        EXPECT_NEAR(seg->other_ratio + seg->deep_ocean_ratio + seg->shallow_shoal_ratio + seg->beach_sand_ratio,
                    1.0, 1e-6);
    }

    // 2. 显式关闭 enable_beach_seg 时跳过加载。
    {
        petit::CoastalAiBundle bundle;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(2, 0);
        opts.enable_beach_seg = false;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
        EXPECT_FALSE(bundle.beach_seg.ready());
        EXPECT_FALSE(bundle.load_report().beach_seg.ready);
    }

    // 3. 兼容旧 beachcombing 目录回退加载真实 beach_seg.onnx。
    {
        ScopedTempDirBeach tmp("legacy_dir");
        const fs::path legacy_res = tmp.path / "resource";
        std::error_code ec;
        fs::create_directories(legacy_res / "model/beachcombing", ec);
        fs::copy_file(fp32_path, legacy_res / "model/beachcombing/beach_seg.onnx",
                      fs::copy_options::overwrite_existing, ec);
        EXPECT_FALSE(ec);
        petit::ResourceResolver legacy_resolver(legacy_res, fs::path{});
        petit::CoastalAiBundle bundle;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(2, 0);
        EXPECT_TRUE(bundle.load_from_resolver_with_options(legacy_resolver, opts));
        EXPECT_TRUE(bundle.beach_seg.ready());
        EXPECT_EQ(bundle.load_report().beach_seg.filename, std::string("beach_seg.onnx"));
        EXPECT_EQ(bundle.load_report().beach_seg.rel_path, std::string("beachcombing/beach_seg.onnx"));
    }

    // 4. probe_runner inspect_coastal_ai 真实上报 beach_seg 就绪与精度状态。
    {
        petit::JsonValue req = petit::JsonValue::object();
        req.set("op", "inspect_coastal_ai");
        petit::ProbeOptions popts{};
        popts.default_pi_root = repo_res.parent_path();
        const petit::ProbeResponse resp = petit::run_probe_request(req, popts);
        EXPECT_EQ(resp.exit_code, petit::kProbeExitOk);
        const auto* ai = resp.body.find("coastal_ai");
        EXPECT_TRUE(ai != nullptr && ai->is_object());
        const auto* bs_ready = ai->find("beach_seg");
        EXPECT_TRUE(bs_ready != nullptr && bs_ready->is_bool() && bs_ready->as_bool());
        const auto* models = ai->find("models");
        EXPECT_TRUE(models != nullptr && models->is_object());
        const auto* bs_meta = models->find("beach_seg");
        EXPECT_TRUE(bs_meta != nullptr && bs_meta->is_object());
        EXPECT_TRUE(bs_meta->find("ready") != nullptr && bs_meta->find("ready")->as_bool());
        const auto* prec = bs_meta->find("resolved_precision");
        EXPECT_TRUE(prec != nullptr && prec->is_string() && !prec->as_string().empty());
    }
}

PETIT_TEST(BeachSegFastPathOpenOceanSkipAndForceOverride) {
    const fs::path repo_res = resolve_repo_resource_dir_beach();
    if (!petit::OrtRuntime::instance().available() ||
        !fs::is_regular_file(repo_res / "model/coastal/coastal_seg.onnx") ||
        !fs::is_regular_file(repo_res / "model/coastal/beach_seg.onnx")) {
        return;
    }

    petit::ResourceResolver resolver(repo_res, fs::path{});
    petit::CoastalAiBundle bundle;
    petit::CoastalAiLoadOptions opts{};
    opts.inference = petit::InferenceConfig::from_cores(2, 0); // budget == 1 严守串行（兼容 <=20% 与 <=50% 上限）
    EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
    EXPECT_FALSE(bundle.allow_parallel());
    EXPECT_TRUE(bundle.segmenter.ready());
    EXPECT_TRUE(bundle.beach_seg.ready());

    const petit::CoordMapper mapper(1280, 720);

    // 1. 开阔深海帧（coastal_seg 自身已检出明确深海 >=0.22）：非赶海模式必须跳过 beach_seg（0 次调用）。
    const petit::Image open_ocean = make_clear_open_ocean_frame_1280x720();
    const petit::CoastalSceneSegment base_only =
        petit::segment_coastal_scene(open_ocean.view(), &bundle.segmenter, &mapper, true, nullptr, false);
    if (base_only.raw_deep_ocean_ratio >= 0.14 && base_only.ocean.ocean_ratio >= 0.22) {
        bundle.beach_seg.reset_inference_count();
        const petit::CoastalSceneSegment fast_skip =
            petit::segment_coastal_scene(open_ocean.view(), &bundle.segmenter, &mapper, true,
                                         &bundle.beach_seg, /*force_beach_seg=*/false);
        EXPECT_EQ(bundle.beach_seg.inference_count(), 0u);
        EXPECT_FALSE(fast_skip.used_beach_seg_onnx);

        // 2. 同帧赶海模式（force_beach_seg=true）强制串行触发 beach_seg。
        const petit::CoastalSceneSegment forced =
            petit::segment_coastal_scene(open_ocean.view(), &bundle.segmenter, &mapper, true,
                                         &bundle.beach_seg, /*force_beach_seg=*/true);
        EXPECT_EQ(bundle.beach_seg.inference_count(), 1u);
        EXPECT_TRUE(forced.used_beach_seg_onnx);
    }

    // 3. 疑难低海面非草坡帧（宽沙滩仅有极窄远海，coastal_seg 检出海面 <0.14 且非绿草坡）：非强制模式也自动按需串行触发 beach_seg。
    petit::Image low_ocean_sand(1280, 720, petit::PixelFormat::BGR24, 0);
    low_ocean_sand.fill_bgr(148, 182, 208); // 暖干沙滩（无绿草，coastal_seg 输出海面 < 0.14）
    const petit::CoastalSceneSegment low_base =
        petit::segment_coastal_scene(low_ocean_sand.view(), &bundle.segmenter, &mapper, true, nullptr, false);
    EXPECT_TRUE(low_base.raw_deep_ocean_ratio < 0.14);
    EXPECT_TRUE(low_base.inland_grass_ratio < 0.10);
    bundle.beach_seg.reset_inference_count();
    const petit::CoastalSceneSegment shoal_sc =
        petit::segment_coastal_scene(low_ocean_sand.view(), &bundle.segmenter, &mapper, true,
                                     &bundle.beach_seg, /*force_beach_seg=*/false);
    EXPECT_EQ(bundle.beach_seg.inference_count(), 1u);
    EXPECT_TRUE(shoal_sc.used_beach_seg_onnx);

    // 4. 高纯度内陆绿草坡（无深海且纯翠绿草主导、零海葵/浅水痕迹）：非强制模式快路跳过 beach_seg。
    petit::Image pure_grass(1280, 720, petit::PixelFormat::BGR24, 0);
    pure_grass.fill_bgr(40, 152, 52);
    bundle.beach_seg.reset_inference_count();
    const petit::CoastalSceneSegment grass_sc =
        petit::segment_coastal_scene(pure_grass.view(), &bundle.segmenter, &mapper, true,
                                     &bundle.beach_seg, /*force_beach_seg=*/false);
    EXPECT_EQ(bundle.beach_seg.inference_count(), 0u);
    EXPECT_FALSE(grass_sc.used_beach_seg_onnx);

    // 5. 临界无青蓝浅水 (turq_ratio == 0) 黄绿阳光海葵帧（旧 CV 误判高草）：非强制模式绝不可被快路跳过，必须放行 beach_seg 出图。
    petit::Image yellow_anemone(1280, 720, petit::PixelFormat::BGR24, 0);
    yellow_anemone.fill_bgr(86, 160, 128);
    for (int y = 180; y < 580; y += 68) {
        for (int x = 180; x < 1080; x += 96) {
            yellow_anemone.fill_rect_bgr({x, y, 22, 18}, 42, 118, 212);
        }
    }
    bundle.beach_seg.reset_inference_count();
    const petit::CoastalSceneSegment anem_sc =
        petit::segment_coastal_scene(yellow_anemone.view(), &bundle.segmenter, &mapper, true,
                                     &bundle.beach_seg, /*force_beach_seg=*/false);
    EXPECT_EQ(bundle.beach_seg.inference_count(), 1u);
    EXPECT_TRUE(anem_sc.used_beach_seg_onnx);
}

PETIT_TEST(BeachSegFourStepFusionPierAndGreenGrassAndTopology) {
    const petit::CoordMapper mapper(1280, 720);

    // ---- Step 1: 木码头硬擦除 + HUD/左右底摇杆盲区擦除 ----
    {
        petit::Image frame = make_clear_open_ocean_frame_1280x720();
        petit::Image c_ocean(320, 180, 1, 0);
        petit::Image c_pier(320, 180, 1, 0);
        fill_gray_rect(c_ocean, 200, 30, 315, 130, 255);
        fill_gray_rect(c_pier, 130, 55, 185, 115, 255);
        const auto cseg = make_synthetic_coastal_seg(c_ocean, c_pier);

        // beach_seg 无码头类，把木码头与左下/右下 HUD 摇杆区误标为 BEACH_SAND / SHALLOW_SHOAL。
        petit::Image b_cls(320, 192, 1, petit::kBeachSegOther);
        fill_gray_rect(b_cls, 200, 32, 315, 138, petit::kBeachSegDeepOcean);
        fill_gray_rect(b_cls, 125, 55, 190, 125, petit::kBeachSegBeachSand);  // 覆盖木码头
        fill_gray_rect(b_cls, 5, 135, 85, 190, petit::kBeachSegBeachSand);    // 左下摇杆 HUD 盲区
        fill_gray_rect(b_cls, 255, 145, 318, 190, petit::kBeachSegShallowShoal); // 右下按钮 HUD 盲区
        const auto bseg = make_synthetic_beach_seg(b_cls);

        const petit::CoastalSceneSegment sc =
            petit::build_coastal_scene_from_onnx_seg(frame.view(), cseg, &mapper, &bseg);
        EXPECT_TRUE(sc.used_beach_seg_onnx);
        EXPECT_TRUE(petit::count_nonzero(sc.pier_mask_small.view()) >= 2500);
        // 木码头区域内 beach_sand 与 ocean 均必须被硬清零！
        EXPECT_EQ(count_nonzero_in_rect(sc.beach_sand_mask_small.view(), 132, 57, 183, 113), 0);
        EXPECT_EQ(count_nonzero_in_rect(sc.ocean.mask_small.view(), 132, 57, 183, 113), 0);
        // 左下/右下 HUD 盲区零渗漏
        EXPECT_EQ(count_nonzero_in_rect(sc.beach_sand_mask_small.view(), 5, 130, 80, 178), 0);
        EXPECT_EQ(count_nonzero_in_rect(sc.ocean.mask_small.view(), 255, 145, 318, 178), 0);
    }

    // ---- Step 2a & 2b (deep_px >= 180): 绿草坡 0 误标 + 孤立内陆草坪拓扑剔除 ----
    {
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(148, 182, 208); // 干沙滩底色
        // 左侧亮绿草坡 [x=0..75, y=40..140] @320x192 -> 720p [x=0..300, y=150..525]
        frame.fill_rect_bgr({0, 150, 300, 375}, 40, 165, 55);
        // 右侧深蓝深海
        frame.fill_rect_bgr({880, 0, 400, 720}, 202, 130, 16);

        petit::Image c_ocean(320, 180, 1, 0);
        petit::Image c_pier(320, 180, 1, 0);
        fill_gray_rect(c_ocean, 225, 30, 315, 130, 255); // deep_px >> 180
        const auto cseg = make_synthetic_coastal_seg(c_ocean, c_pier);

        petit::Image b_cls(320, 192, 1, petit::kBeachSegOther);
        fill_gray_rect(b_cls, 225, 32, 315, 138, petit::kBeachSegDeepOcean);
        // 复现 t0606s 左侧绿草坡被 beach_seg 误标为 shallow_shoal（并附带孤立非绿内陆假浅滩）
        fill_gray_rect(b_cls, 0, 40, 75, 140, petit::kBeachSegShallowShoal);
        fill_gray_rect(b_cls, 110, 60, 140, 95, petit::kBeachSegShallowShoal); // 距深海 85px > 12px，孤立应剔除
        fill_gray_rect(b_cls, 202, 60, 222, 105, petit::kBeachSegShallowShoal); // 紧邻深海 3px <= 12px，连通应保留
        const auto bseg = make_synthetic_beach_seg(b_cls);

        const petit::CoastalSceneSegment sc =
            petit::build_coastal_scene_from_onnx_seg(frame.view(), cseg, &mapper, &bseg);
        EXPECT_TRUE(sc.used_beach_seg_onnx);
        // 左侧真绿草坡 0 浅滩、0 沙滩误标
        EXPECT_EQ(count_nonzero_in_rect(sc.beach_shoal_mask_small.view(), 0, 38, 75, 130), 0);
        EXPECT_EQ(count_nonzero_in_rect(sc.ocean.mask_small.view(), 0, 38, 75, 130), 0);
        // 孤立内陆非绿块被 25x25 桥接拓扑过滤清零
        EXPECT_EQ(count_nonzero_in_rect(sc.beach_shoal_mask_small.view(), 110, 56, 140, 90), 0);
        // 与深海桥接的真浅滩完整保留在 beach_shoal_mask_small / tidal_mask_small，且绝不污染导航深海墙 ocean.mask_small
        EXPECT_TRUE(count_nonzero_in_rect(sc.beach_shoal_mask_small.view(), 202, 56, 222, 98) >= 400);
        EXPECT_TRUE(count_nonzero_in_rect(sc.tidal_mask_small.view(), 202, 56, 222, 98) >= 400);
        EXPECT_EQ(count_nonzero_in_rect(sc.ocean.mask_small.view(), 202, 56, 222, 98), 0);
        EXPECT_TRUE(sc.ocean.used_tidal_branch);
        // 鱼影专用水域掩膜仅保留真正深海，必须严格扣除浅滩与沙滩（浅滩/沙滩不会生成鱼影）。
        const petit::OceanSegmentResult fish_oc = petit::build_fish_shadow_ocean_mask(sc);
        EXPECT_EQ(count_nonzero_in_rect(fish_oc.mask_small.view(), 202, 56, 222, 98), 0);
        EXPECT_TRUE(count_nonzero_in_rect(fish_oc.mask_small.view(), 228, 35, 310, 125) >= 6000);
        EXPECT_EQ(count_nonzero_in_rect(sc.ocean.mask_small.view(), 202, 56, 222, 98), 0);
        const petit::Image fish_excl = petit::build_coastal_non_fish_exclusion_mask(sc);
        EXPECT_TRUE(count_nonzero_in_rect(fish_excl.view(), 202, 56, 222, 98) >= 400);
    }

    // ---- Step 2b (deep_px < 180): 绿草内陆 / 夜间星草内陆 / 高 SEG_OTHER 内陆均整体拒收 shoal ----
    {
        petit::Image empty_m(320, 180, 1, 0);
        const auto cseg_empty = make_synthetic_coastal_seg(empty_m, empty_m);

        // 2b-1: 纯绿草内陆（inland_grass_ratio >= 0.24）
        petit::Image grass_frame(1280, 720, petit::PixelFormat::BGR24, 0);
        grass_frame.fill_bgr(42, 160, 54);
        petit::Image b_cls_grass(320, 192, 1, petit::kBeachSegShallowShoal);
        const auto bseg_grass = make_synthetic_beach_seg(b_cls_grass);
        const auto sc_grass =
            petit::build_coastal_scene_from_onnx_seg(grass_frame.view(), cseg_empty, &mapper, &bseg_grass);
        EXPECT_FALSE(sc_grass.ocean.used_tidal_branch);
        EXPECT_NEAR(sc_grass.ocean.ocean_ratio, 0.0, 1e-6);

        // 2b-2: 夜间青绿星草内陆（青绿草地 + 暖黄五角星斑）
        petit::Image star_grass(1280, 720, petit::PixelFormat::BGR24, 0);
        star_grass.fill_bgr(96, 108, 36); // H~84, S~170, V~108, G-R=72, B-R=60
        for (int y = 200; y < 560; y += 80) {
            for (int x = 220; x < 1060; x += 120) {
                if (std::abs(x - 640) < 120 && std::abs(y - 392) < 100) continue;
                star_grass.fill_rect_bgr({x, y, 28, 28}, 42, 178, 196); // 暖黄星斑
            }
        }
        petit::Image b_cls_star(320, 192, 1, petit::kBeachSegOther);
        fill_gray_rect(b_cls_star, 40, 35, 280, 165, petit::kBeachSegShallowShoal);
        const auto bseg_star = make_synthetic_beach_seg(b_cls_star);
        const auto sc_star =
            petit::build_coastal_scene_from_onnx_seg(star_grass.view(), cseg_empty, &mapper, &bseg_star);
        EXPECT_FALSE(sc_star.ocean.used_tidal_branch);
        EXPECT_NEAR(sc_star.ocean.ocean_ratio, 0.0, 1e-6);

        // 2b-3: 干燥岩地广场（SEG_OTHER >= 0.70，即使无草地也因 SEG_OTHER 超门限拒收假浅滩）
        petit::Image rock_plaza(1280, 720, petit::PixelFormat::BGR24, 0);
        rock_plaza.fill_bgr(110, 114, 120);
        petit::Image b_cls_rock(320, 192, 1, petit::kBeachSegOther);
        fill_gray_rect(b_cls_rock, 120, 60, 180, 110, petit::kBeachSegShallowShoal); // 仅 ~7% shoal, OTHER > 90%
        const auto bseg_rock = make_synthetic_beach_seg(b_cls_rock);
        const auto sc_rock =
            petit::build_coastal_scene_from_onnx_seg(rock_plaza.view(), cseg_empty, &mapper, &bseg_rock);
        EXPECT_FALSE(sc_rock.ocean.used_tidal_branch);
        EXPECT_NEAR(sc_rock.ocean.ocean_ratio, 0.0, 1e-6);
    }
}

PETIT_TEST(BeachSegFourStepFusionSunsetCrossVerifyShoalRescueAndHeal) {
    const petit::CoordMapper mapper(1280, 720);

    // ---- Step 3: 夕阳反光双模互证（拉回真夕阳海 + 拒绝暮色草地假海） ----
    {
        petit::Image sunset(1280, 720, petit::PixelFormat::BGR24, 0);
        sunset.fill_bgr(95, 115, 155); // 暮色陆地
        sunset.fill_rect_bgr({720, 0, 560, 720}, 62, 122, 212); // 右侧橙红夕阳反光海面

        petit::Image c_ocean(320, 180, 1, 0);
        petit::Image c_pier(320, 180, 1, 0);
        // 真夕阳海面连通域（面积 >> 80 px）
        fill_gray_rect(c_ocean, 185, 30, 310, 128, 255);
        // 左侧暮色草地假海面连通域（面积 >> 80 px，应因 beach_seg == SEG_OTHER >= 0.25 被拒）
        fill_gray_rect(c_ocean, 30, 55, 95, 115, 255);
        const auto cseg = make_synthetic_coastal_seg(c_ocean, c_pier);

        petit::Image b_cls(320, 192, 1, petit::kBeachSegOther);
        // beach_seg 在夕阳反光海面上误判为 BEACH_SAND / SHALLOW_SHOAL（SEG_OTHER == 0% < 0.25）
        fill_gray_rect(b_cls, 185, 32, 250, 136, petit::kBeachSegBeachSand);
        fill_gray_rect(b_cls, 250, 32, 310, 136, petit::kBeachSegShallowShoal);
        // 左侧暮色假海区域 beach_seg 正确输出 SEG_OTHER（100% >= 0.25）
        const auto bseg = make_synthetic_beach_seg(b_cls);

        const petit::CoastalSceneSegment sc =
            petit::build_coastal_scene_from_onnx_seg(sunset.view(), cseg, &mapper, &bseg);
        EXPECT_TRUE(sc.used_beach_seg_onnx);
        // 右侧夕阳海面被强力拉回深海，并从 sand/shoal 彻底擦除！
        EXPECT_TRUE(count_nonzero_in_rect(sc.raw_deep_mask_small.view(), 190, 35, 305, 122) >= 8000);
        EXPECT_EQ(count_nonzero_in_rect(sc.beach_sand_mask_small.view(), 190, 35, 305, 122), 0);
        EXPECT_EQ(count_nonzero_in_rect(sc.beach_shoal_mask_small.view(), 190, 35, 305, 122), 0);
        // 左侧暮色草地假海被双模互证拒绝（0 像素）！
        EXPECT_EQ(count_nonzero_in_rect(sc.ocean.mask_small.view(), 30, 55, 95, 115), 0);
    }

    // ---- Step 3b: 暮色暗灰青真深海保护（beach_seg 误标 OTHER 时绝不抹除 coastal_seg 真实深海） ----
    {
        petit::Image dusk_coast(1280, 720, petit::PixelFormat::BGR24, 0);
        dusk_coast.fill_bgr(62, 90, 61); // 暮色绿苔浅滩
        dusk_coast.fill_rect_bgr({0, 0, 1280, 320}, 73, 78, 68); // 暮色暗灰青深海 (f_04 实测 BGR=[73,78,68])

        petit::Image c_ocean(320, 180, 1, 0);
        petit::Image c_pier(320, 180, 1, 0);
        fill_gray_rect(c_ocean, 10, 26, 310, 82, 255); // coastal_seg 准确分割暮色深海
        const auto cseg = make_synthetic_coastal_seg(c_ocean, c_pier);

        petit::Image b_cls(320, 192, 1, petit::kBeachSegOther);
        // beach_seg 将暗灰青深海误标为 SEG_OTHER，仅将下半屏标为 SHALLOW_SHOAL
        fill_gray_rect(b_cls, 10, 88, 310, 175, petit::kBeachSegShallowShoal);
        const auto bseg = make_synthetic_beach_seg(b_cls);

        const petit::CoastalSceneSegment sc =
            petit::build_coastal_scene_from_onnx_seg(dusk_coast.view(), cseg, &mapper, &bseg);
        EXPECT_TRUE(sc.used_beach_seg_onnx);
        EXPECT_TRUE(sc.raw_deep_ocean_ratio >= 0.20);
        EXPECT_TRUE(count_nonzero_in_rect(sc.raw_deep_mask_small.view(), 20, 30, 300, 78) >= 10000);
    }

    // ---- Step 4a: t0263s 型满屏阳光海葵浅滩补强（严守导航深海墙零污染，浅滩进 beach_shoal_mask_small + tidal_mask_small） ----
    {
        const petit::Image shoal_frame = make_anemone_shoal_frame_1280x720();
        petit::Image empty_m(320, 180, 1, 0);
        const auto cseg_zero = make_synthetic_coastal_seg(empty_m, empty_m);

        petit::Image b_cls(320, 192, 1, petit::kBeachSegOther);
        // 60%+ 浅滩区域（有效区内 SEG_OTHER < 0.70 且无真绿草）
        fill_gray_rect(b_cls, 20, 34, 300, 170, petit::kBeachSegShallowShoal);
        const auto bseg = make_synthetic_beach_seg(b_cls);

        const petit::CoastalSceneSegment sc =
            petit::build_coastal_scene_from_onnx_seg(shoal_frame.view(), cseg_zero, &mapper, &bseg);
        EXPECT_TRUE(sc.used_beach_seg_onnx);
        EXPECT_TRUE(sc.ocean.used_tidal_branch);
        EXPECT_TRUE(sc.used_tidal_fallback);
        EXPECT_TRUE(sc.raw_deep_ocean_ratio < 0.01);
        // 导航深海墙严禁混入可涉水浅滩（feet_w / ahead_w 保持 0 零污染）
        EXPECT_NEAR(sc.ocean.ocean_ratio, 0.0, 1e-6);
        EXPECT_EQ(petit::count_nonzero(sc.ocean.mask_small.view()), 0);
        EXPECT_TRUE(sc.tidal_ratio >= 0.50);
        EXPECT_TRUE(sc.on_tidal_flat);
        EXPECT_TRUE(sc.inland_grass_ratio < 0.22);
        EXPECT_TRUE(petit::count_nonzero(sc.beach_shoal_mask_small.view()) >= 20000);
    }

    // ---- Step 4a-2: R20 Leg 3 临界无青蓝浅水 (turq_ratio == 0) 黄绿阳光海葵浅滩自证救回 ----
    // 复现左/右移导致青蓝水滑出画面、旧 CV tidal_mask 为空且旧 CV inland_grass_ratio > 0.80 的临界帧：
    // 必须打破循环依赖正确救回浅滩并压低 inland_grass_ratio < 0.22，同时确保导航 ocean.mask_small 零污染；
    // 而同场景下高饱和正翠绿草坡/纯草坪仍严格 0 误标。
    {
        petit::Image yellow_anemone(1280, 720, petit::PixelFormat::BGR24, 0);
        // 实测 t0263s 黄绿阳光海葵底色 BGR=(86, 160, 128) -> H≈45, S≈118, V≈160（旧 CV 误计为草且 turq_ratio=0）
        yellow_anemone.fill_bgr(86, 160, 128);
        for (int y = 180; y < 580; y += 68) {
            for (int x = 180; x < 1080; x += 96) {
                yellow_anemone.fill_rect_bgr({x, y, 22, 18}, 42, 118, 212); // 暖橙海葵斑点
            }
        }
        petit::Image empty_m(320, 180, 1, 0);
        const auto cseg_zero = make_synthetic_coastal_seg(empty_m, empty_m);
        // 确认融合前旧 CV 确实落入自锁态（tidal_ratio == 0 且 inland_grass_ratio >= 0.70）
        const petit::CoastalSceneSegment pre_fuse =
            petit::build_coastal_scene_from_onnx_seg(yellow_anemone.view(), cseg_zero, &mapper, nullptr);
        EXPECT_NEAR(pre_fuse.tidal_ratio, 0.0, 1e-6);
        EXPECT_TRUE(pre_fuse.inland_grass_ratio >= 0.70);

        // 模拟 beach_seg 输出大面积 SHALLOW_SHOAL（约 70% 有效区，上部留 12% 远景边缘 SEG_OTHER）
        petit::Image b_cls(320, 192, 1, petit::kBeachSegOther);
        fill_gray_rect(b_cls, 0, 50, 320, 185, petit::kBeachSegShallowShoal);
        const auto bseg = make_synthetic_beach_seg(b_cls);

        const petit::CoastalSceneSegment rescued =
            petit::build_coastal_scene_from_onnx_seg(yellow_anemone.view(), cseg_zero, &mapper, &bseg);
        EXPECT_TRUE(rescued.used_beach_seg_onnx);
        EXPECT_TRUE(rescued.ocean.used_tidal_branch);
        EXPECT_TRUE(rescued.on_tidal_flat);
        EXPECT_TRUE(rescued.tidal_ratio >= 0.55);
        EXPECT_NEAR(rescued.ocean.ocean_ratio, 0.0, 1e-6);
        EXPECT_TRUE(rescued.inland_grass_ratio < 0.22);

        // 同帧若喂给真高饱和翠绿草地（H≈57, S≈188）即便 beach_seg 输出 70% SHALLOW_SHOAL 也必须 0 误标！
        petit::Image vivid_grass(1280, 720, petit::PixelFormat::BGR24, 0);
        vivid_grass.fill_bgr(42, 160, 54);
        const petit::CoastalSceneSegment rejected =
            petit::build_coastal_scene_from_onnx_seg(vivid_grass.view(), cseg_zero, &mapper, &bseg);
        EXPECT_FALSE(rejected.on_tidal_flat);
        EXPECT_NEAR(rejected.tidal_ratio, 0.0, 1e-6);
        EXPECT_EQ(petit::count_nonzero(rejected.beach_shoal_mask_small.view()), 0);
        EXPECT_NEAR(rejected.ocean.ocean_ratio, 0.0, 1e-6);
    }

    // ---- Step 4b: heal_beach_seg_mask 暮色沙滩空洞修复 + 排斥草/深海/暗影/白浪/码头/人物 + <600px 门限 ----
    {
        constexpr int kW = 320;
        constexpr int kH = 192;
        petit::Image bgr(kW, kH, petit::PixelFormat::BGR24, 0);
        bgr.fill_bgr(145, 132, 134); // 暮色紫灰沙滩基色
        // 紧邻空洞区域：稍微偏暗的同类紫灰沙滩（|ΔL|<52, |Δa|<18, |Δb|<32）
        bgr.fill_rect_bgr({95, 65, 35, 35}, 122, 110, 114);
        // 各类排斥区（紧贴种子边缘，绝不可被填补）
        bgr.fill_rect_bgr({50, 65, 25, 35}, 40, 165, 55);   // 真绿草
        bgr.fill_rect_bgr({190, 65, 25, 35}, 210, 120, 18); // 深蓝海
        bgr.fill_rect_bgr({75, 125, 30, 20}, 18, 18, 18);   // 暗影
        bgr.fill_rect_bgr({115, 125, 30, 20}, 236, 236, 236); // 高亮白浪

        petit::Image valid(kW, kH, 1, 255);
        petit::Image excl(kW, kH, 1, 0);
        fill_gray_rect(excl, 155, 125, 185, 145, 255); // 木码头排斥区

        // 构造种子 >= 600 px（环绕中心空洞与角色区）
        petit::Image seed(kW, kH, 1, 0);
        fill_gray_rect(seed, 75, 50, 190, 125, 255);
        fill_gray_rect(seed, 95, 65, 130, 100, 0);   // 挖出暮色沙滩空洞
        fill_gray_rect(seed, 148, 99, 172, 123, 0);  // 挖出角色剪影区 (160, 111)
        EXPECT_TRUE(petit::count_nonzero(seed.view()) >= 600);

        const petit::Image healed =
            petit::heal_beach_seg_mask(bgr.view(), seed.view(), valid.view(), excl.view(), false);
        // 暮色沙滩空洞成功填补
        EXPECT_TRUE(count_nonzero_in_rect(healed.view(), 98, 68, 127, 97) >= 600);
        // 排斥项全部严格 0 误填：绿草、深蓝海、暗影、白浪、木码头、角色剪影中心
        EXPECT_EQ(count_nonzero_in_rect(healed.view(), 50, 65, 75, 100), 0);
        EXPECT_EQ(count_nonzero_in_rect(healed.view(), 190, 65, 215, 100), 0);
        EXPECT_EQ(count_nonzero_in_rect(healed.view(), 75, 125, 105, 145), 0);
        EXPECT_EQ(count_nonzero_in_rect(healed.view(), 115, 125, 145, 145), 0);
        EXPECT_EQ(count_nonzero_in_rect(healed.view(), 155, 125, 185, 145), 0);
        EXPECT_EQ(healed.row(111)[160], 0);

        // seed < 600 px 时严禁触发空洞修复
        petit::Image small_seed(kW, kH, 1, 0);
        fill_gray_rect(small_seed, 75, 65, 95, 85, 255); // 400 px < 600
        const petit::Image not_healed =
            petit::heal_beach_seg_mask(bgr.view(), small_seed.view(), valid.view(), excl.view(), false);
        EXPECT_EQ(petit::count_nonzero(not_healed.view()), 400);
    }
}

PETIT_TEST(CoastalFishMaskAndGateRejectShoalAndSandAllowDeepSeaAndInland) {
    const petit::CoordMapper mapper(1280, 720);

    auto make_box = [](double cx, double cy, double w, double h, double score = 0.86) {
        petit::FishDetBox b{};
        b.x1 = cx - w * 0.5;
        b.y1 = cy - h * 0.5;
        b.x2 = cx + w * 0.5;
        b.y2 = cy + h * 0.5;
        b.score = score;
        return b;
    };

    // 1. 构造含 沙滩(x:0..120) + 浅滩(x:120..180) + 纯深海(x:180..320) 的海钓场景
    //    （320x180 对应 1280x720 的 x:0..480 沙滩, 480..720 浅滩, 720..1280 深海）。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_rect_bgr({0, 0, 480, 720}, 152, 188, 212);     // 暖沙滩
    frame.fill_rect_bgr({480, 0, 240, 720}, 168, 198, 52);    // 青绿浅滩
    frame.fill_rect_bgr({720, 0, 560, 720}, 190, 118, 24);    // 深蓝海面

    petit::CoastalSceneSegment sc{};
    sc.from_onnx = true;
    sc.used_coastal_seg_onnx = true;
    sc.used_beach_seg_onnx = true;
    sc.ocean.from_onnx = true;
    sc.ocean.mask_small = petit::Image(320, 180, 1, 0);
    fill_gray_rect(sc.ocean.mask_small, 180, 20, 315, 160, 255);
    // 故意让 raw_deep 与浅滩局部重叠，验证 build_fish_shadow_ocean_mask 严格扣除浅滩与沙滩。
    sc.raw_deep_mask_small = petit::Image(320, 180, 1, 0);
    fill_gray_rect(sc.raw_deep_mask_small, 170, 20, 315, 160, 255);
    sc.raw_deep_ocean_ratio = 0.40;
    sc.ocean.ocean_ratio = 0.38;

    sc.beach_sand_mask_small = petit::Image(320, 180, 1, 0);
    fill_gray_rect(sc.beach_sand_mask_small, 0, 20, 120, 160, 255);
    sc.beach_shoal_mask_small = petit::Image(320, 180, 1, 0);
    fill_gray_rect(sc.beach_shoal_mask_small, 120, 20, 180, 160, 255);
    sc.tidal_mask_small = sc.beach_shoal_mask_small.clone();
    sc.pier_mask_small = petit::Image(320, 180, 1, 0);

    const petit::OceanSegmentResult fish_ocean = petit::build_fish_shadow_ocean_mask(sc);
    const petit::Image excl = petit::build_coastal_non_fish_exclusion_mask(sc, frame.view(), &mapper);

    // 浅滩和沙滩在鱼影水域掩膜中必须为 0，深海区域完整保留。
    EXPECT_EQ(count_nonzero_in_rect(fish_ocean.mask_small.view(), 0, 20, 120, 160), 0);
    EXPECT_EQ(count_nonzero_in_rect(fish_ocean.mask_small.view(), 120, 20, 180, 160), 0);
    EXPECT_TRUE(count_nonzero_in_rect(fish_ocean.mask_small.view(), 182, 22, 312, 158) >= 15000);
    EXPECT_TRUE(count_nonzero_in_rect(excl.view(), 0, 20, 120, 160) >= 14000);
    EXPECT_TRUE(count_nonzero_in_rect(excl.view(), 120, 20, 180, 160) >= 7000);

    // segment_fish_water_candidates 传入排斥掩膜时绝不能把青绿浅滩补回鱼影水域。
    const petit::Image cand_water =
        petit::segment_fish_water_candidates(frame.view(), &fish_ocean, &mapper, excl.view());
    EXPECT_EQ(count_nonzero_in_rect(cand_water.view(), 120, 20, 180, 160), 0);
    EXPECT_EQ(count_nonzero_in_rect(cand_water.view(), 0, 20, 120, 160), 0);

    // 2. 鱼影水域门禁：浅滩/沙滩/浅滩边界鱼影全判无鱼（不可被 6px 容差或 hollow 救活），深海真鱼正常通过。
    const auto g_sand = petit::evaluate_fish_water_gate(
        make_box(260, 340, 56, 26, 0.91), 1280, 720, 1.0,
        fish_ocean.mask_small.view(), sc.pier_mask_small.view(), nullptr, 6.0, false, false, excl.view());
    EXPECT_FALSE(g_sand.passed);
    EXPECT_TRUE(g_sand.rejected_by_exclusion);

    const auto g_shoal = petit::evaluate_fish_water_gate(
        make_box(600, 340, 56, 26, 0.92), 1280, 720, 1.0,
        fish_ocean.mask_small.view(), sc.pier_mask_small.view(), nullptr, 6.0, false, false, excl.view());
    EXPECT_FALSE(g_shoal.passed);
    EXPECT_TRUE(g_shoal.rejected_by_exclusion);
    EXPECT_FALSE(g_shoal.rescued_hollow_in_water);

    // 紧贴深海边界的浅滩边缘假鱼（中心落在浅滩内仅距深海 2px）也必须被排斥。
    const auto g_shoal_edge = petit::evaluate_fish_water_gate(
        make_box(716, 340, 56, 26, 0.93), 1280, 720, 1.0,
        fish_ocean.mask_small.view(), sc.pier_mask_small.view(), nullptr, 6.0, false, false, excl.view());
    EXPECT_FALSE(g_shoal_edge.passed);
    EXPECT_TRUE(g_shoal_edge.rejected_by_exclusion);

    // 深海真鱼影正常通过。
    const auto g_deep = petit::evaluate_fish_water_gate(
        make_box(960, 340, 60, 28, 0.80), 1280, 720, 1.0,
        fish_ocean.mask_small.view(), sc.pier_mask_small.view(), nullptr, 6.0, false, false, excl.view());
    EXPECT_TRUE(g_deep.passed);
    EXPECT_FALSE(g_deep.rejected_by_exclusion);

    // 即使四面环海的空洞恰好标在浅滩排斥区，也绝不被 rescued_hollow_in_water 救活。
    petit::Image hollow_deep = fish_ocean.mask_small.clone();
    petit::Image hollow_shoal_excl = excl.clone();
    fill_gray_rect(hollow_deep, 236, 80, 244, 88, 0);
    fill_gray_rect(hollow_shoal_excl, 236, 80, 244, 88, 255);
    const auto g_hollow_shoal = petit::evaluate_fish_water_gate(
        make_box(960, 336, 48, 24, 0.90), 1280, 720, 1.0,
        hollow_deep.view(), sc.pier_mask_small.view(), nullptr, 6.0, false, false, hollow_shoal_excl.view());
    EXPECT_FALSE(g_hollow_shoal.passed);
    EXPECT_FALSE(g_hollow_shoal.rescued_hollow_in_water);
    EXPECT_TRUE(g_hollow_shoal.rejected_by_exclusion);

    // 端到端 filter_onnx_fish_boxes：混合沙滩假鱼 + 浅滩假鱼 + 深海真鱼，仅保留深海真鱼。
    const std::vector<petit::FishDetBox> mixed = {
        make_box(260, 340, 56, 26, 0.91), // 沙滩 -> 拒
        make_box(600, 340, 56, 26, 0.92), // 浅滩 -> 拒
        make_box(716, 340, 56, 26, 0.93), // 浅滩边缘 -> 拒
        make_box(960, 340, 60, 28, 0.80), // 深海真鱼 -> 通过
    };
    const auto kept = petit::filter_onnx_fish_boxes(
        frame.view(), mapper, mixed, fish_ocean.mask_small.view(), sc.pier_mask_small.view(),
        std::nullopt, "all", 55.0, 585.0, 6.0, false, false, 410.0, excl.view());
    EXPECT_EQ(kept.size(), std::size_t{1});
    EXPECT_NEAR(kept.front().cx, 960, 4);

    // 3. 无 beach_seg 场景（仅 coastal_seg + 暖沙滩帧像素）：排斥掩膜自动兜底拒掉沙滩鱼影，且不误伤深海真鱼。
    {
        petit::CoastalSceneSegment no_bseg = sc;
        no_bseg.used_beach_seg_onnx = false;
        no_bseg.beach_sand_mask_small = {};
        no_bseg.beach_shoal_mask_small = {};
        const petit::Image fallback_excl =
            petit::build_coastal_non_fish_exclusion_mask(no_bseg, frame.view(), &mapper);
        // 扣除左上 HUD (x<84,y<61) 与左下摇杆 (x<98,y>=101) 后，(20,30,110,150) 理论最大非 HUD 有效面积约 4980px。
        EXPECT_TRUE(count_nonzero_in_rect(fallback_excl.view(), 20, 30, 110, 150) >= 4200);
        EXPECT_TRUE(count_nonzero_in_rect(fallback_excl.view(), 4, 64, 116, 98) >= 3400);
        const auto kept_no_bseg = petit::filter_onnx_fish_boxes(
            frame.view(), mapper, mixed, fish_ocean.mask_small.view(), no_bseg.pier_mask_small.view(),
            std::nullopt, "all", 55.0, 585.0, 6.0, false, false, 410.0, fallback_excl.view());
        EXPECT_EQ(kept_no_bseg.size(), std::size_t{1});
        EXPECT_NEAR(kept_no_bseg.front().cx, 960, 4);
    }

    // 4. 内陆鱼塘/河流与星空街市运河路径（不传海钓排斥掩膜或 bazaar_layout=true）不受影响。
    {
        petit::Image inland_water(320, 180, 1, 0);
        fill_gray_rect(inland_water, 80, 40, 240, 140, 255);
        const std::vector<petit::FishDetBox> inland_boxes = {make_box(640, 320, 56, 26, 0.78)};
        const auto inland_kept = petit::filter_onnx_fish_boxes(
            frame.view(), mapper, inland_boxes, inland_water.view(), {},
            std::nullopt, "all", 55.0, 640.0, 22.0, false, false, 410.0);
        EXPECT_EQ(inland_kept.size(), std::size_t{1});

        const auto bazaar_kept = petit::filter_onnx_fish_boxes(
            frame.view(), mapper, inland_boxes, inland_water.view(), {},
            std::nullopt, "all", 100.0, 600.0, 0.0, true, true, 445.0, excl.view());
        EXPECT_EQ(bazaar_kept.size(), std::size_t{1});
    }

    // 5. 定点海钓场景构造时自动缓存基于当帧 frame_bgr 的 non_fish_exclusion_mask_small，
    //    确保无 beach_seg 帧下瞄准期局部裁窗与初检/重检的暖沙滩排斥口径 100% 一致。
    {
        petit::CoordMapper mutable_mapper(1280, 720);
        petit::TaskContext fixed_ctx{};
        fixed_ctx.mapper = &mutable_mapper;
        const petit::FixedWaterScene fscene = petit::detect_fixed_spot_scene_only(
            fixed_ctx, frame.view(), /*use_onnx=*/false, petit::FixedWaterKind::Ocean);
        EXPECT_EQ(fscene.kind, petit::FixedWaterKind::Ocean);
        EXPECT_FALSE(fscene.non_fish_exclusion_mask_small.empty());
        EXPECT_TRUE(count_nonzero_in_rect(fscene.non_fish_exclusion_mask_small.view(), 20, 30, 110, 150) >= 4200);
        EXPECT_TRUE(count_nonzero_in_rect(fscene.non_fish_exclusion_mask_small.view(), 4, 64, 116, 98) >= 3400);
        EXPECT_EQ(count_nonzero_in_rect(fscene.non_fish_exclusion_mask_small.view(), 210, 40, 300, 140), 0);
    }
}

PETIT_TEST(BeachSegSynergySingleResizeReuseAndEquivalence) {
    const petit::CoordMapper mapper(1280, 720);

    // 构造涵盖深海 + 夕阳反光 + 浅滩 + 干滩空洞 + 绿草坡 + 木码头的复杂 1280x720 场景。
    petit::Image frame_bgr(1280, 720, petit::PixelFormat::BGR24, 0);
    frame_bgr.fill_bgr(148, 182, 208);                        // 暖干沙滩
    frame_bgr.fill_rect_bgr({0, 150, 260, 360}, 40, 165, 55); // 左侧真绿草坡
    frame_bgr.fill_rect_bgr({720, 0, 560, 720}, 202, 130, 16); // 右侧深海
    frame_bgr.fill_rect_bgr({620, 220, 120, 220}, 178, 168, 56); // 浅滩带
    frame_bgr.fill_rect_bgr({380, 240, 100, 100}, 134, 168, 194); // 沙滩空洞内微暗暖沙

    // 同内容 BGRA32 输入，验证免整图 to_bgr24 拷贝路径结果逐像素一致。
    petit::Image frame_bgra(1280, 720, petit::PixelFormat::BGRA32, 255);
    for (int y = 0; y < 720; ++y) {
        const std::uint8_t* src = frame_bgr.row(y);
        std::uint8_t* dst = frame_bgra.row(y);
        for (int x = 0; x < 1280; ++x) {
            dst[x * 4 + 0] = src[x * 3 + 0];
            dst[x * 4 + 1] = src[x * 3 + 1];
            dst[x * 4 + 2] = src[x * 3 + 2];
            dst[x * 4 + 3] = 255;
        }
    }

    petit::Image c_ocean(320, 180, 1, 0);
    petit::Image c_pier(320, 180, 1, 0);
    fill_gray_rect(c_ocean, 180, 25, 315, 135, 255);
    fill_gray_rect(c_pier, 120, 110, 155, 145, 255);
    const auto cseg = make_synthetic_coastal_seg(c_ocean, c_pier);

    petit::Image b_cls(320, 192, 1, petit::kBeachSegOther);
    fill_gray_rect(b_cls, 180, 26, 315, 144, petit::kBeachSegDeepOcean);
    fill_gray_rect(b_cls, 155, 58, 180, 118, petit::kBeachSegShallowShoal);
    fill_gray_rect(b_cls, 65, 35, 155, 145, petit::kBeachSegBeachSand);
    fill_gray_rect(b_cls, 95, 64, 120, 90, petit::kBeachSegOther);       // 干滩空洞待 Lab 修复
    fill_gray_rect(b_cls, 0, 40, 65, 136, petit::kBeachSegShallowShoal); // 绿草坡误标浅滩待清除
    const auto bseg = make_synthetic_beach_seg(b_cls);

    const auto sc_bgr = petit::build_coastal_scene_from_onnx_seg(frame_bgr.view(), cseg, &mapper, &bseg);
    const auto sc_bgra = petit::build_coastal_scene_from_onnx_seg(frame_bgra.view(), cseg, &mapper, &bseg);

    // 绑定 ScopedFramePerception 并预热 320x192 缓存，验证融合过程零额外 320x192 整图缩放且结果完全一致。
    petit::perception::FramePerception fp{};
    fp.reset_for_frame(frame_bgr.view(), 42u);
    {
        auto pre = fp.get_resized_area(petit::BeachSegmenterAI::kInputW, petit::BeachSegmenterAI::kInputH);
        EXPECT_TRUE(pre.ok());
    }
    const auto hits_before = fp.stats().resize_cache_hits;
    const auto misses_before = fp.stats().resize_cache_misses;
    petit::CoastalSceneSegment sc_cached{};
    {
        petit::perception::onnx::ScopedFramePerception scope(fp, /*detach_on_exit=*/true);
        sc_cached = petit::build_coastal_scene_from_onnx_seg(frame_bgr.view(), cseg, &mapper, &bseg);
    }
    EXPECT_TRUE(fp.stats().resize_cache_hits > hits_before);
    EXPECT_EQ(fp.stats().resize_cache_misses, misses_before);

    auto expect_mask_identical = [](const petit::Image& a, const petit::Image& b) {
        EXPECT_EQ(a.width(), b.width());
        EXPECT_EQ(a.height(), b.height());
        EXPECT_EQ(a.channels(), b.channels());
        int diff = 0;
        for (int y = 0; y < a.height(); ++y) {
            const std::uint8_t* ra = a.row(y);
            const std::uint8_t* rb = b.row(y);
            for (int x = 0; x < a.width(); ++x) {
                if (ra[x] != rb[x]) ++diff;
            }
        }
        EXPECT_EQ(diff, 0);
    };

    // BGR24、BGRA32 与 FramePerception 复用路径三者掩码与比例严格一致。
    expect_mask_identical(sc_bgr.ocean.mask_small, sc_bgra.ocean.mask_small);
    expect_mask_identical(sc_bgr.beach_shoal_mask_small, sc_bgra.beach_shoal_mask_small);
    expect_mask_identical(sc_bgr.beach_sand_mask_small, sc_bgra.beach_sand_mask_small);
    expect_mask_identical(sc_bgr.tidal_mask_small, sc_bgra.tidal_mask_small);
    expect_mask_identical(sc_bgr.ocean.mask_small, sc_cached.ocean.mask_small);
    expect_mask_identical(sc_bgr.beach_shoal_mask_small, sc_cached.beach_shoal_mask_small);
    expect_mask_identical(sc_bgr.beach_sand_mask_small, sc_cached.beach_sand_mask_small);
    expect_mask_identical(sc_bgr.tidal_mask_small, sc_cached.tidal_mask_small);
    EXPECT_NEAR(sc_bgr.raw_deep_ocean_ratio, sc_bgra.raw_deep_ocean_ratio, 1e-9);
    EXPECT_NEAR(sc_bgr.beach_sand_ratio, sc_bgra.beach_sand_ratio, 1e-9);
    EXPECT_NEAR(sc_bgr.inland_grass_ratio, sc_bgra.inland_grass_ratio, 1e-9);
    EXPECT_NEAR(sc_bgr.beach_sand_ratio, sc_cached.beach_sand_ratio, 1e-9);

    // 融合语义关键不变量校验：草坡清零、干滩空洞已修复、木码头清零、深海与浅滩完整保留。
    EXPECT_EQ(count_nonzero_in_rect(sc_bgr.beach_shoal_mask_small.view(), 0, 38, 62, 128), 0);
    EXPECT_EQ(count_nonzero_in_rect(sc_bgr.beach_sand_mask_small.view(), 122, 112, 152, 142), 0);
    EXPECT_TRUE(count_nonzero_in_rect(sc_bgr.beach_sand_mask_small.view(), 96, 62, 118, 82) >= 250);
    EXPECT_TRUE(count_nonzero_in_rect(sc_bgr.beach_shoal_mask_small.view(), 156, 56, 178, 108) >= 700);
    EXPECT_TRUE(count_nonzero_in_rect(sc_bgr.ocean.mask_small.view(), 185, 30, 310, 128) >= 9000);
}
