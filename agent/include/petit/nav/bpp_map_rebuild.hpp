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

// 安全校验 Android 包名格式（仅 [A-Za-z0-9._]、长度 3..128、含至少一个点、无连续点）。
bool is_valid_android_package_name(std::string_view pkg) noexcept;

// 解析 `PETIT_BPP_CACHE_ROOT`：按 `|` 切分多候选路径（兼容单路径且不误切 Windows 盘符 `:`），去空白并保序去重。
std::vector<std::filesystem::path> parse_bpp_cache_root_env(std::string_view raw);

// 解析非负 Android 用户空间 ID（0..999999，拒绝负数/注入字符），非法时回退 fallback。
int parse_android_user_id(std::string_view raw, int fallback = 0) noexcept;

// 从运行时环境 `PETIT_GAME_USER_ID` 解析当前目标游戏所在 Android userId（缺省/非法回退 0）。
int resolve_game_user_id() noexcept;

// 构造特权缓存同步不可用诊断文案：精确区分纯 Shizuku/shell 身份直读受限与 Root (su) 不可用。
std::string format_privileged_sync_unavailable_reason(bool is_root_euid, bool has_su);

std::vector<std::filesystem::path> collect_candidate_cache_roots(
    const std::filesystem::path& game_path = {},
    std::string_view android_package = "com.miHoYo.Planet");

std::vector<CacheSnapshot> enumerate_valid_sets(
    const std::filesystem::path& root,
    const MapKey& key,
    std::span<const std::string_view> required_layers = kRequiredLayers,
    std::string_view only_uid = {});

// 对已同步到本地目录的 BPP 文件按活跃 UID（跨根优先本号 7 层，空再本号 6 层）筛选并写 manifest。
bool finalize_synced_snapshot_manifests(
    const std::filesystem::path& destination_root,
    const std::filesystem::path& source_root,
    const MapKey& key,
    std::string_view preferred_uid = {},
    std::string_view android_package = "com.miHoYo.Planet");

CacheDiscovery discover_cache_snapshots(
    const MapKey& key = {},
    const std::filesystem::path& game_path = {},
    std::string_view android_package = "com.miHoYo.Planet",
    std::string_view preferred_uid = {});

Result<CacheSnapshot> sync_read_only_snapshot(
    const std::filesystem::path& destination_root,
    const MapKey& key = {},
    const std::filesystem::path& game_path = {},
    std::string_view android_package = "com.miHoYo.Planet",
    std::string_view preferred_uid = {});

// 权限不足时通过 root（su）把源缓存复制到 app 可读目录；agent 本身以 shell 身份运行时
// 直接读即可。复制按 (size, mtime) 增量判断，未变化文件不会重复拷贝。
Result<bool> privileged_copy_file(const std::filesystem::path& source,
                                  const std::filesystem::path& destination);

// 从已同步快照目录加载最近一次可用快照（游戏缓存被拒/卸载后的 B 侧兜底）。
Result<CacheSnapshot> load_synced_snapshot(const std::filesystem::path& destination_root,
                                           const MapKey& key = {},
                                           std::string_view preferred_uid = {});

// 解析当前游戏内实际登录账号 UID（Android 仅在特权 shell 管道内按正则/awk 提取纯数字 UID 经 stdout 返回，
// 绝不拷贝原始 mihoyo_sdk_preference.xml 或放宽权限；落盘仅保存加盐 SHA-256 哈希）。
std::string parse_uid_from_sdk_prefs_xml(std::string_view xml_text);
std::string hash_active_account_uid(std::string_view uid, std::string_view salt);
std::string resolve_active_account_uid(const std::filesystem::path& snapshot_root = {},
                                       const std::filesystem::path& game_path = {},
                                       std::string_view android_package = "com.miHoYo.Planet");
Result<bool> save_active_account_uid(const std::filesystem::path& snapshot_root,
                                     std::string_view uid);

// 生成最小权限特权 shell 命令（确定性纯函数，便于离线单测断言零 XML 复制与零放权 chmod）。
std::string build_privileged_sync_tree_command(const std::filesystem::path& destination_root,
                                               const std::filesystem::path& source_root,
                                               const MapKey& key);
std::string build_privileged_sync_scene_command(const std::filesystem::path& destination_root,
                                                const std::filesystem::path& source_root,
                                                int scene);
std::string build_privileged_extract_uid_command(std::string_view android_package);
std::string build_privileged_copy_file_command(const std::filesystem::path& source,
                                               const std::filesystem::path& destination);

// 单次同步并动态枚举指定 scene 下的所有完整地图缓存键（优先当前活跃 UID 与最新修改时间戳）。
std::vector<MapKey> discover_scene_map_keys(const std::filesystem::path& snapshot_root,
                                            int scene = 2,
                                            const std::filesystem::path& game_path = {},
                                            std::string_view android_package = "com.miHoYo.Planet",
                                            std::string_view preferred_uid = {});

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
    int cell_px = 32,
    std::string_view preferred_uid = {});

// 识别未烘焙的整块矩形模板缓存（如 2_10000032 Beach=26403 但 Navmesh 覆盖率 < 22%）。
bool is_unbaked_template_fusion(const CacheFusion& fusion) noexcept;

GridData terrain_model_to_grid_data(const TerrainModel& model);

// A+B 时保留 A 侧视觉障碍（树干/建筑），B 侧只提供地形/高程/水陆。
void overlay_visual_obstacles(GridData& base, const GridData& visual);

// PR #54 commit 5abb3f3：1:1 逐格融合 NVDB + BTID（封禁真实内陆 3D 障碍孔洞与池塘/无桥河道，放行可涉水浅滩，并用 NVDB 过滤 2D 伪建筑）。
void apply_exact_cache_nav_fusion(GridData& base,
                                  const CacheFusion& fusion,
                                  const GridData* visual = nullptr);

// PR #54 align_chunk_grid_to_world + rectify_to_square_chunks：
// 基于未拉正拼接全景图中的 16x16 绿色区块网格线，直接与完整 WorldGrid 做逐区块晶格锁定 + ±4 格逐格核验 + 单次分段正方形重采样。
struct AlignedChunkRectifyResult {
    bool aligned = false;
    Image rectified_bgr;
    Image valid_mask;
    double tile_size_px = 0.0;
    double raw_chunk_dx = 0.0;
    double raw_chunk_dy = 0.0;
    int chunks_x = 0;
    int chunks_y = 0;
    int residual_col_cells = 0;
    int residual_row_cells = 0;
    double alignment_score = 0.0;
    double iou_island = 0.0;
    std::vector<double> x_lines;
    std::vector<double> y_lines;
};

Result<AlignedChunkRectifyResult> align_and_rectify_pano_to_cache(
    const ImageView& unrectified_pano_bgr,
    const CacheFusion& fusion,
    const ImageView& unrectified_valid_mask = {},
    int target_cell_px = 0);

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
    bool chunk_locked = false;
    double iou_non_deep = 0.0;
    double iou_dry_land = 0.0;
    Rect world_land_bbox{};
    Rect pano_land_bbox{};
};

struct ChunkLatticeHint {
    bool valid = false;
    double tile_size_px = 0.0;
    double phase_x_px = 0.0;
    double phase_y_px = 0.0;
};

Result<bool> save_terrain_model_sidecar(const std::filesystem::path& island_dir,
                                        const TerrainModel& model,
                                        const CacheFusion* fusion,
                                        const PanoGridMapping& mapping,
                                        std::string_view rebuild_tier = {},
                                        bool terrain_only = false);

Result<PanoGridMapping> estimate_pano_grid_mapping(const ImageView& pano_bgr,
                                                   const TerrainModel& model,
                                                   const ChunkLatticeHint& chunk_hint = {});
PanoGridMapping full_frame_pano_grid_mapping(const ImageView& pano_bgr,
                                             int grid_w = kWorldGridWidth,
                                             int grid_h = kWorldGridHeight);
std::string terrain_stats_json(const TerrainModel& model,
                               const CacheFusion* fusion,
                               const PanoGridMapping* mapping,
                               std::string_view rebuild_tier = {},
                               bool terrain_only = false);

} // namespace petit::nav::bpp
