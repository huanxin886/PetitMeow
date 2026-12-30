#include "petit/six_pond.hpp"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/fishing_tuning_profile.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "tasks/fishing/six_pond/six_pond_internal.hpp"

namespace {

int g_failures = 0;

void expect_true(bool cond, const char* msg, int line) {
    if (!cond) {
        std::cerr << "[FAIL] line " << line << ": " << msg << "\n";
        ++g_failures;
    }
}

#define EXPECT_TRUE(cond) expect_true((cond), #cond, __LINE__)

struct ScopedTempDir {
    std::filesystem::path dir;
    explicit ScopedTempDir(const std::string& tag) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        dir = std::filesystem::temp_directory_path() / ("petit_six_pond_" + tag + "_" + std::to_string(tick));
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
    }
    ~ScopedTempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

std::filesystem::path repo_resource_dir() {
    if (const char* env = std::getenv("PETIT_REPO_RESOURCE_DIR"); env != nullptr && env[0] != '\0') {
        return std::filesystem::path(env);
    }
    return std::filesystem::current_path() / "resource" / "resource";
}

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override {
        if (std::isfinite(seconds) && seconds > 0.0) {
            now_ += seconds;
        }
    }
    void set_now(double t) { now_ = t; }

private:
    double now_ = 100.0;
};

class RecordingTouchBackend final : public petit::ITouchBackend {
public:
    int total_calls = 0;
    int downs = 0;
    int moves = 0;
    int ups = 0;
    int clicks = 0;
    int swipes = 0;

    bool touch_down(int, int, int, int) override {
        ++total_calls;
        ++downs;
        return true;
    }
    bool touch_move(int, int, int, int) override {
        ++total_calls;
        ++moves;
        return true;
    }
    bool touch_up(int) override {
        ++total_calls;
        ++ups;
        return true;
    }
    bool click(int, int, int, int) override {
        ++total_calls;
        ++clicks;
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++total_calls;
        ++swipes;
        return true;
    }
};

class SequenceFrameSource final : public petit::IFrameSource {
public:
    std::vector<petit::Image> frames;
    int captures = 0;
    std::function<void(int)> on_capture;

    petit::Result<petit::Image> capture() override {
        ++captures;
        if (on_capture) {
            on_capture(captures);
        }
        if (frames.empty()) {
            return petit::Result<petit::Image>::failure("no_frames");
        }
        const std::size_t idx = std::min<std::size_t>(static_cast<std::size_t>(captures - 1), frames.size() - 1u);
        return petit::Result<petit::Image>::success(frames[idx].clone());
    }
};

class FakeHudProbe final : public petit::IHudProbe {
public:
    bool idle = true;
    bool rod = true;

    bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return rod; }
};

// 1. 标定表资产加载、数值校验、缩放与 overrides 覆盖测试
void test_seed_loading_validation_and_override() {
    ScopedTempDir ov("seed_ov");
    const auto res_root = repo_resource_dir();
    petit::ResourceResolver resolver(res_root, ov.dir);
    petit::six_pond::SixPondCalibrationStore store(&resolver);

    std::array<petit::six_pond::SixPondFlickSeed, 3> seeds{};
    for (int p = 1; p <= 3; ++p) {
        const auto res = store.load_seed(p);
        EXPECT_TRUE(res.ok());
        if (!res.ok()) {
            std::cerr << "load_seed(" << p << ") error: " << res.error << "\n";
            continue;
        }
        seeds[static_cast<std::size_t>(p - 1)] = res.value;
        EXPECT_TRUE(res.value.validate());
        EXPECT_TRUE(res.value.x.gain(0.0) > 1.0 && res.value.x.gain(0.0) < 20.0);
        EXPECT_TRUE(res.value.y.gain(0.0) > 1.0 && res.value.y.gain(0.0) < 20.0);
        EXPECT_TRUE(std::isfinite(res.value.x.coupling()));
    }
    // 三池默认响应表应各不相同
    EXPECT_TRUE(std::abs(seeds[0].x.b - seeds[1].x.b) > 1e-4);
    EXPECT_TRUE(std::abs(seeds[1].y.b - seeds[2].y.b) > 1e-4);

    // 缩放不变量校验：响应 b 除 scale 后 gain(0) 成比例放大
    const double gx_orig = seeds[0].x.gain(0.0);
    const double gy_orig = seeds[0].y.gain(0.0);
    const auto scaled = seeds[0].scaled_by(1.25, 0.80);
    EXPECT_TRUE(scaled.validate());
    EXPECT_TRUE(std::abs(scaled.x.gain(0.0) / gx_orig - 1.25) < 1e-6);
    EXPECT_TRUE(std::abs(scaled.y.gain(0.0) / gy_orig - 0.80) < 1e-6);

    // 非法池号拒绝
    EXPECT_TRUE(!store.load_seed(0).ok());
    EXPECT_TRUE(!store.load_seed(4).ok());

    // 非法 JSON / 破坏半正定 / 缺字段拒绝
    EXPECT_TRUE(!petit::six_pond::SixPondFlickSeed::from_json("{}").ok());
    EXPECT_TRUE(!petit::six_pond::SixPondFlickSeed::from_json(
                    R"({"version":4,"observer":"fish_relative_v1","model":"response_affine_xy_v1","mode":"pond","content_size":[1280,720],"x":{},"y":{}})")
                     .ok());
    auto bad_seed = seeds[0];
    bad_seed.y.x_second = 1.0; // vertical 轴禁止非零 x_second
    EXPECT_TRUE(!bad_seed.validate());

    // overrides 覆盖层优先于内置资产
    const auto ov_file = ov.dir / "data" / "six_pond" / "flick_v16_pool1_1280x720.json";
    std::filesystem::create_directories(ov_file.parent_path());
    {
        std::ofstream ofs(ov_file, std::ios::binary);
        ofs << R"({"version": 5, "observer": "fish_relative_v1", "model": "response_affine_xy_v1", "mode": "pond", "content_size": [1280, 720], "x": {"weight": 100.0, "weight_sq": 50.0, "az": 0.5, "azz": 0.05, "b": 20.0, "bz": 0.1, "residual_scale": 0.01, "accepted_casts": 500, "x_second": 5.0}, "y": {"weight": 100.0, "weight_sq": 50.0, "az": 5.0, "azz": 1.0, "b": 15.0, "bz": 1.0, "residual_scale": 0.01, "accepted_casts": 500, "x_second": 0.0}})";
    }
    const auto overridden = store.load_seed(1);
    EXPECT_TRUE(overridden.ok());
    EXPECT_TRUE(std::abs(overridden.value.x.b - 20.0) < 1e-6);
}

// 2. 默认参数解析与策略映射测试
void test_default_config_and_parsing() {
    using namespace petit::six_pond;
    const auto def = SixPondFishingConfig::from_json("");
    EXPECT_TRUE(def.error.empty());
    EXPECT_TRUE(def.cast_strategy == petit::CastStrategy::V040Adaptive);
    EXPECT_TRUE(def.laps == 0);
    EXPECT_TRUE(def.max_catches == 0);
    EXPECT_TRUE(!def.route_only);
    EXPECT_TRUE(def.auto_eat);
    EXPECT_TRUE(def.travel_food);
    EXPECT_TRUE(def.fast_aim);
    EXPECT_TRUE(def.fast_bite);
    EXPECT_TRUE(std::abs(def.bite_timeout_s - 20.0) < 1e-9);
    EXPECT_TRUE(std::abs(def.reel_timeout_s - 60.0) < 1e-9);
    EXPECT_TRUE(def.max_stalled_retries == 5);
    EXPECT_TRUE(def.target_quality == "all");

    // 兼容上游参数键与越界裁剪
    const auto parsed = SixPondFishingConfig::from_json(R"({
        "laps": "3",
        "max_catches": 999,
        "cast_strategy": "predictive_flick",
        "target_quality": "GOLD_ONLY",
        "bite_timeout_s": 2.0,
        "reel_timeout_s": 999.0,
        "auto_eat": false,
        "travel_food": false,
        "fast_bite": false,
        "six_debug": true
    })");
    EXPECT_TRUE(parsed.error.empty());
    EXPECT_TRUE(parsed.laps == 3);
    EXPECT_TRUE(parsed.effective_max_catches() == 500);
    EXPECT_TRUE(parsed.cast_strategy == petit::CastStrategy::FlickCast);
    EXPECT_TRUE(parsed.target_quality == "gold_only");
    EXPECT_TRUE(std::abs(parsed.bite_timeout_s - 8.0) < 1e-9);
    EXPECT_TRUE(std::abs(parsed.reel_timeout_s - 120.0) < 1e-9);
    EXPECT_TRUE(!parsed.auto_eat && !parsed.travel_food && !parsed.fast_bite && parsed.six_debug);

    // route_only 强制 1 圈、不限钓获
    const auto route_only = SixPondFishingConfig::from_json(R"({"route_only": true, "laps": 0, "max_catches": 50})");
    EXPECT_TRUE(route_only.effective_laps() == 1);
    EXPECT_TRUE(route_only.effective_max_catches() == 0);

    // 非法 JSON 显式报错
    EXPECT_TRUE(!SixPondFishingConfig::from_json("not_json").error.empty());
    EXPECT_TRUE(!SixPondFishingConfig::from_json("[1,2,3]").error.empty());

    // 校准模式解析与站位门控
    const auto cal_def = SixPondCalibrateConfig::from_json("{}");
    EXPECT_TRUE(cal_def.error.empty());
    EXPECT_TRUE(cal_def.mode == SixPondCalibrateMode::AutoAll);
    EXPECT_TRUE(!SixPondCalibrateConfig::from_json(R"({"calibration":"unknown_mode"})").error.empty());

    std::string err;
    const auto p_auto_a1 = usable_calibration_pools(SixPondCalibrateMode::AutoAll, kSixPondRoute[0], &err);
    EXPECT_TRUE(err.empty() && p_auto_a1 == std::vector<int>({3, 2, 1}));
    const auto p_auto_a2 = usable_calibration_pools(SixPondCalibrateMode::AutoAll, kSixPondRoute[1], &err);
    EXPECT_TRUE(p_auto_a2.empty() && !err.empty());
    const auto p_pool1_a1 = usable_calibration_pools(SixPondCalibrateMode::Pool1, kSixPondRoute[0], &err);
    EXPECT_TRUE(p_pool1_a1.empty() && !err.empty());
    const auto p_pool1_a2 = usable_calibration_pools(SixPondCalibrateMode::Pool1, kSixPondRoute[1], &err);
    EXPECT_TRUE(err.empty() && p_pool1_a2 == std::vector<int>({1}));
    const auto p_both_a1 = usable_calibration_pools(SixPondCalibrateMode::Both, kSixPondRoute[0], &err);
    EXPECT_TRUE(err.empty() && p_both_a1 == std::vector<int>({3, 2}));
    const auto p_cam = usable_calibration_pools(SixPondCalibrateMode::Camera, kSixPondRoute[1], &err);
    EXPECT_TRUE(err.empty() && p_cam.empty());
}

// 3. 校准写回路径安全校验（防路径穿越 / 前缀碰撞 / 符号链接 / 坏数据保留原文件）
void test_calibration_path_security_and_atomic_save() {
    using namespace petit::six_pond;
    ScopedTempDir tmp("path_sec");
    const auto allowed = tmp.dir / "overrides";
    const auto evil_prefix = tmp.dir / "overrides_evil";
    std::filesystem::create_directories(allowed / "data" / "six_pond");
    std::filesystem::create_directories(evil_prefix);

    std::string reason;
    // 合法子树路径通过
    EXPECT_TRUE(is_safe_profile_write_path(allowed, allowed / "data" / "six_pond" / "device_profile_1280x720.json", &reason));
    // 路径穿越 .. 必须拒绝
    EXPECT_TRUE(!is_safe_profile_write_path(allowed, allowed / "data" / ".." / ".." / "escape.json", &reason));
    EXPECT_TRUE(reason == "dotdot_segment_forbidden");
    // 前缀碰撞目录必须拒绝
    EXPECT_TRUE(!is_safe_profile_write_path(allowed, evil_prefix / "device_profile_1280x720.json", &reason));
    EXPECT_TRUE(reason == "escapes_allowed_root");
    // 目标等于根本身必须拒绝
    EXPECT_TRUE(!is_safe_profile_write_path(allowed, allowed, &reason));
    // 空路径必须拒绝
    EXPECT_TRUE(!is_safe_profile_write_path({}, allowed / "x.json", &reason));

    // 若运行环境具备符号链接权限，实测符号链接逃逸拦截
    {
        std::error_code ec;
        const auto link_dir = allowed / "data" / "six_pond_link";
        std::filesystem::create_directory_symlink(evil_prefix, link_dir, ec);
        if (!ec) {
            std::string sym_reason;
            EXPECT_TRUE(!is_safe_profile_write_path(allowed, link_dir / "device_profile_1280x720.json", &sym_reason));
            EXPECT_TRUE(sym_reason == "symlink_component_detected");
        }
    }

    // 正常原子写入 + 坏数据写回时原文件逐字节保留
    SixPondCalibrationStore store(nullptr, allowed);
    SixPondDeviceProfile good{};
    good.version = 2;
    good.width = 1280;
    good.height = 720;
    good.ppd = 4.65;
    good.pools[1] = SixPondPoolScale{1.05, 0.95, "0123456789ab"};
    const auto saved = store.save_profile(good);
    EXPECT_TRUE(saved.ok());

    const auto profile_path = store.resolve_profile_path(1280, 720);
    EXPECT_TRUE(profile_path.has_value() && std::filesystem::exists(*profile_path));
    std::string before_bytes;
    {
        std::ifstream ifs(*profile_path, std::ios::binary);
        std::ostringstream oss;
        oss << ifs.rdbuf();
        before_bytes = oss.str();
    }

    // 非法 NaN ppd 必须被拒绝且不破坏原文件
    SixPondDeviceProfile bad_nan = good;
    bad_nan.ppd = std::numeric_limits<double>::quiet_NaN();
    EXPECT_TRUE(!store.save_profile(bad_nan).ok());
    // 非法 token 必须被拒绝
    SixPondDeviceProfile bad_token = good;
    bad_token.pools[2] = SixPondPoolScale{1.0, 1.0, "NOT_HEX_1234"};
    EXPECT_TRUE(!store.save_profile(bad_token).ok());

    std::string after_bytes;
    {
        std::ifstream ifs(*profile_path, std::ios::binary);
        std::ostringstream oss;
        oss << ifs.rdbuf();
        after_bytes = oss.str();
    }
    EXPECT_TRUE(before_bytes == after_bytes);

    // 回读一致且不同分辨率隔离
    const auto loaded = store.load_profile(1280, 720);
    EXPECT_TRUE(loaded.has_value());
    EXPECT_TRUE(loaded->ppd.has_value() && std::abs(*loaded->ppd - 4.65) < 1e-6);
    EXPECT_TRUE(loaded->pools.count(1) == 1u && loaded->pools.at(1).id == "0123456789ab");
    EXPECT_TRUE(!store.load_profile(1920, 1080).has_value());

    // v1 剖面向上兼容升级到 v2
    const auto v1_parsed = SixPondDeviceProfile::from_json(
        R"({"version":1,"size":[1280,720],"ppd":5.2,"x":1.1,"y":0.9,"id":"abcdef012345"})", 1280, 720);
    EXPECT_TRUE(v1_parsed.ok());
    EXPECT_TRUE(v1_parsed.value.version == 2);
    EXPECT_TRUE((v1_parsed.value.scales_for_pool(2) == std::pair<double, double>(1.1, 0.9)));
}

// 4. 视觉与几何核心算子测试
void test_vision_geometry_and_calibration_math() {
    using namespace petit::six_pond;

    // 16:9 画面比例门控
    EXPECT_TRUE(is_supported_aspect(1280, 720));
    EXPECT_TRUE(is_supported_aspect(1920, 1080));
    EXPECT_TRUE(is_supported_aspect(1366, 768));
    EXPECT_TRUE(!is_supported_aspect(1920, 1200));
    EXPECT_TRUE(!is_supported_aspect(2560, 1080));
    EXPECT_TRUE(!is_supported_aspect(0, 720));

    // 水体覆盖率与池边界严格隔离分界线
    petit::Image mask(1280, 720, petit::PixelFormat::Gray8, 0u);
    for (int y = 150; y < 415; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = 220; x < 600; ++x) row[x] = 255u;
    }
    const auto& st_double = kSixPondRoute[0];
    const auto& st_single = kSixPondRoute[1];
    EXPECT_TRUE(is_valid_station_water(st_single, compute_station_water_fractions(mask.view(), st_single)));
    EXPECT_TRUE(!is_valid_station_water(st_double, compute_station_water_fractions(mask.view(), st_double)));

    for (int y = 218; y < 415; ++y) {
        std::uint8_t* row = mask.row(y);
        for (int x = 726; x < 982; ++x) row[x] = 255u;
    }
    EXPECT_TRUE(is_valid_station_water(st_double, compute_station_water_fractions(mask.view(), st_double)));
    EXPECT_TRUE(!is_valid_station_water(st_single, compute_station_water_fractions(mask.view(), st_single)));

    // 320x180 缩略水掩膜同样准确计算覆盖率
    const petit::Image mask_small = petit::resize(mask.view(), 320, 180, petit::InterpMode::Nearest);
    EXPECT_TRUE(is_valid_station_water(st_double, compute_station_water_fractions(mask_small.view(), st_double)));

    // A3/A2 x=599 vs 600 严格不跨池
    EXPECT_TRUE(fish_belongs_to_pond("A3", 599.0, 260.0));
    EXPECT_TRUE(!fish_belongs_to_pond("A2", 599.0, 260.0));
    EXPECT_TRUE(!fish_belongs_to_pond("A3", 600.0, 260.0));
    EXPECT_TRUE(fish_belongs_to_pond("A2", 600.0, 260.0));
    EXPECT_TRUE(fish_belongs_to_pond("A1", 400.0, 260.0));
    EXPECT_TRUE(!fish_belongs_to_pond("A1", 800.0, 260.0));
    // B3 实机左下清晰大鱼 (377, 411) 及左群鱼 (230, 355) 必须归属 B3（严禁误剔）
    EXPECT_TRUE(fish_belongs_to_pond("B3", 377.0, 411.0));
    EXPECT_TRUE(fish_belongs_to_pond("B3", 230.0, 355.0));

    // +37° 预偏右池（A2/B2）精确多边形校验：覆盖全池有效鱼影，严格排斥左下 3 号池与右上 1 号池
    EXPECT_TRUE(fish_belongs_to_pond_with_bias("A2", 415.0, 159.0, 37.0));
    EXPECT_TRUE(fish_belongs_to_pond_with_bias("A2", 563.0, 108.0, 37.0));
    EXPECT_TRUE(fish_belongs_to_pond_with_bias("B2", 517.0, 258.0, 37.0));
    EXPECT_TRUE(fish_belongs_to_pond_with_bias("B2", 649.0, 247.0, 37.0));
    EXPECT_TRUE(!fish_belongs_to_pond_with_bias("A2", 460.0, 364.0, 37.0)); // 左下 3 号池/隔墙阴影
    EXPECT_TRUE(!fish_belongs_to_pond_with_bias("A2", 430.0, 359.0, 37.0));
    EXPECT_TRUE(!fish_belongs_to_pond_with_bias("B2", 390.0, 560.0, 37.0)); // B3 下缘鱼影
    EXPECT_TRUE(!fish_belongs_to_pond_with_bias("B2", 850.0, 120.0, 37.0)); // 右上越瀑 1 号池鱼影

    // 双池分界瀑布反光排斥（对齐上游 test_divider_rejects_ambiguous_reflections）
    auto make_divider_frame = [](std::uint8_t other_brightness) {
        petit::Image img(1280, 720, 3, 0u);
        img.fill_rect_bgr(petit::Rect{630, 160, 21, 300}, 220, 220, 220);
        img.fill_rect_bgr(petit::Rect{710, 160, 21, 300}, other_brightness, other_brightness, other_brightness);
        // 白圈附近短暂亮反光不足以伪造第二条瀑布
        img.fill_rect_bgr(petit::Rect{710, 280, 21, 20}, 240, 240, 240);
        return img;
    };
    petit::Image full_water(1280, 720, petit::PixelFormat::Gray8, 255u);
    {
        DividerDetectInfo info{};
        const auto f_dim = make_divider_frame(155);
        const auto hit = detect_divider_x(f_dim.view(), full_water.view(), 640, &info);
        EXPECT_TRUE(hit.has_value() && *hit == 640);
        EXPECT_TRUE(info.candidates.size() == 2u && info.method == "foam_continuity");
        // 无 previous 时双候选不乱猜
        EXPECT_TRUE(!detect_divider_x(f_dim.view(), full_water.view(), std::nullopt).has_value());
        // 同等亮度双候选不乱猜
        const auto f_eq = make_divider_frame(220);
        EXPECT_TRUE(!detect_divider_x(f_eq.view(), full_water.view(), 640).has_value());
        // 左侧干陆无水时拒绝
        petit::Image dry_left = full_water.clone();
        for (int y = 0; y < 720; ++y) {
            std::fill(dry_left.row(y), dry_left.row(y) + 640, std::uint8_t{0u});
        }
        EXPECT_TRUE(!detect_divider_x(f_dim.view(), dry_left.view(), 640).has_value());
    }

    // 周期解卷、正交网格航向角、极坐标零漂移与校准拟合数学往返闭环
    EXPECT_TRUE(std::abs(unwrap_grid_angle(2.0, -3.0, 95.0, 90.0) - 95.0) < 1e-6);
    {
        petit::Image grid_img(1280, 720, 3, 40u);
        // 绘制正交水平与竖直亮条纹网格，测试 estimate_pair_grid_yaw 返回接近 0°
        for (int y : {220, 340, 460}) {
            grid_img.fill_rect_bgr(petit::Rect{240, y, 800, 12}, 225, 225, 225);
        }
        for (int x : {420, 640, 860}) {
            grid_img.fill_rect_bgr(petit::Rect{x, 150, 12, 420}, 225, 225, 225);
        }
        const auto yaw = estimate_pair_grid_yaw(grid_img.view());
        EXPECT_TRUE(yaw.has_value() && std::abs(*yaw) < 1.5);
        const auto p1 = compute_polar_signature(grid_img.view());
        EXPECT_TRUE(p1.valid());
        const auto ps = estimate_polar_rotation_shift(p1, p1);
        EXPECT_TRUE(ps.delta_deg == 0 && ps.quality > 0.99);
    }
    {
        // 用真实 1 号池种子验证 compute_probe_response -> evaluate_probe_measurement 倍率反演闭环
        petit::ResourceResolver res_rr(repo_resource_dir(), {});
        SixPondCalibrationStore res_store(&res_rr);
        const auto seed1 = res_store.load_seed(1);
        EXPECT_TRUE(seed1.ok());
        if (seed1.ok()) {
            const petit::Point start_pt{420, 260};
            const petit::Point target_pt{560, 340};
            const std::pair<double, double> true_scales{1.35, 0.85};
            const auto cmd = compute_probe_response(seed1.value, start_pt, target_pt, 1.0, true_scales);
            // 模拟带 (+8, -5) 背景漂移且实际落点恰好命中的观测
            const petit::Point after_pt{target_pt.x + 8, target_pt.y - 5};
            const auto meas = evaluate_probe_measurement(start_pt, after_pt, target_pt, {8.0, -5.0}, cmd, 1.0);
            EXPECT_TRUE(meas.has_value());
            if (meas.has_value()) {
                EXPECT_TRUE(std::abs(meas->rx - true_scales.first) < 0.02);
                EXPECT_TRUE(std::abs(meas->ry - true_scales.second) < 0.02);
                EXPECT_TRUE(meas->error_px < 1e-6);
            }
        }
    }
    EXPECT_TRUE(exceeds_calibration_step_limit(1701, 0));
    EXPECT_TRUE(exceeds_calibration_step_limit(0, -1801));
    EXPECT_TRUE(!exceeds_calibration_step_limit(1700, -1800));
    const auto rob = robust_calibration_scale({1.02, 1.00, 0.99, 1.01, 2.50}, 3);
    EXPECT_TRUE(rob.has_value() && std::abs(*rob - 1.005) < 0.02);
    EXPECT_TRUE(!robust_calibration_scale({0.5, 1.0, 2.0, 3.0}, 3).has_value());
    EXPECT_TRUE(format_calibration_failure_cn(2, {}, 3, 0, 0).find("背景位移") != std::string::npos);
    EXPECT_TRUE(format_calibration_failure_cn(4, {25.0}, 0, 0, 0).find("最大误差") != std::string::npos);
}

// 5. 六池巡回状态机、效率计量器与日切键测试
void test_route_state_machine_and_efficiency_meter() {
    using namespace petit::six_pond;

    // 4 站顺时针循环：a1 -> a2 -> b1 -> b2 -> a1（1 圈结束）
    SixPondRouteStateMachine sm(/*start_index=*/0, /*target_laps=*/1, /*max_catches=*/0, /*max_stalled_retries=*/5);
    std::vector<std::string> visited_ponds;
    int total_catches = 0;
    while (!sm.reached_lap_limit()) {
        const auto& st = sm.current_station();
        for (int i = 0; i < st.pond_count; ++i) {
            const auto pond = st.ponds[static_cast<std::size_t>(i)];
            sm.begin_visit(pond, total_catches);
            visited_ponds.emplace_back(pond);
        }
        (void)sm.advance_leg();
    }
    EXPECT_TRUE(sm.completed_laps() == 1);
    EXPECT_TRUE(sm.current_station().name == "a1");
    EXPECT_TRUE(visited_ponds == std::vector<std::string>({"A3", "A2", "A1", "B3", "B2", "B1"}));

    // 每池上限 2 条、每侧上限 4 条校验
    SixPondRouteStateMachine cap_sm(0, 0, 10, 5);
    cap_sm.begin_visit("A3", 0);
    EXPECT_TRUE(cap_sm.remaining_room(0) == 2);
    EXPECT_TRUE(!cap_sm.limit_reason(1).has_value());
    EXPECT_TRUE(cap_sm.limit_reason(2) == std::optional<std::string_view>("pond"));
    cap_sm.begin_visit("A2", 2);
    EXPECT_TRUE(cap_sm.remaining_room(2) == 2);
    EXPECT_TRUE(cap_sm.limit_reason(4) == std::optional<std::string_view>("side"));
    // 推进至 a2(A1)：仍属于 A 侧，若已钓 4 条则 A1 剩余配额为 0
    (void)cap_sm.advance_leg();
    cap_sm.begin_visit("A1", 4);
    EXPECT_TRUE(cap_sm.remaining_room(4) == 0);
    EXPECT_TRUE(cap_sm.limit_reason(4) == std::optional<std::string_view>("side"));

    // Turbo 放宽上限 (4, 8) 校验：同池 3 条与同侧 5 条不被提前截断，仍保持默认 (2, 4) 向后兼容
    SixPondRouteStateMachine turbo_sm(0, 0, 20, 5);
    turbo_sm.set_catch_caps(4, 8);
    turbo_sm.begin_visit("B3", 0);
    EXPECT_TRUE(turbo_sm.remaining_room(0) == 4);
    EXPECT_TRUE(!turbo_sm.limit_reason(3).has_value());
    EXPECT_TRUE(turbo_sm.limit_reason(4) == std::optional<std::string_view>("pond"));
    turbo_sm.begin_visit("B2", 3);
    (void)turbo_sm.advance_leg();
    turbo_sm.begin_visit("B1", 5);
    EXPECT_TRUE(turbo_sm.remaining_room(5) == 3);
    EXPECT_TRUE(!turbo_sm.limit_reason(7).has_value());
    EXPECT_TRUE(turbo_sm.limit_reason(8) == std::optional<std::string_view>("side"));

    // 失位恢复重试预算：无进展最多连续 5 次，有进展自动重置计数
    SixPondRouteStateMachine rec_sm(0, 0, 0, 5);
    for (int i = 1; i <= 5; ++i) {
        EXPECT_TRUE(rec_sm.record_recovery_failure(0));
        EXPECT_TRUE(rec_sm.stalled_failures() == i);
    }
    EXPECT_TRUE(!rec_sm.record_recovery_failure(0)); // 第 6 次无进展触发熔断
    // 钓获数增长后视为有效进展，重置连续失位计数
    EXPECT_TRUE(rec_sm.record_recovery_failure(1));
    EXPECT_TRUE(rec_sm.stalled_failures() == 1);

    // 效率计量器：半小时报告、最近 30 分钟滑窗与恢复时长统计
    SixPondEfficiencyMeter meter(0.0);
    meter.record_cast_result("A2", 2, 1, 0.0);
    meter.begin_recovery(10.0);
    meter.begin_recovery(15.0); // 幂等不重复计数
    meter.end_recovery(20.0);
    meter.record_cast_result("B2", 1, 1, 1799.0);
    meter.record_meal(1, true);
    EXPECT_TRUE(!meter.should_report(1799.0));
    EXPECT_TRUE(meter.should_report(1800.0));
    const auto snap = meter.take_report(1800.0, 3, 2, false);
    EXPECT_TRUE(snap.recent_30m_catches == 1); // t=0.0 刚好滑出 (0.0, 1800.0] 窗口，仅剩 t=1799.0
    EXPECT_TRUE(snap.pool_casts[1] == 3 && snap.pool_hits[1] == 2);
    EXPECT_TRUE(snap.recasts == 1 && snap.recoveries == 1 && std::abs(snap.recovery_s - 10.0) < 1e-6);
    EXPECT_TRUE(snap.meal_events == 1 && snap.meal_resumes == 1);
    const std::string line = SixPondEfficiencyMeter::format_report_cn(snap);
    EXPECT_TRUE(line.find("【六池效率】") != std::string::npos && line.find("2池 66.7%") != std::string::npos);

    // UTC+8 06:00 日切键验证（2026-01-01 05:59:59 UTC+8 = 2025-12-31 21:59:59 UTC = 1767218399）
    EXPECT_TRUE(server_day_key_utc8_06(1767218400) == server_day_key_utc8_06(1767218399) + 1);
}

// 6. 停步/取消响应与非 16:9 画面零触控拦截测试
void test_stop_cancellation_and_aspect_guard() {
    using namespace petit;
    using namespace petit::six_pond;

    // 6a) 非 16:9 画面：无论是巡回还是校准，必须在发出任何触控前拦截
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1920, 1200);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1920, 1200, 3, 120u);
        FakeHudProbe hud;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        const auto f_res = run_six_pond_fishing(ctx, SixPondFishingConfig::from_json("{}"));
        EXPECT_TRUE(!f_res.ok && f_res.error_code == "SIX_POND_UNSUPPORTED_ASPECT");
        EXPECT_TRUE(backend.total_calls == 0);

        const auto c_res = run_six_pond_calibrate(ctx, SixPondCalibrateConfig::from_json("{}"));
        EXPECT_TRUE(!c_res.ok && c_res.error_code == "SIX_POND_UNSUPPORTED_ASPECT");
        EXPECT_TRUE(backend.total_calls == 0);
    }

    // 6b) 启动前已处于停止态：立即返回 stopped_by_user，0 触控、0 截帧
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 120u);
        FakeHudProbe hud;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = []() { return true; };

        const auto f_res = run_six_pond_fishing(ctx, SixPondFishingConfig::from_json("{}"));
        EXPECT_TRUE(!f_res.ok && f_res.stopped_by_user && f_res.error_code == "TASK_CANCELLED");
        EXPECT_TRUE(backend.total_calls == 0 && frames.captures == 0);

        const auto c_res = run_six_pond_calibrate(ctx, SixPondCalibrateConfig::from_json("{}"));
        EXPECT_TRUE(!c_res.ok && c_res.stopped_by_user && c_res.error_code == "TASK_CANCELLED");
        EXPECT_TRUE(backend.total_calls == 0 && frames.captures == 0);
    }

    // 6c) 运行中途取消：立刻中断循环并确保 TouchGuard 无任何残留按下触点
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 128u);
        FakeHudProbe hud;
        std::atomic<bool> stop_flag{false};
        frames.on_capture = [&](int n) {
            if (n >= 2) {
                stop_flag.store(true);
            }
        };

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return stop_flag.load(); };

        const auto f_res = run_six_pond_fishing(ctx, SixPondFishingConfig::from_json(R"({"route_only":true})"));
        EXPECT_TRUE(!f_res.ok && f_res.stopped_by_user && f_res.error_code == "TASK_CANCELLED");
        EXPECT_TRUE(touch.active_count() == 0);
        EXPECT_TRUE(frames.captures <= 6);

        stop_flag.store(false);
        frames.captures = 0;
        const auto c_res = run_six_pond_calibrate(ctx, SixPondCalibrateConfig::from_json(R"({"calibration":"camera"})"));
        EXPECT_TRUE(!c_res.ok && c_res.stopped_by_user && c_res.error_code == "TASK_CANCELLED");
        EXPECT_TRUE(touch.active_count() == 0);
    }
}

// 7. SixPond_TurboCastV4 独立开关解析、其他钓鱼任务热调参默认零影响、右池 +26° 预偏后 90° 解卷闭环
void test_turbo_cast_v4_config_and_isolation() {
    using namespace petit::six_pond;
    // 默认关闭，显式开启生效，且覆盖任意原始 cast_strategy 时不影响配置结构解析
    const auto def = SixPondFishingConfig::from_json("{}");
    EXPECT_TRUE(!def.six_pond_turbo_v4);
    const auto on = SixPondFishingConfig::from_json(
        R"({"six_pond_turbo_v4": true, "cast_strategy": "v034_classic"})");
    EXPECT_TRUE(on.error.empty());
    EXPECT_TRUE(on.six_pond_turbo_v4);
    EXPECT_TRUE(on.cast_strategy == petit::CastStrategy::V034Classic);

    // 全局 PondHotTuningProfile 默认值必须保持 0.0（禁用），确保其他所有钓鱼任务行为零变化
    const auto hot_def = petit::active_pond_hot_tuning();
    EXPECT_TRUE(std::abs(hot_def.aim_min_loop_period_ms) < 1e-9);
    EXPECT_TRUE(std::abs(hot_def.cold_gain_prior_cap) < 1e-9);

    // 右池顺时针预偏 +26° 后网格角读数为 -26°，turn_degrees(90.0) 内部 remaining = 90 + (-26) = 64°，
    // 转 64° 后落点 b=0° 经 unwrap_grid_angle(-26, 0, 64, 90) 必须精确还原 +64°（零重复减法）
    EXPECT_TRUE(std::abs(unwrap_grid_angle(-26.0, 0.0, 64.0, 90.0) - 64.0) < 1e-6);
    EXPECT_TRUE(std::abs(unwrap_grid_angle(-26.0, -1.0, 64.0, 90.0) - 65.0) < 1e-6);
    // 零拷贝 720p 视角下（1280x720 与 1920x1080）正交网格角估值必须一致
    petit::Image img720(1280, 720, 3, 40u);
    for (int y : {220, 340, 460}) {
        img720.fill_rect_bgr(petit::Rect{240, y, 800, 12}, 225, 225, 225);
    }
    for (int x : {420, 640, 860}) {
        img720.fill_rect_bgr(petit::Rect{x, 150, 12, 420}, 225, 225, 225);
    }
    const auto yaw720 = estimate_pair_grid_yaw(img720.view());
    const auto img1080 = petit::resize(img720.view(), 1920, 1080, petit::InterpMode::Bilinear);
    const auto yaw1080 = estimate_pair_grid_yaw(img1080.view());
    EXPECT_TRUE(yaw720.has_value() && yaw1080.has_value());
    if (yaw720.has_value() && yaw1080.has_value()) {
        EXPECT_TRUE(std::abs(*yaw720 - *yaw1080) < 1.2);
    }
}

// 8. 双排六池空手自动切竿共用守卫：第 1/2 次重试自动切换鱼竿并在超限时收敛返回 false
void test_empty_hand_auto_equips_rod_in_calibrate() {
    using namespace petit;
    using namespace petit::six_pond;

    struct FakeOcr final : public IOcrProvider {
        std::vector<OcrHit> recognize(const ImageView&, const Rect&) override {
            return {OcrHit{"钓竿", {1010, 50, 80, 28}, 0.99}};
        }
    };

    // 8a) 空手开局：第 1 次切竿点击延迟未就绪，第 2 次自动重试成功确认持竿
    {
        FakeClock clock;
        struct ClickHookTouch final : public ITouchBackend {
            std::function<void(int, int)> on_click;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 120u);
        FakeHudProbe hud;
        hud.rod = false;
        FakeOcr ocr;
        std::vector<std::string> logs;
        int rod_clicks = 0;

        backend.on_click = [&](int x, int y) {
            if (x >= 960 && x <= 1120 && y >= 20 && y <= 140) {
                ++rod_clicks;
                if (rod_clicks >= 2) {
                    hud.rod = true;
                }
            }
        };

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        bool stopped = false;
        const bool ok = internal::ensure_six_pond_rod_equipped(ctx, "校准前", 1e18, 2, &stopped);
        EXPECT_TRUE(ok);
        EXPECT_TRUE(!stopped);
        EXPECT_TRUE(hud.rod);
        EXPECT_TRUE(rod_clicks == 2);
        bool saw_1 = false;
        bool saw_2 = false;
        for (const auto& l : logs) {
            if (l.find("校准前未检测到手持鱼竿，正在自动切换鱼竿（第 1/2 次）") != std::string::npos) saw_1 = true;
            if (l.find("校准前未检测到手持鱼竿，正在自动切换鱼竿（第 2/2 次）") != std::string::npos) saw_2 = true;
        }
        EXPECT_TRUE(saw_1 && saw_2);
    }

    // 8b) 连续 2 次自动切换仍未装备鱼竿 -> 可靠收敛返回 false（交由调用方报 SIX_POND_ROD_NOT_EQUIPPED）
    {
        FakeClock clock;
        RecordingTouchBackend backend;
        TouchGuard touch(backend, capability_for_backend(BackendMode::Shizuku), &clock);
        CoordMapper mapper(1280, 720);
        SequenceFrameSource frames;
        frames.frames.emplace_back(1280, 720, 3, 120u);
        FakeHudProbe hud;
        hud.rod = false;
        FakeOcr ocr;
        std::vector<std::string> logs;

        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        bool stopped = false;
        const bool ok = internal::ensure_six_pond_rod_equipped(ctx, "校准前", 1e18, 2, &stopped);
        EXPECT_TRUE(!ok && !stopped);
        bool saw_second_attempt = false;
        for (const auto& l : logs) {
            if (l.find("校准前未检测到手持鱼竿，正在自动切换鱼竿（第 2/2 次）") != std::string::npos) {
                saw_second_attempt = true;
            }
        }
        EXPECT_TRUE(saw_second_attempt);
    }
}

} // namespace

int main() {
    test_seed_loading_validation_and_override();
    test_default_config_and_parsing();
    test_calibration_path_security_and_atomic_save();
    test_vision_geometry_and_calibration_math();
    test_route_state_machine_and_efficiency_meter();
    test_stop_cancellation_and_aspect_guard();
    test_turbo_cast_v4_config_and_isolation();
    test_empty_hand_auto_equips_rod_in_calibrate();

    if (g_failures > 0) {
        std::cerr << "[test_six_pond_fishing] FAILED (" << g_failures << " assertions)\n";
        return 1;
    }
    std::cout << "[test_six_pond_fishing] ALL PASSED\n";
    return 0;
}
