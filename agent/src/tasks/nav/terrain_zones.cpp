#include "petit/nav/terrain_zones.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"

namespace petit::nav {

namespace {

namespace fs = std::filesystem;

constexpr double kEdtInf = 1e12;

// Felzenszwalb & Huttenlocher O(N) 精确一维平方欧氏距离变换；跳过 kEdtInf 防止 inf-inf=NaN。
void edt1d_sq(const double* f,
              int n,
              double* d,
              std::vector<int>& v,
              std::vector<double>& z) {
    int k = -1;
    for (int q = 0; q < n; ++q) {
        if (f[q] >= kEdtInf * 0.5) continue;
        if (k < 0) {
            k = 0;
            v[0] = q;
            z[0] = -std::numeric_limits<double>::infinity();
            z[1] = std::numeric_limits<double>::infinity();
            continue;
        }
        double s = 0.0;
        while (true) {
            const int vk = v[static_cast<std::size_t>(k)];
            s = ((f[q] + static_cast<double>(q) * static_cast<double>(q)) -
                 (f[vk] + static_cast<double>(vk) * static_cast<double>(vk))) /
                (2.0 * static_cast<double>(q - vk));
            if (s > z[static_cast<std::size_t>(k)]) break;
            --k;
            if (k < 0) break;
        }
        ++k;
        v[static_cast<std::size_t>(k)] = q;
        z[static_cast<std::size_t>(k)] =
            (k == 0) ? -std::numeric_limits<double>::infinity() : s;
        z[static_cast<std::size_t>(k + 1)] = std::numeric_limits<double>::infinity();
    }
    if (k < 0) {
        for (int q = 0; q < n; ++q) d[q] = kEdtInf;
        return;
    }
    int idx = 0;
    for (int q = 0; q < n; ++q) {
        while (z[static_cast<std::size_t>(idx + 1)] < static_cast<double>(q)) {
            ++idx;
        }
        const int vi = v[static_cast<std::size_t>(idx)];
        const double dx = static_cast<double>(q - vi);
        d[q] = dx * dx + f[vi];
    }
}

// 计算每个格到「source_zero_mask == 1」最近格的精确平方欧氏距离；
// pad_zero_border=true 时视栅格外围 1 圈为 0 源（用于前景连通域内切半径 r_max，避免贴边虚大）。
std::vector<double> compute_edt2_to_sources(const std::vector<std::uint8_t>& source_zero_mask,
                                            int w,
                                            int h,
                                            bool pad_zero_border) {
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<double> out(total, kEdtInf);
    if (w <= 0 || h <= 0 || source_zero_mask.size() != total) return out;

    const int pw = pad_zero_border ? (w + 2) : w;
    const int ph = pad_zero_border ? (h + 2) : h;
    const int off = pad_zero_border ? 1 : 0;
    const std::size_t ptotal = static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph);

    std::vector<double> grid(ptotal, 0.0);
    if (!pad_zero_border) {
        std::fill(grid.begin(), grid.end(), kEdtInf);
    }
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t sidx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(c);
            const std::size_t pidx = static_cast<std::size_t>(r + off) * static_cast<std::size_t>(pw) +
                                     static_cast<std::size_t>(c + off);
            grid[pidx] = (source_zero_mask[sidx] != 0u) ? 0.0 : kEdtInf;
        }
    }

    const int max_dim = std::max(pw, ph);
    std::vector<double> f(static_cast<std::size_t>(max_dim), kEdtInf);
    std::vector<double> d(static_cast<std::size_t>(max_dim), kEdtInf);
    std::vector<int> v(static_cast<std::size_t>(max_dim), 0);
    std::vector<double> z(static_cast<std::size_t>(max_dim + 1), 0.0);

    // Pass 1: 逐列变换
    for (int c = 0; c < pw; ++c) {
        for (int r = 0; r < ph; ++r) {
            f[static_cast<std::size_t>(r)] =
                grid[static_cast<std::size_t>(r) * static_cast<std::size_t>(pw) +
                     static_cast<std::size_t>(c)];
        }
        edt1d_sq(f.data(), ph, d.data(), v, z);
        for (int r = 0; r < ph; ++r) {
            grid[static_cast<std::size_t>(r) * static_cast<std::size_t>(pw) +
                 static_cast<std::size_t>(c)] = d[static_cast<std::size_t>(r)];
        }
    }

    // Pass 2: 逐行变换
    for (int r = 0; r < ph; ++r) {
        double* row_ptr = grid.data() + static_cast<std::size_t>(r) * static_cast<std::size_t>(pw);
        edt1d_sq(row_ptr, pw, d.data(), v, z);
        for (int c = 0; c < pw; ++c) {
            row_ptr[c] = d[static_cast<std::size_t>(c)];
        }
    }

    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            out[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(c)] =
                grid[static_cast<std::size_t>(r + off) * static_cast<std::size_t>(pw) +
                     static_cast<std::size_t>(c + off)];
        }
    }
    return out;
}

// 计算前景掩码每个格到外部背景（mask == 0 或越界）的精确平方欧氏距离。
std::vector<double> compute_foreground_edt2(const std::vector<std::uint8_t>& fg_mask,
                                            int w,
                                            int h) {
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> bg(total, 0u);
    for (std::size_t i = 0; i < total; ++i) {
        bg[i] = (fg_mask[i] == 0u) ? 1u : 0u;
    }
    return compute_edt2_to_sources(bg, w, h, /*pad_zero_border=*/true);
}

// 自地图四边外围 1 圈泛洪，提取与外海连通的深海集合 D_sea（内陆孔洞/池塘与干沙滩均不可达）。
std::vector<std::uint8_t> flood_external_deep_sea(const std::vector<std::uint8_t>& solid_mask,
                                                  int w,
                                                  int h) {
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> deep_sea(total, 0u);
    if (w <= 0 || h <= 0 || solid_mask.size() != total) return deep_sea;

    const int pw = w + 2;
    const int ph = h + 2;
    std::vector<std::uint8_t> pad(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 1u);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(c);
            pad[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                static_cast<std::size_t>(c + 1)] = (solid_mask[idx] != 0u) ? 0u : 1u;
        }
    }

    std::vector<int> stack;
    stack.reserve(total / 2u + 64u);
    pad[0] = 2u;
    stack.push_back(0);
    constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    while (!stack.empty()) {
        const int cur = stack.back();
        stack.pop_back();
        const int cr = cur / pw;
        const int cc = cur % pw;
        for (const auto& d : kD4) {
            const int nr = cr + d[0];
            const int nc = cc + d[1];
            if (nr < 0 || nc < 0 || nr >= ph || nc >= pw) continue;
            const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(pw) +
                                     static_cast<std::size_t>(nc);
            if (pad[nidx] != 1u) continue;
            pad[nidx] = 2u;
            stack.push_back(static_cast<int>(nidx));
        }
    }

    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(c);
            if (pad[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                    static_cast<std::size_t>(c + 1)] == 2u) {
                deep_sea[idx] = 1u;
            }
        }
    }
    return deep_sea;
}

// 基于 W_nav 与外海深海 D_sea 计算单侧内缩后的涉水安全域 S_safe（陆地/沙滩侧零内缩）。
std::vector<std::uint8_t> build_safe_wade_mask(const std::vector<std::uint8_t>& w_nav,
                                               const std::vector<std::uint8_t>& deep_sea_ext,
                                               int w,
                                               int h,
                                               float deep_sea_inset_cells) {
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    std::vector<std::uint8_t> safe(total, 0u);
    if (w <= 0 || h <= 0 || w_nav.size() != total || deep_sea_ext.size() != total) return safe;

    const float inset = std::max(0.0f, deep_sea_inset_cells);
    if (inset <= 1e-4f) {
        for (std::size_t i = 0; i < total; ++i) {
            safe[i] = (w_nav[i] != 0u && deep_sea_ext[i] == 0u) ? 1u : 0u;
        }
        return safe;
    }

    // 仅以真实 D_sea 格为 0-距离源（不把贴边陆地当深海），陆地/沙滩邻接侧保持零内缩。
    const std::vector<double> edt2_sea =
        compute_edt2_to_sources(deep_sea_ext, w, h, /*pad_zero_border=*/false);
    const double min_dist = static_cast<double>(inset) - 1e-4;
    const double min_dist2 = (min_dist > 0.0) ? (min_dist * min_dist) : 0.0;
    for (std::size_t i = 0; i < total; ++i) {
        if (w_nav[i] != 0u && deep_sea_ext[i] == 0u && edt2_sea[i] >= min_dist2) {
            safe[i] = 1u;
        }
    }
    return safe;
}

std::vector<std::vector<Point>> find_components4(const std::vector<std::uint8_t>& mask,
                                                 int w,
                                                 int h) {
    std::vector<std::vector<Point>> comps;
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (w <= 0 || h <= 0 || mask.size() != total) return comps;

    std::vector<std::uint8_t> visited(total, 0u);
    std::vector<int> stack;
    constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t sidx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                     static_cast<std::size_t>(c);
            if (mask[sidx] == 0u || visited[sidx] != 0u) continue;
            visited[sidx] = 1u;
            stack.clear();
            stack.push_back(static_cast<int>(sidx));
            std::vector<Point> comp;
            while (!stack.empty()) {
                const int cur = stack.back();
                stack.pop_back();
                const int cr = cur / w;
                const int cc = cur % w;
                comp.push_back(Point{cc, cr});
                for (const auto& d : kD4) {
                    const int nr = cr + d[0];
                    const int nc = cc + d[1];
                    if (nr < 0 || nc < 0 || nr >= h || nc >= w) continue;
                    const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(nc);
                    if (mask[nidx] == 0u || visited[nidx] != 0u) continue;
                    visited[nidx] = 1u;
                    stack.push_back(static_cast<int>(nidx));
                }
            }
            comps.push_back(std::move(comp));
        }
    }
    return comps;
}

// 仅在连通域包围盒 + 1 圈边界内求精确 r_max，避免对每个候选连通域重复跑全图 EDT。
float compute_component_rmax(const std::vector<Point>& comp) {
    if (comp.empty()) return 0.0f;
    int min_x = comp[0].x;
    int max_x = comp[0].x;
    int min_y = comp[0].y;
    int max_y = comp[0].y;
    for (const Point& p : comp) {
        min_x = std::min(min_x, p.x);
        max_x = std::max(max_x, p.x);
        min_y = std::min(min_y, p.y);
        max_y = std::max(max_y, p.y);
    }
    const int bw = max_x - min_x + 1;
    const int bh = max_y - min_y + 1;
    std::vector<std::uint8_t> local(static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh), 0u);
    for (const Point& p : comp) {
        local[static_cast<std::size_t>(p.y - min_y) * static_cast<std::size_t>(bw) +
              static_cast<std::size_t>(p.x - min_x)] = 1u;
    }
    const std::vector<double> edt2 = compute_foreground_edt2(local, bw, bh);
    double max_d2 = 0.0;
    for (const Point& p : comp) {
        const double d2 = edt2[static_cast<std::size_t>(p.y - min_y) * static_cast<std::size_t>(bw) +
                               static_cast<std::size_t>(p.x - min_x)];
        if (d2 > max_d2) max_d2 = d2;
    }
    return static_cast<float>(std::sqrt(std::max(0.0, max_d2)));
}

ShoalRegion make_shoal_region(std::vector<Point> cells,
                              const std::vector<std::uint8_t>& safe_wade_mask,
                              int w,
                              float r_max,
                              float nav_overlap,
                              bool from_fallback) {
    ShoalRegion reg{};
    reg.area_cells = static_cast<int>(cells.size());
    reg.max_radius = r_max;
    reg.nav_overlap = nav_overlap;
    reg.from_fallback_geometry = from_fallback;

    int min_x = std::numeric_limits<int>::max();
    int min_y = std::numeric_limits<int>::max();
    int max_x = std::numeric_limits<int>::min();
    int max_y = std::numeric_limits<int>::min();
    double sum_x = 0.0;
    double sum_y = 0.0;
    double safe_sum_x = 0.0;
    double safe_sum_y = 0.0;

    std::sort(cells.begin(), cells.end(), [](const Point& a, const Point& b) {
        return (a.y != b.y) ? (a.y < b.y) : (a.x < b.x);
    });
    for (const Point& p : cells) {
        min_x = std::min(min_x, p.x);
        min_y = std::min(min_y, p.y);
        max_x = std::max(max_x, p.x);
        max_y = std::max(max_y, p.y);
        sum_x += static_cast<double>(p.x) + 0.5;
        sum_y += static_cast<double>(p.y) + 0.5;
        const std::size_t idx = static_cast<std::size_t>(p.y) * static_cast<std::size_t>(w) +
                                static_cast<std::size_t>(p.x);
        if (idx < safe_wade_mask.size() && safe_wade_mask[idx] != 0u) {
            reg.safe_cells.push_back(p);
            safe_sum_x += static_cast<double>(p.x) + 0.5;
            safe_sum_y += static_cast<double>(p.y) + 0.5;
        }
    }
    reg.safe_area_cells = static_cast<int>(reg.safe_cells.size());
    if (!cells.empty()) {
        reg.bbox = Rect{min_x, min_y, max_x - min_x + 1, max_y - min_y + 1};
    }
    if (!reg.safe_cells.empty()) {
        const double inv = 1.0 / static_cast<double>(reg.safe_cells.size());
        reg.centroid = Vec2d{safe_sum_x * inv, safe_sum_y * inv};
    } else if (!cells.empty()) {
        const double inv = 1.0 / static_cast<double>(cells.size());
        reg.centroid = Vec2d{sum_x * inv, sum_y * inv};
    }
    reg.cells = std::move(cells);
    return reg;
}

void finalize_regions(ShoalExtractionResult& out) {
    std::sort(out.regions.begin(), out.regions.end(), [](const ShoalRegion& a, const ShoalRegion& b) {
        if (std::abs(a.centroid.y - b.centroid.y) > 1e-4) return a.centroid.y < b.centroid.y;
        if (std::abs(a.centroid.x - b.centroid.x) > 1e-4) return a.centroid.x < b.centroid.x;
        if (a.bbox.y != b.bbox.y) return a.bbox.y < b.bbox.y;
        return a.bbox.x < b.bbox.x;
    });
    const std::size_t total =
        static_cast<std::size_t>(out.width) * static_cast<std::size_t>(out.height);
    out.true_shoal_mask.assign(total, 0u);
    for (std::size_t i = 0; i < out.regions.size(); ++i) {
        out.regions[i].id = static_cast<int>(i + 1u);
        for (const Point& p : out.regions[i].cells) {
            const std::size_t idx =
                static_cast<std::size_t>(p.y) * static_cast<std::size_t>(out.width) +
                static_cast<std::size_t>(p.x);
            out.true_shoal_mask[idx] = 1u;
        }
    }
}

bool parse_map_key_from_navmesh_name(std::string_view navmesh_filename, bpp::MapKey& out_key) {
    constexpr std::string_view kHead = "navmesh_";
    constexpr std::string_view kTail = ".nav";
    if (navmesh_filename.size() <= kHead.size() + kTail.size()) return false;
    if (navmesh_filename.substr(0, kHead.size()) != kHead) return false;
    if (navmesh_filename.substr(navmesh_filename.size() - kTail.size()) != kTail) return false;
    const std::string_view mid =
        navmesh_filename.substr(kHead.size(), navmesh_filename.size() - kHead.size() - kTail.size());
    const std::size_t sep1 = mid.find('_');
    if (sep1 == std::string_view::npos || sep1 == 0) return false;
    const std::string_view rest = mid.substr(sep1 + 1u);
    const std::size_t sep2 = rest.find('_');
    const std::string_view scene_sv = mid.substr(0, sep1);
    const std::string_view map_sv = (sep2 == std::string_view::npos) ? rest : rest.substr(0, sep2);
    if (map_sv.empty()) return false;

    auto parse_pos_int = [](std::string_view sv, int& val) -> bool {
        if (sv.empty() || sv.size() > 10u) return false;
        std::int64_t acc = 0;
        for (char ch : sv) {
            if (ch < '0' || ch > '9') return false;
            acc = acc * 10 + (ch - '0');
            if (acc > std::numeric_limits<int>::max()) return false;
        }
        if (acc <= 0) return false;
        val = static_cast<int>(acc);
        return true;
    };
    int scene = 0;
    int map_id = 0;
    if (!parse_pos_int(scene_sv, scene) || !parse_pos_int(map_sv, map_id)) return false;
    out_key = bpp::MapKey{scene, map_id};
    return true;
}

bool read_text_file(const fs::path& p, std::string& out) {
    std::ifstream ifs(p, std::ios::binary);
    if (!ifs.is_open()) return false;
    std::ostringstream oss;
    oss << ifs.rdbuf();
    out = oss.str();
    return ifs.good() || ifs.eof();
}

} // namespace

ShoalExtractionResult extract_true_shoals(const bpp::NavGrid& nav,
                                          const bpp::LayerMasks& layers,
                                          const ShoalExtractConfig& cfg) {
    ShoalExtractionResult out{};
    if (nav.empty()) return out;

    const int w = nav.width;
    const int h = nav.height;
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out.width = w;
    out.height = h;
    out.true_shoal_mask.assign(total, 0u);

    const auto& sea_m = layers.get(bpp::Layer::SeaCatchingArea);
    const auto& fish_m = layers.get(bpp::Layer::Fishing);
    const auto& beach_m = layers.get(bpp::Layer::Beach);
    const auto& open_m = layers.get(bpp::Layer::OpenArea);
    const auto& rb_m = layers.get(bpp::Layer::RiverBank);
    const auto& farm_m = layers.get(bpp::Layer::Farmland);
    const auto& cliff_m = layers.get(bpp::Layer::Cliff);

    std::vector<std::uint8_t> w_nav(total, 0u);
    std::vector<std::uint8_t> solid_for_sea(total, 0u);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(c);
            const float cov = nav.coverage_at(c, r);
            const float hv = nav.height_at(c, r);
            const bool is_fish = fish_m.at(c, r);
            const bool nav_ok =
                (cov >= cfg.nav_cov_min) && std::isfinite(hv) && (hv >= cfg.shoal_nav_y_min) && !is_fish;
            w_nav[idx] = nav_ok ? 1u : 0u;

            const bool submerged_catching =
                sea_m.at(c, r) && std::isfinite(hv) && (hv < cfg.fallback_shallow_y_max);
            const bool dry_beach = beach_m.at(c, r) && !submerged_catching;
            const bool dry_land =
                dry_beach || open_m.at(c, r) || rb_m.at(c, r) || farm_m.at(c, r) || cliff_m.at(c, r);
            solid_for_sea[idx] = (nav_ok || dry_land) ? 1u : 0u;
        }
    }

    out.deep_sea_ext_mask = flood_external_deep_sea(solid_for_sea, w, h);
    out.safe_wade_mask = build_safe_wade_mask(w_nav, out.deep_sea_ext_mask, w, h, cfg.deep_sea_inset_cells);

    const bool has_sea_layer = layers.has(bpp::Layer::SeaCatchingArea) && !sea_m.empty() &&
                               sea_m.width == w && sea_m.height == h;
    if (has_sea_layer) {
        // 主路径：存在 SeaCatchingArea 层时严格走 4-连通 + 面积/内切半径/W_nav 覆盖率三重校验，
        // 绝不因未烘焙模板 14/14 小块全被拒而意外回退降级几何路径。
        out.used_fallback_geometry = false;
        auto comps = find_components4(sea_m.cells, w, h);
        for (auto& comp : comps) {
            const int area = static_cast<int>(comp.size());
            if (area < cfg.min_area_cells) continue;
            const float r_max = compute_component_rmax(comp);
            if (r_max < cfg.primary_min_rmax - 1e-5f) continue;
            int nav_hits = 0;
            for (const Point& p : comp) {
                const std::size_t idx =
                    static_cast<std::size_t>(p.y) * static_cast<std::size_t>(w) +
                    static_cast<std::size_t>(p.x);
                if (w_nav[idx] != 0u) ++nav_hits;
            }
            const float overlap = static_cast<float>(nav_hits) / static_cast<float>(area);
            if (overlap < cfg.primary_min_nav_overlap - 1e-5f) continue;
            out.regions.push_back(make_shoal_region(
                std::move(comp), out.safe_wade_mask, w, r_max, overlap, /*from_fallback=*/false));
        }
        finalize_regions(out);
        return out;
    }

    // 降级几何路径（缺 SeaCatchingArea 但有 Navmesh）：
    // 对 W_nav ∩ (y < -0.22m) 执行半径 R=3 圆盘形态学开运算剔除薄海浪边（r_max <= 2.83），
    // 再做 2 步 4-连通条件膨胀截交恢复浅滩边缘，最后以 |C_k|>=64 && r_max>=3.3 过滤。
    out.used_fallback_geometry = true;
    std::vector<std::uint8_t> raw_shallow(total, 0u);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(c);
            const float hv = nav.height_at(c, r);
            if (w_nav[idx] != 0u && std::isfinite(hv) && hv < cfg.fallback_shallow_y_max) {
                raw_shallow[idx] = 1u;
            }
        }
    }

    const double open_r = static_cast<double>(std::max(0.0f, cfg.fallback_open_radius));
    const double open_r2 = open_r * open_r;
    const std::vector<double> edt2_raw = compute_foreground_edt2(raw_shallow, w, h);
    std::vector<std::uint8_t> eroded(total, 0u);
    bool any_eroded = false;
    for (std::size_t i = 0; i < total; ++i) {
        if (raw_shallow[i] != 0u && edt2_raw[i] > open_r2 + 1e-5) {
            eroded[i] = 1u;
            any_eroded = true;
        }
    }
    if (!any_eroded) {
        return out;
    }

    const std::vector<double> edt2_to_eroded =
        compute_edt2_to_sources(eroded, w, h, /*pad_zero_border=*/false);
    std::vector<std::uint8_t> opened(total, 0u);
    for (std::size_t i = 0; i < total; ++i) {
        if (raw_shallow[i] != 0u && edt2_to_eroded[i] <= open_r2 + 1e-5) {
            opened[i] = 1u;
        }
    }

    // 4-连通条件膨胀截交（仅在同一 4-连通浅水内恢复边缘，绝不跨缝桥接孤立海浪边）。
    std::vector<std::uint8_t> cur = std::move(opened);
    std::vector<std::uint8_t> next(total, 0u);
    const int dilate_steps = std::max(0, cfg.fallback_cond_dilate_steps);
    constexpr int kD4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    for (int step = 0; step < dilate_steps; ++step) {
        next = cur;
        for (int r = 0; r < h; ++r) {
            for (int c = 0; c < w; ++c) {
                const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                        static_cast<std::size_t>(c);
                if (cur[idx] == 0u) continue;
                for (const auto& d : kD4) {
                    const int nr = r + d[0];
                    const int nc = c + d[1];
                    if (nr < 0 || nc < 0 || nr >= h || nc >= w) continue;
                    const std::size_t nidx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(w) +
                                             static_cast<std::size_t>(nc);
                    if (raw_shallow[nidx] != 0u) {
                        next[nidx] = 1u;
                    }
                }
            }
        }
        cur.swap(next);
    }

    auto comps = find_components4(cur, w, h);
    for (auto& comp : comps) {
        const int area = static_cast<int>(comp.size());
        if (area < cfg.min_area_cells) continue;
        const float r_max = compute_component_rmax(comp);
        if (r_max < cfg.fallback_min_rmax - 1e-5f) continue;
        out.regions.push_back(make_shoal_region(
            std::move(comp), out.safe_wade_mask, w, r_max, /*nav_overlap=*/1.0f, /*from_fallback=*/true));
    }
    finalize_regions(out);
    return out;
}

ShoalExtractionResult extract_true_shoals(const TerrainZonesData& zones,
                                          const ShoalExtractConfig& cfg) {
    ShoalExtractionResult out{};
    if (zones.empty()) return out;

    const int w = zones.width;
    const int h = zones.height;
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out.width = w;
    out.height = h;
    out.true_shoal_mask.assign(total, 0u);

    std::vector<std::uint8_t> w_nav(total, 0u);
    std::vector<std::uint8_t> solid_for_sea(total, 0u);
    std::vector<std::uint8_t> raw_shoal(total, 0u);

    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(c);
            const std::uint8_t b = zones.bits[idx];
            const bool is_fish = (b & TerrainZoneBits::Fishing) != 0u;
            const bool is_nav_bit = (b & TerrainZoneBits::NavWalkable) != 0u;
            const bool has_y = (zones.nav_y_mm[idx] != kNavYMissingMm);
            const float y_m = has_y ? (static_cast<float>(zones.nav_y_mm[idx]) * 0.001f) : 0.0f;
            const bool nav_ok = is_nav_bit && !is_fish && has_y && (y_m >= cfg.shoal_nav_y_min);
            w_nav[idx] = nav_ok ? 1u : 0u;

            const bool dry_land =
                (b & (TerrainZoneBits::Beach | TerrainZoneBits::Grass |
                      TerrainZoneBits::RiverBank | TerrainZoneBits::Cliff)) != 0u;
            // 显式记录的 DeepSeaExt 永不视作固陆；因热更提高 shoal_nav_y_min 退出的外海边浅滩也将自然并入 D_sea。
            const bool is_marked_deep = (b & TerrainZoneBits::DeepSeaExt) != 0u;
            solid_for_sea[idx] = (!is_marked_deep && (nav_ok || dry_land)) ? 1u : 0u;
            if ((b & TerrainZoneBits::TrueShoal) != 0u) {
                raw_shoal[idx] = 1u;
            }
        }
    }

    out.deep_sea_ext_mask = flood_external_deep_sea(solid_for_sea, w, h);
    out.safe_wade_mask = build_safe_wade_mask(w_nav, out.deep_sea_ext_mask, w, h, cfg.deep_sea_inset_cells);

    auto comps = find_components4(raw_shoal, w, h);
    for (auto& comp : comps) {
        const int area = static_cast<int>(comp.size());
        if (area < cfg.min_area_cells) continue;
        const float r_max = compute_component_rmax(comp);
        int nav_hits = 0;
        for (const Point& p : comp) {
            const std::size_t idx =
                static_cast<std::size_t>(p.y) * static_cast<std::size_t>(w) +
                static_cast<std::size_t>(p.x);
            if (w_nav[idx] != 0u) ++nav_hits;
        }
        const float overlap = static_cast<float>(nav_hits) / static_cast<float>(area);
        ShoalRegion reg = make_shoal_region(
            std::move(comp), out.safe_wade_mask, w, r_max, overlap, /*from_fallback=*/false);
        if (reg.safe_cells.empty()) continue;
        out.regions.push_back(std::move(reg));
    }
    finalize_regions(out);
    return out;
}

TerrainZonesData build_terrain_zones_from_fusion(const bpp::CacheFusion& fusion,
                                                 const ShoalExtractConfig& cfg) {
    TerrainZonesData out{};
    if (fusion.nav.empty() || fusion.grid.width <= 0 || fusion.grid.height <= 0 ||
        fusion.nav.width != fusion.grid.width || fusion.nav.height != fusion.grid.height) {
        return out;
    }

    const int w = fusion.nav.width;
    const int h = fusion.nav.height;
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    out.width = w;
    out.height = h;
    out.grid_gx_min = fusion.grid.gx_min;
    out.grid_gz_min = fusion.grid.gz_min;
    out.bits.assign(total, TerrainZoneBits::None);
    out.nav_y_mm.assign(total, kNavYMissingMm);

    const ShoalExtractionResult shoals = extract_true_shoals(fusion.nav, fusion.layers, cfg);

    const auto& sea_m = fusion.layers.get(bpp::Layer::SeaCatchingArea);
    const auto& beach_m = fusion.layers.get(bpp::Layer::Beach);
    const auto& open_m = fusion.layers.get(bpp::Layer::OpenArea);
    const auto& rb_m = fusion.layers.get(bpp::Layer::RiverBank);
    const auto& farm_m = fusion.layers.get(bpp::Layer::Farmland);
    const auto& fish_m = fusion.layers.get(bpp::Layer::Fishing);
    const auto& cliff_m = fusion.layers.get(bpp::Layer::Cliff);
    const bool has_model = (!fusion.model.empty() && fusion.model.cols == w && fusion.model.rows == h);

    // NavWalkable 保留全量 Navmesh 可达覆盖（仅以物理下限 -2.0m 过滤），使运行期热更 shoal_nav_y_min
    // 可向上（变浅）或向下（变深）双向动态裁剪，无需重扫地图缓存。
    constexpr float kRawWalkableHvMin = -2.0f;
    std::vector<std::uint8_t> raw_nav_walk(total, 0u);
    std::vector<std::uint8_t> solid_raw(total, 0u);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(c);
            const float cov = fusion.nav.coverage_at(c, r);
            const float hv = fusion.nav.height_at(c, r);
            const bool is_fish = fish_m.at(c, r);
            const bool nav_ok =
                (cov >= cfg.nav_cov_min) && std::isfinite(hv) && (hv >= kRawWalkableHvMin) && !is_fish;
            raw_nav_walk[idx] = nav_ok ? 1u : 0u;
            const bool submerged_catching =
                sea_m.at(c, r) && std::isfinite(hv) && (hv < cfg.fallback_shallow_y_max);
            const bool dry_beach = beach_m.at(c, r) && !submerged_catching;
            const bool dry_land =
                dry_beach || open_m.at(c, r) || rb_m.at(c, r) || farm_m.at(c, r) || cliff_m.at(c, r);
            solid_raw[idx] = (nav_ok || dry_land) ? 1u : 0u;
        }
    }
    const std::vector<std::uint8_t> deep_sea_raw = flood_external_deep_sea(solid_raw, w, h);

    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                    static_cast<std::size_t>(c);
            const float cov = fusion.nav.coverage_at(c, r);
            const float hv = fusion.nav.height_at(c, r);
            if (std::isfinite(hv) && cov > 0.0f) {
                const long rounded = std::lround(static_cast<double>(hv) * 1000.0);
                const long clamped = std::clamp<long>(rounded, -32767L, 32767L);
                out.nav_y_mm[idx] = static_cast<std::int16_t>(clamped);
            }

            std::uint8_t b = TerrainZoneBits::None;
            const bool is_shoal = (idx < shoals.true_shoal_mask.size() && shoals.true_shoal_mask[idx] != 0u);
            const bool submerged_catching =
                sea_m.at(c, r) && std::isfinite(hv) && (hv < cfg.fallback_shallow_y_max);
            const bool is_beach = beach_m.at(c, r) && !submerged_catching;
            const bool is_rb = rb_m.at(c, r);
            const bool is_fish = fish_m.at(c, r);
            const bool is_cliff = cliff_m.at(c, r) || (has_model && fusion.model.cliff_at(c, r) != 0);
            const bool is_deep = (deep_sea_raw[idx] != 0u);
            const bool is_nav = (raw_nav_walk[idx] != 0u);

            if (is_shoal) b |= TerrainZoneBits::TrueShoal;
            if (is_beach) b |= TerrainZoneBits::Beach;
            if (is_rb) b |= TerrainZoneBits::RiverBank;
            if (is_fish) b |= TerrainZoneBits::Fishing;
            if (is_cliff) b |= TerrainZoneBits::Cliff;
            if (is_deep) b |= TerrainZoneBits::DeepSeaExt;
            if (is_nav) b |= TerrainZoneBits::NavWalkable;

            const bool model_inland =
                has_model &&
                (fusion.model.at(c, r) == static_cast<int>(bpp::TerrainClass::Grass) ||
                 fusion.model.at(c, r) == static_cast<int>(bpp::TerrainClass::Plaza));
            const bool is_grass =
                !is_beach && !is_cliff && !is_rb && !is_fish && !is_deep && !is_shoal &&
                (open_m.at(c, r) || farm_m.at(c, r) || model_inland);
            if (is_grass) b |= TerrainZoneBits::Grass;

            out.bits[idx] = b;
        }
    }

    return out;
}

Result<TerrainZonesData> try_rebuild_terrain_zones_from_snapshot(
    const fs::path& island_dir,
    const fs::path& bpp_snapshot_root,
    const IslandMeta& meta,
    int expected_width,
    int expected_height,
    const ShoalExtractConfig& cfg) {
    if (expected_width <= 0 || expected_height <= 0) {
        return Result<TerrainZonesData>::failure("try_rebuild_terrain_zones_from_snapshot: 期望栅格尺寸非法");
    }
    if (bpp_snapshot_root.empty()) {
        return Result<TerrainZonesData>::failure("try_rebuild_terrain_zones_from_snapshot: 快照根目录为空");
    }

    std::string navmesh_name = meta.bpp_navmesh;
    std::string uid = meta.bpp_uid;
    bool has_explicit_grid = false;
    bpp::WorldGrid explicit_grid{};

    const fs::path sidecar_path = island_dir / "bpp_terrain.json";
    std::error_code ec;
    if (!island_dir.empty() && fs::is_regular_file(sidecar_path, ec) && !ec) {
        std::string raw;
        if (!read_text_file(sidecar_path, raw)) {
            return Result<TerrainZonesData>::failure("读取 bpp_terrain.json 失败");
        }
        auto parsed = parse_json(raw);
        if (!parsed.ok() || !parsed.value.is_object()) {
            return Result<TerrainZonesData>::failure("解析 bpp_terrain.json 失败");
        }
        const JsonValue& root = parsed.value;
        auto read_int = [&](std::string_view key, int fallback) -> int {
            const JsonValue* v = root.find(key);
            return (v != nullptr) ? v->as_int(fallback) : fallback;
        };
        auto read_double = [&](std::string_view key, double fallback) -> double {
            const JsonValue* v = root.find(key);
            return (v != nullptr) ? v->as_double(fallback) : fallback;
        };
        auto read_str = [&](std::string_view key) -> std::string {
            const JsonValue* v = root.find(key);
            return (v != nullptr) ? v->as_string_or("") : std::string{};
        };

        const int json_cols = read_int("cols", 0);
        const int json_rows = read_int("rows", 0);
        if ((json_cols > 0 && json_cols != expected_width) ||
            (json_rows > 0 && json_rows != expected_height)) {
            return Result<TerrainZonesData>::failure(
                "bpp_terrain.json 栅格尺寸与 grid.bin 不一致，拒绝热回退");
        }
        const std::string json_navmesh = read_str("navmesh");
        const std::string json_uid = read_str("uid");
        if (!navmesh_name.empty() && !json_navmesh.empty() && navmesh_name != json_navmesh) {
            return Result<TerrainZonesData>::failure(
                "bpp_terrain.json navmesh 与 pano_meta.json 岛屿不匹配，拒绝热回退");
        }
        if (!uid.empty() && !json_uid.empty() && uid != json_uid) {
            return Result<TerrainZonesData>::failure(
                "bpp_terrain.json uid 与 pano_meta.json 账号不匹配，拒绝热回退");
        }
        if (navmesh_name.empty()) navmesh_name = json_navmesh;
        if (uid.empty()) uid = json_uid;

        if (json_cols == expected_width && json_rows == expected_height &&
            root.contains("grid_gx_min") && root.contains("grid_gz_min")) {
            explicit_grid.width = json_cols;
            explicit_grid.height = json_rows;
            explicit_grid.gx_min = read_int("grid_gx_min", bpp::kWorldGridGxMin);
            explicit_grid.gz_min = read_int("grid_gz_min", bpp::kWorldGridGzMin);
            explicit_grid.meters_per_cell =
                read_double("meters_per_cell", bpp::kWorldGridMetersPerCell);
            explicit_grid.origin_gx = read_double("origin_gx", bpp::kWorldGridOriginGx);
            explicit_grid.origin_gz = read_double("origin_gz", bpp::kWorldGridOriginGz);
            if (explicit_grid.meters_per_cell <= 1e-6) {
                return Result<TerrainZonesData>::failure("bpp_terrain.json meters_per_cell 非法");
            }
            has_explicit_grid = true;
        }
    }

    if (navmesh_name.empty()) {
        return Result<TerrainZonesData>::failure("缺少 bpp_navmesh 元数据，无法热回退构建 terrain_zones");
    }
    bpp::MapKey key{};
    if (!parse_map_key_from_navmesh_name(navmesh_name, key)) {
        return Result<TerrainZonesData>::failure("无法从 bpp_navmesh 解析地图键: " + navmesh_name);
    }

    auto snap_res = bpp::load_synced_snapshot(bpp_snapshot_root, key, uid);
    if (!snap_res.ok()) {
        return Result<TerrainZonesData>::failure("加载 bpp_snapshot 失败: " + snap_res.error);
    }
    const bpp::CacheSnapshot& snap = snap_res.value;
    if (snap.navmesh_path.filename().string() != navmesh_name) {
        return Result<TerrainZonesData>::failure(
            "快照 navmesh 文件名与岛屿元数据不一致，拒绝跨岛热回退");
    }
    if (!uid.empty() && !snap.uid.empty() && snap.uid != uid) {
        return Result<TerrainZonesData>::failure("快照 UID 与岛屿元数据不一致，拒绝跨账号热回退");
    }

    // 始终由规范扩图管线推导权威 WorldGrid，再与 bpp_terrain.json 的尺寸及原点偏移逐项比对，
    // 防止陈旧/篡改侧车或错配快照导致静默平移错位。
    auto fusion_res = bpp::build_fusion_from_snapshot(snap, key, bpp::WorldGrid{});
    if (!fusion_res.ok()) {
        return Result<TerrainZonesData>::failure("重建 CacheFusion 失败: " + fusion_res.error);
    }
    const bpp::CacheFusion& fusion = fusion_res.value;
    if (fusion.grid.width != expected_width || fusion.grid.height != expected_height) {
        return Result<TerrainZonesData>::failure(
            "重建 WorldGrid 尺寸与缓存栅格不匹配，拒绝半格/扩图错位");
    }
    if (has_explicit_grid &&
        (fusion.grid.gx_min != explicit_grid.gx_min || fusion.grid.gz_min != explicit_grid.gz_min)) {
        return Result<TerrainZonesData>::failure(
            "重建 WorldGrid 原点偏移与 bpp_terrain.json 不一致，拒绝错位");
    }
    if (bpp::is_unbaked_template_fusion(fusion)) {
        return Result<TerrainZonesData>::failure("快照属于未烘焙模板缓存，拒绝热回退");
    }

    TerrainZonesData zones = build_terrain_zones_from_fusion(fusion, cfg);
    if (zones.empty() || zones.width != expected_width || zones.height != expected_height) {
        return Result<TerrainZonesData>::failure("热回退生成 TerrainZonesData 为空或尺寸异常");
    }
    return Result<TerrainZonesData>::success(std::move(zones));
}

} // namespace petit::nav
