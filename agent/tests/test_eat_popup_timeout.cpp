#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/food_vision.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"
#include "petit/touch_guard.hpp"

namespace {

int g_failed = 0;

#define EXPECT_TRUE(cond)                                                                          \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            std::fprintf(stderr, "[FAIL] %s:%d: %s\n", __FILE__, __LINE__, #cond);                 \
            ++g_failed;                                                                            \
        }                                                                                          \
    } while (0)

#define EXPECT_EQ(a, b)                                                                            \
    do {                                                                                           \
        const auto _va = (a);                                                                      \
        const auto _vb = (b);                                                                      \
        if (!(_va == _vb)) {                                                                       \
            std::fprintf(stderr, "[FAIL] %s:%d: %s != %s\n", __FILE__, __LINE__, #a, #b);          \
            ++g_failed;                                                                            \
        }                                                                                          \
    } while (0)

void fill_bgr(petit::Image& img, int x0, int y0, int w, int h, uint8_t b, uint8_t g, uint8_t r) {
    for (int y = y0; y < y0 + h && y < img.height(); ++y) {
        if (y < 0) continue;
        uint8_t* row = img.row(y);
        for (int x = x0; x < x0 + w && x < img.width(); ++x) {
            if (x < 0) continue;
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
}

void draw_star_diamond(petit::Image& img, int cx, int cy, int rx, int ry, uint8_t b, uint8_t g, uint8_t r) {
    for (int y = cy - ry; y <= cy + ry; ++y) {
        if (y < 0 || y >= img.height()) continue;
        const int dy = std::abs(y - cy);
        const int span = rx * (ry - dy) / std::max(1, ry);
        uint8_t* row = img.row(y);
        for (int x = cx - span; x <= cx + span; ++x) {
            if (x < 0 || x >= img.width()) continue;
            row[x * 3 + 0] = b;
            row[x * 3 + 1] = g;
            row[x * 3 + 2] = r;
        }
    }
}

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override { now_ += seconds; }

private:
    double now_ = 10.0;
};

struct RecordingTouch final : public petit::ITouchBackend {
    std::vector<petit::Point> clicks;
    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int x, int y, int, int) override {
        clicks.push_back({x, y});
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override { return true; }
};

struct MiracleOcr final : public petit::IOcrProvider {
    bool is_miracle = true;
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        std::vector<petit::OcrHit> out;
        if (is_miracle) {
            if (roi.x < 500) {
                out.push_back({"难得烹饪出的奇迹般的美味，确定食用吗？", {400, 300, 320, 32}, 0.98f});
            }
            out.push_back({"继续食用", {880, 360, 100, 36}, 0.98f});
            out.push_back({"取消", {880, 420, 80, 36}, 0.98f});
        } else {
            out.push_back({"现在似乎还不是很饿，需要吃饭吗？", {480, 560, 260, 30}, 0.98f});
            out.push_back({"继续食用", {880, 360, 100, 36}, 0.98f});
            out.push_back({"取消", {880, 420, 80, 36}, 0.98f});
        }
        return out;
    }
};

void test_pond_bank_does_not_trigger_friendship_cue() {
    petit::CoordMapper mapper(1280, 720);

    const int cases[2][2] = {{52, 8}, {55, 7}};
    for (const auto& c : cases) {
        petit::Image frame(1280, 720, 3, 0);
        fill_bgr(frame, 0, 0, 1280, 720, 75, 116, 45);
        fill_bgr(frame, 566, 120, 77, 46, 78, 173, 228);
        fill_bgr(frame, 566, 166, c[1], c[0] - 46, 78, 173, 228);
        EXPECT_TRUE(!petit::has_friendship_completion_cue(frame.view(), mapper));
    }

    petit::Image star_frame(1280, 720, 3, 0);
    fill_bgr(star_frame, 0, 0, 1280, 720, 40, 40, 40);
    draw_star_diamond(star_frame, 595, 195, 48, 36, 70, 200, 245);
    fill_bgr(star_frame, 668, 122, 74, 42, 78, 173, 228);
    EXPECT_TRUE(petit::has_friendship_completion_cue(star_frame.view(), mapper));
    const auto cue = petit::blocking_popup_cue(star_frame.view(), mapper);
    EXPECT_TRUE(cue.has_value() && *cue == "好友完成星标");

    petit::Image side_clipped(1280, 720, 3, 0);
    fill_bgr(side_clipped, 0, 0, 1280, 720, 40, 40, 40);
    draw_star_diamond(side_clipped, 545, 190, 48, 36, 70, 200, 245);
    EXPECT_TRUE(!petit::has_friendship_completion_cue(side_clipped.view(), mapper));
    EXPECT_TRUE(!petit::blocking_popup_cue(side_clipped.view(), mapper).has_value());

    petit::Image right_clipped(1280, 720, 3, 0);
    fill_bgr(right_clipped, 0, 0, 1280, 720, 40, 40, 40);
    draw_star_diamond(right_clipped, 735, 190, 48, 36, 70, 200, 245);
    EXPECT_TRUE(!petit::has_friendship_completion_cue(right_clipped.view(), mapper));

    petit::FoodVision fv;
    petit::Image dim_zero(1280, 720, 3, 0);
    fill_bgr(dim_zero, 0, 0, 1280, 720, 30, 30, 30);
    const petit::Rect hz = mapper.bottom_anchored_roi("hunger_zero", 0);
    const int ox = hz.x + 8;
    const int oy = hz.y + 4;
    fill_bgr(dim_zero, ox, oy, 12, 3, 20, 62, 124);
    fill_bgr(dim_zero, ox, oy + 13, 12, 3, 20, 62, 124);
    fill_bgr(dim_zero, ox, oy, 3, 16, 20, 62, 124);
    fill_bgr(dim_zero, ox + 9, oy, 3, 16, 20, 62, 124);
    EXPECT_TRUE(fv.match_hunger_zero(dim_zero.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);
    EXPECT_TRUE(fv.recheck_hunger_zero(dim_zero.view(), mapper) >= petit::FoodVision::kZeroMaskCcThreshold);

    petit::Image solid_block(1280, 720, 3, 0);
    fill_bgr(solid_block, 0, 0, 1280, 720, 30, 30, 30);
    fill_bgr(solid_block, ox, oy, 12, 16, 20, 62, 124);
    EXPECT_TRUE(fv.recheck_hunger_zero(solid_block.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);

    petit::Image two_digit = dim_zero.clone();
    fill_bgr(two_digit, ox - 6, oy, 3, 16, 20, 62, 124);
    EXPECT_TRUE(fv.recheck_hunger_zero(two_digit.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);

    petit::Image recovered_frame(1280, 720, 3, 0);
    fill_bgr(recovered_frame, 0, 0, 1280, 720, 30, 30, 30);
    EXPECT_TRUE(fv.recheck_hunger_zero(recovered_frame.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);
}

void hsv_to_bgr_u8(int h8, int s8, int v8, uint8_t& out_b, uint8_t& out_g, uint8_t& out_r) {
    const double h = static_cast<double>(h8) * 2.0;
    const double s = static_cast<double>(s8) / 255.0;
    const double v = static_cast<double>(v8) / 255.0;
    const double c = v * s;
    const double x = c * (1.0 - std::abs(std::fmod(h / 60.0, 2.0) - 1.0));
    const double m = v - c;
    double r1 = 0.0, g1 = 0.0, b1 = 0.0;
    if (h < 60.0) { r1 = c; g1 = x; }
    else if (h < 120.0) { r1 = x; g1 = c; }
    else if (h < 180.0) { g1 = c; b1 = x; }
    else if (h < 240.0) { g1 = x; b1 = c; }
    else if (h < 300.0) { r1 = x; b1 = c; }
    else { r1 = c; b1 = x; }
    out_b = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround((b1 + m) * 255.0)), 0, 255));
    out_g = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround((g1 + m) * 255.0)), 0, 255));
    out_r = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::lround((r1 + m) * 255.0)), 0, 255));
}

void draw_filled_ellipse_bgr(petit::Image& img, int cx, int cy, int rx, int ry, uint8_t b, uint8_t g, uint8_t r) {
    for (int y = cy - ry; y <= cy + ry; ++y) {
        if (y < 0 || y >= img.height()) continue;
        uint8_t* row = img.row(y);
        for (int x = cx - rx; x <= cx + rx; ++x) {
            if (x < 0 || x >= img.width()) continue;
            const double dx = static_cast<double>(x - cx) / static_cast<double>(std::max(1, rx));
            const double dy = static_cast<double>(y - cy) / static_cast<double>(std::max(1, ry));
            if (dx * dx + dy * dy <= 1.0) {
                row[x * 3 + 0] = b;
                row[x * 3 + 1] = g;
                row[x * 3 + 2] = r;
            }
        }
    }
}

void test_pr1485_sunlit_dirt_cliff_wall_does_not_block_pre_eat() {
    petit::CoordMapper mapper(1280, 720);

    // #1485：居中 L 形向阳橙棕岸壁（不触及 ROI 边缘且填充率约 0.53）覆盖暗绿水面，绝不可误判为好友完成星标。
    const int dirt_cases[4][3] = {
        {19, 176, 198},
        {19, 168, 228},
        {20, 175, 205},
        {22, 175, 198},
    };
    for (const auto& hsv_c : dirt_cases) {
        petit::Image frame(1280, 720, 3, 0);
        fill_bgr(frame, 0, 0, 1280, 720, 58, 121, 52);
        uint8_t cb = 0, cg = 0, cr = 0;
        hsv_to_bgr_u8(hsv_c[0], hsv_c[1], hsv_c[2], cb, cg, cr);
        // L 形多边形：[589..662, 181..205] ∪ [589..615, 205..238]
        fill_bgr(frame, 589, 181, 74, 25, cb, cg, cr);
        fill_bgr(frame, 589, 205, 27, 34, cb, cg, cr);
        EXPECT_TRUE(!petit::has_friendship_completion_cue(frame.view(), mapper));
        EXPECT_TRUE(!petit::blocking_popup_cue(frame.view(), mapper).has_value());
    }

    // 真实暖金黄双星（HSV 23, 200, 230）在压暗模态背景上仍准确命中。
    petit::Image warm_stars(1280, 720, 3, 0);
    uint8_t sb = 0, sg = 0, sr = 0;
    hsv_to_bgr_u8(23, 200, 230, sb, sg, sr);
    draw_filled_ellipse_bgr(warm_stars, 610, 192, 36, 38, sb, sg, sr);
    draw_filled_ellipse_bgr(warm_stars, 670, 192, 36, 38, sb, sg, sr);
    EXPECT_TRUE(petit::has_friendship_completion_cue(warm_stars.view(), mapper));
    const auto cue = petit::blocking_popup_cue(warm_stars.view(), mapper);
    EXPECT_TRUE(cue.has_value() && *cue == "好友完成星标");

    // 亮背景上的金星（无压暗弹窗背板）仍被拒绝。
    petit::Image bright_bg(1280, 720, 3, 0);
    fill_bgr(bright_bg, 0, 0, 1280, 720, 180, 180, 180);
    draw_filled_ellipse_bgr(bright_bg, 610, 192, 36, 38, sb, sg, sr);
    draw_filled_ellipse_bgr(bright_bg, 670, 192, 36, 38, sb, sg, sr);
    EXPECT_TRUE(!petit::has_friendship_completion_cue(bright_bg.view(), mapper));
}

void test_miracle_modal_confirms_while_overeat_cancels() {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    petit::Image frame(1280, 720, 3, 20);

    {
        RecordingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        MiracleOcr ocr;
        ocr.is_miracle = true;
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        EXPECT_TRUE(petit::confirm_miracle_food_modal(ctx, frame.view()));
        EXPECT_EQ(tb.clicks.size(), 1u);
        EXPECT_EQ(tb.clicks[0].y, 378);
    }

    {
        RecordingTouch tb;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        MiracleOcr ocr;
        ocr.is_miracle = false;
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        EXPECT_TRUE(!petit::confirm_miracle_food_modal(ctx, frame.view()));
        EXPECT_TRUE(petit::dismiss_overeat_confirm(ctx, frame.view()));
        EXPECT_EQ(tb.clicks.size(), 1u);
        EXPECT_EQ(tb.clicks[0].y, 438);
    }

    // 扩展：run_auto_eat 保留 sctx.is_idle_hud 回调，进食后弹窗盖住画面导致非空闲 HUD 时，
    // 绝不跳过过饱弹窗核查，且「是否食用」正文绝不被短词「否」误点为取消按钮！
    {
        struct KeyAndClickTouch final : public petit::ITouchBackend {
            std::vector<petit::Point> clicks;
            int eat_short_clicks = 0;
            bool touch_down(int, int, int, int) override { return true; }
            bool touch_move(int, int, int, int) override { return true; }
            bool touch_up(int) override { return true; }
            bool click(int x, int y, int, int) override {
                clicks.push_back({x, y});
                return true;
            }
            bool click_short(int x, int y, int, int, int) override {
                ++eat_short_clicks;
                clicks.push_back({x, y});
                return true;
            }
            bool swipe(int, int, int, int, int, int, int) override { return true; }
        } tb;

        struct DynamicHudProbe final : public petit::IHudProbe {
            bool idle = true;
            int calls = 0;
            bool is_idle_hud(const petit::ImageView&, const petit::CoordMapper&) override {
                ++calls;
                return idle;
            }
            bool is_rod_equipped(const petit::ImageView&, const petit::CoordMapper&) override { return true; }
        } hud_probe;

        petit::Image hungry_world(1280, 720, 3, 0);
        fill_bgr(hungry_world, 0, 0, 1280, 720, 145, 165, 175);
        const petit::Rect hz = mapper.bottom_anchored_roi("hunger_zero", 0);
        const int ox = hz.x + 8;
        const int oy = hz.y + 4;
        fill_bgr(hungry_world, ox, oy, 12, 3, 20, 62, 124);
        fill_bgr(hungry_world, ox, oy + 13, 12, 3, 20, 62, 124);
        fill_bgr(hungry_world, ox, oy, 3, 16, 20, 62, 124);
        fill_bgr(hungry_world, ox + 9, oy, 3, 16, 20, 62, 124);
        // 设置食槽内食物内容，避免误判为空槽
        const petit::Rect slot = mapper.bottom_anchored_roi("food_slot", 0);
        fill_bgr(hungry_world, slot.x + 16, slot.y + 16, 62, 62, 70, 180, 230);

        petit::Image popup_covered(1280, 720, 3, 0);
        fill_bgr(popup_covered, 0, 0, 1280, 720, 62, 70, 75); // 暗幕盖住 0

        bool popup_open = false;
        const petit::Point real_cancel{892, 438};
        struct ScriptFrames final : public petit::IFrameSource {
            std::function<petit::Image()> fn;
            petit::Result<petit::Image> capture() override { return petit::Result<petit::Image>::success(fn()); }
        } frames;
        frames.fn = [&]() {
            if (tb.eat_short_clicks >= 1 && tb.clicks.size() == 1u) {
                popup_open = true;
                hud_probe.idle = false;
            }
            for (const auto& pt : tb.clicks) {
                if (std::abs(pt.x - real_cancel.x) <= 20 && std::abs(pt.y - real_cancel.y) <= 20) {
                    popup_open = false;
                    hud_probe.idle = true;
                }
            }
            return popup_open ? popup_covered.clone() : hungry_world.clone();
        };

        struct NewWordOcr final : public petit::IOcrProvider {
            bool* open = nullptr;
            petit::Point cancel_center{};
            std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
                if (!open || !*open) return {};
                if (roi.x >= 600 && roi.y >= 200) {
                    return {
                        {"已經很飽，是否食用？", {670, 295, 220, 32}, 0.98f},
                        {"否", {cancel_center.x - 24, cancel_center.y - 14, 48, 28}, 0.99f},
                    };
                }
                return {};
            }
        } ocr;
        ocr.open = &popup_open;
        ocr.cancel_center = real_cancel;

        petit::FoodVision food;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.clock = &clock;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.food = &food;
        ctx.hud_probe = &hud_probe;

        const auto res = petit::run_auto_eat(ctx, petit::AutoEatConfig{}, /*force_attempt=*/true);
        EXPECT_EQ(res.outcome, petit::EatOutcome::OvereatDismissed);
        EXPECT_TRUE(res.overeat_cancelled);
        EXPECT_EQ(res.attempts, 1);
        EXPECT_TRUE(hud_probe.calls >= 1);
        EXPECT_TRUE(!popup_open);
        // 验证点击的是下方「否」按钮而非上方标题「已經很飽，是否食用？」
        EXPECT_EQ(tb.clicks.size(), 2u);
        EXPECT_EQ(tb.clicks[1].x, real_cancel.x);
        EXPECT_EQ(tb.clicks[1].y, real_cancel.y);
    }
}

} // namespace

int main() {
    test_pond_bank_does_not_trigger_friendship_cue();
    test_pr1485_sunlit_dirt_cliff_wall_does_not_block_pre_eat();
    test_miracle_modal_confirms_while_overeat_cancels();
    if (g_failed == 0) {
        std::printf("[PASS] test_eat_popup_timeout: all tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] test_eat_popup_timeout: %d failure(s).\n", g_failed);
    return 1;
}
