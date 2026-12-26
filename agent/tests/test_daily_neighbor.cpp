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
        double now_s() const override { return now; }
        void sleep_s(double s) override {
            if (s > 0.0) now += s;
        }
    };

    class MockTouch final : public petit::ITouchBackend {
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

} // namespace

int main() {
    test_config_parsing_and_rule_resolution();
    test_map_panel_affinity_and_yellow_checkmark_detection();
    test_gift_choices_and_calibrated_geometry();
    test_12_neighbor_gift_preferences_and_scoring();
    test_indoor_hud_house_prompts_and_black_exit_door();
    test_gift_model_fast_path_rarity_guard_alias_and_fallback();
    test_new04_liked_tag_enrichment_and_pass1_neutral_fallback();
    if (g_failed != 0) {
        std::fprintf(stderr, "test_daily_neighbor FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("test_daily_neighbor OK\n");
    return 0;
}
