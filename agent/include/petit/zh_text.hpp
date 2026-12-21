#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace petit {

/// 将单个繁体中文码点折叠为对应简体码点；无映射时原样返回。
std::uint32_t to_simplified_codepoint(std::uint32_t cp) noexcept;

/// 将 UTF-8 字符串中的繁体字转换为简体字（合并上游 #726 与鱼类/商店高频表）。
std::string to_simplified(std::string_view text);

/// 繁简归一并替换繁中地区 UI 术语别名（如 伺服器->服务器、奇物百货->奇物商城）。
std::string normalize_zh_ocr(std::string_view text);

/// 繁简归一并替换繁中地区菜谱/作物别名（如 马铃薯->土豆、凤梨->菠萝、高丽菜->卷心菜）。
std::string normalize_zh_recipe_name(std::string_view text);

/// 繁简无关的中文 OCR 文本匹配（同时归一 text 与 pattern）。
bool zh_text_matches(std::string_view text,
                     std::string_view pattern,
                     bool exact = false,
                     bool ignore_case = false);

} // namespace petit
