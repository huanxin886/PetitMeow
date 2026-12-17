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

PETIT_TEST(FishDetLutNightBlueDarkBoost) {
    // 2. 夜间偏蓝 + 低照度 -> B 增益降低、R 增益升高、gamma < 1.0 提亮暗部，单调且输出严格在 [0, 1]。
    petit::FishDetLutConfig cfg{};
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
    // 3. 晨昏偏暖（高 R 低 B、正常亮度）-> R 增益降低、B 增益升高、gamma 保持 1.0。
    petit::FishDetLutConfig cfg{};
    petit::FishDetWaterStats stats{};
    stats.mean_r = 185.0f;
    stats.mean_g = 135.0f;
    stats.mean_b = 85.0f;
    stats.luma = (0.299f * stats.mean_r + 0.587f * stats.mean_g + 0.114f * stats.mean_b) / 255.0f;
    stats.sample_count = 1024;

    const petit::FishDetLutTable tbl = petit::build_fish_det_lut(stats, cfg);
    EXPECT_FALSE(tbl.is_identity);
    EXPECT_TRUE(tbl.gain_r < 1.0f);
    EXPECT_TRUE(tbl.gain_b > 1.0f);
    EXPECT_NEAR(tbl.gamma, 1.0f, 1e-6f);
}

PETIT_TEST(FishDetLutGainClampGuardrails) {
    // 4. 极端单色输入下各通道增益严格被限幅在 [gain_min, gain_max]。
    petit::FishDetLutConfig cfg{};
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

PETIT_TEST(FishDetLutEnvVarParsingAndBundleConfig) {
    // 8. PETIT_FISH_DET_LUT 环境变量解析（默认关闭，支持 1/true/on/yes）与 Bundle 配置透传。
    {
        ScopedEnvVarLut guard("PETIT_FISH_DET_LUT", std::nullopt);
        const auto opts = petit::CoastalAiLoadOptions::from_env(/*real_cores_override=*/4);
        EXPECT_FALSE(opts.fish_det_lut_enabled);
    }
    const char* truthy_vals[] = {"1", "true", "TRUE", "on", "On", "yes", " YES "};
    for (const char* v : truthy_vals) {
        ScopedEnvVarLut guard("PETIT_FISH_DET_LUT", std::string(v));
        const auto opts = petit::CoastalAiLoadOptions::from_env(/*real_cores_override=*/4);
        EXPECT_TRUE(opts.fish_det_lut_enabled);
    }
    const char* falsy_vals[] = {"0", "false", "off", "no", "invalid", "  "};
    for (const char* v : falsy_vals) {
        ScopedEnvVarLut guard("PETIT_FISH_DET_LUT", std::string(v));
        const auto opts = petit::CoastalAiLoadOptions::from_env(/*real_cores_override=*/4);
        EXPECT_FALSE(opts.fish_det_lut_enabled);
    }

    // 验证 CoastalAiBundle::load_from_resolver_with_options 将开关正确配置到 fish 检测器。
    petit::ResourceResolver empty_resolver(std::filesystem::path{}, std::filesystem::path{});
    petit::CoastalAiBundle bundle{};
    EXPECT_FALSE(bundle.fish.lut_config().enabled);

    petit::CoastalAiLoadOptions opts{};
    opts.fish_det_lut_enabled = true;
    (void)bundle.load_from_resolver_with_options(empty_resolver, opts);
    EXPECT_TRUE(bundle.fish.lut_config().enabled);

    opts.fish_det_lut_enabled = false;
    (void)bundle.load_from_resolver_with_options(empty_resolver, opts);
    EXPECT_FALSE(bundle.fish.lut_config().enabled);
}
