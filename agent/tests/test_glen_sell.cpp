#include "test_framework.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/glen_sell.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace {

class SimClock final : public petit::IClock {
public:
    double now = 100.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override {
        if (s > 0.0) now += s;
    }
};

struct TouchPt {
    int x = 0;
    int y = 0;
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    std::vector<TouchPt> clicks;
    int swipes = 0;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipes;
        return true;
    }
};

class FnFrameSource final : public petit::IFrameSource {
public:
    explicit FnFrameSource(std::function<petit::Image()> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_());
    }

private:
    std::function<petit::Image()> fn_;
};

class FnOcrProvider final : public petit::IOcrProvider {
public:
    explicit FnOcrProvider(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn_ ? fn_(roi) : std::vector<petit::OcrHit>{};
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn_;
};

petit::HarvestCatalog make_test_catalog() {
    petit::HarvestCatalog cat;
    const char* json = R"({
        "species": [
            {"id":"fish_01","kind":"fish","name":"金枪鱼","rarity":"normal","rank":1,"price":100},
            {"id":"fish_02","kind":"fish","name":"鲈鱼","rarity":"normal","rank":1,"price":80},
            {"id":"shore_01","kind":"shore","name":"海星","rarity":"normal","rank":1,"price":60},
            {"id":"insect_01","kind":"insect","name":"菜粉蝶","rarity":"normal","rank":1,"price":50}
        ]
    })";
    const auto r = cat.load_from_json(json);
    EXPECT_TRUE(r.ok());
    return cat;
}

} // namespace

PETIT_TEST(glen_sell_config_forbids_auto_confirm_sell_and_sanitizes_account_hash) {
    const auto bad = petit::GlenSellConfig::from_json(R"({"auto_confirm_sell":true})");
    EXPECT_FALSE(bad.valid);
    EXPECT_FALSE(bad.auto_confirm_sell);
    EXPECT_EQ(bad.invalid_reason, std::string("auto_confirm_sell_forbidden"));

    // Zero-PII account hash validation
    EXPECT_EQ(petit::sanitize_glen_account_hash("default"), std::string("default"));
    EXPECT_EQ(petit::sanitize_glen_account_hash("acct_0123456789abcdef"),
              std::string("acct_0123456789abcdef"));
    EXPECT_EQ(petit::sanitize_glen_account_hash("123456789"), std::string("default"));
    EXPECT_EQ(petit::sanitize_glen_account_hash("acct_0123456789ABCDEF"), std::string("default"));
    EXPECT_EQ(petit::sanitize_glen_account_hash("acct_short"), std::string("default"));

    // AllSpecies forces effective_reserve_count >= 1
    const auto all_sp = petit::GlenSellConfig::from_json(R"({"quota_mode":"all_species","reserve_count":0})");
    EXPECT_TRUE(all_sp.valid);
    EXPECT_EQ(all_sp.effective_reserve_count(), 1);

    const auto today_q = petit::GlenSellConfig::from_json(R"({"quota_mode":"today_quota","reserve_count":0})");
    EXPECT_TRUE(today_q.valid);
    EXPECT_EQ(today_q.effective_reserve_count(), 0);
}

PETIT_TEST(glen_sell_game_day_key_06_utc8_reset_and_record_loader) {
    // 2026-12-20 05:59:59 UTC+8 == 2026-12-19 21:59:59 UTC == 1797717599
    EXPECT_EQ(petit::glen_game_day_key_utc8(1797717599), std::string("2026-12-19"));
    // 2026-12-20 06:00:00 UTC+8 == 2026-12-19 22:00:00 UTC == 1797717600
    EXPECT_EQ(petit::glen_game_day_key_utc8(1797717600), std::string("2026-12-20"));

    const char* stats_json = R"({
        "accounts": {
            "acct_0123456789abcdef": {
                "days": {
                    "2026-12-20": {
                        "species": {
                            "金枪鱼": 5,
                            "鲈鱼": 2
                        }
                    }
                }
            }
        }
    })";
    const auto rec = petit::TodayFishingRecord::load_from_json(
        stats_json, "acct_0123456789abcdef", "2026-12-20");
    EXPECT_TRUE(rec.ok());
    EXPECT_EQ(rec.value.count_for("金枪鱼"), 5);
    EXPECT_EQ(rec.value.count_for("鲈鱼"), 2);
    EXPECT_EQ(rec.value.total_caught(), 7);

    // Wrong day returns empty record
    const auto wrong_day = petit::TodayFishingRecord::load_from_json(
        stats_json, "acct_0123456789abcdef", "2026-12-19");
    EXPECT_TRUE(wrong_day.ok());
    EXPECT_EQ(wrong_day.value.total_caught(), 0);
}

PETIT_TEST(glen_sell_forbidden_sell_zone_hard_blocks_clicks) {
    petit::CoordMapper mapper(1280, 720);
    RecordingTouch touch;
    SimClock clock;
    petit::TouchGuard guard(touch, petit::BackendCapability{});
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // Inside FORBIDDEN_SELL_BUTTON_ROI (620, 625, 250, 90)
    EXPECT_TRUE(petit::GlenSellVision::is_point_in_forbidden_sell_zone({745, 670}, mapper));
    EXPECT_FALSE(petit::GlenSellVision::safe_glen_click(ctx, {745, 670}));
    EXPECT_EQ(touch.clicks.size(), 0u);

    // Outside forbidden ROI
    EXPECT_FALSE(petit::GlenSellVision::is_point_in_forbidden_sell_zone({920, 100}, mapper));
    EXPECT_TRUE(petit::GlenSellVision::safe_glen_click(ctx, {920, 100}));
    EXPECT_EQ(touch.clicks.size(), 1u);
}

PETIT_TEST(glen_sell_planner_enforces_species_stock_reserve_and_quota) {
    const auto catalog = make_test_catalog();
    petit::TodayFishingRecord rec{};
    rec.species_counts["金枪鱼"] = 3;

    petit::GlenSellConfig cfg{};
    cfg.quota_mode = petit::GlenQuotaMode::TodayQuota;
    cfg.reserve_count = 1;
    cfg.exclude_undonated = true;
    cfg.exclude_radiant = true;

    petit::GlenSellPlanner planner(cfg, catalog, rec);

    // 1. NotAquatic (shore) rejected
    petit::GlenSlotObservation shore_obs{"海星", 0.99, false, false, false, 2, 5, 5};
    EXPECT_EQ(planner.evaluate(shore_obs).skip_reason, petit::GlenSkipReason::NotAquatic);

    // 2. UnknownSpecies rejected
    petit::GlenSlotObservation unk_obs{"神秘木头", 0.99, false, false, false, 2, 5, 5};
    EXPECT_EQ(planner.evaluate(unk_obs).skip_reason, petit::GlenSkipReason::UnknownSpecies);

    // 3. Undonated & Radiant rejected
    petit::GlenSlotObservation undon_obs{"金枪鱼", 0.99, false, true, false, 2, 5, 5};
    EXPECT_EQ(planner.evaluate(undon_obs).skip_reason, petit::GlenSkipReason::Undonated);
    petit::GlenSlotObservation rad_obs{"金枪鱼", 0.99, false, false, true, 2, 5, 5};
    EXPECT_EQ(planner.evaluate(rad_obs).skip_reason, petit::GlenSkipReason::Radiant);

    // 4. Stock mismatch (tile != bubble) fail-closed
    petit::GlenSlotObservation mismatch_obs{"金枪鱼", 0.99, false, false, false, 2, 4, 5};
    EXPECT_EQ(planner.evaluate(mismatch_obs).skip_reason, petit::GlenSkipReason::StockMismatch);

    // 5. Invalid stars (0 or 4)
    petit::GlenSlotObservation star0_obs{"金枪鱼", 0.99, false, false, false, 0, 5, 5};
    EXPECT_EQ(planner.evaluate(star0_obs).skip_reason, petit::GlenSkipReason::InvalidStars);

    // 6. NotCaughtToday
    petit::GlenSlotObservation not_today_obs{"鲈鱼", 0.99, false, false, false, 2, 5, 5};
    EXPECT_EQ(planner.evaluate(not_today_obs).skip_reason, petit::GlenSkipReason::NotCaughtToday);

    // 7. Per-slot independent reserve: slot with stock=1 and reserve=1 -> ReserveLimit
    petit::GlenSlotObservation rsv_obs{"金枪鱼", 0.99, false, false, false, 2, 1, 1};
    EXPECT_EQ(planner.evaluate(rsv_obs).skip_reason, petit::GlenSkipReason::ReserveLimit);

    // 8. Valid slot: stock=3, reserve=1 -> sellable=2, quota=3 -> select 2, remaining quota becomes 1
    petit::GlenSlotObservation ok_obs{"金枪鱼", 0.99, false, false, false, 2, 3, 3};
    const auto d1 = planner.evaluate(ok_obs);
    EXPECT_TRUE(d1.should_select);
    EXPECT_EQ(d1.target_qty, 2);
    planner.commit_selection(d1);
    EXPECT_EQ(planner.remaining_quota_for("金枪鱼"), 1);

    // 9. Second slot: stock=5, reserve=1 -> sellable=4, capped by remaining quota=1 -> select 1
    petit::GlenSlotObservation ok_obs2{"金枪鱼", 0.99, false, false, false, 1, 5, 5};
    const auto d2 = planner.evaluate(ok_obs2);
    EXPECT_TRUE(d2.should_select);
    EXPECT_EQ(d2.target_qty, 1);
    planner.commit_selection(d2);
    EXPECT_EQ(planner.remaining_quota_for("金枪鱼"), 0);

    // 10. Third slot -> QuotaExhausted
    EXPECT_EQ(planner.evaluate(ok_obs2).skip_reason, petit::GlenSkipReason::QuotaExhausted);
    EXPECT_TRUE(planner.summary().format_zh().find("金枪鱼×3") != std::string::npos);
}

PETIT_TEST(glen_sell_vision_helpers_and_end_to_end_never_clicks_sell) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24);
    frame.fill_bgr(235, 240, 245);

    // Draw 2 golden stars inside stars_roi (555, 115, 60, 75)
    frame.fill_rect_bgr({570, 120, 24, 18}, 40, 200, 245);
    frame.fill_rect_bgr({570, 145, 24, 18}, 40, 200, 245);
    EXPECT_EQ(petit::GlenSellVision::detect_golden_stars(frame.view(), mapper), 2);

    // Green undonated capsule in (545, 80, 105, 45)
    EXPECT_FALSE(petit::GlenSellVision::detect_undonated_badge(frame.view(), {}, mapper));
    frame.fill_rect_bgr({555, 88, 60, 24}, 60, 200, 80);
    EXPECT_TRUE(petit::GlenSellVision::detect_undonated_badge(frame.view(), {}, mapper));

    // Selected tile check (orange '-' top-right + dark top-left)
    const auto slots = petit::GlenSellVision::compute_grid_slot_rects(mapper);
    EXPECT_EQ(slots.size(), 20u);
    const petit::Rect t0 = slots[0];
    EXPECT_FALSE(petit::GlenSellVision::is_tile_selected(frame.view(), t0, mapper));
    frame.fill_rect_bgr({t0.x + t0.w * 70 / 100, t0.y, t0.w * 28 / 100, t0.h * 28 / 100}, 30, 130, 240);
    frame.fill_rect_bgr({t0.x, t0.y, t0.w * 32 / 100, t0.h * 28 / 100}, 40, 42, 45);
    EXPECT_TRUE(petit::GlenSellVision::is_tile_selected(frame.view(), t0, mapper));

    // End-to-end with auto_confirm_sell=true rejected immediately with 0 clicks
    const auto catalog = make_test_catalog();
    petit::TodayFishingRecord rec{};
    rec.species_counts["金枪鱼"] = 3;
    RecordingTouch touch;
    SimClock clock;
    petit::TouchGuard guard(touch, petit::BackendCapability{});
    FnFrameSource frames([&]() { return frame.clone(); });
    FnOcrProvider ocr([](const petit::Rect&) { return std::vector<petit::OcrHit>{}; });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;

    const auto bad_cfg = petit::GlenSellConfig::from_json(R"({"auto_confirm_sell":true})");
    const auto r = petit::run_glen_sell_daily_fish(ctx, bad_cfg, &catalog, &rec);
    EXPECT_FALSE(r.ok);
    EXPECT_EQ(r.stop_reason, std::string("auto_confirm_sell_forbidden"));
    EXPECT_EQ(touch.clicks.size(), 0u);

    // Direct C++ struct bypass with valid=true + auto_confirm_sell=true is also rejected with 0 clicks
    petit::GlenSellConfig bypass_cfg{};
    bypass_cfg.valid = true;
    bypass_cfg.auto_confirm_sell = true;
    const auto r_bypass = petit::run_glen_sell_daily_fish(ctx, bypass_cfg, &catalog, &rec);
    EXPECT_FALSE(r_bypass.ok);
    EXPECT_EQ(r_bypass.stop_reason, std::string("auto_confirm_sell_forbidden"));
    EXPECT_EQ(touch.clicks.size(), 0u);
}

PETIT_TEST(glen_sell_audit_regressions_slider_pair_swipe_guard_and_flat_day) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect sroi = petit::GlenSellVision::slider_qty_roi(mapper);
    const petit::Rect box{sroi.x + 10, sroi.y + 10, 40, 20};

    // 1. Fraction "1/5" parses selected=1, total=5
    const auto p_frac = petit::GlenSellVision::parse_slider_qty_pair({{"1/5", box, 0.98}}, mapper);
    EXPECT_TRUE(p_frac.has_value());
    EXPECT_EQ(p_frac->selected, 1);
    EXPECT_TRUE(p_frac->total.has_value());
    EXPECT_EQ(*p_frac->total, 5);

    // 2. Garbage / concatenated digits rejected strictly (fail-closed)
    EXPECT_FALSE(petit::GlenSellVision::parse_slider_qty_pair({{"12abc34", box, 0.98}}, mapper).has_value());
    EXPECT_FALSE(petit::GlenSellVision::parse_slider_qty_pair({{"Lv.5 x2", box, 0.98}}, mapper).has_value());
    EXPECT_FALSE(petit::GlenSellVision::parse_slider_qty_pair({{"6/5", box, 0.98}}, mapper).has_value());

    // 3. Flat JSON without day field must NOT match target day (fail-closed)
    const auto empty_day_rec = petit::TodayFishingRecord::load_from_json(
        R"({"species_counts":{"金枪鱼":5}})", "default", "2026-04-06");
    EXPECT_TRUE(empty_day_rec.ok());
    EXPECT_EQ(empty_day_rec.value.total_caught(), 0);

    // 4. safe_glen_swipe blocks trajectories crossing forbidden sell button zone
    RecordingTouch touch;
    SimClock clock;
    petit::TouchGuard guard(touch, petit::BackendCapability{});
    petit::TaskContext ctx{};
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    const petit::Rect fzone = petit::GlenSellVision::forbidden_sell_button_roi(mapper);
    EXPECT_FALSE(petit::GlenSellVision::safe_glen_swipe(
        ctx, petit::Point{fzone.x - 40, fzone.y + fzone.h / 2},
        petit::Point{fzone.x + fzone.w + 40, fzone.y + fzone.h / 2}, 300));
    EXPECT_TRUE(petit::GlenSellVision::safe_glen_swipe(
        ctx, petit::Point{300, 500}, petit::Point{300, 250}, 300));

    // 5. compute_bag_grid_signature returns valid 32x32 GRAY8 signature
    petit::Image frame(1280, 720, petit::PixelFormat::BGR24);
    frame.fill_bgr(120, 140, 160);
    const petit::Image sig = petit::GlenSellVision::compute_bag_grid_signature(frame.view(), mapper);
    EXPECT_EQ(sig.width(), 32);
    EXPECT_EQ(sig.height(), 32);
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
    std::cout << "[test_glen_sell] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
