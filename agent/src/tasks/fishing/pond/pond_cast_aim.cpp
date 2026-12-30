#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <string>
#include <vector>

namespace petit::pond_internal {

namespace {

double angle_rad_to_screen_deg(double angle_rad) noexcept {
    double deg = (angle_rad + std::numbers::pi * 0.5) * (180.0 / std::numbers::pi);
    while (deg > 180.0) deg -= 360.0;
    while (deg < -180.0) deg += 360.0;
    return deg;
}

} // namespace

std::vector<FishShadow> PondPatrolSession::detect_live_aim_fish(PondAimAttemptCtx& ac,
                                                                const ImageView& fv) {
    if (ctx.should_stop() || elapsed(ctx, deadline) ||
        !frame_geometry_ok(ctx, fv, geometry, safe) ||
        !route_frame_changed(ac.last_live_frame.view(), fv)) {
        return {};
    }
    auto& confirmed_scene = ac.cc.confirmed_scene;
    const auto& confirmed_route = ac.cc.confirmed_route;
    ac.prev_live_frame = std::move(ac.last_live_frame);
    ac.last_live_frame = Image::from_view(fv);

    // Run 24 Aim-1：进入瞄准前刚完成 confirmed_scene 分割，首帧优先直接复用 confirmed_scene；
    // 仅当尚未建立 live_aim_scene 且经高位过滤/目标匹配后仍未命中时，按需触发单次 segment_frame 刷新掩膜。
    const bool have_live_scene =
        ac.aim_live.has_live_aim_scene && pond_scene_water_valid(ac.live_aim_scene);
    const detail::PondSceneSegment* active_live_scene =
        have_live_scene ? &ac.live_aim_scene : &confirmed_scene;
    ImageView live_route_mask{};
    std::vector<FishShadow> fresh_fish;
    std::optional<FishShadow> same;
    const double live_min_fish_cy_720 =
        (cfg.route_material == "white_line" && tuning.wl_min_fish_cy_720 > 0.0)
            ? tuning.wl_min_fish_cy_720
            : 0.0;

    auto detect_and_match_in_scene = [&](const detail::PondSceneSegment& sc) {
        live_route_mask = sc.white_line_mask.empty() ? ImageView{} : sc.white_line_mask.view();
        const auto raw = pond_scene_water_valid(sc)
                             ? pond_fish(ctx, cfg, fv, sc, confirmed_route.feet,
                                         live_route_mask, /*confirming=*/true, /*live_aiming=*/true)
                             : std::vector<FishShadow>{};
        fresh_fish.clear();
        fresh_fish.reserve(raw.size());
        const double live_scale = ctx.mapper->scale();
        for (const auto& f : raw) {
            if (!is_pond_live_aim_fish_cy_plausible(f.cy, live_scale, live_min_fish_cy_720)) continue;
            fresh_fish.push_back(f);
        }
        // Shift Left 进瞄首帧平移重标定 vs 跟踪态防跳锁解耦：
        // - 首帧尚未建立 live 时保留 220/240px 重标定窗且不按平移前脚位强裁；
        // - 一旦建立 live 后收紧至 75/95px + 可达门控防跨鱼劫持。
        const double live_radius = (ac.aim_live.saw_live_fish ? 95.0 : 220.0) * live_scale;
        same = match_pond_fish_for_confirm(
            ac.tracked, fresh_fish, live_radius, cfg.fishing.target_quality);
        if (!same && !fresh_fish.empty()) {
            const FishShadow* nearest = nullptr;
            double best_d = (ac.aim_live.saw_live_fish ? 95.0 : 185.0) * live_scale;
            for (const auto& f : fresh_fish) {
                if (f.is_gold != ac.tracked.is_gold) continue;
                const double d = distance(center(f), center(ac.tracked));
                if (d <= best_d) {
                    best_d = d;
                    nearest = &f;
                }
            }
            if (!nearest && cfg.route_material == "white_line") {
                double best_alt_d = (ac.aim_live.saw_live_fish ? 75.0 : 240.0) * live_scale;
                const double tracked_feet_d = distance(center(ac.tracked), confirmed_route.feet);
                for (const auto& f : fresh_fish) {
                    if (is_gold_only_quality(cfg.fishing.target_quality) && !f.is_gold) continue;
                    if (ac.aim_live.saw_live_fish &&
                        !wl_fish_reachable_effective(
                            f, confirmed_route.feet, live_scale, sc, live_route_mask)) {
                        continue;
                    }
                    if (ac.aim_live.saw_live_fish &&
                        distance(center(f), confirmed_route.feet) > tracked_feet_d + 35.0 * live_scale) {
                        continue;
                    }
                    const double d = distance(center(f), center(ac.tracked));
                    if (d <= best_alt_d) {
                        best_alt_d = d;
                        nearest = &f;
                    }
                }
            }
            if (nearest) same = *nearest;
        }
    };

    detect_and_match_in_scene(*active_live_scene);
    if (!have_live_scene && !ac.aim_live.tried_live_resegment && (!same.has_value() || fresh_fish.empty())) {
        ac.aim_live.tried_live_resegment = true;
        ac.live_aim_scene = segment_frame(fv);
        ac.aim_live.has_live_aim_scene = pond_scene_water_valid(ac.live_aim_scene);
        if (ac.aim_live.has_live_aim_scene) {
            active_live_scene = &ac.live_aim_scene;
            detect_and_match_in_scene(ac.live_aim_scene);
        }
    }
    const detail::PondSceneSegment& fresh_scene = *active_live_scene;
    if (!same) {
        if (!ac.aim_live.live_miss_logged) {
            ac.aim_live.live_miss_logged = true;
            PETIT_DBG_LOG(ctx, "[鱼塘live空] fresh_n=" + std::to_string(fresh_fish.size()) +
                                   " water_ok=" + std::to_string(pond_scene_water_valid(fresh_scene) ? 1 : 0) +
                                   " tracked=(" + std::to_string(ac.tracked.cx) + "," +
                                   std::to_string(ac.tracked.cy) + ")");
        }
        return {};
    }
    const double now_live_s = ctx.clock->now_s();
    const double cur_scale = ctx.mapper->scale();
    const double match_d_720 =
        distance(center(*same), center(ac.tracked)) / std::max(0.25, cur_scale);
    // 首帧平移重标定允许 <=220px 切入平移后坐标系并置 saw_live_fish=true；建立 live 后保持 <=115px 防白圈遮挡跳锁。
    const double commit_max_d_720 = ac.aim_live.saw_live_fish ? 115.0 : 220.0;
    if (match_d_720 <= commit_max_d_720) {
        ac.tracked = *same;
        ac.aim_live.saw_live_fish = true;
        ac.aim_live.last_live_fish_t = now_live_s;
        ac.confirmed_fish_t = now_live_s;
    }
    std::vector<FishShadow> ordered;
    ordered.reserve(fresh_fish.size());
    ordered.push_back(*same);
    for (const auto& f : fresh_fish) {
        if (f.cx == same->cx && f.cy == same->cy && f.is_gold == same->is_gold) continue;
        if (!wl_fish_reachable_effective(
                f, confirmed_route.feet, cur_scale, fresh_scene, live_route_mask)) {
            continue;
        }
        if (fail_skip_zone.contains(center(f), f.is_gold, now_live_s, cur_scale)) continue;
        ordered.push_back(f);
    }
    return ordered;
}

bool PondPatrolSession::authorize_pond_aim_release(PondAimAttemptCtx& ac,
                                                   const ImageView& fv,
                                                   Point bobber) {
    if (ctx.should_stop() || elapsed(ctx, deadline) ||
        !frame_geometry_ok(ctx, fv, geometry, safe)) {
        return false;
    }
    const auto& confirmed_scene = ac.cc.confirmed_scene;
    const auto& confirmed_route = ac.cc.confirmed_route;
    auto bobber_in_water_nbhd = [&](const detail::PondSceneSegment& sc) -> bool {
        if (!pond_scene_water_valid(sc) || !mask_at(sc.hud_valid.view(), sc.size, bobber)) {
            return false;
        }
        if (mask_at(sc.water.mask_small.view(), sc.size, bobber)) {
            return true;
        }
        const int r = std::max(4, static_cast<int>(std::lround(12.0 * ctx.mapper->scale())));
        const Point offs[] = {{r, 0}, {-r, 0}, {0, r}, {0, -r}};
        for (const auto& o : offs) {
            const Point p{std::clamp(bobber.x + o.x, 0, sc.size.width - 1),
                          std::clamp(bobber.y + o.y, 0, sc.size.height - 1)};
            if (mask_at(sc.water.mask_small.view(), sc.size, p)) return true;
        }
        return false;
    };
    detail::PondSceneSegment owned_auth_scene{};
    const detail::PondSceneSegment& base_auth_scene =
        (ac.aim_live.has_live_aim_scene && pond_scene_water_valid(ac.live_aim_scene))
            ? ac.live_aim_scene
            : confirmed_scene;
    bool bobber_on_live_water =
        pond_scene_water_valid(base_auth_scene) && bobber_in_water_nbhd(base_auth_scene);
    if (!bobber_on_live_water) {
        owned_auth_scene = segment_frame(fv);
        bobber_on_live_water = bobber_in_water_nbhd(owned_auth_scene);
    }
    const detail::PondSceneSegment& fresh_scene =
        !owned_auth_scene.water.mask_small.empty() ? owned_auth_scene : base_auth_scene;
    const ImageView auth_route_mask = fresh_scene.white_line_mask.empty()
                                          ? ImageView{}
                                          : fresh_scene.white_line_mask.view();
    if (!bobber_on_live_water) {
        PETIT_DBG_LOG(ctx, "[鱼塘放行拒收] unsafe_target bob=(" +
                               std::to_string(bobber.x) + "," + std::to_string(bobber.y) + ")");
        return false;
    }
    // 实线白圈命中鱼头/鱼尾时放宽至 82px，优先跑 320x320 浮标局部裁窗检鱼，无命中再回退全图 pond_fish。
    const double auth_tol = 82.0 * ctx.mapper->scale();
    std::vector<FishShadow> fresh_fish;
    if (cfg.fishing.use_onnx && ctx.coastal_ai && ctx.coastal_ai->fish.ready() &&
        pond_scene_water_valid(fresh_scene)) {
        LocalFishCropFilterOptions auth_fopts{};
        auth_fopts.min_y_720 = 0.0;
        auth_fopts.max_y_720 = 720.0;
        auth_fopts.conf_fish = 0.20;
        auth_fopts.conf_gold = 0.22;
        auth_fopts.pond_circular_joystick = true;
        const auto local_fn = make_water_mask_local_fish_detect_fn(
            *ctx.mapper, fresh_scene.water.mask_small.view(), &ctx.coastal_ai->fish,
            cfg.fishing.target_quality, {}, 28.0, auth_fopts);
        const int half_crop = std::max(120, static_cast<int>(std::lround(160.0 * ctx.mapper->scale())));
        const int ax0 = std::clamp(bobber.x - half_crop, 0, std::max(0, fv.width() - 1));
        const int ay0 = std::clamp(bobber.y - half_crop, 0, std::max(0, fv.height() - 1));
        const int ax1 = std::clamp(bobber.x + half_crop, ax0 + 1, fv.width());
        const int ay1 = std::clamp(bobber.y + half_crop, ay0 + 1, fv.height());
        fresh_fish = local_fn(fv, Rect{ax0, ay0, ax1 - ax0, ay1 - ay0});
    }
    if (fresh_fish.empty()) {
        fresh_fish = pond_fish(
            ctx, cfg, fv, fresh_scene, confirmed_route.feet,
            auth_route_mask, /*confirming=*/true, /*live_aiming=*/true);
    }
    std::optional<FishShadow> same;
    bool same_within_auth_tol = false;
    if (!fresh_fish.empty()) {
        const FishShadow* hit_any = nullptr;
        double best_bob_d = auth_tol;
        for (const auto& f : fresh_fish) {
            if (is_gold_only_quality(cfg.fishing.target_quality) && !f.is_gold) continue;
            const double d = distance(center(f), bobber);
            if (d <= best_bob_d) {
                best_bob_d = d;
                hit_any = &f;
            }
        }
        if (hit_any) {
            same = *hit_any;
            same_within_auth_tol = true;
        }
    }
    if (!same) {
        same = match_pond_fish_for_confirm(
            ac.tracked, fresh_fish, (ac.aim_live.saw_live_fish ? 95.0 : 140.0) * ctx.mapper->scale(),
            cfg.fishing.target_quality);
    }
    // detect_live_aim_fish 已在同一帧 fv 校验帧变并覆写 last_live_frame，需同时对照 O(1) 移存的 prev_live_frame，
    // 避免偶发帧内容近似 pre_aim_frame（如暗夜静水或交替帧）时把刚通过实时帧变校验的真帧误判为停帧拒放。
    const bool frame_ok = ac.aim_live.release_verified ||
                          route_frame_changed(ac.pre_aim_frame.view(), fv) ||
                          route_frame_changed(ac.last_live_frame.view(), fv) ||
                          (!ac.prev_live_frame.empty() &&
                           route_frame_changed(ac.prev_live_frame.view(), fv));
    const double now_auth_s = ctx.clock->now_s();
    const double tracked_bob_d = distance(center(ac.tracked), bobber);
    const double same_bob_d = same ? distance(center(*same), bobber) : tracked_bob_d;
    const double bob_d = resolve_pond_occluded_auth_dist(
        same_within_auth_tol, same.has_value(), same_bob_d, ac.aim_live.saw_live_fish, tracked_bob_d);
    const bool fresh_enough =
        (ac.aim_live.saw_live_fish && (now_auth_s - ac.aim_live.last_live_fish_t) <= 2.2) ||
        (!ac.aim_live.saw_live_fish && (now_auth_s - ac.confirmed_fish_t) <= 3.5);
    if (same && bob_d <= auth_tol) {
        ac.tracked = *same;
        ac.aim_live.saw_live_fish = true;
        ac.aim_live.last_live_fish_t = now_auth_s;
        ac.confirmed_fish_t = now_auth_s;
        ac.aim_live.release_verified = frame_ok;
    } else {
        // 遮挡放行容差收紧至 125/115px；严禁在已切入缩放瞄准态后回退比对巡逻视角 initial_locked_pt（Run 78 坐标系隔离）。
        const double occluded_tol =
            cfg.fishing.use_onnx
                ? ((is_gold_only_quality(cfg.fishing.target_quality) ? 115.0 : 125.0) * ctx.mapper->scale())
                : auth_tol;
        ac.aim_live.release_verified = frame_ok && fresh_enough && bob_d <= occluded_tol;
    }
    if (!ac.aim_live.release_verified) {
        PETIT_DBG_LOG(ctx, "[鱼塘放行拒收] same=" + std::to_string(same ? 1 : 0) +
                               " d=" + std::to_string(static_cast<int>(std::lround(bob_d))) +
                               " frame_ok=" + std::to_string(frame_ok ? 1 : 0) +
                               " saw_live=" + std::to_string(ac.aim_live.saw_live_fish ? 1 : 0) +
                               " age_ms=" + std::to_string(static_cast<int>(std::lround((now_auth_s - ac.confirmed_fish_t) * 1000.0))));
    }
    return ac.aim_live.release_verified;
}

bool PondPatrolSession::reacquire_fish_after_align(PondAimAttemptCtx& ac,
                                                   bool force_resegment,
                                                   bool resegment_on_retry,
                                                   bool relax_opp_dx,
                                                   bool* out_saw_any_raw_fish) {
    if (out_saw_any_raw_fish != nullptr) {
        *out_saw_any_raw_fish = false;
    }
    auto& confirmed_scene = ac.cc.confirmed_scene;
    auto& confirmed_route = ac.cc.confirmed_route;
    auto& confirmed_fish = ac.cc.confirmed_fish;
    bool did_resegment = false;
    Image last_post_img;

    auto try_match_post_fish = [&](const std::vector<FishShadow>& post_fish_raw,
                                   bool is_full_scan,
                                   bool allow_switch_nearest) -> bool {
        if (!post_fish_raw.empty() && out_saw_any_raw_fish != nullptr) {
            *out_saw_any_raw_fish = true;
        }
        std::vector<FishShadow> post_fish;
        post_fish.reserve(post_fish_raw.size());
        const double re_scale = ctx.mapper->scale();
        const double re_s_safe = std::max(0.25, re_scale);
        const double opp_limit_720 =
            relax_opp_dx
                ? std::max(hot_tuning.opposite_side_max_dx_720 + 25.0, 50.0)
                : hot_tuning.opposite_side_max_dx_720;
        for (const auto& f : post_fish_raw) {
            if (cfg.route_material == "white_line" && cfg.auto_lock_pitch &&
                locked_water_side != 0) {
                const double opp_dx_720 =
                    -static_cast<double>(f.cx - confirmed_route.feet.x) *
                    static_cast<double>(locked_water_side) / re_s_safe;
                if (opp_dx_720 > opp_limit_720) continue;
            }
            if (wl_fish_reachable_effective(
                    f, confirmed_route.feet, re_scale, confirmed_scene, confirmed_route.mask.view())) {
                post_fish.push_back(f);
            }
        }
        if (post_fish.empty()) {
            return false;
        }
        // 仅全图复扫时整表更新 confirmed_fish；局部 360x360 裁窗不得抹除同屏其余多条鱼影。
        if (is_full_scan) {
            confirmed_fish = post_fish;
        }
        // Run 35：白线模式预对准仅原地转向不转镜头，收紧同鱼重匹配半径 240->135px。
        const double re_r = (cfg.route_material == "white_line" ? 135.0 : 160.0) * re_scale;
        auto rematched = match_pond_fish_for_confirm(
            ac.tracked, post_fish, re_r, cfg.fishing.target_quality);
        if (!rematched) {
            const FishShadow* nearest = nullptr;
            double best_d = re_r;
            for (const auto& f : post_fish) {
                const double d = distance(center(f), center(ac.tracked));
                if (d < best_d) {
                    best_d = d;
                    nearest = &f;
                }
            }
            if (nearest) rematched = *nearest;
        }
        if (rematched) {
            const Point old_pt = center(ac.tracked);
            ac.tracked = *rematched;
            ac.initial_locked_pt = center(ac.tracked);
            ac.confirmed_fish_t = ctx.clock->now_s();
            ac.initial_locked_t = ac.confirmed_fish_t;
            detail::emit_info(
                ctx, "预对准后刷新鱼影坐标 (" + std::to_string(old_pt.x) + "," +
                         std::to_string(old_pt.y) + ")->(" + std::to_string(ac.tracked.cx) +
                         "," + std::to_string(ac.tracked.cy) + ")");
            return true;
        }
        if (!is_full_scan || !allow_switch_nearest) {
            return false;
        }
        const double sw_now_s = ctx.clock->now_s();
        fail_skip_zone.prune(sw_now_s);
        const bool sw_gold_prio = is_gold_priority_quality(cfg.fishing.target_quality);
        const bool sw_gold_only = is_gold_only_quality(cfg.fishing.target_quality);
        const FishShadow* switched = nullptr;
        double best_feet_d = 1e18;
        for (const auto& f : post_fish) {
            if (sw_gold_only && !f.is_gold) continue;
            if (cfg.route_material == "white_line" && !f.is_gold &&
                fish_score_pct(f) < tuning.confirm_min_score) {
                continue;
            }
            const Point fpt = center(f);
            if (fail_skip_zone.contains(fpt, f.is_gold, sw_now_s, re_scale)) continue;
            if (!is_safe_target(confirmed_scene, *ctx.mapper, confirmed_route.feet,
                                fpt, confirmed_route.mask.view(), 0.0, &nav_profile)) {
                continue;
            }
            if (cfg.route_material == "white_line" &&
                !is_pond_reacquire_switch_outside_inner_blind(fpt, confirmed_route.feet, re_scale)) {
                continue;
            }
            const double sw_dx_720 =
                static_cast<double>(fpt.x - confirmed_route.feet.x) / re_s_safe;
            const double sw_dy_720 =
                static_cast<double>(fpt.y - confirmed_route.feet.y) / re_s_safe;
            const double fd =
                (cfg.route_material == "white_line")
                    ? std::abs(estimate_pond_ground_dist_720(sw_dx_720, sw_dy_720) - 190.0)
                    : distance(fpt, confirmed_route.feet);
            if (switched == nullptr ||
                (sw_gold_prio && f.is_gold != switched->is_gold && f.is_gold) ||
                ((!sw_gold_prio || f.is_gold == switched->is_gold) && fd < best_feet_d)) {
                switched = &f;
                best_feet_d = fd;
            }
        }
        if (switched != nullptr) {
            const Point old_pt = center(ac.tracked);
            ac.tracked = *switched;
            ac.initial_locked_pt = center(ac.tracked);
            ac.confirmed_fish_t = sw_now_s;
            ac.initial_locked_t = sw_now_s;
            detail::emit_info(
                ctx, "预对准后原鱼影失联，切换同帧可达鱼影 (" + std::to_string(old_pt.x) + "," +
                         std::to_string(old_pt.y) + ")->(" + std::to_string(ac.tracked.cx) +
                         "," + std::to_string(ac.tracked.cy) + ")");
            return true;
        }
        return false;
    };

    auto run_post_resegment = [&](const ImageView& post_fv) -> bool {
        did_resegment = true;
        auto post_scene = segment_frame(post_fv);
        // 预对准后重检仅用于刷新画面/水掩膜与路由观察，不污染内岸巡逻状态机。
        const auto saved_inner_route = inner_bank_route;
        const auto saved_inner_plan = last_inner_bank_plan;
        const int saved_rejoin_dx = last_inner_bank_rejoin_dx_720;
        const bool saved_skip_search = skip_search_once;
        auto post_route = observe_pond_route(post_fv, heading, post_scene);
        inner_bank_route = saved_inner_route;
        last_inner_bank_plan = saved_inner_plan;
        last_inner_bank_rejoin_dx_720 = saved_rejoin_dx;
        skip_search_once = saved_skip_search;
        const bool post_direct = (post_route.status == RouteStatus::Follow);
        const bool post_usable = post_direct || pond_scene_water_valid(post_scene);
        if (!post_usable) return false;
        if (!post_direct) {
            post_route.feet = confirmed_route.feet;
            if (post_route.mask.empty() && !confirmed_route.mask.empty()) {
                post_route.mask = confirmed_route.mask.clone();
            }
        }
        confirmed_scene = std::move(post_scene);
        confirmed_route = std::move(post_route);
        return true;
    };

    for (int attempt = 0; attempt < 2; ++attempt) {
        if (ctx.should_stop() || elapsed(ctx, deadline)) return false;
        auto post = frames.capture();
        if (!post.ok() || !frame_geometry_ok(ctx, post.value.view(), geometry, safe)) return false;
        const auto post_fv = post.value.view();
        const bool should_segment =
            force_resegment || !pond_scene_water_valid(confirmed_scene) ||
            (attempt == 1 && resegment_on_retry);
        if (should_segment) {
            if (!run_post_resegment(post_fv)) return false;
        }
        ac.prev_live_frame = Image{};
        ac.last_live_frame = post.value.clone();
        ac.pre_aim_frame = post.value.clone();
        std::vector<FishShadow> local_fish_raw;
        if (!should_segment && cfg.fishing.use_onnx && ctx.coastal_ai &&
            ctx.coastal_ai->fish.ready() && pond_scene_water_valid(confirmed_scene)) {
            LocalFishCropFilterOptions re_fopts{};
            re_fopts.min_y_720 = 0.0;
            re_fopts.max_y_720 = 720.0;
            re_fopts.conf_fish = 0.20;
            re_fopts.conf_gold = 0.22;
            re_fopts.pond_circular_joystick = true;
            const auto local_re_fn = make_water_mask_local_fish_detect_fn(
                *ctx.mapper, confirmed_scene.water.mask_small.view(), &ctx.coastal_ai->fish,
                cfg.fishing.target_quality, {}, 28.0, re_fopts);
            const Point ref_c = center(ac.tracked);
            const int half_crop =
                std::max(140, static_cast<int>(std::lround(180.0 * ctx.mapper->scale())));
            const int rx0 = std::clamp(ref_c.x - half_crop, 0, std::max(0, post_fv.width() - 1));
            const int ry0 = std::clamp(ref_c.y - half_crop, 0, std::max(0, post_fv.height() - 1));
            const int rx1 = std::clamp(ref_c.x + half_crop, rx0 + 1, post_fv.width());
            const int ry1 = std::clamp(ref_c.y + half_crop, ry0 + 1, post_fv.height());
            local_fish_raw = local_re_fn(post_fv, Rect{rx0, ry0, rx1 - rx0, ry1 - ry0});
        }
        if (!local_fish_raw.empty() &&
            try_match_post_fish(local_fish_raw, /*is_full_scan=*/false, /*allow_switch_nearest=*/false)) {
            return true;
        }
        const auto full_fish_raw = pond_fish(
            ctx, cfg, post_fv, confirmed_scene, confirmed_route.feet,
            confirmed_route.mask.view(), /*confirming=*/true);
        last_post_img = std::move(post.value);
        if (try_match_post_fish(full_fish_raw, /*is_full_scan=*/true,
                                /*allow_switch_nearest=*/(attempt == 1 || should_segment))) {
            return true;
        }
        if (attempt == 0 && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            ctx.clock->sleep_s(0.10);
        }
    }
    if (!force_resegment && !did_resegment && !last_post_img.empty() &&
        !ctx.should_stop() && !elapsed(ctx, deadline)) {
        const auto post_fv = last_post_img.view();
        if (run_post_resegment(post_fv)) {
            const auto reseg_fish_raw = pond_fish(
                ctx, cfg, post_fv, confirmed_scene, confirmed_route.feet,
                confirmed_route.mask.view(), /*confirming=*/true);
            if (try_match_post_fish(reseg_fish_raw, /*is_full_scan=*/true, /*allow_switch_nearest=*/true)) {
                return true;
            }
        }
    }
    return false;
}

AimCastOutcome PondPatrolSession::invoke_pond_aim_attempt(PondAimAttemptCtx& ac,
                                                          double base_timeout_s,
                                                          double& out_budget_s,
                                                          bool pass_player_feet) {
    out_budget_s = std::min(fast_aim_window.timeout_s(ac.tracked, geometry, base_timeout_s),
                            deadline - ctx.clock->now_s());
    auto live = [&](const ImageView& fv) { return detect_live_aim_fish(ac, fv); };
    auto authorize = [&](const ImageView& fv, Point bobber) {
        return authorize_pond_aim_release(ac, fv, bobber);
    };
    LocalFishDetectFn local_raw = make_pond_local_fish_fn(ac), local_synced{};
    if (local_raw) {
        local_synced = [&, raw = std::move(local_raw)](const ImageView& fv, const Rect& crop) {
            auto fishes = raw(fv, crop);
            sync_pond_local_fish_tracked(ac, fishes);
            return fishes;
        };
    }
    const ImageView water_mask = pond_scene_water_valid(ac.cc.confirmed_scene)
                                     ? ac.cc.confirmed_scene.water.mask_small.view()
                                     : ImageView{};
    return aim_and_cast_reticle_guarded(
        ctx, center(ac.tracked), 0.2, out_budget_s, true, true, OceanSide::None, false, water_mask,
        live, std::nullopt, cfg.fishing.cast_strategy, std::move(local_synced), authorize,
        cfg.fishing.use_onnx,
        pass_player_feet ? std::optional<Point>(ac.cc.confirmed_route.feet) : std::nullopt);
}

PondFlow PondPatrolSession::run_confirmed_fish_cast(PondTickState& ts, PondConfirmedCastCtx& cc) {
    const double pond_det_s = cc.pond_det_s;
    (void)pond_det_s;
    auto& confirmed_scene = cc.confirmed_scene;
    auto& confirmed_route = cc.confirmed_route;

    auto fishing_metric = route_metrics.measure(RoutePhase::Fishing);
    const double pond_find_s = std::max(0.0, ctx.clock->now_s() - pond_find_t0);
    funnel.record_stage_s(FunnelStage::FindFish, pond_find_s);
    if (pond_nav_steps > 0) {
        funnel.record_stage_s(FunnelStage::PatrolNav, pond_nav_step_sum_s);
    }
    PETIT_DBG_LOG(ctx, "[TELEM][FIND] algo=pond find_ms=" +
                           std::to_string(static_cast<int>(std::lround(pond_find_s * 1000.0))) +
                           " nav_ms=" +
                           std::to_string(static_cast<int>(std::lround(pond_nav_step_sum_s * 1000.0))) +
                           " nav_steps=" + std::to_string(pond_nav_steps) +
                           " det_ms=" +
                           std::to_string(static_cast<int>(std::lround(pond_det_s * 1000.0))) +
                           " xy=(" + std::to_string(cc.locked.cx) + "," +
                           std::to_string(cc.locked.cy) + ")");
    kpi.nav_ms += pond_nav_step_sum_s * 1000.0;
    kpi.nav_steps += pond_nav_steps;
    pond_nav_step_sum_s = 0.0;
    pond_nav_steps = 0;
    ++out.fish_sighted;
    emit_fish_shot(ctx, "pond_fish_locked", cc.locked.is_gold ? "gold" : "normal", nullptr, &shot_throttle);
    PETIT_DBG_LOG(ctx, "[鱼塘锁鱼] pos=(" + std::to_string(center(cc.locked).x) + "," +
                           std::to_string(center(cc.locked).y) + ") gold=" +
                           std::to_string(cc.locked.is_gold ? 1 : 0) + " score=" +
                           std::to_string(static_cast<int>(std::lround(cc.locked.score * 100.0))));

    const double pre_aim_t0 = ctx.clock->now_s();
    double pre_aim_reacq_ms = 0.0;
    PondAimAttemptCtx ac(cc, pre_aim_t0);

    const double body_heading_deg = angle_rad_to_screen_deg(last_move_angle);
    const double fish_turn_ang = std::atan2(
        static_cast<double>(center(ac.tracked).y - confirmed_route.feet.y),
        static_cast<double>(center(ac.tracked).x - confirmed_route.feet.x));
    double turn_diff_deg = angle_rad_to_screen_deg(fish_turn_ang) - body_heading_deg;
    while (turn_diff_deg > 180.0) turn_diff_deg -= 360.0;
    while (turn_diff_deg < -180.0) turn_diff_deg += 360.0;

    bool aligned_pushed = false;
    bool shore_step_pushed = false;
    if (inner_bank_enabled && inner_bank_route.inward != 0 && pond_scene_water_valid(confirmed_scene)) {
        if (const auto stance = compute_inner_bank_position(
                ac.tracked, confirmed_scene.water.mask_small.view(), geometry,
                inner_bank_route.inward, 0.0, 0.0, ctx.mapper->scale());
            stance.has_value() && stance->needs_move) {
            const double stride_dur =
                std::clamp(stance->length_720() / kInnerBankWalkPxPerSec + 0.04, 0.12, 0.56);
            if (stick.step_move(stance->move_angle, 0.72, stride_dur, /*release_after=*/true)) {
                aligned_pushed = true;
                last_move_angle = stance->move_angle;
                if (!ctx.should_stop()) ctx.clock->sleep_s(0.08);
                detail::emit_info(
                    ctx, "分段环塘内岸沿岸对位（垂直岸线步进 " +
                             std::to_string(static_cast<int>(std::lround(stride_dur * 1000.0))) +
                             "ms）");
            }
        }
    }
    if (should_run_pre_cast_shore_approach(
            aligned_pushed, cfg.route_material == "white_line",
            pond_scene_water_valid(confirmed_scene),
            hot_tuning.shore_approach_trigger_px_720,
            last_cast_released_here)) {
        const std::optional<double> water_norm =
            (locked_water_side != 0)
                ? std::optional<double>(heading + static_cast<double>(locked_water_side) * (std::numbers::pi * 0.5))
                : std::nullopt;
        const auto shore_plan = detail::plan_pond_pre_cast_shore_approach(
            confirmed_route.feet, center(ac.tracked), confirmed_scene.water.mask_small.view(),
            confirmed_scene.size, ctx.mapper->scale(), water_norm,
            hot_tuning.shore_approach_trigger_px_720, hot_tuning.shore_approach_target_px_720);
        if (shore_plan.needs_step &&
            stick.step_move(shore_plan.step_angle, shore_plan.step_mag, shore_plan.step_dur_s,
                            /*release_after=*/true)) {
            aligned_pushed = true;
            shore_step_pushed = true;
            ac.shore_step_pushed = true;
            last_move_angle = shore_plan.step_angle;
            if (!ctx.should_stop()) ctx.clock->sleep_s(0.05);
            detail::emit_info(
                ctx, "抛竿前距水岸较远（" +
                         std::to_string(static_cast<int>(std::lround(shore_plan.shore_dist_px_720.value_or(0.0)))) +
                         "px），先贴近水缘石坎（" +
                         std::to_string(static_cast<int>(std::lround(shore_plan.step_dur_s * 1000.0))) +
                         "ms@" + std::to_string(shore_plan.step_mag).substr(0, 4) + "）再抛竿");
            // 贴岸迈步方向若与目标鱼影偏角 >25°，补一次 120ms 轻转身面向鱼影，
            // 确保进瞄瞬间初始抛竿圈落在目标侧水面而非反向半屏（消除贴岸后右墙限幅）。
            const double shore_fish_err =
                std::abs(std::remainder(fish_turn_ang - shore_plan.step_angle, 2.0 * std::numbers::pi));
            if (cfg.route_material == "white_line" && shore_fish_err > 0.44 &&
                !ctx.should_stop() && !elapsed(ctx, deadline)) {
                if (stick.step_move(fish_turn_ang, 0.54, 0.120, /*release_after=*/true)) {
                    last_move_angle = fish_turn_ang;
                    if (!ctx.should_stop()) ctx.clock->sleep_s(0.025);
                    detail::emit_info(ctx, "贴岸后补朝目标鱼影轻转身（120ms@0.54），确保起手浮漂贴近鱼位");
                }
            }
        }
    }
    if (!aligned_pushed && cfg.route_material == "white_line" && tuning.direct_turn_to_fish_on_sight) {
        const double turn_scale = std::max(0.25, ctx.mapper->scale());
        const double fish_dx_720 =
            static_cast<double>(center(ac.tracked).x - confirmed_route.feet.x) / turn_scale;
        const double fish_dy_720 =
            static_cast<double>(center(ac.tracked).y - confirmed_route.feet.y) / turn_scale;
        const double fish_ground_dist_720 = estimate_pond_ground_dist_720(fish_dx_720, fish_dy_720);
        const PondPreCastTurnPlan turn_plan = plan_pond_pre_cast_turn(PondPreCastTurnInput{
            /*fish_turn_ang=*/fish_turn_ang,
            /*heading=*/heading,
            /*last_move_angle=*/last_move_angle,
            /*locked_water_side=*/locked_water_side,
            /*last_cast_released_here=*/last_cast_released_here,
            /*fish_ground_dist_720=*/fish_ground_dist_720,
            /*base_mag=*/tuning.turn_to_fish_mag,
            /*min_turn_mag=*/hot_tuning.pre_cast_turn_min_mag,
            /*large_turn_dur_s=*/hot_tuning.pre_cast_turn_large_dur_s,
            /*settle_s=*/hot_tuning.pre_cast_turn_settle_s,
            /*fish_dy_720=*/fish_dy_720,
            /*skip_turn_max_deg=*/hot_tuning.pre_cast_turn_skip_deg,
        });
        if (turn_plan.should_turn) {
            double effective_turn_ang = turn_plan.effective_turn_ang;
            if (hot_tuning.clamp_turn_strict_water_side && locked_water_side != 0 &&
                pond_scene_water_valid(confirmed_scene)) {
                const double water_normal =
                    heading + static_cast<double>(locked_water_side) * (std::numbers::pi * 0.5);
                const double rel_deg =
                    std::remainder(effective_turn_ang - water_normal, 2.0 * std::numbers::pi) *
                    (180.0 / std::numbers::pi);
                if (std::abs(rel_deg) > 95.0 &&
                    !ray_hits_water(confirmed_scene.water.mask_small.view(), confirmed_scene.size,
                                    confirmed_route.feet, effective_turn_ang, ctx.mapper->scale(),
                                    /*include_far_probe=*/true)) {
                    effective_turn_ang = water_normal;
                }
            }
            const bool normal_clamped =
                std::abs(std::remainder(effective_turn_ang - fish_turn_ang, 2.0 * std::numbers::pi)) > 1e-3;
            if (stick.step_move(effective_turn_ang, turn_plan.turn_mag, turn_plan.turn_dur_s,
                                /*release_after=*/true)) {
                aligned_pushed = true;
                last_move_angle = effective_turn_ang;
                if (!ctx.should_stop()) ctx.clock->sleep_s(turn_plan.settle_s);
                detail::emit_info(
                    ctx, std::string("见鱼摇杆分档转向面向水体（偏角 ") +
                             std::to_string(static_cast<int>(std::lround(turn_plan.turn_diff_deg))) +
                             "°, " + std::to_string(static_cast<int>(std::lround(turn_plan.turn_dur_s * 1000.0))) +
                             "ms@" + std::to_string(turn_plan.turn_mag).substr(0, 4) +
                             (normal_clamped ? ", 法线钳制" : "") + "）");
            }
        }
    } else if (!aligned_pushed && cfg.route_material == "white_line" && std::abs(turn_diff_deg) > 115.0) {
        const double abs_diff = std::abs(turn_diff_deg);
        const double effective_turn_ang = clamp_pond_large_turn_to_water_normal(
            fish_turn_ang, heading, locked_water_side, abs_diff);
        const bool normal_clamped =
            std::abs(std::remainder(effective_turn_ang - fish_turn_ang, 2.0 * std::numbers::pi)) > 1e-3;
        const double turn_mag = normal_clamped ? 0.48 : 0.56;
        const double turn_dur = normal_clamped ? 0.125 : 0.155;
        if (stick.step_move(effective_turn_ang, turn_mag, turn_dur, /*release_after=*/true)) {
            aligned_pushed = true;
            last_move_angle = effective_turn_ang;
            if (!ctx.should_stop()) ctx.clock->sleep_s(0.040);
            detail::emit_info(
                ctx, "按下抛竿前大偏角 " +
                         std::to_string(static_cast<int>(std::lround(turn_diff_deg))) +
                         "° 原地转向面向水体（" +
                         std::to_string(static_cast<int>(std::lround(turn_dur * 1000.0))) +
                         "ms@" + std::to_string(turn_mag).substr(0, 4) +
                         (normal_clamped ? ", 法线钳制" : "") + "）");
        }
    } else if (!aligned_pushed) {
        const auto pre_align = ensure_body_facing_fish_before_cast(
            ctx, stick, center(ac.tracked), body_heading_deg,
            /*mid_oblique_pitch=*/false, /*adjust_too_close_sector=*/false,
            /*force_align=*/!last_cast_released_here);
        aligned_pushed = pre_align.aligned_pushed;
        if (aligned_pushed) {
            last_move_angle = fish_turn_ang;
        }
    }
    const bool skip_legacy_shore_face =
        (cfg.route_material == "white_line" && tuning.direct_turn_to_fish_on_sight &&
         std::abs(turn_diff_deg) <= hot_tuning.pre_cast_turn_skip_deg);
    if (!aligned_pushed && !last_cast_released_here && !skip_legacy_shore_face) {
        const ImageView wm_view = pond_scene_water_valid(confirmed_scene)
                                      ? confirmed_scene.water.mask_small.view()
                                      : ImageView{};
        const auto face_plan = detail::plan_pond_shore_face_turn(
            confirmed_route.feet, center(ac.tracked), wm_view, geometry, ctx.mapper->scale());
        if (face_plan.needs_face_turn) {
            const double eff_face_ang =
                (cfg.route_material == "white_line")
                    ? clamp_pond_large_turn_to_water_normal(
                          fish_turn_ang, heading, locked_water_side, std::abs(turn_diff_deg))
                    : face_plan.turn_angle;
            if (stick.step_move(eff_face_ang, 0.56, face_plan.turn_pulse_s, /*release_after=*/true)) {
                aligned_pushed = true;
                last_move_angle = eff_face_ang;
                if (!ctx.should_stop()) ctx.clock->sleep_s(0.06);
                detail::emit_info(ctx, "已贴近水边，轻点 100ms 朝水面转身后再抛竿");
            }
        }
    }
    if (aligned_pushed) {
        ++kpi.pre_aim_turns;
        if (shore_step_pushed) ++kpi.pre_aim_shore;
        const double reacq_t0 = ctx.clock->now_s();
        bool saw_raw_post_fish = false;
        const bool post_align_ok = reacquire_fish_after_align(
            ac, /*force_resegment=*/(inner_bank_enabled || shore_step_pushed), /*resegment_on_retry=*/true,
            /*relax_opp_dx=*/true, &saw_raw_post_fish);
        pre_aim_reacq_ms = std::max(0.0, (ctx.clock->now_s() - reacq_t0) * 1000.0);
        if (frames.failed() || ctx.should_stop() || elapsed(ctx, deadline)) {
            return PondFlow::BreakLoop;
        }
        if (!post_align_ok && !saw_raw_post_fish && cfg.route_material == "white_line") {
            ++kpi.pre_aim_empty_skips;
            const double pre_aim_ms = std::max(0.0, (ctx.clock->now_s() - pre_aim_t0) * 1000.0);
            kpi.pre_aim_ms += pre_aim_ms;
            kpi.pre_aim_reacq_ms += pre_aim_reacq_ms;
            PETIT_DBG_LOG(ctx, "[TELEM][PRE_AIM] algo=pond total_ms=" +
                                   std::to_string(static_cast<int>(std::lround(pre_aim_ms))) +
                                   " reacq_ms=" + std::to_string(static_cast<int>(std::lround(pre_aim_reacq_ms))) +
                                   " aligned=1 shore=" + std::to_string(shore_step_pushed ? 1 : 0) +
                                   " turn_deg=" + std::to_string(static_cast<int>(std::lround(turn_diff_deg))) +
                                   " empty_skip=1");
            detail::emit_info(ctx, "预对准后全水域复检无鱼影，跳过空水抛竿继续巡逻");
            fishing_last_tick = false;
            skip_search_once = false;
            last_cast_released_here = false;
            has_prev_route = false;
            return PondFlow::ContinueTick;
        }
    }

    const double aim_t0 = ctx.clock->now_s();
    const double pre_aim_ms = std::max(0.0, (aim_t0 - pre_aim_t0) * 1000.0);
    kpi.pre_aim_ms += pre_aim_ms;
    kpi.pre_aim_reacq_ms += pre_aim_reacq_ms;
    if (aligned_pushed || pre_aim_ms >= 25.0) {
        const double pre_d720 = distance(center(ac.tracked), confirmed_route.feet) / std::max(0.25, ctx.mapper->scale());
        PETIT_DBG_LOG(ctx, "[TELEM][PRE_AIM] algo=pond total_ms=" +
                               std::to_string(static_cast<int>(std::lround(pre_aim_ms))) +
                               " reacq_ms=" + std::to_string(static_cast<int>(std::lround(pre_aim_reacq_ms))) +
                               " aligned=" + std::to_string(aligned_pushed ? 1 : 0) +
                               " shore=" + std::to_string(shore_step_pushed ? 1 : 0) +
                               " turn_deg=" + std::to_string(static_cast<int>(std::lround(turn_diff_deg))) +
                               " d720=" + std::to_string(static_cast<int>(std::lround(pre_d720))) +
                               " empty_skip=0");
    }
    const double aim_default_s = (cfg.fishing.cast_strategy == CastStrategy::IndependentReticle)
                                     ? kIndependentAimWindowDefaultS
                                     : (cfg.route_material == "white_line" ? 2.6 : 5.5);
    double aim_budget_s = 0.0;
    auto aim = invoke_pond_aim_attempt(ac, aim_default_s, aim_budget_s, /*pass_player_feet=*/true);

    recover_or_alt_retry_aim(ac, aim, aim_t0, aim_budget_s);
    const double aim_elapsed_s = ctx.clock->now_s() - aim_t0;
    if (aim.cast_released && aim.hit_fish && ac.aim_live.release_verified) {
        ++kpi.aim_hits;
        kpi.aim_hit_ms += std::max(0.0, aim_elapsed_s * 1000.0);
    } else {
        ++kpi.aim_fails;
        kpi.aim_fail_ms += std::max(0.0, aim_elapsed_s * 1000.0);
    }

    fishing_last_tick = true;
    skip_search_once = (cfg.route_material == "white_line") ? false : !aim.cast_released;
    last_cast_released_here = aim.cast_released;
    has_prev_route = false;
    if (frames.failed()) return PondFlow::BreakLoop;
    if (ctx.should_stop() || aim.status == AimCastStatus::Stopped) return PondFlow::BreakLoop;
    if (aim.status == AimCastStatus::CaptureFailed) {
        fail("pond_aim_capture", "瞄准时截屏失败");
        return PondFlow::BreakLoop;
    }
    if (!aim.cast_released && !aim.stamina_exhausted &&
        aim.status != AimCastStatus::StaminaExhausted &&
        pond_scene_water_valid(confirmed_scene)) {
        const auto approach = detail::choose_pond_shore_approach(
            confirmed_route.feet, center(ac.tracked), ctx.mapper->scale());
        if (const auto cancel_hint = detail::infer_pond_cancel_hint(
                confirmed_scene.water.mask_small.view(), geometry, confirmed_route.feet,
                center(ac.tracked));
            cancel_hint.has_value()) {
            const int deg = static_cast<int>(std::lround(*cancel_hint * 180.0 / std::numbers::pi));
            detail::emit_info(
                ctx,
                std::string("鱼塘瞄准取消，记录靠岸水线方位提示 (") + std::to_string(deg) +
                    "°" + ((approach.left || approach.right) && !approach.forward ? "，侧方纯横移" : "") +
                    ")");
        }
    }

    return run_pond_reel_and_post(ts, cc, aim, ac.aim_live.release_verified, ac.tracked,
                                  ac.initial_locked_pt, aim_elapsed_s);
}

} // namespace petit::pond_internal
