#pragma once

#include "petit/services/eat_service.hpp"

namespace petit::services::detail {

// 检测并自动确认「奇迹料理」使用确认弹窗；未命中返回 false。
bool try_confirm_miracle_modal(ServiceContext& ctx, perception::FramePerception& fp);

} // namespace petit::services::detail
