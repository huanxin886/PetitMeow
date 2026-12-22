#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coastal/tongs_catch_detector.hpp"
#include "petit/common/runtime/error.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/perception/frame_perception.hpp"
#include "petit/perception/lexicon/ui_lexicon.hpp"
#include "petit/resource_resolver.hpp"
#include "petit/services/guard_policy.hpp"
#include "petit/types.hpp"

namespace petit::services {

// 统一工具枚举：覆盖现役工具并预留 Custom 供表驱动扩展（无需新增业务分支）。
enum class ToolKind : std::uint8_t {
    None = 0,
    FishingRod,
    Axe,
    BugNet,
    Tongs,
    WateringCan,
    Shovel,
    Custom,
};

[[nodiscard]] constexpr std::string_view tool_kind_to_string(ToolKind kind) noexcept {
    switch (kind) {
    case ToolKind::None: return "none";
    case ToolKind::FishingRod: return "fishing_rod";
    case ToolKind::Axe: return "axe";
    case ToolKind::BugNet: return "bug_net";
    case ToolKind::Tongs: return "tongs";
    case ToolKind::WateringCan: return "watering_can";
    case ToolKind::Shovel: return "shovel";
    case ToolKind::Custom: return "custom";
    }
    return "none";
}

[[nodiscard]] std::optional<ToolKind> parse_tool_kind(std::string_view text) noexcept;

// 表驱动工具轮盘规格：后续接入新工具只需通过 register_tool_spec 补表项，无需复制轮盘代码。
struct ToolWheelSpec {
    ToolKind kind = ToolKind::None;
    std::string id;                                 // 唯一键（内置如 "fishing_rod"，Custom 可任意命名）
    std::string display_name;                       // 中文展示名（用于运行日志）
    std::vector<std::string> ocr_keywords;          // 轮盘槽位 OCR 关键词表
    std::string fallback_point_slot;                // CoordMapper 回退坐标槽位名（如 "wheel_rod"）
    std::optional<PointSpec> fallback_point_spec;   // 可选显式锚点回退规范（免改 CoordMapper 默认表）
    std::string template_key;                       // 可选模板相对路径键（如 "fishing/rod_action_icon.png"）
    double hold_duration_s = 0.65;                  // 长按 tool_wheel 展开微弧工具栏时长
    double expand_settle_s = 0.45;                  // 展开后等待稳定时长
    double expand_diff_threshold = 18.0;            // 右侧工具胶囊区灰度帧差门槛（防误触「星湾」）
    double post_click_equip_settle_s = 0.75;        // 装备点击后稳定等待时长
    double post_click_stow_settle_s = 0.35;         // 收起点击后稳定等待时长
    int max_attempts = 2;                           // 最大展开尝试次数
    bool verify_after_equip = false;                // 装备后是否额外抓帧强复核
    bool verify_after_stow = true;                  // 收起后是否额外抓帧确认已脱手
    int post_click_verify_polls = 1;                // 点击后强复核最大抓帧轮次（斧头默认 2 次）
    double post_click_verify_interval_s = 0.40;     // 点击后多次强复核之间的等待间隔
    std::vector<double> equip_debounce_delays_s;    // 装备前短间隔防抖复核延迟（钓竿 {0.16, 0.20}，斧头 {0.15, 0.15}）
    // 可选只读装备状态探针（优先于内建探针，供 Custom 新工具完整参与已装备跳过与收起复核）。
    std::function<bool(const ServiceContext&, perception::FramePerception&)> custom_equipped_probe;
};

// 单轨赶海夹子/捕虫网黄标检测命中结果。
struct YellowCatchDetection {
    ToolKind tool = ToolKind::None;
    Point center{};
    Rect candidate_box{};
    double score = 0.0;
    double matched_scale = 1.0;

    [[nodiscard]] bool valid() const noexcept {
        return tool == ToolKind::Tongs || tool == ToolKind::BugNet;
    }
};

// 同帧共享黄标候选框的合并检测结果（夹子与捕虫网共享单次 HSV 候选提取）。
struct YellowCatchFrameResult {
    std::vector<Rect> shared_candidates;
    std::optional<YellowCatchDetection> tongs;
    std::optional<YellowCatchDetection> bug_net;
};

// 工具耐久损坏 / 无鱼饵统一停机问题类型。
enum class ToolHealthIssue : std::uint8_t {
    None = 0,
    ToolBroken,
    BaitExhausted,
};

// 工具耐久与鱼饵只读评估结果（走 ui_lexicon 单一真源，携带强类型 ErrorCode）。
struct ToolHealthVerdict {
    ToolHealthIssue issue = ToolHealthIssue::None;
    ErrorCode error_code = ErrorCode::None;
    std::string matched_text;
    std::string reason;

    [[nodiscard]] bool should_stop() const noexcept {
        return issue != ToolHealthIssue::None;
    }
};

// 工具切换执行状态枚举。
enum class ToolSwitchStatus : std::uint8_t {
    AlreadyInDesiredState = 0, // 已处于目标装备态（含防抖复核命中），零触控
    Switched,                  // 展开轮盘并成功完成装/收切换
    PolicyDenied,              // policy.can_open_tool_wheel() == false（如砍树严禁开轮盘）
    WheelExpandUnconfirmed,    // 长按后帧差 < 阈值且 OCR 未识出目标，拒绝盲点防误触「星湾」
    TouchInjectFailed,         // 轮盘展开或工具槽位触控注入失败
    PostCheckUnconfirmed,      // 点击后未能确认到达目标状态
    SpecNotFound,              // 未找到对应工具表项
    MissingDependency,         // 缺少必要上下文依赖（mapper/touch/clock/capture_frame）
    CaptureFailed,             // 抓帧失败
    Stopped,                   // 收到外部停止信号
};

// 工具切换执行结果值对象。
struct ToolSwitchResult {
    ToolKind kind = ToolKind::None;
    std::string spec_id;
    bool want_equipped = true;
    bool equipped_after = false;
    ToolSwitchStatus status = ToolSwitchStatus::MissingDependency;
    ErrorCode error_code = ErrorCode::None;
    int attempts = 0;
    bool wheel_opened = false;
    bool used_ocr_hit = false;
    double last_expand_diff = 0.0;
    std::string message;

    [[nodiscard]] bool ok() const noexcept {
        return status == ToolSwitchStatus::AlreadyInDesiredState ||
               status == ToolSwitchStatus::Switched;
    }
};

// L2 统一工具识别与管理服务（零反向依赖 tasks.hpp / task_internal.hpp）：
// 1. 纯只读探测写入 FramePerception::ToolPerception，消除同帧重复探测与夹子/捕虫网双轨 HSV 重算；
// 2. 合并钓竿装备/收起重复逻辑为表驱动统一轮盘执行器，严格遵守 GuardPolicy::allow_tool_wheel；
// 3. 收编斧头只读探测（绝不触控）及工具耐久/无饵停机判定。
class ToolService {
public:
    static constexpr double kRodCcThreshold = 0.62;

    ToolService();

    // ---- 表驱动工具规格注册与查询（仅限初始化期单线程注册，运行期只读保证借用指针稳定） ----
    void register_tool_spec(ToolWheelSpec spec);
    [[nodiscard]] const ToolWheelSpec* find_spec(ToolKind kind, std::string_view custom_id = {}) const noexcept;
    [[nodiscard]] const ToolWheelSpec* find_spec_by_id(std::string_view id) const noexcept;
    [[nodiscard]] const std::vector<ToolWheelSpec>& specs() const noexcept { return specs_; }

    // ---- 可选内建模板加载（支持独立于外部探针直接运行） ----
    [[nodiscard]] Result<bool> load_templates(const ResourceResolver& resolver);
    [[nodiscard]] Result<bool> load_catch_templates(const ResourceResolver& resolver);
    void set_rod_template(const Image& img, double tpl_scale = 1.0);
    void set_tongs_template(const Image& bgra);
    void set_bug_net_template(const Image& bgra);

    // ---- 纯只读探测（同帧结果同步写入 FramePerception::ToolPerception 防止重算） ----

    // 统一钓竿 HUD 模板匹配评分（0.5x 粗筛 + 边界带全分辨率精校 + ±32px 扩窗 + 6 尺度兜底，供 L3 fishing_hud_probe 复用）。
    [[nodiscard]] static double match_rod_template_score(const ImageView& frame,
                                                         const ImageView& rod_gray,
                                                         double rod_tpl_scale,
                                                         const CoordMapper& mapper);
    [[nodiscard]] double match_rod_template_score(const ImageView& frame, const CoordMapper& mapper) const;

    // 探测当前帧是否已装备钓竿（优先使用 ctx.is_rod_equipped，否则回退内建 rod_action_icon 模板）。
    [[nodiscard]] bool probe_rod_equipped(const ServiceContext& ctx, perception::FramePerception& fp);

    // 纯只读确认主动作钮是否已就绪斧头（完整合并 axe_probe 能力含双段斧头与暗树冠圆环特征，绝不触控；OCR 走 FramePerception 缓存）。
    [[nodiscard]] bool probe_axe_ready(const ServiceContext& ctx, perception::FramePerception& fp);

    // 提取同帧共享半分辨率 HSV 黄色候选框（夹子与捕虫网单轨复用，同帧最多计算 1 次）。
    [[nodiscard]] const std::vector<Rect>& extract_yellow_candidates(const ServiceContext& ctx,
                                                                     perception::FramePerception& fp);

    // 单轨探测赶海夹子（ToolKind::Tongs）或捕虫网（ToolKind::BugNet）黄标（同帧共享候选框并缓存命中）。
    [[nodiscard]] std::optional<YellowCatchDetection> detect_yellow_catch(const ServiceContext& ctx,
                                                                          perception::FramePerception& fp,
                                                                          ToolKind kind);

    // 同帧一次性评估夹子与捕虫网，保证 HSV 预筛仅执行 1 次并同步写入 FramePerception::ToolPerception。
    [[nodiscard]] YellowCatchFrameResult detect_tongs_and_bug_net(const ServiceContext& ctx,
                                                                  perception::FramePerception& fp,
                                                                  bool check_tongs = true,
                                                                  bool check_bug_net = true);

    // 基于 ui_lexicon 的工具耐久损坏 / 无鱼饵纯文本停机判定。
    [[nodiscard]] ToolHealthVerdict evaluate_tool_health_texts(
        const std::vector<std::string>& texts,
        const perception::UiLexicon& lexicon = perception::default_ui_lexicon()) const;

    // 基于 FramePerception ROI OCR 缓存的工具耐久 / 无鱼饵只读停机探测（默认扫描 center_toast）。
    [[nodiscard]] ToolHealthVerdict probe_tool_health(const ServiceContext& ctx,
                                                      perception::FramePerception& fp,
                                                      const std::optional<Rect>& custom_roi = std::nullopt);

    // 便捷 Result<void> 守卫封装：正常返回 success()，耐久损坏/无饵返回对应 ErrorCode 失败。
    [[nodiscard]] Result<void> check_tool_health(const ServiceContext& ctx,
                                                 perception::FramePerception& fp,
                                                 const std::optional<Rect>& custom_roi = std::nullopt);

    // ---- 受 GuardPolicy 约束的统一表驱动工具切换执行器 ----

    [[nodiscard]] ToolSwitchResult set_tool_equipped(ServiceContext& ctx,
                                                     perception::FramePerception& fp,
                                                     ToolKind kind,
                                                     bool want_equipped,
                                                     const GuardPolicy& policy,
                                                     std::string_view custom_id = {},
                                                     Image* out_final_frame = nullptr);

    [[nodiscard]] ToolSwitchResult set_tool_equipped(ServiceContext& ctx,
                                                     perception::FramePerception& fp,
                                                     const ToolWheelSpec& spec,
                                                     bool want_equipped,
                                                     const GuardPolicy& policy,
                                                     Image* out_final_frame = nullptr);

    // ---- 同帧缓存与诊断计数 ----
    void reset_cache() noexcept;
    void reset_diagnostics() noexcept;
    [[nodiscard]] std::uint64_t rod_probe_calls() const noexcept { return rod_probe_calls_; }
    [[nodiscard]] std::uint64_t axe_probe_calls() const noexcept { return axe_probe_calls_; }
    [[nodiscard]] std::uint64_t yellow_candidate_extract_calls() const noexcept {
        return yellow_candidate_extract_calls_;
    }

private:
    struct FrameToolCache {
        perception::FramePerception::FrameKey key{};
        bool valid = false;

        bool rod_computed = false;
        bool rod_equipped = false;
        double rod_score = 0.0;

        bool axe_computed = false;
        bool axe_ready = false;

        bool yellow_candidates_computed = false;
        std::vector<Rect> yellow_candidates;

        bool tongs_computed = false;
        std::optional<YellowCatchDetection> tongs_hit;

        bool bug_net_computed = false;
        std::optional<YellowCatchDetection> bug_hit;

        bool catch_slot_updated = false;
        double best_catch_score = 0.0;
        Point best_catch_pt{};
    };

    void init_builtin_specs();
    void ensure_frame_cache(const perception::FramePerception& fp) noexcept;
    void sync_tool_perception_slot(perception::FramePerception& fp);
    [[nodiscard]] bool evaluate_spec_equipped(const ServiceContext& ctx,
                                              perception::FramePerception& fp,
                                              const ToolWheelSpec& spec,
                                              bool& out_has_probe);
    [[nodiscard]] std::optional<YellowCatchDetection> detect_yellow_catch_with_candidates(
        const ServiceContext& ctx,
        perception::FramePerception& fp,
        ToolKind kind,
        const std::vector<Rect>& candidates);

    std::vector<ToolWheelSpec> specs_;
    Image rod_gray_;
    double rod_tpl_scale_ = 1.0;
    coastal::TongsCatchDetector internal_catch_detector_;

    FrameToolCache frame_cache_{};
    std::uint64_t rod_probe_calls_ = 0;
    std::uint64_t axe_probe_calls_ = 0;
    std::uint64_t yellow_candidate_extract_calls_ = 0;
};

} // namespace petit::services
