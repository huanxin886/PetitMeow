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

    // #847 瀑布旁暗色水面上的平顶金黄岸壁，即使下缘不平也不应误判为「成为好友」双星遮罩。
    const int cases[2][2] = {{52, 8}, {55, 7}};
    for (const auto& c : cases) {
        petit::Image frame(1280, 720, 3, 0);
        fill_bgr(frame, 0, 0, 1280, 720, 75, 116, 45);
        fill_bgr(frame, 566, 120, 77, 46, 78, 173, 228);
        fill_bgr(frame, 566, 166, c[1], c[0] - 46, 78, 173, 228);
        EXPECT_TRUE(!petit::has_friendship_completion_cue(frame.view(), mapper));
    }

    // 真实尖顶双星（上 1/5 窄尖，不占满 90%）在暗色背景上必须正确命中；即便旁边存在平顶黄块也不被遮蔽。
    petit::Image star_frame(1280, 720, 3, 0);
    fill_bgr(star_frame, 0, 0, 1280, 720, 40, 40, 40);
    draw_star_diamond(star_frame, 595, 195, 48, 36, 70, 200, 245);
    fill_bgr(star_frame, 668, 122, 74, 42, 78, 173, 228); // 独立平顶黄块
    EXPECT_TRUE(petit::has_friendship_completion_cue(star_frame.view(), mapper));
    const auto cue = petit::blocking_popup_cue(star_frame.view(), mapper);
    EXPECT_TRUE(cue.has_value() && *cue == "好友完成星标");

    // PR #1025：贴靠 ROI 左边缘（x=530）或右边缘（x=749）且宽度 <= ROI 一半（<=110px）的尖顶金黄岸壁应被侧边裁切守卫拦截。
    petit::Image side_clipped(1280, 720, 3, 0);
    fill_bgr(side_clipped, 0, 0, 1280, 720, 40, 40, 40);
    draw_star_diamond(side_clipped, 545, 190, 48, 36, 70, 200, 245); // x 触及 ROI 左边缘 530，宽度 64 <= 110
    EXPECT_TRUE(!petit::has_friendship_completion_cue(side_clipped.view(), mapper));
    EXPECT_TRUE(!petit::blocking_popup_cue(side_clipped.view(), mapper).has_value());

    petit::Image right_clipped(1280, 720, 3, 0);
    fill_bgr(right_clipped, 0, 0, 1280, 720, 40, 40, 40);
    draw_star_diamond(right_clipped, 735, 190, 48, 36, 70, 200, 245); // x 触及 ROI 右边缘 749，宽度 <= 110
    EXPECT_TRUE(!petit::has_friendship_completion_cue(right_clipped.view(), mapper));

    // PR #1025：暗色鱼塘水面下发暗的橙色空心 "0"：默认 match_hunger_zero 不误触发，pre_eat 复核 recheck_hunger_zero 命中。
    petit::FoodVision fv;
    petit::Image dim_zero(1280, 720, 3, 0);
    fill_bgr(dim_zero, 0, 0, 1280, 720, 30, 30, 30);
    const petit::Rect hz = mapper.bottom_anchored_roi("hunger_zero", 0);
    // 在 hunger_zero ROI 内绘制 12x16 暗橙色空心 "0"（BGR = 20, 62, 124 -> V=124 < 135, R-G=62 >= 58）
    const int ox = hz.x + 8;
    const int oy = hz.y + 4;
    fill_bgr(dim_zero, ox, oy, 12, 3, 20, 62, 124);
    fill_bgr(dim_zero, ox, oy + 13, 12, 3, 20, 62, 124);
    fill_bgr(dim_zero, ox, oy, 3, 16, 20, 62, 124);
    fill_bgr(dim_zero, ox + 9, oy, 3, 16, 20, 62, 124);
    EXPECT_TRUE(fv.match_hunger_zero(dim_zero.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);
    EXPECT_TRUE(fv.recheck_hunger_zero(dim_zero.view(), mapper) >= petit::FoodVision::kZeroMaskCcThreshold);

    // 负例 1：实心暗橙块（无中心空洞）不应被 recheck_hunger_zero 误判为 "0"。
    petit::Image solid_block(1280, 720, 3, 0);
    fill_bgr(solid_block, 0, 0, 1280, 720, 30, 30, 30);
    fill_bgr(solid_block, ox, oy, 12, 16, 20, 62, 124);
    EXPECT_TRUE(fv.recheck_hunger_zero(solid_block.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);

    // 负例 2：两位数（"10" / 左侧额外竖条导致超宽）不应被 recheck_hunger_zero 误判为 "0"。
    petit::Image two_digit = dim_zero.clone();
    fill_bgr(two_digit, ox - 6, oy, 3, 16, 20, 62, 124);
    EXPECT_TRUE(fv.recheck_hunger_zero(two_digit.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);

    // 负例 3：无橙色数字的暗色恢复帧不应触发 recheck_hunger_zero。
    petit::Image recovered_frame(1280, 720, 3, 0);
    fill_bgr(recovered_frame, 0, 0, 1280, 720, 30, 30, 30);
    EXPECT_TRUE(fv.recheck_hunger_zero(recovered_frame.view(), mapper) < petit::FoodVision::kZeroMaskCcThreshold);
}

void test_miracle_modal_confirms_while_overeat_cancels() {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    petit::Image frame(1280, 720, 3, 20);

    // 奇迹料理弹窗自动点「继续食用」(930, 378)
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

    // 普通过饱弹窗不触发奇迹料理确认，而由过饱确认点「取消」(920, 438)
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
}

} // namespace

int main() {
    test_pond_bank_does_not_trigger_friendship_cue();
    test_miracle_modal_confirms_while_overeat_cancels();
    if (g_failed == 0) {
        std::printf("[PASS] test_eat_popup_timeout: all tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] test_eat_popup_timeout: %d failure(s).\n", g_failed);
    return 1;
}
