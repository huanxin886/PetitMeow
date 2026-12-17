#include "petit/blueprint/world_grid_transform.hpp"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numeric>
#include <sstream>

namespace petit::blueprint {

namespace {

bool fits_int32(double floored) noexcept {
    return std::isfinite(floored) &&
           floored >= static_cast<double>(std::numeric_limits<int>::min()) &&
           floored <= static_cast<double>(std::numeric_limits<int>::max());
}

// 最小二乘平面拟合 y = a*x + b*z_coord + c，与原光栅器高程插值口径同构。
bool solve_plane_least_squares(const std::vector<std::pair<double, double>>& xy,
                               const std::vector<std::array<float, 3>>& verts,
                               double& a,
                               double& b,
                               double& c) {
    if (xy.size() < 3 || verts.size() != xy.size()) return false;
    double cx = 0.0;
    double cy = 0.0;
    double cy_val = 0.0;
    for (std::size_t i = 0; i < xy.size(); ++i) {
        cx += xy[i].first;
        cy += xy[i].second;
        cy_val += static_cast<double>(verts[i][1]);
    }
    const double inv_n = 1.0 / static_cast<double>(xy.size());
    cx *= inv_n;
    cy *= inv_n;
    cy_val *= inv_n;

    double n[3][3] = {};
    double rhs[3] = {};
    for (std::size_t i = 0; i < xy.size(); ++i) {
        const double row[3] = {xy[i].first - cx, xy[i].second - cy, 1.0};
        const double y = static_cast<double>(verts[i][1]) - cy_val;
        for (int r = 0; r < 3; ++r) {
            rhs[r] += row[r] * y;
            for (int col = 0; col < 3; ++col) {
                n[r][col] += row[r] * row[col];
            }
        }
    }

    double aug[3][4] = {};
    for (int r = 0; r < 3; ++r) {
        for (int col = 0; col < 3; ++col) aug[r][col] = n[r][col];
        aug[r][3] = rhs[r];
    }

    const double scale =
        std::max({std::abs(n[0][0]), std::abs(n[1][1]), std::abs(n[2][2]), 1.0});
    for (int col = 0; col < 3; ++col) {
        int pivot = col;
        for (int r = col + 1; r < 3; ++r) {
            if (std::abs(aug[r][col]) > std::abs(aug[pivot][col])) pivot = r;
        }
        if (std::abs(aug[pivot][col]) <= 1e-12 * scale) return false;
        if (pivot != col) {
            for (int k = col; k < 4; ++k) std::swap(aug[pivot][k], aug[col][k]);
        }
        const double diag = aug[col][col];
        for (int k = col; k < 4; ++k) aug[col][k] /= diag;
        for (int r = 0; r < 3; ++r) {
            if (r == col) continue;
            const double factor = aug[r][col];
            if (factor == 0.0) continue;
            for (int k = col; k < 4; ++k) aug[r][k] -= factor * aug[col][k];
        }
    }

    a = aug[0][3];
    b = aug[1][3];
    c = cy_val + aug[2][3] - a * cx - b * cy;
    return std::isfinite(a) && std::isfinite(b) && std::isfinite(c);
}

using Mask = std::vector<std::uint8_t>;

// 与既有 OpenCV fillPoly 移植同构的线段裁剪与 8-邻域光栅填充，保证 A/B 对照仅改变顶点半格公式。
bool clip_line_rect(int& x1, int& y1, int& x2, int& y2, int w, int h) {
    const int right = w - 1;
    const int bottom = h - 1;
    int c1 = (x1 < 0 ? 1 : 0) + (x1 > right ? 2 : 0) + (y1 < 0 ? 4 : 0) + (y1 > bottom ? 8 : 0);
    int c2 = (x2 < 0 ? 1 : 0) + (x2 > right ? 2 : 0) + (y2 < 0 ? 4 : 0) + (y2 > bottom ? 8 : 0);
    if ((c1 & c2) == 0 && (c1 | c2) != 0) {
        if ((c1 & 12) != 0) {
            const int a = (c1 < 8) ? 0 : bottom;
            x1 += static_cast<int>(static_cast<double>(a - y1) * (x2 - x1) / (y2 - y1));
            y1 = a;
            c1 = (x1 < 0 ? 1 : 0) + (x1 > right ? 2 : 0);
        }
        if ((c2 & 12) != 0) {
            const int a = (c2 < 8) ? 0 : bottom;
            x2 += static_cast<int>(static_cast<double>(a - y2) * (x2 - x1) / (y2 - y1));
            y2 = a;
            c2 = (x2 < 0 ? 1 : 0) + (x2 > right ? 2 : 0);
        }
        if ((c1 & c2) == 0 && (c1 | c2) != 0) {
            if (c1 != 0) {
                const int a = (c1 == 1) ? 0 : right;
                y1 += static_cast<int>(static_cast<double>(a - x1) * (y2 - y1) / (x2 - x1));
                x1 = a;
                c1 = 0;
            }
            if (c2 != 0) {
                const int a = (c2 == 1) ? 0 : right;
                y2 += static_cast<int>(static_cast<double>(a - x2) * (y2 - y1) / (x2 - x1));
                x2 = a;
                c2 = 0;
            }
        }
    }
    return (c1 | c2) == 0;
}

void draw_line8(Mask& mask, int w, int h, int x0, int y0, int x1, int y1) {
    if (!clip_line_rect(x0, y0, x1, y1, w, h)) return;
    int dx = x1 - x0;
    int dy = y1 - y0;
    int delta_x = 1;
    int delta_y = 1;
    if (dx < 0) {
        dx = -dx;
        dy = -dy;
        x0 = x1;
        y0 = y1;
    }
    if (dy < 0) {
        dy = -dy;
        delta_y = -1;
    }
    const bool vert = dy > dx;
    if (vert) {
        std::swap(dx, dy);
        std::swap(delta_x, delta_y);
    }
    int err = dx - (dy + dy);
    const int plus_delta = dx + dx;
    const int minus_delta = -(dy + dy);
    int minus_shift = delta_x;
    int plus_shift = 0;
    int minus_step = 0;
    int plus_step = delta_y;
    const int count = dx + 1;
    if (vert) {
        std::swap(plus_step, plus_shift);
        std::swap(minus_step, minus_shift);
    }
    int x = x0;
    int y = y0;
    for (int i = 0; i < count; ++i) {
        if (x >= 0 && y >= 0 && x < w && y < h) {
            mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) +
                 static_cast<std::size_t>(x)] = 1;
        }
        const bool neg = err < 0;
        err += minus_delta + (neg ? plus_delta : 0);
        x += minus_shift + (neg ? plus_shift : 0);
        y += minus_step + (neg ? plus_step : 0);
    }
}

struct ScanEdge {
    int y0 = 0;
    int y1 = 0;
    std::int64_t x = 0;
    std::int64_t dx = 0;
};

void fill_polygon_cv2(Mask& mask, int w, int h, const std::vector<std::pair<int, int>>& pts) {
    const int n = static_cast<int>(pts.size());
    if (n <= 0 || w <= 0 || h <= 0) return;
    for (int i = 0; i < n; ++i) {
        const auto& a = pts[static_cast<std::size_t>(i)];
        const auto& b = pts[static_cast<std::size_t>((i + 1) % n)];
        draw_line8(mask, w, h, a.first, a.second, b.first, b.second);
    }
    std::vector<ScanEdge> edges;
    edges.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const int x0 = pts[static_cast<std::size_t>(i)].first;
        const int y0 = pts[static_cast<std::size_t>(i)].second;
        const int x1 = pts[static_cast<std::size_t>((i + 1) % n)].first;
        const int y1 = pts[static_cast<std::size_t>((i + 1) % n)].second;
        if (y0 == y1) continue;
        const std::int64_t den = static_cast<std::int64_t>(y1) - static_cast<std::int64_t>(y0);
        if (den == 0) continue;
        const std::int64_t num =
            (static_cast<std::int64_t>(x1) - static_cast<std::int64_t>(x0)) * 65536;
        ScanEdge e{};
        e.dx = num / den;
        if (y0 < y1) {
            e.y0 = y0;
            e.y1 = y1;
            e.x = static_cast<std::int64_t>(x0) * 65536;
        } else {
            e.y0 = y1;
            e.y1 = y0;
            e.x = static_cast<std::int64_t>(x1) * 65536;
        }
        edges.push_back(e);
    }
    if (edges.size() < 2) return;

    int y_min = std::numeric_limits<int>::max();
    int y_max = std::numeric_limits<int>::min();
    for (const auto& e : edges) {
        y_min = std::min(y_min, e.y0);
        y_max = std::max(y_max, e.y1);
    }
    y_min = std::max(y_min, 0);
    y_max = std::min(y_max, h);

    std::vector<std::int64_t> xs;
    for (int y = y_min; y < y_max; ++y) {
        xs.clear();
        for (const auto& e : edges) {
            if (e.y0 <= y && y < e.y1) {
                xs.push_back(e.x + static_cast<std::int64_t>(y - e.y0) * e.dx);
            }
        }
        if (xs.size() < 2) continue;
        std::sort(xs.begin(), xs.end());
        for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
            int x1 = static_cast<int>((xs[k] + 65535) >> 16);
            int x2 = static_cast<int>(xs[k + 1] >> 16);
            if (x1 < 0) x1 = 0;
            if (x2 >= w) x2 = w - 1;
            if (x1 > x2) continue;
            auto* row = mask.data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(w);
            std::fill(row + x1, row + x2 + 1, static_cast<std::uint8_t>(1));
        }
    }
}

} // namespace

bool WorldGridSpec::is_valid() const noexcept {
    return coordinate_version == kCoordinateVersion &&
           width > 0 && height > 0 &&
           std::isfinite(origin_gx) && std::isfinite(origin_gz) &&
           std::isfinite(meters_per_cell) && meters_per_cell > 0.0;
}

bool WorldGridSpec::equals(const WorldGridSpec& other, double eps) const noexcept {
    const double tol = (std::isfinite(eps) && eps >= 0.0) ? eps : 0.0;
    return gx_min == other.gx_min &&
           gz_min == other.gz_min &&
           width == other.width &&
           height == other.height &&
           std::abs(origin_gx - other.origin_gx) <= tol &&
           std::abs(origin_gz - other.origin_gz) <= tol &&
           std::abs(meters_per_cell - other.meters_per_cell) <= tol &&
           coordinate_version == other.coordinate_version;
}

bool CanvasPixelRect::is_valid() const noexcept {
    return std::isfinite(origin_x) && std::isfinite(origin_y) &&
           std::isfinite(cell_px) && cell_px > 0.0;
}

std::string_view transform_error_name(TransformError err) noexcept {
    switch (err) {
        case TransformError::None: return "NONE";
        case TransformError::InvalidGridSpec: return "INVALID_GRID_SPEC";
        case TransformError::NonFiniteInput: return "NON_FINITE_INPUT";
        case TransformError::OutOfBounds: return "OUT_OF_BOUNDS";
        case TransformError::InvalidPixelMapping: return "INVALID_PIXEL_MAPPING";
        case TransformError::InvalidParameter: return "INVALID_PARAMETER";
    }
    return "UNKNOWN";
}

int round_csharp(double v) noexcept {
    if (!std::isfinite(v)) return 0;
    const double f = std::floor(v);
    const double frac = v - f;
    if (frac < 0.5) return static_cast<int>(f);
    if (frac > 0.5) return static_cast<int>(f) + 1;
    const auto fi = static_cast<std::int64_t>(f);
    return static_cast<int>((fi % 2 == 0) ? fi : (fi + 1));
}

WorldGridTransform::WorldGridTransform(WorldGridSpec spec) : spec_(std::move(spec)) {}

bool WorldGridTransform::is_cell_in_bounds(WorldCell cell) const noexcept {
    if (!is_valid()) return false;
    const std::int64_t col = static_cast<std::int64_t>(cell.gx) - static_cast<std::int64_t>(spec_.gx_min);
    const std::int64_t row = static_cast<std::int64_t>(spec_.gz_min) +
                             static_cast<std::int64_t>(spec_.height) - 1 -
                             static_cast<std::int64_t>(cell.gz);
    return col >= 0 && col < spec_.width && row >= 0 && row < spec_.height;
}

bool WorldGridTransform::is_canvas_cell_in_bounds(CanvasCell cell) const noexcept {
    return is_valid() &&
           cell.col >= 0 && cell.col < spec_.width &&
           cell.row >= 0 && cell.row < spec_.height;
}

bool WorldGridTransform::is_canvas_point_in_bounds(CanvasPoint pt) const noexcept {
    return is_valid() &&
           std::isfinite(pt.u) && std::isfinite(pt.v) &&
           pt.u >= 0.0 && pt.u < static_cast<double>(spec_.width) &&
           pt.v >= 0.0 && pt.v < static_cast<double>(spec_.height);
}

TransformResult<WorldCell> WorldGridTransform::world_to_cell(WorldPoint2D world) const {
    if (!is_valid()) {
        return TransformResult<WorldCell>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!std::isfinite(world.x) || !std::isfinite(world.z)) {
        return TransformResult<WorldCell>::failure(
            TransformError::NonFiniteInput, "世界坐标包含 NaN 或 Inf");
    }
    const double gx_cont = world.x / spec_.meters_per_cell + spec_.origin_gx;
    const double gz_cont = world.z / spec_.meters_per_cell + spec_.origin_gz;
    const double gx_floor = std::floor(gx_cont);
    const double gz_floor = std::floor(gz_cont);
    if (!fits_int32(gx_floor) || !fits_int32(gz_floor)) {
        return TransformResult<WorldCell>::failure(
            TransformError::OutOfBounds, "世界格坐标超出 int32 范围");
    }
    return TransformResult<WorldCell>::success(
        WorldCell{static_cast<int>(gx_floor), static_cast<int>(gz_floor)});
}

TransformResult<WorldPoint2D> WorldGridTransform::cell_to_world_center(WorldCell cell) const {
    if (!is_valid()) {
        return TransformResult<WorldPoint2D>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    const double x = (static_cast<double>(cell.gx) - spec_.origin_gx + 0.5) * spec_.meters_per_cell;
    const double z = (static_cast<double>(cell.gz) - spec_.origin_gz + 0.5) * spec_.meters_per_cell;
    if (!std::isfinite(x) || !std::isfinite(z)) {
        return TransformResult<WorldPoint2D>::failure(
            TransformError::NonFiniteInput, "格心米制坐标溢出");
    }
    return TransformResult<WorldPoint2D>::success(WorldPoint2D{x, z});
}

TransformResult<CanvasPoint> WorldGridTransform::world_to_canvas_continuous(
    WorldPoint2D world) const {
    if (!is_valid()) {
        return TransformResult<CanvasPoint>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!std::isfinite(world.x) || !std::isfinite(world.z)) {
        return TransformResult<CanvasPoint>::failure(
            TransformError::NonFiniteInput, "世界坐标包含 NaN 或 Inf");
    }
    const double u =
        world.x / spec_.meters_per_cell + spec_.origin_gx - static_cast<double>(spec_.gx_min);
    const double v = static_cast<double>(spec_.gz_min) + static_cast<double>(spec_.height) -
                     (world.z / spec_.meters_per_cell + spec_.origin_gz);
    if (!std::isfinite(u) || !std::isfinite(v)) {
        return TransformResult<CanvasPoint>::failure(
            TransformError::NonFiniteInput, "连续画布坐标溢出");
    }
    return TransformResult<CanvasPoint>::success(CanvasPoint{u, v});
}

TransformResult<WorldPoint2D> WorldGridTransform::canvas_continuous_to_world(
    CanvasPoint canvas) const {
    if (!is_valid()) {
        return TransformResult<WorldPoint2D>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!std::isfinite(canvas.u) || !std::isfinite(canvas.v)) {
        return TransformResult<WorldPoint2D>::failure(
            TransformError::NonFiniteInput, "连续画布坐标包含 NaN 或 Inf");
    }
    const double x = (canvas.u + static_cast<double>(spec_.gx_min) - spec_.origin_gx) *
                     spec_.meters_per_cell;
    const double z = (static_cast<double>(spec_.gz_min) + static_cast<double>(spec_.height) -
                      canvas.v - spec_.origin_gz) *
                     spec_.meters_per_cell;
    if (!std::isfinite(x) || !std::isfinite(z)) {
        return TransformResult<WorldPoint2D>::failure(
            TransformError::NonFiniteInput, "反算世界坐标溢出");
    }
    return TransformResult<WorldPoint2D>::success(WorldPoint2D{x, z});
}

TransformResult<CanvasCell> WorldGridTransform::cell_to_canvas(WorldCell cell) const {
    if (!is_valid()) {
        return TransformResult<CanvasCell>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    const std::int64_t col =
        static_cast<std::int64_t>(cell.gx) - static_cast<std::int64_t>(spec_.gx_min);
    const std::int64_t row = static_cast<std::int64_t>(spec_.gz_min) +
                             static_cast<std::int64_t>(spec_.height) - 1 -
                             static_cast<std::int64_t>(cell.gz);
    if (col < 0 || col >= spec_.width || row < 0 || row >= spec_.height) {
        std::ostringstream oss;
        oss << "世界格 (" << cell.gx << "," << cell.gz << ") 映射到画布 (" << col << "," << row
            << ") 超出半开区间 [0," << spec_.width << ")x[0," << spec_.height << ")";
        return TransformResult<CanvasCell>::failure(TransformError::OutOfBounds, oss.str());
    }
    return TransformResult<CanvasCell>::success(
        CanvasCell{static_cast<int>(col), static_cast<int>(row)});
}

TransformResult<WorldCell> WorldGridTransform::canvas_to_cell(CanvasCell cell) const {
    if (!is_valid()) {
        return TransformResult<WorldCell>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!is_canvas_cell_in_bounds(cell)) {
        std::ostringstream oss;
        oss << "画布格 (" << cell.col << "," << cell.row << ") 超出半开区间 [0," << spec_.width
            << ")x[0," << spec_.height << ")";
        return TransformResult<WorldCell>::failure(TransformError::OutOfBounds, oss.str());
    }
    const std::int64_t gx = static_cast<std::int64_t>(spec_.gx_min) + cell.col;
    const std::int64_t gz = static_cast<std::int64_t>(spec_.gz_min) +
                            static_cast<std::int64_t>(spec_.height) - 1 - cell.row;
    if (gx < std::numeric_limits<int>::min() || gx > std::numeric_limits<int>::max() ||
        gz < std::numeric_limits<int>::min() || gz > std::numeric_limits<int>::max()) {
        return TransformResult<WorldCell>::failure(
            TransformError::OutOfBounds, "反算世界格超出 int32 范围");
    }
    return TransformResult<WorldCell>::success(
        WorldCell{static_cast<int>(gx), static_cast<int>(gz)});
}

TransformResult<CanvasCell> WorldGridTransform::world_to_canvas_cell(WorldPoint2D world) const {
    const auto cell_res = world_to_cell(world);
    if (!cell_res.ok) {
        return TransformResult<CanvasCell>::failure(cell_res.error, cell_res.message);
    }
    return cell_to_canvas(cell_res.value);
}

TransformResult<CanvasPoint> WorldGridTransform::cell_to_canvas_center(WorldCell cell) const {
    const auto canvas_res = cell_to_canvas(cell);
    if (!canvas_res.ok) {
        return TransformResult<CanvasPoint>::failure(canvas_res.error, canvas_res.message);
    }
    return TransformResult<CanvasPoint>::success(CanvasPoint{
        static_cast<double>(canvas_res.value.col) + 0.5,
        static_cast<double>(canvas_res.value.row) + 0.5,
    });
}

TransformResult<CanvasCell> WorldGridTransform::canvas_point_to_canvas_cell(
    CanvasPoint canvas) const {
    if (!is_valid()) {
        return TransformResult<CanvasCell>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!std::isfinite(canvas.u) || !std::isfinite(canvas.v)) {
        return TransformResult<CanvasCell>::failure(
            TransformError::NonFiniteInput, "连续画布点包含 NaN 或 Inf");
    }
    if (!is_canvas_point_in_bounds(canvas)) {
        std::ostringstream oss;
        oss << "连续画布点 (" << canvas.u << "," << canvas.v << ") 超出有效区域 [0," << spec_.width
            << ")x[0," << spec_.height << ")，拒识且不吸附边缘";
        return TransformResult<CanvasCell>::failure(TransformError::OutOfBounds, oss.str());
    }
    const int col = static_cast<int>(std::floor(canvas.u));
    const int row = static_cast<int>(std::floor(canvas.v));
    const CanvasCell out{col, row};
    if (!is_canvas_cell_in_bounds(out)) {
        return TransformResult<CanvasCell>::failure(
            TransformError::OutOfBounds, "连续画布点向下取整后超出有效格界");
    }
    return TransformResult<CanvasCell>::success(out);
}

TransformResult<WorldCell> WorldGridTransform::canvas_point_to_cell(CanvasPoint canvas) const {
    const auto cc = canvas_point_to_canvas_cell(canvas);
    if (!cc.ok) {
        return TransformResult<WorldCell>::failure(cc.error, cc.message);
    }
    return canvas_to_cell(cc.value);
}

TransformResult<CanvasPoint> WorldGridTransform::pixel_to_canvas_point(
    double px,
    double py,
    const CanvasPixelRect& rect) const {
    if (!is_valid()) {
        return TransformResult<CanvasPoint>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!rect.is_valid()) {
        return TransformResult<CanvasPoint>::failure(
            TransformError::InvalidPixelMapping, "画布像素映射参数非法");
    }
    if (!std::isfinite(px) || !std::isfinite(py)) {
        return TransformResult<CanvasPoint>::failure(
            TransformError::NonFiniteInput, "像素坐标包含 NaN 或 Inf");
    }
    const CanvasPoint pt{(px - rect.origin_x) / rect.cell_px,
                         (py - rect.origin_y) / rect.cell_px};
    if (!is_canvas_point_in_bounds(pt)) {
        return TransformResult<CanvasPoint>::failure(
            TransformError::OutOfBounds, "预览触点位于有效画布区域外，先拒识不吸附边缘");
    }
    return TransformResult<CanvasPoint>::success(pt);
}

TransformResult<WorldCell> WorldGridTransform::pixel_to_cell(
    double px,
    double py,
    const CanvasPixelRect& rect) const {
    const auto pt = pixel_to_canvas_point(px, py, rect);
    if (!pt.ok) {
        return TransformResult<WorldCell>::failure(pt.error, pt.message);
    }
    return canvas_point_to_cell(pt.value);
}

TransformResult<std::pair<double, double>> WorldGridTransform::canvas_point_to_pixel(
    CanvasPoint canvas,
    const CanvasPixelRect& rect) const {
    if (!is_valid()) {
        return TransformResult<std::pair<double, double>>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!rect.is_valid()) {
        return TransformResult<std::pair<double, double>>::failure(
            TransformError::InvalidPixelMapping, "画布像素映射参数非法");
    }
    if (!std::isfinite(canvas.u) || !std::isfinite(canvas.v)) {
        return TransformResult<std::pair<double, double>>::failure(
            TransformError::NonFiniteInput, "连续画布点包含 NaN 或 Inf");
    }
    return TransformResult<std::pair<double, double>>::success({
        rect.origin_x + canvas.u * rect.cell_px,
        rect.origin_y + canvas.v * rect.cell_px,
    });
}

TransformResult<std::pair<double, double>> WorldGridTransform::legacy_world_position(
    WorldPoint2D world) const {
    if (!is_valid()) {
        return TransformResult<std::pair<double, double>>::failure(
            TransformError::InvalidGridSpec, "WorldGridSpec 无效或坐标版本不匹配");
    }
    if (!std::isfinite(world.x) || !std::isfinite(world.z)) {
        return TransformResult<std::pair<double, double>>::failure(
            TransformError::NonFiniteInput, "世界坐标包含 NaN 或 Inf");
    }
    const double gx_cont = world.x / spec_.meters_per_cell + spec_.origin_gx;
    const double gz_cont = world.z / spec_.meters_per_cell + spec_.origin_gz;
    return TransformResult<std::pair<double, double>>::success({
        gx_cont - static_cast<double>(spec_.gx_min),
        static_cast<double>(spec_.gz_min) + static_cast<double>(spec_.height) - 1.0 - gz_cont,
    });
}

std::string_view raster_sampling_mode_name(RasterSamplingMode mode) noexcept {
    switch (mode) {
        case RasterSamplingMode::CurrentLegacy: return "current";
        case RasterSamplingMode::CandidateHalfCellFixed: return "candidate";
    }
    return "unknown";
}

bool RasterCoverageGrid::empty() const noexcept {
    const std::size_t expected =
        (width > 0 && height > 0)
            ? static_cast<std::size_t>(width) * static_cast<std::size_t>(height)
            : 0u;
    return expected == 0u || coverage.size() != expected || heights.size() != expected ||
           flags.size() != expected;
}

float RasterCoverageGrid::coverage_at(int col, int row) const noexcept {
    if (col < 0 || row < 0 || col >= width || row >= height) return 0.0f;
    return coverage[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
                    static_cast<std::size_t>(col)];
}

float RasterCoverageGrid::height_at(int col, int row) const noexcept {
    if (col < 0 || row < 0 || col >= width || row >= height) {
        return std::numeric_limits<float>::quiet_NaN();
    }
    return heights[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
                   static_cast<std::size_t>(col)];
}

std::uint16_t RasterCoverageGrid::flags_at(int col, int row) const noexcept {
    if (col < 0 || row < 0 || col >= width || row >= height) return 0u;
    return flags[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
                 static_cast<std::size_t>(col)];
}

SubpixelCoord project_wp_to_subpixel(std::pair<double, double> wp,
                                     int subsamples,
                                     RasterSamplingMode mode) noexcept {
    const double n = static_cast<double>(subsamples);
    if (mode == RasterSamplingMode::CurrentLegacy) {
        return SubpixelCoord{
            round_csharp((wp.first + 0.5) * n - 0.5),
            round_csharp((wp.second + 0.5) * n - 0.5),
        };
    }
    return SubpixelCoord{
        round_csharp(wp.first * n - 0.5),
        round_csharp((wp.second + 1.0) * n - 0.5),
    };
}

SubpixelCoord project_uv_to_subpixel(CanvasPoint uv,
                                     int subsamples,
                                     RasterSamplingMode mode) noexcept {
    const double n = static_cast<double>(subsamples);
    if (mode == RasterSamplingMode::CurrentLegacy) {
        // 旧版等价于 u 东移 +0.5 格、v 北移 -0.5 格（因为 wp.second == v - 1.0）。
        return SubpixelCoord{
            round_csharp((uv.u + 0.5) * n - 0.5),
            round_csharp((uv.v - 0.5) * n - 0.5),
        };
    }
    return SubpixelCoord{
        round_csharp(uv.u * n - 0.5),
        round_csharp(uv.v * n - 0.5),
    };
}

std::pair<double, double> subpixel_to_wp_fit_point(int px,
                                                   int py,
                                                   int subsamples,
                                                   RasterSamplingMode mode) noexcept {
    const double n = static_cast<double>(subsamples);
    if (mode == RasterSamplingMode::CurrentLegacy) {
        return {
            (static_cast<double>(px) + 0.5) / n - 0.5,
            (static_cast<double>(py) + 0.5) / n - 0.5,
        };
    }
    return {
        (static_cast<double>(px) + 0.5) / n,
        (static_cast<double>(py) + 0.5) / n - 1.0,
    };
}

CanvasPoint subpixel_to_uv_fit_point(int px,
                                     int py,
                                     int subsamples,
                                     RasterSamplingMode mode) noexcept {
    const double n = static_cast<double>(subsamples);
    if (mode == RasterSamplingMode::CurrentLegacy) {
        return CanvasPoint{
            (static_cast<double>(px) + 0.5) / n - 0.5,
            (static_cast<double>(py) + 0.5) / n + 0.5,
        };
    }
    return CanvasPoint{
        (static_cast<double>(px) + 0.5) / n,
        (static_cast<double>(py) + 0.5) / n,
    };
}

TransformResult<RasterCoverageGrid> rasterize_polygons_isolated(
    const std::vector<RasterPolygon>& polygons,
    const WorldGridTransform& transform,
    RasterSamplingMode mode,
    int subsamples) {
    if (!transform.is_valid()) {
        return TransformResult<RasterCoverageGrid>::failure(
            TransformError::InvalidGridSpec, "WorldGridTransform 参数无效");
    }
    if (subsamples <= 0 || subsamples > 64) {
        return TransformResult<RasterCoverageGrid>::failure(
            TransformError::InvalidParameter, "光栅子采样数必须在 [1, 64] 范围内");
    }
    const auto& spec = transform.spec();
    const int sw = spec.width * subsamples;
    const int sh = spec.height * subsamples;
    std::vector<float> height_buf(
        static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh),
        std::numeric_limits<float>::quiet_NaN());
    std::vector<std::uint16_t> flag_buf(
        static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh), 0u);

    RasterCoverageGrid out{};
    out.width = spec.width;
    out.height = spec.height;
    out.subsamples = subsamples;
    out.mode = mode;
    const auto total_cells =
        static_cast<std::size_t>(spec.width) * static_cast<std::size_t>(spec.height);
    out.heights.assign(total_cells, std::numeric_limits<float>::quiet_NaN());
    out.flags.assign(total_cells, 0u);
    out.coverage.assign(total_cells, 0.0f);
    if (polygons.empty()) {
        return TransformResult<RasterCoverageGrid>::success(std::move(out));
    }

    std::vector<std::size_t> order(polygons.size());
    std::iota(order.begin(), order.end(), 0u);
    std::vector<double> avg_y(polygons.size(), 0.0);
    for (std::size_t i = 0; i < polygons.size(); ++i) {
        double sum = 0.0;
        for (const auto& v : polygons[i].vertices) sum += static_cast<double>(v[1]);
        avg_y[i] = polygons[i].vertices.empty()
                       ? 0.0
                       : sum / static_cast<double>(polygons[i].vertices.size());
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return avg_y[a] < avg_y[b]; });

    std::vector<std::pair<double, double>> xy;
    std::vector<int> xs;
    std::vector<int> ys;

    for (const std::size_t poly_idx : order) {
        const auto& poly = polygons[poly_idx];
        const int n = static_cast<int>(poly.vertices.size());
        if (n < 3) continue;
        xy.resize(static_cast<std::size_t>(n));
        xs.resize(static_cast<std::size_t>(n));
        ys.resize(static_cast<std::size_t>(n));

        int min_px = std::numeric_limits<int>::max();
        int min_py = std::numeric_limits<int>::max();
        int max_px = std::numeric_limits<int>::min();
        int max_py = std::numeric_limits<int>::min();
        float min_y = std::numeric_limits<float>::infinity();
        float max_y = -std::numeric_limits<float>::infinity();
        double sum_y = 0.0;
        bool valid_poly = true;

        for (int i = 0; i < n; ++i) {
            const auto& v = poly.vertices[static_cast<std::size_t>(i)];
            const auto wp_res = transform.legacy_world_position(
                WorldPoint2D{static_cast<double>(v[0]), static_cast<double>(v[2])});
            if (!wp_res.ok || !std::isfinite(v[1])) {
                valid_poly = false;
                break;
            }
            const auto wp = wp_res.value;
            xy[static_cast<std::size_t>(i)] = wp;
            const auto sp = project_wp_to_subpixel(wp, subsamples, mode);
            xs[static_cast<std::size_t>(i)] = sp.px;
            ys[static_cast<std::size_t>(i)] = sp.py;
            min_px = std::min(min_px, sp.px);
            min_py = std::min(min_py, sp.py);
            max_px = std::max(max_px, sp.px);
            max_py = std::max(max_py, sp.py);
            min_y = std::min(min_y, v[1]);
            max_y = std::max(max_y, v[1]);
            sum_y += static_cast<double>(v[1]);
        }
        if (!valid_poly) continue;

        const int left = std::max(min_px, 0);
        const int top = std::max(min_py, 0);
        const int right = std::min(max_px + 1, sw);
        const int bottom = std::min(max_py + 1, sh);
        if (right <= left || bottom <= top) continue;

        double pa = 0.0;
        double pb = 0.0;
        double pc = 0.0;
        const bool plane_ok = solve_plane_least_squares(xy, poly.vertices, pa, pb, pc);
        const float avg = static_cast<float>(sum_y / static_cast<double>(n));

        const int mw = right - left;
        const int mh = bottom - top;
        std::vector<std::pair<int, int>> local_pts(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            local_pts[static_cast<std::size_t>(i)] = {
                xs[static_cast<std::size_t>(i)] - left,
                ys[static_cast<std::size_t>(i)] - top,
            };
        }

        Mask poly_mask(static_cast<std::size_t>(mw) * static_cast<std::size_t>(mh), 0u);
        fill_polygon_cv2(poly_mask, mw, mh, local_pts);

        for (int yy = 0; yy < mh; ++yy) {
            const int py = top + yy;
            for (int xx = 0; xx < mw; ++xx) {
                if (poly_mask[static_cast<std::size_t>(yy) * static_cast<std::size_t>(mw) +
                              static_cast<std::size_t>(xx)] == 0u) {
                    continue;
                }
                const int px = left + xx;
                double val = 0.0;
                if (plane_ok) {
                    const auto fit_pt = subpixel_to_wp_fit_point(px, py, subsamples, mode);
                    val = std::clamp(fit_pt.first * pa + fit_pt.second * pb + pc,
                                     static_cast<double>(min_y),
                                     static_cast<double>(max_y));
                } else {
                    val = static_cast<double>(avg);
                }
                const float fval = static_cast<float>(val);
                const auto idx = static_cast<std::size_t>(py) * static_cast<std::size_t>(sw) +
                                 static_cast<std::size_t>(px);
                const float cur = height_buf[idx];
                if (std::isnan(cur) || cur <= fval + 0.0001f) {
                    height_buf[idx] = fval;
                    flag_buf[idx] = poly.flags;
                }
            }
        }
    }

    const int total_samples = subsamples * subsamples;
    std::vector<float> cell_heights(static_cast<std::size_t>(total_samples), 0.0f);
    std::vector<std::pair<std::uint16_t, int>> flag_counts;
    flag_counts.reserve(static_cast<std::size_t>(total_samples));

    for (int r = 0; r < spec.height; ++r) {
        for (int c = 0; c < spec.width; ++c) {
            int valid = 0;
            flag_counts.clear();
            for (int dy = 0; dy < subsamples; ++dy) {
                const int py = r * subsamples + dy;
                for (int dx = 0; dx < subsamples; ++dx) {
                    const int px = c * subsamples + dx;
                    const auto idx = static_cast<std::size_t>(py) * static_cast<std::size_t>(sw) +
                                     static_cast<std::size_t>(px);
                    const float hv = height_buf[idx];
                    if (std::isnan(hv)) continue;
                    cell_heights[static_cast<std::size_t>(valid++)] = hv;
                    const std::uint16_t f = flag_buf[idx];
                    bool found = false;
                    for (auto& kv : flag_counts) {
                        if (kv.first == f) {
                            ++kv.second;
                            found = true;
                            break;
                        }
                    }
                    if (!found) flag_counts.emplace_back(f, 1);
                }
            }
            const auto cell_idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(spec.width) +
                                  static_cast<std::size_t>(c);
            if (valid == 0) continue;
            std::sort(cell_heights.begin(), cell_heights.begin() + valid);
            const int mid = valid / 2;
            out.heights[cell_idx] =
                ((valid & 1) != 0)
                    ? cell_heights[static_cast<std::size_t>(mid)]
                    : 0.5f * (cell_heights[static_cast<std::size_t>(mid - 1)] +
                              cell_heights[static_cast<std::size_t>(mid)]);
            out.coverage[cell_idx] =
                static_cast<float>(valid) / static_cast<float>(total_samples);
            std::uint16_t best_flag = 0;
            int best_count = -1;
            for (const auto& kv : flag_counts) {
                if (kv.second > best_count) {
                    best_count = kv.second;
                    best_flag = kv.first;
                }
            }
            out.flags[cell_idx] = best_flag;
        }
    }

    return TransformResult<RasterCoverageGrid>::success(std::move(out));
}

TransformResult<std::size_t> count_changed_coverage_cells(const RasterCoverageGrid& a,
                                                          const RasterCoverageGrid& b,
                                                          float eps) {
    if (a.empty() || b.empty()) {
        return TransformResult<std::size_t>::failure(
            TransformError::InvalidParameter,
            "count_changed_coverage_cells: empty coverage grid");
    }
    if (a.width != b.width || a.height != b.height || a.coverage.size() != b.coverage.size()) {
        return TransformResult<std::size_t>::failure(
            TransformError::InvalidParameter,
            "count_changed_coverage_cells: grid dimensions mismatch");
    }
    std::size_t changed = 0;
    for (std::size_t i = 0; i < a.coverage.size(); ++i) {
        if (std::abs(a.coverage[i] - b.coverage[i]) > eps) ++changed;
    }
    return TransformResult<std::size_t>::success(changed);
}

HoleCentroidSample evaluate_hole_centroid_3x3(const RasterCoverageGrid& grid,
                                              const WorldGridTransform& transform,
                                              WorldCell reference_cell) {
    HoleCentroidSample sample{};
    sample.reference_cell = reference_cell;
    if (grid.empty() || !transform.is_valid()) {
        sample.evaluable = false;
        sample.reject_reason = "invalid_grid_or_transform";
        return sample;
    }
    const auto center_res = transform.cell_to_canvas(reference_cell);
    if (!center_res.ok) {
        sample.evaluable = false;
        sample.reject_reason = "reference_cell_out_of_bounds";
        return sample;
    }
    const int ref_col = center_res.value.col;
    const int ref_row = center_res.value.row;
    if (ref_col - 1 < 0 || ref_col + 1 >= grid.width ||
        ref_row - 1 < 0 || ref_row + 1 >= grid.height) {
        sample.evaluable = false;
        sample.reject_reason = "window_3x3_out_of_bounds";
        return sample;
    }

    double sum_w = 0.0;
    double sum_dc = 0.0;
    double sum_dr = 0.0;
    for (int dr = -1; dr <= 1; ++dr) {
        for (int dc = -1; dc <= 1; ++dc) {
            const double cov =
                std::clamp(static_cast<double>(grid.coverage_at(ref_col + dc, ref_row + dr)),
                           0.0, 1.0);
            const double w = 1.0 - cov;
            sum_w += w;
            sum_dc += w * static_cast<double>(dc);
            sum_dr += w * static_cast<double>(dr);
        }
    }

    sample.total_weight = sum_w;
    if (!std::isfinite(sum_w) || sum_w <= 1e-12) {
        sample.evaluable = false;
        sample.reject_reason = "zero_total_weight";
        return sample;
    }

    sample.evaluable = true;
    sample.offset_col = sum_dc / sum_w;
    sample.offset_row = sum_dr / sum_w;
    sample.distance_cells = std::hypot(sample.offset_col, sample.offset_row);
    return sample;
}

double linear_percentile(std::vector<double> values, double q) {
    if (values.empty()) return 0.0;
    std::sort(values.begin(), values.end());
    const double clamped = std::clamp(q, 0.0, 100.0);
    const double pos = (clamped / 100.0) * static_cast<double>(values.size() - 1);
    const auto lo = static_cast<std::size_t>(std::floor(pos));
    const auto hi = static_cast<std::size_t>(std::ceil(pos));
    if (lo == hi) return values[lo];
    const double frac = pos - static_cast<double>(lo);
    return values[lo] + frac * (values[hi] - values[lo]);
}

AlignmentMetrics summarize_alignment_samples(const std::vector<AlignmentSampleRow>& rows) {
    AlignmentMetrics m{};
    m.total_count = rows.size();
    std::vector<double> cols;
    std::vector<double> rws;
    std::vector<double> dists;
    cols.reserve(rows.size());
    rws.reserve(rows.size());
    dists.reserve(rows.size());

    for (const auto& r : rows) {
        if (!r.evaluable || !std::isfinite(r.offset_col) || !std::isfinite(r.offset_row) ||
            !std::isfinite(r.distance_cells)) {
            ++m.rejected_count;
            continue;
        }
        cols.push_back(r.offset_col);
        rws.push_back(r.offset_row);
        dists.push_back(r.distance_cells);
    }

    m.evaluable_count = dists.size();
    if (dists.empty()) return m;

    m.median_offset_col = linear_percentile(cols, 50.0);
    m.median_offset_row = linear_percentile(rws, 50.0);
    m.median_distance_cells = linear_percentile(dists, 50.0);
    m.p95_distance_cells = linear_percentile(dists, 95.0);
    m.max_distance_cells = *std::max_element(dists.begin(), dists.end());
    return m;
}

} // namespace petit::blueprint
