#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "petit/blueprint/ublk_parser.hpp"
#include "petit/blueprint/world_grid_transform.hpp"
#include "petit/types.hpp"

namespace petit::blueprint {

// 复用 world_grid_transform.hpp 中的单一真相源 kCoordinateVersion 与 WorldGridSpec。
inline constexpr int kSnapshotManifestSchemaVersion = 1;

inline constexpr std::uint32_t kBtidSupportedVersion = 2;
inline constexpr std::size_t kBtidHeaderBytes = 24;
inline constexpr std::size_t kBtidRegionHeaderBytes = 24;

inline constexpr std::size_t kNvdbHeaderBytes = 20;
inline constexpr std::int32_t kVandSupportedVersion = 16;
inline constexpr std::size_t kVandHeaderBytes = 72;
inline constexpr std::size_t kVandPolygonBytes = 32;
inline constexpr std::size_t kVandTrailerBytes = 16;
inline constexpr std::size_t kNvdbSurfaceTailBytes = 136;
inline constexpr std::uint32_t kSurfaceTypeIdPrimary = 0x00000000u;
inline constexpr std::uint32_t kSurfaceTypeIdSecondary = 0x8D60C0C3u;

// 逐层可用性 6 态（跨组冻结：未知/缺失绝不判为 KNOWN_EMPTY）。
enum class LayerAvailability : std::uint8_t {
    PRESENT = 0,
    KNOWN_EMPTY = 1,
    MISSING = 2,
    UNREADABLE = 3,
    UNVERIFIED = 4,
    INTERPOLATED = 5,
};

std::string_view to_string(LayerAvailability availability) noexcept;
std::optional<LayerAvailability> layer_availability_from_string(std::string_view text) noexcept;

enum class SnapshotLayerKind : std::uint8_t {
    Beach = 0,
    Cliff = 1,
    Farmland = 2,
    Fishing = 3,
    OpenArea = 4,
    RiverBank = 5,
    SeaCatchingArea = 6,
    Navmesh = 7,
};
inline constexpr std::size_t kSnapshotLayerCount = 8;

std::string_view to_string(SnapshotLayerKind kind) noexcept;
std::optional<SnapshotLayerKind> snapshot_layer_from_name(std::string_view name) noexcept;

enum class SnapshotDataSource : std::uint8_t {
    UNKNOWN = 0,
    READ_ONLY_GAME_CACHE = 1,
    APP_OWNED_SNAPSHOT = 2,
    OFFLINE_FIXTURE = 3,
};

std::string_view to_string(SnapshotDataSource source) noexcept;

enum class SnapshotValidity : std::uint8_t {
    VALID = 0,
    DEGRADED_READONLY = 1,
    INVALID_MISMATCH = 2,
    INVALID_INCOMPLETE = 3,
    INVALID_CORRUPTED = 4,
};

std::string_view to_string(SnapshotValidity validity) noexcept;

// 准入守卫拒绝原因枚举，供蓝图编辑器/坐标层/验收器共享消费。
enum class AcceptanceRejectReason : std::uint8_t {
    NONE = 0,
    ACCOUNT_KEY_MISMATCH = 1,
    ISLAND_INSTANCE_MISMATCH = 2,
    TEMPLATE_MAP_MISMATCH = 3,
    GAME_VERSION_MISMATCH = 4,
    COORDINATE_VERSION_MISMATCH = 5,
    WORLD_GRID_MISMATCH = 6,
    DIRECTORY_ENUM_CHANGED = 7,
    MISSING_REQUIRED_LAYER = 8,
    UNREADABLE_LAYER = 9,
    UNVERIFIED_LAYER = 10,
    INTERPOLATED_LAYER_DISALLOWED = 11,
    NAV_OPENAREA_MISMATCH = 12,
    SNAPSHOT_NOT_VALID = 13,
    TRAILER_ONLY_CHANGE_NOT_ACTIONABLE = 14,
    MANIFEST_MISSING_OR_INVALID = 15,
};

std::string_view to_string(AcceptanceRejectReason reason) noexcept;

// --------------------------- SHA-256 与匿名键 ---------------------------

std::string sha256_hex(std::span<const std::uint8_t> data);
Result<std::string> sha256_file_hex(const std::filesystem::path& path);
std::string make_anonymous_account_key(std::string_view raw_account_token,
                                       std::string_view domain_salt = "petit-blueprint-account-v1");

// --------------------------- BTID 严格解析模型 ---------------------------

struct BtidCellCoord {
    std::int16_t gx = 0;
    std::int16_t gz = 0;

    bool operator==(const BtidCellCoord&) const = default;
    bool operator<(const BtidCellCoord& other) const noexcept {
        return (gx < other.gx) || (gx == other.gx && gz < other.gz);
    }
};

struct BtidRegionInfo {
    std::uint16_t sub_id = 0;
    std::uint16_t layer_type_id = 0;
    std::int16_t bbox_gx = 0;
    std::int16_t bbox_gz = 0;
    std::int16_t bbox_w = 0;
    std::int16_t bbox_h = 0;
    float centroid_x = 0.0f;
    float centroid_z = 0.0f;
    std::uint32_t cell_count = 0;
};

struct ParsedBtid {
    std::uint32_t version = 0;
    std::uint32_t scene_id = 0;
    std::uint32_t map_id = 0;
    // 0x10 保留字段算法尚未证实，仅作诊断记录，不作为唯一版本键。
    std::uint32_t reserved_field_0x10 = 0;
    std::uint32_t region_count = 0;
    std::size_t file_size = 0;
    std::string sha256;
    std::vector<BtidRegionInfo> regions;
    std::vector<BtidCellCoord> unique_cells;
    std::size_t raw_cell_count = 0;
    std::size_t duplicate_cell_count = 0;

    std::string template_map_key() const;
};

// 严格解析 BTID：检查 24B 头、version、24B 分区头、边界/质心一致与精确文件末尾。
Result<ParsedBtid> parse_btid_strict(std::span<const std::uint8_t> data,
                                     std::string_view expected_template_map_key = {});

// --------------------------- NVDB / VAND 严格解析模型 ---------------------------

struct NavTileCoord {
    std::int32_t tx = 0;
    std::int32_t tz = 0;

    bool operator==(const NavTileCoord&) const = default;
    bool operator<(const NavTileCoord& other) const noexcept {
        return (tx < other.tx) || (tx == other.tx && tz < other.tz);
    }
};

struct NavPolygonRecord {
    std::vector<std::array<float, 3>> vertices;
    std::uint16_t flags = 0;
    std::uint8_t area = 0;
};

struct ParsedSurfaceTail {
    std::uint32_t head_type_id = 0;
    std::uint32_t tail_type_id = 0;
    std::array<float, 4> agent_params{};
    std::array<float, 3> extra_params{};
    std::array<std::uint32_t, 4> grid_params{};
    std::array<std::uint32_t, 8> reserved_slots{};
    std::array<float, 3> bounds_center{};
    std::array<float, 3> bounds_extents{};
    std::array<float, 4> rotation_quat{};
    std::array<float, 3> translation{};
    bool identity_transform = false;
};

struct ParsedNavTile {
    std::int32_t version = 0;
    NavTileCoord coord{};
    std::int32_t agent_id = 0;
    std::int32_t poly_count = 0;
    std::int32_t vert_count = 0;
    std::int32_t dmesh_count = 0;
    std::int32_t dvert_count = 0;
    std::int32_t dtri_count = 0;
    std::int32_t bv_count = 0;
    std::array<float, 3> bmin{};
    std::array<float, 3> bmax{};
    float bv_quant = 0.0f;
    std::size_t payload_size = 0;
    std::string payload_sha256;
    // 将 VAND 偏移 60..63（bmax.y）清零后的摘要，用于精确识别「仅 bmaxY 变化」。
    std::string payload_masked_bmax_y_sha256;
    std::uint32_t bmax_y_bits = 0;
    std::array<std::uint8_t, kVandTrailerBytes> trailer{};
    bool bv_trailing_zero_sentinel_skipped = false;
    std::vector<NavPolygonRecord> polygons;
};

struct ParsedNavSurface {
    std::string name;
    std::uint32_t payload_size = 0;
    std::uint32_t tile_count = 0;
    ParsedSurfaceTail tail{};
    std::map<NavTileCoord, ParsedNavTile> tiles;
};

struct ParsedNvdb {
    std::uint32_t map_id = 0;
    std::int32_t state_hash = 0;
    std::int32_t bake_hash = 0;
    std::uint32_t surface_count = 0;
    std::size_t file_size = 0;
    std::string sha256;
    std::vector<ParsedNavSurface> surfaces;
};

// 严格解析 NVDB/VAND：校验外头、Surface 边界、136B 尾部类型与单位变换、72B VAND、索引与 BVTree 末槽。
Result<ParsedNvdb> parse_nvdb_strict(std::span<const std::uint8_t> data,
                                     std::optional<std::uint32_t> expected_map_id = std::nullopt);

// --------------------------- Tile 载荷级差分 ---------------------------

enum class TileDiffKind : std::uint8_t {
    SAME_PAYLOAD_AND_TRAILER = 0,
    TRAILER_ONLY_CHANGED = 1,
    ONLY_BMAX_Y_CHANGED = 2,
    OTHER_PAYLOAD_CHANGED = 3,
    ADDED_TILE = 4,
    REMOVED_TILE = 5,
};

std::string_view to_string(TileDiffKind kind) noexcept;

struct TileDiffEntry {
    std::size_t surface_index = 0;
    NavTileCoord coord{};
    TileDiffKind kind = TileDiffKind::SAME_PAYLOAD_AND_TRAILER;
};

struct SurfaceDiffSummary {
    std::size_t surface_index = 0;
    std::string surface_name;
    std::size_t total_compared = 0;
    std::size_t same_payload_and_trailer = 0;
    std::size_t trailer_only_changed = 0;
    std::size_t only_bmax_y_changed = 0;
    std::size_t other_payload_changed = 0;
    std::size_t added_tiles = 0;
    std::size_t removed_tiles = 0;
};

struct NvdbDiffReport {
    bool comparable = false;
    std::string uncomparable_reason;
    std::string baseline_sha256;
    std::string current_sha256;
    std::vector<SurfaceDiffSummary> surfaces;
    std::vector<TileDiffEntry> changed_tiles;

    std::size_t total_trailer_only_changed() const noexcept;
    std::size_t total_only_bmax_y_changed() const noexcept;
    std::size_t total_other_payload_changed() const noexcept;
    std::size_t total_added_or_removed() const noexcept;
    bool has_actionable_geometry_change() const noexcept;
    bool is_trailer_only_change() const noexcept;
};

NvdbDiffReport diff_nvdb_payloads(const ParsedNvdb& baseline, const ParsedNvdb& current);

// 按 world-cell-v1 格心核对 NVDB Surface 0 与 OpenArea 覆盖及内部方孔一致性。
struct NavOpenAreaCrossCheck;
NavOpenAreaCrossCheck verify_nav_openarea_cross_check(const ParsedNvdb& nvdb,
                                                      const ParsedBtid& open_area,
                                                      const WorldGridSpec& grid,
                                                      bool require_square_holes_in_openarea = true);

// --------------------------- 目录枚举、去重与快照证据模型 ---------------------------

struct FileFingerprint {
    std::string rel_path;
    std::uint64_t size_bytes = 0;
    std::int64_t mtime_ns = 0;
    std::string sha256;
};

struct DuplicateFileRecord {
    std::string canonical_rel_path;
    std::string duplicate_rel_path;
    std::string sha256;
};

struct DoubleEnumAudit {
    bool consistent = false;
    bool same_size_overwrite_detected = false;
    std::size_t pre_file_count = 0;
    std::size_t post_file_count = 0;
    std::size_t unique_content_count = 0;
    std::vector<FileFingerprint> pre_files;
    std::vector<FileFingerprint> post_files;
    std::vector<DuplicateFileRecord> duplicate_files;
    std::vector<std::string> discrepancies;
};

struct LayerEvidence {
    SnapshotLayerKind kind = SnapshotLayerKind::OpenArea;
    LayerAvailability availability = LayerAvailability::MISSING;
    std::string source_rel_path;
    std::uint64_t size_bytes = 0;
    std::int64_t mtime_ns = 0;
    std::string sha256;
    std::size_t cell_or_poly_count = 0;
    std::size_t duplicate_copy_count = 0;
    std::string diagnostic;
};

struct NavOpenAreaCrossCheck {
    bool executed = false;
    bool passed = false;
    std::size_t openarea_cell_count = 0;
    std::size_t openarea_covered_by_nav = 0;
    std::size_t detected_square_holes = 0;
    std::size_t square_holes_in_openarea = 0;
    std::string diagnostic;
};

struct WorldSnapshot {
    std::string snapshot_id;
    std::string account_key;
    std::string island_instance_id;
    std::string template_map_key;
    std::string game_version;
    std::string coordinate_version = std::string(kCoordinateVersion);
    WorldGridSpec world_grid{};
    SnapshotDataSource data_source = SnapshotDataSource::UNKNOWN;
    SnapshotValidity validity = SnapshotValidity::INVALID_INCOMPLETE;
    DoubleEnumAudit enum_audit{};
    NavOpenAreaCrossCheck nav_openarea_check{};
    std::array<LayerEvidence, kSnapshotLayerCount> layers{};
    std::optional<ParsedNvdb> parsed_navmesh;
    std::map<SnapshotLayerKind, ParsedBtid> parsed_btids;
    std::optional<UblkTerrainData> parsed_ublk;
    bool ublk_fresh = false;
    std::string ublk_rel_path;
    std::vector<AcceptanceRejectReason> load_issues;
    std::vector<std::string> diagnostics;

    const LayerEvidence& layer(SnapshotLayerKind kind) const noexcept {
        return layers[static_cast<std::size_t>(kind)];
    }
    LayerEvidence& layer(SnapshotLayerKind kind) noexcept {
        return layers[static_cast<std::size_t>(kind)];
    }
};

// --------------------------- 严格加载器与准入守卫 ---------------------------

struct SnapshotLoadRequest {
    std::filesystem::path root_dir;
    std::string expected_account_key;
    std::string expected_island_instance_id;
    std::string expected_template_map_key;
    std::string expected_game_version;
    std::string expected_coordinate_version = std::string(kCoordinateVersion);
    WorldGridSpec expected_world_grid{};
    SnapshotDataSource declared_source = SnapshotDataSource::APP_OWNED_SNAPSHOT;
    bool require_manifest = true;
    bool require_square_holes_in_openarea = true;
    std::vector<SnapshotLayerKind> required_layers = {
        SnapshotLayerKind::OpenArea,
        SnapshotLayerKind::Navmesh,
    };
    // 仅供离线测试在前后两次枚举之间注入目录突变（如反例 4 同大小覆盖）。
    std::function<void()> between_enum_passes_hook;
};

struct SnapshotExpectation {
    std::string account_key;
    std::string island_instance_id;
    std::string template_map_key;
    std::string game_version;
    std::string coordinate_version = std::string(kCoordinateVersion);
    WorldGridSpec world_grid{};
    std::vector<SnapshotLayerKind> required_layers = {
        SnapshotLayerKind::OpenArea,
        SnapshotLayerKind::Navmesh,
    };
    bool require_nav_openarea_cross_check = true;
    // 可选：施工前后差分。当仅 16B 尾标变化时拒绝判定施工完工。
    const NvdbDiffReport* construction_diff = nullptr;
};

struct AcceptanceGateResult {
    bool accepted = false;
    bool allow_construction_commands = false;
    bool allow_auto_retry = false;
    bool confirm_construction_completed = false;
    std::vector<AcceptanceRejectReason> reasons;
    std::vector<std::string> diagnostics;

    bool has_reason(AcceptanceRejectReason reason) const noexcept;
};

struct AtomicCommitRequest {
    std::filesystem::path source_cache_root;
    std::filesystem::path app_snapshot_root;
    std::string snapshot_id;
    std::string account_key;
    std::string island_instance_id;
    std::string template_map_key;
    std::string game_version;
    std::string coordinate_version = std::string(kCoordinateVersion);
    WorldGridSpec world_grid{};
    std::string source_navmesh_rel_path;
    std::map<SnapshotLayerKind, std::string> source_layer_rel_paths;
};

struct AtomicCommitReceipt {
    std::string snapshot_id;
    std::string previous_snapshot_id;
    std::filesystem::path committed_snapshot_dir;
    std::filesystem::path previous_snapshot_dir;
    std::filesystem::path current_pointer_file;
    std::filesystem::path previous_pointer_file;
    std::filesystem::path manifest_file;
};

class StrictSnapshotLoader {
public:
    // 严格只读加载快照：前后两次目录枚举、SHA-256 去重、全量二进制契约解析与跨层核验，绝不跨账号/跨岛回退。
    WorldSnapshot load_snapshot(const SnapshotLoadRequest& request) const;

    // 严格准入守卫：任何身份/网格/枚举/缺层/不可读/未验证/跨层错配/仅尾标变动一律拒放施工与自动重试。
    static AcceptanceGateResult evaluate_acceptance_gate(const WorldSnapshot& snapshot,
                                                         const SnapshotExpectation& expected);

    // 只读复制源缓存到应用自有快照目录：临时目录 + 原子替换，保留上一版，严禁写游戏缓存目录。
    static Result<AtomicCommitReceipt> commit_readonly_snapshot_atomic(
        const AtomicCommitRequest& request);
};

} // namespace petit::blueprint
