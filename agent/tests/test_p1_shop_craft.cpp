#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <string>
#include <vector>

#include "petit/common/vision/mask_ops.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/shop_craft.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/craft_shop/shop_nav_internal.hpp"

namespace fs = std::filesystem;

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

void blit_image(petit::Image& dst, const petit::Image& src, int ox, int oy) {
    for (int y = 0; y < src.height(); ++y) {
        const int dy = oy + y;
        if (dy < 0 || dy >= dst.height()) continue;
        for (int x = 0; x < src.width(); ++x) {
            const int dx = ox + x;
            if (dx < 0 || dx >= dst.width()) continue;
            const std::uint8_t* sp = src.ptr(x, y);
            if (src.channels() == 4) {
                if (sp[3] >= 128) dst.set_bgr(dx, dy, sp[0], sp[1], sp[2]);
            } else if (src.channels() == 3) {
                dst.set_bgr(dx, dy, sp[0], sp[1], sp[2]);
            } else if (src.channels() == 1) {
                dst.set_bgr(dx, dy, sp[0], sp[0], sp[0]);
            }
        }
    }
}

petit::ResourceResolver repo_resolver() {
    return petit::ResourceResolver(PETIT_REPO_RESOURCE_DIR, "");
}

petit::Image make_blank_720(std::uint8_t b = 230, std::uint8_t g = 240, std::uint8_t r = 245) {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(b, g, r);
    return img;
}

// 在手工制作详情帧上绘制启用/禁用态「+」圆钮（匹配实机 [1129,558,42,41] 统计特征）。
void draw_craft_plus_button(petit::Image& frame, bool enabled) {
    const petit::Rect r{1129, 558, 42, 41};
    if (enabled) {
        // 启用态：炭黑底 + 纯白 '+' 十字
        frame.fill_rect_bgr(r, 42, 45, 48);
        frame.fill_rect_bgr({1146, 565, 8, 27}, 248, 248, 248);
        frame.fill_rect_bgr({1136, 574, 28, 8}, 248, 248, 248);
    } else {
        // 禁用态：置灰圆钮（vdark=0, grey>0.6）
        frame.fill_rect_bgr(r, 145, 148, 150);
        frame.fill_rect_bgr({1146, 565, 8, 27}, 220, 222, 224);
        frame.fill_rect_bgr({1136, 574, 28, 8}, 220, 222, 224);
    }
}

// 绘制符合移动端实机标定（manifest_shop.json）的商店购买弹窗（含暖米灰圆盘 BGR=[173,193,198]，teal_ratio=0）。
petit::Image make_mobile_shop_modal_frame(bool slider_max, bool red_insufficient_price = false) {
    petit::Image img = make_blank_720(60, 62, 65);
    // 深棕灰顶部标题栏 [298,128,684,55]
    img.fill_rect_bgr({298, 128, 684, 55}, 62, 66, 70);
    // 奶油主面板 [298,183,684,403]
    img.fill_rect_bgr({298, 183, 684, 403}, 222, 240, 250);
    // 左侧暖米灰圆盘 [366,285,127,127] — BGR=(173,193,198)，teal_ratio 严格为 0
    img.fill_rect_bgr({366, 285, 127, 127}, 173, 193, 198);
    // 底部双深色按钮（Cancel [390,514,242,58] + Buy [648,514,242,58]，中间保留 16px 奶油间隙 [632..648]）
    img.fill_rect_bgr({390, 514, 242, 58}, 45, 48, 52);
    img.fill_rect_bgr({648, 514, 242, 58}, 45, 48, 52);

    // 数量滑块轨道 [666,388,200,32] + [+] 按钮 [873,383,41,42]
    if (slider_max) {
        img.fill_rect_bgr({666, 388, 200, 32}, 85, 205, 248);  // 满金黄滑条
        img.fill_rect_bgr({873, 383, 41, 42}, 150, 152, 155);  // 置灰禁用 [+]
    } else {
        img.fill_rect_bgr({666, 388, 200, 32}, 52, 55, 58);    // 未拉满深色轨道
        img.fill_rect_bgr({873, 383, 41, 42}, 48, 50, 54);     // 深色可用 [+]
    }

    if (red_insufficient_price) {
        // 总价区绘制醒目红色告警字像素
        img.fill_rect_bgr({860, 452, 46, 26}, 55, 60, 232);
    }
    return img;
}

petit::Image make_reward_overlay_frame() {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(24, 26, 28);                         // 暗背景
    img.fill_rect_bgr({540, 108, 300, 52}, 75, 212, 248);  // 顶部金色横幅
    img.fill_rect_bgr({530, 646, 220, 36}, 210, 230, 240); // 底部奶油继续提示
    return img;
}

std::vector<petit::OcrHit> make_modal_ocr_hits(std::string_view item_name,
                                               std::string_view total_price,
                                               std::string_view qty_text = "购买数量：5") {
    return {
        {"购买物品", {592, 144, 95, 29}, 0.99},
        {std::string(item_name), {568, 208, 108, 34}, 0.99},
        {std::string(qty_text), {709, 357, 118, 24}, 0.99},
        {"合计：", {592, 450, 64, 34}, 0.99},
        {std::string(total_price), {885, 452, 48, 28}, 0.99},
        {"取消", {500, 526, 60, 34}, 1.0},
        {"购买", {758, 527, 60, 33}, 1.0},
    };
}

} // namespace

// ============================================================================
// 1. CraftingVision & CraftingSkipController Tests
// ============================================================================

PETIT_TEST(craft_templates_load_and_detect_confirm_skip_complete) {
    const auto resolver = repo_resolver();
    petit::CraftingVision vision;
    const auto loaded = vision.load_from_resolver(resolver);
    EXPECT_TRUE(loaded.ok());
    EXPECT_TRUE(vision.confirm_ready());
    EXPECT_TRUE(vision.complete_ready());
    EXPECT_TRUE(vision.skip_ready());
    EXPECT_TRUE(vision.ready());

    const auto p_confirm = resolver.resolve_image("exploration/craft_confirm_btn.png");
    const auto p_title = resolver.resolve_image("exploration/craft_done_title.png");
    const auto p_cont = resolver.resolve_image("exploration/craft_continue_btn.png");
    const auto p_skip = resolver.resolve_image("exploration/cook_skip_icon.png");
    EXPECT_TRUE(p_confirm.has_value() && p_title.has_value() && p_cont.has_value() && p_skip.has_value());

    const auto img_confirm = petit::load_png_file(*p_confirm);
    const auto img_title = petit::load_png_file(*p_title);
    const auto img_cont = petit::load_png_file(*p_cont);
    const auto img_skip = petit::load_png_file(*p_skip);
    EXPECT_TRUE(img_confirm.ok() && img_title.ok() && img_cont.ok() && img_skip.ok());

    petit::CoordMapper mapper(1280, 720);

    // 1) 空白背景不误触任何检测
    const petit::Image blank = make_blank_720();
    EXPECT_FALSE(vision.detect_confirm_button(blank.view(), mapper).has_value());
    EXPECT_FALSE(vision.detect_skip(blank.view(), mapper).has_value());
    EXPECT_FALSE(vision.detect_complete(blank.view(), mapper).has_value());

    // 2) 详情页：确认制作 + 启用/禁用 '+' 按钮
    petit::Image detail = make_blank_720();
    blit_image(detail, img_confirm.value, 950, 631);
    draw_craft_plus_button(detail, true);
    const auto chit = vision.detect_confirm_button(detail.view(), mapper);
    EXPECT_TRUE(chit.has_value());
    EXPECT_TRUE(chit->primary_score >= 0.95);
    const auto plus_on = vision.detect_quantity_plus_enabled(detail.view(), mapper, &(*chit));
    EXPECT_TRUE(plus_on.has_value());
    EXPECT_NEAR(static_cast<double>(plus_on->x), 1150.0, 6.0);
    EXPECT_NEAR(static_cast<double>(plus_on->y), 578.0, 6.0);

    draw_craft_plus_button(detail, false);
    const auto plus_off = vision.detect_quantity_plus_enabled(detail.view(), mapper, &(*chit));
    EXPECT_FALSE(plus_off.has_value());

    // 3) 跳过动画：100% 复用 cook_skip_icon.png
    petit::Image skip_frame = make_blank_720(70, 90, 100);
    blit_image(skip_frame, img_skip.value, 1222, 36);
    const auto shit = vision.detect_skip(skip_frame.view(), mapper);
    EXPECT_TRUE(shit.has_value());
    EXPECT_TRUE(shit->primary_score >= 0.95);

    // 4) 完成页：必须同时命中金色「制作完成」与深色「继续制作」
    petit::Image only_title = make_blank_720();
    blit_image(only_title, img_title.value, 142, 110);
    EXPECT_FALSE(vision.detect_complete(only_title.view(), mapper).has_value());

    // 仅有「制作完成」+ 左侧「收下」深色胶囊 -> detect_done_accept_only 命中 (490,626)
    only_title.fill_rect_bgr({371, 598, 238, 58}, 45, 48, 52);
    only_title.fill_rect_bgr({465, 616, 48, 22}, 240, 240, 240);
    const auto ahit = vision.detect_done_accept_only(only_title.view(), mapper);
    EXPECT_TRUE(ahit.has_value());
    EXPECT_NEAR(static_cast<double>(ahit->click_point.x), 490.0, 4.0);
    EXPECT_NEAR(static_cast<double>(ahit->click_point.y), 626.0, 4.0);

    petit::Image complete_frame = make_blank_720();
    blit_image(complete_frame, img_title.value, 142, 110);
    blit_image(complete_frame, img_cont.value, 742, 605);
    const auto comp = vision.detect_complete(complete_frame.view(), mapper);
    EXPECT_TRUE(comp.has_value());
    EXPECT_NEAR(static_cast<double>(comp->accept_point.x), 490.0, 4.0);
    EXPECT_NEAR(static_cast<double>(comp->accept_point.y), 626.0, 4.0);
    EXPECT_NEAR(static_cast<double>(comp->click_point.x), 831.0, 25.0);
}

PETIT_TEST(craft_skip_controller_menu_gate_protects_unrelated_cutscenes) {
    const auto resolver = repo_resolver();
    petit::CraftingVision vision;
    EXPECT_TRUE(vision.load_from_resolver(resolver).ok());

    const auto img_confirm = petit::load_png_file(*resolver.resolve_image("exploration/craft_confirm_btn.png"));
    const auto img_skip = petit::load_png_file(*resolver.resolve_image("exploration/cook_skip_icon.png"));
    const auto img_title = petit::load_png_file(*resolver.resolve_image("exploration/craft_done_title.png"));
    const auto img_cont = petit::load_png_file(*resolver.resolve_image("exploration/craft_continue_btn.png"));

    petit::CoordMapper mapper(1280, 720);
    petit::CraftingSkipController ctrl(vision);

    petit::Image skip_frame = make_blank_720(70, 90, 100);
    blit_image(skip_frame, img_skip.value, 1222, 36);

    // 未见过「确认制作」详情页时，跳过图标绝不触发（保护无关剧情/过场）。
    const auto d0 = ctrl.step(skip_frame.view(), mapper, 10.0, false, false);
    EXPECT_TRUE(d0.action == petit::CraftingActionKind::None);

    // 观察到详情页后武装菜单门禁。
    petit::Image detail = make_blank_720();
    blit_image(detail, img_confirm.value, 950, 631);
    const auto d1 = ctrl.step(detail.view(), mapper, 11.0, false, false);
    EXPECT_EQ(d1.kind, std::string("craft_menu"));
    EXPECT_TRUE(ctrl.is_menu_armed(15.0));

    // 现在允许点击跳过图标。
    const auto d2 = ctrl.step(skip_frame.view(), mapper, 12.0, false, false);
    EXPECT_TRUE(d2.action == petit::CraftingActionKind::ClickSkip);
    ctrl.on_acted(d2, 12.0);
    EXPECT_TRUE(ctrl.phase() == petit::CraftingPhase::PostSkip);

    // 完成页触发点击「继续制作」。
    petit::Image comp = make_blank_720();
    blit_image(comp, img_title.value, 142, 110);
    blit_image(comp, img_cont.value, 742, 605);
    const auto d3 = ctrl.step(comp.view(), mapper, 13.0, false, false);
    EXPECT_TRUE(d3.action == petit::CraftingActionKind::ClickContinue);
    ctrl.on_acted(d3, 13.0);

    // 回到主世界 HUD 立即重置解除武装。
    const petit::Image blank = make_blank_720();
    const auto d4 = ctrl.step(blank.view(), mapper, 14.0, /*hud_idle=*/true, false);
    EXPECT_EQ(d4.kind, std::string("done"));
    EXPECT_FALSE(ctrl.active());
    EXPECT_FALSE(ctrl.is_menu_armed(14.5));
}

PETIT_TEST(craft_task_config_and_auto_max_batch_5x_loop) {
    const auto cfg = petit::AssistCraftingConfig::from_json(
        R"({"mode":"auto_craft","auto_max_batch":true,"max_rounds":"2","skip_animation":true,"auto_continue":true})");
    EXPECT_EQ(cfg.mode, std::string("auto_craft"));
    EXPECT_TRUE(cfg.auto_max_batch);
    EXPECT_EQ(cfg.max_rounds, 2);
    EXPECT_TRUE(cfg.skip_animation);
    EXPECT_TRUE(cfg.auto_continue);

    const auto cfg_unlim = petit::AssistCraftingConfig::from_json(
        R"({"mode":"assist_only","auto_max_batch":false,"max_rounds":"unlimited","prefer_accept":true})");
    EXPECT_EQ(cfg_unlim.mode, std::string("assist_only"));
    EXPECT_FALSE(cfg_unlim.auto_max_batch);
    EXPECT_EQ(cfg_unlim.max_rounds, 0);
    EXPECT_TRUE(cfg_unlim.prefer_accept);

    // Wave D3 盲审 P2 回归：超上限字符串（如 "600" / 溢出大数）必须钳位至 500，绝不静默退化为 0（无限制作）。
    EXPECT_EQ(petit::AssistCraftingConfig::from_json(R"({"max_rounds":"600"})").max_rounds, 500);
    EXPECT_EQ(petit::AssistCraftingConfig::from_json(R"({"max_rounds":"999999999999"})").max_rounds, 500);
    EXPECT_EQ(petit::AssistCraftingConfig::from_json(R"({"max_rounds":""})").max_rounds, 0);
    EXPECT_EQ(petit::AssistCraftingConfig::from_json(R"({"max_rounds":"-1"})").max_rounds, 0);

    // 端到端离线状态机：模拟每轮初始 qty=1，点击 '+' 4 次达到 5 次上限（第 5 次呈现禁用态），
    // 再点「确认制作」-> 跳过动画 -> 点击「继续制作」，完成 2 轮精准收尾。
    const auto resolver = repo_resolver();
    petit::CraftingVision vision;
    EXPECT_TRUE(vision.load_from_resolver(resolver).ok());

    const auto img_confirm = petit::load_png_file(*resolver.resolve_image("exploration/craft_confirm_btn.png")).value;
    const auto img_skip = petit::load_png_file(*resolver.resolve_image("exploration/cook_skip_icon.png")).value;
    const auto img_title = petit::load_png_file(*resolver.resolve_image("exploration/craft_done_title.png")).value;
    const auto img_cont = petit::load_png_file(*resolver.resolve_image("exploration/craft_continue_btn.png")).value;

    enum class SimScreen { Detail, Cutscene, Complete, Transition };
    SimScreen screen = SimScreen::Detail;
    int qty = 1;
    int transition_ticks = 0;

    RecordingTouch touch_backend;
    petit::TouchGuard touch(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);

    // 拦截触控副作用以推进模拟游戏画面状态。
    class SimCraftTouch final : public petit::ITouchBackend {
    public:
        SimScreen& screen;
        int& qty;
        int& transition_ticks;
        std::vector<TouchEvent> clicks;

        SimCraftTouch(SimScreen& s, int& q, int& tt) : screen(s), qty(q), transition_ticks(tt) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click(int x, int y, int, int) override {
            clicks.push_back({"click", x, y, 0, 0});
            if (screen == SimScreen::Detail && std::abs(x - 1150) <= 30 && std::abs(y - 578) <= 30) {
                qty = std::min(5, qty + 1);
            } else if (screen == SimScreen::Detail && x >= 920 && y >= 615) {
                screen = SimScreen::Cutscene;
            } else if (screen == SimScreen::Cutscene && x >= 1150 && y <= 100) {
                screen = SimScreen::Complete;
            } else if (screen == SimScreen::Complete && x >= 700 && y >= 590) {
                screen = SimScreen::Transition;
                transition_ticks = 0;
            }
            return true;
        }
    } sim_touch_backend(screen, qty, transition_ticks);
    petit::TouchGuard sim_touch(sim_touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));

    FnFrameSource frames([&]() {
        if (screen == SimScreen::Detail) {
            petit::Image f = make_blank_720();
            blit_image(f, img_confirm, 950, 631);
            draw_craft_plus_button(f, qty < 5);
            return f;
        }
        if (screen == SimScreen::Cutscene) {
            petit::Image f = make_blank_720(70, 90, 100);
            blit_image(f, img_skip, 1222, 36);
            return f;
        }
        if (screen == SimScreen::Complete) {
            petit::Image f = make_blank_720();
            blit_image(f, img_title, 142, 110);
            blit_image(f, img_cont, 742, 605);
            return f;
        }
        ++transition_ticks;
        if (transition_ticks >= 2) {
            screen = SimScreen::Detail;
            qty = 1;
        }
        return make_blank_720();
    });

    petit::DialogueDetector dialogue_detector;
    dialogue_detector.load_from_resolver(resolver);

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &sim_touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.resolver = &resolver;
    ctx.dialogue = &dialogue_detector;

    const auto res = petit::run_assist_crafting(ctx, cfg, &vision);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.rounds_completed, 2);
    EXPECT_EQ(res.craft_starts, 2);
    EXPECT_EQ(res.plus_clicks, 8); // 每轮从 1 点 4 次 '+' 拉满到 5，共 2 轮 = 8 次
    EXPECT_EQ(res.skips, 2);
    EXPECT_EQ(res.continues, 2);
    EXPECT_EQ(res.stop_reason, std::string("max_rounds_reached"));
}

// ============================================================================
// 2. ShopVision & ShopBulkBuy Tests
// ============================================================================

PETIT_TEST(shop_config_parsing_and_text_matching) {
    // 默认开箱包含 肉/蛋/奶（杂货小物）
    const auto def_cfg = petit::ShopBulkBuyConfig::from_json("");
    EXPECT_EQ(def_cfg.items.size(), std::size_t{3});
    EXPECT_EQ(def_cfg.items[0].name, std::string("肉"));
    EXPECT_TRUE(def_cfg.items[0].tab == petit::ShopTab::Groceries);
    EXPECT_TRUE(def_cfg.max_batch);
    EXPECT_TRUE(def_cfg.auto_close);
    EXPECT_EQ(def_cfg.effective_loops(), 10);

    // 规范 tab:name + 中文页签前缀 + 自动去重 + 自定义轮次
    const auto custom_cfg = petit::ShopBulkBuyConfig::from_json(
        R"({"items_list":"groceries:色彩罐头,缤纷园艺:水稻种子,groceries:色彩罐头,all:限定家具","max_batch":true,"loops":5,"use_custom_loops":true,"custom_loops":18,"auto_close":false})");
    EXPECT_EQ(custom_cfg.items.size(), std::size_t{3});
    EXPECT_EQ(custom_cfg.items[0].name, std::string("色彩罐头"));
    EXPECT_TRUE(custom_cfg.items[0].tab == petit::ShopTab::Groceries);
    EXPECT_EQ(custom_cfg.items[1].name, std::string("水稻种子"));
    EXPECT_TRUE(custom_cfg.items[1].tab == petit::ShopTab::Garden);
    EXPECT_EQ(custom_cfg.items[2].name, std::string("限定家具"));
    EXPECT_TRUE(custom_cfg.items[2].tab == petit::ShopTab::All);
    EXPECT_EQ(custom_cfg.effective_loops(), 18);
    EXPECT_FALSE(custom_cfg.auto_close);

    // JSON 数组格式兼容
    const auto json_items = petit::ShopBulkBuyConfig::parse_items_spec(
        R"([{"name":"白雏菊种子","tab":"garden"},{"name":"蓝色拼花瓷浴缸","tab":"fashion"}])");
    EXPECT_EQ(json_items.size(), std::size_t{2});
    EXPECT_EQ(json_items[0].name, std::string("白雏菊种子"));
    EXPECT_TRUE(json_items[0].tab == petit::ShopTab::Garden);
    EXPECT_EQ(json_items[1].name, std::string("蓝色拼花瓷浴缸"));
    EXPECT_TRUE(json_items[1].tab == petit::ShopTab::Fashion);

    // 繁简折叠与防短词误匹配
    EXPECT_TRUE(petit::shop_item_name_matches("黃雏菊种子", "黄雏菊种子"));
    EXPECT_TRUE(petit::shop_item_name_matches("蓝色拼花资浴缸", "蓝色拼花瓷浴缸"));
    EXPECT_TRUE(petit::shop_item_name_matches("肉", "肉"));
    EXPECT_TRUE(petit::shop_item_name_matches("meat", "肉"));
    EXPECT_FALSE(petit::shop_item_name_matches("红烧肉", "肉"));
    EXPECT_FALSE(petit::shop_item_name_matches("蛋挞", "蛋"));
    EXPECT_FALSE(petit::shop_item_name_matches("630", "肉"));
}

PETIT_TEST(shop_tab_underline_never_collides_with_row1_card_top_edge) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image frame = make_blank_720(52, 58, 62); // 深色商店顶栏背景

    // 在 y=161 精确绘制 Row-1 奶油色商品卡片顶边（旧基线 dy=+36 会扫到 y=164 触发假阳性！）
    frame.fill_rect_bgr({491, 161, 169, 199}, 223, 243, 253);
    frame.fill_rect_bgr({675, 161, 169, 199}, 223, 243, 253);
    frame.fill_rect_bgr({859, 161, 169, 199}, 223, 243, 253);
    frame.fill_rect_bgr({1043, 161, 169, 199}, 223, 243, 253);

    // 仅在「缤纷园艺」下方 [865..990, y=132..145] 绘制选中态奶油下划线胶囊
    frame.fill_rect_bgr({868, 133, 118, 12}, 228, 242, 250);

    const std::vector<petit::OcrHit> tab_hits = {
        {"备忘所需", {537, 96, 94, 32}, 0.99},
        {"杂货小物", {712, 96, 94, 32}, 0.99},
        {"缤纷园艺", {880, 96, 94, 32}, 0.99},
        {"服饰家居", {1052, 96, 94, 32}, 0.99},
    };
    const auto tabs = petit::ShopVision::detect_tabs(frame.view(), tab_hits, mapper);
    EXPECT_EQ(tabs.size(), std::size_t{4});
    EXPECT_FALSE(tabs[0].active); // 备忘所需
    EXPECT_FALSE(tabs[1].active); // 杂货小物（正下方就是 y=161 奶油卡顶边，必须为 false！）
    EXPECT_TRUE(tabs[1].underline_mean < 0.05);
    EXPECT_TRUE(tabs[2].active);  // 缤纷园艺
    EXPECT_TRUE(tabs[2].underline_mean >= 0.22);
    EXPECT_FALSE(tabs[3].active); // 服饰家居
}

PETIT_TEST(shop_modal_warm_beige_plate_ocr_slider_and_guards) {
    petit::CoordMapper mapper(1280, 720);

    // 1) qty=1 移动端暖米灰圆盘弹窗（teal_ratio=0，必须正确识别）
    const petit::Image modal_qty1 = make_mobile_shop_modal_frame(/*slider_max=*/false);
    const auto modal = petit::ShopVision::detect_purchase_modal(modal_qty1.view(), mapper);
    EXPECT_TRUE(modal.has_value());
    EXPECT_TRUE(modal->warm_plate_detected);
    EXPECT_NEAR(static_cast<double>(modal->slider_right_xy.x - modal->slider_left_xy.x), 171.0, 4.0);
    EXPECT_FALSE(petit::ShopVision::is_slider_at_max(modal_qty1.view(), *modal));

    // 2) 拉满态（独立上限 5 或 20 份）滑块检测为 true
    const petit::Image modal_max = make_mobile_shop_modal_frame(/*slider_max=*/true);
    EXPECT_TRUE(petit::ShopVision::is_slider_at_max(modal_max.view(), *modal));

    // 3) 正常 OCR 校验通过
    const auto ok_hits = make_modal_ocr_hits("色彩罐头", "100");
    const auto v_ok = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, ok_hits, "色彩罐头", 532);
    EXPECT_TRUE(v_ok.status == petit::ShopModalCheckStatus::Valid);
    EXPECT_TRUE(v_ok.total_cost.has_value() && *v_ok.total_cost == 100);
    EXPECT_TRUE(v_ok.buy_qty.has_value() && *v_ok.buy_qty == 5);

    // 4) 金币不足（余额 < 总价 / 红色价格 / 文字提示）均精准识别为 InsufficientCoins
    const auto v_bal = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, ok_hits, "色彩罐头", 50);
    EXPECT_TRUE(v_bal.status == petit::ShopModalCheckStatus::InsufficientCoins);

    const petit::Image modal_red = make_mobile_shop_modal_frame(/*slider_max=*/true, /*red_insufficient_price=*/true);
    const auto v_red = petit::ShopVision::validate_modal_ocr(modal_red.view(), *modal, ok_hits, "色彩罐头", 999);
    EXPECT_TRUE(v_red.status == petit::ShopModalCheckStatus::InsufficientCoins);

    // 5) 付费/星钻弹窗严格拦截为 ForbiddenPopup
    auto bad_hits = ok_hits;
    bad_hits.push_back({"前往星钻充值", {620, 300, 140, 30}, 0.99});
    const auto v_forbid = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, bad_hits, "色彩罐头", 999);
    EXPECT_TRUE(v_forbid.status == petit::ShopModalCheckStatus::ForbiddenPopup);

    // 6) 商品名失配严格拒绝
    const auto v_wrong = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, ok_hits, "水稻种子", 999);
    EXPECT_TRUE(v_wrong.status == petit::ShopModalCheckStatus::ItemNameMismatch);
}

PETIT_TEST(shop_bulk_buy_multi_item_tab_switch_skip_and_4step_exit) {
    enum class ShopScreen {
        List,
        ModalQty1,
        ModalMax,
        Reward,
        FarewellLine1,
        FarewellMenu,
        FarewellClosing,
        WorldHud,
    };

    ShopScreen screen = ShopScreen::List;
    petit::ShopTab active_tab = petit::ShopTab::Groceries;
    std::string active_modal_item;
    int coin_balance = 532;
    bool exit_clicked_x = false;
    bool exit_clicked_goodbye = false;
    int slider_swipes = 0;

    class SimShopTouch final : public petit::ITouchBackend {
    public:
        ShopScreen& screen;
        petit::ShopTab& active_tab;
        std::string& active_modal_item;
        int& coin_balance;
        bool& exit_clicked_x;
        bool& exit_clicked_goodbye;
        int& slider_swipes;

        SimShopTouch(ShopScreen& sc,
                     petit::ShopTab& tab,
                     std::string& item,
                     int& coin,
                     bool& ex,
                     bool& eg,
                     int& sw)
            : screen(sc),
              active_tab(tab),
              active_modal_item(item),
              coin_balance(coin),
              exit_clicked_x(ex),
              exit_clicked_goodbye(eg),
              slider_swipes(sw) {}

        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int x1, int y1, int x2, int y2, int, int, int) override {
            if (screen == ShopScreen::ModalQty1 && x2 > x1 + 100 && std::abs(y1 - y2) <= 20) {
                ++slider_swipes;
                screen = ShopScreen::ModalMax;
            }
            return true;
        }
        bool click(int x, int y, int, int) override {
            if (screen == ShopScreen::List) {
                // 右上角商店关闭 X (1219, 46)
                if (x >= 1180 && y <= 85) {
                    exit_clicked_x = true;
                    screen = ShopScreen::FarewellLine1;
                    return true;
                }
                // 4 页签栏
                if (y >= 80 && y <= 145) {
                    if (x >= 500 && x <= 650) active_tab = petit::ShopTab::Memo;
                    else if (x >= 680 && x <= 830) active_tab = petit::ShopTab::Groceries;
                    else if (x >= 860 && x <= 1000) active_tab = petit::ShopTab::Garden;
                    else if (x >= 1020 && x <= 1180) active_tab = petit::ShopTab::Fashion;
                    return true;
                }
                // 货架卡片点击（实测偏移 -50px 落在卡片中心）
                if (active_tab == petit::ShopTab::Groceries && x >= 490 && x <= 660 && y >= 160 && y <= 360) {
                    active_modal_item = "色彩罐头";
                    screen = ShopScreen::ModalQty1;
                } else if (active_tab == petit::ShopTab::Garden && x >= 490 && x <= 660 && y >= 160 && y <= 360) {
                    active_modal_item = "水稻种子";
                    screen = ShopScreen::ModalQty1;
                } else if (active_tab == petit::ShopTab::Fashion && x >= 490 && x <= 660 && y >= 160 && y <= 360) {
                    active_modal_item = "盗火恐龙睡衣";
                    screen = ShopScreen::ModalQty1;
                }
            } else if (screen == ShopScreen::ModalQty1 || screen == ShopScreen::ModalMax) {
                if (x < 640 && y >= 500) {
                    // 取消按钮
                    screen = ShopScreen::List;
                } else if (x >= 640 && y >= 500) {
                    // 购买按钮
                    coin_balance = std::max(0, coin_balance - 40);
                    screen = ShopScreen::Reward;
                }
            } else if (screen == ShopScreen::Reward) {
                screen = ShopScreen::List;
            } else if (screen == ShopScreen::FarewellLine1) {
                if (std::abs(x - 640) <= 80 && std::abs(y - 580) <= 60) {
                    screen = ShopScreen::FarewellMenu;
                }
            } else if (screen == ShopScreen::FarewellMenu) {
                if (x >= 880 && x <= 1100 && y >= 340 && y <= 430) {
                    exit_clicked_goodbye = true;
                    screen = ShopScreen::FarewellClosing;
                }
            } else if (screen == ShopScreen::FarewellClosing) {
                if (std::abs(x - 640) <= 80 && std::abs(y - 580) <= 60) {
                    screen = ShopScreen::WorldHud;
                }
            }
            return true;
        }
    } touch_backend(screen, active_tab, active_modal_item, coin_balance,
                    exit_clicked_x, exit_clicked_goodbye, slider_swipes);
    petit::TouchGuard touch(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);
    FixedHudProbe hud_probe;

    FnFrameSource frames([&]() {
        hud_probe.idle = (screen == ShopScreen::WorldHud);
        if (screen == ShopScreen::ModalQty1) {
            return make_mobile_shop_modal_frame(false);
        }
        if (screen == ShopScreen::ModalMax) {
            return make_mobile_shop_modal_frame(true);
        }
        if (screen == ShopScreen::Reward) {
            return make_reward_overlay_frame();
        }
        if (screen == ShopScreen::List) {
            petit::Image img = make_blank_720(52, 58, 62);
            // 绘制活跃页签下划线（严格在 y=133..145）
            if (active_tab == petit::ShopTab::Memo) img.fill_rect_bgr({530, 133, 110, 12}, 228, 242, 250);
            if (active_tab == petit::ShopTab::Groceries) img.fill_rect_bgr({705, 133, 110, 12}, 228, 242, 250);
            if (active_tab == petit::ShopTab::Garden) img.fill_rect_bgr({873, 133, 110, 12}, 228, 242, 250);
            if (active_tab == petit::ShopTab::Fashion) img.fill_rect_bgr({1045, 133, 110, 12}, 228, 242, 250);
            // 在售卡片奶油框
            img.fill_rect_bgr({491, 161, 169, 199}, 223, 243, 253);
            // 第 2 张卡片置灰售罄框（亮度 115）
            img.fill_rect_bgr({675, 161, 169, 199}, 110, 115, 120);
            return img;
        }
        return make_blank_720(70, 80, 90);
    });

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (screen == ShopScreen::List) {
            if (roi.y <= 90 && roi.h <= 90) {
                if (roi.x < 350) return {{"格连商店", {66, 29, 109, 40}, 0.99}};
                if (roi.x >= 950) return {{std::to_string(coin_balance), {1059, 30, 61, 35}, 0.99}};
                return {
                    {"备忘所需", {537, 96, 94, 32}, 0.99},
                    {"杂货小物", {712, 96, 94, 32}, 0.99},
                    {"缤纷园艺", {880, 96, 94, 32}, 0.99},
                    {"服饰家居", {1052, 96, 94, 32}, 0.99},
                };
            }
            if (active_tab == petit::ShopTab::Groceries) {
                return {
                    {"色彩罐头", {515, 296, 120, 28}, 0.99},
                    {"灌木围栏", {699, 296, 120, 28}, 0.99}, // 视觉已售罄灰框
                };
            }
            if (active_tab == petit::ShopTab::Garden) {
                return {{"水稻种子", {515, 296, 120, 28}, 0.99}};
            }
            if (active_tab == petit::ShopTab::Fashion) {
                return {{"盗火恐龙睡衣", {515, 296, 120, 28}, 0.99}};
            }
        }
        if (screen == ShopScreen::ModalQty1 || screen == ShopScreen::ModalMax) {
            if (active_modal_item == "盗火恐龙睡衣") {
                return make_modal_ocr_hits("盗火恐龙睡衣", "17,500", "购买数量：1");
            }
            if (active_modal_item == "水稻种子") {
                return make_modal_ocr_hits("水稻种子", "40", "购买数量：20");
            }
            return make_modal_ocr_hits("色彩罐头", "100", "购买数量：5");
        }
        if (screen == ShopScreen::Reward) {
            return {{"获得物品", {580, 120, 120, 32}, 0.99}};
        }
        if (screen == ShopScreen::FarewellMenu) {
            return {{"下次再来……", {898, 359, 182, 55}, 0.99}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud_probe;

    const auto cfg = petit::ShopBulkBuyConfig::from_json(
        R"({"items_list":"groceries:色彩罐头,groceries:灌木围栏,garden:水稻种子,fashion:盗火恐龙睡衣","max_batch":true,"loops":1,"auto_close":true})");
    const auto res = petit::run_shop_bulk_buy(ctx, cfg);

    EXPECT_EQ(res.stop_reason, std::string(""));
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.total_deals, 2);
    EXPECT_EQ(res.item_deals.at("色彩罐头"), 1);
    EXPECT_EQ(res.item_deals.at("水稻种子"), 1);
    EXPECT_EQ(res.item_deals.at("灌木围栏"), 0);
    EXPECT_EQ(res.item_deals.at("盗火恐龙睡衣"), 0);
    EXPECT_EQ(res.skipped_sold_out.size(), std::size_t{1});
    EXPECT_EQ(res.skipped_sold_out[0], std::string("灌木围栏"));
    EXPECT_EQ(res.skipped_insufficient.size(), std::size_t{1});
    EXPECT_EQ(res.skipped_insufficient[0], std::string("盗火恐龙睡衣"));
    EXPECT_EQ(slider_swipes, 2);
    EXPECT_TRUE(exit_clicked_x);
    EXPECT_TRUE(exit_clicked_goodbye);
    EXPECT_TRUE(res.exited_shop);
    EXPECT_EQ(res.exit_steps, 4);
}

PETIT_TEST(exploration_assist_enable_crafting_wires_menu_gated_craft) {
    const auto cfg = petit::ExplorationAssistConfig::from_json(
        R"({"enable_rhythm":false,"enable_dialogue":false,"enable_auto_eat":false,"enable_auto_reel":false,"enable_pickup":false,"enable_auto_jump":false,"enable_tongs":false,"enable_bug_catch":false,"enable_cooking":false,"enable_crafting":true})");
    EXPECT_TRUE(cfg.enable_crafting);

    const auto resolver = repo_resolver();
    const auto img_confirm = petit::load_png_file(*resolver.resolve_image("exploration/craft_confirm_btn.png")).value;
    const auto img_skip = petit::load_png_file(*resolver.resolve_image("exploration/cook_skip_icon.png")).value;
    const auto img_title = petit::load_png_file(*resolver.resolve_image("exploration/craft_done_title.png")).value;
    const auto img_cont = petit::load_png_file(*resolver.resolve_image("exploration/craft_continue_btn.png")).value;

    int step_idx = 0;
    FnFrameSource frames([&]() {
        const int idx = step_idx++;
        if (idx == 0) {
            petit::Image f = make_blank_720();
            blit_image(f, img_confirm, 950, 631);
            return f;
        }
        if (idx == 1) {
            petit::Image f = make_blank_720(70, 90, 100);
            blit_image(f, img_skip, 1222, 36);
            return f;
        }
        if (idx >= 2 && idx <= 5) {
            petit::Image f = make_blank_720();
            blit_image(f, img_title, 142, 110);
            blit_image(f, img_cont, 742, 605);
            return f;
        }
        return make_blank_720();
    });

    RecordingTouch touch_backend;
    petit::TouchGuard touch(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    SimClock clock;
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.load_from_resolver(resolver);

    petit::ExplorationAssistConfig run_cfg = cfg;
    run_cfg.max_ticks = 8;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.resolver = &resolver;
    ctx.vision = &vb;

    const auto res = petit::run_exploration_assist(ctx, run_cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.craft_actions >= 2); // 跳过动画 + 继续制作
}

PETIT_TEST(shop_sanitize_utf8_40_codepoints_preserves_chinese_and_boundary) {
    // 40 个完整汉字（120 UTF-8 字节）必须完整保留，不可在 96 字节处截断。
    std::string cn40;
    for (int i = 0; i < 40; ++i) {
        cn40 += "花";
    }
    EXPECT_EQ(cn40.size(), std::size_t{120});
    const auto parsed40 = petit::ShopBulkBuyConfig::parse_items_spec("groceries:" + cn40);
    EXPECT_EQ(parsed40.size(), std::size_t{1});
    EXPECT_EQ(parsed40[0].name, cn40);
    EXPECT_EQ(parsed40[0].name.size(), std::size_t{120});

    // 45 个汉字截断至精确 40 个合法 UTF-8 码点（120 字节），零半截多字节残留。
    std::string cn45 = cn40 + "种子草木石";
    const auto parsed45 = petit::ShopBulkBuyConfig::parse_items_spec("garden:" + cn45);
    EXPECT_EQ(parsed45.size(), std::size_t{1});
    EXPECT_EQ(parsed45[0].name, cn40);
    EXPECT_EQ(parsed45[0].name.size(), std::size_t{120});

    // 校验所有输出字节均为合法完整 UTF-8 码点且清理非法符号（与 Kotlin 端一致）。
    const auto parsed_dirty = petit::ShopBulkBuyConfig::parse_items_spec("fashion:<蓝色>{拼花}[瓷]`浴缸`");
    EXPECT_EQ(parsed_dirty.size(), std::size_t{1});
    EXPECT_EQ(parsed_dirty[0].name, std::string("蓝色拼花瓷浴缸"));
}

PETIT_TEST(shop_modal_merged_total_cost_and_single_unit_cap_purchase) {
    petit::CoordMapper mapper(1280, 720);

    // 1) PP-OCR 将「合计：100」合并为单框（含宽合框与偏左窄合框）时仍须正确解析 total_cost 并校验余额。
    const petit::Image modal_max = make_mobile_shop_modal_frame(/*slider_max=*/true);
    const auto modal = petit::ShopVision::detect_purchase_modal(modal_max.view(), mapper);
    EXPECT_TRUE(modal.has_value());

    const std::vector<petit::OcrHit> merged_wide_hits = {
        {"购买物品", {592, 144, 95, 29}, 0.99},
        {"色彩罐头", {568, 208, 108, 34}, 0.99},
        {"购买数量：5", {709, 357, 118, 24}, 0.99},
        {"合计：100", {592, 450, 341, 34}, 0.99},
        {"取消", {500, 526, 60, 34}, 1.0},
        {"购买", {758, 527, 60, 33}, 1.0},
    };
    const auto v_insuff = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, merged_wide_hits, "色彩罐头", 50);
    EXPECT_TRUE(v_insuff.status == petit::ShopModalCheckStatus::InsufficientCoins);
    EXPECT_TRUE(v_insuff.total_cost.has_value() && *v_insuff.total_cost == 100);

    const std::vector<petit::OcrHit> merged_left_hits = {
        {"购买物品", {592, 144, 95, 29}, 0.99},
        {"色彩罐头", {568, 208, 108, 34}, 0.99},
        {"购买数量：5", {709, 357, 118, 24}, 0.99},
        {"合计：100", {592, 450, 140, 34}, 0.99},
        {"取消", {500, 526, 60, 34}, 1.0},
        {"购买", {758, 527, 60, 33}, 1.0},
    };
    const auto v_ok = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, merged_left_hits, "色彩罐头", 532);
    EXPECT_TRUE(v_ok.status == petit::ShopModalCheckStatus::Valid);
    EXPECT_TRUE(v_ok.total_cost.has_value() && *v_ok.total_cost == 100);

    // 2) 单件限购弹窗（滑块未黄填但 [+] 已置灰禁用）：is_plus_button_disabled=true、is_slider_at_max=false，
    //    在 max_batch=true 下应免拖动直接完成购买而非误取消跳过。
    petit::Image single_cap_modal = make_mobile_shop_modal_frame(/*slider_max=*/false);
    single_cap_modal.fill_rect_bgr({873, 383, 41, 42}, 150, 152, 155); // [+] 置灰禁用
    EXPECT_FALSE(petit::ShopVision::is_slider_at_max(single_cap_modal.view(), *modal));
    EXPECT_TRUE(petit::ShopVision::is_plus_button_disabled(single_cap_modal.view(), *modal));

    enum class SingleScreen { List, ModalCap1, Reward };
    SingleScreen screen = SingleScreen::List;
    int swipes = 0;
    int cancels = 0;

    class SingleCapTouch final : public petit::ITouchBackend {
    public:
        SingleScreen& screen;
        int& swipes;
        int& cancels;
        SingleCapTouch(SingleScreen& s, int& sw, int& c) : screen(s), swipes(sw), cancels(c) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override {
            ++swipes;
            return true;
        }
        bool click(int x, int y, int, int) override {
            if (screen == SingleScreen::List && x >= 490 && x <= 660 && y >= 160 && y <= 360) {
                screen = SingleScreen::ModalCap1;
            } else if (screen == SingleScreen::ModalCap1) {
                if (x < 640 && y >= 500) {
                    ++cancels;
                    screen = SingleScreen::List;
                } else if (x >= 640 && y >= 500) {
                    screen = SingleScreen::Reward;
                }
            } else if (screen == SingleScreen::Reward) {
                screen = SingleScreen::List;
            }
            return true;
        }
    } touch_backend(screen, swipes, cancels);

    petit::TouchGuard touch(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    SimClock clock;
    FixedHudProbe hud_probe;

    FnFrameSource frames([&]() {
        if (screen == SingleScreen::ModalCap1) return single_cap_modal.clone();
        if (screen == SingleScreen::Reward) return make_reward_overlay_frame();
        petit::Image img = make_blank_720(52, 58, 62);
        img.fill_rect_bgr({1045, 133, 110, 12}, 228, 242, 250); // 服饰家居选中
        img.fill_rect_bgr({491, 161, 169, 199}, 223, 243, 253);
        return img;
    });

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (screen == SingleScreen::List) {
            if (roi.y <= 90 && roi.h <= 90) {
                if (roi.x < 350) return {{"格连商店", {66, 29, 109, 40}, 0.99}};
                if (roi.x >= 950) return {{"500", {1059, 30, 61, 35}, 0.99}};
                return {
                    {"备忘所需", {537, 96, 94, 32}, 0.99},
                    {"杂货小物", {712, 96, 94, 32}, 0.99},
                    {"缤纷园艺", {880, 96, 94, 32}, 0.99},
                    {"服饰家居", {1052, 96, 94, 32}, 0.99},
                };
            }
            return {{"蓝色拼花瓷浴缸", {515, 296, 120, 28}, 0.99}};
        }
        if (screen == SingleScreen::ModalCap1) {
            return {
                {"购买物品", {592, 144, 95, 29}, 0.99},
                {"蓝色拼花瓷浴缸", {568, 208, 138, 34}, 0.99},
                {"购买数量：1", {709, 357, 118, 24}, 0.99},
                {"合计：120", {592, 450, 341, 34}, 0.99},
                {"取消", {500, 526, 60, 34}, 1.0},
                {"购买", {758, 527, 60, 33}, 1.0},
            };
        }
        return {{"获得物品", {580, 120, 120, 32}, 0.99}};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud_probe;

    const auto cfg = petit::ShopBulkBuyConfig::from_json(
        R"({"items_list":"fashion:蓝色拼花瓷浴缸","max_batch":true,"loops":1,"auto_close":false})");
    const auto res = petit::run_shop_bulk_buy(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.total_deals, 1);
    EXPECT_EQ(res.item_deals.at("蓝色拼花瓷浴缸"), 1);
    EXPECT_EQ(swipes, 0);
    EXPECT_EQ(cancels, 0);
}

PETIT_TEST(exploration_assist_craft_and_cook_no_double_click_and_dialogue_guard) {
    const auto resolver = repo_resolver();
    const auto img_confirm = petit::load_png_file(*resolver.resolve_image("exploration/craft_confirm_btn.png")).value;
    const auto img_skip = petit::load_png_file(*resolver.resolve_image("exploration/cook_skip_icon.png")).value;
    const auto img_title = petit::load_png_file(*resolver.resolve_image("exploration/craft_done_title.png")).value;
    const auto img_cont = petit::load_png_file(*resolver.resolve_image("exploration/craft_continue_btn.png")).value;

    petit::VisionBundle vb;
    vb.load_from_resolver(resolver);
    petit::CoordMapper mapper(1280, 720);

    // 1) 同时开启 enable_cooking=true 与 enable_crafting=true：
    //    共享 cook_skip_icon.png 帧及冷却期内必须严格仅点击右上角跳过 1 次，且 cook_actions == 0。
    {
        auto cfg = petit::ExplorationAssistConfig::from_json(
            R"({"enable_rhythm":false,"enable_dialogue":false,"enable_auto_eat":false,"enable_auto_reel":false,"enable_pickup":false,"enable_auto_jump":false,"enable_tongs":false,"enable_bug_catch":false,"enable_cooking":true,"enable_crafting":true})");
        cfg.max_ticks = 7;

        int step_idx = 0;
        FnFrameSource frames([&]() {
            const int idx = step_idx++;
            if (idx == 0) {
                petit::Image f = make_blank_720();
                blit_image(f, img_confirm, 950, 631);
                return f;
            }
            if (idx == 1 || idx == 2) {
                // 连续两帧展示同一跳过图标（第二帧位于 crafting 0.65s 冷却窗口内），验证 cooking 绝不抢点。
                petit::Image f = make_blank_720(70, 90, 100);
                blit_image(f, img_skip, 1222, 36);
                return f;
            }
            if (idx >= 3 && idx <= 5) {
                petit::Image f = make_blank_720();
                blit_image(f, img_title, 142, 110);
                blit_image(f, img_cont, 742, 605);
                return f;
            }
            return make_blank_720();
        });

        RecordingTouch touch_backend;
        petit::TouchGuard touch(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimClock clock;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        ctx.vision = &vb;

        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.cook_actions, 0);
        EXPECT_TRUE(res.craft_actions >= 2);
        int skip_clicks = 0;
        for (const auto& ev : touch_backend.events) {
            if (ev.op == "click" && ev.x1 >= 1180 && ev.y1 <= 85) {
                ++skip_clicks;
            }
        }
        EXPECT_EQ(skip_clicks, 1);
    }

    // 2) enable_dialogue=false 且画面弹出底部奶油对话气泡时：手工制作跳过必须安全暂停，零误点。
    {
        auto cfg = petit::ExplorationAssistConfig::from_json(
            R"({"enable_rhythm":false,"enable_dialogue":false,"enable_auto_eat":false,"enable_auto_reel":false,"enable_pickup":false,"enable_auto_jump":false,"enable_tongs":false,"enable_bug_catch":false,"enable_cooking":false,"enable_crafting":true})");
        cfg.max_ticks = 4;

        const petit::Rect bubble_roi = mapper.bottom_anchored_roi("bubble_interior", 0).clamped(1280, 720);
        int step_idx = 0;
        FnFrameSource frames([&]() {
            const int idx = step_idx++;
            if (idx == 0) {
                petit::Image f = make_blank_720();
                blit_image(f, img_confirm, 950, 631);
                return f;
            }
            petit::Image f = make_blank_720(70, 90, 100);
            blit_image(f, img_skip, 1222, 36);
            // 绘制实机暖奶油对话气泡 + 深色字条，触发 DialogueDetector::has_cream_bubble_body == true
            f.fill_rect_bgr(bubble_roi, 212, 234, 236);
            f.fill_rect_bgr({bubble_roi.x + 20, bubble_roi.y + 10, std::max(40, bubble_roi.w / 3),
                             std::max(10, bubble_roi.h / 4)},
                            45, 50, 55);
            return f;
        });

        RecordingTouch touch_backend;
        petit::TouchGuard touch(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimClock clock;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.resolver = &resolver;
        ctx.vision = &vb;

        const auto res = petit::run_exploration_assist(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.craft_actions, 0);
        EXPECT_TRUE(touch_backend.events.empty());
    }
}

// N-68：商店确认弹窗必须执行精确目录项匹配，禁止编辑距离 1 近似词或子串误买错误商品。
PETIT_TEST(N68ShopPurchaseModalRequiresExactCatalogItemMatch) {
    // 1. 精确目录匹配函数：允许繁简折叠与英文基础别名，拒绝 1 字近似商品与前后缀子串。
    EXPECT_TRUE(petit::shop_item_name_exact_matches("黄雏菊种子", "黄雏菊种子"));
    EXPECT_TRUE(petit::shop_item_name_exact_matches("黃雏菊种子", "黄雏菊种子"));
    EXPECT_TRUE(petit::shop_item_name_exact_matches("meat", "肉"));
    EXPECT_FALSE(petit::shop_item_name_exact_matches("红雏菊种子", "黄雏菊种子"));
    EXPECT_FALSE(petit::shop_item_name_exact_matches("蓝色拼花资浴缸", "蓝色拼花瓷浴缸"));
    EXPECT_FALSE(petit::shop_item_name_exact_matches("高级黄雏菊种子", "黄雏菊种子"));
    EXPECT_FALSE(petit::shop_item_name_exact_matches("红烧肉", "肉"));

    // 2. validate_modal_ocr 校验闸门：同长 1 字差商品与子串商品均必须拒收为 ItemNameMismatch。
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal_max = make_mobile_shop_modal_frame(/*slider_max=*/true);
    const auto modal = petit::ShopVision::detect_purchase_modal(modal_max.view(), mapper);
    EXPECT_TRUE(modal.has_value());

    const auto exact_hits = make_modal_ocr_hits("黃雏菊种子", "100");
    const auto v_exact = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, exact_hits, "黄雏菊种子", 999);
    EXPECT_TRUE(v_exact.status == petit::ShopModalCheckStatus::Valid);

    const auto near_hits = make_modal_ocr_hits("红雏菊种子", "100");
    const auto v_near = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, near_hits, "黄雏菊种子", 999);
    EXPECT_TRUE(v_near.status == petit::ShopModalCheckStatus::ItemNameMismatch);

    const auto substr_hits = make_modal_ocr_hits("特级色彩罐头", "100");
    const auto v_substr = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, substr_hits, "色彩罐头", 999);
    EXPECT_TRUE(v_substr.status == petit::ShopModalCheckStatus::ItemNameMismatch);
}

// #932：商店自动寻路对话分类、3D大世界HUD优先拦截与配置解析
PETIT_TEST(PR932ShopAutoNavigateDialogueChoiceAndHudGuard) {
    // Forbidden 优先级高于 Shop / Submenu
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("我想卖东西") == petit::ShopDialogueChoiceKind::Forbidden);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("下次再来……") == petit::ShopDialogueChoiceKind::Forbidden);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("今天菜价怎么样") == petit::ShopDialogueChoiceKind::Forbidden);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("购买礼包") == petit::ShopDialogueChoiceKind::Forbidden);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("服装商城") == petit::ShopDialogueChoiceKind::Forbidden);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("我想买东西") == petit::ShopDialogueChoiceKind::Shop);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("逛逛商店") == petit::ShopDialogueChoiceKind::Shop);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("找你有点事") == petit::ShopDialogueChoiceKind::Submenu);
    EXPECT_TRUE(petit::classify_shop_dialogue_choice("随便看看") == petit::ShopDialogueChoiceKind::Other);

    EXPECT_TRUE(petit::is_shop_overworld_hud_text("活动中心"));
    EXPECT_TRUE(petit::is_shop_overworld_hud_text("络米足迹"));
    EXPECT_TRUE(petit::is_shop_overworld_hud_text("背包"));
    EXPECT_FALSE(petit::is_shop_overworld_hud_text("杂货小物"));

    const auto cfg = petit::ShopBulkBuyConfig::from_json(R"({"auto_navigate":true,"shop_npc_name":"格连"})");
    EXPECT_TRUE(cfg.auto_navigate);
    EXPECT_EQ(cfg.shop_npc_name, std::string("格连"));
}

// #1095：弹窗持有量严格提取、局部卡片像素差与静默漏结算只读核对
PETIT_TEST(PR1095OwnedStockExtractAndCardCropMad) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal_max = make_mobile_shop_modal_frame(/*slider_max=*/true);
    const auto modal = petit::ShopVision::detect_purchase_modal(modal_max.view(), mapper);
    EXPECT_TRUE(modal.has_value());

    // 1. 合法单一命中：相对位置 rx∈[0.43,0.61], ry∈[0.145,0.228], score>=0.90, [0-9]{1,7}
    const int cx = modal->full_bbox.x + static_cast<int>(std::lround(modal->full_bbox.w * 0.52));
    const int cy = modal->full_bbox.y + static_cast<int>(std::lround(modal->full_bbox.h * 0.185));
    std::vector<petit::OcrHit> hits = {
        {"128", {cx - 20, cy - 10, 40, 20}, 0.96},
    };
    const auto s_ok = petit::ShopVision::extract_modal_owned_stock(hits, *modal);
    EXPECT_TRUE(s_ok.has_value());
    EXPECT_EQ(*s_ok, 128);

    // 2. 低置信度 (<0.90) 拒收
    hits[0].score = 0.85;
    EXPECT_FALSE(petit::ShopVision::extract_modal_owned_stock(hits, *modal).has_value());

    // 3. 多重命中 fail-closed
    hits[0].score = 0.98;
    hits.push_back({"256", {cx - 10, cy - 10, 40, 20}, 0.97});
    EXPECT_FALSE(petit::ShopVision::extract_modal_owned_stock(hits, *modal).has_value());

    // 4. 局部卡片像素差：同帧 <2.0，改色帧 >=2.0
    petit::Image altered = modal_max.clone();
    const petit::Rect card_roi{500, 200, 80, 80};
    EXPECT_TRUE(petit::ShopVision::compute_card_crop_mean_abs_diff(modal_max.view(), altered.view(), card_roi) < 0.01);
    altered.fill_rect_bgr(card_roi, 10, 20, 30);
    EXPECT_TRUE(petit::ShopVision::compute_card_crop_mean_abs_diff(modal_max.view(), altered.view(), card_roi) >= 2.0);
}

// Wave P1 交接项：验证 L3 normalize_shop_text 复用 L1 zh_text 繁简与繁中作物别名归一
PETIT_TEST(WaveP1ZhTextNormalizeShopTextHandoff) {
    EXPECT_EQ(petit::normalize_shop_text("馬鈴薯種子"), std::string("土豆种子"));
    EXPECT_EQ(petit::normalize_shop_text("鳳梨種子"), std::string("菠萝种子"));
    EXPECT_EQ(petit::normalize_shop_text("高麗菜種子"), std::string("卷心菜种子"));
    EXPECT_EQ(petit::normalize_shop_text("繽紛園藝"), std::string("缤纷园艺"));
}

// Wave D2 盲审 P2 回归：等亮度色差（ΔB=+20, ΔR=-8，Rec.601 亮度差 <1.0）必须被 3 通道 BGR MAD 识别，严禁误命中 ShopCardCache
PETIT_TEST(WaveD2IsoluminantCardShiftRejectsShopCardCache) {
    const petit::Rect card_roi{500, 200, 80, 80};
    petit::Image frame_a(1280, 720, 3);
    frame_a.fill_bgr(100, 120, 140);
    petit::Image frame_b = frame_a.clone();
    // ΔB=+20, ΔG=0, ΔR=-8 -> Rec.601 亮度差 = |0.114*20 - 0.299*8| = 0.112 < 1.0，但 3 通道 BGR MAD = (20+0+8)/3 ≈ 9.33 > 2.0
    frame_b.fill_rect_bgr(card_roi, 120, 120, 132);

    const double gray_mad = petit::common::mean_absdiff_roi_gray(frame_a.view(), frame_b.view(), card_roi);
    EXPECT_TRUE(gray_mad < 1.0);

    const double bgr_mad = petit::ShopVision::compute_card_crop_mean_abs_diff(
        frame_a.view(), frame_b.view(), card_roi);
    EXPECT_TRUE(bgr_mad > 2.0);
    EXPECT_TRUE(std::abs(bgr_mad - (28.0 / 3.0)) < 1e-6);

    petit::ShopCardHit hit{};
    hit.click_pt = {540, 240};
    hit.estimated_card_box = card_roi;
    petit::detail::shop::ShopCardCache cache{};
    cache.store("土豆种子", hit, frame_a, 10.0);
    EXPECT_FALSE(cache.take("土豆种子", frame_b.view(), 10.1).has_value());

    // 对照：未变色同帧在有效时间窗内仍正常命中单次缓存
    cache.store("土豆种子", hit, frame_a, 10.2);
    EXPECT_TRUE(cache.take("土豆种子", frame_a.view(), 10.3).has_value());
}

// Wave D3 盲审 P1 回归：exit_shop_safely 推进退店对白时遇取消信号、选项拦截、三圆点等待或禁词阻断，绝不盲点 (640, 580)
PETIT_TEST(WaveD3ShopExitDialogueGuardNoBlindClick) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Point adv_pt = petit::ShopVision::dialogue_advance_point(mapper);
    const petit::Point cont_pt = mapper.point("dialogue_continue");

    auto make_cream_bubble_frame = [&]() {
        petit::Image img = make_blank_720(62, 118, 66);
        const petit::Rect bi = mapper.bottom_anchored_roi("bubble_interior");
        img.fill_rect_bgr(bi, 212, 234, 236);
        img.fill_rect_bgr({bi.x + 16, bi.y + 16, std::min(bi.w - 32, 180), 12}, 52, 52, 52);
        return img;
    };
    auto count_adv_clicks = [&](const std::vector<TouchEvent>& evs) {
        int n = 0;
        for (const auto& e : evs) {
            if (e.op != "click") continue;
            const bool near_adv = std::abs(e.x1 - adv_pt.x) <= 20 && std::abs(e.y1 - adv_pt.y) <= 20;
            const bool near_cont = std::abs(e.x1 - cont_pt.x) <= 20 && std::abs(e.y1 - cont_pt.y) <= 20;
            if (near_adv || near_cont) ++n;
        }
        return n;
    };

    // 1. 选项胶囊拦截态（PausedOnChoice）：奶油气泡 + 炭黑选项胶囊 -> 严禁兜底盲点对白推进点。
    {
        petit::Image choice_frame = make_cream_bubble_frame();
        choice_frame.fill_rect_bgr({820, 220, 180, 42}, 46, 50, 56);
        choice_frame.fill_rect_bgr({840, 232, 90, 14}, 240, 244, 248);
        EXPECT_TRUE(petit::DialogueDetector::has_cream_bubble_body(choice_frame.view(), mapper));
        EXPECT_EQ(petit::DialogueDetector::find_choice_pills(choice_frame.view(), mapper).size(), std::size_t{1});

        RecordingTouch tb;
        petit::TouchGuard touch(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimClock clock;
        FixedHudProbe hud;
        FnFrameSource frames([&]() { return choice_frame; });
        FnOcrProvider ocr([&](const petit::Rect&) { return std::vector<petit::OcrHit>{}; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const auto ex = petit::exit_shop_safely(ctx);
        EXPECT_FALSE(ex.exited);
        EXPECT_EQ(count_adv_clicks(tb.events), 0);
    }

    // 2. 三圆点等待态（WaitingDots）：奶油气泡 + 三圆点等待动画 -> 严禁兜底盲点对白推进点。
    {
        petit::Image dots_frame = make_cream_bubble_frame();
        dots_frame.fill_rect_bgr({608, 662, 68, 28}, 212, 234, 236);
        dots_frame.fill_rect_bgr({614, 672, 10, 10}, 60, 70, 85);
        dots_frame.fill_rect_bgr({634, 672, 10, 10}, 60, 70, 85);
        dots_frame.fill_rect_bgr({654, 672, 10, 10}, 60, 70, 85);
        petit::DialogueDetector dd;
        EXPECT_TRUE(dd.has_waiting_dots(dots_frame.view(), mapper));

        RecordingTouch tb;
        petit::TouchGuard touch(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimClock clock;
        FixedHudProbe hud;
        FnFrameSource frames([&]() { return dots_frame; });
        FnOcrProvider ocr([&](const petit::Rect&) { return std::vector<petit::OcrHit>{}; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.dialogue = &dd;

        const auto ex = petit::exit_shop_safely(ctx);
        EXPECT_FALSE(ex.exited);
        EXPECT_EQ(count_adv_clicks(tb.events), 0);
    }

    // 3. 停止信号在 Step 2 抓帧后触发 -> 立即以 stopped 退出，零对白推进盲点。
    {
        RecordingTouch tb;
        petit::TouchGuard touch(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimClock clock;
        FixedHudProbe hud;
        int captures = 0;
        bool stop_now = false;
        FnFrameSource frames([&]() {
            if (++captures >= 2) stop_now = true;
            return make_blank_720(70, 80, 90);
        });
        FnOcrProvider ocr([&](const petit::Rect&) { return std::vector<petit::OcrHit>{}; });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return stop_now; };

        const auto ex = petit::exit_shop_safely(ctx);
        EXPECT_FALSE(ex.exited);
        EXPECT_EQ(ex.stop_reason, std::string("stopped"));
        EXPECT_EQ(count_adv_clicks(tb.events), 0);
    }

    // 4. 奶油气泡命中付费禁词 -> 立即 forbid_blocked 中止，零对白推进盲点。
    {
        petit::Image forbid_frame = make_cream_bubble_frame();
        RecordingTouch tb;
        petit::TouchGuard touch(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimClock clock;
        FixedHudProbe hud;
        FnFrameSource frames([&]() { return forbid_frame; });
        FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y >= 400) {
                return {{"前往充值解锁", {500, 560, 180, 32}, 0.99}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const auto ex = petit::exit_shop_safely(ctx);
        EXPECT_FALSE(ex.exited);
        EXPECT_EQ(ex.stop_reason, std::string("forbid_blocked"));
        EXPECT_EQ(count_adv_clicks(tb.events), 0);
    }
}

// 包 5 审计回归：杂货别名映射、付费禁词优先于缺币、OCR 置信度守卫及滑块拉满/购后弹窗立即 fatal_abort。
PETIT_TEST(p1_shop_aliases_forbidden_priority_and_fatal_abort) {
    // 1. 「肉类」->「肉」、「鸡蛋」->「蛋」双向规范化别名，同时保持短词防误匹配红线。
    EXPECT_TRUE(petit::shop_item_name_matches("肉", "肉类"));
    EXPECT_TRUE(petit::shop_item_name_matches("肉类", "肉"));
    EXPECT_TRUE(petit::shop_item_name_exact_matches("肉", "肉类"));
    EXPECT_TRUE(petit::shop_item_name_matches("蛋", "鸡蛋"));
    EXPECT_TRUE(petit::shop_item_name_matches("鸡蛋", "蛋"));
    EXPECT_TRUE(petit::shop_item_name_exact_matches("蛋", "鸡蛋"));
    EXPECT_FALSE(petit::shop_item_name_matches("肉松", "肉类"));
    EXPECT_FALSE(petit::shop_item_name_matches("蛋挞", "鸡蛋"));

    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal_max = make_mobile_shop_modal_frame(/*slider_max=*/true);
    const auto modal = petit::ShopVision::detect_purchase_modal(modal_max.view(), mapper);
    EXPECT_TRUE(modal.has_value());

    // 2. 全扫描禁词优先：「余额不足，是否前往充值」及先缺币后充值多条命中均必返 ForbiddenPopup。
    {
        std::vector<petit::OcrHit> combined_single = {
            {"余额不足，是否前往充值", {480, 260, 280, 32}, 0.96},
            {"取消", {500, 526, 60, 34}, 0.99},
            {"确定", {758, 527, 60, 33}, 0.99},
        };
        const auto v1 = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, combined_single, "肉", 10);
        EXPECT_EQ(v1.status, petit::ShopModalCheckStatus::ForbiddenPopup);

        std::vector<petit::OcrHit> multi_hits = {
            {"金币不足", {520, 220, 120, 30}, 0.98},
            {"是否前往充值星钻", {480, 280, 220, 30}, 0.95},
        };
        const auto v2 = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, multi_hits, "肉", 10);
        EXPECT_EQ(v2.status, petit::ShopModalCheckStatus::ForbiddenPopup);

        // 低置信度正向命中不得伪造 Valid；非法 NaN 分数被安全忽略。
        auto low_conf = make_modal_ocr_hits("肉", "100");
        low_conf[0].score = 0.25; // header 低于最低置信度 0.50
        const auto v3 = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, low_conf, "肉", 999);
        EXPECT_EQ(v3.status, petit::ShopModalCheckStatus::HeaderMismatch);

        auto nan_conf = make_modal_ocr_hits("肉", "100");
        nan_conf[1].score = std::numeric_limits<double>::quiet_NaN();
        const auto v4 = petit::ShopVision::validate_modal_ocr(modal_max.view(), *modal, nan_conf, "肉", 999);
        EXPECT_EQ(v4.status, petit::ShopModalCheckStatus::ItemNameMismatch);
    }

    // 3. 滑块拉满后复核与购后弹窗检出 ForbiddenPopup 均必须立即 fatal_abort 终止整个采购流程（绝不续买下一商品）。
    auto run_forbidden_scenario = [&](bool trigger_on_post_slider) {
        enum class Phase { ShopList, ModalQty1, ModalPostSlider, PostBuyForbidden };
        Phase phase = Phase::ShopList;
        int second_item_clicks = 0;

        petit::Image shop_list = make_blank_720(52, 58, 62);
        shop_list.fill_rect_bgr({700, 133, 118, 12}, 228, 242, 250); // 杂货小物激活下划线
        shop_list.fill_rect_bgr({500, 180, 160, 180}, 223, 243, 253);
        shop_list.fill_rect_bgr({690, 180, 160, 180}, 223, 243, 253);
        const petit::Image modal_qty1 = make_mobile_shop_modal_frame(/*slider_max=*/false);
        const petit::Image modal_full = make_mobile_shop_modal_frame(/*slider_max=*/true);

        class ScenarioTouch final : public petit::ITouchBackend {
        public:
            Phase& phase;
            bool trigger_on_post_slider;
            int& second_item_clicks;
            ScenarioTouch(Phase& p, bool post_s, int& sec)
                : phase(p), trigger_on_post_slider(post_s), second_item_clicks(sec) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int x1, int y1, int x2, int y2, int, int, int) override {
                if (phase == Phase::ModalQty1 && x2 > x1 + 80 && std::abs(y1 - y2) <= 20) {
                    phase = Phase::ModalPostSlider;
                }
                return true;
            }
            bool click(int x, int y, int, int) override {
                if (phase == Phase::ShopList) {
                    if (x >= 500 && x <= 660 && y >= 180 && y <= 360) {
                        phase = Phase::ModalQty1;
                    } else if (x >= 690 && x <= 850 && y >= 180 && y <= 360) {
                        ++second_item_clicks;
                    }
                } else if (phase == Phase::ModalPostSlider) {
                    if (!trigger_on_post_slider && x >= 648 && x <= 890 && y >= 514 && y <= 572) {
                        phase = Phase::PostBuyForbidden;
                    } else if (x >= 390 && x <= 632 && y >= 514 && y <= 572) {
                        phase = Phase::ShopList;
                    }
                } else if (phase == Phase::PostBuyForbidden) {
                    if (x >= 390 && x <= 632 && y >= 514 && y <= 572) {
                        phase = Phase::ShopList;
                    }
                }
                return true;
            }
        } touch_be(phase, trigger_on_post_slider, second_item_clicks);

        petit::TouchGuard touch(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimClock clock;
        FixedHudProbe hud;
        FnFrameSource frames([&]() -> petit::Image {
            if (phase == Phase::ShopList) return shop_list.clone();
            if (phase == Phase::ModalQty1) return modal_qty1.clone();
            return modal_full.clone();
        });
        FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (phase == Phase::ShopList) {
                if (roi.y <= 90 && roi.h <= 90) {
                    if (roi.x < 350) return {{"格连商店", {66, 29, 109, 40}, 0.99}};
                    if (roi.x >= 950) return {{"5000", {1030, 24, 90, 32}, 0.99}};
                    return {{"杂货小物", {712, 96, 94, 32}, 0.99}};
                }
                return {
                    {"肉", {560, 310, 40, 28}, 0.99},
                    {"蛋", {750, 310, 40, 28}, 0.99},
                };
            }
            if (phase == Phase::ModalQty1) {
                return make_modal_ocr_hits("肉", "20", "购买数量：1");
            }
            if (phase == Phase::ModalPostSlider) {
                if (trigger_on_post_slider) {
                    auto hits = make_modal_ocr_hits("肉", "200", "购买数量：10");
                    hits.push_back({"余额不足，是否前往充值", {460, 270, 280, 32}, 0.97});
                    return hits;
                }
                return make_modal_ocr_hits("肉", "200", "购买数量：10");
            }
            // PostBuyForbidden：点击购买后弹出含充值禁词的提示框
            return {
                {"余额不足，是否前往充值", {460, 270, 280, 32}, 0.98},
                {"取消", {500, 526, 60, 34}, 0.99},
                {"前往充值", {730, 527, 110, 33}, 0.99},
            };
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        petit::ShopBulkBuyConfig cfg{};
        cfg.items = {{"肉", petit::ShopTab::Groceries}, {"蛋", petit::ShopTab::Groceries}};
        cfg.max_batch = true;
        cfg.loops = 2;
        cfg.auto_close = false;
        cfg.auto_navigate = false;

        const auto res = petit::run_shop_bulk_buy(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("forbidden_modal"));
        EXPECT_EQ(res.total_deals, 0);
        EXPECT_EQ(second_item_clicks, 0); // 触发 fatal_abort 后严禁继续采购后续商品
    };

    run_forbidden_scenario(/*trigger_on_post_slider=*/true);
    run_forbidden_scenario(/*trigger_on_post_slider=*/false);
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
    std::cout << "[test_p1_shop_craft] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
