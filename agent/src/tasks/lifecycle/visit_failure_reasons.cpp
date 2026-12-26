#include "visit_failure_reasons.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <initializer_list>

#include "petit/common/text/ascii_str.hpp"
#include "../task_internal.hpp"

namespace petit {
namespace {

bool contains_substr(std::string_view haystack, std::string_view needle) noexcept {
    return !needle.empty() && haystack.find(needle) != std::string_view::npos;
}

// 去除常见中文全角标点（UTF-8 编码，3 字节）。
bool is_cjk_punct_at(std::string_view s, std::size_t pos) noexcept {
    if (pos + 3 > s.size()) return false;
    static constexpr std::array<std::string_view, 16> kPunct = {
        "，", "。", "！", "？", "：", "；", "、", "（",
        "）", "【", "】", "“", "”", "‘", "’", "　",
    };
    const std::string_view slice = s.substr(pos, 3);
    for (const auto p : kPunct) {
        if (slice == p) return true;
    }
    return false;
}

VisitFailureMatch make_match(VisitFailureReason reason, std::string_view matched_text) {
    VisitFailureMatch m{};
    m.reason = reason;
    m.code = visit_failure_reason_code(reason);
    m.label = visit_failure_reason_label(reason);
    m.matched_text = std::string(matched_text);
    return m;
}

} // namespace

const char* visit_failure_reason_code(VisitFailureReason reason) noexcept {
    switch (reason) {
        case VisitFailureReason::ClientVersionMismatch:
            return "client_version_mismatch";
        case VisitFailureReason::PlanetUnderConstruction:
            return "planet_under_construction";
        case VisitFailureReason::PermissionClosed:
            return "permission_closed";
        case VisitFailureReason::HostNoResponse:
            return "host_no_response";
        case VisitFailureReason::HostOffline:
            return "host_offline";
        case VisitFailureReason::StarCodeNotFound:
            return "star_code_not_found";
        case VisitFailureReason::None:
        default:
            return "";
    }
}

const char* visit_failure_reason_label(VisitFailureReason reason) noexcept {
    switch (reason) {
        case VisitFailureReason::ClientVersionMismatch:
            return "联机玩家客户端版本不一致";
        case VisitFailureReason::PlanetUnderConstruction:
            return "对方星球正在建设中";
        case VisitFailureReason::PermissionClosed:
            return "对方未开放拜访权限";
        case VisitFailureReason::HostNoResponse:
            return "对方未回应或已拒绝拜访";
        case VisitFailureReason::HostOffline:
            return "目标星球主人不在线";
        case VisitFailureReason::StarCodeNotFound:
            return "星空码不存在或不可拜访";
        case VisitFailureReason::None:
        default:
            return "";
    }
}

std::string normalize_visit_failure_text(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    std::size_t i = 0;
    while (i < raw.size()) {
        const unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c < 0x80) {
            if (common::is_ascii_space(c) || std::ispunct(c)) {
                ++i;
                continue;
            }
            out.push_back((c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : static_cast<char>(c));
            ++i;
            continue;
        }
        if (is_cjk_punct_at(raw, i)) {
            i += 3;
            continue;
        }
        out.push_back(raw[i]);
        ++i;
    }
    return out;
}

VisitFailureMatch classify_visit_failure_text(std::string_view raw_text) {
    const std::string norm = normalize_visit_failure_text(raw_text);
    if (norm.empty()) {
        return {};
    }

    // 1. 客户端版本不一致（上游 #735 核心词条，兼容 OCR 断句与标点差异）
    const bool version_mismatch =
        common::contains_any(norm,
                             {"联机玩家客户端版本不一致",
                              "客户端版本不一致",
                              "玩家客户端版本不一致",
                              "版本不一致无法进行多人游戏"}) ||
        (contains_substr(norm, "版本不一致") &&
         common::contains_any(norm, {"联机", "多人游戏", "客户端", "无法进行"}));
    if (version_mismatch) {
        return make_match(VisitFailureReason::ClientVersionMismatch, raw_text);
    }

    // 2. 星球建设中 / 维护中
    if (common::contains_any(norm, {"星球建设中", "正在建设中", "建设中无法", "装修中", "暂不可拜访"})) {
        return make_match(VisitFailureReason::PlanetUnderConstruction, raw_text);
    }

    // 3. 访问权限关闭
    if (common::contains_any(norm,
                             {"权限已关闭", "访问权限关闭", "未开放拜访", "不允许拜访",
                              "关闭了拜访", "禁止拜访", "未开启拜访"})) {
        return make_match(VisitFailureReason::PermissionClosed, raw_text);
    }

    // 4. 主人未回应或拒绝
    if (common::contains_any(norm, {"主人未回应", "对方未回应", "未回应", "拒绝了你的拜访", "已拒绝", "无人应答"})) {
        return make_match(VisitFailureReason::HostNoResponse, raw_text);
    }

    // 5. 主人不在线（实机常见于离线且未开放离线拜访的好友：「目标星球主人不在线，暂时无法请求拜访」）
    if (common::contains_any(norm,
                             {"目标星球主人不在线",
                              "星球主人不在线",
                              "主人不在线",
                              "对方不在线",
                              "房主不在线",
                              "房主已离线",
                              "暂时无法请求拜访",
                              "不在线暂时无法"})) {
        return make_match(VisitFailureReason::HostOffline, raw_text);
    }

    // 6. 星空码无效或不存在
    if (common::contains_any(norm,
                             {"星空码不存在", "无效的星空码", "未找到该星球",
                              "星球不存在", "找不到该星空码", "星空码错误"})) {
        return make_match(VisitFailureReason::StarCodeNotFound, raw_text);
    }

    return {};
}

VisitFailureMatch classify_visit_failure_hits(const std::vector<OcrHit>& hits) {
    if (hits.empty()) {
        return {};
    }
    for (const auto& h : hits) {
        if (auto m = classify_visit_failure_text(h.text); m.matched()) {
            return m;
        }
    }
    // 兼容 OCR 将完整提示拆成多行/多框（例如「联机玩家客户端版本不一致，」+「无法进行多人游戏」）。
    std::string joined;
    for (const auto& h : hits) {
        if (!h.text.empty()) {
            joined.append(h.text);
        }
    }
    return classify_visit_failure_text(joined);
}

VisitFailureMatch detect_visit_failure_toast(TaskContext& ctx, const ImageView& frame_bgr) {
    if (!ctx.ocr || !ctx.mapper || frame_bgr.empty()) {
        return {};
    }
    const Rect toast_roi = ctx.mapper->roi("center_toast");
    if (auto m = classify_visit_failure_hits(detail::ocr_roi(ctx, frame_bgr, toast_roi));
        m.matched()) {
        return m;
    }
    const Rect dialog_roi = ctx.mapper->roi("center_dialog");
    return classify_visit_failure_hits(detail::ocr_roi(ctx, frame_bgr, dialog_roi));
}

bool wait_visit_failure_toast_dismissed(TaskContext& ctx, double max_wait_s, double poll_s) {
    if (!ctx.frames || !ctx.clock) {
        return true;
    }
    const double start_s = ctx.clock->now_s();
    const double step_s = std::clamp(poll_s, 0.1, 1.0);
    const double limit_s = std::max(step_s, max_wait_s);
    while (!ctx.should_stop() && (ctx.clock->now_s() - start_s) < limit_s) {
        ctx.clock->sleep_s(step_s);
        if (ctx.should_stop()) {
            return false;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok() || cap.value.empty()) {
            continue;
        }
        if (!detect_visit_failure_toast(ctx, cap.value.view()).matched()) {
            return true;
        }
    }
    return false;
}

} // namespace petit
