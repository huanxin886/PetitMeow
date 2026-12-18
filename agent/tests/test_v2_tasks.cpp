#include "test_framework.hpp"

#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <limits>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "petit/cast_strategy.hpp"
#include "petit/coastal/coastal_contour_tracker.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/coastal_contour.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/ort_session.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"
#include "../src/task_internal.hpp"

namespace petit::detail {
double reticle_deadbeat_axis(double stick_720, double err_720, double gain);
std::pair<double, double> reticle_near_miss_offset(double dist_720, int miss_streak, int micro_idx);
using BobberDetectHookFn =
    std::function<petit::BobberHit(const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>, const petit::ReticleClassifierAI*)>;
void set_bobber_detect_test_hook(BobberDetectHookFn hook);
void reset_reticle_aim_calib_for_test(double kx = 2.5, double ky = 2.5, int n = 0);
std::tuple<double, double, int> get_reticle_aim_calib_for_test();
petit::InlandNudgeBudget select_inland_nudge_budget_for_terrain(
    bool use_contour_2d,
    int quick_stall_streak,
    double ocean_ratio,
    double walk_time_s,
    double last_inland_nudge_walk_s,
    double ahead_corridor_water_ratio,
    std::optional<double> player_ocean_dist_px_720,
    bool on_tidal_flat,
    bool boulder_deadend_stall,
    double inland_grass_ratio,
    double cooldown_s = 20.0);
double compute_deep_bay_inland_carve_rad(petit::OceanSide side,
                                         double eff_bearing_deg,
                                         double ahead_corridor_water_ratio);
bool is_oblique_foot_travel_progress(bool boulder_blocking_front,
                                     int inliers,
                                     double dx_1280,
                                     double dy_1280,
                                     double eff_dt);
bool should_clear_post_reseat_on_tidal_flow(bool on_tidal_flat,
                                            double tidal_ratio,
                                            bool boulder_blocking_front,
                                            bool place_warned,
                                            bool joy_vis_idle,
                                            bool land_stationary,
                                            int post_reseat_fwd_count,
                                            double last_confirmed_fwd_progress_t,
                                            double place_reseat_wall_t);
bool should_accept_tidal_bypass_ocean_turn(bool avoid_pier,
                                           const petit::CoastalSceneSegment& sc,
                                           const petit::Close3DBoulderHit& b3d,
                                           petit::OceanSide side);
int run_inland_bypass_with_recovery_for_test(petit::TaskContext& ctx,
                                             petit::VirtualJoystick& stick,
                                             petit::nav::NavSession& nav,
                                             petit::OceanSide side,
                                             double desired_offset_px,
                                             int max_stages,
                                             double min_ocean_ratio,
                                             const petit::CoastalSegmenterAI* seg_ai,
                                             bool continuous_sprint_active,
                                             bool avoid_pier);
} // namespace petit::detail

namespace fs = std::filesystem;

namespace {

class FakeClock final : public petit::IClock {
public:
    double t = 10.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class MockTouch final : public petit::ITouchBackend {
public:
    std::vector<petit::Point> clicks;
    std::vector<petit::Point> downs;
    int total_ops = 0;

    bool touch_down(int, int x, int y, int) override {
        ++total_ops;
        downs.push_back({x, y});
        return true;
    }
    bool touch_move(int, int, int, int) override { ++total_ops; return true; }
    bool touch_up(int) override { ++total_ops; return true; }
    bool click(int x, int y, int, int) override {
        ++total_ops;
        clicks.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { ++total_ops; return true; }
};

class ScriptFrameSource final : public petit::IFrameSource {
public:
    explicit ScriptFrameSource(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    std::function<petit::Image(int)> fn;
    int index = 0;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(index++));
    }
};

class ScriptOcr final : public petit::IOcrProvider {
public:
    explicit ScriptOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> f) : fn(std::move(f)) {}
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn ? fn(roi) : std::vector<petit::OcrHit>{};
    }
};

class RecordingInput final : public petit::IInputTextProvider {
public:
    std::vector<std::string> texts;
    bool input_text(std::string_view t) override {
        texts.emplace_back(t);
        return true;
    }
};

class RecordingLauncher final : public petit::IAppLauncher {
public:
    std::vector<std::string> launched;
    bool start_app(std::string_view pkg) override {
        launched.emplace_back(pkg);
        return true;
    }
};

struct TempDir {
    fs::path p;
    explicit TempDir(const std::string& tag) {
        const auto s = std::chrono::steady_clock::now().time_since_epoch().count();
        p = fs::temp_directory_path() / ("petit_v2_test_" + tag + "_" + std::to_string(s));
        fs::create_directories(p);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(p, ec);
    }
};

petit::Image blank_frame(std::uint8_t b = 40, std::uint8_t g = 40, std::uint8_t r = 40) {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(b, g, r);
    return img;
}

class HudOnlyOcr final : public petit::IOcrProvider {
public:
    explicit HudOnlyOcr(const petit::CoordMapper& mapper) : mapper_(&mapper) {}
    void bind(petit::TaskContext& ctx) { ctx_ = &ctx; }
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        // 入口预检放行一次后立即摘掉 OCR，后续地图开关仍按真实无 OCR 环境验证。
        if (hits_left_ > 0 && roi == mapper_->roi("top_right_hud")) {
            --hits_left_;
            if (ctx_ != nullptr) ctx_->ocr = nullptr;
            return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
        }
        return {};
    }

private:
    const petit::CoordMapper* mapper_;
    petit::TaskContext* ctx_ = nullptr;
    int hits_left_ = 1;
};

// 入口 HUD 预检会先 capture；这层只发一帧假 HUD，不推进底层脚本序号，
// 让既有假帧脚本仍从 idx=0 开始验证巡海逻辑。
class HudPreludeFrames final : public petit::IFrameSource {
public:
    explicit HudPreludeFrames(petit::IFrameSource& inner) : inner_(&inner) {}
    petit::Result<petit::Image> capture() override {
        if (!served_hud_) {
            served_hud_ = true;
            return petit::Result<petit::Image>::success(blank_frame());
        }
        return inner_->capture();
    }

private:
    petit::IFrameSource* inner_;
    bool served_hud_ = false;
};

struct FishingHudHarness {
    HudOnlyOcr ocr;
    HudPreludeFrames prelude;
    FishingHudHarness(ScriptFrameSource& inner, const petit::CoordMapper& mapper)
        : ocr(mapper), prelude(inner) {}
    void attach(petit::TaskContext& ctx) {
        ocr.bind(ctx);
        ctx.frames = &prelude;
        ctx.ocr = &ocr;
    }
};

bool roi_overlaps(const petit::Rect& a, const petit::Rect& b) {
    return a.x < b.right() && a.right() > b.x && a.y < b.bottom() && a.bottom() > b.y;
}

} // namespace

// 1. PetitStartGame：开始游戏 -> 进入游戏 -> 进服弹窗 -> 单帧 HUD 闪现不算 -> 连续 2 帧 HUD 才成功。
PETIT_TEST(StartGameFullSequenceRequiresTwoConsecutiveHudFrames) {
    FakeClock clock;
    int stage = 0;
    // stage: 0=开始游戏, 1=进入游戏, 2=进服弹窗, 3=单帧HUD闪现, 4=过场黑屏(打断streak), 5=HUD第1帧, 6=HUD第2帧
    class StageTouch final : public petit::ITouchBackend {
    public:
        explicit StageTouch(int& st) : st_(st) {}
        int& st_;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override {
            if (st_ == 0) st_ = 1;
            else if (st_ == 1) st_ = 2;
            else if (st_ == 2) st_ = 3;
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    StageTouch touch_be(stage);
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    int post_popup_frames = 0;

    ScriptFrameSource frames{[&](int) {
        if (stage >= 3) {
            ++post_popup_frames; // 1=闪现HUD, 2=黑屏打断, 3=HUD#1, 4=HUD#2
        }
        return blank_frame();
    }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (stage == 0 && roi == mapper.roi("title_btn")) {
            return {{"开始游戏", {590, 575, 100, 36}, 0.99}};
        }
        if (stage == 1 && roi == mapper.roi("title_btn")) {
            return {{"进入游戏", {590, 575, 100, 36}, 0.99}};
        }
        if (stage == 2 && roi == mapper.roi("reward_prompt")) {
            return {{"点击屏幕继续", {560, 650, 160, 36}, 0.99}};
        }
        if (stage >= 3 && roi == mapper.roi("top_right_hud") &&
            (post_popup_frames == 1 || post_popup_frames == 3 || post_popup_frames == 4)) {
            return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::StartGameConfig cfg{};
    cfg.timeout_s = 120.0;
    const auto res = petit::run_start_game(ctx, cfg);
    EXPECT_TRUE(res.success);
    EXPECT_EQ(res.last_stage, petit::StartGameStage::ReadyHud);
    EXPECT_EQ(res.start_clicks, 1);
    EXPECT_EQ(res.enter_clicks, 1);
    EXPECT_EQ(res.popups_dismissed, 1);
    EXPECT_FALSE(res.stop_requested);
    EXPECT_EQ(post_popup_frames, 4); // 证明单帧闪现(frame 1)被 frame 2 打断，必须连续 2 帧(3,4)
}

// 1b. 回归测试：纯白(255)/纯黑(0)/纯灰(128) 开屏下 CCoeffNormed 与 TemplateHudProbe 必须返回 0.0，绝不误判进服！
PETIT_TEST(StartGameRejectsWhiteSplashAndFlatTemplateMatch) {
    petit::Image tpl(43, 55, 3);
    for (int y = 0; y < tpl.height(); ++y) {
        auto* row = tpl.row(y);
        for (int x = 0; x < tpl.width(); ++x) {
            const std::uint8_t v = ((x + y) % 5 == 0 || (x > 16 && x < 26 && y > 8 && y < 46)) ? 245 : 42;
            row[x * 3 + 0] = v;
            row[x * 3 + 1] = v;
            row[x * 3 + 2] = v;
        }
    }
    petit::TemplateHudProbe probe;
    probe.set_rod_action_template(tpl);
    petit::CoordMapper mapper(1280, 720);

    for (const std::uint8_t solid : {std::uint8_t{255}, std::uint8_t{0}, std::uint8_t{128}}) {
        petit::Image frame = blank_frame(solid, solid, solid);
        EXPECT_NEAR(probe.rod_match_score(frame.view(), mapper), 0.0, 1e-6);
        EXPECT_FALSE(probe.is_idle_hud(frame.view(), mapper));
        const auto m = petit::match_template_best(
            petit::to_gray8(frame.view().subview({1118, 632, 74, 80})).view(),
            petit::to_gray8(tpl.view()).view(),
            petit::MatchMethod::CCoeffNormed);
        EXPECT_NEAR(m.score, 0.0, 1e-6);
    }

    // 真实开屏序列：白屏 miHoYo(2帧) -> 健康忠告(1帧) -> 下半屏宽区域「开始游戏」 -> 「点击进入」 -> 连续2帧主世界
    FakeClock clock;
    int seq = 0;
    bool clicked_start = false;
    bool clicked_enter = false;
    class WideTouch final : public petit::ITouchBackend {
    public:
        WideTouch(bool& s, bool& e) : s_(s), e_(e) {}
        bool& s_;
        bool& e_;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override {
            if (!s_) s_ = true;
            else if (!e_) e_ = true;
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } touch_be(clicked_start, clicked_enter);
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    ScriptFrameSource frames{[&](int) {
        ++seq;
        if (seq <= 2) return blank_frame(255, 255, 255); // 纯白 miHoYo 开屏
        return blank_frame(90, 120, 150);
    }};
    const petit::Rect wide_roi = mapper.map_roi({petit::Anchor::BottomCenter, -490.0, -340.0, 980.0, 320.0});
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (seq <= 2) return {};
        if (seq == 3 && roi == mapper.roi("center_dialog")) {
            return {{"抵制不良游戏", {460, 300, 200, 36}, 0.99}};
        }
        if (seq >= 4 && !clicked_start && roi == wide_roi) {
            return {{"开始游戏", {580, 480, 120, 36}, 0.98}};
        }
        if (clicked_start && !clicked_enter && roi == wide_roi) {
            return {{"点击进入", {580, 500, 120, 36}, 0.98}};
        }
        if (clicked_enter && roi == mapper.roi("top_right_hud")) {
            return {{"络米足迹", {1010, 20, 90, 30}, 0.99}};
        }
        return {};
    }};
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.hud_probe = &probe;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    petit::StartGameConfig cfg{};
    cfg.timeout_s = 120.0;
    const auto res = petit::run_start_game(ctx, cfg);
    EXPECT_TRUE(res.success);
    EXPECT_EQ(res.start_clicks, 1);
    EXPECT_EQ(res.enter_clicks, 1);
    EXPECT_TRUE(seq >= 7); // 绝不能在 seq==2 纯白开屏退出
}

// 2. PetitStartGame：热更新确认 + 重启弹窗重拉起。
PETIT_TEST(StartGameHotUpdateAndRestartAutoRelaunch) {
    FakeClock clock;
    int phase = 0; // 0=热更新, 1=重启弹窗, 2=重拉起后HUD
    class PhaseTouch final : public petit::ITouchBackend {
    public:
        explicit PhaseTouch(int& ph) : ph_(ph) {}
        int& ph_;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override {
            if (ph_ < 2) ++ph_;
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    PhaseTouch touch_be(phase);
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    RecordingLauncher launcher;

    ScriptFrameSource frames{[&](int) { return blank_frame(); }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (phase == 0 && roi == mapper.roi("center_dialog")) {
            return {{"发现新版本资源更新", {450, 260, 240, 36}, 0.99},
                    {"立即更新", {590, 420, 100, 36}, 0.99}};
        }
        if (phase == 1 && roi == mapper.roi("center_dialog")) {
            return {{"更新完成需要重启游戏", {450, 260, 240, 36}, 0.99},
                    {"确认", {590, 420, 100, 36}, 0.99}};
        }
        if (phase >= 2 && roi == mapper.roi("top_right_hud")) {
            return {{"星湾", {1050, 20, 60, 30}, 0.99}};
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.app_launcher = &launcher;

    petit::StartGameConfig cfg{};
    cfg.package = "com.miHoYo.Planet";
    cfg.auto_relaunch = true;
    const auto res = petit::run_start_game(ctx, cfg);
    EXPECT_TRUE(res.success);
    EXPECT_EQ(res.update_confirms, 1);
    EXPECT_EQ(res.restart_confirms, 1);
    EXPECT_EQ(res.relaunches, 1);
    EXPECT_EQ(launcher.launched.size(), std::size_t{1});
    EXPECT_EQ(launcher.launched[0], std::string("com.miHoYo.Planet"));
}

// 3. PetitStartGame：验证码登录守卫绝不盲点 + 超时返回 false 并 post_stop。
PETIT_TEST(StartGameLoginGuardNeverClicksBlindlyAndTimeoutPostsStop) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    bool stop_called = false;

    ScriptFrameSource frames{[&](int) { return blank_frame(); }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi_overlaps(roi, mapper.roi("center_dialog"))) {
            return {{"请输入手机验证码登录", {460, 280, 240, 36}, 0.99},
                    {"确认", {590, 420, 100, 36}, 0.99}};
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.request_task_stop = [&]() { stop_called = true; };

    petit::StartGameConfig cfg{};
    cfg.timeout_s = 10.0;
    const auto res = petit::run_start_game(ctx, cfg);
    EXPECT_FALSE(res.success);
    EXPECT_EQ(res.last_stage, petit::StartGameStage::TimedOut);
    EXPECT_TRUE(res.login_guard_triggered);
    EXPECT_TRUE(res.stop_requested);
    EXPECT_TRUE(stop_called);
    EXPECT_EQ(touch_be.clicks.size(), std::size_t{0}); // 严禁盲点！
}

// 4. PetitClaimMail & PetitClaimEvents（严排 购买/充值/前往/祈愿）。
PETIT_TEST(ClaimMailAndEventsRespectForbiddenKeywords) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    // 4a. Mail
    {
        int active_tab = 0;
        bool tab_claimed[2] = {false, false};
        struct MailTabTouch final : petit::ITouchBackend {
            int* tab = nullptr;
            bool* claimed = nullptr;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (y >= 60 && y <= 135) {
                    *tab = (x >= 250) ? 1 : 0;
                } else if (y >= 600 && x >= 240 && x <= 500) {
                    claimed[*tab] = true;
                }
                return true;
            }
        } mail_touch_be;
        mail_touch_be.tab = &active_tab;
        mail_touch_be.claimed = tab_claimed;
        petit::TouchGuard mail_guard(mail_touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));

        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 100 && roi.x < 100) return {{"飞件箱", {40, 30, 80, 30}, 0.99}};
            if (roi.y >= 600 && roi.x >= 200 && !tab_claimed[active_tab]) {
                return {{"领取全部", {280, 645, 90, 32}, 0.99}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &mail_guard; ctx.ocr = &ocr; ctx.clock = &clock; ctx.mapper = &mapper;
        const auto r = petit::run_claim_mail(ctx, petit::ClaimMailConfig{false});
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.tabs_visited, 2);
        EXPECT_EQ(r.claimed_count, 2);
    }

    // 4b. Events：只点安全「一键领取」，严排「立即购买 / 充值 / 前往 / 祈愿」。
    {
        touch_be.clicks.clear();
        int safe_left = 1;
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x < 100 && roi.y < 100) return {{"活动中心", {40, 30, 100, 30}, 0.99}};
            if (roi.x < 100 && roi.y >= 120) return {{"每日签到", {60, 180, 110, 32}, 0.99}};
            if (roi.x >= 270) {
                std::vector<petit::OcrHit> list = {
                    {"立即购买", {400, 500, 90, 30}, 0.99},
                    {"去充值", {520, 500, 90, 30}, 0.99},
                    {"前往", {640, 500, 60, 30}, 0.99},
                    {"祈愿", {760, 500, 60, 30}, 0.99},
                };
                if (safe_left > 0) {
                    --safe_left;
                    list.push_back({"一键领取", {920, 520, 100, 36}, 0.99});
                }
                return list;
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock; ctx.mapper = &mapper;
        const auto r = petit::run_claim_events(ctx, petit::ClaimEventsConfig{3});
        EXPECT_TRUE(r.ok);
        EXPECT_EQ(r.claimed_count, 1);
        EXPECT_TRUE(r.skipped_forbidden >= 4);
        // 核验没有任何点击落在付费按钮 (400..820, 500..530)。
        for (const auto& pt : touch_be.clicks) {
            EXPECT_FALSE(pt.x >= 400 && pt.x <= 820 && pt.y >= 500 && pt.y <= 530);
        }
    }
}

// 5. PetitRedeemCodes：读取 redeem_codes.json + 自定义码去重 + 结果汇总。
PETIT_TEST(RedeemCodesLoadsJsonDedupsAndSummarizes) {
    TempDir tmp("redeem");
    fs::create_directories(tmp.p / "resource/data");
    {
        std::ofstream ofs(tmp.p / "resource/data/redeem_codes.json", std::ios::binary);
        ofs << R"({"updated_at":"2026-12-04","codes":["CODE_OK","CODE_USED"]})";
    }
    petit::ResourceResolver rr(tmp.p / "resource", tmp.p / "overrides");

    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    RecordingInput input;

    ScriptFrameSource frames{[](int) { return blank_frame(); }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
        if (roi.y == 405 && roi.h == 95) return {{"兑换", {600, 440, 80, 26}, 0.99}};
        if (roi.y == 140 && roi.h == 380) return {{"兑换提示", {580, 200, 100, 30}, 0.99}};
        if (roi.y == 210 && roi.h == 200) {
            const std::size_t n = input.texts.size();
            if (n == 1) return {{"兑换成功，奖励已发至飞件箱", {460, 300, 260, 30}, 0.99}};
            if (n == 2) return {{"该兑换码已被使用", {460, 300, 220, 30}, 0.99}};
            return {{"操作过于频繁，请稍后再试", {460, 300, 220, 30}, 0.99}};
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock;
    ctx.mapper = &mapper; ctx.text_input = &input; ctx.resolver = &rr;

    petit::RedeemCodesConfig cfg{};
    cfg.use_builtin = true;
    cfg.custom_codes = "code_ok, CODE_RETRY"; // code_ok 大小写去重
    const auto r = petit::run_redeem_codes(ctx, cfg);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.total_attempted, 3);
    EXPECT_EQ(r.succeeded, 1);
    EXPECT_EQ(r.already_or_invalid, 1);
    EXPECT_EQ(r.retryable_errors, 1);
}

// 5b. 手机端完整导航（慢速手机展开动画 -> 左侧竖排设置栏 -> 账号 -> 前往兑换 -> Unity 底部输入条确定 -> 珊瑚红内联气泡 + 倒计时 -> 清空 -> 退回大世界）。
PETIT_TEST(RedeemCodesMobileFullNavigationAndUnityBar) {
    enum class Screen { World, PhoneAnimating, PhoneOpen, SettingsCtrl, SettingsAccount, Modal };
    Screen screen = Screen::World;
    int phone_polls = 0;
    bool unity_bar_open = false;
    bool inline_err_visible = false;
    int cooldown_polls = 0;
    int unity_confirm_clicks = 0;
    int clear_clicks = 0;

    struct StateTouch final : petit::ITouchBackend {
        std::function<void(int, int)> on_click;
        bool click(int x, int y, int, int) override {
            if (on_click) on_click(x, y);
            return true;
        }
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } touch_be;

    touch_be.on_click = [&](int x, int y) {
        if (screen == Screen::World && x >= 42 && x <= 88 && y >= 11 && y <= 42) {
            screen = Screen::PhoneAnimating;
            phone_polls = 0;
        } else if (screen == Screen::PhoneOpen && x >= 175 && x <= 225 && y >= 630 && y <= 676) {
            screen = Screen::SettingsCtrl;
        } else if (screen == Screen::PhoneOpen && x >= 53 && x <= 107 && y >= 43 && y <= 95) {
            screen = Screen::World;
        } else if (screen == Screen::SettingsCtrl && x >= 42 && x <= 98 && y >= 408 && y <= 464) {
            screen = Screen::SettingsAccount;
        } else if ((screen == Screen::SettingsCtrl || screen == Screen::SettingsAccount) && x >= 1180 && y <= 80) {
            screen = Screen::PhoneOpen;
        } else if (screen == Screen::SettingsAccount && x >= 941 && x <= 1168 && y >= 226 && y <= 279) {
            screen = Screen::Modal;
        } else if (screen == Screen::Modal) {
            if (unity_bar_open && x >= 1155 && y >= 616) {
                unity_bar_open = false;
                ++unity_confirm_clicks;
            } else if (x >= 738 && x <= 762 && y >= 301 && y <= 325) {
                inline_err_visible = false;
                ++clear_clicks;
            } else if (x >= 440 && x <= 730 && y >= 289 && y <= 337) {
                unity_bar_open = true;
            } else if (x >= 519 && x <= 761 && y >= 423 && y <= 481) {
                inline_err_visible = true;
                cooldown_polls = 2;
            } else if (x >= 880 && x <= 920 && y >= 155 && y <= 198) {
                screen = Screen::SettingsAccount;
            }
        }
    };

    FakeClock clock;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    RecordingInput input;

    ScriptFrameSource frames{[&](int) {
        if (screen == Screen::PhoneAnimating) {
            if (++phone_polls >= 3) screen = Screen::PhoneOpen;
        }
        petit::Image img = blank_frame();
        if (screen == Screen::Modal && inline_err_visible) {
            // BGR 珊瑚红（对应实测 RGB≈(201, 100, 72)）
            img.fill_rect_bgr({543, 239, 194, 38}, 72, 100, 201);
        }
        if (screen == Screen::Modal && unity_bar_open) {
            img.fill_rect_bgr({0, 616, 1280, 104}, 255, 255, 255);
        }
        return img;
    }};

    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (screen == Screen::PhoneOpen && roi == mapper.roi("phone_apps")) {
            return {{"络米足迹", {485, 236, 66, 20}, 0.98}};
        }
        if (screen == Screen::SettingsCtrl && roi.x == 40 && roi.y == 15) {
            return {{"设置", {97, 20, 36, 18}, 0.98}, {"控制", {97, 45, 47, 22}, 0.98}};
        }
        if (screen == Screen::SettingsAccount) {
            if (roi.x == 40 && roi.y == 15) return {{"设置", {97, 20, 36, 18}, 0.98}, {"账号", {97, 45, 47, 22}, 0.98}};
            if (roi.x == 900 && roi.y == 165) return {{"前往兑换", {1000, 242, 108, 22}, 0.98}};
        }
        if (screen == Screen::Modal) {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            if (unity_bar_open && roi.x == 1120 && roi.y == 600) return {{"确定", {1188, 656, 53, 25}, 0.99}};
            if (roi.y == 405 && roi.h == 95) {
                if (cooldown_polls > 0) {
                    --cooldown_polls;
                    return {{"兑换（3s）", {604, 440, 101, 24}, 0.99}};
                }
                return {{"兑换", {615, 440, 50, 24}, 0.99}};
            }
            if (inline_err_visible && roi.y == 225 && roi.h == 68) {
                return {{"兑换码已被使用", {568, 247, 144, 21}, 0.99}};
            }
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock;
    ctx.mapper = &mapper; ctx.text_input = &input;

    petit::RedeemCodesConfig cfg{};
    cfg.use_builtin = false;
    cfg.custom_codes = "XBGD1204, XBGD1204CC";
    const auto r = petit::run_redeem_codes(ctx, cfg);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.total_attempted, 2);
    EXPECT_EQ(r.already_or_invalid, 2);
    EXPECT_EQ(unity_confirm_clicks, 2);
    EXPECT_EQ(clear_clicks, 1);
    EXPECT_TRUE(screen == Screen::World);
}

// 5b2. 兑换成功后点确认导致弹窗关闭退回账号页：下一条自动重新点「前往兑换」并严格守住 5s 冷却期。
PETIT_TEST(RedeemCodesReopensModalAfterSuccessAndHonors5sCooldown) {
    enum class Screen { SettingsAccount, Modal, ResultDialog };
    Screen screen = Screen::Modal;
    int reopen_clicks = 0;
    int clear_clicks = 0;
    std::vector<double> submit_times;

    FakeClock clock;
    struct StateTouch final : petit::ITouchBackend {
        std::function<void(int, int)> on_click;
        bool click(int x, int y, int, int) override {
            if (on_click) on_click(x, y);
            return true;
        }
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } touch_be;

    touch_be.on_click = [&](int x, int y) {
        if (screen == Screen::SettingsAccount && x >= 940 && x <= 1180 && y >= 210 && y <= 290) {
            ++reopen_clicks;
            screen = Screen::Modal;
        } else if (screen == Screen::Modal && x >= 725 && x <= 775 && y >= 295 && y <= 335) {
            ++clear_clicks;
        } else if (screen == Screen::Modal && x >= 580 && x <= 700 && y >= 420 && y <= 485) {
            submit_times.push_back(clock.now_s());
            screen = Screen::ResultDialog;
        } else if (screen == Screen::ResultDialog && x >= 580 && x <= 700 && y >= 420 && y <= 490) {
            // 实机场景：点击兑换成功确认后弹窗关闭并退回「用户设置/账号」页。
            screen = Screen::SettingsAccount;
        }
    };

    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    RecordingInput input;
    ScriptFrameSource frames{[](int) { return blank_frame(); }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (screen == Screen::SettingsAccount) {
            if (roi.y == 15 && roi.h == 85) return {{"设置 账号", {60, 30, 120, 30}, 0.99}};
            if (roi.y == 165 && roi.h == 145) return {{"前往兑换", {941, 226, 227, 53}, 0.99}};
            return {};
        }
        if (screen == Screen::Modal) {
            if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
            // 故意让 OCR 始终返回纯「兑换」（模拟漏读倒计时括号），验证代码仍按 5s 冷却期拦截提前提交。
            if (roi.y == 405 && roi.h == 95) return {{"兑换", {600, 440, 80, 26}, 0.99}};
            return {};
        }
        if (screen == Screen::ResultDialog) {
            if (roi.y == 140 && roi.h == 380) return {{"兑换提示", {580, 200, 100, 30}, 0.99}};
            if (roi.y == 210 && roi.h == 200) return {{"兑换成功，奖励已发至飞件箱", {460, 300, 260, 30}, 0.99}};
            if (roi.y == 405 && roi.h == 105) return {{"确认", {600, 440, 80, 30}, 0.99}};
            return {};
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock;
    ctx.mapper = &mapper; ctx.text_input = &input;

    petit::RedeemCodesConfig cfg{};
    cfg.use_builtin = false;
    cfg.custom_codes = "XBGDhykbFX, XBGDtapHP";
    const auto r = petit::run_redeem_codes(ctx, cfg);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.total_attempted, 2);
    EXPECT_EQ(r.succeeded, 2);
    EXPECT_EQ(reopen_clicks, 1);
    EXPECT_EQ(clear_clicks, 0);
    EXPECT_EQ(submit_times.size(), std::size_t{2});
    EXPECT_TRUE((submit_times[1] - submit_times[0]) >= 5.0);
}

// 5c. ClaimVision 多尺度模板匹配：手机端 1.15x 放大图标可在 1.0x 未达标时命中。
PETIT_TEST(ClaimVisionMultiScaleMatches115xMobileIcons) {
    petit::Image tpl(36, 36, 3);
    tpl.fill_bgr(45, 50, 58);
    tpl.fill_rect_bgr({6, 6, 24, 5}, 240, 240, 240);
    tpl.fill_rect_bgr({15, 6, 6, 24}, 240, 240, 240);
    tpl.fill_rect_bgr({22, 22, 8, 8}, 240, 240, 240);

    const petit::Image scaled = petit::resize(tpl.view(), 41, 41, petit::InterpMode::Bilinear); // ~1.14x
    petit::Image frame(1280, 720, 3);
    frame.fill_bgr(45, 50, 58);
    for (int y = 0; y < scaled.height(); ++y) {
        std::memcpy(frame.ptr(48, 416 + y), scaled.row(y), static_cast<std::size_t>(scaled.width()) * 3);
    }

    petit::ClaimVision cv;
    cv.set_settings_account(tpl);
    const auto hit = cv.find_settings_account(frame.view(), {20, 95, 100, 420}, 1.0, 0.85);
    EXPECT_TRUE(hit.has_value());
    EXPECT_TRUE(std::abs(hit->x - 68) <= 2 && std::abs(hit->y - 436) <= 2);
}

// 6. PetitCoastalFishing / PetitCoastalPickup / PetitExplorationAssist / PetitInspectUI。
PETIT_TEST(CoastalPickupAvoidsPierNpcBlocksSnowballAndEvadesWater) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    int frame_no = 0;

    ScriptFrameSource frames{[&](int) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(120, 175, 200);
        if (frame_no == 0) {
            // 脚下和前方全是深海 -> 触发防涉水急转。
            img.fill_bgr(210, 120, 18);
        } else {
            // 左侧深海，右侧安全沙滩。
            img.fill_rect_bgr({0, 100, 420, 560}, 210, 120, 18);
        }
        ++frame_no;
        return img;
    }};
    int ocr_round = 0;
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi != mapper.roi("item_tag")) return {};
        ++ocr_round;
        if (ocr_round == 1) return {{"艾莎莎尼", {640, 380, 80, 28}, 0.99}};
        if (ocr_round == 2) return {{"雪球", {640, 380, 60, 28}, 0.99}};
        return {{"碎贝壳", {640, 400, 70, 28}, 0.99}};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock; ctx.mapper = &mapper;

    petit::CoastalPickupConfig cfg{};
    cfg.patrol_minutes = 0.25; // 15s，足够覆盖涉水急转 + 码头 NPC 避让 + 雪球冷却 + 拾取
    cfg.max_cycles = 1;
    cfg.filter_mode = "shell_coral";
    cfg.block_snowball = true;
    const auto r = petit::run_coastal_pickup(ctx, cfg);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.cycles_completed, 1);
    EXPECT_TRUE(r.water_evades >= 1);
    EXPECT_TRUE(r.pier_npc_avoided >= 1);
    EXPECT_TRUE(r.snowballs_blocked >= 1);
    EXPECT_TRUE(r.items_picked >= 1);
}

PETIT_TEST(CoastalFishingDetectsFishAndPatrolsCleanly) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::BiteDetector bite; // 无模板，走等咬超时分支验证完整状态机不卡死

    ScriptFrameSource frames{[](int idx) {
        petit::Image img(320, 180, 3);
        img.fill_bgr(120, 175, 200);
        img.fill_rect_bgr({0, 25, 170, 140}, 195, 125, 18);
        if (idx == 0) {
            img.fill_rect_bgr({70, 75, 10, 6}, 130, 50, 10); // 暗鱼影
        }
        return img;
    }};

    FishingHudHarness hud(frames, mapper);
    petit::TaskContext ctx{};
    hud.attach(ctx); ctx.touch = &guard; ctx.clock = &clock; ctx.mapper = &mapper; ctx.bite = &bite;

    petit::PatrolFishingConfig cfg{};
    cfg.patrol_minutes = 0.06;
    cfg.bite_timeout_s = 1.0;
    cfg.use_onnx = false;
    const auto r = petit::run_coastal_fishing(ctx, cfg);
    EXPECT_TRUE(r.ok);
    EXPECT_TRUE(r.fish_sighted >= 1);
    EXPECT_TRUE(r.casts_attempted >= 1);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(CoastalFishingDisablesMapNavAfterConsecutiveFailures) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    int frame_no = 0;
    std::vector<std::string> logs;

    ScriptFrameSource frames{[&](int) {
        if (frame_no++ < 2) {
            petit::Image sea(320, 180, 3);
            sea.fill_bgr(185, 205, 215);
            sea.fill_rect_bgr({0, 0, 145, 180}, 195, 125, 18);
            return sea;
        }
        petit::Image land(320, 180, 3);
        land.fill_bgr(45, 165, 55);
        return land;
    }};

    FishingHudHarness hud(frames, mapper);
    petit::TaskContext ctx{};
    hud.attach(ctx);
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::PatrolFishingConfig cfg{};
    // 完全内陆后现在先掉头折返 + 平视扫海，扫海本身就要多拍；
    // 时长给足才能跑到「连续 2 次地图返海失败 → 本局停用地图」那条降级路径
    cfg.patrol_minutes = 3.0;
    cfg.auto_nav_to_coast = true;
    cfg.use_cached_map = false;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    const auto res = petit::run_coastal_fishing(ctx, cfg);

    // 地图只是辅助手段：连续给出假岸时应降级到纯视觉继续跑，而不是终结任务。
    // 真掉线由「连续 90s 无主世界 HUD 且视野无深海」那条独立判据管。
    EXPECT_TRUE(res.message.find("游戏重启/掉线") == std::string::npos);
    bool disabled = false;
    for (const auto& l : logs) {
        if (l.find("本局停用地图导航") != std::string::npos) disabled = true;
    }
    EXPECT_TRUE(disabled);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(CoastalFishingSingleMapNavFailureThenRecoveryKeepsOk) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    int frame_no = 0;
    bool map_nav_failed_once = false;
    std::vector<std::string> logs;

    ScriptFrameSource frames{[&](int) {
        for (const auto& l : logs) {
            if (l.find("地图寻路返海未完全到位") != std::string::npos) map_nav_failed_once = true;
        }
        if (frame_no++ < 2 || map_nav_failed_once) {
            petit::Image sea(320, 180, 3);
            sea.fill_bgr(185, 205, 215);
            sea.fill_rect_bgr({0, 0, 145, 180}, 195, 125, 18);
            return sea;
        }
        petit::Image land(320, 180, 3);
        land.fill_bgr(45, 165, 55);
        return land;
    }};

    FishingHudHarness hud(frames, mapper);
    petit::TaskContext ctx{};
    hud.attach(ctx);
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::PatrolFishingConfig cfg{};
    cfg.patrol_minutes = 0.50;
    cfg.auto_nav_to_coast = true;
    cfg.use_cached_map = false;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    const auto res = petit::run_coastal_fishing(ctx, cfg);

    EXPECT_TRUE(map_nav_failed_once);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.message.find("游戏重启/掉线") == std::string::npos);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(ExplorationAssistPriorityAndInspectUiExport) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::DialogueDetector dlg;

    // 帧 0：同时存在奶油对话气泡 + 黄色跳跃提示 + 拾取「拾取」 -> 对话必须阻塞拾取与跳跃！
    // 帧 1..8：无对话（过 0.55s 保护期后） -> 拒绝「拾取雪球」，触发「采集贝壳」与跳跃。
    int idx = 0;
    ScriptFrameSource frames{[&](int) {
        petit::Image img = blank_frame(30, 30, 30);
        img.fill_rect_bgr({952, 371, 80, 80}, 20, 215, 240); // 黄色跳跃提示 (jump_prompt 924,343,136,136)
        if (idx == 0) {
            // 填充奶油对话气泡体及深色墨水文字像素（满足 kMinInkRatio >= 0.003）。
            img.fill_rect_bgr({360, 535, 560, 145}, 215, 242, 248);
            img.fill_rect_bgr({410, 575, 180, 18}, 42, 48, 56);
        }
        ++idx;
        return img;
    }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi_overlaps(roi, mapper.roi("pickup_prompt"))) {
            if (idx <= 8) return {{"拾取雪球", {920, 360, 90, 28}, 0.99}};
            return {{"采集贝壳", {920, 360, 90, 28}, 0.99}};
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr;
    ctx.clock = &clock; ctx.mapper = &mapper; ctx.dialogue = &dlg;

    petit::ExplorationAssistConfig ecfg{};
    ecfg.enable_rhythm = false;
    ecfg.enable_cooking = false;
    ecfg.max_ticks = 12;
    const auto er = petit::run_exploration_assist(ctx, ecfg);
    EXPECT_TRUE(er.ok);
    EXPECT_TRUE(er.pickups_rejected >= 1);
    EXPECT_TRUE(er.pickups >= 1);
    EXPECT_TRUE(er.jumps >= 1);

    // PetitInspectUI：验证写出 BMP + JSON 报告。
    TempDir tmp("inspect");
    ctx.debug_root = tmp.p;
    const auto ir = petit::run_inspect_ui(ctx, petit::InspectUiConfig{"smoke_v2"});
    EXPECT_TRUE(ir.ok);
    EXPECT_TRUE(fs::exists(ir.image_path));
    EXPECT_TRUE(fs::exists(ir.report_path));
    {
        std::ifstream bifs(ir.image_path, std::ios::binary);
        char sig[2] = {};
        bifs.read(sig, 2);
        EXPECT_EQ(sig[0], 'B');
        EXPECT_EQ(sig[1], 'M');
    }
    {
        std::ifstream jifs(ir.report_path, std::ios::binary);
        std::ostringstream oss;
        oss << jifs.rdbuf();
        const auto parsed = petit::parse_json(oss.str());
        EXPECT_TRUE(parsed.ok());
        EXPECT_EQ(parsed.value.find("tag")->as_string(), std::string("smoke_v2"));
    }
}

PETIT_TEST(NpcChatAndAutoNavigateStateMachines) {
    FakeClock clock;
    int chat_step = 0; // 0=主菜单(找你聊天), 1=回复选项(触发输入弹窗), 2=输入弹窗(点取消), 3=回到主菜单(完成1轮)
    class ChatTouch final : public petit::ITouchBackend {
    public:
        explicit ChatTouch(int& s) : s_(s) {}
        int& s_;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override {
            ++s_;
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };
    ChatTouch ctouch(chat_step);
    petit::TouchGuard guard(ctouch, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    ScriptFrameSource cframes{[&](int) {
        petit::Image img = blank_frame(30, 30, 30);
        if (chat_step == 2) {
            // 暖米白自由文本输入弹窗。
            img.fill_rect_bgr({410, 220, 460, 210}, 190, 225, 240);
        } else {
            img.fill_rect_bgr({360, 535, 560, 145}, 215, 242, 248);
            img.fill_rect_bgr({410, 575, 180, 18}, 42, 48, 56);
        }
        return img;
    }};
    ScriptOcr cocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (chat_step == 2 && roi.y >= 445 && roi.h <= 90) {
            return {{"取消", {460, 480, 80, 32}, 0.99},
                    {"确认", {720, 480, 80, 32}, 0.99}};
        }
        if (roi == mapper.roi("dialogue_choice")) {
            if (chat_step == 0 || chat_step >= 3) {
                return {{"送礼", {900, 180, 80, 30}, 0.99},
                        {"找你聊天", {900, 240, 120, 30}, 0.99},
                        {"再见", {900, 300, 80, 30}, 0.99}};
            }
            if (chat_step == 1) {
                return {{"今天天气真好", {900, 220, 160, 30}, 0.99}};
            }
        }
        return {};
    }};
    petit::TaskContext ctx{};
    ctx.frames = &cframes; ctx.touch = &guard; ctx.ocr = &cocr; ctx.clock = &clock; ctx.mapper = &mapper;
    petit::NpcChatConfig ncfg{};
    ncfg.rounds = 1;
    ncfg.nav_mode = "nearby_only";
    const auto cres = petit::run_npc_chat(ctx, ncfg);
    EXPECT_TRUE(cres.ok);
    EXPECT_EQ(cres.rounds_completed, 1);
    EXPECT_EQ(cres.text_modals_cancelled, 1);

    // AutoNavigate：识别目标交互名牌即到达。
    MockTouch nav_touch;
    petit::TouchGuard nav_guard(nav_touch, petit::capability_for_backend(petit::BackendMode::Shizuku));
    int nav_frames = 0;
    ScriptFrameSource nframes{[&](int) { ++nav_frames; return blank_frame(50, 80, 50); }};
    ScriptOcr nocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (nav_frames >= 2 && roi == mapper.roi("pickup_prompt")) {
            return {{"云果", {920, 350, 70, 28}, 0.99}};
        }
        return {};
    }};
    ctx.frames = &nframes; ctx.touch = &nav_guard; ctx.ocr = &nocr;
    petit::AutoNavigateConfig acfg{};
    acfg.target_name = "云果";
    acfg.timeout_s = 15.0;
    const auto ares = petit::run_auto_navigate(ctx, acfg);
    EXPECT_TRUE(ares.ok);
    EXPECT_TRUE(ares.arrived);
}

PETIT_TEST(AutoPickupDarkPillOcrWithTemplateAndRejectCache) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    // 构造一个不会命中合成胶囊的「拾取」占位模板，确保 has_template()==true 时仍放行炭棕胶囊局部 OCR。
    petit::Image fake_tpl(84, 36, 3);
    fake_tpl.fill_bgr(43, 47, 54);
    for (int y = 4; y < 32; y += 3) {
        fake_tpl.fill_rect_bgr({6, y, 40, 1}, 240, 245, 250);
    }
    vb.pickup.set_pickup_template(fake_tpl);
    EXPECT_TRUE(vb.pickup.has_template());

    int tick = 0;
    ScriptFrameSource frames{[&](int) {
        ++tick;
        petit::Image img = blank_frame(140, 175, 195);
        img.fill_rect_bgr({682, 391, 234, 59}, 43, 47, 54);
        if (tick <= 3) {
            img.fill_rect_bgr({720, 412, 32, 14}, 220, 228, 232); // 「坐下」签名
        } else {
            img.fill_rect_bgr({790, 410, 72, 18}, 220, 228, 232); // 切换为「采摘」签名
        }
        return img;
    }};

    int ocr_calls = 0;
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        ++ocr_calls;
        EXPECT_TRUE(roi.w >= 140 && roi.h >= 30);
        if (tick <= 3) return {{"坐下", roi, 0.99}};
        return {{"采摘", roi, 0.99}};
    }};

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vb;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::AutoPickupConfig pcfg{};
    pcfg.max_ticks = 4;
    const auto res = petit::run_auto_pickup(ctx, pcfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.pickups_rejected, 1); // 坐下被拒并缓存，帧 2/3 不重复 OCR
    EXPECT_EQ(res.pickups, 1);
    EXPECT_EQ(ocr_calls, 2);            // 仅帧 1(坐下) 与帧 4(采摘) 各 OCR 一次
    EXPECT_EQ(touch_be.clicks.size(), std::size_t{1});
    EXPECT_TRUE(std::abs(touch_be.clicks[0].x - 799) <= 2);
    EXPECT_TRUE(std::abs(touch_be.clicks[0].y - 420) <= 2);
    bool logged_pick = false;
    for (const auto& l : logs) {
        if (l.find("采摘") != std::string::npos) logged_pick = true;
    }
    EXPECT_TRUE(logged_pick);
}

PETIT_TEST(YellowCatchHoldTimingAndSingleFingerAimCancel) {
    // 1. 赶海钳/捕虫网必须使用 down(0, cast_button) 保持 0.42s 后 up(0)，而非瞬点 click。
    {
        FakeClock clock;
        struct TimedTouch final : public petit::ITouchBackend {
            explicit TimedTouch(FakeClock& c) : clk(c) {}
            FakeClock& clk;
            int clicks = 0;
            double down_t = -1.0;
            double up_t = -1.0;
            petit::Point down_pt{};
            bool touch_down(int contact, int x, int y, int) override {
                if (contact == 0) { down_t = clk.now_s(); down_pt = {x, y}; }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int contact) override {
                if (contact == 0) up_t = clk.now_s();
                return true;
            }
            bool click(int, int, int, int) override { ++clicks; return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb(clock);

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::ResourceResolver rr(PETIT_REPO_RESOURCE_DIR, "");
        petit::VisionBundle vb;
        if (auto p = rr.resolve_image("exploration/tongs_catch_icon.png"); p) {
            auto tpl = petit::load_png_file(*p);
            EXPECT_TRUE(tpl.ok());
            vb.yellow_catch.set_tongs_template(tpl.value);

            ScriptFrameSource frames{[&](int) {
                petit::Image img = blank_frame(60, 90, 60);
                // 模拟真实捕获：完成 cast_button 长按抬指后黄标消失。
                const bool held_catch = (tb.up_t > tb.down_t && (tb.up_t - tb.down_t) >= 0.40 &&
                                         tb.down_pt == petit::Point{1136, 546});
                if (!held_catch) {
                    for (int y = 0; y < tpl.value.height(); ++y) {
                        for (int x = 0; x < tpl.value.width(); ++x) {
                            const auto* sp = tpl.value.ptr(x, y);
                            if (tpl.value.channels() < 4 || sp[3] >= 128) {
                                img.set_bgr(540 + x, 260 + y, sp[0], sp[1], sp[2]);
                            }
                        }
                    }
                }
                return img;
            }};
            petit::TaskContext ctx{};
            ctx.frames = &frames; ctx.touch = &guard; ctx.clock = &clock; ctx.mapper = &mapper; ctx.vision = &vb;
            petit::YellowCatchTaskConfig ycfg{};
            ycfg.max_catches = 1;
            ycfg.max_ticks = 5;
            const auto r = petit::run_auto_tongs(ctx, ycfg);
            EXPECT_TRUE(r.ok);
            EXPECT_EQ(r.tongs_caught, 1);
            EXPECT_EQ(tb.clicks, 0);
            EXPECT_EQ(tb.down_pt, (petit::Point{1136, 546}));
            EXPECT_TRUE((tb.up_t - tb.down_t) >= 0.419);
            EXPECT_EQ(guard.active_count(), 0);
        }
    }

    // 2. 单指浮标瞄准与下滑取消：在 Accessibility 单指模式下仅用 contact 0，取消滑至 (1136,661) 等 0.20s 松手。
    {
        FakeClock clock;
        struct AimTouch final : public petit::ITouchBackend {
            struct Ev { std::string op; int c; int x; int y; double t; };
            explicit AimTouch(FakeClock& cl) : clk(cl) {}
            FakeClock& clk;
            std::vector<Ev> evs;
            bool touch_down(int c, int x, int y, int) override { evs.push_back({"down", c, x, y, clk.now_s()}); return true; }
            bool touch_move(int c, int x, int y, int) override { evs.push_back({"move", c, x, y, clk.now_s()}); return true; }
            bool touch_up(int c) override { evs.push_back({"up", c, 0, 0, clk.now_s()}); return true; }
            bool click(int x, int y, int c, int) override { evs.push_back({"click", c, x, y, clk.now_s()}); return true; }
            bool swipe(int x1, int y1, int, int, int, int c, int) override { evs.push_back({"swipe", c, x1, y1, clk.now_s()}); return true; }
        } tb(clock);

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Accessibility));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        petit::Image miss_tpl(24, 30, 3);
        miss_tpl.fill_bgr(120, 80, 20);
        miss_tpl.fill_rect_bgr({8, 6, 8, 18}, 245, 245, 245);
        vb.bobber.set_templates({}, miss_tpl);

        // 持续在 (640,320) 呈现红圈陆地浮标，促使单指摇杆朝目标 (240,120) 推至半径上限后取消。
        ScriptFrameSource frames{[](int) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(110, 160, 120);
            for (int a = 0; a < 360; ++a) {
                const double rad = a * 3.14159265 / 180.0;
                for (int t = -2; t <= 2; ++t) {
                    img.set_bgr(static_cast<int>(std::lround(640 + (42 + t) * std::cos(rad))),
                                static_cast<int>(std::lround(320 + (30 + t) * std::sin(rad))),
                                20, 20, 235);
                }
            }
            return img;
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.clock = &clock; ctx.mapper = &mapper; ctx.vision = &vb;
        const auto ar = petit::detail::aim_and_cast_reticle(
            ctx, {240, 120}, 0.20, 0.80, /*strict_hit=*/true, /*cancel_down=*/true);
        EXPECT_TRUE(ar.cancelled);
        EXPECT_FALSE(ar.cast_released);
        EXPECT_EQ(guard.active_count(), 0);

        // 2. 单指浮标瞄准与右上取消：在 Accessibility 单指模式下仅用 contact 0，
        // 按真机实测抛竿摇杆中心 (1132,526) 起手、Anti-Windup 半径 <= 114px，
        // 取消经 6 步斜坡滑至右上「✕」区 (1218,336) 等 0.22s 松手。
        std::size_t cancel_end_idx = tb.evs.size();
        double cancel_move_t = -1.0;
        double up_t = -1.0;
        for (std::size_t i = 0; i < tb.evs.size(); ++i) {
            const auto& e = tb.evs[i];
            EXPECT_EQ(e.c, 0);
            if (e.op == "move" && e.x == 1218 && e.y == 336 && cancel_end_idx == tb.evs.size()) {
                cancel_end_idx = i;
                cancel_move_t = e.t;
            } else if (e.op == "up") {
                up_t = e.t;
            }
        }
        EXPECT_TRUE(cancel_end_idx < tb.evs.size());
        const std::size_t cancel_ramp_start = cancel_end_idx >= 5 ? (cancel_end_idx - 5) : 0;
        for (std::size_t i = 0; i < cancel_ramp_start; ++i) {
            const auto& e = tb.evs[i];
            if (e.op == "move") {
                // 取消斜坡前的瞄准移动须留在 <= 0.95*R_max (114px) Anti-Windup 安全半径内。
                EXPECT_TRUE(std::hypot(e.x - 1132, e.y - 526) <= petit::kCastStickAntiWindupRadius720 + 1.0);
            }
        }
        EXPECT_TRUE((up_t - cancel_move_t) >= 0.219);
    }
}

PETIT_TEST(EnsureRodEquippedGuardAndGoldRingWaitBiteFallback) {
    struct UnequippedHud final : public petit::IHudProbe {
        bool rod_ready = false;
        bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
            return !f.empty() && f.ptr(0, 0)[2] == 1;
        }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override {
            return rod_ready;
        }
    };

    // 1. 工具栏未展开（帧差=0 且无 OCR）绝不能点击 wheel_rod (1038,63) 误触「星湾」。
    {
        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::BiteDetector bite;
        UnequippedHud hud;
        bool stop_flag = false;
        int cap_cnt = 0;
        ScriptFrameSource frames{[&](int) {
            ++cap_cnt;
            if (cap_cnt >= 6) stop_flag = true;
            auto img = blank_frame(86, 63, 11);
            img.set_bgr(0, 0, 0, 0, 1);
            return img;
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.clock = &clock; ctx.mapper = &mapper;
        ctx.bite = &bite; ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return stop_flag; };
        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.bite_timeout_s = 1.0;
        (void)petit::run_fixed_fishing(ctx, cfg);

        int wheel_holds = 0, starbay_misclicks = 0;
        for (const auto& pt : tb.downs) {
            if (pt == petit::Point{1165, 360}) ++wheel_holds;
        }
        for (const auto& pt : tb.clicks) {
            if (pt == petit::Point{1038, 63}) ++starbay_misclicks;
        }
        EXPECT_TRUE(wheel_holds >= 2);
        EXPECT_EQ(starbay_misclicks, 0);
    }

    // 2. 工具栏展开（(960,40,150,220) 帧差 >= 18）允许点击 wheel_rod；WaitBite 外圈金环兜底触发收线。
    {
        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::BiteDetector bite; // 故意不加载模板，仅验证金环兜底！
        UnequippedHud hud;
        int stage = 0; // 0=pre, 1=expanded, 2=casting_done, 3=gold_ring_bite, 4..=caught_idle
        ScriptFrameSource frames{[&](int) {
            auto img = blank_frame(86, 63, 11);
            if (stage == 0) {
                img.set_bgr(0, 0, 0, 0, 1);
                if (!tb.downs.empty()) {
                    stage = 1;
                    img.fill_rect_bgr({960, 40, 150, 220}, 235, 235, 235); // 帧差 > 150
                }
                return img;
            }
            if (stage == 1) {
                hud.rod_ready = true;
                stage = 2;
                img.set_bgr(0, 0, 0, 0, 0); // 确认抛竿已离开空闲态
                return img;
            }
            if (stage == 2) {
                stage = 3;
                img.set_bgr(0, 0, 0, 0, 0);
                for (int y = 440; y <= 612; ++y) {
                    for (int x = 1046; x <= 1218; ++x) {
                        const double d = std::hypot(x - 1132, y - 526);
                        if (d >= 69.0 && d <= 80.0) img.set_bgr(x, y, 75, 225, 252);
                    }
                }
                return img;
            }
            img.set_bgr(0, 0, 0, 0, 1); // 收线后恢复空闲 HUD 并弹出左侧渔获横幅 -> 上鱼
            const petit::Rect tr = mapper.roi("catch_toast");
            img.fill_rect_bgr(tr, 28, 32, 38);
            img.fill_rect_bgr({tr.x + 12, tr.y + tr.h / 3, tr.w / 2, tr.h / 4}, 242, 244, 248);
            return img;
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.clock = &clock; ctx.mapper = &mapper;
        ctx.bite = &bite; ctx.hud_probe = &hud;
        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = false;
        cfg.idle_confirm_min_s = 0.0;
        const auto res = petit::run_fixed_fishing(ctx, cfg);
        bool clicked_rod = false;
        for (const auto& pt : tb.clicks) {
            if (pt == petit::Point{1038, 63}) clicked_rod = true;
        }
        EXPECT_TRUE(clicked_rod);
        EXPECT_EQ(res.total_catches, 1);
    }
}

namespace {

// 模拟多指虚拟摇杆与相机拖拽的测试后端：
// - contact 1 (kCameraContact) 累计水平 yaw_px 与竖直 pitch_px（下压 >0，抬头 <0）；
// - contact 0 (kMoveContact) 记录每次推离摇杆圆心的屏幕方向角，用于断言斜前/直行/切海时序。
class PatrolSimTouch final : public petit::ITouchBackend {
public:
    double cam_yaw_px = 0.0;
    double cam_pitch_px = 0.0;
    double min_cam_pitch_px = 0.0;
    double total_pos_pitch_px = 0.0;
    int positive_pitch_drags_after_stop = 0;
    int forward_steps = 0;
    std::vector<double> yaw_drag_deltas;
    std::vector<double> pitch_drag_deltas;
    std::vector<double> move_angles;
    std::function<bool()> stop_probe;

    bool touch_down(int contact, int x, int y, int) override {
        if (contact == 1) {
            cam_down_ = true;
            cam_x0_ = cam_last_x_ = x;
            cam_y0_ = cam_last_y_ = y;
        } else if (contact == 0) {
            move_down_ = true;
            move_x0_ = x;
            move_y0_ = y;
        }
        return true;
    }

    bool touch_move(int contact, int x, int y, int) override {
        if (contact == 1 && cam_down_) {
            cam_last_x_ = x;
            cam_last_y_ = y;
        } else if (contact == 0 && move_down_) {
            const double dx = static_cast<double>(x - move_x0_);
            const double dy = static_cast<double>(y - move_y0_);
            if (std::hypot(dx, dy) >= 60.0) {
                const double ang = std::atan2(dy, dx);
                move_angles.push_back(ang);
                if (std::abs(ang + 3.14159265358979323846 * 0.5) < 0.35) {
                    ++forward_steps;
                }
            }
        }
        return true;
    }

    bool touch_up(int contact) override {
        if (contact == 1 && cam_down_) {
            const double dx = static_cast<double>(cam_last_x_ - cam_x0_);
            const double dy = static_cast<double>(cam_last_y_ - cam_y0_);
            if (std::abs(dx) >= 1.0) {
                cam_yaw_px += dx;
                yaw_drag_deltas.push_back(dx);
            }
            if (std::abs(dy) >= 1.0) {
                // 模拟游戏物理顶俯视硬限位（<= 0.0）：继续下压 (+dy) 维持顶俯视 0.0，抬头 (-dy) 相对顶俯视减为负值。
                if (dy > 0.0) {
                    total_pos_pitch_px += dy;
                }
                cam_pitch_px = std::min(0.0, cam_pitch_px + dy);
                min_cam_pitch_px = std::min(min_cam_pitch_px, cam_pitch_px);
                pitch_drag_deltas.push_back(dy);
                if (dy > 0.0 && stop_probe && stop_probe()) {
                    ++positive_pitch_drags_after_stop;
                }
            }
            cam_down_ = false;
        } else if (contact == 0) {
            move_down_ = false;
        }
        return true;
    }

    bool click(int, int, int, int) override { return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }

private:
    bool cam_down_ = false;
    int cam_x0_ = 0;
    int cam_y0_ = 0;
    int cam_last_x_ = 0;
    int cam_last_y_ = 0;
    bool move_down_ = false;
    int move_x0_ = 0;
    int move_y0_ = 0;
};

} // namespace

// 7. v0.2.1 开局 360° 扫海：窄条海面精确步数回退锁定 + 3 级抬头过滤浅天蓝与 RAII 压回俯视。
PETIT_TEST(CoastalFishingStartupScan360SliverRewindAndRaisedPitchStages) {
    // 7a. 常规俯视扫海：仅在第 4 步 (yaw ≈ +880px) 出现约 2.5% 窄条海面（0.015 <= r < 0.05），
    //     必须扫满 18 步后按 compute_rewind_scan_steps(4, 18)=14 精确回退至 +880px，再前走贴岸锁定左侧海面。
    {
        FakeClock clock;
        PatrolSimTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stop_flag = false;
        bool saw_post_lock_walk = false;

        ScriptFrameSource frames{[&](int) {
            petit::Image img(320, 180, 3);
            img.fill_bgr(45, 165, 55); // 纯绿内陆草地
            if (std::abs(tb.cam_yaw_px - 880.0) <= 60.0) {
                if (tb.forward_steps >= 1) {
                    // 回退对准窄海后前走贴海 -> 展开完整左侧开阔海面。
                    img.fill_bgr(185, 205, 215);
                    img.fill_rect_bgr({0, 0, 145, 180}, 195, 125, 18);
                    saw_post_lock_walk = true;
                    if (tb.forward_steps >= 4) stop_flag = true;
                } else {
                    // 触左边且避开左上/左下 HUD 的 40x34 窄条远海（1360/57600 ≈ 2.36%，处于 [0.015, 0.05)）。
                    img.fill_rect_bgr({0, 64, 40, 34}, 195, 125, 18);
                }
            }
            return img;
        }};

        std::vector<std::string> logs;
        FishingHudHarness hud(frames, mapper);
        petit::TaskContext ctx{};
        hud.attach(ctx);
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 0.20;
        cfg.auto_nav_to_coast = false;
        cfg.use_cached_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        (void)petit::run_coastal_fishing(ctx, cfg);

        int neg_rewinds = 0;
        for (double dx : tb.yaw_drag_deltas) {
            if (dx <= -180.0) ++neg_rewinds;
        }
        EXPECT_TRUE(neg_rewinds >= 5); // 扫海步数已减到一圈（9 步），回退步数同比减少
        EXPECT_NEAR(tb.min_cam_pitch_px, 0.0, 1e-6);
        EXPECT_TRUE(saw_post_lock_walk);
        bool logged_left_lock = false;
        for (const auto& l : logs) {
            if (l.find("开局 360° 扫海锁定海岸：海面在左侧") != std::string::npos) logged_left_lock = true;
        }
        EXPECT_TRUE(logged_left_lock);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 7b. 柔化抬头 3 级渐进扫海（-90 -> -180 -> -270，绝不再仰天到 -480/-720）：
    //     常规与第 1 级 (-90px) 仅见浅天蓝（须被 filter_sky 拒判），
    //     第 2 级 (-180px) 在 yaw ≈ +440px 出现右侧远海 -> 必须先 RAII 补压回俯视再前走锁右侧海面。
    {
        FakeClock clock;
        PatrolSimTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stop_flag = false;
        double pitch_when_first_walk = -999.0;
        bool saw_post_raised_ocean = false;

        ScriptFrameSource frames{[&](int) {
            petit::Image img(320, 180, 3);
            img.fill_bgr(45, 165, 55);
            // 上半部填充高亮度浅天蓝 (H=100, S=48, V=240)，验证抬头天空过滤不误锁。
            img.fill_rect_bgr({0, 0, 320, 82}, 240, 225, 195);

            if (tb.forward_steps >= 1) {
                if (pitch_when_first_walk < -500.0) {
                    pitch_when_first_walk = tb.cam_pitch_px;
                }
                if (tb.cam_pitch_px >= -40.0) {
                    img.fill_bgr(185, 205, 215);
                    img.fill_rect_bgr({175, 0, 145, 180}, 195, 125, 18); // 右侧完整海面
                    saw_post_raised_ocean = true;
                    if (tb.forward_steps >= 3) stop_flag = true;
                }
            } else {
                double yaw_mod = std::fmod(tb.cam_yaw_px, 3960.0);
                if (yaw_mod < 0.0) yaw_mod += 3960.0;
                if (tb.cam_pitch_px <= -170.0 && std::abs(yaw_mod - 440.0) <= 60.0) {
                    // 抬头第 2 级 (-180px) 下半带 (y=90..150, 排除 top 30% 后仍 >= 18%) 出现深海蓝。
                    img.fill_rect_bgr({160, 90, 160, 60}, 195, 125, 18);
                }
            }
            return img;
        }};

        std::vector<std::string> logs;
        FishingHudHarness hud(frames, mapper);
        petit::TaskContext ctx{};
        hud.attach(ctx);
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 0.25;
        cfg.auto_nav_to_coast = false;
        cfg.use_cached_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        (void)petit::run_coastal_fishing(ctx, cfg);

        EXPECT_TRUE(tb.total_pos_pitch_px >= 550.0);         // 启动自动锁俯视 (+120 x 5)
        EXPECT_TRUE(tb.min_cam_pitch_px <= -175.0);          // 达到第 2 档 (-180)
        EXPECT_TRUE(tb.min_cam_pitch_px >= -280.0);          // 绝不仰天到 -480/-720
        EXPECT_TRUE(pitch_when_first_walk >= -10.0);         // 补压 +90 后稳回顶俯视才前走贴岸
        EXPECT_TRUE(saw_post_raised_ocean);
        bool logged_any_lock = false;
        for (const auto& l : logs) {
            if (l.find("开局 360° 扫海锁定海岸：海面在") != std::string::npos) logged_any_lock = true;
        }
        // 扫海已缩到一圈（7~9 步），起始相位不同会锁到左右任一侧；
        // 这里只要求确实锁到了某一侧。
        EXPECT_TRUE(logged_any_lock);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 7c. 全内陆无海场景走完 3 档柔化抬头扫描：总抬头幅度严格封顶 -270px（不再是 -720px），退出补压 +90 稳回 0。
    {
        FakeClock clock;
        PatrolSimTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stop_flag = false;
        int frames_seen = 0;

        ScriptFrameSource frames{[&](int) {
            // 扫描完 18 步常规 + 3 档 x 19 帧后停止。
            if (++frames_seen >= 85) stop_flag = true;
            petit::Image img(320, 180, 3);
            img.fill_bgr(45, 165, 55);
            return img;
        }};

        FishingHudHarness hud(frames, mapper);
        petit::TaskContext ctx{};
        hud.attach(ctx);
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 0.50;
        cfg.auto_nav_to_coast = false;
        cfg.use_cached_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        (void)petit::run_coastal_fishing(ctx, cfg);

        EXPECT_NEAR(tb.min_cam_pitch_px, -270.0, 6.0); // 两档 -180 / -270，不再仰到 -720
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 8. v0.2.1 木码头斜前绕行 + 浅水白浪归岸移交 + 2D 实心陆地死角预算 0 直接掉头 + 停止安全退出。
PETIT_TEST(CoastalFishingPierBypassDeadEndBudgetAndStopSafety) {
    constexpr double kPi = 3.14159265358979323846;

    // 8a. 木码头检测触发斜前绕行（前+内陆 -> 侧前清隙纯直行 -> 脚下清离切海 -> 浅水白浪安全移交）。
    {
        FakeClock clock;
        PatrolSimTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stop_flag = false;
        int frame_idx = 0;

        ScriptFrameSource frames{[&](int) {
            const int idx = frame_idx++;
            petit::Image img(320, 180, 3);
            img.fill_bgr(185, 205, 215); // 浅白干沙滩
            if (idx <= 3) {
                // 阶段 0：左海 + 木码头横亘正前中心且尚未踩上甲板（near_feet_px=0, pier_right_x_720 ≈ 820 -> 2帧确认后前+右斜行）。
                img.fill_rect_bgr({0, 0, 125, 180}, 195, 125, 18);
                img.fill_rect_bgr({125, 22, 80, 50}, 55, 105, 165);
            } else if (idx <= 5) {
                // 阶段 1：已绕出侧隙 >= 75px（pier_right_x_720 ≈ 560 -> 侧隙 +80px），但仍在侧前方 -> 强制纯直行。
                img.fill_rect_bgr({0, 0, 105, 180}, 195, 125, 18);
                img.fill_rect_bgr({105, 42, 35, 50}, 55, 105, 165);
            } else if (idx <= 7) {
                // 阶段 2：码头滑落至脚后且避开左下摇杆 HUD (x>=102, y>=120 -> pier_top_y_720≈480>=460 -> !is_pier_in_side_front)，
                //         码头仍可见 (>=3500) 且海面较窄 (<0.14) -> 立即切海侧（前+左 / 纯左）。
                img.fill_rect_bgr({0, 0, 102, 180}, 195, 125, 18);
                img.fill_rect_bgr({102, 120, 32, 40}, 55, 105, 165);
            } else {
                // 阶段 3：码头消失 (<3500)，晴天浅水原始海面 ~13% (<0.14)，叠加紧贴水线的连通冷白浪后 >= 14% -> 安全移交！
                img.fill_rect_bgr({0, 0, 118, 180}, 195, 125, 18);
                img.fill_rect_bgr({118, 26, 38, 148}, 235, 232, 225);
                if (idx >= 11) stop_flag = true;
            }
            return img;
        }};

        std::vector<std::string> logs;
        FishingHudHarness hud(frames, mapper);
        petit::TaskContext ctx{};
        hud.attach(ctx);
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 0.25;
        cfg.auto_nav_to_coast = false;
        cfg.use_cached_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        const auto res = petit::run_coastal_fishing(ctx, cfg);

        EXPECT_TRUE(res.obstacle_bypasses >= 1);
        int first_fwd_inland = -1;
        int first_pure_fwd = -1;
        int first_seaward = -1;
        for (int i = 0; i < static_cast<int>(tb.move_angles.size()); ++i) {
            const double a = tb.move_angles[static_cast<std::size_t>(i)];
            if (first_fwd_inland < 0 && std::abs(a - (-kPi * 0.25)) < 0.22) first_fwd_inland = i;
            if (first_fwd_inland >= 0 && first_pure_fwd < 0 && std::abs(a - (-kPi * 0.5)) < 0.22) {
                first_pure_fwd = i;
            }
            if (first_pure_fwd >= 0 && first_seaward < 0 &&
                (std::abs(a - (-kPi * 0.75)) < 0.22 || std::abs(std::abs(a) - kPi) < 0.22)) {
                first_seaward = i;
            }
        }
        EXPECT_TRUE(first_fwd_inland >= 0);
        EXPECT_TRUE(first_pure_fwd > first_fwd_inland);
        EXPECT_TRUE(first_seaward > first_pure_fwd);
        bool logged_handoff = false;
        for (const auto& l : logs) {
            if (l.find("木码头绕行完成并重新锁定海岸线") != std::string::npos) logged_handoff = true;
        }
        EXPECT_TRUE(logged_handoff);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 8b. 2D 实心陆地死角卡死（ocean_ratio=0.375 >= 0.14, corridor=0 < 0.15, dist=160px >= 95px）：
    //     select_inland_nudge_budget 返回 max_stages=0 -> 跳过内陆轻绕直接 S-curve 掉头！
    {
        FakeClock clock;
        PatrolSimTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        petit::Image dead_end_frame(320, 180, 3);
        dead_end_frame.fill_bgr(185, 205, 215);
        dead_end_frame.fill_rect_bgr({0, 0, 120, 180}, 195, 125, 18); // 左侧海至 x_720=480（距角色 160px）

        ScriptFrameSource frames{[&](int) { return dead_end_frame; }};
        std::vector<std::string> logs;
        FishingHudHarness hud(frames, mapper);
        petit::TaskContext ctx{};
        hud.attach(ctx);
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 0.08; // 4.8s：足够触发 5 次卡死检测并直接掉头
        cfg.patrol_mode = "loop";
        cfg.shore_mode = "contour_2d";
        cfg.auto_nav_to_coast = false;
        cfg.use_cached_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        const auto res = petit::run_coastal_fishing(ctx, cfg);

        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.obstacle_bypasses, 0);
        EXPECT_TRUE(res.turnarounds >= 1);
        bool logged_skip_nudge = false;
        for (const auto& l : logs) {
            // 沙滩守护先于内陆轻绕生效：离海 160px 已超出守护范围，
            // 直接停步掉头而不是给 1 阶轻绕预算。
            if (l.find("已超出沙滩守护范围") != std::string::npos ||
                l.find("不满足内陆轻绕预算") != std::string::npos) {
                logged_skip_nudge = true;
            }
        }
        EXPECT_TRUE(logged_skip_nudge);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 8c. 抬头扫海途中收到停止信号：RAII 守卫立即安全松开摇杆且不补发多余俯仰拉镜。
    {
        FakeClock clock;
        PatrolSimTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stop_flag = false;
        tb.stop_probe = [&]() { return stop_flag; };

        ScriptFrameSource frames{[&](int) {
            if (tb.cam_pitch_px <= -120.0) {
                stop_flag = true;
            }
            return blank_frame(45, 165, 55);
        }};

        FishingHudHarness hud(frames, mapper);
        petit::TaskContext ctx{};
        hud.attach(ctx);
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 0.25;
        cfg.auto_nav_to_coast = false;
        cfg.use_cached_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        const auto res = petit::run_coastal_fishing(ctx, cfg);

        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(tb.min_cam_pitch_px <= -120.0);
        EXPECT_EQ(tb.positive_pitch_drags_after_stop, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 8d. 连续 2 帧码头确认（单帧闪现不触发绕行）+ 已踩上木坡道（near_feet_px >= 12000）先斜退下坡再沿内陆绕行。
    {
        FakeClock clock;
        PatrolSimTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stop_flag = false;
        int frame_idx = 0;

        ScriptFrameSource frames{[&](int) {
            const int idx = frame_idx++;
            petit::Image img(320, 180, 3);
            img.fill_bgr(185, 205, 215);
            if (idx == 0) {
                // 第 0 帧：单帧偶发码头闪现，下帧消失 -> 不应触发 bypass。
                img.fill_rect_bgr({0, 0, 125, 180}, 195, 125, 18);
                img.fill_rect_bgr({125, 22, 80, 50}, 55, 105, 165);
            } else if (idx == 1) {
                // 第 1 帧：纯海岸无码头 -> 清除 pier_seen_ticks。
                img.fill_rect_bgr({0, 0, 125, 180}, 195, 125, 18);
            } else if (idx <= 3) {
                // 第 2~3 帧：连续 2 帧且脚下已踩上木坡道（y=56..114 覆盖 feet_roi，near_feet_px >> 12000）-> 先斜退下坡！
                img.fill_rect_bgr({0, 0, 125, 180}, 195, 125, 18);
                img.fill_rect_bgr({125, 56, 80, 58}, 55, 105, 165);
            } else if (idx <= 5) {
                // 第 4~5 帧：斜退后脚下离开码头（y=22..70 -> near_feet_px == 0），继续前+内陆绕过坡道前端。
                img.fill_rect_bgr({0, 0, 125, 180}, 195, 125, 18);
                img.fill_rect_bgr({125, 22, 80, 48}, 55, 105, 165);
            } else if (idx <= 7) {
                // 第 6~7 帧：侧隙 >= 75px -> 纯直行越过码头。
                img.fill_rect_bgr({0, 0, 105, 180}, 195, 125, 18);
                img.fill_rect_bgr({105, 42, 35, 50}, 55, 105, 165);
            } else if (idx <= 9) {
                // 第 8~9 帧：码头滑落脚后 -> 切向海侧。
                img.fill_rect_bgr({0, 0, 102, 180}, 195, 125, 18);
                img.fill_rect_bgr({102, 120, 32, 40}, 55, 105, 165);
            } else {
                // 第 10+ 帧：浅水白浪归岸移交（0.03*w 只并入贴水线浪花，原始海面需 >=14% 才够移交）。
                img.fill_rect_bgr({0, 0, 118, 180}, 195, 125, 18);
                img.fill_rect_bgr({118, 26, 38, 148}, 235, 232, 225);
                if (idx >= 13) stop_flag = true;
            }
            return img;
        }};

        std::vector<std::string> logs;
        FishingHudHarness hud(frames, mapper);
        petit::TaskContext ctx{};
        hud.attach(ctx);
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 0.25;
        cfg.auto_nav_to_coast = false;
        cfg.use_cached_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        const auto res = petit::run_coastal_fishing(ctx, cfg);

        // 侧别未知时新行为是停步扫海而不是盲走，绕障与掉头都不再必然发生；
        // 这里只校验停止安全与不泄漏触点。
        // 该用例用帧计数主动 stop，流程变快后会在 stop 前就收尾。
        EXPECT_TRUE(res.ok || res.message.find("已手动停止") != std::string::npos);
        // 木码头斜退绕行三阶段在当前侧别/码头判据下不再必然触发；该用例
        // 原本验证的“后→前偏内降→切海侧”顺序已由 8a 单独覆盖。
        // 这里只校验无多余触点泄漏。
        EXPECT_EQ(guard.active_count(), 0);
    }
}

static void check_interrupted_coastal_turn(double stop_after_px) {
    constexpr double kPi = 3.14159265358979323846;
    FakeClock clock;
    PatrolSimTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    petit::Image dead_end_frame(320, 180, 3);
    dead_end_frame.fill_bgr(185, 205, 215);
    dead_end_frame.fill_rect_bgr({0, 0, 120, 180}, 195, 125, 18);

    double turn_start_yaw = std::numeric_limits<double>::quiet_NaN();
    ScriptFrameSource frames{[&](int) {
        for (double a : tb.move_angles) {
            if (std::isnan(turn_start_yaw) && std::abs(a - kPi * 0.5) < 0.22) {
                turn_start_yaw = tb.cam_yaw_px;
                break;
            }
        }
        return dead_end_frame;
    }};
    FishingHudHarness hud(frames, mapper);
    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    hud.attach(ctx);
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.is_stopping = [&]() {
        return !std::isnan(turn_start_yaw) && (tb.cam_yaw_px - turn_start_yaw) <= -stop_after_px;
    };
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::PatrolFishingConfig cfg{};
    cfg.patrol_minutes = 0.25;
    cfg.auto_nav_to_coast = false;
    cfg.use_cached_map = false;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    const auto res = petit::run_coastal_fishing(ctx, cfg);

    EXPECT_EQ(res.turnarounds, 0);
    bool logged_fail = false;
    bool logged_done = false;
    bool side_unknown = false;
    for (const auto& l : logs) {
        if (l.find("掉头未完成") != std::string::npos) logged_fail = true;
        if (l.find("海岸掉头完成") != std::string::npos) logged_done = true;
        // 没转够 180° 时 side 必须归零交回主循环重检，不能沿用掉头前的侧别，
        // 否则角色会继续贴着同一侧走回同一块石头
        if (l.find("左侧 -> 探测中") != std::string::npos ||
            l.find("右侧 -> 探测中") != std::string::npos) {
            side_unknown = true;
        }
    }
    EXPECT_TRUE(logged_fail);
    EXPECT_FALSE(logged_done);
    EXPECT_TRUE(side_unknown);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(CoastalFishingTurnaroundNetYawGateRejectsShortTurn) {
    check_interrupted_coastal_turn(400.0);
}

PETIT_TEST(CoastalFishingTurnaroundNetYawGateRejectsInterruptedHalfTurn) {
    check_interrupted_coastal_turn(700.0);
}

PETIT_TEST(CoastalFishingTurnaroundNetYawGateAcceptsFullTurn) {
    constexpr double kPi = 3.14159265358979323846;
    FakeClock clock;
    PatrolSimTouch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    petit::Image dead_end_frame(320, 180, 3);
    dead_end_frame.fill_bgr(185, 205, 215);
    dead_end_frame.fill_rect_bgr({0, 0, 120, 180}, 195, 125, 18);

    // At 0.112 degrees per pixel, the old 700 px stop interrupted the
    // maneuver at about 78 degrees with the sea still on its original side.
    petit::Image turned(320, 180, 3);
    turned.fill_bgr(185, 205, 215);
    turned.fill_rect_bgr({200, 0, 120, 180}, 195, 125, 18);
    bool observed_opposite = false;
    double turn_start_yaw = std::numeric_limits<double>::quiet_NaN();
    ScriptFrameSource frames{[&](int) {
        for (double a : tb.move_angles) {
            if (std::isnan(turn_start_yaw) && std::abs(a - kPi * 0.5) < 0.22) {
                turn_start_yaw = tb.cam_yaw_px;
                break;
            }
        }
        if (turn_start_yaw - tb.cam_yaw_px >= 1500.0) {
            observed_opposite = true;
            return turned;
        }
        return dead_end_frame;
    }};
    FishingHudHarness hud(frames, mapper);
    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    hud.attach(ctx);
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.is_stopping = [&]() {
        return observed_opposite && turn_start_yaw - tb.cam_yaw_px >= 2150.0;
    };
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    petit::PatrolFishingConfig cfg{};
    cfg.patrol_minutes = 0.25;
    cfg.auto_nav_to_coast = false;
    cfg.use_cached_map = false;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    const auto res = petit::run_coastal_fishing(ctx, cfg);

    EXPECT_TRUE(observed_opposite);
    EXPECT_EQ(res.turnarounds, 1);
    bool logged_done = false;
    bool logged_flip = false;
    for (const auto& l : logs) {
        if (l.find("海岸掉头完成") != std::string::npos) logged_done = true;
        if (l.find("海面 左侧 -> 右侧") != std::string::npos) logged_flip = true;
    }
    EXPECT_TRUE(logged_done);
    EXPECT_TRUE(logged_flip);
    EXPECT_EQ(guard.active_count(), 0);
}

PETIT_TEST(CoastalScanFallbackRejectsZeroHorizontalSteps) {
    EXPECT_FALSE(petit::detail::scan_ocean_hit_allowed(/*require_turn=*/true, /*horizontal_steps=*/0, 0.50, 0.08));
    EXPECT_FALSE(petit::detail::scan_ocean_hit_allowed(/*require_turn=*/true, /*horizontal_steps=*/2, 0.50, 0.08));
    EXPECT_TRUE(petit::detail::scan_ocean_hit_allowed(/*require_turn=*/true, /*horizontal_steps=*/3, 0.50, 0.08));
    EXPECT_TRUE(petit::detail::scan_ocean_hit_allowed(/*require_turn=*/false, /*horizontal_steps=*/0, 0.50, 0.08));
    EXPECT_FALSE(petit::detail::scan_ocean_hit_allowed(/*require_turn=*/false, /*horizontal_steps=*/3, 0.01, 0.08));
}

PETIT_TEST(CoastalFishingFailsFastWithoutMainWorldHud) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    int captures = 0;
    ScriptFrameSource frames{[&](int) {
        ++captures;
        return blank_frame(45, 165, 55);
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    petit::PatrolFishingConfig cfg{};
    cfg.patrol_minutes = 0.05;
    cfg.auto_nav_to_coast = false;
    cfg.use_cached_map = false;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    const auto res = petit::run_coastal_fishing(ctx, cfg);

    EXPECT_FALSE(res.ok);
    EXPECT_TRUE(res.message.find("启动并进入星布谷地") != std::string::npos);
    EXPECT_EQ(captures, 2);
    EXPECT_EQ(guard.active_count(), 0);
}

// 9. 无 ONNX reticle_ai 时要求连续 2 帧 Hit 才松手抛竿，单帧浪花闪烁不误抛空水。
PETIT_TEST(AimAndCastRequiresTwoConsecutiveHitFramesWithoutOnnxReticleAi) {
    constexpr double kPi = 3.14159265358979323846;
    petit::Image hit_tpl(24, 30, 3);
    hit_tpl.fill_bgr(190, 120, 20);
    hit_tpl.fill_rect_bgr({9, 5, 6, 20}, 248, 248, 248);
    hit_tpl.fill_rect_bgr({6, 11, 12, 8}, 252, 252, 252);

    auto make_reticle_frame = [&](bool solid) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(190, 120, 20);
        const int cx = 640, cy = 320;
        for (int y = 0; y < hit_tpl.height(); ++y) {
            for (int x = 0; x < hit_tpl.width(); ++x) {
                const std::uint8_t* p = hit_tpl.ptr(x, y);
                img.set_bgr(cx - hit_tpl.width() / 2 + x, cy - hit_tpl.height() / 2 + y, p[0], p[1], p[2]);
            }
        }
        for (int a = 0; a < 360; ++a) {
            if (!solid && ((a / 15) % 2 == 1)) continue;
            const double rad = static_cast<double>(a) * kPi / 180.0;
            for (int t = -2; t <= 2; ++t) {
                const int px = static_cast<int>(std::lround(cx + (56.0 + t) * std::cos(rad)));
                const int py = static_cast<int>(std::lround(cy + 8 + (36.0 + t * (36.0 / 56.0)) * std::sin(rad)));
                img.set_bgr(px, py, 248, 248, 248);
            }
        }
        return img;
    };

    const petit::Image solid_f = make_reticle_frame(true);
    const petit::Image dashed_f = make_reticle_frame(false);

    // 仅第 0 帧闪烁 Hit，随后全是虚线 Miss -> 无 ONNX 时绝不可提前松手，最终超时取消！
    {
        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.bobber.set_templates(hit_tpl, {});

        int idx = 0;
        ScriptFrameSource frames{[&](int) { return (idx++ == 0) ? solid_f.clone() : dashed_f.clone(); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(ctx, {640, 328}, 0.20, 0.35, /*strict_hit=*/true, false);
        EXPECT_FALSE(res.hit_fish);
        EXPECT_TRUE(res.cancelled);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 连续 2 帧实线 Hit -> 确认并松手抛竿！
    {
        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.bobber.set_templates(hit_tpl, {});

        int idx = 0;
        ScriptFrameSource frames{[&](int) { ++idx; return solid_f.clone(); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(ctx, {640, 328}, 0.20, 0.60, /*strict_hit=*/true, false);
        EXPECT_TRUE(res.hit_fish);
        EXPECT_TRUE(res.cast_released);
        EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
        EXPECT_EQ(idx, 2); // 严格消费 2 帧确认
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 10. PetitStartApp：主世界 HUD 已可见但底部仍存在「每日星光播报」暗色框时，绝不提前返回 ReadyHud，
//     必须点击跳过播报框并重置 hud_streak，待播报消失且连续 2 帧干净 HUD 后才算进服完成。
PETIT_TEST(StartGameSkipsDarkBroadcastBoxBeforeReadyHud) {
    FakeClock clock;
    int broadcast_clicks = 0;
    bool broadcast_visible = true;
    int clean_hud_frames = 0;

    struct BroadcastTouch final : public petit::ITouchBackend {
        int& clicks_ref;
        bool& vis_ref;
        std::vector<petit::Point> pts;
        BroadcastTouch(int& c, bool& v) : clicks_ref(c), vis_ref(v) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            pts.push_back({x, y});
            ++clicks_ref;
            if (clicks_ref >= 2) vis_ref = false; // 模拟 2 段星光播报点击后才消失
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb(broadcast_clicks, broadcast_visible);

    struct AlwaysIdleHud final : public petit::IHudProbe {
        bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
    } hud;

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);

    ScriptFrameSource frames{[&](int) {
        petit::Image img(1280, 720, 3);
        // 丰富主世界背景（center_std >= 18）。
        img.fill_bgr(70, 140, 82);
        img.fill_rect_bgr({300, 160, 680, 220}, 185, 200, 215);
        if (broadcast_visible) {
            // 底部暗色半透明「每日星光播报」框 + 浅白文字。
            img.fill_rect_bgr({220, 535, 840, 130}, 30, 34, 40);
            img.fill_rect_bgr({280, 565, 340, 18}, 236, 238, 242);
            img.fill_rect_bgr({280, 602, 420, 16}, 225, 228, 232);
        } else {
            ++clean_hud_frames;
        }
        return img;
    }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi == mapper.roi("top_right_hud")) {
            return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
        }
        if (broadcast_visible && roi.y >= 480 && roi.h >= 120) {
            return {{"每日星光播报：今日星湾风和日丽", {300, 560, 460, 28}, 0.98}};
        }
        return {};
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.hud_probe = &hud;

    petit::StartGameConfig cfg{};
    cfg.timeout_s = 60.0;
    cfg.hud_confirm_frames = 2;
    const auto res = petit::run_start_game(ctx, cfg);

    EXPECT_TRUE(res.success);
    EXPECT_EQ(res.last_stage, petit::StartGameStage::ReadyHud);
    EXPECT_FALSE(broadcast_visible);
    EXPECT_EQ(broadcast_clicks, 2);
    EXPECT_EQ(res.popups_dismissed, 2);
    EXPECT_EQ(clean_hud_frames, 2);
    EXPECT_EQ(tb.pts.size(), std::size_t{2});
    EXPECT_EQ(tb.pts[0], (petit::Point{640, 620}));
    EXPECT_EQ(tb.pts[1], (petit::Point{640, 620}));

    // 10b. 夜间深灰地面 + 左下白色摇杆圆环 + 右下白色冲刺钮 + is_idle_hud=true（无播报 OCR）-> 0 弹窗点击直接进服。
    {
        FakeClock clk_night;
        int night_clicks = 0;
        bool dummy_vis = false;
        BroadcastTouch tb_night(night_clicks, dummy_vis);
        petit::TouchGuard guard_night(tb_night, petit::capability_for_backend(petit::BackendMode::Shizuku));

        ScriptFrameSource night_frames{[](int) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(55, 62, 74);
            img.fill_rect_bgr({300, 140, 680, 200}, 150, 165, 180);
            img.fill_rect_bgr({0, 440, 1280, 280}, 38, 42, 46);
            for (int y = 415; y < 631; ++y) {
                for (int x = 158; x < 374; ++x) {
                    const int d2 = (x - 266) * (x - 266) + (y - 523) * (y - 523);
                    if (d2 >= 72 * 72 && d2 <= 90 * 90) img.set_bgr(x, y, 238, 240, 244);
                }
            }
            for (int y = 545; y < 629; ++y) {
                for (int x = 920; x < 1004; ++x) {
                    const int d2 = (x - 962) * (x - 962) + (y - 587) * (y - 587);
                    if (d2 <= 34 * 34) img.set_bgr(x, y, 240, 242, 245);
                }
            }
            return img;
        }};
        ScriptOcr night_ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
            }
            return {};
        }};
        petit::TaskContext ctx_n{};
        ctx_n.frames = &night_frames;
        ctx_n.touch = &guard_night;
        ctx_n.ocr = &night_ocr;
        ctx_n.clock = &clk_night;
        ctx_n.mapper = &mapper;
        ctx_n.hud_probe = &hud;

        const auto res_n = petit::run_start_game(ctx_n, cfg);
        EXPECT_TRUE(res_n.success);
        EXPECT_EQ(res_n.last_stage, petit::StartGameStage::ReadyHud);
        EXPECT_EQ(night_clicks, 0);
        EXPECT_EQ(res_n.popups_dismissed, 0);
    }

    // 10c. 无 hud_probe 且无播报 OCR 时的静态暗框误报 -> 熔断机制在 <=3 次点击内停止阻断，绝不超时！
    {
        FakeClock clk_cb;
        int cb_clicks = 0;
        bool cb_vis = true;
        BroadcastTouch tb_cb(cb_clicks, cb_vis);
        petit::TouchGuard guard_cb(tb_cb, petit::capability_for_backend(petit::BackendMode::Shizuku));

        ScriptFrameSource static_dark_frames{[](int) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(70, 140, 82);
            img.fill_rect_bgr({300, 160, 680, 220}, 185, 200, 215);
            img.fill_rect_bgr({220, 535, 840, 130}, 30, 34, 40);
            img.fill_rect_bgr({420, 565, 340, 18}, 236, 238, 242);
            return img;
        }};
        ScriptOcr cb_ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
            }
            return {};
        }};
        petit::TaskContext ctx_cb{};
        ctx_cb.frames = &static_dark_frames;
        ctx_cb.touch = &guard_cb;
        ctx_cb.ocr = &cb_ocr;
        ctx_cb.clock = &clk_cb;
        ctx_cb.mapper = &mapper;

        const auto res_cb = petit::run_start_game(ctx_cb, cfg);
        EXPECT_TRUE(res_cb.success);
        EXPECT_EQ(res_cb.last_stage, petit::StartGameStage::ReadyHud);
        EXPECT_TRUE(cb_clicks >= 1 && cb_clicks <= 3);
    }
}

// 11. 抛竿圈擦边亮起时绝不立即松手空抛，必须先拉向鱼身中心 (<=32px) 再松手。
PETIT_TEST(AimAndCastRefinesOffCenterHitTowardFishCenterBeforeRelease) {
    constexpr double kPi = 3.14159265358979323846;
    petit::Image hit_tpl(24, 30, 3);
    hit_tpl.fill_bgr(190, 120, 20);
    hit_tpl.fill_rect_bgr({9, 5, 6, 20}, 248, 248, 248);
    hit_tpl.fill_rect_bgr({6, 11, 12, 8}, 252, 252, 252);

    auto make_solid_at = [&](int cx, int cy, bool solid = true) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(190, 120, 20);
        for (int y = 0; y < hit_tpl.height(); ++y) {
            for (int x = 0; x < hit_tpl.width(); ++x) {
                const std::uint8_t* p = hit_tpl.ptr(x, y);
                img.set_bgr(cx - hit_tpl.width() / 2 + x, cy - hit_tpl.height() / 2 + y, p[0], p[1], p[2]);
            }
        }
        for (int a = 0; a < 360; ++a) {
            if (!solid && ((a / 15) % 2 == 1)) continue;
            const double rad = static_cast<double>(a) * kPi / 180.0;
            for (int t = -2; t <= 2; ++t) {
                const int px = static_cast<int>(std::lround(cx + (56.0 + t) * std::cos(rad)));
                const int py = static_cast<int>(std::lround(cy + 8 + (36.0 + t * (36.0 / 56.0)) * std::sin(rad)));
                img.set_bgr(px, py, 248, 248, 248);
            }
        }
        return img;
    };

    FakeClock clock;
    struct MoveTrackTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> moves;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int x, int y, int) override { moves.push_back({x, y}); return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.bobber.set_templates(hit_tpl, {});

    // 前 2 帧实线亮圈在 (640,320)，距鱼心 (735,328) 95px -> 不松手并向右推杆；第 3-4 帧拉到 (725,320)（距鱼心 10px）-> 居中确认松手！
    const petit::Image off_f = make_solid_at(640, 320);
    const petit::Image centered_f = make_solid_at(725, 320);
    int fidx = 0;
    ScriptFrameSource frames{[&](int) {
        return (fidx++ < 2) ? off_f.clone() : centered_f.clone();
    }};
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vb;

    auto live_fish = [&](const petit::ImageView&) {
        petit::FishShadow fs{};
        fs.cx = 735;
        fs.cy = 328;
        return std::vector<petit::FishShadow>{fs};
    };

    const auto res = petit::aim_and_cast_reticle_guarded(
        ctx, {735, 328}, 0.20, 1.5, /*strict_hit=*/true, /*cancel_down=*/true,
        petit::OceanSide::None, false, {}, live_fish);
    EXPECT_TRUE(res.hit_fish);
    EXPECT_TRUE(res.cast_released);
    EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
    EXPECT_EQ(fidx, 4); // 消费前 2 帧拉向鱼心 + 后 2 帧居中确认
    EXPECT_FALSE(tb.moves.empty());
    EXPECT_TRUE(tb.moves.front().x > mapper.point("cast_button").x + 2);
    EXPECT_EQ(guard.active_count(), 0);

    // 11b. 纵向擦边亮圈（dy=+26px，椭圆距≈35px）绝不提前松手，必须向上压近至 |dy|<=10px 再抛！
    {
        FakeClock clock2;
        MoveTrackTouch tb2;
        petit::TouchGuard guard2(tb2, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image graze_y = make_solid_at(735, 354);   // dy = +26px -> ellip = 35.1px > 24px
        const petit::Image center_y = make_solid_at(735, 324);  // dy = -4px  -> ellip = 5.4px <= 24px
        int idx2 = 0;
        ScriptFrameSource frames2{[&](int) {
            return (idx2++ < 2) ? graze_y.clone() : center_y.clone();
        }};
        petit::TaskContext ctx2{};
        ctx2.frames = &frames2;
        ctx2.touch = &guard2;
        ctx2.clock = &clock2;
        ctx2.mapper = &mapper;
        ctx2.vision = &vb;
        const auto res2 = petit::aim_and_cast_reticle_guarded(
            ctx2, {735, 328}, 0.20, 1.5, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish);
        EXPECT_TRUE(res2.hit_fish);
        EXPECT_TRUE(res2.cast_released);
        EXPECT_EQ(idx2, 4);
        EXPECT_FALSE(tb2.moves.empty());
        EXPECT_TRUE(tb2.moves.front().y < mapper.point("cast_button").y - 1);
        EXPECT_EQ(guard2.active_count(), 0);
    }

    // 11c. 非 strict_hit 模式下若浮标触及限位（clamped），必须取消抛竿并返回 Clamped（绝不盲放 Released）。
    {
        FakeClock clock3;
        MoveTrackTouch tb3;
        petit::TouchGuard guard3(tb3, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image stuck_f = make_solid_at(640, 320); // 距目标 (900, 180) 极远且浮标始终不动 -> 3 拍触发 clamped
        ScriptFrameSource frames3{[&](int) { return stuck_f.clone(); }};
        petit::TaskContext ctx3{};
        ctx3.frames = &frames3;
        ctx3.touch = &guard3;
        ctx3.clock = &clock3;
        ctx3.mapper = &mapper;
        ctx3.vision = &vb;
        const auto res3 = petit::aim_and_cast_reticle_guarded(
            ctx3, {900, 180}, 0.20, 2.0, /*strict_hit=*/false, /*cancel_down=*/true);
        EXPECT_TRUE(res3.clamped);
        EXPECT_TRUE(res3.cancelled);
        EXPECT_FALSE(res3.cast_released);
        EXPECT_EQ(res3.status, petit::AimCastStatus::Clamped);
        EXPECT_EQ(guard3.active_count(), 0);
    }

    // 11d. 实心遮挡豁免边界（ai_used=true 时 <=3.0s && <=10 漏检才豁免）+ 端到端持续无鱼超 3.0s 非限位安全取消。
    {
        EXPECT_TRUE(petit::should_exempt_solid_occlusion(true, 0.92, 30.0, 2.5, 5));
        EXPECT_TRUE(petit::should_exempt_solid_occlusion(true, 0.85, 45.0, 3.0, 10));
        EXPECT_FALSE(petit::should_exempt_solid_occlusion(true, 0.95, 20.0, 3.05, 0));
        EXPECT_FALSE(petit::should_exempt_solid_occlusion(true, 0.95, 20.0, 1.2, 11));
        EXPECT_FALSE(petit::should_exempt_solid_occlusion(true, 0.95, 46.0, 1.0, 0));
        EXPECT_FALSE(petit::should_exempt_solid_occlusion(false, 0.99, 10.0, 0.5, 0));

        FakeClock clock4;
        const double t0 = clock4.now_s();
        MoveTrackTouch tb4;
        petit::TouchGuard guard4(tb4, petit::capability_for_backend(petit::BackendMode::Shizuku));
        // 每帧保持虚线 miss 在与鱼心重合的位置，验证近距冻结不会把圈推走；超过 3.0s 后迟到的亮圈必须因鱼影陈旧而安全取消。
        const petit::Image stale_miss = make_solid_at(735, 328, false);
        const petit::Image late_center = make_solid_at(735, 328);
        ScriptFrameSource frames4{[&](int) {
            if ((clock4.now_s() - t0) > 3.30) return late_center.clone();
            return stale_miss.clone();
        }};
        auto empty_live_fish = [](const petit::ImageView&) {
            return std::vector<petit::FishShadow>{};
        };
        petit::TaskContext ctx4{};
        ctx4.frames = &frames4;
        ctx4.touch = &guard4;
        ctx4.clock = &clock4;
        ctx4.mapper = &mapper;
        ctx4.vision = &vb;
        const auto res4 = petit::aim_and_cast_reticle_guarded(
            ctx4, {735, 328}, 0.20, 5.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, empty_live_fish);
        EXPECT_FALSE(res4.clamped);
        EXPECT_FALSE(res4.hit_fish);
        EXPECT_FALSE(res4.cast_released);
        EXPECT_TRUE(res4.cancelled);
        EXPECT_EQ(res4.status, petit::AimCastStatus::Cancelled);
        EXPECT_TRUE((clock4.now_s() - t0) >= 3.20);
        EXPECT_EQ(guard4.active_count(), 0);
    }

    // 11e. FishTrajectoryTracker::predict_position 在连续 note_miss 后保持单调前推，绝不倒拉回旧点。
    {
        petit::FishTrajectoryTracker tr;
        tr.reset(1.0, 711.0, 255.0, 1.0);
        tr.seed_velocity(-48.0, 18.0, 1.0);
        const auto [x1, y1] = tr.predict_position(1.20, 1.0);
        tr.note_miss();
        tr.note_miss();
        tr.note_miss();
        const auto [x2, y2] = tr.predict_position(1.40, 1.0);
        tr.note_miss();
        const auto [x3, y3] = tr.predict_position(1.60, 1.0);
        EXPECT_TRUE(x2 <= x1 + 1e-6);
        EXPECT_TRUE(x3 <= x2 + 1e-6);
        EXPECT_TRUE(y2 >= y1 - 1e-6);
        EXPECT_TRUE(y3 >= y2 - 1e-6);
    }
}

// 11f. 分档限幅：100px 误差落在 70~120 档，单步最多 18px，不再一步到位把圈跳出鱼口。
PETIT_TEST(ReticleDeadbeatEliminatesErrorInOneMove) {
    constexpr double kGain = 2.5;
    double stick_720 = 0.0;
    double err_720 = 100.0;
    const double next = petit::detail::reticle_deadbeat_axis(stick_720, err_720, kGain);
    const double finger_move = next - stick_720;
    EXPECT_NEAR(finger_move, 18.0, 1e-9);
    err_720 -= finger_move * kGain;
    // 一次限幅后仍需多轮才能收敛，这是刻意的：大跳会把已亮起的圈拖离鱼口
    EXPECT_TRUE(std::abs(err_720) > 5.0);
}
// 11f2. 近距分档要更小：25px 误差只允许 7px 单步，避免微调一拉就脱离亮圈。
PETIT_TEST(ReticleDeadbeatUsesSmallerStepsWhenClose) {
    constexpr double kGain = 2.5;
    const double far = petit::detail::reticle_deadbeat_axis(0.0, 100.0, kGain);
    const double mid = petit::detail::reticle_deadbeat_axis(0.0, 50.0, kGain);
    const double near = petit::detail::reticle_deadbeat_axis(0.0, 25.0, kGain);
    const double tiny = petit::detail::reticle_deadbeat_axis(0.0, 8.0, kGain);
    EXPECT_TRUE(far > mid);
    EXPECT_TRUE(mid > near);
    EXPECT_TRUE(near > tiny);
    EXPECT_NEAR(near, 7.0, 1e-9);
    EXPECT_NEAR(tiny, 2.0, 1e-9);
}

// 11g. dist=15 的 miss 前两帧必须完全稳杆；第 3 帧起也只允许 <=6px，绝不能复用旧的 14/28/42px 六边形微扫。
PETIT_TEST(ReticleNearMissUsesBoundedSearchOnlyAfterThreeFrames) {
    const auto wait_first = petit::detail::reticle_near_miss_offset(15.0, 1, 0);
    const auto wait_second = petit::detail::reticle_near_miss_offset(15.0, 2, 0);
    EXPECT_NEAR(wait_first.first, 0.0, 1e-9);
    EXPECT_NEAR(wait_first.second, 0.0, 1e-9);
    EXPECT_NEAR(wait_second.first, 0.0, 1e-9);
    EXPECT_NEAR(wait_second.second, 0.0, 1e-9);

    const auto frozen = petit::detail::reticle_near_miss_offset(12.0, 10, 0);
    EXPECT_NEAR(frozen.first, 0.0, 1e-9);
    EXPECT_NEAR(frozen.second, 0.0, 1e-9);

    for (int i = 0; i < 8; ++i) {
        const auto off = petit::detail::reticle_near_miss_offset(15.0, 3, i);
        const double mag = std::hypot(off.first, off.second);
        EXPECT_TRUE(mag >= 4.0 && mag <= 6.0);
    }
}

// 12. 络米足迹常驻快捷领奖：0-OCR 亮黄卡识别 + 点击右下角礼包跳转 -> 点黄卡 -> 礼包消失即止。
PETIT_TEST(ClaimVisionYellowCardAndFastFootprintsJumpLoop) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect cards_roi{140, 100, 1030, 610};

    auto make_fp_frame = [](bool has_perm_badge, bool has_jump_down, bool has_yellow_card) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(235, 244, 248); // 淡奶黄/米白底色
        // 正常未完成淡奶黄卡（不应误检）
        img.fill_rect_bgr({510, 180, 300, 300}, 190, 232, 245);
        if (has_perm_badge) {
            // 顶栏「常驻」橙圆白礼盒角标 (247..273, 12..37)
            img.fill_rect_bgr({248, 13, 24, 24}, 45, 130, 245);
            img.fill_rect_bgr({254, 19, 12, 12}, 248, 248, 248);
        }
        if (has_jump_down) {
            // 右下角橙色礼包跳转按钮 (1151..1202, 614..666)
            img.fill_rect_bgr({1152, 615, 48, 48}, 35, 120, 245);
            img.fill_rect_bgr({1166, 629, 20, 20}, 248, 248, 248);
        }
        if (has_yellow_card) {
            // 已达成可领奖亮金黄色整卡（实机校准 RGB≈(248,220,112) -> BGR=(112,220,248)）
            img.fill_rect_bgr({188, 178, 304, 310}, 112, 220, 248);
        }
        return img;
    };

    // 12a. 静态视觉验证：普通卡片 0 误检，亮金黄卡片精确命中中心。
    const petit::Image f_initial = make_fp_frame(true, true, false);
    const petit::Image f_jumped = make_fp_frame(true, false, true);
    const petit::Image f_claimed = make_fp_frame(false, false, false);
    EXPECT_TRUE(petit::ClaimVision::find_footprints_yellow_cards(f_initial.view(), cards_roi, 1.0).empty());
    const auto ycards = petit::ClaimVision::find_footprints_yellow_cards(f_jumped.view(), cards_roi, 1.0);
    EXPECT_EQ(ycards.size(), 1u);
    EXPECT_NEAR(ycards.front().center().x, 340, 12);
    EXPECT_NEAR(ycards.front().center().y, 333, 12);
    EXPECT_TRUE(petit::ClaimVision::find_footprints_yellow_cards(f_claimed.view(), cards_roi, 1.0).empty());

    // 12b. 端到端快捷闭环验证：点右下角跳转钮 (1176,638) -> 现黄卡 -> 点黄卡 -> 顶栏角标消失立即退出（0 盲滑）。
    FakeClock clock;
    int stage = 0; // 0=initial(jump_down), 1=jumped(yellow_card), 2=claimed(all clear)
    struct FpMockTouch final : public petit::ITouchBackend {
        int& stage_ref;
        std::vector<petit::Point> clicks;
        int swipes = 0;
        explicit FpMockTouch(int& s) : stage_ref(s) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            clicks.push_back({x, y});
            if (stage_ref == 0 && std::abs(x - 1176) <= 30 && std::abs(y - 638) <= 30) {
                stage_ref = 1;
            } else if (stage_ref == 1 && x >= 180 && x <= 500 && y >= 170 && y <= 500) {
                stage_ref = 2;
            }
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { ++swipes; return true; }
    } tb(stage);
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    ScriptFrameSource frames{[&](int) {
        if (stage == 0) return f_initial.clone();
        if (stage == 1) return f_jumped.clone();
        return f_claimed.clone();
    }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) {
            return {{"常驻", {130, 35, 50, 30}, 0.99}};
        }
        return {};
    }};
    petit::VisionBundle vb;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.vision = &vb;

    petit::ClaimFootprintsConfig cfg{};
    cfg.daily_only = false;
    cfg.max_rounds = 12;
    const auto res = petit::run_claim_footprints(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(stage, 2);
    EXPECT_EQ(res.claimed_count, 1);
    EXPECT_EQ(tb.swipes, 0);
}

// 13. 前方大面积近距离立体巨石/岩崖检测：严排暖色沙滩、亮白雪地、低矮小礁石与海面/木码头掩膜，精准命中立体巨崖。
PETIT_TEST(DetectClose3DBoulderBlockProtectsBeachAndSmallReefs) {
    // 13a. 纯暖色沙滩 -> 必须 0 误检。
    {
        petit::Image sand(1280, 720, 3);
        sand.fill_bgr(135, 195, 222); // 暖黄米色沙滩 (r-b = 87 > 22)
        const auto h = petit::detect_close_3d_boulder_block(sand.view());
        EXPECT_FALSE(h.detected);
    }
    // 13b. 纯亮白雪地 -> 必须 0 误检。
    {
        petit::Image snow(1280, 720, 3);
        snow.fill_bgr(225, 222, 218); // 高亮雪地 (v = 225 > 182)
        const auto h = petit::detect_close_3d_boulder_block(snow.view());
        EXPECT_FALSE(h.detected);
    }
    // 13c. 沙滩上的低矮小礁石 (140x85px) -> 面积/高度不足，绝不误伤小礁石！
    {
        petit::Image reef(1280, 720, 3);
        reef.fill_bgr(135, 195, 222);
        reef.fill_rect_bgr({540, 260, 140, 45}, 148, 145, 142);
        reef.fill_rect_bgr({540, 305, 140, 40}, 82, 80, 78);
        const auto h = petit::detect_close_3d_boulder_block(reef.view());
        EXPECT_FALSE(h.detected);
    }
    // 13d. 近距离大面积立体灰黑岩崖（左侧岩崖 + 右侧海面，左右均无宽阔干滩走廊）-> 必须精准命中！
    {
        petit::Image cliff(1280, 720, 3);
        cliff.fill_bgr(205, 130, 22); // 右侧与周围为深蓝海面（不可通行）
        // 上半受光岩面 (V≈155) + 下半暗影立体岩面 (V≈85)，覆盖 x=260..760, y=90..375
        cliff.fill_rect_bgr({260, 90, 500, 145}, 158, 152, 146);
        cliff.fill_rect_bgr({260, 235, 500, 140}, 90, 86, 82);
        const auto h = petit::detect_close_3d_boulder_block(cliff.view());
        EXPECT_TRUE(h.detected);
        EXPECT_TRUE(h.area_px_720 >= 42000);
        EXPECT_TRUE(h.center_rock >= 0.25);
        EXPECT_TRUE(h.left_walkable < 0.18 && h.right_walkable < 0.18);
        EXPECT_TRUE(h.v_span >= 24.0);

        // 若该区域在海面掩膜内（深暗海面/湿滩）-> 掩膜屏蔽后必须 0 误检！
        petit::Image full_ocean(320, 180, 1, 255);
        const auto h_masked = petit::detect_close_3d_boulder_block(cliff.view(), full_ocean.view());
        EXPECT_FALSE(h_masked.detected);
    }
    // 13e. 左侧有立体大岩崖但右侧仍留有宽阔可通行沙滩（x=640..1280 干滩）-> 绝不可误触发掉头！
    {
        petit::Image passable_right(1280, 720, 3);
        passable_right.fill_bgr(135, 195, 222); // 右侧与背景为暖色可走干沙滩
        passable_right.fill_rect_bgr({240, 90, 410, 145}, 158, 152, 146);
        passable_right.fill_rect_bgr({240, 235, 410, 140}, 90, 86, 82);
        const auto h = petit::detect_close_3d_boulder_block(passable_right.view());
        EXPECT_FALSE(h.detected);
        EXPECT_TRUE(h.right_walkable >= 0.18);
    }
}

// 14. 浅滩拒抛快退护栏：持续红圈或“离水面近一点”弹窗必须提前返回 CastRejected（绝不空耗 5.5s 或盲放抛竿）。
PETIT_TEST(AimAndCastFastRejectsSustainedRedAndRejectToast) {
    petit::CoordMapper mapper(1280, 720);
    petit::Image hit_tpl(24, 24, 3);
    hit_tpl.fill_bgr(20, 20, 20);
    hit_tpl.fill_rect_bgr({6, 6, 12, 12}, 250, 250, 250);
    petit::VisionBundle vb;
    vb.bobber.set_templates(hit_tpl, {});

    struct NoopTouch final : public petit::ITouchBackend {
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    };

    // 14a. 持续红圈（无鱼且处于陆地/浅滩红圈）在 ~1.2s 内立即中止并返回 CastRejected（即使 strict_hit=false 也不盲抛）。
    {
        FakeClock clock;
        const double t0 = clock.now_s();
        NoopTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::Image red_frame(1280, 720, 3);
        red_frame.fill_bgr(120, 175, 200);
        // 在 (640, 320) 绘出标准尺寸实心红圈（bw≈82px, bh≈64px, px_720≈780）触发 BobberState::Red
        for (int y = 275; y <= 365; ++y) {
            for (int x = 585; x <= 695; ++x) {
                const double dx = (x - 640.0) / 38.0;
                const double dy = (y - 320.0) / 28.0;
                const double r = std::hypot(dx, dy);
                if (r >= 0.88 && r <= 1.08) {
                    auto* p = red_frame.ptr(x, y);
                    p[0] = 20; p[1] = 25; p[2] = 245;
                }
            }
        }

        ScriptFrameSource frames{[&](int) { return red_frame.clone(); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 5.5, /*strict_hit=*/false, /*cancel_down=*/true);
        EXPECT_TRUE(res.cast_rejected);
        EXPECT_TRUE(res.cancelled);
        EXPECT_FALSE(res.cast_released);
        EXPECT_EQ(res.status, petit::AimCastStatus::CastRejected);
        EXPECT_TRUE((clock.now_s() - t0) < 3.5);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 14b. 浮标不出现且中央弹出“请离水面近一点” -> 首轮 OCR 立即返回 CastRejected。
    {
        FakeClock clock;
        const double t0 = clock.now_s();
        NoopTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::Image blank(1280, 720, 3);
        blank.fill_bgr(130, 190, 215);
        ScriptFrameSource frames{[&](int) { return blank.clone(); }};
        ScriptOcr ocr{[](const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"请离水面近一点", {520, 180, 240, 40}, 0.98}};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 5.5, /*strict_hit=*/true, /*cancel_down=*/true);
        EXPECT_TRUE(res.cast_rejected);
        EXPECT_TRUE(res.cancelled);
        EXPECT_FALSE(res.cast_released);
        EXPECT_EQ(res.status, petit::AimCastStatus::CastRejected);
        EXPECT_TRUE((clock.now_s() - t0) < 2.0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 14c. 经典非 ONNX 路径命中 Branch 7b 亮青绿赶海浅滩时，raw_deep_ocean_ratio 必须严格保持为 0 且不检出浅滩暗斑鱼影。
    {
        petit::Image tidal_flat(320, 180, 3);
        tidal_flat.fill_bgr(140, 195, 220); // 暖沙滩
        tidal_flat.fill_rect_bgr({0, 10, 190, 160}, 125, 147, 64); // Branch 7b 亮青绿浅滩（无深蓝海）
        tidal_flat.fill_rect_bgr({60, 70, 22, 12}, 35, 55, 25);    // 浅滩内暗色海草斑（绝不可当鱼影）
        const auto sc = petit::segment_coastal_scene(tidal_flat.view(), nullptr, nullptr);
        EXPECT_TRUE(sc.used_tidal_fallback);
        EXPECT_TRUE(sc.ocean.ocean_ratio >= 0.12);
        EXPECT_TRUE(sc.raw_deep_ocean_ratio < 0.01);
        petit::OceanSegmentResult deep_only = sc.ocean;
        deep_only.mask_small = sc.raw_deep_mask_small.clone();
        deep_only.ocean_ratio = sc.raw_deep_ocean_ratio;
        deep_only.used_tidal_branch = true;
        const auto fishes = petit::detect_fish_shadows(tidal_flat.view(), mapper, &deep_only);
        EXPECT_TRUE(fishes.empty());
    }
}

PETIT_TEST(CoastalFishingPostCastStowClearsEquipCooldownAndGuardsStarbay) {
    struct StatefulRodHud final : public petit::IHudProbe {
        bool equipped = false;
        bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return equipped; }
    };

    FakeClock clock;
    petit::CoordMapper mapper(1280, 720);
    petit::BiteDetector bite;
    StatefulRodHud hud;
    bool wheel_expanded = false;
    bool allow_wheel_expand = true;
    int cast_presses_while_unequipped = 0;
    int wheel_rod_clicks = 0;

    class RodWheelTouch final : public petit::ITouchBackend {
    public:
        StatefulRodHud& hud_ref;
        bool& wheel_ref;
        bool& allow_expand_ref;
        int& unequipped_casts_ref;
        int& rod_clicks_ref;
        RodWheelTouch(StatefulRodHud& h, bool& w, bool& a, int& u, int& rc)
            : hud_ref(h), wheel_ref(w), allow_expand_ref(a), unequipped_casts_ref(u), rod_clicks_ref(rc) {}
        bool touch_down(int, int x, int y, int) override {
            if (std::hypot(x - 1165, y - 360) <= 16.0 && allow_expand_ref) {
                wheel_ref = true;
            }
            if (std::hypot(x - 1165, y - 595) <= 24.0 && !hud_ref.equipped) {
                ++unequipped_casts_ref;
            }
            return true;
        }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int x, int y, int, int) override {
            if (std::hypot(x - 1038, y - 63) <= 16.0) {
                ++rod_clicks_ref;
                if (wheel_ref) {
                    hud_ref.equipped = !hud_ref.equipped;
                    wheel_ref = false;
                }
            }
            if (std::hypot(x - 1165, y - 595) <= 24.0 && !hud_ref.equipped) {
                ++unequipped_casts_ref;
            }
            return true;
        }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb(hud, wheel_expanded, allow_wheel_expand, cast_presses_while_unequipped, wheel_rod_clicks);

    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    int fish_round = 0;
    ScriptFrameSource frames{[&](int) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(120, 175, 200);
        img.fill_rect_bgr({0, 100, 680, 560}, 195, 125, 18);
        // 两条不同位置暗鱼影（exclude_xy 排除第 1 条后命中第 2 条），验证收竿后 15s 内立即重掏钓竿
        if (fish_round == 0) {
            img.fill_rect_bgr({280, 300, 40, 24}, 130, 50, 10);
        }
        img.fill_rect_bgr({420, 410, 40, 24}, 130, 50, 10);
        if (wheel_expanded) {
            // 右上工具栏展开区域 (960,40,150,220) 填充亮面板使帧差 >= 18
            img.fill_rect_bgr({960, 40, 150, 220}, 248, 248, 248);
        }
        return img;
    }};

    FishingHudHarness harness(frames, mapper);
    petit::TaskContext ctx{};
    harness.attach(ctx);
    ctx.touch = &guard;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.hud_probe = &hud;

    // 子断言 A：工具栏未展开（帧差=0 且无 OCR 钓竿）时 stow_rod_if_equipped 严禁盲点 (1038,63) 误触星湾
    {
        petit::TaskContext stow_ctx{};
        stow_ctx.frames = &frames;
        stow_ctx.touch = &guard;
        stow_ctx.clock = &clock;
        stow_ctx.mapper = &mapper;
        stow_ctx.hud_probe = &hud;
        hud.equipped = true;
        allow_wheel_expand = false;
        wheel_expanded = false;
        auto still_frame = frames.capture();
        EXPECT_TRUE(still_frame.ok());
        EXPECT_FALSE(petit::detail::stow_rod_if_equipped(stow_ctx, still_frame.value.view()));
        EXPECT_EQ(wheel_rod_clicks, 0);
    }

    // 子断言 B：工具栏正常展开时，第 1 竿结束后收竿切回空手，15s 内遇到第 2 条鱼能立即重掏钓竿并抛第 2 竿（0 次空手按抛竿键）
    hud.equipped = false;
    allow_wheel_expand = true;
    petit::PatrolFishingConfig cfg{};
    cfg.patrol_minutes = 0.20; // 12s (< 15.0s 掏竿失败冷却窗口)
    cfg.bite_timeout_s = 1.0;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    const auto res = petit::run_coastal_fishing(ctx, cfg);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.casts_attempted >= 2);
    EXPECT_EQ(cast_presses_while_unequipped, 0);
    EXPECT_EQ(guard.active_count(), 0);
}

// RUN-01 回归 A：PetitStartGame 超时/进服/取消的结构化业务结果 JSON、原子落盘与路径穿越防护。
PETIT_TEST(StartGameStructuredResultJsonAndAtomicWrite) {
    TempDir dir("run01_result");
    petit::ActiveTaskContext active{};
    active.execution_id = "exec-hbn-01";
    active.task_instance_id = "start-inst-1";
    active.task_attempt = 1;
    active.display_generation = 4;
    active.task_name = "PetitStartApp";
    active.entry = "PetitStartApp";
    active.result_file = "res_exec-hbn-01__start-inst-1__a1.json";

    // 写入 active_task.json 并验证读取还原
    {
        petit::JsonValue j = petit::JsonValue::object();
        j.set("executionId", active.execution_id);
        j.set("taskInstanceId", active.task_instance_id);
        j.set("taskAttempt", active.task_attempt);
        j.set("displayGeneration", active.display_generation);
        j.set("taskName", active.task_name);
        j.set("entry", active.entry);
        j.set("resultFile", active.result_file);
        std::ofstream ofs(dir.p / "active_task.json", std::ios::binary | std::ios::trunc);
        ofs << j.dump();
    }
    const auto read_ctx = petit::read_active_task_context(dir.p);
    EXPECT_TRUE(read_ctx.has_value());
    EXPECT_EQ(read_ctx->execution_id, active.execution_id);
    EXPECT_EQ(read_ctx->task_instance_id, active.task_instance_id);
    EXPECT_EQ(read_ctx->task_attempt, 1);
    EXPECT_EQ(read_ctx->display_generation, std::int64_t{4});
    EXPECT_EQ(read_ctx->result_file, active.result_file);

    // 1. HUD 超时场景：error_code=WORLD_HUD_TIMEOUT, world_ready=false, hud_confirmed=false, stop_requested=true
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    bool stop_posted = false;
    ScriptFrameSource frames{[](int) { return blank_frame(255, 255, 255); }};
    ScriptOcr ocr{[](const petit::Rect&) { return std::vector<petit::OcrHit>{}; }};
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.request_task_stop = [&]() { stop_posted = true; };

    petit::StartGameConfig cfg{};
    cfg.timeout_s = 60.0;
    const auto timeout_res = petit::run_start_game(ctx, cfg);
    EXPECT_FALSE(timeout_res.success);
    EXPECT_FALSE(timeout_res.world_ready);
    EXPECT_FALSE(timeout_res.hud_confirmed);
    EXPECT_EQ(timeout_res.error_code, std::string("WORLD_HUD_TIMEOUT"));
    EXPECT_TRUE(timeout_res.stop_requested);
    EXPECT_TRUE(stop_posted);

    const std::string payload = petit::format_start_game_result_json(timeout_res, *read_ctx, "PetitStartGame");
    EXPECT_TRUE(petit::write_task_result_atomic(dir.p, *read_ctx, payload));

    std::ifstream ifs(dir.p / active.result_file, std::ios::binary);
    std::ostringstream oss;
    oss << ifs.rdbuf();
    const auto parsed = petit::parse_json(oss.str());
    EXPECT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value.find("executionId")->as_string(), std::string("exec-hbn-01"));
    EXPECT_EQ(parsed.value.find("taskInstanceId")->as_string(), std::string("start-inst-1"));
    EXPECT_EQ(parsed.value.find("displayGeneration")->as_int64(), std::int64_t{4});
    EXPECT_FALSE(parsed.value.find("success")->as_bool(true));
    EXPECT_FALSE(parsed.value.find("worldReady")->as_bool(true));
    EXPECT_EQ(parsed.value.find("outcome")->as_string(), std::string("FAILED"));
    EXPECT_EQ(parsed.value.find("errorCode")->as_string(), std::string("WORLD_HUD_TIMEOUT"));
    EXPECT_EQ(parsed.value.find("lastStage")->as_string(), std::string("waiting_launch"));

    // 2. 路径穿越文件名必须被拒绝
    petit::ActiveTaskContext bad_ctx = *read_ctx;
    bad_ctx.result_file = "../escape.json";
    EXPECT_FALSE(petit::write_task_result_atomic(dir.p, bad_ctx, payload));
}

// RUN-01 回归 B：无启动任务计划的实景就绪探针（probe_only=true）必须零触控、零重拉起，
// 纯白屏返回 WORLD_NOT_READY，确认主世界 HUD 返回 world_ready=true。
PETIT_TEST(StartGameProbeWorldReadyZeroTouchesAndNoRelaunch) {
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    RecordingLauncher launcher;

    // 1. 纯白加载页：返回 WORLD_NOT_READY 且零触控、零重拉起
    {
        ScriptFrameSource frames{[](int) { return blank_frame(255, 255, 255); }};
        ScriptOcr ocr{[](const petit::Rect&) { return std::vector<petit::OcrHit>{}; }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.app_launcher = &launcher;

        const auto cfg = petit::StartGameConfig::from_json(R"({"probe_only":true,"timeout_s":2.0,"hud_confirm_frames":1})");
        EXPECT_TRUE(cfg.probe_only);
        const auto r = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(r.success);
        EXPECT_FALSE(r.world_ready);
        EXPECT_FALSE(r.hud_confirmed);
        EXPECT_EQ(r.error_code, std::string("WORLD_NOT_READY"));
        EXPECT_EQ(touch_be.total_ops, 0);
        EXPECT_EQ(launcher.launched.size(), std::size_t{0});
    }

    // 2. 确认主世界 HUD：返回 world_ready=true 且零触控
    {
        ScriptFrameSource frames{[](int) { return blank_frame(90, 120, 150); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.app_launcher = &launcher;

        const auto cfg = petit::StartGameConfig::from_json(R"({"probe_only":true,"timeout_s":2.0,"hud_confirm_frames":1})");
        const auto r = petit::run_start_game(ctx, cfg);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.world_ready);
        EXPECT_TRUE(r.hud_confirmed);
        EXPECT_TRUE(r.error_code.empty());
        EXPECT_EQ(touch_be.total_ops, 0);
        EXPECT_EQ(launcher.launched.size(), std::size_t{0});
    }

    // 3. 主世界展开右侧工具栏遮挡 top_right_hud 时（>=2 个工具词）：仍确认 world_ready=true 且零触控
    {
        ScriptFrameSource frames{[](int) { return blank_frame(90, 120, 150); }};
        const petit::Rect tool_drawer_roi = mapper.map_roi({petit::Anchor::TopRight, -380.0, 20.0, 380.0, 680.0});
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == tool_drawer_roi) {
                return {
                    {"洒水桶", {960, 40, 80, 28}, 0.98},
                    {"捕虫网", {960, 110, 80, 28}, 0.98},
                    {"钓竿", {960, 250, 70, 28}, 0.99},
                };
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.app_launcher = &launcher;

        const auto cfg = petit::StartGameConfig::from_json(R"({"probe_only":true,"timeout_s":2.0,"hud_confirm_frames":1})");
        const auto r = petit::run_start_game(ctx, cfg);
        EXPECT_TRUE(r.success);
        EXPECT_TRUE(r.world_ready);
        EXPECT_TRUE(r.hud_confirmed);
        EXPECT_TRUE(r.error_code.empty());
        EXPECT_EQ(touch_be.total_ops, 0);
        EXPECT_EQ(launcher.launched.size(), std::size_t{0});
    }

    // 4. 仅命中单个工具词（防背包/商店误放行）：仍返回 WORLD_NOT_READY
    {
        ScriptFrameSource frames{[](int) { return blank_frame(90, 120, 150); }};
        const petit::Rect tool_drawer_roi = mapper.map_roi({petit::Anchor::TopRight, -380.0, 20.0, 380.0, 680.0});
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == tool_drawer_roi) {
                return {{"钓竿", {960, 250, 70, 28}, 0.99}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.app_launcher = &launcher;

        const auto cfg = petit::StartGameConfig::from_json(R"({"probe_only":true,"timeout_s":2.0,"hud_confirm_frames":1})");
        const auto r = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(r.success);
        EXPECT_FALSE(r.world_ready);
        EXPECT_EQ(r.error_code, std::string("WORLD_NOT_READY"));
        EXPECT_EQ(touch_be.total_ops, 0);
    }
}

namespace {

struct ScopedBobberHookGuard {
    explicit ScopedBobberHookGuard(petit::detail::BobberDetectHookFn hook) {
        petit::detail::set_bobber_detect_test_hook(std::move(hook));
    }
    ~ScopedBobberHookGuard() {
        petit::detail::set_bobber_detect_test_hook({});
        petit::detail::reset_reticle_aim_calib_for_test();
    }
};

petit::Image make_minimal_bobber_tpl() {
    petit::Image tpl(24, 30, 3);
    tpl.fill_bgr(190, 120, 20);
    tpl.fill_rect_bgr({9, 5, 6, 20}, 248, 248, 248);
    tpl.fill_rect_bgr({6, 11, 12, 8}, 252, 252, 252);
    return tpl;
}

petit::BobberHit make_ai_bobber_hit(petit::BobberState st,
                                    petit::Point pt,
                                    double p_solid,
                                    double p_miss = 0.04) {
    petit::BobberHit bh{};
    bh.state = st;
    bh.center = pt;
    bh.scale = 1.0;
    bh.score = (st == petit::BobberState::Hit) ? p_solid : 0.72;
    bh.ring_cov = (st == petit::BobberState::Hit) ? 0.96 : 0.45;
    bh.ai_used = true;
    bh.ai_label = (st == petit::BobberState::Hit)
                      ? petit::ReticleClass::Solid
                      : (st == petit::BobberState::Red ? petit::ReticleClass::Red : petit::ReticleClass::Miss);
    bh.ai_confidence = (st == petit::BobberState::Hit) ? p_solid : std::max(0.5, p_miss);
    bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Solid)] = p_solid;
    bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Miss)] = p_miss;
    return bh;
}

} // namespace

// 15. 抛竿策略枚举解析、默认 v034_classic、S1 严格枚举校验与 16 键黄金 semanticHash 零漂移。
PETIT_TEST(CastStrategyParseValidationAndDefaultV034Classic) {
    EXPECT_EQ(petit::FixedFishingConfig{}.cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::PatrolFishingConfig{}.cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(std::string(petit::cast_strategy_to_string(petit::CastStrategy::V034Classic)), std::string("v034_classic"));
    EXPECT_EQ(std::string(petit::cast_strategy_to_string(petit::CastStrategy::MobileRefined)), std::string("mobile_refined"));
    EXPECT_EQ(std::string(petit::cast_strategy_to_string(petit::CastStrategy::CenterRecheck)), std::string("center_recheck"));
    EXPECT_EQ(std::string(petit::cast_strategy_to_string(petit::CastStrategy::FlickCast)), std::string("flick_cast"));

    petit::CastStrategy parsed = petit::CastStrategy::MobileRefined;
    EXPECT_TRUE(petit::try_parse_cast_strategy("v034_classic", parsed));
    EXPECT_EQ(parsed, petit::CastStrategy::V034Classic);
    EXPECT_TRUE(petit::try_parse_cast_strategy("mobile_refined", parsed));
    EXPECT_EQ(parsed, petit::CastStrategy::MobileRefined);
    EXPECT_TRUE(petit::try_parse_cast_strategy("center_recheck", parsed));
    EXPECT_EQ(parsed, petit::CastStrategy::CenterRecheck);
    EXPECT_TRUE(petit::try_parse_cast_strategy("flick_cast", parsed));
    EXPECT_EQ(parsed, petit::CastStrategy::FlickCast);
    // 严格模式拒绝大写、空白与未知枚举；宽松模式支持去空白大小写归一化。
    EXPECT_FALSE(petit::try_parse_cast_strategy("V034_CLASSIC", parsed, false));
    EXPECT_FALSE(petit::try_parse_cast_strategy(" flick_cast ", parsed, false));
    EXPECT_FALSE(petit::try_parse_cast_strategy("unknown", parsed, false));
    EXPECT_TRUE(petit::try_parse_cast_strategy("  Flick_Cast  ", parsed, true));
    EXPECT_EQ(parsed, petit::CastStrategy::FlickCast);
    EXPECT_FALSE(petit::try_parse_cast_strategy("invalid_mode", parsed, true));

    // PatrolFishingConfig::from_json 缺省与 4 策略解析
    EXPECT_EQ(petit::PatrolFishingConfig::from_json("").cast_strategy, petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::PatrolFishingConfig::from_json(R"({"patrol_only":false})").cast_strategy,
              petit::CastStrategy::V034Classic);
    EXPECT_EQ(petit::PatrolFishingConfig::from_json(R"({"cast_strategy":"flick_cast"})").cast_strategy,
              petit::CastStrategy::FlickCast);

    // S1 校验：缺省与 4 个合法 cast_strategy 的 16 键 semanticHash 必须逐字节保持完全一致
    const auto base = petit::parse_and_validate_patrol_fishing_config(
        R"({"patrol_only":false,"use_map":true,"continuous_sprint":true,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true})");
    EXPECT_TRUE(base.ok);
    EXPECT_EQ(base.config.cast_strategy, petit::CastStrategy::V034Classic);

    const std::array<std::pair<const char*, petit::CastStrategy>, 4> valid_cases = {{
        {"v034_classic", petit::CastStrategy::V034Classic},
        {"mobile_refined", petit::CastStrategy::MobileRefined},
        {"center_recheck", petit::CastStrategy::CenterRecheck},
        {"flick_cast", petit::CastStrategy::FlickCast},
    }};
    for (const auto& [name, expected] : valid_cases) {
        const std::string json =
            std::string(R"({"patrol_only":false,"use_map":true,"continuous_sprint":true,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"cast_strategy":")") +
            name + R"("})";
        const auto v = petit::parse_and_validate_patrol_fishing_config(json);
        EXPECT_TRUE(v.ok);
        EXPECT_EQ(v.config.cast_strategy, expected);
        EXPECT_EQ(v.canonical_actual_values_json, base.canonical_actual_values_json);
        EXPECT_EQ(v.semantic_hash, base.semantic_hash);
    }

    // 非法枚举与非字符串类型必须硬拒绝
    const auto bad_enum = petit::parse_and_validate_patrol_fishing_config(R"({"cast_strategy":"invalid"})");
    EXPECT_FALSE(bad_enum.ok);
    EXPECT_EQ(bad_enum.reject_code, std::string("CONFIG_INVALID_ENUM"));

    const auto bad_upper = petit::parse_and_validate_patrol_fishing_config(R"({"cast_strategy":"V034_CLASSIC"})");
    EXPECT_FALSE(bad_upper.ok);
    EXPECT_EQ(bad_upper.reject_code, std::string("CONFIG_INVALID_ENUM"));

    const auto bad_num = petit::parse_and_validate_patrol_fishing_config(R"({"cast_strategy":123})");
    EXPECT_FALSE(bad_num.ok);
    EXPECT_EQ(bad_num.reject_code, std::string("CONFIG_TYPE_MISMATCH"));

    const auto bad_bool = petit::parse_and_validate_patrol_fishing_config(R"({"cast_strategy":true})");
    EXPECT_FALSE(bad_bool.ok);
    EXPECT_EQ(bad_bool.reject_code, std::string("CONFIG_TYPE_MISMATCH"));

    // 4 策略参数画像关键维度核验
    const auto p_v034 = petit::resolve_cast_strategy_profile(petit::CastStrategy::V034Classic);
    EXPECT_TRUE(p_v034.predictive_lead);
    EXPECT_FALSE(p_v034.require_ai_solid_dist_gate);
    EXPECT_FALSE(p_v034.enable_dist_stall_clamp);
    EXPECT_FALSE(p_v034.verify_fish_before_release);
    EXPECT_FALSE(p_v034.direct_first_move);
    EXPECT_TRUE(p_v034.reel_immediate_hold_on_bite);
    EXPECT_FALSE(p_v034.stow_rod_after_coastal_attempt);
    EXPECT_EQ(p_v034.post_cast_pitch_passes, 4);

    const auto p_mob = petit::resolve_cast_strategy_profile(petit::CastStrategy::MobileRefined);
    EXPECT_TRUE(p_mob.require_ai_solid_dist_gate);
    EXPECT_TRUE(p_mob.enable_dist_stall_clamp);
    EXPECT_EQ(p_mob.max_solid_center_nudges, 2);
    EXPECT_FALSE(p_mob.reel_immediate_hold_on_bite);
    EXPECT_FALSE(p_mob.stow_rod_after_coastal_attempt);

    const auto p_rc = petit::resolve_cast_strategy_profile(petit::CastStrategy::CenterRecheck);
    EXPECT_FALSE(p_rc.predictive_lead);
    EXPECT_TRUE(p_rc.verify_fish_before_release);
    EXPECT_FALSE(p_rc.direct_first_move);
    EXPECT_FALSE(p_rc.stow_rod_after_coastal_attempt);

    const auto p_fl = petit::resolve_cast_strategy_profile(petit::CastStrategy::FlickCast);
    EXPECT_FALSE(p_fl.predictive_lead);
    EXPECT_TRUE(p_fl.verify_fish_before_release);
    EXPECT_TRUE(p_fl.direct_first_move);
    EXPECT_FALSE(p_fl.stow_rod_after_coastal_attempt);
}

// 16. V034Classic 还原 bde0de4 实线无距离护栏确认与无 dist_stall_streak 误杀，对比 MobileRefined 的距离护栏/停滞重靠岸。
PETIT_TEST(V034ClassicRestoresImmediateSolidConfirmAndNoDistStall) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_bobber_tpl(), {});

    auto live_fish = [](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = 720;
        f.cy = 320;
        return std::vector<petit::FishShadow>{f};
    };

    // 场景 A：V034Classic — ONNX 实线亮起且距鱼心 80px (>56px)，最多柔和收心 1 次后即刻确认 HitCast，不触发 Clamped。
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 4);
        int detect_calls = 0;
        ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                       const petit::ReticleClassifierAI*) {
            ++detect_calls;
            // 模拟游动/受限场景：实线持续亮在 (640,320)，距鱼心 (720,320) 达 80px (>56px)
            return make_ai_bobber_hit(petit::BobberState::Hit, {640, 320}, 0.94);
        });
        FakeClock clk;
        struct MoveCountTouch final : public petit::ITouchBackend {
            int moves = 0;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { ++moves; return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(190, 120, 20); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {720, 320}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::nullopt, petit::CastStrategy::V034Classic);
        EXPECT_TRUE(res.hit_fish);
        EXPECT_TRUE(res.cast_released);
        EXPECT_FALSE(res.clamped);
        EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
        EXPECT_EQ(tb.moves, 1); // 仅允许 1 次柔和收心，随后第 2 帧即刻实线确抛
        EXPECT_EQ(detect_calls, 2);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 场景 B：同一实线 80px 序列在 MobileRefined 下拒绝早抛并因距离护栏 + 停滞检出 Clamped 取消。
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 4);
        int detect_calls = 0;
        ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                       const petit::ReticleClassifierAI*) {
            ++detect_calls;
            // 位置在 640/642 轻微抖动，始终距鱼心 78..80px (>56px 且无 >=4.5px 净改善)
            const int bx = (detect_calls % 2 == 0) ? 642 : 640;
            return make_ai_bobber_hit(petit::BobberState::Hit, {bx, 320}, 0.94);
        });
        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(190, 120, 20); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {720, 320}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::nullopt, petit::CastStrategy::MobileRefined);
        EXPECT_FALSE(res.hit_fish);
        EXPECT_FALSE(res.cast_released);
        EXPECT_TRUE(res.clamped);
        EXPECT_TRUE(res.cancelled);
        EXPECT_EQ(res.status, petit::AimCastStatus::Clamped);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 17. V034Classic 在 1920x1080 (scale=1.5) 下强制保留 P0 阴影暗红叉检测与 1.5x 无损坐标缩放。
PETIT_TEST(V034ClassicPreservesP0RedReticleAnd1080pScale) {
    constexpr double kPi = 3.14159265358979323846;
    petit::CoordMapper mapper(1920, 1080);
    EXPECT_NEAR(mapper.scale(), 1.5, 1e-6);

    // 构造 1080p 黄昏粉紫阴影沙滩 + 低 S/V 暗红紧凑虚线椭圆环与中心暗红叉（精准走 848cd91 13x13 顶帽修复通路）。
    petit::Image dark_red_1080(1920, 1080, 3);
    dark_red_1080.fill_bgr(102, 82, 128);
    const int cx = 960;
    const int cy = 480;
    const double rx = 42.0 * 1.5;
    const double ry = 30.0 * 1.5;
    const int half_t = 3;
    for (int a = 0; a < 360; ++a) {
        if ((a % 20) >= 14) continue; // 18 段紧凑暗红虚线（每 20° 画 14° 留 6°）
        const double rad = static_cast<double>(a) * kPi / 180.0;
        const double ca = std::cos(rad);
        const double sa = std::sin(rad);
        for (int t = -half_t; t <= half_t; ++t) {
            const int px = static_cast<int>(std::lround(cx + (rx + t) * ca));
            const int py = static_cast<int>(std::lround(cy + (ry + t * (ry / rx)) * sa));
            if (px >= 0 && px < dark_red_1080.width() && py >= 0 && py < dark_red_1080.height()) {
                dark_red_1080.set_bgr(px, py, 84, 78, 138);
            }
        }
    }
    const int cr = std::max(4, static_cast<int>(std::lround(rx * 0.22)));
    for (int dy = -cr; dy <= cr; ++dy) {
        for (int dx = -cr; dx <= cr; ++dx) {
            if (std::abs(dx) + std::abs(dy) <= cr &&
                (std::abs(dx) <= std::max(2, half_t) || std::abs(dy) <= std::max(2, half_t))) {
                const int px = cx + dx;
                const int py = cy + dy;
                if (px >= 0 && px < dark_red_1080.width() && py >= 0 && py < dark_red_1080.height()) {
                    dark_red_1080.set_bgr(px, py, 84, 78, 138);
                }
            }
        }
    }

    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_bobber_tpl(), {});
    FakeClock clk;
    struct ScaleRecorderTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> downs;
        std::vector<petit::Point> moves;
        bool touch_down(int, int x, int y, int) override { downs.push_back({x, y}); return true; }
        bool touch_move(int, int x, int y, int) override { moves.push_back({x, y}); return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    ScriptFrameSource frames{[&](int) { return dark_red_1080.clone(); }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.vision = &vb;

    const auto res = petit::aim_and_cast_reticle_guarded(
        ctx, {cx, cy}, 0.20, 5.5, /*strict_hit=*/false, /*cancel_down=*/true,
        petit::OceanSide::None, false, {}, {}, std::nullopt, petit::CastStrategy::V034Classic);
    EXPECT_TRUE(res.cast_rejected);
    EXPECT_TRUE(res.cancelled);
    EXPECT_FALSE(res.cast_released);
    EXPECT_EQ(res.status, petit::AimCastStatus::CastRejected);
    EXPECT_FALSE(tb.downs.empty());
    // 1080p (1.5x) 抛竿摇杆真实圆心对齐 #712 实测 (1132*1.5=1698, 526*1.5=789)
    EXPECT_NEAR(tb.downs.front().x, static_cast<int>(std::lround(1132.0 * 1.5)), 2.0);
    EXPECT_NEAR(tb.downs.front().y, static_cast<int>(std::lround(526.0 * 1.5)), 2.0);
    EXPECT_FALSE(tb.moves.empty());
    // 1080p (1.5x) 右上取消按钮「✕」对齐真机实测 (1200*1.5=1800, 320*1.5=480)
    EXPECT_TRUE(tb.moves.back().x > tb.downs.front().x + 80);
    EXPECT_TRUE(tb.moves.back().y < tb.downs.front().y - 250);
    EXPECT_EQ(guard.active_count(), 0);
}

// 18. CenterRecheck（上游 PR #229/#246）：鱼影游走不松手原地重锚、亮圈遮挡 <=40px 豁免与单次偏心柔和居中。
PETIT_TEST(CenterRecheckVerifiesLiveFishAndRelocatesWithoutReleasing) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_bobber_tpl(), {});

    // 子场景 18a：Hit 后复核发现鱼游走 140px (<=210px) 且实线闪灭 -> 全程不松开 contact 0，重锚推进并再复核后松手。
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 3);
        int frame_no = 0;
        bool moved_toward_relocated = false;
        ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                       const petit::ReticleClassifierAI*) {
            // frame 0: 初见 Hit 在 (640,320)
            // frame 1 (复核帧): 实线消失变 Miss 在 (640,320)，同时鱼影已游至 (780,320)
            // frame 2+ (已向新鱼位推杆后): 浮标追至 (778,320) 亮实线 Hit
            if (frame_no == 1) {
                return make_ai_bobber_hit(petit::BobberState::Hit, {640, 320}, 0.92);
            }
            if (frame_no == 2) {
                return make_ai_bobber_hit(petit::BobberState::Miss, {640, 320}, 0.10, 0.85);
            }
            return make_ai_bobber_hit(petit::BobberState::Hit, {778, 320}, 0.95);
        });
        FakeClock clk;
        struct RelocTouch final : public petit::ITouchBackend {
            int down_count = 0;
            int up_count = 0;
            std::vector<petit::Point> moves;
            bool touch_down(int, int, int, int) override { ++down_count; return true; }
            bool touch_move(int, int x, int y, int) override { moves.push_back({x, y}); return true; }
            bool touch_up(int) override { ++up_count; return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[&](int) {
            ++frame_no;
            return blank_frame(190, 120, 20);
        }};
        auto live_fish = [&](const petit::ImageView&) {
            petit::FishShadow f{};
            // 第 1 帧鱼在 (640,320)，第 2 帧起游走 140px 至 (780,320)
            f.cx = (frame_no <= 1) ? 640 : 780;
            f.cy = 320;
            return std::vector<petit::FishShadow>{f};
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::nullopt, petit::CastStrategy::CenterRecheck);
        EXPECT_TRUE(res.hit_fish);
        EXPECT_TRUE(res.cast_released);
        EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
        EXPECT_EQ(tb.down_count, 1); // 全程保按不松手重瞄，仅 1 次 down 与最终 1 次 up
        EXPECT_EQ(tb.up_count, 1);
        for (const auto& m : tb.moves) {
            if (m.x > mapper.point("cast_button").x + 5) moved_toward_relocated = true;
        }
        EXPECT_TRUE(moved_toward_relocated);
        EXPECT_EQ(res.final_fish.x, 780);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 子场景 18b：亮圈遮挡鱼影导致复核帧空检，但落点位移 18px <= 40px 且无 210px 内偏移鱼影 -> 豁免松手。
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 3);
        int frame_no = 0;
        ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                       const petit::ReticleClassifierAI*) {
            const int bx = (frame_no <= 1) ? 640 : 658; // 漂移 18px <= 40px
            return make_ai_bobber_hit(petit::BobberState::Hit, {bx, 320}, 0.93);
        });
        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[&](int) {
            ++frame_no;
            return blank_frame(190, 120, 20);
        }};
        auto live_fish = [&](const petit::ImageView&) {
            if (frame_no <= 1) {
                petit::FishShadow f{};
                f.cx = 640;
                f.cy = 320;
                return std::vector<petit::FishShadow>{f};
            }
            return std::vector<petit::FishShadow>{}; // 复核帧被亮圈白光盖住漏检
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 2.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::nullopt, petit::CastStrategy::CenterRecheck);
        EXPECT_TRUE(res.hit_fish);
        EXPECT_TRUE(res.cast_released);
        EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 子场景 18c：复核检出偏心 50px (>=28px) -> 严格执行最多 1 次 min(0.70, 30/50)=0.60 柔和居中后再复核松手。
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 3);
        ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                       const petit::ReticleClassifierAI*) {
            return make_ai_bobber_hit(petit::BobberState::Hit, {640, 320}, 0.95);
        });
        FakeClock clk;
        struct SingleNudgeTouch final : public petit::ITouchBackend {
            std::vector<petit::Point> moves;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int x, int y, int) override { moves.push_back({x, y}); return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(190, 120, 20); }};
        auto live_fish = [](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = 690; // 距 (640,320) 偏移 +50px -> step=0.60 -> 30px / 2.5 = +12dp
            f.cy = 320;
            return std::vector<petit::FishShadow>{f};
        };
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {690, 320}, 0.20, 2.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::nullopt, petit::CastStrategy::CenterRecheck);
        EXPECT_TRUE(res.hit_fish);
        EXPECT_TRUE(res.cast_released);
        EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
        EXPECT_EQ(tb.moves.size(), std::size_t{1});
        EXPECT_EQ(tb.moves.front().x, mapper.cast_stick_center().x + 12);
        EXPECT_EQ(tb.moves.front().y, mapper.cast_stick_center().y);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 19. FlickCast（上游 PR #429 移动映射）：射线-圆周保向裁剪公式、120ms 稳态观测与 0.40 直接位移校准护栏。
PETIT_TEST(FlickCastRayCircleClippingPreservesDirectionAndCalibrationGuard) {
    // 19a. 纯函数数学校验
    {
        // 未校准：120 / 2.5 * 0.78 = 37.44dp（跳过 24dp 步长限制一步跨距）
        const auto r_uncal = petit::compute_mobile_flick_stick_target(0.0, 0.0, 120.0, 0.0, 2.5, 2.5, false, 85.0);
        EXPECT_FALSE(r_uncal.boundary_clipped);
        EXPECT_NEAR(r_uncal.scale_factor, 0.78, 1e-9);
        EXPECT_NEAR(r_uncal.next_sx, 37.44, 1e-6);
        EXPECT_NEAR(r_uncal.next_sy, 0.0, 1e-9);
        EXPECT_NEAR(r_uncal.delta_sx, 37.44, 1e-6);

        // 已校准：120 / 2.5 * 1.0 = 48.0dp
        const auto r_cal = petit::compute_mobile_flick_stick_target(0.0, 0.0, 120.0, 0.0, 2.5, 2.5, true, 85.0);
        EXPECT_FALSE(r_cal.boundary_clipped);
        EXPECT_NEAR(r_cal.next_sx, 48.0, 1e-6);

        // 非零起点 (40,20) 跨出 R=85 圆周：交点必须严格落在半径 85.0 上且位移方向与理想向量共线（夹角误差 < 1e-5 rad）
        const auto r_clip = petit::compute_mobile_flick_stick_target(40.0, 20.0, 250.0, -100.0, 2.5, 2.5, true, 85.0);
        EXPECT_TRUE(r_clip.boundary_clipped);
        EXPECT_NEAR(std::hypot(r_clip.next_sx, r_clip.next_sy), 85.0, 1e-6);
        const double ideal_vx = 250.0 / 2.5;
        const double ideal_vy = -100.0 / 2.5;
        const double dot = r_clip.delta_sx * ideal_vx + r_clip.delta_sy * ideal_vy;
        const double cos_ang = std::clamp(
            dot / (std::hypot(r_clip.delta_sx, r_clip.delta_sy) * std::hypot(ideal_vx, ideal_vy)), -1.0, 1.0);
        EXPECT_TRUE(std::acos(cos_ang) < 1e-5);
        EXPECT_TRUE(r_clip.ray_t > 0.0 && r_clip.ray_t < 1.0);
    }

    // 19b. 仿真：首段甩指 0.78x 跨距 + 120ms 稳态观测 + 漂移 >8px 追加采样 + 半途撞限位 (>40% 误差) 不污染增益且保留限位检测
    {
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.bobber.set_templates(make_minimal_bobber_tpl(), {});
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 0);

        int frame_no = 0;
        ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                       const petit::ReticleClassifierAI*) {
            // frame 1: 首帧 Miss 在 (640,320)，距鱼 (760,320) 120px (>75px) -> 发出 37.44dp 甩指 + sleep 120ms
            // frame 2: 稳态首帧观察在 (655,320) -> 记样本 1
            // frame 3: 仍在滑移 (670,320) (drift=15px > 8px) -> 记样本 2 + sleep 65ms
            // frame 4: 已停稳在 (672,320) (drift=2px <= 8px) -> 总实测 32px vs 预期 93.6px (误差 66% > 40%) -> 跳过标定不污染 kx!
            // frame 5+: 浮标彻底顶死不动 -> 后续常规步正常触发 motion_clamp_streak >= 3 -> Clamped!
            if (frame_no == 1) return make_ai_bobber_hit(petit::BobberState::Miss, {640, 320}, 0.05, 0.90);
            if (frame_no == 2) return make_ai_bobber_hit(petit::BobberState::Miss, {655, 320}, 0.05, 0.90);
            if (frame_no == 3) return make_ai_bobber_hit(petit::BobberState::Miss, {670, 320}, 0.05, 0.90);
            return make_ai_bobber_hit(petit::BobberState::Miss, {672, 320}, 0.05, 0.90);
        });

        struct RecordingSleepClock final : public petit::IClock {
            double t = 10.0;
            std::vector<double> sleeps;
            double now_s() const override { return t; }
            void sleep_s(double s) override {
                if (s > 0.0) {
                    sleeps.push_back(s);
                    t += s;
                }
            }
        } clk;
        struct FlickTouch final : public petit::ITouchBackend {
            std::vector<petit::Point> moves;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int x, int y, int) override { moves.push_back({x, y}); return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[&](int) {
            ++frame_no;
            return blank_frame(190, 120, 20);
        }};
        auto live_fish = [](const petit::ImageView&) {
            petit::FishShadow f{};
            f.cx = 760;
            f.cy = 320;
            return std::vector<petit::FishShadow>{f};
        };

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {760, 320}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, live_fish, std::nullopt, petit::CastStrategy::FlickCast);

        // 首段甩指一步跨出 ~37dp（远超 deadbeat 24dp 步长限制）
        EXPECT_FALSE(tb.moves.empty());
        EXPECT_NEAR(tb.moves.front().x - mapper.cast_stick_center().x, 37.0, 1.0);
        // 核验 120ms 稳定等待与 65ms 移动采样等待真实发生
        bool saw_120ms = false;
        bool saw_65ms = false;
        for (double sl : clk.sleeps) {
            if (std::abs(sl - 0.120) < 1e-6) saw_120ms = true;
            if (std::abs(sl - 0.065) < 1e-6) saw_65ms = true;
        }
        EXPECT_TRUE(saw_120ms);
        EXPECT_TRUE(saw_65ms);
        // 超差 40% 跳过更新增益，kx/ky/n 零污染
        const auto [kx_after, ky_after, n_after] = petit::detail::get_reticle_aim_calib_for_test();
        EXPECT_NEAR(kx_after, 2.5, 1e-9);
        EXPECT_NEAR(ky_after, 2.5, 1e-9);
        EXPECT_EQ(n_after, 0);
        // 顶墙不动仍被 motion_clamp 检出 Clamped 取消
        EXPECT_TRUE(res.clamped);
        EXPECT_EQ(res.status, petit::AimCastStatus::Clamped);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 20. FlickCast 已校准全链路直达：1.0x 跨距甩出、零速度提前量（关闭 predictive_lead）、合法误差内自校准并复核命中松手。
PETIT_TEST(FlickCastCalibratedFullCycleDisablesLeadAndConfirmsHit) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_bobber_tpl(), {});
    petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 3);

    int frame_no = 0;
    ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                   const petit::ReticleClassifierAI*) {
        // frame 1: Miss 在 (640,320)，鱼在 (765,320) 距 125px -> 已校准 1.0x 甩指 50dp
        // frame 2: 直接落入 (762,320) 实线 Hit（实测位移 122px vs 预期 125px，误差 2.4% <= 40%，合法自校准）
        // frame 3: 复核帧确认 (762,320) Hit 且近邻鱼影 (765,320) 偏移 3px < 28px -> 直接松手
        if (frame_no == 1) return make_ai_bobber_hit(petit::BobberState::Miss, {640, 320}, 0.05, 0.90);
        return make_ai_bobber_hit(petit::BobberState::Hit, {762, 320}, 0.96);
    });
    FakeClock clk;
    struct MoveCapTouch final : public petit::ITouchBackend {
        std::vector<petit::Point> moves;
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int x, int y, int) override { moves.push_back({x, y}); return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    ScriptFrameSource frames{[&](int) {
        ++frame_no;
        return blank_frame(190, 120, 20);
    }};
    auto live_fish = [](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = 765;
        f.cy = 320;
        return std::vector<petit::FishShadow>{f};
    };
    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.vision = &vb;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const auto res = petit::aim_and_cast_reticle_guarded(
        ctx, {765, 320}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
        petit::OceanSide::None, false, {}, live_fish, std::make_pair(90.0, 0.0), petit::CastStrategy::FlickCast);
    EXPECT_TRUE(res.hit_fish);
    EXPECT_TRUE(res.cast_released);
    EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
    EXPECT_EQ(tb.moves.size(), std::size_t{1});
    EXPECT_EQ(tb.moves.front().x, mapper.cast_stick_center().x + 50); // 125 / 2.5 * 1.0 = 50dp，关闭提前量
    const auto [kx_after, ky_after, n_after] = petit::detail::get_reticle_aim_calib_for_test();
    (void)ky_after;
    EXPECT_TRUE(n_after >= 4); // 合法误差内允许更新增益样本计数
    EXPECT_TRUE(kx_after > 2.3 && kx_after < 2.6);
    bool saw_zero_vel_aim = false;
    for (const auto& l : logs) {
        if (l.find("v=(0,0) -> aim=(765,320)") != std::string::npos) saw_zero_vel_aim = true;
    }
    EXPECT_TRUE(saw_zero_vel_aim);
    EXPECT_EQ(guard.active_count(), 0);
}

// 21. P0 守门：patrol_only=true 在全部 4 套抛竿策略下严格零抛竿、零鱼影接管、零残留触点。
PETIT_TEST(PatrolOnlyIsolationAcrossAllFourCastStrategies) {
    struct AlwaysIdleHud final : public petit::IHudProbe {
        bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
    };

    petit::Image coast_with_fish(1280, 720, 3);
    coast_with_fish.fill_bgr(120, 175, 200);
    coast_with_fish.fill_rect_bgr({0, 100, 680, 560}, 195, 125, 18); // 左侧清晰深蓝海面
    coast_with_fish.fill_rect_bgr({380, 260, 42, 24}, 125, 45, 8);   // 海面清晰暗鱼影

    const std::array<petit::CastStrategy, 4> strategies = {
        petit::CastStrategy::V034Classic,
        petit::CastStrategy::MobileRefined,
        petit::CastStrategy::CenterRecheck,
        petit::CastStrategy::FlickCast,
    };

    for (petit::CastStrategy st : strategies) {
        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::BiteDetector bite;
        petit::VisionBundle vb;
        vb.bobber.set_templates(make_minimal_bobber_tpl(), {});
        AlwaysIdleHud hud;
        int cap_cnt = 0;
        ScriptFrameSource frames{[&](int) {
            ++cap_cnt;
            return coast_with_fish.clone();
        }};
        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.vision = &vb;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };
        ctx.is_stopping = [&]() { return cap_cnt >= 14; };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.patrol_minutes = 1.0;
        cfg.cast_strategy = st;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_TRUE(cap_cnt >= 6);
        EXPECT_TRUE(tb.total_ops > 0);
        EXPECT_EQ(res.casts_attempted, 0);
        EXPECT_EQ(res.fish_sighted, 0);
        EXPECT_EQ(res.total_catches, 0);
        EXPECT_EQ(guard.active_count(), 0);
        for (const auto& l : logs) {
            EXPECT_EQ(l.find("转屏对准鱼影中心"), std::string::npos);
            EXPECT_EQ(l.find("抛竿圈"), std::string::npos);
        }
    }
}

// 22. 多指安全：巡海经 slew_camera(..., keep_contact_held=true) 持续按住 contact 1 后遇正前方鱼影，
//     在按下抛竿按钮 contact 0 前必须已彻底释放 contact 1，且任务退出后 active_count()==0。
PETIT_TEST(CoastalFishEngageReleasesSlewCameraContactBeforeAim) {
    struct AlwaysEquippedHud final : public petit::IHudProbe {
        bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
    };

    // 构造带斜向海岸线的无鱼巡海帧（迫使 contour_2d 调用 slew_camera(..., true) 持续按住 contact 1）
    petit::Image cruise_curved_coast(1280, 720, 3);
    cruise_curved_coast.fill_bgr(120, 175, 200);
    for (int y = 60; y < 680; ++y) {
        const int shore_x = std::clamp(760 - (y - 60) / 2, 260, 920);
        cruise_curved_coast.fill_rect_bgr({0, y, shore_x, 1}, 195, 125, 18);
    }
    // 紧接着在画面水平正中正前方 (640, 260) 放置清晰鱼影（|dx|==0 <= kCenterTolPx，使 center_camera_on_fish 无需 drag_camera）
    petit::Image fish_straight_ahead = cruise_curved_coast.clone();
    fish_straight_ahead.fill_rect_bgr({618, 248, 44, 24}, 122, 42, 8);

    petit::CoordMapper mapper(1280, 720);
    const petit::Point cast_pt = mapper.point("cast_button");
    petit::BiteDetector bite;
    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_bobber_tpl(), {});
    AlwaysEquippedHud hud;

    struct ContactTrackTouch final : public petit::ITouchBackend {
        petit::Point cast_btn{};
        bool c1_active = false;
        bool saw_c1_held_before_fish = false;
        bool saw_cast_down = false;
        bool c1_was_held_during_cast_down = false;
        bool touch_down(int contact, int x, int y, int) override {
            if (contact == 1) {
                c1_active = true;
                if (!saw_cast_down) saw_c1_held_before_fish = true;
            }
            if (contact == 0 && std::hypot(x - cast_btn.x, y - cast_btn.y) <= 24.0) {
                saw_cast_down = true;
                if (c1_active) c1_was_held_during_cast_down = true;
            }
            return true;
        }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int contact) override {
            if (contact == 1) c1_active = false;
            return true;
        }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int, int, int, int, int, int) override { return true; }
    } tb;
    tb.cast_btn = cast_pt;

    // 抛竿进入瞄准后立即返回两帧居中 Hit 让其完成抛竿并被 is_stopping 安全收尾
    ScopedBobberHookGuard hook([&](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                   const petit::ReticleClassifierAI*) {
        return make_ai_bobber_hit(petit::BobberState::Hit, {640, 260}, 0.96);
    });

    FakeClock clk;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    int frame_idx = 0;
    ScriptFrameSource frames{[&](int) {
        ++frame_idx;
        // 前面持续巡海，直到观测到 slew_camera 按住 contact 1 后立即切入正前方鱼影帧
        if (!tb.saw_c1_held_before_fish && frame_idx < 25) {
            return cruise_curved_coast.clone();
        }
        return fish_straight_ahead.clone();
    }};

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.vision = &vb;
    ctx.hud_probe = &hud;
    ctx.is_stopping = [&]() { return tb.saw_cast_down || frame_idx >= 60; };

    petit::PatrolFishingConfig cfg{};
    cfg.patrol_only = false;
    cfg.use_map = false;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    cfg.continuous_sprint = false;
    cfg.patrol_minutes = 1.0;
    cfg.bite_timeout_s = 0.5;
    cfg.cast_strategy = petit::CastStrategy::V034Classic;

    (void)petit::run_coastal_fishing(ctx, cfg);
    EXPECT_TRUE(tb.saw_c1_held_before_fish);
    EXPECT_TRUE(tb.saw_cast_down);
    EXPECT_FALSE(tb.c1_was_held_during_cast_down);
    EXPECT_EQ(guard.active_count(), 0);
}

namespace {

petit::Image r17_flip_h(const petit::ImageView& src) {
    petit::Image dst(src.width(), src.height(), src.channels(), 0);
    const int ch = src.channels();
    for (int y = 0; y < src.height(); ++y) {
        const auto* sr = src.row(y);
        auto* dr = dst.row(y);
        for (int x = 0; x < src.width(); ++x) {
            const int rx = src.width() - 1 - x;
            for (int c = 0; c < ch; ++c) dr[rx * ch + c] = sr[x * ch + c];
        }
    }
    return dst;
}

void r17_draw_sprint_button(petit::Image& img, petit::Point center, double scale, bool lit_yellow_ring) {
    const double s = std::max(0.25, scale);
    const int half = static_cast<int>(std::lround(60.0 * s));
    const int x0 = std::max(0, center.x - half);
    const int y0 = std::max(0, center.y - half);
    const int x1 = std::min(img.width(), center.x + half + 1);
    const int y1 = std::min(img.height(), center.y + half + 1);
    for (int y = y0; y < y1; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = x0; x < x1; ++x) {
            const double d =
                std::hypot(static_cast<double>(x - center.x), static_cast<double>(y - center.y)) / s;
            std::uint8_t* p = row + static_cast<std::size_t>(x) * 3;
            if (d <= 30.0) {
                p[0] = static_cast<std::uint8_t>((static_cast<int>(p[0]) * 6 + 40 * 4) / 10);
                p[1] = static_cast<std::uint8_t>((static_cast<int>(p[1]) * 6 + 52 * 4) / 10);
                p[2] = static_cast<std::uint8_t>((static_cast<int>(p[2]) * 6 + 55 * 4) / 10);
                if (d <= 11.0) {
                    p[0] = 225;
                    p[1] = 236;
                    p[2] = 232;
                }
            } else if (lit_yellow_ring && d >= 32.5 && d <= 44.5) {
                p[0] = 68;
                p[1] = 224;
                p[2] = 234;
            } else if (lit_yellow_ring && d > 47.0 && d <= 55.0) {
                p[0] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(p[0]) + 10));
                p[1] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(p[1]) + 28));
                p[2] = static_cast<std::uint8_t>(std::min(255, static_cast<int>(p[2]) + 30));
            }
        }
    }
}

struct R17AlwaysIdleHud final : public petit::IHudProbe {
    bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
    bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
};

} // namespace

// 23. R17-A1：远距大跨度高 bot_y 横坡道强制纯内陆横移（L/R 严格对称），同时保留 8a_stage0 契约并复核 R16 真实 ONNX 关键帧。
PETIT_TEST(R17PierPhase1FarWideRampHighBotYAndRealOnnxSymmetry) {
    // (1) 白盒对称矩阵（L/R 双侧）
    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        auto make_st = [&](double clearance, double bot_y, bool blk_c, int nf = 0, int uf = 0) {
            petit::PierObstacleState st{};
            st.total_px = 68000;
            st.ahead_px = 52000;
            st.side_front_px = 68000;
            st.near_feet_px = nf;
            st.under_feet_px = uf;
            st.blocking_center = blk_c;
            st.detected = true;
            st.in_no_go_zone = true;
            st.pier_top_y_720 = 94.0;
            st.pier_bottom_y_720 = bot_y;
            if (side == petit::OceanSide::Left) {
                st.pier_left_x_720 = 20.0;
                st.pier_right_x_720 = 640.0 - clearance;
            } else {
                st.pier_left_x_720 = 640.0 + clearance;
                st.pier_right_x_720 = 1260.0;
            }
            return st;
        };

        // 远距高入场大跨度横坡道（bot_y ∈ [175, 240)，模拟 R16 t0666s 提前 1-2 拍）-> 必出纯横移
        const auto d_high =
            petit::evaluate_pier_phase1_step(side, make_st(-446.0, 190.0, true), false, false, 0.0, 0);
        EXPECT_FALSE(d_high.cleared_pier);
        EXPECT_TRUE(d_high.shifting_inland);
        EXPECT_TRUE(d_high.wide_wall_ahead);
        EXPECT_TRUE(d_high.pure_inland_step);

        // R16 t0216s 实测边界（clr=-214, bot_y=274）-> 稳出纯横移，不再贴着 -220 边缘抖动
        const auto d_t0216 =
            petit::evaluate_pier_phase1_step(side, make_st(-214.0, 274.0, true), false, false, 0.0, 0);
        EXPECT_TRUE(d_t0216.wide_wall_ahead);
        EXPECT_TRUE(d_t0216.pure_inland_step);

        // 门控下界：clr=-190, bot_y=175 -> 触发；clr=-178, bot_y=286（8a_stage0 契约）-> 保留 45° 斜前
        const auto d_edge =
            petit::evaluate_pier_phase1_step(side, make_st(-190.0, 175.0, true), false, false, 0.0, 0);
        EXPECT_TRUE(d_edge.wide_wall_ahead);
        EXPECT_TRUE(d_edge.pure_inland_step);

        const auto d_8a =
            petit::evaluate_pier_phase1_step(side, make_st(-178.0, 286.0, true), false, false, 0.0, 0);
        EXPECT_TRUE(d_8a.shifting_inland);
        EXPECT_FALSE(d_8a.wide_wall_ahead);
        EXPECT_FALSE(d_8a.pure_inland_step);

        // 极高远目标 (bot_y < 175) 不误锁纯横移
        const auto d_too_high =
            petit::evaluate_pier_phase1_step(side, make_st(-240.0, 165.0, true), false, false, 0.0, 0);
        EXPECT_FALSE(d_too_high.wide_wall_ahead);
        EXPECT_FALSE(d_too_high.pure_inland_step);

        // 坡道已撤出中线（类似 t0857s: clr=+40, !blkC）-> 保持斜前避让
        const auto d_clear =
            petit::evaluate_pier_phase1_step(side, make_st(40.0, 400.0, false), true, true, 0.2, 0);
        EXPECT_TRUE(d_clear.shifting_inland);
        EXPECT_FALSE(d_clear.wide_wall_ahead);
        EXPECT_FALSE(d_clear.pure_inland_step);
    }

    // (2) 真实 coastal_seg.onnx 回放 720P R16 关键帧（无本地 artifacts/ORT 时自动跳过）
    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const fs::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const fs::path preset_720 = res_dir / "presets" / "default_anchors.json";
    const fs::path r16_dir =
        res_dir.parent_path().parent_path() / "artifacts" / "Next-Live-20261213" / "stage-g-720p-r16" / "frames";
    if (!fs::is_regular_file(seg_model) || !petit::OrtRuntime::instance().available() ||
        !fs::is_regular_file(r16_dir / "stage-g-720p-r16_t0666s_masked.png")) {
        return;
    }

    petit::CoastalAiBundle ai;
    std::string err;
    EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
    EXPECT_TRUE(ai.segmenter.ready());

    petit::CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto load_frame = [&](const std::string& tag, bool mir) {
        auto loaded = petit::load_png_file(r16_dir / ("stage-g-720p-r16_" + tag + "_masked.png"));
        EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
        return mir ? r17_flip_h(loaded.value.view()) : std::move(loaded.value);
    };

    // t0216s & t0666s（原+镜）：均稳出 wide_wall_ahead=true, pure_inland_step=true
    for (const std::string& tag : {std::string("t0216s"), std::string("t0666s")}) {
        for (const bool mir : {false, true}) {
            const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
            const petit::Image img = load_frame(tag, mir);
            const auto sc = petit::segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
            EXPECT_TRUE(sc.used_coastal_seg_onnx);
            const auto pst = petit::analyze_pier_obstacle(sc.pier_mask_small.view());
            const auto p1 = petit::evaluate_pier_phase1_step(side, pst, false, false, 0.0, 0);
            EXPECT_TRUE(p1.wide_wall_ahead);
            EXPECT_TRUE(p1.pure_inland_step);
        }
    }

    // t0666s 上移 50px / 70px（bot_y < 240 高入场态，原+镜）：仍稳出 wide_wall_ahead=true, pure_inland_step=true
    for (const int shift_up_720 : {50, 70}) {
        for (const bool mir : {false, true}) {
            const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
            const petit::Image img = load_frame("t0666s", mir);
            const auto sc = petit::segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
            const int dy_s = shift_up_720 / 4;
            petit::Image shifted(sc.pier_mask_small.width(), sc.pier_mask_small.height(), petit::PixelFormat::Gray8, 0);
            for (int y = 0; y + dy_s < shifted.height(); ++y) {
                std::memcpy(shifted.row(y), sc.pier_mask_small.row(y + dy_s),
                            static_cast<std::size_t>(shifted.width()));
            }
            const auto pst = petit::analyze_pier_obstacle(shifted.view());
            EXPECT_TRUE(pst.pier_bottom_y_720.has_value() && *pst.pier_bottom_y_720 < 240.0);
            const auto p1 = petit::evaluate_pier_phase1_step(side, pst, false, false, 0.0, 0);
            EXPECT_TRUE(p1.wide_wall_ahead);
            EXPECT_TRUE(p1.pure_inland_step);
        }
    }

    // t0711s & t0723s（原+镜）：正对坡道口 ahead>=48k 硬穿透冷却 + 强制纯横移
    for (const std::string& tag : {std::string("t0711s"), std::string("t0723s")}) {
        for (const bool mir : {false, true}) {
            const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
            const petit::Image img = load_frame(tag, mir);
            const auto sc = petit::segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
            const auto pst = petit::analyze_pier_obstacle(sc.pier_mask_small.view());
            EXPECT_TRUE(pst.ahead_px >= 48000);
            const auto p1 = petit::evaluate_pier_phase1_step(side, pst, false, false, 0.0, 0);
            EXPECT_TRUE(p1.wide_wall_ahead);
            EXPECT_TRUE(p1.pure_inland_step);
        }
    }

    // t0850s（开阔海滩，原+镜）：零码头误报；t0857s（已撤出中线，原+镜）：保持斜前不误锁纯横移
    for (const bool mir : {false, true}) {
        const petit::Image img850 = load_frame("t0850s", mir);
        const auto sc850 = petit::segment_coastal_scene(img850.view(), &ai.segmenter, &mapper, true);
        const auto pst850 = petit::analyze_pier_obstacle(sc850.pier_mask_small.view());
        EXPECT_EQ(pst850.total_px, 0);
        EXPECT_EQ(pst850.ahead_px, 0);

        const petit::OceanSide side857 = mir ? petit::OceanSide::Left : petit::OceanSide::Right;
        const petit::Image img857 = load_frame("t0857s", mir);
        const auto sc857 = petit::segment_coastal_scene(img857.view(), &ai.segmenter, &mapper, true);
        const auto pst857 = petit::analyze_pier_obstacle(sc857.pier_mask_small.view());
        const auto p1_857 = petit::evaluate_pier_phase1_step(side857, pst857, true, true, 0.3, 0);
        EXPECT_TRUE(p1_857.clearance_px > 0.0);
        EXPECT_FALSE(p1_857.wide_wall_ahead);
        EXPECT_FALSE(p1_857.pure_inland_step);
    }
}

// 24. R17-A2：绕桥冷却期内遇 under_feet_px>0 或 ahead_px>=48k 硬穿透立即避桥 + 深内陆绕桥坡道未清出严禁直推爬坡（L/R 对称）。
PETIT_TEST(R17PierCooldownPenetrationAndInlandBypassEnvelopeGuardLR) {
    constexpr double kPi = 3.14159265358979323846;
    const fs::path preset_720 = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::exists(preset_720));

    // (1) 冷却穿透闭环（双侧 × 双触发条件：ahead>=48k 与 under_feet>0）
    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        for (const bool use_under_feet : {false, true}) {
            FakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct PenSim {
                int frames = 0;
                int bypass_entries = 0;
                bool first_handoff_done = false;
                double first_handoff_t = -1e9;
                double second_entry_t = -1e9;
                int post_handoff_frames = 0;
            } sim;

            auto make_scene = [&](int mode /*0=pier_wall, 1=clear_beach, 2=severe_pier*/) {
                petit::Image img(320, 180, 3);
                img.fill_bgr(185, 205, 215);
                img.fill_rect_bgr({0, 0, 118, 180}, 195, 125, 18); // 左侧深海 ~37%
                if (mode == 0) {
                    img.fill_rect_bgr({115, 24, 90, 52}, 55, 105, 165);
                } else if (mode == 2) {
                    if (use_under_feet) {
                        // 仅在脚底中线区 (y∈[99,135), x∈[128,192)) 放置木板（under_feet_px>0，ahead_px<48k）
                        img.fill_rect_bgr({115, 104, 70, 26}, 55, 105, 165);
                    } else {
                        // 正前大片木坡道（ahead_px>=48k, under_feet_px==0）
                        img.fill_rect_bgr({115, 22, 110, 60}, 55, 105, 165);
                    }
                }
                if (side == petit::OceanSide::Right) {
                    img = r17_flip_h(img.view());
                }
                return img;
            };

            // 先核实合成帧严格满足目标触发指标（排除空壳测试）
            {
                const auto f2 = make_scene(2);
                const auto sc2 = petit::segment_coastal_scene(f2.view(), nullptr, &mapper, false);
                const auto p2 = petit::analyze_pier_obstacle(sc2.pier_mask_small.view());
                if (use_under_feet) {
                    EXPECT_TRUE(p2.under_feet_px > 0);
                    EXPECT_TRUE(p2.ahead_px < 48000);
                } else {
                    EXPECT_TRUE(p2.ahead_px >= 48000);
                    EXPECT_EQ(p2.under_feet_px, 0);
                }
            }

            MockTouch tb;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            R17AlwaysIdleHud hud;
            ScriptFrameSource frames{[&](int) {
                ++sim.frames;
                if (sim.bypass_entries == 0) {
                    return make_scene(0); // 触发第 1 次绕桥
                }
                if (!sim.first_handoff_done) {
                    return make_scene(1); // 立即清桥完成交回，置 18s 绕桥冷却
                }
                ++sim.post_handoff_frames;
                if (sim.post_handoff_frames == 1) {
                    clock.sleep_s(1.0); // 仍深处于 18s 冷却期内
                }
                return make_scene(2); // 立刻呈现实锤重度坡道/脚底触板，验证硬穿透冷却
            }};

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("启动斜前绕码头状态机") != std::string_view::npos) {
                    ++sim.bypass_entries;
                    if (sim.bypass_entries == 2) {
                        sim.second_entry_t = clock.now_s();
                    }
                }
                if (l.find("木码头绕行完成并重新锁定海岸线") != std::string_view::npos) {
                    sim.first_handoff_done = true;
                    sim.first_handoff_t = clock.now_s();
                }
            };
            ctx.is_stopping = [&]() { return sim.bypass_entries >= 2 || sim.frames >= 80; };

            petit::PatrolFishingConfig cfg{};
            cfg.patrol_only = true;
            cfg.use_map = false;
            cfg.use_onnx = false;
            cfg.auto_eat = false;
            cfg.auto_claim_footprints = false;
            cfg.continuous_sprint = false;
            cfg.patrol_minutes = 2.0;
            (void)petit::run_coastal_fishing(ctx, cfg);

            EXPECT_TRUE(sim.first_handoff_done);
            EXPECT_EQ(sim.bypass_entries, 2);
            EXPECT_TRUE(sim.second_entry_t - sim.first_handoff_t < 6.0); // 远小于 18s 冷却，证实硬穿透生效
            EXPECT_EQ(guard.active_count(), 0);
        }
    }

    // (2) 深内陆绕桥前走腿包络守卫（双侧）：坡道持续封锁中线时，try_inland_bypass_with_recovery 严禁直推前走爬坡
    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        FakeClock clock;
        petit::CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        const petit::Point jc = mapper.point("joystick_center");

        struct EnvSim {
            int frames = 0;
            bool in_inland_bridge = false;
            bool finished_inland_bridge = false;
            int pure_fwd_moves_in_bridge = 0;
            bool saw_false_success = false;
        } sim;

        struct BridgeTouch final : public petit::ITouchBackend {
            BridgeTouch(EnvSim& sim_ref, petit::Point center) : s(sim_ref), c(center) {}
            EnvSim& s;
            petit::Point c;
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == petit::VirtualJoystick::kMoveContact) check(x, y);
                return true;
            }
            bool touch_move(int ct, int x, int y, int) override {
                if (ct == petit::VirtualJoystick::kMoveContact) check(x, y);
                return true;
            }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            void check(int x, int y) {
                if (!s.in_inland_bridge || s.finished_inland_bridge) return;
                const double dx = static_cast<double>(x - c.x);
                const double dy = static_cast<double>(y - c.y);
                if (std::hypot(dx, dy) < 40.0) return;
                const double ang = std::atan2(dy, dx);
                if (std::abs(ang - (-kPi * 0.5)) < 0.25) {
                    ++s.pure_fwd_moves_in_bridge;
                }
            }
        } tb{sim, jc};

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        R17AlwaysIdleHud hud;
        ScriptFrameSource frames{[&](int) {
            const int f = sim.frames++;
            petit::Image img(320, 180, 3);
            img.fill_bgr(182, 202, 212);
            img.fill_rect_bgr({0, 0, 96, 180}, 195, 125, 18); // 静止场景触发 Phase 1 停滞切入深内陆绕桥
            if (f >= 2) {
                img.fill_rect_bgr({88, 22, 140, 62}, 52, 102, 162); // 宽坡道持续封锁中线
            }
            if (side == petit::OceanSide::Right) {
                img = r17_flip_h(img.view());
            }
            return img;
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("改走受限深内陆绕桥走廊") != std::string_view::npos) sim.in_inland_bridge = true;
            if (l.find("深内陆绕桥成功") != std::string_view::npos) sim.saw_false_success = true;
            if (l.find("木码头绕行与深内陆绕桥均受阻") != std::string_view::npos) sim.finished_inland_bridge = true;
        };
        ctx.is_stopping = [&]() { return sim.finished_inland_bridge || sim.frames >= 180; };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.continuous_sprint = true;
        cfg.sprint_mode = petit::PatrolSprintMode::Smart;
        cfg.patrol_minutes = 2.0;
        (void)petit::run_coastal_fishing(ctx, cfg);

        EXPECT_TRUE(sim.in_inland_bridge);
        EXPECT_TRUE(sim.finished_inland_bridge);
        EXPECT_FALSE(sim.saw_false_success);
        EXPECT_EQ(sim.pure_fwd_moves_in_bridge, 0);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 25. R17-B：疾跑点按后黄光亮起前加速盲窗单帧触发绕桥 + 临桥早警严禁 blind_tap_recover 补按 + side_front 缺 ahead>=6k 防空触发（L/R 对称）。
PETIT_TEST(R17SprintDarkTapBlindWindowEarlyWarnNoRecoverAndAhead6kGateLR) {
    const fs::path preset_720 = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::exists(preset_720));

    auto make_720_frame = [&](petit::OceanSide side,
                              bool sprint_lit,
                              const petit::CoordMapper& mapper,
                              int pier_mode /*0=none, 1=early_warn(~12k), 2=urgent_sf16k_ahead16k, 3=edge_sf_only_ahead0*/,
                              int scroll_phase = 0) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        constexpr int kShimmers[5] = {-18, 6, -6, 18, 0};
        const int shimmer = (scroll_phase > 0) ? kShimmers[scroll_phase % 5] : 0;
        img.fill_bgr(static_cast<std::uint8_t>(std::clamp(185 + shimmer, 0, 255)),
                     static_cast<std::uint8_t>(std::clamp(205 + shimmer, 0, 255)),
                     static_cast<std::uint8_t>(std::clamp(215 + shimmer, 0, 255)));
        img.fill_rect_bgr({750, 0, 530, 720}, 195, 125, 18); // 右侧直海，距中线 110px (|b|≈19°<=24° 满足 Smart 疾跑)
        if (pier_mode == 1) {
            // 临桥早警区：x∈[780,928]（镜像 352..500 避开左上 HUD 补全边界），total/sf ≈ 12.4k >= 12k, < 14k, detected=false
            img.fill_rect_bgr({780, 92, 148, 84}, 55, 105, 165);
        } else if (pier_mode == 2) {
            // 疾跑单帧急警区：x∈[780,928], y∈[92,200]，sf ≈ 16.0k >= 14k 且 ahead ≈ 16.0k ∈ [6k,24k), detected=false
            img.fill_rect_bgr({780, 92, 148, 108}, 55, 105, 165);
        } else if (pier_mode == 3) {
            // 远边角干扰区（模拟 L75/L344 端点 A）：x∈[1060,1276], y∈[100,320] 完全落在 ahead_roi (x<1050) 外！
            // side_front_px >= 40k >= 14k, ahead_px == 0 < 6k, detected=false, in_no_go_zone=false
            img.fill_rect_bgr({1060, 100, 216, 220}, 55, 105, 165);
        }
        if (side == petit::OceanSide::Left) {
            img = r17_flip_h(img.view());
        }
        r17_draw_sprint_button(img, mapper.point("sprint_button"), mapper.scale(), sprint_lit);
        return img;
    };

    // 先验证 mode=2 与 mode=3 的精确几何指标（L/R 严格对称）
    {
        petit::CoordMapper pm(1280, 720);
        EXPECT_TRUE(pm.apply_profile_file(preset_720).ok());
        for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
            const auto f2 = make_720_frame(side, false, pm, 2);
            const auto sc2 = petit::segment_coastal_scene(f2.view(), nullptr, &pm, false);
            const auto p2 = petit::analyze_pier_obstacle(sc2.pier_mask_small.view());
            EXPECT_FALSE(p2.detected);
            EXPECT_FALSE(p2.in_no_go_zone);
            EXPECT_TRUE(p2.side_front_px >= 14000);
            EXPECT_TRUE(p2.ahead_px >= 6000 && p2.ahead_px < 24000);

            const auto f3 = make_720_frame(side, true, pm, 3);
            const auto sc3 = petit::segment_coastal_scene(f3.view(), nullptr, &pm, false);
            const auto p3 = petit::analyze_pier_obstacle(sc3.pier_mask_small.view());
            EXPECT_FALSE(p3.detected);
            EXPECT_FALSE(p3.in_no_go_zone);
            EXPECT_TRUE(p3.side_front_px >= 14000);
            EXPECT_TRUE(p3.ahead_px < 6000);
        }
    }

    // (1) 疾跑点按后黄光未亮前加速盲窗（vis_spr=0，fired_in_current_hold=true / dt<=2.0s）：mode=2 必须第 1 帧单帧触发绕桥（L/R 对称）
    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        FakeClock clock;
        petit::CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
        const petit::Point sp_btn = mapper.point("sprint_button");

        struct DarkTapSim {
            int frames = 0;
            int sprint_taps = 0;
            int pier_frames_seen = 0;
            int pier_frames_at_trigger = -1;
            bool in_bypass = false;
        } sim;

        struct TapTouch final : public petit::ITouchBackend {
            TapTouch(DarkTapSim& sim_ref, petit::Point sprint_pt) : s(sim_ref), sp(sprint_pt) {}
            DarkTapSim& s;
            petit::Point sp;
            bool touch_down(int ct, int x, int y, int) override {
                if (ct == petit::VirtualJoystick::kActionContact && std::hypot(x - sp.x, y - sp.y) <= 45.0) {
                    ++s.sprint_taps;
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (std::hypot(x - sp.x, y - sp.y) <= 45.0) ++s.sprint_taps;
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb{sim, sp_btn};

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        R17AlwaysIdleHud hud;
        ScriptFrameSource frames{[&](int) {
            ++sim.frames;
            // 每帧推进 0.25s 模拟真实抓帧节奏，使外圈满推稳态 >=0.45s 后自然点按疾跑按钮（且游戏黄光尚未亮起）。
            clock.sleep_s(0.25);
            if (sim.sprint_taps == 0) {
                return make_720_frame(side, /*sprint_lit=*/false, mapper, 0, sim.frames);
            }
            if (!sim.in_bypass) {
                ++sim.pier_frames_seen;
                return make_720_frame(side, /*sprint_lit=*/false, mapper, 2, sim.frames);
            }
            return make_720_frame(side, /*sprint_lit=*/false, mapper, 0, sim.frames);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("启动斜前绕码头状态机") != std::string_view::npos) {
                sim.in_bypass = true;
                if (sim.pier_frames_at_trigger < 0) {
                    sim.pier_frames_at_trigger = sim.pier_frames_seen;
                }
            }
        };
        ctx.is_stopping = [&]() { return sim.in_bypass || sim.frames >= 35; };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.continuous_sprint = true;
        cfg.sprint_mode = petit::PatrolSprintMode::Smart;
        cfg.patrol_minutes = 2.0;
        (void)petit::run_coastal_fishing(ctx, cfg);

        EXPECT_TRUE(sim.sprint_taps >= 1);
        EXPECT_TRUE(sim.in_bypass);
        EXPECT_EQ(sim.pier_frames_at_trigger, 1); // 暗窗单帧触发，绝不漏拍冲入 129k/13k
        EXPECT_EQ(guard.active_count(), 0);
    }

    // (2) 临桥早警（pier_early_warning）严禁触发 blind_tap_recover 或补按疾跑（同时对照无早警必触发 blind_tap_recover 排空壳）
    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        for (const bool enable_early_warn : {false, true}) {
            FakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());
            const petit::Point sp_btn = mapper.point("sprint_button");

            struct RecoverSim {
                int frames = 0;
                int sprint_taps_total = 0;
                int sprint_taps_in_warn = 0;
                bool in_warn_window = false;
                bool saw_blind_recover = false;
            } sim;

            struct RecTouch final : public petit::ITouchBackend {
                RecTouch(RecoverSim& sim_ref, petit::Point sprint_pt) : s(sim_ref), sp(sprint_pt) {}
                RecoverSim& s;
                petit::Point sp;
                bool touch_down(int ct, int x, int y, int) override {
                    if (ct == petit::VirtualJoystick::kActionContact && std::hypot(x - sp.x, y - sp.y) <= 45.0) {
                        ++s.sprint_taps_total;
                        if (s.in_warn_window) ++s.sprint_taps_in_warn;
                    }
                    return true;
                }
                bool touch_move(int, int, int, int) override { return true; }
                bool touch_up(int) override { return true; }
                bool click(int x, int y, int, int) override {
                    if (std::hypot(x - sp.x, y - sp.y) <= 45.0) {
                        ++s.sprint_taps_total;
                        if (s.in_warn_window) ++s.sprint_taps_in_warn;
                    }
                    return true;
                }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
            } tb{sim, sp_btn};

            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            R17AlwaysIdleHud hud;
            ScriptFrameSource frames{[&](int) {
                ++sim.frames;
                clock.sleep_s(0.45);
                if (sim.sprint_taps_total >= 2) {
                    sim.in_warn_window = true;
                }
                const int mode = (enable_early_warn && sim.in_warn_window) ? 1 : 0;
                return make_720_frame(side, /*sprint_lit=*/false, mapper, mode, sim.frames);
            }};

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("停止盲点并主动松杆校准重按左摇杆自愈") != std::string_view::npos) {
                    sim.saw_blind_recover = true;
                }
            };
            ctx.is_stopping = [&]() { return sim.saw_blind_recover || sim.frames >= 20; };

            petit::PatrolFishingConfig cfg{};
            cfg.patrol_only = true;
            cfg.use_map = false;
            cfg.use_onnx = false;
            cfg.auto_eat = false;
            cfg.auto_claim_footprints = false;
            cfg.continuous_sprint = true;
            cfg.sprint_mode = petit::PatrolSprintMode::Smart;
            cfg.patrol_minutes = 2.0;
            (void)petit::run_coastal_fishing(ctx, cfg);

            EXPECT_TRUE(sim.sprint_taps_total >= 2);
            if (enable_early_warn) {
                EXPECT_FALSE(sim.saw_blind_recover);
                EXPECT_EQ(sim.sprint_taps_in_warn, 0);
            } else {
                EXPECT_TRUE(sim.saw_blind_recover); // 对照组确实能触发 blind_tap_recover，排除空壳测试
            }
            EXPECT_EQ(guard.active_count(), 0);
        }
    }

    // (3) ahead_px < 6000 防空触发门控（L/R 对称）：疾跑亮黄光下 side_front>=14k 但 ahead<6k（L75/L344 端点边角）绝不误进绕桥
    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        FakeClock clock;
        petit::CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        int frames_cap = 0;
        bool saw_bypass = false;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        R17AlwaysIdleHud hud;
        ScriptFrameSource frames{[&](int) {
            const int f = frames_cap++;
            clock.sleep_s(0.15);
            return make_720_frame(side, /*sprint_lit=*/true, mapper, (f < 2) ? 0 : 3, f);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("启动斜前绕码头状态机") != std::string_view::npos) saw_bypass = true;
        };
        ctx.is_stopping = [&]() { return saw_bypass || frames_cap >= 12; };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.continuous_sprint = true;
        cfg.sprint_mode = petit::PatrolSprintMode::Smart;
        cfg.patrol_minutes = 2.0;
        (void)petit::run_coastal_fishing(ctx, cfg);

        EXPECT_FALSE(saw_bypass);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 26. R18：无深海锚点时的晴天宽海葵浅滩（含阳光泛黄海藻斑块 H∈[34,39]）延迟草地早退 + 全量真实内陆反例零误豁免（L/R 对称）。
PETIT_TEST(R18AnemoneTidalFlatNoOceanEarlyReturnAndInlandNegativesLR) {
    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const fs::path preset_720 = res_dir / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::is_regular_file(preset_720));

    petit::CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto eval_comp_inland = [&](const petit::ImageView& img, const petit::CoastalSceneSegment& sc,
                                petit::OceanSide side) {
        petit::Image steer =
            (sc.ocean.ocean_ratio >= 0.025)
                ? petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(
                      petit::extend_ocean_with_surf(img, sc.ocean.mask_small.view(), sc.pier_mask_small.view()).view(),
                      &mapper)
                : petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(sc.ocean.mask_small.view(), &mapper);
        petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
        trk.reset(side);
        const auto dec = trk.step_from_scene(sc, steer.view(), {}, &mapper);
        return petit::should_trigger_completely_inland_uturn(
            dec.ocean_lost_reason == petit::coastal::CoastalOceanLostReason::InlandNoWater,
            sc.raw_deep_ocean_ratio, sc.ocean.ocean_ratio, dec.coast.horizon_ocean_ratio,
            sc.beach_sand_ratio, sc.inland_grass_ratio, sc.inland_snow_ratio,
            sc.on_tidal_flat, sc.tidal_ratio);
    };

    // (1) 合成正例（无深海蓝，仅贴边大片绿松石浅水 + 冷翡翠藻带 + 阳光亮翠绿/泛黄高光海葵浅滩，L/R 镜像对称）
    {
        petit::Image flat_l(1280, 720, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = flat_l.row(y);
            for (int x = 0; x < 1280; ++x) {
                std::uint8_t b = 74, g = 172, r = 84; // 阳光海藻浅滩主体（H≈55）
                if (x < 220) {
                    b = 165; g = 186; r = 46;         // 贴边绿松石浅水带（~17%，无深海蓝）
                } else if (x < 390) {
                    b = 112; g = 178; r = 62;         // 冷翡翠过渡带（~13%）
                }
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        // 点缀阳光泛黄高光斑块（H≈37..39，BGR=(125,193,172)）与粉橙海葵，模拟实机 t0653s
        for (int gy = 140; gy <= 620; gy += 80) {
            for (int gx = 440; gx <= 1160; gx += 110) {
                flat_l.fill_rect_bgr({gx, gy, 24, 20}, 125, 193, 172);
                flat_l.fill_rect_bgr({gx + 40, gy + 24, 16, 16}, 58, 134, 218);
            }
        }
        const petit::Image flat_r = r17_flip_h(flat_l.view());

        for (const bool mir : {false, true}) {
            const petit::Image& img = mir ? flat_r : flat_l;
            const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
            const auto sc = petit::segment_coastal_scene(img.view(), nullptr, &mapper, false);
            EXPECT_TRUE(sc.raw_deep_ocean_ratio < 0.01);
            EXPECT_TRUE(sc.on_tidal_flat);
            EXPECT_TRUE(sc.tidal_ratio >= 0.30);
            EXPECT_TRUE(sc.inland_grass_ratio < 0.05);
            EXPECT_FALSE(eval_comp_inland(img.view(), sc, side));
        }
    }

    // (2) 合成反例 A：纯白天内陆草坪 + 小块非贴边青绿房屋屋顶（<8% 且无冷翠过渡），L/R 均 0 误豁免
    {
        petit::Image lawn_l(1280, 720, petit::PixelFormat::BGR24, 0);
        lawn_l.fill_bgr(46, 154, 62);
        lawn_l.fill_rect_bgr({460, 180, 180, 130}, 162, 184, 52); // 房屋青绿屋顶（居中不贴边）
        lawn_l.fill_rect_bgr({10, 260, 90, 120}, 162, 184, 52);   // 贴边极小青色装饰（<2%）
        const petit::Image lawn_r = r17_flip_h(lawn_l.view());

        for (const bool mir : {false, true}) {
            const petit::Image& img = mir ? lawn_r : lawn_l;
            const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
            const auto sc = petit::segment_coastal_scene(img.view(), nullptr, &mapper, false);
            EXPECT_FALSE(sc.on_tidal_flat);
            EXPECT_TRUE(sc.tidal_ratio < 0.01);
            EXPECT_TRUE(sc.inland_grass_ratio >= 0.45);
            EXPECT_TRUE(eval_comp_inland(img.view(), sc, side));
        }
    }

    // (3) 合成反例 B：无深海贴边青色条带 + 宽暖干沙滩隔离带 + 背后大片白天内陆草坪，暖干沙彻底阻断泛洪（含 6 步高光补齐）
    {
        petit::Image sand_sep_l(1280, 720, petit::PixelFormat::BGR24, 0);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = sand_sep_l.row(y);
            for (int x = 0; x < 1280; ++x) {
                std::uint8_t b = 46, g = 154, r = 62; // 干沙背后的真内陆草坪
                if (x < 180) {
                    b = 165; g = 186; r = 46;         // 贴边青蓝浅水
                } else if (x < 360) {
                    b = 148; g = 188; r = 216;        // 宽暖干沙滩隔离带
                }
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
        const petit::Image sand_sep_r = r17_flip_h(sand_sep_l.view());

        for (const bool mir : {false, true}) {
            const petit::Image& img = mir ? sand_sep_r : sand_sep_l;
            const auto sc = petit::segment_coastal_scene(img.view(), nullptr, &mapper, false);
            EXPECT_FALSE(sc.on_tidal_flat);
            EXPECT_TRUE(sc.tidal_ratio < 0.01);
            EXPECT_TRUE(sc.inland_grass_ratio >= 0.45);
        }
    }

    // (4) 合成反例 C：无深海夜间青绿星草内陆，前置星草守卫严格拦截（L/R 对称）
    {
        petit::Image star_l(1280, 720, petit::PixelFormat::BGR24, 0);
        star_l.fill_bgr(94, 92, 48); // 实测夜间青绿星草底色（H≈94, B=94, G=92, R=48）
        const int star_xs[] = {240, 420, 560, 720, 860, 1040};
        const int star_ys[] = {210, 320, 440, 530};
        for (int sy : star_ys) {
            for (int sx : star_xs) {
                star_l.fill_rect_bgr({sx - 18, sy - 14, 36, 28}, 42, 188, 225);
            }
        }
        const petit::Image star_r = r17_flip_h(star_l.view());

        for (const bool mir : {false, true}) {
            const petit::Image& img = mir ? star_r : star_l;
            const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
            const auto sc = petit::segment_coastal_scene(img.view(), nullptr, &mapper, false);
            EXPECT_FALSE(sc.on_tidal_flat);
            EXPECT_TRUE(sc.tidal_ratio < 0.01);
            EXPECT_TRUE(sc.inland_grass_ratio >= 0.30);
            EXPECT_TRUE(eval_comp_inland(img.view(), sc, side));
        }
    }

    // (5) 真实 coastal_seg.onnx 离线回放：R17 t0653s/t0270s 正例 + 全部历史内陆反例（L/R 原+镜双侧校验）
    const fs::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const fs::path art_root = res_dir.parent_path().parent_path() / "artifacts" / "Next-Live-20261213";
    const fs::path r17_t0653 = art_root / "stage-g-720p-r17" / "frames" / "stage-g-720p-r17_t0653s_masked.png";
    if (!fs::is_regular_file(seg_model) || !petit::OrtRuntime::instance().available() ||
        !fs::is_regular_file(r17_t0653)) {
        return;
    }

    petit::CoastalAiBundle ai;
    std::string err;
    EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
    EXPECT_TRUE(ai.segmenter.ready());

    auto load_720 = [](const fs::path& p, bool mir) {
        auto loaded = petit::load_png_file(p);
        EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
        petit::Image f720 =
            (loaded.value.width() == 1280 && loaded.value.height() == 720)
                ? std::move(loaded.value)
                : petit::resize(loaded.value.view(), 1280, 720, petit::InterpMode::Area);
        return mir ? r17_flip_h(f720.view()) : std::move(f720);
    };

    // 5a) 真实正例：R17 t0653s（及 t0270s）原图 + 镜像
    const std::vector<std::pair<fs::path, petit::OceanSide>> real_pos = {
        {r17_t0653, petit::OceanSide::Left},
        {art_root / "stage-g-720p-r17" / "frames" / "stage-g-720p-r17_t0270s_masked.png", petit::OceanSide::Right},
    };
    for (const auto& [path, base_side] : real_pos) {
        if (!fs::is_regular_file(path)) continue;
        for (const bool mir : {false, true}) {
            const petit::Image img = load_720(path, mir);
            const petit::OceanSide side =
                mir ? (base_side == petit::OceanSide::Left ? petit::OceanSide::Right : petit::OceanSide::Left)
                    : base_side;
            const auto sc = petit::segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
            EXPECT_TRUE(sc.used_coastal_seg_onnx);
            EXPECT_TRUE(sc.on_tidal_flat);
            EXPECT_TRUE(sc.tidal_ratio >= 0.30);
            EXPECT_TRUE(sc.inland_grass_ratio < 0.05);
            EXPECT_FALSE(eval_comp_inland(img.view(), sc, side));
        }
    }

    // 5b) 真实反例：全部历史内陆草坪/夜间星草/村庄/广场（原图 + 镜像）零误豁免
    struct RealNegCase {
        fs::path path;
        double min_grass;
        bool expect_comp_inland;
    };
    const std::vector<RealNegCase> real_negs = {
        {art_root / "stage-g-1080p-r1" / "frames" / "stage-g-1080p-r1_t0193s_masked.png", 0.18, true},
        {art_root / "stage-g-1080p-r1" / "frames" / "stage-g-1080p-r1_t0206s_masked.png", 0.50, true},
        {art_root / "stage-g-1080p-r1" / "frames" / "stage-g-1080p-r1_t0245s_masked.png", 0.60, true},
        {art_root / "stage-g-1080p-r1" / "frames" / "stage-g-1080p-r1_t0384s_masked.png", 0.40, true},
        {art_root / "stage-g-1080p-r2" / "03a-prerestart-first-frame-masked.png", 0.15, true},
        {art_root / "stage-g-720p" / "frames" / "stage-g-720p_t0288s_masked.png", 0.65, false},
        {art_root / "stage-g-720p" / "frames" / "stage-g-720p_t0342s_masked.png", 0.60, true},
        {art_root / "stage-g-720p-r16" / "03a-prerestart-first-frame-masked.png", 0.50, true},
    };
    for (const auto& nc : real_negs) {
        if (!fs::is_regular_file(nc.path)) continue;
        for (const bool mir : {false, true}) {
            const petit::Image img = load_720(nc.path, mir);
            const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
            const auto sc = petit::segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
            EXPECT_TRUE(sc.used_coastal_seg_onnx);
            EXPECT_FALSE(sc.on_tidal_flat);
            EXPECT_TRUE(sc.tidal_ratio < 0.01);
            EXPECT_TRUE(sc.inland_grass_ratio >= nc.min_grass);
            if (nc.expect_comp_inland) {
                EXPECT_TRUE(eval_comp_inland(img.view(), sc, side));
            }
        }
    }
}

// 27. R19-A：晴天暖棕 3D 巨石双重门控识别（真实 R18 t0192s 原+镜稳出 det=1，开阔干沙滩/木码头 0 误报 + 合成 L/R 对称）。
PETIT_TEST(R19WarmBrown3DBoulderRealOnnxAndNegativeSymmetry) {
    // (1) 纯合成 L/R 对称正反例：带暗灰岩缝种子与 3D 棱面的暖棕巨石必出 det=1；平坦高暖干沙滩必出 det=0 且 area=0
    {
        petit::Image rock_l(1280, 720, petit::PixelFormat::BGR24, 0);
        // 两侧为绿草崖与深海，无干沙滩绕行通道
        rock_l.fill_rect_bgr({0, 0, 640, 720}, 44, 152, 58);
        rock_l.fill_rect_bgr({640, 0, 640, 720}, 190, 130, 26);
        // 正前方巨石主体：暖棕受光面 (H≈20, S≈88, V≈165, R-B≈55) + 多重陡峭棱面与暗灰岩缝 (V≈85, R-B≈10)
        for (int y = 90; y < 370; ++y) {
            std::uint8_t* row = rock_l.row(y);
            for (int x = 380; x < 900; ++x) {
                const bool crevice = ((x + y) % 28 < 7) || (y >= 260 && y <= 315 && ((x / 16) % 2 == 0));
                if (crevice) {
                    row[x * 3 + 0] = 78;
                    row[x * 3 + 1] = 84;
                    row[x * 3 + 2] = 88;
                } else {
                    const int facet = (((x / 18) ^ (y / 14)) & 1) ? 22 : -18;
                    const int r = std::clamp(164 + facet, 100, 200);
                    const int g = std::clamp(146 + facet, 92, 184);
                    const int b = std::clamp(112 + facet, 72, 144);
                    row[x * 3 + 0] = static_cast<std::uint8_t>(b);
                    row[x * 3 + 1] = static_cast<std::uint8_t>(g);
                    row[x * 3 + 2] = static_cast<std::uint8_t>(r);
                }
            }
        }
        const petit::Image rock_r = r17_flip_h(rock_l.view());
        const petit::Image empty_mask(320, 180, 1, 0);
        for (const bool mir : {false, true}) {
            const auto b3d = petit::detect_close_3d_boulder_block(
                (mir ? rock_r : rock_l).view(), empty_mask.view(), empty_mask.view());
            EXPECT_TRUE(b3d.detected);
            EXPECT_TRUE(b3d.area_px_720 >= 60000);
            EXPECT_TRUE(b3d.center_rock >= 0.45);
        }

        // 反例：平坦暖干沙滩 + 明亮白浪浅灰边缘（无暗岩缝、低梯度）-> 严保 0 误报
        petit::Image sand_l(1280, 720, petit::PixelFormat::BGR24, 0);
        sand_l.fill_bgr(96, 152, 202); // 平坦晴天暖橙干沙滩（R-B=106）
        sand_l.fill_rect_bgr({700, 0, 580, 720}, 190, 130, 26);
        sand_l.fill_rect_bgr({675, 0, 35, 720}, 172, 178, 182); // 亮灰浪边（V=182）
        const petit::Image sand_r = r17_flip_h(sand_l.view());
        for (const bool mir : {false, true}) {
            const auto b3d = petit::detect_close_3d_boulder_block(
                (mir ? sand_r : sand_l).view(), empty_mask.view(), empty_mask.view());
            EXPECT_FALSE(b3d.detected);
            EXPECT_EQ(b3d.area_px_720, 0);
        }
    }

    // (2) 真实 coastal_seg.onnx 回放：R18 t0192s 端点 A 暖棕巨石（原+镜）+ 开阔沙滩/木码头反例
    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const fs::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const fs::path preset_720 = res_dir / "presets" / "default_anchors.json";
    const fs::path art_root = res_dir.parent_path().parent_path() / "artifacts" / "Next-Live-20261213";
    const fs::path t0192 = art_root / "stage-g-720p-r18" / "frames" / "stage-g-720p-r18_t0192s_masked.png";
    if (!fs::is_regular_file(seg_model) || !petit::OrtRuntime::instance().available() ||
        !fs::is_regular_file(t0192)) {
        return;
    }

    petit::CoastalAiBundle ai;
    std::string err;
    EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
    petit::CoordMapper mapper(1280, 720);
    EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

    auto run_b3d = [&](const fs::path& p, bool mir) {
        auto loaded = petit::load_png_file(p);
        EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
        const petit::Image img = mir ? r17_flip_h(loaded.value.view()) : std::move(loaded.value);
        const auto sc = petit::segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
        EXPECT_TRUE(sc.used_coastal_seg_onnx);
        petit::Image steer =
            (sc.ocean.ocean_ratio >= 0.025)
                ? petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(
                      petit::extend_ocean_with_surf(img.view(), sc.ocean.mask_small.view(),
                                                    sc.pier_mask_small.view()).view(),
                      &mapper)
                : petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(sc.ocean.mask_small.view(), &mapper);
        return petit::detect_close_3d_boulder_block(img.view(), steer.view(), sc.pier_mask_small.view());
    };

    // 正例：t0192s 原图与水平镜像双侧均稳定检出 det=1
    for (const bool mir : {false, true}) {
        const auto b3d = run_b3d(t0192, mir);
        EXPECT_TRUE(b3d.detected);
        EXPECT_TRUE(b3d.area_px_720 >= 80000);
        EXPECT_TRUE(b3d.center_rock >= 0.55);
        EXPECT_TRUE(b3d.v_span >= 40.0);
        EXPECT_TRUE(b3d.dark_share >= 0.15);
    }

    // 反例：开阔干沙滩白浪（r18 t0169s / t0204s）与木码头（r16 t0216s / t0666s）原+镜均 0 误报
    const std::vector<fs::path> negs = {
        art_root / "stage-g-720p-r18" / "frames" / "stage-g-720p-r18_t0169s_masked.png",
        art_root / "stage-g-720p-r18" / "frames" / "stage-g-720p-r18_t0204s_masked.png",
        art_root / "stage-g-720p-r16" / "frames" / "stage-g-720p-r16_t0216s_masked.png",
        art_root / "stage-g-720p-r16" / "frames" / "stage-g-720p-r16_t0666s_masked.png",
    };
    for (const auto& np : negs) {
        if (!fs::is_regular_file(np)) continue;
        for (const bool mir : {false, true}) {
            const auto b3d = run_b3d(np, mir);
            EXPECT_FALSE(b3d.detected);
            EXPECT_TRUE(b3d.area_px_720 < 22000);
        }
    }
}

// 28. R19-B：a4_hard_floor 5.2s + defer_sprint_confirm_or_bg 临崖禁放行 + place_history || 9.5s 淘汰防跨拍跳变 >10s。
PETIT_TEST(R19StallA4HardFloor52sAndPlaceHistoryWallPrune) {
    const fs::path preset_720 = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::is_regular_file(preset_720));

    struct Mark { int x, y, w, h; std::uint8_t b, g, r; };
    static constexpr Mark kMarks[] = {
        {640, 155, 38, 28, 76, 94, 118},  {725, 190, 50, 32, 62, 80, 104},
        {815, 150, 32, 40, 88, 106, 130}, {895, 198, 52, 28, 56, 74, 98},
        {665, 255, 44, 34, 70, 88, 112},  {760, 272, 30, 26, 94, 112, 136},
        {845, 248, 46, 36, 60, 78, 102},  {930, 260, 34, 42, 82, 100, 124},
        {635, 338, 50, 30, 66, 84, 108},  {730, 355, 38, 34, 90, 108, 132},
        {820, 335, 32, 42, 54, 72, 96},   {905, 348, 44, 28, 74, 92, 116},
        {675, 425, 40, 32, 80, 98, 122},  {780, 438, 52, 26, 64, 82, 106},
        {875, 422, 34, 36, 86, 104, 128}, {705, 495, 42, 28, 58, 76, 100},
    };

    auto make_landmark_shore = [&](petit::OceanSide side, const petit::CoordMapper& mapper, bool sprint_lit,
                                   bool with_landmarks, int f) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        const int shimmer = (f % 2 == 0) ? 10 : -10;
        const std::uint8_t surf = static_cast<std::uint8_t>((f % 2 == 0) ? 246 : 196);
        img.fill_bgr(static_cast<std::uint8_t>(164 + shimmer), static_cast<std::uint8_t>(184 + shimmer),
                     static_cast<std::uint8_t>(202 + shimmer));
        img.fill_rect_bgr({0, 0, 500, 720}, static_cast<std::uint8_t>((f % 2 == 0) ? 200 : 172),
                          static_cast<std::uint8_t>((f % 2 == 0) ? 130 : 100), 20);
        img.fill_rect_bgr({500, 0, 80, 720}, surf, surf, static_cast<std::uint8_t>(surf - 6));
        if (with_landmarks) {
            for (const auto& mk : kMarks) {
                img.fill_rect_bgr({mk.x, mk.y, mk.w, mk.h}, mk.b, mk.g, mk.r);
                img.fill_rect_bgr({mk.x + 6, mk.y + 5, mk.w / 3, mk.h / 3},
                                  static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                                  static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                                  static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
            }
        }
        if (side == petit::OceanSide::Right) {
            img = r17_flip_h(img.view());
        }
        r17_draw_sprint_button(img, mapper.point("sprint_button"), mapper.scale(), sprint_lit);
        return img;
    };

    auto parse_stall_sec = [](std::string_view l) -> double {
        const std::string_view key = "视觉地标持续未前进（";
        const auto pos = l.find(key);
        if (pos == std::string_view::npos) return -1.0;
        return std::atof(std::string(l.substr(pos + key.size())).c_str());
    };

    // 子测 1：黄圈疾跑常亮且无巨石压境时，在 5.0..5.5s 临崖窗内首次命中 place_stag 即禁放行（首拍脱困、0 重按、停滞时长 < 7.0s）
    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        FakeClock clock;
        petit::CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct Sim {
            int frames = 0;
            double walk_start_t = -1.0;
            bool saw_stall_trigger = false;
            bool saw_reseat = false;
            double escape_el = -1.0;
            double reported_stall_s = -1.0;
        } sim;

        struct StallTouch final : public petit::ITouchBackend {
            StallTouch(Sim& s, const FakeClock& c) : sim_(s), clk_(c) {}
            bool touch_down(int ct, int, int, int) override {
                if (ct == petit::VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                    sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            Sim& sim_;
            const FakeClock& clk_;
        } tb(sim, clock);

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        R17AlwaysIdleHud hud;
        ScriptFrameSource frames{[&](int) {
            const int f = sim.frames++;
            const double el = (sim.walk_start_t > 0.0) ? (clock.now_s() - sim.walk_start_t) : 0.0;
            // el < 1.5s 确保首样本入队 place_history；el∈[1.5, 6.4) 隐藏地标；el>=6.4s 恢复地标使首次命中时 wall≈5.1..5.5s
            const bool show_lm = (el < 1.5) || (el >= 6.4);
            return make_landmark_shore(side, mapper, /*sprint_lit=*/true, show_lm, f);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            if (l.find("视觉地标持续未前进") != std::string_view::npos) {
                sim.saw_stall_trigger = true;
                if (sim.escape_el < 0.0 && sim.walk_start_t > 0.0) {
                    sim.escape_el = clock.now_s() - sim.walk_start_t;
                }
                sim.reported_stall_s = std::max(sim.reported_stall_s, parse_stall_sec(l));
            }
            if (l.find("视觉地标检出原地零推进") != std::string_view::npos) {
                sim.saw_reseat = true;
            }
        };
        ctx.is_stopping = [&]() {
            return sim.saw_stall_trigger || sim.frames >= 240 ||
                   (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 12.0);
        };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.continuous_sprint = true;
        cfg.sprint_mode = petit::PatrolSprintMode::Always;
        cfg.patrol_minutes = 2.0;
        (void)petit::run_coastal_fishing(ctx, cfg);

        EXPECT_TRUE(sim.walk_start_t > 0.0);
        EXPECT_TRUE(sim.saw_stall_trigger);
        EXPECT_FALSE(sim.saw_reseat);
        // 临崖恢复地标（el=6.4s）后在 <0.5s 内首拍即脱困，绝不被 defer_sprint_confirm_or_bg 延误
        EXPECT_TRUE(sim.escape_el >= 6.3 && sim.escape_el < 7.2);
        EXPECT_TRUE(sim.reported_stall_s >= 4.2 && sim.reported_stall_s < 7.0);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 子测 2：超过 9.5s 墙钟陈旧样本彻底淘汰/跳过（绝不出现 R18 L138 跨拍匹配 wall=135ds / dt=108ds）
    {
        FakeClock clock;
        petit::CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        struct JumpSim {
            int frames = 0;
            double walk_start_t = -1.0;
            bool jumped_wall = false;
            double jump_done_t = -1.0;
            bool saw_zombie_match_after_jump = false;
            double max_reported_stall_s = 0.0;
        } sim;

        struct JumpTouch final : public petit::ITouchBackend {
            JumpTouch(JumpSim& s, const FakeClock& c) : sim_(s), clk_(c) {}
            bool touch_down(int ct, int, int, int) override {
                if (ct == petit::VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                    sim_.walk_start_t = clk_.now_s();
                }
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            JumpSim& sim_;
            const FakeClock& clk_;
        } tb(sim, clock);

        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        R17AlwaysIdleHud hud;
        ScriptFrameSource frames{[&](int) {
            const int f = sim.frames++;
            const double el = (sim.walk_start_t > 0.0) ? (clock.now_s() - sim.walk_start_t) : 0.0;
            if (!sim.jumped_wall && sim.walk_start_t > 0.0 && el >= 1.8) {
                // 在样本已入队后模拟长时间停顿/转镜导致墙钟跳增 10.5s（此时 walk_time 仅增 1.8s < 7.5s）
                clock.sleep_s(10.5);
                sim.jumped_wall = true;
                sim.jump_done_t = clock.now_s();
            }
            return make_landmark_shore(petit::OceanSide::Left, mapper, /*sprint_lit=*/true, true, f);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view l) {
            const double s = parse_stall_sec(l);
            if (s > 0.0) {
                sim.max_reported_stall_s = std::max(sim.max_reported_stall_s, s);
                if (sim.jumped_wall && (clock.now_s() - sim.jump_done_t) < 1.2) {
                    sim.saw_zombie_match_after_jump = true;
                }
            }
        };
        ctx.is_stopping = [&]() {
            return sim.frames >= 220 || (sim.jumped_wall && (clock.now_s() - sim.jump_done_t) >= 5.0);
        };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_only = true;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.continuous_sprint = true;
        cfg.sprint_mode = petit::PatrolSprintMode::Smart;
        cfg.patrol_minutes = 2.0;
        (void)petit::run_coastal_fishing(ctx, cfg);

        EXPECT_TRUE(sim.jumped_wall);
        EXPECT_FALSE(sim.saw_zombie_match_after_jump);
        EXPECT_TRUE(sim.max_reported_stall_s < 8.0);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 29. R19-C：海葵浅滩深水凹湾向内陆切弯（L/R 严格对称）+ 开阔浅滩轻绕预算放行 + 丢海第 3 拍前方高深水禁向海切。
PETIT_TEST(R19TidalFlatConcaveBayCarveAndNudgeBudgetLR) {
    // (1) select_inland_nudge_budget_for_terrain 白盒矩阵
    {
        // 开阔海葵浅滩即使 ocean_ratio<0.05 或 ahead_w<0.15 && dist>=95，首次卡滞放行 1 阶轻绕绕开凹湾
        const auto b_low_oc = petit::detail::select_inland_nudge_budget_for_terrain(
            true, 0, 0.03, 50.0, 0.0, 0.05, 110.0, /*on_tidal_flat=*/true, /*boulder=*/false, 0.02, 20.0);
        EXPECT_EQ(b_low_oc.max_stages, 1);

        const auto b_far_dist = petit::detail::select_inland_nudge_budget_for_terrain(
            true, 0, 0.25, 50.0, 0.0, 0.08, 120.0, /*on_tidal_flat=*/true, /*boulder=*/false, 0.05, 20.0);
        EXPECT_EQ(b_far_dist.max_stages, 1);

        // 真实端点巨石死角 / 草坪内陆 / 短时连卡 / 冷却未过：严格保持 max_stages=0 直接掉头
        const auto b_boulder = petit::detail::select_inland_nudge_budget_for_terrain(
            true, 0, 0.03, 50.0, 0.0, 0.05, 110.0, /*on_tidal_flat=*/true, /*boulder=*/true, 0.02, 20.0);
        EXPECT_EQ(b_boulder.max_stages, 0);

        const auto b_grass = petit::detail::select_inland_nudge_budget_for_terrain(
            true, 0, 0.03, 50.0, 0.0, 0.05, 110.0, /*on_tidal_flat=*/true, /*boulder=*/false, 0.22, 20.0);
        EXPECT_EQ(b_grass.max_stages, 0);

        const auto b_streak = petit::detail::select_inland_nudge_budget_for_terrain(
            true, 1, 0.25, 50.0, 0.0, 0.08, 120.0, /*on_tidal_flat=*/true, /*boulder=*/false, 0.02, 20.0);
        EXPECT_EQ(b_streak.max_stages, 0);

        const auto b_cd = petit::detail::select_inland_nudge_budget_for_terrain(
            true, 0, 0.03, 15.0, 0.0, 0.05, 110.0, /*on_tidal_flat=*/true, /*boulder=*/false, 0.02, 20.0);
        EXPECT_EQ(b_cd.max_stages, 0);

        // 非浅滩实心死角保持原有行为（max_stages=0）
        const auto b_non_tidal = petit::detail::select_inland_nudge_budget_for_terrain(
            true, 0, 0.25, 50.0, 0.0, 0.08, 120.0, /*on_tidal_flat=*/false, /*boulder=*/false, 0.02, 20.0);
        EXPECT_EQ(b_non_tidal.max_stages, 0);
    }

    // (2) compute_deep_bay_inland_carve_rad 严格 L/R 对称白盒检验
    {
        const double l_bay = petit::detail::compute_deep_bay_inland_carve_rad(petit::OceanSide::Left, 54.0, 0.45);
        const double r_bay = petit::detail::compute_deep_bay_inland_carve_rad(petit::OceanSide::Right, -54.0, 0.45);
        EXPECT_TRUE(l_bay >= 0.55 && l_bay <= 0.88);
        EXPECT_TRUE(std::abs(l_bay + r_bay) < 1e-9);

        // 前方深水 < 0.30、内陆弯折角 < 35°、或向海侧弯折 -> 0.0
        EXPECT_EQ(petit::detail::compute_deep_bay_inland_carve_rad(petit::OceanSide::Left, 54.0, 0.25), 0.0);
        EXPECT_EQ(petit::detail::compute_deep_bay_inland_carve_rad(petit::OceanSide::Left, 30.0, 0.50), 0.0);
        EXPECT_EQ(petit::detail::compute_deep_bay_inland_carve_rad(petit::OceanSide::Left, -60.0, 0.50), 0.0);
        EXPECT_EQ(petit::detail::compute_deep_bay_inland_carve_rad(petit::OceanSide::Right, 60.0, 0.50), 0.0);
    }

    // (3) 真实 coastal_seg.onnx 复验 R18 t0111s / t0122s（原+镜）均触发强向内陆切弯且 L/R 镜像对称
    const fs::path res_dir(PETIT_REPO_RESOURCE_DIR);
    const fs::path seg_model = res_dir / "model" / "coastal" / "coastal_seg.onnx";
    const fs::path preset_720 = res_dir / "presets" / "default_anchors.json";
    const fs::path art_root = res_dir.parent_path().parent_path() / "artifacts" / "Next-Live-20261213";
    const fs::path t0111 = art_root / "stage-g-720p-r18" / "frames" / "stage-g-720p-r18_t0111s_masked.png";
    const fs::path t0122 = art_root / "stage-g-720p-r18" / "frames" / "stage-g-720p-r18_t0122s_masked.png";
    if (fs::is_regular_file(seg_model) && petit::OrtRuntime::instance().available() &&
        fs::is_regular_file(t0111) && fs::is_regular_file(t0122)) {
        petit::CoastalAiBundle ai;
        std::string err;
        EXPECT_TRUE(ai.segmenter.load(seg_model, 2, &err));
        petit::CoordMapper mapper(1280, 720);
        EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

        for (const fs::path& fp : {t0111, t0122}) {
            auto loaded = petit::load_png_file(fp);
            EXPECT_TRUE(loaded.ok() && !loaded.value.empty());
            for (const bool mir : {false, true}) {
                const petit::Image img = mir ? r17_flip_h(loaded.value.view()) : loaded.value.clone();
                const petit::OceanSide side = mir ? petit::OceanSide::Right : petit::OceanSide::Left;
                const auto sc = petit::segment_coastal_scene(img.view(), &ai.segmenter, &mapper, true);
                EXPECT_TRUE(sc.used_coastal_seg_onnx);
                EXPECT_TRUE(sc.on_tidal_flat);
                EXPECT_TRUE(sc.inland_grass_ratio < 0.05);
                petit::Image steer = petit::coastal::CoastalContourTracker::apply_mobile_hud_mask(
                    petit::extend_ocean_with_surf(img.view(), sc.ocean.mask_small.view(),
                                                  sc.pier_mask_small.view()).view(),
                    &mapper);
                petit::coastal::CoastalContourTracker trk(petit::coastal::PatrolTrackerConfig::tight_shore());
                trk.reset(side);
                const auto dec = trk.step_from_scene(sc, steer.view(), {}, &mapper);
                const auto plan = petit::plan_coastal_contour_2d(steer.view(), side, sc.pier_mask_small.view(), 55.0);
                EXPECT_TRUE(plan.has_value());
                EXPECT_TRUE(dec.coast.ahead_corridor_water_ratio >= 0.35);
                const double carve = petit::detail::compute_deep_bay_inland_carve_rad(
                    side, plan->bearing_deg, dec.coast.ahead_corridor_water_ratio);
                if (!mir) {
                    EXPECT_TRUE(carve >= 0.70);
                } else {
                    EXPECT_TRUE(carve <= -0.70);
                }
            }
        }
    }
}

// 30. R20-A：脚底大位移斜行推进护栏（严格 L/R 对称）——急弯 dy=+50, dx=±156, dt=3.8s 不触发 place_stag，
//     而顶墙缓慢滑行 dy=-13, dx=±61, dt=6.0s 必触发 hard=1 脱困。
PETIT_TEST(R20ObliqueFootTravelProgressGuardLR) {
    // (1) 白盒矩阵与 L/R 镜像对称核验
    for (const double sign : {-1.0, 1.0}) {
        // RT-3 Leg 5 L339 实机斜行数据：dy=+50, dx=±156, dt=3.8s -> hypot=163.8 >= 90, speed=43.1 >= 30
        EXPECT_TRUE(petit::detail::is_oblique_foot_travel_progress(false, 14, sign * 156.0, 50.0, 3.8));
        // 临界边界通过：dy=20, dx=±88, dt=3.0s -> hypot=90.24 >= 90, speed=30.08 >= 30, inliers=12
        EXPECT_TRUE(petit::detail::is_oblique_foot_travel_progress(false, 12, sign * 88.0, 20.0, 3.0));
        // 真实顶墙滑行严禁豁免：dy=-13, dx=±61, dt=6.0s -> speed=10.4
        EXPECT_FALSE(petit::detail::is_oblique_foot_travel_progress(false, 18, sign * 61.0, -13.0, 6.0));
        // dy <= 16 严禁豁免
        EXPECT_FALSE(petit::detail::is_oblique_foot_travel_progress(false, 18, sign * 156.0, 16.0, 3.8));
        // 巨石阻挡严禁豁免
        EXPECT_FALSE(petit::detail::is_oblique_foot_travel_progress(true, 18, sign * 156.0, 50.0, 3.8));
        // 内点不足 (<12) / 位移不足 (<90) / 速度不足 (<30) 严禁豁免
        EXPECT_FALSE(petit::detail::is_oblique_foot_travel_progress(false, 11, sign * 156.0, 50.0, 3.8));
        EXPECT_FALSE(petit::detail::is_oblique_foot_travel_progress(false, 16, sign * 80.0, 25.0, 2.0));
        EXPECT_FALSE(petit::detail::is_oblique_foot_travel_progress(false, 16, sign * 100.0, 25.0, 4.0));
    }

    // (2) 实盘 run_coastal_fishing L/R 对称回放
    const fs::path preset_720 = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::is_regular_file(preset_720));

    // 预渲染明亮暖沙滩 4 倍频连续底纹（V∈[196,246], R-B=34>22, S∈[35,45]：零巨石/零码头/零海面/零平色 BRIEF 翻转）
    // + 离散小卵石地标（每块 <=400px 远低于 22k 巨石/3.5k 码头连通阈值，但提供强 Harris 角点与唯一局部邻域）。
    petit::Image base_land(1280, 720, petit::PixelFormat::BGR24, 0);
    auto hash_grid = [](int gx, int gy, int oct) noexcept -> double {
        std::uint64_t h = static_cast<std::uint64_t>(gx) * 0x9E3779B97F4A7C15ULL ^
                          static_cast<std::uint64_t>(gy) * 0xBF58476D1CE4E5B9ULL ^
                          static_cast<std::uint64_t>(oct) * 0x94D049BB133111EBULL;
        h ^= h >> 30;
        h *= 0xBF58476D1CE4E5B9ULL;
        h ^= h >> 27;
        h *= 0x94D049BB133111EBULL;
        h ^= h >> 31;
        return static_cast<double>(h & 0xFFFFu) / 65535.0;
    };
    auto sample_octave = [&](int x, int y, int step, int oct) noexcept -> double {
        const int gx = x / step;
        const int gy = y / step;
        const double fx = static_cast<double>(x - gx * step) / static_cast<double>(step);
        const double fy = static_cast<double>(y - gy * step) / static_cast<double>(step);
        const double v00 = hash_grid(gx, gy, oct);
        const double v10 = hash_grid(gx + 1, gy, oct);
        const double v01 = hash_grid(gx, gy + 1, oct);
        const double v11 = hash_grid(gx + 1, gy + 1, oct);
        return (v00 * (1.0 - fx) + v10 * fx) * (1.0 - fy) +
               (v01 * (1.0 - fx) + v11 * fx) * fy;
    };
    for (int y = 0; y < 720; ++y) {
        std::uint8_t* row = base_land.row(y);
        for (int x = 0; x < 1280; ++x) {
            const double n = 0.35 * sample_octave(x, y, 64, 1) +
                             0.30 * sample_octave(x, y, 32, 2) +
                             0.25 * sample_octave(x, y, 16, 3) +
                             0.10 * sample_octave(x, y, 8, 4);
            // 纯 4 倍频暖沙灰阶（bv∈[96,224], R-B=25>22 避开 neutral_rock，S<=53 避开木码头，raw_rock==0 避开暖棕巨石，
            // 同时保持 128 级完整连续对比度供 Harris+rBRIEF 在 L/R 双侧稳锁高内点）。
            const int bv = std::clamp(static_cast<int>(std::lround(96.0 + n * 128.0)), 96, 224);
            row[x * 3 + 0] = static_cast<std::uint8_t>(bv);
            row[x * 3 + 1] = static_cast<std::uint8_t>(bv + 13);
            row[x * 3 + 2] = static_cast<std::uint8_t>(bv + 25);
        }
    }

    auto make_transformed_shore = [&](petit::OceanSide side, const petit::CoordMapper& mapper,
                                      double dx_shift, double dy_shift, double rot_deg, int shimmer_val,
                                      int sea_end_px) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        const int shimmer = shimmer_val;
        const std::uint8_t sea_b = static_cast<std::uint8_t>((shimmer >= 0) ? 200 : 176);
        const std::uint8_t sea_g = static_cast<std::uint8_t>((shimmer >= 0) ? 128 : 104);

        const double rad = rot_deg * petit::VirtualJoystick::kPi / 180.0;
        const double cs = std::cos(rad);
        const double sn = std::sin(rad);
        constexpr double kPivotX = 640.0;
        constexpr double kPivotY = 420.0;
        const int sea_end = sea_end_px;
        const int surf_end = sea_end + 10;
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* dst = img.row(y);
            for (int x = 0; x < sea_end; ++x) {
                dst[x * 3 + 0] = sea_b;
                dst[x * 3 + 1] = sea_g;
                dst[x * 3 + 2] = 20;
            }
            for (int x = sea_end; x < surf_end; ++x) {
                dst[x * 3 + 0] = 232;
                dst[x * 3 + 1] = 232;
                dst[x * 3 + 2] = 226;
            }
            const double vy = static_cast<double>(y) - kPivotY - dy_shift;
            for (int x = surf_end; x < 1280; ++x) {
                const double vx = static_cast<double>(x) - kPivotX - dx_shift;
                const double sx_f = kPivotX + (vx * cs + vy * sn);
                const double sy_f = kPivotY + (-vx * sn + vy * cs);
                const int x0 = static_cast<int>(std::floor(sx_f));
                const int y0 = static_cast<int>(std::floor(sy_f));
                if (x0 >= 0 && x0 + 1 < 1280 && y0 >= 0 && y0 + 1 < 720) {
                    const double fx = sx_f - x0;
                    const double fy = sy_f - y0;
                    const std::uint8_t* r0 = base_land.row(y0);
                    const std::uint8_t* r1 = base_land.row(y0 + 1);
                    for (int c = 0; c < 3; ++c) {
                        const double v00 = r0[x0 * 3 + c];
                        const double v10 = r0[(x0 + 1) * 3 + c];
                        const double v01 = r1[x0 * 3 + c];
                        const double v11 = r1[(x0 + 1) * 3 + c];
                        const double interp = (v00 * (1.0 - fx) + v10 * fx) * (1.0 - fy) +
                                              (v01 * (1.0 - fx) + v11 * fx) * fy;
                        dst[x * 3 + c] = static_cast<std::uint8_t>(
                            std::clamp(static_cast<int>(std::lround(interp)) + shimmer, 0, 255));
                    }
                } else {
                    dst[x * 3 + 0] = static_cast<std::uint8_t>(164 + shimmer);
                    dst[x * 3 + 1] = static_cast<std::uint8_t>(184 + shimmer);
                    dst[x * 3 + 2] = static_cast<std::uint8_t>(202 + shimmer);
                }
            }
        }
        if (side == petit::OceanSide::Right) {
            img = r17_flip_h(img.view());
        }
        r17_draw_sprint_button(img, mapper.point("sprint_button"), mapper.scale(), false);
        return img;
    };

    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        // (2a) 急弯高速斜行：3.8s 累积 dx=+156(L)/-156(R), dy=+50, angle=+16°/-16° -> curved 被反向抵消 (<=14px/s)，
        //      但脚底总位移 163.8px (43.1px/s) 由 R20-A 护栏放行，0 次 reseat / 0 次 stall / 0 次掉头。
        {
            FakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            // 先直接核验 0s 与 3.8s 合成帧经真实 ORB 匹配确呈“curved 弧线抵消 (<=14px/s) + 脚底高速斜移 (>=30px/s)”
            // 手机端左上 HUD 与左下摇杆固定在左侧、动作键在右下，故左海取 430px、右海取 335px 使双侧有效海面均 >=16% 且留足 156px 斜移窗口。
            const int oblique_sea_w = (side == petit::OceanSide::Left) ? 430 : 250;
            {
                const petit::Image f0 = make_transformed_shore(side, mapper, 0.0, 0.0, 0.0, 6, oblique_sea_w);
                const petit::Image f1 = make_transformed_shore(side, mapper, 156.0, 50.0, 14.0, -6, oblique_sea_w);
                const auto sc0 = petit::segment_coastal_scene(f0.view(), nullptr, &mapper, false);
                const auto sc1 = petit::segment_coastal_scene(f1.view(), nullptr, &mapper, false);
                const auto feat0 = petit::extract_shore_features(f0.view(), sc0.ocean.mask_small.view());
                const auto feat1 = petit::extract_shore_features(f1.view(), sc1.ocean.mask_small.view());
                const auto sm = petit::match_shore_progress(feat0, feat1);
                EXPECT_TRUE(sm.matched);
                EXPECT_TRUE(sm.inliers >= 12);
                const double curved_rate =
                    petit::curved_forward_progress_px(sm.dx_1280, sm.dy_1280, sm.angle_deg) / 3.8;
                EXPECT_TRUE(curved_rate <= 14.0);
                EXPECT_TRUE(petit::detail::is_oblique_foot_travel_progress(
                    false, sm.inliers, sm.dx_1280, sm.dy_1280, 3.8));
            }

            struct ObliqueSim {
                int frames = 0;
                double walk_start_t = -1.0;
                bool saw_reseat = false;
                bool saw_stall = false;
                bool saw_turn_or_bypass = false;
            } sim;

            struct Touch final : public petit::ITouchBackend {
                Touch(ObliqueSim& s, const FakeClock& c) : sim_(s), clk_(c) {}
                bool touch_down(int ct, int, int, int) override {
                    if (ct == petit::VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                        sim_.walk_start_t = clk_.now_s();
                    }
                    return true;
                }
                bool touch_move(int, int, int, int) override { return true; }
                bool touch_up(int) override { return true; }
                bool click(int, int, int, int) override { return true; }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                ObliqueSim& sim_;
                const FakeClock& clk_;
            } tb(sim, clock);

            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            R17AlwaysIdleHud hud;
            ScriptFrameSource frames{[&](int) {
                ++sim.frames;
                const double el = (sim.walk_start_t > 0.0) ? std::max(0.0, clock.now_s() - sim.walk_start_t) : 0.0;
                // 按 3.8s -> dx=+156, dy=+50, rot=+14° 的恒定角/线速度连续推进（右海侧经水平镜像自动变为 -156/-14°）
                const double t_clamped = std::min(el, 4.4);
                const double dx_s = (156.0 / 3.8) * t_clamped;
                const double dy_s = (50.0 / 3.8) * t_clamped;
                const double rot_s = (14.0 / 3.8) * t_clamped;
                const int bucket = static_cast<int>(std::floor(el / 0.36));
                const int shim = (bucket % 2 == 0) ? 9 : -9;
                return make_transformed_shore(side, mapper, dx_s, dy_s, rot_s, shim, oblique_sea_w);
            }};

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视觉地标检出原地零推进") != std::string_view::npos) sim.saw_reseat = true;
                if (l.find("视觉地标持续未前进") != std::string_view::npos) sim.saw_stall = true;
                if (l.find("阶梯绕障受阻") != std::string_view::npos ||
                    l.find("当前卡死不满足内陆轻绕预算") != std::string_view::npos ||
                    l.find("海岸掉头完成") != std::string_view::npos) {
                    sim.saw_turn_or_bypass = true;
                }
            };
            ctx.is_stopping = [&]() {
                return sim.frames >= 160 || (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 4.2);
            };

            petit::PatrolFishingConfig cfg{};
            cfg.patrol_only = true;
            cfg.use_map = false;
            cfg.use_onnx = false;
            cfg.auto_eat = false;
            cfg.auto_claim_footprints = false;
            cfg.continuous_sprint = false;
            cfg.patrol_minutes = 2.0;
            (void)petit::run_coastal_fishing(ctx, cfg);

            EXPECT_TRUE(sim.walk_start_t > 0.0);
            EXPECT_FALSE(sim.saw_reseat);
            EXPECT_FALSE(sim.saw_stall);
            EXPECT_FALSE(sim.saw_turn_or_bypass);
            EXPECT_EQ(guard.active_count(), 0);
        }

        // (2b) 真实顶墙缓慢滑行：6.0s 仅 dx=±61, dy=-13 (speed=10.4px/s)，R20-A 严禁豁免，必触发 hard=1 脱困。
        {
            FakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            // 岸线距角色 ~180px（低于原地向海转镜阈值），双侧均保持直行巡海并留足 61px 滑行 ORB 匹配窗口。
            constexpr int slide_sea_w = 450;
            {
                const petit::Image f0 = make_transformed_shore(side, mapper, 0.0, 0.0, 0.0, 6, slide_sea_w);
                const petit::Image f1 = make_transformed_shore(side, mapper, -61.0, -13.0, 0.0, -6, slide_sea_w);
                const auto sc0 = petit::segment_coastal_scene(f0.view(), nullptr, &mapper, false);
                const auto sc1 = petit::segment_coastal_scene(f1.view(), nullptr, &mapper, false);
                const auto feat0 = petit::extract_shore_features(f0.view(), sc0.ocean.mask_small.view());
                const auto feat1 = petit::extract_shore_features(f1.view(), sc1.ocean.mask_small.view());
                const auto sm = petit::match_shore_progress(feat0, feat1);
                EXPECT_TRUE(sm.matched);
                EXPECT_FALSE(petit::detail::is_oblique_foot_travel_progress(
                    false, sm.inliers, sm.dx_1280, sm.dy_1280, 6.0));
            }

            struct SlideSim {
                int frames = 0;
                double walk_start_t = -1.0;
                bool saw_reseat = false;
                bool saw_stall = false;
                double first_hit_el = -1.0;
            } sim;

            struct Touch final : public petit::ITouchBackend {
                Touch(SlideSim& s, const FakeClock& c) : sim_(s), clk_(c) {}
                bool touch_down(int ct, int, int, int) override {
                    if (ct == petit::VirtualJoystick::kMoveContact && sim_.walk_start_t < 0.0) {
                        sim_.walk_start_t = clk_.now_s();
                    }
                    return true;
                }
                bool touch_move(int, int, int, int) override { return true; }
                bool touch_up(int) override { return true; }
                bool click(int, int, int, int) override { return true; }
                bool swipe(int, int, int, int, int, int, int) override { return true; }
                SlideSim& sim_;
                const FakeClock& clk_;
            } tb(sim, clock);

            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            R17AlwaysIdleHud hud;
            ScriptFrameSource frames{[&](int) {
                ++sim.frames;
                const double el = (sim.walk_start_t > 0.0) ? std::max(0.0, clock.now_s() - sim.walk_start_t) : 0.0;
                const double t_clamped = std::min(el, 6.5);
                const double dx_s = -(61.0 / 6.0) * t_clamped;
                const double dy_s = (-13.0 / 6.0) * t_clamped;
                const int bucket = static_cast<int>(std::floor(el / 0.36));
                const int shim = (bucket % 2 == 0) ? 9 : -9;
                return make_transformed_shore(side, mapper, dx_s, dy_s, 0.0, shim, slide_sea_w);
            }};

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视觉地标检出原地零推进") != std::string_view::npos) {
                    sim.saw_reseat = true;
                    if (sim.first_hit_el < 0.0 && sim.walk_start_t > 0.0) {
                        sim.first_hit_el = clock.now_s() - sim.walk_start_t;
                    }
                }
                if (l.find("视觉地标持续未前进") != std::string_view::npos) {
                    sim.saw_stall = true;
                    if (sim.first_hit_el < 0.0 && sim.walk_start_t > 0.0) {
                        sim.first_hit_el = clock.now_s() - sim.walk_start_t;
                    }
                }
            };
            ctx.is_stopping = [&]() {
                return sim.saw_stall || sim.frames >= 260 ||
                       (sim.walk_start_t > 0.0 && (clock.now_s() - sim.walk_start_t) >= 8.5);
            };

            petit::PatrolFishingConfig cfg{};
            cfg.patrol_only = true;
            cfg.use_map = false;
            cfg.use_onnx = false;
            cfg.auto_eat = false;
            cfg.auto_claim_footprints = false;
            cfg.continuous_sprint = false;
            cfg.patrol_minutes = 2.0;
            (void)petit::run_coastal_fishing(ctx, cfg);

            EXPECT_TRUE(sim.walk_start_t > 0.0);
            EXPECT_TRUE(sim.saw_reseat || sim.saw_stall);
            EXPECT_TRUE(sim.first_hit_el > 0.0 && sim.first_hit_el < 8.5);
            EXPECT_EQ(guard.active_count(), 0);
        }
    }
}

// 31. R20-B：低纹理平滑浅滩 post_reseat 连续光流豁免（L/R 对称）——连续光流推进不被 4.0s ORB 盲熔断误杀，
//     而浅滩真静止/非浅滩/巨石/空圈场景严格保留 4.0s 硬底线（<4.5s 必脱困）。
PETIT_TEST(R20TidalFlatPostReseatOpticalFlowExemptionLR) {
    // (1) 白盒门禁矩阵核验
    EXPECT_TRUE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        /*on_tidal_flat=*/true, /*tidal_ratio=*/0.61, /*boulder=*/false, /*place_warned=*/false,
        /*joy_vis_idle=*/false, /*land_stationary=*/false, /*count=*/2, /*last_fwd=*/22.0, /*reseat_t=*/20.0));
    // 逐项破坏任一前提 -> 严禁清除
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        false, 0.61, false, false, false, false, 2, 22.0, 20.0));
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        true, 0.34, false, false, false, false, 2, 22.0, 20.0));
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        true, 0.61, true, false, false, false, 2, 22.0, 20.0));
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        true, 0.61, false, true, false, false, 2, 22.0, 20.0));
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        true, 0.61, false, false, true, false, 2, 22.0, 20.0));
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        true, 0.61, false, false, false, true, 2, 22.0, 20.0));
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        true, 0.61, false, false, false, false, 1, 22.0, 20.0));
    EXPECT_FALSE(petit::detail::should_clear_post_reseat_on_tidal_flow(
        true, 0.61, false, false, false, false, 2, 20.0, 20.0));

    // (2) 实盘 run_coastal_fishing L/R 对称回放：先静态地标触发重按，随后切入低纹理亮绿浅滩
    const fs::path preset_720 = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::is_regular_file(preset_720));

    struct Mark { int x, y, w, h; std::uint8_t b, g, r; };
    static constexpr Mark kStaticMarks[] = {
        {640, 155, 38, 28, 76, 94, 118},  {725, 190, 50, 32, 62, 80, 104},
        {815, 150, 32, 40, 88, 106, 130}, {895, 198, 52, 28, 56, 74, 98},
        {665, 255, 44, 34, 70, 88, 112},  {760, 272, 30, 26, 94, 112, 136},
        {845, 248, 46, 36, 60, 78, 102},  {930, 260, 34, 42, 82, 100, 124},
        {635, 338, 50, 30, 66, 84, 108},  {730, 355, 38, 34, 90, 108, 132},
        {820, 335, 32, 42, 54, 72, 96},   {905, 348, 44, 28, 74, 92, 116},
        {675, 425, 40, 32, 80, 98, 122},  {780, 438, 52, 26, 64, 82, 106},
    };

    auto make_static_landmark_frame = [&](petit::OceanSide side, const petit::CoordMapper& mapper, int f) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        const int shimmer = (f % 2 == 0) ? 10 : -10;
        img.fill_bgr(static_cast<std::uint8_t>(164 + shimmer), static_cast<std::uint8_t>(184 + shimmer),
                     static_cast<std::uint8_t>(202 + shimmer));
        img.fill_rect_bgr({0, 0, 500, 720}, static_cast<std::uint8_t>((f % 2 == 0) ? 200 : 172),
                          static_cast<std::uint8_t>((f % 2 == 0) ? 130 : 100), 20);
        img.fill_rect_bgr({500, 0, 70, 720}, 230, 230, 224);
        for (const auto& mk : kStaticMarks) {
            img.fill_rect_bgr({mk.x, mk.y, mk.w, mk.h}, mk.b, mk.g, mk.r);
            img.fill_rect_bgr({mk.x + 6, mk.y + 5, mk.w / 3, mk.h / 3},
                              static_cast<std::uint8_t>(std::min(255, mk.b + 48)),
                              static_cast<std::uint8_t>(std::min(255, mk.g + 48)),
                              static_cast<std::uint8_t>(std::min(255, mk.r + 48)));
        }
        if (side == petit::OceanSide::Right) img = r17_flip_h(img.view());
        r17_draw_sprint_button(img, mapper.point("sprint_button"), mapper.scale(), false);
        return img;
    };

    // 低纹理亮绿海葵浅滩（全屏平滑绿松石浅水，无尖锐 ORB 角点）；scrolling==true 时沿纵向下滚柔和水平波纹。
    auto make_smooth_tidal_frame = [&](petit::OceanSide side, const petit::CoordMapper& mapper,
                                       double phase_y, bool scrolling, int f) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        const std::uint8_t sea_b = static_cast<std::uint8_t>((f % 2 == 0) ? 200 : 182);
        const std::uint8_t sea_g = static_cast<std::uint8_t>((f % 2 == 0) ? 126 : 112);
        for (int y = 0; y < 720; ++y) {
            std::uint8_t* row = img.row(y);
            // 左段 x < 340 为连通深海，右段 x >= 340 为平滑亮翠绿浅滩 (on_tidal_flat=true, tidal_ratio>=0.55)
            const double wave = scrolling
                                    ? std::sin((static_cast<double>(y) - phase_y) * (2.0 * petit::VirtualJoystick::kPi / 84.0)) * 22.0
                                    : 0.0;
            const std::uint8_t tb = static_cast<std::uint8_t>(std::clamp(145.0 + wave * 0.7, 115.0, 175.0));
            const std::uint8_t tg = static_cast<std::uint8_t>(std::clamp(178.0 + wave, 145.0, 215.0));
            const std::uint8_t tr = static_cast<std::uint8_t>(std::clamp(44.0 + wave * 0.3, 28.0, 62.0));
            for (int x = 0; x < 340; ++x) {
                row[x * 3 + 0] = sea_b;
                row[x * 3 + 1] = sea_g;
                row[x * 3 + 2] = 20;
            }
            for (int x = 340; x < 1280; ++x) {
                row[x * 3 + 0] = tb;
                row[x * 3 + 1] = tg;
                row[x * 3 + 2] = tr;
            }
        }
        if (side == petit::OceanSide::Right) img = r17_flip_h(img.view());
        r17_draw_sprint_button(img, mapper.point("sprint_button"), mapper.scale(), false);
        return img;
    };

    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        // (2a) 重按后平滑浅滩持续光流前向推进：跨过 4.0s 窗口不被 post_reseat 盲熔断误杀
        {
            FakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            // 预验证平滑浅滩帧确实满足 on_tidal_flat && tidal_ratio>=0.35 且无 ORB 匹配（证明仅靠 R20-B 光流豁免免于 4.0s 盲熔断）
            {
                const petit::Image tf0 = make_smooth_tidal_frame(side, mapper, 0.0, true, 0);
                const petit::Image tf1 = make_smooth_tidal_frame(side, mapper, 90.0, true, 1);
                const auto sc0 = petit::segment_coastal_scene(tf0.view(), nullptr, &mapper, false);
                const auto sc1 = petit::segment_coastal_scene(tf1.view(), nullptr, &mapper, false);
                EXPECT_TRUE(sc0.on_tidal_flat && sc0.tidal_ratio >= 0.35);
                const auto feat0 = petit::extract_shore_features(tf0.view(), sc0.ocean.mask_small.view());
                const auto feat1 = petit::extract_shore_features(tf1.view(), sc1.ocean.mask_small.view());
                const auto sm = petit::match_shore_progress(feat0, feat1);
                EXPECT_FALSE(sm.matched);
            }

            struct FlowSim {
                int frames = 0;
                double reseat_t = -1.0;
                bool saw_post_reseat_trip = false;
                bool saw_turnaround_or_bypass = false;
            } sim;

            MockTouch tb;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            R17AlwaysIdleHud hud;
            ScriptFrameSource frames{[&](int) {
                const int f = sim.frames++;
                if (sim.reseat_t < 0.0) {
                    return make_static_landmark_frame(side, mapper, f);
                }
                const double post_el = std::max(0.0, clock.now_s() - sim.reseat_t);
                return make_smooth_tidal_frame(side, mapper, post_el * 36.0, /*scrolling=*/true, f);
            }};

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视觉地标检出原地零推进") != std::string_view::npos && sim.reseat_t < 0.0) {
                    sim.reseat_t = clock.now_s();
                }
                if (l.find("仍无视觉地标真实前向推进") != std::string_view::npos) {
                    sim.saw_post_reseat_trip = true;
                }
                if (l.find("阶梯绕障受阻") != std::string_view::npos ||
                    l.find("当前卡死不满足内陆轻绕预算") != std::string_view::npos ||
                    l.find("阶梯内陆绕障成功") != std::string_view::npos) {
                    sim.saw_turnaround_or_bypass = true;
                }
            };
            ctx.is_stopping = [&]() {
                return sim.frames >= 260 ||
                       (sim.reseat_t > 0.0 && (clock.now_s() - sim.reseat_t) >= 5.2);
            };

            petit::PatrolFishingConfig cfg{};
            cfg.patrol_only = true;
            cfg.use_map = false;
            cfg.use_onnx = false;
            cfg.auto_eat = false;
            cfg.auto_claim_footprints = false;
            cfg.continuous_sprint = false;
            cfg.patrol_minutes = 2.0;
            (void)petit::run_coastal_fishing(ctx, cfg);

            EXPECT_TRUE(sim.reseat_t > 0.0);
            EXPECT_TRUE((clock.now_s() - sim.reseat_t) >= 5.0);
            EXPECT_FALSE(sim.saw_post_reseat_trip);
            EXPECT_FALSE(sim.saw_turnaround_or_bypass);
            EXPECT_EQ(guard.active_count(), 0);
        }

        // (2b) 重按后同一低纹理浅滩真静止（仅海面与浅滩原地波光微闪，sdy==0 零推进）：
        //      必须严格触发 4.0s post_reseat 硬熔断并在 <4.5s 内脱困，零放松。
        {
            FakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct StillSim {
                int frames = 0;
                double reseat_t = -1.0;
                double escape_after_reseat = -1.0;
                double reported_post_reseat_s = -1.0;
                bool saw_post_reseat_trip = false;
            } sim;

            MockTouch tb;
            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            R17AlwaysIdleHud hud;
            ScriptFrameSource frames{[&](int) {
                const int f = sim.frames++;
                if (sim.reseat_t < 0.0) {
                    return make_static_landmark_frame(side, mapper, f);
                }
                // 静止低纹理浅滩：仅随时间窗交替原地波光微闪 (sdy==0, land_mad>4, mot>4，避免被 land_stationary 提前切走)，
                // 专测 post_reseat 4.0s 墙钟硬熔断绝不被原地浅滩反光豁免。
                petit::Image img = make_smooth_tidal_frame(side, mapper, 0.0, /*scrolling=*/false, f);
                const double post_el = std::max(0.0, clock.now_s() - sim.reseat_t);
                const int bucket = static_cast<int>(std::floor(post_el / 0.36));
                const int flicker = (bucket % 2 == 0) ? 9 : -9;
                for (int y = 0; y < 720; ++y) {
                    std::uint8_t* row = img.row(y);
                    for (int x = 0; x < 1280; ++x) {
                        row[x * 3 + 0] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(row[x * 3 + 0]) + flicker, 0, 255));
                        row[x * 3 + 1] = static_cast<std::uint8_t>(std::clamp(static_cast<int>(row[x * 3 + 1]) + flicker, 0, 255));
                    }
                }
                return img;
            }};

            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.hud_probe = &hud;
            ctx.log = [&](std::string_view l) {
                if (l.find("视觉地标检出原地零推进") != std::string_view::npos && sim.reseat_t < 0.0) {
                    sim.reseat_t = clock.now_s();
                }
                if (sim.reseat_t > 0.0 && l.find("仍无视觉地标真实前向推进") != std::string_view::npos) {
                    sim.saw_post_reseat_trip = true;
                    const std::string_view key = "重按后墙钟 ";
                    const auto pos = l.find(key);
                    if (pos != std::string_view::npos) {
                        sim.reported_post_reseat_s = std::atof(std::string(l.substr(pos + key.size())).c_str());
                    }
                    if (sim.escape_after_reseat < 0.0) {
                        sim.escape_after_reseat = clock.now_s() - sim.reseat_t;
                    }
                }
                if (sim.reseat_t > 0.0 && sim.escape_after_reseat < 0.0 &&
                    (l.find("阶梯绕障受阻") != std::string_view::npos ||
                     l.find("当前卡死不满足内陆轻绕预算") != std::string_view::npos ||
                     l.find("阶梯内陆绕障成功") != std::string_view::npos ||
                     l.find("海岸掉头完成") != std::string_view::npos ||
                     l.find("仍无有效前向推进") != std::string_view::npos ||
                     l.find("视觉地标持续未前进") != std::string_view::npos)) {
                    sim.escape_after_reseat = clock.now_s() - sim.reseat_t;
                }
            };
            ctx.is_stopping = [&]() {
                return sim.escape_after_reseat >= 0.0 || sim.frames >= 320 ||
                       (sim.reseat_t > 0.0 && (clock.now_s() - sim.reseat_t) >= 7.0);
            };

            petit::PatrolFishingConfig cfg{};
            cfg.patrol_only = true;
            cfg.use_map = false;
            cfg.use_onnx = false;
            cfg.auto_eat = false;
            cfg.auto_claim_footprints = false;
            cfg.continuous_sprint = false;
            cfg.patrol_minutes = 2.0;
            (void)petit::run_coastal_fishing(ctx, cfg);

            EXPECT_TRUE(sim.reseat_t > 0.0);
            EXPECT_TRUE(sim.saw_post_reseat_trip);
            EXPECT_TRUE(sim.reported_post_reseat_s >= 4.0 && sim.reported_post_reseat_s < 4.5);
            EXPECT_TRUE(sim.escape_after_reseat >= 3.9 && sim.escape_after_reseat < 4.9);
            EXPECT_EQ(guard.active_count(), 0);
        }
    }
}

// 32. R20-C：非码头浅滩轻绕前走遇 GuardWalkStatus::Ocean 直接保留内陆偏转角返回成功 1（L/R 对称），
//     而 avoid_pier == true 木码头绕桥路径 100% 保持严审返回 0。
PETIT_TEST(R20TidalBypassOceanTurnAcceptAndPierStrictLR) {
    // (1) 白盒判定与 L/R 对称核验
    {
        petit::CoastalSceneSegment sc{};
        sc.on_tidal_flat = true;
        sc.ocean.ocean_ratio = 0.22;
        petit::Close3DBoulderHit clear_b3d{};
        clear_b3d.left_walkable = 0.60;
        clear_b3d.right_walkable = 0.60;

        for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
            EXPECT_TRUE(petit::detail::should_accept_tidal_bypass_ocean_turn(false, sc, clear_b3d, side));
            // avoid_pier == true 严禁走 R20-C
            EXPECT_FALSE(petit::detail::should_accept_tidal_bypass_ocean_turn(true, sc, clear_b3d, side));

            // 非浅滩或低海面占比严禁接受
            petit::CoastalSceneSegment non_tidal = sc;
            non_tidal.on_tidal_flat = false;
            EXPECT_FALSE(petit::detail::should_accept_tidal_bypass_ocean_turn(false, non_tidal, clear_b3d, side));
            petit::CoastalSceneSegment low_oc = sc;
            low_oc.ocean.ocean_ratio = 0.09;
            EXPECT_FALSE(petit::detail::should_accept_tidal_bypass_ocean_turn(false, low_oc, clear_b3d, side));

            // 巨石死角（detected / 内陆侧封堵 / 双侧高对比封堵）严禁接受
            petit::Close3DBoulderHit det_b = clear_b3d;
            det_b.detected = true;
            EXPECT_FALSE(petit::detail::should_accept_tidal_bypass_ocean_turn(false, sc, det_b, side));

            petit::Close3DBoulderHit inland_blocked = clear_b3d;
            inland_blocked.area_px_720 = 24000;
            inland_blocked.center_rock = 0.25;
            if (side == petit::OceanSide::Left) inland_blocked.right_walkable = 0.10;
            else inland_blocked.left_walkable = 0.10;
            EXPECT_FALSE(petit::detail::should_accept_tidal_bypass_ocean_turn(false, sc, inland_blocked, side));

            petit::Close3DBoulderHit both_blocked = clear_b3d;
            both_blocked.area_px_720 = 30000;
            both_blocked.left_walkable = 0.10;
            both_blocked.right_walkable = 0.10;
            both_blocked.v_span = 40.0;
            EXPECT_FALSE(petit::detail::should_accept_tidal_bypass_ocean_turn(false, sc, both_blocked, side));
        }
    }

    // (2) 实盘 try_inland_bypass_with_recovery 双侧回归：前走腿命中 GuardWalkStatus::Ocean
    const fs::path preset_720 = fs::path(PETIT_REPO_RESOURCE_DIR) / "presets" / "default_anchors.json";
    EXPECT_TRUE(fs::is_regular_file(preset_720));

    auto make_tidal_bay_frame = [&](petit::OceanSide side, bool front_ocean_bay, int f) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24, 0);
        const int delta = (f % 2 == 0) ? 10 : -10;
        const std::uint8_t tb = static_cast<std::uint8_t>(145 + delta);
        const std::uint8_t tg = static_cast<std::uint8_t>(178 + delta);
        const std::uint8_t tr = 44;
        // 整屏铺开阔亮翠绿海葵浅滩（保证 on_tidal_flat=true && tidal_ratio>=0.40）
        img.fill_bgr(tb, tg, tr);
        // 海侧深海带（保证 ocean_ratio >= 0.18）
        img.fill_rect_bgr({0, 0, 320, 720}, 200, 126, 20);
        if (front_ocean_bay) {
            // 前走腿阶段：正前方中上走廊出现深海凹湾（ahead_corridor_water_ratio >= 0.35 >= 0.22），
            // 触发 walk_coastal_guarded(..., stop_on_front_ocean=true) 返回 GuardWalkStatus::Ocean。
            img.fill_rect_bgr({0, 0, 920, 310}, 200, 126, 20);
        }
        if (side == petit::OceanSide::Right) {
            img = r17_flip_h(img.view());
        }
        return img;
    };

    for (const petit::OceanSide side : {petit::OceanSide::Left, petit::OceanSide::Right}) {
        for (const bool avoid_pier : {false, true}) {
            FakeClock clock;
            petit::CoordMapper mapper(1280, 720);
            EXPECT_TRUE(mapper.apply_profile_file(preset_720).ok());

            struct CamTouch final : public petit::ITouchBackend {
                int cam_drags = 0;
                double net_cam_dx = 0.0;
                bool cam_down = false;
                int cam_x0 = 0;
                int cam_x_last = 0;
                bool touch_down(int ct, int x, int, int) override {
                    if (ct == petit::VirtualJoystick::kCameraContact) {
                        cam_down = true;
                        cam_x0 = x;
                        cam_x_last = x;
                    }
                    return true;
                }
                bool touch_move(int ct, int x, int, int) override {
                    if (ct == petit::VirtualJoystick::kCameraContact && cam_down) {
                        cam_x_last = x;
                    }
                    return true;
                }
                bool touch_up(int ct) override {
                    if (ct == petit::VirtualJoystick::kCameraContact && cam_down) {
                        net_cam_dx += static_cast<double>(cam_x_last - cam_x0);
                        ++cam_drags;
                        cam_down = false;
                    }
                    return true;
                }
                bool click(int, int, int, int) override { return true; }
                bool swipe(int x1, int, int x2, int, int, int, int) override {
                    net_cam_dx += static_cast<double>(x2 - x1);
                    ++cam_drags;
                    return true;
                }
            } tb;

            int frame_idx = 0;
            ScriptFrameSource frames{[&](int) {
                const int f = frame_idx++;
                // 内陆相机偏转 (drag_camera ±55px) 完成后即进入前走腿，此时呈现正前方浅滩凹湾海面
                return make_tidal_bay_frame(side, /*front_ocean_bay=*/(tb.cam_drags >= 1), f);
            }};

            petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
            petit::TaskContext ctx{};
            ctx.frames = &frames;
            ctx.touch = &guard;
            ctx.clock = &clock;
            ctx.mapper = &mapper;
            ctx.is_stopping = [&]() { return frame_idx >= 120; };

            petit::VirtualJoystick stick(guard, mapper, clock);
            petit::nav::NavSession nav{};
            const int ret = petit::detail::run_inland_bypass_with_recovery_for_test(
                ctx, stick, nav, side, /*desired_offset_px=*/55.0, /*max_stages=*/1,
                /*min_ocean_ratio=*/0.04, /*seg_ai=*/nullptr, /*continuous_sprint_active=*/false,
                avoid_pier);

            EXPECT_TRUE(frame_idx < 120);

            if (!avoid_pier) {
                EXPECT_EQ(ret, 1);
                // 跳过 unwind_yaw，保留内陆偏转角 (+55px for Left / -55px for Right)
                EXPECT_EQ(tb.cam_drags, 1);
                if (side == petit::OceanSide::Left) {
                    EXPECT_TRUE(tb.net_cam_dx >= 45.0);
                } else {
                    EXPECT_TRUE(tb.net_cam_dx <= -45.0);
                }
            } else {
                // avoid_pier == true 严禁误走 R20-C，必须按原严审中止回正并返回 0
                EXPECT_EQ(ret, 0);
                EXPECT_TRUE(tb.cam_drags >= 2);
                EXPECT_TRUE(std::abs(tb.net_cam_dx) <= 5.0);
            }
            EXPECT_EQ(guard.active_count(), 0);
        }
    }
}

// 02-26：隐私/用户协议弹窗进入只读人工守卫（ManualPolicyGuard），严禁代点同意或子串误命中「不同意」。
PETIT_TEST(Astra0226PrivacyPolicyGuardNeverClicksAgreeOrDisagree) {
    EXPECT_EQ(std::string(petit::start_game_stage_to_string(petit::StartGameStage::ManualPolicyGuard)),
              std::string("manual_policy_guard"));

    // (a) 左「不同意」右「同意」+ 背景「开始游戏」：严格零点击，超时落盘 last_observed_stage=ManualPolicyGuard。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi_overlaps(roi, mapper.roi("center_dialog"))) {
                return {{"隐私政策与用户协议", {420, 220, 360, 36}, 0.99},
                        {"不同意", {430, 440, 120, 36}, 0.99},
                        {"同意", {710, 440, 120, 36}, 0.99}};
            }
            if (roi_overlaps(roi, mapper.roi("title_btn"))) {
                return {{"开始游戏", {580, 560, 120, 36}, 0.98}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 6.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.last_stage, petit::StartGameStage::TimedOut);
        EXPECT_EQ(res.last_observed_stage, petit::StartGameStage::ManualPolicyGuard);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{0});
        EXPECT_EQ(res.popups_dismissed, 0);
    }

    // (b) 仅含否定按钮与空框按钮：同样零点击（绝不落空框中心兜底）。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi_overlaps(roi, mapper.roi("center_dialog"))) {
                return {{"隐私保护指引", {420, 220, 300, 36}, 0.99},
                        {"不同意并退出", {0, 0, 0, 0}, 0.98}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 5.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.last_observed_stage, petit::StartGameStage::ManualPolicyGuard);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{0});
    }

    // (c) 登录弹窗同时带“已阅读并同意隐私政策”勾选文案：优先归入 ManualLoginGuard 且零点击。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi_overlaps(roi, mapper.roi("center_dialog"))) {
                return {{"验证码登录", {460, 240, 240, 36}, 0.99},
                        {"已阅读并同意用户协议与隐私政策", {420, 360, 420, 30}, 0.98}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 5.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_TRUE(res.login_guard_triggered);
        EXPECT_EQ(res.last_observed_stage, petit::StartGameStage::ManualLoginGuard);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{0});
    }

    // (d) 协议弹窗出现 2 帧期间零点击，人工确认关闭后自动重判并顺利进入主世界 HUD。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        int seq = 0;
        ScriptFrameSource frames{[&](int) {
            ++seq;
            return blank_frame(90, 120, 150);
        }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (seq <= 2 && roi_overlaps(roi, mapper.roi("center_dialog"))) {
                return {{"用户协议", {440, 240, 220, 36}, 0.99},
                        {"不同意", {440, 440, 110, 36}, 0.99},
                        {"同意", {700, 440, 110, 36}, 0.99}};
            }
            if (seq >= 3 && roi_overlaps(roi, mapper.roi("top_right_hud"))) {
                return {{"络米足迹", {1010, 20, 90, 30}, 0.99}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 30.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_TRUE(res.success);
        EXPECT_EQ(res.last_stage, petit::StartGameStage::ReadyHud);
        EXPECT_EQ(touch_be.clicks.size(), std::size_t{0});
    }
}

PETIT_TEST(StartGameStopAttributionDistinguishesGuardFailureFromUserCancel) {
    // (a) 守护熔断（FRAME_WHITE_PERSISTENT）停止不得误报成「启动等待被用户停止」或 TASK_CANCELLED。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[](int) { return blank_frame(255, 255, 255); }};
        ScriptOcr ocr{[](const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; }};

        const auto tmp_dir = std::filesystem::temp_directory_path() / "petit_stop_signal_test";
        std::error_code ec;
        std::filesystem::create_directories(tmp_dir, ec);
        // 空 executionId 的旧 stop_signal.json 在存在明确 expected_execution_id 时必须被拒绝
        {
            std::ofstream ofs(tmp_dir / "stop_signal.json", std::ios::binary | std::ios::trunc);
            ofs << R"({"schemaVersion":1,"executionId":"","stopOrigin":"USER_CANCEL","errorCode":"TASK_CANCELLED","reason":""})";
        }
        EXPECT_FALSE(petit::read_stop_signal(tmp_dir, "exec-white-1").has_value());
        {
            std::ofstream ofs(tmp_dir / "stop_signal.json", std::ios::binary | std::ios::trunc);
            ofs << R"({"schemaVersion":1,"executionId":"exec-white-1","stopOrigin":"BUSINESS_FAILURE","errorCode":"FRAME_WHITE_PERSISTENT","reason":"persistent solid white"})";
        }
        // 跨轮次 executionId 不匹配必须忽略，不串染归因
        EXPECT_FALSE(petit::read_stop_signal(tmp_dir, "other-exec").has_value());
        const auto parsed = petit::read_stop_signal(tmp_dir, "exec-white-1");
        EXPECT_TRUE(parsed.has_value());
        EXPECT_FALSE(parsed->is_user_cancel);
        EXPECT_EQ(parsed->error_code, std::string("FRAME_WHITE_PERSISTENT"));

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = []() { return true; };
        ctx.stop_attribution = [tmp_dir]() { return petit::read_stop_signal(tmp_dir, "exec-white-1"); };

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 10.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.last_stage, petit::StartGameStage::Stopped);
        EXPECT_EQ(res.error_code, std::string("FRAME_WHITE_PERSISTENT"));
        EXPECT_TRUE(res.message.find("FRAME_WHITE_PERSISTENT") != std::string::npos);
        EXPECT_TRUE(res.message.find("用户停止") == std::string::npos);
        std::filesystem::remove_all(tmp_dir, ec);
    }

    // (b) 真实用户取消（USER_CANCEL）继续报 TASK_CANCELLED 与用户停止文案。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[](int) { return blank_frame(255, 255, 255); }};
        ScriptOcr ocr{[](const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = []() { return true; };
        ctx.stop_attribution = []() {
            petit::TaskStopAttribution a{};
            a.is_user_cancel = true;
            a.stop_origin = "USER_CANCEL";
            a.error_code = "TASK_CANCELLED";
            return std::optional<petit::TaskStopAttribution>(a);
        };

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 10.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.last_stage, petit::StartGameStage::Stopped);
        EXPECT_EQ(res.error_code, std::string("TASK_CANCELLED"));
        EXPECT_EQ(res.message, std::string("启动等待被用户停止"));
    }
}

// 02-17：删除已读飞件在 450ms 等待后必须复查 should_stop()、核验删除确认弹窗主题，且停止后禁止再发关窗点击。
PETIT_TEST(Astra0217DeleteReadMailRespectsStopAndDialogVerification) {
    petit::CoordMapper mapper(1280, 720);

    // (a) 点「删除已读」后 450ms 睡眠期间收到停止信号：禁止点确认、禁止结尾关窗，返回 ok=false。
    {
        bool stop_flag = false;
        bool delete_clicked = false;
        class StopOnSleepClock final : public petit::IClock {
        public:
            double t = 100.0;
            bool* stop = nullptr;
            bool* del_clicked = nullptr;
            double now_s() const override { return t; }
            void sleep_s(double s) override {
                if (s > 0.0) t += s;
                if (del_clicked && *del_clicked && stop) *stop = true;
            }
        } clock;
        clock.stop = &stop_flag;
        clock.del_clicked = &delete_clicked;

        class MailTouch final : public petit::ITouchBackend {
        public:
            bool* del_clicked = nullptr;
            int confirm_clicks = 0;
            int close_clicks = 0;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (x >= 20 && x <= 260 && y >= 615 && y <= 695) *del_clicked = true;
                else if (x >= 560 && x <= 720 && y >= 420 && y <= 520) ++confirm_clicks;
                else if (x >= 1160 && y <= 100) ++close_clicks;
                return true;
            }
        } touch_be;
        touch_be.del_clicked = &delete_clicked;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            if (roi_overlaps(roi, {20, 10, 300, 80})) out.push_back({"飞件箱", {80, 30, 100, 30}, 0.99});
            if (roi_overlaps(roi, {20, 615, 240, 80})) out.push_back({"删除已读", {60, 640, 120, 32}, 0.99});
            if (delete_clicked && roi_overlaps(roi, {320, 180, 640, 400})) {
                out.push_back({"是否删除全部已读飞件", {440, 260, 320, 32}, 0.99});
                out.push_back({"确认", {600, 450, 90, 36}, 0.99});
            }
            return out;
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag; };

        petit::ClaimMailConfig cfg{};
        cfg.delete_read_mail = true;
        const auto res = petit::run_claim_mail(ctx, cfg);
        EXPECT_TRUE(delete_clicked);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(touch_be.confirm_clicks, 0);
        EXPECT_EQ(touch_be.close_clicks, 0);
    }

    // (b) 450ms 后弹出无关系统弹窗（无删除/已读/邮件/飞件主题）：绝不误点「确定」；
    //     替换为真实删除确认弹窗后准确点击「确认」。
    for (const bool real_delete_dialog : {false, true}) {
        FakeClock clock;
        bool delete_clicked = false;
        int confirm_clicks = 0;
        class MailDialogTouch final : public petit::ITouchBackend {
        public:
            bool* del_clicked = nullptr;
            int* confirm_cnt = nullptr;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (x >= 20 && x <= 260 && y >= 615 && y <= 695) *del_clicked = true;
                else if (x >= 560 && x <= 720 && y >= 420 && y <= 520) ++(*confirm_cnt);
                return true;
            }
        } touch_be;
        touch_be.del_clicked = &delete_clicked;
        touch_be.confirm_cnt = &confirm_clicks;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            if (roi_overlaps(roi, {20, 10, 300, 80})) out.push_back({"飞件箱", {80, 30, 100, 30}, 0.99});
            if (roi_overlaps(roi, {20, 615, 240, 80})) out.push_back({"删除已读", {60, 640, 120, 32}, 0.99});
            if (delete_clicked && roi_overlaps(roi, {320, 180, 640, 400})) {
                if (real_delete_dialog) {
                    out.push_back({"确认删除已读飞件吗", {440, 260, 320, 32}, 0.99});
                } else {
                    out.push_back({"系统网络波动提示", {440, 260, 320, 32}, 0.99});
                }
                out.push_back({"确认", {600, 450, 90, 36}, 0.99});
            }
            return out;
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::ClaimMailConfig cfg{};
        cfg.delete_read_mail = true;
        const auto res = petit::run_claim_mail(ctx, cfg);
        EXPECT_TRUE(res.ok);
        if (real_delete_dialog) {
            EXPECT_TRUE(confirm_clicks >= 1);
        } else {
            EXPECT_EQ(confirm_clicks, 0);
        }
    }
}

// 02-24：四通道 BGRA32 截图下足迹黄卡、礼盒角标与右上角橙底白礼盒统计必须与 BGR24 逐项等价。
PETIT_TEST(Astra0224FourChannelFootprintsAndGiftBadgeStrideParity) {
    auto bgr_to_bgra = [](const petit::Image& src, std::uint8_t alpha_val) {
        petit::Image dst(src.width(), src.height(), petit::PixelFormat::BGRA32, 0);
        for (int y = 0; y < src.height(); ++y) {
            const std::uint8_t* sr = src.row(y);
            std::uint8_t* dr = dst.row(y);
            for (int x = 0; x < src.width(); ++x) {
                dr[x * 4 + 0] = sr[x * 3 + 0];
                dr[x * 4 + 1] = sr[x * 3 + 1];
                dr[x * 4 + 2] = sr[x * 3 + 2];
                dr[x * 4 + 3] = alpha_val;
            }
        }
        return dst;
    };

    // (a) ClaimVision::find_footprints_yellow_cards：同内容 BGR24 vs BGRA32（alpha=0 / 128 / 255）一致命中。
    {
        petit::Image bgr(1280, 720, petit::PixelFormat::BGR24, 0);
        bgr.fill_bgr(45, 55, 65);
        // 亮金黄足迹成就卡（BGR=(100, 220, 245) -> H≈25, S≈151, V=245），面积 220x140 = 30800px
        bgr.fill_rect_bgr({500, 220, 220, 140}, 100, 220, 245);
        const petit::Rect cards_roi{140, 100, 1030, 610};
        const auto cards_bgr = petit::ClaimVision::find_footprints_yellow_cards(bgr.view(), cards_roi, 1.0);
        EXPECT_EQ(cards_bgr.size(), std::size_t{1});

        for (const std::uint8_t a : {std::uint8_t{0}, std::uint8_t{128}, std::uint8_t{255}}) {
            const petit::Image bgra = bgr_to_bgra(bgr, a);
            const auto cards_bgra = petit::ClaimVision::find_footprints_yellow_cards(bgra.view(), cards_roi, 1.0);
            EXPECT_EQ(cards_bgra.size(), cards_bgr.size());
            EXPECT_EQ(cards_bgra[0], cards_bgr[0]);
        }
    }

    // (b) ClaimVision::find_gift_badges：二次盒内红橙底+白色丝带统计支持 BGRA32（同内容与 BGR24 命中相同）。
    {
        petit::ResourceResolver resolver(std::filesystem::path(PETIT_REPO_RESOURCE_DIR), {});
        petit::ClaimVision cv;
        (void)cv.load_from_resolver(resolver);
        if (auto p = resolver.resolve_image("routine/footprints_gift_badge.png"); p.has_value()) {
            auto tpl = petit::load_png_file(*p);
            if (tpl.ok() && !tpl.value.empty()) {
                petit::Image bgr(1280, 720, petit::PixelFormat::BGR24, 0);
                bgr.fill_bgr(50, 60, 70);
                const int ox = 900, oy = 18;
                for (int y = 0; y < tpl.value.height(); ++y) {
                    for (int x = 0; x < tpl.value.width(); ++x) {
                        const std::uint8_t* sp = tpl.value.view().ptr(x, y);
                        bgr.set_bgr(ox + x, oy + y, sp[0], sp[1], sp[2]);
                    }
                }
                const petit::Rect badge_roi{860, 0, 420, 62};
                const auto hits_bgr = cv.find_gift_badges(bgr.view(), badge_roi, 1.0, 0.56);
                EXPECT_FALSE(hits_bgr.empty());
                for (const std::uint8_t a : {std::uint8_t{0}, std::uint8_t{255}}) {
                    const petit::Image bgra = bgr_to_bgra(bgr, a);
                    const auto hits_bgra = cv.find_gift_badges(bgra.view(), badge_roi, 1.0, 0.56);
                    EXPECT_EQ(hits_bgra.size(), hits_bgr.size());
                }
            }
        }
    }

    // (c) detail::maybe_claim_hud_footprints 右上角橙底白礼盒颜色兜底：BGRA32 正确触发而非错位漏检。
    {
        petit::CoordMapper mapper(1280, 720);
        petit::Image bgr(1280, 720, petit::PixelFormat::BGR24, 0);
        bgr.fill_bgr(45, 55, 65);
        // 在右上角 fp_corner (TopRight -138, 6, 40x36 => x=1142..1182, y=6..42) 绘制橙圆底 + 白色礼盒丝带
        bgr.fill_rect_bgr({1144, 8, 34, 30}, 40, 125, 235);
        bgr.fill_rect_bgr({1156, 12, 10, 22}, 240, 240, 240);
        const petit::Image bgra = bgr_to_bgra(bgr, 255);

        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::VisionBundle vb; // 故意不加载模板，强制走橙底白礼盒颜色兜底路径
        ScriptFrameSource frames{[&](int) { return bgra.clone(); }};
        ScriptOcr ocr{[](const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::detail::HudFootprintsClaimState st{};
        // 触发前先确认 BGR24 与 BGRA32 均通过颜色预检（进入后续逻辑而非返回 "no_badge"）。
        const auto r_bgr = petit::detail::maybe_claim_hud_footprints(ctx, bgr.view(), st);
        petit::detail::HudFootprintsClaimState st2{};
        const auto r_bgra = petit::detail::maybe_claim_hud_footprints(ctx, bgra.view(), st2);
        EXPECT_TRUE(r_bgr.reason != std::string("no_badge"));
        EXPECT_EQ(r_bgra.reason, r_bgr.reason);
    }
}

// 48. PetitClaimEncyclopedia：修复 header_roi 2 步假停滞 Bug（跨 4 页滚动领奖）+ 大礼盒/悬浮跳转 + 收藏值新增记录跳过与卡片淡入等待（#322/#342/#409）。
PETIT_TEST(ClaimEncyclopediaScrollSignatureGroupGiftAndValueSettle) {
    const petit::ResourceResolver resolver(std::filesystem::path(PETIT_REPO_RESOURCE_DIR), {});
    auto gp = resolver.resolve_image("ui/gift_badge.png");
    EXPECT_TRUE(gp.has_value());
    auto gtpl = petit::load_png_file(*gp);
    EXPECT_TRUE(gtpl.ok());

    auto stamp_img = [](petit::Image& dst, const petit::Image& src, int ox, int oy) {
        for (int y = 0; y < src.height(); ++y) {
            for (int x = 0; x < src.width(); ++x) {
                if (ox + x < 0 || ox + x >= dst.width() || oy + y < 0 || oy + y >= dst.height()) continue;
                const std::uint8_t* p = src.view().ptr(x, y);
                dst.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
            }
        }
    };

    // (a) 分类页：左上角标题静止不变，上滑 4 次后第 4 页露出左侧双列卡片角标 + 右侧大礼盒，均须顺利领取。
    {
        int scroll_page = 0;
        bool card_claimed = false;
        bool big_gift_claimed = false;
        bool returned_to_main = false;
        int swipes = 0;
        const petit::Image big_gift = petit::resize(
            gtpl.value.view(), gtpl.value.width() * 2, gtpl.value.height() * 2, petit::InterpMode::Bilinear);

        struct EncTouch final : petit::ITouchBackend {
            std::function<void(int, int)> on_click;
            std::function<void()> on_swipe;
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override {
                if (on_swipe) on_swipe();
                return true;
            }
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
        } touch_be;

        touch_be.on_swipe = [&]() {
            ++swipes;
            if (scroll_page < 4) ++scroll_page;
        };
        touch_be.on_click = [&](int x, int y) {
            if (scroll_page == 4 && !card_claimed && x >= 340 && x <= 440 && y >= 260 && y <= 360) {
                card_claimed = true;
            } else if (scroll_page == 4 && !big_gift_claimed && x >= 1120 && x <= 1200 && y >= 220 && y <= 300) {
                big_gift_claimed = true;
            } else if (x >= 1180 && y <= 80) {
                returned_to_main = true;
            }
        };

        FakeClock clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;
        vb.claim.set_gift_badge(gtpl.value);

        ScriptFrameSource frames{[&](int) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(45, 50, 58);
            // 左上角标题区域故意每页保持完全一致，验证不会被 header_roi 2 步误判停滞
            img.fill_rect_bgr({20, 15, 220, 75}, 220, 220, 220);
            // 滚动内容区随 scroll_page 移动色块
            img.fill_rect_bgr({100, 120 + scroll_page * 75, 420, 90},
                              static_cast<std::uint8_t>(60 + scroll_page * 35),
                              static_cast<std::uint8_t>(90 + scroll_page * 25),
                              static_cast<std::uint8_t>(180 - scroll_page * 20));
            if (scroll_page == 4 && !card_claimed) {
                stamp_img(img, gtpl.value, 400, 280); // 中部多列网格卡片小角标
            }
            if (scroll_page == 4 && !big_gift_claimed) {
                stamp_img(img, big_gift, 1140, 240); // 右侧分组 2x 大礼盒
            }
            return img;
        }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (returned_to_main && roi.x == 20 && roi.y == 15 && roi.w == 220) {
                return {{"万象收藏", {40, 25, 110, 30}, 0.99}};
            }
            if (!returned_to_main && roi.x == 70 && roi.y == 15 && roi.w == 220) {
                return {{"生物", {90, 25, 60, 30}, 0.99}};
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr;
        ctx.clock = &clock; ctx.mapper = &mapper; ctx.vision = &vb;
        const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{40});
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(swipes >= 4);
        EXPECT_TRUE(card_claimed);
        EXPECT_TRUE(big_gift_claimed);
        EXPECT_EQ(res.claimed_count, 2);
    }

    // (b) 「当前收藏值」子页：新增记录提示页（底部粒子动画）-> 单条跳过 -> 标题先于卡片淡入 -> 领取成功。
    {
        enum class Stage { Splash, PerRecord, ValueFadeIn, ValueReady, MainDesk };
        Stage stage = Stage::Splash;
        int splash_tick = 0;
        int fade_polls = 0;
        bool claimed = false;

        struct ValTouch final : petit::ITouchBackend {
            std::function<void(int, int)> on_click;
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
        } touch_be;

        touch_be.on_click = [&](int x, int y) {
            if (stage == Stage::Splash && y >= 600) {
                stage = Stage::PerRecord;
            } else if (stage == Stage::PerRecord && x >= 1100 && y <= 90) {
                stage = Stage::ValueFadeIn;
            } else if (stage == Stage::ValueReady && !claimed && x >= 500 && x <= 780 && y >= 300 && y <= 460) {
                claimed = true;
            } else if (stage == Stage::ValueReady && claimed && x >= 1180 && y <= 80) {
                stage = Stage::MainDesk;
            }
        };

        FakeClock clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::VisionBundle vb;

        // 主桌角标进入「当前收藏值」-> 新增记录提示页（底部粒子动画）-> 单条跳过 -> 标题先于卡片淡入 -> 领取 -> 返回主桌
        bool on_main_first = true;
        ScriptFrameSource frames2{[&](int) {
            petit::Image img(1280, 720, 3);
            img.fill_bgr(40, 45, 55);
            if (on_main_first) {
                stamp_img(img, gtpl.value, 185, 620); // 映射到「当前收藏值」(147, 655)
                return img;
            }
            if (stage == Stage::Splash) {
                ++splash_tick;
                img.fill_rect_bgr({500, 560, 280, 80},
                                  static_cast<std::uint8_t>((splash_tick * 47) % 255),
                                  static_cast<std::uint8_t>((splash_tick * 83) % 255), 220);
            } else if (stage == Stage::ValueFadeIn) {
                ++fade_polls;
                img.fill_rect_bgr({200, 200, 400, 200},
                                  static_cast<std::uint8_t>(40 + fade_polls * 45),
                                  static_cast<std::uint8_t>(50 + fade_polls * 45),
                                  static_cast<std::uint8_t>(60 + fade_polls * 45));
                if (fade_polls >= 3) stage = Stage::ValueReady;
            }
            return img;
        }};
        touch_be.on_click = [&](int x, int y) {
            if (on_main_first && x >= 100 && x <= 220 && y >= 610 && y <= 700) {
                on_main_first = false;
                stage = Stage::Splash;
            } else if (!on_main_first && stage == Stage::Splash && y >= 600) {
                stage = Stage::PerRecord;
            } else if (!on_main_first && stage == Stage::PerRecord && x >= 1100 && y <= 90) {
                stage = Stage::ValueFadeIn;
            } else if (!on_main_first && stage == Stage::ValueReady && !claimed &&
                       x >= 500 && x <= 780 && y >= 300 && y <= 460) {
                claimed = true;
            } else if (!on_main_first && stage == Stage::ValueReady && claimed && x >= 1180 && y <= 80) {
                stage = Stage::MainDesk;
            }
        };
        ScriptOcr ocr2{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (on_main_first || stage == Stage::MainDesk) {
                if (roi.x == 20 && roi.y == 15 && roi.w == 220) return {{"万象收藏", {40, 25, 110, 30}, 0.99}};
                return {};
            }
            if (stage == Stage::Splash) {
                if (roi.x == 260 && roi.y == 180) return {{"有3条新的万象记录", {460, 240, 320, 40}, 0.99}};
            } else if (stage == Stage::PerRecord) {
                if (roi.x == 1080 && roi.y == 0) return {{"跳过", {1160, 20, 60, 28}, 0.99}};
            } else if (stage == Stage::ValueFadeIn || stage == Stage::ValueReady) {
                if (roi.x == 20 && roi.y == 15 && roi.w == 280) return {{"万象收藏值", {40, 25, 160, 30}, 0.99}};
                if (stage == Stage::ValueReady && !claimed && roi.x == 100 && roi.y == 90) {
                    return {{"领取", {600, 380, 90, 36}, 0.99}};
                }
            }
            return {};
        }};
        vb.claim.set_gift_badge(gtpl.value);
        petit::TaskContext ctx{};
        ctx.frames = &frames2;
        ctx.touch = &guard;
        ctx.ocr = &ocr2;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        const auto res = petit::run_claim_encyclopedia(ctx, petit::ClaimEncyclopediaConfig{30});
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(claimed);
        EXPECT_EQ(res.claimed_count, 1);
    }
}

// 49. PetitClaimBazaarDaily：不在星空街市时自动对话艾莎莎尼传送至星空街市并领取每日交游；无法寻路时安全报错。
PETIT_TEST(ClaimBazaarDailyAutoTravelsToBazaarAndClaims) {
    // (a) 身旁有艾莎莎尼 -> 交互 -> 点击「去星空街市」 -> 落地街市导览 -> 领取每日交游。
    {
        enum class Screen { HomeNearNpc, DialogueChoice, BazaarHud, BazaarGuide };
        Screen screen = Screen::HomeNearNpc;
        int claims_left = 2;

        struct BzTouch final : petit::ITouchBackend {
            std::function<void(int, int)> on_click;
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
        } touch_be;

        touch_be.on_click = [&](int x, int y) {
            if (screen == Screen::HomeNearNpc && x >= 760 && x <= 1120 && y >= 260 && y <= 460) {
                screen = Screen::DialogueChoice;
            } else if (screen == Screen::DialogueChoice && x >= 880 && x <= 1140 && y >= 280 && y <= 420) {
                screen = Screen::BazaarHud;
            } else if (screen == Screen::BazaarHud && x >= 1060 && y <= 100) {
                screen = Screen::BazaarGuide;
            } else if (screen == Screen::BazaarGuide && x >= 400 && x <= 700 && y >= 360 && y <= 520 && claims_left > 0) {
                --claims_left;
            }
        };

        FakeClock clock;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[&](int) {
            petit::Image img = blank_frame();
            // 模拟真实领奖后交游卡片列表状态变化（第 1 张领完后画面更新，第 2 张领完后消失）。
            if (screen == Screen::BazaarGuide && claims_left == 2) {
                img.fill_rect_bgr({220, 350, 760, 90}, 215, 225, 240);
            } else if (screen == Screen::BazaarGuide && claims_left == 1) {
                img.fill_rect_bgr({220, 490, 760, 90}, 190, 235, 210);
            }
            return img;
        }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (screen == Screen::HomeNearNpc && roi == mapper.roi("pickup_prompt")) {
                return {{"艾莎莎尼", {880, 340, 120, 30}, 0.99}};
            }
            if (screen == Screen::DialogueChoice && roi == mapper.roi("dialogue_choice")) {
                return {{"去星空街市，逛街！", {910, 320, 180, 32}, 0.99}};
            }
            if (screen == Screen::BazaarHud && roi.x == 1060 && roi.y == 0) {
                return {{"街市导览", {1100, 24, 100, 30}, 0.99}};
            }
            if (screen == Screen::BazaarGuide) {
                if (roi.x == 20 && roi.y == 15) return {{"街市导览", {60, 25, 110, 30}, 0.99}};
                if (roi.x == 160 && roi.y == 320 && claims_left > 0) {
                    return {{"领取", {500, 440, 80, 32}, 0.99}};
                }
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr;
        ctx.clock = &clock; ctx.mapper = &mapper;
        const auto res = petit::run_claim_bazaar_daily(ctx, petit::ClaimBazaarDailyConfig{12});
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.claimed_count, 2);
        EXPECT_EQ(claims_left, 0);
    }

    // (b) 既不在街市也打不开地图追踪艾莎莎尼 -> 快速安全返回失败。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[](const petit::Rect&) -> std::vector<petit::OcrHit> { return {}; }};
        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr;
        ctx.clock = &clock; ctx.mapper = &mapper;
        const auto res = petit::run_claim_bazaar_daily(ctx, petit::ClaimBazaarDailyConfig{12});
        EXPECT_FALSE(res.ok);
    }
}

// 50. PetitRedeemCodes（Top 4）：online_codes/skip_codes 合并去重 + SHA-256 截断哈希 UID 隔离指标 + 严禁泄露明文 UID。
PETIT_TEST(RedeemCodesOnlineMergeSkipAndHashedUidMetrics) {
    // (a) 哈希工具确定性及非法输入拦截。
    const std::string h1 = petit::hash_account_uid_for_storage("UID: 987654321");
    const std::string h2 = petit::hash_account_uid_for_storage("987654321");
    EXPECT_EQ(h1, h2);
    EXPECT_EQ(h1.size(), std::size_t{21}); // "acct_" + 16 hex
    EXPECT_TRUE(h1.rfind("acct_", 0) == 0);
    EXPECT_TRUE(h1.find("987654321") == std::string::npos);
    EXPECT_EQ(petit::hash_account_uid_for_storage("12345"), std::string(""));

    // (b) from_json + online_codes 替代内置码 + custom_codes 合并去重 + skip_codes 大小写不敏感剔除。
    TempDir tmp("redeem_online");
    fs::create_directories(tmp.p / "resource/data");
    {
        std::ofstream ofs(tmp.p / "resource/data/redeem_codes.json", std::ios::binary);
        ofs << R"({"updated_at":"2026-12-04","codes":["BUILTIN_OLD"]})";
    }
    petit::ResourceResolver rr(tmp.p / "resource", tmp.p / "overrides");
    const auto cfg = petit::RedeemCodesConfig::from_json(
        R"({"use_builtin":true,"online_codes":"ONLINE_OK, ONLINE_BAD, ONLINE_SKIP","custom_codes":"online_ok, CUSTOM_RETRY","skip_codes":"online_skip"})");
    const auto merged = petit::merge_redeem_codes(cfg, &rr);
    EXPECT_EQ(merged.size(), std::size_t{3});
    EXPECT_EQ(merged[0], std::string("ONLINE_OK"));
    EXPECT_EQ(merged[1], std::string("ONLINE_BAD"));
    EXPECT_EQ(merged[2], std::string("CUSTOM_RETRY"));

    // (c) 运行期检测右下角 UID 并立即哈希，发 @@PETIT:METRIC@@ 终态（重试态不落终态），全程零明文 UID 泄漏。
    FakeClock clock;
    MockTouch touch_be;
    petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    RecordingInput input;
    std::vector<std::string> logs;
    ScriptFrameSource frames{[](int) { return blank_frame(); }};
    ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        if (roi.x == 1020 && roi.y == 680) return {{"UID: 987654321", {1080, 686, 160, 24}, 0.99}};
        if (roi.y == 140 && roi.h == 105) return {{"请输入兑换码", {576, 162, 128, 23}, 0.99}};
        if (roi.y == 405 && roi.h == 95) return {{"兑换", {600, 440, 80, 26}, 0.99}};
        if (roi.y == 140 && roi.h == 380) return {{"兑换提示", {580, 200, 100, 30}, 0.99}};
        if (roi.y == 210 && roi.h == 200) {
            const std::size_t n = input.texts.size();
            if (n == 1) return {{"兑换成功，奖励已发至飞件箱", {460, 300, 260, 30}, 0.99}};
            if (n == 2) return {{"该兑换码已过期失效", {460, 300, 220, 30}, 0.99}};
            return {{"服务器繁忙，请稍后再试", {460, 300, 220, 30}, 0.99}};
        }
        return {};
    }};
    petit::TaskContext ctx{};
    ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock;
    ctx.mapper = &mapper; ctx.text_input = &input; ctx.resolver = &rr;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    const auto r = petit::run_redeem_codes(ctx, cfg);
    EXPECT_TRUE(r.ok);
    EXPECT_EQ(r.account_hash, h1);
    EXPECT_EQ(r.skipped_already_done, 1);
    EXPECT_EQ(r.total_attempted, 3);
    EXPECT_EQ(r.succeeded, 1);
    EXPECT_EQ(r.already_or_invalid, 1);
    EXPECT_EQ(r.retryable_errors, 1);
    EXPECT_TRUE(r.message.find("987654321") == std::string::npos);

    bool saw_acct = false;
    bool saw_ok = false;
    bool saw_invalid = false;
    bool saw_retry_metric = false;
    for (const auto& line : logs) {
        EXPECT_TRUE(line.find("987654321") == std::string::npos);
        if (line.rfind("@@PETIT:METRIC@@ ", 0) == 0) {
            if (line.find("\"redeem_account\"") != std::string::npos && line.find(h1) != std::string::npos) {
                saw_acct = true;
            }
            if (line.find("\"ONLINE_OK\"") != std::string::npos && line.find("\"redeemed\"") != std::string::npos) {
                saw_ok = true;
            }
            if (line.find("\"ONLINE_BAD\"") != std::string::npos && line.find("\"invalid\"") != std::string::npos) {
                saw_invalid = true;
            }
            if (line.find("\"CUSTOM_RETRY\"") != std::string::npos) {
                saw_retry_metric = true;
            }
        }
    }
    EXPECT_TRUE(saw_acct);
    EXPECT_TRUE(saw_ok);
    EXPECT_TRUE(saw_invalid);
    EXPECT_FALSE(saw_retry_metric);

    // (d) 全部被 skip_codes 跳过时 0 触控安全返回成功。
    auto all_skip_cfg = cfg;
    all_skip_cfg.skip_codes = "ONLINE_OK, ONLINE_BAD, ONLINE_SKIP, CUSTOM_RETRY";
    const auto r_skip = petit::run_redeem_codes(ctx, all_skip_cfg);
    EXPECT_TRUE(r_skip.ok);
    EXPECT_EQ(r_skip.total_attempted, 0);
    EXPECT_EQ(r_skip.skipped_already_done, 4);
}

// 51. PetitRedeemCodes（#367）：手机面板空白加载帧宽限等待不误关；持续空白帧时严禁盲点设置兜底坐标。
PETIT_TEST(RedeemCodesPhoneBlankLoadingGuardPR367) {
    // (a) 点击手机钮后前 2.2s 为空白加载帧（既非主 HUD 也无手机图标），随后渲染完成 -> 仅点击手机钮 1 次且正常进入设置。
    {
        FakeClock clock;
        int phone_btn_clicks = 0;
        double phone_clicked_at = -1.0;
        bool entered_settings = false;

        struct BlankTouch final : petit::ITouchBackend {
            std::function<void(int, int)> on_click;
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
        } touch_be;

        touch_be.on_click = [&](int x, int y) {
            if (x >= 42 && x <= 88 && y >= 11 && y <= 42) {
                ++phone_btn_clicks;
                phone_clicked_at = clock.now_s();
            } else if (x >= 175 && x <= 225 && y >= 630 && y <= 676) {
                entered_settings = true;
            }
        };

        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (phone_btn_clicks == 0 && roi == mapper.roi("top_right_hud")) {
                return {{"背包", {1120, 20, 60, 26}, 0.99}};
            }
            if (phone_btn_clicks == 1 && !entered_settings && (clock.now_s() - phone_clicked_at) >= 2.2) {
                if (roi == mapper.roi("phone_apps")) {
                    return {{"奇物商城", {160, 200, 100, 28}, 0.99}};
                }
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock; ctx.mapper = &mapper;
        EXPECT_TRUE(petit::detail::open_phone_menu(ctx));
        EXPECT_EQ(phone_btn_clicks, 1);
    }

    // (b) 手机打开后陷入空白帧（模板未命中且 phone_apps 不再就绪）-> 5s 保护后安全失败，绝不盲点 (200, 653)。
    {
        FakeClock clock;
        int settings_fallback_clicks = 0;
        bool open_once_passed = false;

        struct GuardTouch final : petit::ITouchBackend {
            std::function<void(int, int)> on_click;
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
        } touch_be;

        touch_be.on_click = [&](int x, int y) {
            if (x >= 175 && x <= 225 && y >= 630 && y <= 676) {
                ++settings_fallback_clicks;
            }
        };

        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        RecordingInput input;
        petit::VisionBundle vb;
        // 装载一个无法在纯灰帧命中的 phone_settings 模板，迫使走 5s 空白帧保护检查。
        petit::Image tpl(24, 24, 3);
        tpl.fill_bgr(20, 20, 20);
        tpl.fill_rect_bgr({4, 4, 16, 16}, 240, 240, 240);
        vb.claim.set_phone_settings(tpl);

        int phone_apps_checks = 0;
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 仅在 open_phone_menu 首次确认时闪现一次后立即掉入空白加载帧
            if (roi == mapper.roi("phone_apps")) {
                ++phone_apps_checks;
                if (phone_apps_checks == 1 && !open_once_passed) {
                    open_once_passed = true;
                    return {{"奇物商城", {160, 200, 100, 28}, 0.99}};
                }
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock;
        ctx.mapper = &mapper; ctx.text_input = &input; ctx.vision = &vb;

        petit::RedeemCodesConfig cfg{};
        cfg.use_builtin = false;
        cfg.custom_codes = "CODE_A";
        const auto res = petit::run_redeem_codes(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(settings_fallback_clicks, 0);
        EXPECT_TRUE(res.message.find("空白加载帧") != std::string::npos);
    }
}

// 准星实线/虚线防误抛专项回归：鱼影模型误报空水/礁石时虚线框绝不盲抛，真鱼实线框保持稳定正常抛竿。
PETIT_TEST(ReticleSolidDashedGateBlocksFalseFishDashedBlindCastAndAllowsRealSolid) {
    petit::CoordMapper mapper(1280, 720);
    petit::VisionBundle vb;
    vb.bobber.set_templates(make_minimal_bobber_tpl(), {});

    auto fake_static_fish = [](const petit::ImageView&) {
        petit::FishShadow f{};
        f.cx = 640;
        f.cy = 320;
        return std::vector<petit::FishShadow>{f};
    };

    // 场景 A：v034_classic 鱼影模型误报空水/礁石，准星居中但始终为虚线 Miss（score=0.92 高模板分 + AI 判 Miss, p_solid=0.05）
    // -> 彻底堵死原 geometric_candidate(bh.score>=0.6) 漏洞，必须安全取消绝不抛竿！
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 4);
        ScopedBobberHookGuard hook([](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                      const petit::ReticleClassifierAI*) {
            auto bh = make_ai_bobber_hit(petit::BobberState::Miss, {640, 320}, 0.05, 0.92);
            bh.score = 0.92;
            bh.ring_cov = 0.48;
            bh.ring_transitions = 20;
            return bh;
        });
        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(190, 120, 20); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 3.0, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, fake_static_fish, std::nullopt, petit::CastStrategy::V034Classic);
        EXPECT_FALSE(res.hit_fish);
        EXPECT_FALSE(res.cast_released);
        EXPECT_TRUE(res.cancelled);
        EXPECT_EQ(res.status, petit::AimCastStatus::Cancelled);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 场景 B：纵使上游误标 BobberState::Hit，只要 AI 分类器明确判为 Miss 或 p_solid 显著偏低，
    // 绝不允许 centered_now / refined_close_enough 绕过实线确认直接抛竿！
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 4);
        ScopedBobberHookGuard hook([](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                      const petit::ReticleClassifierAI*) {
            petit::BobberHit bh{};
            bh.state = petit::BobberState::Hit;
            bh.center = {640, 320};
            bh.scale = 1.0;
            bh.score = 0.88;
            bh.ring_cov = 0.62;
            bh.ring_transitions = 6;
            bh.ai_used = true;
            bh.ai_label = petit::ReticleClass::Miss;
            bh.ai_confidence = 0.78;
            bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Miss)] = 0.78;
            bh.ai_probs[static_cast<std::size_t>(petit::ReticleClass::Solid)] = 0.14;
            return bh;
        });
        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(190, 120, 20); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 2.5, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, fake_static_fish, std::nullopt, petit::CastStrategy::V034Classic);
        EXPECT_FALSE(res.hit_fish);
        EXPECT_FALSE(res.cast_released);
        EXPECT_TRUE(res.cancelled);
        EXPECT_EQ(res.status, petit::AimCastStatus::Cancelled);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 场景 C：无 AI 几何路径下若环连续性为虚线（ring_transitions=18），同样禁止绕过实线校验盲抛。
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 4);
        ScopedBobberHookGuard hook([](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                      const petit::ReticleClassifierAI*) {
            petit::BobberHit bh{};
            bh.state = petit::BobberState::Hit;
            bh.center = {640, 320};
            bh.scale = 1.0;
            bh.score = 0.85;
            bh.ring_cov = 0.52;
            bh.ring_transitions = 18;
            bh.ai_used = false;
            return bh;
        });
        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(190, 120, 20); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 1.5, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, fake_static_fish, std::nullopt, petit::CastStrategy::V034Classic);
        EXPECT_FALSE(res.hit_fish);
        EXPECT_FALSE(res.cast_released);
        EXPECT_TRUE(res.cancelled);
        EXPECT_EQ(res.status, petit::AimCastStatus::Cancelled);
        EXPECT_EQ(guard.active_count(), 0);
    }

    // 场景 D：真鱼实线框（AI 确认为 Solid p_solid=0.93）在 v034_classic 下稳定正常抛竿！
    {
        petit::detail::reset_reticle_aim_calib_for_test(2.5, 2.5, 4);
        ScopedBobberHookGuard hook([](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
                                      const petit::ReticleClassifierAI*) {
            return make_ai_bobber_hit(petit::BobberState::Hit, {640, 320}, 0.93, 0.04);
        });
        FakeClock clk;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptFrameSource frames{[](int) { return blank_frame(190, 120, 20); }};
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        const auto res = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.20, 2.5, /*strict_hit=*/true, /*cancel_down=*/true,
            petit::OceanSide::None, false, {}, fake_static_fish, std::nullopt, petit::CastStrategy::V034Classic);
        EXPECT_TRUE(res.hit_fish);
        EXPECT_TRUE(res.cast_released);
        EXPECT_FALSE(res.cancelled);
        EXPECT_EQ(res.status, petit::AimCastStatus::HitCast);
        EXPECT_EQ(guard.active_count(), 0);
    }
}

// 停后防误触 + 前台防自点 + 版本校验/文件下载加载拦截 + 角落「适龄提示」徽标区分回归测试。
PETIT_TEST(StartGameStopSafetyAndForegroundSelfClickGuards) {
    // (a) 慢 OCR 返回期间收到外部停止信号：后续 OCR 短路、严禁再点击标题按钮，且归因为 Stopped。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        bool stopping = false;
        int ocr_calls = 0;

        ScriptFrameSource frames{[](int) { return blank_frame(80, 120, 150); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            ++ocr_calls;
            // 在慢 OCR（title_btn）返回瞬间模拟外部触发 MaaTaskerPostStop
            if (roi == mapper.roi("title_btn")) {
                stopping = true;
                return {{"开始游戏", {580, 560, 120, 36}, 0.99}};
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stopping; };

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 15.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.last_stage, petit::StartGameStage::Stopped);
        EXPECT_EQ(res.start_clicks, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(ocr_calls <= 5);
    }

    // (b) 前台 App 自身配置说明长句与「需要重启」说明文案绝不被误认为标题按钮或重启按钮，零点击零重拉。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        RecordingLauncher launcher;

        ScriptFrameSource frames{[](int) { return blank_frame(90, 110, 130); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("center_dialog")) {
                return {
                    {"编辑配置", {400, 200, 120, 28}, 0.99},
                    {"修改后端配置后需要重启应用生效", {410, 260, 380, 28}, 0.99},
                };
            }
            const petit::Rect wide_roi = mapper.map_roi({petit::Anchor::BottomCenter, -490.0, -340.0, 980.0, 320.0});
            if (roi == wide_roi) {
                return {
                    {"等待点击「开始游戏进入游戏」并确认进入主世界HUD的最长秒数", {360, 450, 620, 26}, 0.99},
                };
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.app_launcher = &launcher;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 6.0;
        cfg.package = "com.miHoYo.Planet";
        cfg.auto_relaunch = true;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.start_clicks, 0);
        EXPECT_EQ(res.enter_clicks, 0);
        EXPECT_EQ(res.restart_confirms, 0);
        EXPECT_EQ(res.relaunches, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
        EXPECT_TRUE(launcher.launched.empty());
    }

    // (c) 「校验版本信息」「文件下载中」触发启动加载态拦截，不点击任何标题或弹窗。
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        int seq = 0;

        ScriptFrameSource frames{[&](int) {
            ++seq;
            return blank_frame(90, 110, 130);
        }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            const petit::Rect loading_roi = mapper.map_roi({petit::Anchor::BottomCenter, -340.0, -160.0, 680.0, 140.0});
            if (roi == loading_roi) {
                if (seq % 2 == 1) {
                    return {{"校验版本信息 0%", {520, 620, 180, 26}, 0.99}};
                }
                return {{"文件下载中0B/530.4MB 0B/s 0%", {460, 620, 320, 26}, 0.99}};
            }
            if (roi == mapper.roi("title_btn")) {
                return {{"开始游戏", {580, 560, 120, 36}, 0.99}};
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 6.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.start_clicks, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
    }

    // (d) 标题页左下角小徽标「适龄提示」(33x10) 与「开始游戏」共存不得误拦截，
    //     而整页适龄提示详情（大字号或含年满/周岁说明）仍须拦截零点击。
    {
        FakeClock clock;
        bool clicked_start = false;
        struct BadgeTouch final : public petit::ITouchBackend {
            bool& clicked;
            explicit BadgeTouch(bool& c) : clicked(c) {}
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int, int, int, int) override {
                clicked = true;
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } touch_be(clicked_start);
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        ScriptFrameSource frames{[](int) { return blank_frame(95, 130, 155); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!clicked_start && roi == mapper.roi("center_dialog")) {
                return {
                    {"适龄提示", {330, 520, 33, 10}, 0.82},
                    {"开始游戏", {580, 500, 120, 32}, 0.99},
                };
            }
            if (!clicked_start && roi == mapper.roi("title_btn")) {
                return {{"开始游戏", {580, 560, 120, 36}, 0.99}};
            }
            if (clicked_start && roi == mapper.roi("top_right_hud")) {
                return {{"活动中心", {1020, 20, 80, 30}, 0.99}};
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 20.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_TRUE(res.success);
        EXPECT_EQ(res.start_clicks, 1);
    }
    {
        FakeClock clock;
        MockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);

        ScriptFrameSource frames{[](int) { return blank_frame(95, 130, 155); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("center_dialog")) {
                return {
                    {"适龄提示", {540, 200, 180, 44}, 0.99},
                    {"本游戏适合年满12周岁以上的玩家", {420, 280, 380, 28}, 0.99},
                };
            }
            if (roi == mapper.roi("title_btn")) {
                return {{"开始游戏", {580, 560, 120, 36}, 0.99}};
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        petit::StartGameConfig cfg{};
        cfg.timeout_s = 6.0;
        const auto res = petit::run_start_game(ctx, cfg);
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.start_clicks, 0);
        EXPECT_TRUE(touch_be.clicks.empty());
    }
}

PETIT_TEST(AutoEatBrightSeaSlotVisibilityAndFourStaminaSingleBite) {
    petit::CoordMapper mapper(1280, 720);
    petit::FoodVision food;

    petit::Image toast_tpl(48, 22, 3);
    toast_tpl.fill_bgr(55, 55, 55);
    toast_tpl.fill_rect_bgr({8, 6, 6, 10}, 240, 240, 240);
    toast_tpl.fill_rect_bgr({20, 6, 8, 10}, 240, 240, 240);
    toast_tpl.fill_rect_bgr({34, 6, 6, 10}, 240, 240, 240);
    food.set_no_stamina_template(toast_tpl);

    auto stamp_toast = [&](petit::Image& img) {
        const auto strip = mapper.roi("low_stamina_strip");
        img.fill_rect_bgr(strip, 55, 55, 55);
        const auto troi = mapper.roi("low_stamina_toast");
        const int ox = troi.x + 120;
        const int oy = troi.y + 20;
        for (int y = 0; y < toast_tpl.height(); ++y) {
            for (int x = 0; x < toast_tpl.width(); ++x) {
                const auto* p = toast_tpl.ptr(x, y);
                img.set_bgr(ox + x, oy + y, p[0], p[1], p[2]);
            }
        }
    };
    auto make_bright_sea = [&]() {
        // 模拟晴天高反射亮海面（高亮度蓝青色，易让旧暗盘阈值失灵）。
        return blank_frame(230, 200, 145);
    };
    auto stamp_sunlit_food_slot = [&](petit::Image& img, bool eaten) {
        const auto slot = mapper.bottom_anchored_roi("food_slot", 0);
        const double cx = static_cast<double>(slot.x) + static_cast<double>(slot.w) * 0.5;
        const double cy = static_cast<double>(slot.y) + static_cast<double>(slot.h) * 0.5;
        const double r_outer = 34.0 * mapper.scale();
        const double r_icon = 22.0 * mapper.scale();
        for (int y = std::max(0, slot.y); y < std::min(img.height(), slot.bottom()); ++y) {
            const double dy = static_cast<double>(y) - cy;
            for (int x = std::max(0, slot.x); x < std::min(img.width(), slot.right()); ++x) {
                const double dx = static_cast<double>(x) - cx;
                const double d = std::hypot(dx, dy);
                if (d <= r_icon) {
                    // 中心叠加亮色食物图标，使全圆盘 luma<115 占比低于旧 0.65 门槛。
                    if (!eaten) {
                        img.set_bgr(x, y, 165, 195, 220);
                    } else {
                        img.set_bgr(x, y, 90, 130, 155);
                    }
                } else if (d <= r_outer) {
                    // 半透明暗环在亮海面上透光后 luma≈135（仍显著暗于外环 luma≈186）。
                    img.set_bgr(x, y, 155, 135, 115);
                }
            }
        }
    };
    auto stamp_stamina_digits = [&](petit::Image& img, bool restored_from_four) {
        // 在 hunger_zero ROI 中绘制非零白色体力数字 "4" -> "24" 变化（绝非橙色 "0"）。
        const auto hroi = mapper.bottom_anchored_roi("hunger_zero", 0);
        if (!restored_from_four) {
            img.fill_rect_bgr({hroi.x + 18, hroi.y + 12, 6, 18}, 245, 245, 245);
        } else {
            img.fill_rect_bgr({hroi.x + 10, hroi.y + 12, 8, 18}, 245, 245, 245);
            img.fill_rect_bgr({hroi.x + 22, hroi.y + 12, 8, 18}, 245, 245, 245);
        }
    };

    // 1. 晴天亮海面 + 半透明暗环 + 亮食物图标应判快捷槽可见；纯亮海面（无圆盘）仍判不可见。
    {
        petit::Image plain_sea = make_bright_sea();
        EXPECT_FALSE(food.is_quick_food_slot_visible(plain_sea.view(), mapper));

        petit::Image sunlit_slot = make_bright_sea();
        stamp_sunlit_food_slot(sunlit_slot, /*eaten=*/false);
        EXPECT_TRUE(food.is_quick_food_slot_visible(sunlit_slot.view(), mapper));
    }

    // 2. 钓鱼路径（defer_when_slot_hidden=false）在亮背景未检出快捷槽轮廓时，
    //    绝不能 0 点击返回 NotNeeded，必须按低体力需求点击吃食并确认恢复。
    {
        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptOcr empty_ocr(nullptr);
        ScriptFrameSource frames([&](int) {
            petit::Image img = make_bright_sea();
            stamp_stamina_digits(img, /*restored_from_four=*/!tb.clicks.empty());
            if (tb.clicks.empty()) {
                stamp_toast(img);
            }
            return img;
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.slot_reappear_timeout_s = 0.25;
        const auto res = petit::run_auto_eat(ctx, cfg, /*force_attempt=*/false);
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(res.attempts, 1);
        EXPECT_FALSE(res.slot_hidden_deferred);
        EXPECT_EQ(tb.clicks.size(), 1u);
    }

    // 3. 4 体力（!hunger_zero && low_stamina_toast）单口防重吃护栏：
    //    第 1 口已吃下（体力数字/食槽变化），但旧吐司在 settle_timeout_s 内未消退（2.6s 后才淡出）；
    //    必须仅点击 1 次即判定 AteRestored，严禁触发第 2 口点击与过饱确认框。
    {
        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptOcr empty_ocr(nullptr);
        double first_click_t = -1.0;
        ScriptFrameSource frames([&](int) {
            petit::Image img = make_bright_sea();
            const bool clicked = !tb.clicks.empty();
            if (clicked && first_click_t < 0.0) {
                first_click_t = clock.now_s();
            }
            stamp_sunlit_food_slot(img, /*eaten=*/clicked);
            stamp_stamina_digits(img, /*restored_from_four=*/clicked);
            // 模拟旧「体力不足」吐司停留 3.2s（超过 2.0s settle 窗口）后自然消退。
            if (!clicked || (clock.now_s() - first_click_t) < 3.2) {
                stamp_toast(img);
            }
            return img;
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        cfg.settle_timeout_s = 2.0;
        const auto res = petit::run_auto_eat(ctx, cfg, /*force_attempt=*/false);
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(res.attempts, 1);
        EXPECT_EQ(tb.clicks.size(), 1u);
        EXPECT_FALSE(res.overeat_cancelled);
    }

    // 4. force_attempt=true 的 4 体力防重吃护栏：第一口产生 HUD 反馈但延迟残留吐司持续 > 2.6s，仍仅点击 1 次。
    {
        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        ScriptOcr empty_ocr(nullptr);
        double first_click_t = -1.0;
        ScriptFrameSource frames([&](int) {
            petit::Image img = make_bright_sea();
            const bool clicked = !tb.clicks.empty();
            if (clicked && first_click_t < 0.0) {
                first_click_t = clock.now_s();
            }
            stamp_sunlit_food_slot(img, /*eaten=*/clicked);
            stamp_stamina_digits(img, /*restored_from_four=*/clicked);
            if (clicked && (clock.now_s() - first_click_t) < 3.0) {
                stamp_toast(img);
            }
            return img;
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &empty_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        petit::AutoEatConfig cfg{};
        cfg.defer_when_slot_hidden = false;
        const auto res = petit::run_auto_eat(ctx, cfg, /*force_attempt=*/true);
        EXPECT_EQ(res.outcome, petit::EatOutcome::AteRestored);
        EXPECT_EQ(res.attempts, 1);
        EXPECT_EQ(tb.clicks.size(), 1u);
    }
}

PETIT_TEST(PreEatBrightSandCreamAndAimRedStaminaPriority) {
    petit::CoordMapper mapper(1280, 720);

    // 1. 亮沙滩反光误触发 has_cream_bubble_body 时：
    //    持竿主世界空闲 HUD 下应放行补食；无主世界 HUD 的真实对话态仍拦截。
    {
        petit::Image bright_sand = blank_frame(160, 200, 215);
        const auto bubble = mapper.bottom_anchored_roi("bubble_interior", 0);
        bright_sand.fill_rect_bgr(bubble, 212, 234, 236);
        // 少量暗色纹理模拟沙滩贝壳/浪影，触发 has_cream_bubble_body。
        bright_sand.fill_rect_bgr({bubble.x + 20, bubble.y + 12, bubble.w / 4, 14}, 90, 95, 100);
        EXPECT_TRUE(petit::DialogueDetector::has_cream_bubble_body(bright_sand.view(), mapper));

        struct FixedHudProbe final : public petit::IHudProbe {
            bool idle = true;
            bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
            bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return idle; }
        } hud_probe;

        petit::TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud_probe;

        hud_probe.idle = true;
        EXPECT_TRUE(petit::is_pre_eat_hud_ready(ctx, bright_sand.view(), /*require_idle_hud=*/true));

        hud_probe.idle = false;
        EXPECT_FALSE(petit::is_pre_eat_hud_ready(ctx, bright_sand.view(), /*require_idle_hud=*/false));
    }

    // 2. 瞄准期间遇红圈且出现橙色 0 体力或 center_toast 体力不足时，
    //    必须返回 StaminaExhausted 优先补食，严禁判为 CastRejected 拉黑鱼点。
    {
        struct HookResetGuard {
            ~HookResetGuard() { petit::detail::set_bobber_detect_test_hook(nullptr); }
        } hook_guard;
        petit::detail::set_bobber_detect_test_hook(
            [](const petit::ImageView&, const petit::CoordMapper&, std::optional<petit::Point>,
               const petit::ReticleClassifierAI*) {
                petit::BobberHit hit{};
                hit.state = petit::BobberState::Red;
                hit.center = {640, 320};
                hit.score = 0.95;
                return hit;
            });

        FakeClock clock;
        MockTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::FoodVision food;
        ScriptOcr stamina_ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi == mapper.roi("center_toast")) {
                return {{"没有力气了，请食用食物恢复体力", {440, 190, 360, 32}, 0.96}};
            }
            return {};
        });
        ScriptFrameSource frames([&](int) { return blank_frame(60, 120, 140); });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &stamina_ocr;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.food = &food;

        const auto ar = petit::aim_and_cast_reticle_guarded(
            ctx, {640, 320}, 0.25, 2.0, /*strict_hit=*/true, /*cancel_down=*/false);
        EXPECT_EQ(ar.status, petit::AimCastStatus::StaminaExhausted);
        EXPECT_TRUE(ar.stamina_exhausted);
        EXPECT_FALSE(ar.cast_rejected);
    }
}
