#include "petit/axe_probe.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <string_view>
#include <vector>

#include "petit/png_loader.hpp"

namespace petit {
namespace {

bool inside(Rect inner, Rect outer) {
    return !inner.empty() && !outer.empty() &&
           inner.x >= outer.x && inner.y >= outer.y &&
           static_cast<std::int64_t>(inner.x) + inner.w <= static_cast<std::int64_t>(outer.x) + outer.w &&
           static_cast<std::int64_t>(inner.y) + inner.h <= static_cast<std::int64_t>(outer.y) + outer.h;
}

Rect centered(Point center, int radius) {
    return {center.x - radius, center.y - radius, 2 * radius + 1, 2 * radius + 1};
}

std::string ascii_normalize(std::string text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = text.find_last_not_of(" \t\r\n");
    text = text.substr(first, last - first + 1);
    for (char& c : text) {
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    return text;
}

template <std::size_t N>
bool is_one_of(std::string_view text, const std::array<std::string_view, N>& values) {
    return std::ranges::find(values, text) != values.end();
}

int luma_at(const ImageView& frame, int x, int y) {
    const int cx = std::clamp(x, 0, frame.width() - 1);
    const int cy = std::clamp(y, 0, frame.height() - 1);
    const auto* p = frame.ptr(cx, cy);
    return (p[0] * 114 + p[1] * 587 + p[2] * 299) / 1000;
}

// 校验主动作钮中心亮白图标是否具有单连通且非对称的「斧柄 + 单侧宽刃」几何特征。
bool has_axe_geometry(const ImageView& glyph) {
    constexpr int n = 48;
    Image small = resize(glyph, n, n, InterpMode::Area);
    if (small.empty()) return false;
    Image mask(n, n, PixelFormat::Gray8);
    int total = 0;
    for (int y = 2; y < n - 2; ++y) {
        for (int x = 2; x < n - 2; ++x) {
            const auto* p = small.ptr(x, y);
            const int peak = std::max({p[0], p[1], p[2]});
            const int low = std::min({p[0], p[1], p[2]});
            if (low >= 188 && peak - low <= 30) {
                mask.row(y)[x] = 255;
                ++total;
            }
        }
    }
    if (total < 35 || total > 240) return false;
    std::vector<Point> seen;
    std::vector<Point> component;
    for (int y = 2; y < n - 2; ++y) {
        for (int x = 2; x < n - 2; ++x) {
            if (!mask.row(y)[x]) continue;
            seen = {{x, y}};
            mask.row(y)[x] = 0;
            for (std::size_t i = 0; i < seen.size(); ++i) {
                const Point q = seen[i];
                for (Point d : std::array{Point{0, -1}, Point{0, 1}, Point{-1, 0}, Point{1, 0}}) {
                    const Point p{q.x + d.x, q.y + d.y};
                    if (!mask.row(p.y)[p.x]) continue;
                    mask.row(p.y)[p.x] = 0;
                    seen.push_back(p);
                }
            }
            if (seen.size() > component.size()) component = seen;
        }
    }
    if (component.size() < 35 || component.size() * 5 < static_cast<std::size_t>(total) * 4) return false;
    for (const double angle : {0.0, 0.40, 0.78, 1.18, 1.57, 1.97, 2.36, 2.75}) {
        const double c = std::cos(angle);
        const double s = std::sin(angle);
        for (const double flip : {-1.0, 1.0}) {
            const auto p = [c, s, flip](Point q) { return flip * (q.x * c + q.y * s); };
            const auto a = [c, s](Point q) { return -q.x * s + q.y * c; };
            double begin = p(component.front()), end = begin;
            for (Point q : component) {
                begin = std::min(begin, p(q));
                end = std::max(end, p(q));
            }
            if (end - begin < 16 || end - begin > 38) continue;

            struct Span {
                double lo = 1000.0;
                double hi = -1000.0;
                int count = 0;
                void observe(double value) {
                    lo = std::min(lo, value);
                    hi = std::max(hi, value);
                    ++count;
                }
                double width() const { return hi - lo; }
            };
            Span shaft{}, blade{}, tip{};
            for (Point q : component) {
                const double t = (p(q) - begin) / (end - begin);
                const double v = a(q);
                if (t <= 0.18) tip.observe(v);
                if (t >= 0.18 && t <= 0.60) shaft.observe(v);
                if (t >= 0.72) blade.observe(v);
            }
            if (shaft.count < 10 || blade.count < 12 || tip.count < 4 ||
                shaft.width() > 5.5 || tip.width() > 6.5 || blade.width() < 9.0 ||
                blade.width() < shaft.width() * 2.0) continue;
            const double over_left = shaft.lo - blade.lo;
            const double over_right = blade.hi - shaft.hi;
            if (std::max(over_left, over_right) >= 5.5 && std::min(over_left, over_right) < 3.5) {
                return true;
            }
        }
    }
    return false;
}

// 缓解 [H-07]：移动端无文字纯图标主动作圆钮外环轮廓与高光校验。
// 在 cast_button 外围采样 16 个方向，要求存在环状按钮边框阶跃或高亮圆环，拒绝纯平背景上的随机白斑。
bool has_action_button_ring_signature(const ImageView& frame, Point center, double scale) {
    constexpr int kRays = 16;
    const double r_inner = 27.0 * scale;
    const double r_rim_a = 37.0 * scale;
    const double r_rim_b = 43.0 * scale;
    const double r_outer = 52.0 * scale;
    int ring_hits = 0;
    int highlight_hits = 0;
    int inner_sum = 0;
    int inner_min = 255;
    int inner_max = 0;
    for (int i = 0; i < kRays; ++i) {
        const double ang = 2.0 * std::numbers::pi * static_cast<double>(i) / static_cast<double>(kRays);
        const double cx = std::cos(ang);
        const double cy = std::sin(ang);
        const int li = luma_at(frame, center.x + static_cast<int>(std::lround(cx * r_inner)),
                               center.y + static_cast<int>(std::lround(cy * r_inner)));
        const int lr_a = luma_at(frame, center.x + static_cast<int>(std::lround(cx * r_rim_a)),
                                 center.y + static_cast<int>(std::lround(cy * r_rim_a)));
        const int lr_b = luma_at(frame, center.x + static_cast<int>(std::lround(cx * r_rim_b)),
                                 center.y + static_cast<int>(std::lround(cy * r_rim_b)));
        const int lo = luma_at(frame, center.x + static_cast<int>(std::lround(cx * r_outer)),
                               center.y + static_cast<int>(std::lround(cy * r_outer)));
        inner_sum += li;
        inner_min = std::min(inner_min, li);
        inner_max = std::max(inner_max, li);
        const int rim_peak = std::max(lr_a, lr_b);
        const int rim_edge = std::max({std::abs(lr_a - li), std::abs(lr_b - li),
                                       std::abs(lr_a - lo), std::abs(lr_b - lo)});
        if (rim_edge >= 18) ++ring_hits;
        if (rim_peak >= li + 18 && rim_peak >= 120) ++highlight_hits;
    }
    const int inner_avg = inner_sum / kRays;
    // 圆形按钮内部底色应低于亮白图标（不能是纯白高亮遮罩），且环状轮廓在大多数方向连续可辨。
    if (inner_avg > 195 || inner_max - inner_min > 130) return false;
    return ring_hits >= 11 || highlight_hits >= 10;
}

enum class CalibrationState {
    Absent,
    Matched,
    MismatchOrInvalid,
};

CalibrationState match_calibrated_axe(const TaskContext& ctx, const ImageView& glyph, double scale) {
    if (!ctx.resolver || ctx.resolver->overrides_root().empty() || scale < 0.25 || scale > 4.0) {
        return CalibrationState::Absent;
    }
    const auto path = ctx.resolver->overrides_root() / "images" / "exploration" / "axe_action_mobile_720.png";
    std::error_code ec;
    if (!std::filesystem::exists(path, ec)) {
        return CalibrationState::Absent;
    }
    std::ifstream input(path, std::ios::binary | std::ios::ate);
    if (!input) return CalibrationState::MismatchOrInvalid;
    const auto size = input.tellg();
    if (size < 33 || size > 64 * 1024) return CalibrationState::MismatchOrInvalid;
    input.seekg(0);
    std::vector<std::uint8_t> png(static_cast<std::size_t>(size));
    if (!input.read(reinterpret_cast<char*>(png.data()), size) ||
        std::string_view(reinterpret_cast<const char*>(png.data() + 12), 4) != "IHDR") {
        return CalibrationState::MismatchOrInvalid;
    }
    // 解码前校验 IHDR 尺寸，防止异常文件触发大内存分配。
    if (png[16] || png[17] || png[18] || png[20] || png[21] || png[22] ||
        png[19] < 12 || png[19] > 50 || png[23] < 12 || png[23] > 50) {
        return CalibrationState::MismatchOrInvalid;
    }
    auto decoded = decode_png_bytes(png.data(), png.size());
    if (!decoded.ok()) return CalibrationState::MismatchOrInvalid;
    const Image gray = to_gray8(decoded.value.view());
    if (patch_gray_std(gray.view()) < 22.0) return CalibrationState::MismatchOrInvalid;
    const Image capture = to_gray8(glyph);
    for (double adjust : {1.0, 0.94, 1.06}) {
        if (ctx.should_stop()) return CalibrationState::MismatchOrInvalid;
        const int w = static_cast<int>(std::lround(gray.width() * scale * adjust));
        const int h = static_cast<int>(std::lround(gray.height() * scale * adjust));
        if (w < 8 || h < 8 || w > capture.width() || h > capture.height()) continue;
        const Image templ = resize(gray.view(), w, h, InterpMode::Bilinear);
        const MatchResult match = match_template_best(capture.view(), templ.view(), MatchMethod::CCoeffNormed);
        const int dx = match.location.x + w / 2 - capture.width() / 2;
        const int dy = match.location.y + h / 2 - capture.height() / 2;
        if (match.valid && match.score >= 0.94 && std::hypot(dx, dy) <= 7.0 * scale) {
            return CalibrationState::Matched;
        }
    }
    return CalibrationState::MismatchOrInvalid;
}

} // namespace

bool route_axe_ready(TaskContext& ctx, const ImageView& frame) {
    using namespace std::literals;
    if (!ctx.mapper || frame.empty() || (frame.channels() != 3 && frame.channels() != 4) ||
        frame.stride() / frame.channels() < frame.width() ||
        ctx.mapper->frame_width() != frame.width() || ctx.mapper->frame_height() != frame.height() ||
        ctx.should_stop()) {
        return false;
    }

    const auto& mapper = *ctx.mapper;
    const Point action = mapper.point("cast_button");
    const Point wheel = mapper.point("tool_wheel");
    const Rect safe = mapper.safe_rect();
    if (!inside(centered(action, 1), safe) || !inside(centered(wheel, 1), safe)) return false;
    const double scale = mapper.scale();
    const Rect rod = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    const Rect wheel_center = centered(wheel, std::max(3, static_cast<int>(std::lround(22 * scale))));
    if (rod.empty() || !inside(wheel_center, rod)) return false;
    if (ctx.hud_probe && ctx.hud_probe->is_rod_equipped(frame, mapper)) return false;

    const Rect action_roi = centered(action, std::max(15, static_cast<int>(std::lround(62 * scale))));
    const Rect centered_glyph = centered(action, std::max(12, static_cast<int>(std::lround(35 * scale))));
    if (!inside(action_roi, safe) || !inside(action_roi, {0, 0, frame.width(), frame.height()})) return false;

    bool action_label = false;
    bool tool_label = false;
    bool any_other_text = false;
    const auto hits = ctx.ocr ? ctx.ocr->recognize(frame, action_roi) : std::vector<OcrHit>{};
    for (const OcrHit& hit : hits) {
        if (!std::isfinite(hit.score) || hit.score < 0.89 || !inside(hit.box, action_roi) ||
            hit.box.w < 6 * scale || hit.box.h < 6 * scale ||
            hit.box.w > 121 * scale || hit.box.h > 44 * scale) {
            continue;
        }
        const std::string text = ascii_normalize(hit.text);
        if (text.empty()) continue;
        if (is_one_of(text, std::array{"钓竿"sv, "魚竿"sv, "鱼竿"sv, "釣竿"sv, "抛竿"sv, "拋竿"sv,
                                      "铲子"sv, "鏟子"sv, "捕虫网"sv, "捕蟲網"sv,
                                      "fishing rod"sv, "shovel"sv, "bug net"sv, "cast line"sv})) {
            return false;
        }
        const bool is_action = is_one_of(text, std::array{"砍树"sv, "砍樹"sv, "挥斧"sv, "揮斧"sv, "伐木"sv,
                                                          "chop tree"sv, "swing axe"sv});
        const bool separate_from_glyph =
            hit.box.y >= centered_glyph.bottom() || hit.box.bottom() <= centered_glyph.y;
        const bool is_tool = separate_from_glyph &&
                             is_one_of(text, std::array{"斧头"sv, "斧頭"sv, "axe"sv});
        action_label |= is_action;
        tool_label |= is_tool;
        if (!is_action && !is_tool) {
            any_other_text = true;
        }
    }
    if (ctx.should_stop()) return false;

    const ImageView glyph = frame.subview(centered_glyph);
    if (action_label) return true;
    if (tool_label && has_axe_geometry(glyph)) return true;

    const CalibrationState cal = match_calibrated_axe(ctx, glyph, scale);
    if (cal == CalibrationState::Matched) return !ctx.should_stop();
    if (cal == CalibrationState::MismatchOrInvalid) return false;

    // 仅在无本地校准覆盖图且主动作钮为纯图标（无 OCR 文字冲突）时启用按钮轮廓 + 非对称斧头几何兜底。
    if (!any_other_text && !tool_label) {
        const Image gray_glyph = to_gray8(glyph);
        if (patch_gray_std(gray_glyph.view()) >= 18.0 &&
            has_action_button_ring_signature(frame, action, scale) &&
            has_axe_geometry(glyph)) {
            return !ctx.should_stop();
        }
    }
    return false;
}

} // namespace petit
