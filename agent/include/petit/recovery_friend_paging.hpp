#pragma once

#include <array>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

// PR #746 / #818 友呼好友列表分页、页签激活核验、挚友置顶条偏移与选中态检测参数（720P 基准）。
inline constexpr std::array<int, 6> kFriendCardCentersY720 = {135, 229, 323, 417, 511, 605};
inline constexpr int kFriendBannerHeight720 = 50;
inline constexpr int kFriendCardClickX720 = 200;
inline constexpr int kFriendCardTextX720 = 115;
inline constexpr int kFriendCardTextWidth720 = 246;
inline constexpr int kFriendListTopY720 = 96;
inline constexpr int kFriendListHeight720 = 548;
inline constexpr int kMaxFriendScrolls = 120;
inline constexpr int kMaxFriendVisitAttempts = 30;
inline constexpr int kFriendSwipeDurationMs = 480;
inline constexpr int kFriendSwipeEndHoldMs = 320;
inline constexpr int kFriendShiftTolerancePx = 6;

struct FriendListRow {
    std::string label;
    int center_y_720 = 0;
    Point click_pt{};
};

// 检测「星空过客」页签是否仍处于金黄激活态（PR #818）。
// 720P 区域 y∈[25,55], x∈[66,412]：左侧 144px 金黄占比 > 0.55 且右侧 144px < 0.20 时判定为停留在星空过客。
bool is_visitor_tab_active(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;

// 检测好友列表顶部的「挚友将在友呼列表中置顶显示」提示条（裁剪后可能缺失首字）。
bool is_friend_pinned_banner(std::string_view label, int center_y_720) noexcept;

// 根据翻页前后两帧的唯一非置顶条文本行，计算列表像素位移（old_y - new_y 的中位数；
// 正值表示列表上移/向下浏览，0 表示已到顶或到底，各行偏差超过 6px 或无唯一锚点则返回 nullopt）。
std::optional<int> compute_friend_page_shift(const std::vector<FriendListRow>& before,
                                             const std::vector<FriendListRow>& after);

// 检测好友列表中当前被选中卡片的 720P 纵坐标（PR #746）：
// 优先匹配左侧黄色选中标记（x∈[12,40], y∈[96,644]），无命中时回退奶白/浅青卡片高亮底色（x∈[130,325]）。
std::optional<int> detect_selected_friend_y_720(const ImageView& frame_bgr,
                                                const CoordMapper& mapper) noexcept;

// 从单帧友呼界面读取好友列表行（自动排除「好友申请」页脚）。
std::vector<FriendListRow> read_friend_list_rows(TaskContext& ctx, const ImageView& frame_bgr);

// PR #818：确认已成功切到「星空好友」页签。若连续 2 轮仍检测到「星空过客」处于激活态，
// 最多重试点击「星空好友」页签 2 次；重试后仍停留星空过客则返回 false（绝不发起拜访）。
bool ensure_friends_tab_active(TaskContext& ctx, Image& io_frame);

// PR #746 / #818：向下拖拽滚回好友列表顶部（需连续 2 次位移为 0 才确认到顶）；
// 若列表已无滚动响应或处于静态单测帧，2 次位移为 0 后即返回顶部行与是否检测到挚友置顶提示条。
bool rewind_friends_list_to_top(TaskContext& ctx,
                                std::vector<FriendListRow>& out_top_rows,
                                bool& out_has_pinned_banner,
                                int max_scrolls = kMaxFriendScrolls);

// PR #746：向上拖拽向下翻页，返回实际位移（> 0 表示成功露出新好友）及翻页后行列表；
// 若提供 out_after_frame，则原样移交本次翻页后的同一帧供调用方复用，避免二次截屏产生帧漂移。
std::optional<int> scroll_friends_list_down(TaskContext& ctx,
                                            const std::vector<FriendListRow>& before,
                                            std::vector<FriendListRow>& out_after,
                                            Image* out_after_frame = nullptr);

} // namespace petit
