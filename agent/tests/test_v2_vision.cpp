#include "test_framework.hpp"

#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <limits>
#include <random>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/common/runtime/log.hpp"
#include "petit/common/runtime/op_tracer.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/png_loader.hpp"
#include "petit/pond.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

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

class TraceTouchBackend final : public petit::ITouchBackend {
public:
    struct Ev {
        std::string op;
        int contact = 0;
        int x = 0;
        int y = 0;
    };
    std::vector<Ev> events;

    bool touch_down(int c, int x, int y, int) override {
        events.push_back({"down", c, x, y});
        return true;
    }
    bool touch_move(int c, int x, int y, int) override {
        events.push_back({"move", c, x, y});
        return true;
    }
    bool touch_up(int c) override {
        events.push_back({"up", c, 0, 0});
        return true;
    }
    bool click(int x, int y, int c, int) override {
        events.push_back({"click", c, x, y});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int c, int) override {
        events.push_back({"swipe", c, x2 - x1, y2 - y1});
        return true;
    }
};

class MockFishEngine final : public petit::IFishInferenceEngine {
public:
    bool avail = true;
    int calls = 0;
    int src_w = 1280;
    int src_h = 720;
    std::vector<petit::FishDetection> next_dets;

    bool is_loaded() const override { return avail; }
    petit::Result<petit::RawYoloTensor> run(const std::vector<float>&, int input_w, int input_h) override {
        ++calls;
        const double scale = std::min(static_cast<double>(input_w) / static_cast<double>(src_w),
                                      static_cast<double>(input_h) / static_cast<double>(src_h));
        const int rw = std::max(1, static_cast<int>(std::lround(src_w * scale)));
        const int rh = std::max(1, static_cast<int>(std::lround(src_h * scale)));
        const double pad_x = static_cast<double>((input_w - rw) / 2);
        const double pad_y = static_cast<double>((input_h - rh) / 2);
        petit::RawYoloTensor t{};
        t.dim0 = 1;
        t.dim1 = static_cast<int>(next_dets.size());
        t.dim2 = 6;
        t.data.reserve(next_dets.size() * 6u);
        for (const auto& d : next_dets) {
            t.data.push_back(static_cast<float>(d.x1 * scale + pad_x));
            t.data.push_back(static_cast<float>(d.y1 * scale + pad_y));
            t.data.push_back(static_cast<float>(d.x2 * scale + pad_x));
            t.data.push_back(static_cast<float>(d.y2 * scale + pad_y));
            t.data.push_back(static_cast<float>(d.score));
            t.data.push_back(static_cast<float>(d.class_id));
        }
        return petit::Result<petit::RawYoloTensor>::success(std::move(t));
    }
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

} // namespace

PETIT_TEST(CoordMapperV2All18PointsAnd33Rois) {
    static constexpr std::array<const char*, 18> kPoints = {
        "cast_button", "eat_button", "dialogue_continue", "tool_wheel", "wheel_rod", "overeat_cancel",
        "joystick_center", "camera_drag_center", "interact_button", "jump_button", "sprint_button",
        "phone_button", "close_button", "title_start_button", "reward_dismiss",
        "rhythm_key_a", "rhythm_key_w", "rhythm_key_d",
    };
    static constexpr std::array<const char*, 33> kRois = {
        "bite_search", "red_line", "fish_detect", "rod_action", "hunger_zero", "food_slot",
        "low_stamina_strip", "low_stamina_toast", "center_toast", "bubble_interior", "bubble_quote",
        "dialogue_choice", "dialogue_dots", "dialogue_arrow", "dialogue_text", "catch_toast", "overeat_choice",
        "title_btn", "top_right_hud", "phone_dock", "phone_apps", "center_dialog", "reward_prompt",
        "reward_title", "close_x", "catch_search", "pickup_prompt", "item_tag", "jump_prompt",
        "cook_skip", "rhythm_banner", "rhythm_host", "beacon_search",
    };

    petit::CoordMapper m720(1280, 720);
    // 对齐 default_anchors.json 默认值。
    EXPECT_EQ(m720.point("tool_wheel"), (petit::Point{1165, 360}));
    EXPECT_EQ(m720.point("overeat_cancel"), (petit::Point{798, 490}));
    EXPECT_EQ(m720.point("joystick_center"), (petit::Point{266, 523}));
    EXPECT_EQ(m720.point("camera_drag_center"), (petit::Point{660, 290}));
    EXPECT_EQ(m720.point("jump_button"), (petit::Point{992, 411}));
    EXPECT_EQ(m720.roi("jump_prompt"), (petit::Rect{924, 343, 136, 136}));
    EXPECT_EQ(m720.point("title_start_button"), (petit::Point{640, 590}));
    EXPECT_EQ(m720.roi("title_btn"), (petit::Rect{480, 545, 320, 95}));
    EXPECT_EQ(m720.roi("beacon_search"), (petit::Rect{20, 40, 1240, 610}));

    for (const char* p : kPoints) {
        EXPECT_TRUE(m720.has_point(p));
        const auto pt = m720.point(p);
        EXPECT_TRUE(pt.x >= 0 && pt.x <= 1280 && pt.y >= 0 && pt.y <= 720);
    }
    for (const char* r : kRois) {
        EXPECT_TRUE(m720.has_roi(r));
        const auto rc = m720.roi(r);
        EXPECT_FALSE(rc.empty());
        EXPECT_TRUE(rc.x >= 0 && rc.y >= 0 && rc.right() <= 1280 && rc.bottom() <= 720);
    }

    // 真机横屏 2780x1264 + 挖孔安全区 (left=96, bottom=48)。
    petit::CoordMapper m_phone(2780, 1264, {96, 0, 0, 48});
    for (const char* p : kPoints) {
        const auto pt = m_phone.point(p);
        EXPECT_TRUE(pt.x >= 0 && pt.x <= 2780 && pt.y >= 0 && pt.y <= 1264);
    }
    for (const char* r : kRois) {
        const auto rc = m_phone.roi(r);
        EXPECT_FALSE(rc.empty());
        EXPECT_TRUE(rc.x >= 0 && rc.y >= 0 && rc.right() <= 2780 && rc.bottom() <= 1264);
    }
}

PETIT_TEST(VirtualJoystickMultitouchAndAccessibilityDowngrade) {
    petit::CoordMapper mapper(1280, 720);
    SimClock clock;

    // 1. Native Shizuku：contact 0 推杆同时 contact 1 视角拖拽、contact 2 动作点击 + 异常 RAII 释放。
    {
        TraceTouchBackend be;
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        bool caught = false;
        try {
            petit::VirtualJoystick stick(guard, mapper, clock);
            EXPECT_TRUE(stick.is_multitouch());
            EXPECT_TRUE(stick.walk_forward(1.0));
            EXPECT_TRUE(guard.is_pressed(0));
            // 并发转视角（contact 1）与动作点击（contact 2）期间，contact 0 始终保持按下。
            EXPECT_TRUE(stick.drag_camera(120.0, -40.0, 3, 0.01));
            EXPECT_TRUE(guard.is_pressed(0));
            EXPECT_TRUE(stick.tap_slot("jump_button", 0.03));
            EXPECT_TRUE(guard.is_pressed(0));
            // 180° 掉头应经过圆心平滑插值。
            const std::size_t before_turn = be.events.size();
            EXPECT_TRUE(stick.walk_backward(1.0));
            EXPECT_TRUE(be.events.size() >= before_turn + 3);
            throw std::runtime_error("abort");
        } catch (const std::runtime_error&) {
            caught = true;
        }
        EXPECT_TRUE(caught);
        EXPECT_EQ(guard.active_count(), 0);
        bool saw_c1 = false, saw_c2 = false;
        for (const auto& ev : be.events) {
            if (ev.contact == 1) saw_c1 = true;
            if (ev.contact == 2) saw_c2 = true;
        }
        EXPECT_TRUE(saw_c1 && saw_c2);
    }

    // 2. Accessibility 降级：绝不发出 contact >= 1，且分段单指短步走。
    {
        TraceTouchBackend be;
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Accessibility));
        petit::VirtualJoystick stick(guard, mapper, clock);
        EXPECT_FALSE(stick.is_multitouch());
        EXPECT_TRUE(stick.step_move(-petit::VirtualJoystick::kPi * 0.5, 1.0, 1.0));
        EXPECT_TRUE(stick.drag_camera(140.0, 0.0, 4, 0.015));
        EXPECT_TRUE(stick.tap_slot("interact_button", 0.04));
        int swipes = 0;
        for (const auto& ev : be.events) {
            EXPECT_EQ(ev.contact, 0);
            if (ev.op == "swipe") ++swipes;
        }
        EXPECT_TRUE(swipes >= 3); // 1.0s 分成 >=3 段短步 + 视角 swipe
    }

    // 3. drag_camera 单段限幅 |dx|<=220*s, |dy|<=130*s，超限时自动拆段回中。
    {
        TraceTouchBackend be;
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        EXPECT_TRUE(stick.drag_camera(500.0, 280.0, 2, 0.01)); // ceil(max(500/220, 280/130)) = 3 段
        int c1_downs = 0, c1_ups = 0;
        for (const auto& ev : be.events) {
            if (ev.contact != 1) continue;
            if (ev.op == "down") {
                ++c1_downs;
                EXPECT_EQ(ev.x, 660);
                EXPECT_EQ(ev.y, 290);
            } else if (ev.op == "move") {
                EXPECT_TRUE(std::abs(ev.x - 660) <= 220);
                EXPECT_TRUE(std::abs(ev.y - 290) <= 130);
            } else if (ev.op == "up") {
                ++c1_ups;
            }
        }
        EXPECT_EQ(c1_downs, 3);
        EXPECT_EQ(c1_ups, 3);
    }
    {
        TraceTouchBackend be;
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Accessibility));
        petit::VirtualJoystick stick(guard, mapper, clock);
        EXPECT_TRUE(stick.drag_camera(-400.0, 0.0, 2, 0.01)); // 拆为 2 段，每段 -200
        int sw = 0;
        for (const auto& ev : be.events) {
            EXPECT_EQ(ev.contact, 0);
            if (ev.op == "swipe") {
                ++sw;
                EXPECT_TRUE(std::abs(ev.x) <= 220);
                EXPECT_TRUE(std::abs(ev.y) <= 130);
            }
        }
        EXPECT_EQ(sw, 2);
    }

    // 4. drag_camera 物理帧驻留时长下限：即便调用方传入 4步/12ms 极速参数，大位移拖拽仍强制 >=8 步且总时长 >=0.23s，
    //    避免游戏在真机上吞掉手势导致视角只转 ~1/3。
    {
        TraceTouchBackend be;
        petit::TouchGuard guard(be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);
        const double t0 = clock.now_s();
        EXPECT_TRUE(stick.drag_camera(140.0, 0.0, 4, 0.012, false));
        const double elapsed = clock.now_s() - t0;
        int c1_moves = 0;
        for (const auto& ev : be.events) {
            if (ev.contact == 1 && ev.op == "move") ++c1_moves;
        }
        EXPECT_TRUE(c1_moves >= 8);
        EXPECT_TRUE(elapsed >= 0.23);
    }
}

PETIT_TEST(OrtFishEngineDetailParsingFusionAndGracefulDegrade) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image frame(1280, 720, 3);
    frame.fill_bgr(200, 110, 20);
    petit::Image water(1280, 720, 1, 0);
    for (int y = 120; y < 560; ++y) {
        for (int x = 100; x < 700; ++x) water.row(y)[x] = 255;
    }

    // 无引擎时优雅降级返回空列表。
    EXPECT_TRUE(petit::detect_fish_onnx_fused(frame.view(), mapper, nullptr).empty());

    auto mock_engine = std::make_shared<MockFishEngine>();
    mock_engine->next_dets = {
        {300, 260, 345, 290, 0.88, 0}, // 水内有效
        {950, 260, 995, 290, 0.92, 0}, // 陆地外应被水域掩膜过滤
        {500, 300, 540, 330, 0.86, 0}, // 命中 exclude_xy 椭圆应被排除
    };
    petit::FishDetector det(mock_engine);
    petit::FishOnnxFusionOptions opts{};
    opts.water_mask = water.view();
    opts.exclude_xy = petit::Point{520, 315};
    const auto fused = petit::detect_fish_onnx_fused(frame.view(), mapper, &det, opts);
    EXPECT_EQ(fused.size(), std::size_t{1});
    EXPECT_EQ(fused[0].center(), (petit::Point{323, 275}));
}

PETIT_TEST(WaterVisionMultiLightingWithoutBG12HardLock) {
    // 1. 晴天深海 (B-G >= 14)
    {
        petit::Image img(320, 180, 3);
        img.fill_bgr(120, 175, 200); // 暖沙滩
        img.fill_rect_bgr({0, 25, 170, 140}, 210, 120, 18); // H≈107, S=233, V=210, B-G=90
        const auto r = petit::segment_open_ocean(img.view());
        EXPECT_TRUE(r.ocean_area_720 >= 100000);
        EXPECT_EQ(petit::detect_ocean_side(r.mask_small.view()), petit::OceanSide::Left);
        const auto ca = petit::analyze_coastline(r.mask_small.view(), petit::OceanSide::Left, 165.0);
        EXPECT_TRUE(ca.has_ahead_coast);
        EXPECT_TRUE(ca.steer_err_x_720.has_value());
    }

    // 2. 清晨翡翠 / 暖光青绿海 (B-G = -8 < 12!)
    {
        petit::Image img(320, 180, 3);
        img.fill_bgr(90, 165, 210); // 暖光沙滩上下文 warm_ctx > 0.30
        img.fill_rect_bgr({0, 25, 165, 140}, 152, 160, 30); // H≈88, S=207, V=160, B-G=-8
        const auto r = petit::segment_open_ocean(img.view());
        EXPECT_TRUE(r.ocean_area_720 >= 80000);
        EXPECT_EQ(r.mode, petit::OceanLightingMode::WarmCyanEmerald);
    }

    // 3. 黄昏极晚霞 plum_core (B-G = -2 < 12!)
    {
        petit::Image img(320, 180, 3);
        img.fill_bgr(60, 100, 140); // 暖霞陆地 (R-B=80)
        img.fill_rect_bgr({0, 25, 180, 140}, 86, 88, 108); // R-B=22, R-G=20, B-G=-2, S≈52, V=108
        const auto r = petit::segment_open_ocean(img.view());
        EXPECT_TRUE(r.ocean_area_720 >= 80000);
        EXPECT_EQ(r.mode, petit::OceanLightingMode::PlumTwilight);
    }

    // 4. 强橘红日落 Gray-World (WB 前全屏偏红，WB 后海面 B-G >= 3)
    {
        petit::Image img(320, 180, 3);
        img.fill_bgr(55, 105, 210); // 强橘红沙滩
        img.fill_rect_bgr({0, 25, 145, 140}, 78, 86, 130); // 日落偏红海面，但相对沙滩蓝通道高得多
        const auto est = petit::estimate_scene_illuminant(img.view());
        EXPECT_TRUE(est.is_strong_sunset);
        const auto r = petit::segment_open_ocean(img.view());
        EXPECT_TRUE(r.ocean_area_720 >= 40000);
        EXPECT_TRUE(r.used_gray_world);
        EXPECT_EQ(r.mode, petit::OceanLightingMode::StrongSunsetGrayWorld);
    }

    // 5. 热带浅海 teal_seed (B-G = -25, 邻接白浪 + 湿沙)
    {
        petit::Image img(320, 180, 3);
        img.fill_bgr(110, 120, 122); // 中性灰背景（不触发 warm_ctx）
        img.fill_rect_bgr({0, 25, 150, 140}, 155, 180, 40); // B-G=-25, H≈84, S=198, V=180
        img.fill_rect_bgr({150, 25, 4, 140}, 225, 225, 225); // 白浪
        img.fill_rect_bgr({154, 25, 12, 140}, 115, 145, 165); // 湿沙
        const auto r = petit::segment_open_ocean(img.view());
        EXPECT_TRUE(r.ocean_area_720 >= 60000);
        EXPECT_EQ(r.mode, petit::OceanLightingMode::TropicalTeal);
    }

    // 6. 大地图底栏拦截 + 星空街市运河 + 竞争玩家红浮漂
    {
        petit::Image map_img(320, 180, 3);
        map_img.fill_bgr(180, 140, 100);
        map_img.fill_rect_bgr({0, 160, 320, 20}, 59, 64, 65);
        EXPECT_TRUE(petit::is_map_overlay_frame(map_img.view()));
        const auto rv = petit::segment_river_water(map_img.view());
        EXPECT_TRUE(rv.rejected_map_overlay);

        petit::Image canal_img(640, 360, 3);
        canal_img.fill_bgr(200, 128, 4); // H≈101, S=250, R=4
        EXPECT_TRUE(petit::is_bazaar_canal_water(canal_img.view()));
        canal_img.fill_rect_bgr({300, 170, 6, 6}, 40, 60, 220); // 珊瑚红浮漂
        const auto cm = petit::segment_bazaar_canal(canal_img.view());
        const auto comp = petit::detect_bazaar_competitor(canal_img.view(), cm.view());
        EXPECT_TRUE(comp.detected && comp.is_bobber);
    }

    // 7. 鱼影品质分级与纯视觉暗鱼/金边鱼检测 + 过桥盲走
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image img(640, 360, 3);
        img.fill_bgr(195, 125, 18); // 深海背景
        img.fill_rect_bgr({160, 150, 20, 12}, 135, 58, 12); // 暗鱼影 (H 更偏蓝，V/G 明显下跌)
        img.fill_rect_bgr({420, 160, 14, 10}, 60, 210, 235); // 金边鱼
        const auto shadows = petit::detect_fish_shadows(img.view(), mapper, nullptr, nullptr, false);
        bool saw_dark = false, saw_gold = false;
        for (const auto& s : shadows) {
            if (s.is_gold) saw_gold = true;
            else saw_dark = true;
        }
        EXPECT_TRUE(saw_dark && saw_gold);

        petit::FishShadow f_small{}; f_small.area_px_720 = 110;
        petit::FishShadow f_med{}; f_med.area_px_720 = 260;
        petit::FishShadow f_large{}; f_large.area_px_720 = 560;
        petit::FishShadow f_gold{}; f_gold.area_px_720 = 150; f_gold.is_gold = true;
        EXPECT_EQ(petit::classify_fish_quality(f_small), petit::FishQuality::Small);
        EXPECT_EQ(petit::classify_fish_quality(f_med), petit::FishQuality::Medium);
        EXPECT_EQ(petit::classify_fish_quality(f_large), petit::FishQuality::Large);
        EXPECT_EQ(petit::classify_fish_quality(f_gold), petit::FishQuality::Golden);
        EXPECT_TRUE(petit::matches_target_quality(f_gold, "golden"));
        EXPECT_FALSE(petit::matches_target_quality(f_small, "golden"));
        // gold_priority 保留普通鱼兜底，并在排序时将金鱼置顶
        EXPECT_TRUE(petit::matches_target_quality(f_gold, "gold_priority"));
        EXPECT_TRUE(petit::matches_target_quality(f_small, "gold_priority"));
        f_small.cx = 640; f_small.cy = 400; // 更靠近玩家
        f_gold.cx = 300; f_gold.cy = 250;   // 更远但是金鱼
        std::vector<petit::FishShadow> order_list = {f_small, f_gold};
        petit::sort_fish_shadows(order_list, {640, 410}, "gold_priority");
        EXPECT_TRUE(order_list.front().is_gold);
    }

    // 8. 陆地空心红圈浮标检测
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image land(1280, 720, 3);
        land.fill_bgr(110, 160, 120);
        const int cx = 640, cy = 320;
        for (int a = 0; a < 360; ++a) {
            const double rad = a * 3.14159265 / 180.0;
            for (int t = -2; t <= 2; ++t) {
                const int px = static_cast<int>(std::lround(cx + (42 + t) * std::cos(rad)));
                const int py = static_cast<int>(std::lround(cy + (30 + t) * std::sin(rad)));
                land.set_bgr(px, py, 20, 20, 235);
            }
        }
        const auto red = petit::BobberDetector::detect_red_land_ring(land.view(), mapper);
        EXPECT_TRUE(red.has_value());
        EXPECT_EQ(red->state, petit::BobberState::Red);
    }
}

PETIT_TEST(ExplorationVisionCookingPickupYellowJumpClaimBeaconAndRhythm30Fps) {
    petit::CoordMapper mapper(1280, 720);
    const auto resolver = repo_resolver();

    // 1. CookingDetector：使用真实无键帽 cook_skip_icon.png 与低对比度拒检。
    if (auto p = resolver.resolve_image("exploration/cook_skip_icon.png"); p) {
        auto tpl = petit::load_png_file(*p);
        EXPECT_TRUE(tpl.ok());
        petit::CookingDetector cd;
        cd.set_skip_icon(tpl.value);
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(20, 20, 20);
        blit_image(frame, tpl.value, 1120, 24);
        const auto hit = cd.detect_skip(frame.view(), mapper);
        EXPECT_TRUE(hit.has_value());
        EXPECT_EQ(hit->stage, petit::CookStage::Skip);
    }

    // 2. PickupDetector：雪球屏蔽 + 黑白名单 + 拖尾零 OCR 检测 + 赶海分类 + 签名缓存。
    {
        petit::PickupFilterConfig pcfg{};
        pcfg.block_snowball = true;
        pcfg.extra_whitelist = petit::split_keyword_list("打开宝箱，摸鱼");
        pcfg.extra_blacklist = petit::split_keyword_list("拾取炸弹");
        EXPECT_TRUE(petit::is_pickup_text_allowed("拾取", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("采集贝壳", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("采摘", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("摇晃", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("摇树", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("挖掘", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("捡起", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("摸取", pcfg));
        EXPECT_TRUE(petit::is_pickup_text_allowed("打开宝箱", pcfg));
        EXPECT_FALSE(petit::is_pickup_text_allowed("坐下", pcfg));
        EXPECT_FALSE(petit::is_pickup_text_allowed("收回", pcfg));
        EXPECT_FALSE(petit::is_pickup_text_allowed("艾莎莎尼", pcfg));
        EXPECT_FALSE(petit::is_pickup_text_allowed("拾取雪球", pcfg));
        EXPECT_FALSE(petit::is_pickup_text_allowed("拾取炸弹", pcfg));

        EXPECT_EQ(petit::classify_coastal_item("碎贝壳"), petit::CoastalItemKind::Shell);
        EXPECT_EQ(petit::classify_coastal_item("粉珊瑚枝"), petit::CoastalItemKind::Coral);
        EXPECT_EQ(petit::classify_coastal_item("雪球"), petit::CoastalItemKind::NonTarget);
        EXPECT_EQ(petit::classify_coastal_item("艾莎莎尼"), petit::CoastalItemKind::PierNpc);
        EXPECT_FALSE(petit::coastal_item_matches_filter(petit::CoastalItemKind::NonTarget, "all"));
        EXPECT_FALSE(petit::coastal_item_matches_filter(petit::CoastalItemKind::PierNpc, "all"));

        // 零 OCR 拖尾文字检测。
        petit::Image pill_frame(1280, 720, 3);
        pill_frame.fill_bgr(120, 120, 120);
        pill_frame.fill_rect_bgr({900, 340, 160, 28}, 43, 46, 54);
        pill_frame.fill_rect_bgr({968, 348, 28, 12}, 190, 205, 210); // 奶白「雪球」尾字
        EXPECT_TRUE(petit::PickupDetector::has_trailing_pill_text(pill_frame.view(), {902, 344, 48, 20}, 1.0));

        // 签名缓存命中与过期。
        petit::PickupDetector pd;
        const auto sig = petit::PickupDetector::compute_pill_signature(pill_frame.view(), {900, 340, 160, 28});
        pd.remember_rejected(sig, 10.0);
        EXPECT_TRUE(pd.is_signature_rejected(sig.view(), 11.0));
        EXPECT_FALSE(pd.is_signature_rejected(sig.view(), 12.0));

        // 手机端炭棕交互胶囊扫描：支持多行堆叠并拒绝无文字纯暗块。
        petit::Image dark_pills(1280, 720, 3);
        dark_pills.fill_bgr(140, 175, 195);
        dark_pills.fill_rect_bgr({682, 340, 234, 56}, 43, 47, 54);
        dark_pills.fill_rect_bgr({710, 358, 36, 16}, 215, 228, 232); // 奶白文字
        dark_pills.fill_rect_bgr({682, 412, 234, 56}, 45, 48, 55);
        dark_pills.fill_rect_bgr({710, 430, 36, 16}, 210, 224, 230); // 第 2 行堆叠胶囊
        dark_pills.fill_rect_bgr({682, 484, 234, 52}, 43, 47, 54);   // 无文字纯暗块 -> 必须过滤
        const auto detected = petit::PickupDetector::detect_dark_interact_pills(dark_pills.view(), mapper);
        EXPECT_EQ(detected.size(), std::size_t{2});
        EXPECT_TRUE(detected[0].y < detected[1].y);
    }

    // 3. YellowIconCatchDetector：真实 tongs_catch_icon.png / bug_catch_icon.png + 双模板互判防串触发。
    if (auto p = resolver.resolve_image("exploration/tongs_catch_icon.png"); p) {
        auto tpl = petit::load_png_file(*p);
        EXPECT_TRUE(tpl.ok());
        petit::YellowIconCatchDetector yd;
        EXPECT_TRUE(yd.load_from_resolver(resolver).ok());
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(60, 90, 60);
        blit_image(frame, tpl.value, 540, 260);
        const auto th = yd.detect_tongs(frame.view(), mapper);
        EXPECT_TRUE(th.has_value());
        EXPECT_TRUE(th->score >= 0.82);
        EXPECT_FALSE(yd.detect_bug(frame.view(), mapper).has_value());
    }
    if (auto pb = resolver.resolve_image("exploration/bug_catch_icon.png"); pb) {
        auto btpl = petit::load_png_file(*pb);
        EXPECT_TRUE(btpl.ok());
        petit::YellowIconCatchDetector yd;
        EXPECT_TRUE(yd.load_from_resolver(resolver).ok());
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(60, 90, 60);
        blit_image(frame, btpl.value, 540, 260);
        const auto bh = yd.detect_bug(frame.view(), mapper);
        EXPECT_TRUE(bh.has_value());
        EXPECT_TRUE(bh->score >= 0.82);
        EXPECT_FALSE(yd.detect_tongs(frame.view(), mapper).has_value());
    }

    // 4. JumpPromptDetector：真实跳跃图标模板 + 同心金黄环盘 + 中心小人剪影校验（彻底拒绝纯黄色块/黄圆/无小人假图标）。
    {
        petit::JumpPromptDetector::clear_icon_template();
        petit::Image low(1280, 720, 3, 20);
        EXPECT_FALSE(petit::JumpPromptDetector::is_visible(low.view(), mapper));

        // 纯黄色紧凑块（无跳跃小人图标）必须严格拒绝，防止金色沙滩/花海/黄砖误触跳跃。
        petit::Image solid_yellow(1280, 720, 3, 20);
        solid_yellow.fill_rect_bgr({952, 371, 80, 80}, 20, 215, 240);
        EXPECT_FALSE(petit::JumpPromptDetector::is_visible(solid_yellow.view(), mapper));

        // 黄色圆盘 + 随便画一个白方块（非跳跃小人）必须拒绝。
        petit::Image fake_square_btn(1280, 720, 3, 20);
        fake_square_btn.fill_rect_bgr({954, 373, 76, 76}, 20, 195, 245);
        fake_square_btn.fill_rect_bgr({982, 401, 20, 20}, 245, 245, 245);
        EXPECT_FALSE(petit::JumpPromptDetector::is_visible(fake_square_btn.view(), mapper));

        // 真实比例的同心金黄环 + 中心米白跳跃小人图标 -> 必须稳定命中。
        petit::Image real_btn(1280, 720, 3, 20);
        petit::JumpPromptDetector::draw_test_icon(real_btn, mapper);
        EXPECT_TRUE(petit::JumpPromptDetector::is_visible(real_btn.view(), mapper));

        petit::Image full(1280, 720, 3, 20);
        full.fill_rect_bgr({924, 343, 136, 136}, 20, 215, 240); // 100% 纯黄过饱和
        EXPECT_FALSE(petit::JumpPromptDetector::is_visible(full.view(), mapper));

        // #871：触及 ROI 边界的黄色背景/花海必须拒绝。
        petit::Image edge_yellow(1280, 720, 3, 20);
        edge_yellow.fill_rect_bgr({924, 343, 72, 90}, 20, 215, 240);
        EXPECT_FALSE(petit::JumpPromptDetector::is_visible(edge_yellow.view(), mapper));

        // #1079：向阳草地（H≈31）铺满 ROI + 真实跳跃图标 -> 仍应稳定命中。
        petit::Image grass_with_btn(1280, 720, 3, 20);
        grass_with_btn.fill_rect_bgr({924, 343, 136, 136}, 25, 215, 208); // H≈31 向阳草地
        petit::JumpPromptDetector::draw_test_icon(grass_with_btn, mapper);
        EXPECT_TRUE(petit::JumpPromptDetector::is_visible(grass_with_btn.view(), mapper));

        // #1079：向阳草地 + 无中心跳跃小人图标的纯暖黄景物块 -> 必须拒绝。
        petit::Image grass_no_glyph(1280, 720, 3, 20);
        grass_no_glyph.fill_rect_bgr({924, 343, 136, 136}, 25, 215, 208);
        grass_no_glyph.fill_rect_bgr({954, 373, 76, 76}, 20, 195, 245);
        EXPECT_FALSE(petit::JumpPromptDetector::is_visible(grass_no_glyph.view(), mapper));

        // 外部真实 PNG 模板（resource/resource/image/exploration/jump_prompt_icon.png）加载与实拍贴合校验。
        if (auto jp = resolver.resolve_image("exploration/jump_prompt_icon.png"); jp) {
            auto jimg = petit::load_png_file(*jp);
            EXPECT_TRUE(jimg.ok());
            if (jimg.ok()) {
                EXPECT_TRUE(petit::JumpPromptDetector::load_from_resolver(resolver).ok());
                petit::Image real_png_frame(1280, 720, 3, 35);
                const auto& src = jimg.value;
                const int ox = 924 + (136 - src.width()) / 2;
                const int oy = 343 + (136 - src.height()) / 2;
                for (int y = 0; y < src.height(); ++y) {
                    for (int x = 0; x < src.width(); ++x) {
                        const auto* p = src.ptr(x, y);
                        if (src.channels() < 4 || p[3] >= 128) {
                            real_png_frame.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
                        }
                    }
                }
                EXPECT_TRUE(petit::JumpPromptDetector::is_visible(real_png_frame.view(), mapper));
                EXPECT_TRUE(petit::JumpPromptDetector::icon_match_score(real_png_frame.view(), mapper) >= 0.90);
                EXPECT_FALSE(petit::JumpPromptDetector::is_visible(solid_yellow.view(), mapper));
                petit::JumpPromptDetector::clear_icon_template();
            }
        }
    }

    // 5. ClaimVision：红点 + 安全词排斥 + header_signature + 兑换码分类。
    {
        petit::Image img(1280, 720, 3, 180);
        img.fill_rect_bgr({180, 160, 8, 8}, 20, 25, 240); // 64px 红点
        EXPECT_TRUE(petit::ClaimVision::has_red_dot(img.view(), {80, 165, 100, 26}, 1.0));

        EXPECT_TRUE(petit::ClaimVision::is_safe_claim_text("一键领取"));
        EXPECT_TRUE(petit::ClaimVision::is_safe_claim_text("领取"));
        EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("立即购买"));
        EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("充值领取"));
        EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("前往"));
        EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("祈愿"));
        EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("兑换"));

        const auto s1 = petit::ClaimVision::header_signature(img.view(), {20, 15, 200, 70});
        EXPECT_TRUE(petit::ClaimVision::is_same_header(s1.view(), s1.view()));

        EXPECT_EQ(petit::ClaimVision::classify_redeem_result("兑换成功！"), petit::RedeemStatus::Success);
        EXPECT_EQ(petit::ClaimVision::classify_redeem_result("该兑换码已被使用"), petit::RedeemStatus::TerminalFailed);
        EXPECT_EQ(petit::ClaimVision::classify_redeem_result("操作过于频繁，请稍后再试"), petit::RedeemStatus::Retryable);
        EXPECT_EQ(petit::ClaimVision::classify_redeem_result("活动暂未开启，兑换未成功"), petit::RedeemStatus::Retryable);

        // 5b. 万象收藏右侧大号分组礼盒检测（#342）：命中 ~2x 橙白礼盒，拒绝实心橙色色块与 1x 小角标。
        if (auto gp = resolver.resolve_image("ui/gift_badge.png"); gp.has_value()) {
            auto gtpl = petit::load_png_file(*gp);
            EXPECT_TRUE(gtpl.ok());
            petit::ClaimVision gcv;
            gcv.set_gift_badge(gtpl.value);
            const petit::Image big_gift = petit::resize(
                gtpl.value.view(), gtpl.value.width() * 2, gtpl.value.height() * 2, petit::InterpMode::Bilinear);
            petit::Image enc_frame(1280, 720, 3);
            enc_frame.fill_bgr(45, 52, 60);
            blit_image(enc_frame, big_gift, 1140, 220);
            // 同列下方放置一个不含白色礼盒丝带的纯橙块，验证不被误报
            enc_frame.fill_rect_bgr({1140, 400, 40, 40}, 20, 120, 240);
            const auto ghits = gcv.find_encyclopedia_group_gifts(enc_frame.view(), {1100, 82, 130, 540}, 1.0, 0.70);
            EXPECT_EQ(ghits.size(), std::size_t{1});
            EXPECT_NEAR(ghits.front().center.x, 1140 + big_gift.width() / 2, 4);
            EXPECT_NEAR(ghits.front().center.y, 220 + big_gift.height() / 2, 4);
        }
    }

    // 6. BeaconDetector：真实 beacon_bullseye.png + 纯蓝天空拒检。
    if (auto p = resolver.resolve_image("nav/beacon_bullseye.png"); p) {
        auto tpl = petit::load_png_file(*p);
        EXPECT_TRUE(tpl.ok());
        petit::BeaconDetector bd;
        bd.set_template(tpl.value);
        petit::Image sky(1280, 720, 3);
        sky.fill_bgr(230, 175, 110);
        EXPECT_FALSE(bd.detect(sky.view(), mapper).has_value());
        blit_image(sky, tpl.value, 610, 210);
        const auto bh = bd.detect(sky.view(), mapper);
        EXPECT_TRUE(bh.has_value());
        EXPECT_TRUE(bh->patch_std >= 32.0);
    }

    // 7. RhythmDetector：30 FPS (dt=0.036s) 单帧切姿确认 + 同键连击 RETRIG 解析 + 横幅快速检测。
    {
        petit::Image bf(1280, 720, 3, 20);
        bf.fill_rect_bgr({540, 190, 40, 15}, 50, 210, 240); // 600px 黄 -> PLAY
        EXPECT_EQ(petit::RhythmDetector::detect_banner_fast(bf.view(), mapper), petit::RhythmBanner::Play);
        bf.fill_rect_bgr({540, 190, 40, 15}, 240, 240, 240); // 600px 白 -> LISTEN
        EXPECT_EQ(petit::RhythmDetector::detect_banner_fast(bf.view(), mapper), petit::RhythmBanner::Listen);

        // 构造 30FPS 采样序列 (dt = 0.036s >= 0.034s)：A 单帧切姿 + A 同键连击 + W 切姿。
        std::vector<petit::RhythmSample> seq;
        const double t0 = 10.0;
        const double t1 = 12.0;
        seq.push_back({10.000, petit::RhythmPose::Idle, 0.90, 0.40, 1.0});
        seq.push_back({10.036, petit::RhythmPose::Idle, 0.90, 0.40, 1.0});
        // t=10.200: 单帧高置信切姿 A (score=0.84, margin=0.25)
        seq.push_back({10.200, petit::RhythmPose::A, 0.84, 0.25, 12.5});
        // 回落谷底武装 RETRIG
        seq.push_back({10.236, petit::RhythmPose::A, 0.72, 0.20, 5.2});
        seq.push_back({10.272, petit::RhythmPose::A, 0.70, 0.18, 4.0});
        // t=10.420: 同键连击脉冲 (motion=15.0, prom=11.0, score rebound 0.85)
        seq.push_back({10.420, petit::RhythmPose::A, 0.85, 0.28, 15.0});
        seq.push_back({10.456, petit::RhythmPose::A, 0.82, 0.24, 9.0});
        // t=10.720: 切姿 W（30FPS 单帧确认）
        seq.push_back({10.720, petit::RhythmPose::W, 0.78, 0.16, 13.0});
        seq.push_back({10.756, petit::RhythmPose::Idle, 0.88, 0.35, 3.0});

        const auto notes = petit::RhythmDetector::parse_listen_notes(seq, t0, t1);
        EXPECT_EQ(notes.size(), std::size_t{3});
        EXPECT_EQ(notes[0].key, petit::RhythmPose::A);
        EXPECT_FALSE(notes[0].is_retrig);
        EXPECT_EQ(notes[1].key, petit::RhythmPose::A);
        EXPECT_TRUE(notes[1].is_retrig);
        EXPECT_EQ(notes[2].key, petit::RhythmPose::W);
    }
}

PETIT_TEST(HudValidMaskJoystickAndBiteGoldRingGuard) {
    // 左下固定摇杆屏蔽区扩至等效 1280x720 的 (x <= 390, y >= 405)。
    const petit::Image m = petit::build_hud_valid_mask_small(1280, 720, false);
    EXPECT_EQ(m.row(405)[390], std::uint8_t{0});
    EXPECT_EQ(m.row(719)[0], std::uint8_t{0});
    EXPECT_EQ(m.row(405)[391], std::uint8_t{255});
    EXPECT_EQ(m.row(404)[390], std::uint8_t{255});
}

// 锁定 CookingDetector 4 档品质底色与安卓解包实证均值（<=4 BGR 误差）的一致性及 +-4 扰动鲁棒性。
PETIT_TEST(CookingDetectorUnpackedSwatchTolerance) {
    struct SwatchCase {
        petit::CookSlotRarity rarity;
        std::array<double, 3> code_bgr;
        std::array<double, 3> unpacked_bgr;
    };
    constexpr std::array<SwatchCase, 4> kCases = {{
        {petit::CookSlotRarity::Normal, petit::CookingDetector::kSlotSwatchNormalBgr, {198.1, 201.9, 201.9}},
        {petit::CookSlotRarity::Blue, petit::CookingDetector::kSlotSwatchBlueBgr, {186.1, 180.0, 131.0}},
        {petit::CookSlotRarity::Purple, petit::CookingDetector::kSlotSwatchPurpleBgr, {165.9, 132.0, 158.8}},
        {petit::CookSlotRarity::Gold, petit::CookingDetector::kSlotSwatchGoldBgr, {58.9, 165.9, 211.0}},
    }};

    auto check_ratios = [](const petit::IngredientSlotInspection& ins, petit::CookSlotRarity expected) {
        EXPECT_EQ(ins.rarity, expected);
        EXPECT_NEAR(ins.normal_ratio, expected == petit::CookSlotRarity::Normal ? 1.0 : 0.0, 1e-9);
        EXPECT_NEAR(ins.blue_ratio, expected == petit::CookSlotRarity::Blue ? 1.0 : 0.0, 1e-9);
        EXPECT_NEAR(ins.purple_ratio, expected == petit::CookSlotRarity::Purple ? 1.0 : 0.0, 1e-9);
        EXPECT_NEAR(ins.gold_ratio, expected == petit::CookSlotRarity::Gold ? 1.0 : 0.0, 1e-9);
    };

    for (const auto& c : kCases) {
        // 1. 常量与解包均值逐通道偏差严格 <= 4.0 BGR。
        for (std::size_t ch = 0; ch < 3; ++ch) {
            EXPECT_TRUE(std::abs(c.code_bgr[ch] - c.unpacked_bgr[ch]) <= 4.0 + 1e-9);
        }

        // 2. 解包实证均值本身精确命中对应档位且零串档。
        const std::vector<std::array<double, 3>> exact_px(24, c.unpacked_bgr);
        check_ratios(petit::CookingDetector::classify_slot_bg_pixels(exact_px), c.rarity);

        // 3. +-4 BGR 极值角点与混合扰动批均保持 100% 稳定分类（同时覆盖常量基准与解包均值）。
        for (const auto& base : {c.code_bgr, c.unpacked_bgr}) {
            std::vector<std::array<double, 3>> mixed_batch;
            mixed_batch.reserve(14);
            for (double db : {-4.0, 4.0}) {
                for (double dg : {-4.0, 4.0}) {
                    for (double dr : {-4.0, 4.0}) {
                        const std::array<double, 3> p{base[0] + db, base[1] + dg, base[2] + dr};
                        mixed_batch.push_back(p);
                        check_ratios(petit::CookingDetector::classify_slot_bg_pixels(
                                         std::vector<std::array<double, 3>>(16, p)),
                                     c.rarity);
                    }
                }
            }
            for (double d : {-4.0, 4.0}) {
                mixed_batch.push_back({base[0] + d, base[1], base[2]});
                mixed_batch.push_back({base[0], base[1] + d, base[2]});
                mixed_batch.push_back({base[0], base[1], base[2] + d});
            }
            check_ratios(petit::CookingDetector::classify_slot_bg_pixels(mixed_batch), c.rarity);
        }
    }

    // 4. 端到端纯数值环形槽位巡检：Normal/Blue 放行，Purple/Gold 阻断。
    petit::CoordMapper mapper(1280, 720);
    auto draw_slot = [](petit::Image& img, int cx, int cy, const std::array<double, 3>& bgr) {
        const auto b = static_cast<std::uint8_t>(std::lround(bgr[0]));
        const auto g = static_cast<std::uint8_t>(std::lround(bgr[1]));
        const auto r = static_cast<std::uint8_t>(std::lround(bgr[2]));
        for (int dy = -38; dy <= 38; ++dy) {
            for (int dx = -38; dx <= 38; ++dx) {
                const double dist = std::hypot(static_cast<double>(dx), static_cast<double>(dy));
                if (dist >= 31.0 && dist <= 36.0) {
                    img.set_bgr(cx + dx, cy + dy, 245, 248, 250);
                } else if (dist < 31.0) {
                    img.set_bgr(cx + dx, cy + dy, b, g, r);
                }
            }
        }
    };
    auto build_frame = [&](const std::array<double, 3>& top_bgr, const std::array<double, 3>& bot_bgr) {
        petit::Image frame(1280, 720, petit::PixelFormat::BGR24, 0);
        frame.fill_bgr(45, 50, 55);
        draw_slot(frame, 1206, 240, top_bgr);
        draw_slot(frame, 1206, 360, bot_bgr);
        return frame;
    };

    const auto safe_rep = petit::CookingDetector::inspect_ingredient_slots(
        build_frame(kCases[0].unpacked_bgr, kCases[1].unpacked_bgr).view(), mapper);
    EXPECT_TRUE(safe_rep.safe_to_cook);
    EXPECT_EQ(safe_rep.slots.size(), std::size_t{2});
    EXPECT_EQ(safe_rep.slots[0].rarity, petit::CookSlotRarity::Normal);
    EXPECT_EQ(safe_rep.slots[1].rarity, petit::CookSlotRarity::Blue);
    EXPECT_TRUE(safe_rep.blocked_reason.empty());

    const auto purple_rep = petit::CookingDetector::inspect_ingredient_slots(
        build_frame(kCases[0].unpacked_bgr, kCases[2].unpacked_bgr).view(), mapper);
    EXPECT_FALSE(purple_rep.safe_to_cook);
    EXPECT_EQ(purple_rep.blocked_reason, std::string("purple_slot"));

    const auto gold_rep = petit::CookingDetector::inspect_ingredient_slots(
        build_frame(kCases[1].unpacked_bgr, kCases[3].unpacked_bgr).view(), mapper);
    EXPECT_FALSE(gold_rep.safe_to_cook);
    EXPECT_EQ(gold_rep.blocked_reason, std::string("gold_slot"));
}

PETIT_TEST(FastBiteLocalRoiAndPondTuningConfig) {
    petit::CoordMapper mapper(1280, 720, petit::Insets{});

    // 1. PondFishingConfig 默认关闭 fast_bite，支持扁平键与 pond_tuning 嵌套键解析。
    const auto def_cfg = petit::PondFishingConfig::from_json("{}");
    EXPECT_FALSE(def_cfg.tuning.fast_bite);
    const auto flat_cfg = petit::PondFishingConfig::from_json(R"({"fast_bite": true})");
    EXPECT_TRUE(flat_cfg.tuning.fast_bite);
    const auto nested_cfg = petit::PondFishingConfig::from_json(R"({"pond_tuning": {"fast_bite": true}})");
    EXPECT_TRUE(nested_cfg.tuning.fast_bite);

    // 2. fast_bite_local_roi：在浮漂 (640, 360) 处生成 240x240（向上偏移 160、向下 80）且严格落于 bite_search 内。
    const petit::Rect base = mapper.roi("bite_search").clamped(1280, 720);
    const petit::Rect local = petit::BiteDetector::fast_bite_local_roi({640, 360}, mapper, 1280, 720);
    EXPECT_FALSE(local.empty());
    EXPECT_TRUE(local.x >= base.x && local.y >= base.y);
    EXPECT_TRUE(local.right() <= base.right() && local.bottom() <= base.bottom());
    EXPECT_EQ(local.w, 240);
    EXPECT_EQ(local.h, 240);

    // 3. BiteDetector::detect 支持 override_search_roi：在局部 ROI 内命中，在无关 ROI 内不命中。
    const auto resolver = repo_resolver();
    petit::BiteDetector det;
    EXPECT_TRUE(det.load_from_resolver(resolver, 1.0).ok());
    const auto tpl_path = resolver.resolve_image("fishing/bite_icon.png");
    if (tpl_path.has_value()) {
        auto tpl = petit::load_png_file(*tpl_path);
        EXPECT_TRUE(tpl.ok());
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(45, 70, 50);
        blit_image(frame, tpl.value, 630, 290); // 位于 (640,360) 浮漂上方局部 ROI 内
        const auto hit_local = det.detect(frame.view(), mapper, nullptr, &local);
        EXPECT_TRUE(hit_local.has_value());
        const petit::Rect far_roi{base.x, base.y, 120, 120};
        const auto miss_far = det.detect(frame.view(), mapper, nullptr, &far_roi);
        EXPECT_FALSE(miss_far.has_value());
    }
}

PETIT_TEST(RhythmRetriggerLookaheadAndRound1Calibration) {
    // 1. #776 快歌小节尾部同键连击回弹前瞻（在 t_play - end_margin 到 t_play 区间完成回升）。
    {
        std::vector<petit::RhythmSample> seq;
        const double t0 = 20.0;
        const double t1 = 21.60; // bar = 1.60s, end_margin = 0.04s -> window 截断于 21.56s
        seq.push_back({20.20, petit::RhythmPose::A, 0.92, 0.30, 14.0, 0.92, 45.0, false, true});
        seq.push_back({20.24, petit::RhythmPose::A, 0.93, 0.30, 8.0, 0.93, 20.0, false, true});
        seq.push_back({20.60, petit::RhythmPose::A, 0.94, 0.32, 4.0, 0.94, 12.0, false, true});
        seq.push_back({20.64, petit::RhythmPose::A, 0.94, 0.32, 0.1, 0.94, 0.2, true, true});
        seq.push_back({21.44, petit::RhythmPose::A, 0.78, 0.22, 12.0, 0.78, 38.0, false, true});
        seq.push_back({21.50, petit::RhythmPose::A, 0.80, 0.24, 11.0, 0.80, 35.0, false, true});
        seq.push_back({21.58, petit::RhythmPose::A, 0.83, 0.26, 9.0, 0.83, 26.0, false, true});

        const auto notes = petit::RhythmDetector::parse_listen_notes(seq, t0, t1);
        EXPECT_EQ(notes.size(), std::size_t{2});
        EXPECT_EQ(notes[0].key, petit::RhythmPose::A);
        EXPECT_FALSE(notes[0].is_retrig);
        EXPECT_EQ(notes[1].key, petit::RhythmPose::A);
        EXPECT_TRUE(notes[1].is_retrig);
    }

    // 2. #776 深谷 3 帧连续回升（dip >= 0.105 && gain >= 0.042 && rising >= 3）。
    {
        std::vector<petit::RhythmSample> seq;
        const double t0 = 30.0;
        const double t1 = 32.0;
        seq.push_back({30.20, petit::RhythmPose::D, 0.92, 0.30, 14.0, 0.92, 42.0, false, true});
        seq.push_back({30.24, petit::RhythmPose::D, 0.93, 0.30, 8.0, 0.93, 18.0, false, true});
        seq.push_back({30.50, petit::RhythmPose::D, 0.94, 0.32, 4.0, 0.94, 10.0, false, true});
        seq.push_back({30.80, petit::RhythmPose::D, 0.82, 0.20, 11.0, 0.82, 28.0, false, true});
        seq.push_back({30.84, petit::RhythmPose::D, 0.835, 0.21, 9.0, 0.835, 22.0, false, true});
        seq.push_back({30.88, petit::RhythmPose::D, 0.852, 0.22, 8.0, 0.852, 18.0, false, true});
        seq.push_back({30.92, petit::RhythmPose::D, 0.868, 0.24, 6.0, 0.868, 15.0, false, true});

        const auto notes = petit::RhythmDetector::parse_listen_notes(seq, t0, t1);
        EXPECT_EQ(notes.size(), std::size_t{2});
        EXPECT_TRUE(notes[1].is_retrig);
    }

    // 3. #776 慢速曲目首轮 7/8 小节校准（true_bar = 2.80s，observed = 2.45s，倒计时占位 0.35s）。
    {
        const double true_bar = 2.80;
        const double step = true_bar / 8.0;
        const double obs_bar = 2.45;
        const double delta = true_bar - obs_bar;
        const double lag = petit::RhythmDetector::kInitialBarCalibOnsetLagS;
        std::vector<petit::RhythmNote> raw = {
            {2.0 * step - delta + lag, petit::RhythmPose::A, false, 0.90},
            {4.0 * step - delta + lag, petit::RhythmPose::W, false, 0.90},
            {6.0 * step - delta + lag, petit::RhythmPose::D, false, 0.90},
        };
        const auto [cal, est_bar] = petit::RhythmDetector::calibrate_initial_listen_notes(raw, obs_bar);
        EXPECT_EQ(cal.size(), raw.size());
        EXPECT_TRUE(std::abs(est_bar - true_bar) < 0.02);
        EXPECT_TRUE(std::abs(cal[0].offset_s - (2.0 * step + lag)) < 0.02);

        const auto [fast_cal, fast_bar] = petit::RhythmDetector::calibrate_initial_listen_notes(raw, 1.80);
        EXPECT_TRUE(std::abs(fast_bar - 1.80) < 1e-6);
        EXPECT_TRUE(std::abs(fast_cal[0].offset_s - raw[0].offset_s) < 1e-6);
    }
}

PETIT_TEST(BinaryMaskMatchTemplateExactnessAndOverflowSafety) {
    auto ref_masked_best = [](const petit::ImageView& src,
                              const petit::ImageView& templ,
                              const petit::ImageView& mask,
                              petit::MatchMethod method) -> petit::MatchResult {
        petit::MatchResult best;
        best.score = -std::numeric_limits<double>::infinity();
        const int out_w = src.width() - templ.width() + 1;
        const int out_h = src.height() - templ.height() + 1;
        for (int y = 0; y < out_h; ++y) {
            for (int x = 0; x < out_w; ++x) {
                const double s = petit::match_patch_score(
                    src.subview({x, y, templ.width(), templ.height()}), templ, method, mask);
                if (s > best.score) {
                    best.score = s;
                    best.location = {x, y};
                    best.valid = true;
                }
            }
        }
        return best;
    };

    // 1. 常规尺寸二值掩膜（圆形 + 非凸多段，覆盖 Gray8 / BGR24 源与非紧凑 subview）与 double 参考误差 < 1e-9。
    std::mt19937 rng(20261223u);
    std::uniform_int_distribution<int> pix(10, 245);
    petit::Image full_gray(96, 80, 1);
    for (int y = 0; y < full_gray.height(); ++y) {
        for (int x = 0; x < full_gray.width(); ++x) {
            full_gray.row(y)[x] = static_cast<std::uint8_t>(pix(rng));
        }
    }
    petit::Image full_bgr(72, 60, 3);
    for (int y = 0; y < full_bgr.height(); ++y) {
        std::uint8_t* r = full_bgr.row(y);
        for (int x = 0; x < full_bgr.width() * 3; ++x) {
            r[x] = static_cast<std::uint8_t>(pix(rng));
        }
    }
    petit::Image tpl(23, 21, 1);
    petit::Image bin_mask(23, 21, 1, 0);
    for (int y = 0; y < tpl.height(); ++y) {
        for (int x = 0; x < tpl.width(); ++x) {
            tpl.row(y)[x] = static_cast<std::uint8_t>(pix(rng));
            const double dx = x - 11.0;
            const double dy = y - 10.0;
            const double d2 = dx * dx + dy * dy;
            // 环形非凸二值掩膜（每行既有单段也有两段，覆盖多 run 逻辑）。
            if (d2 <= 90.0 && d2 >= 12.0) {
                bin_mask.row(y)[x] = 255;
            }
        }
    }
    const petit::ImageView sub_gray = full_gray.subview({7, 5, 58, 49});
    const petit::ImageView sub_bgr = full_bgr.subview({3, 4, 47, 41});
    for (auto method : {petit::MatchMethod::CCoeffNormed, petit::MatchMethod::OneMinusSqDiffNormed}) {
        const auto got_g = petit::match_template_best(sub_gray, tpl.view(), method, bin_mask.view());
        const auto ref_g = ref_masked_best(sub_gray, tpl.view(), bin_mask.view(), method);
        EXPECT_TRUE(got_g.valid && ref_g.valid);
        EXPECT_EQ(got_g.location.x, ref_g.location.x);
        EXPECT_EQ(got_g.location.y, ref_g.location.y);
        EXPECT_NEAR(got_g.score, ref_g.score, 1e-9);

        const auto got_b = petit::match_template_best(sub_bgr, tpl.view(), method, bin_mask.view());
        const auto ref_b = ref_masked_best(sub_bgr, tpl.view(), bin_mask.view(), method);
        EXPECT_TRUE(got_b.valid && ref_b.valid);
        EXPECT_EQ(got_b.location.x, ref_b.location.x);
        EXPECT_EQ(got_b.location.y, ref_b.location.y);
        EXPECT_NEAR(got_b.score, ref_b.score, 1e-9);
    }

    // 2. 纯色图与常量模板（0/128/255）在二值掩膜下 CCoeffNormed 严格返回 0.0。
    for (std::uint8_t v : {std::uint8_t{0}, std::uint8_t{128}, std::uint8_t{255}}) {
        const petit::Image solid(40, 36, 1, v);
        const auto m_src = petit::match_template_best(
            solid.view(), tpl.view(), petit::MatchMethod::CCoeffNormed, bin_mask.view());
        EXPECT_TRUE(m_src.valid);
        EXPECT_NEAR(m_src.score, 0.0, 1e-12);

        const petit::Image const_tpl(23, 21, 1, v);
        const auto m_tpl = petit::match_template_best(
            sub_gray, const_tpl.view(), petit::MatchMethod::CCoeffNormed, bin_mask.view());
        EXPECT_TRUE(m_tpl.valid);
        EXPECT_NEAR(m_tpl.score, 0.0, 1e-12);
    }
    const petit::Image black_src(32, 30, 1, 0);
    const petit::Image black_tpl(23, 21, 1, 0);
    const auto black_sq = petit::match_template_best(
        black_src.view(), black_tpl.view(), petit::MatchMethod::OneMinusSqDiffNormed, bin_mask.view());
    EXPECT_TRUE(black_sq.valid);
    EXPECT_NEAR(black_sq.score, 1.0, 1e-12);

    // 3. 超大二值掩膜防 32 位溢出测试：260x260 = 67600 有效像素全高亮度 (250..255)，
    //    sum(iv^2) > 4.30e9 > UINT32_MAX，必须自动切换 uint64_t 路径且与 double 参考误差 < 1e-9。
    petit::Image big_src(263, 263, 1);
    petit::Image big_tpl(260, 260, 1);
    petit::Image big_mask(260, 260, 1, 255);
    std::uniform_int_distribution<int> hi_pix(250, 255);
    for (int y = 0; y < big_src.height(); ++y) {
        for (int x = 0; x < big_src.width(); ++x) {
            big_src.row(y)[x] = static_cast<std::uint8_t>(hi_pix(rng));
        }
    }
    for (int y = 0; y < big_tpl.height(); ++y) {
        for (int x = 0; x < big_tpl.width(); ++x) {
            const std::uint8_t v = static_cast<std::uint8_t>(hi_pix(rng));
            big_tpl.row(y)[x] = v;
            big_src.row(y + 2)[x + 1] = v;
        }
    }
    for (auto method : {petit::MatchMethod::CCoeffNormed, petit::MatchMethod::OneMinusSqDiffNormed}) {
        const auto got_big = petit::match_template_best(big_src.view(), big_tpl.view(), method, big_mask.view());
        const auto ref_big = ref_masked_best(big_src.view(), big_tpl.view(), big_mask.view(), method);
        EXPECT_TRUE(got_big.valid);
        EXPECT_EQ(got_big.location.x, 1);
        EXPECT_EQ(got_big.location.y, 2);
        EXPECT_NEAR(got_big.score, 1.0, 1e-9);
        EXPECT_NEAR(got_big.score, ref_big.score, 1e-9);
    }

    // 4. 半透明加权掩膜（含非 0/255 权值）正确回退通用加权路径，与参考实现一致。
    petit::Image soft_mask(23, 21, 1, 0);
    for (int y = 2; y < 19; ++y) {
        for (int x = 2; x < 21; ++x) {
            soft_mask.row(y)[x] = static_cast<std::uint8_t>(((x + y) % 3 == 0) ? 128 : 255);
        }
    }
    const auto got_soft = petit::match_template_best(
        sub_gray, tpl.view(), petit::MatchMethod::CCoeffNormed, soft_mask.view());
    const auto ref_soft = ref_masked_best(
        sub_gray, tpl.view(), soft_mask.view(), petit::MatchMethod::CCoeffNormed);
    EXPECT_TRUE(got_soft.valid && ref_soft.valid);
    EXPECT_EQ(got_soft.location.x, ref_soft.location.x);
    EXPECT_EQ(got_soft.location.y, ref_soft.location.y);
    EXPECT_NEAR(got_soft.score, ref_soft.score, 1e-9);
}

PETIT_TEST(FindGiftBadgesWarmWoodBackgroundAndOpSpan) {
    const auto resolver = repo_resolver();
    petit::ClaimVision cv;
    EXPECT_TRUE(cv.load_from_resolver(resolver).ok());
    const auto badge_path = resolver.resolve_image("ui/gift_badge.png");
    EXPECT_TRUE(badge_path.has_value());
    auto loaded_badge = petit::load_png_file(*badge_path);
    EXPECT_TRUE(loaded_badge.ok());

    // 构造 1280x720 大面积暖木桌面（BGR 约 50, 128, 216，全屏触发 HSV H<=22 && S>=100 && V>=145 橙棕掩膜）。
    petit::Image wood_only(1280, 720, 3);
    for (int y = 0; y < wood_only.height(); ++y) {
        std::uint8_t* row = wood_only.row(y);
        for (int x = 0; x < wood_only.width(); ++x) {
            const int grain = ((x * 3 + y * 7) % 15) - 7;
            row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(48 + grain / 2, 35, 65));
            row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(126 + grain, 108, 146));
            row[x * 3 + 2] = static_cast<std::uint8_t>(std::clamp(214 + grain, 196, 232));
        }
    }

    const petit::Rect full_roi{0, 0, 1280, 720};
    petit::common::OperationTracer tracer("PetitGiftBadgeTest", "PetitGiftBadgeTest", "test");
    petit::common::ScopedOpTracerBinding bind(&tracer);

    // 1. 纯暖木桌面无礼盒：白丝带预筛直接拦空，0 误检。
    const auto empty_hits = cv.find_gift_badges(wood_only.view(), full_roi, 1.0, 0.56);
    EXPECT_EQ(empty_hits.size(), std::size_t{0});

    // 2. 在大面积暖木背景中植入 1.0x 原尺度与 1.22x 跨尺度真实礼盒角标（均含奇数坐标偏移）。
    petit::Image wood_with_badges = wood_only;
    const double base_s = resolver.resolve_image_scale_factor("ui/gift_badge.png");
    const auto make_scaled_badge = [&](double mult) -> petit::Image {
        const double eff = base_s * mult;
        const int bw = std::max(4, static_cast<int>(std::lround(loaded_badge.value.width() * eff)));
        const int bh = std::max(4, static_cast<int>(std::lround(loaded_badge.value.height() * eff)));
        petit::Image flat(loaded_badge.value.width(), loaded_badge.value.height(), 3);
        flat.fill_bgr(48, 126, 214);
        blit_image(flat, loaded_badge.value, 0, 0);
        return (bw == flat.width() && bh == flat.height())
                   ? flat
                   : petit::resize(flat.view(), bw, bh, eff > 1.0 ? petit::InterpMode::Bilinear : petit::InterpMode::Area);
    };
    const petit::Image badge_1x = make_scaled_badge(1.0);
    const petit::Image badge_122x = make_scaled_badge(1.22);
    const int x1 = 317;
    const int y1 = 211;
    const int x2 = 913;
    const int y2 = 467;
    blit_image(wood_with_badges, badge_1x, x1, y1);
    blit_image(wood_with_badges, badge_122x, x2, y2);

    const auto hits = cv.find_gift_badges(wood_with_badges.view(), full_roi, 1.0, 0.56);
    EXPECT_EQ(hits.size(), std::size_t{2});
    const petit::Point exp1{x1 + badge_1x.width() / 2, y1 + badge_1x.height() / 2};
    const petit::Point exp2{x2 + badge_122x.width() / 2, y2 + badge_122x.height() / 2};
    bool found1 = false;
    bool found2 = false;
    for (const auto& h : hits) {
        if (std::hypot(h.center.x - exp1.x, h.center.y - exp1.y) <= 5.0) found1 = true;
        if (std::hypot(h.center.x - exp2.x, h.center.y - exp2.y) <= 5.0) found2 = true;
    }
    EXPECT_TRUE(found1);
    EXPECT_TRUE(found2);

    // 3. 验证 find_gift_badges 已正确接入 PETIT_OP_SPAN 遥测打点。
    const auto snap = tracer.snapshot_task_timing();
    bool has_span = false;
    for (const auto& op : snap.ops) {
        if (op.category == petit::common::OpCategory::Other && op.tag == "find_gift_badges") {
            has_span = true;
            EXPECT_TRUE(op.count >= std::uint64_t{2});
        }
    }
    EXPECT_TRUE(has_span);
}

PETIT_TEST(CoordMapperSlotGuardAndTapSlotStaticScan) {
    petit::CoordMapper mapper(1280, 720);
    SimClock clock;

    // 1. 关键修正槽位（cast_button / sprint_button）均已注册且坐标非零。
    EXPECT_TRUE(mapper.has_point("cast_button"));
    EXPECT_TRUE(mapper.has_point("sprint_button"));
    const auto cast_pt = mapper.try_point("cast_button");
    const auto sprint_pt = mapper.try_point("sprint_button");
    EXPECT_TRUE(cast_pt.has_value() && (cast_pt->x > 0 || cast_pt->y > 0));
    EXPECT_TRUE(sprint_pt.has_value() && (sprint_pt->x > 0 || sprint_pt->y > 0));

    // 2. 未知槽位 try_point 返回 nullopt 并记录 WARN，绝不静默返回 (0,0)。
    struct ScopedLoggerSink {
        std::vector<std::string> warns;
        ScopedLoggerSink() {
            petit::common::Logger::instance().set_sink(
                [this](petit::common::LogLevel lvl, std::string_view tag, std::string_view msg, bool) {
                    if (lvl == petit::common::LogLevel::Warn) {
                        warns.push_back(std::string(tag) + ":" + std::string(msg));
                    }
                });
        }
        ~ScopedLoggerSink() { petit::common::Logger::instance().clear_sink(); }
    } sink;

    EXPECT_FALSE(mapper.has_point("action_primary"));
    EXPECT_FALSE(mapper.has_point("sprint"));
    EXPECT_FALSE(mapper.try_point("action_primary").has_value());
    EXPECT_FALSE(mapper.try_point("nonexistent_slot").has_value());
    EXPECT_TRUE(sink.warns.size() >= std::size_t{2});

    // 3. VirtualJoystick::tap_slot 与 begin_sprint_hold 遇未知槽位直接返回 false 且 0 触控（严禁误点 (0,0)）。
    for (petit::BackendMode mode : {petit::BackendMode::Shizuku, petit::BackendMode::Accessibility}) {
        TraceTouchBackend be;
        petit::TouchGuard guard(be, petit::capability_for_backend(mode));
        petit::VirtualJoystick stick(guard, mapper, clock);
        EXPECT_FALSE(stick.tap_slot("action_primary", 0.05));
        EXPECT_FALSE(stick.tap_slot("sprint", 0.04, true));
        EXPECT_FALSE(stick.begin_sprint_hold("sprint", 0.04, true));
        EXPECT_TRUE(be.events.empty());
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 4. Shift-Left 静态扫描：全仓 agent/src 中所有 tap_slot("...") 字面量必须全部在 CoordMapper 注册表内。
    const fs::path src_root = fs::path(PETIT_REPO_RESOURCE_DIR).parent_path().parent_path() / "agent" / "src";
    EXPECT_TRUE(fs::is_directory(src_root));
    int scanned_literals = 0;
    std::vector<std::string> unregistered;
    for (const auto& entry : fs::recursive_directory_iterator(src_root)) {
        if (!entry.is_regular_file()) continue;
        const auto ext = entry.path().extension().string();
        if (ext != ".cpp" && ext != ".hpp") continue;
        std::ifstream ifs(entry.path(), std::ios::binary);
        if (!ifs.is_open()) continue;
        std::ostringstream oss;
        oss << ifs.rdbuf();
        const std::string text = oss.str();
        std::size_t pos = 0;
        while ((pos = text.find("tap_slot(\"", pos)) != std::string::npos) {
            const std::size_t start = pos + 10;
            const std::size_t end = text.find('"', start);
            if (end == std::string::npos) break;
            const std::string slot = text.substr(start, end - start);
            ++scanned_literals;
            if (!mapper.has_point(slot)) {
                unregistered.push_back(entry.path().filename().string() + ":" + slot);
            }
            pos = end + 1;
        }
    }
    EXPECT_TRUE(scanned_literals >= 15);
    EXPECT_TRUE(unregistered.empty());
}

// #1938：detect_banner_confirmed 去除 detect_banner_fast 绝对 RGB >220 早退，
// 在暗化/夜色首轮横幅（所有像素 RGB < 160，fast 返回 None）上仍经双横幅掩码 NCC 稳定识别 LISTEN/PLAY。
PETIT_TEST(RhythmBannerConfirmedDetectsDarkenedFramesWithoutFastExit) {
    petit::ResourceResolver resolver(PETIT_REPO_RESOURCE_DIR, "");
    petit::CoordMapper mapper(1280, 720);

    petit::RhythmDetector rd;
    const auto listen_path = resolver.resolve_image("rhythm/banner_listen.png");
    const auto play_path = resolver.resolve_image("rhythm/banner_play.png");
    EXPECT_TRUE(listen_path.has_value());
    EXPECT_TRUE(play_path.has_value());
    if (!listen_path.has_value() || !play_path.has_value()) return;

    auto listen_tpl = petit::load_png_file(*listen_path);
    auto play_tpl = petit::load_png_file(*play_path);
    EXPECT_TRUE(listen_tpl.ok());
    EXPECT_TRUE(play_tpl.ok());
    if (!listen_tpl.ok() || !play_tpl.ok()) return;

    rd.set_banner_templates(listen_tpl.value, play_tpl.value);

    auto make_darkened_banner_frame = [&](const petit::Image& tpl, double scale_bright) {
        petit::Image frame(1280, 720, 3);
        frame.fill_bgr(24, 28, 34);
        // 放置在 banner ROI (510, 175, 260, 72) 居中位置
        const int ox = 510 + (260 - tpl.width()) / 2;
        const int oy = 175 + (72 - tpl.height()) / 2;
        for (int y = 0; y < tpl.height(); ++y) {
            for (int x = 0; x < tpl.width(); ++x) {
                const std::uint8_t* p = tpl.ptr(x, y);
                const auto b = static_cast<std::uint8_t>(std::clamp(std::lround(p[0] * scale_bright), 0L, 255L));
                const auto g = static_cast<std::uint8_t>(std::clamp(std::lround(p[1] * scale_bright), 0L, 255L));
                const auto r = static_cast<std::uint8_t>(std::clamp(std::lround(p[2] * scale_bright), 0L, 255L));
                frame.set_bgr(ox + x, oy + y, b, g, r);
            }
        }
        return frame;
    };

    // 0.55x 暗化后全部像素 RGB <= 141，确保旧 detect_banner_fast 严格返回 None，而 detect_banner_confirmed 仍命中！
    const petit::Image dark_listen = make_darkened_banner_frame(listen_tpl.value, 0.55);
    EXPECT_EQ(petit::RhythmDetector::detect_banner_fast(dark_listen.view(), mapper), petit::RhythmBanner::None);
    EXPECT_EQ(rd.detect_banner_confirmed(dark_listen.view(), mapper), petit::RhythmBanner::Listen);

    const petit::Image dark_play = make_darkened_banner_frame(play_tpl.value, 0.55);
    EXPECT_EQ(petit::RhythmDetector::detect_banner_fast(dark_play.view(), mapper), petit::RhythmBanner::None);
    EXPECT_EQ(rd.detect_banner_confirmed(dark_play.view(), mapper), petit::RhythmBanner::Play);

    // 纯色背景不得误报
    petit::Image plain_bg(1280, 720, 3);
    plain_bg.fill_bgr(40, 48, 56);
    EXPECT_EQ(rd.detect_banner_confirmed(plain_bg.view(), mapper), petit::RhythmBanner::None);
}
