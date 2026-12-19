#include "petit/blueprint/blueprint_snapshot.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <fstream>
#include <limits>
#include <set>
#include <sstream>
#include <system_error>
#include <utility>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <cstdio>
#endif

#include "petit/json_lite.hpp"

namespace petit::blueprint {

namespace {

namespace fs = std::filesystem;

constexpr std::uint32_t kMaxBtidRegions = 1u << 20;
constexpr std::uint32_t kMaxNvdbSurfaces = 16u;
constexpr std::uint32_t kMaxNvdbTilesPerSurface = 65536u;
constexpr std::int32_t kMaxNvdbPolysPerTile = 1 << 20;
constexpr std::int32_t kMaxNvdbVertsPerTile = 1 << 22;
constexpr double kBtidCentroidTolerance = 1e-3;
constexpr float kTransformTolerance = 1e-4f;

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

bool checked_add(std::size_t a, std::size_t b, std::size_t& out) {
    if (a > std::numeric_limits<std::size_t>::max() - b) return false;
    out = a + b;
    return true;
}

bool checked_mul(std::size_t a, std::size_t b, std::size_t& out) {
    if (a != 0 && b > std::numeric_limits<std::size_t>::max() / a) return false;
    out = a * b;
    return true;
}

// --------------------------- 标准 FIPS 180-4 SHA-256 ---------------------------

constexpr std::array<std::uint32_t, 64> kSha256K = {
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

inline std::uint32_t rotr32(std::uint32_t x, int n) {
    return (x >> n) | (x << (32 - n));
}

class Sha256 {
public:
    Sha256() { reset(); }

    void reset() {
        h_ = {0x6a09e667u, 0xbb67ae85u, 0x3c6ef372u, 0xa54ff53au,
              0x510e527fu, 0x9b05688cu, 0x1f83d9abu, 0x5be0cd19u};
        buf_.fill(0);
        buf_len_ = 0;
        total_len_ = 0;
    }

    void update(const void* data, std::size_t len) {
        const auto* p = static_cast<const std::uint8_t*>(data);
        total_len_ += len;
        while (len > 0) {
            const std::size_t take = std::min(len, buf_.size() - buf_len_);
            std::memcpy(buf_.data() + buf_len_, p, take);
            buf_len_ += take;
            p += take;
            len -= take;
            if (buf_len_ == buf_.size()) {
                compress(buf_.data());
                buf_len_ = 0;
            }
        }
    }

    std::string finish_hex() {
        const std::uint64_t bit_len = total_len_ * 8u;
        buf_[buf_len_++] = 0x80u;
        if (buf_len_ > 56u) {
            while (buf_len_ < 64u) buf_[buf_len_++] = 0;
            compress(buf_.data());
            buf_len_ = 0;
        }
        while (buf_len_ < 56u) buf_[buf_len_++] = 0;
        for (int i = 7; i >= 0; --i) {
            buf_[buf_len_++] = static_cast<std::uint8_t>((bit_len >> (i * 8)) & 0xFFu);
        }
        compress(buf_.data());
        static constexpr char kHex[] = "0123456789abcdef";
        std::string out;
        out.reserve(64);
        for (const std::uint32_t v : h_) {
            for (int shift = 28; shift >= 0; shift -= 4) {
                out.push_back(kHex[(v >> shift) & 0x0Fu]);
            }
        }
        return out;
    }

private:
    void compress(const std::uint8_t* block) {
        std::array<std::uint32_t, 64> w{};
        for (std::size_t i = 0; i < 16; ++i) {
            w[i] = (static_cast<std::uint32_t>(block[i * 4]) << 24) |
                   (static_cast<std::uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<std::uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<std::uint32_t>(block[i * 4 + 3]);
        }
        for (std::size_t i = 16; i < 64; ++i) {
            const std::uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const std::uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        std::uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        std::uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (std::size_t i = 0; i < 64; ++i) {
            const std::uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
            const std::uint32_t ch = (e & f) ^ (~e & g);
            const std::uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
            const std::uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
            const std::uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const std::uint32_t t2 = S0 + maj;
            h = g;
            g = f;
            f = e;
            e = d + t1;
            d = c;
            c = b;
            b = a;
            a = t1 + t2;
        }
        h_[0] += a;
        h_[1] += b;
        h_[2] += c;
        h_[3] += d;
        h_[4] += e;
        h_[5] += f;
        h_[6] += g;
        h_[7] += h;
    }

    std::array<std::uint32_t, 8> h_{};
    std::array<std::uint8_t, 64> buf_{};
    std::size_t buf_len_ = 0;
    std::uint64_t total_len_ = 0;
};

// --------------------------- 文件与路径工具 ---------------------------

Result<std::vector<std::uint8_t>> read_file_bytes(const fs::path& path) {
    std::ifstream ifs(path, std::ios::binary | std::ios::ate);
    if (!ifs.is_open()) {
        return Result<std::vector<std::uint8_t>>::failure("cannot open file: " + path.generic_string());
    }
    const auto end_pos = ifs.tellg();
    if (end_pos < 0) {
        return Result<std::vector<std::uint8_t>>::failure("cannot tell size: " + path.generic_string());
    }
    std::vector<std::uint8_t> buf(static_cast<std::size_t>(end_pos));
    ifs.seekg(0, std::ios::beg);
    if (!buf.empty() &&
        !ifs.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(buf.size()))) {
        return Result<std::vector<std::uint8_t>>::failure("read truncated: " + path.generic_string());
    }
    return Result<std::vector<std::uint8_t>>::success(std::move(buf));
}

std::int64_t file_mtime_ns(const fs::path& path) {
    std::error_code ec;
    const auto ft = fs::last_write_time(path, ec);
    if (ec) return 0;
    return std::chrono::duration_cast<std::chrono::nanoseconds>(ft.time_since_epoch()).count();
}

std::string canonical_path_key(const fs::path& p) {
    std::error_code ec;
    fs::path norm = fs::weakly_canonical(p, ec);
    if (ec) norm = fs::absolute(p, ec);
    if (ec) norm = p;
    std::string s = norm.lexically_normal().generic_string();
    while (s.size() > 1 && s.back() == '/') s.pop_back();
#ifdef _WIN32
    for (char& ch : s) {
        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
    }
#endif
    return s;
}

bool is_same_or_subpath(const fs::path& candidate, const fs::path& parent) {
    const std::string c = canonical_path_key(candidate);
    const std::string p = canonical_path_key(parent);
    if (c.empty() || p.empty()) return false;
    if (c == p) return true;
    return c.size() > p.size() && c.compare(0, p.size(), p) == 0 && c[p.size()] == '/';
}

Result<bool> atomic_replace_file(const fs::path& tmp_path, const fs::path& target_path) {
#ifdef _WIN32
    if (!MoveFileExW(tmp_path.c_str(), target_path.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        const DWORD err = GetLastError();
        return Result<bool>::failure("MoveFileExW failed with code " + std::to_string(err));
    }
    return Result<bool>::success(true);
#else
    if (std::rename(tmp_path.c_str(), target_path.c_str()) != 0) {
        return Result<bool>::failure("rename failed for " + target_path.generic_string());
    }
    return Result<bool>::success(true);
#endif
}

std::string unique_nonce() {
    static std::atomic<std::uint64_t> counter{1};
    const auto ticks = std::chrono::steady_clock::now().time_since_epoch().count();
    return std::to_string(ticks) + "_" + std::to_string(counter.fetch_add(1));
}

Result<bool> atomic_write_text_file(const fs::path& target_path, std::string_view content) {
    std::error_code ec;
    if (target_path.has_parent_path()) fs::create_directories(target_path.parent_path(), ec);
    const fs::path tmp_path = target_path.parent_path() /
                              (target_path.filename().string() + ".tmp." + unique_nonce());
    {
        std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
        if (!ofs.is_open()) {
            return Result<bool>::failure("cannot create temp file: " + tmp_path.generic_string());
        }
        ofs.write(content.data(), static_cast<std::streamsize>(content.size()));
        ofs.flush();
        if (!ofs.good()) {
            ofs.close();
            fs::remove(tmp_path, ec);
            return Result<bool>::failure("temp file write failed: " + tmp_path.generic_string());
        }
    }
    auto rep = atomic_replace_file(tmp_path, target_path);
    if (!rep.ok()) {
        fs::remove(tmp_path, ec);
        return rep;
    }
    return Result<bool>::success(true);
}

void push_unique_reason(std::vector<AcceptanceRejectReason>& reasons, AcceptanceRejectReason r) {
    if (r == AcceptanceRejectReason::NONE) return;
    if (std::find(reasons.begin(), reasons.end(), r) == reasons.end()) {
        reasons.push_back(r);
    }
}

std::optional<std::uint32_t> extract_map_id_from_template(std::string_view key) {
    const std::size_t sep = key.find('_');
    if (sep == std::string_view::npos || sep + 1 >= key.size()) return std::nullopt;
    std::uint64_t val = 0;
    for (std::size_t i = sep + 1; i < key.size(); ++i) {
        if (key[i] < '0' || key[i] > '9') return std::nullopt;
        val = val * 10u + static_cast<std::uint64_t>(key[i] - '0');
        if (val > std::numeric_limits<std::uint32_t>::max()) return std::nullopt;
    }
    return static_cast<std::uint32_t>(val);
}

// 判断一个相对路径是否为规范路径（位于顶层 BlockTerrainInfo/ 或 Navmesh/ 下），用于去重时优先保留规范路径。
bool is_canonical_cache_rel_path(std::string_view rel) {
    return rel.rfind("BlockTerrainInfo/", 0) == 0 || rel.rfind("Navmesh/", 0) == 0;
}

// 识别相对路径对应的逻辑图层（只读模式，不按文件名数值推断新旧）。
std::optional<SnapshotLayerKind> classify_rel_path_layer(std::string_view rel,
                                                         std::string_view template_key) {
    const std::size_t slash = rel.rfind('/');
    const std::string_view fname = (slash == std::string_view::npos) ? rel : rel.substr(slash + 1);
    if (fname.size() > 4 && fname.substr(fname.size() - 4) == ".nav") {
        const std::string nav_prefix = "navmesh_" + std::string(template_key) + "_";
        if (template_key.empty() || fname.rfind(nav_prefix, 0) == 0) {
            return SnapshotLayerKind::Navmesh;
        }
        return std::nullopt;
    }
    if (fname.size() > 4 && fname.substr(fname.size() - 4) == ".bin") {
        const std::string bin_prefix = std::string(template_key) + "_";
        std::string_view stem = fname.substr(0, fname.size() - 4);
        if (!template_key.empty()) {
            if (stem.rfind(bin_prefix, 0) != 0) return std::nullopt;
            stem = stem.substr(bin_prefix.size());
        }
        // 支持副本后缀（如 OpenArea_copy）按前缀识别到同一图层槽位，交由 SHA-256 去重校验。
        const std::size_t under = stem.find('_');
        const std::string_view layer_token = (under == std::string_view::npos) ? stem : stem.substr(0, under);
        return snapshot_layer_from_name(layer_token);
    }
    return std::nullopt;
}

Result<std::vector<FileFingerprint>> enumerate_directory_fingerprints(const fs::path& root_dir) {
    std::error_code ec;
    if (!fs::is_directory(root_dir, ec)) {
        return Result<std::vector<FileFingerprint>>::failure("snapshot directory missing: " +
                                                             root_dir.generic_string());
    }
    std::vector<FileFingerprint> files;
    for (fs::recursive_directory_iterator it(root_dir, ec), end; it != end && !ec; it.increment(ec)) {
        if (!it->is_regular_file(ec)) continue;
        const fs::path p = it->path();
        const std::string fname = p.filename().string();
        if (fname.find(".tmp.") != std::string::npos) continue;
        const std::string rel = fs::relative(p, root_dir, ec).generic_string();
        if (ec) {
            return Result<std::vector<FileFingerprint>>::failure("relative path failed: " +
                                                                 p.generic_string());
        }
        const auto sz = fs::file_size(p, ec);
        if (ec) {
            return Result<std::vector<FileFingerprint>>::failure("file_size failed: " + rel);
        }
        auto digest = sha256_file_hex(p);
        if (!digest.ok()) {
            return Result<std::vector<FileFingerprint>>::failure("sha256 failed for " + rel + ": " +
                                                                 digest.error);
        }
        files.push_back(FileFingerprint{rel, static_cast<std::uint64_t>(sz), file_mtime_ns(p),
                                        std::move(digest.value)});
    }
    if (ec) {
        return Result<std::vector<FileFingerprint>>::failure("directory traversal error: " + ec.message());
    }
    std::sort(files.begin(), files.end(),
              [](const FileFingerprint& a, const FileFingerprint& b) { return a.rel_path < b.rel_path; });
    return Result<std::vector<FileFingerprint>>::success(std::move(files));
}

bool point_in_poly_xz(double x, double z, const std::vector<std::array<float, 3>>& pts) {
    const std::size_t n = pts.size();
    if (n < 3) return false;
    bool inside = false;
    for (std::size_t i = 0, j = n - 1; i < n; j = i++) {
        const double xi = static_cast<double>(pts[i][0]);
        const double zi = static_cast<double>(pts[i][2]);
        const double xj = static_cast<double>(pts[j][0]);
        const double zj = static_cast<double>(pts[j][2]);
        const bool straddle = (zi > z) != (zj > z);
        if (straddle) {
            const double x_int = (xj - xi) * (z - zi) / (zj - zi) + xi;
            if (x < x_int) inside = !inside;
        }
    }
    return inside;
}

} // namespace

// 在 world-cell-v1 格心上核对 NVDB Surface 0 与 OpenArea 覆盖及内部方孔一致性（反例 2 几何防线）。
NavOpenAreaCrossCheck verify_nav_openarea_cross_check(const ParsedNvdb& nvdb,
                                                      const ParsedBtid& open_area,
                                                      const WorldGridSpec& grid,
                                                      bool require_square_holes_in_openarea) {
    NavOpenAreaCrossCheck res{};
    res.executed = true;
    res.openarea_cell_count = open_area.unique_cells.size();
    if (nvdb.surfaces.empty() || open_area.unique_cells.empty() || !grid.is_valid()) {
        res.passed = false;
        res.diagnostic = "empty surface/OpenArea or invalid world grid";
        return res;
    }

    const int w = grid.width;
    const int h = grid.height;
    std::vector<std::uint8_t> nav_cov(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    std::vector<std::uint8_t> open_mask(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);

    for (const auto& cell : open_area.unique_cells) {
        const int col = static_cast<int>(cell.gx) - grid.gx_min;
        const int row = static_cast<int>(cell.gz) - grid.gz_min;
        if (col >= 0 && col < w && row >= 0 && row < h) {
            open_mask[static_cast<std::size_t>(row) * static_cast<std::size_t>(w) +
                      static_cast<std::size_t>(col)] = 1;
        }
    }

    const auto& s0 = nvdb.surfaces.front();
    for (const auto& [coord, tile] : s0.tiles) {
        (void)coord;
        for (const auto& poly : tile.polygons) {
            if (poly.vertices.size() < 3) continue;
            double min_x = poly.vertices[0][0], max_x = poly.vertices[0][0];
            double min_z = poly.vertices[0][2], max_z = poly.vertices[0][2];
            for (const auto& v : poly.vertices) {
                min_x = std::min(min_x, static_cast<double>(v[0]));
                max_x = std::max(max_x, static_cast<double>(v[0]));
                min_z = std::min(min_z, static_cast<double>(v[2]));
                max_z = std::max(max_z, static_cast<double>(v[2]));
            }
            const int gx0 = static_cast<int>(std::floor(min_x / grid.meters_per_cell + grid.origin_gx));
            const int gx1 = static_cast<int>(std::floor(max_x / grid.meters_per_cell + grid.origin_gx));
            const int gz0 = static_cast<int>(std::floor(min_z / grid.meters_per_cell + grid.origin_gz));
            const int gz1 = static_cast<int>(std::floor(max_z / grid.meters_per_cell + grid.origin_gz));
            const int c0 = std::max(0, gx0 - grid.gx_min);
            const int c1 = std::min(w - 1, gx1 - grid.gx_min);
            const int r0 = std::max(0, gz0 - grid.gz_min);
            const int r1 = std::min(h - 1, gz1 - grid.gz_min);
            for (int r = r0; r <= r1; ++r) {
                const double wz =
                    (static_cast<double>(grid.gz_min + r) - grid.origin_gz + 0.5) * grid.meters_per_cell;
                for (int c = c0; c <= c1; ++c) {
                    const std::size_t idx =
                        static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(c);
                    if (nav_cov[idx] != 0) continue;
                    const double wx =
                        (static_cast<double>(grid.gx_min + c) - grid.origin_gx + 0.5) *
                        grid.meters_per_cell;
                    if (point_in_poly_xz(wx, wz, poly.vertices)) nav_cov[idx] = 1;
                }
            }
        }
    }

    // 1. 统计 OpenArea 覆盖率。
    std::size_t open_in_grid = 0;
    for (std::size_t i = 0; i < open_mask.size(); ++i) {
        if (open_mask[i] != 0) {
            ++open_in_grid;
            if (nav_cov[i] != 0) ++res.openarea_covered_by_nav;
        }
    }

    // 2. 提取 NVDB 内部封闭小孔洞（4 连通，不触及外边界，面积 1..4 格），核对其中心是否位于 OpenArea。
    std::vector<std::uint8_t> visited(nav_cov.size(), 0);
    std::vector<int> stack;
    for (int r = 1; r + 1 < h; ++r) {
        for (int c = 1; c + 1 < w; ++c) {
            const std::size_t start =
                static_cast<std::size_t>(r) * static_cast<std::size_t>(w) + static_cast<std::size_t>(c);
            if (nav_cov[start] != 0 || visited[start] != 0) continue;
            bool touches_border = false;
            std::vector<std::pair<int, int>> comp;
            stack.clear();
            stack.push_back(static_cast<int>(start));
            visited[start] = 1;
            while (!stack.empty()) {
                const int cur = stack.back();
                stack.pop_back();
                const int cr = cur / w;
                const int cc = cur % w;
                if (cr == 0 || cc == 0 || cr == h - 1 || cc == w - 1) touches_border = true;
                comp.emplace_back(cc, cr);
                constexpr int kDirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                for (const auto& d : kDirs) {
                    const int nr = cr + d[0];
                    const int nc = cc + d[1];
                    if (nr < 0 || nc < 0 || nr >= h || nc >= w) continue;
                    const std::size_t nidx =
                        static_cast<std::size_t>(nr) * static_cast<std::size_t>(w) +
                        static_cast<std::size_t>(nc);
                    if (nav_cov[nidx] != 0 || visited[nidx] != 0) continue;
                    visited[nidx] = 1;
                    stack.push_back(static_cast<int>(nidx));
                }
            }
            if (touches_border || comp.empty() || comp.size() > 4u) continue;
            ++res.detected_square_holes;
            double sum_c = 0.0, sum_r = 0.0;
            for (const auto& [cc, cr] : comp) {
                sum_c += static_cast<double>(cc);
                sum_r += static_cast<double>(cr);
            }
            const int mc = static_cast<int>(std::floor(sum_c / static_cast<double>(comp.size()) + 0.5));
            const int mr = static_cast<int>(std::floor(sum_r / static_cast<double>(comp.size()) + 0.5));
            if (mc >= 0 && mc < w && mr >= 0 && mr < h &&
                open_mask[static_cast<std::size_t>(mr) * static_cast<std::size_t>(w) +
                          static_cast<std::size_t>(mc)] != 0) {
                ++res.square_holes_in_openarea;
            }
        }
    }

    if (open_in_grid == 0 || res.openarea_covered_by_nav * 2u < open_in_grid) {
        res.passed = false;
        res.diagnostic = "OpenArea/NAV coverage mismatch (" +
                         std::to_string(res.openarea_covered_by_nav) + "/" +
                         std::to_string(open_in_grid) + ")";
        return res;
    }
    if (require_square_holes_in_openarea && res.detected_square_holes > 0 &&
        res.square_holes_in_openarea == 0) {
        res.passed = false;
        res.diagnostic = "stale/mismatched NAV: 0/" + std::to_string(res.detected_square_holes) +
                         " enclosed holes fall inside OpenArea";
        return res;
    }
    res.passed = true;
    res.diagnostic = "ok: covered=" + std::to_string(res.openarea_covered_by_nav) + "/" +
                     std::to_string(open_in_grid) + ", holes_in_openarea=" +
                     std::to_string(res.square_holes_in_openarea) + "/" +
                     std::to_string(res.detected_square_holes);
    return res;
}

namespace {

struct ParsedManifest {
    int schema_version = 0;
    std::string snapshot_id;
    std::string account_key;
    std::string island_instance_id;
    std::string template_map_key;
    std::string game_version;
    std::string coordinate_version;
    WorldGridSpec world_grid{};
    std::string navmesh_rel_path;
    std::string navmesh_sha256;
    std::map<SnapshotLayerKind, std::pair<std::string, std::string>> layer_rel_and_sha;
};

Result<ParsedManifest> parse_manifest_file(const fs::path& manifest_path) {
    auto bytes = read_file_bytes(manifest_path);
    if (!bytes.ok()) return Result<ParsedManifest>::failure(bytes.error);
    const std::string_view text(reinterpret_cast<const char*>(bytes.value.data()), bytes.value.size());
    auto jres = parse_json(text);
    if (!jres.ok() || !jres.value.is_object()) {
        return Result<ParsedManifest>::failure("manifest JSON invalid: " + jres.error);
    }
    const auto& root = jres.value;
    ParsedManifest m{};
    m.schema_version = root.find("schema_version") ? root.find("schema_version")->as_int(0) : 0;
    if (m.schema_version != kSnapshotManifestSchemaVersion) {
        return Result<ParsedManifest>::failure("unsupported manifest schema_version: " +
                                               std::to_string(m.schema_version));
    }
    auto get_str = [&](std::string_view k) -> std::string {
        const auto* v = root.find(k);
        return (v && v->is_string()) ? v->as_string() : std::string{};
    };
    m.snapshot_id = get_str("snapshot_id");
    m.account_key = get_str("account_key");
    m.island_instance_id = get_str("island_instance_id");
    m.template_map_key = get_str("template_map_key");
    m.game_version = get_str("game_version");
    m.coordinate_version = get_str("coordinate_version");
    m.navmesh_rel_path = get_str("navmesh_rel_path");
    m.navmesh_sha256 = get_str("navmesh_sha256");

    if (const auto* wg = root.find("world_grid"); wg && wg->is_object()) {
        m.world_grid.coordinate_version = m.coordinate_version;
        if (const auto* v = wg->find("gx_min")) m.world_grid.gx_min = v->as_int(m.world_grid.gx_min);
        if (const auto* v = wg->find("gz_min")) m.world_grid.gz_min = v->as_int(m.world_grid.gz_min);
        if (const auto* v = wg->find("width")) m.world_grid.width = v->as_int(m.world_grid.width);
        if (const auto* v = wg->find("height")) m.world_grid.height = v->as_int(m.world_grid.height);
        if (const auto* v = wg->find("origin_gx")) m.world_grid.origin_gx = v->as_double(m.world_grid.origin_gx);
        if (const auto* v = wg->find("origin_gz")) m.world_grid.origin_gz = v->as_double(m.world_grid.origin_gz);
        if (const auto* v = wg->find("meters_per_cell")) {
            m.world_grid.meters_per_cell = v->as_double(m.world_grid.meters_per_cell);
        }
    } else {
        return Result<ParsedManifest>::failure("manifest missing world_grid object");
    }

    if (const auto* layers = root.find("layers"); layers && layers->is_object()) {
        for (const auto& [name, val] : layers->as_object()) {
            const auto kind = snapshot_layer_from_name(name);
            if (!kind.has_value() || !val.is_object()) continue;
            const auto* rp = val.find("rel_path");
            const auto* sh = val.find("sha256");
            if (rp && rp->is_string() && !rp->as_string().empty()) {
                m.layer_rel_and_sha[*kind] = {rp->as_string(), (sh && sh->is_string()) ? sh->as_string() : ""};
            }
        }
    }
    return Result<ParsedManifest>::success(std::move(m));
}

} // namespace

// --------------------------- 基础方法与字符串转换 ---------------------------

std::string_view to_string(LayerAvailability availability) noexcept {
    switch (availability) {
    case LayerAvailability::PRESENT: return "PRESENT";
    case LayerAvailability::KNOWN_EMPTY: return "KNOWN_EMPTY";
    case LayerAvailability::MISSING: return "MISSING";
    case LayerAvailability::UNREADABLE: return "UNREADABLE";
    case LayerAvailability::UNVERIFIED: return "UNVERIFIED";
    case LayerAvailability::INTERPOLATED: return "INTERPOLATED";
    }
    return "UNVERIFIED";
}

std::optional<LayerAvailability> layer_availability_from_string(std::string_view text) noexcept {
    if (text == "PRESENT") return LayerAvailability::PRESENT;
    if (text == "KNOWN_EMPTY") return LayerAvailability::KNOWN_EMPTY;
    if (text == "MISSING") return LayerAvailability::MISSING;
    if (text == "UNREADABLE") return LayerAvailability::UNREADABLE;
    if (text == "UNVERIFIED") return LayerAvailability::UNVERIFIED;
    if (text == "INTERPOLATED") return LayerAvailability::INTERPOLATED;
    return std::nullopt;
}

std::string_view to_string(SnapshotLayerKind kind) noexcept {
    switch (kind) {
    case SnapshotLayerKind::Beach: return "Beach";
    case SnapshotLayerKind::Cliff: return "Cliff";
    case SnapshotLayerKind::Farmland: return "Farmland";
    case SnapshotLayerKind::Fishing: return "Fishing";
    case SnapshotLayerKind::OpenArea: return "OpenArea";
    case SnapshotLayerKind::RiverBank: return "RiverBank";
    case SnapshotLayerKind::SeaCatchingArea: return "SeaCatchingArea";
    case SnapshotLayerKind::Navmesh: return "Navmesh";
    }
    return "Unknown";
}

std::optional<SnapshotLayerKind> snapshot_layer_from_name(std::string_view name) noexcept {
    if (name == "Beach") return SnapshotLayerKind::Beach;
    if (name == "Cliff") return SnapshotLayerKind::Cliff;
    if (name == "Farmland") return SnapshotLayerKind::Farmland;
    if (name == "Fishing") return SnapshotLayerKind::Fishing;
    if (name == "OpenArea") return SnapshotLayerKind::OpenArea;
    if (name == "RiverBank") return SnapshotLayerKind::RiverBank;
    if (name == "SeaCatchingArea") return SnapshotLayerKind::SeaCatchingArea;
    if (name == "Navmesh") return SnapshotLayerKind::Navmesh;
    return std::nullopt;
}

std::string_view to_string(SnapshotDataSource source) noexcept {
    switch (source) {
    case SnapshotDataSource::UNKNOWN: return "UNKNOWN";
    case SnapshotDataSource::READ_ONLY_GAME_CACHE: return "READ_ONLY_GAME_CACHE";
    case SnapshotDataSource::APP_OWNED_SNAPSHOT: return "APP_OWNED_SNAPSHOT";
    case SnapshotDataSource::OFFLINE_FIXTURE: return "OFFLINE_FIXTURE";
    }
    return "UNKNOWN";
}

std::string_view to_string(SnapshotValidity validity) noexcept {
    switch (validity) {
    case SnapshotValidity::VALID: return "VALID";
    case SnapshotValidity::DEGRADED_READONLY: return "DEGRADED_READONLY";
    case SnapshotValidity::INVALID_MISMATCH: return "INVALID_MISMATCH";
    case SnapshotValidity::INVALID_INCOMPLETE: return "INVALID_INCOMPLETE";
    case SnapshotValidity::INVALID_CORRUPTED: return "INVALID_CORRUPTED";
    }
    return "INVALID_CORRUPTED";
}

std::string_view to_string(AcceptanceRejectReason reason) noexcept {
    switch (reason) {
    case AcceptanceRejectReason::NONE: return "NONE";
    case AcceptanceRejectReason::ACCOUNT_KEY_MISMATCH: return "ACCOUNT_KEY_MISMATCH";
    case AcceptanceRejectReason::ISLAND_INSTANCE_MISMATCH: return "ISLAND_INSTANCE_MISMATCH";
    case AcceptanceRejectReason::TEMPLATE_MAP_MISMATCH: return "TEMPLATE_MAP_MISMATCH";
    case AcceptanceRejectReason::GAME_VERSION_MISMATCH: return "GAME_VERSION_MISMATCH";
    case AcceptanceRejectReason::COORDINATE_VERSION_MISMATCH: return "COORDINATE_VERSION_MISMATCH";
    case AcceptanceRejectReason::WORLD_GRID_MISMATCH: return "WORLD_GRID_MISMATCH";
    case AcceptanceRejectReason::DIRECTORY_ENUM_CHANGED: return "DIRECTORY_ENUM_CHANGED";
    case AcceptanceRejectReason::MISSING_REQUIRED_LAYER: return "MISSING_REQUIRED_LAYER";
    case AcceptanceRejectReason::UNREADABLE_LAYER: return "UNREADABLE_LAYER";
    case AcceptanceRejectReason::UNVERIFIED_LAYER: return "UNVERIFIED_LAYER";
    case AcceptanceRejectReason::INTERPOLATED_LAYER_DISALLOWED: return "INTERPOLATED_LAYER_DISALLOWED";
    case AcceptanceRejectReason::NAV_OPENAREA_MISMATCH: return "NAV_OPENAREA_MISMATCH";
    case AcceptanceRejectReason::SNAPSHOT_NOT_VALID: return "SNAPSHOT_NOT_VALID";
    case AcceptanceRejectReason::TRAILER_ONLY_CHANGE_NOT_ACTIONABLE:
        return "TRAILER_ONLY_CHANGE_NOT_ACTIONABLE";
    case AcceptanceRejectReason::MANIFEST_MISSING_OR_INVALID: return "MANIFEST_MISSING_OR_INVALID";
    }
    return "SNAPSHOT_NOT_VALID";
}

std::string_view to_string(TileDiffKind kind) noexcept {
    switch (kind) {
    case TileDiffKind::SAME_PAYLOAD_AND_TRAILER: return "SAME_PAYLOAD_AND_TRAILER";
    case TileDiffKind::TRAILER_ONLY_CHANGED: return "TRAILER_ONLY_CHANGED";
    case TileDiffKind::ONLY_BMAX_Y_CHANGED: return "ONLY_BMAX_Y_CHANGED";
    case TileDiffKind::OTHER_PAYLOAD_CHANGED: return "OTHER_PAYLOAD_CHANGED";
    case TileDiffKind::ADDED_TILE: return "ADDED_TILE";
    case TileDiffKind::REMOVED_TILE: return "REMOVED_TILE";
    }
    return "OTHER_PAYLOAD_CHANGED";
}

std::string sha256_hex(std::span<const std::uint8_t> data) {
    Sha256 sha;
    if (!data.empty()) sha.update(data.data(), data.size());
    return sha.finish_hex();
}

Result<std::string> sha256_file_hex(const fs::path& path) {
    auto bytes = read_file_bytes(path);
    if (!bytes.ok()) return Result<std::string>::failure(bytes.error);
    return Result<std::string>::success(sha256_hex(bytes.value));
}

std::string make_anonymous_account_key(std::string_view raw_account_token,
                                       std::string_view domain_salt) {
    if (raw_account_token.empty()) return {};
    Sha256 sha;
    sha.update(domain_salt.data(), domain_salt.size());
    constexpr char kSep = ':';
    sha.update(&kSep, 1);
    sha.update(raw_account_token.data(), raw_account_token.size());
    return "acct_" + sha.finish_hex().substr(0, 32);
}

std::string ParsedBtid::template_map_key() const {
    return std::to_string(scene_id) + "_" + std::to_string(map_id);
}

// --------------------------- BTID 严格解析 ---------------------------

Result<ParsedBtid> parse_btid_strict(std::span<const std::uint8_t> data,
                                     std::string_view expected_template_map_key) {
    if (data.size() < kBtidHeaderBytes) {
        return Result<ParsedBtid>::failure("BTID header truncated (< 24 bytes)");
    }
    if (data[0] != 'B' || data[1] != 'T' || data[2] != 'I' || data[3] != 'D') {
        return Result<ParsedBtid>::failure("BTID magic mismatch");
    }

    ParsedBtid out{};
    out.version = read_le32(data.data() + 4);
    out.scene_id = read_le32(data.data() + 8);
    out.map_id = read_le32(data.data() + 12);
    out.reserved_field_0x10 = read_le32(data.data() + 16);
    out.region_count = read_le32(data.data() + 20);
    out.file_size = data.size();

    if (out.version != kBtidSupportedVersion) {
        return Result<ParsedBtid>::failure("unsupported BTID version: " + std::to_string(out.version));
    }
    if (!expected_template_map_key.empty() && out.template_map_key() != expected_template_map_key) {
        return Result<ParsedBtid>::failure("BTID template mismatch: got " + out.template_map_key() +
                                           ", expected " + std::string(expected_template_map_key));
    }
    if (out.region_count > kMaxBtidRegions) {
        return Result<ParsedBtid>::failure("BTID region_count exceeds safe limit");
    }

    std::size_t off = kBtidHeaderBytes;
    std::set<BtidCellCoord> unique_set;
    out.regions.reserve(out.region_count);

    for (std::uint32_t r = 0; r < out.region_count; ++r) {
        if (off + kBtidRegionHeaderBytes > data.size()) {
            return Result<ParsedBtid>::failure("BTID region header truncated at index " +
                                               std::to_string(r));
        }
        BtidRegionInfo reg{};
        reg.sub_id = read_le16(data.data() + off);
        reg.layer_type_id = read_le16(data.data() + off + 2);
        reg.bbox_gx = read_i16(data.data() + off + 4);
        reg.bbox_gz = read_i16(data.data() + off + 6);
        reg.bbox_w = read_i16(data.data() + off + 8);
        reg.bbox_h = read_i16(data.data() + off + 10);
        reg.centroid_x = read_f32(data.data() + off + 12);
        reg.centroid_z = read_f32(data.data() + off + 16);
        reg.cell_count = read_le32(data.data() + off + 20);
        off += kBtidRegionHeaderBytes;

        if (!std::isfinite(reg.centroid_x) || !std::isfinite(reg.centroid_z)) {
            return Result<ParsedBtid>::failure("BTID non-finite centroid at region " + std::to_string(r));
        }
        std::size_t cell_bytes = 0;
        if (!checked_mul(static_cast<std::size_t>(reg.cell_count), 4u, cell_bytes) ||
            off + cell_bytes > data.size()) {
            return Result<ParsedBtid>::failure("BTID cell payload truncated at region " + std::to_string(r));
        }

        if (reg.cell_count == 0) {
            if (reg.bbox_w != 0 || reg.bbox_h != 0) {
                return Result<ParsedBtid>::failure("BTID empty region has non-zero bbox");
            }
        } else {
            int gx_min = std::numeric_limits<int>::max();
            int gx_max = std::numeric_limits<int>::min();
            int gz_min = std::numeric_limits<int>::max();
            int gz_max = std::numeric_limits<int>::min();
            std::int64_t sum_x = 0;
            std::int64_t sum_z = 0;

            for (std::uint32_t i = 0; i < reg.cell_count; ++i) {
                const std::uint8_t* cp = data.data() + off + static_cast<std::size_t>(i) * 4u;
                const BtidCellCoord c{read_i16(cp), read_i16(cp + 2)};
                gx_min = std::min(gx_min, static_cast<int>(c.gx));
                gx_max = std::max(gx_max, static_cast<int>(c.gx));
                gz_min = std::min(gz_min, static_cast<int>(c.gz));
                gz_max = std::max(gz_max, static_cast<int>(c.gz));
                sum_x += c.gx;
                sum_z += c.gz;
                ++out.raw_cell_count;
                if (!unique_set.insert(c).second) ++out.duplicate_cell_count;
            }
            const int calc_w = gx_max - gx_min + 1;
            const int calc_h = gz_max - gz_min + 1;
            if (reg.bbox_gx != gx_min || reg.bbox_gz != gz_min || reg.bbox_w != calc_w ||
                reg.bbox_h != calc_h) {
                return Result<ParsedBtid>::failure("BTID region bbox mismatch at region " +
                                                   std::to_string(r));
            }
            const double mean_x = static_cast<double>(sum_x) / static_cast<double>(reg.cell_count);
            const double mean_z = static_cast<double>(sum_z) / static_cast<double>(reg.cell_count);
            if (std::fabs(static_cast<double>(reg.centroid_x) - mean_x) > kBtidCentroidTolerance ||
                std::fabs(static_cast<double>(reg.centroid_z) - mean_z) > kBtidCentroidTolerance) {
                return Result<ParsedBtid>::failure("BTID region centroid mismatch at region " +
                                                   std::to_string(r));
            }
        }
        off += cell_bytes;
        out.regions.push_back(reg);
    }

    if (off != data.size()) {
        return Result<ParsedBtid>::failure("BTID trailing garbage bytes: " +
                                           std::to_string(data.size() - off));
    }
    out.unique_cells.assign(unique_set.begin(), unique_set.end());
    out.sha256 = sha256_hex(data);
    return Result<ParsedBtid>::success(std::move(out));
}

// --------------------------- NVDB / VAND 严格解析 ---------------------------

Result<ParsedNvdb> parse_nvdb_strict(std::span<const std::uint8_t> data,
                                     std::optional<std::uint32_t> expected_map_id) {
    if (data.size() < kNvdbHeaderBytes) {
        return Result<ParsedNvdb>::failure("NVDB header truncated (< 20 bytes)");
    }
    if (data[0] != 'N' || data[1] != 'V' || data[2] != 'D' || data[3] != 'B') {
        return Result<ParsedNvdb>::failure("NVDB magic mismatch");
    }

    ParsedNvdb out{};
    out.map_id = read_le32(data.data() + 4);
    out.state_hash = read_i32(data.data() + 8);
    out.bake_hash = read_i32(data.data() + 12);
    out.surface_count = read_le32(data.data() + 16);
    out.file_size = data.size();

    if (expected_map_id.has_value() && out.map_id != *expected_map_id) {
        return Result<ParsedNvdb>::failure("NVDB map_id mismatch: got " + std::to_string(out.map_id) +
                                           ", expected " + std::to_string(*expected_map_id));
    }
    if (out.surface_count == 0 || out.surface_count > kMaxNvdbSurfaces) {
        return Result<ParsedNvdb>::failure("NVDB invalid surface_count: " +
                                           std::to_string(out.surface_count));
    }

    std::size_t off = kNvdbHeaderBytes;
    out.surfaces.reserve(out.surface_count);

    for (std::uint32_t s = 0; s < out.surface_count; ++s) {
        if (off + 8 > data.size()) {
            return Result<ParsedNvdb>::failure("NVDB surface header truncated at " + std::to_string(s));
        }
        const std::uint32_t payload_size = read_le32(data.data() + off);
        const std::uint32_t name_len = read_le32(data.data() + off + 4);
        std::size_t payload_end = 0;
        std::size_t cursor = 0;
        if (!checked_add(off, 4u, payload_end) || !checked_add(payload_end, payload_size, payload_end) ||
            payload_end > data.size()) {
            return Result<ParsedNvdb>::failure("NVDB surface payload out of bounds at " +
                                               std::to_string(s));
        }
        if (name_len == 0 || !checked_add(off, 8u, cursor) || !checked_add(cursor, name_len, cursor) ||
            cursor + 4 > payload_end) {
            return Result<ParsedNvdb>::failure("NVDB surface name invalid/truncated at " +
                                               std::to_string(s));
        }

        ParsedNavSurface surf{};
        surf.payload_size = payload_size;
        surf.name.assign(reinterpret_cast<const char*>(data.data() + off + 8), name_len);
        surf.tile_count = read_le32(data.data() + cursor);
        cursor += 4;
        if (surf.tile_count > kMaxNvdbTilesPerSurface) {
            return Result<ParsedNvdb>::failure("NVDB tile_count exceeds limit at surface " +
                                               std::to_string(s));
        }

        for (std::uint32_t t = 0; t < surf.tile_count; ++t) {
            if (cursor + 4 > payload_end) {
                return Result<ParsedNvdb>::failure("NVDB tile length truncated at surface " +
                                                   std::to_string(s));
            }
            const std::uint32_t tile_len = read_le32(data.data() + cursor);
            const std::size_t tstart = cursor + 4;
            std::size_t next = 0;
            if (tile_len < kVandHeaderBytes || !checked_add(tstart, tile_len, next) ||
                !checked_add(next, kVandTrailerBytes, next) || next > payload_end) {
                return Result<ParsedNvdb>::failure("NVDB tile payload/trailer truncated at surface " +
                                                   std::to_string(s));
            }
            const std::uint8_t* tp = data.data() + tstart;
            if (tp[0] != 'V' || tp[1] != 'A' || tp[2] != 'N' || tp[3] != 'D') {
                return Result<ParsedNvdb>::failure("VAND magic mismatch");
            }

            ParsedNavTile tile{};
            tile.version = read_i32(tp + 4);
            if (tile.version != kVandSupportedVersion) {
                return Result<ParsedNvdb>::failure("unsupported VAND tile version: " +
                                                   std::to_string(tile.version));
            }
            tile.coord.tx = read_i32(tp + 8);
            tile.coord.tz = read_i32(tp + 12);
            tile.agent_id = read_i32(tp + 16);
            tile.poly_count = read_i32(tp + 20);
            tile.vert_count = read_i32(tp + 24);
            tile.dmesh_count = read_i32(tp + 28);
            tile.dvert_count = read_i32(tp + 32);
            tile.dtri_count = read_i32(tp + 36);
            tile.bv_count = read_i32(tp + 40);
            for (int k = 0; k < 3; ++k) {
                tile.bmin[static_cast<std::size_t>(k)] = read_f32(tp + 44 + k * 4);
                tile.bmax[static_cast<std::size_t>(k)] = read_f32(tp + 56 + k * 4);
                if (!std::isfinite(tile.bmin[static_cast<std::size_t>(k)]) ||
                    !std::isfinite(tile.bmax[static_cast<std::size_t>(k)])) {
                    return Result<ParsedNvdb>::failure("VAND non-finite tile bounds");
                }
            }
            tile.bv_quant = read_f32(tp + 68);
            if (!std::isfinite(tile.bv_quant) || tile.bv_quant < 0.0f) {
                return Result<ParsedNvdb>::failure("VAND invalid bv_quant");
            }
            if (tile.poly_count < 0 || tile.vert_count < 0 || tile.dmesh_count < 0 ||
                tile.dvert_count < 0 || tile.dtri_count < 0 || tile.bv_count < 0 ||
                tile.poly_count > kMaxNvdbPolysPerTile || tile.vert_count > kMaxNvdbVertsPerTile) {
                return Result<ParsedNvdb>::failure("VAND negative or excessive section counts");
            }

            // 校验精确 VAND 长度公式，防止隐性截断或字段偏移漂移。
            std::size_t expected_len = kVandHeaderBytes;
            auto add_sec = [&](std::int32_t cnt, std::size_t stride) -> bool {
                std::size_t bytes = 0;
                return checked_mul(static_cast<std::size_t>(cnt), stride, bytes) &&
                       checked_add(expected_len, bytes, expected_len);
            };
            if (!add_sec(tile.vert_count, 12u) || !add_sec(tile.poly_count, kVandPolygonBytes) ||
                !add_sec(tile.dmesh_count, 12u) || !add_sec(tile.dvert_count, 12u) ||
                !add_sec(tile.dtri_count, 8u) || !add_sec(tile.bv_count, 16u) ||
                expected_len != tile_len) {
                return Result<ParsedNvdb>::failure("VAND tile_len formula mismatch");
            }

            const std::size_t v_off = kVandHeaderBytes;
            const std::size_t po_off = v_off + static_cast<std::size_t>(tile.vert_count) * 12u;
            const std::size_t dm_off = po_off + static_cast<std::size_t>(tile.poly_count) * kVandPolygonBytes;
            const std::size_t dv_off = dm_off + static_cast<std::size_t>(tile.dmesh_count) * 12u;
            const std::size_t dt_off = dv_off + static_cast<std::size_t>(tile.dvert_count) * 12u;
            const std::size_t bv_off = dt_off + static_cast<std::size_t>(tile.dtri_count) * 8u;

            std::vector<std::array<float, 3>> verts(static_cast<std::size_t>(tile.vert_count));
            for (std::int32_t v = 0; v < tile.vert_count; ++v) {
                const std::uint8_t* vp = tp + v_off + static_cast<std::size_t>(v) * 12u;
                verts[static_cast<std::size_t>(v)] = {read_f32(vp), read_f32(vp + 4), read_f32(vp + 8)};
                for (float f : verts[static_cast<std::size_t>(v)]) {
                    if (!std::isfinite(f)) return Result<ParsedNvdb>::failure("VAND non-finite vertex");
                }
            }

            std::vector<std::uint8_t> poly_vcounts(static_cast<std::size_t>(tile.poly_count), 0);
            tile.polygons.reserve(static_cast<std::size_t>(tile.poly_count));
            for (std::int32_t p = 0; p < tile.poly_count; ++p) {
                const std::uint8_t* po = tp + po_off + static_cast<std::size_t>(p) * kVandPolygonBytes;
                const std::uint8_t type_flags = po[27];
                const std::uint8_t vc = po[28];
                poly_vcounts[static_cast<std::size_t>(p)] = vc;
                if (type_flags == 0 && (vc < 3 || vc > 6)) {
                    return Result<ParsedNvdb>::failure("VAND polygon vertex count invalid");
                }
                if (vc > 6) {
                    return Result<ParsedNvdb>::failure("VAND polygon vertex count > 6");
                }
                NavPolygonRecord poly{};
                poly.flags = read_le16(po + 24);
                poly.area = po[29];
                poly.vertices.reserve(vc);
                for (std::uint8_t k = 0; k < vc; ++k) {
                    const std::uint16_t vi = read_le16(po + static_cast<std::size_t>(k) * 2u);
                    if (vi >= tile.vert_count) {
                        return Result<ParsedNvdb>::failure("VAND polygon vertex index out of bounds");
                    }
                    poly.vertices.push_back(verts[vi]);
                }
                if (type_flags == 0) tile.polygons.push_back(std::move(poly));
            }

            if (tile.dmesh_count > 0 && tile.dmesh_count != tile.poly_count) {
                return Result<ParsedNvdb>::failure("VAND dmesh_count != poly_count");
            }
            for (std::int32_t i = 0; i < tile.dmesh_count; ++i) {
                const std::uint8_t* dm = tp + dm_off + static_cast<std::size_t>(i) * 12u;
                const std::uint32_t vbase = read_le32(dm);
                const std::uint32_t tbase = read_le32(dm + 4);
                const std::uint8_t dvc = dm[8];
                const std::uint8_t dtc = dm[9];
                if (static_cast<std::uint64_t>(vbase) + dvc > static_cast<std::uint64_t>(tile.dvert_count) ||
                    static_cast<std::uint64_t>(tbase) + dtc > static_cast<std::uint64_t>(tile.dtri_count)) {
                    return Result<ParsedNvdb>::failure("VAND detail mesh range out of bounds");
                }
                const std::uint32_t max_local =
                    static_cast<std::uint32_t>(poly_vcounts[static_cast<std::size_t>(i)]) + dvc;
                for (std::uint8_t ti = 0; ti < dtc; ++ti) {
                    const std::uint8_t* dt =
                        tp + dt_off + static_cast<std::size_t>(tbase + ti) * 8u;
                    if (read_le16(dt) >= max_local || read_le16(dt + 2) >= max_local ||
                        read_le16(dt + 4) >= max_local) {
                        return Result<ParsedNvdb>::failure("VAND detail triangle index out of bounds");
                    }
                }
            }

            // BVTree 校验：末槽在样本中为全零占位槽，绝不能当作指向 poly 0 的有效叶节点。
            if (tile.bv_count > 0) {
                std::int32_t effective_bv = tile.bv_count;
                const std::uint8_t* last_node =
                    tp + bv_off + static_cast<std::size_t>(tile.bv_count - 1) * 16u;
                bool last_all_zero = true;
                for (std::size_t b = 0; b < 16; ++b) {
                    if (last_node[b] != 0) {
                        last_all_zero = false;
                        break;
                    }
                }
                if (last_all_zero) {
                    tile.bv_trailing_zero_sentinel_skipped = true;
                    effective_bv = tile.bv_count - 1;
                }
                for (std::int32_t i = 0; i < effective_bv; ++i) {
                    const std::uint8_t* bn = tp + bv_off + static_cast<std::size_t>(i) * 16u;
                    const std::uint16_t qmin0 = read_le16(bn);
                    const std::uint16_t qmin1 = read_le16(bn + 2);
                    const std::uint16_t qmin2 = read_le16(bn + 4);
                    const std::uint16_t qmax0 = read_le16(bn + 6);
                    const std::uint16_t qmax1 = read_le16(bn + 8);
                    const std::uint16_t qmax2 = read_le16(bn + 10);
                    const std::int32_t node_i = read_i32(bn + 12);
                    if (qmin0 > qmax0 || qmin1 > qmax1 || qmin2 > qmax2) {
                        return Result<ParsedNvdb>::failure("VAND BVTree quantized AABB inverted");
                    }
                    if (node_i >= 0 && node_i >= tile.poly_count) {
                        return Result<ParsedNvdb>::failure("VAND BVTree leaf poly index out of bounds");
                    }
                }
            }

            tile.payload_size = tile_len;
            tile.bmax_y_bits = read_le32(tp + 60);
            tile.payload_sha256 = sha256_hex(std::span<const std::uint8_t>(tp, tile_len));

            // 计算遮蔽偏移 60..63（bmax.y）后的载荷 SHA-256，供载荷级差分精确识别仅 bmaxY 变化。
            std::array<std::uint8_t, kVandHeaderBytes> masked_hdr{};
            std::memcpy(masked_hdr.data(), tp, kVandHeaderBytes);
            masked_hdr[60] = masked_hdr[61] = masked_hdr[62] = masked_hdr[63] = 0;
            Sha256 masked_sha;
            masked_sha.update(masked_hdr.data(), masked_hdr.size());
            if (tile_len > kVandHeaderBytes) {
                masked_sha.update(tp + kVandHeaderBytes, tile_len - kVandHeaderBytes);
            }
            tile.payload_masked_bmax_y_sha256 = masked_sha.finish_hex();

            std::memcpy(tile.trailer.data(), tp + tile_len, kVandTrailerBytes);
            if (!surf.tiles.emplace(tile.coord, std::move(tile)).second) {
                return Result<ParsedNvdb>::failure("NVDB duplicate tile coord in surface " +
                                                   std::to_string(s));
            }
            cursor = next;
        }

        // 136B Surface 尾部契约校验：首尾类型 ID、单位四元数、零位移。
        if (payload_end - cursor != kNvdbSurfaceTailBytes) {
            return Result<ParsedNvdb>::failure("NVDB surface tail length != 136 (got " +
                                               std::to_string(payload_end - cursor) + ")");
        }
        const std::uint8_t* tailp = data.data() + cursor;
        ParsedSurfaceTail& st = surf.tail;
        st.head_type_id = read_le32(tailp + 0x00);
        st.tail_type_id = read_le32(tailp + 0x84);
        if (st.head_type_id != st.tail_type_id) {
            return Result<ParsedNvdb>::failure("NVDB surface tail head/tail type_id mismatch");
        }
        if (st.head_type_id != kSurfaceTypeIdPrimary && st.head_type_id != kSurfaceTypeIdSecondary) {
            return Result<ParsedNvdb>::failure("NVDB unsupported surface type_id");
        }
        for (const auto& [tc, tl] : surf.tiles) {
            (void)tc;
            if (tl.poly_count > 0 && static_cast<std::uint32_t>(tl.agent_id) != st.head_type_id) {
                return Result<ParsedNvdb>::failure("NVDB tile agent_id disagrees with surface tail type_id");
            }
        }
        for (std::size_t i = 0; i < 4; ++i) {
            st.agent_params[i] = read_f32(tailp + 0x04 + i * 4);
            if (!std::isfinite(st.agent_params[i])) {
                return Result<ParsedNvdb>::failure("NVDB non-finite surface agent_params");
            }
        }
        for (std::size_t i = 0; i < 3; ++i) st.extra_params[i] = read_f32(tailp + 0x14 + i * 4);
        for (std::size_t i = 0; i < 4; ++i) st.grid_params[i] = read_le32(tailp + 0x20 + i * 4);
        for (std::size_t i = 0; i < 8; ++i) st.reserved_slots[i] = read_le32(tailp + 0x30 + i * 4);
        for (std::size_t i = 0; i < 3; ++i) {
            st.bounds_center[i] = read_f32(tailp + 0x50 + i * 4);
            st.bounds_extents[i] = read_f32(tailp + 0x5C + i * 4);
            if (!std::isfinite(st.bounds_center[i]) || !std::isfinite(st.bounds_extents[i])) {
                return Result<ParsedNvdb>::failure("NVDB non-finite surface bounds");
            }
        }
        for (std::size_t i = 0; i < 4; ++i) {
            st.rotation_quat[i] = read_f32(tailp + 0x68 + i * 4);
            if (!std::isfinite(st.rotation_quat[i])) {
                return Result<ParsedNvdb>::failure("NVDB non-finite surface rotation quaternion");
            }
        }
        for (std::size_t i = 0; i < 3; ++i) {
            st.translation[i] = read_f32(tailp + 0x78 + i * 4);
            if (!std::isfinite(st.translation[i])) {
                return Result<ParsedNvdb>::failure("NVDB non-finite surface translation");
            }
        }
        const bool unit_rot = std::fabs(st.rotation_quat[0]) <= kTransformTolerance &&
                              std::fabs(st.rotation_quat[1]) <= kTransformTolerance &&
                              std::fabs(st.rotation_quat[2]) <= kTransformTolerance &&
                              std::fabs(std::fabs(st.rotation_quat[3]) - 1.0f) <= kTransformTolerance;
        const bool zero_trans = std::fabs(st.translation[0]) <= kTransformTolerance &&
                                std::fabs(st.translation[1]) <= kTransformTolerance &&
                                std::fabs(st.translation[2]) <= kTransformTolerance;
        st.identity_transform = unit_rot && zero_trans;
        if (!st.identity_transform) {
            return Result<ParsedNvdb>::failure("NVDB non-identity surface transform rejected");
        }

        off = payload_end;
        out.surfaces.push_back(std::move(surf));
    }

    if (off != data.size()) {
        return Result<ParsedNvdb>::failure("NVDB trailing garbage bytes: " +
                                           std::to_string(data.size() - off));
    }
    out.sha256 = sha256_hex(data);
    return Result<ParsedNvdb>::success(std::move(out));
}

// --------------------------- 载荷级差分 ---------------------------

std::size_t NvdbDiffReport::total_trailer_only_changed() const noexcept {
    std::size_t n = 0;
    for (const auto& s : surfaces) n += s.trailer_only_changed;
    return n;
}

std::size_t NvdbDiffReport::total_only_bmax_y_changed() const noexcept {
    std::size_t n = 0;
    for (const auto& s : surfaces) n += s.only_bmax_y_changed;
    return n;
}

std::size_t NvdbDiffReport::total_other_payload_changed() const noexcept {
    std::size_t n = 0;
    for (const auto& s : surfaces) n += s.other_payload_changed;
    return n;
}

std::size_t NvdbDiffReport::total_added_or_removed() const noexcept {
    std::size_t n = 0;
    for (const auto& s : surfaces) n += s.added_tiles + s.removed_tiles;
    return n;
}

bool NvdbDiffReport::has_actionable_geometry_change() const noexcept {
    return comparable && (total_only_bmax_y_changed() + total_other_payload_changed() +
                          total_added_or_removed()) > 0;
}

bool NvdbDiffReport::is_trailer_only_change() const noexcept {
    return comparable && total_trailer_only_changed() > 0 && !has_actionable_geometry_change();
}

NvdbDiffReport diff_nvdb_payloads(const ParsedNvdb& baseline, const ParsedNvdb& current) {
    NvdbDiffReport rep{};
    rep.baseline_sha256 = baseline.sha256;
    rep.current_sha256 = current.sha256;
    if (baseline.map_id != current.map_id) {
        rep.comparable = false;
        rep.uncomparable_reason = "NVDB map_id mismatch";
        return rep;
    }
    if (baseline.surfaces.size() != current.surfaces.size()) {
        rep.comparable = false;
        rep.uncomparable_reason = "NVDB surface_count mismatch";
        return rep;
    }
    rep.comparable = true;
    rep.surfaces.reserve(baseline.surfaces.size());

    for (std::size_t s = 0; s < baseline.surfaces.size(); ++s) {
        const auto& sb = baseline.surfaces[s];
        const auto& sc = current.surfaces[s];
        SurfaceDiffSummary sum{};
        sum.surface_index = s;
        sum.surface_name = sc.name.empty() ? sb.name : sc.name;

        std::set<NavTileCoord> coords;
        for (const auto& [k, _] : sb.tiles) coords.insert(k);
        for (const auto& [k, _] : sc.tiles) coords.insert(k);

        for (const auto& coord : coords) {
            const auto it_b = sb.tiles.find(coord);
            const auto it_c = sc.tiles.find(coord);
            ++sum.total_compared;
            if (it_b == sb.tiles.end()) {
                ++sum.added_tiles;
                rep.changed_tiles.push_back({s, coord, TileDiffKind::ADDED_TILE});
                continue;
            }
            if (it_c == sc.tiles.end()) {
                ++sum.removed_tiles;
                rep.changed_tiles.push_back({s, coord, TileDiffKind::REMOVED_TILE});
                continue;
            }
            const auto& tb = it_b->second;
            const auto& tc = it_c->second;
            const bool payload_eq = (tb.payload_sha256 == tc.payload_sha256);
            const bool trailer_eq = (tb.trailer == tc.trailer);
            if (payload_eq && trailer_eq) {
                ++sum.same_payload_and_trailer;
            } else if (payload_eq && !trailer_eq) {
                ++sum.trailer_only_changed;
                rep.changed_tiles.push_back({s, coord, TileDiffKind::TRAILER_ONLY_CHANGED});
            } else if (tb.payload_size == tc.payload_size &&
                       tb.payload_masked_bmax_y_sha256 == tc.payload_masked_bmax_y_sha256 &&
                       tb.bmax_y_bits != tc.bmax_y_bits) {
                ++sum.only_bmax_y_changed;
                rep.changed_tiles.push_back({s, coord, TileDiffKind::ONLY_BMAX_Y_CHANGED});
            } else {
                ++sum.other_payload_changed;
                rep.changed_tiles.push_back({s, coord, TileDiffKind::OTHER_PAYLOAD_CHANGED});
            }
        }
        rep.surfaces.push_back(std::move(sum));
    }
    return rep;
}

// --------------------------- 严格加载器 ---------------------------

WorldSnapshot StrictSnapshotLoader::load_snapshot(const SnapshotLoadRequest& request) const {
    WorldSnapshot snap{};
    snap.data_source = request.declared_source;
    for (std::size_t i = 0; i < kSnapshotLayerCount; ++i) {
        snap.layers[i].kind = static_cast<SnapshotLayerKind>(i);
        snap.layers[i].availability = LayerAvailability::MISSING;
    }

    // 1. Pre-pass 目录枚举（记录文件集合/大小/mtime/完整 SHA-256）。
    auto pre_enum = enumerate_directory_fingerprints(request.root_dir);
    if (!pre_enum.ok()) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::MANIFEST_MISSING_OR_INVALID);
        snap.diagnostics.push_back(pre_enum.error);
        snap.validity = SnapshotValidity::INVALID_CORRUPTED;
        return snap;
    }
    snap.enum_audit.pre_files = std::move(pre_enum.value);
    snap.enum_audit.pre_file_count = snap.enum_audit.pre_files.size();

    // 2. 完整 SHA-256 内容去重（保留唯一有效样本计数，记录副本关系）。
    std::map<std::string, std::string> sha_to_canonical;
    std::map<std::string, FileFingerprint> pre_by_rel;
    std::map<std::string, std::size_t> sha_copy_count;
    for (const auto& fp : snap.enum_audit.pre_files) {
        pre_by_rel[fp.rel_path] = fp;
        if (fp.rel_path == "blueprint_manifest.json") continue;
        ++sha_copy_count[fp.sha256];
        auto it = sha_to_canonical.find(fp.sha256);
        if (it == sha_to_canonical.end()) {
            sha_to_canonical.emplace(fp.sha256, fp.rel_path);
        } else {
            // 若新路径是规范目录而旧路径不是，交换规范主路径。
            if (is_canonical_cache_rel_path(fp.rel_path) && !is_canonical_cache_rel_path(it->second)) {
                snap.enum_audit.duplicate_files.push_back({fp.rel_path, it->second, fp.sha256});
                it->second = fp.rel_path;
            } else {
                snap.enum_audit.duplicate_files.push_back({it->second, fp.rel_path, fp.sha256});
            }
        }
    }
    snap.enum_audit.unique_content_count = sha_to_canonical.size();

    // 3. 解析严格 manifest（严禁跨账号/回退其他 manifest）。
    std::optional<ParsedManifest> manifest;
    const fs::path manifest_path = request.root_dir / "blueprint_manifest.json";
    if (pre_by_rel.find("blueprint_manifest.json") != pre_by_rel.end()) {
        auto mres = parse_manifest_file(manifest_path);
        if (!mres.ok()) {
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::MANIFEST_MISSING_OR_INVALID);
            snap.diagnostics.push_back(mres.error);
        } else {
            manifest = std::move(mres.value);
            snap.snapshot_id = manifest->snapshot_id;
            snap.account_key = manifest->account_key;
            snap.island_instance_id = manifest->island_instance_id;
            snap.template_map_key = manifest->template_map_key;
            snap.game_version = manifest->game_version;
            snap.coordinate_version = manifest->coordinate_version;
            snap.world_grid = manifest->world_grid;
        }
    } else if (request.require_manifest) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::MANIFEST_MISSING_OR_INVALID);
        snap.diagnostics.push_back("strict mode requires blueprint_manifest.json");
    } else {
        snap.account_key = request.expected_account_key;
        snap.island_instance_id = request.expected_island_instance_id;
        snap.template_map_key = request.expected_template_map_key;
        snap.game_version = request.expected_game_version;
        snap.coordinate_version = request.expected_coordinate_version;
        snap.world_grid = request.expected_world_grid;
    }

    // 4. 校验身份与网格契约（绝不静默回退）。
    if (snap.account_key.empty() ||
        (!request.expected_account_key.empty() && snap.account_key != request.expected_account_key)) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::ACCOUNT_KEY_MISMATCH);
    }
    if (snap.island_instance_id.empty() ||
        (!request.expected_island_instance_id.empty() &&
         snap.island_instance_id != request.expected_island_instance_id)) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::ISLAND_INSTANCE_MISMATCH);
    }
    if (snap.template_map_key.empty() ||
        (!request.expected_template_map_key.empty() &&
         snap.template_map_key != request.expected_template_map_key)) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::TEMPLATE_MAP_MISMATCH);
    }
    if (snap.game_version.empty() ||
        (!request.expected_game_version.empty() && snap.game_version != request.expected_game_version)) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::GAME_VERSION_MISMATCH);
    }
    if (snap.coordinate_version != kCoordinateVersion ||
        (!request.expected_coordinate_version.empty() &&
         snap.coordinate_version != request.expected_coordinate_version)) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::COORDINATE_VERSION_MISMATCH);
    }
    if (!snap.world_grid.is_valid() || !snap.world_grid.equals(request.expected_world_grid)) {
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::WORLD_GRID_MISMATCH);
    }

    // 5. 定位各图层唯一待解析文件（按清单显式绑定，或无清单模式按 SHA-256 去重且禁止按文件名数值排序）。
    std::map<SnapshotLayerKind, std::string> target_rel;
    std::map<SnapshotLayerKind, std::string> expected_sha;
    if (manifest.has_value()) {
        if (!manifest->navmesh_rel_path.empty()) {
            target_rel[SnapshotLayerKind::Navmesh] = manifest->navmesh_rel_path;
            if (!manifest->navmesh_sha256.empty()) {
                expected_sha[SnapshotLayerKind::Navmesh] = manifest->navmesh_sha256;
            }
        }
        for (const auto& [k, pair] : manifest->layer_rel_and_sha) {
            target_rel[k] = pair.first;
            if (!pair.second.empty()) expected_sha[k] = pair.second;
        }
    } else if (!request.require_manifest) {
        std::map<SnapshotLayerKind, std::set<std::string>> unique_shas_per_layer;
        for (const auto& [sha, canonical_rel] : sha_to_canonical) {
            const auto kind = classify_rel_path_layer(canonical_rel, snap.template_map_key);
            if (!kind.has_value()) continue;
            unique_shas_per_layer[*kind].insert(sha);
            target_rel[*kind] = canonical_rel;
        }
        for (const auto& [kind, shas] : unique_shas_per_layer) {
            if (shas.size() > 1u) {
                // 同槽位出现多份内容不同的文件且无清单绑定：绝不按文件名数值猜新旧！
                target_rel.erase(kind);
                auto& ev = snap.layer(kind);
                ev.availability = LayerAvailability::UNVERIFIED;
                ev.diagnostic = "ambiguous multiple distinct content versions (" +
                                std::to_string(shas.size()) + "); numeric filename ordering forbidden";
                push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNVERIFIED_LAYER);
                if (kind == SnapshotLayerKind::Navmesh) {
                    push_unique_reason(snap.load_issues, AcceptanceRejectReason::NAV_OPENAREA_MISMATCH);
                }
            }
        }
    }

    // 6. 逐层严格二进制解析。
    for (const auto& [kind, rel] : target_rel) {
        auto& ev = snap.layer(kind);
        ev.source_rel_path = rel;
        const auto fp_it = pre_by_rel.find(rel);
        if (fp_it == pre_by_rel.end()) {
            ev.availability = LayerAvailability::MISSING;
            ev.diagnostic = "declared layer file missing on disk: " + rel;
            continue;
        }
        ev.size_bytes = fp_it->second.size_bytes;
        ev.mtime_ns = fp_it->second.mtime_ns;
        ev.sha256 = fp_it->second.sha256;
        if (const auto cit = sha_copy_count.find(ev.sha256); cit != sha_copy_count.end() && cit->second > 1) {
            ev.duplicate_copy_count = cit->second - 1;
        }
        if (const auto sit = expected_sha.find(kind);
            sit != expected_sha.end() && !sit->second.empty() && sit->second != ev.sha256) {
            ev.availability = LayerAvailability::UNREADABLE;
            ev.diagnostic = "sha256 differs from manifest expectation";
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNREADABLE_LAYER);
            if (kind == SnapshotLayerKind::Navmesh) {
                push_unique_reason(snap.load_issues, AcceptanceRejectReason::NAV_OPENAREA_MISMATCH);
            }
            continue;
        }

        auto bytes = read_file_bytes(request.root_dir / rel);
        if (!bytes.ok()) {
            ev.availability = LayerAvailability::UNREADABLE;
            ev.diagnostic = bytes.error;
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNREADABLE_LAYER);
            continue;
        }

        if (kind == SnapshotLayerKind::Navmesh) {
            const auto expected_mid = extract_map_id_from_template(snap.template_map_key);
            auto parsed = parse_nvdb_strict(bytes.value, expected_mid);
            if (!parsed.ok()) {
                ev.availability = LayerAvailability::UNREADABLE;
                ev.diagnostic = parsed.error;
                push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNREADABLE_LAYER);
            } else {
                std::size_t poly_total = 0;
                for (const auto& s : parsed.value.surfaces) {
                    for (const auto& [_, tile] : s.tiles) poly_total += tile.polygons.size();
                }
                ev.cell_or_poly_count = poly_total;
                ev.availability = (poly_total > 0) ? LayerAvailability::PRESENT
                                                   : LayerAvailability::KNOWN_EMPTY;
                ev.diagnostic = "parsed ok";
                snap.parsed_navmesh = std::move(parsed.value);
            }
        } else {
            auto parsed = parse_btid_strict(bytes.value, snap.template_map_key);
            if (!parsed.ok()) {
                ev.availability = LayerAvailability::UNREADABLE;
                ev.diagnostic = parsed.error;
                push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNREADABLE_LAYER);
            } else {
                ev.cell_or_poly_count = parsed.value.unique_cells.size();
                ev.availability = (parsed.value.raw_cell_count > 0) ? LayerAvailability::PRESENT
                                                                    : LayerAvailability::KNOWN_EMPTY;
                ev.diagnostic = "parsed ok";
                snap.parsed_btids.emplace(kind, std::move(parsed.value));
            }
        }
    }

    // 7. 触发可选测试钩子并执行 Post-pass 二次目录枚举校验（捕获同大小覆盖与并发写入）。
    if (request.between_enum_passes_hook) request.between_enum_passes_hook();
    auto post_enum = enumerate_directory_fingerprints(request.root_dir);
    if (!post_enum.ok()) {
        snap.enum_audit.consistent = false;
        snap.enum_audit.discrepancies.push_back("post-pass enum failed: " + post_enum.error);
        push_unique_reason(snap.load_issues, AcceptanceRejectReason::DIRECTORY_ENUM_CHANGED);
    } else {
        snap.enum_audit.post_files = std::move(post_enum.value);
        snap.enum_audit.post_file_count = snap.enum_audit.post_files.size();
        std::map<std::string, FileFingerprint> post_by_rel;
        for (const auto& fp : snap.enum_audit.post_files) post_by_rel[fp.rel_path] = fp;

        std::set<std::string> changed_rels;
        for (const auto& [rel, pre] : pre_by_rel) {
            const auto it = post_by_rel.find(rel);
            if (it == post_by_rel.end()) {
                snap.enum_audit.discrepancies.push_back("file removed between passes: " + rel);
                changed_rels.insert(rel);
            } else {
                const auto& post = it->second;
                if (pre.size_bytes != post.size_bytes || pre.mtime_ns != post.mtime_ns ||
                    pre.sha256 != post.sha256) {
                    if (pre.size_bytes == post.size_bytes && pre.sha256 != post.sha256) {
                        snap.enum_audit.same_size_overwrite_detected = true;
                        snap.enum_audit.discrepancies.push_back("same-size overwrite detected: " + rel);
                    } else {
                        snap.enum_audit.discrepancies.push_back("file mutated between passes: " + rel);
                    }
                    changed_rels.insert(rel);
                }
            }
        }
        for (const auto& [rel, _] : post_by_rel) {
            if (pre_by_rel.find(rel) == pre_by_rel.end()) {
                snap.enum_audit.discrepancies.push_back("file added between passes: " + rel);
                changed_rels.insert(rel);
            }
        }
        snap.enum_audit.consistent = snap.enum_audit.discrepancies.empty();
        if (!snap.enum_audit.consistent) {
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::DIRECTORY_ENUM_CHANGED);
            for (auto& ev : snap.layers) {
                if (!ev.source_rel_path.empty() && changed_rels.count(ev.source_rel_path) > 0) {
                    ev.availability = LayerAvailability::UNREADABLE;
                    ev.diagnostic = "file changed between pre/post directory enumeration";
                    push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNREADABLE_LAYER);
                }
            }
        }
    }

    // 8. 跨层几何一致性校验（OpenArea vs NVDB Surface 0）。
    const auto open_it = snap.parsed_btids.find(SnapshotLayerKind::OpenArea);
    if (snap.parsed_navmesh.has_value() && open_it != snap.parsed_btids.end() &&
        snap.layer(SnapshotLayerKind::Navmesh).availability == LayerAvailability::PRESENT &&
        snap.layer(SnapshotLayerKind::OpenArea).availability == LayerAvailability::PRESENT) {
        snap.nav_openarea_check = verify_nav_openarea_cross_check(
            *snap.parsed_navmesh, open_it->second, snap.world_grid,
            request.require_square_holes_in_openarea);
        if (!snap.nav_openarea_check.passed) {
            snap.layer(SnapshotLayerKind::Navmesh).availability = LayerAvailability::UNVERIFIED;
            snap.layer(SnapshotLayerKind::Navmesh).diagnostic = snap.nav_openarea_check.diagnostic;
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::NAV_OPENAREA_MISMATCH);
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNVERIFIED_LAYER);
        }
    }

    // 9. 检查必需层完整性并判定整体有效性。
    bool any_required_missing = false;
    bool any_required_unverified_or_interp = false;
    bool any_unreadable = false;
    for (const auto& ev : snap.layers) {
        if (ev.availability == LayerAvailability::UNREADABLE) any_unreadable = true;
    }
    for (const auto req_kind : request.required_layers) {
        const auto av = snap.layer(req_kind).availability;
        if (av == LayerAvailability::MISSING) {
            any_required_missing = true;
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::MISSING_REQUIRED_LAYER);
        } else if (av == LayerAvailability::UNREADABLE) {
            any_unreadable = true;
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNREADABLE_LAYER);
        } else if (av == LayerAvailability::UNVERIFIED) {
            any_required_unverified_or_interp = true;
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::UNVERIFIED_LAYER);
        } else if (av == LayerAvailability::INTERPOLATED) {
            any_required_unverified_or_interp = true;
            push_unique_reason(snap.load_issues, AcceptanceRejectReason::INTERPOLATED_LAYER_DISALLOWED);
        }
    }

    auto has_issue = [&](AcceptanceRejectReason r) {
        return std::find(snap.load_issues.begin(), snap.load_issues.end(), r) != snap.load_issues.end();
    };
    if (any_unreadable || !snap.enum_audit.consistent ||
        has_issue(AcceptanceRejectReason::MANIFEST_MISSING_OR_INVALID)) {
        snap.validity = SnapshotValidity::INVALID_CORRUPTED;
    } else if (has_issue(AcceptanceRejectReason::ACCOUNT_KEY_MISMATCH) ||
               has_issue(AcceptanceRejectReason::ISLAND_INSTANCE_MISMATCH) ||
               has_issue(AcceptanceRejectReason::TEMPLATE_MAP_MISMATCH) ||
               has_issue(AcceptanceRejectReason::GAME_VERSION_MISMATCH) ||
               has_issue(AcceptanceRejectReason::COORDINATE_VERSION_MISMATCH) ||
               has_issue(AcceptanceRejectReason::WORLD_GRID_MISMATCH) ||
               has_issue(AcceptanceRejectReason::NAV_OPENAREA_MISMATCH)) {
        snap.validity = SnapshotValidity::INVALID_MISMATCH;
    } else if (any_required_missing) {
        snap.validity = SnapshotValidity::INVALID_INCOMPLETE;
    } else if (any_required_unverified_or_interp) {
        snap.validity = SnapshotValidity::DEGRADED_READONLY;
    } else {
        snap.validity = SnapshotValidity::VALID;
    }
    return snap;
}

// --------------------------- 严格准入守卫 ---------------------------

bool AcceptanceGateResult::has_reason(AcceptanceRejectReason reason) const noexcept {
    return std::find(reasons.begin(), reasons.end(), reason) != reasons.end();
}

AcceptanceGateResult StrictSnapshotLoader::evaluate_acceptance_gate(
    const WorldSnapshot& snapshot,
    const SnapshotExpectation& expected) {
    AcceptanceGateResult gate{};
    for (const auto r : snapshot.load_issues) push_unique_reason(gate.reasons, r);

    if (expected.account_key.empty() || snapshot.account_key.empty() ||
        snapshot.account_key != expected.account_key) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::ACCOUNT_KEY_MISMATCH);
        gate.diagnostics.push_back("account_key missing or mismatch");
    }
    if (expected.island_instance_id.empty() || snapshot.island_instance_id.empty() ||
        snapshot.island_instance_id != expected.island_instance_id) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::ISLAND_INSTANCE_MISMATCH);
        gate.diagnostics.push_back("island_instance_id missing or mismatch");
    }
    if (expected.template_map_key.empty() || snapshot.template_map_key.empty() ||
        snapshot.template_map_key != expected.template_map_key) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::TEMPLATE_MAP_MISMATCH);
        gate.diagnostics.push_back("template_map_key missing or mismatch");
    }
    if (expected.game_version.empty() || snapshot.game_version.empty() ||
        snapshot.game_version != expected.game_version) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::GAME_VERSION_MISMATCH);
        gate.diagnostics.push_back("game_version missing or mismatch");
    }
    if (expected.coordinate_version != kCoordinateVersion ||
        snapshot.coordinate_version != expected.coordinate_version) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::COORDINATE_VERSION_MISMATCH);
        gate.diagnostics.push_back("coordinate_version mismatch");
    }
    if (!expected.world_grid.is_valid() || !snapshot.world_grid.equals(expected.world_grid)) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::WORLD_GRID_MISMATCH);
        gate.diagnostics.push_back("world_grid parameters mismatch");
    }
    if (!snapshot.enum_audit.consistent) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::DIRECTORY_ENUM_CHANGED);
        gate.diagnostics.push_back("double directory enumeration inconsistent");
    }
    if (snapshot.validity != SnapshotValidity::VALID) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::SNAPSHOT_NOT_VALID);
        gate.diagnostics.push_back("snapshot validity is " + std::string(to_string(snapshot.validity)));
    }
    if (expected.require_nav_openarea_cross_check &&
        (!snapshot.nav_openarea_check.executed || !snapshot.nav_openarea_check.passed)) {
        push_unique_reason(gate.reasons, AcceptanceRejectReason::NAV_OPENAREA_MISMATCH);
        gate.diagnostics.push_back("nav/OpenArea cross-check missing or failed");
    }

    for (const auto kind : expected.required_layers) {
        const auto av = snapshot.layer(kind).availability;
        if (av == LayerAvailability::MISSING) {
            push_unique_reason(gate.reasons, AcceptanceRejectReason::MISSING_REQUIRED_LAYER);
            gate.diagnostics.push_back("required layer missing: " + std::string(to_string(kind)));
        } else if (av == LayerAvailability::UNREADABLE) {
            push_unique_reason(gate.reasons, AcceptanceRejectReason::UNREADABLE_LAYER);
            gate.diagnostics.push_back("required layer unreadable: " + std::string(to_string(kind)));
        } else if (av == LayerAvailability::UNVERIFIED) {
            push_unique_reason(gate.reasons, AcceptanceRejectReason::UNVERIFIED_LAYER);
            gate.diagnostics.push_back("required layer unverified: " + std::string(to_string(kind)));
        } else if (av == LayerAvailability::INTERPOLATED) {
            push_unique_reason(gate.reasons, AcceptanceRejectReason::INTERPOLATED_LAYER_DISALLOWED);
            gate.diagnostics.push_back("required layer interpolated: " + std::string(to_string(kind)));
        }
    }

    if (expected.construction_diff != nullptr) {
        if (!expected.construction_diff->comparable) {
            push_unique_reason(gate.reasons, AcceptanceRejectReason::UNVERIFIED_LAYER);
            gate.diagnostics.push_back("construction diff uncomparable: " +
                                       expected.construction_diff->uncomparable_reason);
        } else if (expected.construction_diff->is_trailer_only_change()) {
            push_unique_reason(gate.reasons, AcceptanceRejectReason::TRAILER_ONLY_CHANGE_NOT_ACTIONABLE);
            gate.diagnostics.push_back(
                "only 16B tile trailers changed while VAND payloads are identical; cannot confirm build");
        }
    }

    gate.accepted = gate.reasons.empty();
    gate.allow_construction_commands = gate.accepted;
    gate.allow_auto_retry = false;
    gate.confirm_construction_completed =
        gate.accepted && (expected.construction_diff == nullptr ||
                          expected.construction_diff->has_actionable_geometry_change());
    return gate;
}

// --------------------------- 只读快照原子落盘 ---------------------------

Result<AtomicCommitReceipt> StrictSnapshotLoader::commit_readonly_snapshot_atomic(
    const AtomicCommitRequest& request) {
    if (request.source_cache_root.empty() || request.app_snapshot_root.empty() ||
        request.snapshot_id.empty() || request.account_key.empty() ||
        request.island_instance_id.empty() || request.template_map_key.empty() ||
        request.game_version.empty() || !request.world_grid.is_valid()) {
        return Result<AtomicCommitReceipt>::failure("invalid atomic commit request metadata");
    }
    // 硬性红线：严禁写回游戏缓存目录或其任何子目录。
    if (is_same_or_subpath(request.app_snapshot_root, request.source_cache_root)) {
        return Result<AtomicCommitReceipt>::failure(
            "refused: app_snapshot_root overlaps read-only source_cache_root");
    }

    std::error_code ec;
    const fs::path snapshots_base = request.app_snapshot_root / "snapshots";
    fs::create_directories(snapshots_base, ec);
    if (ec) {
        return Result<AtomicCommitReceipt>::failure("cannot create snapshots base dir: " + ec.message());
    }
    const fs::path staging_dir = snapshots_base / (".staging_" + request.snapshot_id + "_" + unique_nonce());
    const fs::path final_dir = snapshots_base / request.snapshot_id;
    if (fs::exists(final_dir, ec)) {
        return Result<AtomicCommitReceipt>::failure("snapshot_id already exists: " + request.snapshot_id);
    }
    fs::create_directories(staging_dir, ec);
    if (ec) {
        return Result<AtomicCommitReceipt>::failure("cannot create staging dir: " + ec.message());
    }

    auto cleanup_staging = [&]() {
        std::error_code rem_ec;
        fs::remove_all(staging_dir, rem_ec);
    };

    auto copy_and_verify = [&](const std::string& rel) -> Result<std::string> {
        const fs::path src = request.source_cache_root / rel;
        const fs::path dst = staging_dir / rel;
        auto bytes = read_file_bytes(src);
        if (!bytes.ok()) return Result<std::string>::failure(bytes.error);
        const std::string src_sha = sha256_hex(bytes.value);
        std::error_code mk_ec;
        fs::create_directories(dst.parent_path(), mk_ec);
        {
            std::ofstream ofs(dst, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) {
                return Result<std::string>::failure("cannot write staged file: " + dst.generic_string());
            }
            if (!bytes.value.empty()) {
                ofs.write(reinterpret_cast<const char*>(bytes.value.data()),
                          static_cast<std::streamsize>(bytes.value.size()));
            }
            ofs.flush();
            if (!ofs.good()) return Result<std::string>::failure("staged write failed: " + rel);
        }
        auto dst_sha = sha256_file_hex(dst);
        if (!dst_sha.ok() || dst_sha.value != src_sha) {
            return Result<std::string>::failure("staged sha256 verification failed: " + rel);
        }
        return Result<std::string>::success(src_sha);
    };

    JsonValue manifest = JsonValue::object();
    manifest.set("schema_version", kSnapshotManifestSchemaVersion);
    manifest.set("snapshot_id", request.snapshot_id);
    manifest.set("account_key", request.account_key);
    manifest.set("island_instance_id", request.island_instance_id);
    manifest.set("template_map_key", request.template_map_key);
    manifest.set("game_version", request.game_version);
    manifest.set("coordinate_version", request.coordinate_version);

    JsonValue wg = JsonValue::object();
    wg.set("gx_min", request.world_grid.gx_min);
    wg.set("gz_min", request.world_grid.gz_min);
    wg.set("width", request.world_grid.width);
    wg.set("height", request.world_grid.height);
    wg.set("origin_gx", request.world_grid.origin_gx);
    wg.set("origin_gz", request.world_grid.origin_gz);
    wg.set("meters_per_cell", request.world_grid.meters_per_cell);
    manifest.set("world_grid", std::move(wg));

    if (!request.source_navmesh_rel_path.empty()) {
        auto sha = copy_and_verify(request.source_navmesh_rel_path);
        if (!sha.ok()) {
            cleanup_staging();
            return Result<AtomicCommitReceipt>::failure(sha.error);
        }
        manifest.set("navmesh_rel_path", request.source_navmesh_rel_path);
        manifest.set("navmesh_sha256", sha.value);
    }

    JsonValue layers_obj = JsonValue::object();
    for (const auto& [kind, rel] : request.source_layer_rel_paths) {
        if (kind == SnapshotLayerKind::Navmesh || rel.empty()) continue;
        auto sha = copy_and_verify(rel);
        if (!sha.ok()) {
            cleanup_staging();
            return Result<AtomicCommitReceipt>::failure(sha.error);
        }
        JsonValue entry = JsonValue::object();
        entry.set("rel_path", rel);
        entry.set("sha256", sha.value);
        layers_obj.set(std::string(to_string(kind)), std::move(entry));
    }
    manifest.set("layers", std::move(layers_obj));

    auto mf_write = atomic_write_text_file(staging_dir / "blueprint_manifest.json", manifest.dump() + "\n");
    if (!mf_write.ok()) {
        cleanup_staging();
        return Result<AtomicCommitReceipt>::failure(mf_write.error);
    }

    fs::rename(staging_dir, final_dir, ec);
    if (ec) {
        cleanup_staging();
        return Result<AtomicCommitReceipt>::failure("atomic snapshot dir commit failed: " + ec.message());
    }

    // 保留上一版指针（不删除旧快照目录），再原子切换 current_snapshot.json。
    const fs::path current_ptr = request.app_snapshot_root / "current_snapshot.json";
    const fs::path prev_ptr = request.app_snapshot_root / "previous_snapshot.json";
    std::string previous_id;
    if (fs::is_regular_file(current_ptr, ec)) {
        auto prev_bytes = read_file_bytes(current_ptr);
        if (prev_bytes.ok()) {
            auto pj = parse_json(std::string_view(reinterpret_cast<const char*>(prev_bytes.value.data()),
                                                  prev_bytes.value.size()));
            if (pj.ok() && pj.value.is_object()) {
                if (const auto* sid = pj.value.find("snapshot_id"); sid && sid->is_string()) {
                    previous_id = sid->as_string();
                }
            }
        }
        if (!previous_id.empty()) {
            JsonValue prev_obj = JsonValue::object();
            prev_obj.set("snapshot_id", previous_id);
            prev_obj.set("relative_dir", "snapshots/" + previous_id);
            auto pw = atomic_write_text_file(prev_ptr, prev_obj.dump() + "\n");
            if (!pw.ok()) return Result<AtomicCommitReceipt>::failure(pw.error);
        }
    }

    JsonValue cur_obj = JsonValue::object();
    cur_obj.set("snapshot_id", request.snapshot_id);
    cur_obj.set("relative_dir", "snapshots/" + request.snapshot_id);
    cur_obj.set("account_key", request.account_key);
    cur_obj.set("island_instance_id", request.island_instance_id);
    cur_obj.set("template_map_key", request.template_map_key);
    auto cw = atomic_write_text_file(current_ptr, cur_obj.dump() + "\n");
    if (!cw.ok()) return Result<AtomicCommitReceipt>::failure(cw.error);

    AtomicCommitReceipt receipt{};
    receipt.snapshot_id = request.snapshot_id;
    receipt.previous_snapshot_id = previous_id;
    receipt.committed_snapshot_dir = final_dir;
    if (!previous_id.empty()) receipt.previous_snapshot_dir = snapshots_base / previous_id;
    receipt.current_pointer_file = current_ptr;
    receipt.previous_pointer_file = prev_ptr;
    receipt.manifest_file = final_dir / "blueprint_manifest.json";
    return Result<AtomicCommitReceipt>::success(std::move(receipt));
}

} // namespace petit::blueprint
