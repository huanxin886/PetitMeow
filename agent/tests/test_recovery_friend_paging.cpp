#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/recovery_friend_paging.hpp"
#include "petit/task_recovery.hpp"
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

void fill_rect_bgr(petit::Image& img, int x0, int y0, int w, int h, uint8_t b, uint8_t g, uint8_t r) {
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

class FakeClock final : public petit::IClock {
public:
    double now_s() const override { return now_; }
    void sleep_s(double seconds) override { now_ += seconds; }

private:
    double now_ = 100.0;
};

struct TabRetryTouch final : public petit::ITouchBackend {
    int clicks = 0;
    int swipes = 0;
    bool switch_on_second_click = true;
    bool switched = false;

    bool touch_down(int, int, int, int) override { return true; }
    bool touch_move(int, int, int, int) override { return true; }
    bool touch_up(int) override { return true; }
    bool click(int, int, int, int) override {
        ++clicks;
        if (switch_on_second_click && clicks >= 1) {
            switched = true;
        }
        return true;
    }
    bool swipe(int, int, int, int, int, int, int) override {
        ++swipes;
        return true;
    }
};

struct TabRetryFrames final : public petit::IFrameSource {
    TabRetryTouch& touch;
    explicit TabRetryFrames(TabRetryTouch& t) : touch(t) {}
    petit::Result<petit::Image> capture() override {
        petit::Image img(1280, 720, 3, 20);
        if (!touch.switched) {
            fill_rect_bgr(img, 66, 25, 144, 30, 80, 190, 235);
        } else {
            fill_rect_bgr(img, 268, 25, 144, 30, 80, 190, 235);
        }
        return petit::Result<petit::Image>::success(std::move(img));
    }
};

struct TabOcr final : public petit::IOcrProvider {
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        std::vector<petit::OcrHit> out;
        if (roi.y < 100) {
            out.push_back({"星空好友", {340, 32, 88, 24}, 0.98f});
        }
        return out;
    }
};

void test_visitor_tab_and_banner_and_shift() {
    petit::CoordMapper mapper(1280, 720);

    petit::Image visitor_img(1280, 720, 3, 20);
    fill_rect_bgr(visitor_img, 66, 25, 144, 30, 80, 190, 235);
    EXPECT_TRUE(petit::is_visitor_tab_active(visitor_img.view(), mapper));

    petit::Image friends_img(1280, 720, 3, 20);
    fill_rect_bgr(friends_img, 268, 25, 144, 30, 80, 190, 235);
    EXPECT_TRUE(!petit::is_visitor_tab_active(friends_img.view(), mapper));

    EXPECT_TRUE(petit::is_friend_pinned_banner("支将在友呼列表中置顶显示", 105));
    EXPECT_TRUE(petit::is_friend_pinned_banner("友呼列表中置顶显示", 110));
    EXPECT_TRUE(!petit::is_friend_pinned_banner("友呼列表中置顶显示", 185));
    EXPECT_TRUE(!petit::is_friend_pinned_banner("好友A 3小时前", 110));

    std::vector<petit::FriendListRow> before = {
        {"支将在友呼列表中置顶显示", 105, {200, 105}},
        {"好友1", 185, {200, 185}},
        {"好友2", 279, {200, 279}},
        {"离线", 320, {200, 320}},
        {"离线", 414, {200, 414}},
        {"好友3", 373, {200, 373}},
    };
    std::vector<petit::FriendListRow> after = {
        {"支将在友呼列表中置顶显示", 105, {200, 105}},
        {"好友1", 105, {200, 105}},
        {"好友2", 197, {200, 197}},
        {"好友3", 293, {200, 293}},
    };
    const auto shift = petit::compute_friend_page_shift(before, after);
    EXPECT_TRUE(shift.has_value());
    EXPECT_EQ(*shift, 80);

    std::vector<petit::FriendListRow> banner_only = {{"反将在友呼列表中置顶显示", 105, {200, 105}}};
    EXPECT_TRUE(!petit::compute_friend_page_shift(banner_only, banner_only).has_value());

    std::vector<petit::FriendListRow> bad_after = {
        {"好友1", 105, {200, 105}},
        {"好友2", 260, {200, 260}},
    };
    EXPECT_TRUE(!petit::compute_friend_page_shift(before, bad_after).has_value());
}

void test_selected_friend_marker_detection() {
    petit::CoordMapper mapper(1280, 720);

    petit::Image img_marker(1280, 720, 3, 25);
    fill_rect_bgr(img_marker, 20, 220, 12, 20, 50, 210, 240);
    const auto y1 = petit::detect_selected_friend_y_720(img_marker.view(), mapper);
    EXPECT_TRUE(y1.has_value());
    EXPECT_TRUE(*y1 >= 225 && *y1 <= 235);

    petit::Image img_cream(1280, 720, 3, 25);
    fill_rect_bgr(img_cream, 130, 323 - 26, 195, 52, 210, 235, 245);
    const auto y2 = petit::detect_selected_friend_y_720(img_cream.view(), mapper);
    EXPECT_TRUE(y2.has_value());
    EXPECT_EQ(*y2, 323);
}

void test_ensure_friends_tab_retries_and_aborts_when_stuck() {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;
    TabOcr ocr;

    {
        TabRetryTouch tb;
        tb.switch_on_second_click = true;
        TabRetryFrames frames(tb);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        petit::Image init = frames.capture().value;
        EXPECT_TRUE(petit::ensure_friends_tab_active(ctx, init));
        EXPECT_EQ(tb.clicks, 1);
    }

    {
        TabRetryTouch tb;
        tb.switch_on_second_click = false;
        TabRetryFrames frames(tb);
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.frames = &frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        petit::Image init = frames.capture().value;
        EXPECT_TRUE(!petit::ensure_friends_tab_active(ctx, init));
        EXPECT_EQ(tb.clicks, 2);
    }

    // 截屏始终为空帧时，绝不可放行返回 true。
    {
        struct EmptyFrames final : public petit::IFrameSource {
            petit::Result<petit::Image> capture() override {
                return petit::Result<petit::Image>::failure("empty");
            }
        };
        TabRetryTouch tb;
        EmptyFrames empty_frames;
        petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
        petit::TaskContext ctx{};
        ctx.clock = &clock;
        ctx.frames = &empty_frames;
        ctx.touch = &guard;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        petit::Image empty_img;
        EXPECT_TRUE(!petit::ensure_friends_tab_active(ctx, empty_img));
        EXPECT_EQ(tb.clicks, 0);
    }
}

void test_rewind_and_scroll_down_paging() {
    petit::CoordMapper mapper(1280, 720);
    FakeClock clock;

    struct PagingState {
        int scroll_offset = 94;
    } pst;

    struct PagingTouch final : public petit::ITouchBackend {
        PagingState& st;
        explicit PagingTouch(PagingState& s) : st(s) {}
        bool touch_down(int, int, int, int) override { return true; }
        bool touch_move(int, int, int, int) override { return true; }
        bool touch_up(int) override { return true; }
        bool click(int, int, int, int) override { return true; }
        bool swipe(int, int y1, int, int y2, int, int, int) override {
            if (y2 > y1) {
                st.scroll_offset = std::max(0, st.scroll_offset - 94);
            } else {
                st.scroll_offset = std::min(188, st.scroll_offset + 94);
            }
            return true;
        }
    };

    struct PagingFrames final : public petit::IFrameSource {
        petit::Result<petit::Image> capture() override {
            petit::Image img(1280, 720, 3, 25);
            fill_rect_bgr(img, 268, 25, 144, 30, 80, 190, 235);
            return petit::Result<petit::Image>::success(std::move(img));
        }
    };

    struct PagingOcr final : public petit::IOcrProvider {
        PagingState& st;
        explicit PagingOcr(PagingState& s) : st(s) {}
        std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect&) override {
            std::vector<petit::OcrHit> out;
            if (st.scroll_offset == 0) {
                out.push_back({"支将在友呼列表中置顶显示", {120, 96, 200, 18}, 0.98f});
            }
            for (int i = 0; i < 8; ++i) {
                const int y = 185 + i * 94 - st.scroll_offset;
                if (y >= 100 && y <= 630) {
                    out.push_back({"好友" + std::to_string(i), {130, y - 10, 80, 20}, 0.98f});
                }
            }
            return out;
        }
    };

    PagingTouch tb(pst);
    PagingFrames frames;
    PagingOcr ocr(pst);
    petit::TouchGuard guard(tb, petit::capability_for_backend(petit::BackendMode::Shizuku));
    petit::TaskContext ctx{};
    ctx.clock = &clock;
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    std::vector<petit::FriendListRow> top_rows;
    bool has_banner = false;
    EXPECT_TRUE(petit::rewind_friends_list_to_top(ctx, top_rows, has_banner));
    EXPECT_EQ(pst.scroll_offset, 0);
    EXPECT_TRUE(has_banner);

    std::vector<petit::FriendListRow> next_rows;
    petit::Image scrolled_frame;
    const auto shift = petit::scroll_friends_list_down(ctx, top_rows, next_rows, &scrolled_frame);
    EXPECT_TRUE(shift.has_value());
    EXPECT_EQ(*shift, 94);
    EXPECT_EQ(pst.scroll_offset, 94);
    EXPECT_TRUE(!scrolled_frame.empty());
}

} // namespace

int main() {
    test_visitor_tab_and_banner_and_shift();
    test_selected_friend_marker_detection();
    test_ensure_friends_tab_retries_and_aborts_when_stuck();
    test_rewind_and_scroll_down_paging();
    if (g_failed == 0) {
        std::printf("[PASS] test_recovery_friend_paging: all tests passed.\n");
        return 0;
    }
    std::fprintf(stderr, "[FAIL] test_recovery_friend_paging: %d failure(s).\n", g_failed);
    return 1;
}
