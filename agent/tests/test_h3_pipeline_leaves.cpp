#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/h3_pipeline_leaves.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/maa_agent_runtime.hpp"
#include "petit/maa_api_dispatch.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/png_loader.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/task_star_visit.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

#define EXPECT_TRUE(cond)                                                                              \
    do {                                                                                               \
        if (!(cond)) {                                                                                 \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #cond << ")\n";           \
            std::exit(1);                                                                              \
        }                                                                                              \
    } while (0)

namespace {

using namespace petit;
using namespace petit::agent_rt;

class MockOcr final : public IOcrProvider {
public:
    std::vector<OcrHit> hits;
    bool filter_by_roi = true;
    std::vector<Rect> queried_rois;

    std::vector<OcrHit> recognize(const ImageView&, const Rect& roi) override {
        queried_rois.push_back(roi);
        if (!filter_by_roi) {
            return hits;
        }
        std::vector<OcrHit> out;
        for (const auto& h : hits) {
            if (h.box.empty()) {
                out.push_back(h);
                continue;
            }
            const Point c = h.box.center();
            if (c.x >= roi.x && c.x < roi.right() && c.y >= roi.y && c.y < roi.bottom()) {
                out.push_back(h);
            }
        }
        return out;
    }
};

class ScriptedClock final : public IClock {
public:
    double now = 100.0;
    double now_s() const override { return now; }
    void sleep_s(double seconds) override { now += std::max(0.0, seconds); }
};

class ScriptedFrames final : public IFrameSource {
public:
    std::vector<Image> frames;
    std::size_t idx = 0;

    Result<Image> capture() override {
        if (frames.empty()) {
            return Result<Image>::failure("no frame");
        }
        const std::size_t cur = std::min(idx, frames.size() - 1u);
        if (idx + 1u < frames.size()) {
            ++idx;
        }
        return Result<Image>::success(frames[cur].clone());
    }
};

class RecordingTouch final : public ITouchBackend {
public:
    std::vector<Point> clicks;
    std::vector<int> keys;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back(Point{x, y});
        return true;
    }
    bool click_short(int x, int y, int, int, int) override {
        clicks.push_back(Point{x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
    bool click_key(int keycode) override {
        keys.push_back(keycode);
        return true;
    }
};

class RecordingTextInput final : public IInputTextProvider {
public:
    std::vector<std::string> inputs;
    bool succeed = true;

    bool input_text(std::string_view text) override {
        inputs.emplace_back(text);
        return succeed;
    }
};

Image make_blank_frame(int w = 1280, int h = 720, std::uint8_t b = 40, std::uint8_t g = 45, std::uint8_t r = 50) {
    Image img(w, h, 3, 0);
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

void fill_rect_bgr(Image& img, Rect r, std::uint8_t b, std::uint8_t g, std::uint8_t r_ch) {
    const Rect c = r.clamped(img.width(), img.height());
    for (int y = c.y; y < c.bottom(); ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = c.x; x < c.right(); ++x) {
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r_ch;
        }
    }
}

void blit_image_bgr(Image& dst, const ImageView& src, int dst_x, int dst_y) {
    const Image bgr = to_bgr24(src);
    for (int y = 0; y < bgr.height(); ++y) {
        const int ty = dst_y + y;
        if (ty < 0 || ty >= dst.height()) continue;
        for (int x = 0; x < bgr.width(); ++x) {
            const int tx = dst_x + x;
            if (tx < 0 || tx >= dst.width()) continue;
            const std::uint8_t* sp = bgr.view().ptr(x, y);
            std::uint8_t* dp = dst.row(ty) + tx * 3;
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
}

Image make_synthetic_gift_badge(int size = 22) {
    Image img(size, size, 3, 0);
    const int half = size / 2;
    const int margin = std::max(2, size / 6);
    for (int y = 0; y < size; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < size; ++x) {
            // 完整连通的橙红外环 + 内部白色十字礼盒丝带（与真实 ui/gift_badge.png 拓扑一致）。
            const bool inside_inner =
                (x >= margin && x < size - margin && y >= margin && y < size - margin);
            const bool ribbon = inside_inner && (std::abs(x - half) <= 2 || std::abs(y - half) <= 2);
            if (ribbon) {
                row[x * 3 + 0] = 242;
                row[x * 3 + 1] = 244;
                row[x * 3 + 2] = 248;
            } else {
                row[x * 3 + 0] = 32;
                row[x * 3 + 1] = 108;
                row[x * 3 + 2] = 235;
            }
        }
    }
    return img;
}

Image make_textured_meteor_tpl(int size, bool flying) {
    Image img(size, size, 3, 0);
    for (int y = 0; y < size; ++y) {
        std::uint8_t* row = img.row(y);
        for (int x = 0; x < size; ++x) {
            const int dx = x - size / 2;
            const int dy = y - size / 2;
            const int r2 = dx * dx + dy * dy;
            if (flying) {
                const bool diag = std::abs(dx - dy) <= 4;
                const bool core = r2 <= (size * size) / 14;
                row[x * 3 + 0] = core ? 245 : (diag ? 210 : static_cast<std::uint8_t>(25 + (x * 5) % 40));
                row[x * 3 + 1] = core ? 220 : (diag ? 155 : static_cast<std::uint8_t>(30 + (y * 3) % 35));
                row[x * 3 + 2] = core ? 70 : (diag ? 45 : static_cast<std::uint8_t>(40 + ((x + y) * 3) % 30));
            } else {
                const bool cross = (std::abs(dx) <= 3 || std::abs(dy) <= 3);
                const bool ring = r2 >= (size * size) / 16 && r2 <= (size * size) / 7;
                row[x * 3 + 0] = ring ? 60 : (cross ? 130 : static_cast<std::uint8_t>(35 + (y * 4) % 35));
                row[x * 3 + 1] = ring ? 235 : (cross ? 200 : static_cast<std::uint8_t>(40 + (x * 4) % 35));
                row[x * 3 + 2] = ring ? 245 : (cross ? 240 : static_cast<std::uint8_t>(25 + ((x * 2 + y) * 3) % 30));
            }
        }
    }
    return img;
}

void test_safe_claim_button_reco() {
    ClaimVision::reset_profile_defaults();
    perception::UiLexicon::instance().reset_overrides();

    const Image frame = make_blank_frame(1280, 720);
    const CoordMapper mapper(1280, 720);
    MockOcr ocr;

    // 1) 整卡防氪金拦截：同卡邻域存在「充值 ¥68」或「购买」时，即使按钮写「领取」也必须拦截；
    //    远离 300px 的另一张安全卡片「领取」必须放行。
    ocr.hits = {
        {"充值 ¥68 超值礼", Rect{320, 200, 140, 32}, 0.96},
        {"领取", Rect{520, 205, 80, 32}, 0.99},
        {"每日签到福利", Rect{320, 390, 150, 32}, 0.95},
        {"领取", Rect{520, 395, 80, 32}, 0.92},
    };
    const RecoEvalResult safe_res = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"safe_claim","roi_720":[280,100,900,560]})");
    EXPECT_TRUE(safe_res.hit);
    EXPECT_TRUE(safe_res.box.y == 395);
    EXPECT_TRUE(safe_res.detail_json.find("\"safe\":true") != std::string::npos);

    // 2) 仅存在付费卡或已领取按钮时，必须返回未命中。
    ocr.hits = {
        {"开通高级通行证", Rect{360, 210, 150, 32}, 0.96},
        {"领取", Rect{560, 212, 80, 32}, 0.98},
        {"已领取", Rect{560, 360, 80, 32}, 0.99},
        {"购买", Rect{560, 480, 80, 32}, 0.99},
    };
    const RecoEvalResult blocked_res = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"safe_claim","roi_720":[280,100,900,560]})");
    EXPECT_TRUE(!blocked_res.hit);

    // 3) extra_forbid 拦截自定义禁词，并验证「一键领取」优先于普通「领取」。
    ocr.hits = {
        {"限时礼包", Rect{360, 200, 110, 32}, 0.96},
        {"一键领取", Rect{520, 205, 100, 32}, 0.94},
        {"领取", Rect{520, 420, 80, 32}, 0.98},
    };
    const RecoEvalResult extra_res = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr,
        R"({"mode":"safe_claim","roi_720":[280,100,900,560],"extra_forbid":["限时礼包"]})");
    EXPECT_TRUE(extra_res.hit);
    EXPECT_TRUE(extra_res.box.y == 420);

    // 4) reward_popup：安全领奖弹窗命中返回安全空白框；夹带付费/退出词时阻断返回未命中。
    ocr.hits = {
        {"获得物品", Rect{560, 130, 160, 40}, 0.98},
        {"点击屏幕继续", Rect{520, 620, 240, 36}, 0.97},
    };
    const RecoEvalResult popup_ok = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"reward_popup"})");
    EXPECT_TRUE(popup_ok.hit);
    EXPECT_TRUE(std::abs(popup_ok.box.center().x - 160) <= 4);
    EXPECT_TRUE(std::abs(popup_ok.box.center().y - 540) <= 4);

    ocr.hits.push_back({"立即充值 ¥68", Rect{540, 320, 180, 36}, 0.98});
    const RecoEvalResult popup_blocked = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"reward_popup"})");
    EXPECT_TRUE(!popup_blocked.hit);

    // 4b) reward_popup 带局部 roi_720 且风险词位于 blocking_modal 左上角（center_dialog 之外），仍必须阻断。
    ocr.hits = {
        {"点击屏幕继续", Rect{520, 620, 240, 36}, 0.97},
        {"开通月卡 ¥30", Rect{150, 130, 160, 36}, 0.96},
    };
    const RecoEvalResult popup_roi_blocked = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"reward_popup","roi_720":[300,520,680,200]})");
    EXPECT_TRUE(!popup_roi_blocked.hit);

    // 4c) safe_claim 竖版卡片风险词位于局部 roi_720 上方外侧（120px 上方），外扩扫描必须拦截。
    ocr.hits = {
        {"限时直购 ¥98", Rect{500, 175, 160, 32}, 0.97},
        {"领取", Rect{520, 295, 80, 32}, 0.99},
    };
    const RecoEvalResult outer_risk_blocked = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"safe_claim","roi_720":[420,280,280,90]})");
    EXPECT_TRUE(!outer_risk_blocked.hit);

    // 5) world_hud：右上角正常 HUD 命中（含 2400x1080 超宽屏右锚定与全屏 safe_claim），出现退出词否决。
    ocr.hits = {
        {"活动中心", Rect{980, 25, 90, 32}, 0.95},
        {"背包", Rect{1180, 25, 60, 32}, 0.96},
    };
    const RecoEvalResult hud_ok = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"world_hud"})");
    EXPECT_TRUE(hud_ok.hit);

    const Image ultrawide = make_blank_frame(2400, 1080);
    const CoordMapper uw_mapper(2400, 1080);
    ocr.hits = {
        {"背包", Rect{2260, 30, 80, 36}, 0.97},
        {"领取", Rect{2100, 500, 90, 36}, 0.97},
    };
    EXPECT_TRUE(eval_safe_claim_button_reco(ultrawide.view(), uw_mapper, &ocr, nullptr, R"({"mode":"world_hud"})").hit);
    const RecoEvalResult uw_claim = eval_safe_claim_button_reco(
        ultrawide.view(), uw_mapper, &ocr, nullptr, R"({"mode":"safe_claim"})");
    EXPECT_TRUE(uw_claim.hit && uw_claim.box.x == 2100);

    ocr.hits = {
        {"活动中心", Rect{980, 25, 90, 32}, 0.95},
        {"退出", Rect{1100, 25, 60, 32}, 0.97},
    };
    const RecoEvalResult hud_blocked = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"world_hud"})");
    EXPECT_TRUE(!hud_blocked.hit);

    // 6) phone_open：手机应用标签命中，主世界左侧备忘录追踪词排除。
    ocr.hits = {
        {"活动中心", Rect{220, 220, 90, 30}, 0.95},
        {"万象收藏", Rect{360, 220, 90, 30}, 0.94},
    };
    const RecoEvalResult phone_ok = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"phone_open"})");
    EXPECT_TRUE(phone_ok.hit);

    ocr.hits.push_back({"暂无追踪", Rect{120, 180, 90, 30}, 0.96});
    const RecoEvalResult phone_excluded = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"phone_open"})");
    EXPECT_TRUE(!phone_excluded.hit);

    // 7) 未知 mode 返回未命中。
    const RecoEvalResult bad_mode = eval_safe_claim_button_reco(
        frame.view(), mapper, &ocr, nullptr, R"({"mode":"nonexistent"})");
    EXPECT_TRUE(!bad_mode.hit);
}

void test_gift_badge_reco_modes() {
    const CoordMapper mapper(1280, 720);
    const Image badge_tpl = make_synthetic_gift_badge(22);
    ClaimVision cv;
    cv.set_gift_badge(badge_tpl);

    // 1) footprint_daily：亮金黄气泡 + 右上角礼盒角标。
    {
        Image frame = make_blank_frame(1280, 720);
        // 亮金黄圆泡 (BGR=40, 200, 235 -> HSV H≈25, S≈211, V=235, R-B=195)
        fill_rect_bgr(frame, Rect{1020, 460, 110, 90}, 40, 200, 235);
        blit_image_bgr(frame, badge_tpl.view(), 1105, 452);
        const RecoEvalResult res = eval_gift_badge_reco(
            frame.view(), mapper, cv, nullptr, R"({"mode":"footprint_daily"})");
        EXPECT_TRUE(res.hit);
        EXPECT_TRUE(res.detail_json.find("footprint_daily") != std::string::npos);
    }

    // 2) footprint_badge：支持亮金黄常驻成就卡与礼盒角标。
    {
        Image frame = make_blank_frame(1280, 720);
        blit_image_bgr(frame, badge_tpl.view(), 360, 260);
        const RecoEvalResult res = eval_gift_badge_reco(
            frame.view(), mapper, cv, nullptr, R"({"mode":"footprint_badge"})");
        EXPECT_TRUE(res.hit);
        EXPECT_TRUE(res.detail_json.find("footprint_badge") != std::string::npos);
    }

    // 3) footprint_arrow：右下橙色跳转箭头命中。
    {
        Image frame = make_blank_frame(1280, 720);
        // 橙色像素 (BGR=20, 95, 240 -> HSV H≈10, S≈234, V=240)
        fill_rect_bgr(frame, Rect{1165, 620, 28, 28}, 20, 95, 240);
        const RecoEvalResult res = eval_gift_badge_reco(
            frame.view(), mapper, cv, nullptr, R"({"mode":"footprint_arrow"})");
        EXPECT_TRUE(res.hit);
        EXPECT_TRUE(res.detail_json.find("\"direction\":\"down\"") != std::string::npos);
    }

    // 4) encyclopedia_group：右侧分组大号圆形礼盒（约 1.9x 尺寸）。
    {
        Image frame = make_blank_frame(1280, 720);
        const Image big_badge = resize(badge_tpl.view(), 42, 42, InterpMode::Bilinear);
        blit_image_bgr(frame, big_badge.view(), 1140, 260);
        const RecoEvalResult res = eval_gift_badge_reco(
            frame.view(), mapper, cv, nullptr, R"({"mode":"encyclopedia_group"})");
        EXPECT_TRUE(res.hit);
        EXPECT_TRUE(res.detail_json.find("encyclopedia_group") != std::string::npos);
    }

    // 5) encyclopedia_badge：内容区礼盒小角标与空白帧未命中。
    {
        Image frame = make_blank_frame(1280, 720);
        const RecoEvalResult empty_res = eval_gift_badge_reco(
            frame.view(), mapper, cv, nullptr, R"({"mode":"encyclopedia_badge"})");
        EXPECT_TRUE(!empty_res.hit);

        blit_image_bgr(frame, badge_tpl.view(), 480, 280);
        const RecoEvalResult hit_res = eval_gift_badge_reco(
            frame.view(), mapper, cv, nullptr, R"({"mode":"encyclopedia_badge"})");
        EXPECT_TRUE(hit_res.hit);
        EXPECT_TRUE(std::abs(hit_res.box.center().x - 491) <= 6);
    }

    // 6) 未知 mode 返回未命中。
    {
        const Image frame = make_blank_frame(1280, 720);
        const RecoEvalResult bad = eval_gift_badge_reco(
            frame.view(), mapper, cv, nullptr, R"({"mode":"unknown_badge"})");
        EXPECT_TRUE(!bad.hit);
    }
}

void test_meteor_item_reco_filtering() {
    const Image fly_tpl = make_textured_meteor_tpl(36, true);
    const Image dri_tpl = make_textured_meteor_tpl(36, false);

    Image frame = make_blank_frame(1280, 720, 30, 32, 36);
    // 背包网格区域 [870, 50, 325, 615]：第 1 行放漂流星，第 2 行放飞流星。
    blit_image_bgr(frame, dri_tpl.view(), 910, 110);
    blit_image_bgr(frame, fly_tpl.view(), 1010, 260);

    const ImageView fly_v = fly_tpl.view();
    const ImageView dri_v = dri_tpl.view();

    const RecoEvalResult all_res = eval_meteor_item_reco(
        frame.view(), &fly_v, &dri_v, nullptr, R"({"meteor_types":"all"})");
    EXPECT_TRUE(all_res.hit);
    EXPECT_TRUE(all_res.detail_json.find("\"kind\":\"drifting\"") != std::string::npos);
    EXPECT_TRUE(std::abs(all_res.box.center().x - 928) <= 6);
    EXPECT_TRUE(std::abs(all_res.box.center().y - 128) <= 6);

    const RecoEvalResult fly_only = eval_meteor_item_reco(
        frame.view(), &fly_v, &dri_v, nullptr, R"({"meteor_types":"flying"})");
    EXPECT_TRUE(fly_only.hit);
    EXPECT_TRUE(fly_only.detail_json.find("\"kind\":\"flying\"") != std::string::npos);
    EXPECT_TRUE(std::abs(fly_only.box.center().x - 1028) <= 6);
    EXPECT_TRUE(std::abs(fly_only.box.center().y - 278) <= 6);

    const RecoEvalResult dri_only = eval_meteor_item_reco(
        frame.view(), &fly_v, &dri_v, nullptr, R"({"meteor_types":"drifting"})");
    EXPECT_TRUE(dri_only.hit);
    EXPECT_TRUE(dri_only.detail_json.find("\"kind\":\"drifting\"") != std::string::npos);

    // 空背包图返回未命中。
    const Image empty_bag = make_blank_frame(1280, 720, 30, 32, 36);
    const RecoEvalResult miss = eval_meteor_item_reco(
        empty_bag.view(), &fly_v, &dri_v, nullptr, R"({"meteor_types":"all"})");
    EXPECT_TRUE(!miss.hit);
}

void test_masked_input_action_validation_and_redaction() {
    EXPECT_TRUE(validate_and_normalize_masked_star_code("ab12-cd34") == "AB12CD34");
    EXPECT_TRUE(validate_and_normalize_masked_star_code("  Xy99-00Az  ") == "XY9900AZ");
    EXPECT_TRUE(validate_and_normalize_masked_star_code("").empty());
    EXPECT_TRUE(validate_and_normalize_masked_star_code("abc").empty());
    EXPECT_TRUE(validate_and_normalize_masked_star_code("----").empty());
    EXPECT_TRUE(validate_and_normalize_masked_star_code("AB12_CD34").empty());
    EXPECT_TRUE(validate_and_normalize_masked_star_code("AB12$CD34").empty());
    EXPECT_TRUE(validate_and_normalize_masked_star_code(std::string(33u, 'A')).empty());

    ScriptedClock clock;
    ScriptedFrames frames;
    frames.frames.push_back(make_blank_frame(1280, 720));
    RecordingTouch touch_backend;
    TouchGuard touch(touch_backend, capability_for_backend(BackendMode::Shizuku), &clock);
    RecordingTextInput text_input;
    MockOcr ocr;
    CoordMapper mapper(1280, 720);
    std::vector<std::string> logs;

    TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.ocr = &ocr;
    ctx.text_input = &text_input;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    // 1) 非法/空星码拦截：返回 false、零点击、零文本注入、日志严禁回显原始输入。
    EXPECT_TRUE(!run_masked_input_action(ctx, R"({"star_code":""})"));
    EXPECT_TRUE(!run_masked_input_action(ctx, R"({"star_code":"BAD$SECRET99"})"));
    EXPECT_TRUE(touch_backend.clicks.empty());
    EXPECT_TRUE(text_input.inputs.empty());
    for (const auto& line : logs) {
        EXPECT_TRUE(line.find("BAD$SECRET99") == std::string::npos);
    }

    // 2) 合法星码注入：点击自定义 input_roi_720 中心、注入归一化星码、日志仅出现脱敏星码。
    logs.clear();
    const bool ok = run_masked_input_action(
        ctx, R"({"star_code":"Zx98-Qw12","input_roi_720":[500,300,200,60]})");
    EXPECT_TRUE(ok);
    EXPECT_TRUE(touch_backend.clicks.size() == 1u);
    EXPECT_TRUE(touch_backend.clicks[0].x == 600 && touch_backend.clicks[0].y == 330);
    EXPECT_TRUE(text_input.inputs.size() == 1u && text_input.inputs[0] == "ZX98QW12");
    bool saw_masked = false;
    for (const auto& line : logs) {
        EXPECT_TRUE(line.find("Zx98-Qw12") == std::string::npos);
        EXPECT_TRUE(line.find("ZX98QW12") == std::string::npos);
        if (line.find("ZX****12") != std::string::npos) {
            saw_masked = true;
        }
    }
    EXPECT_TRUE(saw_masked);

    // 3) 未显式给 input_roi_720 且画面无星码输入框时，必须安全拦截（零点击零注入）。
    touch_backend.clicks.clear();
    text_input.inputs.clear();
    ScriptedFrames blank_frames;
    blank_frames.frames.push_back(make_blank_frame(1280, 720));
    MockOcr empty_ocr;
    ctx.frames = &blank_frames;
    ctx.ocr = &empty_ocr;
    EXPECT_TRUE(!run_masked_input_action(ctx, R"({"star_code":"Zx98-Qw12"})"));
    EXPECT_TRUE(touch_backend.clicks.empty());
    EXPECT_TRUE(text_input.inputs.empty());
}

void test_guard_interrupt_action_safety() {
    ClaimVision::reset_profile_defaults();
    perception::UiLexicon::instance().reset_overrides();

    auto make_ctx = [](ScriptedFrames& frames,
                       RecordingTouch& tb,
                       TouchGuard& tg,
                       ScriptedClock& clock,
                       MockOcr& ocr,
                       CoordMapper& mapper,
                       std::vector<std::string>& logs,
                       bool& stop_posted) {
        TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &tg;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.log = [&](std::string_view line) { logs.emplace_back(line); };
        ctx.request_task_stop = [&]() { stop_posted = true; };
        (void)tb;
        return ctx;
    };

    // 1) dismiss_reward 遇到付费风险词：必须打印警告、零点击、返回 false。
    {
        ScriptedClock clock;
        ScriptedFrames frames;
        frames.frames.push_back(make_blank_frame(1280, 720));
        RecordingTouch tb;
        TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku), &clock);
        MockOcr ocr;
        ocr.hits = {
            {"获得物品", Rect{560, 130, 140, 36}, 0.97},
            {"点击屏幕继续", Rect{520, 620, 220, 36}, 0.98},
            {"立即购买 ¥68", Rect{540, 340, 180, 36}, 0.99},
        };
        CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;
        bool stop_posted = false;
        TaskContext ctx = make_ctx(frames, tb, tg, clock, ocr, mapper, logs, stop_posted);

        EXPECT_TRUE(!run_guard_interrupt_action(ctx, R"({"mode":"dismiss_reward"})"));
        EXPECT_TRUE(tb.clicks.empty());
        bool saw_warn = false;
        for (const auto& l : logs) {
            if (l.find("GUARD_PAYMENT_RISK_BLOCKED") != std::string::npos) {
                saw_warn = true;
            }
        }
        EXPECT_TRUE(saw_warn);
    }

    // 2) guard_all 在干净主世界画面返回 true 且零点击。
    {
        ScriptedClock clock;
        ScriptedFrames frames;
        frames.frames.push_back(make_blank_frame(1280, 720));
        RecordingTouch tb;
        TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku), &clock);
        MockOcr ocr;
        CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;
        bool stop_posted = false;
        TaskContext ctx = make_ctx(frames, tb, tg, clock, ocr, mapper, logs, stop_posted);

        EXPECT_TRUE(run_guard_interrupt_action(ctx, R"({"mode":"guard_all"})"));
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 3) guard_all 遇到付费风险弹窗必须安全阻断返回 false 且零点击。
    {
        ScriptedClock clock;
        ScriptedFrames frames;
        frames.frames.push_back(make_blank_frame(1280, 720));
        RecordingTouch tb;
        TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku), &clock);
        MockOcr ocr;
        ocr.hits = {
            {"月卡福利", Rect{520, 220, 140, 36}, 0.98},
            {"立即充值", Rect{540, 360, 140, 36}, 0.98},
        };
        CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;
        bool stop_posted = false;
        TaskContext ctx = make_ctx(frames, tb, tg, clock, ocr, mapper, logs, stop_posted);

        EXPECT_TRUE(!run_guard_interrupt_action(ctx, R"({"mode":"guard_all"})"));
        EXPECT_TRUE(tb.clicks.empty());
    }

    // 4) return_hud 已在主世界 HUD 时直接返回 true；未知 mode 返回 false。
    {
        ScriptedClock clock;
        ScriptedFrames frames;
        frames.frames.push_back(make_blank_frame(1280, 720));
        RecordingTouch tb;
        TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku), &clock);
        MockOcr ocr;
        ocr.hits = {
            {"背包", Rect{1180, 25, 60, 32}, 0.97},
            {"活动中心", Rect{980, 25, 90, 32}, 0.96},
        };
        CoordMapper mapper(1280, 720);
        std::vector<std::string> logs;
        bool stop_posted = false;
        TaskContext ctx = make_ctx(frames, tb, tg, clock, ocr, mapper, logs, stop_posted);

        EXPECT_TRUE(run_guard_interrupt_action(ctx, R"({"mode":"return_hud"})"));
        EXPECT_TRUE(tb.clicks.empty());
        EXPECT_TRUE(!run_guard_interrupt_action(ctx, R"({"mode":"invalid_mode"})"));
        // 5) abort_after_guard 必须始终返回 false，杜绝关键路径失败静默报成功。
        EXPECT_TRUE(!run_guard_interrupt_action(ctx, R"({"mode":"abort_after_guard"})"));
    }

    // 6) abort_after_guard 主世界左侧任务追踪栏误报过滤 vs 居中区真实付费词硬阻断
    {
        CoordMapper mapper_720(1280, 720);
        const std::vector<OcrHit> left_tracker_hits = {
            {"在格连处购买家具(0/1)", Rect{125, 165, 195, 26}, 0.96},
        };
        const std::vector<OcrHit> center_pay_hits = {
            {"购买礼包", Rect{540, 340, 140, 36}, 0.98},
        };
        const std::vector<OcrHit> empty_box_pay_hits = {
            {"购买礼包", Rect{}, 0.98},
        };
        EXPECT_TRUE(is_left_tracker_only_payment_false_positive(true, left_tracker_hits, {}, mapper_720));
        EXPECT_TRUE(!is_left_tracker_only_payment_false_positive(false, left_tracker_hits, {}, mapper_720));
        EXPECT_TRUE(!is_left_tracker_only_payment_false_positive(true, center_pay_hits, {}, mapper_720));
        EXPECT_TRUE(!is_left_tracker_only_payment_false_positive(true, empty_box_pay_hits, {}, mapper_720));
        EXPECT_TRUE(!is_left_tracker_only_payment_false_positive(true, left_tracker_hits, center_pay_hits, mapper_720));

        // 宽屏 2400x1080（s=1.5, left_tracker_edge=510）：左追踪栏尾段落入 blocking_modal 左边缘不误报
        CoordMapper mapper_wide(2400, 1080);
        const std::vector<OcrHit> wide_left_hits = {
            {"购买家具(0/1)", Rect{420, 240, 80, 36}, 0.96},
        };
        EXPECT_TRUE(is_left_tracker_only_payment_false_positive(true, wide_left_hits, {}, mapper_wide));

        // 6a) 端到端：主世界 HUD + 左侧追踪栏「在格连处购买家具(0/1)」不发 GUARD_PAYMENT_RISK_BLOCKED，
        // 仍发 PIPELINE_ABORT_AFTER_GUARD 并返回 false，且 blocking_modal 仅触发 1 次 OCR（零额外开销）。
        {
            ScriptedClock clock;
            ScriptedFrames frames;
            frames.frames.push_back(make_blank_frame(1280, 720));
            RecordingTouch tb;
            TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku), &clock);
            MockOcr ocr;
            ocr.hits = {
                {"背包", Rect{1180, 25, 60, 32}, 0.97},
                {"活动中心", Rect{980, 25, 90, 32}, 0.96},
                {"在格连处购买家具(0/1)", Rect{125, 165, 195, 26}, 0.96},
            };
            CoordMapper mapper(1280, 720);
            std::vector<std::string> logs;
            bool stop_posted = false;
            TaskContext ctx = make_ctx(frames, tb, tg, clock, ocr, mapper, logs, stop_posted);

            EXPECT_TRUE(!run_guard_interrupt_action(ctx, R"({"mode":"abort_after_guard"})"));
            EXPECT_TRUE(tb.clicks.empty());
            bool saw_payment_warn = false;
            bool saw_abort_warn = false;
            for (const auto& l : logs) {
                if (l.find("GUARD_PAYMENT_RISK_BLOCKED") != std::string::npos) saw_payment_warn = true;
                if (l.find("PIPELINE_ABORT_AFTER_GUARD") != std::string::npos) saw_abort_warn = true;
            }
            EXPECT_TRUE(!saw_payment_warn);
            EXPECT_TRUE(saw_abort_warn);
            const Rect modal_roi = mapper.roi("blocking_modal");
            const auto modal_ocr_calls = std::count(ocr.queried_rois.begin(), ocr.queried_rois.end(), modal_roi);
            EXPECT_TRUE(modal_ocr_calls == 1);
        }

        // 6b) 端到端：居中区「购买礼包」依然严格触发 GUARD_PAYMENT_RISK_BLOCKED。
        {
            ScriptedClock clock;
            ScriptedFrames frames;
            frames.frames.push_back(make_blank_frame(1280, 720));
            RecordingTouch tb;
            TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku), &clock);
            MockOcr ocr;
            ocr.hits = {
                {"背包", Rect{1180, 25, 60, 32}, 0.97},
                {"活动中心", Rect{980, 25, 90, 32}, 0.96},
                {"购买礼包", Rect{540, 340, 140, 36}, 0.98},
            };
            CoordMapper mapper(1280, 720);
            std::vector<std::string> logs;
            bool stop_posted = false;
            TaskContext ctx = make_ctx(frames, tb, tg, clock, ocr, mapper, logs, stop_posted);

            EXPECT_TRUE(!run_guard_interrupt_action(ctx, R"({"mode":"abort_after_guard"})"));
            EXPECT_TRUE(tb.clicks.empty());
            bool saw_payment_warn = false;
            bool saw_abort_warn = false;
            for (const auto& l : logs) {
                if (l.find("GUARD_PAYMENT_RISK_BLOCKED") != std::string::npos) saw_payment_warn = true;
                if (l.find("PIPELINE_ABORT_AFTER_GUARD") != std::string::npos) saw_abort_warn = true;
            }
            EXPECT_TRUE(saw_payment_warn);
            EXPECT_TRUE(saw_abort_warn);
        }

        // 6c) 端到端：abort_after_guard 支持自定义可读 reason（如星空街市未检出「街市导览」提示）。
        {
            ScriptedClock clock;
            ScriptedFrames frames;
            frames.frames.push_back(make_blank_frame(1280, 720));
            RecordingTouch tb;
            TouchGuard tg(tb, capability_for_backend(BackendMode::Shizuku), &clock);
            MockOcr ocr;
            CoordMapper mapper(1280, 720);
            std::vector<std::string> logs;
            bool stop_posted = false;
            TaskContext ctx = make_ctx(frames, tb, tg, clock, ocr, mapper, logs, stop_posted);

            const std::string param =
                R"({"mode":"abort_after_guard","reason":"未在右上角检出「街市导览」，当前不在星空街市，无法领取街市日常，请先传送至星空街市后再试"})";
            EXPECT_TRUE(!run_guard_interrupt_action(ctx, param));
            EXPECT_TRUE(tb.clicks.empty());
            bool saw_bazaar_reason = false;
            for (const auto& l : logs) {
                if (l.find("PIPELINE_ABORT_AFTER_GUARD") != std::string::npos &&
                    l.find("星空街市") != std::string::npos) {
                    saw_bazaar_reason = true;
                }
            }
            EXPECT_TRUE(saw_bazaar_reason);
        }
    }
}

struct MockMaaRecoEnv {
    Image frame;
    std::string detail_out;
};

MockMaaRecoEnv g_reco_env;

MaaBool MAA_CALL r_img_empty(const MaaImageBuffer*) { return g_reco_env.frame.empty() ? 1 : 0; }
int32_t MAA_CALL r_img_w(const MaaImageBuffer*) { return g_reco_env.frame.width(); }
int32_t MAA_CALL r_img_h(const MaaImageBuffer*) { return g_reco_env.frame.height(); }
int32_t MAA_CALL r_img_c(const MaaImageBuffer*) { return g_reco_env.frame.channels(); }
void* MAA_CALL r_img_raw(const MaaImageBuffer*) {
    return g_reco_env.frame.empty() ? nullptr : const_cast<std::uint8_t*>(g_reco_env.frame.view().data());
}
MaaBool MAA_CALL r_str_set(MaaStringBuffer*, const char* s) {
    g_reco_env.detail_out = (s != nullptr) ? s : "";
    return 1;
}

void test_custom_recognition_callback_end_to_end() {
    std::size_t reco_count = 0;
    const RecognitionReg* recos = get_registered_recognitions(reco_count);
    EXPECT_TRUE(recos != nullptr && reco_count == 3u);

    MaaApiTable api{};
    api.ImageBufferIsEmpty = r_img_empty;
    api.ImageBufferWidth = r_img_w;
    api.ImageBufferHeight = r_img_h;
    api.ImageBufferChannels = r_img_c;
    api.ImageBufferGetRawData = r_img_raw;
    api.StringBufferSet = r_str_set;

    AgentRuntime rt{};
    rt.api = &api;

    int dummy_img = 1;
    int dummy_str = 2;
    auto* fake_img = reinterpret_cast<const MaaImageBuffer*>(&dummy_img);
    auto* fake_detail = reinterpret_cast<MaaStringBuffer*>(&dummy_str);

    // 1) 空图调用所有 3 个回调必须安全返回 0。
    g_reco_env.frame = Image{};
    MaaRect box{};
    for (std::size_t i = 0; i < reco_count; ++i) {
        const MaaBool hit = recos[i].cb(nullptr, 1, "n", recos[i].name, "{}", fake_img, nullptr, &rt, &box, fake_detail);
        EXPECT_TRUE(hit == 0);
    }

    // 2) 通过 PetitGiftBadgeReco 真实回调命中 footprint_arrow，校验 out_box 与 out_detail 写回。
    g_reco_env.frame = make_blank_frame(1280, 720);
    fill_rect_bgr(g_reco_env.frame, Rect{1165, 620, 28, 28}, 20, 95, 240);
    g_reco_env.detail_out.clear();
    box = MaaRect{};
    const MaaBool arrow_hit = recos[1].cb(
        nullptr, 1, "n", "PetitGiftBadgeReco", R"({"mode":"footprint_arrow"})",
        fake_img, nullptr, &rt, &box, fake_detail);
    EXPECT_TRUE(arrow_hit == 1);
    EXPECT_TRUE(box.width > 0 && box.height > 0);
    EXPECT_TRUE(g_reco_env.detail_out.find("\"direction\":\"down\"") != std::string::npos);
}

} // namespace

int main() {
    test_safe_claim_button_reco();
    test_gift_badge_reco_modes();
    test_meteor_item_reco_filtering();
    test_masked_input_action_validation_and_redaction();
    test_guard_interrupt_action_safety();
    test_custom_recognition_callback_end_to_end();
    std::cout << "[test_h3_pipeline_leaves] ALL PASSED\n";
    return 0;
}
