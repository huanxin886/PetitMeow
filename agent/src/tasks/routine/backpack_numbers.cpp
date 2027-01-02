#include "petit/backpack_scan.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/math/stats.hpp"

namespace petit {
namespace {

constexpr int kGlyphPixels = kBagGlyphW * kBagGlyphH; // 117
constexpr double kSingleXMin = 17.0;
constexpr double kSingleXMax = 21.5;
constexpr double kTensXMin = 12.0;
constexpr double kTensXMax = 16.0;
constexpr double kUnitsXMin = 19.5;
constexpr double kUnitsXMax = 23.5;
constexpr double kPitchMin = 6.0;
constexpr double kPitchMax = 9.0;
constexpr double kLastXMin = 17.0;
constexpr double kLevelTol = 1.5;
constexpr double kLowYMin = 14.0;
constexpr double kSureRead = 0.95;
constexpr double kDoubtfulReadNoLine = 0.90;
constexpr double kDoubtfulReadWithLine = 0.60;

// 实机提取的 10 个 9x13 十六级灰度堆叠数字字模（0 最暗，f 最亮，与上游 bag_numbers.py 逐字符一致）。
constexpr std::array<const char*, 10> kGlyphStrings = {{
    "ccccccccdcc988acceda31129dfc505505cfa13ab22bf905bc30ae805bc40ae914bb31afb317704cfd811119efdc9669dffdeeeeefffeffffffff",
    "ccccddcccccca9cdcdc85239ddab52019dd9ca9319dcaddb419dc9cdb419dc9cdb419dcccdb419ddacdb529ddacdc99bddccdddddddeccccccdef",
    "789bcccccaa878bcdda63215bdba767318dacbcc717dcdddb628ddcdb725cdddb625adddb50269bdd9201337cdb88888adddddddddeeccccccdef",
    "accccccccccbaabddcc73225addb655307dccbcc716dbddb733addcca4139deddcb824cfc9ab813bea423216dfc85457cefddccddeffcccefffff",
    "bbcdccddcbccca9cddccc922bddcca401adddb6332bddc93752bdda448529de7124204ae9655315becccc63aefdddda9cefccddddeffcccefffff",
    "78abbbbaaaa88889bcc810115bcc803779ddc80489bddc812216cddb898219ecccdc508ec979711aec721106cfcb9779cefcddddefffcccefffff",
    "b7788abaaa8bba9bcc8a95349ceba3368bdfc616abdefb325449dfa214404cfa229a21beb428922bfc822216dfcc9667cefbddddefffcefffffff",
    "dddddcddddaaaaaacec633324bec877404cfddcd717dfdcdc32befccd915dffcdc529effcda24cfffdd617dfffdd97cefffdeedeffffeffffffff",
    "cccccccccdc9768cdcc910106ceb506602bec615714cfca20107dfb624524bfb22ac518eb3067208ec711105cfdca879dffcceeeffffcefffffff",
    "ccccccccdccb9abdddc93114adeb305405cea12aa22aea217600aec601201aedc97614cfdcb9418efc94216cffda669cfffddddeffffeffffffff",
}};

int hex_nibble(char ch) noexcept {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return 10 + (ch - 'a');
    if (ch >= 'A' && ch <= 'F') return 10 + (ch - 'A');
    return 15;
}

double linear_quantile(std::vector<double> vals, double q) {
    if (vals.empty()) return 0.0;
    std::sort(vals.begin(), vals.end());
    const double pos = std::clamp(q, 0.0, 1.0) * static_cast<double>(vals.size() - 1u);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    if (lo == hi) return vals[lo];
    return vals[lo] + (vals[hi] - vals[lo]) * (pos - static_cast<double>(lo));
}

struct GlyphTables {
    std::array<std::array<double, kGlyphPixels>, 10> raw{};
    std::array<std::array<double, kGlyphPixels>, 10> weight{};
    std::array<std::array<double, kGlyphPixels>, 10> centered_weighted{};
    std::array<double, 10> spread{};
    std::array<std::vector<int>, 10> dark_indices;
    std::array<std::vector<int>, 10> light_indices;

    GlyphTables() {
        for (int d = 0; d < 10; ++d) {
            const char* s = kGlyphStrings[static_cast<std::size_t>(d)];
            std::array<std::uint8_t, kGlyphPixels> stroke{};
            for (int i = 0; i < kGlyphPixels; ++i) {
                const double shade = static_cast<double>(hex_nibble(s[i]));
                raw[static_cast<std::size_t>(d)][static_cast<std::size_t>(i)] = shade;
                stroke[static_cast<std::size_t>(i)] = (shade < static_cast<double>(kBagGlyphStrokeMax)) ? 1u : 0u;
            }

            // 3x3 十字膨胀，保留笔画及其紧邻外缘亮描边像素。
            std::array<std::uint8_t, kGlyphPixels> compared{};
            int compared_cnt = 0;
            for (int y = 0; y < kBagGlyphH; ++y) {
                for (int x = 0; x < kBagGlyphW; ++x) {
                    const int idx = y * kBagGlyphW + x;
                    bool hit = (stroke[static_cast<std::size_t>(idx)] != 0u);
                    if (!hit && x > 0) hit = stroke[static_cast<std::size_t>(idx - 1)] != 0u;
                    if (!hit && x + 1 < kBagGlyphW) hit = stroke[static_cast<std::size_t>(idx + 1)] != 0u;
                    if (!hit && y > 0) hit = stroke[static_cast<std::size_t>(idx - kBagGlyphW)] != 0u;
                    if (!hit && y + 1 < kBagGlyphH) hit = stroke[static_cast<std::size_t>(idx + kBagGlyphW)] != 0u;
                    if (hit) {
                        compared[static_cast<std::size_t>(idx)] = 1u;
                        ++compared_cnt;
                    }
                }
            }

            std::vector<double> compared_shades;
            compared_shades.reserve(static_cast<std::size_t>(compared_cnt));
            const double inv_cnt = (compared_cnt > 0) ? (1.0 / static_cast<double>(compared_cnt)) : 0.0;
            double mean_shade = 0.0;
            for (int i = 0; i < kGlyphPixels; ++i) {
                if (compared[static_cast<std::size_t>(i)] != 0u) {
                    const double sh = raw[static_cast<std::size_t>(d)][static_cast<std::size_t>(i)];
                    weight[static_cast<std::size_t>(d)][static_cast<std::size_t>(i)] = inv_cnt;
                    mean_shade += sh * inv_cnt;
                    compared_shades.push_back(sh);
                }
            }

            const double q_dark = linear_quantile(compared_shades, 0.2);
            const double q_light = linear_quantile(compared_shades, 0.8);
            double sp = 0.0;
            for (int i = 0; i < kGlyphPixels; ++i) {
                const double w = weight[static_cast<std::size_t>(d)][static_cast<std::size_t>(i)];
                const double sh = raw[static_cast<std::size_t>(d)][static_cast<std::size_t>(i)];
                const double centered = sh - mean_shade;
                centered_weighted[static_cast<std::size_t>(d)][static_cast<std::size_t>(i)] = centered * w;
                sp += centered * centered * w;
                if (compared[static_cast<std::size_t>(i)] != 0u) {
                    if (sh <= q_dark) dark_indices[static_cast<std::size_t>(d)].push_back(i);
                    if (sh >= q_light) light_indices[static_cast<std::size_t>(d)].push_back(i);
                }
            }
            spread[static_cast<std::size_t>(d)] = sp;
        }
    }
};

const GlyphTables& glyph_tables() {
    static const GlyphTables kTables;
    return kTables;
}

// 严格复现 OpenCV BORDER_REPLICATE + 双线性采样单像素 BGR。
std::array<double, 3> sample_bgr_bilinear(const ImageView& img, double fx, double fy) noexcept {
    const int w = img.width();
    const int h = img.height();
    const int ch = img.channels();
    const double cx = std::clamp(fx, 0.0, static_cast<double>(w - 1));
    const double cy = std::clamp(fy, 0.0, static_cast<double>(h - 1));
    const int x0 = static_cast<int>(std::floor(cx));
    const int y0 = static_cast<int>(std::floor(cy));
    const int x1 = std::min(x0 + 1, w - 1);
    const int y1 = std::min(y0 + 1, h - 1);
    const double ax = cx - static_cast<double>(x0);
    const double ay = cy - static_cast<double>(y0);

    const std::uint8_t* p00 = img.ptr(x0, y0);
    const std::uint8_t* p10 = img.ptr(x1, y0);
    const std::uint8_t* p01 = img.ptr(x0, y1);
    const std::uint8_t* p11 = img.ptr(x1, y1);
    (void)ch;

    std::array<double, 3> out{};
    for (int c = 0; c < 3; ++c) {
        const double top = static_cast<double>(p00[c]) * (1.0 - ax) + static_cast<double>(p10[c]) * ax;
        const double bot = static_cast<double>(p01[c]) * (1.0 - ax) + static_cast<double>(p11[c]) * ax;
        out[static_cast<std::size_t>(c)] = top * (1.0 - ay) + bot * ay;
    }
    return out;
}

bool patch_has_number_colours(const std::vector<std::array<double, 3>>& fine_bgr,
                              int fine_w,
                              int sy,
                              int sx,
                              int digit_idx) {
    const auto& tbl = glyph_tables();
    const auto& dark_idx = tbl.dark_indices[static_cast<std::size_t>(digit_idx)];
    const auto& light_idx = tbl.light_indices[static_cast<std::size_t>(digit_idx)];
    if (dark_idx.empty() || light_idx.empty()) {
        return false;
    }

    auto median_bgr = [&](const std::vector<int>& indices) -> std::array<double, 3> {
        std::vector<double> bs;
        std::vector<double> gs;
        std::vector<double> rs;
        bs.reserve(indices.size());
        gs.reserve(indices.size());
        rs.reserve(indices.size());
        for (int idx : indices) {
            const int gy = idx / kBagGlyphW;
            const int gx = idx % kBagGlyphW;
            const int fy = sy + 2 * gy;
            const int fx = sx + 2 * gx;
            const auto& px = fine_bgr[static_cast<std::size_t>(fy * fine_w + fx)];
            bs.push_back(px[0]);
            gs.push_back(px[1]);
            rs.push_back(px[2]);
        }
        return {common::median_small(bs), common::median_small(gs), common::median_small(rs)};
    };

    const auto stroke = median_bgr(dark_idx);
    const auto outline = median_bgr(light_idx);
    const double stroke_red = stroke[2] - stroke[0];
    const double outline_green = outline[1] - 0.5 * (outline[0] + outline[2]);
    return stroke_red >= kBagStrokeRedMin && stroke_red <= kBagStrokeRedMax &&
           outline_green >= kBagOutlineGreenMin && outline_green <= kBagOutlineGreenMax;
}

std::optional<int> placed_bag_number(const std::vector<BagDigit>& line) noexcept {
    if (line.empty()) {
        return std::nullopt;
    }
    for (const auto& d : line) {
        if (!d.plain()) {
            return std::nullopt;
        }
    }
    if (line.size() == 1u) {
        if (line[0].x >= kSingleXMin && line[0].x <= kSingleXMax) {
            const char buf[2] = {line[0].digit, '\0'};
            return parse_shown_bag_count(std::string_view(buf, 1u));
        }
        return std::nullopt;
    }
    if (line.size() == 2u) {
        const auto& tens = line[0];
        const auto& units = line[1];
        const double pitch = units.x - tens.x;
        if (tens.x >= kTensXMin && tens.x <= kTensXMax &&
            units.x >= kUnitsXMin && units.x <= kUnitsXMax &&
            pitch >= kPitchMin && pitch <= kPitchMax) {
            const char buf[3] = {tens.digit, units.digit, '\0'};
            return parse_shown_bag_count(std::string_view(buf, 2u));
        }
    }
    return std::nullopt;
}

bool text_fits_digit_line(std::string_view text, const std::vector<BagDigit>& line) noexcept {
    if (text.size() != line.size()) {
        return false;
    }
    for (std::size_t i = 0; i < line.size(); ++i) {
        if (line[i].score >= kBagDigitClear && text[i] != line[i].digit) {
            return false;
        }
    }
    return true;
}

// 去除 OCR 文本两端可能因图标边缘误识别出的空白/破折号/星号（含 UTF-8 en-dash 与 em-dash）。
std::string strip_edge_punctuation(std::string_view text) {
    static constexpr std::array<std::string_view, 6> kEdges = {
        " ", "-", "\xe2\x80\x93", "\xe2\x80\x94", "*", "\t",
    };
    bool changed = true;
    while (changed && !text.empty()) {
        changed = false;
        for (std::string_view edge : kEdges) {
            if (text.size() >= edge.size() && text.compare(0, edge.size(), edge) == 0) {
                text.remove_prefix(edge.size());
                changed = true;
                break;
            }
            if (text.size() >= edge.size() && text.compare(text.size() - edge.size(), edge.size(), edge) == 0) {
                text.remove_suffix(edge.size());
                changed = true;
                break;
            }
        }
    }
    return std::string(text);
}

bool contains_ascii_digit(std::string_view text) noexcept {
    for (char ch : text) {
        if (ch >= '0' && ch <= '9') {
            return true;
        }
    }
    return false;
}

Image pad_border_replicate(const ImageView& src, int border) {
    const int w = src.width();
    const int h = src.height();
    const int ch = src.channels();
    Image dst(w + 2 * border, h + 2 * border, PixelFormat::BGR24, 0);
    for (int y = 0; y < dst.height(); ++y) {
        const int sy = std::clamp(y - border, 0, h - 1);
        const std::uint8_t* srow = src.row(sy);
        std::uint8_t* drow = dst.row(y);
        for (int x = 0; x < dst.width(); ++x) {
            const int sx = std::clamp(x - border, 0, w - 1);
            const std::uint8_t* sp = srow + static_cast<std::size_t>(sx * ch);
            std::uint8_t* dp = drow + static_cast<std::size_t>(x * 3);
            dp[0] = sp[0];
            dp[1] = sp[1];
            dp[2] = sp[2];
        }
    }
    return dst;
}

struct SelectedRingMask {
    std::vector<std::pair<int, int>> coords;

    SelectedRingMask() {
        constexpr int kHalf = kBagCellSize / 2;
        for (int y = 0; y < kBagCellSize; ++y) {
            const double dy = static_cast<double>(y - kHalf);
            for (int x = 0; x < kBagCellSize; ++x) {
                const double dx = static_cast<double>(x - kHalf);
                const double r = std::hypot(dx, dy);
                if (r > 30.5 && r < 32.0) {
                    coords.emplace_back(x, y);
                }
            }
        }
    }
};

const SelectedRingMask& selected_ring_mask() {
    static const SelectedRingMask kMask;
    return kMask;
}

} // namespace

std::optional<int> parse_shown_bag_count(std::string_view text) noexcept {
    if (text.empty() || text.size() > 2u) {
        return std::nullopt;
    }
    if (text.front() < '1' || text.front() > '9') {
        return std::nullopt;
    }
    int value = 0;
    for (char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        value = value * 10 + (ch - '0');
    }
    // 游戏对单件物品不显示数字；"1" 恒判非法以防止图标笔画误读为 1。
    if (value < 2 || value > 99) {
        return std::nullopt;
    }
    return value;
}

std::vector<BagDigit> detect_bag_digits(const ImageView& cell_bgr) {
    if (cell_bgr.empty() || cell_bgr.width() != kBagCellSize ||
        cell_bgr.height() != kBagCellSize || cell_bgr.channels() < 3) {
        return {};
    }

    const int across = static_cast<int>(std::lround((kBagDigitAreaRight - kBagDigitAreaLeft) * 2.0)) + 1;
    const int down = static_cast<int>(std::lround((kBagDigitAreaBottom - kBagDigitAreaTop) * 2.0)) + 1;
    const int fine_w = across + 2 * kBagGlyphW - 2;
    const int fine_h = down + 2 * kBagGlyphH - 2;
    const double base_x = static_cast<double>(kBagCellSize / 2) + kBagDigitAreaLeft - static_cast<double>(kBagGlyphW / 2);
    const double base_y = static_cast<double>(kBagCellSize / 2) + kBagDigitAreaTop - static_cast<double>(kBagGlyphH / 2);

    std::vector<std::array<double, 3>> fine_bgr(static_cast<std::size_t>(fine_w * fine_h));
    std::vector<double> fine_gray(static_cast<std::size_t>(fine_w * fine_h), 0.0);
    for (int fy = 0; fy < fine_h; ++fy) {
        const double src_y = 0.5 * static_cast<double>(fy) + base_y;
        for (int fx = 0; fx < fine_w; ++fx) {
            const double src_x = 0.5 * static_cast<double>(fx) + base_x;
            const auto bgr = sample_bgr_bilinear(cell_bgr, src_x, src_y);
            const std::size_t idx = static_cast<std::size_t>(fy * fine_w + fx);
            fine_bgr[idx] = bgr;
            fine_gray[idx] = 0.114 * bgr[0] + 0.587 * bgr[1] + 0.299 * bgr[2];
        }
    }

    const auto& tbl = glyph_tables();
    std::vector<double> scores(static_cast<std::size_t>(down * across * 10), -1.0);
    std::array<double, kGlyphPixels> patch{};

    for (int sy = 0; sy < down; ++sy) {
        for (int sx = 0; sx < across; ++sx) {
            for (int gy = 0; gy < kBagGlyphH; ++gy) {
                const int fy = sy + 2 * gy;
                for (int gx = 0; gx < kBagGlyphW; ++gx) {
                    const int fx = sx + 2 * gx;
                    patch[static_cast<std::size_t>(gy * kBagGlyphW + gx)] =
                        fine_gray[static_cast<std::size_t>(fy * fine_w + fx)];
                }
            }
            const std::size_t base_idx = static_cast<std::size_t>((sy * across + sx) * 10);
            for (int d = 0; d < 10; ++d) {
                const auto& w = tbl.weight[static_cast<std::size_t>(d)];
                const auto& cw = tbl.centered_weighted[static_cast<std::size_t>(d)];
                double mean_p = 0.0;
                double mean_p2 = 0.0;
                double cov = 0.0;
                for (int i = 0; i < kGlyphPixels; ++i) {
                    const double pv = patch[static_cast<std::size_t>(i)];
                    const double wi = w[static_cast<std::size_t>(i)];
                    if (wi == 0.0) continue;
                    mean_p += pv * wi;
                    mean_p2 += pv * pv * wi;
                    cov += pv * cw[static_cast<std::size_t>(i)];
                }
                const double var_p = std::max(mean_p2 - mean_p * mean_p, 1.0);
                const double denom = std::sqrt(var_p * tbl.spread[static_cast<std::size_t>(d)]);
                scores[base_idx + static_cast<std::size_t>(d)] = (denom > 1e-12) ? (cov / denom) : -1.0;
            }
        }
    }

    const int reach = static_cast<int>(std::lround(kBagDigitApart * 2.0));
    std::vector<BagDigit> found;

    while (true) {
        double best_score = -2.0;
        int best_sy = 0;
        int best_sx = 0;
        int best_d = 0;
        for (int sy = 0; sy < down; ++sy) {
            for (int sx = 0; sx < across; ++sx) {
                const std::size_t base = static_cast<std::size_t>((sy * across + sx) * 10);
                for (int d = 0; d < 10; ++d) {
                    const double sc = scores[base + static_cast<std::size_t>(d)];
                    if (sc > best_score) {
                        best_score = sc;
                        best_sy = sy;
                        best_sx = sx;
                        best_d = d;
                    }
                }
            }
        }
        if (best_score < kBagDigitFaint) {
            break;
        }
        if (!patch_has_number_colours(fine_bgr, fine_w, best_sy, best_sx, best_d)) {
            scores[static_cast<std::size_t>((best_sy * across + best_sx) * 10 + best_d)] = -1.0;
            continue;
        }

        double runner_up = -1.0;
        const int ny0 = std::max(0, best_sy - 2);
        const int ny1 = std::min(down - 1, best_sy + 2);
        const int nx0 = std::max(0, best_sx - 2);
        const int nx1 = std::min(across - 1, best_sx + 2);
        for (int ny = ny0; ny <= ny1; ++ny) {
            for (int nx = nx0; nx <= nx1; ++nx) {
                const std::size_t base = static_cast<std::size_t>((ny * across + nx) * 10);
                for (int d = 0; d < 10; ++d) {
                    if (d == best_d) continue;
                    runner_up = std::max(runner_up, scores[base + static_cast<std::size_t>(d)]);
                }
            }
        }

        found.push_back(BagDigit{
            kBagDigitAreaLeft + static_cast<double>(best_sx) * 0.5,
            kBagDigitAreaTop + static_cast<double>(best_sy) * 0.5,
            static_cast<char>('0' + best_d),
            best_score,
            best_score - runner_up,
        });

        const int sx0 = std::max(0, best_sx - reach);
        const int sx1 = std::min(across - 1, best_sx + reach);
        for (int sy = 0; sy < down; ++sy) {
            for (int sx = sx0; sx <= sx1; ++sx) {
                const std::size_t base = static_cast<std::size_t>((sy * across + sx) * 10);
                for (int d = 0; d < 10; ++d) {
                    scores[base + static_cast<std::size_t>(d)] = -1.0;
                }
            }
        }
    }

    std::sort(found.begin(), found.end(), [](const BagDigit& a, const BagDigit& b) {
        return a.x < b.x;
    });
    return found;
}

std::optional<int> plain_bag_number(const ImageView& cell_bgr) {
    const auto found = detect_bag_digits(cell_bgr);
    if (found.empty()) {
        return 1;
    }
    return placed_bag_number(found);
}

std::optional<int> read_bag_number(const ImageView& cell_bgr, const BagNumberOcrFn& ocr_fn) {
    const auto found = detect_bag_digits(cell_bgr);
    const BagDigit* last = nullptr;
    for (const auto& d : found) {
        if (d.x >= kLastXMin && (last == nullptr || d.score > last->score)) {
            last = &d;
        }
    }
    if (last == nullptr) {
        return 1;
    }

    std::vector<BagDigit> line;
    for (const auto& d : found) {
        if (d.score >= kBagDigitLike && std::abs(d.y - last->y) <= kLevelTol) {
            line.push_back(d);
        }
    }
    if (const auto placed = placed_bag_number(line); placed.has_value()) {
        return placed;
    }

    if (!ocr_fn) {
        return std::nullopt;
    }

    const Image wide = pad_border_replicate(cell_bgr, kBagNumberOcrBorder);
    const auto raw1 = ocr_fn(wide.view(), kBagNumberOcrLook1);
    const auto raw2 = ocr_fn(wide.view(), kBagNumberOcrLook2);
    const std::pair<std::string, double> look1{strip_edge_punctuation(raw1.first), raw1.second};
    const std::pair<std::string, double> look2{strip_edge_punctuation(raw2.first), raw2.second};

    const bool all_clear = !line.empty() &&
                           std::all_of(line.begin(), line.end(), [](const BagDigit& d) {
                               return d.score >= kBagDigitClear;
                           });
    if (all_clear) {
        for (const auto& lk : {look1, look2}) {
            if (text_fits_digit_line(lk.first, line)) {
                if (const auto n = parse_shown_bag_count(lk.first); n.has_value()) {
                    return n;
                }
            }
        }
    }

    if (look1.first == look2.first && std::min(look1.second, look2.second) >= kSureRead &&
        (line.empty() || text_fits_digit_line(look1.first, line))) {
        return parse_shown_bag_count(look1.first);
    }

    const double last_thr = (last->y >= kLowYMin) ? kBagDigitClear : kBagDigitPlain;
    if (last->score >= last_thr) {
        return std::nullopt;
    }

    const double doubtful = line.empty() ? kDoubtfulReadNoLine : kDoubtfulReadWithLine;
    if ((contains_ascii_digit(look1.first) && look1.second >= doubtful) ||
        (contains_ascii_digit(look2.first) && look2.second >= doubtful)) {
        return std::nullopt;
    }
    return 1;
}

std::optional<int> vote_stack_count(std::optional<int> own,
                                    const std::vector<std::optional<int>>& view_counts) noexcept {
    // PR #1939：使用严格一致协议（ReadingAgreement），任何两个不同的 >1 读数立即判冲突返回 nullopt，禁多数票。
    ReadingAgreement<int> multi_agree;
    bool has_multi = false;
    int view_valid_count = 0;

    auto observe_multi = [&](int n) noexcept {
        if (n <= 1) return;
        has_multi = true;
        multi_agree.add(n);
    };

    if (own.has_value()) {
        observe_multi(*own);
    }
    for (const auto& v : view_counts) {
        if (!v.has_value()) continue;
        ++view_valid_count;
        observe_multi(*v);
    }
    if (has_multi) {
        return multi_agree.value();
    }
    if ((own.has_value() && *own == 1) || view_valid_count > 1) {
        return 1;
    }
    return std::nullopt;
}

bool is_cream_star_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept {
    // 生物三星实心奶油黄像素（实测 BGR≈(215,252,253)）与选中亮环（BGR≈(226,254,254)）均落在高亮度暖奶油域；
    // 严格排斥背景面板 (205,225,230) 与纯白高光 (255,255,255)。
    const int bi = static_cast<int>(b);
    const int gi = static_cast<int>(g);
    const int ri = static_cast<int>(r);
    return ri >= 235 && gi >= 235 && bi >= 180 &&
           (ri - bi) >= 12 && (gi - bi) >= 12 && std::abs(ri - gi) <= 20;
}

int detect_creature_stars(const ImageView& cell_bgr) {
    if (cell_bgr.empty() || cell_bgr.width() != kBagCellSize ||
        cell_bgr.height() != kBagCellSize || cell_bgr.channels() < 3) {
        return 0;
    }

    // 选中态外环与三星颜色接近且穿过星标区；若选中环覆盖 >=60% 则拒判星级返回 0。
    const auto& ring = selected_ring_mask().coords;
    int ring_hits = 0;
    for (const auto& [rx, ry] : ring) {
        const std::uint8_t* p = cell_bgr.ptr(rx, ry);
        if (is_cream_star_pixel(p[0], p[1], p[2])) {
            ++ring_hits;
        }
    }
    if (!ring.empty() &&
        static_cast<double>(ring_hits) / static_cast<double>(ring.size()) >= kBagRingShownMin) {
        return 0;
    }

    constexpr double kMiddle = static_cast<double>(kBagCellSize / 2);
    constexpr std::array<double, 5> kSteps = {-1.0, -0.5, 0.0, 0.5, 1.0};

    for (int count = 0; count < static_cast<int>(kBagCreatureStars.size()); ++count) {
        const auto [sx_off, sy_off] = kBagCreatureStars[static_cast<std::size_t>(count)];
        int best_shown = 0;
        for (double dx : kSteps) {
            for (double dy : kSteps) {
                const double cx = kMiddle + static_cast<double>(sx_off) + dx;
                const double cy = kMiddle + static_cast<double>(sy_off) + dy;
                int shown = 0;
                for (int oy = -2; oy <= 2; ++oy) {
                    for (int ox = -2; ox <= 2; ++ox) {
                        const auto bgr = sample_bgr_bilinear(
                            cell_bgr, cx + static_cast<double>(ox), cy + static_cast<double>(oy));
                        const auto b = static_cast<std::uint8_t>(std::clamp(std::lround(bgr[0]), 0L, 255L));
                        const auto g = static_cast<std::uint8_t>(std::clamp(std::lround(bgr[1]), 0L, 255L));
                        const auto r = static_cast<std::uint8_t>(std::clamp(std::lround(bgr[2]), 0L, 255L));
                        if (is_cream_star_pixel(b, g, r)) {
                            ++shown;
                        }
                    }
                }
                best_shown = std::max(best_shown, shown);
            }
        }
        if (best_shown < kBagMinStarPixels) {
            return count;
        }
    }
    return static_cast<int>(kBagCreatureStars.size());
}

int vote_creature_stars(int own, const std::vector<int>& view_stars) noexcept {
    // PR #1939：严格多帧一致协议——0 表示未读出/被选中环遮挡；own 与各视角间一旦出现不同非零星级，
    // 严格置未知（0），绝不盲信 own 或少数服从多数。
    ReadingAgreement<int> agree(own > 0 ? std::optional<int>(own) : std::nullopt);
    for (int s : view_stars) {
        if (s > 0) {
            agree.add(s);
            if (agree.conflict) {
                return 0;
            }
        }
    }
    return agree.value().value_or(0);
}

void render_bag_number_glyph_for_test(Image& cell_bgr,
                                      int count,
                                      std::array<std::uint8_t, 3> stroke_bgr,
                                      std::array<std::uint8_t, 3> outline_bgr) {
    if (cell_bgr.empty() || cell_bgr.width() != kBagCellSize ||
        cell_bgr.height() != kBagCellSize || cell_bgr.channels() < 3 ||
        count < 2 || count > 99) {
        return;
    }
    const auto& tbl = glyph_tables();
    const std::string digits = std::to_string(count);
    std::vector<double> xs;
    if (digits.size() == 1u) {
        xs = {19.5};
    } else {
        xs = {14.5, 21.8};
    }

    for (std::size_t k = 0; k < digits.size(); ++k) {
        const int d = digits[k] - '0';
        const double x_pos = xs[k];
        const double frac_x = x_pos - std::floor(x_pos);
        const int left = 32 + static_cast<int>(std::floor(x_pos)) - 6;
        const int top = 32 + 8;

        // 14x18 局部缓冲区（对应上游 test_next_bag.py 的 draw_cell 渲染方式）
        constexpr int kAw = 14;
        constexpr int kAh = 18;
        std::array<double, kAw * kAh> ink{};
        for (int ay = 0; ay < kAh; ++ay) {
            const double gy = static_cast<double>(ay) - 2.5;
            for (int ax = 0; ax < kAw; ++ax) {
                const double gx = static_cast<double>(ax) - (frac_x + 2.0);
                double shade = 15.0;
                if (gx >= 0.0 && gx <= static_cast<double>(kBagGlyphW - 1) &&
                    gy >= 0.0 && gy <= static_cast<double>(kBagGlyphH - 1)) {
                    const int x0 = static_cast<int>(std::floor(gx));
                    const int y0 = static_cast<int>(std::floor(gy));
                    const int x1 = std::min(x0 + 1, kBagGlyphW - 1);
                    const int y1 = std::min(y0 + 1, kBagGlyphH - 1);
                    const double wx = gx - static_cast<double>(x0);
                    const double wy = gy - static_cast<double>(y0);
                    const auto& g_arr = tbl.raw[static_cast<std::size_t>(d)];
                    const double s00 = g_arr[static_cast<std::size_t>(y0 * kBagGlyphW + x0)];
                    const double s10 = g_arr[static_cast<std::size_t>(y0 * kBagGlyphW + x1)];
                    const double s01 = g_arr[static_cast<std::size_t>(y1 * kBagGlyphW + x0)];
                    const double s11 = g_arr[static_cast<std::size_t>(y1 * kBagGlyphW + x1)];
                    const double t0 = s00 * (1.0 - wx) + s10 * wx;
                    const double t1 = s01 * (1.0 - wx) + s11 * wx;
                    shade = t0 * (1.0 - wy) + t1 * wy;
                }
                ink[static_cast<std::size_t>(ay * kAw + ax)] = std::clamp((13.0 - shade) / 10.0, 0.0, 1.0);
            }
        }

        std::array<double, kAw * kAh> edge{};
        for (int ay = 0; ay < kAh; ++ay) {
            for (int ax = 0; ax < kAw; ++ax) {
                double mx = 0.0;
                for (int dy = -1; dy <= 1; ++dy) {
                    const int ny = ay + dy;
                    if (ny < 0 || ny >= kAh) continue;
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int nx = ax + dx;
                        if (nx < 0 || nx >= kAw) continue;
                        mx = std::max(mx, ink[static_cast<std::size_t>(ny * kAw + nx)]);
                    }
                }
                edge[static_cast<std::size_t>(ay * kAw + ax)] = mx;
            }
        }

        for (int ay = 0; ay < kAh; ++ay) {
            const int py = top + ay;
            if (py < 0 || py >= kBagCellSize) continue;
            for (int ax = 0; ax < kAw; ++ax) {
                const int px = left + ax;
                if (px < 0 || px >= kBagCellSize) continue;
                const std::size_t idx = static_cast<std::size_t>(ay * kAw + ax);
                const double ev = edge[idx];
                const double iv = ink[idx];
                std::uint8_t* dst = cell_bgr.ptr(px, py);
                for (int c = 0; c < 3; ++c) {
                    double val = static_cast<double>(dst[c]);
                    val = val * (1.0 - ev) + static_cast<double>(outline_bgr[static_cast<std::size_t>(c)]) * ev;
                    val = val * (1.0 - iv) + static_cast<double>(stroke_bgr[static_cast<std::size_t>(c)]) * iv;
                    dst[c] = static_cast<std::uint8_t>(std::clamp(std::lround(val), 0L, 255L));
                }
            }
        }
    }
}

} // namespace petit
