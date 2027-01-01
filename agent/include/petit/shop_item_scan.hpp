#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/shop_craft.hpp"
#include "petit/tasks.hpp"

namespace petit {

// ============================================================================
// 格连商店物品只读识别任务（PetitShopItemScan / maapetit.shop_item_scan）
//   - 仅做本地只读 OCR + 视觉售罄检测，绝不点击任何购买 / 出售 / 付费按钮；
//   - 绝不在 C++ 层发起任何静默联网请求，扫描结果通过 @@PETIT:METRIC@@ 结构化事件
//     (event/phase = "shop_item_scan_result") 上报给 Android 侧本地对照与聚合站草稿。
// ============================================================================

inline constexpr std::string_view kShopItemScanEventName = "shop_item_scan_result";
inline constexpr int kShopItemScanSchemaVersion = 1;

struct ShopScannedItem {
    std::string name;
    ShopTab tab = ShopTab::All;
    std::optional<int> price;
    bool sold_out = false;
};

struct ShopItemScanConfig {
    // 需扫描的页签；为空或包含 ShopTab::All 时默认扫描「服饰家居 / 缤纷园艺 / 杂货小物」三页签。
    std::vector<ShopTab> tabs;
    // 扫描完成后是否写入本地聚合站发布草稿（仅随结构化事件透传给宿主，绝不静默联网上传）。
    bool auto_publish_draft = true;
    // 单页签最大翻页次数上限（防无限滚动死循环）。
    int max_scroll_steps_per_tab = 6;
    // 单次扫描最大去重商品数上限（超出即标记 truncated 并安全收口）。
    int max_items = 120;
    // 切换页签与翻页后的界面稳定等待（秒）。
    double tab_settle_s = 0.55;
    double scroll_settle_s = 0.45;
    // 可选覆盖 day_key（仅离线单测注入确定性日期；为空时按 UTC+8 06:00 商店窗口计算）。
    std::string day_key_override;

    [[nodiscard]] static ShopItemScanConfig from_json(std::string_view json_text);
};

struct ShopItemScanResult {
    bool ok = false;
    bool stopped = false;
    bool truncated = false;
    bool auto_publish_draft = true;
    std::string day_key;
    std::vector<ShopTab> tabs_scanned;
    std::vector<ShopScannedItem> items;
    std::string stop_reason;
    std::string message;
};

// 按聚合站商店窗口规则（每天 UTC+8 06:00 重置，06:00 前归属前一天）将 Unix 秒转为 "YYYY-MM-DD"。
[[nodiscard]] std::string compute_shop_day_key(std::int64_t epoch_sec) noexcept;

// 解析当前系统时间对应的商店窗口 day_key（UTC+8 06:00 边界）。
[[nodiscard]] std::string current_shop_day_key();

// 清洗并校验商店商品候选名称：剔除纯数字/价格/库存/售罄/界面提示词与过长噪声；
// 1 字短名仅放行已知基础食材（「肉」「蛋」「奶」），防止单字 OCR 噪点误入。
[[nodiscard]] std::string sanitize_shop_scan_item_name(std::string_view raw);
[[nodiscard]] bool is_valid_shop_scan_item_name(std::string_view raw,
                                                const ShopProfile* profile = nullptr);

// 判断当前 OCR 文本集合是否指示格连出售页（严禁在出售页执行扫描或盲点）。
[[nodiscard]] bool is_shop_sell_page_hits(const std::vector<OcrHit>& header_hits,
                                          const std::vector<OcrHit>& body_hits);

// 从单页 720p 商店卡片网格 OCR 与帧图像中解析可见商品（名称、价格与文本/视觉售罄态）。
[[nodiscard]] std::vector<ShopScannedItem> parse_shop_grid_items_from_ocr(
    const ImageView& frame_bgr,
    const std::vector<OcrHit>& grid_ocr_hits,
    ShopTab tab,
    const CoordMapper& mapper,
    const ShopProfile* profile = nullptr);

// 从可选的左侧商品详情栏 OCR 中解析高亮商品（仅当命中明确详情锚点词时提取，避免误采 NPC 台词）。
[[nodiscard]] std::optional<ShopScannedItem> parse_shop_detail_pane_from_ocr(
    const std::vector<OcrHit>& detail_ocr_hits,
    ShopTab tab,
    const ShopProfile* profile = nullptr);

// 过滤同页签内因边缘截断产生的短前缀残名（>=3 码点且价格无冲突）并按 (tab, normalized_name) 去重合并。
[[nodiscard]] std::vector<ShopScannedItem> finalize_shop_scanned_items(
    const std::vector<ShopScannedItem>& raw_items);

// 构建标准结构化事件 JSON（event/phase = "shop_item_scan_result", schema_version = 1）。
[[nodiscard]] JsonValue build_shop_item_scan_event_json(const ShopItemScanResult& result);

// 通过既有 @@PETIT:METRIC@@ 协议通道发射结构化扫描事件（零静默联网、零隐私明文）。
void emit_shop_item_scan_event(TaskContext& ctx, const ShopItemScanResult& result);

// 执行格连商店商品只读扫描主流程。
[[nodiscard]] ShopItemScanResult run_shop_item_scan(TaskContext& ctx,
                                                    const ShopItemScanConfig& cfg);

} // namespace petit
