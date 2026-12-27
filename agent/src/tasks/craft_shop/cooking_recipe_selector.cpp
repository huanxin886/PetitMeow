#include "petit/cooking_task.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/common/text/ascii_str.hpp"
#include "petit/zh_text.hpp"
#include "craft_shop_internal.hpp"
#include "../task_internal.hpp"
#include "../task_service_bundle.hpp"

namespace petit {

namespace {

std::string quality_short_label_cn(CookMaxQuality q) {
    switch (q) {
        case CookMaxQuality::White: return "仅白色";
        case CookMaxQuality::Blue: return "蓝色及以下";
        case CookMaxQuality::Purple: return "紫色及以下";
        case CookMaxQuality::Gold: return "金色及以下";
    }
    return "蓝色及以下";
}

std::string compact_lower_text(std::string_view text) {
    std::string compact;
    compact.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (i + 2 < text.size() && c == 0xE3 &&
            static_cast<unsigned char>(text[i + 1]) == 0x80 &&
            static_cast<unsigned char>(text[i + 2]) == 0x80) {
            i += 2;
            continue;
        }
        compact.push_back(static_cast<char>((c >= 'A' && c <= 'Z') ? (c - 'A' + 'a') : c));
    }
    return compact;
}

} // namespace

// ---- MobileCookingVision 多语言模板变体追加与结果标题/菜谱目录检测 ----

void MobileCookingVision::add_start_btn_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    start_btn_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_insufficient_btn_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    insufficient_btn_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_explore_btn_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    explore_btn_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_hq_title_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    hq_title_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_hq_cancel_variant(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    hq_cancel_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::add_reward_title_variant(const Image& img, double tpl_scale) {
    if (!img.empty()) {
        reward_title_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
    }
    has_reward_title_tpl_ = !reward_title_variants_.empty();
}

void MobileCookingVision::add_reward_continue_variant(const Image& img, double tpl_scale) {
    if (!img.empty()) {
        reward_cont_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
    }
    has_reward_cont_tpl_ = !reward_cont_variants_.empty();
}

void MobileCookingVision::add_miracle_marker(const Image& img, double tpl_scale) {
    if (img.empty()) return;
    miracle_marker_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

void MobileCookingVision::set_perfect_marker(const Image& img, double tpl_scale) {
    perfect_marker_variants_.clear();
    if (img.empty()) return;
    perfect_marker_variants_.push_back({to_gray8(img.view()), tpl_scale > 0.0 ? tpl_scale : 1.0});
}

CookResultTitleKind MobileCookingVision::detect_result_title(const ImageView& frame,
                                                             const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) return CookResultTitleKind::None;
    if (miracle_marker_variants_.empty() && perfect_marker_variants_.empty()) {
        return CookResultTitleKind::None;
    }
    const Rect roi = mapper.map_roi(kResultTitleRoi720).clamped(frame.width(), frame.height());
    if (roi.empty()) return CookResultTitleKind::None;
    const Image crop_gray = to_gray8(frame.subview(roi));
    const double s = std::max(0.25, mapper.scale());

    for (const auto& v : miracle_marker_variants_) {
        if (detail::match_template_in_roi(
                frame, roi, v.gray, s * v.scale, kResultTitleCcThreshold,
                MatchMethod::CCoeffNormed, &crop_gray)
                .has_value()) {
            return CookResultTitleKind::MiracleFeast;
        }
    }
    for (const auto& v : perfect_marker_variants_) {
        if (detail::match_template_in_roi(
                frame, roi, v.gray, s * v.scale, kResultTitleCcThreshold,
                MatchMethod::CCoeffNormed, &crop_gray)
                .has_value()) {
            return CookResultTitleKind::Perfect;
        }
    }
    return CookResultTitleKind::None;
}

// #812/#822 菜谱目录三列等级锁中心与亮卡/灰暗已掌握卡检测（同时兼容当前 3×3 大卡 139×165 与旧版 3×4 小卡）
std::vector<Point> MobileCookingVision::detect_locked_padlocks(const ImageView& frame_bgr,
                                                               const CoordMapper& mapper) {
    std::vector<Point> padlocks;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return padlocks;
    const Rect area = mapper.map_roi({Anchor::TopLeft, 0.0, 85.0, 500.0, 575.0})
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (area.empty()) return padlocks;
    const double s = std::max(0.25, mapper.scale());
    const int min_w = std::max(6, static_cast<int>(std::lround(14.0 * s)));
    const int max_w = std::max(min_w + 4, static_cast<int>(std::lround(26.0 * s)));
    const int min_h = std::max(8, static_cast<int>(std::lround(17.0 * s)));
    const int max_h = std::max(min_h + 4, static_cast<int>(std::lround(30.0 * s)));
    const int col_tol = std::max(6, static_cast<int>(std::lround(14.0 * s)));
    const std::array<int, 6> cols = {
        mapper.map_point({Anchor::TopLeft, 112.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 263.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 414.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 99.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 231.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 362.0, 85.0}).x,
    };

    Image mask(area.w, area.h, 1, 0);
    for (int y = 0; y < area.h; ++y) {
        std::uint8_t* mr = mask.row(y);
        for (int x = 0; x < area.w; ++x) {
            const std::uint8_t* p = frame_bgr.ptr(area.x + x, area.y + y);
            if (p[0] >= 58 && p[0] <= 76 && p[1] >= 98 && p[1] <= 112 && p[2] >= 128 && p[2] <= 146) {
                mr[x] = 255;
            }
        }
    }
    for (const auto& c : connected_components(mask.view())) {
        if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
        const int cx = area.x + c.x + c.w / 2;
        const int cy = area.y + c.y + c.h / 2;
        int min_dx = 100000;
        for (int col_x : cols) {
            min_dx = std::min(min_dx, std::abs(cx - col_x));
        }
        if (min_dx <= col_tol) {
            padlocks.push_back(Point{cx, cy});
        }
    }
    std::sort(padlocks.begin(), padlocks.end(), [](const Point& a, const Point& b) {
        return a.y != b.y ? a.y < b.y : a.x < b.x;
    });
    return padlocks;
}

std::vector<RecipeCatalogCard> MobileCookingVision::detect_catalog_cards(const ImageView& frame_bgr,
                                                                         const CoordMapper& mapper,
                                                                         bool include_dimmed) {
    std::vector<RecipeCatalogCard> cards;
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return cards;
    // 实测 1280×720 左侧 3×3 卡片第 3 列右界在 x=483，搜索区扩至 w=500 避免截断 C3。
    const Rect area = mapper.map_roi({Anchor::TopLeft, 0.0, 85.0, 500.0, 575.0})
                          .clamped(frame_bgr.width(), frame_bgr.height());
    if (area.empty()) return cards;

    const double s = std::max(0.25, mapper.scale());
    const int min_w = std::max(40, static_cast<int>(std::lround(112.0 * s)));
    const int max_w = std::max(min_w + 16, static_cast<int>(std::lround(154.0 * s)));
    const int min_h = std::max(50, static_cast<int>(std::lround(134.0 * s)));
    const int max_h = std::max(min_h + 16, static_cast<int>(std::lround(178.0 * s)));
    const int col_tol = std::max(8, static_cast<int>(std::lround(16.0 * s)));
    const std::array<int, 6> cols = {
        mapper.map_point({Anchor::TopLeft, 112.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 263.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 414.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 97.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 229.0, 85.0}).x,
        mapper.map_point({Anchor::TopLeft, 360.0, 85.0}).x,
    };
    auto col_aligned = [&](int cx) noexcept -> bool {
        for (int col_x : cols) {
            if (std::abs(cx - col_x) <= col_tol) return true;
        }
        return false;
    };

    auto make_mask = [&](std::array<int, 3> lo, std::array<int, 3> hi) -> Image {
        Image m(area.w, area.h, 1, 0);
        for (int y = 0; y < area.h; ++y) {
            std::uint8_t* mr = m.row(y);
            for (int x = 0; x < area.w; ++x) {
                const std::uint8_t* p = frame_bgr.ptr(area.x + x, area.y + y);
                if (p[0] >= lo[0] && p[0] <= hi[0] &&
                    p[1] >= lo[1] && p[1] <= hi[1] &&
                    p[2] >= lo[2] && p[2] <= hi[2]) {
                    mr[x] = 255;
                }
            }
        }
        return m;
    };

    // 1. 亮色卡片（BGR [201,232,233]..[245,255,255]）
    const Image bright_mask = make_mask({201, 232, 233}, {245, 255, 255});
    const int rib_min_px = std::max(100, static_cast<int>(std::lround(750.0 * s * s)));
    for (const auto& c : connected_components(bright_mask.view())) {
        if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
        const int cx = area.x + c.x + c.w / 2;
        const int cy = area.y + c.y + c.h / 2;
        if (!col_aligned(cx)) continue;

        const Rect rib = Rect{
            cx - static_cast<int>(std::lround(56.0 * s)),
            area.y + c.y + c.h - static_cast<int>(std::lround(34.0 * s)),
            static_cast<int>(std::lround(112.0 * s)),
            static_cast<int>(std::lround(28.0 * s)),
        }.clamped(frame_bgr.width(), frame_bgr.height());
        int rib_px = 0;
        for (int y = rib.y; y < rib.y + rib.h; ++y) {
            for (int x = rib.x; x < rib.x + rib.w; ++x) {
                const std::uint8_t* p = frame_bgr.ptr(x, y);
                if (p[0] >= 125 && p[0] <= 204 && p[1] >= 130 && p[1] <= 194 && p[2] >= 45 && p[2] <= 109) {
                    ++rib_px;
                }
            }
        }
        cards.push_back(RecipeCatalogCard{
            Point{cx, cy},
            Rect{area.x + c.x, area.y + c.y, c.w, c.h},
            rib_px > rib_min_px,
            false,
        });
    }

    // 2. 可选灰暗已掌握缺料卡片（BGR [124,134,137]..[170,180,183]，四边矩形边框 >=70%，排除亮卡与等级锁）
    if (include_dimmed) {
        const Image dimmed_mask = make_mask({124, 134, 137}, {170, 180, 183});
        std::optional<std::vector<Point>> padlocks;
        const int bright_dedup = std::max(8, static_cast<int>(std::lround(12.0 * s)));

        auto edge_ratio = [&](int rx, int ry, int rw, int rh) -> double {
            const Rect r = Rect{rx, ry, rw, rh}.clamped(dimmed_mask.width(), dimmed_mask.height());
            if (r.empty()) return 0.0;
            int nz = 0;
            for (int y = r.y; y < r.y + r.h; ++y) {
                const std::uint8_t* mr = dimmed_mask.row(y);
                for (int x = r.x; x < r.x + r.w; ++x) {
                    if (mr[x] != 0) ++nz;
                }
            }
            return static_cast<double>(nz) / static_cast<double>(r.w * r.h);
        };

        for (const auto& c : connected_components(dimmed_mask.view())) {
            if (c.w < min_w || c.w > max_w || c.h < min_h || c.h > max_h) continue;
            const int cx = area.x + c.x + c.w / 2;
            const int cy = area.y + c.y + c.h / 2;
            if (!col_aligned(cx)) continue;

            bool overlaps_bright = false;
            for (const auto& b : cards) {
                if (!b.dimmed && std::abs(cx - b.center.x) <= bright_dedup && std::abs(cy - b.center.y) <= bright_dedup) {
                    overlaps_bright = true;
                    break;
                }
            }
            if (overlaps_bright) continue;

            const int pad_t = std::max(3, static_cast<int>(std::lround(6.0 * s)));
            const int m20 = std::max(4, static_cast<int>(std::lround(20.0 * s)));
            const int m25 = std::max(5, static_cast<int>(std::lround(25.0 * s)));
            const int m15 = std::max(3, static_cast<int>(std::lround(15.0 * s)));
            const int m35 = std::max(6, static_cast<int>(std::lround(35.0 * s)));
            if (c.h <= 2 * m20 + 2 || c.w <= m15 + m35 + 2) continue;
            const bool edges_ok =
                edge_ratio(c.x, c.y + m20, pad_t, c.h - 2 * m20) >= 0.70 &&
                edge_ratio(c.x + c.w - pad_t, c.y + m25, pad_t, c.h - m25 - m20) >= 0.70 &&
                edge_ratio(c.x + m15, c.y + c.h - pad_t, c.w - 2 * m15, pad_t) >= 0.70 &&
                edge_ratio(c.x + m15, c.y, c.w - m15 - m35, pad_t) >= 0.70;
            if (!edges_ok) continue;

            if (!padlocks.has_value()) {
                padlocks = detect_locked_padlocks(frame_bgr, mapper);
            }
            const Rect abs_box{area.x + c.x, area.y + c.y, c.w, c.h};
            bool has_padlock = false;
            for (const auto& pl : *padlocks) {
                if (pl.x >= abs_box.x && pl.x <= abs_box.x + abs_box.w &&
                    pl.y >= abs_box.y && pl.y <= abs_box.y + abs_box.h) {
                    has_padlock = true;
                    break;
                }
            }
            if (has_padlock) continue;

            cards.push_back(RecipeCatalogCard{Point{cx, cy}, abs_box, false, true});
        }
    }

    const int row_bin = std::max(8, static_cast<int>(std::lround(15.0 * s)));
    std::sort(cards.begin(), cards.end(), [row_bin](const RecipeCatalogCard& a, const RecipeCatalogCard& b) {
        const int ra = a.center.y / row_bin;
        const int rb = b.center.y / row_bin;
        return ra != rb ? ra < rb : a.center.x < b.center.x;
    });
    return cards;
}

// ---- 奇迹盛宴、背包满、菜谱别名、品质提示与自动选菜 ----

bool is_miracle_feast_text(std::string_view text) {
    if (text.empty()) return false;
    const std::string compact = compact_lower_text(text);
    return compact.find("奇迹的盛宴") != std::string::npos ||
           compact.find("奇跡的盛宴") != std::string::npos ||
           compact.find("奇蹟的盛宴") != std::string::npos ||
           compact.find("miraclefeast") != std::string::npos;
}

bool is_cook_backpack_full_text(std::string_view text) {
    if (text.empty()) return false;
    const std::string compact = compact_lower_text(to_simplified(text));
    static constexpr std::array<std::string_view, 6> kPhrases = {
        "背包已满", "请先清理背包",
        "inventoryisfull", "backpackisfull", "inventoryfull", "backpackfull",
    };
    for (std::string_view phrase : kPhrases) {
        if (compact.find(phrase) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string resolve_cooking_recipe_name(std::string_view raw) {
    std::string t = common::trim_ascii(raw);
    auto strip_token = [&](std::string_view tok) {
        std::size_t pos = 0;
        while ((pos = t.find(tok, pos)) != std::string::npos) {
            t.erase(pos, tok.size());
        }
    };
    strip_token("\xE3\x80\x80"); // 全角空格
    strip_token("「");
    strip_token("」");
    strip_token("『");
    strip_token("』");
    strip_token("《");
    strip_token("》");
    t = common::trim_ascii(t);
    if (t.empty()) return {};
    const std::string low = common::to_lower_ascii(t);
    const std::string simp = to_simplified(t);
    if (simp == "鱼汤" || low == "fish soup" || low == "fish_soup" || low == "fishsoup") {
        return "时鱼汤";
    }
    return t;
}

std::optional<int> detect_active_cooking_tab(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept {
    if (frame_bgr.empty() || frame_bgr.channels() < 3 || frame_bgr.width() < 640 || frame_bgr.height() < 360) {
        return std::nullopt;
    }
    // 实测 1280×720 顶栏 4 类手风琴页签（简单/招牌/宴客/秘制）：总跨度固定为 1 个 220px 金黄展开条 + 3 个 46px 折叠深棕圆钮（步长 63.5px）。
    // Tab 0..3 选中展开时金黄条纹实测起点 x = 62.0, 125.5, 189.0, 252.5（y = 42..82），实机中位 RGB = [244, 200, 93]（B≈93）；
    // 深棕底栏中位 RGB = [187, 121, 50]，奶白图标描边 RGB = [255, 250, 217]。
    // 对整条 4 页签栏 [62..473, 42..82] 单遍扫描，计算每个候选展开区间「条纹内命中率 − 栏内条纹外命中率」差分，
    // 消除相邻 220px 窗口重叠并彻底免疫纯色/户外高光画面误判。
    const Rect bar = mapper.map_roi({Anchor::TopLeft, 62.0, 42.0, 411.0, 40.0})
                         .clamped(frame_bgr.width(), frame_bgr.height());
    if (bar.empty()) return std::nullopt;

    std::array<int, 4> span_x0{};
    std::array<int, 4> span_x1{};
    for (int t = 0; t < 4; ++t) {
        const Rect sr = mapper.map_roi({Anchor::TopLeft, 62.0 + 63.5 * static_cast<double>(t), 42.0, 220.0, 40.0})
                            .clamped(frame_bgr.width(), frame_bgr.height());
        span_x0[static_cast<std::size_t>(t)] = sr.x;
        span_x1[static_cast<std::size_t>(t)] = sr.right();
    }

    const int ch = frame_bgr.channels();
    const int step = std::max(1, static_cast<int>(std::lround(2.0 * std::max(0.25, mapper.scale()))));
    std::array<int, 4> in_hits{0, 0, 0, 0};
    std::array<int, 4> in_total{0, 0, 0, 0};
    std::array<int, 4> out_hits{0, 0, 0, 0};
    std::array<int, 4> out_total{0, 0, 0, 0};

    for (int y = bar.y; y < bar.bottom(); y += step) {
        const std::uint8_t* row = frame_bgr.row(y);
        for (int x = bar.x; x < bar.right(); x += step) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x) * static_cast<std::size_t>(ch);
            const int b = p[0], g = p[1], rv = p[2];
            // 金黄展开燕尾底板：排除深棕木栏（R<215 或 G<170）与奶白图标（B>150 / R-B<85 / G-B<55）
            const bool is_gold = (rv >= 215 && g >= 170 && b >= 45 && b <= 150 &&
                                  (rv - b) >= 85 && (g - b) >= 55);
            for (std::size_t t = 0; t < 4; ++t) {
                if (x >= span_x0[t] && x < span_x1[t]) {
                    ++in_total[t];
                    if (is_gold) ++in_hits[t];
                } else {
                    ++out_total[t];
                    if (is_gold) ++out_hits[t];
                }
            }
        }
    }

    int best_tab = -1;
    double best_contrast = -2.0;
    double second_contrast = -2.0;
    double best_inside = 0.0;
    for (int t = 0; t < 4; ++t) {
        const std::size_t i = static_cast<std::size_t>(t);
        if (in_total[i] <= 0 || out_total[i] <= 0) continue;
        const double inside = static_cast<double>(in_hits[i]) / static_cast<double>(in_total[i]);
        const double outside = static_cast<double>(out_hits[i]) / static_cast<double>(out_total[i]);
        const double contrast = inside - outside;
        if (contrast > best_contrast) {
            second_contrast = best_contrast;
            best_contrast = contrast;
            best_inside = inside;
            best_tab = t;
        } else if (contrast > second_contrast) {
            second_contrast = contrast;
        }
    }
    if (best_tab < 0 || best_inside < 0.45 || best_contrast < 0.35 || (best_contrast - second_contrast) < 0.15) {
        return std::nullopt;
    }
    return best_tab;
}

Point cooking_tab_click_point(int active_tab, int target_tab, const CoordMapper& mapper) noexcept {
    const int a = std::clamp(active_tab, 0, 3);
    const int t = std::clamp(target_tab, 0, 3);
    double cx720 = 172.0;
    if (t == a) {
        cx720 = 62.0 + 63.5 * static_cast<double>(t) + 110.0;
    } else if (t < a) {
        // 折叠在展开条左侧的圆形页签中心（实机四页签往返最小二乘拟合：t=0: 91.5, t=1: 155.0, t=2: 218.5，误差 <=0.1px）
        cx720 = 91.5 + 63.5 * static_cast<double>(t);
    } else {
        // 折叠在展开条右侧的圆形页签中心（实机拟合：t=1: 322.5, t=2: 386.0, t=3: 449.5，误差 <=0.3px）
        cx720 = 322.5 + 63.5 * static_cast<double>(t - 1);
    }
    return mapper.map_point({Anchor::TopLeft, cx720, 61.5});
}

std::string format_recipe_quality_skip_reason(MobileCookSlotRarity detected,
                                              CookMaxQuality max_quality,
                                              bool hq_toggle_enabled) {
    if (detected == MobileCookSlotRarity::Radiant) {
        return "跳过菜谱：检测到炫彩/焕彩食材（严禁自动消耗）";
    }
    if (detected == MobileCookSlotRarity::Unknown) {
        return "跳过菜谱：右侧食材品质未能确认为安全范围";
    }
    const std::string det_s = mobile_cook_slot_rarity_to_string(detected);
    const std::string cap_s = quality_short_label_cn(max_quality);
    if (!hq_toggle_enabled &&
        (detected == MobileCookSlotRarity::Purple || detected == MobileCookSlotRarity::Gold)) {
        return "跳过菜谱：需要高品质（" + det_s + "）食材，当前未开启高品质开关（上限：" + cap_s + "）";
    }
    return "跳过菜谱：食材品质（" + det_s + "）超出设定上限（" + cap_s + "）";
}

RecipeSelectionResult select_cooking_recipe(TaskContext& ctx,
                                            std::string_view recipe_name,
                                            int max_scroll_pages,
                                            const BackpackItemRecognizer* recognizer_override) {
    RecipeSelectionResult out{};
    out.resolved_name = resolve_cooking_recipe_name(recipe_name);
    if (out.resolved_name.empty()) {
        out.ok = true;
        return out;
    }
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.ocr) {
        out.ok = false;
        out.stop_reason = "missing_context";
        return out;
    }

    const BackpackItemRecognizer* bp = recognizer_override;
    if (bp == nullptr && ctx.coastal_ai != nullptr) {
        bp = ctx.coastal_ai->resolve_backpack_item_recognizer(ctx.resolver);
    }

    auto has_unmastered = [&](const ImageView& frame, const Rect& roi) -> bool {
        const Rect r = roi.clamped(frame.width(), frame.height());
        if (r.empty()) return false;
        const auto hits = ctx.ocr->recognize(frame, r);
        for (const auto& h : hits) {
            if (zh_text_matches(h.text, "待掌握") ||
                zh_text_matches(h.text, "未掌握") ||
                zh_text_matches(h.text, "未解锁")) {
                return true;
            }
        }
        return false;
    };

    // 实测 1280×720 原生烹饪界面详情卡主体 [513..783, 112..507]：
    // 菜名标题在 [577..726, 214..241]，熟练度/待掌握徽章在 [571..703, 258..319]；
    // 彻底修正旧版 x=455..680 左偏 ~90px 导致「时鱼汤→时鱼」「蔬山土豆泥→蔬山土」硬截断问题。
    const Rect detail_title_roi = ctx.mapper->map_roi({Anchor::TopLeft, 520.0, 195.0, 260.0, 62.0});
    const Rect detail_badge_roi = ctx.mapper->map_roi({Anchor::TopLeft, 530.0, 250.0, 240.0, 82.0});
    const std::string alias_target =
        (bp != nullptr && bp->bank().has_catalog()) ? bp->bank().resolve_alias(out.resolved_name) : std::string();

    auto matches_detail = [&](const ImageView& frame) -> bool {
        const Rect r = detail_title_roi.clamped(frame.width(), frame.height());
        if (r.empty()) return false;
        const auto hits = ctx.ocr->recognize(frame, r);
        std::string merged;
        for (const auto& h : hits) merged += h.text;
        if (zh_text_matches(merged, out.resolved_name)) {
            return true;
        }
        return !alias_target.empty() && alias_target != out.resolved_name &&
               zh_text_matches(merged, alias_target);
    };

    // 1. 检查右侧详情面板是否已选中目标菜谱
    auto cap0 = ctx.frames->capture();
    if (!cap0.ok()) {
        out.ok = false;
        out.stop_reason = "capture_failed";
        return out;
    }
    if (matches_detail(cap0.value.view())) {
        if (has_unmastered(cap0.value.view(), detail_badge_roi)) {
            detail::emit_warn(ctx, "菜谱「" + out.resolved_name + "」尚未掌握（待掌握），不支持自动制作，已停止。");
            out.ok = false;
            out.stop_reason = "recipe_unmastered";
            return out;
        }
        out.ok = true;
        out.stop_reason = "already_selected";
        return out;
    }

    // 2. 扫描左侧 3×3 菜谱网格（优先使用 detect_catalog_cards 动态实检卡片，未检出时兜底 1280×720 实测 3×3 网格；
    //    结合滚动到底视觉指纹早停与顶栏 4 类手风琴页签自动切换，覆盖全部分类菜品）。
    static constexpr std::array<double, 3> kGridXs720 = {112.0, 263.0, 414.0};
    static constexpr std::array<double, 3> kGridYs720 = {188.0, 364.0, 541.0};
    const int pages = std::max(0, max_scroll_pages);
    const double s = std::max(0.25, ctx.mapper->scale());
    Image cur_frame = std::move(cap0.value);

    auto grid_region_diff = [&](const ImageView& a, const ImageView& b) -> double {
        if (a.empty() || b.empty() || a.width() != b.width() || a.height() != b.height() ||
            a.channels() < 3 || b.channels() < 3) {
            return 255.0;
        }
        const Rect r = ctx.mapper->map_roi({Anchor::TopLeft, 40.0, 105.0, 445.0, 520.0})
                           .clamped(a.width(), a.height());
        if (r.empty()) return 255.0;
        const int step = std::max(4, static_cast<int>(std::lround(10.0 * s)));
        const int ca = a.channels();
        const int cb = b.channels();
        double sum = 0.0;
        int cnt = 0;
        for (int y = r.y; y < r.bottom(); y += step) {
            const std::uint8_t* ra = a.row(y);
            const std::uint8_t* rb = b.row(y);
            for (int x = r.x; x < r.right(); x += step) {
                const std::uint8_t* pa = ra + static_cast<std::size_t>(x) * static_cast<std::size_t>(ca);
                const std::uint8_t* pb = rb + static_cast<std::size_t>(x) * static_cast<std::size_t>(cb);
                sum += static_cast<double>(std::abs(pa[0] - pb[0]) + std::abs(pa[1] - pb[1]) + std::abs(pa[2] - pb[2])) / 3.0;
                ++cnt;
            }
        }
        return (cnt > 0) ? (sum / static_cast<double>(cnt)) : 255.0;
    };

    auto try_click_and_confirm = [&](const Point& pt) -> std::optional<RecipeSelectionResult> {
        (void)ctx.touch->click(pt.x, pt.y);
        ctx.clock->sleep_s(0.32);
        auto cap_c = ctx.frames->capture();
        if (!cap_c.ok()) {
            RecipeSelectionResult fail = out;
            fail.ok = false;
            fail.stop_reason = "capture_failed";
            return fail;
        }
        cur_frame = std::move(cap_c.value);
        if (!matches_detail(cur_frame.view())) {
            return std::nullopt;
        }
        const Rect card_badge = Rect{
            pt.x - static_cast<int>(std::lround(70.0 * s)),
            pt.y + static_cast<int>(std::lround(28.0 * s)),
            static_cast<int>(std::lround(140.0 * s)),
            static_cast<int>(std::lround(56.0 * s)),
        };
        if (has_unmastered(cur_frame.view(), card_badge) ||
            has_unmastered(cur_frame.view(), detail_badge_roi)) {
            detail::emit_warn(ctx, "菜谱「" + out.resolved_name + "」尚未掌握（待掌握），不支持自动制作，已停止。");
            RecipeSelectionResult blocked = out;
            blocked.ok = false;
            blocked.stop_reason = "recipe_unmastered";
            return blocked;
        }
        detail::emit_info(ctx, "已自动选中菜谱「" + out.resolved_name + "」。");
        RecipeSelectionResult ok_res = out;
        ok_res.ok = true;
        ok_res.stop_reason = "selected";
        return ok_res;
    };

    auto scan_current_tab = [&]() -> std::optional<RecipeSelectionResult> {
        for (int page = 0; page <= pages && !ctx.should_stop(); ++page) {
            const auto catalog_cards = MobileCookingVision::detect_catalog_cards(cur_frame.view(), *ctx.mapper, true);
            const auto padlocks = MobileCookingVision::detect_locked_padlocks(cur_frame.view(), *ctx.mapper);

            struct GridSlot {
                Point center{};
                Rect card_box{};
                bool dimmed = false;
                bool locked = false;
                bool clicked = false;
            };
            std::vector<GridSlot> slots;
            if (!catalog_cards.empty()) {
                slots.reserve(catalog_cards.size());
                for (const auto& c : catalog_cards) {
                    GridSlot sl{};
                    sl.center = c.center;
                    sl.card_box = c.box.clamped(cur_frame.width(), cur_frame.height());
                    sl.dimmed = c.dimmed;
                    for (const auto& pl : padlocks) {
                        if (pl.x >= sl.card_box.x && pl.x <= sl.card_box.right() &&
                            pl.y >= sl.card_box.y && pl.y <= sl.card_box.bottom()) {
                            sl.locked = true;
                            break;
                        }
                    }
                    slots.push_back(sl);
                }
            } else {
                slots.reserve(9);
                for (double ry720 : kGridYs720) {
                    for (double rx720 : kGridXs720) {
                        GridSlot sl{};
                        sl.center = ctx.mapper->map_point({Anchor::TopLeft, rx720, ry720});
                        sl.card_box = ctx.mapper->map_roi({Anchor::TopLeft, rx720 - 69.5, ry720 - 82.0, 139.0, 165.0})
                                          .clamped(cur_frame.width(), cur_frame.height());
                        for (const auto& pl : padlocks) {
                            if (pl.x >= sl.card_box.x && pl.x <= sl.card_box.right() &&
                                pl.y >= sl.card_box.y && pl.y <= sl.card_box.bottom()) {
                                sl.locked = true;
                                break;
                            }
                        }
                        slots.push_back(sl);
                    }
                }
            }

            // 快路径：神经网络一次性扫读本页所有非灰暗/未锁卡片的菜品图标，命中后仅点目标卡并走既有 OCR+待掌握复核。
            if (bp != nullptr && bp->ready() && !bp->circuit_open()) {
                std::vector<std::size_t> cand_indices;
                std::vector<Rect> card_icon_rois;
                cand_indices.reserve(slots.size());
                card_icon_rois.reserve(slots.size());
                for (std::size_t i = 0; i < slots.size(); ++i) {
                    if (slots[i].dimmed || slots[i].locked || slots[i].card_box.empty()) continue;
                    const Rect icon_roi =
                        BackpackItemRecognizer::make_square_icon_crop(slots[i].card_box, 0.44, 92.0 / 139.0)
                            .clamped(cur_frame.width(), cur_frame.height());
                    if (icon_roi.empty()) continue;
                    cand_indices.push_back(i);
                    card_icon_rois.push_back(icon_roi);
                }

                if (!card_icon_rois.empty()) {
                    BackpackScanOptions scan_opts{};
                    scan_opts.tab = "Consumables";
                    scan_opts.exclude_cards = true;
                    if (const auto preds = bp->scan_slots(cur_frame.view(), card_icon_rois, scan_opts);
                        preds.has_value() && preds->size() == cand_indices.size()) {
                        std::vector<std::pair<float, std::size_t>> matched_slots;
                        for (std::size_t k = 0; k < preds->size(); ++k) {
                            const auto& pred = (*preds)[k];
                            if (!pred.is_high_confidence()) continue;
                            if (bp->bank().names_match(pred.canonical_name, out.resolved_name)) {
                                matched_slots.emplace_back(pred.top1_cos, cand_indices[k]);
                            }
                        }
                        std::sort(matched_slots.begin(), matched_slots.end(),
                                  [](const auto& a, const auto& b) { return a.first > b.first; });
                        for (const auto& [score, idx] : matched_slots) {
                            (void)score;
                            if (ctx.should_stop()) {
                                RecipeSelectionResult stopped = out;
                                stopped.ok = false;
                                stopped.stop_reason = "stopped";
                                return stopped;
                            }
                            slots[idx].clicked = true;
                            if (auto confirmed = try_click_and_confirm(slots[idx].center); confirmed.has_value()) {
                                return confirmed;
                            }
                        }
                    }
                }
            }

            // 无感回退：若快路径未命中/不可用/OCR 复核不符，对本页剩余非灰暗/未锁卡逐格点击确认。
            for (std::size_t i = 0; i < slots.size(); ++i) {
                if (ctx.should_stop()) {
                    RecipeSelectionResult stopped = out;
                    stopped.ok = false;
                    stopped.stop_reason = "stopped";
                    return stopped;
                }
                if (slots[i].dimmed || slots[i].locked || slots[i].clicked) continue;
                slots[i].clicked = true;
                if (auto confirmed = try_click_and_confirm(slots[i].center); confirmed.has_value()) {
                    return confirmed;
                }
            }
            if (page < pages) {
                const Image before_swipe = cur_frame.clone();
                const Point p1 = ctx.mapper->map_point({Anchor::TopLeft, 263.0, 560.0});
                const Point p2 = ctx.mapper->map_point({Anchor::TopLeft, 263.0, 150.0});
                (void)ctx.touch->swipe(p1.x, p1.y, p2.x, p2.y, 350);
                ctx.clock->sleep_s(0.45);
                if (auto cap_n = ctx.frames->capture(); cap_n.ok()) {
                    const double diff = grid_region_diff(before_swipe.view(), cap_n.value.view());
                    cur_frame = std::move(cap_n.value);
                    // 滚动前后左侧菜谱区画面基本无变化（<2.0）即判定已滑到本页签底部，立即早停。
                    if (diff < 2.0) {
                        break;
                    }
                } else {
                    break;
                }
            }
        }
        return std::nullopt;
    };

    const std::optional<int> initial_tab = detect_active_cooking_tab(cur_frame.view(), *ctx.mapper);
    if (auto found = scan_current_tab(); found.has_value()) {
        return *found;
    }

    // 当前分类页签未找到且顶栏处于标准 4 类手风琴页签栏时，依次切换其余 3 个分类页签继续搜索。
    if (initial_tab.has_value() && !ctx.should_stop()) {
        int cur_tab = *initial_tab;
        for (int offset = 1; offset < 4 && !ctx.should_stop(); ++offset) {
            const int target_tab = (*initial_tab + offset) % 4;
            const Point tab_pt = cooking_tab_click_point(cur_tab, target_tab, *ctx.mapper);
            (void)ctx.touch->click(tab_pt.x, tab_pt.y);
            ctx.clock->sleep_s(0.45);
            auto cap_t = ctx.frames->capture();
            if (!cap_t.ok()) {
                out.ok = false;
                out.stop_reason = "capture_failed";
                return out;
            }
            cur_frame = std::move(cap_t.value);
            if (const auto det = detect_active_cooking_tab(cur_frame.view(), *ctx.mapper); det.has_value()) {
                cur_tab = *det;
            } else {
                cur_tab = target_tab;
            }
            if (matches_detail(cur_frame.view())) {
                if (has_unmastered(cur_frame.view(), detail_badge_roi)) {
                    detail::emit_warn(ctx, "菜谱「" + out.resolved_name + "」尚未掌握（待掌握），不支持自动制作，已停止。");
                    out.ok = false;
                    out.stop_reason = "recipe_unmastered";
                    return out;
                }
                detail::emit_info(ctx, "切换分类页签后已自动选中菜谱「" + out.resolved_name + "」。");
                out.ok = true;
                out.stop_reason = "selected";
                return out;
            }
            if (auto found = scan_current_tab(); found.has_value()) {
                return *found;
            }
        }
    }

    detail::emit_warn(ctx, "未在菜谱列表中找到「" + out.resolved_name + "」（已扫描全部可及页签，可能未解锁或食材不足），自动做菜已停止。");
    out.ok = false;
    out.stop_reason = "recipe_not_found";
    return out;
}

} // namespace petit
