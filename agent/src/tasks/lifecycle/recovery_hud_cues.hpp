#pragma once

#include <optional>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit::detail::recovery {

struct RightPanelCue {
    bool big_panel = false;         // 右侧大块浅米白卡片面板（背包/仓库/图鉴/消耗品）
    bool modal_x = false;           // 深色圆底板 + 白 × 的小弹窗式关闭钮
    std::optional<Point> close_pt;  // 面板右上角 × 的实测中心，直接作为点击目标
};

[[nodiscard]] double warm_white_ratio(const ImageView& frame_bgr, const Rect& roi);

// <0.05ms 快速像素预门控：判断当前帧是否具备手机应用菜单的视觉特征。
[[nodiscard]] bool has_phone_menu_visual_cue(const ImageView& frame_bgr,
                                             const CoordMapper& mapper) noexcept;

// <0.05ms 圆形关闭钮像素特征检测（支持深色圆底+白 × 或浅米白圆底+深色 ×）。
[[nodiscard]] bool has_circular_close_x_cue(const ImageView& frame_bgr,
                                            const Rect& close_roi) noexcept;

// 真机「消耗品/背包」面板裸深棕色 × 关闭钮几何特征直判与中心定位。
[[nodiscard]] std::optional<Point> locate_top_right_close_x(const ImageView& frame_bgr,
                                                            const CoordMapper& mapper) noexcept;

// <0.05ms 右侧背包/图鉴/仓库面板与右上关闭 × 的预门控。
[[nodiscard]] RightPanelCue scan_right_panel_cue(const ImageView& frame_bgr,
                                                 const CoordMapper& mapper) noexcept;

[[nodiscard]] bool has_main_world_corner_icons_visual(const ImageView& frame_bgr,
                                                      const CoordMapper& mapper) noexcept;

[[nodiscard]] bool has_youhu_tab_visual_cue(const ImageView& frame_bgr,
                                            const CoordMapper& mapper) noexcept;

[[nodiscard]] double compute_center_world_mad_gray(const ImageView& a,
                                                   const ImageView& b) noexcept;

} // namespace petit::detail::recovery
