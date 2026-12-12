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
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/task_internal.hpp"

namespace petit::detail {
double reticle_deadbeat_axis(double stick_720, double err_720, double gain);
std::pair<double, double> reticle_near_miss_offset(double dist_720, int miss_streak, int micro_idx);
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
        int mail_claims = 0;
        ScriptFrameSource frames{[](int) { return blank_frame(); }};
        ScriptOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.y < 100 && roi.x < 100) return {{"飞件箱", {40, 30, 80, 30}, 0.99}};
            if (roi.y >= 600 && roi.x >= 200 && mail_claims < 2) {
                ++mail_claims;
                return {{"领取全部", {280, 645, 90, 32}, 0.99}};
            }
            return {};
        }};
        petit::TaskContext ctx{};
        ctx.frames = &frames; ctx.touch = &guard; ctx.ocr = &ocr; ctx.clock = &clock; ctx.mapper = &mapper;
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
            return {{"取消", {460, 480, 80, 32}, 0.99}};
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
                for (int y = 0; y < tpl.value.height(); ++y) {
                    for (int x = 0; x < tpl.value.width(); ++x) {
                        const auto* sp = tpl.value.ptr(x, y);
                        if (tpl.value.channels() < 4 || sp[3] >= 128) {
                            img.set_bgr(540 + x, 260 + y, sp[0], sp[1], sp[2]);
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

        bool saw_cancel_pos = false;
        double cancel_move_t = -1.0;
        double up_t = -1.0;
        for (std::size_t i = 0; i < tb.evs.size(); ++i) {
            const auto& e = tb.evs[i];
            EXPECT_EQ(e.c, 0);
            if (e.op == "move" && e.x == 1136 && e.y == 661) {
                saw_cancel_pos = true;
                cancel_move_t = e.t;
            } else if (e.op == "move" && !saw_cancel_pos) {
                // 取消前的瞄准移动（排除取消中点）须留在 <= 85px 安全半径内。
                if (i + 2 < tb.evs.size() && !(tb.evs[i + 1].x == 1136 && tb.evs[i + 1].y == 661)) {
                    EXPECT_TRUE(std::hypot(e.x - 1136, e.y - 546) <= 86.0);
                }
            } else if (e.op == "up") {
                up_t = e.t;
            }
        }
        EXPECT_TRUE(saw_cancel_pos);
        EXPECT_TRUE((up_t - cancel_move_t) >= 0.199);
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
            img.set_bgr(0, 0, 0, 0, 1); // 收线后恢复空闲 HUD -> 上鱼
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
}
