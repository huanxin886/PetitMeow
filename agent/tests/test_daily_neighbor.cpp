#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/task_daily_neighbor.hpp"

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

} // namespace

int main() {
    test_config_parsing_and_rule_resolution();
    test_map_panel_affinity_and_yellow_checkmark_detection();
    test_gift_choices_and_calibrated_geometry();
    test_12_neighbor_gift_preferences_and_scoring();
    test_indoor_hud_house_prompts_and_black_exit_door();
    if (g_failed != 0) {
        std::fprintf(stderr, "test_daily_neighbor FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("test_daily_neighbor OK\n");
    return 0;
}
