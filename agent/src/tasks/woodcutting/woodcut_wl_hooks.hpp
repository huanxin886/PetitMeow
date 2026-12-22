#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

#include "chop_tile_ai.hpp"
#include "petit/coastal_ai.hpp"
#include "petit/line_route.hpp"
#include "petit/nav/task_nav_actions.hpp"
#include "petit/nav/white_line_navigator.hpp"
#include "petit/nav/woodcutting_vision.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/services/eat_service.hpp"

namespace petit::nav {

// 白线砍树业务钩子：将巡线主循环委托给 WhiteLineNavigator，仅负责砍树专属感知、
// 双侧对称站点防粘滞、树冠晚露短距回退、低纹理 [H-05] 进展校验、无树步数预算与挥斧/补食/拾取。
class WoodcutHooks final : public IWhiteLineTaskHooks {
public:
    WoodcutHooks(TaskContext& ctx,
                 const AutoWoodcuttingConfig& cfg,
                 const InlandSegmenterAI* inland_ai,
                 const ChopTileSegmenterAI* chop_tile_ai);

    [[nodiscard]] int done_count() const noexcept { return done_; }
    [[nodiscard]] int trip_steps() const noexcept { return trip_steps_; }
    [[nodiscard]] int server_minute() const noexcept;

    WhiteLineHookResult on_pitch_locked(VirtualJoystick& joy) override;
    WhiteLineHookResult on_tick_begin() override;
    WhiteLineHookResult on_frame_motion(const ImageView& prev,
                                        const ImageView& cur,
                                        bool frame_changed,
                                        VirtualJoystick& joy) override;
    void on_network_recovered() override;
    std::optional<WhiteLineSnapshot> custom_observe(const ImageView& frame,
                                                    double heading) override;
    std::optional<bool> on_startup_align(const ImageView& frame,
                                         const WhiteLineSnapshot& snap,
                                         VirtualJoystick& joy,
                                         double& heading) override;
    std::optional<bool> on_startup_flip_180(const ImageView& frame,
                                            const WhiteLineSnapshot& snap,
                                            VirtualJoystick& joy,
                                            double& heading) override;
    WhiteLineHookResult on_frame_observed(Image& frame,
                                          int forward_steps,
                                          const WhiteLineSnapshot& snap,
                                          VirtualJoystick& joy) override;
    WhiteLineHookResult on_pause_act(Image& frame,
                                     double heading,
                                     VirtualJoystick& joy) override;
    WhiteLineHookResult on_step_progress(int forward_steps,
                                         const WhiteLineSnapshot& snap) override;
    WhiteLineHookResult on_recovery_step(int side_sign) override;
    WhiteLineHookResult on_corner_before_turn(Image& frame,
                                              double heading,
                                              VirtualJoystick& joy) override;
    WhiteLineHookResult on_dead_end(int uturn_count,
                                    Image& frame,
                                    double heading,
                                    VirtualJoystick& joy) override;
    bool request_gentle_step() const override { return pivot_turn_active_ || tile_ahead_; }
    int preferred_turn_sign() const override { return turn_hint_sign_; }

private:
    enum class HarvestOutcome {
        Done,
        SkippedStation,
        Fatal,
    };

    enum class StepStopKind {
        None,
        MaxSteps,
        NoTreeBudget,
    };

    static services::AutoEatServiceConfig make_woodcut_eat_config() noexcept;
    double now() const;
    bool stopped() const;
    bool custom_deadline_reached() const;
    void wait(double duration);
    Image capture();
    bool capture_settled(Image& frame, double delay, bool require_change);

    bool is_bag_or_tool_stopped(const ImageView& view) const;
    services::ServiceContext make_service_context();
    services::GuardPolicy make_eat_policy(bool allow_eat_flag, VirtualJoystick& joy);
    bool is_low_stamina_now(const ImageView& view, VirtualJoystick& joy);
    bool try_safe_woodcut_eat(Image& cur, VirtualJoystick& joy);

    LineObservation observe_internal(const ImageView& frame,
                                     double query_heading,
                                     bool returning,
                                     Image* out_recovery_wl = nullptr,
                                     bool include_tiles = true,
                                     BehindRevealPick* out_behind_reveal = nullptr,
                                     bool* out_tile_ahead = nullptr,
                                     bool* out_has_opposite_pair = nullptr,
                                     bool* out_has_unmasked_row_cand = nullptr);

    bool has_pickup_pill(const ImageView& frame);
    std::optional<TrunkCandidate> detect_trunk(const ImageView& frame,
                                               const LineObservation& route,
                                               bool close) const;
    bool interact_pill(Image& frame, VirtualJoystick& joy, bool shake);
    bool ensure_axe_equipped(Image& frame, VirtualJoystick& joy);
    HarvestOutcome harvest(const LineObservation& route,
                           Image& frame,
                           VirtualJoystick& joy,
                           double cur_heading);

    StepStopKind advance_and_check_steps() noexcept;
    WhiteLineHookResult make_step_stop_result(StepStopKind kind) const;

    TaskContext& ctx_;
    const AutoWoodcuttingConfig& cfg_;
    const InlandSegmenterAI* inland_ai_ = nullptr;
    const ChopTileSegmenterAI* chop_tile_ai_ = nullptr;

    Rect safe_{};
    int width_ = 0;
    int height_ = 0;
    double scale_ = 1.0;
    double deadline_ = 0.0;
    double station_deadline_ = 0.0;
    int eff_max_trees_ = 0;
    int eff_max_steps_ = 0;
    int step_budget_no_tree_ = 0;

    int done_ = 0;
    int trip_steps_ = 0;
    int last_tree_step_ = 0;
    int still_ = 0;
    double still_since_ = 0.0;
    int low_texture_steps_ = 0;
    bool pending_low_texture_verify_ = false;
    bool step_progressed_ = false;

    bool leaving_ = false;
    int clear_steps_ = 0;
    int steps_since_harvest_ = 0;
    int steps_since_last_harvest_ = 100;
    bool backtrack_used_ = false;

    int turn_hint_sign_ = 0;
    int turn_hint_decay_ = 0;
    bool pivot_turn_active_ = false;
    double total_turn_ = 0.0;
    bool has_prev_route_ = false;
    Point prev_nearest_{};
    double prev_heading_ = -3.14159265358979323846 * 0.5;
    double observed_heading_ = -3.14159265358979323846 * 0.5;

    int chopped_row_side_mask_ = 0;
    int chopped_row_mask_step_ = -1;
    BehindRevealPick behind_reveal_{};
    bool tile_ahead_ = false;
    bool has_opposite_pair_ = false;
    LineObservation pending_harvest_route_{};
    std::string last_fatal_reason_;

    perception::FramePerception frame_perception_{};
    std::uint64_t observe_frame_seq_ = 0;
    ChopTileTrustTracker tile_tracker_{};
    services::AutoEatService eat_service_{make_woodcut_eat_config()};
};

} // namespace petit::nav
