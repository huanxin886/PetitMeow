#include "petit/cooking_scan_explore.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "petit/backpack_scan.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/touch_guard.hpp"
#include "test_framework.hpp"

namespace {

constexpr std::string_view kMetricPrefix = "@@PETIT:METRIC@@";

struct FakeClock final : petit::IClock {
    double now = 0.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override {
        if (s > 0.0) now += s;
    }
};

struct FakeTouch final : petit::ITouchBackend {
    std::vector<petit::Point> clicks;
    int swipes = 0;
    std::function<void(int, int)> on_click;
    std::function<void()> on_swipe;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipes;
        if (on_swipe) on_swipe();
        return true;
    }
};

struct FakeFrameSource final : petit::IFrameSource {
    std::function<petit::Image()> provider;
    petit::Result<petit::Image> capture() override {
        if (!provider) return petit::Result<petit::Image>::failure("no_provider");
        return petit::Result<petit::Image>::success(provider());
    }
};

struct FakeOcr final : petit::IOcrProvider {
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        if (!fn) return {};
        return fn(frame, roi);
    }
};

std::vector<petit::JsonValue> extract_metrics(const std::vector<std::string>& logs,
                                              std::string_view expected_phase) {
    std::vector<petit::JsonValue> out;
    for (const auto& line : logs) {
        if (line.rfind(kMetricPrefix, 0) != 0) continue;
        std::string_view body(line);
        body.remove_prefix(kMetricPrefix.size());
        while (!body.empty() && body.front() == ' ') body.remove_prefix(1);
        const auto parsed = petit::parse_json(body);
        if (!parsed.ok() || !parsed.value.is_object()) continue;
        const auto* ph = parsed.value.find("phase");
        if (ph != nullptr && ph->is_string() && ph->as_string() == expected_phase) {
            out.push_back(parsed.value);
        }
    }
    return out;
}

void fill_rect_bgr(petit::Image& img, const petit::Rect& r, std::uint8_t b, std::uint8_t g, std::uint8_t rv) {
    const petit::Rect c = r.clamped(img.width(), img.height());
    for (int y = c.y; y < c.bottom(); ++y) {
        for (int x = c.x; x < c.right(); ++x) {
            img.set_bgr(x, y, b, g, rv);
        }
    }
}

void draw_recipe_card(petit::Image& img, int x, int y, int w, int h, bool pending, bool dimmed, bool padlock) {
    if (dimmed) {
        fill_rect_bgr(img, {x, y, w, h}, 148, 158, 161);
        // 内部模拟菜品图案，保留四边 70%+ 灰暗矩形边框以通过 detect_catalog_cards 校验。
        fill_rect_bgr(img, {x + 18, y + 18, w - 36, h - 36}, 95, 110, 120);
    } else {
        fill_rect_bgr(img, {x, y, w, h}, 224, 246, 248);
    }
    if (pending) {
        // 底部青蓝色「待掌握」飘带（BGR [125..204, 130..194, 45..109]）。
        const int cx = x + w / 2;
        fill_rect_bgr(img, {cx - 50, y + h - 30, 100, 22}, 170, 162, 72);
    }
    if (padlock) {
        // 中央棕色等级锁（BGR [58..76, 98..112, 128..146]，宽 18 高 22）。
        const int cx = x + w / 2;
        const int cy = y + h / 2;
        fill_rect_bgr(img, {cx - 9, cy - 11, 18, 22}, 66, 105, 136);
    }
}

// 绘制一个带圆环高白奶油描边与指定底色的右侧烹饪食材槽（720p x=1280-87=1193）。
void draw_cook_slot(petit::Image& img, int cx, int cy, std::array<std::uint8_t, 3> bg_bgr) {
    const int rad = 43;
    for (int dy = -rad; dy <= rad; ++dy) {
        const int y = cy + dy;
        if (y < 0 || y >= img.height()) continue;
        for (int dx = -rad; dx <= rad; ++dx) {
            const int x = cx + dx;
            if (x < 0 || x >= img.width()) continue;
            const double d = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
            if (d >= 37.5 && d <= 41.5) {
                img.set_bgr(x, y, 245, 248, 250);
            } else if (d < 37.5) {
                img.set_bgr(x, y, bg_bgr[0], bg_bgr[1], bg_bgr[2]);
            }
        }
    }
}

// 绘制合成 720p 高品质/焕彩确认弹窗结构（匹配 match_hq_modal_structure）。
void draw_confirm_modal_structure(petit::Image& img) {
    // 深棕顶栏
    fill_rect_bgr(img, {160, 72, 960, 74}, 61, 65, 67);
    // 米白主体
    fill_rect_bgr(img, {160, 146, 960, 440}, 212, 234, 236);
    // 底部双深色胶囊按钮
    fill_rect_bgr(img, {400, 595, 220, 54}, 42, 46, 53);
    fill_rect_bgr(img, {655, 595, 220, 54}, 42, 46, 53);
}

// 构建带高频纹理的可匹配模板按钮，便于合成帧中稳定通过 CCoeffNormed >= 0.72。
petit::Image make_textured_button(int w, int h, std::array<std::uint8_t, 3> base_bgr, int seed) {
    petit::Image img(w, h, 3, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const int wave = (((x * 3 + y * 5 + seed * 17) / 6) % 2 == 0) ? 18 : -18;
            auto clamp_u8 = [](int v) -> std::uint8_t {
                return static_cast<std::uint8_t>(std::clamp(v, 0, 255));
            };
            img.set_bgr(x, y,
                        clamp_u8(static_cast<int>(base_bgr[0]) + wave),
                        clamp_u8(static_cast<int>(base_bgr[1]) + wave),
                        clamp_u8(static_cast<int>(base_bgr[2]) + wave));
        }
    }
    return img;
}

void blit(petit::Image& dst, const petit::Image& src, int dx, int dy) {
    for (int y = 0; y < src.height(); ++y) {
        if (dy + y < 0 || dy + y >= dst.height()) continue;
        for (int x = 0; x < src.width(); ++x) {
            if (dx + x < 0 || dx + x >= dst.width()) continue;
            const auto* p = src.ptr(x, y);
            dst.set_bgr(dx + x, dy + y, p[0], p[1], p[2]);
        }
    }
}

// 绘制 720p 左侧 4 列选料列表单格（含背景底环、非灰显纹理、堆叠数字与可选橙色「-」已选角标）。
void draw_picker_cell(petit::Image& img,
                      int cx,
                      int cy,
                      std::array<std::uint8_t, 3> bg_bgr,
                      int count,
                      bool orange_minus) {
    petit::Image cell(petit::kBagCellSize, petit::kBagCellSize, petit::PixelFormat::BGR24, 0);
    cell.fill_bgr(212, 234, 236);
    const int mid = petit::kBagCellSize / 2;
    for (int y = 0; y < petit::kBagCellSize; ++y) {
        for (int x = 0; x < petit::kBagCellSize; ++x) {
            const double d = std::hypot(static_cast<double>(x - mid), static_cast<double>(y - mid));
            if (d <= 30.0) {
                cell.set_bgr(x, y, bg_bgr[0], bg_bgr[1], bg_bgr[2]);
            }
            if (d <= 16.0) {
                const bool stripe = ((x + y) % 4) < 2;
                cell.set_bgr(x, y, stripe ? 35 : 235, stripe ? 45 : 230, stripe ? 55 : 225);
            }
        }
    }
    if (count >= 2) {
        petit::render_bag_number_glyph_for_test(cell, count);
    }
    blit(img, cell, cx - mid, cy - mid);
    if (orange_minus) {
        const int bx = cx + 13;
        const int by = cy - 24;
        for (int dy = -7; dy <= 7; ++dy) {
            for (int dx = -7; dx <= 7; ++dx) {
                if (dx * dx + dy * dy <= 49) {
                    img.set_bgr(bx + dx, by + dy, 25, 130, 245);
                }
            }
        }
    }
}

// ============================================================================
// 测试 1：配置解析与 fail-closed 边界校验
// ============================================================================

PETIT_TEST(ConfigParsingAndValidation) {
    // 1. CookingInventoryScanConfig
    const auto inv_def = petit::CookingInventoryScanConfig::from_json("");
    EXPECT_TRUE(inv_def.valid);
    EXPECT_EQ(inv_def.max_scroll_pages, 18);
    EXPECT_EQ(inv_def.columns, 4);
    EXPECT_TRUE(inv_def.read_unknown_card_ocr);

    const auto inv_ok = petit::CookingInventoryScanConfig::from_json(
        R"({"session":"s1","account_key":"acct_hash","max_scroll_pages":12,"columns":4,"read_unknown_card_ocr":false,"end_repeats":3})");
    EXPECT_TRUE(inv_ok.valid);
    EXPECT_EQ(inv_ok.session, std::string("s1"));
    EXPECT_EQ(inv_ok.account_key, std::string("acct_hash"));
    EXPECT_EQ(inv_ok.max_scroll_pages, 12);
    EXPECT_FALSE(inv_ok.read_unknown_card_ocr);
    EXPECT_EQ(inv_ok.end_repeats, 3);

    EXPECT_FALSE(petit::CookingInventoryScanConfig::from_json("{bad").valid);
    EXPECT_FALSE(petit::CookingInventoryScanConfig::from_json(R"({"max_scroll_pages":0})").valid);
    EXPECT_FALSE(petit::CookingInventoryScanConfig::from_json(R"({"max_scroll_pages":999})").valid);

    // 2. CookingRecipeScanConfig
    const auto rec_ok = petit::CookingRecipeScanConfig::from_json(
        R"({"tabs":["simple",1,"宴客","simple"],"max_scroll_pages_per_tab":6})");
    EXPECT_TRUE(rec_ok.valid);
    EXPECT_EQ(rec_ok.tabs.size(), std::size_t{3});
    EXPECT_EQ(rec_ok.tabs[0], 0);
    EXPECT_EQ(rec_ok.tabs[1], 1);
    EXPECT_EQ(rec_ok.tabs[2], 2);
    EXPECT_EQ(rec_ok.max_scroll_pages_per_tab, 6);

    EXPECT_FALSE(petit::CookingRecipeScanConfig::from_json(R"({"tabs":[5]})").valid);
    EXPECT_FALSE(petit::CookingRecipeScanConfig::from_json(R"({"tabs":["unknown_tab"]})").valid);

    // 3. RecipeExploreConfig
    const auto exp_def = petit::RecipeExploreConfig::from_json("");
    EXPECT_TRUE(exp_def.valid);
    EXPECT_TRUE(exp_def.mode == petit::RecipeExploreMode::Hint);
    EXPECT_TRUE(exp_def.max_quality == petit::CookMaxQuality::Blue);
    EXPECT_EQ(exp_def.reserve, 1);
    EXPECT_EQ(exp_def.max_runs, 5);
    EXPECT_FALSE(exp_def.confirm_rare);

    const auto exp_cur = petit::RecipeExploreConfig::from_json(
        R"({"mode":"current","max_quality":"purple","reserve":3,"max_runs":10,"confirm_rare":true,"excluded_items":["30161",41001]})");
    EXPECT_TRUE(exp_cur.valid);
    EXPECT_TRUE(exp_cur.mode == petit::RecipeExploreMode::Current);
    EXPECT_TRUE(exp_cur.max_quality == petit::CookMaxQuality::Purple);
    EXPECT_EQ(exp_cur.reserve, 3);
    EXPECT_EQ(exp_cur.effective_max_runs(), 1); // current 模式强制单道
    EXPECT_TRUE(exp_cur.confirm_rare);
    EXPECT_EQ(exp_cur.excluded_items.size(), std::size_t{2});

    const auto exp_cat = petit::RecipeExploreConfig::from_json(
        R"({"mode":"catalog","max_quality":"gold","reserve":0,"max_runs":8,"rescan":true})");
    EXPECT_TRUE(exp_cat.valid);
    EXPECT_TRUE(exp_cat.mode == petit::RecipeExploreMode::Catalog);
    EXPECT_EQ(exp_cat.effective_max_runs(), 8);
    EXPECT_TRUE(exp_cat.rescan);

    // 4. RecipeExploreConfig plan_json 覆写（对齐 CookingExplorePanel RecipeExploreLaunchConfig.toActionParamJson()）
    const auto exp_plan = petit::RecipeExploreConfig::from_json(
        R"({"mode":"hint","max_quality":"blue","reserve":1,"max_runs":5,"confirm_rare":false,"one_dish":false,"rescan":false,"plan_json":"{\"mode\":\"pending\",\"max_quality\":\"purple\",\"reserve\":2,\"max_runs\":12,\"confirm_rare\":true,\"one_dish\":false,\"rescan\":true}"})");
    EXPECT_TRUE(exp_plan.valid);
    EXPECT_TRUE(exp_plan.mode == petit::RecipeExploreMode::Pending);
    EXPECT_TRUE(exp_plan.max_quality == petit::CookMaxQuality::Purple);
    EXPECT_EQ(exp_plan.reserve, 2);
    EXPECT_EQ(exp_plan.effective_max_runs(), 12);
    EXPECT_TRUE(exp_plan.confirm_rare);
    EXPECT_FALSE(exp_plan.one_dish);
    EXPECT_TRUE(exp_plan.rescan);

    const auto exp_empty_plan = petit::RecipeExploreConfig::from_json(
        R"({"mode":"current","max_quality":"white","reserve":0,"plan_json":"   "})");
    EXPECT_TRUE(exp_empty_plan.valid);
    EXPECT_TRUE(exp_empty_plan.mode == petit::RecipeExploreMode::Current);
    EXPECT_TRUE(exp_empty_plan.one_dish);

    const auto exp_bad_plan = petit::RecipeExploreConfig::from_json(R"({"plan_json":"{bad_json"})");
    EXPECT_FALSE(exp_bad_plan.valid);
    EXPECT_EQ(exp_bad_plan.invalid_reason, std::string("invalid_plan_json"));

    EXPECT_FALSE(petit::RecipeExploreConfig::from_json(R"({"mode":"invalid_mode"})").valid);
    EXPECT_FALSE(petit::RecipeExploreConfig::from_json(R"({"max_quality":"radiant"})").valid);
    EXPECT_FALSE(petit::RecipeExploreConfig::from_json(R"({"reserve":-1})").valid);
    EXPECT_FALSE(petit::RecipeExploreConfig::from_json(R"({"max_runs":0})").valid);
}

// ============================================================================
// 测试 2：安全护栏真值表（炫彩/未知/超品质/保留件数/confirm_rare）
// ============================================================================

PETIT_TEST(ExploreSafetyGuardrailsTruthTable) {
    using petit::CookConfirmModalKind;
    using petit::CookMaxQuality;
    using petit::MobileCookSlotRarity;
    std::string reason;

    // 炫彩与未知品质：即使 max_quality=Gold 且 reserve=0 也绝对禁止！
    EXPECT_FALSE(petit::is_explore_slot_safe(MobileCookSlotRarity::Radiant, CookMaxQuality::Gold, 99, 0, &reason));
    EXPECT_EQ(reason, std::string("radiant_slot"));
    EXPECT_FALSE(petit::is_explore_slot_safe(MobileCookSlotRarity::Unknown, CookMaxQuality::Gold, 99, 0, &reason));
    EXPECT_EQ(reason, std::string("unknown_slot"));

    // 品质上限严格阻断
    EXPECT_FALSE(petit::is_explore_slot_safe(MobileCookSlotRarity::Blue, CookMaxQuality::White, 10, 0, &reason));
    EXPECT_EQ(reason, std::string("blue_slot"));
    EXPECT_FALSE(petit::is_explore_slot_safe(MobileCookSlotRarity::Purple, CookMaxQuality::Blue, 10, 0, &reason));
    EXPECT_EQ(reason, std::string("purple_slot"));
    EXPECT_FALSE(petit::is_explore_slot_safe(MobileCookSlotRarity::Gold, CookMaxQuality::Purple, 10, 0, &reason));
    EXPECT_EQ(reason, std::string("gold_slot"));
    EXPECT_TRUE(petit::is_explore_slot_safe(MobileCookSlotRarity::Gold, CookMaxQuality::Gold, 10, 1, &reason));

    // reserve 护栏：数量未读清或 count <= reserve 必拦截，count >= reserve + 1 放行
    EXPECT_FALSE(petit::is_explore_slot_safe(MobileCookSlotRarity::Normal, CookMaxQuality::Blue, std::nullopt, 1, &reason));
    EXPECT_EQ(reason, std::string("reserve_unreadable"));
    EXPECT_FALSE(petit::is_explore_slot_safe(MobileCookSlotRarity::Normal, CookMaxQuality::Blue, 2, 2, &reason));
    EXPECT_EQ(reason, std::string("reserve_guard"));
    EXPECT_TRUE(petit::is_explore_slot_safe(MobileCookSlotRarity::Normal, CookMaxQuality::Blue, 3, 2, &reason));

    // 弹窗自动确认红线：RadiantCreature / Unknown 永远 false（即使 confirm_rare=true & Gold）
    EXPECT_FALSE(petit::can_confirm_explore_modal(CookConfirmModalKind::RadiantCreature, CookMaxQuality::Gold, true, &reason));
    EXPECT_EQ(reason, std::string("radiant_confirm_modal"));
    EXPECT_FALSE(petit::can_confirm_explore_modal(CookConfirmModalKind::Unknown, CookMaxQuality::Gold, true, &reason));
    EXPECT_EQ(reason, std::string("unknown_confirm_modal"));

    // HighQualityOnly 仅在 confirm_rare=true 且 max_quality >= Purple 时放行
    EXPECT_FALSE(petit::can_confirm_explore_modal(CookConfirmModalKind::HighQualityOnly, CookMaxQuality::Gold, false, &reason));
    EXPECT_EQ(reason, std::string("confirm_rare_disabled"));
    EXPECT_FALSE(petit::can_confirm_explore_modal(CookConfirmModalKind::HighQualityOnly, CookMaxQuality::Blue, true, &reason));
    EXPECT_EQ(reason, std::string("quality_cap_blocks_confirm"));
    EXPECT_TRUE(petit::can_confirm_explore_modal(CookConfirmModalKind::HighQualityOnly, CookMaxQuality::Purple, true, &reason));
    EXPECT_TRUE(petit::can_confirm_explore_modal(CookConfirmModalKind::HighQualityOnly, CookMaxQuality::Gold, true, &reason));
}

// ============================================================================
// 测试 3：菜谱熟练度、等级与计数 OCR 解析
// ============================================================================

PETIT_TEST(RecipeOcrParsers) {
    EXPECT_EQ(petit::parse_recipe_proficiency_tier("待掌握").value_or(-1), 0);
    EXPECT_EQ(petit::parse_recipe_proficiency_tier("Pending").value_or(-1), 0);
    EXPECT_EQ(petit::parse_recipe_proficiency_tier("入门").value_or(-1), 1);
    EXPECT_EQ(petit::parse_recipe_proficiency_tier("熟练").value_or(-1), 2);
    EXPECT_EQ(petit::parse_recipe_proficiency_tier("精通").value_or(-1), 3);
    EXPECT_EQ(petit::parse_recipe_proficiency_tier("完美").value_or(-1), 4);
    EXPECT_EQ(petit::parse_recipe_proficiency_tier("Perfect").value_or(-1), 4);
    EXPECT_FALSE(petit::parse_recipe_proficiency_tier("未解锁").has_value());

    EXPECT_EQ(petit::parse_cooking_level_from_ocr("烹饪等级 8").value_or(-1), 8);
    EXPECT_EQ(petit::parse_cooking_level_from_ocr("Lv.12").value_or(-1), 12);
    EXPECT_EQ(petit::parse_cooking_level_from_ocr("烹饪能力 5 级").value_or(-1), 5);
    EXPECT_FALSE(petit::parse_cooking_level_from_ocr("Lv.0").has_value());

    const auto c1 = petit::parse_recipe_tab_counts_from_ocr("已掌握 8/12");
    EXPECT_TRUE(c1.has_value());
    EXPECT_EQ(c1->first, 8);
    EXPECT_EQ(c1->second, 12);
    EXPECT_FALSE(petit::parse_recipe_tab_counts_from_ocr("15/10").has_value());
}

// ============================================================================
// 测试 4：扫描料理库存（只读翻页、上限截断、事件 Schema、空帧闭合）
// ============================================================================

PETIT_TEST(CookingInventoryScanReadOnlyAndPaginationLimit) {
    FakeClock clock{};
    FakeTouch touch{};
    FakeOcr ocr{};
    petit::CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;

    // 4a. 正常 2 页到静止底：验证零烹饪点击 + 发射 cooking_inventory_scan_result
    int page_idx = 0;
    FakeFrameSource frames{};
    frames.provider = [&]() {
        petit::Image img(1280, 720, 3, static_cast<std::uint8_t>(page_idx == 0 ? 40 : 65));
        return img;
    };
    touch.on_swipe = [&]() {
        if (page_idx < 1) ++page_idx; // 第 2 次及之后静止到底
    };
    ocr.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y < 140) return {}; // 无「全部」按钮
        if (page_idx == 0) {
            return {{"苹果 x8", {100, 180, 80, 24}, 0.95}, {"鸡蛋 x5", {200, 180, 80, 24}, 0.95}};
        }
        return {{"牛奶 x4", {100, 180, 80, 24}, 0.95}};
    };

    petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::CookingInventoryScanConfig cfg{};
    cfg.session = "scan-01";
    cfg.max_scroll_pages = 5;
    cfg.end_repeats = 1;
    cfg.scroll_settle_s = 0.01;
    cfg.tap_settle_s = 0.01;

    const auto res = petit::run_cooking_inventory_scan(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.complete);
    EXPECT_FALSE(res.truncated);
    EXPECT_EQ(res.items.size(), std::size_t{3});
    EXPECT_EQ(res.items.at("苹果")[0], 8);
    EXPECT_EQ(res.items.at("鸡蛋")[0], 5);
    EXPECT_EQ(res.items.at("牛奶")[0], 4);
    EXPECT_TRUE(touch.clicks.empty()); // 只读扫描绝不误点任何烹饪/探索按钮

    const auto metrics = extract_metrics(logs, petit::kCookingInventoryScanResultPhase);
    EXPECT_EQ(metrics.size(), std::size_t{1});
    EXPECT_EQ(metrics[0].find("schema_version")->as_int(), 1);
    EXPECT_TRUE(metrics[0].find("complete")->as_bool());
    EXPECT_EQ(metrics[0].find("items")->as_object().size(), std::size_t{3});

    // 4b. 翻页上限截断验证：每屏像素均不同且 max_scroll_pages = 2 -> 严格停在第 2 页并置 truncated=true
    int rolling_frame = 0;
    FakeTouch touch2{};
    FakeFrameSource frames2{};
    frames2.provider = [&]() {
        const std::uint8_t shade = static_cast<std::uint8_t>(20 + (rolling_frame * 25) % 100);
        return petit::Image(1280, 720, 3, shade);
    };
    touch2.on_swipe = [&]() { ++rolling_frame; };
    FakeOcr ocr2{};
    ocr2.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y < 140) return {};
        return {{"番茄 x" + std::to_string(rolling_frame + 1), {100, 180, 80, 24}, 0.95}};
    };
    petit::TouchGuard guard2(touch2, petit::BackendCapability{}, &clock);
    ctx.frames = &frames2;
    ctx.touch = &guard2;
    ctx.ocr = &ocr2;
    petit::CookingInventoryScanConfig cap_cfg = cfg;
    cap_cfg.max_scroll_pages = 2;
    const auto capped_res = petit::run_cooking_inventory_scan(ctx, cap_cfg);
    EXPECT_TRUE(capped_res.ok);
    EXPECT_TRUE(capped_res.truncated);
    EXPECT_FALSE(capped_res.complete);
    EXPECT_EQ(capped_res.pages_scanned, 2);

    // 4c. 空白画面 fail-closed：返回 ok=false 且不发射覆盖指标
    logs.clear();
    FakeFrameSource empty_frames{};
    empty_frames.provider = []() { return petit::Image(1280, 720, 3, 30); };
    FakeOcr empty_ocr{};
    ctx.frames = &empty_frames;
    ctx.ocr = &empty_ocr;
    const auto empty_res = petit::run_cooking_inventory_scan(ctx, cfg);
    EXPECT_FALSE(empty_res.ok);
    EXPECT_EQ(empty_res.stop_reason, std::string("no_cells_detected"));
    EXPECT_TRUE(extract_metrics(logs, petit::kCookingInventoryScanResultPhase).empty());
}

// ============================================================================
// 测试 5：扫描料理菜谱（亮卡/待掌握/灰暗已掌握/等级锁排除与事件 Schema）
// ============================================================================

PETIT_TEST(CookingRecipeScanReadOnlyAndSchema) {
    FakeClock clock{};
    FakeTouch touch{};
    petit::CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;

    // 构造含 3 张卡的 720p 帧：
    //   卡 1 (亮卡，已掌握完美) : x=42, y=106, w=139, h=165 -> cx=111
    //   卡 2 (亮卡 + 青蓝待掌握飘带) : x=193, y=106, w=139, h=165 -> cx=262
    //   卡 3 (灰暗 + 等级锁 -> 必须跳过不点!) : x=344, y=106, w=139, h=165 -> cx=413
    petit::Image catalog_frame(1280, 720, 3, 35);
    draw_recipe_card(catalog_frame, 42, 106, 139, 165, /*pending=*/false, /*dimmed=*/false, /*padlock=*/false);
    draw_recipe_card(catalog_frame, 193, 106, 139, 165, /*pending=*/true, /*dimmed=*/false, /*padlock=*/false);
    draw_recipe_card(catalog_frame, 344, 106, 139, 165, /*pending=*/false, /*dimmed=*/true, /*padlock=*/true);

    int selected_card = -1;
    touch.on_click = [&](int x, int) {
        if (x < 185) selected_card = 0;
        else if (x < 335) selected_card = 1;
        else selected_card = 2;
    };

    FakeFrameSource frames{};
    frames.provider = [&]() { return catalog_frame.clone(); };

    FakeOcr ocr{};
    ocr.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y < 40 && roi.x < 300) {
            return {{"烹饪等级 7", roi, 0.96}};
        }
        if (roi.x < 480 && roi.y >= 35 && roi.y <= 95) {
            return {{"已掌握 1/2", roi, 0.95}};
        }
        if (roi.x >= 500 && roi.y >= 190 && roi.y < 250) {
            if (selected_card == 0) return {{"和煦花果茶", roi, 0.98}};
            if (selected_card == 1) return {{"时鱼汤", roi, 0.98}};
        }
        if (roi.x >= 500 && roi.y >= 245) {
            if (selected_card == 0) return {{"完美", roi, 0.97}};
            if (selected_card == 1) return {{"待掌握", roi, 0.97}};
        }
        return {};
    };

    petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::CookingRecipeScanConfig cfg{};
    cfg.tabs = {0};
    cfg.max_scroll_pages_per_tab = 3;
    cfg.tab_settle_s = 0.01;
    cfg.card_tap_settle_s = 0.01;
    cfg.scroll_settle_s = 0.01;

    const auto res = petit::run_cooking_recipe_scan(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.complete);
    EXPECT_FALSE(res.truncated);
    EXPECT_EQ(res.cooking_level.value_or(-1), 7);
    EXPECT_EQ(res.unlocked.size(), std::size_t{2});
    EXPECT_EQ(res.unlocked.at("和煦花果茶").value_or(-1), 4);
    EXPECT_EQ(res.unlocked.at("时鱼汤").value_or(-1), 0);
    EXPECT_EQ(res.mastered.size(), std::size_t{1});
    EXPECT_EQ(res.pending.size(), std::size_t{1});

    // 等级锁卡片（第 3 列 cx=413）和右下角烹饪按钮（x>1000）绝不被点击
    for (const auto& pt : touch.clicks) {
        EXPECT_TRUE(pt.x < 340);
    }

    const auto metrics = extract_metrics(logs, petit::kCookingRecipeScanResultPhase);
    EXPECT_EQ(metrics.size(), std::size_t{1});
    EXPECT_EQ(metrics[0].find("cooking_level")->as_int(), 7);
    EXPECT_EQ(metrics[0].find("unlocked")->as_object().size(), std::size_t{2});
    EXPECT_EQ(metrics[0].find("mastered")->as_array().size(), std::size_t{1});
    EXPECT_EQ(metrics[0].find("pending")->as_array().size(), std::size_t{1});
}

// ============================================================================
// 测试 6：独立菜谱探索（hint 零消耗 + 炫彩弹窗必取消 + 超品质阻断 + confirm_rare）
// ============================================================================

PETIT_TEST(RecipeExploreHintModeZeroConsumption) {
    FakeClock clock{};
    FakeTouch touch{};
    petit::CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;

    const std::filesystem::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const petit::ResourceResolver resolver =
        std::filesystem::is_directory(res_dir)
            ? petit::ResourceResolver(res_dir, {})
            : petit::ResourceResolver();

    FakeFrameSource frames{};
    frames.provider = []() { return petit::Image(1280, 720, 3, 40); };
    FakeOcr ocr{};
    ocr.fn = [](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.x >= 500 && roi.y >= 190 && roi.y < 250) {
            return {{"和煦花果茶", roi, 0.98}};
        }
        if (roi.x >= 500 && roi.y >= 245) {
            return {{"待掌握", roi, 0.96}};
        }
        return {};
    };

    petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;
    ctx.resolver = std::filesystem::is_directory(res_dir) ? &resolver : nullptr;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::RecipeExploreConfig cfg = petit::RecipeExploreConfig::from_json(
        R"({"mode":"hint","max_quality":"blue","reserve":2,"max_runs":3,"confirm_rare":false})");
    EXPECT_TRUE(cfg.valid);

    const auto res = petit::run_recipe_explore(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.zero_consumption);
    EXPECT_EQ(res.explored_count, 0);
    EXPECT_EQ(res.stop_reason, std::string("hint_emitted"));
    EXPECT_TRUE(touch.clicks.empty());
    EXPECT_EQ(touch.swipes, 0);
    EXPECT_TRUE(!res.hints.empty());
    EXPECT_EQ(res.hints[0].recipe_name, std::string("和煦花果茶"));

    const auto metrics = extract_metrics(logs, petit::kRecipeExploreHintPhase);
    EXPECT_EQ(metrics.size(), std::size_t{1});
    EXPECT_TRUE(metrics[0].find("zero_consumption")->as_bool());
    EXPECT_EQ(metrics[0].find("mode")->as_string(), std::string("hint"));
    EXPECT_TRUE(!metrics[0].find("hints")->as_array().empty());
}

PETIT_TEST(RecipeExploreRadiantAndQualitySafetyGuards) {
    FakeClock clock{};
    petit::CoordMapper mapper(1280, 720);

    // 合成模板：青绿色「探索菜肴」、明黄色「开始烹饪」、结算标题（含金色文字墨迹）与结算确认按钮
    const petit::Image explore_tpl = make_textured_button(140, 48, {180, 210, 40}, 1); // HSV H~90 青绿
    const petit::Image start_tpl = make_textured_button(140, 48, {40, 220, 245}, 2);   // HSV H~27 明黄
    const petit::Image reward_title_tpl = make_textured_button(140, 42, {40, 200, 235}, 4); // 金黄墨迹
    const petit::Image reward_tpl = make_textured_button(160, 44, {220, 230, 235}, 3);

    petit::MobileCookingVision vision{};
    vision.set_explore_btn(explore_tpl, 1.0);
    vision.set_start_btn(start_tpl, 1.0);
    vision.set_reward_title(reward_title_tpl, 1.0);
    vision.set_reward_continue(reward_tpl, 1.0);

    // 6a. 紫色槽位在 Blue 上限下 -> 零点击直接拦截 purple_slot
    {
        FakeTouch touch{};
        petit::Image frame(1280, 720, 3, 30);
        blit(frame, explore_tpl, 1060, 632);
        // 紫色底槽（对齐 CookingDetector::kSlotSwatchPurpleBgr ≈ {165, 133, 159}）
        draw_cook_slot(frame, 1280 - 87, 317, {165, 133, 159});

        FakeFrameSource frames{};
        frames.provider = [&]() { return frame.clone(); };
        petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::RecipeExploreConfig cfg{};
        cfg.mode = petit::RecipeExploreMode::Current;
        cfg.max_quality = petit::CookMaxQuality::Blue;
        cfg.settle_s = 0.01;
        cfg.poll_s = 0.01;
        cfg.round_timeout_s = 0.5;

        const auto res = petit::run_recipe_explore(ctx, cfg, &vision);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.zero_consumption);
        EXPECT_EQ(res.safety_blocks, 1);
        EXPECT_EQ(res.stop_reason, std::string("purple_slot"));
        EXPECT_TRUE(touch.clicks.empty());
    }

    // 6b. 焕彩生物确认弹窗：即使 confirm_rare=true & max_quality=Gold 也必须点取消并硬停！
    {
        FakeTouch touch{};
        int stage = 0;
        touch.on_click = [&](int x, int) {
            if (stage == 0 && x > 1000) stage = 1; // 点了探索按钮后弹出焕彩确认弹窗
        };
        petit::Image explore_frame(1280, 720, 3, 30);
        blit(explore_frame, explore_tpl, 1060, 632);
        draw_cook_slot(explore_frame, 1280 - 87, 317, {210, 224, 228}); // 普通白底槽

        petit::Image radiant_modal_frame(1280, 720, 3, 30);
        draw_confirm_modal_structure(radiant_modal_frame);

        FakeFrameSource frames{};
        frames.provider = [&]() { return (stage == 0) ? explore_frame.clone() : radiant_modal_frame.clone(); };
        FakeOcr ocr{};
        ocr.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (stage == 1 && roi.y >= 60 && roi.y <= 155) {
                return {{"包含焕彩生物，是否继续烹饪？", roi, 0.99}};
            }
            return {};
        };

        petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::RecipeExploreConfig cfg{};
        cfg.mode = petit::RecipeExploreMode::Current;
        cfg.max_quality = petit::CookMaxQuality::Gold;
        cfg.confirm_rare = true;
        cfg.settle_s = 0.01;
        cfg.poll_s = 0.01;
        cfg.round_timeout_s = 0.5;

        const auto res = petit::run_recipe_explore(ctx, cfg, &vision);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.zero_consumption);
        EXPECT_EQ(res.stop_reason, std::string("radiant_confirm_modal"));
        EXPECT_EQ(touch.clicks.size(), std::size_t{2});
        // 第 2 次点击必须是左侧「取消」按钮（x < 640），绝非右侧确认按钮（x > 640）
        EXPECT_TRUE(touch.clicks[1].x < 640);
    }

    // 6c. 纯高品质弹窗：confirm_rare=false 时必须点取消，confirm_rare=true & Gold 时允许确认并完成结算
    {
        auto run_hq_modal_case = [&](bool confirm_rare) {
            FakeTouch touch{};
            int stage = 0;
            touch.on_click = [&](int x, int) {
                if (stage == 0 && x > 1000) stage = 1;
                else if (stage == 1 && x > 640) stage = 2; // 点了右侧确认按钮后进入结算页
            };
            petit::Image explore_frame(1280, 720, 3, 30);
            blit(explore_frame, explore_tpl, 1060, 632);
            draw_cook_slot(explore_frame, 1280 - 87, 317, {210, 224, 228});

            petit::Image hq_modal_frame(1280, 720, 3, 30);
            draw_confirm_modal_structure(hq_modal_frame);

            petit::Image reward_frame(1280, 720, 3, 30);
            // 分别放置于 reward_title ROI (TopCenter -120..120, 130..215) 与 reward_continue ROI (BottomCenter -110..110, -100..-20)
            blit(reward_frame, reward_title_tpl, 570, 150);
            blit(reward_frame, reward_tpl, 560, 635);

            FakeFrameSource frames{};
            frames.provider = [&]() {
                if (stage == 0) return explore_frame.clone();
                if (stage == 1) return hq_modal_frame.clone();
                return reward_frame.clone();
            };
            FakeOcr ocr{};
            ocr.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (stage == 1 && roi.y >= 60 && roi.y <= 155) {
                    return {{"包含高品质的食材，是否确认烹饪？", roi, 0.99}};
                }
                return {};
            };

            petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.ocr = &ocr;

            petit::RecipeExploreConfig cfg{};
            cfg.mode = petit::RecipeExploreMode::Current;
            cfg.max_quality = petit::CookMaxQuality::Gold;
            cfg.confirm_rare = confirm_rare;
            cfg.settle_s = 0.01;
            cfg.poll_s = 0.01;
            cfg.round_timeout_s = 0.5;
            return std::make_pair(petit::run_recipe_explore(ctx, cfg, &vision), touch.clicks);
        };

        const auto [denied_res, denied_clicks] = run_hq_modal_case(false);
        EXPECT_FALSE(denied_res.ok);
        EXPECT_EQ(denied_res.stop_reason, std::string("confirm_rare_disabled"));
        EXPECT_TRUE(denied_clicks.size() >= 2u && denied_clicks[1].x < 640);

        const auto [allowed_res, allowed_clicks] = run_hq_modal_case(true);
        EXPECT_TRUE(allowed_res.ok);
        EXPECT_EQ(allowed_res.explored_count, 1);
        EXPECT_EQ(allowed_res.stop_reason, std::string("explored"));
        EXPECT_TRUE(allowed_clicks.size() >= 3u && allowed_clicks[1].x > 640);
    }

    // 6d. 已学会菜谱（显示开始烹饪、无探索按钮）-> 零点击零消耗记录 already_learned
    {
        FakeTouch touch{};
        petit::Image learned_frame(1280, 720, 3, 30);
        blit(learned_frame, start_tpl, 1060, 632);
        FakeFrameSource frames{};
        frames.provider = [&]() { return learned_frame.clone(); };

        petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::RecipeExploreConfig cfg{};
        cfg.mode = petit::RecipeExploreMode::Current;
        cfg.settle_s = 0.01;
        const auto res = petit::run_recipe_explore(ctx, cfg, &vision);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.zero_consumption);
        EXPECT_EQ(res.already_learned_count, 1);
        EXPECT_EQ(res.stop_reason, std::string("already_learned"));
        EXPECT_TRUE(touch.clicks.empty());
    }

    // 6e. excluded_items 非空且无识别模型 -> fail-closed 立即拒跑
    {
        FakeTouch touch{};
        FakeFrameSource frames{};
        frames.provider = []() { return petit::Image(1280, 720, 3, 30); };
        petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::RecipeExploreConfig cfg{};
        cfg.mode = petit::RecipeExploreMode::Pending;
        cfg.excluded_items = {"30161"};
        const auto res = petit::run_recipe_explore(ctx, cfg, &vision);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("excluded_item_model_unavailable"));
        EXPECT_TRUE(touch.clicks.empty());
    }

    // 6f. pending 模式受 max_runs=2 硬上限控制（3 张待掌握卡仅尝试前 2 道后收口）
    {
        FakeTouch touch{};
        petit::Image pending_list(1280, 720, 3, 35);
        draw_recipe_card(pending_list, 42, 106, 139, 165, /*pending=*/true, /*dimmed=*/false, /*padlock=*/false);
        draw_recipe_card(pending_list, 193, 106, 139, 165, /*pending=*/true, /*dimmed=*/false, /*padlock=*/false);
        draw_recipe_card(pending_list, 344, 106, 139, 165, /*pending=*/true, /*dimmed=*/false, /*padlock=*/false);
        blit(pending_list, start_tpl, 1060, 632);

        int card_idx = -1;
        touch.on_click = [&](int x, int) {
            if (x < 185) card_idx = 0;
            else if (x < 335) card_idx = 1;
            else if (x < 500) card_idx = 2;
        };

        FakeFrameSource frames{};
        frames.provider = [&]() { return pending_list.clone(); };
        FakeOcr ocr{};
        ocr.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x >= 500 && roi.y >= 190 && roi.y < 250) {
                if (card_idx == 0) return {{"菜一", roi, 0.96}};
                if (card_idx == 1) return {{"菜二", roi, 0.96}};
                if (card_idx == 2) return {{"菜三", roi, 0.96}};
            }
            return {};
        };

        petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::RecipeExploreConfig cfg{};
        cfg.mode = petit::RecipeExploreMode::Pending;
        cfg.max_runs = 2;
        cfg.settle_s = 0.01;
        const auto res = petit::run_recipe_explore(ctx, cfg, &vision);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.runs_attempted, 2);
        EXPECT_EQ(res.already_learned_count, 2);
        EXPECT_EQ(res.stop_reason, std::string("max_runs_reached"));
    }
}

// ============================================================================
// 测试 7：单格静止库存扫描在默认 end_repeats=2 下两屏收口且库存不倍增（回归 P1 #1）
// ============================================================================

PETIT_TEST(CookingInventoryScanSingleCellDefaultEndRepeatsNoInflation) {
    FakeClock clock{};
    FakeTouch touch{};
    FakeOcr ocr{};
    petit::CoordMapper mapper(1280, 720);

    FakeFrameSource frames{};
    frames.provider = []() { return petit::Image(1280, 720, 3, 45); };
    ocr.fn = [](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y < 140) return {};
        return {{"苹果 x7", {100, 180, 80, 24}, 0.96}};
    };

    petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;

    petit::CookingInventoryScanConfig cfg{};
    cfg.scroll_settle_s = 0.01;
    cfg.tap_settle_s = 0.01;
    EXPECT_EQ(cfg.end_repeats, 2);
    EXPECT_EQ(cfg.max_scroll_pages, 18);

    const auto res = petit::run_cooking_inventory_scan(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.complete);
    EXPECT_FALSE(res.truncated);
    EXPECT_EQ(res.pages_scanned, 2);
    EXPECT_EQ(res.items.size(), std::size_t{1});
    EXPECT_EQ(res.items.at("苹果").size(), std::size_t{1});
    EXPECT_EQ(res.items.at("苹果")[0], 7);
    EXPECT_TRUE(touch.clicks.empty());
}

// ============================================================================
// 测试 8：PetitRecipeExplore 保留件数护栏 fail-closed 与高品弹窗确认置位（回归 P1 #2 & P3 #10）
// ============================================================================

PETIT_TEST(RecipeExploreReserveGuardFailClosedAndHqConfirmTimeout) {
    FakeClock clock{};
    petit::CoordMapper mapper(1280, 720);

    const petit::Image explore_tpl = make_textured_button(140, 48, {180, 210, 40}, 11);
    const petit::Image start_tpl = make_textured_button(140, 48, {40, 220, 245}, 12);
    const petit::Image reward_title_tpl = make_textured_button(140, 42, {40, 200, 235}, 14);
    const petit::Image reward_tpl = make_textured_button(160, 44, {220, 230, 235}, 13);

    petit::MobileCookingVision vision{};
    vision.set_explore_btn(explore_tpl, 1.0);
    vision.set_start_btn(start_tpl, 1.0);
    vision.set_reward_title(reward_title_tpl, 1.0);
    vision.set_reward_continue(reward_tpl, 1.0);

    petit::Image catalog_frame(1280, 720, 3, 30);
    blit(catalog_frame, explore_tpl, 1060, 632);
    draw_cook_slot(catalog_frame, 1280 - 87, 317, {210, 224, 228});

    petit::Image reward_frame(1280, 720, 3, 30);
    blit(reward_frame, reward_title_tpl, 570, 150);
    blit(reward_frame, reward_tpl, 560, 635);

    auto run_secondary_page_case = [&](const petit::Image& stove_page, int reserve) {
        FakeTouch touch{};
        int stage = 0;
        touch.on_click = [&](int x, int y) {
            if (stage == 0 && x > 1000 && y > 600) stage = 1;
            else if (stage == 1 && x > 1000 && y > 600) stage = 2;
        };
        FakeFrameSource frames{};
        frames.provider = [&]() {
            if (stage == 0) return catalog_frame.clone();
            if (stage == 1) return stove_page.clone();
            return reward_frame.clone();
        };
        petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::RecipeExploreConfig cfg{};
        cfg.mode = petit::RecipeExploreMode::Current;
        cfg.max_quality = petit::CookMaxQuality::Blue;
        cfg.reserve = reserve;
        cfg.settle_s = 0.01;
        cfg.poll_s = 0.01;
        cfg.round_timeout_s = 0.3;
        return std::make_pair(petit::run_recipe_explore(ctx, cfg, &vision), touch.clicks);
    };

    // 8a. 左侧选料抽屉未展开（picker_cells 为空）：reserve > 0 必须 fail-closed 阻断开火，不点击开始烹饪
    {
        petit::Image stove_closed(1280, 720, 3, 30);
        blit(stove_closed, start_tpl, 1060, 632);
        draw_cook_slot(stove_closed, 1280 - 87, 317, {210, 224, 228});

        const auto [res, clicks] = run_secondary_page_case(stove_closed, /*reserve=*/1);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.zero_consumption);
        EXPECT_EQ(res.safety_blocks, 1);
        EXPECT_EQ(res.stop_reason, std::string("reserve_unreadable"));
        EXPECT_EQ(clicks.size(), std::size_t{1}); // 仅点击了探索入口，未点击开始烹饪
    }

    // 8b. 无关高余量候选格（count=12，无角标）与低余量已选格（count=1，橙色「-」角标）共存：必须拦截 reserve_guard
    {
        petit::Image stove_mixed(1280, 720, 3, 30);
        blit(stove_mixed, start_tpl, 1060, 632);
        draw_cook_slot(stove_mixed, 1280 - 87, 317, {210, 224, 228});
        draw_picker_cell(stove_mixed, 136, 171, {210, 224, 228}, /*count=*/12, /*orange_minus=*/false);
        draw_picker_cell(stove_mixed, 204, 171, {210, 224, 228}, /*count=*/1, /*orange_minus=*/true);

        const auto [res, clicks] = run_secondary_page_case(stove_mixed, /*reserve=*/1);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.zero_consumption);
        EXPECT_EQ(res.safety_blocks, 1);
        EXPECT_EQ(res.stop_reason, std::string("reserve_guard"));
        EXPECT_EQ(clicks.size(), std::size_t{1});
    }

    // 8c. 已装 2 槽但仅核验到 1 个已选安全格（另一装料格未在当前页可见）：fail-closed 拦截
    {
        petit::Image stove_partial(1280, 720, 3, 30);
        blit(stove_partial, start_tpl, 1060, 632);
        draw_cook_slot(stove_partial, 1280 - 87, 317, {210, 224, 228});
        draw_cook_slot(stove_partial, 1280 - 87, 424, {210, 224, 228});
        draw_picker_cell(stove_partial, 136, 171, {210, 224, 228}, /*count=*/12, /*orange_minus=*/true);

        const auto [res, clicks] = run_secondary_page_case(stove_partial, /*reserve=*/1);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.zero_consumption);
        EXPECT_EQ(res.stop_reason, std::string("reserve_unreadable"));
        EXPECT_EQ(clicks.size(), std::size_t{1});
    }

    // 8d. 已选格余量充足（count=6 > reserve=1）且无关低余量格不影响：放行开火并完成结算
    {
        petit::Image stove_safe(1280, 720, 3, 30);
        blit(stove_safe, start_tpl, 1060, 632);
        draw_cook_slot(stove_safe, 1280 - 87, 317, {210, 224, 228});
        draw_picker_cell(stove_safe, 136, 171, {210, 224, 228}, /*count=*/1, /*orange_minus=*/false);
        draw_picker_cell(stove_safe, 204, 171, {210, 224, 228}, /*count=*/6, /*orange_minus=*/true);

        const auto [res, clicks] = run_secondary_page_case(stove_safe, /*reserve=*/1);
        EXPECT_TRUE(res.ok);
        EXPECT_FALSE(res.zero_consumption);
        EXPECT_EQ(res.explored_count, 1);
        EXPECT_EQ(res.stop_reason, std::string("explored"));
        EXPECT_TRUE(clicks.size() >= 3u);
    }

    // 8e. 确认纯高品质弹窗后结算超时：fired_cook 必为 true，绝不误报 zero_consumption=true（回归 P3 #10）
    {
        FakeTouch touch{};
        int stage = 0;
        touch.on_click = [&](int x, int) {
            if (stage == 0 && x > 1000) stage = 1;
            else if (stage == 1 && x > 640) stage = 2; // 点击确认后进入无识别元素的黑屏直至超时
        };
        petit::Image hq_modal_frame(1280, 720, 3, 30);
        draw_confirm_modal_structure(hq_modal_frame);
        petit::Image idle_frame(1280, 720, 3, 30);

        FakeFrameSource frames{};
        frames.provider = [&]() {
            if (stage == 0) return catalog_frame.clone();
            if (stage == 1) return hq_modal_frame.clone();
            return idle_frame.clone();
        };
        FakeOcr ocr{};
        ocr.fn = [&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (stage == 1 && roi.y >= 60 && roi.y <= 155) {
                return {{"包含高品质的食材，是否确认烹饪？", roi, 0.99}};
            }
            return {};
        };
        petit::TouchGuard guard(touch, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::RecipeExploreConfig cfg{};
        cfg.mode = petit::RecipeExploreMode::Current;
        cfg.max_quality = petit::CookMaxQuality::Gold;
        cfg.confirm_rare = true;
        cfg.settle_s = 0.01;
        cfg.poll_s = 0.05;
        cfg.round_timeout_s = 0.5;

        const auto res = petit::run_recipe_explore(ctx, cfg, &vision);
        EXPECT_TRUE(res.ok);
        EXPECT_FALSE(res.zero_consumption);
        EXPECT_EQ(res.explored_count, 1);
        EXPECT_EQ(res.stop_reason, std::string("explored"));
    }
}

} // namespace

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
    std::cout << "test_cooking_scan_explore: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
