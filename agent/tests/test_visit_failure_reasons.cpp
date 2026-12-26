#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/task_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/lifecycle/visit_failure_reasons.hpp"

namespace {

int g_failed = 0;

#define EXPECT_TRUE(cond)                                                                         \
    do {                                                                                          \
        if (!(cond)) {                                                                            \
            std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_TRUE(%s)\n", __FILE__, __LINE__, #cond);   \
            ++g_failed;                                                                           \
        }                                                                                         \
    } while (0)

#define EXPECT_EQ(a, b)                                                                           \
    do {                                                                                          \
        if (!((a) == (b))) {                                                                      \
            std::fprintf(stderr, "[FAIL] %s:%d: EXPECT_EQ(%s, %s)\n", __FILE__, __LINE__, #a, #b);\
            ++g_failed;                                                                           \
        }                                                                                         \
    } while (0)

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_sec; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) now_sec += seconds;
    }
    double now_sec = 50.0;
};

class ScriptedFrameSource final : public petit::IFrameSource {
public:
    petit::Result<petit::Image> capture() override {
        ++calls;
        return petit::Result<petit::Image>::success(petit::Image(1280, 720, 3));
    }
    int calls = 0;
};

class ScriptedOcr final : public petit::IOcrProvider {
public:
    std::vector<petit::OcrHit> recognize(const petit::ImageView&,
                                         const petit::Rect&) override {
        const std::size_t idx = call_idx++;
        if (idx < scripted.size()) {
            return scripted[idx];
        }
        return {};
    }
    std::vector<std::vector<petit::OcrHit>> scripted;
    std::size_t call_idx = 0;
};

void test_classify_version_mismatch_variants() {
    // 标准完整提示
    {
        const auto m = petit::classify_visit_failure_text("联机玩家客户端版本不一致，无法进行多人游戏");
        EXPECT_TRUE(m.matched());
        EXPECT_EQ(m.reason, petit::VisitFailureReason::ClientVersionMismatch);
        EXPECT_EQ(m.code, "client_version_mismatch");
        EXPECT_EQ(m.label, "联机玩家客户端版本不一致");
    }
    // 英文标点与空白差异
    {
        const auto m = petit::classify_visit_failure_text("联机玩家客户端版本不一致, 无法进行多人游戏!");
        EXPECT_EQ(m.reason, petit::VisitFailureReason::ClientVersionMismatch);
    }
    // OCR 拆成多段/多框
    {
        std::vector<petit::OcrHit> hits;
        hits.push_back(petit::OcrHit{"联机玩家客户端", petit::Rect{400, 300, 120, 30}, 0.92f});
        hits.push_back(petit::OcrHit{"版本不一致", petit::Rect{520, 300, 100, 30}, 0.90f});
        hits.push_back(petit::OcrHit{"无法进行多人游戏", petit::Rect{420, 335, 160, 30}, 0.91f});
        const auto m = petit::classify_visit_failure_hits(hits);
        EXPECT_EQ(m.reason, petit::VisitFailureReason::ClientVersionMismatch);
    }
}

void test_classify_other_reasons_and_benign_text() {
    EXPECT_EQ(petit::classify_visit_failure_text("对方星球正在建设中，请稍后再试").reason,
              petit::VisitFailureReason::PlanetUnderConstruction);
    EXPECT_EQ(petit::classify_visit_failure_text("对方访问权限关闭，无法拜访").reason,
              petit::VisitFailureReason::PermissionClosed);
    EXPECT_EQ(petit::classify_visit_failure_text("主人未回应你的拜访请求").reason,
              petit::VisitFailureReason::HostNoResponse);
    {
        const auto m = petit::classify_visit_failure_text("目标星球主人不在线，暂时无法请求拜访");
        EXPECT_TRUE(m.matched());
        EXPECT_EQ(m.reason, petit::VisitFailureReason::HostOffline);
        EXPECT_EQ(m.code, "host_offline");
        EXPECT_EQ(m.label, "目标星球主人不在线");
    }
    EXPECT_EQ(petit::classify_visit_failure_text("该星空码不存在").reason,
              petit::VisitFailureReason::StarCodeNotFound);

    // 正常提示或无关文本绝不误判
    EXPECT_TRUE(!petit::classify_visit_failure_text("正在前往好友星球").matched());
    EXPECT_TRUE(!petit::classify_visit_failure_text("星空好友").matched());
    EXPECT_TRUE(!petit::classify_visit_failure_text("").matched());
}

void test_wait_toast_dismissed() {
    FakeClock clock;
    ScriptedFrameSource frames;
    ScriptedOcr ocr;
    // 第 1 帧 center_toast 命中版本不一致；第 2 帧 center_toast & center_dialog 均为空 -> 已消失
    ocr.scripted = {
        {petit::OcrHit{"联机玩家客户端版本不一致，无法进行多人游戏", petit::Rect{420, 310, 380, 40}, 0.95f}},
        {},
        {},
    };
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    const bool dismissed = petit::wait_visit_failure_toast_dismissed(ctx, 3.0, 0.35);
    EXPECT_TRUE(dismissed);
    EXPECT_EQ(frames.calls, 2);
}

void test_delayed_version_mismatch_retries_next_friend() {
    enum class Page {
        WorldA,
        PhoneMenu,
        Youhu,
        FriendPlanet,
        HomeConfirm,
        WorldB,
    };

    struct DelayedState {
        Page page = Page::WorldA;
        int selected_friend = 0;
        bool popup_open = false;
        int friend1_clicks = 0;
        int friend2_clicks = 0;
        int visit_clicks = 0;
        // 延迟提示：第 1 位好友点击拜访后前 3 帧（即时探测阶段）不弹，第 4 帧（等待阶段）才弹出版本不一致
        int post_visit1_captures = 0;
        bool waiting_visit1 = false;
    } st;

    class DelayedFrames final : public petit::IFrameSource {
    public:
        explicit DelayedFrames(DelayedState& s) : st_(s) {
            world_a_ = petit::Image(1280, 720, 3);
            std::memset(world_a_.data(),
                        40,
                        static_cast<std::size_t>(world_a_.stride()) *
                            static_cast<std::size_t>(world_a_.height()));
            world_b_ = petit::Image(1280, 720, 3);
            std::memset(world_b_.data(),
                        210,
                        static_cast<std::size_t>(world_b_.stride()) *
                            static_cast<std::size_t>(world_b_.height()));
        }
        petit::Result<petit::Image> capture() override {
            if (st_.waiting_visit1) {
                ++st_.post_visit1_captures;
            }
            if (st_.page == Page::WorldB) {
                return petit::Result<petit::Image>::success(world_b_.clone());
            }
            return petit::Result<petit::Image>::success(world_a_.clone());
        }

    private:
        DelayedState& st_;
        petit::Image world_a_;
        petit::Image world_b_;
    };

    class DelayedTouch final : public petit::ITouchBackend {
    public:
        explicit DelayedTouch(DelayedState& s) : st_(s) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (st_.page == Page::WorldA && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
                st_.page = Page::PhoneMenu;
                return true;
            }
            if (st_.page == Page::PhoneMenu && std::abs(x - 300) <= 30 && std::abs(y - 300) <= 30) {
                st_.page = Page::Youhu;
                return true;
            }
            if (st_.page == Page::Youhu) {
                if (std::abs(x - 250) <= 30 && std::abs(y - 220) <= 30) {
                    st_.selected_friend = 1;
                    st_.popup_open = false;
                    ++st_.friend1_clicks;
                    return true;
                }
                if (std::abs(x - 250) <= 30 && std::abs(y - 320) <= 30) {
                    st_.selected_friend = 2;
                    st_.popup_open = false;
                    st_.waiting_visit1 = false;
                    ++st_.friend2_clicks;
                    return true;
                }
                if (std::abs(x - 1126) <= 30 && std::abs(y - 658) <= 30) {
                    st_.popup_open = true;
                    return true;
                }
                if (st_.popup_open && std::abs(x - 1122) <= 30 && std::abs(y - 434) <= 30) {
                    st_.popup_open = false;
                    ++st_.visit_clicks;
                    if (st_.selected_friend == 1) {
                        st_.waiting_visit1 = true;
                        st_.post_visit1_captures = 0;
                    } else if (st_.selected_friend == 2) {
                        st_.waiting_visit1 = false;
                        st_.page = Page::FriendPlanet;
                    }
                    return true;
                }
            }
            if (st_.page == Page::FriendPlanet && std::abs(x - 728) <= 25 && std::abs(y - 48) <= 25) {
                st_.page = Page::HomeConfirm;
                return true;
            }
            if (st_.page == Page::HomeConfirm && std::abs(x - 640) <= 30 && std::abs(y - 430) <= 30) {
                st_.page = Page::WorldB;
                return true;
            }
            return true;
        }

    private:
        DelayedState& st_;
    };

    class DelayedOcr final : public petit::IOcrProvider {
    public:
        explicit DelayedOcr(DelayedState& s) : st_(s) {}
        std::vector<petit::OcrHit> recognize(const petit::ImageView&,
                                             const petit::Rect& roi) override {
            std::vector<petit::OcrHit> out;
            auto add = [&](const char* txt, int cx, int cy) {
                if (cx >= roi.x && cx < roi.right() && cy >= roi.y && cy < roi.bottom()) {
                    out.push_back({txt, {cx - 20, cy - 10, 40, 20}, 0.96f});
                }
            };
            switch (st_.page) {
                case Page::PhoneMenu:
                    add("友呼", 300, 300);
                    add("奇物商城", 200, 300);
                    add("设置", 200, 653);
                    break;
                case Page::Youhu:
                    add("星空好友", 384, 46);
                    add("好友甲 1小时前", 250, 220);
                    add("好友乙 2小时前", 250, 320);
                    if (st_.selected_friend > 0) {
                        add("互动", 1126, 658);
                    }
                    if (st_.popup_open) {
                        add("拜访星球", 1122, 434);
                    }
                    // 前 3 帧（即时探测）不展示，第 4 帧（wait_friend_start）展示版本不一致，第 5 帧消失
                    if (st_.waiting_visit1 && st_.post_visit1_captures == 4) {
                        add("联机玩家客户端版本不一致，无法进行多人游戏", 640, 340);
                    }
                    break;
                case Page::FriendPlanet:
                    add("回家", 728, 48);
                    break;
                case Page::HomeConfirm:
                    add("确认", 640, 430);
                    break;
                case Page::WorldB:
                    add("活动中心", 880, 48);
                    break;
                case Page::WorldA:
                    add("活动中心", 880, 48);
                    break;
            }
            return out;
        }

    private:
        DelayedState& st_;
    };

    FakeClock clock;
    DelayedFrames frames(st);
    DelayedTouch backend(st);
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    DelayedOcr ocr(st);
    petit::CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;

    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::nav::UnstuckConfig cfg{};
    cfg.enable_visit_unstuck = true;
    cfg.cooldown_s = 0.0;
    petit::nav::UnstuckState state{};
    const auto res = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, state);

    EXPECT_TRUE(res.recovered);
    EXPECT_EQ(st.friend1_clicks, 1);
    EXPECT_EQ(st.friend2_clicks, 1);
    EXPECT_EQ(st.visit_clicks, 2);

    bool saw_mismatch_metric = false;
    for (const auto& l : logs) {
        if (l.find("client_version_mismatch") != std::string::npos) {
            saw_mismatch_metric = true;
        }
    }
    EXPECT_TRUE(saw_mismatch_metric);
}

void test_host_offline_falls_back_to_online_friend_at_home() {
    enum class Page {
        WorldA,
        PhoneMenu,
        Youhu,
        FriendPlanet,
        HomeConfirm,
        WorldB,
    };

    struct OfflineFallbackState {
        Page page = Page::WorldA;
        int selected_friend = 0;
        bool popup_open = false;
        int offline_clicks = 0;
        int online_clicks = 0;
        int visit_clicks = 0;
        bool show_host_offline_toast = false;
    } st;

    class FallbackFrames final : public petit::IFrameSource {
    public:
        explicit FallbackFrames(OfflineFallbackState& s) : st_(s) {
            world_a_ = petit::Image(1280, 720, 3);
            std::memset(world_a_.data(), 45,
                        static_cast<std::size_t>(world_a_.stride()) *
                            static_cast<std::size_t>(world_a_.height()));
            world_b_ = petit::Image(1280, 720, 3);
            std::memset(world_b_.data(), 205,
                        static_cast<std::size_t>(world_b_.stride()) *
                            static_cast<std::size_t>(world_b_.height()));
        }
        petit::Result<petit::Image> capture() override {
            if (st_.page == Page::WorldB) {
                return petit::Result<petit::Image>::success(world_b_.clone());
            }
            return petit::Result<petit::Image>::success(world_a_.clone());
        }

    private:
        OfflineFallbackState& st_;
        petit::Image world_a_;
        petit::Image world_b_;
    };

    class FallbackTouch final : public petit::ITouchBackend {
    public:
        explicit FallbackTouch(OfflineFallbackState& s) : st_(s) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (st_.page == Page::WorldA && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
                st_.page = Page::PhoneMenu;
                return true;
            }
            if (st_.page == Page::PhoneMenu && std::abs(x - 300) <= 30 && std::abs(y - 300) <= 30) {
                st_.page = Page::Youhu;
                return true;
            }
            if (st_.page == Page::Youhu) {
                if (std::abs(x - 234) <= 30 && std::abs(y - 208) <= 30) {
                    st_.selected_friend = 1;
                    st_.popup_open = false;
                    ++st_.offline_clicks;
                    return true;
                }
                if (std::abs(x - 234) <= 30 && std::abs(y - 305) <= 30) {
                    st_.selected_friend = 2;
                    st_.popup_open = false;
                    ++st_.online_clicks;
                    return true;
                }
                if (std::abs(x - 1126) <= 30 && std::abs(y - 658) <= 30) {
                    st_.popup_open = true;
                    return true;
                }
                if (st_.popup_open && std::abs(x - 1122) <= 30 && std::abs(y - 434) <= 30) {
                    st_.popup_open = false;
                    ++st_.visit_clicks;
                    if (st_.selected_friend == 1) {
                        st_.show_host_offline_toast = true;
                    } else if (st_.selected_friend == 2) {
                        st_.page = Page::FriendPlanet;
                    }
                    return true;
                }
            }
            if (st_.page == Page::FriendPlanet && std::abs(x - 728) <= 25 && std::abs(y - 48) <= 25) {
                st_.page = Page::HomeConfirm;
                return true;
            }
            if (st_.page == Page::HomeConfirm && std::abs(x - 640) <= 30 && std::abs(y - 430) <= 30) {
                st_.page = Page::WorldB;
                return true;
            }
            return true;
        }

    private:
        OfflineFallbackState& st_;
    };

    class FallbackOcr final : public petit::IOcrProvider {
    public:
        explicit FallbackOcr(OfflineFallbackState& s) : st_(s) {}
        std::vector<petit::OcrHit> recognize(const petit::ImageView&,
                                             const petit::Rect& roi) override {
            std::vector<petit::OcrHit> out;
            auto add = [&](const char* txt, int cx, int cy) {
                if (cx >= roi.x && cx < roi.right() && cy >= roi.y && cy < roi.bottom()) {
                    out.push_back({txt, {cx - 20, cy - 10, 40, 20}, 0.96f});
                }
            };
            switch (st_.page) {
                case Page::PhoneMenu:
                    add("友呼", 300, 300);
                    add("奇物商城", 200, 300);
                    add("设置", 200, 653);
                    break;
                case Page::Youhu:
                    add("星空好友", 384, 46);
                    add("离线好友甲", 234, 180);
                    add("4小时前在线", 234, 208);
                    add("在线好友乙", 234, 278);
                    add("正在家", 234, 305);
                    if (st_.selected_friend > 0) {
                        add("互动", 1126, 658);
                    }
                    if (st_.popup_open) {
                        add("拜访星球", 1122, 434);
                    }
                    if (st_.show_host_offline_toast && roi.y <= 210 && roi.bottom() >= 210) {
                        st_.show_host_offline_toast = false;
                        add("目标星球主人不在线，暂时无法请求拜访", 640, 210);
                    }
                    break;
                case Page::FriendPlanet:
                    add("回家", 728, 48);
                    break;
                case Page::HomeConfirm:
                    add("确认", 640, 430);
                    break;
                case Page::WorldB:
                case Page::WorldA:
                    add("活动中心", 880, 48);
                    break;
            }
            return out;
        }

    private:
        OfflineFallbackState& st_;
    };

    FakeClock clock;
    FallbackFrames frames(st);
    FallbackTouch backend(st);
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    FallbackOcr ocr(st);
    petit::CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;

    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    petit::nav::UnstuckConfig cfg{};
    cfg.enable_visit_unstuck = true;
    cfg.cooldown_s = 0.0;
    petit::nav::UnstuckState state{};
    const auto res = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, state);

    EXPECT_TRUE(res.recovered);
    EXPECT_EQ(st.offline_clicks, 1);
    EXPECT_EQ(st.online_clicks, 1);
    EXPECT_EQ(st.visit_clicks, 2);

    bool saw_host_offline_metric = false;
    for (const auto& l : logs) {
        if (l.find("host_offline") != std::string::npos) {
            saw_host_offline_metric = true;
        }
    }
    EXPECT_TRUE(saw_host_offline_metric);
}

void test_delayed_interact_popup_and_top_to_bottom_friend_order() {
    // 复现实机动画竞态：OCR 倒序返回列表时必须仍自上而下先点首位好友；
    // 且点击「互动」后浮层延迟 2 拍才出现「拜访星球」时，轮询等待浮层就绪再点击而非盲点空气卡 55s。
    enum class Page { WorldA, PhoneMenu, Youhu, FriendPlanet, HomeConfirm, WorldB };
    struct PopupRaceState {
        Page page = Page::WorldA;
        int selected_friend = 0;
        int interact_polls = 0;
        bool interact_clicked = false;
        std::vector<int> click_order;
        int visit_clicks_ready = 0;
        int visit_clicks_premature = 0;
    } st;

    class RaceFrames final : public petit::IFrameSource {
    public:
        explicit RaceFrames(PopupRaceState& s) : st_(s) {
            world_a_ = petit::Image(1280, 720, 3);
            std::memset(world_a_.data(), 40, static_cast<std::size_t>(world_a_.stride()) * world_a_.height());
            world_b_ = petit::Image(1280, 720, 3);
            std::memset(world_b_.data(), 210, static_cast<std::size_t>(world_b_.stride()) * world_b_.height());
        }
        petit::Result<petit::Image> capture() override {
            if (st_.interact_clicked) {
                ++st_.interact_polls;
            }
            return petit::Result<petit::Image>::success(
                (st_.page == Page::WorldB) ? world_b_.clone() : world_a_.clone());
        }

    private:
        PopupRaceState& st_;
        petit::Image world_a_;
        petit::Image world_b_;
    };

    class RaceTouch final : public petit::ITouchBackend {
    public:
        explicit RaceTouch(PopupRaceState& s) : st_(s) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (st_.page == Page::WorldA && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
                st_.page = Page::PhoneMenu;
                return true;
            }
            if (st_.page == Page::PhoneMenu && std::abs(x - 300) <= 30 && std::abs(y - 300) <= 30) {
                st_.page = Page::Youhu;
                return true;
            }
            if (st_.page == Page::Youhu) {
                if (std::abs(x - 234) <= 30 && std::abs(y - 208) <= 30) {
                    st_.selected_friend = 1;
                    st_.interact_clicked = false;
                    st_.interact_polls = 0;
                    st_.click_order.push_back(1);
                    return true;
                }
                if (std::abs(x - 234) <= 30 && std::abs(y - 500) <= 30) {
                    st_.selected_friend = 2;
                    st_.interact_clicked = false;
                    st_.interact_polls = 0;
                    st_.click_order.push_back(2);
                    return true;
                }
                if (std::abs(x - 1126) <= 30 && std::abs(y - 658) <= 30) {
                    st_.interact_clicked = true;
                    st_.interact_polls = 0;
                    return true;
                }
                if (std::abs(x - 1118) <= 35 && std::abs(y - 442) <= 35) {
                    if (st_.interact_polls >= 2) {
                        ++st_.visit_clicks_ready;
                        st_.page = Page::FriendPlanet;
                    } else {
                        ++st_.visit_clicks_premature;
                    }
                    return true;
                }
            }
            if (st_.page == Page::FriendPlanet && std::abs(x - 728) <= 25 && std::abs(y - 48) <= 25) {
                st_.page = Page::HomeConfirm;
                return true;
            }
            if (st_.page == Page::HomeConfirm && std::abs(x - 640) <= 30 && std::abs(y - 430) <= 30) {
                st_.page = Page::WorldB;
                return true;
            }
            return true;
        }

    private:
        PopupRaceState& st_;
    };

    class RaceOcr final : public petit::IOcrProvider {
    public:
        explicit RaceOcr(PopupRaceState& s) : st_(s) {}
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
            std::vector<petit::OcrHit> out;
            auto add = [&](const char* txt, int cx, int cy) {
                if (cx >= roi.x && cx < roi.right() && cy >= roi.y && cy < roi.bottom()) {
                    out.push_back({txt, {cx - 20, cy - 10, 40, 20}, 0.96f});
                }
            };
            switch (st_.page) {
                case Page::PhoneMenu:
                    add("友呼", 300, 300);
                    add("奇物商城", 200, 300);
                    add("设置", 200, 653);
                    break;
                case Page::Youhu:
                    add("星空好友", 384, 46);
                    // 刻意倒序返回底部好友在前、顶部好友在后，检验按 y 排序稳定性
                    add("底部好友", 234, 472);
                    add("20小时前在线", 234, 500);
                    add("顶部好友", 234, 180);
                    add("5小时前在线", 234, 208);
                    if (st_.selected_friend > 0) {
                        add("互动", 1126, 658);
                    }
                    // 模拟 3D 预览掉帧：点击互动后第 1 拍浮层尚未展开，第 2 拍才出现「拜访星球」
                    if (st_.interact_clicked && st_.interact_polls >= 2) {
                        add("拜访星球", 1118, 442);
                    }
                    break;
                case Page::FriendPlanet:
                    add("回家", 728, 48);
                    break;
                case Page::HomeConfirm:
                    add("确认", 640, 430);
                    break;
                case Page::WorldB:
                case Page::WorldA:
                    add("活动中心", 880, 48);
                    break;
            }
            return out;
        }

    private:
        PopupRaceState& st_;
    };

    FakeClock clock;
    RaceFrames frames(st);
    RaceTouch backend(st);
    petit::TouchGuard guard(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    RaceOcr ocr(st);
    petit::CoordMapper mapper(1280, 720);

    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    petit::nav::UnstuckConfig cfg{};
    cfg.enable_visit_unstuck = true;
    cfg.cooldown_s = 0.0;
    petit::nav::UnstuckState state{};
    const auto res = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, state);

    EXPECT_TRUE(res.recovered);
    EXPECT_TRUE(!st.click_order.empty() && st.click_order[0] == 1);
    EXPECT_EQ(st.visit_clicks_premature, 0);
    EXPECT_EQ(st.visit_clicks_ready, 1);
}

} // namespace

int main() {
    test_classify_version_mismatch_variants();
    test_classify_other_reasons_and_benign_text();
    test_wait_toast_dismissed();
    test_delayed_version_mismatch_retries_next_friend();
    test_host_offline_falls_back_to_online_friend_at_home();
    test_delayed_interact_popup_and_top_to_bottom_friend_order();
    if (g_failed == 0) {
        std::printf("[PASS] test_visit_failure_reasons: all tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] test_visit_failure_reasons: %d failure(s).\n", g_failed);
    return 1;
}
