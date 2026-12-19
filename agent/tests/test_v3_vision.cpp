#include "test_framework.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/ort_session.hpp"
#include "petit/redline_detector.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/water_vision.hpp"

namespace fs = std::filesystem;

namespace {

struct ScopedTempDir {
    fs::path path;
    explicit ScopedTempDir(const std::string& tag) {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        path = fs::temp_directory_path() / ("petit_v3_test_" + tag + "_" + std::to_string(stamp));
        fs::create_directories(path);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

double ref_patch_score_double(const petit::ImageView& src,
                              int ox,
                              int oy,
                              const petit::ImageView& templ,
                              petit::MatchMethod method) {
    const int w = templ.width();
    const int h = templ.height();
    const int c = templ.channels();
    const int sc = src.channels();
    const double n = static_cast<double>(w * h);
    double sum_i[3] = {0.0, 0.0, 0.0};
    double sum_t[3] = {0.0, 0.0, 0.0};
    double sq_i[3] = {0.0, 0.0, 0.0};
    double sq_t[3] = {0.0, 0.0, 0.0};
    double dot[3] = {0.0, 0.0, 0.0};
    for (int y = 0; y < h; ++y) {
        const std::uint8_t* sr = src.row(oy + y) + ox * sc;
        const std::uint8_t* tr = templ.row(y);
        for (int x = 0; x < w; ++x) {
            for (int k = 0; k < c; ++k) {
                const double iv = static_cast<double>(sr[x * sc + k]);
                const double tv = static_cast<double>(tr[x * c + k]);
                sum_i[k] += iv;
                sum_t[k] += tv;
                sq_i[k] += iv * iv;
                sq_t[k] += tv * tv;
                dot[k] += iv * tv;
            }
        }
    }
    if (method == petit::MatchMethod::CCoeffNormed) {
        double num = 0.0, vi = 0.0, vt = 0.0;
        for (int k = 0; k < c; ++k) {
            const double mi = sum_i[k] / n;
            const double mt = sum_t[k] / n;
            num += dot[k] - sum_i[k] * mt;
            vi += std::max(0.0, sq_i[k] - sum_i[k] * mi);
            vt += std::max(0.0, sq_t[k] - sum_t[k] * mt);
        }
        const double min_var = 1e-4 * n * static_cast<double>(c);
        if (vi <= min_var || vt <= min_var) return 0.0;
        const double den = std::sqrt(vi * vt);
        return (den <= 1e-12) ? 0.0 : std::clamp(num / den, -1.0, 1.0);
    }
    double sqd = 0.0, ni = 0.0, nt = 0.0;
    for (int k = 0; k < c; ++k) {
        sqd += std::max(0.0, sq_i[k] - 2.0 * dot[k] + sq_t[k]);
        ni += sq_i[k];
        nt += sq_t[k];
    }
    const double den = std::sqrt(ni * nt);
    if (den <= 1e-12) return (sqd <= 1e-12) ? 1.0 : 0.0;
    return std::clamp(1.0 - sqd / den, -1.0, 1.0);
}

petit::Image make_smooth_textured_image(int w, int h, int c, std::uint32_t seed) {
    petit::Image img(w, h, c);
    std::mt19937 rng(seed);
    std::uniform_int_distribution<int> noise(-18, 18);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            for (int k = 0; k < c; ++k) {
                const double wave =
                    128.0 + 48.0 * std::sin((x + k * 13) * 0.11) + 42.0 * std::cos((y + k * 21) * 0.09);
                const int val = std::clamp(static_cast<int>(std::lround(wave)) + noise(rng), 0, 255);
                row[x * c + k] = static_cast<std::uint8_t>(val);
            }
        }
    }
    return img;
}

petit::Image make_v3_bite_tpl(double scale_v = 1.0) {
    petit::Image tpl(21, 22, 3);
    auto sc = [&](int v) -> std::uint8_t {
        return static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(v * scale_v)), 0, 255));
    };
    tpl.fill_bgr(sc(25), sc(35), sc(50));
    for (int y = 2; y < 20; ++y) {
        for (int x = 2; x < 19; ++x) {
            const int d2 = (x - 10) * (x - 10) + (y - 11) * (y - 11);
            if (d2 <= 64 && d2 >= 16) tpl.set_bgr(x, y, sc(25), sc(200), sc(252));
        }
    }
    tpl.fill_rect_bgr({8, 3, 5, 9}, sc(80), sc(230), sc(255));
    return tpl;
}

void draw_seg_bgr(petit::Image& img, int x1, int y1, int x2, int y2, int half_t,
                  std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int steps = std::max(std::abs(x2 - x1), std::abs(y2 - y1)) * 2 + 1;
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const int cx = static_cast<int>(std::lround(x1 + (x2 - x1) * t));
        const int cy = static_cast<int>(std::lround(y1 + (y2 - y1) * t));
        for (int dy = -half_t; dy <= half_t; ++dy) {
            for (int dx = -half_t; dx <= half_t; ++dx) {
                img.set_bgr(cx + dx, cy + dy, b, g, r);
            }
        }
    }
}

class V3SimClock final : public petit::IClock {
public:
    double t = 0.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override { if (s > 0.0) t += s; }
};

class V3TouchBackend final : public petit::ITouchBackend {
public:
    bool down = false;
    int downs = 0;
    bool touch_down(int, int, int, int) override { down = true; ++downs; return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { down = false; return true; }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class V3FrameSource final : public petit::IFrameSource {
public:
    std::function<petit::Result<petit::Image>()> fn;
    explicit V3FrameSource(std::function<petit::Result<petit::Image>()> f) : fn(std::move(f)) {}
    petit::Result<petit::Image> capture() override { return fn(); }
};

class V3TagHud final : public petit::IHudProbe {
public:
    bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
        return !f.empty() && f.ptr(0, 0)[2] == 1;
    }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
};

class InspectingFishEngine final : public petit::IFishInferenceEngine {
public:
    bool saw_call = false;
    bool bl_all_zero = false;
    bool br_all_zero = false;
    bool mid_nonzero = false;
    int src_w = 1280;
    int src_h = 720;
    bool inspect_hud = true;
    std::vector<petit::FishDetection> dets;

    bool is_loaded() const override { return true; }
    petit::Result<petit::RawYoloTensor> run(const std::vector<float>& nchw, int input_w, int input_h) override {
        saw_call = true;
        if (inspect_hud) {
            // 1280x720 -> 640x360 letterbox (scale=0.5, pad_x=0, pad_y=140), NCHW RGB/255
            const std::size_t plane = static_cast<std::size_t>(input_w) * static_cast<std::size_t>(input_h);
            auto is_zero_src = [&](int sx, int sy) {
                const int lx = std::clamp(sx / 2, 0, input_w - 1);
                const int ly = std::clamp(140 + sy / 2, 0, input_h - 1);
                const std::size_t idx = static_cast<std::size_t>(ly) * static_cast<std::size_t>(input_w) +
                                        static_cast<std::size_t>(lx);
                if (idx + 2u * plane >= nchw.size()) return false;
                return nchw[idx] == 0.0f && nchw[plane + idx] == 0.0f && nchw[2u * plane + idx] == 0.0f;
            };
            bl_all_zero = is_zero_src(0, 718) && is_zero_src(384, 412) && is_zero_src(200, 560);
            br_all_zero = is_zero_src(966, 526) && is_zero_src(1278, 718) && is_zero_src(1136, 546);
            mid_nonzero = !is_zero_src(396, 404) && !is_zero_src(390, 400) &&
                          !is_zero_src(954, 520) && !is_zero_src(960, 514) && !is_zero_src(640, 300);
        }
        const double lb_scale = std::min(static_cast<double>(input_w) / static_cast<double>(src_w),
                                         static_cast<double>(input_h) / static_cast<double>(src_h));
        const int rw = std::max(1, static_cast<int>(std::lround(src_w * lb_scale)));
        const int rh = std::max(1, static_cast<int>(std::lround(src_h * lb_scale)));
        const double pad_x = static_cast<double>((input_w - rw) / 2);
        const double pad_y = static_cast<double>((input_h - rh) / 2);
        petit::RawYoloTensor t{1, static_cast<int>(dets.size()), 6, {}};
        t.data.reserve(dets.size() * 6u);
        for (const auto& d : dets) {
            t.data.push_back(static_cast<float>(d.x1 * lb_scale + pad_x));
            t.data.push_back(static_cast<float>(d.y1 * lb_scale + pad_y));
            t.data.push_back(static_cast<float>(d.x2 * lb_scale + pad_x));
            t.data.push_back(static_cast<float>(d.y2 * lb_scale + pad_y));
            t.data.push_back(static_cast<float>(d.score));
            t.data.push_back(static_cast<float>(d.class_id));
        }
        return petit::Result<petit::RawYoloTensor>::success(std::move(t));
    }
};

} // namespace

PETIT_TEST(V3ImageMatchSolidWhiteZeroAndParityWithDoubleRef) {
    const petit::Image tpl_bgr = make_v3_bite_tpl(1.0);
    const petit::Image tpl_gray = petit::to_gray8(tpl_bgr.view());

    // 1. 纯白 255 / 纯黑 0 / 纯灰 128（含小图穷举与大图 2x 金字塔）CCoeffNormed 必须严格返回 0.0。
    for (std::uint8_t fill : {std::uint8_t{0}, std::uint8_t{128}, std::uint8_t{255}}) {
        petit::Image small_bgr(80, 60, 3, fill);
        petit::Image small_gray(80, 60, 1, fill);
        petit::Image large_bgr(320, 200, 3, fill);
        petit::Image large_gray(320, 200, 1, fill);
        EXPECT_NEAR(petit::match_template_best(small_bgr.view(), tpl_bgr.view(), petit::MatchMethod::CCoeffNormed).score, 0.0, 1e-12);
        EXPECT_NEAR(petit::match_template_best(small_gray.view(), tpl_gray.view(), petit::MatchMethod::CCoeffNormed).score, 0.0, 1e-12);
        EXPECT_NEAR(petit::match_template_best(large_bgr.view(), tpl_bgr.view(), petit::MatchMethod::CCoeffNormed).score, 0.0, 1e-12);
        EXPECT_NEAR(petit::match_template_best(large_gray.view(), tpl_gray.view(), petit::MatchMethod::CCoeffNormed).score, 0.0, 1e-12);
    }

    // 常量模板返回 0.0；全黑-全黑 OneMinusSqDiffNormed 返回 1.0。
    const petit::Image const_tpl(20, 20, 3, 255);
    const petit::Image textured_small = make_smooth_textured_image(72, 54, 3, 101u);
    EXPECT_NEAR(petit::match_template_best(textured_small.view(), const_tpl.view(), petit::MatchMethod::CCoeffNormed).score, 0.0, 1e-12);
    const petit::Image black_src(200, 150, 1, 0);
    const petit::Image black_tpl(16, 16, 1, 0);
    EXPECT_NEAR(petit::match_template_best(black_src.view(), black_tpl.view(), petit::MatchMethod::OneMinusSqDiffNormed).score, 1.0, 1e-12);

    // 2. 小 ROI 穷举与 double 参考实现严格对齐 (<= 1e-4)，覆盖 Gray8 / BGR24 / BGRA32。
    for (int ch : {1, 3}) {
        const petit::Image src = make_smooth_textured_image(64, 48, ch, static_cast<std::uint32_t>(200 + ch));
        const petit::Image tpl = make_smooth_textured_image(15, 13, ch, static_cast<std::uint32_t>(300 + ch));
        for (auto method : {petit::MatchMethod::CCoeffNormed, petit::MatchMethod::OneMinusSqDiffNormed}) {
            double ref_best = -std::numeric_limits<double>::infinity();
            for (int y = 0; y <= src.height() - tpl.height(); ++y) {
                for (int x = 0; x <= src.width() - tpl.width(); ++x) {
                    ref_best = std::max(ref_best, ref_patch_score_double(src.view(), x, y, tpl.view(), method));
                }
            }
            const auto got = petit::match_template_best(src.view(), tpl.view(), method);
            EXPECT_TRUE(got.valid);
            EXPECT_NEAR(got.score, ref_best, 1e-4);
            const double pscore = petit::match_patch_score(
                src.subview({got.location.x, got.location.y, tpl.width(), tpl.height()}), tpl.view(), method);
            EXPECT_NEAR(pscore, got.score, 1e-9);
        }
    }

    // 3. 大 ROI 触发 2x 粗到精金字塔 (360x240, templ 24x24, span=72576 >= 16000)，精确找回植入的独特目标（含奇数坐标偏移）。
    for (int ch : {1, 3}) {
        petit::Image big = make_smooth_textured_image(360, 240, ch, static_cast<std::uint32_t>(500 + ch));
        petit::Image patch(24, 24, ch, 20);
        for (int y = 0; y < 24; ++y) {
            std::uint8_t* row = patch.row(y);
            for (int x = 0; x < 24; ++x) {
                const bool ring = ((x - 12) * (x - 12) + (y - 12) * (y - 12) <= 81) &&
                                  ((x - 12) * (x - 12) + (y - 12) * (y - 12) >= 25);
                const bool bar = (x >= 9 && x <= 14 && y >= 4 && y <= 14);
                const bool dot = (x >= 4 && x <= 8 && y >= 16 && y <= 20);
                for (int k = 0; k < ch; ++k) {
                    std::uint8_t v = static_cast<std::uint8_t>(28 + k * 14);
                    if (ring) v = static_cast<std::uint8_t>(k == 0 ? 45 : (k == 1 ? 205 : 248));
                    if (bar) v = static_cast<std::uint8_t>(k == 2 ? 255 : (k == 1 ? 235 : 95));
                    if (dot) v = static_cast<std::uint8_t>(k == 0 ? 235 : 65);
                    row[x * ch + k] = v;
                }
            }
        }
        const int gx = 213;
        const int gy = 137;
        for (int y = 0; y < patch.height(); ++y) {
            std::copy_n(patch.row(y), patch.width() * ch, big.ptr(gx, gy + y));
        }
        for (auto method : {petit::MatchMethod::CCoeffNormed, petit::MatchMethod::OneMinusSqDiffNormed}) {
            const auto res = petit::match_template_best(big.view(), patch.view(), method);
            EXPECT_TRUE(res.valid);
            EXPECT_EQ(res.location.x, gx);
            EXPECT_EQ(res.location.y, gy);
            EXPECT_NEAR(res.score, 1.0, 1e-4);
        }
    }

    // 4. 高频 1px 棋盘格模板（2x 下采样退化为纯灰 128）自动回退全分辨率穷举并精确命中。
    petit::Image chk_src(192, 144, 1, 128);
    petit::Image chk_tpl(16, 16, 1, 0);
    for (int y = 0; y < 16; ++y) {
        for (int x = 0; x < 16; ++x) {
            const std::uint8_t v = ((x + y) & 1) ? 240 : 16;
            chk_tpl.row(y)[x] = v;
            chk_src.row(83 + y)[119 + x] = v;
        }
    }
    const auto chk_res = petit::match_template_best(chk_src.view(), chk_tpl.view(), petit::MatchMethod::CCoeffNormed);
    EXPECT_TRUE(chk_res.valid);
    EXPECT_EQ(chk_res.location.x, 119);
    EXPECT_EQ(chk_res.location.y, 83);
    EXPECT_NEAR(chk_res.score, 1.0, 1e-4);
}

PETIT_TEST(V3ActivityPhaseBasePacingRates) {
    EXPECT_NEAR(petit::kFpsIdle, 2.5, 1e-9);
    EXPECT_NEAR(petit::kFpsDialogue, 2.5, 1e-9);
    EXPECT_NEAR(petit::kFpsWaitBite, 18.0, 1e-9);
    EXPECT_NEAR(petit::kFpsReel, 26.0, 1e-9);

    EXPECT_NEAR(petit::base_fps(petit::ActivityPhase::Idle), 2.5, 1e-9);
    EXPECT_NEAR(petit::base_fps(petit::ActivityPhase::Dialogue), 2.5, 1e-9);
    EXPECT_NEAR(petit::base_fps(petit::ActivityPhase::WaitBite), 18.0, 1e-9);
    EXPECT_NEAR(petit::base_fps(petit::ActivityPhase::Reel), 26.0, 1e-9);

    EXPECT_NEAR(petit::base_frame_interval_s(petit::ActivityPhase::Idle), 1.0 / 2.5, 1e-9);
    EXPECT_NEAR(petit::base_frame_interval_s(petit::ActivityPhase::Dialogue), 1.0 / 2.5, 1e-9);
    EXPECT_NEAR(petit::base_frame_interval_s(petit::ActivityPhase::WaitBite), 1.0 / 18.0, 1e-9);
    EXPECT_NEAR(petit::base_frame_interval_s(petit::ActivityPhase::Reel), 1.0 / 26.0, 1e-9);
}

PETIT_TEST(V3BiteGateBudgetLatencyAndFishingTelemetry) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image calm_sea(1280, 720, 3);
    calm_sea.fill_bgr(165, 130, 60);

    // 1. 空海（有/无 bobber_hint）：均不触发且严格 < 2,000 px。
    const auto g_none = petit::evaluate_bite_gate(calm_sea.view(), mapper);
    EXPECT_FALSE(g_none.triggered);
    EXPECT_TRUE(g_none.sampled_pixels > 0);
    EXPECT_TRUE(g_none.sampled_pixels < 2000);

    const auto g_hint = petit::evaluate_bite_gate(calm_sea.view(), mapper, petit::Point{610, 335});
    EXPECT_FALSE(g_hint.triggered);
    EXPECT_TRUE(g_hint.sampled_pixels > 0);
    EXPECT_TRUE(g_hint.sampled_pixels < 2000);

    // 2. 满屏亮金沙滩：门控拒绝每帧触发（交给 3Hz safety refine）。
    petit::Image solid_gold(1280, 720, 3);
    solid_gold.fill_bgr(40, 215, 255);
    const auto g_solid = petit::evaluate_bite_gate(solid_gold.view(), mapper);
    EXPECT_FALSE(g_solid.triggered);
    EXPECT_FALSE(g_solid.ring_confirmed);
    EXPECT_TRUE(g_solid.sampled_pixels < 2000);

    // 3. 浮标上方亮金咬钩图标：有 hint 与无 hint 均立即触发。
    const petit::Image tpl = make_v3_bite_tpl(1.0);
    petit::Image bite_img = calm_sea.clone();
    for (int y = 0; y < tpl.height(); ++y) {
        for (int x = 0; x < tpl.width(); ++x) {
            const auto* p = tpl.ptr(x, y);
            bite_img.set_bgr(600 + x, 300 + y, p[0], p[1], p[2]);
        }
    }
    const auto g_bite_hint = petit::evaluate_bite_gate(bite_img.view(), mapper, petit::Point{610, 335});
    EXPECT_TRUE(g_bite_hint.triggered);
    EXPECT_TRUE(g_bite_hint.bobber_triggered);
    EXPECT_TRUE(g_bite_hint.sampled_pixels < 2000);

    const auto g_bite_global = petit::evaluate_bite_gate(bite_img.view(), mapper);
    EXPECT_TRUE(g_bite_global.triggered);
    EXPECT_TRUE(g_bite_global.sampled_pixels < 2000);

    // 4. Cast button 外圈半环金光（非闭合像素圈）必须拒绝，只有完整 4 象限闭合金环才触发。
    petit::Image half_ring = calm_sea.clone();
    const int rcx = 1132, rcy = 526;
    for (int y = rcy - 90; y <= rcy + 90; ++y) {
        for (int x = rcx; x <= rcx + 90; ++x) { // 仅右半圆，非完整闭合像素圈
            const double d = std::hypot(x - rcx, y - rcy);
            if (d >= 71.0 && d <= 80.0) {
                half_ring.set_bgr(x, y, 60, 225, 252);
            }
        }
    }
    const auto g_half = petit::evaluate_bite_gate(half_ring.view(), mapper);
    EXPECT_FALSE(g_half.ring_triggered);
    EXPECT_FALSE(g_half.ring_confirmed);

    petit::Image full_ring = calm_sea.clone();
    for (int y = rcy - 90; y <= rcy + 90; ++y) {
        for (int x = rcx - 90; x <= rcx + 90; ++x) { // 完整闭合 360° 金色像素圈
            const double d = std::hypot(x - rcx, y - rcy);
            if (d >= 71.0 && d <= 80.0) {
                full_ring.set_bgr(x, y, 60, 225, 252);
            }
        }
    }
    const auto g_full = petit::evaluate_bite_gate(full_ring.view(), mapper);
    EXPECT_TRUE(g_full.ring_triggered);
    EXPECT_TRUE(g_full.triggered);
    EXPECT_TRUE(g_full.ring_confirmed);

    // 5. task_fishing WaitBite + Reel 遥测 @@PETIT:METRIC@@ JSON 结构校验。
    V3SimClock clock;
    V3TouchBackend tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(tpl, 1.0));
    V3TagHud hud;

    int stage = 0;
    V3FrameSource frames([&]() -> petit::Result<petit::Image> {
        petit::Image f = calm_sea.clone();
        if (stage == 0) {
            if (tb.downs > 0) { stage = 1; f.set_bgr(0, 0, 0, 0, 0); return petit::Result<petit::Image>::success(std::move(f)); }
            f.set_bgr(0, 0, 0, 0, 1);
            return petit::Result<petit::Image>::success(std::move(f));
        }
        if (stage <= 3) {
            ++stage;
            f.set_bgr(0, 0, 0, 0, 0);
            return petit::Result<petit::Image>::success(std::move(f));
        }
        if (stage == 4) {
            ++stage;
            petit::Image bi = bite_img.clone();
            bi.set_bgr(0, 0, 0, 0, 0);
            return petit::Result<petit::Image>::success(std::move(bi));
        }
        if (clock.now_s() >= 2.5) {
            // 收线末段左侧弹出暗底白字战利品横幅（供 ocr_catch_name=false 真鱼获视觉确认）。
            const petit::Rect tr = mapper.roi("catch_toast");
            f.fill_rect_bgr(tr, 28, 32, 38);
            f.fill_rect_bgr({tr.x + 12, tr.y + tr.h / 3, tr.w / 2, tr.h / 4}, 242, 244, 248);
        }
        f.set_bgr(0, 0, 0, 0, (clock.now_s() >= 3.0) ? 1 : 0);
        return petit::Result<petit::Image>::success(std::move(f));
    });

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.hud_probe = &hud;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::FixedFishingConfig cfg{};
    cfg.max_casts = 1;
    cfg.auto_aim = false;
    cfg.auto_eat = false;
    cfg.ocr_catch_name = false;
    const auto fres = petit::run_fixed_fishing(ctx, cfg);
    EXPECT_EQ(fres.total_catches, 1);

    bool saw_wait_metric = false;
    for (const auto& line : logs) {
        const std::string prefix = "@@PETIT:METRIC@@ ";
        if (line.rfind(prefix, 0) == 0) {
            auto parsed = petit::parse_json(line.substr(prefix.size()));
            EXPECT_TRUE(parsed.ok());
            const auto* ph = parsed.value.find("phase");
            if (ph && ph->as_string() == "wait_bite") {
                saw_wait_metric = true;
                EXPECT_TRUE(parsed.value.find("gate_ms") != nullptr);
                EXPECT_TRUE(parsed.value.find("gold_ratio") != nullptr);
                EXPECT_TRUE(parsed.value.find("bite_cc") != nullptr);
                EXPECT_NEAR(parsed.value.find("fps")->as_double(), 18.0, 0.1);
            }
        }
    }
    EXPECT_TRUE(saw_wait_metric);
}

PETIT_TEST(V3RedLineDynamicWindowTracksMovingLineAndFallsBack) {
    EXPECT_NEAR(petit::RoundLineLock::kPadX720, 96.0, 1e-9);
    EXPECT_NEAR(petit::RoundLineLock::kPadY720, 64.0, 1e-9);

    petit::CoordMapper mapper(1280, 720);
    const petit::Rect full_roi = mapper.roi("red_line");
    petit::RoundLineLock lock(full_roi, 1.0);
    petit::IlluminantEstimate normal{};
    normal.is_strong_sunset = false;

    auto make_line_frame = [](int x0) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(160, 130, 55);
        draw_seg_bgr(img, x0, 220, x0 + 60, 380, 1, 25, 25, 238);
        return img;
    };

    // 第 1、2 帧兼容锁定，窗口围绕线段 (±96, ±64)，面积远小于全 ROI (1120x480=537600)。
    auto h1 = petit::RedLineDetector::detect(make_line_frame(300).view(), mapper, normal, &lock);
    EXPECT_TRUE(h1.has_value());
    EXPECT_FALSE(lock.region().has_value());

    auto h2 = petit::RedLineDetector::detect(make_line_frame(304).view(), mapper, normal, &lock);
    EXPECT_TRUE(h2.has_value());
    EXPECT_TRUE(lock.region().has_value());
    const int initial_x = lock.region()->x;
    EXPECT_TRUE(lock.region()->area() < full_roi.area() / 4);

    // 连续向右缓慢横移 5 步（共 +200 px，超出静态 ±96 窗口），动态窗必须全程锁定跟随！
    for (int step = 1; step <= 5; ++step) {
        const auto hk = petit::RedLineDetector::detect(
            make_line_frame(304 + step * 40).view(), mapper, normal, &lock);
        EXPECT_TRUE(hk.has_value());
        EXPECT_TRUE(hk->from_lock_region);
        EXPECT_TRUE(lock.region().has_value());
    }
    EXPECT_TRUE(lock.region()->x > initial_x + 150);

    // 突然大跳回左侧 (x=150)：锁定窗漏检 -> 当帧自动回退全 ROI 并重置锁定。
    auto hj = petit::RedLineDetector::detect(make_line_frame(150).view(), mapper, normal, &lock);
    EXPECT_TRUE(hj.has_value());
    EXPECT_FALSE(hj->from_lock_region);
    EXPECT_FALSE(lock.region().has_value());
}

PETIT_TEST(V3OrtFishEngineEpParserHudMaskAndParamCompat) {
    EXPECT_EQ(petit::parse_inference_ep("auto"), petit::InferenceEp::Auto);
    EXPECT_EQ(petit::parse_inference_ep("AUTO"), petit::InferenceEp::Auto);
    EXPECT_EQ(petit::parse_inference_ep("cpu"), petit::InferenceEp::Cpu);
    EXPECT_EQ(petit::parse_inference_ep("  Cpu "), petit::InferenceEp::Cpu);
    EXPECT_EQ(petit::parse_inference_ep("ncnn"), petit::InferenceEp::Ncnn);
    EXPECT_EQ(petit::parse_inference_ep("NCNN"), petit::InferenceEp::Ncnn);
    EXPECT_EQ(petit::parse_inference_ep("unknown_ep"), petit::InferenceEp::Auto);

    EXPECT_EQ(std::string(petit::inference_ep_to_string(petit::InferenceEp::Auto)), "auto");
    EXPECT_EQ(std::string(petit::inference_ep_to_string(petit::InferenceEp::Cpu)), "cpu");
    EXPECT_EQ(std::string(petit::inference_ep_to_string(petit::InferenceEp::Ncnn)), "ncnn");
    EXPECT_EQ(petit::inference_ep_to_maa_value(petit::InferenceEp::Auto), 0);
    EXPECT_EQ(petit::inference_ep_to_maa_value(petit::InferenceEp::Cpu), 1);
    EXPECT_EQ(petit::inference_ep_to_maa_value(petit::InferenceEp::Ncnn), 6);

    // 1280x720 精确边界清零：(x<=390, y>=405) 与 (x>=960, y>=520)。
    petit::CoordMapper m720(1280, 720);
    petit::Image img720(1280, 720, 3);
    img720.fill_bgr(180, 120, 40);
    petit::mask_hud_for_fish_detect(img720, m720);
    EXPECT_EQ(img720.ptr(390, 405)[0], std::uint8_t{0});
    EXPECT_EQ(img720.ptr(0, 719)[0], std::uint8_t{0});
    EXPECT_EQ(img720.ptr(391, 405)[0], std::uint8_t{180});
    EXPECT_EQ(img720.ptr(390, 404)[0], std::uint8_t{180});
    EXPECT_EQ(img720.ptr(960, 520)[0], std::uint8_t{0});
    EXPECT_EQ(img720.ptr(1279, 719)[0], std::uint8_t{0});
    EXPECT_EQ(img720.ptr(959, 520)[0], std::uint8_t{180});
    EXPECT_EQ(img720.ptr(960, 519)[0], std::uint8_t{180});

    // 2400x1080 + safe_insets(60,0,60,0), scale=1.5：bl_x1 = 60 + 585 = 645, bl_y0 = 1080 - 473 = 607。
    petit::CoordMapper m_wide(2400, 1080, {60, 0, 60, 0});
    petit::Image img_wide(2400, 1080, 3);
    img_wide.fill_bgr(150, 100, 30);
    petit::mask_hud_for_fish_detect(img_wide, m_wide);
    EXPECT_EQ(img_wide.ptr(645, 608)[0], std::uint8_t{0});
    EXPECT_EQ(img_wide.ptr(10, 900)[0], std::uint8_t{0});
    EXPECT_EQ(img_wide.ptr(646, 608)[0], std::uint8_t{150});
    EXPECT_EQ(img_wide.ptr(2340 - 480, 1080 - 300)[0], std::uint8_t{0});
    EXPECT_EQ(img_wide.ptr(2340 - 481, 1080 - 300)[0], std::uint8_t{150});

    // detect_fish_onnx_fused 默认自动对送入推理引擎的帧清零 HUD。
    petit::Image raw(1280, 720, 3);
    raw.fill_bgr(190, 130, 50);
    auto inspect_engine = std::make_shared<InspectingFishEngine>();
    petit::FishDetector inspect_det(inspect_engine);
    (void)petit::detect_fish_onnx_fused(raw.view(), m720, &inspect_det);
    EXPECT_TRUE(inspect_engine->saw_call);
    EXPECT_TRUE(inspect_engine->bl_all_zero);
    EXPECT_TRUE(inspect_engine->br_all_zero);
    EXPECT_TRUE(inspect_engine->mid_nonzero);
}

PETIT_TEST(V3BeachCollectiblesWarmCoolCloseUpAndZeroUiFp) {
    // 1. 暖黄晴天沙滩 + 近景大珊瑚 (72x72 = 5184 px > 旧上限 3800) + 小白贝壳 + 低色度暗脚印。
    {
        petit::Image warm(1280, 720, 3);
        warm.fill_bgr(134, 188, 214); // 暖黄沙滩 RGB(214,188,134)
        warm.fill_rect_bgr({0, 0, 1280, 180}, 220, 135, 30); // 上方深海
        warm.fill_rect_bgr({400, 340, 72, 72}, 92, 108, 238); // 近景饱和珊瑚红 RGB(238,108,92)
        warm.fill_rect_bgr({760, 440, 20, 20}, 232, 246, 250); // 远景小白贝壳
        warm.fill_rect_bgr({520, 460, 20, 16}, 102, 146, 168); // 低色度暗脚印（应忽略）

        const auto hits = petit::detect_beach_collectibles(warm.view(), {});
        bool saw_coral = false, saw_shell = false, saw_footprint = false;
        for (const auto& h : hits) {
            if (std::hypot(h.center.x - 436, h.center.y - 376) <= 24.0 && h.area_px_720 >= 4200) saw_coral = true;
            if (std::hypot(h.center.x - 770, h.center.y - 450) <= 20.0) saw_shell = true;
            if (std::hypot(h.center.x - 530, h.center.y - 468) <= 20.0) saw_footprint = true;
        }
        EXPECT_TRUE(saw_coral);
        EXPECT_TRUE(saw_shell);
        EXPECT_FALSE(saw_footprint);
    }

    // 2. 冷紫灰月光沙滩（模拟 66a_coral_near 与 66a2_after_pickup）。
    {
        petit::Image cool(1280, 720, 3);
        cool.fill_bgr(118, 106, 113); // 冷紫灰沙滩 RGB(113,106,118)
        cool.fill_rect_bgr({0, 0, 1280, 330}, 252, 198, 146); // 上方晴蓝海天
        EXPECT_TRUE(petit::detect_beach_collectibles(cool.view(), {}).empty());

        cool.fill_rect_bgr({560, 404, 40, 36}, 190, 205, 208); // 玩家左脚边近景珊瑚
        const auto hits = petit::detect_beach_collectibles(cool.view(), {});
        EXPECT_TRUE(!hits.empty());
        EXPECT_TRUE(std::hypot(hits.front().center.x - 580, hits.front().center.y - 422) <= 24.0);
    }

    // 3. 负样本零误报：手机奶白菜单、底部对话气泡、无海面室内暖壁纸。
    {
        petit::Image phone_ui(1280, 720, 3);
        phone_ui.fill_bgr(185, 222, 236); // 奶白 UI
        phone_ui.fill_rect_bgr({480, 360, 28, 28}, 90, 220, 250); // 图标色块
        EXPECT_TRUE(petit::detect_beach_collectibles(phone_ui.view(), {}).empty());

        petit::Image dlg(1280, 720, 3);
        dlg.fill_bgr(134, 188, 214);
        dlg.fill_rect_bgr({0, 0, 1280, 180}, 220, 135, 30);
        dlg.fill_rect_bgr({360, 535, 560, 145}, 205, 232, 240); // 底部奶白对话气泡
        dlg.fill_rect_bgr({760, 380, 24, 24}, 235, 248, 252);
        EXPECT_TRUE(petit::detect_beach_collectibles(dlg.view(), {}).empty());

        petit::Image indoor(1280, 720, 3);
        indoor.fill_bgr(130, 180, 212); // 无海面暖墙
        indoor.fill_rect_bgr({500, 340, 32, 32}, 240, 248, 255);
        EXPECT_TRUE(petit::detect_beach_collectibles(indoor.view(), {}).empty());
    }
}

PETIT_TEST(V3BobberDashedNoHitShortCircuitWide20x9AndCoastalSceneAiFallback) {
    constexpr double kPi = 3.14159265358979323846;

    // 构造清晰白色中心浮标模板（用于 hit_tpl，即使中心高分匹配也绝不可靠 best_is_hit_tpl 把虚线圈短路判成 Hit）。
    petit::Image hit_tpl(24, 30, 3);
    hit_tpl.fill_bgr(190, 120, 20);
    hit_tpl.fill_rect_bgr({9, 5, 6, 20}, 248, 248, 248);
    hit_tpl.fill_rect_bgr({6, 11, 12, 8}, 252, 252, 252);

    auto blit_bgr = [](petit::Image& dst, const petit::Image& src, int ox, int oy) {
        for (int y = 0; y < src.height(); ++y) {
            const int dy = oy + y;
            if (dy < 0 || dy >= dst.height()) continue;
            for (int x = 0; x < src.width(); ++x) {
                const int dx = ox + x;
                if (dx < 0 || dx >= dst.width()) continue;
                const std::uint8_t* p = src.ptr(x, y);
                dst.set_bgr(dx, dy, p[0], p[1], p[2]);
            }
        }
    };

    auto draw_ellipse_ring = [&](petit::Image& img, int cx, int cy, double rx, double ry,
                                 bool dashed, std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                 int thickness = 2) {
        for (int a = 0; a < 360; ++a) {
            if (dashed && ((a / 15) % 2 == 1)) continue; // 12 段虚线 -> 24 次亮暗跳变
            const double rad = static_cast<double>(a) * kPi / 180.0;
            const double ca = std::cos(rad);
            const double sa = std::sin(rad);
            for (int t = -thickness; t <= thickness; ++t) {
                const int px = static_cast<int>(std::lround(cx + (rx + t) * ca));
                const int py = static_cast<int>(std::lround(cy + (ry + t * (ry / std::max(1.0, rx))) * sa));
                if (px >= 0 && px < img.width() && py >= 0 && py < img.height()) {
                    img.set_bgr(px, py, b, g, r);
                }
            }
        }
    };

    petit::BobberDetector det;
    det.set_templates(hit_tpl, {});

    // 1. 去掉 best_is_hit_tpl OR 短路后：hit_tpl 高分匹配 + 虚线圈必须判为 Miss（绝不误判 Hit 空抛）！
    {
        petit::CoordMapper m720(1280, 720);
        petit::Image dashed_frame(1280, 720, 3);
        dashed_frame.fill_bgr(190, 120, 20);
        const int cx = 640, cy = 320;
        blit_bgr(dashed_frame, hit_tpl, cx - hit_tpl.width() / 2, cy - hit_tpl.height() / 2);
        draw_ellipse_ring(dashed_frame, cx, cy + 8, 56.0, 36.0, /*dashed=*/true, 248, 248, 248);

        const petit::BobberHit bh = det.detect(dashed_frame.view(), m720);
        EXPECT_TRUE(bh.score >= 0.72); // 中心模板高分命中
        EXPECT_EQ(bh.state, petit::BobberState::Miss);
        EXPECT_TRUE(bh.ring_transitions > 10);

        // 同一模板配连续实线环必须判为 Hit！
        petit::Image solid_frame(1280, 720, 3);
        solid_frame.fill_bgr(190, 120, 20);
        blit_bgr(solid_frame, hit_tpl, cx - hit_tpl.width() / 2, cy - hit_tpl.height() / 2);
        draw_ellipse_ring(solid_frame, cx, cy + 8, 56.0, 36.0, /*dashed=*/false, 248, 248, 248);

        const petit::BobberHit sh = det.detect(solid_frame.view(), m720);
        EXPECT_EQ(sh.state, petit::BobberState::Hit);
        EXPECT_TRUE(sh.ring_transitions <= 10);

        // 假白点（无外环）绝不可遮蔽陆地红圈：classify_ring 返回 None 后放行红圈分支！
        petit::Image red_with_white_noise(1280, 720, 3);
        red_with_white_noise.fill_bgr(110, 160, 120);
        blit_bgr(red_with_white_noise, hit_tpl, 420, 240); // 无外环的孤立白模板噪点
        draw_ellipse_ring(red_with_white_noise, 760, 340, 42.0, 30.0, /*dashed=*/false, 20, 20, 238);
        const petit::BobberHit rh = det.detect(red_with_white_noise.view(), m720);
        EXPECT_EQ(rh.state, petit::BobberState::Red);
        EXPECT_NEAR(rh.center.x, 760, 12.0);
        EXPECT_NEAR(rh.center.y, 340, 12.0);
    }

    // 2. 20:9 (2780x1264) + safe_insets(120, 20, 40, 24)：HUD 掩膜精确锚定、搜索框左右不截断、safe_rect 偏移正确。
    {
        petit::CoordMapper m20x9(2780, 1264, {120, 20, 40, 24});
        const petit::Rect safe = m20x9.safe_rect();
        const double s = m20x9.scale(); // 1220 / 720 ≈ 1.6944
        EXPECT_EQ(safe.x, 120);
        EXPECT_EQ(safe.y, 20);
        EXPECT_EQ(safe.w, 2620);
        EXPECT_EQ(safe.h, 1220);

        const petit::Image hud = petit::build_hud_valid_mask_small(2780, 1264, /*bazaar_layout=*/false, &m20x9);
        const int expected_bl_x = static_cast<int>(std::lround(safe.x + 390.0 * s));
        const int expected_bl_y = static_cast<int>(std::lround(safe.bottom() - 315.0 * s));
        const int expected_br_x = static_cast<int>(std::lround(safe.right() - 320.0 * s));
        const int expected_br_y = static_cast<int>(std::lround(safe.bottom() - 200.0 * s));
        const int expected_top_y = static_cast<int>(std::lround(safe.y + 90.0 * s));

        EXPECT_EQ(hud.row(expected_top_y - 1)[1400], std::uint8_t{0});
        EXPECT_EQ(hud.row(expected_top_y + 1)[1400], std::uint8_t{255});
        EXPECT_EQ(hud.row(expected_bl_y)[expected_bl_x], std::uint8_t{0});
        EXPECT_EQ(hud.row(expected_bl_y)[expected_bl_x + 2], std::uint8_t{255}); // 20:9 真实水面未被 16:9 拉伸误遮
        EXPECT_EQ(hud.row(expected_br_y)[expected_br_x], std::uint8_t{0});
        EXPECT_EQ(hud.row(expected_br_y)[expected_br_x - 2], std::uint8_t{255}); // 右侧按钮紧邻水面保持可见

        // BobberDetector 全画面搜索框覆盖完整 safe_rect 宽度（远大于 16:9 fish_detect 窄框）
        petit::Image wide_frame(2780, 1264, 3);
        wide_frame.fill_bgr(190, 120, 20);
        const petit::Rect sr = petit::BobberDetector::full_search_rect(wide_frame.view(), m20x9);
        const petit::Rect legacy_fish_roi = m20x9.roi("fish_detect");
        EXPECT_TRUE(sr.x <= safe.x + static_cast<int>(std::lround(26.0 * s)));
        EXPECT_TRUE(sr.right() >= safe.right() - static_cast<int>(std::lround(26.0 * s)));
        EXPECT_TRUE(sr.w > legacy_fish_roi.w + 300);

        // 在 20:9 远右侧（超出 16:9 居中框右侧）放置等比缩放的实线白圈，必须准确检出 Hit！
        const int far_cx = safe.right() - static_cast<int>(std::lround(140.0 * s));
        const int far_cy = safe.y + static_cast<int>(std::lround(280.0 * s));
        const petit::Image scaled_tpl = petit::resize(
            hit_tpl.view(),
            static_cast<int>(std::lround(hit_tpl.width() * s)),
            static_cast<int>(std::lround(hit_tpl.height() * s)),
            petit::InterpMode::Bilinear);
        blit_bgr(wide_frame, scaled_tpl, far_cx - scaled_tpl.width() / 2, far_cy - scaled_tpl.height() / 2);
        draw_ellipse_ring(wide_frame, far_cx, far_cy + static_cast<int>(std::lround(8.0 * s)),
                          56.0 * s, 36.0 * s, /*dashed=*/false, 248, 248, 248, 3);
        const petit::BobberHit wide_hit = det.detect(wide_frame.view(), m20x9);
        EXPECT_EQ(wide_hit.state, petit::BobberState::Hit);
        EXPECT_NEAR(wide_hit.center.x, far_cx, 16.0);

        // ort_fish_engine 坐标过滤必须遵守 safe_rect_.x/y 偏移
        auto box_engine = std::make_shared<InspectingFishEngine>();
        box_engine->inspect_hud = false;
        box_engine->src_w = 2780;
        box_engine->src_h = 1264;
        // bad_y 落在 fish_detect ROI 内但低于 fopts.min_y_720=150，确保直接检验 ort_fish_engine 的 safe_rect_.y 偏移过滤
        const double bad_y = static_cast<double>(safe.y) + 120.0 * s;
        const double ok_y = static_cast<double>(safe.y) + 220.0 * s;
        const double ok_x = static_cast<double>(safe.x) + 500.0 * s;
        box_engine->dets = {
            {ok_x - 20.0 * s, bad_y - 12.0 * s, ok_x + 20.0 * s, bad_y + 12.0 * s, 0.90, 0},
            {ok_x - 20.0 * s, ok_y - 12.0 * s, ok_x + 20.0 * s, ok_y + 12.0 * s, 0.88, 0},
        };
        petit::FishDetector box_det(box_engine);
        petit::FishOnnxFusionOptions fopts{};
        fopts.min_y_720 = 150;
        fopts.mask_hud = false;
        fopts.normalize_strong_sunset = false;
        const auto filtered = petit::detect_fish_onnx_fused(wide_frame.view(), m20x9, &box_det, fopts);
        EXPECT_EQ(filtered.size(), std::size_t{1});
        EXPECT_NEAR(filtered[0].center().y, ok_y, 2.0);
    }

    // 3. segment_coastal_scene 与 detect_fish_shadows(FishDetectorOnnx)：无模型优雅回退；有模型产出 from_onnx=true 及全门控。
    {
        petit::CoordMapper m720(1280, 720);
        petit::Image pier_scene(320, 180, 3);
        pier_scene.fill_bgr(185, 205, 215);
        pier_scene.fill_rect_bgr({0, 0, 135, 180}, 195, 125, 18);
        pier_scene.fill_rect_bgr({135, 36, 75, 54}, 55, 105, 165);

        const petit::CoastalSceneSegment fb = petit::segment_coastal_scene(pier_scene.view(), nullptr, &m720);
        EXPECT_FALSE(fb.from_onnx);
        EXPECT_FALSE(fb.ocean.from_onnx);
        EXPECT_TRUE(fb.ocean.ocean_ratio > 0.25);
        EXPECT_TRUE(petit::count_nonzero(fb.pier_mask_small.view()) > 1500);

        // 未加载的 CoastalSegmenterAI 实例同样安全回退纯 C++
        petit::CoastalSegmenterAI empty_seg;
        const petit::CoastalSceneSegment fb2 = petit::segment_coastal_scene(pier_scene.view(), &empty_seg, &m720);
        EXPECT_FALSE(fb2.from_onnx);
        EXPECT_TRUE(fb2.ocean.ocean_ratio > 0.25);

        // 单模型降级回归（coastal_seg.onnx 产出 ocean.from_onnx=true 但 med_v/med_r_over_b 未填，且无 fish_det.onnx）：
        // detect_fish_shadows 纯视觉回退必须自动补齐海面亮度中位数，确保暗夜亮青鱼分支不被静默屏蔽！
        {
            petit::Image night_sea(640, 360, 3);
            night_sea.fill_bgr(72, 34, 6); // 暗夜深海 (V=72 <= 105, H≈107)
            night_sea.fill_rect_bgr({220, 150, 18, 12}, 118, 72, 12); // 亮青鱼影 (b/g 明显抬升, H≈102, S≈230)
            petit::OceanSegmentResult night_onnx{};
            night_onnx.from_onnx = true;
            night_onnx.med_v = 0.0;
            night_onnx.med_r_over_b = 0.0;
            night_onnx.mask_small = petit::Image(320, 180, 1, 255);
            const auto night_hits = petit::detect_fish_shadows(
                night_sea.view(), m720, &night_onnx, nullptr, /*use_onnx=*/false);
            bool saw_night_cyan = false;
            for (const auto& f : night_hits) {
                if (f.branch == "night_cyan") saw_night_cyan = true;
            }
            EXPECT_TRUE(saw_night_cyan);
        }

        // 若本机存在 ORT 运行时与 repo 三大 ONNX 模型，实测端到端 from_onnx=true 与 FishDetectorOnnx 全部门控！
        const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
        const fs::path seg_model = repo_res / "model/coastal/coastal_seg.onnx";
        if (petit::OrtRuntime::instance().available() && fs::is_regular_file(seg_model)) {
            petit::CoastalAiBundle bundle;
            petit::ResourceResolver resolver(repo_res, fs::path{});
            EXPECT_TRUE(bundle.load_from_resolver(resolver, 2));
            EXPECT_TRUE(bundle.segmenter.ready());
            EXPECT_TRUE(bundle.fish.ready());
            EXPECT_TRUE(bundle.reticle.ready());

            const petit::CoastalSceneSegment ai_seg =
                petit::segment_coastal_scene(pier_scene.view(), &bundle.segmenter, &m720);
            EXPECT_TRUE(ai_seg.from_onnx);
            EXPECT_TRUE(ai_seg.ocean.from_onnx);
            EXPECT_EQ(ai_seg.ocean.mask_small.width(), 320);
            EXPECT_EQ(ai_seg.ocean.mask_small.height(), 180);
            EXPECT_EQ(ai_seg.pier_mask_small.width(), 320);
            EXPECT_EQ(ai_seg.pier_mask_small.height(), 180);
            // 顶栏 HUD 区 (y=0) 已被安全掩膜清零
            EXPECT_EQ(ai_seg.ocean.mask_small.row(0)[160], std::uint8_t{0});
            EXPECT_EQ(ai_seg.pier_mask_small.row(0)[160], std::uint8_t{0});

            // 构造确定性 1280x720 海面 + (900, 360) 鱼影，验证 FishDetectorOnnx 主路径 + pier/exclude/干沙滩门控。
            petit::Image fish_frame(1280, 720, 3);
            for (int y = 0; y < 720; ++y) {
                std::uint8_t* row = fish_frame.row(y);
                for (int x = 0; x < 1280; ++x) {
                    std::uint8_t b = 0, g = 0, r = 0;
                    if (y < 140) {
                        b = 225; g = 185; r = 135;
                    } else if (x >= 560) {
                        b = static_cast<std::uint8_t>(180 - (y - 140) / 16);
                        g = static_cast<std::uint8_t>(110 + (x - 560) / 24);
                        r = static_cast<std::uint8_t>(35 + ((x + y) & 15));
                    } else {
                        b = static_cast<std::uint8_t>(70 + (x & 31));
                        g = static_cast<std::uint8_t>(145 + (y & 15));
                        r = static_cast<std::uint8_t>(125 + ((x ^ y) & 15));
                    }
                    const double fdx = static_cast<double>(x - 900) / 32.0;
                    const double fdy = static_cast<double>(y - 360) / 14.0;
                    const bool in_tail = (x >= 926 && x <= 944 &&
                                          std::abs(static_cast<double>(y - 360)) <= 2.5 + (x - 926) * 0.55);
                    if (fdx * fdx + fdy * fdy <= 1.0 || in_tail) {
                        b = 62; g = 40; r = 18;
                    }
                    const int rdx = x - 820;
                    const int rdy = y - 400;
                    const int r2 = rdx * rdx + rdy * rdy;
                    if (r2 >= 16 * 16 && r2 <= 22 * 22) {
                        b = 240; g = 240; r = 245;
                    }
                    row[x * 3 + 0] = b; row[x * 3 + 1] = g; row[x * 3 + 2] = r;
                }
            }
            petit::OceanSegmentResult oc_right{};
            oc_right.from_onnx = true;
            oc_right.mask_small = petit::Image(320, 180, 1, 0);
            for (int y = 35; y < 180; ++y) {
                for (int x = 140; x < 320; ++x) oc_right.mask_small.row(y)[x] = 255;
            }
            oc_right.ocean_area_720 = petit::count_nonzero(oc_right.mask_small.view()) * 16;
            oc_right.ocean_ratio = static_cast<double>(oc_right.ocean_area_720) / (1280.0 * 720.0);

            const auto ai_fishes = petit::detect_fish_shadows(
                fish_frame.view(), m720, &oc_right, nullptr, true,
                std::nullopt, "all", &bundle.fish, {});
            EXPECT_TRUE(!ai_fishes.empty());
            EXPECT_TRUE(ai_fishes.front().from_onnx);
            EXPECT_NEAR(ai_fishes.front().cx, 901, 16.0);
            EXPECT_NEAR(ai_fishes.front().cy, 362, 16.0);

            // pier_mask 覆盖鱼影坐标 -> 必须剔除
            petit::Image pier_cover(320, 180, 1, 0);
            for (int y = 80; y < 102; ++y) {
                for (int x = 210; x < 240; ++x) pier_cover.row(y)[x] = 255;
            }
            const auto pier_blocked = petit::detect_fish_shadows(
                fish_frame.view(), m720, &oc_right, nullptr, true,
                std::nullopt, "all", &bundle.fish, pier_cover.view());
            EXPECT_TRUE(pier_blocked.empty());

            // exclude_xy 覆盖鱼影 -> 必须剔除
            const auto excl_blocked = petit::detect_fish_shadows(
                fish_frame.view(), m720, &oc_right, nullptr, true,
                petit::Point{901, 362}, "all", &bundle.fish, {});
            EXPECT_TRUE(excl_blocked.empty());

            // 干沙滩（无水域掩膜）-> 绝不误报鱼影
            petit::OceanSegmentResult dry_land{};
            dry_land.from_onnx = true;
            dry_land.mask_small = petit::Image(320, 180, 1, 0);
            const auto dry_blocked = petit::detect_fish_shadows(
                fish_frame.view(), m720, &dry_land, nullptr, true,
                std::nullopt, "all", &bundle.fish, {});
            EXPECT_TRUE(dry_blocked.empty());
        }
    }
}

PETIT_TEST(V3BobberShadowDimRedReticleAndZeroSunsetSandFp) {
    constexpr double kPi = 3.14159265358979323846;

    // 构造模拟游戏黄昏粉紫沙滩阴影下「暗红虚线椭圆环 + 中心暗红叉」的纯合成辅助函数。
    auto draw_dim_red_dashed_cross = [&](petit::Image& img,
                                         int cx,
                                         int cy,
                                         double rx,
                                         double ry,
                                         int half_t,
                                         std::uint8_t b,
                                         std::uint8_t g,
                                         std::uint8_t r) {
        // 18 段紧凑红虚线环（每 20° 画 14° 留 6° 间隙），贴合实机陆地不可抛红虚线比例。
        for (int a = 0; a < 360; ++a) {
            if ((a % 20) >= 14) continue;
            const double rad = static_cast<double>(a) * kPi / 180.0;
            const double ca = std::cos(rad);
            const double sa = std::sin(rad);
            for (int t = -half_t; t <= half_t; ++t) {
                const int px = static_cast<int>(std::lround(cx + (rx + t) * ca));
                const int py = static_cast<int>(std::lround(cy + (ry + t * (ry / std::max(1.0, rx))) * sa));
                if (px >= 0 && px < img.width() && py >= 0 && py < img.height()) {
                    img.set_bgr(px, py, b, g, r);
                }
            }
        }
        // 中心暗红菱形交叉准星
        const int cr = std::max(4, static_cast<int>(std::lround(rx * 0.22)));
        for (int dy = -cr; dy <= cr; ++dy) {
            for (int dx = -cr; dx <= cr; ++dx) {
                if (std::abs(dx) + std::abs(dy) <= cr &&
                    (std::abs(dx) <= std::max(2, half_t) || std::abs(dy) <= std::max(2, half_t))) {
                    const int px = cx + dx;
                    const int py = cy + dy;
                    if (px >= 0 && px < img.width() && py >= 0 && py < img.height()) {
                        img.set_bgr(px, py, b, g, r);
                    }
                }
            }
        }
    };

    petit::Image hit_tpl(24, 30, 3);
    hit_tpl.fill_bgr(190, 120, 20);
    hit_tpl.fill_rect_bgr({9, 5, 6, 20}, 248, 248, 248);
    hit_tpl.fill_rect_bgr({6, 11, 12, 8}, 252, 252, 252);

    petit::BobberDetector det;
    det.set_templates(hit_tpl, {});
    petit::CoordMapper m720(1280, 720);

    // 1. 黄昏粉紫沙滩阴影下低 S / 低 V 红虚线 + 红叉（主红掩膜 s>=120, v>=150 零命中且无 had_oversized）：
    //    必须由无条件 13x13 顶帽兜底稳定检出 BobberState::Red！
    struct ShadowRedCase {
        std::uint8_t b;
        std::uint8_t g;
        std::uint8_t r;
        int cx;
        int cy;
    };
    const ShadowRedCase cases[2] = {
        {84, 78, 138, 760, 260}, // H=176, S=111, V=138, tophat=28
        {90, 84, 136, 620, 310}, // H=176, S=97,  V=136, tophat=20（实测阴影中位 S=97, V=138）
    };
    for (const auto& tc : cases) {
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(102, 82, 128); // 黄昏粉紫阴影沙滩（prom=26, S=92, V=128）
        draw_dim_red_dashed_cross(frame, tc.cx, tc.cy, 42.0, 30.0, 2, tc.b, tc.g, tc.r);

        const auto red_direct = petit::BobberDetector::detect_red_land_ring(frame.view(), m720);
        EXPECT_TRUE(red_direct.has_value());
        EXPECT_EQ(red_direct->state, petit::BobberState::Red);
        EXPECT_NEAR(red_direct->center.x, tc.cx, 10.0);
        EXPECT_NEAR(red_direct->center.y, tc.cy, 10.0);

        const petit::BobberHit bh = det.detect(frame.view(), m720);
        EXPECT_EQ(bh.state, petit::BobberState::Red);
        EXPECT_NEAR(bh.center.x, tc.cx, 10.0);
        EXPECT_NEAR(bh.center.y, tc.cy, 10.0);
    }

    // 2. 20:9 高分屏 + safe_insets 下阴影暗红虚线+红叉同样稳定检出。
    {
        petit::CoordMapper m20x9(2780, 1264, {120, 20, 40, 24});
        const double s = m20x9.scale();
        petit::Image wide(2780, 1264, 3);
        wide.fill_bgr(102, 82, 128);
        const int cx = 1780;
        const int cy = 460;
        draw_dim_red_dashed_cross(wide, cx, cy, 42.0 * s, 30.0 * s, 3, 86, 80, 138);
        const petit::BobberHit wh = det.detect(wide.view(), m20x9);
        EXPECT_EQ(wh.state, petit::BobberState::Red);
        EXPECT_NEAR(wh.center.x, cx, 16.0);
        EXPECT_NEAR(wh.center.y, cy, 16.0);
    }

    // 3. 无圈夕阳暖红 / 粉紫渐变沙滩与非环形红杂斑严格 0 误报（无 AI 与真实 reticle_cls.onnx 双重验证）。
    petit::Image warm_sunset_sand(1280, 720, 3);
    warm_sunset_sand.fill_bgr(95, 125, 190); // 均匀暖红夕阳沙滩

    petit::Image gradient_plum_sand(1280, 720, 3);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = gradient_plum_sand.row(y);
        for (int x = 0; x < 1280; ++x) {
            const double t = static_cast<double>(x) / 1280.0;
            const int jitter = ((x * 11 + y * 17) % 7) - 3;
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(104 - 16 * t)) + jitter, 0, 255));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(80 + 48 * t)) + jitter, 0, 255));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(std::lround(126 + 68 * t)) + jitter, 0, 255));
        }
    }

    petit::Image blotch_plum_sand = gradient_plum_sand.clone();
    // 实心暗红斑块（fill 远超空心环）与细长暗红阴影条（aspect 越界）
    blotch_plum_sand.fill_rect_bgr({580, 280, 64, 48}, 82, 74, 146);
    blotch_plum_sand.fill_rect_bgr({760, 360, 120, 14}, 80, 72, 148);

    const std::array<const petit::Image*, 3> negatives = {
        &warm_sunset_sand, &gradient_plum_sand, &blotch_plum_sand};
    for (const petit::Image* neg : negatives) {
        EXPECT_FALSE(petit::BobberDetector::detect_red_land_ring(neg->view(), m720).has_value());
        EXPECT_EQ(det.detect(neg->view(), m720).state, petit::BobberState::None);
    }

    const fs::path repo_res(PETIT_REPO_RESOURCE_DIR);
    const fs::path reticle_model = repo_res / "model/coastal/reticle_cls.onnx";
    if (petit::OrtRuntime::instance().available() && fs::is_regular_file(reticle_model)) {
        petit::ReticleClassifierAI reticle_ai;
        EXPECT_TRUE(reticle_ai.load(reticle_model, 2));
        for (const petit::Image* neg : negatives) {
            EXPECT_FALSE(petit::BobberDetector::detect_red_land_ring(neg->view(), m720, &reticle_ai).has_value());
            EXPECT_EQ(det.detect(neg->view(), m720, std::nullopt, &reticle_ai).state, petit::BobberState::None);
        }
    }
}

// 亮水面波纹叠加虚线环：即使波纹抬高暗隙对比度（>32），自适应相对阈值 + 双翼背景 + 周期暗隙仍须判 Miss，
// 同时局部单侧被浪花遮挡 60° 的真鱼实线环仍稳定判 Hit。
PETIT_TEST(BobberVisionBrightRippleDashedRingRejectedAndSolidAccepted) {
    constexpr double kPi = 3.14159265358979323846;
    petit::CoordMapper m720(1280, 720);

    petit::Image hit_tpl(24, 30, 3);
    hit_tpl.fill_bgr(190, 120, 20);
    hit_tpl.fill_rect_bgr({9, 5, 6, 20}, 248, 248, 248);
    hit_tpl.fill_rect_bgr({6, 11, 12, 8}, 252, 252, 252);

    auto blit_bgr = [](petit::Image& dst, const petit::Image& src, int ox, int oy) {
        for (int y = 0; y < src.height(); ++y) {
            const int dy = oy + y;
            if (dy < 0 || dy >= dst.height()) continue;
            for (int x = 0; x < src.width(); ++x) {
                const int dx = ox + x;
                if (dx < 0 || dx >= dst.width()) continue;
                const std::uint8_t* p = src.ptr(x, y);
                dst.set_bgr(dx, dy, p[0], p[1], p[2]);
            }
        }
    };

    petit::BobberDetector det;
    det.set_templates(hit_tpl, {});

    const int cx = 640;
    const int cy = 320;

    // 1. 亮波纹覆在虚线环外圈：环内 0.72*rx 偏暗（如深水/礁石阴影），环上与环外呈亮水面反光（ct≈55 > 32），
    //    白虚线弧段更亮（ct≈145）。旧固定阈值 32 会把暗隙全判亮并误判 Hit；加固后必须精准判 Miss！
    {
        petit::Image ripple_dashed(1280, 720, 3);
        ripple_dashed.fill_bgr(175, 165, 145); // 亮反光水面（高 V、低 S）
        // 环内暗水/礁石底影（覆盖 0.72*rx 采样区，制造单侧对比度虚高）
        for (int y = cy - 40; y <= cy + 50; ++y) {
            for (int x = cx - 50; x <= cx + 50; ++x) {
                const double nx = static_cast<double>(x - cx) / 46.0;
                const double ny = static_cast<double>(y - (cy + 8)) / 30.0;
                if (nx * nx + ny * ny <= 1.0) {
                    ripple_dashed.set_bgr(x, y, 130, 85, 25);
                }
            }
        }
        blit_bgr(ripple_dashed, hit_tpl, cx - hit_tpl.width() / 2, cy - hit_tpl.height() / 2);
        for (int a = 0; a < 360; ++a) {
            if ((a / 15) % 2 == 1) continue; // 12 段白色虚线
            const double rad = static_cast<double>(a) * kPi / 180.0;
            const double ca = std::cos(rad);
            const double sa = std::sin(rad);
            for (int t = -2; t <= 2; ++t) {
                const int px = static_cast<int>(std::lround(cx + (56.0 + t) * ca));
                const int py = static_cast<int>(std::lround(cy + 8 + (36.0 + t * (36.0 / 56.0)) * sa));
                ripple_dashed.set_bgr(px, py, 252, 252, 252);
            }
        }
        const petit::BobberHit bh = det.detect(ripple_dashed.view(), m720);
        EXPECT_EQ(bh.state, petit::BobberState::Miss);
        EXPECT_TRUE(bh.ring_transitions >= 12);
    }

    // 2. 真实实线环即便单侧 60° 弧段被浪花遮断，仍保持长连续亮弧与极少暗隙 -> 稳稳判 Hit！
    {
        petit::Image partial_solid(1280, 720, 3);
        partial_solid.fill_bgr(185, 120, 22);
        blit_bgr(partial_solid, hit_tpl, cx - hit_tpl.width() / 2, cy - hit_tpl.height() / 2);
        for (int a = 0; a < 360; ++a) {
            if (a >= 30 && a < 90) continue; // 模拟单侧 60° 遮挡
            const double rad = static_cast<double>(a) * kPi / 180.0;
            const double ca = std::cos(rad);
            const double sa = std::sin(rad);
            for (int t = -2; t <= 2; ++t) {
                const int px = static_cast<int>(std::lround(cx + (56.0 + t) * ca));
                const int py = static_cast<int>(std::lround(cy + 8 + (36.0 + t * (36.0 / 56.0)) * sa));
                partial_solid.set_bgr(px, py, 250, 250, 250);
            }
        }
        const petit::BobberHit sh = det.detect(partial_solid.view(), m720);
        EXPECT_EQ(sh.state, petit::BobberState::Hit);
        EXPECT_TRUE(sh.ring_transitions <= 4);
    }
}
