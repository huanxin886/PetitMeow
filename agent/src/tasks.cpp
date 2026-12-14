#include "petit/tasks.hpp"
#include "task_internal.hpp"

#include <algorithm>
#include <cmath>
#include <sstream>

#include "petit/json_lite.hpp"
#include "petit/png_loader.hpp"

namespace petit {

namespace {
// UTF-8 逐码点解码工具（避免 std::regex 对中文多字节字符集行为不一致）。
std::vector<std::uint32_t> utf8_to_codepoints(std::string_view s) {
    std::vector<std::uint32_t> cps;
    std::size_t i = 0;
    while (i < s.size()) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < 0x80u) {
            cps.push_back(c);
            ++i;
        } else if ((c & 0xE0u) == 0xC0u && i + 1 < s.size()) {
            const std::uint32_t cp = ((c & 0x1Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 1]) & 0x3Fu);
            cps.push_back(cp);
            i += 2;
        } else if ((c & 0xF0u) == 0xE0u && i + 2 < s.size()) {
            const std::uint32_t cp = ((c & 0x0Fu) << 12) |
                                     ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 2]) & 0x3Fu);
            cps.push_back(cp);
            i += 3;
        } else if ((c & 0xF8u) == 0xF0u && i + 3 < s.size()) {
            const std::uint32_t cp = ((c & 0x07u) << 18) |
                                     ((static_cast<unsigned char>(s[i + 1]) & 0x3Fu) << 12) |
                                     ((static_cast<unsigned char>(s[i + 2]) & 0x3Fu) << 6) |
                                     (static_cast<unsigned char>(s[i + 3]) & 0x3Fu);
            cps.push_back(cp);
            i += 4;
        } else {
            ++i;
        }
    }
    return cps;
}

std::string codepoints_to_utf8(const std::vector<std::uint32_t>& cps) {
    std::string out;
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

bool is_cjk(std::uint32_t cp) {
    return cp >= 0x4E00u && cp <= 0x9FFFu;
}

bool is_allowed_name_cp(std::uint32_t cp) {
    if (is_cjk(cp)) return true;
    if ((cp >= 'A' && cp <= 'Z') || (cp >= 'a' && cp <= 'z') || (cp >= '0' && cp <= '9')) return true;
    return cp == 0x00B7u /* · */ || cp == 0x2022u /* • */ || cp == '-';
}

bool is_space_cp(std::uint32_t cp) {
    return cp == ' ' || cp == '\t' || cp == '\r' || cp == '\n' || cp == 0x3000u;
}

bool is_ascii_digit(std::uint32_t cp) {
    return cp >= '0' && cp <= '9';
}

bool starts_with_str(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.substr(0, prefix.size()) == prefix;
}

std::string trim_ascii_ws(std::string_view s) {
    std::size_t a = 0;
    std::size_t b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return std::string(s.substr(a, b - a));
}

bool has_harvest_ignore_substring(const std::string& candidate) {
    static const std::vector<std::string_view> kIgnore = {
        "点击", "继续", "屏幕", "空白", "背包", "力气", "工具", "食物",
        "烹饪", "摇树", "新纪录", "新记录", "尺寸", "厘米", "图鉴", "足迹",
        "经验", "首次", "第一次",
    };
    for (std::string_view bad : kIgnore) {
        if (candidate.find(bad) != std::string::npos) {
            return true;
        }
    }
    return false;
}

std::string filter_name_chars(std::string_view raw, std::size_t& out_cp_len, bool& out_has_cjk) {
    const auto cps = utf8_to_codepoints(raw);
    std::vector<std::uint32_t> kept;
    out_has_cjk = false;
    for (std::uint32_t cp : cps) {
        if (is_allowed_name_cp(cp)) {
            kept.push_back(cp);
            if (is_cjk(cp)) {
                out_has_cjk = true;
            }
        }
    }
    out_cp_len = kept.size();
    return codepoints_to_utf8(kept);
}

// 剥离 `^(?:恭喜)?(?:获得了?|钓到了?|钓上了?|捕获了?|[+＋]\s*\d+)\s*`。
std::string strip_leading_catch_prefix(std::string_view raw, bool& out_had_prefix) {
    out_had_prefix = false;
    std::string_view cur = raw;
    while (!cur.empty() && (cur.front() == ' ' || cur.front() == '\t')) cur.remove_prefix(1);
    std::string_view after_congrats = cur;
    if (starts_with_str(after_congrats, "恭喜")) {
        after_congrats.remove_prefix(std::string_view("恭喜").size());
    }
    static constexpr std::string_view kVerbs[] = {
        "获得了", "获得", "钓到了", "钓到", "钓上了", "钓上", "捕获了", "捕获",
    };
    for (std::string_view v : kVerbs) {
        if (starts_with_str(after_congrats, v)) {
            out_had_prefix = true;
            after_congrats.remove_prefix(v.size());
            while (!after_congrats.empty() && (after_congrats.front() == ' ' || after_congrats.front() == '\t')) {
                after_congrats.remove_prefix(1);
            }
            return std::string(after_congrats);
        }
    }
    // 检查 `[+＋]\s*\d+`
    std::string_view plus = after_congrats;
    bool has_plus = false;
    if (starts_with_str(plus, "+")) {
        plus.remove_prefix(1);
        has_plus = true;
    } else if (starts_with_str(plus, "＋")) {
        plus.remove_prefix(std::string_view("＋").size());
        has_plus = true;
    }
    if (has_plus) {
        while (!plus.empty() && (plus.front() == ' ' || plus.front() == '\t')) plus.remove_prefix(1);
        std::size_t digits = 0;
        while (digits < plus.size() && plus[digits] >= '0' && plus[digits] <= '9') ++digits;
        if (digits > 0) {
            out_had_prefix = true;
            plus.remove_prefix(digits);
            while (!plus.empty() && (plus.front() == ' ' || plus.front() == '\t')) plus.remove_prefix(1);
            return std::string(plus);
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

        // 分支 1：`\d+\s*[条尾个只份]`
        const std::uint32_t last = cps.back();
        if (last == 0x6761u /* 条 */ || last == 0x5C3Eu /* 尾 */ ||
            last == 0x4E2Au /* 个 */ || last == 0x53EAu /* 只 */ || last == 0x4EFDu /* 份 */) {
            std::size_t idx = cps.size() - 1;
            while (idx > 0 && is_space_cp(cps[idx - 1])) --idx;
            const std::size_t dig_end = idx;
            while (idx > 0 && is_ascii_digit(cps[idx - 1])) --idx;
            if (idx < dig_end) {
                cps.resize(idx);
                continue;
            }
        }

        // 分支 2：`[xX×*＋+]\s*\d+`
        if (is_ascii_digit(last)) {
            std::size_t idx = cps.size();
            while (idx > 0 && is_ascii_digit(cps[idx - 1])) --idx;
            while (idx > 0 && is_space_cp(cps[idx - 1])) --idx;
            if (idx > 0) {
                const std::uint32_t op = cps[idx - 1];
                if (op == 'x' || op == 'X' || op == 0x00D7u /* × */ ||
                    op == '*' || op == '+' || op == 0xFF0Bu /* ＋ */) {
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

} // namespace

Result<bool> TemplateHudProbe::load_from_resolver(const ResourceResolver& resolver) {
    // 移动端严禁加载 PC tool_tab.png，使用无键帽白色钓竿轮廓 rod_action_icon.png。
    const auto path = resolver.resolve_image("fishing/rod_action_icon.png");
    if (!path.has_value()) {
        return Result<bool>::success(false);
    }
    auto img = load_png_file(*path);
    if (!img.ok()) {
        return Result<bool>::failure("加载 rod_action_icon.png 失败: " + img.error);
    }
    set_rod_action_template(img.value);
    rod_tpl_scale_ = resolver.resolve_image_scale_factor("fishing/rod_action_icon.png");
    return Result<bool>::success(true);
}

void TemplateHudProbe::set_rod_action_template(const Image& img) {
    rod_gray_ = to_gray8(img.view());
    rod_tpl_scale_ = 1.0;
}

double TemplateHudProbe::rod_match_score(const ImageView& frame, const CoordMapper& mapper) const {
    if (rod_gray_.empty() || frame.empty()) {
        return 0.0;
    }
    const Rect roi = mapper.roi("rod_action").clamped(frame.width(), frame.height());
    if (roi.empty()) {
        return 0.0;
    }
    const double s = std::max(0.25, mapper.scale() * rod_tpl_scale_);
    Image tpl = rod_gray_;
    if (std::abs(s - 1.0) >= 1e-3) {
        const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * s)));
        const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * s)));
        tpl = resize(rod_gray_.view(), tw, th, s < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
    }
    const Image crop = to_gray8(frame.subview(roi));
    if (crop.width() < tpl.width() || crop.height() < tpl.height()) {
        return 0.0;
    }
    // 过场纯白/纯黑或极低对比度渐变块绝不视为钓竿 HUD 图标。
    double sum = 0.0;
    double sq = 0.0;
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
    const double var = std::max(0.0, sq / static_cast<double>(std::max(1, n_px)) - mean * mean);
    if (var < 144.0) { // std < 12.0
        return 0.0;
    }
    const MatchResult res = match_template_best(crop.view(), tpl.view(), MatchMethod::CCoeffNormed);
    double best = res.valid ? std::max(0.0, res.score) : 0.0;
    if (best >= kRodCcThreshold) {
        return best;
    }
    // 兼容手机端 720p ~1.15x UI 图标缩放。
    static constexpr double kMults[4] = {1.15, 1.22, 1.08, 0.90};
    for (double mult : kMults) {
        const double eff = s * mult;
        const int tw = std::max(6, static_cast<int>(std::lround(rod_gray_.width() * eff)));
        const int th = std::max(6, static_cast<int>(std::lround(rod_gray_.height() * eff)));
        if (crop.width() < tw || crop.height() < th) continue;
        const Image ft = resize(rod_gray_.view(), tw, th, eff < 1.0 ? InterpMode::Area : InterpMode::Bilinear);
        const MatchResult mr = match_template_best(crop.view(), ft.view(), MatchMethod::CCoeffNormed);
        if (mr.valid && mr.score > best) {
            best = mr.score;
        }
    }
    return best;
}

bool TemplateHudProbe::is_idle_hud(const ImageView& frame, const CoordMapper& mapper) {
    return rod_match_score(frame, mapper) >= kRodCcThreshold;
}

bool TemplateHudProbe::is_rod_equipped(const ImageView& frame, const CoordMapper& mapper) {
    if (rod_gray_.empty()) {
        return true;
    }
    return rod_match_score(frame, mapper) >= kRodCcThreshold;
}

bool TaskContext::should_stop() const {
    if (touch != nullptr && touch->is_stopped()) {
        return true;
    }
    return is_stopping ? is_stopping() : false;
}

void TaskContext::emit_log(std::string_view msg) const {
    if (log) {
        log(msg);
    }
}

std::optional<std::string> extract_catch_name(const std::vector<std::string>& texts,
                                              bool dialogue_only,
                                              std::size_t min_cp_len) {
    if (min_cp_len < 1) min_cp_len = 1;
    std::vector<std::string> lines;
    for (const auto& t : texts) {
        std::string trimmed = trim_ascii_ws(t);
        if (!trimmed.empty()) {
            lines.push_back(std::move(trimmed));
        }
    }
    if (lines.empty()) {
        return std::nullopt;
    }

    // 1. 优先匹配 `[「『【《]([^」』】》\s]{1,12})[」』】》]`。
    std::string joined;
    for (std::size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) joined.push_back(' ');
        joined += lines[i];
    }
    const auto cps = utf8_to_codepoints(joined);
    auto is_open_bracket = [](std::uint32_t c) {
        return c == 0x300Cu /* 「 */ || c == 0x300Eu /* 『 */ ||
               c == 0x3010u /* 【 */ || c == 0x300Au /* 《 */;
    };
    auto is_close_bracket = [](std::uint32_t c) {
        return c == 0x300Du /* 」 */ || c == 0x300Fu /* 』 */ ||
               c == 0x3011u /* 】 */ || c == 0x300Bu /* 》 */;
    };

    for (std::size_t i = 0; i < cps.size(); ++i) {
        if (!is_open_bracket(cps[i])) {
            continue;
        }
        std::vector<std::uint32_t> inner;
        bool valid_close = false;
        for (std::size_t j = i + 1; j < cps.size() && inner.size() <= 12; ++j) {
            if (is_close_bracket(cps[j])) {
                valid_close = !inner.empty();
                break;
            }
            if (is_space_cp(cps[j])) {
                break;
            }
            inner.push_back(cps[j]);
        }
        if (valid_close && inner.size() <= 12) {
            std::size_t cp_len = 0;
            bool has_cjk = false;
            const std::string cand = filter_name_chars(codepoints_to_utf8(inner), cp_len, has_cjk);
            if (cp_len >= min_cp_len && cp_len <= 10 && has_cjk && !has_harvest_ignore_substring(cand)) {
                return normalize_fish_name(cand);
            }
        }
    }

    // 2. 逐行剥离前缀与数量后缀。
    for (const std::string& raw : lines) {
        bool had_prefix = false;
        std::string cleaned = strip_leading_catch_prefix(raw, had_prefix);
        if (dialogue_only && !had_prefix) {
            continue;
        }
        cleaned = strip_trailing_qty(cleaned);
        std::size_t cp_len = 0;
        bool has_cjk = false;
        cleaned = filter_name_chars(cleaned, cp_len, has_cjk);
        if (cp_len < min_cp_len || cp_len > 10 || !has_cjk) {
            continue;
        }
        if (has_harvest_ignore_substring(cleaned)) {
            continue;
        }
        return normalize_fish_name(cleaned);
    }
    return std::nullopt;
}

namespace {

// 收线弹窗里左侧 x≈36~37、宽≤21px 的碎片是图标边缘被 OCR 切下的单字；
// 真实鱼名起点 x≈54~65、宽 40~104px。整块 ROI 被读成单字则是弹窗已淡出。
// 历史日志实证："豪"(0.10) 与 "主刺盖鱼"(0.999) 同批出现，取错一个即报错名。
bool catch_ocr_hit_usable(const OcrHit& h, const Rect& roi) {
    if (h.score < 0.55) return false;
    if (roi.w > 0 && roi.h > 0) {
        if (h.box.w >= roi.w * 9 / 10 && h.box.h >= roi.h * 9 / 10) return false;
        if (h.box.x - roi.x <= 4) return false;
    }
    return true;
}

}  // namespace

std::optional<std::string> extract_catch_name(const std::vector<OcrHit>& hits,
                                              const Rect& roi,
                                              bool dialogue_only) {
    std::vector<std::string> texts;
    texts.reserve(hits.size());
    for (const auto& h : hits) {
        if (!catch_ocr_hit_usable(h, roi)) continue;
        texts.push_back(h.text);
    }
    if (texts.empty()) return std::nullopt;
    return extract_catch_name(texts, dialogue_only, /*min_cp_len=*/2);
}

// OCR 在繁体字上更容易认错，而鱼种名的字高度重合：不归一的话
// 「銀鯧」与「银鲳」会被当成两个鱼种计数，同一轮汇总里拆成两条。
// 表只收实测出现过的字，不做全量繁简转换，避免误改未知的新鱼种名。
namespace {

// 用字符串字面量配对而不是手写码点：CJK 码点手算极易错位，而配对写错
// 会把正常鱼名改成别的字，比不归一更糟。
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
            const auto fc = utf8_to_codepoints(std::string(from));
            const auto tc = utf8_to_codepoints(std::string(to));
            if (fc.size() == 1 && tc.size() == 1) m.emplace(fc[0], tc[0]);
        }
        return m;
    }();
    return kTable;
}

constexpr std::pair<std::string_view, std::string_view> kOcrAliases[] = {
    // 魟鱼类：OCR 把它读成形近的「红」
    {"赤红", "赤魟"}, {"花尾燕红", "花尾燕魟"}, {"豹纹红", "豹纹魟"},
    {"鞭尾红", "鞭尾魟"}, {"黑斑条尾红", "黑斑条尾魟"}, {"蓝斑条尾红", "蓝斑条尾魟"},
    {"多鳞沙粒红", "多鳞沙粒魟"},
    // 鲀鱼类：繁简混用把「鲀」读成「豚」
    {"虎河豚", "虎河鲀"}, {"翻车豚", "翻车鲀"}, {"金球豚", "金球鲀"},
    {"箱豚", "箱鲀"}, {"斑腰单孔豚", "斑腰单孔鲀"}, {"真多棘鳞豚", "真多棘鳞鲀"},
    {"暗纹东方豚", "暗纹东方鲀"}, {"角扳机豚", "角扳机鲀"},
    {"潜水艇河豚", "潜水艇河鲀"},
    // 其余实测出现的错字/异体
    {"松球鱼", "松毬鱼"}, {"黑珍珠鳉", "黑珍珠鱂"}, {"红杉鱼", "红衫鱼"},
    {"玫瑰䰾", "玫瑰鿕"}, {"玫瑰鲃", "玫瑰鿕"},
};

}  // namespace

std::string normalize_fish_name(std::string_view raw) {
    const std::string trimmed = trim_ascii_ws(std::string(raw));
    if (trimmed.empty()) return {};
    // 逐码点替换，不能按字节：一个 CJK 字三字节，换字节会错位。
    const auto& table = trad_to_simp_table();
    const auto cps = utf8_to_codepoints(trimmed);
    std::vector<std::uint32_t> out;
    out.reserve(cps.size());
    for (std::uint32_t cp : cps) {
        const auto it = table.find(cp);
        out.push_back(it == table.end() ? cp : it->second);
    }
    const std::string simplified = codepoints_to_utf8(out);
    for (const auto& [from, to] : kOcrAliases) {
        if (simplified == from) return std::string(to);
    }
    return simplified;
}

std::string format_harvest_summary(const std::map<std::string, int>& counts, int total_catches) {    if (counts.empty()) {
        return {};
    }
    std::vector<std::pair<std::string, int>> items(counts.begin(), counts.end());
    std::sort(items.begin(), items.end(), [](const auto& a, const auto& b) {
        if (a.second != b.second) return a.second > b.second;
        return a.first < b.first;
    });
    std::ostringstream oss;
    int named_total = 0;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) oss << "、";
        oss << items[i].first << " ×" << items[i].second;
        named_total += items[i].second;
    }
    if (total_catches > named_total) {
        oss << "（未识别名称 ×" << (total_catches - named_total) << "）";
    }
    return oss.str();
}

AutoEatConfig AutoEatConfig::from_json(std::string_view json_text) {
    AutoEatConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_eat_attempts"); v && v->is_number()) {
        cfg.max_eat_attempts = std::clamp(v->as_int(kMaxEatAttempts), 1, 5);
    }
    return cfg;
}

AutoDialogueConfig AutoDialogueConfig::from_json(std::string_view json_text) {
    AutoDialogueConfig cfg{};
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("pause_on_choice"); v && v->is_bool()) {
        cfg.pause_on_choice = v->as_bool();
    }
    if (const auto* v = obj.find("tap_while_typing"); v && v->is_bool()) {
        cfg.tap_while_typing = v->as_bool();
    }
    if (const auto* v = obj.find("max_steps"); v && v->is_number()) {
        cfg.max_steps = std::clamp(v->as_int(400), 1, 5000);
    }
    return cfg;
}

FixedFishingConfig FixedFishingConfig::from_json(std::string_view json_text) {
    FixedFishingConfig cfg{};
    cfg.auto_aim = true; // 契约 #19 默认开启鱼影瞄准（无水域/无模板时自动退回直抛）。
    if (json_text.empty()) return cfg;
    auto parsed = parse_json(json_text);
    if (!parsed.ok() || !parsed.value.is_object()) return cfg;
    const auto& obj = parsed.value;
    if (const auto* v = obj.find("max_casts"); v && v->is_number()) {
        cfg.max_casts = std::clamp(v->as_int(20), 1, 200);
    }
    if (const auto* v = obj.find("cast_hold_ms"); v && v->is_number()) {
        cfg.cast_hold_s = std::clamp(v->as_double() / 1000.0, 0.08, 1.5);
    } else if (const auto* v2 = obj.find("cast_hold"); v2 && v2->is_number()) {
        cfg.cast_hold_s = std::clamp(v2->as_double(), 0.08, 1.5);
    }
    if (const auto* v = obj.find("bite_timeout_s"); v && v->is_number()) {
        cfg.bite_timeout_s = std::clamp(v->as_double(), 8.0, 40.0);
    } else if (const auto* v2 = obj.find("bite_timeout"); v2 && v2->is_number()) {
        cfg.bite_timeout_s = std::clamp(v2->as_double(), 8.0, 40.0);
    }
    if (const auto* v = obj.find("reel_timeout_s"); v && v->is_number()) {
        cfg.reel_timeout_s = std::clamp(v->as_double(), 15.0, 60.0);
    } else if (const auto* v2 = obj.find("reel_timeout"); v2 && v2->is_number()) {
        cfg.reel_timeout_s = std::clamp(v2->as_double(), 15.0, 60.0);
    }
    if (const auto* v = obj.find("auto_eat"); v && v->is_bool()) {
        cfg.auto_eat = v->as_bool();
    }
    if (const auto* v = obj.find("auto_claim_footprints"); v && v->is_bool()) {
        cfg.auto_claim_footprints = v->as_bool();
    }
    parse_footprints_schedule_json(obj, cfg.footprints_schedule);
    if (const auto* v = obj.find("custom_stop"); v && v->is_bool()) {
        cfg.custom_stop = v->as_bool();
    }
    auto parse_non_neg_double = [](const JsonValue* v) -> double {
        if (!v) return 0.0;
        if (v->is_number()) return std::max(0.0, v->as_double(0.0));
        if (v->is_string() && !v->as_string().empty()) {
            try { return std::max(0.0, std::stod(v->as_string())); } catch (...) { return 0.0; }
        }
        return 0.0;
    };
    if (const auto* v = obj.find("custom_target_catches")) {
        cfg.custom_target_catches = std::clamp(static_cast<int>(std::lround(parse_non_neg_double(v))), 0, 999);
    }
    if (const auto* v = obj.find("custom_max_duration_minutes")) {
        cfg.custom_max_duration_minutes = std::clamp(parse_non_neg_double(v), 0.0, 1440.0);
    }
    if (const auto* v = obj.find("ocr_catch_name"); v && v->is_bool()) {
        cfg.ocr_catch_name = v->as_bool();
    }
    if (const auto* v = obj.find("auto_radiant_screenshot"); v && v->is_bool()) {
        cfg.radiant_screenshot.enabled = v->as_bool();
    }
    if (const auto* v = obj.find("radiant_screenshot_dir"); v && v->is_string()) {
        cfg.radiant_screenshot.dir = v->as_string();
    }
    if (const auto* v = obj.find("radiant_screenshot_mask_uid"); v && v->is_bool()) {
        cfg.radiant_screenshot.mask_uid = v->as_bool();
    }
    if (const auto* v = obj.find("gentle_redline"); v && v->is_bool()) {
        cfg.gentle_redline = v->as_bool();
    }
    if (const auto* v = obj.find("auto_aim"); v && v->is_bool()) {
        cfg.auto_aim = v->as_bool();
    }
    if (const auto* v = obj.find("target_quality"); v && v->is_string() && !v->as_string().empty()) {
        cfg.target_quality = v->as_string();
    }
    if (const auto* v = obj.find("use_onnx"); v && v->is_bool()) {
        cfg.use_onnx = v->as_bool();
    }
    if (const auto* v = obj.find("cast_strategy"); v && v->is_string() && !v->as_string().empty()) {
        CastStrategy parsed_strategy = cfg.cast_strategy;
        if (try_parse_cast_strategy(v->as_string(), parsed_strategy, /*allow_normalize=*/true)) {
            cfg.cast_strategy = parsed_strategy;
        }
    }
    if (const auto* v = obj.find("max_eat_attempts"); v && v->is_number()) {
        cfg.max_eat_attempts = std::clamp(v->as_int(kMaxEatAttempts), 1, 5);
    }
    return cfg;
}

bool dismiss_overeat_confirm(TaskContext& ctx, const ImageView& initial_frame) {
    if (ctx.ocr == nullptr || ctx.mapper == nullptr || ctx.touch == nullptr || ctx.clock == nullptr) {
        return false;
    }
    Image owned;
    ImageView view = initial_frame;
    if (view.empty()) {
        if (ctx.frames == nullptr) return false;
        auto cap = ctx.frames->capture();
        if (!cap.ok()) return false;
        owned = std::move(cap.value);
        view = owned.view();
    }

    const auto choice_hits = ctx.ocr->recognize(view, ctx.mapper->roi("overeat_choice"));
    std::vector<std::string> choice_texts;
    std::optional<Point> cancel_pt;
    for (const auto& h : choice_hits) {
        choice_texts.push_back(h.text);
        if (!cancel_pt.has_value() && is_overeat_cancel_text(h.text) && !h.box.empty()) {
            cancel_pt = h.box.center();
        }
    }

    bool confirmed = is_overeat_continue_texts(choice_texts);
    if (!confirmed) {
        const auto bubble_hits = ctx.ocr->recognize(view, ctx.mapper->bottom_anchored_roi("bubble_interior", 0));
        std::vector<std::string> all_texts = choice_texts;
        for (const auto& h : bubble_hits) {
            all_texts.push_back(h.text);
            if (!cancel_pt.has_value() && is_overeat_cancel_text(h.text) && !h.box.empty()) {
                cancel_pt = h.box.center();
            }
        }
        confirmed = is_overeat_confirm_texts(all_texts);
        if (!confirmed) {
            const double sx = static_cast<double>(view.width()) / 1280.0;
            const double sy = static_cast<double>(view.height()) / 720.0;
            const Rect center_modal{
                static_cast<int>(std::lround(220.0 * sx)),
                static_cast<int>(std::lround(140.0 * sy)),
                static_cast<int>(std::lround(840.0 * sx)),
                static_cast<int>(std::lround(440.0 * sy)),
            };
            const auto modal_hits = ctx.ocr->recognize(view, center_modal);
            for (const auto& h : modal_hits) {
                all_texts.push_back(h.text);
                if (!cancel_pt.has_value() && is_overeat_cancel_text(h.text) && !h.box.empty()) {
                    cancel_pt = h.box.center();
                }
            }
            confirmed = is_overeat_confirm_texts(all_texts);
        }
    }
    if (!confirmed) {
        return false;
    }

    const Point target = cancel_pt.value_or(ctx.mapper->point("overeat_cancel"));
    bool cancel_clicked = ctx.touch->click(target.x, target.y);
    if (!cancel_clicked) {
        ctx.touch->release_all();
        ctx.clock->sleep_s(0.10);
        if (!ctx.should_stop()) {
            cancel_clicked = ctx.touch->click(target.x, target.y);
        }
    }
    if (!cancel_clicked) {
        detail::emit_warn(ctx, "点击过饱确认弹窗取消按钮 (" + std::to_string(target.x) + "," +
                                   std::to_string(target.y) + ") 失败");
    }
    // 等待旧吐司消退，禁止紧接着连按二次吃食。
    ctx.clock->sleep_s(kOvereatToastCooldownS);
    return true;
}

namespace {

// 对比点击进食前后食槽内切圆与饥饿数字中心区的像素变化，防止短时低体力吐司自然消退或 force_attempt 伪造成功。
bool has_eat_hud_feedback(const ImageView& before, const ImageView& after, const CoordMapper& mapper) {
    if (before.empty() || after.empty() ||
        before.width() != after.width() || before.height() != after.height() ||
        before.channels() < 3 || after.channels() < 3) {
        return false;
    }
    const int fw = before.width();
    const int fh = before.height();
    const int bc = before.channels();
    const int ac = after.channels();

    // 1. food_slot 内切圆（半径 0.42 * min(w,h)），过滤四角 3D 场景水面/草地背景微动。
    const Rect slot = mapper.bottom_anchored_roi("food_slot", 0).clamped(fw, fh);
    if (slot.w >= 8 && slot.h >= 8) {
        const double cx = static_cast<double>(slot.x) + static_cast<double>(slot.w) * 0.5;
        const double cy = static_cast<double>(slot.y) + static_cast<double>(slot.h) * 0.5;
        const double r = 0.42 * static_cast<double>(std::min(slot.w, slot.h));
        const double r2 = r * r;
        int count = 0;
        int changed = 0;
        double diff_sum = 0.0;
        for (int y = slot.y; y < slot.bottom(); ++y) {
            const double dy = (static_cast<double>(y) + 0.5) - cy;
            const std::uint8_t* brow = before.row(y);
            const std::uint8_t* arow = after.row(y);
            for (int x = slot.x; x < slot.right(); ++x) {
                const double dx = (static_cast<double>(x) + 0.5) - cx;
                if (dx * dx + dy * dy > r2) continue;
                const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * static_cast<std::size_t>(bc);
                const std::uint8_t* ap = arow + static_cast<std::size_t>(x) * static_cast<std::size_t>(ac);
                const int db = std::abs(static_cast<int>(bp[0]) - static_cast<int>(ap[0]));
                const int dg = std::abs(static_cast<int>(bp[1]) - static_cast<int>(ap[1]));
                const int dr = std::abs(static_cast<int>(bp[2]) - static_cast<int>(ap[2]));
                const int mx = std::max({db, dg, dr});
                diff_sum += static_cast<double>(db + dg + dr) / 3.0;
                if (mx >= 24) ++changed;
                ++count;
            }
        }
        if (count > 0) {
            const double mean_diff = diff_sum / static_cast<double>(count);
            const double changed_ratio = static_cast<double>(changed) / static_cast<double>(count);
            if (mean_diff >= 6.0 || changed_ratio >= 0.025) {
                return true;
            }
        }
    }

    // 2. hunger_zero 中心数字区（内缩 15% 避开边缘背景），捕捉非零体力数值或进度弧变化。
    const Rect hroi = mapper.bottom_anchored_roi("hunger_zero", 0).clamped(fw, fh);
    if (hroi.w >= 8 && hroi.h >= 8) {
        const int pad_x = std::max(1, (hroi.w * 15) / 100);
        const int pad_y = std::max(1, (hroi.h * 15) / 100);
        const int x0 = hroi.x + pad_x;
        const int y0 = hroi.y + pad_y;
        const int x1 = std::max(x0 + 1, hroi.right() - pad_x);
        const int y1 = std::max(y0 + 1, hroi.bottom() - pad_y);
        int count = 0;
        int changed = 0;
        double diff_sum = 0.0;
        for (int y = y0; y < y1; ++y) {
            const std::uint8_t* brow = before.row(y);
            const std::uint8_t* arow = after.row(y);
            for (int x = x0; x < x1; ++x) {
                const std::uint8_t* bp = brow + static_cast<std::size_t>(x) * static_cast<std::size_t>(bc);
                const std::uint8_t* ap = arow + static_cast<std::size_t>(x) * static_cast<std::size_t>(ac);
                const int db = std::abs(static_cast<int>(bp[0]) - static_cast<int>(ap[0]));
                const int dg = std::abs(static_cast<int>(bp[1]) - static_cast<int>(ap[1]));
                const int dr = std::abs(static_cast<int>(bp[2]) - static_cast<int>(ap[2]));
                const int mx = std::max({db, dg, dr});
                diff_sum += static_cast<double>(db + dg + dr) / 3.0;
                if (mx >= 28) ++changed;
                ++count;
            }
        }
        if (count > 0) {
            const double mean_diff = diff_sum / static_cast<double>(count);
            const double changed_ratio = static_cast<double>(changed) / static_cast<double>(count);
            if (mean_diff >= 8.0 || changed_ratio >= 0.04) {
                return true;
            }
        }
    }

    return false;
}

} // namespace

AutoEatResult run_auto_eat(TaskContext& ctx, const AutoEatConfig& cfg, bool force_attempt) {
    AutoEatResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.food == nullptr) {
        res.outcome = EatOutcome::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    constexpr double kPreEatReleaseSettleS = 0.08;
    constexpr double kClickRetryGapS = 0.15;
    constexpr double kFailedAttemptGapS = 0.20;
    constexpr double kFirstPollCapS = 0.25;
    constexpr double kForceNoIndicatorSettleCapS = 2.5;

    const int max_attempts = std::clamp(cfg.max_eat_attempts, 1, 5);
    bool prev_attempt_unverified = false;
    bool any_verified_progress = false;
    bool last_click_failed = false;

    for (int attempt = 0; attempt < max_attempts; ++attempt) {
        if (ctx.should_stop()) {
            res.outcome = EatOutcome::Stopped;
            res.message = "已手动停止补食";
            return res;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.outcome = EatOutcome::CaptureFailed;
            res.message = cap.error;
            return res;
        }
        const FoodStatus st = ctx.food->inspect(cap.value.view(), *ctx.mapper);
        const bool need_eat = st.hunger_zero || st.low_stamina_toast ||
                              (force_attempt && attempt == 0) || prev_attempt_unverified;
        if (!need_eat) {
            if (res.attempts == 0) {
                res.outcome = EatOutcome::NotNeeded;
                res.message = "当前体力充足，无需补食";
            } else if (any_verified_progress) {
                res.outcome = EatOutcome::AteRestored;
                res.message = "体力已恢复";
            } else {
                res.outcome = EatOutcome::CircuitBroken;
                res.message = "自动补食未观测到生效证据，触发熔断";
                detail::emit_warn(ctx, res.message);
            }
            return res;
        }
        if ((st.hunger_zero || st.low_stamina_toast) && !st.food_configured) {
            res.outcome = EatOutcome::NoFoodConfigured;
            res.message = "快捷食物槽为空，停止自动吃食";
            detail::emit_warn(ctx, res.message);
            return res;
        }
        if ((force_attempt || prev_attempt_unverified) && !st.hunger_zero && !st.low_stamina_toast &&
            ctx.food->has_empty_template()) {
            if (ctx.food->match_empty_slot(cap.value.view(), *ctx.mapper) >=
                FoodVision::kEmptySlotGrayCcThreshold) {
                res.outcome = EatOutcome::NoFoodConfigured;
                res.message = "快捷食物槽为空，停止自动吃食";
                detail::emit_warn(ctx, res.message);
                return res;
            }
        }

        // 点击进食前强制释放全部残指并短等 80ms，避免前序摇杆/视角触点未清或同帧抬手导致 Unity 吞点击。
        const int active_before = ctx.touch->active_count();
        ctx.touch->release_all();
        if (active_before > 0) {
            detail::emit_info(ctx, "补食前检测到 " + std::to_string(active_before) +
                                       " 个残留触点，已强制释放并等待输入清零");
        }
        ctx.clock->sleep_s(kPreEatReleaseSettleS);
        if (ctx.should_stop()) {
            res.outcome = EatOutcome::Stopped;
            res.message = "已手动停止补食";
            return res;
        }

        const Point eat_pt = ctx.mapper->bottom_anchored_point("eat_button");
        ++res.attempts;
        const std::string pt_tag = "(" + std::to_string(eat_pt.x) + "," + std::to_string(eat_pt.y) + ")";
        bool click_ok = ctx.touch->click(eat_pt.x, eat_pt.y);
        if (!click_ok) {
            detail::emit_warn(ctx, "自动补食第 " + std::to_string(res.attempts) + "/" +
                                       std::to_string(max_attempts) + " 次点击 " + pt_tag +
                                       " 失败，释放残指后短暂补点一次");
            ctx.touch->release_all();
            ctx.clock->sleep_s(kClickRetryGapS);
            if (ctx.should_stop()) {
                res.outcome = EatOutcome::Stopped;
                res.message = "已手动停止补食";
                return res;
            }
            click_ok = ctx.touch->click(eat_pt.x, eat_pt.y);
        }
        if (!click_ok) {
            last_click_failed = true;
            prev_attempt_unverified = true;
            detail::emit_warn(ctx, "自动补食第 " + std::to_string(res.attempts) + "/" +
                                       std::to_string(max_attempts) + " 次补点 " + pt_tag +
                                       " 仍失败，跳过结算等待");
            if (attempt + 1 < max_attempts) {
                ctx.clock->sleep_s(kFailedAttemptGapS);
            }
            continue;
        }
        last_click_failed = false;
        detail::emit_info(ctx, "触发自动补食（第 " + std::to_string(res.attempts) + "/" +
                                   std::to_string(max_attempts) + " 次，eat_button=" + pt_tag + "）……");

        const bool has_pre_indicator = st.hunger_zero || st.low_stamina_toast;
        const double settle_window = has_pre_indicator
                                         ? cfg.settle_timeout_s
                                         : std::min(cfg.settle_timeout_s, kForceNoIndicatorSettleCapS);
        const double deadline = ctx.clock->now_s() + settle_window;
        bool hunger_cleared_once = false;
        bool hud_feedback_observed = false;
        bool first_poll = true;
        while (ctx.clock->now_s() < deadline) {
            if (ctx.should_stop()) {
                res.outcome = EatOutcome::Stopped;
                res.message = "已手动停止补食";
                return res;
            }
            const double poll_step =
                first_poll ? std::min(cfg.poll_interval_s, kFirstPollCapS) : cfg.poll_interval_s;
            first_poll = false;
            ctx.clock->sleep_s(poll_step);
            auto after = ctx.frames->capture();
            if (!after.ok()) {
                res.outcome = EatOutcome::CaptureFailed;
                res.message = after.error;
                return res;
            }
            if (dismiss_overeat_confirm(ctx, after.value.view())) {
                res.outcome = EatOutcome::OvereatDismissed;
                res.overeat_cancelled = true;
                res.message = "命中过饱/重复食用确认弹窗，已取消并停止连按";
                detail::emit_info(ctx, res.message);
                return res;
            }
            const FoodStatus after_st = ctx.food->inspect(after.value.view(), *ctx.mapper);
            if (st.hunger_zero && !after_st.hunger_zero) {
                hunger_cleared_once = true;
                any_verified_progress = true;
            }
            if (!hud_feedback_observed) {
                const bool slot_changed =
                    has_eat_hud_feedback(cap.value.view(), after.value.view(), *ctx.mapper);
                const bool became_empty =
                    ctx.food->has_empty_template() &&
                    ctx.food->match_empty_slot(after.value.view(), *ctx.mapper) >=
                        FoodVision::kEmptySlotGrayCcThreshold;
                if (slot_changed || became_empty) {
                    hud_feedback_observed = true;
                    any_verified_progress = true;
                }
            }
            const bool verified_restored = hunger_cleared_once || hud_feedback_observed;
            if (!after_st.hunger_zero && !after_st.low_stamina_toast && verified_restored) {
                res.outcome = EatOutcome::AteRestored;
                res.message = "自动补食成功，体力已恢复";
                detail::emit_ok(ctx, res.message);
                return res;
            }
        }
        // 若饥饿图标已恢复、仅旧「体力不足」提示尚未消退，绝不再次点击吃食触发重复食用弹窗。
        if (hunger_cleared_once) {
            const double fade_deadline = ctx.clock->now_s() + 1.8;
            while (ctx.clock->now_s() < fade_deadline && !ctx.should_stop()) {
                ctx.clock->sleep_s(0.30);
                if (auto after2 = ctx.frames->capture(); after2.ok()) {
                    if (dismiss_overeat_confirm(ctx, after2.value.view())) {
                        res.outcome = EatOutcome::OvereatDismissed;
                        res.overeat_cancelled = true;
                        res.message = "命中过饱/重复食用确认弹窗，已取消并停止连按";
                        detail::emit_info(ctx, res.message);
                        return res;
                    }
                    const FoodStatus st2 = ctx.food->inspect(after2.value.view(), *ctx.mapper);
                    if (!st2.hunger_zero && !st2.low_stamina_toast) break;
                }
            }
            res.outcome = EatOutcome::AteRestored;
            res.message = "自动补食成功，体力已恢复";
            detail::emit_ok(ctx, res.message);
            return res;
        }
        prev_attempt_unverified = true;
        if (!hud_feedback_observed) {
            detail::emit_warn(ctx, "自动补食第 " + std::to_string(res.attempts) + "/" +
                                       std::to_string(max_attempts) + " 次点击 " + pt_tag +
                                       " 后未观测到食槽或体力变化，疑似点击未生效");
        }
    }

    res.outcome = EatOutcome::CircuitBroken;
    res.message = last_click_failed
                      ? "连续点击进食按钮均注入失败，触发熔断"
                      : "连续尝试吃食达到上限仍未恢复体力或未观测到生效反馈，触发熔断";
    detail::emit_warn(ctx, res.message);
    return res;
}

AutoDialogueResult run_auto_dialogue(TaskContext& ctx, const AutoDialogueConfig& cfg) {
    AutoDialogueResult res{};
    if (ctx.frames == nullptr || ctx.touch == nullptr || ctx.clock == nullptr ||
        ctx.mapper == nullptr || ctx.dialogue == nullptr) {
        res.reason = DialogueStopReason::CaptureFailed;
        res.message = "TaskContext 缺少必要依赖";
        return res;
    }

    int clear_streak = 0;
    const Point cont_pt = ctx.mapper->point("dialogue_continue");
    detail::emit_info(ctx, "开始自动推进对话（最大步数=" + std::to_string(cfg.max_steps) +
                               "，遇选项暂停=" + std::string(cfg.pause_on_choice ? "是" : "否") + "）");
    for (int step = 0; step < cfg.max_steps; ++step) {
        if (ctx.should_stop()) {
            res.reason = DialogueStopReason::Stopped;
            res.message = "已手动停止对话推进";
            return res;
        }
        auto cap = ctx.frames->capture();
        if (!cap.ok()) {
            res.reason = DialogueStopReason::CaptureFailed;
            res.message = cap.error;
            return res;
        }

        const ImageView fv = cap.value.view();
        const auto hit = ctx.dialogue->detect(fv, *ctx.mapper);
        if (!hit.has_value()) {
            // 若奶油气泡仍在且命中的是三点波浪，视为演出等待而非对话结束。
            if (DialogueDetector::has_cream_bubble_body(fv, *ctx.mapper) &&
                ctx.dialogue->has_waiting_dots(fv, *ctx.mapper)) {
                clear_streak = 0;
                ++res.waiting_dots_polls;
                const double wait_s = std::max(cfg.clear_confirm_delay_s,
                                               base_frame_interval_s(ActivityPhase::Dialogue));
                ctx.clock->sleep_s(wait_s);
                continue;
            }
            ++clear_streak;
            if (clear_streak >= cfg.clear_confirm_frames) {
                res.reason = DialogueStopReason::Completed;
                res.message = "对话气泡已消失，推进完成";
                return res;
            }
            ctx.clock->sleep_s(cfg.clear_confirm_delay_s);
            continue;
        }

        clear_streak = 0;
        if (hit->kind == DialogueKind::Choice) {
            if (cfg.pause_on_choice) {
                res.reason = DialogueStopReason::PausedOnChoice;
                res.message = "检测到对话选项胶囊，已暂停等待玩家选择";
                return res;
            }
            // 未开启 pause_on_choice 时优先点击排序第一的胶囊（金色任务胶囊优先于炭黑）。
            const Point pill_pt = hit->box.center();
            (void)ctx.touch->click(pill_pt.x, pill_pt.y);
            ++res.taps;
        } else if (hit->kind == DialogueKind::Teardrop ||
                   (hit->kind == DialogueKind::Typing && cfg.tap_while_typing)) {
            (void)ctx.touch->click(cont_pt.x, cont_pt.y);
            ++res.taps;
        }

        const double delay = std::max(cfg.step_delay_s,
                                      base_frame_interval_s(ActivityPhase::Dialogue));
        ctx.clock->sleep_s(delay);
    }

    res.reason = DialogueStopReason::MaxStepsReached;
    res.message = "已达到最大对话推进步数";
    return res;
}

} // namespace petit
