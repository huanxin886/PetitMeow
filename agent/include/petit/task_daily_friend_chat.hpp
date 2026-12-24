#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

enum class FriendFilterMode {
    Whitelist,
    Blacklist,
};

enum class ChatEmojiMode {
    Random,
    Fixed,
};

struct DailyFriendChatConfig {
    bool filter_enabled = false;
    FriendFilterMode filter_mode = FriendFilterMode::Whitelist;
    std::string filter_names_raw;
    std::vector<std::string> filter_names;
    ChatEmojiMode emoji_mode = ChatEmojiMode::Random;
    int emoji_row = 1;       // 1-based [1, 5]（实机表情面板共 5 排 × 5 列，第 5 排第 5 列为空位）
    int emoji_col = 1;       // 1-based [1, 5]
    int random_max_row = 5;  // 随机模式下默认在全部 5 排共 24 个实机有效表情内均匀随机抽取
    int max_friends = 75;    // 好友上限保护（对应游戏内 75 位星空好友上限）
    std::uint64_t random_seed = 0; // 0 = 运行期随机；非 0 供离线确定性单测复现

    static DailyFriendChatConfig from_json(std::string_view json);
};

struct FriendChatCard {
    std::string full_name;
    int center_y_720 = 0;
    Point click_pt{};
};

struct DailyFriendChatResult {
    bool ok = false;
    int friends_chatted = 0;
    int friends_skipped = 0;
    int friends_failed = 0;
    int pages_scrolled = 0;
    std::string message;
};

// 标准化好友昵称：去除首尾 ASCII/全角空白并折叠内部连续空白。
std::string normalize_friend_chat_name(std::string_view raw);

// 解析英文逗号 `,` 或中文逗号 `，` 分隔的好友全名列表（去重保序）。
std::vector<std::string> parse_friend_name_list(std::string_view raw);

// 判断指定全名好友是否符合黑白名单筛选规则（未启用筛选时始终返回 true）。
bool should_chat_with_friend(std::string_view full_name, const DailyFriendChatConfig& cfg);

// 判断 OCR 文本行是否为在线状态、置顶横幅、页脚或红点角标等非好友昵称行。
bool is_friend_status_or_meta_line(std::string_view text);

// 从友呼「星空好友」左侧列表 OCR 命中中聚类提取各好友卡片的全名与点击坐标。
std::vector<FriendChatCard> extract_friend_chat_cards(const std::vector<OcrHit>& hits,
                                                      const CoordMapper& mapper);

// 定位好友详情页右下角「互动」左侧的消息气泡按钮。
std::optional<Point> locate_chat_message_button(const ImageView& frame_bgr,
                                                const CoordMapper& mapper,
                                                std::optional<Point> interact_center = std::nullopt) noexcept;

// 定位聊天底栏暖黄色发送按钮中心。
std::optional<Point> locate_chat_send_button(const ImageView& frame_bgr,
                                             const CoordMapper& mapper) noexcept;

// 定位聊天底栏发送按钮左侧的表情按钮中心。
std::optional<Point> locate_chat_emoji_button(const ImageView& frame_bgr,
                                              const CoordMapper& mapper) noexcept;

// 检测聊天表情选择面板（5 列 × 3 可见行深灰圆角弹窗）是否已弹出。
bool is_emoji_popup_open(const ImageView& frame_bgr, const CoordMapper& mapper) noexcept;

// 归一化并校验表情槽位（限制在 [1..5]×[1..5]，自动避开实机第 5 排第 5 列空位回落至 (5,4)）。
std::pair<int, int> clamp_valid_emoji_slot(int row_1based, int col_1based) noexcept;

// 计算 720p 基准下表情面板点击中心：
// - at_bottom_stop=false（首屏未滚动）：row∈[1,3] -> y={335, 422, 509}
// - at_bottom_stop=true（滑到底部硬停位）：row∈[4,5] -> y={389, 475}
Point compute_emoji_cell_point_720(int row_1based, int col_1based, bool at_bottom_stop = false) noexcept;

// 执行每日好友聊天全流程：确认主世界无弹窗 -> 手机 -> 友呼 -> 星空好友 -> 筛选遍历发送表情 -> 退回主世界。
DailyFriendChatResult run_daily_friend_chat(TaskContext& ctx, const DailyFriendChatConfig& cfg);

} // namespace petit
