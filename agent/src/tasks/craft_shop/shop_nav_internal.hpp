#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/network_recovery.hpp"
#include "petit/shop_craft.hpp"

namespace petit::detail::shop {

// #1095 单次卡片位置缓存：仅在同一商品、<=0.35s、且局部卡片像素平均绝对差 <2.0 时命中，取出即销毁。
struct ShopCardCache {
    static constexpr double kMaxAgeS = 0.35;
    static constexpr double kMaxMeanAbsDiff = 2.0;

    std::string item_name;
    ShopCardHit card{};
    Image frame_snapshot;
    double captured_at_s = 0.0;
    bool valid = false;

    void store(std::string_view name, const ShopCardHit& hit, const Image& frame, double now_s);
    void clear();
    std::optional<ShopCardHit> take(std::string_view target_name,
                                    const ImageView& cur_frame,
                                    double now_s);
};

bool cancel_modal_if_safe(TaskContext& ctx,
                          const ImageView& frame,
                          NetworkReconnectGuard* guard = nullptr,
                          bool* out_net_aborted = nullptr,
                          NetworkRecoveryResult* out_net_res = nullptr);

bool is_reward_visible(TaskContext& ctx,
                       const ImageView& frame,
                       const ShopProfile* profile = nullptr);

bool has_shop_ui_visible(TaskContext& ctx,
                         const ImageView& frame,
                         std::vector<ShopTabDetection>* out_tabs = nullptr,
                         const ShopProfile* profile = nullptr);

// #932 自动寻路到格连室内商店并通过对话选项安全打开商店界面（严禁误点出售/送礼/聊天/离开）。
bool try_auto_navigate_to_shop(TaskContext& ctx,
                               const ShopBulkBuyConfig& cfg,
                               Image& cur_frame,
                               std::vector<ShopTabDetection>& visible_tabs,
                               NetworkReconnectGuard& net_guard,
                               std::string& fatal_abort,
                               ShopBulkBuyResult& res,
                               const ShopProfile* profile = nullptr);

// #1095 卡片缺失或瞬态变暗（售罄误判）时在当前视口复查最多 4 次，避免奖励动画刚关闭导致误跳过。
std::optional<ShopCardHit> recheck_item_card(TaskContext& ctx,
                                             std::string_view item_name,
                                             std::optional<ShopCardHit> initial_hit,
                                             Image& cur_frame,
                                             const ShopProfile* profile = nullptr);

// #1095 当弹窗静默关闭且未见「获得物品」结算画面时，只读复开弹窗用持有量增量核对成交（严禁补买）。
bool verify_missing_reward_by_inventory(TaskContext& ctx,
                                        std::string_view target_name,
                                        const ShopCardHit& card,
                                        std::optional<int> before_stock,
                                        int expected_delta,
                                        Image& cur_frame,
                                        NetworkReconnectGuard& net_guard,
                                        std::string& fatal_abort,
                                        ShopBulkBuyResult& res,
                                        const ShopProfile* profile = nullptr);

} // namespace petit::detail::shop
