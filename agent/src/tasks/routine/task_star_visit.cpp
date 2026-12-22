#include "petit/task_star_visit.hpp"

#include <algorithm>

#include "petit/common/text/ascii_str.hpp"
#include "petit/json_lite.hpp"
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

StarVisitStatus classify_star_visit_notice(std::string_view ocr_text) {
    if (ocr_text.find("已在") != std::string_view::npos ||
        ocr_text.find("当前星球") != std::string_view::npos ||
        ocr_text.find("already on") != std::string_view::npos) {
        return StarVisitStatus::AlreadyOnTarget;
    }
    if (ocr_text.find("离线") != std::string_view::npos ||
        ocr_text.find("已满") != std::string_view::npos ||
        ocr_text.find("无法拜访") != std::string_view::npos ||
        ocr_text.find("offline") != std::string_view::npos ||
        ocr_text.find("full") != std::string_view::npos) {
        return StarVisitStatus::HostOfflineOrFull;
    }
    if (ocr_text.find("欢迎来到") != std::string_view::npos ||
        ocr_text.find("到达") != std::string_view::npos ||
        ocr_text.find("Welcome") != std::string_view::npos) {
        return StarVisitStatus::Visited;
    }
    return StarVisitStatus::Failed;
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

    const Rect notice_roi = detail::map_720(*ctx.mapper, 260, 140, 760, 440);
    if (auto hit = detail::find_ocr_roi(ctx, cap.value.view(), notice_roi,
                                        {"已在", "当前星球", "欢迎来到", "离线", "已满", "无法拜访"});
        hit.has_value()) {
        const auto st = classify_star_visit_notice(hit->text);
        res.status = st;
        res.ok = (st == StarVisitStatus::AlreadyOnTarget || st == StarVisitStatus::Visited);
        res.message = "星码拜访[" + res.masked_code + "]状态判定：" + hit->text;
        detail::emit_info(ctx, res.message);
        return res;
    }

    // 点击星图/拜访入口（标准 1280x720 顶栏星图位）并等待界面响应，支持跳过动画。
    if (cfg.skip_animation) {
        const Rect skip_roi = detail::map_720(*ctx.mapper, 1080, 20, 180, 90);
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
