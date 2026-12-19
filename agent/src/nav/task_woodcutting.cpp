#include <algorithm>
#include <cmath>
#include <numbers>
#include <optional>
#include <string>

#include "../chop_tile_ai.hpp"
#include "../task_internal.hpp"
#include "petit/axe_probe.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/exploration_vision.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/network_recovery.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/perception/ocr/ocr_utils.hpp"
#include "petit/perception/onnx/model_registry.hpp"
#include "petit/services/eat_service.hpp"
#include "woodcut_hold.hpp"

namespace petit {
namespace {

using Config = nav::AutoWoodcuttingConfig;
constexpr double kPi = std::numbers::pi;
constexpr int kMaxUnchangedFrames = 3;
// 低纹理土路 VO 返回 Unknown 时，只要帧已真实刷新且白线连续可跟进，允许按白线位移与有界步数兜底 ([H-05])。
constexpr int kMaxLowTextureFallbackSteps = 8;
constexpr int kMaxOfftrackReacquireSteps = 5;
constexpr int kMaxGuideBackSteps = 5;
constexpr int kTurnHintDecayFrames = 10;
constexpr double kPivotExitDeg = 18.0;

enum class HarvestOutcome {
    Done,
    SkippedStation,
    Fatal,
};

class WoodRun {
public:
    WoodRun(TaskContext& c, const Config& config)
        : ctx(c),
          cfg(config),
          joy(*c.touch, *c.mapper, *c.clock),
          safe(c.mapper->safe_rect()),
          width(c.mapper->frame_width()),
          height(c.mapper->frame_height()),
          scale(safe.h / 720.0),
          deadline(now() + 60.0 * cfg.effective_max_total_minutes()),
          station_deadline(now() + cfg.nav_timeout_per_tree_s) {
        joy.set_external_stop_probe([this] { return stopped(); });
    }

    bool run() {
        const bool want_ai_line = (cfg.line_detector == "ai");
        inland_ai = (want_ai_line && ctx.coastal_ai != nullptr)
                        ? ctx.coastal_ai->resolve_inland_segmenter("v7", ctx.resolver)
                        : nullptr;
        chop_tile_ai = nullptr;
        tile_tracker_.reset();
        if (want_ai_line && ctx.coastal_ai != nullptr) {
            std::vector<std::string> tile_warnings;
            std::string tile_file;
            chop_tile_ai = ctx.coastal_ai->resolve_chop_tile_segmenter(ctx.resolver, &tile_warnings, &tile_file);
            if (chop_tile_ai != nullptr) {
                detail::emit_info(
                    ctx, "白线砍树：已启用砍树点 AI 语义分割模型（" + tile_file + "），支持树冠遮挡半块砖两帧复核进站。");
            } else {
                detail::emit_warn(
                    ctx, "白线砍树：砍树点 AI 语义分割模型未就绪，砍树点识别自动回退传统颜色规则。");
            }
        }
        if (want_ai_line && inland_ai != nullptr) {
            detail::emit_info(
                ctx, "白线砍树（AI 增强模式）：复用 4 类 inland_seg 识别白线与耕土，结合砍树点 AI 模型停步。不开地图，不写旧岛屿进度。");
        } else {
            if (want_ai_line) {
                detail::emit_warn(
                    ctx, "白线砍树：已选 AI 白线但 inland_seg 模型未就绪，自动回退传统 CV 白线检测。");
            }
            detail::emit_info(
                ctx, "白线砍树：从路线起点向前，靠原始沙土站点停步。不开地图，不写旧岛屿进度。");
        }
        Image previous;
        int unchanged = 0;
        int low_texture_steps = 0;
        int lost = 0;
        int still = 0;
        int clear_steps = 0;
        int steps_since_harvest = 0;
        int offtrack_steps = 0;
        int guide_back_steps = 0;
        int turn_hint_sign = 0;
        int turn_hint_decay = 0;
        bool pivot_turn_active = false;
        double still_since = 0.0;
        double total_turn = 0.0;
        bool leaving = false;
        bool moved = false;
        bool has_prev_route = false;
        Point prev_nearest{};
        double prev_heading = heading;
        int trip_steps = 0;
        double last_auto_jump_s = -1e9;
        const int eff_max_trees = cfg.effective_max_trees();
        const int eff_max_steps = cfg.effective_max_steps();
        auto hit_step_limit = [&]() -> bool {
            ++trip_steps;
            return eff_max_steps > 0 && trip_steps >= eff_max_steps;
        };

        while (!stopped()) {
            if (now() >= station_deadline) {
                return fail("寻找下一站超时，已停止移动");
            }
            Image frame = capture();
            if (frame.empty()) {
                if (custom_deadline_reached()) {
                    joy.release_all();
                    return complete("已达自定义最长时长");
                }
                return fail("截图失败或显示区域已改变");
            }
            if (cfg.auto_jump && (now() - last_auto_jump_s) >= 0.55 &&
                JumpPromptDetector::is_visible(frame.view(), *ctx.mapper)) {
                (void)joy.tap_slot("jump_button", 0.04);
                last_auto_jump_s = now();
            }
            if (const auto nr = net_guard_.check_throttled(
                    ctx, frame.view(), &joy, 2.0, /*require_visual_hint=*/true, /*unconditional_ocr_interval_s=*/8.0);
                !nr.ok_to_continue()) {
                return false;
            } else if (nr.recovered()) {
                previous = {};
                unchanged = 0;
                lost = 0;
                still = 0;
                continue;
            }
            bool pending_low_texture_verify = false;
            bool step_progressed = false;
            if (!previous.empty()) {
                const auto motion = route_motion_detail(previous.view(), frame.view());
                if (!motion.frame_changed) {
                    // 缓存/静止帧：保持移动前帧作为基准，不重复推杆。
                    still = 0;
                    if (++unchanged >= kMaxUnchangedFrames) {
                        const auto nr = net_guard_.check_and_recover(
                            ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                        if (!nr.ok_to_continue()) {
                            return false;
                        }
                        if (nr.recovered()) {
                            previous = {};
                            unchanged = 0;
                            lost = 0;
                            still = 0;
                            continue;
                        }
                        return fail("移动后无法确认画面更新，已停止推杆");
                    }
                    wait(0.12);
                    continue;
                }
                unchanged = 0;
                if (motion.status == RouteMotionStatus::Unknown && motion.low_texture_vo) {
                    // 画面已变但低纹理土路 VO 不可信：先观察白线连续性，再决定是否按白线兜底续走 ([H-05])。
                    still = 0;
                    pending_low_texture_verify = true;
                } else if (motion.status == RouteMotionStatus::NoProgress) {
                    low_texture_steps = 0;
                    if (++still == 1) still_since = now();
                    if (still == 2) {
                        // 连续两次无进展时先主动释放摇杆重置触点，防止虚拟摇杆漂移卡死。
                        joy.release_all();
                        wait(0.10);
                    }
                    if (still >= 3 && now() - still_since >= 2.5) {
                        return fail("连续移动后确认受阻");
                    }
                    previous = {};
                } else {
                    still = 0;
                    low_texture_steps = 0;
                    step_progressed = true;
                    previous = {};
                }
            }

            Image recovery_wl;
            BehindRevealPick behind_reveal{};
            const auto route = observe(frame.view(), leaving, &recovery_wl, /*include_tiles=*/!leaving, &behind_reveal);
            if (route.status != RouteStatus::Follow &&
                !(route.status == RouteStatus::End && route.station_side && !leaving)) {
                still = 0;
                // 拐弯冲出草地或砍树偏移后优先尝试有界脱线重获与宽窗回线，避免直角弯过早判死路。
                if (moved && !route.station_side &&
                    (route.status == RouteStatus::Lost || route.status == RouteStatus::End)) {
                    if (offtrack_steps < kMaxOfftrackReacquireSteps) {
                        const Image& wl_mask =
                            recovery_wl.empty()
                                ? extract_soil_sandwich_white_line(frame.view(), {}, ctx.mapper)
                                : recovery_wl;
                        if (const auto reacq = check_offtrack_reacquire(
                                wl_mask.view(), route.feet, scale, heading, turn_hint_sign, ctx.mapper);
                            reacq.has_value() && reacq->found &&
                            std::abs(std::remainder(reacq->angle - heading, 2.0 * kPi)) <= 2.35) {
                            ++offtrack_steps;
                            lost = 0;
                            if (reacq->side_sign != 0) {
                                turn_hint_sign = reacq->side_sign;
                                turn_hint_decay = kTurnHintDecayFrames;
                            }
                            if (stopped() || !joy.step_move(reacq->angle, 0.72, 0.16, true)) {
                                if (custom_deadline_reached()) {
                                    joy.release_all();
                                    return complete("已达自定义最长时长");
                                }
                                return fail("脱线重获触控未完成");
                            }
                            if (hit_step_limit()) {
                                joy.release_all();
                                return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                            }
                            wait(0.10);
                            previous = std::move(frame);
                            continue;
                        }
                    }
                    if (guide_back_steps < kMaxGuideBackSteps) {
                        if (const auto gb = guide_back_to_line(
                                frame.view(),
                                *ctx.mapper,
                                route,
                                heading,
                                "white_line",
                                {},
                                server_minute(),
                                cfg.sunrise,
                                cfg.sunset,
                                recovery_wl.empty() ? ImageView{} : recovery_wl.view());
                            gb.has_value() && gb->found &&
                            std::abs(std::remainder(gb->angle - heading, 2.0 * kPi)) <= 2.35) {
                            ++guide_back_steps;
                            lost = 0;
                            if (stopped() || !route_step(ctx, joy, gb->synthetic)) {
                                if (custom_deadline_reached()) {
                                    joy.release_all();
                                    return complete("已达自定义最长时长");
                                }
                                return fail("回线引导触控未完成");
                            }
                            if (hit_step_limit()) {
                                joy.release_all();
                                return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
                            }
                            wait(0.10);
                            previous = std::move(frame);
                            continue;
                        }
                    }
                }
                if (++lost < 3) {
                    wait(0.14);
                    continue;
                }
                if (const auto nr = net_guard_.check_and_recover(
                        ctx, frame.view(), &joy, /*require_visual_hint=*/false);
                    !nr.ok_to_continue()) {
                    return false;
                } else if (nr.recovered()) {
                    previous = {};
                    unchanged = 0;
                    lost = 0;
                    still = 0;
                    continue;
                }
                if (route.status == RouteStatus::End && moved) {
                    return done > 0 ? complete("已到开放路线尽头")
                                    : fail("已到尽头，未确认任何砍树站点");
                }
                return fail(route.status == RouteStatus::Ambiguous
                                ? "白线分叉或两侧站点有歧义"
                                : "无法确认脚下白线，请站在单宽土路起点并对准前方");
            }
            lost = 0;
            offtrack_steps = 0;
            guide_back_steps = 0;

            if (pending_low_texture_verify) {
                const bool route_progressed =
                    route.station_side != 0 ||
                    (has_prev_route &&
                     (std::hypot(route.nearest.x - prev_nearest.x, route.nearest.y - prev_nearest.y) >= 2.0 * scale ||
                      std::abs(std::remainder(route.heading - prev_heading, 2.0 * kPi)) >= 0.03));
                if (route_progressed) {
                    low_texture_steps = 0;
                    step_progressed = true;
                } else if (++low_texture_steps > kMaxLowTextureFallbackSteps) {
                    return fail("低纹理路段连续移动未确认进展，已停止推杆");
                }
                previous = {};
            }

            // 弯向记忆（TURN_HINT）与转正退出门限：为直角弯脱线重获提供优先弯向。
            if (route.status == RouteStatus::Follow) {
                const double turn_rad = std::remainder(route.angle - heading, 2.0 * kPi);
                const double turn_deg = std::abs(turn_rad) * (180.0 / kPi);
                if (route.bend || turn_deg >= 32.0) {
                    turn_hint_sign = (turn_rad >= 0.0) ? 1 : -1;
                    turn_hint_decay = kTurnHintDecayFrames;
                    pivot_turn_active = true;
                } else if (pivot_turn_active && turn_deg <= kPivotExitDeg) {
                    pivot_turn_active = false;
                } else if (turn_hint_decay > 0 && --turn_hint_decay == 0) {
                    turn_hint_sign = 0;
                }
            }

            if (leaving) {
                // 每次采收后必须真实推进至少 2 步并重新经过普通白线，防止静止/抖动帧或离站跳过 tile 推理时过早解除冷却导致同站复砍。
                if (route.station_side ||
                    std::hypot(route.nearest.x - route.feet.x, route.nearest.y - route.feet.y) > 22.0 * scale) {
                    clear_steps = 0;
                } else if (steps_since_harvest >= 2 && step_progressed && ++clear_steps >= 2) {
                    leaving = false;
                }
            }

            // #762 密集树冠下身后晚露点位短距回退补砍（单次有界 <= 1.50s，且须远离刚砍站点 >= 6 步避免倒退复砍死循环）。
            if (behind_reveal.found && !route.station_side && !leaving && moved &&
                !backtrack_used_ && steps_since_last_harvest_ >= 6) {
                backtrack_used_ = true;
                const double back_angle = std::remainder(heading + kPi, 2.0 * kPi);
                const double back_s = std::clamp(
                    behind_reveal.back_dist_720 / 220.0, 0.22, ChopTileThresholds::kBehindRevealMaxBackS);
                if (!stopped() && joy.step_move(back_angle, 0.72, back_s, true)) {
                    joy.release_all();
                    wait(0.12);
                    previous = {};
                    continue;
                }
            }
            if (route.station_side && !leaving) {
                still = 0;
                low_texture_steps = 0;
                const HarvestOutcome outcome = harvest(route, frame);
                if (outcome == HarvestOutcome::Fatal) {
                    if (custom_deadline_reached()) {
                        joy.release_all();
                        return complete("已达自定义最长时长");
                    }
                    return false;
                }
                if (outcome == HarvestOutcome::Done) {
                    ++done;
                    detail::emit_info(ctx, "站点命中已确认，本次完成 " + std::to_string(done) + " 棵");
                    if (eff_max_trees > 0 && done >= eff_max_trees) {
                        return complete(cfg.custom_stop ? "已达到自定义砍树上限" : "已达到采集上限");
                    }
                    if (route.status == RouteStatus::End) {
                        return complete("已完成开放路线末站");
                    }
                } else if (route.status == RouteStatus::End) {
                    return done > 0 ? complete("已到开放路线尽头")
                                    : fail("已到尽头，未确认任何砍树站点");
                }
                station_deadline = now() + cfg.nav_timeout_per_tree_s;
                leaving = true;
                clear_steps = 0;
                steps_since_harvest = 0;
                steps_since_last_harvest_ = 0;
                pivot_turn_active = false;
                has_prev_route = false;
                previous = {};
                continue;
            }

            total_turn += std::remainder(route.heading - heading, 2.0 * kPi);
            if (std::abs(total_turn) > 1.96 * kPi) {
                return fail("路线疑似成环，防止重复采集");
            }
            LineObservation step_route = route;
            if (pivot_turn_active) {
                // 转正退出门限（<= 18°）达成前持续保持弯道小步稳转，避免出弯瞬间全速冲出窄路。
                step_route.bend = true;
            }
            if (stopped() || !route_step(ctx, joy, step_route)) {
                if (custom_deadline_reached()) {
                    joy.release_all();
                    return complete("已达自定义最长时长");
                }
                return fail("移动触控未完成");
            }
            if (hit_step_limit()) {
                joy.release_all();
                return complete("已达单趟最大步数保护上限（" + std::to_string(trip_steps) + " 步）");
            }
            if (leaving) {
                ++steps_since_harvest;
            }
            if (steps_since_last_harvest_ < 100) {
                ++steps_since_last_harvest_;
            }
            if (steps_since_last_harvest_ >= 6) {
                backtrack_used_ = false;
            }
            // 修复 [H-05]：推杆结束后补齐 >= 0.10s 画面结算等待，避免紧贴抬指截到移动前缓存帧。
            wait(0.10);
            prev_nearest = route.nearest;
            prev_heading = route.heading;
            has_prev_route = true;
            heading = route.heading;
            moved = true;
            previous = std::move(frame);
        }
        if (custom_deadline_reached()) {
            joy.release_all();
            return complete("已达自定义最长时长");
        }
        return fail("运行时间已到");
    }

private:
    double now() const { return ctx.clock->now_s(); }
    static services::AutoEatServiceConfig make_woodcut_eat_config() noexcept {
        services::AutoEatServiceConfig ecfg{};
        // 对齐白线砍树既有语义：挥斧动作期间 is_idle_hud 可能短暂为 false，不按空闲 HUD 强拒进食。
        ecfg.require_idle_hud = false;
        return ecfg;
    }
    bool is_bag_or_tool_stopped(const ImageView& view) const {
        if (ctx.ocr == nullptr || ctx.mapper == nullptr || view.empty()) return false;
        const auto hits = detail::ocr_roi(ctx, view, ctx.mapper->roi("center_toast"));
        return perception::default_ui_lexicon().is_bag_or_tool_stop(perception::extract_ocr_texts(hits));
    }
    services::ServiceContext make_service_context() {
        services::ServiceContext sctx = detail::make_service_context(ctx);
        sctx.capture_frame = [this]() -> Result<Image> {
            Image f = capture();
            if (f.empty()) {
                return Result<Image>::failure(ErrorCode::PerceptionEmptyFrame, "白线砍树抓帧失败");
            }
            return Result<Image>::success(std::move(f));
        };
        sctx.is_stopping = [this]() { return stopped(); };
        return sctx;
    }
    services::GuardPolicy make_eat_policy(bool allow_eat_flag) {
        // 砍树场景严格禁止打开工具轮盘（allow_tool_wheel=false），进食前由策略钩子安全松开摇杆。
        services::GuardPolicy policy = services::GuardPolicy::woodcutting();
        policy.allow_eat = allow_eat_flag;
        policy.release_joystick = [this]() { joy.release_all(TouchReleaseReason::Interact); };
        return policy;
    }
    bool is_low_stamina_now(const ImageView& view) {
        if (!ctx.food || view.empty()) return false;
        eat_service_.bag_backoff() = ctx.food->bag_backoff();
        services::ServiceContext sctx = make_service_context();
        perception::FramePerception fp;
        fp.reset_for_frame(view, ++observe_frame_seq_);
        const auto v = eat_service_.evaluate_stamina(sctx, fp, make_eat_policy(/*allow_eat_flag=*/true), now());
        if (v.decision == services::StaminaDecision::LatchSuppressed ||
            v.decision == services::StaminaDecision::CooldownActive) {
            return false;
        }
        return v.hunger_zero || v.low_stamina_toast;
    }
    bool try_safe_woodcut_eat(Image& cur) {
        if (!ctx.food || cur.empty()) return false;
        auto& backoff = ctx.food->bag_backoff();
        eat_service_.bag_backoff() = backoff;
        services::ServiceContext sctx = make_service_context();
        perception::FramePerception fp;
        fp.reset_for_frame(cur.view(), ++observe_frame_seq_);
        const services::GuardPolicy policy = make_eat_policy(cfg.auto_eat);
        const auto er = eat_service_.execute_eat(sctx, fp, policy, now(), /*force_attempt=*/false);
        backoff = eat_service_.bag_backoff();
        if (er.outcome == services::EatOutcome::AteRestored || er.outcome == services::EatOutcome::NotNeeded) {
            return capture_settled(cur, 0.10, /*require_change=*/false);
        }
        // 冷却退避或挥斧期间食物槽短暂隐藏超时（零错误、非 HUD 阻塞）：按暂缓续跑处理，严禁误判 Fatal 停机。
        if (er.outcome == services::EatOutcome::Deferred && !er.hud_pre_blocked) {
            detail::emit_info(ctx, "白线砍树暂缓本轮补食（" + er.message + "），继续挥斧流程");
            return capture_settled(cur, 0.08, /*require_change=*/false);
        }
        const std::string_view diag_code = er.diagnostics.code();
        std::string diag_msg = "白线砍树补食未确认";
        if (!diag_code.empty()) {
            diag_msg += " [" + std::string(diag_code) + "]";
        }
        if (!er.message.empty()) {
            diag_msg += "：" + er.message;
        }
        detail::emit_warn(ctx, diag_msg);
        return false;
    }

    bool stopped() const {
        return ctx.should_stop() || now() >= deadline || ctx.mapper->safe_rect() != safe ||
               ctx.mapper->frame_width() != width || ctx.mapper->frame_height() != height;
    }
    bool custom_deadline_reached() const {
        return cfg.custom_stop && !ctx.should_stop() && now() >= deadline &&
               ctx.mapper->safe_rect() == safe && ctx.mapper->frame_width() == width &&
               ctx.mapper->frame_height() == height;
    }
    bool fail(std::string_view what) {
        if (!ctx.should_stop() && !custom_deadline_reached()) {
            detail::emit_err(ctx, "白线砍树：" + std::string(what));
        }
        return false;
    }
    bool complete(const std::string& reason) {
        if (ctx.should_stop()) return false;
        detail::emit_ok(ctx, "白线砍树：" + reason + "，完成 " + std::to_string(done) + " 棵");
        return true;
    }
    void wait(double duration) {
        for (double left = duration; left > 1e-5 && !stopped(); left -= 0.05) {
            ctx.clock->sleep_s(std::min(0.05, left));
        }
    }
    Image capture() {
        if (stopped()) return {};
        auto f = ctx.frames->capture();
        if (!f.ok() || stopped() || f.value.width() != width || f.value.height() != height ||
            f.value.channels() < 3) {
            return {};
        }
        return std::move(f.value);
    }
    int server_minute() const {
        return cfg.now_epoch_sec_override > 0
                   ? static_cast<int>(((cfg.now_epoch_sec_override / 60 + 480) % 1440 + 1440) % 1440)
                   : -1;
    }
    LineObservation observe(const ImageView& frame,
                            bool returning = false,
                            Image* out_recovery_wl = nullptr,
                            bool include_tiles = true,
                            BehindRevealPick* out_behind_reveal = nullptr) {
        // 绑定单帧 FramePerception 缓存：同帧 chop_tile_seg 与 inland_seg_v7 共享唯一一次 1280x720->480x288 缩放。
        frame_perception_.reset_for_frame(frame, ++observe_frame_seq_);
        perception::onnx::ScopedFramePerception frame_scope(frame_perception_);

        const int minute = server_minute();
        std::optional<ChopTileSegResult> tile_seg;
        // 非找树控制帧（如离开刚砍站点/回线重居中）跳过 chop_tile_seg 推理以降低 CPU 耗时（对齐上游 #777）。
        if (include_tiles && !returning && chop_tile_ai != nullptr && chop_tile_ai->ready()) {
            tile_seg = chop_tile_ai->segment(
                frame, frame.width(), frame.height(),
                ChopTileSegmenterAI::kDefaultTileThr,
                ChopTileSegmenterAI::kDefaultSoilThr,
                /*mask_hud_and_player=*/true,
                ctx.mapper,
                ChopTileSegmenterAI::kDefaultGrowThr);
        }
        const bool use_ai_tiles = tile_seg.has_value() && !tile_seg->tile_mask.empty();

        LineObservation obs{};
        bool observed = false;
        if (inland_ai != nullptr) {
            if (auto seg = inland_ai->segment(frame, frame.width(), frame.height());
                seg.has_value() && !seg->white_line_mask.empty()) {
                obs = observe_route(frame,
                                    *ctx.mapper,
                                    heading,
                                    "white_line",
                                    {},
                                    minute,
                                    cfg.sunrise,
                                    cfg.sunset,
                                    /*wood_stations=*/include_tiles && !use_ai_tiles,
                                    returning,
                                    seg->white_line_mask.view(),
                                    seg->water_mask_small.view(),
                                    seg->soil_mask.view(),
                                    /*prefer_neural_white_line=*/true);
                if (out_recovery_wl != nullptr &&
                    (obs.status == RouteStatus::Lost || obs.status == RouteStatus::End)) {
                    *out_recovery_wl = fuse_inland_white_line_mask(frame,
                                                                   seg->white_line_mask.view(),
                                                                   seg->water_mask_small.view(),
                                                                   ctx.mapper,
                                                                   /*include_soil_sandwich=*/true,
                                                                   seg->soil_mask.view());
                }
                observed = true;
            }
        }
        if (!observed) {
            obs = observe_route(frame,
                                *ctx.mapper,
                                heading,
                                "white_line",
                                {},
                                minute,
                                cfg.sunrise,
                                cfg.sunset,
                                /*wood_stations=*/include_tiles && !use_ai_tiles,
                                returning);
        }

        if (use_ai_tiles && include_tiles && !returning &&
            (obs.status == RouteStatus::Follow || obs.status == RouteStatus::End)) {
            const auto fresh = extract_chop_tile_candidates(
                tile_seg->tile_mask.view(), obs.feet, obs.heading, scale, /*using_ai=*/true);
            const auto trusted = tile_tracker_.update_and_filter(
                fresh, 0.0, 0.0, ChopTileThresholds::kTaskAiTrustAreaPx720);
            const auto pick = pick_trusted_chop_station(
                trusted, 42.0, /*allow_opposite_pair=*/true);
            if (pick.ambiguous) {
                obs.status = RouteStatus::Ambiguous;
                obs.station_side = 0;
                obs.station = {};
            } else if (pick.found) {
                obs.station_side = pick.side;
                obs.station = pick.station;
            } else if (out_behind_reveal != nullptr) {
                const bool recently_chopped = (steps_since_last_harvest_ < 8);
                *out_behind_reveal = pick_behind_reveal_station(trusted, recently_chopped);
            }
        }
        return obs;
    }
    bool capture_settled(Image& frame, double delay, bool require_change) {
        wait(delay);
        if (stopped()) return false;
        if (!require_change) {
            auto next = capture();
            if (next.empty()) return false;
            frame = std::move(next);
            return true;
        }
        for (int i = 0; i < 3 && !stopped(); ++i) {
            auto next = capture();
            if (next.empty()) return false;
            if (route_frame_changed(frame.view(), next.view())) {
                frame = std::move(next);
                return true;
            }
            wait(0.10);
        }
        return false;
    }
    bool has_pickup_pill(const ImageView& frame) {
        if (!ctx.ocr || stopped()) return false;
        for (const Rect& box : PickupDetector::detect_dark_interact_pills(frame, *ctx.mapper)) {
            if (stopped()) return false;
            const auto hits = detail::ocr_roi(ctx, frame, box);
            if (!detail::find_ocr_any(hits, {"雪球"}) && detail::find_ocr_any(hits, {"拾取"})) {
                return true;
            }
        }
        return false;
    }

    std::optional<nav::TrunkCandidate> trunk(const ImageView& f,
                                             const LineObservation& r,
                                             bool close) {
        const double factor = close ? 1.40 : 2.0;
        const double x = r.feet.x + (r.station.x - r.feet.x) * factor;
        const double y = r.feet.y + (r.station.y - r.feet.y) * factor;
        const Rect box{
            static_cast<int>(x - 78.0 * scale),
            static_cast<int>(y - 230.0 * scale),
            static_cast<int>(156.0 * scale),
            static_cast<int>(289.0 * scale),
        };
        const auto t = nav::detect_3d_tree_trunk(f, box, false);
        if (!t || std::abs(t->base_y - y) > 65.0 * scale || t->height < 36.0 * scale ||
            t->width > 88.0 * scale || t->height < t->width * 1.3) {
            return std::nullopt;
        }
        const double dx = t->cx - r.feet.x;
        const double dy = t->base_y - r.feet.y;
        if (dx * (r.station.x - r.feet.x) + dy * (r.station.y - r.feet.y) <= 0.0 ||
            std::hypot(dx, dy) > (close ? 155.0 : 222.0) * scale) {
            return std::nullopt;
        }
        return t;
    }

    bool interact(Image& frame, bool shake) {
        if (!ctx.ocr) return !stopped();
        for (int i = 0; i < (shake ? 1 : 4) && !stopped(); ++i) {
            bool clicked = false;
            for (const Rect& box :
                 PickupDetector::detect_dark_interact_pills(frame.view(), *ctx.mapper)) {
                if (stopped()) return false;
                const auto hits = detail::ocr_roi(ctx, frame.view(), box);
                if (detail::find_ocr_any(hits, {"雪球"}) ||
                    !detail::find_ocr_any(hits, {shake ? "摇树" : "拾取"})) {
                    continue;
                }
                // 小胶囊消失可能不触发全屏大面积差异，点击后按定时结算重新抓帧继续校验，防止假报错中断。
                if (stopped() || !joy.tap_action(box.center(), 0.05, false) ||
                    !capture_settled(frame, 0.30, /*require_change=*/false)) {
                    return false;
                }
                clicked = true;
                break;
            }
            if (!clicked) break;
        }
        return !stopped();
    }

    HarvestOutcome harvest(const LineObservation& r, Image& frame) {
        joy.release_all(TouchReleaseReason::Interact);
        if (!capture_settled(frame, 0.08, /*require_change=*/false)) {
            fail("停步后无法获取最新画面");
            return HarvestOutcome::Fatal;
        }
        const auto check = observe(frame.view());
        // 修复 [H-08]：停步惯性微滑导致 Follow -> End 时，只要同侧站点一致仍视为复核通过。
        const bool check_status_ok =
            (check.status == RouteStatus::Follow || check.status == RouteStatus::End);
        if (!check_status_ok || check.station_side != r.station_side) {
            detail::emit_info(ctx, "白线砍树：停步复核未确认同侧沙土站点，按误停跳过继续巡走");
            return HarvestOutcome::SkippedStation;
        }
        if (!trunk(frame.view(), check, false)) {
            detail::emit_info(ctx, "白线砍树：站点外侧未见可砍树干，跳过该站点继续巡走");
            return HarvestOutcome::SkippedStation;
        }
        if (!route_axe_ready(ctx, frame.view())) {
            fail("请预先装备斧头并校准操作图标，未确认工具时不会挥斧");
            return HarvestOutcome::Fatal;
        }

        const double approach =
            std::atan2(check.station.y - check.feet.y, check.station.x - check.feet.x);
        const bool ok =
            !stopped() && joy.step_move(approach, 0.78, joy.is_multitouch() ? 0.125 : 0.18, true);
        joy.release_all(TouchReleaseReason::Interact);
        if (!ok || !capture_settled(frame, 0.14, /*require_change=*/true)) {
            fail("靠近树干后无画面回执");
            return HarvestOutcome::Fatal;
        }
        if (cfg.species_mode == "shake_then_chop" && !interact(frame, true)) {
            fail("摇树操作未确认");
            return HarvestOutcome::Fatal;
        }

        bool hit = false;
        if (cfg.chop_mode == "hold") {
            const auto init_trunk = trunk(frame.view(), check, true);
            if (!init_trunk || !route_axe_ready(ctx, frame.view())) {
                fail("未能复核近处树干和斧头");
                return HarvestOutcome::Fatal;
            }

            nav::HoldChopOptions hold_opts{};
            hold_opts.duration_s = cfg.hold_chop_seconds;
            hold_opts.auto_eat = cfg.auto_eat;

            nav::HoldChopCallbacks hold_cb{};
            hold_cb.is_stopped = [this]() { return stopped(); };
            hold_cb.capture_frame = [this]() { return capture(); };
            hold_cb.has_trunk = [this, &check](const ImageView& view) {
                return trunk(view, check, true).has_value();
            };
            hold_cb.has_pickup_pill = [this](const ImageView& view) {
                return has_pickup_pill(view);
            };
            hold_cb.is_axe_ready = [this](const ImageView& view) {
                return route_axe_ready(ctx, view);
            };
            hold_cb.has_hit_feedback = [init_bbox = init_trunk->bbox](const ImageView& before,
                                                                      const ImageView& after) {
                return nav::detect_chop_hit_feedback(before, after, init_bbox, false).hit;
            };
            hold_cb.is_low_stamina = [this](const ImageView& view) {
                return is_low_stamina_now(view);
            };
            hold_cb.try_auto_eat = [this](Image& cur) {
                return try_safe_woodcut_eat(cur);
            };
            hold_cb.is_bag_full = [this](const ImageView& view) {
                return is_bag_or_tool_stopped(view);
            };

            const auto hr = nav::run_woodcut_hold_chop(ctx, joy, frame, hold_opts, hold_cb);
            if (!hr.ok()) {
                fail(hr.reason.empty() ? "长按挥斧中止" : hr.reason.c_str());
                return HarvestOutcome::Fatal;
            }
            hit = hr.hit_confirmed;
        } else {
            for (int i = 0; i < cfg.hits_per_tree && !stopped(); ++i) {
                if (is_low_stamina_now(frame.view())) {
                    if (!cfg.auto_eat || stopped()) {
                        fail("体力不足，已停手");
                        return HarvestOutcome::Fatal;
                    }
                    if (!try_safe_woodcut_eat(frame)) {
                        fail("补食未确认，已停手");
                        return HarvestOutcome::Fatal;
                    }
                }
                const auto t = trunk(frame.view(), check, true);
                if (!t && hit) break;
                if (!t || !route_axe_ready(ctx, frame.view())) {
                    fail("未能复核近处树干和斧头");
                    return HarvestOutcome::Fatal;
                }
                const bool had_pickup_before = has_pickup_pill(frame.view());
                if (stopped() || !joy.tap_slot("cast_button", 0.09, false)) {
                    fail("挥斧触控未受理");
                    return HarvestOutcome::Fatal;
                }
                Image before = frame.clone();
                if (!capture_settled(frame, 0.42, /*require_change=*/true)) {
                    fail("挥斧后画面无更新");
                    return HarvestOutcome::Fatal;
                }
                if (is_bag_or_tool_stopped(frame.view())) {
                    fail("背包已满或工具耐久耗尽");
                    return HarvestOutcome::Fatal;
                }
                const auto feedback =
                    nav::detect_chop_hit_feedback(before.view(), frame.view(), t->bbox, false);
                const bool new_pickup_appeared = !had_pickup_before && has_pickup_pill(frame.view());
                if (!feedback.hit && !new_pickup_appeared) {
                    fail("树干未响应，停止补砍");
                    return HarvestOutcome::Fatal;
                }
                hit = true;
                // 挥斧冷却窗口无需强制要求站立帧再次发生画面抖动，避免多斧连砍在低波动画面假失败。
                if (i + 1 < cfg.hits_per_tree && !capture_settled(frame, 0.32, /*require_change=*/false)) {
                    fail("未确认下一次挥斧窗口");
                    return HarvestOutcome::Fatal;
                }
            }
        }
        if (stopped()) {
            fail("到达时限或显示区域改变");
            return HarvestOutcome::Fatal;
        }
        if (!hit) {
            fail("未能确认命中");
            return HarvestOutcome::Fatal;
        }
        if (!interact(frame, false)) {
            fail("拾取未确认");
            return HarvestOutcome::Fatal;
        }
        // 树干已倒下时向前轻迈一小步拾取散落前方的木头/果实，拾取后反向退回一小步贴近白线，避免单宽土路连续外移脱线。
        if (!stopped() && ctx.ocr && r.status != RouteStatus::End && !trunk(frame.view(), check, true)) {
            const double pickup_step_s = joy.is_multitouch() ? 0.09 : 0.12;
            const bool step_ok = joy.step_move(approach, 0.55, pickup_step_s, true);
            joy.release_all(TouchReleaseReason::Interact);
            if (step_ok) {
                const bool settled = capture_settled(frame, 0.12, /*require_change=*/false);
                if (settled && !interact(frame, false)) {
                    fail("前移拾取未确认");
                    return HarvestOutcome::Fatal;
                }
                if (!stopped()) {
                    const double retreat = std::remainder(approach + kPi, 2.0 * kPi);
                    (void)joy.step_move(retreat, 0.55, pickup_step_s, true);
                    joy.release_all(TouchReleaseReason::Interact);
                    wait(0.08);
                }
            }
        }
        return HarvestOutcome::Done;
    }

    TaskContext& ctx;
    const Config& cfg;
    VirtualJoystick joy;
    Rect safe;
    int width;
    int height;
    double scale;
    double deadline;
    double station_deadline;
    double heading = -kPi / 2.0;
    int done = 0;
    const InlandSegmenterAI* inland_ai = nullptr;
    const ChopTileSegmenterAI* chop_tile_ai = nullptr;
    perception::FramePerception frame_perception_{};
    std::uint64_t observe_frame_seq_ = 0;
    ChopTileTrustTracker tile_tracker_{};
    bool backtrack_used_ = false;
    int steps_since_last_harvest_ = 100;
    NetworkReconnectGuard net_guard_{};
    services::AutoEatService eat_service_{make_woodcut_eat_config()};
};

} // namespace

bool run_auto_woodcutting(TaskContext& ctx) {
    return run_auto_woodcutting(ctx, Config{});
}

bool run_auto_woodcutting(TaskContext& ctx, const Config& cfg) {
    if (!ctx.frames || !ctx.touch || !ctx.mapper || !ctx.clock || ctx.should_stop()) {
        return false;
    }
    if (!cfg.valid || cfg.hits_per_tree < 1 || cfg.hits_per_tree > 8 || cfg.max_trees < 0 ||
        !std::isfinite(cfg.max_total_minutes) || !std::isfinite(cfg.nav_timeout_per_tree_s)) {
        detail::emit_err(ctx, "白线砍树参数无效，请检查日照设置与次数");
        return false;
    }
    if (cfg.species_mode != "all" && cfg.species_mode != "shake_then_chop") {
        detail::emit_err(ctx, "白线不区分树种，不会把仅摇果或限定树种改为全部砍伐。请检查旧计划。");
        return false;
    }
    if (cfg.line_detector != "cv" && cfg.line_detector != "ai") {
        detail::emit_err(ctx, "白线砍树白线检测后端无效（仅支持 cv 或 ai）");
        return false;
    }
    if ((cfg.chop_mode != "tap" && cfg.chop_mode != "hold") ||
        !nav::is_valid_hold_chop_seconds(cfg.hold_chop_seconds)) {
        detail::emit_err(ctx, "白线砍树挥斧模式或长按时长无效（时长需在 1.0~15.0 秒）");
        return false;
    }
    return WoodRun(ctx, cfg).run();
}

} // namespace petit
