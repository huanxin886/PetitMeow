#include <cmath>
#include <cstdint>
#include <iostream>
#include <optional>
#include <string>
#include <vector>

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/vision/mask_ops.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/chop_viewgen_ai.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/perception/onnx/ops.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/touch_guard.hpp"

namespace {

using namespace petit;
using namespace petit::perception;
using namespace petit::services;

int g_failures = 0;

void expect_true(bool cond, const char* msg) {
    if (!cond) {
        std::cerr << "[FAIL] " << msg << "\n";
        ++g_failures;
    }
}

struct RecordedTouch {
    std::string kind;
    int x = 0;
    int y = 0;
    int key = 0;
};

class MockBackend final : public ITouchBackend {
public:
    bool touch_down(int, int x, int y, int) override { events.push_back({"down", x, y, 0}); return true; }
    bool touch_move(int, int x, int y, int) override { events.push_back({"move", x, y, 0}); return true; }
    bool touch_up(int) override { events.push_back({"up", 0, 0, 0}); return true; }
    bool click(int x, int y, int, int) override { events.push_back({"click", x, y, 0}); return true; }
    bool swipe(int x1, int y1, int, int, int, int, int) override { events.push_back({"swipe", x1, y1, 0}); return true; }
    bool click_key(int keycode) override { events.push_back({"key", 0, 0, keycode}); return true; }

    bool has_click_near(Point pt, int tol = 6) const {
        for (const auto& e : events) {
            if (e.kind == "click" && std::abs(e.x - pt.x) <= tol && std::abs(e.y - pt.y) <= tol) {
                return true;
            }
        }
        return false;
    }
    bool has_key(int keycode) const {
        for (const auto& e : events) {
            if (e.kind == "key" && e.key == keycode) return true;
        }
        return false;
    }

    std::vector<RecordedTouch> events;
};

struct TestEnv {
    CoordMapper mapper{1280, 720};
    MockBackend backend{};
    TouchGuard touch{backend, capability_for_backend(BackendMode::Shizuku)};
    double now_s = 100.0;
    ServiceContext ctx{};

    TestEnv() {
        ctx.mapper = &mapper;
        ctx.touch = &touch;
        ctx.clock = ServiceClock{[this]() { return now_s; }, [this](double dt) { if (dt > 0.0) now_s += dt; }};
    }
};

Image make_bgr(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    Image img(w, h, PixelFormat::BGR24, 0);
    img.fill_bgr(b, g, r);
    return img;
}

void paint_circle(Image& frame, Point c, double r_lo, double r_hi, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    const int lim = static_cast<int>(std::ceil(r_hi)) + 1;
    for (int dy = -lim; dy <= lim; ++dy) {
        for (int dx = -lim; dx <= lim; ++dx) {
            const double d = std::hypot(dx, dy);
            const int x = c.x + dx;
            const int y = c.y + dy;
            if (x < 0 || x >= frame.width() || y < 0 || y >= frame.height()) continue;
            if (d >= r_lo && d <= r_hi) {
                frame.set_bgr(x, y, b, g, r);
            }
        }
    }
}

void test_axe_two_segment_dark_canopy_and_startup_switch() {
    TestEnv env;
    const Point action = env.mapper.point("cast_button");
    const Point wheel = env.mapper.point("tool_wheel");

    // 1. 暗树冠背景（半透明暗底盘与外圈同暗）+ 上方实心米白 tool_wheel 圆钮 + 手机端双段式斧头（路径 B）。
    Image dark_canopy = make_bgr(1280, 720, 48, 56, 44);
    paint_circle(dark_canopy, action, 0.0, 58.0, 52, 58, 50);
    paint_circle(dark_canopy, wheel, 0.0, 26.0, 225, 232, 238);
    // 手机端双段式斧头：斧柄与斧刃之间留 3px 细缝（48x48 缩放后仍为两大连通域，每块 >= 80 px，合计 <= 680 px）。
    dark_canopy.fill_rect_bgr({action.x + 2, action.y - 2, 10, 32}, 242, 242, 242);
    dark_canopy.fill_rect_bgr({action.x - 24, action.y - 24, 34, 18}, 242, 242, 242);

    env.ctx.is_rod_equipped = [](const ImageView&, const CoordMapper&) { return false; };
    env.ctx.ocr.recognize_fn = [](const ImageView&, const Rect&) { return std::vector<OcrHit>{}; };

    ToolService svc;
    FramePerception fp;
    fp.reset_for_frame(dark_canopy.view(), 1u);
    expect_true(svc.probe_axe_ready(env.ctx, fp),
                "two-segment mobile axe on dark canopy with bright tool_wheel passes probe_axe_ready");

    // 2. FrameKey 含 frame_resets 校验：相同指针/尺寸但在原地篡改后重置帧时必须失效缓存并重新评估。
    Image mut_frame = dark_canopy.clone();
    fp.reset_for_frame(mut_frame.view(), 2u);
    expect_true(svc.probe_axe_ready(env.ctx, fp), "initial mutable frame axe ready");
    mut_frame.fill_bgr(48, 56, 44);
    fp.invalidate();
    fp.reset_for_frame(mut_frame.view(), 3u);
    expect_true(!svc.probe_axe_ready(env.ctx, fp), "reused buffer with new frame_resets invalidates ToolService cache");

    // 3. GuardPolicy::woodcutting() 严禁切斧，GuardPolicy::woodcutting_startup() 授权开局切斧并回写最新帧。
    const Image blank = make_bgr(1280, 720, 40, 40, 40);
    Image wheel_open = blank.clone();
    wheel_open.fill_rect_bgr(env.mapper.map_roi({Anchor::TopRight, -320.0, 40.0, 150.0, 220.0}), 225, 225, 225);
    const Point fallback_axe = env.mapper.map_point({Anchor::TopRight, -260.0, 288.0});

    int joy_releases = 0;
    GuardPolicy runtime_wc = GuardPolicy::woodcutting();
    fp.reset_for_frame(blank.view(), 10u);
    const auto denied = svc.set_tool_equipped(env.ctx, fp, ToolKind::Axe, true, runtime_wc);
    expect_true(!denied.ok() && denied.status == ToolSwitchStatus::PolicyDenied && env.backend.events.empty(),
                "GuardPolicy::woodcutting() strictly blocks wheel open");

    GuardPolicy startup_wc = GuardPolicy::woodcutting_startup();
    startup_wc.release_joystick = [&]() { ++joy_releases; };
    int post_click_polls = 0;
    env.ctx.capture_frame = [&]() -> Result<Image> {
        if (env.backend.has_click_near(fallback_axe)) {
            ++post_click_polls;
            // 模拟第 1 次复核尚未切完、第 2 次复核才切到斧头，验证 post_click_verify_polls=2 生效。
            return Result<Image>::success(post_click_polls >= 2 ? dark_canopy.clone() : blank.clone());
        }
        const bool held = !env.backend.events.empty();
        return Result<Image>::success(held ? wheel_open.clone() : blank.clone());
    };

    Image out_frame;
    fp.reset_for_frame(blank.view(), 11u);
    const auto switched = svc.set_tool_equipped(env.ctx, fp, ToolKind::Axe, true, startup_wc, {}, &out_frame);
    expect_true(switched.ok() && switched.status == ToolSwitchStatus::Switched && switched.wheel_opened &&
                    switched.equipped_after && !switched.used_ocr_hit && switched.last_expand_diff >= 18.0 &&
                    env.backend.has_click_near(fallback_axe) && joy_releases >= 1 &&
                    post_click_polls == 2 && !out_frame.empty(),
                "GuardPolicy::woodcutting_startup() switches axe via fallback, 2-poll verify, and returns final frame");
}

void test_rod_template_wide_roi_and_scale() {
    CoordMapper mapper(1280, 720);
    // 构造带高对比斜纹与鱼钩拐角的合成钓竿灰度模板（48x48）。
    Image tpl(48, 48, PixelFormat::Gray8, 30);
    for (int i = 6; i < 42; ++i) {
        tpl.row(i)[i] = 240;
        tpl.row(i)[std::min(47, i + 1)] = 235;
        tpl.row(i)[std::max(0, i - 1)] = 220;
    }
    for (int y = 30; y < 44; ++y) {
        tpl.row(y)[14] = 245;
        tpl.row(y)[15] = 245;
    }
    for (int x = 14; x < 34; ++x) {
        tpl.row(42)[x] = 245;
        tpl.row(43)[x] = 245;
    }

    // 把模板放大 1.22x 并向 rod_action 左上方偏移 20px，验证 0.5x 粗筛 + ±32px 扩窗 + 6 尺度命中。
    const Rect rod_roi = mapper.roi("rod_action");
    const Image scaled = resize(tpl.view(), static_cast<int>(std::lround(48 * 1.22)),
                                static_cast<int>(std::lround(48 * 1.22)), InterpMode::Bilinear);
    Image frame = make_bgr(1280, 720, 45, 55, 65);
    // 在 rod_roi 内部给一点对比纹理避免 crop std < 12 提前拒绝。
    frame.fill_rect_bgr({rod_roi.x + 10, rod_roi.y + 10, 24, 24}, 180, 180, 180);
    const int dst_x = rod_roi.x - 18;
    const int dst_y = rod_roi.y - 16;
    for (int y = 0; y < scaled.height(); ++y) {
        for (int x = 0; x < scaled.width(); ++x) {
            const std::uint8_t v = scaled.row(y)[x];
            frame.set_bgr(dst_x + x, dst_y + y, v, v, v);
        }
    }

    const double sc = ToolService::match_rod_template_score(frame.view(), tpl.view(), 1.0, mapper);
    expect_true(sc >= ToolService::kRodCcThreshold,
                "ToolService::match_rod_template_score finds shifted 1.22x rod via wide ROI and 0.5x fast search");
}

void test_eat_pre_guard_3step_bag_escalation_and_overeat() {
    TestEnv env;
    const Image frame = make_bgr(1280, 720, 50, 50, 50);
    const Point close_pt = env.mapper.point("close_button");
    const Point alt_pt = env.mapper.map_point({Anchor::TopRight, -66.0, 35.0});

    // 1. 便携餐食包在前两次 X 点击后仍开，第 3 次 BACK 键后关闭并进入空闲 HUD。
    bool bag_open = true;
    bool idle_hud = false;
    env.ctx.is_idle_hud = [&](const ImageView&, const CoordMapper&) { return idle_hud; };
    env.ctx.capture_frame = [&]() -> Result<Image> {
        if (env.backend.has_key(common::kAndroidKeyBack)) {
            bag_open = false;
            idle_hud = true;
        }
        return Result<Image>::success(frame.clone());
    };

    AutoEatService eat;
    FoodProbeHooks hooks{};
    hooks.inspect_food = [&](const ImageView&, const CoordMapper&) {
        return FoodPerception{idle_hud, false, false, true, idle_hud, bag_open, 0.0, 0.0};
    };
    hooks.detect_food_bag = [&](const ImageView&, const CoordMapper&) {
        FoodBagHit h{};
        if (bag_open) {
            h.kind = FoodBagKind::PortableFoodBag;
            h.close_pt = close_pt;
        }
        return h;
    };
    eat.set_probe_hooks(std::move(hooks));

    PreEatGuardOptions pre_opts{};
    pre_opts.timeout_s = 3.5;
    pre_opts.settle_s = 0.0;
    pre_opts.close_portable_bag_before_eat = true;
    const PreEatGuardResult pre = eat.wait_pre_eat_ready(env.ctx, GuardPolicy::standard(), pre_opts);
    expect_true(pre.hud_ready && pre.bag_close_attempts == 3 &&
                    env.backend.has_click_near(close_pt) &&
                    env.backend.has_click_near(alt_pt) &&
                    env.backend.has_key(common::kAndroidKeyBack),
                "wait_pre_eat_ready escalates portable food bag close: close_pt -> high X -> BACK");

    // 2. 进食前命中过饱确认弹窗 -> execute_eat_guarded 安全取消并复核弹窗消失后返回 OvereatDismissed。
    env.backend.events.clear();
    bag_open = false;
    idle_hud = false;
    env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect&) {
        if (env.backend.has_click_near({550, 458})) {
            return std::vector<OcrHit>{};
        }
        return std::vector<OcrHit>{
            {"饱食度已满，是否继续食用", {460, 260, 320, 40}, 0.96},
            {"取消", {500, 440, 100, 36}, 0.98},
        };
    };
    FramePerception fp;
    const auto ov_res = eat.execute_eat_guarded(env.ctx, fp, GuardPolicy::standard(), env.now_s, pre_opts, true);
    expect_true(ov_res.outcome == EatOutcome::OvereatDismissed && ov_res.overeat_cancelled &&
                    env.backend.has_click_near({550, 458}),
                "execute_eat_guarded dismisses overeat confirm before eating");

    // 3. 取消按钮首击点空 -> 自动升级点击 overeat_cancel 与 BACK 键兜底，复核消失后才返回 OvereatDismissed。
    env.backend.events.clear();
    const Point miss_cancel_pt{550, 458};
    const Point fallback_cancel_pt = env.mapper.point("overeat_cancel");
    env.ctx.ocr.recognize_fn = [&](const ImageView&, const Rect&) {
        if (env.backend.has_key(common::kAndroidKeyBack)) {
            return std::vector<OcrHit>{};
        }
        return std::vector<OcrHit>{
            {"效果覆盖，是否食用", {460, 260, 320, 40}, 0.96},
            {"否", {miss_cancel_pt.x - 20, miss_cancel_pt.y - 12, 40, 24}, 0.98},
        };
    };
    FramePerception fp_esc;
    const auto esc_res = eat.execute_eat_guarded(env.ctx, fp_esc, GuardPolicy::standard(), env.now_s, pre_opts, true);
    expect_true(esc_res.outcome == EatOutcome::OvereatDismissed && esc_res.overeat_cancelled &&
                    env.backend.has_click_near(miss_cancel_pt) &&
                    env.backend.has_click_near(fallback_cancel_pt) &&
                    env.backend.has_key(common::kAndroidKeyBack),
                "overeat cancel escalates OCR center -> overeat_cancel -> BACK and verifies dismissal");
}

// 4. 验证 map_safe_rect_to_grid 尺寸一致性回退与边界钳位、chop_viewgen y_start 子视图隔离，以及非空 warning 向量不吞告警。
void test_onnx_grid_safe_rect_y_start_and_warning_preserve() {
    // 4a. 正常匹配尺寸的安全区映射（1600x720 左右各 160px 黑边 -> 512x288 网格）。
    const CoordMapper wide_mapper(1600, 720, Insets{160, 0, 160, 0});
    const Rect mapped = perception::onnx::map_safe_rect_to_grid(512, 288, 1600, 720, &wide_mapper);
    expect_true(mapped.x == 51 && mapped.y == 0 && mapped.w == 410 && mapped.h == 288,
                "map_safe_rect_to_grid scales matching safe_rect into native grid");

    // 4b. 基准尺寸错配（target 1280x720 vs mapper 1600x720）必须回退整张网格 {0, 0, mask_w, mask_h}。
    const Rect mismatched = perception::onnx::map_safe_rect_to_grid(512, 288, 1280, 720, &wide_mapper);
    expect_true(mismatched.x == 0 && mismatched.y == 0 && mismatched.w == 512 && mismatched.h == 288,
                "map_safe_rect_to_grid falls back to full grid on target/mapper size mismatch");

    // 4c. 边界钳位：无论安全区如何贴边或存在负/非整除比例，结果始终严格位于 [0, mask_w] x [0, mask_h]。
    const CoordMapper edge_mapper(1280, 720, Insets{-40, -20, 0, 0});
    const Rect clamped = perception::onnx::map_safe_rect_to_grid(511, 287, 1280, 720, &edge_mapper);
    expect_true(clamped.x >= 0 && clamped.y >= 0 && clamped.right() <= 511 && clamped.bottom() <= 287 &&
                    !clamped.empty(),
                "map_safe_rect_to_grid clamps output rect strictly within [0, mask_w] x [0, mask_h]");

    // 4d. chop_viewgen_geometry 仅扫描 [y_start=390, h) 子视图：y < 390 噪声即使与下方砖块相连也被安全截断。
    Image wl(1280, 720, PixelFormat::Gray8, 0);
    Image soil(1280, 720, PixelFormat::Gray8, 0);
    Image tile(1280, 720, PixelFormat::Gray8, 0);
    for (int y = 510; y < 560; ++y) {
        std::uint8_t* row = tile.row(y);
        for (int x = 450; x < 510; ++x) row[x] = 255;
    }
    // 上方 y < 390 大块噪声通过窄竖条桥接到下方砖块：若不做 [390, h) 隔离会将整块质心拉到 cy < 450 导致漏检。
    for (int y = 200; y < 390; ++y) {
        std::uint8_t* row = tile.row(y);
        for (int x = 450; x < 510; ++x) row[x] = 255;
    }
    for (int y = 385; y < 512; ++y) {
        std::uint8_t* row = tile.row(y);
        for (int x = 478; x < 482; ++x) row[x] = 255;
    }
    const LowAngleObs obs = analyze_low_angle_masks(wl.view(), soil.view(), tile.view());
    expect_true(obs.tiles.size() == 1 && obs.tiles[0].bbox.y >= 390 &&
                    obs.tiles[0].cy >= 500.0 && obs.tiles[0].cy <= 545.0,
                "analyze_low_angle_masks isolates [y_start, h) subview and prevents y < 390 noise from dragging cy");

    // 4e. load_single_model_from_resolver 在调用方 diag_warnings 已有旧条目时，缺失模型仍补录告警。
    const ResourceResolver missing_resolver(std::filesystem::path("D:/nonexistent_petit_d3_model_dir_xyz"), {});
    ChopViewGenSegmenterAI dummy_ai;
    perception::onnx::ModelRegistry::BoundModels bound{};
    bound.chop_viewgen_seg = &dummy_ai;
    std::vector<std::string> warnings = {"prior_warning"};
    const bool loaded = perception::onnx::load_single_model_from_resolver(
        perception::onnx::ModelId::ChopViewgenSeg, bound, missing_resolver, "auto", 1, &warnings, nullptr,
        InferenceEp::Cpu);
    expect_true(!loaded && warnings.size() >= 2 && warnings[0] == "prior_warning",
                "load_single_model_from_resolver appends fallback warning even when diag_warnings is non-empty");
}

} // namespace

int main() {
    test_axe_two_segment_dark_canopy_and_startup_switch();
    test_rod_template_wide_roi_and_scale();
    test_eat_pre_guard_3step_bag_escalation_and_overeat();
    test_onnx_grid_safe_rect_y_start_and_warning_preserve();

    if (g_failures > 0) {
        std::cerr << "[test_d3_l0l1l2_services] FAILED count=" << g_failures << "\n";
        return 1;
    }
    std::cout << "[test_d3_l0l1l2_services] PASSED (4 test suites)\n";
    return 0;
}
