#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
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
#include "petit/fixed_fishing_helper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/perception/onnx/fish_fusion.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../src/tasks/fishing/aim/aim_session.hpp"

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
    int left_stick_downs = 0;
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
            ++left_stick_downs;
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
    // 模拟手游右下角半透明暗灰按键底盘与周边。
    const petit::Point c = mapper.cast_stick_center();
    const double s = mapper.scale();
    const int rad = static_cast<int>(std::ceil(115.0 * s));
    img.fill_rect_bgr(petit::Rect{c.x - rad, c.y - rad, rad * 2, rad * 2}.clamped(img.width(), img.height()),
                      75, 72, 65);
}

petit::Image make_fixed_bite_icon_tpl() {
    petit::Image tpl(26, 34, 3);
    tpl.fill_bgr(50, 169, 218);
    for (int y = 0; y < 34; ++y) {
        for (int x = 0; x < 26; ++x) {
            const double d = std::hypot(static_cast<double>(x - 13), static_cast<double>(y - 14));
            if (d <= 9.5) tpl.set_bgr(x, y, 104, 213, 243);
        }
    }
    tpl.fill_rect_bgr({14, 7, 3, 12}, 59, 88, 109);
    tpl.fill_rect_bgr({9, 17, 7, 3}, 59, 88, 109);
    tpl.fill_rect_bgr({8, 13, 3, 6}, 59, 88, 109);
    tpl.fill_rect_bgr({12, 6, 6, 4}, 59, 88, 109);
    tpl.set_bgr(15, 8, 104, 213, 243);
    return tpl;
}

void draw_bite_icon(petit::Image& img, const petit::CoordMapper& mapper) {
    draw_cast_button_backdrop(img, mapper);
    const petit::Image tpl = make_fixed_bite_icon_tpl();
    const int ox = 560;
    const int oy = 250;
    for (int y = 0; y < tpl.height(); ++y) {
        for (int x = 0; x < tpl.width(); ++x) {
            const std::uint8_t* p = tpl.ptr(x, y);
            img.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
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
    EXPECT_TRUE(bite.set_template(make_fixed_bite_icon_tpl()));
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
                    draw_bite_icon(img, mapper);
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
        if (l.rfind("@@PETIT:WARN@@ ", 0) == 0 && l.find("fish_det.onnx") != std::string::npos) {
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

    // 6b：全陆地无水面防空转上限（分级扇区覆盖 ±340px≈±73°，总探寻步数有界 <= 16，保留 WARN 日志并归位）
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
        EXPECT_TRUE(rc.steps_taken >= 6 && rc.steps_taken <= 16);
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
            if (l.rfind("@@PETIT:WARN@@ ", 0) == 0 && l.find("未在视野周边检测到足够水面") != std::string::npos) {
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

// 用例 7：默认抛竿策略为 v040_adaptive；Clamped 重瞄仅用纯右侧 drag_camera，全程 0 左摇杆位移。
PETIT_TEST(FixedFishingCastStrategyDefaultsV040AdaptiveAndZeroLeftStickInClampedRetry) {
    // 配置契约校验
    const auto def_cfg = petit::FixedFishingConfig::from_json("{}");
    EXPECT_EQ(def_cfg.cast_strategy, petit::CastStrategy::V040Adaptive);
    EXPECT_TRUE(def_cfg.auto_aim);
    EXPECT_TRUE(def_cfg.require_fish_shadow);
    EXPECT_TRUE(def_cfg.recenter_water_after_catch);
    EXPECT_NEAR(def_cfg.recenter_tol_norm, 0.045, 1e-6);

    const auto off_cfg = petit::FixedFishingConfig::from_json(R"({"auto_aim":false})");
    EXPECT_EQ(off_cfg.cast_strategy, petit::CastStrategy::V040Adaptive);
    EXPECT_FALSE(off_cfg.auto_aim);
    EXPECT_FALSE(off_cfg.require_fish_shadow);
    EXPECT_FALSE(off_cfg.recenter_water_after_catch);

    // Clamped 纯镜头微偏重瞄端到端验证
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    EXPECT_TRUE(bite.set_template(make_fixed_bite_icon_tpl()));
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;
    petit::Image dummy_tpl(16, 16, 3);
    dummy_tpl.fill_bgr(245, 245, 245);
    vision.bobber.set_templates(dummy_tpl, dummy_tpl);

    double fish_x = 920.0;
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
                    draw_bite_icon(img, mapper);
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

// 回归用例 ①：5 竿连钓开启 recenter_water_after_catch，每竿注入单向偏航漂移 + 15px touchSlop 吞噬 + 1 帧抓帧滞后；
// 验证全程回正水面且不触发单步假静态早停。
PETIT_TEST(FixedFishingFiveCastDriftWithTouchSlopAndOneFrameLagRecenter) {
    petit::CoordMapper mapper(1280, 720);

    auto apply_touch_slop = [](int d) -> double {
        constexpr int kTouchSlopPx = 15;
        if (std::abs(d) <= kTouchSlopPx) return 0.0;
        return static_cast<double>(d > 0 ? (d - kTouchSlopPx) : (d + kTouchSlopPx)) * 0.90;
    };

    // Part A：直接验证单次 recenter 在 15px touchSlop + 1 帧抓帧滞后下不误触发单步假静态早停。
    {
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        double cam_cx = 790.0;
        double cam_cy = 240.0;
        double buffered_cx = cam_cx;
        double buffered_cy = cam_cy;

        touch_be.on_camera_drag_complete = [&](int dx, int dy) {
            cam_cx -= apply_touch_slop(dx);
            cam_cy -= apply_touch_slop(dy);
        };

        FixedLambdaFrames frames([&](int) {
            const double render_cx = buffered_cx;
            const double render_cy = buffered_cy;
            buffered_cx = cam_cx;
            buffered_cy = cam_cy;
            const int x0 = static_cast<int>(std::lround(render_cx - 240.0));
            const int y0 = static_cast<int>(std::lround(render_cy - 105.0));
            return make_ocean_frame(true, x0, y0, 480, 210);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const petit::Image anchor_img = make_ocean_frame(true, 400, 135, 480, 210);
        const auto anchor_sc = petit::detect_fixed_spot_scene_only(ctx, anchor_img.view(), false);
        petit::FixedWaterAnchor anchor = petit::build_fixed_water_anchor(anchor_sc);
        EXPECT_TRUE(anchor.initialized);

        const auto rc = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.045);
        EXPECT_TRUE(rc.attempted);
        EXPECT_TRUE(rc.aligned);
        EXPECT_FALSE(rc.stopped_early_static);
        EXPECT_FALSE(rc.water_lost);
        EXPECT_TRUE(std::abs(cam_cx - 640.0) <= 65.0);
        EXPECT_FALSE(touch_be.any_pressed());
        for (const auto& seg : touch_be.camera_drags) {
            const int ddx = seg.x1 - seg.x0;
            if (ddx != 0) {
                EXPECT_TRUE(std::abs(ddx) >= 26);
            }
        }
    }

    // Part B：5 竿端到端连钓，每竿上鱼注入 +140px 单向偏航漂移 + 15px touchSlop + 1 帧抓帧滞后。
    {
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        EXPECT_TRUE(bite.set_template(make_fixed_bite_icon_tpl()));
        petit::FoodVision food;
        petit::DialogueDetector dialogue;
        FixedTagHud hud;
        petit::VisionBundle vision;
        petit::Image dummy_tpl(16, 16, 3);
        dummy_tpl.fill_bgr(245, 245, 245);
        vision.bobber.set_templates(dummy_tpl, dummy_tpl);

        double cam_cx = 640.0;
        double cam_cy = 240.0;
        double buffered_cx = cam_cx;
        double buffered_cy = cam_cy;
        double last_rendered_cx = cam_cx;

        touch_be.on_camera_drag_complete = [&](int dx, int dy) {
            cam_cx -= apply_touch_slop(dx);
            cam_cy -= apply_touch_slop(dy);
        };

        enum class Phase { WaitFish, Aiming, WaitBite, Reeling, CaughtIdle };
        Phase phase = Phase::WaitFish;
        int wait_bite_ticks = 0;
        int reel_ticks = 0;
        int drift_injections = 0;
        std::vector<double> post_recenter_cam_cx;

        auto fish_eng = std::make_shared<ScriptedFishEngine>();
        fish_eng->provider = [&](int) -> std::vector<MockFishSpec> {
            if (phase == Phase::CaughtIdle) {
                post_recenter_cam_cx.push_back(cam_cx);
                phase = Phase::WaitFish;
            }
            if (phase != Phase::WaitFish && phase != Phase::Aiming) {
                return {};
            }
            return {MockFishSpec{last_rendered_cx, 250.0, 62.0, 34.0, 0.90, 0}};
        };
        petit::FishDetector fish_det(fish_eng);

        ScopedBobberHook bobber_hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                         std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            phase = Phase::Aiming;
            petit::BobberHit hit{};
            hit.state = petit::BobberState::Hit;
            hit.center = {static_cast<int>(std::lround(last_rendered_cx)), 250};
            hit.score = 0.95;
            hit.ai_used = true;
            hit.ai_label = petit::ReticleClass::Solid;
            hit.ai_confidence = 0.96;
            return hit;
        });

        auto render_ocean = [&](bool idle_tag) -> petit::Image {
            const double rx = buffered_cx;
            const double ry = buffered_cy;
            buffered_cx = cam_cx;
            buffered_cy = cam_cy;
            last_rendered_cx = rx;
            const int x0 = static_cast<int>(std::lround(rx - 240.0));
            const int y0 = static_cast<int>(std::lround(ry - 105.0));
            return make_ocean_frame(idle_tag, x0, y0, 480, 210);
        };

        FixedLambdaFrames frames([&](int) -> petit::Image {
            if (phase == Phase::WaitFish) {
                return render_ocean(true);
            }
            if (phase == Phase::Aiming) {
                if (!touch_be.pressed[0]) {
                    phase = Phase::WaitBite;
                    wait_bite_ticks = 0;
                    return render_ocean(false);
                }
                return render_ocean(true);
            }
            if (phase == Phase::WaitBite) {
                ++wait_bite_ticks;
                if (touch_be.pressed[0]) {
                    phase = Phase::Reeling;
                    reel_ticks = 0;
                } else {
                    petit::Image img = render_ocean(false);
                    draw_cast_button_backdrop(img, mapper);
                    if (wait_bite_ticks >= 2) {
                        draw_bite_icon(img, mapper);
                    }
                    return img;
                }
            }
            if (phase == Phase::Reeling) {
                ++reel_ticks;
                if (reel_ticks == 1) {
                    return render_ocean(false);
                }
                if (reel_ticks <= 3) {
                    petit::Image img = render_ocean(false);
                    draw_catch_toast_visual(img, mapper);
                    return img;
                }
                // 每竿上鱼结算瞬间注入单向 +140px 偏航漂移（5 竿累计 +700px，未回正必定背身）
                cam_cx += 140.0;
                buffered_cx = cam_cx;
                ++drift_injections;
                phase = Phase::CaughtIdle;
            }
            petit::Image done = render_ocean(true);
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
            R"({"max_casts":5,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":true,"use_onnx":true})");
        cfg.idle_confirm_min_s = 0.0;
        const auto res = petit::run_fixed_fishing(ctx, cfg);

        EXPECT_EQ(res.reason, petit::FishingStopReason::CompletedMaxCasts);
        EXPECT_EQ(res.casts_attempted, 5);
        EXPECT_EQ(res.total_catches, 5);
        EXPECT_EQ(drift_injections, 5);
        EXPECT_EQ(static_cast<int>(post_recenter_cam_cx.size()), 4);
        for (double cx : post_recenter_cam_cx) {
            EXPECT_TRUE(std::abs(cx - 640.0) <= 68.0);
        }
        EXPECT_TRUE(std::abs(cam_cx - 640.0) <= 68.0);
        EXPECT_FALSE(touch_be.any_pressed());
    }
}

// 回归用例 ②：water_ratio 处于 [0.03, min_good_water) 且质心落入死区内时，
// 禁止双轴归零直接 break，必须主动正 dy 下压俯视恢复水面面积。
PETIT_TEST(FixedFishingRecenterLowWaterInDeadzonePushesPitchDown) {
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::VirtualJoystick stick(guard, mapper, clock);

    double water_w = 340.0;
    double water_h = 110.0;
    const double water_cx = 640.0; // cx_norm = 0.50（精确在死区中央）
    const double water_cy = 245.0; // cy_norm = 0.34（精确在死区中央）

    touch_be.on_camera_drag_complete = [&](int, int dy) {
        if (dy > 0) {
            water_w = std::min(760.0, water_w + static_cast<double>(dy) * 3.0);
            water_h = std::min(300.0, water_h + static_cast<double>(dy) * 1.8);
        }
    };

    FixedLambdaFrames frames([&](int) {
        const int x0 = static_cast<int>(std::lround(water_cx - water_w * 0.5));
        const int y0 = static_cast<int>(std::lround(water_cy - water_h * 0.5));
        return make_ocean_frame(true, x0, y0, static_cast<int>(std::lround(water_w)),
                                static_cast<int>(std::lround(water_h)));
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::FixedWaterAnchor anchor{};
    anchor.initialized = true;
    anchor.anchor_kind = petit::FixedWaterKind::Ocean;
    anchor.water_ratio = 0.24; // min_good_water = max(0.08, 0.24 * 0.60) = 0.144
    anchor.target_cx_norm = 0.50;
    anchor.target_cy_norm = 0.34;

    const auto rc = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.045);
    EXPECT_TRUE(rc.attempted);
    EXPECT_TRUE(rc.aligned);
    EXPECT_FALSE(rc.water_lost);
    EXPECT_TRUE(rc.steps_taken >= 1);
    EXPECT_TRUE(rc.final_water_ratio >= 0.144);
    EXPECT_EQ(touch_be.left_stick_touches, 0);
    EXPECT_FALSE(touch_be.any_pressed());

    bool saw_pitch_down = false;
    for (const auto& seg : touch_be.camera_drags) {
        const int ddy = seg.y1 - seg.y0;
        if (ddy >= 28) {
            saw_pitch_down = true;
        }
        EXPECT_TRUE(std::abs(ddy) <= 97);
    }
    EXPECT_TRUE(saw_pitch_down);
}

// 回归用例 ③：偏航约 45° 彻底丢水（water_ratio == 0），验证分级扇区有界探寻（±95/±210/±340px）找回水面、
// 交接 Step 5 回正以及方向记忆在同侧再次丢水时优先命中。
PETIT_TEST(FixedFishingRecenterLostWater45DegTieredSectorRecovers) {
    petit::CoordMapper mapper(1280, 720);
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::VirtualJoystick stick(guard, mapper, clock);

    double water_cx = 1650.0; // 水面矩形 [1410, 1890] 完全在 1280 画面外，对应 ~45° 右偏丢水
    const double water_cy = 240.0;
    const int water_w = 480;
    const int water_h = 220;

    touch_be.on_camera_drag_complete = [&](int dx, int) {
        water_cx -= static_cast<double>(dx) * 1.5;
    };

    FixedLambdaFrames frames([&](int) {
        const int x0 = static_cast<int>(std::lround(water_cx - static_cast<double>(water_w) * 0.5));
        const int y0 = static_cast<int>(std::lround(water_cy - static_cast<double>(water_h) * 0.5));
        return make_ocean_frame(true, x0, y0, water_w, water_h);
    });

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

    // 3a：右侧 45° 丢水 -> 超过旧 ±95px 范围，在 ±210px 二级扇区找回水面并回正，记忆 +1 方向。
    const auto rc_right = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.045);
    EXPECT_TRUE(rc_right.attempted);
    EXPECT_TRUE(rc_right.aligned);
    EXPECT_FALSE(rc_right.water_lost);
    EXPECT_EQ(anchor.last_recovery_dir, 1);
    EXPECT_TRUE(rc_right.final_cx_norm >= 0.44 && rc_right.final_cx_norm <= 0.56);
    EXPECT_EQ(touch_be.left_stick_touches, 0);
    EXPECT_FALSE(touch_be.any_pressed());

    // 3b：反侧（左侧 45°）丢水 -> 经对称分级扇区在 -210px 找回水面并把方向记忆翻转为 -1。
    water_cx = -370.0; // 水面矩形 [-610, -130] 完全在 0 左侧画面外
    touch_be.camera_drags.clear();
    const auto rc_left_first = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.045);
    EXPECT_TRUE(rc_left_first.aligned);
    EXPECT_FALSE(rc_left_first.water_lost);
    EXPECT_EQ(anchor.last_recovery_dir, -1);
    EXPECT_TRUE(rc_left_first.final_cx_norm >= 0.44 && rc_left_first.final_cx_norm <= 0.56);

    // 3c：再次左侧 45° 丢水 -> 方向记忆 (-1) 生效，首个水平探寻步直接向左且步数显著少于 3b。
    water_cx = -370.0;
    touch_be.camera_drags.clear();
    const auto rc_left_mem = petit::recenter_camera_on_water(ctx, stick, anchor, 0.0, /*use_onnx=*/false, 0.045);
    EXPECT_TRUE(rc_left_mem.aligned);
    EXPECT_FALSE(rc_left_mem.water_lost);
    EXPECT_TRUE(rc_left_mem.steps_taken < rc_left_first.steps_taken);

    int first_horiz_dx = 0;
    for (const auto& seg : touch_be.camera_drags) {
        const int ddx = seg.x1 - seg.x0;
        if (ddx != 0) {
            first_horiz_dx = ddx;
            break;
        }
    }
    EXPECT_TRUE(first_horiz_dx < 0);
    EXPECT_FALSE(touch_be.any_pressed());
}

// 回归用例 ④：anchor_kind == Ocean 丢水看到草地/青绿内陆景时，严格锁定海洋分割器，
// 绝不误回落到 InlandRiverOrPond 把岸边草地当水面反向拽偏。
PETIT_TEST(FixedFishingLockedOceanAnchorNeverFallsBackToInlandOnGrass) {
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx{};
    ctx.mapper = &mapper;

    const petit::Image inland_grass = make_inland_river_frame(true, /*with_gold_fish=*/false);
    petit::Image pure_grass(1280, 720, 3);
    pure_grass.fill_bgr(42, 148, 56);
    const petit::Image ocean_frame = make_ocean_frame(true);

    // 基线：未锚定（Unknown）时 inland_grass 确实会被内陆分割器识别为 InlandRiverOrPond。
    const auto unlocked =
        petit::detect_fixed_spot_scene_only(ctx, inland_grass.view(), /*use_onnx=*/false, petit::FixedWaterKind::Unknown);
    EXPECT_EQ(unlocked.kind, petit::FixedWaterKind::InlandRiverOrPond);
    EXPECT_TRUE(unlocked.water_ratio >= 0.20);

    // 锁定 Ocean 锚点后，面对草地/内陆色严格不回落 InlandRiverOrPond。
    const auto locked_only =
        petit::detect_fixed_spot_scene_only(ctx, inland_grass.view(), /*use_onnx=*/false, petit::FixedWaterKind::Ocean);
    EXPECT_TRUE(locked_only.kind != petit::FixedWaterKind::InlandRiverOrPond);
    EXPECT_TRUE(locked_only.water_ratio < 0.03);

    const auto locked_det = petit::detect_fixed_spot_scene_and_fish(
        ctx, inland_grass.view(), /*use_onnx=*/false, "all", petit::FixedWaterKind::Ocean);
    EXPECT_TRUE(locked_det.scene.kind != petit::FixedWaterKind::InlandRiverOrPond);
    EXPECT_TRUE(locked_det.scene.water_ratio < 0.03);

    const auto locked_pure_grass =
        petit::detect_fixed_spot_scene_only(ctx, pure_grass.view(), /*use_onnx=*/false, petit::FixedWaterKind::Ocean);
    EXPECT_EQ(locked_pure_grass.kind, petit::FixedWaterKind::Unknown);
    EXPECT_TRUE(locked_pure_grass.water_ratio < 0.03);

    // 反向锁定 InlandRiverOrPond 面对纯海面时同样不跨水域回落 Ocean。
    const auto locked_inland_on_ocean = petit::detect_fixed_spot_scene_only(
        ctx, ocean_frame.view(), /*use_onnx=*/false, petit::FixedWaterKind::InlandRiverOrPond);
    EXPECT_TRUE(locked_inland_on_ocean.kind != petit::FixedWaterKind::Ocean);

    // 端到端 recenter 面对草地/内陆岸边帧时应判定丢水，绝不把岸边误判为已对齐水面。
    FixedTestClock clock;
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::VirtualJoystick stick(guard, mapper, clock);
    FixedLambdaFrames frames([&](int) { return inland_grass.clone(); });
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;

    petit::FixedWaterAnchor ocean_anchor{};
    ocean_anchor.initialized = true;
    ocean_anchor.anchor_kind = petit::FixedWaterKind::Ocean;
    ocean_anchor.water_ratio = 0.22;

    const auto rc = petit::recenter_camera_on_water(ctx, stick, ocean_anchor, 0.0, /*use_onnx=*/false, 0.045);
    EXPECT_TRUE(rc.water_lost);
    EXPECT_FALSE(rc.aligned);
    EXPECT_EQ(touch_be.left_stick_touches, 0);
    EXPECT_FALSE(touch_be.any_pressed());
}

// 回归用例 ⑤：背后（dy_up <= 0）与超 ±65° 极端侧方鱼影硬拦截 +
// 上鱼/大水平回正确认对准水面后触发极短受控原地轻拨左摇杆对齐 3D 躯干（含安全门控与防空转冷却）。
PETIT_TEST(FixedFishingRejectsBehindAndSideFishAndAlignsBodyAfterCatch) {
    petit::CoordMapper mapper(1280, 720);

    // 5a：背后/超 65° 极端侧方鱼影硬拦截（即便为金鱼且处于 gold_priority 也绝不放行）。
    {
        const petit::Point player_pt{640, 410};
        petit::FishShadow behind_gold{};
        behind_gold.cx = 640;
        behind_gold.cy = 510; // dy_up = -100 < 0
        behind_gold.box = {610, 495, 60, 30};
        behind_gold.area_px_720 = 1800;
        behind_gold.score = 0.96;
        behind_gold.is_gold = true;
        behind_gold.quality = petit::FishQuality::Golden;

        petit::FishShadow extreme_right_gold{};
        extreme_right_gold.cx = 1020;
        extreme_right_gold.cy = 290; // dx=+380, dy_up=+120 -> bearing ≈ +72.5° > 65°
        extreme_right_gold.box = {990, 275, 60, 30};
        extreme_right_gold.area_px_720 = 1800;
        extreme_right_gold.score = 0.95;
        extreme_right_gold.is_gold = true;
        extreme_right_gold.quality = petit::FishQuality::Golden;

        petit::FishShadow extreme_left{};
        extreme_left.cx = 260;
        extreme_left.cy = 290; // bearing ≈ -72.5° < -65°
        extreme_left.box = {230, 275, 60, 30};
        extreme_left.area_px_720 = 1800;
        extreme_left.score = 0.92;
        extreme_left.quality = petit::FishQuality::Medium;

        petit::FishShadowTracker tracker_bad;
        (void)tracker_bad.update(10.0, {behind_gold, extreme_right_gold, extreme_left}, 1.0);
        (void)tracker_bad.update(10.15, {behind_gold, extreme_right_gold, extreme_left}, 1.0);
        EXPECT_FALSE(petit::select_fixed_spot_target_fish(
                         tracker_bad, player_pt, "gold_priority", 1.0, /*require_confirmed=*/true, false)
                         .has_value());
        EXPECT_FALSE(petit::select_fixed_spot_target_fish(
                         tracker_bad, player_pt, "all", 1.0, /*require_confirmed=*/true, false)
                         .has_value());

        petit::FishShadow front_valid{};
        front_valid.cx = 800;
        front_valid.cy = 230; // dx=+160, dy_up=+180 -> bearing ≈ +41.6° <= 65°
        front_valid.box = {770, 215, 60, 30};
        front_valid.area_px_720 = 1800;
        front_valid.score = 0.85;
        front_valid.is_gold = false;
        front_valid.quality = petit::FishQuality::Medium;

        petit::FishShadowTracker tracker_mix;
        (void)tracker_mix.update(20.0, {behind_gold, extreme_right_gold, front_valid}, 1.0);
        (void)tracker_mix.update(20.15, {behind_gold, extreme_right_gold, front_valid}, 1.0);
        const auto picked = petit::select_fixed_spot_target_fish(
            tracker_mix, player_pt, "gold_priority", 1.0, /*require_confirmed=*/true, false);
        EXPECT_TRUE(picked.has_value());
        EXPECT_EQ(picked->latest.cx, 800);
        EXPECT_EQ(picked->latest.cy, 230);
    }

    // 5b：align_fixed_spot_body_to_camera 安全门控、原地向前微拨观测与防空转单竿配额/冷却校验。
    {
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VirtualJoystick stick(guard, mapper, clock);

        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.mapper = &mapper;

        petit::FixedWaterAnchor anchor{};
        anchor.initialized = true;
        anchor.anchor_kind = petit::FixedWaterKind::Ocean;
        anchor.water_ratio = 0.22;

        petit::FixedBodyAlignState st{};

        // 丢水/未对齐时严格拒绝拨动左摇杆，防止向岸/空转落水。
        petit::FixedRecenterResult unsafe_rc{};
        unsafe_rc.attempted = true;
        unsafe_rc.aligned = false;
        unsafe_rc.water_lost = true;
        unsafe_rc.final_water_ratio = 0.01;
        const auto r_unsafe =
            petit::align_fixed_spot_body_to_camera(ctx, stick, unsafe_rc, anchor, /*trigger_reason_met=*/true, 1, st);
        EXPECT_FALSE(r_unsafe.triggered);
        EXPECT_TRUE(r_unsafe.skipped_unsafe_water);
        EXPECT_EQ(touch_be.left_stick_touches, 0);

        // 对齐正前方安全水面后允许执行一次 0.06s / 0.35 朝正上方的原地微拨。
        petit::FixedRecenterResult safe_rc{};
        safe_rc.attempted = true;
        safe_rc.aligned = true;
        safe_rc.water_lost = false;
        safe_rc.final_water_ratio = 0.20;
        const auto r_ok =
            petit::align_fixed_spot_body_to_camera(ctx, stick, safe_rc, anchor, /*trigger_reason_met=*/true, 1, st);
        EXPECT_TRUE(r_ok.triggered);
        EXPECT_NEAR(r_ok.duration_s, 0.06, 1e-6);
        EXPECT_NEAR(r_ok.magnitude, 0.35, 1e-6);
        EXPECT_TRUE(touch_be.left_stick_touches > 0);
        EXPECT_FALSE(touch_be.any_pressed());

        bool saw_forward_micro_nudge = false;
        for (const auto& ev : stick.timeline_snapshot()) {
            if (ev.contact_id == petit::VirtualJoystick::kMoveContact &&
                ev.event_kind == petit::TouchEventKind::Move) {
                const bool upward = (ev.touch_point.y < ev.stick_center.y) &&
                                    (std::abs(ev.touch_point.x - ev.stick_center.x) <= 3);
                const bool low_mag = (ev.actual_radius_px >= 45.0 && ev.actual_radius_px <= 62.0);
                if (upward && low_mag) {
                    saw_forward_micro_nudge = true;
                }
            }
        }
        EXPECT_TRUE(saw_forward_micro_nudge);

        // 同一 cast_epoch 内即使时钟推进 5s 也绝不重复前拨（防异常空转连走落水）。
        clock.sleep_s(5.0);
        const int touches_after_first = touch_be.left_stick_touches;
        const auto r_same_epoch =
            petit::align_fixed_spot_body_to_camera(ctx, stick, safe_rc, anchor, /*trigger_reason_met=*/true, 1, st);
        EXPECT_FALSE(r_same_epoch.triggered);
        EXPECT_TRUE(r_same_epoch.skipped_cooldown);
        EXPECT_EQ(touch_be.left_stick_touches, touches_after_first);

        // 新一竿（cast_epoch 递增）但冷却不足 1.2s 时仍拦截；冷却到期后放行。
        clock.t = st.last_align_t_s + 0.5;
        const auto r_cool =
            petit::align_fixed_spot_body_to_camera(ctx, stick, safe_rc, anchor, /*trigger_reason_met=*/true, 2, st);
        EXPECT_FALSE(r_cool.triggered);
        EXPECT_TRUE(r_cool.skipped_cooldown);

        clock.sleep_s(1.0);
        const auto r_next =
            petit::align_fixed_spot_body_to_camera(ctx, stick, safe_rc, anchor, /*trigger_reason_met=*/true, 2, st);
        EXPECT_TRUE(r_next.triggered);
        EXPECT_FALSE(touch_be.any_pressed());
    }

    // 5c：端到端 2 竿连钓验证——第 1 竿上鱼且大偏航回正后触发 1 次受控原地微拨，第 2 竿收尾不再多拨。
    {
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite;
        EXPECT_TRUE(bite.set_template(make_fixed_bite_icon_tpl()));
        petit::FoodVision food;
        petit::DialogueDetector dialogue;
        FixedTagHud hud;
        petit::VisionBundle vision;
        petit::Image dummy_tpl(16, 16, 3);
        dummy_tpl.fill_bgr(245, 245, 245);
        vision.bobber.set_templates(dummy_tpl, dummy_tpl);

        double water_cx = 640.0;
        touch_be.on_camera_drag_complete = [&](int dx, int) {
            water_cx -= static_cast<double>(dx) * 0.90;
        };

        enum class Phase { WaitFish, Aiming, WaitBite, Reeling, CaughtIdle };
        Phase phase = Phase::WaitFish;
        int wait_bite_ticks = 0;
        int reel_ticks = 0;

        auto fish_eng = std::make_shared<ScriptedFishEngine>();
        fish_eng->provider = [&](int) -> std::vector<MockFishSpec> {
            if (phase == Phase::CaughtIdle) {
                phase = Phase::WaitFish;
            }
            if (phase != Phase::WaitFish && phase != Phase::Aiming) return {};
            return {MockFishSpec{water_cx, 250.0, 62.0, 34.0, 0.90, 0}};
        };
        petit::FishDetector fish_det(fish_eng);

        ScopedBobberHook bobber_hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                         std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            phase = Phase::Aiming;
            petit::BobberHit hit{};
            hit.state = petit::BobberState::Hit;
            hit.center = {static_cast<int>(std::lround(water_cx)), 250};
            hit.score = 0.95;
            hit.ai_used = true;
            hit.ai_label = petit::ReticleClass::Solid;
            hit.ai_confidence = 0.96;
            return hit;
        });

        FixedLambdaFrames frames([&](int) -> petit::Image {
            auto render = [&](bool idle) {
                const int x0 = static_cast<int>(std::lround(water_cx - 240.0));
                return make_ocean_frame(idle, x0, 135, 480, 210);
            };
            if (phase == Phase::WaitFish) return render(true);
            if (phase == Phase::Aiming) {
                if (!touch_be.pressed[0]) {
                    phase = Phase::WaitBite;
                    wait_bite_ticks = 0;
                    return render(false);
                }
                return render(true);
            }
            if (phase == Phase::WaitBite) {
                ++wait_bite_ticks;
                if (touch_be.pressed[0]) {
                    phase = Phase::Reeling;
                    reel_ticks = 0;
                } else {
                    petit::Image img = render(false);
                    draw_cast_button_backdrop(img, mapper);
                    if (wait_bite_ticks >= 2) draw_bite_icon(img, mapper);
                    return img;
                }
            }
            if (phase == Phase::Reeling) {
                ++reel_ticks;
                if (reel_ticks == 1) return render(false);
                if (reel_ticks <= 3) {
                    petit::Image img = render(false);
                    draw_catch_toast_visual(img, mapper);
                    return img;
                }
                water_cx += 135.0; // 上鱼结算后偏航
                phase = Phase::CaughtIdle;
            }
            petit::Image done = render(true);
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
            R"({"max_casts":2,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":true,"use_onnx":true})");
        cfg.idle_confirm_min_s = 0.0;
        const auto res = petit::run_fixed_fishing(ctx, cfg);

        EXPECT_EQ(res.reason, petit::FishingStopReason::CompletedMaxCasts);
        EXPECT_EQ(res.casts_attempted, 2);
        EXPECT_EQ(res.total_catches, 2);
        // 仅在第 1 竿上鱼回正后触发 1 次受控微拨（mag=0.35<0.9 走 down + mid_move + tgt_move = 3 次左摇杆触点），第 2 竿收尾不再拨。
        EXPECT_EQ(touch_be.left_stick_downs, 1);
        EXPECT_EQ(touch_be.left_stick_touches, 3);
        EXPECT_FALSE(touch_be.any_pressed());
    }
}

// Commit 3 回归：定点钓鱼静止机位分割缓存命中复用、18s TTL 自动刷新与尺寸/场景/显式失效。
PETIT_TEST(FixedWaitSegCacheHitRefreshAndInvalidation) {
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx{};
    ctx.mapper = &mapper;

    petit::Image sea(1280, 720, 3);
    sea.fill_bgr(195, 125, 18);
    // 1. 首次检测未命中缓存
    const auto first = petit::detect_fixed_spot_scene_and_fish(
        ctx, sea.view(), /*use_onnx=*/false, "all", petit::FixedWaterKind::Unknown, /*confirming=*/false);
    EXPECT_FALSE(first.reused_seg_cache);
    EXPECT_TRUE(first.scene.kind != petit::FixedWaterKind::Unknown);
    EXPECT_FALSE(first.scene.water_mask_small.empty());

    // 2. 写入缓存后：TTL 内静止/微纹帧命中复用，超 18s/分辨率变化/场景切换/视角转离大幅帧差立即失效。
    petit::FixedWaitSegCache cache{};
    cache.store(100.0, 1280, 720, first.scene, nullptr, sea.view());
    EXPECT_TRUE(cache.usable(105.0, 1280, 720, first.scene.kind, sea.view()));
    EXPECT_FALSE(cache.usable(118.0, 1280, 720, first.scene.kind, sea.view()));
    EXPECT_FALSE(cache.usable(105.0, 960, 540, first.scene.kind, sea.view()));
    const auto other_kind = (first.scene.kind == petit::FixedWaterKind::Ocean)
                                ? petit::FixedWaterKind::BazaarCanal
                                : petit::FixedWaterKind::Ocean;
    EXPECT_FALSE(cache.usable(105.0, 1280, 720, other_kind, sea.view()));

    petit::Image slight_ripple(1280, 720, 3);
    slight_ripple.fill_bgr(199, 128, 22);
    EXPECT_TRUE(cache.usable(105.0, 1280, 720, first.scene.kind, slight_ripple.view()));

    petit::Image turned_to_land(1280, 720, 3);
    turned_to_land.fill_bgr(90, 165, 195);
    EXPECT_FALSE(cache.usable(105.0, 1280, 720, first.scene.kind, turned_to_land.view()));

    // 3. 传入可用缓存调用 detect_fixed_spot_scene_and_fish：reused_seg_cache==true 且保留水域掩膜。
    const auto cached_det = petit::detect_fixed_spot_scene_and_fish(
        ctx, sea.view(), /*use_onnx=*/false, "all", first.scene.kind, /*confirming=*/false,
        &cache.scene, nullptr, nullptr);
    EXPECT_TRUE(cached_det.reused_seg_cache);
    EXPECT_EQ(cached_det.scene.kind, first.scene.kind);
    EXPECT_FALSE(cached_det.scene.water_mask_small.empty());

    // 4. 显式失效（模拟弹窗恢复/转镜/回正）后必须不再命中。
    cache.invalidate();
    EXPECT_FALSE(cache.usable(105.0, 1280, 720, first.scene.kind));
}

namespace {

void draw_dark_ellipse_fish(petit::Image& img,
                            int cx,
                            int cy,
                            int rx = 24,
                            int ry = 12,
                            std::uint8_t b = 90,
                            std::uint8_t g = 52,
                            std::uint8_t r = 10) {
    const int x0 = std::max(0, cx - rx);
    const int x1 = std::min(img.width() - 1, cx + rx);
    const int y0 = std::max(0, cy - ry);
    const int y1 = std::min(img.height() - 1, cy + ry);
    for (int y = y0; y <= y1; ++y) {
        const double ny = static_cast<double>(y - cy) / std::max(1, ry);
        for (int x = x0; x <= x1; ++x) {
            const double nx = static_cast<double>(x - cx) / std::max(1, rx);
            if (nx * nx + ny * ny <= 1.0) {
                img.set_bgr(x, y, b, g, r);
            }
        }
    }
}

} // namespace

// P1-3 回归：定点等鱼静止水域 64x36 EMA 运动门控（静止跳过、小暗鱼影立刻触发、超过 1.5s 安全重锚定必触发、镜头移位重置）。
PETIT_TEST(FixedWaitMotionEmaGateSkipsStaticTriggersOnDarkFishAndReanchors) {
    petit::CoordMapper mapper(1280, 720);
    FixedRecordingTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite;
    petit::FoodVision food;
    petit::DialogueDetector dialogue;
    FixedTagHud hud;
    petit::VisionBundle vision;

    auto make_cfg = []() {
        petit::FixedFishingConfig cfg = petit::FixedFishingConfig::from_json(
            R"({"max_casts":1,"auto_aim":true,"require_fish_shadow":true,"recenter_water_after_catch":false,"use_onnx":true})");
        cfg.wait_fish_poll_s = 0.25;
        cfg.auto_claim_footprints = false;
        return cfg;
    };

    // 子用例 A：静止水面（含 ±1 灰阶微纹）在 1.5s 窗内仅首帧执行 fish_det，后续帧全部跳过。
    {
        FixedTestClock clock;
        petit::VirtualJoystick stick(guard, mapper, clock);
        auto fish_eng = std::make_shared<ScriptedFishEngine>();
        fish_eng->provider = [](int) { return std::vector<MockFishSpec>{}; };
        petit::FishDetector fish_det(fish_eng);
        int idx = 0;
        FixedLambdaFrames frames([&](int) {
            petit::Image img = make_ocean_frame(true);
            if ((idx++ % 2) == 1) {
                // 极轻微全局波纹，仍低于 mean_abs_diff < 2.2 门限。
                img.fill_rect_bgr({260, 110, 760, 280}, 199, 127, 27);
            }
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.food = &food;
        ctx.dialogue = &dialogue;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;
        ctx.fish_detector = &fish_det;

        petit::FixedWaterAnchor anchor{};
        petit::FishShadowTracker tracker{};
        petit::FixedWaitFishState state{};
        const auto res = petit::wait_for_fish_shadow(
            ctx, make_cfg(), stick, anchor, tracker, {},
            /*use_custom_stop=*/true, /*custom_deadline_s=*/101.1, state, {});
        EXPECT_EQ(res.status, petit::FixedWaitStatus::CustomDurationReached);
        EXPECT_TRUE(res.poll_iterations >= 4);
        EXPECT_EQ(fish_eng->calls, 1);
    }

    // 子用例 B：跨过 1.5s 安全重锚定窗后必再次执行 fish_det。
    {
        FixedTestClock clock;
        petit::VirtualJoystick stick(guard, mapper, clock);
        auto fish_eng = std::make_shared<ScriptedFishEngine>();
        fish_eng->provider = [](int) { return std::vector<MockFishSpec>{}; };
        petit::FishDetector fish_det(fish_eng);
        FixedLambdaFrames frames([&](int) { return make_ocean_frame(true); });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.food = &food;
        ctx.dialogue = &dialogue;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;
        ctx.fish_detector = &fish_det;

        petit::FixedWaterAnchor anchor{};
        petit::FishShadowTracker tracker{};
        petit::FixedWaitFishState state{};
        const auto res = petit::wait_for_fish_shadow(
            ctx, make_cfg(), stick, anchor, tracker, {},
            /*use_custom_stop=*/true, /*custom_deadline_s=*/102.1, state, {});
        EXPECT_EQ(res.status, petit::FixedWaitStatus::CustomDurationReached);
        EXPECT_EQ(fish_eng->calls, 2);
    }

    // 子用例 C：第 3 帧（t=100.50s，远早于 1.5s）水域出现小暗鱼影时立刻突破门控触发 fish_det 并确认 Found。
    {
        FixedTestClock clock;
        petit::VirtualJoystick stick(guard, mapper, clock);
        auto fish_eng = std::make_shared<ScriptedFishEngine>();
        bool current_frame_has_fish = false;
        fish_eng->provider = [&](int) -> std::vector<MockFishSpec> {
            if (!current_frame_has_fish) {
                return {};
            }
            return {MockFishSpec{640.0, 250.0, 32.0, 18.0, 0.90, 0}};
        };
        petit::FishDetector fish_det(fish_eng);
        int frame_idx = 0;
        FixedLambdaFrames frames([&](int) {
            ++frame_idx;
            petit::Image img = make_ocean_frame(true);
            current_frame_has_fish = (frame_idx >= 3);
            if (current_frame_has_fish) {
                draw_dark_ellipse_fish(img, 640, 250, 14, 8, 95, 58, 12);
            }
            return img;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.food = &food;
        ctx.dialogue = &dialogue;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;
        ctx.fish_detector = &fish_det;

        petit::FixedWaterAnchor anchor{};
        petit::FishShadowTracker tracker{};
        petit::FixedWaitFishState state{};
        const auto res = petit::wait_for_fish_shadow(
            ctx, make_cfg(), stick, anchor, tracker, {},
            /*use_custom_stop=*/true, /*custom_deadline_s=*/103.0, state, {});
        EXPECT_EQ(res.status, petit::FixedWaitStatus::Found);
        // 第 1 帧空水调用 + 第 3 帧暗鱼触发 + 120ms 复检；绝未等到 1.5s 重锚定。
        EXPECT_TRUE(res.confirm_t_s <= 100.70);
        EXPECT_EQ(fish_eng->calls, 3);
    }

    // 子用例 D：大幅镜头偏移导致缓存失效时立刻重置门控并重跑 fish_det。
    {
        FixedTestClock clock;
        petit::VirtualJoystick stick(guard, mapper, clock);
        auto fish_eng = std::make_shared<ScriptedFishEngine>();
        fish_eng->provider = [](int) { return std::vector<MockFishSpec>{}; };
        petit::FishDetector fish_det(fish_eng);
        int frame_idx = 0;
        FixedLambdaFrames frames([&](int) {
            ++frame_idx;
            if (frame_idx == 2) {
                // 移位到陆地触发 thumb_matches 失效并重置门控；第 3 帧回到海面必重新执行 fish_det。
                return make_ocean_frame(true, 0, 0, 0, 0);
            }
            return make_ocean_frame(true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.food = &food;
        ctx.dialogue = &dialogue;
        ctx.hud_probe = &hud;
        ctx.vision = &vision;
        ctx.fish_detector = &fish_det;

        petit::FixedWaterAnchor anchor{};
        petit::FishShadowTracker tracker{};
        petit::FixedWaitFishState state{};
        const auto res = petit::wait_for_fish_shadow(
            ctx, make_cfg(), stick, anchor, tracker, {},
            /*use_custom_stop=*/true, /*custom_deadline_s=*/100.6, state, {});
        EXPECT_EQ(res.status, petit::FixedWaitStatus::CustomDurationReached);
        EXPECT_TRUE(fish_eng->calls >= 2);
    }
}

// P1-4 回归：局部 ZNCC 模板鱼影追踪（平移暗椭圆误差 <=2px、平坦/消失/越界拒收、4 步/0.35s 周期回退 ONNX）。
PETIT_TEST(AimLocalFishZnccTrackerTracksDarkEllipseAndRejectsFlatOrLost) {
    // 1. 单元行为：模板方差门限、平移追踪精度、4 步上限、0.35s 年龄上限、消失帧/越界拒收。
    {
        petit::aim_internal::LocalFishZnccTracker tracker{};
        petit::Image flat_sea = make_ocean_frame(true, 0, 0, 1280, 720);
        EXPECT_FALSE(tracker.capture(flat_sea.view(), {620, 300}, 1.0, 10.0));
        EXPECT_FALSE(tracker.can_pure_track(10.04));

        petit::Image f0 = make_ocean_frame(true, 0, 0, 1280, 720);
        draw_dark_ellipse_fish(f0, 620, 300);
        EXPECT_TRUE(tracker.capture(f0.view(), {620, 300}, 1.0, 10.0));
        EXPECT_TRUE(tracker.can_pure_track(10.04));

        const petit::Rect valid_rect{0, 0, 1280, 720};
        const std::vector<petit::Point> shifts{{5, -3}, {10, -5}, {16, -7}, {20, -10}};
        petit::Point pred{620, 300};
        for (std::size_t i = 0; i < shifts.size(); ++i) {
            const petit::Point truth{620 + shifts[i].x, 300 + shifts[i].y};
            petit::Image fi = make_ocean_frame(true, 0, 0, 1280, 720);
            draw_dark_ellipse_fish(fi, truth.x, truth.y);
            const auto r = tracker.track(fi.view(), pred, 1.0, valid_rect, 10.0 + 0.04 * static_cast<double>(i + 1));
            EXPECT_TRUE(r.accepted);
            EXPECT_TRUE(r.zncc >= petit::aim_internal::LocalFishZnccTracker::kMinZnccScore);
            const double err = std::hypot(static_cast<double>(r.pos.x - truth.x),
                                          static_cast<double>(r.pos.y - truth.y));
            EXPECT_TRUE(err <= 2.0);
            pred = r.pos;
        }
        // 第 5 步超过连续纯追踪 <=4 步上限，必须回退 ONNX。
        EXPECT_FALSE(tracker.can_pure_track(10.20));
        const auto over_step = tracker.track(f0.view(), pred, 1.0, valid_rect, 10.20);
        EXPECT_FALSE(over_step.accepted);

        // 超过 0.35s 安全重锚定窗，必须回退 ONNX。
        EXPECT_TRUE(tracker.capture(f0.view(), {620, 300}, 1.0, 20.0));
        EXPECT_FALSE(tracker.can_pure_track(20.35));
        EXPECT_FALSE(tracker.track(f0.view(), {620, 300}, 1.0, valid_rect, 20.35).accepted);

        // 鱼影消失（平坦水面）必须拒收并立即失效。
        EXPECT_TRUE(tracker.capture(f0.view(), {620, 300}, 1.0, 30.0));
        const auto lost = tracker.track(flat_sea.view(), {620, 300}, 1.0, valid_rect, 30.04);
        EXPECT_FALSE(lost.accepted);
        EXPECT_FALSE(tracker.valid());

        // 落点超出有效区域必须拒收并失效。
        EXPECT_TRUE(tracker.capture(f0.view(), {620, 300}, 1.0, 40.0));
        petit::Image shifted = make_ocean_frame(true, 0, 0, 1280, 720);
        draw_dark_ellipse_fish(shifted, 635, 300);
        const petit::Rect clipped_valid{0, 0, 625, 720};
        const auto oob = tracker.track(shifted.view(), {620, 300}, 1.0, clipped_valid, 40.04);
        EXPECT_FALSE(oob.accepted);
        EXPECT_FALSE(tracker.valid());
    }

    // 2. 集成验证：在 aim_and_cast_reticle_guarded 中，平移暗椭圆帧复用 ZNCC 跳过中间 ONNX 调用并在鱼影消失时立刻回退 ONNX。
    {
        petit::CoordMapper mapper(1280, 720);
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        petit::Image dummy_tpl(16, 16, 3);
        dummy_tpl.fill_bgr(245, 245, 245);
        vb.bobber.set_templates(dummy_tpl, dummy_tpl);

        int frame_idx = 0;
        int onnx_calls = 0;
        int onnx_calls_at_frame4 = -1;
        int fish_x = 620;
        const int fish_y = 300;
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            if (frame_idx == 4 && onnx_calls_at_frame4 < 0) {
                onnx_calls_at_frame4 = onnx_calls;
            }
            petit::BobberHit h{};
            h.scale = 1.0;
            h.ring_cov = 0.85;
            h.ring_transitions = 2;
            if (frame_idx <= 5) {
                h.state = petit::BobberState::Miss;
                h.center = {500 + frame_idx * 14, 360 - frame_idx * 6};
                h.ai_used = true;
                h.ai_label = petit::ReticleClass::Miss;
                h.ai_confidence = 0.90;
                h.ai_probs = {0.02, 0.90, 0.04, 0.04};
            } else {
                h.state = petit::BobberState::Hit;
                h.center = {fish_x, fish_y};
                h.ai_used = true;
                h.ai_label = petit::ReticleClass::Solid;
                h.ai_confidence = 0.95;
                h.ai_probs = {0.01, 0.03, 0.95, 0.01};
            }
            return h;
        });

        FixedLambdaFrames frames([&](int) {
            ++frame_idx;
            clock.sleep_s(0.04);
            petit::Image img = make_ocean_frame(false, 0, 0, 1280, 720);
            fish_x = 620 + std::min(frame_idx - 1, 5) * 4;
            draw_dark_ellipse_fish(img, fish_x, fish_y);
            return img;
        });

        auto full_fn = [&](const petit::ImageView&) -> std::vector<petit::FishShadow> {
            ++onnx_calls;
            petit::FishShadow f{};
            f.cx = fish_x;
            f.cy = fish_y;
            f.box = {fish_x - 24, fish_y - 12, 48, 24};
            f.score = 72.0;
            return {f};
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        // 前 3 帧内共 1 次首帧 ONNX + 2 步纯 ZNCC（t 增量均 < 0.35s），第 4 帧入口处 ONNX 调用仍应为 1。
        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {620, 300}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, full_fn, std::nullopt, petit::CastStrategy::V040Adaptive);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_EQ(onnx_calls_at_frame4, 1);
        EXPECT_TRUE(onnx_calls >= 2);
    }

    // 3. 集成验证：鱼影在第 2 帧消失（t=0.04s < 0.06s 同步间隔）时 ZNCC 拒收并立即当帧回退 ONNX。
    {
        petit::CoordMapper mapper(1280, 720);
        FixedTestClock clock;
        FixedRecordingTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb;
        petit::Image dummy_tpl(16, 16, 3);
        dummy_tpl.fill_bgr(245, 245, 245);
        vb.bobber.set_templates(dummy_tpl, dummy_tpl);

        int frame_idx = 0;
        int onnx_calls = 0;
        int onnx_calls_at_frame2 = -1;
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            petit::BobberHit h{};
            h.scale = 1.0;
            h.ring_cov = 0.85;
            h.ring_transitions = 2;
            if (frame_idx <= 2) {
                h.state = petit::BobberState::Miss;
                h.center = {500 + frame_idx * 10, 360};
                h.ai_used = true;
                h.ai_label = petit::ReticleClass::Miss;
                h.ai_confidence = 0.90;
                h.ai_probs = {0.02, 0.90, 0.04, 0.04};
            } else {
                h.state = petit::BobberState::Hit;
                h.center = {620, 300};
                h.ai_used = true;
                h.ai_label = petit::ReticleClass::Solid;
                h.ai_confidence = 0.95;
                h.ai_probs = {0.01, 0.03, 0.95, 0.01};
            }
            return h;
        });

        FixedLambdaFrames frames([&](int) {
            if (frame_idx == 2 && onnx_calls_at_frame2 < 0) {
                onnx_calls_at_frame2 = onnx_calls;
            }
            ++frame_idx;
            clock.sleep_s(0.04);
            petit::Image img = make_ocean_frame(false, 0, 0, 1280, 720);
            if (frame_idx == 1) {
                draw_dark_ellipse_fish(img, 620, 300);
            }
            return img;
        });

        auto full_fn = [&](const petit::ImageView&) -> std::vector<petit::FishShadow> {
            ++onnx_calls;
            if (frame_idx == 1) {
                petit::FishShadow f{};
                f.cx = 620;
                f.cy = 300;
                f.box = {596, 288, 48, 24};
                f.score = 72.0;
                return {f};
            }
            return {};
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        (void)petit::aim_and_cast_reticle_guarded(
            ctx, {620, 300}, 0.20, 2.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, full_fn, std::nullopt, petit::CastStrategy::V040Adaptive);
        // 第 2 帧鱼影消失触发 ZNCC 拒收，应在第 3 帧采样前就已回退调用至少 2 次 ONNX。
        EXPECT_TRUE(onnx_calls_at_frame2 >= 2);
    }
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
