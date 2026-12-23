#include "petit/paving.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <span>
#include <vector>

namespace petit {
namespace {

constexpr int kUnboundedLow = -1000;
constexpr int kUnboundedHigh = 1000;

enum class LightingBand {
    Any,
    DayDusk,
    Night,
    DeepNight,
};

struct TileColorRange {
    int h_min = 0;
    int h_max = 179;
    int s_min = 0;
    int s_max = 255;
    int v_min = 0;
    int v_max = 255;
    int min_g_minus_r = kUnboundedLow;
    int max_g_minus_r = kUnboundedHigh;
    int min_b_minus_r = kUnboundedLow;
    int max_b_minus_r = kUnboundedHigh;
    int min_b_minus_g = kUnboundedLow;
    int max_b_minus_g = kUnboundedHigh;
    LightingBand lighting = LightingBand::Any;

    constexpr bool applies_to(AmbientLighting mode) const noexcept {
        switch (lighting) {
            case LightingBand::Any: return true;
            case LightingBand::DayDusk: return mode == AmbientLighting::DayDusk;
            case LightingBand::Night: return mode == AmbientLighting::Night;
            case LightingBand::DeepNight: return mode == AmbientLighting::DeepNight;
        }
        return false;
    }

    constexpr bool matches(int h, int s, int v, int b, int g, int r) const noexcept {
        const bool h_ok = (h_min <= h_max) ? (h >= h_min && h <= h_max) : (h >= h_min || h <= h_max);
        if (!h_ok || s < s_min || s > s_max || v < v_min || v > v_max) {
            return false;
        }
        const int g_minus_r = g - r;
        if (g_minus_r < min_g_minus_r || g_minus_r > max_g_minus_r) return false;
        const int b_minus_r = b - r;
        if (b_minus_r < min_b_minus_r || b_minus_r > max_b_minus_r) return false;
        const int b_minus_g = b - g;
        if (b_minus_g < min_b_minus_g || b_minus_g > max_b_minus_g) return false;
        return true;
    }
};

struct BuiltinTileStyle {
    std::string_view name;
    std::span<const TileColorRange> ranges;
    std::span<const TileColorRange> border_ranges;
    int border_attach_radius_px = 36;
    int lab_a_tol = 16;
    int lab_b_tol = 16;
    int lab_b_gate = 24;
    int lab_l_tol = 58;
    bool is_asphalt = false;
    bool allow_cool_lab_a = false;
};

// 以下 4 套内置路面颜色规则严格移植自上游 PR #470 (commit df9c0fb5, path_tile_vision.py:166-706)，
// 包含昼夜/深夜分段、BGR 通道差、近邻门控 border_ranges 与雪原黄昏白雪/暗绿河水抑制。
constexpr std::array<TileColorRange, 4> kSquareStoneRanges{{
    {0, 179, 0, 50, 70, 226, -18, 16, -32, kUnboundedHigh, kUnboundedLow, kUnboundedHigh, LightingBand::DayDusk},
    {18, 32, 36, 80, 135, 230, -16, -1, -62, kUnboundedHigh, kUnboundedLow, kUnboundedHigh, LightingBand::DayDusk},
    {100, 120, 70, 215, 36, 200, kUnboundedLow, kUnboundedHigh, 30, kUnboundedHigh, 20, kUnboundedHigh, LightingBand::Night},
    {100, 120, 70, 215, 36, 200, kUnboundedLow, kUnboundedHigh, 30, kUnboundedHigh, 20, kUnboundedHigh, LightingBand::DeepNight},
}};

constexpr std::array<TileColorRange, 3> kFanStoneRanges{{
    {36, 118, 10, 76, 92, 228, -4, kUnboundedHigh, -4, kUnboundedHigh, kUnboundedLow, kUnboundedHigh, LightingBand::Any},
    {112, 168, 18, 115, 114, 228, -22, kUnboundedHigh, kUnboundedLow, kUnboundedHigh, kUnboundedLow, kUnboundedHigh, LightingBand::Any},
    {103, 122, 35, 248, 96, 255, 10, kUnboundedHigh, kUnboundedLow, kUnboundedHigh, kUnboundedLow, kUnboundedHigh, LightingBand::Any},
}};

constexpr std::array<TileColorRange, 12> kUrbanAsphaltRanges{{
    // 深炭黑 & 雪原黄昏核心（V<=104 拒白雪，H>=108/G-R<=6 拒暗青河水）
    {108, 179, 42, 150, 22, 104, -36, 6, -20, kUnboundedHigh, -6, kUnboundedHigh, LightingBand::DayDusk},
    // 黄金时段暖紫灰柏油核心（B-R<=14 拒冷熏衣草白雪）
    {132, 179, 46, 120, 90, 158, -36, -8, -22, 14, -6, kUnboundedHigh, LightingBand::DayDusk},
    // 白天/阴天中性暗炭黑核心（V<=104 拒白灰雪地）
    {0, 179, 0, 36, 22, 104, -24, 10, -20, kUnboundedHigh, -8, kUnboundedHigh, LightingBand::DayDusk},
    // 黄昏暖色路缘回绕段（S>=24 拒浅白雪）
    {0, 22, 24, 72, 26, 138, -26, 6, -18, kUnboundedHigh, -6, kUnboundedHigh, LightingBand::DayDusk},
    // 正午橄榄炭黑核心（V>=80 拒暗绿河水 V=36..75）
    {34, 82, 10, 60, 80, 162, 3, 18, -20, 10, -28, 2, LightingBand::DayDusk},
    // 黄昏转夜暗板岩过渡桥（17:10-17:30 防丢路）
    {114, 128, 64, 120, 40, 102, -8, 6, 12, 40, 12, kUnboundedHigh, LightingBand::Night},
    // 夜晚月光深靛蓝灰柏油核心
    {105, 120, 102, 160, 52, 116, 6, 24, 38, kUnboundedHigh, 26, kUnboundedHigh, LightingBand::Night},
    // 凌晨青灰板岩核心（night / deep_night 边界双覆盖）
    {99, 106, 88, 158, 46, 162, 16, 43, 27, kUnboundedHigh, 10, kUnboundedHigh, LightingBand::Night},
    {99, 106, 88, 158, 46, 162, 16, 43, 27, kUnboundedHigh, 10, kUnboundedHigh, LightingBand::DeepNight},
    // 深夜靛蓝过渡桥
    {105, 122, 102, 170, 40, 128, -2, 26, 36, kUnboundedHigh, 24, kUnboundedHigh, LightingBand::DeepNight},
    // 深夜阴影高饱和深靛蓝核心
    {102, 116, 168, 215, 34, 114, 8, 38, 30, kUnboundedHigh, 18, kUnboundedHigh, LightingBand::DeepNight},
    // 深夜远景月光雾霭核心
    {103, 113, 140, 202, 98, 174, 24, 50, 70, kUnboundedHigh, 39, kUnboundedHigh, LightingBand::DeepNight},
}};

constexpr std::array<TileColorRange, 9> kUrbanAsphaltBorders{{
    {98, 136, 38, 96, 40, 104, -16, 10, -10, kUnboundedHigh, -6, kUnboundedHigh, LightingBand::DayDusk},
    {134, 179, 42, 95, 40, 210, -38, -10, -28, 10, -6, kUnboundedHigh, LightingBand::DayDusk},
    {0, 179, 0, 34, 40, 104, -24, 10, -18, kUnboundedHigh, -8, kUnboundedHigh, LightingBand::DayDusk},
    {0, 24, 24, 68, 45, 165, -26, 6, -18, kUnboundedHigh, -6, kUnboundedHigh, LightingBand::DayDusk},
    {34, 78, 10, 74, 80, 180, 1, 22, -32, 10, -38, 2, LightingBand::DayDusk},
    {102, 126, 55, 165, 70, 215, -4, 38, 26, kUnboundedHigh, 20, kUnboundedHigh, LightingBand::Night},
    {94, 106, 86, 162, 42, 188, 14, 44, 23, kUnboundedHigh, 4, kUnboundedHigh, LightingBand::Night},
    {102, 115, 136, 198, 52, 215, 16, 62, 45, kUnboundedHigh, 28, kUnboundedHigh, LightingBand::DeepNight},
    {94, 106, 86, 162, 42, 188, 14, 44, 23, kUnboundedHigh, 4, kUnboundedHigh, LightingBand::DeepNight},
}};

constexpr std::array<TileColorRange, 3> kRetroStreetRanges{{
    // 白天/黄昏红砖（跨 0° 回绕 H 166..12）
    {166, 12, 85, 190, 64, 235, kUnboundedLow, -38, kUnboundedLow, -26, -12, kUnboundedHigh, LightingBand::DayDusk},
    // 夜晚月光暗绛紫红砖
    {135, 176, 46, 108, 62, 140, -38, -12, -20, 18, 10, kUnboundedHigh, LightingBand::Night},
    // 深夜熏衣草紫砖
    {116, 136, 58, 98, 96, 154, -12, 6, 24, kUnboundedHigh, 24, kUnboundedHigh, LightingBand::DeepNight},
}};

constexpr std::array<TileColorRange, 3> kRetroStreetBorders{{
    {152, 16, 36, 155, 68, 232, kUnboundedLow, -22, kUnboundedLow, -12, -10, kUnboundedHigh, LightingBand::DayDusk},
    {102, 145, 55, 185, 75, 195, -18, 56, 22, kUnboundedHigh, 20, kUnboundedHigh, LightingBand::Night},
    {104, 118, 95, 155, 115, 225, 18, 56, 58, kUnboundedHigh, 32, kUnboundedHigh, LightingBand::DeepNight},
}};

constexpr std::array<BuiltinTileStyle, 4> kBuiltinStyles{{
    {"urban_asphalt", kUrbanAsphaltRanges, kUrbanAsphaltBorders, 38, 6, 12, 22, 34, true, false},
    {"retro_street", kRetroStreetRanges, kRetroStreetBorders, 38, 18, 16, 24, 64, false, false},
    {"square_stone", kSquareStoneRanges, {}, 36, 6, 10, 30, 58, false, false},
    {"fan_stone", kFanStoneRanges, {}, 36, 17, 17, 25, 58, false, true},
}};

struct ParsedConfig {
    std::array<const BuiltinTileStyle*, 4> builtins{};
    int builtin_count = 0;
    std::array<TileColorRange, 8> custom_boxes{};
    int custom_count = 0;
    bool custom = false;

    bool valid() const noexcept { return custom ? custom_count > 0 : builtin_count > 0; }
};

void skip_space(std::string_view& text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
}

bool consume(std::string_view& text, char separator) {
    skip_space(text);
    if (text.empty() || text.front() != separator) return false;
    text.remove_prefix(1);
    return true;
}

bool number(std::string_view& text, int& out, int limit) {
    skip_space(text);
    if (text.empty() || text.front() < '0' || text.front() > '9') return false;
    const char* start = text.data();
    const auto [last, ec] = std::from_chars(start, start + text.size(), out);
    if (ec != std::errc{} || out < 0 || out > limit) return false;
    text.remove_prefix(static_cast<std::size_t>(last - start));
    return true;
}

ParsedConfig parse_config(std::string_view material, std::string_view text) {
    ParsedConfig cfg{};
    if (material == "multi_road" || material == "all_builtin") {
        for (std::size_t i = 0; i < kBuiltinStyles.size(); ++i) {
            cfg.builtins[i] = &kBuiltinStyles[i];
        }
        cfg.builtin_count = static_cast<int>(kBuiltinStyles.size());
        return cfg;
    }
    for (const auto& style : kBuiltinStyles) {
        if (material == style.name) {
            cfg.builtins[0] = &style;
            cfg.builtin_count = 1;
            return cfg;
        }
    }
    if (material != "custom" || text.size() > 512) return cfg;
    cfg.custom = true;
    while (cfg.custom_count < static_cast<int>(cfg.custom_boxes.size())) {
        TileColorRange box{};
        // H 允许 h_min > h_max 实现跨 0° 红区回绕（例如 166-12）；S 和 V 严格要求下限 <= 上限。
        if (!number(text, box.h_min, 179) || !consume(text, '-') ||
            !number(text, box.h_max, 179) || !consume(text, ',') ||
            !number(text, box.s_min, 255) || !consume(text, '-') ||
            !number(text, box.s_max, 255) || !consume(text, ',') ||
            !number(text, box.v_min, 255) || !consume(text, '-') ||
            !number(text, box.v_max, 255) ||
            box.s_min > box.s_max || box.v_min > box.v_max) {
            return {};
        }
        cfg.custom_boxes[cfg.custom_count++] = box;
        skip_space(text);
        if (text.empty()) return cfg;
        if (!consume(text, ';')) return {};
    }
    return {};
}

// OpenCV uint8 Lab 约定：L ∈ [0, 255], a ∈ [0, 255] (中性=128), b ∈ [0, 255] (中性=128)。
// bgr_to_lab_pixel 输出浮点 L∈[0,100], a/b∈[-127,127]，必须显式换算以与上游标定公差对齐。
struct LabU8 {
    int l = 0;
    int a = 128;
    int b = 128;
};

LabU8 bgr_to_lab_u8(const std::uint8_t* bgr) {
    double fl = 0.0, fa = 0.0, fb = 0.0;
    bgr_to_lab_pixel(bgr[0], bgr[1], bgr[2], fl, fa, fb);
    return {
        std::clamp(static_cast<int>(std::lround(fl * 2.55)), 0, 255),
        std::clamp(static_cast<int>(std::lround(fa + 128.0)), 0, 255),
        std::clamp(static_cast<int>(std::lround(fb + 128.0)), 0, 255),
    };
}

int median_int(std::vector<int>& values) {
    const std::size_t mid = values.size() / 2;
    std::nth_element(values.begin(), values.begin() + static_cast<std::ptrdiff_t>(mid), values.end());
    return values[mid];
}

// 两遍拓扑保持细化（Zhang-Suen）：保留转弯和分叉节点，不以直线拟合替代真实拓扑。
void thin(Image& mask) {
    std::vector<Point> remove;
    bool changed = false;
    do {
        changed = false;
        for (int pass = 0; pass < 2; ++pass) {
            remove.clear();
            for (int y = 1; y < mask.height() - 1; ++y) {
                for (int x = 1; x < mask.width() - 1; ++x) {
                    if (!mask.row(y)[x]) continue;
                    const bool p[]{mask.row(y - 1)[x] != 0, mask.row(y - 1)[x + 1] != 0,
                                   mask.row(y)[x + 1] != 0, mask.row(y + 1)[x + 1] != 0,
                                   mask.row(y + 1)[x] != 0, mask.row(y + 1)[x - 1] != 0,
                                   mask.row(y)[x - 1] != 0, mask.row(y - 1)[x - 1] != 0};
                    int count = 0;
                    int transitions = 0;
                    for (int i = 0; i < 8; ++i) {
                        count += p[i];
                        transitions += !p[i] && p[(i + 1) % 8];
                    }
                    if (count < 2 || count > 6 || transitions != 1) continue;
                    if (pass == 0 ? ((p[0] && p[2] && p[4]) || (p[2] && p[4] && p[6]))
                                  : ((p[0] && p[2] && p[6]) || (p[0] && p[4] && p[6]))) continue;
                    remove.push_back({x, y});
                }
            }
            changed |= !remove.empty();
            for (Point pt : remove) mask.row(pt.y)[pt.x] = 0;
        }
    } while (changed);
}

Image match_builtin_style_on_grid(const Image& grid_bgr,
                                  const std::vector<std::array<std::uint8_t, 3>>& grid_hsv,
                                  const BuiltinTileStyle& style,
                                  Point foot,
                                  AmbientLighting lighting) {
    const int w = grid_bgr.width();
    const int h = grid_bgr.height();
    Image core(w + 2, h + 2, PixelFormat::Gray8, 0);

    int active_s_min = 255;
    int active_s_max = 0;
    bool has_active_range = false;
    for (const auto& rng : style.ranges) {
        if (!rng.applies_to(lighting)) continue;
        has_active_range = true;
        active_s_min = std::min(active_s_min, rng.s_min);
        active_s_max = std::max(active_s_max, rng.s_max);
    }
    if (!has_active_range) return core;

    const auto match_core = [&](int x, int y) {
        const auto* p = grid_bgr.ptr(x, y);
        const auto& hsv = grid_hsv[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
        for (const auto& rng : style.ranges) {
            if (rng.applies_to(lighting) && rng.matches(hsv[0], hsv[1], hsv[2], p[0], p[1], p[2])) {
                return true;
            }
        }
        return false;
    };

    // 脚下周边采样核心路面 Lab 锚点（优先采样脚下与脚后无角色躯干遮挡区，避免手机端窄路角色衣物污染/漏采；
    // 仅当脚下及后方命中不足 3 点时再补充采样脚前区域）。
    std::vector<int> anchor_l;
    std::vector<int> anchor_a;
    std::vector<int> anchor_b;
    anchor_l.reserve(32);
    anchor_a.reserve(32);
    anchor_b.reserve(32);
    auto sample_anchor = [&](int dx, int dy) {
        const int gx = foot.x - 1 + dx;
        const int gy = foot.y - 1 + dy;
        if (gx < 0 || gx >= w || gy < 0 || gy >= h) return;
        if (!match_core(gx, gy)) return;
        const LabU8 c = bgr_to_lab_u8(grid_bgr.ptr(gx, gy));
        anchor_l.push_back(c.l);
        anchor_a.push_back(c.a);
        anchor_b.push_back(c.b);
    };
    for (int dy : {0, 3, 6, 9, 12}) {
        for (int dx : {-6, -3, 0, 3, 6}) {
            sample_anchor(dx, dy);
        }
    }
    if (anchor_l.size() < 3) {
        for (int dy : {-6, -3}) {
            for (int dx : {-6, -3, 0, 3, 6}) {
                sample_anchor(dx, dy);
            }
        }
    }
    const bool has_anchor = anchor_l.size() >= 3;
    const int l_ref = has_anchor ? median_int(anchor_l) : 0;
    const int a_ref = has_anchor ? median_int(anchor_a) : 128;
    const int b_ref = has_anchor ? median_int(anchor_b) : 128;
    const int min_lab_a = style.allow_cool_lab_a ? std::min(126, a_ref - style.lab_a_tol) : 126;

    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const auto* p = grid_bgr.ptr(x, y);
            const auto& hsv = grid_hsv[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
            bool hit = match_core(x, y);
            if (has_anchor) {
                const LabU8 c = bgr_to_lab_u8(p);
                // 与上游 path_tile_vision.py:1182-1204 一致：用脚下实测 b_ref 门控跨时段误检，
                // 并做 Lab 阴影平滑扩展，同时严格排除绿植、暗绿河水与雪原黄昏白雪。
                if (hit && std::abs(c.b - b_ref) > style.lab_b_gate) {
                    hit = false;
                }
                if (!hit) {
                    const int b = p[0], g = p[1], r = p[2];
                    const int hh = hsv[0], ss = hsv[1], vv = hsv[2];
                    const bool is_green_or_water = (hh >= 35 && hh <= 102 && ss >= 115) || (g - b >= 8);
                    const bool is_asphalt_snow =
                        style.is_asphalt && vv >= 108 && ss <= 58 && (b - r >= -6) && (b - g >= 6);
                    if (!is_green_or_water && !is_asphalt_snow &&
                        std::abs(c.a - a_ref) <= style.lab_a_tol &&
                        std::abs(c.b - b_ref) <= style.lab_b_tol &&
                        std::abs(c.l - l_ref) <= style.lab_l_tol &&
                        c.a >= min_lab_a &&
                        ss >= active_s_min && ss <= std::min(255, active_s_max + 8)) {
                        hit = true;
                    }
                }
            }
            core.row(y + 1)[x + 1] = hit ? 255 : 0;
        }
    }

    if (style.border_ranges.empty()) {
        return core;
    }

    // 先清洗孤立噪点，再仅在有效核心连通域周围 border_attach_radius_px 内附着边线与路缘石。
    Image clean_core = morph_open_binary(core.view(), 3);
    clean_core = filter_components_by_area(clean_core.view(), 18);
    if (count_nonzero(clean_core.view()) == 0) {
        return core;
    }

    // 规范网格 1 格 = 3.0 逻辑像素@720P，按比例折算膨胀核尺寸。
    const int rad_grid = std::max(3, static_cast<int>(std::lround(style.border_attach_radius_px / 3.0)));
    const int kernel_size = rad_grid * 2 + 1;
    const Image near_core = dilate_binary(clean_core.view(), make_ellipse_kernel(kernel_size, kernel_size).view());
    Image combined = core.clone();
    for (int y = 0; y < h; ++y) {
        const auto* near_row = near_core.row(y + 1);
        auto* out_row = combined.row(y + 1);
        for (int x = 0; x < w; ++x) {
            if (out_row[x + 1] || !near_row[x + 1]) continue;
            const auto* p = grid_bgr.ptr(x, y);
            const auto& hsv = grid_hsv[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
            for (const auto& rng : style.border_ranges) {
                if (rng.applies_to(lighting) && rng.matches(hsv[0], hsv[1], hsv[2], p[0], p[1], p[2])) {
                    out_row[x + 1] = 255;
                    break;
                }
            }
        }
    }
    return combined;
}

} // namespace

AmbientLighting detect_ambient_lighting_mode(const ImageView& bgr) {
    if (bgr.empty() || (bgr.channels() != 3 && bgr.channels() != 4)) {
        return AmbientLighting::DayDusk;
    }
    // 均匀步长下采样统计全图环境草色/雪原色，兼容 240p..1440p 所有分辨率。
    const int step = std::max(1, std::min(bgr.width(), bgr.height()) / 180);
    int total = 0;
    int sunlit_day_grass = 0;
    int dusk_snow = 0;
    std::vector<int> grass_h;
    std::vector<int> grass_b_minus_r;

    for (int y = 0; y < bgr.height(); y += step) {
        for (int x = 0; x < bgr.width(); x += step) {
            ++total;
            const auto* p = bgr.ptr(x, y);
            const int b = p[0], g = p[1], r = p[2];
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
            if ((g - b >= 65) && (g - r >= 25) && ss >= 115 && vv >= 145 && hh >= 32 && hh <= 58) {
                ++sunlit_day_grass;
            }
            if (vv >= 115 && ss <= 58 && (b - r >= -6) && (b - r <= 32) && (g - r >= -18) && (b - g >= 6)) {
                ++dusk_snow;
            }
            if ((g - r >= 15) && (g - b >= 10) && ss >= 75 && hh >= 35 && hh <= 85) {
                grass_h.push_back(hh);
                grass_b_minus_r.push_back(b - r);
            }
        }
    }
    if (total <= 0) return AmbientLighting::DayDusk;
    if (sunlit_day_grass >= std::max(25, static_cast<int>(std::lround(0.025 * total)))) {
        return AmbientLighting::DayDusk;
    }
    // PR #470 (df9c0fb5) 雪原黄昏锚点：防止大面积白雪下少量松针/河水误切为 night。
    if (dusk_snow >= std::max(40, static_cast<int>(std::lround(0.05 * total)))) {
        return AmbientLighting::DayDusk;
    }
    const int min_grass = std::max(20, static_cast<int>(std::lround(0.002 * total)));
    if (static_cast<int>(grass_h.size()) < min_grass) {
        return AmbientLighting::DayDusk;
    }
    const int med_h = median_int(grass_h);
    const int med_b_minus_r = median_int(grass_b_minus_r);
    if (med_h >= 68 && med_b_minus_r >= 16) {
        return AmbientLighting::DeepNight;
    }
    if (med_h >= 55 && med_b_minus_r >= -10) {
        return AmbientLighting::Night;
    }
    return AmbientLighting::DayDusk;
}

bool valid_paving_config(std::string_view material, std::string_view custom_hsv) {
    return parse_config(material, custom_hsv).valid();
}

Image detect_paving(const ImageView& bgr,
                    Point feet,
                    std::string_view material,
                    std::string_view custom_hsv,
                    Image* road_mask,
                    double seed_radius_px_720) {
    const ParsedConfig cfg = parse_config(material, custom_hsv);
    if (!cfg.valid() || bgr.empty() || (bgr.channels() != 3 && bgr.channels() != 4) ||
        bgr.stride() / bgr.channels() < bgr.width() ||
        feet.x < 0 || feet.x >= bgr.width() || feet.y < 0 || feet.y >= bgr.height()) {
        if (road_mask) *road_mask = {};
        return {};
    }

    Image result(bgr.width(), bgr.height(), PixelFormat::Gray8);
    // 先暂存可选路面掩膜，避免输入视图与目标指向同一对象时提前破坏原图。
    Image surface;
    struct CommitSurface {
        Image* destination;
        Image& surface;
        ~CommitSurface() { if (destination) *destination = std::move(surface); }
    } commit_surface{road_mask, surface};

    // 统一以精确浮点 unit = min(W, H) / 240.0 定义物理裁剪范围并双线性重采样到固定 1/3@720P 规范网格：
    // 720P(unit=3.0) 与 1080P(unit=4.5) 落到完全相同的网格像素尺度，彻底消除 +11% 形态学阈值漂移 ([L-03])。
    const double unit = std::min(bgr.width(), bgr.height()) / 240.0;
    if (unit < 0.25) return result;
    const auto px = [unit](int n) { return static_cast<int>(std::lround(n * unit)); };
    const bool wide_seed = std::isfinite(seed_radius_px_720) && seed_radius_px_720 > 30.5;
    const int seed_grid_rad =
        wide_seed ? std::clamp(static_cast<int>(std::lround(seed_radius_px_720 / 3.0)), 10, 160) : 10;
    const int roi_half_x = wide_seed ? std::max(108, seed_grid_rad + 24) : 108;
    const int roi_up_y = wide_seed ? std::max(132, seed_grid_rad + 24) : 132;
    const int roi_down_y = wide_seed ? std::max(88, seed_grid_rad + 24) : 88;
    const Rect roi = Rect{feet.x - px(roi_half_x), feet.y - px(roi_up_y),
                          px(roi_half_x * 2), px(roi_up_y + roi_down_y)}
                         .clamped(bgr.width(), bgr.height());
    const int w = std::max(1, static_cast<int>(std::lround(roi.w / unit)));
    const int h = std::max(1, static_cast<int>(std::lround(roi.h / unit)));
    const double scale_x = static_cast<double>(roi.w) / static_cast<double>(w);
    const double scale_y = static_cast<double>(roi.h) / static_cast<double>(h);
    const Point foot{
        std::clamp(static_cast<int>(std::floor((feet.x - roi.x) / scale_x)) + 1, 1, w),
        std::clamp(static_cast<int>(std::floor((feet.y - roi.y) / scale_y)) + 1, 1, h),
    };
    if (w < 16 || h < 16) return result;

    const ImageView crop_view = bgr.subview(roi);
    const Image grid_bgr = (roi.w == w && roi.h == h && bgr.channels() == 3)
                               ? Image::from_view(crop_view)
                               : resize(to_bgr24(crop_view).view(), w, h, InterpMode::Bilinear);
    if (grid_bgr.empty()) return result;

    std::vector<std::array<std::uint8_t, 3>> grid_hsv(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const auto* p = grid_bgr.ptr(x, y);
            auto& dst = grid_hsv[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
            bgr_to_hsv_pixel(p[0], p[1], p[2], dst[0], dst[1], dst[2]);
        }
    }

    Image mask(w + 2, h + 2, PixelFormat::Gray8, 0);
    if (cfg.custom) {
        for (int y = 0; y < h; ++y) {
            for (int x = 0; x < w; ++x) {
                const auto* p = grid_bgr.ptr(x, y);
                const auto& hsv = grid_hsv[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
                bool hit = false;
                for (int i = 0; i < cfg.custom_count; ++i) {
                    if (cfg.custom_boxes[i].matches(hsv[0], hsv[1], hsv[2], p[0], p[1], p[2])) {
                        hit = true;
                        break;
                    }
                }
                mask.row(y + 1)[x + 1] = hit ? 255 : 0;
            }
        }
    } else {
        const AmbientLighting lighting = detect_ambient_lighting_mode(bgr);
        for (int i = 0; i < cfg.builtin_count; ++i) {
            const Image style_mask = match_builtin_style_on_grid(
                grid_bgr, grid_hsv, *cfg.builtins[i], foot, lighting);
            for (int y = 1; y <= h; ++y) {
                const auto* src_row = style_mask.row(y);
                auto* dst_row = mask.row(y);
                for (int x = 1; x <= w; ++x) {
                    if (src_row[x]) dst_row[x] = 255;
                }
            }
        }
    }

    // 规范网格形态学：缝合拼缝（柏油路使用 5×5 闭运算缝合 9-12px 路中白虚线/接缝，仍远小于 27px 等距双路间隔）、
    // 填充内部孔洞，并对手机端一格宽窄路的角色躯干遮挡执行共线桥接，避免 morph_open(5) 裁断或将骨架弯向左上角。
    bool has_asphalt = false;
    if (!cfg.custom) {
        for (int i = 0; i < cfg.builtin_count; ++i) {
            if (cfg.builtins[i]->is_asphalt) {
                has_asphalt = true;
                break;
            }
        }
    }
    mask = morph_close_binary(mask.view(), has_asphalt ? 5 : 3);
    mask = fill_small_holes_binary(mask.view(), 30);

    // 手机端一格宽窄路角色躯干遮挡共线桥接：仅当角色上方与脚下均存在穿过 foot.x±4 的连续单条路面、
    // 宽度在合理路面区间 [6, 48] 格且上下中心共线（|cx_top - cx_bot| <= 10 格），同时躯干区存在明显缺口/收窄时桥接。
    if (!wide_seed) {
        struct BandSpan {
            bool ok = false;
            int y_rep = 0;
            double cx = 0.0;
            int width = 0;
        };
        auto measure_band = [&](int y_lo, int y_hi) -> BandSpan {
            y_lo = std::clamp(y_lo, 1, h);
            y_hi = std::clamp(y_hi, y_lo, h);
            double sum_cx = 0.0;
            double sum_y = 0.0;
            int sum_w = 0;
            int rows = 0;
            for (int yy = y_lo; yy <= y_hi; ++yy) {
                const auto* row = mask.row(yy);
                // 仅查找覆盖 [foot.x - 4, foot.x + 4] 的单段连续路面，绝不把等距双平行路误合。
                int seed_x = -1;
                int best_dx = 5;
                for (int xx = std::max(1, foot.x - 4); xx <= std::min(w, foot.x + 4); ++xx) {
                    if (row[xx] != 0 && std::abs(xx - foot.x) < best_dx) {
                        best_dx = std::abs(xx - foot.x);
                        seed_x = xx;
                    }
                }
                if (seed_x < 0) continue;
                int lx = seed_x;
                while (lx > 1 && row[lx - 1] != 0) --lx;
                int rx = seed_x;
                while (rx < w && row[rx + 1] != 0) ++rx;
                const int rw = rx - lx + 1;
                if (rw < 6 || rw > 48) continue;
                sum_cx += 0.5 * static_cast<double>(lx + rx);
                sum_y += static_cast<double>(yy);
                sum_w += rw;
                ++rows;
            }
            if (rows < 3) return {};
            BandSpan out{};
            out.ok = true;
            out.y_rep = static_cast<int>(std::lround(sum_y / static_cast<double>(rows)));
            out.cx = sum_cx / static_cast<double>(rows);
            out.width = static_cast<int>(std::lround(static_cast<double>(sum_w) / static_cast<double>(rows)));
            return out;
        };

        const BandSpan top_band = measure_band(foot.y - 34, foot.y - 20);
        const BandSpan bot_band = measure_band(foot.y, foot.y + 12);
        if (top_band.ok && bot_band.ok &&
            std::abs(top_band.cx - bot_band.cx) <= 10.0 &&
            bot_band.y_rep > top_band.y_rep + 4) {
            const int ref_w = std::min(top_band.width, bot_band.width);
            int pinched_rows = 0;
            const int check_y0 = std::clamp(foot.y - 22, top_band.y_rep, bot_band.y_rep);
            const int check_y1 = std::clamp(foot.y - 2, check_y0, bot_band.y_rep);
            for (int yy = check_y0; yy <= check_y1; ++yy) {
                const double t = static_cast<double>(yy - top_band.y_rep) /
                                 static_cast<double>(std::max(1, bot_band.y_rep - top_band.y_rep));
                const int exp_cx = static_cast<int>(std::lround(top_band.cx + t * (bot_band.cx - top_band.cx)));
                const int half_check = std::max(3, ref_w / 2);
                const auto* row = mask.row(yy);
                int hit_px = 0;
                for (int xx = std::max(1, exp_cx - half_check); xx <= std::min(w, exp_cx + half_check); ++xx) {
                    if (row[xx] != 0) ++hit_px;
                }
                if (hit_px * 100 < ref_w * 70) {
                    ++pinched_rows;
                }
            }
            if (pinched_rows >= 3) {
                const int half_w = std::clamp(ref_w / 2, 4, 14);
                for (int yy = top_band.y_rep; yy <= bot_band.y_rep; ++yy) {
                    const double t = static_cast<double>(yy - top_band.y_rep) /
                                     static_cast<double>(std::max(1, bot_band.y_rep - top_band.y_rep));
                    const int cx_i = static_cast<int>(std::lround(top_band.cx + t * (bot_band.cx - top_band.cx)));
                    const int bx0 = std::clamp(cx_i - half_w, 1, w);
                    const int bx1 = std::clamp(cx_i + half_w, bx0, w);
                    std::fill_n(mask.row(yy) + bx0, bx1 - bx0 + 1, std::uint8_t{255});
                }
            }
        }
    }

    Image opened = morph_open_binary(mask.view(), 5);
    auto has_near_foot_seed = [&](const Image& m) {
        for (int yy = std::max(1, foot.y - seed_grid_rad); yy <= std::min(h, foot.y + seed_grid_rad); ++yy) {
            const auto* row = m.row(yy);
            for (int xx = std::max(1, foot.x - seed_grid_rad); xx <= std::min(w, foot.x + seed_grid_rad); ++xx) {
                if (row[xx] != 0) return true;
            }
        }
        return false;
    };
    if (!has_near_foot_seed(opened) && has_near_foot_seed(mask)) {
        // 极窄一格路被 5×5 开运算清零时，降级至 3×3 开运算保留细路面连通性。
        opened = morph_open_binary(mask.view(), 3);
    }
    mask = std::move(opened);
    for (int y = 0; y < h + 2; ++y) {
        mask.row(y)[0] = mask.row(y)[w + 1] = 0;
    }
    std::fill_n(mask.row(0), w + 2, 0);
    std::fill_n(mask.row(h + 1), w + 2, 0);

    // 仅追踪脚下 4-连通主路面，拒绝等距双分离路段歧义。
    Image road(w + 2, h + 2, PixelFormat::Gray8, 0);
    std::vector<Point> queue;
    const auto flood = [&](Point start, std::uint8_t id) {
        const std::size_t begin = queue.size();
        queue.push_back(start);
        road.row(start.y)[start.x] = id;
        for (std::size_t i = begin; i < queue.size(); ++i) {
            const Point q = queue[i];
            for (Point d : std::array{Point{0, -1}, Point{0, 1}, Point{-1, 0}, Point{1, 0}}) {
                const Point n{q.x + d.x, q.y + d.y};
                if (mask.row(n.y)[n.x] && !road.row(n.y)[n.x]) {
                    road.row(n.y)[n.x] = id;
                    queue.push_back(n);
                }
            }
        }
    };

    int nearest = seed_grid_rad * seed_grid_rad + 1;
    Point seed{};
    for (int y = std::max(1, foot.y - seed_grid_rad); y <= std::min(h, foot.y + seed_grid_rad); ++y) {
        for (int x = std::max(1, foot.x - seed_grid_rad); x <= std::min(w, foot.x + seed_grid_rad); ++x) {
            const int d = (x - foot.x) * (x - foot.x) + (y - foot.y) * (y - foot.y);
            if (mask.row(y)[x] && d < nearest) {
                nearest = d;
                seed = {x, y};
            }
        }
    }
    if (seed == Point{}) return result;
    flood(seed, 255);

    int x0 = w, x1 = 0, y0 = h, y1 = 0;
    for (Point pt : queue) {
        x0 = std::min(x0, pt.x);
        x1 = std::max(x1, pt.x);
        y0 = std::min(y0, pt.y);
        y1 = std::max(y1, pt.y);
    }
    if (std::max(x1 - x0, y1 - y0) < 26 || queue.size() < 144 ||
        queue.size() > static_cast<std::size_t>(w * h / 2)) {
        return result;
    }

    if (!wide_seed) {
        const double near_border = std::sqrt(static_cast<double>(nearest)) + 1.0;
        for (int y = std::max(1, foot.y - 11); y <= std::min(h, foot.y + 11); ++y) {
            for (int x = std::max(1, foot.x - 11); x <= std::min(w, foot.x + 11); ++x) {
                if (mask.row(y)[x] && !road.row(y)[x] &&
                    std::hypot(x - foot.x, y - foot.y) <= near_border) {
                    return result;
                }
            }
        }
    }

    // 积分图校验：拒绝 56×56 网格（168×168@720P）实心宽广场或大块开放地面。
    const int stride = w + 2;
    std::vector<int> integral(static_cast<std::size_t>(h + 2) * static_cast<std::size_t>(stride), 0);
    for (int y = 1; y <= h; ++y) {
        int row_sum = 0;
        for (int x = 1; x <= w; ++x) {
            row_sum += road.row(y)[x] != 0;
            integral[y * stride + x] = row_sum + integral[(y - 1) * stride + x];
        }
    }
    constexpr int kMaxSolidSpan = 56;
    for (int y = kMaxSolidSpan; y <= h; ++y) {
        for (int x = kMaxSolidSpan; x <= w; ++x) {
            const int old_row = (y - kMaxSolidSpan) * stride;
            const int cur_row = y * stride;
            if (integral[cur_row + x] - integral[cur_row + x - kMaxSolidSpan] -
                integral[old_row + x] + integral[old_row + x - kMaxSolidSpan] ==
                kMaxSolidSpan * kMaxSolidSpan) {
                return result;
            }
        }
    }

    const auto rasterize = [&](Image& output) {
        for (int y = y0; y <= y1; ++y) {
            const int dst_y0 = std::clamp(roi.y + static_cast<int>(std::floor((y - 1) * scale_y)), 0, bgr.height());
            const int dst_y1 = std::clamp(roi.y + static_cast<int>(std::ceil(y * scale_y)), dst_y0, bgr.height());
            if (dst_y1 <= dst_y0) continue;
            for (int x = x0; x <= x1; ++x) {
                if (!road.row(y)[x]) continue;
                const int dst_x0 = std::clamp(roi.x + static_cast<int>(std::floor((x - 1) * scale_x)), 0, bgr.width());
                const int dst_x1 = std::clamp(roi.x + static_cast<int>(std::ceil(x * scale_x)), dst_x0, bgr.width());
                if (dst_x1 <= dst_x0) continue;
                for (int yy = dst_y0; yy < dst_y1; ++yy) {
                    std::fill_n(output.row(yy) + dst_x0, dst_x1 - dst_x0, static_cast<std::uint8_t>(255));
                }
            }
        }
    };

    if (road_mask) {
        surface = Image(bgr.width(), bgr.height(), PixelFormat::Gray8);
        rasterize(surface);
    }
    thin(road);
    rasterize(result);
    return result;
}

} // namespace petit
