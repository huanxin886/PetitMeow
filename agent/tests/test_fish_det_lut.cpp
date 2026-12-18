#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/fish_det_lut.hpp"
#include "petit/image.hpp"
#include "petit/resource_resolver.hpp"

namespace {

class ScopedEnvVarLut {
public:
    ScopedEnvVarLut(const char* name, std::optional<std::string> new_val) : name_(name) {
        if (const char* old = std::getenv(name); old != nullptr) {
            old_val_ = std::string(old);
        }
        apply(new_val);
    }

    ~ScopedEnvVarLut() { apply(old_val_); }

private:
    void apply(const std::optional<std::string>& val) {
#ifdef _WIN32
        if (val.has_value()) {
            _putenv_s(name_.c_str(), val->c_str());
        } else {
            _putenv_s(name_.c_str(), "");
        }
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

petit::Image make_solid_bgr(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(b, g, r);
    return img;
}

petit::Image make_gradient_bgr(int w, int h) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const auto b = static_cast<std::uint8_t>((x * 7 + y * 3) % 256);
            const auto g = static_cast<std::uint8_t>((x * 5 + y * 11 + 40) % 256);
            const auto r = static_cast<std::uint8_t>((x * 13 + y * 2 + 80) % 256);
            img.set_bgr(x, y, b, g, r);
        }
    }
    return img;
}

}  // namespace

PETIT_TEST(FishDetLutDaytimeDeadzoneIdentity) {
    // 1. 白天正常色温与正常亮度区间 -> 必须直通返回 identity()，逐位等价 v * (1.0f / 255.0f)。
    petit::FishDetLutConfig cfg{};
    petit::FishDetWaterStats stats{};
    stats.mean_r = 128.0f;
    stats.mean_g = 132.0f;
    stats.mean_b = 135.0f;
    stats.luma = (0.299f * stats.mean_r + 0.587f * stats.mean_g + 0.114f * stats.mean_b) / 255.0f;
    stats.sample_count = 64 * 36;

    const petit::FishDetLutTable tbl = petit::build_fish_det_lut(stats, cfg);
    EXPECT_TRUE(tbl.is_identity);
    EXPECT_EQ(tbl.gain_r, 1.0f);
    EXPECT_EQ(tbl.gain_g, 1.0f);
    EXPECT_EQ(tbl.gain_b, 1.0f);
    EXPECT_EQ(tbl.gamma, 1.0f);

    constexpr float kInv255 = 1.0f / 255.0f;
    for (int c = 0; c < 3; ++c) {
        for (int v = 0; v < 256; ++v) {
            const float expected = static_cast<float>(v) * kInv255;
            EXPECT_EQ(std::memcmp(&tbl.lut[c][v], &expected, sizeof(float)), 0);
        }
    }

    // 零样本或全黑帧同样安全返回 identity()。
    petit::FishDetWaterStats empty_stats{};
    const petit::FishDetLutTable empty_tbl = petit::build_fish_det_lut(empty_stats, cfg);
    EXPECT_TRUE(empty_tbl.is_identity);

    petit::FishDetWaterStats black_stats{};
    black_stats.sample_count = 100;
    const petit::FishDetLutTable black_tbl = petit::build_fish_det_lut(black_stats, cfg);
    EXPECT_TRUE(black_tbl.is_identity);
}

PETIT_TEST(FishDetLutDefaultSafeDaytimeCyanWaterPassthrough) {
    // 默认安全基线（night_gamma）：关闭白平衡，白天青蓝水面（高偏色但亮度 >= 0.28）必须直通 identity()。
    petit::FishDetLutConfig cfg{};
    EXPECT_FALSE(cfg.enabled);
    EXPECT_FALSE(cfg.enable_white_balance);
    EXPECT_NEAR(cfg.dark_luma_threshold, 0.28f, 1e-6f);
    EXPECT_NEAR(cfg.gamma_min, 0.78f, 1e-6f);

    petit::FishDetWaterStats cyan_water{};
    cyan_water.mean_r = 55.0f;
    cyan_water.mean_g = 155.0f;
    cyan_water.mean_b = 195.0f;
    cyan_water.luma =
        (0.299f * cyan_water.mean_r + 0.587f * cyan_water.mean_g + 0.114f * cyan_water.mean_b) /
        255.0f;
    cyan_water.sample_count = 64 * 36;
    EXPECT_TRUE(cyan_water.luma >= cfg.dark_luma_threshold);

    const petit::FishDetLutTable tbl = petit::build_fish_det_lut(cyan_water, cfg);
    EXPECT_TRUE(tbl.is_identity);
    EXPECT_EQ(tbl.gain_r, 1.0f);
    EXPECT_EQ(tbl.gain_g, 1.0f);
    EXPECT_EQ(tbl.gain_b, 1.0f);
    EXPECT_EQ(tbl.gamma, 1.0f);

    // 夜间低照度场景：默认安全基线仅执行纯暗部 Gamma 提亮，三通道增益严格保持 1.0。
    petit::FishDetWaterStats dark_night{};
    dark_night.mean_r = 28.0f;
    dark_night.mean_g = 48.0f;
    dark_night.mean_b = 88.0f;
    dark_night.luma =
        (0.299f * dark_night.mean_r + 0.587f * dark_night.mean_g + 0.114f * dark_night.mean_b) /
        255.0f;
    dark_night.sample_count = 1024;
    EXPECT_TRUE(dark_night.luma < cfg.dark_luma_threshold);

    const petit::FishDetLutTable dark_tbl = petit::build_fish_det_lut(dark_night, cfg);
    EXPECT_FALSE(dark_tbl.is_identity);
    EXPECT_EQ(dark_tbl.gain_r, 1.0f);
    EXPECT_EQ(dark_tbl.gain_g, 1.0f);
    EXPECT_EQ(dark_tbl.gain_b, 1.0f);
    EXPECT_TRUE(dark_tbl.gamma < 1.0f);
    EXPECT_TRUE(dark_tbl.gamma >= cfg.gamma_min);
}

PETIT_TEST(FishDetLutNightBlueDarkBoost) {
    // 2. WbAndGamma 预设下夜间偏蓝 + 低照度 -> B 增益降低、R 增益升高、gamma < 1.0 提亮暗部，单调且输出严格在 [0, 1]。
    const petit::FishDetLutConfig cfg =
        petit::make_fish_det_lut_preset(petit::FishDetLutPreset::WbAndGamma, /*enabled=*/true);
    petit::FishDetWaterStats stats{};
    stats.mean_r = 28.0f;
    stats.mean_g = 48.0f;
    stats.mean_b = 88.0f;
    stats.luma = (0.299f * stats.mean_r + 0.587f * stats.mean_g + 0.114f * stats.mean_b) / 255.0f;
    stats.sample_count = 1024;

    const petit::FishDetLutTable tbl = petit::build_fish_det_lut(stats, cfg);
    EXPECT_FALSE(tbl.is_identity);
    EXPECT_TRUE(tbl.gain_r > 1.0f);
    EXPECT_TRUE(tbl.gain_b < 1.0f);
    EXPECT_TRUE(tbl.gamma < 1.0f);
    EXPECT_TRUE(tbl.gamma >= cfg.gamma_min);

    const petit::FishDetLutTable id = petit::FishDetLutTable::identity();
    for (int c = 0; c < 3; ++c) {
        EXPECT_EQ(tbl.lut[c][0], 0.0f);
        for (int v = 0; v < 256; ++v) {
            EXPECT_TRUE(tbl.lut[c][v] >= 0.0f);
            EXPECT_TRUE(tbl.lut[c][v] <= 1.0f);
            if (v > 0) {
                EXPECT_TRUE(tbl.lut[c][v] >= tbl.lut[c][v - 1]);
            }
        }
    }
    // 暗部提亮验证：R 与 G 通道在暗部值 64 处明显高于恒等映射。
    EXPECT_TRUE(tbl.lut[0][64] > id.lut[0][64]);
    EXPECT_TRUE(tbl.lut[1][64] > id.lut[1][64]);
}

PETIT_TEST(FishDetLutWarmDuskCorrection) {
    // 3. 晨昏偏暖（高 R 低 B、正常亮度）-> 开启 WB 时 R 增益降低、B 增益升高、gamma 保持 1.0；关闭 WB 时直通 identity()。
    petit::FishDetWaterStats stats{};
    stats.mean_r = 185.0f;
    stats.mean_g = 135.0f;
    stats.mean_b = 85.0f;
    stats.luma = (0.299f * stats.mean_r + 0.587f * stats.mean_g + 0.114f * stats.mean_b) / 255.0f;
    stats.sample_count = 1024;

    const petit::FishDetLutTable safe_tbl = petit::build_fish_det_lut(stats, petit::FishDetLutConfig{});
    EXPECT_TRUE(safe_tbl.is_identity);

    const petit::FishDetLutConfig wb_cfg =
        petit::make_fish_det_lut_preset(petit::FishDetLutPreset::WbAndGamma, /*enabled=*/true);
    const petit::FishDetLutTable tbl = petit::build_fish_det_lut(stats, wb_cfg);
    EXPECT_FALSE(tbl.is_identity);
    EXPECT_TRUE(tbl.gain_r < 1.0f);
    EXPECT_TRUE(tbl.gain_b > 1.0f);
    EXPECT_NEAR(tbl.gamma, 1.0f, 1e-6f);
}

PETIT_TEST(FishDetLutGainClampGuardrails) {
    // 4. 开启 WB 且极端单色输入下各通道增益严格被限幅在 [gain_min, gain_max]；
    // 当 gain_min==gain_max==1.0 且亮度正常时，限幅后三通道均为 1.0 应直通 identity()。
    petit::FishDetLutConfig cfg =
        petit::make_fish_det_lut_preset(petit::FishDetLutPreset::WbAndGamma, /*enabled=*/true);
    const petit::FishDetWaterStats cases[] = {
        {250.0f, 5.0f, 5.0f, 0.30f, 512, false},
        {5.0f, 250.0f, 5.0f, 0.58f, 512, false},
        {5.0f, 5.0f, 250.0f, 0.12f, 512, false},
    };
    for (const auto& st : cases) {
        const petit::FishDetLutTable tbl = petit::build_fish_det_lut(st, cfg);
        EXPECT_FALSE(tbl.is_identity);
        EXPECT_TRUE(tbl.gain_r >= cfg.gain_min && tbl.gain_r <= cfg.gain_max);
        EXPECT_TRUE(tbl.gain_g >= cfg.gain_min && tbl.gain_g <= cfg.gain_max);
        EXPECT_TRUE(tbl.gain_b >= cfg.gain_min && tbl.gain_b <= cfg.gain_max);
    }

    cfg.gain_min = 1.0f;
    cfg.gain_max = 1.0f;
    const petit::FishDetWaterStats bright_skew{5.0f, 250.0f, 5.0f, 0.58f, 512, false};
    const petit::FishDetLutTable clamped_id = petit::build_fish_det_lut(bright_skew, cfg);
    EXPECT_TRUE(clamped_id.is_identity);
}

PETIT_TEST(FishDetLutControllerEmaAndThrottle) {
    // 5. EMA 平滑与降频刷新测试（update_interval_frames = 30）：
    // 第 1 帧刷新，第 2–30 帧不重复统计，第 31 帧平滑更新且不过冲。
    petit::FishDetLutController ctrl;
    const petit::Image night_frame = make_solid_bgr(128, 72, /*b=*/100, /*g=*/50, /*r=*/30);
    const petit::Image warm_frame = make_solid_bgr(128, 72, /*b=*/80, /*g=*/140, /*r=*/200);

    // 默认关闭：零刷新并返回 identity。
    const petit::FishDetLutTable off_tbl = ctrl.observe_and_get_lut(night_frame.view());
    EXPECT_TRUE(off_tbl.is_identity);
    EXPECT_EQ(ctrl.update_count(), 0u);
    EXPECT_EQ(ctrl.frame_count(), 0u);

    petit::FishDetLutConfig cfg{};
    cfg.enabled = true;
    cfg.update_interval_frames = 30;
    cfg.ema_alpha = 0.20f;
    ctrl.set_config(cfg);

    // 第 1 帧立即刷新并直接初始化 EMA。
    const petit::FishDetLutTable f1 = ctrl.observe_and_get_lut(night_frame.view());
    EXPECT_FALSE(f1.is_identity);
    EXPECT_EQ(ctrl.update_count(), 1u);
    EXPECT_EQ(ctrl.frame_count(), 1u);
    EXPECT_NEAR(ctrl.current_stats().mean_r, 30.0f, 1e-3f);
    EXPECT_NEAR(ctrl.current_stats().mean_b, 100.0f, 1e-3f);

    // 第 2..30 帧即使画面剧变也不重复统计，直接复用缓存 LUT。
    for (int i = 2; i <= 30; ++i) {
        const petit::FishDetLutTable cached = ctrl.observe_and_get_lut(warm_frame.view());
        EXPECT_EQ(ctrl.update_count(), 1u);
        EXPECT_EQ(cached.gain_r, f1.gain_r);
        EXPECT_EQ(cached.gain_b, f1.gain_b);
        EXPECT_EQ(cached.gamma, f1.gamma);
    }
    EXPECT_EQ(ctrl.frame_count(), 30u);

    // 第 31 帧触发第 2 次刷新：EMA 平滑更新且不过冲。
    const petit::FishDetLutTable f31 = ctrl.observe_and_get_lut(warm_frame.view());
    EXPECT_EQ(ctrl.update_count(), 2u);
    EXPECT_EQ(ctrl.frame_count(), 31u);
    const petit::FishDetWaterStats st31 = ctrl.current_stats();
    const float expected_r = 0.80f * 30.0f + 0.20f * 200.0f;   // 64.0
    const float expected_g = 0.80f * 50.0f + 0.20f * 140.0f;   // 68.0
    const float expected_b = 0.80f * 100.0f + 0.20f * 80.0f;   // 96.0
    EXPECT_NEAR(st31.mean_r, expected_r, 1e-2f);
    EXPECT_NEAR(st31.mean_g, expected_g, 1e-2f);
    EXPECT_NEAR(st31.mean_b, expected_b, 1e-2f);
    EXPECT_TRUE(st31.mean_r > 30.0f && st31.mean_r < 200.0f);
    EXPECT_TRUE(f31.gamma != f1.gamma);

    ctrl.reset();
    EXPECT_EQ(ctrl.update_count(), 0u);
    EXPECT_EQ(ctrl.frame_count(), 0u);
    EXPECT_TRUE(ctrl.current_table().is_identity);
}

PETIT_TEST(FishDetLutWaterMaskSamplingAndFallback) {
    // 6. 水体掩膜采样与空掩膜/极小掩膜回退测试（覆盖 BGR24 与 BGRA32）。
    petit::Image frame(160, 90, petit::PixelFormat::BGRA32, 0);
    for (int y = 0; y < frame.height(); ++y) {
        for (int x = 0; x < frame.width(); ++x) {
            if (x < 80) {
                // 左半亮暖陆地
                frame.set_bgra(x, y, /*b=*/40, /*g=*/160, /*r=*/220, /*a=*/255);
            } else {
                // 右半偏蓝水域
                frame.set_bgra(x, y, /*b=*/150, /*g=*/90, /*r=*/40, /*a=*/255);
            }
        }
    }

    // 有效水体掩膜（仅覆盖右半）。
    petit::Image water_mask(80, 45, petit::PixelFormat::Gray8, 0);
    for (int y = 0; y < water_mask.height(); ++y) {
        for (int x = 40; x < water_mask.width(); ++x) {
            *water_mask.ptr(x, y) = 255;
        }
    }
    const petit::FishDetWaterStats masked =
        petit::sample_fish_water_stats(frame.view(), {}, water_mask.view(), 32, 18);
    EXPECT_TRUE(masked.used_water_mask);
    EXPECT_TRUE(masked.sample_count > 16);
    EXPECT_NEAR(masked.mean_r, 40.0f, 1e-2f);
    EXPECT_NEAR(masked.mean_g, 90.0f, 1e-2f);
    EXPECT_NEAR(masked.mean_b, 150.0f, 1e-2f);

    // 极小水体掩膜（水体采样点 < 16）-> 回退全采样网格。
    petit::Image tiny_mask(80, 45, petit::PixelFormat::Gray8, 0);
    *tiny_mask.ptr(70, 20) = 255;
    const petit::FishDetWaterStats fallback_tiny =
        petit::sample_fish_water_stats(frame.view(), {}, tiny_mask.view(), 32, 18);
    EXPECT_FALSE(fallback_tiny.used_water_mask);
    EXPECT_EQ(fallback_tiny.sample_count, 32 * 18);
    EXPECT_NEAR(fallback_tiny.mean_r, 130.0f, 1.0f);
    EXPECT_NEAR(fallback_tiny.mean_b, 95.0f, 1.0f);

    // 空掩膜 -> 回退全采样网格。
    const petit::FishDetWaterStats fallback_empty =
        petit::sample_fish_water_stats(frame.view(), {}, petit::ImageView{}, 32, 18);
    EXPECT_FALSE(fallback_empty.used_water_mask);
    EXPECT_EQ(fallback_empty.sample_count, 32 * 18);
    EXPECT_NEAR(fallback_empty.mean_r, 130.0f, 1.0f);
}

PETIT_TEST(FishDetLutPreprocessEquivalenceAndImmutability) {
    // 7. preprocess_letterbox 与 preprocess_letterbox_roi 前处理等价性 + 原图零改动 + 灰边保持 114/255。
    petit::Image frame = make_gradient_bgr(320, 240);
    const std::vector<std::uint8_t> orig_bytes(frame.data(), frame.data() + frame.byte_size());

    const petit::FishDetLutTable id = petit::FishDetLutTable::identity();

    // 7a. 全图 preprocess_letterbox：identity LUT 与 nullptr 逐元素完全相等。
    petit::FishLetterboxMeta meta_null{};
    petit::FishLetterboxMeta meta_id{};
    const std::vector<float> t_null =
        petit::FishDetectorOnnx::preprocess_letterbox(frame.view(), &meta_null, nullptr);
    const std::vector<float> t_id =
        petit::FishDetectorOnnx::preprocess_letterbox(frame.view(), &meta_id, &id);
    EXPECT_EQ(t_null.size(), t_id.size());
    EXPECT_TRUE(!t_null.empty());
    EXPECT_EQ(meta_null.pad_x, meta_id.pad_x);
    EXPECT_EQ(meta_null.pad_y, meta_id.pad_y);
    for (std::size_t i = 0; i < t_null.size(); ++i) {
        EXPECT_EQ(t_null[i], t_id[i]);
    }

    // 7b. ROI preprocess_letterbox_roi（含水域+码头掩膜灰化）：identity LUT 与 nullptr 逐元素完全相等。
    petit::Image water_mask(80, 60, petit::PixelFormat::Gray8, 0);
    petit::Image pier_mask(80, 60, petit::PixelFormat::Gray8, 0);
    for (int y = 10; y < 55; ++y) {
        for (int x = 10; x < 70; ++x) {
            *water_mask.ptr(x, y) = 255;
        }
    }
    for (int y = 15; y < 25; ++y) {
        for (int x = 15; x < 30; ++x) {
            *pier_mask.ptr(x, y) = 255;
        }
    }
    const petit::Rect roi{32, 24, 240, 180};
    petit::FishRoiPreprocessOptions roi_opts{};
    petit::FishLetterboxMeta rmeta_null{};
    petit::FishLetterboxMeta rmeta_id{};
    const std::vector<float> rt_null = petit::FishDetectorOnnx::preprocess_letterbox_roi(
        frame.view(), roi, &rmeta_null, water_mask.view(), pier_mask.view(), roi_opts, nullptr);
    const std::vector<float> rt_id = petit::FishDetectorOnnx::preprocess_letterbox_roi(
        frame.view(), roi, &rmeta_id, water_mask.view(), pier_mask.view(), roi_opts, &id);
    EXPECT_EQ(rt_null.size(), rt_id.size());
    EXPECT_TRUE(!rt_null.empty());
    for (std::size_t i = 0; i < rt_null.size(); ++i) {
        EXPECT_EQ(rt_null[i], rt_id[i]);
    }

    // 7c. 非恒等夜间 LUT：改变有效像素，原图零改动，letterbox 灰边严格保持 114/255。
    petit::FishDetWaterStats night_stats{28.0f, 48.0f, 88.0f, 0.18f, 1024, false};
    const petit::FishDetLutTable night_lut = petit::build_fish_det_lut(night_stats);
    EXPECT_FALSE(night_lut.is_identity);

    const std::vector<float> t_night =
        petit::FishDetectorOnnx::preprocess_letterbox(frame.view(), &meta_null, &night_lut);
    const std::vector<float> rt_night = petit::FishDetectorOnnx::preprocess_letterbox_roi(
        frame.view(), roi, &rmeta_null, water_mask.view(), pier_mask.view(), roi_opts, &night_lut);

    // 原图字节级零改动
    EXPECT_EQ(std::memcmp(frame.data(), orig_bytes.data(), orig_bytes.size()), 0);

    // 320x240 (4:3) letterbox 到 640x384 (5:3) 左右必有 pad_x > 0 的灰边
    EXPECT_TRUE(meta_null.pad_x > 0);
    constexpr float kExpectedPad = 114.0f * (1.0f / 255.0f);
    const std::size_t plane = static_cast<std::size_t>(petit::FishDetectorOnnx::kInputW) *
                              static_cast<std::size_t>(petit::FishDetectorOnnx::kInputH);
    for (int c = 0; c < 3; ++c) {
        const std::size_t border_idx = static_cast<std::size_t>(c) * plane;
        EXPECT_EQ(t_night[border_idx], kExpectedPad);
        EXPECT_EQ(rt_night[border_idx], kExpectedPad);
    }

    // 有效画面中心像素应与 nullptr 路径不同
    const std::size_t center_idx =
        static_cast<std::size_t>(petit::FishDetectorOnnx::kInputH / 2) *
            static_cast<std::size_t>(petit::FishDetectorOnnx::kInputW) +
        static_cast<std::size_t>(petit::FishDetectorOnnx::kInputW / 2);
    EXPECT_TRUE(t_night[center_idx] != t_null[center_idx]);
    EXPECT_TRUE(rt_night[center_idx] != rt_null[center_idx]);
}

PETIT_TEST(FishDetLutPresetsAndParsing) {
    // 8. 三预设工厂、名称解析（含别名与大小写/空白容错）与字符串转换测试。
    const auto ng = petit::make_fish_det_lut_preset(petit::FishDetLutPreset::NightGamma, false);
    EXPECT_FALSE(ng.enabled);
    EXPECT_FALSE(ng.enable_white_balance);
    EXPECT_NEAR(ng.dark_luma_threshold, 0.28f, 1e-6f);
    EXPECT_NEAR(ng.gamma_min, 0.78f, 1e-6f);

    const auto strong =
        petit::make_fish_det_lut_preset(petit::FishDetLutPreset::NightGammaStrong, true);
    EXPECT_TRUE(strong.enabled);
    EXPECT_FALSE(strong.enable_white_balance);
    EXPECT_NEAR(strong.dark_luma_threshold, 0.32f, 1e-6f);
    EXPECT_NEAR(strong.gamma_min, 0.70f, 1e-6f);

    const auto wb = petit::make_fish_det_lut_preset(petit::FishDetLutPreset::WbAndGamma, true);
    EXPECT_TRUE(wb.enabled);
    EXPECT_TRUE(wb.enable_white_balance);
    EXPECT_NEAR(wb.dark_luma_threshold, 0.36f, 1e-6f);
    EXPECT_NEAR(wb.gamma_min, 0.72f, 1e-6f);
    EXPECT_NEAR(wb.gain_min, 0.75f, 1e-6f);
    EXPECT_NEAR(wb.gain_max, 1.35f, 1e-6f);

    EXPECT_EQ(std::string(petit::fish_det_lut_preset_to_string(petit::FishDetLutPreset::NightGamma)),
              "night_gamma");
    EXPECT_EQ(
        std::string(petit::fish_det_lut_preset_to_string(petit::FishDetLutPreset::NightGammaStrong)),
        "night_gamma_strong");
    EXPECT_EQ(std::string(petit::fish_det_lut_preset_to_string(petit::FishDetLutPreset::WbAndGamma)),
              "wb_and_gamma");

    for (const char* s : {"night_gamma", " NIGHT_GAMMA ", "default", "Default", "safe", " SAFE\t"}) {
        const auto p = petit::parse_fish_det_lut_preset(s);
        EXPECT_TRUE(p.has_value());
        EXPECT_TRUE(*p == petit::FishDetLutPreset::NightGamma);
    }
    for (const char* s : {"night_gamma_strong", "NIGHT_GAMMA_STRONG", "strong", " Strong "}) {
        const auto p = petit::parse_fish_det_lut_preset(s);
        EXPECT_TRUE(p.has_value());
        EXPECT_TRUE(*p == petit::FishDetLutPreset::NightGammaStrong);
    }
    for (const char* s : {"wb_and_gamma", "WB_AND_GAMMA", "wb", " Wb ", "legacy", "LEGACY"}) {
        const auto p = petit::parse_fish_det_lut_preset(s);
        EXPECT_TRUE(p.has_value());
        EXPECT_TRUE(*p == petit::FishDetLutPreset::WbAndGamma);
    }
    for (const char* s : {"", "   ", "custom", "unknown", "1", "true"}) {
        EXPECT_FALSE(petit::parse_fish_det_lut_preset(s).has_value());
    }
}

PETIT_TEST(FishDetLutEnvVarParsingAndBundleConfig) {
    // 9. PETIT_FISH_DET_LUT* 环境变量解析（布尔/预设名/MODE 不隐式开启/细粒度覆盖/越界夹紧）与 Bundle 全字段透传。
    ScopedEnvVarLut g_lut("PETIT_FISH_DET_LUT", std::nullopt);
    ScopedEnvVarLut g_mode("PETIT_FISH_DET_LUT_MODE", std::nullopt);
    ScopedEnvVarLut g_thr("PETIT_FISH_DET_LUT_DARK_LUMA_THRESHOLD", std::nullopt);
    ScopedEnvVarLut g_gamma("PETIT_FISH_DET_LUT_GAMMA_MIN", std::nullopt);
    ScopedEnvVarLut g_wb("PETIT_FISH_DET_LUT_WB", std::nullopt);
    ScopedEnvVarLut g_gmax("PETIT_FISH_DET_LUT_GAIN_MAX", std::nullopt);
    ScopedEnvVarLut g_int("PETIT_FISH_DET_LUT_UPDATE_INTERVAL", std::nullopt);

    {
        const auto opts = petit::CoastalAiLoadOptions::from_env(/*real_cores_override=*/4);
        EXPECT_FALSE(opts.fish_det_lut_enabled);
        EXPECT_FALSE(opts.fish_det_lut.enabled);
        EXPECT_FALSE(opts.fish_det_lut.enable_white_balance);
        EXPECT_NEAR(opts.fish_det_lut.dark_luma_threshold, 0.28f, 1e-6f);
        EXPECT_NEAR(opts.fish_det_lut.gamma_min, 0.78f, 1e-6f);
    }

    const char* truthy_vals[] = {"1", "true", "TRUE", "on", "On", "yes", " YES "};
    for (const char* v : truthy_vals) {
        ScopedEnvVarLut guard("PETIT_FISH_DET_LUT", std::string(v));
        const auto opts = petit::CoastalAiLoadOptions::from_env(/*real_cores_override=*/4);
        EXPECT_TRUE(opts.fish_det_lut_enabled);
        EXPECT_TRUE(opts.fish_det_lut.enabled);
        EXPECT_FALSE(opts.fish_det_lut.enable_white_balance);
    }

    const char* falsy_vals[] = {"0", "false", "off", "no", "invalid", "  "};
    for (const char* v : falsy_vals) {
        ScopedEnvVarLut guard("PETIT_FISH_DET_LUT", std::string(v));
        const auto opts = petit::CoastalAiLoadOptions::from_env(/*real_cores_override=*/4);
        EXPECT_FALSE(opts.fish_det_lut_enabled);
        EXPECT_FALSE(opts.fish_det_lut.enabled);
    }

    // PETIT_FISH_DET_LUT 直接填预设名 -> 等价于 enabled=true + 选中该预设。
    {
        ScopedEnvVarLut guard("PETIT_FISH_DET_LUT", std::string("strong"));
        const auto cfg = petit::fish_det_lut_config_from_env();
        EXPECT_TRUE(cfg.enabled);
        EXPECT_FALSE(cfg.enable_white_balance);
        EXPECT_NEAR(cfg.dark_luma_threshold, 0.32f, 1e-6f);
        EXPECT_NEAR(cfg.gamma_min, 0.70f, 1e-6f);
    }
    {
        ScopedEnvVarLut guard("PETIT_FISH_DET_LUT", std::string("wb_and_gamma"));
        const auto cfg = petit::fish_det_lut_config_from_env();
        EXPECT_TRUE(cfg.enabled);
        EXPECT_TRUE(cfg.enable_white_balance);
        EXPECT_NEAR(cfg.dark_luma_threshold, 0.36f, 1e-6f);
        EXPECT_NEAR(cfg.gamma_min, 0.72f, 1e-6f);
    }

    // PETIT_FISH_DET_LUT_MODE 仅设置预设，绝不隐式开启 enabled。
    {
        ScopedEnvVarLut mode_guard("PETIT_FISH_DET_LUT_MODE", std::string("wb_and_gamma"));
        const auto cfg = petit::fish_det_lut_config_from_env();
        EXPECT_FALSE(cfg.enabled);
        EXPECT_TRUE(cfg.enable_white_balance);
        EXPECT_NEAR(cfg.dark_luma_threshold, 0.36f, 1e-6f);
        EXPECT_NEAR(cfg.gamma_min, 0.72f, 1e-6f);
    }

    // PETIT_FISH_DET_LUT_MODE=custom 沿用 night_gamma 基线并交由单项参数覆盖。
    {
        ScopedEnvVarLut en_guard("PETIT_FISH_DET_LUT", std::string("1"));
        ScopedEnvVarLut mode_guard("PETIT_FISH_DET_LUT_MODE", std::string("custom"));
        ScopedEnvVarLut thr_guard("PETIT_FISH_DET_LUT_DARK_LUMA_THRESHOLD", std::string("0.42"));
        ScopedEnvVarLut gm_guard("PETIT_FISH_DET_LUT_GAMMA_MIN", std::string("0.65"));
        ScopedEnvVarLut wb_guard("PETIT_FISH_DET_LUT_WB", std::string("true"));
        ScopedEnvVarLut gmax_guard("PETIT_FISH_DET_LUT_GAIN_MAX", std::string("1.60"));
        ScopedEnvVarLut int_guard("PETIT_FISH_DET_LUT_UPDATE_INTERVAL", std::string("90"));

        const auto cfg = petit::fish_det_lut_config_from_env();
        EXPECT_TRUE(cfg.enabled);
        EXPECT_TRUE(cfg.enable_white_balance);
        EXPECT_NEAR(cfg.dark_luma_threshold, 0.42f, 1e-5f);
        EXPECT_NEAR(cfg.gamma_min, 0.65f, 1e-5f);
        EXPECT_NEAR(cfg.gain_max, 1.60f, 1e-5f);
        EXPECT_NEAR(cfg.gain_min, 1.0f / 1.60f, 1e-5f);
        EXPECT_EQ(cfg.update_interval_frames, 90);
    }

    // 越界夹紧（上界与下界）及非法字符串忽略。
    {
        ScopedEnvVarLut en_guard("PETIT_FISH_DET_LUT", std::string("1"));
        ScopedEnvVarLut thr_guard("PETIT_FISH_DET_LUT_DARK_LUMA_THRESHOLD", std::string("0.01"));
        ScopedEnvVarLut gm_guard("PETIT_FISH_DET_LUT_GAMMA_MIN", std::string("0.10"));
        ScopedEnvVarLut gmax_guard("PETIT_FISH_DET_LUT_GAIN_MAX", std::string("0.50"));
        ScopedEnvVarLut int_guard("PETIT_FISH_DET_LUT_UPDATE_INTERVAL", std::string("0"));

        const auto cfg = petit::fish_det_lut_config_from_env();
        EXPECT_NEAR(cfg.dark_luma_threshold, cfg.dark_luma_floor + 0.02f, 1e-6f);
        EXPECT_NEAR(cfg.gamma_min, 0.35f, 1e-6f);
        EXPECT_NEAR(cfg.gain_max, 1.0f, 1e-6f);
        EXPECT_NEAR(cfg.gain_min, 1.0f, 1e-6f);
        EXPECT_EQ(cfg.update_interval_frames, 1);
    }
    {
        ScopedEnvVarLut en_guard("PETIT_FISH_DET_LUT", std::string("1"));
        ScopedEnvVarLut thr_guard("PETIT_FISH_DET_LUT_DARK_LUMA_THRESHOLD", std::string("2.50"));
        ScopedEnvVarLut gm_guard("PETIT_FISH_DET_LUT_GAMMA_MIN", std::string("1.90"));
        ScopedEnvVarLut gmax_guard("PETIT_FISH_DET_LUT_GAIN_MAX", std::string("5.00"));
        ScopedEnvVarLut int_guard("PETIT_FISH_DET_LUT_UPDATE_INTERVAL", std::string("9999"));

        const auto cfg = petit::fish_det_lut_config_from_env();
        EXPECT_NEAR(cfg.dark_luma_threshold, 0.80f, 1e-6f);
        EXPECT_NEAR(cfg.gamma_min, 1.0f, 1e-6f);
        EXPECT_NEAR(cfg.gain_max, 2.0f, 1e-6f);
        EXPECT_NEAR(cfg.gain_min, 0.5f, 1e-6f);
        EXPECT_EQ(cfg.update_interval_frames, 600);
    }
    {
        ScopedEnvVarLut en_guard("PETIT_FISH_DET_LUT", std::string("1"));
        ScopedEnvVarLut thr_guard("PETIT_FISH_DET_LUT_DARK_LUMA_THRESHOLD", std::string("bad"));
        ScopedEnvVarLut gm_guard("PETIT_FISH_DET_LUT_GAMMA_MIN", std::string("nan"));
        ScopedEnvVarLut wb_guard("PETIT_FISH_DET_LUT_WB", std::string("maybe"));
        ScopedEnvVarLut gmax_guard("PETIT_FISH_DET_LUT_GAIN_MAX", std::string("inf"));
        ScopedEnvVarLut int_guard("PETIT_FISH_DET_LUT_UPDATE_INTERVAL", std::string("30px"));

        const auto cfg = petit::fish_det_lut_config_from_env();
        EXPECT_TRUE(cfg.enabled);
        EXPECT_FALSE(cfg.enable_white_balance);
        EXPECT_NEAR(cfg.dark_luma_threshold, 0.28f, 1e-6f);
        EXPECT_NEAR(cfg.gamma_min, 0.78f, 1e-6f);
        EXPECT_NEAR(cfg.gain_max, 1.35f, 1e-6f);
        EXPECT_NEAR(cfg.gain_min, 0.75f, 1e-6f);
        EXPECT_EQ(cfg.update_interval_frames, 45);
    }

    // 验证 CoastalAiBundle::load_from_resolver_with_options 将完整 FishDetLutConfig 透传到 fish 检测器。
    petit::ResourceResolver empty_resolver(std::filesystem::path{}, std::filesystem::path{});
    petit::CoastalAiBundle bundle{};
    EXPECT_FALSE(bundle.fish.lut_config().enabled);

    petit::CoastalAiLoadOptions opts{};
    opts.fish_det_lut_enabled = true;
    (void)bundle.load_from_resolver_with_options(empty_resolver, opts);
    EXPECT_TRUE(bundle.fish.lut_config().enabled);
    EXPECT_FALSE(bundle.fish.lut_config().enable_white_balance);

    opts.fish_det_lut_enabled = false;
    opts.fish_det_lut = petit::make_fish_det_lut_preset(petit::FishDetLutPreset::WbAndGamma, true);
    opts.fish_det_lut.dark_luma_threshold = 0.40f;
    opts.fish_det_lut.gamma_min = 0.68f;
    opts.fish_det_lut.gain_max = 1.50f;
    opts.fish_det_lut.gain_min = 0.67f;
    opts.fish_det_lut.update_interval_frames = 60;
    (void)bundle.load_from_resolver_with_options(empty_resolver, opts);
    const auto applied = bundle.fish.lut_config();
    EXPECT_TRUE(applied.enabled);
    EXPECT_TRUE(applied.enable_white_balance);
    EXPECT_NEAR(applied.dark_luma_threshold, 0.40f, 1e-6f);
    EXPECT_NEAR(applied.gamma_min, 0.68f, 1e-6f);
    EXPECT_NEAR(applied.gain_max, 1.50f, 1e-6f);
    EXPECT_NEAR(applied.gain_min, 0.67f, 1e-6f);
    EXPECT_EQ(applied.update_interval_frames, 60);

    opts.fish_det_lut = petit::FishDetLutConfig{};
    opts.fish_det_lut_enabled = false;
    (void)bundle.load_from_resolver_with_options(empty_resolver, opts);
    EXPECT_FALSE(bundle.fish.lut_config().enabled);
    EXPECT_FALSE(bundle.fish.lut_config().enable_white_balance);
}
