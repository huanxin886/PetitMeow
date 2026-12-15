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
#include "petit/water_vision.hpp"

namespace petit::detail {
using BobberDetectHookFn =
    std::function<BobberHit(const ImageView&, const CoordMapper&, std::optional<Point>, const ReticleClassifierAI*)>;
void set_bobber_detect_test_hook(BobberDetectHookFn hook);
void reset_reticle_aim_calib_for_test(double kx = 2.5, double ky = 2.5, int n = 0);
std::tuple<double, double, int> get_reticle_aim_calib_for_test();
int get_flick_overshoots_for_test();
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
