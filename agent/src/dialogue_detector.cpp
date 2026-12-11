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
    const int min_w = std::max(24, static_cast<int>(std::lround(85.0 * s)));
    const int min_h = std::max(10, static_cast<int>(std::lround(30.0 * s * v)));
    const int max_h = std::max(min_h + 4, static_cast<int>(std::lround(96.0 * s * v)));
    const int min_bridge_row_px = std::max(12, static_cast<int>(std::lround(32.0 * s)));

    const ImageView crop = frame.subview(roi);
    const int cw = crop.width();
    const int ch = crop.height();
    const int sc = crop.channels();
    Image gold_mask(cw, ch, 1, 0);
    Image charcoal_mask(cw, ch, 1, 0);
    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* row = crop.row(y);
        std::uint8_t* gr = gold_mask.row(y);
        std::uint8_t* cr = charcoal_mask.row(y);
        for (int x = 0; x < cw; ++x) {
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
                const double fill = static_cast<double>(area) / static_cast<double>(bw * bh);
                if (bh >= min_h && bh <= max_h && fill >= 0.50) {
                    boxes.push_back({x0, y0, bw, bh});
                    continue;
                }
                if (bh > max_h || fill < 0.50) {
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
                        if (sub.w >= min_w && sub.h >= min_h && sub.h <= max_h &&
                            static_cast<double>(sub.area) / static_cast<double>(sub.w * sub.h) >= 0.50) {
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
            found.push_back({0, {roi.x + st.x, roi.y + st.y, st.w, st.h}});
        }
    }

    for (const auto& st : extract_pill_boxes(charcoal_mask)) {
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
            found.push_back({1, {roi.x + st.x, roi.y + st.y, st.w, st.h}});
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

} // namespace petit
