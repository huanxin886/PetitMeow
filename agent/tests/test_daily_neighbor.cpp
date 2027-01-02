#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/neighbor_ext.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/task_daily_neighbor.hpp"
#include "petit/touch_guard.hpp"

namespace {

int g_failed = 0;

#define EXPECT_TRUE(cond)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            ++g_failed;                                                                            \
        }                                                                                          \
    } while (0)

#define EXPECT_EQ(a, b)                                                                            \
    do {                                                                                           \
        const auto _va = (a);                                                                      \
        const auto _vb = (b);                                                                      \
        if (!(_va == _vb)) {                                                                       \
            std::fprintf(stderr, "[FAIL] %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b);          \
            ++g_failed;                                                                            \
        }                                                                                          \
    } while (0)

void fill_rect_bgr(petit::Image& img, int x0, int y0, int w, int h, uint8_t b, uint8_t g, uint8_t r) {
    for (int y = y0; y < y0 + h && y < img.height(); ++y) {
        if (y < 0) continue;
        uint8_t* row = img.row(y);
        for (int x = x0; x < x0 + w && x < img.width(); ++x) {
            if (x < 0) continue;
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
}

void test_config_parsing_and_rule_resolution() {
    const auto def = petit::DailyNeighborConfig::from_json("{}");
    EXPECT_TRUE(!def.custom_selection);
    EXPECT_TRUE(def.prefer_favorite_gift);
    EXPECT_EQ(def.gift_category, petit::DailyNeighborGiftCategory::Auto);
    EXPECT_EQ(def.nav_timeout_s, 60.0);

    const auto def_rule = petit::resolve_neighbor_rule("云果", def);
    EXPECT_TRUE(def_rule.has_value());
    EXPECT_TRUE(def_rule->chat && def_rule->gift);

    const auto compact = petit::DailyNeighborConfig::from_json(
        R"({"neighbor_plan":"云果:1:1,棉朵莉:0:1,伊佐奇:1:0,蛮蛮:0:0","prefer_favorite_gift":false,"gift_category":"consumables","gift_items":"苹果，番茄 , 苹果","nav_timeout_s":"90"})");
    EXPECT_TRUE(compact.custom_selection);
    EXPECT_TRUE(!compact.prefer_favorite_gift);
    EXPECT_EQ(compact.entries.size(), 4u);
    EXPECT_EQ(compact.gift_category, petit::DailyNeighborGiftCategory::Consumables);
    EXPECT_EQ(compact.preferred_gift_names.size(), 2u);
    EXPECT_EQ(compact.preferred_gift_names[0], std::string("苹果"));
    EXPECT_EQ(compact.preferred_gift_names[1], std::string("番茄"));
    EXPECT_EQ(compact.nav_timeout_s, 90.0);

    const auto r_yg = petit::resolve_neighbor_rule("云果", compact);
    EXPECT_TRUE(r_yg.has_value() && r_yg->chat && r_yg->gift);

    const auto r_md = petit::resolve_neighbor_rule("绵朵莉", compact);
    EXPECT_TRUE(r_md.has_value() && !r_md->chat && r_md->gift);

    const auto r_yz = petit::resolve_neighbor_rule("伊佐奇", compact);
    EXPECT_TRUE(r_yz.has_value() && r_yz->chat && !r_yz->gift);

    const auto r_unselected = petit::resolve_neighbor_rule("幻雪", compact);
    EXPECT_TRUE(!r_unselected.has_value());

    const auto json_plan = petit::DailyNeighborConfig::from_json(
        R"({"neighbor_plan":[{"name":"萨菲里","chat":true,"gift":false}]})");
    EXPECT_TRUE(json_plan.custom_selection);
    const auto r_sf = petit::resolve_neighbor_rule("萨飞里", json_plan);
    EXPECT_TRUE(r_sf.has_value() && r_sf->chat && !r_sf->gift);
}

void test_map_panel_affinity_and_yellow_checkmark_detection() {
    petit::CoordMapper mapper(1280, 720);

    petit::Image img(1280, 720, 3, 40);
    fill_rect_bgr(img, 1052, 394, 10, 10, 60, 215, 250);
    fill_rect_bgr(img, 1050, 424, 18, 18, 215, 235, 240);
    fill_rect_bgr(img, 1090, 426, 40, 14, 215, 235, 240);

    std::vector<petit::OcrHit> yunguo_hits = {
        {"云果", petit::Rect(1073, 283, 74, 38), 0.99},
        {"亲密度等级3", petit::Rect(1066, 353, 120, 24), 0.99},
        {"每日闲聊", petit::Rect(1088, 388, 72, 23), 0.95},
        {"日送礼", petit::Rect(1103, 423, 57, 22), 0.95},
        {"寻找", petit::Rect(1093, 480, 58, 35), 0.99},
    };
    const auto st_yg = petit::inspect_neighbor_map_panel(img.view(), mapper, yunguo_hits);
    EXPECT_EQ(st_yg.name, std::string("云果"));
    EXPECT_TRUE(st_yg.has_affinity_panel);
    EXPECT_TRUE(st_yg.chat_done);
    EXPECT_TRUE(!st_yg.gift_done);
    EXPECT_TRUE(!st_yg.already_tracking);

    petit::Image img_done(1280, 720, 3, 40);
    fill_rect_bgr(img_done, 1052, 394, 10, 10, 60, 215, 250);
    fill_rect_bgr(img_done, 1052, 430, 10, 10, 60, 215, 250);
    std::vector<petit::OcrHit> yz_hits = {
        {"伊佐奇", petit::Rect(1060, 284, 100, 40), 0.99},
        {"亲密度等级3", petit::Rect(1067, 354, 118, 24), 0.99},
        {"每日闲聊", petit::Rect(1060, 388, 103, 25), 0.96},
        {"每日送礼", petit::Rect(1085, 424, 77, 22), 0.96},
        {"取消寻找", petit::Rect(1072, 483, 101, 29), 0.99},
    };
    const auto st_yz = petit::inspect_neighbor_map_panel(img_done.view(), mapper, yz_hits);
    EXPECT_EQ(st_yz.name, std::string("伊佐奇"));
    EXPECT_TRUE(st_yz.has_affinity_panel);
    EXPECT_TRUE(st_yz.chat_done);
    EXPECT_TRUE(st_yz.gift_done);
    EXPECT_TRUE(st_yz.already_tracking);

    std::vector<petit::OcrHit> mors_hits = {
        {"墨尔斯", petit::Rect(1058, 406, 104, 40), 0.99},
        {"寻找", petit::Rect(1092, 480, 59, 35), 0.99},
    };
    const auto st_mors = petit::inspect_neighbor_map_panel(img.view(), mapper, mors_hits);
    EXPECT_EQ(st_mors.name, std::string("墨尔斯"));
    EXPECT_TRUE(!st_mors.has_affinity_panel);
}

void test_gift_choices_and_calibrated_geometry() {
    EXPECT_TRUE(petit::is_gift_entry_choice("想送你礼物!"));
    EXPECT_TRUE(petit::is_gift_entry_choice("这礼物，请收下！"));
    EXPECT_TRUE(petit::is_gift_entry_choice("送份礼物"));
    EXPECT_TRUE(!petit::is_gift_entry_choice("展开喜好清单"));
    EXPECT_TRUE(!petit::is_gift_entry_choice("礼物星"));
    EXPECT_TRUE(!petit::is_gift_entry_choice("闲聊一下。"));
    EXPECT_TRUE(!petit::is_gift_entry_choice("我有事找你。"));

    const auto r1c1 = petit::gift_grid_slot_center_720(0, 0);
    EXPECT_EQ(r1c1.x, 886);
    EXPECT_EQ(r1c1.y, 115);
    const auto r2c2 = petit::gift_grid_slot_center_720(1, 1);
    EXPECT_EQ(r2c2.x, 955);
    EXPECT_EQ(r2c2.y, 195);
    const auto tab_mat = petit::gift_category_tab_center_720(petit::DailyNeighborGiftCategory::Materials);
    EXPECT_EQ(tab_mat.x, 1220);
    EXPECT_EQ(tab_mat.y, 254);
    const auto tab_furn = petit::gift_category_tab_center_720(petit::DailyNeighborGiftCategory::Furniture);
    EXPECT_EQ(tab_furn.x, 1220);
    EXPECT_EQ(tab_furn.y, 454);
}

void test_12_neighbor_gift_preferences_and_scoring() {
    const std::vector<std::string> all_12 = {
        "云果", "伊佐奇", "蛮蛮", "绵朵莉", "幻雪", "热贝尔",
        "多杰朗", "萨飞里", "纳蕾娜", "哈佩诺", "缇卡", "鹤玉",
    };
    for (const auto& name : all_12) {
        const auto pref = petit::lookup_neighbor_gift_preference(name);
        EXPECT_TRUE(pref.has_value());
        EXPECT_TRUE(!pref->liked_tags.empty());
        EXPECT_TRUE(!pref->disliked_tags.empty());
    }
    EXPECT_TRUE(petit::lookup_neighbor_gift_preference("棉朵莉").has_value());

    // 1. 伊佐奇忌口水生生物/鱼 -> 硬跳过 (tier = -1)
    std::vector<petit::OcrHit> fish_card = {
        {"青衣鱼", petit::Rect(580, 190, 90, 28), 0.99},
        {"水生生物·海鱼", petit::Rect(550, 240, 140, 22), 0.95},
        {"赠送", petit::Rect(639, 477, 47, 28), 0.99},
    };
    const auto fish_for_iz = petit::score_gift_card_for_neighbor("伊佐奇", fish_card, {}, true);
    EXPECT_EQ(fish_for_iz.tier, -1);

    // 2. 云果最爱苹果 -> tier = 2
    std::vector<petit::OcrHit> apple_card = {
        {"苹果", petit::Rect(580, 190, 70, 28), 0.99},
        {"树生水果", petit::Rect(560, 240, 100, 22), 0.95},
        {"赠送", petit::Rect(639, 477, 47, 28), 0.99},
    };
    const auto apple_for_yg = petit::score_gift_card_for_neighbor("云果", apple_card, {}, true);
    EXPECT_EQ(apple_for_yg.tier, 2);

    // 3. 缇卡喜爱树生水果标签 -> tier = 1
    const auto apple_for_tk = petit::score_gift_card_for_neighbor("缇卡", apple_card, {}, true);
    EXPECT_EQ(apple_for_tk.tier, 1);

    // 4. 用户自选列表始终最高优先级 -> tier = 3
    const auto custom_hit = petit::score_gift_card_for_neighbor("伊佐奇", apple_card, {"苹果"}, true);
    EXPECT_EQ(custom_hit.tier, 3);

    // 5. 缇卡讨厌杂草，绵朵莉最爱杂草
    std::vector<petit::OcrHit> weed_card = {
        {"杂草", petit::Rect(580, 190, 70, 28), 0.99},
        {"植物", petit::Rect(560, 240, 60, 22), 0.95},
        {"赠送", petit::Rect(639, 477, 47, 28), 0.99},
    };
    EXPECT_EQ(petit::score_gift_card_for_neighbor("缇卡", weed_card, {}, true).tier, -1);
    EXPECT_EQ(petit::score_gift_card_for_neighbor("绵朵莉", weed_card, {}, true).tier, 2);
}

void test_indoor_hud_house_prompts_and_black_exit_door() {
    petit::CoordMapper mapper(1280, 720);

    // 1. 进门/出门胶囊区分
    EXPECT_TRUE(petit::is_house_entry_prompt("进入云果的家", "云果"));
    EXPECT_TRUE(!petit::is_house_entry_prompt("进入云果的家", "伊佐奇"));
    EXPECT_TRUE(!petit::is_house_entry_prompt("云果", "云果"));
    EXPECT_TRUE(!petit::is_house_entry_prompt("进入游戏", ""));
    EXPECT_TRUE(petit::is_house_exit_prompt("出门"));
    EXPECT_TRUE(petit::is_house_exit_prompt("离开房屋"));
    EXPECT_TRUE(!petit::is_house_exit_prompt("关闭"));
    EXPECT_TRUE(!petit::is_house_exit_prompt("坐下"));

    // 2. 室内/室外顶栏右移特征（实机 720p 坐标验证）
    std::vector<petit::OcrHit> outdoor_top = {
        {"沐雪季", petit::Rect(781, 71, 53, 19), 0.99},
        {"活动中心", petit::Rect(857, 69, 72, 22), 0.99},
        {"星海唤舟", petit::Rect(936, 71, 72, 19), 0.99},
        {"络米足迹", petit::Rect(1104, 70, 72, 22), 0.99},
        {"背包", petit::Rect(1202, 70, 38, 21), 0.99},
    };
    EXPECT_TRUE(!petit::is_indoor_hud_hits(outdoor_top, mapper));

    std::vector<petit::OcrHit> indoor_top = {
        {"沐雪季", petit::Rect(866, 71, 51, 19), 0.99},
        {"活动中心", petit::Rect(941, 71, 68, 19), 0.99},
        {"星海唤舟", petit::Rect(1021, 71, 68, 19), 0.99},
        {"星湾", petit::Rect(1121, 71, 36, 20), 0.99},
        {"背包", petit::Rect(1204, 71, 37, 20), 0.99},
    };
    EXPECT_TRUE(petit::is_indoor_hud_hits(indoor_top, mapper));

    // 3. 黑色出口门洞视觉定位（墙面暖色背景 + 中间偏左黑色拱门洞）
    petit::Image room(1280, 720, 3, 180);
    // 两侧纯黑房外虚空（不应被误判为门洞）
    fill_rect_bgr(room, 0, 0, 120, 720, 0, 0, 0);
    fill_rect_bgr(room, 1160, 0, 120, 720, 0, 0, 0);
    // 室内黑色出口门洞：x=460..620 (中心约 540), y=180..470
    fill_rect_bgr(room, 460, 180, 160, 290, 4, 4, 4);
    const auto door_cx = petit::detect_black_exit_door_center_x(room.view(), mapper);
    EXPECT_TRUE(door_cx.has_value());
    EXPECT_TRUE(*door_cx >= 520 && *door_cx <= 560);
}

void append_le32_dn(std::vector<std::uint8_t>& buf, std::uint32_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 16u) & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 24u) & 0xFFu));
}

void append_le16_dn(std::vector<std::uint8_t>& buf, std::uint16_t v) {
    buf.push_back(static_cast<std::uint8_t>(v & 0xFFu));
    buf.push_back(static_cast<std::uint8_t>((v >> 8u) & 0xFFu));
}

petit::BackpackPrototypeBank make_neighbor_gift_test_bank() {
    auto unit = [](int axis) {
        std::array<float, 128> v{};
        v[static_cast<std::size_t>(axis)] = 1.0f;
        return v;
    };
    const std::vector<std::array<float, 128>> protos = {
        unit(0), // 0: 苹果 (Consumables)
        unit(1), // 1: 竹子 (Planting)
        unit(2), // 2: 木头 (Consumables，中立)
        unit(3), // 3: 红富士苹果 (Consumables，别名 -> 苹果)
        unit(4), // 4: 海鱼干 (Consumables，别名 -> 海鱼，伊佐奇忌口)
    };
    std::vector<std::uint8_t> bytes{'B', 'P', 'B', 'K'};
    append_le32_dn(bytes, 1u);
    append_le32_dn(bytes, static_cast<std::uint32_t>(protos.size()));
    append_le32_dn(bytes, 128u);
    append_le32_dn(bytes, 0u);
    for (const auto& r : protos) {
        for (float f : r) {
            append_le16_dn(bytes, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    petit::BackpackPrototypeBank bank;
    EXPECT_TRUE(bank.load_bank_bytes(bytes).ok());
    const char* catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 1001, "n": "苹果", "t": "Consumables", "c": 0},
            {"id": 1002, "n": "竹子", "t": "Planting", "c": 0},
            {"id": 1003, "n": "木头", "t": "Consumables", "c": 0},
            {"id": 1004, "n": "红富士苹果", "t": "Consumables", "c": 0},
            {"id": 1005, "n": "海鱼干", "t": "Consumables", "c": 0}
        ],
        "aliases": {
            "红富士苹果": "苹果",
            "海鱼干": "海鱼"
        }
    })";
    EXPECT_TRUE(bank.load_catalog_json(catalog_json).ok());
    return bank;
}

void paint_gift_slot(petit::Image& img, int row, int col, uint8_t b, uint8_t g, uint8_t r) {
    const petit::Point c = petit::gift_grid_slot_center_720(row, col);
    fill_rect_bgr(img, c.x - 20, c.y - 20, 40, 40, b, g, r);
    fill_rect_bgr(img, c.x - 8, c.y - 8, 16, 16,
                  static_cast<uint8_t>(b / 2),
                  static_cast<uint8_t>(g / 2),
                  static_cast<uint8_t>(r / 2));
}

std::array<float, 3> sample_nchw_center_rgb_dn(const float* nchw) {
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

struct GiftMockEnv {
    enum class State {
        Submenu,
        GiftOpen,
        CardOpen,
        World,
    };

    class SimClock final : public petit::IClock {
    public:
        double now = 100.0;
        double time_scale = 1.0;
        double now_s() const override { return now; }
        void sleep_s(double s) override {
            if (s > 0.0) now += s * time_scale;
        }
    };

    class MockTouch final : public petit::ITouchBackend {
    public:
        struct SwipeEvent {
            int x1 = 0;
            int y1 = 0;
            int x2 = 0;
            int y2 = 0;
            int duration_ms = 0;
        };
        std::function<void(int, int)> on_click;
        std::function<void(const SwipeEvent&)> on_swipe;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (on_click) on_click(x, y);
            return true;
        }
        bool swipe(int x1, int y1, int x2, int y2, int duration_ms, int, int) override {
            if (on_swipe) on_swipe(SwipeEvent{x1, y1, x2, y2, duration_ms});
            return true;
        }
    };

    class MockFrames final : public petit::IFrameSource {
    public:
        std::function<petit::Image()> fn;
        petit::Result<petit::Image> capture() override {
            return petit::Result<petit::Image>::success(fn());
        }
    };

    class MockOcr final : public petit::IOcrProvider {
    public:
        std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn;
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            return fn(roi);
        }
    };

    State state = State::Submenu;
    std::string neighbor = "云果";
    petit::Image grid_frame{1280, 720, 3, 220};
    std::map<std::pair<int, int>, std::string> slot_titles;
    std::vector<std::pair<int, int>> clicked_slots;
    std::vector<petit::Point> clicked_tabs;
    std::vector<MockTouch::SwipeEvent> swipes;
    std::function<void(petit::DailyNeighborGiftCategory)> on_tab_selected;
    std::function<void(const MockTouch::SwipeEvent&)> on_grid_swipe;
    std::pair<int, int> selected_slot{-1, -1};
    std::string sent_title;

    SimClock clock;
    MockTouch touch_backend;
    petit::TouchGuard touch_guard{touch_backend, petit::BackendCapability{}};
    petit::CoordMapper mapper{1280, 720};
    MockFrames frames;
    MockOcr ocr;
    petit::TaskContext ctx{};
    std::vector<petit::OcrHit> submenu_hits = {
        {"想送你礼物", petit::Rect{800, 300, 140, 36}, 0.99},
    };

    GiftMockEnv() {
        grid_frame.fill_bgr(225, 232, 238);
        frames.fn = [this]() { return grid_frame.clone(); };
        touch_backend.on_click = [this](int x, int y) {
            if (state == State::Submenu && x >= 790 && x <= 950 && y >= 290 && y <= 350) {
                state = State::GiftOpen;
                return;
            }
            if (state == State::CardOpen && x >= 630 && x <= 710 && y >= 470 && y <= 520) {
                if (const auto it = slot_titles.find(selected_slot); it != slot_titles.end()) {
                    sent_title = it->second;
                }
                state = State::World;
                return;
            }
            if (state == State::GiftOpen || state == State::CardOpen) {
                if (std::abs(x - 1212) <= 25 && std::abs(y - 45) <= 25) {
                    state = State::World;
                    return;
                }
                constexpr std::array<petit::DailyNeighborGiftCategory, 6> kAllTabs = {
                    petit::DailyNeighborGiftCategory::Consumables,
                    petit::DailyNeighborGiftCategory::Materials,
                    petit::DailyNeighborGiftCategory::Creatures,
                    petit::DailyNeighborGiftCategory::Clothing,
                    petit::DailyNeighborGiftCategory::Furniture,
                    petit::DailyNeighborGiftCategory::Other,
                };
                for (petit::DailyNeighborGiftCategory tab : kAllTabs) {
                    const petit::Point tp = petit::gift_category_tab_center_720(tab);
                    if (std::abs(x - tp.x) <= 20 && std::abs(y - tp.y) <= 20) {
                        clicked_tabs.push_back(tp);
                        selected_slot = {-1, -1};
                        state = State::GiftOpen;
                        if (on_tab_selected) on_tab_selected(tab);
                        return;
                    }
                }
                for (int r = 0; r < 4; ++r) {
                    for (int c = 0; c < 4; ++c) {
                        const petit::Point p = petit::gift_grid_slot_center_720(r, c);
                        if (std::abs(x - p.x) <= 20 && std::abs(y - p.y) <= 20) {
                            clicked_slots.emplace_back(r, c);
                            selected_slot = {r, c};
                            state = State::CardOpen;
                            return;
                        }
                    }
                }
            }
        };
        touch_backend.on_swipe = [this](const MockTouch::SwipeEvent& ev) {
            swipes.push_back(ev);
            if (on_grid_swipe) on_grid_swipe(ev);
        };
        ocr.fn = [this](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // is_gift_screen_open title_roi: {40, 10, 280, 135}
            if (roi.x <= 60 && roi.y <= 30 && roi.w <= 300) {
                if (state == State::GiftOpen || state == State::CardOpen) {
                    return {{"赠礼", petit::Rect{80, 30, 80, 30}, 0.99}};
                }
                return {};
            }
            // card_roi: {500, 165, 300, 370}
            if (roi.x >= 490 && roi.x <= 520 && roi.y >= 150 && roi.y <= 180) {
                if (state == State::CardOpen) {
                    std::vector<petit::OcrHit> hits;
                    if (const auto it = slot_titles.find(selected_slot); it != slot_titles.end()) {
                        hits.push_back({it->second, petit::Rect{580, 190, 100, 28}, 0.99});
                    }
                    hits.push_back({"赠送", petit::Rect{640, 480, 60, 28}, 0.99});
                    return hits;
                }
                return {};
            }
            // pickup_prompt ROI: {660, 240, 480, 300}（World 态直接命中友邻交互胶囊，确认赠送完成）
            if (roi.x >= 640 && roi.x <= 680 && roi.y >= 220 && roi.y <= 260) {
                if (state == State::World) {
                    return {{neighbor, petit::Rect{800, 360, 70, 28}, 0.99}};
                }
                return {};
            }
            return {};
        };
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;
    }

    int slot_click_count(int r, int c) const {
        int n = 0;
        for (const auto& sc : clicked_slots) {
            if (sc.first == r && sc.second == c) ++n;
        }
        return n;
    }
};

void test_gift_model_fast_path_rarity_guard_alias_and_fallback() {
    const auto bank = make_neighbor_gift_test_bank();

    // 1. 共享评分函数 score_gift_item_for_neighbor 与别名感知匹配
    EXPECT_EQ(petit::score_gift_item_for_neighbor("云果", "苹果", {}, true, &bank).tier, 2);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("云果", "红富士苹果", {}, true, &bank).tier, 2);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("伊佐奇", "苹果", {"红富士苹果"}, true, &bank).tier, 3);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("伊佐奇", "海鱼干", {}, true, &bank).tier, -1);

    // 2. 模型直接命中 (2,3) 最爱「苹果」，跳过前 3 个无关槽位零点击
    {
        GiftMockEnv env;
        paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 20);  // 蓝: 木头
        paint_gift_slot(env.grid_frame, 0, 1, 240, 20, 20);  // 蓝: 木头
        paint_gift_slot(env.grid_frame, 1, 0, 240, 20, 20);  // 蓝: 木头
        paint_gift_slot(env.grid_frame, 2, 3, 20, 20, 240);  // 红: 苹果 (云果最爱)
        env.slot_titles[{0, 0}] = "木头";
        env.slot_titles[{0, 1}] = "木头";
        env.slot_titles[{1, 0}] = "木头";
        env.slot_titles[{2, 3}] = "苹果";

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_neighbor_gift_test_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f}; // Normal
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
                emb[0] = 1.0f; // 苹果
            } else {
                emb[2] = 1.0f; // 木头
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = petit::DailyNeighborGiftCategory::Consumables;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "云果", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("苹果"));
        EXPECT_EQ(env.clicked_slots.size(), 1u);
        EXPECT_EQ(env.slot_click_count(2, 3), 1);
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
    }

    // 3. 品质安全护栏：炫彩（含 Gold 边界 rarity_probs[4] >= 0.25）永久拦截；非白名单金品拦截，白名单金品放行
    {
        GiftMockEnv env;
        // (0,0) 洋红 = 苹果 + Radiant (rarity_probs[4] > 0.9) -> 永不赠送
        // (0,1) 黄色 = 苹果 + Gold 但 rarity_probs[4] == 0.30 (>=0.25) -> 永不赠送
        // (0,2) 青色 = 苹果 + 纯 Gold (未在 preferred_gift_names 中) -> Pass 1 拦截
        // (1,1) 绿色 = 竹子 + Normal (云果最爱) -> 安全赠送！
        paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 240);
        paint_gift_slot(env.grid_frame, 0, 1, 20, 240, 240);
        paint_gift_slot(env.grid_frame, 0, 2, 240, 240, 20);
        paint_gift_slot(env.grid_frame, 1, 1, 20, 240, 20);
        env.slot_titles[{0, 0}] = "苹果";
        env.slot_titles[{0, 1}] = "苹果";
        env.slot_titles[{0, 2}] = "苹果";
        env.slot_titles[{1, 1}] = "竹子";

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_neighbor_gift_test_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[2] > 0.55f && rgb[1] < 0.35f) {
                // 洋红: 苹果 + Radiant
                emb[0] = 1.0f;
                quality = {-4.0f, -4.0f, -4.0f, 0.0f, 7.0f};
            } else if (rgb[0] > 0.55f && rgb[1] > 0.55f && rgb[2] < 0.35f) {
                // 黄色: 苹果 + Gold/Radiant 边界 (exp(0.35)/(exp(0.35)+exp(0.85)) ≈ 0.37 >= 0.25)
                emb[0] = 1.0f;
                quality = {-6.0f, -6.0f, -6.0f, 0.85f, 0.35f};
            } else if (rgb[1] > 0.55f && rgb[2] > 0.55f && rgb[0] < 0.35f) {
                // 青色: 苹果 + 纯 Gold (rarity_probs[4] << 0.01)
                emb[0] = 1.0f;
                quality = {-4.0f, -4.0f, -4.0f, 7.0f, -4.0f};
            } else {
                // 绿色: 竹子 + Normal
                emb[1] = 1.0f;
                quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            }
            return true;
        });

        // 未指定 preferred_gift_names -> 跳过全部 3 个炫彩/金品苹果，直达 Normal 竹子 (1,1)
        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = petit::DailyNeighborGiftCategory::Materials; // Materials 不过滤单一 tab
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "云果", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("竹子"));
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
        EXPECT_EQ(env.slot_click_count(0, 1), 0);
        EXPECT_EQ(env.slot_click_count(0, 2), 0);
        EXPECT_EQ(env.slot_click_count(1, 1), 1);

        // 显式将「苹果」列入 preferred_gift_names -> 仍跳过 Radiant(0,0) 与边界(0,1)，放行白名单 Gold(0,2)！
        GiftMockEnv env_wl;
        paint_gift_slot(env_wl.grid_frame, 0, 0, 240, 20, 240);
        paint_gift_slot(env_wl.grid_frame, 0, 1, 20, 240, 240);
        paint_gift_slot(env_wl.grid_frame, 0, 2, 240, 240, 20);
        env_wl.slot_titles[{0, 0}] = "苹果";
        env_wl.slot_titles[{0, 1}] = "苹果";
        env_wl.slot_titles[{0, 2}] = "苹果";
        cfg.preferred_gift_names = {"苹果"};
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env_wl.ctx, "云果", cfg, env_wl.submenu_hits, &bp));
        EXPECT_EQ(env_wl.sent_title, std::string("苹果"));
        EXPECT_EQ(env_wl.slot_click_count(0, 0), 0);
        EXPECT_EQ(env_wl.slot_click_count(0, 1), 0);
        EXPECT_EQ(env_wl.slot_click_count(0, 2), 1);
    }

    // 4. 别名直达 + Uncertain 逐槽回退（仅点 Uncertain，绝不点 High 非目标槽）
    {
        GiftMockEnv env_alias;
        paint_gift_slot(env_alias.grid_frame, 0, 0, 240, 20, 20); // 蓝: 木头
        paint_gift_slot(env_alias.grid_frame, 1, 2, 20, 20, 240); // 红: 红富士苹果 -> alias 苹果
        env_alias.slot_titles[{0, 0}] = "木头";
        env_alias.slot_titles[{1, 2}] = "红富士苹果";

        petit::BackpackItemRecognizer bp_alias;
        bp_alias.set_bank(make_neighbor_gift_test_bank());
        bp_alias.set_infer_hook_for_test([](const float* nchw,
                                            std::vector<float>& emb,
                                            std::vector<float>& quality,
                                            std::vector<float>& state,
                                            std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
                emb[3] = 1.0f; // 红富士苹果
            } else {
                emb[2] = 1.0f; // 木头
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = petit::DailyNeighborGiftCategory::Consumables;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env_alias.ctx, "云果", cfg, env_alias.submenu_hits, &bp_alias));
        EXPECT_EQ(env_alias.sent_title, std::string("红富士苹果"));
        EXPECT_EQ(env_alias.slot_click_count(0, 0), 0);
        EXPECT_EQ(env_alias.slot_click_count(1, 2), 1);

        // Uncertain 逐槽回退（Pass 0 自选新物品「特制点心」）
        GiftMockEnv env_unc;
        paint_gift_slot(env_unc.grid_frame, 0, 0, 240, 20, 20); // 蓝: High 木头 (跳过)
        paint_gift_slot(env_unc.grid_frame, 1, 1, 20, 240, 20); // 绿: Uncertain 新物品
        env_unc.slot_titles[{0, 0}] = "木头";
        env_unc.slot_titles[{1, 1}] = "特制点心";

        petit::BackpackItemRecognizer bp_unc;
        bp_unc.set_bank(make_neighbor_gift_test_bank());
        bp_unc.set_infer_hook_for_test([](const float* nchw,
                                          std::vector<float>& emb,
                                          std::vector<float>& quality,
                                          std::vector<float>& state,
                                          std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[2] > 0.55f && rgb[0] < 0.35f && rgb[1] < 0.35f) {
                emb[2] = 1.0f; // High 木头
            } else {
                emb[99] = 1.0f; // Uncertain
            }
            return true;
        });
        cfg.preferred_gift_names = {"特制点心"};
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env_unc.ctx, "云果", cfg, env_unc.submenu_hits, &bp_unc));
        EXPECT_EQ(env_unc.sent_title, std::string("特制点心"));
        EXPECT_EQ(env_unc.slot_click_count(0, 0), 0);
        EXPECT_EQ(env_unc.slot_click_count(1, 1), 1);
    }

    // 5. bp == nullptr 与熔断器开路时的传统逐格回退一致性
    {
        GiftMockEnv env_null;
        paint_gift_slot(env_null.grid_frame, 0, 0, 240, 20, 20);
        paint_gift_slot(env_null.grid_frame, 0, 1, 20, 20, 240);
        env_null.slot_titles[{0, 0}] = "木头";
        env_null.slot_titles[{0, 1}] = "苹果";

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = petit::DailyNeighborGiftCategory::Consumables;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env_null.ctx, "云果", cfg, env_null.submenu_hits, nullptr));
        EXPECT_EQ(env_null.sent_title, std::string("苹果"));
        EXPECT_EQ(env_null.slot_click_count(0, 0), 1);
        EXPECT_EQ(env_null.slot_click_count(0, 1), 1);

        // 推理失败返回 nullopt 时行为与 bp == nullptr 完全一致
        GiftMockEnv env_fail;
        paint_gift_slot(env_fail.grid_frame, 0, 0, 240, 20, 20);
        paint_gift_slot(env_fail.grid_frame, 0, 1, 20, 20, 240);
        env_fail.slot_titles[{0, 0}] = "木头";
        env_fail.slot_titles[{0, 1}] = "苹果";

        petit::BackpackItemRecognizer fail_bp;
        fail_bp.set_bank(make_neighbor_gift_test_bank());
        fail_bp.set_infer_hook_for_test([](const float*, std::vector<float>&, std::vector<float>&,
                                           std::vector<float>&, std::string& err) {
            err = "infer_fail";
            return false;
        });
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env_fail.ctx, "云果", cfg, env_fail.submenu_hits, &fail_bp));
        EXPECT_EQ(env_fail.sent_title, std::string("苹果"));
        EXPECT_EQ(env_fail.slot_click_count(0, 0), 1);
        EXPECT_EQ(env_fail.slot_click_count(0, 1), 1);
    }
}

void test_new04_liked_tag_enrichment_and_pass1_neutral_fallback() {
    auto unit = [](int axis) {
        std::array<float, 128> v{};
        v[static_cast<std::size_t>(axis)] = 1.0f;
        return v;
    };
    const std::vector<std::array<float, 128>> protos = {
        unit(0),  // 0: 苹果
        unit(1),  // 1: 草莓
        unit(2),  // 2: 虹鳟 (无"鱼"字淡水鱼)
        unit(3),  // 3: 梭子蟹 (带 meat_dish + crab + any_seafood)
        unit(4),  // 4: 白百合 (flower)
        unit(5),  // 5: 番茄 (tomato)
        unit(6),  // 6: 辣椒 (chili)
        unit(7),  // 7: 菠萝 (pineapple)
        unit(8),  // 8: 虎斑蝶 (butterfly)
        unit(9),  // 9: 黄金蝶鱼 (butterflyfish, NOT butterfly)
        unit(10), // 10: 麋鹿鬼艳锹 (beetle)
        unit(11), // 11: 弧丽金龟 (beetle)
        unit(12), // 12: 木头 (Consumables, neutral)
        unit(13), // 13: 云朵奶茶 (Consumables, detail-card-only tag: 饮品)
        unit(14), // 14: 螳螂 (Creatures, neutral)
    };
    std::vector<std::uint8_t> bytes{'B', 'P', 'B', 'K'};
    append_le32_dn(bytes, 1u);
    append_le32_dn(bytes, static_cast<std::uint32_t>(protos.size()));
    append_le32_dn(bytes, 128u);
    append_le32_dn(bytes, 0u);
    for (const auto& r : protos) {
        for (float f : r) {
            append_le16_dn(bytes, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    petit::BackpackPrototypeBank bank;
    EXPECT_TRUE(bank.load_bank_bytes(bytes).ok());
    const char* catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 30161, "n": "苹果", "t": "Consumables", "c": 0},
            {"id": 120110, "n": "草莓", "t": "Consumables", "c": 0},
            {"id": 41003, "n": "虹鳟", "t": "Creatures", "c": 0},
            {"id": 43065, "n": "梭子蟹", "t": "Creatures", "c": 0},
            {"id": 50195, "n": "白百合", "t": "Planting", "c": 0},
            {"id": 30220, "n": "番茄", "t": "Planting", "c": 0},
            {"id": 120082, "n": "辣椒", "t": "Planting", "c": 0},
            {"id": 120054, "n": "菠萝", "t": "Planting", "c": 0},
            {"id": 44001, "n": "虎斑蝶", "t": "Creatures", "c": 0},
            {"id": 41299, "n": "黄金蝶鱼", "t": "Creatures", "c": 0},
            {"id": 44010, "n": "麋鹿鬼艳锹", "t": "Creatures", "c": 0},
            {"id": 44011, "n": "弧丽金龟", "t": "Creatures", "c": 0},
            {"id": 1003, "n": "木头", "t": "Consumables", "c": 0},
            {"id": 2010999, "n": "云朵奶茶", "t": "Consumables", "c": 0},
            {"id": 44020, "n": "螳螂", "t": "Creatures", "c": 0}
        ],
        "ingredient_tokens": {
            "any_fruit": ["苹果", "草莓", "菠萝"],
            "apple": ["苹果"],
            "any_fish": ["虹鳟", "黄金蝶鱼"],
            "freshwater_fish": ["虹鳟"],
            "sea_fish": ["黄金蝶鱼"],
            "any_seafood": ["梭子蟹"],
            "crab": ["梭子蟹"],
            "meat_dish": ["虹鳟", "梭子蟹"],
            "flower": ["白百合"],
            "tomato": ["番茄"],
            "chili": ["辣椒"],
            "pineapple": ["菠萝"]
        }
    })";
    EXPECT_TRUE(bank.load_catalog_json(catalog_json).ok());

    // 1. Layer A：水果/树生水果、鱼/海鲜、花/番茄/辣椒/菠萝、蝴蝶(排蝶鱼与饰品)、甲虫(排雕像)
    //    且严禁将 raw meat_dish 映射为「荤菜」
    EXPECT_EQ(petit::score_gift_item_for_neighbor("蛮蛮", "苹果", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("蛮蛮", "草莓", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("缇卡", "苹果", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("伊佐奇", "虹鳟", {}, true, &bank).tier, -1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("鹤玉", "虹鳟", {}, true, &bank).tier, -1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("多杰朗", "梭子蟹", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("绵朵莉", "梭子蟹", {}, true, &bank).tier, -1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("幻雪", "梭子蟹", {}, true, &bank).tier, -1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("热贝尔", "梭子蟹", {}, true, &bank).tier, 0); // 不得误判荤菜
    EXPECT_EQ(petit::score_gift_item_for_neighbor("热贝尔", "虹鳟", {}, true, &bank).tier, 0);   // 不得误判荤菜
    EXPECT_EQ(petit::score_gift_item_for_neighbor("绵朵莉", "白百合", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("绵朵莉", "番茄", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("蛮蛮", "辣椒", {}, true, &bank).tier, -1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("幻雪", "菠萝", {}, true, &bank).tier, -1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("幻雪", "虎斑蝶", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("幻雪", "黄金蝶鱼", {}, true, &bank).tier, 0);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("幻雪", "琉璃小灰蝶挂画", {}, true, &bank).tier, 0);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("伊佐奇", "麋鹿鬼艳锹", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("伊佐奇", "弧丽金龟", {}, true, &bank).tier, 1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("多杰朗", "麋鹿鬼艳锹", {}, true, &bank).tier, -1);
    EXPECT_EQ(petit::score_gift_item_for_neighbor("多杰朗", "木大兜丸像", {}, true, &bank).tier, 0);

    // 2. Layer B：页面全为 High tier==0 槽（含 1 个 Radiant 屏蔽槽）时，Pass 1 补查非屏蔽中立槽详情卡，
    //    发现仅在卡片标签中出现的「饮品」（纳蕾娜喜爱），跳过 Radiant 且成功赠送「云朵奶茶」。
    {
        GiftMockEnv env;
        env.neighbor = "纳蕾娜";
        paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 240); // 洋红: Radiant 云朵奶茶 (必须永不点击!)
        paint_gift_slot(env.grid_frame, 0, 1, 240, 20, 20);  // 蓝: Normal 木头 (tier==0)
        paint_gift_slot(env.grid_frame, 0, 2, 20, 240, 20);  // 绿: Normal 云朵奶茶 (离线 tier==0，详情卡含「饮品」!)
        env.slot_titles[{0, 0}] = "云朵奶茶";
        env.slot_titles[{0, 1}] = "木头";
        env.slot_titles[{0, 2}] = "云朵奶茶";

        auto base_ocr = env.ocr.fn;
        env.ocr.fn = [&, base_ocr](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            auto hits = base_ocr(roi);
            if (env.state == GiftMockEnv::State::CardOpen &&
                roi.x >= 490 && roi.x <= 520 && roi.y >= 150 && roi.y <= 180 &&
                env.selected_slot == std::make_pair(0, 2)) {
                hits.push_back({"饮品", petit::Rect{580, 240, 70, 24}, 0.98});
            }
            return hits;
        };

        petit::BackpackItemRecognizer bp;
        petit::BackpackPrototypeBank bp_bank;
        EXPECT_TRUE(bp_bank.load_bank_bytes(bytes).ok());
        EXPECT_TRUE(bp_bank.load_catalog_json(catalog_json).ok());
        bp.set_bank(std::move(bp_bank));
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[2] > 0.55f && rgb[1] < 0.35f) {
                emb[13] = 1.0f; // 洋红: Radiant 云朵奶茶
                quality = {-4.0f, -4.0f, -4.0f, 0.0f, 7.0f};
            } else if (rgb[1] > 0.55f && rgb[0] < 0.35f && rgb[2] < 0.35f) {
                emb[13] = 1.0f; // 绿: Normal 云朵奶茶
                quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            } else {
                emb[12] = 1.0f; // 蓝: Normal 木头
                quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = petit::DailyNeighborGiftCategory::Consumables;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "纳蕾娜", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("云朵奶茶"));
        EXPECT_EQ(env.slot_click_count(0, 0), 0); // Radiant 绝不点击
        EXPECT_TRUE(env.slot_click_count(0, 2) >= 1);
    }

    // 3. Layer A 命中 offline liked (tier==1) 时保持 0-click 跳过无关中立槽（幻雪直达「虎斑蝶」）
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 20); // 蓝: 螳螂 (Creatures neutral)
        paint_gift_slot(env.grid_frame, 1, 2, 20, 20, 240); // 红: 虎斑蝶 (幻雪 liked: 蝴蝶)
        env.slot_titles[{0, 0}] = "螳螂";
        env.slot_titles[{1, 2}] = "虎斑蝶";

        petit::BackpackItemRecognizer bp;
        petit::BackpackPrototypeBank bp_bank;
        EXPECT_TRUE(bp_bank.load_bank_bytes(bytes).ok());
        EXPECT_TRUE(bp_bank.load_catalog_json(catalog_json).ok());
        bp.set_bank(std::move(bp_bank));
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
                emb[8] = 1.0f; // 虎斑蝶
            } else {
                emb[14] = 1.0f; // 螳螂 (Creatures)
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = petit::DailyNeighborGiftCategory::Creatures;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("虎斑蝶"));
        EXPECT_EQ(env.slot_click_count(0, 0), 0); // 0-click 快路径未受损
        EXPECT_EQ(env.slot_click_count(1, 2), 1);
    }
}

petit::BackpackPrototypeBank make_extended_neighbor_gift_bank() {
    auto unit = [](int axis) {
        std::array<float, 128> v{};
        v[static_cast<std::size_t>(axis)] = 1.0f;
        return v;
    };
    const std::vector<std::array<float, 128>> protos = {
        unit(0), // 0: 碧璃水景潭 (Furniture，幻雪最爱)
        unit(1), // 1: 星野之境礼服裙 (Clothes，幻雪最爱)
        unit(2), // 2: 纪念徽章 (Other，中立)
        unit(3), // 3: 古典挂钟 (Furniture，含「古典」，热贝尔忌口)
        unit(4), // 4: 古典斗篷 (Clothes，含「古典」，热贝尔忌口)
        unit(5), // 5: 塑料袋 (Other，含「塑料」，热贝尔忌口)
        unit(6), // 6: 暖黄新草盆栽 (Furniture，预算家具目标)
    };
    std::vector<std::uint8_t> bytes{'B', 'P', 'B', 'K'};
    append_le32_dn(bytes, 1u);
    append_le32_dn(bytes, static_cast<std::uint32_t>(protos.size()));
    append_le32_dn(bytes, 128u);
    append_le32_dn(bytes, 0u);
    for (const auto& r : protos) {
        for (float f : r) {
            append_le16_dn(bytes, petit::BackpackPrototypeBank::fp32_to_fp16(f));
        }
    }
    petit::BackpackPrototypeBank bank;
    EXPECT_TRUE(bank.load_bank_bytes(bytes).ok());
    const char* catalog_json = R"({
        "version": 1,
        "items": [
            {"id": 2001, "n": "碧璃水景潭", "t": "Furniture", "c": 0},
            {"id": 2002, "n": "星野之境礼服裙", "t": "Clothes", "c": 0},
            {"id": 2003, "n": "纪念徽章", "t": "Other", "c": 0},
            {"id": 2004, "n": "古典挂钟", "t": "Furniture", "c": 0},
            {"id": 2005, "n": "古典斗篷", "t": "Clothes", "c": 0},
            {"id": 2006, "n": "塑料袋", "t": "Other", "c": 0},
            {"id": 2007, "n": "暖黄新草盆栽", "t": "Furniture", "c": 0}
        ]
    })";
    EXPECT_TRUE(bank.load_catalog_json(catalog_json).ok());
    return bank;
}

void paint_full_page_uniform(GiftMockEnv& env,
                             int page_parity,
                             uint8_t slot_b,
                             uint8_t slot_g,
                             uint8_t slot_r,
                             const std::string& title) {
    if ((page_parity & 1) == 0) {
        env.grid_frame.fill_bgr(225, 232, 238);
    } else {
        env.grid_frame.fill_bgr(205, 212, 218);
    }
    env.slot_titles.clear();
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) {
            paint_gift_slot(env.grid_frame, r, c, slot_b, slot_g, slot_r);
            env.slot_titles[{r, c}] = title;
        }
    }
}

void test_gift_tab_ordering_extended_categories_and_rarity_guard() {
    using Cat = petit::DailyNeighborGiftCategory;

    // 1. 显式配置解析与标定坐标校验（家具/服装/其他）
    EXPECT_EQ(petit::DailyNeighborConfig::from_json(R"({"gift_category":"furniture"})").gift_category, Cat::Furniture);
    EXPECT_EQ(petit::DailyNeighborConfig::from_json(R"({"gift_category":"clothing"})").gift_category, Cat::Clothing);
    EXPECT_EQ(petit::DailyNeighborConfig::from_json(R"({"gift_category":"other"})").gift_category, Cat::Other);

    const auto pt_furn = petit::gift_category_tab_center_720(Cat::Furniture);
    const auto pt_cloth = petit::gift_category_tab_center_720(Cat::Clothing);
    const auto pt_other = petit::gift_category_tab_center_720(Cat::Other);
    EXPECT_EQ(pt_furn.x, 1220);
    EXPECT_EQ(pt_furn.y, 454);
    EXPECT_EQ(pt_cloth.x, 1220);
    EXPECT_EQ(pt_cloth.y, 387);
    EXPECT_EQ(pt_other.x, 1220);
    EXPECT_EQ(pt_other.y, 521);

    // 2. build_gift_tab_order：Auto 包含家具/服装/其他，显式分类精确收敛到单一页签
    const auto auto_yg = petit::build_gift_tab_order("云果", Cat::Auto);
    EXPECT_EQ(auto_yg.size(), 6u);
    EXPECT_EQ(auto_yg[0], Cat::Materials);
    EXPECT_EQ(auto_yg[1], Cat::Consumables);
    EXPECT_EQ(auto_yg[2], Cat::Creatures);
    EXPECT_EQ(auto_yg[3], Cat::Furniture);
    EXPECT_EQ(auto_yg[4], Cat::Clothing);
    EXPECT_EQ(auto_yg[5], Cat::Other);

    const auto auto_hx = petit::build_gift_tab_order("幻雪", Cat::Auto);
    EXPECT_EQ(auto_hx.size(), 6u);
    EXPECT_EQ(auto_hx[0], Cat::Creatures);
    EXPECT_EQ(auto_hx[1], Cat::Materials);
    EXPECT_EQ(auto_hx[2], Cat::Consumables);
    EXPECT_EQ(auto_hx[3], Cat::Furniture);
    EXPECT_EQ(auto_hx[4], Cat::Clothing);
    EXPECT_EQ(auto_hx[5], Cat::Other);

    const auto only_furn = petit::build_gift_tab_order("幻雪", Cat::Furniture);
    EXPECT_EQ(only_furn.size(), 1u);
    EXPECT_EQ(only_furn[0], Cat::Furniture);

    const auto only_cloth = petit::build_gift_tab_order("幻雪", Cat::Clothing);
    EXPECT_EQ(only_cloth.size(), 1u);
    EXPECT_EQ(only_cloth[0], Cat::Clothing);

    const auto only_other = petit::build_gift_tab_order("云果", Cat::Other);
    EXPECT_EQ(only_other.size(), 1u);
    EXPECT_EQ(only_other[0], Cat::Other);

    // 3. Auto 模式无自选列表时直达家具页签 (1220,454)，且全程硬拦截炫彩与非白名单金品
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        env.on_tab_selected = [&](Cat tab) {
            env.grid_frame.fill_bgr(225, 232, 238);
            env.slot_titles.clear();
            if (tab == Cat::Furniture) {
                paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 240); // 洋红: 炫彩碧璃水景潭 -> 拦截
                paint_gift_slot(env.grid_frame, 0, 1, 240, 240, 20); // 青色: 非白名单金品碧璃水景潭 -> 拦截
                paint_gift_slot(env.grid_frame, 1, 2, 20, 240, 20);  // 绿色: 普通品质碧璃水景潭 -> 安全赠送
                env.slot_titles[{0, 0}] = "碧璃水景潭";
                env.slot_titles[{0, 1}] = "碧璃水景潭";
                env.slot_titles[{1, 2}] = "碧璃水景潭";
            }
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            emb[0] = 1.0f; // 碧璃水景潭
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[2] > 0.55f && rgb[1] < 0.35f) {
                quality = {-4.0f, -4.0f, -4.0f, 0.0f, 7.0f}; // Radiant
            } else if (rgb[1] > 0.55f && rgb[2] > 0.55f && rgb[0] < 0.35f) {
                quality = {-4.0f, -4.0f, -4.0f, 7.0f, -4.0f}; // Gold
            } else {
                quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f}; // Normal
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Auto;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("碧璃水景潭"));
        EXPECT_EQ(env.clicked_tabs.size(), 4u);
        EXPECT_EQ(env.clicked_tabs[3].x, 1220);
        EXPECT_EQ(env.clicked_tabs[3].y, 454);
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
        EXPECT_EQ(env.slot_click_count(0, 1), 0);
        EXPECT_EQ(env.slot_click_count(1, 2), 1);
    }

    // 4. 显式选择 Clothing (1220,387) 与 Other (1220,521) 页签并保持炫彩/金品护栏
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        env.on_tab_selected = [&](Cat tab) {
            env.grid_frame.fill_bgr(225, 232, 238);
            env.slot_titles.clear();
            if (tab == Cat::Clothing) {
                paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 240); // Radiant 拦截
                paint_gift_slot(env.grid_frame, 0, 1, 240, 240, 20); // Gold 拦截
                paint_gift_slot(env.grid_frame, 2, 0, 20, 240, 20);  // Normal 放行
                env.slot_titles[{0, 0}] = "星野之境礼服裙";
                env.slot_titles[{0, 1}] = "星野之境礼服裙";
                env.slot_titles[{2, 0}] = "星野之境礼服裙";
            }
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            emb[1] = 1.0f; // 星野之境礼服裙
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[2] > 0.55f && rgb[1] < 0.35f) {
                quality = {-4.0f, -4.0f, -4.0f, 0.0f, 7.0f};
            } else if (rgb[1] > 0.55f && rgb[2] > 0.55f && rgb[0] < 0.35f) {
                quality = {-4.0f, -4.0f, -4.0f, 7.0f, -4.0f};
            } else {
                quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Clothing;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("星野之境礼服裙"));
        EXPECT_EQ(env.clicked_tabs.size(), 1u);
        EXPECT_EQ(env.clicked_tabs[0].x, 1220);
        EXPECT_EQ(env.clicked_tabs[0].y, 387);
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
        EXPECT_EQ(env.slot_click_count(0, 1), 0);
        EXPECT_EQ(env.slot_click_count(2, 0), 1);
    }

    {
        GiftMockEnv env;
        env.neighbor = "云果";
        env.on_tab_selected = [&](Cat tab) {
            env.grid_frame.fill_bgr(225, 232, 238);
            env.slot_titles.clear();
            if (tab == Cat::Other) {
                paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 240); // Radiant 拦截
                paint_gift_slot(env.grid_frame, 0, 1, 240, 240, 20); // Gold 拦截
                paint_gift_slot(env.grid_frame, 0, 2, 20, 240, 20);  // Normal 放行
                env.slot_titles[{0, 0}] = "纪念徽章";
                env.slot_titles[{0, 1}] = "纪念徽章";
                env.slot_titles[{0, 2}] = "纪念徽章";
            }
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            emb[2] = 1.0f; // 纪念徽章
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[2] > 0.55f && rgb[1] < 0.35f) {
                quality = {-4.0f, -4.0f, -4.0f, 0.0f, 7.0f};
            } else if (rgb[1] > 0.55f && rgb[2] > 0.55f && rgb[0] < 0.35f) {
                quality = {-4.0f, -4.0f, -4.0f, 7.0f, -4.0f};
            } else {
                quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Other;
        cfg.prefer_favorite_gift = false;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "云果", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("纪念徽章"));
        EXPECT_EQ(env.clicked_tabs.size(), 1u);
        EXPECT_EQ(env.clicked_tabs[0].x, 1220);
        EXPECT_EQ(env.clicked_tabs[0].y, 521);
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
        EXPECT_EQ(env.slot_click_count(0, 1), 0);
        EXPECT_EQ(env.slot_click_count(0, 2), 1);
    }
}

void test_pr1887_scroll_caps_and_stagnant_grid_retry_accounting() {
    using Cat = petit::DailyNeighborGiftCategory;
    using Filter = petit::GiftGridFilterScope;
    using Mode = petit::GiftScrollBudgetMode;

    // 1. 纯预算计算校验（标准 3 页/60s、子分类 5 次下滑/12s/105s、全部未筛选家具 30 次下滑/45s/105s）
    const auto std_budget = petit::compute_gift_scroll_budget(Cat::Materials, Filter::All, Mode::Standard);
    EXPECT_EQ(std_budget.scroll_limit, petit::kMaxGiftGridPages - 1);
    EXPECT_EQ(std_budget.item_timeout_s, petit::kGiftBaseTimeoutS);
    EXPECT_EQ(std_budget.total_timeout_s, petit::kGiftBaseTimeoutS);

    const auto filter_budget = petit::compute_gift_scroll_budget(Cat::Furniture, Filter::Subcategory, Mode::ExtendedBudget);
    EXPECT_EQ(filter_budget.scroll_limit, petit::kBudgetFilterScrolls);
    EXPECT_EQ(filter_budget.item_timeout_s, petit::kBudgetItemTimeoutS);
    EXPECT_EQ(filter_budget.total_timeout_s, petit::kGiftBaseTimeoutS + petit::kBudgetAllTimeoutS);

    const auto all_furn_budget = petit::compute_gift_scroll_budget(Cat::Furniture, Filter::All, Mode::ExtendedBudget);
    EXPECT_EQ(all_furn_budget.scroll_limit, petit::kBudgetAllScrolls);
    EXPECT_EQ(all_furn_budget.item_timeout_s, petit::kBudgetAllTimeoutS);
    EXPECT_EQ(all_furn_budget.total_timeout_s, petit::kGiftBaseTimeoutS + petit::kBudgetAllTimeoutS);

    const auto all_cloth_budget = petit::compute_gift_scroll_budget(Cat::Clothing, Filter::All, Mode::ExtendedBudget);
    EXPECT_EQ(all_cloth_budget.scroll_limit, petit::kBudgetAllScrolls);
    EXPECT_EQ(all_cloth_budget.item_timeout_s, petit::kBudgetAllTimeoutS);

    // 2. 纯状态机验证 5/30 上限与 page==1 停滞重试扣减（重试消耗 1 次 remaining_scrolls，总滑动次数严格等于上限）
    for (const auto& budget : std::array{filter_budget, all_furn_budget}) {
        for (bool trigger_retry : std::array{false, true}) {
            auto st = petit::GiftGridScrollState::start(budget, 0.0, budget.total_timeout_s);
            int pages_scanned = 0;
            int total_scrolls = 0;
            while (st.can_scan_current_page(0.0)) {
                ++pages_scanned;
                if (!st.try_consume_next_scroll(0.0)) break;
                ++total_scrolls;
                if (trigger_retry && total_scrolls == 1) {
                    EXPECT_EQ(st.page, 1);
                    EXPECT_EQ(st.remaining_scrolls, budget.scroll_limit - 1);
                    EXPECT_TRUE(st.try_consume_stagnant_page1_retry(true, 0.0));
                    EXPECT_EQ(st.remaining_scrolls, budget.scroll_limit - 2);
                    // page==1 重试仅允许一次
                    EXPECT_TRUE(!st.try_consume_stagnant_page1_retry(true, 0.0));
                    ++total_scrolls;
                }
            }
            EXPECT_EQ(total_scrolls, budget.scroll_limit);
            EXPECT_EQ(pages_scanned, trigger_retry ? budget.scroll_limit : (budget.scroll_limit + 1));
            EXPECT_EQ(st.remaining_scrolls, 0);
            EXPECT_EQ(st.stagnant_retry_used, trigger_retry);
        }
    }

    // 非满底行及 page>=2 均不得触发停滞偏移重试
    {
        auto st = petit::GiftGridScrollState::start(filter_budget, 0.0, filter_budget.total_timeout_s);
        EXPECT_TRUE(st.try_consume_next_scroll(0.0));
        EXPECT_EQ(st.page, 1);
        EXPECT_EQ(st.remaining_scrolls, 4);
        EXPECT_TRUE(!st.try_consume_stagnant_page1_retry(false, 0.0));
        EXPECT_EQ(st.remaining_scrolls, 4);

        EXPECT_TRUE(st.try_consume_next_scroll(0.0));
        EXPECT_EQ(st.page, 2);
        EXPECT_EQ(st.remaining_scrolls, 3);
        EXPECT_TRUE(!st.try_consume_stagnant_page1_retry(true, 0.0));
        EXPECT_EQ(st.remaining_scrolls, 3);
    }

    // 3. 端到端家具全量 30 次下滑（31 页、每页满 16 槽 = 496 槽）找到末页「暖黄新草盆栽」
    {
        GiftMockEnv env;
        env.neighbor = "热贝尔";
        int cur_page = 0;
        auto render_page = [&](int p) {
            paint_full_page_uniform(env, p, 240, 20, 20, "古典挂钟");
            if (p == 30) {
                paint_gift_slot(env.grid_frame, 3, 3, 20, 20, 240); // 红: 暖黄新草盆栽
                env.slot_titles[{3, 3}] = "暖黄新草盆栽";
            }
        };
        env.on_tab_selected = [&](Cat) {
            cur_page = 0;
            render_page(0);
        };
        env.on_grid_swipe = [&](const GiftMockEnv::MockTouch::SwipeEvent&) {
            ++cur_page;
            render_page(cur_page);
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
                emb[6] = 1.0f; // 暖黄新草盆栽
            } else {
                emb[3] = 1.0f; // 古典挂钟
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Furniture;
        cfg.preferred_gift_names = {"暖黄新草盆栽"};
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "热贝尔", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("暖黄新草盆栽"));
        EXPECT_EQ(env.swipes.size(), 30u);
        for (const auto& sw : env.swipes) {
            EXPECT_EQ(sw.x1, 1000);
        }
    }

    // 4. 端到端 page==1 停滞偏移重试计入 30 次上限（第 1 滑停滞 -> 第 2 滑左偏 915 重试 -> 共 30 滑到达第 30 页）
    {
        GiftMockEnv env;
        env.neighbor = "热贝尔";
        int cur_page = 0;
        auto render_page = [&](int p) {
            paint_full_page_uniform(env, p, 240, 20, 20, "古典挂钟");
            if (p == 29) {
                paint_gift_slot(env.grid_frame, 3, 2, 20, 20, 240);
                env.slot_titles[{3, 2}] = "暖黄新草盆栽";
            }
        };
        env.on_tab_selected = [&](Cat) {
            cur_page = 0;
            render_page(0);
        };
        env.on_grid_swipe = [&](const GiftMockEnv::MockTouch::SwipeEvent&) {
            // 首次正常滑屏模拟命中浮层未移动画面，迫使执行左偏重试滑屏并计入总预算
            if (env.swipes.size() == 1u) {
                return;
            }
            ++cur_page;
            render_page(cur_page);
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[0] > 0.55f && rgb[1] < 0.35f && rgb[2] < 0.35f) {
                emb[6] = 1.0f;
            } else {
                emb[3] = 1.0f;
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Furniture;
        cfg.preferred_gift_names = {"暖黄新草盆栽"};
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "热贝尔", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.sent_title, std::string("暖黄新草盆栽"));
        EXPECT_EQ(env.swipes.size(), 30u);
        EXPECT_EQ(env.swipes[0].x1, 1000);
        EXPECT_EQ(env.swipes[1].x1, 915);
        EXPECT_EQ(env.swipes[2].x1, 1000);
        EXPECT_EQ(env.swipes[29].x1, 1000);
    }

    // 5. 端到端 Other 页签严格受 5 次下滑（6 页）子分类上限约束
    {
        GiftMockEnv env;
        env.neighbor = "热贝尔";
        int cur_page = 0;
        env.on_tab_selected = [&](Cat) {
            cur_page = 0;
            paint_full_page_uniform(env, 0, 240, 20, 20, "塑料袋");
        };
        env.on_grid_swipe = [&](const GiftMockEnv::MockTouch::SwipeEvent&) {
            ++cur_page;
            paint_full_page_uniform(env, cur_page, 240, 20, 20, "塑料袋");
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float*,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            emb.assign(128u, 0.0f);
            emb[5] = 1.0f; // 塑料袋（热贝尔忌口）
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Other;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "热贝尔", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.swipes.size(), 5u);
    }

    // 6. 传统逐格 OCR 路径验证旧 36 格硬上限已移除：家具第 4 页（>36 格）目标仍能正常送出
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        env.clock.time_scale = 0.2;
        int cur_page = 0;
        auto render_legacy_page = [&](int p) {
            paint_full_page_uniform(env, p, 240, 20, 20, "菠萝");
            if (p == 3) {
                env.slot_titles[{2, 2}] = "碧璃水景潭";
            }
        };
        env.on_tab_selected = [&](Cat) {
            cur_page = 0;
            render_legacy_page(0);
        };
        env.on_grid_swipe = [&](const GiftMockEnv::MockTouch::SwipeEvent&) {
            ++cur_page;
            render_legacy_page(cur_page);
        };

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Furniture;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, nullptr));
        EXPECT_EQ(env.sent_title, std::string("碧璃水景潭"));
        EXPECT_EQ(env.swipes.size(), 3u);
        EXPECT_TRUE(env.clicked_slots.size() > 36u);
    }
}

void test_pr1887_item_and_total_deadlines_stop_early() {
    using Cat = petit::DailyNeighborGiftCategory;
    using Filter = petit::GiftGridFilterScope;
    using Mode = petit::GiftScrollBudgetMode;

    // 1. 纯状态机单品类（12s/45s）与总时长（60s/105s）截止线精确校验
    {
        const auto sub_budget = petit::compute_gift_scroll_budget(Cat::Furniture, Filter::Subcategory, Mode::ExtendedBudget);
        auto st12 = petit::GiftGridScrollState::start(sub_budget, 100.0, 205.0);
        EXPECT_EQ(st12.effective_deadline_s(), 112.0);
        EXPECT_TRUE(st12.can_scan_current_page(111.99));
        EXPECT_TRUE(!st12.can_scan_current_page(112.0));
        EXPECT_TRUE(!st12.try_consume_next_scroll(112.0));
        EXPECT_TRUE(!st12.try_consume_stagnant_page1_retry(true, 112.0));

        const auto all_budget = petit::compute_gift_scroll_budget(Cat::Furniture, Filter::All, Mode::ExtendedBudget);
        auto st45 = petit::GiftGridScrollState::start(all_budget, 100.0, 205.0);
        EXPECT_EQ(st45.effective_deadline_s(), 145.0);
        EXPECT_TRUE(st45.can_scan_current_page(144.99));
        EXPECT_TRUE(!st45.can_scan_current_page(145.0));

        const auto std_budget = petit::compute_gift_scroll_budget(Cat::Materials, Filter::All, Mode::Standard);
        auto st60 = petit::GiftGridScrollState::start(std_budget, 100.0, 160.0);
        EXPECT_EQ(st60.effective_deadline_s(), 160.0);
        EXPECT_TRUE(st60.can_scan_current_page(159.99));
        EXPECT_TRUE(!st60.can_scan_current_page(160.0));

        // 晚开始的 45s 页签必须被 105s 总截止线夹紧
        auto st105_clamped = petit::GiftGridScrollState::start(all_budget, 180.0, 205.0);
        EXPECT_EQ(st105_clamped.effective_deadline_s(), 205.0);
        EXPECT_TRUE(st105_clamped.can_scan_current_page(204.99));
        EXPECT_TRUE(!st105_clamped.can_scan_current_page(205.0));
    }

    // 2. 端到端 12s 单品类超时在 Other 页签滑满 5 次前提前收敛
    {
        GiftMockEnv env;
        env.neighbor = "热贝尔";
        int cur_page = 0;
        double last_swipe_s = 0.0;
        env.on_tab_selected = [&](Cat) {
            cur_page = 0;
            paint_full_page_uniform(env, 0, 240, 20, 20, "塑料袋");
        };
        env.on_grid_swipe = [&](const GiftMockEnv::MockTouch::SwipeEvent&) {
            env.clock.now += 4.0;
            last_swipe_s = env.clock.now;
            ++cur_page;
            paint_full_page_uniform(env, cur_page, 240, 20, 20, "塑料袋");
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float*,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            emb.assign(128u, 0.0f);
            emb[5] = 1.0f;
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Other;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "热贝尔", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.swipes.size(), 3u);
        EXPECT_TRUE(last_swipe_s < 120.0);
    }

    // 3. 端到端 45s 单品类超时在 Furniture 页签滑满 30 次前提前收敛
    {
        GiftMockEnv env;
        env.neighbor = "热贝尔";
        int cur_page = 0;
        double last_swipe_s = 0.0;
        env.on_tab_selected = [&](Cat) {
            cur_page = 0;
            paint_full_page_uniform(env, 0, 240, 20, 20, "古典挂钟");
        };
        env.on_grid_swipe = [&](const GiftMockEnv::MockTouch::SwipeEvent&) {
            env.clock.now += 10.0;
            last_swipe_s = env.clock.now;
            ++cur_page;
            paint_full_page_uniform(env, cur_page, 240, 20, 20, "古典挂钟");
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float*,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            emb.assign(128u, 0.0f);
            emb[3] = 1.0f;
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Furniture;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "热贝尔", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(env.swipes.size(), 5u);
        EXPECT_TRUE(last_swipe_s >= 145.0 && last_swipe_s < 165.0);
    }

    // 4. 端到端 60s 标准总超时在纯 Materials 页签提早结束（不得扩展至 105s）
    {
        GiftMockEnv env;
        env.neighbor = "热贝尔";
        env.clock.time_scale = 8.0;
        env.on_tab_selected = [&](Cat) {
            paint_full_page_uniform(env, 0, 240, 20, 20, "塑料袋");
        };

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Materials;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "热贝尔", cfg, env.submenu_hits, nullptr));
        EXPECT_TRUE(env.clicked_slots.size() > 0u && env.clicked_slots.size() < 16u);
        EXPECT_TRUE(env.swipes.empty());
        // 含进场 9.2s 与关闭收口，总时钟远低于 105s 扩展上限
        EXPECT_TRUE(env.clock.now < 195.0);
    }

    // 5. 端到端 105s 扩展总超时在 Auto 多页签扫描中先于 Furniture/Clothing 45s 切页、后于 105s 跳过 Other
    {
        GiftMockEnv env;
        env.neighbor = "热贝尔";
        Cat active_tab = Cat::Materials;
        int cur_page = 0;
        int furn_swipes = 0;
        int cloth_swipes = 0;
        double last_swipe_s = 0.0;
        env.on_tab_selected = [&](Cat tab) {
            active_tab = tab;
            cur_page = 0;
            if (tab == Cat::Furniture) {
                paint_full_page_uniform(env, 0, 240, 20, 20, "古典挂钟");
            } else if (tab == Cat::Clothing) {
                paint_full_page_uniform(env, 0, 20, 240, 20, "古典斗篷");
            } else {
                env.grid_frame.fill_bgr(225, 232, 238);
                env.slot_titles.clear();
            }
        };
        env.on_grid_swipe = [&](const GiftMockEnv::MockTouch::SwipeEvent&) {
            if (active_tab == Cat::Furniture) {
                ++furn_swipes;
                env.clock.now += 10.0;
                last_swipe_s = env.clock.now;
                ++cur_page;
                paint_full_page_uniform(env, cur_page, 240, 20, 20, "古典挂钟");
            } else if (active_tab == Cat::Clothing) {
                ++cloth_swipes;
                env.clock.now += 10.0;
                last_swipe_s = env.clock.now;
                ++cur_page;
                paint_full_page_uniform(env, cur_page, 20, 240, 20, "古典斗篷");
            }
        };

        petit::BackpackItemRecognizer bp;
        bp.set_bank(make_extended_neighbor_gift_bank());
        bp.set_infer_hook_for_test([](const float* nchw,
                                      std::vector<float>& emb,
                                      std::vector<float>& quality,
                                      std::vector<float>& state,
                                      std::string&) {
            const auto rgb = sample_nchw_center_rgb_dn(nchw);
            emb.assign(128u, 0.0f);
            quality = {6.0f, 0.0f, 0.0f, 0.0f, -4.0f};
            state = {-4.0f, -4.0f, -4.0f, -4.0f};
            if (rgb[1] > 0.55f && rgb[0] < 0.35f && rgb[2] < 0.35f) {
                emb[4] = 1.0f; // 古典斗篷 (Clothes)
            } else {
                emb[3] = 1.0f; // 古典挂钟 (Furniture)
            }
            return true;
        });

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Auto;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "热贝尔", cfg, env.submenu_hits, &bp));
        EXPECT_EQ(furn_swipes, 5);
        EXPECT_EQ(cloth_swipes, 5);
        bool saw_furn = false;
        bool saw_cloth = false;
        bool saw_other = false;
        for (const auto& pt : env.clicked_tabs) {
            if (pt.x == 1220 && pt.y == 454) saw_furn = true;
            if (pt.x == 1220 && pt.y == 387) saw_cloth = true;
            if (pt.x == 1220 && pt.y == 521) saw_other = true;
        }
        EXPECT_TRUE(saw_furn);
        EXPECT_TRUE(saw_cloth);
        EXPECT_TRUE(!saw_other);
        EXPECT_TRUE(last_swipe_s >= 201.0 && last_swipe_s < 222.0);
    }
}

void paint_rainbow_gift_slot(petit::Image& img, int row, int col) {
    const petit::Point c = petit::gift_grid_slot_center_720(row, col);
    fill_rect_bgr(img, c.x - 22, c.y - 22, 22, 22, 20, 20, 240);  // 红 (H=0)
    fill_rect_bgr(img, c.x, c.y - 22, 22, 22, 20, 240, 20);       // 绿 (H=60)
    fill_rect_bgr(img, c.x - 22, c.y, 22, 22, 240, 20, 20);       // 蓝 (H=120)
    fill_rect_bgr(img, c.x, c.y, 22, 22, 20, 230, 230);           // 黄 (H=30)
    fill_rect_bgr(img, c.x - 8, c.y - 8, 16, 16, 120, 120, 120);
}

void test_a2_1_legacy_ocr_rarity_guard_and_auto_extended_fail_closed() {
    using Cat = petit::DailyNeighborGiftCategory;

    // 1a. bp == nullptr：炫彩/焕彩 OCR 卡片文本即使命中 Pass 0 用户白名单也必须无条件硬拦截
    {
        GiftMockEnv env;
        paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 20);
        paint_gift_slot(env.grid_frame, 0, 1, 20, 240, 20);
        env.slot_titles[{0, 0}] = "炫彩苹果";
        env.slot_titles[{0, 1}] = "焕彩苹果";

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Consumables;
        cfg.preferred_gift_names = {"炫彩苹果", "焕彩苹果", "苹果"};
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "云果", cfg, env.submenu_hits, nullptr));
        EXPECT_TRUE(env.sent_title.empty());
    }

    // 1b. bp == nullptr：炫彩槽位像素（高饱和粉紫/品红底盘及多色相彩虹边框）即使在 Pass 0 白名单也 0 点击硬拦截
    {
        GiftMockEnv env;
        paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 240); // 品红/粉紫
        paint_rainbow_gift_slot(env.grid_frame, 0, 1);       // 多色相彩虹
        paint_gift_slot(env.grid_frame, 0, 2, 20, 240, 20);  // 普通安全项
        env.slot_titles[{0, 0}] = "苹果";
        env.slot_titles[{0, 1}] = "苹果";
        env.slot_titles[{0, 2}] = "苹果";

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Consumables;
        cfg.preferred_gift_names = {"苹果"};
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "云果", cfg, env.submenu_hits, nullptr));
        EXPECT_EQ(env.sent_title, std::string("苹果"));
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
        EXPECT_EQ(env.slot_click_count(0, 1), 0);
        EXPECT_EQ(env.slot_click_count(0, 2), 1);
    }

    // 2a. bp == nullptr：Furniture/Clothing 中金底像素与金品 OCR 词未入白名单时拦截，跳过金品仅送普通项
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        paint_gift_slot(env.grid_frame, 0, 0, 60, 166, 207); // CookingDetector 金品底盘色样
        paint_gift_slot(env.grid_frame, 0, 1, 20, 240, 20);  // 普通品质
        env.slot_titles[{0, 0}] = "碧璃水景潭";
        env.slot_titles[{0, 1}] = "碧璃水景潭";

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Furniture;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, nullptr));
        EXPECT_EQ(env.sent_title, std::string("碧璃水景潭"));
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
        EXPECT_EQ(env.slot_click_count(0, 1), 1);
    }

    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        paint_gift_slot(env.grid_frame, 0, 0, 60, 166, 207); // 金品像素槽
        paint_gift_slot(env.grid_frame, 0, 1, 240, 20, 20);  // 卡片 OCR 标明「金色」
        env.slot_titles[{0, 0}] = "星野之境礼服裙";
        env.slot_titles[{0, 1}] = "星野之境礼服裙";

        auto base_ocr = env.ocr.fn;
        env.ocr.fn = [&, base_ocr](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            auto hits = base_ocr(roi);
            if (env.state == GiftMockEnv::State::CardOpen &&
                roi.x >= 490 && roi.x <= 520 && roi.y >= 150 && roi.y <= 180 &&
                env.selected_slot == std::make_pair(0, 1)) {
                hits.push_back({"金色", petit::Rect{580, 240, 60, 24}, 0.99});
            }
            return hits;
        };

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Clothing;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, nullptr));
        EXPECT_TRUE(env.sent_title.empty());
        EXPECT_EQ(env.slot_click_count(0, 0), 0);
        EXPECT_EQ(env.slot_click_count(0, 1), 1);
    }

    // 2b. bp == nullptr：Pass 0 显式列入 preferred_gift_names 时放行金底槽位（Furniture & Clothing）
    for (const auto& [cat, item_name] :
         std::array<std::pair<Cat, std::string>, 2>{{{Cat::Furniture, "碧璃水景潭"},
                                                     {Cat::Clothing, "星野之境礼服裙"}}}) {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        paint_gift_slot(env.grid_frame, 0, 0, 60, 166, 207); // 金品底盘像素
        env.slot_titles[{0, 0}] = item_name;

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = cat;
        cfg.preferred_gift_names = {item_name};
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, nullptr));
        EXPECT_EQ(env.sent_title, item_name);
        EXPECT_EQ(env.slot_click_count(0, 0), 1);
    }

    // 3a. bp == nullptr：Auto 模式在 Pass 1 与 Pass 2 中 Fail-Closed 跳过未入白名单的 Furniture/Clothing/Other
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        env.on_tab_selected = [&](Cat tab) {
            env.grid_frame.fill_bgr(225, 232, 238);
            env.slot_titles.clear();
            if (tab == Cat::Furniture) {
                paint_gift_slot(env.grid_frame, 0, 0, 20, 240, 20);
                env.slot_titles[{0, 0}] = "碧璃水景潭";
            } else if (tab == Cat::Clothing) {
                paint_gift_slot(env.grid_frame, 0, 0, 20, 240, 20);
                env.slot_titles[{0, 0}] = "星野之境礼服裙";
            } else if (tab == Cat::Other) {
                paint_gift_slot(env.grid_frame, 0, 0, 20, 240, 20);
                env.slot_titles[{0, 0}] = "纪念徽章";
            }
        };

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Auto;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(!petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, nullptr));
        EXPECT_TRUE(env.sent_title.empty());
        for (const auto& pt : env.clicked_tabs) {
            EXPECT_TRUE(!(pt.x == 1220 && pt.y == 454)); // 不得切入 Furniture
            EXPECT_TRUE(!(pt.x == 1220 && pt.y == 387)); // 不得切入 Clothing
            EXPECT_TRUE(!(pt.x == 1220 && pt.y == 521)); // 不得切入 Other
        }
    }

    // 3b. bp == nullptr：Auto 模式即便触发 Pass 2 中立回退也不得打开 Furniture/Clothing/Other
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        env.on_tab_selected = [&](Cat tab) {
            env.grid_frame.fill_bgr(225, 232, 238);
            env.slot_titles.clear();
            if (tab == Cat::Materials) {
                paint_gift_slot(env.grid_frame, 0, 0, 240, 20, 20);
                env.slot_titles[{0, 0}] = "木头"; // 中立项，令 Pass 1 置 had_any_neutral=true 并触发 Pass 2
            } else if (tab == Cat::Furniture) {
                paint_gift_slot(env.grid_frame, 0, 0, 20, 240, 20);
                env.slot_titles[{0, 0}] = "碧璃水景潭";
            }
        };

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Auto;
        cfg.prefer_favorite_gift = true;
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, nullptr));
        EXPECT_EQ(env.sent_title, std::string("木头"));
        for (const auto& pt : env.clicked_tabs) {
            EXPECT_TRUE(!(pt.x == 1220 && pt.y == 454));
            EXPECT_TRUE(!(pt.x == 1220 && pt.y == 387));
            EXPECT_TRUE(!(pt.x == 1220 && pt.y == 521));
        }
    }

    // 3c. bp == nullptr：Auto 模式在 Pass 0 仍允许查找用户显式列入 preferred_gift_names 的扩展页签物品
    {
        GiftMockEnv env;
        env.neighbor = "幻雪";
        env.on_tab_selected = [&](Cat tab) {
            env.grid_frame.fill_bgr(225, 232, 238);
            env.slot_titles.clear();
            if (tab == Cat::Furniture) {
                paint_gift_slot(env.grid_frame, 0, 0, 20, 240, 20);
                env.slot_titles[{0, 0}] = "碧璃水景潭";
            }
        };

        petit::DailyNeighborConfig cfg{};
        cfg.gift_category = Cat::Auto;
        cfg.preferred_gift_names = {"碧璃水景潭"};
        EXPECT_TRUE(petit::execute_neighbor_daily_gift(env.ctx, "幻雪", cfg, env.submenu_hits, nullptr));
        EXPECT_EQ(env.sent_title, std::string("碧璃水景潭"));
    }
}

void test_w3_neighbor_ext_config_and_ability_metadata() {
    // 1. 默认配置全部扩展开关关闭（100% 向后兼容既有每日友邻任务）
    const auto def = petit::NeighborExtConfig::from_json("{}");
    EXPECT_TRUE(!def.accept_requests);
    EXPECT_TRUE(!def.use_special_ability);
    EXPECT_TRUE(!def.invite_companion);
    EXPECT_TRUE(def.ability_doll_exchange);
    EXPECT_TRUE(def.ability_hat_blindbox);
    EXPECT_TRUE(def.ability_lucky_stone);
    EXPECT_TRUE(def.ability_traffic_quiz);
    EXPECT_EQ(def.rebeier_max_stones, 3);
    EXPECT_TRUE(def.emit_daily_report);

    // 2. 兼容 PC 别名与移动端新参数 + 上下界钳位
    const auto pc_alias = petit::NeighborExtConfig::from_json(
        R"({"visit_accept_requests":true,"visit_special":true,"visit_invite":true,"rebeier_max_stones":9,"companion_target":"棉朵莉","day_key_override":"2026-04-12"})");
    EXPECT_TRUE(pc_alias.accept_requests);
    EXPECT_TRUE(pc_alias.use_special_ability);
    EXPECT_TRUE(pc_alias.invite_companion);
    EXPECT_EQ(pc_alias.rebeier_max_stones, 3);
    EXPECT_EQ(pc_alias.day_key_override, std::string("2026-04-12"));

    const auto mobile_cfg = petit::NeighborExtConfig::from_json(
        R"({"accept_requests":true,"use_special_ability":true,"invite_companion":false,"ability_lucky_stone":false,"rebeier_max_stones":0})");
    EXPECT_TRUE(mobile_cfg.accept_requests);
    EXPECT_TRUE(mobile_cfg.use_special_ability);
    EXPECT_TRUE(!mobile_cfg.invite_companion);
    EXPECT_TRUE(!mobile_cfg.ability_lucky_stone);
    EXPECT_EQ(mobile_cfg.rebeier_max_stones, 1);

    // 3. 友邻 ID / 名称双向映射与特殊能力判定
    EXPECT_EQ(petit::neighbor_name_to_id("棉朵莉"), std::string("medowlyn"));
    EXPECT_EQ(petit::neighbor_name_to_id("热贝儿"), std::string("rebella"));
    EXPECT_EQ(petit::neighbor_name_to_id("多杰朗"), std::string("dorjelang"));
    EXPECT_EQ(petit::neighbor_name_to_id("哈佩诺"), std::string("harpeno"));
    EXPECT_EQ(petit::neighbor_id_to_name("medowlyn"), std::string("绵朵莉"));
    EXPECT_EQ(petit::neighbor_id_to_name("mianduoli"), std::string("绵朵莉"));
    EXPECT_EQ(petit::neighbor_id_to_name("harpeno"), std::string("哈佩诺"));

    EXPECT_EQ(petit::lookup_neighbor_ability("绵朵莉"), petit::NeighborAbilityKind::DollExchange);
    EXPECT_EQ(petit::lookup_neighbor_ability("多杰朗"), petit::NeighborAbilityKind::HatBlindBox);
    EXPECT_EQ(petit::lookup_neighbor_ability("热贝尔"), petit::NeighborAbilityKind::LuckyStone);
    EXPECT_EQ(petit::lookup_neighbor_ability("哈佩诺"), petit::NeighborAbilityKind::TrafficQuiz);
    EXPECT_EQ(petit::lookup_neighbor_ability("云果"), petit::NeighborAbilityKind::None);
    EXPECT_TRUE(!petit::neighbor_supports_any_ability("云果"));
    EXPECT_TRUE(!petit::neighbor_supports_any_ability("鹤玉"));
    EXPECT_TRUE(petit::neighbor_supports_any_ability("绵朵莉"));
    EXPECT_TRUE(petit::neighbor_has_automated_ability("热贝尔"));
    EXPECT_TRUE(!petit::neighbor_has_automated_ability("云果"));
}

void test_w3_payment_guard_and_subtask_state_machines() {
    // 1. 付费/充值/星钻安全禁词护栏
    EXPECT_TRUE(petit::is_neighbor_payment_risk_text("消耗60星钻立即刷新"));
    EXPECT_TRUE(petit::is_neighbor_payment_risk_text("前往商城充值"));
    EXPECT_TRUE(petit::is_neighbor_payment_risk_text("特惠礼包 ¥30"));
    EXPECT_TRUE(petit::is_neighbor_payment_risk_text("只需6元即可解锁"));
    EXPECT_TRUE(petit::is_neighbor_payment_risk_text("开通月卡"));
    EXPECT_TRUE(!petit::is_neighbor_payment_risk_text("今日元气满满！"));
    EXPECT_TRUE(!petit::is_neighbor_payment_risk_text("免费开启帽子盲盒"));
    EXPECT_TRUE(!petit::is_neighbor_payment_risk_text("玩偶兑换"));

    // 2. 委托接取状态机：正常接取 / 已接取 / 未刷新 / 付费阻断
    std::optional<petit::OcrHit> click_hit;
    {
        std::vector<petit::OcrHit> choices = {
            {"没问题，交给我吧", petit::Rect(760, 320, 160, 36), 0.99},
            {"下次再说", petit::Rect(760, 380, 120, 36), 0.99},
        };
        std::vector<petit::OcrHit> body = {
            {"可以帮我收集三个苹果吗？", petit::Rect(240, 520, 300, 32), 0.99},
        };
        EXPECT_EQ(petit::decide_neighbor_request_step(choices, body, click_hit),
                  petit::RequestDialogStep::Accept);
        EXPECT_TRUE(click_hit.has_value());
    }
    {
        std::vector<petit::OcrHit> body = {
            {"今天暂时没有委托哦，明天再来吧", petit::Rect(240, 520, 320, 32), 0.99},
        };
        EXPECT_EQ(petit::decide_neighbor_request_step({}, body, click_hit),
                  petit::RequestDialogStep::NotRefreshed);
    }
    {
        std::vector<petit::OcrHit> body = {
            {"你已经接取了今天的委托", petit::Rect(240, 520, 280, 32), 0.99},
        };
        EXPECT_EQ(petit::decide_neighbor_request_step({}, body, click_hit),
                  petit::RequestDialogStep::AlreadyAccepted);
    }
    {
        std::vector<petit::OcrHit> choices = {
            {"花费30星钻加速委托", petit::Rect(760, 320, 180, 36), 0.99},
        };
        EXPECT_EQ(petit::decide_neighbor_request_step(choices, {}, click_hit),
                  petit::RequestDialogStep::PaymentBlocked);
    }

    // 3. 绵朵莉玩偶兑换状态机：兑换 / 确认 / 材料不足 / 上限 / 付费拦截
    {
        std::vector<petit::OcrHit> hits = {{"兑换玩偶", petit::Rect(700, 420, 120, 36), 0.99}};
        EXPECT_EQ(petit::decide_doll_exchange_step(hits, click_hit), petit::DollExchangeStep::Exchange);
        EXPECT_TRUE(click_hit.has_value());
    }
    {
        std::vector<petit::OcrHit> hits = {{"材料不足，无法兑换", petit::Rect(500, 300, 220, 32), 0.99}};
        EXPECT_EQ(petit::decide_doll_exchange_step(hits, click_hit), petit::DollExchangeStep::MaterialInsufficient);
    }
    {
        std::vector<petit::OcrHit> hits = {{"消耗100星钻直接兑换", petit::Rect(500, 300, 220, 32), 0.99}};
        EXPECT_EQ(petit::decide_doll_exchange_step(hits, click_hit), petit::DollExchangeStep::PaymentBlocked);
    }

    // 4. 多杰朗帽子盲盒状态机：免费开启 / 领奖 / 上限 / 付费拦截
    {
        std::vector<petit::OcrHit> hits = {{"免费开启盲盒", petit::Rect(600, 480, 150, 38), 0.99}};
        EXPECT_EQ(petit::decide_hat_blindbox_step(hits, click_hit), petit::BlindBoxStep::OpenFree);
        EXPECT_TRUE(click_hit.has_value());
    }
    {
        std::vector<petit::OcrHit> hits = {{"今日次数已用完，明天再来", petit::Rect(480, 360, 240, 34), 0.99}};
        EXPECT_EQ(petit::decide_hat_blindbox_step(hits, click_hit), petit::BlindBoxStep::LimitReached);
    }
    {
        std::vector<petit::OcrHit> hits = {{"购买星钻继续抽取", petit::Rect(500, 360, 220, 34), 0.99}};
        EXPECT_EQ(petit::decide_hat_blindbox_step(hits, click_hit), petit::BlindBoxStep::PaymentBlocked);
    }

    // 5. 热贝尔好运猜猜石状态机：开石 / 达到用户配置上限 / 今日已用完 / 付费拦截
    {
        std::vector<petit::OcrHit> hits = {{"敲开猜猜石", petit::Rect(600, 460, 140, 36), 0.99}};
        EXPECT_EQ(petit::decide_lucky_stone_step(hits, 0, 3, click_hit), petit::LuckyStoneStep::CrackStone);
        EXPECT_EQ(petit::decide_lucky_stone_step(hits, 1, 1, click_hit), petit::LuckyStoneStep::MaxStonesReached);
        EXPECT_EQ(petit::decide_lucky_stone_step(hits, 2, 2, click_hit), petit::LuckyStoneStep::MaxStonesReached);
        EXPECT_EQ(petit::decide_lucky_stone_step(hits, 3, 3, click_hit), petit::LuckyStoneStep::MaxStonesReached);
    }
    {
        std::vector<petit::OcrHit> hits = {{"今日开石次数已用完", petit::Rect(500, 320, 200, 32), 0.99}};
        EXPECT_EQ(petit::decide_lucky_stone_step(hits, 1, 3, click_hit), petit::LuckyStoneStep::LimitReached);
        EXPECT_EQ(petit::decide_lucky_stone_step(hits, 1, 1, click_hit), petit::LuckyStoneStep::LimitReached);
    }
    {
        std::vector<petit::OcrHit> hits = {{"使用星钻额外开石", petit::Rect(500, 320, 200, 32), 0.99}};
        EXPECT_EQ(petit::decide_lucky_stone_step(hits, 1, 3, click_hit), petit::LuckyStoneStep::PaymentBlocked);
    }

    // 6. 哈佩诺交通问答决策器：正向题、反向「错误行为」题、禁止选中付费词
    {
        const auto d1 = petit::choose_traffic_quiz_answer(
            "路口红灯亮起时，应该怎么做？",
            {"加速冲过去", "停车等待绿灯", "直接逆行绕路"});
        EXPECT_TRUE(d1.matched);
        EXPECT_EQ(d1.choice_index, 1);

        const auto d2 = petit::choose_traffic_quiz_answer(
            "以下哪项交通行为是错误的？",
            {"走斑马线并观察来车", "翻越护栏横穿马路", "佩戴头盔靠右行驶"});
        EXPECT_TRUE(d2.matched);
        EXPECT_EQ(d2.choice_index, 1);

        const auto d3 = petit::choose_traffic_quiz_answer(
            "经过学校门口斑马线应该怎么做？",
            {"花60星钻跳过本题", "减速慢行并礼让行人"});
        EXPECT_TRUE(d3.matched);
        EXPECT_EQ(d3.choice_index, 1);
    }

    // 7. 邀请同行入口与已在同行态区分
    EXPECT_TRUE(petit::is_neighbor_companion_entry("邀你同行"));
    EXPECT_TRUE(petit::is_neighbor_companion_entry("一起散步吧"));
    EXPECT_TRUE(!petit::is_neighbor_companion_entry("结束同行"));
    EXPECT_TRUE(petit::is_neighbor_companion_already_active("结束同行"));
    EXPECT_TRUE(!petit::is_neighbor_companion_entry("花费星钻邀请同行"));

    // 8. 结构化日报事件 JSON 序列化校验（phase = "neighbor_daily_report"）
    petit::NeighborDailyReport report{};
    report.day_key = "2026-04-12";
    petit::NeighborDailyReportRow row{};
    row.neighbor_id = "rebella";
    row.neighbor_name = "热贝尔";
    row.request.status = petit::NeighborTaskStatus::Accepted;
    row.request.reason_code = "ok";
    row.chat.status = petit::NeighborTaskStatus::Done;
    row.gift.status = petit::NeighborTaskStatus::Done;
    row.gift.item_name = "流金石";
    row.special.status = petit::NeighborTaskStatus::LimitReached;
    row.special.reason_code = "stones_exhausted";
    row.special.stone_count = 3;
    row.companion.status = petit::NeighborTaskStatus::Done;
    report.rows.push_back(row);

    const petit::JsonValue ev = petit::build_neighbor_daily_report_event_json(report);
    EXPECT_EQ(ev.find("phase")->as_string(), std::string("neighbor_daily_report"));
    EXPECT_EQ(ev.find("day_key")->as_string(), std::string("2026-04-12"));
    EXPECT_EQ(ev.find("rows")->as_array().size(), 1u);
    const auto& r0 = ev.find("rows")->as_array()[0];
    EXPECT_EQ(r0.find("neighbor_id")->as_string(), std::string("rebella"));
    EXPECT_EQ(r0.find("request")->find("status")->as_string(), std::string("accepted"));
    EXPECT_EQ(r0.find("special")->find("stone_count")->as_int(-1), 3);
}

void test_w3_neighbor_pref_scan_parsing_and_zero_guess_invariant() {
    // 1. 内置 10 位星湾友邻图鉴目录完整性
    const auto& catalog = petit::builtin_neighbor_pref_catalog();
    EXPECT_EQ(catalog.size(), 10u);
    const auto yg = petit::lookup_neighbor_pref_catalog("云果");
    EXPECT_TRUE(yg.has_value());
    EXPECT_EQ(yg->id, std::string("yunguo"));
    EXPECT_EQ(petit::neighbor_pref_gift_key(yg->love_items, "苹果"), std::string("30161"));
    EXPECT_EQ(petit::neighbor_pref_gift_key(yg->love_items, "绿色"), std::string("#绿色"));

    // 2. 颜色/宽度分类器（对齐 PC mark_of）
    const auto shown_item = petit::classify_pref_mark_color(36, 0.0, 12.0, 28.0);
    EXPECT_TRUE(shown_item.has_value() && shown_item->first && shown_item->second);
    const auto shown_tag = petit::classify_pref_mark_color(72, 42.0, 52.0, 48.0);
    EXPECT_TRUE(shown_tag.has_value() && !shown_tag->first && shown_tag->second);
    const auto hidden_item = petit::classify_pref_mark_color(36, 15.0, 16.0, 14.0);
    EXPECT_TRUE(hidden_item.has_value() && hidden_item->first && !hidden_item->second);
    const auto hidden_tag = petit::classify_pref_mark_color(68, 16.0, 18.0, 15.0);
    EXPECT_TRUE(hidden_tag.has_value() && !hidden_tag->first && !hidden_tag->second);
    const auto fading = petit::classify_pref_mark_color(36, 50.0, 50.0, 50.0);
    EXPECT_TRUE(!fading.has_value());

    // 3. 零猜测归并算法：
    // 3a) 标签数量完全等于目录（2 个：黑色/塑料），1 个已解锁「黑色」，1 个未解锁问号 -> 塑料确定为 false
    std::vector<petit::NeighborPrefMark> exact_marks = {
        {false, true, "黑色", 900, 68},
        {false, false, "", 980, 68},
    };
    const auto diff_exact = petit::resolve_pref_section_found_out(exact_marks, {}, {"黑色", "塑料"});
    EXPECT_EQ(diff_exact.found.size(), 2u);
    EXPECT_TRUE(diff_exact.found.at("#黑色"));
    EXPECT_TRUE(!diff_exact.found.at("#塑料"));
    EXPECT_TRUE(diff_exact.odd.empty());

    // 3b) 页面少读出 1 个标记（共 1 个标记而目录有 2 个）-> 只确认已显示的，绝不瞎猜其余项为 false
    std::vector<petit::NeighborPrefMark> partial_marks = {
        {false, true, "黑色", 900, 68},
    };
    const auto diff_partial = petit::resolve_pref_section_found_out(partial_marks, {}, {"黑色", "塑料"});
    EXPECT_EQ(diff_partial.found.size(), 1u);
    EXPECT_TRUE(diff_partial.found.at("#黑色"));
    EXPECT_TRUE(diff_partial.found.count("#塑料") == 0u);

    // 3c) 出现未认准图标（name=""）-> 记入 odd 且不把剩余问号误判为 false
    std::vector<petit::NeighborPrefMark> odd_marks = {
        {true, true, "苹果", 900, 36},
        {true, true, "", 950, 36},
        {true, false, "", 1000, 36},
        {true, false, "", 1050, 36},
    };
    const auto diff_odd = petit::resolve_pref_section_found_out(odd_marks, yg->love_items, {});
    EXPECT_EQ(diff_odd.found.size(), 1u);
    EXPECT_TRUE(diff_odd.found.at("30161"));
    EXPECT_EQ(diff_odd.odd.size(), 1u);

    // 4. 合成 1280x720 资料页帧测试：黄色头像环定位 + 喜好/好感/反感行解析 + 入住态检测
    petit::CoordMapper mapper(1280, 720);
    petit::Image frame(1280, 720, 3, 45); // 深色资料页底色 BGR=(45,45,45)
    // 顶部头像选中黄色光环（中心 x=530, y=40, 宽 58, 高 58）
    fill_rect_bgr(frame, 501, 11, 58, 58, 60, 200, 245);
    const auto ring_x = petit::detect_starbay_selected_face_ring_x(frame.view(), mapper);
    EXPECT_TRUE(ring_x.has_value());
    EXPECT_TRUE(*ring_x >= 520 && *ring_x <= 540);

    // 绘出云果 3 个区段（喜爱 y=150，好感 y=260，反感 y=380，关于 y=500）的标记：
    // 喜爱第 1 行 y=197：4 个未解锁圆形物品（宽 36，off=(+15,+16,+14) -> BGR=(60,61,59)）
    for (int i = 0; i < 4; ++i) {
        fill_rect_bgr(frame, 900 + i * 52, 197 - 16, 36, 32, 60, 61, 59);
    }
    // 好感第 1 行 y=307：1 个已解锁标签「绿色」（宽 68，off=(+45,+55,+48) -> BGR=(90,100,93)）
    fill_rect_bgr(frame, 900, 307 - 16, 68, 32, 90, 100, 93);
    // 反感第 1 行 y=427：1 个已解锁标签「黑色」+ 1 个未解锁标签（共 2 个，与目录条数一致）
    fill_rect_bgr(frame, 900, 427 - 16, 68, 32, 90, 100, 93);
    fill_rect_bgr(frame, 990, 427 - 16, 68, 32, 60, 61, 59);

    std::vector<petit::OcrHit> panel_hits = {
        {"云果", petit::Rect(900, 80, 90, 38), 0.99},
        {"喜爱", petit::Rect(890, 138, 60, 24), 0.99},
        {"好感", petit::Rect(890, 248, 60, 24), 0.99},
        {"绿色", petit::Rect(910, 295, 48, 22), 0.99},
        {"反感", petit::Rect(890, 368, 60, 24), 0.99},
        {"黑色", petit::Rect(910, 415, 48, 22), 0.99},
        {"关于", petit::Rect(890, 488, 60, 24), 0.99},
    };
    std::vector<petit::OcrHit> menu_hits = {
        {"资料", petit::Rect(40, 160, 60, 26), 0.99},
        {"交换日记", petit::Rect(40, 220, 90, 26), 0.99},
    };
    const auto parsed = petit::parse_neighbor_profile_page("云果", frame.view(), mapper, panel_hits, menu_hits, {});
    EXPECT_TRUE(parsed.clear);
    EXPECT_EQ(parsed.neighbor_id, std::string("yunguo"));
    EXPECT_TRUE(parsed.settled.has_value() && *parsed.settled);
    EXPECT_EQ(parsed.found.at("love").size(), 4u);
    EXPECT_TRUE(!parsed.found.at("love").at("30161"));
    EXPECT_TRUE(parsed.found.at("like").at("#绿色"));
    EXPECT_EQ(parsed.found.at("like").size(), 1u); // 好感仅画 1 格，零猜测不补其余 5 项
    EXPECT_TRUE(parsed.found.at("dislike").at("#黑色"));
    EXPECT_TRUE(!parsed.found.at("dislike").at("#塑料"));

    // 5. 事件 JSON 序列化校验（phase = "neighbor_pref_scan_result"）
    petit::NeighborPrefScanResult scan_res{};
    scan_res.ok = true;
    scan_res.neighbors_scanned = 1;
    scan_res.complete_coverage = false;
    scan_res.readings.push_back(parsed);
    const petit::JsonValue sev = petit::build_neighbor_pref_scan_event_json(scan_res);
    EXPECT_EQ(sev.find("phase")->as_string(), std::string("neighbor_pref_scan_result"));
    EXPECT_TRUE(sev.find("settled")->find("yunguo")->as_bool(false));
    EXPECT_TRUE(sev.find("results")->find("yunguo")->find("dislike")->find("#黑色")->as_bool(false));

    // 6. PR #1952 词表对齐：云果好感词表使用「肥料」替代旧「肥料袋」，且同时兼容旧字串「肥料袋/#肥料袋」归一到「#肥料」
    {
        bool has_fertilizer = false;
        bool has_legacy_bag = false;
        for (const auto& tag : yg->like_tags) {
            if (tag == "肥料") has_fertilizer = true;
            if (tag == "肥料袋") has_legacy_bag = true;
        }
        EXPECT_TRUE(has_fertilizer);
        EXPECT_TRUE(!has_legacy_bag);

        EXPECT_EQ(petit::neighbor_pref_gift_key({}, "肥料"), std::string("#肥料"));
        EXPECT_EQ(petit::neighbor_pref_gift_key({}, "肥料袋"), std::string("#肥料"));
        EXPECT_EQ(petit::neighbor_pref_gift_key({}, "#肥料袋"), std::string("#肥料"));

        const std::vector<petit::NeighborPrefMark> legacy_marks = {
            {false, true, "肥料袋", 900, 68},
        };
        const auto res_legacy = petit::resolve_pref_section_found_out(legacy_marks, {}, yg->like_tags);
        EXPECT_TRUE(res_legacy.odd.empty());
        EXPECT_TRUE(res_legacy.found.count("#肥料") == 1u && res_legacy.found.at("#肥料"));

        const std::vector<petit::NeighborPrefMark> new_marks = {
            {false, true, "肥料", 900, 68},
        };
        const auto res_new = petit::resolve_pref_section_found_out(new_marks, {}, yg->like_tags);
        EXPECT_TRUE(res_new.odd.empty());
        EXPECT_TRUE(res_new.found.count("#肥料") == 1u && res_new.found.at("#肥料"));
    }
}

void test_w3_rebeier_max_stones_distinguishes_user_cap_from_exhausted() {
    class LocalClock final : public petit::IClock {
    public:
        double now = 100.0;
        double now_s() const override { return now; }
        void sleep_s(double s) override {
            if (s > 0.0) now += s;
        }
    };
    class LocalTouch final : public petit::ITouchBackend {
    public:
        std::function<void(int, int)> on_click;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (on_click) on_click(x, y);
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    class LocalFrames final : public petit::IFrameSource {
    public:
        petit::Image frame{1280, 720, 3, 50};
        petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(frame.clone()); }
    };
    class LocalOcr final : public petit::IOcrProvider {
    public:
        std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn;
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            return fn ? fn(roi) : std::vector<petit::OcrHit>{};
        }
    };

    const std::vector<petit::OcrHit> submenu = {
        {"好运猜猜石", petit::Rect(760, 340, 150, 36), 0.99},
    };

    auto run_scenario = [&](int max_stones, int exhaust_after_claims) {
        LocalClock clock;
        LocalTouch touch_backend;
        petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{});
        LocalFrames frames;
        petit::CoordMapper mapper(1280, 720);

        // 0=待开石, 1=弹出获得奖励, 2=再来一次, 3=已退出主世界
        int stage = 0;
        int claims = 0;
        touch_backend.on_click = [&](int x, int y) {
            if (x >= 760 && x <= 910 && y >= 340 && y <= 376) {
                stage = (exhaust_after_claims == 0) ? 99 : 0;
                return;
            }
            if (stage == 0 || stage == 2) {
                stage = 1;
                return;
            }
            if (stage == 1) {
                ++claims;
                stage = (exhaust_after_claims >= 0 && claims >= exhaust_after_claims) ? 99 : 2;
                return;
            }
            // safe_exit_ability 点击关闭后切为退出态
            stage = 3;
        };

        LocalOcr ocr;
        const petit::Rect reward_prompt_roi = mapper.roi("reward_prompt");
        const petit::Rect reward_title_roi = mapper.roi("reward_title");
        ocr.fn = [&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 奖励弹窗阶段响应 reward_prompt / reward_title ROI，让 dismiss_reward_popup 真实点击关闭弹窗
            if (stage == 1 && (roi == reward_prompt_roi || roi == reward_title_roi)) {
                return {{"点击空白处继续", petit::Rect(520, 610, 240, 32), 0.99}};
            }
            // 仅对主区域 full_roi 返回能力文本；其余小 ROI 返回空以让 safe_exit 快速完成
            if (roi.w < 800) return {};
            if (stage == 99) return {{"今日开石次数已用完", petit::Rect(500, 320, 220, 34), 0.99}};
            if (stage == 0) return {{"敲开猜猜石", petit::Rect(600, 460, 140, 36), 0.99}};
            if (stage == 1) return {{"获得流金石", petit::Rect(540, 360, 160, 34), 0.99}};
            if (stage == 2) return {{"再来一次", petit::Rect(600, 460, 140, 36), 0.99}};
            return {};
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        petit::NeighborExtConfig cfg{};
        cfg.use_special_ability = true;
        cfg.ability_lucky_stone = true;
        cfg.rebeier_max_stones = max_stones;
        return petit::execute_neighbor_special_ability(ctx, "热贝尔", cfg, submenu);
    };

    // 1. 用户配置上限 1 颗：保留真实 stone_count=1，绝不误报 3/3 耗尽
    const auto cap1 = run_scenario(/*max_stones=*/1, /*exhaust_after_claims=*/-1);
    EXPECT_EQ(cap1.status, petit::NeighborTaskStatus::Done);
    EXPECT_TRUE(cap1.stone_count.has_value() && *cap1.stone_count == 1);
    EXPECT_EQ(cap1.reason_code, std::string("max_stones_reached"));

    // 2. 用户配置上限 2 颗：保留真实 stone_count=2
    const auto cap2 = run_scenario(/*max_stones=*/2, /*exhaust_after_claims=*/-1);
    EXPECT_EQ(cap2.status, petit::NeighborTaskStatus::Done);
    EXPECT_TRUE(cap2.stone_count.has_value() && *cap2.stone_count == 2);
    EXPECT_EQ(cap2.reason_code, std::string("max_stones_reached"));

    // 3. 游戏直接提示今日次数已用完（0 颗）：记 3/3 耗尽且状态 LimitReached
    const auto exhausted0 = run_scenario(/*max_stones=*/3, /*exhaust_after_claims=*/0);
    EXPECT_EQ(exhausted0.status, petit::NeighborTaskStatus::LimitReached);
    EXPECT_TRUE(exhausted0.stone_count.has_value() && *exhausted0.stone_count == 3);
    EXPECT_EQ(exhausted0.reason_code, std::string("stones_exhausted"));

    // 4. 开 1 颗后游戏提示今日次数已用完：记 max(1, 3)=3 + stones_exhausted + Done
    const auto exhausted1 = run_scenario(/*max_stones=*/3, /*exhaust_after_claims=*/1);
    EXPECT_EQ(exhausted1.status, petit::NeighborTaskStatus::Done);
    EXPECT_TRUE(exhausted1.stone_count.has_value() && *exhausted1.stone_count == 3);
    EXPECT_EQ(exhausted1.reason_code, std::string("stones_exhausted"));
}

} // namespace

int main() {
    test_config_parsing_and_rule_resolution();
    test_map_panel_affinity_and_yellow_checkmark_detection();
    test_gift_choices_and_calibrated_geometry();
    test_12_neighbor_gift_preferences_and_scoring();
    test_indoor_hud_house_prompts_and_black_exit_door();
    test_gift_model_fast_path_rarity_guard_alias_and_fallback();
    test_new04_liked_tag_enrichment_and_pass1_neutral_fallback();
    test_gift_tab_ordering_extended_categories_and_rarity_guard();
    test_pr1887_scroll_caps_and_stagnant_grid_retry_accounting();
    test_pr1887_item_and_total_deadlines_stop_early();
    test_a2_1_legacy_ocr_rarity_guard_and_auto_extended_fail_closed();
    test_w3_neighbor_ext_config_and_ability_metadata();
    test_w3_payment_guard_and_subtask_state_machines();
    test_w3_neighbor_pref_scan_parsing_and_zero_guess_invariant();
    test_w3_rebeier_max_stones_distinguishes_user_cap_from_exhausted();
    if (g_failed != 0) {
        std::fprintf(stderr, "test_daily_neighbor FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("test_daily_neighbor OK\n");
    return 0;
}
