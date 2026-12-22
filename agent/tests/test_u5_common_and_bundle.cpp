#include "test_framework.hpp"

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/io/binary_le.hpp"
#include "petit/common/math/checked.hpp"
#include "petit/common/runtime/timing.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/cooking_task.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/network_recovery.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "tasks/task_service_bundle.hpp"

namespace {

using namespace petit;

class FakeClock final : public IClock {
public:
    double current_s = 100.0;
    int sleep_calls = 0;
    double now_s() const override { return current_s; }
    void sleep_s(double seconds) override {
        ++sleep_calls;
        if (seconds > 0.0) {
            current_s += seconds;
        }
    }
};

class RecordingTouch final : public ITouchBackend {
public:
    std::vector<Point> clicks;
    int key_calls = 0;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
    bool click_key(int) override {
        ++key_calls;
        return true;
    }
};

class LambdaFrameSource final : public IFrameSource {
public:
    explicit LambdaFrameSource(std::function<Result<Image>()> fn) : fn_(std::move(fn)) {}
    Result<Image> capture() override { return fn_(); }

private:
    std::function<Result<Image>()> fn_;
};

class LambdaOcr final : public IOcrProvider {
public:
    explicit LambdaOcr(std::function<std::vector<OcrHit>(const ImageView&, const Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<OcrHit> recognize(const ImageView& frame, const Rect& roi) override {
        return fn_ ? fn_(frame, roi) : std::vector<OcrHit>{};
    }

private:
    std::function<std::vector<OcrHit>(const ImageView&, const Rect&)> fn_;
};

class FixedHudProbe final : public IHudProbe {
public:
    bool idle = true;
    bool is_idle_hud(const ImageView&, const CoordMapper&) override { return idle; }
    bool is_rod_equipped(const ImageView&, const CoordMapper&) override { return idle; }
};

Image make_solid_bgr(int w, int h, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    Image img(w, h, 3);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
    return img;
}

// 构造含深炭顶栏 + 暖米白正文 + 深色胶囊按钮的 1280x720 居中提示弹窗帧。
Image make_center_modal_frame() {
    auto fill_rect = [](Image& img, int x1, int y1, int x2, int y2, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
        for (int y = y1; y < y2; ++y) {
            std::uint8_t* row = img.row(y);
            for (int x = x1; x < x2; ++x) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    };
    Image img = make_solid_bgr(1280, 720, 45, 45, 45);
    fill_rect(img, 390, 215, 890, 500, 214, 232, 240); // 暖米白主体框
    fill_rect(img, 390, 168, 890, 215, 56, 62, 68);    // 深炭标题栏
    fill_rect(img, 430, 430, 615, 480, 62, 66, 72);    // 左胶囊
    fill_rect(img, 650, 430, 855, 480, 58, 62, 68);    // 右胶囊
    return img;
}

Image make_textured_world_frame() {
    Image img(1280, 720, 3);
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < 1280; ++x) {
            const bool checker = (((x / 32) + (y / 32)) % 2) == 0;
            row[x * 3 + 0] = checker ? 205 : 38;
            row[x * 3 + 1] = checker ? 175 : 62;
            row[x * 3 + 2] = checker ? 100 : 50;
        }
    }
    return img;
}

Image make_textured_patch_gray(int w, int h) {
    Image patch(w, h, 1);
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = patch.row(y);
        for (int x = 0; x < w; ++x) {
            const int v = ((x * 17 + y * 31) ^ ((x * y) & 0x3F)) % 200 + 30;
            row[x] = static_cast<std::uint8_t>(v);
        }
    }
    return patch;
}

void stamp_gray_into_bgr(Image& dst_bgr, const Image& src_gray, int ox, int oy) {
    for (int y = 0; y < src_gray.height(); ++y) {
        const int dy = oy + y;
        if (dy < 0 || dy >= dst_bgr.height()) continue;
        const std::uint8_t* srow = src_gray.row(y);
        std::uint8_t* drow = dst_bgr.row(dy);
        for (int x = 0; x < src_gray.width(); ++x) {
            const int dx = ox + x;
            if (dx < 0 || dx >= dst_bgr.width()) continue;
            const std::uint8_t v = srow[x];
            drow[dx * 3 + 0] = v;
            drow[dx * 3 + 1] = v;
            drow[dx * 3 + 2] = v;
        }
    }
}

struct TestEnv {
    FakeClock clock;
    RecordingTouch touch_raw;
    std::optional<TouchGuard> touch;
    CoordMapper mapper;
    FixedHudProbe hud;
    FoodVision food;
    std::atomic<bool> stop_flag{false};
    TaskContext ctx;

    TestEnv() : mapper(1280, 720) {
        touch.emplace(touch_raw, capability_for_backend(BackendMode::Shizuku), &clock);
        ctx.clock = &clock;
        ctx.touch = &*touch;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.food = &food;
        ctx.is_stopping = [this]() { return stop_flag.load(); };
        ctx.request_task_stop = [this]() { stop_flag.store(true); };
    }
};

} // namespace

PETIT_TEST(u5_l0_primitives_smoke) {
    // 复验 L0 新增原语在 L3 任务上下文中的可用性与溢出边界语义。
    const std::uint8_t raw_i16[2] = {0x00u, 0x80u};
    const std::uint8_t raw_i32[4] = {0xFFu, 0xFFu, 0xFFu, 0xFFu};
    const float sample = -12.5f;
    std::uint8_t raw_f32[4]{};
    std::memcpy(raw_f32, &sample, 4);

    EXPECT_EQ(common::read_le_i16(raw_i16), static_cast<std::int16_t>(-32768));
    EXPECT_EQ(common::read_le_i32(raw_i32), -1);
    EXPECT_NEAR(common::read_le_f32(raw_f32), -12.5f, 1e-6f);

    std::size_t out = 77u;
    EXPECT_FALSE(common::checked_add(std::numeric_limits<std::size_t>::max(), std::size_t{1u}, out));
    EXPECT_EQ(out, std::size_t{77u});
    EXPECT_FALSE(common::checked_mul(std::numeric_limits<std::size_t>::max() / 2u + 1u, std::size_t{2u}, out));
    EXPECT_EQ(out, std::size_t{77u});

    EXPECT_EQ(common::utc8_minute_of_day(0), 480);
    EXPECT_EQ(common::utc8_minute_of_day(16 * 3600), 0);
    int rise = 0, set = 0;
    EXPECT_TRUE(common::parse_sun_hours_hhmm("06:30-18:15", rise, set));
    EXPECT_EQ(rise, 390);
    EXPECT_EQ(set, 1095);
    EXPECT_FALSE(common::parse_sun_hours_hhmm("07:00-07:00", rise, set));
    EXPECT_EQ(rise, 390);
    EXPECT_EQ(set, 1095);
}

PETIT_TEST(u5_bundle_basics_stop_and_capture_checked) {
    TestEnv env;
    int captures = 0;
    LambdaFrameSource fs([&]() -> Result<Image> {
        ++captures;
        if (captures == 2) {
            return Result<Image>::failure("mock_capture_error");
        }
        return Result<Image>::success(make_solid_bgr(64, 64, 10, 20, 30));
    });
    env.ctx.frames = &fs;

    detail::TaskServiceBundle bundle(env.ctx, /*deadline_s=*/105.0);
    EXPECT_FALSE(bundle.stopped());
    EXPECT_EQ(bundle.next_frame_seq(), std::uint64_t{1});
    EXPECT_EQ(bundle.next_frame_seq(), std::uint64_t{2});

    std::string err;
    auto img1 = bundle.capture_checked(&err);
    EXPECT_TRUE(img1.has_value());
    EXPECT_TRUE(err.empty());
    bundle.reset_frame(img1->view());
    EXPECT_EQ(bundle.fp().frame_key().frame_id, std::uint64_t{3});

    auto img2 = bundle.capture_checked(&err);
    EXPECT_FALSE(img2.has_value());
    EXPECT_EQ(err, std::string("mock_capture_error"));

    // extra_stop 与 deadline 必须同步穿透到 sctx().is_stopping()
    bool local_abort = false;
    bundle.set_extra_stop([&]() { return local_abort; });
    EXPECT_FALSE(bundle.stopped());
    EXPECT_FALSE(bundle.sctx().is_stopping());
    local_abort = true;
    EXPECT_TRUE(bundle.stopped());
    EXPECT_TRUE(bundle.sctx().is_stopping());
    local_abort = false;

    env.clock.current_s = 105.0;
    EXPECT_TRUE(bundle.stopped());
    auto img3 = bundle.capture_checked(&err);
    EXPECT_FALSE(img3.has_value());
    EXPECT_EQ(err, std::string("stopped"));
}

PETIT_TEST(u5_bundle_bag_backoff_bidirectional_sync) {
    TestEnv env;
    int frame_idx = 0;
    LambdaFrameSource fs([&]() -> Result<Image> {
        ++frame_idx;
        return Result<Image>::success(make_solid_bgr(1280, 720, 40, 60, 80));
    });
    env.ctx.frames = &fs;

    const Image base_frame = make_solid_bgr(1280, 720, 40, 60, 80);
    services::GuardPolicy policy = services::GuardPolicy::standard();

    // 1) 同步入（ctx.food->bag_backoff() -> bundle.eat()）：
    //    上游外部状态已熔断（3 次误开），execute_eat_synced 必须零点击立即返回 CircuitBroken。
    EXPECT_FALSE(env.food.bag_backoff().record_opening());
    EXPECT_FALSE(env.food.bag_backoff().record_opening());
    EXPECT_TRUE(env.food.bag_backoff().record_opening());
    EXPECT_TRUE(env.food.bag_backoff().paused());

    detail::TaskServiceBundle bundle(env.ctx);
    services::AutoEatServiceConfig ecfg{};
    ecfg.max_eat_attempts = 1;
    ecfg.settle_timeout_s = 0.6;
    ecfg.poll_interval_s = 0.1;
    ecfg.food_bag_circuit_limit = 3;
    auto& eat_svc = bundle.init_eat(ecfg);

    bool simulate_bag_open_after_click = false;
    int bag_open_frames_left = 0;
    services::FoodProbeHooks hooks{};
    hooks.inspect_food = [&](const ImageView&, const CoordMapper&) -> perception::FoodPerception {
        perception::FoodPerception fp{};
        fp.hud_visible = true;
        fp.food_configured = true;
        fp.food_slot_visible = true;
        fp.hunger_zero = true;
        fp.food_bag_open = (bag_open_frames_left > 0);
        return fp;
    };
    hooks.detect_food_bag = [&](const ImageView&, const CoordMapper&) -> FoodBagHit {
        FoodBagHit hit{};
        if (simulate_bag_open_after_click && bag_open_frames_left > 0) {
            --bag_open_frames_left;
            hit.kind = FoodBagKind::PortableFoodBag;
            hit.close_pt = Point{1212, 46};
        }
        return hit;
    };
    hooks.is_slot_visible = [](const ImageView&, const CoordMapper&) { return true; };
    hooks.has_hud_feedback = [](const ImageView&, const ImageView&, const CoordMapper&) { return false; };
    eat_svc.set_probe_hooks(hooks);

    bundle.reset_frame(base_frame.view());
    const auto verdict_paused = bundle.evaluate_stamina_synced(policy, env.clock.now_s());
    EXPECT_TRUE(verdict_paused.decision == services::StaminaDecision::CircuitBroken);
    EXPECT_TRUE(eat_svc.bag_backoff().paused());

    const auto res_paused = bundle.execute_eat_synced(base_frame.view(), policy, env.clock.now_s());
    EXPECT_TRUE(res_paused.outcome == services::EatOutcome::CircuitBroken);
    EXPECT_TRUE(res_paused.food_bag_circuit_broken);
    EXPECT_EQ(env.touch_raw.clicks.size(), std::size_t{0});

    // 2) 同步出（bundle.eat() -> ctx.food->bag_backoff()）：
    //    重置上游熔断后执行误开背包的 3 轮进食，每次结束必须自动回写到 ctx.food->bag_backoff()，
    //    直到第 3 次双方同步进入 paused() == true。
    env.food.bag_backoff().reset();
    EXPECT_EQ(env.food.bag_backoff().openings(), 0);
    EXPECT_FALSE(env.food.bag_backoff().paused());

    simulate_bag_open_after_click = true;
    for (int round = 1; round <= 3; ++round) {
        env.clock.current_s += 20.0; // 越过阶梯冷却
        bag_open_frames_left = 1;
        const auto er = bundle.execute_eat_synced(base_frame.view(), policy, env.clock.now_s());
        EXPECT_TRUE(er.food_bag_misopened);
        EXPECT_EQ(eat_svc.bag_backoff().openings(), round);
        EXPECT_EQ(env.food.bag_backoff().openings(), round);
        EXPECT_EQ(env.food.bag_backoff().paused(), round >= 3);
    }
    EXPECT_TRUE(env.food.bag_backoff().paused());
}

PETIT_TEST(u5_poll_frame_with_guards_match_timeout_stop_and_capture_fail) {
    TestEnv env;
    int poll_idx = 0;
    LambdaFrameSource fs([&]() -> Result<Image> {
        ++poll_idx;
        return Result<Image>::success(make_solid_bgr(64, 64, static_cast<std::uint8_t>(poll_idx), 0, 0));
    });
    env.ctx.frames = &fs;
    detail::TaskServiceBundle bundle(env.ctx);

    // 1) Continue -> ContinueImmediate（跳过睡眠） -> Done
    detail::FramePollOptions opts{};
    opts.timeout_s = 5.0;
    opts.poll_interval_s = 0.25;
    const int sleeps_before = env.clock.sleep_calls;
    int seen = 0;
    const auto r1 = detail::poll_frame_with_guards(
        bundle, opts, [&](const Image& img, perception::FramePerception& fp) -> detail::FramePollStep {
            ++seen;
            EXPECT_TRUE(fp.frame_key().frame_id > 0u);
            EXPECT_EQ(static_cast<int>(img.ptr(0, 0)[0]), seen);
            if (seen == 1) return detail::FramePollStep::Continue;
            if (seen == 2) return detail::FramePollStep::ContinueImmediate;
            return detail::FramePollStep::Done;
        });
    EXPECT_TRUE(r1.matched());
    EXPECT_EQ(r1.polls, 3);
    // 第 1 次 Continue 睡了 1 次，第 2 次 ContinueImmediate 未睡眠
    EXPECT_EQ(env.clock.sleep_calls - sleeps_before, 1);

    // 2) Abort 立即中断
    const auto r_abort = detail::poll_frame_with_guards(
        bundle, opts, [](const Image&, perception::FramePerception&) { return detail::FramePollStep::Abort; });
    EXPECT_TRUE(r_abort.status == detail::FramePollStatus::Aborted);
    EXPECT_EQ(r_abort.polls, 1);

    // 3) Timeout 语义
    detail::FramePollOptions to_opts{};
    to_opts.timeout_s = 0.50;
    to_opts.poll_interval_s = 0.20;
    const auto r_to = detail::poll_frame_with_guards(
        bundle, to_opts, [](const Image&, perception::FramePerception&) { return false; });
    EXPECT_TRUE(r_to.status == detail::FramePollStatus::Timeout);
    EXPECT_TRUE(r_to.polls >= 2);

    // 4) 轮询中途收到外部停止信号 -> Stopped
    int stop_calls = 0;
    const auto r_stop = detail::poll_frame_with_guards(
        bundle, opts, [&](const Image&, perception::FramePerception&) {
            if (++stop_calls == 2) {
                env.stop_flag.store(true);
            }
            return false;
        });
    EXPECT_TRUE(r_stop.status == detail::FramePollStatus::Stopped);
    EXPECT_EQ(r_stop.polls, 2);

    // 5) 抓帧失败 -> CaptureFailed
    env.stop_flag.store(false);
    LambdaFrameSource bad_fs([]() -> Result<Image> { return Result<Image>::failure("device_offline"); });
    env.ctx.frames = &bad_fs;
    const auto r_fail = detail::poll_frame_with_guards(
        bundle, opts, [](const Image&, perception::FramePerception&) { return true; });
    EXPECT_TRUE(r_fail.status == detail::FramePollStatus::CaptureFailed);
    EXPECT_EQ(r_fail.error, std::string("device_offline"));
}

PETIT_TEST(u5_poll_frame_with_guards_network_recover_and_fatal) {
    // 1) 断线重连自愈：第 1 帧出现「网络断开 + 重新连接」，点击后后续帧恢复正常并命中业务回调。
    {
        TestEnv env;
        int frame_no = 0;
        const Image modal_img = make_center_modal_frame();
        const Image clean_img = make_textured_world_frame();
        LambdaFrameSource fs([&]() -> Result<Image> {
            ++frame_no;
            env.hud.idle = (frame_no > 1);
            return Result<Image>::success(frame_no == 1 ? modal_img.clone() : clean_img.clone());
        });
        LambdaOcr ocr([&](const ImageView&, const Rect&) -> std::vector<OcrHit> {
            if (frame_no == 1) {
                return {
                    OcrHit{"网络连接已断开，请重试", Rect{460, 290, 360, 40}, 0.98},
                    OcrHit{"重新连接", Rect{690, 435, 130, 40}, 0.99},
                };
            }
            return {};
        });
        env.ctx.frames = &fs;
        env.ctx.ocr = &ocr;

        detail::TaskServiceBundle bundle(env.ctx);
        NetworkReconnectConfig ncfg{};
        ncfg.enabled = true;
        ncfg.max_retries = 3;
        ncfg.max_wait_seconds = 15.0;
        ncfg.window_seconds = 600.0;
        bundle.init_network(ncfg);

        detail::FramePollOptions opts{};
        opts.timeout_s = 5.0;
        opts.poll_interval_s = 0.1;
        opts.check_network = true;
        opts.network_interval_s = 0.5;
        opts.network_require_visual_hint = true;

        int biz_calls = 0;
        const auto res = detail::poll_frame_with_guards(
            bundle, opts, [&](const Image&, perception::FramePerception&) {
                ++biz_calls;
                return true;
            });
        EXPECT_TRUE(res.matched());
        EXPECT_EQ(res.network_recoveries, 1);
        EXPECT_EQ(biz_calls, 1);
        EXPECT_FALSE(env.touch_raw.clicks.empty());
    }

    // 2) 顶号/人工登录致命弹窗：零点击返回 NetworkFatal，绝不穿透到业务回调。
    {
        TestEnv env;
        const Image modal_img = make_center_modal_frame();
        LambdaFrameSource fs([&]() -> Result<Image> { return Result<Image>::success(modal_img.clone()); });
        LambdaOcr ocr([&](const ImageView&, const Rect&) -> std::vector<OcrHit> {
            return {
                OcrHit{"您的账号已在其他设备登录，请重新登录", Rect{430, 285, 420, 42}, 0.99},
                OcrHit{"退出游戏", Rect{575, 430, 140, 44}, 0.99},
            };
        });
        env.ctx.frames = &fs;
        env.ctx.ocr = &ocr;

        detail::TaskServiceBundle bundle(env.ctx);
        detail::FramePollOptions opts{};
        opts.timeout_s = 5.0;
        opts.poll_interval_s = 0.1;
        opts.check_network = true;
        opts.network_interval_s = 0.5;
        opts.network_require_visual_hint = true;

        int biz_calls = 0;
        const auto res = detail::poll_frame_with_guards(
            bundle, opts, [&](const Image&, perception::FramePerception&) {
                ++biz_calls;
                return true;
            });
        EXPECT_TRUE(res.status == detail::FramePollStatus::NetworkFatal);
        EXPECT_EQ(biz_calls, 0);
        EXPECT_EQ(env.touch_raw.clicks.size(), std::size_t{0});
    }
}

PETIT_TEST(u5_match_template_in_roi_accuracy_clamping_and_xy_scale) {
    Image frame = make_solid_bgr(120, 90, 15, 25, 35);
    const Image tpl = make_textured_patch_gray(20, 16);
    stamp_gray_into_bgr(frame, tpl, 46, 33);

    // 1) 标准 ROI 精确命中 + abs_box / local_box / center 校验
    const Rect roi{30, 20, 60, 50};
    const auto m1 = detail::match_template_in_roi(frame.view(), roi, tpl, 1.0, 0.95);
    EXPECT_TRUE(m1.has_value());
    EXPECT_TRUE(m1->score >= 0.99);
    EXPECT_EQ(m1->abs_box.x, 46);
    EXPECT_EQ(m1->abs_box.y, 33);
    EXPECT_EQ(m1->abs_box.w, 20);
    EXPECT_EQ(m1->abs_box.h, 16);
    EXPECT_EQ(m1->local_box.x, 16);
    EXPECT_EQ(m1->local_box.y, 13);
    EXPECT_EQ(m1->center.x, 56);
    EXPECT_EQ(m1->center.y, 41);

    // 2) 复用预计算灰度图结果一致
    const Image crop_gray = to_gray8(frame.view().subview(roi));
    const auto m2 = detail::match_template_in_roi(
        frame.view(), roi, tpl, 1.0, 0.95, MatchMethod::CCoeffNormed, &crop_gray);
    EXPECT_TRUE(m2.has_value());
    EXPECT_EQ(m2->abs_box.x, 46);
    EXPECT_EQ(m2->abs_box.y, 33);
    EXPECT_NEAR(m2->score, m1->score, 1e-9);

    // 3) 越界 ROI 自动钳位后仍能返回准确全帧绝对坐标
    const Rect oob_roi{-15, -10, 150, 120};
    const auto m3 = detail::match_template_in_roi(frame.view(), oob_roi, tpl, 1.0, 0.95);
    EXPECT_TRUE(m3.has_value());
    EXPECT_EQ(m3->abs_box.x, 46);
    EXPECT_EQ(m3->abs_box.y, 33);

    // 4) 纯色无纹理区低于阈值返回 nullopt
    const auto miss = detail::match_template_in_roi(frame.view(), Rect{0, 0, 30, 25}, tpl, 1.0, 0.80);
    EXPECT_FALSE(miss.has_value());

    // 5) 非等比 scale_x / scale_y 模板缩放匹配与异常缩放边界拦截
    const Image stretched = resize(tpl.view(), 30, 16, InterpMode::Bilinear);
    Image frame_xy = make_solid_bgr(120, 90, 15, 25, 35);
    stamp_gray_into_bgr(frame_xy, stretched, 40, 28);
    const auto m_xy = detail::match_template_in_roi_xy(
        frame_xy.view(), Rect{20, 10, 80, 60}, tpl, 1.5, 1.0, 0.90);
    EXPECT_TRUE(m_xy.has_value());
    EXPECT_EQ(m_xy->abs_box.x, 40);
    EXPECT_EQ(m_xy->abs_box.y, 28);
    EXPECT_EQ(m_xy->abs_box.w, 30);
    EXPECT_EQ(m_xy->abs_box.h, 16);

    // sy < 1.0 下采样分支（Area 插值）与非法 scale（NaN/Inf/<=0/超大）防护
    const Image squashed_y = resize(tpl.view(), 20, 8, InterpMode::Area);
    Image frame_down_y = make_solid_bgr(120, 90, 15, 25, 35);
    stamp_gray_into_bgr(frame_down_y, squashed_y, 35, 25);
    const auto m_down_y = detail::match_template_in_roi_xy(
        frame_down_y.view(), Rect{20, 10, 80, 60}, tpl, 1.0, 0.5, 0.90);
    EXPECT_TRUE(m_down_y.has_value());
    EXPECT_EQ(m_down_y->abs_box.x, 35);
    EXPECT_EQ(m_down_y->abs_box.y, 25);
    EXPECT_EQ(m_down_y->abs_box.h, 8);

    EXPECT_FALSE(detail::match_template_in_roi_xy(frame.view(), roi, tpl, std::numeric_limits<double>::quiet_NaN(), 1.0, 0.5).has_value());
    EXPECT_FALSE(detail::match_template_in_roi_xy(frame.view(), roi, tpl, 1.0, std::numeric_limits<double>::infinity(), 0.5).has_value());
    EXPECT_FALSE(detail::match_template_in_roi_xy(frame.view(), roi, tpl, 0.0, 1.0, 0.5).has_value());
    EXPECT_FALSE(detail::match_template_in_roi_xy(frame.view(), roi, tpl, -1.0, 1.0, 0.5).has_value());
    EXPECT_FALSE(detail::match_template_in_roi_xy(frame.view(), roi, tpl, 100.0, 1.0, 0.5).has_value());
}

PETIT_TEST(u5_bundle_capture_override_and_cook_dir_trim) {
    // 1) ctx.frames == nullptr 时仅靠 set_capture_override 也可驱动 capture_checked 与 poll_frame_with_guards。
    TestEnv env;
    env.ctx.frames = nullptr;
    detail::TaskServiceBundle bundle(env.ctx);
    int ov_calls = 0;
    bundle.set_capture_override([&]() -> Result<Image> {
        ++ov_calls;
        return Result<Image>::success(make_solid_bgr(32, 32, 99, 10, 20));
    });
    std::string err;
    const auto img = bundle.capture_checked(&err);
    EXPECT_TRUE(img.has_value());
    EXPECT_EQ(static_cast<int>(img->ptr(0, 0)[0]), 99);

    detail::FramePollOptions opts{};
    opts.timeout_s = 2.0;
    int seen_blue = 0;
    const auto poll_res = detail::poll_frame_with_guards(
        bundle, opts, [&](const Image& f, perception::FramePerception&) {
            seen_blue = static_cast<int>(f.ptr(0, 0)[0]);
            return true;
        });
    EXPECT_TRUE(poll_res.matched());
    EXPECT_EQ(seen_blue, 99);
    EXPECT_EQ(ov_calls, 2);

    // 2) 当 ctx.frames 同时存在时，capture_override 必须优先于 ctx.frames。
    int raw_calls = 0;
    LambdaFrameSource raw_fs([&]() -> Result<Image> {
        ++raw_calls;
        return Result<Image>::success(make_solid_bgr(32, 32, 11, 11, 11));
    });
    env.ctx.frames = &raw_fs;
    const auto img_pri = bundle.capture_checked(&err);
    EXPECT_TRUE(img_pri.has_value());
    EXPECT_EQ(static_cast<int>(img_pri->ptr(0, 0)[0]), 99);
    EXPECT_EQ(raw_calls, 0);

    // 3) AutoCookTaskConfig::from_json 对 miracle_feast_screenshot_dir 保持首尾空白裁剪。
    const auto cook_cfg = AutoCookTaskConfig::from_json(
        R"({"miracle_feast_screenshot_dir": "  /tmp/feast_shots \t\n"})");
    EXPECT_EQ(cook_cfg.miracle_feast_screenshot_dir, std::string("/tmp/feast_shots"));
}

PETIT_TEST(u5_poll_frame_with_guards_persistent_overlay_timeout_and_cap) {
    // 持续出现的「好友互动总结」安全弹窗必须分别在 max_overlay_dismissals 与 timeout_s 处安全超时退出，绝不死循环。
    auto run_persistent_overlay = [&](double timeout_s, int max_dismissals) {
        TestEnv env;
        const Image world = make_textured_world_frame();
        LambdaFrameSource fs([&]() -> Result<Image> { return Result<Image>::success(world.clone()); });
        LambdaOcr ocr([](const ImageView&, const Rect&) -> std::vector<OcrHit> {
            return {OcrHit{"好友互动总结", Rect{420, 120, 260, 45}, 0.99}};
        });
        env.ctx.frames = &fs;
        env.ctx.ocr = &ocr;

        detail::TaskServiceBundle bundle(env.ctx);
        services::OverlayDetectHooks ov_hooks{};
        ov_hooks.detect_friend_summary = [](const ImageView&, const CoordMapper&) -> std::optional<FriendSummaryHit> {
            FriendSummaryHit hit{};
            hit.close_pt = Point{1060, 120};
            hit.close_pt_720 = Point{1060, 120};
            hit.score = 0.95;
            return hit;
        };
        bundle.overlay().set_hooks(ov_hooks);

        detail::FramePollOptions opts{};
        opts.timeout_s = timeout_s;
        opts.poll_interval_s = 0.1;
        opts.dismiss_safe_overlay = true;
        opts.max_overlay_dismissals = max_dismissals;

        int biz_calls = 0;
        const auto res = detail::poll_frame_with_guards(
            bundle, opts, [&](const Image&, perception::FramePerception&) {
                ++biz_calls;
                return true;
            });
        return std::pair<detail::FramePollResult, int>{res, biz_calls};
    };

    // 子用例 A：由 max_overlay_dismissals=2 封顶退出（长超时 30s 下也绝不空转）
    const auto [res_cap, biz_cap] = run_persistent_overlay(/*timeout_s=*/30.0, /*max_dismissals=*/2);
    EXPECT_TRUE(res_cap.status == detail::FramePollStatus::Timeout);
    EXPECT_EQ(res_cap.overlays_dismissed, 2);
    EXPECT_EQ(biz_cap, 0);

    // 子用例 B：由 timeout_s=0.40 触发 local_deadline 超时退出（即使 max_overlay_dismissals=100）
    const auto [res_to, biz_to] = run_persistent_overlay(/*timeout_s=*/0.40, /*max_dismissals=*/100);
    EXPECT_TRUE(res_to.status == detail::FramePollStatus::Timeout);
    EXPECT_TRUE(res_to.overlays_dismissed >= 1 && res_to.overlays_dismissed <= 3);
    EXPECT_EQ(biz_to, 0);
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
