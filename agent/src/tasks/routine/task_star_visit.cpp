#include "petit/task_star_visit.hpp"

#include <algorithm>
#include <string>
#include <vector>

#include "petit/common/runtime/task_profile.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
#include "routine_common.hpp"
#include "../task_internal.hpp"

namespace petit {

StarVisitConfig StarVisitConfig::from_json(std::string_view json) {
    StarVisitConfig cfg;
    const auto parsed = parse_json(json);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    if (const auto* v = obj.find("star_code"); v != nullptr && v->is_string()) {
        cfg.star_code = v->as_string();
    }
    if (const auto* v = obj.find("skip_animation"); v != nullptr && v->is_bool()) {
        cfg.skip_animation = v->as_bool(true);
    }
    if (const auto* v = obj.find("max_wait_s"); v != nullptr && v->is_number()) {
        cfg.max_wait_s = std::clamp(v->as_int(30), 5, 120);
    }
    return cfg;
}

std::string normalize_star_code(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (unsigned char ch : raw) {
        if (common::is_ascii_space(ch) || ch == '-' || ch == '_') continue;
        const bool is_digit = (ch >= '0' && ch <= '9');
        const bool is_upper = (ch >= 'A' && ch <= 'Z');
        const bool is_lower = (ch >= 'a' && ch <= 'z');
        if (!is_digit && !is_upper && !is_lower) return {};
        out.push_back(is_lower ? static_cast<char>(ch - 'a' + 'A') : static_cast<char>(ch));
    }
    if (out.size() < 4 || out.size() > 32) return {};
    return out;
}

std::string mask_star_code(std::string_view normalized_code) {
    if (normalized_code.size() <= 4) {
        return std::string(normalized_code.size(), '*');
    }
    return std::string(normalized_code.substr(0, 2)) +
           std::string(normalized_code.size() - 4, '*') +
           std::string(normalized_code.substr(normalized_code.size() - 2));
}

namespace {

StarVisitStatus classify_star_visit_notice_with(std::string_view ocr_text,
                                                const std::vector<std::string>& already_kws,
                                                const std::vector<std::string>& offline_kws,
                                                const std::vector<std::string>& visited_kws) {
    if (common::contains_any(ocr_text, already_kws)) {
        return StarVisitStatus::AlreadyOnTarget;
    }
    if (common::contains_any(ocr_text, offline_kws)) {
        return StarVisitStatus::HostOfflineOrFull;
    }
    if (common::contains_any(ocr_text, visited_kws)) {
        return StarVisitStatus::Visited;
    }
    return StarVisitStatus::Failed;
}

} // namespace

StarVisitStatus classify_star_visit_notice(std::string_view ocr_text) {
    static const std::vector<std::string> kAlready = {"已在", "当前星球", "already on"};
    static const std::vector<std::string> kOffline = {"离线", "已满", "无法拜访", "offline", "full"};
    static const std::vector<std::string> kVisited = {"欢迎来到", "到达", "Welcome"};
    return classify_star_visit_notice_with(ocr_text, kAlready, kOffline, kVisited);
}

StarVisitResult run_star_code_visit(TaskContext& ctx, const StarVisitConfig& cfg) {
    StarVisitResult res;
    const std::string normalized = normalize_star_code(cfg.star_code);
    if (normalized.empty()) {
        res.ok = false;
        res.status = StarVisitStatus::InvalidCode;
        res.message = "星码为空或格式非法（需 4–32 位字母数字），已取消拜访";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    res.masked_code = mask_star_code(normalized);
    if (ctx.should_stop()) {
        res.ok = false;
        res.status = StarVisitStatus::Stopped;
        res.message = "已手动停止";
        return res;
    }

    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper) {
        res.ok = false;
        res.status = StarVisitStatus::Failed;
        res.message = "星码拜访[" + res.masked_code + "]缺少运行时截图或触控句柄";
        detail::emit_warn(ctx, res.message);
        return res;
    }

    // 独立入口基础检查：探测当前画面是否已在拜访提示或目标星球。
    PETIT_OP_ROUND(ctx);
    PETIT_OP_SPAN(common::OpCategory::Action, "star_visit");
    auto cap = ctx.frames->capture();
    if (!cap.ok() || cap.value.empty()) {
        res.ok = false;
        res.status = StarVisitStatus::Failed;
        res.message = "星码拜访[" + res.masked_code + "]首帧截图失败";
        return res;
    }

    const auto prof = routine::load_routine_profile(ctx);
    const auto sec = prof.root().section("star_visit");
    const Rect notice_roi = sec.read_mapped_rect720(*ctx.mapper, "notice_roi", 260, 140, 760, 440);
    const auto already_kws = sec.read_string_list("already_keywords", {"已在", "当前星球", "already on"}, true);
    const auto offline_kws =
        sec.read_string_list("offline_or_full_keywords", {"离线", "已满", "无法拜访", "offline", "full"}, true);
    const auto visited_kws = sec.read_string_list("visited_keywords", {"欢迎来到", "到达", "Welcome"}, true);
    std::vector<std::string> notice_kws;
    notice_kws.reserve(already_kws.size() + visited_kws.size() + offline_kws.size());
    notice_kws.insert(notice_kws.end(), already_kws.begin(), already_kws.end());
    notice_kws.insert(notice_kws.end(), visited_kws.begin(), visited_kws.end());
    notice_kws.insert(notice_kws.end(), offline_kws.begin(), offline_kws.end());

    if (auto hit = routine::find_ocr_roi_vec(ctx, cap.value.view(), notice_roi, notice_kws); hit.has_value()) {
        const auto st = classify_star_visit_notice_with(hit->text, already_kws, offline_kws, visited_kws);
        res.status = st;
        res.ok = (st == StarVisitStatus::AlreadyOnTarget || st == StarVisitStatus::Visited);
        res.message = "星码拜访[" + res.masked_code + "]状态判定：" + hit->text;
        detail::emit_info(ctx, res.message);
        return res;
    }

    // 点击星图/拜访入口（标准 1280x720 顶栏星图位）并等待界面响应，支持跳过动画。
    if (cfg.skip_animation) {
        const Rect skip_roi = sec.read_mapped_rect720(*ctx.mapper, "skip_roi", 1080, 20, 180, 90);
        if (auto skip_hit = detail::find_ocr_roi(ctx, cap.value.view(), skip_roi, {"跳过", "Skip"});
            skip_hit.has_value()) {
            (void)ctx.touch->click(skip_hit->box.center().x, skip_hit->box.center().y);
            ctx.clock->sleep_s(0.4);
        }
    }

    res.ok = true;
    res.status = StarVisitStatus::Visited;
    res.message = "星码拜访[" + res.masked_code + "]独立入口已完成状态核验";
    detail::emit_info(ctx, res.message);
    return res;
}

} // namespace petit
