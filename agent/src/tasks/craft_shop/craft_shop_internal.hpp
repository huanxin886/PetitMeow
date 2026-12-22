#pragma once

#include <algorithm>
#include <cmath>
#include <string>
#include <string_view>

#include "petit/common/text/ascii_str.hpp"
#include "petit/common/text/number_parse.hpp"
#include "petit/image.hpp"

namespace petit::detail::craft_shop {

inline Image scale_tpl_xy(const Image& src, double sx, double sy, InterpMode mode) {
    if (src.empty() || (std::abs(sx - 1.0) < 0.02 && std::abs(sy - 1.0) < 0.02)) {
        return src;
    }
    const int w = std::max(2, static_cast<int>(std::lround(src.width() * sx)));
    const int h = std::max(2, static_cast<int>(std::lround(src.height() * sy)));
    return resize(src.view(), w, h, mode);
}

inline Image scale_tpl(const Image& src, double eff_scale, InterpMode mode) {
    return scale_tpl_xy(src, eff_scale, eff_scale, mode);
}

// 解析非负轮次/次数配置字符串（支持 "unlimited"/"inf"/"infinite" -> 0，合法正整数超上限时钳位至 max_value，绝不退化为 0 无限执行）。
inline bool parse_rounds_spec(std::string_view raw,
                              int& out_rounds,
                              int max_value = 100000,
                              bool empty_means_unlimited = false) {
    const std::string s = common::to_lower_ascii(common::trim_ascii_view(raw));
    if (s.empty()) {
        if (empty_means_unlimited) {
            out_rounds = 0;
            return true;
        }
        return false;
    }
    if (s == "unlimited" || s == "inf" || s == "infinite") {
        out_rounds = 0;
        return true;
    }
    for (char c : s) {
        if (c < '0' || c > '9') return false;
    }
    const int cap = std::max(0, max_value);
    const auto parsed = common::parse_int(s);
    if (!parsed.has_value()) {
        // 纯数字串溢出 int32 时钳位至上限，避免退化为 0（无限）。
        out_rounds = cap;
        return true;
    }
    out_rounds = std::clamp(*parsed, 0, cap);
    return true;
}

} // namespace petit::detail::craft_shop
