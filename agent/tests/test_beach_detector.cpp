#include "test_framework.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "petit/beach_vision.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/probe_runner.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/water_vision.hpp"

namespace fs = std::filesystem;

namespace {

fs::path resolve_repo_resource_dir_bdet() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

struct ScopedTempDirBdet {
    fs::path path;

    explicit ScopedTempDirBdet(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_beach_det_" + tag + "_" + std::to_string(stamp));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }

    ~ScopedTempDirBdet() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void fill_mask_box(petit::Image& mask, int x0, int y0, int x1, int y1, std::uint8_t val = 255) {
    const int cx0 = std::max(0, x0);
    const int cy0 = std::max(0, y0);
    const int cx1 = std::min(mask.width(), x1);
    const int cy1 = std::min(mask.height(), y1);
    for (int y = cy0; y < cy1; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = cx0; x < cx1; ++x) {
            row[x] = val;
        }
    }
}

petit::BeachDetection make_det(int cls, float conf, double cx, double cy, double w = 60.0, double h = 48.0) {
    petit::BeachDetection d{};
    d.class_id = cls;
    d.confidence = conf;
    d.x1 = cx - w * 0.5;
    d.y1 = cy - h * 0.5;
    d.x2 = cx + w * 0.5;
    d.y2 = cy + h * 0.5;
    d.warning_class_id = petit::is_beach_lobster_warning(cls) ? cls : -1;
    return d;
}

} // namespace

PETIT_TEST(BeachDetLetterboxCropDecodeYolo15AndNms) {
    // 1. letterbox_bgr(fill=114) + RGB/255 严格校验（全图 960x544 与裁图 384x384）。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(51, 102, 204);
    petit::BeachLetterboxMeta meta{};
    const std::vector<float> t_full = petit::BeachDetectorAI::letterbox_bgr(frame.view(), 960, 544, &meta);
    constexpr std::size_t kFullPlane = 960u * 544u;
    EXPECT_EQ(t_full.size(), 3u * kFullPlane);
    EXPECT_EQ(meta.resized_w, 960);
    EXPECT_EQ(meta.resized_h, 540);
    EXPECT_EQ(meta.pad_x, 0);
    EXPECT_EQ(meta.pad_y, 2);
    // 顶行 pad 必须是 114/255
    EXPECT_NEAR(t_full[0], 114.0 / 255.0, 1e-5);
    EXPECT_NEAR(t_full[kFullPlane], 114.0 / 255.0, 1e-5);
    // 中央有效区必须是 RGB / 255
    const std::size_t mid_idx = 272u * 960u + 480u;
    EXPECT_NEAR(t_full[mid_idx], 204.0 / 255.0, 1e-5);
    EXPECT_NEAR(t_full[kFullPlane + mid_idx], 102.0 / 255.0, 1e-5);
    EXPECT_NEAR(t_full[2u * kFullPlane + mid_idx], 51.0 / 255.0, 1e-5);

    // 2. compute_crop_rect: side = clamp(crop_size, 128, min(w, h)) 及四边夹取。
    const petit::Rect r_mid = petit::BeachDetectorAI::compute_crop_rect(1280, 720, {640, 360}, 512);
    EXPECT_EQ(r_mid.w, 512);
    EXPECT_EQ(r_mid.h, 512);
    EXPECT_EQ(r_mid.x, 384);
    EXPECT_EQ(r_mid.y, 104);

    const petit::Rect r_tl = petit::BeachDetectorAI::compute_crop_rect(1280, 720, {20, 30}, 512);
    EXPECT_EQ(r_tl.x, 0);
    EXPECT_EQ(r_tl.y, 0);
    EXPECT_EQ(r_tl.w, 512);

    const petit::Rect r_br = petit::BeachDetectorAI::compute_crop_rect(1280, 720, {1270, 710}, 512);
    EXPECT_EQ(r_br.x, 1280 - 512);
    EXPECT_EQ(r_br.y, 720 - 512);

    const petit::Rect r_lo = petit::BeachDetectorAI::compute_crop_rect(1280, 720, {640, 360}, 64);
    EXPECT_EQ(r_lo.w, 128);
    const petit::Rect r_hi = petit::BeachDetectorAI::compute_crop_rect(1280, 720, {640, 360}, 1024);
    EXPECT_EQ(r_hi.w, 720);

    // 3. decode_yolo15([1, 19, N], nms_iou=0.45f) 含裁窗坐标回加 (cx0, cy0)、同类 NMS、异类保留与 {6,9} 预警标注。
    petit::BeachLetterboxMeta crop_meta{};
    crop_meta.input_w = 384;
    crop_meta.input_h = 384;
    crop_meta.resized_w = 384;
    crop_meta.resized_h = 384;
    crop_meta.pad_x = 0;
    crop_meta.pad_y = 0;
    crop_meta.scale = 384.0 / 512.0; // 0.75
    crop_meta.src_w = 512;
    crop_meta.src_h = 512;
    crop_meta.offset_x = 300;
    crop_meta.offset_y = 100;
    crop_meta.clip_w = 1280;
    crop_meta.clip_h = 720;

    constexpr int kN = 5;
    std::vector<float> raw(19u * kN, 0.0f);
    auto set_anchor = [&](int i, float cx, float cy, float bw, float bh, int cls, float score) {
        raw[0 * kN + i] = cx;
        raw[1 * kN + i] = cy;
        raw[2 * kN + i] = bw;
        raw[3 * kN + i] = bh;
        raw[(4 + cls) * kN + i] = score;
    };
    // 锚点 0: class 9 (clawed_lobster_raised) 0.88 @ crop(192, 192) -> full(300+256=556, 100+256=356)
    set_anchor(0, 192.0f, 192.0f, 60.0f, 45.0f, petit::kBeachClassClawedLobsterRaised, 0.88f);
    // 锚点 1: 与锚点 0 高度重叠的同类 class 9 (0.65) -> 应被 NMS 抑制
    set_anchor(1, 194.0f, 193.0f, 60.0f, 45.0f, petit::kBeachClassClawedLobsterRaised, 0.65f);
    // 锚点 2: 同位置异类 class 6 (langoustine_front) 0.72 -> 异类不互斥，保留并标 warning_class_id=6
    set_anchor(2, 192.0f, 192.0f, 54.0f, 42.0f, petit::kBeachClassLangoustineFront, 0.72f);
    // 锚点 3: 低置信度 class 0 (0.18 < 0.25) -> 被过滤
    set_anchor(3, 80.0f, 80.0f, 30.0f, 30.0f, petit::kBeachClassShrimp, 0.18f);
    // 锚点 4: class 14 (reef_rock) 0.80 -> 保留，warning_class_id == -1
    set_anchor(4, 300.0f, 90.0f, 48.0f, 36.0f, petit::kBeachClassReefRock, 0.80f);

    const auto dets = petit::BeachDetectorAI::decode_yolo15(raw.data(), {1, 19, kN}, crop_meta, 0.25f, 0.45f);
    EXPECT_EQ(static_cast<int>(dets.size()), 3);
    EXPECT_EQ(dets[0].class_id, petit::kBeachClassClawedLobsterRaised);
    EXPECT_EQ(dets[0].warning_class_id, petit::kBeachClassClawedLobsterRaised);
    EXPECT_NEAR(dets[0].cx(), 556.0, 1.0);
    EXPECT_NEAR(dets[0].cy(), 356.0, 1.0);
    EXPECT_NEAR(dets[0].width(), 80.0, 1.0);
    EXPECT_EQ(dets[1].class_id, petit::kBeachClassReefRock);
    EXPECT_EQ(dets[1].warning_class_id, -1);
    EXPECT_EQ(dets[2].class_id, petit::kBeachClassLangoustineFront);
    EXPECT_EQ(dets[2].warning_class_id, petit::kBeachClassLangoustineFront);
}

PETIT_TEST(BeachDetRealModelsFp32Int8DynamicShapeLazyLoadAndProbe) {
    const fs::path repo_res = resolve_repo_resource_dir_bdet();
    const fs::path full_fp32 = repo_res / "model/detect/beachcombing/beachcombing_det.onnx";
    const fs::path full_int8 = repo_res / "model/detect/beachcombing/beachcombing_det_int8.onnx";
    const fs::path crop_fp32 = repo_res / "model/detect/beachcombing/beachcombing_det_crop.onnx";
    const fs::path crop_int8 = repo_res / "model/detect/beachcombing/beachcombing_det_crop_int8.onnx";
    EXPECT_TRUE(fs::is_regular_file(full_fp32));
    EXPECT_TRUE(fs::is_regular_file(full_int8));
    EXPECT_TRUE(fs::is_regular_file(crop_fp32));
    EXPECT_TRUE(fs::is_regular_file(crop_int8));
    if (!petit::OrtRuntime::instance().available()) {
        return;
    }

    petit::ResourceResolver resolver(repo_res, fs::path{});
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(148, 182, 210);
    frame.fill_rect_bgr({700, 0, 580, 720}, 200, 130, 18);

    // 1. 真实加载 FP32 与 INT8（含动态读取输入尺寸 960x544 / 384x384 与 2 核单核 budget == 1 线程门禁，兼容 <=20% 与 <=50% 上限）。
    for (const char* pref : {"fp32", "int8"}) {
        petit::CoastalAiBundle bundle;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/0); // budget == 1
        opts.beachcombing_det_precision = pref;
        opts.beachcombing_det_crop_precision = pref;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
        EXPECT_FALSE(bundle.allow_parallel());
        EXPECT_TRUE(bundle.beach_det.ready());
        EXPECT_TRUE(bundle.beach_crop_det.ready());
        EXPECT_EQ(bundle.beach_det.intra_threads(), 1);
        EXPECT_EQ(bundle.beach_crop_det.intra_threads(), 1);
        EXPECT_EQ(bundle.beach_det.input_width(), 960);
        EXPECT_EQ(bundle.beach_det.input_height(), 544);
        EXPECT_EQ(bundle.beach_crop_det.input_width(), 384);
        EXPECT_EQ(bundle.beach_crop_det.input_height(), 384);

        auto check_rep = [&](const petit::CoastalAiModelLoadStatus& rep, const std::string& stem) {
            EXPECT_TRUE(rep.ready);
            if (std::string(pref) == "fp32") {
                EXPECT_FALSE(rep.fell_back);
                EXPECT_EQ(rep.filename, stem + ".onnx");
                EXPECT_EQ(rep.resolved, petit::ModelPrecision::Fp32);
            } else {
                const bool old_host_opset_limit =
                    rep.fell_back && rep.fallback_reason == "ort_load_failed" &&
                    rep.load_error.find("ai.onnx.ml") != std::string::npos;
                if (old_host_opset_limit) {
                    EXPECT_EQ(rep.filename, stem + ".onnx");
                    EXPECT_EQ(rep.resolved, petit::ModelPrecision::Fp32);
                } else {
                    EXPECT_FALSE(rep.fell_back);
                    EXPECT_EQ(rep.filename, stem + "_int8.onnx");
                    EXPECT_EQ(rep.resolved, petit::ModelPrecision::Int8);
                }
            }
        };
        check_rep(bundle.load_report().beachcombing_det, "beachcombing_det");
        check_rep(bundle.load_report().beachcombing_det_crop, "beachcombing_det_crop");

        // 真实推理端到端不崩溃且输出坐标均落于原图边界内
        const auto d_full = bundle.beach_det.detect(frame.view(), 0.25f);
        for (const auto& d : d_full) {
            EXPECT_TRUE(d.class_id >= 0 && d.class_id < 15);
            EXPECT_TRUE(d.x1 >= 0.0 && d.x2 <= 1280.0 && d.y1 >= 0.0 && d.y2 <= 720.0);
        }
        const auto d_crop = bundle.beach_crop_det.detect_crop(frame.view(), {640, 360}, 512, 0.25f);
        for (const auto& d : d_crop) {
            EXPECT_TRUE(d.class_id >= 0 && d.class_id < 15);
            EXPECT_TRUE(d.x1 >= 0.0 && d.x2 <= 1280.0 && d.y1 >= 0.0 && d.y2 <= 720.0);
        }
    }

    // 2. 懒加载支持：load_beachcombing_detectors=false 初始不打开 ORT 会话，首次赶海再按同一预算懒加载。
    {
        petit::CoastalAiBundle bundle;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(2, 0);
        opts.load_beachcombing_detectors = false;
        EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
        EXPECT_FALSE(bundle.beach_det.ready());
        EXPECT_FALSE(bundle.beach_crop_det.ready());
        EXPECT_FALSE(bundle.load_report().beachcombing_det.ready);
        EXPECT_FALSE(bundle.load_report().beachcombing_det_crop.ready);

        EXPECT_TRUE(bundle.ensure_beachcombing_detectors_loaded(resolver));
        EXPECT_TRUE(bundle.beach_det.ready());
        EXPECT_TRUE(bundle.beach_crop_det.ready());
        EXPECT_EQ(bundle.beach_det.intra_threads(), 1);
        EXPECT_EQ(bundle.beach_crop_det.intra_threads(), 1);
        EXPECT_TRUE(bundle.load_report().beachcombing_det.ready);
        EXPECT_TRUE(bundle.load_report().beachcombing_det_crop.ready);
    }

    // 3. 兼容旧 beachcombing 目录回退加载双检测器。
    {
        ScopedTempDirBdet tmp("legacy_det");
        const fs::path leg_res = tmp.path / "resource";
        std::error_code ec;
        fs::create_directories(leg_res / "model/beachcombing", ec);
        fs::copy_file(full_fp32, leg_res / "model/beachcombing/beachcombing_det.onnx",
                      fs::copy_options::overwrite_existing, ec);
        fs::copy_file(crop_fp32, leg_res / "model/beachcombing/beachcombing_det_crop.onnx",
                      fs::copy_options::overwrite_existing, ec);
        EXPECT_FALSE(ec);

        petit::ResourceResolver leg_resolver(leg_res, fs::path{});
        petit::CoastalAiBundle bundle;
        petit::CoastalAiLoadOptions opts{};
        opts.inference = petit::InferenceConfig::from_cores(2, 0);
        EXPECT_TRUE(bundle.load_from_resolver_with_options(leg_resolver, opts));
        EXPECT_TRUE(bundle.beach_det.ready());
        EXPECT_TRUE(bundle.beach_crop_det.ready());
        EXPECT_EQ(bundle.load_report().beachcombing_det.rel_path, std::string("beachcombing/beachcombing_det.onnx"));
        EXPECT_EQ(bundle.load_report().beachcombing_det_crop.rel_path,
                  std::string("beachcombing/beachcombing_det_crop.onnx"));
    }

    // 4. probe_runner inspect_coastal_ai 真实上报 7 模型全部就绪。
    {
        petit::JsonValue req = petit::JsonValue::object();
        req.set("op", "inspect_coastal_ai");
        petit::ProbeOptions popts{};
        popts.default_pi_root = repo_res.parent_path();
        const petit::ProbeResponse resp = petit::run_probe_request(req, popts);
        EXPECT_EQ(resp.exit_code, petit::kProbeExitOk);
        const auto* ai = resp.body.find("coastal_ai");
        EXPECT_TRUE(ai != nullptr && ai->is_object());
        EXPECT_TRUE(ai->find("beachcombing_det") != nullptr && ai->find("beachcombing_det")->as_bool());
        EXPECT_TRUE(ai->find("beachcombing_det_crop") != nullptr && ai->find("beachcombing_det_crop")->as_bool());
    }
}

PETIT_TEST(BeachDet15ClassTieredThresholdsDrySandAndWarnings) {
    // 构造 320x180 掩膜：右侧 x>=160 (720p x>=640) 为水域/浅滩，左侧 x<160 为干沙滩。
    petit::Image ocean_m(320, 180, 1, 0);
    petit::Image sand_m(320, 180, 1, 0);
    fill_mask_box(ocean_m, 160, 0, 320, 180, 255);
    fill_mask_box(sand_m, 0, 0, 160, 180, 255);

    // 1. 0..3 小海鲜：水域 >= 0.45、干沙滩 >= 0.72；4 贝壳干沙滩 >= 0.75；10..13 全部忽略。
    {
        std::vector<petit::BeachDetection> dets = {
            make_det(petit::kBeachClassShrimp, 0.44f, 800, 360),     // 水域内 < 0.45 -> 拒
            make_det(petit::kBeachClassCrab, 0.46f, 820, 360),       // 水域内 >= 0.45 -> 留
            make_det(petit::kBeachClassHermitCrab, 0.70f, 300, 360), // 干沙滩 < 0.72 -> 拒
            make_det(petit::kBeachClassSeaUrchin, 0.73f, 320, 360),  // 干沙滩 >= 0.72 -> 留
            make_det(petit::kBeachClassShell, 0.74f, 260, 360),      // 干沙滩贝壳 < 0.75 -> 拒
            make_det(petit::kBeachClassShell, 0.76f, 280, 360),      // 干沙滩贝壳 >= 0.75 -> 留
            make_det(petit::kBeachClassSpinyLobster, 0.95f, 640, 380), // 10 忽略
            make_det(petit::kBeachClassUnknown, 0.95f, 640, 380),      // 11 忽略
            make_det(petit::kBeachClassOther, 0.95f, 640, 380),        // 12 忽略
            make_det(petit::kBeachClassFishShadow, 0.95f, 900, 380),   // 13 非赶海目标
        };
        const auto plan = petit::filter_and_rank_beach_detections(
            dets, 1280, 720, ocean_m.view(), {}, sand_m.view());
        EXPECT_EQ(static_cast<int>(plan.targets.size()), 3);
        EXPECT_FALSE(plan.has_lobster_warning);
        for (const auto& t : plan.targets) {
            EXPECT_TRUE(t.class_id == petit::kBeachClassCrab ||
                        t.class_id == petit::kBeachClassSeaUrchin ||
                        t.class_id == petit::kBeachClassShell);
        }
    }

    // 2. 重追模式（rechase=true）：0..3 门槛降至 >= 0.38。
    {
        std::vector<petit::BeachDetection> dets = {
            make_det(petit::kBeachClassShrimp, 0.37f, 300, 360), // < 0.38 -> 拒
            make_det(petit::kBeachClassShrimp, 0.39f, 320, 360), // >= 0.38 -> 留
        };
        petit::BeachFilterOptions opts{};
        opts.rechase = true;
        const auto plan = petit::filter_and_rank_beach_detections(
            dets, 1280, 720, ocean_m.view(), {}, sand_m.view(), opts);
        EXPECT_EQ(static_cast<int>(plan.targets.size()), 1);
        EXPECT_NEAR(plan.targets[0].confidence, 0.39, 1e-4);
    }

    // 3. 价值分层排序（螯龙虾 7..9 > 海螯虾 5..6 > 小海鲜 0..4）+ 预警 {6, 9} + observe 校验 (>=0.35)。
    {
        std::vector<petit::BeachDetection> dets = {
            make_det(petit::kBeachClassCrab, 0.90f, 660, 410, 70, 50),              // Tier 1
            make_det(petit::kBeachClassLangoustineFront, 0.28f, 650, 400, 70, 50),  // Tier 2 + 预警 6
            make_det(petit::kBeachClassClawedLobsterRaised, 0.27f, 640, 410, 80, 60), // 近距 Tier 3 + 预警 9
        };
        const auto plan = petit::filter_and_rank_beach_detections(
            dets, 1280, 720, ocean_m.view(), {}, sand_m.view());
        EXPECT_EQ(static_cast<int>(plan.targets.size()), 3);
        EXPECT_EQ(plan.targets[0].class_id, petit::kBeachClassClawedLobsterRaised);
        EXPECT_EQ(plan.targets[1].class_id, petit::kBeachClassLangoustineFront);
        EXPECT_EQ(plan.targets[2].class_id, petit::kBeachClassCrab);
        EXPECT_TRUE(plan.has_lobster_warning);
        EXPECT_TRUE(plan.active_warning.has_value());
        EXPECT_EQ(plan.active_warning->warning_class_id, petit::kBeachClassClawedLobsterRaised);

        // observe_mode 下海螯虾正面 class 6 须 >= 0.35（0.28 被拒，0.36 留存并报预警 6）。
        petit::BeachFilterOptions obs_opts{};
        obs_opts.observe_mode = true;
        std::vector<petit::BeachDetection> obs_dets = {
            make_det(petit::kBeachClassLangoustineFront, 0.28f, 650, 400, 70, 50),
            make_det(petit::kBeachClassLangoustineFront, 0.36f, 680, 400, 70, 50),
        };
        const auto obs_plan = petit::filter_and_rank_beach_detections(
            obs_dets, 1280, 720, ocean_m.view(), {}, sand_m.view(), obs_opts);
        EXPECT_EQ(static_cast<int>(obs_plan.targets.size()), 1);
        EXPECT_TRUE(obs_plan.has_lobster_warning);
        EXPECT_EQ(obs_plan.active_warning->warning_class_id, petit::kBeachClassLangoustineFront);
    }
}

PETIT_TEST(BeachDetRemoteLobsterCropVerifyAndReefRock4PxErase) {
    // 1. 远距螯龙虾裁窗二次复核：max(full, crop) >= 0.40 且继承举钳预警 class 9。
    const petit::BeachDetection remote_full =
        make_det(petit::kBeachClassClawedLobster, 0.28f, 960, 220, 44, 34);

    // 1a. crop 分数不足 (max(0.28, 0.35) < 0.40) -> 拒收
    {
        const std::vector<petit::BeachDetection> crop_low = {
            make_det(petit::kBeachClassClawedLobster, 0.35f, 962, 219, 46, 36),
        };
        EXPECT_FALSE(petit::verify_clawed_lobster_with_crop_detections(remote_full, crop_low, 1.0, 0.40f).has_value());
    }
    // 1b. crop 复核命中 (max(0.28, 0.46) >= 0.40) -> 留存且提分至 0.46
    {
        const std::vector<petit::BeachDetection> crop_ok = {
            make_det(petit::kBeachClassClawedLobster, 0.46f, 961, 221, 46, 36),
        };
        const auto verified = petit::verify_clawed_lobster_with_crop_detections(remote_full, crop_ok, 1.0, 0.40f);
        EXPECT_TRUE(verified.has_value());
        EXPECT_NEAR(verified->confidence, 0.46, 1e-4);
        EXPECT_EQ(verified->warning_class_id, -1);
    }
    // 1c. crop 发现举钳姿态 class 9 -> 透传 warning_class_id = 9
    {
        const petit::BeachDetection full_mid =
            make_det(petit::kBeachClassClawedLobster, 0.42f, 960, 220, 44, 34);
        const std::vector<petit::BeachDetection> crop_raised = {
            make_det(petit::kBeachClassClawedLobsterRaised, 0.33f, 959, 220, 44, 36),
        };
        const auto verified = petit::verify_clawed_lobster_with_crop_detections(full_mid, crop_raised, 1.0, 0.40f);
        EXPECT_TRUE(verified.has_value());
        EXPECT_NEAR(verified->confidence, 0.42, 1e-4);
        EXPECT_EQ(verified->warning_class_id, petit::kBeachClassClawedLobsterRaised);
        EXPECT_TRUE(verified->has_warning());
    }
    // 1d. 远离 full_det 的无关 crop 框不参与复核
    {
        const std::vector<petit::BeachDetection> crop_far = {
            make_det(petit::kBeachClassClawedLobster, 0.85f, 200, 500, 44, 34),
        };
        EXPECT_FALSE(petit::verify_clawed_lobster_with_crop_detections(remote_full, crop_far, 1.0, 0.40f).has_value());
    }

    // 2. class 14 (reef_rock) >= 0.45 近海 4px 外扩擦除 deep_ocean（低于门槛或远离水域不擦除）。
    {
        petit::CoastalSceneSegment scene{};
        scene.raw_deep_mask_small = petit::Image(320, 180, 1, 0);
        fill_mask_box(scene.raw_deep_mask_small, 160, 30, 300, 150, 255);
        scene.ocean.mask_small = scene.raw_deep_mask_small.clone();
        const int before_px = petit::count_nonzero(scene.raw_deep_mask_small.view());

        // 720p 框 [800..840, 320..360] -> 320x180 精确对应 [200..210, 80..90]，外扩 4px -> [196..214, 76..94]
        std::vector<petit::BeachDetection> raw_dets = {
            {petit::kBeachClassReefRock, 0.62f, 800.0, 320.0, 840.0, 360.0, -1}, // 达标且在深海内 -> 擦除
            {petit::kBeachClassReefRock, 0.44f, 960.0, 320.0, 1000.0, 360.0, -1}, // <0.45 -> 不擦
            {petit::kBeachClassReefRock, 0.80f, 80.0, 320.0, 120.0, 360.0, -1},   // 远离深海 -> 不擦
        };
        std::vector<petit::BeachDetection> used;
        const petit::CoordMapper mapper(1280, 720);
        const int erased = petit::apply_reef_rock_erasure_to_scene(raw_dets, 1280, 720, scene, &mapper, 0.45f, 4, &used);
        EXPECT_EQ(erased, 1);
        EXPECT_EQ(static_cast<int>(used.size()), 1);
        EXPECT_TRUE(petit::count_nonzero(scene.raw_deep_mask_small.view()) < before_px);

        // 精确检查 4px 外扩带 [196..213, 76..93] 全清零，而 5px 外 [195, 85] 与 [214, 85] 保持 255！
        EXPECT_EQ(scene.raw_deep_mask_small.row(85)[196], 0);
        EXPECT_EQ(scene.raw_deep_mask_small.row(85)[213], 0);
        EXPECT_EQ(scene.raw_deep_mask_small.row(76)[205], 0);
        EXPECT_EQ(scene.raw_deep_mask_small.row(93)[205], 0);
        EXPECT_EQ(scene.ocean.mask_small.row(85)[205], 0);
        EXPECT_EQ(scene.raw_deep_mask_small.row(85)[195], 255);
        EXPECT_EQ(scene.raw_deep_mask_small.row(85)[214], 255);
        // 低分礁岩 (960..1000 -> 240..250) 保持 255 不被误擦
        EXPECT_EQ(scene.raw_deep_mask_small.row(85)[245], 255);
    }
}

PETIT_TEST(BeachDetGracefulLabFallbackWhenUnloaded) {
    // 构造暖干沙滩 + 右侧深海 + 干沙滩上鲜明亮珊瑚贝壳目标：未加载检测器时 100% 无缝回退 LAB detect_beach_collectibles。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(126, 164, 194);
    frame.fill_rect_bgr({720, 0, 560, 720}, 202, 130, 16);
    frame.fill_rect_bgr({440, 310, 40, 36}, 105, 115, 248); // 显著亮珊瑚红贝壳（dl > -5, dab >> 26）

    petit::CoastalSceneSegment scene{};
    scene.ocean.mask_small = petit::Image(320, 180, 1, 0);
    fill_mask_box(scene.ocean.mask_small, 180, 0, 320, 180, 255);
    scene.raw_deep_mask_small = scene.ocean.mask_small.clone();

    const petit::CoordMapper mapper(1280, 720);
    const auto direct_lab = petit::detect_beach_collectibles(frame.view(), scene.ocean.mask_small.view());
    EXPECT_TRUE(!direct_lab.empty());

    petit::BeachDetectorAI unloaded_det;
    EXPECT_FALSE(unloaded_det.ready());
    const auto plan = petit::evaluate_beachcombing_frame(frame.view(), scene, &unloaded_det, nullptr, &mapper);
    EXPECT_FALSE(plan.used_onnx_detector);
    EXPECT_TRUE(plan.targets.empty());
    EXPECT_EQ(plan.lab_fallback.size(), direct_lab.size());
    EXPECT_EQ(plan.lab_fallback[0].center.x, direct_lab[0].center.x);
    EXPECT_EQ(plan.lab_fallback[0].center.y, direct_lab[0].center.y);
}

PETIT_TEST(BeachDetLobsterWarningDistanceGateAndBoundedWait) {
    petit::Image ocean_m(320, 180, 1, 0);
    petit::Image sand_m(320, 180, 1, 0);
    fill_mask_box(ocean_m, 160, 0, 320, 180, 255);
    fill_mask_box(sand_m, 0, 0, 160, 180, 255);

    // 1. 远景 > 280px@720p 的 {6, 9} 警戒框保留在目标列表中，但绝不触发停步等待（防止远景低分框永久站桩）。
    {
        std::vector<petit::BeachDetection> far_dets = {
            make_det(petit::kBeachClassLangoustineFront, 0.30f, 150, 120, 70, 50),  // 距 (640,417.6) ~573px > 280px
            make_det(petit::kBeachClassClawedLobsterRaised, 0.55f, 1120, 180, 80, 60), // 距 ~536px > 280px
        };
        const auto plan = petit::filter_and_rank_beach_detections(
            far_dets, 1280, 720, ocean_m.view(), {}, sand_m.view());
        EXPECT_EQ(static_cast<int>(plan.targets.size()), 2);
        EXPECT_FALSE(plan.has_lobster_warning);
        EXPECT_FALSE(plan.active_warning.has_value());
    }

    // 2. 近距 <= 280px@720p 的 {6, 9} 警戒框触发停步等待，多框时选距角色最近者并记录 720p 距离。
    {
        std::vector<petit::BeachDetection> mixed_dets = {
            make_det(petit::kBeachClassClawedLobsterRaised, 0.60f, 1120, 180, 80, 60), // 远景 > 280px
            make_det(petit::kBeachClassLangoustineFront, 0.32f, 840, 420, 70, 50),     // 近距 200px <= 280px
            make_det(petit::kBeachClassClawedLobsterRaised, 0.48f, 740, 418, 76, 56),  // 更近 100px <= 280px
        };
        const auto plan = petit::filter_and_rank_beach_detections(
            mixed_dets, 1280, 720, ocean_m.view(), {}, sand_m.view());
        EXPECT_TRUE(plan.has_lobster_warning);
        EXPECT_TRUE(plan.active_warning.has_value());
        EXPECT_EQ(plan.active_warning->warning_class_id, petit::kBeachClassClawedLobsterRaised);
        EXPECT_TRUE(plan.active_warning_dist_px_720 > 90.0 && plan.active_warning_dist_px_720 < 110.0);
    }

    // 3. LobsterWarningPauseGuard：连续等待上限 <= 4.5s，超时触发 3.0s 短冷却跳过/绕离，绝不永久站桩。
    {
        petit::LobsterWarningPauseGuard guard{};
        bool timed_out = false;
        EXPECT_TRUE(guard.should_pause(10.0, true, &timed_out));
        EXPECT_FALSE(timed_out);
        EXPECT_TRUE(guard.should_pause(12.0, true, &timed_out));
        EXPECT_FALSE(timed_out);
        EXPECT_TRUE(guard.should_pause(14.4, true, &timed_out));
        EXPECT_FALSE(timed_out);

        // 达到 4.5s 上限 -> 停止等待并上报 timed_out=true，进入 [14.5, 17.5) 冷却绕离期
        EXPECT_FALSE(guard.should_pause(14.5, true, &timed_out));
        EXPECT_TRUE(timed_out);
        EXPECT_FALSE(guard.should_pause(15.5, true, &timed_out));
        EXPECT_FALSE(timed_out);
        EXPECT_FALSE(guard.should_pause(17.4, true, &timed_out));
        EXPECT_FALSE(timed_out);

        // 冷却结束 (>= 17.5s) 后若再次遇到近距警戒允许新一轮有界等待；中途警戒解除立刻复位计时。
        EXPECT_TRUE(guard.should_pause(17.6, true, &timed_out));
        EXPECT_FALSE(timed_out);
        EXPECT_FALSE(guard.should_pause(19.0, false, &timed_out));
        EXPECT_TRUE(guard.should_pause(20.0, true, &timed_out));
        EXPECT_TRUE(guard.should_pause(24.0, true, &timed_out));
        EXPECT_FALSE(guard.should_pause(24.6, true, &timed_out));
        EXPECT_TRUE(timed_out);
    }
}
