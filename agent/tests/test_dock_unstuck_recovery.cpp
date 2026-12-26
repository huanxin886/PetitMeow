#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/task_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "../src/tasks/lifecycle/recovery_modal_safety.hpp"

namespace {

class DockFakeClock final : public petit::IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

struct RecordedDrag {
    int contact = 0;
    int x0 = 0;
    int y0 = 0;
    int x1 = 0;
    int y1 = 0;
};

class DockMockTouch final : public petit::ITouchBackend {
public:
    std::function<void(int, int)> on_click;
    std::function<void(const RecordedDrag&)> on_drag_end;
    std::vector<petit::Point> clicks;
    std::vector<RecordedDrag> drags;
    std::array<bool, 4> down{};
    std::array<petit::Point, 4> start_pt{};
    std::array<petit::Point, 4> cur_pt{};

    bool touch_down(int contact, int x, int y, int) override {
        if (contact >= 0 && contact < 4) {
            down[static_cast<std::size_t>(contact)] = true;
            start_pt[static_cast<std::size_t>(contact)] = {x, y};
            cur_pt[static_cast<std::size_t>(contact)] = {x, y};
        }
        return true;
    }
    bool touch_move(int contact, int x, int y, int) override {
        if (contact >= 0 && contact < 4) {
            cur_pt[static_cast<std::size_t>(contact)] = {x, y};
        }
        return true;
    }
    bool touch_up(int contact) override {
        if (contact >= 0 && contact < 4 && down[static_cast<std::size_t>(contact)]) {
            down[static_cast<std::size_t>(contact)] = false;
            RecordedDrag d{
                contact,
                start_pt[static_cast<std::size_t>(contact)].x,
                start_pt[static_cast<std::size_t>(contact)].y,
                cur_pt[static_cast<std::size_t>(contact)].x,
                cur_pt[static_cast<std::size_t>(contact)].y,
            };
            drags.push_back(d);
            if (on_drag_end) on_drag_end(d);
        }
        return true;
    }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int contact, int) override {
        RecordedDrag d{contact, x1, y1, x2, y2};
        drags.push_back(d);
        if (on_drag_end) on_drag_end(d);
        return true;
    }
};

class DockScriptFrames final : public petit::IFrameSource {
public:
    explicit DockScriptFrames(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    std::function<petit::Image(int)> fn;
    int calls = 0;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(calls++));
    }
};

class DockScriptOcr final : public petit::IOcrProvider {
public:
    explicit DockScriptOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> f)
        : fn(std::move(f)) {}
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn ? fn(roi) : std::vector<petit::OcrHit>{};
    }
};

petit::Image make_sand_frame(int shift_x = 0, int w = 1280, int h = 720) {
    petit::Image img(w, h, 3);
    img.fill_bgr(120, 175, 200);
    // 添加低对比沙滩条纹，以便有真实位移时 MAD >= 10，卡滞时 MAD == 0。
    for (int x = (shift_x % 160); x < w; x += 160) {
        img.fill_rect_bgr({std::max(0, x), 160, 70, 420}, 85, 130, 155);
    }
    return img;
}

petit::Image make_ocean_ahead_frame(double top_coverage_ratio, int w = 1280, int h = 720) {
    petit::Image img = make_sand_frame(0, w, h);
    const int sea_h = std::clamp(static_cast<int>(std::lround(top_coverage_ratio * h)), 0, h - 100);
    if (sea_h > 0) {
        img.fill_rect_bgr({40, 80, w - 80, sea_h}, 195, 125, 18);
    }
    return img;
}

petit::Image make_ocean_side_frame(bool right_side, int w = 1280, int h = 720) {
    petit::Image img = make_sand_frame(20, w, h);
    if (right_side) {
        img.fill_rect_bgr({700, 80, w - 720, h - 140}, 195, 125, 18);
    } else {
        img.fill_rect_bgr({20, 80, 560, h - 140}, 195, 125, 18);
    }
    return img;
}

petit::Image make_friend_planet_hud_frame(bool with_home_door, int w = 1280, int h = 720) {
    petit::Image img(w, h, 3);
    img.fill_bgr(190, 150, 90);
    // 左上手机图标暖金区域 (42..86, 18..76)
    img.fill_rect_bgr({46, 22, 36, 48}, 90, 190, 220);
    // 右上背包图标暖棕区域 (1186..1246, 22..76)
    img.fill_rect_bgr({1192, 26, 48, 44}, 80, 160, 215);
    if (with_home_door) {
        // 顶栏「回家」暖棕木门 (700..756, 18..72) + 底部白字 (705..750, 72..92)
        img.fill_rect_bgr({704, 22, 48, 46}, 95, 165, 225);
        img.fill_rect_bgr({710, 76, 34, 12}, 240, 240, 240);
    }
    return img;
}

bool hit_in_roi(int x, int y, const petit::Rect& roi) {
    return x >= roi.x && x < roi.right() && y >= roi.y && y < roi.bottom();
}

} // namespace

PETIT_TEST(DockTopHomeReturnVisualCueDetectsFriendVsOwnPlanet) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image friend_hud = make_friend_planet_hud_frame(/*with_home_door=*/true);
    const petit::Image own_hud = make_friend_planet_hud_frame(/*with_home_door=*/false);
    const petit::Image plain_sand = make_sand_frame();

    EXPECT_TRUE(petit::has_top_home_return_visual_cue(friend_hud.view(), mapper));
    EXPECT_FALSE(petit::has_top_home_return_visual_cue(own_hud.view(), mapper));
    EXPECT_FALSE(petit::has_top_home_return_visual_cue(plain_sand.view(), mapper));
}

PETIT_TEST(DockUnstuckFullFriendVisitAndCoastExitFlow) {
    enum class Page {
        StuckInland,
        PhoneMenu,
        YouhuPasserby,
        YouhuFriends,
        InteractPopup,
        CutsceneSkip,
        FriendPlanet,
        HomeConfirm,
        HomeDock,
    };

    Page page = Page::StuckInland;
    DockFakeClock clk;
    DockMockTouch tb;
    int skip_clicks = 0;
    int interact_clicks = 0;
    int visit_clicks = 0;
    int top_home_clicks = 0;
    int move_drags_after_dock = 0;
    double total_cam_dx_after_dock = 0.0;
    int sea_steps_taken = 0;
    bool turned_parallel = false;

    tb.on_click = [&](int x, int y) {
        if (page == Page::StuckInland && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
            page = Page::PhoneMenu;
        } else if (page == Page::PhoneMenu && std::abs(x - 412) <= 35 && std::abs(y - 316) <= 35) {
            page = Page::YouhuPasserby;
        } else if (page == Page::YouhuPasserby && std::abs(x - 384) <= 60 && std::abs(y - 46) <= 30) {
            page = Page::YouhuFriends;
        } else if (page == Page::YouhuFriends && std::abs(x - 1126) <= 70 && std::abs(y - 658) <= 35) {
            ++interact_clicks;
            page = Page::InteractPopup;
        } else if (page == Page::InteractPopup && std::abs(x - 1122) <= 70 && std::abs(y - 434) <= 35) {
            ++visit_clicks;
            page = Page::CutsceneSkip;
        } else if (page == Page::CutsceneSkip && x >= 1100 && y <= 95) {
            ++skip_clicks;
            page = Page::FriendPlanet;
        } else if (page == Page::FriendPlanet && std::abs(x - 728) <= 50 && std::abs(y - 48) <= 45) {
            ++top_home_clicks;
            page = Page::HomeConfirm;
        } else if (page == Page::HomeConfirm && std::abs(x - 768) <= 80 && std::abs(y - 456) <= 45) {
            page = Page::HomeDock;
        }
    };

    tb.on_drag_end = [&](const RecordedDrag& d) {
        if (page != Page::HomeDock) return;
        if (d.contact == petit::VirtualJoystick::kMoveContact) {
            ++move_drags_after_dock;
            // 1 次连续过桥 (align release_after=false -> forward) + 4 步西侧缓冲后进入朝海步进。
            if (move_drags_after_dock > 5) {
                ++sea_steps_taken;
            }
        } else if (d.contact == petit::VirtualJoystick::kCameraContact) {
            total_cam_dx_after_dock += static_cast<double>(d.x1 - d.x0);
            // 默认西侧缓冲(-1) 抵岸后右转 +90° (dx > 50) 使海在左、码头在后。
            if (d.x1 - d.x0 > 50 && sea_steps_taken > 0) {
                turned_parallel = true;
            }
        }
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clk);

    int sand_scroll = 0;
    DockScriptFrames frames{[&](int) -> petit::Image {
        if (page == Page::FriendPlanet) {
            return make_friend_planet_hud_frame(/*with_home_door=*/true);
        }
        if (page == Page::HomeDock) {
            if (turned_parallel) {
                return make_ocean_side_frame(/*right_side=*/false);
            }
            if (sea_steps_taken >= 2) {
                return make_ocean_ahead_frame(0.55);
            }
            if (sea_steps_taken == 1) {
                return make_ocean_ahead_frame(0.22);
            }
            sand_scroll += 45;
            return make_sand_frame(sand_scroll);
        }
        return make_sand_frame(0);
    }};

    DockScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add = [&](const char* txt, int x, int y) {
            if (hit_in_roi(x, y, roi)) out.push_back({txt, {x - 24, y - 12, 48, 24}, 0.98});
        };
        switch (page) {
            case Page::PhoneMenu:
                add("友呼", 412, 316);
                add("奇物商城", 198, 240);
                break;
            case Page::YouhuPasserby:
                add("星空过客", 160, 46);
                add("星空好友", 384, 46);
                break;
            case Page::YouhuFriends:
                add("星空过客", 160, 46);
                add("星空好友", 384, 46);
                add("5小时前在线", 220, 210);
                add("互动", 1126, 658);
                break;
            case Page::InteractPopup:
                add("星空好友", 384, 46);
                add("拜访星球", 1122, 434);
                break;
            case Page::CutsceneSkip:
                add("跳过", 1180, 48);
                break;
            case Page::FriendPlanet:
                add("回家", 728, 48);
                add("活动中心", 880, 48);
                break;
            case Page::HomeConfirm:
                add("确认", 768, 456);
                break;
            case Page::HomeDock:
                add("活动中心", 880, 48);
                break;
            default:
                break;
        }
        return out;
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::UnstuckConfig cfg{};
    cfg.enable_visit_unstuck = true;
    cfg.exit_dock_to_coast = true;
    cfg.cooldown_s = 0.0;
    petit::nav::UnstuckState st{};

    const auto res = petit::try_unstuck_recovery(ctx, &stick, nullptr, cfg, st);
    EXPECT_TRUE(res.attempted);
    EXPECT_TRUE(res.recovered);
    EXPECT_TRUE(res.exited_dock_to_coast);
    EXPECT_EQ(res.tier_used, 2);
    EXPECT_EQ(interact_clicks, 1);
    EXPECT_EQ(visit_clicks, 1);
    EXPECT_EQ(skip_clicks, 1);
    EXPECT_EQ(top_home_clicks, 1);
    EXPECT_TRUE(turned_parallel);
    EXPECT_TRUE(total_cam_dx_after_dock > 100.0); // 180° - 90° 净正向转角
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(DockExitSwitchesToEastBufferOnWestStallAndScansForSea) {
    DockFakeClock clk;
    DockMockTouch tb;
    int move_count = 0;
    double cumulative_yaw_dx = 0.0;
    bool moved_east = false;
    bool scan_found_sea = false;
    bool final_left_turn = false;

    tb.on_drag_end = [&](const RecordedDrag& d) {
        if (d.contact == petit::VirtualJoystick::kMoveContact) {
            ++move_count;
            if (d.x1 > d.x0 + 40) {
                moved_east = true;
            }
        } else if (d.contact == petit::VirtualJoystick::kCameraContact) {
            const double dx = static_cast<double>(d.x1 - d.x0);
            cumulative_yaw_dx += dx;
            // 180° 先验后走 2 步未见海触发 60° 环扫；环扫第 1 个扇区后（累计 >1600px）模拟发现大海。
            if (cumulative_yaw_dx > 1600.0 && !scan_found_sea) {
                scan_found_sea = true;
            }
            if (scan_found_sea && dx < -100.0 && move_count >= 9) {
                final_left_turn = true;
            }
        }
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clk);

    // 西侧前 2 段返回静态相同画面模拟遇阻 -> 切东侧缓冲；环扫发现大海后切右海交棒帧。
    DockScriptFrames frames{[&](int) -> petit::Image {
        if (final_left_turn) {
            return make_ocean_side_frame(/*right_side=*/true);
        }
        if (scan_found_sea) {
            return make_ocean_ahead_frame(0.55);
        }
        return make_sand_frame(0);
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::DockExitToCoastConfig dcfg{};
    dcfg.lateral_stall_mad = 4.5;
    dcfg.enable_visual_sea_scan = true;
    const auto r = petit::navigate_out_of_dock_to_coast(ctx, stick, dcfg);

    EXPECT_TRUE(r.completed);
    EXPECT_EQ(r.buffer_direction, 1); // 西侧卡滞成功切换东侧
    EXPECT_TRUE(moved_east);
    EXPECT_TRUE(r.used_visual_scan);   // 触发 360° 视觉环扫自动锁海
    EXPECT_TRUE(r.reached_coast);
    EXPECT_EQ(r.final_side, petit::OceanSide::Right);
    EXPECT_TRUE(r.final_ocean_ratio >= 0.14);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(DockUnstuckRejectsFalseSuccessWhenStillOnFriendPlanet) {
    DockFakeClock clk;
    DockMockTouch tb;
    bool in_phone = false;
    bool in_friends = false;
    bool on_friend_planet = false;

    tb.on_click = [&](int x, int y) {
        if (!in_phone && !on_friend_planet && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
            in_phone = true;
        } else if (in_phone && std::abs(x - 412) <= 35 && std::abs(y - 316) <= 35) {
            in_phone = false;
            in_friends = true;
        } else if (in_friends && std::abs(x - 1122) <= 70 && std::abs(y - 434) <= 35) {
            in_friends = false;
            on_friend_planet = true;
        }
        // 故意让点击「回家」无效，角色始终滞留好友星球（顶栏持续出现「回家」）
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    DockScriptFrames frames{[&](int) -> petit::Image {
        if (on_friend_planet) return make_friend_planet_hud_frame(/*with_home_door=*/true);
        return make_sand_frame(0);
    }};
    DockScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add = [&](const char* txt, int x, int y) {
            if (hit_in_roi(x, y, roi)) out.push_back({txt, {x - 24, y - 12, 48, 24}, 0.98});
        };
        if (in_phone) {
            add("友呼", 412, 316);
        } else if (in_friends) {
            add("星空好友", 384, 46);
            add("2小时前在线", 220, 210);
            add("拜访星球", 1122, 434);
        } else if (on_friend_planet) {
            add("回家", 728, 48);
            add("活动中心", 880, 48);
        }
        return out;
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::UnstuckConfig cfg{};
    cfg.enable_visit_unstuck = true;
    cfg.cooldown_s = 0.0;
    petit::nav::UnstuckState st{};

    const auto res = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
    EXPECT_TRUE(res.attempted);
    EXPECT_FALSE(res.recovered); // 滞留好友星球绝不假报脱卡成功
}

PETIT_TEST(CoastalUnknownConfigKeyIgnoredAndDisabledUnstuckZeroClicks) {
    // 1. 通用未知配置键由 JSON 解析器天然静默忽略，不影响已知字段解析。
    const std::string coastal_json = R"({
        "max_catches": 12,
        "patrol_minutes": 10,
        "unknown_obsolete_flag": true,
        "enable_visit_unstuck": false
    })";
    const auto fish_cfg = petit::PatrolFishingConfig::from_json(coastal_json);
    EXPECT_EQ(fish_cfg.max_catches, 12);
    EXPECT_FALSE(fish_cfg.enable_visit_unstuck);

    const auto validated = petit::parse_and_validate_patrol_fishing_config(
        coastal_json, 55.0, "PetitCoastalFishing");
    EXPECT_TRUE(validated.ok);
    EXPECT_TRUE(validated.reject_code.empty());
    EXPECT_EQ(validated.config.max_catches, 12);
    EXPECT_FALSE(validated.config.enable_visit_unstuck);

    const std::string pickup_json = R"({
        "patrol_minutes": 8,
        "unknown_obsolete_flag": true,
        "enable_visit_unstuck": false
    })";
    const auto pickup_cfg = petit::CoastalPickupConfig::from_json(pickup_json);
    EXPECT_NEAR(pickup_cfg.patrol_minutes, 8.0, 1e-6);
    EXPECT_FALSE(pickup_cfg.enable_visit_unstuck);

    // 2. 即使处于主世界且未启用拜访脱卡，try_unstuck_recovery 必须零点击，绝不打开手机或设置页点击「脱离卡死」。
    DockFakeClock clk;
    DockMockTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    DockScriptFrames frames{[](int) { return make_sand_frame(0); }};
    DockScriptOcr ocr{[](const petit::Rect&) {
        return std::vector<petit::OcrHit>{
            {"设置", {200, 650, 40, 20}, 0.99},
            {"脱离卡死", {500, 300, 80, 24}, 0.99},
        };
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::UnstuckConfig ucfg{};
    ucfg.enable_visit_unstuck = validated.config.enable_visit_unstuck;
    petit::nav::UnstuckState ust{};
    const auto ur = petit::try_unstuck_recovery(ctx, nullptr, nullptr, ucfg, ust);
    EXPECT_FALSE(ur.attempted);
    EXPECT_FALSE(ur.recovered);
    EXPECT_EQ(ur.tier_used, 0);
    EXPECT_EQ(static_cast<int>(tb.clicks.size()), 0);
}

PETIT_TEST(DockUnstuckWaitsThrough10sBlackLoadingWithoutEarlyBreak) {
    enum class Page {
        Inland,
        PhoneMenu,
        YouhuFriends,
        InteractPopup,
        BlackLoadingToFriend,
        FriendPlanet,
        HomeConfirm,
        HomeDock,
    };

    Page page = Page::Inland;
    DockFakeClock clk;
    DockMockTouch tb;
    double depart_t = -1.0;
    int phone_clicks_while_loading = 0;
    int top_home_clicks = 0;
    int move_drags_after_dock = 0;
    int sea_steps = 0;
    bool turned_parallel = false;

    tb.on_click = [&](int x, int y) {
        if (page == Page::Inland && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
            page = Page::PhoneMenu;
        } else if (page == Page::PhoneMenu && std::abs(x - 412) <= 35 && std::abs(y - 316) <= 35) {
            page = Page::YouhuFriends;
        } else if (page == Page::YouhuFriends && std::abs(x - 1126) <= 70 && std::abs(y - 658) <= 35) {
            page = Page::InteractPopup;
        } else if (page == Page::InteractPopup && std::abs(x - 1122) <= 70 && std::abs(y - 434) <= 35) {
            depart_t = clk.now_s();
            page = Page::BlackLoadingToFriend;
        } else if (page == Page::BlackLoadingToFriend && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
            ++phone_clicks_while_loading;
        } else if (page == Page::FriendPlanet && std::abs(x - 728) <= 50 && std::abs(y - 48) <= 45) {
            ++top_home_clicks;
            page = Page::HomeConfirm;
        } else if (page == Page::HomeConfirm && std::abs(x - 768) <= 80 && std::abs(y - 456) <= 45) {
            page = Page::HomeDock;
        }
    };

    tb.on_drag_end = [&](const RecordedDrag& d) {
        if (page != Page::HomeDock) return;
        if (d.contact == petit::VirtualJoystick::kMoveContact) {
            ++move_drags_after_dock;
            if (move_drags_after_dock > 5) ++sea_steps;
        } else if (d.contact == petit::VirtualJoystick::kCameraContact && d.x1 - d.x0 > 50 && sea_steps > 0) {
            turned_parallel = true;
        }
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clk);

    int sand_scroll = 0;
    DockScriptFrames frames{[&](int) -> petit::Image {
        // 模拟黑屏加载持续 10.5s（超过旧版 7s 反向早退线），之后才落地好友星球。
        if (page == Page::BlackLoadingToFriend) {
            if (depart_t > 0.0 && (clk.now_s() - depart_t) >= 10.5) {
                page = Page::FriendPlanet;
            } else {
                petit::Image blk(1280, 720, 3);
                blk.fill_bgr(5, 5, 5);
                return blk;
            }
        }
        if (page == Page::FriendPlanet) {
            return make_friend_planet_hud_frame(/*with_home_door=*/true);
        }
        if (page == Page::HomeDock) {
            if (turned_parallel) return make_ocean_side_frame(/*right_side=*/false);
            if (sea_steps >= 2) return make_ocean_ahead_frame(0.55);
            if (sea_steps == 1) return make_ocean_ahead_frame(0.22);
            sand_scroll += 45;
            return make_sand_frame(sand_scroll);
        }
        return make_sand_frame(0);
    }};

    DockScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add = [&](const char* txt, int x, int y) {
            if (hit_in_roi(x, y, roi)) out.push_back({txt, {x - 24, y - 12, 48, 24}, 0.98});
        };
        if (page == Page::PhoneMenu) {
            add("友呼", 412, 316);
            add("奇物商城", 198, 240);
        } else if (page == Page::YouhuFriends) {
            add("星空好友", 384, 46);
            add("3小时前在线", 220, 210);
            add("互动", 1126, 658);
        } else if (page == Page::InteractPopup) {
            add("星空好友", 384, 46);
            add("拜访星球", 1122, 434);
        } else if (page == Page::FriendPlanet) {
            add("回家", 728, 48);
            add("活动中心", 880, 48);
        } else if (page == Page::HomeConfirm) {
            add("确认", 768, 456);
        } else if (page == Page::HomeDock) {
            add("活动中心", 880, 48);
        }
        return out;
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::UnstuckConfig cfg{};
    cfg.enable_visit_unstuck = true;
    cfg.exit_dock_to_coast = true;
    cfg.cooldown_s = 0.0;
    petit::nav::UnstuckState st{};

    const auto res = petit::try_unstuck_recovery(ctx, &stick, nullptr, cfg, st);
    EXPECT_TRUE(res.attempted);
    EXPECT_TRUE(res.recovered);
    EXPECT_TRUE(res.exited_dock_to_coast);
    EXPECT_EQ(phone_clicks_while_loading, 0);
    EXPECT_EQ(top_home_clicks, 1);
    EXPECT_TRUE(turned_parallel);
}

PETIT_TEST(DockUnstuckRejectsTimeoutAfterTopHomeWithoutDockExit) {
    auto run_timeout_case = [](bool hang_on_modal) {
        enum class Page { Inland, PhoneMenu, YouhuFriends, InteractPopup, FriendPlanet, HomeConfirm, HungAfterConfirm };
        Page page = Page::Inland;
        DockFakeClock clk;
        DockMockTouch tb;
        int drags_count = 0;

        tb.on_click = [&](int x, int y) {
            if (page == Page::Inland && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
                page = Page::PhoneMenu;
            } else if (page == Page::PhoneMenu && std::abs(x - 412) <= 35 && std::abs(y - 316) <= 35) {
                page = Page::YouhuFriends;
            } else if (page == Page::YouhuFriends && std::abs(x - 1126) <= 70 && std::abs(y - 658) <= 35) {
                page = Page::InteractPopup;
            } else if (page == Page::InteractPopup && std::abs(x - 1122) <= 70 && std::abs(y - 434) <= 35) {
                page = Page::FriendPlanet;
            } else if (page == Page::FriendPlanet && std::abs(x - 728) <= 50 && std::abs(y - 48) <= 45) {
                page = Page::HomeConfirm;
            } else if (page == Page::HomeConfirm && std::abs(x - 768) <= 80 && std::abs(y - 456) <= 45) {
                page = Page::HungAfterConfirm;
            }
        };
        tb.on_drag_end = [&](const RecordedDrag&) { ++drags_count; };

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clk);

        DockScriptFrames frames{[&](int) -> petit::Image {
            if (page == Page::FriendPlanet) {
                return make_friend_planet_hud_frame(/*with_home_door=*/true);
            }
            if (page == Page::HungAfterConfirm) {
                if (hang_on_modal) {
                    // 模拟卡在暖米白居中确认弹窗（与原陆地帧 MAD >> 12）
                    petit::Image dlg(1280, 720, 3);
                    dlg.fill_bgr(25, 25, 25);
                    dlg.fill_rect_bgr({352, 158, 576, 354}, 212, 234, 236);
                    return dlg;
                }
                // 模拟卡在纯黑加载屏（与原陆地帧 MAD >> 12）
                petit::Image blk(1280, 720, 3);
                blk.fill_bgr(5, 5, 5);
                return blk;
            }
            return make_sand_frame(0);
        }};

        DockScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            auto add = [&](const char* txt, int x, int y) {
                if (hit_in_roi(x, y, roi)) out.push_back({txt, {x - 24, y - 12, 48, 24}, 0.98});
            };
            if (page == Page::PhoneMenu) {
                add("友呼", 412, 316);
                add("奇物商城", 198, 240);
            } else if (page == Page::YouhuFriends) {
                add("星空好友", 384, 46);
                add("2小时前在线", 220, 210);
                add("互动", 1126, 658);
            } else if (page == Page::InteractPopup) {
                add("星空好友", 384, 46);
                add("拜访星球", 1122, 434);
            } else if (page == Page::FriendPlanet) {
                add("回家", 728, 48);
                add("活动中心", 880, 48);
            } else if (page == Page::HomeConfirm) {
                add("确认", 768, 456);
            }
            return out;
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::nav::UnstuckConfig cfg{};
        cfg.enable_visit_unstuck = true;
        cfg.exit_dock_to_coast = true;
        cfg.cooldown_s = 0.0;
        petit::nav::UnstuckState st{};

        const auto res = petit::try_unstuck_recovery(ctx, &stick, nullptr, cfg, st);
        EXPECT_TRUE(res.attempted);
        EXPECT_FALSE(res.recovered);
        EXPECT_FALSE(res.exited_dock_to_coast);
        EXPECT_EQ(drags_count, 0); // 超时未实证返航，严禁盲跑出码头动作
    };

    run_timeout_case(/*hang_on_modal=*/false);
    run_timeout_case(/*hang_on_modal=*/true);
}

PETIT_TEST(DockUnstuckClosesResidualYouhuPageOnAbort) {
    enum class Page { MainWorld, PhoneMenu, YouhuAllOnline };
    Page page = Page::MainWorld;
    DockFakeClock clk;
    DockMockTouch tb;
    int close_x_clicks = 0;

    tb.on_click = [&](int x, int y) {
        if (page == Page::MainWorld && std::abs(x - 62) <= 25 && std::abs(y - 34) <= 25) {
            page = Page::PhoneMenu;
        } else if (page == Page::PhoneMenu && std::abs(x - 412) <= 35 && std::abs(y - 316) <= 35) {
            page = Page::YouhuAllOnline;
        } else if (page == Page::YouhuAllOnline && std::abs(x - 1212) <= 30 && std::abs(y - 54) <= 30) {
            ++close_x_clicks;
            page = Page::MainWorld;
        }
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    DockScriptFrames frames{[&](int) -> petit::Image {
        if (page == Page::YouhuAllOnline) {
            // 绘制友呼右侧「星空好友」暖黄激活页签 (285..485, 24..72)
            petit::Image img(1280, 720, 3);
            img.fill_bgr(105, 55, 25);
            img.fill_rect_bgr({288, 26, 192, 42}, 75, 195, 240);
            return img;
        }
        return make_sand_frame(0);
    }};
    DockScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add = [&](const char* txt, int x, int y) {
            if (hit_in_roi(x, y, roi)) out.push_back({txt, {x - 24, y - 12, 48, 24}, 0.98});
        };
        if (page == Page::PhoneMenu) {
            add("友呼", 412, 316);
            add("奇物商城", 198, 240);
        } else if (page == Page::YouhuAllOnline) {
            add("星空好友", 384, 46);
            add("当前在线", 220, 210);
        }
        return out;
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::UnstuckConfig cfg{};
    cfg.enable_visit_unstuck = true;
    cfg.cooldown_s = 0.0;
    petit::nav::UnstuckState st{};

    const auto res = petit::try_unstuck_recovery(ctx, nullptr, nullptr, cfg, st);
    EXPECT_TRUE(res.attempted);
    EXPECT_FALSE(res.recovered);
    EXPECT_EQ(res.message, std::string("深度脱卡未能生效"));
    EXPECT_EQ(close_x_clicks, 1);
    EXPECT_TRUE(page == Page::MainWorld);
}

PETIT_TEST(DockTopHomeReturnTemplateDetectsBrightAndRejectsDimmed) {
    std::filesystem::path res_root;
    for (const auto& cand : {std::filesystem::path("resource/resource"),
                             std::filesystem::path("../resource/resource"),
                             std::filesystem::path("../../resource/resource")}) {
        if (std::filesystem::exists(cand / "image/ui/return_home.png")) {
            res_root = cand;
            break;
        }
    }
    EXPECT_FALSE(res_root.empty());
    petit::ResourceResolver rr(res_root, {});
    const auto p = rr.resolve_image("ui/return_home.png");
    EXPECT_TRUE(p.has_value());
    const auto tpl_res = petit::load_png_file(*p);
    EXPECT_TRUE(tpl_res.ok());
    const petit::Image& tpl = tpl_res.value;
    EXPECT_EQ(tpl.channels(), 4);

    auto composite_onto = [&](double brightness_scale) -> petit::Image {
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(215, 175, 120); // 天空浅蓝背景
        const int ox = 720;
        const int oy = 18;
        for (int y = 0; y < tpl.height(); ++y) {
            for (int x = 0; x < tpl.width(); ++x) {
                const std::uint8_t* sp = tpl.ptr(x, y);
                if (sp[3] > 0) {
                    const auto b = static_cast<std::uint8_t>(std::min(255.0, sp[0] * brightness_scale));
                    const auto g = static_cast<std::uint8_t>(std::min(255.0, sp[1] * brightness_scale));
                    const auto r = static_cast<std::uint8_t>(std::min(255.0, sp[2] * brightness_scale));
                    frame.set_bgr(ox + x, oy + y, b, g, r);
                }
            }
        }
        return frame;
    };

    petit::CoordMapper mapper(1280, 720);
    double score = 0.0;
    const petit::Image bright = composite_onto(1.0);
    const auto hit = petit::find_top_home_return_template(bright.view(), mapper, tpl.view(), 1.0, &score);
    EXPECT_TRUE(hit.has_value());
    EXPECT_TRUE(score > 0.90);
    EXPECT_NEAR(hit->x, 720 + tpl.width() / 2, 2);
    EXPECT_NEAR(hit->y, 18 + tpl.height() / 2, 2);

    // 确认弹窗压暗态（0.35x 亮度）：即使相关性高也必须被均值亮度门限 (>=125) 拒绝
    const petit::Image dimmed = composite_onto(0.35);
    const auto dim_hit = petit::find_top_home_return_template(dimmed.view(), mapper, tpl.view(), 1.0, &score);
    EXPECT_FALSE(dim_hit.has_value());

    // 无图标的本岛画面返回空
    petit::Image empty_sky(1280, 720, 3);
    empty_sky.fill_bgr(215, 175, 120);
    EXPECT_FALSE(petit::find_top_home_return_template(empty_sky.view(), mapper, tpl.view(), 1.0).has_value());
}

PETIT_TEST(DockUnstuckHomeConfirmModalSafetyGuardBlocksLogoutAndPayment) {
    // 1. P1-26：账户登出/注销/切换账号词均被认定为系统退出按钮与危险选项，绝不被 is_explicit_exit_text 误判为可点击取消按钮。
    for (const char* kw : {"退出账号", "退出登录", "登出", "注销", "切换账号", "退出游戏"}) {
        EXPECT_TRUE(petit::detail::recovery::is_game_exit_button_text(kw));
        EXPECT_FALSE(petit::detail::recovery::is_explicit_exit_text(kw));
        EXPECT_TRUE(petit::detail::recovery::is_danger_choice_text(kw));
    }
    EXPECT_TRUE(petit::detail::recovery::is_explicit_exit_text("取消"));
    EXPECT_TRUE(petit::detail::recovery::is_explicit_exit_text("再见"));

    // 2. P1-25：点击好友星球顶栏「回家」后若弹出「确认退出登录」或「立即支付 ¥68」确认框，
    //    confirm_home_modal 接入 evaluate_modal_safety_before_click 必须零点击「确认」并中止。
    auto run_blocked_confirm_case = [](const char* danger_text) {
        bool clicked_top_home = false;
        int confirm_clicks = 0;
        bool stop_flag = false;

        DockFakeClock clk;
        DockMockTouch tb;
        tb.on_click = [&](int x, int y) {
            if (!clicked_top_home && std::abs(x - 728) <= 50 && std::abs(y - 48) <= 45) {
                clicked_top_home = true;
            } else if (clicked_top_home && std::abs(x - 768) <= 80 && std::abs(y - 456) <= 45) {
                ++confirm_clicks;
            }
        };

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clk);

        DockScriptFrames frames{[&](int) -> petit::Image {
            if (!clicked_top_home) {
                return make_friend_planet_hud_frame(/*with_home_door=*/true);
            }
            petit::Image dlg(1280, 720, 3);
            dlg.fill_bgr(25, 25, 25);
            dlg.fill_rect_bgr({352, 158, 576, 354}, 212, 234, 236);
            return dlg;
        }};
        DockScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            auto add = [&](const char* txt, int x, int y) {
                if (hit_in_roi(x, y, roi)) out.push_back({txt, {x - 36, y - 14, 72, 28}, 0.99});
            };
            if (!clicked_top_home) {
                add("回家", 728, 48);
                add("活动中心", 880, 48);
            } else {
                add(danger_text, 640, 290);
                add("确认", 768, 456);
            }
            return out;
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };
        ctx.request_task_stop = [&]() { stop_flag = true; };

        petit::nav::UnstuckConfig cfg{};
        cfg.enable_visit_unstuck = true;
        cfg.cooldown_s = 0.0;
        petit::nav::UnstuckState st{};

        const auto res = petit::try_unstuck_recovery(ctx, &stick, nullptr, cfg, st);
        EXPECT_TRUE(res.attempted);
        EXPECT_FALSE(res.recovered);
        EXPECT_EQ(confirm_clicks, 0);
        EXPECT_TRUE(stop_flag);
    };

    run_blocked_confirm_case("是否确认退出登录");
    run_blocked_confirm_case("立即支付 ¥68");
}

PETIT_TEST(DockExitClearsWoodenRampAndRewindsBestBridgeHeading) {
    // 验证两项 Wave 2 出港修复：
    // 1) 三面环海码头边缘（180° 后仍见 30% 海面，+45° 降至最低 20% 陆桥角，再 +45° 升回 55% 海面）
    //    不再盲目固定 3×45° 停在过转角，而是自动回正到最优陆桥朝向；
    // 2) Step 7 侧转 90° 后若脚下仍在木坡道（pier>=12%），必须先迈离木坡至干沙滩，否则严禁虚报 reached_coast=true。
    DockFakeClock clk;
    DockMockTouch tb;
    int off_ramp_moves = 0;
    bool turned_parallel = false;
    bool cleared_ramp = false;
    bool saw_rewind_bridge = false;
    double cam_yaw_step1 = 0.0;
    double cam_yaw_post_buf = 0.0;
    int move_count = 0;

    tb.on_drag_end = [&](const RecordedDrag& d) {
        if (d.contact == petit::VirtualJoystick::kMoveContact) {
            ++move_count;
            if (turned_parallel) {
                ++off_ramp_moves;
                cleared_ramp = true;
            }
        } else if (d.contact == petit::VirtualJoystick::kCameraContact) {
            const double dx = static_cast<double>(d.x1 - d.x0);
            if (move_count == 0) {
                cam_yaw_step1 += dx;
                if (dx < -40.0) {
                    saw_rewind_bridge = true;
                }
            } else if (move_count >= 5) {
                cam_yaw_post_buf += dx;
                // Step 5 (180° ≈ 837px) 后进入 Step 7 (+90° ≈ 418px -> 累计 > 1050px) 才切入木坡交棒测试帧。
                if (cam_yaw_post_buf >= 1050.0 && !turned_parallel) {
                    turned_parallel = true;
                }
            }
        }
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clk);

    auto make_wooden_ramp_left_sea = []() -> petit::Image {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(185, 218, 228); // 浅白干沙滩 (V=228, S=48)，不混入木板色域
        img.fill_rect_bgr({20, 80, 560, 580}, 195, 125, 18); // 左侧真实深海
        // 紧邻左侧海面 (x=580) 的木码头坡道（350x380，覆盖脚下与近脚区，约 13% 全屏、~28% 陆地 < 45% 上限）
        img.fill_rect_bgr({550, 220, 350, 380}, 52, 96, 152);
        return img;
    };
    const auto ramp_probe =
        petit::segment_coastal_scene(make_wooden_ramp_left_sea().view(), nullptr, &mapper, /*allow_onnx=*/false);
    EXPECT_TRUE(ramp_probe.pier_ratio >= 0.12);

    bool in_step5_or_later = false;
    int step1_probes = 0;
    DockScriptFrames frames{[&](int) -> petit::Image {
        if (move_count == 0) {
            const int idx = step1_probes++;
            if (idx == 0) {
                return make_ocean_ahead_frame(0.60); // 初始面向大海
            }
            if (idx == 1) {
                return make_ocean_ahead_frame(0.55); // 180° 后仍是大海
            }
            if (idx == 2) {
                return make_ocean_ahead_frame(0.50); // +45° 仍是大海
            }
            if (idx == 3) {
                // +90° (fix=2) 对准陆桥方向（海面最低 30% 但 >=24% 不触发早停），
                // 验证扫描 5 步后按最短角 (2-5)*45° = -135° 反向回正到此最佳角。
                petit::Image best = make_ocean_ahead_frame(0.30);
                best.fill_rect_bgr({500, 380, 280, 220}, 40, 169, 63); // 远方绿树陆地
                return best;
            }
            return make_ocean_ahead_frame(0.58); // 后续角度全是大海
        }
        if (turned_parallel) {
            // 侧转 90° 后首帧站在木坡道上；迈离木坡 1 步后切为干净左海沙滩帧
            return cleared_ramp ? make_ocean_side_frame(/*right_side=*/false) : make_wooden_ramp_left_sea();
        }
        if (in_step5_or_later) {
            return make_ocean_ahead_frame(0.50); // Step 5/6 面向大海直抵海岸
        }
        return make_sand_frame(move_count * 40);
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view msg) {
        if (msg.find("已走出码头桥并留足沙滩缓冲") != std::string_view::npos) {
            in_step5_or_later = true;
            cam_yaw_post_buf = 0.0;
        }
    };

    petit::DockExitToCoastConfig dcfg{};
    dcfg.align_camera_behind_spawn = true;
    dcfg.force_turn_180_to_bridge = true;
    dcfg.lateral_stall_mad = 4.5;
    const auto r = petit::navigate_out_of_dock_to_coast(ctx, stick, dcfg);

    EXPECT_TRUE(r.completed);
    EXPECT_TRUE(saw_rewind_bridge);
    EXPECT_TRUE(off_ramp_moves >= 1);
    EXPECT_TRUE(r.reached_coast);
    EXPECT_FALSE(r.final_pier_detected);
    EXPECT_EQ(r.final_side, petit::OceanSide::Left);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(DockExitStep6PierAvoidMovesOppositeToStep4ScreenAxisAfter180Turn) {
    // 回归防错（Shift Left）：Step 5 已水平转镜 180° 面向大海，
    // 此时 Step 6 检测到前方/脚下仍近木码头时，东侧缓冲(+1) 继续远离码头须向左(dx<0, angle=PI)而非向右(+x)回踩木坡。
    DockFakeClock clk;
    DockMockTouch tb;
    int move_count = 0;
    bool in_step5_or_later = false;
    bool saw_step6_avoid_left = false;
    bool saw_step6_avoid_wrong_right = false;
    bool avoided_pier_once = false;
    double step5_cam_dx = 0.0;

    tb.on_drag_end = [&](const RecordedDrag& d) {
        if (d.contact == petit::VirtualJoystick::kMoveContact) {
            ++move_count;
            if (in_step5_or_later && step5_cam_dx >= 700.0 && !avoided_pier_once) {
                avoided_pier_once = true;
                if (d.x1 < d.x0 - 20) {
                    saw_step6_avoid_left = true;
                } else if (d.x1 > d.x0 + 20) {
                    saw_step6_avoid_wrong_right = true;
                }
            }
        } else if (d.contact == petit::VirtualJoystick::kCameraContact) {
            if (in_step5_or_later) {
                step5_cam_dx += static_cast<double>(d.x1 - d.x0);
            }
        }
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clk);

    auto make_step6_pier_ahead = []() -> petit::Image {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(185, 218, 228);
        img.fill_rect_bgr({40, 80, 1200, 260}, 195, 125, 18); // 上方深海
        img.fill_rect_bgr({480, 280, 340, 320}, 52, 96, 152); // 脚下与前方木码头坡道
        return img;
    };

    DockScriptFrames frames{[&](int) -> petit::Image {
        if (in_step5_or_later && step5_cam_dx >= 700.0) {
            if (!avoided_pier_once) {
                return make_step6_pier_ahead(); // Step 6 初始帧命中木码头 -> 必须沿左(-x)避开
            }
            return make_ocean_side_frame(/*right_side=*/true);
        }
        // Step 4 西侧缓冲返回静态帧模拟遇阻 -> 切换东侧缓冲 (+1)
        return make_sand_frame(0);
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view msg) {
        if (msg.find("已走出码头桥并留足沙滩缓冲") != std::string_view::npos) {
            in_step5_or_later = true;
            step5_cam_dx = 0.0;
        }
    };

    petit::DockExitToCoastConfig dcfg{};
    dcfg.align_camera_behind_spawn = false;
    dcfg.lateral_stall_mad = 4.5;
    const auto r = petit::navigate_out_of_dock_to_coast(ctx, stick, dcfg);

    EXPECT_TRUE(r.completed);
    EXPECT_EQ(r.buffer_direction, 1);
    EXPECT_TRUE(saw_step6_avoid_left);
    EXPECT_FALSE(saw_step6_avoid_wrong_right);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(DockExitStep5WideBeachRestoresExact180HeadingInsteadOfSpinningInland) {
    // 通用宽沙滩出港回归（Shift Left）：全俯视 180° 转海且 ±45° 探测均因离水线尚远呈 oc=0% 时，
    // Step 5 必须归位正 180° 向海航向（净偏航 ≈837px，而非单向 +135° 转至 315° 冲回内陆），随后 Step 6 直行抵海。
    DockFakeClock clk;
    DockMockTouch tb;
    bool in_step5 = false;
    bool captured_step6_first_move = false;
    double step5_net_yaw_dx = 0.0;
    double yaw_at_step6_start = 0.0;
    int step6_walks = 0;

    tb.on_drag_end = [&](const RecordedDrag& d) {
        if (d.contact == petit::VirtualJoystick::kCameraContact && in_step5) {
            step5_net_yaw_dx += static_cast<double>(d.x1 - d.x0);
        } else if (d.contact == petit::VirtualJoystick::kMoveContact && in_step5) {
            if (!captured_step6_first_move) {
                captured_step6_first_move = true;
                yaw_at_step6_start = step5_net_yaw_dx;
            }
            ++step6_walks;
        }
    };

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VirtualJoystick stick(guard, mapper, clk);

    DockScriptFrames frames{[&](int) -> petit::Image {
        if (in_step5 && step6_walks >= 2) {
            // 只要 Step 5 保持正 180°（未偏转超过 ±80px），直行 2 步即抵海（随后 Step 7 左/右转 90° 交棒）
            if (std::abs(yaw_at_step6_start - 837.0) <= 80.0) {
                return (std::abs(step5_net_yaw_dx - yaw_at_step6_start) >= 300.0)
                           ? make_ocean_side_frame(/*right_side=*/false)
                           : make_ocean_ahead_frame(0.50);
            }
        }
        return make_sand_frame(step6_walks * 35);
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view msg) {
        if (msg.find("已走出码头桥并留足沙滩缓冲") != std::string_view::npos) {
            in_step5 = true;
            step5_net_yaw_dx = 0.0;
        }
    };

    petit::DockExitToCoastConfig dcfg{};
    dcfg.align_camera_behind_spawn = false;
    dcfg.lateral_stall_mad = 0.0;
    const auto r = petit::navigate_out_of_dock_to_coast(ctx, stick, dcfg);

    EXPECT_TRUE(r.completed);
    EXPECT_TRUE(captured_step6_first_move);
    EXPECT_TRUE(std::abs(yaw_at_step6_start - 837.0) <= 80.0);
    EXPECT_TRUE(r.reached_coast);
    EXPECT_FALSE(r.used_visual_scan);
    EXPECT_EQ(guard.active_count(), 0);
}
