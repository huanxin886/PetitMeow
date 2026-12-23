#pragma once

#include "petit/nav/task_nav_actions.hpp"
#include "petit/tasks.hpp"

namespace petit::nav {

// 低俯角倒走砍树（PR #787 / #1253）：统一通过 L1 ModelRegistry 复用 chop_viewgen_seg。
bool run_woodcut_low_angle_route(TaskContext& ctx, const AutoWoodcuttingConfig& cfg);

} // namespace petit::nav
