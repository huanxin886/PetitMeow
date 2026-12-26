#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>
#include <iostream>
#include <numbers>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/woodcutting/woodcut_wl_hooks.hpp"

namespace {

int g_failures = 0;

#define CHECK(cond, msg)                                                                  \
    do {                                                                                  \
        if (!(cond)) {                                                                    \
            std::cerr << "[FAIL] " << __LINE__ << ": " << (msg) << "\n";                  \
            ++g_failures;                                                                 \
        }                                                                                 \
    } while (0)

struct FakeClock final : public petit::IClock {
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override { t += std::max(0.0, s); }
};

// 记录摇杆横移方向与右侧视角水平拖拽的虚拟触控后端。
struct RecordingTouch final : public petit::ITouchBackend {
    int cam_contact = -1;
    int cam_x0 = 0;
    int cam_x1 = 0;
    int joy_contact = -1;
    int joy_x0 = 0;
    int joy_x1 = 0;
    int right_cam_drags = 0;
    int left_cam_drags = 0;
    int right_joy_moves = 0;
    int left_joy_moves = 0;
    std::function<void(int)> on_cam_dx;
    std::function<void(int)> on_joy_dx;

    bool touch_down(int c, int x, int, int = 1) override {
        if (x >= 500) {
            cam_contact = c;
            cam_x0 = x;
            cam_x1 = x;
        } else {
            joy_contact = c;
            joy_x0 = x;
            joy_x1 = x;
        }
        return true;
    }
    bool touch_move(int c, int x, int, int = 1) override {
        if (c == cam_contact) cam_x1 = x;
        if (c == joy_contact) joy_x1 = x;
        return true;
    }
    bool touch_up(int c) override {
        if (c == cam_contact) {
            const int dx = cam_x1 - cam_x0;
            if (dx > 20) ++right_cam_drags;
            else if (dx < -20) ++left_cam_drags;
            if (on_cam_dx && std::abs(dx) >= 8) on_cam_dx(dx);
            cam_contact = -1;
        } else if (c == joy_contact) {
            const int dx = joy_x1 - joy_x0;
            if (dx > 25) ++right_joy_moves;
            else if (dx < -25) ++left_joy_moves;
            if (on_joy_dx && std::abs(dx) >= 20) on_joy_dx(dx);
            joy_contact = -1;
        }
        return true;
    }
    bool click(int, int, int = 0, int = 1) override { return true; }
    bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
};

struct ScriptFrames final : public petit::IFrameSource {
    std::function<petit::Image(int)> fn;
    int idx = 0;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(idx++));
    }
};

petit::Image make_textured_grass_720(int seq) {
    petit::Image img(1280, 720, 3, 0);
    img.fill_bgr(55, 168, 72);
    for (int k = 0; k < 4; ++k) {
        const int gy = 140 + ((k * 110 + seq * 28) % 400);
        img.fill_rect_bgr({240, gy, 44, 32}, 38, 128, 52);
        img.fill_rect_bgr({996, gy, 44, 32}, 38, 128, 52);
    }
    return img;
}

// 绘制绕脚下旋转 yaw_deg（正值表示白线向右上方倾斜）的耕土夹心白线路段。
petit::Image make_rotated_road_720(double yaw_deg, int seq, double offset_x_px = 0.0) {
    petit::Image img = make_textured_grass_720(seq);
    const double rad = yaw_deg * (std::numbers::pi / 180.0);
    // 白线方向向量 (sin(rad), -cos(rad))，垂直法向量 (cos(rad), sin(rad))
    const double dir_x = std::sin(rad);
    const double dir_y = -std::cos(rad);
    const double norm_x = std::cos(rad);
    const double norm_y = std::sin(rad);
    const double cx = 640.0 + offset_x_px;
    const double cy = 457.0;

    for (int y = 110; y < 650; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 140; x < 1140; ++x) {
            const double rx = static_cast<double>(x) - cx;
            const double ry = static_cast<double>(y) - cy;
            const double along = rx * dir_x + ry * dir_y;
            if (along < -200.0 || along > 340.0) continue;
            const double across = std::abs(rx * norm_x + ry * norm_y);
            if (across <= 4.5) {
                row[x * 3 + 0] = 238;
                row[x * 3 + 1] = 238;
                row[x * 3 + 2] = 238;
            } else if (across <= 22.0) {
                row[x * 3 + 0] = 43;
                row[x * 3 + 1] = 85;
                row[x * 3 + 2] = 132;
            }
        }
    }
    return img;
}

petit::Image make_horizontal_branch_scene_720(int dy_from_feet, int x0, int x1, int seq) {
    petit::Image img = make_textured_grass_720(seq);
    const int cy = 457 + dy_from_feet;
    img.fill_rect_bgr({x0, cy - 18, x1 - x0, 36}, 43, 85, 132);
    img.fill_rect_bgr({x0, cy - 4, x1 - x0, 8}, 238, 238, 238);
    return img;
}

void test_geometry_metrics_for_offline_branch_and_diagonal() {
    const petit::Point feet{640, 457};

    // 1. 偏离中心 +110px 的竖直白线 -> rail_x ≈ 750, lateral_offset ≈ +110, leg_rows >= 60
    petit::Image off_mask(1280, 720, 1, 0);
    for (int y = 140; y < 620; ++y) {
        std::uint8_t* row = off_mask.row(y);
        for (int x = 746; x <= 754; ++x) row[x] = 255;
    }
    const auto g_off = petit::nav::analyze_white_line_geometry(off_mask.view(), feet, 1.0);
    CHECK(g_off.rail_x_720.has_value(), "off-line vertical mask must yield rail_x");
    CHECK(std::abs(g_off.lateral_offset_720 - 110.0) < 3.0, "expected +110px lateral offset");
    CHECK(g_off.leg_rows_720 >= 60, "vertical off-line should have >= 60 leg_rows");
    CHECK(g_off.ahead_px_720 > 200.0 && g_off.behind_px_720 > 120.0, "expected ahead/behind extents");
    CHECK(!g_off.has_near_branch, "vertical line must not look like horizontal branch");

    // 2. 脚下前方 -60px 水平东分支 -> has_near_branch=true, side=+1, dy≈-60
    petit::Image br_mask(1280, 720, 1, 0);
    for (int y = 393; y <= 401; ++y) {
        std::uint8_t* row = br_mask.row(y);
        for (int x = 640; x <= 900; ++x) row[x] = 255;
    }
    const auto g_br = petit::nav::analyze_white_line_geometry(br_mask.view(), feet, 1.0);
    CHECK(g_br.has_near_branch, "horizontal east branch at -60px must be detected");
    CHECK(g_br.near_branch_side == 1, "expected east (+1) branch side");
    CHECK(std::abs(g_br.near_branch_dy_720 - (-60.0)) < 5.0, "expected branch dy near -60px");

    // 3. 35° 大角偏斜白线 -> line_px >= 600, leg_rows < 60, 无水平分支
    const auto diag_img = make_rotated_road_720(35.0, 0);
    const auto diag_mask = petit::extract_soil_sandwich_white_line(diag_img.view());
    const auto g_diag = petit::nav::analyze_white_line_geometry(diag_mask.view(), feet, 1.0);
    CHECK(g_diag.line_px_720 >= 600, "35 deg diagonal line must have >= 600 px");
    CHECK(g_diag.leg_rows_720 < 60, "35 deg diagonal line must not fit >= 60 vertical leg_rows");
    CHECK(!g_diag.has_near_branch, "35 deg diagonal line must not report near horizontal branch");
}

void test_line_only_hook_skips_full_observe_on_control_frames() {
    struct CountingHooks final : public petit::nav::IWhiteLineTaskHooks {
        int full_calls = 0;
        int line_only_calls = 0;
        int mode = 0; // 0: Follow+right corner, 1: straight after turn

        petit::nav::WhiteLineSnapshot make_snap(bool straight) {
            petit::nav::WhiteLineSnapshot s{};
            s.route.feet = {640, 457};
            s.route.nearest = {640, 420};
            s.route.heading = -std::numbers::pi * 0.5;
            s.route.angle = -std::numbers::pi * 0.5;
            if (straight) {
                s.route.status = petit::RouteStatus::Follow;
                s.up_px = 140;
                s.line_px = 3000;
                s.leg_rows = 240;
                s.rail_x_720 = 640.0;
                s.ahead_px_720 = 260.0;
            } else {
                // 触发拐角右转
                s.route.status = petit::RouteStatus::End;
                s.up_px = 4;
                s.right_px = 120;
                s.line_px = 2000;
                s.fused_mask = petit::Image(1280, 720, 1, 0);
            }
            return s;
        }

        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(
            const petit::ImageView&, double) override {
            ++full_calls;
            return make_snap(mode != 1);
        }

        std::optional<petit::nav::WhiteLineSnapshot> custom_observe_line_only(
            const petit::ImageView&, double) override {
            ++line_only_calls;
            return make_snap(true);
        }

        bool has_distinct_line_only_observe() const noexcept override { return true; }
    };

    FakeClock clk;
    RecordingTouch touch_be;
    CountingHooks hooks;
    touch_be.on_cam_dx = [&](int dx) {
        if (dx > 20) hooks.mode = 2; // 转镜完成后恢复直道
    };
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames{};
    frames.fn = [&](int seq) {
        if (seq == 1 && hooks.mode == 0) hooks.mode = 1; // 第 2 帧触发直角拐弯
        return make_textured_grass_720(seq);
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "控制帧跳模单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.use_stall_guard = false;
    cfg.max_steps = 2;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
    const auto stats = nav.run();
    CHECK(stats.completed, "navigator should complete after corner turn");
    CHECK(stats.corner_turns == 1, "expected 1 corner turn");
    CHECK(hooks.line_only_calls >= 1,
          "rotate_camera_to_vertical control probe must invoke custom_observe_line_only (got=" +
              std::to_string(hooks.line_only_calls) + ")");

    // WoodcutHooks::custom_observe_line_only 直调校验：返回有效白线快照且不报站点
    petit::nav::AutoWoodcuttingConfig wcfg{};
    wcfg.line_detector = "cv";
    petit::nav::WoodcutHooks w_hooks(ctx, wcfg, nullptr, nullptr);
    const auto straight_img = make_rotated_road_720(0.0, 0);
    const auto lo_snap = w_hooks.custom_observe_line_only(straight_img.view(), -std::numbers::pi * 0.5);
    CHECK(lo_snap.has_value() && lo_snap->route.status == petit::RouteStatus::Follow,
          "WoodcutHooks::custom_observe_line_only must follow straight white line");
    CHECK(lo_snap->route.station_side == 0, "line_only must not detect chop stations");

    // 切换分割器清空白线场景缓存计数校验（#1584）
    const auto clears_before = w_hooks.scene_cache_stats().clears;
    w_hooks.set_line_segmenter(nullptr);
    w_hooks.set_tile_segmenter(nullptr);
    CHECK(w_hooks.scene_cache_stats().clears == clears_before + 2,
          "switching line/tile segmenter must clear woodcut line scene cache");
}

void test_startup_recenter_near_branch_and_ortho_probe_rollback() {
    const petit::ResourceResolver dummy_resolver({}, {});

    // 1. 起步偏离白线 +110px (70..170px) -> 自动横移脉冲回到线上并正常前进
    {
        FakeClock clk;
        RecordingTouch touch_be;
        double offset_x = 110.0;
        touch_be.on_joy_dx = [&](int dx) {
            if (dx > 20) offset_x = 0.0; // 右移脉冲使白线回到屏幕中心
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames{};
        frames.fn = [&](int seq) { return make_rotated_road_720(0.0, seq, offset_x); };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &dummy_resolver;

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "起步横移单测";
        cfg.line_detector = "cv";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.use_stall_guard = false;
        cfg.max_steps = 1;
        cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
        const auto stats = nav.run();
        CHECK(stats.completed, "off-line startup should recenter and complete: " + stats.reason);
        CHECK(touch_be.right_joy_moves >= 1, "expected rightward recenter pulse for +110px line offset");
        CHECK(guard.active_count() == 0, "all contacts released");
    }

    // 2. 起步无直腿但脚下 -60px 处有东向水平分支 (|dy|<=95) -> 右转 +90° 且转后横移回线
    {
        FakeClock clk;
        RecordingTouch touch_be;
        bool turned_right = false;
        double post_turn_off = 105.0;
        touch_be.on_cam_dx = [&](int dx) {
            if (dx > 40) turned_right = true;
        };
        touch_be.on_joy_dx = [&](int dx) {
            if (turned_right && dx > 20) post_turn_off = 0.0;
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames{};
        frames.fn = [&](int seq) {
            if (!turned_right) return make_horizontal_branch_scene_720(-60, 640, 920, seq);
            return make_rotated_road_720(0.0, seq, post_turn_off);
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &dummy_resolver;

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "起步近分支单测";
        cfg.line_detector = "cv";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.use_stall_guard = false;
        cfg.max_steps = 1;
        cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
        const auto stats = nav.run();
        CHECK(stats.completed, "near-branch startup should turn + recenter and complete: " + stats.reason);
        CHECK(touch_be.right_cam_drags >= 1, "expected +90 right turn toward east near branch");
        CHECK(touch_be.right_joy_moves >= 1, "expected post-turn lateral recenter pulse");
    }

    // 3. 起步无竖直主腿、无 <=95px 近分支、但白线 >= 600px -> 正交试探 +90°；未见前向主腿时必须回滚 -90°
    {
        FakeClock clk;
        RecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames{};
        // 位于脚下上方 -150px (> 95px) 的远横白线（面积 ~2400 >= 600），转 +90° 后仍不出现前向主腿
        frames.fn = [&](int seq) {
            return make_horizontal_branch_scene_720(-150, 440, 840, seq);
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.resolver = &dummy_resolver;
        ctx.is_stopping = [&]() { return frames.idx >= 12; };

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "起步正交回滚单测";
        cfg.line_detector = "cv";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.use_stall_guard = false;
        cfg.hot_reload_path.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
        const auto stats = nav.run();
        CHECK(!stats.completed, "unrecoverable ortho probe should fail cleanly");
        CHECK(touch_be.right_cam_drags >= 1, "expected +90 ortho probe drag");
        CHECK(touch_be.left_cam_drags >= 1, "expected -90 rollback drag when +90 probe finds no forward leg");
        CHECK(guard.active_count() == 0, "all contacts released");
    }
}

void test_diagonal_35_deg_yaw_drift_fallback_recovers() {
    FakeClock clk;
    RecordingTouch touch_be;
    double yaw_deg = 35.0; // 模拟镜头偏斜 35°
    constexpr double kSimPxPerDeg = 10.0;
    touch_be.on_cam_dx = [&](int dx) {
        // 正向 dx（右滑转镜）使画面中右倾白线向左回正（yaw_deg 减小）
        yaw_deg -= static_cast<double>(dx) / kSimPxPerDeg;
    };

    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames{};
    frames.fn = [&](int seq) { return make_rotated_road_720(yaw_deg, seq); };

    // 确认初始 35° 帧可被 estimate_route_yaw_deg 准确检出 > 10°
    const auto init_frame = make_rotated_road_720(35.0, 0);
    const auto init_est = petit::estimate_route_yaw_deg(init_frame.view(), &mapper, /*clock_free=*/true);
    CHECK(init_est.has_value() && std::abs(*init_est) > 10.0, "35 deg frame must yield |est| > 10 deg");

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    std::vector<std::string> logs;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "斜角回正单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.use_stall_guard = false;
    cfg.allow_corner_turns = true;
    cfg.max_steps = 1;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
    const auto stats = nav.run();
    CHECK(stats.completed, "35 deg diagonal yaw drift must recover instead of Lost: " + stats.reason);
    CHECK(std::abs(yaw_deg) <= 6.0, "expected residual camera yaw <= 6 deg (got=" + std::to_string(yaw_deg) + ")");
    CHECK(touch_be.right_cam_drags >= 1, "expected rightward closed-loop yaw recovery drag");
    bool saw_fallback_log = false;
    for (const auto& l : logs) {
        if (l.find("任意角估算闭环回正") != std::string::npos) {
            saw_fallback_log = true;
            break;
        }
    }
    CHECK(saw_fallback_log, "expected diagonal yaw fallback log");
    CHECK(guard.active_count() == 0, "all contacts released");
}

void test_diagonal_yaw_non_converging_caps_retries_and_exits_cleanly() {
    FakeClock clk;
    RecordingTouch touch_be; // 故意不更新 yaw_deg，模拟镜头卡死/持续不收敛的 35° 斜线
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames{};
    frames.fn = [&](int seq) {
        // 第 0 帧走通一步直道进入巡线态（moved=true），后续帧持续为不可收敛的 35° 斜线。
        if (seq == 0) return make_rotated_road_720(0.0, seq);
        return make_rotated_road_720(35.0, seq);
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    std::vector<std::string> logs;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "不收敛斜角上限单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.use_stall_guard = false;
    cfg.allow_corner_turns = true;
    cfg.max_total_minutes = 1.0;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
    const auto stats = nav.run();
    int fallback_logs = 0;
    for (const auto& l : logs) {
        if (l.find("任意角估算闭环回正镜头") != std::string::npos) {
            ++fallback_logs;
        }
    }
    CHECK(!stats.completed,
          "non-converging diagonal drift must exit cleanly instead of looping (reason=" + stats.reason +
              ", steps=" + std::to_string(stats.forward_steps) +
              ", turns=" + std::to_string(stats.corner_turns) + ")");
    CHECK(fallback_logs == 2,
          "diagonal yaw recovery must cap at 2 attempts (got=" + std::to_string(fallback_logs) + ")");
    CHECK(frames.idx < 25, "non-converging diagonal drift must terminate within bounded frames (got=" +
                               std::to_string(frames.idx) + ")");
    CHECK(guard.active_count() == 0, "all contacts released");
}

void test_control_probe_upgrades_to_full_observe_on_route_end() {
    struct EndUpgradeHooks final : public petit::nav::IWhiteLineTaskHooks {
        int step = 0;
        int full_end_calls = 0;
        int line_only_end_calls = 0;
        bool terminal_station_acted = false;

        petit::nav::WhiteLineSnapshot make_snap(petit::RouteStatus st, int station_side) {
            petit::nav::WhiteLineSnapshot s{};
            s.route.status = st;
            s.route.feet = {640, 457};
            s.route.nearest = {640, 420};
            s.route.heading = -std::numbers::pi * 0.5;
            s.route.angle = -std::numbers::pi * 0.5;
            s.route.station_side = station_side;
            s.route.station = {740, 450};
            s.up_px = (st == petit::RouteStatus::Follow) ? 140 : 0;
            s.line_px = (st == petit::RouteStatus::Lost) ? 0 : 2000;
            s.leg_rows = (st == petit::RouteStatus::Follow) ? 200 : 0;
            if (st != petit::RouteStatus::Lost) s.rail_x_720 = 640.0;
            return s;
        }

        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(
            const petit::ImageView&, double) override {
            if (step == 0) {
                ++step;
                return make_snap(petit::RouteStatus::Follow, 0);
            }
            if (step == 1) {
                ++step;
                return make_snap(petit::RouteStatus::Lost, 0); // 令 lost=1，下一帧触发 control_probe=true
            }
            ++full_end_calls;
            return make_snap(petit::RouteStatus::End, 1); // 完整感知发现末站右侧砍树点
        }

        std::optional<petit::nav::WhiteLineSnapshot> custom_observe_line_only(
            const petit::ImageView&, double) override {
            ++line_only_end_calls;
            return make_snap(petit::RouteStatus::End, 0); // 控制帧先落到 End（不含站点）
        }

        bool has_distinct_line_only_observe() const noexcept override { return true; }

        petit::nav::WhiteLineHookResult on_frame_observed(
            petit::Image&, int, const petit::nav::WhiteLineSnapshot& snap, petit::VirtualJoystick&) override {
            if (snap.route.status == petit::RouteStatus::End && snap.route.station_side != 0) {
                return {petit::nav::HookDecision::PauseAndAct, ""};
            }
            return {};
        }

        petit::nav::WhiteLineHookResult on_pause_act(
            petit::Image&, double, petit::VirtualJoystick&) override {
            terminal_station_acted = true;
            return {petit::nav::HookDecision::Complete, "已完成末站补砍"};
        }
    };

    FakeClock clk;
    RecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames{};
    frames.fn = [](int seq) { return make_textured_grass_720(seq); };
    EndUpgradeHooks hooks;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "控制帧End升级单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.allow_corner_turns = false;
    cfg.use_stall_guard = false;
    cfg.hot_reload_path.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hooks);
    const auto stats = nav.run();
    CHECK(stats.completed, "control probe landing on End must upgrade to full observe and complete: " + stats.reason);
    CHECK(hooks.line_only_end_calls >= 1, "expected control_probe line_only observe on End");
    CHECK(hooks.full_end_calls >= 1, "expected upgrade to custom_observe on End");
    CHECK(hooks.terminal_station_acted && stats.pause_actions == 1,
          "terminal-row station must be acted on after End upgrade");
    CHECK(guard.active_count() == 0, "all contacts released");
}

// 绘制带 90° 右拐角（L 形）的场景，并按当前镜头偏航角 cam_yaw_deg 旋转（cam_yaw_deg=90° 时新东段垂直指向上方）。
petit::Image make_l_corner_scene_720(double cam_yaw_deg, int seq, bool moved_past_corner) {
    petit::Image img = make_textured_grass_720(seq);
    if (moved_past_corner) {
        return make_rotated_road_720(90.0 - cam_yaw_deg, seq);
    }
    const double rad = -cam_yaw_deg * (std::numbers::pi / 180.0);
    const double c = std::cos(rad);
    const double s = std::sin(rad);
    const double cx = 640.0;
    const double cy = 457.0;
    for (int y = 90; y < 680; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 120; x < 1160; ++x) {
            const double dx = static_cast<double>(x) - cx;
            const double dy = static_cast<double>(y) - cy;
            // 反旋转回世界坐标（来路沿 +y 向下方，出路沿 +x 向右方）
            const double wx = dx * c + dy * s;
            const double wy = -dx * s + dy * c;
            const bool on_in_wl = (wy >= -4.0 && wy <= 220.0 && std::abs(wx) <= 4.5);
            const bool on_in_soil = (wy >= -22.0 && wy <= 220.0 && std::abs(wx) <= 22.0);
            const bool on_out_wl = (wx >= -4.0 && wx <= 360.0 && std::abs(wy) <= 4.5);
            const bool on_out_soil = (wx >= -22.0 && wx <= 360.0 && std::abs(wy) <= 22.0);
            if (on_in_wl || on_out_wl) {
                row[x * 3 + 0] = 238;
                row[x * 3 + 1] = 238;
                row[x * 3 + 2] = 238;
            } else if (on_in_soil || on_out_soil) {
                row[x * 3 + 0] = 43;
                row[x * 3 + 1] = 85;
                row[x * 3 + 2] = 132;
            }
        }
    }
    return img;
}

void test_rail_angle_and_strict_startup_straightening() {
    // 1. 验证全局主腿倾角 rail_heading_err_deg 正负符号，且与 +80px 横向偏移完全解耦。
    {
        const petit::Point feet{640, 457};
        const auto left_img = make_rotated_road_720(-12.0, 0, /*offset_x_px=*/80.0);
        const auto left_mask = petit::extract_soil_sandwich_white_line(left_img.view());
        const auto g_left = petit::nav::analyze_white_line_geometry(left_mask.view(), feet, 1.0);
        CHECK(g_left.has_rail_angle, "tilted -12 deg road must yield has_rail_angle");
        CHECK(g_left.rail_heading_err_deg < -9.0 && g_left.rail_heading_err_deg > -15.0,
              "top-left -12 deg road must give rail_heading_err_deg near -12 (got=" +
                  std::to_string(g_left.rail_heading_err_deg) + ")");

        const auto right_img = make_rotated_road_720(12.0, 0, /*offset_x_px=*/-75.0);
        const auto right_mask = petit::extract_soil_sandwich_white_line(right_img.view());
        const auto g_right = petit::nav::analyze_white_line_geometry(right_mask.view(), feet, 1.0);
        CHECK(g_right.has_rail_angle, "tilted +12 deg road must yield has_rail_angle");
        CHECK(g_right.rail_heading_err_deg > 9.0 && g_right.rail_heading_err_deg < 15.0,
              "top-right +12 deg road must give rail_heading_err_deg near +12 (got=" +
                  std::to_string(g_right.rail_heading_err_deg) + ")");
    }

    // 2. 严格垂直回正模式：起步 -12° 倾斜（原 8°..52° 死区）必须主动向左闭环转正至 ±4° 内。
    {
        FakeClock clk;
        RecordingTouch touch_be;
        double yaw_deg = -12.0;
        constexpr double kSimPxPerDeg = 4.65; // 对齐 720p 无死区 0.215 deg/px
        touch_be.on_cam_dx = [&](int dx) {
            yaw_deg -= static_cast<double>(dx) / kSimPxPerDeg;
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrames frames{};
        frames.fn = [&](int seq) { return make_rotated_road_720(yaw_deg, seq); };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;

        petit::nav::WhiteLineNavConfig cfg{};
        cfg.task_label = "起步视角拉直单测";
        cfg.line_detector = "cv";
        cfg.auto_lock_pitch = false;
        cfg.auto_jump = false;
        cfg.continuous_cruise = false;
        cfg.use_stall_guard = false;
        cfg.allow_corner_turns = true;
        cfg.strict_vertical_align = true;
        cfg.max_steps = 1;
        cfg.hot_reload_path.clear();
        cfg.profile_rel_path.clear();
        cfg.profile_section.clear();

        petit::nav::WhiteLineNavigator nav(ctx, cfg, nullptr);
        const auto stats = nav.run();
        CHECK(stats.completed, "strict startup align must complete: " + stats.reason);
        CHECK(touch_be.left_cam_drags >= 1, "expected leftward camera drag for -12 deg tilt");
        CHECK(std::abs(yaw_deg) <= 4.0,
              "strict startup align must converge within +/-4 deg (got=" + std::to_string(yaw_deg) + ")");
        CHECK(guard.active_count() == 0, "all contacts released");
    }
}

void test_strict_mode_closed_loop_90_deg_corner_turn_and_vertical_lock() {
    FakeClock clk;
    RecordingTouch touch_be;
    double cam_yaw_deg = 0.0;
    bool moved_past_corner = false;
    constexpr double kSimPxPerDeg = 4.65;
    touch_be.on_cam_dx = [&](int dx) {
        cam_yaw_deg += static_cast<double>(dx) / kSimPxPerDeg;
    };

    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames{};
    frames.fn = [&](int seq) {
        if (seq == 0) {
            return make_rotated_road_720(0.0, seq); // 首帧直走 1 步进入巡线态
        }
        return make_l_corner_scene_720(cam_yaw_deg, seq, moved_past_corner);
    };

    struct PostTurnHook final : public petit::nav::IWhiteLineTaskHooks {
        bool* moved_past = nullptr;
        int turned_q = 0;
        void on_corner_turned(int q) override { turned_q += q; }
        petit::nav::WhiteLineHookResult on_step_progress(
            int forward_steps, const petit::nav::WhiteLineSnapshot&) override {
            if (turned_q != 0 && forward_steps >= 2 && moved_past != nullptr) {
                *moved_past = true;
            }
            return {};
        }
    };
    PostTurnHook hook;
    hook.moved_past = &moved_past_corner;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "闭环90度弯道单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.use_stall_guard = false;
    cfg.allow_corner_turns = true;
    cfg.strict_vertical_align = true;
    cfg.max_steps = 3;
    cfg.hot_reload_path.clear();
    cfg.profile_rel_path.clear();
    cfg.profile_section.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hook);
    const auto stats = nav.run();
    CHECK(stats.completed, "90 deg closed-loop corner must complete: " + stats.reason);
    CHECK(stats.corner_turns == 1,
          "expected exactly 1 corner turn (got=" + std::to_string(stats.corner_turns) + ")");
    CHECK(hook.turned_q == 1, "expected +1 quarter turn callback");
    CHECK(std::abs(cam_yaw_deg - 90.0) <= 5.0,
          "closed-loop 90 deg corner must align camera to 90+/-5 deg (got=" + std::to_string(cam_yaw_deg) + ")");
    CHECK(guard.active_count() == 0, "all contacts released");
}

void test_strict_mode_curved_bend_smooth_camera_tracking() {
    FakeClock clk;
    RecordingTouch touch_be;
    double cam_yaw_deg = 0.0;
    double road_heading_deg = 0.0;
    int steps_done = 0;
    constexpr double kSimPxPerDeg = 4.65;
    touch_be.on_cam_dx = [&](int dx) {
        cam_yaw_deg += static_cast<double>(dx) / kSimPxPerDeg;
    };

    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames{};
    frames.fn = [&](int seq) {
        const double apparent_yaw = road_heading_deg - cam_yaw_deg;
        return make_rotated_road_720(apparent_yaw, seq);
    };

    struct BendHook final : public petit::nav::IWhiteLineTaskHooks {
        double* road_deg = nullptr;
        int* steps = nullptr;
        std::string diag;
        petit::nav::WhiteLineHookResult on_step_progress(
            int forward_steps, const petit::nav::WhiteLineSnapshot& snap) override {
            if (steps != nullptr) *steps = forward_steps;
            diag += "[s" + std::to_string(forward_steps) +
                    " st=" + std::to_string(static_cast<int>(snap.route.status)) +
                    " ra=" + std::to_string(snap.has_rail_angle ? 1 : 0) +
                    " rdeg=" + std::to_string(static_cast<int>(std::lround(snap.rail_heading_err_deg))) +
                    " hdeg=" + std::to_string(static_cast<int>(std::lround(snap.heading_err_deg))) +
                    " rows=" + std::to_string(snap.leg_rows) +
                    " up=" + std::to_string(snap.up_px) +
                    " br=" + std::to_string(snap.has_near_branch ? 1 : 0) +
                    " l=" + std::to_string(snap.left_px) +
                    " r=" + std::to_string(snap.right_px) + "]";
            // 走出第 1 步后进入 +24° 缓弯路段，检验巡线中自动平滑跟镜拉直。
            if (forward_steps >= 1 && road_deg != nullptr) {
                *road_deg = 24.0;
            }
            return {};
        }
    };
    BendHook hook;
    hook.road_deg = &road_heading_deg;
    hook.steps = &steps_done;

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "缓弯平滑跟镜单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.use_stall_guard = false;
    cfg.allow_corner_turns = true;
    cfg.strict_vertical_align = true;
    cfg.align_cooldown_s = 0.0;
    cfg.max_steps = 4;
    cfg.hot_reload_path.clear();
    cfg.profile_rel_path.clear();
    cfg.profile_section.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hook);
    const auto stats = nav.run();
    CHECK(stats.completed, "curved bend tracking must complete: " + stats.reason);
    CHECK(touch_be.right_cam_drags >= 1,
          "expected rightward camera drag to follow +24 deg curved bend " + hook.diag);
    CHECK(std::abs(cam_yaw_deg - 24.0) <= 5.0,
          "curved bend tracking must align camera to 24+/-5 deg (got=" + std::to_string(cam_yaw_deg) + ")");
    CHECK(guard.active_count() == 0, "all contacts released");
}

void test_parallel_offline_rail_skips_90_deg_corner_turn_and_recenters() {
    FakeClock clk;
    RecordingTouch touch_be;
    double off_x_px = 0.0;
    int move_pulses = 0;

    struct OfflineHook final : public petit::nav::IWhiteLineTaskHooks {
        double* off_x = nullptr;
        int* pulses = nullptr;
        int obs_n = 0;
        petit::nav::WhiteLineHookResult on_step_progress(
            int forward_steps, const petit::nav::WhiteLineSnapshot&) override {
            if (forward_steps == 1 && off_x != nullptr) {
                *off_x = 85.0; // 模拟砍树进站后偏离竖直白线 +85px
            }
            return {};
        }
        petit::nav::WhiteLineHookResult on_recovery_step(int side_sign) override {
            if (side_sign > 0 && off_x != nullptr) {
                *off_x = 0.0; // 横移回线完成
                if (pulses != nullptr) ++(*pulses);
            }
            return {};
        }
        std::optional<petit::nav::WhiteLineSnapshot> custom_observe(
            const petit::ImageView&, double) override {
            ++obs_n;
            petit::nav::WhiteLineSnapshot s{};
            s.route.feet = {640, 457};
            s.route.nearest = {640 + static_cast<int>(*off_x), 420};
            s.route.heading = -std::numbers::pi * 0.5;
            s.route.angle = -std::numbers::pi * 0.5;
            s.fused_mask = petit::Image(1280, 720, 1, 0);
            const int rx = 640 + static_cast<int>(*off_x);
            for (int y = 140; y < 620; ++y) {
                std::uint8_t* row = s.fused_mask.row(y);
                for (int x = rx - 4; x <= rx + 4; ++x) row[x] = 255;
            }
            if (std::abs(*off_x) > 30.0) {
                s.route.status = petit::RouteStatus::Lost;
                petit::nav::populate_white_line_snapshot_arms(s, 1.0);
                // 即使脚下右侧有平行白线像素落入右臂扇区，也绝不可误触发右转 90° 甩镜。
                s.up_px = 0;
                s.right_px = 110;
            } else {
                s.route.status = petit::RouteStatus::Follow;
                petit::nav::populate_white_line_snapshot_arms(s, 1.0);
            }
            return s;
        }
    };
    OfflineHook hook;
    hook.off_x = &off_x_px;
    hook.pulses = &move_pulses;

    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    ScriptFrames frames{};
    frames.fn = [](int seq) { return make_textured_grass_720(seq); };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;

    petit::nav::WhiteLineNavConfig cfg{};
    cfg.task_label = "平行偏线防误甩镜单测";
    cfg.line_detector = "cv";
    cfg.auto_lock_pitch = false;
    cfg.auto_jump = false;
    cfg.continuous_cruise = false;
    cfg.use_stall_guard = false;
    cfg.allow_corner_turns = true;
    cfg.max_steps = 2;
    cfg.hot_reload_path.clear();
    cfg.profile_rel_path.clear();
    cfg.profile_section.clear();

    petit::nav::WhiteLineNavigator nav(ctx, cfg, &hook);
    const auto stats = nav.run();
    CHECK(stats.completed, "parallel offline rail must recenter and complete: " + stats.reason);
    CHECK(stats.corner_turns == 0, "parallel offline rail must NOT trigger 90 deg corner turn");
    CHECK(touch_be.left_cam_drags == 0 && touch_be.right_cam_drags == 0,
          "parallel offline rail must NOT drag camera");
    CHECK(move_pulses == 1, "expected horizontal recenter recovery step");
    CHECK(guard.active_count() == 0, "all contacts released");
}

} // namespace

int main() {
    test_geometry_metrics_for_offline_branch_and_diagonal();
    test_line_only_hook_skips_full_observe_on_control_frames();
    test_startup_recenter_near_branch_and_ortho_probe_rollback();
    test_diagonal_35_deg_yaw_drift_fallback_recovers();
    test_diagonal_yaw_non_converging_caps_retries_and_exits_cleanly();
    test_control_probe_upgrades_to_full_observe_on_route_end();
    test_rail_angle_and_strict_startup_straightening();
    test_strict_mode_closed_loop_90_deg_corner_turn_and_vertical_lock();
    test_strict_mode_curved_bend_smooth_camera_tracking();
    test_parallel_offline_rail_skips_90_deg_corner_turn_and_recenters();
    if (g_failures == 0) {
        std::cout << "test_white_line_pr777 passed!\n";
        return 0;
    }
    return 1;
}
