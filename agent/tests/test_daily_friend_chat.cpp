#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/task_daily_friend_chat.hpp"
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

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override { now_ += seconds; }

private:
    double now_ = 200.0;
};

void test_config_and_name_list_parsing() {
    const auto def = petit::DailyFriendChatConfig::from_json("{}");
    EXPECT_TRUE(!def.filter_enabled);
    EXPECT_EQ(def.filter_mode, petit::FriendFilterMode::Whitelist);
    EXPECT_EQ(def.emoji_mode, petit::ChatEmojiMode::Random);
    EXPECT_EQ(def.emoji_row, 1);
    EXPECT_EQ(def.emoji_col, 1);

    const auto parsed = petit::DailyFriendChatConfig::from_json(
        R"({"filter_enabled":true,"filter_mode":"blacklist","filter_names":" 好友A , 好友B，  好友A , \u3000好友C ","emoji_mode":"fixed","emoji_row":"4","emoji_col":"5"})");
    EXPECT_TRUE(parsed.filter_enabled);
    EXPECT_EQ(parsed.filter_mode, petit::FriendFilterMode::Blacklist);
    EXPECT_EQ(parsed.filter_names.size(), 3u);
    EXPECT_EQ(parsed.filter_names[0], std::string("好友A"));
    EXPECT_EQ(parsed.filter_names[1], std::string("好友B"));
    EXPECT_EQ(parsed.filter_names[2], std::string("好友C"));
    EXPECT_EQ(parsed.emoji_mode, petit::ChatEmojiMode::Fixed);
    EXPECT_EQ(parsed.emoji_row, 4);
    EXPECT_EQ(parsed.emoji_col, 5);

    // 黑名单精确全名匹配：命中排除，未命中放行（子串不误杀）。
    EXPECT_TRUE(!petit::should_chat_with_friend("好友A", parsed));
    EXPECT_TRUE(petit::should_chat_with_friend("好友A2", parsed));
    EXPECT_TRUE(petit::should_chat_with_friend("好友D", parsed));

    // 白名单精确全名匹配。
    auto wl = parsed;
    wl.filter_mode = petit::FriendFilterMode::Whitelist;
    EXPECT_TRUE(petit::should_chat_with_friend(" 好友B ", wl));
    EXPECT_TRUE(!petit::should_chat_with_friend("好友B2", wl));
    EXPECT_TRUE(!petit::should_chat_with_friend("好友D", wl));

    // 关闭筛选默认全放行。
    wl.filter_enabled = false;
    EXPECT_TRUE(petit::should_chat_with_friend("好友D", wl));
}

void test_friend_card_extraction_filters_banner_title_status_and_badges() {
    petit::CoordMapper mapper(1280, 720);
    std::vector<petit::OcrHit> hits = {
        {"挚友将在友呼列表中置顶显示", petit::Rect(120, 102, 200, 20), 0.99},
        {"9", petit::Rect(398, 168, 16, 16), 0.99},
        {"星际伙伴甲", petit::Rect(144, 177, 88, 18), 0.98},
        {"此时无事小神仙", petit::Rect(144, 202, 110, 18), 0.96},
        {"47分钟前在线", petit::Rect(144, 228, 92, 16), 0.95},
        {"星际伙伴乙", petit::Rect(144, 271, 88, 18), 0.98},
        {"在线", petit::Rect(144, 322, 40, 16), 0.97},
        {"好友申请", petit::Rect(120, 650, 80, 20), 0.99},
    };
    const auto cards = petit::extract_friend_chat_cards(hits, mapper);
    EXPECT_EQ(cards.size(), 2u);
    if (cards.size() == 2u) {
        EXPECT_EQ(cards[0].full_name, std::string("星际伙伴甲"));
        EXPECT_EQ(cards[1].full_name, std::string("星际伙伴乙"));
        EXPECT_TRUE(cards[0].center_y_720 < cards[1].center_y_720);
    }
}

void test_visual_detectors_for_message_send_emoji_and_popup() {
    petit::CoordMapper mapper(1280, 720);
    petit::Image img(1280, 720, 3, 25);

    // 合成「互动」左边的消息气泡按钮（暗色胶囊 + 白色气泡）。
    fill_rect_bgr(img, 898, 618, 78, 66, 40, 44, 50);
    fill_rect_bgr(img, 920, 636, 36, 26, 235, 240, 245);
    const auto msg = petit::locate_chat_message_button(img.view(), mapper, petit::Point(1144, 657));
    EXPECT_TRUE(msg.has_value());
    if (msg.has_value()) {
        EXPECT_TRUE(msg->x >= 915 && msg->x <= 960);
        EXPECT_TRUE(msg->y >= 630 && msg->y <= 670);
    }

    // 合成聊天底栏黄色发送按钮与左侧灰白表情按钮。
    fill_rect_bgr(img, 736, 604, 76, 50, 45, 195, 245);
    fill_rect_bgr(img, 676, 608, 44, 42, 185, 190, 192);
    const auto send_pt = petit::locate_chat_send_button(img.view(), mapper);
    EXPECT_TRUE(send_pt.has_value());
    const auto emoji_btn = petit::locate_chat_emoji_button(img.view(), mapper);
    EXPECT_TRUE(emoji_btn.has_value());
    if (emoji_btn.has_value()) {
        EXPECT_TRUE(emoji_btn->x >= 680 && emoji_btn->x <= 715);
        EXPECT_TRUE(emoji_btn->y >= 612 && emoji_btn->y <= 645);
    }

    // 未弹表情面板前返回 false；绘制深灰弹窗 + 黄色表情后返回 true。
    EXPECT_TRUE(!petit::is_emoji_popup_open(img.view(), mapper));
    fill_rect_bgr(img, 466, 277, 467, 291, 60, 64, 65);
    fill_rect_bgr(img, 500, 310, 48, 46, 55, 210, 245);
    fill_rect_bgr(img, 588, 310, 48, 46, 55, 210, 245);
    fill_rect_bgr(img, 676, 398, 48, 46, 55, 210, 245);
    EXPECT_TRUE(petit::is_emoji_popup_open(img.view(), mapper));

    const auto cell_r2c4 = petit::compute_emoji_cell_point_720(2, 4, false);
    EXPECT_EQ(cell_r2c4.x, 783);
    EXPECT_EQ(cell_r2c4.y, 422);
    const auto cell_r4c2 = petit::compute_emoji_cell_point_720(4, 2, true);
    EXPECT_EQ(cell_r4c2.x, 611);
    EXPECT_EQ(cell_r4c2.y, 389);
    const auto cell_r5c5_clamped = petit::clamp_valid_emoji_slot(5, 5);
    EXPECT_EQ(cell_r5c5_clamped.first, 5);
    EXPECT_EQ(cell_r5c5_clamped.second, 4);
    const auto cell_r5c4 = petit::compute_emoji_cell_point_720(5, 4, true);
    EXPECT_EQ(cell_r5c4.x, 783);
    EXPECT_EQ(cell_r5c4.y, 475);
}

struct MockFriendChatEnv final : public petit::ITouchBackend,
                                 public petit::IFrameSource,
                                 public petit::IOcrProvider {
    enum class Screen {
        World,
        PhoneMenu,
        YouhuVisitors,
        YouhuFriends,
        FriendSummaryModal,
        Chat,
        ChatEmojiPopup,
    };

    Screen screen = Screen::World;
    int selected_friend = 0; // 0: 伙伴A, 1: 伙伴B
    bool inject_friend_summary_once = true;
    int drop_first_friends_tab_clicks = 0;
    int unsettled_chat_frames_remaining = 0;
    bool jitter_friend_name_after_scroll_attempt = false;
    int friend_list_scroll_swipes = 0;
    int friend_summary_closed_count = 0;
    int emoji_scroll_swipes = 0;
    std::vector<std::pair<int, int>> emoji_clicks;
    std::vector<std::string> chatted_friends;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }

    bool click(int x, int y, int, int) override {
        if (screen == Screen::FriendSummaryModal) {
            if (x >= 1090 && x <= 1165 && y >= 50 && y <= 130) {
                ++friend_summary_closed_count;
                screen = Screen::YouhuFriends;
                return true;
            }
            return true;
        }
        if (screen == Screen::World && x <= 110 && y <= 80) {
            screen = Screen::PhoneMenu;
            return true;
        }
        if (screen == Screen::PhoneMenu) {
            if (x >= 350 && x <= 480 && y >= 270 && y <= 360) {
                screen = Screen::YouhuVisitors;
                return true;
            }
            if (x <= 120 && y <= 110) {
                screen = Screen::World;
                return true;
            }
        }
        if (screen == Screen::YouhuVisitors && x >= 260 && x <= 480 && y <= 90) {
            if (drop_first_friends_tab_clicks > 0) {
                --drop_first_friends_tab_clicks;
                return true;
            }
            screen = Screen::YouhuFriends;
            return true;
        }
        if (screen == Screen::YouhuFriends) {
            if (x >= 1160 && y <= 90) {
                screen = Screen::PhoneMenu;
                return true;
            }
            if (x >= 80 && x <= 380 && y >= 150 && y <= 260) {
                selected_friend = 0;
                return true;
            }
            if (x >= 80 && x <= 380 && y >= 265 && y <= 370) {
                selected_friend = 1;
                if (inject_friend_summary_once) {
                    inject_friend_summary_once = false;
                    screen = Screen::FriendSummaryModal;
                }
                return true;
            }
            if (x >= 890 && x <= 990 && y >= 610 && y <= 690) {
                screen = Screen::Chat;
                return true;
            }
        }
        if (screen == Screen::Chat) {
            if (x >= 1160 && y <= 90) {
                screen = Screen::YouhuFriends;
                return true;
            }
            if (x >= 660 && x <= 730 && y >= 600 && y <= 665) {
                screen = Screen::ChatEmojiPopup;
                return true;
            }
        }
        if (screen == Screen::ChatEmojiPopup) {
            if (x >= 470 && x <= 930 && y >= 280 && y <= 565) {
                emoji_clicks.emplace_back(x, y);
                chatted_friends.push_back(selected_friend == 0 ? "伙伴A" : "伙伴B");
                screen = Screen::Chat;
                return true;
            }
        }
        return true;
    }

    bool swipe(int x1, int y1, int x2, int y2, int, int, int) override {
        // 严守 ScrollRect 实测安全视口（y1<=500 且 y2>=330），防止回归触碰底部非滚动区或顶部关窗边缘。
        if (screen == Screen::ChatEmojiPopup && x1 >= 470 && x1 <= 930 && y1 > y2 && y1 <= 500 && y2 >= 330) {
            ++emoji_scroll_swipes;
            return true;
        }
        if (screen == Screen::YouhuFriends && x1 >= 100 && x1 <= 300 && y1 > y2) {
            ++friend_list_scroll_swipes;
            return true;
        }
        (void)x2;
        return true;
    }

    petit::Result<petit::Image> capture() override {
        petit::Image img(1280, 720, 3, 25);
        if (screen == Screen::YouhuVisitors) {
            fill_rect_bgr(img, 66, 25, 144, 30, 80, 190, 235);
        } else if (screen == Screen::YouhuFriends) {
            fill_rect_bgr(img, 268, 25, 144, 30, 80, 190, 235);
            fill_rect_bgr(img, 898, 618, 78, 66, 40, 44, 50);
            fill_rect_bgr(img, 920, 636, 36, 26, 235, 240, 245);
        } else if (screen == Screen::Chat || screen == Screen::ChatEmojiPopup) {
            if (screen == Screen::Chat && unsettled_chat_frames_remaining > 0) {
                --unsettled_chat_frames_remaining;
                // 模拟入页滑入过渡帧：黄色发送按钮仅左半截进入 ROI（质心偏左），应被定位门禁拒收并等待下一帧落地。
                fill_rect_bgr(img, 716, 604, 34, 50, 45, 195, 245);
            } else {
                fill_rect_bgr(img, 736, 604, 76, 50, 45, 195, 245);
                fill_rect_bgr(img, 676, 608, 44, 42, 185, 190, 192);
            }
            if (screen == Screen::ChatEmojiPopup) {
                fill_rect_bgr(img, 466, 277, 467, 291, 60, 64, 65);
                fill_rect_bgr(img, 500, 310, 48, 46, 55, 210, 245);
                fill_rect_bgr(img, 588, 310, 48, 46, 55, 210, 245);
                fill_rect_bgr(img, 676, 398, 48, 46, 55, 210, 245);
            }
        }
        return petit::Result<petit::Image>::success(std::move(img));
    }

    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        std::vector<petit::OcrHit> out;
        auto emit = [&](const char* txt, int x, int y, int w, int h) {
            petit::Rect b(x, y, w, h);
            if (b.center().x >= roi.x && b.center().x <= roi.right() &&
                b.center().y >= roi.y && b.center().y <= roi.bottom()) {
                out.push_back(petit::OcrHit{txt, b, 0.99});
            }
        };
        if (screen == Screen::PhoneMenu) {
            emit("友呼", 390, 300, 50, 30);
            emit("飞件箱", 180, 200, 60, 30);
            emit("络米足迹", 280, 200, 80, 30);
        } else if (screen == Screen::YouhuVisitors) {
            emit("星空过客", 120, 36, 90, 24);
            emit("星空好友", 340, 36, 90, 24);
            emit("星空过客 0/60", 980, 38, 120, 24);
            emit("世界很大，添加好友一起来探索吧，呦呼~", 440, 390, 360, 28);
        } else if (screen == Screen::YouhuFriends) {
            emit("星空过客", 120, 36, 90, 24);
            emit("星空好友", 340, 36, 90, 24);
            emit(jitter_friend_name_after_scroll_attempt && friend_list_scroll_swipes > 0 ? "伙伴A_抖动" : "伙伴A",
                 144, 177, 70, 20);
            emit("47分钟前在线", 144, 228, 96, 18);
            emit("伙伴B", 144, 271, 70, 20);
            emit("在线", 144, 322, 48, 18);
            emit("互动", 1110, 642, 70, 28);
        } else if (screen == Screen::FriendSummaryModal) {
            emit("好友互动总结", 153, 62, 205, 37);
            emit("你和好友，一起难忘的互动记录", 154, 108, 266, 23);
        } else if (screen == Screen::Chat || screen == Screen::ChatEmojiPopup) {
            emit("聊天", 55, 28, 60, 28);
            emit(selected_friend == 0 ? "伙伴A" : "伙伴B", 540, 68, 70, 24);
            emit("输入聊天信息……", 380, 622, 160, 24);
        }
        return out;
    }
};

void test_end_to_end_whitelist_and_scrolled_fixed_emoji() {
    MockFriendChatEnv env;
    FakeClock clock;
    petit::CoordMapper mapper(1280, 720);
    petit::TouchGuard touch(env, petit::BackendCapability{}, &clock);

    petit::TaskContext ctx;
    ctx.frames = &env;
    ctx.touch = &touch;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // 仅白名单「伙伴B」且固定第 4 排第 2 列（需上滑 1 行后点击可见第 3 排第 2 列）。
    const auto cfg = petit::DailyFriendChatConfig::from_json(
        R"({"filter_enabled":true,"filter_mode":"whitelist","filter_names":"伙伴B","emoji_mode":"fixed","emoji_row":4,"emoji_col":2})");
    const auto res = petit::run_daily_friend_chat(ctx, cfg);

    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.friends_chatted, 1);
    EXPECT_EQ(res.friends_skipped, 1);
    EXPECT_EQ(res.friends_failed, 0);
    EXPECT_EQ(env.chatted_friends.size(), 1u);
    if (!env.chatted_friends.empty()) {
        EXPECT_EQ(env.chatted_friends[0], std::string("伙伴B"));
    }
    EXPECT_EQ(env.friend_summary_closed_count, 1);
    EXPECT_EQ(env.emoji_scroll_swipes, 2);
    EXPECT_EQ(env.emoji_clicks.size(), 1u);
    if (!env.emoji_clicks.empty()) {
        EXPECT_EQ(env.emoji_clicks[0].first, 611);
        EXPECT_EQ(env.emoji_clicks[0].second, 389);
    }
}

void test_visitor_empty_banner_does_not_abort_when_tab_switch_lags() {
    MockFriendChatEnv env;
    env.drop_first_friends_tab_clicks = 1; // 模拟刚进入友呼淡入期首击「星空好友」未生效，仍停留过客空态
    env.unsettled_chat_frames_remaining = 2; // 模拟进入聊天页首 2 帧底栏尚未滑入到位
    env.jitter_friend_name_after_scroll_attempt = true; // 模拟触底无位移翻页后单帧 OCR 抖动，绝不重扫重复发送
    FakeClock clock;
    petit::CoordMapper mapper(1280, 720);
    petit::TouchGuard touch(env, petit::BackendCapability{}, &clock);

    petit::TaskContext ctx;
    ctx.frames = &env;
    ctx.touch = &touch;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto cfg = petit::DailyFriendChatConfig::from_json(
        R"({"filter_enabled":false,"emoji_mode":"fixed","emoji_row":5,"emoji_col":4})");
    const auto res = petit::run_daily_friend_chat(ctx, cfg);

    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.friends_chatted, 2);
    EXPECT_EQ(res.friends_failed, 0);
    EXPECT_EQ(env.emoji_clicks.size(), 2u);
    if (!env.emoji_clicks.empty()) {
        EXPECT_EQ(env.emoji_clicks[0].first, 783);
        EXPECT_EQ(env.emoji_clicks[0].second, 475);
    }
}

void test_empty_whitelist_fails_safe_without_touch() {
    MockFriendChatEnv env;
    FakeClock clock;
    petit::CoordMapper mapper(1280, 720);
    petit::TouchGuard touch(env, petit::BackendCapability{}, &clock);

    petit::TaskContext ctx;
    ctx.frames = &env;
    ctx.touch = &touch;
    ctx.ocr = &env;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto cfg = petit::DailyFriendChatConfig::from_json(
        R"({"filter_enabled":true,"filter_mode":"whitelist","filter_names":" , ， "})");
    const auto res = petit::run_daily_friend_chat(ctx, cfg);
    EXPECT_TRUE(!res.ok);
    EXPECT_EQ(res.friends_chatted, 0);
    EXPECT_TRUE(env.chatted_friends.empty());
}

} // namespace

int main() {
    test_config_and_name_list_parsing();
    test_friend_card_extraction_filters_banner_title_status_and_badges();
    test_visual_detectors_for_message_send_emoji_and_popup();
    test_end_to_end_whitelist_and_scrolled_fixed_emoji();
    test_visitor_empty_banner_does_not_abort_when_tab_switch_lags();
    test_empty_whitelist_fails_safe_without_touch();
    if (g_failed != 0) {
        std::fprintf(stderr, "test_daily_friend_chat FAILED (%d failures)\n", g_failed);
        return 1;
    }
    std::printf("test_daily_friend_chat OK\n");
    return 0;
}
