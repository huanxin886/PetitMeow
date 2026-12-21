#include "eat_service_internal.hpp"

#include <cmath>
#include <optional>
#include <string>
#include <vector>

#include "petit/common/runtime/timing.hpp"
#include "petit/food_vision.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"

namespace petit::services {

namespace detail {

bool try_confirm_miracle_modal(ServiceContext& ctx, perception::FramePerception& fp) {
    if (!ctx.ocr.valid() || ctx.mapper == nullptr || ctx.touch == nullptr || !fp.has_frame()) return false;
    const ImageView fv = fp.frame();
    const Rect mroi =
        ctx.mapper->map_roi(RoiSpec{Anchor::Center, -380.0, -160.0, 760.0, 380.0}).clamped(fv.width(), fv.height());
    std::vector<std::string> texts;
    std::optional<Point> confirm_pt;
    auto collect = [&](const Rect& r) {
        const auto res = fp.get_ocr_roi(ctx.ocr, r);
        if (!res.ok()) return;
        for (const auto& h : res.value) {
            texts.push_back(h.text);
            if (!confirm_pt.has_value() && is_miracle_confirm_button_text(h.text) && !h.box.empty()) {
                confirm_pt = h.box.center();
            }
        }
    };
    collect(ctx.mapper->roi("overeat_choice"));
    collect(mroi);
    if (!is_miracle_food_confirm_texts(texts)) return false;
    const Point target = confirm_pt.value_or(ctx.mapper->map_point(PointSpec{Anchor::Center, 128.0, 96.0}));
    if (!ctx.touch->click(target.x, target.y) && ctx.clock.valid()) {
        ctx.touch->release_all();
        (void)common::sleep_interruptible(&ctx.clock, 0.10, [&ctx]() { return ctx.should_stop(); });
        if (!ctx.should_stop()) (void)ctx.touch->click(target.x, target.y);
    }
    ctx.emit_log("检测到奇迹料理确认弹窗，已自动确认食用");
    if (ctx.clock.valid()) (void)common::sleep_interruptible(&ctx.clock, 0.45, [&ctx]() { return ctx.should_stop(); });
    return true;
}

} // namespace detail

bool AutoEatService::dismiss_overeat_confirm(ServiceContext& ctx, perception::FramePerception& fp) const {
    if (!ctx.ocr.valid() || ctx.mapper == nullptr || ctx.touch == nullptr || !fp.has_frame()) return false;
    const perception::UiLexicon& lex = ctx.active_lexicon();
    std::vector<std::string> texts;
    std::optional<Point> cancel_pt;
    auto scan = [&](const Rect& roi) {
        const auto res = fp.get_ocr_roi(ctx.ocr, roi);
        if (!res.ok()) return;
        for (const auto& h : res.value) {
            if (h.text.empty()) continue;
            texts.push_back(h.text);
            if (!cancel_pt.has_value() && lex.is_overeat_cancel(h.text) && !h.box.empty()) {
                cancel_pt = h.box.center();
            }
        }
    };
    scan(ctx.mapper->roi("overeat_choice"));
    bool confirmed = lex.is_overeat_continue(texts);
    if (!confirmed) {
        scan(ctx.mapper->bottom_anchored_roi("bubble_interior", 0));
        confirmed = lex.is_overeat_confirm(texts);
    }
    if (!confirmed) {
        const double sx = static_cast<double>(fp.frame().width()) / 1280.0;
        const double sy = static_cast<double>(fp.frame().height()) / 720.0;
        scan({static_cast<int>(std::lround(220.0 * sx)), static_cast<int>(std::lround(140.0 * sy)),
              static_cast<int>(std::lround(840.0 * sx)), static_cast<int>(std::lround(440.0 * sy))});
        confirmed = lex.is_overeat_confirm(texts);
    }
    if (!confirmed) return false;

    const Point target = cancel_pt.value_or(ctx.mapper->point("overeat_cancel"));
    bool clicked = ctx.touch->click(target.x, target.y);
    if (!clicked && ctx.clock.valid()) {
        ctx.touch->release_all();
        (void)common::sleep_interruptible(&ctx.clock, 0.10, [&ctx]() { return ctx.should_stop(); });
        if (!ctx.should_stop()) clicked = ctx.touch->click(target.x, target.y);
    }
    if (!clicked) ctx.emit_warn("点击过饱确认弹窗取消按钮失败");
    if (ctx.clock.valid()) {
        (void)common::sleep_interruptible(&ctx.clock, config_.overeat_cooldown_s,
                                          [&ctx]() { return ctx.should_stop(); });
    }
    return true;
}

} // namespace petit::services
