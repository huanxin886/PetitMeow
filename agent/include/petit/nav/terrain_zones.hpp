#pragma once

#include <cstdint>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "petit/nav/nav_types.hpp"
#include "petit/types.hpp"

namespace petit::nav {

namespace bpp {
struct CacheFusion;
struct LayerMasks;
struct NavGrid;
struct WorldGrid;
} // namespace bpp

inline constexpr std::uint16_t kTerrainZonesBinVersion = 1;
inline constexpr std::int16_t kNavYMissingMm = std::numeric_limits<std::int16_t>::min();

// 每格只读地形语义位掩码（写入 terrain_zones.bin 侧车，绝不修改 grid.bin / soft_cost.bin 契约）。
struct TerrainZoneBits {
    static constexpr std::uint8_t None        = 0x00u;
    static constexpr std::uint8_t TrueShoal   = 1u << 0; // 跨岛真浅滩（已剔除海浪边薄浅滩与未烘焙小块）
    static constexpr std::uint8_t Beach       = 1u << 1; // 干沙滩
    static constexpr std::uint8_t Grass       = 1u << 2; // 内陆草地/平地（非沙滩/崖/河岸/水域）
    static constexpr std::uint8_t RiverBank   = 1u << 3; // 河岸
    static constexpr std::uint8_t Fishing     = 1u << 4; // 钓点/河道水域
    static constexpr std::uint8_t Cliff       = 1u << 5; // 悬崖
    static constexpr std::uint8_t DeepSeaExt  = 1u << 6; // 自地图四边外海泛洪的外部深海
    static constexpr std::uint8_t NavWalkable = 1u << 7; // Navmesh 可行走覆盖（cov >= walkable_cov_min && !Fishing）
};

struct TerrainZonesData {
    int width = 0;
    int height = 0;
    int grid_gx_min = 320;
    int grid_gz_min = 128;
    std::vector<std::uint8_t> bits;      // size = width * height
    std::vector<std::int16_t> nav_y_mm;  // size = width * height；kNavYMissingMm 表示无 Navmesh

    bool empty() const noexcept {
        if (width <= 0 || height <= 0) return true;
        const std::size_t n = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
        return bits.size() != n || nav_y_mm.size() != n;
    }

    bool in_bounds(int gx, int gy) const noexcept {
        return gx >= 0 && gy >= 0 && gx < width && gy < height;
    }

    std::size_t index(int gx, int gy) const noexcept {
        return static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
               static_cast<std::size_t>(gx);
    }

    std::uint8_t bits_at(int gx, int gy) const noexcept {
        if (empty() || !in_bounds(gx, gy)) return TerrainZoneBits::None;
        return bits[index(gx, gy)];
    }

    bool has_bit(int gx, int gy, std::uint8_t mask) const noexcept {
        return (bits_at(gx, gy) & mask) != 0u;
    }

    bool is_true_shoal(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::TrueShoal);
    }
    bool is_beach(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::Beach);
    }
    bool is_grass(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::Grass);
    }
    bool is_river_bank(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::RiverBank);
    }
    bool is_fishing(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::Fishing);
    }
    bool is_cliff(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::Cliff);
    }
    bool is_deep_sea_ext(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::DeepSeaExt);
    }
    bool is_nav_walkable(int gx, int gy) const noexcept {
        return has_bit(gx, gy, TerrainZoneBits::NavWalkable);
    }

    std::int16_t nav_y_mm_at(int gx, int gy) const noexcept {
        if (empty() || !in_bounds(gx, gy)) return kNavYMissingMm;
        return nav_y_mm[index(gx, gy)];
    }

    bool has_nav_y(int gx, int gy) const noexcept {
        return nav_y_mm_at(gx, gy) != kNavYMissingMm;
    }

    float nav_y_m(int gx, int gy) const noexcept {
        const std::int16_t mm = nav_y_mm_at(gx, gy);
        return (mm == kNavYMissingMm)
                   ? std::numeric_limits<float>::quiet_NaN()
                   : (static_cast<float>(mm) * 0.001f);
    }
};

struct ShoalExtractConfig {
    float nav_cov_min = 0.19f;
    float shoal_nav_y_min = -0.58f;          // 涉水安全最深高度阈值 (m)
    float deep_sea_inset_cells = 2.0f;       // 外海 D_sea 单侧内缩格数（陆地/沙滩侧零内缩）
    int min_area_cells = 64;                 // 真浅滩最小连通域面积（格）
    float primary_min_rmax = 3.2f;           // 主路径（SeaCatchingArea）最小最大内切半径（格）
    float primary_min_nav_overlap = 0.50f;   // 主路径与 W_nav 最小交集占比
    float fallback_shallow_y_max = -0.22f;   // 降级几何路径浅水高程上限 (m)
    float fallback_open_radius = 3.0f;       // 降级形态学开运算圆盘半径（剔除 r_max <= 2.83 海浪边）
    int fallback_cond_dilate_steps = 2;      // 开运算后 4-连通条件膨胀截交步数
    float fallback_min_rmax = 3.3f;          // 降级几何路径最小最大内切半径（格）
};

struct ShoalRegion {
    int id = 0;                              // 1-based 稳定序号
    int area_cells = 0;                      // 原始真浅滩连通域面积
    int safe_area_cells = 0;                 // 涉水安全域交集面积 |C_k ∩ S_safe|
    float max_radius = 0.0f;                 // r_max(C_k) 最大欧氏距离变换半径
    float nav_overlap = 0.0f;                // |C_k ∩ W_nav| / |C_k|
    bool from_fallback_geometry = false;     // true 表示经降级几何开运算提取
    Vec2d centroid{};                        // 质心（tile 坐标，优先取 safe_cells）
    Rect bbox{};                             // 连通域包围盒 (x, y, w, h)
    std::vector<Point> cells;                // 真浅滩全部栅格
    std::vector<Point> safe_cells;           // 涉水安全真浅滩格 (C_k ∩ S_safe)
};

struct ShoalExtractionResult {
    int width = 0;
    int height = 0;
    bool used_fallback_geometry = false;
    std::vector<std::uint8_t> true_shoal_mask;   // 1 = 归属任意真浅滩
    std::vector<std::uint8_t> safe_wade_mask;    // 1 = 涉水安全域 S_safe
    std::vector<std::uint8_t> deep_sea_ext_mask; // 1 = 自地图四边外海泛洪的深海 D_sea
    std::vector<ShoalRegion> regions;

    bool empty() const noexcept { return width <= 0 || height <= 0; }

    bool is_true_shoal(int gx, int gy) const noexcept {
        if (gx < 0 || gy < 0 || gx >= width || gy >= height) return false;
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(gx);
        return idx < true_shoal_mask.size() && true_shoal_mask[idx] != 0u;
    }

    bool is_safe_wade(int gx, int gy) const noexcept {
        if (gx < 0 || gy < 0 || gx >= width || gy >= height) return false;
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(gx);
        return idx < safe_wade_mask.size() && safe_wade_mask[idx] != 0u;
    }

    bool is_deep_sea_ext(int gx, int gy) const noexcept {
        if (gx < 0 || gy < 0 || gx >= width || gy >= height) return false;
        const std::size_t idx = static_cast<std::size_t>(gy) * static_cast<std::size_t>(width) +
                                static_cast<std::size_t>(gx);
        return idx < deep_sea_ext_mask.size() && deep_sea_ext_mask[idx] != 0u;
    }
};

// 双轨真浅滩分类器（BPP 原始 NavGrid + LayerMasks 输入）：
// - 有 SeaCatchingArea 层：走主路径（4-连通 + |C_k|>=64 && r_max>=3.2 && |C_k∩W_nav|/|C_k|>=0.50），绝不误回退；
// - 缺 SeaCatchingArea 层：走降级几何路径（W_nav∩(y<-0.22m) 半径 R=3 开运算 + 2 格条件膨胀截交 + |C_k|>=64 && r_max>=3.3）。
ShoalExtractionResult extract_true_shoals(const bpp::NavGrid& nav,
                                          const bpp::LayerMasks& layers,
                                          const ShoalExtractConfig& cfg = {});

// 运行期真浅滩动态裁剪（从已加载的 TerrainZonesData 按热更新 shoal_nav_y_min 与 deep_sea_inset_cells 即时重算 S_safe）。
ShoalExtractionResult extract_true_shoals(const TerrainZonesData& zones,
                                          const ShoalExtractConfig& cfg = {});

// 由 BPP CacheFusion 构建只读 TerrainZonesData（建图落盘与旧缓存内存热回退共用）。
TerrainZonesData build_terrain_zones_from_fusion(const bpp::CacheFusion& fusion,
                                                 const ShoalExtractConfig& cfg = {});

// 旧缓存无 terrain_zones.bin 时的内存即时热回退：
// 严格校验 island_dir/bpp_terrain.json（或 pano_meta.json）的 WorldGrid 尺寸、偏移与 bpp_navmesh，
// 任一维度、偏移或岛屿标识不匹配立即安全拒绝，杜绝半格/跨岛错位。
Result<TerrainZonesData> try_rebuild_terrain_zones_from_snapshot(
    const std::filesystem::path& island_dir,
    const std::filesystem::path& bpp_snapshot_root,
    const IslandMeta& meta,
    int expected_width,
    int expected_height,
    const ShoalExtractConfig& cfg = {});

} // namespace petit::nav
