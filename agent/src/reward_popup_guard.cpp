#include "reward_popup_guard.hpp"

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

#include "petit/food_vision.hpp"
#include "petit/shop_craft.hpp"

namespace petit {

namespace {

bool is_ascii_space(unsigned char c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
}

std::string strip_whitespace(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (unsigned char c : sv) {
        if (!is_ascii_space(c)) {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

bool contains_reward_unsafe_keyword(const std::vector<std::string>& texts) {
    if (contains_any_keyword(texts, blocking_overlay_forbid_keywords())) {
        return true;
    }
    static const std::vector<std::string_view> kExtraPayKeywords = {"支付"};
    return contains_any_keyword(texts, kExtraPayKeywords);
}

bool is_monthly_or_card_reward_texts(const std::vector<std::string>& texts) {
    static const std::vector<std::string_view> kMonthlyKeywords = {
        "种星月卡每日福利", "季卡每日赠礼",
        "点击任意处领取奖励", "点击任意位置领取奖励", "点击空白处领取奖励",
        "点击任意处领取", "点击空白处领取", "点击屏幕领取",
    };
    return contains_any_keyword(texts, kMonthlyKeywords);
}

std::vector<OcrHit> run_ocr_safe(TaskContext& ctx, const ImageView& frame, const Rect& roi) {
    if (!ctx.ocr || frame.empty() || roi.empty()) {
        return {};
    }
    const Rect clamped = roi.clamped(frame.width(), frame.height());
    if (clamped.empty()) {
        return {};
    }
    return ctx.ocr->recognize(frame, clamped);
}

void append_texts(const std::vector<OcrHit>& hits, std::vector<std::string>& out) {
    for (const auto& h : hits) {
        if (!h.text.empty()) {
            out.push_back(h.text);
        }
    }
}

RewardPopupGuardResult run_guard_loop(TaskContext& ctx,
                                      int max_taps,
                                      bool allow_back_fallback,
                                      bool assume_clicked,
                                      Image* out_last_frame) {
    RewardPopupGuardResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        return res;
    }

    const int tap_limit = std::clamp(max_taps, 1, 8);
    const Point blank_pt = reward_blank_point(*ctx.mapper);
    const Rect prompt_roi = ctx.mapper->roi("reward_prompt");
    const Rect title_roi = ctx.mapper->roi("reward_title");
    const Rect owned_roi = reward_item_owned_roi(*ctx.mapper);

    bool had_prior_click = assume_clicked;
    int consecutive_popup_frames = 0;
    // 总步数上限覆盖：领奖点击 + 最多 2 次「持有」恢复 + 1 次返回键兜底 + 1 次终态复核。
    const int max_rounds = tap_limit + kRewardItemDetailMaxRecoveries + 3;

    for (int round = 0; round < max_rounds; ++round) {
        if (ctx.should_stop()) {
            res.stop_reason = "任务已停止";
            return res;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            res.stop_reason = "领奖弹窗复核截屏失败";
            return res;
        }
        Image cur = std::move(cap.value);
        const ImageView fv = cur.view();
        const auto p_hits = run_ocr_safe(ctx, fv, prompt_roi);
        const auto t_hits = run_ocr_safe(ctx, fv, title_roi);
        const auto d_hits = ctx.mapper->has_roi("center_dialog")
                                ? run_ocr_safe(ctx, fv, ctx.mapper->roi("center_dialog"))
                                : std::vector<OcrHit>{};
        const auto owned_hits = had_prior_click ? run_ocr_safe(ctx, fv, owned_roi) : std::vector<OcrHit>{};

        std::vector<std::string> all_texts;
        all_texts.reserve(p_hits.size() + t_hits.size() + d_hits.size() + owned_hits.size());
        append_texts(p_hits, all_texts);
        append_texts(t_hits, all_texts);
        append_texts(d_hits, all_texts);
        append_texts(owned_hits, all_texts);

        const bool has_owned_detail = had_prior_click && has_reward_item_detail_overlay(owned_hits, owned_roi);
        const CookingDetector* cook = (ctx.vision != nullptr) ? &ctx.vision->cooking : nullptr;
        const bool has_reward_popup = ClaimVision::is_reward_popup_prompt(p_hits) ||
                                      ClaimVision::is_reward_popup_title(t_hits) ||
                                      is_monthly_or_card_reward_texts(all_texts) ||
                                      ShopVision::is_reward_overlay(fv, *ctx.mapper, cook, nullptr);
        if (out_last_frame != nullptr) {
            *out_last_frame = std::move(cur);
        }

        // 若画面既无领奖/月卡弹窗特征也无误触物品详情「持有」，说明弹窗已消失或本就不存在；
        // 直接返回 cleared=true，避免把底层活动中心/足迹页面的常规「前往/购买」按钮误判为风险弹窗。
        if (!has_owned_detail && !has_reward_popup) {
            res.cleared = true;
            return res;
        }

        if (contains_reward_unsafe_keyword(all_texts)) {
            res.blocked_unsafe = true;
            res.cleared = false;
            res.stop_reason = "领奖弹窗命中付费/风险关键词，已停止自动点击";
            ctx.emit_log("[warn] " + res.stop_reason);
            return res;
        }

        // 仅在领奖流程点击之后检查限定 ROI「持有」，避免背包/商店界面误触。
        if (has_owned_detail) {
            res.had_popup = true;
            consecutive_popup_frames = 0;
            if (res.detail_recoveries >= kRewardItemDetailMaxRecoveries) {
                res.limit_exceeded = true;
                res.cleared = false;
                res.stop_reason = "领奖误触物品详情「持有」自愈超限（" +
                                  std::to_string(res.detail_recoveries) + "/" +
                                  std::to_string(kRewardItemDetailMaxRecoveries) + " 次）";
                ctx.emit_log("[warn] " + res.stop_reason + "，请检查界面状态");
                return res;
            }
            ++res.detail_recoveries;
            ctx.emit_log("领奖后检测到物品详情「持有」，点击左侧空白 (" +
                         std::to_string(blank_pt.x) + "," + std::to_string(blank_pt.y) +
                         ") 关闭（第 " + std::to_string(res.detail_recoveries) + "/" +
                         std::to_string(kRewardItemDetailMaxRecoveries) + " 次）");
            (void)ctx.touch->click(blank_pt.x, blank_pt.y);
            ctx.clock->sleep_s(0.45);
            continue;
        }

        res.had_popup = true;
        ++consecutive_popup_frames;

        // 兜底顺序：先点左侧空白；点击后弹窗仍未消失时优先尝试返回键一次，再继续左侧空白直至上限。
        if (consecutive_popup_frames >= 2 && allow_back_fallback && res.back_fallbacks == 0) {
            if (ctx.touch->click_key(kAndroidKeycodeBack)) {
                ++res.back_fallbacks;
                had_prior_click = true;
                ctx.emit_log("左侧空白点击后领奖弹窗仍未消失，已触发返回键兜底（第 1 次）");
                ctx.clock->sleep_s(0.45);
                continue;
            }
        }

        if (res.dismissed_clicks >= tap_limit) {
            res.limit_exceeded = true;
            res.cleared = false;
            res.stop_reason = "领奖弹窗经左侧空白(" + std::to_string(res.dismissed_clicks) +
                              "次)与返回键(" + std::to_string(res.back_fallbacks) + "次)兜底后仍未消失";
            ctx.emit_log("[warn] " + res.stop_reason);
            return res;
        }

        (void)ctx.touch->click(blank_pt.x, blank_pt.y);
        ++res.dismissed_clicks;
        had_prior_click = true;
        ctx.clock->sleep_s(0.45);
    }

    res.limit_exceeded = true;
    res.cleared = false;
    res.stop_reason = "领奖弹窗关闭轮次超限";
    ctx.emit_log("[warn] " + res.stop_reason);
    return res;
}

} // namespace

Point reward_blank_point(const CoordMapper& mapper) {
    if (mapper.has_point("reward_blank")) {
        return mapper.point("reward_blank");
    }
    return mapper.map_point({Anchor::BottomLeft, 160.0, -180.0});
}

Rect reward_item_owned_roi(const CoordMapper& mapper) {
    if (mapper.has_roi("reward_item_owned")) {
        return mapper.roi("reward_item_owned");
    }
    return mapper.map_roi({Anchor::Center, 100.0, -150.0, 220.0, 150.0});
}

bool is_item_owned_detail_hit(const OcrHit& hit, const Rect& owned_roi) {
    if (hit.score < kRewardItemOwnedMinScore || owned_roi.empty()) {
        return false;
    }
    if (!hit.box.empty()) {
        const Point c = hit.box.center();
        if (c.x < owned_roi.x || c.x >= owned_roi.right() ||
            c.y < owned_roi.y || c.y >= owned_roi.bottom()) {
            return false;
        }
    }
    const std::string compact = strip_whitespace(hit.text);
    constexpr std::string_view kOwnedPrefix = "持有";
    if (compact.size() < kOwnedPrefix.size() ||
        compact.compare(0, kOwnedPrefix.size(), kOwnedPrefix) != 0) {
        return false;
    }
    std::size_t pos = kOwnedPrefix.size();
    if (pos < compact.size()) {
        if (compact[pos] == ':') {
            pos += 1;
        } else if (pos + 3 <= compact.size() && compact.compare(pos, 3, "：") == 0) {
            pos += 3;
        }
    }
    while (pos < compact.size()) {
        const unsigned char c = static_cast<unsigned char>(compact[pos]);
        if ((c >= '0' && c <= '9') || c == ',') {
            pos += 1;
        } else if (pos + 3 <= compact.size() && compact.compare(pos, 3, "，") == 0) {
            pos += 3;
        } else {
            return false;
        }
    }
    return true;
}

bool has_reward_item_detail_overlay(const std::vector<OcrHit>& hits, const Rect& owned_roi) {
    for (const auto& h : hits) {
        if (is_item_owned_detail_hit(h, owned_roi)) {
            return true;
        }
    }
    return false;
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
