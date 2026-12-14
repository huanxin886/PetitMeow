#pragma once

#include "petit/tasks.hpp"

namespace petit {

// 只读确认当前移动端 HUD 主动作按钮已装备斧头（绝不打开工具轮盘）。
// 优先级：主动作钮 OCR 动作词 > 工具名+斧头几何 > 本地校准模板 > 无文字纯图标按钮轮廓+非对称斧头几何兜底。
bool route_axe_ready(TaskContext& ctx, const ImageView& frame);

} // namespace petit
