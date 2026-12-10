#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/types.hpp"

namespace petit::nav::bpp {

inline constexpr int kWorldGridGxMin = 320;
inline constexpr int kWorldGridGzMin = 128;
inline constexpr int kWorldGridWidth = 208;
inline constexpr int kWorldGridHeight = 144;
inline constexpr double kWorldGridMetersPerCell = 0.6;
inline constexpr double kWorldGridOriginGx = 416.0;
inline constexpr double kWorldGridOriginGz = 208.0;

inline constexpr std::uint32_t kBtidVersion = 2;
inline constexpr std::int32_t kNvdbTileVersion = 16;
inline constexpr std::size_t kBtidHeaderBytes = 24;
inline constexpr std::size_t kNvdbHeaderBytes = 20;
inline constexpr std::size_t kNvdbTileHeaderBytes = 72;
inline constexpr std::size_t kNvdbPolygonBytes = 32;

inline constexpr std::array<std::string_view, 7> kRequiredLayers = {
    "Beach", "Cliff", "Farmland", "Fishing", "OpenArea", "RiverBank", "SeaCatchingArea",
};

struct MapKey {
    int scene = 2;
    int map_id = 10000031;
    std::string prefix() const;
};

// 地图重建档位：A+B（视觉扫图 + 游戏缓存地形）> A（仅视觉）> B（仅缓存地形）>
// original（新旧链路均不可用，保留旧缓存/走原有视觉检测）。
enum class RebuildTier { APlusB, A, B, Original };

std::string_view rebuild_tier_name(RebuildTier tier) noexcept;
RebuildTier resolve_rebuild_tier(bool visual_ok, bool cache_ok) noexcept;
bool tier_has_visual(RebuildTier tier) noexcept;
bool tier_has_terrain(RebuildTier tier) noexcept;
bool tier_allows_woodcutting(RebuildTier tier) noexcept;

struct WorldGrid {
    int gx_min = kWorldGridGxMin;
    int gz_min = kWorldGridGzMin;
    int width = kWorldGridWidth;
    int height = kWorldGridHeight;
    double meters_per_cell = kWorldGridMetersPerCell;
    double origin_gx = kWorldGridOriginGx;
    double origin_gz = kWorldGridOriginGz;

    std::pair<double, double> grid_position(double gx, double gz) const;
    std::pair<double, double> world_position(double x, double z) const;
};

struct BtidCell {
    std::int16_t gx = 0;
    std::int16_t gz = 0;
};

enum class Layer : std::uint8_t {
    Beach = 0,
    Cliff = 1,
    Farmland = 2,
    Fishing = 3,
    OpenArea = 4,
    RiverBank = 5,
    SeaCatchingArea = 6,
};
inline constexpr std::size_t kLayerCount = 7;

std::string_view layer_name(Layer layer) noexcept;
std::optional<Layer> layer_from_name(std::string_view name) noexcept;

struct LayerMask {
    int width = 0;
    int height = 0;
    std::vector<std::uint8_t> cells;

    bool empty() const {
        return width <= 0 || height <= 0 ||
               cells.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    }
    bool at(int col, int row) const {
        if (col < 0 || row < 0 || col >= width || row >= height) return false;
        return cells[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
                     static_cast<std::size_t>(col)] != 0;
    }
    void set(int col, int row, bool v) {
        if (col < 0 || row < 0 || col >= width || row >= height) return;
        cells[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
              static_cast<std::size_t>(col)] = v ? 1 : 0;
    }
    static LayerMask filled(int w, int h, bool v);
};

using LayerPathMap = std::map<std::string, std::filesystem::path, std::less<>>;

struct CacheSnapshot {
    std::filesystem::path root;              // 实际读取根（可能是同步后的 app 可读快照）
    std::filesystem::path source_root;       // 游戏缓存原始根（日志/meta 溯源）
    std::filesystem::path source_navmesh_path;
    std::string uid;
    std::filesystem::path navmesh_path;
    LayerPathMap layer_paths;
    std::vector<std::string> missing_layers;
};

struct CacheDiscovery {
    std::vector<std::filesystem::path> candidate_roots;
    std::vector<CacheSnapshot> snapshots;
    std::vector<std::string> rejected;
    bool used_relaxed_farmland = false;
};

struct NavPolygon {
    std::vector<std::array<float, 3>> vertices;
    std::uint16_t flags = 0;
};

struct NavGrid {
    int width = 0;
    int height = 0;
    std::vector<float> heights;
    std::vector<std::uint16_t> flags;
    std::vector<float> coverage;

    bool empty() const {
        return width <= 0 || height <= 0 ||
               heights.size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    }
    float height_at(int col, int row) const {
        return heights[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
                       static_cast<std::size_t>(col)];
    }
    std::uint16_t flags_at(int col, int row) const {
        return flags[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
                     static_cast<std::size_t>(col)];
    }
    float coverage_at(int col, int row) const {
        return coverage[static_cast<std::size_t>(row) * static_cast<std::size_t>(width) +
                        static_cast<std::size_t>(col)];
    }
};

enum class TerrainClass : int {
    DeepOcean = 0,
    ShallowWater = 1,
    Sand = 2,
    Grass = 3,
    Plaza = 4,
    CliffWall = 5,
    Obstacle = 6,
    Unknown = 7,
};

struct TerrainModel {
    int cell_px = 32;
    int rows = kWorldGridHeight;
    int cols = kWorldGridWidth;
    std::vector<int> terrain;
    std::vector<int> elevation;
    std::vector<int> cliff_mask;
    std::vector<int> walkable;
    std::array<int, 8> class_counts{};
    std::array<int, 4> elevation_counts{};
    int beach_cells = 0;
    int fishing_cells = 0;
    int cliff_cells = 0;
    int farmland_cells = 0;
    int grass_cells = 0;

    bool empty() const {
        return cols <= 0 || rows <= 0 ||
               terrain.size() != static_cast<std::size_t>(cols) * static_cast<std::size_t>(rows);
    }
    int at(int col, int row) const {
        return terrain[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols) +
                       static_cast<std::size_t>(col)];
    }
    int elevation_at(int col, int row) const {
        return elevation[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols) +
                         static_cast<std::size_t>(col)];
    }
    int cliff_at(int col, int row) const {
        return cliff_mask[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols) +
                          static_cast<std::size_t>(col)];
    }
    int walkable_at(int col, int row) const {
        return walkable[static_cast<std::size_t>(row) * static_cast<std::size_t>(cols) +
                        static_cast<std::size_t>(col)];
    }
};

struct LayerMasks {
    std::array<LayerMask, kLayerCount> masks;
    std::array<bool, kLayerCount> present{};

    const LayerMask& get(Layer layer) const {
        return masks[static_cast<std::size_t>(layer)];
    }
    bool has(Layer layer) const { return present[static_cast<std::size_t>(layer)]; }
};

Result<std::vector<BtidCell>> parse_btid(std::span<const std::uint8_t> data,
                                         const MapKey* key = nullptr);
Result<std::vector<NavPolygon>> parse_nvdb(std::span<const std::uint8_t> data,
                                           int surface = 0,
                                           const MapKey* key = nullptr);
Result<std::vector<std::uint8_t>> read_file_bytes(const std::filesystem::path& path);

std::vector<std::filesystem::path> collect_candidate_cache_roots(
    const std::filesystem::path& game_path = {},
    std::string_view android_package = "com.miHoYo.Planet");

std::vector<CacheSnapshot> enumerate_valid_sets(
    const std::filesystem::path& root,
    const MapKey& key,
    std::span<const std::string_view> required_layers = kRequiredLayers);

CacheDiscovery discover_cache_snapshots(
    const MapKey& key = {},
    const std::filesystem::path& game_path = {},
    std::string_view android_package = "com.miHoYo.Planet");

Result<CacheSnapshot> sync_read_only_snapshot(
    const std::filesystem::path& destination_root,
    const MapKey& key = {},
    const std::filesystem::path& game_path = {},
    std::string_view android_package = "com.miHoYo.Planet");

// 权限不足时通过 root（su）把源缓存复制到 app 可读目录；agent 本身以 shell 身份运行时
// 直接读即可。复制按 (size, mtime) 增量判断，未变化文件不会重复拷贝。
Result<bool> privileged_copy_file(const std::filesystem::path& source,
                                  const std::filesystem::path& destination);

// 从已同步快照目录加载最近一次可用快照（游戏缓存被拒/卸载后的 B 侧兜底）。
Result<CacheSnapshot> load_synced_snapshot(const std::filesystem::path& destination_root,
                                           const MapKey& key = {});

Result<LayerMasks> load_btid_masks(const CacheSnapshot& snapshot,
                                   const MapKey& key,
                                   const WorldGrid& grid);

Result<NavGrid> rasterize_navmesh(const std::vector<NavPolygon>& polygons,
                                  const WorldGrid& grid,
                                  int samples = 6);

Result<TerrainModel> fuse_to_terrain_model(const NavGrid& nav,
                                           const LayerMasks& layers,
                                           int cell_px = 32);

struct CacheFusion {
    CacheSnapshot snapshot;
    WorldGrid grid;
    LayerMasks layers;
    std::vector<NavPolygon> polygons;
    NavGrid nav;
    TerrainModel model;
};

Result<CacheFusion> build_fusion_from_snapshot(const CacheSnapshot& snapshot,
                                               const MapKey& key = {},
                                               const WorldGrid& grid = {},
                                               int cell_px = 32);

Result<CacheFusion> build_fusion_from_game_cache(
    const std::filesystem::path& snapshot_root,
    const MapKey& key = {},
    const std::filesystem::path& game_path = {},
    std::string_view android_package = "com.miHoYo.Planet",
    int cell_px = 32);

GridData terrain_model_to_grid_data(const TerrainModel& model);

// A+B 时保留 A 侧视觉障碍（树干/建筑），B 侧只提供地形/高程/水陆。
void overlay_visual_obstacles(GridData& base, const GridData& visual);

Result<bool> save_terrain_model_sidecar(const std::filesystem::path& island_dir,
                                        const TerrainModel& model,
                                        const CacheFusion* fusion,
                                        double tile_size_px,
                                        double origin_px_x,
                                        double origin_px_y,
                                        std::string_view rebuild_tier = {},
                                        bool terrain_only = false);

// B 单独可用（A 失败）时只产出 grid.bin + bpp_terrain.json + terrain_only meta，
// 不写 pano_rect.png/objects.json；上层可寻路，砍树必须显式拒绝。
Result<bool> save_terrain_only_island(const std::filesystem::path& island_dir,
                                      const CacheFusion& fusion,
                                      std::string_view island_id,
                                      std::string_view display_name,
                                      std::string_view center_dhash,
                                      std::string_view reason);

struct PanoGridMapping {
    double tile_size_px = 0.0;
    double origin_px_x = 0.0;
    double origin_px_y = 0.0;
    double scale_x = 0.0;
    double scale_y = 0.0;
    double anisotropy = 0.0;
    bool used_land_bbox = false;
    Rect world_land_bbox{};
    Rect pano_land_bbox{};
};

Result<PanoGridMapping> estimate_pano_grid_mapping(const ImageView& pano_bgr,
                                                   const TerrainModel& model);
PanoGridMapping full_frame_pano_grid_mapping(const ImageView& pano_bgr);
std::string terrain_stats_json(const TerrainModel& model,
                               const CacheFusion* fusion,
                               const PanoGridMapping* mapping,
                               std::string_view rebuild_tier = {},
                               bool terrain_only = false);

} // namespace petit::nav::bpp
