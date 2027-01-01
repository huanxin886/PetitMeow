#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

class BackpackItemRecognizer;
class BackpackPrototypeBank;

enum class DailyNeighborGiftCategory {
    Auto,
    Materials,
    Consumables,
    Creatures,
    Clothing,
    Furniture,
    Other,
};

struct DailyNeighborTargetRule {
    std::string name;
    bool chat = true;
    bool gift = true;
};

struct DailyNeighborConfig {
    // false = 未手动点选任何友邻，默认对地图「友邻」栏中全部亲密度友邻执行闲聊 + 送礼；
    // true  = 仅按 entries 中选中的友邻及其各自的 chat / gift 开关执行。
    bool custom_selection = false;
    std::vector<DailyNeighborTargetRule> entries;
    DailyNeighborGiftCategory gift_category = DailyNeighborGiftCategory::Auto;
    bool prefer_favorite_gift = true;
    std::vector<std::string> preferred_gift_names;
    double nav_timeout_s = 60.0;
    bool use_cached_map = true;
    std::string island_id;
    int max_neighbors = 24;

    static DailyNeighborConfig from_json(std::string_view json);
};

struct NeighborMapStatus {
    std::string name;
    bool has_affinity_panel = false;
    bool chat_done = false;
    bool gift_done = false;
    bool already_tracking = false;
    Point track_btn_pt{};
};

struct NeighborGiftPreference {
    std::string_view canonical_name;
    std::vector<std::string_view> favorite_items;
    std::vector<std::string_view> liked_tags;
    std::vector<std::string_view> disliked_tags;
    std::vector<DailyNeighborGiftCategory> preferred_safe_tabs;
};

struct GiftCardScore {
    // -1 = 命中友邻讨厌/忌口标签（硬跳过）；
    //  0 = 中立安全物品；
    //  1 = 命中友邻喜爱标签；
    //  2 = 命中友邻最爱物品；
    //  3 = 命中用户自选优先物品列表。
    int tier = 0;
    int score = 0;
    std::string matched_reason;
};

struct DailyNeighborResult {
    bool ok = false;
    int neighbors_chatted = 0;
    int neighbors_gifted = 0;
    int neighbors_skipped = 0;
    int neighbors_failed = 0;
    std::string message;
};

// 标准化友邻名称（去除首尾与全角空白并归一常见别名，如 棉朵/棉朵莉 -> 绵朵莉）。
std::string canonicalize_neighbor_name(std::string_view raw);

// 解析以中英文逗号分隔的优先礼物名称列表（去重保序）。
std::vector<std::string> parse_neighbor_gift_item_list(std::string_view raw);

// 按配置查询指定友邻是否需要互动以及其闲聊/送礼开关（未配置自定义列表时全员默认 chat=true, gift=true）。
std::optional<DailyNeighborTargetRule> resolve_neighbor_rule(std::string_view neighbor_name,
                                                             const DailyNeighborConfig& cfg);

// 查询内置的 12 位星湾友邻送礼喜好与忌口配置（未知新友邻返回 nullopt，走中立安全回退）。
std::optional<NeighborGiftPreference> lookup_neighbor_gift_preference(std::string_view neighbor_name);

// 根据单个物品标题（L1 模型规范名或卡片标题）综合「用户自选 > 友邻最爱 > 友邻喜爱标签 > 安全中立」评分，
// 并对命中该友邻忌口/讨厌标签的物品返回 tier=-1（硬跳过）；传入 bank 时启用别名感知匹配。
GiftCardScore score_gift_item_for_neighbor(std::string_view neighbor_name,
                                           std::string_view title,
                                           const std::vector<std::string>& user_preferred_items,
                                           bool prefer_favorite,
                                           const BackpackPrototypeBank* bank = nullptr);

// 根据赠礼界面中间物品卡片的 OCR 文本，综合「用户自选 > 友邻最爱 > 友邻喜爱标签 > 安全中立」评分，
// 并对命中该友邻忌口/讨厌标签的物品返回 tier=-1（硬跳过）。
GiftCardScore score_gift_card_for_neighbor(std::string_view neighbor_name,
                                           const std::vector<OcrHit>& card_hits,
                                           const std::vector<std::string>& user_preferred_items,
                                           bool prefer_favorite);

// 根据地图右侧面板画面与 OCR 命中，判定：
// 1. 是否为拥有亲密度/每日闲聊/每日送礼的友邻（自动剔除格连/莫白/墨尔斯/艾莎莎尼/鹊可等功能 NPC）；
// 2. 「每日闲聊」与「每日送礼」是否已完成（已完成表现为灰化文字 + 左侧图标叠加黄色 ✓ 钩）；
// 3. 当前按钮是「寻找」还是「取消寻找」及按钮中心坐标。
NeighborMapStatus inspect_neighbor_map_panel(const ImageView& frame_bgr,
                                             const CoordMapper& mapper,
                                             const std::vector<OcrHit>& panel_hits) noexcept;

// 判断对话选项文本是否为进入赠礼界面的入口（「想送你礼物」「这礼物，请收下！」「送礼」「赠礼」等）。
bool is_gift_entry_choice(std::string_view text);

// 判断交互胶囊是否为进入房屋提示（「进入云果的家」「进入伊佐奇的家」等，可按目标友邻名过滤）。
bool is_house_entry_prompt(std::string_view text, std::string_view target_name = {});

// 判断交互胶囊是否为室内离开/出门提示（「出门」「离开」等）。
bool is_house_exit_prompt(std::string_view text);

// 根据顶栏右上角 HUD OCR 命中判定当前是否处于室内场景：
// 实机 720p 标定：室外含「络米足迹」(x≈1104) 且「活动中心」x≈857；
// 进入室内后「络米足迹」消失，顶栏右移 ~84px（「活动中心」x≈941、「星海唤舟」x≈1021、「星湾」x≈1121）。
bool is_indoor_hud_hits(const std::vector<OcrHit>& top_hud_hits, const CoordMapper& mapper) noexcept;

// 在室内画面中视觉定位黑色出口门洞中心 X 像素坐标（用于镜头旋转后自动寻门走出屋子）。
std::optional<int> detect_black_exit_door_center_x(const ImageView& frame_bgr,
                                                   const CoordMapper& mapper) noexcept;

// PR #1887：赠礼网格翻页预算、单品类/全量超时与总时长护栏常量。
inline constexpr int kMaxGiftGridPages = 3;
inline constexpr int kBudgetFilterScrolls = 5;
inline constexpr int kBudgetAllScrolls = 30;
inline constexpr double kBudgetItemTimeoutS = 12.0;
inline constexpr double kBudgetAllTimeoutS = 45.0;
inline constexpr double kGiftBaseTimeoutS = 60.0;

// 赠礼页签内的子分类筛选范围：
// - All：未筛选「全部」视图（扩展模式下最多 30 次下滑 / 31 页，单品类 45s 超时）；
// - Subcategory：具体子分类视图（扩展模式下最多 5 次下滑 / 6 页，单品类 12s 超时）。
enum class GiftGridFilterScope {
    All,
    Subcategory,
};

// 赠礼翻页预算模式：
// - Standard：常规 3 页（2 次下滑）扫描，总时长上限 60s；
// - ExtendedBudget：启用 PR #1887 扩展/家具扫描预算，总时长上限扩展至 105s（60s + 45s）。
enum class GiftScrollBudgetMode {
    Standard,
    ExtendedBudget,
};

struct GiftScrollBudget {
    int scroll_limit = kMaxGiftGridPages - 1;
    double item_timeout_s = kGiftBaseTimeoutS;
    double total_timeout_s = kGiftBaseTimeoutS;
};

// PR #1887 赠礼网格单页签翻页状态机（纯逻辑，供执行循环与单元测试共用）：
// 维护剩余翻页配额、page==1 底行排满且停滞时的唯一偏移重试扣减，以及单品类/总时长截止线收敛。
struct GiftGridScrollState {
    int scroll_limit = kMaxGiftGridPages - 1;
    int remaining_scrolls = kMaxGiftGridPages - 1;
    int page = 0;
    bool stagnant_retry_used = false;
    double item_deadline_s = kGiftBaseTimeoutS;
    double total_deadline_s = kGiftBaseTimeoutS;

    static GiftGridScrollState start(const GiftScrollBudget& budget,
                                     double now_s,
                                     double total_deadline_s) noexcept;

    double effective_deadline_s() const noexcept;
    bool is_expired(double now_s) const noexcept;
    bool can_scan_current_page(double now_s) const noexcept;
    bool try_consume_stagnant_page1_retry(bool grid_is_full, double now_s) noexcept;
    bool try_consume_next_scroll(double now_s) noexcept;
};

// 按配置分类与友邻偏好构建赠礼页签遍历顺序：
// 显式指定单分类时仅扫描对应页签；Auto 模式优先遍历友邻偏好页签，并按顺序纳入家具、服装、其他全 6 页签。
std::vector<DailyNeighborGiftCategory> build_gift_tab_order(std::string_view neighbor_name,
                                                            DailyNeighborGiftCategory cat);

// 判定指定赠礼页签是否属于需要启用 PR #1887 扩展翻页预算的分类（家具/服装/其他）。
bool is_extended_gift_scroll_tab(DailyNeighborGiftCategory cat) noexcept;

// 按页签、子分类筛选范围与预算模式计算 PR #1887 翻页次数上限、单品类超时与总时长上限。
GiftScrollBudget compute_gift_scroll_budget(DailyNeighborGiftCategory tab,
                                            GiftGridFilterScope filter,
                                            GiftScrollBudgetMode mode) noexcept;

// 实机 1280x720 标定的赠礼界面 4×4 弧形背包网格中心坐标（row∈[0,3], col∈[0,3]）。
Point gift_grid_slot_center_720(int row_0based, int col_0based) noexcept;

// 实机 1280x720 标定的赠礼界面右侧竖排 6 分类页签中心坐标。
Point gift_category_tab_center_720(DailyNeighborGiftCategory cat) noexcept;

// 检测当前是否处于「赠礼：<友邻名>」界面（仅检查左上角标题与喜好清单 ROI，避免全屏提示条误判）。
bool is_gift_screen_open(TaskContext& ctx, const ImageView& frame_bgr);

// 执行「每日送礼」完整流程（优先使用共享 L1 背包物品识别器单批扫格直达目标格位并硬拦截炫彩/非白名单金品，
// 对 Uncertain/未加载/熔断无缝回退原逐格点击 + OCR 确认）。
bool execute_neighbor_daily_gift(TaskContext& ctx,
                                 std::string_view target_name,
                                 const DailyNeighborConfig& cfg,
                                 const std::vector<OcrHit>& submenu_hits,
                                 const BackpackItemRecognizer* recognizer_override = nullptr);

// 执行「每日友邻」全流程：清弹窗确认主世界（若身在屋内先自动出门）-> 打开手机/地图 ->
// 扫描底部友邻栏与黄钩完成态 -> 标记寻找并结合地图/信标寻路接近（支持进入友邻房屋、屋内追踪与出门）->
// 严格按一级菜单「找你有点事」进入二级菜单执行「每日闲聊」与喜好优先「每日送礼」-> 退回主世界。
DailyNeighborResult run_daily_neighbor(TaskContext& ctx, const DailyNeighborConfig& cfg);

} // namespace petit
