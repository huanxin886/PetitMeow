#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/fish_onnx.hpp"
#include "petit/fixed_fishing_helper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit::detail {
using FixedTestBobberHookFn =
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>;
void set_bobber_detect_test_hook(FixedTestBobberHookFn hook);
} // namespace petit::detail

namespace {

struct ScopedBobberHook {
    explicit ScopedBobberHook(petit::detail::FixedTestBobberHookFn fn) {
        petit::detail::set_bobber_detect_test_hook(std::move(fn));
    }
    ~ScopedBobberHook() { petit::detail::set_bobber_detect_test_hook({}); }
};

class FixedTestClock final : public petit::IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class FixedRecordingTouch final : public petit::ITouchBackend {
public:
    struct DragSeg {
        int contact = 0;
        int x0 = 0;
        int y0 = 0;
        int x1 = 0;
        int y1 = 0;
        int min_x = 0;
        int max_x = 0;
        int min_y = 0;
        int max_y = 0;
    };
    struct ClickEv {
        int contact = 0;
        int x = 0;
        int y = 0;
    };

    std::function<void(int dx, int dy)> on_camera_drag_complete;
    int downs = 0;
    int ups = 0;
    int cast_downs = 0;
    int left_stick_touches = 0;
    bool pressed[4]{};
    int cur_x[4]{};
    int cur_y[4]{};
    DragSeg active_seg[4]{};
    std::vector<DragSeg> camera_drags;
    std::vector<ClickEv> clicks;
    std::vector<petit::Point> all_camera_points;

    static bool is_left_stick_zone(int x, int y) {
        return x <= 390 && y >= 405;
    }

    bool touch_down(int contact, int x, int y, int) override {
        ++downs;
        if (contact >= 0 && contact < 4) {
            pressed[contact] = true;
            cur_x[contact] = x;
            cur_y[contact] = y;
            active_seg[contact] = DragSeg{contact, x, y, x, y, x, x, y, y};
        }
        if (is_left_stick_zone(x, y)) {
            ++left_stick_touches;
        }
        if (contact == 0 && x >= 900 && y >= 400) {
            ++cast_downs;
        }
        if (contact == petit::VirtualJoystick::kCameraContact) {
            all_camera_points.push_back({x, y});
        }
        return true;
    }

    bool touch_move(int contact, int x, int y, int) override {
        if (contact >= 0 && contact < 4) {
            cur_x[contact] = x;
            cur_y[contact] = y;
            auto& seg = active_seg[contact];
            seg.x1 = x;
            seg.y1 = y;
            seg.min_x = std::min(seg.min_x, x);
            seg.max_x = std::max(seg.max_x, x);
            seg.min_y = std::min(seg.min_y, y);
            seg.max_y = std::max(seg.max_y, y);
        }
        if (is_left_stick_zone(x, y)) {
            ++left_stick_touches;
        }
        if (contact == petit::VirtualJoystick::kCameraContact) {
            all_camera_points.push_back({x, y});
        }
        return true;
    }

    bool touch_up(int contact) override {
        ++ups;
        if (contact >= 0 && contact < 4) {
            const bool was_cam = pressed[contact] && (contact == petit::VirtualJoystick::kCameraContact);
            pressed[contact] = false;
            if (was_cam) {
                const DragSeg seg = active_seg[contact];
                camera_drags.push_back(seg);
                if (on_camera_drag_complete) {
                    on_camera_drag_complete(seg.x1 - seg.x0, seg.y1 - seg.y0);
                }
            }
        }
        return true;
    }

    bool click(int x, int y, int contact, int) override {
        if (is_left_stick_zone(x, y)) {
            ++left_stick_touches;
        }
        clicks.push_back({contact, x, y});
        return true;
    }

    bool swipe(int x1, int y1, int x2, int y2, int, int contact, int) override {
        if (is_left_stick_zone(x1, y1) || is_left_stick_zone(x2, y2)) {
            ++left_stick_touches;
        }
        DragSeg seg{contact, x1, y1, x2, y2, std::min(x1, x2), std::max(x1, x2), std::min(y1, y2), std::max(y1, y2)};
        camera_drags.push_back(seg);
        all_camera_points.push_back({x1, y1});
        all_camera_points.push_back({x2, y2});
        if (on_camera_drag_complete) {
            on_camera_drag_complete(x2 - x1, y2 - y1);
        }
        return true;
    }

    bool any_pressed() const {
        for (bool p : pressed) {
            if (p) return true;
        }
        return false;
    }
};

class FixedLambdaFrames final : public petit::IFrameSource {
public:
    explicit FixedLambdaFrames(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    std::function<petit::Image(int)> fn;
    int calls = 0;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(calls++));
    }
};

class FixedLambdaOcr final : public petit::IOcrProvider {
public:
    explicit FixedLambdaOcr(std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> f)
        : fn(std::move(f)) {}
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn ? fn(frame, roi) : std::vector<petit::OcrHit>{};
    }
};

class FixedTagHud final : public petit::IHudProbe {
public:
    bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
        return !f.empty() && f.ptr(0, 0)[2] == 1;
    }
    bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
        return is_idle_hud(f, m);
    }
};

struct MockFishSpec {
    double cx = 640.0;
    double cy = 260.0;
    double w = 64.0;
    double h = 36.0;
    double conf = 0.88;
    int class_id = 0;
};

class ScriptedFishEngine final : public petit::IFishInferenceEngine {
public:
    std::function<std::vector<MockFishSpec>(int)> provider;
    int calls = 0;

    bool is_loaded() const override { return true; }

    petit::Result<petit::RawYoloTensor> run(const std::vector<float>&, int, int) override {
        const auto specs = provider ? provider(calls++) : std::vector<MockFishSpec>{};
        petit::RawYoloTensor t{};
        t.dim0 = 1;
        t.dim1 = static_cast<int>(specs.size());
        t.dim2 = 6;
        t.data.reserve(specs.size() * 6u);
        // 1280x720 -> 640x640 letterbox: scale = 0.5, pad_x = 0, pad_y = 140
        for (const auto& sp : specs) {
            const double x1 = (sp.cx - sp.w * 0.5) * 0.5;
            const double y1 = (sp.cy - sp.h * 0.5) * 0.5 + 140.0;
            const double x2 = (sp.cx + sp.w * 0.5) * 0.5;
            const double y2 = (sp.cy + sp.h * 0.5) * 0.5 + 140.0;
            t.data.push_back(static_cast<float>(x1));
            t.data.push_back(static_cast<float>(y1));
            t.data.push_back(static_cast<float>(x2));
            t.data.push_back(static_cast<float>(y2));
            t.data.push_back(static_cast<float>(sp.conf));
            t.data.push_back(static_cast<float>(sp.class_id));
        }
        return petit::Result<petit::RawYoloTensor>::success(std::move(t));
    }
};

petit::Image make_ocean_frame(bool idle_tag,
                              int water_x0 = 260,
                              int water_y0 = 110,
                              int water_w = 760,
                              int water_h = 280) {
    petit::Image img(1280, 720, 3);
    // 暖色沙滩背景（R-B >= 30，H≈22）
    img.fill_bgr(140, 185, 215);
    const petit::Rect wr = petit::Rect{water_x0, water_y0, water_w, water_h}.clamped(1280, 720);
    if (!wr.empty()) {
        // 标准深海 BGR=(198, 126, 26) -> H≈105, S≈221, R/B≈0.13, B-G=72
        img.fill_rect_bgr(wr, 198, 126, 26);
    }
    img.set_bgr(0, 0, 0, 0, idle_tag ? 1 : 0);
    return img;
}

petit::Image make_bazaar_canal_frame(bool idle_tag, bool with_normal_fish, bool with_gold_fish) {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(170, 165, 195);
    // 高饱和青蓝街市运河 BGR=(205, 138, 4) -> H≈100, S≈250, R=4 < 10
    img.fill_rect_bgr({160, 100, 960, 440}, 205, 138, 4);
    if (with_normal_fish) {
        // 暗蓝鱼影（V 显著低于运河底色，H≈104）
        img.fill_rect_bgr({500, 260, 44, 24}, 92, 42, 4);
    }
    if (with_gold_fish) {
        // 金色鱼影（H∈[14,34], S>=115, R-B>=40）
        img.fill_rect_bgr({740, 270, 48, 28}, 20, 185, 245);
    }
    img.set_bgr(0, 0, 0, 0, idle_tag ? 1 : 0);
    return img;
}

petit::Image make_inland_river_frame(bool idle_tag, bool with_gold_fish) {
    petit::Image img(1280, 720, 3);
    // 绿草岸边（H≈55, S>=90, G>=R+15）触发 segment_river_water 春夏河分支
    img.fill_bgr(42, 148, 56);
    // 青绿内陆河面（H≈76, S≈135, G-R>=45, B-G<=0 避开深海 B-G>=14）
    img.fill_rect_bgr({220, 120, 840, 320}, 136, 174, 74);
    if (with_gold_fish) {
        img.fill_rect_bgr({640, 250, 48, 28}, 22, 188, 246);
    }
    img.set_bgr(0, 0, 0, 0, idle_tag ? 1 : 0);
    return img;
}

void draw_cast_button_backdrop(petit::Image& img, const petit::CoordMapper& mapper) {
    // 模拟手游右下角半透明暗灰按键底盘与周边，避免暖沙滩背景触发 CastButtonWatcher 环境暖色静态拦截。
    const petit::Point c = mapper.cast_stick_center();
    const double s = mapper.scale();
    const int rad = static_cast<int>(std::ceil(115.0 * s));
    img.fill_rect_bgr(petit::Rect{c.x - rad, c.y - rad, rad * 2, rad * 2}.clamped(img.width(), img.height()),
                      75, 72, 65);
}

void draw_bite_ring(petit::Image& img, const petit::CoordMapper& mapper) {
    draw_cast_button_backdrop(img, mapper);
    const petit::Point c = mapper.cast_stick_center();
    const double s = mapper.scale();
    const int rad = static_cast<int>(std::ceil(82.0 * s)) + 1;
    for (int y = std::max(0, c.y - rad); y <= std::min(img.height() - 1, c.y + rad); ++y) {
        for (int x = std::max(0, c.x - rad); x <= std::min(img.width() - 1, c.x + rad); ++x) {
            const double d = std::hypot(static_cast<double>(x - c.x), static_cast<double>(y - c.y));
            if (d >= 62.0 * s && d <= 80.0 * s) {
                img.set_bgr(x, y, 75, 215, 248);
            }
        }
    }
}

void draw_catch_toast_visual(petit::Image& img, const petit::CoordMapper& mapper) {
    const petit::Rect r = mapper.roi("catch_toast").clamped(img.width(), img.height());
    if (r.empty()) return;
    img.fill_rect_bgr(r, 28, 32, 38);
    img.fill_rect_bgr({r.x + 12, r.y + r.h / 3, std::max(16, r.w / 2), std::max(8, r.h / 4)}, 242, 244, 248);
}

void draw_hollow_circle_bgr(petit::Image& img,
                            double cx,
                            double cy,
                            double r_out,
                            double r_in,
                            std::uint8_t b,
                            std::uint8_t g,
                            std::uint8_t r) {
    const int x0 = std::max(0, static_cast<int>(std::floor(cx - r_out - 1.0)));
    const int x1 = std::min(img.width() - 1, static_cast<int>(std::ceil(cx + r_out + 1.0)));
    const int y0 = std::max(0, static_cast<int>(std::floor(cy - r_out - 1.0)));
    const int y1 = std::min(img.height() - 1, static_cast<int>(std::ceil(cy + r_out + 1.0)));
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            const double d = std::hypot(static_cast<double>(x) - cx, static_cast<double>(y) - cy);
            if (d <= r_out && d >= r_in) {
                img.set_bgr(x, y, b, g, r);
            }
        }
    }
}

void stamp_incoming_call_popup(petit::Image& img) {
    const double mid_y = 160.0;
    const double gcx = 1280.0 - 76.0;
    const double rcx = gcx - 58.0;
    img.fill_rect_bgr({static_cast<int>(std::lround(rcx - 240.0)), static_cast<int>(std::lround(mid_y - 40.0)), 350, 80},
                      235, 244, 248);
    draw_hollow_circle_bgr(img, rcx, mid_y, 21.0, 11.0, 65, 70, 238);
    draw_hollow_circle_bgr(img, gcx, mid_y, 21.0, 11.0, 65, 200, 110);
}

void stamp_centered_kickout_modal(petit::Image& img) {
    // 全黑底 + 居中白框（触发 8s 无条件 OCR 兜底及视觉弹窗门控）
    img.fill_bgr(8, 8, 10);
    img.fill_rect_bgr({380, 210, 520, 260}, 235, 238, 242);
    img.fill_rect_bgr({380, 210, 520, 52}, 42, 46, 52);
    img.fill_rect_bgr({675, 420, 160, 42}, 52, 58, 66);
    img.set_bgr(0, 0, 0, 0, 1);
}

} // namespace

// 用例 1：前 5 帧纯净海面 + 第 6 帧低置信闪斑（复检消失）-> 0 抛竿且不耗 max_loop_steps；
// 第 8+ 帧稳定 2 帧鱼影确认后才瞄准抛竿并成功上鱼，全程 left_stick_touches == 0。
PETIT_TEST(FixedFishingWaitOnlyCastsWhenConfirmedFishShadowAppears) {
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;
    petit::Image dummy_tpl(16, 16, 3);
    dummy_tpl.fill_bgr(245, 245, 245);
    vision.bobber.set_templates(dummy_tpl, dummy_tpl);

    auto fish_eng = std::make_shared<ScriptedFishEngine>();
    int wait_frame_idx = 0;
    enum class Phase { WaitFish, Aiming, WaitBite, Reeling, CaughtIdle };
    Phase phase = Phase::WaitFish;
    int casts_before_stable_fish = -1;
    int wait_bite_ticks = 0;
    int reel_ticks = 0;

    fish_eng->provider = [&](int) -> std::vector<MockFishSpec> {
        if (phase != Phase::WaitFish && phase != Phase::Aiming) return {};
        // 前 5 帧空海面；第 6 帧单帧低置信闪斑；第 7 帧复检消失；第 8+ 帧稳定鱼影持续出现
        if (wait_frame_idx <= 5) return {};
        if (wait_frame_idx == 6) return {MockFishSpec{640.0, 255.0, 48.0, 26.0, 0.45, 0}};
        if (wait_frame_idx == 7) return {};
        return {MockFishSpec{640.0, 255.0, 62.0, 34.0, 0.88, 0}};
    };
    petit::FishDetector fish_det(fish_eng);

    ScopedBobberHook bobber_hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                     std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        phase = Phase::Aiming;
        petit::BobberHit hit{};
        hit.state = petit::BobberState::Hit;
        hit.center = {640, 255};
        hit.score = 0.94;
        hit.ai_used = true;
        hit.ai_label = petit::ReticleClass::Solid;
        hit.ai_confidence = 0.95;
        return hit;
    });

    FixedLambdaFrames frames([&](int) -> petit::Image {
        if (phase == Phase::WaitFish) {
            ++wait_frame_idx;
            if (wait_frame_idx == 8) {
                casts_before_stable_fish = touch_be.cast_downs;
            }
            return make_ocean_frame(true);
        }
        if (phase == Phase::Aiming) {
            if (!touch_be.pressed[0]) {
                phase = Phase::WaitBite;
                return make_ocean_frame(false);
            }
            return make_ocean_frame(true);
        }
        if (phase == Phase::WaitBite) {
            ++wait_bite_ticks;
            if (touch_be.pressed[0]) {
                phase = Phase::Reeling;
            } else {
                petit::Image img = make_ocean_frame(false);
                draw_cast_button_backdrop(img, mapper);
                if (wait_bite_ticks >= 2) {
                    draw_bite_ring(img, mapper);
                }
                return img;
            }
        }
        if (phase == Phase::Reeling) {
            ++reel_ticks;
            if (reel_ticks == 1) {
                return make_ocean_frame(false);
            }
            if (reel_ticks <= 3) {
                petit::Image img = make_ocean_frame(false);
                draw_catch_toast_visual(img, mapper);
                return img;
            }
            phase = Phase::CaughtIdle;
        }
        petit::Image done = make_ocean_frame(true);
        draw_catch_toast_visual(done, mapper);
        return done;
    });

    FixedLambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) {
        std::vector<petit::OcrHit> hits;
        if (phase == Phase::CaughtIdle && roi.x < 500) {
            hits.push_back({"获得 海鲈鱼 x1", roi, 0.98});
        }
        return hits;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;
    ctx.fish_detector = &fish_det;

    petit::FixedFishingConfig cfg = petit::FixedFishingConfig::from_json(
        R"({"max_casts":1,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":false,"use_onnx":true})");
    cfg.idle_confirm_min_s = 0.0;
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(casts_before_stable_fish, 0);
    EXPECT_EQ(res.reason, petit::FishingStopReason::CompletedMaxCasts);
    EXPECT_EQ(res.casts_attempted, 1);
    EXPECT_EQ(res.total_catches, 1);
    EXPECT_EQ(touch_be.left_stick_touches, 0);
    EXPECT_FALSE(touch_be.any_pressed());
}

// 用例 2：strict_hit=true 超时走 cancel_cast，绝不盲抛、绝不出现「瞄准超时直接落竿」。
PETIT_TEST(FixedFishingStrictHitTimeoutCancelsNeverBlindCasts) {
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;
    petit::Image dummy_tpl(16, 16, 3);
    dummy_tpl.fill_bgr(245, 245, 245);
    vision.bobber.set_templates(dummy_tpl, dummy_tpl);

    auto fish_eng = std::make_shared<ScriptedFishEngine>();
    fish_eng->provider = [](int) -> std::vector<MockFishSpec> {
        return {MockFishSpec{640.0, 260.0, 62.0, 34.0, 0.89, 0}};
    };
    petit::FishDetector fish_det(fish_eng);

    ScopedBobberHook bobber_hook([](const petit::ImageView&, const petit::CoordMapper&,
                                    std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        petit::BobberHit miss{};
        miss.state = petit::BobberState::Miss;
        miss.center = {640, 260};
        miss.score = 0.80;
        return miss;
    });

    FixedLambdaFrames frames([](int) { return make_ocean_frame(true); });
    FixedLambdaOcr ocr(nullptr);

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;
    ctx.fish_detector = &fish_det;
    ctx.log = [&](std::string_view l) { logs.emplace_back(l); };

    petit::FixedFishingConfig cfg = petit::FixedFishingConfig::from_json(
        R"({"max_casts":1,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":false,"use_onnx":true})");
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(res.casts_attempted, 0);
    EXPECT_EQ(res.total_catches, 0);
    EXPECT_TRUE(res.cancelled_casts >= 0);
    EXPECT_TRUE(res.reason != petit::FishingStopReason::CompletedMaxCasts);
    EXPECT_TRUE(touch_be.cast_downs >= 1);
    EXPECT_EQ(touch_be.left_stick_touches, 0);
    EXPECT_FALSE(touch_be.any_pressed());

    bool saw_timeout_blind_cast_log = false;
    for (const auto& l : logs) {
        if (l.find("瞄准超时直接落竿") != std::string::npos) {
            saw_timeout_blind_cast_log = true;
        }
    }
    EXPECT_FALSE(saw_timeout_blind_cast_log);
}

// 用例 3：缺失 fish_det.onnx 时明确发出 WARN 告警且拒绝无鱼盲抛，外部停止立即清洁退出。
PETIT_TEST(FixedFishingMissingFishModelWarnsAndRefusesBlindCast) {
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;

    bool stop_requested = false;
    int frame_cnt = 0;
    FixedLambdaFrames frames([&](int) {
        ++frame_cnt;
        if (frame_cnt >= 10) {
            stop_requested = true;
        }
        return make_ocean_frame(true);
    });
    FixedLambdaOcr ocr(nullptr);

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;
    ctx.coastal_ai = nullptr;
    ctx.fish_detector = nullptr;
    ctx.is_stopping = [&]() { return stop_requested; };
    ctx.log = [&](std::string_view l) { logs.emplace_back(l); };

    const auto cfg = petit::FixedFishingConfig::from_json(
        R"({"max_casts":5,"use_onnx":true,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":false})");
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(res.reason, petit::FishingStopReason::Stopped);
    EXPECT_EQ(res.casts_attempted, 0);
    EXPECT_EQ(touch_be.cast_downs, 0);
    EXPECT_EQ(touch_be.left_stick_touches, 0);

    bool saw_missing_model_warn = false;
    for (const auto& l : logs) {
        if (l.find("[warn]") != std::string::npos && l.find("fish_det.onnx") != std::string::npos) {
            saw_missing_model_warn = true;
        }
    }
    EXPECT_TRUE(saw_missing_model_warn);
}

// 用例 4：四水域统一路由（Ocean / BazaarCanal / InlandRiver）+ gold_priority 质量优先与可抛扇区偏好。
PETIT_TEST(FixedFishingFourWaterEnvironmentsUnifiedRouting) {
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx{};
    ctx.mapper = &mapper;

    // 4a. Ocean 分类
    {
        const petit::Image ocean = make_ocean_frame(true);
        const auto det = petit::detect_fixed_spot_scene_and_fish(ctx, ocean.view(), /*use_onnx=*/false, "all");
        EXPECT_EQ(det.scene.kind, petit::FixedWaterKind::Ocean);
        EXPECT_TRUE(det.scene.water_ratio >= 0.15);
    }

    // 4b. BazaarCanal 分类 + gold_priority 与 golden 过滤
    {
        const petit::Image canal = make_bazaar_canal_frame(true, /*with_normal_fish=*/true, /*with_gold_fish=*/true);
        const auto det_gp =
            petit::detect_fixed_spot_scene_and_fish(ctx, canal.view(), /*use_onnx=*/false, "gold_priority");
        EXPECT_EQ(det_gp.scene.kind, petit::FixedWaterKind::BazaarCanal);
        EXPECT_TRUE(det_gp.scene.water_ratio >= 0.25);
        EXPECT_TRUE(!det_gp.shadows.empty());
        EXPECT_TRUE(det_gp.shadows.front().is_gold);

        const auto det_only_gold =
            petit::detect_fixed_spot_scene_and_fish(ctx, canal.view(), /*use_onnx=*/false, "golden");
        EXPECT_TRUE(!det_only_gold.shadows.empty());
        for (const auto& f : det_only_gold.shadows) {
            EXPECT_TRUE(f.is_gold);
        }
    }

    // 4c. InlandRiver 分类 + 纯视觉金鱼检出
    {
        const petit::Image river = make_inland_river_frame(true, /*with_gold_fish=*/true);
        const auto det_river = petit::detect_fixed_spot_scene_and_fish(ctx, river.view(), /*use_onnx=*/false, "all");
        EXPECT_EQ(det_river.scene.kind, petit::FixedWaterKind::InlandRiverOrPond);
        EXPECT_TRUE(det_river.scene.water_ratio >= 0.20);
        EXPECT_TRUE(!det_river.shadows.empty());
    }

    // 4d. select_fixed_spot_target_fish：gold_priority 强制选金鱼；同品质优先正前可抛扇区鱼影
    {
        petit::FishShadowTracker tracker;
        petit::FishShadow normal_near{};
        normal_near.cx = 640;
        normal_near.cy = 200;
        normal_near.box = {610, 185, 60, 30};
        normal_near.area_px_720 = 1800;
        normal_near.score = 0.90;
        normal_near.is_gold = false;
        normal_near.quality = petit::FishQuality::Medium;

        petit::FishShadow gold_side{};
        gold_side.cx = 860;
        gold_side.cy = 240;
        gold_side.box = {830, 225, 60, 30};
        gold_side.area_px_720 = 1800;
        gold_side.score = 0.85;
        gold_side.is_gold = true;
        gold_side.quality = petit::FishQuality::Golden;

        (void)tracker.update(10.0, {normal_near, gold_side}, 1.0);
        (void)tracker.update(10.15, {normal_near, gold_side}, 1.0);
        const auto best_gp = petit::select_fixed_spot_target_fish(
            tracker, {640, 410}, "gold_priority", 1.0, /*require_confirmed=*/true, false);
        EXPECT_TRUE(best_gp.has_value());
        EXPECT_TRUE(best_gp->latest.is_gold);

        petit::FishShadowTracker tracker2;
        petit::FishShadow far_corner{};
        far_corner.cx = 1090;
        far_corner.cy = 120;
        far_corner.box = {1060, 105, 60, 30};
        far_corner.area_px_720 = 1800;
        far_corner.score = 0.90;
        far_corner.quality = petit::FishQuality::Medium;

        petit::FishShadow front_sector{};
        front_sector.cx = 640;
        front_sector.cy = 180; // d = 230 ∈ [173, 510], bearing = 0°
        front_sector.box = {610, 165, 60, 30};
        front_sector.area_px_720 = 1800;
        front_sector.score = 0.86;
        front_sector.quality = petit::FishQuality::Medium;

        (void)tracker2.update(20.0, {far_corner, front_sector}, 1.0);
        (void)tracker2.update(20.15, {far_corner, front_sector}, 1.0);
        const auto best_sec = petit::select_fixed_spot_target_fish(
            tracker2, {640, 410}, "all", 1.0, /*require_confirmed=*/true, false);
        EXPECT_TRUE(best_sec.has_value());
        EXPECT_EQ(best_sec->latest.cx, 640);
    }
}

// 用例 5：无鱼等待循环响应 1.5s 来电挂断 + 8s 顶号无条件 OCR 兜底熔断（零盲点弹窗、零触控泄漏）。
PETIT_TEST(FixedFishingWaitLoopHandlesKickoutAndIncomingCall) {
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;

    bool stop_requested = false;
    bool kickout_visible = false;
    int frame_idx = 0;

    FixedLambdaFrames frames([&](int) -> petit::Image {
        ++frame_idx;
        if (frame_idx == 2) {
            petit::Image img = make_ocean_frame(true);
            stamp_incoming_call_popup(img);
            return img;
        }
        if (frame_idx >= 4) {
            kickout_visible = true;
            // 推进时钟至 8.5s 覆盖无条件 OCR 兜底窗（同时居中弹窗本身也有视觉特征）
            if (clock.now_s() < 109.0) {
                clock.t = 109.0;
            }
            petit::Image img(1280, 720, 3);
            stamp_centered_kickout_modal(img);
            return img;
        }
        return make_ocean_frame(true);
    });

    FixedLambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) {
        std::vector<petit::OcrHit> hits;
        if (kickout_visible && roi.y >= 90) {
            hits.push_back({"您的账号已在其他设备登录，请重新输入验证码", {400, 300, 480, 40}, 0.99});
            hits.push_back({"重新连接", {700, 430, 120, 36}, 0.99});
        }
        return hits;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;
    ctx.request_task_stop = [&]() { stop_requested = true; };
    ctx.is_stopping = [&]() { return stop_requested; };

    const auto cfg = petit::FixedFishingConfig::from_json(
        R"({"max_casts":5,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":false,"use_onnx":false})");
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(res.reason, petit::FishingStopReason::NetworkFatal);
    EXPECT_EQ(res.error_code, std::string("MANUAL_LOGIN_REQUIRED"));
    EXPECT_EQ(res.casts_attempted, 0);
    EXPECT_EQ(touch_be.cast_downs, 0);
    EXPECT_EQ(touch_be.left_stick_touches, 0);
    EXPECT_FALSE(touch_be.any_pressed());

    // 仅允许第 2 帧挂断右上角来电红钮，严禁点击居中顶号弹窗区域。
    int hangup_clicks = 0;
    int modal_clicks = 0;
    for (const auto& c : touch_be.clicks) {
        if (c.x >= 1080 && c.y <= 220) {
            ++hangup_clicks;
        } else if (c.x >= 360 && c.x <= 920 && c.y >= 200 && c.y <= 500) {
            ++modal_clicks;
        }
    }
    EXPECT_TRUE(hangup_clicks >= 1);
    EXPECT_EQ(modal_clicks, 0);
}

// 用例 6：钓后纯镜头水面回正闭环（6a 偏航+俯仰有界回正与 UI 净空；6b 纯陆地无水 <=5 步防空转；6c 静态帧早停）。
PETIT_TEST(FixedFishingPostCatchRecenterWaterYawAndPitchSignedAndBounded) {
    petit::CoordMapper mapper(1280, 720);

    // 6a：可编程相机仿真（+dx 水左移，+dy 压向俯视水上移）
    {
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        double water_cx = 640.0;
        double water_cy = 240.0;
        const double water_w = 480.0;
        const double water_h = 210.0;

        touch_be.on_camera_drag_complete = [&](int dx, int dy) {
            water_cx -= static_cast<double>(dx) * 0.90;
            water_cy -= static_cast<double>(dy) * 0.90;
        };

        FixedLambdaFrames frames([&](int) {
            const int x0 = static_cast<int>(std::lround(water_cx - water_w * 0.5));
            const int y0 = static_cast<int>(std::lround(water_cy - water_h * 0.5));
            return make_ocean_frame(true, x0, y0, static_cast<int>(water_w), static_cast<int>(water_h));
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        // 首帧建立居中锚点
        const petit::Image anchor_img = make_ocean_frame(true, 400, 135, 480, 210);
        const auto anchor_sc = petit::detect_fixed_spot_scene_only(ctx, anchor_img.view(), false);
        petit::FixedWaterAnchor anchor = petit::build_fixed_water_anchor(anchor_sc);
        EXPECT_TRUE(anchor.initialized);

        // 模拟钓后镜头偏移导致水面滑向右下 (cx_norm ≈ 0.72, cy_norm ≈ 0.52)
        water_cx = 922.0;
        water_cy = 374.0;

        const auto rc = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.075);
        EXPECT_TRUE(rc.attempted);
        EXPECT_TRUE(rc.aligned);
        EXPECT_TRUE(rc.steps_taken >= 1 && rc.steps_taken <= 4);
        EXPECT_TRUE(rc.final_cx_norm >= 0.42 && rc.final_cx_norm <= 0.58);
        EXPECT_TRUE(rc.final_cy_norm >= 0.25 && rc.final_cy_norm <= 0.43);
        EXPECT_EQ(touch_be.left_stick_touches, 0);
        EXPECT_FALSE(touch_be.any_pressed());

        EXPECT_TRUE(!touch_be.camera_drags.empty());
        bool saw_pos_dx = false;
        bool saw_pos_dy = false;
        for (const auto& seg : touch_be.camera_drags) {
            const int ddx = seg.x1 - seg.x0;
            const int ddy = seg.y1 - seg.y0;
            if (ddx > 0) saw_pos_dx = true;
            if (ddy > 0) saw_pos_dy = true;
            EXPECT_TRUE(std::abs(ddx) <= 162);
            EXPECT_TRUE(std::abs(ddy) <= 97);
        }
        EXPECT_TRUE(saw_pos_dx);
        EXPECT_TRUE(saw_pos_dy);
        for (const auto& pt : touch_be.all_camera_points) {
            // 严守 [500..820] x [195..385] @ 720p 净空区（允许 ±2px 整数舍入），完全避开交互钮(y>=388)与左下摇杆。
            EXPECT_TRUE(pt.x >= 498 && pt.x <= 822);
            EXPECT_TRUE(pt.y >= 193 && pt.y <= 387);
        }
    }

    // 6b：全陆地无水面防空转上限（总探寻步数 <= 5，保留 WARN 日志并归位）
    {
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        FixedLambdaFrames frames([](int) {
            petit::Image land(1280, 720, 3);
            land.fill_bgr(140, 185, 215);
            return land;
        });

        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view l) { logs.emplace_back(l); };

        petit::FixedWaterAnchor anchor{};
        anchor.initialized = true;
        anchor.anchor_kind = petit::FixedWaterKind::Ocean;
        anchor.water_ratio = 0.25;

        const auto rc = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.075);
        EXPECT_TRUE(rc.water_lost);
        EXPECT_FALSE(rc.aligned);
        EXPECT_TRUE(rc.steps_taken <= 5);
        EXPECT_EQ(touch_be.left_stick_touches, 0);
        EXPECT_FALSE(touch_be.any_pressed());

        int net_dx = 0;
        int net_dy = 0;
        for (const auto& seg : touch_be.camera_drags) {
            net_dx += (seg.x1 - seg.x0);
            net_dy += (seg.y1 - seg.y0);
        }
        EXPECT_NEAR(net_dx, 0, 2);
        EXPECT_NEAR(net_dy, 0, 2);

        bool saw_warn = false;
        for (const auto& l : logs) {
            if (l.find("[warn]") != std::string::npos && l.find("未在视野周边检测到足够水面") != std::string::npos) {
                saw_warn = true;
            }
        }
        EXPECT_TRUE(saw_warn);
    }

    // 6c：静态合成帧无响应早停（1~2 步内检测无变化立即早停）
    {
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        const petit::Image static_offcenter = make_ocean_frame(true, 680, 270, 480, 210);
        FixedLambdaFrames frames([&](int) { return static_offcenter.clone(); });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::FixedWaterAnchor anchor{};
        anchor.initialized = true;
        anchor.anchor_kind = petit::FixedWaterKind::Ocean;
        anchor.water_ratio = 0.20;
        anchor.target_cx_norm = 0.50;
        anchor.target_cy_norm = 0.34;

        const auto rc = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.075);
        EXPECT_TRUE(rc.stopped_early_static);
        EXPECT_TRUE(rc.steps_taken >= 1 && rc.steps_taken <= 2);
        EXPECT_EQ(touch_be.left_stick_touches, 0);
        EXPECT_FALSE(touch_be.any_pressed());
    }
}

// 用例 7：默认抛竿策略严格为 v034_classic；Clamped 重瞄仅用纯右侧 drag_camera，全程 0 左摇杆位移。
PETIT_TEST(FixedFishingCastStrategyStaysV034ClassicAndZeroLeftStickInClampedRetry) {
    // 配置契约校验
    const auto def_cfg = petit::FixedFishingConfig::from_json("{}");
    EXPECT_EQ(def_cfg.cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_TRUE(def_cfg.auto_aim);
    EXPECT_TRUE(def_cfg.require_fish_shadow);
    EXPECT_TRUE(def_cfg.recenter_water_after_catch);

    const auto off_cfg = petit::FixedFishingConfig::from_json(R"({"auto_aim":false})");
    EXPECT_EQ(off_cfg.cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_FALSE(off_cfg.auto_aim);
    EXPECT_FALSE(off_cfg.require_fish_shadow);
    EXPECT_FALSE(off_cfg.recenter_water_after_catch);

    // Clamped 纯镜头微偏重瞄端到端验证
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;
    petit::Image dummy_tpl(16, 16, 3);
    dummy_tpl.fill_bgr(245, 245, 245);
    vision.bobber.set_templates(dummy_tpl, dummy_tpl);

    double fish_x = 980.0;
    const double fish_y = 260.0;
    touch_be.on_camera_drag_complete = [&](int dx, int) {
        fish_x -= static_cast<double>(dx) * 1.1;
    };

    auto fish_eng = std::make_shared<ScriptedFishEngine>();
    fish_eng->provider = [&](int) -> std::vector<MockFishSpec> {
        return {MockFishSpec{fish_x, fish_y, 62.0, 34.0, 0.90, 0}};
    };
    petit::FishDetector fish_det(fish_eng);

    enum class Stage { AimAndCast, WaitBite, Reeling, CaughtIdle };
    Stage stage = Stage::AimAndCast;
    int wait_bite_ticks = 0;
    int reel_ticks = 0;

    ScopedBobberHook bobber_hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                     std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        petit::BobberHit bh{};
        if (touch_be.camera_drags.empty()) {
            // 首轮瞄准保持浮标远在左侧并停滞，稳定触发 edge_clamp_streak >= 2 -> AimCastStatus::Clamped
            bh.state = petit::BobberState::Miss;
            bh.center = {220, 260};
            bh.score = 0.85;
            return bh;
        }
        // 经纯镜头微偏重瞄后直接命中鱼影
        bh.state = petit::BobberState::Hit;
        bh.center = {static_cast<int>(std::lround(fish_x)), static_cast<int>(std::lround(fish_y))};
        bh.score = 0.95;
        bh.ai_used = true;
        bh.ai_label = petit::ReticleClass::Solid;
        bh.ai_confidence = 0.96;
        return bh;
    });

    FixedLambdaFrames frames([&](int) -> petit::Image {
        if (stage == Stage::AimAndCast) {
            if (!touch_be.camera_drags.empty() && !touch_be.pressed[0] && touch_be.cast_downs >= 2) {
                stage = Stage::WaitBite;
                return make_ocean_frame(false);
            }
            return make_ocean_frame(true);
        }
        if (stage == Stage::WaitBite) {
            ++wait_bite_ticks;
            if (touch_be.pressed[0]) {
                stage = Stage::Reeling;
            } else {
                petit::Image img = make_ocean_frame(false);
                draw_cast_button_backdrop(img, mapper);
                if (wait_bite_ticks >= 2) {
                    draw_bite_ring(img, mapper);
                }
                return img;
            }
        }
        if (stage == Stage::Reeling) {
            ++reel_ticks;
            if (reel_ticks == 1) {
                return make_ocean_frame(false);
            }
            if (reel_ticks <= 3) {
                petit::Image img = make_ocean_frame(false);
                draw_catch_toast_visual(img, mapper);
                return img;
            }
            stage = Stage::CaughtIdle;
        }
        petit::Image done = make_ocean_frame(true);
        draw_catch_toast_visual(done, mapper);
        return done;
    });

    FixedLambdaOcr ocr([&](const petit::ImageView&, const petit::Rect& roi) {
        std::vector<petit::OcrHit> hits;
        if (stage == Stage::CaughtIdle && roi.x < 500) {
            hits.push_back({"获得 金枪鱼 x1", roi, 0.98});
        }
        return hits;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;
    ctx.fish_detector = &fish_det;

    petit::FixedFishingConfig cfg = petit::FixedFishingConfig::from_json(
        R"({"max_casts":1,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":true,"use_onnx":true})");
    cfg.idle_confirm_min_s = 0.0;
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(res.reason, petit::FishingStopReason::CompletedMaxCasts);
    EXPECT_EQ(res.casts_attempted, 1);
    EXPECT_EQ(res.total_catches, 1);
    EXPECT_TRUE(!touch_be.camera_drags.empty());
    EXPECT_EQ(touch_be.left_stick_touches, 0);
    EXPECT_FALSE(touch_be.any_pressed());
}

PETIT_TEST(fixed_fishing_b2_non_strict_down_reject_no_second_blind_cast) {
    struct DownRejectOnceTouch final : public petit::ITouchBackend {
        int cast_downs = 0;
        int cast_ups = 0;
        bool* stop_flag = nullptr;
        bool touch_down(int, int, int, int) override {
            ++cast_downs;
            if (stop_flag != nullptr) {
                *stop_flag = true;
            }
            return false;
        }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override {
            ++cast_ups;
            return true;
        }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    bool stop_now = false;
    DownRejectOnceTouch touch_be;
    touch_be.stop_flag = &stop_now;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;
    petit::Image dummy_tpl(16, 16, 3);
    dummy_tpl.fill_bgr(245, 245, 245);
    vision.bobber.set_templates(dummy_tpl, dummy_tpl);

    auto fish_eng = std::make_shared<ScriptedFishEngine>();
    fish_eng->provider = [&](int) -> std::vector<MockFishSpec> {
        return {MockFishSpec{760.0, 290.0, 62.0, 34.0, 0.90, 0}};
    };
    petit::FishDetector fish_det(fish_eng);

    FixedLambdaFrames frames([&](int) -> petit::Image {
        return make_ocean_frame(true);
    });
    FixedLambdaOcr ocr([](const petit::ImageView&, const petit::Rect&) {
        return std::vector<petit::OcrHit>{};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.food = &food;
    ctx.dialogue = &dialogue;
    ctx.hud_probe = &hud;
    ctx.vision = &vision;
    ctx.fish_detector = &fish_det;
    ctx.is_stopping = [&]() { return stop_now; };

    // 非严格模式（auto_aim=true, require_fish_shadow=false）：首按 down 被拒后绝不得落入二次盲抛
    petit::FixedFishingConfig cfg = petit::FixedFishingConfig::from_json(
        R"({"max_casts":1,"auto_aim":true,"require_fish_shadow":false,"recenter_water_after_catch":false,"use_onnx":false})");
    cfg.idle_confirm_min_s = 0.0;
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(res.reason, petit::FishingStopReason::Stopped);
    EXPECT_EQ(touch_be.cast_downs, 1);
    EXPECT_EQ(touch_be.cast_ups, 0);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
