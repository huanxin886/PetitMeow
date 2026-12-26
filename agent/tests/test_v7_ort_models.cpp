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
#include <limits>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/image.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"

namespace fs = std::filesystem;

namespace {

// 纯整数确定性 1280x720 海岸测试帧（与 Python ORT 基准脚本逐像素完全一致）。
petit::Image make_deterministic_coastal_frame_1280x720() {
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
            if (x >= 520 && x < 740 && y >= 280 && y < 420) {
                b = 58;
                g = 96;
                r = 148;
            }
            const double fdx = static_cast<double>(x - 900) / 32.0;
            const double fdy = static_cast<double>(y - 360) / 14.0;
            // 附带三角鱼尾轮廓（与 test_v11_fish_l1_engine.cpp 一致），避免 v8 多光照抗误检模型将纯椭圆当作岸边暗斑拒收。
            const bool in_tail =
                (x >= 926 && x <= 944 &&
                 std::abs(static_cast<double>(y - 360)) <= 2.5 + (x - 926) * 0.55);
            if (fdx * fdx + fdy * fdy <= 1.0 || in_tail) {
                b = 62;
                g = 40;
                r = 18;
            }
            const int rdx = x - 820;
            const int rdy = y - 400;
            const int r2 = rdx * rdx + rdy * rdy;
            if (r2 >= 16 * 16 && r2 <= 22 * 22) {
                b = 240;
                g = 240;
                r = 245;
            }
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    return img;
}

void maybe_dump_floats(const fs::path& dir, const char* filename, const std::vector<float>& data) {
    if (dir.empty() || data.empty()) {
        return;
    }
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::ofstream ofs(dir / filename, std::ios::binary | std::ios::trunc);
    if (ofs) {
        ofs.write(reinterpret_cast<const char*>(data.data()),
                  static_cast<std::streamsize>(data.size() * sizeof(float)));
    }
}

} // namespace

PETIT_TEST(V7ReticleCropBorderReplicateAndMobileScale) {
    // 1. 构造 1280x720 坐标编码图：像素 (x, y) 的 (B, G, R) 可唯一反推位置。
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = frame.row(y);
        for (int x = 0; x < 1280; ++x) {
            row[x * 3 + 0] = static_cast<std::uint8_t>(x & 0xFF);
            row[x * 3 + 1] = static_cast<std::uint8_t>(y & 0xFF);
            row[x * 3 + 2] = static_cast<std::uint8_t>(((x >> 4) + (y >> 4)) & 0xFF);
        }
    }

    // 720p 默认 ui_scale=1.0, vertical_scale=1.0 -> 192x144
    const petit::Image c720 = petit::ReticleClassifierAI::extract_crop_replicate(frame.view(), 640, 360, 1.0, 1.0);
    EXPECT_EQ(c720.width(), 192);
    EXPECT_EQ(c720.height(), 144);
    EXPECT_EQ(c720.channels(), 3);
    // 裁剪中心像素 (96, 72) 应严格等于原图 (640, 360)
    EXPECT_EQ(c720.ptr(96, 72)[0], frame.ptr(640, 360)[0]);
    EXPECT_EQ(c720.ptr(96, 72)[1], frame.ptr(640, 360)[1]);
    EXPECT_EQ(c720.ptr(96, 72)[2], frame.ptr(640, 360)[2]);

    // vertical_scale 钳位 [0.5, 1.5]
    const petit::Image c_lo = petit::ReticleClassifierAI::extract_crop_replicate(frame.view(), 640, 360, 1.0, 0.1);
    const petit::Image c_hi = petit::ReticleClassifierAI::extract_crop_replicate(frame.view(), 640, 360, 1.0, 3.0);
    EXPECT_EQ(c_lo.width(), 192);
    EXPECT_EQ(c_lo.height(), 72);
    EXPECT_EQ(c_hi.width(), 192);
    EXPECT_EQ(c_hi.height(), 216);

    // 移动端高分屏 2780x1264 等比缩放：ui_scale = 1264 / 720 = 1.755555...
    petit::Image mobile(2780, 1264, petit::PixelFormat::BGR24, 90);
    const double ui_scale = 1264.0 / 720.0;
    const petit::Image cmob = petit::ReticleClassifierAI::extract_crop_replicate(mobile.view(), 1390, 632, ui_scale, 1.0);
    EXPECT_EQ(cmob.width(), static_cast<int>(std::lround(192.0 * ui_scale)));
    EXPECT_EQ(cmob.height(), static_cast<int>(std::lround(144.0 * ui_scale)));

    // 左上角越界 BORDER_REPLICATE 验证：cx=5, cy=5 -> x0 = 5 - 96 = -91, y0 = 5 - 72 = -67
    const petit::Image c_tl = petit::ReticleClassifierAI::extract_crop_replicate(frame.view(), 5, 5, 1.0, 1.0);
    EXPECT_EQ(c_tl.width(), 192);
    EXPECT_EQ(c_tl.height(), 144);
    for (int dy = 0; dy < 67; ++dy) {
        for (int dx = 0; dx < 91; ++dx) {
            EXPECT_EQ(c_tl.ptr(dx, dy)[0], frame.ptr(0, 0)[0]);
            EXPECT_EQ(c_tl.ptr(dx, dy)[1], frame.ptr(0, 0)[1]);
            EXPECT_EQ(c_tl.ptr(dx, dy)[2], frame.ptr(0, 0)[2]);
        }
    }
    // 越界顶边但在图像水平范围内 (dx=100 -> sx=9, dy=0 -> sy=0) 应复制 (9, 0)
    EXPECT_EQ(c_tl.ptr(100, 0)[0], frame.ptr(9, 0)[0]);
    EXPECT_EQ(c_tl.ptr(100, 0)[1], frame.ptr(9, 0)[1]);

    // 右下角越界 BORDER_REPLICATE 验证：cx=1275, cy=715
    const petit::Image c_br = petit::ReticleClassifierAI::extract_crop_replicate(frame.view(), 1275, 715, 1.0, 1.0);
    EXPECT_EQ(c_br.ptr(191, 143)[0], frame.ptr(1279, 719)[0]);
    EXPECT_EQ(c_br.ptr(191, 143)[1], frame.ptr(1279, 719)[1]);
    EXPECT_EQ(c_br.ptr(191, 143)[2], frame.ptr(1279, 719)[2]);

    // 完全越界与过小帧安全返回空
    EXPECT_TRUE(petit::ReticleClassifierAI::extract_crop_replicate(frame.view(), -500, -500, 1.0, 1.0).empty());
    petit::Image tiny(16, 16, petit::PixelFormat::BGR24, 128);
    EXPECT_TRUE(petit::ReticleClassifierAI::extract_crop_replicate(tiny.view(), 8, 8, 1.0, 1.0).empty());

    // 预处理 NCHW RGB / 255.0f 与 BGRA32 兼容性
    petit::Image solid_bgr(128, 128, petit::PixelFormat::BGR24, 0);
    solid_bgr.fill_bgr(51, 102, 204);
    petit::Image solid_bgra(128, 128, petit::PixelFormat::BGRA32, 0);
    solid_bgra.fill_bgr(51, 102, 204);

    const auto t_bgr = petit::ReticleClassifierAI::preprocess_crop(solid_bgr.view(), 64, 64, 1.0, 1.0);
    const auto t_bgra = petit::ReticleClassifierAI::preprocess_crop(solid_bgra.view(), 64, 64, 1.0, 1.0);
    constexpr std::size_t kPlane = 96u * 96u;
    EXPECT_EQ(t_bgr.size(), 3u * kPlane);
    EXPECT_EQ(t_bgra.size(), 3u * kPlane);
    EXPECT_NEAR(t_bgr[0], 204.0 / 255.0, 1e-6);            // R 通道
    EXPECT_NEAR(t_bgr[kPlane], 102.0 / 255.0, 1e-6);       // G 通道
    EXPECT_NEAR(t_bgr[2u * kPlane], 51.0 / 255.0, 1e-6);   // B 通道
    EXPECT_NEAR(t_bgra[0], t_bgr[0], 1e-6);
    EXPECT_NEAR(t_bgra[2u * kPlane], t_bgr[2u * kPlane], 1e-6);
}

PETIT_TEST(V7ReticleSoftmaxAndNumericalStability) {
    // 极大值 max-shift 防溢出
    const float big_logits[4] = {1000.0f, 1002.0f, 999.0f, 998.0f};
    const auto res = petit::ReticleClassifierAI::decode_logits(big_logits, 4);
    EXPECT_TRUE(res.has_value());
    EXPECT_EQ(res->label, petit::ReticleClass::Miss);
    EXPECT_EQ(std::string(petit::reticle_class_to_string(res->label)), std::string("miss"));
    const double sum = res->probs[0] + res->probs[1] + res->probs[2] + res->probs[3];
    EXPECT_NEAR(sum, 1.0, 1e-9);
    const double expected_miss = std::exp(0.0) / (std::exp(-2.0) + std::exp(0.0) + std::exp(-3.0) + std::exp(-4.0));
    EXPECT_NEAR(res->confidence, expected_miss, 1e-9);
    EXPECT_NEAR(res->probs[1], expected_miss, 1e-9);

    // 4 类分别胜出
    const float solid_logits[4] = {-1.0f, 0.0f, 3.0f, 1.0f};
    const auto solid = petit::ReticleClassifierAI::decode_logits(solid_logits, 4);
    EXPECT_TRUE(solid.has_value());
    EXPECT_EQ(solid->label, petit::ReticleClass::Solid);
    EXPECT_EQ(std::string(petit::reticle_class_to_string(solid->label)), std::string("solid"));

    const float red_logits[4] = {-2.0f, -1.0f, 0.5f, 4.5f};
    const auto red = petit::ReticleClassifierAI::decode_logits(red_logits, 4);
    EXPECT_TRUE(red.has_value());
    EXPECT_EQ(red->label, petit::ReticleClass::Red);
    EXPECT_EQ(std::string(petit::reticle_class_to_string(red->label)), std::string("red"));

    // 异常输入
    const float nan_logits[4] = {0.0f, std::numeric_limits<float>::quiet_NaN(), 0.0f, 0.0f};
    EXPECT_FALSE(petit::ReticleClassifierAI::decode_logits(nan_logits, 4).has_value());
    EXPECT_FALSE(petit::ReticleClassifierAI::decode_logits(big_logits, 3).has_value());
    EXPECT_FALSE(petit::ReticleClassifierAI::decode_logits(nullptr, 4).has_value());
}

PETIT_TEST(V7CoastalSegPostprocessMorphOpenAndResize) {
    constexpr int kGW = 320;
    constexpr int kGH = 192;
    constexpr std::size_t kPlane = static_cast<std::size_t>(kGW) * static_cast<std::size_t>(kGH);
    std::vector<float> logits(3u * kPlane, 0.0f);

    // 默认全部为背景类 0
    for (std::size_t i = 0; i < kPlane; ++i) {
        logits[i] = 4.0f;
        logits[kPlane + i] = -4.0f;
        logits[2u * kPlane + i] = -4.0f;
    }

    auto set_cls = [&](int x, int y, int cls) {
        const std::size_t idx = static_cast<std::size_t>(y) * static_cast<std::size_t>(kGW) + static_cast<std::size_t>(x);
        logits[idx] = (cls == 0) ? 4.0f : -4.0f;
        logits[kPlane + idx] = (cls == 1) ? 4.0f : -4.0f;
        logits[2u * kPlane + idx] = (cls == 2) ? 4.0f : -4.0f;
    };

    // 贴右屏边与底屏边的大块海面：x in [200, 320), y in [64, 192)
    for (int y = 64; y < 192; ++y) {
        for (int x = 200; x < 320; ++x) {
            set_cls(x, y, 1);
        }
    }
    // 内部大块木码头：x in [80, 140), y in [80, 120)
    for (int y = 80; y < 120; ++y) {
        for (int x = 80; x < 140; ++x) {
            set_cls(x, y, 2);
        }
    }
    // 陆地孤立 1px / 2px 噪点，经 3x3 十字开运算后必须全部清除
    set_cls(20, 20, 1);
    set_cls(30, 30, 1);
    set_cls(31, 30, 1);
    set_cls(40, 40, 2);

    const auto seg = petit::CoastalSegmenterAI::postprocess_logits(logits.data(), kGW, kGH, 320, 180, 0.50, 0.50);
    EXPECT_TRUE(seg.has_value());
    EXPECT_TRUE(seg->from_onnx);
    EXPECT_EQ(seg->ocean_mask.width(), 320);
    EXPECT_EQ(seg->ocean_mask.height(), 180);
    EXPECT_EQ(seg->ocean_mask.channels(), 1);
    EXPECT_EQ(seg->pier_mask.width(), 320);
    EXPECT_EQ(seg->pier_mask.height(), 180);

    // 孤立噪点位置全部归 0
    EXPECT_EQ(seg->ocean_mask.row(19)[20], 0);
    EXPECT_EQ(seg->ocean_mask.row(28)[30], 0);
    EXPECT_EQ(seg->pier_mask.row(37)[40], 0);

    // 贴屏边角 (319, 179) 的海面应完整保留（不被腐蚀抹边）
    EXPECT_EQ(seg->ocean_mask.row(179)[319], 255);
    EXPECT_EQ(seg->ocean_mask.row(100)[260], 255);
    EXPECT_EQ(seg->pier_mask.row(95)[110], 255);

    // 海面面积占比约 (120 * 128) / (320 * 192) = 0.25，木码头约 (60 * 40) / (320 * 192) ≈ 0.039
    EXPECT_NEAR(seg->ocean_ratio, 0.25, 0.02);
    EXPECT_NEAR(seg->pier_ratio, 0.039, 0.01);
}

PETIT_TEST(V7FishLetterboxAndDecodeNms) {
    // 1. Letterbox 1280x720 -> 640x384 (nw=640, nh=360, pad_x=0, pad_y=12, scale=0.5)
    petit::Image img720(1280, 720, petit::PixelFormat::BGR24, 0);
    img720.fill_bgr(30, 150, 210);
    petit::FishLetterboxMeta meta720{};
    const auto t720 = petit::FishDetectorOnnx::preprocess_letterbox(img720.view(), &meta720);
    constexpr std::size_t kPlane = 640u * 384u;
    EXPECT_EQ(t720.size(), 3u * kPlane);
    EXPECT_EQ(meta720.resized_w, 640);
    EXPECT_EQ(meta720.resized_h, 360);
    EXPECT_EQ(meta720.pad_x, 0);
    EXPECT_EQ(meta720.pad_y, 12);
    EXPECT_NEAR(meta720.scale, 0.5, 1e-9);
    // 顶/底灰边 = 114 / 255
    EXPECT_NEAR(t720[0], 114.0 / 255.0, 1e-6);
    EXPECT_NEAR(t720[383u * 640u + 320u], 114.0 / 255.0, 1e-6);
    // 中心图像区 BGR -> RGB
    const std::size_t mid = 192u * 640u + 320u;
    EXPECT_NEAR(t720[mid], 210.0 / 255.0, 1e-6);
    EXPECT_NEAR(t720[kPlane + mid], 150.0 / 255.0, 1e-6);
    EXPECT_NEAR(t720[2u * kPlane + mid], 30.0 / 255.0, 1e-6);

    // 超宽屏 2780x1264 与方图 720x720 几何验证
    petit::Image wide(2780, 1264, petit::PixelFormat::BGR24, 50);
    petit::FishLetterboxMeta meta_wide{};
    (void)petit::FishDetectorOnnx::preprocess_letterbox(wide.view(), &meta_wide);
    EXPECT_EQ(meta_wide.resized_w, 640);
    EXPECT_EQ(meta_wide.resized_h, 291);
    EXPECT_EQ(meta_wide.pad_x, 0);
    EXPECT_EQ(meta_wide.pad_y, 46);

    petit::Image sq(720, 720, petit::PixelFormat::BGR24, 50);
    petit::FishLetterboxMeta meta_sq{};
    (void)petit::FishDetectorOnnx::preprocess_letterbox(sq.view(), &meta_sq);
    EXPECT_EQ(meta_sq.resized_w, 384);
    EXPECT_EQ(meta_sq.resized_h, 384);
    EXPECT_EQ(meta_sq.pad_x, 128);
    EXPECT_EQ(meta_sq.pad_y, 0);

    // 2. [1, 6, N] 解码 + 类别独立阈值 + 边界钳位 + 按类 NMS
    // 构造 5 个锚点（channels-first [1, 6, 5]）：
    //   0: fish  score=0.82 at (200, 112, 40, 20) -> orig (400, 200, 80, 40) -> [360,180,440,220]
    //   1: fish  score=0.55 at (204, 113, 40, 20) -> 高 IoU，应被 0 抑制
    //   2: gold  score=0.70 at (200, 112, 40, 20) -> 与 0 同位但不同类，按类 NMS 必须保留！
    //   3: gold  score=0.24 at (100, 100, 20, 20) -> 低于 conf_gold=0.26（尽管 >0.20），必须滤除
    //   4: fish  score=0.30 at (5, 14, 30, 30)    -> 越界原图左上角，必须钳位到 [0, 0, ...]
    constexpr int kN = 5;
    std::vector<float> raw(6u * kN, 0.0f);
    auto put = [&](int idx, float cx, float cy, float bw, float bh, float sf, float sg) {
        raw[0u * kN + idx] = cx;
        raw[1u * kN + idx] = cy;
        raw[2u * kN + idx] = bw;
        raw[3u * kN + idx] = bh;
        raw[4u * kN + idx] = sf;
        raw[5u * kN + idx] = sg;
    };
    put(0, 200.0f, 112.0f, 40.0f, 20.0f, 0.82f, 0.05f);
    put(1, 204.0f, 113.0f, 40.0f, 20.0f, 0.55f, 0.04f);
    put(2, 200.0f, 112.0f, 40.0f, 20.0f, 0.10f, 0.70f);
    put(3, 100.0f, 100.0f, 20.0f, 20.0f, 0.05f, 0.24f);
    put(4, 5.0f, 14.0f, 30.0f, 30.0f, 0.30f, 0.02f);

    const auto dets = petit::FishDetectorOnnx::decode_output(raw.data(), {1, 6, kN}, meta720, 0.20, 0.26, 0.45);
    EXPECT_EQ(dets.size(), std::size_t{3});
    // 按分数降序：0.82 (fish), 0.70 (gold), 0.30 (fish clamped)
    EXPECT_EQ(dets[0].class_id, 0);
    EXPECT_FALSE(dets[0].is_gold);
    EXPECT_NEAR(dets[0].score, 0.82, 1e-5);
    EXPECT_NEAR(dets[0].x1, 360.0, 1e-4);
    EXPECT_NEAR(dets[0].y1, 180.0, 1e-4);
    EXPECT_NEAR(dets[0].x2, 440.0, 1e-4);
    EXPECT_NEAR(dets[0].y2, 220.0, 1e-4);

    EXPECT_EQ(dets[1].class_id, 1);
    EXPECT_TRUE(dets[1].is_gold);
    EXPECT_NEAR(dets[1].score, 0.70, 1e-5);

    EXPECT_EQ(dets[2].class_id, 0);
    EXPECT_NEAR(dets[2].score, 0.30, 1e-5);
    EXPECT_NEAR(dets[2].x1, 0.0, 1e-6);
    EXPECT_NEAR(dets[2].y1, 0.0, 1e-6);
    EXPECT_NEAR(dets[2].x2, 40.0, 1e-4);
    EXPECT_NEAR(dets[2].y2, 34.0, 1e-4);

    // 转置布局 [1, N, 6] 一致性验证
    std::vector<float> raw_t(6u * kN, 0.0f);
    for (int i = 0; i < kN; ++i) {
        for (int a = 0; a < 6; ++a) {
            raw_t[static_cast<std::size_t>(i * 6 + a)] = raw[static_cast<std::size_t>(a * kN + i)];
        }
    }
    const auto dets_t = petit::FishDetectorOnnx::decode_output(raw_t.data(), {1, kN, 6}, meta720, 0.20, 0.26, 0.45);
    EXPECT_EQ(dets_t.size(), dets.size());
    EXPECT_NEAR(dets_t[0].score, dets[0].score, 1e-6);

    // 6 类 bpp_fishing_v5 (960x640, [1, 10, N]) 解码与类别归一化验证：
    // 0(single_shadow)+1(five_school) -> class_id=0 且跨类 NMS 去重；2(golden_shadow) -> class_id=1, is_gold=true；
    // 3(bobber)/4(aim_ring_solid)/5(aim_ring_dashed) 严禁误入鱼影结果。
    petit::FishLetterboxMeta meta960{};
    (void)petit::FishDetectorOnnx::preprocess_letterbox(img720.view(), &meta960, nullptr, 960, 640);
    EXPECT_EQ(meta960.input_w, 960);
    EXPECT_EQ(meta960.input_h, 640);
    EXPECT_NEAR(meta960.scale, 0.75, 1e-9);
    EXPECT_EQ(meta960.pad_y, 50);

    constexpr int kN6 = 6;
    std::vector<float> raw6(10u * kN6, 0.0f);
    auto put6 = [&](int idx, float cx, float cy, float bw, float bh, int cls, float score) {
        raw6[0u * kN6 + idx] = cx;
        raw6[1u * kN6 + idx] = cy;
        raw6[2u * kN6 + idx] = bw;
        raw6[3u * kN6 + idx] = bh;
        raw6[static_cast<std::size_t>(4 + cls) * kN6 + idx] = score;
    };
    put6(0, 300.0f, 200.0f, 60.0f, 30.0f, petit::kBppFishClassSingle, 0.88f);      // 保留 single_shadow
    put6(1, 303.0f, 201.0f, 60.0f, 30.0f, petit::kBppFishClassFiveSchool, 0.62f);  // 与 idx=0 高度重叠，应被跨类 NMS 抑制
    put6(2, 600.0f, 320.0f, 54.0f, 28.0f, petit::kBppFishClassFiveSchool, 0.76f);  // 独立鱼群 -> class_id=0, raw=1
    put6(3, 450.0f, 260.0f, 48.0f, 24.0f, petit::kBppFishClassGolden, 0.81f);      // 金鱼 -> class_id=1, is_gold=true
    put6(4, 500.0f, 290.0f, 26.0f, 26.0f, petit::kBppFishClassBobber, 0.95f);      // 浮漂 -> 忽略
    put6(5, 520.0f, 300.0f, 36.0f, 36.0f, petit::kBppFishClassAimSolid, 0.96f);    // 瞄准实圈 -> 忽略

    const auto dets6 = petit::FishDetectorOnnx::decode_output(raw6.data(), {1, 10, kN6}, meta960, 0.20, 0.26, 0.45);
    EXPECT_EQ(dets6.size(), std::size_t{3});
    EXPECT_EQ(dets6[0].class_id, 0);
    EXPECT_FALSE(dets6[0].is_gold);
    EXPECT_EQ(dets6[0].raw_class_id, petit::kBppFishClassSingle);
    EXPECT_NEAR(dets6[0].score, 0.88, 1e-5);
    EXPECT_EQ(dets6[1].class_id, 1);
    EXPECT_TRUE(dets6[1].is_gold);
    EXPECT_EQ(dets6[1].raw_class_id, petit::kBppFishClassGolden);
    EXPECT_NEAR(dets6[1].score, 0.81, 1e-5);
    EXPECT_EQ(dets6[2].class_id, 0);
    EXPECT_FALSE(dets6[2].is_gold);
    EXPECT_EQ(dets6[2].raw_class_id, petit::kBppFishClassFiveSchool);
    EXPECT_NEAR(dets6[2].score, 0.76, 1e-5);

    // 方案 A 全类解码：同一张 6 类输出张量同时拆出 fishes / bobbers / aim_rings。
    const auto all6 = petit::FishDetectorOnnx::decode_all_classes(
        raw6.data(), {1, 10, kN6}, meta960, 0.20, 0.26, 0.35, 0.35, 0.45);
    EXPECT_TRUE(all6.is_multiclass_6);
    EXPECT_EQ(all6.fishes.size(), std::size_t{3});
    EXPECT_EQ(all6.bobbers.size(), std::size_t{1});
    EXPECT_EQ(all6.bobbers[0].raw_class_id, petit::kBppFishClassBobber);
    EXPECT_NEAR(all6.bobbers[0].score, 0.95, 1e-5);
    EXPECT_EQ(all6.aim_rings.size(), std::size_t{1});
    EXPECT_EQ(all6.aim_rings[0].raw_class_id, petit::kBppFishClassAimSolid);
    EXPECT_NEAR(all6.aim_rings[0].score, 0.96, 1e-5);

    // 同锚点被禁用高分类（如 bobber=0.85, thr=2.0）不得掩盖合法目标类（aim_ring_solid=0.65 / single_shadow=0.72）。
    {
        constexpr int kNOverlap = 2;
        std::vector<float> raw_ov(10u * kNOverlap, 0.0f);
        auto set_box = [&](int idx, float cx, float cy, float bw, float bh) {
            raw_ov[0 * kNOverlap + idx] = cx;
            raw_ov[1 * kNOverlap + idx] = cy;
            raw_ov[2 * kNOverlap + idx] = bw;
            raw_ov[3 * kNOverlap + idx] = bh;
        };
        set_box(0, 420.0f, 240.0f, 40.0f, 40.0f);
        raw_ov[(4 + petit::kBppFishClassBobber) * kNOverlap + 0] = 0.85f;
        raw_ov[(4 + petit::kBppFishClassAimSolid) * kNOverlap + 0] = 0.65f;
        set_box(1, 700.0f, 360.0f, 52.0f, 26.0f);
        raw_ov[(4 + petit::kBppFishClassBobber) * kNOverlap + 1] = 0.85f;
        raw_ov[(4 + petit::kBppFishClassSingle) * kNOverlap + 1] = 0.72f;

        const auto aim_only = petit::FishDetectorOnnx::decode_all_classes(
            raw_ov.data(), {1, 10, kNOverlap}, meta960, 2.0, 2.0, 2.0, 0.40, 0.45);
        EXPECT_EQ(aim_only.aim_rings.size(), std::size_t{1});
        EXPECT_EQ(aim_only.aim_rings[0].raw_class_id, petit::kBppFishClassAimSolid);
        EXPECT_NEAR(aim_only.aim_rings[0].score, 0.65, 1e-5);

        const auto fish_only = petit::FishDetectorOnnx::decode_output(
            raw_ov.data(), {1, 10, kNOverlap}, meta960, 0.25, 0.20, 0.45);
        EXPECT_EQ(fish_only.size(), std::size_t{1});
        EXPECT_EQ(fish_only[0].raw_class_id, petit::kBppFishClassSingle);
        EXPECT_NEAR(fish_only[0].score, 0.72, 1e-5);
    }

    // 2 类旧模型 decode_all_classes 必须保持 is_multiclass_6==false 且辅助向量为空。
    const auto all2 = petit::FishDetectorOnnx::decode_all_classes(
        raw.data(), {1, 6, kN}, meta720, 0.20, 0.26, 0.35, 0.35, 0.45);
    EXPECT_FALSE(all2.is_multiclass_6);
    EXPECT_EQ(all2.fishes.size(), std::size_t{3});
    EXPECT_TRUE(all2.bobbers.empty());
    EXPECT_TRUE(all2.aim_rings.empty());
}

PETIT_TEST(V7OrtSessionGracefulDegradation) {
    petit::OrtSession empty_sess;
    EXPECT_FALSE(empty_sess.loaded());
    std::string err;
    EXPECT_FALSE(empty_sess.load("nonexistent_dir/missing_model.onnx", 2, &err));
    EXPECT_FALSE(err.empty());

    std::vector<float> dummy_in(4, 0.0f);
    std::vector<float> out_data;
    std::vector<int64_t> out_shape;
    EXPECT_FALSE(empty_sess.run_float("input", dummy_in.data(), {1, 4}, "output", out_data, out_shape, &err));
    EXPECT_FALSE(err.empty());

    // 移动语义与 reset 安全性
    petit::OrtSession moved_sess(std::move(empty_sess));
    EXPECT_FALSE(moved_sess.loaded());
    petit::OrtSession moved_assign;
    moved_assign = std::move(moved_sess);
    moved_assign.reset();
    EXPECT_FALSE(moved_assign.loaded());

    // 未加载 AI 封装优雅返回空；空目录解析时仅零磁盘 BuiltinTiny(reticle_cls) 自动就绪，其余磁盘 ONNX 模型优雅降级。
    petit::Image frame(128, 128, petit::PixelFormat::BGR24, 100);
    petit::ReticleClassifierAI uninit_reticle;
    EXPECT_FALSE(uninit_reticle.ready());
    EXPECT_FALSE(uninit_reticle.classify(frame.view(), 64, 64).has_value());

    petit::CoastalAiBundle bundle;
    const petit::ResourceResolver empty_res(fs::path("nonexistent_petit_res_root"), fs::path{});
    EXPECT_TRUE(bundle.load_from_resolver(empty_res));
    EXPECT_TRUE(bundle.reticle.ready());
    EXPECT_EQ(bundle.reticle.active_ep(), petit::ActiveExecutionProvider::BuiltinTiny);
    EXPECT_TRUE(bundle.reticle.classify(frame.view(), 64, 64).has_value());
    EXPECT_FALSE(bundle.segmenter.ready());
    EXPECT_FALSE(bundle.fish.ready());
    EXPECT_FALSE(bundle.segmenter.segment(frame.view()).has_value());
    EXPECT_TRUE(bundle.fish.detect(frame.view()).empty());
}

PETIT_TEST(V7RealOrtModelsEndToEndAndParity) {
    const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
    const fs::path reticle_path = repo_res / "model/coastal/reticle_cls.onnx";
    const fs::path seg_path = repo_res / "model/coastal/coastal_seg.onnx";
    const fs::path fish_path = repo_res / "model/detect/fishing/fish_det.onnx";

    const bool models_exist = fs::is_regular_file(seg_path) &&
                              fs::is_regular_file(fish_path);

    const char* env_ort = std::getenv("PETIT_ORT_LIB");
    const bool explicit_ort_exists = (env_ort != nullptr && env_ort[0] != '\0' && fs::is_regular_file(env_ort));

    auto& runtime = petit::OrtRuntime::instance();
    if (explicit_ort_exists) {
        EXPECT_TRUE(runtime.available());
        EXPECT_EQ(runtime.api_version(), std::uint32_t{17});
        EXPECT_FALSE(runtime.version_string().empty());
    }
    if (!runtime.available() || !models_exist) {
        std::cout << "  [SKIP] real ORT parity (ort_available=" << (runtime.available() ? 1 : 0)
                  << ", models_exist=" << (models_exist ? 1 : 0) << ")\n";
        return;
    }

    EXPECT_EQ(runtime.api_version(), std::uint32_t{17});
    petit::ResourceResolver resolver(repo_res, fs::path{});
    petit::CoastalAiBundle bundle;
    EXPECT_TRUE(bundle.load_from_resolver(resolver, 2));
    EXPECT_TRUE(bundle.reticle.ready());
    EXPECT_TRUE(bundle.segmenter.ready());
    EXPECT_TRUE(bundle.fish.ready());

    const petit::Image frame = make_deterministic_coastal_frame_1280x720();
    const char* dump_env = std::getenv("PETIT_ORT_DUMP_DIR");
    const fs::path dump_dir = (dump_env != nullptr && dump_env[0] != '\0') ? fs::path(dump_env) : fs::path{};

    // End-to-end verification across real ONNX models (cross-platform FP-safe assertions).
    auto check_all_finite = [](const std::vector<float>& buf) {
        for (float v : buf) {
            if (!std::isfinite(v)) {
                return false;
            }
        }
        return !buf.empty();
    };
    auto max_abs_diff = [](const std::vector<float>& a, const std::vector<float>& b) {
        double md = 0.0;
        const std::size_t n = std::min(a.size(), b.size());
        for (std::size_t i = 0; i < n; ++i) {
            md = std::max(md, std::abs(static_cast<double>(a[i]) - static_cast<double>(b[i])));
        }
        return md;
    };

    // ---- 1. ReticleClassifierAI ----
    const auto t0 = std::chrono::steady_clock::now();
    const auto ret_res = bundle.reticle.classify(frame.view(), 820, 400, 1.0, 1.0);
    const auto t1 = std::chrono::steady_clock::now();
    EXPECT_TRUE(ret_res.has_value());
    EXPECT_EQ(ret_res->label, petit::ReticleClass::None);
    double ret_prob_sum = 0.0;
    for (std::size_t i = 0; i < 4; ++i) {
        EXPECT_TRUE(std::isfinite(ret_res->probs[i]));
        EXPECT_TRUE(ret_res->probs[i] >= 0.0 && ret_res->probs[i] <= 1.0);
        ret_prob_sum += ret_res->probs[i];
    }
    EXPECT_NEAR(ret_prob_sum, 1.0, 1e-6);
    EXPECT_TRUE(ret_res->probs[static_cast<std::size_t>(petit::ReticleClass::None)] >= 0.90);

    // 原始张量形状、有限性、语义排序、同帧确定性与高分屏 ui_scale 路径校验
    double ret_rep_err = 0.0;
    if (fs::is_regular_file(reticle_path)) {
        petit::OrtSession raw_ret;
        EXPECT_TRUE(raw_ret.load(reticle_path, 2));
        const auto ret_in = petit::ReticleClassifierAI::preprocess_crop(frame.view(), 820, 400, 1.0, 1.0);
        std::vector<float> out_data;
        std::vector<int64_t> out_shape;
        EXPECT_TRUE(raw_ret.run_float("input", ret_in.data(), {1, 3, 96, 96}, "logits", out_data, out_shape));
        EXPECT_EQ(out_shape.size(), std::size_t{2});
        EXPECT_EQ(out_shape[0], int64_t{1});
        EXPECT_EQ(out_shape[1], int64_t{4});
        EXPECT_EQ(out_data.size(), std::size_t{4});
        EXPECT_TRUE(check_all_finite(out_data));
        EXPECT_TRUE(out_data[0] > out_data[1] + 2.0f);
        EXPECT_TRUE(out_data[0] > out_data[2] + 2.0f);
        EXPECT_TRUE(out_data[0] > out_data[3] + 2.0f);

        std::vector<float> out_repeat;
        std::vector<int64_t> shape_repeat;
        EXPECT_TRUE(raw_ret.run_float("input", ret_in.data(), {1, 3, 96, 96}, "logits", out_repeat, shape_repeat));
        ret_rep_err = max_abs_diff(out_data, out_repeat);
        EXPECT_TRUE(ret_rep_err <= 1e-5);
        maybe_dump_floats(dump_dir, "cpp_reticle_in.bin", ret_in);
        maybe_dump_floats(dump_dir, "cpp_reticle_logits.bin", out_data);
    }
    {
        petit::Image mobile = petit::resize(frame.view(), 2780, 1264, petit::InterpMode::Bilinear);
        const auto mob_res = bundle.reticle.classify(mobile.view(), 1780, 702, 1264.0 / 720.0, 1.0);
        EXPECT_TRUE(mob_res.has_value());
        EXPECT_EQ(mob_res->label, petit::ReticleClass::None);
        EXPECT_NEAR(mob_res->probs[0] + mob_res->probs[1] + mob_res->probs[2] + mob_res->probs[3], 1.0, 1e-6);
    }

    // ---- 2. CoastalSegmenterAI ----
    const auto t2 = std::chrono::steady_clock::now();
    const auto seg_res = bundle.segmenter.segment(frame.view(), 320, 180, 0.50, 0.50);
    const auto t3 = std::chrono::steady_clock::now();
    EXPECT_TRUE(seg_res.has_value());
    EXPECT_TRUE(seg_res->from_onnx);
    EXPECT_EQ(seg_res->ocean_mask.width(), 320);
    EXPECT_EQ(seg_res->ocean_mask.height(), 180);
    EXPECT_EQ(seg_res->pier_mask.width(), 320);
    EXPECT_EQ(seg_res->pier_mask.height(), 180);
    EXPECT_EQ(seg_res->src_width, 1280);
    EXPECT_EQ(seg_res->src_height, 720);
    EXPECT_EQ(seg_res->grid_width, 320);
    EXPECT_EQ(seg_res->grid_height, 192);
    EXPECT_TRUE(std::isfinite(seg_res->ocean_ratio) && seg_res->ocean_ratio >= 0.01 && seg_res->ocean_ratio <= 1.0);
    EXPECT_TRUE(std::isfinite(seg_res->pier_ratio) && seg_res->pier_ratio >= 0.0 && seg_res->pier_ratio <= 1.0);
    EXPECT_TRUE(std::isfinite(seg_res->land_ratio) && seg_res->land_ratio >= 0.50 && seg_res->land_ratio <= 1.0);
    EXPECT_TRUE(seg_res->ocean_ratio + seg_res->pier_ratio + seg_res->land_ratio >= 0.99);

    double seg_rep_err = 0.0;
    {
        petit::OrtSession raw_seg;
        EXPECT_TRUE(raw_seg.load(seg_path, 2));
        const auto seg_in = petit::CoastalSegmenterAI::preprocess_frame(frame.view());
        std::vector<float> out_data;
        std::vector<int64_t> out_shape;
        EXPECT_TRUE(raw_seg.run_float("images", seg_in.data(), {1, 3, 192, 320}, "logits", out_data, out_shape));
        EXPECT_EQ(out_shape.size(), std::size_t{4});
        EXPECT_EQ(out_shape[0], int64_t{1});
        EXPECT_EQ(out_shape[1], int64_t{3});
        EXPECT_EQ(out_shape[2], int64_t{192});
        EXPECT_EQ(out_shape[3], int64_t{320});
        EXPECT_EQ(out_data.size(), std::size_t{3u * 192u * 320u});
        EXPECT_TRUE(check_all_finite(out_data));

        const auto [min_it, max_it] = std::minmax_element(out_data.begin(), out_data.end());
        EXPECT_TRUE((*max_it - *min_it) >= 4.0f);
        // 语义稳定性：左陆地样点 (120, 60) class0(陆地) logit 显著高于 class1(海面) 与 class2(栈桥)
        const auto seg_idx = [](int c, int y, int x) -> std::size_t {
            return (static_cast<std::size_t>(c) * 192u + static_cast<std::size_t>(y)) * 320u +
                   static_cast<std::size_t>(x);
        };
        EXPECT_TRUE(out_data[seg_idx(0, 120, 60)] > out_data[seg_idx(1, 120, 60)] + 2.0f);
        EXPECT_TRUE(out_data[seg_idx(0, 120, 60)] > out_data[seg_idx(2, 120, 60)] + 2.0f);

        std::vector<float> out_repeat;
        std::vector<int64_t> shape_repeat;
        EXPECT_TRUE(raw_seg.run_float("images", seg_in.data(), {1, 3, 192, 320}, "logits", out_repeat, shape_repeat));
        seg_rep_err = max_abs_diff(out_data, out_repeat);
        EXPECT_TRUE(seg_rep_err <= 1e-5);
        maybe_dump_floats(dump_dir, "cpp_seg_in.bin", seg_in);
        maybe_dump_floats(dump_dir, "cpp_seg_logits.bin", out_data);
    }

    // ---- 3. FishDetectorOnnx (v8 多光照风格迁移增强模型端到端稳定性与负样本防误检) ----
    const auto t4 = std::chrono::steady_clock::now();
    const auto fish_boxes = bundle.fish.detect(frame.view(), 0.20, 0.26, 0.45);
    const auto t5 = std::chrono::steady_clock::now();
    EXPECT_TRUE(!fish_boxes.empty());
    EXPECT_EQ(fish_boxes[0].class_id, 0);
    EXPECT_FALSE(fish_boxes[0].is_gold);
    EXPECT_TRUE(std::isfinite(fish_boxes[0].score));
    EXPECT_TRUE(fish_boxes[0].score >= 0.50 && fish_boxes[0].score <= 1.0);
    const double det_cx = 0.5 * (fish_boxes[0].x1 + fish_boxes[0].x2);
    const double det_cy = 0.5 * (fish_boxes[0].y1 + fish_boxes[0].y2);
    EXPECT_NEAR(det_cx, 900.0, 14.0);
    EXPECT_NEAR(det_cy, 360.0, 14.0);

    // 均匀黄昏粉紫沙滩负样本必须零误报鱼影
    petit::Image blank_shadow_sand(1280, 720, petit::PixelFormat::BGR24, 0);
    blank_shadow_sand.fill_bgr(96, 92, 138);
    EXPECT_TRUE(bundle.fish.detect(blank_shadow_sand.view(), 0.20, 0.26, 0.45).empty());

    // 校验随包 640x384 2 类 fish_det_int8.onnx 动态尺寸、单双类兼容与空图零误检
    const fs::path fish_int8_path = repo_res / "model/detect/fishing/fish_det_int8.onnx";
    if (fs::is_regular_file(fish_int8_path)) {
        petit::FishDetectorOnnx fish_int8;
        std::string fish_err;
        EXPECT_TRUE(fish_int8.load(fish_int8_path, 2, &fish_err));
        EXPECT_EQ(fish_int8.input_w(), 640);
        EXPECT_EQ(fish_int8.input_h(), 384);
        EXPECT_FALSE(fish_int8.is_multiclass_6());
        bool ok_all = false;
        const auto blank_all = fish_int8.detect_all_classes(
            blank_shadow_sand.view(), 0.20, 0.26, 0.35, 0.40, 0.45, &ok_all);
        EXPECT_TRUE(ok_all);
        EXPECT_FALSE(blank_all.is_multiclass_6);
        EXPECT_TRUE(blank_all.fishes.empty());
        EXPECT_TRUE(blank_all.bobbers.empty());
        EXPECT_TRUE(blank_all.aim_rings.empty());
    }

    double fish_rep_err = 0.0;
    {
        petit::OrtSession raw_fish;
        EXPECT_TRUE(raw_fish.load(fish_path, 2));
        petit::FishLetterboxMeta meta{};
        const auto fish_in = petit::FishDetectorOnnx::preprocess_letterbox(frame.view(), &meta);
        std::vector<float> out_data;
        std::vector<int64_t> out_shape;
        EXPECT_TRUE(raw_fish.run_float("images", fish_in.data(), {1, 3, 384, 640}, "output0", out_data, out_shape));
        EXPECT_EQ(out_shape.size(), std::size_t{3});
        EXPECT_EQ(out_shape[0], int64_t{1});
        EXPECT_EQ(out_shape[1], int64_t{6});
        EXPECT_EQ(out_shape[2], int64_t{5040});
        EXPECT_EQ(out_data.size(), std::size_t{6u * 5040u});
        EXPECT_TRUE(check_all_finite(out_data));

        float max_fish_conf = 0.0f;
        for (std::size_t i = 0; i < 5040u; ++i) {
            const float sf = out_data[4u * 5040u + i];
            const float sg = out_data[5u * 5040u + i];
            EXPECT_TRUE(sf >= -1e-4f && sf <= 1.0001f);
            EXPECT_TRUE(sg >= -1e-4f && sg <= 1.0001f);
            max_fish_conf = std::max(max_fish_conf, sf);
        }
        EXPECT_TRUE(max_fish_conf >= 0.50f);

        std::vector<float> out_repeat;
        std::vector<int64_t> shape_repeat;
        EXPECT_TRUE(raw_fish.run_float("images", fish_in.data(), {1, 3, 384, 640}, "output0", out_repeat, shape_repeat));
        fish_rep_err = max_abs_diff(out_data, out_repeat);
        EXPECT_TRUE(fish_rep_err <= 1e-5);
        maybe_dump_floats(dump_dir, "cpp_fish_in.bin", fish_in);
        maybe_dump_floats(dump_dir, "cpp_fish_out0.bin", out_data);
    }

    const double ms_ret = std::chrono::duration<double, std::milli>(t1 - t0).count();
    const double ms_seg = std::chrono::duration<double, std::milli>(t3 - t2).count();
    const double ms_fish = std::chrono::duration<double, std::milli>(t5 - t4).count();
    std::cout << "  [ORT " << runtime.version_string() << " api=" << runtime.api_version()
              << "] reticle=" << ms_ret << "ms (rep_err=" << ret_rep_err
              << "), seg=" << ms_seg << "ms (rep_err=" << seg_rep_err
              << "), fish=" << ms_fish << "ms (rep_err=" << fish_rep_err << ")\n";
}
