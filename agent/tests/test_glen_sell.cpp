#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/glen_sell.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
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

namespace {

void append_le32_gs(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void append_le16_gs(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

std::vector<std::uint8_t> make_bpbk_bytes_gs(const std::vector<std::array<float, 128>>& rows) {
    std::vector<std::uint8_t> out{'B', 'P', 'B', 'K'};
    append_le32_gs(out, 1u);
    append_le32_gs(out, static_cast<std::uint32_t>(rows.size()));
    append_le32_gs(out, 128u);
    append_le32_gs(out, 0u);
    for (const auto& r : rows) {
        for (float f : r) {
            append_le16_gs(out, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    return out;
}

std::array<float, 128> unit_axis_gs(int axis) {
    std::array<float, 128> v{};
    v[static_cast<std::size_t>(axis)] = 1.0f;
    return v;
}

petit::BackpackPrototypeBank make_glen_test_bank() {
    petit::BackpackPrototypeBank bank;
    const std::vector<std::array<float, 128>> protos = {
        unit_axis_gs(0), // 0: 金枪鱼
        unit_axis_gs(1), // 1: 鲈鱼
        unit_axis_gs(2), // 2: 海星 (shore)
        unit_axis_gs(3), // 3: 黄金金枪鱼 (alias -> 金枪鱼)
    };
    const auto br = bank.load_bank_bytes(make_bpbk_bytes_gs(protos));
    EXPECT_TRUE(br.ok());
    const char* catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 41001, "n": "金枪鱼", "t": "Creatures", "c": 0},
            {"id": 41002, "n": "鲈鱼", "t": "Creatures", "c": 0},
            {"id": 30050, "n": "海星", "t": "Creatures", "c": 0},
            {"id": 41099, "n": "黄金金枪鱼", "t": "Creatures", "c": 0}
        ],
        "aliases": {
            "黄金金枪鱼": "金枪鱼"
        }
    })";
    const auto cr = bank.load_catalog_json(catalog_json);
    EXPECT_TRUE(cr.ok());
    return bank;
}

void paint_glen_tile_icon(petit::Image& frame, const petit::Rect& tile,
                          std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const petit::Rect crop = petit::GlenSellVision::compute_slot_icon_crop(tile);
    const petit::Rect inner{crop.x + crop.w / 6, crop.y + crop.h / 6,
                            crop.w * 2 / 3, crop.h * 2 / 3};
    frame.fill_rect_bgr(inner, b, g, r);
    // 中心加入高对比色块确保 is_tile_occupied 稳定判定为占用
    const petit::Rect dot{crop.x + crop.w * 3 / 8, crop.y + crop.h * 3 / 8,
                          crop.w / 4, crop.h / 4};
    frame.fill_rect_bgr(dot, static_cast<std::uint8_t>(b / 2),
                        static_cast<std::uint8_t>(g / 2),
                        static_cast<std::uint8_t>(r / 2));
}

std::array<float, 3> sample_nchw_center_rgb_gs(const float* nchw) {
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

} // namespace

PETIT_TEST(glen_sell_square_icon_crop_geometry_and_prefilter) {
    petit::CoordMapper mapper(1280, 720);
    const auto slots = petit::GlenSellVision::compute_grid_slot_rects(mapper);
    EXPECT_EQ(slots.size(), 20u);

    for (const petit::Rect& tile : slots) {
        const petit::Rect crop = petit::GlenSellVision::compute_slot_icon_crop(tile);
        // 严格无畸变正方形，且完整位于原格位内部并上偏至鱼图标区域（避开底部堆叠角标）
        EXPECT_EQ(crop.w, crop.h);
        EXPECT_TRUE(crop.w >= 64 && crop.w <= 76);
        EXPECT_TRUE(crop.x >= tile.x && crop.right() <= tile.right());
        EXPECT_TRUE(crop.y >= tile.y && crop.bottom() <= tile.bottom());
        const double expected_cy = static_cast<double>(tile.y) + static_cast<double>(tile.h) * 0.40;
        EXPECT_TRUE(std::abs(static_cast<double>(crop.center().y) - expected_cy) <= 2.5);
    }

    const auto catalog = make_test_catalog();
    const auto bank = make_glen_test_bank();
    petit::TodayFishingRecord rec{};
    rec.species_counts["金枪鱼"] = 2;

    petit::GlenSellConfig cfg{};
    cfg.quota_mode = petit::GlenQuotaMode::TodayQuota;
    cfg.exclude_radiant = true;
    petit::GlenSellPlanner planner(cfg, catalog, rec);

    // 1. Radiant (直接判定 + Gold/Radiant 边界 rarity_probs[4] >= 0.25f)
    petit::BackpackSlotPrediction p_rad{};
    p_rad.confidence = petit::BackpackMatchConfidence::High;
    p_rad.canonical_name = "金枪鱼";
    p_rad.rarity = petit::BackpackItemRarity::Radiant;
    p_rad.rarity_probs = {0.01f, 0.01f, 0.02f, 0.06f, 0.90f};
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_rad, cfg, planner, rec, &bank),
              petit::GlenSkipReason::Radiant);

    petit::BackpackSlotPrediction p_rad_edge = p_rad;
    p_rad_edge.rarity = petit::BackpackItemRarity::Gold;
    p_rad_edge.rarity_probs = {0.05f, 0.05f, 0.10f, 0.52f, 0.28f};
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_rad_edge, cfg, planner, rec, &bank),
              petit::GlenSkipReason::Radiant);

    // 2. 非水产与未知物种
    petit::BackpackSlotPrediction p_shore{};
    p_shore.confidence = petit::BackpackMatchConfidence::High;
    p_shore.canonical_name = "海星";
    p_shore.rarity = petit::BackpackItemRarity::Normal;
    p_shore.rarity_probs = {0.95f, 0.02f, 0.01f, 0.01f, 0.01f};
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_shore, cfg, planner, rec, &bank),
              petit::GlenSkipReason::NotAquatic);

    petit::BackpackSlotPrediction p_unk = p_shore;
    p_unk.canonical_name = "神秘木头";
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_unk, cfg, planner, rec, &bank),
              petit::GlenSkipReason::UnknownSpecies);

    // 3. 非今日渔获跳过，今日目标鱼及别名放行至气泡复核
    petit::BackpackSlotPrediction p_not_today = p_shore;
    p_not_today.canonical_name = "鲈鱼";
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_not_today, cfg, planner, rec, &bank),
              petit::GlenSkipReason::NotCaughtToday);

    petit::BackpackSlotPrediction p_target = p_shore;
    p_target.canonical_name = "金枪鱼";
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_target, cfg, planner, rec, &bank),
              petit::GlenSkipReason::None);

    petit::BackpackSlotPrediction p_alias = p_shore;
    p_alias.canonical_name = "黄金金枪鱼";
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_alias, cfg, planner, rec, &bank),
              petit::GlenSkipReason::None);

    // 4. Uncertain 放行回退点击与气泡 OCR
    petit::BackpackSlotPrediction p_unc = p_rad;
    p_unc.confidence = petit::BackpackMatchConfidence::Uncertain;
    EXPECT_EQ(petit::prefilter_glen_slot_prediction(p_unc, cfg, planner, rec, &bank),
              petit::GlenSkipReason::None);
}

PETIT_TEST(glen_sell_model_batch_skips_radiant_and_nontarget_zero_clicks) {
    petit::CoordMapper mapper(1280, 720);
    const auto slots = petit::GlenSellVision::compute_grid_slot_rects(mapper);
    const auto catalog = make_test_catalog();
    petit::TodayFishingRecord rec{};
    rec.species_counts["金枪鱼"] = 3;

    petit::Image base_frame(1280, 720, petit::PixelFormat::BGR24);
    base_frame.fill_bgr(235, 240, 245);
    // 2 颗金星（供点击气泡复核时识别为 2 星合法鱼类）
    base_frame.fill_rect_bgr({570, 120, 24, 18}, 40, 200, 245);
    base_frame.fill_rect_bgr({570, 145, 24, 18}, 40, 200, 245);

    // 5 个非空格位：
    // slot 0: 洋红 -> High 金枪鱼 + Radiant（严禁点击！）
    // slot 1: 青色 -> High 海星 (NotAquatic，严禁点击！)
    // slot 2: 纯蓝 -> High 鲈鱼 (NotCaughtToday，严禁点击！)
    // slot 3: 纯红 -> High 金枪鱼 (Normal，今日目标鱼 -> 点击并选中 2 条)
    // slot 4: 纯绿 -> Uncertain (新鱼回退点击 -> 气泡识别金枪鱼，命中剩余配额 1 条)
    paint_glen_tile_icon(base_frame, slots[0], 240, 20, 240);
    paint_glen_tile_icon(base_frame, slots[1], 240, 240, 20);
    paint_glen_tile_icon(base_frame, slots[2], 240, 20, 20);
    paint_glen_tile_icon(base_frame, slots[3], 20, 20, 240);
    paint_glen_tile_icon(base_frame, slots[4], 20, 240, 20);

    petit::BackpackItemRecognizer bp;
    bp.set_bank(make_glen_test_bank());
    bp.set_infer_hook_for_test([](const float* nchw,
                                  std::vector<float>& emb,
                                  std::vector<float>& quality,
                                  std::vector<float>& state,
                                  std::string&) -> bool {
        const auto rgb = sample_nchw_center_rgb_gs(nchw);
        emb.assign(128u, 0.0f);
        quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f}; // Normal
        state = {-4.0f, -4.0f, -4.0f, -4.0f};
        if (rgb[0] > 0.55f && rgb[2] > 0.55f && rgb[1] < 0.35f) {
            // 洋红：金枪鱼 + Radiant
            emb[0] = 1.0f;
            quality = {-4.0f, -4.0f, -4.0f, 0.0f, 7.0f};
        } else if (rgb[1] > 0.55f && rgb[2] > 0.55f && rgb[0] < 0.35f) {
            // 青色：海星
            emb[2] = 1.0f;
        } else if (rgb[2] > 0.55f && rgb[0] < 0.35f && rgb[1] < 0.35f) {
            // 纯蓝：鲈鱼
            emb[1] = 1.0f;
        } else if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
            // 纯红：金枪鱼
            emb[0] = 1.0f;
        } else {
            // 纯绿：Uncertain（正交轴 50，不匹配任何原型）
            emb[50] = 1.0f;
        }
        return true;
    });

    int active_slot = -1;
    int cur_slider_qty = 3;
    RecordingTouch touch;
    SimClock clock;
    petit::TouchGuard guard(touch, petit::BackendCapability{});
    FnFrameSource frames([&]() { return base_frame.clone(); });

    const petit::Rect bubble_roi = petit::GlenSellVision::bubble_name_roi(mapper);
    const petit::Rect slider_roi = petit::GlenSellVision::slider_qty_roi(mapper);
    const petit::Point minus_pt = petit::GlenSellVision::slider_minus_point(mapper);
    const petit::Point plus_pt = petit::GlenSellVision::slider_plus_point(mapper);

    class TrackingTouch final : public petit::ITouchBackend {
    public:
        std::vector<TouchPt> clicks;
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
    } track_touch;

    track_touch.on_click = [&](int x, int y) {
        if (std::abs(x - minus_pt.x) <= 15 && std::abs(y - minus_pt.y) <= 15) {
            if (cur_slider_qty > 1) --cur_slider_qty;
            return;
        }
        if (std::abs(x - plus_pt.x) <= 15 && std::abs(y - plus_pt.y) <= 15) {
            if (cur_slider_qty < 3) ++cur_slider_qty;
            return;
        }
        for (int i = 0; i < static_cast<int>(slots.size()); ++i) {
            if (x >= slots[static_cast<std::size_t>(i)].x &&
                x < slots[static_cast<std::size_t>(i)].right() &&
                y >= slots[static_cast<std::size_t>(i)].y &&
                y < slots[static_cast<std::size_t>(i)].bottom()) {
                active_slot = i;
                cur_slider_qty = 3;
                break;
            }
        }
    };
    petit::TouchGuard track_guard(track_touch, petit::BackendCapability{});

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.x >= 880 && roi.y >= 35 && roi.w <= 60) {
            return {{"3", {roi.x + 4, roi.y + 4, 16, 16}, 0.99}};
        }
        if (roi.x == bubble_roi.x && roi.y == bubble_roi.y) {
            if (active_slot == 3 || active_slot == 4) {
                return {{"金枪鱼", {bubble_roi.x + 20, bubble_roi.y + 20, 80, 28}, 0.99}};
            }
            return {};
        }
        if (roi.x == slider_roi.x && roi.y == slider_roi.y) {
            return {{std::to_string(cur_slider_qty) + "/3",
                     {slider_roi.x + 10, slider_roi.y + 10, 50, 20},
                     0.99}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &track_guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;

    petit::GlenSellConfig cfg{};
    cfg.quota_mode = petit::GlenQuotaMode::TodayQuota;
    cfg.reserve_count = 1;
    cfg.max_scroll_pages = 1;

    const auto res = petit::run_glen_sell_daily_fish(ctx, cfg, &catalog, &rec, &bp);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.summary.slots_selected, 2);
    EXPECT_EQ(res.summary.total_selected_qty, 3);
    EXPECT_EQ(res.summary.skip_counts.at(petit::GlenSkipReason::Radiant), 1);
    EXPECT_EQ(res.summary.skip_counts.at(petit::GlenSkipReason::NotAquatic), 1);
    EXPECT_EQ(res.summary.skip_counts.at(petit::GlenSkipReason::NotCaughtToday), 1);

    // 验证 slots 0/1/2 绝对零点击，且全过程零点击触碰出售禁区
    int clicked_slot012 = 0;
    int clicked_slot3 = 0;
    int clicked_slot4 = 0;
    for (const auto& pt : track_touch.clicks) {
        EXPECT_FALSE(petit::GlenSellVision::is_point_in_forbidden_sell_zone({pt.x, pt.y}, mapper));
        for (int i = 0; i < 3; ++i) {
            const auto& r = slots[static_cast<std::size_t>(i)];
            if (pt.x >= r.x && pt.x < r.right() && pt.y >= r.y && pt.y < r.bottom()) ++clicked_slot012;
        }
        if (pt.x >= slots[3].x && pt.x < slots[3].right() && pt.y >= slots[3].y && pt.y < slots[3].bottom()) {
            ++clicked_slot3;
        }
        if (pt.x >= slots[4].x && pt.x < slots[4].right() && pt.y >= slots[4].y && pt.y < slots[4].bottom()) {
            ++clicked_slot4;
        }
    }
    EXPECT_EQ(clicked_slot012, 0);
    EXPECT_EQ(clicked_slot3, 1);
    EXPECT_EQ(clicked_slot4, 1);

    // 补充验证：识别器熔断 / nullptr 时回退传统路径仍能正常选中目标鱼
    petit::BackpackItemRecognizer failing_bp;
    failing_bp.set_bank(make_glen_test_bank());
    failing_bp.set_infer_hook_for_test([](const float*, std::vector<float>&, std::vector<float>&,
                                          std::vector<float>&, std::string& err) {
        err = "injected_infer_error";
        return false;
    });
    petit::Image single_frame(1280, 720, petit::PixelFormat::BGR24);
    single_frame.fill_bgr(235, 240, 245);
    single_frame.fill_rect_bgr({570, 120, 24, 18}, 40, 200, 245);
    single_frame.fill_rect_bgr({570, 145, 24, 18}, 40, 200, 245);
    paint_glen_tile_icon(single_frame, slots[3], 20, 20, 240);
    FnFrameSource single_frames([&]() { return single_frame.clone(); });
    ctx.frames = &single_frames;
    active_slot = -1;
    cur_slider_qty = 3;

    const auto fb_res = petit::run_glen_sell_daily_fish(ctx, cfg, &catalog, &rec, &failing_bp);
    EXPECT_TRUE(fb_res.ok);
    EXPECT_EQ(fb_res.summary.slots_selected, 1);
    EXPECT_EQ(fb_res.summary.total_selected_qty, 2);

    active_slot = -1;
    cur_slider_qty = 3;
    const auto null_res = petit::run_glen_sell_daily_fish(ctx, cfg, &catalog, &rec, nullptr);
    EXPECT_TRUE(null_res.ok);
    EXPECT_EQ(null_res.summary.slots_selected, 1);
    EXPECT_EQ(null_res.summary.total_selected_qty, 2);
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
