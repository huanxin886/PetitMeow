#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <numeric>
#include <optional>
#include <string>
#include <vector>

#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/fish_tracker.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/water_vision.hpp"

namespace fs = std::filesystem;

namespace petit::detail {
void set_bobber_detect_test_hook(
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>
        hook);
void reset_reticle_aim_calib_for_test(double kx, double ky, int n);
} // namespace petit::detail

namespace {

fs::path resolve_repo_resource_dir_v11() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

// 构造 1280x720 确定性海岸测试帧：x>=560 为深蓝海面，左侧为暖色沙滩，
// 可在指定海面/岸边坐标绘制椭圆鱼影与岸边暗斑，用于端到端验证 ROI/6px 门禁/局部裁窗/并行推理。
petit::Image make_coastal_fish_scene_1280x720(const std::vector<petit::Point>& fish_centers,
                                              bool add_shore_dark_blotch = false,
                                              bool add_pier_rect = true) {
    constexpr int kW = 1280;
    constexpr int kH = 720;
    petit::Image img(kW, kH, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < kH; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < kW; ++x) {
            std::uint8_t b = 0;
            std::uint8_t g = 0;
            std::uint8_t r = 0;
            if (y < 140) {
                b = 225;
                g = 185;
                r = 135;
            } else if (x >= 560) {
                b = static_cast<std::uint8_t>(180 - (y - 140) / 16);
                g = static_cast<std::uint8_t>(110 + (x - 560) / 24);
                r = static_cast<std::uint8_t>(35 + ((x + y) & 15));
            } else {
                b = static_cast<std::uint8_t>(70 + (x & 31));
                g = static_cast<std::uint8_t>(145 + (y & 15));
                r = static_cast<std::uint8_t>(125 + ((x ^ y) & 15));
            }
            if (add_pier_rect && x >= 520 && x < 740 && y >= 280 && y < 420) {
                b = 58;
                g = 96;
                r = 148;
            }
            if (add_shore_dark_blotch) {
                // 在干沙滩/湿沙带 (x=542, y=360，距水线 x=560 约 18px) 绘制类似鱼影的深暗椭圆，用于检验 6px 门禁拒收。
                const double sdx = static_cast<double>(x - 542) / 28.0;
                const double sdy = static_cast<double>(y - 360) / 13.0;
                if (sdx * sdx + sdy * sdy <= 1.0) {
                    b = 52;
                    g = 46;
                    r = 42;
                }
            }
            for (const auto& fc : fish_centers) {
                const double fdx = static_cast<double>(x - fc.x) / 32.0;
                const double fdy = static_cast<double>(y - fc.y) / 14.0;
                const bool in_tail =
                    (x >= fc.x + 26 && x <= fc.x + 44 &&
                     std::abs(static_cast<double>(y - fc.y)) <= 2.5 + (x - (fc.x + 26)) * 0.55);
                if (fdx * fdx + fdy * fdy <= 1.0 || in_tail) {
                    b = 62;
                    g = 40;
                    r = 18;
                }
            }
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    return img;
}

petit::Image make_right_ocean_mask_320x180(int x_water_start_small = 140, int y_start_small = 35) {
    petit::Image mask(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = std::max(0, y_start_small); y < 180; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = std::max(0, x_water_start_small); x < 320; ++x) {
            row[x] = 255;
        }
    }
    return mask;
}

struct V11FakeClock final : public petit::IClock {
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

struct V11NoopTouch final : public petit::ITouchBackend {
    int downs = 0;
    int moves = 0;
    int ups = 0;
    bool touch_down(int, int, int, int) override {
        ++downs;
        return true;
    }
    bool touch_move(int, int, int, int) override {
        ++moves;
        return true;
    }
    bool touch_up(int) override {
        ++ups;
        return true;
    }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

struct V11ScriptFrames final : public petit::IFrameSource {
    std::function<petit::Image(int)> fn;
    int idx = 0;
    explicit V11ScriptFrames(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(fn(idx++)); }
};

struct V11ScopedBobberHook {
    explicit V11ScopedBobberHook(
        std::function<petit::BobberHit(
            const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>, const petit::ReticleClassifierAI*)>
            fn) {
        petit::detail::set_bobber_detect_test_hook(std::move(fn));
    }
    ~V11ScopedBobberHook() { petit::detail::set_bobber_detect_test_hook({}); }
};

petit::Image make_minimal_bobber_tpl_v11() {
    petit::Image tpl(24, 24, petit::PixelFormat::BGR24, 0);
    tpl.fill_bgr(180, 110, 30);
    tpl.fill_rect_bgr({8, 4, 8, 16}, 248, 248, 248);
    return tpl;
}

double median_of(std::vector<double> vals) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const std::size_t n = vals.size();
    return (n % 2 == 1) ? vals[n / 2] : 0.5 * (vals[n / 2 - 1] + vals[n / 2]);
}

} // namespace

// 1. 海面紧致 ROI 计算、非水域/木码头抑制预处理与 ROI 坐标反算精度（含真实 fish_det.onnx 验证）。
PETIT_TEST(V11FishRoiCropAndBackprojectionAccuracy) {
    // 1a. 海面 ROI 外接框 + 安全边距 + 无海面/极小海面返回 nullopt + 窄海带最小尺寸保底。
    const petit::Image ocean_right = make_right_ocean_mask_320x180(/*x_water_start_small=*/140, /*y_start_small=*/35);
    const auto roi_720 = petit::FishDetectorOnnx::compute_ocean_search_roi(ocean_right.view(), 1280, 720);
    EXPECT_TRUE(roi_720.has_value());
    // x_small=140 -> 560, 外扩 pad=36 -> 524; y_small=35 -> 140, 外扩 36 -> 104
    EXPECT_EQ(roi_720->x, 524);
    EXPECT_EQ(roi_720->y, 104);
    EXPECT_EQ(roi_720->right(), 1280);
    EXPECT_EQ(roi_720->bottom(), 720);

    // 20:9 高分屏 (2780x1264, scale_720 = 1264/720 ≈ 1.7556) 等比映射与外扩。
    const auto roi_mobile = petit::FishDetectorOnnx::compute_ocean_search_roi(ocean_right.view(), 2780, 1264);
    EXPECT_TRUE(roi_mobile.has_value());
    EXPECT_TRUE(roi_mobile->x >= 1100 && roi_mobile->x <= 1180);
    EXPECT_EQ(roi_mobile->right(), 2780);
    EXPECT_EQ(roi_mobile->bottom(), 1264);

    // 无海面 / 极小海面 (<1.5%) 返回 nullopt（供 detect_with_ocean_mask 回退全图兜底）。
    petit::Image empty_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    EXPECT_FALSE(petit::FishDetectorOnnx::compute_ocean_search_roi(empty_ocean.view(), 1280, 720).has_value());
    petit::Image tiny_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = 80; y < 90; ++y) {
        for (int x = 200; x < 210; ++x) tiny_ocean.row(y)[x] = 255; // 100 / 57600 ≈ 0.17% < 1.5%
    }
    EXPECT_FALSE(petit::FishDetectorOnnx::compute_ocean_search_roi(tiny_ocean.view(), 1280, 720).has_value());

    // 窄条海面满足 min_ocean_ratio 但宽不足 240px -> 自动保底最小宽度 240px 防 YOLOv8n 尺度失真。
    petit::Image narrow_strip(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = 0; y < 180; ++y) {
        for (int x = 290; x < 305; ++x) narrow_strip.row(y)[x] = 255; // 15*180 / 57600 = 4.69%
    }
    const auto roi_narrow = petit::FishDetectorOnnx::compute_ocean_search_roi(narrow_strip.view(), 1280, 720);
    EXPECT_TRUE(roi_narrow.has_value());
    EXPECT_TRUE(roi_narrow->w >= 240);
    EXPECT_TRUE(roi_narrow->h >= 180);

    // 1b. preprocess_letterbox_roi 非水域与木码头像素柔和淡化向 letterbox 灰 (114/255)，水域内鱼影保持原色。
    petit::Image scene(1280, 720, petit::PixelFormat::BGR24, 0);
    scene.fill_bgr(20, 40, 220); // 鲜红底色（便于清晰检验抑制混合比例）
    petit::Image pier(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = 80; y < 110; ++y) {
        for (int x = 200; x < 230; ++x) pier.row(y)[x] = 255; // 原图 x=[800..920], y=[320..440] 为码头
    }
    petit::FishRoiPreprocessOptions opts{};
    opts.suppress_non_water = true;
    opts.mask_dilate_small_px = 1;
    opts.suppress_blend = 0.75;
    petit::FishLetterboxMeta meta{};
    const petit::Rect sub_roi{400, 160, 640, 384}; // 与 640x384 等大 -> scale=1.0, pad=0
    const auto tensor = petit::FishDetectorOnnx::preprocess_letterbox_roi(
        scene.view(), sub_roi, &meta, ocean_right.view(), pier.view(), opts);
    EXPECT_EQ(tensor.size(), std::size_t{3u * 640u * 384u});
    EXPECT_NEAR(meta.scale, 1.0, 1e-9);
    EXPECT_EQ(meta.roi_x, 400);
    EXPECT_EQ(meta.roi_y, 160);
    EXPECT_EQ(meta.roi_w, 640);
    EXPECT_EQ(meta.roi_h, 384);

    constexpr std::size_t kPlane = 640u * 384u;
    const float expected_r_raw = 220.0f / 255.0f;
    const float expected_g_raw = 40.0f / 255.0f;
    const float expected_b_raw = 20.0f / 255.0f;
    const float expected_r_sup = expected_r_raw * 0.25f + (114.0f / 255.0f) * 0.75f;
    const float expected_g_sup = expected_g_raw * 0.25f + (114.0f / 255.0f) * 0.75f;
    const float expected_b_sup = expected_b_raw * 0.25f + (114.0f / 255.0f) * 0.75f;
    // ROI 内 (x=250, y=50) -> 原图 (650, 210)：纯水域非码头 -> 保持原像素
    const std::size_t idx_water = 50u * 640u + 250u;
    EXPECT_NEAR(tensor[idx_water], expected_r_raw, 1e-4);
    EXPECT_NEAR(tensor[kPlane + idx_water], expected_g_raw, 1e-4);
    EXPECT_NEAR(tensor[2u * kPlane + idx_water], expected_b_raw, 1e-4);
    // ROI 内 (x=20, y=50) -> 原图 (420, 210)：纯陆地非水域 -> 混合向 114/255
    const std::size_t idx_land = 50u * 640u + 20u;
    EXPECT_NEAR(tensor[idx_land], expected_r_sup, 1e-4);
    EXPECT_NEAR(tensor[kPlane + idx_land], expected_g_sup, 1e-4);
    EXPECT_NEAR(tensor[2u * kPlane + idx_land], expected_b_sup, 1e-4);
    // ROI 内 (x=450, y=200) -> 原图 (850, 360)：虽在海面但在 pier_mask 内 -> 混合向 114/255
    const std::size_t idx_pier = 200u * 640u + 450u;
    EXPECT_NEAR(tensor[idx_pier], expected_r_sup, 1e-4);
    EXPECT_NEAR(tensor[kPlane + idx_pier], expected_g_sup, 1e-4);
    EXPECT_NEAR(tensor[2u * kPlane + idx_pier], expected_b_sup, 1e-4);

    // 1c. decode_output ROI 精确反算回原图坐标（720p 与 20:9 非零偏移双分辨率检验）。
    {
        petit::FishLetterboxMeta roi_meta{};
        petit::Image mobile_blank(2780, 1264, petit::PixelFormat::BGR24, 100);
        const petit::Rect mroi{1120, 220, 1280, 768}; // scale = min(640/1280, 384/768) = 0.5, pad=(0,0)
        (void)petit::FishDetectorOnnx::preprocess_letterbox_roi(mobile_blank.view(), mroi, &roi_meta);
        EXPECT_NEAR(roi_meta.scale, 0.5, 1e-9);
        EXPECT_EQ(roi_meta.pad_x, 0);
        EXPECT_EQ(roi_meta.pad_y, 0);

        // 在网络空间放一个中心 (300, 200), 宽高 (40, 20) 的鱼框 -> 原图应为 (1120 + 600, 220 + 400) = (1720, 620), 宽 80, 高 40
        std::vector<float> raw(6u * 2u, 0.0f);
        raw[0u * 2u + 0u] = 300.0f;
        raw[1u * 2u + 0u] = 200.0f;
        raw[2u * 2u + 0u] = 40.0f;
        raw[3u * 2u + 0u] = 20.0f;
        raw[4u * 2u + 0u] = 0.85f;
        raw[5u * 2u + 0u] = 0.05f;
        // 另一框稍微超出 ROI 左边界，验证精确夹紧至 roi_x
        raw[0u * 2u + 1u] = 5.0f;
        raw[1u * 2u + 1u] = 100.0f;
        raw[2u * 2u + 1u] = 30.0f;
        raw[3u * 2u + 1u] = 20.0f;
        raw[4u * 2u + 1u] = 0.10f;
        raw[5u * 2u + 1u] = 0.80f;

        const auto boxes = petit::FishDetectorOnnx::decode_output(raw.data(), {1, 6, 2}, roi_meta, 0.20, 0.26, 0.45);
        EXPECT_EQ(boxes.size(), std::size_t{2});
        EXPECT_NEAR(boxes[0].x1, 1680.0, 1e-4);
        EXPECT_NEAR(boxes[0].y1, 600.0, 1e-4);
        EXPECT_NEAR(boxes[0].x2, 1760.0, 1e-4);
        EXPECT_NEAR(boxes[0].y2, 640.0, 1e-4);
        EXPECT_FALSE(boxes[0].is_gold);
        EXPECT_NEAR(boxes[1].x1, 1120.0, 1e-4); // 夹紧至 roi_x
        EXPECT_NEAR(boxes[1].x2, 1160.0, 1e-4);
        EXPECT_TRUE(boxes[1].is_gold);
    }

    // 1d. 真实 fish_det.onnx 端到端 ROI 检测与空掩膜全图兜底验证。
    const fs::path repo_res = resolve_repo_resource_dir_v11();
    const fs::path fish_model = repo_res / "model/detect/fishing/fish_det.onnx";
    if (petit::OrtRuntime::instance().available() && fs::is_regular_file(fish_model)) {
        petit::FishDetectorOnnx fish_ai;
        EXPECT_TRUE(fish_ai.load(fish_model, 2));
        EXPECT_EQ(fish_ai.intra_threads(), 2);

        const petit::Image frame = make_coastal_fish_scene_1280x720({{900, 360}}, /*add_shore_dark_blotch=*/true, true);
        petit::Rect used_roi{};
        const auto roi_boxes = fish_ai.detect_with_ocean_mask(
            frame.view(), ocean_right.view(), {}, 0.20, 0.26, 0.45, true, {}, &used_roi);
        EXPECT_TRUE(!roi_boxes.empty());
        EXPECT_EQ(used_roi.x, 524);
        EXPECT_EQ(used_roi.y, 104);
        const double cx = 0.5 * (roi_boxes[0].x1 + roi_boxes[0].x2);
        const double cy = 0.5 * (roi_boxes[0].y1 + roi_boxes[0].y2);
        EXPECT_NEAR(cx, 900.0, 14.0);
        EXPECT_NEAR(cy, 360.0, 14.0);

        // 无海面掩膜 + fallback_full_frame=true -> 自动兜底全图仍可检出目标不漏检
        petit::Rect fallback_roi{};
        const auto fb_boxes = fish_ai.detect_with_ocean_mask(
            frame.view(), empty_ocean.view(), {}, 0.20, 0.26, 0.45, /*fallback_full_frame=*/true, {}, &fallback_roi);
        EXPECT_TRUE(!fb_boxes.empty());
        EXPECT_EQ(fallback_roi.x, 0);
        EXPECT_EQ(fallback_roi.w, 1280);
    }
}

// 2. 6px 水域硬门禁正反例测试：彻底清除干沙滩/湿沙/岸边礁石/木码头误检，绝不误杀贴水线与描边挖洞真鱼。
PETIT_TEST(V11WaterGate6PxTightenedPositivesAndNegatives) {
    // 320x180 掩膜，x_small >= 140 对应 720p x >= 560 为真海面。
    const petit::Image ocean = make_right_ocean_mask_320x180(/*x_water_start_small=*/140, /*y_start_small=*/20);
    petit::Image pier(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = 110; y < 140; ++y) {
        for (int x = 180; x < 220; ++x) pier.row(y)[x] = 255; // 原图 x=[720..880], y=[440..560]
    }
    auto make_box = [](double cx, double cy, double w, double h, double score) {
        petit::FishDetBox b{};
        b.x1 = cx - w * 0.5;
        b.y1 = cy - h * 0.5;
        b.x2 = cx + w * 0.5;
        b.y2 = cy + h * 0.5;
        b.score = score;
        return b;
    };

    // 正例 1：开阔海面真鱼 (900, 360)
    const auto g_open = petit::evaluate_fish_water_gate(
        make_box(900, 360, 64, 28, 0.65), 1280, 720, 1.0, ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_TRUE(g_open.passed);
    EXPECT_TRUE(g_open.center_in_water);
    EXPECT_EQ(g_open.interior_hits, 9);

    // 正例 2a：紧贴浅蓝水线内侧 4px 真鱼 (564, 360)，鱼身部分搭在水线上 -> 绝不误杀！
    const auto g_shore_in = petit::evaluate_fish_water_gate(
        make_box(564, 360, 64, 28, 0.42), 1280, 720, 1.0, ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_TRUE(g_shore_in.passed);
    EXPECT_TRUE(g_shore_in.center_in_water);
    EXPECT_TRUE(g_shore_in.interior_hits >= 4);

    // 正例 2b：紧压浅蓝过渡带水线锯齿缺口（中心落于水线外侧 4px <= 6px，鱼身其余 8/9 落于海面）-> 绝不误杀！
    petit::Image diag_ocean = ocean.clone();
    // 把 (139, 90) 单格扣掉模拟水线锯齿，四周 (139,88..89), (139,91..92), (140,86..94) 全是水
    for (int y = 80; y < 100; ++y) diag_ocean.row(y)[139] = 255;
    diag_ocean.row(90)[139] = 0; // 中心点正好落在这格水线缺口上（距水 4px <= 6px），鱼身其余 8/9 全在水里
    const auto g_notch = petit::evaluate_fish_water_gate(
        make_box(556, 360, 48, 24, 0.40), 1280, 720, 1.0, diag_ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_TRUE(g_notch.passed);
    EXPECT_FALSE(g_notch.center_in_water);
    EXPECT_TRUE(g_notch.center_dist_px_720 <= 6.0);
    EXPECT_TRUE(g_notch.interior_hits >= 4);

    // 正例 3：开阔海面亮白/青色描边在鱼身中央挖洞的真鱼（3x3 内部全挖空，但四面环水 ring=8, cardinal=4）-> 稳稳放行！
    petit::Image hollow_ocean = ocean.clone();
    for (int y = 88; y <= 92; ++y) {
        for (int x = 222; x <= 228; ++x) hollow_ocean.row(y)[x] = 0; // 洞宽 28px 高 20px，距水 <= 12px
    }
    const auto g_hollow = petit::evaluate_fish_water_gate(
        make_box(900, 360, 48, 24, 0.45), 1280, 720, 1.0, hollow_ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_TRUE(g_hollow.passed);
    EXPECT_TRUE(g_hollow.rescued_hollow_in_water);
    EXPECT_EQ(g_hollow.cardinal_ring_hits, 4);

    // 反例 1：干沙滩阴影（距水线 18px，旧 28px 会漏过）-> 严格拒绝！
    const auto g_dry = petit::evaluate_fish_water_gate(
        make_box(542, 360, 56, 26, 0.85), 1280, 720, 1.0, ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_FALSE(g_dry.passed);
    EXPECT_TRUE(g_dry.center_dist_px_720 > 6.0);

    // 反例 2：湿沙暗斑（距水线 10px，旧 28px 且高分 0.90 也会漏过）-> 严格拒绝！
    const auto g_wet = petit::evaluate_fish_water_gate(
        make_box(550, 360, 52, 24, 0.90), 1280, 720, 1.0, ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_FALSE(g_wet.passed);
    EXPECT_TRUE(g_wet.center_dist_px_720 > 6.0);

    // 反例 3：紧贴水线 4px 的岸上礁石（大部分身体在陆地上，仅右侧 1 列 3/9 蹭进海里，单侧 ring=3）-> 严格拒绝！
    const auto g_rock = petit::evaluate_fish_water_gate(
        make_box(556, 360, 56, 26, 0.82), 1280, 720, 1.0, ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_FALSE(g_rock.passed);
    EXPECT_TRUE(g_rock.interior_hits <= 3);

    // 反例 4：木码头木板阴影（中心在码头内）与码头边缘桩柱阴影（中心刚偏出但 3x3 命中 >=3 点）-> 严格拒绝！
    const auto g_pier_center = petit::evaluate_fish_water_gate(
        make_box(800, 500, 60, 28, 0.90), 1280, 720, 1.0, ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_FALSE(g_pier_center.passed);
    const auto g_pier_edge = petit::evaluate_fish_water_gate(
        make_box(714, 500, 64, 30, 0.90), 1280, 720, 1.0, ocean.view(), pier.view(), nullptr, 6.0);
    EXPECT_FALSE(g_pier_edge.passed);
    EXPECT_TRUE(g_pier_edge.pier_hits >= 3);

    // 端到端 filter_onnx_fish_boxes：混合真鱼 + 干沙暗斑 + 湿沙暗斑 + 码头阴影，只保留开阔与贴水线真鱼！
    petit::CoordMapper mapper(1280, 720);
    petit::Image dummy_frame(1280, 720, petit::PixelFormat::BGR24, 100);
    const std::vector<petit::FishDetBox> mixed = {
        make_box(900, 360, 64, 28, 0.72), // 真鱼
        make_box(564, 360, 64, 28, 0.55), // 贴水线真鱼
        make_box(542, 360, 56, 26, 0.88), // 干沙滩 18px 阴影 -> 拒
        make_box(550, 360, 52, 24, 0.91), // 湿沙 10px 暗斑 -> 拒
        make_box(800, 500, 60, 28, 0.92), // 木码头阴影 -> 拒
    };
    const auto filtered = petit::filter_onnx_fish_boxes(
        dummy_frame.view(), mapper, mixed, ocean.view(), pier.view(),
        std::nullopt, "all", 55.0, 585.0, /*water_tol_px_720=*/6.0, false, false, 410.0);
    EXPECT_EQ(filtered.size(), std::size_t{2});
    for (const auto& f : filtered) {
        EXPECT_TRUE(f.cx >= 560);
        EXPECT_FALSE(f.cx == 800 && f.cy == 500);
    }
}

// 3. 瞄准期局部裁窗追踪（Coarse-to-Fine）：正常提速零远鱼跳锁、失锁回退、触边回退与 aim 闭环联动。
PETIT_TEST(V11AimLocalCropTrackingFallbackAndNoFarJump) {
    // 3a. 局部裁窗尺寸与贴边平移保尺寸
    const petit::Rect c720 = petit::compute_aim_local_crop_rect({800, 360}, 1280, 720, 1.0, 300.0);
    EXPECT_EQ(c720.x, 650);
    EXPECT_EQ(c720.y, 210);
    EXPECT_EQ(c720.w, 300);
    EXPECT_EQ(c720.h, 300);

    // 贴右下角时保持 300x300 完整窗口尺寸而非缩成残窗
    const petit::Rect c_edge = petit::compute_aim_local_crop_rect({1250, 690}, 1280, 720, 1.0, 300.0);
    EXPECT_EQ(c_edge.w, 300);
    EXPECT_EQ(c_edge.h, 300);
    EXPECT_EQ(c_edge.right(), 1280);
    EXPECT_EQ(c_edge.bottom(), 720);

    // 触边检测：贴近窗口内缘触发，但贴近整帧右边界（外面已无画幅）不误触发
    EXPECT_TRUE(petit::is_point_near_local_crop_edge({660, 360}, c720, 1280, 720, 1.0, 32.0));
    EXPECT_FALSE(petit::is_point_near_local_crop_edge({800, 360}, c720, 1280, 720, 1.0, 32.0));
    EXPECT_FALSE(petit::is_point_near_local_crop_edge({1270, 690}, c_edge, 1280, 720, 1.0, 32.0));

    // 3b. Coarse-to-Fine 核心行为：
    //   - 正常命中：仅调局部窗，不调全海面，彻底屏蔽窗外 420px 远处干扰鱼（无跳锁）；
    //   - 局部失锁：立刻回退全海面复检；
    //   - 局部触边：标记 fallback_due_to_edge 并无感回退全海面复检。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 120);
    auto make_shadow = [](int x, int y, double score = 0.75) {
        petit::FishShadow f{};
        f.cx = x;
        f.cy = y;
        f.box = {x - 24, y - 12, 48, 24};
        f.score = score;
        f.from_onnx = true;
        return f;
    };

    // 场景 1：正常命中 + 屏蔽远鱼
    {
        int local_calls = 0;
        int full_calls = 0;
        petit::LocalFishDetectFn local_fn = [&](const petit::ImageView&, const petit::Rect& crop) {
            ++local_calls;
            // 只有落在 crop 里的目标鱼会被局部检测返回，远处 (350, 360) 鱼物理不可见
            std::vector<petit::FishShadow> out;
            if (810 >= crop.x && 810 < crop.right() && 362 >= crop.y && 362 < crop.bottom()) {
                out.push_back(make_shadow(810, 362));
            }
            return out;
        };
        auto full_fn = [&](const petit::ImageView&) {
            ++full_calls;
            return std::vector<petit::FishShadow>{make_shadow(350, 360, 0.95), make_shadow(810, 362, 0.75)};
        };
        const auto m = petit::detect_aim_fish_coarse_to_fine(
            frame.view(), {800, 360}, {700, 360}, petit::BobberState::Miss, 1.0, 165.0,
            /*allow_local_crop=*/true, local_fn, full_fn);
        EXPECT_TRUE(m.used_local_crop);
        EXPECT_FALSE(m.fell_back_to_full);
        EXPECT_FALSE(m.fallback_due_to_edge);
        EXPECT_TRUE(m.matched.has_value());
        EXPECT_EQ(m.matched->cx, 810);
        EXPECT_EQ(local_calls, 1);
        EXPECT_EQ(full_calls, 0);
    }

    // 场景 2：局部失锁 -> 无感回退全海面找回目标
    {
        int local_calls = 0;
        int full_calls = 0;
        petit::LocalFishDetectFn local_fn = [&](const petit::ImageView&, const petit::Rect&) {
            ++local_calls;
            return std::vector<petit::FishShadow>{};
        };
        auto full_fn = [&](const petit::ImageView&) {
            ++full_calls;
            return std::vector<petit::FishShadow>{make_shadow(910, 365)};
        };
        const auto m = petit::detect_aim_fish_coarse_to_fine(
            frame.view(), {800, 360}, {700, 360}, petit::BobberState::Miss, 1.0, 165.0,
            /*allow_local_crop=*/true, local_fn, full_fn);
        EXPECT_TRUE(m.used_local_crop);
        EXPECT_TRUE(m.fell_back_to_full);
        EXPECT_FALSE(m.fallback_due_to_edge);
        EXPECT_TRUE(m.matched.has_value());
        EXPECT_EQ(m.matched->cx, 910);
        EXPECT_EQ(local_calls, 1);
        EXPECT_EQ(full_calls, 1);
    }

    // 场景 3：目标贴近局部窗内缘（触边）-> 触发触边回退全海面复检
    {
        int local_calls = 0;
        int full_calls = 0;
        petit::LocalFishDetectFn local_fn = [&](const petit::ImageView&, const petit::Rect& crop) {
            ++local_calls;
            // 目标已游至 crop 右边缘内 14px (< 32px)
            return std::vector<petit::FishShadow>{make_shadow(crop.right() - 14, 360)};
        };
        auto full_fn = [&](const petit::ImageView&) {
            ++full_calls;
            return std::vector<petit::FishShadow>{make_shadow(938, 360)};
        };
        const auto m = petit::detect_aim_fish_coarse_to_fine(
            frame.view(), {800, 360}, {700, 360}, petit::BobberState::Miss, 1.0, 165.0,
            /*allow_local_crop=*/true, local_fn, full_fn);
        EXPECT_TRUE(m.used_local_crop);
        EXPECT_TRUE(m.fell_back_to_full);
        EXPECT_TRUE(m.fallback_due_to_edge);
        EXPECT_TRUE(m.matched.has_value());
        EXPECT_EQ(m.matched->cx, 938);
        EXPECT_EQ(local_calls, 1);
        EXPECT_EQ(full_calls, 1);
    }

    // 3c. aim_and_cast_reticle_guarded 闭环验证：首拍全图、第 2..3 拍局部裁窗命中不调全图、第 4 拍失锁回退全图、最终命中松手。
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 4);
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.bobber.set_templates(make_minimal_bobber_tpl_v11(), {});
        V11FakeClock clk;
        V11NoopTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));

        int frame_no = 0;
        int full_calls = 0;
        int local_calls = 0;
        V11ScriptFrames frames{[&](int) {
            ++frame_no;
            return frame.clone();
        }};
        V11ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                     const petit::ReticleClassifierAI*) {
            petit::BobberHit h{};
            h.ai_used = true;
            h.scale = 1.0;
            // 浮标每帧向目标鱼 (820, 360) 稳定推进 16px，避免触发 dist_stall 限位，
            // 同时跨越多个 0.12s 鱼影刷新周期以充分验证：首拍全图 -> 局部裁窗 -> 失锁回退 -> 再次局部裁窗 -> HitCast。
            if (frame_no <= 8) {
                h.state = petit::BobberState::Miss;
                h.ai_label = petit::ReticleClass::Miss;
                h.ai_confidence = 0.88;
                h.ai_probs = {0.02, 0.88, 0.08, 0.02};
                h.center = {692 + frame_no * 16, 360};
            } else {
                h.state = petit::BobberState::Hit;
                h.ai_label = petit::ReticleClass::Solid;
                h.ai_confidence = 0.95;
                h.ai_probs = {0.01, 0.03, 0.95, 0.01};
                h.center = {822, 360};
            }
            return h;
        });

        auto full_fn = [&](const petit::ImageView&) {
            ++full_calls;
            return std::vector<petit::FishShadow>{make_shadow(820, 360)};
        };
        petit::LocalFishDetectFn local_fn = [&](const petit::ImageView&, const petit::Rect& crop) {
            ++local_calls;
            EXPECT_EQ(crop.w, 300);
            EXPECT_EQ(crop.h, 300);
            // 第 2 次局部调用模拟瞬间失锁，迫使系统无感回退全海面
            if (local_calls == 2) {
                return std::vector<petit::FishShadow>{};
            }
            return std::vector<petit::FishShadow>{make_shadow(822, 360)};
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {820, 360}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, full_fn, std::nullopt,
            petit::CastStrategy::V034Classic, local_fn);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_TRUE(ar.cast_released);
        EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);
        EXPECT_TRUE(local_calls >= 2);
        EXPECT_TRUE(full_calls >= 2); // 至少包含首拍全海面 + 第 2 次局部失锁后的无感回退
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 3d. 真实 fish_det.onnx 局部裁窗端到端精度与排除远鱼验证。
    const fs::path repo_res = resolve_repo_resource_dir_v11();
    const fs::path fish_model = repo_res / "model/detect/fishing/fish_det.onnx";
    if (petit::OrtRuntime::instance().available() && fs::is_regular_file(fish_model)) {
        petit::FishDetectorOnnx fish_ai;
        EXPECT_TRUE(fish_ai.load(fish_model, 2));
        petit::CoordMapper mapper(1280, 720);
        // 画面有两条鱼：目标鱼 (900, 360) 与远方另一条鱼 (680, 520)（相距 ~272px，位于 300x300 局部窗外）
        const petit::Image two_fish = make_coastal_fish_scene_1280x720({{900, 360}, {680, 520}}, false, false);
        petit::OceanSegmentResult oc{};
        oc.from_onnx = true;
        oc.mask_small = make_right_ocean_mask_320x180(140, 35);
        oc.ocean_ratio = 0.45;
        const petit::Rect local_roi = petit::compute_aim_local_crop_rect({900, 360}, 1280, 720, 1.0, 300.0);
        const auto local_hits = petit::detect_fish_shadows_in_local_crop(
            two_fish.view(), mapper, local_roi, oc, fish_ai, {}, std::nullopt, "all", 6.0);
        EXPECT_EQ(local_hits.size(), std::size_t{1});
        EXPECT_NEAR(local_hits[0].cx, 900.0, 14.0);
        EXPECT_NEAR(local_hits[0].cy, 360.0, 14.0);
    }
}

// 4. 多帧卡尔曼活体微动过滤、静止暗斑降权、瞬时浪花过滤与游速 (vx, vy) 预判。
PETIT_TEST(V11KalmanFishTrackerLivenessAndVelocity) {
    auto mk = [](int cx, int cy, double score, bool from_onnx = true, bool gold = false) {
        petit::FishShadow f{};
        f.cx = cx;
        f.cy = cy;
        f.box = {cx - 26, cy - 12, 52, 24};
        f.area_px_720 = 360;
        f.score = score;
        f.from_onnx = from_onnx;
        f.is_gold = gold;
        f.quality = petit::classify_fish_quality(f);
        return f;
    };

    // 4a. 恒速斜向游动鱼 (vx=64, vy=-32) 叠加测量噪声：卡尔曼速度平滑收敛 + 掉头无滞后拖尾。
    {
        petit::FishShadowTracker tracker;
        constexpr double kNoiseX[6] = {0.0, 3.0, -3.0, 2.0, -2.0, 1.0};
        constexpr double kNoiseY[6] = {0.0, -2.0, 2.0, -1.0, 2.0, -1.0};
        int tid = 0;
        for (int i = 0; i < 6; ++i) {
            const double t = 10.0 + i * 0.15;
            const int x = static_cast<int>(std::lround(700.0 + 64.0 * (i * 0.15) + kNoiseX[i]));
            const int y = static_cast<int>(std::lround(400.0 - 32.0 * (i * 0.15) + kNoiseY[i]));
            const auto snaps = tracker.update(t, {mk(x, y, 0.72)}, 1.0);
            EXPECT_EQ(snaps.size(), std::size_t{1});
            tid = snaps[0].track_id;
        }
        const auto tr = tracker.find_track(tid);
        EXPECT_TRUE(tr.has_value());
        EXPECT_EQ(tr->confirm_streak, 6);
        EXPECT_TRUE(tr->confirmed);
        EXPECT_TRUE(tr->is_moving);
        EXPECT_FALSE(tr->is_stationary_suspect);
        EXPECT_TRUE(tr->total_travel_px >= 40.0);
        EXPECT_TRUE(tr->liveness_score >= 0.75);
        EXPECT_TRUE(tr->has_reliable_velocity());
        EXPECT_NEAR(tr->vx, 64.0, 12.0);
        EXPECT_NEAR(tr->vy, -32.0, 10.0);

        // 0.25s 前向预测
        const auto pred = tracker.predict_position(tid, 10.75 + 0.25, 1.0);
        EXPECT_TRUE(pred.has_value());
        EXPECT_NEAR(pred->first, tr->x + tr->vx * 0.25, 1.0);
        EXPECT_NEAR(pred->second, tr->y + tr->vy * 0.25, 1.0);

        // 鱼影突然掉头向左下游 (-70, +35)：2 帧内迅速反转速度方向
        (void)tracker.update(10.90, {mk(static_cast<int>(std::lround(tr->x - 11.0)),
                                        static_cast<int>(std::lround(tr->y + 6.0)), 0.72)}, 1.0);
        (void)tracker.update(11.05, {mk(static_cast<int>(std::lround(tr->x - 22.0)),
                                        static_cast<int>(std::lround(tr->y + 12.0)), 0.72)}, 1.0);
        const auto tr_rev = tracker.find_track(tid);
        EXPECT_TRUE(tr_rev.has_value());
        EXPECT_TRUE(tr_rev->vx < -20.0);
        EXPECT_TRUE(tr_rev->vy > 5.0);
    }

    // 4b. 单帧即逝低置信浪花闪斑被过滤；高置信真鱼 & 静态非 ONNX 单帧测试仍正常放行。
    {
        petit::FishShadowTracker tracker;
        const auto snaps1 = tracker.update(20.0, {mk(820, 340, 0.34, /*from_onnx=*/true)}, 1.0);
        EXPECT_EQ(snaps1.size(), std::size_t{1});
        EXPECT_FALSE(snaps1[0].confirmed);
        EXPECT_TRUE(tracker.confirmed_tracks().empty());
        EXPECT_TRUE(tracker.ranked_shadows({640, 410}, "all", /*require_confirmed=*/true).empty());

        // 下一帧浪花消失 -> 零确认；连续 4 帧未出现 -> 自动淘汰
        for (int k = 1; k <= 4; ++k) {
            (void)tracker.update(20.0 + k * 0.15, {}, 1.0);
        }
        EXPECT_TRUE(tracker.active_tracks().empty());

        // 高置信单帧真鱼 (score=0.72 >= 0.62) 与非 ONNX 静态检测单帧均不漏选
        (void)tracker.update(25.0, {mk(850, 320, 0.72, true), mk(920, 340, 0.45, false)}, 1.0);
        EXPECT_EQ(tracker.confirmed_tracks(/*include_high_conf_first_frame=*/true).size(), std::size_t{2});
    }

    // 4c. 岸边长时间纹丝不动暗斑降权（优先锁游动真鱼），且绝不误杀刚刷出/短停 (<2.5s) 真鱼！
    {
        const petit::Image ocean = make_right_ocean_mask_320x180(140, 20); // x>=560 是海，565 属于近岸
        petit::FishShadowTracker tracker;
        const petit::Point player_pt{640, 410};

        // 先模拟岸边暗斑 (568, 380，距角色仅 78px！) 静止驻留 1.2s（短停阶段 <2.5s）：此时绝不能误判成静止暗斑。
        for (int i = 0; i <= 4; ++i) {
            (void)tracker.update(30.0 + i * 0.30, {mk(568, 380, 0.68)}, 1.0, ocean.view(), 1280, 720);
        }
        const auto short_pause = tracker.select_best_track(player_pt, "all", true, true, 1.0);
        EXPECT_TRUE(short_pause.has_value());
        EXPECT_FALSE(short_pause->is_stationary_suspect);
        EXPECT_TRUE(short_pause->near_shore);

        // 继续驻留至 4.8s，同时远处出现一条真实游动真鱼（从 (820, 360) 游到 (892, 340)，距角色 ~220px 远于岸斑 78px！）
        for (int i = 5; i <= 16; ++i) {
            const double t = 30.0 + i * 0.30;
            std::vector<petit::FishShadow> dets;
            dets.push_back(mk(568 + (i % 2), 380, 0.68)); // 岸边暗斑原地 ±1px 纹丝不动
            if (i >= 10) {
                const int step = i - 10;
                dets.push_back(mk(820 + step * 12, 360 - step * 4, 0.66)); // 开阔海面真实游动鱼
            }
            (void)tracker.update(t, dets, 1.0, ocean.view(), 1280, 720);
        }
        const auto ranked = tracker.ranked_shadows(player_pt, "all", true, true, 1.0);
        EXPECT_EQ(ranked.size(), std::size_t{2});
        // 真实游动鱼虽距角色更远，但凭借活体加分 + 岸边静止暗斑降权，稳居第一位！
        EXPECT_TRUE(ranked[0].cx >= 860);
        EXPECT_NEAR(ranked[1].cx, 568.0, 2.0);

        const auto best = tracker.select_best_track(player_pt, "all", true, true, 1.0);
        EXPECT_TRUE(best.has_value());
        EXPECT_TRUE(best->is_moving);
        EXPECT_FALSE(best->is_stationary_suspect);
        EXPECT_TRUE(best->liveness_score >= 0.78);

        const auto shore_spot = tracker.match_near({568, 380}, 30.0, 1.0, false);
        EXPECT_TRUE(shore_spot.has_value());
        EXPECT_TRUE(shore_spot->is_stationary_suspect);
        EXPECT_TRUE(shore_spot->stationary_age_s >= 4.0);
        EXPECT_TRUE(shore_spot->liveness_score < 0.45);
    }
}

// 5. 专模专用 2+2 核双模型并行推理：线程安全 + t-1 ROI 并行 + 静止缓存零重跑 + 真实 ONNX 串行 vs 并发实测耗时。
PETIT_TEST(V11DualModelParallel2Plus2AndRealOnnxBenchmark) {
    const fs::path repo_res = resolve_repo_resource_dir_v11();
    const fs::path seg_model = repo_res / "model/coastal/coastal_seg.onnx";
    const fs::path fish_model = repo_res / "model/detect/fishing/fish_det.onnx";
    if (!petit::OrtRuntime::instance().available() ||
        !fs::is_regular_file(seg_model) || !fs::is_regular_file(fish_model)) {
        std::cout << "  [V11] ORT or models unavailable, skipping real ONNX benchmark\n";
        return;
    }

    petit::ResourceResolver resolver(repo_res, fs::path{});
    petit::CoastalAiBundle bundle;
    petit::CoastalAiLoadOptions load_opts{};
    load_opts.inference = petit::InferenceConfig::from_cores(/*real_cores=*/8, /*configured=*/4);
    load_opts.enable_beach_seg = false;
    load_opts.load_beachcombing_detectors = false;
    EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, load_opts));
    EXPECT_TRUE(bundle.segmenter.ready());
    EXPECT_TRUE(bundle.fish.ready());
    EXPECT_EQ(bundle.segmenter.intra_threads(), 2);
    EXPECT_EQ(bundle.fish.intra_threads(), 2);
    if (bundle.reticle.ready()) {
        EXPECT_EQ(bundle.reticle.intra_threads(), 4);
    }

    const petit::Image frame = make_coastal_fish_scene_1280x720({{900, 360}}, /*add_shore_dark_blotch=*/true, true);
    petit::CoordMapper mapper(1280, 720);

    // 5a. 首帧无 prev_seg：双模型 2+2 核真并行，汇合后按当前帧 t 掩膜严格 6px 精滤。
    petit::CoastalParallelOptions opt_first{};
    opt_first.use_prev_mask_roi = true;
    opt_first.skip_seg_when_cached = false;
    const auto r0 = bundle.segment_and_detect_fish_parallel(frame.view(), nullptr, opt_first);
    EXPECT_TRUE(r0.ran_in_parallel);
    EXPECT_FALSE(r0.reused_cached_seg);
    EXPECT_TRUE(r0.seg.has_value());
    EXPECT_TRUE(!r0.fish_boxes.empty());
    EXPECT_TRUE(r0.seg_ms > 0.0 && r0.fish_ms > 0.0 && r0.total_ms > 0.0);

    // 5b. 巡逻连续帧：用 t-1 海面掩膜构造紧致 ROI 与当前帧 t coastal_seg 真并行，
    //     汇合后严格以本帧 t 的 ocean_mask + pier_mask 执行 6px 硬门禁精滤。
    petit::CoastalSegResult prev_seg{};
    prev_seg.ocean_mask = make_right_ocean_mask_320x180(/*x_water_start_small=*/140, /*y_start_small=*/35);
    prev_seg.pier_mask = petit::Image(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = 70; y < 105; ++y) {
        for (int x = 130; x < 185; ++x) prev_seg.pier_mask.row(y)[x] = 255; // 覆盖原图 (520..740, 280..420) 码头
    }
    prev_seg.ocean_ratio = 0.45;
    prev_seg.from_onnx = true;

    const auto r1 = bundle.segment_and_detect_fish_parallel(frame.view(), &prev_seg, opt_first);
    EXPECT_TRUE(r1.ran_in_parallel);
    EXPECT_FALSE(r1.reused_cached_seg);
    EXPECT_TRUE(r1.seg.has_value());
    EXPECT_TRUE(r1.seg->from_onnx);
    EXPECT_TRUE(r1.fish_search_roi.has_value());
    EXPECT_TRUE(r1.fish_search_roi->w < 1280); // 确认确实使用了 t-1 海面紧致 ROI 而非整帧
    const auto scene_t = petit::build_coastal_scene_from_onnx_seg(frame.view(), *r1.seg, &mapper);
    EXPECT_TRUE(scene_t.used_coastal_seg_onnx);
    // 用当前帧 t 完整海面与码头掩膜做 6px 硬门禁精滤，验证保留海内真鱼 (900,360) 且拒掉岸边暗斑 (542,360)
    const auto filtered_t = petit::filter_onnx_fish_boxes(
        frame.view(), mapper, r1.fish_boxes, prev_seg.ocean_mask.view(),
        prev_seg.pier_mask.view(), std::nullopt, "all", 55.0, 585.0, 6.0);
    EXPECT_TRUE(!filtered_t.empty());
    EXPECT_NEAR(filtered_t[0].cx, 900.0, 14.0);
    EXPECT_NEAR(filtered_t[0].cy, 360.0, 14.0);
    for (const auto& f : filtered_t) {
        EXPECT_TRUE(f.cx >= 560);
    }

    // 5c. 静止镜头定点钓鱼缓存复用模式：零重跑 coastal_seg (seg_ms == 0.0, reused_cached_seg == true)。
    petit::CoastalParallelOptions opt_cached{};
    opt_cached.skip_seg_when_cached = true;
    const auto r_cached = bundle.segment_and_detect_fish_parallel(frame.view(), &prev_seg, opt_cached);
    EXPECT_TRUE(r_cached.reused_cached_seg);
    EXPECT_FALSE(r_cached.ran_in_parallel);
    EXPECT_NEAR(r_cached.seg_ms, 0.0, 1e-9);
    EXPECT_TRUE(r_cached.seg.has_value());
    EXPECT_TRUE(!r_cached.fish_boxes.empty());

    // 5d. 真实 ONNX 串行 vs 并发 2+2 核耗时实测（预热 2 轮 + 实测 8 轮）与并发线程安全一致性校验。
    constexpr int kWarmup = 2;
    constexpr int kIters = 8;
    for (int i = 0; i < kWarmup; ++i) {
        (void)bundle.segmenter.segment(frame.view(), 320, 180, 0.50, 0.50);
        (void)bundle.fish.detect_with_ocean_mask(frame.view(), prev_seg.ocean_mask.view(), prev_seg.pier_mask.view());
        (void)bundle.segment_and_detect_fish_parallel(frame.view(), &prev_seg, opt_first);
    }

    std::vector<double> serial_full_ms;
    std::vector<double> serial_roi_ms;
    std::vector<double> parallel_roi_ms;
    std::vector<double> parallel_seg_ms;
    std::vector<double> parallel_fish_ms;
    std::vector<double> cached_fish_ms;
    serial_full_ms.reserve(kIters);
    serial_roi_ms.reserve(kIters);
    parallel_roi_ms.reserve(kIters);
    parallel_seg_ms.reserve(kIters);
    parallel_fish_ms.reserve(kIters);
    cached_fish_ms.reserve(kIters);

    for (int i = 0; i < kIters; ++i) {
        // 串行基线 A：coastal_seg + 全图 fish_det
        const auto s0 = std::chrono::steady_clock::now();
        const auto seg_s = bundle.segmenter.segment(frame.view(), 320, 180, 0.50, 0.50);
        const auto fish_full = bundle.fish.detect(frame.view(), 0.18, 0.24, 0.45);
        const auto s1 = std::chrono::steady_clock::now();
        EXPECT_TRUE(seg_s.has_value());
        EXPECT_TRUE(!fish_full.empty());
        serial_full_ms.push_back(std::chrono::duration<double, std::milli>(s1 - s0).count());

        // 串行 B：coastal_seg + 海面 ROI fish_det
        const auto r_s0 = std::chrono::steady_clock::now();
        const auto seg_r = bundle.segmenter.segment(frame.view(), 320, 180, 0.50, 0.50);
        const auto fish_r = bundle.fish.detect_with_ocean_mask(
            frame.view(), prev_seg.ocean_mask.view(), prev_seg.pier_mask.view(), 0.18, 0.24, 0.45);
        const auto r_s1 = std::chrono::steady_clock::now();
        EXPECT_TRUE(seg_r.has_value());
        EXPECT_TRUE(!fish_r.empty());
        serial_roi_ms.push_back(std::chrono::duration<double, std::milli>(r_s1 - r_s0).count());

        // 并行 C：2+2 核双模型真并发（t-1 ROI + 当前帧 coastal_seg）
        const auto par = bundle.segment_and_detect_fish_parallel(frame.view(), &prev_seg, opt_first);
        EXPECT_TRUE(par.ran_in_parallel);
        EXPECT_TRUE(par.seg.has_value());
        EXPECT_TRUE(!par.fish_boxes.empty());
        const double pcx = 0.5 * (par.fish_boxes[0].x1 + par.fish_boxes[0].x2);
        const double pcy = 0.5 * (par.fish_boxes[0].y1 + par.fish_boxes[0].y2);
        EXPECT_NEAR(pcx, 900.0, 14.0);
        EXPECT_NEAR(pcy, 360.0, 14.0);
        parallel_roi_ms.push_back(par.total_ms);
        parallel_seg_ms.push_back(par.seg_ms);
        parallel_fish_ms.push_back(par.fish_ms);

        // 缓存复用 D：定点钓鱼零重跑 coastal_seg
        const auto cached = bundle.segment_and_detect_fish_parallel(frame.view(), &prev_seg, opt_cached);
        EXPECT_TRUE(cached.reused_cached_seg);
        EXPECT_TRUE(!cached.fish_boxes.empty());
        cached_fish_ms.push_back(cached.total_ms);
    }

    auto mean_of = [](const std::vector<double>& v) {
        return std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(std::max<std::size_t>(1, v.size()));
    };
    const double med_serial_full = median_of(serial_full_ms);
    const double med_serial_roi = median_of(serial_roi_ms);
    const double med_parallel_roi = median_of(parallel_roi_ms);
    const double med_cached = median_of(cached_fish_ms);
    const double speedup_vs_full = med_serial_full / std::max(0.01, med_parallel_roi);
    const double speedup_vs_roi = med_serial_roi / std::max(0.01, med_parallel_roi);

    std::cout << "  [V11 2+2 ONNX Benchmark (" << kIters << " iters, seg=2T, fish=2T)]\n"
              << "    Serial (seg + full fish)   : median=" << med_serial_full << "ms, mean=" << mean_of(serial_full_ms) << "ms\n"
              << "    Serial (seg + ROI fish)    : median=" << med_serial_roi << "ms, mean=" << mean_of(serial_roi_ms) << "ms\n"
              << "    Parallel 2+2 (t-1 ROI+seg) : median=" << med_parallel_roi << "ms, mean=" << mean_of(parallel_roi_ms)
              << "ms (seg=" << median_of(parallel_seg_ms) << "ms, fish=" << median_of(parallel_fish_ms)
              << "ms, speedup_vs_full=" << speedup_vs_full << "x, speedup_vs_roi=" << speedup_vs_roi << "x)\n"
              << "    Cached Fixed (ROI fish)    : median=" << med_cached << "ms, mean=" << mean_of(cached_fish_ms) << "ms\n";

    // 并行单帧墙钟耗时必须明显低于双模型串行总和（宽松容差防 CI 宿主机抖动，同时验证真并发收益）。
    EXPECT_TRUE(med_parallel_roi < med_serial_full * 0.95);
    EXPECT_TRUE(med_cached < med_serial_full * 0.85);
}

// 6. 回归：coastal_micro_runner 多角度复核调用 detect_fish_shadows 必须透传 fish_onnx，
//    严禁漏传导致误退化调用离线测试替身 FishDetector。
PETIT_TEST(V11CoastalMicroRunnerMultiAngleVerifyUsesFishDetOnnxNotFallback) {
    struct FallbackFishSpyEngine final : public petit::IFishInferenceEngine {
        int calls = 0;
        bool is_loaded() const override { return true; }
        petit::Result<petit::RawYoloTensor> run(const std::vector<float>&, int input_w, int input_h) override {
            ++calls;
            // 1280x720 -> 640x360 letterbox (scale=0.5, pad_x=0, pad_y=140)
            const double scale = std::min(static_cast<double>(input_w) / 1280.0,
                                          static_cast<double>(input_h) / 720.0);
            const double pad_x = static_cast<double>((input_w - static_cast<int>(std::lround(1280.0 * scale))) / 2);
            const double pad_y = static_cast<double>((input_h - static_cast<int>(std::lround(720.0 * scale))) / 2);
            petit::RawYoloTensor t{};
            t.dim0 = 1;
            t.dim1 = 1;
            t.dim2 = 6;
            t.data = {
                static_cast<float>(860.0 * scale + pad_x),
                static_cast<float>(340.0 * scale + pad_y),
                static_cast<float>(920.0 * scale + pad_x),
                static_cast<float>(380.0 * scale + pad_y),
                0.92f,
                0.0f,
            };
            return petit::Result<petit::RawYoloTensor>::success(std::move(t));
        }
    };

    const fs::path repo_res = resolve_repo_resource_dir_v11();
    const fs::path fish_model = repo_res / "model/detect/fishing/fish_det.onnx";
    if (!petit::OrtRuntime::instance().available() || !fs::is_regular_file(fish_model)) {
        std::cout << "  [V11] ORT or fish_det.onnx unavailable, skipping micro_runner fish_onnx regression\n";
        return;
    }

    petit::CoastalAiBundle bundle;
    EXPECT_TRUE(bundle.fish.load(fish_model, /*intra_threads=*/2));
    EXPECT_TRUE(bundle.fish.ready());

    // 构造右海鱼影场景：x>=560 为纯深蓝海面，鱼位于 (900, 360) 落在可抛范围内。
    const petit::Image scene = make_coastal_fish_scene_1280x720({{900, 360}}, false, false);
    petit::CoordMapper mapper(1280, 720);
    auto spy_engine = std::make_shared<FallbackFishSpyEngine>();
    petit::FishDetector fallback_detector(spy_engine);

    // 6a. 反证基线：若漏传 fish_onnx=nullptr，detect_fish_shadows 会回退触发离线 fallback_detector！
    const auto fallback_fish = petit::detect_fish_shadows(
        scene.view(), mapper, nullptr, &fallback_detector, true, std::nullopt, "all", nullptr);
    EXPECT_TRUE(!fallback_fish.empty());
    EXPECT_TRUE(spy_engine->calls >= 1);
    spy_engine->calls = 0;

    // 6b. 正证回归：run_coastal_micro_slice 第 1 tick 锁右海，第 2 tick 进入 MultiAngleFishVerifier
    //     多角度复核循环（含 WaitAndCaptureSettle + YawTowardOceanAndCapture）；
    //     全程均应命中 fish_det.onnx，0 次回退到 fallback_detector！
    V11ScriptFrames frames([&](int) { return scene.clone(); });
    V11NoopTouch touch_hw;
    petit::TouchGuard touch(touch_hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    V11FakeClock clock;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.coastal_ai = &bundle;
    ctx.fish_detector = &fallback_detector;

    petit::coastal::CoastalMicroConfig cfg{};
    cfg.mode = petit::coastal::CoastalMicroMode::FishingSlice;
    cfg.patrol_only = false;
    cfg.use_onnx = true;
    cfg.enable_tongs = false;
    cfg.max_ticks = 4;
    cfg.max_slice_s = 12.0;
    cfg.target_quality = "all";

    const auto res = petit::coastal::run_coastal_micro_slice(ctx, cfg);
    EXPECT_TRUE(res.ok);
    // 确认确实进入了 MultiAngleFishVerifier 多角度复核（初检帧 + 至少 2 帧复核抓图）
    EXPECT_TRUE(frames.idx >= 4);
    EXPECT_EQ(spy_engine->calls, 0);
}

// 7. 回归：单核预算（budget == 1，如 2/3 核设备 ≤50% 硬上限）禁止双模型并发，
//    segment_and_detect_fish_parallel 必须自动改为串行（先 1 核 coastal_seg，再用本帧最新掩膜 1 核 fish_det）。
PETIT_TEST(SegmentAndDetectFishSerialFallbackWhenBudgetOne) {
    const fs::path repo_res = resolve_repo_resource_dir_v11();
    const fs::path seg_model = repo_res / "model/coastal/coastal_seg.onnx";
    const fs::path fish_model = repo_res / "model/detect/fishing/fish_det.onnx";
    if (!petit::OrtRuntime::instance().available() ||
        !fs::is_regular_file(seg_model) || !fs::is_regular_file(fish_model)) {
        std::cout << "  [V11] ORT or models unavailable, skipping budget=1 serial fallback test\n";
        return;
    }

    petit::ResourceResolver resolver(repo_res, fs::path{});
    petit::CoastalAiBundle bundle;
    petit::CoastalAiLoadOptions opts{};
    // 模拟 2 核设备且外部试图请求 4 核：必须被硬封顶至 1 核并关闭并发门禁。
    opts.inference = petit::InferenceConfig::from_cores(/*real_cores=*/2, /*configured=*/4);

    EXPECT_TRUE(bundle.load_from_resolver_with_options(resolver, opts));
    EXPECT_FALSE(bundle.allow_parallel());
    EXPECT_EQ(bundle.load_report().inference.hard_cap_threads, 1);
    EXPECT_EQ(bundle.load_report().inference.effective_budget(), 1);
    EXPECT_TRUE(bundle.segmenter.ready());
    EXPECT_TRUE(bundle.fish.ready());
    EXPECT_EQ(bundle.segmenter.intra_threads(), 1);
    EXPECT_EQ(bundle.fish.intra_threads(), 1);
    if (bundle.reticle.ready()) {
        EXPECT_EQ(bundle.reticle.intra_threads(), 1);
    }

    const petit::Image frame = make_coastal_fish_scene_1280x720({{900, 360}}, /*add_shore_dark_blotch=*/true, true);
    petit::CoastalParallelOptions par_opts{};
    par_opts.use_prev_mask_roi = true;
    par_opts.skip_seg_when_cached = false;

    const auto res = bundle.segment_and_detect_fish_parallel(frame.view(), nullptr, par_opts);
    EXPECT_FALSE(res.ran_in_parallel);
    EXPECT_FALSE(res.reused_cached_seg);
    EXPECT_TRUE(res.seg.has_value());
    EXPECT_TRUE(res.seg->from_onnx);
    EXPECT_TRUE(!res.fish_boxes.empty());
    EXPECT_TRUE(res.fish_search_roi.has_value());
    EXPECT_TRUE(res.seg_ms > 0.0 && res.fish_ms > 0.0 && res.total_ms > 0.0);
}

// 8. 回归 (10a P01)：关联匹配前按 max_track_age_s 淘汰过期轨迹，且漏检时重置 confirm_streak（不破坏短遮挡 ID 维持）。
PETIT_TEST(FishShadowTrackerEvictsExpiredBeforeAssociationAndResetsConfirmStreak) {
    petit::FishTrackerConfig cfg{};
    cfg.max_miss_frames = 3;
    cfg.max_track_age_s = 1.0;
    cfg.min_confirm_streak = 2;
    petit::FishShadowTracker tracker(cfg);

    auto make_fish = [](int x, int y, double score = 0.45) {
        petit::FishShadow f{};
        f.cx = x;
        f.cy = y;
        f.box = petit::Rect{x - 10, y - 8, 20, 16};
        f.area_px_720 = 220;
        f.score = score;
        return f;
    };

    // 连续两帧确认 ID=1。
    const auto t1 = tracker.update(0.0, {make_fish(500, 300)}, 1.0);
    EXPECT_EQ(t1.size(), 1u);
    const int id1 = t1[0].track_id;
    const auto t2 = tracker.update(0.1, {make_fish(504, 300)}, 1.0);
    EXPECT_EQ(t2.size(), 1u);
    EXPECT_EQ(t2[0].track_id, id1);
    EXPECT_EQ(t2[0].confirm_streak, 2);

    // 漏检 1 帧：轨迹仍在但 confirm_streak 必须归零，防止误被当成连续命中。
    const auto t3 = tracker.update(0.2, {}, 1.0);
    EXPECT_EQ(t3.size(), 1u);
    EXPECT_EQ(t3[0].track_id, id1);
    EXPECT_EQ(t3[0].confirm_streak, 0);

    // 跨越 max_track_age_s (1.0s) 后同位置再出现鱼影：必须分配新 ID，禁止复活过期旧轨迹。
    const auto t4 = tracker.update(2.5, {make_fish(504, 300)}, 1.0);
    EXPECT_EQ(t4.size(), 1u);
    EXPECT_TRUE(t4[0].track_id != id1);
}
