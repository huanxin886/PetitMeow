#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/types.hpp"

namespace petit::services::detail {

// 识别人工登录/异地顶号/验证码/账号封禁风控关键词；命中返回风控类别串，否则返回空串。
[[nodiscard]] std::string detect_manual_login_risk(std::string_view joined_lower);

// 在居中网络断线弹窗 OCR 命中中筛选安全重连按钮坐标（严格避开左侧退出/取消与付费词）。
[[nodiscard]] std::optional<Point> locate_safe_reconnect_button(
    const std::vector<OcrHit>& hits,
    const CoordMapper& mapper,
    const perception::UiLexicon& lexicon);

} // namespace petit::services::detail
