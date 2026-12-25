#include "test_framework.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <tuple>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/frame_motion_gate.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/ort_session.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/water_vision.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace fs = std::filesystem;

namespace {

fs::path resolve_repo_resource_dir_fmg() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path(__FILE__).parent_path().parent_path().parent_path() / "resource/resource";
#endif
}

#ifdef _WIN32
// 仅限 Windows 宿主机离线评测使用的轻量 GDI+ 动态加载 JPEG 解码器（零额外链接库依赖，不进入生产代码）。
class WinGdiPlusJpegLoader {
public:
    WinGdiPlusJpegLoader() {
        dll_ = ::LoadLibraryA("gdiplus.dll");
        if (!dll_) return;
        auto load_sym = [&](const char* name, auto& dst) {
            const FARPROC raw = ::GetProcAddress(dll_, name);
            if (!raw) return;
            std::memcpy(&dst, &raw, sizeof(dst));
        };
        load_sym("GdiplusStartup", p_startup_);
        load_sym("GdiplusShutdown", p_shutdown_);
        load_sym("GdipCreateBitmapFromFile", p_create_);
        load_sym("GdipDisposeImage", p_dispose_);
        load_sym("GdipGetImageWidth", p_width_);
        load_sym("GdipGetImageHeight", p_height_);
        load_sym("GdipBitmapLockBits", p_lock_);
        load_sym("GdipBitmapUnlockBits", p_unlock_);
        if (!p_startup_ || !p_shutdown_ || !p_create_ || !p_dispose_ ||
            !p_width_ || !p_height_ || !p_lock_ || !p_unlock_) {
            return;
        }
        GdiplusStartupInput input{};
        input.gdiplus_version = 1;
        if (p_startup_(&token_, &input, nullptr) == 0) {
            ready_ = true;
        }
    }

    ~WinGdiPlusJpegLoader() {
        if (ready_ && p_shutdown_) {
            p_shutdown_(token_);
        }
        if (dll_) {
            ::FreeLibrary(dll_);
        }
    }

    bool ready() const noexcept { return ready_; }

    petit::Image load_bgr24(const fs::path& path) const {
        if (!ready_) return {};
        const std::wstring wpath = path.wstring();
        void* bmp = nullptr;
        if (p_create_(wpath.c_str(), &bmp) != 0 || bmp == nullptr) {
            return {};
        }
        unsigned int w = 0;
        unsigned int h = 0;
        petit::Image out;
        if (p_width_(bmp, &w) == 0 && p_height_(bmp, &h) == 0 && w > 0 && h > 0) {
            GpRect rc{0, 0, static_cast<int>(w), static_cast<int>(h)};
            GpBitmapData bd{};
            constexpr int kPixelFormat24bppRGB = 0x00021808; // 内存字节序即为 B,G,R
            constexpr unsigned int kImageLockModeRead = 1;
            if (p_lock_(bmp, &rc, kImageLockModeRead, kPixelFormat24bppRGB, &bd) == 0 && bd.scan0 != nullptr) {
                out = petit::Image(static_cast<int>(w), static_cast<int>(h), petit::PixelFormat::BGR24, 0);
                const std::size_t row_bytes = static_cast<std::size_t>(w) * 3u;
                for (unsigned int y = 0; y < h; ++y) {
                    const std::uint8_t* src =
                        static_cast<const std::uint8_t*>(bd.scan0) +
                        static_cast<std::ptrdiff_t>(y) * static_cast<std::ptrdiff_t>(bd.stride);
                    std::memcpy(out.row(static_cast<int>(y)), src, row_bytes);
                }
                p_unlock_(bmp, &bd);
            }
        }
        p_dispose_(bmp);
        return out;
    }

private:
    struct GdiplusStartupInput {
        std::uint32_t gdiplus_version = 1;
        void* debug_event_callback = nullptr;
        int suppress_background_thread = 0;
        int suppress_external_codecs = 0;
    };
    struct GpRect {
        int x = 0;
        int y = 0;
        int w = 0;
        int h = 0;
    };
    struct GpBitmapData {
        unsigned int width = 0;
        unsigned int height = 0;
        int stride = 0;
        int pixel_format = 0;
        void* scan0 = nullptr;
        std::uintptr_t reserved = 0;
    };

    using FnStartup = int(__stdcall*)(std::uintptr_t*, const GdiplusStartupInput*, void*);
    using FnShutdown = void(__stdcall*)(std::uintptr_t);
    using FnCreateBitmapFromFile = int(__stdcall*)(const wchar_t*, void**);
    using FnDisposeImage = int(__stdcall*)(void*);
    using FnGetImageWidth = int(__stdcall*)(void*, unsigned int*);
    using FnGetImageHeight = int(__stdcall*)(void*, unsigned int*);
    using FnBitmapLockBits = int(__stdcall*)(void*, const GpRect*, unsigned int, int, GpBitmapData*);
    using FnBitmapUnlockBits = int(__stdcall*)(void*, GpBitmapData*);

    HMODULE dll_ = nullptr;
    std::uintptr_t token_ = 0;
    bool ready_ = false;
    FnStartup p_startup_ = nullptr;
    FnShutdown p_shutdown_ = nullptr;
    FnCreateBitmapFromFile p_create_ = nullptr;
    FnDisposeImage p_dispose_ = nullptr;
    FnGetImageWidth p_width_ = nullptr;
    FnGetImageHeight p_height_ = nullptr;
    FnBitmapLockBits p_lock_ = nullptr;
    FnBitmapUnlockBits p_unlock_ = nullptr;
};
#endif

petit::Image make_textured_scene_1280x720(int offset_x, int offset_y) {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = img.row(y);
        const int wy = y - offset_y;
        for (int x = 0; x < 1280; ++x) {
            const int wx = x - offset_x;
            const double wave =
                std::sin(static_cast<double>(wx) * 0.025) * 45.0 +
                std::cos(static_cast<double>(wy) * 0.032) * 40.0;
            const int base = std::clamp(static_cast<int>(std::lround(128.0 + wave)), 15, 240);
            row[x * 3 + 0] = static_cast<std::uint8_t>(base);
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(base - 10, 10, 245));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(base - 25, 10, 245));
        }
    }
    return img;
}

petit::Image make_calm_ocean_1280x720(std::uint8_t b = 185, std::uint8_t g = 132, std::uint8_t r = 38) {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = img.row(y);
        const int grad = (y - 360) / 36; // 温和纵向深浅渐变（无局部团块）
        for (int x = 0; x < 1280; ++x) {
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(b) + grad, 0, 255));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(g) + grad, 0, 255));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(r) + grad / 2, 0, 255));
        }
    }
    return img;
}

petit::Image make_water_mask_320x180(int x0, int y0, int x1, int y1) {
    petit::Image m(320, 180, 1, 0);
    for (int y = std::max(0, y0); y < std::min(180, y1); ++y) {
        std::uint8_t* r = m.row(y);
        for (int x = std::max(0, x0); x < std::min(320, x1); ++x) {
            r[x] = 255;
        }
    }
    return m;
}

} // namespace

PETIT_TEST(FrameMotionGate_ThumbExtractMadShiftAndPerformance) {
    const petit::Image base = make_textured_scene_1280x720(0, 0);
    const petit::Image shifted = make_textured_scene_1280x720(40, -20); // +2.0 thumb_x, -1.0 thumb_y

    // 1. BGR24 与 BGRA32 提取结果必须逐像素一致。
    petit::Image base_bgra(1280, 720, petit::PixelFormat::BGRA32, 255);
    for (int y = 0; y < 720; ++y) {
        const std::uint8_t* s = base.row(y);
        std::uint8_t* d = base_bgra.row(y);
        for (int x = 0; x < 1280; ++x) {
            d[x * 4 + 0] = s[x * 3 + 0];
            d[x * 4 + 1] = s[x * 3 + 1];
            d[x * 4 + 2] = s[x * 3 + 2];
            d[x * 4 + 3] = 255;
        }
    }
    const auto t_bgr = petit::FrameMotionGate::extract_thumb_64x36(base.view());
    const auto t_bgra = petit::FrameMotionGate::extract_thumb_64x36(base_bgra.view());
    EXPECT_TRUE(t_bgr.valid);
    EXPECT_TRUE(t_bgra.valid);
    EXPECT_EQ(t_bgr.luma, t_bgra.luma);

    // 2. 相同帧 MAD==0，平移帧检出正确方向和幅值，HUD 边角变动不污染核心 MAD。
    const auto m_same = petit::FrameMotionGate::compare_thumbs(t_bgr, t_bgra);
    EXPECT_TRUE(m_same.valid);
    EXPECT_NEAR(m_same.mad, 0.0, 1e-9);
    EXPECT_NEAR(m_same.shift_mag_thumb(), 0.0, 0.05);

    const auto t_shift = petit::FrameMotionGate::extract_thumb_64x36(shifted.view());
    const auto m_shift = petit::FrameMotionGate::compare_thumbs(t_bgr, t_shift);
    EXPECT_TRUE(m_shift.valid);
    EXPECT_TRUE(m_shift.mad > 5.0);
    EXPECT_NEAR(m_shift.shift_x_thumb, 2.0, 0.45);
    EXPECT_NEAR(m_shift.shift_y_thumb, -1.0, 0.45);

    petit::Image hud_changed = base.clone();
    hud_changed.fill_rect_bgr({0, 0, 1280, 60}, 250, 250, 250);       // 顶栏 HUD 突变
    hud_changed.fill_rect_bgr({0, 635, 1280, 85}, 10, 10, 10);        // 底边按键突变
    const auto t_hud = petit::FrameMotionGate::extract_thumb_64x36(hud_changed.view());
    const auto m_hud = petit::FrameMotionGate::compare_thumbs(t_bgr, t_hud);
    EXPECT_NEAR(m_hud.mad, 0.0, 1e-9);

    // 3. 性能基线：64x36 提取 + 比较平均耗时应远低于 0.1ms（测试断言留 CI 抖动余量 < 0.5ms）。
    constexpr int kIters = 200;
    const auto t0 = std::chrono::steady_clock::now();
    double sink = 0.0;
    for (int i = 0; i < kIters; ++i) {
        const auto th = petit::FrameMotionGate::extract_thumb_64x36(base.view());
        sink += petit::FrameMotionGate::compare_thumbs(t_bgr, th).mad;
    }
    const double avg_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() /
        static_cast<double>(kIters);
    std::cout << "[BENCH] extract_thumb_64x36 + compare_thumbs avg=" << std::fixed << std::setprecision(4)
              << avg_ms << " ms (sink=" << sink << ")\n";
    EXPECT_TRUE(avg_ms < 0.5);
}

PETIT_TEST(FrameMotionGate_SegReuseHardLimitsAndActionInvalidation) {
    const petit::Image f0 = make_textured_scene_1280x720(0, 0);
    const petit::Image f_tiny = make_textured_scene_1280x720(4, 0);   // ~0.2 thumb px
    const petit::Image f_big = make_textured_scene_1280x720(80, 0);   // ~4.0 thumb px
    const auto th0 = petit::FrameMotionGate::extract_thumb_64x36(f0.view());
    const auto th_tiny = petit::FrameMotionGate::extract_thumb_64x36(f_tiny.view());
    const auto th_big = petit::FrameMotionGate::extract_thumb_64x36(f_big.view());

    petit::FrameMotionGate gate;
    petit::SegReuseConfig cfg{};
    cfg.max_consecutive_reuses = 3;
    cfg.max_mad = 6.0;
    cfg.max_shift_thumb_px = 1.5;
    cfg.max_age_s = 0.45;

    // 1. 无锚帧禁止复用。
    EXPECT_FALSE(gate.evaluate_seg_reuse(th0, 10.0, true, cfg).can_reuse);

    // 2. 提交锚帧后允许连续复用最多 3 帧，第 4 帧硬刷新。
    gate.commit_fresh_seg(th0, 10.0);
    for (int step = 1; step <= 3; ++step) {
        const auto dec = gate.evaluate_seg_reuse(th_tiny, 10.0 + 0.10 * step, true, cfg);
        EXPECT_TRUE(dec.can_reuse);
        gate.record_reused_tick();
    }
    const auto dec4 = gate.evaluate_seg_reuse(th_tiny, 10.40, true, cfg);
    EXPECT_FALSE(dec4.can_reuse);
    EXPECT_EQ(std::string(dec4.reason), std::string("streak_limit"));

    // 3. 即使外部传入超大 max_consecutive_reuses，也硬钳制在 <= 4 帧。
    gate.commit_fresh_seg(th0, 20.0);
    petit::SegReuseConfig loose_cfg = cfg;
    loose_cfg.max_consecutive_reuses = 99;
    loose_cfg.max_age_s = 5.0;
    for (int step = 1; step <= 4; ++step) {
        EXPECT_TRUE(gate.evaluate_seg_reuse(th0, 20.0 + 0.1 * step, true, loose_cfg).can_reuse);
        gate.record_reused_tick();
    }
    EXPECT_FALSE(gate.evaluate_seg_reuse(th0, 20.5, true, loose_cfg).can_reuse);

    // 4. 转向/脱困/动作突变立即失效，绝不复用旧掩膜。
    gate.commit_fresh_seg(th0, 30.0);
    const auto dec_act = gate.evaluate_seg_reuse(th0, 30.05, /*allow_reuse_this_tick=*/false, cfg);
    EXPECT_FALSE(dec_act.can_reuse);
    EXPECT_FALSE(gate.has_anchor());

    // 5. 大幅平移或超时均立即拒绝复用。
    gate.commit_fresh_seg(th0, 40.0);
    EXPECT_FALSE(gate.evaluate_seg_reuse(th_big, 40.08, true, cfg).can_reuse);
    EXPECT_FALSE(gate.evaluate_seg_reuse(th0, 40.60, true, cfg).can_reuse);

    // 6. <= 1.2s 全量检测兜底计时器与时钟回拨保护。
    EXPECT_TRUE(gate.is_full_detect_due(50.0, 1.2));
    gate.mark_full_detect_ran(50.0);
    EXPECT_FALSE(gate.is_full_detect_due(50.8, 1.2));
    EXPECT_TRUE(gate.is_full_detect_due(51.25, 1.2));
    EXPECT_TRUE(gate.is_full_detect_due(49.5, 1.2)); // 时钟回拨强制放行
}

PETIT_TEST(FrameMotionGate_WaterFishCandidateSyntheticAndMaskedBeachMad) {
    const petit::Image calm = make_calm_ocean_1280x720();
    const petit::Image water_mask = make_water_mask_320x180(120, 20, 310, 160);
    const petit::Image empty_mask(320, 180, 1, 0);

    // 1. 空水域掩膜返回 false。
    EXPECT_FALSE(petit::FrameMotionGate::has_water_fish_candidate(calm.view(), empty_mask.view()));

    // 2. 平静空海面（仅在陆地非水域放强暗块）必须过滤为 false。
    petit::Image calm_land_noise = calm.clone();
    calm_land_noise.fill_rect_bgr({80, 260, 120, 80}, 15, 15, 15); // 位于 x<480 陆地区（水域掩膜外）
    const auto r_calm = petit::FrameMotionGate::check_water_fish_candidate(calm_land_noise.view(), water_mask.view());
    EXPECT_FALSE(r_calm.has_candidate);

    // 3. 水域内暗鱼影 -> true。
    petit::Image dark_fish = calm.clone();
    dark_fish.fill_rect_bgr({860, 320, 56, 26}, 95, 58, 18);
    EXPECT_TRUE(petit::FrameMotionGate::has_water_fish_candidate(dark_fish.view(), water_mask.view()));

    // 4. 水域内发光/亮斑鱼影 -> true。
    petit::Image bright_fish = calm.clone();
    bright_fish.fill_rect_bgr({860, 320, 48, 24}, 240, 232, 165);
    EXPECT_TRUE(petit::FrameMotionGate::has_water_fish_candidate(bright_fish.view(), water_mask.view()));

    // 5. 水域内暖色金鱼影（即便亮度接近水面，(R-B) 暖色突跃仍可捕获）-> true。
    petit::Image gold_fish = calm.clone();
    gold_fish.fill_rect_bgr({860, 320, 48, 24}, 70, 130, 165);
    EXPECT_TRUE(petit::FrameMotionGate::has_water_fish_candidate(gold_fish.view(), water_mask.view()));

    // 6. 赶海局部沙滩掩膜 MAD：水域翻浪不触发，沙滩新增目标立即触发。
    const petit::Image sand_mask = make_water_mask_320x180(160, 40, 300, 150);
    petit::Image beach_prev = make_calm_ocean_1280x720(150, 180, 200);
    petit::Image beach_wave_only = beach_prev.clone();
    beach_wave_only.fill_rect_bgr({80, 160, 360, 380}, 250, 250, 250); // 仅左海翻白浪，沙滩不变
    petit::Image beach_new_item = beach_prev.clone();
    beach_new_item.fill_rect_bgr({820, 280, 160, 140}, 40, 50, 210);   // 沙滩内出现新目标
    const auto th_bp = petit::FrameMotionGate::extract_thumb_64x36(beach_prev.view());
    const auto th_bw = petit::FrameMotionGate::extract_thumb_64x36(beach_wave_only.view());
    const auto th_bi = petit::FrameMotionGate::extract_thumb_64x36(beach_new_item.view());
    int masked_cells = 0;
    const double mad_wave = petit::FrameMotionGate::masked_thumb_mad(th_bp, th_bw, sand_mask.view(), &masked_cells);
    const double mad_item = petit::FrameMotionGate::masked_thumb_mad(th_bp, th_bi, sand_mask.view(), &masked_cells);
    EXPECT_TRUE(masked_cells > 100);
    EXPECT_NEAR(mad_wave, 0.0, 1e-6);
    EXPECT_TRUE(mad_item > 5.0);

    // 7. 鱼影初筛单帧耗时测试（应 < 0.3ms，断言留 CI 抖动余量 < 1.5ms）。
    constexpr int kFishIters = 100;
    const auto t0 = std::chrono::steady_clock::now();
    int hits = 0;
    for (int i = 0; i < kFishIters; ++i) {
        if (petit::FrameMotionGate::has_water_fish_candidate(dark_fish.view(), water_mask.view())) {
            ++hits;
        }
    }
    const double avg_ms =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count() /
        static_cast<double>(kFishIters);
    std::cout << "[BENCH] has_water_fish_candidate avg=" << std::fixed << std::setprecision(4)
              << avg_ms << " ms (hits=" << hits << ")\n";
    EXPECT_EQ(hits, kFishIters);
    EXPECT_TRUE(avg_ms < 1.5);
}

PETIT_TEST(FrameMotionGate_RealDataset140FishRecallGate) {
#ifdef _WIN32
    const fs::path eval_json_path("D:/Work/.exp-a-cpu-ort-bench/datasets/fish_det_eval.json");
    const fs::path repo_res = resolve_repo_resource_dir_fmg();
    if (!fs::is_regular_file(eval_json_path) || !petit::OrtRuntime::instance().available() ||
        !fs::is_regular_file(repo_res / "model/detect/fishing/fish_det.onnx") ||
        !fs::is_regular_file(repo_res / "model/coastal/coastal_seg.onnx") ||
        !fs::is_regular_file(repo_res / "model/inland/inland_seg_v7.onnx")) {
        std::cout << "[SKIP] Real 140-frame dataset or ORT/models not present on this machine.\n";
        return;
    }

    WinGdiPlusJpegLoader jpeg;
    EXPECT_TRUE(jpeg.ready());

    std::ifstream ifs(eval_json_path);
    EXPECT_TRUE(ifs.good());
    std::string json_text((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    auto parsed = petit::parse_json(json_text);
    EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
    const auto* samples = parsed.value.find("samples");
    EXPECT_TRUE(samples != nullptr && samples->is_array());

    petit::ResourceResolver resolver(repo_res, fs::path{});
    petit::CoastalAiBundle ai;
    petit::CoastalAiLoadOptions load_opts{};
    load_opts.inference = petit::InferenceConfig::from_cores(/*real_cores=*/8, /*configured=*/4);
    load_opts.lazy_load = true;
    load_opts.fish_det_precision = "fp32";
    load_opts.coastal_seg_precision = "fp32";
    load_opts.inland_seg_precision = "fp32";
    load_opts.enable_beach_seg = false;
    ai.configure_lazy(resolver, load_opts);
    const auto* fish_ai = ai.resolve_fish_detector(&resolver);
    const auto* coastal_ai = ai.resolve_coastal_segmenter(&resolver);
    const auto* inland_ai = ai.resolve_inland_segmenter("v7", &resolver);
    EXPECT_TRUE(fish_ai != nullptr && fish_ai->ready());
    EXPECT_TRUE(coastal_ai != nullptr && coastal_ai->ready());
    EXPECT_TRUE(inland_ai != nullptr && inland_ai->ready());

    int total_loaded = 0;
    int pos_frames = 0;
    int pos_recalled = 0;
    int neg_frames = 0;
    int neg_filtered = 0;
    int total_ref_boxes = 0;
    int recalled_ref_boxes = 0;
    double gate_ms_sum = 0.0;

    for (std::size_t i = 0; i < samples->as_array().size(); ++i) {
        const auto& item = samples->as_array()[i];
        const auto* p_val = item.find("path");
        const auto* g_val = item.find("group");
        if (!p_val || !p_val->is_string()) continue;
        const fs::path img_path(p_val->as_string());
        const std::string group = (g_val && g_val->is_string()) ? g_val->as_string() : std::string{};
        petit::Image frame = jpeg.load_bgr24(img_path);
        if (frame.empty()) continue;
        ++total_loaded;

        // 1. 用 FP32 fish_det 基准获取参考真值鱼框（conf_fish=0.18, conf_gold=0.24 与生产口径对齐）。
        const auto ref_boxes = fish_ai->detect(frame.view(), /*conf_fish=*/0.18, /*conf_gold=*/0.24, /*nms_iou=*/0.45);
        const bool is_pos = !ref_boxes.empty();

        // 2. 生成真实水域掩膜（扣除 HUD 遮罩，与生产 build_coastal_scene_from_onnx_seg / segment_pond_scene 契约一致）。
        petit::CoordMapper frame_mapper(frame.width(), frame.height());
        const petit::Image hud_valid = petit::build_hud_valid_mask_small(320, 180, /*bazaar_layout=*/false, &frame_mapper);
        petit::Image water_mask(320, 180, 1, 0);
        const bool is_pond = (group.rfind("pond:", 0) == 0);
        if (!is_pond) {
            if (auto cseg = coastal_ai->segment(frame.view(), 320, 180); cseg.has_value() && !cseg->ocean_mask.empty()) {
                water_mask = cseg->ocean_mask.clone();
                if (!cseg->pier_mask.empty() && cseg->pier_mask.width() == 320 && cseg->pier_mask.height() == 180) {
                    for (int y = 0; y < 180; ++y) {
                        const std::uint8_t* pr = cseg->pier_mask.row(y);
                        std::uint8_t* wr = water_mask.row(y);
                        for (int x = 0; x < 320; ++x) {
                            if (pr[x] != 0u) wr[x] = 0u;
                        }
                    }
                }
            }
        }
        const int c_px = petit::count_nonzero(water_mask.view());
        if (is_pond || c_px < 1200) {
            if (auto iseg = inland_ai->segment(frame.view(), 320, 180); iseg.has_value() && !iseg->water_mask.empty()) {
                const int i_px = petit::count_nonzero(iseg->water_mask.view());
                if (i_px > c_px) {
                    water_mask = iseg->water_mask.clone();
                }
            }
        }
        if (petit::count_nonzero(water_mask.view()) < 400) {
            water_mask = petit::Image(320, 180, 1, 255);
        }
        for (int y = 0; y < 180; ++y) {
            const std::uint8_t* hr = hud_valid.row(y);
            std::uint8_t* wr = water_mask.row(y);
            for (int x = 0; x < 320; ++x) {
                if (hr[x] == 0u) wr[x] = 0u;
            }
        }

        const auto gt0 = std::chrono::steady_clock::now();
        const auto cand = petit::FrameMotionGate::check_water_fish_candidate(frame.view(), water_mask.view());
        gate_ms_sum += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - gt0).count();

        if (is_pos) {
            ++pos_frames;
            total_ref_boxes += static_cast<int>(ref_boxes.size());
            if (cand.has_candidate) {
                ++pos_recalled;
                recalled_ref_boxes += static_cast<int>(ref_boxes.size());
            } else {
                std::cout << "[MISS_POS] idx=" << i << " group=" << group
                          << " boxes=" << ref_boxes.size()
                          << " water_px=" << cand.water_pixels
                          << " cand_px=" << cand.candidate_pixels
                          << " max_blob=" << cand.max_blob_pixels
                          << " dark=" << cand.peak_dark_contrast
                          << " bright=" << cand.peak_bright_contrast
                          << " warm=" << cand.peak_warm_contrast << "\n";
            }
        } else {
            ++neg_frames;
            if (!cand.has_candidate) {
                ++neg_filtered;
            }
        }
    }

    const double pos_recall = (pos_frames > 0) ? (static_cast<double>(pos_recalled) / pos_frames) : 0.0;
    const double box_recall = (total_ref_boxes > 0) ? (static_cast<double>(recalled_ref_boxes) / total_ref_boxes) : 0.0;
    const double neg_filter_rate = (neg_frames > 0) ? (static_cast<double>(neg_filtered) / neg_frames) : 0.0;
    const double avg_gate_ms = (total_loaded > 0) ? (gate_ms_sum / total_loaded) : 0.0;

    std::cout << "[REAL_140_EVAL] loaded=" << total_loaded
              << " pos=" << pos_recalled << "/" << pos_frames
              << " (" << std::fixed << std::setprecision(2) << (pos_recall * 100.0) << "%)"
              << " boxes=" << recalled_ref_boxes << "/" << total_ref_boxes
              << " (" << (box_recall * 100.0) << "%)"
              << " neg_filtered=" << neg_filtered << "/" << neg_frames
              << " (" << (neg_filter_rate * 100.0) << "%)"
              << " avg_gate_ms=" << std::setprecision(4) << avg_gate_ms << " ms\n";

    EXPECT_EQ(total_loaded, 140);
    EXPECT_TRUE(pos_frames >= 90);
    EXPECT_TRUE(pos_recall >= 0.99);
    EXPECT_TRUE(avg_gate_ms < 0.6);
#endif
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "[PASS] " << tc.name << "\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
        }
    }
    std::cout << "[test_frame_motion_gate] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
