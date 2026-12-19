#include "explore_common.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/eat_service.hpp"
#include "petit/services/tool_service.hpp"
#include "petit/virtual_joystick.hpp"
#include "petit/water_vision.hpp"

namespace petit {

namespace detail {

RhythmSessionEnd run_single_rhythm_session(TaskContext& ctx,
                                           double replay_bias_s,
                                           int& bars_replayed,
                                           int& notes_played,
                                           Image* out_last_frame) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        return RhythmSessionEnd::NotEntered;
    }
    auto& rd = ctx.vision->rhythm;
    RhythmBanner phase = RhythmBanner::None;
    double phase_t = ctx.clock->now_s();
    double last_banner_t = phase_t;
    bool entered = false;

    std::vector<RhythmSample> samples;
    std::vector<std::pair<double, Image>> pose_hist;
    std::vector<RhythmNote> pending_notes;
    std::size_t next_note_idx = 0;

    auto key_point = [&](RhythmPose pose) -> Point {
        if (pose == RhythmPose::A) return ctx.mapper->point("rhythm_key_a");
        if (pose == RhythmPose::W) return ctx.mapper->point("rhythm_key_w");
        return ctx.mapper->point("rhythm_key_d");
    };

    while (!ctx.should_stop()) {
        const double now = ctx.clock->now_s();
        if (phase == RhythmBanner::Play && next_note_idx < pending_notes.size()) {
            const auto& nt = pending_notes[next_note_idx];
            const double fire_t = phase_t + nt.offset_s + replay_bias_s;
            const double dt = fire_t - now;
            if (dt <= RhythmDetector::kPlayCaptureLockoutS) {
                if (dt > 0.004) ctx.clock->sleep_s(dt - 0.004);
                while (ctx.clock->now_s() < fire_t && !ctx.should_stop()) ctx.clock->sleep_s(0.001);
                if (ctx.should_stop()) return RhythmSessionEnd::Stopped;
                const Point pt = key_point(nt.key);
                if (ctx.touch->down(0, pt.x, pt.y)) {
                    ctx.clock->sleep_s(RhythmDetector::kKeyHoldS);
                    if (ctx.touch->up(0)) ++notes_played;
                }
                ++next_note_idx;
                continue;
            }
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) return RhythmSessionEnd::CaptureFailed;
        if (ctx.should_stop()) return RhythmSessionEnd::Stopped;
        const ImageView fv = cap.value.view();
        const double t = ctx.clock->now_s();

        const RhythmBanner b = entered ? RhythmDetector::detect_banner_fast(fv, *ctx.mapper)
                                       : rd.detect_banner_confirmed(fv, *ctx.mapper);
        if (b != RhythmBanner::None) {
            last_banner_t = t;
            if (!entered) {
                entered = true;
                phase = b;
                phase_t = t;
                samples.clear();
                pose_hist.clear();
            } else if (b != phase && (t - phase_t) >= RhythmDetector::kMinBarSwitchS) {
                if (phase == RhythmBanner::Listen && b == RhythmBanner::Play) {
                    pending_notes = RhythmDetector::parse_listen_notes(samples, phase_t, t);
                    next_note_idx = 0;
                    if (!pending_notes.empty()) ++bars_replayed;
                } else if (b == RhythmBanner::Listen) {
                    samples.clear();
                    pose_hist.clear();
                    pending_notes.clear();
                    next_note_idx = 0;
                }
                phase = b;
                phase_t = t;
            }
        } else if (!entered) {
            if (out_last_frame != nullptr) *out_last_frame = std::move(cap.value);
            return RhythmSessionEnd::NotEntered;
        } else if ((t - last_banner_t) >= RhythmDetector::kNoBannerExitS) {
            return ctx.should_stop() ? RhythmSessionEnd::Stopped : RhythmSessionEnd::Completed;
        }

        if (phase == RhythmBanner::Listen && rd.has_host_templates()) {
            const Image hgray = to_gray8(fv.subview(ctx.mapper->roi("rhythm_host")));
            const double motion = RhythmDetector::compute_pose_motion(hgray.view(), pose_hist, t);
            pose_hist.emplace_back(t, hgray.clone());
            while (pose_hist.size() > 10 && (t - pose_hist.front().first) > 0.14) pose_hist.erase(pose_hist.begin());
            const auto pr = rd.match_host_pose(fv, *ctx.mapper);
            samples.push_back({t, pr.pose, pr.score, pr.margin(), motion});
        }
        ctx.clock->sleep_s(0.015);
    }
    return RhythmSessionEnd::Stopped;
}

} // namespace detail

// ---- PetitAutoPickup（薄壳委托 run_exploration_assist） ----

AutoPickupConfig AutoPickupConfig::from_json(std::string_view json_text) {
    AutoPickupConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (const auto* v = o.find("pickup_mode"); v && v->is_string()) {
        cfg.pickup_mode = pickup_trigger_mode_to_string(parse_pickup_trigger_mode(v->as_string()));
    }
    if (const auto* v = o.find("allow_pick"); v && v->is_bool()) cfg.allow_pick = v->as_bool();
    if (const auto* v = o.find("allow_harvest"); v && v->is_bool()) cfg.allow_harvest = v->as_bool();
    if (const auto* v = o.find("allow_open"); v && v->is_bool()) cfg.allow_open = v->as_bool();
    if (const auto* v = o.find("allow_snowball"); v && v->is_bool()) {
        cfg.allow_snowball = v->as_bool();
        cfg.block_snowball = !cfg.allow_snowball;
    } else if (const auto* v2 = o.find("block_snowball"); v2 && v2->is_bool()) {
        cfg.block_snowball = v2->as_bool();
        cfg.allow_snowball = !cfg.block_snowball;
    }
    if (const auto* v = o.find("whitelist"); v && v->is_string()) cfg.whitelist = v->as_string();
    if (const auto* v = o.find("blacklist"); v && v->is_string()) cfg.blacklist = v->as_string();
    if (const auto* v = o.find("max_minutes"); v && v->is_number()) cfg.max_minutes = std::clamp(v->as_double(0.0), 0.0, 480.0);
    return cfg;
}

ExplorationAssistResult run_auto_pickup(TaskContext& ctx, const AutoPickupConfig& cfg) {
    ExplorationAssistConfig e{};
    e.enable_rhythm = e.enable_dialogue = e.enable_auto_eat = e.enable_auto_reel = false;
    e.enable_auto_jump = e.enable_tongs = e.enable_bug_catch = e.enable_cooking = false;
    e.enable_pickup = true;
    e.pickup_mode = cfg.pickup_mode;
    e.pickup_allow_pick = cfg.allow_pick;
    e.pickup_allow_harvest = cfg.allow_harvest;
    e.pickup_allow_snowball = cfg.allow_snowball || !cfg.block_snowball;
    e.pickup_allow_open = cfg.allow_open;
    e.block_snowball = !e.pickup_allow_snowball;
    e.pickup_whitelist = cfg.whitelist;
    e.pickup_blacklist = cfg.blacklist;
    e.max_minutes = cfg.max_minutes;
    e.max_ticks = cfg.max_ticks;
    return run_exploration_assist(ctx, e);
}

// ---- PetitAutoBugCatch / PetitAutoTongs（统一 L2 ToolService + AutoEatService 薄壳） ----

YellowCatchTaskConfig YellowCatchTaskConfig::from_json(std::string_view json_text) {
    YellowCatchTaskConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (const auto* v = o.find("max_catches"); v && v->is_number()) cfg.max_catches = std::clamp(v->as_int(0), 0, 200);
    if (const auto* v = o.find("auto_eat"); v && v->is_bool()) cfg.auto_eat = v->as_bool();
    if (const auto* v = o.find("max_minutes"); v && v->is_number()) cfg.max_minutes = std::clamp(v->as_double(0.0), 0.0, 480.0);
    if (const auto* v = o.find("use_cached_map"); v && v->is_bool()) cfg.use_cached_map = v->as_bool();
    if (const auto* v = o.find("island_id"); v && v->is_string()) cfg.island_id = v->as_string();
    return cfg;
}

namespace {

ExplorationAssistResult run_yellow_single(TaskContext& ctx, const YellowCatchTaskConfig& cfg, bool is_bug) {
    ExplorationAssistResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    const std::string label = is_bug ? "自动捕虫" : "自动赶海钳";
    detail::emit_info(ctx, "开始" + label + "监听（目标=" +
                               (cfg.max_catches > 0 ? (std::to_string(cfg.max_catches) + " 次") : std::string("持续")) + "）");

    const char* const task_tag = is_bug ? "bug_catch" : "tongs";
    const char* const patrol_status = is_bug ? "bug_patrol" : "tongs_patrol";
    const char* const hit_status = is_bug ? "bug_catch_hit" : "tongs_catch_hit";
    const services::ToolKind tool_kind = is_bug ? services::ToolKind::BugNet : services::ToolKind::Tongs;

    nav::NavSession nav;
    std::optional<VirtualJoystick> joy;
    std::vector<nav::TileCoord> waypoints;
    std::size_t wp_idx = 0;
    int wp_stall_steps = 0;
    std::int64_t last_override_rev = 0;

    services::AutoEatService eat_service{};
    if (ctx.food != nullptr) eat_service.bag_backoff() = ctx.food->bag_backoff();
    services::ToolService tool_service{};
    services::ServiceContext yellow_sctx = detail::make_service_context(ctx);
    std::uint64_t frame_seq = 0;
    {
        nav::NavSessionOptions opt{};
        opt.use_cached_map = cfg.use_cached_map;
        opt.island_id = cfg.island_id;
        if (nav.try_attach(ctx, task_tag, opt)) {
            joy.emplace(*ctx.touch, *ctx.mapper, *ctx.clock);
            last_override_rev = nav.overrides().revision;
            waypoints = nav.build_patrol_waypoints(task_tag, /*stride_tiles=*/6, /*max_points=*/32);
        }
    }
    explore::NavSessionExitGuard nav_exit_guard{ctx, nav, joy, task_tag};

    const double deadline = (cfg.max_minutes > 0.0) ? (ctx.clock->now_s() + cfg.max_minutes * 60.0) : 1e18;
    double last_hit = -1e9;
    int ticks = 0;
    NetworkReconnectGuard net_guard{};
    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        if (cfg.max_ticks > 0 && ticks >= cfg.max_ticks) break;
        ++ticks;
        const int caught = is_bug ? res.bugs_caught : res.tongs_caught;
        if (cfg.max_catches > 0 && caught >= cfg.max_catches) break;

        if (nav.active()) {
            nav.poll_overrides();
            if (nav.overrides().revision != last_override_rev) {
                last_override_rev = nav.overrides().revision;
                waypoints = nav.build_patrol_waypoints(task_tag, /*stride_tiles=*/6, /*max_points=*/32);
                wp_idx = 0;
                wp_stall_steps = 0;
            }
        }

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        if (const int net_rc = explore::check_network_result(
                ctx, net_guard, cap.value.view(), res, joy.has_value() ? &(*joy) : nullptr);
            net_rc < 0) {
            break;
        } else if (net_rc > 0) {
            continue;
        }

        perception::FramePerception fp;
        fp.reset_for_frame(cap.value.view(), ++frame_seq);
        if (cfg.auto_eat && ctx.food && !is_map_overlay_frame(cap.value.view())) {
            auto& backoff = ctx.food->bag_backoff();
            eat_service.bag_backoff() = backoff;
            services::GuardPolicy eat_policy = services::GuardPolicy::standard();
            eat_policy.release_joystick = [&]() { if (joy.has_value()) joy->release_move(); };
            const double eat_now = ctx.clock->now_s();
            if (eat_service.evaluate_stamina(yellow_sctx, fp, eat_policy, eat_now).should_execute()) {
                const auto er = eat_service.execute_eat(yellow_sctx, fp, eat_policy, eat_now, false);
                backoff = eat_service.bag_backoff();
                if (er.outcome == services::EatOutcome::AteRestored) ++res.eat_actions;
                else if (er.outcome == services::EatOutcome::CaptureFailed) {
                    res.ok = false;
                    res.message = "补食截屏失败";
                    break;
                }
                if (ctx.should_stop()) break;
                if (er.outcome != services::EatOutcome::Deferred &&
                    er.outcome != services::EatOutcome::PolicyDisabled &&
                    er.outcome != services::EatOutcome::NotNeeded &&
                    !er.hud_pre_blocked && !er.slot_hidden_deferred) {
                    cap = ctx.frames->capture();
                    if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
                    fp.reset_for_frame(cap.value.view(), ++frame_seq);
                }
            }
        }

        const double now = ctx.clock->now_s();
        bool caught_this_tick = false;
        if ((now - last_hit) >= 0.75) {
            if (const auto hit = tool_service.detect_yellow_catch(yellow_sctx, fp, tool_kind); hit.has_value()) {
                if (joy.has_value()) joy->release_move();
                caught_this_tick = true;
                int& cnt_ref = is_bug ? res.bugs_caught : res.tongs_caught;
                const auto eo = explore::execute_yellow_catch_hold(
                    ctx, tool_service, yellow_sctx, frame_seq, is_bug, hit->center, label,
                    is_bug ? "auto_bug_catch" : "auto_tongs", cnt_ref, last_hit, /*warn_on_unconfirmed=*/true);
                if (eo.capture_failed) { res.ok = false; res.message = label + "捕获确认截屏失败"; break; }
                if (eo.confirmed && !ctx.should_stop() && nav.active()) {
                    nav.notify_event_completed();
                    nav.publish_state(hit_status, std::nullopt, {}, false);
                }
            }
        }

        if (!caught_this_tick && nav.active() && joy.has_value() && !ctx.should_stop()) {
            if (!waypoints.empty()) {
                if (wp_idx >= waypoints.size()) { wp_idx = 0; wp_stall_steps = 0; }
                const nav::Pose2D pose = nav.pose();
                bool has_target = false;
                for (std::size_t scanned = 0; scanned < waypoints.size(); ++scanned) {
                    if (std::hypot(waypoints[wp_idx].center_x() - pose.x, waypoints[wp_idx].center_y() - pose.y) > 1.2) {
                        has_target = true;
                        break;
                    }
                    wp_idx = (wp_idx + 1u) % waypoints.size();
                    wp_stall_steps = 0;
                }
                if (has_target) {
                    const nav::TileCoord wp = waypoints[wp_idx];
                    std::vector<nav::TileCoord> path = nav.plan_path_to(wp);
                    if (path.empty()) {
                        if (nav.maybe_reprobe(ctx, nav.is_stalled(), true)) path = nav.plan_path_to(wp);
                        if (path.empty()) { wp_idx = (wp_idx + 1u) % waypoints.size(); wp_stall_steps = 0; }
                    }
                    if (!path.empty() && !ctx.should_stop()) {
                        const nav::Pose2D pre = nav.pose();
                        const double before_dist = std::hypot(wp.center_x() - pre.x, wp.center_y() - pre.y);
                        Image cur_frame;
                        const bool reached = nav.step_along_path(ctx, *joy, cap.value, cur_frame, path, 1, patrol_status);
                        const nav::Pose2D after = nav.pose();
                        const double after_dist = std::hypot(wp.center_x() - after.x, wp.center_y() - after.y);
                        if (reached || after_dist <= 1.2) {
                            wp_idx = (wp_idx + 1u) % waypoints.size();
                            wp_stall_steps = 0;
                        } else if (nav.is_stalled() || (before_dist - after_dist) < 0.15) {
                            if (++wp_stall_steps >= 10) {
                                wp_idx = (wp_idx + 1u) % waypoints.size();
                                wp_stall_steps = 0;
                            }
                        } else {
                            wp_stall_steps = 0;
                        }
                        (void)nav.maybe_reprobe(ctx, nav.is_stalled(), false);
                    }
                } else {
                    nav.publish_state(patrol_status, waypoints[wp_idx], {}, false);
                }
            } else {
                nav.publish_state(patrol_status, std::nullopt, {}, false);
            }
        }
        ctx.clock->sleep_s(0.10);
    }

    if (res.message.empty()) {
        if (ctx.should_stop()) { res.ok = false; res.message = "已手动停止"; }
        else { res.message = label + "结束"; }
    }
    return res;
}

} // namespace

ExplorationAssistResult run_auto_bug_catch(TaskContext& ctx, const YellowCatchTaskConfig& cfg) {
    return run_yellow_single(ctx, cfg, /*is_bug=*/true);
}

ExplorationAssistResult run_auto_tongs(TaskContext& ctx, const YellowCatchTaskConfig& cfg) {
    return run_yellow_single(ctx, cfg, /*is_bug=*/false);
}

// ---- PetitAutoRhythm ----

AutoRhythmConfig AutoRhythmConfig::from_json(std::string_view json_text) {
    AutoRhythmConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (const auto* v = o.find("max_songs"); v && v->is_number()) cfg.max_songs = std::clamp(v->as_int(0), 0, 50);
    if (const auto* v = o.find("replay_bias_ms"); v && v->is_number()) cfg.replay_bias_ms = std::clamp(v->as_int(-15), -100, 100);
    return cfg;
}

AutoRhythmResult run_auto_rhythm(TaskContext& ctx, const AutoRhythmConfig& cfg) {
    AutoRhythmResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    detail::emit_info(ctx, "开始节拍演奏监听（目标=" +
                               (cfg.max_songs > 0 ? (std::to_string(cfg.max_songs) + " 曲") : std::string("持续")) +
                               "，偏移 " + std::to_string(cfg.replay_bias_ms) + "ms）");
    const double bias_s = static_cast<double>(cfg.replay_bias_ms) / 1000.0;
    const double started = ctx.clock->now_s();
    NetworkReconnectGuard net_guard{};
    while (!ctx.should_stop()) {
        if (cfg.max_songs > 0 && res.songs_completed >= cfg.max_songs) break;
        if (cfg.max_wait_s > 0.0 && (ctx.clock->now_s() - started) >= cfg.max_wait_s) break;

        Image idle_frame;
        const auto rhythm_end =
            detail::run_single_rhythm_session(ctx, bias_s, res.bars_replayed, res.notes_played, &idle_frame);
        if (rhythm_end == detail::RhythmSessionEnd::Completed) {
            ++res.songs_completed;
            detail::emit_ok(ctx, "完成第 " + std::to_string(res.songs_completed) + " 曲（累计小节 " +
                                     std::to_string(res.bars_replayed) + " / 音符 " +
                                     std::to_string(res.notes_played) + "）");
            if (!ctx.should_stop()) ctx.clock->sleep_s(1.0);
        } else if (rhythm_end == detail::RhythmSessionEnd::CaptureFailed) {
            res.ok = false;
            res.message = "节拍演奏截屏失败";
            break;
        } else if (rhythm_end == detail::RhythmSessionEnd::Stopped) {
            break;
        } else {
            if (!idle_frame.empty()) {
                const int net_rc = explore::check_network_result(ctx, net_guard, idle_frame.view(), res);
                if (net_rc < 0) break;
                if (net_rc > 0) continue;
            }
            ctx.clock->sleep_s(0.10);
        }
    }
    if (res.message.empty()) {
        if (ctx.should_stop()) { res.ok = false; res.message = "节拍演奏已手动停止"; }
        else { res.message = "节拍演奏完成"; }
    }
    res.message += "：曲数 " + std::to_string(res.songs_completed) +
                   "，小节 " + std::to_string(res.bars_replayed) +
                   "，音符 " + std::to_string(res.notes_played);
    return res;
}

} // namespace petit
