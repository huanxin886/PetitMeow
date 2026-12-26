// BPP 地图重建内部公共头：声明跨翻译单元共享的内部常量、数据结构与辅助函数（严格无环 DAG 契约）。
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/bpp_map_tuning_profile.hpp"

namespace petit::nav::bpp::detail {

inline constexpr std::uint32_t kMaxBtidRegions = 1u << 20;
inline constexpr std::int32_t kMaxNvdbPolysPerTile = 1 << 20;
inline constexpr std::int32_t kMaxNvdbVertsPerTile = 1 << 22;

using Mask = std::vector<std::uint8_t>;

struct ManifestEntry {
    std::uint64_t size = 0;
    std::uint64_t ticks = 0;
    std::string fnv1a64;
};

using ManifestMap = std::map<std::string, ManifestEntry, std::less<>>;

struct AxisLatticeFit {
    bool ok = false;
    std::map<int, std::pair<double, double>> indexed;
    double slope = 0.0;
    double intercept = 0.0;
};

// --------------------------- bpp_map_io_parse.cpp ---------------------------

int round_csharp(double v);
std::string path_key(const std::filesystem::path& p);
bool is_uid_dir_name(std::string_view name, std::string& out_uid);
bool navmesh_name_matches(std::string_view name, std::string_view prefix);
std::vector<std::string_view> layers_without_farmland();
bool solve_plane_least_squares(const std::vector<std::pair<double, double>>& xy,
                               const std::vector<std::array<float, 3>>& verts,
                               double& a,
                               double& b,
                               double& c);
void fill_polygon_cv2(Mask& mask, int w, int h, const std::vector<std::pair<int, int>>& pts);
Mask close_cross(const Mask& src, int w, int h);
std::pair<std::vector<int>, int> connected_components4(const Mask& mask, int w, int h);
bool mask_at(const Mask& m, int w, int h, int c, int r);
void mask_set(Mask& m, int w, int c, int r, bool v);

// --------------------------- bpp_map_snapshot_discovery.cpp ---------------------------

std::uint64_t next_snap_sync_seq() noexcept;
std::uint64_t file_mtime_ticks(const std::filesystem::path& path);
std::uint64_t file_size_u64(const std::filesystem::path& path);
bool has_unique_island_source(const std::vector<CacheSnapshot>& sets) noexcept;
std::vector<CacheSnapshot> select_valid_sets_for_uid(const std::vector<std::filesystem::path>& roots,
                                                     const MapKey& key,
                                                     std::string_view eff_uid,
                                                     std::vector<std::string>& rejected,
                                                     bool* out_used_relaxed);
bool path_overlaps(const std::filesystem::path& a, const std::filesystem::path& b);
bool is_sensitive_sdk_prefs_path(const std::filesystem::path& path);
std::string shell_quote(std::string_view text);
bool is_running_as_root_euid() noexcept;
bool has_android_su_binary() noexcept;
Result<bool> run_su_shell(const std::string& command);
Result<std::string> run_su_shell_capture(const std::string& command);
std::filesystem::path manifest_path_for(const std::filesystem::path& dest_root,
                                        const MapKey& key,
                                        std::string_view uid);
bool read_manifest(const std::filesystem::path& path,
                   std::string& uid,
                   std::string& source_root,
                   std::vector<std::string>& missing_layers,
                   ManifestMap& entries);
Result<bool> write_manifest(const std::filesystem::path& path,
                            std::string_view uid,
                            const std::filesystem::path& source_root,
                            const std::vector<std::string>& missing_layers,
                            const ManifestMap& entries);
bool write_snapshot_manifests_for_sets(const std::filesystem::path& destination_root,
                                       const std::filesystem::path& source_root,
                                       const MapKey& key,
                                       const std::vector<CacheSnapshot>& sets);

// --------------------------- bpp_map_rasterize.cpp ---------------------------

WorldGrid expand_world_grid_to_fit_cache(const CacheSnapshot& snapshot,
                                         const MapKey& key,
                                         const std::vector<NavPolygon>& polygons,
                                         const WorldGrid& base_grid);

// --------------------------- bpp_map_chunk_rectify.cpp ---------------------------

Rect terrain_land_bbox(const TerrainModel& model);
Rect terrain_non_deep_bbox(const TerrainModel& model);
void bgr_to_hsv_u8(std::uint8_t b, std::uint8_t g, std::uint8_t r,
                   int& h, int& s, int& v);
bool is_deep_ocean_bgr_hsv(std::uint8_t b,
                           std::uint8_t g,
                           std::uint8_t r,
                           int h,
                           int s,
                           int v,
                           const BppDeepOceanProfile& cfg) noexcept;
bool is_shallow_water_bgr_hsv(std::uint8_t b,
                              std::uint8_t g,
                              std::uint8_t r,
                              int h,
                              int s,
                              int v,
                              const BppShallowWaterProfile& cfg) noexcept;
void bgr_to_lab_u8_cv(std::uint8_t bb, std::uint8_t gg, std::uint8_t rr,
                      float& out_l, float& out_a, float& out_b) noexcept;
float percentile_vec(std::vector<float> vals, double q);
std::vector<float> gaussian_blur_2d_f32(const std::vector<float>& src, int w, int h, double sigma);
AxisLatticeFit fit_axis_lattice(const std::vector<float>& profile,
                                double period_min,
                                double period_max,
                                const BppChunkLatticeProfile& cl);
std::vector<double> materialize_lattice_lines(const AxisLatticeFit& fit,
                                              int k_start,
                                              int k_end);
std::vector<double> detect_axis_lines_with_margin(const AxisLatticeFit& fit,
                                                  int axis_len,
                                                  double margin_lo,
                                                  double margin_hi);
void rectify_to_square_chunks_impl(const ImageView& src_bgr,
                                   const ImageView& src_valid_mask,
                                   const std::vector<double>& x_lines,
                                   const std::vector<double>& y_lines,
                                   int cell_px,
                                   bool use_cubic,
                                   const BppEdgeSeaSampleProfile& edge_sea_cfg,
                                   Image& out_bgr,
                                   Image& out_valid);

} // namespace petit::nav::bpp::detail
