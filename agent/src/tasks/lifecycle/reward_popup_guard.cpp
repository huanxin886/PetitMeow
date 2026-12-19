#include "reward_popup_guard.hpp"

#include <algorithm>
#include <string>
#include <utility>

#include "petit/perception/frame_perception.hpp"
#include "petit/services/overlay_guard.hpp"
#include "petit/shop_craft.hpp"
#include "../task_internal.hpp"

namespace petit {

namespace {

RewardPopupGuardResult run_guard_loop(TaskContext& ctx,
                                      int max_taps,
                                      bool allow_back_fallback,
                                      bool assume_clicked,
                                      Image* out_last_frame) {
    RewardPopupGuardResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        return res;
    }

    services::ServiceContext sctx = detail::make_service_context(ctx);
    sctx.capture_frame = [&ctx, out_last_frame]() -> Result<Image> {
        auto cap = ctx.frames->capture();
        if (cap.ok() && !cap.value.empty() && out_last_frame != nullptr) {
            *out_last_frame = Image::from_view(cap.value.view());
        }
        return cap;
    };
    sctx.is_reward_visual_overlay = [&ctx](const ImageView& fv, const CoordMapper& mapper) {
        const CookingDetector* cook = (ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr;
        return ShopVision::is_reward_overlay(fv, mapper, cook, nullptr);
    };

    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.allow_back_key = allow_back_fallback;
    policy.release_joystick_before_act = false;

    services::OverlayGuard guard{};
    perception::FramePerception fp;
    const services::OverlayHandleResult h =
        guard.dismiss_reward_popup_loop(sctx, fp, policy, max_taps, assume_clicked);

    res.cleared = h.cleared;
    res.had_popup = h.handled;
    res.blocked_unsafe = h.blocked_unsafe;
    res.detail_recoveries = h.detail_recoveries;
    res.dismissed_clicks = std::max(0, h.clicks - h.detail_recoveries);
    res.back_fallbacks = h.back_fallbacks;
    res.limit_exceeded = (h.error_code == ErrorCode::GuardOverlayTimeout);
    if (!h.cleared && !h.message.empty()) {
        res.stop_reason = h.message;
    }
    return res;
}

} // namespace

Point reward_blank_point(const CoordMapper& mapper) {
    return services::reward_safe_blank_point(mapper);
}

Rect reward_item_owned_roi(const CoordMapper& mapper) {
    return services::reward_owned_detail_roi(mapper);
}

bool is_item_owned_detail_hit(const OcrHit& hit, const Rect& owned_roi) {
    return services::is_reward_owned_detail_hit(hit, owned_roi);
}

bool has_reward_item_detail_overlay(const std::vector<OcrHit>& hits, const Rect& owned_roi) {
    return services::has_reward_owned_detail_hits(hits, owned_roi);
}

RewardPopupGuardResult guard_dismiss_reward_popup(TaskContext& ctx,
                                                  int max_taps,
                                                  bool allow_back_fallback,
                                                  Image* out_last_frame) {
    return run_guard_loop(ctx, max_taps, allow_back_fallback, /*assume_clicked=*/false, out_last_frame);
}

RewardPopupGuardResult guard_post_reward_click(TaskContext& ctx,
                                               int max_taps,
                                               bool allow_back_fallback,
                                               Image* out_last_frame) {
    return run_guard_loop(ctx, max_taps, allow_back_fallback, /*assume_clicked=*/true, out_last_frame);
}

} // namespace petit
