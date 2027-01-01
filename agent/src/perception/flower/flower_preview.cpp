#include "petit/common/math/stats.hpp"
#include "petit/flower_vision.hpp"
#include "flower_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace petit {

namespace {

std::optional<Point> preview_span(const Image& mask,
                                  double width,
                                  double height,
                                  int left,
                                  int top,
                                  bool require_outline = false) {
    const int mw = mask.width();
    const int mh = mask.height();
    if (mw <= 0 || mh <= 0) return std::nullopt;

    // 沿列统计（列和 >= 0.42 * height）
    int x0 = -1;
    int x1 = -1;
    const double col_thresh = 0.42 * height;
    for (int x = 0; x < mw; ++x) {
        int sum = 0;
        for (int y = 0; y < mh; ++y) {
            if (mask.row(y)[x] != 0) ++sum;
        }
        if (static_cast<double>(sum) >= col_thresh) {
            if (x0 < 0) x0 = x;
            x1 = x;
        }
    }
    if (x0 < 0 || x1 <= x0) return std::nullopt;
    const double span_x = static_cast<double>(x1 - x0);
    if (span_x < 0.82 * width || span_x > 1.12 * width) return std::nullopt;

    // 沿行统计（行和 >= 0.42 * width）
    int y0 = -1;
    int y1 = -1;
    const double row_thresh = 0.42 * width;
    for (int y = 0; y < mh; ++y) {
        int sum = 0;
        const std::uint8_t* row = mask.row(y);
        for (int x = 0; x < mw; ++x) {
            if (row[x] != 0) ++sum;
        }
        if (static_cast<double>(sum) >= row_thresh) {
            if (y0 < 0) y0 = y;
            y1 = y;
        }
    }
    if (y0 < 0 || y1 <= y0) return std::nullopt;
    const double span_y = static_cast<double>(y1 - y0);
    if (span_y < 0.82 * height || span_y > 1.12 * height) return std::nullopt;

    if (require_outline) {
        const int th = y1 - y0 + 1;
        const int tw = x1 - x0 + 1;
        int total_on = 0;
        for (int y = y0; y <= y1; ++y) {
            const std::uint8_t* row = mask.row(y);
            for (int x = x0; x <= x1; ++x) {
                if (row[x] != 0) ++total_on;
            }
        }
        if (static_cast<double>(total_on) / static_cast<double>(tw * th) > 0.5) {
            return std::nullopt;
        }
        const int sz = static_cast<int>(std::lround(static_cast<double>(std::min(tw, th)) / 8.0));
        if (tw <= 0 || th <= 0 || sz < 1) {
            return std::nullopt;
        }
        const std::array<std::pair<int, int>, 2> x_ranges = {{{x0, x0 + sz}, {x1 + 1 - sz, x1 + 1}}};
        const std::array<std::pair<int, int>, 2> y_ranges = {{{y0, y0 + sz}, {y1 + 1 - sz, y1 + 1}}};
        for (const auto& [ry0, ry1] : y_ranges) {
            for (const auto& [rx0, rx1] : x_ranges) {
                int corner_sum = 0;
                for (int y = ry0; y < ry1; ++y) {
                    const std::uint8_t* row = mask.row(y);
                    for (int x = rx0; x < rx1; ++x) {
                        if (row[x] != 0) ++corner_sum;
                    }
                }
                if (corner_sum < sz) return std::nullopt;
            }
        }
    }

    return Point{left + (x0 + x1 + 1) / 2, top + (y0 + y1 + 1) / 2};
}

bool edge_preview(const Image& mask, const FlowerGrid& grid, int left, int top) {
    const int x = grid.center.x;
    const int y = grid.center.y;
    const int hw = static_cast<int>(std::lround(grid.right.first / 2.0));
    const int hh = static_cast<int>(std::lround(grid.down.second / 2.0));
    if (hw <= 0 || hh <= 0) return false;
    const int cx = x - left;
    const int cy = y - top;
    const int x0 = cx - hw;
    const int x1 = cx + hw;
    const int y0 = cy - hh;
    const int y1 = cy + hh;
    if (x0 < 0 || y0 < 0 || x1 >= mask.width() || y1 >= mask.height()) {
        return false;
    }
    const int tw = 2 * hw + 1;
    const int th = 2 * hh + 1;
    const int tile_size = tw * th;

    int total_mask = 0;
    for (int my = 0; my < mask.height(); ++my) {
        const std::uint8_t* row = mask.row(my);
        for (int mx = 0; mx < mask.width(); ++mx) {
            if (row[mx] != 0) ++total_mask;
        }
    }

    int filled = 0;
    std::vector<double> col_means(static_cast<std::size_t>(tw), 0.0);
    std::vector<double> row_means(static_cast<std::size_t>(th), 0.0);
    for (int ty = 0; ty < th; ++ty) {
        const std::uint8_t* row = mask.row(y0 + ty);
        int rsum = 0;
        for (int tx = 0; tx < tw; ++tx) {
            if (row[x0 + tx] != 0) {
                ++filled;
                ++rsum;
                col_means[static_cast<std::size_t>(tx)] += 1.0;
            }
        }
        row_means[static_cast<std::size_t>(ty)] = static_cast<double>(rsum) / static_cast<double>(tw);
    }
    for (double& c : col_means) {
        c /= static_cast<double>(th);
    }

    if (static_cast<double>(filled) < 0.4 * static_cast<double>(tile_size) ||
        static_cast<double>(total_mask - filled) > 0.22 * static_cast<double>(tile_size)) {
        return false;
    }

    const int band_x = std::min(5, tw);
    const int band_y = std::min(5, th);
    double west = 0.0;
    double east = 0.0;
    for (int i = 0; i < band_x; ++i) {
        west = std::max(west, col_means[static_cast<std::size_t>(i)]);
        east = std::max(east, col_means[static_cast<std::size_t>(tw - 1 - i)]);
    }
    double north = 0.0;
    double south = 0.0;
    for (int i = 0; i < band_y; ++i) {
        north = std::max(north, row_means[static_cast<std::size_t>(i)]);
        south = std::max(south, row_means[static_cast<std::size_t>(th - 1 - i)]);
    }

    if (flower_over_load_meter(grid.center)) {
        if (south >= 0.75 && std::max(west, east) >= 0.75 && std::min(west, east) >= 0.42 && north >= 0.22) {
            return true;
        }
        std::array<double, 3> trio = {west, east, north};
        std::sort(trio.begin(), trio.end());
        return south >= 0.60 && trio[1] >= 0.50 && trio[0] >= 0.25;
    }
    if (std::min({west, east, north}) >= 0.60) {
        return south >= (y >= kFlowerBottomShadeY ? 0.22 : 0.32);
    }
    return west >= ((x <= 275 && y < 100) ? 0.22 : 0.42) && std::min({east, north, south}) >= 0.42;
}

} // namespace

bool flower_camera_moved(const ImageView& before, const ImageView& current) {
    if (before.empty() || current.empty() || before.channels() < 3 || current.channels() < 3) {
        return false;
    }
    if (before.width() < 1200 || before.height() < 520 ||
        current.width() < 1200 || current.height() < 520) {
        return false;
    }

    std::vector<double> dxs;
    std::vector<double> dys;
    const int ys[2] = {208, 380};
    const int xs[5] = {220, 430, 640, 850, 1060};
    for (int y : ys) {
        for (int x : xs) {
            Image patch(60, 60, PixelFormat::Gray8);
            double sum = 0.0;
            double sq = 0.0;
            for (int py = 0; py < 60; ++py) {
                const std::uint8_t* brow = before.row(y - 60 + py * 2);
                std::uint8_t* prow = patch.row(py);
                for (int px = 0; px < 60; ++px) {
                    const std::uint8_t v = brow[(x - 60 + px * 2) * before.channels() + 1];
                    prow[px] = v;
                    sum += static_cast<double>(v);
                    sq += static_cast<double>(v) * static_cast<double>(v);
                }
            }
            const double n = 3600.0;
            const double mean = sum / n;
            const double var = std::max(0.0, sq / n - mean * mean);
            if (std::sqrt(var) < 3.0) continue;

            Image area(136, 136, PixelFormat::Gray8);
            for (int ay = 0; ay < 136; ++ay) {
                const std::uint8_t* crow = current.row(y - 136 + ay * 2);
                std::uint8_t* arow = area.row(ay);
                for (int ax = 0; ax < 136; ++ax) {
                    arow[ax] = crow[(x - 136 + ax * 2) * current.channels() + 1];
                }
            }
            const MatchResult m = match_template_best(area.view(), patch.view(), MatchMethod::CCoeffNormed);
            if (m.valid && m.score > 0.66) {
                dxs.push_back(static_cast<double>((m.location.x - 38) * 2));
                dys.push_back(static_cast<double>((m.location.y - 38) * 2));
            }
        }
    }
    if (dxs.size() < 3) return false;
    const double mx = std::abs(common::median_small(dxs));
    const double my = std::abs(common::median_small(dys));
    return std::max(mx, my) >= 4.0;
}

std::optional<Point> flower_preview_center(const ImageView& frame,
                                           Point expected,
                                           const FlowerGrid& grid,
                                           bool blocked) {
    if (frame.empty() || frame.channels() < 3) return std::nullopt;
    const double width = grid.right.first;
    const double height = grid.down.second;
    if (width <= 1.0 || height <= 1.0) return std::nullopt;

    const int radius = static_cast<int>(std::lround(std::max(width, height) * 0.9));
    const int left = std::max(0, expected.x - radius);
    const int top = std::max(0, expected.y - radius);
    const int right_x = std::min(frame.width(), expected.x + radius + 1);
    const int bottom_y = std::min(frame.height(), expected.y + radius + 1);
    if (right_x <= left || bottom_y <= top) return std::nullopt;

    const ImageView crop = frame.subview(Rect{left, top, right_x - left, bottom_y - top});
    const int cw = crop.width();
    const int ch = crop.height();
    const bool at_bottom = expected.y >= kFlowerBottomShadeY;

    Image mask(cw, ch, PixelFormat::Gray8, 0);
    Image green_relaxed(cw, ch, PixelFormat::Gray8, 0);
    int mask_count = 0;
    int blue_ground_count = 0;
    const int chn = crop.channels();
    for (int y = 0; y < ch; ++y) {
        const std::uint8_t* row = crop.row(y);
        std::uint8_t* mrow = mask.row(y);
        std::uint8_t* grow = green_relaxed.row(y);
        for (int x = 0; x < cw; ++x) {
            const int b = row[x * chn + 0];
            const int g = row[x * chn + 1];
            const int r = row[x * chn + 2];
            if (b >= (at_bottom ? 36 : 48) && 5 * b >= 2 * g) {
                ++blue_ground_count;
            }
            if (blocked) {
                if (r >= 128 && (r - g) >= 52 && (r - b) >= 60) {
                    mrow[x] = 255;
                    ++mask_count;
                }
            } else {
                const bool green = (10 * b <= 3 * g) && (r <= g) && (5 * r >= 2 * g);
                if (green && g >= 128) {
                    mrow[x] = 255;
                    ++mask_count;
                }
                if (green && g >= 104) {
                    grow[x] = 255;
                }
            }
        }
    }

    std::optional<Point> center;
    if (!(blocked && static_cast<double>(mask_count) < 0.4 * width * height)) {
        center = preview_span(mask, width, height, left, top, false);
    }
    if (!center && at_bottom && !blocked) {
        center = preview_span(green_relaxed, width, height, left, top, false);
    }
    if (!center && !blocked) {
        const double blue_frac = static_cast<double>(blue_ground_count) /
                                 static_cast<double>(cw * ch);
        if (blue_frac >= 0.35) {
            struct Level { int min_g; int min_gb; int min_gr; };
            std::vector<Level> levels = {{185, 55, 35}, {128, 55, 35}};
            if (at_bottom) levels.push_back({104, 38, 26});
            for (const auto& lv : levels) {
                Image outline(cw, ch, PixelFormat::Gray8, 0);
                for (int y = 0; y < ch; ++y) {
                    const std::uint8_t* row = crop.row(y);
                    std::uint8_t* orow = outline.row(y);
                    for (int x = 0; x < cw; ++x) {
                        const int b = row[x * chn + 0];
                        const int g = row[x * chn + 1];
                        const int r = row[x * chn + 2];
                        if (10 * b <= 7 * g && 5 * r >= 2 * g &&
                            g >= lv.min_g && (g - b) >= lv.min_gb && (g - r) >= lv.min_gr) {
                            orow[x] = 255;
                        }
                    }
                }
                center = preview_span(outline, width, height, left, top, true);
                if (center) break;
            }
        }
    }
    // PR #1788：亮黄绿草地兜底（草地像素 >=45% 且格框外环 >=15% 时以草地基线对比度提取绿框轮廓）
    if (!center && !blocked) {
        const int min_grass_g = at_bottom ? 80 : 128;
        const double cx_rel = static_cast<double>(expected.x - left);
        const double cy_rel = static_cast<double>(expected.y - top);
        const double half_w = 0.55 * width;
        const double half_h = 0.55 * height;
        int grass_count = 0;
        int outer_count = 0;
        std::vector<double> outer_g;
        std::vector<double> outer_gr;
        for (int y = 0; y < ch; ++y) {
            const std::uint8_t* row = crop.row(y);
            const bool in_y = std::abs(static_cast<double>(y) - cy_rel) <= half_h;
            for (int x = 0; x < cw; ++x) {
                const int b = row[x * chn + 0];
                const int g = row[x * chn + 1];
                const int r = row[x * chn + 2];
                const bool green = (10 * b <= 3 * g) && (r <= g) && (5 * r >= 2 * g);
                if (green && g >= min_grass_g) {
                    ++grass_count;
                    const bool in_tile = in_y && (std::abs(static_cast<double>(x) - cx_rel) <= half_w);
                    if (!in_tile) {
                        ++outer_count;
                        outer_g.push_back(static_cast<double>(g));
                        outer_gr.push_back(static_cast<double>(g - r));
                    }
                }
            }
        }
        const double total_px = static_cast<double>(cw * ch);
        if (static_cast<double>(grass_count) >= 0.45 * total_px &&
            static_cast<double>(outer_count) >= 0.15 * total_px) {
            const double base_g = common::median_small(outer_g);
            const double base_gr = common::median_small(outer_gr);
            const int min_gb = at_bottom ? 32 : 48;
            const double min_gr_val = base_gr + (at_bottom ? 8.0 : 12.0);
            static constexpr std::array<int, 5> kDeltas = {42, 36, 30, 24, 18};
            for (int delta : kDeltas) {
                const double min_g_val = base_g + static_cast<double>(delta);
                Image outline(cw, ch, PixelFormat::Gray8, 0);
                for (int y = 0; y < ch; ++y) {
                    const std::uint8_t* row = crop.row(y);
                    std::uint8_t* orow = outline.row(y);
                    for (int x = 0; x < cw; ++x) {
                        const int b = row[x * chn + 0];
                        const int g = row[x * chn + 1];
                        const int r = row[x * chn + 2];
                        if (10 * b <= 7 * g && r <= g && 5 * r >= 2 * g &&
                            (g - b) >= min_gb &&
                            static_cast<double>(g - r) >= min_gr_val &&
                            static_cast<double>(g) >= min_g_val) {
                            orow[x] = 255;
                        }
                    }
                }
                center = preview_span(outline, width, height, left, top, true);
                if (center) break;
            }
        }
    }

    if (center && !(expected.y < 100 && std::abs(center->y - expected.y) > 0.20 * height)) {
        if (std::abs(center->x - expected.x) <= 0.32 * width &&
            std::abs(center->y - expected.y) <= 0.32 * height) {
            return center;
        }
        return std::nullopt;
    }

    if (std::abs(grid.center.x - expected.x) > 0.32 * width ||
        std::abs(grid.center.y - expected.y) > 0.32 * height) {
        return std::nullopt;
    }

    if (at_bottom) {
        Image relaxed(cw, ch, PixelFormat::Gray8, 0);
        for (int y = 0; y < ch; ++y) {
            const std::uint8_t* row = crop.row(y);
            std::uint8_t* rrow = relaxed.row(y);
            for (int x = 0; x < cw; ++x) {
                const int b = row[x * chn + 0];
                const int g = row[x * chn + 1];
                const int r = row[x * chn + 2];
                if (blocked) {
                    if (r >= 96 && (r - g) >= 39 && (r - b) >= 45) rrow[x] = 255;
                } else {
                    if (10 * b <= 3 * g && r <= g && 5 * r >= 2 * g && g >= 80) rrow[x] = 255;
                }
            }
        }
        return edge_preview(relaxed, grid, left, top) ? std::optional<Point>(grid.center) : std::nullopt;
    }
    return edge_preview(mask, grid, left, top) ? std::optional<Point>(grid.center) : std::nullopt;
}

bool flower_drop_visible(const ImageView& before, const ImageView& after, Point center) {
    if (before.empty() || after.empty() || before.channels() < 3 || after.channels() < 3) {
        return false;
    }
    const int x0 = center.x - 16;
    const int y0 = center.y - 16;
    if (x0 < 0 || y0 < 0 || x0 + 32 > before.width() || y0 + 32 > before.height() ||
        x0 + 32 > after.width() || y0 + 32 > after.height()) {
        return false;
    }
    std::array<std::uint8_t, 32 * 32> diff{};
    const int bch = before.channels();
    const int ach = after.channels();
    for (int y = 0; y < 32; ++y) {
        const std::uint8_t* brow = before.row(y0 + y);
        const std::uint8_t* arow = after.row(y0 + y);
        for (int x = 0; x < 32; ++x) {
            const int db = std::abs(static_cast<int>(brow[(x0 + x) * bch + 0]) -
                                    static_cast<int>(arow[(x0 + x) * ach + 0]));
            const int dg = std::abs(static_cast<int>(brow[(x0 + x) * bch + 1]) -
                                    static_cast<int>(arow[(x0 + x) * ach + 1]));
            const int dr = std::abs(static_cast<int>(brow[(x0 + x) * bch + 2]) -
                                    static_cast<int>(arow[(x0 + x) * ach + 2]));
            diff[static_cast<std::size_t>(y * 32 + x)] = static_cast<std::uint8_t>(std::max({db, dg, dr}));
        }
    }
    // 3x3 灰度腐蚀（取邻域最小值，对齐 OpenCV erode 边界行为）
    int count = 0;
    for (int y = 0; y < 32; ++y) {
        for (int x = 0; x < 32; ++x) {
            std::uint8_t m = 255;
            for (int dy = -1; dy <= 1; ++dy) {
                const int ny = y + dy;
                if (ny < 0 || ny >= 32) continue;
                for (int dx = -1; dx <= 1; ++dx) {
                    const int nx = x + dx;
                    if (nx < 0 || nx >= 32) continue;
                    m = std::min(m, diff[static_cast<std::size_t>(ny * 32 + nx)]);
                }
            }
            if (m > 25) ++count;
        }
    }
    return (static_cast<double>(count) / 1024.0) >= 0.05;
}

} // namespace petit
