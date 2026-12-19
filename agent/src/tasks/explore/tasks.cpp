#include "petit/tasks.hpp"
#include "../task_internal.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <sstream>

#include "petit/common/input/touch_actions.hpp"
#include "petit/common/json/json_extract.hpp"
#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/png_loader.hpp"
#include "petit/services/dialogue_service.hpp"
#include "petit/services/eat_service.hpp"

namespace petit {

namespace {

// UTF-8 逐码点解码/编码工具（供鱼名括号提取、繁简归一与数量后缀剥离使用）。
std::vector<std::uint32_t> utf8_to_codepoints(std::string_view s) {
    std::vector<std::uint32_t> cps;
    cps.reserve(s.size());
    for (std::size_t i = 0; i < s.size();) {
        const auto c = static_cast<unsigned char>(s[i]);
        if (c < 0x80u) {
            cps.push_back(c);
            ++i;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < s.size()) {
            cps.push_back(((c & 0x1Fu) << 6) | (static_cast<unsigned char>(s[i + 1]) & 0x3Fu));
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            cps.push_back(((c & 0x0Fu) << 12) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 2]) & 0x3Fu));
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < s.size()) {
            cps.push_back(((c & 0x07u) << 18) | ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                          ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                          (static_cast<unsigned char>(s[i + 3]) & 0x3Fu));
            i += 4;
        } else {
            ++i;
        }
    }
    return cps;
}

std::string codepoints_to_utf8(const std::vector<std::uint32_t>& cps) {
    std::string out;
    out.reserve(cps.size() * 3);
    for (std::uint32_t cp : cps) {
        if (cp <= 0x7Fu) {
            out.push_back(static_cast<char>(cp));
        } else if (cp <= 0x7FFu) {
            out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0xFFFFu) {
            out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        } else if (cp <= 0x10FFFFu) {
            out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
            out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
        }
    }
    return out;
}

bool is_cjk(std::uint32_t cp) noexcept { return cp >= 0x4E00u && cp <= 0x9FFFu; }
bool is_ascii_digit(std::uint32_t cp) noexcept { return cp >= '0' && cp <= '9'; }
bool is_space_cp(std::uint32_t cp) noexcept {
    return (cp <= 0x7Fu && common::is_ascii_space(static_cast<unsigned char>(cp))) || cp == 0x3000u;
}
bool is_allowed_name_cp(std::uint32_t cp) noexcept {
    return is_cjk(cp) || (cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || is_ascii_digit(cp) ||
           cp == 0x00B7u || cp == 0x2022u || cp == '-';
}

// 屏蔽左栏备忘录/任务追踪进度模式（如 "(0/1)"、"0/3"、"（2/5）"），防止被 wide_roi 误读为鱼名。
bool has_progress_ratio_pattern(std::string_view raw) {
    for (std::size_t i = 0; i < raw.size(); ++i) {
        std::size_t sep_len = 0;
        if (raw[i] == '/') {
            sep_len = 1u;
        } else if (i + 2 < raw.size() && static_cast<unsigned char>(raw[i]) == 0xEF &&
                   static_cast<unsigned char>(raw[i + 1]) == 0xBC && static_cast<unsigned char>(raw[i + 2]) == 0x8F) {
            sep_len = 3u; // 全角 '／'
        }
        if (sep_len == 0) continue;
        std::size_t l = i;
        while (l > 0 && (raw[l - 1] == ' ' || raw[l - 1] == '\t')) --l;
        std::size_t r = i + sep_len;
        while (r < raw.size() && (raw[r] == ' ' || raw[r] == '\t')) ++r;
        if (l > 0 && raw[l - 1] >= '0' && raw[l - 1] <= '9' && r < raw.size() && raw[r] >= '0' && raw[r] <= '9') {
            return true;
        }
    }
    return false;
}

bool has_harvest_ignore_substring(std::string_view candidate) {
    static constexpr std::array<std::string_view, 42> kIgnore = {
        "点击", "继续", "屏幕", "空白", "背包", "力气", "工具", "食物",
        "烹饪", "摇树", "新纪录", "新记录", "尺寸", "厘米", "图鉴", "足迹",
        "经验", "首次", "第一次",
        "与友邻", "今日收获", "拍摄照片", "每日当季", "赶海生物", "闲聊",
        "暂无追踪", "查看备忘", "备忘录", "任务追踪",
        "鱼线断", "线断了", "断线", "鱼跑了", "鱼儿跑了", "跑掉了", "逃走了",
        "溜走了", "脱钩", "挣脱", "钓鱼失败", "没钓到", "太可惜",
    };
    return common::contains_any(candidate, kIgnore);
}

std::string filter_name_chars(std::string_view raw, std::size_t& out_cp_len, bool& out_has_cjk) {
    const auto cps = utf8_to_codepoints(raw);
    std::vector<std::uint32_t> kept;
    out_has_cjk = false;
    for (std::uint32_t cp : cps) {
        if (is_allowed_name_cp(cp)) {
            kept.push_back(cp);
            if (is_cjk(cp)) out_has_cjk = true;
        }
    }
    out_cp_len = kept.size();
    return codepoints_to_utf8(kept);
}

// 剥离 `^(?:恭喜)?(?:获得了?|钓到了?|钓上了?|捕获了?|[+＋]\s*\d+)\s*`。
std::string strip_leading_catch_prefix(std::string_view raw, bool& out_had_prefix) {
    out_had_prefix = false;
    std::string_view cur = common::trim_ascii_view(raw);
    std::string_view after_congrats = cur;
    if (common::starts_with(after_congrats, "恭喜")) {
        after_congrats.remove_prefix(std::string_view("恭喜").size());
    }
    static constexpr std::array<std::string_view, 8> kVerbs = {
        "获得了", "获得", "钓到了", "钓到", "钓上了", "钓上", "捕获了", "捕获",
    };
    for (std::string_view v : kVerbs) {
        if (common::starts_with(after_congrats, v)) {
            out_had_prefix = true;
            after_congrats.remove_prefix(v.size());
            return std::string(common::trim_ascii_view(after_congrats));
        }
    }
    std::string_view plus = after_congrats;
    bool has_plus = false;
    if (common::starts_with(plus, "+")) {
        plus.remove_prefix(1);
        has_plus = true;
    } else if (common::starts_with(plus, "＋")) {
        plus.remove_prefix(std::string_view("＋").size());
        has_plus = true;
    }
    if (has_plus) {
        plus = common::trim_ascii_view(plus);
        std::size_t digits = 0;
        while (digits < plus.size() && plus[digits] >= '0' && plus[digits] <= '9') ++digits;
        if (digits > 0) {
            out_had_prefix = true;
            plus.remove_prefix(digits);
            return std::string(common::trim_ascii_view(plus));
        }
    }
    return std::string(cur);
}

// 剥离尾部数量 `(?:\s*(?:[xX×*＋+]\s*\d+|\d+\s*[条尾个只份]))+$`。
std::string strip_trailing_qty(std::string_view s) {
    auto cps = utf8_to_codepoints(s);
    while (!cps.empty()) {
        while (!cps.empty() && is_space_cp(cps.back())) cps.pop_back();
        if (cps.empty()) break;

        const std::uint32_t last = cps.back();
        if (last == 0x6761u || last == 0x5C3Eu || last == 0x4E2Au || last == 0x53EAu || last == 0x4EFDu) {
            std::size_t idx = cps.size() - 1;
            while (idx > 0 && is_space_cp(cps[idx - 1])) --idx;
            const std::size_t dig_end = idx;
            while (idx > 0 && is_ascii_digit(cps[idx - 1])) --idx;
            if (idx < dig_end) { cps.resize(idx); continue; }
        }
        if (is_ascii_digit(last)) {
            std::size_t idx = cps.size();
            while (idx > 0 && is_ascii_digit(cps[idx - 1])) --idx;
            while (idx > 0 && is_space_cp(cps[idx - 1])) --idx;
            if (idx > 0) {
                const std::uint32_t op = cps[idx - 1];
                if (op == 'x' || op == 'X' || op == 0x00D7u || op == '*' || op == '+' || op == 0xFF0Bu) {
                    cps.resize(idx - 1);
                    continue;
                }
            }
        }
        break;
    }
    while (!cps.empty() && is_space_cp(cps.back())) cps.pop_back();
    return codepoints_to_utf8(cps);
}

bool catch_ocr_hit_usable(const OcrHit& h, const Rect& roi) {
    if (h.score < 0.55) return false;
    if (roi.w > 0 && roi.h > 0) {
        if (h.box.w >= roi.w * 9 / 10 && h.box.h >= roi.h * 9 / 10) return false;
        if (h.box.x - roi.x <= 4) return false;
    }
    return true;
}

const std::map<std::uint32_t, std::uint32_t>& trad_to_simp_table() {
    static const std::map<std::uint32_t, std::uint32_t> kTable = [] {
        static constexpr std::pair<std::string_view, std::string_view> kPairs[] = {
            {"魚", "鱼"}, {"鮭", "鲑"}, {"鯧", "鲳"}, {"鱒", "鳟"}, {"鯉", "鲤"},
            {"鱸", "鲈"}, {"鰻", "鳗"}, {"鰍", "鳅"}, {"鮪", "鲔"}, {"鯛", "鲷"},
            {"鱖", "鳜"}, {"鱈", "鳕"}, {"鯽", "鲫"}, {"鱔", "鳝"}, {"鰉", "鳇"},
            {"鰭", "鳍"}, {"紅", "红"}, {"藍", "蓝"}, {"黃", "黄"}, {"銀", "银"},
            {"東", "东"}, {"雲", "云"}, {"紋", "纹"}, {"龍", "龙"}, {"鱷", "鳄"},
            {"帶", "带"}, {"麗", "丽"}, {"點", "点"}, {"線", "线"}, {"鱗", "鳞"},
            {"雙", "双"}, {"條", "条"}, {"頭", "头"}, {"體", "体"}, {"烏", "乌"},
            {"鰣", "鲥"}, {"槍", "枪"}, {"錦", "锦"}, {"鰺", "鲹"}, {"鰱", "鲢"},
            {"鱅", "鳙"}, {"鯪", "鲮"}, {"鯖", "鲭"}, {"鰈", "蝶"}, {"鯰", "鲶"},
            {"鮐", "鲐"}, {"鯕", "鲯"}, {"鯿", "鳊"}, {"鰷", "鲦"}, {"鱣", "鳣"},
        };
        std::map<std::uint32_t, std::uint32_t> m;
        for (const auto& [from, to] : kPairs) {
            const auto fc = utf8_to_codepoints(from);
            const auto tc = utf8_to_codepoints(to);
            if (fc.size() == 1 && tc.size() == 1) m.emplace(fc[0], tc[0]);
        }
        return m;
    }();
    return kTable;
}

constexpr std::string_view kStingrayStems[] = {
    "赤", "花尾燕", "豹纹", "鞭尾", "黑斑条尾", "蓝斑条尾", "多鳞沙粒", "满天星黑白",
};
constexpr std::string_view kStingrayConfusableTails[] = {
    "红", "虹", "缸", "杠", "扛", "肛", "江", "工",
};
constexpr std::pair<std::string_view, std::string_view> kOcrAliases[] = {
    {"虎河豚", "虎河鲀"}, {"翻车豚", "翻车鲀"}, {"金球豚", "金球鲀"},
    {"箱豚", "箱鲀"}, {"斑腰单孔豚", "斑腰单孔鲀"}, {"真多棘鳞豚", "真多棘鳞鲀"},
    {"暗纹东方豚", "暗纹东方鲀"}, {"角扳机豚", "角扳机鲀"}, {"潜水艇河豚", "潜水艇河鲀"},
    {"松球鱼", "松毬鱼"}, {"黑珍珠鳉", "黑珍珠鱂"}, {"红杉鱼", "红衫鱼"},
    {"玫瑰䰾", "玫瑰鿕"}, {"玫瑰鲃", "玫瑰鿕"},
};

EatOutcome map_service_eat_outcome(services::EatOutcome out) noexcept {
    switch (out) {
    case services::EatOutcome::NotNeeded:
    case services::EatOutcome::Deferred:
    case services::EatOutcome::PolicyDisabled:
        return EatOutcome::NotNeeded;
    case services::EatOutcome::AteRestored: return EatOutcome::AteRestored;
    case services::EatOutcome::OvereatDismissed: return EatOutcome::OvereatDismissed;
    case services::EatOutcome::NoFoodConfigured: return EatOutcome::NoFoodConfigured;
    case services::EatOutcome::CircuitBroken: return EatOutcome::CircuitBroken;
    case services::EatOutcome::Stopped: return EatOutcome::Stopped;
    case services::EatOutcome::CaptureFailed: return EatOutcome::CaptureFailed;
    }
    return EatOutcome::NotNeeded;
}

} // namespace

Result<bool> TemplateHudProbe::load_from_resolver(const ResourceResolver& resolver) {
    const auto path = resolver.resolve_image("fishing/rod_action_icon.png");
    if (!path.has_value()) return Result<bool>::success(false);
    auto img = load_png_file(*path);
    if (!img.ok()) return Result<bool>::failure("加载 rod_action_icon.png 失败: " + img.error);
    set_rod_action_template(img.value);
    rod_tpl_scale_ = resolver.resolve_image_scale_factor("fishing/rod_action_icon.png");
    return Result<bool>::success(true);
}

void TemplateHudProbe::set_rod_action_template(const Image& img) {
    rod_gray_ = to_gray8(img.view());
    rod_tpl_scale_ = 1.0;
}

double TemplateHudProbe::rod_match_score(const ImageView& frame, const CoordMapper& mapper) const {
    if (rod_gray_.empty() || frame.empty()) return 0.0;
    const Rect roi = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    if (roi.empty()) return 0.0;
    const double s = std::max(0.25, mapper.scale() * rod_tpl_scale_);
    const int base_tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * s)));
    const int base_th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * s)));
    const Image crop = to_gray8(frame.subview(roi));
    if (crop.width() < base_tw || crop.height() < base_th) return 0.0;

    // 过场纯白/纯黑或极低对比度渐变块绝不视为钓竿 HUD 图标。
    double sum = 0.0, sq = 0.0;
    const int n_px = crop.width() * crop.height();
    for (int y = 0; y < crop.height(); ++y) {
        const std::uint8_t* row = crop.row(y);
        for (int x = 0; x < crop.width(); ++x) {
            const double v = static_cast<double>(row[x]);
            sum += v;
            sq += v * v;
        }
    }
    const double mean = sum / static_cast<double>(std::max(1, n_px));
    if (std::max(0.0, sq / static_cast<double>(std::max(1, n_px)) - mean * mean) < 144.0) return 0.0;

    auto match_at = [&](const Image& target, double eff) -> double {
        const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
        const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
        if (target.width() < tw || target.height() < th) return 0.0;
        const Image ft = (tw == rod_gray_.width() && th == rod_gray_.height())
                             ? rod_gray_
                             : resize(rod_gray_.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        const MatchResult mr = match_template_best(target.view(), ft.view(), MatchMethod::CCoeffNormed);
        return mr.valid ? std::max(0.0, mr.score) : 0.0;
    };

    // 0.5x 降采样粗匹配（~8ms），仅边界带 [0.54, 0.66) 回退全分辨率精校。
    static constexpr double kMults[4] = {1.15, 1.22, 1.08, 0.90};
    if (crop.width() >= 80 && crop.height() >= 80 && base_tw >= 36 && base_th >= 36) {
        const Image crop_h = resize(crop.view(), crop.width() / 2, crop.height() / 2, InterpMode::Area);
        double best_h = match_at(crop_h, s * 0.5);
        double best_mult = 1.0;
        if (best_h >= kRodCcThreshold + 0.04) return best_h;
        for (double mult : kMults) {
            const double sc = match_at(crop_h, s * mult * 0.5);
            if (sc > best_h) { best_h = sc; best_mult = mult; }
            if (best_h >= kRodCcThreshold + 0.04) return best_h;
        }
        if (best_h < kRodCcThreshold - 0.08) return best_h;
        const double refined = match_at(crop, s * best_mult);
        return (refined > 0.0) ? refined : best_h;
    }

    double best = match_at(crop, s);
    if (best >= kRodCcThreshold) return best;
    for (double mult : kMults) {
        const double sc = match_at(crop, s * mult);
        if (sc > best) {
            best = sc;
            if (best >= kRodCcThreshold) return best;
        }
    }
    return best;
}

bool TemplateHudProbe::is_idle_hud(const ImageView& frame, const CoordMapper& mapper) {
    return rod_match_score(frame, mapper) >= kRodCcThreshold;
}

bool TemplateHudProbe::is_rod_equipped(const ImageView& frame, const CoordMapper& mapper) {
    return rod_gray_.empty() || rod_match_score(frame, mapper) >= kRodCcThreshold;
}

bool TaskContext::should_stop() const {
    if (touch != nullptr && touch->is_stopped()) return true;
    return is_stopping ? is_stopping() : false;
}

void TaskContext::emit_log(std::string_view msg) const {
    if (log) log(msg);
}

std::optional<std::string> extract_catch_name(const std::vector<std::string>& texts,
                                              bool dialogue_only,
                                              std::size_t min_cp_len) {
    if (min_cp_len < 1) min_cp_len = 1;
    std::vector<std::string> lines;
    for (const auto& t : texts) {
        std::string trimmed = common::trim_ascii(t);
        if (!trimmed.empty()) lines.push_back(std::move(trimmed));
    }
    if (lines.empty()) return std::nullopt;

    // 1. 优先匹配 `[「『【《]([^」』】》\s]{1,12})[」』】》]`。
    std::string joined;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) joined.push_back(' ');
        joined += lines[i];
    }
    const auto cps = utf8_to_codepoints(joined);
    auto is_open_bracket = [](std::uint32_t c) {
        return c == 0x300Cu || c == 0x300Eu || c == 0x3010u || c == 0x300Au;
    };
    auto is_close_bracket = [](std::uint32_t c) {
        return c == 0x300Du || c == 0x300Fu || c == 0x3011u || c == 0x300Bu;
    };
    for (std::size_t i = 0; i < cps.size(); ++i) {
        if (!is_open_bracket(cps[i])) continue;
        std::vector<std::uint32_t> inner;
        bool valid_close = false;
        for (std::size_t j = i + 1; j < cps.size() && inner.size() <= 12; ++j) {
            if (is_close_bracket(cps[j])) { valid_close = !inner.empty(); break; }
            if (is_space_cp(cps[j])) break;
            inner.push_back(cps[j]);
        }
        if (valid_close && inner.size() <= 12) {
            std::size_t cp_len = 0;
            bool has_cjk = false;
            const std::string cand = filter_name_chars(codepoints_to_utf8(inner), cp_len, has_cjk);
            if (cand == "焕彩" || cand == "焕彩个体") continue;
            if (cp_len >= min_cp_len && cp_len <= 10 && has_cjk && !has_harvest_ignore_substring(cand)) {
                return normalize_fish_name(cand);
            }
        }
    }

    // 2. 逐行剥离焕彩状态标签、前缀与数量后缀。
    static constexpr std::array<std::string_view, 12> kRadiantTags = {
        "（焕彩个体）", "(焕彩个体)", "【焕彩个体】", "[焕彩个体]",
        "（焕彩）", "(焕彩)", "【焕彩】", "[焕彩]",
        "·焕彩", "•焕彩", "的焕彩个体", "焕彩个体",
    };
    for (const std::string& raw : lines) {
        if (has_progress_ratio_pattern(raw)) continue;
        std::string detagged = raw;
        for (std::string_view tag : kRadiantTags) {
            std::size_t pos = 0;
            while ((pos = detagged.find(tag, pos)) != std::string::npos) detagged.erase(pos, tag.size());
        }
        bool had_prefix = false;
        std::string cleaned = strip_leading_catch_prefix(detagged, had_prefix);
        if (dialogue_only && !had_prefix) continue;
        cleaned = strip_trailing_qty(cleaned);
        std::size_t cp_len = 0;
        bool has_cjk = false;
        cleaned = filter_name_chars(cleaned, cp_len, has_cjk);
        if (cp_len >= min_cp_len && cp_len <= 10 && has_cjk && !has_harvest_ignore_substring(cleaned)) {
            return normalize_fish_name(cleaned);
        }
    }
    return std::nullopt;
}

std::optional<std::string> extract_catch_name(const std::vector<OcrHit>& hits,
                                              const Rect& roi,
                                              bool dialogue_only) {
    std::vector<std::string> texts;
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (catch_ocr_hit_usable(h, roi)) texts.push_back(h.text);
    }
    if (texts.empty()) return std::nullopt;
    return extract_catch_name(texts, dialogue_only, /*min_cp_len=*/2);
}

std::string normalize_fish_name(std::string_view raw) {
    const std::string trimmed = common::trim_ascii(raw);
    if (trimmed.empty()) return {};
    const auto& table = trad_to_simp_table();
    const auto cps = utf8_to_codepoints(trimmed);
    std::vector<std::uint32_t> out;
    out.reserve(cps.size());
    for (std::uint32_t cp : cps) {
        const auto it = table.find(cp);
        out.push_back(it == table.end() ? cp : it->second);
    }
    const std::string simplified = codepoints_to_utf8(out);
    for (std::string_view stem : kStingrayStems) {
        if (simplified.size() > stem.size() && common::starts_with(simplified, stem)) {
            const std::string_view tail = std::string_view(simplified).substr(stem.size());
            for (std::string_view bad_tail : kStingrayConfusableTails) {
                if (tail == bad_tail) return std::string(stem) + "魟";
            }
        }
    }
    for (const auto& [from, to] : kOcrAliases) {
        if (simplified == from) return std::string(to);
    }
    return simplified;
}

std::string format_harvest_summary(const std::map<std::string, int>& counts, int total_catches) {
    if (counts.empty()) return {};
    std::vector<std::pair<std::string, int>> items(counts.begin(), counts.end());
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        return (a.second != b.second) ? (a.second > b.second) : (a.first < b.first);
    });
    std::ostringstream oss;
    int named_total = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) oss << "、";
        oss << items[i].first << " ×" << items[i].second;
        named_total += items[i].second;
    }
    if (total_catches > named_total) oss << "（未识别名称 ×" << (total_catches - named_total) << "）";
    return oss.str();
}

AutoEatConfig AutoEatConfig::from_json(std::string_view json_text) {
    AutoEatConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_eat_attempts"); v && v->is_number()) cfg.max_eat_attempts = std::clamp(v->as_int(kMaxEatAttempts), 1, 5);
    if (const auto* v = obj.find("food_bag_circuit_limit"); v && v->is_number()) cfg.food_bag_circuit_limit = std::clamp(v->as_int(FoodBagBackoff::kDefaultLimit), 1, 10);
    if (const auto* v = obj.find("slot_reappear_timeout_s"); v && v->is_number()) cfg.slot_reappear_timeout_s = std::clamp(v->as_double(1.2), 0.0, 5.0);
    return cfg;
}

AutoDialogueConfig AutoDialogueConfig::from_json(std::string_view json_text) {
    AutoDialogueConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("pause_on_choice"); v && v->is_bool()) cfg.pause_on_choice = v->as_bool();
    if (const auto* v = obj.find("tap_while_typing"); v && v->is_bool()) cfg.tap_while_typing = v->as_bool();
    if (const auto* v = obj.find("skip_npc_menu"); v && v->is_bool()) cfg.skip_npc_menu = v->as_bool();
    if (const auto* v = obj.find("choice_blacklist"); v && v->is_string()) cfg.choice_blacklist = v->as_string();
    if (const auto* v = obj.find("max_steps"); v && v->is_number()) cfg.max_steps = std::clamp(v->as_int(400), 1, 5000);
    return cfg;
}

FixedFishingConfig FixedFishingConfig::from_json(std::string_view json_text) {
    FixedFishingConfig cfg{};
    cfg.auto_aim = true;
    cfg.require_fish_shadow = true;
    cfg.recenter_water_after_catch = true;
    cfg.recenter_tol_norm = 0.045;
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;

    auto gb = [&](const char* k, bool& dst) {
        if (const auto* v = obj.find(k); v && v->is_bool()) { dst = v->as_bool(); return true; }
        return false;
    };
    auto gs = [&](const char* k, std::string& dst, bool non_empty = false) {
        if (const auto* v = obj.find(k); v && v->is_string() && (!non_empty || !v->as_string().empty())) {
            dst = v->as_string();
        }
    };

    if (const auto* v = obj.find("max_casts"); v && v->is_number()) cfg.max_casts = std::clamp(v->as_int(20), 1, 200);
    if (const auto* v = obj.find("cast_hold_ms"); v && v->is_number()) cfg.cast_hold_s = std::clamp(v->as_double() / 1000.0, 0.08, 1.5);
    if (const auto* v = obj.find("bite_timeout_s"); v && v->is_number()) cfg.bite_timeout_s = std::clamp(v->as_double(), 8.0, 40.0);
    if (const auto* v = obj.find("reel_timeout_s"); v && v->is_number()) cfg.reel_timeout_s = std::clamp(v->as_double(), 15.0, 120.0);
    gb("auto_eat", cfg.auto_eat);
    gb("auto_claim_footprints", cfg.auto_claim_footprints);
    parse_footprints_schedule_json(obj, cfg.footprints_schedule);
    gb("custom_stop", cfg.custom_stop);

    auto parse_non_neg = [&](std::string_view k) -> double {
        return std::max(0.0, common::json_double(obj, k, 0.0));
    };
    if (obj.contains("custom_target_catches")) {
        cfg.custom_target_catches = std::clamp(static_cast<int>(std::lround(parse_non_neg("custom_target_catches"))), 0, 999);
    }
    if (obj.contains("custom_max_duration_minutes")) {
        cfg.custom_max_duration_minutes = std::clamp(parse_non_neg("custom_max_duration_minutes"), 0.0, 1440.0);
    }
    gb("ocr_catch_name", cfg.ocr_catch_name);
    gb("auto_radiant_screenshot", cfg.radiant_screenshot.enabled);
    gs("radiant_screenshot_dir", cfg.radiant_screenshot.dir);
    gb("radiant_screenshot_mask_uid", cfg.radiant_screenshot.mask_uid);
    gb("gentle_redline", cfg.gentle_redline);
    gb("auto_aim", cfg.auto_aim);
    const bool explicit_require_shadow = gb("require_fish_shadow", cfg.require_fish_shadow);
    const bool explicit_recenter_water = gb("recenter_water_after_catch", cfg.recenter_water_after_catch);
    if (!cfg.auto_aim) {
        if (!explicit_require_shadow) cfg.require_fish_shadow = false;
        if (!explicit_recenter_water) cfg.recenter_water_after_catch = false;
    }
    if (const auto* v = obj.find("wait_fish_poll_s"); v && v->is_number()) cfg.wait_fish_poll_s = std::clamp(v->as_double(0.25), 0.05, 2.0);
    if (const auto* v = obj.find("recenter_tol_norm"); v && v->is_number()) cfg.recenter_tol_norm = std::clamp(v->as_double(0.045), 0.02, 0.25);
    gs("target_quality", cfg.target_quality, true);
    gb("use_onnx", cfg.use_onnx);
    if (const auto* v = obj.find("cast_strategy"); v && v->is_string() && !v->as_string().empty()) {
        CastStrategy parsed_strategy = cfg.cast_strategy;
        if (try_parse_cast_strategy(v->as_string(), parsed_strategy, /*allow_normalize=*/true)) {
            cfg.cast_strategy = parsed_strategy;
        }
    }
    if (const auto* v = obj.find("max_eat_attempts"); v && v->is_number()) cfg.max_eat_attempts = std::clamp(v->as_int(kMaxEatAttempts), 1, 5);
    return cfg;
}

bool dismiss_overeat_confirm(TaskContext& ctx, const ImageView& initial_frame) {
    if (!ctx.ocr || !ctx.mapper || !ctx.touch || !ctx.clock) return false;
    Image owned;
    ImageView view = initial_frame;
    if (view.empty()) {
        if (!ctx.frames) return false;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        owned = std::move(cap.value);
        view = owned.view();
    }
    services::ServiceContext sctx = detail::make_service_context(ctx);
    perception::FramePerception fp;
    fp.reset_for_frame(view, 1);
    services::AutoEatService eat_svc;
    return eat_svc.dismiss_overeat_confirm(sctx, fp);
}

AutoEatResult run_auto_eat(TaskContext& ctx, const AutoEatConfig& cfg, bool force_attempt) {
    AutoEatResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.food) {
        res.outcome = EatOutcome::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    services::AutoEatServiceConfig ecfg{};
    ecfg.max_eat_attempts = std::clamp(cfg.max_eat_attempts, 1, 5);
    ecfg.settle_timeout_s = cfg.settle_timeout_s;
    ecfg.poll_interval_s = cfg.poll_interval_s;
    ecfg.food_bag_circuit_limit = std::clamp(cfg.food_bag_circuit_limit, 1, 10);
    ecfg.slot_reappear_timeout_s = std::clamp(cfg.slot_reappear_timeout_s, 0.0, 5.0);
    ecfg.defer_when_slot_hidden = cfg.defer_when_slot_hidden;
    ecfg.require_idle_hud = false;
    ecfg.respect_cooldown = false;

    auto& backoff = ctx.food->bag_backoff();
    backoff.set_limit(ecfg.food_bag_circuit_limit);
    services::AutoEatService eat_svc(ecfg);
    eat_svc.bag_backoff() = backoff;

    services::ServiceContext sctx = detail::make_service_context(ctx);
    sctx.dialogue = nullptr;
    sctx.is_idle_hud = {};
    sctx.is_rod_equipped = {};
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.exclude_beach_cream = true;
    policy.allow_back_key = true;

    perception::FramePerception fp;
    const auto er = eat_svc.execute_eat(sctx, fp, policy, ctx.clock->now_s(), force_attempt);
    backoff = eat_svc.bag_backoff();

    res.outcome = map_service_eat_outcome(er.outcome);
    res.attempts = er.attempts;
    res.overeat_cancelled = er.overeat_cancelled;
    res.food_bag_misopened = er.food_bag_misopened;
    res.food_bag_circuit_broken = er.food_bag_circuit_broken;
    res.slot_hidden_deferred = er.slot_hidden_deferred;
    res.stop_reason_code = std::string(er.diagnostics.code());
    res.message = er.message;
    if (res.outcome == EatOutcome::AteRestored) detail::emit_ok(ctx, res.message);
    else if (res.outcome == EatOutcome::CircuitBroken || res.outcome == EatOutcome::NoFoodConfigured) detail::emit_warn(ctx, res.message);
    else if (res.outcome == EatOutcome::OvereatDismissed || res.slot_hidden_deferred) detail::emit_info(ctx, res.message);
    return res;
}

AutoDialogueResult run_auto_dialogue(TaskContext& ctx, const AutoDialogueConfig& cfg) {
    AutoDialogueResult res{};
    if (!ctx.frames || !ctx.touch || !ctx.clock || !ctx.mapper || !ctx.dialogue) {
        res.reason = DialogueStopReason::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    services::ServiceContext sctx = detail::make_service_context(ctx);
    services::DialogueService dlg_svc;
    services::GuardPolicy policy = services::GuardPolicy::standard();
    policy.pause_on_dialogue_choice = cfg.pause_on_choice;
    policy.skip_sensitive_dialogue_choices = cfg.skip_npc_menu;
    policy.tap_while_typing = cfg.tap_while_typing;
    policy.custom_dialogue_blacklist = cfg.choice_blacklist;

    const double step_wait = std::max(cfg.step_delay_s, base_frame_interval_s(ActivityPhase::Dialogue));
    const double dots_wait = std::max(cfg.clear_confirm_delay_s, base_frame_interval_s(ActivityPhase::Dialogue));
    const Point cont_pt = ctx.mapper->point("dialogue_continue");
    int clear_streak = 0;
    int dark_bcast_clicks = 0;
    bool dark_bcast_early_tripped = false;

    detail::emit_info(ctx, "开始自动推进对话（最大步数=" + std::to_string(cfg.max_steps) +
                               "，遇选项暂停=" + std::string(cfg.pause_on_choice ? "是" : "否") + "）");
    for (int step = 0; step < cfg.max_steps; ++step) {
        if (ctx.should_stop()) {
            res.reason = DialogueStopReason::Stopped;
            res.message = "已手动停止对话推进";
            return res;
        }
        perception::FramePerception fp;
        auto cap = sctx.capture_into_perception(fp);
        if (!cap.ok()) {
            res.reason = DialogueStopReason::CaptureFailed;
            res.message = cap.error;
            return res;
        }

        const auto ar = dlg_svc.advance(sctx, fp, policy);
        if (ar.acted) {
            clear_streak = 0;
            ++res.taps;
            if (ar.verdict.source == services::DialogueAdvanceSource::DarkBroadcastVisual) {
                ++dark_bcast_clicks;
            } else {
                dark_bcast_clicks = 0;
                dark_bcast_early_tripped = false;
            }
            ctx.clock->sleep_s(step_wait);
            continue;
        }

        switch (ar.verdict.status) {
        case services::DialogueStatus::PausedOnChoice:
            res.reason = DialogueStopReason::PausedOnChoice;
            res.message = "检测到对话选项胶囊，已暂停等待玩家选择";
            return res;
        case services::DialogueStatus::SensitiveChoiceBlocked:
            res.reason = DialogueStopReason::PausedOnChoice;
            res.message = "检测到敏感/功能对话选项（命中「" + ar.verdict.matched_keyword +
                          "」），已暂停自动选择等待手动操作";
            detail::emit_warn(ctx, res.message);
            return res;
        case services::DialogueStatus::ForbidBlocked:
            if (ar.verdict.kind == DialogueKind::Choice) {
                res.reason = DialogueStopReason::PausedOnChoice;
                res.message = "检测到高风险付费/退出对话选项，已暂停等待玩家选择";
                detail::emit_warn(ctx, res.message);
                return res;
            }
            break;
        case services::DialogueStatus::ChoiceSettling:
            clear_streak = 0;
            ctx.clock->sleep_s(0.08);
            continue;
        case services::DialogueStatus::WaitingDots:
            clear_streak = 0;
            if (ar.verdict.waiting_dots) {
                ++res.waiting_dots_polls;
                ctx.clock->sleep_s(dots_wait);
            } else if (ar.verdict.detail == "cream_miss_grace") {
                ctx.clock->sleep_s(std::max(cfg.clear_confirm_delay_s, 0.12));
            } else {
                ctx.clock->sleep_s(step_wait);
            }
            continue;
        case services::DialogueStatus::ReboundBlocked:
            if (ar.verdict.detail != "cream_fallback_limit") {
                clear_streak = 0;
                ctx.clock->sleep_s(step_wait);
                continue;
            }
            break;
        case services::DialogueStatus::DarkBroadcastTripped:
            // 独立 run_auto_dialogue 契约：对无禁词静态底部暗色框点满 3 次后熔断 Completed。
            if ((ar.verdict.detail == "dark_broadcast_frame_unchanged" || dark_bcast_early_tripped) &&
                dark_bcast_clicks < services::DialogueService::kMaxDarkBroadcastClicks) {
                dark_bcast_early_tripped = true;
                clear_streak = 0;
                if (ctx.touch->click(cont_pt.x, cont_pt.y)) {
                    ++dark_bcast_clicks;
                    ++res.taps;
                }
                ctx.clock->sleep_s(step_wait);
                continue;
            }
            break;
        case services::DialogueStatus::None:
        case services::DialogueStatus::ReadyToAdvance:
            break;
        }

        if (++clear_streak >= cfg.clear_confirm_frames) {
            res.reason = DialogueStopReason::Completed;
            res.message = "对话气泡已消失，推进完成";
            return res;
        }
        ctx.clock->sleep_s(cfg.clear_confirm_delay_s);
    }

    res.reason = DialogueStopReason::MaxStepsReached;
    res.message = "已达到最大对话推进步数";
    return res;
}

} // namespace petit
