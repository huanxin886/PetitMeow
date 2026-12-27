#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "petit/blueprint/world_grid_transform.hpp"

namespace petit::blueprint {

inline constexpr std::size_t kUblkHeaderBytes = 40;
inline constexpr std::size_t kUblkMaxFileBytes = 64u * 1024u * 1024u;
inline constexpr double kUblkFreshnessToleranceS = 5.0;

inline constexpr std::uint8_t kUblkWaterNone = 0;
inline constexpr std::uint8_t kUblkWaterInland = 1;
inline constexpr std::uint8_t kUblkWaterCoastalBorder = 3;

struct UblkHeader {
    std::uint32_t map_id = 0;
    std::uint32_t scene = 0;
    std::uint32_t uid = 0;
    std::size_t payload_offset = kUblkHeaderBytes;
    std::size_t payload_length = 0;
};

// 对齐至标准 WorldGridSpec 的双晶格 UBLK 地形与铺装路面真值：
// - 5x5 顶点晶格 (Field 6 高度 / Field 7 水体)：r = gz_max_excl - vz, c = vx - gx_min；
// - 4x4 格心晶格 (Field 8 路面材质 ID)：r = gz_max_excl - 1 - gz, c = gx - gx_min，与 BTID/铺路坐标一致。
struct UblkTerrainData {
    UblkHeader header{};
    WorldGridSpec grid{};
    int chunk_count = 0;

    std::vector<std::uint8_t> vertex_elevation;
    std::vector<std::uint8_t> vertex_water;
    std::vector<std::uint8_t> vertex_covered;
    std::vector<std::uint8_t> elevation_covered;
    std::vector<std::uint8_t> water_covered;

    std::vector<std::uint8_t> cell_road;
    std::vector<std::uint8_t> cell_covered;
    std::vector<std::uint32_t> cell_stamp;
    std::vector<std::uint8_t> stamp_covered;

    std::size_t water_vertex_count = 0;
    std::size_t road_cell_count = 0;
    std::size_t stamp_cell_count = 0;
    std::map<std::uint8_t, std::size_t> road_material_counts;

    bool valid() const noexcept { return grid.is_valid() && cell_road.size() == static_cast<std::size_t>(grid.width) * static_cast<std::size_t>(grid.height); }

    // 按世界格坐标 (gx, gz) 查询已覆盖格的铺装路面材质 ID 或原始印花编码；越界或未覆盖返回 std::nullopt。
    std::optional<std::uint8_t> road_at_world_xy(int gx, int gz) const noexcept;
    std::optional<std::uint32_t> stamp_at_world_xy(int gx, int gz) const noexcept;

    // 按世界顶点坐标 (vx, vz) 查询已覆盖顶点的高度层或水体标记；越界或未覆盖返回 std::nullopt。
    std::optional<std::uint8_t> elevation_at_vertex(int vx, int vz) const noexcept;
    std::optional<std::uint8_t> water_at_vertex(int vx, int vz) const noexcept;
};

struct UblkParseResult {
    bool ok = false;
    std::string error;
    UblkTerrainData data{};
};

// 解析 40 字节 UBLK 文件头并核对载荷长度不越界。
std::optional<UblkHeader> parse_ublk_header(std::span<const std::uint8_t> bytes) noexcept;

// 解析内存中的 UBLK 字节流（零外部 Protobuf 依赖）。
UblkParseResult parse_ublk_bytes(std::span<const std::uint8_t> bytes,
                                 const WorldGridSpec& grid = WorldGridSpec{});

// 安全只读加载磁盘 UBLK 文件（校验大小上限与头魔数）。
UblkParseResult parse_ublk_file(const std::filesystem::path& path,
                                const WorldGridSpec& grid = WorldGridSpec{});

// UBLK 5 秒新鲜度门禁：仅当 ublk_mtime >= max(nav_mtime, btid_mtime) - tolerance_s 时信任 UBLK，
// 防止游戏退出建设后滞后未刷写的 UBLK 覆盖最新实景地形/路面。
bool should_use_ublk(double ublk_mtime_s,
                     double nav_mtime_s,
                     double btid_mtime_s,
                     double tolerance_s = kUblkFreshnessToleranceS) noexcept;

// 已知已实测的 UBLK Field 8 铺装材质 ID -> 标准材质 ID 映射（未知返回空，绝不盲猜）。
std::string_view ublk_known_road_material_id(std::uint8_t field8_id) noexcept;
std::optional<std::uint8_t> ublk_known_field8_id_for_material(std::string_view material_id) noexcept;

// 解码 UBLK Field 11 有向白线印花编码（低 14 位为基础图形 ID 19..23，高位移 14 位为顺时针旋转 0..3）为标准 stamp_id。
std::string_view ublk_decode_white_line_stamp(std::uint32_t raw_field11_val) noexcept;

} // namespace petit::blueprint
