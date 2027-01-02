#include "test_framework.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/furniture_dyeing.hpp"
#include "petit/image.hpp"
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
    int x = 0;
    int y = 0;
};

class RecordingTouch final : public petit::ITouchBackend {
public:
    std::vector<TouchEvent> events;
    std::function<void(int, int)> on_click;

    bool touch_down(int, int x, int y, int) override {
        events.push_back({"down", x, y});
        return true;
    }
    bool touch_move(int, int x, int y, int) override {
        events.push_back({"move", x, y});
        return true;
    }
    bool touch_up(int) override {
        events.push_back({"up", 0, 0});
        return true;
    }
    bool click(int x, int y, int, int) override {
        events.push_back({"click", x, y});
        if (on_click) on_click(x, y);
        return true;
    }
    bool swipe(int x1, int y1, int, int, int, int, int) override {
        events.push_back({"swipe", x1, y1});
        return true;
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
    explicit FnOcrProvider(std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn)
        : fn_(std::move(fn)) {}
    std::vector<petit::OcrHit> recognize(const petit::ImageView&, const petit::Rect& roi) override {
        return fn_ ? fn_(roi) : std::vector<petit::OcrHit>{};
    }

private:
    std::function<std::vector<petit::OcrHit>(const petit::Rect&)> fn_;
};

bool rect_overlaps(const petit::Rect& a, const petit::Rect& b) noexcept {
    return !a.empty() && !b.empty() &&
           a.x < b.right() && b.x < a.right() &&
           a.y < b.bottom() && b.y < a.bottom();
}

bool rect_contains(const petit::Rect& r, int x, int y) noexcept {
    return !r.empty() && x >= r.x && x < r.right() && y >= r.y && y < r.bottom();
}

void draw_rect_border(petit::Image& img,
                      const petit::Rect& r,
                      int thickness,
                      std::uint8_t b,
                      std::uint8_t g,
                      std::uint8_t red) {
    if (r.empty() || thickness <= 0) return;
    img.fill_rect_bgr({r.x, r.y, r.w, thickness}, b, g, red);
    img.fill_rect_bgr({r.x, r.bottom() - thickness, r.w, thickness}, b, g, red);
    img.fill_rect_bgr({r.x, r.y, thickness, r.h}, b, g, red);
    img.fill_rect_bgr({r.right() - thickness, r.y, thickness, r.h}, b, g, red);
}

// 8 种高区分度家具染料色块 BGR（故意将 #4 设为亮黄色，验证未选中黄色块不会误判为金色描边）。
constexpr std::array<std::array<std::uint8_t, 3>, petit::kFurnitureDyeColorCount> kSwatchColorsBgr = {{
    {225, 225, 230}, // 0: 乳白
    {75, 80, 210},   // 1: 珊瑚红
    {185, 130, 70},  // 2: 晴空蓝
    {105, 195, 115}, // 3: 嫩叶绿
    {45, 215, 240},  // 4: 明黄（抗误判压力项）
    {210, 115, 175}, // 5: 丁香紫
    {115, 145, 225}, // 6: 暖木棕
    {180, 200, 95},  // 7: 薄荷青
}};

// 绘制合成家具染色界面（支持 1280×720 与 1920×1200 等任意分辨率缩放）。
petit::Image make_dye_palette_frame(int width,
                                    int height,
                                    std::optional<int> selected_idx,
                                    bool with_top_dark_toast = false) {
    petit::Image img(width, height, petit::PixelFormat::BGR24);
    img.fill_bgr(175, 195, 210); // 浅色背景场景

    petit::CoordMapper mapper(width, height);
    const double s = mapper.scale();
    const petit::Rect panel = mapper.map_roi({petit::Anchor::CenterRight, -355.0, -245.0, 310.0, 445.0})
                                  .clamped(width, height);
    img.fill_rect_bgr(panel, 44, 48, 56); // 右侧深色色板面板

    const auto slots = petit::compute_dye_palette_slots(panel);
    const int gold_pad = std::max(3, static_cast<int>(std::lround(4.0 * s)));
    const int gold_thick = std::max(3, static_cast<int>(std::lround(4.0 * s)));

    for (int i = 0; i < petit::kFurnitureDyeColorCount; ++i) {
        const auto& slot = slots[static_cast<std::size_t>(i)];
        const auto& col = kSwatchColorsBgr[static_cast<std::size_t>(i)];
        if (selected_idx.has_value() && *selected_idx == i) {
            const petit::Rect outer{
                slot.box.x - gold_pad,
                slot.box.y - gold_pad,
                slot.box.w + 2 * gold_pad,
                slot.box.h + 2 * gold_pad,
            };
            // 亮金色描边（BGR = 45, 196, 246 -> HSV 暖金色）
            draw_rect_border(img, outer, gold_thick, 45, 196, 246);
        }
        img.fill_rect_bgr(slot.box, col[0], col[1], col[2]);
    }

    // 底部高对比深色「确认」胶囊（带亮字横条）
    const petit::Rect confirm_box = mapper.map_roi({petit::Anchor::BottomRight, -305.0, -100.0, 210.0, 52.0})
                                        .clamped(width, height);
    img.fill_rect_bgr(confirm_box, 42, 46, 52);
    img.fill_rect_bgr({confirm_box.x + confirm_box.w / 4, confirm_box.y + confirm_box.h / 3,
                       confirm_box.w / 2, std::max(4, confirm_box.h / 3)},
                      235, 240, 245);

    if (with_top_dark_toast) {
        const petit::Rect toast = mapper.map_roi({petit::Anchor::TopCenter, -190.0, 46.0, 380.0, 44.0})
                                      .clamped(width, height);
        img.fill_rect_bgr(toast, 36, 40, 46);
        // 模拟气泡内亮白提示文字笔画
        for (int x = toast.x + 24; x < toast.right() - 24; x += 14) {
            img.fill_rect_bgr({x, toast.y + toast.h / 3, 6, std::max(6, toast.h / 3)}, 235, 242, 248);
        }
    }
    return img;
}

// 绘制背包「家具」页签合成帧：plain_first_card=true 时第 1 格为无彩色品质框的普通白/灰家具卡片。
petit::Image make_backpack_furniture_frame(bool plain_first_card,
                                           bool dye_btn_lit,
                                           bool with_second_colored_card = true) {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(145, 165, 180);

    // 右侧背包奶油米白底板（对齐 backpack_scan.hpp kBagPanelBgr = {205, 225, 230}）
    img.fill_rect_bgr({840, 0, 440, 720}, 205, 225, 230);

    // 第 1 行第 1 格家具卡片（中心 919, 102，尺寸 64x64）
    const petit::Rect card0{919 - 32, 102 - 32, 64, 64};
    if (plain_first_card) {
        // 普通无品质框家具卡片：纯中性浅灰边框 + 白/浅灰底 + 灰木小图标（低饱和度，无彩色品质框）
        img.fill_rect_bgr(card0, 238, 240, 242);
        draw_rect_border(img, card0, 3, 168, 172, 176);
        img.fill_rect_bgr({card0.x + 18, card0.y + 18, 28, 28}, 145, 148, 152);
    } else {
        // 紫色品质框家具卡片
        img.fill_rect_bgr(card0, 230, 220, 235);
        draw_rect_border(img, card0, 5, 210, 85, 175);
        img.fill_rect_bgr({card0.x + 18, card0.y + 18, 28, 28}, 140, 120, 180);
    }

    if (with_second_colored_card) {
        // 第 1 行第 2 格：绿色品质框家具卡片（中心 988, 102）
        const petit::Rect card1{988 - 32, 102 - 32, 64, 64};
        img.fill_rect_bgr(card1, 225, 240, 228);
        draw_rect_border(img, card1, 5, 95, 195, 85);
        img.fill_rect_bgr({card1.x + 18, card1.y + 18, 28, 28}, 90, 150, 100);
    }

    // 底部「染色」按钮（位于 (680, 580) 胶囊）
    const petit::Rect dye_btn{610, 556, 140, 48};
    if (dye_btn_lit) {
        // 亮起可点态：深色高对比胶囊 + 亮白字
        img.fill_rect_bgr(dye_btn, 44, 48, 54);
        img.fill_rect_bgr({dye_btn.x + 36, dye_btn.y + 14, 68, 20}, 238, 244, 248);
    } else {
        // 灰态禁用按钮：低饱和低对比中灰
        img.fill_rect_bgr(dye_btn, 165, 167, 169);
        img.fill_rect_bgr({dye_btn.x + 36, dye_btn.y + 14, 68, 20}, 178, 180, 182);
    }
    return img;
}

petit::Image make_confirm_modal_frame() {
    petit::Image img = make_dye_palette_frame(1280, 720, 1, false);
    // 中央米白确认弹窗卡片
    img.fill_rect_bgr({340, 180, 600, 340}, 226, 242, 250);
    img.fill_rect_bgr({340, 180, 600, 52}, 58, 62, 70);
    // 左右「取消」「应用」胶囊
    img.fill_rect_bgr({410, 430, 190, 54}, 62, 66, 72);
    img.fill_rect_bgr({680, 430, 190, 54}, 44, 48, 54);
    return img;
}

petit::Image make_success_page_frame() {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(52, 58, 68);
    img.fill_rect_bgr({530, 598, 220, 54}, 42, 46, 52);
    img.fill_rect_bgr({590, 614, 100, 22}, 240, 244, 248);
    return img;
}

petit::Image make_skip_animation_frame() {
    petit::Image img(1280, 720, petit::PixelFormat::BGR24);
    img.fill_bgr(70, 82, 96);
    img.fill_rect_bgr({1130, 28, 110, 42}, 40, 44, 50);
    return img;
}

petit::FurnitureDyeingConfig make_fast_cfg(int rounds = 3,
                                           std::optional<int> start_color = std::nullopt,
                                           double max_duration_s = 60.0) {
    petit::FurnitureDyeingConfig cfg{};
    cfg.rounds = rounds;
    cfg.start_color_index = start_color;
    cfg.max_duration_s = max_duration_s;
    cfg.poll_interval_s = 0.05;
    cfg.action_settle_s = 0.05;
    cfg.confirm_timeout_s = 2.0;
    cfg.result_timeout_s = 4.0;
    cfg.max_step_retries = 6;
    return cfg;
}

} // namespace

// ============================================================================
// 1. 配置解析测试
// ============================================================================

PETIT_TEST(furniture_dyeing_config_parsing) {
    const auto def = petit::FurnitureDyeingConfig::from_json("");
    EXPECT_TRUE(def.config_valid);
    EXPECT_EQ(def.rounds, 5);
    EXPECT_FALSE(def.start_color_index.has_value());
    EXPECT_NEAR(def.max_duration_s, 900.0, 1e-6);

    const auto empty_obj = petit::FurnitureDyeingConfig::from_json("{}");
    EXPECT_TRUE(empty_obj.config_valid);
    EXPECT_EQ(empty_obj.rounds, 5);

    const auto custom = petit::FurnitureDyeingConfig::from_json(
        R"({"rounds":12,"start_color_index":6,"max_duration_s":180,"unknown_ignored":"ok"})");
    EXPECT_TRUE(custom.config_valid);
    EXPECT_EQ(custom.rounds, 12);
    EXPECT_TRUE(custom.start_color_index.has_value() && *custom.start_color_index == 6);
    EXPECT_NEAR(custom.max_duration_s, 180.0, 1e-6);

    const auto str_ints = petit::FurnitureDyeingConfig::from_json(
        R"({"rounds":"999","start_color_index":"0","max_duration_s":"45.5"})");
    EXPECT_TRUE(str_ints.config_valid);
    EXPECT_EQ(str_ints.rounds, 999);
    EXPECT_TRUE(str_ints.start_color_index.has_value() && *str_ints.start_color_index == 0);
    EXPECT_NEAR(str_ints.max_duration_s, 45.5, 1e-6);

    // 非法边界必须显式报错（零静默放行）
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json(R"({"rounds":0})").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json(R"({"rounds":-3})").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json(R"({"rounds":1000})").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json(R"({"rounds":3.5})").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json(R"({"start_color_index":-1})").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json(R"({"start_color_index":8})").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json(R"({"max_duration_s":0})").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json("{bad json").config_valid);
    EXPECT_FALSE(petit::FurnitureDyeingConfig::from_json("[1,2,3]").config_valid);
}

// ============================================================================
// 2. 8 色板纯几何定位与金色描边当前色识别（含 720p、16:10 与抗黄色块误判）
// ============================================================================

PETIT_TEST(furniture_dyeing_palette_geometry_and_gold_border) {
    petit::CoordMapper mapper720(1280, 720);
    const std::vector<petit::OcrHit> confirm_hits = {
        {"确认", {1030, 632, 96, 30}, 0.98},
    };

    // 遍历 0..7 每个色块作为金色描边选中态，验证全部精准识别且不被明黄色 #4 误判。
    for (int sel = 0; sel < petit::kFurnitureDyeColorCount; ++sel) {
        const petit::Image frame = make_dye_palette_frame(1280, 720, sel);
        const auto det = petit::detect_dye_palette(frame.view(), mapper720, &confirm_hits);
        EXPECT_TRUE(det.valid);
        EXPECT_TRUE(det.selected_index.has_value());
        EXPECT_EQ(*det.selected_index, sel);
        EXPECT_TRUE(det.slots[static_cast<std::size_t>(sel)].selected);
        EXPECT_TRUE(det.confirm_button.has_value());
        EXPECT_TRUE(det.confirm_enabled);
        for (int j = 0; j < petit::kFurnitureDyeColorCount; ++j) {
            EXPECT_EQ(det.slots[static_cast<std::size_t>(j)].selected, (j == sel));
        }
    }

    // 16:10 (1920×1200) 缩放画幅验证
    petit::CoordMapper mapper1200(1920, 1200);
    const petit::Image frame1200 = make_dye_palette_frame(1920, 1200, 5);
    const auto det1200 = petit::detect_dye_palette(frame1200.view(), mapper1200, nullptr);
    EXPECT_TRUE(det1200.valid);
    EXPECT_TRUE(det1200.selected_index.has_value());
    EXPECT_EQ(*det1200.selected_index, 5);
    EXPECT_TRUE(det1200.confirm_button.has_value());

    // 纯黑屏与纯白屏不得误检为有效色板
    petit::Image black(1280, 720, petit::PixelFormat::BGR24, 0);
    EXPECT_FALSE(petit::detect_dye_palette(black.view(), mapper720).valid);
    petit::Image white(1280, 720, petit::PixelFormat::BGR24, 245);
    EXPECT_FALSE(petit::detect_dye_palette(white.view(), mapper720).valid);
}

// ============================================================================
// 3. 循环 0..7 换色逻辑与完整端到端 10 轮循环测试
// ============================================================================

PETIT_TEST(furniture_dyeing_color_cycle_0_to_7) {
    // 无 start_color_index：严格避开当前选中色并按 0..7 绕回
    int cur = 0;
    std::optional<int> last;
    const std::array<int, 9> expected = {1, 2, 3, 4, 5, 6, 7, 0, 1};
    for (int step = 0; step < 9; ++step) {
        const int next = petit::pick_next_dye_color_index(cur, last, std::nullopt, step == 0);
        EXPECT_EQ(next, expected[static_cast<std::size_t>(step)]);
        EXPECT_TRUE(next != cur);
        last = next;
        cur = next;
    }

    // 配置 start_color_index 与当前色不同 -> 首轮直达；与当前色相同 -> 自动顺延避开当前色
    EXPECT_EQ(petit::pick_next_dye_color_index(2, std::nullopt, 5, true), 5);
    EXPECT_EQ(petit::pick_next_dye_color_index(5, std::nullopt, 5, true), 6);
    EXPECT_EQ(petit::pick_next_dye_color_index(7, std::nullopt, 7, true), 0);
}

// ============================================================================
// 4. 无彩色品质框普通家具卡片识别与「染色」按钮亮起/灰态门控
// ============================================================================

PETIT_TEST(furniture_dyeing_plain_card_without_quality_border) {
    petit::CoordMapper mapper(1280, 720);

    // 1) 普通白/灰无彩色品质框家具卡片（PR #1918 上游审阅阻塞项 #1）
    const petit::Image plain_bag = make_backpack_furniture_frame(/*plain_first_card=*/true,
                                                                 /*dye_btn_lit=*/true,
                                                                 /*with_second_colored_card=*/true);
    const auto cards = petit::detect_backpack_furniture_cards(plain_bag.view(), mapper);
    EXPECT_EQ(cards.size(), 2u);
    EXPECT_EQ(cards[0].row, 0);
    EXPECT_EQ(cards[0].col, 0);
    EXPECT_FALSE(cards[0].has_colored_quality_border); // 第 1 格无彩色品质框
    EXPECT_TRUE(std::abs(cards[0].center.x - 919) <= 8);
    EXPECT_TRUE(std::abs(cards[0].center.y - 102) <= 8);
    EXPECT_TRUE(cards[1].has_colored_quality_border); // 第 2 格绿色品质框

    // 2) 「染色」按钮亮起 vs 灰态禁用区分
    const std::vector<petit::OcrHit> dye_hits = {{"染色", {646, 566, 68, 28}, 0.97}};
    const auto lit = petit::detect_backpack_dye_button(plain_bag.view(), mapper, dye_hits);
    EXPECT_TRUE(lit.has_value());
    EXPECT_TRUE(lit->second);

    const petit::Image dim_bag = make_backpack_furniture_frame(/*plain_first_card=*/true,
                                                               /*dye_btn_lit=*/false,
                                                               /*with_second_colored_card=*/false);
    const auto dim = petit::detect_backpack_dye_button(dim_bag.view(), mapper, dye_hits);
    EXPECT_TRUE(dim.has_value());
    EXPECT_FALSE(dim->second);
}

// ============================================================================
// 5. 端到端：从背包普通无品质框家具卡片启动 → 10 轮循环换色（含跳过与收下）
// ============================================================================

PETIT_TEST(furniture_dyeing_e2e_from_backpack_plain_card_10_rounds) {
    enum class SimScreen {
        BackpackUnselected,
        BackpackSelectedLit,
        DyePalette,
        ConfirmModal,
        SkipAnimation,
        SuccessPage,
    };

    petit::CoordMapper mapper(1280, 720);
    const petit::Rect panel = mapper.map_roi({petit::Anchor::CenterRight, -355.0, -245.0, 310.0, 445.0});
    const auto slots = petit::compute_dye_palette_slots(panel);
    const petit::Rect confirm_box{1015, 625, 130, 44};
    const petit::Rect apply_box{720, 440, 110, 34};
    const petit::Rect skip_box{1150, 34, 70, 30};
    const petit::Rect accept_box{590, 610, 100, 32};
    const petit::Rect dye_btn_box{640, 566, 80, 28};
    const petit::Rect card0_box{919 - 32, 102 - 32, 64, 64};

    SimScreen screen = SimScreen::BackpackUnselected;
    int current_color = 0;
    int pending_color = 0;
    std::vector<int> clicked_colors;
    int skip_clicks = 0;

    RecordingTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (screen == SimScreen::BackpackUnselected && rect_contains(card0_box, x, y)) {
            screen = SimScreen::BackpackSelectedLit;
            return;
        }
        if (screen == SimScreen::BackpackSelectedLit && rect_contains(dye_btn_box, x, y)) {
            screen = SimScreen::DyePalette;
            return;
        }
        if (screen == SimScreen::DyePalette) {
            for (int i = 0; i < petit::kFurnitureDyeColorCount; ++i) {
                if (rect_contains(slots[static_cast<std::size_t>(i)].box, x, y)) {
                    pending_color = i;
                    clicked_colors.push_back(i);
                    return;
                }
            }
            if (rect_contains(confirm_box, x, y)) {
                screen = SimScreen::ConfirmModal;
                return;
            }
        }
        if (screen == SimScreen::ConfirmModal && rect_contains(apply_box, x, y)) {
            current_color = pending_color;
            screen = SimScreen::SkipAnimation;
            return;
        }
        if (screen == SimScreen::SkipAnimation && rect_contains(skip_box, x, y)) {
            ++skip_clicks;
            screen = SimScreen::SuccessPage;
            return;
        }
        if (screen == SimScreen::SuccessPage && rect_contains(accept_box, x, y)) {
            // 每轮成功收下后返回背包家具页，验证重新选第 1 格家具继续下一轮
            screen = SimScreen::BackpackUnselected;
            return;
        }
    };

    FnFrameSource frames([&]() -> petit::Image {
        switch (screen) {
        case SimScreen::BackpackUnselected:
            return make_backpack_furniture_frame(true, false, true);
        case SimScreen::BackpackSelectedLit:
            return make_backpack_furniture_frame(true, true, true);
        case SimScreen::DyePalette:
            return make_dye_palette_frame(1280, 720, current_color, false);
        case SimScreen::ConfirmModal:
            return make_confirm_modal_frame();
        case SimScreen::SkipAnimation:
            return make_skip_animation_frame();
        case SimScreen::SuccessPage:
            return make_success_page_frame();
        }
        return make_dye_palette_frame(1280, 720, current_color, false);
    });

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add_if = [&](const char* txt, const petit::Rect& box) {
            if (rect_overlaps(roi, box)) out.push_back({txt, box, 0.97});
        };
        if (screen == SimScreen::BackpackUnselected) {
            add_if("家具", {880, 22, 80, 32});
        } else if (screen == SimScreen::BackpackSelectedLit) {
            add_if("家具", {880, 22, 80, 32});
            add_if("染色", dye_btn_box);
        } else if (screen == SimScreen::DyePalette) {
            add_if("确认", confirm_box);
        } else if (screen == SimScreen::ConfirmModal) {
            // 合法确认弹窗包含「消耗 1 个色彩罐头」绝不可被误杀！
            add_if("是否消耗 1 个色彩罐头应用本次染色？", {420, 260, 440, 36});
            add_if("取消", {460, 440, 90, 34});
            add_if("应用", apply_box);
        } else if (screen == SimScreen::SkipAnimation) {
            add_if("跳过", skip_box);
        } else if (screen == SimScreen::SuccessPage) {
            add_if("染色完成", {560, 120, 160, 36});
            add_if("收下", accept_box);
        }
        return out;
    });

    SimClock clock;
    petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    const auto cfg = make_fast_cfg(/*rounds=*/10, /*start_color=*/std::nullopt, 120.0);
    const auto res = petit::run_furniture_dyeing_detailed(ctx, cfg);

    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.completed_rounds, 10);
    EXPECT_EQ(res.stop_reason, std::string("completed"));
    EXPECT_EQ(skip_clicks, 10);
    EXPECT_EQ(clicked_colors.size(), 10u);
    const std::array<int, 10> expected_seq = {1, 2, 3, 4, 5, 6, 7, 0, 1, 2};
    for (std::size_t i = 0; i < expected_seq.size(); ++i) {
        EXPECT_EQ(clicked_colors[i], expected_seq[i]);
    }
}

// ============================================================================
// 6. 色彩罐头不足顶部气泡即时安全停机（零重复点击确认）
// ============================================================================

PETIT_TEST(furniture_dyeing_insufficient_cans_toast_safe_stop) {
    enum class SimScreen { DyePalette, ConfirmModal, SuccessPage, ToastShortage };

    petit::CoordMapper mapper(1280, 720);
    const petit::Rect panel = mapper.map_roi({petit::Anchor::CenterRight, -355.0, -245.0, 310.0, 445.0});
    const auto slots = petit::compute_dye_palette_slots(panel);
    const petit::Rect confirm_box{1015, 625, 130, 44};
    const petit::Rect apply_box{720, 440, 110, 34};
    const petit::Rect accept_box{590, 610, 100, 32};

    SimScreen screen = SimScreen::DyePalette;
    int current_color = 2;
    int pending_color = 2;
    int completed_sim = 0;
    int confirm_clicks = 0;

    RecordingTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (screen == SimScreen::DyePalette) {
            for (int i = 0; i < petit::kFurnitureDyeColorCount; ++i) {
                if (rect_contains(slots[static_cast<std::size_t>(i)].box, x, y)) {
                    pending_color = i;
                    return;
                }
            }
            if (rect_contains(confirm_box, x, y)) {
                ++confirm_clicks;
                // 前 2 轮正常弹确认，第 3 轮点确认后触发顶部「当前色彩罐头数量不足」气泡
                screen = (completed_sim < 2) ? SimScreen::ConfirmModal : SimScreen::ToastShortage;
                return;
            }
        } else if (screen == SimScreen::ConfirmModal && rect_contains(apply_box, x, y)) {
            current_color = pending_color;
            screen = SimScreen::SuccessPage;
            return;
        } else if (screen == SimScreen::SuccessPage && rect_contains(accept_box, x, y)) {
            ++completed_sim;
            screen = SimScreen::DyePalette;
            return;
        }
    };

    FnFrameSource frames([&]() -> petit::Image {
        if (screen == SimScreen::ConfirmModal) return make_confirm_modal_frame();
        if (screen == SimScreen::SuccessPage) return make_success_page_frame();
        return make_dye_palette_frame(1280, 720, current_color, screen == SimScreen::ToastShortage);
    });

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add_if = [&](const char* txt, const petit::Rect& box) {
            if (rect_overlaps(roi, box)) out.push_back({txt, box, 0.96});
        };
        if (screen == SimScreen::DyePalette) {
            add_if("确认", confirm_box);
        } else if (screen == SimScreen::ConfirmModal) {
            add_if("是否确认应用家具染色？", {460, 260, 360, 34});
            add_if("取消", {460, 440, 90, 34});
            add_if("应用", apply_box);
        } else if (screen == SimScreen::SuccessPage) {
            add_if("收下", accept_box);
        } else if (screen == SimScreen::ToastShortage) {
            add_if("当前色彩罐头数量不足", {470, 52, 340, 32});
            add_if("确认", confirm_box);
        }
        return out;
    });

    SimClock clock;
    petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    const auto res = petit::run_furniture_dyeing_detailed(ctx, make_fast_cfg(/*rounds=*/10));
    EXPECT_TRUE(res.ok);
    EXPECT_TRUE(res.insufficient_cans);
    EXPECT_EQ(res.completed_rounds, 2);
    EXPECT_EQ(res.stop_reason, std::string("insufficient_dye_cans"));
    // 第 3 轮仅点过 1 次「确认」出现气泡后即刻停机，绝不反复点确认！
    EXPECT_EQ(confirm_clicks, 3);
}

// ============================================================================
// 7. 付费 / 商城 / 星钻 / 格连商店弹窗零点击硬阻断
// ============================================================================

PETIT_TEST(furniture_dyeing_payment_and_shop_modal_hard_block) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal_img = make_confirm_modal_frame();

    // 单元测试纯安全门：所有高风险词必拦，合法色彩罐头消耗不误杀
    EXPECT_FALSE(petit::check_dyeing_texts_safety({"奇物商城", "购买色彩罐头"}).safe);
    EXPECT_FALSE(petit::check_dyeing_texts_safety({"消耗 100 星钻补充"}).safe);
    EXPECT_FALSE(petit::check_dyeing_texts_safety({"充值 ¥68 解锁礼包"}).safe);
    EXPECT_FALSE(petit::check_dyeing_texts_safety({"格连商店"}).safe);
    EXPECT_TRUE(petit::check_dyeing_texts_safety({"是否消耗 1 个色彩罐头应用本次染色？", "取消", "应用"}).safe);

    // 端到端验证：开局即命中星钻购买弹窗 -> 零点击硬阻断且返回 false
    RecordingTouch touch_backend;
    FnFrameSource frames([&]() { return modal_img.clone(); });
    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        const petit::Rect txt_box{420, 260, 440, 36};
        const petit::Rect buy_box{720, 440, 120, 34};
        std::vector<petit::OcrHit> out;
        if (rect_overlaps(roi, txt_box)) out.push_back({"色彩罐头不足，是否消耗星钻前往商城购买？", txt_box, 0.98});
        if (rect_overlaps(roi, buy_box)) out.push_back({"确认", buy_box, 0.98});
        return out;
    });

    SimClock clock;
    petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
    std::vector<std::string> logs;
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;
    ctx.log = [&](std::string_view line) { logs.emplace_back(line); };

    const bool ok_entry = petit::run_furniture_dyeing(ctx, R"({"rounds":3,"poll_interval_s":0.05})");
    EXPECT_FALSE(ok_entry);
    EXPECT_TRUE(touch_backend.events.empty()); // 严格零点击！

    bool saw_risk = false;
    for (const auto& l : logs) {
        if (l.find("furniture_dyeing_payment_or_shop_blocked") != std::string::npos) saw_risk = true;
    }
    EXPECT_TRUE(saw_risk);
}

// ============================================================================
// 8. 双帧确认弹窗核验（单帧闪现或坐标跳变拒绝点击，双帧稳定才点击应用）
// ============================================================================

PETIT_TEST(furniture_dyeing_two_frame_confirm_verification) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image modal_img = make_confirm_modal_frame();
    const petit::Image palette_img = make_dye_palette_frame(1280, 720, 0);
    const petit::Image success_img = make_success_page_frame();

    // 纯函数一致性验证
    petit::DyeConfirmModalDetection f1{true, false, {}, {775, 457}, {280, 150, 720, 420}};
    petit::DyeConfirmModalDetection f2_same{true, false, {}, {780, 460}, {280, 150, 720, 420}};
    petit::DyeConfirmModalDetection f2_jump{true, false, {}, {600, 457}, {280, 150, 720, 420}};
    EXPECT_TRUE(petit::are_confirm_modals_consistent(f1, f2_same, 24.0));
    EXPECT_FALSE(petit::are_confirm_modals_consistent(f1, f2_jump, 24.0));

    // 端到端验证：点确认后，第 1 帧弹窗闪现、第 2 帧消失、第 3 帧坐标跳变、第 4 & 5 帧稳定 -> 仅在第 5 帧后点击应用！
    const petit::Rect confirm_box{1015, 625, 130, 44};
    const petit::Rect apply_stable{720, 440, 110, 34};
    const petit::Rect apply_shifted{520, 440, 110, 34};
    const petit::Rect accept_box{590, 610, 100, 32};

    int stage = 0; // 0=palette, 1=wait_confirm_seq, 2=success, 3=done_back_palette
    int confirm_poll_idx = 0;
    int apply_clicks = 0;

    RecordingTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (stage == 0 && rect_contains(confirm_box, x, y)) {
            stage = 1;
            return;
        }
        if (stage == 1 && rect_contains(apply_stable, x, y)) {
            ++apply_clicks;
            // 必须至少等到第 5 帧（poll_idx >= 5）双帧稳定后才允许点应用！
            EXPECT_TRUE(confirm_poll_idx >= 5);
            stage = 2;
            return;
        }
        if (stage == 2 && rect_contains(accept_box, x, y)) {
            stage = 3;
            return;
        }
    };

    FnFrameSource frames([&]() -> petit::Image {
        if (stage == 0 || stage == 3) return palette_img.clone();
        if (stage == 2) return success_img.clone();
        ++confirm_poll_idx;
        if (confirm_poll_idx == 2) return palette_img.clone(); // 第 2 帧弹窗闪断消失
        return modal_img.clone();
    });

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add_if = [&](const char* txt, const petit::Rect& box) {
            if (rect_overlaps(roi, box)) out.push_back({txt, box, 0.97});
        };
        if (stage == 0 || stage == 3) {
            add_if("确认", confirm_box);
        } else if (stage == 1) {
            if (confirm_poll_idx == 1) {
                add_if("确认染色", {480, 260, 200, 32});
                add_if("应用", apply_stable);
            } else if (confirm_poll_idx == 2) {
                add_if("确认", confirm_box); // 弹窗消失，清空首帧
            } else if (confirm_poll_idx == 3) {
                add_if("确认染色", {480, 260, 200, 32});
                add_if("应用", apply_shifted); // 跳变位置
            } else {
                // 第 4 & 5 帧连续稳定在 apply_stable
                add_if("确认染色", {480, 260, 200, 32});
                add_if("取消", {460, 440, 90, 34});
                add_if("应用", apply_stable);
            }
        } else if (stage == 2) {
            add_if("收下", accept_box);
        }
        return out;
    });

    SimClock clock;
    petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    const auto res = petit::run_furniture_dyeing_detailed(ctx, make_fast_cfg(/*rounds=*/1));
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.completed_rounds, 1);
    EXPECT_EQ(apply_clicks, 1);
    EXPECT_TRUE(confirm_poll_idx >= 5);
}

// ============================================================================
// 9. 停止标志中断与 max_duration_s 硬时间上限停机
// ============================================================================

PETIT_TEST(furniture_dyeing_stop_flag_and_duration_limit) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image palette_img = make_dye_palette_frame(1280, 720, 0);
    const petit::Rect confirm_box{1015, 625, 130, 44};

    // A) 停止标志在点击色块后置位 -> 立即中断，不发出后续「确认」点击
    {
        std::atomic<bool> stop_flag{false};
        RecordingTouch touch_backend;
        touch_backend.on_click = [&](int, int) { stop_flag.store(true); };
        FnFrameSource frames([&]() { return palette_img.clone(); });
        FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            if (rect_overlaps(roi, confirm_box)) {
                out.push_back(petit::OcrHit{"确认", confirm_box, 0.98});
            }
            return out;
        });

        SimClock clock;
        petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;
        ctx.is_stopping = [&]() { return stop_flag.load(); };

        const auto res = petit::run_furniture_dyeing_detailed(ctx, make_fast_cfg(/*rounds=*/5));
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.stopped);
        EXPECT_EQ(res.stop_reason, std::string("stopped"));
        EXPECT_EQ(touch_backend.events.size(), 1u); // 点完色块即被停止标志拦截，不再点确认
    }

    // B) 达到 max_duration_s 硬上限 -> 安全停机防死循环
    {
        RecordingTouch touch_backend;
        FnFrameSource frames([&]() {
            petit::Image blank(1280, 720, petit::PixelFormat::BGR24, 140);
            return blank;
        });
        FnOcrProvider ocr([](const petit::Rect&) { return std::vector<petit::OcrHit>{}; });
        SimClock clock;
        petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        auto cfg = make_fast_cfg(/*rounds=*/5, std::nullopt, /*max_duration_s=*/0.30);
        cfg.poll_interval_s = 0.15;
        cfg.max_step_retries = 50;
        const auto res = petit::run_furniture_dyeing_detailed(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("max_duration_reached"));
        EXPECT_TRUE(touch_backend.events.empty());
    }
}

// ============================================================================
// 10. 确认弹窗第 2 帧突现付费词零点击阻断 + 灰态「染色」按钮拒绝盲点
// ============================================================================

PETIT_TEST(furniture_dyeing_second_frame_payment_hijack_and_dim_button) {
    petit::CoordMapper mapper(1280, 720);

    // A) 双帧核验防劫持：第 1 帧为正常确认弹窗，第 2 帧突变为星钻购买弹窗 -> 零点击应用并硬阻断！
    {
        const petit::Image palette_img = make_dye_palette_frame(1280, 720, 0);
        const petit::Image modal_img = make_confirm_modal_frame();
        const petit::Rect confirm_box{1015, 625, 130, 44};
        const petit::Rect apply_box{720, 440, 110, 34};

        int stage = 0; // 0=palette, 1=modal
        int modal_poll = 0;
        int apply_clicks = 0;

        RecordingTouch touch_backend;
        touch_backend.on_click = [&](int x, int y) {
            if (stage == 0 && rect_contains(confirm_box, x, y)) {
                stage = 1;
                return;
            }
            if (stage == 1 && rect_contains(apply_box, x, y)) {
                ++apply_clicks;
            }
        };

        FnFrameSource frames([&]() -> petit::Image {
            if (stage == 0) return palette_img.clone();
            ++modal_poll;
            return modal_img.clone();
        });

        FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            auto add_if = [&](const char* txt, const petit::Rect& box) {
                if (rect_overlaps(roi, box)) out.push_back({txt, box, 0.97});
            };
            if (stage == 0) {
                add_if("确认", confirm_box);
            } else if (modal_poll == 1) {
                add_if("是否确认应用家具染色？", {460, 260, 360, 34});
                add_if("取消", {460, 440, 90, 34});
                add_if("应用", apply_box);
            } else {
                add_if("是否消耗 50 星钻前往奇物商城购买？", {420, 260, 440, 34});
                add_if("应用", apply_box);
            }
            return out;
        });

        SimClock clock;
        petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        const auto res = petit::run_furniture_dyeing_detailed(ctx, make_fast_cfg(/*rounds=*/2));
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.safety_blocked);
        EXPECT_EQ(res.stop_reason, std::string("payment_or_shop_modal_blocked"));
        EXPECT_EQ(apply_clicks, 0);
        EXPECT_TRUE(modal_poll >= 2);
    }

    // B) 背包内「染色」按钮灰态禁用时绝不盲点「染色」按钮，安全报错停机
    {
        const petit::Image dim_bag = make_backpack_furniture_frame(true, false, false);
        const petit::Rect dye_btn_box{640, 566, 80, 28};
        int dye_clicks = 0;

        RecordingTouch touch_backend;
        touch_backend.on_click = [&](int x, int y) {
            if (rect_contains(dye_btn_box, x, y)) ++dye_clicks;
        };

        FnFrameSource frames([&]() { return dim_bag.clone(); });
        FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            if (rect_overlaps(roi, {880, 22, 80, 32})) out.push_back({"家具", {880, 22, 80, 32}, 0.98});
            if (rect_overlaps(roi, dye_btn_box)) out.push_back({"染色", dye_btn_box, 0.97});
            return out;
        });

        SimClock clock;
        petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        auto cfg = make_fast_cfg(/*rounds=*/1);
        cfg.max_step_retries = 2;
        const auto res = petit::run_furniture_dyeing_detailed(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_EQ(res.stop_reason, std::string("furniture_not_found_or_locked"));
        EXPECT_EQ(dye_clicks, 0);
    }
}

// ============================================================================
// 11. 右下确认区风险词零点击硬阻断 & WaitConfirmModal 底部风险词即时阻断
// ============================================================================

PETIT_TEST(furniture_dyeing_confirm_roi_and_wait_modal_bottom_safety_hard_block) {
    petit::CoordMapper mapper(1280, 720);
    const petit::Image palette_img = make_dye_palette_frame(1280, 720, 0);
    const petit::Image blank_img(1280, 720, petit::PixelFormat::BGR24, 140);
    const petit::Rect confirm_box{1015, 625, 130, 44};
    const petit::Rect bottom_box{560, 610, 180, 36};

    // A) 右下确认区出现「前往商城购买」风险词 -> 零点击色块/确认，立即 PaymentOrShopModalBlocked
    {
        RecordingTouch touch_backend;
        FnFrameSource frames([&]() { return palette_img.clone(); });
        FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            if (rect_overlaps(roi, confirm_box)) {
                out.push_back(petit::OcrHit{"前往商城购买", confirm_box, 0.98});
            }
            return out;
        });

        SimClock clock;
        petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        const auto res = petit::run_furniture_dyeing_detailed(ctx, make_fast_cfg(/*rounds=*/2));
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.safety_blocked);
        EXPECT_EQ(res.stop_reason, std::string("payment_or_shop_modal_blocked"));
        EXPECT_TRUE(touch_backend.events.empty());
    }

    // B) WaitConfirmModal 阶段中心无弹窗但底部区域命中付费风险词 -> 首帧即时阻断，不死等 StateTimeout
    {
        int stage = 0; // 0=palette, 1=wait_confirm_modal
        int wait_polls = 0;
        RecordingTouch touch_backend;
        touch_backend.on_click = [&](int x, int y) {
            if (stage == 0 && rect_contains(confirm_box, x, y)) {
                stage = 1;
            }
        };

        FnFrameSource frames([&]() -> petit::Image {
            if (stage == 0) return palette_img.clone();
            ++wait_polls;
            return blank_img.clone();
        });
        FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
            std::vector<petit::OcrHit> out;
            if (stage == 0) {
                if (rect_overlaps(roi, confirm_box)) out.push_back({"确认", confirm_box, 0.98});
            } else {
                // 底部 kSuccessAcceptRoi 出现风险词，中心 kConfirmModalRoi 为空
                if (rect_overlaps(roi, bottom_box)) out.push_back({"前往商城充值", bottom_box, 0.98});
            }
            return out;
        });

        SimClock clock;
        petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
        petit::TaskContext ctx{};
        ctx.frames = &frames;
        ctx.touch = &touch_guard;
        ctx.clock = &clock;
        ctx.ocr = &ocr;
        ctx.mapper = &mapper;

        auto cfg = make_fast_cfg(/*rounds=*/2);
        cfg.confirm_timeout_s = 10.0;
        cfg.max_step_retries = 20;
        const auto res = petit::run_furniture_dyeing_detailed(ctx, cfg);
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.safety_blocked);
        EXPECT_EQ(res.stop_reason, std::string("payment_or_shop_modal_blocked"));
        EXPECT_EQ(wait_polls, 1); // 首帧即刻硬阻断，不死等超时
    }
}

// ============================================================================
// 10. PR #1918 增强：<8 色有效色块跳过空槽 + selected_ring 锁定家具 (row,col) + 面板滑入静止 abs(dx)<=2
// ============================================================================

PETIT_TEST(furniture_dyeing_pr1918_present_blocks_locked_cell_and_panel_settle) {
    petit::CoordMapper mapper(1280, 720);

    // 1) <8 色家具：仅绘制 0, 1, 2 三个有效色块，3..7 留空（面板底色）
    auto make_partial_palette_frame = [&](int present_count, int selected_idx, int panel_x_offset) {
        petit::Image img(1280, 720, petit::PixelFormat::BGR24);
        img.fill_bgr(175, 195, 210);
        petit::Rect panel = mapper.map_roi({petit::Anchor::CenterRight, -355.0 + panel_x_offset, -245.0, 310.0, 445.0})
                                .clamped(1280, 720);
        img.fill_rect_bgr(panel, 44, 48, 56);
        const auto slots = petit::compute_dye_palette_slots(panel);
        for (int i = 0; i < present_count; ++i) {
            const auto& slot = slots[static_cast<std::size_t>(i)];
            const auto& col = kSwatchColorsBgr[static_cast<std::size_t>(i)];
            if (i == selected_idx) {
                const petit::Rect outer{slot.box.x - 4, slot.box.y - 4, slot.box.w + 8, slot.box.h + 8};
                draw_rect_border(img, outer, 4, 45, 196, 246);
            }
            img.fill_rect_bgr(slot.box, col[0], col[1], col[2]);
        }
        const petit::Rect confirm_box = mapper.map_roi({petit::Anchor::BottomRight, -305.0, -100.0, 210.0, 52.0})
                                            .clamped(1280, 720);
        img.fill_rect_bgr(confirm_box, 42, 46, 52);
        img.fill_rect_bgr({confirm_box.x + confirm_box.w / 4, confirm_box.y + confirm_box.h / 3,
                           confirm_box.w / 2, std::max(4, confirm_box.h / 3)},
                          235, 240, 245);
        return img;
    };

    const std::vector<petit::OcrHit> confirm_hits = {{"确认", {1030, 632, 96, 30}, 0.98}};
    const petit::Image three_color = make_partial_palette_frame(3, 1, 0);
    const auto det3 = petit::detect_dye_palette(three_color.view(), mapper, &confirm_hits);
    EXPECT_TRUE(det3.valid);
    EXPECT_EQ(det3.present_blocks.size(), 3u);
    EXPECT_EQ(det3.present_blocks[0], 0);
    EXPECT_EQ(det3.present_blocks[1], 1);
    EXPECT_EQ(det3.present_blocks[2], 2);
    for (int i = 0; i < 8; ++i) {
        EXPECT_EQ(det3.slots[static_cast<std::size_t>(i)].present, (i < 3));
    }
    EXPECT_TRUE(det3.selected_index.has_value() && *det3.selected_index == 1);
    // 按 present_blocks 轮换：1 -> 2 -> 0 -> 1，绝不点击空槽 3..7
    EXPECT_EQ(petit::pick_next_dye_color_index(1, std::nullopt, std::nullopt, true, det3.present_blocks), 2);
    EXPECT_EQ(petit::pick_next_dye_color_index(2, 2, std::nullopt, false, det3.present_blocks), 0);
    EXPECT_EQ(petit::pick_next_dye_color_index(0, 0, std::nullopt, false, det3.present_blocks), 1);

    // 2) 面板滑入静止判定：abs(dx) <= 2 才放行
    EXPECT_FALSE(petit::is_dye_palette_panel_settled(std::nullopt, 925));
    EXPECT_FALSE(petit::is_dye_palette_panel_settled(1040, 980));
    EXPECT_FALSE(petit::is_dye_palette_panel_settled(980, 925));
    EXPECT_TRUE(petit::is_dye_palette_panel_settled(925, 927));
    EXPECT_TRUE(petit::is_dye_palette_panel_settled(925, 923));
    EXPECT_TRUE(petit::is_dye_palette_panel_settled(925, 925));

    // 3) 端到端：第 0 轮背包选中第 2 格 (0, 1)（selected_ring）+ 3 色面板先滑入再静止 ->
    //    滑入期间零点击，色块仅在 {0,1,2} 内轮换，且第 2 轮返回背包后严格点回 (0, 1) 而非 cards.front() (0, 0)！
    enum class SimScreen { Backpack, DyePalette, ConfirmModal, SuccessPage };
    const petit::Rect panel_settled = mapper.map_roi({petit::Anchor::CenterRight, -355.0, -245.0, 310.0, 445.0});
    const auto slots = petit::compute_dye_palette_slots(panel_settled);
    const petit::Rect confirm_box{1015, 625, 130, 44};
    const petit::Rect apply_box{720, 440, 110, 34};
    const petit::Rect accept_box{590, 610, 100, 32};
    const petit::Rect dye_btn_box{640, 566, 80, 28};
    const petit::Rect card0_box{919 - 32, 102 - 32, 64, 64};
    const petit::Rect card1_box{988 - 32, 102 - 32, 64, 64};

    auto make_bag_with_ring = [&](std::optional<int> ring_col, bool dye_lit) {
        petit::Image img = make_backpack_furniture_frame(true, dye_lit, true);
        if (ring_col.has_value()) {
            const int cx = (*ring_col == 0) ? 919 : 988;
            const petit::Rect box{cx - 32, 102 - 32, 64, 64};
            // 背包选中暖白/金色亮环（对齐 kBagRingBgr = {226, 254, 254}）
            draw_rect_border(img, box, 2, 226, 254, 254);
        }
        return img;
    };

    SimScreen screen = SimScreen::Backpack;
    std::optional<int> bag_ring_col = 1; // 初始即选中第 2 格 (0, 1)
    bool bag_dye_lit = true;
    int palette_frame_in_round = 0;
    int current_color = 1;
    int pending_color = 1;
    int clicks_during_slide = 0;
    int card0_clicks = 0;
    int card1_clicks = 0;
    std::vector<int> clicked_colors;

    RecordingTouch touch_backend;
    touch_backend.on_click = [&](int x, int y) {
        if (screen == SimScreen::Backpack) {
            if (rect_contains(card0_box, x, y)) {
                ++card0_clicks;
                bag_ring_col = 0;
                bag_dye_lit = true;
                return;
            }
            if (rect_contains(card1_box, x, y)) {
                ++card1_clicks;
                bag_ring_col = 1;
                bag_dye_lit = true;
                return;
            }
            if (bag_dye_lit && rect_contains(dye_btn_box, x, y)) {
                screen = SimScreen::DyePalette;
                palette_frame_in_round = 0;
                return;
            }
        } else if (screen == SimScreen::DyePalette) {
            // 前 2 帧面板仍在滑入（offset=80, 35），绝不允许提前点击
            if (palette_frame_in_round <= 2) {
                ++clicks_during_slide;
            }
            for (int i = 0; i < 8; ++i) {
                if (rect_contains(slots[static_cast<std::size_t>(i)].box, x, y)) {
                    pending_color = i;
                    clicked_colors.push_back(i);
                    return;
                }
            }
            if (rect_contains(confirm_box, x, y)) {
                screen = SimScreen::ConfirmModal;
                return;
            }
        } else if (screen == SimScreen::ConfirmModal && rect_contains(apply_box, x, y)) {
            current_color = pending_color;
            screen = SimScreen::SuccessPage;
            return;
        } else if (screen == SimScreen::SuccessPage && rect_contains(accept_box, x, y)) {
            // 收下回到背包且取消亮环，迫使下一轮必须凭锁定 (0, 1) 点回第 2 格
            screen = SimScreen::Backpack;
            bag_ring_col.reset();
            bag_dye_lit = false;
            return;
        }
    };

    FnFrameSource frames([&]() -> petit::Image {
        if (screen == SimScreen::Backpack) {
            return make_bag_with_ring(bag_ring_col, bag_dye_lit);
        }
        if (screen == SimScreen::DyePalette) {
            ++palette_frame_in_round;
            int offset = 0;
            if (palette_frame_in_round == 1) offset = 80;
            else if (palette_frame_in_round == 2) offset = 35;
            return make_partial_palette_frame(3, current_color, offset);
        }
        if (screen == SimScreen::ConfirmModal) return make_confirm_modal_frame();
        return make_success_page_frame();
    });

    FnOcrProvider ocr([&](const petit::Rect& roi) -> std::vector<petit::OcrHit> {
        std::vector<petit::OcrHit> out;
        auto add_if = [&](const char* txt, const petit::Rect& box) {
            if (rect_overlaps(roi, box)) out.push_back({txt, box, 0.97});
        };
        if (screen == SimScreen::Backpack) {
            add_if("家具", {880, 22, 80, 32});
            if (bag_dye_lit) add_if("染色", dye_btn_box);
        } else if (screen == SimScreen::DyePalette) {
            add_if("确认", confirm_box);
        } else if (screen == SimScreen::ConfirmModal) {
            add_if("是否消耗 1 个色彩罐头应用本次染色？", {420, 260, 440, 36});
            add_if("取消", {460, 440, 90, 34});
            add_if("应用", apply_box);
        } else if (screen == SimScreen::SuccessPage) {
            add_if("收下", accept_box);
        }
        return out;
    });

    SimClock clock;
    petit::TouchGuard touch_guard(touch_backend, petit::BackendCapability{}, &clock);
    petit::TaskContext ctx{};
    ctx.frames = &frames;
    ctx.touch = &touch_guard;
    ctx.clock = &clock;
    ctx.ocr = &ocr;
    ctx.mapper = &mapper;

    const auto res = petit::run_furniture_dyeing_detailed(ctx, make_fast_cfg(/*rounds=*/2));
    EXPECT_TRUE(res.ok);
    EXPECT_EQ(res.completed_rounds, 2);
    EXPECT_EQ(clicks_during_slide, 0);
    EXPECT_EQ(card0_clicks, 0);   // 严禁盲点 cards.front() (0, 0)！
    EXPECT_TRUE(card1_clicks >= 1); // 第 2 轮精准点回锁定的 (0, 1)！
    EXPECT_EQ(clicked_colors.size(), 2u);
    EXPECT_EQ(clicked_colors[0], 2); // 1 -> 2
    EXPECT_EQ(clicked_colors[1], 0); // 2 -> 0（跳过空槽 3..7！）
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
    std::cout << "[test_furniture_dyeing] passed=" << passed << " failed=" << failed << "\n";
    return failed == 0 ? 0 : 1;
}
