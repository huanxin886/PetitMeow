#include "nav_action_internal.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

#include "petit/nav/bpp_map_tuning_profile.hpp"
#include "petit/nav/flat_grid_stitch.hpp"
#include "petit/nav/homography_stitch.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/nav/pose_estimator.hpp"
#include "petit/nav/route_planner.hpp"
#include "petit/nav/spherical_stitch.hpp"
#include "petit/nav/voxel_detector.hpp"
#include "petit/png_loader.hpp"
#include "../task_internal.hpp"

namespace petit {

bool run_island_map_init(TaskContext& ctx) {
    return run_island_map_init(ctx, nav::IslandMapInitConfig{});
}

bool run_island_map_init(TaskContext& ctx, const nav::IslandMapInitConfig& cfg) {
    using namespace nav;
    using namespace nav::action_detail;
    PETIT_OP_ROUND(ctx);
    PETIT_OP_SPAN(common::OpCategory::Navigation, "island_map_init");
    if (!ctx.clock) {
        petit::detail::emit_err(ctx, "岛屿地图初始化失败：TaskContext 缺少时钟依赖");
        return false;
    }
    bpp::ScopedBppMapTuningProfile bpp_tuning_scope(ctx.resolver);
    const double t0 = ctx.clock->now_s();
    if (cfg.terrain_source == "b_only") {
        if (!cfg.effective_use_game_cache_terrain()) {
            petit::detail::emit_err(
                ctx, "纯 B 档建图已拦截：全局开关 AllowGameCacheRead 未开启，禁止读取游戏本地缓存地形");
            return false;
        }
        if (ctx.should_stop()) return false;
        const std::filesystem::path pi_root = resolve_pi_root(ctx, cfg.pi_root);
        petit::detail::emit_info(ctx, "开始岛屿地图初始化/重建（档位=B 纯游戏缓存）：直接解析 NVDB + BTID 地形……");
        BppTerrainProbe bpp_probe = probe_bpp_terrain(
            ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
            cfg.game_cache_cell_px, cfg.effective_use_game_cache_terrain(), /*ocr_uid=*/{}, cfg.package);
        if (!bpp_probe.available) {
            petit::detail::emit_err(ctx, "纯 B 档建图失败：未读到可用的 BPP 游戏缓存地形（" + bpp_probe.error + "）");
            return false;
        }
        if (bpp_probe.only_unbaked_templates || bpp::is_unbaked_template_fusion(bpp_probe.fusion)) {
            petit::detail::emit_err(ctx, "纯 B 档建图失败：仅检测到未烘焙矩形模板缓存，拒绝落盘为正式地形");
            return false;
        }
        const std::string planet_name =
            cfg.fallback_island_name.empty() ? std::string("island") : cfg.fallback_island_name;
        // 纯 B 建图必须落入独立身份目录（绑定 UID + navmesh + 网格尺寸，经哈希派生不暴露明文 UID），
        // 严禁按 UID 复用同账号已有 A/A+B 视觉岛目录，避免破坏既有视觉全景与树木对象。
        const std::string terrain_identity =
            "bpp_b_only_v1|" + bpp_probe.fusion.snapshot.uid + "|" +
            bpp_probe.fusion.snapshot.navmesh_path.filename().string() + "|" +
            std::to_string(bpp_probe.fusion.model.cols) + "x" +
            std::to_string(bpp_probe.fusion.model.rows);
        const std::string synth_hash = dhash64_to_hex(hash_target_key_fnv1a(terrain_identity));
        const std::string island_id = make_island_id(planet_name + "_terrain", synth_hash);
        auto dir_res = island_dir_path(pi_root, island_id);
        if (!dir_res.ok()) {
            petit::detail::emit_err(ctx, dir_res.error);
            return false;
        }
        if (has_visual_artifacts(dir_res.value)) {
            petit::detail::emit_err(
                ctx, "纯 B 建图终态保护拒绝覆盖已有视觉岛屿目录（含 pano_rect/objects），请改用 A+B 或 A 档");
            return false;
        }
        auto saved = bpp::save_terrain_only_island(
            dir_res.value, bpp_probe.fusion, island_id, planet_name, synth_hash, "terrain_source=b_only");
        if (!saved.ok()) {
            petit::detail::emit_err(ctx, "纯 B 档写盘失败：" + saved.error);
            return false;
        }
        const std::string opaque_tag = make_opaque_island_tag(island_id);
        petit::detail::emit_ok(ctx, "岛屿地图初始化完成：key=" + opaque_tag +
                                        "，档位=B（纯游戏缓存 208x144），B=" + bpp_source_summary(bpp_probe));
        return true;
    }
    if (!ctx.frames || !ctx.touch || !ctx.mapper) {
        petit::detail::emit_err(ctx, "岛屿地图初始化失败：TaskContext 缺少核心依赖");
        return false;
    }
    std::string sweep_mode = normalize_sweep_mode(cfg.sweep_mode);
    petit::detail::emit_info(ctx, "开始岛屿地图初始化/重建（模式=" + sweep_mode + "）：打开移动端大地图……");

    std::string phone_profile_name;
    if (!open_mobile_map(ctx, 1.35, &phone_profile_name)) {
        petit::detail::emit_err(ctx, "打开移动端大地图失败或已停止");
        return false;
    }
    MapOverlayGuard close_guard(ctx, true);

    bool use_pr54_flat_grid = false;
    if (sweep_mode == "flat_grid" && !(cfg.grid_cols == 1 && cfg.grid_rows == 1)) {
        // PR #54 Tier-A：开启「区域负荷显示」+ 放大至最大档 '+' + 西南角起步逐格扫图；
        // 若当前为无「区域负荷显示」开关的合成单测帧则无感退回 adaptive_ocean 以保持 100% 向后兼容。
        if (set_mobile_region_load_grid(ctx, true)) {
            use_pr54_flat_grid = true;
            petit::detail::emit_info(ctx, "已开启「区域负荷显示」，将地图放大至最大档（+）并从西南角逐格拼接……");
        } else {
            sweep_mode = "adaptive_ocean";
        }
    } else if (sweep_mode == "flat_grid") {
        sweep_mode = "fixed_grid";
    }

    if (use_pr54_flat_grid) {
        if (!ensure_max_map_zoom(ctx)) {
            (void)set_mobile_region_load_grid(ctx, false);
            petit::detail::emit_warn(ctx, "地图最大缩放阶段已中止");
            return false;
        }
    } else {
        if (!ensure_min_map_zoom(ctx, cfg.assume_min_zoom, cfg.manual_zoom_grace_s)) {
            petit::detail::emit_warn(ctx, "地图缩放阶段已中止");
            return false;
        }
    }

    CalibrationData calib{};
    if (!phone_profile_name.empty()) {
        // 仅采信手机菜单顶栏高置信昵称，避免 M 图 16px 半透明小字 OCR 错字污染后续重定位。
        calib.self_player_name = phone_profile_name;
    }
    sanitize_calibration(calib);
    auto sweep_res = use_pr54_flat_grid
                         ? nav::detail::capture_flat_grid_serpentine_tiles(
                               ctx, std::max(18, cfg.grid_cols), std::max(20, cfg.grid_rows),
                               calib.arrow_foot_offset_px, calib.self_player_name)
                         : ((sweep_mode == "fixed_grid")
                                ? nav::detail::capture_fixed_serpentine_tiles(
                                      ctx, cfg.grid_cols, cfg.grid_rows, cfg.overlap_ratio,
                                      calib.arrow_foot_offset_px, calib.self_player_name)
                                : nav::detail::capture_adaptive_ocean_tiles(
                                      ctx, cfg.grid_cols, cfg.grid_rows, cfg.overlap_ratio,
                                      calib.arrow_foot_offset_px, calib.self_player_name));
    if (use_pr54_flat_grid && !ctx.should_stop()) {
        (void)set_mobile_region_load_grid(ctx, false);
    }
    if (!sweep_res.ok()) {
        petit::detail::emit_err(ctx, "扫图失败：" + sweep_res.error);
        return false;
    }

    const Image& center_frame = sweep_res.value.center_frame;
    const std::string planet_name = ocr_planet_name(ctx, center_frame.view(), cfg.fallback_island_name);
    const std::string dhash_hex = dhash64_to_hex(compute_dhash64(center_frame.view()));
    const std::string fp_id = make_island_id(planet_name, dhash_hex);
    const std::filesystem::path pi_root = resolve_pi_root(ctx, cfg.pi_root);

    // 优先高通边缘/外观复用同岛既有目录（防换季/改建产生重复岛屿目录并丢失用户框选）。
    std::string island_id = fp_id;
    if (const auto reused = locate_cached_island(pi_root, {}, fp_id, center_frame.view(), 0.78, planet_name);
        reused.has_value()) {
        island_id = reused->first;
        PETIT_DBG_LOG(ctx, "[NAV_INIT] reuse_cached_island tiles=" +
                               std::to_string(sweep_res.value.tiles.size()));
    } else {
        PETIT_DBG_LOG(ctx, "[NAV_INIT] new_island_dir tiles=" +
                               std::to_string(sweep_res.value.tiles.size()) + " mode=" + sweep_mode);
    }
    auto dir_res = island_dir_path(pi_root, island_id);
    if (!dir_res.ok()) {
        petit::detail::emit_err(ctx, dir_res.error);
        return false;
    }
    const std::filesystem::path island_dir = dir_res.value;

    const std::string screen_ocr_uid = try_ocr_screen_uid(ctx, center_frame.view());
    if (cfg.save_debug_tiles) {
        save_scanned_debug_tiles(ctx, island_dir, sweep_res.value,
                                 use_pr54_flat_grid ? "flat_grid" : sweep_mode);
    } else {
        cleanup_stale_debug_tiles(island_dir, &ctx);
    }

    std::optional<PlayerArrowHit> center_arrow;
    {
        const auto loc = locate_player_adaptive(center_frame.view(), make_name_ocr_cb(ctx), make_full_ocr_cb(ctx),
                                                calib.self_player_name, planet_name, calib.arrow_foot_offset_px);
        // 严格拒收贴边 NameOnly / 无航向低置信命中，防止误将离屏名牌或底栏按钮写成初始锚点。
        if (loc.found && loc.player.tier == PlayerLocateTier::Arrow &&
            loc.player.yaw_known && loc.player.confidence >= 0.65) {
            center_arrow = loc.player;
            center_arrow->matched_name.clear();
        }
    }

    // 扫图与中心定位完成后立刻关闭地图浮层，再执行离线拼接、对象检测与多速度平地标定。
    close_guard.close_now();

    // B 侧缓存先探测：受全局 AllowGameCacheRead 硬上限约束，未开启时绝不触碰游戏本地缓存。
    BppTerrainProbe bpp_probe = probe_bpp_terrain(
        ctx, pi_root, cfg.game_cache_root, cfg.game_cache_scene, cfg.game_cache_map_id,
        cfg.game_cache_cell_px, cfg.effective_use_game_cache_terrain(), screen_ocr_uid, cfg.package);
    PETIT_DBG_LOG(ctx, "[NAV_INIT] bpp_probe available=" + std::to_string(bpp_probe.available ? 1 : 0) +
                           " flat_grid=" + std::to_string(use_pr54_flat_grid ? 1 : 0));

    bool used_spherical = false;
    MapGridProjection grid_projection{};
    ChunkGridRectifyResult chunk_rect{};
    Image unrect_flat_pano;
    Image unrect_flat_valid;
    Result<StitchResult> stitch_res = Result<StitchResult>::failure("未初始化拼接");
    if (use_pr54_flat_grid) {
        FlatGridStitchConfig fcfg{};
        fcfg.apply_safe_crop = true;
        fcfg.rectify_chunk_grid = true;
        // BPP 缓存可用时跳过此处整图 rectify_pano_by_chunk_grid（保留前置梯形畸变矫正），
        // 交由下方 try_align_and_rectify_flat_pano_to_bpp 单次无损对齐；若对齐意外失败再按需补跑。
        fcfg.skip_final_chunk_rectify = bpp_probe.available;
        fcfg.repair_black_holes = true;
        fcfg.default_tile_size_px = cfg.tile_size_px;
        fcfg.nominal_step_x_px = sweep_res.value.nominal_step_x_px;
        fcfg.nominal_step_y_px = sweep_res.value.nominal_step_y_px;
        fcfg.serpentine_sweep = sweep_res.value.serpentine_sweep;
        auto flat_res = stitch_flat_grid_rows(sweep_res.value.tiles, fcfg);
        if (flat_res.ok()) {
            grid_projection = flat_res.value.grid_projection;
            chunk_rect = std::move(flat_res.value.chunk_grid);
            unrect_flat_pano = std::move(flat_res.value.unrectified_pano_bgr);
            unrect_flat_valid = std::move(flat_res.value.unrectified_valid_mask);
            stitch_res = Result<StitchResult>::success(std::move(flat_res.value.stitch));
        } else {
            stitch_res = Result<StitchResult>::failure(flat_res.error);
        }
    } else {
        stitch_res = nav::detail::stitch_island_tiles_with_retry(
            sweep_res.value.tiles, cfg.overlap_ratio, cfg.top_inset_ratio, cfg.use_spherical_unwarp, &used_spherical);
    }
    if (!stitch_res.ok()) {
        petit::detail::emit_err(ctx, "全景拼接失败（已拒绝覆盖旧缓存，档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "）：" + stitch_res.error);
        if (write_terrain_only_fallback(ctx, island_dir, island_id, planet_name, dhash_hex,
                                        bpp_probe, "视觉拼接失败: " + stitch_res.error)) {
            return true;
        }
        return false;
    }
    warn_bpp_unavailable(ctx, bpp_probe, bpp::RebuildTier::A);

    IslandMeta meta{};
    meta.island_id = island_id;
    meta.display_name = planet_name;
    meta.center_dhash = dhash_hex;
    meta.tile_size_px = (use_pr54_flat_grid && chunk_rect.grid_detected && chunk_rect.tile_size_px > 2.0)
                            ? chunk_rect.tile_size_px
                            : cfg.tile_size_px;
    meta.origin_px_x = 0.0;
    meta.origin_px_y = 0.0;
    meta.pano_w = stitch_res.value.panorama_bgr.width();
    meta.pano_h = stitch_res.value.panorama_bgr.height();
    meta.use_spherical_unwarp = use_pr54_flat_grid ? false : used_spherical;
    meta.flat_max_zoom = use_pr54_flat_grid;
    meta.grid_projection = grid_projection;
    const bool direct_chunk_aligned =
        use_pr54_flat_grid && bpp_probe.available && !unrect_flat_pano.empty() &&
        try_align_and_rectify_flat_pano_to_bpp(ctx, unrect_flat_pano.view(), unrect_flat_valid.view(),
                                               bpp_probe, meta, stitch_res.value.panorama_bgr, chunk_rect, 16);
    if (!direct_chunk_aligned) {
        if (use_pr54_flat_grid && bpp_probe.available && !chunk_rect.grid_detected && !unrect_flat_pano.empty()) {
            chunk_rect = rectify_pano_by_chunk_grid(unrect_flat_pano.view(), cfg.tile_size_px);
            stitch_res.value.panorama_bgr = std::move(chunk_rect.rectified_bgr);
            if (chunk_rect.grid_detected && chunk_rect.tile_size_px > 2.0) {
                meta.tile_size_px = chunk_rect.tile_size_px;
            }
            meta.pano_w = stitch_res.value.panorama_bgr.width();
            meta.pano_h = stitch_res.value.panorama_bgr.height();
        }
        if (apply_bpp_pano_mapping(ctx, stitch_res.value.panorama_bgr.view(), bpp_probe, meta,
                                   use_pr54_flat_grid ? &chunk_rect : nullptr)) {
            frame_pano_to_grid_box(stitch_res.value.panorama_bgr, meta, bpp_probe, &chunk_rect.grid_line_mask);
        }
    }
    if (!bpp_probe.available) {
        meta.grid_w = std::max(1, static_cast<int>(std::ceil(meta.pano_w / meta.tile_size_px)));
        meta.grid_h = std::max(1, static_cast<int>(std::ceil(meta.pano_h / meta.tile_size_px)));
    }
    meta.h_rect = default_mobile_map_homography(center_frame.width(), center_frame.height(), cfg.top_inset_ratio);
    meta.updated_at = current_epoch_sec();

    // 将单帧屏幕像素中心玩家位姿统一投影配准到刚建好的全景画布坐标系，再供标定与 minimap_state 使用；
    // 若角色位于南岸/赶海浅滩导致 center_frame 漏检（落在底部栏画外），自动回退使用扫图瓦片中检出的最佳玩家帧。
    if (center_arrow.has_value()) {
        center_arrow = project_map_hit_to_pano_px(
            center_frame.view(), *center_arrow, stitch_res.value.panorama_bgr.view(), meta);
    }
    if (!center_arrow && sweep_res.value.player_tile_idx.has_value() && sweep_res.value.player_tile_hit.has_value() &&
        *sweep_res.value.player_tile_idx < sweep_res.value.tiles.size() &&
        sweep_res.value.player_tile_hit->tier == PlayerLocateTier::Arrow &&
        sweep_res.value.player_tile_hit->yaw_known &&
        sweep_res.value.player_tile_hit->confidence >= 0.65) {
        const Image& pframe = sweep_res.value.tiles[*sweep_res.value.player_tile_idx].bgr;
        PlayerArrowHit phit = *sweep_res.value.player_tile_hit;
        phit.matched_name.clear();
        center_arrow = project_map_hit_to_pano_px(
            pframe.view(), phit, stitch_res.value.panorama_bgr.view(), meta);
    }

    ClassicalDetectorConfig det_cfg{};
    if (!chunk_rect.grid_line_mask.empty()) {
        det_cfg.grid_line_exclusion = std::move(chunk_rect.grid_line_mask);
    }
    const auto detector = make_voxel_object_detector(resolve_optional_voxel_model(ctx.resolver), nullptr, std::move(det_cfg));
    auto det_res = detector.detect(stitch_res.value.panorama_bgr.view(), meta);
    if (!det_res.ok()) {
        petit::detail::emit_err(ctx, "体素对象检测失败（档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "）：" + det_res.error);
        if (write_terrain_only_fallback(ctx, island_dir, island_id, planet_name, dhash_hex,
                                        bpp_probe, "视觉对象检测失败: " + det_res.error)) {
            return true;
        }
        return false;
    }

    auto objects = std::move(det_res.value.objects);
    const bool bpp_can_carry_visual = bpp_probe.available &&
                                      !bpp_probe.only_unbaked_templates &&
                                      !bpp::is_unbaked_template_fusion(bpp_probe.fusion) &&
                                      meta.pano_w >= 64 && meta.pano_h >= 64;
    if (is_degenerate_island_cache(meta, objects, stitch_res.value.stitched_count) &&
        !bpp_can_carry_visual) {
        const std::string reason = "视觉检测退化（零树木或异常尺寸）";
        petit::detail::emit_err(ctx, "检测到退化单帧残图（零树木或异常尺寸，档位=" +
                                         std::string(bpp::rebuild_tier_name(
                                             bpp::resolve_rebuild_tier(false, bpp_probe.available))) +
                                         "），已拒绝覆盖岛屿缓存");
        if (write_terrain_only_fallback(ctx, island_dir, island_id, planet_name, dhash_hex,
                                        bpp_probe, reason)) {
            return true;
        }
        return false;
    }

    const auto tier = bpp::resolve_rebuild_tier(true, bpp_probe.available);
    fill_bpp_meta(meta, bpp_probe, tier);
    if (meta.bpp_used && !calib.speed_calibrated) {
        // BPP 网格固定 0.6 m/cell：先注入实抓稳态物理速度与转镜斜率初值，避免自动标定跳过时跌回 1.30 格/s。
        apply_bpp_metric_defaults(calib);
    }
    WeightedTraversableGrid wgrid(choose_base_grid(bpp_probe, det_res.value.grid, tier));
    int tree_count = 0;
    int fruit_count = 0;
    for (auto& obj : objects) {
        if (obj.species == "fruit" || obj.species == "plain") {
            ++tree_count;
            if (obj.species == "fruit") ++fruit_count;
            if (const auto spot = select_approach_xy(wgrid, obj); spot.has_value()) {
                obj.approach_x = spot->x;
                obj.approach_y = spot->y;
                obj.face_yaw_deg = spot->face_yaw_deg;
            }
        }
    }
    // 落盘前融合分类 EDT 房屋/树木安全势场，确保 soft_cost.bin 不再是全零占位。
    wgrid.refresh_soft_buffer();
    wgrid.apply_classified_obstacle_clearance(objects);

    if ((cfg.run_auto_calibration || (use_pr54_flat_grid && !center_arrow.has_value())) && !ctx.should_stop()) {
        if (!center_arrow.has_value()) {
            // 若全图瓦片均未命中高置信玩家箭头（如角色在东/南岸边缘），主动重探一次大地图（先宽后放大）再锚定或标定。
            Pose2D pred{};
            pred.x = static_cast<double>(meta.grid_w) * 0.5;
            pred.y = static_cast<double>(meta.grid_h) * 0.5;
            std::string rp_name;
            const auto reprobe = reprobe_player_on_map(
                ctx, meta, pred, calib, cfg.assume_min_zoom, cfg.manual_zoom_grace_s, nullptr,
                stitch_res.value.panorama_bgr.view(), &rp_name);
            if (!rp_name.empty()) calib.self_player_name = rp_name;
            if (reprobe.has_value()) {
                center_arrow = reprobe;
            }
        }
        if (cfg.run_auto_calibration && center_arrow.has_value()) {
            nav::detail::run_multi_speed_flat_calibration(ctx, wgrid, meta, objects, *center_arrow, calib,
                                                          cfg.assume_min_zoom, cfg.manual_zoom_grace_s,
                                                          stitch_res.value.panorama_bgr.view());
        }
    }
    sanitize_calibration(calib);

    UserMapOverrides ov{};
    ov.schema_version = 1;
    ov.revision = 1;
    ov.island_id = island_id;
    ov.zone_mode = "include_only_if_nonempty";
    if (cfg.preserve_overrides) {
        UserMapOverrides prev_ov{};
        bool prev_ov_corrupt = false;
        const bool old_edits_exist = has_protected_user_overrides(island_dir, &prev_ov, &prev_ov_corrupt);
        if (prev_ov_corrupt) {
            petit::detail::emit_err(
                ctx, "旧 user_overrides.json 损坏或无法核验，已拒绝覆盖旧缓存以防清空用户编辑");
            return false;
        }
        if (old_edits_exist) {
            const auto prev_meta_for_ov = load_island_meta(island_dir / "pano_meta.json");
            if (!prev_meta_for_ov.ok()) {
                petit::detail::emit_err(
                    ctx, "旧 pano_meta.json 缺失或损坏，无法核验既有用户框选坐标系，已拒绝覆盖旧缓存");
                return false;
            }
            if (!are_override_frames_compatible(prev_meta_for_ov.value, meta)) {
                petit::detail::emit_err(
                    ctx, "本次重建网格/坐标系与旧缓存不兼容且存在非空用户框选/排除，已保留原缓存未覆盖");
                return false;
            }
            ov = std::move(prev_ov);
            ov.island_id = island_id;
        } else if (prev_ov.revision > 0) {
            // 空配置岛屿允许跨尺寸/原点自由重建，但延续 revision 不回退。
            ov.revision = prev_ov.revision;
        }
    }

    auto sc = save_calibration(island_dir / "calibration.json", calib);
    auto su = save_user_overrides(island_dir / "user_overrides.json", ov);
    if (!sc.ok() || !su.ok()) {
        petit::detail::emit_err(ctx, "写入岛屿标定/用户配置失败");
        return false;
    }
    auto committed = commit_visual_island_generation(
        island_dir, stitch_res.value.panorama_bgr.view(), center_frame.view(), meta,
        wgrid.data(), objects, bpp_probe, &ctx);
    if (!committed.ok()) {
        petit::detail::emit_err(ctx, "原子提交岛屿缓存代次失败：" + committed.error);
        return false;
    }

    MinimapStateSnapshot snap{};
    snap.island_id = island_id;
    snap.revision = ov.revision;
    snap.targets_total = tree_count;
    snap.targets_done = 0;
    snap.pano_w = meta.pano_w;
    snap.pano_h = meta.pano_h;
    snap.pano_updated_at = meta.updated_at;
    snap.phase = "ready";
    snap.status = "ready";
    snap.updated_at_ms = current_epoch_ms();
    if (center_arrow.has_value()) {
        const Vec2d pt = meta.px_to_tile(center_arrow->foot_px.x, center_arrow->foot_px.y);
        snap.player_x = pt.x;
        snap.player_y = pt.y;
        snap.player_yaw_deg = center_arrow->yaw_deg;
    }
    (void)save_minimap_state(island_dir / "minimap_state.json", snap);

    // 收尾强保障：无论标定是否迁址重开过地图，退出前都确认残留手机菜单已彻底关闭回到 3D 主世界。
    if (!ctx.should_stop()) {
        (void)petit::detail::close_phone_menu(ctx);
    }

    const std::string opaque_tag = make_opaque_island_tag(island_id);
    const double elapsed = std::max(1e-3, ctx.clock->now_s() - t0);
    emit_nav_metric(ctx, opaque_tag, ov.revision, tree_count, 0,
                    static_cast<int>(ov.include_zones.size() + ov.exclude_zones.size()),
                    0.15, 1, static_cast<double>(stitch_res.value.stitched_count) / elapsed);
    petit::detail::emit_ok(ctx, "岛屿地图初始化完成：key=" + opaque_tag +
                                    "，档位=" + meta.rebuild_tier +
                                    "，网格 " + std::to_string(sweep_res.value.eff_rows) + "x" +
                                    std::to_string(sweep_res.value.eff_cols) +
                                    "，尺寸 " + std::to_string(meta.pano_w) + "x" + std::to_string(meta.pano_h) +
                                    "，树木 " + std::to_string(tree_count) + "（果树 " +
                                    std::to_string(fruit_count) + "），平均 NCC=" +
                                    std::to_string(stitch_res.value.mean_pair_ncc) +
                                    "，B=" + bpp_source_summary(bpp_probe));
    return true;
}

} // namespace petit
