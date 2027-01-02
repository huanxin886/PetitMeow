#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/account_uid_reader.hpp"
#include "petit/backpack_scan.hpp"
#include "petit/common/runtime/runtime_env.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/json_lite.hpp"
#include "petit/touch_guard.hpp"

namespace {

class SimClock final : public petit::IClock {
public:
    double now = 100.0;
    double now_s() const override { return now; }
    void sleep_s(double s) override {
        if (s > 0.0) now += s;
    }
};

struct TouchEvent {
    std::string op;
    int x1 = 0;
    int y1 = 0;
    int x2 = 0;
    int y2 = 0;
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    std::vector<TouchEvent> events;
    std::function<void(const TouchEvent&)> on_event;

    bool touch_down(int, int x, int y, int) override {
        record({"down", x, y, 0, 0});
        return true;
    }
    bool touch_move(int, int x, int y, int) override {
        record({"move", x, y, 0, 0});
        return true;
    }
    bool touch_up(int) override {
        record({"up", 0, 0, 0, 0});
        return true;
    }
    bool click(int x, int y, int, int) override {
        record({"click", x, y, 0, 0});
        return true;
    }
    bool swipe(int x1, int y1, int x2, int y2, int, int, int) override {
        record({"swipe", x1, y1, x2, y2});
        return true;
    }

private:
    void record(TouchEvent ev) {
        events.push_back(ev);
        if (on_event) on_event(ev);
    }
};

class FnFrameSource final : public petit::IFrameSource {
public:
    explicit FnFrameSource(std::function<petit::Image()> fn) : fn_(std::move(fn)) {}
    petit::Result<petit::Image> capture() override {
        return petit::Result<petit::Image>::success(fn_());
    }

private:
    std::function<petit::Image()> fn_;
};

class FnOcrProvider final : public petit::IOcrProvider {
public:
    using Fn = std::function<std::vector<petit::OcrHit>(const petit::ImageView&, const petit::Rect&, const petit::OcrOptions&)>;
    explicit FnOcrProvider(Fn fn) : fn_(std::move(fn)) {}

    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame, const petit::Rect& roi) override {
        return recognize(frame, roi, petit::OcrOptions{});
    }
    std::vector<petit::OcrHit> recognize(const petit::ImageView& frame,
                                         const petit::Rect& roi,
                                         const petit::OcrOptions& opts) override {
        return fn_ ? fn_(frame, roi, opts) : std::vector<petit::OcrHit>{};
    }

private:
    Fn fn_;
};

void fill_bgr(petit::Image& img, std::uint8_t b, std::uint8_t g, std::uint8_t r) {
    for (int y = 0; y < img.height(); ++y) {
        for (int x = 0; x < img.width(); ++x) {
            img.set_bgr(x, y, b, g, r);
        }
    }
}

// 构造 64x64 合成背包格位：背景为面板色，半径 28 圆盘内绘制高区分度纹理，可选渲染堆叠数字。
petit::Image make_synth_cell(int seed, int count = 0) {
    petit::Image cell(petit::kBagCellSize, petit::kBagCellSize, petit::PixelFormat::BGR24, 0);
    fill_bgr(cell,
             static_cast<std::uint8_t>(petit::kBagPanelBgr[0]),
             static_cast<std::uint8_t>(petit::kBagPanelBgr[1]),
             static_cast<std::uint8_t>(petit::kBagPanelBgr[2]));
    const int base_b = 30 + (seed * 53) % 130;
    const int base_g = 30 + (seed * 97) % 130;
    const int base_r = 30 + (seed * 131) % 130;
    constexpr int kHalf = petit::kBagCellSize / 2;

    for (int y = 0; y < petit::kBagCellSize; ++y) {
        const int dy = y - kHalf;
        for (int x = 0; x < petit::kBagCellSize; ++x) {
            const int dx = x - kHalf;
            const int r2 = dx * dx + dy * dy;
            if (r2 > 28 * 28) continue;
            int b = base_b, g = base_g, r = base_r;
            if (r2 < 21 * 21) {
                const bool stripe = (((dx + 32) / 6 + (dy + 32) / 6 + seed) & 1) == 0;
                if (stripe) {
                    b = std::clamp(b + 35, 0, 175);
                    g = std::clamp(g - 20, 10, 175);
                    r = std::clamp(r + 25, 0, 175);
                }
            }
            cell.set_bgr(x, y,
                         static_cast<std::uint8_t>(b),
                         static_cast<std::uint8_t>(g),
                         static_cast<std::uint8_t>(r));
        }
    }
    if (count >= 2) {
        petit::render_bag_number_glyph_for_test(cell, count);
    }
    return cell;
}

petit::BagRow make_synth_row(double y, const std::array<int, 4>& seeds, const std::array<int, 4>& counts = {0, 0, 0, 0}) {
    petit::BagRow row{};
    row.y = y;
    for (int col = 0; col < 4; ++col) {
        if (seeds[static_cast<std::size_t>(col)] < 0) continue;
        row.cells.emplace(col, make_synth_cell(seeds[static_cast<std::size_t>(col)],
                                               counts[static_cast<std::size_t>(col)]));
        const int cx = static_cast<int>(std::lround(petit::bag_column_x(col, y, 720, 1280)));
        row.centres.emplace(col, petit::Point{cx, static_cast<int>(std::lround(y))});
    }
    return row;
}

petit::Image render_bag_frame(const std::vector<petit::BagRow>& rows, int w = 1280, int h = 720) {
    petit::Image frame(w, h, petit::PixelFormat::BGR24, 0);
    fill_bgr(frame,
             static_cast<std::uint8_t>(petit::kBagPanelBgr[0]),
             static_cast<std::uint8_t>(petit::kBagPanelBgr[1]),
             static_cast<std::uint8_t>(petit::kBagPanelBgr[2]));
    constexpr int kHalf = petit::kBagCellSize / 2;
    for (const auto& row : rows) {
        const int cy = static_cast<int>(std::lround(row.y));
        for (const auto& [col, cell] : row.cells) {
            const int cx = static_cast<int>(std::lround(petit::bag_column_x(col, row.y, h, w)));
            for (int y = 0; y < cell.height(); ++y) {
                const int py = cy - kHalf + y;
                if (py < 0 || py >= h) continue;
                for (int x = 0; x < cell.width(); ++x) {
                    const int px = cx - kHalf + x;
                    if (px < 0 || px >= w) continue;
                    const std::uint8_t* p = cell.ptr(x, y);
                    frame.set_bgr(px, py, p[0], p[1], p[2]);
                }
            }
        }
    }
    return frame;
}

petit::Image shift_cell_right(const petit::Image& src, int shift_x) {
    petit::Image dst(src.width(), src.height(), petit::PixelFormat::BGR24, 0);
    for (int y = 0; y < src.height(); ++y) {
        for (int x = 0; x < src.width(); ++x) {
            const int sx = std::clamp(x - shift_x, 0, src.width() - 1);
            const std::uint8_t* p = src.ptr(sx, y);
            dst.set_bgr(x, y, p[0], p[1], p[2]);
        }
    }
    return dst;
}

} // namespace

// 1. 校验 6 页签元数据（含服装 "Clothes" 映射）与弧形四列坐标公式（720p 及超宽屏右锚定）。
PETIT_TEST(tabs_and_column_x_curve_math) {
    const auto& tabs = petit::backpack_tabs();
    EXPECT_EQ(tabs.size(), 6u);
    EXPECT_EQ(tabs[0].key, std::string("consumables"));
    EXPECT_EQ(tabs[0].y_720, 215);
    EXPECT_EQ(tabs[0].bpp_tabs.size(), 3u);
    EXPECT_EQ(tabs[1].key, std::string("planting"));
    EXPECT_EQ(tabs[1].y_720, 273);
    EXPECT_EQ(tabs[2].key, std::string("creatures"));
    EXPECT_TRUE(tabs[2].stars);
    EXPECT_EQ(tabs[3].key, std::string("clothing"));
    EXPECT_FALSE(tabs[3].stacks);
    EXPECT_EQ(tabs[3].bpp_tabs.size(), 1u);
    EXPECT_EQ(tabs[3].bpp_tabs[0], std::string("Clothes")); // 严禁误写为 "Clothing"
    EXPECT_EQ(tabs[4].key, std::string("furniture"));
    EXPECT_EQ(tabs[5].key, std::string("others"));
    EXPECT_EQ(tabs[5].bpp_tabs[0], std::string("Other"));

    EXPECT_TRUE(petit::find_backpack_tab("CLOTHING") != nullptr);
    EXPECT_EQ(petit::find_backpack_tab("服装")->key, std::string("clothing"));
    EXPECT_TRUE(petit::find_backpack_tab("others") != nullptr);
    EXPECT_EQ(petit::find_backpack_tab("others")->key, std::string("others"));
    EXPECT_TRUE(petit::find_backpack_tab("other") != nullptr);
    EXPECT_EQ(petit::find_backpack_tab("other")->key, std::string("others"));
    EXPECT_TRUE(petit::find_backpack_tab("OTHER") != nullptr);
    EXPECT_EQ(petit::find_backpack_tab("OTHER")->key, std::string("others"));
    EXPECT_TRUE(petit::find_backpack_tab("其他") != nullptr);
    EXPECT_EQ(petit::find_backpack_tab("其他")->key, std::string("others"));
    EXPECT_TRUE(petit::find_backpack_tab("nonexistent") == nullptr);

    // 720p 中心行 d=0 精确等于 kBagColumns
    for (int col = 0; col < 4; ++col) {
        EXPECT_NEAR(petit::bag_column_x(col, 360.0, 720, 1280),
                    petit::kBagColumns[static_cast<std::size_t>(col)], 1e-9);
    }
    // 顶部与底部二次弧线偏移：column_x = (W - 1280) + COLUMNS[col] + 2.03e-4 * d^2 - 0.0123 * d
    const double d_top = 102.0 - 360.0;
    const double exp_top = 919.1 + 2.03e-4 * d_top * d_top - 0.0123 * d_top;
    EXPECT_NEAR(petit::bag_column_x(0, 102.0, 720, 1280), exp_top, 1e-9);

    const double d_bot = 600.0 - 360.0;
    const double exp_bot = 1128.4 + 2.03e-4 * d_bot * d_bot - 0.0123 * d_bot;
    EXPECT_NEAR(petit::bag_column_x(3, 600.0, 720, 1280), exp_bot, 1e-9);

    // 超宽屏 1600x720 右边缘锚定偏移 +320
    EXPECT_NEAR(petit::bag_column_x(0, 102.0, 720, 1600), exp_top + 320.0, 1e-9);
}

// 2. 校验网格行检测、底板判空、UNDER_CURSOR 边界以及 BagList 翻页拼接（含 SPRING 回弹与 loose 歧义追踪）。
PETIT_TEST(grid_detection_and_bag_list_stitching) {
    // 2a. 行检测 + bag_ends_below + bag_rest_at_end
    std::vector<petit::BagRow> two_rows = {
        make_synth_row(102.0, {1, 2, 3, 4}),
        make_synth_row(102.0 + petit::kBagRowPitch, {5, 6, -1, -1}),
    };
    const petit::Image frame = render_bag_frame(two_rows);
    const auto detected = petit::detect_bag_rows(frame.view());
    EXPECT_EQ(detected.size(), 2u);
    EXPECT_EQ(detected[0].cells.size(), 4u);
    EXPECT_EQ(detected[1].cells.size(), 2u);
    EXPECT_TRUE(petit::bag_rest_at_end(detected, 720, true));
    EXPECT_TRUE(petit::bag_ends_below(detected, frame.view()));

    // 2b. bag_same_place 与 UNDER_CURSOR = 2 边界
    std::vector<petit::BagRow> before_uc;
    std::vector<petit::BagRow> after_uc_1;
    std::vector<petit::BagRow> after_uc_3;
    for (int r = 0; r < 5; ++r) {
        const double y = 102.0 + r * petit::kBagRowPitch;
        before_uc.push_back(make_synth_row(y, (r == 4) ? std::array<int, 4>{9, 1, 1, 1} : std::array<int, 4>{1, 1, 1, 1}));
        after_uc_1.push_back(make_synth_row(y, {1, 1, 1, 1}));
        after_uc_3.push_back(make_synth_row(y, (r == 4) ? std::array<int, 4>{1, 9, 10, 11} : std::array<int, 4>{1, 1, 1, 1}));
    }
    EXPECT_EQ(petit::bag_same_place(before_uc, before_uc), petit::BagSamePlace::Same);
    EXPECT_EQ(petit::bag_same_place(before_uc, after_uc_1), petit::BagSamePlace::Uncertain);
    EXPECT_EQ(petit::bag_same_place(after_uc_1, after_uc_3), petit::BagSamePlace::Different);

    // 2c. BagList 多页正常拼接 + SPRING=2 回弹 + find_above
    std::vector<std::array<int, 4>> all_seeds;
    for (int r = 0; r < 10; ++r) {
        all_seeds.push_back({r * 4 + 1, r * 4 + 2, r * 4 + 3, r * 4 + 4});
    }
    auto slice_page = [&](int start_row, int count) {
        std::vector<petit::BagRow> p;
        for (int i = 0; i < count; ++i) {
            p.push_back(make_synth_row(102.0 + i * petit::kBagRowPitch,
                                       all_seeds[static_cast<std::size_t>(start_row + i)]));
        }
        return p;
    };

    petit::BagList listed;
    std::string err;
    EXPECT_TRUE(listed.add(slice_page(0, 6), {}, &err));
    EXPECT_TRUE(listed.add(slice_page(3, 6), {3.0 * petit::kBagRowPitch, petit::kBagDragOff}, &err));
    EXPECT_TRUE(listed.add(slice_page(4, 6), {1.0 * petit::kBagRowPitch, petit::kBagDragOff}, &err));
    EXPECT_EQ(listed.row_count(), 10u);
    EXPECT_EQ(listed.cell_count(), 40u);
    EXPECT_TRUE(listed.loose_rows().empty());
    EXPECT_EQ(listed.top_row(), 4);
    EXPECT_EQ(listed.views(4, 0).size(), 3u);
    EXPECT_EQ(listed.cells().size(), 40u);

    // SPRING=2 允许回弹最多 2 行（top_=4 -> row=2）
    EXPECT_TRUE(listed.add(slice_page(2, 6), {-2.0 * petit::kBagRowPitch, petit::kBagDragOff}, &err));
    EXPECT_EQ(listed.top_row(), 2);

    // find_above 向上回翻寻址
    const auto found_row = listed.find_above(slice_page(0, 6), {-2.0 * petit::kBagRowPitch, petit::kBagDragOff}, &err);
    EXPECT_TRUE(found_row.has_value());
    EXPECT_EQ(*found_row, 0);

    // 2d. 连续相同 99 堆叠行触发 loose 歧义追踪
    petit::BagList dup_list;
    auto make_dup_page = [&]() {
        std::vector<petit::BagRow> p;
        for (int i = 0; i < 6; ++i) {
            p.push_back(make_synth_row(102.0 + i * petit::kBagRowPitch, {7, 7, 7, 7}, {99, 99, 99, 99}));
        }
        return p;
    };
    EXPECT_TRUE(dup_list.add(make_dup_page(), {}, &err));
    EXPECT_TRUE(dup_list.add(make_dup_page(), {2.0 * petit::kBagRowPitch, 1.5 * petit::kBagRowPitch}, &err));
    EXPECT_FALSE(dup_list.loose_rows().empty());
}

// 3. 校验堆叠数字字模识别、色度门控拦截、双 ROI OCR 回退与多视角投票。
PETIT_TEST(bag_number_glyph_color_gate_ocr_and_vote) {
    // 3a. parse_shown_bag_count 严格拒绝 "1" / "0" / 前导零 / 越界
    EXPECT_FALSE(petit::parse_shown_bag_count("1").has_value());
    EXPECT_FALSE(petit::parse_shown_bag_count("0").has_value());
    EXPECT_FALSE(petit::parse_shown_bag_count("05").has_value());
    EXPECT_FALSE(petit::parse_shown_bag_count("100").has_value());
    EXPECT_EQ(*petit::parse_shown_bag_count("2"), 2);
    EXPECT_EQ(*petit::parse_shown_bag_count("99"), 99);

    // 3b. 单/双位游戏字模直出
    const petit::Image clean = make_synth_cell(3, 0);
    EXPECT_EQ(*petit::plain_bag_number(clean.view()), 1);
    EXPECT_EQ(*petit::read_bag_number(clean.view(), nullptr), 1);

    for (int expected : {3, 8, 14, 48, 99}) {
        const petit::Image cell = make_synth_cell(5, expected);
        const auto plain = petit::plain_bag_number(cell.view());
        EXPECT_TRUE(plain.has_value());
        EXPECT_EQ(*plain, expected);
    }

    // 3c. 色度门控拒判：非标笔画色（蓝紫笔画 R-B<10）与非标描边色（艳绿描边 G-(B+R)/2>30）均应拦截
    petit::Image bad_stroke = make_synth_cell(4, 0);
    petit::render_bag_number_glyph_for_test(bad_stroke, 7, /*stroke_bgr=*/{180, 90, 110}, /*outline_bgr=*/{215, 232, 236});
    EXPECT_TRUE(petit::detect_bag_digits(bad_stroke.view()).empty());
    EXPECT_EQ(*petit::read_bag_number(bad_stroke.view(), nullptr), 1);

    petit::Image bad_outline = make_synth_cell(4, 0);
    petit::render_bag_number_glyph_for_test(bad_outline, 7, /*stroke_bgr=*/{50, 60, 75}, /*outline_bgr=*/{80, 220, 80});
    EXPECT_TRUE(petit::detect_bag_digits(bad_outline.view()).empty());

    // 3d. 双 ROI OCR 回退：右移 3px 使单数字越出 kSingleXMax(21.5) 触发双 ROI OCR 校验（80x80 扩展图）
    const petit::Image shifted = shift_cell_right(make_synth_cell(2, 4), 3);
    EXPECT_FALSE(petit::plain_bag_number(shifted.view()).has_value());
    int ocr_calls = 0;
    bool saw_look1 = false;
    bool saw_look2 = false;
    const auto fallback_val = petit::read_bag_number(
        shifted.view(),
        [&](const petit::ImageView& wide, const petit::Rect& roi) -> std::pair<std::string, double> {
            ++ocr_calls;
            EXPECT_EQ(wide.width(), petit::kBagCellSize + 2 * petit::kBagNumberOcrBorder);
            EXPECT_EQ(wide.height(), petit::kBagCellSize + 2 * petit::kBagNumberOcrBorder);
            if (roi.x == petit::kBagNumberOcrLook1.x && roi.w == petit::kBagNumberOcrLook1.w) saw_look1 = true;
            if (roi.x == petit::kBagNumberOcrLook2.x && roi.w == petit::kBagNumberOcrLook2.w) saw_look2 = true;
            return {"4", 0.96};
        });
    EXPECT_EQ(ocr_calls, 2);
    EXPECT_TRUE(saw_look1 && saw_look2);
    EXPECT_TRUE(fallback_val.has_value());
    EXPECT_EQ(*fallback_val, 4);

    // 3e. 多视角投票：任一 >1 覆盖 1/nullopt；两个冲突 >1 返回 nullopt；判 1 需 own==1 或 >=2 视角==1
    EXPECT_EQ(*petit::vote_stack_count(1, {1, 5, std::nullopt}), 5);
    EXPECT_EQ(*petit::vote_stack_count(std::nullopt, {std::nullopt, 12}), 12);
    EXPECT_FALSE(petit::vote_stack_count(5, {5, 7}).has_value());
    EXPECT_FALSE(petit::vote_stack_count(std::nullopt, {3, 8}).has_value());
    EXPECT_EQ(*petit::vote_stack_count(1, {1}), 1);
    EXPECT_FALSE(petit::vote_stack_count(std::nullopt, {1}).has_value());
    EXPECT_EQ(*petit::vote_stack_count(std::nullopt, {1, 1}), 1);
    EXPECT_FALSE(petit::vote_stack_count(std::nullopt, {std::nullopt, std::nullopt}).has_value());
}

// 4. 校验生物三星检测（0..3 星）与选中态亮环 >=60% 覆盖抑制。
PETIT_TEST(creature_stars_and_selected_ring_suppression) {
    auto make_creature_cell = [](int num_stars, bool with_selected_ring) {
        petit::Image cell(petit::kBagCellSize, petit::kBagCellSize, petit::PixelFormat::BGR24, 0);
        fill_bgr(cell, 70, 90, 85);
        constexpr int kMid = petit::kBagCellSize / 2;
        for (int i = 0; i < num_stars; ++i) {
            const auto [ox, oy] = petit::kBagCreatureStars[static_cast<std::size_t>(i)];
            const int cx = kMid + ox;
            const int cy = kMid + oy;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    cell.set_bgr(cx + dx, cy + dy, 215, 252, 253); // 9 像素奶油星 >= MIN_STAR(7)
                }
            }
        }
        if (with_selected_ring) {
            for (int y = 0; y < petit::kBagCellSize; ++y) {
                for (int x = 0; x < petit::kBagCellSize; ++x) {
                    const double r = std::hypot(static_cast<double>(x - kMid), static_cast<double>(y - kMid));
                    if (r > 30.5 && r < 32.0) {
                        cell.set_bgr(x, y, 226, 254, 254); // RING_COLOUR 覆盖 100% 选中环
                    }
                }
            }
        }
        return cell;
    };

    for (int s = 0; s <= 3; ++s) {
        EXPECT_EQ(petit::detect_creature_stars(make_creature_cell(s, false).view()), s);
    }
    // 选中亮环覆盖 >=60% 时必须抑制星级返回 0
    EXPECT_EQ(petit::detect_creature_stars(make_creature_cell(3, true).view()), 0);
    EXPECT_EQ(petit::vote_creature_stars(0, {0, 3, 3}), 3);
    EXPECT_EQ(petit::vote_creature_stars(0, {2, 3}), 0);
    // PR #1939：own 与视角的任意冲突严格置 0（未知），禁忽视冲突或少数服从多数
    EXPECT_EQ(petit::vote_creature_stars(2, {0, 3}), 0);
}

// 5. 校验 MISREAD 错字映射与 shared_icon_groups 共享图标隔离索引。
PETIT_TEST(card_text_misread_and_shared_icon_index) {
    EXPECT_EQ(petit::normalize_backpack_card_text("国膨吡帯鬢茧漿菱鱂"),
              std::string("围嘭嘭带鬓萤浆萎鳉"));

    const std::string catalog_json = R"({
        "items": [
            {"id": 1001, "n": "蓝风铃花苗", "t": "Planting"},
            {"id": 1002, "n": "红玫瑰花苗", "t": "Planting"},
            {"id": 2001, "n": "小麦", "t": "Planting"},
            {"id": 3001, "n": "白衬衫", "t": "Clothes"}
        ],
        "shared_icon_groups": [
            {"cid": 42, "n": "蓝风铃花苗", "same_q": [{"id": 1001, "n": "蓝风铃花苗"}, {"id": 1002, "n": "红玫瑰花苗"}]}
        ]
    })";
    petit::BackpackSharedIconIndex idx;
    EXPECT_TRUE(idx.load_from_json(catalog_json));
    EXPECT_TRUE(idx.is_shared_class(42));
    EXPECT_TRUE(idx.is_shared_item_id(1001));
    EXPECT_TRUE(idx.is_shared_item_id(1002));
    EXPECT_TRUE(idx.is_shared_name("蓝风铃花苗"));
    EXPECT_FALSE(idx.is_shared_item_id(2001));

    const auto hit = idx.lookup_card_name("小麦", {"Planting"});
    EXPECT_TRUE(hit.has_value());
    EXPECT_EQ(hit->first, 2001);
    EXPECT_EQ(hit->second, std::string("小麦"));
}

// 6. 关键安全门：格连商店出售页（SHOP_ROI 含「格连商店」）必须零点击立即中止。
PETIT_TEST(glenn_shop_safety_abort_zero_touches) {
    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    const petit::Image frame = render_bag_frame({make_synth_row(102.0, {1, 2, -1, -1})});
    FnFrameSource frames([&]() { return frame.clone(); });
    FnOcrProvider ocr([](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions&) {
        std::vector<petit::OcrHit> hits;
        if (roi.x == petit::kBagShopRoi720.x && roi.y == petit::kBagShopRoi720.y) {
            hits.push_back({"格连商店", {30, 12, 120, 28}, 0.99});
        } else if (roi.x >= 800 && roi.y < 100) {
            hits.push_back({"消耗品", {860, 16, 100, 32}, 0.98});
        }
        return hits;
    });

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;

    petit::BackpackScanConfig cfg{};
    cfg.tabs = {"consumables"};
    const auto res = petit::run_backpack_scan(ctx, cfg);

    EXPECT_FALSE(res.ok);
    EXPECT_TRUE(res.shop_aborted);
    EXPECT_EQ(res.stop_reason, std::string("glenn_shop_guard"));
    EXPECT_TRUE(touch_backend.events.empty()); // 严格零点击、零滑动
}

// 7. 端到端单页签扫描（卡片 OCR 回退 + 堆叠读数 + 结构化 metric JSON 契约）。
PETIT_TEST(end_to_end_scan_and_metric_payload_serialization) {
    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    const auto row0 = make_synth_row(102.0, {2, 6, -1, -1}, {14, 0, 0, 0});
    const petit::Image base_frame = render_bag_frame({row0});
    int last_clicked_x = -1;
    touch_backend.on_event = [&](const TouchEvent& ev) {
        if (ev.op == "click") last_clicked_x = ev.x1;
    };

    FnFrameSource frames([&]() { return base_frame.clone(); });
    FnOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions&) {
        std::vector<petit::OcrHit> hits;
        if (roi.x == petit::kBagShopRoi720.x && roi.y == petit::kBagShopRoi720.y) {
            return hits; // 非格连商店
        }
        if (roi.x >= 800 && roi.y < 100) {
            hits.push_back({"种植及材料", {860, 16, 130, 32}, 0.99});
        } else if (roi.x >= 550 && roi.x < 700 && roi.y >= 180) {
            const int col0_x = row0.centres.at(0).x;
            const int col1_x = row0.centres.at(1).x;
            if (std::abs(last_clicked_x - col0_x) < 25) {
                hits.push_back({"小麦", {610, 212, 80, 26}, 0.98});
            } else if (std::abs(last_clicked_x - col1_x) < 25) {
                hits.push_back({"番茄", {610, 212, 80, 26}, 0.98});
            }
        }
        return hits;
    });

    petit::BackpackSharedIconIndex shared_idx;
    EXPECT_TRUE(shared_idx.load_from_json(R"({
        "items": [
            {"id": 2001, "n": "小麦", "t": "Planting"},
            {"id": 2002, "n": "番茄", "t": "Planting"}
        ],
        "shared_icon_groups": []
    })"));

    std::vector<std::string> metric_lines;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.log = [&](std::string_view line) {
        if (line.find("@@PETIT:METRIC@@") != std::string_view::npos) {
            metric_lines.emplace_back(line);
        }
    };

    petit::BackpackScanConfig cfg{};
    cfg.account_key = "acct_hash_demo";
    cfg.tabs = {"planting"};
    cfg.settle_interval_s = 0.0;
    cfg.max_settle_polls = 2;

    const auto res = petit::run_backpack_scan(ctx, cfg, nullptr, &shared_idx);
    EXPECT_TRUE(res.ok);
    EXPECT_FALSE(res.shop_aborted);
    EXPECT_EQ(res.tab_results.size(), 1u);
    const auto& tr = res.tab_results[0];
    EXPECT_EQ(tr.tab, std::string("planting"));
    EXPECT_TRUE(tr.whole);
    EXPECT_EQ(tr.cells, 2);
    EXPECT_EQ(tr.unknown, 0);
    EXPECT_EQ(tr.items.size(), 2u);
    EXPECT_EQ(tr.items[0].name, std::string("小麦"));
    EXPECT_EQ(*tr.items[0].count, 14);
    EXPECT_EQ(tr.items[1].name, std::string("番茄"));
    EXPECT_EQ(*tr.items[1].count, 1);
    EXPECT_EQ(metric_lines.size(), 1u);

    // 额外校验 !whole 场景下 JSON 序列化 schema（含 count=null 与 stars=3）
    petit::BackpackTabScanResult partial{};
    partial.tab = "creatures";
    partial.cells = 3;
    partial.unknown = 1;
    partial.whole = false;
    partial.items.push_back({5001, "蓝蝶", std::nullopt, 3});
    const auto metric_json = petit::build_backpack_scan_sync_metric_json("acct_hash_01", partial);
    const auto reparsed = petit::parse_json(metric_json.dump());
    EXPECT_TRUE(reparsed.ok());
    auto req = [](const petit::JsonValue& obj, std::string_view key) -> const petit::JsonValue& {
        const auto* v = obj.find(key);
        EXPECT_TRUE(v != nullptr);
        return *v;
    };
    EXPECT_EQ(req(reparsed.value, "phase").as_string(), std::string("backpack_scan_sync"));
    EXPECT_EQ(req(reparsed.value, "account_key").as_string(), std::string("acct_hash_01"));
    EXPECT_EQ(req(reparsed.value, "tab").as_string(), std::string("creatures"));
    EXPECT_EQ(req(reparsed.value, "cells").as_int(), 3);
    EXPECT_EQ(req(reparsed.value, "unknown").as_int(), 1);
    EXPECT_FALSE(req(reparsed.value, "whole").as_bool(true));
    const auto& items_arr = req(reparsed.value, "items").as_array();
    EXPECT_EQ(items_arr.size(), 1u);
    EXPECT_EQ(req(items_arr[0], "id").as_int(), 5001);
    EXPECT_EQ(req(items_arr[0], "name").as_string(), std::string("蓝蝶"));
    EXPECT_TRUE(req(items_arr[0], "count").is_null());
    EXPECT_EQ(req(items_arr[0], "stars").as_int(), 3);
}

// 8. 回归测试 A4-1：统一盐值路径解析优先级与 PETIT_ACCOUNT_SALT_FILE 跨模块一致账号哈希。
PETIT_TEST(canonical_salt_path_and_petit_account_salt_file_match) {
    struct EnvCleanup {
        std::filesystem::path dir;
        ~EnvCleanup() {
            petit::common::clear_managed_runtime_env();
            std::error_code ec;
            if (!dir.empty()) std::filesystem::remove_all(dir, ec);
        }
    };

    const std::filesystem::path tmp_dir =
        std::filesystem::temp_directory_path() / "petit_test_backpack_scan_salt_a4_1";
    std::error_code ec;
    std::filesystem::remove_all(tmp_dir, ec);
    std::filesystem::create_directories(tmp_dir, ec);
    EnvCleanup cleanup{tmp_dir};

    const std::filesystem::path custom_salt_file = tmp_dir / "custom_salt.bin";
    const std::filesystem::path user_data_dir = tmp_dir / "user_data";
    const std::filesystem::path fallback_dir = tmp_dir / "fallback";
    const std::string known_salt(64u, 'a');
    {
        std::ofstream ofs(custom_salt_file, std::ios::binary | std::ios::trunc);
        ofs << known_salt;
    }

    // 校验优先级：PETIT_ACCOUNT_SALT_FILE > PI_USER_DATA_DIR/account_salt.bin > fallback_dir/account_salt.bin > {}
    petit::common::set_managed_runtime_env({
        {"PETIT_ACCOUNT_SALT_FILE", custom_salt_file.string()},
        {"PI_USER_DATA_DIR", user_data_dir.string()},
    });
    EXPECT_EQ(petit::AccountUidReader::resolve_salt_path(fallback_dir), custom_salt_file);

    petit::common::set_managed_runtime_env({
        {"PI_USER_DATA_DIR", user_data_dir.string()},
    });
    EXPECT_EQ(petit::AccountUidReader::resolve_salt_path(fallback_dir), user_data_dir / "account_salt.bin");

    petit::common::set_managed_runtime_env({});
    EXPECT_EQ(petit::AccountUidReader::resolve_salt_path(fallback_dir), fallback_dir / "account_salt.bin");
    EXPECT_TRUE(petit::AccountUidReader::resolve_salt_path().empty());

    // 端到端扫描校验：未显式配置 account_key 且 debug_root 为空时，仍通过 PETIT_ACCOUNT_SALT_FILE 生成权威 acct_<16hex>
    petit::common::set_managed_runtime_env({
        {"PETIT_ACCOUNT_SALT_FILE", custom_salt_file.string()},
    });

    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);
    petit::CoordMapper mapper(1280, 720);

    const auto row0 = make_synth_row(102.0, {2, -1, -1, -1}, {3, 0, 0, 0});
    const petit::Image frame = render_bag_frame({row0});
    int last_clicked_x = -1;
    touch_backend.on_event = [&](const TouchEvent& ev) {
        if (ev.op == "click") last_clicked_x = ev.x1;
    };

    bool show_uid = true;
    FnFrameSource frames([&]() { return frame.clone(); });
    FnOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions&) {
        std::vector<petit::OcrHit> hits;
        if (roi.x == petit::kBagShopRoi720.x && roi.y == petit::kBagShopRoi720.y) return hits;
        if (show_uid && roi.x >= 1000 && roi.y >= 660) {
            hits.push_back({"UID: 123456789", {1050, 685, 180, 28}, 0.99});
            return hits;
        }
        if (roi.x >= 800 && roi.y < 100) {
            hits.push_back({"种植及材料", {860, 16, 130, 32}, 0.99});
        } else if (roi.x >= 550 && roi.x < 700 && roi.y >= 180 && std::abs(last_clicked_x - row0.centres.at(0).x) < 25) {
            hits.push_back({"小麦", {610, 212, 80, 26}, 0.98});
        }
        return hits;
    });

    petit::BackpackSharedIconIndex shared_idx;
    EXPECT_TRUE(shared_idx.load_from_json(R"({"items":[{"id":2001,"n":"小麦","t":"Planting"}],"shared_icon_groups":[]})"));

    std::vector<std::string> metric_lines;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) {
        if (line.find("@@PETIT:METRIC@@") != std::string_view::npos) metric_lines.emplace_back(line);
    };

    petit::BackpackScanConfig cfg{};
    cfg.tabs = {"planting"};
    cfg.settle_interval_s = 0.0;
    cfg.max_settle_polls = 2;

    const auto res = petit::run_backpack_scan(ctx, cfg, nullptr, &shared_idx);
    const std::string expected_hash = petit::AccountUidReader::hash_uid_with_salt("123456789", known_salt);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.account_key, expected_hash);
    EXPECT_EQ(metric_lines.size(), 1u);
    const std::size_t json_pos = metric_lines[0].find('{');
    EXPECT_TRUE(json_pos != std::string::npos);
    const auto parsed_metric = petit::parse_json(metric_lines[0].substr(json_pos));
    EXPECT_TRUE(parsed_metric.ok());
    EXPECT_TRUE(parsed_metric.value.find("account_key") != nullptr);
    EXPECT_EQ(parsed_metric.value.find("account_key")->as_string(), expected_hash);

    // 无 UID 标签且未配置 account_key 时输出空串，避免伪造 "default" 被多账号 BackpackSyncBus 拒收
    show_uid = false;
    metric_lines.clear();
    const auto res_no_uid = petit::run_backpack_scan(ctx, cfg, nullptr, &shared_idx);
    EXPECT_TRUE(res_no_uid.ok);
    EXPECT_TRUE(res_no_uid.account_key.empty());
    EXPECT_EQ(metric_lines.size(), 1u);
    const auto parsed_no_uid = petit::parse_json(metric_lines[0].substr(metric_lines[0].find('{')));
    EXPECT_TRUE(parsed_no_uid.ok());
    EXPECT_EQ(parsed_no_uid.value.find("account_key")->as_string(), std::string());
}

// 9. 回归测试 A4-2：向上回顶时即使底部有空面板（bag_ends_below==true），也不得提前误判已到顶。
PETIT_TEST(upward_scroll_from_bottom_ignores_bag_ends_below) {
    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    const auto top_row0 = make_synth_row(102.0, {1, 2, -1, -1});
    const auto top_row1 = make_synth_row(102.0 + petit::kBagRowPitch, {10, -1, -1, -1});
    const auto bottom_row = make_synth_row(200.0, {10, -1, -1, -1});
    const petit::Image top_frame = render_bag_frame({top_row0, top_row1});
    const petit::Image bottom_frame = render_bag_frame({bottom_row});

    // 前置断言：底部帧 bag_ends_below 为真且未贴顶（bag_rest_at_end top=true 为假）
    const auto bottom_detected = petit::detect_bag_rows(bottom_frame.view());
    EXPECT_TRUE(petit::bag_ends_below(bottom_detected, bottom_frame.view()));
    EXPECT_FALSE(petit::bag_rest_at_end(bottom_detected, 720, true));

    bool at_top = false;
    int up_swipes_at_bottom = 0;
    int last_click_x = -1;
    int last_click_y = -1;
    touch_backend.on_event = [&](const TouchEvent& ev) {
        if (ev.op == "swipe" && ev.y2 > ev.y1) {
            // 向上回顶：前 2 次模拟滑动未响应（达到 rest_repeats=2），第 3 次才滑到真正顶部
            if (!at_top) {
                ++up_swipes_at_bottom;
                if (up_swipes_at_bottom >= 3) at_top = true;
            }
        } else if (ev.op == "click") {
            last_click_x = ev.x1;
            last_click_y = ev.y1;
        }
    };

    FnFrameSource frames([&]() { return at_top ? top_frame.clone() : bottom_frame.clone(); });
    FnOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions&) {
        std::vector<petit::OcrHit> hits;
        if (roi.x == petit::kBagShopRoi720.x && roi.y == petit::kBagShopRoi720.y) return hits;
        if (roi.x >= 800 && roi.y < 100) {
            hits.push_back({"种植及材料", {860, 16, 130, 32}, 0.99});
        } else if (roi.x >= 550 && roi.x < 700 && roi.y >= 180) {
            if (std::abs(last_click_y - 102) < 25 && std::abs(last_click_x - top_row0.centres.at(0).x) < 25) {
                hits.push_back({"小麦", {610, 212, 80, 26}, 0.98});
            } else if (std::abs(last_click_y - 102) < 25 && std::abs(last_click_x - top_row0.centres.at(1).x) < 25) {
                hits.push_back({"番茄", {610, 212, 80, 26}, 0.98});
            } else if (std::abs(last_click_x - top_row1.centres.at(0).x) < 25) {
                hits.push_back({"胡萝卜", {610, 212, 80, 26}, 0.98});
            }
        }
        return hits;
    });

    petit::BackpackSharedIconIndex shared_idx;
    EXPECT_TRUE(shared_idx.load_from_json(R"({
        "items": [
            {"id": 2001, "n": "小麦", "t": "Planting"},
            {"id": 2002, "n": "番茄", "t": "Planting"},
            {"id": 2003, "n": "胡萝卜", "t": "Planting"}
        ],
        "shared_icon_groups": []
    })"));

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;

    petit::BackpackScanConfig cfg{};
    cfg.tabs = {"planting"};
    cfg.rest_repeats = 2;
    cfg.end_repeats = 3;
    cfg.settle_interval_s = 0.0;
    cfg.max_settle_polls = 2;

    const auto res = petit::run_backpack_scan(ctx, cfg, nullptr, &shared_idx);
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(at_top);
    EXPECT_TRUE(up_swipes_at_bottom >= 3);
    EXPECT_EQ(res.tab_results.size(), 1u);
    EXPECT_EQ(res.tab_results[0].items.size(), 3u);
}

// 10. 回归测试 A4-3 / A4-4 / A4-10：未收录 id:0 计入 unknown、同页签重名返回 nullopt、错列 bag_same_place 判 Different。
PETIT_TEST(uncatalogued_id_zero_unknown_duplicate_name_nullopt_and_disjoint_columns) {
    // A4-4：同页签重名多 ID 返回 nullopt；跨页签仅唯一匹配时才返回
    petit::BackpackSharedIconIndex dup_idx;
    EXPECT_TRUE(dup_idx.load_from_json(R"({
        "items": [
            {"id": 4001, "n": "同名木椅", "t": "Furniture"},
            {"id": 4002, "n": "同名木椅", "t": "Furniture"},
            {"id": 4003, "n": "跨页同名", "t": "Furniture"},
            {"id": 4004, "n": "跨页同名", "t": "Other"}
        ],
        "shared_icon_groups": []
    })"));
    EXPECT_FALSE(dup_idx.lookup_card_name("同名木椅", {"Furniture"}).has_value());
    EXPECT_FALSE(dup_idx.lookup_card_name("跨页同名", {}).has_value());
    const auto disambiguated = dup_idx.lookup_card_name("跨页同名", {"Furniture"});
    EXPECT_TRUE(disambiguated.has_value());
    EXPECT_EQ(disambiguated->first, 4003);

    // A4-10：相同行高但列完全不相交返回 Different；双空列表保持 Same
    const auto row_col0 = make_synth_row(102.0, {1, -1, -1, -1});
    const auto row_col2 = make_synth_row(102.0, {-1, -1, 2, -1});
    EXPECT_EQ(petit::bag_same_place({row_col0}, {row_col2}), petit::BagSamePlace::Different);
    EXPECT_EQ(petit::bag_same_place({}, {}), petit::BagSamePlace::Same);

    // A4-3：卡片 OCR 兜底产生 id==0 未收录物品时必须自增 unknown，防止下游误清 carried
    SimClock clock;
    RecordingTouch touch_backend;
    petit::TouchGuard guard(touch_backend, petit::capability_for_backend(petit::BackendMode::Shizuku), &clock);

    const auto row0 = make_synth_row(102.0, {2, 6, -1, -1});
    const petit::Image frame = render_bag_frame({row0});
    int last_clicked_x = -1;
    touch_backend.on_event = [&](const TouchEvent& ev) {
        if (ev.op == "click") last_clicked_x = ev.x1;
    };

    FnFrameSource frames([&]() { return frame.clone(); });
    FnOcrProvider ocr([&](const petit::ImageView&, const petit::Rect& roi, const petit::OcrOptions&) {
        std::vector<petit::OcrHit> hits;
        if (roi.x == petit::kBagShopRoi720.x && roi.y == petit::kBagShopRoi720.y) return hits;
        if (roi.x >= 800 && roi.y < 100) {
            hits.push_back({"种植及材料", {860, 16, 130, 32}, 0.99});
        } else if (roi.x >= 550 && roi.x < 700 && roi.y >= 180) {
            if (std::abs(last_clicked_x - row0.centres.at(0).x) < 25) {
                hits.push_back({"小麦", {610, 212, 80, 26}, 0.98});
            } else if (std::abs(last_clicked_x - row0.centres.at(1).x) < 25) {
                hits.push_back({"未收录新苗", {610, 212, 100, 26}, 0.98});
            }
        }
        return hits;
    });

    petit::BackpackSharedIconIndex shared_idx;
    EXPECT_TRUE(shared_idx.load_from_json(R"({"items":[{"id":2001,"n":"小麦","t":"Planting"}],"shared_icon_groups":[]})"));

    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &guard;
    ctx.ocr = &ocr;
    ctx.clock = &clock;

    petit::BackpackScanConfig cfg{};
    cfg.account_key = "acct_a4_3";
    cfg.tabs = {"planting"};
    cfg.settle_interval_s = 0.0;
    cfg.max_settle_polls = 2;

    const auto res = petit::run_backpack_scan(ctx, cfg, nullptr, &shared_idx);
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.tab_results.size(), 1u);
    const auto& tr = res.tab_results[0];
    EXPECT_EQ(tr.items.size(), 2u);
    EXPECT_EQ(tr.items[0].id, 2001);
    EXPECT_EQ(tr.items[1].id, 0);
    EXPECT_EQ(tr.items[1].name, std::string("未收录新苗"));
    EXPECT_EQ(tr.unknown, 1);

    // 校验 BackpackScan_Tabs（all / 指定页签）与 BackpackScan_AutoOpen 选项解析
    const auto cfg_all = petit::BackpackScanConfig::from_json(R"({"tabs":"all","auto_open_backpack":true})");
    EXPECT_TRUE(cfg_all.tabs.empty());
    EXPECT_TRUE(cfg_all.auto_open_backpack);
    const auto cfg_one = petit::BackpackScanConfig::from_json(R"({"tabs":"creatures","auto_open_backpack":false})");
    EXPECT_EQ(cfg_one.tabs.size(), 1u);
    EXPECT_EQ(cfg_one.tabs[0], std::string("creatures"));
    EXPECT_FALSE(cfg_one.auto_open_backpack);
}

// 9. PR #1939：严格多帧读数一致协议（冲突一律置未知，禁止少数服从多数误判）
PETIT_TEST(pr1939_strict_agreement_rejects_conflicts_and_majority_vote) {
    // 1) ReadingAgreement<T> / agreed_reading
    {
        petit::ReadingAgreement<int> ag(std::optional<int>(10));
        ag.add(std::nullopt);
        ag.add(10);
        EXPECT_FALSE(ag.conflict);
        EXPECT_TRUE(ag.value().has_value() && *ag.value() == 10);

        ag.add(11);
        EXPECT_TRUE(ag.conflict);
        EXPECT_FALSE(ag.value().has_value());

        // 冲突锁存：即便再补 2 个 10 也不得翻盘（禁多数票）
        ag.add(10);
        ag.add(10);
        EXPECT_TRUE(ag.conflict);
        EXPECT_FALSE(ag.value().has_value());

        EXPECT_TRUE(petit::agreed_reading<int>({std::nullopt, 7, 7}).has_value());
        EXPECT_EQ(*petit::agreed_reading<int>({std::nullopt, 7, 7}), 7);
        EXPECT_FALSE(petit::agreed_reading<int>({7, 7, 8}).has_value());
        EXPECT_FALSE(petit::agreed_reading<int>({}).has_value());
    }

    // 2) vote_stack_count 严格一致（2 vs 1 多数票必须置 nullopt）
    {
        const auto ok_same = petit::vote_stack_count(5, {std::nullopt, 5, 5});
        EXPECT_TRUE(ok_same.has_value() && *ok_same == 5);

        const auto conflict_maj = petit::vote_stack_count(5, {5, 5, 7});
        EXPECT_FALSE(conflict_maj.has_value());

        const auto conflict_views_only = petit::vote_stack_count(std::nullopt, {6, 6, 9});
        EXPECT_FALSE(conflict_views_only.has_value());

        const auto ok_one = petit::vote_stack_count(1, {1, 1});
        EXPECT_TRUE(ok_one.has_value() && *ok_one == 1);
    }

    // 3) vote_creature_stars 严格一致（own 与视图、视图间任意 2 vs 1 冲突均置 0）
    {
        EXPECT_EQ(petit::vote_creature_stars(2, {0, 2, 2}), 2);
        EXPECT_EQ(petit::vote_creature_stars(2, {2, 2, 3}), 0);
        EXPECT_EQ(petit::vote_creature_stars(0, {3, 3, 2}), 0);
        EXPECT_EQ(petit::vote_creature_stars(1, {0, 0}), 1);
        EXPECT_EQ(petit::vote_creature_stars(0, {0, 0}), 0);
    }
}

int main() {
    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        try {
            tc.fn();
            ++passed;
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << tc.name << ": " << ex.what() << "\n";
        }
    }
    std::cout << "[test_backpack_scan] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
