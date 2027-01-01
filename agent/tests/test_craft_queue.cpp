#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/craft_queue.hpp"
#include "petit/json_lite.hpp"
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
    std::function<void(const TouchEvent&)> on_event;

    bool touch_down(int, int x, int y, int) override { record({"down", x, y, 0, 0}); return true; }
    bool touch_move(int, int x, int y, int) override { record({"move", x, y, 0, 0}); return true; }
    bool touch_up(int) override { record({"up", 0, 0, 0, 0}); return true; }
    bool click(int x, int y, int, int) override { record({"click", x, y, 0, 0}); return true; }
    bool swipe(int x1, int y1, int x2, int y2, int, int, int) override { record({"swipe", x1, y1, x2, y2}); return true; }

    int count_op(const std::string& op) const {
        return static_cast<int>(std::count_if(events.begin(), events.end(),
                                              [&](const TouchEvent& e) { return e.op == op; }));
    }

private:
    void record(TouchEvent ev) {
        events.push_back(ev);
        if (on_event) on_event(ev);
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
    using Fn = std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&, const petit::OcrOptions&)>;
    explicit FnOcrProvider(Fn fn) : fn_(std::move(fn)) {}

    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return recognize(frame, roi, petit::OcrOptions{});
    }
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame,
                                         const petit::Rect& roi,
                                         const petit::OcrOptions& opts) override {
        return fn_ ? fn_(frame, roi, opts) : std::vector<petit::OcrHit>{};
    }

private:
    Fn fn_;
};

void fill_rect_bgr(petit::Image& img, const petit::Rect& r, std::uint8_t b, std::uint8_t g, std::uint8_t rv) {
    const petit::Rect c = r.clamped(img.width(), img.height());
    for (int y = c.y; y < c.bottom(); ++y) {
        for (int x = c.x; x < c.right(); ++x) {
            img.set_bgr(x, y, b, g, rv);
        }
    }
}

petit::Image make_bright_frame(int w = 1280, int h = 720) {
    petit::Image img(w, h, petit::PixelFormat::BGR24, 0);
    fill_rect_bgr(img, {0, 0, w, h}, 240, 240, 240);
    return img;
}

// BGR=(100,216,240) -> OpenCV HSV=(25, 149, 240)，精确落入 H∈[18,28], S∈[120,190], V∈[200,255]。
void draw_yellow_quantity_bubble(petit::Image& img, petit::Point confirm, int dx = -60, int w = 44, int h = 26) {
    fill_rect_bgr(img, {confirm.x + dx, confirm.y - 115, w, h}, 100, 216, 240);
}

void draw_confirm_pill(petit::Image& img, petit::Point confirm, bool enabled) {
    const std::uint8_t v = enabled ? 50 : 124;
    fill_rect_bgr(img, {confirm.x + petit::kCraftQueuePillDx - 4, confirm.y - 4, 9, 9}, v, v, v);
}

void draw_quantity_bar_ring(petit::Image& img,
                            petit::Point confirm,
                            const petit::CraftQueueStepperOffsets& off = {}) {
    fill_rect_bgr(img, {confirm.x + off.plus_dx - 4, confirm.y + off.plus_dy + 6, 9, 4}, 80, 80, 80);
    fill_rect_bgr(img, {confirm.x + off.minus_dx - 4, confirm.y + off.minus_dy + 6, 9, 4}, 80, 80, 80);
}

void draw_check_mark(petit::Image& img, double name_x, double name_y) {
    // 18x12 细勾形状（占空比 ~0.31 <= CHECK_FILLS 0.65），中心落在 (name_x - 57, name_y - 31)。
    const int x0 = static_cast<int>(std::lround(name_x)) + petit::kCraftQueueMarkX - 9;
    const int y0 = static_cast<int>(std::lround(name_y)) + petit::kCraftQueueMarkLow - 6;
    for (int i = 0; i < 6; ++i) {
        fill_rect_bgr(img, {x0 + i, y0 + 5 + i, 2, 2}, 40, 40, 40);
    }
    for (int i = 0; i < 12; ++i) {
        fill_rect_bgr(img, {x0 + 5 + i, y0 + 10 - (i * 10) / 11, 2, 2}, 40, 40, 40);
    }
}

void draw_bag_mark(petit::Image& img, double name_x, double name_y, int y_off) {
    // 18x13 实心小背包轮廓（占空比 ~0.92 >= BAG_FILLS 0.68）。
    const int x0 = static_cast<int>(std::lround(name_x)) + petit::kCraftQueueMarkX - 9;
    const int y0 = static_cast<int>(std::lround(name_y)) + y_off - 6;
    fill_rect_bgr(img, {x0, y0, 18, 13}, 40, 40, 40);
    fill_rect_bgr(img, {x0 + 6, y0 + 1, 6, 2}, 240, 240, 240);
}

struct MockCardSpec {
    std::string name;
    double x = 280.0;
    double y = 240.0;
    bool crafted = false;
    bool carried = false;
    std::vector<petit::CraftMaterial> recipe;
};

struct MockCraftTable {
    enum class Screen { List, Detail, Result, TransientNone };

    Screen screen = Screen::List;
    std::string active_name;
    int selected_qty = 1;
    petit::Point confirm_center{960, 620};
    petit::Point more_center{640, 600};
    petit::CraftQueueStepperOffsets offsets = petit::CraftQueueStepperOffsets::mobile_defaults();
    std::vector<MockCardSpec> cards;
    std::map<std::string, int> stock;

    // 供测试注入双帧异常/错数/错名结果序列（每调用一次 capture() 消耗一帧，空时返回正常结果）。
    struct ResultFrameOverride {
        bool is_none = false;
        std::string name;
        int count = 0;
    };
    std::vector<ResultFrameOverride> scripted_result_frames;
    std::size_t scripted_cursor = 0;
    std::string last_crafted_name;
    int last_crafted_count = 0;
    int swipe_in_detail = 0;

    const MockCardSpec* find_spec(std::string_view name) const {
        for (const auto& c : cards) {
            if (c.name == name) return &c;
        }
        return nullptr;
    }

    int current_max_limit() const {
        const auto* spec = find_spec(active_name);
        if (!spec || spec->recipe.empty()) return 0;
        int lim = petit::kCraftQueueMaxCount;
        for (const auto& m : spec->recipe) {
            const auto it = stock.find(m.name);
            const int held = (it != stock.end()) ? it->second : 0;
            lim = std::min(lim, held / m.need);
        }
        return lim;
    }

    void on_touch(const TouchEvent& ev) {
        if (ev.op == "swipe" && screen == Screen::Detail) {
            ++swipe_in_detail;
            return;
        }
        if (ev.op != "click") return;
        if (screen == Screen::List) {
            for (const auto& c : cards) {
                if (std::abs(ev.x1 - static_cast<int>(std::lround(c.x))) <= 55 &&
                    std::abs(ev.y1 - static_cast<int>(std::lround(c.y - petit::kCraftQueueCardAbove))) <= 65) {
                    active_name = c.name;
                    selected_qty = 1;
                    screen = Screen::Detail;
                    return;
                }
            }
        } else if (screen == Screen::Detail) {
            const int plus_x = confirm_center.x + offsets.plus_dx;
            const int plus_y = confirm_center.y + offsets.plus_dy;
            const int minus_x = confirm_center.x + offsets.minus_dx;
            const int minus_y = confirm_center.y + offsets.minus_dy;
            if (std::abs(ev.x1 - plus_x) <= 10 && std::abs(ev.y1 - plus_y) <= 10) {
                selected_qty = std::min(std::max(1, current_max_limit()), selected_qty + 1);
            } else if (std::abs(ev.x1 - minus_x) <= 10 && std::abs(ev.y1 - minus_y) <= 10) {
                selected_qty = std::max(1, selected_qty - 1);
            } else if (std::abs(ev.x1 - confirm_center.x) <= 40 && std::abs(ev.y1 - confirm_center.y) <= 20) {
                if (const auto* spec = find_spec(active_name); spec != nullptr && current_max_limit() >= selected_qty) {
                    for (const auto& m : spec->recipe) stock[m.name] -= m.need * selected_qty;
                    last_crafted_name = active_name;
                    last_crafted_count = selected_qty;
                    scripted_cursor = 0;
                    screen = Screen::Result;
                }
            } else if (ev.x1 >= 1200 && ev.y1 <= 60) {
                screen = Screen::List;
            }
        } else if (screen == Screen::Result) {
            if (std::abs(ev.x1 - more_center.x) <= 60 && std::abs(ev.y1 - more_center.y) <= 30) {
                screen = Screen::List;
            }
        }
    }

    petit::Image render_next_frame() {
        petit::Image img = make_bright_frame();
        if (screen == Screen::List) {
            for (const auto& c : cards) {
                if (c.crafted) draw_check_mark(img, c.x, c.y);
                if (c.carried) draw_bag_mark(img, c.x, c.y, c.crafted ? petit::kCraftQueueMarkHigh : petit::kCraftQueueMarkLow);
            }
        } else if (screen == Screen::Detail) {
            const int lim = current_max_limit();
            draw_confirm_pill(img, confirm_center, lim >= 1);
            if (lim > 1) {
                draw_yellow_quantity_bubble(img, confirm_center);
                draw_quantity_bar_ring(img, confirm_center, offsets);
            }
        }
        return img;
    }

    std::vector<petit::OcrHit> recognize(const petit::Rect& roi, const petit::OcrOptions& opts) {
        if (opts.only_rec && screen == Screen::Detail) {
            return {{std::to_string(selected_qty), {0, 0, roi.w, roi.h}, 0.96}};
        }
        if (screen == Screen::List) {
            std::vector<petit::OcrHit> hits = {
                {"手工图桌", {40, 20, 120, 30}, 0.99},
                {"全部", {400, 20, 60, 30}, 0.99},
            };
            for (const auto& c : cards) {
                hits.push_back({c.name,
                                {static_cast<int>(std::lround(c.x)) - 60, static_cast<int>(std::lround(c.y)) - 14, 120, 28},
                                0.99});
            }
            return hits;
        }
        if (screen == Screen::Detail) {
            std::vector<petit::OcrHit> hits = {
                {"家具详情", {40, 20, 120, 30}, 0.99},
                {active_name, {800, 110, 140, 28}, 0.99},
                {"需要材料", {800, 300, 100, 28}, 0.99},
                {"确认制作", {confirm_center.x - 60, confirm_center.y - 14, 120, 28}, 0.99},
            };
            if (const auto* spec = find_spec(active_name); spec != nullptr) {
                for (std::size_t i = 0; i < spec->recipe.size(); ++i) {
                    const auto& m = spec->recipe[i];
                    const int held = stock.count(m.name) ? stock.at(m.name) : 0;
                    const int y = 370 + static_cast<int>(i) * 40;
                    hits.push_back({m.name, {860, y, 80, 28}, 0.99});
                    hits.push_back({std::to_string(held) + "/" + std::to_string(m.need), {980, y, 80, 28}, 0.99});
                }
            }
            return hits;
        }
        if (screen == Screen::Result) {
            if (scripted_cursor < scripted_result_frames.size()) {
                const auto& ov = scripted_result_frames[scripted_cursor++];
                if (ov.is_none) return {};
                return {
                    {"制作完成", {580, 100, 120, 30}, 0.99},
                    {ov.name + "\xc3\x97" + std::to_string(ov.count), {540, 180, 200, 28}, 0.99},
                    {"继续制作", {more_center.x - 60, more_center.y - 14, 120, 28}, 0.99},
                };
            }
            return {
                {"制作完成", {580, 100, 120, 30}, 0.99},
                {last_crafted_name + "\xc3\x97" + std::to_string(last_crafted_count), {540, 180, 200, 28}, 0.99},
                {"继续制作", {more_center.x - 60, more_center.y - 14, 120, 28}, 0.99},
            };
        }
        return {};
    }
};

} // namespace

// 1. 校验 CraftPlan 边界（MAX_ORDERS=100、MAX_WANTED=999、重复名/编号拦截）与步进偏移配置。
PETIT_TEST(craft_plan_validation_and_config_offsets) {
    const auto ok_plan = petit::CraftPlan::parse_json(R"({
        "session": "sess_01",
        "queue": [
            {"id": "101", "name": "橡木椅子", "count": 150},
            {"id": "102", "name": "松木圆桌", "count": 999}
        ]
    })");
    EXPECT_TRUE(ok_plan.ok());
    EXPECT_EQ(ok_plan.value.orders.size(), 2u);
    EXPECT_EQ(ok_plan.value.orders[0].left(), 150);
    EXPECT_EQ(ok_plan.value.orders[1].count, 999);

    // 非法 session / 空队列 / 越界 count / 非整数 / 重复名 / 重复 id
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"","queue":[{"name":"A","count":1}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"bad/id","queue":[{"name":"A","count":1}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[{"name":"A","count":0}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[{"name":"A","count":1000}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[{"name":"A","count":1.5}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[{"name":"A","count":"2"}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[{"name":"A","count":true}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[{"name":"A","count":1},{"name":"A","count":2}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"s1","queue":[{"id":"1","name":"A","count":1},{"id":"1","name":"B","count":2}]})").ok());

    // MAX_ORDERS = 100 边界
    auto make_n_orders_json = [](int n) {
        std::string s = R"({"session":"s_lim","queue":[)";
        for (int i = 0; i < n; ++i) {
            if (i > 0) s += ",";
            s += R"({"id":")" + std::to_string(i + 1) + R"(","name":"家具)" + std::to_string(i + 1) + R"(","count":1})";
        }
        s += "]}";
        return s;
    };
    EXPECT_TRUE(petit::CraftPlan::parse_json(make_n_orders_json(100)).ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(make_n_orders_json(101)).ok());

    // 默认移动端偏移 (+130,-77)/(-129,-67)，支持 PC (+97,-67) 与自定义覆写
    const auto cfg_mob = petit::CraftQueueConfig::from_json(R"({"session":"s1","queue":[{"name":"A","count":1}]})");
    EXPECT_TRUE(cfg_mob.plan_valid);
    EXPECT_EQ(cfg_mob.stepper_offsets.plus_dx, 130);
    EXPECT_EQ(cfg_mob.stepper_offsets.plus_dy, -77);
    EXPECT_EQ(cfg_mob.stepper_offsets.minus_dx, -129);
    EXPECT_EQ(cfg_mob.stepper_offsets.minus_dy, -67);

    const auto cfg_pc = petit::CraftQueueConfig::from_json(
        R"({"session":"s1","platform":"pc","queue":[{"name":"A","count":1}]})");
    EXPECT_EQ(cfg_pc.stepper_offsets.plus_dx, 97);
    EXPECT_EQ(cfg_pc.stepper_offsets.plus_dy, -67);

    // 校验 UI 经由 CraftQueue_PlanJson 下发的 plan_json 字符串契约（空提示 / 对象缺 session 自动补齐 / 原始数组 / 非法 JSON）
    const auto cfg_empty_pj = petit::CraftQueueConfig::from_json(R"({"plan_json":""})");
    EXPECT_FALSE(cfg_empty_pj.plan_valid);
    EXPECT_TRUE(cfg_empty_pj.plan_error.find("为空") != std::string::npos);

    const auto cfg_obj_pj = petit::CraftQueueConfig::from_json(
        R"({"plan_json":"{\"queue\":[{\"name\":\"简木板桥\",\"count\":3}]}"})");
    EXPECT_TRUE(cfg_obj_pj.plan_valid);
    EXPECT_EQ(cfg_obj_pj.plan.session, std::string("ui_craft_queue"));
    EXPECT_EQ(cfg_obj_pj.plan.orders.size(), 1u);
    EXPECT_EQ(cfg_obj_pj.plan.orders[0].name, std::string("简木板桥"));
    EXPECT_EQ(cfg_obj_pj.plan.orders[0].count, 3);

    const auto cfg_arr_pj = petit::CraftQueueConfig::from_json(
        R"({"plan_json":"[{\"name\":\"简木斜坡\",\"count\":2}]"})");
    EXPECT_TRUE(cfg_arr_pj.plan_valid);
    EXPECT_EQ(cfg_arr_pj.plan.orders.size(), 1u);
    EXPECT_EQ(cfg_arr_pj.plan.orders[0].count, 2);

    const auto cfg_bad_pj = petit::CraftQueueConfig::from_json(R"({"plan_json":"{bad"})");
    EXPECT_FALSE(cfg_bad_pj.plan_valid);

    // 校验 plan_json 内嵌 account_key 透传、外层优先与 "default" 占位跳过
    const auto cfg_nested_acct = petit::CraftQueueConfig::from_json(
        R"({"plan_json":"{\"account_key\":\"acct_inner_1\",\"queue\":[{\"name\":\"简木板桥\",\"count\":2}]}"})");
    EXPECT_TRUE(cfg_nested_acct.plan_valid);
    EXPECT_EQ(cfg_nested_acct.account_key, std::string("acct_inner_1"));

    const auto cfg_outer_wins = petit::CraftQueueConfig::from_json(
        R"({"account_key":"acct_outer","plan_json":"{\"account_key\":\"acct_inner\",\"queue\":[{\"name\":\"简木板桥\",\"count\":2}]}"})");
    EXPECT_TRUE(cfg_outer_wins.plan_valid);
    EXPECT_EQ(cfg_outer_wins.account_key, std::string("acct_outer"));

    const auto cfg_nested_default = petit::CraftQueueConfig::from_json(
        R"({"plan_json":"{\"account_key\":\"default\",\"queue\":[{\"name\":\"简木板桥\",\"count\":2}]}"})");
    EXPECT_TRUE(cfg_nested_default.plan_valid);
    EXPECT_TRUE(cfg_nested_default.account_key.empty());

    const auto cfg_outer_default_fallback = petit::CraftQueueConfig::from_json(
        R"({"account_key":"DEFAULT","plan_json":"{\"account_key\":\"acct_real_9\",\"queue\":[{\"name\":\"简木板桥\",\"count\":2}]}"})");
    EXPECT_TRUE(cfg_outer_default_fallback.plan_valid);
    EXPECT_EQ(cfg_outer_default_fallback.account_key, std::string("acct_real_9"));
}

// 2. 校验 HSV 黄色数量气泡隔离、[1-9]\d? 解析、卡片双标记与确认按钮可用态检测。
PETIT_TEST(hsv_bubble_isolation_marks_and_confirm_pill) {
    const petit::Point confirm{960, 620};

    // 2a. 唯一合法黄色气泡
    petit::Image one_bubble = make_bright_frame();
    draw_yellow_quantity_bubble(one_bubble, confirm, -60, 44, 26);
    const auto roi = petit::detect_craft_quantity_bubble_roi(one_bubble.view(), confirm);
    EXPECT_TRUE(roi.has_value());
    EXPECT_EQ(roi->w, 44 - 2 * petit::kCraftQueueBubbleInsideSide);
    EXPECT_EQ(roi->h, petit::kCraftQueueBubbleInsideH);

    // 2b. 0 气泡、双气泡歧义、错色、越界尺寸均应拒判
    EXPECT_FALSE(petit::detect_craft_quantity_bubble_roi(make_bright_frame().view(), confirm).has_value());
    petit::Image two_bubbles = one_bubble.clone();
    draw_yellow_quantity_bubble(two_bubbles, confirm, 10, 44, 26);
    EXPECT_FALSE(petit::detect_craft_quantity_bubble_roi(two_bubbles.view(), confirm).has_value());

    petit::Image wrong_color = make_bright_frame();
    fill_rect_bgr(wrong_color, {confirm.x - 60, confirm.y - 115, 44, 26}, 50, 50, 240); // 纯红而非黄色
    EXPECT_FALSE(petit::detect_craft_quantity_bubble_roi(wrong_color.view(), confirm).has_value());

    petit::Image too_narrow = make_bright_frame();
    draw_yellow_quantity_bubble(too_narrow, confirm, -60, 30, 26); // w=30 <= 36
    EXPECT_FALSE(petit::detect_craft_quantity_bubble_roi(too_narrow.view(), confirm).has_value());

    // 2c. [1-9]\d? 严格解析
    EXPECT_EQ(*petit::parse_craft_bubble_quantity("1"), 1);
    EXPECT_EQ(*petit::parse_craft_bubble_quantity("42"), 42);
    EXPECT_EQ(*petit::parse_craft_bubble_quantity("99"), 99);
    EXPECT_FALSE(petit::parse_craft_bubble_quantity("0").has_value());
    EXPECT_FALSE(petit::parse_craft_bubble_quantity("05").has_value());
    EXPECT_FALSE(petit::parse_craft_bubble_quantity("100").has_value());
    EXPECT_FALSE(petit::parse_craft_bubble_quantity("1a").has_value());
    EXPECT_FALSE(petit::parse_craft_bubble_quantity("").has_value());

    // 2d. 卡片打勾 / 背包双标记与确认按钮灰阶检测
    petit::Image marks_img = make_bright_frame();
    draw_check_mark(marks_img, 280.0, 240.0);
    const auto m1 = petit::detect_craft_card_marks(marks_img.view(), 280.0, 240.0);
    EXPECT_TRUE(m1.first);
    EXPECT_FALSE(m1.second);

    draw_bag_mark(marks_img, 280.0, 240.0, petit::kCraftQueueMarkHigh);
    const auto m2 = petit::detect_craft_card_marks(marks_img.view(), 280.0, 240.0);
    EXPECT_TRUE(m2.first);
    EXPECT_TRUE(m2.second);

    petit::Image pill_on = make_bright_frame();
    draw_confirm_pill(pill_on, confirm, true);
    EXPECT_TRUE(petit::is_craft_detail_confirm_enabled(pill_on.view(), confirm));

    petit::Image pill_off = make_bright_frame();
    draw_confirm_pill(pill_off, confirm, false);
    EXPECT_FALSE(petit::is_craft_detail_confirm_enabled(pill_off.view(), confirm));
}

// 3. 校验双帧数量读取 read_clear_craft_count（1 错 + 2 连对接受、全抖动拒判、limit==1 无条兜底及离页拦截）。
PETIT_TEST(dual_frame_read_clear_count_and_limit_one_fallback) {
    SimClock clock;
    const petit::Point confirm{960, 620};
    petit::CraftQueueCatalog catalog;
    catalog.add_furniture_name("橡木椅子");
    catalog.add_material_name("橡木");

    // 3a. 气泡序列 ["5", "7", "7"] -> 前两帧不匹配自动重试，第 2/3 帧连续匹配返回 7
    petit::CraftDetailPage det_multi{"橡木椅子", {{"橡木", 20, 2}}, confirm, true};
    petit::Image det_multi_img = make_bright_frame();
    draw_confirm_pill(det_multi_img, confirm, true);
    draw_yellow_quantity_bubble(det_multi_img, confirm);
    draw_quantity_bar_ring(det_multi_img, confirm);

    const std::vector<std::string> seq = {"5", "7", "7"};
    std::size_t idx = 0;
    FnFrameSource frames_a([&]() { return det_multi_img.clone(); });
    FnOcrProvider ocr_a([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions& opts) -> std::vector<petit::OcrHit> {
        if (opts.only_rec) {
            const std::string& val = seq[std::min(idx++, seq.size() - 1u)];
            return {{val, {0, 0, roi.w, roi.h}, 0.96}};
        }
        return {
            {"家具详情", {40, 20, 120, 30}, 0.99},
            {"橡木椅子", {800, 110, 140, 28}, 0.99},
            {"需要材料", {800, 300, 100, 28}, 0.99},
            {"橡木", {860, 370, 80, 28}, 0.99},
            {"20/2", {980, 370, 80, 28}, 0.99},
            {"确认制作", {confirm.x - 60, confirm.y - 14, 120, 28}, 0.99},
        };
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames_a;
    ctx.ocr = &ocr_a;
    ctx.clock = &clock;

    const auto c_ok = petit::read_clear_craft_count(ctx, det_multi, catalog, {}, 8, 0.0);
    EXPECT_TRUE(c_ok.has_value());
    EXPECT_EQ(*c_ok, 7);
    EXPECT_EQ(idx, 3u);

    // 3b. limit==1 且无数量调节条 -> 连续 2 帧同详情页兜底返回 1；一旦切离页面必须返回 nullopt
    petit::CraftDetailPage det_one{"橡木椅子", {{"橡木", 2, 2}}, confirm, true};
    EXPECT_EQ(det_one.limit(), 1);
    petit::Image det_one_img = make_bright_frame();
    draw_confirm_pill(det_one_img, confirm, true); // 无黄色气泡、无调节条灰环
    EXPECT_FALSE(petit::has_craft_quantity_bar(det_one_img.view(), confirm));

    bool leave_page = false;
    FnFrameSource frames_b([&]() { return det_one_img.clone(); });
    FnOcrProvider ocr_b([&](const petit::ImageView&, const petit::Rect&, const petit::OcrOptions& opts) -> std::vector<petit::OcrHit> {
        if (opts.only_rec) return {};
        if (leave_page) return {{"手工图桌", {40, 20, 120, 30}, 0.99}, {"全部", {400, 20, 60, 30}, 0.99}};
        return {
            {"家具详情", {40, 20, 120, 30}, 0.99},
            {"橡木椅子", {800, 110, 140, 28}, 0.99},
            {"需要材料", {800, 300, 100, 28}, 0.99},
            {"橡木", {860, 370, 80, 28}, 0.99},
            {"2/2", {980, 370, 80, 28}, 0.99},
            {"确认制作", {confirm.x - 60, confirm.y - 14, 120, 28}, 0.99},
        };
    });
    ctx.frames = &frames_b;
    ctx.ocr = &ocr_b;

    const auto c_one = petit::read_clear_craft_count(ctx, det_one, catalog, {}, 6, 0.0);
    EXPECT_TRUE(c_one.has_value());
    EXPECT_EQ(*c_one, 1);

    leave_page = true;
    EXPECT_FALSE(petit::read_clear_craft_count(ctx, det_one, catalog, {}, 4, 0.0).has_value());
}

// 4. 端到端多批制作（150 -> 99 + 51，零滑块拖动）+ 缺料精确 lacking + 缺失项续跑。
PETIT_TEST(multi_batch_crafting_and_shortage_lacking) {
    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    MockCraftTable table;
    table.cards = {
        {"橡木椅子", 280.0, 240.0, true, false, {{"橡木", 0, 2}}},
        {"松木圆桌", 480.0, 240.0, false, true, {{"松木", 0, 2}, {"铁钉", 0, 1}}},
    };
    table.stock = {{"橡木", 400}, {"松木", 6}, {"铁钉", 4}}; // 橡木够做 200 张；松木圆桌只够做 3 张
    touch_backend.on_event = [&](const TouchEvent& ev) { table.on_touch(ev); };

    FnFrameSource frames([&]() { return table.render_next_frame(); });
    FnOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions& opts) {
        return table.recognize(roi, opts);
    });

    petit::CraftQueueCatalog catalog;
    catalog.add_furniture_name("橡木椅子");
    catalog.add_furniture_name("松木圆桌");
    catalog.add_material_name("橡木");
    catalog.add_material_name("松木");
    catalog.add_material_name("铁钉");

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;

    auto cfg = petit::CraftQueueConfig::from_json(R"({
        "session": "sess_multi",
        "account_key": "acct_hash_99",
        "queue": [
            {"id": "100", "name": "不存在家具", "count": 2},
            {"id": "101", "name": "橡木椅子", "count": 150},
            {"id": "102", "name": "松木圆桌", "count": 5}
        ]
    })");
    cfg.count_look_wait_s = 0.0;
    cfg.step_click_wait_s = 0.0;
    cfg.post_click_wait_s = 0.0;
    cfg.settle_wait_s = 0.0;

    const auto res = petit::run_craft_queue(ctx, cfg, &catalog);
    EXPECT_TRUE(res.ok);
    EXPECT_FALSE(res.halted_unknown);
    EXPECT_EQ(res.total_made, 153);
    EXPECT_EQ(res.confirm_clicks, 3); // 橡木椅子 99 + 51（2 批）+ 松木圆桌 3（1 批）
    EXPECT_EQ(table.swipe_in_detail, 0); // 严禁在详情页拖动滑块调数

    EXPECT_EQ(res.queue[0].state, std::string("missing"));
    EXPECT_EQ(res.queue[0].made, 0);
    EXPECT_EQ(res.queue[1].state, std::string("done"));
    EXPECT_EQ(res.queue[1].made, 150);
    EXPECT_EQ(res.queue[2].state, std::string("short"));
    EXPECT_EQ(res.queue[2].made, 3);
    EXPECT_EQ(res.queue[2].lacking.at("松木"), 4); // 剩 2 张需 4 松木，余 0 -> 缺 4
    EXPECT_EQ(res.queue[2].lacking.at("铁钉"), 1); // 剩 2 张需 2 铁钉，余 1 -> 缺 1

    EXPECT_EQ(res.crafted.size(), 1u);
    EXPECT_EQ(res.crafted[0], std::string("橡木椅子"));
    EXPECT_EQ(res.carried.size(), 1u);
    EXPECT_EQ(res.carried[0], std::string("松木圆桌"));
}

// 5. 关键双帧结果守卫：单帧抖动必须复位，连续 2 帧结果数/名不符立即标 unknown 并熔断全队列（零重复制作）。
PETIT_TEST(dual_frame_await_result_and_mismatch_immediate_halt) {
    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    MockCraftTable table;
    table.cards = {
        {"橡木椅子", 280.0, 240.0, false, false, {{"橡木", 0, 2}}},
        {"松木圆桌", 480.0, 240.0, false, false, {{"橡木", 0, 2}}},
    };
    table.stock = {{"橡木", 100}};
    // 选了 2 张：第 1 帧看似正确，第 2 帧插入空白（必须清空连续帧状态），第 3/4 帧连续读到错数 3 -> 确认错数立刻熔断！
    table.scripted_result_frames = {
        {false, "橡木椅子", 2},
        {true, "", 0},
        {false, "橡木椅子", 3},
        {false, "橡木椅子", 3},
    };
    touch_backend.on_event = [&](const TouchEvent& ev) { table.on_touch(ev); };

    FnFrameSource frames([&]() { return table.render_next_frame(); });
    FnOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions& opts) {
        return table.recognize(roi, opts);
    });

    petit::CraftQueueCatalog catalog;
    catalog.add_furniture_name("橡木椅子");
    catalog.add_furniture_name("松木圆桌");
    catalog.add_material_name("橡木");

    std::vector<std::string> metric_lines;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) {
        if (line.find("@@PETIT:METRIC@@") != std::string_view::npos) {
            metric_lines.emplace_back(line);
        }
    };

    auto cfg = petit::CraftQueueConfig::from_json(R"({
        "session": "sess_halt",
        "account_key": "acct_hash_halt",
        "queue": [
            {"id": "101", "name": "橡木椅子", "count": 2},
            {"id": "102", "name": "松木圆桌", "count": 1}
        ]
    })");
    cfg.count_look_wait_s = 0.0;
    cfg.step_click_wait_s = 0.0;
    cfg.post_click_wait_s = 0.0;
    cfg.settle_wait_s = 0.0;

    const auto res = petit::run_craft_queue(ctx, cfg, &catalog);
    EXPECT_FALSE(res.ok);
    EXPECT_TRUE(res.halted_unknown);
    EXPECT_EQ(res.stop_reason, std::string("craft_result_unknown"));
    EXPECT_EQ(res.confirm_clicks, 1); // 绝对零重复点击确认制作
    EXPECT_EQ(res.queue[0].state, std::string("unknown"));
    EXPECT_EQ(res.queue[0].made, 0);
    EXPECT_EQ(res.queue[1].state, std::string("waiting")); // 后续队列立即中止，绝不继续执行
    EXPECT_FALSE(metric_lines.empty());

    // 额外验证错名不匹配（选做橡木椅子 x2，结果连续 2 帧读到松木圆桌 x2）同样立即熔断
    table.screen = MockCraftTable::Screen::List;
    table.scripted_result_frames = {
        {false, "松木圆桌", 2},
        {false, "松木圆桌", 2},
    };
    const auto res_wrong_name = petit::run_craft_queue(ctx, cfg, &catalog);
    EXPECT_FALSE(res_wrong_name.ok);
    EXPECT_TRUE(res_wrong_name.halted_unknown);
    EXPECT_EQ(res_wrong_name.confirm_clicks, 1);
    EXPECT_EQ(res_wrong_name.queue[0].state, std::string("unknown"));
    EXPECT_EQ(res_wrong_name.queue[1].state, std::string("waiting"));
}

// 6. 校验 phase="craft_queue_sync" 结构化指标 JSON 序列化契约。
PETIT_TEST(craft_queue_metric_json_serialization) {
    petit::CraftQueueResult r{};
    r.session = "sess_sync_1";
    r.account_key = "acct_hash_42";
    r.queue = {
        {"101", "橡木椅子", 5, 3, "short", {{"橡木", 4}, {"铁钉", 1}}},
        {"102", "松木圆桌", 2, 2, "done", {}},
    };
    r.crafted = {"橡木椅子", "松木圆桌"};
    r.carried = {"松木圆桌"};

    const auto json = petit::build_craft_queue_sync_metric_json(r);
    const auto reparsed = petit::parse_json(json.dump());
    EXPECT_TRUE(reparsed.ok());
    auto req = [](const petit::JsonValue& obj, std::string_view key) -> const petit::JsonValue& {
        const auto* v = obj.find(key);
        EXPECT_TRUE(v != nullptr);
        return *v;
    };
    EXPECT_EQ(req(reparsed.value, "phase").as_string(), std::string("craft_queue_sync"));
    EXPECT_EQ(req(reparsed.value, "session").as_string(), std::string("sess_sync_1"));
    EXPECT_EQ(req(reparsed.value, "account_key").as_string(), std::string("acct_hash_42"));
    const auto& queue_arr = req(reparsed.value, "queue").as_array();
    EXPECT_EQ(queue_arr.size(), 2u);
    EXPECT_EQ(req(queue_arr[0], "id").as_string(), std::string("101"));
    EXPECT_EQ(req(queue_arr[0], "name").as_string(), std::string("橡木椅子"));
    EXPECT_EQ(req(queue_arr[0], "count").as_int(), 5);
    EXPECT_EQ(req(queue_arr[0], "made").as_int(), 3);
    EXPECT_EQ(req(queue_arr[0], "state").as_string(), std::string("short"));
    const auto& lacking = req(queue_arr[0], "lacking");
    EXPECT_EQ(req(lacking, "橡木").as_int(), 4);
    EXPECT_EQ(req(lacking, "铁钉").as_int(), 1);
    EXPECT_EQ(req(reparsed.value, "crafted").as_array().size(), 2u);
    EXPECT_EQ(req(reparsed.value, "carried").as_array().size(), 1u);
    EXPECT_FALSE(req(reparsed.value, "finished").as_bool(true));
    EXPECT_EQ(req(reparsed.value, "status").as_string(), std::string("running"));

    // 校验终态指标：succeeded / stopped / failed
    r.ok = true;
    r.stopped = false;
    const auto done_ok = petit::parse_json(petit::build_craft_queue_sync_metric_json(r, true).dump());
    EXPECT_TRUE(done_ok.ok());
    EXPECT_TRUE(req(done_ok.value, "finished").as_bool(false));
    EXPECT_EQ(req(done_ok.value, "status").as_string(), std::string("succeeded"));

    r.ok = false;
    r.stopped = true;
    const auto done_stopped = petit::parse_json(petit::build_craft_queue_sync_metric_json(r, true).dump());
    EXPECT_TRUE(done_stopped.ok());
    EXPECT_TRUE(req(done_stopped.value, "finished").as_bool(false));
    EXPECT_EQ(req(done_stopped.value, "status").as_string(), std::string("stopped"));

    r.ok = false;
    r.stopped = false;
    const auto done_failed = petit::parse_json(petit::build_craft_queue_sync_metric_json(r, true).dump());
    EXPECT_TRUE(done_failed.ok());
    EXPECT_TRUE(req(done_failed.value, "finished").as_bool(false));
    EXPECT_EQ(req(done_failed.value, "status").as_string(), std::string("failed"));
}

// 7. 回归测试 A6-2 / A4-9：orders 别名解析与 CraftDetailPage::limit() 零材料/缺料不向上钳制为 1。
PETIT_TEST(orders_alias_and_detail_limit_zero_guard) {
    // A6-2：兼容 orders 键并保持空 session/空列表 fail-closed
    const auto from_orders = petit::CraftPlan::parse_json(R"({
        "session": "sess_orders_alias",
        "orders": [{"id": "201", "name": "橡木椅子", "count": 3}]
    })");
    EXPECT_TRUE(from_orders.ok());
    EXPECT_EQ(from_orders.value.orders.size(), 1u);
    EXPECT_EQ(from_orders.value.orders[0].id, std::string("201"));
    EXPECT_EQ(from_orders.value.orders[0].count, 3);

    const auto from_queue = petit::CraftPlan::parse_json(R"({
        "session": "sess_queue_key",
        "queue": [{"id": "202", "name": "松木圆桌", "count": 2}]
    })");
    EXPECT_TRUE(from_queue.ok());
    EXPECT_EQ(from_queue.value.orders.size(), 1u);

    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"sess_empty","orders":[]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"","orders":[{"name":"橡木椅子","count":1}]})").ok());
    EXPECT_FALSE(petit::CraftPlan::parse_json(R"({"session":"sess_q_empty","queue":[],"orders":[{"name":"橡木椅子","count":1}]})").ok());

    // A4-9：enabled==true 且 held<need 或 materials 为空时 limit() 必须返回 0
    const petit::CraftDetailPage det_short{"橡木椅子", {{"橡木", 1, 2}}, {960, 620}, true};
    EXPECT_EQ(det_short.limit(), 0);
    const petit::CraftDetailPage det_zero{"橡木椅子", {{"橡木", 0, 1}, {"铁钉", 10, 1}}, {960, 620}, true};
    EXPECT_EQ(det_zero.limit(), 0);
    const petit::CraftDetailPage det_empty{"橡木椅子", {}, {960, 620}, true};
    EXPECT_EQ(det_empty.limit(), 0);
    const petit::CraftDetailPage det_enough{"橡木椅子", {{"橡木", 5, 2}, {"铁钉", 3, 1}}, {960, 620}, true};
    EXPECT_EQ(det_enough.limit(), 2);
}

// 8. 回归测试 A4-1 / A4-5 / A4-7：PETIT_ACCOUNT_SALT_FILE 权威盐、缺失 order.id 目录回填与运行中/终态指标发射。
PETIT_TEST(canonical_salt_id_backfill_and_terminal_metric_emission) {
    struct EnvCleanup {
        std::filesystem::path dir;
        ~EnvCleanup() {
            petit::common::clear_managed_runtime_env();
            std::error_code ec;
            if (!dir.empty()) std::filesystem::remove_all(dir, ec);
        }
    };

    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "petit_test_craft_queue_salt_a4_1";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);
    EnvCleanup cleanup{tmp_dir};

    const std::filesystem::path salt_file = tmp_dir / "account_salt.bin";
    const std::string known_salt(64u, 'b');
    {
        std::ofstream ofs(salt_file, std::ios::binary | std::ios::trunc);
        ofs << known_salt;
    }
    petit::common::set_managed_runtime_env({
        {"PETIT_ACCOUNT_SALT_FILE", salt_file.string()},
    });

    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    petit::CoordMapper mapper(1280, 720);

    MockCraftTable table;
    table.cards = {
        {"橡木椅子", 280.0, 240.0, false, false, {{"橡木", 0, 2}}},
    };
    table.stock = {{"橡木", 10}};
    touch_backend.on_event = [&](const TouchEvent& ev) { table.on_touch(ev); };

    FnFrameSource frames([&]() { return table.render_next_frame(); });
    FnOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions& opts) {
        if (!opts.only_rec && roi.x >= 1000 && roi.y >= 660) {
            return std::vector<petit::OcrHit>{{"UID: 987654321", {1050, 685, 180, 28}, 0.99}};
        }
        return table.recognize(roi, opts);
    });

    petit::CraftQueueCatalog catalog;
    EXPECT_TRUE(catalog.load_from_catalog_json(R"({
        "items": [
            {"id": 1383, "n": "橡木椅子", "t": "Furniture"},
            {"id": 30104, "n": "橡木", "t": "Planting"}
        ]
    })"));
    EXPECT_TRUE(catalog.lookup_id_by_name("橡木椅子").has_value());
    EXPECT_EQ(*catalog.lookup_id_by_name("橡木椅子"), std::string("1383"));

    std::vector<std::string> metric_lines;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) {
        if (line.find("@@PETIT:METRIC@@") != std::string_view::npos) {
            metric_lines.emplace_back(line);
        }
    };

    // 故意省略 id 且省略 account_key（验证目录回填 order.id + PETIT_ACCOUNT_SALT_FILE 统一盐哈希 + 终态 finished/status）
    auto cfg = petit::CraftQueueConfig::from_json(R"({
        "session": "sess_backfill_salt",
        "orders": [{"name": "橡木椅子", "count": 2}]
    })");
    cfg.count_look_wait_s = 0.0;
    cfg.step_click_wait_s = 0.0;
    cfg.post_click_wait_s = 0.0;
    cfg.settle_wait_s = 0.0;

    const auto res = petit::run_craft_queue(ctx, cfg, &catalog);
    const std::string expected_hash = petit::AccountUidReader::hash_uid_with_salt("987654321", known_salt);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.account_key, expected_hash);
    EXPECT_EQ(res.queue.size(), 1u);
    EXPECT_EQ(res.queue[0].id, std::string("1383"));
    EXPECT_EQ(res.queue[0].made, 2);
    EXPECT_TRUE(metric_lines.size() >= 2u);

    const auto first_metric = petit::parse_json(metric_lines.front().substr(metric_lines.front().find('{')));
    const auto final_metric = petit::parse_json(metric_lines.back().substr(metric_lines.back().find('{')));
    EXPECT_TRUE(first_metric.ok());
    EXPECT_TRUE(final_metric.ok());
    EXPECT_FALSE(first_metric.value.find("finished")->as_bool(true));
    EXPECT_EQ(first_metric.value.find("status")->as_string(), std::string("running"));
    EXPECT_TRUE(final_metric.value.find("finished")->as_bool(false));
    EXPECT_EQ(final_metric.value.find("status")->as_string(), std::string("succeeded"));
    EXPECT_EQ(final_metric.value.find("account_key")->as_string(), expected_hash);
    EXPECT_EQ(final_metric.value.find("queue")->as_array()[0].find("id")->as_string(), std::string("1383"));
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
    std::cout << "[test_craft_queue] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
