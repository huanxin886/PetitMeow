#include "test_framework.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "petit/blueprint/world_grid_transform.hpp"

namespace bp = petit::blueprint;
namespace fs = std::filesystem;

namespace {

// --------------------------- 轻量只读二进制与 SHA-256 工具 ---------------------------

std::uint16_t read_le16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0]) |
           static_cast<std::uint16_t>(static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t read_le32(const std::uint8_t* p) {
    return static_cast<std::uint32_t>(p[0]) |
           (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) |
           (static_cast<std::uint32_t>(p[3]) << 24);
}

std::int16_t read_i16(const std::uint8_t* p) {
    const std::uint16_t u = read_le16(p);
    std::int16_t v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

std::int32_t read_i32(const std::uint8_t* p) {
    const std::uint32_t u = read_le32(p);
    std::int32_t v = 0;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

float read_f32(const std::uint8_t* p) {
    const std::uint32_t u = read_le32(p);
    float v = 0.0f;
    std::memcpy(&v, &u, sizeof(v));
    return v;
}

std::optional<std::vector<std::uint8_t>> read_all_bytes(const fs::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) return std::nullopt;
    const auto sz = ifs.tellg();
    if (sz < 0) return std::nullopt;
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(sz));
    ifs.seekg(0, std::ios::beg);
    if (!buf.empty()) {
        ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()));
        if (!ifs) return std::nullopt;
    }
    return buf;
}

std::string sha256_hex(const std::vector<std::uint8_t>& data) {
    static constexpr std::array<std::uint32_t, 64> kK = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
        0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
        0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
        0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
        0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
        0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
    };
    auto rotr = [](std::uint32_t x, int n) -> std::uint32_t { return (x >> n) | (x << (32 - n)); };
    std::array<std::uint32_t, 8> h = {
        0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
        0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u,
    };
    auto compress = [&](const std::uint8_t* blk) {
        std::array<std::uint32_t, 64> w{};
        for (int i = 0; i < 16; ++i) {
            w[static_cast<std::size_t>(i)] =
                (static_cast<std::uint32_t>(blk[i * 4 + 0]) << 24) |
                (static_cast<std::uint32_t>(blk[i * 4 + 1]) << 16) |
                (static_cast<std::uint32_t>(blk[i * 4 + 2]) << 8) |
                static_cast<std::uint32_t>(blk[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const auto s0 = rotr(w[static_cast<std::size_t>(i - 15)], 7) ^
                            rotr(w[static_cast<std::size_t>(i - 15)], 18) ^
                            (w[static_cast<std::size_t>(i - 15)] >> 3);
            const auto s1 = rotr(w[static_cast<std::size_t>(i - 2)], 17) ^
                            rotr(w[static_cast<std::size_t>(i - 2)], 19) ^
                            (w[static_cast<std::size_t>(i - 2)] >> 10);
            w[static_cast<std::size_t>(i)] = w[static_cast<std::size_t>(i - 16)] + s0 +
                                             w[static_cast<std::size_t>(i - 7)] + s1;
        }
        std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3];
        std::uint32_t e = h[4], f = h[5], g = h[6], hh = h[7];
        for (int i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const std::uint32_t ch = (e & f) ^ (~e & g);
            const std::uint32_t t1 = hh + S1 + ch + kK[static_cast<std::size_t>(i)] +
                                     w[static_cast<std::size_t>(i)];
            const std::uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = S0 + maj;
            hh = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h[0] += a;
        h[1] += b;
        h[2] += c;
        h[3] += d;
        h[4] += e;
        h[5] += f;
        h[6] += g;
        h[7] += hh;
    };

    const std::size_t full_blocks = data.size() / 64u;
    for (std::size_t i = 0; i < full_blocks; ++i) {
        compress(data.data() + i * 64u);
    }
    std::array<std::uint8_t, 64> tail{};
    const std::size_t rem = data.size() % 64u;
    if (rem > 0) std::memcpy(tail.data(), data.data() + full_blocks * 64u, rem);
    tail[rem] = 0x80u;
    if (rem >= 56u) {
        compress(tail.data());
        tail.fill(0);
    }
    const std::uint64_t bit_len = static_cast<std::uint64_t>(data.size()) * 8u;
    for (int i = 0; i < 8; ++i) {
        tail[56 + static_cast<std::size_t>(i)] =
            static_cast<std::uint8_t>((bit_len >> (56 - i * 8)) & 0xFFu);
    }
    compress(tail.data());

    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (std::uint32_t v : h) {
        for (int shift = 28; shift >= 0; shift -= 4) {
            out.push_back(kHex[(v >> shift) & 0xFu]);
        }
    }
    return out;
}

// 独立轻量解析 NVDB 多边形（只读对照原始样本，绝不调用或改动 bpp_map_rebuild.cpp）。
std::optional<std::vector<bp::RasterPolygon>> parse_nvdb_surface_isolated(
    const std::vector<std::uint8_t>& data,
    int target_surface,
    std::uint32_t expected_map_id) {
    if (data.size() < 20u || data[0] != 'N' || data[1] != 'V' || data[2] != 'D' || data[3] != 'B') {
        return std::nullopt;
    }
    const std::uint32_t map_id = read_le32(data.data() + 4);
    const std::uint32_t surfaces = read_le32(data.data() + 16);
    if (map_id != expected_map_id || target_surface < 0 ||
        target_surface >= static_cast<int>(surfaces)) {
        return std::nullopt;
    }
    std::size_t off = 20u;
    for (int s = 0; s <= target_surface; ++s) {
        if (off + 8u > data.size()) return std::nullopt;
        const std::uint32_t size = read_le32(data.data() + off);
        const std::uint32_t name_len = read_le32(data.data() + off + 4);
        const std::size_t end = off + 4u + static_cast<std::size_t>(size);
        std::size_t cur = off + 8u + static_cast<std::size_t>(name_len);
        if (end > data.size() || cur + 4u > end) return std::nullopt;
        off = end;
        if (s < target_surface) continue;

        const std::uint32_t tile_count = read_le32(data.data() + cur);
        cur += 4u;
        std::vector<bp::RasterPolygon> polys;
        for (std::uint32_t t = 0; t < tile_count; ++t) {
            if (cur + 4u > end) return std::nullopt;
            const std::uint32_t tlen = read_le32(data.data() + cur);
            const std::size_t start = cur + 4u;
            const std::size_t next = start + static_cast<std::size_t>(tlen) + 16u;
            if (tlen < 72u || next > end) return std::nullopt;
            cur = next;
            if (data[start] != 'V' || data[start + 1] != 'A' || data[start + 2] != 'N' ||
                data[start + 3] != 'D') {
                return std::nullopt;
            }
            const std::int32_t ver = read_i32(data.data() + start + 4);
            if (ver != 16) return std::nullopt;
            const std::int32_t n_poly = read_i32(data.data() + start + 20);
            const std::int32_t n_vert = read_i32(data.data() + start + 24);
            if (n_poly < 0 || n_vert < 0) return std::nullopt;
            const std::size_t v_start = start + 72u;
            const std::size_t p_start = v_start + static_cast<std::size_t>(n_vert) * 12u;
            if (p_start + static_cast<std::size_t>(n_poly) * 32u > start + tlen) {
                return std::nullopt;
            }
            std::vector<std::array<float, 3>> verts(static_cast<std::size_t>(n_vert));
            for (std::int32_t i = 0; i < n_vert; ++i) {
                const std::uint8_t* p = data.data() + v_start + static_cast<std::size_t>(i) * 12u;
                verts[static_cast<std::size_t>(i)] = {read_f32(p), read_f32(p + 4), read_f32(p + 8)};
            }
            for (std::int32_t i = 0; i < n_poly; ++i) {
                const std::uint8_t* po = data.data() + p_start + static_cast<std::size_t>(i) * 32u;
                if (po[27] != 0u) continue;
                const std::uint8_t vc = po[28];
                if (vc < 3u || vc > 6u) return std::nullopt;
                bp::RasterPolygon poly{};
                poly.flags = read_le16(po + 24);
                poly.vertices.reserve(vc);
                for (std::uint8_t k = 0; k < vc; ++k) {
                    const std::uint16_t idx = read_le16(po + static_cast<std::size_t>(k) * 2u);
                    if (idx >= static_cast<std::uint16_t>(n_vert)) return std::nullopt;
                    poly.vertices.push_back(verts[idx]);
                }
                polys.push_back(std::move(poly));
            }
        }
        return polys;
    }
    return std::nullopt;
}

std::optional<std::set<std::pair<int, int>>> parse_btid_cells_isolated(
    const std::vector<std::uint8_t>& data,
    std::uint32_t expected_map_id) {
    if (data.size() < 24u || data[0] != 'B' || data[1] != 'T' || data[2] != 'I' || data[3] != 'D') {
        return std::nullopt;
    }
    if (read_le32(data.data() + 12) != expected_map_id) return std::nullopt;
    const std::uint32_t regions = read_le32(data.data() + 20);
    std::size_t off = 24u;
    std::set<std::pair<int, int>> cells;
    for (std::uint32_t r = 0; r < regions; ++r) {
        if (off + 24u > data.size()) return std::nullopt;
        const std::uint32_t cnt = read_le32(data.data() + off + 20);
        off += 24u;
        if (off + static_cast<std::size_t>(cnt) * 4u > data.size()) return std::nullopt;
        for (std::uint32_t i = 0; i < cnt; ++i) {
            const int gx = static_cast<int>(read_i16(data.data() + off + static_cast<std::size_t>(i) * 4u));
            const int gz = static_cast<int>(read_i16(data.data() + off + static_cast<std::size_t>(i) * 4u + 2u));
            cells.insert({gx, gz});
        }
        off += static_cast<std::size_t>(cnt) * 4u;
    }
    if (off != data.size()) return std::nullopt;
    return cells;
}

// 按 02 文档 §4 口径：在 4x4 子像素中心独立扫描线填充，四连通排除外海，提取切角孔(32)与方孔(36)。
struct ExtractedHoles {
    std::size_t total_interior_holes = 0;
    std::vector<bp::WorldCell> chamfer_holes_32;
    std::vector<bp::WorldCell> square_holes_36;
};

ExtractedHoles extract_nvdb_holes_4x(const std::vector<bp::RasterPolygon>& polys,
                                     const bp::WorldGridTransform& tf) {
    constexpr int kS = 4;
    const int sw = tf.spec().width * kS;
    const int sh = tf.spec().height * kS;
    std::vector<std::uint8_t> solid(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh), 0u);

    std::vector<std::pair<double, double>> pts;
    std::vector<double> xs;
    for (const auto& poly : polys) {
        if (poly.vertices.size() < 3u) continue;
        pts.clear();
        pts.reserve(poly.vertices.size());
        double min_y = std::numeric_limits<double>::infinity();
        double max_y = -std::numeric_limits<double>::infinity();
        for (const auto& v : poly.vertices) {
            const auto uv = tf.world_to_canvas_continuous(
                bp::WorldPoint2D{static_cast<double>(v[0]), static_cast<double>(v[2])});
            if (!uv.ok) continue;
            const double px = uv.value.u * static_cast<double>(kS);
            const double py = uv.value.v * static_cast<double>(kS);
            pts.emplace_back(px, py);
            min_y = std::min(min_y, py);
            max_y = std::max(max_y, py);
        }
        if (pts.size() < 3u) continue;
        const int r0 = std::max(0, static_cast<int>(std::floor(min_y - 0.5)));
        const int r1 = std::min(sh - 1, static_cast<int>(std::ceil(max_y - 0.5)));
        const std::size_t n = pts.size();
        for (int r = r0; r <= r1; ++r) {
            const double sy = static_cast<double>(r) + 0.5;
            xs.clear();
            for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
                const double y0 = pts[j].second;
                const double y1 = pts[i].second;
                if ((y0 > sy) != (y1 > sy)) {
                    const double x0 = pts[j].first;
                    const double x1 = pts[i].first;
                    xs.push_back(x0 + (sy - y0) * (x1 - x0) / (y1 - y0));
                }
            }
            if (xs.size() < 2u) continue;
            std::sort(xs.begin(), xs.end());
            auto* row = solid.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(sw);
            for (std::size_t k = 0; k + 1 < xs.size(); k += 2) {
                const int c0 = std::max(0, static_cast<int>(std::ceil(xs[k] - 0.5)));
                const int c1 = std::min(sw - 1, static_cast<int>(std::floor(xs[k + 1] - 0.5)));
                if (c0 <= c1) {
                    std::fill(row + c0, row + c1 + 1, static_cast<std::uint8_t>(1u));
                }
            }
        }
    }

    // 从边缘四连通漫水标记外海。
    std::vector<std::uint8_t> ext(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh), 0u);
    std::deque<std::pair<int, int>> dq;
    auto push_ext = [&](int c, int r) {
        const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(sw) +
                         static_cast<std::size_t>(c);
        if (solid[idx] == 0u && ext[idx] == 0u) {
            ext[idx] = 1u;
            dq.emplace_back(c, r);
        }
    };
    for (int c = 0; c < sw; ++c) {
        push_ext(c, 0);
        push_ext(c, sh - 1);
    }
    for (int r = 0; r < sh; ++r) {
        push_ext(0, r);
        push_ext(sw - 1, r);
    }
    static constexpr std::array<std::pair<int, int>, 4> kDirs = {{{1, 0}, {-1, 0}, {0, 1}, {0, -1}}};
    while (!dq.empty()) {
        const auto [c, r] = dq.front();
        dq.pop_front();
        for (const auto [dc, dr] : kDirs) {
            const int nc = c + dc;
            const int nr = r + dr;
            if (nc >= 0 && nc < sw && nr >= 0 && nr < sh) push_ext(nc, nr);
        }
    }

    std::vector<std::uint8_t> vis(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh), 0u);
    ExtractedHoles out{};
    for (int r = 0; r < sh; ++r) {
        for (int c = 0; c < sw; ++c) {
            const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(sw) +
                             static_cast<std::size_t>(c);
            if (solid[idx] != 0u || ext[idx] != 0u || vis[idx] != 0u) continue;
            vis[idx] = 1u;
            dq.clear();
            dq.emplace_back(c, r);
            int min_c = c, max_c = c, min_r = r, max_r = r;
            std::int64_t sum_c = 0, sum_r = 0;
            std::size_t cnt = 0;
            while (!dq.empty()) {
                const auto [x, y] = dq.front();
                dq.pop_front();
                min_c = std::min(min_c, x);
                max_c = std::max(max_c, x);
                min_r = std::min(min_r, y);
                max_r = std::max(max_r, y);
                sum_c += x;
                sum_r += y;
                ++cnt;
                for (const auto [dc, dr] : kDirs) {
                    const int nx = x + dc;
                    const int ny = y + dr;
                    if (nx < 0 || nx >= sw || ny < 0 || ny >= sh) continue;
                    const auto ni = static_cast<std::size_t>(ny) * static_cast<std::size_t>(sw) +
                                    static_cast<std::size_t>(nx);
                    if (solid[ni] == 0u && ext[ni] == 0u && vis[ni] == 0u) {
                        vis[ni] = 1u;
                        dq.emplace_back(nx, ny);
                    }
                }
            }
            ++out.total_interior_holes;
            const int bw = max_c - min_c + 1;
            const int bh = max_r - min_r + 1;
            if (bw == 6 && bh == 6 && (cnt == 32u || cnt == 36u)) {
                const double cu = (static_cast<double>(sum_c) / static_cast<double>(cnt) + 0.5) /
                                  static_cast<double>(kS);
                const double cv = (static_cast<double>(sum_r) / static_cast<double>(cnt) + 0.5) /
                                  static_cast<double>(kS);
                // 孔洞中心是连续世界几何中心，必须先还原世界坐标再按世界轴 floor，
                // 避免落在整条水平格线（如 2_10000041 实测洞 cu=80.0, cv=54.0）时直接 floor(v) 向南偏 1 格。
                const auto world_pt = tf.canvas_continuous_to_world(bp::CanvasPoint{cu, cv});
                if (world_pt.ok) {
                    const auto cell = tf.world_to_cell(world_pt.value);
                    if (cell.ok) {
                        if (cnt == 32u) out.chamfer_holes_32.push_back(cell.value);
                        if (cnt == 36u) out.square_holes_36.push_back(cell.value);
                    }
                }
            }
        }
    }
    return out;
}

struct CsvIslandStats {
    bool file_found = false;
    std::string path;
    std::string sha256;
    std::size_t paired_count = 0;
    std::size_t unpaired_count = 0;
    std::size_t malformed_rows = 0;
    double max_hypot_diff = 0.0;
    bp::AlignmentMetrics current{};
    bp::AlignmentMetrics candidate{};
    std::map<std::pair<int, int>, std::pair<bp::AlignmentSampleRow, bp::AlignmentSampleRow>> pairs;
};

CsvIslandStats load_and_recompute_csv(const fs::path& csv_path) {
    CsvIslandStats out{};
    out.path = "artifacts/" + csv_path.filename().generic_string();
    const auto bytes = read_all_bytes(csv_path);
    if (!bytes.has_value()) return out;
    out.file_found = true;
    out.sha256 = sha256_hex(*bytes);

    std::string text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    std::istringstream iss(text);
    std::string line;
    bool header = true;
    std::map<std::pair<int, int>, bp::AlignmentSampleRow> cur_map;
    std::map<std::pair<int, int>, bp::AlignmentSampleRow> cand_map;

    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        if (header) {
            header = false;
            continue;
        }
        std::vector<std::string> cols;
        std::istringstream ls(line);
        std::string tok;
        while (std::getline(ls, tok, ',')) cols.push_back(tok);
        if (cols.size() != 6u) {
            ++out.malformed_rows;
            continue;
        }
        try {
            const int gx = std::stoi(cols[0]);
            const int gz = std::stoi(cols[1]);
            const std::string& variant = cols[2];
            const double oc = std::stod(cols[3]);
            const double orow = std::stod(cols[4]);
            const double dist_csv = std::stod(cols[5]);
            const double dist_calc = std::hypot(oc, orow);
            out.max_hypot_diff = std::max(out.max_hypot_diff, std::abs(dist_calc - dist_csv));

            bp::AlignmentSampleRow row{};
            row.cell = bp::WorldCell{gx, gz};
            row.evaluable = std::isfinite(oc) && std::isfinite(orow) && std::isfinite(dist_csv);
            row.offset_col = oc;
            row.offset_row = orow;
            row.distance_cells = dist_csv;
            if (variant == "current") {
                cur_map[{gx, gz}] = row;
            } else if (variant == "candidate") {
                cand_map[{gx, gz}] = row;
            } else {
                ++out.malformed_rows;
            }
        } catch (...) {
            ++out.malformed_rows;
        }
    }

    std::vector<bp::AlignmentSampleRow> cur_rows;
    std::vector<bp::AlignmentSampleRow> cand_rows;
    for (const auto& [k, cv] : cur_map) {
        const auto it = cand_map.find(k);
        if (it == cand_map.end()) {
            ++out.unpaired_count;
            continue;
        }
        cur_rows.push_back(cv);
        cand_rows.push_back(it->second);
        out.pairs[k] = {cv, it->second};
    }
    for (const auto& [k, _] : cand_map) {
        if (cur_map.find(k) == cur_map.end()) ++out.unpaired_count;
    }

    out.paired_count = cur_rows.size();
    out.current = bp::summarize_alignment_samples(cur_rows);
    out.candidate = bp::summarize_alignment_samples(cand_rows);
    return out;
}

// 构造周围覆盖但中间留出一个指定几何孔洞（切角孔或方孔）的合成多边形集。
std::vector<bp::RasterPolygon> make_synthetic_hole_polygons(const bp::WorldGridTransform& tf,
                                                            bp::WorldCell hole_cell,
                                                            bool chamfered,
                                                            float y_base,
                                                            float slope_x,
                                                            float slope_z) {
    // 以目标格心为中心，构造 11x11 格的地面，中间挖出 1.5x1.5 格（0.9m x 0.9m）方孔或切角孔。
    const auto center_res = tf.cell_to_world_center(hole_cell);
    const double cx = center_res.value.x;
    const double cz = center_res.value.z;
    const double s = tf.spec().meters_per_cell;
    const double outer = 5.5 * s;
    const double inner = 0.75 * s; // 1.5 格边长 -> 4x 采样下 6x6 子像素
    const double bevel = chamfered ? (0.25 * s) : 0.0; // 切去四角各 0.25 格 -> 32 子像素

    auto make_pt = [&](double x, double z) -> std::array<float, 3> {
        const double y = static_cast<double>(y_base) + slope_x * (x - cx) + slope_z * (z - cz);
        return {static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)};
    };
    auto make_quad = [&](double x0, double z0, double x1, double z1,
                         double x2, double z2, double x3, double z3) {
        bp::RasterPolygon p{};
        p.flags = 1u;
        p.vertices = {make_pt(x0, z0), make_pt(x1, z1), make_pt(x2, z2), make_pt(x3, z3)};
        return p;
    };

    std::vector<bp::RasterPolygon> polys;
    // 四周四个矩形环绕方孔 [-inner, inner]^2
    polys.push_back(make_quad(cx - outer, cz + inner, cx + outer, cz + inner,
                              cx + outer, cz + outer, cx - outer, cz + outer));
    polys.push_back(make_quad(cx - outer, cz - outer, cx + outer, cz - outer,
                              cx + outer, cz - inner, cx - outer, cz - inner));
    polys.push_back(make_quad(cx - outer, cz - inner, cx - inner, cz - inner,
                              cx - inner, cz + inner, cx - outer, cz + inner));
    polys.push_back(make_quad(cx + inner, cz - inner, cx + outer, cz - inner,
                              cx + outer, cz + inner, cx + inner, cz + inner));

    if (chamfered) {
        auto make_tri = [&](double x0, double z0, double x1, double z1, double x2, double z2) {
            bp::RasterPolygon p{};
            p.flags = 1u;
            p.vertices = {make_pt(x0, z0), make_pt(x1, z1), make_pt(x2, z2)};
            return p;
        };
        // 在方孔四个内角补回等腰直角三角形形成切角八边形孔洞。
        polys.push_back(make_tri(cx - inner, cz + inner, cx - inner + bevel, cz + inner,
                                 cx - inner, cz + inner - bevel));
        polys.push_back(make_tri(cx + inner, cz + inner, cx + inner, cz + inner - bevel,
                                 cx + inner - bevel, cz + inner));
        polys.push_back(make_tri(cx - inner, cz - inner, cx - inner, cz - inner + bevel,
                                 cx - inner + bevel, cz - inner));
        polys.push_back(make_tri(cx + inner, cz - inner, cx + inner - bevel, cz - inner,
                                 cx + inner, cz - inner + bevel));
    }
    return polys;
}

std::string sha256_hex_string(std::string_view text) {
    std::vector<std::uint8_t> buf(text.size());
    if (!text.empty()) std::memcpy(buf.data(), text.data(), text.size());
    return sha256_hex(buf);
}

// 脱敏路径/文件名中的账号目录段（Uid_<digits> -> <redacted>），确保报告零裸 UID。
std::string redact_account_segments(std::string text) {
    std::string out;
    out.reserve(text.size());
    std::size_t i = 0;
    while (i < text.size()) {
        if (i + 4 < text.size() && text[i] == 'U' && text[i + 1] == 'i' &&
            text[i + 2] == 'd' && text[i + 3] == '_' &&
            text[i + 4] >= '0' && text[i + 4] <= '9') {
            out += "<redacted>";
            i += 4;
            while (i < text.size() && text[i] >= '0' && text[i] <= '9') ++i;
            continue;
        }
        out.push_back(text[i++]);
    }
    return out;
}

std::string redact_rel_path(const fs::path& file_path, const fs::path& root) {
    std::error_code ec;
    fs::path rel = fs::relative(file_path, root, ec);
    if (ec || rel.empty()) rel = file_path.filename();
    return redact_account_segments(rel.generic_string());
}

// 从只读 manifest 动态提取账号标识并立即不可逆匿名化为 acct_<sha256前16位>。
std::string anonymize_account_key_from_manifest(const fs::path& manifest_path) {
    const auto bytes = read_all_bytes(manifest_path);
    if (!bytes.has_value()) return "acct_unknown";
    std::string text(reinterpret_cast<const char*>(bytes->data()), bytes->size());
    std::istringstream iss(text);
    std::string line;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.size() > 4u && line.rfind("uid\t", 0u) == 0u) {
            const std::string raw_id = line.substr(4u);
            if (!raw_id.empty()) {
                return "acct_" + sha256_hex_string("petit-bp-anon-v1:" + raw_id).substr(0u, 16u);
            }
        }
    }
    return "acct_unknown";
}

std::optional<fs::path> find_file_by_name_and_sha256(const fs::path& root,
                                                     std::string_view filename,
                                                     std::string_view expected_sha256) {
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return std::nullopt;
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        if (entry.path().filename().generic_string() != filename) continue;
        if (expected_sha256.empty()) return entry.path();
        const auto bytes = read_all_bytes(entry.path());
        if (bytes.has_value() && sha256_hex(*bytes) == expected_sha256) {
            return entry.path();
        }
    }
    return std::nullopt;
}

std::optional<fs::path> find_manifest_for_map(const fs::path& root, std::string_view map_prefix) {
    std::error_code ec;
    if (!fs::exists(root, ec) || !fs::is_directory(root, ec)) return std::nullopt;
    const std::string prefix = "manifest_" + std::string(map_prefix) + "_";
    for (const auto& entry : fs::recursive_directory_iterator(root, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::string name = entry.path().filename().generic_string();
        if (name.size() > prefix.size() + 4u && name.rfind(prefix, 0u) == 0u &&
            name.substr(name.size() - 4u) == ".txt") {
            return entry.path();
        }
    }
    return std::nullopt;
}

struct RawRebuildIslandResult {
    std::string island_key;
    std::string account_key;
    std::string nav_file;
    std::string nav_sha256;
    std::string openarea_file;
    std::string openarea_sha256;
    std::string manifest_file;
    std::string reference_points_source;
    int surface = 0;
    std::size_t hole_count_4x = 0;
    std::size_t chamfer_count = 0;
    std::size_t square_count = 0;
    std::size_t chamfer_all9_excluded = 0;
    std::size_t chamfer_all9_excluded_shifted = 0;
    std::size_t square_in_openarea = 0;
    std::size_t changed_coverage_cells = 0;
    std::size_t wp_uv_mismatch_vertices = 0;
    std::size_t csv_compared_pairs = 0;
    std::size_t csv_missing_pairs = 0;
    double max_pointwise_diff_vs_csv = 0.0;
    bool parse_ok = false;
    bp::AlignmentMetrics current{};
    bp::AlignmentMetrics candidate{};
};

struct RawRebuildBundle {
    std::string status = "BLOCKED_MISSING_RAW_INPUTS";
    std::string snapshot_root;
    std::vector<std::string> missing_raw_inputs;
    std::vector<std::string> missing_optional_or_unexecuted;
    std::vector<RawRebuildIslandResult> runs;
};

RawRebuildIslandResult run_raw_surface_ab(
    const std::string& island_key,
    const std::string& account_key,
    const fs::path& snap_root,
    const fs::path& nav_path,
    const fs::path& oa_path,
    const fs::path& manifest_path,
    std::uint32_t map_id,
    int surface,
    const std::vector<bp::WorldCell>* override_ref_cells,
    const CsvIslandStats* csv_compare) {
    RawRebuildIslandResult r{};
    r.island_key = island_key;
    r.account_key = account_key;
    r.nav_file = redact_rel_path(nav_path, snap_root);
    r.openarea_file = redact_rel_path(oa_path, snap_root);
    r.manifest_file = redact_rel_path(manifest_path, snap_root);
    r.surface = surface;

    const auto nav_bytes = read_all_bytes(nav_path);
    const auto oa_bytes = read_all_bytes(oa_path);
    if (!nav_bytes.has_value() || !oa_bytes.has_value()) return r;
    r.nav_sha256 = sha256_hex(*nav_bytes);
    r.openarea_sha256 = sha256_hex(*oa_bytes);

    const auto polys_opt = parse_nvdb_surface_isolated(*nav_bytes, surface, map_id);
    const auto oa_opt = parse_btid_cells_isolated(*oa_bytes, map_id);
    if (!polys_opt.has_value() || !oa_opt.has_value()) return r;
    r.parse_ok = true;

    const bp::WorldGridTransform tf{};
    // 验证所有真实多边形顶点在 CandidateHalfCellFixed 下的 wp 与 (u, v) 投影逐点等价。
    for (const auto& poly : *polys_opt) {
        for (const auto& v : poly.vertices) {
            const bp::WorldPoint2D wp_in{static_cast<double>(v[0]), static_cast<double>(v[2])};
            const auto wp = tf.legacy_world_position(wp_in);
            const auto uv = tf.world_to_canvas_continuous(wp_in);
            if (!wp.ok || !uv.ok) {
                ++r.wp_uv_mismatch_vertices;
                continue;
            }
            const auto sp_wp = bp::project_wp_to_subpixel(
                wp.value, bp::kDefaultRasterSubsamples, bp::RasterSamplingMode::CandidateHalfCellFixed);
            const auto sp_uv = bp::project_uv_to_subpixel(
                uv.value, bp::kDefaultRasterSubsamples, bp::RasterSamplingMode::CandidateHalfCellFixed);
            if (sp_wp != sp_uv) ++r.wp_uv_mismatch_vertices;
        }
    }

    std::vector<bp::WorldCell> ref_cells;
    if (override_ref_cells != nullptr) {
        r.reference_points_source = "reused_from_surface_0";
        ref_cells = *override_ref_cells;
        r.chamfer_count = ref_cells.size();
    } else {
        r.reference_points_source = "extracted_4x_from_this_surface";
        const auto holes = extract_nvdb_holes_4x(*polys_opt, tf);
        r.hole_count_4x = holes.total_interior_holes;
        r.chamfer_count = holes.chamfer_holes_32.size();
        r.square_count = holes.square_holes_36.size();
        ref_cells = holes.chamfer_holes_32;

        for (const auto& cell : holes.chamfer_holes_32) {
            bool all9_ok = true;
            bool all9_shifted = true;
            for (int dg = -1; dg <= 1; ++dg) {
                for (int dz = -1; dz <= 1; ++dz) {
                    if (oa_opt->count({cell.gx + dg, cell.gz + dz}) != 0u) all9_ok = false;
                    // 旧历史脚本 63 - Z/0.6 相对正确归属向北偏 1 格（gz + 1）。
                    if (oa_opt->count({cell.gx + dg, cell.gz + 1 + dz}) != 0u) all9_shifted = false;
                }
            }
            if (all9_ok) ++r.chamfer_all9_excluded;
            if (all9_shifted) ++r.chamfer_all9_excluded_shifted;
        }
        for (const auto& cell : holes.square_holes_36) {
            if (oa_opt->count({cell.gx, cell.gz}) != 0u) ++r.square_in_openarea;
        }
    }

    const auto g_cur = bp::rasterize_polygons_isolated(
        *polys_opt, tf, bp::RasterSamplingMode::CurrentLegacy, bp::kDefaultRasterSubsamples);
    const auto g_cand = bp::rasterize_polygons_isolated(
        *polys_opt, tf, bp::RasterSamplingMode::CandidateHalfCellFixed, bp::kDefaultRasterSubsamples);
    if (!g_cur.ok || !g_cand.ok) {
        r.parse_ok = false;
        return r;
    }
    const auto diff_res = bp::count_changed_coverage_cells(g_cur.value, g_cand.value);
    if (!diff_res.ok) {
        r.parse_ok = false;
        return r;
    }
    r.changed_coverage_cells = diff_res.value;

    std::vector<bp::AlignmentSampleRow> cur_rows;
    std::vector<bp::AlignmentSampleRow> cand_rows;
    cur_rows.reserve(ref_cells.size());
    cand_rows.reserve(ref_cells.size());

    for (const auto& cell : ref_cells) {
        const auto sc = bp::evaluate_hole_centroid_3x3(g_cur.value, tf, cell);
        const auto sd = bp::evaluate_hole_centroid_3x3(g_cand.value, tf, cell);
        cur_rows.push_back(bp::AlignmentSampleRow{
            cell, sc.evaluable, sc.offset_col, sc.offset_row, sc.distance_cells, sc.reject_reason});
        cand_rows.push_back(bp::AlignmentSampleRow{
            cell, sd.evaluable, sd.offset_col, sd.offset_row, sd.distance_cells, sd.reject_reason});

        if (csv_compare != nullptr && csv_compare->file_found) {
            const auto it = csv_compare->pairs.find({cell.gx, cell.gz});
            if (it == csv_compare->pairs.end()) {
                ++r.csv_missing_pairs;
                continue;
            }
            ++r.csv_compared_pairs;
            const auto& [csv_cur, csv_cand] = it->second;
            r.max_pointwise_diff_vs_csv = std::max({
                r.max_pointwise_diff_vs_csv,
                std::abs(sc.offset_col - csv_cur.offset_col),
                std::abs(sc.offset_row - csv_cur.offset_row),
                std::abs(sc.distance_cells - csv_cur.distance_cells),
                std::abs(sd.offset_col - csv_cand.offset_col),
                std::abs(sd.offset_row - csv_cand.offset_row),
                std::abs(sd.distance_cells - csv_cand.distance_cells),
            });
        }
    }

    r.current = bp::summarize_alignment_samples(cur_rows);
    r.candidate = bp::summarize_alignment_samples(cand_rows);
    return r;
}

RawRebuildBundle execute_raw_rebuild_if_present(const CsvIslandStats& csv31,
                                                const CsvIslandStats& csv41) {
    RawRebuildBundle bundle{};
    const fs::path snap_root = "D:/Work/PetitMeow-map-lab/phone_data/bpp_snapshot";
    bundle.snapshot_root = "local_readonly_bpp_snapshot (resolved dynamically by filename + SHA-256)";

    // 通过文件名与 SHA-256 动态定位只读原始样本，源码与报告零硬编码账号 UID。
    const auto nav31_main = find_file_by_name_and_sha256(
        snap_root, "navmesh_2_10000031_979558961.nav",
        "6350dabac93e4e8890153f45757a0b67cb68f2f938003ab87f6383bd618f566c");
    const auto nav31_alt = find_file_by_name_and_sha256(
        snap_root, "navmesh_2_10000031_1810006576.nav",
        "ebe50281f3089051d53e78cf97f56d7d00db163bcc8981a57dbac22d0659c041");
    const auto oa31 = find_file_by_name_and_sha256(
        snap_root, "2_10000031_OpenArea.bin",
        "52e6ff2ef2218dc30311231a0bd7381fcdfdb2d3a28338aefe16655642f6dd73");
    const auto mf31 = find_manifest_for_map(snap_root, "2_10000031");

    const auto nav41 = find_file_by_name_and_sha256(
        snap_root, "navmesh_2_10000041_-706674099.nav",
        "a69f60bae51d368c5fe4eaa197efc3741b165780775ce2f19849bc8060ef30f2");
    const auto oa41 = find_file_by_name_and_sha256(
        snap_root, "2_10000041_OpenArea.bin",
        "81e78f63c609f02b6f9df6d1a0b920d87398f9f5f5587a4c830380720a72850c");
    const auto mf41 = find_manifest_for_map(snap_root, "2_10000041");

    const std::array<std::pair<std::string, bool>, 7> required = {{
        {"2_10000031 manifest (manifest_2_10000031_<redacted>.txt)", mf31.has_value()},
        {"2_10000031 OpenArea BTID (2_10000031_OpenArea.bin)", oa31.has_value()},
        {"2_10000031 primary NAV (navmesh_2_10000031_979558961.nav)", nav31_main.has_value()},
        {"2_10000031 mismatch control NAV (navmesh_2_10000031_1810006576.nav)", nav31_alt.has_value()},
        {"2_10000041 manifest (manifest_2_10000041_<redacted>.txt)", mf41.has_value()},
        {"2_10000041 OpenArea BTID (2_10000041_OpenArea.bin)", oa41.has_value()},
        {"2_10000041 primary NAV (navmesh_2_10000041_-706674099.nav)", nav41.has_value()},
    }};
    for (const auto& [label, present] : required) {
        if (!present) {
            bundle.missing_raw_inputs.push_back(label);
        }
    }

    // 如实登记已知缺项：两岛快照均无 Farmland.bin，且完整 E6 导航回归未对候选版执行。
    const auto farm31 = find_file_by_name_and_sha256(snap_root, "2_10000031_Farmland.bin", "");
    const auto farm41 = find_file_by_name_and_sha256(snap_root, "2_10000041_Farmland.bin", "");
    if (!farm31.has_value()) {
        bundle.missing_optional_or_unexecuted.push_back(
            "2_10000031 Farmland BTID missing (declared in manifest_2_10000031_<redacted>.txt)");
    }
    if (!farm41.has_value()) {
        bundle.missing_optional_or_unexecuted.push_back(
            "2_10000041 Farmland BTID missing (declared in manifest_2_10000041_<redacted>.txt)");
    }
    bundle.missing_optional_or_unexecuted.push_back(
        "Full E6 candidate navigation regression (A* reachability, 47 tiles, return-to-sea, box-select) NOT_EXECUTED; legacy bpp_map_rebuild.cpp untouched");

    if (!bundle.missing_raw_inputs.empty()) {
        bundle.status = "BLOCKED_MISSING_RAW_INPUTS";
        return bundle;
    }

    bundle.status = "COMPLETED_FROM_LOCAL_RAW_SNAPSHOTS";
    const std::string acct31 = anonymize_account_key_from_manifest(*mf31);
    const std::string acct41 = anonymize_account_key_from_manifest(*mf41);

    auto r31_s0 = run_raw_surface_ab(
        "2_10000031_nav_979558961_surface_0", acct31, snap_root, *nav31_main, *oa31, *mf31,
        10000031u, 0, nullptr, &csv31);
    // Surface 1 按 02 文档沿用 Surface 0 提取的同一批 40 个参考格。
    const auto nav31_bytes = read_all_bytes(*nav31_main);
    const auto polys31_s0 = parse_nvdb_surface_isolated(*nav31_bytes, 0, 10000031u);
    const bp::WorldGridTransform tf{};
    const auto holes31_s0 = extract_nvdb_holes_4x(*polys31_s0, tf);

    auto r31_s1 = run_raw_surface_ab(
        "2_10000031_nav_979558961_surface_1", acct31, snap_root, *nav31_main, *oa31, *mf31,
        10000031u, 1, &holes31_s0.chamfer_holes_32, nullptr);
    auto r31_alt = run_raw_surface_ab(
        "2_10000031_nav_1810006576_surface_0_mismatch_control", acct31, snap_root, *nav31_alt,
        *oa31, *mf31, 10000031u, 0, nullptr, &csv31);
    auto r41_s0 = run_raw_surface_ab(
        "2_10000041_nav_-706674099_surface_0", acct41, snap_root, *nav41, *oa41, *mf41,
        10000041u, 0, nullptr, &csv41);

    bundle.runs.push_back(std::move(r31_s0));
    bundle.runs.push_back(std::move(r31_s1));
    bundle.runs.push_back(std::move(r31_alt));
    bundle.runs.push_back(std::move(r41_s0));
    return bundle;
}

#if !defined(PETIT_TESTS_EXTERNAL_MAIN) && !defined(PETIT_TEST_NO_MAIN)
std::string json_escape(std::string_view s) {
    std::string out;
    out.reserve(s.size() + 8u);
    for (const char ch : s) {
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: out.push_back(ch); break;
        }
    }
    return out;
}

void write_metrics_json(std::ostringstream& oss, const bp::AlignmentMetrics& m, const std::string& indent) {
    oss << std::setprecision(12);
    oss << "{\n"
        << indent << "  \"total_count\": " << m.total_count << ",\n"
        << indent << "  \"evaluable_count\": " << m.evaluable_count << ",\n"
        << indent << "  \"rejected_count\": " << m.rejected_count << ",\n"
        << indent << "  \"median_offset_col\": " << m.median_offset_col << ",\n"
        << indent << "  \"median_offset_row\": " << m.median_offset_row << ",\n"
        << indent << "  \"median_distance_cells\": " << m.median_distance_cells << ",\n"
        << indent << "  \"p95_distance_cells\": " << m.p95_distance_cells << ",\n"
        << indent << "  \"max_distance_cells\": " << m.max_distance_cells << "\n"
        << indent << "}";
}

bool write_b0_grid_report_json(const fs::path& out_path,
                               int tests_passed,
                               int tests_failed,
                               const CsvIslandStats& csv31,
                               const CsvIslandStats& csv41,
                               const RawRebuildBundle& raw) {
    std::ostringstream oss;
    oss << std::setprecision(12);
    oss << "{\n";
    oss << "  \"schema_version\": 1,\n";
    oss << "  \"module\": \"B0.1_B0.2_world_grid_and_6x6_raster\",\n";
    oss << "  \"coordinate_version\": \"" << bp::kCoordinateVersion << "\",\n";
    oss << "  \"production_bpp_map_rebuild_modified\": false,\n";
    oss << "  \"shared_contract_constants\": {\n";
    oss << "    \"coordinate_version\": \"" << bp::kCoordinateVersion << "\",\n";
    oss << "    \"default_gx_min\": " << bp::kDefaultGxMin << ",\n";
    oss << "    \"default_gz_min\": " << bp::kDefaultGzMin << ",\n";
    oss << "    \"default_width\": " << bp::kDefaultWidth << ",\n";
    oss << "    \"default_height\": " << bp::kDefaultHeight << ",\n";
    oss << "    \"default_origin_gx\": " << bp::kDefaultOriginGx << ",\n";
    oss << "    \"default_origin_gz\": " << bp::kDefaultOriginGz << ",\n";
    oss << "    \"default_meters_per_cell\": " << bp::kDefaultMetersPerCell << ",\n";
    oss << "    \"default_raster_subsamples\": " << bp::kDefaultRasterSubsamples << ",\n";
    oss << "    \"formulas\": {\n";
    oss << "      \"gx\": \"floor(X/s + origin_gx)\",\n";
    oss << "      \"gz\": \"floor(Z/s + origin_gz)\",\n";
    oss << "      \"col\": \"gx - gx_min\",\n";
    oss << "      \"row\": \"gz_min + H - 1 - gz\",\n";
    oss << "      \"world_center_x\": \"(gx - origin_gx + 0.5) * s\",\n";
    oss << "      \"world_center_z\": \"(gz - origin_gz + 0.5) * s\",\n";
    oss << "      \"canvas_continuous_u\": \"X/s + origin_gx - gx_min\",\n";
    oss << "      \"canvas_continuous_v\": \"gz_min + H - (Z/s + origin_gz)\",\n";
    oss << "      \"candidate_px\": \"round_csharp(wp.x * n - 0.5) == round_csharp(u * n - 0.5)\",\n";
    oss << "      \"candidate_py\": \"round_csharp((wp.y + 1.0) * n - 0.5) == round_csharp(v * n - 0.5)\"\n";
    oss << "    }\n";
    oss << "  },\n";
    oss << "  \"unit_tests\": {\n";
    oss << "    \"passed\": " << tests_passed << ",\n";
    oss << "    \"failed\": " << tests_failed << ",\n";
    oss << "    \"status\": \"" << (tests_failed == 0 ? "OFFLINE_PASSED" : "FAILED") << "\"\n";
    oss << "  },\n";

    oss << "  \"csv_summary_recompute\": {\n";
    oss << "    \"status\": \""
        << ((csv31.file_found && csv41.file_found) ? "COMPLETED" : "MISSING_CSV_INPUTS") << "\",\n";
    oss << "    \"islands\": {\n";
    auto emit_csv = [&](const std::string& key, const CsvIslandStats& s, bool trailing_comma) {
        oss << "      \"" << key << "\": {\n";
        oss << "        \"file_found\": " << (s.file_found ? "true" : "false") << ",\n";
        oss << "        \"path\": \"" << json_escape(s.path) << "\",\n";
        oss << "        \"sha256\": \"" << s.sha256 << "\",\n";
        oss << "        \"paired_count\": " << s.paired_count << ",\n";
        oss << "        \"unpaired_count\": " << s.unpaired_count << ",\n";
        oss << "        \"malformed_rows\": " << s.malformed_rows << ",\n";
        oss << "        \"max_hypot_diff_vs_csv\": " << s.max_hypot_diff << ",\n";
        oss << "        \"current\": ";
        write_metrics_json(oss, s.current, "        ");
        oss << ",\n        \"candidate\": ";
        write_metrics_json(oss, s.candidate, "        ");
        oss << "\n      }" << (trailing_comma ? "," : "") << "\n";
    };
    emit_csv("2_10000031", csv31, true);
    emit_csv("2_10000041", csv41, false);
    oss << "    }\n";
    oss << "  },\n";

    oss << "  \"raw_files_independent_rebuild\": {\n";
    oss << "    \"raw_rebuild_status\": \"" << raw.status << "\",\n";
    oss << "    \"snapshot_root_readonly\": \"" << json_escape(raw.snapshot_root) << "\",\n";
    oss << "    \"farmland_layer_status\": \"MISSING\",\n";
    oss << "    \"full_e6_nav_regression_status\": \"NOT_EXECUTED\",\n";
    oss << "    \"missing_raw_inputs\": [";
    for (std::size_t i = 0; i < raw.missing_raw_inputs.size(); ++i) {
        if (i > 0) oss << ", ";
        oss << "\"" << json_escape(raw.missing_raw_inputs[i]) << "\"";
    }
    oss << "],\n";
    oss << "    \"known_gaps_and_unexecuted_items\": [\n";
    for (std::size_t i = 0; i < raw.missing_optional_or_unexecuted.size(); ++i) {
        oss << "      \"" << json_escape(raw.missing_optional_or_unexecuted[i]) << "\""
            << (i + 1 < raw.missing_optional_or_unexecuted.size() ? "," : "") << "\n";
    }
    oss << "    ],\n";
    oss << "    \"runs\": [\n";
    for (std::size_t i = 0; i < raw.runs.size(); ++i) {
        const auto& r = raw.runs[i];
        oss << "      {\n";
        oss << "        \"id\": \"" << json_escape(r.island_key) << "\",\n";
        oss << "        \"account_key\": \"" << json_escape(r.account_key) << "\",\n";
        oss << "        \"surface\": " << r.surface << ",\n";
        oss << "        \"nav_file\": \"" << json_escape(r.nav_file) << "\",\n";
        oss << "        \"nav_sha256\": \"" << r.nav_sha256 << "\",\n";
        oss << "        \"openarea_file\": \"" << json_escape(r.openarea_file) << "\",\n";
        oss << "        \"openarea_sha256\": \"" << r.openarea_sha256 << "\",\n";
        oss << "        \"manifest_file\": \"" << json_escape(r.manifest_file) << "\",\n";
        oss << "        \"reference_points_source\": \"" << json_escape(r.reference_points_source) << "\",\n";
        oss << "        \"hole_count_4x\": " << r.hole_count_4x << ",\n";
        oss << "        \"chamfer_holes_32_count\": " << r.chamfer_count << ",\n";
        oss << "        \"square_holes_36_count\": " << r.square_count << ",\n";
        oss << "        \"chamfer_all9_excluded_openarea\": " << r.chamfer_all9_excluded << ",\n";
        oss << "        \"chamfer_all9_excluded_row_shifted\": " << r.chamfer_all9_excluded_shifted << ",\n";
        oss << "        \"square_holes_in_openarea\": " << r.square_in_openarea << ",\n";
        oss << "        \"changed_coverage_cells\": " << r.changed_coverage_cells << ",\n";
        oss << "        \"wp_vs_uv_projection_mismatch_vertices\": " << r.wp_uv_mismatch_vertices << ",\n";
        oss << "        \"max_pointwise_diff_vs_csv\": " << r.max_pointwise_diff_vs_csv << ",\n";
        oss << "        \"current\": ";
        write_metrics_json(oss, r.current, "        ");
        oss << ",\n        \"candidate\": ";
        write_metrics_json(oss, r.candidate, "        ");
        oss << "\n      }" << (i + 1 < raw.runs.size() ? "," : "") << "\n";
    }
    oss << "    ]\n";
    oss << "  }\n";
    oss << "}\n";

    std::error_code ec;
    fs::create_directories(out_path.parent_path(), ec);
    std::ofstream ofs(out_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) return false;
    const std::string content = oss.str();
    ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
    return static_cast<bool>(ofs);
}
#endif

} // namespace

// --------------------------- B0.1 坐标契约与不变量测试 ---------------------------

PETIT_TEST(BlueprintGridHandComputedSampleAndPixelMapping) {
    const bp::WorldGridTransform tf{};
    EXPECT_TRUE(tf.is_valid());
    EXPECT_EQ(tf.spec().coordinate_version, std::string("world-cell-v1"));

    // 手算样例：(407, 227) <-> (87, 44) <-> (-5.1, 11.7) <-> (87.5, 44.5) <-> px (1400, 712) @16px
    const bp::WorldCell cell{407, 227};
    const auto canvas = tf.cell_to_canvas(cell);
    EXPECT_TRUE(canvas.ok);
    EXPECT_EQ(canvas.value.col, 87);
    EXPECT_EQ(canvas.value.row, 44);

    const auto cell_back = tf.canvas_to_cell(canvas.value);
    EXPECT_TRUE(cell_back.ok);
    EXPECT_EQ(cell_back.value, cell);

    const auto world_center = tf.cell_to_world_center(cell);
    EXPECT_TRUE(world_center.ok);
    EXPECT_NEAR(world_center.value.x, -5.1, 1e-12);
    EXPECT_NEAR(world_center.value.z, 11.7, 1e-12);

    const auto cell_from_world = tf.world_to_cell(world_center.value);
    EXPECT_TRUE(cell_from_world.ok);
    EXPECT_EQ(cell_from_world.value, cell);

    const auto cont = tf.world_to_canvas_continuous(world_center.value);
    EXPECT_TRUE(cont.ok);
    EXPECT_NEAR(cont.value.u, 87.5, 1e-12);
    EXPECT_NEAR(cont.value.v, 44.5, 1e-12);

    const auto world_back = tf.canvas_continuous_to_world(cont.value);
    EXPECT_TRUE(world_back.ok);
    EXPECT_NEAR(world_back.value.x, -5.1, 1e-12);
    EXPECT_NEAR(world_back.value.z, 11.7, 1e-12);

    const auto canvas_center = tf.cell_to_canvas_center(cell);
    EXPECT_TRUE(canvas_center.ok);
    EXPECT_NEAR(canvas_center.value.u, 87.5, 1e-12);
    EXPECT_NEAR(canvas_center.value.v, 44.5, 1e-12);

    const bp::CanvasPixelRect rect{0.0, 0.0, 16.0};
    const auto px = tf.canvas_point_to_pixel(cont.value, rect);
    EXPECT_TRUE(px.ok);
    EXPECT_NEAR(px.value.first, 1400.0, 1e-12);
    EXPECT_NEAR(px.value.second, 712.0, 1e-12);

    const auto cell_from_px = tf.pixel_to_cell(1400.0, 712.0, rect);
    EXPECT_TRUE(cell_from_px.ok);
    EXPECT_EQ(cell_from_px.value, cell);

    // 验证 SSOT WorldGridSpec::equals 与 7 字段位置聚合初始化兼容。
    const bp::WorldGridSpec agg{320, 128, 208, 144, 416.0, 208.0, 0.6};
    EXPECT_TRUE(agg.is_valid());
    EXPECT_TRUE(tf.spec().equals(agg));
    bp::WorldGridSpec diff_origin = agg;
    diff_origin.origin_gx += 1e-6;
    EXPECT_FALSE(tf.spec().equals(diff_origin, 1e-9));
    EXPECT_TRUE(tf.spec().equals(diff_origin, 1e-5));

    // 非法 spec 与 NaN/Inf 必须显式拒绝。
    bp::WorldGridSpec bad_ver{};
    bad_ver.coordinate_version = "legacy-v0";
    EXPECT_FALSE(bp::WorldGridTransform(bad_ver).is_valid());
    EXPECT_EQ(bp::WorldGridTransform(bad_ver).world_to_cell(0.0, 0.0).error,
              bp::TransformError::InvalidGridSpec);

    const double qnan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    EXPECT_EQ(tf.world_to_cell(qnan, 0.0).error, bp::TransformError::NonFiniteInput);
    EXPECT_EQ(tf.world_to_canvas_continuous(0.0, inf).error, bp::TransformError::NonFiniteInput);
}

PETIT_TEST(BlueprintGridBoundariesNegativeCornersExpansionAndOutOfBoundsReject) {
    const bp::WorldGridTransform tf{};
    const double s = tf.spec().meters_per_cell;

    // 1. 整数边界两侧（±1e-9）与精确水平格线归属：必须先沿世界轴 floor 再反转 Z。
    // 取无二进制舍入误差的格线：gx=416 (X=0.0), gz=228 (Z=12.0, 12.0/0.6=20.0 精确)
    const double exact_x = 0.0;
    const double exact_z = 12.0;
    EXPECT_EQ(tf.world_to_cell(exact_x, exact_z).value, (bp::WorldCell{416, 228}));
    EXPECT_EQ(tf.world_to_cell(exact_x + 1e-9, exact_z + 1e-9).value, (bp::WorldCell{416, 228}));
    EXPECT_EQ(tf.world_to_cell(exact_x - 1e-9, exact_z + 1e-9).value, (bp::WorldCell{415, 228}));
    EXPECT_EQ(tf.world_to_cell(exact_x + 1e-9, exact_z - 1e-9).value, (bp::WorldCell{416, 227}));
    EXPECT_EQ(tf.world_to_cell(exact_x - 1e-9, exact_z - 1e-9).value, (bp::WorldCell{415, 227}));

    // 水平格线上 world_to_canvas_cell 返回 row=43，而直接 floor(v) 会误得 44（向南错一格）。
    const auto exact_cc = tf.world_to_canvas_cell(bp::WorldPoint2D{exact_x, exact_z});
    const auto exact_uv = tf.world_to_canvas_continuous(bp::WorldPoint2D{exact_x, exact_z});
    EXPECT_TRUE(exact_cc.ok && exact_uv.ok);
    EXPECT_EQ(exact_cc.value.col, 96);
    EXPECT_EQ(exact_cc.value.row, 43);
    EXPECT_NEAR(exact_uv.value.v, 44.0, 1e-12);
    EXPECT_TRUE(exact_cc.value.row != static_cast<int>(std::floor(exact_uv.value.v)));

    // 围绕 (407, 227) 四条边 ±1e-9 验证。
    const double west_x = (407.0 - 416.0) * s;
    const double east_x = (408.0 - 416.0) * s;
    const double south_z = (227.0 - 208.0) * s;
    const double north_z = (228.0 - 208.0) * s;
    EXPECT_EQ(tf.world_to_cell(west_x - 1e-9, 11.7).value.gx, 406);
    EXPECT_EQ(tf.world_to_cell(west_x + 1e-9, 11.7).value.gx, 407);
    EXPECT_EQ(tf.world_to_cell(east_x - 1e-9, 11.7).value.gx, 407);
    EXPECT_EQ(tf.world_to_cell(east_x + 1e-9, 11.7).value.gx, 408);
    EXPECT_EQ(tf.world_to_cell(-5.1, south_z - 1e-9).value.gz, 226);
    EXPECT_EQ(tf.world_to_cell(-5.1, south_z + 1e-9).value.gz, 227);
    EXPECT_EQ(tf.world_to_cell(-5.1, north_z - 1e-9).value.gz, 227);
    EXPECT_EQ(tf.world_to_cell(-5.1, north_z + 1e-9).value.gz, 228);

    // 2. 负世界格坐标：向负无穷 floor，绝不向零截断。
    // (-250.0 / 0.6 + 416.0) = -0.6666... -> floor = -1（而非 0）
    // (-125.0 / 0.6 + 208.0) = -0.3333... -> floor = -1（而非 0）
    const auto neg_cell = tf.world_to_cell(-250.0, -125.0);
    EXPECT_TRUE(neg_cell.ok);
    EXPECT_EQ(neg_cell.value.gx, -1);
    EXPECT_EQ(neg_cell.value.gz, -1);
    const auto neg_center = tf.cell_to_world_center(bp::WorldCell{-5, -12});
    EXPECT_TRUE(neg_center.ok);
    EXPECT_EQ(tf.world_to_cell(neg_center.value).value, (bp::WorldCell{-5, -12}));

    // 3. 四角正逆往返。
    const std::array<std::pair<bp::WorldCell, bp::CanvasCell>, 4> corners = {{
        {{320, 271}, {0, 0}},       // 西北角
        {{527, 271}, {207, 0}},     // 东北角
        {{320, 128}, {0, 143}},     // 西南角
        {{527, 128}, {207, 143}},   // 东南角
    }};
    for (const auto& [wc, cc] : corners) {
        const auto c_res = tf.cell_to_canvas(wc);
        const auto w_res = tf.canvas_to_cell(cc);
        EXPECT_TRUE(c_res.ok && w_res.ok);
        EXPECT_EQ(c_res.value, cc);
        EXPECT_EQ(w_res.value, wc);
        const auto wc_center = tf.cell_to_world_center(wc);
        EXPECT_EQ(tf.world_to_canvas_cell(wc_center.value).value, cc);
    }

    // 4. 扩图不变性：改变 gx_min/gz_min/width/height 后，世界格 (gx, gz) 绝不漂移。
    bp::WorldGridSpec expanded = tf.spec();
    expanded.gx_min -= 32;
    expanded.gz_min -= 16;
    expanded.width += 64;
    expanded.height += 48;
    const bp::WorldGridTransform tf_exp(expanded);
    const bp::WorldPoint2D sample_pt{-5.1, 11.7};
    EXPECT_EQ(tf_exp.world_to_cell(sample_pt).value, (bp::WorldCell{407, 227}));
    const auto exp_cc = tf_exp.cell_to_canvas(bp::WorldCell{407, 227});
    EXPECT_TRUE(exp_cc.ok);
    EXPECT_EQ(exp_cc.value.col, 87 + 32);
    // 原 H=144, gz_min=128 -> gz_max=271; 扩后 H=192, gz_min=112 -> gz_max=303 (+32)
    EXPECT_EQ(exp_cc.value.row, 44 + 32);
    EXPECT_EQ(tf_exp.canvas_to_cell(exp_cc.value).value, (bp::WorldCell{407, 227}));

    // 5. 画布外负/超界先拒识，绝不吸附边缘。
    const std::array<bp::CanvasCell, 4> oob_canvas = {{{-1, 0}, {208, 0}, {0, -1}, {0, 144}}};
    for (const auto& cc : oob_canvas) {
        const auto r = tf.canvas_to_cell(cc);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.error, bp::TransformError::OutOfBounds);
    }
    const std::array<bp::WorldCell, 4> oob_world = {{{319, 200}, {528, 200}, {400, 127}, {400, 272}}};
    for (const auto& wc : oob_world) {
        const auto r = tf.cell_to_canvas(wc);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.error, bp::TransformError::OutOfBounds);
    }
    const std::array<bp::CanvasPoint, 6> oob_pts = {{
        {-1e-9, 10.0}, {208.0, 10.0}, {208.001, 10.0},
        {10.0, -1e-9}, {10.0, 144.0}, {10.0, 144.5},
    }};
    for (const auto& pt : oob_pts) {
        EXPECT_FALSE(tf.is_canvas_point_in_bounds(pt));
        const auto r = tf.canvas_point_to_cell(pt);
        EXPECT_FALSE(r.ok);
        EXPECT_EQ(r.error, bp::TransformError::OutOfBounds);
    }
    const bp::CanvasPixelRect rect{100.0, 50.0, 16.0};
    EXPECT_EQ(tf.pixel_to_cell(99.99, 60.0, rect).error, bp::TransformError::OutOfBounds);
    EXPECT_EQ(tf.pixel_to_cell(100.0 + 208.0 * 16.0, 60.0, rect).error,
              bp::TransformError::OutOfBounds);
    EXPECT_EQ(tf.pixel_to_cell(110.0, 50.0 + 144.0 * 16.0, rect).error,
              bp::TransformError::OutOfBounds);
    // 末行末列内部合法触点不得误拒。
    const auto last_cell = tf.pixel_to_cell(100.0 + 207.99 * 16.0, 50.0 + 143.99 * 16.0, rect);
    EXPECT_TRUE(last_cell.ok);
    EXPECT_EQ(last_cell.value, (bp::WorldCell{527, 128}));
}

PETIT_TEST(BlueprintGridRoundCSharpAndWpVsUvProjectionEquivalence) {
    // 核验 round_csharp 银行家舍入与 std::nearbyint（FE_TONEAREST）逐点一致。
    const std::array<std::pair<double, int>, 10> cases = {{
        {-2.5, -2}, {-1.5, -2}, {-0.5, 0}, {0.5, 0}, {1.5, 2}, {2.5, 2},
        {-0.500001, -1}, {-0.499999, 0}, {0.499999, 0}, {0.500001, 1},
    }};
    for (const auto& [v, expected] : cases) {
        EXPECT_EQ(bp::round_csharp(v), expected);
        EXPECT_EQ(bp::round_csharp(v), static_cast<int>(std::nearbyint(v)));
    }

    // 核验 CandidateHalfCellFixed 与 CurrentLegacy 下 wp 写法和显式 (u, v) 写法完全等价。
    const bp::WorldGridTransform tf{};
    for (const int n : {4, 6, 12}) {
        for (int ix = -30; ix <= 30; ++ix) {
            for (int iz = -25; iz <= 25; ++iz) {
                const bp::WorldPoint2D w{static_cast<double>(ix) * 0.37 - 1.23,
                                         static_cast<double>(iz) * 0.41 + 2.17};
                const auto wp = tf.legacy_world_position(w);
                const auto uv = tf.world_to_canvas_continuous(w);
                EXPECT_TRUE(wp.ok && uv.ok);
                EXPECT_NEAR(wp.value.first, uv.value.u, 1e-12);
                EXPECT_NEAR(wp.value.second + 1.0, uv.value.v, 1e-12);

                for (const auto mode : {bp::RasterSamplingMode::CurrentLegacy,
                                        bp::RasterSamplingMode::CandidateHalfCellFixed}) {
                    const auto a = bp::project_wp_to_subpixel(wp.value, n, mode);
                    const auto b = bp::project_uv_to_subpixel(uv.value, n, mode);
                    EXPECT_EQ(a, b);
                    const auto f_wp = bp::subpixel_to_wp_fit_point(a.px, a.py, n, mode);
                    const auto f_uv = bp::subpixel_to_uv_fit_point(a.px, a.py, n, mode);
                    EXPECT_NEAR(f_wp.first, f_uv.u, 1e-12);
                    EXPECT_NEAR(f_wp.second + 1.0, f_uv.v, 1e-12);
                }
            }
        }
    }
}

// --------------------------- B0.2 合成光栅 A/B 与零权重拒绝测试 ---------------------------

PETIT_TEST(BlueprintGridSynthetic6x6RasterABAndZeroWeightRejection) {
    const bp::WorldGridTransform tf{};
    const bp::WorldCell chamfer_cell{407, 227};
    const bp::WorldCell square_cell{425, 195};
    const bp::WorldCell solid_cell{407 + 3, 227}; // 距孔边界 1.25 格，3x3 邻域覆盖率严格全 1.0（总权重 0）。

    auto polys = make_synthetic_hole_polygons(tf, chamfer_cell, true, 5.0f, 0.25f, -0.15f);
    auto polys_sq = make_synthetic_hole_polygons(tf, square_cell, false, 3.0f, 0.0f, 0.0f);
    polys.insert(polys.end(), polys_sq.begin(), polys_sq.end());

    const auto legacy = bp::rasterize_polygons_isolated(
        polys, tf, bp::RasterSamplingMode::CurrentLegacy, 6);
    const auto cand = bp::rasterize_polygons_isolated(
        polys, tf, bp::RasterSamplingMode::CandidateHalfCellFixed, 6);
    EXPECT_TRUE(legacy.ok && cand.ok);
    const auto diff_res = bp::count_changed_coverage_cells(legacy.value, cand.value);
    EXPECT_TRUE(diff_res.ok);
    EXPECT_TRUE(diff_res.value > 0u);

    // B0-B: 异尺寸与空网格必须返回错误而非 0u。
    bp::RasterCoverageGrid smaller{};
    smaller.width = legacy.value.width - 1;
    smaller.height = legacy.value.height;
    smaller.coverage.assign(static_cast<std::size_t>(smaller.width * smaller.height), 0.0f);
    const auto mismatch_res = bp::count_changed_coverage_cells(legacy.value, smaller);
    EXPECT_FALSE(mismatch_res.ok);
    EXPECT_EQ(mismatch_res.error, bp::TransformError::InvalidParameter);

    bp::RasterCoverageGrid empty_grid{};
    const auto empty_res = bp::count_changed_coverage_cells(legacy.value, empty_grid);
    EXPECT_FALSE(empty_res.ok);
    EXPECT_EQ(empty_res.error, bp::TransformError::InvalidParameter);

    const auto leg_ch = bp::evaluate_hole_centroid_3x3(legacy.value, tf, chamfer_cell);
    const auto cand_ch = bp::evaluate_hole_centroid_3x3(cand.value, tf, chamfer_cell);
    const auto leg_sq = bp::evaluate_hole_centroid_3x3(legacy.value, tf, square_cell);
    const auto cand_sq = bp::evaluate_hole_centroid_3x3(cand.value, tf, square_cell);

    EXPECT_TRUE(leg_ch.evaluable && cand_ch.evaluable);
    EXPECT_TRUE(leg_sq.evaluable && cand_sq.evaluable);

    // 旧版存在约 (+0.5, -0.5) 半格偏移（欧氏 ~0.70 格），候选版收敛 <= 0.15 格。
    EXPECT_TRUE(leg_ch.offset_col > 0.35 && leg_ch.offset_row < -0.35);
    EXPECT_TRUE(leg_ch.distance_cells > 0.55 && leg_ch.distance_cells < 0.85);
    EXPECT_TRUE(cand_ch.distance_cells <= 0.15);

    EXPECT_TRUE(leg_sq.offset_col > 0.35 && leg_sq.offset_row < -0.35);
    EXPECT_TRUE(leg_sq.distance_cells > 0.55 && leg_sq.distance_cells < 0.85);
    EXPECT_TRUE(cand_sq.distance_cells <= 0.15);

    // 验证倾斜平面在候选模式下的格心高程精度（同系逆拟合无半格偏移）。
    const auto solid_cc = tf.cell_to_canvas(solid_cell);
    EXPECT_TRUE(solid_cc.ok);
    const auto solid_w = tf.cell_to_world_center(solid_cell);
    const auto ch_w = tf.cell_to_world_center(chamfer_cell);
    const double expected_h = 5.0 + 0.25 * (solid_w.value.x - ch_w.value.x) -
                              0.15 * (solid_w.value.z - ch_w.value.z);
    EXPECT_NEAR(cand.value.height_at(solid_cc.value.col, solid_cc.value.row), expected_h, 0.02);

    // 零总权重样本必须记为不可评估/拒绝并在统计汇总中单独计数。
    const auto zero_w = bp::evaluate_hole_centroid_3x3(cand.value, tf, solid_cell);
    EXPECT_FALSE(zero_w.evaluable);
    EXPECT_EQ(zero_w.reject_reason, std::string("zero_total_weight"));

    const auto oob_s = bp::evaluate_hole_centroid_3x3(cand.value, tf, bp::WorldCell{320, 128});
    EXPECT_FALSE(oob_s.evaluable);
    EXPECT_EQ(oob_s.reject_reason, std::string("window_3x3_out_of_bounds"));

    const std::vector<bp::AlignmentSampleRow> mixed = {
        {chamfer_cell, cand_ch.evaluable, cand_ch.offset_col, cand_ch.offset_row,
         cand_ch.distance_cells, cand_ch.reject_reason},
        {square_cell, cand_sq.evaluable, cand_sq.offset_col, cand_sq.offset_row,
         cand_sq.distance_cells, cand_sq.reject_reason},
        {solid_cell, zero_w.evaluable, zero_w.offset_col, zero_w.offset_row,
         zero_w.distance_cells, zero_w.reject_reason},
        {bp::WorldCell{320, 128}, oob_s.evaluable, 0.0, 0.0, 0.0, oob_s.reject_reason},
    };
    const auto summary = bp::summarize_alignment_samples(mixed);
    EXPECT_EQ(summary.total_count, static_cast<std::size_t>(4));
    EXPECT_EQ(summary.evaluable_count, static_cast<std::size_t>(2));
    EXPECT_EQ(summary.rejected_count, static_cast<std::size_t>(2));
    EXPECT_TRUE(summary.p95_distance_cells <= 0.15);
}

// --------------------------- B0.2 两岛 CSV 复算与原始文件独立重建 ---------------------------

PETIT_TEST(BlueprintGridTwoIslandCsvRecomputeAndRawIndependentRebuild) {
    const fs::path csv31_path = "D:/Work/research/planet-blueprint-research/artifacts/alignment-ab.csv";
    const fs::path csv41_path =
        "D:/Work/research/planet-blueprint-research/artifacts/alignment-crosscheck-41.csv";

    const auto csv31 = load_and_recompute_csv(csv31_path);
    const auto csv41 = load_and_recompute_csv(csv41_path);

    if (csv31.file_found && csv41.file_found) {
        // 核对 2_10000031 (40 点) 与 offline-evidence.json。
        EXPECT_EQ(csv31.paired_count, static_cast<std::size_t>(40));
        EXPECT_EQ(csv31.unpaired_count, static_cast<std::size_t>(0));
        EXPECT_EQ(csv31.malformed_rows, static_cast<std::size_t>(0));
        EXPECT_EQ(csv31.current.rejected_count, static_cast<std::size_t>(0));
        EXPECT_EQ(csv31.candidate.rejected_count, static_cast<std::size_t>(0));
        EXPECT_TRUE(csv31.max_hypot_diff < 2e-6);
        EXPECT_NEAR(csv31.current.median_offset_col, 0.4736841986384091, 5e-6);
        EXPECT_NEAR(csv31.current.median_offset_row, -0.5039682558604649, 5e-6);
        EXPECT_NEAR(csv31.current.median_distance_cells, 0.6951443020332366, 5e-6);
        EXPECT_NEAR(csv31.current.p95_distance_cells, 0.7331226109748906, 5e-6);
        EXPECT_NEAR(csv31.candidate.median_offset_col, 0.0, 5e-6);
        EXPECT_NEAR(csv31.candidate.median_offset_row, 0.0, 5e-6);
        EXPECT_NEAR(csv31.candidate.median_distance_cells, 0.0701970411456663, 5e-6);
        EXPECT_NEAR(csv31.candidate.p95_distance_cells, 0.11609050423301442, 5e-6);

        // 核对 2_10000041 (37 点) 与 offline-evidence.json。
        EXPECT_EQ(csv41.paired_count, static_cast<std::size_t>(37));
        EXPECT_EQ(csv41.unpaired_count, static_cast<std::size_t>(0));
        EXPECT_EQ(csv41.malformed_rows, static_cast<std::size_t>(0));
        EXPECT_EQ(csv41.current.rejected_count, static_cast<std::size_t>(0));
        EXPECT_EQ(csv41.candidate.rejected_count, static_cast<std::size_t>(0));
        EXPECT_TRUE(csv41.max_hypot_diff < 2e-6);
        EXPECT_NEAR(csv41.current.median_offset_col, 0.47457629461050177, 5e-6);
        EXPECT_NEAR(csv41.current.median_offset_row, -0.4838709599269664, 5e-6);
        EXPECT_NEAR(csv41.current.median_distance_cells, 0.6818529559608556, 5e-6);
        EXPECT_NEAR(csv41.current.p95_distance_cells, 0.7532235133929076, 5e-6);
        EXPECT_NEAR(csv41.candidate.median_offset_col, 0.0, 5e-6);
        EXPECT_NEAR(csv41.candidate.median_offset_row, 0.0, 5e-6);
        EXPECT_NEAR(csv41.candidate.median_distance_cells, 0.09374998323619266, 5e-6);
        EXPECT_NEAR(csv41.candidate.p95_distance_cells, 0.19452445278481553, 5e-6);
    } else {
        // B0-A: 缺 CSV 样本时显式标注 SKIP；设置 PETIT_REQUIRE_B0_CSV=1 时拒绝零比对通过。
        const char* req = std::getenv("PETIT_REQUIRE_B0_CSV");
        const bool require_csv = (req != nullptr && std::string_view(req) == "1");
        std::cout << "[SKIP] B0 CSV artifacts missing (csv31=" << csv31.file_found
                  << ", csv41=" << csv41.file_found << ")\n";
        EXPECT_FALSE(require_csv);
    }

    // 原始配套只读样本存在时，执行真正端到端独立重建并逐点核对 CSV 与 offline-evidence.json。
    const auto raw = execute_raw_rebuild_if_present(csv31, csv41);
    if (raw.status == "COMPLETED_FROM_LOCAL_RAW_SNAPSHOTS") {
        EXPECT_EQ(raw.runs.size(), static_cast<std::size_t>(4));
        const auto& r31_s0 = raw.runs[0];
        const auto& r31_s1 = raw.runs[1];
        const auto& r31_alt = raw.runs[2];
        const auto& r41_s0 = raw.runs[3];

        // 输入文件 SHA-256 逐字核验。
        EXPECT_EQ(r31_s0.nav_sha256,
                  std::string("6350dabac93e4e8890153f45757a0b67cb68f2f938003ab87f6383bd618f566c"));
        EXPECT_EQ(r31_s0.openarea_sha256,
                  std::string("52e6ff2ef2218dc30311231a0bd7381fcdfdb2d3a28338aefe16655642f6dd73"));
        EXPECT_EQ(r31_alt.nav_sha256,
                  std::string("ebe50281f3089051d53e78cf97f56d7d00db163bcc8981a57dbac22d0659c041"));
        EXPECT_EQ(r41_s0.nav_sha256,
                  std::string("a69f60bae51d368c5fe4eaa197efc3741b165780775ce2f19849bc8060ef30f2"));

        // 全量真实多边形顶点 wp 与 (u, v) 投影 0 差异，且解析与 CSV 配对无缺失。
        for (const auto& run : raw.runs) {
            EXPECT_TRUE(run.parse_ok);
            EXPECT_EQ(run.wp_uv_mismatch_vertices, static_cast<std::size_t>(0));
            EXPECT_EQ(run.csv_missing_pairs, static_cast<std::size_t>(0));
        }
        // B0-A: 仅当本地 CSV 存在时要求至少完成正数对逐点比对，防止缺 CSV 时零比对静默通过。
        if (csv31.file_found) {
            EXPECT_EQ(r31_s0.csv_compared_pairs, r31_s0.chamfer_count);
            EXPECT_TRUE(r31_s0.csv_compared_pairs > static_cast<std::size_t>(0));
        }
        if (csv41.file_found) {
            EXPECT_EQ(r41_s0.csv_compared_pairs, r41_s0.chamfer_count);
            EXPECT_TRUE(r41_s0.csv_compared_pairs > static_cast<std::size_t>(0));
        }

        // 2_10000031 Surface 0 (979558961)
        EXPECT_EQ(r31_s0.hole_count_4x, static_cast<std::size_t>(69));
        EXPECT_EQ(r31_s0.chamfer_count, static_cast<std::size_t>(40));
        EXPECT_EQ(r31_s0.square_count, static_cast<std::size_t>(6));
        EXPECT_EQ(r31_s0.chamfer_all9_excluded, static_cast<std::size_t>(40));
        EXPECT_EQ(r31_s0.chamfer_all9_excluded_shifted, static_cast<std::size_t>(11));
        EXPECT_EQ(r31_s0.square_in_openarea, static_cast<std::size_t>(6));
        EXPECT_EQ(r31_s0.changed_coverage_cells, static_cast<std::size_t>(3195));
        EXPECT_TRUE(r31_s0.max_pointwise_diff_vs_csv < 2e-6);
        EXPECT_NEAR(r31_s0.current.median_distance_cells, 0.6951443020332366, 1e-6);
        EXPECT_NEAR(r31_s0.current.p95_distance_cells, 0.7331226109748906, 1e-6);
        EXPECT_NEAR(r31_s0.candidate.median_distance_cells, 0.0701970411456663, 1e-6);
        EXPECT_NEAR(r31_s0.candidate.p95_distance_cells, 0.11609050423301442, 1e-6);

        // 2_10000031 Surface 1 (979558961，同一批 40 参考点)
        EXPECT_EQ(r31_s1.changed_coverage_cells, static_cast<std::size_t>(3222));
        EXPECT_NEAR(r31_s1.current.median_distance_cells, 0.6988000657463465, 1e-6);
        EXPECT_NEAR(r31_s1.current.p95_distance_cells, 0.7488478435956498, 1e-6);
        EXPECT_NEAR(r31_s1.candidate.median_distance_cells, 0.09078750956791429, 1e-6);
        EXPECT_NEAR(r31_s1.candidate.p95_distance_cells, 0.1153083808096956, 1e-6);

        // 2_10000031 错配对照 NAV (1810006576)：6 个方孔命中 OpenArea 翻转为 0/6。
        EXPECT_EQ(r31_alt.changed_coverage_cells, static_cast<std::size_t>(3197));
        EXPECT_EQ(r31_alt.square_count, static_cast<std::size_t>(6));
        EXPECT_EQ(r31_alt.square_in_openarea, static_cast<std::size_t>(0));

        // 2_10000041 Surface 0 (-706674099)
        EXPECT_EQ(r41_s0.chamfer_count, static_cast<std::size_t>(37));
        EXPECT_EQ(r41_s0.chamfer_all9_excluded, static_cast<std::size_t>(37));
        EXPECT_EQ(r41_s0.chamfer_all9_excluded_shifted, static_cast<std::size_t>(12));
        EXPECT_TRUE(r41_s0.max_pointwise_diff_vs_csv < 2e-6);
        EXPECT_NEAR(r41_s0.current.median_distance_cells, 0.6818529559608556, 1e-6);
        EXPECT_NEAR(r41_s0.current.p95_distance_cells, 0.7532235133929076, 1e-6);
        EXPECT_NEAR(r41_s0.candidate.median_distance_cells, 0.09374998323619266, 1e-6);
        EXPECT_NEAR(r41_s0.candidate.p95_distance_cells, 0.19452445278481553, 1e-6);
    }
}

#if !defined(PETIT_TESTS_EXTERNAL_MAIN) && !defined(PETIT_TEST_NO_MAIN)
int main(int argc, char** argv) {
    std::string filter;
    fs::path report_path;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--filter" && i + 1 < argc) {
            filter = argv[++i];
        } else if (arg == "--write-report" && i + 1 < argc) {
            report_path = argv[++i];
        }
    }

    int passed = 0;
    int failed = 0;
    for (const auto& tc : petit::test::registry()) {
        if (!filter.empty() && tc.name.find(filter) == std::string::npos) continue;
        try {
            tc.fn();
            std::cout << "[PASS] " << tc.name << "\n";
            ++passed;
        } catch (const std::exception& e) {
            std::cerr << "[FAIL] " << tc.name << ": " << e.what() << "\n";
            ++failed;
        } catch (...) {
            std::cerr << "[FAIL] " << tc.name << ": unknown exception\n";
            ++failed;
        }
    }
    std::cout << "Summary: " << passed << " passed, " << failed << " failed (total "
              << (passed + failed) << ")\n";

    if (!report_path.empty()) {
        const auto csv31 = load_and_recompute_csv(
            "D:/Work/research/planet-blueprint-research/artifacts/alignment-ab.csv");
        const auto csv41 = load_and_recompute_csv(
            "D:/Work/research/planet-blueprint-research/artifacts/alignment-crosscheck-41.csv");
        const auto raw = execute_raw_rebuild_if_present(csv31, csv41);
        if (!write_b0_grid_report_json(report_path, passed, failed, csv31, csv41, raw)) {
            std::cerr << "[ERROR] Failed to write report: " << report_path.string() << "\n";
            return 2;
        }
        std::cout << "[REPORT] Wrote " << report_path.generic_string() << "\n";
    }
    return failed == 0 ? 0 : 1;
}
#endif
