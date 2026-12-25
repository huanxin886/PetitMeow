// 便携厨具自动放置/回收与体力食物自动补给链（PR #933）离线单测。

#include <atomic>
#include <cstdint>
#include <iostream>
#include <string>
#include <vector>

#include "petit/portable_appliance.hpp"
#include "petit/stamina_resupply.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "test_framework.hpp"

namespace {

petit::Image make_solid_bgr(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    img.fill_bgr(b, g, r);
    return img;
}

void fill_rect_bgr(petit::Image& img,
                   petit::Rect rc,
                   std::uint8_t b,
                   std::uint8_t g,
                   std::uint8_t r) {
    const petit::Rect c = rc.clamped(img.width(), img.height());
    for (int y = c.y; y < c.y + c.h; ++y) {
        for (int x = c.x; x < c.x + c.w; ++x) {
            img.set_bgr(x, y, b, g, r);
        }
    }
}

}  // namespace

PETIT_TEST(PortableApplianceSafetyGuardsAndKeywordMatching) {
    // 严禁点击的破坏性按钮必须被硬拦截
    EXPECT_TRUE(petit::is_forbidden_drop_text("丢在地上"));
    EXPECT_TRUE(petit::is_forbidden_drop_text("丟在地上"));
    EXPECT_TRUE(petit::is_forbidden_drop_text("丢弃"));
    EXPECT_TRUE(petit::is_forbidden_drop_text("销毁"));
    EXPECT_TRUE(petit::is_forbidden_drop_text("Drop"));
    EXPECT_TRUE(petit::is_forbidden_drop_text("Discard"));

    // 放置动作识别：正常放置放行，含丢弃词必须拒绝
    EXPECT_TRUE(petit::is_place_action_text("放置"));
    EXPECT_TRUE(petit::is_place_action_text("摆放"));
    EXPECT_TRUE(petit::is_place_action_text("Place"));
    EXPECT_FALSE(petit::is_place_action_text("丢在地上"));
    EXPECT_FALSE(petit::is_place_action_text("放置并丢弃"));

    // 收起动作识别
    EXPECT_TRUE(petit::is_stow_action_text("收起"));
    EXPECT_TRUE(petit::is_stow_action_text("收回"));
    EXPECT_TRUE(petit::is_stow_action_text("Stow"));
    EXPECT_FALSE(petit::is_stow_action_text("丢弃"));

    // 纵坐标硬红线：y <= 502 安全，y >= 506（「丢在地上」）严禁点击
    EXPECT_TRUE(petit::is_safe_place_click_y720(438));
    EXPECT_TRUE(petit::is_safe_place_click_y720(470));
    EXPECT_TRUE(petit::is_safe_place_click_y720(502));
    EXPECT_FALSE(petit::is_safe_place_click_y720(503));
    EXPECT_FALSE(petit::is_safe_place_click_y720(506));
    EXPECT_FALSE(petit::is_safe_place_click_y720(540));
    // ROI 静态边界硬红线：放置按钮 ROI 底边绝不得触及 y=506
    EXPECT_TRUE(petit::portable_appliance_rois::kPlaceBtnRoi720.y +
                    petit::portable_appliance_rois::kPlaceBtnRoi720.h <=
                petit::portable_appliance_rois::kPlaceMaxSafeY720);

    // 厨具名称与类型匹配
    EXPECT_TRUE(petit::matches_appliance_name("便携烹饪台", petit::ApplianceKind::CookingStation));
    EXPECT_TRUE(petit::matches_appliance_name("露营煮锅", petit::ApplianceKind::Pot));
    EXPECT_TRUE(petit::matches_appliance_name("迷你烤箱", petit::ApplianceKind::Oven));
    EXPECT_TRUE(petit::matches_appliance_name("便携榨汁机", petit::ApplianceKind::Juicer));
    EXPECT_TRUE(petit::matches_appliance_name("便携烤箱", petit::ApplianceKind::Any));
    EXPECT_FALSE(petit::matches_appliance_name("木质小凳", petit::ApplianceKind::Any));
}

PETIT_TEST(PortableApplianceFootprintAndSlotDetection) {
    petit::CoordMapper mapper(1280, 720);

    // 1. 绿色落点预览
    auto img_green = make_solid_bgr(1280, 720, 80, 80, 80);
    fill_rect_bgr(img_green, {520, 310, 120, 80}, 40, 220, 40);  // 纯绿
    const auto fp_green = petit::classify_preview_footprint(img_green.view(), mapper);
    EXPECT_EQ(fp_green.state, petit::FootprintState::GreenValid);
    EXPECT_TRUE(fp_green.green_ratio > 0.05);

    // 2. 红色受阻预览
    auto img_red = make_solid_bgr(1280, 720, 80, 80, 80);
    fill_rect_bgr(img_red, {520, 310, 120, 80}, 30, 30, 230);  // 纯红
    const auto fp_red = petit::classify_preview_footprint(img_red.view(), mapper);
    EXPECT_EQ(fp_red.state, petit::FootprintState::RedBlocked);
    EXPECT_TRUE(fp_red.red_ratio > 0.05);

    // 3. 中性灰背景 -> Unknown
    auto img_gray = make_solid_bgr(1280, 720, 140, 140, 140);
    const auto fp_unk = petit::classify_preview_footprint(img_gray.view(), mapper);
    EXPECT_EQ(fp_unk.state, petit::FootprintState::Unknown);

    // 4. 背包格位占用判定：纯色空位为 false，画入高饱和图标后为 true
    EXPECT_FALSE(petit::is_backpack_slot_occupied(img_gray.view(), mapper, 0, 0));
    fill_rect_bgr(img_gray, {920, 88, 24, 24}, 20, 160, 240);
    EXPECT_TRUE(petit::is_backpack_slot_occupied(img_gray.view(), mapper, 0, 0));
}

PETIT_TEST(ScopedPortableApplianceRaiiGuarantee) {
    int stow_calls = 0;
    {
        petit::ScopedPortableAppliance guard(true, [&]() { ++stow_calls; });
        EXPECT_TRUE(guard.armed());
    }
    EXPECT_EQ(stow_calls, 1);

    // 已在场景中存在（placed_from_backpack=false）时绝不误收
    {
        petit::ScopedPortableAppliance guard(false, [&]() { ++stow_calls; });
        EXPECT_FALSE(guard.armed());
    }
    EXPECT_EQ(stow_calls, 1);
}

PETIT_TEST(StaminaResupplyConfigAndHappyPathChain) {
    const auto cfg = petit::StaminaResupplyConfig::from_json(
        R"({"recipe":"fish soup","shop_loops":99,"max_quality":"purple","cook_max_rounds":30,"quick_eat_after":true,"return_to_coast":true})");
    EXPECT_EQ(cfg.recipe, "时鱼汤");
    EXPECT_EQ(cfg.shop_loops, 50);
    EXPECT_EQ(cfg.max_quality, "purple");
    EXPECT_EQ(cfg.cook_max_rounds, 30);
    EXPECT_TRUE(cfg.quick_eat_after);
    EXPECT_TRUE(cfg.return_to_coast);

    std::vector<std::string> order;
    petit::StaminaResupplyHooks hooks{};
    hooks.buy_ingredients_fn = [&](petit::TaskContext&, const petit::StaminaResupplyConfig& c) {
        order.push_back("buy");
        return petit::Result<int>::success(c.shop_loops);
    };
    hooks.ensure_outdoors_fn = [&](petit::TaskContext&) {
        order.push_back("outdoors");
        return petit::Result<bool>::success(true);
    };
    hooks.deploy_fn = [&](petit::TaskContext&, const petit::PortableApplianceConfig&) {
        order.push_back("deploy");
        petit::PortableApplianceResult r{};
        r.ok = true;
        r.placed_from_backpack = true;
        return r;
    };
    hooks.cook_fn = [&](petit::TaskContext&, const petit::AutoCookTaskConfig& c) {
        order.push_back("cook:" + c.recipe);
        petit::AutoCookTaskResult r{};
        r.ok = true;
        r.rounds_completed = 6;
        return r;
    };
    hooks.stow_fn = [&](petit::TaskContext&, const petit::PortableApplianceConfig&) {
        order.push_back("stow");
        petit::PortableApplianceResult r{};
        r.ok = true;
        return r;
    };
    hooks.quick_eat_fn = [&](petit::TaskContext&) {
        order.push_back("eat");
        return petit::Result<bool>::success(true);
    };
    hooks.return_to_coast_fn = [&](petit::TaskContext&) {
        order.push_back("coast");
        return petit::Result<bool>::success(true);
    };

    petit::TaskContext ctx{};
    const auto res = petit::run_stamina_resupply(ctx, cfg, &hooks);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.bought_loops, 50);
    EXPECT_TRUE(res.deployed_from_backpack);
    EXPECT_TRUE(res.stowed_appliance);
    EXPECT_EQ(res.cooked_rounds, 6);
    EXPECT_TRUE(res.ate_food);
    EXPECT_TRUE(res.returned_to_coast);
    EXPECT_EQ(order.size(), 7u);
    EXPECT_EQ(order[0], "buy");
    EXPECT_EQ(order[4], "stow");
    EXPECT_EQ(order[5], "eat");
    EXPECT_EQ(order[6], "coast");
}

PETIT_TEST(StaminaResupplyGuaranteedStowOnCookFailureAndStop) {
    int stow_calls = 0;
    petit::StaminaResupplyHooks hooks{};
    hooks.buy_ingredients_fn = [](petit::TaskContext&, const petit::StaminaResupplyConfig&) {
        return petit::Result<int>::success(10);
    };
    hooks.ensure_outdoors_fn = [](petit::TaskContext&) {
        return petit::Result<bool>::success(true);
    };
    hooks.deploy_fn = [](petit::TaskContext&, const petit::PortableApplianceConfig&) {
        petit::PortableApplianceResult r{};
        r.ok = true;
        r.placed_from_backpack = true;
        return r;
    };
    hooks.cook_fn = [](petit::TaskContext&, const petit::AutoCookTaskConfig&) {
        petit::AutoCookTaskResult r{};
        r.ok = false;
        r.rounds_completed = 0;
        r.stop_reason = "recipe_unmastered";
        return r;
    };
    hooks.stow_fn = [&](petit::TaskContext&, const petit::PortableApplianceConfig&) {
        ++stow_calls;
        petit::PortableApplianceResult r{};
        r.ok = true;
        return r;
    };

    petit::TaskContext ctx{};
    petit::StaminaResupplyConfig cfg{};
    const auto res = petit::run_stamina_resupply(ctx, cfg, &hooks);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.stop_reason, "recipe_unmastered");
    EXPECT_TRUE(res.stowed_appliance);
    EXPECT_EQ(stow_calls, 1);

    // 放置后触发 stop 标志时也必须触发 RAII 收起，且传入 stow_cfg.ignore_stop == true
    std::atomic<bool> stop_flag{false};
    bool saw_ignore_stop = false;
    ctx.is_stopping = [&]() { return stop_flag.load(); };
    hooks.deploy_fn = [&](petit::TaskContext&, const petit::PortableApplianceConfig&) {
        stop_flag.store(true);
        petit::PortableApplianceResult r{};
        r.ok = true;
        r.placed_from_backpack = true;
        return r;
    };
    hooks.stow_fn = [&](petit::TaskContext&, const petit::PortableApplianceConfig& scfg) {
        ++stow_calls;
        saw_ignore_stop = scfg.ignore_stop && scfg.ui_timeout_s <= 4.0;
        petit::PortableApplianceResult r{};
        r.ok = true;
        return r;
    };
    const auto res_stop = petit::run_stamina_resupply(ctx, cfg, &hooks);
    EXPECT_FALSE(res_stop.ok);
    EXPECT_EQ(res_stop.stop_reason, "stopped");
    EXPECT_TRUE(res_stop.stowed_appliance);
    EXPECT_TRUE(saw_ignore_stop);
    EXPECT_EQ(stow_calls, 2);
}

PETIT_TEST(StaminaResupplyFailsClosedOnPostStepFailure) {
    petit::StaminaResupplyHooks hooks{};
    hooks.buy_ingredients_fn = [](petit::TaskContext&, const petit::StaminaResupplyConfig&) {
        return petit::Result<int>::success(2);
    };
    hooks.ensure_outdoors_fn = [](petit::TaskContext&) {
        return petit::Result<bool>::success(true);
    };
    hooks.deploy_fn = [](petit::TaskContext&, const petit::PortableApplianceConfig&) {
        petit::PortableApplianceResult r{};
        r.ok = true;
        r.placed_from_backpack = true;
        return r;
    };
    hooks.cook_fn = [](petit::TaskContext&, const petit::AutoCookTaskConfig&) {
        petit::AutoCookTaskResult r{};
        r.ok = true;
        r.rounds_completed = 3;
        return r;
    };
    hooks.stow_fn = [](petit::TaskContext&, const petit::PortableApplianceConfig&) {
        petit::PortableApplianceResult r{};
        r.ok = true;
        return r;
    };

    petit::TaskContext ctx{};
    petit::StaminaResupplyConfig cfg{};
    cfg.quick_eat_after = true;
    cfg.return_to_coast = true;

    // 1. 进食失败必须返回失败且不误报 completed
    hooks.quick_eat_fn = [](petit::TaskContext&) { return petit::Result<bool>::failure("no_food"); };
    hooks.return_to_coast_fn = [](petit::TaskContext&) { return petit::Result<bool>::success(true); };
    const auto res_eat_fail = petit::run_stamina_resupply(ctx, cfg, &hooks);
    EXPECT_FALSE(res_eat_fail.ok);
    EXPECT_EQ(res_eat_fail.stop_reason, "eat_failed");
    EXPECT_TRUE(res_eat_fail.stowed_appliance);

    // 2. 进食成功但返程失败必须返回 return_to_coast_failed，防止在城里继续巡岸钓鱼
    hooks.quick_eat_fn = [](petit::TaskContext&) { return petit::Result<bool>::success(true); };
    hooks.return_to_coast_fn = [](petit::TaskContext&) { return petit::Result<bool>::failure("nav_timeout"); };
    const auto res_nav_fail = petit::run_stamina_resupply(ctx, cfg, &hooks);
    EXPECT_FALSE(res_nav_fail.ok);
    EXPECT_EQ(res_nav_fail.stop_reason, "return_to_coast_failed");
    EXPECT_TRUE(res_nav_fail.ate_food);
    EXPECT_FALSE(res_nav_fail.returned_to_coast);

    // 3. 满体力无需进食（EatOutcome::NotNeeded -> Result<bool>::success(false)）：
    //    不得误判为 eat_failed，应保持 res.ate_food=false 并继续完成返海边流程。
    bool coast_called = false;
    hooks.quick_eat_fn = [](petit::TaskContext&) { return petit::Result<bool>::success(false); };
    hooks.return_to_coast_fn = [&](petit::TaskContext&) {
        coast_called = true;
        return petit::Result<bool>::success(true);
    };
    const auto res_not_needed = petit::run_stamina_resupply(ctx, cfg, &hooks);
    EXPECT_TRUE(res_not_needed.ok);
    EXPECT_EQ(res_not_needed.stop_reason, "completed");
    EXPECT_FALSE(res_not_needed.ate_food);
    EXPECT_TRUE(coast_called);
    EXPECT_TRUE(res_not_needed.returned_to_coast);
}

PETIT_TEST(PortableApplianceClickFailureDoesNotReportSuccess) {
    struct FakeClock final : petit::IClock {
        double now = 100.0;
        double now_s() const override { return now; }
        void sleep_s(double s) override {
            if (s > 0.0) now += s;
        }
    };
    struct FailingButtonTouch final : petit::ITouchBackend {
        petit::Rect fail_rect{};
        int failed_clicks = 0;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (x >= fail_rect.x && x < fail_rect.x + fail_rect.w &&
                y >= fail_rect.y && y < fail_rect.y + fail_rect.h) {
                ++failed_clicks;
                return false;
            }
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct StaticFrameSource final : petit::IFrameSource {
        explicit StaticFrameSource(petit::Image image) : img(std::move(image)) {}
        petit::Image img;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(img.clone());
        }
    };
    struct ScriptedOcr final : petit::IOcrProvider {
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            if (roi.y < 100 && roi.x >= 800) {
                return {{"背包", {920, 20, 80, 30}, 0.99}};
            }
            if (roi.x >= 550 && roi.x < 900 && roi.y >= 180 && roi.y <= 280) {
                return {{"便携烹饪台", {620, 210, 140, 30}, 0.99}};
            }
            if (roi.x >= 600 && roi.x < 900 && roi.y >= 430 && roi.y <= 510 && roi.w <= 300) {
                return {{"放置", {680, 452, 90, 36}, 0.99}};
            }
            if (roi.x >= 900 && roi.y >= 420) {
                return {{"收起", {1050, 500, 80, 36}, 0.99}};
            }
            return {};
        }
    };

    petit::CoordMapper mapper(1280, 720);
    petit::Image frame = make_solid_bgr(1280, 720, 90, 90, 90);
    fill_rect_bgr(frame, {920, 88, 24, 24}, 20, 160, 240);    // 格位 (0,0) 占用
    fill_rect_bgr(frame, {520, 310, 120, 80}, 40, 220, 40);   // 绿色可放置光圈

    // 1. 点击「放置」失败绝不置 ok=true / placed_from_backpack=true
    {
        FakeClock clock;
        FailingButtonTouch touch;
        touch.fail_rect = {635, 438, 235, 64};
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        StaticFrameSource frames{frame.clone()};
        ScriptedOcr ocr;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::PortableApplianceConfig cfg{};
        cfg.allow_already_placed = false;
        cfg.max_scroll_pages = 1;
        const auto res = petit::deploy_portable_appliance(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.placed_from_backpack);
        EXPECT_EQ(res.reason, "place_click_failed");
        EXPECT_EQ(touch.failed_clicks, 1);
    }

    // 2. 点击「放置」成功但绿色落点点击「确认」(1090,600) 失败绝不置 ok=true
    {
        FakeClock clock;
        FailingButtonTouch touch;
        touch.fail_rect = {1040, 560, 100, 80};
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        StaticFrameSource frames{frame.clone()};
        ScriptedOcr ocr;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::PortableApplianceConfig cfg{};
        cfg.allow_already_placed = false;
        cfg.max_scroll_pages = 1;
        cfg.max_reposition_attempts = 2;
        const auto res = petit::deploy_portable_appliance(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.placed_from_backpack);
        EXPECT_EQ(res.reason, "place_confirm_click_failed");
        EXPECT_EQ(touch.failed_clicks, 2);
    }

    // 3. 收起点击失败绝不误报 stowed
    {
        FakeClock clock;
        FailingButtonTouch touch;
        touch.fail_rect = {950, 430, 290, 180};
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        StaticFrameSource frames{frame.clone()};
        ScriptedOcr ocr;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::PortableApplianceConfig cfg{};
        cfg.ui_timeout_s = 1.0;
        const auto res = petit::stow_portable_appliance(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.reason, "stow_click_failed");
        EXPECT_TRUE(touch.failed_clicks >= 1);
    }
}

PETIT_TEST(PatrolFishingConfigParsesAutoResupplyFields) {
    const auto cfg = petit::PatrolFishingConfig::from_json(
        R"({"auto_resupply_food":true,"resupply_recipe":"肉饼蒸蛋","resupply_shop_loops":12,"resupply_max_quality":"purple","max_resupplies":25})");
    EXPECT_TRUE(cfg.auto_resupply_food);
    EXPECT_EQ(cfg.resupply_recipe, "肉饼蒸蛋");
    EXPECT_EQ(cfg.resupply_shop_loops, 12);
    EXPECT_EQ(cfg.resupply_max_quality, "purple");
    EXPECT_EQ(cfg.max_resupplies, 10);  // clamped to [1, 10]
}

PETIT_TEST(StaminaResupplyDefaultItemsAndZeroDealsFails) {
    // 1. 默认采购清单已对齐格连商店真实商品名「肉,蛋」。
    const petit::StaminaResupplyConfig def_cfg{};
    EXPECT_EQ(def_cfg.shop_items, std::string("肉,蛋"));

    // 2. 商店界面可见但所有目标食材均未识别/0 成交时，default_buy_ingredients 必须失败，绝不 0 成交谎报成功。
    struct FakeClock final : petit::IClock {
        double now = 10.0;
        double now_s() const override { return now; }
        void sleep_s(double s) override {
            if (s > 0.0) now += s;
        }
    };
    struct NullTouch final : petit::ITouchBackend {
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    struct StaticFrames final : petit::IFrameSource {
        petit::Image img;
        explicit StaticFrames(petit::Image im) : img(std::move(im)) {}
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(img.clone());
        }
    };
    struct ShopEmptyShelfOcr final : petit::IOcrProvider {
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            if (roi.y <= 90 && roi.h <= 90) {
                if (roi.x < 350) return {{"格连商店", {66, 29, 109, 40}, 0.99}};
                if (roi.x >= 950) return {{"1000", {1030, 24, 80, 32}, 0.99}};
                return {{"杂货小物", {712, 96, 94, 32}, 0.99}};
            }
            return {};
        }
    };

    petit::Image shop_frame = make_solid_bgr(1280, 720, 52, 58, 62);
    fill_rect_bgr(shop_frame, {700, 133, 118, 12}, 228, 242, 250); // 杂货小物激活下划线
    FakeClock clock;
    NullTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::BackendCapability{});
    petit::CoordMapper mapper(1280, 720);
    StaticFrames frames(shop_frame);
    ShopEmptyShelfOcr ocr;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;

    petit::StaminaResupplyConfig cfg{};
    cfg.buy_ingredients = true;
    cfg.deploy_appliance = false;
    cfg.shop_loops = 2;

    const auto res = petit::run_stamina_resupply(ctx, cfg, /*hooks=*/nullptr);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.stop_reason, std::string("buy_failed"));
    EXPECT_EQ(res.bought_loops, 0);
}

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
    std::cout << "[test_portable_stamina_resupply] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
