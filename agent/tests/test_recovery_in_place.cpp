#include <cmath>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/lifecycle/recovery_in_place.hpp"
#include "test_framework.hpp"

namespace {

class MockClock final : public petit::IClock {
public:
    double t = 0.0;
    double now_s() const override { return t; }
    void sleep_s(double seconds) override {
        if (seconds > 0.0) t += seconds;
    }
};

class MockTouch final : public petit::ITouchBackend {
public:
    int downs = 0;
    int moves = 0;
    int ups = 0;
    int clicks = 0;
    bool touch_down(int, int, int, int) override { ++downs; return true; }
    bool touch_move(int, int, int, int) override { ++moves; return true; }
    bool touch_up(int) override { ++ups; return true; }
    bool click(int, int, int, int) override { ++clicks; return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

petit::Image make_pattern_frame(int shift) {
    petit::Image img(320, 180, 3);
    for (int y = 0; y < img.height(); ++y) {
        auto* row = img.row(y);
        for (int x = 0; x < img.width(); ++x) {
            const int v = ((x + shift * 29) ^ (y + shift * 17)) & 0xFF;
            row[x * 3 + 0] = static_cast<std::uint8_t>(v);
            row[x * 3 + 1] = static_cast<std::uint8_t>((v + 40) & 0xFF);
            row[x * 3 + 2] = static_cast<std::uint8_t>((v + 80) & 0xFF);
        }
    }
    return img;
}

class SequenceFrames final : public petit::IFrameSource {
public:
    std::vector<petit::Image> seq;
    int idx = 0;
    petit::Result<petit::Image> capture() override {
        if (seq.empty()) return petit::Result<petit::Image>::success(make_pattern_frame(0));
        const int i = std::min(idx, static_cast<int>(seq.size()) - 1);
        ++idx;
        return petit::Result<petit::Image>::success(seq[i].clone());
    }
};

PETIT_TEST(PrecheckRejectsInvalidFlowAndStepsBeforeAnyInput) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    petit::TaskContext ctx{};
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    // 1. 非法 flow 值 -> 发起前直接拒绝，零触控。
    const auto r_flow = petit::run_auto_recovery(ctx, R"({"flow":"teleport_now"})");
    EXPECT_FALSE(r_flow.ok);
    EXPECT_TRUE(r_flow.precheck_failed);
    EXPECT_EQ(backend.downs + backend.clicks, 0);

    // 2. 第 2 步时长越界 -> 报错指出「第 2 步」，零触控。
    const auto r_dur = petit::run_auto_recovery(
        ctx, R"({"flow":"in_place_move","movements":[["backward",1.0],["right",35.0]]})");
    EXPECT_FALSE(r_dur.ok);
    EXPECT_TRUE(r_dur.precheck_failed);
    EXPECT_TRUE(r_dur.message.find("第 2 步") != std::string::npos);
    EXPECT_EQ(backend.downs + backend.clicks, 0);

    // 3. 第 2 步非法方向 -> 报错指出「第 2 步」，零触控。
    const auto r_dir = petit::run_auto_recovery(
        ctx, R"({"flow":"in_place_move","movements":[["forward",0.5],["diagonal",1.0]]})");
    EXPECT_FALSE(r_dir.ok);
    EXPECT_TRUE(r_dir.precheck_failed);
    EXPECT_TRUE(r_dir.message.find("第 2 步") != std::string::npos);
    EXPECT_EQ(backend.downs + backend.clicks, 0);

    // 4. 步数超过上限 -> 报错拒绝，零触控。
    const auto r_cap = petit::run_auto_recovery(
        ctx, R"({"flow":"in_place_move","max_steps":2,"movements":[["forward",0.5],["left",0.5],["right",0.5]]})");
    EXPECT_FALSE(r_cap.ok);
    EXPECT_TRUE(r_cap.precheck_failed);
    EXPECT_TRUE(r_cap.message.find("超限") != std::string::npos);
    EXPECT_EQ(backend.downs + backend.clicks, 0);

    // 5. 原地脱困模式空步骤 -> 报错拒绝，零触控。
    const auto r_empty = petit::run_auto_recovery(
        ctx, R"({"flow":"in_place_move","movements":[]})");
    EXPECT_FALSE(r_empty.ok);
    EXPECT_TRUE(r_empty.precheck_failed);
    EXPECT_EQ(backend.downs + backend.clicks, 0);

    // 6. 前置含 off 步骤时，后续超上限步骤仍精确报告原始 1-based 步号，且原始总步数受 max_steps 约束。
    const auto r_off_idx = petit::run_auto_recovery(
        ctx, R"({"flow":"in_place_move","max_step_duration_s":10.0,"movements":[["off",1.0],["wait",20.0]]})");
    EXPECT_FALSE(r_off_idx.ok);
    EXPECT_TRUE(r_off_idx.precheck_failed);
    EXPECT_TRUE(r_off_idx.message.find("第 2 步") != std::string::npos);

    const auto r_off_cap = petit::run_auto_recovery(
        ctx, R"({"flow":"in_place_move","max_steps":2,"movements":[["off",1.0],["forward",0.5],["left",0.5]]})");
    EXPECT_FALSE(r_off_cap.ok);
    EXPECT_TRUE(r_off_cap.precheck_failed);
    EXPECT_TRUE(r_off_cap.message.find("超限") != std::string::npos);
    EXPECT_EQ(backend.downs + backend.clicks, 0);
}

PETIT_TEST(InPlaceMoveSkipsVisitDetectsDisplacementAndEmitsSummary) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    SequenceFrames frames;
    // 2 个移动步，每次步前/步后帧变化明显（共 4 帧）。
    frames.seq.push_back(make_pattern_frame(0));
    frames.seq.push_back(make_pattern_frame(3));
    frames.seq.push_back(make_pattern_frame(3));
    frames.seq.push_back(make_pattern_frame(7));

    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const auto res = petit::run_auto_recovery(
        ctx,
        R"({"flow":"in_place_move","movements":[["backward",0.5],["wait",0.2],["right",0.5]]})");
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.escaped);
    EXPECT_FALSE(res.stalled_early_stop);
    EXPECT_EQ(res.steps_executed, 3);
    EXPECT_EQ(res.total_steps, 3);
    // 跳过手机/拜访/回家 -> 不产生菜单点击，仅产生摇杆按压与释放。
    EXPECT_EQ(backend.clicks, 0);
    EXPECT_TRUE(backend.downs >= 2);
    EXPECT_EQ(touch.active_count(), 0);
    bool has_metric = false;
    for (const auto& l : logs) {
        if (l.find("@@PETIT:METRIC@@") != std::string::npos &&
            l.find("\"escaped\":true") != std::string::npos) {
            has_metric = true;
        }
    }
    EXPECT_TRUE(has_metric);
    EXPECT_TRUE(res.summary.find("原地脱困") != std::string::npos);
    EXPECT_TRUE(res.summary.find("3/3") != std::string::npos);
}

PETIT_TEST(InPlaceMoveStopsEarlyOnConsecutiveZeroDisplacement) {
    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    SequenceFrames frames;
    // 所有帧完全一致（MAD == 0），连续 2 步无位移即提前中止，不再执行第 3/4 步。
    frames.seq.push_back(make_pattern_frame(1));

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;

    const auto res = petit::run_auto_recovery(
        ctx,
        R"({"flow":"in_place_move","stall_consecutive_limit":2,"movements":[["backward",0.4],["right",0.4],["backward",0.4],["right",0.4]]})");
    EXPECT_FALSE(res.ok);
    EXPECT_FALSE(res.escaped);
    EXPECT_TRUE(res.stalled_early_stop);
    EXPECT_EQ(res.steps_executed, 2);
    EXPECT_EQ(res.total_steps, 4);
    EXPECT_EQ(res.stall_steps, 2);
    EXPECT_EQ(touch.active_count(), 0);
    EXPECT_TRUE(res.summary.find("提前中止") != std::string::npos);
}

PETIT_TEST(DefaultVisitReturnMoveConfigMatchesUpstreamDefaultRoute) {
    const auto parsed = petit::AutoRecoveryConfig::from_json("");
    EXPECT_TRUE(parsed.ok());
    EXPECT_EQ(parsed.value.flow, petit::AutoRecoveryFlow::VisitReturnMove);
    EXPECT_EQ(parsed.value.steps.size(), std::size_t{4});
    EXPECT_EQ(parsed.value.steps[0].kind, petit::PostHomeMoveKind::Backward);
    EXPECT_NEAR(parsed.value.steps[0].duration_s, 2.0, 1e-6);
    EXPECT_EQ(parsed.value.steps[1].kind, petit::PostHomeMoveKind::Right);
    EXPECT_NEAR(parsed.value.steps[1].duration_s, 0.7, 1e-6);
    EXPECT_EQ(parsed.value.steps[2].kind, petit::PostHomeMoveKind::Backward);
    EXPECT_NEAR(parsed.value.steps[2].duration_s, 2.5, 1e-6);
    EXPECT_EQ(parsed.value.steps[3].kind, petit::PostHomeMoveKind::Right);
    EXPECT_NEAR(parsed.value.steps[3].duration_s, 2.0, 1e-6);
}

PETIT_TEST(InPlaceMoveAbortsOnCaptureFailureWithoutFalseEscape) {
    class FailingFrames final : public petit::IFrameSource {
    public:
        int fail_on_call = 1;
        int calls = 0;
        petit::Result<petit::Image> capture() override {
            ++calls;
            if (calls >= fail_on_call) {
                return petit::Result<petit::Image>::failure("virtual_display_dropped");
            }
            return petit::Result<petit::Image>::success(make_pattern_frame(calls));
        }
    };

    MockClock clock;
    petit::CoordMapper mapper(1280, 720);

    // 1. 启动首帧截屏失败 -> 零触控、立即失败、escaped=false。
    {
        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        FailingFrames frames;
        frames.fail_on_call = 1;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = petit::run_auto_recovery(
            ctx, R"({"flow":"in_place_move","movements":[["backward",0.5],["right",0.5]]})");
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.escaped);
        EXPECT_EQ(res.error_code, "CAPTURE_FAILED");
        EXPECT_EQ(backend.downs + backend.clicks, 0);
    }

    // 2. 第 1 步移动后步后抓帧失败 -> 立即中止并释放触点，严禁继续推第 2 步或假报 escaped=true。
    {
        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        FailingFrames frames;
        frames.fail_on_call = 2;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = petit::run_auto_recovery(
            ctx, R"({"flow":"in_place_move","movements":[["backward",0.5],["right",0.5]]})");
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.escaped);
        EXPECT_EQ(res.error_code, "CAPTURE_FAILED");
        EXPECT_EQ(res.steps_executed, 1);
        EXPECT_EQ(touch.active_count(), 0);
    }
}

PETIT_TEST(InPlaceMoveSingleStepZeroDisplacementAndWaitOnlyNeverReportEscaped) {
    MockClock clock;
    petit::CoordMapper mapper(1280, 720);

    // 1. 单步后退（移动步数 1 < stall_consecutive_limit=2）且全程零位移（MAD=0）-> 严禁假报 escaped=true。
    {
        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SequenceFrames frames;
        frames.seq.push_back(make_pattern_frame(2));

        std::vector<std::string> logs;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        const auto res = petit::run_auto_recovery(
            ctx, R"({"flow":"in_place_move","stall_consecutive_limit":2,"movements":[["backward",0.5]]})");
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.escaped);
        EXPECT_EQ(res.steps_executed, 1);
        EXPECT_EQ(res.stall_steps, 1);
        bool saw_false_metric = false;
        for (const auto& l : logs) {
            if (l.find("@@PETIT:METRIC@@") != std::string::npos &&
                l.find("\"escaped\":false") != std::string::npos) {
                saw_false_metric = true;
            }
        }
        EXPECT_TRUE(saw_false_metric);
    }

    // 2. 纯 wait 步无任何有效移动步 -> 未产生位移，严禁报告 escaped=true。
    {
        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SequenceFrames frames;
        frames.seq.push_back(make_pattern_frame(0));

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = petit::run_auto_recovery(
            ctx, R"({"flow":"in_place_move","movements":[["wait",0.2]]})");
        EXPECT_FALSE(res.ok);
        EXPECT_FALSE(res.escaped);
        EXPECT_EQ(backend.downs + backend.clicks, 0);
    }

    // 3. 直接构造 AutoRecoveryConfig 使用对象语法 {"dir":"off"} 时，原始 1-based 步号仍准确指向第 2 步。
    {
        petit::AutoRecoveryConfig direct_cfg{};
        direct_cfg.flow = petit::AutoRecoveryFlow::InPlaceMove;
        direct_cfg.max_step_duration_s = 5.0;
        direct_cfg.movements_json = R"([{"dir":"off","duration_s":1.0},{"dir":"backward","duration_s":12.0}])";
        petit::PostHomeMovementStep bad_step{};
        bad_step.kind = petit::PostHomeMoveKind::Backward;
        bad_step.duration_s = 12.0;
        direct_cfg.steps = {bad_step};

        MockTouch backend;
        petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.touch = &touch;
        ctx.clock = &clock;
        ctx.mapper = &mapper;

        const auto res = petit::run_auto_recovery(ctx, direct_cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.precheck_failed);
        EXPECT_TRUE(res.message.find("第 2 步") != std::string::npos);
    }
}

PETIT_TEST(AutoRecoveryAbortsZeroTouchOnKickoutModal) {
    class KickoutOcr final : public petit::IOcrProvider {
    public:
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
            return {
                {"提示", {610, 210, 60, 28}, 0.98},
                {"您的账号在别处登录，已被迫下线", {440, 310, 400, 30}, 0.98},
                {"退出游戏", {480, 445, 110, 34}, 0.97},
                {"重新登录", {690, 445, 110, 34}, 0.97},
            };
        }
    };

    MockClock clock;
    MockTouch backend;
    petit::TouchGuard touch(backend, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::CoordMapper mapper(1280, 720);
    SequenceFrames frames;
    frames.seq.push_back(petit::Image(1280, 720, 3, 140));
    KickoutOcr ocr;

    bool stop_posted = false;
    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.is_stopping = [&]() { return stop_posted; };
    ctx.request_task_stop = [&]() { stop_posted = true; };
    ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

    const auto res = petit::run_auto_recovery(
        ctx, R"({"flow":"in_place_move","movements":[["backward",1.0],["right",1.0]]})");
    EXPECT_FALSE(res.ok);
    EXPECT_FALSE(res.escaped);
    EXPECT_TRUE(res.network_fatal);
    EXPECT_TRUE(stop_posted);
    // 严禁在顶号框上推摇杆或点击任何按钮。
    EXPECT_EQ(backend.downs + backend.clicks, 0);
    bool saw_risk = false;
    for (const auto& l : logs) {
        if (l.find("@@PETIT:RISK@@") != std::string::npos) {
            saw_risk = true;
        }
    }
    EXPECT_TRUE(saw_risk);
}

} // namespace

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
    std::cout << "test_recovery_in_place: " << passed << " passed, " << failed << " failed\n";
    return failed == 0 ? 0 : 1;
}
