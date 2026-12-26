#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

#include "petit/image.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/terrain_zones.hpp"
#include "petit/types.hpp"

namespace petit::nav {

inline constexpr std::size_t kMaxIslandIdLen = 96;
inline constexpr std::uint16_t kGridBinVersion = 1;
inline constexpr std::uint16_t kGridBinFlagZlib = 0x0001u;
inline constexpr double kDefaultMinimapMaxHz = 12.0;

// 严格路径穿越校验：拒绝空串、>96 字节、".."、'/'、'\\'、':'、'\0' 及 ASCII 控制字符。
bool is_safe_island_id(std::string_view id);

// 返回 <piRoot>/cache/islands/<island_id>，非法 island_id 返回失败。
Result<std::filesystem::path> island_dir_path(const std::filesystem::path& pi_root,
                                              std::string_view island_id);

// 枚举 <piRoot>/cache/islands/ 下全部合法岛屿目录名（按字典序）。
std::vector<std::string> list_cached_island_ids(const std::filesystem::path& pi_root);

// 原子替换临时文件至目标（薄委托 L0 common::atomic_replace_file）。
Result<bool> atomic_replace_file(const std::filesystem::path& src,
                                 const std::filesystem::path& dst);

// 纯自包含 C++20 PNG 编码器（支持 Gray8 / BGR24->RGB / BGRA32->RGBA；
// 启用 PETIT_HAS_ZLIB 时走 zlib 压缩，否则回退标准 RFC 1950/1951 无压缩 stored block）。
Result<std::vector<std::uint8_t>> encode_png_bytes(const ImageView& img);
Result<bool> save_png_file(const std::filesystem::path& path, const ImageView& img);

// grid.bin 编解码（magic "PMGD", version 1, flags, w, h, tile_size_px, payload_size, payload）。
Result<std::vector<std::uint8_t>> encode_grid_bin(const GridData& grid, bool compress = true);
Result<GridData> decode_grid_bin(const std::uint8_t* data, std::size_t size);
Result<bool> save_grid_bin(const std::filesystem::path& path,
                           const GridData& grid,
                           bool compress = true);
Result<GridData> load_grid_bin(const std::filesystem::path& path);

// elevation.bin 编解码（magic "PMEL", version 1；独立于 grid.bin 以保证 Kotlin 侧 100% 兼容）。
Result<std::vector<std::uint8_t>> encode_grid_elevation_bin(const GridData& grid,
                                                            bool compress = true);
Result<std::vector<std::uint8_t>> decode_grid_elevation_bin(const std::uint8_t* data,
                                                            std::size_t size,
                                                            int expected_width = 0,
                                                            int expected_height = 0);
Result<bool> save_grid_elevation_bin(const std::filesystem::path& path,
                                     const GridData& grid,
                                     bool compress = true);
Result<std::vector<std::uint8_t>> load_grid_elevation_bin(const std::filesystem::path& path,
                                                          int expected_width = 0,
                                                          int expected_height = 0);

// soft_cost.bin 编解码（magic "PMSC", version 1；独立于 grid.bin 以保证 Kotlin 侧 100% 兼容）。
Result<std::vector<std::uint8_t>> encode_grid_soft_cost_bin(const GridData& grid,
                                                            bool compress = true);
Result<std::vector<float>> decode_grid_soft_cost_bin(const std::uint8_t* data,
                                                     std::size_t size,
                                                     int expected_width = 0,
                                                     int expected_height = 0);
Result<bool> save_grid_soft_cost_bin(const std::filesystem::path& path,
                                     const GridData& grid,
                                     bool compress = true);
Result<std::vector<float>> load_grid_soft_cost_bin(const std::filesystem::path& path,
                                                   int expected_width = 0,
                                                   int expected_height = 0);

// terrain_zones.bin 编解码（magic "PMTZ", version 1；24B 头内嵌 w/h/grid_gx_min/grid_gz_min + zlib 压缩）。
Result<std::vector<std::uint8_t>> encode_terrain_zones_bin(const TerrainZonesData& zones,
                                                           bool compress = true);
Result<TerrainZonesData> decode_terrain_zones_bin(const std::uint8_t* data,
                                                  std::size_t size,
                                                  int expected_width = 0,
                                                  int expected_height = 0);
Result<bool> save_terrain_zones_bin(const std::filesystem::path& path,
                                    const TerrainZonesData& zones,
                                    bool compress = true);
Result<TerrainZonesData> load_terrain_zones_bin(const std::filesystem::path& path,
                                                int expected_width = 0,
                                                int expected_height = 0);

// JSON 文件读写（schema 与 Android Kotlin IslandMapModels.kt 严格保持一致）。
std::string encode_island_meta_json(const IslandMeta& meta);
Result<bool> save_island_meta(const std::filesystem::path& path, const IslandMeta& meta);
Result<IslandMeta> load_island_meta(const std::filesystem::path& path);

std::string encode_map_objects_json(const std::vector<MapObject>& objects);
Result<bool> save_map_objects(const std::filesystem::path& path,
                              const std::vector<MapObject>& objects);
Result<std::vector<MapObject>> load_map_objects(const std::filesystem::path& path);

// 整代岛屿缓存原子代次协议（NAV-04）：全部生成产物先落盘暂存，再统一替换并最后原子提交 generation.json；
// 读取端若检测到 generation.json 须验证整代文件齐备与摘要一致，无清单的旧目录自动向后兼容降级读取。
struct IslandGenerationFile {
    std::string name;
    std::uint64_t size = 0;
    std::string fnv1a64;
    bool required = true;
};

struct IslandGenerationManifest {
    int schema_version = 1;
    std::string island_id;
    std::string generation_id;
    std::string rebuild_tier;
    bool terrain_only = false;
    std::int64_t committed_at_ms = 0;
    std::vector<IslandGenerationFile> files;
};

struct StagedIslandFile {
    std::string name;
    std::vector<std::uint8_t> bytes;
    bool required = true;
};

std::string compute_fnv1a64_hex(const std::uint8_t* data, std::size_t size);
Result<std::string> compute_file_fnv1a64_hex(const std::filesystem::path& path,
                                             std::uint64_t* out_size = nullptr);
Result<IslandGenerationManifest> load_island_generation(const std::filesystem::path& island_dir);
Result<bool> verify_island_generation(const std::filesystem::path& island_dir,
                                      IslandGenerationManifest* out_manifest = nullptr);
Result<IslandGenerationManifest> commit_island_generation(
    const std::filesystem::path& island_dir,
    std::string_view island_id,
    std::string_view rebuild_tier,
    bool terrain_only,
    const std::vector<StagedIslandFile>& staged_files,
    const std::vector<std::string>& remove_stale_files = {});

Result<bool> save_user_overrides(const std::filesystem::path& path,
                                 const UserMapOverrides& overrides);
Result<UserMapOverrides> load_user_overrides(const std::filesystem::path& path);

// 会话级动态学习障碍持久化文件（learned_obstacles.json）：
// 仅持久化二次确认后的单格中心坐标与有向步进封禁，绑定 island_id 与 map_revision 防跨代污染。
struct LearnedObstaclesData {
    int schema_version = 1;
    std::string island_id;
    std::int64_t map_revision = 0;
    std::vector<Point> cells;
    std::vector<DirectedGridStep> blocked_steps;
};

Result<bool> save_learned_obstacles(const std::filesystem::path& path,
                                    const LearnedObstaclesData& data);
Result<LearnedObstaclesData> load_learned_obstacles(const std::filesystem::path& path);

// 零重启热重载：当 <island_dir>/user_overrides.json 的 revision > current_revision 且解析成功时，
// 刷新 out_overrides 与 current_revision 并返回 true；文件缺失或半写入保持原状态返回 false。
bool poll_overrides_if_updated(const std::filesystem::path& island_dir,
                               std::int64_t& current_revision,
                               UserMapOverrides& out_overrides);

// 带锁读-改-提交：仅追加运行期误标 ID 到 runtime_false_positives，
// 保留磁盘最新用户编辑字段并递增 revision 原子写盘，绝不覆盖并发保存的用户框选/排除。
Result<UserMapOverrides> append_runtime_false_positive(
    const std::filesystem::path& island_dir,
    std::string_view island_id,
    std::string_view target_id);

Result<bool> save_calibration(const std::filesystem::path& path, const CalibrationData& calib);
Result<CalibrationData> load_calibration(const std::filesystem::path& path);

// 按 UTC+8 06:00 服务端每日重置计算日期键 "YYYY-MM-DD"（纯算术实现，线程安全）。
std::string compute_game_day_key_utc8(std::int64_t epoch_sec);

Result<bool> save_daily_progress(const std::filesystem::path& path, const DailyProgress& progress);
// 若传入非空 expected_game_day 且磁盘记录为旧日期，返回清空后的新日进度。
Result<DailyProgress> load_daily_progress(const std::filesystem::path& path,
                                          std::string_view expected_game_day = {});

Result<bool> save_minimap_state(const std::filesystem::path& path,
                                const MinimapStateSnapshot& snap);
Result<MinimapStateSnapshot> load_minimap_state(const std::filesystem::path& path);

// 识别损坏或退化的单帧残图缓存（非法尺寸、单屏 0 树等），防止拿残图盲目导航。
bool is_degenerate_island_cache(const IslandMeta& meta,
                                const std::vector<MapObject>& objects,
                                int stitched_tiles = 0);

// 限频（默认 <= 12 Hz）原子快照写出器，避免运行期频繁刷盘拖慢移动端 IO。
class MinimapStateWriter {
public:
    explicit MinimapStateWriter(std::filesystem::path path,
                                double max_hz = kDefaultMinimapMaxHz);

    const std::filesystem::path& path() const { return path_; }
    double min_interval_s() const { return min_interval_s_; }
    int write_count() const { return write_count_; }

    // 若距上次写入不足 min_interval_s 且 force == false，跳过并返回 true（out_written=false）。
    Result<bool> publish(const MinimapStateSnapshot& snap,
                         double now_s,
                         bool force = false,
                         bool* out_written = nullptr);

private:
    std::filesystem::path path_;
    double min_interval_s_ = 1.0 / kDefaultMinimapMaxHz;
    double last_write_s_ = -1e18;
    int write_count_ = 0;
};

} // namespace petit::nav
