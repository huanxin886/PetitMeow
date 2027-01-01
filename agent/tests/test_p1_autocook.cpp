#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/cooking_plan_runner.hpp"
#include "petit/cooking_task.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/craft_shop/cooking_skip_controller.hpp"

namespace fs = std::filesystem;

namespace {

fs::path repo_resource_dir() {
#ifdef PETIT_REPO_RESOURCE_DIR
    return fs::path(PETIT_REPO_RESOURCE_DIR);
#else
    return fs::path("resource/resource");
#endif
}

petit::ResourceResolver make_repo_resolver(bool with_1080p_overlay = false) {
    const fs::path res720 = repo_resource_dir();
    petit::ResourceResolver resolver(res720, {});
    if (with_1080p_overlay) {
        resolver.add_overlay_resource_root(res720.parent_path() / "resource_1080p");
    }
    return resolver;
}

void blit_image(petit::Image& dst, const petit::Image& src, int dst_x, int dst_y) {
    for (int y = 0; y < src.height(); ++y) {
        const int dy = dst_y + y;
        if (dy < 0 || dy >= dst.height()) continue;
        for (int x = 0; x < src.width(); ++x) {
            const int dx = dst_x + x;
            if (dx < 0 || dx >= dst.width()) continue;
            const std::uint8_t* sp = src.ptr(x, y);
            if (src.channels() == 4) {
                if (sp[3] == 0) continue;
                dst.set_bgr(dx, dy, sp[0], sp[1], sp[2]);
            } else if (src.channels() >= 3) {
                dst.set_bgr(dx, dy, sp[0], sp[1], sp[2]);
            } else if (src.channels() == 1) {
                dst.set_bgr(dx, dy, sp[0], sp[0], sp[0]);
            }
        }
    }
}

void draw_mobile_slot(petit::Image& img,
                      double cx,
                      double cy,
                      double scale,
                      const std::array<double, 3>& bg_bgr) {
    const int rad = static_cast<int>(std::ceil(44.0 * scale));
    const int icx = static_cast<int>(std::lround(cx));
    const int icy = static_cast<int>(std::lround(cy));
    const auto b = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[0]), 0L, 255L));
    const auto g = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[1]), 0L, 255L));
    const auto r = static_cast<std::uint8_t>(std::clamp(std::lround(bg_bgr[2]), 0L, 255L));
    for (int dy = -rad; dy <= rad; ++dy) {
        const int y = icy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -rad; dx <= rad; ++dx) {
            const int x = icx + dx;
            if (x < 0 || x >= img.width()) continue;
            const double dist = std::hypot(static_cast<double>(dx), static_cast<double>(dy)) / scale;
            if (dist >= 37.0 && dist <= 42.0) {
                img.set_bgr(x, y, 245, 248, 250);
            } else if (dist < 37.0) {
                img.set_bgr(x, y, b, g, r);
            }
        }
    }
}

// 合成炫彩/焕彩多色虹彩渐变槽位（粉/青/金/紫混合），用于校验硬红线绝对拒做。
void draw_radiant_slot(petit::Image& img, double cx, double cy, double scale) {
    const int rad = static_cast<int>(std::ceil(44.0 * scale));
    const int icx = static_cast<int>(std::lround(cx));
    const int icy = static_cast<int>(std::lround(cy));
    static constexpr std::array<std::array<std::uint8_t, 3>, 4> kPrismatic = {{
        {220, 120, 245}, // 粉紫
        {235, 220, 80},  // 霓虹青
        {70, 200, 240},  // 亮金
        {130, 235, 110}, // 虹绿
    }};
    for (int dy = -rad; dy <= rad; ++dy) {
        const int y = icy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -rad; dx <= rad; ++dx) {
            const int x = icx + dx;
            if (x < 0 || x >= img.width()) continue;
            const double dist = std::hypot(static_cast<double>(dx), static_cast<double>(dy)) / scale;
            if (dist >= 37.0 && dist <= 42.0) {
                img.set_bgr(x, y, 245, 248, 250);
            } else if (dist < 37.0) {
                const int idx = ((dy + rad) / std::max(1, static_cast<int>(std::lround(8.0 * scale)))) & 3;
                const auto& c = kPrismatic[static_cast<std::size_t>(idx)];
                img.set_bgr(x, y, c[0], c[1], c[2]);
            }
        }
    }
}

void draw_quantity_plus(petit::Image& img, double cx, double cy, double scale, bool enabled) {
    const int rad = static_cast<int>(std::ceil(21.0 * scale));
    const int icx = static_cast<int>(std::lround(cx));
    const int icy = static_cast<int>(std::lround(cy));
    const std::uint8_t bg_b = enabled ? 225 : 64;
    const std::uint8_t bg_g = enabled ? 232 : 66;
    const std::uint8_t bg_r = enabled ? 236 : 70;
    const std::uint8_t cross_v = enabled ? 78 : 96;
    for (int dy = -rad; dy <= rad; ++dy) {
        const int y = icy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -rad; dx <= rad; ++dx) {
            const int x = icx + dx;
            if (x < 0 || x >= img.width()) continue;
            const double rx = static_cast<double>(dx) / scale;
            const double ry = static_cast<double>(dy) / scale;
            if (std::hypot(rx, ry) > 20.0) continue;
            const bool is_cross = (std::abs(rx) <= 2.0 && std::abs(ry) <= 7.0) ||
                                  (std::abs(ry) <= 2.0 && std::abs(rx) <= 7.0);
            if (is_cross) {
                img.set_bgr(x, y, cross_v, cross_v, cross_v);
            } else {
                img.set_bgr(x, y, bg_b, bg_g, bg_r);
            }
        }
    }
}

struct LoadedCookAssets {
    petit::Image start_btn;
    petit::Image insufficient_btn;
    petit::Image explore_btn;
    petit::Image hq_title;
    petit::Image hq_cancel;
    petit::Image hq_confirm;
    petit::Image skip_icon;
    petit::Image reward_title;
    petit::Image reward_continue;
    petit::Image showcase_leaves;
    petit::MobileCookingVision vision;
};

LoadedCookAssets load_assets(bool hd_1080p = false) {
    LoadedCookAssets a{};
    const auto resolver = make_repo_resolver(hd_1080p);
    auto must_load = [&](std::string_view rel) {
        const auto p = resolver.resolve_image(rel);
        EXPECT_TRUE(p.has_value());
        auto img = petit::load_png_file(*p);
        EXPECT_TRUE(img.ok());
        return std::move(img.value);
    };
    a.start_btn = must_load("exploration/cook_start_btn.png");
    a.insufficient_btn = must_load("exploration/cook_insufficient_btn.png");
    a.explore_btn = must_load("exploration/cook_explore_btn.png");
    a.hq_title = must_load("exploration/cook_hq_title.png");
    a.hq_cancel = must_load("exploration/cook_hq_cancel.png");
    a.hq_confirm = must_load("exploration/cook_hq_confirm.png");
    a.skip_icon = must_load("exploration/cook_skip_icon.png");
    a.reward_title = must_load("exploration/cook_reward_title.png");
    a.reward_continue = must_load("exploration/cook_reward_continue.png");
    a.showcase_leaves = must_load("exploration/cook_showcase_leaves.png");

    auto loaded = a.vision.load_from_resolver(resolver);
    EXPECT_TRUE(loaded.ok());
    EXPECT_TRUE(a.vision.auto_cook_ready());
    return a;
}

petit::Image make_main_cook_frame(const LoadedCookAssets& assets,
                                  const std::array<double, 3>& slot1_bgr,
                                  const std::array<double, 3>& slot2_bgr,
                                  bool plus_enabled,
                                  bool insufficient = false,
                                  bool dimmed_start = false,
                                  bool slot1_radiant = false,
                                  bool omit_slot2 = false) {
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(46, 52, 58);

    if (insufficient) {
        blit_image(frame, assets.insufficient_btn, 1052, 632);
    } else if (dimmed_start) {
        petit::Image dim = assets.start_btn.clone();
        for (int y = 0; y < dim.height(); ++y) {
            std::uint8_t* row = dim.row(y);
            for (int x = 0; x < dim.width() * 3; ++x) {
                row[x] = static_cast<std::uint8_t>(row[x] / 2);
            }
        }
        blit_image(frame, dim, 1052, 632);
    } else {
        blit_image(frame, assets.start_btn, 1052, 632);
    }

    draw_quantity_plus(frame, 940.8, 662.1, 1.0, plus_enabled);
    if (slot1_radiant) {
        draw_radiant_slot(frame, 1194.5, 316.5, 1.0);
    } else {
        draw_mobile_slot(frame, 1194.5, 316.5, 1.0, slot1_bgr);
    }
    if (!omit_slot2) {
        draw_mobile_slot(frame, 1194.5, 423.5, 1.0, slot2_bgr);
    }
    return frame;
}

petit::Image make_hq_modal_frame(const LoadedCookAssets& assets, bool with_templates = true) {
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(26, 28, 32);
    frame.fill_rect_bgr({160, 60, 960, 87}, 61, 65, 67);      // 深棕顶栏
    frame.fill_rect_bgr({160, 147, 960, 518}, 212, 234, 236); // 米白主体
    frame.fill_rect_bgr({390, 593, 243, 59}, 42, 46, 53);     // 左侧取消胶囊
    frame.fill_rect_bgr({647, 593, 243, 59}, 42, 46, 53);     // 右侧确认胶囊
    if (with_templates) {
        blit_image(frame, assets.hq_title, 432, 98);
        blit_image(frame, assets.hq_cancel, 402, 598);
        blit_image(frame, assets.hq_confirm, 659, 598);
    }
    return frame;
}

petit::Image make_skip_frame(const LoadedCookAssets& assets) {
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(30, 34, 40);
    blit_image(frame, assets.skip_icon, 1222, 36);
    return frame;
}

petit::Image make_stage2_frame(bool with_fake_uid = false) {
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(40, 120, 200);
    if (with_fake_uid) {
        // 模拟右下角亮色 UID 水印，用于校验脱敏黑框是否彻底涂黑。
        frame.fill_rect_bgr({1010, 675, 270, 45}, 240, 242, 245);
    }
    return frame;
}

petit::Image make_reward_frame(const LoadedCookAssets& assets) {
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(24, 28, 34);
    blit_image(frame, assets.reward_title, 578, 137);
    blit_image(frame, assets.reward_continue, 582, 638);
    return frame;
}

class FakeClock final : public petit::IClock {
public:
    double t = 10.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class MockTouch final : public petit::ITouchBackend {
public:
    std::vector<petit::Point> clicks;
    std::function<void(int, int)> on_click;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class LambdaFrameSource final : public petit::IFrameSource {
public:
    explicit LambdaFrameSource(std::function<petit::Image()> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_());
    }

private:
    std::function<petit::Image()> fn_;
};

class LambdaOcrProvider final : public petit::IOcrProvider {
public:
    explicit LambdaOcrProvider(std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn_(frame, roi);
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn_;
};

petit::AutoCookTaskConfig fast_cfg() {
    petit::AutoCookTaskConfig cfg{};
    cfg.start_wait_s = 1.0;
    cfg.settle_s = 0.05;
    cfg.double_check_s = 0.02;
    cfg.poll_s = 0.02;
    cfg.stage2_poll_s = 0.01;
    cfg.post_click_timeout_s = 1.0;
    cfg.retry_after_s = 0.4;
    cfg.disabled_confirm_s = 0.10;
    cfg.hq_confirm_retry_s = 0.05;
    cfg.round_clear_timeout_s = 5.0;
    cfg.quantity_click_delay_s = 0.02;
    cfg.miracle_feast_pause_s = 0.05;
    return cfg;
}

bool near_pt(const petit::Point& pt, int x, int y, int tol = 45) {
    return std::abs(pt.x - x) <= tol && std::abs(pt.y - y) <= tol;
}

// ---- 1. 配置 JSON 解析（全量新参数 + 旧参数兼容 + 失败闭合） ----
PETIT_TEST(AutoCookConfigJsonParsingAndLegacyCompat) {
    {
        const auto def = petit::AutoCookTaskConfig::from_json("{}");
        EXPECT_EQ(def.mode, petit::CookMode::AutoCook);
        EXPECT_EQ(def.max_quality, petit::CookMaxQuality::Blue);
        EXPECT_TRUE(def.auto_max_batch);
        EXPECT_EQ(def.effective_max_rounds(), 0);
        EXPECT_EQ(def.effective_assist_max_dishes(), 20);
        EXPECT_TRUE(def.skip_animation);
        EXPECT_TRUE(def.auto_confirm);
        EXPECT_FALSE(def.auto_miracle_feast_screenshot);
        EXPECT_TRUE(def.miracle_feast_screenshot_mask_uid);
    }

    // 完整新版参数（含字符串 max_rounds 与截图配置）
    {
        const auto cfg = petit::AutoCookTaskConfig::from_json(R"({
            "mode": "auto_cook",
            "max_quality": "purple",
            "auto_max_batch": false,
            "max_rounds": 10,
            "auto_miracle_feast_screenshot": true,
            "miracle_feast_screenshot_dir": "overrides/custom_feast",
            "miracle_feast_screenshot_mask_uid": false,
            "skip_animation": true,
            "auto_confirm": true
        })");
        EXPECT_EQ(cfg.mode, petit::CookMode::AutoCook);
        EXPECT_EQ(cfg.max_quality, petit::CookMaxQuality::Purple);
        EXPECT_FALSE(cfg.auto_max_batch);
        EXPECT_EQ(cfg.effective_max_rounds(), 10);
        EXPECT_TRUE(cfg.auto_miracle_feast_screenshot);
        EXPECT_EQ(cfg.miracle_feast_screenshot_dir, std::string("overrides/custom_feast"));
        EXPECT_FALSE(cfg.miracle_feast_screenshot_mask_uid);
    }

    // 字符串 unlimited 与无效品质失败闭合回落 Blue（永不向上放宽至 Gold/Radiant）
    {
        const auto cfg = petit::AutoCookTaskConfig::from_json(R"({
            "max_quality": "radiant",
            "max_rounds": "unlimited"
        })");
        EXPECT_EQ(cfg.max_quality, petit::CookMaxQuality::Blue);
        EXPECT_EQ(cfg.effective_max_rounds(), 0);
    }

    // 仅传 max_dishes 时各字段独立生效（不做跨字段旧兼容回退）
    {
        const auto dishes_only = petit::AutoCookTaskConfig::from_json(R"({
            "max_dishes": 12,
            "skip_animation": false,
            "auto_confirm": true
        })");
        EXPECT_EQ(dishes_only.mode, petit::CookMode::AutoCook);
        EXPECT_EQ(dishes_only.effective_max_rounds(), 0);
        EXPECT_EQ(dishes_only.effective_assist_max_dishes(), 12);
        EXPECT_FALSE(dishes_only.skip_animation);
    }

    // assist.json 合并后同时包含 max_rounds=0 与 max_dishes=20：auto_cook 以 max_rounds 为准，assist_only 以 max_dishes 为准
    {
        const auto merged_auto = petit::AutoCookTaskConfig::from_json(R"({
            "mode": "auto_cook",
            "max_rounds": 0,
            "max_dishes": 20
        })");
        EXPECT_EQ(merged_auto.effective_max_rounds(), 0);

        const auto merged_assist = petit::AutoCookTaskConfig::from_json(R"({
            "mode": "assist_only",
            "max_rounds": 0,
            "max_dishes": 15
        })");
        EXPECT_EQ(merged_assist.mode, petit::CookMode::AssistOnly);
        EXPECT_EQ(merged_assist.effective_assist_max_dishes(), 15);
    }

    // 自定义烹饪轮数：支持 0（不限次数）及 1..10000 整数/数字字符串，超上限夹紧到 10000
    {
        const auto custom_zero_str = petit::AutoCookTaskConfig::from_json(R"({"max_rounds": "0"})");
        EXPECT_EQ(custom_zero_str.effective_max_rounds(), 0);
        EXPECT_TRUE(custom_zero_str.has_explicit_max_rounds);

        const auto custom_int = petit::AutoCookTaskConfig::from_json(R"({"max_rounds": 15})");
        EXPECT_EQ(custom_int.effective_max_rounds(), 15);
        EXPECT_TRUE(custom_int.has_explicit_max_rounds);

        const auto custom_str = petit::AutoCookTaskConfig::from_json(R"({"max_rounds": "750"})");
        EXPECT_EQ(custom_str.effective_max_rounds(), 750);
        EXPECT_TRUE(custom_str.has_explicit_max_rounds);

        const auto custom_max = petit::AutoCookTaskConfig::from_json(R"({"max_rounds": 10000})");
        EXPECT_EQ(custom_max.effective_max_rounds(), 10000);

        const auto custom_cap = petit::AutoCookTaskConfig::from_json(R"({"max_rounds": 15000})");
        EXPECT_EQ(custom_cap.effective_max_rounds(), 10000);
    }
}

// ---- 2. 6 张新增 720P + 1080P 模板 C++ png_loader 无损解码与尺度校验 ----
PETIT_TEST(AutoCookTemplatesLosslessDecode720And1080) {
    struct ExpectSize {
        const char* rel;
        int w720;
        int h720;
        int w1080;
        int h1080;
    };
    constexpr std::array<ExpectSize, 6> kTemplates = {{
        {"exploration/cook_start_btn.png", 180, 42, 270, 63},
        {"exploration/cook_insufficient_btn.png", 180, 42, 270, 63},
        {"exploration/cook_explore_btn.png", 180, 42, 270, 63},
        {"exploration/cook_hq_title.png", 408, 33, 612, 50},
        {"exploration/cook_hq_cancel.png", 218, 48, 327, 72},
        {"exploration/cook_hq_confirm.png", 218, 48, 327, 72},
    }};

    const auto res720 = make_repo_resolver(false);
    const auto res1080 = make_repo_resolver(true);

    for (const auto& t : kTemplates) {
        const auto p7 = res720.resolve_image(t.rel);
        EXPECT_TRUE(p7.has_value());
        EXPECT_NEAR(res720.resolve_image_scale_factor(t.rel), 1.0, 1e-6);
        const auto im7 = petit::load_png_file(*p7);
        EXPECT_TRUE(im7.ok());
        EXPECT_EQ(im7.value.width(), t.w720);
        EXPECT_EQ(im7.value.height(), t.h720);
        EXPECT_EQ(im7.value.channels(), 3);

        const auto p10 = res1080.resolve_image(t.rel);
        EXPECT_TRUE(p10.has_value());
        EXPECT_NEAR(res1080.resolve_image_scale_factor(t.rel), 720.0 / 1080.0, 1e-6);
        const auto im10 = petit::load_png_file(*p10);
        EXPECT_TRUE(im10.ok());
        EXPECT_EQ(im10.value.width(), t.w1080);
        EXPECT_EQ(im10.value.height(), t.h1080);
        EXPECT_EQ(im10.value.channels(), 3);
    }

    // 同时验证 1080P 原生尺度下按钮、+ 键、槽位与 HQ 弹窗几何映射完全正确。
    const auto a1080 = load_assets(true);
    petit::CoordMapper mapper1080(1920, 1080);
    petit::Image frame1080(1920, 1080, petit::PixelFormat::BGR24, 0);
    frame1080.fill_bgr(46, 52, 58);
    blit_image(frame1080, a1080.start_btn, 1578, 948);
    draw_quantity_plus(frame1080, 940.8 * 1.5, 662.1 * 1.5, 1.5, true);
    draw_mobile_slot(frame1080, 1194.5 * 1.5, 316.5 * 1.5, 1.5, petit::CookingDetector::kSlotSwatchNormalBgr);
    draw_mobile_slot(frame1080, 1194.5 * 1.5, 423.5 * 1.5, 1.5, petit::CookingDetector::kSlotSwatchBlueBgr);

    const auto btn = a1080.vision.detect_cook_button(frame1080.view(), mapper1080);
    EXPECT_TRUE(btn.has_value());
    EXPECT_TRUE(btn->enabled);
    const auto plus = a1080.vision.detect_quantity_plus_button(frame1080.view(), mapper1080, btn);
    EXPECT_TRUE(plus.has_value());
    EXPECT_TRUE(near_pt(plus->click_pt, 1411, 993, 8));
    const auto rep = petit::MobileCookingVision::inspect_slots(
        frame1080.view(), mapper1080, petit::CookMaxQuality::Blue);
    EXPECT_TRUE(rep.allowed);
    EXPECT_EQ(rep.slots.size(), std::size_t{2});
}

// ---- 3. 品质上限守卫（白/蓝/紫/金）与炫彩/未知硬红线拒做 ----
PETIT_TEST(AutoCookQualityGuardAndRadiantHardRedline) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);

    const auto f_normal = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchNormalBgr, petit::CookingDetector::kSlotSwatchNormalBgr, true);
    const auto f_blue = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchNormalBgr, petit::CookingDetector::kSlotSwatchBlueBgr, true);
    const auto f_purple = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchPurpleBgr, petit::CookingDetector::kSlotSwatchNormalBgr, true);
    const auto f_gold = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchGoldBgr, petit::CookingDetector::kSlotSwatchNormalBgr, true);
    const auto f_radiant = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchNormalBgr, petit::CookingDetector::kSlotSwatchNormalBgr,
        true, false, false, /*slot1_radiant=*/true);
    const auto f_unknown = make_main_cook_frame(
        assets, {85.0, 90.0, 92.0}, petit::CookingDetector::kSlotSwatchNormalBgr, true);

    // White: 仅 Normal 放行
    EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(f_normal.view(), mapper, petit::CookMaxQuality::White).allowed);
    {
        const auto r = petit::MobileCookingVision::inspect_slots(f_blue.view(), mapper, petit::CookMaxQuality::White);
        EXPECT_FALSE(r.allowed);
        EXPECT_EQ(r.blocked_reason, std::string("blue_slot"));
    }

    // Blue (默认): Normal/Blue 放行，Purple/Gold/Radiant/Unknown 阻断
    EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(f_blue.view(), mapper, petit::CookMaxQuality::Blue).allowed);
    {
        const auto r = petit::MobileCookingVision::inspect_slots(f_purple.view(), mapper, petit::CookMaxQuality::Blue);
        EXPECT_FALSE(r.allowed);
        EXPECT_EQ(r.blocked_reason, std::string("purple_slot"));
    }

    // Purple: Purple 放行，Gold/Radiant 阻断
    EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(f_purple.view(), mapper, petit::CookMaxQuality::Purple).allowed);
    {
        const auto r = petit::MobileCookingVision::inspect_slots(f_gold.view(), mapper, petit::CookMaxQuality::Purple);
        EXPECT_FALSE(r.allowed);
        EXPECT_EQ(r.blocked_reason, std::string("gold_slot"));
    }

    // Gold: Gold 放行；多色相杂色槽位不再靠颜色变化误猜 radiant_slot，仍按 unknown_slot Fail-Closed 拦截；
    // 真正的防焕彩硬红线由普适确认弹窗层权威守门（见 ShiftLeft_PurpleAndGoldMustCancelRadiantCreatureModalNeverConfirm）。
    EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(f_gold.view(), mapper, petit::CookMaxQuality::Gold).allowed);
    {
        const auto r = petit::MobileCookingVision::inspect_slots(f_radiant.view(), mapper, petit::CookMaxQuality::Gold);
        EXPECT_FALSE(r.allowed);
        EXPECT_EQ(r.blocked_reason, std::string("unknown_slot"));
        EXPECT_TRUE(!r.slots.empty() && r.slots[0].rarity != petit::MobileCookSlotRarity::Radiant);
    }
    {
        const auto r = petit::MobileCookingVision::inspect_slots(f_unknown.view(), mapper, petit::CookMaxQuality::Gold);
        EXPECT_FALSE(r.allowed);
        EXPECT_EQ(r.blocked_reason, std::string("unknown_slot"));
    }

    // 探索按钮不与开始烹饪互串，HQ 弹窗在移动端 y=98 / y=598 精确命中。
    petit::Image f_explore(1280, 720, petit::PixelFormat::BGR24, 0);
    f_explore.fill_bgr(46, 52, 58);
    blit_image(f_explore, assets.explore_btn, 1052, 632);
    EXPECT_FALSE(assets.vision.detect_cook_button(f_explore.view(), mapper).has_value());
    EXPECT_TRUE(assets.vision.detect_explore_button(f_explore.view(), mapper).has_value());

    const auto f_hq = make_hq_modal_frame(assets, true);
    const auto hq = assets.vision.detect_high_quality_warning(f_hq.view(), mapper, false);
    EXPECT_TRUE(hq.has_value());
    EXPECT_TRUE(hq->title_score >= 0.90);
    EXPECT_TRUE(hq->cancel_score >= 0.90);
    EXPECT_TRUE(hq->confirm_score >= 0.90);
    EXPECT_TRUE(near_pt(hq->cancel_pt, 511, 622, 8));
    EXPECT_TRUE(near_pt(hq->confirm_pt, 768, 622, 8));

    const auto f_hq_struct = make_hq_modal_frame(assets, false);
    EXPECT_TRUE(petit::MobileCookingVision::match_hq_modal_structure(f_hq_struct.view(), mapper));
    EXPECT_TRUE(assets.vision.detect_high_quality_warning(f_hq_struct.view(), mapper, true).has_value());
    EXPECT_FALSE(petit::MobileCookingVision::match_hq_modal_structure(f_normal.view(), mapper));
}

// ---- 4. 5 份自动拉满循环（#454）与完整多轮做菜闭环 ----
PETIT_TEST(AutoCookMaxBatchFivePortionsMultiRoundLoop) {
    const auto assets = load_assets(false);
    FakeClock clock;
    MockTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    enum class Scene { Main, Skip, Stage2, Reward };
    Scene scene = Scene::Main;
    int qty = 1;
    int start_clicks = 0;

    touch_backend.on_click = [&](int x, int y) {
        if (scene == Scene::Main) {
            if (near_pt({x, y}, 941, 662, 30)) {
                if (qty < 5) ++qty;
            } else if (near_pt({x, y}, 1142, 653, 80)) {
                ++start_clicks;
                scene = Scene::Skip;
            }
        } else if (scene == Scene::Skip && near_pt({x, y}, 1233, 46, 50)) {
            scene = Scene::Stage2;
        } else if (scene == Scene::Stage2 && near_pt({x, y}, 590, 660, 50)) {
            scene = Scene::Reward;
        } else if (scene == Scene::Reward && near_pt({x, y}, 590, 660, 50)) {
            scene = Scene::Main;
            qty = 1; // 模拟每轮结算返回主界面后份数重置为 1
        }
    };

    LambdaFrameSource frames([&]() {
        switch (scene) {
        case Scene::Main:
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchBlueBgr,
                                        /*plus_enabled=*/qty < 5);
        case Scene::Skip:
            return make_skip_frame(assets);
        case Scene::Stage2:
            return make_stage2_frame(false);
        case Scene::Reward:
            return make_reward_frame(assets);
        }
        return make_stage2_frame(false);
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto cfg = fast_cfg();
    cfg.max_rounds = 2;
    cfg.has_explicit_max_rounds = true;
    cfg.max_quality = petit::CookMaxQuality::Blue;
    cfg.auto_max_batch = true;

    const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.rounds_completed, 2);
    EXPECT_EQ(res.quantity_clicks, 8); // 每轮从 1 点 4 次拉满至 5 份，2 轮共 8 次
    EXPECT_EQ(start_clicks, 2);
    EXPECT_EQ(res.skips, 2);
    EXPECT_EQ(res.rewards, 2);
    EXPECT_EQ(res.hq_cancels, 0);
    EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
}

// ---- 5. 拉满后品质突增拦截 + 炫彩食材开火前硬阻断 ----
PETIT_TEST(AutoCookPostMaximizeSpikeAndRadiantAbort) {
    const auto assets = load_assets(false);

    // 5a: 初始 1 份为蓝色槽位，点 + 增至 2 份后槽位翻紫 -> 绝不点击开始烹饪
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        int qty = 1;
        int start_clicks = 0;

        touch_backend.on_click = [&](int x, int y) {
            if (near_pt({x, y}, 941, 662, 30)) ++qty;
            if (near_pt({x, y}, 1142, 653, 80)) ++start_clicks;
        };
        LambdaFrameSource frames([&]() {
            const auto& slot1 = (qty >= 2) ? petit::CookingDetector::kSlotSwatchPurpleBgr
                                           : petit::CookingDetector::kSlotSwatchBlueBgr;
            return make_main_cook_frame(assets, slot1, petit::CookingDetector::kSlotSwatchNormalBgr, qty < 5);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Blue;
        cfg.auto_max_batch = true;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(start_clicks, 0);
        EXPECT_EQ(res.stop_reason, std::string("purple_slot"));
    }

    // 5b: Gold 上限下，即使右侧食材槽为普通灰白底色（与真实游戏一致、无颜色变化），
    // 点击「开始烹饪」后弹出焕彩生物确认弹窗 -> 必须立即点击「取消」并报 radiant_confirm_modal（零确认、零消耗）。
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool modal_open = false;
        int cancel_clicks = 0;
        int confirm_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (!modal_open && near_pt({x, y}, 1142, 653, 80)) {
                modal_open = true;
            } else if (modal_open && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                modal_open = false;
            } else if (modal_open && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                modal_open = false;
            }
        };
        LambdaFrameSource frames([&]() {
            if (modal_open) {
                petit::Image modal = make_hq_modal_frame(assets, false);
                blit_image(modal, assets.hq_cancel, 402, 598);
                blit_image(modal, assets.hq_confirm, 659, 598);
                return modal;
            }
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (!modal_open) return {};
            return {petit::OcrHit{"本次烹饪会使用焕彩生物，是否确认？", {460, 104, 350, 20}, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Gold;
        cfg.auto_max_batch = false;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(confirm_clicks, 0);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_EQ(res.hq_confirms, 0);
        EXPECT_EQ(res.hq_cancels, 1);
        EXPECT_FALSE(modal_open);
        EXPECT_EQ(res.stop_reason, std::string("radiant_confirm_modal"));
    }
}

// ---- 6. HQ 弹窗自动点取消（Blue）与自动确认（Purple） ----
PETIT_TEST(AutoCookHqModalCancelAndConfirm) {
    const auto assets = load_assets(false);

    // 6a: Blue 档混堆弹出 HQ 弹窗 -> 自动点击 cook_hq_cancel 并停机
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        bool modal_open = false;
        int cancel_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (!modal_open && near_pt({x, y}, 1142, 653, 80)) {
                modal_open = true;
            } else if (modal_open && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                modal_open = false;
            }
        };
        LambdaFrameSource frames([&]() {
            if (modal_open) return make_hq_modal_frame(assets, true);
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchBlueBgr,
                                        false);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Blue;
        cfg.auto_max_batch = false;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.hq_cancels, 1);
        EXPECT_EQ(res.hq_confirms, 0);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_FALSE(modal_open);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("hq_warning_modal"));
    }

    // 6b: Purple 档弹出 HQ 弹窗 -> 自动点击 cook_hq_confirm 并完成本轮
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        enum class State { Main, Modal, Skip, Reward };
        State st = State::Main;
        int confirm_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (st == State::Main && near_pt({x, y}, 1142, 653, 80)) {
                st = State::Modal;
            } else if (st == State::Modal && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                st = State::Skip;
            } else if (st == State::Skip && near_pt({x, y}, 1233, 46, 50)) {
                st = State::Reward;
            } else if (st == State::Reward && near_pt({x, y}, 590, 660, 50)) {
                st = State::Main;
            }
        };
        LambdaFrameSource frames([&]() {
            switch (st) {
            case State::Main:
                return make_main_cook_frame(assets,
                                            petit::CookingDetector::kSlotSwatchPurpleBgr,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            false);
            case State::Modal: return make_hq_modal_frame(assets, true);
            case State::Skip: return make_skip_frame(assets);
            case State::Reward: return make_reward_frame(assets);
            }
            return make_stage2_frame(false);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Purple;
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.has_explicit_max_rounds = true;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.hq_confirms, 1);
        EXPECT_EQ(confirm_clicks, 1);
        EXPECT_EQ(res.hq_cancels, 0);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
    }
}

// ---- 7. #558 两帧稳定性复核（防过渡帧/暗幕误判 + 槽位行消失拦截） ----
PETIT_TEST(AutoCookTwoFrameStabilityGuard558) {
    const auto assets = load_assets(false);

    // 7a: 开火前首帧过渡未知槽位 + 开火后单帧暗幕与单帧材料不足抖动 -> 均不误停，最终完成 1 轮
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        int pre_frames = 0;
        int post_frames = 0;
        bool clicked_start = false;
        bool entered_reward = false;
        bool returned_main = false;

        touch_backend.on_click = [&](int x, int y) {
            if (!clicked_start && near_pt({x, y}, 1142, 653, 80)) {
                clicked_start = true;
            } else if (clicked_start && !entered_reward && near_pt({x, y}, 1233, 46, 50)) {
                entered_reward = true;
            } else if (entered_reward && near_pt({x, y}, 590, 660, 50)) {
                returned_main = true;
            }
        };

        LambdaFrameSource frames([&]() {
            if (returned_main) {
                return make_main_cook_frame(assets,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            false);
            }
            if (!clicked_start) {
                ++pre_frames;
                // pre_frames==1 (preflight), pre_frames==2 (主循环首帧给暗色未知槽位模拟切页未稳)
                if (pre_frames == 2) {
                    return make_main_cook_frame(assets, {80.0, 82.0, 84.0},
                                                petit::CookingDetector::kSlotSwatchNormalBgr, false);
                }
                return make_main_cook_frame(assets,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            false);
            }
            if (!entered_reward) {
                ++post_frames;
                if (post_frames == 1) {
                    // 单帧暗幕（dimmed）绝不能误判 ingredients_exhausted
                    return make_main_cook_frame(assets,
                                                petit::CookingDetector::kSlotSwatchNormalBgr,
                                                petit::CookingDetector::kSlotSwatchNormalBgr,
                                                false, /*insufficient=*/false, /*dimmed_start=*/true);
                }
                if (post_frames == 2) {
                    // 单帧过渡 insufficient 也不应立即停机（需连续 2 帧）
                    return make_main_cook_frame(assets,
                                                petit::CookingDetector::kSlotSwatchNormalBgr,
                                                petit::CookingDetector::kSlotSwatchNormalBgr,
                                                false, /*insufficient=*/true);
                }
                return make_skip_frame(assets);
            }
            return make_reward_frame(assets);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.has_explicit_max_rounds = true;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
    }

    // 7b: 第 1 帧见 2 个槽位，第 2 帧槽位 2 消失 -> expected_rows 记忆拦截，绝不放行开火
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        int cap_idx = 0;
        LambdaFrameSource frames([&]() {
            ++cap_idx;
            // cap_idx 1=preflight, 2=Layer1 frame1 (2 slots), 3+=Layer1 frame2.. (slot2 消失)
            const bool omit2 = (cap_idx >= 3);
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false, false, false, false, omit2);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = false;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_TRUE(touch_backend.clicks.empty());
        EXPECT_EQ(res.stop_reason, std::string("unknown_slot"));
    }

    // 7c: 连续 2 帧 cook_insufficient_btn 准确以 ingredients_exhausted 停机
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        LambdaFrameSource frames([&]() {
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false, /*insufficient=*/true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("ingredients_exhausted"));
    }
}

// ---- 8. 「奇迹的盛宴」截图触发、计数与 UID 黑框脱敏校验 ----
PETIT_TEST(AutoCookMiracleFeastScreenshotAndUidMask) {
    EXPECT_TRUE(petit::is_miracle_feast_text("奇迹的盛宴"));
    EXPECT_TRUE(petit::is_miracle_feast_text("奇 迹 的 盛 宴"));
    EXPECT_TRUE(petit::is_miracle_feast_text("奇　蹟　的　盛　宴"));
    EXPECT_TRUE(petit::is_miracle_feast_text("触发奇跡的盛宴！"));
    EXPECT_FALSE(petit::is_miracle_feast_text("大成功"));
    EXPECT_FALSE(petit::is_miracle_feast_text("获得物品"));

    const auto assets = load_assets(false);
    const fs::path tmp_root = fs::temp_directory_path() / "petit_test_p1_autocook_miracle";
    std::error_code ec;
    fs::remove_all(tmp_root, ec);
    fs::create_directories(tmp_root, ec);

    auto run_once = [&](bool enable_shot, bool mask_uid, const fs::path& root_dir) {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        enum class Scene { Main, Skip, Stage2, Reward };
        Scene scene = Scene::Main;
        touch_backend.on_click = [&](int x, int y) {
            if (scene == Scene::Main && near_pt({x, y}, 1142, 653, 80)) {
                scene = Scene::Skip;
            } else if (scene == Scene::Skip && near_pt({x, y}, 1233, 46, 50)) {
                scene = Scene::Stage2;
            } else if (scene == Scene::Stage2 && near_pt({x, y}, 590, 660, 50)) {
                scene = Scene::Reward;
            } else if (scene == Scene::Reward && near_pt({x, y}, 590, 660, 50)) {
                scene = Scene::Main;
            }
        };

        LambdaFrameSource frames([&]() {
            switch (scene) {
            case Scene::Main:
                return make_main_cook_frame(assets,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            false);
            case Scene::Skip: return make_skip_frame(assets);
            case Scene::Stage2: return make_stage2_frame(/*with_fake_uid=*/true);
            case Scene::Reward: return make_reward_frame(assets);
            }
            return make_stage2_frame(true);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) {
            std::vector<petit::OcrHit> hits;
            if (scene == Scene::Stage2) {
                hits.push_back({"奇 迹 的 盛 宴", {480, 120, 320, 48}, 0.98});
            }
            return hits;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.debug_root = root_dir;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.has_explicit_max_rounds = true;
        cfg.auto_miracle_feast_screenshot = enable_shot;
        cfg.miracle_feast_screenshot_mask_uid = mask_uid;
        return petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    };

    // 8a: 开启截图 + UID 遮挡（默认）
    const fs::path masked_root = tmp_root / "masked";
    const auto r_masked = run_once(true, true, masked_root);
    EXPECT_TRUE(r_masked.ok);
    EXPECT_EQ(r_masked.rounds_completed, 1);
    EXPECT_EQ(r_masked.miracle_feast_detected, 1);
    EXPECT_EQ(r_masked.miracle_feast_screenshots, 1);

    const fs::path out_dir = masked_root / "overrides" / "cooking_screenshots" / "miracle_feast";
    EXPECT_TRUE(fs::exists(out_dir));
    std::vector<fs::path> saved_pngs;
    for (const auto& entry : fs::directory_iterator(out_dir)) {
        if (entry.is_regular_file() && entry.path().extension() == ".png") {
            saved_pngs.push_back(entry.path());
        }
    }
    EXPECT_EQ(saved_pngs.size(), std::size_t{1});

    const auto decoded = petit::load_png_file(saved_pngs[0]);
    EXPECT_TRUE(decoded.ok());
    EXPECT_EQ(decoded.value.width(), 1280);
    EXPECT_EQ(decoded.value.height(), 720);
    // 校验非 UID 区域保持原画面，右下角 UID 区域 [1010..1280, 675..720] 逐像素纯黑 (0,0,0)。
    const std::uint8_t* p_non_uid = decoded.value.ptr(100, 100);
    EXPECT_EQ(p_non_uid[0], 40);
    EXPECT_EQ(p_non_uid[1], 120);
    EXPECT_EQ(p_non_uid[2], 200);
    for (int y = 675; y < 720; ++y) {
        for (int x = 1010; x < 1280; ++x) {
            const std::uint8_t* p = decoded.value.ptr(x, y);
            EXPECT_EQ(p[0], 0);
            EXPECT_EQ(p[1], 0);
            EXPECT_EQ(p[2], 0);
        }
    }

    // 8b: 关闭截图开关 -> 零截图落盘
    const fs::path off_root = tmp_root / "off";
    const auto r_off = run_once(false, true, off_root);
    EXPECT_TRUE(r_off.ok);
    EXPECT_EQ(r_off.miracle_feast_detected, 0);
    EXPECT_EQ(r_off.miracle_feast_screenshots, 0);
    EXPECT_FALSE(fs::exists(off_root / "overrides"));

    fs::remove_all(tmp_root, ec);
}

// ---- 9. assist_only 模式向后兼容 ----
PETIT_TEST(AutoCookAssistOnlyBackwardCompat) {
    const auto assets = load_assets(false);
    FakeClock clock;
    MockTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    enum class Scene { Skip, Reward, Idle };
    Scene scene = Scene::Skip;
    touch_backend.on_click = [&](int x, int y) {
        if (scene == Scene::Skip && near_pt({x, y}, 1233, 46, 50)) {
            scene = Scene::Reward;
        } else if (scene == Scene::Reward && near_pt({x, y}, 590, 660, 50)) {
            scene = Scene::Idle;
        }
    };

    LambdaFrameSource frames([&]() {
        if (scene == Scene::Skip) return make_skip_frame(assets);
        if (scene == Scene::Reward) return make_reward_frame(assets);
        return make_stage2_frame(false);
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto cfg = fast_cfg();
    cfg.mode = petit::CookMode::AssistOnly;
    cfg.max_dishes = 1;
    cfg.has_explicit_max_dishes = true;
    cfg.idle_timeout_s = 3.0;

    const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.dishes_completed, 1);
    EXPECT_EQ(res.skips, 1);
    EXPECT_EQ(res.rewards, 1);
    EXPECT_EQ(res.quantity_clicks, 0);
}

// ---- 9b. #728 回归：超过 8s 门控窗口后仍独立识别「获得物品」结算，且异常常驻界面命中硬超时 ----
PETIT_TEST(AutoCookDismissesRewardAfterEightSecondGateExpiry) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;

    const auto f_menu = make_main_cook_frame(assets,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             false);
    const auto f_cutscene = make_stage2_frame(false);
    const auto f_reward = make_reward_frame(assets);

    int frame_idx = 0;
    bool clicked_start = false;
    bool dismissed_reward = false;

    MockTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (x > 1000 && y > 600) {
            clicked_start = true;
        } else if (clicked_start) {
            dismissed_reward = true;
        }
    };
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    LambdaFrameSource frames([&]() {
        if (!clicked_start) return f_menu.clone();
        if (dismissed_reward) return f_menu.clone();
        // 模拟 Stage 1 漏检，空过场推进 > 8s 后才出现「获得物品」结算页。
        ++frame_idx;
        if (frame_idx <= 10) {
            clock.sleep_s(1.0);
            return f_cutscene.clone();
        }
        return f_reward.clone();
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto cfg = fast_cfg();
    cfg.auto_max_batch = false;
    cfg.max_rounds = 1;
    cfg.has_explicit_max_rounds = true;
    cfg.poll_s = 0.05;
    cfg.round_clear_timeout_s = 22.0;

    const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.rounds_completed, 1);
    EXPECT_EQ(res.rewards, 1);
    EXPECT_EQ(res.skips, 0);
    EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
}

PETIT_TEST(AutoCookHitsHardDeadlineOnUnclosableRewardScreen) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;

    const auto f_menu = make_main_cook_frame(assets,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             false);
    const auto f_reward = make_reward_frame(assets);

    bool clicked_start = false;
    MockTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (x > 1000 && y > 600) {
            clicked_start = true;
        }
    };
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    LambdaFrameSource frames([&]() {
        if (!clicked_start) return f_menu.clone();
        clock.sleep_s(1.0);
        return f_reward.clone();
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto cfg = fast_cfg();
    cfg.auto_max_batch = false;
    cfg.max_rounds = 1;
    cfg.has_explicit_max_rounds = true;
    cfg.poll_s = 0.05;
    cfg.post_click_timeout_s = 4.0;
    cfg.round_clear_timeout_s = 6.0;

    const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.rounds_completed, 0);
    EXPECT_EQ(res.stop_reason, std::string("round_timeout"));
    EXPECT_TRUE(res.rewards > 0);
}

// ---- 9c. 回归：「获得物品」半透明暗幕穿透命中按钮，或动画切结算闪现底层帧时不得误报 cooking_ui_closed ----
PETIT_TEST(AutoCookDoesNotExitEarlyOnDimmedButtonBehindRewardOverlay) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;

    const auto f_menu = make_main_cook_frame(assets,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             false);
    const auto f_cutscene = make_stage2_frame(false);
    const auto f_reward = make_reward_frame(assets);

    // 构造「半透明获得物品遮罩下仍隐约透出暗化开始烹饪按钮」的真实过渡帧：
    // 将 f_menu 暗化 45% 后叠加 f_reward 的顶部标题与底部提示区域。
    petit::Image f_reward_translucent = f_menu.clone();
    for (int y = 0; y < f_reward_translucent.height(); ++y) {
        for (int x = 0; x < f_reward_translucent.width(); ++x) {
            std::uint8_t* p = f_reward_translucent.ptr(x, y);
            p[0] = static_cast<std::uint8_t>(p[0] * 45 / 100);
            p[1] = static_cast<std::uint8_t>(p[1] * 45 / 100);
            p[2] = static_cast<std::uint8_t>(p[2] * 45 / 100);
        }
    }
    // 拷贝顶部「获得物品」标题区与底部「点击屏幕继续」提示区
    for (int y = 120; y < 225; ++y) {
        for (int x = 520; x < 760; ++x) {
            const std::uint8_t* src = f_reward.ptr(x, y);
            std::uint8_t* dst = f_reward_translucent.ptr(x, y);
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
        }
    }
    for (int y = 610; y < 710; ++y) {
        for (int x = 510; x < 770; ++x) {
            const std::uint8_t* src = f_reward.ptr(x, y);
            std::uint8_t* dst = f_reward_translucent.ptr(x, y);
            dst[0] = src[0];
            dst[1] = src[1];
            dst[2] = src[2];
        }
    }

    int round_step = 0;
    int started_rounds = 0;
    bool in_round = false;
    bool reward_dismissed = false;

    MockTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (x > 1000 && y > 600) {
            ++started_rounds;
            in_round = true;
            reward_dismissed = false;
            round_step = 0;
        } else if (in_round) {
            reward_dismissed = true;
        }
    };
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    LambdaFrameSource frames([&]() {
        if (!in_round) return f_menu.clone();
        if (reward_dismissed) {
            in_round = false;
            return f_menu.clone();
        }
        ++round_step;
        if (round_step == 1) return f_cutscene.clone();
        // 第 2 帧起处于半透明「获得物品」结算页（底层暗化按钮仍可穿透匹配）
        return f_reward_translucent.clone();
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto cfg = fast_cfg();
    cfg.auto_max_batch = false;
    cfg.max_rounds = 2;
    cfg.has_explicit_max_rounds = true;
    cfg.poll_s = 0.05;

    const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.rounds_completed, 2);
    EXPECT_EQ(started_rounds, 2);
    EXPECT_TRUE(res.rewards >= 2);
    EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
}

PETIT_TEST(AutoCookSelfHealsResidualRewardOverlayAtNextRoundStart) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;

    const auto f_menu = make_main_cook_frame(assets,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             petit::CookingDetector::kSlotSwatchNormalBgr,
                                             false);
    const auto f_cutscene = make_stage2_frame(false);
    const auto f_reward = make_reward_frame(assets);

    int started_rounds = 0;
    int stage_step = 0;
    bool in_round = false;
    bool residual_reward_pending = false;

    MockTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (x > 1000 && y > 600) {
            ++started_rounds;
            in_round = true;
            stage_step = 0;
        } else if (residual_reward_pending) {
            residual_reward_pending = false;
        }
    };
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    LambdaFrameSource frames([&]() {
        if (residual_reward_pending) return f_reward.clone();
        if (!in_round) return f_menu.clone();
        ++stage_step;
        if (stage_step == 1) return f_cutscene.clone();
        // 模拟第 1 轮返回主界面后，延迟半拍弹出的残留「获得物品」覆盖在第 2 轮开头
        in_round = false;
        if (started_rounds == 1) {
            residual_reward_pending = true;
        }
        return f_menu.clone();
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    auto cfg = fast_cfg();
    cfg.auto_max_batch = false;
    cfg.max_rounds = 2;
    cfg.has_explicit_max_rounds = true;
    cfg.poll_s = 0.05;

    const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.rounds_completed, 2);
    EXPECT_EQ(started_rounds, 2);
    EXPECT_TRUE(res.rewards >= 1);
    EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
}

// ---- 10. 可选实机采图回放回归（仅当环境变量 PETIT_COOK_CAPTURE_DIR 指向本地采图目录时执行） ----
PETIT_TEST(AutoCookRealMobileCaptureReplayOptional) {
    const char* raw_dir = std::getenv("PETIT_COOK_CAPTURE_DIR");
    if (raw_dir == nullptr || raw_dir[0] == '\0') {
        return;
    }
    const fs::path cap_dir(raw_dir);
    if (!fs::is_directory(cap_dir)) {
        return;
    }

    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);
    auto load_frame = [&](const char* name) {
        const auto loaded = petit::load_png_file(cap_dir / name);
        EXPECT_TRUE(loaded.ok());
        return std::move(loaded.value);
    };

    // 1A ready / qty1 / plus: 正常可点开始烹饪，qty1 & plus 检出启用态「+」键，recipe_2 禁用态不检出
    {
        const auto f_ready = load_frame("cook_1A_ready.png");
        const auto btn = assets.vision.detect_cook_button(f_ready.view(), mapper);
        EXPECT_TRUE(btn.has_value());
        EXPECT_TRUE(btn->enabled);
        const auto slots = petit::MobileCookingVision::inspect_slots(
            f_ready.view(), mapper, petit::CookMaxQuality::White);
        EXPECT_TRUE(slots.allowed);
        EXPECT_EQ(slots.slots.size(), std::size_t{2});
    }
    {
        const auto f_qty1 = load_frame("cook_1A_qty1.png");
        const auto btn = assets.vision.detect_cook_button(f_qty1.view(), mapper);
        EXPECT_TRUE(btn.has_value());
        EXPECT_TRUE(btn->enabled);
        const auto plus = assets.vision.detect_quantity_plus_button(f_qty1.view(), mapper, btn);
        EXPECT_TRUE(plus.has_value());
        EXPECT_TRUE(near_pt(plus->click_pt, 941, 662, 6));
    }
    {
        const auto f_max = load_frame("cook_recipe_2.png");
        const auto btn = assets.vision.detect_cook_button(f_max.view(), mapper);
        EXPECT_TRUE(btn.has_value());
        EXPECT_FALSE(assets.vision.detect_quantity_plus_button(f_max.view(), mapper, btn).has_value());
    }
    // 蓝色 / 紫色 / 金色真实食材槽
    {
        const auto f_blue = load_frame("cook_recipe_1.png");
        EXPECT_FALSE(petit::MobileCookingVision::inspect_slots(
                         f_blue.view(), mapper, petit::CookMaxQuality::White)
                         .allowed);
        EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(
                        f_blue.view(), mapper, petit::CookMaxQuality::Blue)
                        .allowed);
    }
    {
        const auto f_purple = load_frame("cook_1C_hq_slot_purple.png");
        const auto r_blue = petit::MobileCookingVision::inspect_slots(
            f_purple.view(), mapper, petit::CookMaxQuality::Blue);
        EXPECT_FALSE(r_blue.allowed);
        EXPECT_EQ(r_blue.blocked_reason, std::string("purple_slot"));
        EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(
                        f_purple.view(), mapper, petit::CookMaxQuality::Purple)
                        .allowed);
    }
    {
        const auto f_gold = load_frame("cook_1C_hq_slot_gold.png");
        const auto r_purple = petit::MobileCookingVision::inspect_slots(
            f_gold.view(), mapper, petit::CookMaxQuality::Purple);
        EXPECT_FALSE(r_purple.allowed);
        EXPECT_EQ(r_purple.blocked_reason, std::string("gold_slot"));
        EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(
                        f_gold.view(), mapper, petit::CookMaxQuality::Gold)
                        .allowed);
    }
    // 1B 食材不足、1X 探索菜肴、1C 高品质弹窗、1D 跳过、1F 领奖
    {
        const auto f_ins = load_frame("cook_1B_insufficient.png");
        const auto btn = assets.vision.detect_cook_button(f_ins.view(), mapper);
        EXPECT_TRUE(btn.has_value());
        EXPECT_FALSE(btn->enabled);
        EXPECT_EQ(btn->kind, petit::CookButtonKind::Insufficient);
        EXPECT_FALSE(btn->dimmed());
    }
    {
        const auto f_exp = load_frame("cook_1X_explore.png");
        EXPECT_FALSE(assets.vision.detect_cook_button(f_exp.view(), mapper).has_value());
        EXPECT_TRUE(assets.vision.detect_explore_button(f_exp.view(), mapper).has_value());
    }
    {
        const auto f_hq = load_frame("cook_1C_hq_modal.png");
        const auto hq = assets.vision.detect_high_quality_warning(f_hq.view(), mapper, false);
        EXPECT_TRUE(hq.has_value());
        EXPECT_TRUE(hq->structural_match);
        EXPECT_TRUE(near_pt(hq->cancel_pt, 511, 622, 8));
        EXPECT_TRUE(near_pt(hq->confirm_pt, 768, 622, 8));
    }
    {
        const auto f_skip = load_frame("cook_1D_skip.png");
        EXPECT_TRUE(assets.vision.detect_skip(f_skip.view(), mapper).has_value());
    }
    {
        const auto f_rew = load_frame("cook_1F_reward.png");
        EXPECT_TRUE(assets.vision.detect_reward(f_rew.view(), mapper).has_value());
    }
}

PETIT_TEST(EnglishTemplatesAndForkResultTitle) {
    const auto resolver = make_repo_resolver(false);
    auto must_load = [&](std::string_view rel) {
        const auto p = resolver.resolve_image(rel);
        EXPECT_TRUE(p.has_value());
        auto img = petit::load_png_file(*p);
        EXPECT_TRUE(img.ok());
        return std::move(img.value);
    };

    petit::MobileCookingVision vision;
    EXPECT_TRUE(vision.load_from_resolver(resolver).ok());
    petit::CoordMapper mapper(1280, 720);

    // 英文开始烹饪 / 食材不足 / 探索菜肴按钮
    {
        const auto start_en = must_load("exploration/cook_start_btn_en.png");
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(46, 52, 58);
        blit_image(frame, start_en, 1052, 632);
        const auto btn = vision.detect_cook_button(frame.view(), mapper);
        EXPECT_TRUE(btn.has_value());
        EXPECT_EQ(btn->kind, petit::CookButtonKind::Start);
        EXPECT_TRUE(btn->enabled);
    }
    {
        const auto ins_en = must_load("exploration/cook_insufficient_btn_en.png");
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(46, 52, 58);
        blit_image(frame, ins_en, 1052, 632);
        const auto btn = vision.detect_cook_button(frame.view(), mapper);
        EXPECT_TRUE(btn.has_value());
        EXPECT_EQ(btn->kind, petit::CookButtonKind::Insufficient);
        EXPECT_FALSE(btn->enabled);
    }
    {
        const auto exp_en = must_load("exploration/cook_explore_btn_en.png");
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(46, 52, 58);
        blit_image(frame, exp_en, 1052, 632);
        EXPECT_TRUE(vision.detect_explore_button(frame.view(), mapper).has_value());
    }

    // 英文奖励标题与点击继续
    {
        const auto rw_title_en = must_load("exploration/cook_reward_title_en.png");
        const auto rw_cont_en = must_load("exploration/cook_reward_continue_en.png");
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(36, 40, 46);
        blit_image(frame, rw_title_en, 540, 145);
        blit_image(frame, rw_cont_en, 550, 645);
        EXPECT_TRUE(vision.detect_reward_title(frame.view(), mapper).has_value());
        EXPECT_TRUE(vision.detect_reward(frame.view(), mapper).has_value());
    }

    // 奇迹盛宴叉勺图标 / 英文标题 / 完美烹饪标题判定（位于左上角 kResultTitleRoi720）
    {
        const auto fork = must_load("exploration/cook_miracle_fork.png");
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(30, 34, 42);
        blit_image(frame, fork, 40, 24);
        EXPECT_EQ(vision.detect_result_title(frame.view(), mapper),
                  petit::CookResultTitleKind::MiracleFeast);
    }
    {
        const auto miracle_en = must_load("exploration/cook_miracle_feast_en.png");
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(30, 34, 42);
        blit_image(frame, miracle_en, 40, 24);
        EXPECT_EQ(vision.detect_result_title(frame.view(), mapper),
                  petit::CookResultTitleKind::MiracleFeast);
    }
    {
        const auto perfect_en = must_load("exploration/cook_perfect_en.png");
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(30, 34, 42);
        blit_image(frame, perfect_en, 40, 24);
        EXPECT_EQ(vision.detect_result_title(frame.view(), mapper),
                  petit::CookResultTitleKind::Perfect);
    }
}

PETIT_TEST(MiracleFeastAndBackpackFullTextMatching) {
    EXPECT_TRUE(petit::is_miracle_feast_text("奇迹的盛宴"));
    EXPECT_TRUE(petit::is_miracle_feast_text("奇蹟的盛宴"));
    EXPECT_TRUE(petit::is_miracle_feast_text("Miracle Feast!"));
    EXPECT_TRUE(petit::is_miracle_feast_text("miraclefeast"));
    EXPECT_FALSE(petit::is_miracle_feast_text("Perfect Cooking"));

    EXPECT_TRUE(petit::is_cook_backpack_full_text("背包已满，无法继续烹饪"));
    EXPECT_TRUE(petit::is_cook_backpack_full_text("请先清理背包"));
    EXPECT_TRUE(petit::is_cook_backpack_full_text("Backpack is full"));
    EXPECT_TRUE(petit::is_cook_backpack_full_text("Inventory full!"));
    EXPECT_TRUE(petit::is_cook_backpack_full_text("Inventory is full"));
    EXPECT_FALSE(petit::is_cook_backpack_full_text("点击空白处继续"));
}

// ---- Unit 11 (#933/#812/#822/#968) 回归测试 ----
PETIT_TEST(Unit11RecipeAliasCustomRoundsAndSelectFailClosed) {
    EXPECT_EQ(petit::resolve_cooking_recipe_name("鱼汤"), "时鱼汤");
    EXPECT_EQ(petit::resolve_cooking_recipe_name("fish soup"), "时鱼汤");
    EXPECT_EQ(petit::resolve_cooking_recipe_name("fish_soup"), "时鱼汤");
    EXPECT_EQ(petit::resolve_cooking_recipe_name("肉饼蒸蛋"), "肉饼蒸蛋");

    {
        const auto cfg = petit::AutoCookTaskConfig::from_json(
            R"({"use_custom_rounds": true, "custom_rounds": 7, "max_rounds": 50, "recipe": "fish soup"})");
        EXPECT_TRUE(cfg.use_custom_rounds);
        EXPECT_EQ(cfg.custom_rounds, 7);
        EXPECT_EQ(cfg.effective_max_rounds(), 7);
        EXPECT_EQ(cfg.recipe, "时鱼汤");
        EXPECT_NEAR(cfg.skip_cooldown_s, 1.2, 1e-6);
        EXPECT_NEAR(cfg.stage2_cooldown_s, 1.2, 1e-6);
        EXPECT_NEAR(cfg.reward_cooldown_s, 0.8, 1e-6);
        EXPECT_NEAR(cfg.reward_fade_hold_s, 0.70, 1e-6);
    }
    {
        const auto cfg = petit::AutoCookTaskConfig::from_json(
            R"({"use_custom_rounds": false, "custom_rounds": 7, "max_rounds": 12})");
        EXPECT_FALSE(cfg.use_custom_rounds);
        EXPECT_EQ(cfg.effective_max_rounds(), 12);
    }

    // select_cooking_recipe：已选中时直接返回 already_selected
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        petit::CoordMapper mapper(1280, 720);
        LambdaFrameSource frames([]() {
            petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
            img.fill_bgr(40, 44, 48);
            return img;
        });
        LambdaOcrProvider ocr([](const petit::ImageView&, const petit::Rect&) {
            petit::OcrHit h{};
            h.text = "肉饼蒸蛋";
            h.score = 0.96;
            h.box = {900, 140, 160, 40};
            return std::vector<petit::OcrHit>{h};
        });
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        const auto sel = petit::select_cooking_recipe(ctx, "肉饼蒸蛋", 2);
        EXPECT_TRUE(sel.ok);
        EXPECT_EQ(sel.stop_reason, "already_selected");
        EXPECT_EQ(sel.resolved_name, "肉饼蒸蛋");
    }

    // select_cooking_recipe：遇「待掌握」必须 fail-closed
    {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        petit::CoordMapper mapper(1280, 720);
        LambdaFrameSource frames([]() {
            petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
            img.fill_bgr(40, 44, 48);
            return img;
        });
        LambdaOcrProvider ocr([](const petit::ImageView&, const petit::Rect&) {
            petit::OcrHit h{};
            h.text = "肉饼蒸蛋 待掌握";
            h.score = 0.95;
            h.box = {880, 140, 220, 40};
            return std::vector<petit::OcrHit>{h};
        });
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        const auto sel = petit::select_cooking_recipe(ctx, "肉饼蒸蛋", 2);
        EXPECT_FALSE(sel.ok);
        EXPECT_EQ(sel.stop_reason, "recipe_unmastered");
    }
}

PETIT_TEST(Unit11DimmedCatalogCardsPadlocksAndQualitySkipHint) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(20, 24, 28);

    // 1) 在第 1 列 (x=99, y=220) 绘制等级锁金色色块 BGR(66, 105, 136)（宽 18px、高 21px）
    for (int y = 210; y <= 230; ++y) {
        for (int x = 90; x <= 107; ++x) {
            frame.set_bgr(x, y, 66, 105, 136);
        }
    }
    const auto padlocks = petit::MobileCookingVision::detect_locked_padlocks(frame.view(), mapper);
    EXPECT_TRUE(!padlocks.empty());

    // 2) 绘制一张灰暗已掌握卡片（列 2，x=[170,289], y=[170,311]，宽 120px、高 142px，四边描边 BGR(148,158,161)）
    for (int y = 170; y <= 311; ++y) {
        for (int x = 170; x <= 289; ++x) {
            const bool on_edge = (x < 176 || x > 283 || y < 176 || y > 305);
            if (on_edge) {
                frame.set_bgr(x, y, 148, 158, 161);
            } else {
                frame.set_bgr(x, y, 132, 142, 145);
            }
        }
    }
    const auto without_dimmed =
        petit::MobileCookingVision::detect_catalog_cards(frame.view(), mapper, false);
    const auto with_dimmed =
        petit::MobileCookingVision::detect_catalog_cards(frame.view(), mapper, true);
    EXPECT_TRUE(with_dimmed.size() >= without_dimmed.size());
    bool found_dimmed = false;
    for (const auto& c : with_dimmed) {
        if (c.dimmed) found_dimmed = true;
    }
    EXPECT_TRUE(found_dimmed);

    // 3) 品质跳过原因文案细化校验
    const std::string r_toggle_off = petit::format_recipe_quality_skip_reason(
        petit::MobileCookSlotRarity::Purple, petit::CookMaxQuality::Blue, false);
    const std::string r_toggle_on = petit::format_recipe_quality_skip_reason(
        petit::MobileCookSlotRarity::Purple, petit::CookMaxQuality::Blue, true);
    const std::string r_radiant = petit::format_recipe_quality_skip_reason(
        petit::MobileCookSlotRarity::Radiant, petit::CookMaxQuality::Gold, true);
    EXPECT_TRUE(r_toggle_off.find("开关") != std::string::npos || r_toggle_off.find("未开启") != std::string::npos);
    EXPECT_TRUE(r_toggle_on.find("上限") != std::string::npos || r_toggle_on.find("品质") != std::string::npos);
    EXPECT_TRUE(r_radiant.find("炫彩") != std::string::npos || r_radiant.find("焕彩") != std::string::npos);
}

PETIT_TEST(UltrawideQuantityPlusDesquashDetection1311) {
    // 1) 超宽屏横向压缩帧（h_scale = 0.55）：白色圆盘与「+」十字在横向压缩为椭圆，
    //    默认 horizontal_scale=1.0 会因 aspect < 0.65 漏检，传入 horizontal_scale=0.55 反拉伸后精确还原坐标。
    const double h_scale = 0.55;
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
    frame.fill_bgr(45, 55, 60);

    petit::CookStartButtonHit btn{};
    btn.box = {1052, 624, 160, 58};
    btn.click_pt = {1132, 653};
    btn.enabled = true;

    const int expected_cx = static_cast<int>(std::lround(btn.box.x - petit::MobileCookingVision::kQuantityPlusRelDx720 * h_scale));
    const int expected_cy = static_cast<int>(std::lround(btn.click_pt.y + petit::MobileCookingVision::kQuantityPlusRelDy720));

    // 在压缩后的原始帧上绘制被横向压缩 0.55x 的白色圆盘 + 深色「+」十字。
    for (int dy = -16; dy <= 16; ++dy) {
        for (int dx = -16; dx <= 16; ++dx) {
            const double ux = static_cast<double>(dx) / h_scale;
            const double uy = static_cast<double>(dy);
            if (std::hypot(ux, uy) <= 15.0) {
                const bool is_cross = (std::abs(ux) <= 2.2 && std::abs(uy) <= 6.5) ||
                                      (std::abs(uy) <= 2.2 && std::abs(ux) <= 6.5);
                const int px = expected_cx + dx;
                const int py = expected_cy + dy;
                if (px >= 0 && px < frame.width() && py >= 0 && py < frame.height()) {
                    std::uint8_t* p = frame.ptr(px, py);
                    if (is_cross) {
                        p[0] = 60; p[1] = 65; p[2] = 75;
                    } else {
                        p[0] = 242; p[1] = 244; p[2] = 248;
                    }
                }
            }
        }
    }

    petit::CoordMapper mapper(1280, 720);
    petit::MobileCookingVision vision;
    // 未传 horizontal_scale 时，椭圆宽高比 ~0.55 < 0.65，应漏检。
    EXPECT_FALSE(vision.detect_quantity_plus_button(frame.view(), mapper, btn, 1.0).has_value());
    // 传入 horizontal_scale=0.55 反拉伸后，应准确检出并映射回压缩帧质心。
    const auto hit = vision.detect_quantity_plus_button(frame.view(), mapper, btn, h_scale);
    EXPECT_TRUE(hit.has_value());
    EXPECT_TRUE(near_pt(hit->click_pt, expected_cx, expected_cy, 3));
}

PETIT_TEST(AutoCookNoSlotsFadeRecoveryOffsetBandAndFailureStatus) {
    const auto assets = load_assets();
    petit::CoordMapper mapper(1280, 720);

    // 1. 受控安全带 [-95..-79]：右侧槽位向左偏移 6px（right_dx = -93.0，cx = 1187）仍稳定检出 2 槽且不误判品质。
    {
        petit::Image shifted(1280, 720, petit::PixelFormat::BGR24, 0);
        shifted.fill_bgr(46, 52, 58);
        draw_mobile_slot(shifted, 1187.0, 316.5, 1.0, petit::CookingDetector::kSlotSwatchNormalBgr);
        draw_mobile_slot(shifted, 1187.0, 423.5, 1.0, petit::CookingDetector::kSlotSwatchNormalBgr);
        const auto rep = petit::MobileCookingVision::inspect_slots(
            shifted.view(), mapper, petit::CookMaxQuality::White);
        EXPECT_TRUE(rep.allowed);
        EXPECT_EQ(rep.slots.size(), std::size_t{2});
        EXPECT_TRUE(rep.best_probe_rim_ratio >= 0.90);
        EXPECT_TRUE(rep.p0_pass_count > 0);
    }

    // 2. 过渡期淡入恢复：前 4 帧（超出旧 280ms 2 次上限）无槽位，第 5 帧槽位出现后能成功完成 1 轮烹饪。
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        petit::Image no_slot_frame(1280, 720, petit::PixelFormat::BGR24, 0);
        no_slot_frame.fill_bgr(46, 52, 58);
        blit_image(no_slot_frame, assets.start_btn, 1052, 632);

        const petit::Image ready_frame = make_main_cook_frame(
            assets,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            /*plus_enabled=*/false);
        const petit::Image reward_frame = make_reward_frame(assets);

        int cap_idx = 0;
        LambdaFrameSource frames([&]() {
            ++cap_idx;
            // cap 1: preflight 命中 start_btn
            // cap 2..5: round1 Layer1 前 4 帧槽位尚未淡入
            // cap 6..7: round1 Layer1 槽位淡入完成并通过 2 帧稳定复核 -> 点击开始烹饪
            // cap 8: 离主界面进入结算
            // cap 9+: 返回主界面完成第 1 轮
            if (cap_idx <= 5) return no_slot_frame.clone();
            if (cap_idx <= 7) return ready_frame.clone();
            if (cap_idx == 8) return reward_frame.clone();
            return ready_frame.clone();
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
    }

    // 3. 持续缺失槽位（no_slots）：必须返回 ok == false（触发 save_on_error 留图）并在消息中携带结构化诊断字段。
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

        petit::Image no_slot_frame(1280, 720, petit::PixelFormat::BGR24, 0);
        no_slot_frame.fill_bgr(46, 52, 58);
        blit_image(no_slot_frame, assets.start_btn, 1052, 632);

        LambdaFrameSource frames([&]() { return no_slot_frame.clone(); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = false;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("no_slots"));
        EXPECT_TRUE(touch_backend.clicks.empty());
        EXPECT_TRUE(res.message.find("frame=1280x720") != std::string::npos);
        EXPECT_TRUE(res.message.find("ref_bgr=(46,52,58)") != std::string::npos);
    }

    // 4. 通过公共入口验证：preflight 经历结算遮罩过渡后返回主界面前自动等待 settle_s，稳态直入则零额外等待。
    {
        const petit::Image reward_frame = make_reward_frame(assets);
        const petit::Image insuff_frame = make_main_cook_frame(
            assets,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            /*plus_enabled=*/false,
            /*insufficient=*/true);

        // 4a: 稳态直入（第 1 帧即为非暗幕按钮，随后立即以 ingredients_exhausted 停机，不触发 preflight settle_s）
        double elapsed_steady = 0.0;
        {
            FakeClock clock;
            MockTouch touch_backend;
            petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
            LambdaFrameSource frames([&]() { return insuff_frame.clone(); });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            auto cfg = fast_cfg();
            cfg.settle_s = 0.50;
            cfg.reward_fade_hold_s = 0.0;
            cfg.double_check_s = 0.0;
            const double t0 = clock.now_s();
            const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
            elapsed_steady = clock.now_s() - t0;
            EXPECT_TRUE(res.ok);
            EXPECT_EQ(res.stop_reason, std::string("ingredients_exhausted"));
            EXPECT_TRUE(elapsed_steady < 0.20);
        }

        // 4b: 经历结算遮罩过渡后返回主界面，preflight 必须额外补齐 settle_s(0.50s) 稳定等待
        {
            FakeClock clock;
            MockTouch touch_backend;
            petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
            int cap_idx = 0;
            LambdaFrameSource frames([&]() {
                ++cap_idx;
                return (cap_idx == 1) ? reward_frame.clone() : insuff_frame.clone();
            });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            auto cfg = fast_cfg();
            cfg.settle_s = 0.50;
            cfg.reward_fade_hold_s = 0.0;
            cfg.double_check_s = 0.0;
            const double t0 = clock.now_s();
            const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
            const double elapsed_transition = clock.now_s() - t0;
            EXPECT_TRUE(res.ok);
            EXPECT_EQ(res.stop_reason, std::string("ingredients_exhausted"));
            EXPECT_TRUE(elapsed_transition >= elapsed_steady + 0.50);
        }
    }
}

PETIT_TEST(AutoCookQuantityBubbleYellowBrownAndMissingReadNoRepeatPr1687) {
    const auto assets720 = load_assets(false);
    const auto assets1080 = load_assets(true);

    struct FixedOcr final : public petit::IOcrProvider {
        explicit FixedOcr(std::string t) : text(std::move(t)) {}
        std::string text;
        int calls = 0;
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            ++calls;
            return {petit::OcrHit{text, roi, 0.98}};
        }
    };

    // 1. 720p 与 1080p 原生比例：滑块 2 份处的亮黄气泡紧邻黄棕色背景 (100,151,194)，
    // 高饱和优先筛选必须干净分离气泡并读出 2，不被黄棕背景粘连成超宽 (>90px) 连通域。
    for (bool is_1080 : {false, true}) {
        const auto& a = is_1080 ? assets1080 : assets720;
        const double sc = is_1080 ? 1.5 : 1.0;
        const int fw = is_1080 ? 1920 : 1280;
        const int fh = is_1080 ? 1080 : 720;
        petit::CoordMapper mapper(fw, fh);
        petit::Image frame(fw, fh, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(46, 52, 58);
        blit_image(frame, a.start_btn, static_cast<int>(std::lround(1052.0 * sc)),
                   static_cast<int>(std::lround(632.0 * sc)));
        // 紧贴气泡左侧铺大片黄棕干扰背景 (100, 151, 194)：HSV 约 H=18, S=123, V=194（过低档、被高档排除）。
        frame.fill_rect_bgr(
            petit::Rect{static_cast<int>(std::lround(740.0 * sc)),
                        static_cast<int>(std::lround(616.0 * sc)),
                        static_cast<int>(std::lround(72.0 * sc)),
                        static_cast<int>(std::lround(24.0 * sc))},
            100, 151, 194);
        // 气泡本体紧邻黄棕背景右侧 (812..846)，总拼接宽度 106 > 90，若未优先用高档必漏读。
        frame.fill_rect_bgr(
            petit::Rect{static_cast<int>(std::lround(812.0 * sc)),
                        static_cast<int>(std::lround(616.0 * sc)),
                        static_cast<int>(std::lround(34.0 * sc)),
                        static_cast<int>(std::lround(24.0 * sc))},
            40, 225, 250);

        const auto btn = a.vision.detect_cook_button(frame.view(), mapper);
        EXPECT_TRUE(btn.has_value() && btn->enabled);
        const auto bubble = a.vision.detect_quantity_bubble(frame.view(), mapper, btn);
        EXPECT_TRUE(bubble.has_value());
        EXPECT_TRUE(bubble->readable);
        EXPECT_TRUE(bubble->width_720 <= petit::MobileCookingVision::kCountBubbleMaxWidth720);
        EXPECT_TRUE(bubble->area_720 >= petit::MobileCookingVision::kCountBubbleReadArea720);

        FixedOcr ocr{"2"};
        const auto qty = a.vision.read_batch_quantity(frame.view(), mapper, &ocr, btn);
        EXPECT_TRUE(qty.has_value() && *qty == 2);
        EXPECT_EQ(ocr.calls, 1);

        // 纯暗淡超宽黄棕块（无亮黄气泡）：保留作为控件证据，但不可读 -> read_batch_quantity 返回 nullopt。
        petit::Image faint_only(fw, fh, petit::PixelFormat::BGR24, 0);
        faint_only.fill_bgr(46, 52, 58);
        blit_image(faint_only, a.start_btn, static_cast<int>(std::lround(1052.0 * sc)),
                   static_cast<int>(std::lround(632.0 * sc)));
        faint_only.fill_rect_bgr(
            petit::Rect{static_cast<int>(std::lround(720.0 * sc)),
                        static_cast<int>(std::lround(616.0 * sc)),
                        static_cast<int>(std::lround(115.0 * sc)),
                        static_cast<int>(std::lround(22.0 * sc))},
            100, 151, 194);
        const auto faint_b = a.vision.detect_quantity_bubble(faint_only.view(), mapper, btn);
        EXPECT_TRUE(faint_b.has_value());
        EXPECT_FALSE(faint_b->readable);
        EXPECT_FALSE(a.vision.read_batch_quantity(faint_only.view(), mapper, &ocr, btn).has_value());
    }

    // 2. #1687 漏读份数后绝不重复加量（完整复刻上游 3 组读数序列）
    {
        struct Case {
            std::vector<std::optional<int>> counts;
            std::optional<int> expected;
            int expected_plus_clicks;
        };
        const std::vector<Case> cases = {
            {{std::nullopt, 2}, 2, 0},
            {{std::nullopt, std::nullopt, 1, std::nullopt, 2}, 2, 1},
            {{std::nullopt, std::nullopt, 1, std::nullopt, std::nullopt}, std::nullopt, 1},
        };

        petit::CoordMapper mapper(1280, 720);
        const petit::Image main_frame = make_main_cook_frame(
            assets720,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            /*plus_enabled=*/true);
        const auto init_btn = assets720.vision.detect_cook_button(main_frame.view(), mapper);
        EXPECT_TRUE(init_btn.has_value() && init_btn->enabled);

        for (const auto& tc : cases) {
            FakeClock clock;
            MockTouch touch_backend;
            petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
            LambdaFrameSource frames([&]() { return main_frame.clone(); });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;

            std::size_t read_idx = 0;
            auto reader = [&](const petit::ImageView&, const petit::CookStartButtonHit&) -> std::optional<int> {
                if (read_idx < tc.counts.size()) {
                    return tc.counts[read_idx++];
                }
                return std::nullopt;
            };
            auto has_bar = [](const petit::ImageView&, const petit::CookStartButtonHit&) { return true; };

            const auto res = petit::detail::cook::set_batch_quantity(
                ctx, assets720.vision, main_frame.clone(), *init_btn, /*target=*/2, /*click_delay_s=*/0.05,
                reader, has_bar);
            EXPECT_EQ(res.count.has_value(), tc.expected.has_value());
            if (tc.expected.has_value() && res.count.has_value()) {
                EXPECT_EQ(*res.count, *tc.expected);
            }
            const petit::Point plus_pt = mapper.map_point(petit::MobileCookingVision::kQuantityPlusPoint720);
            int plus_clicks = 0;
            for (const auto& pt : touch_backend.clicks) {
                if (near_pt(pt, plus_pt.x, plus_pt.y, 16)) ++plus_clicks;
            }
            EXPECT_EQ(plus_clicks, tc.expected_plus_clicks);
        }
    }

    // 3. 最多 3 轮、总点击 <= 12 封顶，以及单锅材料上限早停（+ 不再推动份数即停）
    {
        petit::CoordMapper mapper(1280, 720);
        const petit::Image main_frame = make_main_cook_frame(
            assets720,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            /*plus_enabled=*/true);
        const auto init_btn = assets720.vision.detect_cook_button(main_frame.view(), mapper);
        EXPECT_TRUE(init_btn.has_value() && init_btn->enabled);

        // 3a: 始终卡在 5 份且目标为 1（- 永远不生效）-> 3 轮 * 4 次 = 12 次封顶
        {
            FakeClock clock;
            MockTouch touch_backend;
            petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
            LambdaFrameSource frames([&]() { return main_frame.clone(); });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;

            const auto res = petit::detail::cook::set_batch_quantity(
                ctx, assets720.vision, main_frame.clone(), *init_btn, /*target=*/1, /*click_delay_s=*/0.02,
                [](const petit::ImageView&, const petit::CookStartButtonHit&) { return std::optional<int>(5); },
                [](const petit::ImageView&, const petit::CookStartButtonHit&) { return true; });
            EXPECT_EQ(res.clicks, petit::MobileCookingVision::kQuantityMaxClicks);
            EXPECT_EQ(static_cast<int>(touch_backend.clicks.size()), petit::MobileCookingVision::kQuantityMaxClicks);
        }

        // 3b: 材料最多只允许 3 份 -> 读 3 后点 2 次 + 仍为 3，立即早停不再继续补点
        {
            FakeClock clock;
            MockTouch touch_backend;
            petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
            LambdaFrameSource frames([&]() { return main_frame.clone(); });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;

            const auto res = petit::detail::cook::set_batch_quantity(
                ctx, assets720.vision, main_frame.clone(), *init_btn, /*target=*/5, /*click_delay_s=*/0.02,
                [](const petit::ImageView&, const petit::CookStartButtonHit&) { return std::optional<int>(3); },
                [](const petit::ImageView&, const petit::CookStartButtonHit&) { return true; });
            EXPECT_TRUE(res.count.has_value() && *res.count == 3);
            EXPECT_EQ(res.clicks, 2);
        }
    }

    // 4. 端到端 run_auto_cook_task：黄棕背景上已为 2 份且 target_batch=2 -> 0 次加减量点击直接完成 1 轮。
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        FixedOcr ocr{"2"};

        petit::Image main_frame = make_main_cook_frame(
            assets720,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            /*plus_enabled=*/true);
        main_frame.fill_rect_bgr(petit::Rect{740, 616, 72, 24}, 100, 151, 194);
        main_frame.fill_rect_bgr(petit::Rect{812, 616, 34, 24}, 40, 225, 250);
        const petit::Image reward_frame = make_reward_frame(assets720);

        enum class Scene { Main, Reward };
        Scene scene = Scene::Main;
        touch_backend.on_click = [&](int x, int y) {
            if (scene == Scene::Main && near_pt({x, y}, 1142, 653, 80)) {
                scene = Scene::Reward;
            } else if (scene == Scene::Reward) {
                scene = Scene::Main;
            }
        };
        LambdaFrameSource frames([&]() { return (scene == Scene::Main) ? main_frame.clone() : reward_frame.clone(); });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = true;
        cfg.target_batch = 2;
        cfg.max_rounds = 1;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets720.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.quantity_clicks, 0);
    }
}

PETIT_TEST(AutoCookFoldableRightHudShiftAlignsSlotsAndSlider) {
    // 0.4.3 现网回归（vivo V2337A 等折叠屏/自带安全区设备，1280x720 + safe_insets=0）：
    // 游戏对右侧 HUD 整体左移 20px（btn.x: 1052->1032，槽位 cx: 1193->1174/1175，+ 为 921.5，- 为 654.0），
    // 超出 0dbfbf43 固定扫描带 [-95,-79]；基于同帧开始烹饪按钮动态校准后，须检出双槽、normal_ratio>=0.85 且滑块对齐，
    // 未传按钮时大世界仍保持零误报。
    const auto assets720 = load_assets(false);
    petit::CoordMapper mapper(1280, 720);

    petit::Image shifted(1280, 720, petit::PixelFormat::BGR24, 0);
    shifted.fill_bgr(46, 52, 58);
    blit_image(shifted, assets720.start_btn, 1032, 632); // -20px
    draw_mobile_slot(shifted, 1174.0, 316.5, 1.0, petit::CookingDetector::kSlotSwatchNormalBgr);
    draw_mobile_slot(shifted, 1175.0, 423.5, 1.0, petit::CookingDetector::kSlotSwatchNormalBgr);
    draw_quantity_plus(shifted, 921.5, 662.1, 1.0, /*enabled=*/true);
    // 左移后位于旧扫描带左缘外侧（x=644..676）的 1 份黄色气泡，校验气泡扫描带同步左移 20px。
    shifted.fill_rect_bgr(petit::Rect{644, 616, 32, 24}, 40, 225, 250);

    // 1. 未传同帧 cook_btn（模拟大世界或无按钮画面）-> 保持 0dbfbf43 固定扫描带，零误报。
    const auto no_btn_rep = petit::MobileCookingVision::inspect_slots(
        shifted.view(), mapper, petit::CookMaxQuality::Blue);
    EXPECT_FALSE(no_btn_rep.allowed);
    EXPECT_EQ(no_btn_rep.blocked_reason, std::string("no_slots"));
    EXPECT_TRUE(no_btn_rep.slots.empty());

    // 2. 传入同帧命中的开始烹饪按钮 -> 动态叠加围绕 btn.x+141 / btn.right-39 的紧凑带，检出双槽且允许烹饪。
    const auto btn = assets720.vision.detect_cook_button(shifted.view(), mapper);
    EXPECT_TRUE(btn.has_value());
    EXPECT_EQ(btn->box.x, 1032);
    EXPECT_NEAR(petit::MobileCookingVision::compute_right_hud_shift_px(mapper, btn), -20.0, 1.5);

    const auto shifted_rep = petit::MobileCookingVision::inspect_slots(
        shifted.view(), mapper, petit::CookMaxQuality::Blue, btn);
    EXPECT_TRUE(shifted_rep.allowed);
    EXPECT_TRUE(shifted_rep.blocked_reason.empty());
    EXPECT_EQ(shifted_rep.slots.size(), std::size_t{2});
    EXPECT_TRUE(shifted_rep.slots[0].rarity == petit::MobileCookSlotRarity::Normal);
    EXPECT_TRUE(shifted_rep.slots[1].rarity == petit::MobileCookSlotRarity::Normal);
    EXPECT_TRUE(shifted_rep.slots[0].normal_ratio >= 0.85);
    EXPECT_TRUE(shifted_rep.slots[1].normal_ratio >= 0.85);
    EXPECT_TRUE(std::abs(shifted_rep.slots[0].center.x - 1174) <= 2);
    EXPECT_TRUE(std::abs(shifted_rep.slots[1].center.x - 1175) <= 2);

    // 3. 滑块 `+` 视觉检出与黄色份数气泡扫描带同步左移 20px，且 set_batch_quantity 的 `-` 点击落在 654±2px。
    const auto plus_hit = assets720.vision.detect_quantity_plus_button(shifted.view(), mapper, btn);
    EXPECT_TRUE(plus_hit.has_value());
    EXPECT_TRUE(std::abs(plus_hit->click_pt.x - 922) <= 3);

    const auto bubble_hit = assets720.vision.detect_quantity_bubble(shifted.view(), mapper, btn);
    EXPECT_TRUE(bubble_hit.has_value());
    EXPECT_TRUE(bubble_hit->readable);
    EXPECT_TRUE(std::abs(bubble_hit->box.x - 644) <= 2);

    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames([&]() { return shifted.clone(); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        int read_calls = 0;
        const auto qty_res = petit::detail::cook::set_batch_quantity(
            ctx, assets720.vision, shifted.clone(), *btn, /*target=*/2, /*click_delay_s=*/0.02,
            [&](const petit::ImageView&, const petit::CookStartButtonHit&) {
                return std::optional<int>(read_calls++ == 0 ? 3 : 2);
            },
            [](const petit::ImageView&, const petit::CookStartButtonHit&) { return true; });
        EXPECT_EQ(qty_res.clicks, 1);
        EXPECT_EQ(touch_backend.clicks.size(), std::size_t{1});
        EXPECT_TRUE(std::abs(touch_backend.clicks[0].x - 654) <= 2);
    }

    // 4. 端到端 run_auto_cook_task 在整组左移 20px 的折叠屏画面上顺畅完成 1 轮烹饪。
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image reward_frame = make_reward_frame(assets720);

        enum class Scene { Main, Reward };
        Scene scene = Scene::Main;
        touch_backend.on_click = [&](int x, int y) {
            if (scene == Scene::Main && near_pt({x, y}, 1122, 653, 80)) {
                scene = Scene::Reward;
            } else if (scene == Scene::Reward) {
                scene = Scene::Main;
            }
        };
        LambdaFrameSource frames([&]() { return (scene == Scene::Main) ? shifted.clone() : reward_frame.clone(); });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets720.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
    }
}

namespace {

void append_le16_test(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

void append_le32_test(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

std::vector<std::uint8_t> build_p2_test_bpbk(const std::vector<std::array<float, 128>>& rows) {
    std::vector<std::uint8_t> out;
    out.push_back('B');
    out.push_back('P');
    out.push_back('B');
    out.push_back('K');
    append_le32_test(out, 1u);
    append_le32_test(out, static_cast<std::uint32_t>(rows.size()));
    append_le32_test(out, 128u);
    append_le32_test(out, 0u);
    for (const auto& r : rows) {
        for (float f : r) {
            append_le16_test(out, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    return out;
}

std::array<float, 128> make_basis_128(int axis) {
    std::array<float, 128> v{};
    v[static_cast<std::size_t>(axis)] = 1.0f;
    return v;
}

std::vector<float> probs_to_logits_5(const std::array<float, 5>& probs) {
    std::vector<float> logits(5, 0.0f);
    for (std::size_t i = 0; i < 5u; ++i) {
        logits[i] = std::log(std::max(1e-6f, probs[i]));
    }
    return logits;
}

void draw_textured_icon_patch(petit::Image& img,
                              int cx,
                              int cy,
                              int half_w,
                              std::uint8_t b0,
                              std::uint8_t g0,
                              std::uint8_t r0) {
    for (int dy = -half_w; dy <= half_w; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -half_w; dx <= half_w; ++dx) {
            const int x = cx + dx;
            if (x < 0 || x >= img.width()) continue;
            const bool hi = (((dx / 4) + (dy / 4)) & 1) == 0;
            const std::uint8_t b = hi ? b0 : static_cast<std::uint8_t>(b0 / 3);
            const std::uint8_t g = hi ? g0 : static_cast<std::uint8_t>(g0 / 3);
            const std::uint8_t r = hi ? r0 : static_cast<std::uint8_t>(r0 / 3);
            img.set_bgr(x, y, b, g, r);
        }
    }
}

} // namespace

// ---- P2-1: fuse_slot_rarity_fail_closed 全真值表分支验证 ----
PETIT_TEST(P2_FuseSlotRarityFailClosedTruthTable) {
    auto make_neural = [](petit::BackpackItemRarity rarity, std::array<float, 5> probs) {
        petit::BackpackSlotEmbedding emb{};
        emb.rarity = rarity;
        emb.rarity_probs = probs;
        return emb;
    };

    // 1. 显式传入 Radiant 仍维持防御红线，即使神经判 Normal 0.99 也不得降级放行
    {
        bool vetoed = false;
        const auto n = make_neural(petit::BackpackItemRarity::Normal, {0.99f, 0.005f, 0.002f, 0.002f, 0.001f});
        const auto fused = petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
            petit::MobileCookSlotRarity::Radiant, n, &vetoed);
        EXPECT_TRUE(fused == petit::MobileCookSlotRarity::Radiant);
        EXPECT_FALSE(vetoed);
    }
    // 2. 烹饪槽位中焕彩与普通共享品质底色，不再因神经模型 P(Radiant) 猜测误拦正常食材（由原生弹窗权威拦截）
    {
        bool vetoed = false;
        const auto n = make_neural(petit::BackpackItemRarity::Normal, {0.80f, 0.02f, 0.02f, 0.01f, 0.15f});
        const auto fused = petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
            petit::MobileCookSlotRarity::Normal, n, &vetoed);
        EXPECT_TRUE(fused == petit::MobileCookSlotRarity::Normal);
        EXPECT_FALSE(vetoed);
    }
    {
        bool vetoed = false;
        const auto n = make_neural(petit::BackpackItemRarity::Radiant, {0.10f, 0.10f, 0.10f, 0.10f, 0.60f});
        const auto fused = petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
            petit::MobileCookSlotRarity::Blue, n, &vetoed);
        EXPECT_TRUE(fused == petit::MobileCookSlotRarity::Blue);
        EXPECT_FALSE(vetoed);
    }
    // 3. 双方已知四档时仅取更严格档位（神经 >= 0.75 上调，绝不放宽像素拦截）
    {
        bool vetoed = false;
        const auto n_purple = make_neural(petit::BackpackItemRarity::Purple, {0.05f, 0.10f, 0.78f, 0.05f, 0.02f});
        const auto up = petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
            petit::MobileCookSlotRarity::Normal, n_purple, &vetoed);
        EXPECT_TRUE(up == petit::MobileCookSlotRarity::Purple);
        EXPECT_TRUE(vetoed);

        // 神经判低品质 Normal 0.99 绝不能把像素 Gold 降级
        const auto n_norm = make_neural(petit::BackpackItemRarity::Normal, {0.99f, 0.005f, 0.002f, 0.002f, 0.001f});
        const auto keep = petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
            petit::MobileCookSlotRarity::Gold, n_norm, &vetoed);
        EXPECT_TRUE(keep == petit::MobileCookSlotRarity::Gold);
        EXPECT_FALSE(vetoed);

        // 神经高档概率 < 0.75 不触发误上调
        const auto n_low_conf = make_neural(petit::BackpackItemRarity::Purple, {0.20f, 0.05f, 0.70f, 0.03f, 0.02f});
        const auto stay = petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
            petit::MobileCookSlotRarity::Normal, n_low_conf, &vetoed);
        EXPECT_TRUE(stay == petit::MobileCookSlotRarity::Normal);
        EXPECT_FALSE(vetoed);
    }
    // 4. 像素 Unknown 救援：仅在四档品质置信度 P >= 0.90 时放行救援
    {
        bool vetoed = false;
        const auto n_rescue = make_neural(petit::BackpackItemRarity::Blue, {0.03f, 0.91f, 0.02f, 0.01f, 0.03f});
        const auto rescued = petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
            petit::MobileCookSlotRarity::Unknown, n_rescue, &vetoed);
        EXPECT_TRUE(rescued == petit::MobileCookSlotRarity::Blue);
        EXPECT_FALSE(vetoed);
    }
    // 5. 像素 Unknown 保持拦截（fail-closed）：四档最高概率 0.80 不足 0.90
    {
        const auto n_p80 = make_neural(petit::BackpackItemRarity::Normal, {0.80f, 0.10f, 0.05f, 0.04f, 0.01f});
        EXPECT_TRUE(petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
                        petit::MobileCookSlotRarity::Unknown, n_p80) == petit::MobileCookSlotRarity::Unknown);
    }
    // 6. 非有限概率（NaN）fail-closed 保持像素原判
    {
        auto n_nan = make_neural(petit::BackpackItemRarity::Normal, {0.95f, 0.01f, 0.01f, 0.01f, 0.02f});
        n_nan.rarity_probs[0] = std::numeric_limits<float>::quiet_NaN();
        EXPECT_TRUE(petit::MobileCookingVision::fuse_slot_rarity_fail_closed(
                        petit::MobileCookSlotRarity::Unknown, n_nan) == petit::MobileCookSlotRarity::Unknown);
    }
}

// ---- P2-2: inspect_slots 神经双检融合（炫彩拦截 / Unknown 救援 / 螃蟹防误烧 / nullptr 无感回退） ----
PETIT_TEST(P2_InspectSlotsNeuralFusionAndCrabGuard) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);

    petit::BackpackPrototypeBank bank;
    const auto bpbk = build_p2_test_bpbk({make_basis_128(0), make_basis_128(1)});
    EXPECT_TRUE(bank.load_bank_bytes(bpbk).ok());
    const std::string cat_json = R"({
        "version": 1,
        "items": [
            {"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0},
            {"id": 30161, "n": "苹果", "t": "Consumables", "c": 0}
        ],
        "ingredient_tokens": {"crab": ["梭子蟹"], "apple": ["苹果"]}
    })";
    EXPECT_TRUE(bank.load_catalog_json(cat_json).ok());

    int return_class = 1;
    std::array<float, 5> return_probs = {0.95f, 0.02f, 0.01f, 0.01f, 0.01f};
    petit::BackpackItemRecognizer rec;
    rec.set_bank(std::move(bank));
    rec.set_infer_hook_for_test([&](const float*,
                                    std::vector<float>& emb,
                                    std::vector<float>& quality,
                                    std::vector<float>& state,
                                    std::string&) {
        emb.assign(128, 0.0f);
        emb[static_cast<std::size_t>(return_class)] = 1.0f;
        quality = probs_to_logits_5(return_probs);
        state = {-5.0f, -5.0f, -5.0f, -5.0f};
        return true;
    });

    const auto f_normal = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchNormalBgr, petit::CookingDetector::kSlotSwatchNormalBgr, false);
    const auto f_unknown = make_main_cook_frame(
        assets, {85.0, 90.0, 92.0}, petit::CookingDetector::kSlotSwatchNormalBgr, false);

    // a) recognizer=nullptr 保持既有行为（Normal 放行，Unknown 拦截）
    EXPECT_TRUE(petit::MobileCookingVision::inspect_slots(
                    f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, nullptr, true)
                    .allowed);
    EXPECT_EQ(petit::MobileCookingVision::inspect_slots(
                  f_unknown.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, nullptr, false)
                  .blocked_reason,
              std::string("unknown_slot"));

    // b) 像素 Normal 且神经仅给出低置信 P(Radiant)=0.20 -> 不再误触发 radiant_slot 拦停普通食材
    return_class = 1;
    return_probs = {0.74f, 0.02f, 0.02f, 0.02f, 0.20f};
    {
        const auto rep = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Gold, std::nullopt, &rec, false);
        EXPECT_TRUE(rep.allowed);
        EXPECT_TRUE(rep.blocked_reason.empty());
        EXPECT_TRUE(!rep.slots.empty() && !rep.slots[0].neural_vetoed);
    }

    // c) 像素 Unknown 但神经 Normal P=0.95 且 P(Radiant)=0.01 -> 救援为 Normal 并放行
    return_class = 1;
    return_probs = {0.95f, 0.02f, 0.01f, 0.01f, 0.01f};
    {
        const auto rep = petit::MobileCookingVision::inspect_slots(
            f_unknown.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, &rec, false);
        EXPECT_TRUE(rep.allowed);
        EXPECT_TRUE(rep.blocked_reason.empty());
        EXPECT_TRUE(rep.slots[0].rarity == petit::MobileCookSlotRarity::Normal);
    }

    // d) 螃蟹防误烧护栏：识别到梭子蟹且 crab_guard_enabled=true -> 拦截 crab_slot；关闭护栏时放行
    return_class = 0; // 43065 梭子蟹
    return_probs = {0.96f, 0.01f, 0.01f, 0.01f, 0.01f};
    {
        const auto blocked = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, &rec, true);
        EXPECT_FALSE(blocked.allowed);
        EXPECT_EQ(blocked.blocked_reason, std::string("crab_slot"));
        EXPECT_TRUE(!blocked.slots.empty() && blocked.slots[0].crab_blocked);

        const auto allowed = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, &rec, false);
        EXPECT_TRUE(allowed.allowed);
    }
}

// ---- P2-3: MiracleFeastRoundTracker::try_capture 使用标题横幅 ROI 而非全屏 OCR ----
PETIT_TEST(P2_MiracleFeastTryCaptureUsesTitleRoiNotFullFrame) {
    auto verify_for_resolution = [](int width, int height) {
        FakeClock clock;
        petit::CoordMapper mapper(width, height);
        petit::Image frame(width, height, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(40, 120, 200);

        int ocr_calls = 0;
        petit::Rect observed_roi{};
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) {
            ++ocr_calls;
            observed_roi = roi;
            return std::vector<petit::OcrHit>{{"奇迹的盛宴", {roi.x + 10, roi.y + 10, 140, 32}, 0.97}};
        });
        LambdaFrameSource frames([&]() { return frame.clone(); });

        const fs::path tmp_dir =
            fs::temp_directory_path() / ("petit_test_p2_miracle_roi_" + std::to_string(width));
        std::error_code ec;
        fs::remove_all(tmp_dir, ec);

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.frames = &frames;
        ctx.debug_root = tmp_dir;

        petit::AutoCookTaskResult res{};
        petit::detail::cook::MiracleFeastRoundTracker tracker{};
        tracker.enabled = true;
        tracker.pause_s = 0.0;

        const bool hit = tracker.try_capture(ctx, frame.view(), res, nullptr);
        EXPECT_TRUE(hit);
        EXPECT_EQ(ocr_calls, 1);
        EXPECT_EQ(res.miracle_feast_detected, 1);

        const petit::Rect expected_roi =
            mapper.map_roi(petit::MobileCookingVision::kResultTitleRoi720).clamped(width, height);
        EXPECT_EQ(observed_roi.x, expected_roi.x);
        EXPECT_EQ(observed_roi.y, expected_roi.y);
        EXPECT_EQ(observed_roi.w, expected_roi.w);
        EXPECT_EQ(observed_roi.h, expected_roi.h);
        EXPECT_TRUE(observed_roi.w < width && observed_roi.h < height);

        fs::remove_all(tmp_dir, ec);
    };

    verify_for_resolution(1280, 720);
    verify_for_resolution(1920, 1080);
}

// ---- P2-4: select_cooking_recipe 3x4 网格神经秒定位（含别名与待掌握拦截）+ nullptr 回退等价 ----
PETIT_TEST(P2_SelectCookingRecipeFastPathAliasAndFallbackParity) {
    petit::BackpackPrototypeBank bank;
    const auto bpbk = build_p2_test_bpbk({make_basis_128(0), make_basis_128(1)});
    EXPECT_TRUE(bank.load_bank_bytes(bpbk).ok());
    const std::string cat_json = R"({
        "version": 1,
        "items": [
            {"id": 2010024, "n": "和煦花果茶_可以喝", "t": "Consumables", "c": 0},
            {"id": 2010027, "n": "时鱼汤", "t": "Consumables", "c": 0}
        ],
        "aliases": {"和煦花果茶_可以喝": "和煦花果茶"}
    })";
    EXPECT_TRUE(bank.load_catalog_json(cat_json).ok());

    petit::BackpackItemRecognizer rec;
    rec.set_bank(std::move(bank));
    rec.set_infer_hook_for_test([](const float* nchw,
                                   std::vector<float>& emb,
                                   std::vector<float>& quality,
                                   std::vector<float>& state,
                                   std::string&) {
        constexpr int kPix = 96 * 96;
        double sum_r = 0.0;
        double sum_b = 0.0;
        for (int i = 0; i < kPix; ++i) {
            sum_r += static_cast<double>(nchw[i]);
            sum_b += static_cast<double>(nchw[2 * kPix + i]);
        }
        emb.assign(128, 0.0f);
        // 红色主导图标 -> class 0 (和煦花果茶_可以喝)；蓝色主导图标 -> class 1 (时鱼汤)
        emb[(sum_r > sum_b) ? 0u : 1u] = 1.0f;
        quality = probs_to_logits_5({0.95f, 0.02f, 0.01f, 0.01f, 0.01f});
        state = {-5.0f, -5.0f, -5.0f, -5.0f};
        return true;
    });

    // 在实测 3×3 网格第 0 格 (112, 188) 绘制蓝色图标（时鱼汤），在第 7 格 (263, 541) 绘制红色图标（目标：和煦花果茶）
    petit::Image catalog_frame(1280, 720, petit::PixelFormat::BGR24, 0);
    catalog_frame.fill_bgr(40, 44, 48);
    draw_textured_icon_patch(catalog_frame, 112, 188, 34, 220, 60, 30);
    draw_textured_icon_patch(catalog_frame, 263, 541, 34, 30, 60, 220);

    auto run_select = [&](const petit::BackpackItemRecognizer* override_rec, bool mark_unmastered, int& click_count) {
        FakeClock clock;
        MockTouch touch;
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        petit::CoordMapper mapper(1280, 720);
        bool target_selected = false;
        touch.on_click = [&](int x, int y) {
            target_selected = near_pt({x, y}, 263, 541, 20);
        };
        LambdaFrameSource frames([&]() { return catalog_frame.clone(); });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) {
            std::vector<petit::OcrHit> hits;
            if (!target_selected) {
                hits.push_back({"肉饼蒸蛋", roi, 0.95});
                return hits;
            }
            if (roi.y >= 245 && mark_unmastered) {
                hits.push_back({"待掌握", roi, 0.96});
            } else if (roi.y < 245) {
                // 严格校验 detail_title_roi 完整覆盖实测菜名区 [577..726, 214..241]，防止再次左偏截断右端汉字！
                if (roi.x <= 577 && roi.right() >= 726 && roi.y <= 214 && roi.bottom() >= 241) {
                    hits.push_back({"和煦花果茶", roi, 0.97});
                } else {
                    hits.push_back({"和煦花", roi, 0.97});
                }
            }
            return hits;
        });

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.frames = &frames;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        const auto res = petit::select_cooking_recipe(ctx, "「和煦花果茶」", 1, override_rec);
        click_count = static_cast<int>(touch.clicks.size());
        return res;
    };

    // 1) 快路径命中：跳过前 7 格盲点，仅 1 次点击直达目标卡并通过 OCR 确认
    int fast_clicks = 0;
    const auto fast_res = run_select(&rec, /*mark_unmastered=*/false, fast_clicks);
    EXPECT_TRUE(fast_res.ok);
    EXPECT_EQ(fast_res.stop_reason, std::string("selected"));
    EXPECT_EQ(fast_clicks, 1);

    // 2) 快路径命中但该菜谱「待掌握」-> 仍必须 fail-closed 拒做，且仅 1 次点击
    int unmastered_clicks = 0;
    const auto unmastered_res = run_select(&rec, /*mark_unmastered=*/true, unmastered_clicks);
    EXPECT_FALSE(unmastered_res.ok);
    EXPECT_EQ(unmastered_res.stop_reason, std::string("recipe_unmastered"));
    EXPECT_EQ(unmastered_clicks, 1);

    // 3) recognizer == nullptr 回退路径与快路径结果完全一致（逐格点击至第 8 格命中）
    int fallback_clicks = 0;
    const auto fb_res = run_select(nullptr, /*mark_unmastered=*/false, fallback_clicks);
    EXPECT_TRUE(fb_res.ok);
    EXPECT_EQ(fb_res.stop_reason, std::string("selected"));
    EXPECT_EQ(fallback_clicks, 8);

    // 4) 3×3 实测大卡（139×165，含第 3 列 x=345..483）检出与 4 类手风琴页签实机色阈/往返坐标回归
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image grid3x3(1280, 720, petit::PixelFormat::BGR24, 0);
        grid3x3.fill_bgr(45, 50, 55);
        // 3×3 第 1 行第 3 列亮卡 [345..483, 106..269] (139×164)
        grid3x3.fill_rect_bgr({345, 106, 139, 164}, 220, 245, 250);
        const auto cards = petit::MobileCookingVision::detect_catalog_cards(grid3x3.view(), mapper, true);
        EXPECT_EQ(cards.size(), 1u);
        EXPECT_TRUE(near_pt(cards[0].center, 414, 188, 3));

        // 4a) 无手风琴页签栏（纯暗底 / 纯金黄底 / 仅深棕底栏）均必须返回 nullopt
        EXPECT_FALSE(petit::detect_active_cooking_tab(grid3x3.view(), mapper).has_value());
        petit::Image all_gold(1280, 720, petit::PixelFormat::BGR24, 0);
        all_gold.fill_bgr(93, 200, 244);
        EXPECT_FALSE(petit::detect_active_cooking_tab(all_gold.view(), mapper).has_value());
        grid3x3.fill_rect_bgr({0, 33, 555, 60}, 50, 126, 195);
        EXPECT_FALSE(petit::detect_active_cooking_tab(grid3x3.view(), mapper).has_value());

        // 4b) 实机金黄条纹 BGR (93, 200, 244) 覆盖全部 4 类页签（简单/招牌/宴客/秘制）均精准命中
        for (int t = 0; t < 4; ++t) {
            petit::Image tab_frame(1280, 720, petit::PixelFormat::BGR24, 0);
            tab_frame.fill_bgr(45, 50, 55);
            tab_frame.fill_rect_bgr({0, 33, 555, 60}, 50, 126, 195);
            const int x0 = static_cast<int>(std::lround(62.0 + 63.5 * static_cast<double>(t)));
            tab_frame.fill_rect_bgr({x0, 42, 216, 42}, 93, 200, 244);
            const auto active = petit::detect_active_cooking_tab(tab_frame.view(), mapper);
            EXPECT_TRUE(active.has_value() && *active == t);
        }

        // 4c) 正反往返 6 个折叠圆钮点击中心（误差 <=1px）
        EXPECT_TRUE(near_pt(petit::cooking_tab_click_point(0, 1, mapper), 323, 62, 1));
        EXPECT_TRUE(near_pt(petit::cooking_tab_click_point(0, 2, mapper), 386, 62, 1));
        EXPECT_TRUE(near_pt(petit::cooking_tab_click_point(0, 3, mapper), 450, 62, 1));
        EXPECT_TRUE(near_pt(petit::cooking_tab_click_point(3, 0, mapper), 92, 62, 1));
        EXPECT_TRUE(near_pt(petit::cooking_tab_click_point(3, 1, mapper), 155, 62, 1));
        EXPECT_TRUE(near_pt(petit::cooking_tab_click_point(3, 2, mapper), 219, 62, 1));
    }
}

// ---- NEW-01 + NEW-02: 单菜模式蟹类菜谱自动放行护栏 + 真实份数 dishes_completed 累计 ----
PETIT_TEST(New01_New02_SingleRecipeCrabAllowanceAndActualDishesCompleted) {
    const auto assets = load_assets(false);
    const auto resolver = make_repo_resolver(false);

    // 1. NEW-02：2 轮 × 5 份拉满时 rounds_completed==2 且 dishes_completed==10（而非 2）
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        enum class Scene { Main, Reward };
        Scene scene = Scene::Main;
        int qty = 1;
        touch_backend.on_click = [&](int x, int y) {
            if (scene == Scene::Main) {
                if (near_pt({x, y}, 941, 662, 30)) {
                    if (qty < 5) ++qty;
                } else if (near_pt({x, y}, 1142, 653, 80)) {
                    scene = Scene::Reward;
                }
            } else if (scene == Scene::Reward) {
                scene = Scene::Main;
                qty = 1;
            }
        };
        LambdaFrameSource frames([&]() {
            if (scene == Scene::Reward) return make_reward_frame(assets);
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchBlueBgr,
                                        /*plus_enabled=*/qty < 5);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = true;
        cfg.max_rounds = 2;
        cfg.has_explicit_max_rounds = true;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 2);
        EXPECT_EQ(res.dishes_completed, 10);
    }

    // 2. NEW-02：气泡 OCR 精确读数（target_batch=3）累计 dishes_completed==3、rounds_completed==1
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        petit::Image main_frame = make_main_cook_frame(
            assets,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            /*plus_enabled=*/true);
        main_frame.fill_rect_bgr(petit::Rect{812, 616, 34, 24}, 40, 225, 250);
        const petit::Image reward_frame = make_reward_frame(assets);

        enum class Scene { Main, Reward };
        Scene scene = Scene::Main;
        int qty = 1;
        touch_backend.on_click = [&](int x, int y) {
            if (scene == Scene::Main) {
                if (near_pt({x, y}, 941, 662, 30)) {
                    if (qty < 5) ++qty;
                } else if (near_pt({x, y}, 1142, 653, 80)) {
                    scene = Scene::Reward;
                }
            } else if (scene == Scene::Reward) {
                scene = Scene::Main;
            }
        };
        LambdaFrameSource frames([&]() { return (scene == Scene::Main) ? main_frame.clone() : reward_frame.clone(); });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) {
            return std::vector<petit::OcrHit>{{std::to_string(qty), roi, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = true;
        cfg.target_batch = 3;
        cfg.max_rounds = 1;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 1);
        EXPECT_EQ(res.dishes_completed, 3);
    }

    // 3. NEW-01：单菜模式 crab_guard_enabled=true 时，「炒蟹贝」自动放行蟹槽，非蟹菜「时鱼汤」仍被拦截为 crab_slot
    auto run_single_crab = [&](const std::string& recipe_name) {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        const petit::Image main_frame = make_main_cook_frame(
            assets,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            petit::CookingDetector::kSlotSwatchNormalBgr,
            /*plus_enabled=*/false);
        const petit::Image reward_frame = make_reward_frame(assets);

        enum class Scene { Main, Reward };
        Scene scene = Scene::Main;
        touch_backend.on_click = [&](int x, int y) {
            if (scene == Scene::Main && near_pt({x, y}, 1142, 653, 80)) {
                scene = Scene::Reward;
            } else if (scene == Scene::Reward) {
                scene = Scene::Main;
            }
        };
        LambdaFrameSource frames([&]() { return (scene == Scene::Main) ? main_frame.clone() : reward_frame.clone(); });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) {
            if (roi.y < 220) {
                return std::vector<petit::OcrHit>{{recipe_name, roi, 0.98}};
            }
            return std::vector<petit::OcrHit>{};
        });

        petit::CoastalAiBundle bundle{};
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_p2_test_bpbk({make_basis_128(0)})).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [{"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0}],
            "ingredient_tokens": {"crab": ["梭子蟹"]}
        })").ok());
        bundle.backpack_item_ai.set_bank(std::move(bank));
        bundle.backpack_item_ai.set_infer_hook_for_test(
            [](const float*, std::vector<float>& emb, std::vector<float>& q,
               std::vector<float>& st, std::string&) {
                emb.assign(128, 0.0f);
                emb[0] = 1.0f; // 梭子蟹
                q = probs_to_logits_5({0.95f, 0.02f, 0.01f, 0.01f, 0.01f});
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;
        ctx.coastal_ai = &bundle;

        auto cfg = fast_cfg();
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.crab_guard_enabled = true;
        cfg.recipe = recipe_name;
        return petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    };

    const auto crab_ok = run_single_crab("炒蟹贝");
    EXPECT_TRUE(crab_ok.ok);
    EXPECT_EQ(crab_ok.rounds_completed, 1);
    EXPECT_EQ(crab_ok.dishes_completed, 1);

    const auto fish_blocked = run_single_crab("时鱼汤");
    EXPECT_TRUE(fish_blocked.ok);
    EXPECT_EQ(fish_blocked.rounds_completed, 0);
    EXPECT_EQ(fish_blocked.stop_reason, std::string("crab_slot"));
}

// 在弹窗食材列表内绘制标定尺寸的亮黄圆角三角形 + 深褐感叹号警告角标（24x21 @720p）。
void draw_confirm_modal_warning_badge(petit::Image& img, int cx, int cy) {
    // 亮黄三角形（上窄下宽，H≈22, S≈205, V≈242）
    for (int dy = -10; dy <= 10; ++dy) {
        const int half_w = 2 + ((dy + 10) * 10) / 20;
        const int y = cy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -half_w; dx <= half_w; ++dx) {
            const int x = cx + dx;
            if (x < 0 || x >= img.width()) continue;
            auto* p = img.ptr(x, y);
            p[0] = 48;
            p[1] = 202;
            p[2] = 242;
        }
    }
    // 内部深褐叹号轮廓（使 bbox 深色像素占比约 14%，对齐虚拟屏实测 12.9%）
    img.fill_rect_bgr({cx - 3, cy - 5, 7, 10}, 42, 46, 54);
    img.fill_rect_bgr({cx - 1, cy - 3, 3, 6}, 62, 208, 244);
}

// ---- Shift-Left 门禁 1：Purple/Gold 档弹出「焕彩生物确认弹窗」必须 100% 取消，绝不误点「开始烹饪」 ----
PETIT_TEST(ShiftLeft_PurpleAndGoldMustCancelRadiantCreatureModalNeverConfirm) {
    const auto assets = load_assets(false);

    auto run_radiant_modal_case = [&](petit::CookMaxQuality cap,
                                      std::optional<std::string> ocr_title,
                                      bool draw_badge) {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool modal_open = false;
        int cancel_clicks = 0;
        int confirm_clicks = 0;

        touch_backend.on_click = [&](int x, int y) {
            if (!modal_open && near_pt({x, y}, 1142, 653, 80)) {
                modal_open = true;
            } else if (modal_open && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                modal_open = false;
            } else if (modal_open && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                modal_open = false;
            }
        };
        LambdaFrameSource frames([&]() {
            if (modal_open) {
                // 还原真实焕彩弹窗：与高品质弹窗完全同构（含 1.000 匹配的 cancel/confirm 按钮）
                petit::Image modal = make_hq_modal_frame(assets, false);
                blit_image(modal, assets.hq_cancel, 402, 598);
                blit_image(modal, assets.hq_confirm, 659, 598);
                if (draw_badge) {
                    draw_confirm_modal_warning_badge(modal, 444, 237);
                }
                return modal;
            }
            // 还原真实烹饪槽位：普通灰白底色（无任何颜色变化）
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (!modal_open || !ocr_title.has_value()) return {};
            return {petit::OcrHit{*ocr_title, {460, 104, 350, 20}, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = ocr_title.has_value() ? &ocr : nullptr;

        auto cfg = fast_cfg();
        cfg.max_quality = cap;
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.has_explicit_max_rounds = true;

        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirm_clicks, 0);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_EQ(res.hq_confirms, 0);
        EXPECT_EQ(res.hq_cancels, 1);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_FALSE(modal_open);
        EXPECT_EQ(res.stop_reason, std::string("radiant_confirm_modal"));
    };

    // 1a. 简体中文（Purple/Gold 双档）
    run_radiant_modal_case(petit::CookMaxQuality::Purple, "本次烹饪会使用焕彩生物，是否确认？", true);
    run_radiant_modal_case(petit::CookMaxQuality::Gold, "本次烹饪会使用焕彩生物，是否确认？", false);
    // 1b. 繁体中文、英文客户端与 OCR 形近字容错（「换彩生物」）
    run_radiant_modal_case(petit::CookMaxQuality::Gold, "本次烹飪會使用煥彩生物，是否確認？", true);
    run_radiant_modal_case(petit::CookMaxQuality::Gold, "This cooking will use Radiant Creatures. Confirm?", true);
    run_radiant_modal_case(petit::CookMaxQuality::Purple, "本次烹饪会使用换彩生物是否确认", false);
    // 1c. 无 OCR 降级场景：凭弹窗黄三角叹号角标 + 非纯高品质模板直接拦截取消
    run_radiant_modal_case(petit::CookMaxQuality::Gold, std::nullopt, true);

    // 1d. 连环弹窗：Purple 档先弹高品质弹窗允许点确认，点确认后紧接弹出焕彩生物弹窗 -> 第 2 个必须立刻点取消！
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        enum class ChainState { Main, HqModal, RadiantModal };
        ChainState st = ChainState::Main;
        int confirm_clicks = 0;
        int cancel_clicks = 0;

        touch_backend.on_click = [&](int x, int y) {
            if (st == ChainState::Main && near_pt({x, y}, 1142, 653, 80)) {
                st = ChainState::HqModal;
            } else if (st == ChainState::HqModal && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                st = ChainState::RadiantModal;
            } else if (st == ChainState::RadiantModal && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                st = ChainState::Main;
            } else if (st == ChainState::RadiantModal && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
            }
        };
        LambdaFrameSource frames([&]() {
            if (st == ChainState::HqModal) return make_hq_modal_frame(assets, true);
            if (st == ChainState::RadiantModal) {
                petit::Image modal = make_hq_modal_frame(assets, false);
                blit_image(modal, assets.hq_cancel, 402, 598);
                blit_image(modal, assets.hq_confirm, 659, 598);
                draw_confirm_modal_warning_badge(modal, 444, 237);
                return modal;
            }
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchPurpleBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (st == ChainState::HqModal) {
                return {petit::OcrHit{"本次烹饪会使用高品质的食材，是否确认？", {432, 98, 408, 33}, 0.99}};
            }
            if (st == ChainState::RadiantModal) {
                return {petit::OcrHit{"本次烹饪会使用焕彩生物，是否确认？", {460, 104, 350, 20}, 0.99}};
            }
            return {};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Purple;
        cfg.auto_max_batch = false;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirm_clicks, 1);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("radiant_confirm_modal"));
    }
}

// ---- Shift-Left 门禁 2：Purple/Gold 档遇未知/空标题确认弹窗必须 Fail-Closed 取消，淡入恢复则放行 ----
PETIT_TEST(ShiftLeft_UnknownConfirmModalInHighQualityModeMustFailClosed) {
    const auto assets = load_assets(false);

    // 2a. 陌生标题或持续空 OCR -> 补读 2 拍后 Fail-Closed 自动点取消，绝不盲点确认
    for (const std::string& title : {std::string(""), std::string("本次烹饪会使用限定道具，是否确认？")}) {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool modal_open = false;
        int cancel_clicks = 0;
        int confirm_clicks = 0;

        touch_backend.on_click = [&](int x, int y) {
            if (!modal_open && near_pt({x, y}, 1142, 653, 80)) {
                modal_open = true;
            } else if (modal_open && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                modal_open = false;
            } else if (modal_open && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                modal_open = false;
            }
        };
        LambdaFrameSource frames([&]() {
            if (modal_open) {
                petit::Image modal = make_hq_modal_frame(assets, false);
                blit_image(modal, assets.hq_cancel, 402, 598);
                blit_image(modal, assets.hq_confirm, 659, 598);
                return modal;
            }
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchGoldBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (!modal_open || title.empty()) return {};
            return {petit::OcrHit{title, {460, 104, 350, 20}, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Gold;
        cfg.auto_max_batch = false;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirm_clicks, 0);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("hq_warning_modal"));
    }

    // 2b. 淡入首帧空 OCR -> 重试第 2 帧读出「高品质的食材」后在 Purple 档正常点确认完成烹饪
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        enum class State { Main, Modal, Skip, Reward };
        State st = State::Main;
        int modal_ocr_calls = 0;
        int confirm_clicks = 0;
        int cancel_clicks = 0;

        touch_backend.on_click = [&](int x, int y) {
            if (st == State::Main && near_pt({x, y}, 1142, 653, 80)) {
                st = State::Modal;
            } else if (st == State::Modal && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                st = State::Skip;
            } else if (st == State::Modal && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                st = State::Main;
            } else if (st == State::Skip && near_pt({x, y}, 1233, 46, 50)) {
                st = State::Reward;
            } else if (st == State::Reward && near_pt({x, y}, 590, 660, 50)) {
                st = State::Main;
            }
        };
        LambdaFrameSource frames([&]() {
            switch (st) {
            case State::Main:
                return make_main_cook_frame(assets,
                                            petit::CookingDetector::kSlotSwatchPurpleBgr,
                                            petit::CookingDetector::kSlotSwatchNormalBgr,
                                            false);
            case State::Modal: return make_hq_modal_frame(assets, true);
            case State::Skip: return make_skip_frame(assets);
            case State::Reward: return make_reward_frame(assets);
            }
            return make_stage2_frame(false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (st != State::Modal) return {};
            if (++modal_ocr_calls == 1) return {};
            return {petit::OcrHit{"本次烹饪会使用高品质的食材，是否确认？", {432, 98, 408, 33}, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Purple;
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.has_explicit_max_rounds = true;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirm_clicks, 1);
        EXPECT_EQ(cancel_clicks, 0);
        EXPECT_EQ(res.rounds_completed, 1);
    }
}

// ---- Shift-Left 门禁 3：标题分类纯函数、黄三角角标精检与槽位去颜色变化验证 ----
PETIT_TEST(ShiftLeft_ConfirmModalTitleClassifierBadgeAndSlotNoColorRadiant) {
    // 3a. 标题文本分类：焕彩/生物永远一票否决（含与「高品质」并存时）
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("本次烹饪会使用焕彩生物，是否确认？") ==
                petit::CookConfirmModalKind::RadiantCreature);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("本次烹飪會使用煥彩生物，是否確認？") ==
                petit::CookConfirmModalKind::RadiantCreature);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("本次烹饪会使用高品质焕彩生物，是否确认？") ==
                petit::CookConfirmModalKind::RadiantCreature);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("Cook with high-quality radiant creature?") ==
                petit::CookConfirmModalKind::RadiantCreature);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("本次烹饪会使用换彩生物，是否确认？") ==
                petit::CookConfirmModalKind::RadiantCreature);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("本次烹饪会使用换彩，是否确认？") ==
                petit::CookConfirmModalKind::RadiantCreature);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("本次烹饪会使用高品质的食材，是否确认？") ==
                petit::CookConfirmModalKind::HighQualityOnly);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("Cook with high-quality ingredients for this dish?") ==
                petit::CookConfirmModalKind::HighQualityOnly);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("") ==
                petit::CookConfirmModalKind::Unknown);
    EXPECT_TRUE(petit::MobileCookingVision::classify_cook_confirm_title_text("是否确认开始烹饪？") ==
                petit::CookConfirmModalKind::Unknown);

    // 3b. 黄三角警告角标：检出真实 24x21 三角叹号，排斥纯黄矩形与奇数高度(13..19px)带深色外框/槽底的对称黄圆/黄方
    petit::CoordMapper mapper(1280, 720);
    petit::Image modal(1280, 720, petit::PixelFormat::BGR24, 0);
    modal.fill_bgr(212, 234, 236);
    draw_confirm_modal_warning_badge(modal, 444, 237);
    // 纯黄偶数矩形
    modal.fill_rect_bgr({580, 290, 26, 24}, 48, 202, 242);
    // 奇数高度(15x15)带深色外描边的对称纯黄正方形
    modal.fill_rect_bgr({635, 285, 19, 19}, 36, 40, 46);
    modal.fill_rect_bgr({637, 287, 15, 15}, 48, 202, 242);
    // 奇数高度(13/15/17/19)带深色圆形槽底/外框的对称黄圆（模拟蛋黄/柠檬片，盲审 A 回归门禁）
    const std::array<int, 4> odd_radii{6, 7, 8, 9};
    for (std::size_t idx = 0; idx < odd_radii.size(); ++idx) {
        const int r = odd_radii[idx];
        const int cx = 700 + static_cast<int>(idx) * 44;
        const int cy = 295;
        modal.fill_rect_bgr({cx - r - 2, cy - r - 2, 2 * r + 5, 2 * r + 5}, 34, 38, 44);
        for (int dy = -r; dy <= r; ++dy) {
            for (int dx = -r; dx <= r; ++dx) {
                if (dx * dx + dy * dy <= r * r) {
                    modal.set_bgr(cx + dx, cy + dy, 48, 202, 242);
                }
            }
        }
    }
    const auto badges = petit::MobileCookingVision::detect_confirm_modal_warning_badges(modal.view(), mapper);
    EXPECT_EQ(badges.size(), std::size_t{1});
    EXPECT_TRUE(near_pt(badges[0], 444, 237, 4));

    // 3c. 多色相槽位背景像素绝不再靠颜色变化误判为 Radiant
    std::vector<std::array<double, 3>> multi_hue;
    for (int i = 0; i < 30; ++i) multi_hue.push_back({185.0, 128.0, 195.0}); // 紫
    for (int i = 0; i < 30; ++i) multi_hue.push_back({72.0, 178.0, 232.0});  // 金
    for (int i = 0; i < 30; ++i) multi_hue.push_back({200.0, 180.0, 90.0});  // 蓝
    const auto slot = petit::MobileCookingVision::classify_slot_bg_pixels(multi_hue);
    EXPECT_TRUE(slot.rarity != petit::MobileCookSlotRarity::Radiant);
    EXPECT_EQ(slot.distinct_hue_buckets, 0);

    // 3d. allow_structural_fallback == false 且按钮模板匹配分偏低时，结构 + 标题 OCR 兜底仍必须检出焕彩弹窗
    const auto assets = load_assets(false);
    {
        const petit::Image no_btn_modal = make_hq_modal_frame(assets, false);
        LambdaOcrProvider ocr_radiant([](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {petit::OcrHit{"本次烹饪会使用焕彩生物，是否确认？", {460, 104, 350, 20}, 0.99}};
        });
        const auto hit = assets.vision.detect_high_quality_warning(
            no_btn_modal.view(), mapper, false, &ocr_radiant);
        EXPECT_TRUE(hit.has_value());
        EXPECT_TRUE(hit->kind == petit::CookConfirmModalKind::RadiantCreature);
    }

    // 3e. 无 OCR 降级分支：即便标题模板高匹配(title_cc >= 0.85)，只要检出黄三角警告角标也必须 Fail-Closed 返回 Unknown
    {
        petit::Image hq_plus_badge = make_hq_modal_frame(assets, true);
        draw_confirm_modal_warning_badge(hq_plus_badge, 444, 237);
        const auto hit = assets.vision.detect_high_quality_warning(
            hq_plus_badge.view(), mapper, true, nullptr);
        EXPECT_TRUE(hit.has_value());
        EXPECT_TRUE(hit->has_warning_badge);
        EXPECT_TRUE(hit->title_score >= petit::MobileCookingVision::kHqPureTitleCcThreshold);
        EXPECT_TRUE(hit->kind == petit::CookConfirmModalKind::Unknown);
    }
}

// ---- Shift-Left 门禁 4：Preflight / AssistOnly 的 allow_structural_fallback=false 焕彩取消与 HQ->Unknown 连环弹窗 ----
PETIT_TEST(ShiftLeft_PreflightAssistAndChainedUnknownModalSafety) {
    const auto assets = load_assets(false);

    // 4a. 辅助模式 (assist_only=true, allow_structural_fallback=false) 遇焕彩确认弹窗必须立即取消
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool modal_open = true;
        int cancel_clicks = 0;
        int confirm_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (modal_open && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                modal_open = false;
            } else if (modal_open && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                modal_open = false;
            }
        };
        LambdaFrameSource frames([&]() {
            if (modal_open) {
                petit::Image modal = make_hq_modal_frame(assets, false);
                blit_image(modal, assets.hq_cancel, 402, 598);
                blit_image(modal, assets.hq_confirm, 659, 598);
                draw_confirm_modal_warning_badge(modal, 444, 237);
                return modal;
            }
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (!modal_open) return {};
            return {petit::OcrHit{"本次烹饪会使用焕彩生物，是否确认？", {460, 104, 350, 20}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        auto cfg = fast_cfg();
        cfg.mode = petit::CookMode::AssistOnly;
        cfg.max_quality = petit::CookMaxQuality::Gold;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirm_clicks, 0);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_EQ(res.stop_reason, std::string("radiant_confirm_modal"));
    }

    // 4b. 正常全自动入口前若已有焕彩确认弹窗（run_cook_preflight / 主循环顶 allow_structural_fallback=false）必须立即取消
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool modal_open = true;
        int cancel_clicks = 0;
        int confirm_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (modal_open && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                modal_open = false;
            } else if (modal_open && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                modal_open = false;
            }
        };
        LambdaFrameSource frames([&]() {
            if (modal_open) {
                petit::Image modal = make_hq_modal_frame(assets, false);
                blit_image(modal, assets.hq_cancel, 402, 598);
                blit_image(modal, assets.hq_confirm, 659, 598);
                return modal;
            }
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (!modal_open) return {};
            return {petit::OcrHit{"本次烹饪会使用焕彩生物，是否确认？", {460, 104, 350, 20}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Purple;
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.has_explicit_max_rounds = true;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirm_clicks, 0);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("radiant_confirm_modal"));
    }

    // 4c. 连环弹窗：HQ(确认) -> Unknown 连续 3 帧 -> 必须重置计数器并在重试耗尽后 Fail-Closed 取消，绝不二次误确认
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        int modal_stage = 0; // 0=主菜单, 1=纯HQ弹窗, 2=未知连环弹窗
        int cancel_clicks = 0;
        int confirm_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (modal_stage == 0 && near_pt({x, y}, 1142, 653, 80)) {
                modal_stage = 1;
            } else if (modal_stage == 1 && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                modal_stage = 2;
            } else if (modal_stage == 2 && near_pt({x, y}, 768, 622, 40)) {
                ++confirm_clicks;
                modal_stage = 0;
            } else if (modal_stage > 0 && near_pt({x, y}, 511, 622, 40)) {
                ++cancel_clicks;
                modal_stage = 0;
            }
        };
        LambdaFrameSource frames([&]() {
            if (modal_stage == 1) {
                return make_hq_modal_frame(assets, true);
            }
            if (modal_stage == 2) {
                petit::Image modal = make_hq_modal_frame(assets, false);
                blit_image(modal, assets.hq_cancel, 402, 598);
                blit_image(modal, assets.hq_confirm, 659, 598);
                return modal;
            }
            return make_main_cook_frame(assets,
                                        petit::CookingDetector::kSlotSwatchPurpleBgr,
                                        petit::CookingDetector::kSlotSwatchNormalBgr,
                                        false);
        });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (modal_stage == 1) {
                return {petit::OcrHit{"本次烹饪会使用高品质的食材，是否确认？", {460, 104, 350, 20}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Purple;
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.has_explicit_max_rounds = true;
        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(confirm_clicks, 1);
        EXPECT_EQ(cancel_clicks, 1);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(res.stop_reason, std::string("hq_warning_modal"));
    }
}

// ---- 禁用物品：匹配规则（ID/中文名/别名/token）、高于 max_quality、低 margin 防漏报与 0 额外推理 ----
PETIT_TEST(ExcludedItems_MatchRulesLowMarginVetoAndZeroExtraInference) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);

    // 1. AutoCookTaskConfig::from_json 解析 excluded_items / excludedItems（去重保序、去空白、兼容数字 ID）
    {
        const auto cfg_snake = petit::AutoCookTaskConfig::from_json(
            R"({"excluded_items": [" 30161 ", "", "41001", "30161", 43065]})");
        EXPECT_EQ(cfg_snake.excluded_items.size(), std::size_t{3});
        EXPECT_EQ(cfg_snake.excluded_items[0], std::string("30161"));
        EXPECT_EQ(cfg_snake.excluded_items[1], std::string("41001"));
        EXPECT_EQ(cfg_snake.excluded_items[2], std::string("43065"));

        const auto cfg_camel = petit::AutoCookTaskConfig::from_json(
            R"({"excludedItems": ["苹果", " 苹果 ", "any_fish"]})");
        EXPECT_EQ(cfg_camel.excluded_items.size(), std::size_t{2});
        EXPECT_EQ(cfg_camel.excluded_items[0], std::string("苹果"));
        EXPECT_EQ(cfg_camel.excluded_items[1], std::string("any_fish"));
    }

    // 2. 构造含 4 个条目的原型库（后两条为夹角极近的相似变种：普通小麦 vs 丰硕小麦，cos=0.96）
    std::array<float, 128> p_apple = make_basis_128(0);
    std::array<float, 128> p_crab = make_basis_128(1);
    std::array<float, 128> p_wheat_norm = make_basis_128(2);
    std::array<float, 128> p_wheat_lush{};
    p_wheat_lush[2] = 0.96f;
    p_wheat_lush[3] = std::sqrt(1.0f - 0.96f * 0.96f); // 0.28f，严格单位向量

    petit::BackpackPrototypeBank bank;
    EXPECT_TRUE(bank.load_bank_bytes(build_p2_test_bpbk({p_apple, p_crab, p_wheat_norm, p_wheat_lush})).ok());
    const std::string cat_json = R"({
        "version": 1,
        "items": [
            {"id": 30161, "n": "苹果", "t": "Consumables", "c": 0},
            {"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0},
            {"id": 30215, "n": "普通小麦", "t": "Planting", "c": 0},
            {"id": 30216, "n": "丰硕小麦", "t": "Planting", "c": 0}
        ],
        "aliases": {"红苹果": "苹果"},
        "ingredient_tokens": {
            "apple": ["苹果"],
            "crab": ["梭子蟹"],
            "any_grain": ["普通小麦", "丰硕小麦"]
        }
    })";
    EXPECT_TRUE(bank.load_catalog_json(cat_json).ok());

    std::array<float, 128> current_emb = p_apple;
    int infer_calls = 0;
    petit::BackpackItemRecognizer rec;
    rec.set_bank(std::move(bank));
    rec.set_infer_hook_for_test([&](const float*,
                                    std::vector<float>& emb,
                                    std::vector<float>& quality,
                                    std::vector<float>& state,
                                    std::string&) {
        ++infer_calls;
        emb.assign(current_emb.begin(), current_emb.end());
        quality = probs_to_logits_5({0.95f, 0.02f, 0.01f, 0.01f, 0.01f});
        state = {-5.0f, -5.0f, -5.0f, -5.0f};
        return true;
    });

    const auto f_normal = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchNormalBgr, petit::CookingDetector::kSlotSwatchNormalBgr, false);
    const auto f_gold = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchGoldBgr, petit::CookingDetector::kSlotSwatchNormalBgr, false);

    // 3. 命中 item_id / 中文名 / 别名 / ingredient_token，并核对报告内容与 0 额外推理
    current_emb = p_apple;
    for (const std::string& rule : {std::string("30161"), std::string("苹果"), std::string("红苹果"), std::string("apple")}) {
        infer_calls = 0;
        const auto rep = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, &rec, true, {rule});
        EXPECT_FALSE(rep.allowed);
        EXPECT_EQ(rep.blocked_reason, std::string("excluded_item_slot"));
        EXPECT_EQ(rep.excluded_slot_index, 1);
        EXPECT_EQ(rep.excluded_item_id, 30161);
        EXPECT_EQ(rep.excluded_item_name, std::string("苹果"));
        EXPECT_TRUE(rep.excluded_item_cos >= 0.99f);
        EXPECT_EQ(rep.excluded_rule, rule);
        // 2 槽位帧同时开螃蟹护栏与禁用清单，前向推理严格等于 2 次（0 额外神经网络开销）
        EXPECT_EQ(infer_calls, static_cast<int>(rep.slots.size()));

        const std::string msg = petit::format_excluded_slot_block_message(rep, 0);
        EXPECT_TRUE(msg.find("第 1 槽位") != std::string::npos);
        EXPECT_TRUE(msg.find("苹果") != std::string::npos);
        EXPECT_TRUE(msg.find("30161") != std::string::npos);
        EXPECT_TRUE(msg.find("cos=") != std::string::npos);
        EXPECT_TRUE(msg.find(rule) != std::string::npos);
    }

    // 4. 高于 max_quality 一票否决：Gold 槽位在 max_quality=Gold 时仍绝对拦截为 excluded_item_slot
    current_emb = p_apple;
    {
        const auto rep = petit::MobileCookingVision::inspect_slots(
            f_gold.view(), mapper, petit::CookMaxQuality::Gold, std::nullopt, &rec, false, {"30161"});
        EXPECT_FALSE(rep.allowed);
        EXPECT_EQ(rep.blocked_reason, std::string("excluded_item_slot"));
        EXPECT_EQ(rep.excluded_item_id, 30161);
    }

    // 5. 低 margin 相似变种保守防漏报：
    // 5a) top1_cos ≈ 0.805, top2_cos ≈ 0.785 (margin ≈ 0.02 < 0.08 落入 Uncertain) -> 单禁用 30215 仍拦截
    {
        std::array<float, 128> q{};
        const float a = 0.805f;
        const float b = (0.785f - 0.96f * a) / 0.28f;
        const float c = std::sqrt(std::max(0.0f, 1.0f - a * a - b * b));
        q[2] = a;
        q[3] = b;
        q[4] = c;
        current_emb = q;

        // 先证实常规 bank().match 确实因 margin < 0.08 落入 Uncertain
        petit::BackpackScanOptions opts{};
        opts.tabs = {"Creatures", "Consumables", "Planting"};
        opts.exclude_cards = true;
        const auto raw_match = rec.bank().match(q.data(), opts);
        EXPECT_TRUE(raw_match.confidence == petit::BackpackMatchConfidence::Uncertain);
        EXPECT_TRUE(raw_match.top1_cos >= 0.80f);
        EXPECT_TRUE(raw_match.margin < 0.08f);

        const auto rep = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Gold, std::nullopt, &rec, false, {"30215"});
        EXPECT_FALSE(rep.allowed);
        EXPECT_EQ(rep.blocked_reason, std::string("excluded_item_slot"));
        EXPECT_EQ(rep.excluded_item_id, 30215);
    }

    // 5b) top1_cos = 0.79 (0.78 <= cos < 0.80), top2_cos ≈ 0.77：
    //     仅禁用 30215 时放行；同时禁用 30215 & 30216（或 any_grain）时触发双禁用 0.78 保守拦停
    {
        std::array<float, 128> q{};
        const float a = 0.79f;
        const float b = 0.04f;
        const float c = std::sqrt(std::max(0.0f, 1.0f - a * a - b * b));
        q[2] = a;
        q[3] = b;
        q[4] = c;
        current_emb = q;

        const auto single_rule = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Gold, std::nullopt, &rec, false, {"30215"});
        EXPECT_TRUE(single_rule.allowed);

        const auto dual_rule = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Gold, std::nullopt, &rec, false, {"any_grain"});
        EXPECT_FALSE(dual_rule.allowed);
        EXPECT_EQ(dual_rule.blocked_reason, std::string("excluded_item_slot"));
        EXPECT_EQ(dual_rule.excluded_item_id, 30215);
        EXPECT_EQ(dual_rule.excluded_rule, std::string("any_grain"));
    }

    // 5c) top1_cos = 0.74 < 0.78 -> 即使双禁用也不误报
    {
        std::array<float, 128> q{};
        q[2] = 0.74f;
        q[4] = std::sqrt(1.0f - 0.74f * 0.74f);
        current_emb = q;

        const auto low_sim = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Gold, std::nullopt, &rec, false, {"any_grain"});
        EXPECT_TRUE(low_sim.allowed);
    }
}

// ---- 禁用物品 Fail-Closed 红线（nullptr / 未加载 bank / 熔断）、空清单零回归、无菜谱豁免与辅助模式 ----
PETIT_TEST(ExcludedItems_FailClosedModelUnavailableNoRecipeExemptionAndAssistMode) {
    const auto assets = load_assets(false);
    const auto resolver = make_repo_resolver(false);
    petit::CoordMapper mapper(1280, 720);

    const auto f_normal = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchNormalBgr, petit::CookingDetector::kSlotSwatchNormalBgr, false);

    // 1. 空 excluded_items（含纯空白）且 recognizer=nullptr -> 完全不触发模型不可用拦截（零回归）
    {
        const auto rep_empty = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, nullptr, false, {});
        EXPECT_TRUE(rep_empty.allowed);

        const auto rep_blank = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, nullptr, false, {"   ", ""});
        EXPECT_TRUE(rep_blank.allowed);
    }

    // 2. 非空 excluded_items 下四类模型不可用均 Fail-Closed 返回 excluded_item_model_unavailable
    {
        // 2a) recognizer == nullptr
        const auto rep_null = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, nullptr, false, {"30161"});
        EXPECT_FALSE(rep_null.allowed);
        EXPECT_EQ(rep_null.blocked_reason, std::string("excluded_item_model_unavailable"));

        // 2b) 未加载 bank (!bank_ready)
        petit::BackpackItemRecognizer rec_no_bank;
        rec_no_bank.set_infer_hook_for_test(
            [](const float*, std::vector<float>& e, std::vector<float>& q, std::vector<float>& st, std::string&) {
                e.assign(128, 0.0f);
                e[0] = 1.0f;
                q = probs_to_logits_5({0.95f, 0.02f, 0.01f, 0.01f, 0.01f});
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });
        const auto rep_no_bank = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, &rec_no_bank, false, {"30161"});
        EXPECT_FALSE(rep_no_bank.allowed);
        EXPECT_EQ(rep_no_bank.blocked_reason, std::string("excluded_item_model_unavailable"));

        // 2c) 已熔断 (circuit_open)
        petit::BackpackItemRecognizer rec_tripped;
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_p2_test_bpbk({make_basis_128(0)})).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [{"id": 30161, "n": "苹果", "t": "Consumables", "c": 0}]
        })").ok());
        rec_tripped.set_bank(std::move(bank));
        rec_tripped.set_infer_hook_for_test(
            [](const float*, std::vector<float>&, std::vector<float>&, std::vector<float>&, std::string& err) {
                err = "injected_infer_failure";
                return false;
            });
        for (int i = 0; i < petit::BackpackItemRecognizer::kCircuitBreakerThreshold; ++i) {
            (void)rec_tripped.extract_embedding(f_normal.view(), petit::Rect{0, 0, 64, 64});
        }
        EXPECT_TRUE(rec_tripped.circuit_open());
        const auto rep_tripped = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Blue, std::nullopt, &rec_tripped, false, {"30161"});
        EXPECT_FALSE(rep_tripped.allowed);
        EXPECT_EQ(rep_tripped.blocked_reason, std::string("excluded_item_model_unavailable"));
    }

    // 3. 端到端 run_auto_cook_task：显式含蟹菜谱「炒蟹贝」+ Gold + crab_guard=true 时，禁用 43065 绝不豁免且 0 次点击
    {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int start_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (near_pt({x, y}, 1142, 653, 80)) ++start_clicks;
        };
        LambdaFrameSource frames([&]() { return f_normal.clone(); });
        LambdaOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi) {
            if (roi.y < 220) {
                return std::vector<petit::OcrHit>{{"炒蟹贝", roi, 0.98}};
            }
            return std::vector<petit::OcrHit>{};
        });

        petit::CoastalAiBundle bundle{};
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_p2_test_bpbk({make_basis_128(0)})).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [{"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0}],
            "ingredient_tokens": {"crab": ["梭子蟹"]}
        })").ok());
        bundle.backpack_item_ai.set_bank(std::move(bank));
        bundle.backpack_item_ai.set_infer_hook_for_test(
            [](const float*, std::vector<float>& emb, std::vector<float>& q,
               std::vector<float>& st, std::string&) {
                emb.assign(128, 0.0f);
                emb[0] = 1.0f;
                q = probs_to_logits_5({0.96f, 0.01f, 0.01f, 0.01f, 0.01f});
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
        ctx.resolver = &resolver;
        ctx.coastal_ai = &bundle;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Gold;
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.crab_guard_enabled = true;
        cfg.recipe = "炒蟹贝";
        cfg.excluded_items = {"43065"};

        const auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.rounds_completed, 0);
        EXPECT_EQ(start_clicks, 0);
        EXPECT_EQ(res.stop_reason, std::string("excluded_item_slot"));
        EXPECT_TRUE(res.message.find("梭子蟹") != std::string::npos);
        EXPECT_TRUE(res.message.find("43065") != std::string::npos);
        EXPECT_TRUE(res.message.find("cos=") != std::string::npos);

        // 4. 辅助模式 (AssistOnly) 同样在识别到禁用物品时单帧立即停机并报告详情
        cfg.mode = petit::CookMode::AssistOnly;
        cfg.recipe.clear();
        const auto assist_res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_TRUE(assist_res.ok);
        EXPECT_EQ(assist_res.stop_reason, std::string("excluded_item_slot"));
        EXPECT_TRUE(assist_res.message.find("梭子蟹") != std::string::npos);
        EXPECT_TRUE(assist_res.message.find("43065") != std::string::npos);

        // 5. 辅助模式在模型不可用时 Fail-Closed 停机
        ctx.coastal_ai = nullptr;
        const auto assist_unavail = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_FALSE(assist_unavail.ok);
        EXPECT_EQ(assist_unavail.stop_reason, std::string("excluded_item_model_unavailable"));

        // 6. 主动模式在模型不可用时 Fail-Closed 停机且 0 次点击
        cfg.mode = petit::CookMode::AutoCook;
        const auto auto_unavail = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_FALSE(auto_unavail.ok);
        EXPECT_EQ(auto_unavail.stop_reason, std::string("excluded_item_model_unavailable"));
        EXPECT_EQ(start_clicks, 0);
    }
}

// ---- P2-3: 单槽推理返回 nullopt Fail-Closed + Layer 2 开火无响应复核命中禁用/模型不可用 ----
PETIT_TEST(ExcludedItems_Layer2RecheckAndSingleSlotInferFailureFailClosed) {
    const auto assets = load_assets(false);
    petit::CoordMapper mapper(1280, 720);
    const auto f_normal = make_main_cook_frame(
        assets, petit::CookingDetector::kSlotSwatchNormalBgr, petit::CookingDetector::kSlotSwatchNormalBgr, false);

    // 1. 单槽 extract_embedding 返回 std::nullopt（仅失败 1 次，尚未触发 3 连败熔断）仍必须 Fail-Closed
    {
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_p2_test_bpbk({make_basis_128(0)})).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [{"id": 30161, "n": "苹果", "t": "Consumables", "c": 0}]
        })").ok());
        int call_idx = 0;
        petit::BackpackItemRecognizer rec;
        rec.set_bank(std::move(bank));
        rec.set_infer_hook_for_test(
            [&](const float*, std::vector<float>& emb, std::vector<float>& q,
                std::vector<float>& st, std::string& err) {
                ++call_idx;
                if (call_idx == 2) {
                    // 仅第 2 个槽位返回失败（总失败次数=1 < 熔断阈值 3），第 1 个槽位返回非禁用物品
                    err = "single_slot_transient_failure";
                    return false;
                }
                emb.assign(128, 0.0f);
                emb[0] = 1.0f;
                q = probs_to_logits_5({0.96f, 0.01f, 0.01f, 0.01f, 0.01f});
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });

        // 禁用清单配置为 43065（第 1 槽苹果未命中），但第 2 槽单次推理失败 -> 严禁静默放行
        const auto rep = petit::MobileCookingVision::inspect_slots(
            f_normal.view(), mapper, petit::CookMaxQuality::Gold, std::nullopt, &rec, false, {"43065"});
        EXPECT_FALSE(rec.circuit_open());
        EXPECT_FALSE(rep.allowed);
        EXPECT_EQ(rep.blocked_reason, std::string("excluded_item_model_unavailable"));
    }

    // 2. Layer 2 开火无响应复核：Layer 1 2 帧均为安全食材 -> 点击开始烹饪后停留在主界面超过 retry_after_s ->
    //    复核时分别模拟命中禁用物品 (excluded_item_slot) 与推理异常 (excluded_item_model_unavailable)
    auto run_layer2_recheck = [&](bool fail_infer_in_layer2) {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        int start_clicks = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (near_pt({x, y}, 1142, 653, 80)) {
                ++start_clicks;
            }
        };
        LambdaFrameSource frames([&]() { return f_normal.clone(); });

        petit::CoastalAiBundle bundle{};
        petit::BackpackPrototypeBank bank;
        EXPECT_TRUE(bank.load_bank_bytes(build_p2_test_bpbk({make_basis_128(0), make_basis_128(1)})).ok());
        EXPECT_TRUE(bank.load_catalog_json(R"({
            "version": 1,
            "items": [
                {"id": 30161, "n": "苹果", "t": "Consumables", "c": 0},
                {"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0}
            ],
            "ingredient_tokens": {"apple": ["苹果"], "crab": ["梭子蟹"]}
        })").ok());
        bundle.backpack_item_ai.set_bank(std::move(bank));
        bundle.backpack_item_ai.set_infer_hook_for_test(
            [&](const float*, std::vector<float>& emb, std::vector<float>& q,
                std::vector<float>& st, std::string& err) {
                if (start_clicks >= 1) {
                    if (fail_infer_in_layer2) {
                        err = "layer2_recheck_infer_failed";
                        return false;
                    }
                    emb.assign(128, 0.0f);
                    emb[1] = 1.0f; // Layer 2 复核时槽位切换为禁用梭子蟹
                } else {
                    emb.assign(128, 0.0f);
                    emb[0] = 1.0f; // Layer 1 两帧为安全苹果
                }
                q = probs_to_logits_5({0.96f, 0.01f, 0.01f, 0.01f, 0.01f});
                st = {-5.0f, -5.0f, -5.0f, -5.0f};
                return true;
            });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.coastal_ai = &bundle;

        auto cfg = fast_cfg();
        cfg.max_quality = petit::CookMaxQuality::Gold;
        cfg.auto_max_batch = false;
        cfg.max_rounds = 1;
        cfg.retry_after_s = 0.05;
        cfg.post_click_timeout_s = 5.0;
        cfg.round_clear_timeout_s = 10.0;
        cfg.excluded_items = {"43065"};

        auto res = petit::run_auto_cook_task(ctx, cfg, &assets.vision);
        EXPECT_EQ(start_clicks, 1); // 复核拦停后绝不执行第 2 次点击
        return res;
    };

    const auto l2_excluded = run_layer2_recheck(/*fail_infer_in_layer2=*/false);
    EXPECT_TRUE(l2_excluded.ok);
    EXPECT_EQ(l2_excluded.rounds_completed, 0);
    EXPECT_EQ(l2_excluded.stop_reason, std::string("excluded_item_slot"));
    EXPECT_TRUE(l2_excluded.message.find("梭子蟹") != std::string::npos);
    EXPECT_TRUE(l2_excluded.message.find("43065") != std::string::npos);
    EXPECT_TRUE(l2_excluded.message.find("cos=") != std::string::npos);

    const auto l2_unavail = run_layer2_recheck(/*fail_infer_in_layer2=*/true);
    EXPECT_FALSE(l2_unavail.ok);
    EXPECT_EQ(l2_unavail.rounds_completed, 0);
    EXPECT_EQ(l2_unavail.stop_reason, std::string("excluded_item_model_unavailable"));
}

// ---- PR #1689 / #1881：每日熟练度按品质分批（普通 5 / 金色 3 / 紫色逐份）+ 最多补做 5 份 + batch_unsafe ----
PETIT_TEST(AutoCookDailyProficiencyQualityCapsAndStopsPr1689And1881) {
    // 1. 共享数据表加载、菜谱品质查询与纯函数数学契约。
    petit::ResourceResolver resolver(repo_resource_dir(), {});
    const auto table = petit::load_daily_proficiency_table(&resolver);
    EXPECT_TRUE(table.normal.has_value() && *table.normal == 5);
    EXPECT_FALSE(table.purple.has_value());
    EXPECT_TRUE(table.gold.has_value() && *table.gold == 3);

    EXPECT_EQ(petit::lookup_recipe_quality("和煦花果茶", &resolver), std::string("normal"));
    EXPECT_EQ(petit::lookup_recipe_quality("梦幻双色升鱼筵", &resolver), std::string("gold"));
    EXPECT_EQ(petit::lookup_recipe_quality("四时蔬果汤", &resolver), std::string("purple"));
    EXPECT_EQ(petit::resolve_daily_proficiency_portions("normal", table), 5);
    EXPECT_EQ(petit::resolve_daily_proficiency_portions("gold", table), 3);
    EXPECT_EQ(petit::resolve_daily_proficiency_portions("purple", table), -1);
    EXPECT_EQ(petit::resolve_daily_proficiency_portions("", table), -1);

    EXPECT_FALSE(petit::compute_daily_proficiency_cap(0, 0).has_value());
    EXPECT_EQ(*petit::compute_daily_proficiency_cap(-1, 0), 1);
    EXPECT_EQ(*petit::compute_daily_proficiency_cap(5, 0), 5);
    EXPECT_EQ(*petit::compute_daily_proficiency_cap(5, 5), 1);
    EXPECT_EQ(*petit::compute_daily_proficiency_cap(3, 0), 3);
    EXPECT_EQ(*petit::compute_daily_proficiency_cap(3, 3), 1);
    EXPECT_FALSE(petit::is_daily_proficiency_unconfirmed(3, 7));
    EXPECT_TRUE(petit::is_daily_proficiency_unconfirmed(3, 8));
    EXPECT_FALSE(petit::is_daily_proficiency_unconfirmed(-1, 100));

    EXPECT_TRUE(petit::is_daily_proficiency_full_text("今日熟练度已满"));
    EXPECT_TRUE(petit::is_daily_proficiency_full_text("今日熟練度已滿"));
    EXPECT_TRUE(petit::is_daily_proficiency_full_text("Today's proficiency is full"));
    EXPECT_FALSE(petit::is_daily_proficiency_full_text("开始烹饪"));

    // 2. 端到端闭环：a) 普通 5 份后识别已满；b) 金色 3 份后永不显示已满 -> 补做 5 份报 daily_unconfirmed；
    //    c) 紫色逐份做至已满；d) 数量条不可读时不放宽到 5 份，重试 1 次后报 batch_unsafe。
    const auto assets = load_assets(false);
    auto run_daily_case = [&](int daily_portions,
                              int full_after_portions,
                              bool readable_qty,
                              std::vector<int>& batches_out) {
        FakeClock clock;
        MockTouch touch_backend;
        petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        enum class Scene { Main, Skip, Stage2, Reward };
        Scene scene = Scene::Main;
        int qty = 1;
        int total_cooked = 0;

        touch_backend.on_click = [&](int x, int y) {
            if (scene == Scene::Main) {
                if (near_pt({x, y}, 941, 662, 30)) {
                    if (qty < 5) ++qty;
                } else if (near_pt({x, y}, 850, 662, 30)) {
                    if (qty > 1) --qty;
                } else if (near_pt({x, y}, 1142, 653, 80)) {
                    batches_out.push_back(qty);
                    total_cooked += qty;
                    scene = Scene::Skip;
                }
            } else if (scene == Scene::Skip && near_pt({x, y}, 1233, 46, 50)) {
                scene = Scene::Stage2;
            } else if (scene == Scene::Stage2 && near_pt({x, y}, 590, 660, 50)) {
                scene = Scene::Reward;
            } else if (scene == Scene::Reward && near_pt({x, y}, 590, 660, 50)) {
                scene = Scene::Main;
                qty = 1;
            }
        };

        LambdaFrameSource frames([&]() {
            if (scene == Scene::Main) {
                auto f = make_main_cook_frame(
                    assets,
                    petit::CookingDetector::kSlotSwatchNormalBgr,
                    petit::CookingDetector::kSlotSwatchNormalBgr,
                    /*plus_enabled=*/qty < 5);
                // 绘制亮黄份数气泡，触发 #1687 闭环份数读数。
                f.fill_rect_bgr(petit::Rect{812, 616, 34, 24}, 40, 225, 250);
                return f;
            }
            if (scene == Scene::Skip) return make_skip_frame(assets);
            if (scene == Scene::Stage2) return make_stage2_frame(false);
            return make_reward_frame(assets);
        });

        struct DailyOcr final : petit::IOcrProvider {
            int* qty_ptr = nullptr;
            int* total_ptr = nullptr;
            int full_after = 999;
            bool readable = true;
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (roi.x >= 900 && roi.y < 630) {
                    if (*total_ptr >= full_after) {
                        return {{"今日熟练度已满", roi, 0.96}};
                    }
                    return {};
                }
                if (readable && roi.x < 900 && roi.y >= 600) {
                    return {{std::to_string(*qty_ptr), roi, 0.96}};
                }
                return {};
            }
        } ocr;
        ocr.qty_ptr = &qty;
        ocr.total_ptr = &total_cooked;
        ocr.full_after = full_after_portions;
        ocr.readable = readable_qty;

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        auto cfg = fast_cfg();
        cfg.max_rounds = 0;
        cfg.auto_max_batch = true;
        cfg.stop_when_daily_full = true;
        cfg.daily_proficiency_portions = daily_portions;
        return petit::run_auto_cook_task(ctx, cfg, &assets.vision);
    };

    {
        std::vector<int> batches;
        const auto r = run_daily_case(/*daily=*/5, /*full_after=*/5, /*readable=*/true, batches);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("daily_proficiency_full"));
        EXPECT_EQ(batches, (std::vector<int>{5}));
    }
    {
        std::vector<int> batches;
        const auto r = run_daily_case(/*daily=*/3, /*full_after=*/999, /*readable=*/true, batches);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("daily_unconfirmed"));
        EXPECT_EQ(batches, (std::vector<int>{3, 1, 1, 1, 1, 1}));
    }
    {
        std::vector<int> batches;
        const auto r = run_daily_case(/*daily=*/-1, /*full_after=*/3, /*readable=*/true, batches);
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("daily_proficiency_full"));
        EXPECT_EQ(batches, (std::vector<int>{1, 1, 1}));
    }
    {
        std::vector<int> batches;
        const auto r = run_daily_case(/*daily=*/5, /*full_after=*/999, /*readable=*/false, batches);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("batch_unsafe"));
        EXPECT_TRUE(batches.empty());
    }
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_p1_autocook] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
