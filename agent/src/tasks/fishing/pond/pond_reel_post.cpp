#include "pond_session.hpp"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

#include "petit/food_vision.hpp"
#include "petit/hud_icon_tiny_classifier.hpp"
#include "petit/services/eat_service.hpp"

namespace petit::pond_internal {

namespace {

// 追踪当前鱼塘会话中「纯视觉瞄准命中低体力，但稳定空闲帧既无低体力指示又未见快捷食物栏」的连续次数：
// 单次偶发容忍并继续钓鱼（避免反光误杀），连续达上限则诚实以 EatStopReason::SlotHidden 停机（杜绝死循环与误报 Unconfirmed）。
struct PondVisualStaminaSlotHiddenGuard {
    static constexpr int kMaxConsecutiveUnconfirmedVisual = 2;

    const PondPatrolSession* session_ptr = nullptr;
    const PatrolFishingResult* out_ptr = nullptr;
    double session_start_s = -1.0;
    int consecutive_count = 0;

    void sync_session(const PondPatrolSession* ptr,
                      const PatrolFishingResult* out_p,
                      double start_s) noexcept {
        if (session_ptr != ptr || out_ptr != out_p || session_start_s != start_s) {
            session_ptr = ptr;
            out_ptr = out_p;
            session_start_s = start_s;
            consecutive_count = 0;
        }
    }

    void reset(const PondPatrolSession* ptr,
               const PatrolFishingResult* out_p,
               double start_s) noexcept {
        session_ptr = ptr;
        out_ptr = out_p;
        session_start_s = start_s;
        consecutive_count = 0;
    }

    std::pair<int, bool> record_unconfirmed(const PondPatrolSession* ptr,
                                            const PatrolFishingResult* out_p,
                                            double start_s) noexcept {
        sync_session(ptr, out_p, start_s);
        ++consecutive_count;
        return {consecutive_count, consecutive_count >= kMaxConsecutiveUnconfirmedVisual};
    }
};

thread_local PondVisualStaminaSlotHiddenGuard g_visual_slot_hidden_guard{};

} // namespace

PondFlow PondPatrolSession::run_pond_reel_and_post(PondTickState& ts,
                                                   PondConfirmedCastCtx& cc,
                                                   const AimCastOutcome& aim,
                                                   bool release_verified,
                                                   const FishShadow& tracked,
                                                   Point initial_locked_pt,
                                                   double aim_elapsed_s) {
    (void)ts;
    (void)aim_elapsed_s;
    const ImageView cf = cc.cf;
    const auto& confirmed_scene = cc.confirmed_scene;
    const auto& confirmed_route = cc.confirmed_route;

    auto reel = detail::PondReelOutcome::Miss;
    double kpi_float_ms = 0.0;
    const char* kpi_float_src = "none";
    if (aim.cast_released && aim.hit_fish && release_verified) {
        ++out.casts_attempted;
        funnel.record_cast();
        const double pond_cast_t0 = ctx.clock->now_s();
        const int esc_before = escaped;
        const int bite_to_before = out.bite_timeouts;
        const int reel_to_before = out.reel_timeouts;
        std::optional<Point> real_float;
        std::optional<Point> candidate;
        const auto pre_release = aim.last_frame.view();
        // 瞄准阶段角色原地未动，若 confirmed_scene 水面有效直接复用，省去抛竿后 400ms 冗余 ONNX 分割并提前启动早咬黄钩图标监视。
        const detail::PondSceneSegment owned_old_scene =
            pond_scene_water_valid(confirmed_scene) ? detail::PondSceneSegment{} : segment_frame(pre_release);
        const detail::PondSceneSegment& old_scene =
            pond_scene_water_valid(confirmed_scene) ? confirmed_scene : owned_old_scene;
        // 延迟计算历史浮漂基准：白线高速路径 100% 走双帧非空闲 HUD 快检直出，仅当进入 CV 浮漂扫描兜底时才按需计算。
        std::vector<Point> old_floats;
        bool old_floats_ready = false;
        Image previous = aim.last_frame.clone();
        Image early_calm_baseline = aim.last_frame.clone();
        Image last_poll_frame;

        // 缩短前置抬竿盲等并在浮漂确认窗口并发运行高速黄钩气泡检测，早咬钩可即时中断浮漂确认直接提竿。
        const auto fishing_prof = load_fishing_tuning_profile(ctx.resolver);
        const BiteDetectThresholds& bite_thr = fishing_prof->bite_detect.thresholds;
        const double fast_poll_s = fishing_prof->bite_detect.wait_bite_fast_poll_s;
        bool early_bite_hit = false;
        const double confirm_start_s = ctx.clock->now_s();
        if (pond_scene_water_valid(old_scene) && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            ctx.clock->sleep_s(kFloatPreSettleS);
        }
        int float_polls = 0;
        int non_idle_confirm_polls = 0;
        int ml_cast_wait_streak = 0;
        int ml_idle_still_streak = 0;
        double last_float_poll_s = confirm_start_s - kFloatConfirmPollIntervalS;
        while (pond_scene_water_valid(old_scene) && float_polls < kFloatConfirmPolls &&
               !ctx.should_stop() && !elapsed(ctx, deadline) &&
               (ctx.clock->now_s() - confirm_start_s) < kFloatConfirmWindowS) {
            const double tick_start_s = ctx.clock->now_s();
            const double next_tick_s = tick_start_s + fast_poll_s;
            auto cast_frame = ctx.frames->capture();
            if (!cast_frame.ok()) {
                if (!ctx.should_stop() || frames.failed()) {
                    reel = detail::PondReelOutcome::CaptureFailed;
                }
                break;
            }
            const auto cast_view = cast_frame.value.view();
            // #1518 抛竿放手后浮漂确认安全抓帧点：检查右上角白名单好友拜访申请。
            (void)poll_visit_request_passive(cast_view);
            if (ctx.should_stop() || elapsed(ctx, deadline)) break;
            const double now_confirm_s = ctx.clock->now_s();
            last_poll_frame = cast_frame.value.clone();

            // 每帧并发运行高速黄钩气泡检测（< 2-3ms），捕获抛竿后早期咬钩无需苦等 2 轮 inland_seg ONNX。
            if (ctx.bite != nullptr && ctx.bite->ready() &&
                ctx.bite->detect(cast_view, *ctx.mapper, nullptr, nullptr, &bite_thr, aim.final_bobber).has_value() &&
                !ctx.hud_probe->is_idle_hud(cast_view, *ctx.mapper)) {
                early_bite_hit = true;
                real_float = aim.final_bobber;
                kpi_float_src = "early_bite";
                ++kpi.float_early;
                detail::emit_info(ctx, "鱼塘浮漂确认期捕获早期黄钩咬钩图标，直接提竿收线");
                break;
            }
            // 未触发早咬的冷静帧持续更新为收线基线，避免早咬直入收线时因缺少基线被黄昏暖光误判普通鱼连点。
            early_calm_baseline = cast_frame.value.clone();

            const double since_cast_s = now_confirm_s - confirm_start_s;
            // 极速 25 类 HUD 态跃迁确认（<0.45ms/帧，30Hz 节拍）：连续 2 帧确认「主钮弯竿 + 工具轮与冲刺键均隐藏」
            // 或已进入咬钩/收线态，即可在 ~120ms 零延迟确认落水并直接切入等咬（相对旧 0.22s+0.07s 双帧节拍省 ~160ms/竿）。
            const HudFishingSnapshot cast_hud = HudIconTinyClassifier::probe_fishing_hud(cast_view, *ctx.mapper);
            const bool ultra_cast_waiting =
                cast_hud.valid &&
                cast_hud.cast.is(HudIconClass::RodCastNormal, 0.85f) &&
                cast_hud.wheel.is(HudIconClass::BgEmpty, 0.82f) &&
                cast_hud.sprint.is(HudIconClass::BgEmpty, 0.82f);
            if (cast_hud.is_active_cast_waiting(0.75f) || cast_hud.is_active_bite_or_reel(0.65f)) {
                ++ml_cast_wait_streak;
                if ((since_cast_s >= 0.095 && ultra_cast_waiting) ||
                    (since_cast_s >= 0.070 && ml_cast_wait_streak >= 2)) {
                    real_float = aim.final_bobber;
                    kpi_float_src = "hud_tiny";
                    ++kpi.float_hud;
                    detail::emit_info(ctx, "抛竿后 HUD 极速确认落水（hud_icon_tiny=" +
                                               std::to_string(ml_cast_wait_streak) +
                                               "），直接进入等咬收线");
                    break;
                }
            } else {
                ml_cast_wait_streak = 0;
                // 若抛竿放手 0.45s 后全程从未离开空闲态且常驻 HUD 模型连续 8 帧高置信确认持竿空闲（~0.75s），
                // 说明本次松手未实际抛出鱼线，立即提前退出 1.75s 浮漂确认窗止损 ~1.0s。
                if (since_cast_s >= 0.45 && non_idle_confirm_polls == 0 &&
                    cast_hud.is_idle_rod_equipped(0.88f)) {
                    if (++ml_idle_still_streak >= 8) {
                        detail::emit_info(ctx, "抛竿后持续高置信持竿空闲（未入水），提前结束浮漂等待窗");
                        break;
                    }
                } else {
                    ml_idle_still_streak = 0;
                }
            }

            if (since_cast_s >= kFloatDetectStartS &&
                (now_confirm_s - last_float_poll_s) >= kFloatConfirmPollIntervalS) {
                last_float_poll_s = now_confirm_s;
                ++float_polls;
                const bool hud_idle_now = ctx.hud_probe->is_idle_hud(cast_view, *ctx.mapper);
                if (!hud_idle_now) {
                    ++non_idle_confirm_polls;
                } else {
                    non_idle_confirm_polls = 0;
                }
                if (since_cast_s >= 0.22 && non_idle_confirm_polls >= 2) {
                    real_float = aim.final_bobber;
                    kpi_float_src = "non_idle";
                    ++kpi.float_non_idle;
                    detail::emit_info(ctx, "抛竿后非空闲 HUD 快速确认落水（non_idle=" +
                                               std::to_string(non_idle_confirm_polls) +
                                               "），直接进入等咬收线");
                    break;
                }
                // Run 40：0.30s 双帧非空闲 HUD 已足够零开销确认落水，前 0.60s 内若已见非空闲 HUD 则免跑冗余 ONNX 分割。
                if ((since_cast_s >= 0.60 || non_idle_confirm_polls == 0) &&
                    route_frame_changed(previous.view(), cast_view)) {
                    if (!old_floats_ready) {
                        old_floats = pond_floats(pre_release, old_scene, *ctx.mapper,
                                                 confirmed_route.feet, aim.final_bobber, &nav_profile);
                        const auto earlier = pond_floats(cf, confirmed_scene, *ctx.mapper,
                                                         confirmed_route.feet, aim.final_bobber, &nav_profile);
                        old_floats.insert(old_floats.end(), earlier.begin(), earlier.end());
                        old_floats_ready = true;
                    }
                    const auto cast_scene = segment_frame(cast_view);
                    const FishDetectorOnnx* bobber_ai =
                        (cfg.fishing.use_onnx && ctx.coastal_ai != nullptr && ctx.coastal_ai->fish.ready())
                            ? &ctx.coastal_ai->fish
                            : nullptr;
                    const auto observed = pond_floats(cast_view, cast_scene, *ctx.mapper,
                                                      confirmed_route.feet, aim.final_bobber, &nav_profile, bobber_ai);
                    const double same_radius = 10.0 * ctx.mapper->scale();
                    const double remote_float_limit = 140.0 * ctx.mapper->scale();
                    const bool within_drop_guard =
                        observed.size() == 1 &&
                        distance(observed.front(), aim.final_bobber) <= remote_float_limit;
                    const bool unique_new =
                        within_drop_guard &&
                        !hud_idle_now &&
                        std::none_of(old_floats.begin(), old_floats.end(), [&](Point p) {
                            return distance(p, observed.front()) <= same_radius;
                        });
                    previous = std::move(cast_frame.value);
                    if (!unique_new) {
                        candidate.reset();
                    } else if (candidate && distance(*candidate, observed.front()) <= same_radius) {
                        real_float = observed.front();
                        kpi_float_src = "cv_float";
                        ++kpi.float_cv;
                        break;
                    } else {
                        candidate = observed.front();
                    }
                }
            }
            detail::sleep_until_deadline(ctx.clock, next_tick_s);
        }
        if (!real_float && reel != detail::PondReelOutcome::CaptureFailed &&
            !ctx.should_stop() && !elapsed(ctx, deadline) &&
            non_idle_confirm_polls >= 2 && !last_poll_frame.empty() &&
            !ctx.hud_probe->is_idle_hud(last_poll_frame.view(), *ctx.mapper)) {
            // 实线白圈放行后若因绿水/波纹/镜头回切未检出红白浮漂像素，但连续多帧确认非空闲 HUD
            // （说明鱼线已在水中等咬），直接沿用落点进入等咬收线，避免一抛下有鱼就误收钩。
            real_float = aim.final_bobber;
            kpi_float_src = "non_idle_tail";
            ++kpi.float_non_idle;
            detail::emit_info(ctx, "抛竿后非空闲 HUD 已确认落水（non_idle=" +
                                       std::to_string(non_idle_confirm_polls) +
                                       "），直接进入等咬收线");
        }
        kpi_float_ms = std::max(0.0, (ctx.clock->now_s() - pond_cast_t0) * 1000.0);
        kpi.float_ms += kpi_float_ms;
        if (!real_float) {
            kpi_float_src = "unverified";
            ++kpi.float_unverified;
        }

        if (real_float && !ctx.should_stop()) {
            consecutive_float_unverified = 0;
            // 白线高吞吐模式：实机有效咬钩多在 4.5~7.5s 内触发；默认 20s 等咬超时在鱼影背向游走时白耗 20s，
            // 仅在白线 + v037_fast_precise 且使用默认 20s 配置时收紧至 11.0s（不改写用户自定义超时与 v034_classic）。
            PatrolFishingConfig pond_reel_cfg = cfg.fishing;
            if (cfg.fishing.cast_strategy == CastStrategy::IndependentReticle) {
                pond_reel_cfg.bite_timeout_s = resolve_inland_bite_timeout_s(
                    pond_reel_cfg.bite_timeout_s, cfg.fishing.cast_strategy);
            } else if (cfg.route_material == "white_line" &&
                       is_v037_or_newer(cfg.fishing.cast_strategy) &&
                       pond_reel_cfg.bite_timeout_s >= 19.5 && pond_reel_cfg.bite_timeout_s <= 20.5) {
                pond_reel_cfg.bite_timeout_s = tuning.wl_fast_bite_timeout_s;
            }
            std::function<bool(const ImageView&)> passive_visit_poll;
            if (visit_whitelist_enabled) {
                passive_visit_poll = [this](const ImageView& fv) {
                    return poll_visit_request_passive(fv);
                };
            }
            const double pond_knock_silence_s =
                (cfg.route_material == "white_line" && is_v037_or_newer(cfg.fishing.cast_strategy))
                    ? tuning.wl_knock_silence_s
                    : 0.0;
            const double reel_call_t0 = ctx.clock->now_s();
            reel = detail::reel_pond_cast(ctx, pond_reel_cfg, illuminant, out,
                                          last_call_check_s, deadline, *real_float,
                                          tracked.is_gold, session.session_id(),
                                          start_s, escaped, timeouts, early_bite_hit,
                                          tuning.allow_visual_toast_catch_fallback,
                                          tuning.post_reel_wait_s,
                                          tuning.fast_bite,
                                          early_calm_baseline.view(),
                                          std::move(passive_visit_poll),
                                          pond_knock_silence_s,
                                          &net_guard);
            kpi.reel_phase_ms += std::max(0.0, (ctx.clock->now_s() - reel_call_t0) * 1000.0);
            if (reel == detail::PondReelOutcome::Caught) {
                funnel.record_catch();
                // 正常上鱼后清空旧跳过区，防止此前单竿失败遗留的禁区圈误杀同池剩余真鱼。
                fail_skip_zone.clear();
                if (cfg.no_catch_notify) {
                    pond_no_catch_alert.sync_paused_total(route_metrics.paused_s());
                    pond_no_catch_alert.on_catch(ctx, ctx.clock->now_s());
                }
                emit_fishing_shot(ctx, "pond_catch", tracked.is_gold ? "gold" : "normal", nullptr, &shot_throttle);
            } else if (reel == detail::PondReelOutcome::Miss) {
                // 严守 Run 78 坐标系隔离不变量：仅使用巡逻视角锚点写入 fail_skip_zone，
                // 绝不将进瞄缩放偏移后的 aim.final_bobber 写入巡逻跳过区误杀 200px 外相邻真鱼。
                const Point patrol_skip_pt = resolve_patrol_skip_zone_point(initial_locked_pt, center(tracked));
                // 断线脱钩与收线拉鱼超时均归为咬钩后脱钩（hooked_lost），仅等咬超时计为空竿。
                if (escaped > esc_before) {
                    detail::emit_fish_cast_result(ctx, "pond_fishing", "pond", session.session_id(),
                                                  "escaped", escaped, out.bite_timeouts, out.reel_timeouts);
                    funnel.record_hooked_lost();
                    emit_fishing_shot(ctx, "pond_escaped", "escaped", nullptr, &shot_throttle);
                    const double es_now_s = ctx.clock->now_s();
                    const double es_scale = ctx.mapper->scale();
                    fail_skip_zone.add(patrol_skip_pt, tracked.is_gold, es_now_s, es_scale);
                    detail::emit_info(ctx, "[鱼塘脱钩跳过] 当前鱼影脱钩，已加入跳过区继续沿岸找鱼");
                } else if (out.reel_timeouts > reel_to_before) {
                    detail::emit_fish_cast_result(ctx, "pond_fishing", "pond", session.session_id(),
                                                  "reel_timeout", escaped, out.bite_timeouts, out.reel_timeouts);
                    funnel.record_hooked_lost();
                    emit_fishing_shot(ctx, "pond_reel_timeout", "reel_timeout", nullptr, &shot_throttle);
                } else if (out.bite_timeouts > bite_to_before) {
                    detail::emit_fish_cast_result(ctx, "pond_fishing", "pond", session.session_id(),
                                                  "bite_timeout", escaped, out.bite_timeouts, out.reel_timeouts);
                    funnel.record_empty_cast();
                    emit_fishing_shot(ctx, "pond_bite_timeout", "bite_timeout", nullptr, &shot_throttle);
                    const double bt_now_s = ctx.clock->now_s();
                    const double bt_scale = ctx.mapper->scale();
                    fail_skip_zone.add(patrol_skip_pt, tracked.is_gold, bt_now_s, bt_scale);
                    detail::emit_info(ctx, "[鱼塘等咬超时] 鱼影未咬钩，已加入跳过区防原地反复空竿");
                } else {
                    // 无脱钩/无收线超时而提前收竿（如 7.5s 未闻碰钩声判定未入鱼口），按空竿归类并加入跳过区。
                    funnel.record_empty_cast();
                    const double er_now_s = ctx.clock->now_s();
                    const double er_scale = ctx.mapper->scale();
                    fail_skip_zone.add(patrol_skip_pt, tracked.is_gold, er_now_s, er_scale);
                }
            }
            const double pond_cycle_s = std::max(0.0, ctx.clock->now_s() - pond_cast_t0);
            funnel.record_stage_s(FunnelStage::Cycle, pond_cycle_s);
            PETIT_DBG_LOG(ctx, "[TELEM][CYCLE] algo=pond outcome=" +
                                   std::string(reel == detail::PondReelOutcome::Caught ? "caught" : "miss") +
                                   " total_ms=" +
                                   std::to_string(static_cast<int>(std::lround(pond_cycle_s * 1000.0))) +
                                   " aim_ms=" +
                                   std::to_string(static_cast<int>(std::lround(aim_elapsed_s * 1000.0))) +
                                   " early_bite=" + std::to_string(early_bite_hit ? 1 : 0));
            if (funnel.should_emit_periodic(10)) {
                funnel.mark_periodic_emitted();
                detail::emit_info(ctx, funnel.format_periodic_cn(ctx.clock->now_s() - start_s));
            }
        } else if (reel != detail::PondReelOutcome::CaptureFailed &&
                   !ctx.should_stop() && !elapsed(ctx, deadline)) {
            funnel.record_verify_reject();
            funnel.record_empty_cast();
            // 修复 [H-04]：单次未确认浮漂时先安全收竿防挂线并记 Miss，连续 3 次未确认再报错停机。
            if (!last_poll_frame.empty() &&
                frame_geometry_ok(ctx, last_poll_frame.view(), geometry, safe)) {
                (void)retract_if_line_still_active(ctx, last_poll_frame.view(), 0.15);
            } else if (auto recover = ctx.frames->capture();
                       recover.ok() && frame_geometry_ok(ctx, recover.value.view(), geometry, safe)) {
                (void)retract_if_line_still_active(ctx, recover.value.view(), 0.15);
            }
            ++consecutive_float_unverified;
            const Point unv_skip_pt = resolve_patrol_skip_zone_point(initial_locked_pt, center(tracked));
            fail_skip_zone.add(unv_skip_pt, tracked.is_gold, ctx.clock->now_s(), ctx.mapper->scale());
            detail::emit_warn(ctx, "抛竿后未确认水中浮漂，已尝试安全收竿（连续 " +
                                       std::to_string(consecutive_float_unverified) + "/" +
                                       std::to_string(kMaxConsecutiveFloatUnverified) + " 次）");
            emit_cast_shot(ctx, "pond_float_unverified", "unverified", nullptr, &shot_throttle);
            if (consecutive_float_unverified >= kMaxConsecutiveFloatUnverified) {
                fail("pond_float_unverified", "连续抛竿未能确认水中浮漂，已停止触控");
                return PondFlow::BreakLoop;
            }
            reel = detail::PondReelOutcome::Miss;
        }
    }

    if (frames.failed()) return PondFlow::BreakLoop;
    if (ctx.should_stop() || reel == detail::PondReelOutcome::Stopped) return PondFlow::BreakLoop;
    if (reel == detail::PondReelOutcome::CaptureFailed) {
        fail("pond_reel_capture", "等咬或收线时截屏失败");
        return PondFlow::BreakLoop;
    }
    // Run 31 钓获后零体力主动快检（<1ms）：起鱼导致体力归零时原地立即补食并直连下一竿。
    const double post_t0 = ctx.clock->now_s();
    double post_stamina_ms = 0.0;
    double post_eat_ms = 0.0;
    double post_pitch_ms = 0.0;
    double post_chain_ms = 0.0;
    bool post_catch_zero_stamina = false;
    if (reel == detail::PondReelOutcome::Caught && cfg.fishing.auto_eat && ctx.food != nullptr &&
        !aim.stamina_exhausted && !ctx.should_stop() && !elapsed(ctx, deadline) &&
        (catch_limit <= 0 || out.total_catches < catch_limit)) {
        const double st_t0 = ctx.clock->now_s();
        if (auto sc = ctx.frames->capture();
            sc.ok() && !sc.value.empty() && frame_geometry_ok(ctx, sc.value.view(), geometry, safe)) {
            bool zero_geom_ok = false;
            const double zscore = ctx.food->match_hunger_zero(
                sc.value.view(), *ctx.mapper, &zero_geom_ok, /*pre_eat=*/false);
            if (zero_geom_ok && zscore >= FoodVision::kZeroMaskCcThreshold) {
                post_catch_zero_stamina = true;
                detail::emit_info(ctx, "钓获后检测到体力已归零，原地立即补食以防下竿受阻");
            }
        }
        post_stamina_ms = std::max(0.0, (ctx.clock->now_s() - st_t0) * 1000.0);
    }
    bool skipped_unconfirmed_visual_eat = false;
    if (aim.stamina_exhausted || reel == detail::PondReelOutcome::Stamina || post_catch_zero_stamina) {
        // 消费并清空瞄准阶段结构化低体力快照，确保真实触发源透传至补食诊断且不串台至下一竿。
        const services::AimStaminaAbortRecord aim_abort =
            aim.stamina_exhausted ? services::last_aim_stamina_abort_record()
                                  : services::AimStaminaAbortRecord{};
        if (aim.stamina_exhausted) {
            services::clear_last_aim_stamina_abort_record();
        }
        const services::EatTriggerSource trigger_src =
            aim.stamina_exhausted
                ? (aim_abort.valid() ? aim_abort.trigger : services::EatTriggerSource::AimLowStaminaToast)
                : (reel == detail::PondReelOutcome::Stamina ? services::EatTriggerSource::ReelStamina
                                                            : services::EatTriggerSource::PostCatchZero);
        if (elapsed(ctx, deadline)) {
            return PondFlow::BreakLoop;
        }
        if (!cfg.fishing.auto_eat || !ctx.food) {
            g_visual_slot_hidden_guard.reset(this, &out, start_s);
            const auto stop_r = !cfg.fishing.auto_eat
                                    ? detail::EatStopReason::Disabled
                                    : detail::EatStopReason::StateBlocked;
            fail(detail::eat_stop_reason_code(stop_r),
                 std::string(detail::eat_stop_reason_cn(stop_r)) + "，鱼塘钓鱼已停止");
            return PondFlow::BreakLoop;
        }
        auto live_frame = ctx.frames->capture();
        if (ctx.should_stop()) return PondFlow::BreakLoop;
        if (live_frame.ok() && !live_frame.value.empty() &&
            frame_geometry_ok(ctx, live_frame.value.view(), geometry, safe)) {
            if (retract_if_line_still_active(ctx, live_frame.value.view(), 0.15)) {
                if (ctx.should_stop()) return PondFlow::BreakLoop;
                live_frame = ctx.frames->capture();
                if (ctx.should_stop()) return PondFlow::BreakLoop;
            }
        }
        // 收到 aim.stamina_exhausted 刚松开抛竿键时，若尚处退场过渡帧则短等最多 0.35s 取稳定空闲帧复核；
        // 必须显式确认 is_idle_hud==true 才可视为稳定空闲帧，严禁把超时后仍非空闲的过渡/动画帧计入跳过或 SlotHidden 计数。
        bool idle_confirmed = (ctx.hud_probe == nullptr);
        if (aim.stamina_exhausted && ctx.hud_probe != nullptr && !ctx.should_stop() && !elapsed(ctx, deadline)) {
            const double idle_wait_end = std::min(deadline, ctx.clock->now_s() + 0.35);
            while (!ctx.should_stop() && ctx.clock->now_s() < idle_wait_end) {
                if (live_frame.ok() && !live_frame.value.empty() &&
                    frame_geometry_ok(ctx, live_frame.value.view(), geometry, safe) &&
                    ctx.hud_probe->is_idle_hud(live_frame.value.view(), *ctx.mapper)) {
                    idle_confirmed = true;
                    break;
                }
                ctx.clock->sleep_s(0.08);
                if (ctx.should_stop()) return PondFlow::BreakLoop;
                live_frame = ctx.frames->capture();
            }
            if (!idle_confirmed && live_frame.ok() && !live_frame.value.empty() &&
                frame_geometry_ok(ctx, live_frame.value.view(), geometry, safe) &&
                ctx.hud_probe->is_idle_hud(live_frame.value.view(), *ctx.mapper)) {
                idle_confirmed = true;
            }
        } else if (!aim.stamina_exhausted && ctx.hud_probe != nullptr &&
                   live_frame.ok() && !live_frame.value.empty() &&
                   frame_geometry_ok(ctx, live_frame.value.view(), geometry, safe)) {
            idle_confirmed = ctx.hud_probe->is_idle_hud(live_frame.value.view(), *ctx.mapper);
        }

        const bool live_frame_valid =
            live_frame.ok() && !live_frame.value.empty() &&
            frame_geometry_ok(ctx, live_frame.value.view(), geometry, safe);
        bool has_idle_recheck = false;
        FoodStatus idle_st{};
        bool idle_slot_visible = false;
        if (idle_confirmed && live_frame_valid) {
            has_idle_recheck = true;
            const ImageView fv = live_frame.value.view();
            idle_st = ctx.food->inspect(fv, *ctx.mapper);
            idle_slot_visible =
                idle_st.food_slot_visible || ctx.food->is_quick_food_slot_visible(fv, *ctx.mapper);
        }

        const bool visual_only_aim =
            aim.stamina_exhausted && services::is_visual_only_aim_trigger(trigger_src);
        if (visual_only_aim && has_idle_recheck &&
            !idle_st.hunger_zero && !idle_st.low_stamina_toast && !idle_slot_visible) {
            const Point eat_pt = ctx.mapper->bottom_anchored_point("eat_button");
            const auto [streak, limit_reached] =
                g_visual_slot_hidden_guard.record_unconfirmed(this, &out, start_s);
            detail::emit_warn(
                ctx,
                std::string("瞄准纯视觉触发低体力（触发源=") +
                    services::eat_trigger_source_cn(trigger_src) + "/" +
                    services::eat_trigger_source_code(trigger_src) +
                    "），但稳定空闲帧既无零值/低体力提示又未检出快捷食物栏（eat_pt=(" +
                    std::to_string(eat_pt.x) + "," + std::to_string(eat_pt.y) +
                    ")，连续 " + std::to_string(streak) + "/" +
                    std::to_string(PondVisualStaminaSlotHiddenGuard::kMaxConsecutiveUnconfirmedVisual) +
                    " 次），跳过盲点空处");
            if (limit_reached) {
                g_visual_slot_hidden_guard.reset(this, &out, start_s);
                fail(detail::eat_stop_reason_code(detail::EatStopReason::SlotHidden),
                     "快捷食物栏不可见或按键坐标可能偏移（eat_pt=(" +
                         std::to_string(eat_pt.x) + "," + std::to_string(eat_pt.y) +
                         ")，触发源=" + services::eat_trigger_source_cn(trigger_src) +
                         "），请检查快捷食物栏配置与坐标校准，鱼塘钓鱼已停止");
                return PondFlow::BreakLoop;
            }
            skipped_unconfirmed_visual_eat = true;
            skip_search_once = false;
        } else {
            g_visual_slot_hidden_guard.reset(this, &out, start_s);
            services::ScopedEatTriggerSource trigger_scope(trigger_src);
            AutoEatConfig ecfg{};
            ecfg.defer_when_slot_hidden = false;
            ecfg.poll_interval_s = 0.15;
            ecfg.auto_refill_food_bag = cfg.fishing.auto_refill_food_bag;
            const double eat_t0 = ctx.clock->now_s();
            bool pre_blocked = false;
            const AutoEatResult meal = fishing_core::run_safe_eat_with_rod_retry(
                ctx, ecfg, true, out.eat_attempts, pre_blocked, 2.6, 0.12,
                [&](const ImageView& fv) { return frame_geometry_ok(ctx, fv, geometry, safe); });
            if (ctx.should_stop() || meal.outcome == EatOutcome::Stopped) {
                return PondFlow::BreakLoop;
            }
            if (pre_blocked ||
                (meal.outcome != EatOutcome::AteRestored &&
                 meal.outcome != EatOutcome::OvereatDismissed &&
                 meal.outcome != EatOutcome::NotNeeded)) {
                const auto stop_r = detail::classify_eat_stop_reason(
                    meal, pre_blocked, cfg.fishing.auto_eat);
                const std::string code = detail::eat_stop_reason_code(stop_r);
                const std::string desc = detail::eat_stop_reason_cn(stop_r);
                if (stop_r == detail::EatStopReason::SlotHidden) {
                    const Point eat_pt = ctx.mapper->bottom_anchored_point("eat_button");
                    fail(code,
                         "快捷食物栏不可见或按键坐标可能偏移（eat_pt=(" +
                             std::to_string(eat_pt.x) + "," + std::to_string(eat_pt.y) +
                             ")，触发源=" + services::eat_trigger_source_cn(trigger_src) +
                             "），请检查快捷食物栏配置与坐标校准，鱼塘钓鱼已停止");
                } else {
                    fail(code.empty() ? "pond_stamina" : code,
                         (desc.empty() ? "补食未确认" : desc) + "，鱼塘钓鱼已停止");
                }
                return PondFlow::BreakLoop;
            }
            // 仅在实际点击进食恢复后等待持竿 HUD 动画恢复；NotNeeded（食槽隐藏/体力充足）零等待直接续钓。
            if (meal.outcome != EatOutcome::NotNeeded &&
                ctx.hud_probe != nullptr && ctx.frames != nullptr && !ctx.should_stop() && !elapsed(ctx, deadline)) {
                const double eat_wait_end = std::min(deadline, ctx.clock->now_s() + 2.20);
                while (!ctx.should_stop() && ctx.clock->now_s() < eat_wait_end) {
                    if (auto ecap = ctx.frames->capture();
                        ecap.ok() && !ecap.value.empty() &&
                        frame_geometry_ok(ctx, ecap.value.view(), geometry, safe) &&
                        ctx.hud_probe->is_rod_equipped(ecap.value.view(), *ctx.mapper)) {
                        break;
                    }
                    ctx.clock->sleep_s(0.035);
                }
            }
            post_eat_ms = std::max(0.0, (ctx.clock->now_s() - eat_t0) * 1000.0);
            skip_search_once = false;
            if (cfg.route_material == "white_line") {
                last_cast_released_here = false;
                chain_fish_ready = true;
            }
        }
    } else {
        g_visual_slot_hidden_guard.reset(this, &out, start_s);
    }
    if (reel == detail::PondReelOutcome::Caught && cfg.fishing.auto_claim_footprints &&
        !ctx.should_stop() && !elapsed(ctx, deadline) &&
        (catch_limit <= 0 || out.total_catches < catch_limit) &&
        !fishing_core::claim_footprints_after_catch(ctx, fp_state, out.footprints_claimed)) {
        fail("pond_footprints_unclosed", "钓获后足迹领奖未能确认返回主世界 HUD，停止鱼塘钓鱼");
        return PondFlow::BreakLoop;
    }
    // 兜底守门：瞄准取消（!cast_released）或已松手但未进入收线验证（!hit_fish || !release_verified）返回主循环前，
    // 若本拍尚未在 aim_recovery 确认空闲且抓帧确认仍处于强正向活跃垂钓态，先收净残留鱼线再恢复巡逻。
    if ((!aim.cast_released || !aim.hit_fish || !release_verified) &&
        !frames.failed() && !ctx.should_stop() && !elapsed(ctx, deadline)) {
        const bool already_verified_clean =
            !aim.cast_released && aim_recovery_verified_idle_this_tick;
        if (!already_verified_clean) {
            (void)retract_residual_active_line_before_patrol("钓鱼收尾返回巡逻");
            if (frames.failed() || ctx.should_stop()) {
                aim_recovery_verified_idle_this_tick = false;
                return PondFlow::BreakLoop;
            }
        }
    }
    aim_recovery_verified_idle_this_tick = false;
    if (cfg.auto_lock_pitch && !ctx.should_stop() && !elapsed(ctx, deadline) &&
        (catch_limit <= 0 || out.total_catches < catch_limit)) {
        release_sprint_hold(TouchReleaseReason::Interact);
        // #646 钓鱼停步恢复前清除残留转向/原地锁，防止复用钓前弯向导致原地反转。
        clear_stale_turn_state();
        if (inner_bank_enabled) {
            inner_bank_turns.reset();
            inner_bank_snow_rechecks = 0;
        }
        bool skip_pitch_for_chain = false;
        // 未进入钓获过场（瞄准取消/等咬超时收竿/体力补食）时俯视角通常未被重置，白线极速模式免做 3 轮冗余压视角；
        // 但若非体力耗尽且全程未见到抛竿圈（final_bobber==0 且非红球拒收），说明右侧触摸可能偏移到了镜头区，必须重压俯视角兜底。
        const bool stamina_recovered =
            !skipped_unconfirmed_visual_eat &&
            (aim.stamina_exhausted || reel == detail::PondReelOutcome::Stamina || post_catch_zero_stamina);
        const bool blind_aim_cancel =
            !aim.cast_released && !aim.cast_rejected && !stamina_recovered &&
            aim.final_bobber.x == 0 && aim.final_bobber.y == 0;
        if (cfg.route_material == "white_line" && stamina_recovered) {
            skip_pitch_for_chain = true;
            PETIT_DBG_LOG(ctx, "[鱼塘补食连钓] 补食成功跳过重复压视角，原地直连复检眼前鱼影");
        } else if (cfg.route_material == "white_line" &&
                   (is_v037_or_newer(cfg.fishing.cast_strategy) ||
                    tuning.post_fish_pitch_passes < nav_profile.post_fish_pitch_passes_cap) &&
                   (!aim.cast_released || reel != detail::PondReelOutcome::Caught) &&
                   !blind_aim_cancel &&
                   pond_scene_water_valid(confirmed_scene)) {
            skip_pitch_for_chain = true;
            // 仅原地未移步时保留连钓缓存场景复用；若取消阶段已执行绕角/前推脱困，
            // 必须清空旧水域缓存让下一帧重跑一次新鲜分割，严禁复用移步前旧掩膜连撞红球。
            if (should_chain_after_aim_cancel(recovery_walked_this_tick)) {
                chain_fish_ready = true;
            } else {
                chain_fish_ready = false;
                invalidate_pond_seg_reuse();
                last_valid_water_scene.reset();
                last_valid_route_mask = Image{};
            }
        } else if (cfg.route_material == "white_line" &&
                   tuning.post_fish_pitch_passes == 0 &&
                   reel == detail::PondReelOutcome::Caught) {
            // post_fish_pitch_passes == 0 本就不压视角，免做 650ms 冗余 post_catch 二次 ONNX 分割。
            skip_pitch_for_chain = true;
            chain_fish_ready = true;
        } else if (tuning.skip_pitch_after_catch_if_fish &&
                   reel == detail::PondReelOutcome::Caught &&
                   cfg.route_material == "white_line" &&
                   pond_scene_water_valid(confirmed_scene)) {
            const double ch_t0 = ctx.clock->now_s();
            if (auto post_catch = ctx.frames->capture();
                post_catch.ok() && !post_catch.value.empty() &&
                frame_geometry_ok(ctx, post_catch.value.view(), geometry, safe)) {
                const double pc_now_s = ctx.clock->now_s();
                const double pc_scale = ctx.mapper->scale();
                fail_skip_zone.prune(pc_now_s);
                const auto pc_scene_fresh = segment_frame(post_catch.value.view());
                const detail::PondSceneSegment& pc_scene =
                    pond_scene_water_valid(pc_scene_fresh) ? pc_scene_fresh : confirmed_scene;
                const auto pc_cands = pond_fish_fast_water(
                    ctx, cfg, post_catch.value.view(), pc_scene,
                    confirmed_route.feet, confirmed_route.mask.view());
                bool has_reachable_chain_fish = false;
                for (const auto& f : pc_cands) {
                    // 刚收竿残余水花易出低分假鱼影（如 score=40），原地连钓普通鱼需 >=52 分才免回线直连
                    if (!f.is_gold && fish_score_pct(f) < std::max(tuning.water_watch_min_score, 52.0)) continue;
                    const bool pc_reach =
                        wl_fish_reachable_effective(
                            f, confirmed_route.feet, pc_scale, pc_scene, confirmed_route.mask.view()) ||
                        (distance(center(f), confirmed_route.feet) / std::max(0.25, pc_scale) <=
                         tuning.wl_max_fish_dist_720 + 25.0);
                    if (!pc_reach) continue;
                    if (fail_skip_zone.remaining_s(center(f), f.is_gold, pc_now_s, pc_scale) > 0.0) continue;
                    const auto dec = evaluate_pond_cast_gate_dry(
                        f, confirmed_route.feet, pc_scene, confirmed_route.mask.view(), pc_scale);
                    if (dec.allowed) {
                        has_reachable_chain_fish = true;
                        break;
                    }
                }
                if (has_reachable_chain_fish) {
                    skip_pitch_for_chain = true;
                    chain_fish_ready = true;
                    PETIT_DBG_LOG(ctx, "[鱼塘原地连钓] 钓获后水中已有可达鱼影，跳过重复压视角与回线直连下竿");
                }
            }
            post_chain_ms = std::max(0.0, (ctx.clock->now_s() - ch_t0) * 1000.0);
        }
        if (!skip_pitch_for_chain) {
            const int pitch_passes = (cfg.route_material == "white_line")
                                         ? tuning.post_fish_pitch_passes
                                         : nav_profile.post_fish_pitch_passes_cap;
            if (pitch_passes > 0) {
                const double pt_t0 = ctx.clock->now_s();
                (void)lock_top_down_pitch(ctx, stick, pitch_passes);
                post_pitch_ms = std::max(0.0, (ctx.clock->now_s() - pt_t0) * 1000.0);
            } else {
                skip_pitch_for_chain = true;
            }
        }
        // 刚钓上鱼或当前画面已有明确池塘水面时，不强制大幅转镜以免把镜头甩离池塘白白寻路 15 秒；
        // 仅在未上鱼且水域视野丢失时才重新对齐水域。
        if (reel != detail::PondReelOutcome::Caught && !pond_scene_water_valid(confirmed_scene)) {
            need_water_cam_realign = true;
        }
        water_cam_tracker.reset();
        clear_motion_anchor();
        if (reel == detail::PondReelOutcome::Caught) {
            // 钓获上鱼后彻底复位旧巡逻防卡态，防止钓前残留 Reseated 计时到期误触发 3 步盲绕障屏蔽找鱼。
            reset_stall_heal();
        }
        if (!skip_pitch_for_chain) {
            detail::emit_info(ctx, "钓完鱼已自动恢复俯视角，继续沿白线巡逻");
        }
    } else {
        clear_stale_turn_state();
        if (inner_bank_enabled) {
            inner_bank_turns.reset();
            inner_bank_snow_rechecks = 0;
        }
        clear_motion_anchor();
        if (reel == detail::PondReelOutcome::Caught) {
            reset_stall_heal();
        }
    }
    corner_turn_defer_ticks = 0;
    const double post_done_s = ctx.clock->now_s();
    const double post_total_ms = std::max(0.0, (post_done_s - post_t0) * 1000.0);
    kpi.post_ms += post_total_ms;
    kpi.post_stamina_ms += post_stamina_ms;
    kpi.post_eat_ms += post_eat_ms;
    kpi.post_pitch_ms += post_pitch_ms;
    kpi.post_chain_ms += post_chain_ms;
    if (chain_fish_ready) ++kpi.post_chain_hits;
    const char* post_outcome_str =
        (!aim.cast_released || !aim.hit_fish || !release_verified) ? "aim_fail"
        : (reel == detail::PondReelOutcome::Caught ? "caught"
           : (reel == detail::PondReelOutcome::Stamina ? "stamina" : "miss"));
    PETIT_DBG_LOG(ctx, "[TELEM][POST_CAST] algo=pond outcome=" + std::string(post_outcome_str) +
                           " float_ms=" + std::to_string(static_cast<int>(std::lround(kpi_float_ms))) +
                           " float_src=" + std::string(kpi_float_src) +
                           " post_ms=" + std::to_string(static_cast<int>(std::lround(post_total_ms))) +
                           " stam_ms=" + std::to_string(static_cast<int>(std::lround(post_stamina_ms))) +
                           " eat_ms=" + std::to_string(static_cast<int>(std::lround(post_eat_ms))) +
                           " pitch_ms=" + std::to_string(static_cast<int>(std::lround(post_pitch_ms))) +
                           " chain_ms=" + std::to_string(static_cast<int>(std::lround(post_chain_ms))) +
                           " chain=" + std::to_string(chain_fish_ready ? 1 : 0));
    pond_find_t0 = post_done_s;
    return PondFlow::ContinueTick;
}

} // namespace petit::pond_internal
