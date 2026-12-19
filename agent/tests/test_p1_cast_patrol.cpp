#include "test_framework.hpp"

#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

#include "petit/cast_calibration.hpp"
#include "petit/cast_strategy.hpp"
#include "petit/coastal/coastal_micro_runner.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/image.hpp"
#include "petit/pond.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit::detail {
using BobberDetectHookFn =
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>;
void set_bobber_detect_test_hook(BobberDetectHookFn hook);
void reset_reticle_aim_calib_for_test(double kx = 2.5, double ky = 2.5, int n = 0);
std::tuple<double, double, int> get_reticle_aim_calib_for_test();
int get_flick_overshoots_for_test();

struct PatrolGroundMotionEval {
    bool had_cam_yaw = false;
    double curved_prog_px = 0.0;
    bool genuine_fwd_scroll = false;
    bool curved_moving = false;
    bool confirmed_fwd_this_step = false;
    bool land_stationary = false;
    bool pure_horiz_yaw_stall = false;
};
PatrolGroundMotionEval evaluate_patrol_ground_motion(bool commanded_walk,
                                                     bool land_ok,
                                                     double land_mad,
                                                     double land_shift,
                                                     double mot,
                                                     double sdx,
                                                     double sdy,
                                                     double window_yaw_dx,
                                                     double deg_per_px) noexcept;
std::uint64_t compute_frame_scene_cache_hash(const ImageView& rf) noexcept;
std::optional<FishShadow> update_river_fish_confirm_streak(int& streak,
                                                           std::optional<Point>& last_pt,
                                                           const std::vector<FishShadow>& fishes,
                                                           double scale,
                                                           double max_dist_720 = 160.0);
std::pair<double, double> estimate_inland_shift_720_for_test(const ImageView& prev_bgr,
                                                             const ImageView& cur_bgr,
                                                             OceanSide side);
} // namespace petit::detail

namespace {

struct ScopedBobberHook {
    explicit ScopedBobberHook(petit::detail::BobberDetectHookFn fn) {
        petit::detail::set_bobber_detect_test_hook(std::move(fn));
    }
    ~ScopedBobberHook() { petit::detail::set_bobber_detect_test_hook({}); }
};

struct TempDirGuard {
    std::filesystem::path dir;
    explicit TempDirGuard(std::string_view tag) {
        dir = std::filesystem::temp_directory_path() / ("petit_p14_" + std::string(tag));
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
        std::filesystem::create_directories(dir, ec);
    }
    ~TempDirGuard() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

class StepClock final : public petit::IClock {
public:
    double t = 10.0;
    std::vector<double> sleeps;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) {
            sleeps.push_back(s);
            t += s;
        }
    }
};

class LambdaFrames final : public petit::IFrameSource {
public:
    std::function<petit::Image(int)> fn;
    int count = 0;
    explicit LambdaFrames(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(count++));
    }
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    std::vector<petit::Point> moves;
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int x, int y, int) override {
        moves.push_back({x, y});
        return true;
    }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

petit::Image make_minimal_tpl() {
    petit::Image img(16, 16, 3);
    img.fill_bgr(20, 20, 20);
    img.fill_rect_bgr({5, 5, 6, 6}, 240, 240, 240);
    return img;
}

petit::Image make_blank_frame(int w = 1280, int h = 720) {
    petit::Image img(w, h, 3);
    img.fill_bgr(190, 120, 20);
    return img;
}

petit::BobberHit make_ai_bobber(petit::BobberState st,
                                petit::Point pt,
                                double p_solid = 0.05,
                                double p_miss = 0.90) {
    petit::BobberHit bh{};
    bh.state = st;
    bh.center = pt;
    bh.score = 0.88;
    bh.scale = 1.0;
    bh.ai_used = true;
    bh.ai_label = (st == petit::BobberState::Hit) ? petit::ReticleClass::Solid : petit::ReticleClass::Miss;
    bh.ai_confidence = std::max(p_solid, p_miss);
    bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Solid)] = p_solid;
    bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Miss)] = p_miss;
    return bh;
}

} // namespace

PETIT_TEST(cast_calibration_rolling_median_and_8pct_step_clamp) {
    petit::RollingMedianGainFilter filter;
    // 5-sample 滚动中位数抵抗单次极端离群值
    double stable = 5.4;
    stable = filter.accept(0, 5.4, stable);
    EXPECT_NEAR(stable, 5.4, 1e-6);
    stable = filter.accept(0, 5.4, stable);
    EXPECT_NEAR(stable, 5.4, 1e-6);
    stable = filter.accept(0, 5.4, stable);
    EXPECT_NEAR(stable, 5.4, 1e-6);
    stable = filter.accept(0, 9.9, stable);
    EXPECT_NEAR(stable, 5.4, 1e-6);
    EXPECT_EQ(filter.sample_count(0), std::size_t{4});

    // 重启种子后，新样本单次更新严格限幅 <= 8%（5.4 * 1.08 = 5.832）
    petit::RollingMedianGainFilter seeded(petit::CastGainPair{5.4, std::nullopt});
    const double stepped = seeded.accept(0, 10.0, 5.4);
    EXPECT_NEAR(stepped, 5.832, 1e-4);

    // 滚动窗口严格封顶 5 样本，超界/NaN 样本被丢弃
    for (int i = 0; i < 8; ++i) {
        (void)seeded.accept(0, 6.0, 5.8);
    }
    EXPECT_EQ(seeded.sample_count(0), std::size_t{5});
    EXPECT_NEAR(seeded.accept(0, 99.0, 5.8), 5.8, 1e-6);
    EXPECT_NEAR(seeded.accept(0, std::nan(""), 5.8), 5.8, 1e-6);
}

PETIT_TEST(cast_calibration_trial_isolation_and_atomic_persistence) {
    TempDirGuard tmp("calib_store");
    const std::filesystem::path cache_file = tmp.dir / "overrides" / "cast_calibration.json";
    petit::CastCalibrationStore store(cache_file);

    const auto key_flick_720 = petit::CastCalibrationKey::make(petit::CastStrategy::FlickCast, 1280, 720);
    const auto key_v034_720 = petit::CastCalibrationKey::make(petit::CastStrategy::V034Classic, 1280, 720);
    const auto key_flick_1080 = petit::CastCalibrationKey::make(petit::CastStrategy::FlickCast, 1920, 1080);

    // 1. 仅观测 X 轴命中落盘，Y 轴未观测绝不把默认值写盘
    petit::CastAdaptiveCalibrator cal;
    cal.begin_cast(key_flick_720, 2.0, 2.0, &store);
    cal.observe_live_axis(0, 20.0, 60.0); // live_kx = 0.7*2.0 + 0.3*3.0 = 2.3
    EXPECT_NEAR(cal.live_kx(), 2.3, 1e-4);
    EXPECT_NEAR(cal.stable_kx(), 2.0, 1e-6); // 未提交前稳定倍率严格隔离
    EXPECT_TRUE(cal.commit_cast(/*hit_cast_success=*/true, /*stopped=*/false, "", &store));
    EXPECT_NEAR(cal.stable_kx(), 2.3, 1e-4);

    const auto loaded1 = store.load(key_flick_720);
    EXPECT_TRUE(loaded1.has_value());
    EXPECT_TRUE(loaded1->kx.has_value());
    EXPECT_FALSE(loaded1->ky.has_value());
    EXPECT_NEAR(*loaded1->kx, 2.3, 1e-4);
    // 其他策略与分辨率严格隔离
    EXPECT_FALSE(store.load(key_v034_720).has_value());
    EXPECT_FALSE(store.load(key_flick_1080).has_value());

    // 2. 失败/超时/停止/回弹/微扫/>3次纠偏 严格丢弃单竿临时倍率且不污染持久化文件
    for (int mode = 0; mode < 5; ++mode) {
        cal.begin_cast(key_flick_720, 2.0, 2.0, &store);
        cal.observe_live_axis(0, 20.0, 120.0);
        cal.observe_live_axis(1, 20.0, 120.0);
        if (mode == 0) {
            EXPECT_FALSE(cal.commit_cast(false, false, "timeout", &store));
        } else if (mode == 1) {
            EXPECT_FALSE(cal.commit_cast(true, true, "stopped", &store));
        } else if (mode == 2) {
            cal.record_trial_rebound(40.0, 70.0); // 回弹 +30px >= 24px
            EXPECT_FALSE(cal.commit_cast(true, false, "", &store));
        } else if (mode == 3) {
            cal.record_trial_motion(false, true, false); // 微扫探测
            EXPECT_FALSE(cal.commit_cast(true, false, "", &store));
        } else {
            for (int c = 0; c < 4; ++c) {
                cal.record_trial_motion(false, false, false); // >3 次纠偏
            }
            EXPECT_FALSE(cal.commit_cast(true, false, "", &store));
        }
        EXPECT_NEAR(cal.stable_kx(), 2.3, 1e-4);
        EXPECT_NEAR(cal.stable_ky(), 2.0, 1e-4);
    }

    // 3. 新会话重启后自动恢复 X 轴并补学 Y 轴，保持 X 轴不变
    petit::CastAdaptiveCalibrator fresh;
    fresh.begin_cast(key_flick_720, 2.0, 2.0, &store);
    EXPECT_NEAR(fresh.stable_kx(), 2.3, 1e-4);
    EXPECT_EQ(fresh.direct_confidence(200.0, 0.0), 1);
    EXPECT_EQ(fresh.direct_confidence(0.0, 200.0), 0);
    fresh.observe_live_axis(1, 20.0, 80.0); // live_ky = 0.7*2.0 + 0.3*4.0 = 2.6
    EXPECT_TRUE(fresh.commit_cast(true, false, "", &store));

    const auto loaded2 = store.load(key_flick_720);
    EXPECT_TRUE(loaded2.has_value());
    EXPECT_TRUE(loaded2->kx.has_value());
    EXPECT_TRUE(loaded2->ky.has_value());
    EXPECT_NEAR(*loaded2->kx, 2.3, 1e-4);
    EXPECT_NEAR(*loaded2->ky, 2.6, 1e-4);

    // 4. 损坏 JSON / 非法版本 / bool / NaN / 越界 容错无崩溃
    const std::vector<std::string> bad_payloads = {
        "{broken",
        "[]",
        R"({"schema_version":99,"entries":{"flick_cast:1280x720":{"kx":2.5}}})",
        R"({"schema_version":1,"entries":{"flick_cast:1280x720":{"kx":true,"ky":2.5}}})",
        R"({"schema_version":1,"entries":{"flick_cast:1280x720":{"kx":99.0}}})",
    };
    for (const auto& payload : bad_payloads) {
        std::ofstream ofs(cache_file, std::ios::binary | std::ios::trunc);
        ofs << payload;
        ofs.close();
        EXPECT_FALSE(store.load(key_flick_720).has_value());
    }

    // 5. TaskContext 路径解析优先 overrides_root，其次 debug_root，均空则退回纯内存
    petit::TaskContext ctx{};
    EXPECT_TRUE(petit::CastCalibrationStore::resolve_cache_path(ctx).empty());
    ctx.debug_root = tmp.dir / "dbg";
    EXPECT_EQ(petit::CastCalibrationStore::resolve_cache_path(ctx), tmp.dir / "dbg" / "cast_calibration.json");
    petit::ResourceResolver resolver(tmp.dir / "res", tmp.dir / "ovr");
    ctx.resolver = &resolver;
    EXPECT_EQ(petit::CastCalibrationStore::resolve_cache_path(ctx), tmp.dir / "ovr" / "cast_calibration.json");
}

PETIT_TEST(cast_536_consecutive_two_overshoot_degrades_to_segmented_aim) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_tpl(), {});
    petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 3);

    auto run_flick_cast = [&](bool overshoot_target, std::vector<int>& out_first_dx) {
        int frame_no = 0;
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                  const petit::ReticleClassifierAI*) {
            // frame 1: Miss at (600, 320), fish at (725, 320) -> dx = +125px
            // frame 2..3: if overshoot_target, bobber jumps PAST fish to (760, 320) (overshot by +35px > 8px) and stays Miss
            // frame 4+: Hit at (725, 320)
            if (frame_no == 1) return make_ai_bobber(petit::BobberState::Miss, {600, 320}, 0.05, 0.90);
            if (overshoot_target && (frame_no == 2 || frame_no == 3)) {
                return make_ai_bobber(petit::BobberState::Miss, {760, 320}, 0.05, 0.90);
            }
            return make_ai_bobber(petit::BobberState::Hit, {725, 320}, 0.96, 0.02);
        });
        StepClock clk;
        RecordingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrames frames([&](int) {
            ++frame_no;
            return make_blank_frame();
        });
        auto live_fish = [](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = 725;
            f.cy = 320;
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {725, 320}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::nullopt, petit::CastStrategy::FlickCast);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_FALSE(tb.moves.empty());
        out_first_dx.push_back(tb.moves.front().x - mapper.cast_stick_center().x);
    };

    std::vector<int> first_dxs;
    // 第 1 竿：满 1.0x 甩指 (125/2.5 = 50dp) 并发生过冲 -> flick_overshoots == 1
    run_flick_cast(/*overshoot_target=*/true, first_dxs);
    EXPECT_EQ(first_dxs[0], 50);
    EXPECT_EQ(petit::detail::get_flick_overshoots_for_test(), 1);

    // 第 2 竿：单次过冲后收紧至 <= 0.90x 并叠加稳定倍率更新（<= 45dp），若再次过冲 -> flick_overshoots == 2
    run_flick_cast(/*overshoot_target=*/true, first_dxs);
    EXPECT_TRUE(first_dxs[1] > 24 && first_dxs[1] <= 45 && first_dxs[1] < first_dxs[0]);
    EXPECT_EQ(petit::detail::get_flick_overshoots_for_test(), 2);

    // 第 3 竿：连续 2 次过冲触发降级保护，退回常规分段瞄准（首步严格 <= 24dp deadbeat 封顶）
    run_flick_cast(/*overshoot_target=*/false, first_dxs);
    EXPECT_TRUE(first_dxs[2] <= 24);
    EXPECT_EQ(petit::detail::get_flick_overshoots_for_test(), 0);
}

PETIT_TEST(cast_default_strategy_remains_v034_classic_across_all_fishing_tasks) {
    EXPECT_EQ(petit::FixedFishingConfig{}.cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::FixedFishingConfig::from_json("{}").cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::PatrolFishingConfig{}.cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::PatrolFishingConfig::from_json("{}").cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::PondFishingConfig{}.fishing.cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::PondFishingConfig::from_json("{}").fishing.cast_strategy, petit::CastStrategy::V034Classic);
}

PETIT_TEST(route_recast_603_tracks_approach_and_expires_bounded) {
    petit::FishShadow origin{};
    origin.cx = 760;
    origin.cy = 240;
    origin.is_gold = true;

    petit::RouteRecastTracker tracker;
    EXPECT_FALSE(tracker.active());
    tracker.arm(origin, /*start_dist_720=*/420.0, /*start_walk_s=*/10.0, /*started_at_s=*/100.0);
    EXPECT_TRUE(tracker.active());
    EXPECT_FALSE(tracker.expired(10.5, 101.0));

    auto dist_fn = [](const petit::FishShadow& f) {
        return std::hypot(static_cast<double>(f.cx - 640), static_cast<double>(f.cy - 420));
    };

    // 短暂漏检不终止追踪
    EXPECT_FALSE(tracker.observe({}, 1.0, 10.2, dist_fn).has_value());
    EXPECT_TRUE(tracker.active());

    // 品质不匹配（非金鱼）不误配
    petit::FishShadow wrong_quality{};
    wrong_quality.cx = 740;
    wrong_quality.cy = 280;
    wrong_quality.is_gold = false;
    EXPECT_FALSE(tracker.observe({wrong_quality}, 1.0, 10.3, dist_fn).has_value());

    // 步行不足 0.10s 或距离缩短 <15px 不触发补抛
    petit::FishShadow barely_closer = origin;
    barely_closer.cx = 758;
    barely_closer.cy = 244;
    EXPECT_FALSE(tracker.observe({barely_closer}, 1.0, 10.05, dist_fn).has_value());

    // 步行 >=0.10s 且靠近 >=15px 时返回补抛目标
    petit::FishShadow closer{};
    closer.cx = 720;
    closer.cy = 310;
    closer.is_gold = true;
    const auto ready = tracker.observe({closer}, 1.0, 10.4, dist_fn);
    EXPECT_TRUE(ready.has_value());
    EXPECT_EQ(ready->cx, 720);
    EXPECT_TRUE(tracker.ready());

    // 步行超时 (>=1.6s) 与挂钟超时 (>=4.0s) 均严格过期防死循环
    EXPECT_TRUE(tracker.expired(11.6, 101.0));
    EXPECT_TRUE(tracker.expired(10.2, 104.0));
}

PETIT_TEST(astra_02_29_use_onnx_false_blocks_reticle_ai_in_bobber_and_aim) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_tpl(), {});

    // 1. BobberDetector::detect(..., use_onnx=false) 即使通过 set_reticle_classifier 绑定分类器也绝不走 AI
    petit::CoastalAiBundle ai_bundle;
    vb.bobber.set_reticle_classifier(&ai_bundle.reticle);
    const petit::Image blank = make_blank_frame();
    const petit::BobberHit bh_off = vb.bobber.detect(blank.view(), mapper, std::nullopt, &ai_bundle.reticle, /*use_onnx=*/false);
    EXPECT_FALSE(bh_off.ai_used);

    // 2. aim_and_cast_reticle_guarded(..., use_onnx=false) 向检测钩子传入的 reticle_ai 必须严格为 nullptr
    const petit::ReticleClassifierAI* observed_ai_ptr = reinterpret_cast<const petit::ReticleClassifierAI*>(0x1);
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                              const petit::ReticleClassifierAI* ai_ptr) {
        observed_ai_ptr = ai_ptr;
        return make_ai_bobber(petit::BobberState::Hit, {640, 320}, 0.96, 0.02);
    });
    StepClock clk;
    RecordingTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([](int) { return make_blank_frame(); });
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.vision = &vb;
    ctx.coastal_ai = &ai_bundle;

    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {640, 320}, 0.20, 2.0, /*strict_hit=*/true, /*cancel_down=*/true,
        petit::OceanSide::None, false, {}, {}, std::nullopt, petit::CastStrategy::V034Classic,
        {}, {}, /*use_onnx=*/false);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_EQ(observed_ai_ptr, nullptr);

    // 3. CoastalMicroConfig 默认 use_onnx=false（静态 CV 优先）
    EXPECT_FALSE(petit::coastal::CoastalMicroConfig{}.use_onnx);
    EXPECT_FALSE(petit::coastal::CoastalMicroConfig::from_json(R"({"use_onnx":false})").use_onnx);
}

PETIT_TEST(patrol_382_pier_extra_pad_52px_scales_and_allows_pier_only) {
    // 1. 验证默认 pier_extra_pad_px_720 == 52.0 比旧 16.0 推开更宽的绕码头安全弧线，且保持严格左右镜像对称
    petit::Image ocean_l(320, 180, petit::PixelFormat::Gray8, 0);
    petit::Image pier_l(320, 180, petit::PixelFormat::Gray8, 0);
    for (int y = 0; y < 180; ++y) {
        for (int x = 0; x < 100; ++x) ocean_l.row(y)[x] = 255;
    }
    for (int y = 40; y < 78; ++y) {
        for (int x = 60; x < 165; ++x) pier_l.row(y)[x] = 255;
    }
    auto flip_h = [](const petit::ImageView& src) {
        petit::Image dst(src.width(), src.height(), petit::PixelFormat::Gray8, 0);
        for (int y = 0; y < src.height(); ++y) {
            for (int x = 0; x < src.width(); ++x) {
                dst.row(y)[src.width() - 1 - x] = src.row(y)[x];
            }
        }
        return dst;
    };
    const petit::Image ocean_r = flip_h(ocean_l.view());
    const petit::Image pier_r = flip_h(pier_l.view());

    const auto plan_16 = petit::plan_coastal_contour_2d(
        ocean_l.view(), petit::OceanSide::Left, pier_l.view(), 55.0, 165.0, 280.0, 640.0, 420.0, 16.0, false);
    const auto plan_52_l = petit::plan_coastal_contour_2d(
        ocean_l.view(), petit::OceanSide::Left, pier_l.view(), 55.0);
    const auto plan_52_r = petit::plan_coastal_contour_2d(
        ocean_r.view(), petit::OceanSide::Right, pier_r.view(), 55.0);
    EXPECT_TRUE(plan_16.has_value() && plan_52_l.has_value() && plan_52_r.has_value());
    EXPECT_NEAR(petit::kDefaultPierExtraPadPx720, 52.0, 1e-9);
    // 52px 外扩把最近障碍显著推向内陆（距角色更近、绕行目标更靠内陆右移）
    EXPECT_TRUE(plan_52_l->player_ocean_dist_px < plan_16->player_ocean_dist_px - 20.0);
    EXPECT_TRUE(plan_52_l->target_x_720 > plan_16->target_x_720 + 15.0);
    // 严格左右镜像对称
    EXPECT_NEAR(plan_52_l->player_ocean_dist_px, plan_52_r->player_ocean_dist_px, 1e-3);
    EXPECT_NEAR(plan_52_l->bearing_deg + plan_52_r->bearing_deg, 0.0, 0.5);
    EXPECT_NEAR(plan_52_l->target_x_720 + plan_52_r->target_x_720, 1280.0, 1.0);

    // 2. 分辨率缩放一致性：全尺寸 1280x720 掩膜与 320x180 降采样掩膜输出一致
    petit::Image ocean_full = petit::resize(ocean_l.view(), 1280, 720, petit::InterpMode::Nearest);
    petit::Image pier_full = petit::resize(pier_l.view(), 1280, 720, petit::InterpMode::Nearest);
    const auto plan_full = petit::plan_coastal_contour_2d(
        ocean_full.view(), petit::OceanSide::Left, pier_full.view(), 55.0);
    EXPECT_TRUE(plan_full.has_value());
    EXPECT_NEAR(plan_full->player_ocean_dist_px, plan_52_l->player_ocean_dist_px, 2.0);
    EXPECT_NEAR(plan_full->bearing_deg, plan_52_l->bearing_deg, 2.0);

    // 3. allow_pier_only=true 允许绕码头尖端短暂失海时仍沿外扩码头轮廓继续转向
    petit::Image empty_ocean(320, 180, petit::PixelFormat::Gray8, 0);
    EXPECT_FALSE(petit::plan_coastal_contour_2d(
        empty_ocean.view(), petit::OceanSide::Left, pier_l.view(), 55.0, 135.0, 280.0, 640.0, 420.0, 52.0, false).has_value());
    const auto pier_only = petit::plan_coastal_contour_2d(
        empty_ocean.view(), petit::OceanSide::Left, pier_l.view(), 55.0, 135.0, 280.0, 640.0, 420.0, 52.0, true);
    EXPECT_TRUE(pier_only.has_value());
}

PETIT_TEST(patrol_468_lost_coast_stop_retry_backoff_and_bounded_quota) {
    EXPECT_NEAR(petit::kLostCoastStopRetryBackoffS, 1.5, 1e-9);

    // Case 1: 后退 1.5s 后俯视扫海命中 -> 返回海侧、只后退一次、不触发抬头扫海
    {
        bool used = false;
        double backed_s = 0.0;
        std::vector<bool> scans;
        const auto r = petit::run_lost_coast_stop_retry(
            used,
            []() { return false; },
            [&](double s) { backed_s += s; return true; },
            [&](bool raised) {
                scans.push_back(raised);
                return raised ? petit::OceanSide::None : petit::OceanSide::Left;
            });
        EXPECT_TRUE(used);
        EXPECT_TRUE(r.attempted);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(r.side, petit::OceanSide::Left);
        EXPECT_FALSE(r.used_raised_scan);
        EXPECT_NEAR(backed_s, 1.5, 1e-9);
        EXPECT_EQ(scans.size(), std::size_t{1});
        EXPECT_FALSE(scans[0]);

        // 同局第二次调用被有界配额拦截，绝不重复倒退空转
        const auto r2 = petit::run_lost_coast_stop_retry(
            used,
            []() { return false; },
            [&](double s) { backed_s += s; return true; },
            [&](bool raised) { scans.push_back(raised); return petit::OceanSide::Right; });
        EXPECT_FALSE(r2.attempted);
        EXPECT_FALSE(r2.recovered);
        EXPECT_NEAR(backed_s, 1.5, 1e-9);
        EXPECT_EQ(scans.size(), std::size_t{1});
    }

    // Case 2: 俯视未命中、抬头重扫命中 -> 返回抬头锁定的海侧
    {
        bool used = false;
        std::vector<bool> scans;
        const auto r = petit::run_lost_coast_stop_retry(
            used,
            []() { return false; },
            [](double) { return true; },
            [&](bool raised) {
                scans.push_back(raised);
                return raised ? petit::OceanSide::Right : petit::OceanSide::None;
            });
        EXPECT_TRUE(r.attempted);
        EXPECT_TRUE(r.recovered);
        EXPECT_EQ(r.side, petit::OceanSide::Right);
        EXPECT_TRUE(r.used_raised_scan);
        EXPECT_EQ(scans.size(), std::size_t{2});
        EXPECT_FALSE(scans[0]);
        EXPECT_TRUE(scans[1]);
    }

    // Case 3: 运行时已停止/超时 -> 零动作且不消耗本次重试配额
    {
        bool used = false;
        int calls = 0;
        const auto r = petit::run_lost_coast_stop_retry(
            used,
            []() { return true; },
            [&](double) { ++calls; return true; },
            [&](bool) { ++calls; return petit::OceanSide::Left; });
        EXPECT_FALSE(used);
        EXPECT_FALSE(r.attempted);
        EXPECT_FALSE(r.recovered);
        EXPECT_EQ(calls, 0);
    }
}

namespace {

class FaultInjectTouchBackend final : public petit::ITouchBackend {
public:
    bool fail_down = false;
    bool fail_move = false;
    bool fail_up = false;
    bool fail_click = false;
    bool fail_swipe = false;
    int fail_up_contact = -1; // -1=all contacts
    int down_calls = 0;
    int move_calls = 0;
    int up_calls = 0;
    int click_calls = 0;
    int swipe_calls = 0;
    std::vector<int> down_contacts;
    int last_cam_x = -1;
    bool cam_moved_horiz_in_seg = false;
    int cam_horiz_drags = 0;

    bool touch_down(int contact, int x, int, int) override {
        ++down_calls;
        down_contacts.push_back(contact);
        if (contact == petit::VirtualJoystick::kCameraContact) {
            last_cam_x = x;
            cam_moved_horiz_in_seg = false;
        }
        return !fail_down;
    }
    bool touch_move(int contact, int x, int, int) override {
        ++move_calls;
        if (contact == petit::VirtualJoystick::kCameraContact && last_cam_x >= 0 && x != last_cam_x) {
            cam_moved_horiz_in_seg = true;
            last_cam_x = x;
        }
        return !fail_move;
    }
    bool touch_up(int contact) override {
        ++up_calls;
        if (fail_up && (fail_up_contact < 0 || fail_up_contact == contact)) {
            return false;
        }
        if (contact == petit::VirtualJoystick::kCameraContact) {
            if (cam_moved_horiz_in_seg) {
                ++cam_horiz_drags;
            }
            cam_moved_horiz_in_seg = false;
            last_cam_x = -1;
        }
        return true;
    }
    bool click(int, int, int, int) override {
        ++click_calls;
        return !fail_click;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipe_calls;
        return !fail_swipe;
    }
};

} // namespace

PETIT_TEST(astra_08h_09g_tracked_up_failure_preserves_state_and_blocks_next_gesture) {
    // 1. 多指模式：contact 1 抬指失败不得提前刷新 last_camera_up_s_、不得伪造 Up 时间线，且必须阻断后续 drag/tap
    {
        StepClock clock;
        clock.t = 100.0;
        FaultInjectTouchBackend hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);

        const auto sr = joy.slew_camera(45.0, 0.0, /*keep_contact_held=*/true);
        EXPECT_TRUE(sr.ok);
        EXPECT_TRUE(sr.camera_still_held);
        EXPECT_TRUE(guard.is_pressed(petit::VirtualJoystick::kCameraContact));

        const double up_ts_before = joy.last_camera_up_s();
        hw.fail_up = true;
        hw.fail_up_contact = petit::VirtualJoystick::kCameraContact;
        joy.release_camera(petit::TouchReleaseReason::NormalHold);

        // 08-H: 抬指失败后触点与持指态保持真实按下，冷却时间戳未被提前刷新，且未发出伪造 Up 事件
        EXPECT_TRUE(guard.is_pressed(petit::VirtualJoystick::kCameraContact));
        EXPECT_TRUE(joy.is_camera_held());
        EXPECT_NEAR(joy.last_camera_up_s(), up_ts_before, 1e-9);
        int cam_up_events = 0;
        for (const auto& s : joy.timeline_snapshot()) {
            if (s.contact_id == petit::VirtualJoystick::kCameraContact &&
                s.event_kind == petit::TouchEventKind::Up) {
                ++cam_up_events;
            }
        }
        EXPECT_EQ(cam_up_events, 0);

        // 09-G: 镜头指未释放成功时，后续 drag_camera 与 tap_action 均必须被阻断（零新 down/move）
        const int downs_before = hw.down_calls;
        const int moves_before = hw.move_calls;
        EXPECT_FALSE(joy.drag_camera(90.0, 0.0, 4, 0.015, false));
        EXPECT_FALSE(joy.tap_action({950, 500}, 0.04, true));
        EXPECT_EQ(hw.down_calls, downs_before);
        EXPECT_EQ(hw.move_calls, moves_before);

        // 恢复抬指成功后正常释放，后置刷新 last_camera_up_s_ 并发出 1 条真实 Up 时间线
        hw.fail_up = false;
        joy.release_camera(petit::TouchReleaseReason::NormalHold);
        EXPECT_FALSE(guard.is_pressed(petit::VirtualJoystick::kCameraContact));
        EXPECT_FALSE(joy.is_camera_held());
        EXPECT_TRUE(joy.last_camera_up_s() >= 100.0);
        for (const auto& s : joy.timeline_snapshot()) {
            if (s.contact_id == petit::VirtualJoystick::kCameraContact &&
                s.event_kind == petit::TouchEventKind::Up) {
                ++cam_up_events;
            }
        }
        EXPECT_EQ(cam_up_events, 1);
    }

    // 2. 单指无障碍模式：contact 0 残留且抬指失败时，drag_camera/tap_action 阻断后续 swipe/click；恢复后继续走 contact 0
    {
        StepClock clock;
        clock.t = 200.0;
        FaultInjectTouchBackend hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Accessibility));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);

        EXPECT_TRUE(guard.down(petit::VirtualJoystick::kMoveContact, 200, 500));
        hw.fail_up = true;
        EXPECT_FALSE(joy.drag_camera(80.0, 0.0, 4, 0.015, false));
        EXPECT_FALSE(joy.tap_action({900, 500}, 0.04, false));
        EXPECT_EQ(hw.swipe_calls, 0);
        EXPECT_EQ(hw.click_calls, 0);

        hw.fail_up = false;
        EXPECT_TRUE(joy.drag_camera(80.0, 0.0, 4, 0.015, false));
        EXPECT_TRUE(hw.swipe_calls >= 1);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(astra_08i_slew_camera_distinguishes_deadband_from_narrow_bounds_and_up_fail) {
    // 1. <0.5px 合法死区返回 ok=true、零位移
    {
        StepClock clock;
        clock.t = 10.0;
        FaultInjectTouchBackend hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);

        const auto db = joy.slew_camera(0.2, 0.0, true);
        EXPECT_TRUE(db.ok);
        EXPECT_NEAR(db.applied_dx_720, 0.0, 1e-9);
        EXPECT_EQ(hw.down_calls, 0);
    }

    // 2. 安全区塌陷（frac<0.05 于原点直接退出）不得伪报 ok=true；drag_camera 亦返回 false
    {
        StepClock clock;
        clock.t = 20.0;
        FaultInjectTouchBackend hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper narrow_mapper(1280, 720, petit::Insets{635, 355, 635, 355});
        petit::VirtualJoystick joy(guard, narrow_mapper, clock);

        const auto blocked = joy.slew_camera(100.0, 0.0, /*keep_contact_held=*/false);
        EXPECT_FALSE(blocked.ok);
        EXPECT_NEAR(blocked.applied_dx_720, 0.0, 1e-9);
        EXPECT_FALSE(joy.drag_camera(100.0, 0.0, 4, 0.015, false));
        joy.release_all();
    }

    // 3. 边界重置阶段抬指失败必须中断后续分段并返回 ok=false
    {
        StepClock clock;
        clock.t = 30.0;
        FaultInjectTouchBackend hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick joy(guard, mapper, clock);

        hw.fail_up = true;
        hw.fail_up_contact = petit::VirtualJoystick::kCameraContact;
        // +320px 必触发至少一次边界重置
        const auto res = joy.slew_camera(320.0, 0.0, /*keep_contact_held=*/true);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(hw.down_calls, 1); // 抬指失败后绝不再开第二段 down
        hw.fail_up = false;
        joy.release_all();
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(astra_02_02_smooth_turn_servo_revert_and_drag_failure_zero_yaw) {
    petit::SmoothTurnConfig cfg{};
    cfg.min_turn_dx = 600;
    cfg.max_total_dx = 1200;
    petit::SmoothTurnServo servo(petit::OceanSide::Left, cfg, /*close_to_rock=*/false);

    // 连续模拟 5 次触控失败并回撤：净偏航与总绝对预算均保持为 0，绝不虚增至 min_turn_dx 提前误锁
    for (int i = 0; i < 5; ++i) {
        const auto st = servo.step(1.0 + i * 0.1, petit::OceanSide::Right, 0.25, true, 10.0, 0.05);
        EXPECT_EQ(st.action, petit::SmoothTurnAction::Yaw);
        EXPECT_TRUE(st.yaw_dx < 0);
        servo.revert_unapplied_yaw(st.yaw_dx);
        EXPECT_EQ(servo.net_yaw_dx(), 0);
        EXPECT_EQ(servo.total_abs_dx(), 0);
    }

    // 真实触控成功后正常累计并收敛锁定新侧
    bool locked = false;
    for (int i = 0; i < 16; ++i) {
        const bool past_min = std::abs(servo.net_yaw_dx()) >= cfg.min_turn_dx;
        const auto st = servo.step(
            2.0 + i * 0.1,
            past_min ? petit::OceanSide::Right : petit::OceanSide::Left,
            0.25,
            past_min,
            past_min ? std::optional<double>(15.0) : std::nullopt,
            0.05);
        if (st.action == petit::SmoothTurnAction::Locked) {
            EXPECT_EQ(st.target_side, petit::OceanSide::Right);
            locked = true;
            break;
        }
    }
    EXPECT_TRUE(locked);
    EXPECT_TRUE(std::abs(servo.net_yaw_dx()) >= cfg.min_turn_dx);
}

PETIT_TEST(astra_02_01_09h_09k_ground_motion_land_ok_signed_sdy_and_yaw_phase) {
    // 1. 无有效陆地样本 (land_ok=false, 默认返回 10.0) 严禁误判为真实前向推进或静止
    {
        const auto ev = petit::detail::evaluate_patrol_ground_motion(
            /*commanded_walk=*/true, /*land_ok=*/false, /*land_mad=*/10.0,
            /*land_shift=*/16.0, /*mot=*/5.0, /*sdx=*/0.0, /*sdy=*/16.0,
            /*window_yaw_dx=*/0.0, /*deg_per_px=*/0.112);
        EXPECT_FALSE(ev.confirmed_fwd_this_step);
        EXPECT_FALSE(ev.land_stationary);
    }

    // 2. 有符号 sdy：负向 sdy=-16（后退/上晃）绝不视作前向滚动；横向摆镜+零纵向滚动 (|sdy|<8) 触发 pure_horiz_yaw_stall
    {
        const auto neg = petit::detail::evaluate_patrol_ground_motion(
            true, true, 5.0, 18.0, 5.0, 12.0, -16.0, 0.0, 0.112);
        EXPECT_FALSE(neg.genuine_fwd_scroll);
        EXPECT_FALSE(neg.confirmed_fwd_this_step);
        EXPECT_FALSE(neg.pure_horiz_yaw_stall);

        const auto horiz = petit::detail::evaluate_patrol_ground_motion(
            true, true, 5.0, 16.0, 5.0, 16.0, 0.0, 0.0, 0.112);
        EXPECT_FALSE(horiz.genuine_fwd_scroll);
        EXPECT_FALSE(horiz.confirmed_fwd_this_step);
        EXPECT_TRUE(horiz.pure_horiz_yaw_stall);
    }

    // 3. 正向 sdy=+16 + 有效陆地样本 -> 确认真实前向推进
    {
        const auto pos = petit::detail::evaluate_patrol_ground_motion(
            true, true, 4.5, 16.0, 4.5, 0.0, 16.0, 0.0, 0.112);
        EXPECT_TRUE(pos.genuine_fwd_scroll);
        EXPECT_TRUE(pos.confirmed_fwd_this_step);
        EXPECT_FALSE(pos.land_stationary);
        EXPECT_FALSE(pos.pure_horiz_yaw_stall);
    }

    // 4. 09-K 偏航相位对齐：未发转镜命令 (window_yaw_dx=0) 不计 had_cam_yaw；前一拍发出的转镜命令计入本窗
    {
        const auto no_yaw = petit::detail::evaluate_patrol_ground_motion(
            true, true, 1.0, 16.0, 3.0, -40.0, 12.0, 0.0, 0.112);
        EXPECT_FALSE(no_yaw.had_cam_yaw);
        EXPECT_NEAR(no_yaw.curved_prog_px, 0.0, 1e-9);

        const auto with_prev_yaw = petit::detail::evaluate_patrol_ground_motion(
            true, true, 1.0, 42.0, 3.0, -40.0, 12.0, 120.0, 0.112);
        EXPECT_TRUE(with_prev_yaw.had_cam_yaw);
        EXPECT_TRUE(with_prev_yaw.genuine_fwd_scroll);
        EXPECT_TRUE(with_prev_yaw.curved_moving);
        EXPECT_TRUE(with_prev_yaw.confirmed_fwd_this_step);
    }
}

PETIT_TEST(astra_02_31_river_fish_confirm_neighbor_pairing_and_reset) {
    int streak = 0;
    std::optional<petit::Point> last_pt;

    auto mk_fish = [](int x, int y, double score = 0.8) {
        petit::FishShadow f{};
        f.cx = x;
        f.cy = y;
        f.score = score;
        return f;
    };

    // 1. 远距离交替噪点 (280,200) -> (860,200) 必须重置 streak=1，绝不合并确认
    EXPECT_FALSE(petit::detail::update_river_fish_confirm_streak(
        streak, last_pt, {mk_fish(280, 200)}, 1.0).has_value());
    EXPECT_EQ(streak, 1);
    EXPECT_FALSE(petit::detail::update_river_fish_confirm_streak(
        streak, last_pt, {mk_fish(860, 200)}, 1.0).has_value());
    EXPECT_EQ(streak, 1);
    EXPECT_TRUE(last_pt.has_value() && last_pt->x == 860 && last_pt->y == 200);

    // 2. 同鱼邻域配对（多鱼中挑选距 (860,200) 最近的 (920,230)，dist≈67<=160）确认命中并返回该鱼
    const auto matched = petit::detail::update_river_fish_confirm_streak(
        streak, last_pt, {mk_fish(200, 180), mk_fish(920, 230)}, 1.0);
    EXPECT_TRUE(matched.has_value());
    EXPECT_EQ(matched->cx, 920);
    EXPECT_EQ(matched->cy, 230);
    EXPECT_EQ(streak, 2);

    // 3. 空帧彻底清零 streak 与坐标
    EXPECT_FALSE(petit::detail::update_river_fish_confirm_streak(
        streak, last_pt, {}, 1.0).has_value());
    EXPECT_EQ(streak, 0);
    EXPECT_FALSE(last_pt.has_value());

    // 4. 1080p (scale=1.5) 邻域半径同步缩放至 240px
    EXPECT_FALSE(petit::detail::update_river_fish_confirm_streak(
        streak, last_pt, {mk_fish(400, 300)}, 1.5).has_value());
    EXPECT_FALSE(petit::detail::update_river_fish_confirm_streak(
        streak, last_pt, {mk_fish(660, 300)}, 1.5).has_value()); // 260px > 240px -> 重置
    EXPECT_EQ(streak, 1);
    const auto matched_1080 = petit::detail::update_river_fish_confirm_streak(
        streak, last_pt, {mk_fish(880, 300)}, 1.5); // 220px <= 240px -> 确认
    EXPECT_TRUE(matched_1080.has_value());
    EXPECT_EQ(matched_1080->cx, 880);
}

PETIT_TEST(astra_09l_frame_scene_cache_hash_immune_to_reused_buffer_pointer) {
    petit::Image buf(320, 180, 3);
    const std::uint8_t* fixed_ptr = buf.data();

    // 帧 A：左侧海面 + 右侧沙滩
    buf.fill_rect_bgr({0, 0, 160, 180}, 190, 120, 30);
    buf.fill_rect_bgr({160, 0, 160, 180}, 140, 175, 205);
    const std::uint64_t h_a1 = petit::detail::compute_frame_scene_cache_hash(buf.view());
    const std::uint64_t h_a2 = petit::detail::compute_frame_scene_cache_hash(buf.view());
    EXPECT_TRUE(h_a1 != 0u);
    EXPECT_EQ(h_a1, h_a2);

    // 在完全相同的堆地址原地覆写为帧 B（右侧海面 + 左侧沙滩），摘要必须改变
    buf.fill_rect_bgr({0, 0, 160, 180}, 140, 175, 205);
    buf.fill_rect_bgr({160, 0, 160, 180}, 190, 120, 30);
    EXPECT_EQ(buf.data(), fixed_ptr);
    const std::uint64_t h_b = petit::detail::compute_frame_scene_cache_hash(buf.view());
    EXPECT_TRUE(h_b != h_a1);
}

PETIT_TEST(astra_02_03_09h_empty_frame_servo_guard_and_reseat_preserves_clean_state) {
    struct AlwaysIdleHud final : public petit::IHudProbe {
        bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
    } hud;

    // 1. 验证 02-03 纯陆地静止重按路径真实执行，退出零触点残留，且重按当拍不穿入同拍二次卡滞误触发。
    {
        StepClock clock;
        clock.t = 50.0;
        FaultInjectTouchBackend hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        // 构造带纹理的静态海岸帧（左侧清晰深海 + 右侧干沙滩，且左下非空圈以免先走空圈分支）
        petit::Image coast_img(1280, 720, 3);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = coast_img.row(y);
            for (int x = 0; x < 1280; ++x) {
                if (x < 460) {
                    row[x * 3 + 0] = 205;
                    row[x * 3 + 1] = 148;
                    row[x * 3 + 2] = 35;
                } else {
                    const int tex = ((x / 16 + y / 16) % 2 == 0) ? 10 : -10;
                    row[x * 3 + 0] = static_cast<std::uint8_t>(142 + tex);
                    row[x * 3 + 1] = static_cast<std::uint8_t>(178 + tex);
                    row[x * 3 + 2] = static_cast<std::uint8_t>(208 + tex);
                }
            }
        }

        int cap_count = 0;
        struct CoastSeqFrames final : public petit::IFrameSource {
            petit::Image img;
            int& count;
            StepClock& clk;
            CoastSeqFrames(petit::Image im, int& c, StepClock& k) : img(std::move(im)), count(c), clk(k) {}
            petit::Result<petit::Image> capture() override {
                ++count;
                clk.t += 0.25;
                if (count > 26) {
                    return petit::Result<petit::Image>::failure("eof");
                }
                return petit::Result<petit::Image>::success(img.clone());
            }
        } frames(coast_img.clone(), cap_count, clock);

        int pure_land_reseat_logs = 0;
        int stall_turn_logs_on_reseat_cap = 0;
        int reseat_cap_mark = -1;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) {
            if (line.find("检测到连续推杆 1.2s 陆地零位移") != std::string::npos) {
                ++pure_land_reseat_logs;
                reseat_cap_mark = cap_count;
            }
            if (reseat_cap_mark > 0 && cap_count <= reseat_cap_mark + 1 &&
                (line.find("触发绕障/掉头") != std::string::npos ||
                 line.find("执行 S-curve 掉头") != std::string::npos)) {
                ++stall_turn_logs_on_reseat_cap;
            }
        };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.continuous_sprint = false;
        cfg.patrol_minutes = 5.0;
        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_FALSE(res.ok); // 最终因模拟截屏 eof 优雅停止
        EXPECT_EQ(guard.active_count(), 0);
        EXPECT_TRUE(cap_count > 26);
        EXPECT_TRUE(pure_land_reseat_logs >= 1);
        EXPECT_EQ(stall_turn_logs_on_reseat_cap, 0); // 02-03: 重按当拍绝不穿入二次卡滞/掉头
    }

    // 2. 验证 09-H: 进入 do_turn_around 时若截屏立即失败（iter==0 空帧），绝不盲驱 SmoothTurnServo 发出无观测转镜
    {
        StepClock clock;
        clock.t = 100.0;
        FaultInjectTouchBackend hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        petit::Image coast_img(1280, 720, 3);
        coast_img.fill_rect_bgr({0, 0, 460, 720}, 205, 148, 35);
        coast_img.fill_rect_bgr({460, 0, 820, 720}, 142, 178, 208);

        petit::Image grass_img(1280, 720, 3);
        grass_img.fill_bgr(48, 148, 56);

        int cap_idx = 0;
        bool fail_now = false;
        int horiz_drags_before_fail = 0;
        struct TurnEmptyFrames final : public petit::IFrameSource {
            petit::Image coast;
            petit::Image grass;
            int& idx;
            bool& fail;
            StepClock& clk;
            TurnEmptyFrames(petit::Image c, petit::Image g, int& i, bool& f, StepClock& k)
                : coast(std::move(c)), grass(std::move(g)), idx(i), fail(f), clk(k) {}
            petit::Result<petit::Image> capture() override {
                ++idx;
                clk.t += 0.15;
                if (fail) {
                    return petit::Result<petit::Image>::failure("empty_turn_frame");
                }
                // 第 1 帧给 ensure_in_world，第 2-3 帧锁海岸，第 4 帧起给纯草地诱发无海面掉头
                return petit::Result<petit::Image>::success(idx <= 3 ? coast.clone() : grass.clone());
            }
        } frames(coast_img.clone(), grass_img.clone(), cap_idx, fail_now, clock);

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view line) {
            if (line.find("视野内彻底无海面") != std::string::npos) {
                fail_now = true;
                horiz_drags_before_fail = hw.cam_horiz_drags;
            }
        };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.continuous_sprint = false;
        cfg.patrol_minutes = 2.0;
        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(fail_now);
        EXPECT_EQ(res.turnarounds, 0); // 空帧下绝不伪报掉头成功
        // 09-H: 截屏失败后 SmoothTurnServo iter==0 立即退出（0 次水平转镜），且 snap.valid=false 禁止盲驱 1600px，
        // 仅允许后续扫海兜底最多 3 次探步发现截屏失败即中止（修复前会盲发 20+ 次水平转镜）。
        const int horiz_drags_post = hw.cam_horiz_drags - horiz_drags_before_fail;
        EXPECT_TRUE(horiz_drags_post <= 3);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(astra_02_01_inland_shift_sprint_range_backward_rejection_and_nyquist) {
    // 1. 非周期地标地面：高速前滚 +72px (越过旧 ±48px 上限) 正确返回正值；真实后退 -24px 严格返回负值；静止微闪返回 (0,0)
    auto make_textured_ground = [](int shift_y, int flicker) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        img.fill_rect_bgr({0, 0, 480, 720}, 190, 120, 20);
        img.fill_rect_bgr({480, 0, 800, 720},
                          static_cast<std::uint8_t>(145 + flicker),
                          static_cast<std::uint8_t>(172 + flicker),
                          static_cast<std::uint8_t>(198 + flicker));
        for (int row_id = -6; row_id < 20; ++row_id) {
            const int base_y = row_id * 68 + shift_y;
            if (base_y < 40 || base_y > 640) continue;
            for (int col = 0; col < 4; ++col) {
                const unsigned int h = static_cast<unsigned int>((row_id + 31) * 2654435761u ^ (col + 7) * 977u);
                const int mx = 680 + col * 92 + static_cast<int>(h % 20u);
                const int my = base_y + static_cast<int>((h >> 5) % 16u);
                if (my + 26 > 680 || mx + 32 > 1200) continue;
                const std::uint8_t v = static_cast<std::uint8_t>(55 + (h >> 12) % 150u);
                img.fill_rect_bgr({mx, my, 32, 26}, v, static_cast<std::uint8_t>(255 - v / 2), v);
            }
        }
        return img;
    };

    const petit::Image g0 = make_textured_ground(0, 0);
    const petit::Image g_fwd = make_textured_ground(72, 0);
    const petit::Image g_back = make_textured_ground(-24, 0);
    const petit::Image g_flicker = make_textured_ground(0, 9);

    const auto [fx, fy] = petit::detail::estimate_inland_shift_720_for_test(g0.view(), g_fwd.view(), petit::OceanSide::Left);
    EXPECT_TRUE(fy >= 64.0 && fy <= 80.0);
    EXPECT_TRUE(std::abs(fx) <= 8.0);

    const auto [bx, by] = petit::detail::estimate_inland_shift_720_for_test(g0.view(), g_back.view(), petit::OceanSide::Left);
    EXPECT_TRUE(by <= -16.0);
    EXPECT_FALSE(petit::detail::evaluate_patrol_ground_motion(true, true, 8.0, std::hypot(bx, by), 8.0, bx, by, 0.0, 0.112)
                     .genuine_fwd_scroll);

    const auto [sx, sy] = petit::detail::estimate_inland_shift_720_for_test(g0.view(), g_flicker.view(), petit::OceanSide::Left);
    EXPECT_NEAR(sx, 0.0, 1e-9);
    EXPECT_NEAR(sy, 0.0, 1e-9);

    // 2. 周期 84px 浅滩波纹：跨半周期 +43px 前进不误选负别名；真实小步后退 -16px 严禁翻正
    auto make_sine_wave = [](double phase_y) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            const double w = std::sin((static_cast<double>(y) - phase_y) * (2.0 * petit::VirtualJoystick::kPi / 84.0)) * 24.0;
            const std::uint8_t v = static_cast<std::uint8_t>(std::clamp(150.0 + w, 80.0, 220.0));
            for (int x = 0; x < 1280; ++x) {
                row[x * 3 + 0] = v;
                row[x * 3 + 1] = v;
                row[x * 3 + 2] = 60;
            }
        }
        return img;
    };
    const petit::Image w0 = make_sine_wave(0.0);
    const petit::Image w_half_fwd = make_sine_wave(43.0);
    const petit::Image w_small_back = make_sine_wave(-16.0);

    const auto [hx, hy] = petit::detail::estimate_inland_shift_720_for_test(w0.view(), w_half_fwd.view(), petit::OceanSide::Left);
    EXPECT_TRUE(hy >= 40.0 && hy <= 46.0);
    EXPECT_NEAR(hx, 0.0, 1e-9);

    const auto [nbx, nby] = petit::detail::estimate_inland_shift_720_for_test(w0.view(), w_small_back.view(), petit::OceanSide::Left);
    EXPECT_TRUE(nby <= -12.0 && nby >= -20.0);
    EXPECT_NEAR(nbx, 0.0, 1e-9);
}

PETIT_TEST(fishing_cast_b2_b3_down_and_up_rejection_never_fake_released) {
    struct RejectingTouch final : public petit::ITouchBackend {
        bool allow_down = false;
        bool allow_up = true;
        int downs = 0;
        int ups = 0;
        int moves = 0;
        bool touch_down(int, int, int, int) override {
            ++downs;
            return allow_down;
        }
        bool touch_move(int, int, int, int) override {
            ++moves;
            return true;
        }
        bool touch_up(int) override {
            ++ups;
            return allow_up;
        }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    petit::CoordMapper mapper(1280, 720);
    StepClock clock;
    LambdaFrames frames([](int) { return make_blank_frame(); });

    // 1) B2: 有浮标检测器时首次 down 被拒，必须返回 cancelled=true、cast_released=false，且不触发 up/move
    {
        RejectingTouch hw;
        hw.allow_down = false;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vision;
        vision.bobber.set_templates(make_minimal_tpl(), {});
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 300}, 0.35, 3.0, /*strict_hit=*/false, /*cancel_down=*/true,
            petit::OceanSide::None, /*guard_competitor=*/false, {});
        EXPECT_TRUE(ar.cancelled);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_EQ(ar.status, petit::AimCastStatus::Cancelled);
        EXPECT_EQ(hw.downs, 1);
        EXPECT_EQ(hw.moves, 0);
        EXPECT_EQ(hw.ups, 0);
    }

    // 2) B3: 无浮标检测器非严格回退，down 失败或 up 失败都不得伪报 Released
    {
        RejectingTouch hw;
        hw.allow_down = false;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 300}, 0.35, 3.0, /*strict_hit=*/false, /*cancel_down=*/true,
            petit::OceanSide::None, /*guard_competitor=*/false, {});
        EXPECT_TRUE(ar.cancelled);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_EQ(ar.status, petit::AimCastStatus::Cancelled);
        EXPECT_EQ(hw.downs, 1);
        EXPECT_EQ(hw.ups, 0);
    }
    {
        RejectingTouch hw;
        hw.allow_down = true;
        hw.allow_up = false;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 300}, 0.35, 3.0, /*strict_hit=*/false, /*cancel_down=*/true,
            petit::OceanSide::None, /*guard_competitor=*/false, {});
        EXPECT_TRUE(ar.cancelled);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_EQ(ar.status, petit::AimCastStatus::Cancelled);
        EXPECT_EQ(hw.downs, 1);
        EXPECT_TRUE(hw.ups >= 1);
    }
}

PETIT_TEST(fishing_cast_b4_cancel_move_reject_and_non_pond_stop_before_up) {
    struct ScriptedTouch final : public petit::ITouchBackend {
        bool allow_move = true;
        int downs = 0;
        int moves = 0;
        int ups = 0;
        bool touch_down(int, int, int, int) override {
            ++downs;
            return true;
        }
        bool touch_move(int, int, int, int) override {
            ++moves;
            return allow_move;
        }
        bool touch_up(int) override {
            ++ups;
            return true;
        }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});

    // 1) B4 cancel_cast: 触发取消时若首段 move 失败，不盲发第二段 move，且安全抬指释放触点
    {
        StepClock clock;
        LambdaFrames frames([](int) { return make_blank_frame(); });
        ScriptedTouch hw;
        hw.allow_move = false;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScopedBobberHook hook([](const petit::ImageView&, const petit::CoordMapper&,
                                 std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            // None 态循环内不发 move，超时后直接进入 strict_hit -> cancel_cast()
            petit::BobberHit bh{};
            bh.state = petit::BobberState::None;
            return bh;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 300}, 0.35, 0.4, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, /*guard_competitor=*/false, {});
        EXPECT_TRUE(ar.cancelled);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_EQ(ar.status, petit::AimCastStatus::Cancelled);
        // 仅在 cancel_cast 尝试首段 move 一次，失败后不再发第二段 move
        EXPECT_EQ(hw.moves, 1);
        EXPECT_EQ(hw.ups, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 2) B4 non-pond finish_hit_cast: 在命中瞬间触发 should_stop()，不得标 HitCast，须抬指返回 Stopped
    {
        StepClock clock;
        LambdaFrames frames([](int) { return make_blank_frame(); });
        ScriptedTouch hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        bool stop_now = false;
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            stop_now = true;
            return make_ai_bobber(petit::BobberState::Hit, {640, 300}, 0.95, 0.02);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        ctx.is_stopping = [&]() { return stop_now; };

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 300}, 0.35, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, /*guard_competitor=*/false, {});
        EXPECT_EQ(ar.status, petit::AimCastStatus::Stopped);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_FALSE(ar.hit_fish);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_EQ(hw.ups, 1);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

PETIT_TEST(fishing_cast_b5_geometric_candidate_blocks_unobserved_fish) {
    petit::CoordMapper mapper(1280, 720);
    StepClock clock;
    LambdaFrames frames([](int) { return make_blank_frame(); });
    RecordingTouch hw;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});

    ScopedBobberHook hook([](const petit::ImageView&, const petit::CoordMapper&,
                             std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        petit::BobberHit bh{};
        bh.state = petit::BobberState::Miss;
        bh.center = {640, 300};
        bh.score = 0.92;
        bh.scale = 1.0;
        bh.ring_cov = 0.78;
        bh.ring_transitions = 4;
        bh.ai_used = true;
        bh.ai_label = petit::ReticleClass::Solid;
        bh.ai_confidence = 0.62;
        bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Solid)] = 0.62;
        bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Miss)] = 0.25;
        return bh;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;

    // 实时鱼影检测从第一帧就返回空，几何兜底绝不得在从未实测鱼影时提前 HitCast
    auto empty_fish = [](const petit::ImageView&) {
        return std::vector<petit::FishShadow>{};
    };

    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {640, 300}, 0.35, 1.5, /*strict_hit=*/true, /*cancel_down=*/true,
        petit::OceanSide::None, /*guard_competitor=*/false, {},
        empty_fish, std::nullopt, petit::CastStrategy::V034Classic);
    EXPECT_FALSE(ar.hit_fish);
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_EQ(ar.status, petit::AimCastStatus::Cancelled);
}

PETIT_TEST(cast_calibration_key_isolates_short_side_and_dpi) {
    TempDirGuard tmp("calib_display_iso");
    const std::filesystem::path cache_file = tmp.dir / "cast_calibration.json";
    petit::CastCalibrationStore store(cache_file);

    const auto key_720_240 = petit::CastCalibrationKey::make(petit::CastStrategy::V034Classic, 1280, 720, 720, 240);
    const auto key_1080_280 = petit::CastCalibrationKey::make(petit::CastStrategy::V034Classic, 1280, 720, 1080, 280);
    EXPECT_EQ(key_720_240.entry_key(), "v034_classic:1280x720:s720:d240");
    EXPECT_EQ(key_1080_280.entry_key(), "v034_classic:1280x720:s1080:d280");
    EXPECT_TRUE(key_720_240 != key_1080_280);

    EXPECT_TRUE(store.save(key_720_240, petit::CastGainPair{1.72, 1.72}));
    EXPECT_TRUE(store.save(key_1080_280, petit::CastGainPair{2.22, 2.22}));

    const auto loaded_a = store.load(key_720_240);
    const auto loaded_b = store.load(key_1080_280);
    EXPECT_TRUE(loaded_a.has_value() && loaded_a->kx.has_value());
    EXPECT_TRUE(loaded_b.has_value() && loaded_b->kx.has_value());
    EXPECT_NEAR(*loaded_a->kx, 1.72, 1e-4);
    EXPECT_NEAR(*loaded_b->kx, 2.22, 1e-4);
}

PETIT_TEST(fishing_cast_closed_loop_latency_overshoot_benchmark) {
    struct PlantTouch final : public petit::ITouchBackend {
        petit::Point origin{};
        double cur_sx = 0.0;
        double cur_sy = 0.0;
        double pending_dx = 0.0;
        double pending_dy = 0.0;
        int move_count = 0;
        bool touch_down(int, int x, int y, int) override {
            origin = {x, y};
            cur_sx = 0.0;
            cur_sy = 0.0;
            pending_dx = 0.0;
            pending_dy = 0.0;
            return true;
        }
        bool touch_move(int, int x, int y, int) override {
            const double nsx = static_cast<double>(x - origin.x);
            const double nsy = static_cast<double>(y - origin.y);
            pending_dx += (nsx - cur_sx);
            pending_dy += (nsy - cur_sy);
            cur_sx = nsx;
            cur_sy = nsy;
            ++move_count;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    const double est_gain = 1.0 / petit::kReticleBaseInvGain720; // ~1.7241
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});

    const std::array<petit::CastStrategy, 5> strategies = {
        petit::CastStrategy::V034Classic,
        petit::CastStrategy::MobileRefined,
        petit::CastStrategy::CenterRecheck,
        petit::CastStrategy::FlickCast,
        petit::CastStrategy::V037FastPrecise,
    };

    auto run_sim = [&](petit::CastStrategy strat, int latency_ticks, double gain_ratio) {
        petit::detail::reset_reticle_aim_calib_for_test(est_gain, est_gain, 3);
        StepClock clock;
        PlantTouch hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));

        const double fish_x = 760.0;
        const double fish_y = 320.0;
        double bob_x = 640.0; // initial error = +120px along +X
        double bob_y = 320.0;
        double max_overshoot_x = 0.0;
        std::vector<std::pair<double, double>> delay_pipe;
        const double true_gain = est_gain * gain_ratio;

        auto advance_plant = [&]() {
            delay_pipe.push_back({hw.pending_dx, hw.pending_dy});
            hw.pending_dx = 0.0;
            hw.pending_dy = 0.0;
            if (static_cast<int>(delay_pipe.size()) > latency_ticks) {
                const auto [dx, dy] = delay_pipe.front();
                delay_pipe.erase(delay_pipe.begin());
                bob_x += dx * true_gain;
                bob_y += dy * true_gain;
                max_overshoot_x = std::max(max_overshoot_x, bob_x - fish_x);
            }
        };

        LambdaFrames frames([&](int) {
            advance_plant();
            return make_blank_frame();
        });

        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const double dist = std::hypot(bob_x - fish_x, bob_y - fish_y);
            const petit::Point bp{static_cast<int>(std::lround(bob_x)), static_cast<int>(std::lround(bob_y))};
            if (dist <= 22.0) {
                return make_ai_bobber(petit::BobberState::Hit, bp, 0.96, 0.02);
            }
            return make_ai_bobber(petit::BobberState::Miss, bp, 0.05, 0.90);
        });

        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = static_cast<int>(std::lround(fish_x));
            f.cy = static_cast<int>(std::lround(fish_y));
            return std::vector<petit::FishShadow>{f};
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;

        const double t0 = clock.now_s();
        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {static_cast<int>(fish_x), static_cast<int>(fish_y)}, 0.26, 3.0,
            /*strict_hit=*/true, /*cancel_down=*/true, petit::OceanSide::None,
            /*guard_competitor=*/false, {}, live_fish, std::nullopt, strat);
        const int aim_ms = static_cast<int>(std::lround((clock.now_s() - t0) * 1000.0));
        return std::make_tuple(ar.hit_fish, max_overshoot_x, aim_ms, hw.move_count);
    };

    for (const auto strat : strategies) {
        for (int L : {0, 1, 2}) {
            for (double k : {0.8, 1.0, 1.2}) {
                const auto [hit, ov, ms, moves] = run_sim(strat, L, k);
                std::cout << "[BENCH] strat=" << petit::cast_strategy_to_string(strat)
                          << " L=" << L << " k=" << k
                          << " hit=" << (hit ? 1 : 0)
                          << " overshoot=" << ov
                          << " ms=" << ms
                          << " moves=" << moves << "\n";
                EXPECT_TRUE(hit);
                if (strat != petit::CastStrategy::FlickCast) {
                    EXPECT_TRUE(ov <= 10.0);
                    if (k <= 1.0 + 1e-6) {
                        EXPECT_TRUE(ov <= 2.0);
                    }
                } else {
                    EXPECT_TRUE(ov <= 28.0);
                }
            }
        }
    }
}

PETIT_TEST(fishing_cast_inflight_compensation_tracks_moving_fish_under_latency) {
    struct PlantTouch final : public petit::ITouchBackend {
        petit::Point origin{};
        double cur_sx = 0.0;
        double cur_sy = 0.0;
        double pending_dx = 0.0;
        double pending_dy = 0.0;
        bool touch_down(int, int x, int y, int) override {
            origin = {x, y};
            cur_sx = 0.0;
            cur_sy = 0.0;
            pending_dx = 0.0;
            pending_dy = 0.0;
            return true;
        }
        bool touch_move(int, int x, int y, int) override {
            const double nsx = static_cast<double>(x - origin.x);
            const double nsy = static_cast<double>(y - origin.y);
            pending_dx += (nsx - cur_sx);
            pending_dy += (nsy - cur_sy);
            cur_sx = nsx;
            cur_sy = nsy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    const double est_gain = 1.0 / petit::kReticleBaseInvGain720;
    petit::detail::reset_reticle_aim_calib_for_test(est_gain, est_gain, 3);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    PlantTouch hw;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));

    const double t0 = clock.now_s();
    double bob_x = 640.0;
    double bob_y = 320.0;
    std::vector<std::pair<double, double>> delay_pipe;
    constexpr int kLatencyTicks = 2;

    auto fish_pos = [&]() -> std::pair<double, double> {
        const double dt = std::max(0.0, clock.now_s() - t0);
        return {740.0 + 35.0 * dt, 320.0 - 15.0 * dt};
    };

    LambdaFrames frames([&](int) {
        delay_pipe.push_back({hw.pending_dx, hw.pending_dy});
        hw.pending_dx = 0.0;
        hw.pending_dy = 0.0;
        if (static_cast<int>(delay_pipe.size()) > kLatencyTicks) {
            const auto [dx, dy] = delay_pipe.front();
            delay_pipe.erase(delay_pipe.begin());
            bob_x += dx * est_gain;
            bob_y += dy * est_gain;
        }
        return make_blank_frame();
    });

    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const auto [fx, fy] = fish_pos();
        const double dist = std::hypot(bob_x - fx, bob_y - fy);
        const petit::Point bp{static_cast<int>(std::lround(bob_x)), static_cast<int>(std::lround(bob_y))};
        if (dist <= 22.0) {
            return make_ai_bobber(petit::BobberState::Hit, bp, 0.96, 0.02);
        }
        return make_ai_bobber(petit::BobberState::Miss, bp, 0.05, 0.90);
    });

    auto live_fish = [&](const petit::ImageView&) {
        const auto [fx, fy] = fish_pos();
        petit::FishShadow f{};
        f.cx = static_cast<int>(std::lround(fx));
        f.cy = static_cast<int>(std::lround(fy));
        return std::vector<petit::FishShadow>{f};
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;

    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {740, 320}, 0.26, 3.0,
        /*strict_hit=*/true, /*cancel_down=*/true, petit::OceanSide::None,
        /*guard_competitor=*/false, {}, live_fish,
        std::make_pair(35.0, -15.0), petit::CastStrategy::MobileRefined);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_FALSE(ar.clamped);
    EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);
}

PETIT_TEST(v037_fast_precise_profile_parse_and_reachability_precheck) {
    petit::CastStrategy parsed = petit::CastStrategy::V034Classic;
    EXPECT_TRUE(petit::try_parse_cast_strategy("v037_fast_precise", parsed));
    EXPECT_EQ(parsed, petit::CastStrategy::V037FastPrecise);
    parsed = petit::CastStrategy::V034Classic;
    EXPECT_TRUE(petit::try_parse_cast_strategy(" V037_FAST_PRECISE ", parsed, /*allow_normalize=*/true));
    EXPECT_EQ(parsed, petit::CastStrategy::V037FastPrecise);
    EXPECT_EQ(std::string(petit::cast_strategy_to_string(petit::CastStrategy::V037FastPrecise)), "v037_fast_precise");
    const auto prof = petit::resolve_cast_strategy_profile(petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(prof.use_fixed_nominal_gain);
    EXPECT_TRUE(prof.fast_damped_first_jump);
    EXPECT_TRUE(prof.enable_reachability_precheck);
    EXPECT_TRUE(prof.disable_near_miss_probing);
    EXPECT_EQ(prof.max_solid_center_nudges, 0);
    EXPECT_EQ(prof.fast_fish_miss_abort_ticks, 4);
    EXPECT_TRUE(prof.predictive_lead);
    EXPECT_FALSE(prof.verify_fish_before_release);
    EXPECT_TRUE(prof.approach_trigger_dist_720 >= 270.0 && prof.approach_trigger_dist_720 <= 285.0);
    EXPECT_TRUE(prof.approach_ideal_dist_720 >= 220.0 && prof.approach_ideal_dist_720 <= 235.0);
    EXPECT_TRUE(prof.cam_center_tol_px >= 80.0 && prof.cam_center_tol_px <= 110.0);
    EXPECT_TRUE(prof.cam_face_align_dx >= 80.0 && prof.cam_face_align_dx <= 110.0);
    EXPECT_TRUE(prof.cam_max_step_dx >= 300.0);
    EXPECT_TRUE(prof.cam_step_sleep_s >= 0.09);
    EXPECT_TRUE(prof.loop_sleep_s < petit::resolve_cast_strategy_profile(petit::CastStrategy::V034Classic).loop_sleep_s);

    // Reachability precheck: fish 360px away (beyond max stick travel ~207px at 720p) should clamp early without burning 6 frames.
    const double est_gain = 1.0 / petit::kReticleBaseInvGain720;
    petit::detail::reset_reticle_aim_calib_for_test(est_gain, est_gain, 3);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    RecordingTouch hw;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));

    int frame_calls = 0;
    LambdaFrames frames([&](int) {
        ++frame_calls;
        return make_blank_frame();
    });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        return make_ai_bobber(petit::BobberState::Miss, {640, 320}, 0.05, 0.90);
    });
    auto live_fish = [&](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = 1000;
        f.cy = 320;
        return std::vector<petit::FishShadow>{f};
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;

    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {1000, 320}, 0.26, 3.0,
        /*strict_hit=*/true, /*cancel_down=*/true, petit::OceanSide::None,
        /*guard_competitor=*/false, {}, live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.clamped);
    EXPECT_FALSE(ar.hit_fish);
    EXPECT_TRUE(frame_calls <= 4);
}

PETIT_TEST(v037_fast_precise_under_gain_converges_without_stall) {
    // 欠增益场景验证：真实摇杆增益仅为标称增益的 55%（且 v037 关闭在线校准），
    // 验证在途扣减不会引发最长 0.35s 的假到达停顿，仍能快速收敛命中。
    struct PlantTouch final : public petit::ITouchBackend {
        petit::Point origin{};
        double cur_sx = 0.0;
        double cur_sy = 0.0;
        double pending_dx = 0.0;
        double pending_dy = 0.0;
        bool touch_down(int, int x, int y, int) override {
            origin = {x, y};
            cur_sx = 0.0;
            cur_sy = 0.0;
            pending_dx = 0.0;
            pending_dy = 0.0;
            return true;
        }
        bool touch_move(int, int x, int y, int) override {
            const double nsx = static_cast<double>(x - origin.x);
            const double nsy = static_cast<double>(y - origin.y);
            pending_dx += (nsx - cur_sx);
            pending_dy += (nsy - cur_sy);
            cur_sx = nsx;
            cur_sy = nsy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    const double nominal_gain = 1.0 / petit::kReticleBaseInvGain720;
    const double true_gain = nominal_gain * 0.55;
    petit::detail::reset_reticle_aim_calib_for_test(nominal_gain, nominal_gain, 3);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    PlantTouch hw;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));

    double bob_x = 640.0;
    double bob_y = 320.0;
    constexpr double kFishX = 760.0;
    constexpr double kFishY = 320.0;
    std::vector<std::pair<double, double>> delay_pipe;
    constexpr int kLatencyTicks = 1;

    LambdaFrames frames([&](int) {
        delay_pipe.push_back({hw.pending_dx, hw.pending_dy});
        hw.pending_dx = 0.0;
        hw.pending_dy = 0.0;
        if (static_cast<int>(delay_pipe.size()) > kLatencyTicks) {
            const auto [dx, dy] = delay_pipe.front();
            delay_pipe.erase(delay_pipe.begin());
            bob_x += dx * true_gain;
            bob_y += dy * true_gain;
        }
        return make_blank_frame();
    });

    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const double dist = std::hypot(bob_x - kFishX, bob_y - kFishY);
        const petit::Point bp{static_cast<int>(std::lround(bob_x)), static_cast<int>(std::lround(bob_y))};
        if (dist <= 20.0) {
            return make_ai_bobber(petit::BobberState::Hit, bp, 0.96, 0.02);
        }
        return make_ai_bobber(petit::BobberState::Miss, bp, 0.05, 0.90);
    });

    auto live_fish = [&](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = static_cast<int>(kFishX);
        f.cy = static_cast<int>(kFishY);
        return std::vector<petit::FishShadow>{f};
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;

    const double t0 = clock.now_s();
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {static_cast<int>(kFishX), static_cast<int>(kFishY)}, 0.26, 3.0,
        /*strict_hit=*/true, /*cancel_down=*/true, petit::OceanSide::None,
        /*guard_competitor=*/false, {}, live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    const double elapsed = clock.now_s() - t0;
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_FALSE(ar.clamped);
    EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);
    EXPECT_TRUE(elapsed < 1.2);
}

PETIT_TEST(v037_comprehensive_benchmark_suite) {
    struct SimTouch final : public petit::ITouchBackend {
        petit::Point origin{};
        double cur_sx = 0.0;
        double cur_sy = 0.0;
        double pending_dx = 0.0;
        double pending_dy = 0.0;
        int move_count = 0;
        bool touch_down(int, int x, int y, int) override {
            origin = {x, y};
            cur_sx = 0.0;
            cur_sy = 0.0;
            pending_dx = 0.0;
            pending_dy = 0.0;
            move_count = 0;
            return true;
        }
        bool touch_move(int, int x, int y, int) override {
            const double nsx = static_cast<double>(x - origin.x);
            const double nsy = static_cast<double>(y - origin.y);
            pending_dx += (nsx - cur_sx);
            pending_dy += (nsy - cur_sy);
            cur_sx = nsx;
            cur_sy = nsy;
            ++move_count;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    struct CaseSpec {
        const char* group;
        double fish_x0;
        double fish_y0;
        double vx;
        double vy;
        int latency;
        double k_mult;
        double solid_radius;
        bool inject_false_solid;
        bool occlude_when_solid;
        bool flee_on_second_hit;
        bool reverse_midway;
    };

    std::vector<CaseSpec> cases;
    // S1: Diagonal Far (15 cases)
    for (int L : {0, 1, 2}) {
        for (double k : {0.65, 0.85, 1.0, 1.20, 1.35}) {
            cases.push_back({"S1_diag", 785.0, 235.0, 0.0, 0.0, L, k, 22.0, false, false, false, false});
        }
    }
    // S2: Moving Fish (12 cases)
    for (int L : {1, 2}) {
        for (double k : {0.8, 1.0, 1.2}) {
            cases.push_back({"S2_move", 730.0, 310.0, 45.0, 0.0, L, k, 22.0, false, false, false, false});
            cases.push_back({"S2_move", 720.0, 340.0, 35.0, -30.0, L, k, 22.0, false, false, false, false});
        }
    }
    // S3: Edge Solid Hit (solid triggers at <= 44px, core catch requires <= 20px) (9 cases)
    for (int L : {0, 1, 2}) {
        for (double k : {0.8, 1.0, 1.2}) {
            cases.push_back({"S3_edge", 780.0, 270.0, 0.0, 0.0, L, k, 44.0, false, false, false, false});
        }
    }
    // S4: Transient False Solid (3 cases)
    for (int L : {0, 1, 2}) {
        cases.push_back({"S4_false", 770.0, 280.0, 0.0, 0.0, L, 1.0, 22.0, true, false, false, false});
    }
    // S5: Occluded Fish Under Solid Ring (3 cases)
    for (int L : {0, 1, 2}) {
        cases.push_back({"S5_occl", 760.0, 290.0, 0.0, 0.0, L, 1.0, 22.0, false, true, false, false});
    }
    // S6: Fish Flees During Recheck (2 cases)
    for (int L : {0, 1}) {
        cases.push_back({"S6_flee", 740.0, 300.0, 0.0, 0.0, L, 1.0, 22.0, false, false, true, false});
    }
    // S7: Extreme Gain Mismatch (4 cases)
    for (int L : {1, 2}) {
        cases.push_back({"S7_gain", 775.0, 260.0, 0.0, 0.0, L, 0.55, 22.0, false, false, false, false});
        cases.push_back({"S7_gain", 775.0, 260.0, 0.0, 0.0, L, 1.40, 22.0, false, false, false, false});
    }

    const double est_gain = 1.0 / petit::kReticleBaseInvGain720;
    const std::array<petit::CastStrategy, 5> strategies = {
        petit::CastStrategy::V034Classic,
        petit::CastStrategy::MobileRefined,
        petit::CastStrategy::CenterRecheck,
        petit::CastStrategy::FlickCast,
        petit::CastStrategy::V037FastPrecise,
    };

    int pc_recheck_catch = 0, pc_flick_catch = 0, v037_catch = 0;
    int v037_false_rel = 0, v037_edge_miss = 0;
    double pc_recheck_ms = 0.0, pc_recheck_err = 0.0;
    double pc_flick_ms = 0.0, pc_flick_err = 0.0, pc_flick_ov = 0.0;
    double v037_ms = 0.0, v037_err = 0.0, v037_ov = 0.0;

    for (const auto strat : strategies) {
        int total = 0;
        int true_catch = 0;
        int false_rel = 0;
        int edge_miss = 0;
        double sum_ms = 0.0;
        double sum_err = 0.0;
        double sum_ov = 0.0;
        double sum_path = 0.0;
        double sum_moves = 0.0;
        std::vector<double> ms_list;

        for (const auto& c : cases) {
            ++total;
            petit::detail::reset_reticle_aim_calib_for_test(est_gain, est_gain, 3);
            petit::CoordMapper mapper(1280, 720);
            petit::VisionBundle vision;
            vision.bobber.set_templates(make_minimal_tpl(), {});
            StepClock clock;
            SimTouch hw;
            petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));

            const double t0 = clock.now_s();
            double bob_x = 640.0;
            double bob_y = 320.0;
            const double true_gain = est_gain * c.k_mult;
            std::vector<std::pair<double, double>> delay_pipe;
            double path_len = 0.0;
            double max_ov = 0.0;
            bool false_solid_fired = false;
            bool flee_triggered = false;
            int solid_seen_count = 0;

            auto fish_pos = [&]() -> std::pair<double, double> {
                const double dt = std::max(0.0, clock.now_s() - t0);
                double fx = c.fish_x0 + c.vx * dt;
                double fy = c.fish_y0 + c.vy * dt;
                if (flee_triggered) {
                    fx -= 115.0;
                    fy += 55.0;
                }
                return {fx, fy};
            };

            const double ideal_dist = std::hypot(c.fish_x0 - 640.0, c.fish_y0 - 320.0);

            LambdaFrames frames([&](int) {
                delay_pipe.push_back({hw.pending_dx, hw.pending_dy});
                hw.pending_dx = 0.0;
                hw.pending_dy = 0.0;
                if (static_cast<int>(delay_pipe.size()) > c.latency) {
                    const auto [dx, dy] = delay_pipe.front();
                    delay_pipe.erase(delay_pipe.begin());
                    const double step_x = dx * true_gain;
                    const double step_y = dy * true_gain;
                    bob_x += step_x;
                    bob_y += step_y;
                    path_len += std::hypot(step_x, step_y);
                    const auto [fx, fy] = fish_pos();
                    const double ux = (fx - 640.0) / std::max(1.0, ideal_dist);
                    const double uy = (fy - 320.0) / std::max(1.0, ideal_dist);
                    const double along = (bob_x - fx) * ux + (bob_y - fy) * uy;
                    if (along > max_ov) max_ov = along;
                }
                return make_blank_frame();
            });

            ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                      std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
                const auto [fx, fy] = fish_pos();
                const double dist = std::hypot(bob_x - fx, bob_y - fy);
                const petit::Point bp{static_cast<int>(std::lround(bob_x)), static_cast<int>(std::lround(bob_y))};
                if (c.inject_false_solid && !false_solid_fired && dist <= 75.0 && dist > 26.0) {
                    false_solid_fired = true;
                    return make_ai_bobber(petit::BobberState::Hit, bp, 0.92, 0.04);
                }
                if (dist <= c.solid_radius) {
                    ++solid_seen_count;
                    if (c.flee_on_second_hit && !flee_triggered && solid_seen_count >= 2) {
                        flee_triggered = true;
                        return make_ai_bobber(petit::BobberState::Miss, bp, 0.06, 0.89);
                    }
                    return make_ai_bobber(petit::BobberState::Hit, bp, 0.96, 0.02);
                }
                return make_ai_bobber(petit::BobberState::Miss, bp, 0.05, 0.90);
            });

            auto live_fish = [&](const petit::ImageView&) {
                const auto [fx, fy] = fish_pos();
                const double dist = std::hypot(bob_x - fx, bob_y - fy);
                if (c.occlude_when_solid && dist <= c.solid_radius) {
                    return std::vector<petit::FishShadow>{};
                }
                petit::FishShadow f{};
                f.cx = static_cast<int>(std::lround(fx));
                f.cy = static_cast<int>(std::lround(fy));
                return std::vector<petit::FishShadow>{f};
            };

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.vision = &vision;

            const auto init_v = (std::hypot(c.vx, c.vy) > 1.0)
                ? std::optional<std::pair<double, double>>({c.vx, c.vy})
                : std::nullopt;
            const auto ar = petit::aim_and_cast_reticle_guarded(
                ctx, {static_cast<int>(c.fish_x0), static_cast<int>(c.fish_y0)}, 0.26, 3.0,
                /*strict_hit=*/true, /*cancel_down=*/true, petit::OceanSide::None,
                /*guard_competitor=*/false, {}, live_fish, init_v, strat);
            const double ms = (clock.now_s() - t0) * 1000.0;
            const auto [fx_end, fy_end] = fish_pos();
            const double rel_err = std::hypot(bob_x - fx_end, bob_y - fy_end);

            if (ar.hit_fish) {
                if (rel_err <= 22.0) {
                    ++true_catch;
                } else if (c.inject_false_solid || c.flee_on_second_hit) {
                    ++false_rel;
                } else {
                    ++edge_miss;
                }
            }
            if (strat == petit::CastStrategy::V037FastPrecise && !(ar.hit_fish && rel_err <= 22.0) &&
                std::getenv("PETIT_SUITE_VERBOSE") != nullptr) {
                std::cout << "  [V037_MISS] group=" << c.group << " L=" << c.latency
                          << " k=" << c.k_mult << " vx=" << c.vx << " vy=" << c.vy
                          << " status=" << static_cast<int>(ar.status)
                          << " clamped=" << ar.clamped
                          << " ms=" << static_cast<int>(std::lround(ms))
                          << " rel_err=" << rel_err << " ov=" << max_ov << "\n";
            }
            sum_ms += ms;
            ms_list.push_back(ms);
            sum_err += rel_err;
            sum_ov += max_ov;
            sum_path += (ideal_dist > 1.0 ? path_len / ideal_dist : 1.0);
            sum_moves += static_cast<double>(hw.move_count);
        }

        std::sort(ms_list.begin(), ms_list.end());
        const double p95_ms = ms_list[static_cast<std::size_t>(std::min<std::size_t>(
            ms_list.size() - 1, static_cast<std::size_t>(ms_list.size() * 0.95)))];
        const double avg_ms = sum_ms / total;
        const double avg_err = sum_err / total;
        const double avg_ov = sum_ov / total;
        std::cout << "[SUITE] strat=" << petit::cast_strategy_to_string(strat)
                  << " catch=" << true_catch << "/" << total
                  << " (" << static_cast<int>(std::lround(100.0 * true_catch / total)) << "%)"
                  << " false_rel=" << false_rel
                  << " edge_miss=" << edge_miss
                  << " avg_ms=" << static_cast<int>(std::lround(avg_ms))
                  << " p95_ms=" << static_cast<int>(std::lround(p95_ms))
                  << " avg_err=" << avg_err
                  << " avg_ov=" << avg_ov
                  << " path_ratio=" << (sum_path / total)
                  << " moves=" << (sum_moves / total) << "\n";
        if (strat == petit::CastStrategy::CenterRecheck) {
            pc_recheck_catch = true_catch;
            pc_recheck_ms = avg_ms;
            pc_recheck_err = avg_err;
        } else if (strat == petit::CastStrategy::FlickCast) {
            pc_flick_catch = true_catch;
            pc_flick_ms = avg_ms;
            pc_flick_err = avg_err;
            pc_flick_ov = avg_ov;
        } else if (strat == petit::CastStrategy::V037FastPrecise) {
            v037_catch = true_catch;
            v037_false_rel = false_rel;
            v037_edge_miss = edge_miss;
            v037_ms = avg_ms;
            v037_err = avg_err;
            v037_ov = avg_ov;
        }
    }
    EXPECT_EQ(v037_false_rel, 0);
    EXPECT_EQ(v037_edge_miss, 0);
    EXPECT_TRUE(v037_catch > pc_recheck_catch);
    EXPECT_TRUE(v037_catch > pc_flick_catch);
    EXPECT_TRUE(v037_ms < pc_recheck_ms * 0.60);
    EXPECT_TRUE(v037_ms < pc_flick_ms * 0.75);
    EXPECT_TRUE(v037_err < pc_recheck_err);
    EXPECT_TRUE(v037_err < pc_flick_err);
    EXPECT_TRUE(v037_ov < pc_flick_ov);
}

PETIT_TEST(v037_fast_precise_reversal_and_1080p_secondary_confirm) {
    struct PlantTouch final : public petit::ITouchBackend {
        petit::Point origin{};
        double cur_sx = 0.0;
        double cur_sy = 0.0;
        double pending_dx = 0.0;
        double pending_dy = 0.0;
        bool touch_down(int, int x, int y, int) override {
            origin = {x, y};
            cur_sx = 0.0;
            cur_sy = 0.0;
            pending_dx = 0.0;
            pending_dy = 0.0;
            return true;
        }
        bool touch_move(int, int x, int y, int) override {
            const double nx = static_cast<double>(x - origin.x);
            const double ny = static_cast<double>(y - origin.y);
            pending_dx += (nx - cur_sx);
            pending_dy += (ny - cur_sy);
            cur_sx = nx;
            cur_sy = ny;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    // Case A: 折返游动鱼（0.50s 后反向游动）+ L=1 延迟，验证 v037 主动防过冲与二次判定收心稳定命中。
    {
        const double nominal_gain = 1.0 / petit::kReticleBaseInvGain720;
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vision;
        vision.bobber.set_templates(make_minimal_tpl(), {});
        StepClock clock;
        PlantTouch hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const double t0 = clock.now_s();
        double bob_x = 640.0;
        double bob_y = 320.0;
        std::vector<std::pair<double, double>> delay_pipe;
        auto fish_pos = [&]() -> std::pair<double, double> {
            const double dt = std::max(0.0, clock.now_s() - t0);
            if (dt <= 0.50) {
                return {735.0 + 48.0 * dt, 275.0 - 20.0 * dt};
            }
            const double dt2 = dt - 0.50;
            return {759.0 - 52.0 * dt2, 265.0 + 24.0 * dt2};
        };
        LambdaFrames frames([&](int) {
            delay_pipe.push_back({hw.pending_dx, hw.pending_dy});
            hw.pending_dx = 0.0;
            hw.pending_dy = 0.0;
            if (delay_pipe.size() > 1) {
                const auto [dx, dy] = delay_pipe.front();
                delay_pipe.erase(delay_pipe.begin());
                bob_x += dx * nominal_gain;
                bob_y += dy * nominal_gain;
            }
            return make_blank_frame();
        });
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const auto [fx, fy] = fish_pos();
            const double dist = std::hypot(bob_x - fx, bob_y - fy);
            const petit::Point bp{static_cast<int>(std::lround(bob_x)), static_cast<int>(std::lround(bob_y))};
            if (dist <= 22.0) return make_ai_bobber(petit::BobberState::Hit, bp, 0.96, 0.02);
            return make_ai_bobber(petit::BobberState::Miss, bp, 0.05, 0.90);
        });
        auto live_fish = [&](const petit::ImageView&) {
            const auto [fx, fy] = fish_pos();
            petit::FishShadow f{};
            f.cx = static_cast<int>(std::lround(fx));
            f.cy = static_cast<int>(std::lround(fy));
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {735, 275}, 0.26, 3.0, true, true, petit::OceanSide::None, false, {},
            live_fish, std::make_pair(48.0, -20.0), petit::CastStrategy::V037FastPrecise);
        const auto [fx_end, fy_end] = fish_pos();
        const double err = std::hypot(bob_x - fx_end, bob_y - fy_end);
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_TRUE(ar.cast_released);
        EXPECT_TRUE(err <= 22.0);
    }

    // Case B: 1080P 分辨率 + 假实线闪现注入，验证 v037 二次判定拦截假实线并精准居中命中。
    {
        petit::CoordMapper mapper(1920, 1080);
        const double s = mapper.scale();
        const double gain_1080 = petit::reticle_radial_gain_720(1080, petit::resolve_display_dpi(1080));
        petit::VisionBundle vision;
        vision.bobber.set_templates(make_minimal_tpl(), {});
        StepClock clock;
        PlantTouch hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        double bob_x = 640.0 * s;
        double bob_y = 320.0 * s;
        const double fx = 760.0 * s;
        const double fy = 260.0 * s;
        bool false_solid_fired = false;
        LambdaFrames frames([&](int) {
            bob_x += hw.pending_dx * gain_1080;
            bob_y += hw.pending_dy * gain_1080;
            hw.pending_dx = 0.0;
            hw.pending_dy = 0.0;
            return make_blank_frame(1920, 1080);
        });
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const double dist_720 = std::hypot(bob_x - fx, bob_y - fy) / s;
            const petit::Point bp{static_cast<int>(std::lround(bob_x)), static_cast<int>(std::lround(bob_y))};
            if (!false_solid_fired && dist_720 <= 65.0 && dist_720 > 26.0) {
                false_solid_fired = true;
                return make_ai_bobber(petit::BobberState::Hit, bp, 0.93, 0.03);
            }
            if (dist_720 <= 24.0) return make_ai_bobber(petit::BobberState::Hit, bp, 0.96, 0.02);
            return make_ai_bobber(petit::BobberState::Miss, bp, 0.05, 0.90);
        });
        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = static_cast<int>(std::lround(fx));
            f.cy = static_cast<int>(std::lround(fy));
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {static_cast<int>(std::lround(fx)), static_cast<int>(std::lround(fy))}, 0.26, 3.0,
            true, true, petit::OceanSide::None, false, {}, live_fish, std::nullopt,
            petit::CastStrategy::V037FastPrecise);
        const double err_720 = std::hypot(bob_x - fx, bob_y - fy) / s;
        EXPECT_TRUE(ar.hit_fish);
        EXPECT_TRUE(ar.cast_released);
        EXPECT_TRUE(err_720 <= 20.0);
    }
}

PETIT_TEST(v037_fast_precise_anisotropic_gain_and_release_centering) {
    struct PlantTouch final : public petit::ITouchBackend {
        petit::Point origin{};
        double cur_sx = 0.0;
        double cur_sy = 0.0;
        double pending_dx = 0.0;
        double pending_dy = 0.0;
        bool touch_down(int, int x, int y, int) override {
            origin = {x, y};
            cur_sx = 0.0;
            cur_sy = 0.0;
            pending_dx = 0.0;
            pending_dy = 0.0;
            return true;
        }
        bool touch_move(int, int x, int y, int) override {
            const double nx = static_cast<double>(x - origin.x);
            const double ny = static_cast<double>(y - origin.y);
            pending_dx += (nx - cur_sx);
            pending_dy += (ny - cur_sy);
            cur_sx = nx;
            cur_sy = ny;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    // 实机斜俯视角常见各向异性增益 (kx > ky) + L=1 帧管线延迟：8 方向全覆盖必须达到 100% 命中且低偏心。
    const double nom = petit::reticle_radial_gain_720(720, petit::resolve_display_dpi(720));
    const double true_kx = nom * 1.25;
    const double true_ky = nom * 0.80;
    const std::pair<double, double> offsets[] = {
        {130.0, 0.0},   {-130.0, 0.0},  {0.0, -105.0},  {0.0, 105.0},
        {110.0, -85.0}, {-110.0, -85.0}, {110.0, 85.0}, {-110.0, 85.0},
    };
    int hits = 0;
    double max_err = 0.0;
    for (const auto& [ox, oy] : offsets) {
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vision;
        vision.bobber.set_templates(make_minimal_tpl(), {});
        StepClock clock;
        PlantTouch hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        double bob_x = 640.0;
        double bob_y = 320.0;
        const double fx = bob_x + ox;
        const double fy = bob_y + oy;
        double delayed_dx = 0.0;
        double delayed_dy = 0.0;
        LambdaFrames frames([&](int) {
            bob_x += delayed_dx * true_kx;
            bob_y += delayed_dy * true_ky;
            delayed_dx = hw.pending_dx;
            delayed_dy = hw.pending_dy;
            hw.pending_dx = 0.0;
            hw.pending_dy = 0.0;
            return make_blank_frame(1280, 720);
        });
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const double d = std::hypot(bob_x - fx, bob_y - fy);
            const petit::Point bp{static_cast<int>(std::lround(bob_x)), static_cast<int>(std::lround(bob_y))};
            if (d <= 24.0) return make_ai_bobber(petit::BobberState::Hit, bp, 0.96, 0.02);
            return make_ai_bobber(petit::BobberState::Miss, bp, 0.05, 0.90);
        });
        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = static_cast<int>(std::lround(fx));
            f.cy = static_cast<int>(std::lround(fy));
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {static_cast<int>(std::lround(fx)), static_cast<int>(std::lround(fy))}, 0.26, 3.0,
            true, true, petit::OceanSide::None, false, {}, live_fish, std::nullopt,
            petit::CastStrategy::V037FastPrecise);
        const double err = std::hypot(bob_x - fx, bob_y - fy);
        if (ar.hit_fish && ar.cast_released && err <= 24.0) {
            ++hits;
        }
        max_err = std::max(max_err, err);
    }
    EXPECT_EQ(hits, 8);
    EXPECT_TRUE(max_err <= 16.0);
}

PETIT_TEST(V037EmptyWaterFastAbortUsesRealCancelZone) {
    // 回归：长按抛竿后全程未检出真实鱼影时，v037 即使距旧坐标 <= 90px 也应在 <2.0s 内快速取消，
    // 且必须滑至真机「✕」取消区 (1222,400)@720P 松手，绝不向空水抛钩。
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    struct TrackCancelTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> moves;
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            moves.push_back({x, y});
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) { return make_blank_frame(1280, 720); });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        return make_ai_bobber(petit::BobberState::Miss, {685, 233}, 0.02, 0.96);
    });
    auto empty_live_fish = [&](const petit::ImageView&) {
        return std::vector<petit::FishShadow>{};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const double t0 = clock.now_s();
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {686, 232}, 0.26, 8.0, true, true, petit::OceanSide::None, false, {},
        empty_live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    const double elapsed = clock.now_s() - t0;
    EXPECT_TRUE(ar.cancelled);
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(elapsed < 2.0);
    EXPECT_TRUE(!hw.moves.empty());
    EXPECT_EQ(hw.moves.back().x, 1218);
    EXPECT_EQ(hw.moves.back().y, 336);
}

PETIT_TEST(V037PreCastOccludedSolidHitReleases) {
    // 回归：实机 1 帧直达亮圈时，高亮实线白圈会遮挡鱼影导致 live_fish_detect_fn 返回空；
    // 只要在起手 2.2s 内于锁定目标 95px 内连续 2 帧确认稳定实线亮圈，应果断放行抛竿而非误触 stale_v037_abort。
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    struct DummyTouch final : public petit::ITouchBackend {
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) { return make_blank_frame(1280, 720); });
    int call_idx = 0;
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        ++call_idx;
        if (call_idx == 1) {
            return make_ai_bobber(petit::BobberState::Miss, {702, 238}, 0.02, 0.98);
        }
        return make_ai_bobber(petit::BobberState::Hit, {656, 231}, 0.96, 0.02);
    });
    auto occluded_live_fish = [&](const petit::ImageView&) {
        return std::vector<petit::FishShadow>{};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {666, 227}, 0.26, 5.5, true, true, petit::OceanSide::None, false, {},
        occluded_live_fish, std::make_pair(-73.0, 0.0), petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_FALSE(ar.cancelled);
    EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);
}

PETIT_TEST(V037OccludedTargetMicroSweepHitsShiftedFish) {
    // 回归：长按举竿镜头俯仰导致鱼影纵向偏移 ~14px 且白圈遮挡实时 ONNX 检鱼时，
    // v037 应触发 4 点十字微扫命中偏移鱼影并稳定放行，而非在 d_body<=19px 处停滞误撤。
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    double cur_bx = 680.0;
    double cur_by = 250.0;
    struct SimSweepTouch final : public petit::ITouchBackend {
        petit::Point origin;
        double& bx;
        double& by;
        double last_sx = 0.0;
        double last_sy = 0.0;
        SimSweepTouch(petit::Point o, double& x, double& y) : origin(o), bx(x), by(y) {}
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            bx += (sx - last_sx) * 1.0;
            by += (sy - last_sy) * 0.8;
            last_sx = sx;
            last_sy = sy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, cur_bx, cur_by);
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) { return make_blank_frame(1280, 720); });
    // 真实鱼影因长按举竿视角俯仰上移 14px 至 (680, 236)，命中半径 10px
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        const double d = std::hypot(cur_bx - 680.0, cur_by - 236.0);
        if (d <= 10.0) {
            return make_ai_bobber(petit::BobberState::Hit, pt, 0.96, 0.02);
        }
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.03, 0.95);
    });
    auto occluded_live_fish = [&](const petit::ImageView&) {
        return std::vector<petit::FishShadow>{};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {680, 250}, 0.26, 5.5, true, true, petit::OceanSide::None, false, {},
        occluded_live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_FALSE(ar.cancelled);
    EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);
}

PETIT_TEST(V037SeenFishNearMissMicroSweepHitsShiftedFish) {
    // 回归：首帧已见真实鱼影 (ever_saw_real_fish=true)，随后白圈贴近至 dist<=12px 但因俯仰偏移 14px 呈 Miss；
    // v037 应打破 dist<=12px 死等僵局，在 near_miss_streak>=3 触发 4 点十字微扫并命中放行。
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    double cur_bx = 862.0;
    double cur_by = 358.0;
    struct SimSweepTouch final : public petit::ITouchBackend {
        petit::Point origin;
        double& bx;
        double& by;
        double last_sx = 0.0;
        double last_sy = 0.0;
        SimSweepTouch(petit::Point o, double& x, double& y) : origin(o), bx(x), by(y) {}
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            bx += (sx - last_sx) * 1.0;
            by += (sy - last_sy) * 0.8;
            last_sx = sx;
            last_sy = sy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, cur_bx, cur_by);
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) { return make_blank_frame(1280, 720); });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        const double d = std::hypot(cur_bx - 864.0, cur_by - 344.0);
        if (d <= 10.0) {
            return make_ai_bobber(petit::BobberState::Hit, pt, 0.96, 0.02);
        }
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.02, 0.97);
    });
    int fish_calls = 0;
    auto one_shot_fish = [&](const petit::ImageView&) {
        ++fish_calls;
        if (fish_calls == 1) {
            petit::FishShadow fs{};
            fs.cx = 864;
            fs.cy = 358;
            fs.score = 0.85;
            return std::vector<petit::FishShadow>{fs};
        }
        return std::vector<petit::FishShadow>{};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {864, 358}, 0.26, 6.0, true, true, petit::OceanSide::None, false, {},
        one_shot_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    EXPECT_FALSE(ar.cancelled);
    EXPECT_EQ(ar.status, petit::AimCastStatus::HitCast);
}

PETIT_TEST(V037SeenFishVanishedNearMissFastAborts) {
    // 回归：首帧见鱼后鱼影消失、白圈在 dist=2px 处空等时，v037 应完成 4 点十字微扫后快速取消，
    // 不得拖满 8.0s 超时窗口。
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    double cur_bx = 862.0;
    double cur_by = 358.0;
    struct SimSweepTouch final : public petit::ITouchBackend {
        petit::Point origin;
        double& bx;
        double& by;
        double last_sx = 0.0;
        double last_sy = 0.0;
        SimSweepTouch(petit::Point o, double& x, double& y) : origin(o), bx(x), by(y) {}
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            bx += (sx - last_sx) * 1.0;
            by += (sy - last_sy) * 0.8;
            last_sx = sx;
            last_sy = sy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, cur_bx, cur_by);
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) { return make_blank_frame(1280, 720); });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
    });
    int fish_calls = 0;
    auto one_shot_fish = [&](const petit::ImageView&) {
        ++fish_calls;
        if (fish_calls == 1) {
            petit::FishShadow fs{};
            fs.cx = 864;
            fs.cy = 358;
            fs.score = 0.85;
            return std::vector<petit::FishShadow>{fs};
        }
        return std::vector<petit::FishShadow>{};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const double t0 = clock.now_s();
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {864, 358}, 0.26, 8.0, true, true, petit::OceanSide::None, false, {},
        one_shot_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    const double elapsed_s = clock.now_s() - t0;
    EXPECT_FALSE(ar.hit_fish);
    EXPECT_FALSE(ar.cast_released);
    EXPECT_TRUE(ar.cancelled);
    EXPECT_TRUE(elapsed_s < 4.5);
}

PETIT_TEST(V037ReachabilityPrecheckDoesNotAbortWhileInFlight) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision;
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    // 模拟实机首跳触及摇杆外环 + 1 帧渲染延迟（第 2 帧浮标仍在飞行中，第 3 帧抵达鱼身）
    double cur_bx = 936.0;
    double cur_by = 422.0;
    double pending_dx = 0.0;
    double pending_dy = 0.0;
    const int fish_x = 765;
    const int fish_y = 211;
    struct SimDelayedTouch final : public petit::ITouchBackend {
        petit::Point origin;
        double& pdx;
        double& pdy;
        double last_sx = 0.0;
        double last_sy = 0.0;
        SimDelayedTouch(petit::Point o, double& dx, double& dy) : origin(o), pdx(dx), pdy(dy) {}
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            // 实际高增益 2.5px/stick-px，在摇杆外环内完全可达目标 (-171, -211)
            pdx += (sx - last_sx) * 2.5;
            pdy += (sy - last_sy) * 2.5;
            last_sx = sx;
            last_sy = sy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, pending_dx, pending_dy);
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) {
        // 模拟 Shizuku 实机 260ms 帧间隔（超过旧 0.22s 过期阈值），且每帧仅落地 50% 在途位移
        clock.sleep_s(0.26);
        const double step_x = pending_dx * 0.55;
        const double step_y = pending_dy * 0.55;
        cur_bx += step_x;
        cur_by += step_y;
        pending_dx -= step_x;
        pending_dy -= step_y;
        return make_blank_frame(1280, 720);
    });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        const double d = std::hypot(cur_bx - fish_x, cur_by - fish_y);
        if (d <= 28.0) {
            return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
        }
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
    });
    auto steady_fish = [&](const petit::ImageView&) {
        petit::FishShadow fs{};
        fs.cx = fish_x;
        fs.cy = fish_y;
        fs.score = 0.85;
        return std::vector<petit::FishShadow>{fs};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {fish_x, fish_y}, 0.26, 6.0, true, true, petit::OceanSide::None, false, {},
        steady_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    EXPECT_FALSE(ar.clamped);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
}

PETIT_TEST(V037VelocityAlignedOccludedSweepCatchesMovingFish) {
    // 复现实机 Round 7 场景2：起手前测出鱼影向右游动 v=(51,-4)px/s，长按后检鱼暂时漏检；
    // 浮标抵达初始预测点附近仍未亮实线时，v037 应优先沿游动方向前探 (+28px/+54px) 追上真实鱼影并命中抛竿，
    // 而不应先做垂直十字微扫导致漏鱼取消。
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    const int init_fish_x = 562;
    const int init_fish_y = 217;
    // 真实鱼影已沿速度方向向右游出 ~42px 至 (604, 214)
    const int real_fish_x = 604;
    const int real_fish_y = 214;
    double cur_bx = 554.0;
    double cur_by = 291.0;

    struct MovingFishHw : petit::ITouchBackend {
        petit::Point origin;
        double& bx;
        double& by;
        double last_sx = 0.0;
        double last_sy = 0.0;
        MovingFishHw(petit::Point o, double& x, double& y) : origin(o), bx(x), by(y) {}
        bool touch_down(int, int, int, int = 1) override { last_sx = 0.0; last_sy = 0.0; return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            // 模拟画面上部低增益 ky=0.95, kx=1.2
            bx += (sx - last_sx) * 1.2;
            by += (sy - last_sy) * 0.95;
            last_sx = sx;
            last_sy = sy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, cur_bx, cur_by);
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.18);
        return make_blank_frame(1280, 720);
    });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        const double d = std::hypot(cur_bx - real_fish_x, cur_by - real_fish_y);
        if (d <= 22.0) {
            return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
        }
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
    });
    // 模拟长按瞄准期间鱼影被浮标/波光遮挡导致 live_fish_detect_fn 返回空
    auto occluded_fish = [&](const petit::ImageView&) {
        return std::vector<petit::FishShadow>{};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {init_fish_x, init_fish_y}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
        occluded_fish, std::make_pair(51.0, -4.0), petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
}

PETIT_TEST(V037OccludedCloseRangeHorizontalShiftCompletesFourStepSweep) {
    // 回归：长按瞄准后浮标贴近静态鱼影 (<=24px) 且白圈完全遮挡鱼影（live_fish_detect_fn 全程返回空），
    // 若真实命中区相对初检点横向偏移 +22px，前两步纵向微扫 (0,-24)/(0,+24) 不会命中，
    // 不能在仅完成 2 步微扫时提前空水误撤，应放行完整 4 步十字微扫并在横向微扫步命中放杆。
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    const int init_fish_x = 730;
    const int init_fish_y = 269;
    const int real_fish_x = 752;
    const int real_fish_y = 269;
    double cur_bx = 730.0;
    double cur_by = 285.0;

    struct OccludedShiftHw : petit::ITouchBackend {
        petit::Point origin;
        double& bx;
        double& by;
        double last_sx = 0.0;
        double last_sy = 0.0;
        OccludedShiftHw(petit::Point o, double& x, double& y) : origin(o), bx(x), by(y) {}
        bool touch_down(int, int, int, int = 1) override { last_sx = 0.0; last_sy = 0.0; return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            bx += (sx - last_sx) * 1.4;
            by += (sy - last_sy) * 1.1;
            last_sx = sx;
            last_sy = sy;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, cur_bx, cur_by);
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.18);
        return make_blank_frame(1280, 720);
    });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        const double d = std::hypot(cur_bx - real_fish_x, cur_by - real_fish_y);
        if (d <= 14.0) {
            return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
        }
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
    });
    auto occluded_fish = [&](const petit::ImageView&) {
        return std::vector<petit::FishShadow>{};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {init_fish_x, init_fish_y}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
        occluded_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
}

PETIT_TEST(V037CenteredSlowSolidHitSkipsRedundantVerifyFishDetect) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    constexpr int fish_x = 640;
    constexpr int fish_y = 290;

    struct StaticHitHw : petit::ITouchBackend {
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int, int, int = 1) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw;
    (void)cast_pt;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        return make_blank_frame(1280, 720);
    });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        return make_ai_bobber(petit::BobberState::Hit, petit::Point{fish_x + 6, fish_y - 4}, 0.99, 0.01);
    });
    int full_fish_calls = 0;
    auto live_fish = [&](const petit::ImageView&) {
        ++full_fish_calls;
        petit::FishShadow f{};
        f.cx = fish_x;
        f.cy = fish_y;
        f.score = 0.85;
        return std::vector<petit::FishShadow>{f};
    };
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {fish_x, fish_y}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
        live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    // 主循环 1 次检鱼 + verify_pass==0 命中快通道直接松手，不再重复全帧鱼影推理。
    EXPECT_EQ(full_fish_calls, 1);
}

PETIT_TEST(V037SessionGainPriorAcceleratesSecondCastOnAnisotropicDevice) {
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    const petit::Point cast_pt = mapper.cast_stick_center();

    auto run_cast = [&](int fish_x, int fish_y, int& out_moves) -> petit::AimCastOutcome {
        StepClock clock;
        double cur_bx = 640.0;
        double cur_by = 360.0;
        out_moves = 0;

        struct AnisoHw : petit::ITouchBackend {
            petit::Point origin;
            double& bx;
            double& by;
            int& moves;
            double last_sx = 0.0;
            double last_sy = 0.0;
            AnisoHw(petit::Point o, double& x, double& y, int& m) : origin(o), bx(x), by(y), moves(m) {}
            bool touch_down(int, int, int, int = 1) override { last_sx = 0.0; last_sy = 0.0; return true; }
            bool touch_move(int, int x, int y, int = 1) override {
                const double sx = static_cast<double>(x - origin.x);
                const double sy = static_cast<double>(y - origin.y);
                // 模拟真机 720P 虚拟屏各向异性增益：kx=1.25, ky=1.05（显著低于标称 1.72）
                bx += (sx - last_sx) * 1.25;
                by += (sy - last_sy) * 1.05;
                last_sx = sx;
                last_sy = sy;
                ++moves;
                return true;
            }
            bool touch_up(int) override { return true; }
            bool click(int, int, int = 0, int = 1) override { return true; }
            bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        } hw(cast_pt, cur_bx, cur_by, out_moves);

        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            return make_blank_frame(1280, 720);
        });
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
            const double d = std::hypot(cur_bx - fish_x, cur_by - fish_y);
            if (d <= 22.0) {
                return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
            }
            return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
        });
        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = fish_x;
            f.cy = fish_y;
            f.score = 0.85;
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        return petit::aim_and_cast_reticle_guarded(
            ctx, {fish_x, fish_y}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
            live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    };

    int moves1 = 0;
    const auto r1 = run_cast(730, 270, moves1);
    EXPECT_TRUE(r1.hit_fish);
    EXPECT_TRUE(r1.cast_released);

    int moves2 = 0;
    const auto r2 = run_cast(550, 270, moves2);
    EXPECT_TRUE(r2.hit_fish);
    EXPECT_TRUE(r2.cast_released);
    // 第 2 竿继承本机各向异性会话先验，单次首跳（含 3 段拖曳唤醒微斜坡）即命中，且步数严格少于冷启动首竿。
    EXPECT_TRUE(moves2 <= 3);
    EXPECT_TRUE(moves2 < moves1);
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
}

PETIT_TEST(V037EndToEndLowYGainCommitsWithoutFallbackTo250) {
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    const petit::Point cast_pt = mapper.cast_stick_center();

    // 验证 compute_mobile_flick_stick_target 对真机低纵轴增益 ky=0.65 不再误回退至 2.5
    const auto flick_low_y = petit::compute_mobile_flick_stick_target(0.0, 0.0, 0.0, -65.0, 1.25, 0.65, true);
    EXPECT_TRUE(flick_low_y.next_sy <= -95.0);

    auto run_low_y_cast = [&](int fish_x, int fish_y, int& out_moves) -> petit::AimCastOutcome {
        StepClock clock;
        double cur_bx = 640.0;
        double cur_by = 340.0;
        out_moves = 0;

        struct LowYHw : petit::ITouchBackend {
            petit::Point origin;
            double& bx;
            double& by;
            int& moves;
            double last_sx = 0.0;
            double last_sy = 0.0;
            LowYHw(petit::Point o, double& x, double& y, int& m) : origin(o), bx(x), by(y), moves(m) {}
            bool touch_down(int, int, int, int = 1) override { last_sx = 0.0; last_sy = 0.0; return true; }
            bool touch_move(int, int x, int y, int = 1) override {
                const double sx = static_cast<double>(x - origin.x);
                const double sy = static_cast<double>(y - origin.y);
                // 模拟真机 RMX3888 720P 虚拟屏实测低纵轴增益 kx=1.20, ky=0.65
                bx += (sx - last_sx) * 1.20;
                by += (sy - last_sy) * 0.65;
                last_sx = sx;
                last_sy = sy;
                ++moves;
                return true;
            }
            bool touch_up(int) override { return true; }
            bool click(int, int, int = 0, int = 1) override { return true; }
            bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        } hw(cast_pt, cur_bx, cur_by, out_moves);

        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            return make_blank_frame(1280, 720);
        });
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
            const double d = std::hypot(cur_bx - fish_x, cur_by - fish_y);
            if (d <= 20.0) {
                return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
            }
            return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
        });
        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = fish_x;
            f.cy = fish_y;
            f.score = 0.85;
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        return petit::aim_and_cast_reticle_guarded(
            ctx, {fish_x, fish_y}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
            live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    };

    int m1 = 0;
    const auto r1 = run_low_y_cast(690, 285, m1);
    EXPECT_TRUE(r1.hit_fish);
    EXPECT_TRUE(r1.cast_released);

    int m2 = 0;
    const auto r2 = run_low_y_cast(590, 285, m2);
    EXPECT_TRUE(r2.hit_fish);
    EXPECT_TRUE(r2.cast_released);
    // 第 2 竿继承端到端提交的 ky=0.65 先验，单次首跳（含 3 段微斜坡）即命中。
    EXPECT_TRUE(m2 <= 3);
    EXPECT_TRUE(m2 < m1);
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
}

PETIT_TEST(V037FirstJumpEmitsDragRampToAvoidUnityBeginDragFreeze) {
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    const petit::Point cast_pt = mapper.cast_stick_center();

    StepClock clock;
    double cur_bx = 640.0;
    double cur_by = 340.0;
    int move_count = 0;

    // 模拟 Unity UI IBeginDragHandler：touch_down 后的第 1 次 ACTION_MOVE 仅唤醒拖曳，不移动准星；
    // 只有第 2 次及之后的 ACTION_MOVE (OnDrag) 才会按摇杆位置驱动准星。
    struct UnityBeginDragHw : petit::ITouchBackend {
        petit::Point origin;
        double& bx;
        double& by;
        int& moves;
        bool drag_started = false;
        UnityBeginDragHw(petit::Point o, double& x, double& y, int& m) : origin(o), bx(x), by(y), moves(m) {}
        bool touch_down(int, int, int, int = 1) override { drag_started = false; return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            ++moves;
            if (!drag_started) {
                drag_started = true;
                return true; // 模拟 OnBeginDrag 吞掉首包位移
            }
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            bx = 640.0 + sx * 1.72;
            by = 340.0 + sy * 1.72;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, cur_bx, cur_by, move_count);

    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        return make_blank_frame(1280, 720);
    });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        const double d = std::hypot(cur_bx - 790.0, cur_by - 340.0);
        if (d <= 25.0) {
            return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
        }
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
    });
    auto live_fish = [&](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = 790;
        f.cy = 340;
        f.score = 0.85;
        return std::vector<petit::FishShadow>{f};
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;

    const double t0 = clock.now_s();
    const auto r = petit::aim_and_cast_reticle_guarded(
        ctx, {790, 340}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
        live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    const double elapsed_s = clock.now_s() - t0;

    EXPECT_TRUE(r.hit_fish);
    EXPECT_TRUE(r.cast_released);
    // 3 段微斜坡确保首跳即穿过 OnBeginDrag + OnDrag，无 620ms 卡死冻结。
    EXPECT_TRUE(move_count >= 3);
    EXPECT_TRUE(elapsed_s < 0.70);
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
}

PETIT_TEST(V037ArgmaxSolidAt50PctEntersVerifyAndReleasesFast) {
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});

    StepClock clock;
    RecordingTouch hw;
    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    int frames_read = 0;
    LambdaFrames frames([&](int) {
        ++frames_read;
        clock.sleep_s(0.05);
        return make_blank_frame(1280, 720);
    });
    // 模拟强反光水面下居中实线置信度 52%（argmax=Solid, p_miss=0.30）：v037 应直接进入复核并在第 2 帧秒放。
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        return make_ai_bobber(petit::BobberState::Hit, {640, 300}, 0.52, 0.30);
    });
    auto live_fish = [&](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = 640;
        f.cy = 300;
        f.score = 0.85;
        return std::vector<petit::FishShadow>{f};
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;

    const auto r = petit::aim_and_cast_reticle_guarded(
        ctx, {640, 300}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
        live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);

    EXPECT_TRUE(r.hit_fish);
    EXPECT_TRUE(r.cast_released);
    EXPECT_TRUE(frames_read <= 3);
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
}

PETIT_TEST(V037SessionGainPriorRejectsPoisonedLowXGain) {
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    const petit::Point cast_pt = mapper.cast_stick_center();

    // 第 1 竿模拟岸边隐式限位导致实测 kx=0.75（被压缩），不应毒化会话 X 轴先验；
    // 第 2 竿正常 kx=1.72 场景不应出现 2x 过冲。
    auto run_cast = [&](int fish_x, int fish_y, double sim_kx, double& out_max_x) -> petit::AimCastOutcome {
        StepClock clock;
        double cur_bx = 640.0;
        double cur_by = 340.0;
        out_max_x = cur_bx;

        struct ClampHw : petit::ITouchBackend {
            petit::Point origin;
            double sim_kx;
            double& bx;
            double& by;
            double& max_x;
            double last_sx = 0.0;
            double last_sy = 0.0;
            ClampHw(petit::Point o, double kx, double& x, double& y, double& mx)
                : origin(o), sim_kx(kx), bx(x), by(y), max_x(mx) {}
            bool touch_down(int, int, int, int = 1) override { last_sx = 0.0; last_sy = 0.0; return true; }
            bool touch_move(int, int x, int y, int = 1) override {
                const double sx = static_cast<double>(x - origin.x);
                const double sy = static_cast<double>(y - origin.y);
                bx += (sx - last_sx) * sim_kx;
                by += (sy - last_sy) * 1.0;
                if (bx > max_x) max_x = bx;
                last_sx = sx;
                last_sy = sy;
                return true;
            }
            bool touch_up(int) override { return true; }
            bool click(int, int, int = 0, int = 1) override { return true; }
            bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        } hw(cast_pt, sim_kx, cur_bx, cur_by, out_max_x);

        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            return make_blank_frame(1280, 720);
        });
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
            const double d = std::hypot(cur_bx - fish_x, cur_by - fish_y);
            if (d <= 22.0) {
                return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
            }
            return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
        });
        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = fish_x;
            f.cy = fish_y;
            f.score = 0.85;
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        return petit::aim_and_cast_reticle_guarded(
            ctx, {fish_x, fish_y}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
            live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    };

    double max_x1 = 0.0;
    const auto r1 = run_cast(700, 340, 0.75, max_x1);
    EXPECT_TRUE(r1.hit_fish);

    double max_x2 = 0.0;
    const auto r2 = run_cast(740, 340, 1.72, max_x2);
    EXPECT_TRUE(r2.hit_fish);
    // 若 kx=0.75 被错误写入先验，第 2 竿首跳将冲到 ~840px（过冲 100px）；被拦截后过冲应 < 35px。
    EXPECT_TRUE(max_x2 < 775.0);
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
}

PETIT_TEST(V037SessionGainPriorRejectsInflatedHighGain) {
    // Round 34 回归：异常高增益尖峰（如 2.40，高于 1.15*default_gain）不得灌入会话中位数窗口，
    // 否则下一竿首跳将被压成 50% 严重欠冲导致超时取消。
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    const petit::Point cast_pt = mapper.cast_stick_center();

    auto run_cast = [&](int fish_x, int fish_y, double sim_kx, double& out_first_x) {
        StepClock clock;
        double cur_bx = 640.0;
        double cur_by = 340.0;
        out_first_x = cur_bx;
        struct Hw final : petit::ITouchBackend {
            petit::Point origin;
            double sim_kx;
            double& bx;
            double& by;
            double& first_x;
            int moves_seen = 0;
            double last_sx = 0.0;
            double last_sy = 0.0;
            Hw(petit::Point o, double kx, double& x, double& y, double& fx)
                : origin(o), sim_kx(kx), bx(x), by(y), first_x(fx) {}
            bool touch_down(int, int, int, int = 1) override { last_sx = 0.0; last_sy = 0.0; moves_seen = 0; return true; }
            bool touch_move(int, int x, int y, int = 1) override {
                const double sx = static_cast<double>(x - origin.x);
                const double sy = static_cast<double>(y - origin.y);
                bx += (sx - last_sx) * sim_kx;
                by += (sy - last_sy) * 1.0;
                ++moves_seen;
                // 首跳为 3 段 drag ramp，第 3 次 move 即首跳完整落点。
                if (moves_seen == 3) {
                    first_x = bx;
                }
                last_sx = sx;
                last_sy = sy;
                return true;
            }
            bool touch_up(int) override { return true; }
            bool click(int, int, int = 0, int = 1) override { return true; }
            bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        } hw(cast_pt, sim_kx, cur_bx, cur_by, out_first_x);

        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrames frames([&](int) {
            clock.sleep_s(0.05);
            return make_blank_frame(1280, 720);
        });
        ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                                  std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
            const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
            const double d = std::hypot(cur_bx - fish_x, cur_by - fish_y);
            if (d <= 22.0) {
                return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
            }
            return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
        });
        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = fish_x;
            f.cy = fish_y;
            f.score = 0.85;
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vision;
        return petit::aim_and_cast_reticle_guarded(
            ctx, {fish_x, fish_y}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
            live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    };

    double first_x1 = 0.0;
    const auto r1 = run_cast(760, 340, 2.40, first_x1);
    EXPECT_TRUE(r1.hit_fish);

    double first_x2 = 0.0;
    const auto r2 = run_cast(780, 340, 1.35, first_x2);
    EXPECT_TRUE(r2.hit_fish);
    // 若 2.40 被钳位写入 2.16，第 2 竿首跳只会推 ~60px -> 实机移动仅 ~81px（严重欠冲）；
    // 拒收异常高增益后应沿用标称增益 1.72 推动 ~75px，首跳到达 >= 715px。
    EXPECT_TRUE(first_x2 >= 715.0);
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
}

PETIT_TEST(V037BodyTurnSettleAndNearDeadzoneBackstepRecovery) {
    // 1. V037FastPrecise 面向微步必须有足够摇杆幅度、持续时间与转身动画等待，
    //    避免角色转身延迟导致抛竿时仍背对水面。
    const auto prof = petit::resolve_cast_strategy_profile(petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(prof.face_step_mag >= 0.80);
    EXPECT_TRUE(prof.face_step_dur_s >= 0.12);
    EXPECT_TRUE(prof.face_step_big_turn_dur_s >= 0.15);
    EXPECT_TRUE(prof.face_settle_s >= 0.12);

    // 2. 近距盲区（d < 145px）后退一步后必须留出停稳缓冲 + 足够长的 180° 回头推杆 + 转身动画 settle。
    {
        StepClock clock;
        struct NoopTouch final : petit::ITouchBackend {
            bool touch_down(int, int, int, int = 1) override { return true; }
            bool touch_move(int, int, int, int = 1) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int = 0, int = 1) override { return true; }
            bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        } hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.mapper = &mapper;

        const double t0 = clock.now_s();
        const auto pa = petit::ensure_body_facing_fish_before_cast(
            ctx, stick, {640, 320}, 0.0, false, /*adjust_too_close_sector=*/true);
        const double elapsed = clock.now_s() - t0;
        EXPECT_TRUE(pa.stepped_back_from_near_deadzone);
        EXPECT_TRUE(pa.aligned_pushed);
        EXPECT_TRUE(pa.push_duration_s >= 0.18 - 1e-6);
        EXPECT_TRUE(elapsed >= 0.50);
    }

    // 3. 强对齐（force_align）保留 kCastPreAlignMaxPushS 推杆时长，同时等待足够转身动画 settle。
    {
        StepClock clock;
        struct NoopTouch final : petit::ITouchBackend {
            bool touch_down(int, int, int, int = 1) override { return true; }
            bool touch_move(int, int, int, int = 1) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int = 0, int = 1) override { return true; }
            bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
        } hw;
        petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VirtualJoystick stick(guard, mapper, clock);
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.mapper = &mapper;

        const double t0 = clock.now_s();
        const auto pa = petit::ensure_body_facing_fish_before_cast(
            ctx, stick, {640, 260}, 0.0, /*mid_oblique_pitch=*/false,
            /*adjust_too_close_sector=*/false, /*force_align=*/true);
        const double elapsed = clock.now_s() - t0;
        EXPECT_TRUE(pa.aligned_pushed);
        EXPECT_TRUE(std::abs(pa.push_duration_s - petit::kCastPreAlignMaxPushS) < 1e-6);
        EXPECT_TRUE(elapsed >= petit::kCastPreAlignMaxPushS + 0.15);
    }
}

PETIT_TEST(V037SecondaryVerifyLeadsMovingFishAndPreservesVelocity) {
    // 1. 极短帧间隔 (<25ms) 观测不得覆写 last_x_ 导致下一帧测速截半。
    {
        petit::FishTrajectoryTracker tr;
        tr.reset(0.0, 100.0, 200.0, 1.0);
        tr.observe(0.02, 102.0, 200.0, 1.0);
        tr.observe(0.04, 104.0, 200.0, 1.0);
        tr.observe(0.08, 108.0, 200.0, 1.0);
        EXPECT_TRUE(tr.vx() >= 90.0);
    }

    // 2. 移动鱼影 (+90 px/s，无 initial_fish_velocity) 在首帧即擦边亮实线进入二次判定时：
    //    - first_live_snap 必须从 hold_s 位移测出速度，禁止被 verify_pass==0 误当静止鱼直接松手；
    //    - 二次判定必须沿鱼游方向做轨迹前瞻收心，松手落点显著超前于初始滞后位置。
    petit::detail::reset_reticle_aim_calib_for_test(1.72, 1.72, 0);
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vision{};
    vision.bobber.set_templates(make_minimal_tpl(), {});
    StepClock clock;
    const petit::Point cast_pt = mapper.cast_stick_center();
    double cur_bx = 656.0;
    double cur_by = 290.0;
    int move_count = 0;

    struct MovingLeadHw final : petit::ITouchBackend {
        petit::Point origin;
        double& bx;
        double& by;
        int& moves;
        double last_sx = 0.0;
        double last_sy = 0.0;
        MovingLeadHw(petit::Point o, double& x, double& y, int& m) : origin(o), bx(x), by(y), moves(m) {}
        bool touch_down(int, int, int, int = 1) override { return true; }
        bool touch_move(int, int x, int y, int = 1) override {
            const double sx = static_cast<double>(x - origin.x);
            const double sy = static_cast<double>(y - origin.y);
            bx += (sx - last_sx) * 1.72;
            by += (sy - last_sy) * 1.72;
            last_sx = sx;
            last_sy = sy;
            ++moves;
            return true;
        }
        bool touch_up(int) override { return true; }
        bool click(int, int, int = 0, int = 1) override { return true; }
        bool swipe(int, int, int, int, int, int = 0, int = 1) override { return true; }
    } hw(cast_pt, cur_bx, cur_by, move_count);

    petit::TouchGuard guard(hw, petit::capability_for_backend(petit::BackendMode::Shizuku));
    auto fish_x_at = [](double t_s) {
        return 640.0 + 90.0 * std::min(t_s, 0.55);
    };
    LambdaFrames frames([&](int) {
        clock.sleep_s(0.05);
        return make_blank_frame(1280, 720);
    });
    ScopedBobberHook hook([&](const petit::ImageView&, const petit::CoordMapper&,
                              std::optional<petit::Point>, const petit::ReticleClassifierAI*) {
        const double fx = fish_x_at(clock.now_s());
        const petit::Point pt{static_cast<int>(std::lround(cur_bx)), static_cast<int>(std::lround(cur_by))};
        const double d = std::hypot(cur_bx - fx, cur_by - 290.0);
        if (d <= 32.0) {
            return make_ai_bobber(petit::BobberState::Hit, pt, 0.99, 0.01);
        }
        return make_ai_bobber(petit::BobberState::Miss, pt, 0.01, 0.99);
    });
    auto live_fish = [&](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = static_cast<int>(std::lround(fish_x_at(clock.now_s())));
        f.cy = 290;
        f.score = 0.85;
        return std::vector<petit::FishShadow>{f};
    };

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vision;
    const auto ar = petit::aim_and_cast_reticle_guarded(
        ctx, {640, 290}, 0.18, 6.0, true, true, petit::OceanSide::None, false, {},
        live_fish, std::nullopt, petit::CastStrategy::V037FastPrecise);
    EXPECT_TRUE(ar.hit_fish);
    EXPECT_TRUE(ar.cast_released);
    // 必须触发二次轨迹前瞻收心（move_count >= 1），且松手落点显著超前于首帧初始浮标位 656px。
    EXPECT_TRUE(move_count >= 1);
    EXPECT_TRUE(ar.final_bobber.x >= 675);
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
            std::cout << "[PASS] " << tc.name << "\n";
        } catch (const std::exception& e) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
