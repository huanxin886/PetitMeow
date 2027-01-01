#include "test_framework.hpp"

#include "../src/tasks/explore/eat_diagnostics.hpp"

#include <limits>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

using namespace petit;
using namespace petit::detail;

PETIT_TEST(eat_diagnostics_code_roundtrip) {
    const EatStopReason all[] = {
        EatStopReason::Disabled,
        EatStopReason::FoodNotConfigured,
        EatStopReason::FoodExhausted,
        EatStopReason::PreWaitTimeout,
        EatStopReason::Unconfirmed,
        EatStopReason::ClickFailed,
        EatStopReason::StateBlocked,
        EatStopReason::BagMisopened,
        EatStopReason::BagCloseUnconfirmed,
        EatStopReason::BagCircuitBroken,
        EatStopReason::MaxAttemptsReached,
        EatStopReason::SlotHidden,
    };
    for (EatStopReason r : all) {
        const std::string code = eat_stop_reason_code(r);
        const std::string cn = eat_stop_reason_cn(r);
        EXPECT_TRUE(!code.empty());
        EXPECT_TRUE(code.rfind("eat_", 0) == 0);
        EXPECT_TRUE(!cn.empty());
        EXPECT_TRUE(parse_eat_stop_reason(code) == r);
    }
    EXPECT_TRUE(std::string(eat_stop_reason_code(EatStopReason::None)).empty());
    EXPECT_TRUE(parse_eat_stop_reason("unknown_reason") == EatStopReason::None);
}

PETIT_TEST(eat_diagnostics_classify_branches) {
    AutoEatResult res{};
    EXPECT_TRUE(classify_eat_stop_reason(res, false, false) == EatStopReason::Disabled);
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true, true) == EatStopReason::MaxAttemptsReached);
    EXPECT_TRUE(classify_eat_stop_reason(res, true, true) == EatStopReason::PreWaitTimeout);

    res.outcome = EatOutcome::NoFoodConfigured;
    res.attempts = 0;
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::FoodNotConfigured);

    res.attempts = 1;
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::FoodExhausted);

    res.outcome = EatOutcome::CircuitBroken;
    res.food_bag_circuit_broken = true;
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::BagCircuitBroken);

    res.food_bag_circuit_broken = false;
    res.stop_reason_code = "eat_click_failed";
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::ClickFailed);

    res.stop_reason_code = "eat_slot_hidden";
    EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::SlotHidden);

    EXPECT_EQ(std::string(resolve_fishing_interrupt_reason(
                  FishingStopReason::OutOfStaminaNoFood, EatStopReason::FoodNotConfigured)),
              std::string("eat_food_not_configured"));
    EXPECT_EQ(std::string(resolve_fishing_interrupt_reason(
                  FishingStopReason::EatCircuitBroken, EatStopReason::SlotHidden)),
              std::string("eat_slot_hidden"));
    EXPECT_EQ(std::string(resolve_fishing_interrupt_reason(
                  FishingStopReason::NetworkFatal, EatStopReason::None)),
              std::string("network_fatal"));
}

PETIT_TEST(eat_diagnostics_failure_summary_formatting) {
    EatFailureDiagContext diag{};
    diag.trigger_source = "体力归零";
    diag.popup_cue = "好友完成星标";
    diag.slot_visible = false;
    diag.eat_clicks_sent = 2;
    diag.active_contacts = 1;
    diag.pre_wait_s = 3.5;
    diag.retry_count = 1;
    diag.max_retries = 2;
    const std::string s1 = format_eat_failure_summary(diag, "安全停止");
    EXPECT_TRUE(s1.find("疑似弹窗（好友完成星标）") != std::string::npos);
    EXPECT_TRUE(s1.find("触发源=体力归零") != std::string::npos);
    EXPECT_TRUE(s1.find("快捷栏不可见，食物和零值未知") != std::string::npos);
    EXPECT_TRUE(s1.find("已发进食键 2 次") != std::string::npos);
    EXPECT_TRUE(s1.find("活跃触点=1") != std::string::npos);
    EXPECT_TRUE(s1.find("前置等待 3.5s") != std::string::npos);
    EXPECT_TRUE(s1.find("已重试 1/2") != std::string::npos);
    EXPECT_TRUE(s1.find("动作=安全停止") != std::string::npos);

    EatFailureDiagContext diag2{};
    diag2.slot_visible = true;
    diag2.food_configured = true;
    diag2.hunger_zero = true;
    diag2.eat_clicks_sent = -3;
    diag2.active_contacts = -1;
    diag2.pre_wait_s = std::numeric_limits<double>::infinity();
    const std::string s2 = format_eat_failure_summary(diag2);
    EXPECT_TRUE(s2.find("无明显阻塞线索") != std::string::npos);
    EXPECT_TRUE(s2.find("快捷栏可见，食物已配置，识别到零值") != std::string::npos);
    EXPECT_TRUE(s2.find("已发进食键 0 次") != std::string::npos);
    EXPECT_TRUE(s2.find("活跃触点=0") != std::string::npos);
    EXPECT_TRUE(s2.find("前置等待") == std::string::npos);
}

PETIT_TEST(eat_slot_hidden_no_blind_click_and_real_trigger_source) {
    using petit::services::EatTriggerSource;
    using petit::services::ScopedEatTriggerSource;
    EXPECT_EQ(std::string(petit::services::eat_trigger_source_code(EatTriggerSource::AimHungerZero)),
              std::string("aim_hunger_zero"));
    EXPECT_EQ(std::string(petit::services::eat_trigger_source_cn(EatTriggerSource::AimLowStaminaToast)),
              std::string("瞄准低体力"));
    EXPECT_EQ(std::string(petit::services::eat_trigger_source_cn(EatTriggerSource::PostCatchZero)),
              std::string("上鱼后零值"));
    EXPECT_EQ(std::string(petit::services::eat_trigger_source_code(EatTriggerSource::PortableGauge)),
              std::string("portable_gauge"));
    EXPECT_EQ(std::string(petit::services::eat_trigger_source_cn(EatTriggerSource::PortableGauge)),
              std::string("便携低体力读数"));
    EXPECT_TRUE(petit::services::is_visual_only_aim_trigger(EatTriggerSource::AimHungerZero));
    EXPECT_TRUE(petit::services::is_visual_only_aim_trigger(EatTriggerSource::AimLowStaminaToast));
    EXPECT_FALSE(petit::services::is_visual_only_aim_trigger(EatTriggerSource::AimOcrNoStamina));
    EXPECT_TRUE(petit::services::is_authoritative_stamina_empty_trigger(EatTriggerSource::AimOcrNoStamina));
    EXPECT_FALSE(petit::services::is_authoritative_stamina_empty_trigger(EatTriggerSource::AimLowStaminaToast));
    EXPECT_FALSE(petit::services::is_authoritative_stamina_empty_trigger(EatTriggerSource::PostCatchZero));
    EXPECT_FALSE(petit::services::is_authoritative_stamina_empty_trigger(EatTriggerSource::None));

    // RAII 作用域嵌套与自动恢复
    EXPECT_TRUE(petit::services::current_scoped_eat_trigger_source() == EatTriggerSource::None);
    {
        ScopedEatTriggerSource outer(EatTriggerSource::AimLowStaminaToast);
        EXPECT_TRUE(petit::services::current_scoped_eat_trigger_source() == EatTriggerSource::AimLowStaminaToast);
        {
            ScopedEatTriggerSource inner(EatTriggerSource::PostCatchZero);
            EXPECT_TRUE(petit::services::current_scoped_eat_trigger_source() == EatTriggerSource::PostCatchZero);
        }
        EXPECT_TRUE(petit::services::current_scoped_eat_trigger_source() == EatTriggerSource::AimLowStaminaToast);
    }
    EXPECT_TRUE(petit::services::current_scoped_eat_trigger_source() == EatTriggerSource::None);

    // 快捷栏不可见 + 无低体力/零值指示 + force_attempt=true -> 0 次盲点，归类 SlotHidden 且保留真实 trigger_source
    struct SimpleClock final : petit::IClock {
        double t = 50.0;
        double now_s() const override { return t; }
        void sleep_s(double s) override { if (s > 0.0) t += s; }
    } clock;
    struct CountingTouch final : petit::ITouchBackend {
        int clicks = 0;
        int short_clicks = 0;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { ++clicks; return true; }
        bool click_short(int, int, int, int, int) override { ++short_clicks; return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb;
    struct PlainFrames final : petit::IFrameSource {
        petit::Result<petit::Image> capture() override {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(110, 150, 90);
            return petit::Result<petit::Image>::success(std::move(img));
        }
    } frames;
    struct EmptyOcr final : petit::IOcrProvider {
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override { return {}; }
    } ocr;

    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision food;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.food = &food;

    petit::AutoEatConfig cfg{};
    cfg.defer_when_slot_hidden = false;
    cfg.slot_reappear_timeout_s = 0.20;
    // 1) 权威 OCR 证实低体力（AimOcrNoStamina）+ 快捷栏不可见且无指示 -> 0 盲点，归类 SlotHidden 并保留真实触发源。
    {
        ScopedEatTriggerSource scope(EatTriggerSource::AimOcrNoStamina);
        const petit::AutoEatResult res = petit::run_auto_eat(ctx, cfg, /*force_attempt=*/true);
        EXPECT_EQ(res.outcome, petit::EatOutcome::CircuitBroken);
        EXPECT_EQ(res.attempts, 0);
        EXPECT_EQ(tb.clicks, 0);
        EXPECT_EQ(tb.short_clicks, 0);
        EXPECT_EQ(res.stop_reason_code, std::string("eat_slot_hidden"));
        EXPECT_TRUE(classify_eat_stop_reason(res, false, true) == EatStopReason::SlotHidden);
        EXPECT_TRUE(res.message.find("触发源=瞄准OCR低体力") != std::string::npos);
        EXPECT_TRUE(res.message.find("触发源=强制补食") == std::string::npos);
        EXPECT_TRUE(res.message.find("快捷食物栏不可见") != std::string::npos);
        EXPECT_TRUE(res.message.find("eat_pt=") != std::string::npos);
        EXPECT_TRUE(res.message.find("hud_probe(") != std::string::npos);
        EXPECT_TRUE(res.message.find("vis=0") != std::string::npos);
        EXPECT_TRUE(res.message.find("roi=[") != std::string::npos);
        EXPECT_TRUE(res.message.find("进食后未能确认体力恢复") == std::string::npos);
    }
    // 2) 非权威触发源（AimLowStaminaToast / PostCatchZero / PortableGauge）+ 快捷栏不可见且无指示 ->
    //    按游戏真实机制判定体力充足，0 盲点返回 NotNeeded，绝不误停机。
    for (const EatTriggerSource src :
         {EatTriggerSource::AimLowStaminaToast, EatTriggerSource::PostCatchZero, EatTriggerSource::PortableGauge}) {
        ScopedEatTriggerSource scope(src);
        const petit::AutoEatResult res = petit::run_auto_eat(ctx, cfg, /*force_attempt=*/true);
        EXPECT_EQ(res.outcome, petit::EatOutcome::NotNeeded);
        EXPECT_EQ(res.attempts, 0);
        EXPECT_EQ(tb.clicks, 0);
        EXPECT_EQ(tb.short_clicks, 0);
        EXPECT_TRUE(res.stop_reason_code.empty());
    }
}

PETIT_TEST(eat_food_slot_hud_probe_diagnostics_and_portable_source) {
    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision food;

    // 1) 空图/极小图安全返回 frame_valid=false，不抛异常。
    {
        const auto empty_probe = food.diagnose_food_slot(petit::ImageView{}, mapper);
        EXPECT_FALSE(empty_probe.ready);
        EXPECT_FALSE(empty_probe.frame_valid);
        EXPECT_FALSE(empty_probe.slot_visible);
        const std::string s = empty_probe.format_summary();
        EXPECT_TRUE(s.find("hud_probe(ready=0,valid=0") != std::string::npos);

        petit::Image tiny(32, 32, petit::PixelFormat::BGR24, 80);
        const auto tiny_probe = food.diagnose_food_slot(tiny.view(), mapper);
        EXPECT_FALSE(tiny_probe.frame_valid);
    }

    // 2) 均匀纯色背景 -> frame_valid=true, slot_visible=false。
    petit::Image bg(1280, 720, petit::PixelFormat::BGR24);
    bg.fill_bgr(155, 165, 160);
    {
        const auto p = food.diagnose_food_slot(bg.view(), mapper);
        EXPECT_TRUE(p.frame_valid);
        EXPECT_FALSE(p.slot_visible);
        EXPECT_TRUE(p.slot_roi.w >= 16 && p.slot_roi.h >= 16);
        const std::string s = p.format_summary();
        EXPECT_TRUE(s.find("valid=1,bag=0,vis=0") != std::string::npos);
    }

    // 3) 在 food_slot 中心绘制半透明深色圆盘 (r=34px) -> slot_visible=true 且扇区/环差指标达标。
    petit::Image with_slot = bg.clone();
    const petit::Rect slot_roi = mapper.bottom_anchored_roi("food_slot", 0).clamped(1280, 720);
    const double cx = static_cast<double>(slot_roi.x) + static_cast<double>(slot_roi.w) * 0.5;
    const double cy = static_cast<double>(slot_roi.y) + static_cast<double>(slot_roi.h) * 0.5;
    for (int y = std::max(0, slot_roi.y - 20); y < std::min(720, slot_roi.bottom() + 20); ++y) {
        for (int x = std::max(0, slot_roi.x - 20); x < std::min(1280, slot_roi.right() + 20); ++x) {
            if (std::hypot(static_cast<double>(x) - cx, static_cast<double>(y) - cy) <= 34.0) {
                std::uint8_t* p = with_slot.ptr(x, y);
                p[0] = 45;
                p[1] = 52;
                p[2] = 50;
            }
        }
    }
    {
        const auto p = food.diagnose_food_slot(with_slot.view(), mapper);
        EXPECT_TRUE(p.frame_valid);
        EXPECT_TRUE(p.slot_visible);
        EXPECT_TRUE(p.darker_sectors >= 8);
        EXPECT_TRUE(p.ring_diff >= 10.0);
        const std::string s = p.format_summary();
        EXPECT_TRUE(s.find("vis=1") != std::string::npos);
    }
}

int main() {
    for (const auto& tc : petit::test::registry()) {
        tc.fn();
    }
    return 0;
}
