#include "explore_common.hpp"
#include "rhythm_session.hpp"
#include "../task_service_bundle.hpp"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "petit/common/runtime/runtime_env.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/png_loader.hpp"
#include "petit/rhythm_audio.hpp"
#include "petit/rhythm_free_press.hpp"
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
                                           Image* out_last_frame,
                                           RhythmAudioRuntime* audio_rt,
                                           const SongCard* song_card,
                                           double audio_replay_bias_s,
                                           const RhythmChartLibrary* charts,
                                           double capture_lag_s) {
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        return RhythmSessionEnd::NotEntered;
    }
    auto& rd = ctx.vision->rhythm;
    RhythmBanner phase = RhythmBanner::None;
    double phase_t = ctx.clock->now_s();
    double last_banner_t = phase_t;
    double session_started_t = phase_t;
    bool entered = false;

    bool audio_active = false;
    bool phase_seen = false;
    std::unique_ptr<RhythmVisionChart> vision_chart;
    struct AudioSessionGuard {
        RhythmAudioRuntime* rt = nullptr;
        bool* active = nullptr;
        ~AudioSessionGuard() {
            if (rt != nullptr && active != nullptr && *active) {
                rt->end_session();
                *active = false;
            }
        }
    } audio_guard{audio_rt, &audio_active};

    enum class PendingSource { Visual, Audio, Chart };
    struct ScheduledNote {
        double offset_s = 0.0;
        RhythmPose key = RhythmPose::A;
        PendingSource source = PendingSource::Visual;
    };

    std::vector<RhythmSample> samples;
    std::vector<std::pair<double, Image>> pose_hist;
    std::vector<ScheduledNote> pending_notes;
    std::size_t next_note_idx = 0;

    std::vector<double> measured_bars;
    std::optional<RoundPlan> round_plan;
    double round_listen_t = 0.0;
    double round_listen_bar = 0.0;
    int chart_settled = -1;
    std::optional<double> round_whoosh;
    std::optional<double> round_bar;
    std::optional<double> round_start;
    double round_bar_correction = 0.0;
    bool round_is_audio_detected = false;

    auto key_point = [&](RhythmPose pose) -> Point {
        if (pose == RhythmPose::A) return ctx.mapper->point("rhythm_key_a");
        if (pose == RhythmPose::W) return ctx.mapper->point("rhythm_key_w");
        return ctx.mapper->point("rhythm_key_d");
    };

    auto build_audio_detected_notes = [&](double listen_start_s, double bar_dur_s) {
        std::vector<ScheduledNote> out;
        round_whoosh.reset();
        round_bar.reset();
        round_start.reset();
        round_bar_correction = 0.0;
        if (!audio_active || audio_rt == nullptr) return out;
        const auto clock_offset = audio_rt->clock_offset();
        if (!clock_offset.has_value()) return out;
        double canonical_bar = audio_rt->bar_period().value_or(bar_dur_s);
        if (canonical_bar <= 0.0) canonical_bar = bar_dur_s;
        round_bar_correction = canonical_bar - bar_dur_s;
        const double whoosh_t = listen_start_s - *clock_offset;
        round_whoosh = whoosh_t;
        round_bar = bar_dur_s;
        round_start = listen_start_s;
        const auto det_notes = audio_rt->notes_for_session(listen_start_s, bar_dur_s);
        const double shift = audio_replay_bias_s - replay_bias_s;
        out.reserve(det_notes.size());
        for (const auto& n : det_notes) {
            out.push_back(ScheduledNote{
                (n.t_s - whoosh_t) + shift + round_bar_correction,
                n.key,
                PendingSource::Audio,
            });
        }
        return out;
    };

    auto build_chart_notes = [&](const RoundPlan& plan, double play_start_s) {
        std::vector<ScheduledNote> out;
        const double clock_offset = (audio_rt != nullptr) ? audio_rt->clock_offset().value_or(0.0) : 0.0;
        out.reserve(plan.notes.size());
        for (const auto& n : plan.notes) {
            out.push_back(ScheduledNote{
                (n.t_s + clock_offset + plan.bar_s + audio_replay_bias_s) - play_start_s - replay_bias_s,
                n.key,
                PendingSource::Chart,
            });
        }
        return out;
    };

    auto append_late_audio_notes = [&]() {
        if (!audio_active || audio_rt == nullptr || !round_is_audio_detected) return;
        if (!round_start.has_value() || !round_bar.has_value() || !round_whoosh.has_value()) return;
        const auto det_notes = audio_rt->notes_for_session(*round_start, *round_bar);
        if (det_notes.empty()) return;
        const double shift = audio_replay_bias_s - replay_bias_s;
        for (const auto& n : det_notes) {
            const double offset = (n.t_s - *round_whoosh) + shift + round_bar_correction;
            bool dup = false;
            for (const auto& existing : pending_notes) {
                if (std::abs(existing.offset_s - offset) < 0.02 && existing.key == n.key) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            std::size_t pos = pending_notes.size();
            while (pos > 0 && pending_notes[pos - 1].offset_s > offset) {
                --pos;
            }
            if (pos < next_note_idx) continue;
            if (pos > 0 && (offset - pending_notes[pos - 1].offset_s) < 0.09) continue;
            if (pos < pending_notes.size() && (pending_notes[pos].offset_s - offset) < 0.09) continue;
            pending_notes.insert(pending_notes.begin() + static_cast<std::ptrdiff_t>(pos),
                                 ScheduledNote{offset, n.key, PendingSource::Audio});
        }
    };

    auto settle_chart_note = [&]() {
        if (!audio_active || audio_rt == nullptr || !round_plan.has_value()) return;
        if (next_note_idx == 0 && round_plan->provisional) {
            auto fresh = audio_rt->chart_round(round_listen_t, round_listen_bar);
            if (!fresh.has_value()) {
                round_plan.reset();
                pending_notes = build_audio_detected_notes(round_listen_t, round_listen_bar);
                round_is_audio_detected = true;
                return;
            }
            round_plan = std::move(*fresh);
            pending_notes = build_chart_notes(*round_plan, phase_t);
            return;
        }
        round_plan = audio_rt->chart_keys(*round_plan);
        const std::size_t lim = std::min(pending_notes.size(), round_plan->notes.size());
        for (std::size_t i = next_note_idx; i < lim; ++i) {
            pending_notes[i].key = round_plan->notes[i].key;
        }
    };

    auto song_still_starting = [&](double ts_s) -> bool {
        if (phase_seen || audio_rt == nullptr || (ts_s - session_started_t) >= kRhythmStartSilenceGraceS) {
            return false;
        }
        const auto last = audio_rt->last_note_at();
        return last.has_value() && (ts_s - *last) < RhythmDetector::kNoBannerExitS;
    };

    while (!ctx.should_stop()) {
        const double now = ctx.clock->now_s();

        if (audio_active && phase == RhythmBanner::Play) {
            append_late_audio_notes();
        }

        // 演奏回放阶段：音符前 PLAY_CAPTURE_LOCKOUT_SEC(95ms) 禁阻塞截屏，最后 4ms 紧对齐。
        // #1237：视觉模式按键额外提前 capture_lag_s（实测约 70 ms）补偿截屏管线滞后。
        if (phase == RhythmBanner::Play && next_note_idx < pending_notes.size()) {
            const auto nt = pending_notes[next_note_idx];
            const double vis_lead = (nt.source == PendingSource::Visual) ? capture_lag_s : 0.0;
            const double fire_t = phase_t + nt.offset_s + replay_bias_s - vis_lead;
            const double dt = fire_t - now;
            if ((nt.source == PendingSource::Chart || nt.source == PendingSource::Audio) &&
                dt < -kRhythmChartLateSkipS) {
                ++next_note_idx;
                continue;
            }
            if (nt.source == PendingSource::Chart &&
                static_cast<int>(next_note_idx) > chart_settled &&
                dt <= RhythmDetector::kPlayCaptureLockoutS) {
                chart_settled = static_cast<int>(next_note_idx);
                settle_chart_note();
                continue;
            }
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

        RhythmBanner b = RhythmBanner::None;
        double t = ctx.clock->now_s();
        Image captured_frame;
        bool has_frame = false;

        if (audio_active && !audio_rt->available()) {
            emit_info(ctx, "节拍演奏：音频流中断，回退视觉识别");
            audio_rt->end_session();
            audio_active = false;
            round_plan.reset();
            round_is_audio_detected = false;
        }

        if (audio_active) {
            const auto ap = audio_rt->banner_phase(t);
            if (ap == RhythmAudioPhase::End) {
                return RhythmSessionEnd::Completed;
            }
            if (ap == RhythmAudioPhase::Listen) {
                b = RhythmBanner::Listen;
            } else if (ap == RhythmAudioPhase::Play) {
                b = RhythmBanner::Play;
            } else {
                if ((t - last_banner_t) >= RhythmDetector::kNoBannerExitS && !song_still_starting(t)) {
                    return ctx.should_stop() ? RhythmSessionEnd::Stopped : RhythmSessionEnd::Completed;
                }
                ctx.clock->sleep_s(0.020);
                continue;
            }
        } else {
            auto cap = ctx.frames->capture();
            if (!cap.ok()) return RhythmSessionEnd::CaptureFailed;
            if (ctx.should_stop()) return RhythmSessionEnd::Stopped;
            captured_frame = std::move(cap.value);
            has_frame = true;
            t = ctx.clock->now_s();
            b = entered ? RhythmDetector::detect_banner_fast(captured_frame.view(), *ctx.mapper)
                        : rd.detect_banner_confirmed(captured_frame.view(), *ctx.mapper);
        }

        if (b != RhythmBanner::None) {
            last_banner_t = t;
            if (!entered) {
                entered = true;
                phase = b;
                phase_t = t;
                session_started_t = t;
                samples.clear();
                pose_hist.clear();
                if (audio_rt != nullptr && audio_rt->available()) {
                    std::optional<SongCard> sc_opt;
                    if (song_card != nullptr) sc_opt = *song_card;
                    audio_active = audio_rt->begin_session(t, t, b, sc_opt);
                    if (!audio_active && !audio_rt->error().empty()) {
                        emit_info(ctx, "节拍演奏：音频识别暂不可用（" + audio_rt->error() + "），回退视觉识别");
                    }
                }
                if (!audio_active && charts != nullptr && !charts->charts.empty()) {
                    std::optional<SongCard> sc_opt;
                    if (song_card != nullptr) sc_opt = *song_card;
                    vision_chart = std::make_unique<RhythmVisionChart>(*charts, sc_opt, t, b);
                }
            } else {
                phase_seen = true;
                if (b != phase && (t - phase_t) >= RhythmDetector::kMinBarSwitchS) {
                    if (!audio_active && vision_chart != nullptr) {
                        vision_chart->on_banner(t, b, bars_replayed);
                    }
                    if (phase == RhythmBanner::Listen && b == RhythmBanner::Play) {
                        const double raw_bar_dur = t - phase_t;
                        const auto [bar_dur, _sanitized] = sanitize_rhythm_bar_duration(
                            raw_bar_dur,
                            measured_bars,
                            audio_active ? audio_rt->bar_period() : std::nullopt);
                        if (raw_bar_dur >= 0.8 && raw_bar_dur <= 6.0) {
                            measured_bars.push_back(raw_bar_dur);
                        }
                        pending_notes.clear();
                        next_note_idx = 0;
                        round_plan.reset();
                        chart_settled = -1;
                        round_is_audio_detected = false;
                        round_listen_t = phase_t;
                        round_listen_bar = bar_dur;

                        if (audio_active) {
                            auto plan = audio_rt->chart_round(phase_t, bar_dur);
                            if (plan.has_value()) {
                                round_plan = std::move(*plan);
                                pending_notes = build_chart_notes(*round_plan, t);
                            } else {
                                pending_notes = build_audio_detected_notes(phase_t, bar_dur);
                                round_is_audio_detected = true;
                            }
                        } else {
                            auto vis_notes = RhythmDetector::parse_listen_notes(samples, phase_t, t);
                            // #776：慢速曲目首轮开场 3-2-1 倒计时校准。
                            if (bars_replayed == 0 && !vis_notes.empty()) {
                                auto [calibrated, _est_bar] =
                                    RhythmDetector::calibrate_initial_listen_notes(vis_notes, raw_bar_dur);
                                vis_notes = std::move(calibrated);
                            }
                            // #1237：视觉识别对齐内置预编码谱面（对不上时回退视觉解析音符）。
                            if (vision_chart != nullptr) {
                                if (auto planned = vision_chart->plan_round(
                                        bars_replayed + 1, phase_t, t, bar_dur, vis_notes);
                                    planned.has_value()) {
                                    vis_notes = std::move(*planned);
                                }
                            }
                            pending_notes.reserve(vis_notes.size());
                            for (const auto& vn : vis_notes) {
                                pending_notes.push_back(ScheduledNote{vn.offset_s, vn.key, PendingSource::Visual});
                            }
                        }
                        if (!pending_notes.empty() || round_plan.has_value()) {
                            ++bars_replayed;
                        }
                    } else if (b == RhythmBanner::Listen) {
                        samples.clear();
                        pose_hist.clear();
                        pending_notes.clear();
                        next_note_idx = 0;
                        round_plan.reset();
                        chart_settled = -1;
                        round_whoosh.reset();
                        round_bar.reset();
                        round_start.reset();
                        round_bar_correction = 0.0;
                        round_is_audio_detected = false;
                    }
                    phase = b;
                    phase_t = t;
                }
            }
        } else if (!entered) {
            if (out_last_frame != nullptr && has_frame) *out_last_frame = std::move(captured_frame);
            return RhythmSessionEnd::NotEntered;
        } else if ((t - last_banner_t) >= RhythmDetector::kNoBannerExitS) {
            return ctx.should_stop() ? RhythmSessionEnd::Stopped : RhythmSessionEnd::Completed;
        }

        if (!audio_active && has_frame && phase == RhythmBanner::Listen && rd.has_host_templates()) {
            const ImageView fv = captured_frame.view();
            const Image hgray = to_gray8(fv.subview(ctx.mapper->roi("rhythm_host")));
            const auto mm = RhythmDetector::compute_pose_motion_metrics(hgray.view(), pose_hist, t);
            pose_hist.emplace_back(t, hgray.clone());
            while (pose_hist.size() > 10 && (t - pose_hist.front().first) > 0.14) pose_hist.erase(pose_hist.begin());
            const auto pr = rd.match_host_pose(fv, *ctx.mapper);
            samples.push_back({t, pr.pose, pr.score, pr.margin(), mm.mean,
                               pr.primary_score, mm.local_p90, mm.is_duplicate, mm.valid});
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

    const double deadline = (cfg.max_minutes > 0.0) ? (ctx.clock->now_s() + cfg.max_minutes * 60.0) : 1e18;
    detail::TaskServiceBundle bundle(ctx, deadline);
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

    double last_hit = -1e9;
    int ticks = 0;
    detail::TransientCaptureTracker capture_tracker{};
    while (!bundle.stopped()) {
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

        Result<Image> cap = Result<Image>::failure("uninitialized");
        std::string cap_err;
        if (const auto ca = capture_tracker.capture(ctx, cap, cap_err);
            ca != detail::TransientCaptureAction::Ok) {
            if (joy.has_value()) joy->release_move();
            if (ca == detail::TransientCaptureAction::Retry) continue;
            res.ok = false;
            res.message = "截屏失败: " + cap_err;
            break;
        }
        if (const int net_rc = explore::check_network_result(
                ctx, bundle.network(), cap.value.view(), res, joy.has_value() ? &(*joy) : nullptr);
            net_rc < 0) {
            break;
        } else if (net_rc > 0) {
            continue;
        }

        auto& fp = bundle.reset_frame(cap.value.view());
        if (cfg.auto_eat && ctx.food && !is_map_overlay_frame(cap.value.view())) {
            services::GuardPolicy eat_policy = services::GuardPolicy::standard();
            eat_policy.release_joystick = [&]() { if (joy.has_value()) joy->release_move(); };
            const double eat_now = ctx.clock->now_s();
            if (bundle.evaluate_stamina_synced(eat_policy, eat_now).should_execute()) {
                const auto er = bundle.execute_eat_synced(eat_policy, eat_now, false);
                if (er.outcome == services::EatOutcome::AteRestored) ++res.eat_actions;
                else if (er.outcome == services::EatOutcome::CaptureFailed) {
                    if (capture_tracker.on_failure(ctx, "补食截屏失败", cap_err) ==
                        detail::TransientCaptureAction::Retry) {
                        continue;
                    }
                    res.ok = false;
                    res.message = "补食截屏失败";
                    break;
                }
                if (ctx.should_stop()) break;
                if (er.outcome != services::EatOutcome::Deferred &&
                    er.outcome != services::EatOutcome::PolicyDisabled &&
                    er.outcome != services::EatOutcome::NotNeeded &&
                    !er.hud_pre_blocked && !er.slot_hidden_deferred) {
                    if (const auto ca = capture_tracker.capture(ctx, cap, cap_err);
                        ca != detail::TransientCaptureAction::Ok) {
                        if (ca == detail::TransientCaptureAction::Retry) continue;
                        res.ok = false;
                        res.message = "截屏失败: " + cap_err;
                        break;
                    }
                    bundle.reset_frame(cap.value.view());
                }
            }
        }

        const double now = ctx.clock->now_s();
        bool caught_this_tick = false;
        if ((now - last_hit) >= 0.75) {
            if (const auto hit = bundle.tool().detect_yellow_catch(bundle.sctx(), fp, tool_kind); hit.has_value()) {
                if (joy.has_value()) joy->release_move();
                caught_this_tick = true;
                int& cnt_ref = is_bug ? res.bugs_caught : res.tongs_caught;
                const auto eo = explore::execute_yellow_catch_hold(
                    ctx, bundle.tool(), bundle.sctx(), bundle.frame_seq_ref(), is_bug, hit->center, label,
                    is_bug ? "auto_bug_catch" : "auto_tongs", cnt_ref, last_hit, /*warn_on_unconfirmed=*/true,
                    cap.value.view());
                if (eo.capture_failed) {
                    if (capture_tracker.on_failure(ctx, label + "捕获确认截屏失败", cap_err) ==
                        detail::TransientCaptureAction::Retry) {
                        continue;
                    }
                    res.ok = false;
                    res.message = label + "捕获确认截屏失败";
                    break;
                }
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
    if (const auto* v = o.find("enable_rhythm_audio"); v && v->is_bool()) cfg.enable_rhythm_audio = v->as_bool();
    if (const auto* v = o.find("enable_rhythm_free_press"); v && v->is_bool()) {
        cfg.enable_rhythm_free_press = v->as_bool();
        cfg.has_explicit_rhythm_free_press = true;
    }
    return cfg;
}

AutoRhythmResult run_auto_rhythm(TaskContext& ctx, const AutoRhythmConfig& cfg) {
    AutoRhythmResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    RhythmAudioScope rhythm_audio_scope(cfg.enable_rhythm_audio);
    RhythmAudioRuntime rhythm_audio;
    RhythmSongCardReader rhythm_song_card;
    if (cfg.enable_rhythm_audio && ctx.resolver != nullptr) {
        if (auto ar = rhythm_audio.init_from_resolver(*ctx.resolver); ar.ok()) {
            if (!rhythm_audio.library().charts.empty()) {
                rhythm_song_card.init(rhythm_audio.library(), *ctx.resolver);
            }
        }
    }
    detail::emit_info(ctx, "开始节拍演奏监听（目标=" +
                               (cfg.max_songs > 0 ? (std::to_string(cfg.max_songs) + " 曲") : std::string("持续")) +
                               "，偏移 " + std::to_string(cfg.replay_bias_ms) + "ms，音频识别=" +
                               (cfg.enable_rhythm_audio ? "开" : "关") + "）");
    const double bias_s = static_cast<double>(cfg.replay_bias_ms) / 1000.0;
    const double started = ctx.clock->now_s();
    // PR #1712 自由按键阶段试按提示默认关闭（opt-in，零默认开销），优先读任务参数并兼容环境变量回退；
    // 试按绝不写入正式节拍的 rhythm_acted 冷却，正式横幅触发时立即复位。
    const auto free_press_env = common::get_runtime_env("PETIT_RHYTHM_FREE_PRESS");
    const bool free_press_env_on =
        free_press_env.has_value() &&
        (*free_press_env == "1" || *free_press_env == "true" || *free_press_env == "TRUE");
    const bool rhythm_free_press_enabled =
        cfg.has_explicit_rhythm_free_press ? cfg.enable_rhythm_free_press : free_press_env_on;
    RhythmFreePressController free_press_ctrl;
    Image free_press_tpl;
    std::uint32_t free_press_rng = 0x51A7E3C9u;
    if (rhythm_free_press_enabled && ctx.resolver != nullptr) {
        if (auto p = ctx.resolver->resolve_image("rhythm/free_press_w.png"); p) {
            if (auto loaded = load_png_file(*p); loaded.ok()) {
                free_press_tpl = std::move(loaded.value);
            }
        }
        if (free_press_tpl.empty()) {
            detail::emit_info(ctx, "节拍演奏：缺少自由按键提示模板（rhythm/free_press_w.png），自由按键试按将跳过");
        }
    }
    NetworkReconnectGuard net_guard{};
    detail::TransientCaptureTracker capture_tracker{};
    while (!ctx.should_stop()) {
        if (cfg.max_songs > 0 && res.songs_completed >= cfg.max_songs) break;
        if (cfg.max_wait_s > 0.0 && (ctx.clock->now_s() - started) >= cfg.max_wait_s) break;

        Image idle_frame;
        std::optional<SongCard> taken_card;
        if (rhythm_audio.available() && rhythm_song_card.ready()) {
            if (auto cue = rhythm_audio.song_card_cue()) {
                rhythm_song_card.note_cue(*cue);
            }
            taken_card = rhythm_song_card.current(ctx.clock->now_s());
        }
        const auto rhythm_end = detail::run_single_rhythm_session(
            ctx,
            bias_s,
            res.bars_replayed,
            res.notes_played,
            &idle_frame,
            rhythm_audio.available() ? &rhythm_audio : nullptr,
            taken_card.has_value() ? &*taken_card : nullptr);
        if (rhythm_end == detail::RhythmSessionEnd::Completed) {
            free_press_ctrl.reset();
            capture_tracker.reset();
            if (rhythm_song_card.ready()) (void)rhythm_song_card.take(ctx.clock->now_s());
            ++res.songs_completed;
            detail::emit_ok(ctx, "完成第 " + std::to_string(res.songs_completed) + " 曲（累计小节 " +
                                     std::to_string(res.bars_replayed) + " / 音符 " +
                                     std::to_string(res.notes_played) + "）");
            if (!ctx.should_stop()) ctx.clock->sleep_s(1.0);
        } else if (rhythm_end == detail::RhythmSessionEnd::CaptureFailed) {
            free_press_ctrl.reset();
            if (rhythm_song_card.ready()) (void)rhythm_song_card.take(ctx.clock->now_s());
            std::string cap_err;
            if (capture_tracker.on_failure(ctx, "节拍演奏截屏失败", cap_err) ==
                detail::TransientCaptureAction::Retry) {
                continue;
            }
            res.ok = false;
            res.message = "节拍演奏截屏失败";
            break;
        } else if (rhythm_end == detail::RhythmSessionEnd::Stopped) {
            free_press_ctrl.reset();
            if (rhythm_song_card.ready()) (void)rhythm_song_card.take(ctx.clock->now_s());
            break;
        } else {
            if (!idle_frame.empty()) {
                capture_tracker.reset();
                if (rhythm_audio.available() && rhythm_song_card.ready()) {
                    if (auto card = rhythm_song_card.poll(
                            idle_frame.view(), ctx.clock->now_s(), *ctx.mapper, ctx.ocr)) {
                        detail::emit_info(ctx, "节拍演奏：读到本场曲目「" + card->label() + "」");
                    }
                }
                const int net_rc = explore::check_network_result(ctx, net_guard, idle_frame.view(), res);
                if (net_rc < 0) break;
                if (net_rc > 0) {
                    free_press_ctrl.reset();
                    continue;
                }
                if (rhythm_free_press_enabled && !free_press_tpl.empty()) {
                    const ImageView fv = idle_frame.view();
                    const double poll_now = ctx.clock->now_s();
                    const bool banner_fast_hit =
                        RhythmDetector::detect_banner_fast(fv, *ctx.mapper) != RhythmBanner::None;
                    const double fp_score =
                        detect_free_press_score(fv, free_press_tpl.view(), banner_fast_hit, ctx.mapper);
                    const bool fp_detected = fp_score >= kFreePressMatchThreshold;
                    const bool was_active = free_press_ctrl.active();
                    const auto keys =
                        free_press_ctrl.step(poll_now, fp_detected, banner_fast_hit, free_press_rng);
                    if (free_press_ctrl.active() != was_active) {
                        detail::emit_info(ctx, free_press_ctrl.active()
                                                   ? "节拍演奏：已进入自由按键阶段，自动试按提示生效中"
                                                   : "节拍演奏：已离开自由按键阶段");
                    }
                    // 自由按键试按绝不触发正式节奏冷却（rhythm_acted），确保下一帧横幅监听零延迟。
                    if (!keys.empty() && !ctx.should_stop()) {
                        for (std::size_t ki = 0u; ki < keys.size() && !ctx.should_stop(); ++ki) {
                            if (ki > 0u) {
                                ctx.clock->sleep_s(
                                    RhythmFreePressController::sample_combo_gap_s(free_press_rng));
                                if (ctx.should_stop()) break;
                            }
                            const Point pt = ctx.mapper->point(rhythm_free_key_to_point_slot(keys[ki]));
                            if (ctx.touch->down(0, pt.x, pt.y)) {
                                ctx.clock->sleep_s(RhythmDetector::kKeyHoldS);
                                (void)ctx.touch->up(0);
                            }
                        }
                    }
                }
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
