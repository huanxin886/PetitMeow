#include "petit/dialogue_detector.hpp"

#include <algorithm>
#include <cmath>
#include <tuple>

#include "petit/png_loader.hpp"

namespace petit {

namespace {

Image resize_anisotropic(const ImageView& src, int dst_w, int dst_h) {
    if (src.empty() || dst_w <= 0 || dst_h <= 0) {
        return {};
    }
    const int sw = src.width();
    const int sh = src.height();
    if (dst_w == sw && dst_h == sh) {
        return Image::from_view(src);
    }
    const bool shrink_x = dst_w < sw;
    const bool shrink_y = dst_h < sh;
    if (dst_w != sw && dst_h != sh && shrink_x != shrink_y) {
        // 横竖缩放方向相反时分两步：放大轴用 Bilinear，缩小轴用 Area，避免混合轴失真。
        const Image tmp = resize(src, dst_w, sh, shrink_x ? InterpMode::Area : InterpMode::Bilinear);
        return resize(tmp.view(), dst_w, dst_h, shrink_y ? InterpMode::Area : InterpMode::Bilinear);
    }
    const InterpMode mode = (shrink_x || shrink_y) ? InterpMode::Area : InterpMode::Bilinear;
    return resize(src, dst_w, dst_h, mode);
}

} // namespace

MaskedTemplate DialogueDetector::make_masked_template(const Image& raw, std::string name) {
    MaskedTemplate out;
    out.name = std::move(name);
    if (raw.empty() || raw.channels() < 3) {
        return out;
    }
    out.bgr = to_bgr24(raw.view());
    out.alpha = extract_alpha_channel(raw.view());
    return out;
}

Result<bool> DialogueDetector::load_from_resolver(const ResourceResolver& resolver) {
    bool loaded_any = false;
    if (const auto p = resolver.resolve_image("dialogue/bubble_quote.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 bubble_quote.png 失败: " + img.error);
        }
        set_quote_template(img.value, "bubble_quote.png");
        quote_template_.scale_factor = resolver.resolve_image_scale_factor("dialogue/bubble_quote.png");
        loaded_any = true;
    }
    arrow_templates_.clear();
    for (const char* name : {"continue_cream.png", "continue_gold.png"}) {
        const std::string rel = std::string("dialogue/") + name;
        if (const auto p = resolver.resolve_image(rel); p.has_value()) {
            auto img = load_png_file(*p);
            if (!img.ok()) {
                return Result<bool>::failure(std::string("加载 ") + name + " 失败: " + img.error);
            }
            add_arrow_template(img.value, name);
            if (!arrow_templates_.empty()) {
                arrow_templates_.back().scale_factor = resolver.resolve_image_scale_factor(rel);
            }
            loaded_any = true;
        }
    }
    dots_templates_.clear();
    if (const auto p = resolver.resolve_image("dialogue/continue_dots.png"); p.has_value()) {
        auto img = load_png_file(*p);
        if (!img.ok()) {
            return Result<bool>::failure("加载 continue_dots.png 失败: " + img.error);
        }
        add_dots_template(img.value, "continue_dots.png");
        if (!dots_templates_.empty()) {
            dots_templates_.back().scale_factor = resolver.resolve_image_scale_factor("dialogue/continue_dots.png");
        }
        loaded_any = true;
    }
    return Result<bool>::success(loaded_any);
}

void DialogueDetector::set_quote_template(const Image& bgra_or_bgr, std::string name) {
    quote_template_ = make_masked_template(bgra_or_bgr, std::move(name));
}

void DialogueDetector::add_arrow_template(const Image& bgra_or_bgr, std::string name) {
    auto tpl = make_masked_template(bgra_or_bgr, std::move(name));
    if (!tpl.bgr.empty()) {
        arrow_templates_.push_back(std::move(tpl));
    }
}

void DialogueDetector::add_dots_template(const Image& bgra_or_bgr, std::string name) {
    auto tpl = make_masked_template(bgra_or_bgr, std::move(name));
    if (!tpl.bgr.empty()) {
        dots_templates_.push_back(std::move(tpl));
    }
}

std::pair<double, double> DialogueDetector::match_masked_scaled(const ImageView& crop,
                                                                const MaskedTemplate& tpl,
                                                                double ui_scale,
                                                                double vertical_scale) {
    if (crop.empty() || tpl.bgr.empty()) {
        return {0.0, 0.0};
    }
    const double eff_ui = ui_scale * (tpl.scale_factor > 0.05 ? tpl.scale_factor : 1.0);
    const double v_clamped = std::isfinite(vertical_scale)
                                 ? std::clamp(vertical_scale, 0.5, 1.5)
                                 : 1.0;
    const double v_eff = (std::abs(v_clamped - 1.0) < 1e-4) ? 1.0 : v_clamped;

    Image bgr_scaled;
    Image alpha_scaled;
    ImageView bgr_v = tpl.bgr.view();
    ImageView alpha_v = tpl.alpha.view();
    if (std::abs(eff_ui - 1.0) >= 1e-3 || std::abs(v_eff - 1.0) >= 1e-4) {
        const int sw = tpl.bgr.width();
        const int sh = tpl.bgr.height();
        const int tw = std::max(4, static_cast<int>(std::lround(static_cast<double>(sw) * eff_ui)));
        const int th = std::max(2, static_cast<int>(std::lround(static_cast<double>(sh) * eff_ui * v_eff)));
        if (tw != sw || th != sh) {
            if (!tpl.alpha.empty() && tpl.alpha.channels() == 1 &&
                tpl.alpha.width() == sw && tpl.alpha.height() == sh) {
                // 预乘 Alpha 后再缩放并除回还原，避免透明边颜色渗入前景。
                Image premul(sw, sh, 3);
                for (int y = 0; y < sh; ++y) {
                    const std::uint8_t* srow = tpl.bgr.row(y);
                    const std::uint8_t* arow = tpl.alpha.row(y);
                    std::uint8_t* prow = premul.row(y);
                    for (int x = 0; x < sw; ++x) {
                        const double a_norm = static_cast<double>(arow[x]) / 255.0;
                        for (int k = 0; k < 3; ++k) {
                            const int pv = static_cast<int>(std::lround(static_cast<double>(srow[x * 3 + k]) * a_norm));
                            prow[x * 3 + k] = static_cast<std::uint8_t>(std::clamp(pv, 0, 255));
                        }
                    }
                }
                const Image premul_r = resize_anisotropic(premul.view(), tw, th);
                const Image alpha_r = resize_anisotropic(tpl.alpha.view(), tw, th);
                bgr_scaled = Image(tw, th, 3, 0);
                alpha_scaled = Image(tw, th, 1, 0);
                int nz_hi = 0;
                for (int y = 0; y < th; ++y) {
                    const std::uint8_t* prow = premul_r.row(y);
                    const std::uint8_t* arow = alpha_r.row(y);
                    std::uint8_t* brow = bgr_scaled.row(y);
                    std::uint8_t* mrow = alpha_scaled.row(y);
                    for (int x = 0; x < tw; ++x) {
                        const int a_val = arow[x];
                        if (a_val > 0) {
                            const double inv_a = 255.0 / static_cast<double>(a_val);
                            for (int k = 0; k < 3; ++k) {
                                const int restored =
                                    static_cast<int>(std::lround(static_cast<double>(prow[x * 3 + k]) * inv_a));
                                brow[x * 3 + k] = static_cast<std::uint8_t>(std::clamp(restored, 0, 255));
                            }
                        }
                        if (a_val >= 191) {
                            mrow[x] = 255;
                            ++nz_hi;
                        }
                    }
                }
                if (nz_hi == 0) {
                    for (int y = 0; y < th; ++y) {
                        const std::uint8_t* arow = alpha_r.row(y);
                        std::uint8_t* mrow = alpha_scaled.row(y);
                        for (int x = 0; x < tw; ++x) {
                            if (arow[x] >= 128) {
                                mrow[x] = 255;
                            }
                        }
                    }
                }
                bgr_v = bgr_scaled.view();
                alpha_v = alpha_scaled.view();
            } else {
                bgr_scaled = resize_anisotropic(tpl.bgr.view(), tw, th);
                bgr_v = bgr_scaled.view();
                alpha_v = {};
            }
        }
    }
    if (crop.width() < bgr_v.width() || crop.height() < bgr_v.height()) {
        return {0.0, 0.0};
    }
    const MatchResult sq = match_template_best(crop, bgr_v, MatchMethod::OneMinusSqDiffNormed, alpha_v);
    const MatchResult cc = match_template_best(crop, bgr_v, MatchMethod::CCoeffNormed, alpha_v);
    const double sq_val = (sq.valid && std::isfinite(sq.score)) ? sq.score : 0.0;
    const double cc_val = (cc.valid && std::isfinite(cc.score)) ? cc.score : 0.0;
    return {sq_val, cc_val};
}

bool DialogueDetector::has_cream_bubble_body(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    const Rect roi = mapper.bottom_anchored_roi("bubble_interior", 0).clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return false;
    }
    const ImageView box = frame.subview(roi);
    const int sc = box.channels();
    const int total = box.width() * box.height();
    if (total == 0) {
        return false;
    }
    int cream_cnt = 0;
    int ink_cnt = 0;
    for (int y = 0; y < box.height(); ++y) {
        const std::uint8_t* row = box.row(y);
        for (int x = 0; x < box.width(); ++x) {
            const int b = row[x * sc + 0];
            const int g = row[x * sc + 1];
            const int r = row[x * sc + 2];
            // 暖奶油底色（中位 BGR ≈ [212, 234, 236]）。
            if (b >= 190 && b <= 238 && g >= 215 && g <= 252 && r >= 220 && r <= 254 && r >= b + 10) {
                ++cream_cnt;
            }
            const int diff = std::max({std::abs(b - 212), std::abs(g - 234), std::abs(r - 236)});
            if (diff > 35) {
                ++ink_cnt;
            }
        }
    }
    if (static_cast<double>(cream_cnt) / static_cast<double>(total) < kMinCreamRatio) {
        return false;
    }
    return static_cast<double>(ink_cnt) / static_cast<double>(total) >= kMinInkRatio;
}

bool DialogueDetector::has_dark_broadcast_box(const ImageView& frame, const CoordMapper& mapper) {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    if (has_cream_bubble_body(frame, mapper)) {
        return false;
    }

    const int sc = frame.channels();
    // 排除纯黑加载屏或黑屏过场：上半屏绝大多数为极黑像素时不视为底部星光播报框。
    const Rect upper_roi =
        mapper.map_roi({Anchor::TopLeft, 160.0, 80.0, 960.0, 260.0}).clamped(frame.width(), frame.height());
    if (!upper_roi.empty()) {
        int upper_total = 0;
        int upper_black = 0;
        for (int y = upper_roi.y; y < upper_roi.bottom(); y += 4) {
            const std::uint8_t* row = frame.row(y);
            for (int x = upper_roi.x; x < upper_roi.right(); x += 4) {
                const std::uint8_t* p = row + x * sc;
                ++upper_total;
                if (p[0] <= 18 && p[1] <= 18 && p[2] <= 18) {
                    ++upper_black;
                }
            }
        }
        if (upper_total > 0 &&
            static_cast<double>(upper_black) / static_cast<double>(upper_total) >= 0.85) {
            return false;
        }
    }

    // 底部居中「每日星光播报」半透明暗底核心区域：
    // 严格避开左下固定摇杆 (x<=374) 与右下冲刺/抛竿按钮 (x>=920)，仅采样 720p 下 x∈[390,895], y∈[545,650]，
    // 防止夜间深色地面 + 常驻白色 HUD 按钮（冲刺/摇杆白圈）被误判为暗底白字播报框。
    const Rect base_core = mapper.map_roi({Anchor::BottomCenter, -250.0, -175.0, 505.0, 105.0});
    const Rect core_roi = CoordMapper::scale_bottom_anchored_roi(
                              base_core, mapper.safe_rect().bottom(), frame.height(), mapper.vertical_scale(), 0)
                              .clamped(frame.width(), frame.height());
    if (core_roi.empty() || core_roi.w < 12 || core_roi.h < 8) {
        return false;
    }

    // 框体上方紧邻水平对照条带（720p 下 x∈[390,895], y∈[495,525]），用于验证顶部水平亮度跃变，
    // 排除连续大面积暗色夜间地面/礁石背景。
    const Rect base_above = mapper.map_roi({Anchor::BottomCenter, -250.0, -225.0, 505.0, 30.0});
    const Rect above_roi = CoordMapper::scale_bottom_anchored_roi(
                               base_above, mapper.safe_rect().bottom(), frame.height(), mapper.vertical_scale(), 0)
                               .clamped(frame.width(), frame.height());
    if (above_roi.empty()) {
        return false;
    }

    int total = 0;
    int dark_cnt = 0;
    long long dark_luma_sum = 0;
    int light_text_cnt = 0;
    int seg_total[3] = {0, 0, 0};
    int seg_dark[3] = {0, 0, 0};
    const int seg_w = std::max(1, core_roi.w / 3);

    for (int y = core_roi.y; y < core_roi.bottom(); y += 2) {
        const std::uint8_t* row = frame.row(y);
        for (int x = core_roi.x; x < core_roi.right(); x += 2) {
            const std::uint8_t* p = row + x * sc;
            const int b = p[0];
            const int g = p[1];
            const int r = p[2];
            const int mx = std::max({b, g, r});
            const int mn = std::min({b, g, r});
            const int sat = mx - mn;
            const int luma = (29 * b + 150 * g + 77 * r) >> 8;
            const int seg = std::min(2, (x - core_roi.x) / seg_w);
            ++total;
            ++seg_total[seg];
            if (mx >= 6 && mx <= 98 && sat <= 36) {
                ++dark_cnt;
                ++seg_dark[seg];
                dark_luma_sum += luma;
            }
            if (luma >= 180 && mn >= 145 && sat <= 75) {
                ++light_text_cnt;
            }
        }
    }
    if (total <= 0 || dark_cnt <= 0) {
        return false;
    }
    const double dark_ratio = static_cast<double>(dark_cnt) / static_cast<double>(total);
    const double light_ratio = static_cast<double>(light_text_cnt) / static_cast<double>(total);
    if (dark_ratio < 0.62 || light_text_cnt < 12 || light_ratio < 0.005 || light_ratio > 0.35) {
        return false;
    }
    for (int s = 0; s < 3; ++s) {
        if (seg_total[s] <= 0 ||
            static_cast<double>(seg_dark[s]) / static_cast<double>(seg_total[s]) < 0.55) {
            return false;
        }
    }

    int above_total = 0;
    long long above_luma_sum = 0;
    for (int y = above_roi.y; y < above_roi.bottom(); y += 2) {
        const std::uint8_t* row = frame.row(y);
        for (int x = above_roi.x; x < above_roi.right(); x += 2) {
            const std::uint8_t* p = row + x * sc;
            const int luma =
                (29 * static_cast<int>(p[0]) + 150 * static_cast<int>(p[1]) + 77 * static_cast<int>(p[2])) >> 8;
            above_luma_sum += luma;
            ++above_total;
        }
    }
    if (above_total <= 0) {
        return false;
    }
    const double box_dark_luma_mean = static_cast<double>(dark_luma_sum) / static_cast<double>(dark_cnt);
    const double above_luma_mean = static_cast<double>(above_luma_sum) / static_cast<double>(above_total);
    return (above_luma_mean - box_dark_luma_mean) >= 18.0;
}

std::vector<Rect> DialogueDetector::find_choice_pills(const ImageView& frame, const CoordMapper& mapper) {
    std::vector<Rect> out;
    if (frame.empty() || frame.channels() < 3) {
        return out;
    }
    const Rect roi = mapper.roi("dialogue_choice").clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return out;
    }
    const double s = std::max(0.25, mapper.scale());
    const double v = mapper.vertical_scale();
    const int min_w = std::max(32, static_cast<int>(std::lround(96.0 * s)));
    const int max_w = std::max(min_w + 16, static_cast<int>(std::lround(400.0 * s)));
    const int min_h = std::max(12, static_cast<int>(std::lround(30.0 * s * v)));
    const int max_h = std::max(min_h + 4, static_cast<int>(std::lround(76.0 * s * v)));
    const int min_area = std::max(300, static_cast<int>(std::lround(1800.0 * s * s * v)));
    const int min_bridge_row_px = std::max(12, static_cast<int>(std::lround(32.0 * s)));

    // 显式排除右下角抛竿/疾跑/工具轮盘/快捷食槽圆钮热区（经 mapper 锚点与 scale 缩放，兼容 16:9 / 20:9 / 安全区）。
    std::vector<Rect> action_exclusions;
    action_exclusions.reserve(4);
    auto add_action_exclusion = [&](std::string_view slot, double radius_720) {
        if (!mapper.has_point(slot)) return;
        const Point c = mapper.point(slot);
        const int r = std::max(8, static_cast<int>(std::ceil(radius_720 * s)));
        const Rect ex = Rect{c.x - r, c.y - r, r * 2, r * 2}.clamped(frame.width(), frame.height());
        if (!ex.empty()) {
            action_exclusions.push_back(ex);
        }
    };
    add_action_exclusion("cast_button", 104.0);
    add_action_exclusion("sprint_button", 66.0);
    add_action_exclusion("tool_wheel", 60.0);
    add_action_exclusion("eat_button", 58.0);

    const ImageView crop = frame.subview(roi);
    const int cw = crop.width();
    const int ch = crop.height();
    const int sc = crop.channels();
    std::vector<Rect> local_exclusions;
    local_exclusions.reserve(action_exclusions.size());
    for (const Rect& ex : action_exclusions) {
        const int lx0 = std::max(0, ex.x - roi.x);
        const int ly0 = std::max(0, ex.y - roi.y);
        const int lx1 = std::min(cw, ex.right() - roi.x);
        const int ly1 = std::min(ch, ex.bottom() - roi.y);
        if (lx1 > lx0 && ly1 > ly0) {
            local_exclusions.push_back({lx0, ly0, lx1 - lx0, ly1 - ly0});
        }
    }

    Image gold_mask(cw, ch, 1, 0);
    Image charcoal_mask(cw, ch, 1, 0);
    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* row = crop.row(y);
        std::uint8_t* gr = gold_mask.row(y);
        std::uint8_t* cr = charcoal_mask.row(y);
        for (int x = 0; x < cw; ++x) {
            bool excluded = false;
            for (const Rect& lex : local_exclusions) {
                if (x >= lex.x && x < lex.right() && y >= lex.y && y < lex.bottom()) {
                    excluded = true;
                    break;
                }
            }
            if (excluded) continue;
            const int b = row[x * sc + 0];
            const int g = row[x * sc + 1];
            const int r = row[x * sc + 2];
            // 金色任务胶囊使用 ±4 紧容差，避免与身后 3D 黄色木门等场景粘连。
            if (std::abs(b - 106) <= 4 && std::abs(g - 211) <= 4 && std::abs(r - 244) <= 4) {
                gr[x] = 255;
            }
            // 炭黑普通胶囊收紧为 ±5，避免暗色商店室内背景与堆叠胶囊粘连。
            if (std::abs(b - 42) <= 5 && std::abs(g - 46) <= 5 && std::abs(r - 53) <= 5) {
                cr[x] = 255;
            }
        }
    }

    auto is_valid_pill_geom = [&](int bw, int bh, int area) -> bool {
        if (bw < min_w || bw > max_w || bh < min_h || bh > max_h || area < min_area) {
            return false;
        }
        const double fill = static_cast<double>(area) / static_cast<double>(bw * bh);
        const double aspect = static_cast<double>(bw) / static_cast<double>(bh);
        return fill >= 0.55 && aspect >= 1.8 && aspect <= 12.0;
    };

    auto hits_action_exclusion = [&](const Rect& full_box) -> bool {
        const Point center = full_box.center();
        const int box_area = std::max(1, full_box.w * full_box.h);
        for (const Rect& ex : action_exclusions) {
            if (center.x >= ex.x && center.x < ex.right() && center.y >= ex.y && center.y < ex.bottom()) {
                return true;
            }
            const int ix0 = std::max(full_box.x, ex.x);
            const int iy0 = std::max(full_box.y, ex.y);
            const int ix1 = std::min(full_box.right(), ex.right());
            const int iy1 = std::min(full_box.bottom(), ex.bottom());
            if (ix1 > ix0 && iy1 > iy0) {
                const int inter_area = (ix1 - ix0) * (iy1 - iy0);
                if (static_cast<double>(inter_area) / static_cast<double>(box_area) >= 0.25) {
                    return true;
                }
            }
        }
        return false;
    };

    // 窄桥行裁剪 + 二次连通域拆分：将暗背景 3D 阴影窄带粘连在一起的多条选项胶囊干净切分。
    auto extract_pill_boxes = [&](const Image& mask) -> std::vector<Rect> {
        std::vector<Rect> boxes;
        const int mw = mask.width();
        const int mh = mask.height();
        std::vector<int> labels(static_cast<std::size_t>(mw * mh), 0);
        std::vector<Point> q;
        q.reserve(1024);
        static constexpr int kDx8[8] = {-1, 0, 1, -1, 1, -1, 0, 1};
        static constexpr int kDy8[8] = {-1, -1, -1, 0, 0, 1, 1, 1};
        int cur_lbl = 0;

        for (int sy = 0; sy < mh; ++sy) {
            const std::uint8_t* mrow = mask.row(sy);
            for (int sx = 0; sx < mw; ++sx) {
                const std::size_t sidx = static_cast<std::size_t>(sy * mw + sx);
                if (mrow[sx] == 0 || labels[sidx] != 0) continue;
                ++cur_lbl;
                q.clear();
                q.push_back({sx, sy});
                labels[sidx] = cur_lbl;
                int x0 = sx, x1 = sx, y0 = sy, y1 = sy;
                for (std::size_t head = 0; head < q.size(); ++head) {
                    const Point p = q[head];
                    x0 = std::min(x0, p.x);
                    x1 = std::max(x1, p.x);
                    y0 = std::min(y0, p.y);
                    y1 = std::max(y1, p.y);
                    for (int d = 0; d < 8; ++d) {
                        const int nx = p.x + kDx8[d];
                        const int ny = p.y + kDy8[d];
                        if (nx < 0 || ny < 0 || nx >= mw || ny >= mh) continue;
                        const std::size_t nidx = static_cast<std::size_t>(ny * mw + nx);
                        if (mask.row(ny)[nx] != 0 && labels[nidx] == 0) {
                            labels[nidx] = cur_lbl;
                            q.push_back({nx, ny});
                        }
                    }
                }
                const int bw = x1 - x0 + 1;
                const int bh = y1 - y0 + 1;
                const int area = static_cast<int>(q.size());
                if (bw < min_w) continue;
                if (is_valid_pill_geom(bw, bh, area)) {
                    boxes.push_back({x0, y0, bw, bh});
                    continue;
                }
                const double fill = static_cast<double>(area) / static_cast<double>(bw * bh);
                if (bh > max_h || fill < 0.55) {
                    std::vector<int> row_counts(static_cast<std::size_t>(bh), 0);
                    for (const Point& p : q) {
                        ++row_counts[static_cast<std::size_t>(p.y - y0)];
                    }
                    bool has_thin = false;
                    for (int cnt : row_counts) {
                        if (cnt < min_bridge_row_px) {
                            has_thin = true;
                            break;
                        }
                    }
                    if (!has_thin) continue;
                    Image pruned(bw, bh, 1, 0);
                    for (const Point& p : q) {
                        const int ry = p.y - y0;
                        if (row_counts[static_cast<std::size_t>(ry)] >= min_bridge_row_px) {
                            pruned.row(ry)[p.x - x0] = 255;
                        }
                    }
                    for (const auto& sub : connected_components(pruned.view())) {
                        if (is_valid_pill_geom(sub.w, sub.h, sub.area)) {
                            boxes.push_back({x0 + sub.x, y0 + sub.y, sub.w, sub.h});
                        }
                    }
                }
            }
        }
        return boxes;
    };

    struct PillItem {
        int priority; // 0 = 金色任务胶囊，1 = 炭黑普通胶囊
        Rect box;
    };
    std::vector<PillItem> found;

    for (const auto& st : extract_pill_boxes(gold_mask)) {
        const Rect full_box{roi.x + st.x, roi.y + st.y, st.w, st.h};
        if (hits_action_exclusion(full_box)) continue;
        int dark_cnt = 0;
        for (int y = st.y; y < st.y + st.h; ++y) {
            const std::uint8_t* row = crop.row(y);
            for (int x = st.x; x < st.x + st.w; ++x) {
                const std::uint8_t* p = row + x * sc;
                if (p[0] < 120 && p[1] < 120 && p[2] < 130) {
                    ++dark_cnt;
                }
            }
        }
        if (static_cast<double>(dark_cnt) / static_cast<double>(st.w * st.h) >= 0.015) {
            found.push_back({0, full_box});
        }
    }

    for (const auto& st : extract_pill_boxes(charcoal_mask)) {
        const Rect full_box{roi.x + st.x, roi.y + st.y, st.w, st.h};
        if (hits_action_exclusion(full_box)) continue;
        int white_cnt = 0;
        for (int y = st.y; y < st.y + st.h; ++y) {
            const std::uint8_t* row = crop.row(y);
            for (int x = st.x; x < st.x + st.w; ++x) {
                const std::uint8_t* p = row + x * sc;
                if (p[0] > 190 && p[1] > 190 && p[2] > 190) {
                    ++white_cnt;
                }
            }
        }
        if (static_cast<double>(white_cnt) / static_cast<double>(st.w * st.h) >= 0.015) {
            found.push_back({1, full_box});
        }
    }

    std::sort(found.begin(), found.end(), [](const PillItem& a, const PillItem& b) {
        return std::tie(a.priority, a.box.y) < std::tie(b.priority, b.box.y);
    });
    out.reserve(found.size());
    for (const auto& item : found) {
        out.push_back(item.box);
    }
    return out;
}

bool DialogueDetector::has_waiting_dots(const ImageView& frame, const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) {
        return false;
    }
    const double s = std::max(0.25, mapper.scale());
    const double v = mapper.vertical_scale();
    const Rect geom_roi = mapper.bottom_anchored_roi("dialogue_dots_geom", 3).clamped(frame.width(), frame.height());
    if (!geom_roi.empty()) {
        const ImageView crop = frame.subview(geom_roi);
        const int sc = crop.channels();
        Image diff_mask(crop.width(), crop.height(), 1, 0);
        for (int y = 0; y < crop.height(); ++y) {
            const std::uint8_t* row = crop.row(y);
            std::uint8_t* mrow = diff_mask.row(y);
            for (int x = 0; x < crop.width(); ++x) {
                const int b = row[x * sc + 0];
                const int g = row[x * sc + 1];
                const int r = row[x * sc + 2];
                const int d = std::max({std::abs(b - 212), std::abs(g - 234), std::abs(r - 236)});
                if (d > 25) {
                    mrow[x] = 255;
                }
            }
        }
        const int min_dw = std::max(3, static_cast<int>(std::lround(8.0 * s)));
        const int max_dw = std::max(min_dw, static_cast<int>(std::lround(18.0 * s)));
        const int min_dh = std::max(3, static_cast<int>(std::lround(8.0 * s * v)));
        const int max_dh = std::max(min_dh + 2, static_cast<int>(std::lround(18.0 * s * v)));
        const int min_area = std::max(10, static_cast<int>(std::lround(50.0 * s * s * v)));
        const int max_dy = std::max(2, static_cast<int>(std::lround(4.0 * s * v)));

        std::vector<int> ys;
        for (const auto& st : connected_components(diff_mask.view())) {
            if (st.w >= min_dw && st.w <= max_dw && st.h >= min_dh && st.h <= max_dh && st.area >= min_area) {
                ys.push_back(st.y);
            }
        }
        if (ys.size() >= 3) {
            const auto [mn, mx] = std::minmax_element(ys.begin(), ys.end());
            if ((*mx - *mn) <= max_dy) {
                return true;
            }
        }
    }

    const Rect dots_roi = mapper.bottom_anchored_roi("dialogue_dots", 4).clamped(frame.width(), frame.height());
    if (!dots_roi.empty()) {
        const ImageView crop = frame.subview(dots_roi);
        for (const auto& tpl : dots_templates_) {
            const auto [sq, cc] = match_masked_scaled(crop, tpl, s, v);
            if (sq >= kDotsSqThreshold && cc >= kDotsCcThreshold) {
                return true;
            }
        }
    }
    return false;
}

std::optional<DialogueHit> DialogueDetector::detect(const ImageView& frame,
                                                    const CoordMapper& mapper) const {
    if (frame.empty() || frame.channels() < 3) {
        return std::nullopt;
    }
    if (!has_cream_bubble_body(frame, mapper)) {
        return std::nullopt;
    }

    const double s = std::max(0.25, mapper.scale());
    const double v = mapper.vertical_scale();
    double quote_sq = 1.0;
    double quote_cc = 1.0;
    if (!quote_template_.bgr.empty()) {
        const Rect qroi = mapper.bottom_anchored_roi("bubble_quote", 4).clamped(frame.width(), frame.height());
        const auto [sq, cc] = match_masked_scaled(frame.subview(qroi), quote_template_, s, v);
        if (sq < kQuoteSqThreshold || cc < kQuoteCcThreshold) {
            return std::nullopt;
        }
        quote_sq = sq;
        quote_cc = cc;
    }

    const auto pills = find_choice_pills(frame, mapper);
    if (!pills.empty()) {
        DialogueHit hit{};
        hit.kind = DialogueKind::Choice;
        hit.label = "choice_" + std::to_string(pills.size());
        hit.sq_score = 1.0;
        hit.cc_score = 1.0;
        hit.box = pills.front();
        hit.choice_boxes = pills;
        return hit;
    }

    // 三点等待波浪 `○ ○ ○` 表示剧情等待/动画演出，无法加速跳过，直接返回 nullopt 暂停。
    if (has_waiting_dots(frame, mapper)) {
        return std::nullopt;
    }

    const Rect aroi = mapper.bottom_anchored_roi("dialogue_arrow", 4).clamped(frame.width(), frame.height());
    if (!aroi.empty() && !arrow_templates_.empty()) {
        const ImageView acrop = frame.subview(aroi);
        std::optional<DialogueHit> best_arrow;
        for (const auto& tpl : arrow_templates_) {
            const auto [sq, cc] = match_masked_scaled(acrop, tpl, s, v);
            if (sq >= kArrowSqThreshold && cc >= kArrowCcThreshold) {
                DialogueHit cand{DialogueKind::Teardrop, tpl.name, sq, cc, aroi, {}};
                if (!best_arrow.has_value() ||
                    std::tie(cand.cc_score, cand.sq_score) >
                        std::tie(best_arrow->cc_score, best_arrow->sq_score)) {
                    best_arrow = std::move(cand);
                }
            }
        }
        if (best_arrow.has_value()) {
            return best_arrow;
        }
    }

    DialogueHit typing{};
    typing.kind = DialogueKind::Typing;
    typing.label = "typing";
    typing.sq_score = quote_sq;
    typing.cc_score = quote_cc;
    typing.box = mapper.bottom_anchored_roi("bubble_interior", 0).clamped(frame.width(), frame.height());
    return typing;
}

// ---- #333 对话关窗 150ms 防回弹与缩放无关墨迹签名 ----

BubbleInkSignature DialogueDetector::compute_bubble_ink_signature(const ImageView& frame,
                                                                  const CoordMapper& mapper) {
    BubbleInkSignature sig{};
    if (frame.empty() || frame.channels() < 3) {
        return sig;
    }
    const Rect roi = mapper.bottom_anchored_roi("bubble_interior", 0).clamped(frame.width(), frame.height());
    if (roi.w < 16 || roi.h < 8) {
        return sig;
    }

    const ImageView crop = frame.subview(roi);
    const int cw = crop.width();
    const int ch = crop.height();
    const int sc = crop.channels();

    // 以 4x4 步长采样计算气泡底色 BGR 中位数，自动抵抗关窗淡出透明度变化。
    std::vector<double> sb;
    std::vector<double> sg;
    std::vector<double> sr;
    sb.reserve(static_cast<std::size_t>((cw / 4 + 1) * (ch / 4 + 1)));
    sg.reserve(sb.capacity());
    sr.reserve(sb.capacity());
    for (int y = 0; y < ch; y += 4) {
        const std::uint8_t* row = crop.row(y);
        for (int x = 0; x < cw; x += 4) {
            const std::uint8_t* p = row + x * sc;
            sb.push_back(static_cast<double>(p[0]));
            sg.push_back(static_cast<double>(p[1]));
            sr.push_back(static_cast<double>(p[2]));
        }
    }
    const int bg_b = static_cast<int>(std::lround(median(std::move(sb))));
    const int bg_g = static_cast<int>(std::lround(median(std::move(sg))));
    const int bg_r = static_cast<int>(std::lround(median(std::move(sr))));

    Image ink_img(cw, ch, 1, 0);
    int ink_peak = 0;
    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* row = crop.row(y);
        std::uint8_t* irow = ink_img.row(y);
        for (int x = 0; x < cw; ++x) {
            const std::uint8_t* p = row + x * sc;
            const int dev = std::max({std::abs(static_cast<int>(p[0]) - bg_b),
                                      std::abs(static_cast<int>(p[1]) - bg_g),
                                      std::abs(static_cast<int>(p[2]) - bg_r)});
            const int clean = std::max(0, dev - 30);
            irow[x] = static_cast<std::uint8_t>(std::min(255, clean));
            if (clean > ink_peak) {
                ink_peak = clean;
            }
        }
    }

    const Image small = resize(ink_img.view(), BubbleInkSignature::kGridW, BubbleInkSignature::kGridH, InterpMode::Area);
    int small_peak = 0;
    for (int y = 0; y < small.height(); ++y) {
        const std::uint8_t* row = small.row(y);
        for (int x = 0; x < small.width(); ++x) {
            if (row[x] > small_peak) small_peak = row[x];
        }
    }
    if (small_peak >= 2) {
        const double inv_peak = 255.0 / static_cast<double>(small_peak);
        for (int y = 0; y < BubbleInkSignature::kGridH; ++y) {
            const std::uint8_t* row = small.row(y);
            for (int x = 0; x < BubbleInkSignature::kGridW; ++x) {
                const int norm_v = static_cast<int>(std::lround(static_cast<double>(row[x]) * inv_peak));
                sig.grid[static_cast<std::size_t>(y * BubbleInkSignature::kGridW + x)] =
                    static_cast<std::uint8_t>(std::clamp(norm_v, 0, 255));
            }
        }
    }
    sig.valid = true;

    // 紧致文本包围盒归一化向量：抑制关窗弹性缩放（约 2–4% zoom + 1–4px 抖动）造成的伪文本变化。
    if (ink_peak >= 12) {
        const int thr = std::max(10, static_cast<int>(std::lround(static_cast<double>(ink_peak) * 0.15)));
        int x0 = cw, x1 = -1, y0 = ch, y1 = -1;
        int nz = 0;
        for (int y = 0; y < ch; ++y) {
            const std::uint8_t* row = ink_img.row(y);
            for (int x = 0; x < cw; ++x) {
                if (static_cast<int>(row[x]) >= thr) {
                    x0 = std::min(x0, x);
                    x1 = std::max(x1, x);
                    y0 = std::min(y0, y);
                    y1 = std::max(y1, y);
                    ++nz;
                }
            }
        }
        if (nz >= 12 && x1 >= x0 && y1 >= y0) {
            sig.bbox_w = x1 - x0 + 1;
            sig.bbox_h = y1 - y0 + 1;
            const ImageView patch = ink_img.subview({x0, y0, sig.bbox_w, sig.bbox_h});
            const Image vec_img = resize(patch, BubbleInkSignature::kBboxW, BubbleInkSignature::kBboxH, InterpMode::Area);
            double sum = 0.0;
            constexpr std::size_t kN = static_cast<std::size_t>(BubbleInkSignature::kBboxW * BubbleInkSignature::kBboxH);
            for (int y = 0; y < BubbleInkSignature::kBboxH; ++y) {
                const std::uint8_t* row = vec_img.row(y);
                for (int x = 0; x < BubbleInkSignature::kBboxW; ++x) {
                    const float fv = static_cast<float>(row[x]);
                    sig.bbox_vec[static_cast<std::size_t>(y * BubbleInkSignature::kBboxW + x)] = fv;
                    sum += static_cast<double>(fv);
                }
            }
            const float mean_v = static_cast<float>(sum / static_cast<double>(kN));
            double sq_norm = 0.0;
            for (float& v : sig.bbox_vec) {
                v -= mean_v;
                sq_norm += static_cast<double>(v) * static_cast<double>(v);
            }
            const double norm = std::sqrt(sq_norm);
            if (norm > 1e-5) {
                const float inv_n = static_cast<float>(1.0 / norm);
                for (float& v : sig.bbox_vec) {
                    v *= inv_n;
                }
                sig.has_bbox_vec = true;
            }
        }
    }
    return sig;
}

bool DialogueDetector::bubble_ink_changed(const BubbleInkSignature& prev,
                                          const BubbleInkSignature& curr) noexcept {
    if (!prev.valid || !curr.valid) {
        return true;
    }
    double diff_sum = 0.0;
    int strong_cells = 0;
    for (std::size_t i = 0; i < prev.grid.size(); ++i) {
        const int d = std::abs(static_cast<int>(prev.grid[i]) - static_cast<int>(curr.grid[i]));
        diff_sum += static_cast<double>(d);
        if (d >= 12) {
            ++strong_cells;
        }
    }
    const double mean_diff = diff_sum / static_cast<double>(prev.grid.size());
    if (mean_diff < 3.5 && strong_cells < 6) {
        return false;
    }
    if (prev.has_bbox_vec && curr.has_bbox_vec && prev.bbox_w > 0 && prev.bbox_h > 0) {
        const double sx = static_cast<double>(curr.bbox_w) / static_cast<double>(prev.bbox_w);
        const double sy = static_cast<double>(curr.bbox_h) / static_cast<double>(prev.bbox_h);
        if (sx >= 0.92 && sx <= 1.08 && sy >= 0.92 && sy <= 1.08 && std::abs(sx - sy) <= 0.05) {
            double dot = 0.0;
            for (std::size_t i = 0; i < prev.bbox_vec.size(); ++i) {
                dot += static_cast<double>(prev.bbox_vec[i]) * static_cast<double>(curr.bbox_vec[i]);
            }
            if (dot >= 0.95) {
                return false;
            }
        }
    }
    return true;
}

void DialogueReboundGuard::on_bubble_visible(double /*now_s*/) noexcept {
    // 只要观测到气泡可见（含玩家手点对话或选项暂停态），即标记活跃以便关窗瞬间启动 150ms 防回弹窗。
    was_active_ = true;
    absent_since_s_ = -1e9;
}

void DialogueReboundGuard::on_bubble_absent(double now_s) noexcept {
    if (was_active_) {
        was_active_ = false;
        closing_since_s_ = now_s;
        absent_since_s_ = now_s;
        exit_latched_ = true;
        return;
    }
    if (absent_since_s_ < -1e8) {
        absent_since_s_ = now_s;
    }
    if ((now_s - absent_since_s_) >= kClearResetGraceS) {
        exit_latched_ = false;
        has_last_advance_ = false;
        has_waiting_dots_ = false;
        last_advance_sig_ = {};
        waiting_dots_sig_ = {};
    }
}

void DialogueReboundGuard::on_waiting_dots(double now_s, const BubbleInkSignature& sig) noexcept {
    was_active_ = true;
    absent_since_s_ = -1e9;
    exit_latched_ = false;
    has_waiting_dots_ = sig.valid;
    waiting_dots_s_ = now_s;
    waiting_dots_sig_ = sig;
}

bool DialogueReboundGuard::in_close_rebound_window(double now_s) const noexcept {
    return (closing_since_s_ > -1e8) && ((now_s - closing_since_s_) >= 0.0) &&
           ((now_s - closing_since_s_) < kCloseReboundGuardS);
}

bool DialogueReboundGuard::should_block_advance(DialogueKind kind,
                                                double now_s,
                                                const BubbleInkSignature& sig) const noexcept {
    // #333 核心硬保护：关窗后的 150ms 防回弹窗口内，无论何种残影/回弹均禁止重触发点击。
    if (in_close_rebound_window(now_s)) {
        return true;
    }
    if (kind == DialogueKind::Typing) {
        // 1. 关窗弹性回弹锁存（有界 kSameTypingGuardS，绝不无界死锁）。
        if (exit_latched_ && closing_since_s_ > -1e8 &&
            (now_s - closing_since_s_) < kSameTypingGuardS) {
            if (!has_last_advance_ || !DialogueDetector::bubble_ink_changed(last_advance_sig_, sig)) {
                return true;
            }
        }
        // 2. 三点波浪刚结束时的极短切页保护（<= 250ms），超时自动放行防泪滴漏检时永久卡死。
        if (has_waiting_dots_ && (now_s - waiting_dots_s_) >= 0.0 &&
            (now_s - waiting_dots_s_) < kWaitingDotsGraceS &&
            !DialogueDetector::bubble_ink_changed(waiting_dots_sig_, sig)) {
            return true;
        }
        // 3. 同句 Typing 防抖有界上限（<= 850ms），避免游戏吞点击或淡入期导致永久死锁。
        if (has_last_advance_ && (now_s - last_advance_s_) >= 0.0 &&
            (now_s - last_advance_s_) < kSameTypingGuardS &&
            !DialogueDetector::bubble_ink_changed(last_advance_sig_, sig)) {
            return true;
        }
    } else if (kind == DialogueKind::Teardrop) {
        if (has_last_advance_ && last_advance_kind_ == DialogueKind::Teardrop &&
            (now_s - last_advance_s_) >= 0.0 &&
            (now_s - last_advance_s_) < kSameTeardropGuardS &&
            !DialogueDetector::bubble_ink_changed(last_advance_sig_, sig)) {
            return true;
        }
    }
    return false;
}

void DialogueReboundGuard::on_advanced(DialogueKind kind,
                                       double now_s,
                                       const BubbleInkSignature& sig) noexcept {
    was_active_ = true;
    absent_since_s_ = -1e9;
    exit_latched_ = false;
    has_waiting_dots_ = false;
    has_last_advance_ = true;
    last_advance_kind_ = kind;
    last_advance_s_ = now_s;
    last_advance_sig_ = sig;
}

void DialogueReboundGuard::reset() noexcept {
    was_active_ = false;
    exit_latched_ = false;
    has_last_advance_ = false;
    has_waiting_dots_ = false;
    last_advance_kind_ = DialogueKind::Typing;
    last_advance_s_ = -1e9;
    waiting_dots_s_ = -1e9;
    closing_since_s_ = -1e9;
    absent_since_s_ = -1e9;
    last_advance_sig_ = {};
    waiting_dots_sig_ = {};
}

// ---- #224/#300 防误点敏感/功能对话选项黑名单 ----

const std::vector<std::string_view>& default_dialogue_choice_blacklist() {
    static const std::vector<std::string_view> kList = {
        "星海旅行", "去星空街市", "星空街市", "前往", "传送",
        "聊一聊", "找你聊天", "闲聊", "送礼", "赠送",
        "友邻服饰", "换装", "搬家", "迁居",
        "商店", "购买", "出售", "买卖", "消费", "充值", "消耗",
        "没什么事", "没事", "再见", "下次再聊", "退出", "离开",
        "取消", "返回", "删除", "丢弃", "重置", "解散",
    };
    return kList;
}

std::string normalize_dialogue_choice_text(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' ||
            c == ':' || c == ',' || c == '.' || c == '!' || c == '?' || c == '~') {
            continue;
        }
        // 剥离常见 UTF-8 标点（·•：，。！？～…）。
        if (i + 1 < text.size()) {
            const auto sv2 = text.substr(i, 2);
            if (sv2 == "·") {
                i += 1;
                continue;
            }
        }
        if (i + 2 < text.size()) {
            const auto sv3 = text.substr(i, 3);
            if (sv3 == "•" || sv3 == "：" || sv3 == "，" || sv3 == "。" ||
                sv3 == "！" || sv3 == "？" || sv3 == "～" || sv3 == "…") {
                i += 2;
                continue;
            }
        }
        out.push_back(static_cast<char>(c));
    }
    return out;
}

std::vector<std::string> parse_dialogue_choice_keywords(std::string_view raw) {
    std::vector<std::string> out;
    std::string cur;
    auto flush = [&]() {
        std::string norm = normalize_dialogue_choice_text(cur);
        cur.clear();
        if (norm.empty()) return;
        for (const auto& existing : out) {
            if (existing == norm) return;
        }
        out.push_back(std::move(norm));
    };
    for (std::size_t i = 0; i < raw.size(); ++i) {
        const char c = raw[i];
        if (c == ',' || c == ';' || c == '|' || c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            flush();
            continue;
        }
        if (i + 2 < raw.size()) {
            const auto sv3 = raw.substr(i, 3);
            if (sv3 == "，" || sv3 == "、" || sv3 == "；") {
                flush();
                i += 2;
                continue;
            }
        }
        cur.push_back(c);
    }
    flush();
    return out;
}

std::vector<std::string> build_dialogue_choice_blacklist(bool skip_npc_menu,
                                                         std::string_view custom_raw) {
    std::vector<std::string> out;
    auto add_unique = [&](std::string_view raw_kw) {
        std::string norm = normalize_dialogue_choice_text(raw_kw);
        if (norm.empty()) return;
        for (const auto& existing : out) {
            if (existing == norm) return;
        }
        out.push_back(std::move(norm));
    };
    if (skip_npc_menu) {
        for (std::string_view kw : default_dialogue_choice_blacklist()) {
            add_unique(kw);
        }
    }
    for (const auto& kw : parse_dialogue_choice_keywords(custom_raw)) {
        add_unique(kw);
    }
    return out;
}

std::optional<std::string> match_dialogue_choice_blacklist(const std::vector<std::string>& texts,
                                                           const std::vector<std::string>& blacklist) {
    if (blacklist.empty()) {
        return std::nullopt;
    }
    std::vector<std::pair<std::string, std::string>> rules;
    rules.reserve(blacklist.size());
    for (const auto& kw : blacklist) {
        std::string nkw = normalize_dialogue_choice_text(kw);
        if (!nkw.empty()) {
            rules.emplace_back(std::move(nkw), kw);
        }
    }
    if (rules.empty()) {
        return std::nullopt;
    }
    for (const auto& text : texts) {
        const std::string norm = normalize_dialogue_choice_text(text);
        if (norm.empty()) continue;
        for (const auto& [nkw, raw] : rules) {
            if (norm.find(nkw) != std::string::npos) {
                return raw;
            }
        }
    }
    return std::nullopt;
}

Rect dialogue_choice_menu_roi(const std::vector<Rect>& choice_boxes,
                              const Rect& fallback,
                              int frame_w,
                              int frame_h,
                              int pad) {
    int x0 = frame_w;
    int y0 = frame_h;
    int x1 = 0;
    int y1 = 0;
    bool any = false;
    for (const auto& b : choice_boxes) {
        if (b.w <= 0 || b.h <= 0) continue;
        x0 = std::min(x0, b.x);
        y0 = std::min(y0, b.y);
        x1 = std::max(x1, b.right());
        y1 = std::max(y1, b.bottom());
        any = true;
    }
    if (!any) {
        return fallback.clamped(frame_w, frame_h);
    }
    const int rx0 = std::max(0, x0 - pad);
    const int ry0 = std::max(0, y0 - pad);
    const int rx1 = std::min(frame_w, x1 + pad);
    const int ry1 = std::min(frame_h, y1 + pad);
    if (rx1 <= rx0 || ry1 <= ry0) {
        return fallback.clamped(frame_w, frame_h);
    }
    return Rect{rx0, ry0, rx1 - rx0, ry1 - ry0};
}

bool dialogue_choice_boxes_settled(const std::vector<Rect>& prev_boxes,
                                   const std::vector<Rect>& curr_boxes,
                                   int tol) {
    if (prev_boxes.empty() || prev_boxes.size() != curr_boxes.size()) {
        return false;
    }
    for (std::size_t i = 0; i < prev_boxes.size(); ++i) {
        const auto& a = prev_boxes[i];
        const auto& b = curr_boxes[i];
        if (std::abs(a.x - b.x) > tol || std::abs(a.y - b.y) > tol ||
            std::abs(a.w - b.w) > tol || std::abs(a.h - b.h) > tol) {
            return false;
        }
    }
    return true;
}

} // namespace petit
