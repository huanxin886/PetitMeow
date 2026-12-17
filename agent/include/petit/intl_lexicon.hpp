#pragma once

#include <string_view>
#include <vector>

namespace petit {

/// 游戏客户端语言区域（用于多语言 OCR 词库匹配）。
enum class ClientLocale {
    Auto,    ///< 同时匹配简体中文与英文词库
    ZhHans,  ///< 仅简体中文客户端
    En,      ///< 仅英文/国际服客户端
};

/// OCR 词库所属界面域。
enum class LexiconDomain {
    MapHeader,
    MapTabs,
    WorldLandmarks,
    DailyUi,
    StarVisit,
    CoopStatus,
};

/// 解析字符串为 [ClientLocale]（未知值回退到 Auto）。
[[nodiscard]] ClientLocale parse_client_locale(std::string_view raw) noexcept;

/// 返回指定界面域与语言区域对应的 OCR 关键词集合。
[[nodiscard]] std::vector<std::string_view> lexicon_keywords(LexiconDomain domain,
                                                             ClientLocale locale = ClientLocale::Auto);

/// 检查给定 OCR 文本是否命中指定域的任一关键词（英文按大小写不敏感匹配）。
[[nodiscard]] bool lexicon_matches_any(std::string_view ocr_text,
                                       LexiconDomain domain,
                                       ClientLocale locale = ClientLocale::Auto);

} // namespace petit
