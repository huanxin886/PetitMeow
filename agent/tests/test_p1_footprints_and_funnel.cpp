#include "test_framework.hpp"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/footprints_scheduler.hpp"
#include "petit/image.hpp"
#include "petit/png_loader.hpp"
#include "petit/pond.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/task_internal.hpp"

namespace {

class RecordingClock final : public petit::IClock {
public:
    double t = 0.0;
    std::vector<double> sleeps;
    double now_s() const override { return t; }
    void sleep_s(double seconds) override {
        sleeps.push_back(seconds);
        t += seconds;
    }
};

class LambdaFrameSource final : public petit::IFrameSource {
public:
    std::function<petit::Image(int)> fn;
    int calls = 0;
    explicit LambdaFrameSource(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(calls++));
    }
};

class LambdaOcr final : public petit::IOcrProvider {
public:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn;
    explicit LambdaOcr(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> f) : fn(std::move(f)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn(roi);
    }
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    std::vector<petit::Point> clicks;
    std::function<void(int, int)> on_click;
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

petit::Image make_daily_page_frame(bool has_daily_tab_badge,
                                   bool has_yellow_bubble,
                                   bool has_bubble_badge,
                                   int anim_phase_offset = 0) {
    petit::Image img(1280, 720, 3);
    img.fill_bgr(175, 165, 110); // 青蓝天空背景
    // 顶部「每日」亮黄色选中胶囊 (268..492, 18..68)，实机暖黄 BGR=(92, 206, 245) -> H≈23
    img.fill_rect_bgr({268, 18, 224, 50}, 92, 206, 245);
    if (has_daily_tab_badge) {
        // 顶栏「每日」角标实机坐标 [474, 13, 24, 24]
        img.fill_rect_bgr({474, 13, 24, 24}, 45, 115, 245);
        img.fill_rect_bgr({481, 18, 10, 14}, 246, 246, 246);
    }
    // 模拟左侧灌注数字变化或轨道动画（anim_phase_offset != 0 时变动）
    if (anim_phase_offset != 0) {
        img.fill_rect_bgr({150 + anim_phase_offset, 180, 140, 40}, 240, 240, 240);
        img.fill_rect_bgr({560 + anim_phase_offset, 150, 180, 40}, 110, 225, 245);
    }
    // 模拟中央小屋上方持续扇翅飞舞的蝴蝶区域变化（即使在动画已稳态也变化，不应阻断落稳判定）
    img.fill_rect_bgr({620, 380, 60, 60}, static_cast<std::uint8_t>(90 + (anim_phase_offset * 37) % 120), 180, 220);

    if (has_yellow_bubble) {
        // 亮金黄色云朵可点击奖励气泡（approx [1070, 442, 152, 102]，面积 > 12000px）
        img.fill_rect_bgr({1070, 442, 152, 102}, 96, 204, 246);
    } else {
        // 未达成/已领后仅淡淡的小星星（面积 < 900px，不构成可点亮黄气泡）
        img.fill_rect_bgr({1126, 474, 28, 28}, 115, 200, 232);
    }
    if (has_bubble_badge) {
        // 每日气泡右上礼盒角标实机坐标 [1209, 438, 24, 24]
        img.fill_rect_bgr({1209, 438, 24, 24}, 45, 115, 245);
        img.fill_rect_bgr({1216, 443, 10, 14}, 246, 246, 246);
    }
    return img;
}

} // namespace

// 1. 顶栏独立紧缩双页签 ROI 免疫亮黄选中胶囊串色 + Astra 02-28 终态文案拦截。
PETIT_TEST(FootprintsTightTabRoisAndSafeClaimTextGuard) {
    const petit::Rect perm_roi{242, 6, 38, 38};
    const petit::Rect daily_roi{467, 6, 38, 38};

    // (a) 选中亮黄胶囊但无礼盒角标 -> 严格 0 误检。
    petit::Image yellow_selected_no_badge(1280, 720, 3);
    yellow_selected_no_badge.fill_bgr(90, 95, 70);
    yellow_selected_no_badge.fill_rect_bgr({38, 18, 224, 50}, 92, 206, 245);  // 常驻选中亮黄胶囊
    yellow_selected_no_badge.fill_rect_bgr({268, 18, 224, 50}, 92, 206, 245); // 每日选中亮黄胶囊
    EXPECT_FALSE(petit::ClaimVision::has_footprints_tab_gift_badge(nullptr, yellow_selected_no_badge.view(), perm_roi, 1.0));
    EXPECT_FALSE(petit::ClaimVision::has_footprints_tab_gift_badge(nullptr, yellow_selected_no_badge.view(), daily_roi, 1.0));

    // (b) 加上实机坐标常驻 [249,13,24,24] 与每日 [474,13,24,24] 礼盒角标 -> 精准命中。
    petit::Image with_badges = yellow_selected_no_badge.clone();
    with_badges.fill_rect_bgr({249, 13, 24, 24}, 45, 115, 245);
    with_badges.fill_rect_bgr({256, 18, 10, 14}, 246, 246, 246);
    with_badges.fill_rect_bgr({474, 13, 24, 24}, 45, 115, 245);
    with_badges.fill_rect_bgr({481, 18, 10, 14}, 246, 246, 246);
    EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(nullptr, with_badges.view(), perm_roi, 1.0));
    EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(nullptr, with_badges.view(), daily_roi, 1.0));

    // (c) Astra 02-28：排除已领/不可领/未领/已签到静态态词，放行真实可领词。
    EXPECT_TRUE(petit::ClaimVision::is_safe_claim_text("领取"));
    EXPECT_TRUE(petit::ClaimVision::is_safe_claim_text("一键领取"));
    EXPECT_TRUE(petit::ClaimVision::is_safe_claim_text("领取奖励"));
    EXPECT_TRUE(petit::ClaimVision::is_safe_claim_text("签到"));
    EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("已领取"));
    EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("不可领取"));
    EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("未领取"));
    EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("已签到"));
    EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("已完成"));
    EXPECT_FALSE(petit::ClaimVision::is_safe_claim_text("前往领取"));
}

// 2. 每日页双重就绪确认（缺礼盒标或缺黄色泡均拒点）+ 0.8s 动态轮询 + 领后确认 + 未变化不计数保护。
PETIT_TEST(DailyFootprintsDoubleConfirmPollingAndPostClaimVerification) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect reward_roi{830, 385, 425, 265};
    petit::ClaimVision cv;

    // 2a. 双确认矩阵：仅黄泡无角标 -> false；仅角标无黄泡 -> false；两项同时存在 -> true。
    const petit::Image only_bubble = make_daily_page_frame(true, true, false);
    const petit::Image only_badge = make_daily_page_frame(true, false, true);
    const petit::Image both_ready = make_daily_page_frame(true, true, true);
    const petit::Image claimed_clear = make_daily_page_frame(false, false, false);

    EXPECT_FALSE(cv.inspect_daily_reward_ready(only_bubble.view(), reward_roi, 1.0).is_ready());
    EXPECT_FALSE(cv.inspect_daily_reward_ready(only_badge.view(), reward_roi, 1.0).is_ready());
    const auto ok_st = cv.inspect_daily_reward_ready(both_ready.view(), reward_roi, 1.0);
    EXPECT_TRUE(ok_st.is_ready());
    EXPECT_TRUE(ok_st.has_gift_badge);
    EXPECT_TRUE(ok_st.has_yellow_bubble);
    EXPECT_FALSE(cv.inspect_daily_reward_ready(claimed_clear.view(), reward_roi, 1.0).is_ready());

    // 2b. 端到端 0.8s 动态轮询：灌注动画帧（前 2 轮变动）-> 第 3 轮稳定双就绪 -> 点击 -> 领后角标/黄泡清空 -> 退出确认回主世界。
    {
        RecordingClock clk;
        int phase = 0; // 0=刚切页灌注中A, 1=灌注中B, 2=已就绪待点, 3=点击后已领清, 4=已关闭回主世界
        RecordingTouch tb;
        tb.on_click = [&](int x, int y) {
            if (phase == 2 && x >= 1040 && x <= 1245 && y >= 420 && y <= 570) {
                phase = 3;
            } else if (phase == 3 && x >= 1150 && y <= 100) {
                phase = 4;
            }
        };
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image anim_a = make_daily_page_frame(true, false, false, 12);
        const petit::Image anim_b = make_daily_page_frame(true, false, false, 36);
        int poll_frames = 0;
        LambdaFrameSource frames{[&](int) {
            if (phase == 4) return claimed_clear.clone();
            if (phase == 3) return claimed_clear.clone();
            ++poll_frames;
            if (poll_frames <= 2) return anim_a.clone();
            if (poll_frames == 3) return anim_b.clone();
            phase = 2;
            return both_ready.clone();
        }};
        LambdaOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (phase == 4) {
                if (roi.x >= 800 && roi.y <= 40) {
                    return {{"星湾", {1050, 40, 50, 24}, 0.99}};
                }
                return {};
            }
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) {
                return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            }
            if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) {
                return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
            }
            return {};
        }};
        petit::VisionBundle vb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::ClaimFootprintsConfig cfg{};
        cfg.daily_only = true;
        cfg.poll_interval_s = 0.8;
        cfg.max_page_polls = 10;
        const auto res = petit::run_claim_footprints(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_EQ(res.claimed_count, 1);
        EXPECT_EQ(res.daily_claimed_count, 1);
        EXPECT_FALSE(res.claim_unverified);
        EXPECT_TRUE(res.exited_to_hud);
        // 严禁 2.5s 单次固定盲等：全部轮询步长应严格 <= 0.85s 且出现 0.8s 步进。
        bool saw_08 = false;
        for (double sl : clk.sleeps) {
            EXPECT_TRUE(sl <= 1.0);
            if (std::abs(sl - 0.8) < 1e-6) saw_08 = true;
        }
        EXPECT_TRUE(saw_08);
    }

    // 2c. 领后界面状态毫无变化 -> 严禁盲目计入成功次数，必须置 claim_unverified=true 并安全中止！
    {
        RecordingClock clk;
        RecordingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames{[&](int) { return both_ready.clone(); }};
        LambdaOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) {
                return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            }
            if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) {
                return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
            }
            return {};
        }};
        petit::VisionBundle vb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::ClaimFootprintsConfig cfg{};
        cfg.daily_only = true;
        cfg.poll_interval_s = 0.8;
        cfg.max_page_polls = 6;
        const auto res = petit::run_claim_footprints(ctx, cfg);
        EXPECT_EQ(res.claimed_count, 0);
        EXPECT_EQ(res.daily_claimed_count, 0);
        EXPECT_TRUE(res.claim_unverified);
        EXPECT_FALSE(res.exited_to_hud);
    }
}

// 3. FootprintsScheduler 细分化配置解析、跨 06:00 游戏日重置、时机避让与失败安全降级。
PETIT_TEST(FootprintsSchedulerStateMachineAndConfigParsing) {
    // 3a. Fixed/Patrol/Pond JSON 解析一致性与非法时间安全回退 05:50。
    {
        const std::string j = R"({
            "auto_claim_footprints": true,
            "footprints_trigger_mode": "hybrid",
            "footprints_interval_min": 45,
            "footprints_schedule_time": "05：45",
            "footprints_idle_policy": "patrol_gap_only",
            "footprints_scope": "all"
        })";
        const auto fcfg = petit::FixedFishingConfig::from_json(j);
        EXPECT_TRUE(fcfg.auto_claim_footprints);
        EXPECT_TRUE(fcfg.footprints_schedule.trigger_mode == petit::FootprintsTriggerMode::Hybrid);
        EXPECT_EQ(fcfg.footprints_schedule.interval_minutes, 45);
        EXPECT_EQ(fcfg.footprints_schedule.schedule_time, std::string("05:45"));
        EXPECT_TRUE(fcfg.footprints_schedule.schedule_time_valid);
        EXPECT_TRUE(fcfg.footprints_schedule.idle_policy == petit::FootprintsIdlePolicy::PatrolGapOnly);
        EXPECT_TRUE(fcfg.footprints_schedule.scope == petit::FootprintsScope::All);

        const auto pcfg = petit::PatrolFishingConfig::from_json(j);
        EXPECT_TRUE(pcfg.auto_claim_footprints);
        EXPECT_EQ(pcfg.footprints_schedule.interval_minutes, 45);
        EXPECT_EQ(pcfg.footprints_schedule.schedule_time, std::string("05:45"));

        const auto pond_cfg = petit::PondFishingConfig::from_json(j);
        EXPECT_TRUE(pond_cfg.fishing.auto_claim_footprints);
        EXPECT_EQ(pond_cfg.fishing.footprints_schedule.interval_minutes, 45);

        const auto bad_time = petit::FixedFishingConfig::from_json(
            R"({"auto_claim_footprints":true,"footprints_trigger_mode":"scheduled","footprints_schedule_time":"99:99"})");
        EXPECT_FALSE(bad_time.footprints_schedule.schedule_time_valid);
        EXPECT_EQ(bad_time.footprints_schedule.schedule_hour, 5);
        EXPECT_EQ(bad_time.footprints_schedule.schedule_minute, 50);

        // 3a-unified. 开启「使用统一时间领取」时由全局 unified_footprints_* 覆盖；关闭时仅生效任务独立配置。
        const std::string unified_on_json = R"({
            "auto_claim_footprints": true,
            "footprints_use_unified_time": true,
            "footprints_trigger_mode": "realtime",
            "footprints_interval_min": 15,
            "footprints_schedule_time": "23:10",
            "unified_footprints_trigger_mode": "scheduled",
            "unified_footprints_interval_min": 180,
            "unified_footprints_schedule_time": "05:40",
            "footprints_idle_policy": "patrol_gap_only",
            "footprints_scope": "daily_only"
        })";
        const auto coastal_unified = petit::PatrolFishingConfig::from_json(unified_on_json);
        EXPECT_TRUE(coastal_unified.footprints_schedule.use_unified_time);
        EXPECT_TRUE(coastal_unified.footprints_schedule.trigger_mode == petit::FootprintsTriggerMode::Scheduled);
        EXPECT_EQ(coastal_unified.footprints_schedule.interval_minutes, 180);
        EXPECT_EQ(coastal_unified.footprints_schedule.schedule_time, std::string("05:40"));
        EXPECT_TRUE(coastal_unified.footprints_schedule.schedule_time_valid);
        EXPECT_TRUE(coastal_unified.footprints_schedule.idle_policy == petit::FootprintsIdlePolicy::PatrolGapOnly);
        petit::FootprintsScheduler unified_sch(coastal_unified.footprints_schedule);
        EXPECT_TRUE(unified_sch.describe_policy_cn().find("[统一]") == 0);

        const auto pond_unified = petit::PondFishingConfig::from_json(unified_on_json);
        EXPECT_TRUE(pond_unified.fishing.footprints_schedule.use_unified_time);
        EXPECT_TRUE(pond_unified.fishing.footprints_schedule.trigger_mode == petit::FootprintsTriggerMode::Scheduled);
        EXPECT_EQ(pond_unified.fishing.footprints_schedule.schedule_time, std::string("05:40"));

        const std::string unified_off_json = R"({
            "auto_claim_footprints": true,
            "footprints_use_unified_time": false,
            "footprints_trigger_mode": "interval",
            "footprints_interval_min": 45,
            "footprints_schedule_time": "22:30",
            "unified_footprints_trigger_mode": "scheduled",
            "unified_footprints_interval_min": 180,
            "unified_footprints_schedule_time": "05:40"
        })";
        const auto pond_independent = petit::PondFishingConfig::from_json(unified_off_json);
        EXPECT_FALSE(pond_independent.fishing.footprints_schedule.use_unified_time);
        EXPECT_TRUE(pond_independent.fishing.footprints_schedule.trigger_mode == petit::FootprintsTriggerMode::Interval);
        EXPECT_EQ(pond_independent.fishing.footprints_schedule.interval_minutes, 45);
        EXPECT_EQ(pond_independent.fishing.footprints_schedule.schedule_time, std::string("22:30"));

        const auto unified_bad_time = petit::PatrolFishingConfig::from_json(
            R"({"auto_claim_footprints":true,"footprints_use_unified_time":true,"unified_footprints_trigger_mode":"scheduled","unified_footprints_schedule_time":"25:99"})");
        EXPECT_TRUE(unified_bad_time.footprints_schedule.use_unified_time);
        EXPECT_FALSE(unified_bad_time.footprints_schedule.schedule_time_valid);
        EXPECT_EQ(unified_bad_time.footprints_schedule.schedule_hour, 5);
        EXPECT_EQ(unified_bad_time.footprints_schedule.schedule_minute, 50);
    }

    // 3b. 间隔模式 + patrol_gap_only 时机避让。
    {
        petit::FootprintsScheduleConfig scfg{};
        scfg.trigger_mode = petit::FootprintsTriggerMode::Interval;
        scfg.interval_minutes = 30;
        scfg.idle_policy = petit::FootprintsIdlePolicy::PatrolGapOnly;
        scfg.scope = petit::FootprintsScope::DailyOnly;

        petit::FootprintsScheduler sch(scfg);
        sch.start_session(100.0);
        const petit::WallLocalTime t_day{2026, 12, 15, 14, 0, 0};

        // 避让收竿边界与开局边界，仅允许 PatrolGap。
        EXPECT_FALSE(sch.evaluate(2500.0, t_day, petit::FootprintsBoundaryKind::AfterCatch).should_check);
        EXPECT_FALSE(sch.evaluate(2500.0, t_day, petit::FootprintsBoundaryKind::Startup).should_check);
        // 未满 30 分钟（100 + 1800 = 1900）不打断。
        EXPECT_FALSE(sch.evaluate(1899.0, t_day, petit::FootprintsBoundaryKind::PatrolGap).should_check);
        // 满 30 分钟到点放行（走零 OCR 角标预检，不强制无角标强开）。
        const auto d1 = sch.evaluate(1900.0, t_day, petit::FootprintsBoundaryKind::PatrolGap);
        EXPECT_TRUE(d1.should_check);
        EXPECT_FALSE(d1.force_open_without_badge);
        EXPECT_TRUE(d1.daily_only);

        // 记录一次成功领取后，下一周期推进至 1900 + 1800 = 3700。
        petit::FootprintsAttemptOutcome ok_out{};
        ok_out.triggered = true;
        ok_out.opened = true;
        ok_out.returned_to_hud = true;
        ok_out.claimed_count = 1;
        sch.record_attempt_result(ok_out, 1905.0, t_day);
        EXPECT_EQ(sch.total_claimed(), 1);
        EXPECT_FALSE(sch.evaluate(3600.0, t_day, petit::FootprintsBoundaryKind::PatrolGap).should_check);
        EXPECT_TRUE(sch.evaluate(3706.0, t_day, petit::FootprintsBoundaryKind::PatrolGap).should_check);
    }

    // 3c. 定点模式：跨 06:00 游戏日重置 + 退出未确认/核验失败绝不误标当日完成。
    {
        petit::FootprintsScheduleConfig scfg{};
        scfg.trigger_mode = petit::FootprintsTriggerMode::Scheduled;
        scfg.schedule_time = "05:50";
        scfg.scheduled_max_retries = 2;
        scfg.scheduled_retry_cooldown_s = 120.0;
        petit::FootprintsScheduler sch(scfg);
        sch.start_session(0.0);

        const petit::WallLocalTime before_due{2026, 12, 15, 5, 49, 0};
        const petit::WallLocalTime at_due{2026, 12, 15, 5, 50, 0};
        const petit::WallLocalTime after_due{2026, 12, 15, 5, 55, 0};
        const petit::WallLocalTime next_game_day{2026, 12, 15, 6, 1, 0};
        const petit::WallLocalTime next_day_due{2026, 12, 16, 5, 50, 0};

        EXPECT_EQ(petit::compute_game_day_key(at_due, 6), std::string("2026-12-14"));
        EXPECT_EQ(petit::compute_game_day_key(next_game_day, 6), std::string("2026-12-15"));

        EXPECT_FALSE(sch.evaluate(10.0, before_due, petit::FootprintsBoundaryKind::PatrolGap).should_check);
        const auto d_due = sch.evaluate(20.0, at_due, petit::FootprintsBoundaryKind::PatrolGap);
        EXPECT_TRUE(d_due.should_check);
        EXPECT_TRUE(d_due.force_open_without_badge);
        EXPECT_TRUE(d_due.is_scheduled_run);

        // 关闭未确认回主世界 -> 严禁标为当日完成！
        petit::FootprintsAttemptOutcome close_fail{};
        close_fail.triggered = true;
        close_fail.opened = true;
        close_fail.returned_to_hud = false;
        close_fail.is_scheduled_run = true;
        sch.record_attempt_result(close_fail, 25.0, at_due);
        EXPECT_FALSE(sch.is_scheduled_done_today());
        EXPECT_EQ(sch.scheduled_failure_count(), 1);
        // 冷却期内暂缓重试
        EXPECT_FALSE(sch.evaluate(100.0, after_due, petit::FootprintsBoundaryKind::PatrolGap).should_check);
        // 冷却过后重试并成功确认
        EXPECT_TRUE(sch.evaluate(150.0, after_due, petit::FootprintsBoundaryKind::PatrolGap).should_check);
        petit::FootprintsAttemptOutcome ok_sched{};
        ok_sched.triggered = true;
        ok_sched.opened = true;
        ok_sched.returned_to_hud = true;
        ok_sched.claimed_count = 2;
        ok_sched.is_scheduled_run = true;
        sch.record_attempt_result(ok_sched, 160.0, after_due);
        EXPECT_TRUE(sch.is_scheduled_done_today());
        // 当日不再重复触发
        EXPECT_FALSE(sch.evaluate(200.0, after_due, petit::FootprintsBoundaryKind::PatrolGap).should_check);
        // 跨过 06:00 进入新游戏日，完成态自动重置
        EXPECT_FALSE(sch.evaluate(300.0, next_game_day, petit::FootprintsBoundaryKind::PatrolGap).should_check);
        EXPECT_FALSE(sch.is_scheduled_done_today());
        EXPECT_TRUE(sch.evaluate(400.0, next_day_due, petit::FootprintsBoundaryKind::PatrolGap).should_check);
    }

    // 3d. #1202 Periodic 模式：自然整点/每半小时定时批量领取 + 合并跳过档位 + 无角标跳过 + 05:50 重置前补领 + 上游键名兼容。
    {
        const std::string periodic_json = R"({
            "auto_claim_footprints": true,
            "footprints_trigger_mode": "periodic",
            "footprints_periodic_interval_min": "half_hourly"
        })";
        const auto pcfg = petit::FixedFishingConfig::from_json(periodic_json);
        EXPECT_TRUE(pcfg.footprints_schedule.trigger_mode == petit::FootprintsTriggerMode::Periodic);
        EXPECT_EQ(pcfg.footprints_schedule.periodic_interval_minutes, 30);

        const std::string upstream_alias_json = R"({
            "auto_claim_footprints": true,
            "auto_claim_footprints_mode": "periodic",
            "auto_claim_footprints_interval_minutes": 60
        })";
        const auto up_cfg = petit::PatrolFishingConfig::from_json(upstream_alias_json);
        EXPECT_TRUE(up_cfg.footprints_schedule.trigger_mode == petit::FootprintsTriggerMode::Periodic);
        EXPECT_EQ(up_cfg.footprints_schedule.periodic_interval_minutes, 60);
        petit::FootprintsScheduler up_sch(up_cfg.footprints_schedule);
        EXPECT_TRUE(up_sch.describe_policy_cn().find("每小时整点周期") != std::string::npos);

        // 启动于 14:15，等待下一个整点 15:00（不立即触发）
        up_sch.start_session(0.0);
        const petit::WallLocalTime t1415{2026, 12, 20, 14, 15, 0};
        const petit::WallLocalTime t1459{2026, 12, 20, 14, 59, 0};
        const petit::WallLocalTime t1500{2026, 12, 20, 15, 0, 0};
        const petit::WallLocalTime t1510{2026, 12, 20, 15, 10, 0};
        const petit::WallLocalTime t1805{2026, 12, 20, 18, 5, 0};
        const petit::WallLocalTime t0550{2026, 12, 21, 5, 50, 0};
        const petit::WallLocalTime t0555{2026, 12, 21, 5, 55, 0};
        const petit::WallLocalTime t0600{2026, 12, 21, 6, 0, 0};

        EXPECT_FALSE(up_sch.evaluate(10.0, t1415, petit::FootprintsBoundaryKind::AfterCatch).should_check);
        EXPECT_FALSE(up_sch.evaluate(2600.0, t1459, petit::FootprintsBoundaryKind::AfterCatch).should_check);

        // 15:00 到点：仅检查角标（force_open_without_badge=false）
        const auto d1500 = up_sch.evaluate(2700.0, t1500, petit::FootprintsBoundaryKind::AfterCatch);
        EXPECT_TRUE(d1500.should_check);
        EXPECT_FALSE(d1500.force_open_without_badge);
        EXPECT_FALSE(d1500.is_scheduled_run);

        // 若无角标（triggered=false），记录本档已检，15:10 不再重复触发
        petit::FootprintsAttemptOutcome no_badge{};
        no_badge.triggered = false;
        up_sch.record_attempt_result(no_badge, 2701.0, t1500);
        EXPECT_FALSE(up_sch.evaluate(3300.0, t1510, petit::FootprintsBoundaryKind::AfterCatch).should_check);

        // 跳过 16:00/17:00 直接到 18:05：合并为一次检查
        const auto d1805 = up_sch.evaluate(13800.0, t1805, petit::FootprintsBoundaryKind::AfterCatch);
        EXPECT_TRUE(d1805.should_check);
        petit::FootprintsAttemptOutcome ok_1805{};
        ok_1805.triggered = true;
        ok_1805.opened = true;
        ok_1805.returned_to_hud = true;
        ok_1805.claimed_count = 3;
        up_sch.record_attempt_result(ok_1805, 13810.0, t1805);
        EXPECT_EQ(up_sch.total_claimed(), 3);
        EXPECT_FALSE(up_sch.evaluate(13820.0, t1805, petit::FootprintsBoundaryKind::AfterCatch).should_check);

        // 05:50 重置前补领窗口：强制核查一次，当日不再重复；跨 06:00 后恢复正常整点周期
        const auto d0550 = up_sch.evaluate(56100.0, t0550, petit::FootprintsBoundaryKind::AfterCatch);
        EXPECT_TRUE(d0550.should_check);
        EXPECT_TRUE(d0550.force_open_without_badge);
        EXPECT_TRUE(d0550.is_scheduled_run);
        petit::FootprintsAttemptOutcome ok_prereset{};
        ok_prereset.triggered = true;
        ok_prereset.opened = true;
        ok_prereset.returned_to_hud = true;
        ok_prereset.claimed_count = 1;
        ok_prereset.is_scheduled_run = true;
        up_sch.record_attempt_result(ok_prereset, 56110.0, t0550);
        EXPECT_TRUE(up_sch.is_scheduled_done_today());
        EXPECT_FALSE(up_sch.evaluate(56400.0, t0555, petit::FootprintsBoundaryKind::AfterCatch).should_check);

        // 06:00 新游戏日整点：重置当日补领态，并触发 06:00 整点槽位
        const auto d0600 = up_sch.evaluate(56700.0, t0600, petit::FootprintsBoundaryKind::AfterCatch);
        EXPECT_FALSE(up_sch.is_scheduled_done_today());
        EXPECT_TRUE(d0600.should_check);
        EXPECT_FALSE(d0600.is_scheduled_run);
    }
}

// 4. #563 FishingFunnel 计数、周期摘要与 Reservoir Sampling p50/p95 精度验证。
PETIT_TEST(FishingFunnelCountersAndReservoirSamplingPercentiles) {
    petit::FishingFunnel funnel(/*reservoir_capacity=*/128, /*seed=*/42ULL);
    for (int i = 0; i < 10; ++i) {
        funnel.record_cast();
    }
    for (int i = 0; i < 6; ++i) funnel.record_catch();
    funnel.record_pre_bite_escape();
    funnel.record_hooked_lost();
    funnel.record_empty_cast();
    funnel.record_empty_cast();
    funnel.record_verify_reject();
    funnel.record_verify_reject();
    funnel.record_verify_reject();

    EXPECT_EQ(funnel.casts(), 10);
    EXPECT_EQ(funnel.catches(), 6);
    EXPECT_EQ(funnel.pre_bite_escape(), 1);
    EXPECT_EQ(funnel.hooked_lost(), 1);
    EXPECT_EQ(funnel.empty_casts(), 2);
    EXPECT_EQ(funnel.verify_rejects(), 3);
    EXPECT_TRUE(funnel.should_emit_periodic(10));
    funnel.mark_periodic_emitted();
    EXPECT_FALSE(funnel.should_emit_periodic(10));

    // 写入 5000 个 [1..100] 均匀循环样本，验证常量容量 O(K) 且 p50≈50ms、p95≈95ms。
    for (int i = 0; i < 5000; ++i) {
        funnel.record_stage_ms(petit::FunnelStage::Capture, static_cast<double>((i % 100) + 1));
    }
    funnel.record_stage_ms(petit::FunnelStage::WaitBite, 2400.0);
    funnel.record_stage_ms(petit::FunnelStage::WaitBite, 3600.0);
    funnel.record_stage_ms(petit::FunnelStage::Reel, 4800.0);

    const auto cap_st = funnel.stage_stats(petit::FunnelStage::Capture);
    EXPECT_EQ(cap_st.count, 5000ULL);
    EXPECT_TRUE(cap_st.p50_ms >= 35.0 && cap_st.p50_ms <= 65.0);
    EXPECT_TRUE(cap_st.p95_ms >= 85.0 && cap_st.p95_ms <= 100.0);

    const std::string summary = funnel.format_summary_cn(600.0);
    EXPECT_TRUE(summary.find("抛竿 10") != std::string::npos);
    EXPECT_TRUE(summary.find("上鱼 6") != std::string::npos);
    EXPECT_TRUE(summary.find("咬前逃逸 1") != std::string::npos);
    EXPECT_TRUE(summary.find("脱钩断线 1") != std::string::npos);
    EXPECT_TRUE(summary.find("空竿超时 2") != std::string::npos);
    EXPECT_TRUE(summary.find("校验拒收 3") != std::string::npos);
    EXPECT_TRUE(summary.find("截屏") != std::string::npos);
    EXPECT_TRUE(summary.find("等咬") != std::string::npos);
    EXPECT_TRUE(summary.find("收线") != std::string::npos);
}

// 4b. 新增分阶段遥测（寻路/找鱼/对准靠岸/1次定位/2次定位）与 ScopedFishingFunnelBinding 线程绑定嵌套恢复。
PETIT_TEST(FishingFunnelExtendedStagesAndScopedBinding) {
    EXPECT_TRUE(petit::active_fishing_funnel() == nullptr);
    EXPECT_EQ(petit::active_fishing_algo(), "unknown");

    petit::FishingFunnel outer{};
    {
        petit::ScopedFishingFunnelBinding bind_outer(&outer, "coastal");
        EXPECT_TRUE(petit::active_fishing_funnel() == &outer);
        EXPECT_EQ(petit::active_fishing_algo(), "coastal");
        petit::active_fishing_funnel()->record_stage_ms(petit::FunnelStage::PatrolNav, 420.0);
        petit::active_fishing_funnel()->record_stage_ms(petit::FunnelStage::FindFish, 3100.0);
        petit::active_fishing_funnel()->record_stage_ms(petit::FunnelStage::AlignApproach, 680.0);
        petit::active_fishing_funnel()->record_stage_ms(petit::FunnelStage::AimFirstLocate, 540.0);
        petit::active_fishing_funnel()->record_stage_ms(petit::FunnelStage::AimSecondVerify, 390.0);

        petit::FishingFunnel inner{};
        {
            petit::ScopedFishingFunnelBinding bind_inner(&inner, "pond");
            EXPECT_TRUE(petit::active_fishing_funnel() == &inner);
            EXPECT_EQ(petit::active_fishing_algo(), "pond");
            petit::active_fishing_funnel()->record_stage_ms(petit::FunnelStage::AimSecondVerify, 120.0);
        }
        EXPECT_TRUE(petit::active_fishing_funnel() == &outer);
        EXPECT_EQ(petit::active_fishing_algo(), "coastal");
        EXPECT_EQ(inner.stage_stats(petit::FunnelStage::AimSecondVerify).count, 1ULL);
    }
    EXPECT_TRUE(petit::active_fishing_funnel() == nullptr);
    EXPECT_EQ(petit::active_fishing_algo(), "unknown");

    EXPECT_EQ(outer.stage_stats(petit::FunnelStage::PatrolNav).count, 1ULL);
    EXPECT_EQ(outer.stage_stats(petit::FunnelStage::FindFish).count, 1ULL);
    EXPECT_EQ(outer.stage_stats(petit::FunnelStage::AlignApproach).count, 1ULL);
    EXPECT_EQ(outer.stage_stats(petit::FunnelStage::AimFirstLocate).count, 1ULL);
    EXPECT_EQ(outer.stage_stats(petit::FunnelStage::AimSecondVerify).count, 1ULL);

    const std::string summary = outer.format_summary_cn(60.0);
    EXPECT_TRUE(summary.find("寻路") != std::string::npos);
    EXPECT_TRUE(summary.find("找鱼") != std::string::npos);
    EXPECT_TRUE(summary.find("对准靠岸") != std::string::npos);
    EXPECT_TRUE(summary.find("1次定位") != std::string::npos);
    EXPECT_TRUE(summary.find("2次定位") != std::string::npos);
}

// 5. #546 打开/关闭失败保护（禁止盲点关闭误触背包、未回主世界绝不标当日完成）+ 可选移动端实机采图离线回放。
PETIT_TEST(HudScheduledFootprintsGuardAndRealMobileCaptureReplay) {
    petit::CoordMapper mapper(1280, 720);

    // 5a. 定点触发但手册未打开（open_failed）：停留在主世界 HUD 时严禁盲点右上关闭按钮，且绝不标记当日完成。
    {
        RecordingClock clk;
        clk.t = 100.0;
        RecordingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::Image world_hud(1280, 720, 3);
        world_hud.fill_bgr(110, 150, 120);
        LambdaFrameSource frames{[&](int) { return world_hud.clone(); }};
        LambdaOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 始终留在主世界 HUD（「星湾」+ 右上「络米足迹」入口）
            if (roi.x >= 800 && roi.y <= 40) {
                return {{"星湾", {1050, 40, 50, 24}, 0.99}, {"络米足迹", {1160, 52, 70, 24}, 0.99}};
            }
            return {};
        }};
        petit::VisionBundle vb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::FootprintsScheduleConfig scfg{};
        scfg.trigger_mode = petit::FootprintsTriggerMode::Scheduled;
        scfg.schedule_time = "05:50";
        scfg.scope = petit::FootprintsScope::DailyOnly;
        petit::detail::HudFootprintsClaimState state{};
        state.configure_scheduler(scfg, 0.0);
        const petit::WallLocalTime due{2026, 12, 15, 5, 50, 0};

        const auto out = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_hud.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due);
        EXPECT_TRUE(out.triggered);
        EXPECT_FALSE(out.opened);
        EXPECT_TRUE(out.returned_to_hud);
        EXPECT_EQ(out.reason, std::string("open_failed"));
        EXPECT_FALSE(state.scheduler.is_scheduled_done_today());
        EXPECT_EQ(state.scheduler.scheduled_failure_count(), 1);
        // 仅点过一次右上「络米足迹」入口，严禁追加盲点 close_button（避免误点主世界背包）。
        EXPECT_EQ(tb.clicks.size(), 1U);
    }

    // 5b. 打开手册成功但关闭后始终未确认回主世界 HUD（close_failed）：returned_to_hud=false 且不标当日完成。
    {
        RecordingClock clk;
        clk.t = 100.0;
        RecordingTouch tb;
        bool entered_handbook = false;
        tb.on_click = [&](int x, int y) {
            if (!entered_handbook && x >= 1100 && y <= 100) {
                entered_handbook = true;
            }
        };
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image world_hud(1280, 720, 3);
        const petit::Image daily_empty = make_daily_page_frame(false, false, false);
        LambdaFrameSource frames{[&](int) {
            return entered_handbook ? daily_empty.clone() : world_hud.clone();
        }};
        LambdaOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (!entered_handbook) {
                if (roi.x >= 800 && roi.y <= 40) {
                    return {{"星湾", {1050, 40, 50, 24}, 0.99}, {"络米足迹", {1160, 52, 70, 24}, 0.99}};
                }
                return {};
            }
            // 进入后始终卡在足迹手册，永不返回主世界 HUD
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) {
                return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            }
            if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) {
                return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
            }
            return {};
        }};
        petit::VisionBundle vb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::FootprintsScheduleConfig scfg{};
        scfg.trigger_mode = petit::FootprintsTriggerMode::Scheduled;
        scfg.schedule_time = "05:50";
        scfg.scope = petit::FootprintsScope::DailyOnly;
        petit::detail::HudFootprintsClaimState state{};
        state.configure_scheduler(scfg, 0.0);
        const petit::WallLocalTime due{2026, 12, 15, 5, 50, 0};

        const auto out = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_hud.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due);
        EXPECT_TRUE(out.triggered);
        EXPECT_TRUE(out.opened);
        EXPECT_FALSE(out.returned_to_hud);
        EXPECT_EQ(out.reason, std::string("close_failed"));
        EXPECT_FALSE(state.scheduler.is_scheduled_done_today());
        EXPECT_EQ(state.scheduler.scheduled_failure_count(), 1);
    }

    // 5c. 可选移动端实机采图回放（通过 PETIT_FOOTPRINTS_CAPTURE_DIR 启用，未设置时跳过保持离线可复现）。
    if (const char* cap_dir_env = std::getenv("PETIT_FOOTPRINTS_CAPTURE_DIR");
        cap_dir_env != nullptr && cap_dir_env[0] != '\0') {
        const std::filesystem::path dir(cap_dir_env);
        auto load_img = [&](const char* name) -> petit::Image {
            auto r = petit::load_png_file(dir / name);
            EXPECT_TRUE(r.ok());
            return std::move(r.value);
        };
        const petit::Image fp02 = load_img("fp_02_open_default.png");
        const petit::Image fp03 = load_img("fp_03_tab_daily_before.png");
        const petit::Image fp03b = load_img("fp_03b_tab_daily_settled.png");
        const petit::Image fp04b = load_img("fp_04b_achieve_claimable_before.png");
        const petit::Image fp05 = load_img("fp_05_daily_reward_popup.png");
        const petit::Image fp06 = load_img("fp_06_daily_after.png");
        const petit::Image fp08 = load_img("fp_08_achieve_after.png");

        petit::CoordMapper real_mapper(fp02.width(), fp02.height());
        const double rs = real_mapper.scale();
        const petit::Rect perm_roi = petit::detail::map_720(real_mapper, 242, 6, 38, 38);
        const petit::Rect daily_roi = petit::detail::map_720(real_mapper, 467, 6, 38, 38);
        const petit::Rect reward_roi = petit::detail::map_720(real_mapper, 830, 385, 425, 265);
        const petit::Rect cards_roi = petit::detail::map_720(real_mapper, 218, 95, 1020, 600);
        petit::ClaimVision cv;

        // fp_02：常驻选中亮黄胶囊，两页签均有角标
        EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp02.view(), perm_roi, rs));
        EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp02.view(), daily_roi, rs));

        // fp_03（灌注中未就绪）vs fp_03b（灌注完成双重就绪）
        EXPECT_FALSE(cv.inspect_daily_reward_ready(fp03.view(), reward_roi, rs, 0.56).is_ready());
        const auto st_3b = cv.inspect_daily_reward_ready(fp03b.view(), reward_roi, rs, 0.56);
        EXPECT_TRUE(st_3b.is_ready());
        EXPECT_TRUE(st_3b.has_gift_badge);
        EXPECT_TRUE(st_3b.has_yellow_bubble);
        EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp03b.view(), perm_roi, rs));
        EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp03b.view(), daily_roi, rs));

        // fp_05 / fp_06：每日已领取后双重就绪清空，每日选中亮黄胶囊角标 0 误检，常驻角标仍在
        EXPECT_FALSE(cv.inspect_daily_reward_ready(fp05.view(), reward_roi, rs, 0.56).is_ready());
        EXPECT_FALSE(cv.inspect_daily_reward_ready(fp06.view(), reward_roi, rs, 0.56).is_ready());
        EXPECT_FALSE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp05.view(), daily_roi, rs));
        EXPECT_FALSE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp06.view(), daily_roi, rs));
        EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp06.view(), perm_roi, rs));
        EXPECT_FALSE(petit::ClaimVision::is_daily_footprints_settled(fp03.view(), fp03b.view(), real_mapper));
        EXPECT_TRUE(petit::ClaimVision::is_daily_footprints_settled(fp06.view(), fp06.view(), real_mapper));

        // fp_04b（常驻黄卡可领）vs fp_08（常驻领后两页签角标清零且无黄卡）
        EXPECT_TRUE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp04b.view(), perm_roi, rs));
        EXPECT_FALSE(petit::ClaimVision::find_footprints_yellow_cards(fp04b.view(), cards_roi, rs).empty());
        EXPECT_FALSE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp08.view(), perm_roi, rs));
        EXPECT_FALSE(petit::ClaimVision::has_footprints_tab_gift_badge(&cv, fp08.view(), daily_roi, rs));
        EXPECT_TRUE(petit::ClaimVision::find_footprints_yellow_cards(fp08.view(), cards_roi, rs).empty());
    }
}

// 6. 审计回归：定点钓鱼 PatrolGap / patrol_gap_only 闭环 + 定时零触控 entry_not_found 不误杀且冷却重试。
PETIT_TEST(FixedFishingPatrolGapOnlyAndZeroTouchEntryNotFoundRetry) {
    petit::CoordMapper mapper(1280, 720);

    // 6a. PetitFixedFishing 在 patrol_gap_only 下：首轮 Startup 拒放 -> 首竿空竿/等待后空闲空窗触发 PatrolGap 并成功领取。
    {
        class SimpleHudProbe final : public petit::IHudProbe {
        public:
            bool* idle_flag = nullptr;
            bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override {
                return idle_flag != nullptr && *idle_flag;
            }
            bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        };

        RecordingClock clk;
        bool hud_idle = true;
        int fp_phase = 0; // 0=主世界含足迹角标, 1=已入每日页待领, 2=每日已领清待关, 3=已领回主世界无角标
        int cast_downs = 0;
        double last_cast_down_t = -1e9;
        int casts_when_fp_opened = -1;
        class CastAwareTouch final : public petit::ITouchBackend {
        public:
            int* downs = nullptr;
            bool* idle = nullptr;
            RecordingClock* clk_ref = nullptr;
            double* cast_t = nullptr;
            std::function<void(int, int)> on_click;
            bool touch_down(int, int, int, int) override {
                if (downs) ++(*downs);
                if (idle) *idle = false;
                if (clk_ref && cast_t) *cast_t = clk_ref->now_s();
                return true;
            }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                if (on_click) on_click(x, y);
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } touch_be;
        touch_be.downs = &cast_downs;
        touch_be.idle = &hud_idle;
        touch_be.clk_ref = &clk;
        touch_be.cast_t = &last_cast_down_t;
        touch_be.on_click = [&](int x, int y) {
            if (fp_phase == 0 && x >= 1060 && y <= 100) {
                casts_when_fp_opened = cast_downs;
                fp_phase = 1;
            } else if (fp_phase == 1 && x >= 1040 && x <= 1245 && y >= 420 && y <= 570) {
                fp_phase = 2;
            } else if (fp_phase == 2 && x >= 1150 && y <= 100) {
                fp_phase = 3;
            }
        };
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        SimpleHudProbe hud_probe;
        hud_probe.idle_flag = &hud_idle;
        petit::BiteDetector bite;

        petit::Image world_with_badge(1280, 720, 3);
        world_with_badge.fill_bgr(110, 150, 120);
        // 主世界右上络米足迹角标（Anchor::TopRight, -138, 6, 40, 36 -> [1142, 6, 40, 36]）
        world_with_badge.fill_rect_bgr({1146, 10, 24, 24}, 45, 115, 245);
        world_with_badge.fill_rect_bgr({1153, 15, 10, 14}, 246, 246, 246);

        petit::Image world_no_badge(1280, 720, 3);
        world_no_badge.fill_bgr(110, 150, 120);
        const petit::Image daily_ready = make_daily_page_frame(true, true, true);
        const petit::Image daily_clear = make_daily_page_frame(false, false, false);

        LambdaFrameSource frames{[&](int) {
            if (fp_phase == 1) return daily_ready.clone();
            if (fp_phase == 2) return daily_clear.clone();
            if (!hud_idle && (clk.now_s() - last_cast_down_t) >= 3.5) {
                hud_idle = true;
            }
            return (fp_phase == 0) ? world_with_badge.clone() : world_no_badge.clone();
        }};
        LambdaOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (fp_phase == 1 || fp_phase == 2) {
                if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) {
                    return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
                }
                if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) {
                    return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
                }
                return {};
            }
            // 主世界右上 HUD 与角标下文字
            if (roi.x >= 800 && roi.y <= 100) {
                return {{"星湾", {1050, 40, 50, 24}, 0.99}, {"络米足迹", {1132, 48, 60, 24}, 0.99}};
            }
            return {};
        }};

        petit::VisionBundle vb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;
        ctx.hud_probe = &hud_probe;
        ctx.bite = &bite;

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 2;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.bite_timeout_s = 3.5;
        cfg.auto_claim_footprints = true;
        cfg.footprints_schedule.trigger_mode = petit::FootprintsTriggerMode::Realtime;
        cfg.footprints_schedule.idle_policy = petit::FootprintsIdlePolicy::PatrolGapOnly;
        cfg.footprints_schedule.scope = petit::FootprintsScope::DailyOnly;

        const auto res = petit::run_fixed_fishing(ctx, cfg);
        EXPECT_EQ(res.casts_attempted, 2);
        EXPECT_EQ(res.footprints_claimed, 1);
        EXPECT_EQ(casts_when_fp_opened, 1); // 首轮 Startup 被 PatrolGapOnly 拦截，空竿回空闲后 PatrolGap 精准触发
        EXPECT_TRUE(res.reason != petit::FishingStopReason::Stopped);
    }

    // 6b. 定时兜底单帧 OCR 抖动（entry_not_found）：零触屏、不设 triggered/不误杀钓鱼、记失败冷却 120s 后成功重试。
    {
        RecordingClock clk;
        clk.t = 100.0;
        int phase = 0; // 0=单帧抖动无OCR, 1=恢复主世界有入口, 2=进入每日页待领, 3=每日已领清待关, 4=已关回主世界
        RecordingTouch tb;
        tb.on_click = [&](int x, int y) {
            if (phase == 1 && x >= 1060 && y <= 100) {
                phase = 2;
            } else if (phase == 2 && x >= 1040 && x <= 1245 && y >= 420 && y <= 570) {
                phase = 3;
            } else if (phase == 3 && x >= 1150 && y <= 100) {
                phase = 4;
            }
        };
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::Image world_hud(1280, 720, 3);
        world_hud.fill_bgr(110, 150, 120);
        const petit::Image daily_ready = make_daily_page_frame(true, true, true);
        const petit::Image daily_clear = make_daily_page_frame(false, false, false);

        LambdaFrameSource frames{[&](int) {
            if (phase == 2) return daily_ready.clone();
            if (phase == 3) return daily_clear.clone();
            return world_hud.clone();
        }};
        LambdaOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (phase == 0) return {}; // 模拟单帧模糊/反光导致右上角 OCR 全空
            if (phase == 1 || phase == 4) {
                if (roi.x >= 800 && roi.y <= 40) {
                    return {{"星湾", {1050, 40, 50, 24}, 0.99}, {"络米足迹", {1160, 52, 70, 24}, 0.99}};
                }
                return {};
            }
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) {
                return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            }
            if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) {
                return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
            }
            return {};
        }};
        petit::VisionBundle vb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::FootprintsScheduleConfig scfg{};
        scfg.trigger_mode = petit::FootprintsTriggerMode::Scheduled;
        scfg.schedule_time = "05:50";
        scfg.scheduled_max_retries = 2;
        scfg.scheduled_retry_cooldown_s = 120.0;
        scfg.scope = petit::FootprintsScope::DailyOnly;
        petit::detail::HudFootprintsClaimState state{};
        state.configure_scheduler(scfg, 0.0);
        const petit::WallLocalTime due{2026, 12, 15, 5, 50, 0};

        // 第 1 次（模糊帧）：零点击、triggered=false、returned_to_hud=true（绝不强杀挂机钓鱼）、计 1 次失败并退避 120s
        const auto miss = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_hud.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due);
        EXPECT_FALSE(miss.triggered);
        EXPECT_FALSE(miss.opened);
        EXPECT_TRUE(miss.returned_to_hud);
        EXPECT_EQ(miss.reason, std::string("entry_not_found"));
        EXPECT_EQ(tb.clicks.size(), 0U);
        EXPECT_FALSE(state.scheduler.is_scheduled_done_today());
        EXPECT_EQ(state.scheduler.scheduled_failure_count(), 1);

        // 冷却期内（+50s < 120s）：保持退避不轰炸
        clk.t = 150.0;
        phase = 1;
        const auto cooling = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_hud.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due);
        EXPECT_FALSE(cooling.triggered);
        EXPECT_EQ(cooling.reason, std::string("retry_cooldown"));
        EXPECT_EQ(tb.clicks.size(), 0U);

        // 冷却结束后（+125s >= 120s）：自动重试成功领取并标记本日完成
        clk.t = 225.0;
        const auto retry_ok = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_hud.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due);
        EXPECT_TRUE(retry_ok.triggered);
        EXPECT_TRUE(retry_ok.opened);
        EXPECT_TRUE(retry_ok.returned_to_hud);
        EXPECT_EQ(retry_ok.claimed, 1);
        EXPECT_TRUE(state.scheduler.is_scheduled_done_today());
        EXPECT_EQ(state.scheduler.scheduled_failure_count(), 0);
    }
}

// 7. #1514：星订单整点优先窗口有界（派发竞态保护/4..38s 查单窗/取消与超时释放）+ 足迹暂缓让路与返回巡逻补领。
PETIT_TEST(Pr1514StarOrderPriorityBoundedAndFootprintsDeferredResume) {
    namespace fs = std::filesystem;

    // 7a. StarOrderPatrolGate 邮箱与窗口边界测试（对应上游 test_priority_is_bounded_and_released_on_cancel_or_timeout）。
    const fs::path tmp_dir = fs::temp_directory_path() / "petit_pr1514_star_order_test";
    std::error_code ec;
    fs::remove_all(tmp_dir, ec);
    fs::create_directories(tmp_dir, ec);
    struct DirCleanup {
        fs::path p;
        ~DirCleanup() {
            std::error_code e;
            std::filesystem::remove_all(p, e);
        }
    } cleanup{tmp_dir};

    auto write_ascii = [](const fs::path& p, std::string_view s) {
        std::ofstream ofs(p, std::ios::binary | std::ios::trunc);
        ofs.write(s.data(), static_cast<std::streamsize>(s.size()));
    };

    EXPECT_TRUE(petit::active_star_order_patrol() == nullptr);
    petit::StarOrderPatrolGate gate{};
    gate.owner = "ocean";
    gate.mailbox_dir = tmp_dir;

    {
        petit::ScopedStarOrderPatrol scope(&gate);
        EXPECT_TRUE(petit::active_star_order_patrol() == &gate);
        // 整点第 1 秒内（3600.2s）：派发竞态保护窗内默认让路足迹。
        EXPECT_TRUE(gate.precedes_footprints(3600.2));
        // 超过第 1 秒且无请求文件（3601.0s）：静默不让路。
        EXPECT_FALSE(gate.precedes_footprints(3601.0));
        // 写入过时小时请求（hour=0 vs current hour=1）：拒绝。
        write_ascii(tmp_dir / "patrol", "ocean");
        write_ascii(tmp_dir / "ocean", "0");
        EXPECT_FALSE(gate.precedes_footprints(3601.0));
        // 写入当前小时请求（hour=1）：precedes_footprints 为 true，但未满 4s 刷新期 pending 为 false。
        write_ascii(tmp_dir / "ocean", "1");
        EXPECT_TRUE(gate.precedes_footprints(3601.0));
        EXPECT_FALSE(gate.pending(3601.0));
        // 到达 4s 窗口：precedes_footprints 与 pending 均为 true；pending 消耗 1s 节流但 precedes_footprints 不受影响。
        EXPECT_TRUE(gate.precedes_footprints(3604.0));
        EXPECT_TRUE(gate.pending(3604.0));
        EXPECT_FALSE(gate.pending(3604.5));
        EXPECT_TRUE(gate.precedes_footprints(3604.5));
        // 删除请求文件（取消）：立即释放让路。
        fs::remove(tmp_dir / "ocean", ec);
        EXPECT_FALSE(gate.precedes_footprints(3605.0));
        // 重新写入请求但到达 38s 上限或半点（5400s）：释放让路。
        write_ascii(tmp_dir / "ocean", "1");
        EXPECT_FALSE(gate.precedes_footprints(3638.0));
        EXPECT_FALSE(gate.precedes_footprints(5400.0));
    }
    EXPECT_TRUE(petit::active_star_order_patrol() == nullptr);

    // 7b. Periodic / Scheduled / Realtime 三模式：有星订单请求时在角标与 OCR 前暂缓（order_pending），
    //     零尝试、零触控、不耗槽位；查单完成后 is_hud_footprints_claim_due 立即就绪并补领清零。
    petit::CoordMapper mapper(1280, 720);
    petit::Image world_with_badge(1280, 720, 3);
    world_with_badge.fill_bgr(110, 150, 120);
    world_with_badge.fill_rect_bgr({1146, 10, 24, 24}, 45, 115, 245);
    world_with_badge.fill_rect_bgr({1153, 15, 10, 14}, 246, 246, 246);
    const petit::Image daily_ready = make_daily_page_frame(true, true, true);
    const petit::Image daily_clear = make_daily_page_frame(false, false, false);

    for (const petit::FootprintsTriggerMode mode : {
             petit::FootprintsTriggerMode::Periodic,
             petit::FootprintsTriggerMode::Scheduled,
             petit::FootprintsTriggerMode::Realtime,
         }) {
        double epoch_now = 3602.0; // hour=1, elapsed=2s
        petit::StarOrderPatrolGate mode_gate{};
        mode_gate.owner = "pond";
        mode_gate.request_probe = [](std::string_view owner, std::int64_t hour) {
            return owner == "pond" && hour == 1;
        };
        petit::ScopedStarOrderPatrol scope(&mode_gate);

        RecordingClock clk;
        clk.t = 100.0;
        int phase = 0; // 0=主世界, 1=每日页待领, 2=每日已领待关, 3=回主世界
        int ocr_calls = 0;
        RecordingTouch tb;
        tb.on_click = [&](int x, int y) {
            if (phase == 0 && x >= 1060 && y <= 100) {
                phase = 1;
            } else if (phase == 1 && x >= 1040 && x <= 1245 && y >= 420 && y <= 570) {
                phase = 2;
            } else if (phase == 2 && x >= 1150 && y <= 100) {
                phase = 3;
            }
        };
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        LambdaFrameSource frames{[&](int) {
            if (phase == 1) return daily_ready.clone();
            if (phase == 2) return daily_clear.clone();
            return world_with_badge.clone();
        }};
        LambdaOcr ocr{[&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            ++ocr_calls;
            if (phase == 0 || phase == 3) {
                if (roi.x >= 800 && roi.y <= 100) {
                    return {{"星湾", {1050, 40, 50, 24}, 0.99}, {"络米足迹", {1132, 48, 60, 24}, 0.99}};
                }
                return {};
            }
            if (roi.x <= 40 && roi.y <= 30 && roi.w <= 300) {
                return {{"足迹手册", {100, 32, 90, 28}, 0.99}};
            }
            if (roi.y >= 80 && roi.y <= 110 && roi.w >= 800) {
                return {{"今日已走过星球 1圈", {680, 120, 180, 28}, 0.99}};
            }
            return {};
        }};
        petit::VisionBundle vb;
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.vision = &vb;

        petit::FootprintsScheduleConfig scfg{};
        scfg.trigger_mode = mode;
        scfg.periodic_interval_minutes = 60;
        scfg.schedule_time = "09:00";
        scfg.scope = petit::FootprintsScope::DailyOnly;

        petit::detail::HudFootprintsClaimState state{};
        state.configure_scheduler(scfg, 0.0);
        state.epoch_now_fn = [&]() { return epoch_now; };
        const petit::WallLocalTime start_wall{2026, 12, 23, 8, 56, 0};
        state.scheduler.anchor_periodic_start(start_wall);
        const petit::WallLocalTime due_wall{2026, 12, 23, 9, 0, 2};

        // 第 1 次（3602s，星订单请求待办）：返回 order_pending，零 OCR/零点击/零尝试。
        const auto d1 = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_with_badge.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due_wall);
        EXPECT_FALSE(d1.triggered);
        EXPECT_EQ(d1.reason, std::string("order_pending"));
        EXPECT_TRUE(state.order_deferred);
        EXPECT_EQ(state.attempts, 0);
        EXPECT_EQ(ocr_calls, 0);
        EXPECT_EQ(tb.clicks.size(), 0U);

        // 第 2 次（3614s，pending 节流中）：依旧让路 order_pending，不提前消耗任何状态。
        epoch_now = 3614.0;
        mode_gate.retry_until_s = 3618.0;
        const auto d2 = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_with_badge.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due_wall);
        EXPECT_FALSE(d2.triggered);
        EXPECT_EQ(d2.reason, std::string("order_pending"));
        EXPECT_EQ(state.attempts, 0);
        EXPECT_EQ(ocr_calls, 0);

        // 星订单查单完成（mark_done(1)）：is_hud_footprints_claim_due 立即返回 true 并成功补领 1 项。
        mode_gate.mark_done(1);
        EXPECT_TRUE(petit::detail::is_hud_footprints_claim_due(
            state, clk.now_s(), due_wall, petit::FootprintsBoundaryKind::PatrolGap));
        const auto resumed = petit::detail::maybe_claim_hud_footprints_scheduled(
            ctx, world_with_badge.view(), state, petit::FootprintsBoundaryKind::PatrolGap, &due_wall);
        EXPECT_TRUE(resumed.triggered);
        EXPECT_TRUE(resumed.opened);
        EXPECT_TRUE(resumed.returned_to_hud);
        EXPECT_EQ(resumed.claimed, 1);
        EXPECT_FALSE(state.order_deferred);
        EXPECT_FALSE(state.resume_realtime_after_order);
        EXPECT_FALSE(petit::detail::is_hud_footprints_claim_due(
            state, clk.now_s(), due_wall, petit::FootprintsBoundaryKind::PatrolGap));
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
