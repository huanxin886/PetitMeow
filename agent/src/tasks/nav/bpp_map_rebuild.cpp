// BPP 地图重建主入口（全景网格配准与地形侧车落盘）：全景-网格仿射配准、全画幅兜底映射、
// 地形统计 JSON 序列化、bpp_terrain.json 侧车写出及纯地形 B 档原子建图落盘。
#include "petit/nav/bpp_map_rebuild.hpp"
#include "bpp_map_rebuild_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <filesystem>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "petit/common/io/atomic_file.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_tuning_profile.hpp"

namespace petit::nav::bpp {

namespace {

namespace fs = std::filesystem;
using namespace detail;

} // namespace

Result<PanoGridMapping> estimate_pano_grid_mapping(const ImageView& pano_bgr,
                                                   const TerrainModel& model,
                                                   const ChunkLatticeHint& chunk_hint) {
    if (pano_bgr.empty() || pano_bgr.channels() < 3 || model.empty()) {
        return Result<PanoGridMapping>::failure("pano/grid 为空，无法配准");
    }
    const Rect world_dry_bbox = terrain_land_bbox(model);
    const Rect world_nondeep_bbox = terrain_non_deep_bbox(model);
    if (world_dry_bbox.empty() && world_nondeep_bbox.empty()) {
        return Result<PanoGridMapping>::failure("地形模型无陆地包围盒");
    }

    const BppMapTuningProfile tuning = active_bpp_map_tuning_profile();
    const auto black_bg_max = static_cast<std::uint8_t>(tuning.black_bg_max_channel);
    const int w = pano_bgr.width();
    const int h = pano_bgr.height();
    const int block = std::clamp(std::min(w, h) / 240, 2, 6);
    const int bw = (w + block - 1) / block;
    const int bh = (h + block - 1) / block;
    const std::size_t bn = static_cast<std::size_t>(bw) * static_cast<std::size_t>(bh);
    std::vector<std::uint8_t> block_dry(bn, 0);
    std::vector<std::uint8_t> block_nondeep(bn, 0);
    std::vector<std::pair<int, int>> dry_pts;
    std::vector<std::pair<int, int>> nondeep_pts;

    for (int by = 0; by < bh; ++by) {
        for (int bx = 0; bx < bw; ++bx) {
            int deep_cnt = 0;
            int shallow_cnt = 0;
            int valid = 0;
            for (int y = by * block; y < std::min(h, (by + 1) * block); ++y) {
                const std::uint8_t* row = pano_bgr.row(y);
                for (int x = bx * block; x < std::min(w, (bx + 1) * block); ++x) {
                    const std::uint8_t* p = row + static_cast<std::size_t>(x) *
                                                      static_cast<std::size_t>(pano_bgr.channels());
                    // 剔除未扫到的外部纯黑画布底色 (默认 max<=10)，防止黑底 V=0 被误判为非水体陆地撑爆包围盒。
                    if (std::max({p[0], p[1], p[2]}) <= black_bg_max) continue;
                    int hh = 0, ss = 0, vv = 0;
                    bgr_to_hsv_u8(p[0], p[1], p[2], hh, ss, vv);
                    if (is_deep_ocean_bgr_hsv(p[0], p[1], p[2], hh, ss, vv, tuning.deep_ocean)) {
                        ++deep_cnt;
                    } else if (is_shallow_water_bgr_hsv(p[0], p[1], p[2], hh, ss, vv, tuning.shallow_water)) {
                        ++shallow_cnt;
                    }
                    ++valid;
                }
            }
            if (valid <= 0) continue;
            const std::size_t bidx = static_cast<std::size_t>(by) * static_cast<std::size_t>(bw) +
                                     static_cast<std::size_t>(bx);
            if (deep_cnt * 2 < valid) {
                block_nondeep[bidx] = 1;
                nondeep_pts.emplace_back(bx, by);
            }
            if ((deep_cnt + shallow_cnt) * 2 < valid) {
                block_dry[bidx] = 1;
                dry_pts.emplace_back(bx, by);
            }
        }
    }

    auto robust_pts_bbox = [&](std::vector<std::pair<int, int>>& pts) -> Rect {
        if (pts.size() < 8) return {};
        std::sort(pts.begin(), pts.end());
        const std::size_t lo = pts.size() / 80;
        const std::size_t hi = pts.size() - 1 - lo;
        int px0 = pts[lo].first * block;
        int px1 = std::min((pts[hi].first + 1) * block, w);
        std::sort(pts.begin(), pts.end(),
                  [](const auto& a, const auto& b) { return a.second < b.second; });
        int py0 = pts[lo].second * block;
        int py1 = std::min((pts[hi].second + 1) * block, h);
        if (px1 <= px0 || py1 <= py0) return {};
        return {px0, py0, px1 - px0, py1 - py0};
    };

    const Rect pano_dry_bbox = robust_pts_bbox(dry_pts);
    const Rect pano_nondeep_bbox = robust_pts_bbox(nondeep_pts);
    if (pano_dry_bbox.empty() && pano_nondeep_bbox.empty()) {
        return Result<PanoGridMapping>::failure("pano 未识别到足够陆地像素");
    }

    const bool use_dry_seed = !pano_dry_bbox.empty() && !world_dry_bbox.empty();
    const Rect seed_world_bbox = use_dry_seed ? world_dry_bbox : world_nondeep_bbox;
    const Rect seed_pano_bbox = use_dry_seed ? pano_dry_bbox : pano_nondeep_bbox;

    PanoGridMapping map{};
    map.world_land_bbox = seed_world_bbox;
    map.pano_land_bbox = seed_pano_bbox;
    map.scale_x = static_cast<double>(seed_pano_bbox.w) / static_cast<double>(seed_world_bbox.w);
    map.scale_y = static_cast<double>(seed_pano_bbox.h) / static_cast<double>(seed_world_bbox.h);

    if (model.cols >= 16 && model.rows >= 16 && map.scale_x >= 1.5 && map.scale_y >= 1.5) {
        const std::size_t mn = static_cast<std::size_t>(model.cols) * static_cast<std::size_t>(model.rows);
        std::vector<std::uint8_t> model_dry(mn, 0);
        std::vector<std::uint8_t> model_nondeep(mn, 0);
        int shallow_cells = 0;
        for (int r = 0; r < model.rows; ++r) {
            for (int c = 0; c < model.cols; ++c) {
                const int cls = model.at(c, r);
                const std::size_t idx = static_cast<std::size_t>(r) * static_cast<std::size_t>(model.cols) +
                                        static_cast<std::size_t>(c);
                if (cls >= static_cast<int>(TerrainClass::Sand) &&
                    cls <= static_cast<int>(TerrainClass::CliffWall)) {
                    model_dry[idx] = 1;
                    model_nondeep[idx] = 1;
                } else if (cls == static_cast<int>(TerrainClass::ShallowWater) ||
                           cls == static_cast<int>(TerrainClass::Obstacle)) {
                    model_nondeep[idx] = 1;
                    if (cls == static_cast<int>(TerrainClass::ShallowWater)) ++shallow_cells;
                }
            }
        }
        const bool has_shallow_ring = (shallow_cells >= 32) && !pano_nondeep_bbox.empty();

        struct DualIoU {
            double non_deep = 0.0;
            double dry = 0.0;
            double joint = 0.0;
        };
        auto eval_dual_iou = [&](double sx, double sy, double ox, double oy) -> DualIoU {
            int inter_nd = 0, uni_nd = 0;
            int inter_dr = 0, uni_dr = 0;
            for (int r = 0; r < model.rows; ++r) {
                const double py = oy + (static_cast<double>(r) + 0.5) * sy;
                const int by = static_cast<int>(std::floor(py)) / block;
                const bool in_y = (py >= 0.0 && py < static_cast<double>(h) && by >= 0 && by < bh);
                const std::size_t moff = static_cast<std::size_t>(r) * static_cast<std::size_t>(model.cols);
                const std::size_t boff = in_y ? (static_cast<std::size_t>(by) * static_cast<std::size_t>(bw)) : 0u;
                for (int c = 0; c < model.cols; ++c) {
                    const bool m_nd = (model_nondeep[moff + static_cast<std::size_t>(c)] != 0);
                    const bool m_dr = (model_dry[moff + static_cast<std::size_t>(c)] != 0);
                    bool p_nd = false;
                    bool p_dr = false;
                    if (in_y) {
                        const double px = ox + (static_cast<double>(c) + 0.5) * sx;
                        const int bx = static_cast<int>(std::floor(px)) / block;
                        if (px >= 0.0 && px < static_cast<double>(w) && bx >= 0 && bx < bw) {
                            p_nd = (block_nondeep[boff + static_cast<std::size_t>(bx)] != 0);
                            p_dr = (block_dry[boff + static_cast<std::size_t>(bx)] != 0);
                        }
                    }
                    if (m_nd && p_nd) ++inter_nd;
                    if (m_nd || p_nd) ++uni_nd;
                    if (m_dr && p_dr) ++inter_dr;
                    if (m_dr || p_dr) ++uni_dr;
                }
            }
            DualIoU res{};
            res.non_deep = (uni_nd > 0) ? (static_cast<double>(inter_nd) / static_cast<double>(uni_nd)) : 0.0;
            res.dry = (uni_dr > 0) ? (static_cast<double>(inter_dr) / static_cast<double>(uni_dr)) : 0.0;
            // 真机 M 大地图中，南侧外延 SeaCatchingArea 涉水暗礁区 (row 118..139) 与外海同样渲染为深蓝色，
            // 仅干陆地（草坪+沙滩+广场+崖壁+码头，cls>=2）在 M 图四边具有 1:1 清晰色彩边界；
            // 因此以 DryLand 剪影 IoU 为主准则（默认 0.88*dry + 0.12*non_deep），彻底杜绝外海同色浅滩把网格向北/向南拉偏。
            res.joint = (!world_dry_bbox.empty() && !pano_dry_bbox.empty())
                            ? (has_shallow_ring
                                   ? (tuning.chunk_lattice.dry_iou_weight * res.dry +
                                      tuning.chunk_lattice.nondeep_iou_weight * res.non_deep)
                                   : res.dry)
                            : res.non_deep;
            return res;
        };

        PanoGridMapping locked_map{};
        DualIoU locked_iou{};
        bool has_locked = false;

        // 优先路径：当「区域负荷显示」16x16 绿色区块网格已检出并分段正方形拉正时，
        // 严格锁定 scale_x = scale_y = chunk_hint.tile_size_px（每格像素 100% 由物理绿网格决定），
        // 并在 16 格整区块晶格交点 phase + k*(16*s) 上做全局整数区块对齐 + ±1 格亚格精调，使每一个缓存格与绿网格 1:1 严丝合缝。
        if (chunk_hint.valid && chunk_hint.tile_size_px >= 2.0) {
            const double s = chunk_hint.tile_size_px;
            const double chunk_px = 16.0 * s;
            double ph_x = std::fmod(chunk_hint.phase_x_px, chunk_px);
            if (ph_x < 0.0) ph_x += chunk_px;
            double ph_y = std::fmod(chunk_hint.phase_y_px, chunk_px);
            if (ph_y < 0.0) ph_y += chunk_px;

            // 严格用干陆地包围盒中心估计晶格锚点附近的整数区块索引搜索中心（不受外海同色 SeaCatchingArea 偏移干扰）
            const Rect ref_wb = seed_world_bbox;
            const Rect ref_pb = seed_pano_bbox;
            const double est_ox = (static_cast<double>(ref_pb.x) + 0.5 * static_cast<double>(ref_pb.w)) -
                                  (static_cast<double>(ref_wb.x) + 0.5 * static_cast<double>(ref_wb.w)) * s;
            const double est_oy = (static_cast<double>(ref_pb.y) + 0.5 * static_cast<double>(ref_pb.h)) -
                                  (static_cast<double>(ref_wb.y) + 0.5 * static_cast<double>(ref_wb.h)) * s;
            const int kcx = static_cast<int>(std::lround((est_ox - ph_x) / chunk_px));
            const int kcy = static_cast<int>(std::lround((est_oy - ph_y) / chunk_px));

            double best_ox = ph_x + static_cast<double>(kcx) * chunk_px;
            double best_oy = ph_y + static_cast<double>(kcy) * chunk_px;
            DualIoU best_d = eval_dual_iou(s, s, best_ox, best_oy);

            for (int kx = kcx - 6; kx <= kcx + 6; ++kx) {
                const double cox = ph_x + static_cast<double>(kx) * chunk_px;
                for (int ky = kcy - 6; ky <= kcy + 6; ++ky) {
                    const double coy = ph_y + static_cast<double>(ky) * chunk_px;
                    const DualIoU d = eval_dual_iou(s, s, cox, coy);
                    if (d.joint > best_d.joint + 1e-5) {
                        best_d = d;
                        best_ox = cox;
                        best_oy = coy;
                    }
                }
            }

            // 在锁定区块晶格交点周围做 ±1.0 格（步长 0.25 格）亚格精调，带轻微绿线相位先验防止无纹理海边漂移。
            const double lattice_ox = best_ox;
            const double lattice_oy = best_oy;
            double best_obj = best_d.joint;
            for (int dx_q = -4; dx_q <= 4; ++dx_q) {
                const double d_cells_x = 0.25 * static_cast<double>(dx_q);
                for (int dy_q = -4; dy_q <= 4; ++dy_q) {
                    const double d_cells_y = 0.25 * static_cast<double>(dy_q);
                    const double cox = lattice_ox + d_cells_x * s;
                    const double coy = lattice_oy + d_cells_y * s;
                    const DualIoU d = eval_dual_iou(s, s, cox, coy);
                    const double reg_pen = 0.004 * (std::abs(d_cells_x) + std::abs(d_cells_y));
                    const double obj = d.joint - reg_pen;
                    if (obj > best_obj + 1e-5) {
                        best_obj = obj;
                        best_d = d;
                        best_ox = cox;
                        best_oy = coy;
                    }
                }
            }

            if (best_d.joint >= 0.48) {
                locked_map = map;
                locked_map.scale_x = s;
                locked_map.scale_y = s;
                locked_map.tile_size_px = s;
                locked_map.anisotropy = 0.0;
                locked_map.origin_px_x = best_ox;
                locked_map.origin_px_y = best_oy;
                locked_map.used_land_bbox = true;
                locked_map.chunk_locked = true;
                locked_map.iou_non_deep = best_d.non_deep;
                locked_map.iou_dry_land = best_d.dry;
                locked_iou = best_d;
                has_locked = true;
                if (best_d.dry >= 0.90) {
                    return Result<PanoGridMapping>::success(std::move(locked_map));
                }
            }
        }

        // 二维尺度+平移亚格精修（当无绿网格线，或绿网格纵向残存俯仰压缩导致等轴 IoU 明显低于各向异性配准时自动兜底，
        // 随后由 frame_pano_to_grid_box 双线性重采样拉正为严格等轴 208x144 画布）。
        const Rect init_wb = seed_world_bbox;
        const Rect init_pb = seed_pano_bbox;
        const double base_sx = static_cast<double>(init_pb.w) / static_cast<double>(std::max(1, init_wb.w));
        const double base_sy = static_cast<double>(init_pb.h) / static_cast<double>(std::max(1, init_wb.h));
        const double base_ox = static_cast<double>(init_pb.x) - static_cast<double>(init_wb.x) * base_sx;
        const double base_oy = static_cast<double>(init_pb.y) - static_cast<double>(init_wb.y) * base_sy;

        double best_sx = base_sx;
        double best_sy = base_sy;
        double best_ox = base_ox;
        double best_oy = base_oy;
        DualIoU best_d = eval_dual_iou(best_sx, best_sy, best_ox, best_oy);
        const double world_cx = static_cast<double>(init_wb.x) + 0.5 * static_cast<double>(init_wb.w);
        const double world_cy = static_cast<double>(init_wb.y) + 0.5 * static_cast<double>(init_wb.h);
        const double pano_cx = static_cast<double>(init_pb.x) + 0.5 * static_cast<double>(init_pb.w);
        const double pano_cy = static_cast<double>(init_pb.y) + 0.5 * static_cast<double>(init_pb.h);

        // 粗搜 (±15% 尺度 + ±12 格平移) -> 细搜 (±2.5% 尺度 + ±2 格亚格平移)
        for (int isx = -6; isx <= 6; ++isx) {
            const double csx = base_sx * (1.0 + 0.025 * isx);
            for (int isy = -6; isy <= 6; ++isy) {
                const double csy = base_sy * (1.0 + 0.025 * isy);
                const double ox_c = pano_cx - world_cx * csx;
                const double oy_c = pano_cy - world_cy * csy;
                for (int idx = -6; idx <= 6; ++idx) {
                    const double cox = ox_c + static_cast<double>(idx * 2) * csx;
                    for (int idy = -6; idy <= 6; ++idy) {
                        const double coy = oy_c + static_cast<double>(idy * 2) * csy;
                        const DualIoU d = eval_dual_iou(csx, csy, cox, coy);
                        if (d.joint > best_d.joint + 1e-4) {
                            best_d = d;
                            best_sx = csx;
                            best_sy = csy;
                            best_ox = cox;
                            best_oy = coy;
                        }
                    }
                }
            }
        }
        const double seed_sx = best_sx, seed_sy = best_sy, seed_ox = best_ox, seed_oy = best_oy;
        for (int isx = -3; isx <= 3; ++isx) {
            const double csx = seed_sx * (1.0 + 0.008 * isx);
            for (int isy = -3; isy <= 3; ++isy) {
                const double csy = seed_sy * (1.0 + 0.008 * isy);
                for (int idx = -4; idx <= 4; ++idx) {
                    const double cox = seed_ox + (world_cx * (seed_sx - csx)) + 0.5 * static_cast<double>(idx) * csx;
                    for (int idy = -4; idy <= 4; ++idy) {
                        const double coy = seed_oy + (world_cy * (seed_sy - csy)) + 0.5 * static_cast<double>(idy) * csy;
                        const DualIoU d = eval_dual_iou(csx, csy, cox, coy);
                        if (d.joint > best_d.joint + 1e-5) {
                            best_d = d;
                            best_sx = csx;
                            best_sy = csy;
                            best_ox = cox;
                            best_oy = coy;
                        }
                    }
                }
            }
        }
        if (has_locked && (locked_iou.joint + 0.03 >= best_d.joint || locked_iou.dry >= 0.85)) {
            return Result<PanoGridMapping>::success(std::move(locked_map));
        }
        if (best_d.joint >= 0.45) {
            map.scale_x = best_sx;
            map.scale_y = best_sy;
            // 保持水平高清分辨率作为拉正后等轴基准 tile_size_px，避免纵向俯仰压缩把整图分辨率拉低。
            map.tile_size_px = std::max(map.scale_x, 0.5 * (map.scale_x + map.scale_y));
            map.anisotropy = std::abs(map.scale_x - map.scale_y) / std::max(1e-6, 0.5 * (map.scale_x + map.scale_y));
            map.origin_px_x = best_ox;
            map.origin_px_y = best_oy;
            map.used_land_bbox = true;
            map.chunk_locked = false;
            map.iou_non_deep = best_d.non_deep;
            map.iou_dry_land = best_d.dry;
            return Result<PanoGridMapping>::success(std::move(map));
        }
        if (has_locked) {
            return Result<PanoGridMapping>::success(std::move(locked_map));
        }
    }

    // IslandMeta 约定 px = origin_px + tile * tile_size_px（单位：全景像素 / 世界格），与 full_frame_pano_grid_mapping 保持严格一致。
    map.tile_size_px = 0.5 * (map.scale_x + map.scale_y);
    if (!(map.tile_size_px > 1e-6) || !std::isfinite(map.tile_size_px)) {
        return Result<PanoGridMapping>::failure("pano->grid 缩放非法");
    }
    map.anisotropy = std::abs(map.scale_x - map.scale_y) / map.tile_size_px;
    map.origin_px_x = static_cast<double>(map.pano_land_bbox.x) -
                      static_cast<double>(seed_world_bbox.x) * map.scale_x;
    map.origin_px_y = static_cast<double>(map.pano_land_bbox.y) -
                      static_cast<double>(seed_world_bbox.y) * map.scale_y;
    map.used_land_bbox = true;
    return Result<PanoGridMapping>::success(std::move(map));
}

PanoGridMapping full_frame_pano_grid_mapping(const ImageView& pano_bgr,
                                             int grid_w,
                                             int grid_h) {
    PanoGridMapping map{};
    if (pano_bgr.empty()) return map;
    const int gw = (grid_w > 0) ? grid_w : kWorldGridWidth;
    const int gh = (grid_h > 0) ? grid_h : kWorldGridHeight;
    map.scale_x = static_cast<double>(pano_bgr.width()) / static_cast<double>(gw);
    map.scale_y = static_cast<double>(pano_bgr.height()) / static_cast<double>(gh);
    map.tile_size_px = std::max(map.scale_x, map.scale_y);
    map.anisotropy = std::abs(map.scale_x - map.scale_y) / std::max(1e-9, map.tile_size_px);
    map.used_land_bbox = false;
    return map;
}

std::string terrain_stats_json(const TerrainModel& model,
                               const CacheFusion* fusion,
                               const PanoGridMapping* mapping,
                               std::string_view rebuild_tier,
                               bool terrain_only) {
    JsonValue root = JsonValue::object();
    root.set("source", std::string("btid_nvdb_fusion"));
    root.set("rebuild_tier", std::string(rebuild_tier.empty() ? "original" : rebuild_tier));
    root.set("terrain_only", terrain_only);
    root.set("woodcutting_allowed", !terrain_only);
    if (fusion != nullptr) {
        root.set("uid", fusion->snapshot.uid);
        root.set("navmesh", fusion->snapshot.navmesh_path.filename().string());
        root.set("source_root",
                 (fusion->snapshot.source_root.empty() ? fusion->snapshot.root
                                                       : fusion->snapshot.source_root)
                     .string());
        root.set("source_navmesh",
                 (fusion->snapshot.source_navmesh_path.empty()
                      ? fusion->snapshot.navmesh_path
                      : fusion->snapshot.source_navmesh_path)
                     .string());
        JsonValue arr = JsonValue::array();
        for (const auto& name : fusion->snapshot.missing_layers) arr.push_back(JsonValue(name));
        root.set("btid_missing_layers", std::move(arr));
        root.set("nav_polygons", static_cast<int>(fusion->polygons.size()));
    }
    root.set("cell_px", model.cell_px);
    root.set("cols", model.cols);
    root.set("rows", model.rows);
    root.set("grid_gx_min", (fusion != nullptr) ? fusion->grid.gx_min : kWorldGridGxMin);
    root.set("grid_gz_min", (fusion != nullptr) ? fusion->grid.gz_min : kWorldGridGzMin);
    root.set("meters_per_cell", (fusion != nullptr) ? fusion->grid.meters_per_cell : kWorldGridMetersPerCell);
    root.set("origin_gx", (fusion != nullptr) ? fusion->grid.origin_gx : kWorldGridOriginGx);
    root.set("origin_gz", (fusion != nullptr) ? fusion->grid.origin_gz : kWorldGridOriginGz);
    root.set("beach_cells", model.beach_cells);
    root.set("fishing_cells", model.fishing_cells);
    root.set("cliff_cells", model.cliff_cells);
    root.set("farmland_cells", model.farmland_cells);
    root.set("grass_cells", model.grass_cells);
    static constexpr std::array<const char*, 8> kClassNames = {
        "deep_ocean", "shallow_water", "sand", "grass", "plaza", "cliff_wall", "obstacle",
        "unknown"};
    JsonValue counts = JsonValue::object();
    for (std::size_t i = 0; i < kClassNames.size(); ++i) {
        counts.set(kClassNames[i], model.class_counts[i]);
    }
    root.set("class_counts", std::move(counts));
    JsonValue elev = JsonValue::object();
    for (std::size_t i = 0; i < model.elevation_counts.size(); ++i) {
        elev.set("layer_" + std::to_string(i), model.elevation_counts[i]);
    }
    root.set("elevation_counts", std::move(elev));
    if (mapping != nullptr) {
        JsonValue m = JsonValue::object();
        m.set("tile_size_px", mapping->tile_size_px);
        m.set("origin_px_x", mapping->origin_px_x);
        m.set("origin_px_y", mapping->origin_px_y);
        m.set("scale_x", mapping->scale_x);
        m.set("scale_y", mapping->scale_y);
        m.set("anisotropy", mapping->anisotropy);
        m.set("used_land_bbox", mapping->used_land_bbox);
        m.set("chunk_locked", mapping->chunk_locked);
        m.set("iou_non_deep", mapping->iou_non_deep);
        m.set("iou_dry_land", mapping->iou_dry_land);
        m.set("world_land_x", mapping->world_land_bbox.x);
        m.set("world_land_y", mapping->world_land_bbox.y);
        m.set("world_land_w", mapping->world_land_bbox.w);
        m.set("world_land_h", mapping->world_land_bbox.h);
        m.set("pano_land_x", mapping->pano_land_bbox.x);
        m.set("pano_land_y", mapping->pano_land_bbox.y);
        m.set("pano_land_w", mapping->pano_land_bbox.w);
        m.set("pano_land_h", mapping->pano_land_bbox.h);
        root.set("pano_mapping", std::move(m));
    }
    return root.dump();
}

Result<bool> save_terrain_model_sidecar(const fs::path& island_dir,
                                        const TerrainModel& model,
                                        const CacheFusion* fusion,
                                        const PanoGridMapping& mapping,
                                        std::string_view rebuild_tier,
                                        bool terrain_only) {
    const std::string json =
        terrain_stats_json(model, fusion, &mapping, rebuild_tier, terrain_only);
    std::string err;
    if (!petit::common::write_file_atomic(
            island_dir / "bpp_terrain.json", json, petit::common::AtomicWriteMode::Fast, &err)) {
        return Result<bool>::failure(err);
    }
    return Result<bool>::success(true);
}

Result<bool> save_terrain_model_sidecar(const fs::path& island_dir,
                                        const TerrainModel& model,
                                        const CacheFusion* fusion,
                                        double tile_size_px,
                                        double origin_px_x,
                                        double origin_px_y,
                                        std::string_view rebuild_tier,
                                        bool terrain_only) {
    PanoGridMapping mapping{};
    mapping.tile_size_px = tile_size_px;
    mapping.origin_px_x = origin_px_x;
    mapping.origin_px_y = origin_px_y;
    mapping.scale_x = tile_size_px;
    mapping.scale_y = tile_size_px;
    return save_terrain_model_sidecar(island_dir, model, fusion, mapping, rebuild_tier, terrain_only);
}

Result<bool> save_terrain_only_island(const fs::path& island_dir,
                                      const CacheFusion& fusion,
                                      std::string_view island_id,
                                      std::string_view display_name,
                                      std::string_view center_dhash,
                                      std::string_view reason) {
    if (island_dir.empty() || fusion.model.empty()) {
        return Result<bool>::failure("B 单独建图参数非法（目录为空或地形模型为空）");
    }
    // 写盘前统一守卫（覆盖 b_only 与降级兜底全部入口）：绝不覆写已有视觉地图、无法核验状态或跨身份目录。
    auto path_exists_or_error = [](const fs::path& p, bool& out_exists) -> bool {
        std::error_code loc_ec;
        out_exists = fs::exists(p, loc_ec);
        return !loc_ec;
    };
    bool dir_exists = false;
    if (!path_exists_or_error(island_dir, dir_exists)) {
        return Result<bool>::failure("无法核验目标岛屿目录状态，拒绝以 terrain_only 覆盖: " +
                                     island_dir.string());
    }
    if (dir_exists) {
        for (const char* visual_name : {"pano_rect.png", "objects.json", "center_thumb.png"}) {
            bool visual_exists = false;
            if (!path_exists_or_error(island_dir / visual_name, visual_exists) || visual_exists) {
                return Result<bool>::failure(
                    std::string("目标目录包含已有视觉地图产物或无法核验（") + visual_name +
                    "），拒绝以 terrain_only 覆盖");
            }
        }
        bool meta_exists = false;
        if (!path_exists_or_error(island_dir / "pano_meta.json", meta_exists)) {
            return Result<bool>::failure("无法核验目标 pano_meta.json 状态，拒绝以 terrain_only 覆盖");
        }
        if (meta_exists) {
            auto existing = load_island_meta(island_dir / "pano_meta.json");
            if (!existing.ok()) {
                return Result<bool>::failure("目标已有 pano_meta.json 不可读，拒绝以 terrain_only 覆盖");
            }
            if (!existing.value.terrain_only) {
                return Result<bool>::failure("目标岛屿已有视觉地图（terrain_only=false），拒绝用纯 B 覆盖");
            }
            if (!existing.value.bpp_uid.empty() && !fusion.snapshot.uid.empty() &&
                existing.value.bpp_uid != fusion.snapshot.uid) {
                return Result<bool>::failure("目标纯地形目录归属不同账号 UID，拒绝跨账号覆盖");
            }
            if (!existing.value.island_id.empty() && !island_id.empty() &&
                existing.value.island_id != island_id) {
                return Result<bool>::failure("目标纯地形目录归属不同岛屿身份，拒绝覆盖");
            }
        }
    }
    IslandMeta meta{};
    meta.island_id = std::string(island_id);
    meta.display_name = std::string(display_name);
    meta.center_dhash = std::string(center_dhash);
    meta.tile_size_px = static_cast<double>(std::max(1, fusion.model.cell_px));
    meta.grid_w = fusion.model.cols;
    meta.grid_h = fusion.model.rows;
    meta.origin_px_x = 0.0;
    meta.origin_px_y = 0.0;
    meta.pano_w = 0;
    meta.pano_h = 0;
    meta.use_spherical_unwarp = false;
    meta.rebuild_tier = std::string(rebuild_tier_name(RebuildTier::B));
    meta.terrain_only = true;
    meta.bpp_used = true;
    meta.bpp_uid = fusion.snapshot.uid;
    meta.bpp_navmesh = fusion.snapshot.navmesh_path.filename().string();
    meta.bpp_source_root =
        (fusion.snapshot.source_root.empty() ? fusion.snapshot.root : fusion.snapshot.source_root)
            .string();
    meta.bpp_missing_layers = fusion.snapshot.missing_layers;
    meta.updated_at = static_cast<std::int64_t>(std::time(nullptr));

    std::error_code ec;
    fs::create_directories(island_dir, ec);
    if (ec) return Result<bool>::failure("创建岛屿目录失败: " + island_dir.string());

    auto text_to_bytes = [](std::string_view s) {
        return std::vector<std::uint8_t>(s.begin(), s.end());
    };
    const GridData terrain_grid = terrain_model_to_grid_data(fusion.model);
    auto grid_bytes = encode_grid_bin(terrain_grid, true);
    if (!grid_bytes.ok()) return Result<bool>::failure(grid_bytes.error);

    std::vector<StagedIslandFile> batch;
    batch.push_back({"grid.bin", std::move(grid_bytes.value), true});
    std::vector<std::string> stale;
    if (terrain_grid.has_elevation()) {
        auto elev_bytes = encode_grid_elevation_bin(terrain_grid, true);
        if (!elev_bytes.ok()) return Result<bool>::failure(elev_bytes.error);
        batch.push_back({"elevation.bin", std::move(elev_bytes.value), true});
    } else {
        stale.emplace_back("elevation.bin");
    }
    if (terrain_grid.has_soft_cost()) {
        auto soft_bytes = encode_grid_soft_cost_bin(terrain_grid, true);
        if (!soft_bytes.ok()) return Result<bool>::failure(soft_bytes.error);
        batch.push_back({"soft_cost.bin", std::move(soft_bytes.value), false});
    } else {
        stale.emplace_back("soft_cost.bin");
    }
    const auto& cs = active_bpp_map_tuning_profile().coastal_shoal;
    ShoalExtractConfig shoal_cfg{};
    shoal_cfg.shoal_nav_y_min = cs.shoal_nav_y_min;
    shoal_cfg.deep_sea_inset_cells = cs.shoal_deep_sea_inset_cells;
    const TerrainZonesData zones = build_terrain_zones_from_fusion(fusion, shoal_cfg);
    if (!zones.empty() && zones.width == terrain_grid.width && zones.height == terrain_grid.height) {
        auto tz_bytes = encode_terrain_zones_bin(zones, true);
        if (tz_bytes.ok()) {
            batch.push_back({"terrain_zones.bin", std::move(tz_bytes.value), false});
        } else {
            stale.emplace_back("terrain_zones.bin");
        }
    } else {
        stale.emplace_back("terrain_zones.bin");
    }
    batch.push_back({"pano_meta.json", text_to_bytes(encode_island_meta_json(meta)), true});
    PanoGridMapping sidecar_map{};
    sidecar_map.tile_size_px = meta.tile_size_px;
    sidecar_map.scale_x = meta.tile_size_px;
    sidecar_map.scale_y = meta.tile_size_px;
    const std::string sidecar_json = terrain_stats_json(
        fusion.model, &fusion, &sidecar_map, rebuild_tier_name(RebuildTier::B), true);
    batch.push_back({"bpp_terrain.json", text_to_bytes(sidecar_json), true});
    if (!reason.empty()) {
        JsonValue why = JsonValue::object();
        why.set("reason", std::string(reason));
        why.set("terrain_only", true);
        why.set("rebuild_tier", std::string(rebuild_tier_name(RebuildTier::B)));
        batch.push_back({"bpp_terrain_only.json", text_to_bytes(why.dump()), false});
    } else {
        stale.emplace_back("bpp_terrain_only.json");
    }
    auto committed = commit_island_generation(
        island_dir, meta.island_id, meta.rebuild_tier, /*terrain_only=*/true, batch, stale);
    if (!committed.ok()) return Result<bool>::failure(committed.error);
    return Result<bool>::success(true);
}

} // namespace petit::nav::bpp
