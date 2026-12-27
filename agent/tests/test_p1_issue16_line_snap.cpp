#include "test_framework.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

#include "petit/bite_detector.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/dialogue_detector.hpp"
#include "petit/fishing_funnel.hpp"
#include "petit/food_vision.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/illuminant.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/pond.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "petit/tasks_v2.hpp"
#include "petit/touch_guard.hpp"
#include "../src/tasks/fishing/core/fishing_core.hpp"
#include "../src/tasks/fishing/core/fishing_metrics.hpp"
#include "../src/tasks/fishing/core/async_catch_settler_internal.hpp"

namespace {

class Issue16Clock final : public petit::IClock {
public:
    double t = 100.0;
    double now_s() const override { return t; }
    void sleep_s(double s) override {
        if (s > 0.0) t += s;
    }
};

class Issue16Touch final : public petit::ITouchBackend {
public:
    int downs = 0;
    int ups = 0;
    int clicks = 0;
    int cast_downs = 0;
    int cast_ups = 0;
    bool cast_contact_active = false;
    bool touch_down(int contact, int x, int y, int) override {
        ++downs;
        if (contact == 0 && x >= 900 && y >= 400) {
            ++cast_downs;
            cast_contact_active = true;
        }
        return true;
    }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int contact) override {
        ++ups;
        if (contact == 0 && cast_contact_active) {
            ++cast_ups;
            cast_contact_active = false;
        }
        return true;
    }
    bool click(int, int, int, int) override { ++clicks; return true; }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

class Issue16Frames final : public petit::IFrameSource {
public:
    explicit Issue16Frames(std::function<petit::Image(int)> f) : fn(std::move(f)) {}
    std::function<petit::Image(int)> fn;
    int calls = 0;
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn(calls++));
    }
};

class Issue16Ocr final : public petit::IOcrProvider {
public:
    explicit Issue16Ocr(std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> f)
        : fn(std::move(f)) {}
    std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&)> fn;
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return fn ? fn(frame, roi) : std::vector<petit::OcrHit>{};
    }
};

class Issue16Hud final : public petit::IHudProbe {
public:
    bool is_idle_hud(const petit::ImageView& f, const petit::CoordMapper&) override {
        return !f.empty() && f.ptr(0, 0)[2] == 1;
    }
    bool is_rod_equipped(const petit::ImageView& f, const petit::CoordMapper& m) override {
        return is_idle_hud(f, m);
    }
};

petit::Image make_base_frame(int w, int h, bool idle_tag) {
    petit::Image img(w, h, 3);
    img.fill_bgr(110, 90, 35);
    img.set_bgr(0, 0, 0, 0, idle_tag ? 1 : 0);
    return img;
}

petit::Image make_issue16_bite_tpl() {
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

petit::BiteDetector make_issue16_bite_detector() {
    petit::BiteDetector det;
    (void)det.set_template(make_issue16_bite_tpl());
    return det;
}

void draw_bite_icon(petit::Image& img, const petit::CoordMapper& mapper) {
    petit::Image tpl = make_issue16_bite_tpl();
    const double s = std::max(0.25, mapper.scale());
    if (std::abs(s - 1.0) > 1e-3) {
        const int tw = std::max(8, static_cast<int>(std::lround(tpl.width() * s)));
        const int th = std::max(8, static_cast<int>(std::lround(tpl.height() * s)));
        tpl = petit::resize(tpl.view(), tw, th, petit::InterpMode::Bicubic);
    }
    const petit::Rect roi = mapper.roi("bite_search").clamped(img.width(), img.height());
    const int ox = std::clamp(roi.x + roi.w / 2 - tpl.width() / 2, 0, std::max(0, img.width() - tpl.width()));
    const int oy = std::clamp(roi.y + roi.h / 2 - tpl.height() / 2, 0, std::max(0, img.height() - tpl.height()));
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
    // 暗色半透明底条 + 左侧高对比白色渔获文字块，满足 score_catch_toast_frame > 0。
    img.fill_rect_bgr(r, 28, 32, 38);
    img.fill_rect_bgr({r.x + 12, r.y + r.h / 3, std::max(16, r.w / 2), std::max(8, r.h / 4)}, 242, 244, 248);
}

void draw_red_line_tension(petit::Image& img, const petit::CoordMapper& mapper) {
    const petit::Rect r = mapper.roi("red_line").clamped(img.width(), img.height());
    if (r.empty()) return;
    const int x1 = r.x + r.w / 4;
    const int y1 = r.y + r.h / 3;
    const int x2 = r.x + (r.w * 3) / 4;
    const int y2 = r.y + (r.h * 2) / 3;
    const int steps = std::max(std::abs(x2 - x1), std::abs(y2 - y1)) * 2 + 1;
    for (int i = 0; i <= steps; ++i) {
        const double t = static_cast<double>(i) / static_cast<double>(steps);
        const int px = static_cast<int>(std::lround(x1 + (x2 - x1) * t));
        const int py = static_cast<int>(std::lround(y1 + (y2 - y1) * t));
        for (int dy = -2; dy <= 2; ++dy) {
            for (int dx = -2; dx <= 2; ++dx) {
                if (px + dx >= 0 && px + dx < img.width() && py + dy >= 0 && py + dy < img.height()) {
                    img.set_bgr(px + dx, py + dy, 40, 48, 245);
                }
            }
        }
    }
}

// 在扩展 center_toast 区域内写入唯一像素标记，便于离线 OCR 桩件精确识别该帧是否携带瞬时断线横幅。
void stamp_snap_marker(petit::Image& img, const petit::CoordMapper& mapper, std::uint8_t marker_code) {
    const petit::Rect sr = petit::detail::line_snap_roi(mapper).clamped(img.width(), img.height());
    if (sr.w >= 16 && sr.h >= 16) {
        img.fill_rect_bgr({sr.x + 8, sr.y + 8, 8, 8}, 250, 12, marker_code);
    }
}

bool has_snap_marker(const petit::ImageView& view, std::uint8_t marker_code) {
    if (view.empty() || view.channels() < 3) return false;
    for (int y = 0; y < view.height(); y += 4) {
        const std::uint8_t* row = view.row(y);
        for (int x = 0; x < view.width(); x += 4) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(view.channels());
            if (p[0] == 250 && p[1] == 12 && p[2] == marker_code) {
                return true;
            }
        }
    }
    return false;
}

bool logs_contain(const std::vector<std::string>& logs, std::string_view needle) {
    for (const auto& l : logs) {
        if (l.find(needle) != std::string::npos) return true;
    }
    return false;
}

int count_fish_catch_metrics(const std::vector<std::string>& logs) {
    int cnt = 0;
    for (const auto& l : logs) {
        if (l.rfind("@@PETIT:METRIC@@ ", 0) == 0 && l.find("\"phase\":\"fish_catch\"") != std::string::npos) {
            ++cnt;
        }
    }
    return cnt;
}

} // namespace

// 1. 核心复现：idle_streak==1 过渡帧闪现断线横幅，end_frame 与事后帧已淡出、catch_toast 全空 ->
//    Fixed / Patrol(Pond/Coast) / AutoReel / ExplorationAssist 全部准确判 Escaped，0 钓获，无「未知渔获」，不发 fish_catch。
PETIT_TEST(LineSnapDuringIdleTransitionDoesNotRecordUnknownCatch) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Hud hud;

    // 验证扩展断线关键词表覆盖全部新增词。
    for (const char* kw : {"线断了", "拉断", "鱼儿跑了", "跑掉了", "溜走了", "挣脱", "钓鱼失败", "没钓到", "太可惜"}) {
        EXPECT_TRUE(petit::is_line_snap_texts({kw}));
    }

    auto make_snap_ocr = [&]() {
        return Issue16Ocr([](const petit::ImageView& view, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (has_snap_marker(view, 77)) {
                return {{"鱼儿挣脱逃走了", {20, 20, 180, 32}, 0.96}};
            }
            return {};
        });
    };

    // 1a. PetitFixedFishing
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        auto ocr = make_snap_ocr();
        std::vector<std::string> logs;
        int phase = 0; // 0=idle pre-cast, 1=wait_bite ring, 2=reeling, 3=idle_streak==1(snap flash), 4=idle faded
        double reel_t0 = -1.0;

        Issue16Frames frames([&](int) {
            if (phase == 0) {
                if (tb.downs > 0) {
                    phase = 1;
                    return make_base_frame(1280, 720, false);
                }
                return make_base_frame(1280, 720, true);
            }
            if (phase == 1) {
                phase = 2;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1280, 720, false);
                draw_bite_icon(f, mapper);
                return f;
            }
            if (phase == 2) {
                auto f = make_base_frame(1280, 720, false);
                if (clk.now_s() - reel_t0 >= 1.15 && clk.now_s() - reel_t0 < 1.35) {
                    draw_red_line_tension(f, mapper);
                }
                if (clk.now_s() - reel_t0 >= 1.50) {
                    phase = 3;
                    auto snap_f = make_base_frame(1280, 720, true); // idle_streak == 1，仅本帧含断线横幅！
                    stamp_snap_marker(snap_f, mapper, 77);
                    return snap_f;
                }
                return f;
            }
            // end_frame (idle_streak == 2) 及后续帧横幅已完全淡出
            phase = 4;
            return make_base_frame(1280, 720, true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = true;
        const auto res = petit::run_fixed_fishing(ctx, cfg);

        EXPECT_EQ(res.casts_attempted, 1);
        EXPECT_EQ(res.total_catches, 0);
        EXPECT_EQ(res.escaped, 1);
        EXPECT_EQ(res.reel_timeouts, 0);
        EXPECT_FALSE(logs_contain(logs, "未知渔获"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 0);
    }

    // 1b. PetitAutoReel
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        auto ocr = make_snap_ocr();
        std::vector<std::string> logs;
        int phase = 0;
        double reel_t0 = -1.0;
        bool stop = false;

        Issue16Frames frames([&](int) {
            if (phase == 0) {
                phase = 1;
                return make_base_frame(1280, 720, false);
            }
            if (phase == 1) {
                phase = 2;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1280, 720, false);
                draw_bite_icon(f, mapper);
                return f;
            }
            if (phase == 2) {
                if (clk.now_s() - reel_t0 >= 1.20) {
                    phase = 3;
                    auto snap_f = make_base_frame(1280, 720, true);
                    stamp_snap_marker(snap_f, mapper, 77);
                    return snap_f;
                }
                return make_base_frame(1280, 720, false);
            }
            if (phase == 3) {
                phase = 4;
                return make_base_frame(1280, 720, true);
            }
            stop = true;
            return make_base_frame(1280, 720, true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.is_stopping = [&]() { return stop; };
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::AutoReelConfig acfg{};
        acfg.max_catches = 1;
        acfg.auto_eat = false;
        acfg.ocr_catch_name = true;
        const auto ar = petit::run_auto_reel(ctx, acfg);

        EXPECT_EQ(ar.total_catches, 0);
        EXPECT_EQ(ar.escaped, 1);
        EXPECT_EQ(ar.reel_timeouts, 0);
        EXPECT_FALSE(logs_contain(logs, "未知渔获"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 0);
    }

    // 1c. PetitExplorationAssist
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        auto ocr = make_snap_ocr();
        int phase = 0;
        double reel_t0 = -1.0;

        Issue16Frames frames([&](int) {
            if (phase == 0) {
                phase = 1;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1280, 720, false);
                draw_bite_icon(f, mapper);
                return f;
            }
            if (phase == 1) {
                if (clk.now_s() - reel_t0 >= 1.10) {
                    phase = 2;
                    auto snap_f = make_base_frame(1280, 720, true);
                    stamp_snap_marker(snap_f, mapper, 77);
                    return snap_f;
                }
                return make_base_frame(1280, 720, false);
            }
            return make_base_frame(1280, 720, true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;

        petit::ExplorationAssistConfig ecfg{};
        ecfg.enable_rhythm = false;
        ecfg.enable_dialogue = false;
        ecfg.enable_auto_eat = false;
        ecfg.enable_pickup = false;
        ecfg.enable_auto_jump = false;
        ecfg.enable_tongs = false;
        ecfg.enable_bug_catch = false;
        ecfg.enable_cooking = false;
        ecfg.enable_footprints = false;
        ecfg.enable_encyclopedia = false;
        ecfg.enable_auto_reel = true;
        ecfg.max_ticks = 3;
        const auto er = petit::run_exploration_assist(ctx, ecfg);
        EXPECT_EQ(er.fish_caught, 0);
    }

    // 1d. reel_pond_cast (strict_pond_result=true)
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        auto ocr = make_snap_ocr();
        std::vector<std::string> logs;
        int phase = 0;
        double reel_t0 = -1.0;

        Issue16Frames frames([&](int) {
            if (phase == 0) {
                phase = 1;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1280, 720, false);
                draw_bite_icon(f, mapper);
                return f;
            }
            if (phase == 1) {
                if (clk.now_s() - reel_t0 >= 1.10) {
                    phase = 2;
                    auto snap_f = make_base_frame(1280, 720, true);
                    stamp_snap_marker(snap_f, mapper, 77);
                    return snap_f;
                }
                return make_base_frame(1280, 720, false);
            }
            return make_base_frame(1280, 720, true);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::PatrolFishingConfig pcfg{};
        petit::IlluminantCache illum;
        petit::PatrolFishingResult pout{};
        double last_call = 0.0;
        int escaped = 0, timeouts = 0;
        const auto outcome = petit::detail::reel_pond_cast(
            ctx, pcfg, illum, pout, last_call, 1000.0, {600, 300}, false, "pond-snap", 100.0, escaped, timeouts);
        EXPECT_EQ(outcome, petit::detail::PondReelOutcome::Miss);
        EXPECT_EQ(pout.total_catches, 0);
        EXPECT_EQ(escaped, 1);
        EXPECT_FALSE(logs_contain(logs, "未知渔获"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 0);
    }
}

// 2. 无断线词且无战利品提示时严格 Fail-Closed（涵盖 ocr_catch_name=true 读空、ocr_catch_name=false 无弹出、静态备忘录不误认弹出）。
PETIT_TEST(LineSnapWithoutToastWhenOcrEmptyOrDisabledFailsClosed) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Hud hud;

    auto run_fixed_case = [&](bool ocr_catch_name, bool static_memo_present, bool with_ocr_provider) {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        Issue16Ocr empty_ocr(nullptr);
        std::vector<std::string> logs;
        int stage = 0;
        double reel_t0 = -1.0;

        Issue16Frames frames([&](int) {
            auto f = make_base_frame(1280, 720, stage == 0 && tb.downs == 0);
            if (static_memo_present) {
                // 从起竿前一直静态存在的左栏暗底白字（模拟常驻备忘录）-> 相对基线无增量，绝不可视为新弹出！
                draw_catch_toast_visual(f, mapper);
            }
            if (stage == 0) {
                if (tb.downs > 0) {
                    stage = 1;
                    f.set_bgr(0, 0, 0, 0, 0);
                }
                return f;
            }
            if (stage == 1) {
                stage = 2;
                reel_t0 = clk.now_s();
                draw_bite_icon(f, mapper);
                return f;
            }
            f.set_bgr(0, 0, 0, 0, (clk.now_s() - reel_t0 >= 1.05) ? 1 : 0);
            return f;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = with_ocr_provider ? &empty_ocr : nullptr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = ocr_catch_name;
        const auto res = petit::run_fixed_fishing(ctx, cfg);

        EXPECT_EQ(res.casts_attempted, 1);
        EXPECT_EQ(res.total_catches, 0);
        EXPECT_EQ(res.escaped, 1);
        EXPECT_EQ(res.reel_timeouts, 0);
        EXPECT_FALSE(logs_contain(logs, "未知渔获"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 0);
    };

    // 场景 A：ocr_catch_name = true，OCR 全空 -> Fail-Closed Escaped
    run_fixed_case(/*ocr_catch_name=*/true, /*static_memo_present=*/false, /*with_ocr_provider=*/true);
    // 场景 B：ocr_catch_name = false，无任何黑底白字弹出 -> Fail-Closed Escaped
    run_fixed_case(/*ocr_catch_name=*/false, /*static_memo_present=*/false, /*with_ocr_provider=*/false);
    // 场景 C：ocr_catch_name = false，左栏常驻静态备忘录从头到尾无变化 -> 不误判为弹出，Fail-Closed Escaped
    run_fixed_case(/*ocr_catch_name=*/false, /*static_memo_present=*/true, /*with_ocr_provider=*/false);
}

// 3. 防误伤真鱼获：延迟 0.45s 才出现的未入库新鱼种「星海新斑鱼」+ 关闭鱼名识别时真弹出暗底白字横幅均成功计数。
PETIT_TEST(RealCatchWithDelayedToastAndUnlistedFishNameSucceeds) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Hud hud;

    // 场景 A：未入库新鱼种「星海新斑鱼」在收竿回空闲后 +0.45s 才出现在 catch_toast -> 1.2s 有界补等准确命中。
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        std::vector<std::string> logs;
        int stage = 0;
        double reel_t0 = -1.0;
        double idle_returned_t = -1.0;

        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            const petit::Rect ct = mapper.roi("catch_toast");
            const bool overlap = std::max(roi.x, ct.x) < std::min(roi.right(), ct.right()) &&
                                 std::max(roi.y, ct.y) < std::min(roi.bottom(), ct.bottom());
            if (overlap && idle_returned_t > 0.0 && (clk.now_s() - idle_returned_t) >= 0.40) {
                return {{"星海新斑鱼", {ct.x + 20, ct.y + 16, 120, 28}, 0.97}};
            }
            return {};
        });

        Issue16Frames frames([&](int) {
            if (stage == 0) {
                if (tb.downs > 0) { stage = 1; return make_base_frame(1280, 720, false); }
                return make_base_frame(1280, 720, true);
            }
            if (stage == 1) {
                stage = 2;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1280, 720, false);
                draw_bite_icon(f, mapper);
                return f;
            }
            const bool idle = (clk.now_s() - reel_t0 >= 1.0);
            if (idle && idle_returned_t < 0.0) {
                idle_returned_t = clk.now_s();
            }
            return make_base_frame(1280, 720, idle);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = true;
        const auto res = petit::run_fixed_fishing(ctx, cfg);

        EXPECT_EQ(res.total_catches, 1);
        EXPECT_EQ(res.harvest_counts.at("星海新斑鱼"), 1);
        EXPECT_FALSE(logs_contain(logs, "未知渔获"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 1);
    }

    // 场景 B：用户关闭 ocr_catch_name=false，收竿末段相对基线新弹出暗底白字横幅且无红线爆张力 -> 正常计数且无「未知渔获」。
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        std::vector<std::string> logs;
        int stage = 0;
        double reel_t0 = -1.0;

        Issue16Frames frames([&](int) {
            if (stage == 0) {
                if (tb.downs > 0) { stage = 1; return make_base_frame(1280, 720, false); }
                return make_base_frame(1280, 720, true);
            }
            if (stage == 1) {
                stage = 2;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1280, 720, false);
                draw_bite_icon(f, mapper);
                return f;
            }
            const double dt = clk.now_s() - reel_t0;
            auto f = make_base_frame(1280, 720, dt >= 1.10);
            if (dt >= 0.70) {
                // 收竿末段真正新弹出暗底白字渔获横幅
                draw_catch_toast_visual(f, mapper);
            }
            return f;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = false;
        const auto res = petit::run_fixed_fishing(ctx, cfg);

        EXPECT_EQ(res.total_catches, 1);
        EXPECT_FALSE(logs_contain(logs, "未知渔获"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 1);
    }
}

// 4. 小米平板 6 Max 16:10 (1152x720) 回归：y=370..420 偏下断线横幅由扩展 ROI 命中 + 左栏备忘录「与友邻闲聊(0/1)」绝不误认鱼名。
PETIT_TEST(Tablet16x10CenterToastBelow360AndMemoNoiseRejected) {
    petit::CoordMapper tablet_mapper(1152, 720);
    const petit::Rect old_ct = tablet_mapper.roi("center_toast");
    const petit::Rect ext_ct = petit::detail::line_snap_roi(tablet_mapper);
    EXPECT_EQ(old_ct.bottom(), 360);
    EXPECT_TRUE(ext_ct.bottom() >= 450);

    // 4a. 断线横幅位于 y=370..420（旧 center_toast 360 以下）-> 扩展 line_snap_roi 精准命中。
    {
        Issue16Clock clk;
        petit::Image frame = make_base_frame(1152, 720, true);
        const petit::Rect banner_box{360, 375, 420, 42};
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 只有查询 ROI 覆盖到 y=375..417 才返回该横幅文字，验证旧 center_toast 无法看到而新扩展 ROI 可看到。
            if (roi.y <= banner_box.y && roi.bottom() >= banner_box.bottom()) {
                return {{"鱼线断了，太可惜了", banner_box, 0.97}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.mapper = &tablet_mapper;
        ctx.clock = &clk;
        ctx.ocr = &ocr;
        EXPECT_TRUE(petit::detail::is_line_snap_in_frame(ctx, frame.view()));
    }

    // 4b. 左栏备忘录文字与 (\d+/\d+) 进度模式过滤：绝不把备忘录当成鱼名！
    EXPECT_FALSE(petit::extract_catch_name({"与友邻闲聊(0/1)"}, false).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"与友邻闲聊01"}, false).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"今日收获赶海生物(0/3)"}, false).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"拍摄照片 1/2"}, false).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"浇灌任意花朵（0/5）"}, false).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"每日当季任务"}, false).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"查看备忘"}, false).has_value());
    EXPECT_FALSE(petit::extract_catch_name({"鱼儿挣脱跑掉了"}, false).has_value());
    EXPECT_EQ(petit::extract_catch_name({"星海新斑鱼"}, false).value_or(""), std::string("星海新斑鱼"));

    // 4c. 端到端 1152x720 平板断线 + 左侧备忘录「与友邻闲聊(0/1)」出现在 wide_roi -> 准确判 Escaped！
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        Issue16Hud hud;
        std::vector<std::string> logs;
        int stage = 0;
        double reel_t0 = -1.0;

        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            const petit::Rect ct = tablet_mapper.roi("catch_toast");
            // 仅在左侧宽 ROI 含备忘录噪声，无真实鱼名
            if (roi.x < 400 && roi.y >= 250 && roi.y <= ct.bottom()) {
                return {{"与友邻闲聊(0/1)", {55, 320, 160, 26}, 0.98}};
            }
            return {};
        });
        Issue16Frames frames([&](int) {
            if (stage == 0) {
                if (tb.downs > 0) { stage = 1; return make_base_frame(1152, 720, false); }
                return make_base_frame(1152, 720, true);
            }
            if (stage == 1) {
                stage = 2;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1152, 720, false);
                draw_bite_icon(f, tablet_mapper);
                return f;
            }
            return make_base_frame(1152, 720, clk.now_s() - reel_t0 >= 1.0);
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &tablet_mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;
        ctx.ocr = &ocr;
        ctx.log = [&](std::string_view m) { logs.emplace_back(m); };

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = true;
        const auto res = petit::run_fixed_fishing(ctx, cfg);

        EXPECT_EQ(res.total_catches, 0);
        EXPECT_EQ(res.escaped, 1);
        EXPECT_EQ(res.reel_timeouts, 0);
        EXPECT_FALSE(logs_contain(logs, "未知渔获"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 0);
    }
}

// 5. 巡逻漏斗归因与遥测边界：收竿断线归入 hooked_lost（非 pre_bite_escape），且绝不触发 Android FishingStatsStore 未知渔获入账。
PETIT_TEST(PatrolFunnelAttributesEscapedToHookedLost) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Clock clk;
    Issue16Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite = make_issue16_bite_detector();
    Issue16Hud hud;
    std::vector<std::string> logs;

    // 构造左侧深海 + 一条暗鱼影 + 抛竿后黄钩咬钩图标 + 收线回空闲且断线。
    int cast_cnt = 0;
    double reel_t0 = -1.0;
    double snap_logged_t = -1.0;
    bool bite_confirmed_logged = false;
    bool in_reel = false;
    bool snap_logged = false;
    bool stop = false;
    Issue16Ocr ocr([](const petit::ImageView& view, const petit::Rect&) -> std::vector<petit::OcrHit> {
        if (has_snap_marker(view, 88)) {
            return {{"鱼线断了", {20, 20, 140, 30}, 0.98}};
        }
        return {};
    });

    Issue16Frames frames([&](int) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(80, 130, 85); // 右侧绿色草地岸边（非暖金沙滩，不干扰按钮内圈守卫）
        img.fill_rect_bgr({0, 100, 680, 560}, 195, 125, 18); // 左侧深海
        if (tb.cast_ups == 0) {
            img.fill_rect_bgr({280, 300, 40, 24}, 130, 50, 10); // 仅抛竿前绘制暗鱼影，断线后不重复重锁
            img.set_bgr(0, 0, 0, 0, 1);                          // 找鱼抛竿前空闲 HUD
            return img;
        }
        if (snap_logged) {
            // 断线结算已记录：等重锁检查自然返回 Missed 并记录漏斗后再安全停机，确保漏斗汇总行完整落盘。
            if (clk.now_s() - snap_logged_t >= 1.50) {
                stop = true;
            }
            img.set_bgr(0, 0, 0, 0, 1);
            return img;
        }
        if (!bite_confirmed_logged) {
            // 已松手抛竿但尚未触发咬钩：持续展示黄钩咬钩图标等待 WaitBite 命中
            draw_bite_icon(img, mapper);
            img.set_bgr(0, 0, 0, 0, 0);
            return img;
        }
        if (!in_reel) {
            in_reel = true;
            ++cast_cnt;
            reel_t0 = clk.now_s();
        }
        const double dt = clk.now_s() - reel_t0;
        if (dt >= 0.90 && dt < 0.95) {
            img.set_bgr(0, 0, 0, 0, 1); // idle_streak == 1 瞬时断线横幅
            stamp_snap_marker(img, mapper, 88);
            return img;
        }
        if (dt >= 0.95) {
            img.set_bgr(0, 0, 0, 0, 1); // idle_streak == 2 横幅已淡出
            return img;
        }
        img.set_bgr(0, 0, 0, 0, 0);
        return img;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.hud_probe = &hud;
    ctx.ocr = &ocr;
    ctx.is_stopping = [&]() { return stop; };
    ctx.log = [&](std::string_view m) {
        logs.emplace_back(m);
        if (m.find("检测到咬钩") != std::string_view::npos) {
            bite_confirmed_logged = true;
        }
        if (m.find("检测到断线/脱钩提示") != std::string_view::npos) {
            snap_logged = true;
            snap_logged_t = clk.now_s();
        }
    };

    petit::PatrolFishingConfig cfg{};
    cfg.patrol_minutes = 1.0;
    cfg.bite_timeout_s = 3.0;
    cfg.use_onnx = false;
    cfg.use_map = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    cfg.enable_visit_unstuck = false;
    cfg.ocr_catch_name = true;

    const auto res = petit::run_coastal_fishing(ctx, cfg);
    EXPECT_TRUE(cast_cnt >= 1);
    EXPECT_TRUE(snap_logged);
    EXPECT_EQ(res.total_catches, 0);
    EXPECT_FALSE(logs_contain(logs, "未知渔获"));
    EXPECT_EQ(count_fish_catch_metrics(logs), 0);

    // 验证 fish_session_end 上报 escaped >= 1 且 catches == 0，且真实巡海漏斗汇总记入「脱钩断线」而非「咬前逃逸」。
    bool saw_session_end = false;
    bool saw_funnel_hooked_lost = false;
    int end_escaped = 0;
    int end_catches = -1;
    for (const auto& l : logs) {
        if (l.find("钓鱼诊断漏斗") != std::string::npos) {
            EXPECT_TRUE(l.find("咬前逃逸 0") != std::string::npos);
            EXPECT_TRUE(l.find("脱钩断线 1") != std::string::npos);
            saw_funnel_hooked_lost = true;
        }
        const std::string prefix = "@@PETIT:METRIC@@ ";
        if (l.rfind(prefix, 0) == 0) {
            auto parsed = petit::parse_json(l.substr(prefix.size()));
            if (parsed.ok() && parsed.value.find("phase") &&
                parsed.value.find("phase")->as_string() == "fish_session_end") {
                saw_session_end = true;
                end_escaped = static_cast<int>(parsed.value.find("escaped")->as_int());
                end_catches = static_cast<int>(parsed.value.find("catches")->as_int());
            }
        }
    }
    EXPECT_TRUE(saw_session_end);
    EXPECT_TRUE(saw_funnel_hooked_lost);
    EXPECT_EQ(end_catches, 0);
    EXPECT_TRUE(end_escaped >= 1);

    // 直接校验 FishingFunnel 汇总：hooked_lost 记录脱钩断线而 pre_bite_escape 为 0。
    petit::FishingFunnel funnel;
    funnel.record_cast();
    funnel.record_hooked_lost();
    EXPECT_EQ(funnel.hooked_lost(), 1);
    EXPECT_EQ(funnel.pre_bite_escape(), 0);
}

// 6. 审计整改回归：正常上鱼零多余 center_toast 同步 OCR（含 ocr_catch_name=true 鱼名直通、ocr_catch_name=false 视觉直通与空帧单次扫）。
PETIT_TEST(NormalCatchSkipsCenterToastOcrAndNoDuplicateScan) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect snap_roi = petit::detail::line_snap_roi(mapper);

    // 6a. is_line_snap_in_frame 空全帧仅执行 1 次扩展 ROI OCR，绝不对 primary 二次重扫。
    {
        Issue16Clock clk;
        int ocr_calls = 0;
        Issue16Ocr empty_ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            ++ocr_calls;
            return {};
        });
        petit::TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.clock = &clk;
        ctx.ocr = &empty_ocr;
        petit::Image blank = make_base_frame(1280, 720, true);
        EXPECT_FALSE(petit::detail::is_line_snap_in_frame(ctx, blank.view()));
        EXPECT_EQ(ocr_calls, 1);
    }

    // 6b. 正常上鱼（ocr_catch_name=true，catch_toast_frames 含真实鱼名）：零次调用 center_toast / snap_check_crops OCR。
    {
        Issue16Clock clk;
        int snap_ocr_calls = 0;
        int toast_ocr_calls = 0;
        Issue16Ocr ocr([&](const petit::ImageView& view, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (view.width() == snap_roi.w && view.height() == snap_roi.h) {
                ++snap_ocr_calls;
                return {};
            }
            if (roi.w >= 600) {
                ++snap_ocr_calls;
                return {};
            }
            ++toast_ocr_calls;
            return {{"获得 虹鳟鱼 x1", {20, 20, 120, 24}, 0.98}};
        });
        petit::TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.clock = &clk;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.end_frame = make_base_frame(1280, 720, true);
        rr.snap_check_crops.push_back(rr.end_frame.crop(snap_roi));
        rr.snap_check_crops.push_back(rr.end_frame.crop(snap_roi));
        const petit::Rect tcrop = petit::catch_toast_capture_roi(mapper.roi("catch_toast"), 1280, 720);
        rr.catch_toast_frames.push_back({rr.end_frame.crop(tcrop), tcrop});

        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("虹鳟鱼"));
        EXPECT_EQ(snap_ocr_calls, 0);
        EXPECT_TRUE(toast_ocr_calls >= 1);
    }

    // 6c. 关闭鱼名识别（ocr_catch_name=false, radiant=false, ctx.ocr!=nullptr）+ 已实证视觉弹出且无红线爆张力 -> 全程 0 次 OCR。
    {
        Issue16Clock clk;
        int total_ocr_calls = 0;
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            ++total_ocr_calls;
            return {};
        });
        petit::TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.clock = &clk;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.saw_toast_visual_pop_in = true;
        rr.ended_near_red_tension = false;
        rr.end_frame = make_base_frame(1280, 720, true);
        rr.snap_check_crops.push_back(rr.end_frame.crop(snap_roi));

        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = false;
        sopts.radiant_screenshot = false;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.confirmed_by_visual_toast);
        EXPECT_EQ(total_ocr_calls, 0);
    }
}

// 7. 审计整改回归：定点钓鱼 auto_aim=true 释竿后遇背包已满仍停留在空闲 HUD -> 0ms 首帧确认窗精准返回 BagFullOrToolBroken。
PETIT_TEST(FixedFishingAutoAimBagFullStillStopsCleanly) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Clock clk;
    Issue16Touch tb;
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::BiteDetector bite = make_issue16_bite_detector();
    Issue16Hud hud;

    Issue16Frames frames([&](int) {
        petit::Image img(1280, 720, 3);
        img.fill_bgr(195, 125, 18); // 深蓝海水
        img.fill_rect_bgr({580, 300, 44, 24}, 130, 50, 10); // 暗鱼影触发 auto_aim 瞄准释竿
        img.set_bgr(0, 0, 0, 0, 1); // 满包导致抛竿未生效，始终保持空闲 HUD
        return img;
    });
    Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        const petit::Rect ct = mapper.roi("center_toast");
        const bool overlap = std::max(roi.x, ct.x) < std::min(roi.right(), ct.right()) &&
                             std::max(roi.y, ct.y) < std::min(roi.bottom(), ct.bottom());
        if (overlap) {
            return {{"背包已满，无法钓鱼", {480, 210, 260, 34}, 0.98}};
        }
        return {};
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.bite = &bite;
    ctx.hud_probe = &hud;
    ctx.ocr = &ocr;

    petit::FixedFishingConfig cfg{};
    cfg.max_casts = 3;
    cfg.auto_aim = true;
    cfg.use_onnx = false;
    cfg.auto_eat = false;
    cfg.auto_claim_footprints = false;
    const auto res = petit::run_fixed_fishing(ctx, cfg);

    EXPECT_EQ(res.reason, petit::FishingStopReason::BagFullOrToolBroken);
    EXPECT_EQ(res.casts_attempted, 0);
}

// 8. 审计整改回归：高基线备忘录触顶 white_px>=240 钳位时，新弹出鱼获条凭借白字空间分布重构仍准确放行，且静态不变备忘录仍拒判。
PETIT_TEST(SaturatedBaselineMemoDoesNotBlockRealToastPopIn) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Hud hud;
    const petit::Rect tr = mapper.roi("catch_toast").clamped(1280, 720);

    auto draw_saturated_memo = [&](petit::Image& img) {
        // 暗底 + 上半区大量白字（步长 2 采样 white_px > 350，触发 score_catch_toast_frame 240 钳位）
        img.fill_rect_bgr(tr, 24, 28, 34);
        img.fill_rect_bgr({tr.x + 8, tr.y + 4, tr.w - 20, tr.h / 2 - 4}, 245, 246, 248);
    };
    auto draw_new_fish_pill = [&](petit::Image& img) {
        // 新鱼获条覆盖同一区域，但白字移至下半区且面积略小（cur_score <= base_score，纯靠分值增量会误拒）
        img.fill_rect_bgr(tr, 32, 36, 44);
        img.fill_rect_bgr({tr.x + 14, tr.y + tr.h / 2 + 4, tr.w / 2, tr.h / 2 - 8}, 244, 246, 250);
    };

    auto run_case = [&](bool pop_real_toast) -> int {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::BiteDetector bite = make_issue16_bite_detector();
        int stage = 0;
        double reel_t0 = -1.0;

        Issue16Frames frames([&](int) {
            if (stage == 0) {
                if (tb.downs > 0) {
                    stage = 1;
                    auto f = make_base_frame(1280, 720, false);
                    draw_saturated_memo(f);
                    return f;
                }
                auto f = make_base_frame(1280, 720, true);
                draw_saturated_memo(f);
                return f;
            }
            if (stage == 1) {
                stage = 2;
                reel_t0 = clk.now_s();
                auto f = make_base_frame(1280, 720, false);
                draw_saturated_memo(f);
                draw_bite_icon(f, mapper);
                return f;
            }
            const double dt = clk.now_s() - reel_t0;
            auto f = make_base_frame(1280, 720, dt >= 1.10);
            if (pop_real_toast && dt >= 0.70) {
                draw_new_fish_pill(f);
            } else {
                draw_saturated_memo(f);
            }
            return f;
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.bite = &bite;
        ctx.hud_probe = &hud;

        petit::FixedFishingConfig cfg{};
        cfg.max_casts = 1;
        cfg.auto_aim = false;
        cfg.auto_eat = false;
        cfg.ocr_catch_name = false;
        const auto res = petit::run_fixed_fishing(ctx, cfg);
        return res.total_catches;
    };

    EXPECT_EQ(run_case(/*pop_real_toast=*/true), 1);
    EXPECT_EQ(run_case(/*pop_real_toast=*/false), 0);
}

// 9. 审计整改回归：ocr_catch_name=false 且 radiant_screenshot=true 且 ctx.ocr!=nullptr 时，
//    延迟弹出的暗底白字战利品条即使 OCR 未译出鱼名，仍通过独立视觉弹出检查判 Caught（不误杀为 Escaped）。
PETIT_TEST(DisabledCatchOcrWithRadiantScreenshotStillDetectsDelayedVisualPopIn) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Clock clk;
    Issue16Ocr empty_ocr(nullptr);

    const double t0 = clk.now_s();
    Issue16Frames frames([&](int) {
        auto f = make_base_frame(1280, 720, true);
        if (clk.now_s() - t0 >= 0.30) {
            draw_catch_toast_visual(f, mapper);
        }
        return f;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.ocr = &empty_ocr;

    petit::ReelResult rr{};
    rr.outcome = petit::ReelOutcome::Caught;
    rr.saw_toast_visual_pop_in = false;
    rr.ended_near_red_tension = false;
    rr.end_frame = make_base_frame(1280, 720, true);

    petit::detail::SettleReelOptions sopts{};
    sopts.ocr_catch_name = false;
    sopts.radiant_screenshot = true;
    sopts.strict_pond_result = false;
    const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);

    EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
    EXPECT_TRUE(settled.confirmed_by_visual_toast);
}

// 10. [10c C1/C2] 回归：
//     - DialogueKind::Choice 普通选项气泡绝不按 NewCatch 结算也不误点选项；
//     - 非严格 NewCatch 空 OCR 或无关闲聊文本绝不判 Caught；
//     - 通用动词「获得」（如「获得经验 +50」/「获得物品」）不再单独放行无鱼名渔获结算，
//       同时带真实鱼名的「获得 花尾燕魟 x1」仍快速放行且保持 snap_ocr_calls == 0（守住 C3 边界）。
PETIT_TEST(ChoiceDialogueEmptyNewCatchAndGenericObtainRejectedC1C2) {
    petit::CoordMapper mapper(1280, 720);
    petit::DialogueDetector dd;

    auto make_cream_dialogue = [&](bool with_choice_pill) {
        petit::Image img = make_base_frame(1280, 720, false);
        img.fill_rect_bgr({360, 535, 560, 145}, 215, 242, 248); // 奶油气泡底
        img.fill_rect_bgr({410, 575, 180, 18}, 42, 48, 56);     // 深色文字墨迹
        if (with_choice_pill) {
            img.fill_rect_bgr({880, 320, 140, 44}, 106, 211, 244); // 金色选项胶囊
            img.fill_rect_bgr({900, 334, 60, 12}, 40, 40, 45);
        }
        return img;
    };

    const petit::Image choice_img = make_cream_dialogue(/*with_choice_pill=*/true);
    const auto d_choice = dd.detect(choice_img.view(), mapper);
    EXPECT_TRUE(d_choice.has_value());
    EXPECT_EQ(d_choice->kind, petit::DialogueKind::Choice);

    const petit::Image plain_dlg = make_cream_dialogue(/*with_choice_pill=*/false);
    const auto d_plain = dd.detect(plain_dlg.view(), mapper);
    EXPECT_TRUE(d_plain.has_value());
    EXPECT_TRUE(d_plain->kind != petit::DialogueKind::Choice);

    // C1-a: DialogueKind::Choice 绝不按 NewCatch 结算，且 0 点击 dialogue_continue。
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"恭喜首次钓到了「星光鲤」", {380, 560, 260, 30}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = choice_img.clone();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = false;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
        EXPECT_FALSE(settled.is_new_catch);
        EXPECT_EQ(tb.clicks, 0);
    }

    // C1-b: 非严格 NewCatch 遇空 OCR 或无关闲聊（无鱼名也无渔获关键词）必须判 Escaped，不误点。
    for (int mode = 0; mode < 3; ++mode) {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            if (mode == 1) return {{"今天天气真不错，一起散步吧", {380, 560, 280, 30}, 0.99}};
            return {};
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = (mode == 2) ? nullptr : &ocr; // mode 0: OCR空, mode 1: 无关对话, mode 2: 无OCR

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = plain_dlg.clone();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = false;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
        EXPECT_FALSE(settled.is_new_catch);
        EXPECT_EQ(tb.clicks, 0);
    }

    // C1-c: 真正新图鉴对话正常判 Caught + is_new_catch + 鱼名提取。
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"恭喜首次钓到了「花尾燕缸」新纪录！", {380, 560, 300, 30}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = plain_dlg.clone();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = false;
        sopts.max_dialogue_dismiss_clicks = 1;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_new_catch);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("花尾燕魟"));
    }

    // C1-d (#1301): 已收录鱼种的焕彩奶油气泡（无首次/新图鉴词）必须判 Caught + is_radiant=true，但 is_new_catch=false！
    {
        EXPECT_FALSE(petit::has_new_catch_cue_text({"钓到了少见的青鱼的焕彩个体！"}));
        EXPECT_TRUE(petit::has_new_catch_cue_text({"第一次钓到青鱼的焕彩个体！"}));
        EXPECT_TRUE(petit::has_new_catch_cue_text({"My first radiant carp!"}));
        EXPECT_FALSE(petit::has_new_catch_cue_text({"radiant carp caught"}));

        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"钓到了少见的青鱼的焕彩个体！", {380, 560, 300, 30}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = plain_dlg.clone();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = false;
        sopts.max_dialogue_dismiss_clicks = 1;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_radiant);
        EXPECT_FALSE(settled.is_new_catch);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("青鱼"));
    }

    // C1-e (#1301): 焕彩奶油气泡若同时含新图鉴线索（如「第一次」），则 is_radiant=true 且 is_new_catch=true。
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Rect droi = mapper.bottom_anchored_roi("dialogue_text", 4);
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"第一次钓到了青鱼的焕彩个体！", {droi.x + 12, droi.y + 10, 260, 30}, 0.99}};
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = plain_dlg.clone();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = true;
        sopts.max_dialogue_dismiss_clicks = 1;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_radiant);
        EXPECT_TRUE(settled.is_new_catch);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("青鱼"));
    }

    // C2-a: 左栏通用「获得经验 +50」/「获得物品」（无鱼名）绝不单独凭「获得」放行 Caught！
    {
        Issue16Clock clk;
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.w >= 600) return {};
            return {{"获得经验 +50", {20, 20, 120, 24}, 0.98}};
        });
        petit::TaskContext ctx{};
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.end_frame = make_base_frame(1280, 720, true);
        const petit::Rect tcrop = petit::catch_toast_capture_roi(mapper.roi("catch_toast"), 1280, 720);
        rr.catch_toast_frames.push_back({rr.end_frame.crop(tcrop), tcrop});

        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.max_post_wait_s = 0.0;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
        EXPECT_FALSE(settled.fish_name.has_value());
    }

    // C2-b: 左栏「获得 花尾燕缸 x1」（含真实鱼名）仍走快速路径判 Caught 且 snap_ocr_calls == 0（严守 C3 边界）。
    {
        const petit::Rect snap_roi = petit::detail::line_snap_roi(mapper);
        Issue16Clock clk;
        int snap_ocr_calls = 0;
        Issue16Ocr ocr([&](const petit::ImageView& view, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if ((view.width() == snap_roi.w && view.height() == snap_roi.h) || roi.w >= 600) {
                ++snap_ocr_calls;
                return {};
            }
            return {{"获得 花尾燕缸 x1", {20, 20, 140, 24}, 0.98}};
        });
        petit::TaskContext ctx{};
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.end_frame = make_base_frame(1280, 720, true);
        rr.snap_check_crops.push_back(rr.end_frame.crop(snap_roi));
        const petit::Rect tcrop = petit::catch_toast_capture_roi(mapper.roi("catch_toast"), 1280, 720);
        rr.catch_toast_frames.push_back({rr.end_frame.crop(tcrop), tcrop});

        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("花尾燕魟"));
        EXPECT_EQ(snap_ocr_calls, 0);
    }
}

PETIT_TEST(PondLineSnap1092GuardsStaleAndFriendToast) {
    petit::CoordMapper mapper(1280, 720);

    // 1) 好友/友邻渔获提示识别器单测
    EXPECT_TRUE(petit::is_friend_catch_toast_text("好友热贝尔钓到了虹鳟鱼"));
    EXPECT_TRUE(petit::is_friend_catch_toast_text("友邻 鹤玉 获得了 蓝鳍金枪鱼"));
    EXPECT_FALSE(petit::is_friend_catch_toast_text("获得 虹鳟鱼 x1"));

    // 2) #1092-a：鱼塘跑鱼回空闲时左栏仅有好友钓获气泡（含真鱼名且视觉曾弹出），绝不可误计为本人钓获！
    {
        Issue16Clock clk;
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.w >= 600) return {};
            return {{"好友热贝尔钓到了 虹鳟鱼", {roi.x + 20, roi.y + 8, 160, 24}, 0.98}};
        });
        petit::TaskContext ctx{};
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.saw_toast_visual_pop_in = true;
        rr.end_frame = make_base_frame(1280, 720, true);
        const petit::Rect tcrop = petit::catch_toast_capture_roi(mapper.roi("catch_toast"), 1280, 720);
        rr.catch_toast_frames.push_back({rr.end_frame.crop(tcrop), tcrop});

        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = true;
        sopts.allow_visual_toast_fallback = true;
        sopts.max_post_wait_s = 0.0;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
        EXPECT_FALSE(settled.fish_name.has_value());
    }

    // 3) #1092-b：起竿首帧左栏已有上一竿残余气泡（had_stale_baseline_toast=true）且本竿无新弹出，
    //    即使 end_frame 左栏仍残留上一竿鱼名，也绝不可误计为本竿钓获！
    {
        Issue16Clock clk;
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.w >= 600) return {};
            return {{"获得 虹鳟鱼 x1", {roi.x + 20, roi.y + 8, 140, 24}, 0.98}};
        });
        petit::TaskContext ctx{};
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.had_stale_baseline_toast = true;
        rr.saw_toast_visual_pop_in = false;
        rr.end_frame = make_base_frame(1280, 720, true);

        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = true;
        sopts.allow_visual_toast_fallback = true;
        sopts.max_post_wait_s = 0.0;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
        EXPECT_FALSE(settled.fish_name.has_value());
    }
}

// 9. Commit 1 回归：center_toast 胶囊视觉门控（正常海面/分裂亮暗帧 0 OCR；胶囊帧 100% 触发 OCR；节流与同帧缓存生效）。
PETIT_TEST(CenterToastPillGateAndBagFullThrottle) {
    petit::CoordMapper mapper(1280, 720);
    Issue16Clock clk;
    int ocr_calls = 0;
    Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        ++ocr_calls;
        if (roi == mapper.roi("center_toast")) {
            return {{"背包已满，请先清理", {460, 190, 260, 32}, 0.99}};
        }
        return {};
    });
    petit::TaskContext ctx{};
    ctx.clock = &clk;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;

    // 9a. 正常蓝海帧：0 次 OCR。
    petit::Image sea(1280, 720, 3);
    sea.fill_bgr(195, 125, 18);
    EXPECT_FALSE(petit::fishing_core::has_center_toast_pill(sea.view(), mapper));
    double last_ocr_t = -1e9;
    EXPECT_FALSE(petit::fishing_core::check_bag_full(ctx, sea.view(), &last_ocr_t, 0.8));
    EXPECT_EQ(ocr_calls, 0);

    // 9b. “左暗树 + 右亮天”伪分裂帧：不误触发 OCR。
    petit::Image split(1280, 720, 3);
    split.fill_bgr(100, 140, 110);
    split.fill_rect_bgr({280, 140, 160, 80}, 45, 48, 50);
    split.fill_rect_bgr({760, 140, 220, 80}, 240, 242, 245);
    EXPECT_FALSE(petit::fishing_core::has_center_toast_pill(split.view(), mapper));
    EXPECT_FALSE(petit::fishing_core::check_bag_full(ctx, split.view(), &last_ocr_t, 0.8));
    EXPECT_EQ(ocr_calls, 0);

    // 9b-2. 海岸暗青海水+白色浪花碎沫 / 深绿松树影+亮白雪地斑点：严禁误放行 OCR（根治海岸巡逻每秒误 OCR）。
    {
        petit::Image surf_rocks(1280, 720, 3);
        surf_rocks.fill_bgr(112, 92, 74); // 暗青海水背景（旧 <135/|r-b|<=40 阈值会误判为暗炭）
        surf_rocks.fill_rect_bgr({420, 175, 220, 32}, 235, 238, 240); // 海浪白沫
        EXPECT_FALSE(petit::fishing_core::has_center_toast_pill(surf_rocks.view(), mapper));

        petit::Image pine_snow(1280, 720, 3);
        pine_snow.fill_bgr(225, 228, 230); // 雪地背景
        // 左侧不规则深炭松树影 + 右侧另一棵树影，中间夹着大片亮雪（非连续胶囊）
        pine_snow.fill_rect_bgr({300, 150, 70, 60}, 45, 50, 48);
        pine_snow.fill_rect_bgr({780, 150, 70, 60}, 45, 50, 48);
        EXPECT_FALSE(petit::fishing_core::has_center_toast_pill(pine_snow.view(), mapper));
    }

    // 9c. 真实风格深炭胶囊 + 内部白字：首帧立即放行 OCR（前序无胶囊帧不消耗节流窗），并识别背包满。
    petit::Image pill = sea.clone();
    pill.fill_rect_bgr({430, 180, 420, 52}, 42, 46, 52);
    for (int i = 0; i < 6; ++i) {
        pill.fill_rect_bgr({468 + i * 58, 194, 34, 22}, 238, 240, 244);
    }
    EXPECT_TRUE(petit::fishing_core::has_center_toast_pill(pill.view(), mapper));
    EXPECT_TRUE(petit::fishing_core::check_bag_full(ctx, pill.view(), &last_ocr_t, 0.8));
    EXPECT_EQ(ocr_calls, 1);

    // 9c-2. 细笔画（2px 宽竖画）短文字胶囊：2px 步长仍稳定放行。
    petit::Image thin_pill = sea.clone();
    thin_pill.fill_rect_bgr({470, 184, 340, 44}, 48, 52, 58);
    for (int i = 0; i < 4; ++i) {
        thin_pill.fill_rect_bgr({530 + i * 44, 194, 2, 18}, 235, 238, 242);
    }
    EXPECT_TRUE(petit::fishing_core::has_center_toast_pill(thin_pill.view(), mapper));

    // 9d. 节流窗内（0.4s < 0.8s）重复胶囊帧：跳过 OCR；过窗后（+0.5s => 0.9s）再次放行。
    clk.t += 0.4;
    EXPECT_FALSE(petit::fishing_core::check_bag_full(ctx, pill.view(), &last_ocr_t, 0.8));
    EXPECT_EQ(ocr_calls, 1);
    clk.t += 0.5;
    EXPECT_TRUE(petit::fishing_core::check_bag_full(ctx, pill.view(), &last_ocr_t, 0.8));
    EXPECT_EQ(ocr_calls, 2);

    // 9e. 同帧挂载 ScopedFramePerception：连续两次调用仅触发 1 次 OCR。
    petit::perception::FramePerception fp;
    fp.reset_for_frame(pill.view(), 42u);
    petit::perception::onnx::ScopedFramePerception scope(fp);
    const auto t1 = petit::fishing_core::ocr_center_toast_cached(ctx, pill.view());
    const auto t2 = petit::fishing_core::ocr_center_toast_cached(ctx, pill.view());
    EXPECT_EQ(ocr_calls, 3);
    EXPECT_EQ(t1.size(), 1u);
    EXPECT_EQ(t2.size(), 1u);
}

// 13. 回归：真实双行焕彩气泡（「呼、哈……更好的生态让生物焕发了新光彩！」+「钓到了难得一见的红月雷龙的焕彩个体！」）、
//     青色低对比度 OCR 拆框乱序、形近错字容错、鱼塘严格模式、以及逐字打字（Typing）补等稳定后截完整帧。
PETIT_TEST(RadiantTwoLineDialogueOcrSplitTypoAndTypewriterSettle) {
    // 13a. 实机双行文本、形近错字、截断残字均准确识别焕彩与鱼名，且绝不误判「薄荷炫彩灯鱼」。
    {
        const auto info_exact = petit::extract_catch_info(
            {"呼、哈……更好的生态让生物焕发了新光彩！", "钓到了难得一见的红月雷龙的焕彩个体！"},
            /*dialogue_only=*/true);
        EXPECT_TRUE(info_exact.is_radiant);
        EXPECT_FALSE(info_exact.has_new_cue);
        EXPECT_EQ(info_exact.name.value_or(""), std::string("红月雷龙"));

        const auto info_typo1 = petit::extract_catch_info(
            {"钓到了难得一见的红月雷龙的换彩个体"}, /*dialogue_only=*/true);
        EXPECT_TRUE(info_typo1.is_radiant);
        EXPECT_EQ(info_typo1.name.value_or(""), std::string("红月雷龙"));

        const auto info_typo2 = petit::extract_catch_info(
            {"钓到了难得一见的红月雷龙的炫彩个体！"}, /*dialogue_only=*/true);
        EXPECT_TRUE(info_typo2.is_radiant);
        EXPECT_EQ(info_typo2.name.value_or(""), std::string("红月雷龙"));

        const auto info_trunc = petit::extract_catch_info(
            {"钓到了难得一见的红月雷龙的焕彩"}, /*dialogue_only=*/true);
        EXPECT_TRUE(info_trunc.is_radiant);
        EXPECT_EQ(info_trunc.name.value_or(""), std::string("红月雷龙"));

        const auto info_line1_only = petit::extract_catch_info(
            {"呼、哈……更好的生态让生物焕发了新光彩！"}, /*dialogue_only=*/true);
        EXPECT_TRUE(info_line1_only.is_radiant);
        EXPECT_TRUE(petit::fishing_core::has_new_catch_dialogue_evidence(
            {"呼、哈……更好的生态让生物焕发了新光彩！"}));

        // 严守红线：鱼名中的「薄荷炫彩灯鱼」绝不可被误判为焕彩。
        EXPECT_FALSE(petit::is_radiant_catch_text({"获得了薄荷炫彩灯鱼"}));
        EXPECT_FALSE(petit::is_radiant_catch_text({"钓到了难得一见的薄荷炫彩灯鱼！"}));
        const auto info_mint = petit::extract_catch_info(
            {"钓到了难得一见的薄荷炫彩灯鱼！"}, /*dialogue_only=*/true);
        EXPECT_FALSE(info_mint.is_radiant);
        EXPECT_EQ(info_mint.name.value_or(""), std::string("薄荷炫彩灯鱼"));
    }

    petit::CoordMapper mapper(1280, 720);
    petit::DialogueDetector dd;
    const petit::Rect droi = mapper.bottom_anchored_roi("dialogue_text", 4);
    auto make_bubble_frame = [&](std::uint8_t marker_r) {
        petit::Image img = make_base_frame(1280, 720, false);
        img.fill_rect_bgr({10, 10, 20, 20}, 0, 0, marker_r);
        img.fill_rect_bgr({360, 535, 560, 145}, 208, 228, 233); // 实机奶油底色
        img.fill_rect_bgr({403, 555, 459, 17}, 115, 148, 159);  // 第 1 行棕色文字
        img.fill_rect_bgr({427, 598, 410, 18}, 179, 182, 120);  // 第 2 行青色高亮文字
        return img;
    };

    // 13b. 鱼塘严格模式：青色字拆框且按 score 降序乱序返回（红月雷龙排在钓到了前面），
    //      必须按阅读顺序重组并正确识别 is_radiant=true + name="红月雷龙"。
    for (bool strict_pond : {true, false}) {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi != droi) return {};
            // 故意按 score 乱序排列拆框结果，模拟 MaaOcrProvider 返回顺序。
            return {
                {"红月雷龙", {droi.x + 255, droi.y + 78, 86, 18}, 0.99},
                {"的焕彩个体！", {droi.x + 345, droi.y + 78, 110, 18}, 0.97},
                {"钓到了难得一见的", {droi.x + 102, droi.y + 78, 148, 18}, 0.95},
                {"呼、哈……更好的生态让生物焕发了新光彩！", {droi.x + 78, droi.y + 35, 459, 17}, 0.93},
            };
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = make_bubble_frame(10);
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = false;
        sopts.radiant_screenshot = true;
        sopts.strict_pond_result = strict_pond;
        sopts.max_dialogue_dismiss_clicks = 1;

        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_radiant);
        EXPECT_FALSE(settled.is_new_catch);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("红月雷龙"));
    }

    // 13b2. 非传递阶梯 y_mid（Δy=8 <= line_tol=10，但首尾 Δy=16 > 10，旧比较器形成 A<C<B<A 环）严格弱序安全回归，
    //       以及行内轻微抖动（Δy<=8）按阅读顺序还原完整鱼名与焕彩标志。
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi != droi) return {};
            return {
                {"的焕彩个体！", {droi.x + 345, droi.y + 62, 110, 18}, 0.99},
                {"红月雷龙", {droi.x + 255, droi.y + 70, 86, 18}, 0.98},
                {"钓到了难得一见的", {droi.x + 102, droi.y + 78, 148, 18}, 0.97},
            };
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = make_bubble_frame(11);
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = false;
        sopts.radiant_screenshot = true;
        sopts.strict_pond_result = true;
        sopts.max_dialogue_dismiss_clicks = 1;

        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_radiant);
    }
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi != droi) return {};
            return {
                {"的焕彩个体！", {droi.x + 345, droi.y + 70, 110, 18}, 0.99},
                {"红月雷龙", {droi.x + 255, droi.y + 66, 86, 18}, 0.98},
                {"钓到了难得一见的", {droi.x + 102, droi.y + 62, 148, 18}, 0.97},
            };
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = make_bubble_frame(12);
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = false;
        sopts.radiant_screenshot = true;
        sopts.strict_pond_result = true;
        sopts.max_dialogue_dismiss_clicks = 1;

        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_radiant);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("红月雷龙"));
    }

    // 13c. 鱼塘严格模式：仅识别出第 1 行「呼、哈……更好的生态让生物焕发了新光彩！」（鱼名未识别出），
    //      依然必须判 Caught + is_radiant=true，禁止因鱼名缺失清零 is_radiant 吞掉自动截图！
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi != droi) return {};
            return {{"呼、哈……更好的生态让生物焕发了新光彩！", {droi.x + 78, droi.y + 35, 459, 17}, 0.94}};
        });
        petit::TaskContext ctx{};
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = make_bubble_frame(20);
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = false;
        sopts.radiant_screenshot = true;
        sopts.strict_pond_result = true;
        sopts.max_dialogue_dismiss_clicks = 1;

        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_radiant);
        EXPECT_FALSE(settled.is_new_catch);
    }

    // 13d. 逐字打字（Typing）首帧仅出现「呼、哈……」，补等 1 拍后第 1/2 行完整浮现，
    //      必须补判 Caught + is_radiant=true + name="红月雷龙"，并将完整实拍帧存入 radiant_live_frame。
    {
        Issue16Clock clk;
        Issue16Touch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        const petit::Image frame_partial = make_bubble_frame(30);
        const petit::Image frame_complete = make_bubble_frame(200);
        Issue16Frames frames([&](int idx) {
            return (idx == 0) ? frame_complete.clone() : make_base_frame(1280, 720, true);
        });
        Issue16Ocr ocr([&](const petit::ImageView& view, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi != droi) return {};
            const int marker = static_cast<int>(view.row(15)[15 * 3 + 2]);
            if (marker < 100) {
                return {{"呼、哈……", {droi.x + 78, droi.y + 35, 90, 17}, 0.91}};
            }
            return {
                {"呼、哈……更好的生态让生物焕发了新光彩！", {droi.x + 78, droi.y + 35, 459, 17}, 0.93},
                {"钓到了难得一见的红月雷龙的焕彩个体！", {droi.x + 102, droi.y + 78, 410, 18}, 0.99},
            };
        });
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.dialogue = &dd;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::NewCatch;
        rr.dialogue_frame = frame_partial.clone();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.radiant_screenshot = true;
        sopts.strict_pond_result = false;
        sopts.max_dialogue_dismiss_clicks = 1;

        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_TRUE(settled.is_radiant);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("红月雷龙"));
        EXPECT_FALSE(settled.radiant_live_frame.empty());
        EXPECT_EQ(static_cast<int>(settled.radiant_live_frame.row(15)[15 * 3 + 2]), 200);
    }
}

// 14. 钓后卡顿根治回归：
//     14a) 开启 radiant_screenshot 时，普通鱼在第 1 帧扫完 primary/wide 确认鱼名后必须立刻早退（零断线大框、零补等循环）；
//     14b) AsyncCatchSettler 后台异步结算：主线程 <1ms 提交返回，后台完成鱼名识别与指标发射，drain() 后计数 100% 一致。
PETIT_TEST(RadiantScreenshotNormalFishEarlyExitsAndAsyncCatchSettlerDrainsCleanly) {
    petit::CoordMapper mapper(1280, 720);

    // 14a: radiant_screenshot=true 普通鱼早退回归（禁止扫完所有候选帧与 1.2s 补等窗口）
    {
        Issue16Clock clk;
        int ocr_calls = 0;
        int live_captures = 0;
        Issue16Frames frames([&](int) {
            ++live_captures;
            return make_base_frame(1280, 720, true);
        });
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            ++ocr_calls;
            return {{"获得了蓝唐王鱼 +1", {20, 10, 140, 24}, 0.96}};
        });

        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.saw_toast_visual_pop_in = true;
        petit::CatchToastFrame tf{};
        tf.img = make_base_frame(300, 120, true);
        tf.origin = {0, 240, 300, 120};
        rr.catch_toast_frames.push_back(tf);
        rr.catch_toast_frames.push_back(tf);
        rr.end_frame = make_base_frame(1280, 720, true);
        rr.snap_check_crops.push_back(make_base_frame(400, 200, true));

        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.radiant_screenshot = true;
        sopts.strict_pond_result = false;
        sopts.max_post_wait_s = 1.20;

        const double t0 = clk.now_s();
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("蓝唐王鱼"));
        EXPECT_FALSE(settled.is_radiant);
        // 仅在第 1 帧执行 primary + wide 两次 OCR 即立刻早退，绝不进入补等循环或抓帧。
        EXPECT_TRUE(ocr_calls <= 2);
        EXPECT_EQ(live_captures, 0);
        EXPECT_NEAR(clk.now_s() - t0, 0.0, 1e-9);
    }

    // 14b: AsyncCatchSettler 后台异步 OCR + drain 计数与指标一致性回归
    {
        std::vector<std::string> logs;
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"钓到了小丑鱼", {20, 10, 140, 24}, 0.97}};
        });
        petit::AsyncCatchSettler settler(&ocr, [&](std::string_view line) {
            logs.emplace_back(line);
        });

        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.saw_toast_visual_pop_in = true;
        rr.end_frame = make_base_frame(1280, 720, true);

        petit::fishing_core::AsyncCatchJob job{};
        job.rr = std::move(rr);
        job.settle_opts.ocr_catch_name = true;
        job.settle_opts.radiant_screenshot = false;
        job.settle_opts.strict_pond_result = false;
        job.settle_opts.allow_visual_toast_fallback = true;
        job.mapper = mapper;
        job.ocr_catch_name = true;
        job.task = "PetitInlandLakeFishing";
        job.mode = "pond";
        job.session_id = "test_async_1";
        job.log_prefix = "巡逻上鱼：";
        job.log_suffix = "｜累计上鱼 1";
        job.casts = 1;
        job.catches = 1;

        std::string applied_name;
        int applied_count = 0;
        job.on_main_thread_apply = [&](const petit::detail::SettleReelResult& s,
                                       const std::optional<std::string>& name) {
            if (s.outcome == petit::detail::SettledReelOutcome::Caught) {
                ++applied_count;
                applied_name = name.value_or("");
            }
        };

        petit::fishing_core::submit_async_catch_job(settler, std::move(job));
        settler.drain();

        EXPECT_EQ(applied_count, 1);
        EXPECT_EQ(applied_name, std::string("小丑鱼"));
        EXPECT_EQ(count_fish_catch_metrics(logs), 1);
        EXPECT_TRUE(logs_contain(logs, "巡逻上鱼：小丑鱼"));
    }

    // 14c: Shift-Left RAII ScopedDrain 在栈上结果对象析构前（含提前错误返回路径）强制排空，杜绝悬空指针 SIGSEGV 且不丢末条鱼名
    {
        std::vector<std::string> logs;
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect&) -> std::vector<petit::OcrHit> {
            return {{"获得了罗非鱼 +1", {20, 10, 140, 24}, 0.98}};
        });
        petit::AsyncCatchSettler settler(&ocr, [&](std::string_view line) {
            logs.emplace_back(line);
        });

        auto run_early_exit = [&]() -> petit::PatrolFishingResult {
            petit::PatrolFishingResult out{};
            petit::AsyncCatchSettler::ScopedDrain guard(&settler);
            out.total_catches = 1;

            petit::ReelResult rr{};
            rr.outcome = petit::ReelOutcome::Caught;
            rr.saw_toast_visual_pop_in = true;
            rr.end_frame = make_base_frame(1280, 720, true);

            petit::fishing_core::AsyncCatchJob job{};
            job.rr = std::move(rr);
            job.settle_opts.ocr_catch_name = true;
            job.settle_opts.allow_visual_toast_fallback = true;
            job.mapper = mapper;
            job.ocr_catch_name = true;
            job.task = "PetitInlandLakeFishing";
            job.mode = "pond";
            job.session_id = "test_async_scoped_drain";
            job.log_prefix = "巡逻上鱼：";
            job.log_suffix = "｜累计上鱼 1";
            job.casts = 1;
            job.catches = 1;
            petit::PatrolFishingResult* out_ptr = &out;
            job.on_main_thread_apply = [out_ptr](const petit::detail::SettleReelResult& s,
                                                 const std::optional<std::string>& name) {
                if (s.outcome == petit::detail::SettledReelOutcome::Caught && name.has_value()) {
                    ++out_ptr->harvest_counts[*name];
                }
            };
            petit::fishing_core::submit_async_catch_job(settler, std::move(job));
            // 模拟 eat_food_not_configured 提前返回：不手动调用 drain()，全靠 ScopedDrain 先于 out 析构排空
            out.ok = false;
            out.error_code = "eat_food_not_configured";
            return out;
        };

        const auto res = run_early_exit();
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.total_catches, 1);
        EXPECT_EQ(res.harvest_counts.count("罗非鱼"), 1u);
        EXPECT_EQ(res.harvest_counts.at("罗非鱼"), 1);
        EXPECT_EQ(settler.pending_count(), 0u);
    }
}

// 15. 左下角同岛联机玩家捕获播报与非水生物种防护回归：
//     - wide_roi 底边严格不向下越过 catch_toast.bottom()，避免侵入左下角联机播报区；
//     - 无“好友/钓到”前缀的联机双行（六星步甲 + 昵称 / 双带狐狸鱼 + 低置信度灰色昵称）均拦截且不触发视觉吐司兜底；
//     - 孤立非水生/昆虫（六星步甲、盘鲍）由图鉴物种类别直接拒收；
//     - 混合叠层救回本人鱼获；正常单行/双行（尺寸/重量/星级/新图鉴/焕彩）与新图鉴对话 100% 正常放行。
PETIT_TEST(MultiplayerBroadcastAndNonFishCatalogGuard) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Rect primary = mapper.roi("catch_toast"); // (55, 380, 220, 68) -> bottom = 448

    petit::HarvestCatalog cat;
    const auto load_res = cat.load_from_json(R"({
        "species": [
            {"id":"41288","kind":"fish","name":"双带狐狸鱼","rarity":"purple"},
            {"id":"41002","kind":"fish","name":"虹鳟鱼","rarity":"normal"},
            {"id":"41099","kind":"fish","name":"红月雷龙","rarity":"gold"},
            {"id":"41299","kind":"fish","name":"巨型黄貂鱼","name_tw":"巨型黃貂魚","rarity":"gold"},
            {"id":"44084","kind":"insect","name":"六星步甲","rarity":"normal"},
            {"id":"42010","kind":"shore","name":"盘鲍","rarity":"normal"}
        ]
    })");
    EXPECT_TRUE(load_res.ok());

    auto make_toast_rr = [&]() {
        petit::ReelResult rr{};
        rr.outcome = petit::ReelOutcome::Caught;
        rr.saw_toast_visual_pop_in = true;
        rr.end_frame = make_base_frame(1280, 720, true);
        const petit::Rect tcrop = petit::catch_toast_capture_roi(primary, 1280, 720);
        rr.catch_toast_frames.push_back({rr.end_frame.crop(tcrop), tcrop});
        return rr;
    };

    // 15a. wide_roi 底边严格对齐 primary_roi.bottom()，位于其下方的联机播报（y=452..474）绝不被扫到。
    {
        Issue16Clock clk;
        int max_scanned_bottom = 0;
        Issue16Ocr ocr([&](const petit::ImageView& view, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            // 若在 full frame 上扫，直接检验全帧 roi.bottom()；若在 tcrop 上扫，换算回全帧坐标。
            const petit::Rect tcrop = petit::catch_toast_capture_roi(primary, 1280, 720);
            const int full_bottom = (view.width() == 1280) ? roi.bottom() : (tcrop.y + roi.bottom());
            if (roi.w < 500) {
                max_scanned_bottom = std::max(max_scanned_bottom, full_bottom);
            }
            if (full_bottom >= 460) {
                return {{"双带狐狸鱼", {roi.x + 16, roi.bottom() - 22, 110, 20}, 0.96}};
            }
            return {};
        });
        petit::TaskContext ctx{};
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        const petit::ReelResult rr = make_toast_rr();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = true;
        sopts.max_post_wait_s = 0.0;
        sopts.harvest_catalog = &cat;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
        EXPECT_TRUE(max_scanned_bottom <= primary.bottom());
    }

    // 15b. 同岛联机双行播报（六星步甲 + 玩家昵称、双带狐狸鱼 + 含“星”字灰色低分玩家昵称）在 strict 与非 strict 下均拦截。
    for (bool strict_pond : {true, false}) {
        struct Case {
            const char* main_text;
            const char* nick_text;
            double nick_score;
        };
        const Case cases[] = {
            {"六星步甲", "小熊饼干", 0.86},
            {"双带狐狸鱼", "星海小橘", 0.42},
            {"双带狐狸鱼 x1", "Alice", 0.48},
        };
        for (const auto& c : cases) {
            Issue16Clock clk;
            Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi.w >= 600) return {};
                return {
                    {c.main_text, {roi.x + 18, roi.y + 10, 118, 22}, 0.96},
                    {c.nick_text, {roi.x + 20, roi.y + 35, 78, 15}, c.nick_score},
                };
            });
            petit::TaskContext ctx{};
            ctx.clock = &clk;
            ctx.mapper = &mapper;
            ctx.ocr = &ocr;

            const petit::ReelResult rr = make_toast_rr();
            petit::detail::SettleReelOptions sopts{};
            sopts.ocr_catch_name = true;
            sopts.strict_pond_result = strict_pond;
            sopts.allow_visual_toast_fallback = true;
            sopts.max_post_wait_s = 0.0;
            sopts.harvest_catalog = &cat;
            const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
            EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
            EXPECT_FALSE(settled.fish_name.has_value());
            EXPECT_FALSE(settled.confirmed_by_visual_toast);
        }
    }

    // 15c. 孤立昆虫/赶海物种（无昵称检出，如仅扫出「六星步甲」或「盘鲍」）由图鉴物种分类直接拒收。
    for (bool strict_pond : {true, false}) {
        for (const char* non_fish : {"六星步甲", "盘鲍"}) {
            Issue16Clock clk;
            Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi.w >= 600) return {};
                return {{non_fish, {roi.x + 18, roi.y + 12, 100, 22}, 0.97}};
            });
            petit::TaskContext ctx{};
            ctx.clock = &clk;
            ctx.mapper = &mapper;
            ctx.ocr = &ocr;

            const petit::ReelResult rr = make_toast_rr();
            petit::detail::SettleReelOptions sopts{};
            sopts.ocr_catch_name = true;
            sopts.strict_pond_result = strict_pond;
            sopts.allow_visual_toast_fallback = true;
            sopts.max_post_wait_s = 0.0;
            sopts.harvest_catalog = &cat;
            const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
            EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
            EXPECT_FALSE(settled.fish_name.has_value());
        }
    }

    // 15d. 混合叠层：下槽联机播报（双带狐狸鱼 + 昵称）与上槽玩家真实鱼获（虹鳟鱼）同现时，剔除联机槽并救回本人鱼获。
    {
        Issue16Clock clk;
        Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.w >= 600) return {};
            if (roi.h < 100) {
                // primary_roi 内只有联机播报
                return {
                    {"双带狐狸鱼", {roi.x + 18, roi.y + 10, 110, 22}, 0.96},
                    {"星海小橘", {roi.x + 20, roi.y + 35, 76, 15}, 0.45},
                };
            }
            // wide_roi 同时覆盖上槽本人鱼获与下槽联机播报
            return {
                {"虹鳟鱼", {roi.x + 18, roi.y + 18, 86, 22}, 0.97},
                {"双带狐狸鱼", {roi.x + 18, roi.y + 78, 110, 22}, 0.96},
                {"星海小橘", {roi.x + 20, roi.y + 103, 76, 15}, 0.45},
            };
        });
        petit::TaskContext ctx{};
        ctx.clock = &clk;
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        const petit::ReelResult rr = make_toast_rr();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = true;
        sopts.max_post_wait_s = 0.0;
        sopts.harvest_catalog = &cat;
        const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
        EXPECT_EQ(settled.fish_name.value_or(""), std::string("虹鳟鱼"));
    }

    // 15e. 合法玩家鱼获吐司 100% 放行：单行真鱼、未入库新鱼种、双行（尺寸/重量/星级/新图鉴/焕彩，正序与逆序）。
    for (bool strict_pond : {true, false}) {
        struct ValidCase {
            const char* line1;
            const char* line2; // nullptr 表示单行
            const char* expect_name;
            bool expect_radiant;
        };
        const ValidCase valid_cases[] = {
            {"双带狐狸鱼", nullptr, "双带狐狸鱼", false},
            {"星海新斑鱼", nullptr, "星海新斑鱼", false},
            {"双带狐狸鱼", "32.5cm", "双带狐狸鱼", false},
            {"双带狐狸鱼", "1.8kg", "双带狐狸鱼", false},
            {"双带狐狸鱼", "3星", "双带狐狸鱼", false},
            {"双带狐狸鱼", "新图鉴", "双带狐狸鱼", false},
            {"红月雷龙", "【焕彩】", "红月雷龙", true},
            {"【焕彩】", "红月雷龙", "红月雷龙", true},
            {"【焕彩】红月雷龙", nullptr, "红月雷龙", true},
            {"巨型黃貂魚", nullptr, "巨型黄貂鱼", false},
        };
        for (const auto& vc : valid_cases) {
            Issue16Clock clk;
            Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi.w >= 600) return {};
                std::vector<petit::OcrHit> out;
                out.push_back({vc.line1, {roi.x + 18, roi.y + 10, 118, 22}, 0.96});
                if (vc.line2 != nullptr) {
                    out.push_back({vc.line2, {roi.x + 20, roi.y + 35, 86, 16}, 0.92});
                }
                return out;
            });
            petit::TaskContext ctx{};
            ctx.clock = &clk;
            ctx.mapper = &mapper;
            ctx.ocr = &ocr;

            const petit::ReelResult rr = make_toast_rr();
            petit::detail::SettleReelOptions sopts{};
            sopts.ocr_catch_name = true;
            sopts.radiant_screenshot = vc.expect_radiant;
            sopts.strict_pond_result = strict_pond;
            sopts.max_post_wait_s = 0.0;
            sopts.harvest_catalog = &cat;
            const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
            EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Caught);
            EXPECT_EQ(settled.fish_name.value_or(""), std::string(vc.expect_name));
            EXPECT_EQ(settled.is_radiant, vc.expect_radiant);
        }
    }

    // 15f. 复合主行联机播报（【焕彩】红月雷龙 / 巨型黃貂魚 + 昵称）与混合叠层复合焕彩防误判回归。
    for (bool strict_pond : {true, false}) {
        const std::pair<const char*, const char*> composite_friend_cases[] = {
            {"【焕彩】红月雷龙", "星海小橘"},
            {"新图鉴 虹鳟鱼", "路人甲"},
            {"巨型黃貂魚", "路人甲"},
            {"【焕彩】六星步甲", "路人甲"},
        };
        for (const auto& fc : composite_friend_cases) {
            Issue16Clock clk;
            Issue16Ocr ocr([&](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
                if (roi.w >= 600) return {};
                return {
                    {fc.first, {roi.x + 18, roi.y + 10, 128, 22}, 0.96},
                    {fc.second, {roi.x + 20, roi.y + 35, 76, 15}, 0.45},
                };
            });
            petit::TaskContext ctx{};
            ctx.clock = &clk;
            ctx.mapper = &mapper;
            ctx.ocr = &ocr;

            const petit::ReelResult rr = make_toast_rr();
            petit::detail::SettleReelOptions sopts{};
            sopts.ocr_catch_name = true;
            sopts.radiant_screenshot = true;
            sopts.strict_pond_result = strict_pond;
            sopts.max_post_wait_s = 0.0;
            sopts.harvest_catalog = &cat;
            const auto settled = petit::detail::settle_reel_outcome(ctx, rr, sopts);
            EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
            EXPECT_FALSE(settled.fish_name.has_value());
            EXPECT_FALSE(settled.is_radiant);
        }
    }

    // 15g. 离线结算路径（AsyncCatchSettler / settle_reel_outcome_offline_ocr）同步校验图鉴拒收昆虫、放行真鱼。
    {
        Issue16Ocr ocr([](const petit::ImageView&, const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            if (roi.w >= 600) return {};
            return {
                {"六星步甲", {roi.x + 18, roi.y + 10, 92, 22}, 0.97},
                {"路人甲", {roi.x + 20, roi.y + 35, 62, 15}, 0.55},
            };
        });
        petit::TaskContext ctx{};
        ctx.mapper = &mapper;
        ctx.ocr = &ocr;

        const petit::ReelResult rr = make_toast_rr();
        petit::detail::SettleReelOptions sopts{};
        sopts.ocr_catch_name = true;
        sopts.strict_pond_result = true;
        sopts.allow_visual_toast_fallback = true;
        sopts.harvest_catalog = &cat;
        const auto settled = petit::detail::settle_reel_outcome_offline_ocr(ctx, rr, sopts);
        EXPECT_EQ(settled.outcome, petit::detail::SettledReelOutcome::Escaped);
        EXPECT_FALSE(settled.fish_name.has_value());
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
