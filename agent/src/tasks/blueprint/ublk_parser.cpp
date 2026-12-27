#include "petit/blueprint/ublk_parser.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <limits>

namespace petit::blueprint {

namespace {

constexpr std::uint8_t kUblkMagic[4] = {'U', 'B', 'L', 'K'};

inline std::uint32_t read_u32_le(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept {
    return static_cast<std::uint32_t>(bytes[offset]) |
           (static_cast<std::uint32_t>(bytes[offset + 1]) << 8u) |
           (static_cast<std::uint32_t>(bytes[offset + 2]) << 16u) |
           (static_cast<std::uint32_t>(bytes[offset + 3]) << 24u);
}

bool read_varint(std::span<const std::uint8_t> buf, std::size_t& pos, std::uint64_t& out) noexcept {
    std::uint64_t result = 0;
    unsigned shift = 0;
    while (pos < buf.size()) {
        const std::uint8_t byte = buf[pos++];
        if (shift == 63u && byte > 1u) {
            return false;
        }
        result |= static_cast<std::uint64_t>(byte & 0x7Fu) << shift;
        if ((byte & 0x80u) == 0u) {
            out = result;
            return true;
        }
        shift += 7u;
        if (shift >= 64u) {
            return false;
        }
    }
    return false;
}

inline std::int32_t to_signed_i32(std::uint64_t val) noexcept {
    return static_cast<std::int32_t>(static_cast<std::uint32_t>(val & 0xFFFFFFFFull));
}

bool skip_wire_field(std::span<const std::uint8_t> buf, std::uint64_t wire_type, std::size_t& pos) noexcept {
    switch (wire_type) {
    case 0: {
        std::uint64_t dummy = 0;
        return read_varint(buf, pos, dummy);
    }
    case 1:
        if (pos + 8u > buf.size()) return false;
        pos += 8u;
        return true;
    case 2: {
        std::uint64_t len = 0;
        if (!read_varint(buf, pos, len)) return false;
        if (len > static_cast<std::uint64_t>(buf.size() - pos)) return false;
        pos += static_cast<std::size_t>(len);
        return true;
    }
    case 5:
        if (pos + 4u > buf.size()) return false;
        pos += 4u;
        return true;
    default:
        return false;
    }
}

bool parse_chunk_coord(std::span<const std::uint8_t> buf, int& cx, int& cz) noexcept {
    cx = 0;
    cz = 0;
    std::size_t pos = 0;
    while (pos < buf.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(buf, pos, tag)) return false;
        const std::uint64_t fn = tag >> 3u;
        const std::uint64_t wt = tag & 7u;
        if (wt == 0u) {
            std::uint64_t val = 0;
            if (!read_varint(buf, pos, val)) return false;
            if (fn == 1u) {
                cx = static_cast<int>(to_signed_i32(val));
            } else if (fn == 2u) {
                cz = static_cast<int>(to_signed_i32(val));
            }
        } else {
            if (!skip_wire_field(buf, wt, pos)) return false;
        }
    }
    return true;
}

bool parse_chunk(std::span<const std::uint8_t> chunk, UblkTerrainData& out) noexcept {
    bool has_coord = false;
    int cx = 0;
    int cz = 0;
    std::span<const std::uint8_t> f6_elev{};
    std::span<const std::uint8_t> f7_water{};
    std::span<const std::uint8_t> f8_road{};
    std::span<const std::uint8_t> f11_stamp{};

    std::size_t pos = 0;
    while (pos < chunk.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(chunk, pos, tag)) return false;
        const std::uint64_t fn = tag >> 3u;
        const std::uint64_t wt = tag & 7u;
        if (wt == 2u) {
            std::uint64_t len = 0;
            if (!read_varint(chunk, pos, len)) return false;
            if (len > static_cast<std::uint64_t>(chunk.size() - pos)) return false;
            const auto part = chunk.subspan(pos, static_cast<std::size_t>(len));
            pos += static_cast<std::size_t>(len);
            if (fn == 1u) {
                if (!parse_chunk_coord(part, cx, cz)) return false;
                has_coord = true;
            } else if (fn == 6u) {
                f6_elev = part;
            } else if (fn == 7u) {
                f7_water = part;
            } else if (fn == 8u) {
                f8_road = part;
            } else if (fn == 11u) {
                f11_stamp = part;
            }
        } else {
            if (!skip_wire_field(chunk, wt, pos)) return false;
        }
    }

    if (!has_coord) {
        return true;
    }

    const int w = out.grid.width;
    const int h = out.grid.height;
    const int gz_max_excl = out.grid.gz_min + h;
    const bool has_f6 = (f6_elev.size() == 25u);
    const bool has_f7 = (f7_water.size() == 25u);

    // 5x5 共享顶点晶格：r = gz_max_excl - vz, c = vx - gx_min
    if (has_f6 || has_f7) {
        for (int dz = 0; dz < 5; ++dz) {
            const int vz = cz * 4 + dz;
            const int r = gz_max_excl - vz;
            if (r < 0 || r >= h) continue;
            for (int dx = 0; dx < 5; ++dx) {
                const int vx = cx * 4 + dx;
                const int c = vx - out.grid.gx_min;
                if (c < 0 || c >= w) continue;
                const std::size_t dst = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(c);
                const std::size_t src = static_cast<std::size_t>(dz * 5 + dx);
                out.vertex_covered[dst] = 1u;
                if (has_f6) {
                    out.vertex_elevation[dst] = f6_elev[src];
                    out.elevation_covered[dst] = 1u;
                }
                if (has_f7) {
                    out.vertex_water[dst] = f7_water[src];
                    out.water_covered[dst] = 1u;
                }
            }
        }
    }

    // 4x4 格心晶格（路面材质 ID）：r = gz_max_excl - 1 - gz, c = gx - gx_min
    if (f8_road.size() == 16u) {
        for (int dz = 0; dz < 4; ++dz) {
            const int gz = cz * 4 + dz;
            const int r = gz_max_excl - 1 - gz;
            if (r < 0 || r >= h) continue;
            for (int dx = 0; dx < 4; ++dx) {
                const int gx = cx * 4 + dx;
                const int c = gx - out.grid.gx_min;
                if (c < 0 || c >= w) continue;
                const std::size_t dst = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(c);
                out.cell_covered[dst] = 1u;
                out.cell_road[dst] = f8_road[static_cast<std::size_t>(dz * 4 + dx)];
            }
        }
    }

    // 4x4 格心晶格（Field 11 有向白线印花：packed repeated uint32，共 16 个 varint）
    if (!f11_stamp.empty()) {
        std::uint32_t decoded[16]{};
        std::size_t sp = 0;
        std::size_t cnt = 0;
        bool ok_f11 = true;
        while (sp < f11_stamp.size() && cnt < 16u) {
            std::uint64_t val = 0;
            if (!read_varint(f11_stamp, sp, val)) {
                ok_f11 = false;
                break;
            }
            decoded[cnt++] = static_cast<std::uint32_t>(val & 0xFFFFFFFFull);
        }
        if (ok_f11 && cnt == 16u && sp == f11_stamp.size()) {
            for (int dz = 0; dz < 4; ++dz) {
                const int gz = cz * 4 + dz;
                const int r = gz_max_excl - 1 - gz;
                if (r < 0 || r >= h) continue;
                for (int dx = 0; dx < 4; ++dx) {
                    const int gx = cx * 4 + dx;
                    const int c = gx - out.grid.gx_min;
                    if (c < 0 || c >= w) continue;
                    const std::size_t dst = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                            static_cast<std::size_t>(c);
                    out.stamp_covered[dst] = 1u;
                    out.cell_stamp[dst] = decoded[static_cast<std::size_t>(dz * 4 + dx)];
                }
            }
        }
    }
    return true;
}

} // namespace

std::optional<std::uint8_t> UblkTerrainData::road_at_world_xy(int gx, int gz) const noexcept {
    if (!valid()) return std::nullopt;
    const int c = gx - grid.gx_min;
    const int r = (grid.gz_min + grid.height) - 1 - gz;
    if (r < 0 || r >= grid.height || c < 0 || c >= grid.width) return std::nullopt;
    const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(grid.width) +
                            static_cast<std::size_t>(c);
    if (cell_covered[idx] == 0u) return std::nullopt;
    return cell_road[idx];
}

std::optional<std::uint32_t> UblkTerrainData::stamp_at_world_xy(int gx, int gz) const noexcept {
    if (!valid() || cell_stamp.size() != cell_road.size() || stamp_covered.size() != cell_road.size()) {
        return std::nullopt;
    }
    const int c = gx - grid.gx_min;
    const int r = (grid.gz_min + grid.height) - 1 - gz;
    if (r < 0 || r >= grid.height || c < 0 || c >= grid.width) return std::nullopt;
    const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(grid.width) +
                            static_cast<std::size_t>(c);
    if (stamp_covered[idx] == 0u) return std::nullopt;
    return cell_stamp[idx];
}

std::optional<std::uint8_t> UblkTerrainData::elevation_at_vertex(int vx, int vz) const noexcept {
    if (!valid()) return std::nullopt;
    const int c = vx - grid.gx_min;
    const int r = (grid.gz_min + grid.height) - vz;
    if (r < 0 || r >= grid.height || c < 0 || c >= grid.width) return std::nullopt;
    const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(grid.width) +
                            static_cast<std::size_t>(c);
    if (elevation_covered[idx] == 0u) return std::nullopt;
    return vertex_elevation[idx];
}

std::optional<std::uint8_t> UblkTerrainData::water_at_vertex(int vx, int vz) const noexcept {
    if (!valid()) return std::nullopt;
    const int c = vx - grid.gx_min;
    const int r = (grid.gz_min + grid.height) - vz;
    if (r < 0 || r >= grid.height || c < 0 || c >= grid.width) return std::nullopt;
    const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(grid.width) +
                            static_cast<std::size_t>(c);
    if (water_covered[idx] == 0u) return std::nullopt;
    return vertex_water[idx];
}

std::optional<UblkHeader> parse_ublk_header(std::span<const std::uint8_t> bytes) noexcept {
    if (bytes.size() < kUblkHeaderBytes) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < 4u; ++i) {
        if (bytes[i] != kUblkMagic[i]) {
            return std::nullopt;
        }
    }
    UblkHeader hdr{};
    hdr.map_id = read_u32_le(bytes, 4u);
    hdr.scene = read_u32_le(bytes, 8u);
    hdr.uid = read_u32_le(bytes, 12u);
    const std::uint32_t payload_len = read_u32_le(bytes, 36u);
    const std::size_t avail = bytes.size() - kUblkHeaderBytes;
    if (payload_len > avail) {
        return std::nullopt;
    }
    hdr.payload_offset = kUblkHeaderBytes;
    hdr.payload_length = (payload_len > 0u) ? static_cast<std::size_t>(payload_len) : avail;
    if (hdr.payload_length == 0u) {
        return std::nullopt;
    }
    return hdr;
}

UblkParseResult parse_ublk_bytes(std::span<const std::uint8_t> bytes, const WorldGridSpec& grid) {
    UblkParseResult res{};
    if (!grid.is_valid()) {
        res.error = "ublk: invalid world grid spec";
        return res;
    }
    const auto hdr = parse_ublk_header(bytes);
    if (!hdr.has_value()) {
        res.error = "ublk: invalid 40-byte UBLK header";
        return res;
    }

    const std::size_t area = static_cast<std::size_t>(grid.width) * static_cast<std::size_t>(grid.height);
    res.data.header = *hdr;
    res.data.grid = grid;
    res.data.vertex_elevation.assign(area, 0u);
    res.data.vertex_water.assign(area, 0u);
    res.data.vertex_covered.assign(area, 0u);
    res.data.elevation_covered.assign(area, 0u);
    res.data.water_covered.assign(area, 0u);
    res.data.cell_road.assign(area, 0u);
    res.data.cell_covered.assign(area, 0u);
    res.data.cell_stamp.assign(area, 0u);
    res.data.stamp_covered.assign(area, 0u);

    const auto payload = bytes.subspan(hdr->payload_offset, hdr->payload_length);
    std::size_t pos = 0;
    while (pos < payload.size()) {
        std::uint64_t tag = 0;
        if (!read_varint(payload, pos, tag)) {
            res.error = "ublk: malformed protobuf tag";
            return res;
        }
        const std::uint64_t fn = tag >> 3u;
        const std::uint64_t wt = tag & 7u;
        if (fn == 1u && wt == 2u) {
            std::uint64_t len = 0;
            if (!read_varint(payload, pos, len) || len > static_cast<std::uint64_t>(payload.size() - pos)) {
                res.error = "ublk: truncated chunk entry";
                return res;
            }
            const auto chunk = payload.subspan(pos, static_cast<std::size_t>(len));
            pos += static_cast<std::size_t>(len);
            if (!parse_chunk(chunk, res.data)) {
                res.error = "ublk: malformed chunk payload";
                return res;
            }
            ++res.data.chunk_count;
        } else {
            if (!skip_wire_field(payload, wt, pos)) {
                res.error = "ublk: unsupported or truncated wire field";
                return res;
            }
        }
    }

    for (std::size_t i = 0; i < area; ++i) {
        if (res.data.vertex_covered[i] != 0u && res.data.vertex_water[i] == kUblkWaterInland) {
            ++res.data.water_vertex_count;
        }
        if (res.data.cell_covered[i] != 0u && res.data.cell_road[i] != 0u) {
            ++res.data.road_cell_count;
            ++res.data.road_material_counts[res.data.cell_road[i]];
        }
        if (res.data.stamp_covered[i] != 0u && res.data.cell_stamp[i] != 0u) {
            ++res.data.stamp_cell_count;
        }
    }
    res.ok = true;
    return res;
}

UblkParseResult parse_ublk_file(const std::filesystem::path& path, const WorldGridSpec& grid) {
    UblkParseResult res{};
    std::error_code ec;
    const auto fsize = std::filesystem::file_size(path, ec);
    if (ec || fsize < kUblkHeaderBytes || fsize > kUblkMaxFileBytes) {
        res.error = "ublk: missing or out-of-range file size";
        return res;
    }
    std::ifstream ifs(path, std::ios::binary);
    if (!ifs.is_open()) {
        res.error = "ublk: failed to open file";
        return res;
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(fsize));
    if (!ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()))) {
        res.error = "ublk: failed to read file bytes";
        return res;
    }
    return parse_ublk_bytes(buf, grid);
}

bool should_use_ublk(double ublk_mtime_s,
                     double nav_mtime_s,
                     double btid_mtime_s,
                     double tolerance_s) noexcept {
    if (!std::isfinite(ublk_mtime_s) || ublk_mtime_s <= 0.0) {
        return false;
    }
    const double tol = std::isfinite(tolerance_s) ? std::max(0.0, tolerance_s) : kUblkFreshnessToleranceS;
    double ref = 0.0;
    if (std::isfinite(nav_mtime_s) && nav_mtime_s > ref) ref = nav_mtime_s;
    if (std::isfinite(btid_mtime_s) && btid_mtime_s > ref) ref = btid_mtime_s;
    return (ublk_mtime_s + tol) >= ref;
}

std::string_view ublk_known_road_material_id(std::uint8_t field8_id) noexcept {
    switch (field8_id) {
    case 5u:
        return "tile-01-raw-sand";
    case 9u:
        return "path-cobblestone";
    case 10u:
        return "tile-11-park-stone";
    case 13u:
        return "tile-02-farm-soil";
    case 19u:
        return "tile-15-courtyard-gravel";
    case 23u:
        return "tile-21-retro-street";
    case 27u:
        return "tile-09-green-checker";
    default:
        return {};
    }
}

std::optional<std::uint8_t> ublk_known_field8_id_for_material(std::string_view material_id) noexcept {
    if (material_id == "tile-01-raw-sand" || material_id == "local-sand") {
        return static_cast<std::uint8_t>(5u);
    }
    if (material_id == "path-cobblestone") {
        return static_cast<std::uint8_t>(9u);
    }
    if (material_id == "tile-11-park-stone" || material_id == "path-park-stone") {
        return static_cast<std::uint8_t>(10u);
    }
    if (material_id == "tile-02-farm-soil" || material_id == "local-farm") {
        return static_cast<std::uint8_t>(13u);
    }
    if (material_id == "tile-15-courtyard-gravel" || material_id == "path-garden-stone") {
        return static_cast<std::uint8_t>(19u);
    }
    if (material_id == "tile-21-retro-street" || material_id == "retro_street") {
        return static_cast<std::uint8_t>(23u);
    }
    if (material_id == "tile-09-green-checker" || material_id == "local-checker") {
        return static_cast<std::uint8_t>(27u);
    }
    return std::nullopt;
}

std::string_view ublk_decode_white_line_stamp(std::uint32_t raw_field11_val) noexcept {
    if (raw_field11_val == 0u) return {};
    const std::uint32_t base_id = raw_field11_val & 0x3FFFu;
    const std::uint32_t rot = (raw_field11_val >> 14u) & 0x3u;
    switch (base_id) {
    case 19u: // 绿茵场 直线（rot 0/2 竖线，rot 1/3 横线）
        return (rot == 1u || rot == 3u) ? "line_h" : "line_v";
    case 20u: // 绿茵场 T 字
        switch (rot) {
        case 0u: return "tee_e";
        case 1u: return "tee_s";
        case 2u: return "tee_w";
        default: return "tee_n";
        }
    case 21u: // 绿茵场 十字
        return "cross";
    case 22u: // 绿茵场 直角弯角（已由真实钓鱼池四角核实：0=┌, 1=┐, 2=┘, 3=└）
        switch (rot) {
        case 0u: return "corner_se";
        case 1u: return "corner_sw";
        case 2u: return "corner_nw";
        default: return "corner_ne";
        }
    case 23u: // 绿茵场 弧形弯角
        switch (rot) {
        case 0u: return "arc_se";
        case 1u: return "arc_sw";
        case 2u: return "arc_nw";
        default: return "arc_ne";
        }
    default:
        return {};
    }
}

} // namespace petit::blueprint
