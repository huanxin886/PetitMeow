#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/runtime/telemetry.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/shop_item_scan.hpp"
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

struct TouchEvent {
    std::string op;
    int x1 = 0;
    int y1 = 0;
    int x2 = 0;
    int y2 = 0;
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    std::vector<TouchEvent> events;

    bool touch_down(int, int x, int y, int) override {
        events.push_back({"down", x, y, 0, 0});
        return true;
    }
    bool touch_move(int, int x, int y, int) override {
        events.push_back({"move", x, y, 0, 0});
        return true;
    }
    bool touch_up(int) override {
        events.push_back({"up", 0, 0, 0, 0});
        return true;
    }
    bool click(int x, int y, int, int) override {
        events.push_back({"click", x, y, 0, 0});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int, int) override {
        events.push_back({"swipe", x1, y1, x2, y2});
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

class FixedHudProbe final : public petit::IHudProbe {
public:
    bool idle = false;
    bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return false; }
};

bool rect_overlaps(const petit::Rect& a, const petit::Rect& b) {
    return a.x < b.right() && b.x < a.right() && a.y < b.bottom() && b.y < a.bottom();
}

// 绘制带高亮页签下划线与指定颜色网格的 720p 合成商店画面；
// active_tab_box 下方绘奶油高亮条，sold_out_card_box 顶部绘灰暗边框触发视觉售罄检测。
petit::Image make_shop_frame(const petit::Rect& active_tab_box,
                             std::uint8_t grid_seed,
                             std::optional<petit::Rect> sold_out_card_box = std::nullopt,
                             std::optional<petit::Rect> in_stock_card_box = std::nullopt) {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(70, 75, 80);

    // 页签栏深色背景 + 选中页签奶油高亮下划线（dy ∈ [+4..+14]，不越过 y=152）
    img.fill_rect_bgr({450, 76, 800, 76}, 60, 62, 68);
    if (!active_tab_box.empty()) {
        img.fill_rect_bgr({active_tab_box.x - 10, active_tab_box.bottom() + 4,
                           active_tab_box.w + 20, 10},
                          210, 235, 245);
    }

    // 货架网格区从 y=161（对齐实机 Row-1 卡片顶边，保留 y=138..160 页签下划线深色隔离带）
    // 默认绘高亮度奶油卡片底色 BGR=(223,243,253)；在下半区绘制随 grid_seed 变化的分块图案。
    img.fill_rect_bgr({485, 161, 735, 557}, 223, 243, 253);
    const int stripe_y = 440 + (static_cast<int>(grid_seed) * 48) % 200;
    img.fill_rect_bgr({500, stripe_y, 680, 56},
                      static_cast<std::uint8_t>(90 + (grid_seed * 37) % 120),
                      static_cast<std::uint8_t>(110 + (grid_seed * 53) % 120),
                      static_cast<std::uint8_t>(130 + (grid_seed * 29) % 110));

    if (in_stock_card_box.has_value()) {
        // 正常在售卡片：顶部高亮度奶油边框 BGR=(223,243,253)
        img.fill_rect_bgr(*in_stock_card_box, 223, 243, 253);
    }
    if (sold_out_card_box.has_value()) {
        // 售罄态整卡覆灰压暗：均值 ~110 且无奶油亮像素
        img.fill_rect_bgr(*sold_out_card_box, 108, 110, 112);
    }
    return img;
}

petit::Image make_mobile_purchase_modal_frame() {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(60, 62, 65);
    img.fill_rect_bgr({298, 128, 684, 55}, 62, 66, 70);
    img.fill_rect_bgr({298, 183, 684, 403}, 222, 240, 250);
    img.fill_rect_bgr({366, 285, 127, 127}, 173, 193, 198);
    img.fill_rect_bgr({390, 514, 242, 58}, 45, 48, 52);
    img.fill_rect_bgr({648, 514, 242, 58}, 45, 48, 52);
    return img;
}

const petit::Rect kTabGroceriesBox{620, 96, 96, 30};
const petit::Rect kTabGardenBox{780, 96, 96, 30};
const petit::Rect kTabFashionBox{940, 96, 96, 30};

std::vector<petit::OcrHit> default_tab_hits() {
    return {
        {"杂货小物", kTabGroceriesBox, 0.99},
        {"缤纷园艺", kTabGardenBox, 0.99},
        {"服饰家居", kTabFashionBox, 0.99},
    };
}

} // namespace

// ============================================================================
// 1. day_key 与配置解析测试
// ============================================================================

PETIT_TEST(shop_day_key_utc8_0600_reset_boundary) {
    // 2027-01-01 21:59:59 UTC == 2027-01-02 05:59:59 UTC+8 -> 仍属 2027-01-01 商店窗口
    constexpr std::int64_t kBeforeReset = 1798840799LL;
    EXPECT_EQ(petit::compute_shop_day_key(kBeforeReset), std::string("2027-01-01"));

    // 2027-01-01 22:00:00 UTC == 2027-01-02 06:00:00 UTC+8 -> 切换至 2027-01-02 商店窗口
    EXPECT_EQ(petit::compute_shop_day_key(kBeforeReset + 1LL), std::string("2027-01-02"));

    // 闰年 2028-02-29 12:00:00 UTC+8 (2028-02-29 04:00:00 UTC)
    constexpr std::int64_t kLeapDay = 1835409600LL;
    EXPECT_EQ(petit::compute_shop_day_key(kLeapDay), std::string("2028-02-29"));
}

PETIT_TEST(shop_item_scan_config_parsing) {
    const auto def = petit::ShopItemScanConfig::from_json("{}");
    EXPECT_TRUE(def.tabs.empty());
    EXPECT_TRUE(def.auto_publish_draft);
    EXPECT_EQ(def.max_scroll_steps_per_tab, 6);
    EXPECT_EQ(def.max_items, 120);

    const auto single = petit::ShopItemScanConfig::from_json(
        R"({"tabs":"fashion","auto_publish_draft":false,"max_scroll_steps_per_tab":3,"max_items":25,"day_key_override":"2027-01-02"})");
    EXPECT_EQ(single.tabs.size(), 1u);
    EXPECT_TRUE(single.tabs[0] == petit::ShopTab::Fashion);
    EXPECT_FALSE(single.auto_publish_draft);
    EXPECT_EQ(single.max_scroll_steps_per_tab, 3);
    EXPECT_EQ(single.max_items, 25);
    EXPECT_EQ(single.day_key_override, std::string("2027-01-02"));

    const auto multi = petit::ShopItemScanConfig::from_json(R"({"tabs":["缤纷园艺","杂货小物","garden"]})");
    EXPECT_EQ(multi.tabs.size(), 2u);
    EXPECT_TRUE(multi.tabs[0] == petit::ShopTab::Garden);
    EXPECT_TRUE(multi.tabs[1] == petit::ShopTab::Groceries);

    const auto all_reset = petit::ShopItemScanConfig::from_json(R"({"tabs":"all","max_scroll_steps_per_tab":999})");
    EXPECT_TRUE(all_reset.tabs.empty());
    EXPECT_EQ(all_reset.max_scroll_steps_per_tab, 20);
}

// ============================================================================
// 2. 噪声过滤、卡片网格解析、详情栏解析与前缀去重测试
// ============================================================================

PETIT_TEST(name_filter_and_prefix_dedup) {
    // 合法商品（含 1 字基础食材白名单）
    EXPECT_TRUE(petit::is_valid_shop_scan_item_name("蓝色格纹裤"));
    EXPECT_TRUE(petit::is_valid_shop_scan_item_name("水稻种子"));
    EXPECT_TRUE(petit::is_valid_shop_scan_item_name("肉"));
    EXPECT_TRUE(petit::is_valid_shop_scan_item_name("蛋"));
    EXPECT_TRUE(petit::is_valid_shop_scan_item_name("奶"));

    // 无效噪声：数字、比率、售罄、限购、导航词、单字噪点、付费词
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("1200"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("2,400"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("0/5"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("x10"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("已售罄"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("每日限购 1/1"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("格连商店"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("服饰家居"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("打开货柜"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("进入格连商店"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("星钻兑换"));
    EXPECT_FALSE(petit::is_valid_shop_scan_item_name("一"));

    // 前缀裁剪与去重合并：裁剪截断前缀「殿黄恐龙」，保留互不为前缀的「睡衣/鞋」与短名「肉」
    const std::vector<petit::ShopScannedItem> raw = {
        {"殿黄恐龙", petit::ShopTab::Fashion, std::nullopt, false},
        {"殿黄恐龙睡衣", petit::ShopTab::Fashion, 2400, false},
        {"殿黄恐龙鞋", petit::ShopTab::Fashion, 1200, false},
        {"殿黄恐龙睡衣", petit::ShopTab::Fashion, 2400, true}, // 重复项合并 sold_out
        {"肉", petit::ShopTab::Groceries, 100, false},
        {"肉松面包", petit::ShopTab::Groceries, 300, false},
    };
    const auto finalized = petit::finalize_shop_scanned_items(raw);
    EXPECT_EQ(finalized.size(), 4u);
    EXPECT_EQ(finalized[0].name, std::string("殿黄恐龙睡衣"));
    EXPECT_TRUE(finalized[0].price.has_value() && *finalized[0].price == 2400);
    EXPECT_TRUE(finalized[0].sold_out);
    EXPECT_EQ(finalized[1].name, std::string("殿黄恐龙鞋"));
    EXPECT_EQ(finalized[2].name, std::string("肉"));
    EXPECT_EQ(finalized[3].name, std::string("肉松面包"));
}

PETIT_TEST(grid_and_detail_pane_ocr_parsing) {
    petit::CoordMapper mapper(1280, 720);
    // 卡片 1 中心 (580, 260)，名称中心 (580, 310)，视觉正常在售
    const petit::Rect card1{580 - 84, 260 - 99, 169, 199};
    // 卡片 2 中心 (770, 260)，名称中心 (770, 310)，视觉覆灰售罄
    const petit::Rect card2{770 - 84, 260 - 99, 169, 199};
    const petit::Image frame = make_shop_frame(kTabFashionBox, 1, card2, card1);

    const std::vector<petit::OcrHit> grid_hits = {
        {"蓝色格纹裤", {535, 298, 90, 24}, 0.96},
        {"1,200", {555, 336, 52, 20}, 0.94},
        {"0/5", {560, 200, 36, 18}, 0.95},
        {"手工仙人掌帽", {718, 298, 104, 24}, 0.95},
        {"880", {752, 336, 40, 20}, 0.92},
        {"新品", {510, 175, 36, 18}, 0.90},
    };
    const auto parsed = petit::parse_shop_grid_items_from_ocr(
        frame.view(), grid_hits, petit::ShopTab::Fashion, mapper);
    EXPECT_EQ(parsed.size(), 2u);
    EXPECT_EQ(parsed[0].name, std::string("蓝色格纹裤"));
    EXPECT_TRUE(parsed[0].price.has_value() && *parsed[0].price == 1200);
    // 卡片 1 区域内含 "0/5" 被识别为 sold_out
    EXPECT_TRUE(parsed[0].sold_out);
    EXPECT_EQ(parsed[1].name, std::string("手工仙人掌帽"));
    EXPECT_TRUE(parsed[1].price.has_value() && *parsed[1].price == 880);
    // 卡片 2 无售罄文字但视觉覆灰压暗，被视觉检测判为 sold_out
    EXPECT_TRUE(parsed[1].sold_out);

    // 详情栏：无锚点词时（例如 NPC 对白）严格拒绝；有锚点词时精确提取名称与价格
    const std::vector<petit::OcrHit> npc_chatter = {
        {"欢迎光临格连商店！", {60, 420, 200, 28}, 0.95},
        {"今天天气真好", {60, 456, 140, 24}, 0.95},
    };
    EXPECT_FALSE(petit::parse_shop_detail_pane_from_ocr(npc_chatter, petit::ShopTab::Fashion).has_value());

    const std::vector<petit::OcrHit> detail_hits = {
        {"酷黑双肩包", {60, 180, 120, 28}, 0.97},
        {"售价：1680", {60, 230, 110, 24}, 0.95},
        {"每日限购 1/1", {60, 262, 120, 22}, 0.93},
    };
    const auto det = petit::parse_shop_detail_pane_from_ocr(detail_hits, petit::ShopTab::Fashion);
    EXPECT_TRUE(det.has_value());
    EXPECT_EQ(det->name, std::string("酷黑双肩包"));
    EXPECT_TRUE(det->price.has_value() && *det->price == 1680);
    EXPECT_FALSE(det->sold_out);
}

// ============================================================================
// 3. 安全护栏测试（非商店页 / 出售页 / 购买弹窗 / 付费禁词均零点击中止）
// ============================================================================

PETIT_TEST(non_shop_and_safety_guards_perform_zero_clicks) {
    petit::CoordMapper mapper(1280, 720);

    // (A) 大世界非商店页 -> 优雅失败 + 零点击 + 不发扫描结果事件
    {
        SimClock clock;
        RecordingTouch touch;
        petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
        FixedHudProbe hud;
        hud.idle = true;
        FnFrameSource frames([]() {
            petit::Image img(1280, 720, petit::PixelFormat::BGR24);
            img.fill_bgr(120, 140, 120);
            return img;
        });
        FnOcrProvider ocr([](const petit::Rect&) {
            return std::vector<petit::OcrHit>{{"活动中心", {1100, 30, 90, 28}, 0.98}};
        });
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

        const auto r = petit::run_shop_item_scan(ctx, petit::ShopItemScanConfig{});
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("shop_not_open"));
        EXPECT_TRUE(touch.events.empty());
        for (const auto& l : logs) {
            EXPECT_TRUE(l.find("shop_item_scan_result") == std::string::npos);
        }
    }

    // (B) 格连出售页 -> 零点击中止
    {
        SimClock clock;
        RecordingTouch touch;
        petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
        FnFrameSource frames([]() { return make_shop_frame(kTabGroceriesBox, 0); });
        FnOcrProvider ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rect_overlaps(roi, {20, 15, 260, 68})) {
                return {{"格连商店 - 出售物品", {30, 24, 180, 32}, 0.98}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        const auto r = petit::run_shop_item_scan(ctx, petit::ShopItemScanConfig{});
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("shop_sell_page_guard"));
        EXPECT_TRUE(touch.events.empty());
    }

    // (C) 购买弹窗已打开 -> 零点击中止，绝不误点「购买」
    {
        SimClock clock;
        RecordingTouch touch;
        petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
        FnFrameSource frames([]() { return make_mobile_purchase_modal_frame(); });
        FnOcrProvider ocr([](const petit::Rect&) { return default_tab_hits(); });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        const auto r = petit::run_shop_item_scan(ctx, petit::ShopItemScanConfig{});
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("purchase_modal_open"));
        EXPECT_TRUE(touch.events.empty());
    }

    // (D) 中央付费充值弹窗 -> 零点击中止
    {
        SimClock clock;
        RecordingTouch touch;
        petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
        FnFrameSource frames([]() { return make_shop_frame(kTabFashionBox, 0); });
        FnOcrProvider ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (rect_overlaps(roi, {400, 200, 480, 300})) {
                return {{"星钻不足，是否前往充值", {480, 320, 240, 30}, 0.97}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        const auto r = petit::run_shop_item_scan(ctx, petit::ShopItemScanConfig{});
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.stop_reason, std::string("forbidden_modal_guard"));
        EXPECT_TRUE(touch.events.empty());
    }
}

// ============================================================================
// 4. 多页签切换 + 多页翻页 + 去重汇总 + 结构化事件发射全链路测试
// ============================================================================

PETIT_TEST(multi_tab_scan_scroll_and_emit_structured_event) {
    petit::CoordMapper mapper(1280, 720);
    SimClock clock;

    petit::ShopTab current_tab = petit::ShopTab::Groceries;
    int fashion_page = 0;
    int garden_page = 0;
    int groceries_page = 0;

    class SimShopTouch final : public petit::ITouchBackend {
    public:
        petit::ShopTab& tab;
        int& fp;
        int& gp;
        int& grp;
        std::vector<TouchEvent> events;

        SimShopTouch(petit::ShopTab& t, int& f, int& g, int& gr)
            : tab(t), fp(f), gp(g), grp(gr) {}

        bool click(int x, int y, int, int) override {
            events.push_back({"click", x, y, 0, 0});
            if (x >= kTabFashionBox.x && x <= kTabFashionBox.right() && y >= 76 && y <= 152) {
                tab = petit::ShopTab::Fashion;
                fp = 0;
            } else if (x >= kTabGardenBox.x && x <= kTabGardenBox.right() && y >= 76 && y <= 152) {
                tab = petit::ShopTab::Garden;
                gp = 0;
            } else if (x >= kTabGroceriesBox.x && x <= kTabGroceriesBox.right() && y >= 76 && y <= 152) {
                tab = petit::ShopTab::Groceries;
                grp = 0;
            }
            return true;
        }
        bool swipe(int x1, int y1, int x2, int y2, int, int, int) override {
            events.push_back({"swipe", x1, y1, x2, y2});
            if (y1 > y2) {
                if (tab == petit::ShopTab::Fashion) fp = std::min(fp + 1, 1);
                if (tab == petit::ShopTab::Garden) gp = 0;
                if (tab == petit::ShopTab::Groceries) grp = 0;
            }
            return true;
        }
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
    };

    SimShopTouch touch(current_tab, fashion_page, garden_page, groceries_page);
    petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    FnFrameSource frames([&]() -> petit::Image {
        if (current_tab == petit::ShopTab::Fashion) {
            return make_shop_frame(kTabFashionBox, static_cast<std::uint8_t>(1 + fashion_page));
        }
        if (current_tab == petit::ShopTab::Garden) {
            return make_shop_frame(kTabGardenBox, 5);
        }
        return make_shop_frame(kTabGroceriesBox, 9);
    });

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y >= 70 && roi.y <= 90 && roi.h <= 90) {
            return default_tab_hits();
        }
        if (roi.x <= 50 && roi.y <= 40) {
            return {{"格连商店", {30, 24, 120, 32}, 0.99}};
        }
        if (roi.x >= 450 && roi.y >= 130 && roi.h >= 400) {
            if (current_tab == petit::ShopTab::Fashion) {
                if (fashion_page == 0) {
                    return {
                        {"蓝色格纹裤", {540, 300, 90, 24}, 0.97},
                        {"1200", {565, 338, 44, 20}, 0.95},
                        {"学院黑衬衣", {730, 300, 90, 24}, 0.96},
                        {"1500", {755, 338, 44, 20}, 0.95},
                    };
                }
                return {
                    // 第二页包含重叠商品「学院黑衬衣」与新售罄商品「盗火恐龙睡衣」
                    {"学院黑衬衣", {540, 300, 90, 24}, 0.96},
                    {"1500", {565, 338, 44, 20}, 0.95},
                    {"盗火恐龙睡衣", {730, 300, 108, 24}, 0.97},
                    {"已售罄", {755, 338, 56, 20}, 0.96},
                };
            }
            if (current_tab == petit::ShopTab::Garden) {
                return {
                    {"水稻种子", {540, 300, 80, 24}, 0.98},
                    {"80", {565, 338, 30, 20}, 0.95},
                };
            }
            return {
                {"肉", {565, 300, 26, 24}, 0.98},
                {"120", {560, 338, 36, 20}, 0.95},
                {"蛋", {755, 300, 26, 24}, 0.98},
                {"90", {755, 338, 30, 20}, 0.95},
            };
        }
        return {};
    });

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::ShopItemScanConfig cfg{};
    cfg.auto_publish_draft = true;
    cfg.day_key_override = "2027-01-01";
    cfg.max_scroll_steps_per_tab = 4;

    const auto res = petit::run_shop_item_scan(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_FALSE(res.truncated);
    EXPECT_EQ(res.day_key, std::string("2027-01-01"));
    EXPECT_EQ(res.tabs_scanned.size(), 3u);
    EXPECT_EQ(res.items.size(), 6u);

    // 确认触控仅发生在页签栏点击与货架滚动，零点击卡片/购买按钮
    for (const auto& ev : touch.events) {
        if (ev.op == "click") {
            EXPECT_TRUE(ev.y1 >= 76 && ev.y1 <= 152);
        }
    }

    // 校验 @@PETIT:METRIC@@ 结构化事件完整字段与 Schema
    std::string metric_json;
    for (const auto& line : logs) {
        if (line.rfind(petit::common::kPrefixMetric, 0) == 0 &&
            line.find("shop_item_scan_result") != std::string::npos) {
            metric_json = line.substr(petit::common::kPrefixMetric.size());
        }
    }
    EXPECT_FALSE(metric_json.empty());

    const auto parsed = petit::parse_json(metric_json);
    EXPECT_TRUE(parsed.ok() && parsed.value.is_object());
    const auto& o = parsed.value;
    EXPECT_EQ(o.find("event")->as_string(), std::string("shop_item_scan_result"));
    EXPECT_EQ(o.find("phase")->as_string(), std::string("shop_item_scan_result"));
    EXPECT_EQ(o.find("task")->as_string(), std::string("PetitShopItemScan"));
    EXPECT_EQ(o.find("schema_version")->as_int(), 1);
    EXPECT_EQ(o.find("day_key")->as_string(), std::string("2027-01-01"));
    EXPECT_TRUE(o.find("auto_publish_draft")->as_bool(false));
    EXPECT_FALSE(o.find("truncated")->as_bool(true));
    EXPECT_EQ(o.find("tabs_scanned")->as_array().size(), 3u);
    EXPECT_EQ(o.find("tabs_scanned")->as_array()[0].as_string(), std::string("fashion"));
    EXPECT_EQ(o.find("tabs_scanned")->as_array()[1].as_string(), std::string("garden"));
    EXPECT_EQ(o.find("tabs_scanned")->as_array()[2].as_string(), std::string("groceries"));

    const auto& items_arr = o.find("items")->as_array();
    EXPECT_EQ(items_arr.size(), 6u);
    EXPECT_EQ(items_arr[0].find("name")->as_string(), std::string("蓝色格纹裤"));
    EXPECT_EQ(items_arr[0].find("tab")->as_string(), std::string("fashion"));
    EXPECT_EQ(items_arr[0].find("price")->as_int(), 1200);
    EXPECT_FALSE(items_arr[0].find("sold_out")->as_bool(true));

    EXPECT_EQ(items_arr[2].find("name")->as_string(), std::string("盗火恐龙睡衣"));
    EXPECT_TRUE(items_arr[2].find("price")->is_null());
    EXPECT_TRUE(items_arr[2].find("sold_out")->as_bool(false));
}

// ============================================================================
// 5. 无限滚动上限防死循环截断测试
// ============================================================================

PETIT_TEST(scroll_cap_prevents_infinite_loop_and_sets_truncated) {
    petit::CoordMapper mapper(1280, 720);
    SimClock clock;
    int page = 0;

    class InfiniteScrollTouch final : public petit::ITouchBackend {
    public:
        int& p;
        int swipes = 0;
        explicit InfiniteScrollTouch(int& page_ref) : p(page_ref) {}
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override {
            ++swipes;
            ++p;
            return true;
        }
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
    };

    InfiniteScrollTouch touch(page);
    petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    FnFrameSource frames([&]() {
        return make_shop_frame(kTabFashionBox, static_cast<std::uint8_t>(page + 1));
    });
    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y >= 70 && roi.y <= 90 && roi.h <= 90) return default_tab_hits();
        if (roi.x >= 450 && roi.y >= 130 && roi.h >= 400) {
            return {
                {"星云外套" + std::to_string(page), {540, 300, 100, 24}, 0.96},
                {std::to_string(500 + page * 100), {565, 338, 44, 20}, 0.95},
            };
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    petit::ShopItemScanConfig cfg{};
    cfg.tabs = {petit::ShopTab::Fashion};
    cfg.max_scroll_steps_per_tab = 2;
    cfg.day_key_override = "2027-01-01";

    const auto res = petit::run_shop_item_scan(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.truncated);
    EXPECT_EQ(touch.swipes, 2);
    EXPECT_EQ(res.items.size(), 3u);
}

// ============================================================================
// 6. 重试页签点击前安全门复核 + 滚动中页签消失且呈现出售特征中止测试
// ============================================================================

PETIT_TEST(ensure_scan_tab_retry_aborts_on_safety_guard_without_second_click) {
    petit::CoordMapper mapper(1280, 720);
    SimClock clock;
    int captures = 0;
    RecordingTouch touch;
    petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    FnFrameSource frames([&]() {
        ++captures;
        // 首帧处于杂货小物页签；首次点击服饰家居后，新抓帧弹出购买确认弹窗。
        if (captures == 1) {
            return make_shop_frame(kTabGroceriesBox, 1);
        }
        return make_mobile_purchase_modal_frame();
    });

    FnOcrProvider ocr([](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y >= 70 && roi.y <= 90 && roi.h <= 90) {
            return default_tab_hits();
        }
        if (roi.x <= 50 && roi.y <= 40) {
            return {{"格连商店", {30, 24, 120, 32}, 0.99}};
        }
        return {};
    });

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::ShopItemScanConfig cfg{};
    cfg.tabs = {petit::ShopTab::Fashion};
    cfg.day_key_override = "2027-01-01";

    const auto res = petit::run_shop_item_scan(ctx, cfg);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.stop_reason, std::string("purchase_modal_open"));
    // 仅允许第 1 次切换页签点击；attempt==1 重试前必须由安全门拦截，绝不发起第 2 次点击。
    int click_count = 0;
    for (const auto& ev : touch.events) {
        if (ev.op == "click") ++click_count;
    }
    EXPECT_EQ(click_count, 1);
    for (const auto& line : logs) {
        EXPECT_TRUE(line.find("shop_item_scan_result") == std::string::npos);
    }
}

PETIT_TEST(scroll_loop_aborts_when_tabs_disappear_with_sell_page_features) {
    petit::CoordMapper mapper(1280, 720);
    SimClock clock;
    bool on_sell_page = false;

    class ScrollToSellTouch final : public petit::ITouchBackend {
    public:
        bool& sell_flag;
        int swipes = 0;
        explicit ScrollToSellTouch(bool& flag) : sell_flag(flag) {}
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override {
            ++swipes;
            sell_flag = true;
            return true;
        }
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
    };

    ScrollToSellTouch touch(on_sell_page);
    petit::TouchGuard touch_guard(touch, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    FnFrameSource frames([&]() {
        return make_shop_frame(on_sell_page ? petit::Rect{} : kTabFashionBox, on_sell_page ? 8 : 1);
    });
    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        // 切到出售页后顶栏仍含「格连商店」，页签栏消失，正文网格出现出售特征词。
        if (roi.x <= 50 && roi.y <= 40) {
            return {{"格连商店", {30, 24, 120, 32}, 0.99}};
        }
        if (roi.y >= 70 && roi.y <= 90 && roi.h <= 90) {
            return on_sell_page ? std::vector<petit::OcrHit>{} : default_tab_hits();
        }
        if (roi.x >= 450 && roi.y >= 130 && roi.h >= 400) {
            if (on_sell_page) {
                return {
                    {"全部出售", {820, 620, 110, 32}, 0.97},
                    {"预计获得 500", {540, 620, 140, 28}, 0.96},
                };
            }
            return {
                {"蓝色格纹裤", {540, 300, 90, 24}, 0.97},
                {"1200", {565, 338, 44, 20}, 0.95},
            };
        }
        return {};
    });

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::ShopItemScanConfig cfg{};
    cfg.tabs = {petit::ShopTab::Fashion};
    cfg.max_scroll_steps_per_tab = 4;
    cfg.day_key_override = "2027-01-01";

    const auto res = petit::run_shop_item_scan(ctx, cfg);
    EXPECT_FALSE(res.ok);
    EXPECT_EQ(res.stop_reason, std::string("shop_sell_page_guard"));
    EXPECT_EQ(touch.swipes, 1);
    for (const auto& line : logs) {
        EXPECT_TRUE(line.find("shop_item_scan_result") == std::string::npos);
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
    std::cout << "[test_shop_item_scan] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
