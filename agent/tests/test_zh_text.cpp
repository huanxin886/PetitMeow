#include "petit/zh_text.hpp"
#include "petit/food_vision.hpp"
#include "petit/intl_lexicon.hpp"

#include <iostream>
#include <string>
#include <vector>

namespace {

int g_failed = 0;

void check_eq(const std::string& actual, const std::string& expected, const char* label) {
    if (actual != expected) {
        std::cerr << "[FAIL] " << label << ": actual=\"" << actual
                  << "\" expected=\"" << expected << "\"\n";
        ++g_failed;
    }
}

void check_true(bool cond, const char* label) {
    if (!cond) {
        std::cerr << "[FAIL] " << label << ": expected true\n";
        ++g_failed;
    }
}

} // namespace

int main() {
    // 1. 基础繁转简（覆盖上游 #726 与鱼类/商店高频表）
    check_eq(petit::to_simplified("銀鯧"), "银鲳", "trad_fish_silver_pomfret");
    check_eq(petit::to_simplified("繽紛園藝"), "缤纷园艺", "trad_shop_garden");
    check_eq(petit::to_simplified("雜貨小物"), "杂货小物", "trad_shop_groceries");
    check_eq(petit::to_simplified("背包已滿"), "背包已满", "trad_bag_full");

    // 2. 繁中 UI 地区术语别名
    check_eq(petit::normalize_zh_ocr("奇物百貨"), "奇物商城", "alias_ui_mall");
    check_eq(petit::normalize_zh_ocr("連線生機值已耗盡"), "联机生机值已耗尽", "alias_ui_coop");
    check_eq(petit::normalize_zh_ocr("點擊畫面繼續"), "点击屏幕继续", "alias_ui_tap_continue");
    check_eq(petit::normalize_zh_ocr("與伺服器中斷連線"), "与服务器断开", "alias_ui_server_disconnect");

    // 3. 作物与菜谱地区别名
    check_eq(petit::normalize_zh_recipe_name("馬鈴薯"), "土豆", "alias_crop_potato");
    check_eq(petit::normalize_zh_recipe_name("鳳梨"), "菠萝", "alias_crop_pineapple");
    check_eq(petit::normalize_zh_recipe_name("高麗菜"), "卷心菜", "alias_crop_cabbage");

    // 4. zh_text_matches 繁简无关匹配
    check_true(petit::zh_text_matches("點擊畫面繼續領取", "点击屏幕继续"), "matches_substr");
    check_true(petit::zh_text_matches("奇物百貨", "奇物商城", /*exact=*/true), "matches_exact");
    check_true(!petit::zh_text_matches("奇物百貨商店", "奇物商城", /*exact=*/true), "matches_exact_neg");
    check_true(petit::zh_text_matches("Radiant 銀鯧", "radiant 银鲳", true, true), "matches_ignore_case");

    // 5. L0/L1 集成链路验证：food_vision / food_overlay_cues / intl_lexicon
    check_true(petit::is_bag_full_texts({"背包空間不足，請清理"}), "food_vision_bag_full_tw");
    check_true(petit::is_no_stamina_texts({"沒有力氣使用工具"}), "food_vision_no_stamina_tw");
    check_true(petit::is_coop_stamina_depleted_texts({"連線生機值已耗盡"}), "food_vision_coop_depleted_tw");
    check_true(petit::is_miracle_food_confirm_texts({"難得烹飪出奇蹟般的美味"}), "food_vision_miracle_tw");
    check_true(petit::is_miracle_confirm_button_text("繼續食用"), "food_vision_miracle_btn_tw");
    check_true(petit::is_daily_card_overlay_texts({"種星月卡", "每日福利"}), "food_vision_daily_card_split_tw");
    check_true(!petit::has_blocking_overlay_forbid_texts({"种星月卡", "每日福利", "剩余3天可前往续费"}),
               "daily_card_low_days_exempt");
    check_true(petit::has_blocking_overlay_forbid_texts({"种星月卡", "每日福利", "立即购买 ¥30"}),
               "daily_card_purchase_forbid");
    check_true(petit::has_startup_unsafe_overlay_texts({"隱私政策", "同意並繼續"}),
               "startup_overlay_forbid_tw");
    check_true(petit::lexicon_matches_any("連線生機值已耗盡", petit::LexiconDomain::CoopStatus,
                                          petit::parse_client_locale("zh-TW")),
               "intl_lexicon_coop_tw");
    check_true(petit::lexicon_matches_any("Co-op stamina depleted", petit::LexiconDomain::CoopStatus,
                                          petit::parse_client_locale("en")),
               "intl_lexicon_coop_en");

    if (g_failed != 0) {
        std::cerr << "test_zh_text FAILED (" << g_failed << " failures)\n";
        return 1;
    }
    std::cout << "test_zh_text PASSED\n";
    return 0;
}
