#include "explore_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/vision/motion_observability.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/task_recovery.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace {

double sky_ratio_in_band(const ImageView& frame_bgr, double y0_frac, double y1_frac) {
    if (frame_bgr.empty() || frame_bgr.channels() < 3) return 0.0;
    const int w = frame_bgr.width();
    const int h = frame_bgr.height();
    const int y0 = std::clamp(static_cast<int>(h * y0_frac), 0, h - 1);
    const int y1 = std::clamp(static_cast<int>(h * y1_frac), y0 + 1, h);
    int total = 0;
    int sky = 0;
    for (int y = y0; y < y1; y += 4) {
        for (int x = w / 8; x < w * 7 / 8; x += 4) {
            const std::uint8_t* p = frame_bgr.ptr(x, y);
            std::uint8_t hh = 0, ss = 0, vv = 0;
            bgr_to_hsv_pixel(p[0], p[1], p[2], hh, ss, vv);
            ++total;
            if (hh >= 92 && hh <= 125 && ss >= 28 && ss <= 170 && vv >= 150) ++sky;
        }
    }
    return (total > 0) ? (static_cast<double>(sky) / total) : 0.0;
}

enum class ArrivalCheck {
    None,
    Arrived,
    WrongDialogue,
};

ArrivalCheck check_arrival_state(TaskContext& ctx, const ImageView& fv, std::string_view target_name) {
    if (!ctx.mapper) return ArrivalCheck::None;
    if (DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper)) {
        const Rect spk_roi = detail::dialogue_speaker_roi(*ctx.mapper);
        const auto spk = detail::ocr_roi(ctx, fv, spk_roi);
        if (ctx.should_stop()) return ArrivalCheck::None;
        return (detail::classify_dialogue_speaker(spk, target_name) != detail::DialogueSpeakerMatch::Other)
                   ? ArrivalCheck::Arrived
                   : ArrivalCheck::WrongDialogue;
    }
    const auto near_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("pickup_prompt"));
    if (ctx.should_stop()) return ArrivalCheck::None;
    if (!target_name.empty()) {
        for (const auto& h : near_hits) {
            if (detail::matches_resident_name_fuzzy(h.text, target_name)) {
                return ArrivalCheck::Arrived;
            }
        }
        // 深色交互胶囊局部 OCR 兜底（阴影背景下 pickup_prompt 整框漏检时）。
        const double s = std::max(0.25, ctx.mapper->scale());
        const int pad_x = std::max(2, static_cast<int>(std::lround(6.0 * s)));
        const int pad_y = std::max(2, static_cast<int>(std::lround(4.0 * s)));
        for (const Rect& pill : PickupDetector::detect_dark_interact_pills(fv, *ctx.mapper)) {
            if (ctx.should_stop()) return ArrivalCheck::None;
            const Rect padded = Rect{pill.x - pad_x, pill.y - pad_y, pill.w + 2 * pad_x, pill.h + 2 * pad_y}
                                    .clamped(fv.width(), fv.height());
            const auto pill_hits = detail::ocr_roi(ctx, fv, padded);
            if (ctx.should_stop()) return ArrivalCheck::None;
            std::string combined;
            for (const auto& h : pill_hits) combined += common::trim_ascii(h.text);
            if (detail::matches_resident_name_fuzzy(combined, target_name)) {
                return ArrivalCheck::Arrived;
            }
        }
    }
    return ArrivalCheck::None;
}

} // namespace

// ---- PetitAutoNavigate（海边寻路统一入口 + 信标微调） ----

AutoNavigateConfig AutoNavigateConfig::from_json(std::string_view json_text) {
    AutoNavigateConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("target_type"); v && v->is_string()) {
        const std::string t = common::to_lower_ascii(common::trim_ascii_view(v->as_string()));
        cfg.target_type = (t == "coast") ? "coast" : "npc";
    }
    if (const auto* v = obj.find("target_name"); v && v->is_string()) {
        cfg.target_name = common::trim_ascii(v->as_string());
    }
    if (const auto* v = obj.find("timeout_s"); v && v->is_number()) {
        cfg.timeout_s = std::clamp(v->as_double(120.0), 15.0, 600.0);
    }
    if (const auto* v = obj.find("allow_sprint"); v && v->is_bool()) cfg.allow_sprint = v->as_bool();
    if (const auto* v = obj.find("allow_jump"); v && v->is_bool()) cfg.allow_jump = v->as_bool();
    if (const auto* v = obj.find("use_cached_map"); v && v->is_bool()) cfg.use_cached_map = v->as_bool();
    if (const auto* v = obj.find("island_id"); v && v->is_string()) cfg.island_id = v->as_string();
    if (const auto* v = obj.find("map_checkpoint_density"); v && v->is_string() &&
        nav::is_valid_map_checkpoint_density(v->as_string())) {
        cfg.map_checkpoint_density = common::to_lower_ascii(v->as_string());
    }
    if (const auto* v = obj.find("auto_open_map_track"); v && v->is_bool()) {
        cfg.auto_open_map_track = v->as_bool();
    }
    return cfg;
}

AutoNavigateResult run_auto_navigate(TaskContext& ctx, const AutoNavigateConfig& cfg) {
    AutoNavigateResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    const std::string trimmed_target = common::trim_ascii(cfg.target_name);
    const std::string lower_target = common::to_lower_ascii(trimmed_target);
    const bool is_coast_target =
        (cfg.target_type == "coast" || trimmed_target == "海边" || lower_target == "coast");

    nav::NavSessionOptions nav_opt{};
    nav::apply_checkpoint_density(nav::parse_map_checkpoint_density(cfg.map_checkpoint_density), nav_opt);
    nav_opt.use_cached_map = cfg.use_cached_map;
    nav_opt.island_id = cfg.island_id;
    nav_opt.auto_jump_on_prompt = cfg.allow_jump;

    if (is_coast_target) {
        detail::emit_info(ctx, "开始自动寻路前往海边……");
        const nav::CoastNavResult cres = nav::navigate_to_coast_unified(
            ctx, nav_opt, cfg.timeout_s, /*allow_uncached_map_fallback=*/true);
        res.ok = cres.ok;
        res.arrived = cres.arrived;
        res.elapsed_s = cres.elapsed_s;
        res.message = cres.message.empty()
                          ? (cres.arrived ? "已到达海边" : "未能到达海边")
                          : cres.message;
        return res;
    }

    nav::NavSession nav;
    bool auto_map_init_tried = false;
    bool already_checked_probe = false;
    NetworkReconnectGuard entry_net_guard{};

    if (!trimmed_target.empty() && !ctx.should_stop()) {
        if (auto probe_cap = ctx.frames->capture(); probe_cap.ok()) {
            already_checked_probe = true;
            const ImageView pfv = probe_cap.value.view();
            perception::FramePerception probe_fp;
            probe_fp.reset_for_frame(pfv, 0u);
            perception::onnx::ScopedFramePerception probe_scope(probe_fp, /*detach_on_exit=*/true);
            if (explore::check_network_result(ctx, entry_net_guard, pfv, res, nullptr,
                                              /*throttled=*/false, /*require_visual_hint=*/true) < 0) {
                return res;
            }
            const ArrivalCheck arr = check_arrival_state(ctx, pfv, trimmed_target);
            if (arr == ArrivalCheck::Arrived) {
                res.arrived = true;
                res.message = "已在目标附近";
                return res;
            }
            if (arr == ArrivalCheck::WrongDialogue) {
                const auto rec = recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &pfv);
                if (!rec.recovered || ctx.should_stop()) {
                    res.arrived = false;
                    res.message = "当前已打开非目标友邻对话且未能自动退出，中止寻路";
                    return res;
                }
            } else {
                (void)recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &pfv);
            }
        }
    }

    if (nav_opt.use_cached_map && !ctx.should_stop()) {
        (void)ensure_island_map_ready(
            ctx, nav, "auto_navigate", nav_opt, /*require_valid_ocean=*/false, &auto_map_init_tried);
    }
    nav::NavIdleGuard nav_idle_guard{&nav, &ctx};

    if (!trimmed_target.empty() && cfg.auto_open_map_track && !ctx.should_stop()) {
        if (auto probe_cap = ctx.frames->capture(); probe_cap.ok()) {
            const ImageView pfv = probe_cap.value.view();
            perception::FramePerception probe_fp;
            probe_fp.reset_for_frame(pfv, 0u);
            perception::onnx::ScopedFramePerception probe_scope(probe_fp, /*detach_on_exit=*/true);
            if (explore::check_network_result(ctx, entry_net_guard, pfv, res, nullptr,
                                              /*throttled=*/false, /*require_visual_hint=*/true) < 0) {
                return res;
            }
            const ArrivalCheck arr = check_arrival_state(ctx, pfv, trimmed_target);
            if (arr == ArrivalCheck::Arrived) {
                res.arrived = true;
                res.message = "已在目标附近";
                return res;
            }
            if (!already_checked_probe && arr == ArrivalCheck::WrongDialogue) {
                const auto rec = recover_from_accidental_dialogue(ctx, nullptr, 12.0, /*relock_pitch_after=*/false, &pfv);
                if (!rec.recovered || ctx.should_stop()) {
                    res.arrived = false;
                    res.message = "当前已打开非目标友邻对话，中止寻路";
                    return res;
                }
            }
            const bool beacon_visible =
                (ctx.vision && ctx.vision->beacon.has_template() &&
                 ctx.vision->beacon.detect(pfv, *ctx.mapper).has_value());
            if (!beacon_visible && !detail::is_already_tracking_on_hud(ctx, pfv, trimmed_target) && !ctx.should_stop()) {
                (void)start_mobile_map_tracking(ctx, trimmed_target);
            }
        }
    }

    return run_auto_navigate_with_nav(ctx, cfg, nav.active() ? &nav : nullptr);
}

AutoNavigateResult run_auto_navigate_with_nav(TaskContext& ctx,
                                              const AutoNavigateConfig& cfg,
                                              nav::NavSession* nav_session) {
    AutoNavigateResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    const bool has_nav = (nav_session != nullptr && nav_session->active());
    VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
    const double started = ctx.clock->now_s();
    const double deadline = started + std::max(1.0, cfg.timeout_s);
    const double s = std::max(0.25, ctx.mapper->scale());
    const Rect safe = ctx.mapper->safe_rect();
    const double center_x = static_cast<double>(safe.x) + static_cast<double>(safe.w) * 0.5;
    // 严格隐私：日志不回显原始 target_name（可能包含玩家/好友昵称或自定义名）。
    detail::emit_info(ctx, std::string("开始信标寻路：目标=") +
                               (cfg.target_name.empty() ? "当前追踪信标" : "已指定目标") +
                               "，超时=" + std::to_string(static_cast<int>(std::lround(cfg.timeout_s))) + "s");
    if (has_nav) nav_session->publish_state("navigate_beacon", std::nullopt, {}, false);

    // 真机已实测极性：+dy 压低镜头向俯视（屏幕目标上移、by 减小），-dy 抬向天空；默认 +1.0 不反向乱甩。
    double pitch_sign = 1.0;
    int pitch_wrong_streak = 0;
    std::optional<double> prev_beacon_y;
    double last_pitch_dy = 0.0;
    double last_steer_dx = 0.0;
    double last_err_x = 0.0;
    double last_seen_t = -1e9;
    int scan_steps = 0;
    double walk_started_t = -1e9;
    double suppress_sprint_until = -1e9;
    bool near_range_approach = false;
    bool close_settle_done = false;
    bool nudged_after_loss = false;
    double last_jump_t = -1e9;
    double last_motion_t = started;
    double last_dlg_check_t = -1e9;
    int stall_ticks = 0;
    int flank_dir = 1; // +1 右, -1 左
    int flank_same_dir_fails = 0;
    Image prev_frame;
    explore::NavMotionTracker nav_track(nav_session, started);
    double last_vo_stall_reprobe_t = -1e9;
    NetworkReconnectGuard net_guard{};

    auto nudge_pitch_down = [&]() {
        (void)stick.drag_camera(0.0, 90.0 * pitch_sign, 3, 0.012, false);
    };

    // 统一 0.16s 刹停复核交互提示/对话归属，防止疾跑惯性掠过目标。
    auto settle_and_recheck_arrival = [&](std::string_view arrived_msg, bool* out_stopped)
        -> std::optional<ArrivalCheck> {
        if (out_stopped) *out_stopped = false;
        ctx.clock->sleep_s(0.16);
        if (ctx.should_stop()) {
            if (out_stopped) *out_stopped = true;
            return std::nullopt;
        }
        auto settle_cap = ctx.frames->capture();
        if (!settle_cap.ok()) return std::nullopt;
        const ImageView sfv = settle_cap.value.view();
        perception::FramePerception settle_fp;
        settle_fp.reset_for_frame(sfv, 0u);
        perception::onnx::ScopedFramePerception settle_scope(settle_fp, /*detach_on_exit=*/true);
        const ArrivalCheck recheck = check_arrival_state(ctx, sfv, cfg.target_name);
        if (recheck == ArrivalCheck::Arrived) {
            res.arrived = true;
            res.elapsed_s = ctx.clock->now_s() - started;
            res.message = std::string(arrived_msg);
        } else if (recheck == ArrivalCheck::WrongDialogue) {
            res.arrived = false;
            res.elapsed_s = ctx.clock->now_s() - started;
            res.message = "当前已打开非目标友邻对话，中止寻路";
        }
        return recheck;
    };

    perception::FramePerception nav_fp;
    std::uint64_t nav_frame_seq = 0;

    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        PETIT_OP_ROUND(ctx);
        PETIT_OP_SPAN(common::OpCategory::Navigation, "auto_nav_step");
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.ok = false;
            res.message = cap.error;
            break;
        }
        const ImageView fv = cap.value.view();
        // 绑定主寻路帧感知缓存：共享 coastal_seg + beach_seg 320x192 降采样与同帧 OCR 缓存，离拍自动解绑防悬空。
        nav_fp.reset_for_frame(fv, ++nav_frame_seq);
        perception::onnx::ScopedFramePerception nav_fp_scope(nav_fp, /*detach_on_exit=*/true);
        const double now = ctx.clock->now_s();
        const int net_rc = explore::check_network_result(
            ctx, net_guard, fv, res, &stick, /*throttled=*/true, /*require_visual_hint=*/true);
        if (net_rc < 0) break;
        if (net_rc > 0) {
            prev_frame = {};
            stall_ticks = 0;
            nav_track.reset(ctx.clock->now_s());
            continue;
        }
        bool nav_did_discrete_step = false;
        bool commanded_walk = false;
        double walk_angle = -VirtualJoystick::kPi * 0.5;
        double walk_mag = 0.0;
        if (has_nav) {
            nav_track.on_frame_captured(cap.value, now);
            nav_session->publish_state("navigate_beacon", std::nullopt, {}, false);
        }

        // 1. 到达检测（交互胶囊目标名含双向别名 / 对话气泡名牌兼容校验）；移动或近距刹停后 0.16s 复核防过冲。
        const ArrivalCheck arr = check_arrival_state(ctx, fv, cfg.target_name);
        if (ctx.should_stop()) break;
        if (arr == ArrivalCheck::WrongDialogue) {
            stick.release_move();
            stick.release_sprint_hold();
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/false, &fv);
            if (rec.was_blocked && rec.recovered && !ctx.should_stop()) {
                nudge_pitch_down();
                last_dlg_check_t = ctx.clock->now_s();
                prev_frame = {};
                nav_track.reset(last_dlg_check_t);
                continue;
            }
            res.arrived = false;
            res.elapsed_s = now - started;
            res.message = "当前已打开非目标友邻对话，中止寻路";
            break;
        }
        if (arr == ArrivalCheck::None && (now - last_dlg_check_t) >= 3.0) {
            last_dlg_check_t = now;
            const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/false, &fv);
            if (rec.was_blocked) {
                stick.release_sprint_hold();
                if (rec.recovered && !ctx.should_stop()) {
                    nudge_pitch_down();
                }
                prev_frame = {};
                nav_track.reset(ctx.clock->now_s());
                continue;
            }
        }
        if (arr == ArrivalCheck::Arrived) {
            if (stick.is_moving() || near_range_approach) {
                stick.release_move();
                stick.release_sprint_hold();
                bool stopped = false;
                const auto recheck = settle_and_recheck_arrival("已到达目标信标附近", &stopped);
                if (stopped) break;
                if (recheck.has_value()) {
                    if (*recheck != ArrivalCheck::None) break;
                    // 刹车惯性带离交互区：进入 4.5s 抑冲窗口并继续慢靠。
                    suppress_sprint_until = ctx.clock->now_s() + 4.5;
                    near_range_approach = false;
                    prev_frame = {};
                    nav_track.reset(ctx.clock->now_s());
                    continue;
                }
            }
            res.arrived = true;
            res.elapsed_s = now - started;
            res.message = "已到达目标信标附近";
            break;
        }

        // 2. 黄色跳跃提示（冷却 0.55s）。
        if (cfg.allow_jump && (now - last_jump_t) >= 0.55 && JumpPromptDetector::is_visible(fv, *ctx.mapper)) {
            (void)stick.tap_slot("jump_button", 0.04);
            ++res.jumps;
            last_jump_t = now;
        }

        // 3. 信标靶心检测。
        const auto beacon = (ctx.vision && ctx.vision->beacon.has_template())
                                ? ctx.vision->beacon.detect(fv, *ctx.mapper)
                                : std::nullopt;
        if (!beacon.has_value()) {
            const CoastalSegmenterAI* seg_ai =
                ctx.coastal_ai ? ctx.coastal_ai->resolve_coastal_segmenter(ctx.resolver) : nullptr;
            CoastalSceneSegment nav_scene =
                segment_coastal_scene(fv, seg_ai, ctx.mapper, /*allow_onnx=*/true, /*beach_seg=*/nullptr, false);
            if (ctx.coastal_ai && nav_scene.used_coastal_seg_onnx &&
                needs_beach_seg_synergy(fv, nav_scene, /*force_beach_seg=*/false)) {
                if (const BeachSegmenterAI* beach_seg_ai = ctx.coastal_ai->resolve_beach_segmenter(ctx.resolver);
                    beach_seg_ai != nullptr) {
                    apply_beach_seg_synergy_if_needed(fv, nav_scene, beach_seg_ai, ctx.mapper, false);
                }
            }
            const OceanSegmentResult& oc = nav_scene.ocean;
            const auto ca = analyze_coastline(oc.mask_small.view(), OceanSide::None, 165.0);
            // 极近距信标淡出：0.8m (~0.35s) 慢步前挪 (mag=0.55) + 0.16s 刹停复检。
            if (!nudged_after_loss && last_seen_t > -1e8 && (now - last_seen_t) <= 2.0 &&
                std::abs(last_err_x) <= 140.0 && ca.ahead_water_ratio < 0.08) {
                nudged_after_loss = true;
                suppress_sprint_until = now + 4.5;
                stick.release_move();
                (void)stick.cancel_sprint_if_active(0.45);
                stick.release_sprint_hold();
                for (int seg = 0; seg < 2 && !ctx.should_stop(); ++seg) {
                    (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 0.55, 0.175, /*release_after=*/(seg == 1));
                    if (has_nav) {
                        nav::record_kinematic_step(*nav_session, -VirtualJoystick::kPi * 0.5, 0.55, 0.175);
                    }
                    if (seg == 0) {
                        if (auto mid_cap = ctx.frames->capture(); mid_cap.ok()) {
                            const ImageView mfv = mid_cap.value.view();
                            perception::FramePerception mid_fp;
                            mid_fp.reset_for_frame(mfv, ++nav_frame_seq);
                            perception::onnx::ScopedFramePerception mid_scope(mid_fp, /*detach_on_exit=*/true);
                            if (check_arrival_state(ctx, mfv, cfg.target_name) != ArrivalCheck::None) {
                                break;
                            }
                        }
                    }
                }
                stick.release_move();
                nav_track.reset(ctx.clock->now_s());
                bool stopped = false;
                const auto recheck = settle_and_recheck_arrival("极近距缓步抵近目标", &stopped);
                if (stopped || (recheck.has_value() && *recheck != ArrivalCheck::None)) break;
                prev_frame = {};
                continue;
            }
            stick.release_move();
            stick.release_sprint_hold();
            walk_started_t = -1e9;
            if (scan_steps >= 1) {
                const auto rec = recover_from_accidental_dialogue(ctx, &stick, 12.0, /*relock_pitch_after=*/false, &fv);
                if (rec.was_blocked) {
                    last_dlg_check_t = ctx.clock->now_s();
                    if (rec.recovered && !ctx.should_stop()) {
                        nudge_pitch_down();
                    }
                    prev_frame = {};
                    nav_track.reset(last_dlg_check_t);
                    continue;
                }
            }
            // 丢信标扫描俯仰初始化优先按 +dy 压低镜头（让目标上移），绝不先连续仰天乱甩。
            double pdy = 0.0;
            const int mod = scan_steps % 6;
            if (mod == 0) pdy = 80.0 * pitch_sign;
            else if (mod == 2) pdy = -65.0 * pitch_sign;
            else if (mod == 4) pdy = 65.0 * pitch_sign;
            (void)stick.drag_camera(280.0, pdy, 4, 0.015, false);
            ++scan_steps;
            if (has_nav) {
                nav::record_cam_drag_yaw(*nav_session, 280.0);
                (void)nav_session->maybe_reprobe(ctx, /*stalled=*/false, /*target_missing=*/true);
                if (ctx.should_stop()) break;
                nav_track.reset(ctx.clock->now_s());
            }
            if (scan_steps > 12) {
                const Rect banner_roi = detail::map_720(*ctx.mapper, 15, 130, 260, 120);
                if (!detail::find_ocr_roi(ctx, fv, banner_roi, {"正在寻找"}).has_value()) {
                    const ArrivalCheck banner_arr = check_arrival_state(ctx, fv, cfg.target_name);
                    if (banner_arr == ArrivalCheck::Arrived) {
                        res.arrived = true;
                        res.message = "追踪横幅消失且已接近目标";
                        break;
                    }
                    if (banner_arr == ArrivalCheck::WrongDialogue) {
                        res.arrived = false;
                        res.message = "当前已打开非目标友邻对话，中止寻路";
                        break;
                    }
                }
            }
            ctx.clock->sleep_s(0.10);
            continue;
        }

        ++res.beacon_hits;
        scan_steps = 0;
        last_seen_t = now;
        nudged_after_loss = false;
        const double by = (beacon->center.y - safe.y) / s;
        const double err_x = (beacon->center.x - center_x) / s;
        last_err_x = err_x;
        if (by < 260.0) {
            near_range_approach = false;
            close_settle_done = false;
        }

        // 4. 俯仰极性自适应：连错 2 次自动反转 pitch_sign。
        if (prev_beacon_y.has_value() && std::abs(last_pitch_dy) >= 25.0) {
            const double actual_dy = by - *prev_beacon_y;
            if (std::abs(actual_dy) >= 8.0 && (actual_dy * last_pitch_dy > 0.0)) {
                if (++pitch_wrong_streak >= 2) {
                    pitch_sign = -pitch_sign;
                    pitch_wrong_streak = 0;
                    ++res.pitch_inversions;
                    ctx.emit_log("自动反转视角俯仰极性 pitch_sign");
                }
            } else if (std::abs(actual_dy) >= 8.0) {
                pitch_wrong_streak = 0;
            }
        }
        prev_beacon_y = by;

        double pitch_dy = 0.0;
        const double sky_mid = sky_ratio_in_band(fv, 0.25, 0.55);
        const double sky_top = sky_ratio_in_band(fv, 0.05, 0.28);
        if (sky_mid >= 0.48) {
            pitch_dy = std::clamp((sky_mid - 0.30) * 140.0, 32.0, 85.0) * pitch_sign;
        } else if (by < 175.0 && sky_top < 0.40) {
            pitch_dy = -std::clamp((235.0 - by) * 0.45, 20.0, 75.0) * pitch_sign;
        } else if (by > 310.0 && by <= 555.0 && sky_top >= 0.35) {
            pitch_dy = std::clamp((by - 235.0) * 0.40, 20.0, 75.0) * pitch_sign;
        }
        last_pitch_dy = pitch_dy;

        // 5. 水平转向与起步门限（含近距抑冲取消冲刺与 0.16s 刹停复检）。
        const bool behind = (by > 555.0);
        const bool walking = stick.is_moving();
        const double limit_err = walking ? 240.0 : 95.0;
        if (behind || std::abs(err_x) > limit_err) {
            stick.release_move();
            commanded_walk = false;
            stick.release_sprint_hold();
            walk_started_t = -1e9;
            double dx = behind ? std::copysign(300.0, err_x == 0.0 ? 1.0 : err_x)
                               : std::clamp(err_x * 0.48, -360.0, 360.0);
            const double min_step = (std::abs(err_x) > 150.0) ? 120.0 : 75.0;
            if (std::abs(dx) < min_step) dx = std::copysign(min_step, dx == 0.0 ? 1.0 : dx);
            (void)stick.drag_camera(dx, behind ? 75.0 * pitch_sign : pitch_dy, 4, 0.014, false);
            nav_track.add_cam_dx(dx);
            last_steer_dx = dx;
        } else {
            if (by >= 320.0) {
                suppress_sprint_until = now + 4.5;
                near_range_approach = true;
            }
            const bool sprint_cancelled =
                (now < suppress_sprint_until) && stick.cancel_sprint_if_active(0.45);
            // 进入近距区 (by>=320) 首次刹停 0.16s 复核交互提示，防止疾跑惯性掠过友邻。
            if (by >= 320.0 && !close_settle_done && (walking || sprint_cancelled)) {
                close_settle_done = true;
                stick.release_move();
                commanded_walk = false;
                nav_track.reset(ctx.clock->now_s());
                bool stopped = false;
                const auto recheck = settle_and_recheck_arrival("近距刹停复核已到达目标附近", &stopped);
                if (stopped || (recheck.has_value() && *recheck != ArrivalCheck::None)) break;
                prev_frame = {};
                continue;
            }

            if (!walking) walk_started_t = now;
            if (stick.walk_forward(1.0)) {
                commanded_walk = true;
                walk_angle = -VirtualJoystick::kPi * 0.5;
                walk_mag = 1.0;
            }
            double dx = 0.0;
            if (std::abs(err_x) > 34.0) {
                const bool overshoot = (err_x * last_steer_dx < 0.0);
                dx = std::clamp(err_x * (overshoot ? 0.20 : 0.34), -190.0, 190.0);
                if (std::abs(dx) < 12.0) dx = 0.0;
            }
            if (dx != 0.0 || std::abs(pitch_dy) >= 18.0) {
                (void)stick.drag_camera(dx, pitch_dy, 3, 0.012, true);
                if (dx != 0.0) {
                    nav_track.add_cam_dx(dx);
                    last_steer_dx = dx;
                }
            }
            stick.poll_sprint_hold_latch();
            if (cfg.allow_sprint && by < 275.0 &&
                (now - walk_started_t) >= 1.1 && now >= suppress_sprint_until) {
                (void)stick.maintain_sprint_hold(/*want_sprint=*/true);
            }
        }

        // 6. 陆地帧差卡死检测（每 0.30s）+ 试跳 + 侧翼 90° 绕行（三态运动可观测性门控，防止纯雪/纯地砖误跳绕障）。
        if (!prev_frame.empty() && (now - last_motion_t) >= 0.30) {
            common::MotionObservabilityConfig nav_mcfg{};
            nav_mcfg.preset = common::MotionMaskPreset::ThirdPersonWorld;
            nav_mcfg.enable_far_band = true;
            nav_mcfg.stale_max_abs_diff = 0.0f;
            const common::MotionEvidence nav_me =
                common::evaluate_motion_evidence(prev_frame.view(), fv, {}, nav_mcfg);
            const double mot = beacon_scene_motion(prev_frame.view(), fv);
            bool freeze_prev_anchor = false;
            if (nav_me.verdict == common::MotionVerdict::Unobservable ||
                nav_me.verdict == common::MotionVerdict::CaptureStale) {
                // 纯雪地/严格周期地砖盲区：绝不累加 stall_ticks，冻结基线等待非周期边界滚入视野。
                freeze_prev_anchor = ((now - last_motion_t) < 4.0);
            } else if (nav_me.verdict == common::MotionVerdict::ConfirmedStationary) {
                ++stall_ticks;
                if (stall_ticks == 3 && cfg.allow_jump) {
                    (void)stick.tap_slot("jump_button", 0.04);
                    ++res.jumps;
                } else if (stall_ticks >= 5) {
                    const auto rec = recover_from_accidental_dialogue(
                        ctx, &stick, 12.0, /*relock_pitch_after=*/false, &fv);
                    if (rec.was_blocked) {
                        stick.release_sprint_hold();
                        last_dlg_check_t = ctx.clock->now_s();
                        if (rec.recovered && !ctx.should_stop()) {
                            nudge_pitch_down();
                        }
                        stall_ticks = 0;
                        prev_frame = {};
                        nav_track.reset(last_dlg_check_t);
                        continue;
                    }
                    const bool was_sprinting = stick.sprinting_state();
                    nav_track.flush_accessibility_pulse(
                        stick.is_multitouch(), commanded_walk, walk_angle, walk_mag, was_sprinting);
                    commanded_walk = false;
                    stick.release_move();
                    stick.release_sprint_hold();
                    const double back_s = was_sprinting ? 0.55 : 0.90;
                    (void)stick.step_move(VirtualJoystick::kPi * 0.5, 1.0, back_s);
                    const double strafe_ang = (flank_dir > 0) ? 0.0 : VirtualJoystick::kPi;
                    (void)stick.step_move(strafe_ang, 1.0, 1.45);
                    const double flank_yaw_dx = -flank_dir * 190.0;
                    (void)stick.drag_camera(flank_yaw_dx, 0.0, 4, 0.015, false);
                    if (has_nav) {
                        nav::record_kinematic_step(*nav_session, VirtualJoystick::kPi * 0.5, 1.0, back_s);
                        nav::record_kinematic_step(*nav_session, strafe_ang, 1.0, 1.45);
                        nav::record_cam_drag_yaw(*nav_session, flank_yaw_dx);
                        (void)nav_session->maybe_reprobe(ctx, /*stalled=*/true, /*target_missing=*/false);
                        nav_did_discrete_step = true;
                    }
                    ++res.flank_unsticks;
                    if (++flank_same_dir_fails >= 2) {
                        flank_dir = -flank_dir;
                        flank_same_dir_fails = 0;
                    }
                    stall_ticks = 0;
                }
            } else {
                stall_ticks = 0;
                if (mot > 4.5 || nav_me.r_edge >= 0.45) flank_same_dir_fails = 0;
            }
            if (!freeze_prev_anchor) {
                prev_frame = cap.value.clone();
                last_motion_t = now;
            }
        } else if (prev_frame.empty()) {
            prev_frame = cap.value.clone();
            last_motion_t = now;
        }

        // 节流 VO 卡死纠偏尝试（2s 间隔），避免 maybe_reprobe 处于限频窗口时每拍中断行走且无法刷新 StallDetector。
        if (has_nav && !nav_did_discrete_step && nav_session->is_stalled() &&
            (now - last_vo_stall_reprobe_t) >= 2.0) {
            last_vo_stall_reprobe_t = now;
            nav_track.flush_accessibility_pulse(
                stick.is_multitouch(), commanded_walk, walk_angle, walk_mag, stick.sprinting_state());
            commanded_walk = false;
            stick.release_move();
            stick.release_sprint_hold();
            (void)nav_session->maybe_reprobe(ctx, /*stalled=*/true, /*target_missing=*/false);
            nav_did_discrete_step = true;
        }

        nav_track.update_after_tick(stick, nav_did_discrete_step, commanded_walk, walk_angle, walk_mag,
                                    std::move(cap.value), ctx.clock->now_s(), stick.sprinting_state());
        ctx.clock->sleep_s(0.08);
    }

    nav_track.flush_pending_motion(ctx.clock->now_s());
    stick.release_all();
    res.elapsed_s = ctx.clock->now_s() - started;
    if (!res.arrived && res.message.empty()) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "信标寻路已手动停止";
        } else {
            res.message = "信标寻路超时未到达";
        }
    }
    return res;
}

} // namespace petit
