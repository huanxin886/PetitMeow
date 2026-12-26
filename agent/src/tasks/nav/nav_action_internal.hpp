#pragma once

#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/common/runtime/error.hpp"
#include "petit/image.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/nav_types.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/tasks.hpp"
#include "nav_sweep_internal.hpp"

namespace petit::nav::action_detail {

// BPP 游戏缓存地形探测结果（跨建图初始化与增量更新复用）。
struct BppTerrainProbe {
    bool requested = false;
    bool available = false;
    bool only_unbaked_templates = false;
    std::string error;
    bpp::CacheFusion fusion;
    std::vector<std::pair<bpp::MapKey, bpp::CacheFusion>> candidates;
    bpp::PanoGridMapping mapping;
};

// 生成无 PII 不透明岛屿日志/METRIC 键，避免日志暴露原始星球名或昵称。
std::string make_opaque_island_tag(std::string_view island_id);

std::filesystem::path resolve_optional_voxel_model(const ResourceResolver* resolver);

std::string normalize_sweep_mode(std::string_view raw);

std::string bpp_source_summary(const BppTerrainProbe& probe);

std::string try_ocr_screen_uid(TaskContext& ctx, const ImageView& frame);

void save_scanned_debug_tiles(TaskContext& ctx,
                              const std::filesystem::path& island_dir,
                              const detail::SweepCaptureResult& sweep,
                              std::string_view sweep_mode);

// 当 save_debug_tiles=false 时安全清理 <island_dir>/debug_tiles/ 下残留的 .png/.json 普通文件
// （永不删除父目录、跳过符号链接与子目录、绝不触碰 overrides/）。
void cleanup_stale_debug_tiles(const std::filesystem::path& island_dir,
                               TaskContext* ctx = nullptr);

BppTerrainProbe probe_bpp_terrain(TaskContext& ctx,
                                  const std::filesystem::path& pi_root,
                                  const std::filesystem::path& game_cache_root,
                                  int scene,
                                  int map_id,
                                  int cell_px,
                                  bool enabled,
                                  std::string_view ocr_uid = {},
                                  std::string_view configured_package = {});

void warn_bpp_unavailable(TaskContext& ctx,
                          const BppTerrainProbe& probe,
                          bpp::RebuildTier tier);

bool apply_bpp_pano_mapping(TaskContext& ctx,
                            const ImageView& pano,
                            BppTerrainProbe& probe,
                            IslandMeta& meta,
                            const ChunkGridRectifyResult* chunk_rect = nullptr);

void frame_pano_to_grid_box(Image& pano_bgr,
                            IslandMeta& meta,
                            BppTerrainProbe& probe,
                            Image* grid_line_mask = nullptr);

bool try_align_and_rectify_flat_pano_to_bpp(TaskContext& ctx,
                                            const ImageView& unrect_pano,
                                            const ImageView& unrect_valid,
                                            BppTerrainProbe& probe,
                                            IslandMeta& meta,
                                            Image& io_pano,
                                            ChunkGridRectifyResult& io_chunk_rect,
                                            int target_cell_px = 0);

void fill_bpp_meta(IslandMeta& meta, const BppTerrainProbe& probe, bpp::RebuildTier tier);

GridData choose_base_grid(const BppTerrainProbe& bpp,
                          const GridData& visual,
                          bpp::RebuildTier tier);

Result<bool> commit_visual_island_generation(const std::filesystem::path& island_dir,
                                             const ImageView& pano_bgr,
                                             const ImageView& center_thumb,
                                             const IslandMeta& meta,
                                             const GridData& grid,
                                             const std::vector<MapObject>& objects,
                                             const BppTerrainProbe& bpp_probe,
                                             TaskContext* ctx = nullptr);

bool are_override_frames_compatible(const IslandMeta& prev, const IslandMeta& next) noexcept;

bool has_protected_user_overrides(const std::filesystem::path& island_dir,
                                  UserMapOverrides* out_loaded = nullptr,
                                  bool* out_file_corrupt = nullptr);

bool write_terrain_only_fallback(TaskContext& ctx,
                                 const std::filesystem::path& island_dir,
                                 const std::string& island_id,
                                 const std::string& planet_name,
                                 const std::string& dhash_hex,
                                 const BppTerrainProbe& probe,
                                 std::string_view reason);

// 判定岛屿目录是否已存在任意视觉建图产物（用于纯 B 档保护，防止覆盖 A / A+B 视觉岛缓存）。
bool has_visual_artifacts(const std::filesystem::path& dir);

} // namespace petit::nav::action_detail
