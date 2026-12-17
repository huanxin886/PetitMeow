#pragma once

#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/harvest_catalog.hpp"
#include "petit/image.hpp"
#include "petit/tasks.hpp"

namespace petit {

// 拾取提示 / Toast 物种 OCR 钩子配置（仅在拾取事件已触发时按需执行，空闲帧零开销）
struct HarvestToastOcrConfig {
    double min_ocr_score = 0.55;
    double dedup_window_s = 3.0;
    bool emit_unrecognized = true;
};

// 单次识别到的生物采集记录（命中目录时填充规范名/大类/稀有度；未命中保留 raw_text 供后续补词）
struct HarvestObservation {
    bool matched = false;
    std::string species_id;
    std::string canonical_name;
    std::string kind;    // "fish" | "shore" | "insect"
    std::string rarity;  // "gold" | "purple" | "normal"
    bool is_radiant = false;
    bool is_new = false;
    std::string raw_text;
    std::string source = "toast"; // "toast" | "dialogue" | "pickup_tag"
};

// 被动采集 Toast / 拾取标签 OCR 解析与去重上报器（对齐上游 #450）
class HarvestToastOcr {
public:
    explicit HarvestToastOcr(HarvestToastOcrConfig cfg = {});

    bool load_default_catalog(const ResourceResolver& resolver);
    void set_catalog(HarvestCatalog catalog);
    const HarvestCatalog& catalog() const { return catalog_; }

    // 左侧获得物品 Toast 叠层区域（1280x720 基准 (64, 326, 450, 128)，按左下安全区锚定缩放）
    static Rect toast_stack_roi(const CoordMapper& mapper);

    static bool is_radiant_text(std::string_view text);
    static bool is_new_catch_text(std::string_view text);

    // 解析一组 OCR 命中为生物采集记录；按行聚类优先匹配 317 物种目录
    std::optional<HarvestObservation> parse_ocr_hits(const std::vector<OcrHit>& hits,
                                                     std::string_view kind_hint = {},
                                                     std::string_view source = "toast") const;

    // 仅在拾取/捕获动作发生后调用：先复用拾取标签文本，必要时对左侧 Toast ROI 做一次按需 OCR 并去重上报
    std::optional<HarvestObservation> observe_pickup_result(TaskContext& ctx,
                                                            const ImageView& frame,
                                                            std::string_view pickup_tag_text = {},
                                                            std::string_view kind_hint = "shore",
                                                            std::string_view session_id = {});

    // 惰性截帧版本：若 pickup_tag_text 已直接命中目录，零截帧零 OCR；仅在未命中时按需触发一次 ctx.frames->capture()
    std::optional<HarvestObservation> observe_pickup_result_lazy(TaskContext& ctx,
                                                                 std::string_view pickup_tag_text = {},
                                                                 std::string_view kind_hint = "shore",
                                                                 std::string_view session_id = {});

    // 线程局部便捷入口：一行接入各拾取/捕虫/赶海钳任务（按需懒加载目录 + 惰性截帧 + 去重上报）
    static void observe_pickup_event(TaskContext& ctx,
                                     std::string_view pickup_tag_text = {},
                                     std::string_view kind_hint = "shore",
                                     std::string_view session_id = {});

    // 输出与 Kotlin HarvestStatsStore.onMetric 对齐的 @@PETIT:METRIC@@ JSON 行
    static void emit_harvest_metric(TaskContext& ctx,
                                    const HarvestObservation& obs,
                                    std::string_view session_id = {});

    void reset_dedup() { recent_seen_s_.clear(); }

private:
    bool is_duplicate_and_mark(const std::string& dedup_key, double now_s);

    HarvestToastOcrConfig cfg_{};
    HarvestCatalog catalog_{};
    bool catalog_attempted_ = false;
    std::unordered_map<std::string, double> recent_seen_s_;
};

} // namespace petit
