// BPP 地形栅格化与网格融合：BTID 7 层掩膜加载、NVDB 多边形超采样栅格化、
// 高程阶跃分层与孔洞插值、TerrainModel 合成及 16x16 区块边界自适应扩展。
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace petit::nav::bpp {

namespace {

using namespace detail;

Mask compute_ground(const NavGrid& nav, const LayerMasks& layers) {
    const int w = nav.width;
    const int h = nav.height;
    const auto& catching = layers.get(Layer::SeaCatchingArea);
    const auto& raw_beach = layers.get(Layer::Beach);
    const auto& open_area = layers.get(Layer::OpenArea);
    const auto& river_bank = layers.get(Layer::RiverBank);
    const auto& cliff = layers.get(Layer::Cliff);
    const auto& farmland = layers.get(Layer::Farmland);
    const auto& fishing = layers.get(Layer::Fishing);

    Mask beach(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask coast(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask land_evidence(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask land(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const float hv = nav.height_at(c, r);
            const bool submerged_catching =
                mask_at(catching.cells, w, h, c, r) && !std::isnan(hv) && hv < -0.22f;
            const bool b = mask_at(raw_beach.cells, w, h, c, r) && !submerged_catching;
            const bool co = b || mask_at(catching.cells, w, h, c, r);
            mask_set(beach, w, c, r, b);
            mask_set(coast, w, c, r, co);
            const bool above_shore = nav.coverage_at(c, r) >= 0.35f && !std::isnan(hv) &&
                                     hv >= -0.05f;
            const bool dry_rb = mask_at(river_bank.cells, w, h, c, r) &&
                                (std::isnan(hv) || hv >= 0.25f);
            const bool ev = (mask_at(open_area.cells, w, h, c, r) ||
                             dry_rb ||
                             mask_at(cliff.cells, w, h, c, r) ||
                             mask_at(farmland.cells, w, h, c, r) ||
                             mask_at(fishing.cells, w, h, c, r)) &&
                            !co;
            mask_set(land_evidence, w, c, r, ev);
            mask_set(land, w, c, r, (above_shore || ev) && !co);
        }
    }
    const Mask closed = close_cross(land, w, h);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (mask_at(closed, w, h, c, r) && !mask_at(coast, w, h, c, r)) {
                mask_set(land, w, c, r, true);
            }
        }
    }
    auto [labels, label_count] = connected_components4(land, w, h);
    std::vector<std::uint8_t> valid_label(static_cast<std::size_t>(label_count) + 1u, 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (!mask_at(land_evidence, w, h, c, r)) continue;
            const int lbl = labels[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(c)];
            if (lbl > 0) valid_label[static_cast<std::size_t>(lbl)] = 1;
        }
    }
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const int lbl = labels[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(c)];
            const bool keep = lbl > 0 && valid_label[static_cast<std::size_t>(lbl)] != 0;
            mask_set(land, w, c, r, mask_at(land, w, h, c, r) && keep);
        }
    }
    const int pw = w + 2;
    const int ph = h + 2;
    Mask padded(static_cast<std::size_t>(pw) * static_cast<std::size_t>(ph), 1);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            padded[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                   static_cast<std::size_t>(c + 1)] = mask_at(land, w, h, c, r) ? 0u : 1u;
        }
    }
    std::vector<int> stack;
    if (padded[0] != 0) {
        padded[0] = 0;
        stack.push_back(0);
        while (!stack.empty()) {
            const int cur = stack.back();
            stack.pop_back();
            const int r = cur / pw;
            const int c = cur % pw;
            constexpr int kDirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
            for (const auto& d : kDirs) {
                const int nr = r + d[0];
                const int nc = c + d[1];
                if (nr < 0 || nc < 0 || nr >= ph || nc >= pw) continue;
                const auto idx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(pw) +
                                 static_cast<std::size_t>(nc);
                if (padded[idx] == 0) continue;
                padded[idx] = 0;
                stack.push_back(static_cast<int>(idx));
            }
        }
    }
    Mask ground(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const bool filled_land =
                padded[static_cast<std::size_t>(r + 1) * static_cast<std::size_t>(pw) +
                       static_cast<std::size_t>(c + 1)] != 0;
            if (filled_land && !mask_at(coast, w, h, c, r)) {
                mask_set(land, w, c, r, true);
            }
            const std::uint8_t zone = mask_at(beach, w, h, c, r)
                                          ? 1u
                                          : (mask_at(land, w, h, c, r) ? 2u : 0u);
            ground[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                   static_cast<std::size_t>(c)] = zone;
        }
    }
    return ground;
}

void fill_height_gaps(std::vector<int>& level,
                      const Mask& known,
                      const Mask& ground,
                      const Mask& fishing,
                      int w,
                      int h,
                      double max_distance) {
    struct QItem {
        int r = 0;
        int c = 0;
        int dist = 0;
        int tier = 0;
    };
    std::deque<QItem> queue;
    Mask visited = known;
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            if (!mask_at(known, w, h, c, r)) continue;
            queue.push_back({r, c, 0,
                             level[static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                                   static_cast<std::size_t>(c)]});
        }
    }
    const int max_steps = static_cast<int>(std::floor(max_distance));
    constexpr int kDirs[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
    while (!queue.empty()) {
        const QItem item = queue.front();
        queue.pop_front();
        if (item.dist >= max_steps) continue;
        for (const auto& d : kDirs) {
            const int nr = item.r + d[0];
            const int nc = item.c + d[1];
            if (nr < 0 || nc < 0 || nr >= h || nc >= w) continue;
            const auto idx = static_cast<std::size_t>(nr) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(nc);
            if (visited[idx] != 0 || ground[idx] != 2u || fishing[idx] != 0) continue;
            visited[idx] = 1;
            level[idx] = item.tier;
            queue.push_back({nr, nc, item.dist + 1, item.tier});
        }
    }
}

int floor_align_chunk16(int v) {
    return (v >= 0) ? ((v / 16) * 16) : (-(((-v + 15) / 16) * 16));
}

int ceil_align_chunk16(int v) {
    return (v >= 0) ? (((v + 15) / 16) * 16) : (-((-v / 16) * 16));
}

} // namespace

namespace detail {

// 若地图缓存（BTID 层或 Navmesh 多边形顶点）超出默认 208x144 WorldGrid，按 16 格完整区块倍数自动向外无损扩展，
// 确保完整地图缓存上下左右零截断，且每条 16x16 区块边界仍严格落在整块网格线上；常规 2_10000031 / 2_10000041 保持 208x144 不变。
WorldGrid expand_world_grid_to_fit_cache(const CacheSnapshot& snapshot,
                                         const MapKey& key,
                                         const std::vector<NavPolygon>& polygons,
                                         const WorldGrid& base_grid) {
    int gx0 = base_grid.gx_min;
    int gx1 = base_grid.gx_min + base_grid.width;
    int gz0 = base_grid.gz_min;
    int gz1 = base_grid.gz_min + base_grid.height;

    for (std::size_t i = 0; i < kRequiredLayers.size(); ++i) {
        const auto it = snapshot.layer_paths.find(std::string(kRequiredLayers[i]));
        if (it == snapshot.layer_paths.end()) continue;
        auto bytes = read_file_bytes(it->second);
        if (!bytes.ok()) continue;
        auto cells = parse_btid(std::span<const std::uint8_t>(bytes.value.data(), bytes.value.size()), &key);
        if (!cells.ok()) continue;
        for (const auto& cell : cells.value) {
            gx0 = std::min(gx0, static_cast<int>(cell.gx));
            gx1 = std::max(gx1, static_cast<int>(cell.gx) + 1);
            gz0 = std::min(gz0, static_cast<int>(cell.gz));
            gz1 = std::max(gz1, static_cast<int>(cell.gz) + 1);
        }
    }
    if (base_grid.meters_per_cell > 1e-6) {
        for (const auto& poly : polygons) {
            for (const auto& v : poly.vertices) {
                const double gx_f = static_cast<double>(v[0]) / base_grid.meters_per_cell + base_grid.origin_gx;
                const double gz_f = static_cast<double>(v[2]) / base_grid.meters_per_cell + base_grid.origin_gz;
                if (!std::isfinite(gx_f) || !std::isfinite(gz_f)) continue;
                gx0 = std::min(gx0, static_cast<int>(std::floor(gx_f)));
                gx1 = std::max(gx1, static_cast<int>(std::ceil(gx_f)) + 1);
                gz0 = std::min(gz0, static_cast<int>(std::floor(gz_f)));
                gz1 = std::max(gz1, static_cast<int>(std::ceil(gz_f)) + 1);
            }
        }
    }

    gx0 = floor_align_chunk16(gx0);
    gx1 = ceil_align_chunk16(gx1);
    gz0 = floor_align_chunk16(gz0);
    gz1 = ceil_align_chunk16(gz1);

    // 安全护栏：防止损坏缓存产生超大内存分配（上限 64x64 区块 = 1024x1024 格）。
    if (gx1 - gx0 > 1024 || gz1 - gz0 > 1024 || gx1 <= gx0 || gz1 <= gz0) {
        return base_grid;
    }
    WorldGrid expanded = base_grid;
    expanded.gx_min = gx0;
    expanded.gz_min = gz0;
    expanded.width = gx1 - gx0;
    expanded.height = gz1 - gz0;
    return expanded;
}

} // namespace detail

// --------------------------- masks / rasterize / fuse ---------------------------

Result<LayerMasks> load_btid_masks(const CacheSnapshot& snapshot,
                                   const MapKey& key,
                                   const WorldGrid& grid) {
    if (grid.width <= 0 || grid.height <= 0) {
        return Result<LayerMasks>::failure("WorldGrid 尺寸非法");
    }
    LayerMasks out{};
    for (std::size_t i = 0; i < kRequiredLayers.size(); ++i) {
        auto& mask = out.masks[i];
        mask = LayerMask::filled(grid.width, grid.height, false);
        const auto it = snapshot.layer_paths.find(std::string(kRequiredLayers[i]));
        if (it == snapshot.layer_paths.end()) {
            out.present[i] = false;
            continue;
        }
        out.present[i] = true;
        auto bytes = read_file_bytes(it->second);
        if (!bytes.ok()) return Result<LayerMasks>::failure(bytes.error);
        auto cells = parse_btid(std::span<const std::uint8_t>(bytes.value.data(),
                                                              bytes.value.size()),
                                &key);
        if (!cells.ok()) {
            return Result<LayerMasks>::failure(it->second.filename().string() + ": " +
                                               cells.error);
        }
        for (const auto& cell : cells.value) {
            const auto pos = grid.grid_position(static_cast<double>(cell.gx),
                                                static_cast<double>(cell.gz));
            const int ix = round_csharp(pos.first);
            const int iy = round_csharp(pos.second);
            mask.set(ix, iy, true);
        }
    }
    return Result<LayerMasks>::success(std::move(out));
}

Result<NavGrid> rasterize_navmesh(const std::vector<NavPolygon>& polygons,
                                  const WorldGrid& grid,
                                  int samples) {
    if (grid.width <= 0 || grid.height <= 0 || samples <= 0 || samples > 64) {
        return Result<NavGrid>::failure("栅格化参数非法");
    }
    const int sh = grid.height * samples;
    const int sw = grid.width * samples;
    std::vector<float> height_buf(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh),
                                  std::numeric_limits<float>::quiet_NaN());
    std::vector<std::uint16_t> flag_buf(static_cast<std::size_t>(sw) * static_cast<std::size_t>(sh),
                                        0);
    NavGrid out{};
    out.width = grid.width;
    out.height = grid.height;
    const auto total_cells = static_cast<std::size_t>(grid.width) *
                             static_cast<std::size_t>(grid.height);
    out.heights.assign(total_cells, std::numeric_limits<float>::quiet_NaN());
    out.flags.assign(total_cells, 0);
    out.coverage.assign(total_cells, 0.0f);
    if (polygons.empty()) return Result<NavGrid>::success(std::move(out));

    std::vector<std::size_t> order(polygons.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::vector<double> avg_y(polygons.size(), 0.0);
    for (std::size_t i = 0; i < polygons.size(); ++i) {
        double sum = 0.0;
        for (const auto& v : polygons[i].vertices) sum += static_cast<double>(v[1]);
        avg_y[i] = polygons[i].vertices.empty()
                       ? 0.0
                       : sum / static_cast<double>(polygons[i].vertices.size());
    }
    std::stable_sort(order.begin(), order.end(),
                     [&](std::size_t a, std::size_t b) { return avg_y[a] < avg_y[b]; });

    std::vector<double> xs;
    std::vector<double> ys;
    std::vector<std::pair<double, double>> xy;

    for (const std::size_t poly_idx : order) {
        const auto& poly = polygons[poly_idx];
        const int n = static_cast<int>(poly.vertices.size());
        if (n < 3) continue;
        xy.resize(static_cast<std::size_t>(n));
        xs.resize(static_cast<std::size_t>(n));
        ys.resize(static_cast<std::size_t>(n));
        int min_px = std::numeric_limits<int>::max();
        int min_py = std::numeric_limits<int>::max();
        int max_px = std::numeric_limits<int>::min();
        int max_py = std::numeric_limits<int>::min();
        float min_y = std::numeric_limits<float>::infinity();
        float max_y = -std::numeric_limits<float>::infinity();
        double sum_y = 0.0;
        for (int i = 0; i < n; ++i) {
            const auto& v = poly.vertices[static_cast<std::size_t>(i)];
            const auto wp = grid.world_position(static_cast<double>(v[0]),
                                                static_cast<double>(v[2]));
            xy[static_cast<std::size_t>(i)] = wp;
            const int px = round_csharp((wp.first + 0.5) * static_cast<double>(samples) - 0.5);
            const int py = round_csharp((wp.second + 0.5) * static_cast<double>(samples) - 0.5);
            xs[static_cast<std::size_t>(i)] = static_cast<double>(px);
            ys[static_cast<std::size_t>(i)] = static_cast<double>(py);
            min_px = std::min(min_px, px);
            min_py = std::min(min_py, py);
            max_px = std::max(max_px, px);
            max_py = std::max(max_py, py);
            min_y = std::min(min_y, v[1]);
            max_y = std::max(max_y, v[1]);
            sum_y += static_cast<double>(v[1]);
        }
        const int left = std::max(min_px, 0);
        const int top = std::max(min_py, 0);
        const int right = std::min(max_px + 1, sw);
        const int bottom = std::min(max_py + 1, sh);
        if (right <= left || bottom <= top) continue;

        double pa = 0.0, pb = 0.0, pc = 0.0;
        const bool plane_ok = solve_plane_least_squares(xy, poly.vertices, pa, pb, pc);
        const float avg = static_cast<float>(sum_y / static_cast<double>(n));

        const int mw = right - left;
        const int mh = bottom - top;
        std::vector<std::pair<int, int>> local_pts(static_cast<std::size_t>(n));
        for (int i = 0; i < n; ++i) {
            local_pts[static_cast<std::size_t>(i)] = {
                round_csharp(xs[static_cast<std::size_t>(i)]) - left,
                round_csharp(ys[static_cast<std::size_t>(i)]) - top,
            };
        }
        std::vector<std::uint8_t> poly_mask(
            static_cast<std::size_t>(mw) * static_cast<std::size_t>(mh), 0);
        fill_polygon_cv2(poly_mask, mw, mh, local_pts);
        for (int yy = 0; yy < mh; ++yy) {
            const int py = top + yy;
            for (int xx = 0; xx < mw; ++xx) {
                if (poly_mask[static_cast<std::size_t>(yy) * static_cast<std::size_t>(mw) +
                              static_cast<std::size_t>(xx)] == 0) {
                    continue;
                }
                const int px = left + xx;
                double val = 0.0;
                if (plane_ok) {
                    const double gx = (static_cast<double>(px) + 0.5) /
                                          static_cast<double>(samples) - 0.5;
                    const double gy = (static_cast<double>(py) + 0.5) /
                                          static_cast<double>(samples) - 0.5;
                    val = std::clamp(gx * pa + gy * pb + pc,
                                     static_cast<double>(min_y),
                                     static_cast<double>(max_y));
                } else {
                    val = static_cast<double>(avg);
                }
                const float fval = static_cast<float>(val);
                const auto idx = static_cast<std::size_t>(py) * static_cast<std::size_t>(sw) +
                                 static_cast<std::size_t>(px);
                const float cur = height_buf[idx];
                if (std::isnan(cur) || cur <= fval + 0.0001f) {
                    height_buf[idx] = fval;
                    flag_buf[idx] = poly.flags;
                }
            }
        }
    }

    const int total_samples = samples * samples;
    std::vector<float> cell_heights(static_cast<std::size_t>(total_samples), 0.0f);
    std::vector<std::pair<std::uint16_t, int>> flag_counts;
    flag_counts.reserve(static_cast<std::size_t>(total_samples));
    for (int r = 0; r < grid.height; ++r) {
        for (int c = 0; c < grid.width; ++c) {
            int valid = 0;
            flag_counts.clear();
            for (int dy = 0; dy < samples; ++dy) {
                const int py = r * samples + dy;
                for (int dx = 0; dx < samples; ++dx) {
                    const int px = c * samples + dx;
                    const auto idx = static_cast<std::size_t>(py) *
                                         static_cast<std::size_t>(sw) +
                                     static_cast<std::size_t>(px);
                    const float hv = height_buf[idx];
                    if (std::isnan(hv)) continue;
                    cell_heights[static_cast<std::size_t>(valid++)] = hv;
                    const std::uint16_t f = flag_buf[idx];
                    bool found = false;
                    for (auto& kv : flag_counts) {
                        if (kv.first == f) {
                            ++kv.second;
                            found = true;
                            break;
                        }
                    }
                    if (!found) flag_counts.emplace_back(f, 1);
                }
            }
            const auto cell_idx = static_cast<std::size_t>(r) *
                                      static_cast<std::size_t>(grid.width) +
                                  static_cast<std::size_t>(c);
            if (valid == 0) continue;
            std::sort(cell_heights.begin(), cell_heights.begin() + valid);
            const int mid = valid / 2;
            out.heights[cell_idx] =
                ((valid & 1) != 0)
                    ? cell_heights[static_cast<std::size_t>(mid)]
                    : 0.5f * (cell_heights[static_cast<std::size_t>(mid - 1)] +
                              cell_heights[static_cast<std::size_t>(mid)]);
            out.coverage[cell_idx] =
                static_cast<float>(valid) / static_cast<float>(total_samples);
            std::uint16_t best_flag = 0;
            int best_count = -1;
            for (const auto& kv : flag_counts) {
                if (kv.second > best_count) {
                    best_count = kv.second;
                    best_flag = kv.first;
                }
            }
            out.flags[cell_idx] = best_flag;
        }
    }
    return Result<NavGrid>::success(std::move(out));
}

Result<TerrainModel> fuse_to_terrain_model(const NavGrid& nav,
                                           const LayerMasks& layers,
                                           int cell_px) {
    if (nav.empty()) return Result<TerrainModel>::failure("NavGrid 为空");
    const int w = nav.width;
    const int h = nav.height;
    for (std::size_t i = 0; i < kRequiredLayers.size(); ++i) {
        if (layers.has(static_cast<Layer>(i)) && !layers.masks[i].empty() &&
            (layers.masks[i].width != w || layers.masks[i].height != h)) {
            return Result<TerrainModel>::failure("BTID 层掩码尺寸与 NavGrid 不一致");
        }
    }
    const Mask ground = compute_ground(nav, layers);
    const auto& fishing = layers.get(Layer::Fishing);
    const auto& cliff = layers.get(Layer::Cliff);
    const auto& farmland = layers.get(Layer::Farmland);
    const auto& catching = layers.get(Layer::SeaCatchingArea);

    std::vector<int> level(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    Mask known(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(c);
            if (ground[idx] != 2u) continue;
            const float hv = nav.height_at(c, r);
            const bool is_known = !std::isnan(hv) && hv >= -0.05f &&
                                  nav.coverage_at(c, r) >= 0.35f &&
                                  !mask_at(fishing.cells, w, h, c, r);
            if (!is_known) continue;
            known[idx] = 1;
            level[idx] = hv >= 1.50f ? 4 : hv >= 1.00f ? 3 : hv >= 0.30f ? 2 : 1;
        }
    }
    fill_height_gaps(level, known, ground, fishing.cells, w, h, 4.0);

    TerrainModel model{};
    model.cell_px = cell_px;
    model.cols = w;
    model.rows = h;
    model.terrain.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h), 0);
    model.elevation.assign(model.terrain.size(), 0);
    model.cliff_mask.assign(model.terrain.size(), 0);
    model.walkable.assign(model.terrain.size(), 0);
    for (int r = 0; r < h; ++r) {
        for (int c = 0; c < w; ++c) {
            const auto idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(w) +
                             static_cast<std::size_t>(c);
            const std::uint8_t zone = ground[idx];
            int cls = 0;
            int elev = 0;
            int cliff_mask = 0;
            int walk = 0;
            if (zone == 0u) {
                cls = mask_at(catching.cells, w, h, c, r) ? 1 : 0;
            } else if (zone == 1u) {
                cls = 2;
                walk = 1;
                ++model.beach_cells;
            } else {
                ++model.grass_cells;
                const int lv = level[idx];
                // 保留真实 NVDB 全部 4 档陆地高程（1=0.01m, 2=0.61m, 3=1.21m, 4=1.81m 山顶），
                // 避免把 1.81m 山顶压平进 3 层而丢失 3<->4 崖阶边界；elevation_counts 仍按 0..3+ 兼容汇总。
                const int e = std::clamp(lv > 0 ? lv : 1, 1, 4);
                if (mask_at(fishing.cells, w, h, c, r)) {
                    cls = 1;
                    walk = 1;
                    ++model.fishing_cells;
                } else if (mask_at(cliff.cells, w, h, c, r)) {
                    cls = 5;
                    elev = std::max(2, e);
                    cliff_mask = 1;
                    ++model.cliff_cells;
                } else {
                    cls = 3;
                    elev = e;
                    walk = 1;
                }
                if (mask_at(farmland.cells, w, h, c, r)) ++model.farmland_cells;
            }
            model.terrain[idx] = cls;
            model.elevation[idx] = elev;
            model.cliff_mask[idx] = cliff_mask;
            model.walkable[idx] = walk;
            ++model.class_counts[static_cast<std::size_t>(std::clamp(cls, 0, 7))];
            ++model.elevation_counts[static_cast<std::size_t>(std::clamp(elev, 0, 3))];
        }
    }
    return Result<TerrainModel>::success(std::move(model));
}

} // namespace petit::nav::bpp
