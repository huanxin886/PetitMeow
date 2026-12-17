#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "petit/tasks.hpp"

namespace petit {

/// 扩展日常子任务配置（全部默认关闭，仅在开发者分组显式开启后生效）。
struct ExtendedDailyConfig {
    bool star_anchor_enabled = false;
    int star_anchor_limit = 0;         ///< 每日星锚购买上限（0 表示不购买，范围 0..10）
    bool yunguo_commission_enabled = false;
    int yunguo_max_orders = 2;         ///< 云果委托单次最多提交订单数（1..5）
    bool crop_market_enabled = false;
    int crop_market_min_ratio = 150;   ///< 作物行情最低溢价百分比（100..500，默认 150%）
    bool photo_78_enabled = false;
    int photo_78_browse_count = 5;     ///< 七八照相/小角落单次浏览次数（1..20）
    bool rebel_stone_enabled = false;  ///< 反叛石每日收集
    bool npc_gift_enabled = false;     ///< NPC 社交赠礼
    bool luca_tree_enabled = false;    ///< 露卡树每日互动
    bool skip_completed_today = true;  ///< 今日已完成则跳过

    static ExtendedDailyConfig from_json(std::string_view json);
    [[nodiscard]] bool any_enabled() const noexcept;
};

/// 作物行情报价对比条目。
struct CropMarketQuote {
    std::string crop_name;
    int base_price = 0;
    int market_price = 0;
};

/// 扩展日常执行汇总。
struct ExtendedDailyResult {
    bool ok = true;
    int subtasks_planned = 0;
    int subtasks_executed = 0;
    int subtasks_skipped = 0;
    std::vector<std::string> executed_ids;
    std::string message;
};

/// 计算行情溢价百分比（向下取整）；基准价 <= 0 时返回 0。
[[nodiscard]] int compute_crop_price_ratio_pct(int base_price, int market_price) noexcept;

/// 判断当前报价是否达到出售阈值（要求 base_price > 0 且溢价 >= min_ratio_pct）。
[[nodiscard]] bool should_sell_crop(const CropMarketQuote& quote, int min_ratio_pct) noexcept;

/// 结合今日已购数量与每日硬上限计算本次允许购买的星锚数。
[[nodiscard]] int clamp_star_anchor_buy_count(int requested_limit,
                                              int owned_today,
                                              int max_daily_cap = 3) noexcept;

/// 解析当前配置下已启用的扩展日常子任务 ID 列表（按固定安全执行顺序）。
[[nodiscard]] std::vector<std::string> resolve_enabled_subtasks(const ExtendedDailyConfig& cfg);

/// 执行扩展日常子任务编排（全部子任务默认关闭，未开启时直接安全返回）。
ExtendedDailyResult run_extended_daily(TaskContext& ctx, const ExtendedDailyConfig& cfg);

} // namespace petit
