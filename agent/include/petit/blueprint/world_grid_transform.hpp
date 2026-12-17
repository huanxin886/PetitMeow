#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace petit::blueprint {

// 跨 C++ / Kotlin 共享的坐标协议版本与默认测试样本常量（来自 02 坐标审计契约）。
inline constexpr std::string_view kCoordinateVersion = "world-cell-v1";
inline constexpr int kDefaultGxMin = 320;
inline constexpr int kDefaultGzMin = 128;
inline constexpr int kDefaultWidth = 208;
inline constexpr int kDefaultHeight = 144;
inline constexpr double kDefaultOriginGx = 416.0;
inline constexpr double kDefaultOriginGz = 208.0;
inline constexpr double kDefaultMetersPerCell = 0.6;
inline constexpr int kDefaultRasterSubsamples = 6;

// 世界网格参数：实际运行必须来自快照元数据，默认值仅用于离线回归与单测。
// coordinate_version 置于末位且带默认值，兼容 7 字段位置聚合初始化与指派初始化。
struct WorldGridSpec {
    int gx_min = kDefaultGxMin;
    int gz_min = kDefaultGzMin;
    int width = kDefaultWidth;
    int height = kDefaultHeight;
    double origin_gx = kDefaultOriginGx;
    double origin_gz = kDefaultOriginGz;
    double meters_per_cell = kDefaultMetersPerCell;
    std::string coordinate_version = std::string(kCoordinateVersion);

    bool is_valid() const noexcept;
    bool equals(const WorldGridSpec& other, double eps = 1e-9) const noexcept;
};

struct WorldCell {
    int gx = 0;
    int gz = 0;

    bool operator==(const WorldCell& other) const = default;
};

struct CanvasCell {
    int col = 0;
    int row = 0;

    bool operator==(const CanvasCell& other) const = default;
};

struct WorldPoint2D {
    double x = 0.0;
    double z = 0.0;

    bool operator==(const WorldPoint2D& other) const = default;
};

// 连续画布边界坐标：有效内容区域为半开区间 u in [0, width), v in [0, height)。
struct CanvasPoint {
    double u = 0.0;
    double v = 0.0;

    bool operator==(const CanvasPoint& other) const = default;
};

// 画布像素视口映射：origin 为 (u=0, v=0) 的像素起点，cell_px 为每格像素宽度。
struct CanvasPixelRect {
    double origin_x = 0.0;
    double origin_y = 0.0;
    double cell_px = 16.0;

    bool is_valid() const noexcept;
};

enum class TransformError : std::uint8_t {
    None = 0,
    InvalidGridSpec,
    NonFiniteInput,
    OutOfBounds,
    InvalidPixelMapping,
    InvalidParameter,
};

std::string_view transform_error_name(TransformError err) noexcept;

template <typename T>
struct TransformResult {
    bool ok = false;
    T value{};
    TransformError error = TransformError::None;
    std::string message;

    static TransformResult success(T v) {
        TransformResult r;
        r.ok = true;
        r.value = std::move(v);
        r.error = TransformError::None;
        return r;
    }

    static TransformResult failure(TransformError err, std::string msg) {
        TransformResult r;
        r.ok = false;
        r.error = err;
        r.message = std::move(msg);
        return r;
    }
};

// 与既有 C# Math.Round / bpp_map_rebuild.cpp round_csharp 保持一致的银行家舍入（半值取偶）。
// 不依赖线程当前浮点舍入模式，避免宿主环境改写 FE_ROUND 导致 A/B 漂移。
int round_csharp(double v) noexcept;

// 隔离版坐标变换器（world-cell-v1）：严格区分离散格反转 Z 与连续画布边界 (u, v)。
class WorldGridTransform {
public:
    explicit WorldGridTransform(WorldGridSpec spec = {});

    const WorldGridSpec& spec() const noexcept { return spec_; }
    bool is_valid() const noexcept { return spec_.is_valid(); }

    bool is_cell_in_bounds(WorldCell cell) const noexcept;
    bool is_canvas_cell_in_bounds(CanvasCell cell) const noexcept;
    bool is_canvas_point_in_bounds(CanvasPoint pt) const noexcept;

    // 连续世界坐标 -> 整数世界格：按世界轴向负无穷 floor，与画布裁剪解耦，扩图后不变。
    TransformResult<WorldCell> world_to_cell(WorldPoint2D world) const;
    TransformResult<WorldCell> world_to_cell(double x, double z) const {
        return world_to_cell(WorldPoint2D{x, z});
    }

    // 整数世界格 -> 格心米制坐标：((gx - origin_gx + 0.5) * s, (gz - origin_gz + 0.5) * s)。
    TransformResult<WorldPoint2D> cell_to_world_center(WorldCell cell) const;

    // 连续世界坐标 -> 连续画布边界 (u, v)：
    // u = X/s + origin_gx - gx_min，v = gz_min + H - (Z/s + origin_gz)。
    // 允许返回画布外点以供光栅裁剪，是否有效需由 is_canvas_point_in_bounds 显式判定。
    TransformResult<CanvasPoint> world_to_canvas_continuous(WorldPoint2D world) const;
    TransformResult<CanvasPoint> world_to_canvas_continuous(double x, double z) const {
        return world_to_canvas_continuous(WorldPoint2D{x, z});
    }

    // 连续画布边界 (u, v) -> 连续世界坐标 (X, Z)。
    TransformResult<WorldPoint2D> canvas_continuous_to_world(CanvasPoint canvas) const;

    // 整数世界格 <-> 离散画布格：半开区间 [0, W) x [0, H) 越界先拒识，绝不吸附边缘。
    TransformResult<CanvasCell> cell_to_canvas(WorldCell cell) const;
    TransformResult<WorldCell> canvas_to_cell(CanvasCell cell) const;

    // 连续世界坐标 -> 离散画布格：先沿世界轴 floor，再由整数格反转 Z 并做越界拒识。
    // 禁止对 v 直接 floor，避免精确落在水平格线上的点错归南侧相邻格。
    TransformResult<CanvasCell> world_to_canvas_cell(WorldPoint2D world) const;

    // 整数世界格 -> 格心连续画布坐标 (col + 0.5, row + 0.5)，越界先拒识。
    TransformResult<CanvasPoint> cell_to_canvas_center(WorldCell cell) const;

    // 连续画布点 / 像素触点 -> 离散格：半开区间 [0, W) x [0, H) 外一律拒识不吸附边缘。
    TransformResult<CanvasCell> canvas_point_to_canvas_cell(CanvasPoint canvas) const;
    TransformResult<WorldCell> canvas_point_to_cell(CanvasPoint canvas) const;
    TransformResult<CanvasPoint> pixel_to_canvas_point(double px,
                                                       double py,
                                                       const CanvasPixelRect& rect) const;
    TransformResult<WorldCell> pixel_to_cell(double px,
                                             double py,
                                             const CanvasPixelRect& rect) const;
    TransformResult<std::pair<double, double>> canvas_point_to_pixel(
        CanvasPoint canvas,
        const CanvasPixelRect& rect) const;

    // 兼容对照 bpp_map_rebuild.cpp WorldGrid::world_position 的连续坐标：
    // wp.first == u，wp.second == v - 1.0（仅服务 A/B 隔离光栅对照，不作为蓝图地址）。
    TransformResult<std::pair<double, double>> legacy_world_position(WorldPoint2D world) const;

private:
    WorldGridSpec spec_{};
};

// --------------------------- 隔离 6x6 光栅 A/B 对照 ---------------------------

// CurrentLegacy 复现原生产 bpp_map_rebuild.cpp 的顶点子像素投影（存在半格偏移）；
// CandidateHalfCellFixed 为 02 审计报告验证的半格修正候选版本，独立隔离不触碰旧导航。
enum class RasterSamplingMode : std::uint8_t {
    CurrentLegacy = 0,
    CandidateHalfCellFixed = 1,
};

std::string_view raster_sampling_mode_name(RasterSamplingMode mode) noexcept;

struct SubpixelCoord {
    int px = 0;
    int py = 0;

    bool operator==(const SubpixelCoord& other) const = default;
};

struct RasterPolygon {
    std::vector<std::array<float, 3>> vertices;
    std::uint16_t flags = 0;
};

struct RasterCoverageGrid {
    int width = 0;
    int height = 0;
    int subsamples = kDefaultRasterSubsamples;
    RasterSamplingMode mode = RasterSamplingMode::CandidateHalfCellFixed;
    std::vector<float> heights;
    std::vector<std::uint16_t> flags;
    std::vector<float> coverage;

    bool empty() const noexcept;
    float coverage_at(int col, int row) const noexcept;
    float height_at(int col, int row) const noexcept;
    std::uint16_t flags_at(int col, int row) const noexcept;
};

// 两种候选投影写法接口（wp 写法与显式 (u, v) 统一写法），用于严格核验数学等价。
SubpixelCoord project_wp_to_subpixel(std::pair<double, double> wp,
                                     int subsamples,
                                     RasterSamplingMode mode) noexcept;
SubpixelCoord project_uv_to_subpixel(CanvasPoint uv,
                                     int subsamples,
                                     RasterSamplingMode mode) noexcept;

// 与顶点投影处于同一坐标系的反向拟合采样点（用于多边形最小二乘高程平面插值）。
std::pair<double, double> subpixel_to_wp_fit_point(int px,
                                                   int py,
                                                   int subsamples,
                                                   RasterSamplingMode mode) noexcept;
CanvasPoint subpixel_to_uv_fit_point(int px,
                                     int py,
                                     int subsamples,
                                     RasterSamplingMode mode) noexcept;

// 隔离多边形 6x6 子采样光栅器（支持 CurrentLegacy 与 CandidateHalfCellFixed 两种模式）。
TransformResult<RasterCoverageGrid> rasterize_polygons_isolated(
    const std::vector<RasterPolygon>& polygons,
    const WorldGridTransform& transform,
    RasterSamplingMode mode,
    int subsamples = kDefaultRasterSubsamples);

// 统计两份同尺寸覆盖率网格发生变化的格数（用于核对主岛 3,195 格覆盖变化）。
// B0-B：异尺寸或空网格返回失败而非 0u，防止调用方把非法输入误判为零差异。
TransformResult<std::size_t> count_changed_coverage_cells(const RasterCoverageGrid& a,
                                                          const RasterCoverageGrid& b,
                                                          float eps = 1e-6f);

// --------------------------- 3x3 孔洞质心误差与统计汇总 ---------------------------

struct HoleCentroidSample {
    WorldCell reference_cell{};
    bool evaluable = false;
    double offset_col = 0.0;
    double offset_row = 0.0;
    double distance_cells = 0.0;
    double total_weight = 0.0;
    std::string reject_reason;
};

// 计算参考整数格周围 3x3 邻域的 (1 - coverage) 加权相对质心。
// 若参考格越界或 3x3 总权重为零，标记 evaluable = false 拒绝评估，绝不除以零。
HoleCentroidSample evaluate_hole_centroid_3x3(const RasterCoverageGrid& grid,
                                              const WorldGridTransform& transform,
                                              WorldCell reference_cell);

struct AlignmentSampleRow {
    WorldCell cell{};
    bool evaluable = true;
    double offset_col = 0.0;
    double offset_row = 0.0;
    double distance_cells = 0.0;
    std::string reject_reason;
};

struct AlignmentMetrics {
    std::size_t total_count = 0;
    std::size_t evaluable_count = 0;
    std::size_t rejected_count = 0;
    double median_offset_col = 0.0;
    double median_offset_row = 0.0;
    double median_distance_cells = 0.0;
    double p95_distance_cells = 0.0;
    double max_distance_cells = 0.0;
};

// 线性插值百分位（与 numpy percentile linear 口径一致，q in [0, 100]）。
double linear_percentile(std::vector<double> values, double q);

// 汇总单组样本：保留拒绝数并仅对可评估样本计算分量中位数、欧氏距离中位数与线性插值 P95。
AlignmentMetrics summarize_alignment_samples(const std::vector<AlignmentSampleRow>& rows);

} // namespace petit::blueprint
