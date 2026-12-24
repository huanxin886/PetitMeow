#include "petit/probe_runner.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/nav/bpp_map_rebuild.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/island_cache.hpp"
#include "petit/nav/map_player_locator.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/png_loader.hpp"

namespace {

int run_verify_debug_tiles(const std::filesystem::path& tiles_dir,
                           const std::filesystem::path& bpp_dir,
                           const std::filesystem::path& out_dir,
                           bool retrack_cpp = false) {
    using namespace petit;
    using namespace petit::nav;

    const auto manifest_bytes = bpp::read_file_bytes(tiles_dir / "tiles_manifest.json");
    if (!manifest_bytes.ok()) {
        std::cerr << "Failed to read tiles_manifest.json: " << manifest_bytes.error << "\n";
        return 2;
    }
    const std::string manifest_str(reinterpret_cast<const char*>(manifest_bytes.value.data()),
                                   manifest_bytes.value.size());
    const auto parsed = parse_json(manifest_str);
    if (!parsed.ok() || !parsed.value.is_object()) {
        std::cerr << "Invalid tiles_manifest.json\n";
        return 2;
    }
    const auto* arr = parsed.value.find("tiles");
    if (arr == nullptr || !arr->is_array()) {
        std::cerr << "tiles_manifest.json missing tiles array\n";
        return 2;
    }

    std::vector<StitchTileInput> tiles;
    for (std::size_t i = 0; i < arr->as_array().size(); ++i) {
        const auto& item = arr->as_array()[i];
        if (!item.is_object()) continue;
        const auto* f_file = item.find("file");
        const auto* f_row = item.find("row");
        const auto* f_col = item.find("col");
        if (!f_file || !f_file->is_string() || !f_row || !f_col) continue;
        auto img = load_png_file(tiles_dir / f_file->as_string());
        if (!img.ok() || img.value.empty()) {
            std::cerr << "Failed to load tile PNG: " << f_file->as_string() << "\n";
            return 2;
        }
        std::optional<Rect> pmask;
        const auto ploc = locate_map_player(img.value.view());
        if (ploc.state == MapPlayerLocateState::InView && ploc.primary.has_value()) {
            const int px = static_cast<int>(std::lround(ploc.primary->player_pos.x));
            const int py = static_cast<int>(std::lround(ploc.primary->player_pos.y));
            pmask = Rect{std::max(0, px - 52), std::max(0, py - 58), 104, 112};
        }
        StitchTileInput ti{};
        ti.bgr = std::move(img.value);
        ti.grid_col = f_col->as_int();
        ti.grid_row = f_row->as_int();
        ti.player_mask_rect = pmask;
        const auto* f_mx = item.find("measured_x_px");
        const auto* f_my = item.find("measured_y_px");
        if (f_mx && f_my && f_mx->is_number() && f_my->is_number()) {
            ti.has_measured_pos = true;
            ti.measured_x_px = f_mx->as_double();
            ti.measured_y_px = f_my->as_double();
        }
        tiles.push_back(std::move(ti));
    }
    if (tiles.empty()) {
        std::cerr << "No tiles loaded from " << tiles_dir.string() << "\n";
        return 2;
    }
    if (retrack_cpp) {
        retrack_flat_grid_tiles_measured_pos(tiles);
    }

    FlatGridStitchConfig fcfg{};
    fcfg.apply_safe_crop = true;
    fcfg.rectify_chunk_grid = true;
    fcfg.repair_black_holes = true;
    fcfg.default_tile_size_px = 16.0;
    const auto stitched = stitch_flat_grid_rows(tiles, fcfg);
    if (!stitched.ok()) {
        std::cerr << "stitch_flat_grid_rows failed: " << stitched.error << "\n";
        return 3;
    }

    const std::string active_uid = bpp::resolve_active_account_uid(bpp_dir, bpp_dir, "");
    auto keys = bpp::discover_scene_map_keys(bpp_dir, 2, bpp_dir, "", active_uid);
    if (keys.empty()) {
        keys = {{2, 10000031}, {2, 10000041}, {2, 10000011}, {2, 10000021}};
    }

    bpp::AlignedChunkRectifyResult best_align{};
    bpp::CacheFusion best_fusion{};
    bpp::MapKey best_key{};
    bool any_aligned = false;
    std::vector<std::string> skipped_unbaked;

    for (const auto& mk : keys) {
        auto snap = bpp::load_synced_snapshot(bpp_dir, mk, active_uid);
        if (!snap.ok()) continue;
        auto fus = bpp::build_fusion_from_snapshot(snap.value, mk, bpp::WorldGrid{}, 16);
        if (!fus.ok()) continue;
        if (bpp::is_unbaked_template_fusion(fus.value)) {
            skipped_unbaked.push_back(mk.prefix());
            continue;
        }
        auto al = bpp::align_and_rectify_pano_to_cache(
            stitched.value.unrectified_pano_bgr.view(),
            fus.value,
            stitched.value.unrectified_valid_mask.view(),
            16);
        if (!al.ok() || !al.value.aligned) continue;
        if (!any_aligned || al.value.alignment_score > best_align.alignment_score) {
            best_align = std::move(al.value);
            best_fusion = std::move(fus.value);
            best_key = mk;
            any_aligned = true;
        }
    }
    if (!any_aligned) {
        std::cerr << "align_and_rectify_pano_to_cache failed across all discovered BPP caches\n";
        return 4;
    }

    const int gw = best_fusion.grid.width;
    const int gh = best_fusion.grid.height;
    const int cell_px = static_cast<int>(std::lround(best_align.tile_size_px));
    IslandMeta meta{};
    meta.island_id = "offline_verified";
    meta.tile_size_px = best_align.tile_size_px;
    meta.origin_px_x = 0.0;
    meta.origin_px_y = 0.0;
    meta.pano_w = best_align.rectified_bgr.width();
    meta.pano_h = best_align.rectified_bgr.height();
    meta.grid_w = gw;
    meta.grid_h = gh;
    meta.flat_max_zoom = true;
    meta.grid_projection = stitched.value.grid_projection;
    meta.grid_projection.pitch_x = best_align.raw_chunk_dx;
    meta.grid_projection.pitch_y = best_align.raw_chunk_dy;

    // Reuse the same real screen detections that masked players during stitching.
    JsonValue positions = JsonValue::array();
    for (std::size_t i = 0; i < tiles.size(); ++i) {
        if (!tiles[i].player_mask_rect) continue;
        const auto frame = tiles[i].bgr.view();
        const auto loc = locate_map_player(frame);
        if (!loc.primary || loc.state != MapPlayerLocateState::InView) continue;
        PlayerArrowHit player{};
        player.foot_px = loc.primary->player_pos;
        double score = 0;
        const auto hit = project_map_hit_to_pano_px(frame, player, best_align.rectified_bgr.view(),
                                                      meta, std::nullopt, &score);
        JsonValue row = JsonValue::object();
        row.set("tile_index", static_cast<int>(i));
        row.set("accepted", hit.has_value());
        if (hit) {
            const auto pt = meta.px_to_tile(hit->foot_px.x, hit->foot_px.y);
            row.set("x", pt.x);
            row.set("y", pt.y);
            row.set("ncc", score);
        }
        positions.push_back(std::move(row));
    }

    const Image grid_line_mask = build_chunk_grid_line_mask(
        best_align.rectified_bgr.view(), 16.0 * meta.tile_size_px, 0.0, 0.0);
    ClassicalDetectorConfig dcfg{};
    dcfg.grid_line_exclusion = grid_line_mask.clone();
    ClassicalVoxelObjectDetector det(std::move(dcfg));
    auto det_res = det.detect(best_align.rectified_bgr.view(), meta);
    GridData fused_grid = bpp::terrain_model_to_grid_data(best_fusion.model);
    bpp::apply_exact_cache_nav_fusion(
        fused_grid, best_fusion, det_res.ok() ? &det_res.value.grid : nullptr);

    // 逐行测量北段 (24..52)、中段白广场行 (58..78)、南段 (82..114) 主岛干陆地东西海岸边缘格偏差（排除海面 16x16 绿网格线与孤立外海礁石浮标）。
    std::vector<std::uint8_t> vis_dry(static_cast<std::size_t>(gw * gh), 0u);
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            int dry_votes = 0, valid_votes = 0;
            for (int dy = 3; dy < cell_px - 3; dy += 3) {
                const int py = r * cell_px + dy;
                const std::uint8_t* rowp = best_align.rectified_bgr.row(py);
                const std::uint8_t* mrow = grid_line_mask.empty() ? nullptr : grid_line_mask.row(py);
                for (int dx = 3; dx < cell_px - 3; dx += 3) {
                    const int px = c * cell_px + dx;
                    if (mrow != nullptr && mrow[px] != 0) continue;
                    ++valid_votes;
                    const std::uint8_t b = rowp[px * 3 + 0];
                    const std::uint8_t g = rowp[px * 3 + 1];
                    const std::uint8_t rr = rowp[px * 3 + 2];
                    const int max_c = std::max({b, g, rr});
                    const int min_c = std::min({b, g, rr});
                    const int delta = max_c - min_c;
                    const int s = (max_c <= 0) ? 0 : (delta * 255 / max_c);
                    double hue = 0.0;
                    if (delta > 0) {
                        if (max_c == rr) hue = 60.0 * static_cast<double>(g - b) / delta;
                        else if (max_c == g) hue = 60.0 * (2.0 + static_cast<double>(b - rr) / delta);
                        else hue = 60.0 * (4.0 + static_cast<double>(rr - g) / delta);
                        if (hue < 0.0) hue += 360.0;
                    }
                    const int h = static_cast<int>(hue / 2.0);
                    const bool water = (h >= 72 && h <= 136 && s >= 44 && max_c >= 20 &&
                                        static_cast<int>(b) >= static_cast<int>(rr) + 14);
                    if (!water && max_c > 12) ++dry_votes;
                }
            }
            if (valid_votes > 0 && dry_votes * 2 >= valid_votes) {
                vis_dry[static_cast<std::size_t>(r * gw + c)] = 1u;
            }
        }
    }
    // 剔除海面孤立 1~2 格浮标/礁石噪点，仅保留连通主岛陆块测量真实海岸线偏差。
    {
        std::vector<int> cid(static_cast<std::size_t>(gw * gh), -1);
        std::vector<std::size_t> csz;
        std::vector<int> q;
        int cur_id = 0;
        for (int i = 0; i < gw * gh; ++i) {
            if (!vis_dry[static_cast<std::size_t>(i)] || cid[static_cast<std::size_t>(i)] >= 0) continue;
            cid[static_cast<std::size_t>(i)] = cur_id;
            q.assign(1, i);
            std::size_t sz = 0;
            while (!q.empty()) {
                const int u = q.back();
                q.pop_back();
                ++sz;
                const int ur = u / gw, uc = u % gw;
                const int d4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                for (const auto& d : d4) {
                    const int nr = ur + d[0], nc = uc + d[1];
                    if (nr < 0 || nc < 0 || nr >= gh || nc >= gw) continue;
                    const int v = nr * gw + nc;
                    if (vis_dry[static_cast<std::size_t>(v)] && cid[static_cast<std::size_t>(v)] < 0) {
                        cid[static_cast<std::size_t>(v)] = cur_id;
                        q.push_back(v);
                    }
                }
            }
            csz.push_back(sz);
            ++cur_id;
        }
        if (!csz.empty()) {
            const int best_id = static_cast<int>(
                std::max_element(csz.begin(), csz.end()) - csz.begin());
            for (int i = 0; i < gw * gh; ++i) {
                if (cid[static_cast<std::size_t>(i)] != best_id) vis_dry[static_cast<std::size_t>(i)] = 0u;
            }
        }
    }
    auto row_vis_dry = [&](int r, int c) -> bool {
        return vis_dry[static_cast<std::size_t>(r * gw + c)] != 0u;
    };

    auto band_east_drift = [&](int r0, int r1) -> double {
        std::vector<double> diffs;
        for (int r = std::max(0, r0); r <= std::min(gh - 1, r1); ++r) {
            int gt_east = -1;
            int vis_east = -1;
            for (int c = gw - 1; c >= 0; --c) {
                const int cls = best_fusion.model.at(c, r);
                if (cls >= static_cast<int>(bpp::TerrainClass::Sand) &&
                    cls <= static_cast<int>(bpp::TerrainClass::CliffWall)) {
                    gt_east = c;
                    break;
                }
            }
            for (int c = gw - 1; c >= 0; --c) {
                if (row_vis_dry(r, c)) {
                    vis_east = c;
                    break;
                }
            }
            if (gt_east >= 0 && vis_east >= 0 && std::abs(vis_east - gt_east) <= 24) {
                diffs.push_back(static_cast<double>(vis_east - gt_east));
            }
        }
        if (diffs.empty()) return 0.0;
        std::sort(diffs.begin(), diffs.end());
        return diffs[diffs.size() / 2u];
    };

    const double drift_north = band_east_drift(24, 52);
    const double drift_mid_plaza = band_east_drift(58, 78);
    const double drift_south = band_east_drift(82, 112);

    if (!out_dir.empty()) {
        std::error_code ec;
        std::filesystem::create_directories(out_dir, ec);
        (void)save_png_file(out_dir / "merged_unrectified.png",
                            stitched.value.unrectified_pano_bgr.view());
        (void)save_png_file(out_dir / "merged_rectified_208x144.png",
                            best_align.rectified_bgr.view());

        // 渲染 1:1 缓存每格对齐校验叠加图（红=内陆3D建筑孔洞, 品红=Cliff崖壁, 蓝=Fishing池塘, 黄点=干陆地海岸线格中心, 青线=16x16区块边界）
        Image overlay = best_align.rectified_bgr.clone();
        for (int r = 0; r < gh; ++r) {
            for (int c = 0; c < gw; ++c) {
                const GridCellKind gk = fused_grid.get(c, r);
                const bool is_pond = best_fusion.layers.get(bpp::Layer::Fishing).at(c, r);
                const bool is_cliff = (gk == GridCellKind::CliffHigh);
                const bool is_bldg = (gk == GridCellKind::Building);
                const int cls = best_fusion.model.at(c, r);
                const bool is_dry = (cls >= static_cast<int>(bpp::TerrainClass::Sand) &&
                                     cls <= static_cast<int>(bpp::TerrainClass::CliffWall));
                bool coast_border = false;
                if (is_dry) {
                    const int d4[4][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}};
                    for (const auto& d : d4) {
                        const int nr = r + d[0], nc = c + d[1];
                        if (nr < 0 || nc < 0 || nr >= gh || nc >= gw) continue;
                        const int ncls = best_fusion.model.at(nc, nr);
                        if (ncls < static_cast<int>(bpp::TerrainClass::Sand)) {
                            coast_border = true;
                            break;
                        }
                    }
                }
                if (!is_pond && !is_cliff && !is_bldg && !coast_border) continue;
                std::uint8_t cb = 0, cg = 255, cr = 255;
                if (is_bldg) { cb = 40; cg = 40; cr = 255; }
                else if (is_cliff) { cb = 240; cg = 40; cr = 240; }
                else if (is_pond) { cb = 255; cg = 140; cr = 20; }
                for (int dy = 0; dy < cell_px; ++dy) {
                    std::uint8_t* rp = overlay.row(r * cell_px + dy);
                    for (int dx = 0; dx < cell_px; ++dx) {
                        const bool edge_px = (dx == 0 || dy == 0 || dx == cell_px - 1 || dy == cell_px - 1);
                        if (coast_border && !is_bldg && !is_cliff && !is_pond) {
                            if (edge_px) {
                                rp[(c * cell_px + dx) * 3 + 0] = cb;
                                rp[(c * cell_px + dx) * 3 + 1] = cg;
                                rp[(c * cell_px + dx) * 3 + 2] = cr;
                            }
                        } else {
                            rp[(c * cell_px + dx) * 3 + 0] = static_cast<std::uint8_t>((rp[(c * cell_px + dx) * 3 + 0] * 3 + cb * 2) / 5);
                            rp[(c * cell_px + dx) * 3 + 1] = static_cast<std::uint8_t>((rp[(c * cell_px + dx) * 3 + 1] * 3 + cg * 2) / 5);
                            rp[(c * cell_px + dx) * 3 + 2] = static_cast<std::uint8_t>((rp[(c * cell_px + dx) * 3 + 2] * 3 + cr * 2) / 5);
                        }
                    }
                }
            }
        }
        for (int kx = 0; kx <= gw / 16; ++kx) {
            const int x = std::min(overlay.width() - 1, kx * 16 * cell_px);
            for (int y = 0; y < overlay.height(); ++y) overlay.set_bgr(x, y, 255, 255, 0);
        }
        for (int ky = 0; ky <= gh / 16; ++ky) {
            const int y = std::min(overlay.height() - 1, ky * 16 * cell_px);
            for (int x = 0; x < overlay.width(); ++x) overlay.set_bgr(x, y, 255, 255, 0);
        }
        (void)save_png_file(out_dir / "overlay_cache_grid_1to1.png", overlay.view());
    }

    int walk_cells = 0, bldg_cells = 0, water_cells = 0, trunk_cells = 0;
    for (int r = 0; r < gh; ++r) {
        for (int c = 0; c < gw; ++c) {
            const auto k = fused_grid.get(c, r);
            if (cell_is_walkable(k)) ++walk_cells;
            else if (k == GridCellKind::Building) ++bldg_cells;
            else if (k == GridCellKind::WaterDeep) ++water_cells;
            else if (k == GridCellKind::Trunk) ++trunk_cells;
        }
    }

    JsonValue rep = JsonValue::object();
    rep.set("ok", true);
    rep.set("player_positions", std::move(positions));
    rep.set("projection_cx", meta.grid_projection.cx);
    rep.set("projection_k", meta.grid_projection.k);
    rep.set("crop_width", meta.grid_projection.crop_w);
    rep.set("crop_height", meta.grid_projection.crop_h);
    rep.set("tiles_loaded", static_cast<int>(tiles.size()));
    rep.set("tiles_stitched", stitched.value.stitch.stitched_count);
    rep.set("mean_pair_ncc", stitched.value.stitch.mean_pair_ncc);
    rep.set("unrectified_w", stitched.value.unrectified_pano_bgr.width());
    rep.set("unrectified_h", stitched.value.unrectified_pano_bgr.height());
    rep.set("active_uid", active_uid);
    rep.set("chosen_uid", best_fusion.snapshot.uid);
    rep.set("chosen_map", best_key.prefix());
    rep.set("raw_chunk_dx", best_align.raw_chunk_dx);
    rep.set("raw_chunk_dy", best_align.raw_chunk_dy);
    rep.set("chunks_x", best_align.chunks_x);
    rep.set("chunks_y", best_align.chunks_y);
    rep.set("grid_w", gw);
    rep.set("grid_h", gh);
    rep.set("cell_px", cell_px);
    rep.set("rectified_w", meta.pano_w);
    rep.set("rectified_h", meta.pano_h);
    rep.set("alignment_score", best_align.alignment_score);
    rep.set("island_iou", best_align.iou_island);
    rep.set("residual_col_cells", best_align.residual_col_cells);
    rep.set("residual_row_cells", best_align.residual_row_cells);
    rep.set("east_coast_median_drift_north_cells", drift_north);
    rep.set("east_coast_median_drift_mid_plaza_cells", drift_mid_plaza);
    rep.set("east_coast_median_drift_south_cells", drift_south);
    rep.set("detected_trees", det_res.ok() ? static_cast<int>(det_res.value.objects.size()) : 0);
    rep.set("walkable_cells", walk_cells);
    rep.set("inland_building_cells", bldg_cells);
    rep.set("water_deep_cells", water_cells);
    rep.set("trunk_cells", trunk_cells);
    JsonValue sk = JsonValue::array();
    for (const auto& s : skipped_unbaked) sk.push_back(JsonValue(s));
    rep.set("skipped_unbaked_templates", std::move(sk));
    std::cout << rep.dump() << "\n";

    return (best_align.residual_col_cells == 0 && best_align.residual_row_cells == 0 &&
            best_align.iou_island >= 0.88)
               ? 0
               : 5;
}

} // namespace

int main(int argc, char** argv) {
    if (argc >= 4 && std::string(argv[1]) == "--verify-debug-tiles") {
        const std::filesystem::path tiles_dir = argv[2];
        const std::filesystem::path bpp_dir = argv[3];
        std::filesystem::path out_dir;
        bool retrack_cpp = false;
        for (int i = 4; i < argc; ++i) {
            if (std::string(argv[i]) == "--retrack") {
                retrack_cpp = true;
            } else if (out_dir.empty()) {
                out_dir = argv[i];
            }
        }
        return run_verify_debug_tiles(tiles_dir, bpp_dir, out_dir, retrack_cpp);
    }
    return petit::run_probe_cli(argc, argv);
}
