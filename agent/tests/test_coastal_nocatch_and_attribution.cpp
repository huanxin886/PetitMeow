#include "test_framework.hpp"

#include <cmath>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/route_metrics.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"

namespace {

class NcFakeClock final : public petit::IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
    void advance(double s) {
        if (s > 0.0) t += s;
    }
};

class NcMockTouch final : public petit::ITouchBackend {
public:
    std::function<void(int, int)> on_down;
    std::function<void(int, int)> on_click;
    std::vector<petit::Point> clicks;
    int downs = 0;

    bool touch_down(int, int x, int y, int) override {
        ++downs;
        if (on_down) on_down(x, y);
        return true;
    }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class NcScriptFrames final : public petit::IFrameSource {
public:
    explicit NcScriptFrames(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    std::function<petit::Image(int)> fn;
    int calls = 0;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(calls++));
    }
};

class NcScriptOcr final : public petit::IOcrProvider {
public:
    explicit NcScriptOcr(std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> f)
        : fn(std::move(f)) {}
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn ? fn(frame, roi) : std::vector<petit::OcrHit>{};
    }
};

class NcHudProbe final : public petit::IHudProbe {
public:
    std::function<bool(const petit::ImageView&)> idle_fn;
    std::function<bool(const petit::ImageView&)> rod_fn;

    bool is_idle_hud(const petit::ImageView& frame, const petit::CoordMapper&) override {
        return idle_fn ? idle_fn(frame) : true;
    }
    bool is_rod_equipped(const petit::ImageView& frame, const petit::CoordMapper&) override {
        return rod_fn ? rod_fn(frame) : true;
    }
};

petit::Image make_pure_grass_frame(int w = 1280, int h = 720) {
    petit::Image img(w, h, 3);
    img.fill_bgr(45, 165, 55);
    return img;
}

petit::Image make_coastal_ocean_frame(bool with_fish = false, int scroll_idx = 0, int w = 1280, int h = 720) {
    petit::Image img(w, h, 3);
    img.fill_bgr(120, 175, 200);
    if (scroll_idx > 0) {
        // 沙滩侧添加纵向滚动纹理，模拟正常前推巡海光流，避免合成静态帧误触发卡死掉头。
        const int phase = (scroll_idx * 37) % 120;
        for (int y = phase; y < h; y += 120) {
            const int bh = std::min(40, h - y);
            img.fill_rect_bgr({620, y, w - 660, bh}, 145, 195, 220);
        }
    }
    // 左侧开阔深海（x=0..560）
    img.fill_rect_bgr({0, 80, 560, h - 120}, 195, 125, 18);
    if (with_fish) {
        // 深海中放置可见鱼影
        img.fill_rect_bgr({250, 290, 44, 24}, 125, 48, 10);
    }
    return img;
}

petit::Image make_black_loading_frame(int w = 1280, int h = 720) {
    petit::Image img(w, h, 3);
    img.fill_bgr(5, 5, 5);
    return img;
}

bool rects_overlap(const petit::Rect& a, const petit::Rect& b) {
    return a.x < b.right() && b.x < a.right() && a.y < b.bottom() && b.y < a.bottom();
}

std::optional<petit::JsonValue> find_session_end_metric(const std::vector<std::string>& logs) {
    constexpr std::string_view kPrefix = "@@PETIT:METRIC@@ ";
    for (auto it = logs.rbegin(); it != logs.rend(); ++it) {
        if (it->rfind(kPrefix, 0) != 0) continue;
        const auto parsed = petit::parse_json(std::string_view(*it).substr(kPrefix.size()));
        if (!parsed.ok() || !parsed.value.is_object()) continue;
        const auto* phase = parsed.value.find("phase");
        if (phase != nullptr && phase->as_string() == "fish_session_end") {
            return parsed.value;
        }
    }
    return std::nullopt;
}

} // namespace

// 1. no_catch_stop_minutes 配置解析、S1 严格校验、patrol_only 豁免与 16 键黄金哈希不变性。
PETIT_TEST(CoastalNoCatchConfigParsingValidationAndGoldenHashUnchanged) {
    const petit::PatrolFishingConfig def{};
    EXPECT_EQ(def.no_catch_stop_minutes, 5);
    EXPECT_EQ(def.effective_no_catch_stop_seconds(), 300);

    // 0 关闭；patrol_only=true 强制禁用无鱼获停止。
    const auto zero_cfg = petit::PatrolFishingConfig::from_json(R"({"no_catch_stop_minutes":0})");
    EXPECT_EQ(zero_cfg.no_catch_stop_minutes, 0);
    EXPECT_EQ(zero_cfg.effective_no_catch_stop_seconds(), 0);

    const auto po_cfg = petit::PatrolFishingConfig::from_json(R"({"patrol_only":true,"no_catch_stop_minutes":5})");
    EXPECT_EQ(po_cfg.no_catch_stop_minutes, 5);
    EXPECT_EQ(po_cfg.effective_no_catch_stop_seconds(), 0);

    // S1 校验接受实用档位 0/3/5/8/10/15，且 16 键黄金哈希零漂移。
    const std::string base_json =
        R"({"patrol_only":true,"use_map":false,"use_cached_map":true,"auto_nav_to_coast":true,"auto_claim_footprints":true,"max_catches":100,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"custom_stop":false})";
    const auto base_val = petit::parse_and_validate_patrol_fishing_config(base_json);
    EXPECT_TRUE(base_val.ok);
    EXPECT_EQ(base_val.semantic_hash,
              std::string("06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679"));

    for (int mins : {0, 3, 5, 8, 10, 15, 999}) {
        const std::string with_nc =
            R"({"patrol_only":true,"use_map":false,"use_cached_map":true,"auto_nav_to_coast":true,"auto_claim_footprints":true,"max_catches":100,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"custom_stop":false,"no_catch_stop_minutes":)" +
            std::to_string(mins) + "}";
        const auto v = petit::parse_and_validate_patrol_fishing_config(with_nc);
        EXPECT_TRUE(v.ok);
        EXPECT_EQ(v.config.no_catch_stop_minutes, mins);
        EXPECT_EQ(v.semantic_hash, base_val.semantic_hash);
    }

    // 非法类型与越界必须硬拒绝。
    const auto bad_str = petit::parse_and_validate_patrol_fishing_config(R"({"no_catch_stop_minutes":"5"})");
    EXPECT_FALSE(bad_str.ok);
    EXPECT_EQ(bad_str.reject_code, std::string("CONFIG_TYPE_MISMATCH"));

    const auto bad_bool = petit::parse_and_validate_patrol_fishing_config(R"({"no_catch_stop_minutes":true})");
    EXPECT_FALSE(bad_bool.ok);
    EXPECT_EQ(bad_bool.reject_code, std::string("CONFIG_TYPE_MISMATCH"));

    const auto bad_float = petit::parse_and_validate_patrol_fishing_config(R"({"no_catch_stop_minutes":5.5})");
    EXPECT_FALSE(bad_float.ok);
    EXPECT_EQ(bad_float.reject_code, std::string("CONFIG_TYPE_MISMATCH"));

    const auto bad_neg = petit::parse_and_validate_patrol_fishing_config(R"({"no_catch_stop_minutes":-1})");
    EXPECT_FALSE(bad_neg.ok);
    EXPECT_EQ(bad_neg.reject_code, std::string("CONFIG_OUT_OF_RANGE"));

    const auto bad_hi = petit::parse_and_validate_patrol_fishing_config(R"({"no_catch_stop_minutes":1000})");
    EXPECT_FALSE(bad_hi.ok);
    EXPECT_EQ(bad_hi.reject_code, std::string("CONFIG_OUT_OF_RANGE"));
}

// 2. CoastalNoCatchTimer 精准剔除暂停、加载、脱卡与重连耗时，且无重叠双扣。
PETIT_TEST(CoastalNoCatchTimerExcludesPauseLoadingUnstuckReconnectAndResetsOnlyOnCatch) {
    NcFakeClock clk;
    petit::CoastalNoCatchTimer timer;
    timer.start(clk.now_s(), 300.0);
    EXPECT_TRUE(timer.enabled());
    EXPECT_FALSE(timer.expired(clk.now_s()));

    // 活跃推进 120s
    clk.advance(120.0);
    EXPECT_NEAR(timer.elapsed_s(clk.now_s()), 120.0, 1e-6);
    EXPECT_FALSE(timer.expired(clk.now_s()));

    // 嵌套暂停作用域 60s（外层 60s 内含 30s 嵌套暂停，同时叠入外部 paused_total=60s 不重复扣减）
    {
        auto outer = timer.pause_scope(&clk);
        clk.advance(15.0);
        {
            auto inner = timer.pause_scope(&clk);
            clk.advance(30.0);
        }
        clk.advance(15.0);
        timer.sync_external_paused_total(60.0);
    }
    EXPECT_NEAR(timer.excluded_s(clk.now_s()), 60.0, 1e-6);
    EXPECT_NEAR(timer.elapsed_s(clk.now_s()), 120.0, 1e-6);

    // 模拟外部脱卡 + 重连累计暂停新增 135s（总外部暂停 60 -> 195s）
    clk.advance(135.0);
    timer.sync_external_paused_total(195.0);
    EXPECT_NEAR(timer.elapsed_s(clk.now_s()), 120.0, 1e-6);
    EXPECT_FALSE(timer.expired(clk.now_s()));

    // 模拟加载黑屏扣减 50s
    clk.advance(50.0);
    timer.deduct(50.0);
    EXPECT_NEAR(timer.elapsed_s(clk.now_s()), 120.0, 1e-6);
    EXPECT_FALSE(timer.expired(clk.now_s()));

    // 再活跃推进 179s -> 299s 未到期；再推进 1s -> 300s 精确到期
    clk.advance(179.0);
    EXPECT_NEAR(timer.elapsed_s(clk.now_s()), 299.0, 1e-6);
    EXPECT_FALSE(timer.expired(clk.now_s()));

    clk.advance(1.0);
    EXPECT_NEAR(timer.elapsed_s(clk.now_s()), 300.0, 1e-6);
    EXPECT_TRUE(timer.expired(clk.now_s()));

    // 确认钓获后 reset 清零有效计时与排除量
    timer.reset(clk.now_s());
    EXPECT_NEAR(timer.elapsed_s(clk.now_s()), 0.0, 1e-6);
    EXPECT_FALSE(timer.expired(clk.now_s()));
}

// 3. 海岸巡逻无鱼获超时安全收竿退出 + 发现鱼影/空竿不重置 + 加载耗时自动剔除 + 0/patrol_only 豁免。
PETIT_TEST(CoastalNoCatchTimeoutStopsSafelyExcludesLoadingAndEmitsAttributedMetric) {
    // 3a. 开启 1 分钟无鱼获停止，发现鱼影并空竿超时（未上鱼）不重置计时，满 60s 有效耗时安全中断并写 no_catch_timeout。
    {
        NcFakeClock clk;
        NcMockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        petit::BiteDetector bite; // 无模板 -> 走等咬超时（空竿，不重置无鱼获计时）
        NcHudProbe hud;
        std::vector<std::string> logs;

        NcScriptFrames frames{[&](int idx) {
            clk.advance(2.5);
            return make_coastal_ocean_frame(/*with_fish=*/(idx % 4 == 0));
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.bite = &bite;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 5.0;
        cfg.no_catch_stop_minutes = 1;
        cfg.bite_timeout_s = 1.0;
        cfg.use_onnx = false;
        cfg.use_map = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.enable_visit_unstuck = false;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("NO_CATCH_TIMEOUT"));
        EXPECT_EQ(res.interrupt_reason, std::string("no_catch_timeout"));
        EXPECT_TRUE(res.fish_sighted >= 1);
        EXPECT_TRUE(res.casts_attempted >= 1);
        EXPECT_EQ(res.total_catches, 0);
        EXPECT_EQ(guard.active_count(), 0);

        const auto end_m = find_session_end_metric(logs);
        EXPECT_TRUE(end_m.has_value());
        EXPECT_EQ(end_m->find("status")->as_string(), std::string("interrupted"));
        EXPECT_EQ(end_m->find("interrupt_reason")->as_string(), std::string("no_catch_timeout"));
    }

    // 3b. 过场黑屏加载（非主世界 HUD）被自动从无鱼获计时中剔除：
    //     总经过 ~72s（其中 35s 为黑屏加载 -> 有效无鱼获耗时仅 ~37s < 60s），到自定义 1.2min 时长时应正常完成而非无鱼获超时。
    {
        NcFakeClock clk;
        NcMockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;

        NcHudProbe hud;
        hud.idle_fn = [](const petit::ImageView& fv) {
            if (fv.empty()) return false;
            const auto* p = fv.ptr(fv.width() / 2, fv.height() / 2);
            return !(p[0] <= 18 && p[1] <= 18 && p[2] <= 18);
        };

        double t0 = -1.0;
        NcScriptFrames frames{[&](int idx) {
            if (idx == 0) {
                t0 = clk.now_s();
                return make_coastal_ocean_frame(false);
            }
            clk.advance(2.0);
            const double el = clk.now_s() - t0;
            // t∈[2s, 42s] 插入 40s 黑屏加载帧（< 90s HUD 丢失阈值，且自动扣除 40s 加载耗时 -> 有效仅 ~32s < 60s）
            if (el >= 2.0 && el <= 42.0) {
                return make_black_loading_frame();
            }
            return make_coastal_ocean_frame(false);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 1.2; // 72s 总时长
        cfg.no_catch_stop_minutes = 1; // 60s 无鱼获阈值
        cfg.use_onnx = false;
        cfg.use_map = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.enable_visit_unstuck = false;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.interrupt_reason.empty());
        const auto end_m = find_session_end_metric(logs);
        EXPECT_TRUE(end_m.has_value());
        EXPECT_EQ(end_m->find("status")->as_string(), std::string("completed"));
    }

    // 3b-2. 连续多帧黑屏加载（含 0.25s 睡眠）精准扣减且绝不 2x 重复扣减：
    //       插入 20s 连续加载帧（每帧 advance 0.25s + 内部 sleep 0.25s，约 40 帧），
    //       总耗时应稳定落在 60s + 20s = 80s 附近触发 NO_CATCH_TIMEOUT（绝不因双扣漂移到 95s+）。
    {
        NcFakeClock clk;
        NcMockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;

        NcHudProbe hud;
        hud.idle_fn = [](const petit::ImageView& fv) {
            if (fv.empty()) return false;
            const auto* p = fv.ptr(fv.width() / 2, fv.height() / 2);
            return !(p[0] <= 18 && p[1] <= 18 && p[2] <= 18);
        };

        double t0 = -1.0;
        double t_session_start = -1.0;
        double t_timeout = -1.0;
        const petit::Point wheel_pt = mapper.point("tool_wheel");
        touch_be.on_down = [&](int x, int y) {
            if (t_timeout < 0.0 && x == wheel_pt.x && y == wheel_pt.y) {
                t_timeout = clk.now_s();
            }
        };
        NcScriptFrames frames{[&](int idx) {
            if (idx == 0) {
                t0 = clk.now_s();
                return make_coastal_ocean_frame(false, idx + 1);
            }
            const double el = clk.now_s() - t0;
            if (el >= 2.0 && el < 22.0) {
                clk.advance(0.25);
                return make_black_loading_frame();
            }
            clk.advance(0.5);
            return make_coastal_ocean_frame(false, idx + 1);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) {
            if (t_session_start < 0.0 && m.find("fish_session_meta") != std::string_view::npos) {
                t_session_start = clk.now_s();
            }
            logs.emplace_back(m);
        };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 3.0;      // 180s 总时长
        cfg.no_catch_stop_minutes = 1; // 60s 无鱼获阈值
        cfg.use_onnx = false;
        cfg.use_map = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.enable_visit_unstuck = false;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("NO_CATCH_TIMEOUT"));
        EXPECT_EQ(res.interrupt_reason, std::string("no_catch_timeout"));
        EXPECT_TRUE(t_session_start > t0);
        EXPECT_TRUE(t_timeout > t_session_start);
        // 锚定开局锁俯视后的会话起点 (fish_session_meta / no_catch_timer.start) 至超时触发收竿前瞬间，
        // 剥离开局锁俯视（37eb4b04 120ms 保护间距）与超时后 mock 轮盘重试噪音，以更严格窗口验证：
        // 精准单次扣减 ~20s 连续加载 + 60s 无鱼获超时 = ~80.5s（绝不因 0.25s 睡眠双扣漂移至 >=95s）。
        EXPECT_NEAR(t_timeout - t_session_start, 80.5, 2.5);
    }

    // 3c. no_catch_stop_minutes=0 或 patrol_only=true 均不触发无鱼获停止。
    for (const bool patrol_only : {false, true}) {
        NcFakeClock clk;
        NcMockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        NcHudProbe hud;
        NcScriptFrames frames{[&](int) {
            clk.advance(5.0);
            return make_coastal_ocean_frame(false);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 2.0;
        cfg.patrol_only = patrol_only;
        cfg.no_catch_stop_minutes = patrol_only ? 1 : 0;
        cfg.use_onnx = false;
        cfg.use_map = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.interrupt_reason.empty());
    }
}

// 4. 开局寻岸失败 -> coast_search_failed 归因、VisitUnstuck 共享 1 次额度联动续钓与目标/手动停止优先。
PETIT_TEST(CoastalStartupCoastSearchFailedVisitUnstuckSharedQuotaAndPrecedence) {
    // 4a. 未开启 VisitUnstuck：纯草地开局寻岸失败 -> ok=false + coast_search_failed。
    {
        NcFakeClock clk;
        NcMockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        NcHudProbe hud;
        std::vector<std::string> logs;

        NcScriptFrames frames{[&](int) {
            clk.advance(0.20);
            return make_pure_grass_frame();
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 3.0;
        cfg.no_catch_stop_minutes = 5;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.enable_visit_unstuck = false;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("COAST_SEARCH_FAILED"));
        EXPECT_EQ(res.interrupt_reason, std::string("coast_search_failed"));
        EXPECT_EQ(guard.active_count(), 0);

        const auto end_m = find_session_end_metric(logs);
        EXPECT_TRUE(end_m.has_value());
        EXPECT_EQ(end_m->find("status")->as_string(), std::string("interrupted"));
        EXPECT_EQ(end_m->find("interrupt_reason")->as_string(), std::string("coast_search_failed"));
    }

    // 4b. 开启 VisitUnstuck：开局纯草地寻岸失败 -> 触发拜访好友回家复位 -> 落地见海恢复巡海；
    //     因尚未钓获上鱼，本段 1 次共用额度已消耗，后续无鱼获满 1 分钟不再二次拜访，直接以 NO_CATCH_TIMEOUT 中断。
    {
        NcFakeClock clk;
        enum class VisitUiState { Inland, PhoneMenu, FriendList, FriendCard, VisitedOther, PhoneHome, ConfirmHome, BackAtCoast };
        VisitUiState ui_state = VisitUiState::Inland;
        int visit_depart_clicks = 0;
        double start_log_t = -1.0;
        double visit_start_t = -1.0;
        double visit_end_t = -1.0;
        double timeout_log_t = -1.0;

        petit::CoordMapper mapper(1280, 720);
        const petit::Point phone_pt = mapper.point("phone_button");

        NcMockTouch touch_be;
        touch_be.on_click = [&](int x, int y) {
            const bool near_phone = std::abs(x - phone_pt.x) <= 25 && std::abs(y - phone_pt.y) <= 25;
            if (ui_state == VisitUiState::Inland && near_phone) {
                ui_state = VisitUiState::PhoneMenu;
            } else if (ui_state == VisitUiState::PhoneMenu && x >= 150 && x <= 320 && y >= 220 && y <= 320) {
                ui_state = VisitUiState::FriendList;
            } else if (ui_state == VisitUiState::FriendList && x >= 300 && x <= 520 && y >= 220 && y <= 320) {
                ui_state = VisitUiState::FriendCard;
            } else if (ui_state == VisitUiState::FriendCard && x >= 760 && x <= 940 && y >= 480 && y <= 560) {
                ++visit_depart_clicks;
                ui_state = VisitUiState::VisitedOther;
            } else if (ui_state == VisitUiState::VisitedOther && near_phone) {
                ui_state = VisitUiState::PhoneHome;
            } else if (ui_state == VisitUiState::PhoneHome && x >= 260 && x <= 440 && y >= 460 && y <= 540) {
                ui_state = VisitUiState::ConfirmHome;
            } else if (ui_state == VisitUiState::ConfirmHome && x >= 680 && x <= 840 && y >= 420 && y <= 500) {
                ui_state = VisitUiState::BackAtCoast;
            }
        };

        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        NcHudProbe hud;
        std::vector<std::string> logs;

        NcScriptFrames frames{[&](int idx) {
            if (ui_state == VisitUiState::BackAtCoast) {
                clk.advance(0.5);
                return make_coastal_ocean_frame(false, idx + 1);
            }
            clk.advance(0.15);
            return make_pure_grass_frame();
        }};

        NcScriptOcr ocr{[&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            const petit::Rect phone_apps = mapper.roi("phone_apps");
            if (ui_state == VisitUiState::PhoneMenu) {
                if (rects_overlap(roi, phone_apps) || roi.w >= 400) {
                    return {{"友呼", {200, 250, 80, 40}, 0.99}, {"奇物商城", {320, 250, 96, 40}, 0.99}};
                }
            } else if (ui_state == VisitUiState::FriendList) {
                if (roi.w >= 400) {
                    return {{"星野(离线2小时)", {350, 250, 140, 40}, 0.99}};
                }
            } else if (ui_state == VisitUiState::FriendCard) {
                if (roi.w >= 400) {
                    return {{"前往星球", {800, 500, 100, 40}, 0.99}};
                }
            } else if (ui_state == VisitUiState::PhoneHome) {
                if (rects_overlap(roi, phone_apps)) {
                    return {{"奇物商城", {160, 200, 90, 36}, 0.99},
                            {"友呼", {280, 200, 70, 36}, 0.99},
                            {"回家", {300, 480, 90, 40}, 0.99}};
                }
                if (roi.w >= 400) {
                    return {{"回家", {300, 480, 90, 40}, 0.99}};
                }
            } else if (ui_state == VisitUiState::ConfirmHome) {
                if (roi.w >= 400) {
                    return {{"确定", {720, 440, 80, 40}, 0.99}};
                }
            }
            return {};
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) {
            if (start_log_t < 0.0 && m.find("开始海岸巡海钓鱼") != std::string_view::npos) {
                start_log_t = clk.now_s();
            }
            if (visit_start_t < 0.0 && m.find("海岸巡逻触发深度脱卡拜访回家复位") != std::string_view::npos) {
                visit_start_t = clk.now_s();
            }
            if (visit_end_t < 0.0 && m.find("拜访回家复位并重新锁定海岸") != std::string_view::npos) {
                visit_end_t = clk.now_s();
            }
            if (timeout_log_t < 0.0 && m.find("海岸巡逻自动钓鱼异常停止") != std::string_view::npos) {
                timeout_log_t = clk.now_s();
            }
            logs.emplace_back(m);
        };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 6.0;
        cfg.no_catch_stop_minutes = 1;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;
        cfg.enable_visit_unstuck = true;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_EQ(visit_depart_clicks, 1); // 开局复位消耗 1 次，无鱼获超时绝不二次拜访
        EXPECT_TRUE(ui_state == VisitUiState::BackAtCoast);
        EXPECT_TRUE(start_log_t > 0.0 && visit_start_t > start_log_t);
        EXPECT_TRUE(visit_end_t > visit_start_t + 10.0 && timeout_log_t > visit_end_t);
        // 非重置拜访复位（reset_no_catch_after=false）绝不能把 try_unstuck_recovery 内部 ~16s 双扣进 no_catch_timer：
        // 从开局计时起点至无鱼获触发时刻扣除单次复位耗时后的净活跃时长必须紧贴 60s（若双扣将漂移至 >=76s）。
        const double net_active_s = (timeout_log_t - start_log_t) - (visit_end_t - visit_start_t);
        EXPECT_TRUE(net_active_s >= 59.0 && net_active_s <= 66.0);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.error_code, std::string("NO_CATCH_TIMEOUT"));
        EXPECT_EQ(res.interrupt_reason, std::string("no_catch_timeout"));
        EXPECT_TRUE(res.message.find("已复位一次") != std::string::npos);
        EXPECT_EQ(guard.active_count(), 0);

        const auto end_m = find_session_end_metric(logs);
        EXPECT_TRUE(end_m.has_value());
        EXPECT_EQ(end_m->find("status")->as_string(), std::string("interrupted"));
        EXPECT_EQ(end_m->find("interrupt_reason")->as_string(), std::string("no_catch_timeout"));
    }

    // 4c. 目标优先原则：总时长与无鱼获时限同为 1 分钟同时到达时，正常完成优先，绝不误报失败。
    {
        NcFakeClock clk;
        NcMockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        NcHudProbe hud;
        std::vector<std::string> logs;

        NcScriptFrames frames{[&](int) {
            clk.advance(5.0);
            return make_coastal_ocean_frame(false);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.custom_stop = true;
        cfg.custom_max_duration_minutes = 1.0;
        cfg.no_catch_stop_minutes = 1;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_TRUE(res.ok);
        EXPECT_TRUE(res.interrupt_reason.empty());
        const auto end_m = find_session_end_metric(logs);
        EXPECT_TRUE(end_m.has_value());
        EXPECT_EQ(end_m->find("status")->as_string(), std::string("completed"));
        EXPECT_TRUE(end_m->find("interrupt_reason") == nullptr);
    }

    // 4d. 手动停止优先：运行中被手动停止时 status 必须为 stopped 且不写入 interrupt_reason。
    {
        NcFakeClock clk;
        NcMockTouch touch_be;
        petit::TouchGuard guard(touch_be, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::CoordMapper mapper(1280, 720);
        NcHudProbe hud;
        std::vector<std::string> logs;
        int caps = 0;

        NcScriptFrames frames{[&](int) {
            ++caps;
            clk.advance(0.5);
            return make_coastal_ocean_frame(false);
        }};

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.hud_probe = &hud;
        ctx.is_stopping = [&]() { return caps >= 4; };
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig cfg{};
        cfg.patrol_minutes = 5.0;
        cfg.no_catch_stop_minutes = 1;
        cfg.use_map = false;
        cfg.use_onnx = false;
        cfg.auto_eat = false;
        cfg.auto_claim_footprints = false;

        const auto res = petit::run_coastal_fishing(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.interrupt_reason.empty());
        const auto end_m = find_session_end_metric(logs);
        EXPECT_TRUE(end_m.has_value());
        EXPECT_EQ(end_m->find("status")->as_string(), std::string("stopped"));
        EXPECT_TRUE(end_m->find("interrupt_reason") == nullptr);
    }
}
