#include "test_framework.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "petit/beach_vision.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/probe_runner.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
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

PETIT_TEST(BeachDetPickupRoiClampDecodeAndEmptyMask) {
    const petit::BeachRoiPreprocessOptions opts{};

    // 1. 空掩膜、全零掩膜、异常尺寸与极低占比 (< 0.8%) 短路校验。
    double ratio = -1.0;
    EXPECT_FALSE(petit::BeachDetectorAI::compute_pickup_search_roi({}, {}, 1280, 720, opts, &ratio).has_value());
    EXPECT_NEAR(ratio, 0.0, 1e-9);

    petit::Image empty_m(320, 180, 1, 0);
    EXPECT_FALSE(petit::BeachDetectorAI::compute_pickup_search_roi(
                     empty_m.view(), empty_m.view(), 1280, 720, opts, &ratio)
                     .has_value());
    EXPECT_NEAR(ratio, 0.0, 1e-9);

    // src_w / src_h 过小 -> 拒绝返回 ROI。
    petit::Image tiny_sand(320, 180, 1, 255);
    EXPECT_FALSE(petit::BeachDetectorAI::compute_pickup_search_roi(
                     tiny_sand.view(), {}, 12, 12, opts, &ratio)
                     .has_value());
    EXPECT_NEAR(ratio, 0.0, 1e-9);

    // 20x20 = 400 px / (320x180 = 57600) ~= 0.00694 < 0.008 -> 短路跳过。
    petit::Image low_sand(320, 180, 1, 0);
    fill_mask_box(low_sand, 100, 80, 120, 100, 255);
    EXPECT_FALSE(petit::BeachDetectorAI::compute_pickup_search_roi(
                     low_sand.view(), {}, 1280, 720, opts, &ratio)
                     .has_value());
    EXPECT_NEAR(ratio, 400.0 / 57600.0, 1e-6);

    // 25x20 = 500 px / 57600 ~= 0.00868 >= 0.008 -> 返回有效 ROI 且扩充到最小 280x200@720p。
    petit::Image ok_sand(320, 180, 1, 0);
    fill_mask_box(ok_sand, 100, 80, 125, 100, 255);
    const auto r_min = petit::BeachDetectorAI::compute_pickup_search_roi(
        ok_sand.view(), {}, 1280, 720, opts, &ratio);
    EXPECT_TRUE(r_min.has_value());
    EXPECT_NEAR(ratio, 500.0 / 57600.0, 1e-6);
    EXPECT_TRUE(r_min->w >= 280 && r_min->h >= 200);
    EXPECT_TRUE(r_min->x >= 0 && r_min->y >= 0 && r_min->right() <= 1280 && r_min->bottom() <= 720);

    // 2. 合并沙滩+浅滩掩膜 Tight-ROI（含仅浅滩与跨尺寸 320x180 + 320x192），绝不漏掉浅滩目标。
    petit::Image sand_m(320, 180, 1, 0);
    petit::Image shoal_m(320, 180, 1, 0);
    fill_mask_box(sand_m, 60, 80, 110, 120, 255);
    fill_mask_box(shoal_m, 130, 50, 160, 90, 255);
    const auto r_union = petit::BeachDetectorAI::compute_pickup_search_roi(
        sand_m.view(), shoal_m.view(), 1280, 720, opts, &ratio);
    EXPECT_TRUE(r_union.has_value());
    EXPECT_NEAR(ratio, 3200.0 / 57600.0, 1e-6);
    EXPECT_EQ(r_union->x, 200);
    EXPECT_EQ(r_union->y, 160);
    EXPECT_EQ(r_union->w, 480);
    EXPECT_EQ(r_union->h, 360);

    // 仅传浅滩掩膜（沙滩为空）仍生成完整浅滩 Tight-ROI。
    const auto r_shoal_only = petit::BeachDetectorAI::compute_pickup_search_roi(
        {}, shoal_m.view(), 1280, 720, opts, &ratio);
    EXPECT_TRUE(r_shoal_only.has_value());
    EXPECT_TRUE(r_shoal_only->x <= 520 && r_shoal_only->right() >= 640);
    EXPECT_TRUE(r_shoal_only->y <= 200 && r_shoal_only->bottom() >= 360);

    // 跨尺寸合并（沙滩 320x180 + 浅滩 320x192）。
    petit::Image shoal_192(320, 192, 1, 0);
    fill_mask_box(shoal_192, 180, 48, 220, 96, 255);
    const auto r_mixed = petit::BeachDetectorAI::compute_pickup_search_roi(
        sand_m.view(), shoal_192.view(), 1280, 720, opts, &ratio);
    EXPECT_TRUE(r_mixed.has_value());
    EXPECT_TRUE(r_mixed->x <= 240 && r_mixed->right() >= 880);
    EXPECT_TRUE(r_mixed->y <= 180 && r_mixed->bottom() >= 480);

    // 3. max_scale 钳制（<= 1.25 * (input_w / 960.0)）与 ROI letterbox 预处理检查。
    EXPECT_NEAR(petit::BeachDetectorAI::compute_roi_max_scale(1280, 720, 960, opts), 1.25, 1e-6);
    EXPECT_NEAR(petit::BeachDetectorAI::compute_roi_max_scale(1280, 720, 640, opts), 1.25 * (640.0 / 960.0), 1e-6);
    EXPECT_NEAR(petit::BeachDetectorAI::compute_roi_max_scale(640, 360, 960, opts), 1.25, 1e-6);
    EXPECT_NEAR(petit::BeachDetectorAI::compute_roi_max_scale(1920, 1080, 960, opts), 1.25 / 1.5, 1e-6);

    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(20, 40, 60);
    const petit::Rect roi{400, 180, 640, 360};
    frame.fill_rect_bgr(roi, 30, 90, 210);
    petit::BeachLetterboxMeta meta{};
    const auto tensor = petit::BeachDetectorAI::preprocess_letterbox_roi(frame.view(), roi, 960, 544, &meta, opts);
    constexpr std::size_t kPlane = 960u * 544u;
    EXPECT_EQ(tensor.size(), 3u * kPlane);
    EXPECT_NEAR(meta.scale, 1.25, 1e-6); // 未钳制为 min(960/640, 544/360) = 1.50
    EXPECT_EQ(meta.resized_w, 800);
    EXPECT_EQ(meta.resized_h, 450);
    EXPECT_EQ(meta.pad_x, 80);
    EXPECT_EQ(meta.pad_y, 47);
    EXPECT_EQ(meta.offset_x, 400);
    EXPECT_EQ(meta.offset_y, 180);
    EXPECT_EQ(meta.clip_w, 1280);
    EXPECT_EQ(meta.clip_h, 720);
    EXPECT_NEAR(tensor[0], 114.0 / 255.0, 1e-5);
    const std::size_t mid_idx = 272u * 960u + 480u;
    EXPECT_NEAR(tensor[mid_idx], 210.0 / 255.0, 1e-5);
    EXPECT_NEAR(tensor[kPlane + mid_idx], 90.0 / 255.0, 1e-5);
    EXPECT_NEAR(tensor[2u * kPlane + mid_idx], 30.0 / 255.0, 1e-5);

    // 空 ROI 预处理安全返回空张量（使用独立 meta 避免覆盖上方已校验的 meta）。
    petit::BeachLetterboxMeta empty_meta{};
    const auto empty_tensor =
        petit::BeachDetectorAI::preprocess_letterbox_roi(frame.view(), {0, 0, 0, 0}, 960, 544, &empty_meta, opts);
    EXPECT_TRUE(empty_tensor.empty());

    // 4. detect_in_roi 坐标反算（含 max_scale 钳制偏移）及未加载 / 空 ROI 错误路径。
    constexpr int kN = 1;
    std::vector<float> raw(19u * kN, 0.0f);
    raw[0] = 480.0f; // 80 + 320 * 1.25 -> 原图 x = 400 + 320 = 720
    raw[1] = 272.0f; // 47 + 180 * 1.25 -> 原图 y = 180 + 180 = 360
    raw[2] = 50.0f;  // 50 / 1.25 = 40
    raw[3] = 40.0f;  // 40 / 1.25 = 32
    raw[4 + petit::kBeachClassCrab] = 0.85f;
    const auto decoded = petit::BeachDetectorAI::decode_yolo15(raw.data(), {1, 19, kN}, meta, 0.25f, 0.45f);
    EXPECT_EQ(static_cast<int>(decoded.size()), 1);
    EXPECT_EQ(decoded[0].class_id, petit::kBeachClassCrab);
    EXPECT_NEAR(decoded[0].cx(), 720.0, 1e-3);
    EXPECT_NEAR(decoded[0].cy(), 360.0, 1e-3);
    EXPECT_NEAR(decoded[0].width(), 40.0, 1e-3);
    EXPECT_NEAR(decoded[0].height(), 32.0, 1e-3);

    petit::BeachDetectorAI unloaded;
    EXPECT_FALSE(unloaded.detect_in_roi_result(frame.view(), roi).ok());
    EXPECT_TRUE(unloaded.detect_in_roi(frame.view(), roi).empty());

    const fs::path full_fp32 = resolve_repo_resource_dir_bdet() / "model/detect/beachcombing/beachcombing_det.onnx";
    if (petit::OrtRuntime::instance().available() && fs::is_regular_file(full_fp32)) {
        petit::BeachDetectorAI det;
        EXPECT_TRUE(det.load(full_fp32, 1));
        EXPECT_FALSE(det.detect_in_roi_result(frame.view(), {0, 0, 0, 0}).ok());
        const auto roi_dets = det.detect_in_roi(frame.view(), roi, 0.25f, 0.45f, opts);
        for (const auto& d : roi_dets) {
            EXPECT_TRUE(d.class_id >= 0 && d.class_id < 15);
            EXPECT_TRUE(d.x1 >= static_cast<double>(roi.x) && d.x2 <= 1280.0);
            EXPECT_TRUE(d.y1 >= static_cast<double>(roi.y) && d.y2 <= 720.0);
        }
    }
}

PETIT_TEST(BeachPopupVisualCueRequiresReadonlyOcrConfirmationAndThrottles1631) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image blank(1280, 720, petit::PixelFormat::BGR24, 0);
    const petit::Rect title_roi = mapper.map_roi(petit::kBeachFriendshipTitleRoiSpec);
    const petit::Rect prompt_roi = mapper.map_roi(petit::kBeachFriendshipPromptRoiSpec);
    const petit::Rect modal_roi = mapper.roi("blocking_modal");
    const petit::Rect bprompt_roi = mapper.roi("blocking_prompt");

    petit::BeachPopupBlockGuard guard(1.5);
    int ocr_calls = 0;
    auto empty_ocr = [&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
        ++ocr_calls;
        return {};
    };

    // 1. 首次捕获特写角色金色帽饰星标误报：OCR 返回空 -> 不阻塞且启动 1.5s 同类误报冷却。
    const auto r1 = guard.evaluate(blank.view(), mapper, 10.0, empty_ocr, std::string_view("好友完成星标"));
    EXPECT_FALSE(r1.blocked);
    EXPECT_TRUE(r1.ocr_invoked);
    EXPECT_FALSE(r1.throttled);
    const int calls_after_first = ocr_calls;
    EXPECT_TRUE(calls_after_first >= 1);

    // 2. 冷却期内同视觉线索直接节流跳过，零额外 OCR。
    const auto r2 = guard.evaluate(blank.view(), mapper, 10.8, empty_ocr, std::string_view("好友完成星标"));
    EXPECT_FALSE(r2.blocked);
    EXPECT_FALSE(r2.ocr_invoked);
    EXPECT_TRUE(r2.throttled);
    EXPECT_EQ(ocr_calls, calls_after_first);

    // 3. 冷却期满后，真实「成为好友」弹窗（EN 与 ZH）经只读 OCR 确认阻塞。
    auto real_en_ocr = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        ++ocr_calls;
        if (roi == title_roi) {
            return {{"You're now friends!", {420, 320, 440, 40}, 0.99}};
        }
        if (roi == prompt_roi) {
            return {{"Click anywhere to close", {480, 620, 320, 30}, 0.99}};
        }
        return {};
    };
    const auto r3 = guard.evaluate(blank.view(), mapper, 11.6, real_en_ocr, std::string_view("好友完成星标"));
    EXPECT_TRUE(r3.blocked);
    EXPECT_TRUE(r3.ocr_invoked);

    auto real_zh_ocr = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi == title_roi) {
            return {{"已与对方成为好友", {420, 320, 320, 40}, 0.99}};
        }
        if (roi == prompt_roi) {
            return {{"点击空白处关闭", {480, 620, 260, 30}, 0.99}};
        }
        return {};
    };
    EXPECT_TRUE(petit::confirm_beach_blocking_popup(blank.view(), mapper, real_zh_ocr, std::string_view("好友完成星标")));

    // 4. 不安全弹窗（如确认购买）对「友邻摘要」与「功能引导按钮」仍必须确认阻塞。
    auto unsafe_ocr = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi == modal_roi || roi == bprompt_roi) {
            return {{"确认购买", {560, 420, 140, 36}, 0.99}};
        }
        return {};
    };
    EXPECT_TRUE(petit::confirm_beach_blocking_popup(blank.view(), mapper, unsafe_ocr, std::string_view("友邻摘要")));
    EXPECT_TRUE(petit::confirm_beach_blocking_popup(blank.view(), mapper, unsafe_ocr, std::string_view("功能引导按钮")));
    const auto r4 = guard.evaluate(blank.view(), mapper, 12.0, unsafe_ocr, std::string_view("功能引导按钮"));
    EXPECT_TRUE(r4.blocked);
}

PETIT_TEST(CoastalPickupWhiteLineRejectsEmptyTagsPierNpcAndNeverClicksOriginT07d) {
    struct FakeClock final : public petit::IClock {
        double t = 100.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override {
            if (s > 0.0) t += s;
        }
    };
    struct RecordingTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> clicks;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            clicks.push_back({x, y});
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct WhiteLinePickupFrames final : public petit::IFrameSource {
        petit::Image tpl;
        int idx = 0;
        explicit WhiteLinePickupFrames(petit::Image t) : tpl(std::move(t)) {}
        petit::Result<petit::Image> capture() override {
            petit::Image img(1280, 720, 3);
            // 逐帧滚动棋盘格草地纹理，确保滑窗 VO 识别为正常推进而不触发受阻跳脱。
            const int shift_y = idx * 16;
            for (int y = 0; y < img.height(); ++y) {
                std::uint8_t* row = img.row(y);
                for (int x = 0; x < img.width(); ++x) {
                    const int tex = (((x / 32) + ((y + shift_y) / 32)) % 2 == 0) ? 14 : -14;
                    row[x * 3 + 0] = static_cast<std::uint8_t>(55 + tex);
                    row[x * 3 + 1] = static_cast<std::uint8_t>(168 + tex);
                    row[x * 3 + 2] = static_cast<std::uint8_t>(72 + tex);
                }
            }
            // 竖直白线 (x=640, y=140..560) + 暗棕路缘，供 WhiteLineNavigator 稳定跟线推进。
            img.fill_rect_bgr({628, 140, 24, 420}, 70, 82, 98);
            img.fill_rect_bgr({636, 140, 8, 420}, 238, 240, 242);
            // 在 pickup_prompt ROI (650,240,500,320) 内绘入高区分度拾取模板于 (800, 380)。
            for (int y = 0; y < tpl.height(); ++y) {
                for (int x = 0; x < tpl.width(); ++x) {
                    const std::uint8_t* sp = tpl.ptr(x, y);
                    std::uint8_t* dp = img.ptr(800 + x, 380 + y);
                    dp[0] = sp[0];
                    dp[1] = sp[1];
                    dp[2] = sp[2];
                }
            }
            ++idx;
            return petit::Result<petit::Image>::success(std::move(img));
        }
    };
    struct RoundOcr final : public petit::IOcrProvider {
        petit::CoordMapper* mapper = nullptr;
        std::atomic<bool>* stop_flag = nullptr;
        int round = 0;
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            if (roi == mapper->roi("item_tag")) {
                ++round;
                if (round == 1) {
                    // 第 1 轮：tags.empty() —— 严禁盲点 (0,0) 或伪造拾取成功。
                    return {};
                }
                if (round == 2) {
                    // 第 2 轮：含码头 NPC（即使同帧混入碎贝壳）—— 必须排斥并拒点。
                    return {
                        {"碎贝壳", {640, 400, 70, 28}, 0.99},
                        {"艾莎莎尼", {680, 390, 90, 28}, 0.99},
                    };
                }
                if (round == 3) {
                    // 第 3 轮：纯碎贝壳 —— 必须点击真实胶囊中心 (810, 390) 而非 (0,0)。
                    return {{"碎贝壳", {640, 400, 70, 28}, 0.99}};
                }
                stop_flag->store(true);
                return {};
            }
            return {};
        }
    };

    // 构造 20x20 高对比度模拟拾取模板。
    petit::Image pickup_tpl(20, 20, 3);
    pickup_tpl.fill_bgr(43, 47, 54);
    pickup_tpl.fill_rect_bgr({3, 3, 14, 4}, 240, 240, 240);
    pickup_tpl.fill_rect_bgr({3, 12, 6, 5}, 240, 240, 240);
    pickup_tpl.fill_rect_bgr({12, 10, 5, 7}, 240, 240, 240);

    FakeClock clk;
    RecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.pickup.set_pickup_template(pickup_tpl);
    WhiteLinePickupFrames frames(pickup_tpl);
    std::atomic<bool> stop_flag{false};
    RoundOcr ocr{};
    ocr.mapper = &mapper;
    ocr.stop_flag = &stop_flag;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    ctx.is_stopping = [&]() { return stop_flag.load(); };

    petit::CoastalPickupConfig cfg{};
    cfg.nav_mode = "white_line";
    cfg.patrol_mode = "loop";
    cfg.patrol_minutes = 0.5;
    cfg.filter_mode = "shell_coral";
    cfg.block_snowball = true;
    cfg.enable_tongs = false;
    cfg.map_nav_to_start = false;
    cfg.init_start_point = false;

    const auto res = petit::run_coastal_pickup(ctx, cfg);
    EXPECT_TRUE(ocr.round >= 3);
    EXPECT_EQ(res.pier_npc_avoided, 1);
    EXPECT_EQ(res.items_picked, 1);
    EXPECT_EQ(touch_be.clicks.size(), std::size_t{1});
    // 绝不点击 (0,0)，必须落在模板真实点击中心 (810, 390) 附近。
    EXPECT_TRUE(touch_be.clicks[0].x >= 795 && touch_be.clicks[0].x <= 825);
    EXPECT_TRUE(touch_be.clicks[0].y >= 375 && touch_be.clicks[0].y <= 405);
}
