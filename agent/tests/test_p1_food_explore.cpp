#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/six_pond.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/fishing/core/fishing_core.hpp"

namespace {

namespace fs = std::filesystem;

class FakeClock final : public petit::IClock {
public:
    double current_s = 10.0;
    double now_s() const override { return current_s; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) {
            current_s += seconds;
        }
    }
};

struct TouchEvent {
    std::string op;
    int contact = 0;
    int x = 0;
    int y = 0;
    double ts = 0.0;
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    FakeClock* clock = nullptr;
    std::vector<TouchEvent> events;
    std::vector<petit::Point> clicks;
    std::vector<int> short_click_holds;
    std::vector<int> keys;
    int click_calls = 0;

    bool touch_down(int contact, int x, int y, int) override {
        events.push_back({"down", contact, x, y, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        events.push_back({"move", contact, x, y, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool touch_up(int contact) override {
        events.push_back({"up", contact, 0, 0, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool click(int x, int y, int contact, int) override {
        ++click_calls;
        clicks.push_back({x, y});
        events.push_back({"click", contact, x, y, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool click_short(int x, int y, int hold_ms, int contact, int pressure) override {
        short_click_holds.push_back(hold_ms);
        return click(x, y, contact, pressure);
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int contact, int) override {
        events.push_back({"swipe_start", contact, x1, y1, clock ? clock->now_s() : 0.0});
        events.push_back({"swipe_end", contact, x2, y2, clock ? clock->now_s() : 0.0});
        return true;
    }
    bool click_key(int keycode) override {
        keys.push_back(keycode);
        events.push_back({"key", 0, keycode, 0, clock ? clock->now_s() : 0.0});
        return true;
    }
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

class LambdaOcr final : public petit::IOcrProvider {
public:
    explicit LambdaOcr(std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn_ ? fn_(frame, roi) : std::vector<petit::OcrHit>{};
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn_;
};

class AlwaysIdleHudProbe final : public petit::IHudProbe {
public:
    bool idle = true;
    bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
};

void blit_bgr(petit::Image& dst, const petit::Image& src, int ox, int oy) {
    for (int y = 0; y < src.height(); ++y) {
        const int dy = oy + y;
        if (dy < 0 || dy >= dst.height()) continue;
        for (int x = 0; x < src.width(); ++x) {
            const int dx = ox + x;
            if (dx < 0 || dx >= dst.width()) continue;
            const std::uint8_t* p = src.ptr(x, y);
            if (src.channels() >= 3) {
                dst.set_bgr(dx, dy, p[0], p[1], p[2]);
            } else {
                dst.set_bgr(dx, dy, p[0], p[0], p[0]);
            }
        }
    }
}

void stamp_zero_hunger(petit::Image& img, const petit::CoordMapper& mapper) {
    const petit::Rect hroi = mapper.bottom_anchored_roi("hunger_zero", 0);
    const int x0 = hroi.x + 14;
    const int y0 = hroi.y + 12;
    // 绘制 12x16 橙色空心 "0"（满足 BGR->HSV H∈[4,22], S>=135, V>=135 与中心空心几何）。
    img.fill_rect_bgr({x0, y0, 12, 3}, 15, 115, 245);
    img.fill_rect_bgr({x0, y0 + 13, 12, 3}, 15, 115, 245);
    img.fill_rect_bgr({x0, y0, 3, 16}, 15, 115, 245);
    img.fill_rect_bgr({x0 + 9, y0, 3, 16}, 15, 115, 245);
}

void stamp_mobile_food_disc(petit::Image& img, const petit::CoordMapper& mapper) {
    const petit::Rect slot = mapper.bottom_anchored_roi("food_slot", 0);
    const double cx = static_cast<double>(slot.x) + static_cast<double>(slot.w) * 0.5;
    const double cy = static_cast<double>(slot.y) + static_cast<double>(slot.h) * 0.5;
    const double r = 34.0 * mapper.scale();
    const double r2 = r * r;
    for (int y = std::max(0, slot.y); y < std::min(img.height(), slot.bottom()); ++y) {
        const double dy = static_cast<double>(y) - cy;
        for (int x = std::max(0, slot.x); x < std::min(img.width(), slot.right()); ++x) {
            const double dx = static_cast<double>(x) - cx;
            if (dx * dx + dy * dy <= r2) {
                img.set_bgr(x, y, 52, 56, 62);
            }
        }
    }
}

petit::Image make_low_stamina_toast_tpl() {
    petit::Image tpl(48, 22, 3);
    tpl.fill_bgr(55, 55, 55);
    tpl.fill_rect_bgr({8, 6, 6, 10}, 240, 240, 240);
    tpl.fill_rect_bgr({20, 6, 8, 10}, 240, 240, 240);
    tpl.fill_rect_bgr({34, 6, 6, 10}, 240, 240, 240);
    return tpl;
}

void stamp_low_stamina_toast(petit::Image& img, const petit::CoordMapper& mapper, const petit::Image& tpl) {
    img.fill_rect_bgr(mapper.roi("low_stamina_strip"), 55, 55, 55);
    const auto troi = mapper.roi("low_stamina_toast");
    blit_bgr(img, tpl, troi.x + 120, troi.y + 18);
}

petit::Image make_world_bg(int w = 1280, int h = 720) {
    petit::Image img(w, h, 3);
    img.fill_bgr(110, 145, 130);
    return img;
}

petit::Image make_dialogue_frame(int text_variant, bool with_choice_pill = false) {
    petit::Image img = make_world_bg();
    img.fill_rect_bgr({350, 528, 580, 168}, 212, 234, 236);
    if (text_variant == 0) {
        img.fill_rect_bgr({410, 570, 180, 16}, 45, 58, 76);
        img.fill_rect_bgr({410, 600, 120, 14}, 45, 58, 76);
    } else if (text_variant == 1) {
        // 模拟关窗 3% 轻度缩放 + 2px 平移回弹，保持相同两行字比例。
        img.fill_rect_bgr({412, 571, 175, 16}, 48, 60, 78);
        img.fill_rect_bgr({412, 600, 117, 14}, 48, 60, 78);
    } else {
        // 明显不同的新页面台词布局。
        img.fill_rect_bgr({580, 555, 240, 18}, 45, 58, 76);
        img.fill_rect_bgr({460, 625, 340, 18}, 45, 58, 76);
    }
    if (with_choice_pill) {
        img.fill_rect_bgr({700, 310, 220, 44}, 42, 46, 53);
        img.fill_rect_bgr({730, 326, 90, 12}, 235, 235, 235);
    }
    return img;
}

fs::path repo_res_720() {
    return fs::path(PETIT_REPO_RESOURCE_DIR);
}

fs::path repo_res_1080() {
    return fs::path(PETIT_REPO_RESOURCE_1080P_DIR);
}

} // namespace

// 1. 验证 720P/1080P 实机无损 food_bag_* 模板加载与 detect_food_bag_open 正负样本精准区分。
PETIT_TEST(P1FoodBagTemplatesPngLoaderAndDetection) {
    const fs::path res720 = repo_res_720();
    const fs::path res1080 = repo_res_1080();

    auto tab720 = petit::load_png_file(res720 / "image/exploration/food_bag_tab.png");
    auto slot720 = petit::load_png_file(res720 / "image/exploration/food_bag_slot.png");
    auto rem720 = petit::load_png_file(res720 / "image/exploration/food_bag_remove.png");
    auto port720 = petit::load_png_file(res720 / "image/exploration/food_portable_entry.png");
    EXPECT_TRUE(tab720.ok() && tab720.value.channels() == 3 && tab720.value.width() == 56 && tab720.value.height() == 56);
    EXPECT_TRUE(slot720.ok() && slot720.value.channels() == 3 && slot720.value.width() == 84 && slot720.value.height() == 84);
    EXPECT_TRUE(rem720.ok() && rem720.value.channels() == 3 && rem720.value.width() == 34 && rem720.value.height() == 24);
    EXPECT_TRUE(port720.ok() && port720.value.channels() == 3 && port720.value.width() == 66 && port720.value.height() == 66);

    auto tab1080 = petit::load_png_file(res1080 / "image/exploration/food_bag_tab.png");
    auto slot1080 = petit::load_png_file(res1080 / "image/exploration/food_bag_slot.png");
    auto rem1080 = petit::load_png_file(res1080 / "image/exploration/food_bag_remove.png");
    auto port1080 = petit::load_png_file(res1080 / "image/exploration/food_portable_entry.png");
    EXPECT_TRUE(tab1080.ok() && tab1080.value.width() == 84 && tab1080.value.height() == 84);
    EXPECT_TRUE(slot1080.ok() && slot1080.value.width() == 126 && slot1080.value.height() == 126);
    EXPECT_TRUE(rem1080.ok() && rem1080.value.width() == 51 && rem1080.value.height() == 36);
    EXPECT_TRUE(port1080.ok() && port1080.value.width() == 99 && port1080.value.height() == 99);

    petit::ResourceResolver resolver720(res720, {});
    petit::FoodVision fv;
    const auto load_res = fv.load_from_resolver(resolver720);
    EXPECT_TRUE(load_res.ok() && load_res.value);
    EXPECT_TRUE(fv.has_food_bag_templates());
    EXPECT_TRUE(fv.has_food_portable_entry_template());

    petit::CoordMapper mapper(1280, 720);

    // 正样本 1：便携餐食包（消耗品页签 + 左下餐食槽）
    {
        petit::Image f = make_world_bg();
        blit_bgr(f, tab720.value, 1186, 166);
        blit_bgr(f, slot720.value, 215, 550);
        const auto hit = fv.detect_food_bag_open(f.view(), mapper);
        EXPECT_TRUE(hit.is_portable_food_bag());
        EXPECT_TRUE(hit.tab_score >= 0.95);
        EXPECT_TRUE(hit.slot_score >= 0.95);
        EXPECT_EQ(hit.close_pt, (petit::Point{1212, 46}));
        EXPECT_FALSE(fv.is_quick_food_slot_visible(f.view(), mapper));
    }

    // 正样本 2：便携餐食包全满槽（消耗品页签 + 橙色移除钮，无空叉勺槽）
    {
        petit::Image f = make_world_bg();
        blit_bgr(f, tab720.value, 1186, 166);
        blit_bgr(f, rem720.value, 176, 545);
        const auto hit = fv.detect_food_bag_open(f.view(), mapper);
        EXPECT_TRUE(hit.is_portable_food_bag());
        EXPECT_TRUE(hit.remove_score >= 0.95);
        EXPECT_TRUE(hit.remove_orange_ratio >= 0.25);
    }

    // 负样本 1：去橙色灰白横杠不得误触发便携餐食包
    {
        petit::Image f = make_world_bg();
        blit_bgr(f, tab720.value, 1186, 166);
        petit::Image gray_rem = petit::to_gray8(rem720.value.view());
        blit_bgr(f, gray_rem, 176, 545);
        const auto hit = fv.detect_food_bag_open(f.view(), mapper);
        EXPECT_FALSE(hit.is_portable_food_bag());
        EXPECT_FALSE(hit.is_any_bag_open());
    }

    // 正样本 3：普通背包（消耗品页签 + 左下 (68,646) 便携餐食包入口），严禁与便携餐食包混淆
    {
        petit::Image f = make_world_bg();
        blit_bgr(f, tab720.value, 1186, 166);
        blit_bgr(f, port720.value, 36, 614);
        const auto hit = fv.detect_food_bag_open(f.view(), mapper);
        EXPECT_FALSE(hit.is_portable_food_bag());
        EXPECT_TRUE(hit.is_regular_bag_entry());
        EXPECT_TRUE(hit.portable_entry_score >= 0.95);
        EXPECT_EQ(hit.portable_entry_pt, (petit::Point{68, 646}));
    }

    // 负样本 2：纯大世界 & 仅有左下餐食槽无消耗品页签 -> None
    {
        petit::Image world = make_world_bg();
        EXPECT_FALSE(fv.detect_food_bag_open(world.view(), mapper).is_any_bag_open());
        blit_bgr(world, slot720.value, 215, 550);
        EXPECT_FALSE(fv.detect_food_bag_open(world.view(), mapper).is_any_bag_open());
    }

    // 1080P 帧与 1080P 模板跨分辨率校验
    {
        petit::CoordMapper mapper1080(1920, 1080);
        petit::Image f1080 = make_world_bg(1920, 1080);
        blit_bgr(f1080, tab1080.value, 1779, 249);
        blit_bgr(f1080, slot1080.value, 322, 825);
        const auto hit1080 = fv.detect_food_bag_open(f1080.view(), mapper1080);
        EXPECT_TRUE(hit1080.is_portable_food_bag());
    }
}

// 2. 验证 #545/#582：单轮多次关闭只计 1 次误开、连续 3 次误开熔断、连续 2 次恢复重置计数、普通背包安全退出。
PETIT_TEST(P1FoodBagBackoffCircuitAndSingleRoundSingleCredit) {
    // 2A. 纯状态机验证：连续 3 次熔断 + 单次恢复不重置 + 连续 2 次恢复重置
    {
        petit::FoodBagBackoff bo(3);
        EXPECT_FALSE(bo.paused());
        EXPECT_FALSE(bo.record_opening());
        EXPECT_EQ(bo.openings(), 1);
        EXPECT_FALSE(bo.observe_recovery(true)); // 仅 1 次恢复不重置
        EXPECT_EQ(bo.openings(), 1);
        EXPECT_FALSE(bo.observe_recovery(false)); // 中断恢复清零连续计数
        EXPECT_EQ(bo.recovered_streak(), 0);
        EXPECT_FALSE(bo.observe_recovery(true));
        EXPECT_TRUE(bo.observe_recovery(true)); // 连续 2 次恢复 -> 重置
        EXPECT_EQ(bo.openings(), 0);

        EXPECT_FALSE(bo.record_opening());
        EXPECT_FALSE(bo.record_opening());
        EXPECT_TRUE(bo.record_opening()); // 第 3 次首次熔断告警
        EXPECT_TRUE(bo.paused());
        EXPECT_FALSE(bo.record_opening()); // 重复调用不重复触发首次告警
    }

    const fs::path res720 = repo_res_720();
    auto tab720 = petit::load_png_file(res720 / "image/exploration/food_bag_tab.png").value;
    auto slot720 = petit::load_png_file(res720 / "image/exploration/food_bag_slot.png").value;
    auto port720 = petit::load_png_file(res720 / "image/exploration/food_portable_entry.png").value;

    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision food;
    food.set_food_bag_tab_template(tab720);
    food.set_food_bag_slot_template(slot720);
    food.set_food_portable_entry_template(port720);

    auto make_hungry_world = [&]() {
        petit::Image img = make_world_bg();
        stamp_mobile_food_disc(img, mapper);
        stamp_zero_hunger(img, mapper);
        return img;
    };
    auto make_restored_world = [&]() {
        petit::Image img = make_world_bg();
        stamp_mobile_food_disc(img, mapper);
        return img;
    };
    auto make_portable_bag = [&]() {
        petit::Image img = make_world_bg();
        blit_bgr(img, tab720, 1186, 166);
        blit_bgr(img, slot720, 215, 550);
        return img;
    };
    auto make_regular_bag = [&]() {
        petit::Image img = make_world_bg();
        blit_bgr(img, tab720, 1186, 166);
        blit_bgr(img, port720, 36, 614);
        return img;
    };

    // 2B. 单轮内需要 2 次点击右上 X 才能关闭便携餐食包 -> 对 backoff 仅计 1 次误开！
    {
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);

        int close_clicks = 0;
        bool eat_clicked = false;
        LambdaFrameSource frames([&]() {
            close_clicks = 0;
            eat_clicked = false;
            for (const auto& pt : touch_be.clicks) {
                if (pt.x == 1165 && pt.y == 257) eat_clicked = true;
                if (pt.x == 1212 && pt.y == 46) ++close_clicks;
            }
            if (!eat_clicked) return make_hungry_world();
            // 需点 2 次关闭 X 才退出便携餐食包
            if (close_clicks < 2) return make_portable_bag();
            return make_hungry_world();
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{};
        cfg.max_eat_attempts = 1; // 单轮点击验证
        const auto res = petit::run_auto_eat(ctx, cfg);
        EXPECT_TRUE(res.food_bag_misopened);
        EXPECT_FALSE(res.food_bag_circuit_broken);
        EXPECT_EQ(close_clicks, 2);
        EXPECT_EQ(food.bag_backoff().openings(), 1);
    }

    // 2C. 普通背包（含左下便携入口）也能安全识别退出并计为第 2 次误开；第 3 次误开立即触发熔断并输出告警。
    {
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);
        std::vector<std::string> logs;

        LambdaFrameSource frames_reg([&]() {
            int closes = 0;
            bool ate = false;
            for (const auto& pt : touch_be.clicks) {
                if (pt.x == 1165 && pt.y == 257) ate = true;
                if (pt.x == 1212 && pt.y == 46) ++closes;
            }
            if (!ate) return make_hungry_world();
            if (closes < 1) return make_regular_bag();
            return make_hungry_world();
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames_reg;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::AutoEatConfig cfg{};
        cfg.max_eat_attempts = 1;
        const auto r2 = petit::run_auto_eat(ctx, cfg);
        EXPECT_TRUE(r2.food_bag_misopened);
        EXPECT_EQ(food.bag_backoff().openings(), 2);
        EXPECT_FALSE(food.bag_backoff().paused());

        // 第 3 次误开触发熔断
        touch_be.clicks.clear();
        LambdaFrameSource frames_3rd([&]() {
            int closes = 0;
            bool ate = false;
            for (const auto& pt : touch_be.clicks) {
                if (pt.x == 1165 && pt.y == 257) ate = true;
                if (pt.x == 1212 && pt.y == 46) ++closes;
            }
            if (!ate) return make_hungry_world();
            if (closes < 1) return make_portable_bag();
            return make_hungry_world();
        });
        ctx.frames = &frames_3rd;
        const auto r3 = petit::run_auto_eat(ctx, cfg);
        EXPECT_EQ(r3.outcome, petit::EatOutcome::CircuitBroken);
        EXPECT_TRUE(r3.food_bag_circuit_broken);
        EXPECT_EQ(food.bag_backoff().openings(), 3);
        EXPECT_TRUE(food.bag_backoff().paused());
        bool saw_circuit_warn = false;
        for (const auto& l : logs) {
            if (l.find("连续 3 次") != std::string::npos && l.find("熔断") != std::string::npos) {
                saw_circuit_warn = true;
            }
        }
        EXPECT_TRUE(saw_circuit_warn);

        // 第 4 轮调用应直接被熔断短路，0 点击。
        const int before_clicks = touch_be.click_calls;
        const auto r4 = petit::run_auto_eat(ctx, cfg);
        EXPECT_EQ(r4.outcome, petit::EatOutcome::CircuitBroken);
        EXPECT_TRUE(r4.food_bag_circuit_broken);
        EXPECT_EQ(touch_be.click_calls, before_clicks);
    }

    // 2D. 连续 2 次成功吃食恢复体力后自动重置误开计数。
    {
        food.reset_bag_backoff();
        EXPECT_FALSE(food.bag_backoff().record_opening());
        EXPECT_EQ(food.bag_backoff().openings(), 1);

        for (int round = 0; round < 2; ++round) {
            FakeClock clock;
            RecordingTouch touch_be;
            touch_be.clock = &clock;
            petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
            LambdaOcr ocr(nullptr);
            LambdaFrameSource frames([&]() {
                return (touch_be.click_calls == 0) ? make_hungry_world() : make_restored_world();
            });
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.ocr = &ocr;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.food = &food;

            const auto ok_res = petit::run_auto_eat(ctx, petit::AutoEatConfig{});
            EXPECT_EQ(ok_res.outcome, petit::EatOutcome::AteRestored);
            if (round == 0) {
                EXPECT_EQ(food.bag_backoff().openings(), 1);
            } else {
                EXPECT_EQ(food.bag_backoff().openings(), 0);
            }
        }
    }
}

// 3. 验证移动端挥斧/挥工具期间快捷食物槽动态隐藏特性：不误判食物耗尽、不误开背包、重现后可正常吃食。
PETIT_TEST(P1MobileAxeSwingHiddenFoodSlotGuard) {
    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision food;
    const petit::Image toast_tpl = make_low_stamina_toast_tpl();
    food.set_no_stamina_template(toast_tpl);
    const auto empty_tpl = petit::load_png_file(repo_res_720() / "image/exploration/food_empty.png");
    EXPECT_TRUE(empty_tpl.ok());
    food.set_empty_slot_template(empty_tpl.value);

    // 3A. 挥斧隐藏帧（仅顶部低体力吐司，右侧快捷槽完全隐藏）
    {
        petit::Image swing_hidden = make_world_bg();
        stamp_low_stamina_toast(swing_hidden, mapper, toast_tpl);
        EXPECT_FALSE(food.is_quick_food_slot_visible(swing_hidden.view(), mapper));
        const auto st = food.inspect(swing_hidden.view(), mapper);
        EXPECT_TRUE(st.low_stamina_toast);
        EXPECT_FALSE(st.food_slot_visible);
        EXPECT_FALSE(st.hud_visible);
        EXPECT_TRUE(st.food_configured); // 绝不能误判为食物耗尽

        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);
        LambdaFrameSource frames([&]() { return swing_hidden.clone(); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{};
        cfg.slot_reappear_timeout_s = 0.45;
        const auto res = petit::run_auto_eat(ctx, cfg);
        EXPECT_EQ(res.outcome, petit::EatOutcome::NotNeeded);
        EXPECT_TRUE(res.slot_hidden_deferred);
        EXPECT_EQ(touch_be.click_calls, 0);
        EXPECT_EQ(food.bag_backoff().openings(), 0);
    }

    // 3B. 挥斧隐藏 0.30s 后收招快捷食物槽重现 -> 正常等待并成功吃食恢复。
    {
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);
        const double start_t = clock.now_s();
        LambdaFrameSource frames([&]() {
            petit::Image img = make_world_bg();
            if (touch_be.click_calls == 0) {
                stamp_low_stamina_toast(img, mapper, toast_tpl);
                if ((clock.now_s() - start_t) >= 0.30) {
                    stamp_mobile_food_disc(img, mapper);
                    stamp_zero_hunger(img, mapper);
                }
            } else {
                stamp_mobile_food_disc(img, mapper);
            }
            return img;
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{};
        cfg.slot_reappear_timeout_s = 1.0;
        const auto res = petit::run_auto_eat(ctx, cfg);
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_FALSE(res.slot_hidden_deferred);
        EXPECT_EQ(res.attempts, 1);
    }
}

// 4. 验证拾取细分开关、黑白名单、tap/hold/step_forward 触发模式及探索伴随吃食第 2 次延长冷却/互斥保护。
PETIT_TEST(P1ExplorePickupModesFiltersAndAssistCooldown) {
    // 4A. 细分拾取开关与黑白名单防呆（对齐 Exploration.json）
    {
        petit::PickupFilterConfig pc{};
        pc.allow_pick = true;
        pc.allow_harvest = false;
        pc.allow_snowball = false;
        pc.allow_open = false;
        pc.block_snowball = true;
        EXPECT_TRUE(petit::is_pickup_text_allowed("拾取", pc));
        EXPECT_TRUE(petit::is_pickup_text_allowed("采集贝壳", pc));
        EXPECT_FALSE(petit::is_pickup_text_allowed("采摘", pc));
        EXPECT_FALSE(petit::is_pickup_text_allowed("拾取雪球", pc));
        EXPECT_FALSE(petit::is_pickup_text_allowed("打开", pc));
        EXPECT_FALSE(petit::is_pickup_text_allowed("打开冰箱", pc));

        pc.allow_harvest = true;
        EXPECT_TRUE(petit::is_pickup_text_allowed("采摘", pc));
        pc.allow_snowball = true;
        EXPECT_TRUE(petit::is_pickup_text_allowed("拾取雪球", pc));
        pc.allow_open = true;
        EXPECT_TRUE(petit::is_pickup_text_allowed("打开", pc));
        EXPECT_FALSE(petit::is_pickup_text_allowed("打开冰箱", pc)); // 严格精确匹配「打开」

        // 黑名单优先级高于白名单与子开关，且支持空格/逗号/顿号分隔。
        pc.extra_whitelist = petit::split_keyword_list("清扫 查收，拾取铃铛");
        pc.extra_blacklist = petit::split_keyword_list("清扫 拾取雪球");
        EXPECT_TRUE(petit::is_pickup_text_allowed("查收", pc));
        EXPECT_TRUE(petit::is_pickup_text_allowed("拾取铃铛", pc));
        EXPECT_FALSE(petit::is_pickup_text_allowed("清扫", pc));
        EXPECT_FALSE(petit::is_pickup_text_allowed("拾取雪球", pc));
    }

    // 4B. 配置 JSON 完整透传校验
    {
        const auto ecfg = petit::ExplorationAssistConfig::from_json(
            R"({"pickup_mode":"step_forward","allow_pick":true,"allow_harvest":false,"allow_snowball":true,"allow_open":true,"pickup_whitelist":"清扫","pickup_blacklist":"杂草","pause_on_choice":false,"dialogue_skip_npc_menu":true,"dialogue_choice_blacklist":"自定义禁用"})");
        EXPECT_EQ(ecfg.pickup_mode, std::string("step_forward"));
        EXPECT_TRUE(ecfg.pickup_allow_pick);
        EXPECT_FALSE(ecfg.pickup_allow_harvest);
        EXPECT_TRUE(ecfg.pickup_allow_snowball);
        EXPECT_FALSE(ecfg.block_snowball);
        EXPECT_TRUE(ecfg.pickup_allow_open);
        EXPECT_EQ(ecfg.pickup_whitelist, std::string("清扫"));
        EXPECT_EQ(ecfg.pickup_blacklist, std::string("杂草"));
        EXPECT_FALSE(ecfg.pause_on_choice);
        EXPECT_TRUE(ecfg.dialogue_skip_npc_menu);
        EXPECT_EQ(ecfg.dialogue_choice_blacklist, std::string("自定义禁用"));

        const auto pcfg = petit::AutoPickupConfig::from_json(
            R"({"pickup_mode":"hold","allow_pick":false,"allow_harvest":true,"allow_snowball":false,"allow_open":true,"whitelist":"查收","blacklist":"雪球"})");
        EXPECT_EQ(pcfg.pickup_mode, std::string("hold"));
        EXPECT_FALSE(pcfg.allow_pick);
        EXPECT_TRUE(pcfg.allow_harvest);
        EXPECT_FALSE(pcfg.allow_snowball);
        EXPECT_TRUE(pcfg.block_snowball);
        EXPECT_TRUE(pcfg.allow_open);
    }

    petit::CoordMapper mapper(1280, 720);
    auto run_mode_test = [&](const std::string& mode, std::vector<TouchEvent>& out_events, int& out_pickups) {
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames([&]() { return make_world_bg(); });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"拾取", {760, 400, 80, 32}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::AutoPickupConfig pcfg{};
        pcfg.pickup_mode = mode;
        pcfg.max_ticks = 1;
        const auto res = petit::run_auto_pickup(ctx, pcfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(guard.active_count(), 0);
        out_events = touch_be.events;
        out_pickups = res.pickups;
    };

    // 4C. tap 模式：单次短点 click
    {
        std::vector<TouchEvent> evs;
        int cnt = 0;
        run_mode_test("tap", evs, cnt);
        EXPECT_EQ(cnt, 1);
        EXPECT_EQ(evs.size(), std::size_t{1});
        EXPECT_EQ(evs[0].op, std::string("click"));
    }

    // 4D. hold 模式：长按采集花卉 ~0.65s
    {
        std::vector<TouchEvent> evs;
        int cnt = 0;
        run_mode_test("hold", evs, cnt);
        EXPECT_EQ(cnt, 1);
        double down_t = -1.0, up_t = -1.0;
        for (const auto& e : evs) {
            if (e.op == "down" && down_t < 0.0) down_t = e.ts;
            if (e.op == "up") up_t = e.ts;
        }
        EXPECT_TRUE(down_t >= 0.0 && up_t >= 0.0);
        EXPECT_TRUE((up_t - down_t) >= 0.60);
    }

    // 4E. step_forward 模式：长按拾取 -> 摇杆前推 ~0.22s -> 再长按拾取
    {
        std::vector<TouchEvent> evs;
        int cnt = 0;
        run_mode_test("step_forward", evs, cnt);
        EXPECT_EQ(cnt, 1);
        int pickup_downs = 0;
        bool saw_joystick_forward = false;
        const petit::Point stick_center = mapper.point("joystick_center");
        for (const auto& e : evs) {
            if (e.op == "down" && std::abs(e.x - 800) <= 10 && std::abs(e.y - 416) <= 10) {
                ++pickup_downs;
            }
            if ((e.op == "move" || e.op == "down") &&
                std::abs(e.x - stick_center.x) <= 20 && e.y < stick_center.y - 20) {
                saw_joystick_forward = true;
            }
        }
        EXPECT_EQ(pickup_downs, 2);
        EXPECT_TRUE(saw_joystick_forward);
    }

    // 4F. 探索伴随吃食第 2 次误开延长冷却（4.2s）+ 第 3 次误开熔断
    {
        auto tab720 = petit::load_png_file(repo_res_720() / "image/exploration/food_bag_tab.png").value;
        auto slot720 = petit::load_png_file(repo_res_720() / "image/exploration/food_bag_slot.png").value;
        petit::FoodVision food;
        food.set_food_bag_tab_template(tab720);
        food.set_food_bag_slot_template(slot720);
        AlwaysIdleHudProbe hud;
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);

        // 每次点击 eat_button 后弹一次便携餐食包，点一次关闭 X 回到饥饿大世界。
        int eat_clicks_seen = 0;
        int close_clicks_seen = 0;
        std::vector<double> eat_trigger_times;
        LambdaFrameSource frames([&]() {
            int ec = 0, cc = 0;
            for (const auto& e : touch_be.events) {
                if (e.op == "click" && e.x == 1165 && e.y == 257) ++ec;
                if (e.op == "click" && e.x == 1212 && e.y == 46) ++cc;
            }
            if (ec > eat_clicks_seen) {
                eat_trigger_times.push_back(clock.now_s());
                eat_clicks_seen = ec;
            }
            close_clicks_seen = cc;
            if (ec > cc) {
                petit::Image bag = make_world_bg();
                blit_bgr(bag, tab720, 1186, 166);
                blit_bgr(bag, slot720, 215, 550);
                return bag;
            }
            petit::Image img = make_world_bg();
            stamp_mobile_food_disc(img, mapper);
            stamp_zero_hunger(img, mapper);
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;
        ctx.hud_probe = &hud;

        petit::ExplorationAssistConfig ecfg{};
        ecfg.enable_rhythm = false;
        ecfg.enable_dialogue = false;
        ecfg.enable_auto_eat = true;
        ecfg.enable_auto_reel = false;
        ecfg.enable_pickup = false;
        ecfg.enable_auto_jump = false;
        ecfg.enable_tongs = false;
        ecfg.enable_bug_catch = false;
        ecfg.enable_cooking = false;
        ecfg.max_ticks = 90;

        const auto er = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_TRUE(er.ok);
        EXPECT_TRUE(er.food_bag_circuit_broken);
        EXPECT_TRUE(food.bag_backoff().paused());
        EXPECT_EQ(food.bag_backoff().openings(), 3);
        EXPECT_TRUE(er.food_bag_misopens >= 3);
        EXPECT_TRUE(eat_trigger_times.size() >= 3);
        // 第 2 次误开到第 3 次尝试必须经过延长冷却（>= 4.0s）。
        EXPECT_TRUE((eat_trigger_times.back() - eat_trigger_times[eat_trigger_times.size() - 2]) >= 3.8);
    }
}

// 5. 验证 #333 自动对话关窗 150ms 防回弹与 #224/#300 敏感/功能对话选项黑名单。
PETIT_TEST(P1DialogueRebound150msAndChoiceBlacklist) {
    petit::CoordMapper mapper(1280, 720);

    // 5A. 缩放无关墨迹签名 & 150ms 关窗防回弹状态机
    {
        const petit::Image page1 = make_dialogue_frame(0);
        const petit::Image page1_bounce = make_dialogue_frame(1); // 3% 缩放 + 2px 抖动回弹
        const petit::Image page2 = make_dialogue_frame(2);        // 新一页台词

        const auto sig1 = petit::DialogueDetector::compute_bubble_ink_signature(page1.view(), mapper);
        const auto sig1_b = petit::DialogueDetector::compute_bubble_ink_signature(page1_bounce.view(), mapper);
        const auto sig2 = petit::DialogueDetector::compute_bubble_ink_signature(page2.view(), mapper);
        EXPECT_TRUE(sig1.valid && sig1_b.valid && sig2.valid);
        EXPECT_FALSE(petit::DialogueDetector::bubble_ink_changed(sig1, sig1_b));
        EXPECT_TRUE(petit::DialogueDetector::bubble_ink_changed(sig1, sig2));

        petit::DialogueReboundGuard rg;
        EXPECT_FALSE(rg.should_block_advance(petit::DialogueKind::Typing, 10.00, sig1));
        rg.on_advanced(petit::DialogueKind::Typing, 10.00, sig1);
        // 同句回弹被拦截
        EXPECT_TRUE(rg.should_block_advance(petit::DialogueKind::Typing, 10.08, sig1_b));
        // 气泡在 10.10s 关窗消失 -> 150ms 内（10.15s / 10.22s）哪怕闪现新帧也强制拦截！
        rg.on_bubble_absent(10.10);
        EXPECT_TRUE(rg.in_close_rebound_window(10.15));
        EXPECT_TRUE(rg.should_block_advance(petit::DialogueKind::Typing, 10.15, sig2));
        EXPECT_TRUE(rg.should_block_advance(petit::DialogueKind::Teardrop, 10.22, sig2));
        // 超过 150ms（10.26s）后新文本正常放行
        EXPECT_FALSE(rg.in_close_rebound_window(10.26));
        EXPECT_FALSE(rg.should_block_advance(petit::DialogueKind::Typing, 10.26, sig2));
    }

    // 5B. #224/#300 内置与自定义敏感/功能对话选项黑名单匹配
    {
        const auto bl = petit::build_dialogue_choice_blacklist(true, "自定义禁点，危险操作");
        EXPECT_TRUE(petit::match_dialogue_choice_blacklist({"去星空街市"}, bl).has_value());
        EXPECT_TRUE(petit::match_dialogue_choice_blacklist({"聊·一·聊！"}, bl).has_value());
        EXPECT_TRUE(petit::match_dialogue_choice_blacklist({"给友邻送礼"}, bl).has_value());
        EXPECT_TRUE(petit::match_dialogue_choice_blacklist({"自定义禁点"}, bl).has_value());
        EXPECT_FALSE(petit::match_dialogue_choice_blacklist({"我明白了", "继续听下去"}, bl).has_value());
    }

    // 5C. 端到端 run_auto_dialogue：敏感选项命中黑名单立即暂停，普通剧情选项正常自动点击
    {
        petit::DialogueDetector dd;
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames([&]() { return make_dialogue_frame(0, /*with_choice_pill=*/true); });
        LambdaOcr ocr_blocked([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"去星空街市", {720, 316, 160, 32}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr_blocked;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto cfg = petit::AutoDialogueConfig::from_json(
            R"({"pause_on_choice":false,"skip_npc_menu":true,"choice_blacklist":"特殊禁点"})");
        const auto res_blk = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res_blk.reason, petit::DialogueStopReason::PausedOnChoice);
        EXPECT_EQ(res_blk.taps, 0);

        // 普通剧情选项 -> 连续两帧胶囊位置稳定后再点击推进 1 次后结束
        int step = 0;
        LambdaFrameSource frames_safe([&]() {
            ++step;
            return (step <= 2) ? make_dialogue_frame(0, /*with_choice_pill=*/true) : make_world_bg();
        });
        LambdaOcr ocr_safe([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"我明白了", {720, 316, 120, 32}, 0.99}};
        });
        ctx.frames = &frames_safe;
        ctx.ocr = &ocr_safe;
        const auto res_ok = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res_ok.reason, petit::DialogueStopReason::Completed);
        EXPECT_EQ(res_ok.taps, 1);
    }

    // 5D. 端到端 run_exploration_assist：严格触发 150ms 关窗防回弹（rebound_blocked>=1）+ 敏感选项黑名单拦截
    {
        petit::DialogueDetector dd;
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

        // 帧 1 (t=10.0): 台词 -> 点击推进 (last_dlg_t=10.0)；
        // 帧 2..4 (t=10.1..10.3): 同句仍在展示（让距上次推进已超过 Typing 冷却 0.30s）；
        // 帧 5 (t=10.4): 气泡关窗消失（启动 closing_since_s=10.4 的 150ms 防回弹窗）；
        // 帧 6 (t=10.5): 仅过 100ms (<150ms) 回弹重现新帧 -> 必须命中 dlg_rebound 拦截且 dialogue_rebound_blocked>=1！
        // 帧 7+: 含「送礼」黑名单的选项胶囊 -> 稳定后被黑名单拦截。
        int idx = 0;
        LambdaFrameSource frames([&]() {
            ++idx;
            if (idx <= 4) return make_dialogue_frame(0);
            if (idx == 5) return make_world_bg();
            if (idx == 6) return make_dialogue_frame(2); // 关窗后 +100ms (<150ms)，且距 last_dlg_t 0.50s > cd(0.30s)
            return make_dialogue_frame(2, /*with_choice_pill=*/true);
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"送礼", {720, 316, 80, 32}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::ExplorationAssistConfig ecfg{};
        ecfg.enable_rhythm = false;
        ecfg.enable_dialogue = true;
        ecfg.enable_auto_eat = false;
        ecfg.enable_auto_reel = false;
        ecfg.enable_pickup = false;
        ecfg.enable_auto_jump = false;
        ecfg.enable_tongs = false;
        ecfg.enable_bug_catch = false;
        ecfg.enable_cooking = false;
        ecfg.pause_on_choice = false;
        ecfg.dialogue_skip_npc_menu = true;
        ecfg.max_ticks = 14;

        const auto er = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_TRUE(er.ok);
        EXPECT_EQ(er.dialogue_actions, 1); // 仅第 1 帧正常推进 1 次，回弹与敏感选项均被拦截
        EXPECT_TRUE(er.dialogue_rebound_blocked >= 1);
        EXPECT_TRUE(er.dialogue_choice_blocked >= 1);
    }
}

// 6. 对抗审计定向回归：max_eat_attempts=2 跨 attempt 二次误开仍关闭、吐司消退与单次成功不误重置 #582、
//    Typing 吞帧/三点后有界解死锁、手点关窗 150ms 防回弹、run_auto_dialogue 选项滑入首帧防绕过。
PETIT_TEST(P1AuditRegressionsBagRetryToastNoResetAndDialogueUnlock) {
    petit::CoordMapper mapper(1280, 720);
    const fs::path res720 = repo_res_720();
    const auto tab720 = petit::load_png_file(res720 / "image/exploration/food_bag_tab.png").value;
    const auto slot720 = petit::load_png_file(res720 / "image/exploration/food_bag_slot.png").value;
    const petit::Image toast_tpl = make_low_stamina_toast_tpl();

    auto make_portable_bag = [&]() {
        petit::Image img = make_world_bg();
        blit_bgr(img, tab720, 1186, 166);
        blit_bgr(img, slot720, 215, 550);
        return img;
    };
    auto make_hungry_world = [&]() {
        petit::Image img = make_world_bg();
        stamp_mobile_food_disc(img, mapper);
        stamp_zero_hunger(img, mapper);
        return img;
    };

    // 6A. [HIGH 1] 默认 max_eat_attempts=2：attempt=0 误开且需 2 次 X 才关闭，attempt=1 再点又误开，
    //     必须仍正常发送关闭 X（绝不 0 点击遗留背包），且整轮对 backoff 严格只计 1 次误开！
    {
        petit::FoodVision food;
        food.set_food_bag_tab_template(tab720);
        food.set_food_bag_slot_template(slot720);
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);

        // 第 1 次点击 eat_button 后需 2 次 X 关包；第 2 次点击 eat_button 后需 1 次 X 关包。
        LambdaFrameSource frames([&]() {
            int eats = 0;
            int closes = 0;
            for (const auto& pt : touch_be.clicks) {
                if (pt.x == 1165 && pt.y == 257) ++eats;
                if (pt.x == 1212 && pt.y == 46) ++closes;
            }
            if (eats == 1 && closes < 2) return make_portable_bag();
            if (eats >= 2 && closes < 3) return make_portable_bag();
            return make_hungry_world();
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{}; // 默认 max_eat_attempts = 2
        EXPECT_EQ(cfg.max_eat_attempts, 2);
        const auto res = petit::run_auto_eat(ctx, cfg);
        EXPECT_TRUE(res.food_bag_misopened);
        EXPECT_EQ(res.attempts, 2);
        int total_close_clicks = 0;
        for (const auto& pt : touch_be.clicks) {
            if (pt.x == 1212 && pt.y == 46) ++total_close_clicks;
        }
        // attempt=0 关 2 次 + attempt=1 关 1 次 = 3 次，确认二次误开没有遗留背包；
        // 同时单轮只计 1 次误开！
        EXPECT_EQ(total_close_clicks, 3);
        EXPECT_EQ(food.bag_backoff().openings(), 1);
    }

    // 6B. [HIGH 2] 探索伴随模式：短时 low_stamina_toast 自然消退 + 连续空闲轮询绝不重置 #582 计数；
    //     且单次成功恢复体力 + 连续空闲轮询也绝不误重置，必须连续 2 次真实恢复才清零！
    {
        petit::FoodVision food;
        food.set_food_bag_tab_template(tab720);
        food.set_food_bag_slot_template(slot720);
        food.set_no_stamina_template(toast_tpl);
        AlwaysIdleHudProbe hud;
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);

        // 场景：先由低体力吐司触发误开背包（openings=1），随后吐司自然消退并在大世界空闲 15 拍（>1.5s）。
        int idle_after_close = 0;
        LambdaFrameSource frames([&]() {
            int eats = 0;
            int closes = 0;
            for (const auto& pt : touch_be.clicks) {
                if (pt.x == 1165 && pt.y == 257) ++eats;
                if (pt.x == 1212 && pt.y == 46) ++closes;
            }
            if (eats > closes) return make_portable_bag();
            if (eats == 0) {
                petit::Image img = make_world_bg();
                stamp_mobile_food_disc(img, mapper);
                stamp_low_stamina_toast(img, mapper, toast_tpl);
                return img;
            }
            ++idle_after_close;
            petit::Image img = make_world_bg();
            stamp_mobile_food_disc(img, mapper);
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;
        ctx.hud_probe = &hud;

        petit::ExplorationAssistConfig ecfg{};
        ecfg.enable_rhythm = false;
        ecfg.enable_dialogue = false;
        ecfg.enable_auto_eat = true;
        ecfg.enable_auto_reel = false;
        ecfg.enable_pickup = false;
        ecfg.enable_auto_jump = false;
        ecfg.enable_tongs = false;
        ecfg.enable_bug_catch = false;
        ecfg.enable_cooking = false;
        ecfg.max_ticks = 20;

        const auto er1 = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_TRUE(er1.ok);
        EXPECT_TRUE(idle_after_close >= 10);
        // 吐司自然消退后空闲多拍，误开计数必须仍保持 1，绝不被 200ms 空闲轮询清零！
        EXPECT_EQ(food.bag_backoff().openings(), 1);

        // 再做 1 次真实成功吃食 + 15 拍空闲 -> recovered_streak=1，openings 仍须为 1（单次成功不重置）。
        touch_be.clicks.clear();
        touch_be.click_calls = 0;
        LambdaFrameSource frames_one_ok([&]() {
            if (touch_be.click_calls == 0) return make_hungry_world();
            petit::Image img = make_world_bg();
            stamp_mobile_food_disc(img, mapper);
            return img;
        });
        ctx.frames = &frames_one_ok;
        const auto er2 = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_TRUE(er2.ok);
        EXPECT_EQ(er2.eat_actions, 1);
        EXPECT_EQ(food.bag_backoff().openings(), 1);
        EXPECT_EQ(food.bag_backoff().recovered_streak(), 1);

        // 第 2 次真实成功吃食 -> 连续 2 次恢复，正式重置 openings=0！
        touch_be.clicks.clear();
        touch_be.click_calls = 0;
        const auto er3 = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_TRUE(er3.ok);
        EXPECT_EQ(er3.eat_actions, 1);
        EXPECT_EQ(food.bag_backoff().openings(), 0);
    }

    // 6C. [HIGH 3 + MEDIUM] Typing 吞帧有界超时解死锁、on_waiting_dots 后不死锁、手点关窗 150ms 防回弹。
    {
        const petit::Image page1 = make_dialogue_frame(0);
        const auto sig1 = petit::DialogueDetector::compute_bubble_ink_signature(page1.view(), mapper);

        // (1) Typing 吞帧：0.30s 内防抖，超过 kSameTypingGuardS (0.85s) 自动解锁重推！
        petit::DialogueReboundGuard rg;
        rg.on_advanced(petit::DialogueKind::Typing, 10.00, sig1);
        EXPECT_TRUE(rg.should_block_advance(petit::DialogueKind::Typing, 10.30, sig1));
        EXPECT_FALSE(rg.should_block_advance(petit::DialogueKind::Typing, 10.90, sig1));

        // (2) on_waiting_dots 结束后落回 Typing：250ms 内短暂保护，超过 250ms 正常放行绝不死锁！
        rg.reset();
        rg.on_waiting_dots(20.00, sig1);
        EXPECT_TRUE(rg.should_block_advance(petit::DialogueKind::Typing, 20.10, sig1));
        EXPECT_FALSE(rg.should_block_advance(petit::DialogueKind::Typing, 20.30, sig1));

        // (3) 用户手点关窗（仅观测到气泡可见 on_bubble_visible，未调 on_advanced）-> 同样触发 150ms 防回弹！
        rg.reset();
        rg.on_bubble_visible(30.00);
        rg.on_bubble_absent(30.10);
        EXPECT_TRUE(rg.in_close_rebound_window(30.18));
        EXPECT_TRUE(rg.should_block_advance(petit::DialogueKind::Typing, 30.18, sig1));
        EXPECT_FALSE(rg.in_close_rebound_window(30.26));

        // (4) 端到端 run_auto_dialogue：Typing 首击被游戏吞帧（前 3 帧不变），超时后自动补点第 2 次并正常结束！
        petit::DialogueDetector dd;
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames_swallow([&]() {
            // 仅在第 2 次点击后对话才真正推进消失。
            return (touch_be.click_calls < 2) ? make_dialogue_frame(0) : make_world_bg();
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames_swallow;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        petit::AutoDialogueConfig dcfg{};
        dcfg.max_steps = 12;
        const auto dres = petit::run_auto_dialogue(ctx, dcfg);
        EXPECT_EQ(dres.reason, petit::DialogueStopReason::Completed);
        EXPECT_EQ(dres.taps, 2);
    }

    // 6D. [MEDIUM] run_auto_dialogue (pause_on_choice=false) 选项滑入首帧 OCR 为空时不得绕过黑名单！
    {
        petit::DialogueDetector dd;
        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

        int frame_idx = 0;
        LambdaFrameSource frames([&]() {
            ++frame_idx;
            petit::Image img = make_dialogue_frame(0, /*with_choice_pill=*/false);
            // 首帧选项胶囊尚在右侧滑入（x=760），第 2/3 帧稳定在 x=700。
            const int px = (frame_idx == 1) ? 760 : 700;
            img.fill_rect_bgr({px, 310, 220, 44}, 42, 46, 53);
            img.fill_rect_bgr({px + 30, 326, 90, 12}, 235, 235, 235);
            return img;
        });
        LambdaOcr ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            // 首帧与第 2 帧淡入期 OCR 为空，第 3 帧文字显现「去星空街市」。
            if (frame_idx <= 2) return {};
            return {{"去星空街市", {720, 316, 160, 32}, 0.99}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;

        const auto cfg = petit::AutoDialogueConfig::from_json(
            R"({"pause_on_choice":false,"skip_npc_menu":true})");
        const auto res = petit::run_auto_dialogue(ctx, cfg);
        EXPECT_EQ(res.reason, petit::DialogueStopReason::PausedOnChoice);
        EXPECT_EQ(res.taps, 0);
    }
}

PETIT_TEST(P1AutoEatShortTapAndPreEatBagRecoveryAndBackFallback) {
    const fs::path res720 = repo_res_720();
    auto tab720 = petit::load_png_file(res720 / "image/exploration/food_bag_tab.png");
    auto slot720 = petit::load_png_file(res720 / "image/exploration/food_bag_slot.png");
    EXPECT_TRUE(tab720.ok() && slot720.ok());

    petit::CoordMapper mapper(1280, 720);
    auto make_portable_bag = [&]() {
        petit::Image f = make_world_bg();
        blit_bgr(f, tab720.value, 1186, 166);
        blit_bgr(f, slot720.value, 215, 550);
        return f;
    };
    auto make_hungry_world = [&]() {
        petit::Image f = make_world_bg();
        stamp_zero_hunger(f, mapper);
        return f;
    };

    // 1. run_auto_eat 必须走 click_short (55ms)；当两次默认 X (1212,46) 均未关包时，自动升级到高位 X (1214,35) 与 BACK 键。
    {
        petit::FoodVision food;
        food.set_food_bag_tab_template(tab720.value);
        food.set_food_bag_slot_template(slot720.value);

        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);

        LambdaFrameSource frames([&]() {
            bool ate = false;
            for (const auto& pt : touch_be.clicks) {
                if (pt.x == 1165 && pt.y == 257) ate = true;
            }
            if (!ate) return make_hungry_world();
            // 仅当触发系统 BACK 键后才关闭背包，验证默认 X x2 -> 高位 X -> BACK 升级链。
            if (touch_be.keys.empty()) return make_portable_bag();
            return make_hungry_world();
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{};
        cfg.max_eat_attempts = 1;
        const auto res = petit::run_auto_eat(ctx, cfg);
        EXPECT_TRUE(res.food_bag_misopened);
        EXPECT_FALSE(res.food_bag_circuit_broken);
        EXPECT_TRUE(!touch_be.short_click_holds.empty());
        EXPECT_EQ(touch_be.short_click_holds[0], 55);
        bool saw_alt_x = false;
        for (const auto& pt : touch_be.clicks) {
            if (pt.x == 1214 && pt.y == 35) saw_alt_x = true;
        }
        EXPECT_TRUE(saw_alt_x);
        EXPECT_TRUE(!touch_be.keys.empty() && touch_be.keys[0] == 4);
    }

    // 2. run_safe_eat_guarded 进入时背包已开：预检循环应主动关闭背包而非 pre_blocked 超时退出，并完成后续进食。
    {
        petit::FoodVision food;
        food.set_food_bag_tab_template(tab720.value);
        food.set_food_bag_slot_template(slot720.value);

        class BagAwareHudProbe final : public petit::IHudProbe {
        public:
            petit::FoodVision* food_ = nullptr;
            bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
                return !food_->detect_food_bag_open(f, m).is_any_bag_open();
            }
            bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper& m) override {
                return !food_->detect_food_bag_open(f, m).is_any_bag_open();
            }
        } hud;
        hud.food_ = &food;

        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);

        LambdaFrameSource frames([&]() {
            bool closed = false;
            bool ate = false;
            for (const auto& pt : touch_be.clicks) {
                if (pt.x == 1212 && pt.y == 46) closed = true;
                if (pt.x == 1165 && pt.y == 257) ate = true;
            }
            if (!closed) return make_portable_bag();
            if (!ate) return make_hungry_world();
            return make_world_bg();
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;
        ctx.hud_probe = &hud;

        bool pre_blocked = false;
        const auto res = petit::run_safe_eat_guarded(ctx, petit::AutoEatConfig{}, false, 2.6, 0.10, &pre_blocked);
        EXPECT_FALSE(pre_blocked);
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_TRUE(!touch_be.short_click_holds.empty());
    }
}

// 10. 快捷食物槽为空时自动打开便携餐食包补食闭环（网格识别 + 逆序优先基础食物 + 跳过已勾格 + 空包安全退出 + 联动进食恢复）。
PETIT_TEST(P1AutoRefillPortableFoodBagGridAndEndToEndRecovery) {
    const fs::path res720 = repo_res_720();
    auto tab720 = petit::load_png_file(res720 / "image/exploration/food_bag_tab.png");
    auto slot720 = petit::load_png_file(res720 / "image/exploration/food_bag_slot.png");
    auto rem720 = petit::load_png_file(res720 / "image/exploration/food_bag_remove.png");
    auto port720 = petit::load_png_file(res720 / "image/exploration/food_portable_entry.png");
    auto empty720 = petit::load_png_file(res720 / "image/exploration/food_empty.png");
    EXPECT_TRUE(tab720.ok() && slot720.ok() && rem720.ok() && port720.ok() && empty720.ok());

    petit::CoordMapper mapper(1280, 720);

    auto draw_portable_grid_bg = [&](petit::Image& img) {
        // 右侧食物网格底色与 4x6 均匀米白空圆槽（实测空槽 [203, 225, 229]）
        img.fill_rect_bgr({830, 70, 350, 500}, 203, 225, 229);
    };
    auto draw_food_icon_at = [&](petit::Image& img, int col, int row,
                                 std::uint8_t b, std::uint8_t g, std::uint8_t r,
                                 bool checked) {
        const petit::Point c = petit::fishing_core::portable_food_bag_cell_center(mapper, col, row);
        // 内部彩色圆形食物图标 + 亮暗层次（模拟真实料理/水果）
        for (int dy = -20; dy <= 20; ++dy) {
            for (int dx = -20; dx <= 20; ++dx) {
                const int d2 = dx * dx + dy * dy;
                if (d2 <= 18 * 18) {
                    const int shade = ((dx + dy) > 0) ? -25 : 25;
                    img.set_bgr(c.x + dx, c.y + dy,
                                static_cast<std::uint8_t>(std::clamp(static_cast<int>(b) + shade, 0, 255)),
                                static_cast<std::uint8_t>(std::clamp(static_cast<int>(g) + shade, 0, 255)),
                                static_cast<std::uint8_t>(std::clamp(static_cast<int>(r) + shade, 0, 255)));
                }
            }
        }
        if (checked) {
            // 右上角亮黄勾选标记（offset [+12..+30, -30..-12]）
            img.fill_rect_bgr({c.x + 12, c.y - 30, 18, 18}, 20, 215, 250);
        }
    };

    // 10.1 纯网格识别与逆序优先：4 格有食物（其中 c0 已勾选），应跳过已勾格并按 c3 -> c2 -> c1 逆序返回 3 格，空槽零误检。
    {
        petit::Image pbag = make_world_bg();
        draw_portable_grid_bg(pbag);
        draw_food_icon_at(pbag, 0, 0, 150, 110, 210, /*checked=*/true);
        draw_food_icon_at(pbag, 1, 0, 50, 130, 210, /*checked=*/false);
        draw_food_icon_at(pbag, 2, 0, 70, 190, 240, /*checked=*/false);
        draw_food_icon_at(pbag, 3, 0, 35, 65, 200, /*checked=*/false);

        EXPECT_TRUE(petit::fishing_core::is_portable_food_cell_occupied(pbag.view(), mapper, 0, 0));
        EXPECT_TRUE(petit::fishing_core::is_portable_food_cell_equipped(pbag.view(), mapper, 0, 0));
        EXPECT_TRUE(petit::fishing_core::is_portable_food_cell_occupied(pbag.view(), mapper, 3, 0));
        EXPECT_FALSE(petit::fishing_core::is_portable_food_cell_equipped(pbag.view(), mapper, 3, 0));
        EXPECT_FALSE(petit::fishing_core::is_portable_food_cell_occupied(pbag.view(), mapper, 0, 1));
        EXPECT_FALSE(petit::fishing_core::is_portable_food_cell_occupied(pbag.view(), mapper, 3, 5));

        const auto picks = petit::fishing_core::select_portable_food_cells_to_equip(pbag.view(), mapper, 3);
        EXPECT_EQ(static_cast<int>(picks.size()), 3);
        EXPECT_EQ(picks[0], petit::fishing_core::portable_food_bag_cell_center(mapper, 3, 0));
        EXPECT_EQ(picks[1], petit::fishing_core::portable_food_bag_cell_center(mapper, 2, 0));
        EXPECT_EQ(picks[2], petit::fishing_core::portable_food_bag_cell_center(mapper, 1, 0));
    }

    // 10.2 端到端：空快捷槽触发 NoFoodConfigured -> 自动开背包 -> 进便携餐食包 -> 逆序装备 3 格 -> 关包 -> 自动进食恢复！
    {
        petit::FoodVision food;
        food.set_empty_slot_template(empty720.value);
        food.set_food_bag_tab_template(tab720.value);
        food.set_food_bag_slot_template(slot720.value);
        food.set_food_bag_remove_template(rem720.value);
        food.set_food_portable_entry_template(port720.value);

        enum class UiState { WorldEmpty, RegularBag, PortableBag, WorldRefilled, WorldAte };
        UiState ui = UiState::WorldEmpty;
        int equipped_cells = 0;

        class ScriptedTouch final : public petit::ITouchBackend {
        public:
            FakeClock* clock = nullptr;
            std::function<void(int, int)> on_click;
            std::vector<petit::Point> clicks;
            bool touch_down(int, int x, int y, int) override {
                last_down_ = {x, y};
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override {
                clicks.push_back(last_down_);
                if (on_click) on_click(last_down_.x, last_down_.y);
                return true;
            }
            bool click(int x, int y, int, int) override {
                clicks.push_back({x, y});
                if (on_click) on_click(x, y);
                return true;
            }
            bool click_short(int x, int y, int, int contact, int pressure) override {
                return click(x, y, contact, pressure);
            }
            bool click_key(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        private:
            petit::Point last_down_{};
        } touch_be;
        FakeClock clock;
        touch_be.clock = &clock;
        touch_be.on_click = [&](int x, int y) {
            if (ui == UiState::WorldEmpty && std::abs(x - 1224) <= 15 && std::abs(y - 52) <= 15) {
                ui = UiState::RegularBag;
            } else if (ui == UiState::RegularBag && std::abs(x - 68) <= 20 && std::abs(y - 646) <= 20) {
                ui = UiState::PortableBag;
            } else if (ui == UiState::PortableBag) {
                if (std::abs(x - 1212) <= 20 && std::abs(y - 46) <= 20) {
                    ui = (equipped_cells > 0) ? UiState::WorldRefilled : UiState::WorldEmpty;
                } else if (x >= 850 && x <= 1160 && y >= 80 && y <= 150) {
                    ++equipped_cells;
                }
            } else if (ui == UiState::WorldRefilled && std::abs(x - 1165) <= 25 && std::abs(y - 257) <= 25) {
                ui = UiState::WorldAte;
            }
        };

        auto make_hungry_empty_world = [&]() {
            petit::Image img = make_world_bg();
            // 绘制低饥饿橙色空心 "0" + 空叉勺槽模板
            img.fill_rect_bgr({1090, 240, 24, 34}, 45, 110, 245);
            img.fill_rect_bgr({1096, 246, 12, 22}, 80, 120, 70);
            const petit::Rect sr = mapper.roi("food_slot");
            blit_bgr(img, empty720.value, sr.x + (sr.w - empty720.value.width()) / 2,
                     sr.y + (sr.h - empty720.value.height()) / 2);
            return img;
        };
        auto make_hungry_refilled_world = [&]() {
            petit::Image img = make_world_bg();
            img.fill_rect_bgr({1090, 240, 24, 34}, 45, 110, 245);
            img.fill_rect_bgr({1096, 246, 12, 22}, 80, 120, 70);
            // 食物槽内替换为彩色水果圆盘（与 empty 模板完全不同）
            const petit::Rect sr = mapper.roi("food_slot");
            img.fill_rect_bgr(sr, 30, 80, 220);
            return img;
        };
        auto make_regular_bag_frame = [&]() {
            petit::Image img = make_world_bg();
            blit_bgr(img, tab720.value, 1186, 166);
            blit_bgr(img, port720.value, 36, 614);
            return img;
        };
        auto make_portable_bag_frame = [&]() {
            petit::Image img = make_world_bg();
            draw_portable_grid_bg(img);
            blit_bgr(img, tab720.value, 1186, 166);
            blit_bgr(img, slot720.value, 215, 550);
            if (equipped_cells > 0) {
                blit_bgr(img, rem720.value, 176, 545);
            }
            draw_food_icon_at(img, 0, 0, 150, 110, 210, false);
            draw_food_icon_at(img, 1, 0, 50, 130, 210, false);
            draw_food_icon_at(img, 2, 0, 70, 190, 240, false);
            draw_food_icon_at(img, 3, 0, 35, 65, 200, equipped_cells > 0);
            return img;
        };

        class BagAwareHudProbe final : public petit::IHudProbe {
        public:
            petit::FoodVision* food_ = nullptr;
            bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
                return !food_->detect_food_bag_open(f, m).is_any_bag_open();
            }
            bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper& m) override {
                return !food_->detect_food_bag_open(f, m).is_any_bag_open();
            }
        } hud;
        hud.food_ = &food;

        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaOcr ocr(nullptr);
        LambdaFrameSource frames([&]() {
            switch (ui) {
            case UiState::WorldEmpty: return make_hungry_empty_world();
            case UiState::RegularBag: return make_regular_bag_frame();
            case UiState::PortableBag: return make_portable_bag_frame();
            case UiState::WorldRefilled: return make_hungry_refilled_world();
            case UiState::WorldAte: return make_world_bg();
            }
            return make_world_bg();
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;
        ctx.hud_probe = &hud;

        int eat_attempts = 0;
        bool pre_blocked = false;
        // 先验证开关关闭（默认 false）时绝不打开背包，直接返回 NoFoodConfigured。
        {
            petit::AutoEatConfig ecfg_off{};
            ecfg_off.defer_when_slot_hidden = false;
            ecfg_off.auto_refill_food_bag = false;
            const auto res_off = petit::fishing_core::run_safe_eat_with_rod_retry(
                ctx, ecfg_off, /*force_attempt=*/true, eat_attempts, pre_blocked);
            EXPECT_FALSE(pre_blocked);
            EXPECT_EQ(res_off.outcome, petit::EatOutcome::NoFoodConfigured);
            EXPECT_EQ(equipped_cells, 0);
            EXPECT_TRUE(ui == UiState::WorldEmpty);
        }

        // 开启 auto_refill_food_bag=true 后自动打开背包补 3 格食物并完成进食恢复。
        petit::AutoEatConfig ecfg{};
        ecfg.defer_when_slot_hidden = false;
        ecfg.auto_refill_food_bag = true;
        const auto res = petit::fishing_core::run_safe_eat_with_rod_retry(
            ctx, ecfg, /*force_attempt=*/true, eat_attempts, pre_blocked);
        EXPECT_FALSE(pre_blocked);
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(equipped_cells, 3);
        EXPECT_EQ(food.bag_backoff().openings(), 0);
    }

    // 10.2b 配置开关 JSON 解析覆盖：所有钓鱼/补食配置默认 false，显式传 true 正确开启。
    {
        EXPECT_FALSE(petit::AutoEatConfig::from_json("{}").auto_refill_food_bag);
        EXPECT_TRUE(petit::AutoEatConfig::from_json(R"({"auto_refill_food_bag":true})").auto_refill_food_bag);
        EXPECT_FALSE(petit::FixedFishingConfig::from_json("{}").auto_refill_food_bag);
        EXPECT_TRUE(petit::FixedFishingConfig::from_json(R"({"auto_refill_food_bag":true})").auto_refill_food_bag);
        EXPECT_FALSE(petit::PatrolFishingConfig::from_json("{}").auto_refill_food_bag);
        EXPECT_TRUE(petit::PatrolFishingConfig::from_json(R"({"auto_refill_food_bag":true})").auto_refill_food_bag);
        EXPECT_FALSE(petit::AutoReelConfig::from_json("{}").auto_refill_food_bag);
        EXPECT_TRUE(petit::AutoReelConfig::from_json(R"({"auto_refill_food_bag":true})").auto_refill_food_bag);
        EXPECT_FALSE(petit::SixPondFishingConfig::from_json("{}").auto_refill_food_bag);
        EXPECT_TRUE(petit::SixPondFishingConfig::from_json(R"({"auto_refill_food_bag":true})").auto_refill_food_bag);
    }

    // 10.3 便携餐食包里完全无食物：零食物格点击、干净关闭回主世界并返回 false。
    {
        petit::FoodVision food;
        food.set_food_bag_tab_template(tab720.value);
        food.set_food_bag_slot_template(slot720.value);
        food.set_food_portable_entry_template(port720.value);

        FakeClock clock;
        RecordingTouch touch_be;
        touch_be.clock = &clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

        LambdaFrameSource frames([&]() {
            bool opened_bag = false;
            bool entered_pbag = false;
            bool closed = false;
            for (const auto& pt : touch_be.clicks) {
                if (std::abs(pt.x - 1224) <= 15 && std::abs(pt.y - 52) <= 15) opened_bag = true;
                if (std::abs(pt.x - 68) <= 20 && std::abs(pt.y - 646) <= 20) entered_pbag = true;
                if (entered_pbag && std::abs(pt.x - 1212) <= 20 && std::abs(pt.y - 46) <= 20) closed = true;
            }
            if (closed || !opened_bag) return make_world_bg();
            petit::Image img = make_world_bg();
            blit_bgr(img, tab720.value, 1186, 166);
            if (!entered_pbag) {
                blit_bgr(img, port720.value, 36, 614);
            } else {
                draw_portable_grid_bg(img);
                blit_bgr(img, slot720.value, 215, 550);
            }
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        EXPECT_FALSE(petit::fishing_core::try_refill_portable_food_bag(ctx, nullptr, 3));
        bool clicked_grid = false;
        bool clicked_close = false;
        for (const auto& pt : touch_be.clicks) {
            if (pt.x >= 850 && pt.x <= 1160 && pt.y >= 80 && pt.y <= 550) clicked_grid = true;
            if (std::abs(pt.x - 1212) <= 20 && std::abs(pt.y - 46) <= 20) clicked_close = true;
        }
        EXPECT_FALSE(clicked_grid);
        EXPECT_TRUE(clicked_close);
    }
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
