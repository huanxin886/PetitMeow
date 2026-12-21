#include "petit/tasks_v2.hpp"
#include "stamina_toast_latch.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <vector>

#include "petit/explore_auto_sprint.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/harvest_toast_ocr.hpp"
#include "petit/json_lite.hpp"
#include "petit/nav/nav_session.hpp"
#include "petit/network_recovery.hpp"
#include "petit/rhythm_audio.hpp"
#include "petit/shop_craft.hpp"
#include "petit/virtual_joystick.hpp"

namespace petit {

namespace {

std::string sanitize_tag(std::string_view tag) {
    std::string out;
    for (char c : tag) {
        const unsigned char u = static_cast<unsigned char>(c);
        if ((u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z') || (u >= '0' && u <= '9') ||
            c == '_' || c == '-') {
            out.push_back(c);
        }
    }
    return out.empty() ? std::string("manual") : out;
}

} // namespace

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
                if (dt > 0.004) {
                    ctx.clock->sleep_s(dt - 0.004);
                }
                while (ctx.clock->now_s() < fire_t && !ctx.should_stop()) {
                    ctx.clock->sleep_s(0.001);
                }
                // 等待循环退出后立即复查停止信号，防止停止后仍多打一拍或虚增计数。
                if (ctx.should_stop()) {
                    return RhythmSessionEnd::Stopped;
                }
                const Point pt = key_point(nt.key);
                if (ctx.touch->down(0, pt.x, pt.y)) {
                    ctx.clock->sleep_s(RhythmDetector::kKeyHoldS);
                    const bool up_ok = ctx.touch->up(0);
                    if (up_ok) {
                        ++notes_played;
                    }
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
            if (!cap.ok()) {
                return RhythmSessionEnd::CaptureFailed;
            }
            if (ctx.should_stop()) {
                return RhythmSessionEnd::Stopped;
            }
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
                            // #1237：视觉识别对齐 24 首内置预编码谱面（对不上时回退视觉解析音符）。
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
            if (out_last_frame != nullptr && has_frame) {
                *out_last_frame = std::move(captured_frame);
            }
            return RhythmSessionEnd::NotEntered;
        } else if ((t - last_banner_t) >= RhythmDetector::kNoBannerExitS) {
            return ctx.should_stop() ? RhythmSessionEnd::Stopped : RhythmSessionEnd::Completed;
        }

        if (!audio_active && has_frame && phase == RhythmBanner::Listen && rd.has_host_templates()) {
            const ImageView fv = captured_frame.view();
            const Rect host_roi = ctx.mapper->roi("rhythm_host");
            const Image hgray = to_gray8(fv.subview(host_roi));
            const auto mm = RhythmDetector::compute_pose_motion_metrics(hgray.view(), pose_hist, t);
            pose_hist.emplace_back(t, hgray.clone());
            while (pose_hist.size() > 10 && (t - pose_hist.front().first) > 0.14) {
                pose_hist.erase(pose_hist.begin());
            }
            const auto pr = rd.match_host_pose(fv, *ctx.mapper);
            samples.push_back({t, pr.pose, pr.score, pr.margin(), mm.mean,
                               pr.primary_score, mm.local_p90, mm.is_duplicate, mm.valid});
        }

        ctx.clock->sleep_s(0.015);
    }
    return RhythmSessionEnd::Stopped;
}

} // namespace detail

namespace {

// #375 拾取触发模式执行器（tap 点按 / hold 长按采集花卉 / step_forward 向前一步砍树拾取）。
bool execute_pickup_trigger(TaskContext& ctx, const Point& tap_pt, PickupTriggerMode mode) {
    if (!ctx.touch || !ctx.clock || !ctx.mapper) return false;
    constexpr double kPickupHoldS = 0.65;
    constexpr double kStepForwardS = 0.22;
    constexpr double kStepSettleS = 0.06;

    if (mode == PickupTriggerMode::Hold) {
        return detail::hold_click_action(ctx, tap_pt, kPickupHoldS);
    }
    if (mode == PickupTriggerMode::StepForward) {
        const bool first_ok = detail::hold_click_action(ctx, tap_pt, kPickupHoldS);
        if (!first_ok || ctx.should_stop()) {
            return first_ok;
        }
        VirtualJoystick stick(*ctx.touch, *ctx.mapper, *ctx.clock);
        (void)stick.step_move(-VirtualJoystick::kPi * 0.5, 1.0, kStepForwardS, /*release_after=*/true);
        if (ctx.should_stop()) {
            return true;
        }
        ctx.clock->sleep_s(kStepSettleS);
        if (!ctx.should_stop()) {
            (void)detail::hold_click_action(ctx, tap_pt, kPickupHoldS);
        }
        return true;
    }
    return ctx.touch->click(tap_pt.x, tap_pt.y);
}

// 长按捕虫/赶海钳释放后校验捕获反馈（奖励弹窗/捕获提示）或原位置黄标消失，防空挥与停控误计数。
bool has_yellow_catch_feedback_ocr(TaskContext& ctx, const ImageView& fv) {
    if (!ctx.ocr || !ctx.mapper || fv.empty()) return false;
    const auto prompt_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_prompt"));
    const auto title_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("reward_title"));
    if (ClaimVision::is_reward_popup_prompt(prompt_hits) ||
        ClaimVision::is_reward_popup_title(title_hits)) {
        return true;
    }
    const auto toast_hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("center_toast"));
    return detail::find_ocr_any(toast_hits, {"获得", "捕获", "新收录", "新图鉴", "已存入"}).has_value();
}

bool confirm_yellow_catch_after_hold(TaskContext& ctx,
                                     bool is_bug,
                                     const YellowCatchHit& pre_hit,
                                     bool* out_capture_failed) {
    if (out_capture_failed) *out_capture_failed = false;
    if (!ctx.frames || !ctx.clock || !ctx.mapper || !ctx.vision || ctx.should_stop()) {
        return false;
    }
    const double s = std::max(0.25, ctx.mapper->scale());
    const double same_target_tol = 80.0 * s;
    for (int poll = 0; poll < 2 && !ctx.should_stop(); ++poll) {
        ctx.clock->sleep_s(0.15);
        if (ctx.should_stop()) return false;
        auto post_cap = ctx.frames->capture();
        if (!post_cap.ok() || post_cap.value.empty()) {
            if (out_capture_failed) *out_capture_failed = true;
            return false;
        }
        const ImageView pfv = post_cap.value.view();
        if (has_yellow_catch_feedback_ocr(ctx, pfv)) {
            return true;
        }
        const auto post_hit = is_bug ? ctx.vision->yellow_catch.detect_bug(pfv, *ctx.mapper)
                                     : ctx.vision->yellow_catch.detect_tongs(pfv, *ctx.mapper);
        if (!post_hit.has_value()) {
            return true;
        }
        const double dist = std::hypot(static_cast<double>(post_hit->center.x - pre_hit.center.x),
                                       static_cast<double>(post_hit->center.y - pre_hit.center.y));
        if (dist > same_target_tol) {
            return true;
        }
    }
    return false;
}

} // namespace

// ---- PetitExplorationAssist（#17 11 级优先级 + 保护期/冷却调度） ----

ExplorationAssistConfig ExplorationAssistConfig::from_json(std::string_view json_text) {
    ExplorationAssistConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    auto gb = [&](const char* k, bool& dst) {
        if (const auto* v = o.find(k); v && v->is_bool()) dst = v->as_bool();
    };
    gb("enable_rhythm", cfg.enable_rhythm);
    gb("enable_rhythm_audio", cfg.enable_rhythm_audio);
    gb("enable_dialogue", cfg.enable_dialogue);
    gb("enable_auto_eat", cfg.enable_auto_eat);
    gb("enable_auto_reel", cfg.enable_auto_reel);
    gb("enable_pickup", cfg.enable_pickup);
    gb("enable_auto_jump", cfg.enable_auto_jump);
    gb("enable_auto_sprint", cfg.enable_auto_sprint);
    gb("enable_tongs", cfg.enable_tongs);
    gb("enable_bug_catch", cfg.enable_bug_catch);
    gb("enable_cooking", cfg.enable_cooking);
    gb("enable_crafting", cfg.enable_crafting);
    gb("enable_footprints", cfg.enable_footprints);
    gb("enable_encyclopedia", cfg.enable_encyclopedia);
    gb("allow_pick", cfg.pickup_allow_pick);
    gb("allow_harvest", cfg.pickup_allow_harvest);
    gb("allow_open", cfg.pickup_allow_open);
    // 雪球开关：同时支持活跃配置键 allow_snowball 与 block_snowball。
    if (const auto* v = o.find("allow_snowball"); v && v->is_bool()) {
        cfg.pickup_allow_snowball = v->as_bool();
        cfg.block_snowball = !cfg.pickup_allow_snowball;
    } else if (const auto* v2 = o.find("block_snowball"); v2 && v2->is_bool()) {
        cfg.block_snowball = v2->as_bool();
        cfg.pickup_allow_snowball = !cfg.block_snowball;
    }
    if (const auto* v = o.find("pickup_mode"); v && v->is_string()) {
        cfg.pickup_mode = pickup_trigger_mode_to_string(parse_pickup_trigger_mode(v->as_string()));
    }
    gb("pause_on_choice", cfg.pause_on_choice);
    gb("dialogue_skip_npc_menu", cfg.dialogue_skip_npc_menu);
    if (const auto* v = o.find("dialogue_choice_blacklist"); v && v->is_string()) {
        cfg.dialogue_choice_blacklist = v->as_string();
    }
    if (const auto* v = o.find("pickup_whitelist"); v && v->is_string()) cfg.pickup_whitelist = v->as_string();
    if (const auto* v = o.find("pickup_blacklist"); v && v->is_string()) cfg.pickup_blacklist = v->as_string();
    if (const auto* v = o.find("max_minutes"); v && v->is_number()) {
        cfg.max_minutes = std::clamp(v->as_double(0.0), 0.0, 480.0);
    }
    return cfg;
}

ExplorationAssistResult run_exploration_assist(TaskContext& ctx, const ExplorationAssistConfig& cfg) {
    ExplorationAssistResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }

    PickupFilterConfig pfilter{};
    pfilter.allow_pick = cfg.pickup_allow_pick;
    pfilter.allow_harvest = cfg.pickup_allow_harvest;
    pfilter.allow_snowball = cfg.pickup_allow_snowball || !cfg.block_snowball;
    pfilter.allow_open = cfg.pickup_allow_open;
    pfilter.block_snowball = !pfilter.allow_snowball;
    pfilter.extra_whitelist = split_keyword_list(cfg.pickup_whitelist);
    pfilter.extra_blacklist = split_keyword_list(cfg.pickup_blacklist);
    const PickupTriggerMode pickup_mode = parse_pickup_trigger_mode(cfg.pickup_mode);

    const auto dialogue_choice_blacklist =
        build_dialogue_choice_blacklist(cfg.dialogue_skip_npc_menu, cfg.dialogue_choice_blacklist);

    const double start_t = ctx.clock->now_s();
    const double deadline = (cfg.max_minutes > 0.0) ? (start_t + cfg.max_minutes * 60.0) : 1e18;
    IlluminantCache illum(IlluminantCache::kDefaultRefreshIntervalS);

    double last_rhythm_t = -1e9;
    double last_dlg_t = -1e9;
    double dlg_exit_t = -1e9;
    bool dlg_was_active = false;
    DialogueReboundGuard dlg_rebound{};
    std::vector<Rect> prev_choice_boxes;
    int choice_empty_ocr_streak = 0;
    std::string last_choice_blocked_kw;
    double last_eat_t = -1e9;
    double eat_cooldown_until = -1e9;
    double eat_guard_until = -1e9;
    int eat_no_gain_streak = 0;
    detail::StaminaToastEatLatch eat_toast_latch{};
    double last_fish_t = -1e9;
    double last_pickup_t = -1e9;
    double last_jump_t = -1e9;
    constexpr int kAutoJumpPromptMissingStreakRequired = 2;
    bool jump_prompt_consumed = false;
    int jump_prompt_missing_streak = 0;
    auto reset_jump_prompt_missing_streak = [&]() {
        // PR #816：任何未能正常评估跳跃提示的中断帧（断线重连、节拍演奏、对话气泡/护盾、钓鱼收线、足迹领取或停止）
        // 必须清零连续消失计数，但保留已触发锁存状态，防止跨中断拼凑 2 次消失而误解锁。
        jump_prompt_missing_streak = 0;
    };
    ExploreAutoSprintConfig auto_sprint_cfg{};
    auto_sprint_cfg.enabled = cfg.enable_auto_sprint;
    ExploreAutoSprintController auto_sprint_ctrl(auto_sprint_cfg);
    double last_tongs_t = -1e9;
    double last_bug_t = -1e9;
    double last_cook_t = -1e9;
    double cook_armed_until = -1e9;
    double craft_cooldown_until = -1e9;
    CraftingVision craft_vision;
    if (cfg.enable_crafting) {
        const CookingDetector* shared_cook = (ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr;
        if (ctx.resolver != nullptr) {
            (void)craft_vision.load_from_resolver(*ctx.resolver, shared_cook);
        } else if (shared_cook != nullptr) {
            craft_vision.set_shared_cooking(shared_cook);
        }
    }
    CraftingSkipController craft_ctrl(craft_vision);
    double last_fp_t = -1e9;
    double last_enc_t = -1e9;
    Image fp_stalled_sig;
    Image enc_stalled_sig;

    double last_hb_t = start_t;
    double last_choice_log_t = -1e9;
    int ticks = 0;
    NetworkReconnectGuard net_guard{};
    CastButtonWatcher fish_btn_watcher;
    bool assist_fish_active = false;
    bool assist_last_hud_idle = true;
    const bool rhythm_audio_enabled = cfg.enable_rhythm && cfg.enable_rhythm_audio;
    RhythmAudioScope rhythm_audio_scope(rhythm_audio_enabled);
    RhythmAudioRuntime rhythm_audio;
    RhythmChartLibrary rhythm_charts;
    RhythmSongCardReader rhythm_song_card;
    if (cfg.enable_rhythm && ctx.resolver != nullptr) {
        if (auto lib = RhythmChartLibrary::load_from_resolver(*ctx.resolver); lib.ok()) {
            rhythm_charts = std::move(lib.value);
            if (!rhythm_charts.charts.empty()) {
                rhythm_song_card.init(rhythm_charts, *ctx.resolver);
            }
        }
        if (rhythm_audio_enabled) {
            (void)rhythm_audio.init_from_resolver(*ctx.resolver);
        }
    }
    detail::emit_info(ctx, "开始探索辅助监听（" +
                               (cfg.max_minutes > 0.0
                                    ? ("上限 " + std::to_string(static_cast<int>(std::lround(cfg.max_minutes))) + " 分钟")
                                    : std::string("持续运行")) +
                               "，拾取模式=" + std::string(pickup_trigger_mode_to_string(pickup_mode)) +
                               "，屏蔽雪球=" + std::string(pfilter.block_snowball ? "开" : "关") + "）");
    while (ctx.clock->now_s() < deadline && !ctx.should_stop()) {
        if (cfg.max_ticks > 0 && ticks >= cfg.max_ticks) break;
        ++ticks;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        ImageView fv = cap.value.view();
        double now = ctx.clock->now_s();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            break;
        } else if (nr.recovered()) {
            reset_jump_prompt_missing_streak();
            continue;
        }
        if (now - last_hb_t >= 20.0) {
            last_hb_t = now;
            detail::emit_info(ctx, "探索辅助运行中（" + std::to_string(static_cast<int>(std::lround(now - start_t))) +
                                       "s）：拾取 " + std::to_string(res.pickups) +
                                       " / 拒收 " + std::to_string(res.pickups_rejected) +
                                       " / 跳跃 " + std::to_string(res.jumps) +
                                       " / 钳子 " + std::to_string(res.tongs_caught) +
                                       " / 捕虫 " + std::to_string(res.bugs_caught) +
                                       " / 收鱼 " + std::to_string(res.fish_caught) +
                                       " / 对话 " + std::to_string(res.dialogue_actions));
        }

        // 优先级 1：节拍演奏（最高优，命中即独占阻塞至本场结束，冷却 2.0s）。
        if (cfg.enable_rhythm && ctx.vision && (now - last_rhythm_t) >= 2.0) {
            if (rhythm_song_card.ready()) {
                if (rhythm_audio.available()) {
                    if (auto cue = rhythm_audio.song_card_cue()) {
                        rhythm_song_card.note_cue(*cue);
                    }
                }
                if (auto card = rhythm_song_card.poll(fv, now, *ctx.mapper, ctx.ocr)) {
                    detail::emit_info(ctx, "节拍演奏：读到本场曲目「" + card->label() + "」");
                }
            }
            if (ctx.vision->rhythm.detect_banner_confirmed(fv, *ctx.mapper) != RhythmBanner::None) {
                int bars = 0, notes = 0;
                std::optional<SongCard> taken_card;
                if (rhythm_song_card.ready()) {
                    taken_card = rhythm_song_card.take(now);
                }
                const auto rhythm_end = detail::run_single_rhythm_session(
                    ctx,
                    RhythmDetector::kDefaultReplayBiasS,
                    bars,
                    notes,
                    nullptr,
                    rhythm_audio.available() ? &rhythm_audio : nullptr,
                    taken_card.has_value() ? &*taken_card : nullptr,
                    kRhythmAudioReplayBiasS,
                    !rhythm_charts.charts.empty() ? &rhythm_charts : nullptr);
                if (rhythm_end == detail::RhythmSessionEnd::Completed) {
                    ++res.rhythm_songs;
                } else if (rhythm_end == detail::RhythmSessionEnd::CaptureFailed) {
                    res.ok = false;
                    res.message = "节拍演奏截屏失败";
                    break;
                } else if (rhythm_end == detail::RhythmSessionEnd::Stopped) {
                    break;
                }
                last_rhythm_t = ctx.clock->now_s();
                reset_jump_prompt_missing_streak();
                continue;
            }
        }

        // 优先级 2：自动对话（激活时阻塞 3~11 项；#333 关窗 150ms 防回弹 + #224/#300 敏感选项黑名单；退出后留 0.55s / 0.60s 保护期）。
        if (cfg.enable_dialogue && ctx.dialogue) {
            const auto dhit = ctx.dialogue->detect(fv, *ctx.mapper);
            const bool bubble_open = dhit.has_value() || DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
            if (bubble_open) {
                dlg_was_active = true;
                dlg_rebound.on_bubble_visible(now);
                const BubbleInkSignature dsig = DialogueDetector::compute_bubble_ink_signature(fv, *ctx.mapper);
                if (!dhit.has_value()) {
                    // 奶油气泡仍在且无 hit -> 三点等待波浪期间锁存当前文本签名，防切泪滴单帧空隙误点。
                    if (ctx.dialogue->has_waiting_dots(fv, *ctx.mapper)) {
                        dlg_rebound.on_waiting_dots(now, dsig);
                    }
                    prev_choice_boxes.clear();
                    last_choice_blocked_kw.clear();
                } else {
                    const double cd = (dhit->kind == DialogueKind::Typing) ? 0.30 : 0.48;
                    if (dhit->kind == DialogueKind::Choice) {
                        if (cfg.pause_on_choice) {
                            prev_choice_boxes.clear();
                            if (now - last_choice_log_t >= 10.0) {
                                last_choice_log_t = now;
                                detail::emit_warn(ctx, "检测到对话选项胶囊，暂停自动推进等待玩家选择");
                            }
                        } else if ((now - last_dlg_t) >= cd) {
                            if (dlg_rebound.should_block_advance(DialogueKind::Choice, now, dsig)) {
                                ++res.dialogue_rebound_blocked;
                            } else {
                                const auto& boxes = dhit->choice_boxes;
                                // 选项胶囊先确认两帧位置稳定后再做黑名单 OCR 与点击，避免滑入动画中途误选。
                                const bool settled =
                                    boxes.empty() || dialogue_choice_boxes_settled(prev_choice_boxes, boxes);
                                if (!settled) {
                                    prev_choice_boxes = boxes;
                                    choice_empty_ocr_streak = 0;
                                } else {
                                    std::optional<std::string> blocked_kw;
                                    bool wait_choice_text = false;
                                    if (!dialogue_choice_blacklist.empty() && ctx.ocr != nullptr) {
                                        const Rect mroi = dialogue_choice_menu_roi(
                                            boxes, ctx.mapper->roi("dialogue_choice"), fv.width(), fv.height());
                                        const auto ocr_hits = detail::ocr_roi(ctx, fv, mroi);
                                        std::vector<std::string> texts;
                                        texts.reserve(ocr_hits.size());
                                        for (const auto& h : ocr_hits) {
                                            if (!h.text.empty()) texts.push_back(h.text);
                                        }
                                        if (texts.empty() && choice_empty_ocr_streak < 1) {
                                            ++choice_empty_ocr_streak;
                                            wait_choice_text = true;
                                        } else {
                                            choice_empty_ocr_streak = 0;
                                            blocked_kw = match_dialogue_choice_blacklist(texts, dialogue_choice_blacklist);
                                        }
                                    }
                                    if (wait_choice_text) {
                                        // 选项文字淡入首帧为空，等待下一拍确认后再判黑名单。
                                    } else if (blocked_kw.has_value()) {
                                        ++res.dialogue_choice_blocked;
                                        if (last_choice_blocked_kw != *blocked_kw || (now - last_choice_log_t) >= 10.0) {
                                            last_choice_blocked_kw = *blocked_kw;
                                            last_choice_log_t = now;
                                            detail::emit_warn(ctx, "检测到敏感/功能对话选项（命中「" + *blocked_kw +
                                                                       "」），已暂停自动选择等待手动操作");
                                        }
                                    } else {
                                        const Point pt = dhit->box.center();
                                        (void)ctx.touch->click(pt.x, pt.y);
                                        dlg_rebound.on_advanced(DialogueKind::Choice, ctx.clock->now_s(), dsig);
                                        ++res.dialogue_actions;
                                        last_dlg_t = ctx.clock->now_s();
                                        prev_choice_boxes.clear();
                                        choice_empty_ocr_streak = 0;
                                        last_choice_blocked_kw.clear();
                                    }
                                }
                            }
                        }
                    } else {
                        prev_choice_boxes.clear();
                        last_choice_blocked_kw.clear();
                        if ((now - last_dlg_t) >= cd) {
                            if (dlg_rebound.should_block_advance(dhit->kind, now, dsig)) {
                                ++res.dialogue_rebound_blocked;
                            } else {
                                const Point pt = ctx.mapper->point("dialogue_continue");
                                (void)ctx.touch->click(pt.x, pt.y);
                                dlg_rebound.on_advanced(dhit->kind, ctx.clock->now_s(), dsig);
                                ++res.dialogue_actions;
                                last_dlg_t = ctx.clock->now_s();
                            }
                        }
                    }
                }
                reset_jump_prompt_missing_streak();
                ctx.clock->sleep_s(0.10);
                continue;
            }
            if (dlg_was_active) {
                dlg_was_active = false;
                dlg_exit_t = now;
                prev_choice_boxes.clear();
                last_choice_blocked_kw.clear();
            }
            dlg_rebound.on_bubble_absent(now);
        }

        const bool in_dlg_action_guard = (now - dlg_exit_t) < 0.55;
        const bool in_dlg_eat_guard = (now - dlg_exit_t) < 0.60;

        // 优先级 3：自动吃食（#545/#582 便携餐食包误开保护：第 2 次误开延长冷却至 4.2s，连续 3 次熔断，
        // 严格仅由真实 EatOutcome::AteRestored 连续 2 次恢复体力重置误开计数，杜绝短时吐司消退或空闲轮询击穿熔断；
        // 兼容移动端挥斧期间快捷食物槽动态隐藏）。
        bool eat_ran_this_tick = false;
        auto lazy_eat_check = [&]() {
            if (!cfg.enable_auto_eat || !ctx.food || in_dlg_eat_guard) return;
            auto& backoff = ctx.food->bag_backoff();
            if (backoff.paused()) {
                res.food_bag_circuit_broken = true;
                return;
            }
            const bool latch_armed = eat_toast_latch.consumed();
            if (!latch_armed && now < eat_cooldown_until) return;
            const auto fst = ctx.food->inspect(fv, *ctx.mapper);
            const bool need_eat_signal = fst.hunger_zero || fst.low_stamina_toast;
            bool hud_ready = false;
            if (latch_armed) {
                hud_ready = is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true);
                // 仅在清晰空闲 HUD 且吐司彻底消退时解锁单次吐司锁存；进食动画遮挡 HUD 期间不解锁。
                eat_toast_latch.observe(hud_ready, fst.food_slot_visible, fst.hunger_zero, fst.low_stamina_toast);
            }
            if (now < eat_cooldown_until) return;
            if (!need_eat_signal) {
                eat_no_gain_streak = 0;
                return;
            }
            if (!eat_toast_latch.should_trigger(fst.hunger_zero, fst.low_stamina_toast)) {
                return;
            }
            // 挥斧/挥工具短暂隐藏快捷食物槽期间不盲点、不累加无提升计数、不误报食物耗尽。
            if (fst.low_stamina_toast && !fst.food_slot_visible) {
                return;
            }
            // 使用工具/抛竿或打开地图/来电/好友总结/对话/菜单时直接跳过，既不盲点也不累加无提升计数。
            if (!latch_armed) {
                hud_ready = is_pre_eat_hud_ready(ctx, fv, /*require_idle_hud=*/true);
            }
            if (!hud_ready) return;
            const int prev_openings = backoff.openings();
            const bool triggered_by_toast = !fst.hunger_zero && fst.low_stamina_toast;
            bool pre_blocked = false;
            const auto er = run_safe_eat_guarded(ctx, AutoEatConfig{}, false, 1.2, 0.12, &pre_blocked);
            if (pre_blocked || er.slot_hidden_deferred) return;
            eat_ran_this_tick = true;
            last_eat_t = ctx.clock->now_s();
            eat_toast_latch.on_eat_result(triggered_by_toast, er, backoff.openings());
            if (er.food_bag_misopened) {
                ++res.food_bag_misopens;
            }
            if (er.food_bag_circuit_broken || backoff.paused()) {
                res.food_bag_circuit_broken = true;
                eat_cooldown_until = last_eat_t + 8.00;
                return;
            }
            if (er.outcome == EatOutcome::AteRestored) {
                ++res.eat_actions;
                eat_no_gain_streak = 0;
                eat_guard_until = last_eat_t + 2.40;
                eat_cooldown_until = last_eat_t + 4.20;
                if (prev_openings > 0 && backoff.openings() == 0) {
                    detail::emit_info(ctx, "探索伴随连续 2 次成功恢复体力，已重置便携餐食包误开计数");
                }
            } else if (er.outcome == EatOutcome::OvereatDismissed) {
                eat_no_gain_streak = 0;
                eat_guard_until = last_eat_t + 1.20;
                eat_cooldown_until = last_eat_t + 2.40;
            } else if (er.food_bag_misopened) {
                // 探索伴随模式：第 1 次误开 1.0s 短冷却，第 2 次误开延长冷却至 4.2s。
                ++eat_no_gain_streak;
                const double bag_delay = (backoff.openings() <= 1) ? 1.00 : 4.20;
                eat_cooldown_until = last_eat_t + bag_delay;
                eat_guard_until = last_eat_t + 1.00;
            } else if (er.attempts > 0) {
                ++eat_no_gain_streak;
                if (eat_no_gain_streak < 4) {
                    eat_cooldown_until = last_eat_t + 1.00;
                } else if (eat_no_gain_streak == 4) {
                    eat_cooldown_until = last_eat_t + 4.20;
                } else {
                    eat_cooldown_until = last_eat_t + 8.00;
                }
            }
        };
        lazy_eat_check();
        if (ctx.should_stop()) break;
        if (eat_ran_this_tick) {
            cap = ctx.frames->capture();
            if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
            fv = cap.value.view();
            now = ctx.clock->now_s();
        }
        const bool in_eat_guard = (ctx.clock->now_s() < eat_guard_until);
        bool hud_idle_checked = false;
        bool hud_idle_val = false;
        auto get_hud_idle = [&]() -> bool {
            if (!hud_idle_checked) {
                hud_idle_checked = true;
                hud_idle_val = (ctx.hud_probe != nullptr) && ctx.hud_probe->is_idle_hud(fv, *ctx.mapper);
                assist_last_hud_idle = hud_idle_val;
            }
            return hud_idle_val;
        };

        // 优先级 4：钓鱼自动收线（冷却 0.80s，非进食保护；接入 30Hz 按钮小 ROI 黄波极速直通 + 按需 is_idle_hud 校验）。
        assist_fish_active = false;
        if (cfg.enable_auto_reel && ctx.bite && !in_eat_guard && (now - last_fish_t) >= 0.80) {
            const CastButtonWatchResult btn = fish_btn_watcher.step(fv, *ctx.mapper, now);
            const bool safety_refine = (((ticks - 1) % 6) == 0);
            const bool bite_by_ring = btn.triggered && !get_hud_idle();
            bool bite_by_icon = false;
            if (!bite_by_ring && ctx.bite->ready()) {
                const BiteGateResult gate =
                    BiteDetector::evaluate_bite_gate(fv, *ctx.mapper, std::nullopt, /*sample_cast_ring=*/false);
                if (gate.bobber_triggered || btn.candidate || safety_refine) {
                    bite_by_icon = ctx.bite->detect(fv, *ctx.mapper).has_value();
                }
            }
            if (bite_by_ring || bite_by_icon) {
                FixedFishingConfig fcfg{};
                const auto rr = run_reel_loop(ctx, fcfg, illum);
                fish_btn_watcher.reset();
                if (rr.outcome == ReelOutcome::Caught || rr.outcome == ReelOutcome::NewCatch) {
                    detail::SettleReelOptions sopts{};
                    sopts.ocr_catch_name = (ctx.ocr != nullptr);
                    sopts.radiant_screenshot = false;
                    sopts.strict_pond_result = false;
                    sopts.deadline_s = deadline;
                    const detail::SettleReelResult settled = detail::settle_reel_outcome(ctx, rr, sopts);
                    if (settled.outcome == detail::SettledReelOutcome::Caught) {
                        ++res.fish_caught;
                    }
                }
                last_fish_t = ctx.clock->now_s();
                reset_jump_prompt_missing_streak();
                continue;
            }
            // 每 6 帧低频抽检一次持线非空闲态，持线活跃期自动切换 30Hz 极速等咬轮询。
            if (safety_refine && ctx.hud_probe != nullptr) {
                (void)get_hud_idle();
            }
            assist_fish_active = (ctx.hud_probe != nullptr) ? !assist_last_hud_idle : true;
        }
        const bool need_hud_idle_later =
            cfg.enable_crafting || (cfg.enable_cooking && ctx.vision != nullptr) ||
            cfg.enable_footprints || (cfg.enable_encyclopedia && ctx.vision != nullptr);
        const bool hud_idle = need_hud_idle_later ? get_hud_idle() : assist_last_hud_idle;

        // 优先级 5：自动拾取/采集（#375 tap/hold/step_forward + #251 细分开关/黑白名单 + 吃食/对话互斥冷却）。
        const double pickup_cd = (pickup_mode == PickupTriggerMode::Tap) ? 0.24 : 0.30;
        if (cfg.enable_pickup && !in_dlg_action_guard && !in_eat_guard &&
            (now - last_pickup_t) >= pickup_cd) {
            const bool has_pickup_tpl = (ctx.vision && ctx.vision->pickup.has_template());
            std::optional<PickupHit> ph;
            if (has_pickup_tpl) {
                ph = ctx.vision->pickup.detect(fv, *ctx.mapper);
            }
            if (ph.has_value()) {
                if (ctx.vision->pickup.is_signature_rejected(ph->signature_36x10.view(), now)) {
                    ++res.pickups_rejected;
                } else {
                    bool allow = is_pickup_text_allowed("拾取", pfilter);
                    std::string matched_label = "拾取";
                    if (ph->has_trailing_text || ctx.ocr != nullptr) {
                        const auto hits = detail::ocr_roi(ctx, fv, ph->pill_box);
                        if (!hits.empty()) {
                            allow = false;
                            for (const auto& h : hits) {
                                if (is_pickup_text_allowed(h.text, pfilter)) {
                                    allow = true;
                                    matched_label = h.text;
                                    break;
                                }
                            }
                        } else if (ph->has_trailing_text && !pfilter.snowball_enabled()) {
                            // 零 OCR 检测到拖尾长词（如「拾取雪球」）时默认谨慎跳过。
                            allow = false;
                        }
                    }
                    if (allow) {
                        (void)execute_pickup_trigger(ctx, ph->click_pt, pickup_mode);
                        ++res.pickups;
                        last_pickup_t = ctx.clock->now_s();
                        detail::emit_ok(ctx, "自动拾取/采集：「" + matched_label + "」（" +
                                                 std::string(pickup_trigger_mode_to_string(pickup_mode)) +
                                                 "，累计 " + std::to_string(res.pickups) + "）");
                        HarvestToastOcr::observe_pickup_event(ctx, matched_label, "", "exploration_assist");
                    } else {
                        ctx.vision->pickup.remember_rejected(ph->signature_36x10, now);
                        ++res.pickups_rejected;
                    }
                }
            } else if (ctx.ocr != nullptr && has_pickup_tpl) {
                // 模板未命中时不再屏蔽 OCR：仅对检出的炭棕交互胶囊做局部 OCR，覆盖「采摘/摇树/挖掘/打开」等词。
                const auto pills = PickupDetector::detect_dark_interact_pills(fv, *ctx.mapper);
                for (const Rect& pill : pills) {
                    const Image sig = PickupDetector::compute_pill_signature(fv, pill);
                    if (ctx.vision->pickup.is_signature_rejected(sig.view(), now)) {
                        continue;
                    }
                    const auto hits = detail::ocr_roi(ctx, fv, pill);
                    std::optional<std::string> allowed_label;
                    for (const auto& h : hits) {
                        if (is_pickup_text_allowed(h.text, pfilter)) {
                            allowed_label = h.text;
                            break;
                        }
                    }
                    if (allowed_label.has_value()) {
                        const Point pt = pill.center();
                        (void)execute_pickup_trigger(ctx, pt, pickup_mode);
                        ++res.pickups;
                        last_pickup_t = ctx.clock->now_s();
                        detail::emit_ok(ctx, "自动拾取/采集：「" + *allowed_label + "」（" +
                                                 std::string(pickup_trigger_mode_to_string(pickup_mode)) +
                                                 "，累计 " + std::to_string(res.pickups) + "）");
                        HarvestToastOcr::observe_pickup_event(ctx, *allowed_label, "", "exploration_assist");
                        break;
                    }
                    // 非安全词（NPC/坐下/收回/拾取雪球等）写入短期签名缓存，避免重复 OCR 或误触。
                    ctx.vision->pickup.remember_rejected(sig, now);
                    ++res.pickups_rejected;
                }
            } else if (ctx.ocr != nullptr) {
                // 无模板时保留原全 ROI OCR 兜底。
                const auto hits = detail::ocr_roi(ctx, fv, ctx.mapper->roi("pickup_prompt"));
                for (const auto& h : hits) {
                    if (is_pickup_text_allowed(h.text, pfilter)) {
                        const Point tap_pt = !h.box.empty() ? h.box.center() : ctx.mapper->point("interact_button");
                        (void)execute_pickup_trigger(ctx, tap_pt, pickup_mode);
                        ++res.pickups;
                        last_pickup_t = ctx.clock->now_s();
                        detail::emit_ok(ctx, "自动拾取/采集：「" + h.text + "」（" +
                                                 std::string(pickup_trigger_mode_to_string(pickup_mode)) +
                                                 "，累计 " + std::to_string(res.pickups) + "）");
                        HarvestToastOcr::observe_pickup_event(ctx, h.text, "", "exploration_assist");
                        break;
                    }
                    if (pfilter.block_snowball && h.text.find("雪球") != std::string::npos) {
                        ++res.pickups_rejected;
                    }
                }
            }
        }

        // 优先级 6：自动跳跃（PR #816 聊天框防连按锁存 + #871 对话气泡独立守卫：
        // 持续可见的跳跃提示仅触发 1 次，必须连续 2 次无中断评估均未检测到跳跃提示后才重新武装；冷却 0.55s）。
        if (cfg.enable_auto_jump) {
            if (in_dlg_action_guard || ctx.should_stop()) {
                reset_jump_prompt_missing_streak();
            } else if ((now - last_jump_t) >= 0.55) {
                const bool jump_dlg_guard =
                    (ctx.dialogue != nullptr && ctx.dialogue->detect(fv, *ctx.mapper).has_value()) ||
                    DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper);
                if (jump_dlg_guard) {
                    dlg_exit_t = now;
                    reset_jump_prompt_missing_streak();
                } else {
                    const bool prompt_now = JumpPromptDetector::is_visible(fv, *ctx.mapper);
                    if (!prompt_now) {
                        if (jump_prompt_consumed) {
                            ++jump_prompt_missing_streak;
                            if (jump_prompt_missing_streak >= kAutoJumpPromptMissingStreakRequired) {
                                jump_prompt_consumed = false;
                                jump_prompt_missing_streak = 0;
                            }
                        } else {
                            jump_prompt_missing_streak = 0;
                        }
                    } else {
                        jump_prompt_missing_streak = 0;
                        if (!jump_prompt_consumed) {
                            const Point jp = ctx.mapper->point("jump_button");
                            if (ctx.touch->click(jp.x, jp.y)) {
                                jump_prompt_consumed = true;
                                ++res.jumps;
                                last_jump_t = now;
                                if (res.jumps == 1 || res.jumps % 20 == 0) {
                                    detail::emit_info(
                                        ctx, "自动跳跃已触发 " + std::to_string(res.jumps) +
                                                 " 次（检测到右侧黄色跳跃提示）。");
                                }
                            }
                        }
                    }
                }
            }
        }

        // 优先级 6b：自动疾跑（#146，默认关闭；与摇杆外圈驻留协同，按需检测低体力/钓鱼/对话/非主世界界面）。
        if (cfg.enable_auto_sprint) {
            const auto sdec = auto_sprint_ctrl.step_assist_frame(
                ctx, fv, now, dlg_exit_t, last_fish_t, in_eat_guard);
            if (sdec.should_tap_sprint) {
                ++res.auto_sprint_taps;
            }
        }

        // 优先级 7 & 8：赶海钳子 & 捕虫（共享 0.5x 黄色候选，同帧互斥）。
        bool catch_acted = false;
        if (ctx.vision && !in_dlg_action_guard && !in_eat_guard &&
            (cfg.enable_tongs || cfg.enable_bug_catch)) {
            const bool need_tongs = cfg.enable_tongs && ctx.vision->yellow_catch.has_tongs_template() &&
                                    (now - last_tongs_t) >= 0.75;
            const bool need_bug = cfg.enable_bug_catch && ctx.vision->yellow_catch.has_bug_template() &&
                                  (now - last_bug_t) >= 0.75;
            if (need_tongs || need_bug) {
                const auto cands = YellowIconCatchDetector::find_yellow_candidates(fv, *ctx.mapper);
                const Point act_pt = ctx.mapper->point("cast_button");
                if (need_tongs) {
                    if (auto th = ctx.vision->yellow_catch.detect_tongs(fv, *ctx.mapper, &cands); th) {
                        const bool hold_ok = detail::hold_click_action(ctx, act_pt, 0.42);
                        last_tongs_t = ctx.clock->now_s();
                        catch_acted = true;
                        if (hold_ok && !ctx.should_stop()) {
                            bool post_cap_failed = false;
                            const bool confirmed = confirm_yellow_catch_after_hold(
                                ctx, /*is_bug=*/false, *th, &post_cap_failed);
                            if (post_cap_failed) {
                                res.ok = false;
                                res.message = "赶海钳捕获确认截屏失败";
                                break;
                            }
                            if (confirmed && !ctx.should_stop()) {
                                ++res.tongs_caught;
                                detail::emit_ok(ctx, "赶海钳长按捕获 +1（图标 " + std::to_string(th->center.x) + "," +
                                                         std::to_string(th->center.y) + "，累计 " +
                                                         std::to_string(res.tongs_caught) + "）");
                                HarvestToastOcr::observe_pickup_event(ctx, "", "shore", "exploration_assist");
                            }
                        }
                    }
                }
                if (!catch_acted && need_bug) {
                    if (auto bh = ctx.vision->yellow_catch.detect_bug(fv, *ctx.mapper, &cands); bh) {
                        const bool hold_ok = detail::hold_click_action(ctx, act_pt, 0.42);
                        last_bug_t = ctx.clock->now_s();
                        if (hold_ok && !ctx.should_stop()) {
                            bool post_cap_failed = false;
                            const bool confirmed = confirm_yellow_catch_after_hold(
                                ctx, /*is_bug=*/true, *bh, &post_cap_failed);
                            if (post_cap_failed) {
                                res.ok = false;
                                res.message = "捕虫网捕获确认截屏失败";
                                break;
                            }
                            if (confirmed && !ctx.should_stop()) {
                                ++res.bugs_caught;
                                detail::emit_ok(ctx, "捕虫网长按捕获 +1（图标 " + std::to_string(bh->center.x) + "," +
                                                         std::to_string(bh->center.y) + "，累计 " +
                                                         std::to_string(res.bugs_caught) + "）");
                                HarvestToastOcr::observe_pickup_event(ctx, "", "insect", "exploration_assist");
                            }
                        }
                    }
                }
            }
        }

        // 优先级 9a：手工制作辅助（仅在观察到「确认制作」详情页后武装，绝不误跳剧情动画；
        // 与优先级 9b 自动烹饪共享 cook_skip_icon.png，处于制作序列或菜单门禁期时接管跳过，防止同帧双点）。
        bool craft_acted = false;
        if (cfg.enable_crafting && craft_vision.ready()) {
            const bool craft_ui_visible =
                craft_vision.detect_confirm_button(fv, *ctx.mapper).has_value() ||
                craft_vision.detect_complete(fv, *ctx.mapper).has_value() ||
                craft_vision.detect_done_accept_only(fv, *ctx.mapper).has_value();
            const bool craft_dialogue_active =
                dlg_was_active ||
                (ctx.dialogue != nullptr && ctx.dialogue->detect(fv, *ctx.mapper).has_value()) ||
                (!craft_ui_visible && DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper));
            const auto cdec = craft_ctrl.step(fv, *ctx.mapper, now, hud_idle, craft_dialogue_active);
            if (cdec.action != CraftingActionKind::None && now >= craft_cooldown_until) {
                (void)ctx.touch->click(cdec.click_point.x, cdec.click_point.y);
                craft_ctrl.on_acted(cdec, now);
                ++res.craft_actions;
                craft_cooldown_until = now + cdec.cooldown_s;
                craft_acted = true;
            }
        }
        const bool craft_owns_scene =
            craft_acted || (cfg.enable_crafting && (craft_ctrl.active() || craft_ctrl.is_menu_armed(now)));

        // 优先级 9：自动烹饪（15s 武装窗，Stage 2/3 点击安全空白点 (590,660)，绝不发 keyevent 4）。
        if (cfg.enable_cooking && ctx.vision && !hud_idle && !craft_owns_scene) {
            const bool armed = (now <= cook_armed_until);
            if (auto ch = ctx.vision->cooking.detect(fv, *ctx.mapper, armed); ch.has_value()) {
                const double cd = (ch->stage == CookStage::ShowcaseLeaves) ? 0.22 : 0.40;
                if ((now - last_cook_t) >= cd) {
                    const Point tap_pt = (ch->stage == CookStage::Skip)
                                             ? ch->click_pt
                                             : CookingDetector::safe_continue_point(*ctx.mapper);
                    (void)ctx.touch->click(tap_pt.x, tap_pt.y);
                    ++res.cook_actions;
                    last_cook_t = now;
                    if (ch->stage == CookStage::Skip) {
                        cook_armed_until = now + 15.0;
                    }
                }
            }
        }

        // 优先级 10 & 11：足迹 / 万象收藏顺手领取（带 header_signature 防死循环，同帧互斥）。
        bool fp_acted = false;
        if (cfg.enable_footprints && !hud_idle && (now - last_fp_t) >= 1.60) {
            const Rect hdr = detail::map_720(*ctx.mapper, 30, 15, 260, 75);
            if (detail::find_ocr_roi(ctx, fv, hdr, {"足迹手册", "络米足迹"}).has_value()) {
                const Image sig = ClaimVision::header_signature(fv, detail::map_720(*ctx.mapper, 140, 100, 1030, 610));
                if (fp_stalled_sig.empty() || !ClaimVision::is_same_header(sig.view(), fp_stalled_sig.view())) {
                    if (auto hit = detail::find_ocr_roi(ctx, fv, detail::map_720(*ctx.mapper, 140, 100, 1030, 610),
                                                        {"领取"}, true); hit) {
                        detail::click_hit_or(ctx, hit, hit->box.center());
                        ++res.footprints_claimed;
                        fp_acted = true;
                        fp_stalled_sig = {};
                        reset_jump_prompt_missing_streak();
                    } else {
                        fp_stalled_sig = sig.clone();
                    }
                }
                last_fp_t = now;
            }
        }
        if (!fp_acted && cfg.enable_encyclopedia && ctx.vision && !hud_idle && (now - last_enc_t) >= 1.60) {
            const Rect hdr = detail::map_720(*ctx.mapper, 20, 15, 220, 75);
            if (detail::find_ocr_roi(ctx, fv, hdr, {"万象收藏", "生物", "植物", "杂物", "家具", "服饰", "菜肴"}).has_value()) {
                const Rect content_sig_roi = detail::map_720(*ctx.mapper, 60, 85, 1160, 520);
                const Image sig = ClaimVision::header_signature(fv, content_sig_roi);
                if (enc_stalled_sig.empty() || !ClaimVision::is_same_header(sig.view(), enc_stalled_sig.view())) {
                    const double s = ctx.mapper->scale();
                    auto bs = ctx.vision->claim.find_gift_badges(
                        fv, detail::map_720(*ctx.mapper, 60, 82, 1165, 526), s);
                    if (!bs.empty()) {
                        (void)ctx.touch->click(std::max(static_cast<int>(70 * s), bs.front().center.x - static_cast<int>(16 * s)),
                                               std::min(static_cast<int>(605 * s), bs.front().center.y + static_cast<int>(16 * s)));
                        ++res.encyclopedia_claimed;
                        enc_stalled_sig = {};
                    } else {
                        const auto ggs = ctx.vision->claim.find_encyclopedia_group_gifts(
                            fv, detail::map_720(*ctx.mapper, 1100, 82, 130, 540), s);
                        if (!ggs.empty()) {
                            (void)ctx.touch->click(ggs.front().center.x, ggs.front().center.y);
                            ++res.encyclopedia_claimed;
                            enc_stalled_sig = {};
                        } else {
                            enc_stalled_sig = sig.clone();
                        }
                    }
                }
                last_enc_t = now;
            }
        }

        ctx.clock->sleep_s(assist_fish_active ? kWaitBiteFastPollS : 0.10);
    }

    if (res.message.empty()) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已手动停止";
        } else {
            res.message = "探索辅助结束";
        }
    }
    return res;
}

// ---- PetitAutoCooking ----

AutoCookingConfig AutoCookingConfig::from_json(std::string_view json_text) {
    AutoCookingConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (const auto* v = o.find("max_dishes"); v && v->is_number()) {
        cfg.max_dishes = std::clamp(v->as_int(20), 0, 200);
    }
    if (const auto* v = o.find("skip_animation"); v && v->is_bool()) cfg.skip_animation = v->as_bool();
    if (const auto* v = o.find("auto_confirm"); v && v->is_bool()) cfg.auto_confirm = v->as_bool();
    return cfg;
}

AutoCookingResult run_auto_cooking(TaskContext& ctx, const AutoCookingConfig& cfg) {
    AutoCookingResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        res.ok = false;
        return res;
    }
    double armed_until = -1e9;
    double last_act = -1e9;
    double last_seen = ctx.clock->now_s();
    int reward_miss_streak = 0;
    bool saw_reward_in_dish = false;
    NetworkReconnectGuard net_guard{};

    while (!ctx.should_stop()) {
        if (cfg.max_dishes > 0 && res.dishes_completed >= cfg.max_dishes) break;
        const double now = ctx.clock->now_s();
        if (cfg.idle_timeout_s > 0.0 && (now - last_seen) >= cfg.idle_timeout_s) break;

        auto cap = ctx.frames->capture();
        if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
        const ImageView fv = cap.value.view();
        if (const auto nr = net_guard.check_throttled(
                ctx, fv, nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            break;
        } else if (nr.recovered()) {
            last_seen = ctx.clock->now_s();
            continue;
        }
        const bool armed = (now <= armed_until);
        const Point safe_cont_pt = CookingDetector::safe_continue_point(*ctx.mapper);

        // 安全食材槽品质巡检：允许普通与蓝色品质，检测到紫色/金色高阶食材立即安全停机。
        if (!armed) {
            const auto slot_rep = CookingDetector::inspect_ingredient_slots(fv, *ctx.mapper);
            if (slot_rep.blocked_reason == "purple_slot" || slot_rep.blocked_reason == "gold_slot") {
                res.message = (slot_rep.blocked_reason == "gold_slot")
                                  ? "检测到金色（顶级）食材槽位，安全停止自动烹饪"
                                  : "检测到紫色（特优）食材槽位，安全停止自动烹饪";
                detail::emit_warn(ctx, res.message);
                break;
            }
        }

        if (cfg.skip_animation) {
            if (auto sk = ctx.vision->cooking.detect_skip(fv, *ctx.mapper); sk && (now - last_act) >= 0.40) {
                if (saw_reward_in_dish) {
                    // 上一道菜已领奖但尚未连续空帧即进入下一道，补计菜品数。
                    ++res.dishes_completed;
                    detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) + " 道菜品");
                }
                (void)ctx.touch->click(sk->click_pt.x, sk->click_pt.y);
                ++res.skips;
                armed_until = now + 15.0;
                last_act = now;
                last_seen = now;
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
                ctx.clock->sleep_s(0.10);
                continue;
            }
        }
        if (cfg.auto_confirm && (armed || !cfg.skip_animation)) {
            if (auto rw = ctx.vision->cooking.detect_reward(fv, *ctx.mapper); rw && (now - last_act) >= 0.40) {
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.rewards;
                saw_reward_in_dish = true;
                reward_miss_streak = 0;
                last_act = now;
                last_seen = now;
                ctx.clock->sleep_s(0.10);
                continue;
            }
            if (saw_reward_in_dish && ++reward_miss_streak >= 2) {
                ++res.dishes_completed;
                detail::emit_ok(ctx, "完成第 " + std::to_string(res.dishes_completed) +
                                         (cfg.max_dishes > 0 ? ("/" + std::to_string(cfg.max_dishes)) : "") + " 道菜品");
                saw_reward_in_dish = false;
                reward_miss_streak = 0;
            }
            if (auto sh = ctx.vision->cooking.detect_showcase(fv, *ctx.mapper); sh && (now - last_act) >= 0.22) {
                (void)ctx.touch->click(safe_cont_pt.x, safe_cont_pt.y);
                ++res.showcases;
                last_act = now;
                last_seen = now;
            }
        }
        ctx.clock->sleep_s(armed ? 0.10 : 0.20);
    }
    if (res.message.empty()) {
        if (ctx.should_stop()) {
            res.ok = false;
            res.message = "已手动停止";
        } else {
            res.message = "自动烹饪完成";
        }
    }
    res.message += "：菜品 " + std::to_string(res.dishes_completed) +
                   "，跳过 " + std::to_string(res.skips) +
                   "，领奖 " + std::to_string(res.rewards) +
                   "，展示 " + std::to_string(res.showcases);
    return res;
}

// ---- PetitAutoPickup / PetitAutoBugCatch / PetitAutoTongs ----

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
    if (const auto* v = o.find("max_minutes"); v && v->is_number()) {
        cfg.max_minutes = std::clamp(v->as_double(0.0), 0.0, 480.0);
    }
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

YellowCatchTaskConfig YellowCatchTaskConfig::from_json(std::string_view json_text) {
    YellowCatchTaskConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& o = parsed.value;
    if (const auto* v = o.find("max_catches"); v && v->is_number()) {
        cfg.max_catches = std::clamp(v->as_int(0), 0, 200);
    }
    if (const auto* v = o.find("auto_eat"); v && v->is_bool()) cfg.auto_eat = v->as_bool();
    if (const auto* v = o.find("max_minutes"); v && v->is_number()) {
        cfg.max_minutes = std::clamp(v->as_double(0.0), 0.0, 480.0);
    }
    if (const auto* v = o.find("use_cached_map"); v && v->is_bool()) {
        cfg.use_cached_map = v->as_bool();
    }
    if (const auto* v = o.find("island_id"); v && v->is_string()) {
        cfg.island_id = v->as_string();
    }
    return cfg;
}

static ExplorationAssistResult run_yellow_single(TaskContext& ctx, const YellowCatchTaskConfig& cfg, bool is_bug) {
    ExplorationAssistResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.vision) {
        res.ok = false;
        res.message = "缺少必要依赖";
        return res;
    }
    const std::string label = is_bug ? "自动捕虫" : "自动赶海钳";
    detail::emit_info(ctx, "开始" + label + "监听（目标=" +
                               (cfg.max_catches > 0 ? (std::to_string(cfg.max_catches) + " 次") : std::string("持续")) + "）");

    // 统一接入 NavSession 导航架构（#166）：PetitAutoBugCatch ("bug_catch") 与 PetitAutoTongs ("tongs")
    // 走同一套缓存地图安全巡逻生命周期，无缓存或禁用时静默退回原位监听。
    const char* const task_tag = is_bug ? "bug_catch" : "tongs";
    const char* const patrol_status = is_bug ? "bug_patrol" : "tongs_patrol";
    const char* const hit_status = is_bug ? "bug_catch_hit" : "tongs_catch_hit";
    nav::NavSession nav;
    std::optional<VirtualJoystick> joy;
    std::vector<nav::TileCoord> waypoints;
    std::size_t wp_idx = 0;
    int wp_stall_steps = 0;
    std::int64_t last_override_rev = 0;
    detail::StaminaToastEatLatch eat_toast_latch{};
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
    struct YellowNavExitGuard {
        nav::NavSession& nav_ref;
        std::optional<VirtualJoystick>& joy_ref;
        ~YellowNavExitGuard() noexcept {
            if (joy_ref.has_value()) joy_ref->release_all();
            if (nav_ref.active()) {
                try {
                    nav_ref.publish_state("idle", std::nullopt, {}, true);
                } catch (...) {
                }
            }
        }
    } nav_exit_guard{nav, joy};

    const double deadline = (cfg.max_minutes > 0.0) ? (ctx.clock->now_s() + cfg.max_minutes * 60.0) : 1e18;
    double last_hit = -1e9;
    int ticks = 0;
    NetworkReconnectGuard net_guard{};
    double eat_cooldown_until = -1e9;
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
        if (const auto nr = net_guard.check_throttled(
                ctx,
                cap.value.view(),
                joy.has_value() ? &(*joy) : nullptr,
                2.0,
                /*require_visual_hint=*/true,
                /*unconditional_ocr_interval_s=*/8.0);
            !nr.ok_to_continue()) {
            res.ok = false;
            res.error_code = nr.error_code;
            if (nr.is_fatal()) {
                res.interrupt_reason = "network_fatal";
            }
            res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
            break;
        } else if (nr.recovered()) {
            continue;
        }
        if (cfg.auto_eat && ctx.food) {
            const auto fst = ctx.food->inspect(cap.value.view(), *ctx.mapper);
            const bool hud_ready = is_pre_eat_hud_ready(ctx, cap.value.view(), /*require_idle_hud=*/true);
            eat_toast_latch.observe(hud_ready, fst.food_slot_visible, fst.hunger_zero, fst.low_stamina_toast);
            const bool slot_ready_for_toast = !fst.low_stamina_toast || fst.food_slot_visible;
            if (ctx.clock->now_s() >= eat_cooldown_until &&
                hud_ready &&
                slot_ready_for_toast &&
                eat_toast_latch.should_trigger(fst.hunger_zero, fst.low_stamina_toast)) {
                const bool triggered_by_toast = !fst.hunger_zero && fst.low_stamina_toast;
                if (joy.has_value()) joy->release_move();
                const auto er = run_safe_eat_guarded(ctx, AutoEatConfig{}, false);
                eat_toast_latch.on_eat_result(triggered_by_toast, er, ctx.food->bag_backoff().openings());
                const double after_eat = ctx.clock->now_s();
                if (er.outcome == EatOutcome::AteRestored) {
                    ++res.eat_actions;
                    eat_cooldown_until = after_eat + 4.20;
                } else if (er.outcome == EatOutcome::OvereatDismissed ||
                           er.outcome == EatOutcome::NoFoodConfigured) {
                    eat_cooldown_until = after_eat + 4.20;
                } else if (er.outcome == EatOutcome::CaptureFailed) {
                    res.ok = false;
                    res.message = "补食截屏失败";
                    break;
                } else if (er.outcome != EatOutcome::Stopped) {
                    eat_cooldown_until = after_eat + 1.50;
                }
                if (ctx.should_stop()) break;
                // 补体力后画面与目标状态可能已变化，必须重新截帧再做黄标判定，严禁复用吃前旧帧。
                cap = ctx.frames->capture();
                if (!cap.ok()) { res.ok = false; res.message = "截屏失败: " + cap.error; break; }
            }
        }
        const ImageView fv = cap.value.view();
        const double now = ctx.clock->now_s();

        // 每拍先于位移执行黄标检测，命中后立即暂停巡逻并长按捕获，避免移动惊飞目标。
        bool caught_this_tick = false;
        if ((now - last_hit) >= 0.75) {
            const auto hit = is_bug ? ctx.vision->yellow_catch.detect_bug(fv, *ctx.mapper)
                                    : ctx.vision->yellow_catch.detect_tongs(fv, *ctx.mapper);
            if (hit.has_value()) {
                if (joy.has_value()) joy->release_move();
                const Point act_pt = ctx.mapper->point("cast_button");
                const bool hold_ok = detail::hold_click_action(ctx, act_pt, 0.42);
                last_hit = ctx.clock->now_s();
                caught_this_tick = true;
                if (hold_ok && !ctx.should_stop()) {
                    bool post_cap_failed = false;
                    const bool confirmed = confirm_yellow_catch_after_hold(ctx, is_bug, *hit, &post_cap_failed);
                    if (post_cap_failed) {
                        res.ok = false;
                        res.message = label + "捕获确认截屏失败";
                        break;
                    }
                    if (confirmed && !ctx.should_stop()) {
                        const int now_cnt = is_bug ? ++res.bugs_caught : ++res.tongs_caught;
                        detail::emit_ok(ctx, label + "长按捕获 +1（图标 " + std::to_string(hit->center.x) + "," +
                                                 std::to_string(hit->center.y) + "，累计 " +
                                                 std::to_string(now_cnt) + "）");
                        HarvestToastOcr::observe_pickup_event(
                            ctx, "", is_bug ? "insect" : "shore", is_bug ? "auto_bug_catch" : "auto_tongs");
                        if (nav.active()) {
                            nav.notify_event_completed();
                            nav.publish_state(hit_status, std::nullopt, {}, false);
                        }
                    } else if (!ctx.should_stop()) {
                        detail::emit_warn(ctx, label + "长按后未观察到黄标消失或捕获反馈，未计入成功");
                    }
                }
            }
        }

        if (!caught_this_tick && nav.active() && joy.has_value() && !ctx.should_stop()) {
            if (!waypoints.empty()) {
                if (wp_idx >= waypoints.size()) {
                    wp_idx = 0;
                    wp_stall_steps = 0;
                }
                const nav::Pose2D pose = nav.pose();
                bool has_target = false;
                for (std::size_t scanned = 0; scanned < waypoints.size(); ++scanned) {
                    const nav::TileCoord& cand = waypoints[wp_idx];
                    if (std::hypot(cand.center_x() - pose.x, cand.center_y() - pose.y) > 1.2) {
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
                        if (nav.maybe_reprobe(ctx, nav.is_stalled(), /*target_missing=*/true)) {
                            path = nav.plan_path_to(wp);
                        }
                        if (path.empty()) {
                            wp_idx = (wp_idx + 1u) % waypoints.size();
                            wp_stall_steps = 0;
                        }
                    }
                    if (!path.empty() && !ctx.should_stop()) {
                        const nav::Pose2D pre_step = nav.pose();
                        const double before_dist =
                            std::hypot(wp.center_x() - pre_step.x, wp.center_y() - pre_step.y);
                        Image cur_frame;
                        // 每拍最多推进 1 个短步，保持黄标检测响应速度。
                        const bool reached = nav.step_along_path(
                            ctx, *joy, cap.value, cur_frame, path, /*max_steps=*/1, patrol_status);
                        const nav::Pose2D after = nav.pose();
                        const double after_dist =
                            std::hypot(wp.center_x() - after.x, wp.center_y() - after.y);
                        const double progress = before_dist - after_dist;
                        if (reached || after_dist <= 1.2) {
                            wp_idx = (wp_idx + 1u) % waypoints.size();
                            wp_stall_steps = 0;
                        } else if (nav.is_stalled() || progress < 0.15) {
                            // 防止未建图动态障碍在纠偏冷却期内把巡逻钉死在单个路点。
                            constexpr int kMaxWpStallSteps = 10;
                            if (++wp_stall_steps >= kMaxWpStallSteps) {
                                wp_idx = (wp_idx + 1u) % waypoints.size();
                                wp_stall_steps = 0;
                            }
                        } else {
                            wp_stall_steps = 0;
                        }
                        (void)nav.maybe_reprobe(ctx, nav.is_stalled(), /*target_missing=*/false);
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
    if (const auto* v = o.find("max_songs"); v && v->is_number()) {
        cfg.max_songs = std::clamp(v->as_int(0), 0, 50);
    }
    if (const auto* v = o.find("replay_bias_ms"); v && v->is_number()) {
        cfg.replay_bias_ms = std::clamp(v->as_int(-15), -100, 100);
    }
    if (const auto* v = o.find("enable_rhythm_audio"); v && v->is_bool()) {
        cfg.enable_rhythm_audio = v->as_bool();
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
    NetworkReconnectGuard net_guard{};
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
            if (rhythm_song_card.ready()) {
                (void)rhythm_song_card.take(ctx.clock->now_s());
            }
            ++res.songs_completed;
            detail::emit_ok(ctx, "完成第 " + std::to_string(res.songs_completed) + " 曲（累计小节 " +
                                     std::to_string(res.bars_replayed) + " / 音符 " +
                                     std::to_string(res.notes_played) + "）");
            if (!ctx.should_stop()) {
                ctx.clock->sleep_s(1.0);
            }
        } else if (rhythm_end == detail::RhythmSessionEnd::CaptureFailed) {
            if (rhythm_song_card.ready()) {
                (void)rhythm_song_card.take(ctx.clock->now_s());
            }
            res.ok = false;
            res.message = "节拍演奏截屏失败";
            break;
        } else if (rhythm_end == detail::RhythmSessionEnd::Stopped) {
            if (rhythm_song_card.ready()) {
                (void)rhythm_song_card.take(ctx.clock->now_s());
            }
            break;
        } else {
            if (!idle_frame.empty()) {
                if (rhythm_audio.available() && rhythm_song_card.ready()) {
                    if (auto card = rhythm_song_card.poll(
                            idle_frame.view(), ctx.clock->now_s(), *ctx.mapper, ctx.ocr)) {
                        detail::emit_info(ctx, "节拍演奏：读到本场曲目「" + card->label() + "」");
                    }
                }
                if (const auto nr = net_guard.check_throttled(
                        ctx, idle_frame.view(), nullptr, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
                    !nr.ok_to_continue()) {
                    res.ok = false;
                    res.error_code = nr.error_code;
                    if (nr.is_fatal()) {
                        res.interrupt_reason = "network_fatal";
                    }
                    res.message = nr.error_code.empty() ? nr.message : ("[" + nr.error_code + "] " + nr.message);
                    break;
                } else if (nr.recovered()) {
                    continue;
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

// ---- PetitInspectUI（导出 BMP 诊断图 + OCR JSON 报告至 debug/inspect/） ----

InspectUiConfig InspectUiConfig::from_json(std::string_view json_text) {
    InspectUiConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    if (const auto* v = parsed.value.find("tag"); v && v->is_string() && !v->as_string().empty()) {
        cfg.tag = v->as_string();
    }
    return cfg;
}

InspectUiResult run_inspect_ui(TaskContext& ctx, const InspectUiConfig& cfg) {
    InspectUiResult res{};
    if (!ctx.frames || !ctx.mapper) {
        res.message = "缺少截屏或坐标映射依赖";
        return res;
    }
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        res.message = "截屏失败: " + cap.error;
        return res;
    }
    const ImageView fv = cap.value.view();
    const std::string tag = sanitize_tag(cfg.tag);
    const std::int64_t stamp = ctx.clock ? static_cast<std::int64_t>(ctx.clock->now_s() * 1000.0) : 0;

    std::filesystem::path base = ctx.debug_root;
    if (base.empty()) {
        base = (ctx.resolver && !ctx.resolver->overrides_root().empty())
                   ? ctx.resolver->overrides_root().parent_path()
                   : std::filesystem::path(".");
    }
    const std::filesystem::path dir = base / "debug" / "inspect";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const std::string stem = "inspect_" + tag + "_" + std::to_string(stamp);
    res.image_path = dir / (stem + ".bmp");
    res.report_path = dir / (stem + ".json");

    auto saved = save_bmp_file(res.image_path, fv);
    if (!saved.ok()) {
        res.message = saved.error;
        return res;
    }

    JsonValue root = JsonValue::object();
    root.set("tag", tag);
    root.set("width", fv.width());
    root.set("height", fv.height());
    root.set("scale", ctx.mapper->scale());
    root.set("image_file", res.image_path.filename().string());
    root.set("main_hud", detail::is_main_world_hud(ctx, fv));

    const auto illum = estimate_scene_illuminant(fv);
    root.set("illuminant_cast", illuminant_cast_to_string(illum.cast));
    root.set("is_strong_sunset", illum.is_strong_sunset);

    const CoastalSegmenterAI* seg_ai =
        (ctx.coastal_ai && ctx.coastal_ai->segmenter.ready()) ? &ctx.coastal_ai->segmenter : nullptr;
    const CoastalSceneSegment scene = segment_coastal_scene(fv, seg_ai, ctx.mapper);
    const OceanSegmentResult& ocean = scene.ocean;
    root.set("ocean_from_onnx", scene.from_onnx);
    root.set("ocean_mode", ocean_lighting_mode_to_string(ocean.mode));
    root.set("ocean_ratio", ocean.ocean_ratio);

    JsonValue ocr_obj = JsonValue::object();
    static constexpr std::array<const char*, 7> kInspectRois = {
        "top_right_hud", "title_btn", "center_dialog", "reward_prompt",
        "phone_apps", "pickup_prompt", "center_toast",
    };
    for (const char* rname : kInspectRois) {
        const Rect r = ctx.mapper->roi(rname);
        JsonValue arr = JsonValue::array();
        for (const auto& h : detail::ocr_roi(ctx, fv, r)) {
            JsonValue item = JsonValue::object();
            item.set("text", h.text);
            item.set("score", h.score);
            JsonValue box = JsonValue::array();
            box.push_back(h.box.x);
            box.push_back(h.box.y);
            box.push_back(h.box.w);
            box.push_back(h.box.h);
            item.set("box", std::move(box));
            arr.push_back(std::move(item));
            ++res.ocr_hits_total;
        }
        ocr_obj.set(rname, std::move(arr));
    }
    root.set("ocr", std::move(ocr_obj));

    std::ofstream ofs(res.report_path, std::ios::binary | std::ios::trunc);
    if (!ofs.is_open()) {
        res.message = "无法写入诊断 JSON 报告: " + res.report_path.string();
        return res;
    }
    const std::string dumped = root.dump();
    ofs.write(dumped.data(), static_cast<std::streamsize>(dumped.size()));
    if (!ofs.good()) {
        res.message = "写入诊断 JSON 失败";
        return res;
    }

    res.ok = true;
    res.message = "已保存 UI 诊断图与 OCR 报告: " + res.report_path.string();
    ctx.emit_log(res.message);
    return res;
}

} // namespace petit
