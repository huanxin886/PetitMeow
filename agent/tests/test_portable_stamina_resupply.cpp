// 便携厨具自动放置/回收与体力食物自动补给链（PR #933）离线单测。

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "petit/perception/onnx/backpack_item_recognizer.hpp"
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

namespace {

void append_le32_pa(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void append_le16_pa(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

std::vector<std::uint8_t> make_bpbk_pa(const std::vector<std::array<float, 128>>& rows) {
    std::vector<std::uint8_t> out{'B', 'P', 'B', 'K'};
    append_le32_pa(out, 1u);
    append_le32_pa(out, static_cast<std::uint32_t>(rows.size()));
    append_le32_pa(out, 128u);
    append_le32_pa(out, 0u);
    for (const auto& r : rows) {
        for (float f : r) {
            append_le16_pa(out, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    return out;
}

std::array<float, 128> unit_axis_pa(int axis) {
    std::array<float, 128> v{};
    v[static_cast<std::size_t>(axis)] = 1.0f;
    return v;
}

petit::BackpackPrototypeBank make_appliance_test_bank() {
    petit::BackpackPrototypeBank bank;
    const std::vector<std::array<float, 128>> protos = {
        unit_axis_pa(0), // 0: 烹饪台 (Other，对齐实机目录)
        unit_axis_pa(1), // 1: 日光小煮锅 (Furniture)
        unit_axis_pa(2), // 2: 木质小凳 (Furniture，非厨具)
        unit_axis_pa(3), // 3: 创想卡：烹饪台 (DIYCard，应被 exclude_cards 屏蔽)
    };
    EXPECT_TRUE(bank.load_bank_bytes(make_bpbk_pa(protos)).ok());
    const char* catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 10261, "n": "烹饪台", "t": "Other", "c": 0},
            {"id": 1260, "n": "日光小煮锅", "t": "Furniture", "c": 0},
            {"id": 5001, "n": "木质小凳", "t": "Furniture", "c": 0},
            {"id": 1110261, "n": "创想卡：烹饪台", "t": "DIYCard", "c": 1}
        ]
    })";
    EXPECT_TRUE(bank.load_catalog_json(catalog_json).ok());
    return bank;
}

void paint_appliance_slot(petit::Image& frame, int col, int row,
                          std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int cx = petit::portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(col)];
    const int cy = petit::portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(row)];
    fill_rect_bgr(frame, {cx - 20, cy - 20, 40, 40}, b, g, r);
    fill_rect_bgr(frame, {cx - 8, cy - 8, 16, 16},
                  static_cast<std::uint8_t>(b / 2),
                  static_cast<std::uint8_t>(g / 2),
                  static_cast<std::uint8_t>(r / 2));
}

std::array<float, 3> sample_nchw_center_rgb_pa(const float* nchw) {
    constexpr int kS = 96;
    double r = 0.0, g = 0.0, b = 0.0;
    int cnt = 0;
    for (int y = 24; y < 72; ++y) {
        for (int x = 24; x < 72; ++x) {
            const int idx = y * kS + x;
            r += nchw[idx];
            g += nchw[kS * kS + idx];
            b += nchw[2 * kS * kS + idx];
            ++cnt;
        }
    }
    return {static_cast<float>(r / cnt), static_cast<float>(g / cnt), static_cast<float>(b / cnt)};
}

}  // namespace

PETIT_TEST(PortableApplianceModelDirectHitUncertainAndLegacyFallback) {
    petit::CoordMapper mapper(1280, 720);
    // 1. 验证 66x66 正方形裁剪框几何对齐 kBackpackGridXs720/Ys720
    const petit::Rect c23 = petit::portable_appliance_slot_crop_rect(mapper, 3, 2, 1280, 720);
    EXPECT_EQ(c23.w, 66);
    EXPECT_EQ(c23.h, 66);
    EXPECT_EQ(c23.center().x, petit::portable_appliance_rois::kBackpackGridXs720[3]);
    EXPECT_EQ(c23.center().y, petit::portable_appliance_rois::kBackpackGridYs720[2]);

    struct SimClock final : petit::IClock {
        double now = 100.0;
        double now_s() const override { return now; }
        void sleep_s(double s) override {
            if (s > 0.0) now += s;
        }
    };
    struct SlotRecordingTouch final : petit::ITouchBackend {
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
    struct StaticFrames final : petit::IFrameSource {
        petit::Image img;
        explicit StaticFrames(petit::Image im) : img(std::move(im)) {}
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(img.clone());
        }
    };
    struct SlotAwareOcr final : petit::IOcrProvider {
        int selected_col = -1;
        int selected_row = -1;
        int target_col = 3;
        int target_row = 2;
        std::string target_title = "便携烹饪台";
        bool return_forbidden_drop = false;

        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            if (roi.y < 100 && roi.x >= 800) {
                return {{"家具", {920, 20, 80, 30}, 0.99}};
            }
            if (roi.x >= 550 && roi.x < 900 && roi.y >= 180 && roi.y <= 280) {
                if (selected_col == target_col && selected_row == target_row) {
                    return {{target_title, {620, 210, 140, 30}, 0.99}};
                }
                return {{"木质小凳", {620, 210, 120, 30}, 0.99}};
            }
            if (roi.x >= 600 && roi.x < 900 && roi.y >= 430 && roi.y <= 510 && roi.w <= 300) {
                if (return_forbidden_drop) {
                    return {{"丢在地上", {680, 508, 90, 36}, 0.99}};
                }
                return {{"放置", {680, 452, 90, 36}, 0.99}};
            }
            return {};
        }
    };

    auto make_hook = []() {
        return [](const float* nchw,
                  std::vector<float>& emb,
                  std::vector<float>& quality,
                  std::vector<float>& state,
                  std::string&) -> bool {
            const auto rgb = sample_nchw_center_rgb_pa(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
                emb[0] = 1.0f; // 红 -> 烹饪台 (Other)
            } else if (rgb[2] > 0.55f && rgb[0] < 0.35f && rgb[1] < 0.35f) {
                emb[2] = 1.0f; // 蓝 -> 木质小凳 (Furniture)
            } else {
                emb[60] = 1.0f; // 绿 -> Uncertain
            }
            return true;
        };
    };

    auto count_grid_clicks = [](const std::vector<petit::Point>& clicks, int col, int row) {
        const int gx = petit::portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(col)];
        const int gy = petit::portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(row)];
        int n = 0;
        for (const auto& pt : clicks) {
            if (std::abs(pt.x - gx) <= 15 && std::abs(pt.y - gy) <= 15) ++n;
        }
        return n;
    };

    // 2. 模型直接命中 (col=3, row=2) 烹饪台，零点击跳过前面 3 个木质小凳
    {
        petit::Image frame = make_solid_bgr(1280, 720, 90, 90, 90);
        fill_rect_bgr(frame, {520, 310, 120, 80}, 40, 220, 40); // 绿色落点
        paint_appliance_slot(frame, 0, 0, 240, 20, 20);        // 蓝: 木质小凳
        paint_appliance_slot(frame, 1, 0, 240, 20, 20);        // 蓝: 木质小凳
        paint_appliance_slot(frame, 0, 1, 240, 20, 20);        // 蓝: 木质小凳
        paint_appliance_slot(frame, 3, 2, 20, 20, 240);        // 红: 烹饪台 (Other)

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_appliance_test_bank());
        bp.set_infer_hook_for_test(make_hook());

        SimClock clock;
        SlotRecordingTouch touch;
        SlotAwareOcr ocr;
        touch.on_click = [&](int x, int y) {
            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 4; ++c) {
                    if (std::abs(x - petit::portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(c)]) <= 15 &&
                        std::abs(y - petit::portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(r)]) <= 15) {
                        ocr.selected_col = c;
                        ocr.selected_row = r;
                    }
                }
            }
        };
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        StaticFrames frames(frame);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::PortableApplianceConfig cfg{};
        cfg.allow_already_placed = false;
        cfg.max_scroll_pages = 1;
        cfg.target = petit::ApplianceKind::CookingStation;

        const auto res = petit::deploy_portable_appliance(ctx, cfg, &bp);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.placed_from_backpack);
        EXPECT_EQ(res.appliance_name, std::string("便携烹饪台"));
        EXPECT_EQ(count_grid_clicks(touch.clicks, 0, 0), 0);
        EXPECT_EQ(count_grid_clicks(touch.clicks, 1, 0), 0);
        EXPECT_EQ(count_grid_clicks(touch.clicks, 0, 1), 0);
        EXPECT_EQ(count_grid_clicks(touch.clicks, 3, 2), 1);

        // 2b. 命中后若详情按钮为「丢在地上」或 y > 502，硬护栏仍严格拦截
        touch.clicks.clear();
        ocr.selected_col = -1;
        ocr.selected_row = -1;
        ocr.return_forbidden_drop = true;
        const auto blocked = petit::deploy_portable_appliance(ctx, cfg, &bp);
        EXPECT_FALSE(blocked.ok);
        EXPECT_FALSE(blocked.placed_from_backpack);
    }

    // 3. Uncertain 逐槽回退：跳过 High 木质小凳 (0,0)，仅探测 Uncertain 格 (2,1)
    {
        petit::Image frame = make_solid_bgr(1280, 720, 90, 90, 90);
        fill_rect_bgr(frame, {520, 310, 120, 80}, 40, 220, 40);
        paint_appliance_slot(frame, 0, 0, 240, 20, 20); // 蓝: High 木质小凳
        paint_appliance_slot(frame, 2, 1, 20, 240, 20); // 绿: Uncertain 便携烤箱

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_appliance_test_bank());
        bp.set_infer_hook_for_test(make_hook());

        SimClock clock;
        SlotRecordingTouch touch;
        SlotAwareOcr ocr;
        ocr.target_col = 2;
        ocr.target_row = 1;
        ocr.target_title = "便携烤箱";
        touch.on_click = [&](int x, int y) {
            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 4; ++c) {
                    if (std::abs(x - petit::portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(c)]) <= 15 &&
                        std::abs(y - petit::portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(r)]) <= 15) {
                        ocr.selected_col = c;
                        ocr.selected_row = r;
                    }
                }
            }
        };
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        StaticFrames frames(frame);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::PortableApplianceConfig cfg{};
        cfg.allow_already_placed = false;
        cfg.max_scroll_pages = 1;
        cfg.target = petit::ApplianceKind::Oven;

        const auto res = petit::deploy_portable_appliance(ctx, cfg, &bp);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.placed_from_backpack);
        EXPECT_EQ(res.appliance_name, std::string("便携烤箱"));
        EXPECT_EQ(count_grid_clicks(touch.clicks, 0, 0), 0);
        EXPECT_EQ(count_grid_clicks(touch.clicks, 2, 1), 1);
    }

    // 4. 推理异常（scan_slots 返回 nullopt）无缝回退传统全量 4x8 扫描
    {
        petit::Image frame = make_solid_bgr(1280, 720, 90, 90, 90);
        fill_rect_bgr(frame, {520, 310, 120, 80}, 40, 220, 40);
        paint_appliance_slot(frame, 0, 0, 240, 20, 20);
        paint_appliance_slot(frame, 1, 0, 20, 20, 240);

        petit::BackpackItemRecognizer failing_bp;
        failing_bp.set_bank(make_appliance_test_bank());
        failing_bp.set_infer_hook_for_test([](const float*, std::vector<float>&, std::vector<float>&,
                                              std::vector<float>&, std::string& err) {
            err = "infer_fail";
            return false;
        });

        SimClock clock;
        SlotRecordingTouch touch;
        SlotAwareOcr ocr;
        ocr.target_col = 1;
        ocr.target_row = 0;
        touch.on_click = [&](int x, int y) {
            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 4; ++c) {
                    if (std::abs(x - petit::portable_appliance_rois::kBackpackGridXs720[static_cast<std::size_t>(c)]) <= 15 &&
                        std::abs(y - petit::portable_appliance_rois::kBackpackGridYs720[static_cast<std::size_t>(r)]) <= 15) {
                        ocr.selected_col = c;
                        ocr.selected_row = r;
                    }
                }
            }
        };
        petit::TouchGuard guard(touch, petit::BackendCapability{});
        StaticFrames frames(frame);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::PortableApplianceConfig cfg{};
        cfg.allow_already_placed = false;
        cfg.max_scroll_pages = 1;
        const auto res = petit::deploy_portable_appliance(ctx, cfg, &failing_bp);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.placed_from_backpack);
        EXPECT_EQ(count_grid_clicks(touch.clicks, 0, 0), 1);
        EXPECT_EQ(count_grid_clicks(touch.clicks, 1, 0), 1);
    }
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
