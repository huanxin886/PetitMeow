#include "petit/backpack_scan.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <numeric>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/math/stats.hpp"

namespace petit {
namespace {

struct DiscMasks {
    std::vector<std::size_t> disc_indices;
    std::vector<std::size_t> ring_indices;

    DiscMasks() {
        constexpr int kHalf = kBagCellSize / 2;
        disc_indices.reserve(2200);
        ring_indices.reserve(700);
        for (int y = 0; y < kBagCellSize; ++y) {
            const int dy = y - kHalf;
            for (int x = 0; x < kBagCellSize; ++x) {
                const int dx = x - kHalf;
                const int r2 = dx * dx + dy * dy;
                const std::size_t idx = static_cast<std::size_t>(y * kBagCellSize + x);
                if (r2 < 26 * 26) {
                    disc_indices.push_back(idx);
                }
                if (r2 > 24 * 24 && r2 < 28 * 28) {
                    ring_indices.push_back(idx);
                }
            }
        }
    }
};

const DiscMasks& disc_masks() {
    static const DiscMasks kMasks;
    return kMasks;
}

// 将 64x64 BGR 图像按给定 sigma 分通道高斯平滑，返回 3 通道 float 平面。
std::array<std::vector<float>, 3> soften_cell_bgr(const ImageView& cell_bgr, double sigma) {
    constexpr int kN = kBagCellSize * kBagCellSize;
    std::array<std::vector<float>, 3> chs;
    for (auto& ch : chs) {
        ch.resize(static_cast<std::size_t>(kN), 0.0f);
    }
    const int c_stride = cell_bgr.channels();
    for (int y = 0; y < kBagCellSize; ++y) {
        const std::uint8_t* row = cell_bgr.row(y);
        for (int x = 0; x < kBagCellSize; ++x) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x * c_stride);
            const std::size_t idx = static_cast<std::size_t>(y * kBagCellSize + x);
            chs[0][idx] = static_cast<float>(p[0]);
            chs[1][idx] = static_cast<float>(p[1]);
            chs[2][idx] = static_cast<float>(p[2]);
        }
    }
    for (auto& ch : chs) {
        ch = gaussian_blur_1d_sep(ch, kBagCellSize, kBagCellSize, sigma);
    }
    return chs;
}

// 0=同格；1=外观明显不同（含光标遮挡）；2=图标相似但堆叠数字明确不同（同物品多组堆叠/花苗）。
int compare_cells_unlike(const ImageView& one, const ImageView& other) {
    if (bag_cell_difference(one, other) > kBagSameCell) {
        return 1;
    }
    const auto n1 = plain_bag_number(one);
    const auto n2 = plain_bag_number(other);
    if (!n1.has_value() || !n2.has_value() || *n1 == *n2) {
        return 0;
    }
    return 2;
}

std::vector<int> compute_against(const std::vector<std::map<int, ImageView>>& a,
                                 const std::vector<std::map<int, ImageView>>& b,
                                 std::size_t offset_a = 0,
                                 std::size_t offset_b = 0) {
    std::vector<int> out;
    const std::size_t len = std::min(a.size() - offset_a, b.size() - offset_b);
    out.reserve(len * 4u);
    for (std::size_t i = 0; i < len; ++i) {
        const auto& row_a = a[offset_a + i];
        const auto& row_b = b[offset_b + i];
        for (const auto& [col, img_a] : row_a) {
            if (const auto it = row_b.find(col); it != row_b.end()) {
                out.push_back(compare_cells_unlike(img_a, it->second));
            }
        }
    }
    return out;
}

double unlike_ratio_shifted(const std::vector<std::map<int, ImageView>>& a,
                            const std::vector<std::map<int, ImageView>>& b,
                            std::size_t offset_a,
                            std::size_t offset_b) {
    const auto against = compute_against(a, b, offset_a, offset_b);
    if (static_cast<int>(against.size()) < kBagMinShared) {
        return 1.0;
    }
    const int zeros = static_cast<int>(std::count(against.begin(), against.end(), 0));
    return 1.0 - static_cast<double>(zeros) / static_cast<double>(against.size());
}

// 从同一格位的多张抓帧中选取最接近逐像素中位数的原始帧，避免亚像素位移直接取中位产生模糊。
Image nearest_the_middle(const std::vector<Image>& views) {
    if (views.empty()) {
        return {};
    }
    if (views.size() == 1u) {
        return views.front().clone();
    }
    const std::size_t n_views = views.size();
    const std::size_t total_bytes = views.front().byte_size();
    std::vector<double> med(total_bytes, 0.0);
    std::vector<double> scratch(n_views, 0.0);

    for (std::size_t i = 0; i < total_bytes; ++i) {
        for (std::size_t v = 0; v < n_views; ++v) {
            scratch[v] = static_cast<double>(views[v].data()[i]);
        }
        med[i] = common::median_small(scratch);
    }

    std::size_t best_idx = 0;
    double best_diff = std::numeric_limits<double>::infinity();
    for (std::size_t v = 0; v < n_views; ++v) {
        double sum = 0.0;
        const std::uint8_t* ptr = views[v].data();
        for (std::size_t i = 0; i < total_bytes; ++i) {
            sum += std::abs(static_cast<double>(ptr[i]) - med[i]);
        }
        const double mean_diff = sum / static_cast<double>(std::max<std::size_t>(1u, total_bytes));
        if (mean_diff < best_diff) {
            best_diff = mean_diff;
            best_idx = v;
        }
    }
    return views[best_idx].clone();
}

struct DiscDetectionResult {
    std::vector<std::pair<double, double>> centres;
    std::array<double, 3> panel_bgr = {
        static_cast<double>(kBagPanelBgr[0]),
        static_cast<double>(kBagPanelBgr[1]),
        static_cast<double>(kBagPanelBgr[2]),
    };
};

DiscDetectionResult detect_isolated_discs(const ImageView& picture) {
    DiscDetectionResult out{};
    if (picture.empty() || picture.channels() < 3) {
        return out;
    }
    const int height = picture.height();
    const int width = picture.width();
    const int left = std::clamp(kBagGridLeft + width - 1280, 0, width);
    const int right = std::clamp(kBagGridRight + width - 1280, left, width);
    const int top = std::clamp(kBagGridTop, 0, height);
    const int bottom = std::clamp(height - kBagGridFoot, top, height);
    const int area_w = right - left;
    const int area_h = bottom - top;
    if (area_w <= 0 || area_h <= 0) {
        return out;
    }

    // 每隔 7 像素采样背景板颜色，抵御轻度光影/色偏。
    std::vector<double> near_b;
    std::vector<double> near_g;
    std::vector<double> near_r;
    const int ch = picture.channels();
    for (int y = top; y < bottom; y += 7) {
        const std::uint8_t* row = picture.row(y);
        for (int x = left; x < right; x += 7) {
            const std::uint8_t* p = row + static_cast<std::size_t>(x * ch);
            const int db = std::abs(static_cast<int>(p[0]) - kBagPanelBgr[0]);
            const int dg = std::abs(static_cast<int>(p[1]) - kBagPanelBgr[1]);
            const int dr = std::abs(static_cast<int>(p[2]) - kBagPanelBgr[2]);
            if (std::max({db, dg, dr}) < 14) {
                near_b.push_back(static_cast<double>(p[0]));
                near_g.push_back(static_cast<double>(p[1]));
                near_r.push_back(static_cast<double>(p[2]));
            }
        }
    }
    if (!near_b.empty()) {
        out.panel_bgr[0] = common::median_small(near_b);
        out.panel_bgr[1] = common::median_small(near_g);
        out.panel_bgr[2] = common::median_small(near_r);
    }

    Image other(area_w, area_h, PixelFormat::Gray8, 0);
    for (int y = 0; y < area_h; ++y) {
        const std::uint8_t* srow = picture.row(top + y);
        std::uint8_t* drow = other.row(y);
        for (int x = 0; x < area_w; ++x) {
            const std::uint8_t* p = srow + static_cast<std::size_t>((left + x) * ch);
            const double db = std::abs(static_cast<double>(p[0]) - out.panel_bgr[0]);
            const double dg = std::abs(static_cast<double>(p[1]) - out.panel_bgr[1]);
            const double dr = std::abs(static_cast<double>(p[2]) - out.panel_bgr[2]);
            if (std::max({db, dg, dr}) > static_cast<double>(kBagPanelDelta)) {
                drow[x] = 255;
            }
        }
    }

    const Image kernel = make_rect_kernel(5, 5);
    const Image opened = dilate_binary(erode_binary(other.view(), kernel.view(), 1).view(), kernel.view(), 1);
    const auto comps = connected_components(opened.view());
    for (const auto& c : comps) {
        if (c.w < kBagDiscMin || c.w > kBagDiscMax || c.h < kBagDiscMin || c.h > kBagDiscMax) {
            continue;
        }
        double middle = static_cast<double>(top + c.y) + static_cast<double>(c.h) * 0.5;
        if (static_cast<double>(top + c.y + c.h) > static_cast<double>(height) - kBagFadesFoot) {
            middle = static_cast<double>(top + c.y) + static_cast<double>(c.w) * 0.5;
        } else if (static_cast<double>(top + c.y) < kBagFadesTop) {
            middle = static_cast<double>(top + c.y + c.h) - static_cast<double>(c.w) * 0.5;
        }
        out.centres.emplace_back(static_cast<double>(left + c.x) + static_cast<double>(c.w) * 0.5, middle);
    }
    return out;
}

} // namespace

double bag_column_x(int column, double y, int frame_h, int frame_w) noexcept {
    const int col = std::clamp(column, 0, static_cast<int>(kBagColumns.size()) - 1);
    const double down = y - static_cast<double>(frame_h) * 0.5;
    return static_cast<double>(frame_w - 1280) + kBagColumns[static_cast<std::size_t>(col)] +
           kBagCurve * down * down + kBagSlant * down;
}

std::vector<BagRow> detect_bag_rows(const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return {};
    }
    const int height = frame_bgr.height();
    const int width = frame_bgr.width();
    const auto det = detect_isolated_discs(frame_bgr);

    struct KnownDisc {
        double x = 0.0;
        double y = 0.0;
        int col = 0;
    };
    std::vector<KnownDisc> known;
    known.reserve(det.centres.size());
    for (const auto& [x, y] : det.centres) {
        int best_col = 0;
        double best_abs = std::numeric_limits<double>::infinity();
        for (int col = 0; col < static_cast<int>(kBagColumns.size()); ++col) {
            const double off = std::abs(x - bag_column_x(col, y, height, width));
            if (off < best_abs) {
                best_abs = off;
                best_col = col;
            }
        }
        if (best_abs <= 12.0) {
            known.push_back(KnownDisc{x, y, best_col});
        }
    }
    if (known.empty()) {
        return {};
    }

    std::vector<double> slips;
    slips.reserve(known.size());
    for (const auto& k : known) {
        slips.push_back(k.x - bag_column_x(k.col, k.y, height, width));
    }
    const double slip = common::median_small(slips);

    std::vector<double> ys;
    ys.reserve(known.size());
    for (const auto& k : known) {
        ys.push_back(k.y);
    }
    std::sort(ys.begin(), ys.end());

    std::vector<std::vector<double>> groups;
    for (double y : ys) {
        if (!groups.empty() && (y - groups.back().back()) < 14.0) {
            groups.back().push_back(y);
        } else {
            groups.push_back({y});
        }
    }

    std::vector<double> rows;
    rows.reserve(groups.size() + 4u);
    for (const auto& g : groups) {
        const double sum = std::accumulate(g.begin(), g.end(), 0.0);
        rows.push_back(sum / static_cast<double>(g.size()));
    }

    // 填补被角标或光标遮住整行的空档，保证行序号连续不跳号。
    const std::vector<double> base_rows = rows;
    for (std::size_t i = 0; i + 1 < base_rows.size(); ++i) {
        const double above = base_rows[i];
        const double below = base_rows[i + 1];
        const int missed = static_cast<int>(std::lround((below - above) / kBagRowPitch)) - 1;
        for (int step = 1; step <= missed; ++step) {
            rows.push_back(above + (below - above) * static_cast<double>(step) / static_cast<double>(missed + 1));
        }
    }
    std::sort(rows.begin(), rows.end());

    constexpr int kHalf = kBagCellSize / 2;
    const auto& ring_indices = disc_masks().ring_indices;
    std::vector<BagRow> result;

    for (double row_y : rows) {
        if (row_y < kBagWholeTop || row_y > static_cast<double>(height) - kBagWholeFoot) {
            continue;
        }
        BagRow bag_row{};
        bag_row.y = row_y;

        for (int col = 0; col < static_cast<int>(kBagColumns.size()); ++col) {
            bool has_own = false;
            double x = 0.0;
            double y = row_y;
            for (const auto& k : known) {
                if (k.col == col && std::abs(k.y - row_y) < 14.0) {
                    x = k.x;
                    y = k.y;
                    has_own = true;
                    break;
                }
            }
            if (!has_own) {
                x = bag_column_x(col, row_y, height, width) + slip;
                y = row_y;
            }
            const int cx = static_cast<int>(std::lround(x));
            const int cy = static_cast<int>(std::lround(y));
            if (cx - kHalf < 0 || cy - kHalf < 0 || cx + kHalf > width || cy + kHalf > height) {
                continue;
            }
            const Rect crop_rect{cx - kHalf, cy - kHalf, kBagCellSize, kBagCellSize};
            Image cell = to_bgr24(frame_bgr.subview(crop_rect));
            if (cell.width() != kBagCellSize || cell.height() != kBagCellSize) {
                continue;
            }
            if (!has_own) {
                int ring_non_panel = 0;
                const std::uint8_t* cdata = cell.data();
                for (std::size_t idx : ring_indices) {
                    const std::uint8_t* p = cdata + idx * 3u;
                    const double db = std::abs(static_cast<double>(p[0]) - det.panel_bgr[0]);
                    const double dg = std::abs(static_cast<double>(p[1]) - det.panel_bgr[1]);
                    const double dr = std::abs(static_cast<double>(p[2]) - det.panel_bgr[2]);
                    if (std::max({db, dg, dr}) > static_cast<double>(kBagPanelDelta)) {
                        ++ring_non_panel;
                    }
                }
                const double ratio =
                    static_cast<double>(ring_non_panel) / static_cast<double>(std::max<std::size_t>(1u, ring_indices.size()));
                if (ratio < 0.60) {
                    continue; // 纯背景面板，表明列表在该格之前已结束
                }
            }
            bag_row.cells.emplace(col, std::move(cell));
            bag_row.centres.emplace(col, Point{cx, cy});
        }

        if (!bag_row.cells.empty()) {
            result.push_back(std::move(bag_row));
        }
    }
    return result;
}

bool bag_rest_at_end(const std::vector<BagRow>& rows, int frame_h, bool top) noexcept {
    if (rows.empty()) {
        return false;
    }
    const double off = top
                           ? (rows.front().y - kBagRestTop)
                           : (static_cast<double>(frame_h) - rows.back().y - kBagRestFoot);
    return std::abs(off) <= kBagRestDelta;
}

bool bag_ends_below(const std::vector<BagRow>& rows, const ImageView& frame_bgr) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) {
        return false;
    }
    const int height = frame_bgr.height();
    const int width = frame_bgr.width();
    const double row = rows.empty() ? kBagRestTop : (rows.back().y + kBagRowPitch);
    const int half = kBagDiscMin / 2;
    const int top = std::clamp(static_cast<int>(std::lround(row)) - half, 0, height);
    const int foot = std::clamp(std::min(static_cast<int>(std::lround(row)) + half, height - kBagCutFoot), 0, height);
    if (foot - top < 4) {
        return false;
    }
    const int left = std::clamp(static_cast<int>(std::lround(bag_column_x(0, row, height, width))) - half, 0, width);
    const int right = std::clamp(static_cast<int>(std::lround(bag_column_x(3, row, height, width))) + half, 0, width);
    if (right <= left) {
        return false;
    }

    int panel_px = 0;
    const int total = (foot - top) * (right - left);
    const int ch = frame_bgr.channels();
    for (int y = top; y < foot; ++y) {
        const std::uint8_t* srow = frame_bgr.row(y);
        for (int x = left; x < right; ++x) {
            const std::uint8_t* p = srow + static_cast<std::size_t>(x * ch);
            const int db = std::abs(static_cast<int>(p[0]) - kBagPanelBgr[0]);
            const int dg = std::abs(static_cast<int>(p[1]) - kBagPanelBgr[1]);
            const int dr = std::abs(static_cast<int>(p[2]) - kBagPanelBgr[2]);
            if (std::max({db, dg, dr}) < 14) {
                ++panel_px;
            }
        }
    }
    return total > 0 && (static_cast<double>(panel_px) / static_cast<double>(total)) > 0.97;
}

bool bag_stands_still(const ImageView& before_bgr, const ImageView& after_bgr) {
    if (before_bgr.empty() || after_bgr.empty() ||
        before_bgr.width() != after_bgr.width() ||
        before_bgr.height() != after_bgr.height() ||
        before_bgr.channels() < 3 || after_bgr.channels() < 3) {
        return false;
    }
    const int width = after_bgr.width();
    const int height = after_bgr.height();
    const int right_shift = width - 1280;
    const int x0 = std::clamp(kBagGridLeft + 30 + right_shift, 0, width);
    const int x1 = std::clamp(kBagGridRight + right_shift, x0, width);
    const int y0 = std::clamp(kBagGridTop, 0, height);
    const int y1 = std::clamp(height - kBagGridFoot, y0, height);
    if (x1 <= x0 || y1 <= y0) {
        return false;
    }

    double sum = 0.0;
    const std::size_t count = static_cast<std::size_t>(x1 - x0) * static_cast<std::size_t>(y1 - y0) * 3u;
    const int ca = before_bgr.channels();
    const int cb = after_bgr.channels();
    for (int y = y0; y < y1; ++y) {
        const std::uint8_t* ra = before_bgr.row(y);
        const std::uint8_t* rb = after_bgr.row(y);
        for (int x = x0; x < x1; ++x) {
            const std::uint8_t* pa = ra + static_cast<std::size_t>(x * ca);
            const std::uint8_t* pb = rb + static_cast<std::size_t>(x * cb);
            sum += static_cast<double>(std::abs(static_cast<int>(pa[0]) - static_cast<int>(pb[0])));
            sum += static_cast<double>(std::abs(static_cast<int>(pa[1]) - static_cast<int>(pb[1])));
            sum += static_cast<double>(std::abs(static_cast<int>(pa[2]) - static_cast<int>(pb[2])));
        }
    }
    return (sum / static_cast<double>(std::max<std::size_t>(1u, count))) < kBagStableDelta;
}

double bag_cell_difference(const ImageView& a_bgr, const ImageView& b_bgr) {
    if (a_bgr.empty() || b_bgr.empty() ||
        a_bgr.width() != kBagCellSize || a_bgr.height() != kBagCellSize ||
        b_bgr.width() != kBagCellSize || b_bgr.height() != kBagCellSize ||
        a_bgr.channels() < 3 || b_bgr.channels() < 3) {
        return 255.0;
    }
    const auto sa = soften_cell_bgr(a_bgr, kBagSoftenSigma);
    const auto sb = soften_cell_bgr(b_bgr, kBagSoftenSigma);
    const auto& indices = disc_masks().disc_indices;
    double sum = 0.0;
    for (std::size_t idx : indices) {
        sum += std::abs(static_cast<double>(sa[0][idx]) - static_cast<double>(sb[0][idx]));
        sum += std::abs(static_cast<double>(sa[1][idx]) - static_cast<double>(sb[1][idx]));
        sum += std::abs(static_cast<double>(sa[2][idx]) - static_cast<double>(sb[2][idx]));
    }
    return sum / static_cast<double>(indices.size() * 3u);
}

BagSamePlace bag_same_place(const std::vector<BagRow>& before, const std::vector<BagRow>& after) {
    if (before.size() != after.size()) {
        return BagSamePlace::Different;
    }
    for (std::size_t i = 0; i < before.size(); ++i) {
        if (std::abs(before[i].y - after[i].y) > 3.0) {
            return BagSamePlace::Different;
        }
    }

    auto to_views = [](const std::vector<BagRow>& rows) {
        std::vector<std::map<int, ImageView>> out;
        out.reserve(rows.size());
        for (const auto& r : rows) {
            std::map<int, ImageView> m;
            for (const auto& [col, img] : r.cells) {
                m.emplace(col, img.view());
            }
            out.push_back(std::move(m));
        }
        return out;
    };

    const auto one = to_views(before);
    const auto other = to_views(after);
    const auto here = compute_against(one, other);
    if (!before.empty() && here.empty()) {
        return BagSamePlace::Different;
    }
    const int zeros = static_cast<int>(std::count(here.begin(), here.end(), 0));
    const int wrong = static_cast<int>(here.size()) - zeros;
    if (static_cast<double>(wrong) > (1.0 - kBagMinAgree) * static_cast<double>(here.size())) {
        return BagSamePlace::Different;
    }
    if (wrong > 0 && !here.empty()) {
        const double here_rate = static_cast<double>(wrong) / static_cast<double>(here.size());
        for (std::size_t by = 1; by < one.size(); ++by) {
            const double best_shift = std::min(
                unlike_ratio_shifted(one, other, by, 0),
                unlike_ratio_shifted(one, other, 0, by));
            if (best_shift < here_rate) {
                return (wrong > kBagUnderCursor) ? BagSamePlace::Different : BagSamePlace::Uncertain;
            }
        }
    }
    return BagSamePlace::Same;
}

std::size_t BagList::cell_count() const noexcept {
    std::size_t total = 0;
    for (const auto& row : rows_) {
        total += row.size();
    }
    return total;
}

std::set<int> BagList::loose_rows() const {
    std::set<int> out = open_;
    for (int r = last_loose_.first; r < last_loose_.second; ++r) {
        out.insert(r);
    }
    return out;
}

bool BagList::alike_from(int first) const {
    std::vector<ImageView> cells;
    for (std::size_t r = static_cast<std::size_t>(std::max(0, first)); r < rows_.size(); ++r) {
        for (const auto& [col, vs] : rows_[r]) {
            (void)col;
            if (!vs.empty()) {
                cells.push_back(vs.back().view());
            }
        }
    }
    if (cells.size() <= 1u) {
        return true;
    }
    for (std::size_t i = 1; i < cells.size(); ++i) {
        if (bag_cell_difference(cells[0], cells[i]) > kBagSameCell) {
            return false;
        }
    }
    return true;
}

std::vector<std::pair<double, int>> BagList::find_fits(const std::vector<BagRow>& page,
                                                       int first,
                                                       int end,
                                                       double moved,
                                                       std::string* err_out) const {
    std::vector<std::map<int, ImageView>> latest;
    latest.reserve(rows_.size());
    for (const auto& row : rows_) {
        std::map<int, ImageView> m;
        for (const auto& [col, vs] : row) {
            if (!vs.empty()) {
                m.emplace(col, vs.back().view());
            }
        }
        latest.push_back(std::move(m));
    }

    std::vector<std::map<int, ImageView>> shown;
    shown.reserve(page.size());
    for (const auto& r : page) {
        std::map<int, ImageView> m;
        for (const auto& [col, img] : r.cells) {
            m.emplace(col, img.view());
        }
        shown.push_back(std::move(m));
    }

    struct FitCand {
        int score_sum = 0;
        double went = 0.0;
        int row = 0;
    };
    std::vector<FitCand> fits;
    const int min_need = std::min(kBagMinShared, static_cast<int>(cell_count()));
    const double prev_y0 = last_page_.empty() ? 0.0 : last_page_.front().y;
    const double cur_y0 = page.empty() ? 0.0 : page.front().y;

    for (int row = first; row < end; ++row) {
        const auto against = compute_against(latest, shown, static_cast<std::size_t>(row), 0);
        if (static_cast<int>(against.size()) < min_need) {
            continue;
        }
        const int zeros = static_cast<int>(std::count(against.begin(), against.end(), 0));
        if (static_cast<double>(zeros) >= kBagMinAgree * static_cast<double>(against.size())) {
            const int sum = std::accumulate(against.begin(), against.end(), 0);
            const double went = static_cast<double>(row - top_) * kBagRowPitch + prev_y0 - cur_y0;
            fits.push_back(FitCand{sum, went, row});
        }
    }

    if (fits.empty()) {
        if (err_out != nullptr) {
            *err_out = "背包两屏之间接不上，请不要操作游戏，保持窗口大小不变后重试。";
        }
        return {};
    }

    int least = fits.front().score_sum;
    for (const auto& f : fits) {
        least = std::min(least, f.score_sum);
    }

    std::vector<std::pair<double, int>> out;
    for (const auto& f : fits) {
        if (f.score_sum <= least + 1) {
            out.emplace_back(f.went, f.row);
        }
    }
    std::stable_sort(out.begin(), out.end(), [moved](const auto& a, const auto& b) {
        return std::abs(a.first - moved) < std::abs(b.first - moved);
    });
    return out;
}

bool BagList::add(const std::vector<BagRow>& page, BagMove move, std::string* err_out) {
    if (page.empty()) {
        return true;
    }
    int start = 0;
    if (!rows_.empty()) {
        const int first = std::max(0, top_ - kBagSpring);
        const int end = static_cast<int>(rows_.size());
        const auto fits = find_fits(page, first, end, move.by, err_out);
        if (fits.empty()) {
            return false;
        }
        went_ = fits.front().first;
        start = fits.front().second;

        auto shared_range = [&](const std::vector<int>& places) -> std::pair<int, int> {
            if (places.size() <= 1u) {
                return {0, 0};
            }
            const int min_place = *std::min_element(places.begin(), places.end());
            const int shared_rows = std::min(static_cast<int>(page.size()),
                                             static_cast<int>(rows_.size()) - min_place);
            return {start, start + std::max(0, shared_rows)};
        };

        if (went_ <= 0.0) {
            for (int r = last_loose_.first; r < last_loose_.second; ++r) {
                open_.insert(r);
            }
        }
        if (move.by + move.off > static_cast<double>(static_cast<int>(rows_.size()) - top_) * kBagRowPitch &&
            alike_from(start)) {
            for (int r = start; r < static_cast<int>(rows_.size()); ++r) {
                open_.insert(r);
            }
        }
        std::vector<int> within_off;
        std::vector<int> forward_places;
        for (const auto& [went, row] : fits) {
            if (std::abs(went - move.by) <= move.off) {
                within_off.push_back(row);
            }
            if (went > 0.0 && went <= move.by + kBagRowPitch * 0.5) {
                forward_places.push_back(row);
            }
        }
        const auto open_rng = shared_range(within_off);
        for (int r = open_rng.first; r < open_rng.second; ++r) {
            open_.insert(r);
        }
        last_loose_ = shared_range(forward_places);
    }

    last_page_.clear();
    last_page_.reserve(page.size());
    for (const auto& r : page) {
        BagRow copy{};
        copy.y = r.y;
        copy.centres = r.centres;
        for (const auto& [col, img] : r.cells) {
            copy.cells.emplace(col, img.clone());
        }
        last_page_.push_back(std::move(copy));
    }
    top_ = start;

    for (std::size_t i = 0; i < page.size(); ++i) {
        const std::size_t idx = static_cast<std::size_t>(start) + i;
        if (idx == rows_.size()) {
            rows_.emplace_back();
        }
        for (const auto& [col, cell] : page[i].cells) {
            rows_[idx][col].push_back(cell.clone());
        }
    }
    return true;
}

std::optional<int> BagList::find_above(const std::vector<BagRow>& page, BagMove move, std::string* err_out) {
    if (page.empty() || rows_.empty()) {
        return std::nullopt;
    }
    const double by = (bag_same_place(last_page_, page) == BagSamePlace::Different) ? move.by : 0.0;
    const int first = std::max(0, top_ - static_cast<int>(page.size()));
    const int end = std::min(top_ + kBagSpring, static_cast<int>(rows_.size()));
    const auto fits = find_fits(page, first, end, by, err_out);
    if (fits.empty()) {
        return std::nullopt;
    }

    last_page_.clear();
    last_page_.reserve(page.size());
    for (const auto& r : page) {
        BagRow copy{};
        copy.y = r.y;
        copy.centres = r.centres;
        for (const auto& [col, img] : r.cells) {
            copy.cells.emplace(col, img.clone());
        }
        last_page_.push_back(std::move(copy));
    }
    top_ = fits.front().second;
    return top_;
}

const std::vector<Image>& BagList::views(int row, int col) const {
    static const std::vector<Image> kEmpty;
    if (row < 0 || static_cast<std::size_t>(row) >= rows_.size()) {
        return kEmpty;
    }
    const auto it = rows_[static_cast<std::size_t>(row)].find(col);
    return (it != rows_[static_cast<std::size_t>(row)].end()) ? it->second : kEmpty;
}

std::map<std::pair<int, int>, Image> BagList::cells() const {
    std::map<std::pair<int, int>, Image> out;
    for (std::size_t r = 0; r < rows_.size(); ++r) {
        for (const auto& [col, vs] : rows_[r]) {
            out.emplace(std::make_pair(static_cast<int>(r), col), nearest_the_middle(vs));
        }
    }
    return out;
}

} // namespace petit
