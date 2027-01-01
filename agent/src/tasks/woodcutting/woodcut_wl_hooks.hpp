#pragma once

#include <cstdint>
#include <memory>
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
#include "petit/woodcutting_tuning_profile.hpp"
#include "woodcut_frame_cache.hpp"
#include "woodcut_session_ops.hpp"

namespace petit::nav {

// 白线砍树业务钩子：将巡线主循环委托给 WhiteLineNavigator，仅负责砍树专属感知、
// 双侧对称站点防粘滞、树冠晚露短距回退、低纹理 [H-05] 进展校验、无树步数预算与挥斧/补食/拾取。
class WoodcutHooks final : public IWhiteLineTaskHooks {
public:
    WoodcutHooks(TaskContext& ctx,
                 const AutoWoodcuttingConfig& cfg,
                 const InlandSegmenterAI* inland_ai,
                 const ChopTileSegmenterAI* chop_tile_ai);
    ~WoodcutHooks() override;

    [[nodiscard]] int done_count() const noexcept { return done_; }
    [[nodiscard]] int server_minute() const noexcept { return ops_.server_minute(); }

    // 切换白线/砍树点分割器时立即清空两层帧场景缓存（#1584）。
    void set_line_segmenter(const InlandSegmenterAI* inland_ai);
    void set_tile_segmenter(const ChopTileSegmenterAI* chop_tile_ai);
    void clear_scene_cache();
    [[nodiscard]] const WoodcutLineSceneCacheStats& scene_cache_stats() const noexcept {
        return scene_cache_.stats();
    }

    WhiteLineHookResult on_pitch_locked(VirtualJoystick& joy) override;
    WhiteLineHookResult on_tick_begin() override;
    WhiteLineHookResult on_frame_motion(const ImageView& prev,
                                        const ImageView& cur,
                                        bool frame_changed,
                                        VirtualJoystick& joy) override;
    void on_network_recovered() override;
    std::optional<WhiteLineSnapshot> custom_observe(const ImageView& frame,
                                                    double heading) override;
    std::optional<WhiteLineSnapshot> custom_observe_line_only(const ImageView& frame,
                                                              double heading) override;
    bool has_distinct_line_only_observe() const noexcept override { return true; }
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
    void on_corner_turned(int quarter_turns) override;
    WhiteLineHookResult on_dead_end(int uturn_count,
                                    Image& frame,
                                    double heading,
                                    VirtualJoystick& joy) override;
    int consume_missing_line_recovery_side() override;
    void clear_missing_line_recovery_hint() override;
    bool request_gentle_step() const override { return pivot_turn_active_ || tile_ahead_; }
    int preferred_turn_sign() const override { return turn_hint_sign_; }

private:
    enum class HarvestOutcome {
        Done,
        EmptyOrCooldown,
        SkippedStation,
        Fatal,
    };

    enum class StepStopKind {
        None,
        MaxSteps,
        NoTreeBudget,
    };

    double now() const { return ops_.now(); }
    bool stopped() const { return ops_.stopped(); }
    bool custom_deadline_reached() const { return ops_.custom_deadline_reached(); }
    void wait(double duration) { ops_.wait(duration); }
    Image capture() { return ops_.capture(); }
    bool capture_settled(Image& frame, double delay, bool require_change) {
        return ops_.capture_settled(frame, delay, require_change);
    }

    LineObservation observe_internal(const ImageView& frame,
                                     double query_heading,
                                     bool returning,
                                     Image* out_recovery_wl = nullptr,
                                     bool include_tiles = true,
                                     BehindRevealPick* out_behind_reveal = nullptr,
                                     bool* out_tile_ahead = nullptr,
                                     bool* out_has_opposite_pair = nullptr,
                                     bool* out_has_unmasked_row_cand = nullptr,
                                     std::optional<ChopTileCandidate>* out_untrusted_ready = nullptr,
                                     std::vector<ChopTileCandidate>* out_fresh_tiles = nullptr);

    std::optional<TrunkCandidate> detect_trunk(const ImageView& frame,
                                               const LineObservation& route,
                                               bool close) const;
    HarvestOutcome harvest(const LineObservation& route,
                           Image& frame,
                           VirtualJoystick& joy,
                           double cur_heading);

    const ChopTileTuningProfile& chop_tile_profile() const noexcept {
        if (has_active_woodcutting_profile()) {
            return active_chop_tile_profile();
        }
        return (fallback_profile_ != nullptr) ? fallback_profile_->chop_tile : active_chop_tile_profile();
    }

    StepStopKind advance_and_check_steps() noexcept;
    WhiteLineHookResult make_step_stop_result(StepStopKind kind) const;

    TaskContext& ctx_;
    const AutoWoodcuttingConfig& cfg_;
    const InlandSegmenterAI* inland_ai_ = nullptr;
    const ChopTileSegmenterAI* chop_tile_ai_ = nullptr;
    WoodcutSessionOps ops_;

    double scale_ = 1.0;
    double station_deadline_ = 0.0;
    int eff_max_trees_ = 0;
    int eff_max_steps_ = 0;
    int step_budget_no_tree_ = 0;

    int done_ = 0;
    int consecutive_empty_chops_ = 0;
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
    double leg_pos_px_720_ = 0.0;
    double behind_cleared_720_[2] = {-1e9, -1e9};
    double last_motion_progress_720_ = 0.0;
    bool pending_odometry_step_ = false;
    double pending_step_fallback_720_ = 55.0;

    int turn_hint_sign_ = 0;
    int turn_hint_decay_ = 0;
    bool pivot_turn_active_ = false;
    double total_turn_ = 0.0;
    bool has_prev_route_ = false;
    Point prev_nearest_{};
    double prev_heading_ = -3.14159265358979323846 * 0.5;
    double prev_ahead_px_720_ = 0.0;
    double observed_heading_ = -3.14159265358979323846 * 0.5;

    int chopped_row_side_mask_ = 0;
    int chopped_row_mask_step_ = -1;
    static constexpr int kRouteEndCatchupMax = 4;
    static constexpr int kPostChopLateralRecoveryMaxSteps = 3;
    int end_catchup_count_ = 0;
    int missing_line_recovery_side_ = 0;
    int missing_line_recovery_budget_ = 0;
    BehindRevealPick behind_reveal_{};
    BehindRevealContext last_behind_ctx_{};
    std::vector<ChopTileCandidate> last_fresh_tiles_;
    std::optional<ChopTileCandidate> untrusted_ready_;
    bool tile_ahead_ = false;
    bool has_opposite_pair_ = false;
    bool pending_harvest_blind_canopy_ = false;
    bool pending_harvest_has_continuation_ = false;
    LineObservation pending_harvest_route_{};
    std::string last_fatal_reason_;

    // 纯只读兜底配置快照（严禁把 RAII TLS 作用域作为类成员，避免与对象生命周期/移动析构耦合）。
    std::shared_ptr<const WoodcuttingTuningProfile> fallback_profile_;
    perception::FramePerception frame_perception_{};
    WoodcutLineSceneCache scene_cache_{4};
    ChopTileTrustTracker tile_tracker_{};
    ChopMemoryTracker chop_memory_{};
};

} // namespace petit::nav
