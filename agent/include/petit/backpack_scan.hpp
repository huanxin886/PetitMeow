#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "petit/image.hpp"
#include "petit/json_lite.hpp"
#include "petit/perception/onnx/backpack_item_recognizer.hpp"
#include "petit/tasks.hpp"
#include "petit/types.hpp"

namespace petit {

// ============================================================================
// 6 页签背包扫描（对齐上游 PR #1606，720p 基准 + 右边缘锚定）
// ============================================================================

inline constexpr int kBagCellSize = 64;
inline constexpr int kBagTabX720 = 1222;
inline constexpr double kBagRowPitch = 68.8;
inline constexpr double kBagCurve = 2.03e-4;
inline constexpr double kBagSlant = -0.0123;
inline constexpr std::array<double, 4> kBagColumns = {919.1, 988.1, 1058.1, 1128.4};

inline constexpr int kBagGridLeft = 850;
inline constexpr int kBagGridRight = 1190;
inline constexpr int kBagGridTop = 45;
inline constexpr int kBagGridFoot = 80;

inline constexpr double kBagRestTop = 102.0;
inline constexpr double kBagRestFoot = 112.4;
inline constexpr double kBagRestDelta = 2.5;
inline constexpr double kBagFadesTop = 71.0;
inline constexpr double kBagFadesFoot = 98.0;
inline constexpr int kBagCutFoot = 88;
inline constexpr double kBagWholeTop = 96.0;
inline constexpr double kBagWholeFoot = 106.0;
inline constexpr int kBagDiscMin = 52;
inline constexpr int kBagDiscMax = 68;

inline constexpr std::array<int, 3> kBagPanelBgr = {205, 225, 230};
inline constexpr int kBagPanelDelta = 9;
inline constexpr double kBagStableDelta = 1.2;

inline constexpr double kBagSoftenSigma = 2.0;
inline constexpr double kBagSameCell = 12.0;
inline constexpr int kBagMinShared = 5;
inline constexpr double kBagMinAgree = 0.70;
inline constexpr int kBagUnderCursor = 2;
inline constexpr int kBagSpring = 2;

inline constexpr int kBagDragX720 = 1030;
inline constexpr int kBagDragRows = 4;
inline constexpr int kBagDragDownFromY = 520;
inline constexpr int kBagDragDownToY = 245; // 520 - round(68.8 * 4)
inline constexpr int kBagDragUpFromY = 220;
inline constexpr int kBagDragUpToY = 540;
inline constexpr double kBagDragOff = kBagRowPitch * 0.5;

inline constexpr Rect kBagShopRoi720 = {20, 0, 220, 65};
inline constexpr Rect kBagHeaderRoi720 = {840, 0, 270, 82};
inline constexpr Rect kBagFooterRoi720 = {840, 625, 360, 95};
inline constexpr Rect kBagCardRoi720 = {590, 200, 270, 78};
inline constexpr int kBagCardKindY720 = 245;

inline constexpr std::array<int, 3> kBagRingColorBgr = {226, 254, 254};
inline constexpr int kBagRingDelta = 14;
inline constexpr double kBagRingShownMin = 0.60;

inline constexpr int kBagEndRepeats = 3;
inline constexpr int kBagRestRepeats = 2;
inline constexpr int kBagMaxUnreadCards = 4;
inline constexpr int kBagMaxMoves = 120;

// 数字字模与色度门控常量（对齐上游 bag_numbers.py）
inline constexpr int kBagGlyphW = 9;
inline constexpr int kBagGlyphH = 13;
inline constexpr int kBagGlyphStrokeMax = 9;
inline constexpr double kBagDigitAreaLeft = 12.0;
inline constexpr double kBagDigitAreaRight = 26.5;
inline constexpr double kBagDigitAreaTop = 12.5;
inline constexpr double kBagDigitAreaBottom = 20.5;
inline constexpr double kBagDigitApart = 4.5;
inline constexpr double kBagDigitFaint = 0.50;
inline constexpr double kBagDigitLike = 0.65;
inline constexpr double kBagDigitClear = 0.75;
inline constexpr double kBagDigitPlain = 0.80;
inline constexpr double kBagDigitLead = 0.05;
inline constexpr double kBagStrokeRedMin = 10.0;
inline constexpr double kBagStrokeRedMax = 65.0;
inline constexpr double kBagOutlineGreenMin = -21.0;
inline constexpr double kBagOutlineGreenMax = 30.0;
inline constexpr int kBagNumberOcrBorder = 8;
inline constexpr Rect kBagNumberOcrLook1 = {50, 48, 23, 18};
inline constexpr Rect kBagNumberOcrLook2 = {48, 46, 27, 22};

// 生物三星定位常量（对齐上游 backpack.py）
inline constexpr std::array<std::pair<int, int>, 3> kBagCreatureStars = {{
    {-17, -23},
    {-23, -17},
    {-10, -26},
}};
inline constexpr int kBagMinStarPixels = 7;

struct BackpackTabSpec {
    std::string key;
    std::string title;
    int y_720 = 0;
    bool stacks = true;
    bool stars = false;
    std::vector<std::string> bpp_tabs;
};

// 返回按背包从上到下排列的 6 个权威页签规格。
[[nodiscard]] const std::vector<BackpackTabSpec>& backpack_tabs();

// 按英文 key（如 "clothing"）或游戏内标题（如 "服装"）查找页签规格。
[[nodiscard]] const BackpackTabSpec* find_backpack_tab(std::string_view key_or_title);

// 右边缘锚定坐标换算（720p 基准下 W - 1280 == 0，超宽屏自动贴右）。
[[nodiscard]] inline Rect bag_right_anchored_roi(const Rect& roi_720, int frame_w, int frame_h) noexcept {
    const Rect shifted{roi_720.x + (frame_w - 1280), roi_720.y, roi_720.w, roi_720.h};
    return shifted.clamped(frame_w, frame_h);
}

[[nodiscard]] inline Point bag_right_anchored_point(int x_720, int y_720, int frame_w, int frame_h) noexcept {
    const int x = std::clamp(x_720 + (frame_w - 1280), 0, std::max(0, frame_w - 1));
    const int y = std::clamp(y_720, 0, std::max(0, frame_h - 1));
    return Point{x, y};
}

// ---- 网格检测与翻页拼接（backpack_grid.cpp） ----

struct BagRow {
    double y = 0.0;
    std::map<int, Image> cells;   // column [0..3] -> 64x64 BGR24
    std::map<int, Point> centres; // column [0..3] -> 帧内中心坐标
};

enum class BagSamePlace : std::uint8_t {
    Different = 0, // 明确发生了翻页
    Uncertain = 1, // 可能仅因遮挡/同物品连排产生歧义（对齐 Python None）
    Same = 2,      // 列表静止在同一位置
};

struct BagMove {
    double by = 0.0;
    double off = 0.0;

    [[nodiscard]] BagMove operator+(const BagMove& other) const noexcept {
        return BagMove{by + other.by, off + other.off};
    }
    BagMove& operator+=(const BagMove& other) noexcept {
        by += other.by;
        off += other.off;
        return *this;
    }
    [[nodiscard]] BagMove unanswered() const noexcept {
        return BagMove{by * 0.5, std::abs(by) * 0.5 + off};
    }
    [[nodiscard]] bool cut_short(double went) const noexcept {
        return went < by - off;
    }
};

[[nodiscard]] double bag_column_x(int column, double y, int frame_h, int frame_w) noexcept;
[[nodiscard]] std::vector<BagRow> detect_bag_rows(const ImageView& frame_bgr);
[[nodiscard]] bool bag_rest_at_end(const std::vector<BagRow>& rows, int frame_h, bool top) noexcept;
[[nodiscard]] bool bag_ends_below(const std::vector<BagRow>& rows, const ImageView& frame_bgr);
[[nodiscard]] bool bag_stands_still(const ImageView& before_bgr, const ImageView& after_bgr);
[[nodiscard]] double bag_cell_difference(const ImageView& a_bgr, const ImageView& b_bgr);
[[nodiscard]] BagSamePlace bag_same_place(const std::vector<BagRow>& before, const std::vector<BagRow>& after);

class BagList {
public:
    BagList() = default;

    [[nodiscard]] bool add(const std::vector<BagRow>& page,
                           BagMove move = {},
                           std::string* err_out = nullptr);

    [[nodiscard]] std::optional<int> find_above(const std::vector<BagRow>& page,
                                                BagMove move = {},
                                                std::string* err_out = nullptr);

    [[nodiscard]] std::size_t cell_count() const noexcept;
    [[nodiscard]] std::size_t row_count() const noexcept { return rows_.size(); }
    [[nodiscard]] int top_row() const noexcept { return top_; }
    [[nodiscard]] double last_went() const noexcept { return went_; }
    [[nodiscard]] std::set<int> loose_rows() const;
    [[nodiscard]] const std::vector<Image>& views(int row, int col) const;
    [[nodiscard]] std::map<std::pair<int, int>, Image> cells() const;

private:
    bool alike_from(int first) const;
    std::vector<std::pair<double, int>> find_fits(const std::vector<BagRow>& page,
                                                  int first,
                                                  int end,
                                                  double moved,
                                                  std::string* err_out) const;

    std::vector<std::map<int, std::vector<Image>>> rows_;
    std::vector<BagRow> last_page_;
    int top_ = 0;
    std::set<int> open_;
    std::pair<int, int> last_loose_{0, 0}; // 半开区间 [begin, end)
    double went_ = 0.0;
};

// ---- 堆叠数字与生物星级检测（backpack_numbers.cpp） ----

struct BagDigit {
    double x = 0.0;
    double y = 0.0;
    char digit = '0';
    double score = 0.0;
    double lead = 0.0;

    [[nodiscard]] bool plain() const noexcept {
        return score >= kBagDigitPlain && lead >= kBagDigitLead;
    }
};

// 传入带 BORDER=8 扩展边的 80x80 图及 ROI，返回 (text, score)。
using BagNumberOcrFn = std::function<std::pair<std::string, double>(const ImageView&, const Rect&)>;

// 合法堆叠显示值：严格 1-2 位无前导零数字且 >= 2（单件物品不显示数字）。
[[nodiscard]] std::optional<int> parse_shown_bag_count(std::string_view text) noexcept;
[[nodiscard]] std::vector<BagDigit> detect_bag_digits(const ImageView& cell_bgr);
[[nodiscard]] std::optional<int> plain_bag_number(const ImageView& cell_bgr);
[[nodiscard]] std::optional<int> read_bag_number(const ImageView& cell_bgr, const BagNumberOcrFn& ocr_fn);

// PR #1939：严格多帧读数一致协议（对齐上游 shared/readings.py Agreement[T] / agreed）。
// 缺失读数（nullopt）不提供信息；任意两个不同的已知读数即判冲突并置未知（nullopt），严禁少数服从多数。
template <typename T>
struct ReadingAgreement {
    std::optional<T> initial;
    bool repeated = false;
    bool conflict = false;

    explicit ReadingAgreement(std::optional<T> first = std::nullopt) noexcept
        : initial(std::move(first)) {}

    void add(const std::optional<T>& reading) {
        repeated = true;
        if (!reading.has_value() || conflict) {
            return;
        }
        const auto cur = value();
        if (cur.has_value() && *cur != *reading) {
            conflict = true;
        } else {
            later_ = reading;
        }
    }

    [[nodiscard]] std::optional<T> value() const {
        if (conflict) {
            return std::nullopt;
        }
        return initial.has_value() ? initial : later_;
    }

private:
    std::optional<T> later_;
};

template <typename T>
[[nodiscard]] std::optional<T> agreed_reading(const std::vector<std::optional<T>>& readings) {
    if (readings.empty()) {
        return std::nullopt;
    }
    ReadingAgreement<T> acc(readings.front());
    for (std::size_t i = 1; i < readings.size(); ++i) {
        acc.add(readings[i]);
        if (acc.conflict) {
            break;
        }
    }
    return acc.value();
}

// 多视角堆叠数量严格一致融合（PR #1939）：任意两个冲突的 >1 读数严格置未知（nullopt，禁多数票）；
// 判 1 需 own==1 或 >=2 视角读到有效值且无 >1 读数。
[[nodiscard]] std::optional<int> vote_stack_count(std::optional<int> own,
                                                  const std::vector<std::optional<int>>& view_counts) noexcept;

// 生物奶油星标检测与选中亮环抑制（选中亮环覆盖 >=60% 时返回 0 表示不确定）。
[[nodiscard]] bool is_cream_star_pixel(std::uint8_t b, std::uint8_t g, std::uint8_t r) noexcept;
[[nodiscard]] int detect_creature_stars(const ImageView& cell_bgr);
// PR #1939：多视角生物星级严格一致融合（0 表遮挡/未读出；own 与所有视角间任意冲突均严格置 0 未知，禁多数票）。
[[nodiscard]] int vote_creature_stars(int own, const std::vector<int>& view_stars) noexcept;

// 辅助测试绘制：按与游戏一致的 9x13 字模与描边配色渲染堆叠数字到 64x64 格位。
void render_bag_number_glyph_for_test(Image& cell_bgr,
                                      int count,
                                      std::array<std::uint8_t, 3> stroke_bgr = {50, 60, 75},
                                      std::array<std::uint8_t, 3> outline_bgr = {215, 232, 236});

// ---- 共享图标组索引、卡片 OCR 归一化与任务主入口（task_backpack_scan.cpp） ----

class BackpackSharedIconIndex {
public:
    [[nodiscard]] bool load_from_json(std::string_view json_text);
    [[nodiscard]] bool load_from_resolver(const ResourceResolver* resolver);

    [[nodiscard]] bool is_shared_class(int class_index) const noexcept;
    [[nodiscard]] bool is_shared_item_id(int item_id) const noexcept;
    [[nodiscard]] bool is_shared_name(std::string_view name) const;
    [[nodiscard]] bool empty() const noexcept {
        return shared_class_ids_.empty() && shared_item_ids_.empty() && shared_names_.empty();
    }

    // 卡片名称反查目录条目（返回匹配到的 item_id 与规范名；若存在同名多条目且无唯一匹配返回 nullopt）。
    [[nodiscard]] std::optional<std::pair<int, std::string>> lookup_card_name(
        std::string_view ocr_text,
        const std::vector<std::string>& allowed_bpp_tabs) const;

private:
    struct ItemMeta {
        int id = 0;
        std::string name;
        std::string bpp_tab;
    };

    std::unordered_set<int> shared_class_ids_;
    std::unordered_set<int> shared_item_ids_;
    std::unordered_set<std::string> shared_names_;
    std::unordered_map<std::string, std::vector<ItemMeta>> norm_name_to_items_;
};

// 物品卡片名 OCR 归一化：繁简归一 + 去除空白 + MISREAD 错字映射（"国膨吡帯鬢茧漿菱鱂" -> "围嘭嘭带鬓萤浆萎鳉"）。
[[nodiscard]] std::string normalize_backpack_card_text(std::string_view raw);

// 格连商店出售页安全拦截门（检测 SHOP_ROI=(20,0,220,65) 是否含 "格连商店"）。
[[nodiscard]] bool is_glenn_shop_sell_page(TaskContext& ctx, const ImageView& frame_bgr);

// 检测背包面板是否打开（校验 HEADER_ROI 6 页签标题或 FOOTER_ROI 排序词，且优先排除格连商店）。
[[nodiscard]] bool is_backpack_panel_open(TaskContext& ctx,
                                          const ImageView& frame_bgr,
                                          bool* out_glenn_shop = nullptr);

struct BackpackScanConfig {
    std::string session;
    std::string account_key; // 可选调用方显式指定（哈希键或 "default"）；空时尝试从右下角 UID 解析
    std::vector<std::string> tabs; // 空表示全 6 页签；非空按背包顺序规范化去重
    int max_moves_per_tab = kBagMaxMoves;
    int end_repeats = kBagEndRepeats;
    int rest_repeats = kBagRestRepeats;
    int max_unread_cards = kBagMaxUnreadCards;
    bool enable_card_ocr_fallback = true;
    bool auto_open_backpack = false;
    double settle_interval_s = 0.12;
    int max_settle_polls = 10;

    [[nodiscard]] static BackpackScanConfig from_json(std::string_view json_text);
};

struct BackpackScannedItem {
    int id = 0;
    std::string name;
    std::optional<int> count;
    int stars = 0;
};

struct BackpackTabScanResult {
    std::string tab;
    int cells = 0;
    int unknown = 0;
    bool whole = false;
    bool from_top = false;
    bool to_end = false;
    std::vector<BackpackScannedItem> items;
};

struct BackpackScanResult {
    bool ok = false;
    bool stopped = false;
    bool shop_aborted = false;
    std::string account_key;
    std::vector<BackpackTabScanResult> tab_results;
    std::string stop_reason;
    std::string error_code;
    std::string message;
};

// 构造 phase="backpack_scan_sync" 结构化指标 JSON。
[[nodiscard]] JsonValue build_backpack_scan_sync_metric_json(std::string_view account_key,
                                                             const BackpackTabScanResult& tab_result);

// 执行 6 页签背包扫描任务。
[[nodiscard]] BackpackScanResult run_backpack_scan(
    TaskContext& ctx,
    const BackpackScanConfig& cfg,
    const BackpackItemRecognizer* recognizer_override = nullptr,
    const BackpackSharedIconIndex* shared_icons_override = nullptr);

// 动作分发薄封装（供 maa_agent_actions.cpp 直接绑定）。
bool execute_backpack_scan_action(TaskContext& ctx, std::string_view param_json);

} // namespace petit
