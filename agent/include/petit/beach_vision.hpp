#pragma once

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "petit/coastal_ai.hpp"
#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"
#include "petit/water_vision.hpp"

namespace petit {

// 赶海 15 类分层置信度门限与远距裁窗复核配置（严格对齐规格书表 3.1）。
struct BeachFilterOptions {
    float base_conf = BeachDetectorAI::kDefaultConf; // 默认 0.25
    bool rechase = false;                            // 0..3 小海鲜重追阶段降至 >= max(0.38, base)
    bool observe_mode = false;                       // 6 海螯虾正面 observe 校验提升至 >= max(0.35, base)
    float small_water_conf = 0.45f;                  // 0..3 水域内门槛
    float small_dry_sand_conf = 0.72f;               // 0..3 干沙滩门槛
    float small_rechase_conf = 0.38f;                // 0..3 重追门槛
    float shell_dry_sand_conf = 0.75f;               // 4 贝壳干沙滩门槛（防装饰假贝壳）
    float langoustine_observe_conf = 0.35f;          // 6 海螯虾正面 observe 门槛
    float lobster_crop_verified_conf = 0.40f;        // 7..9 远距螯龙虾 crop_det 复核门槛 max(full, crop) >= 0.40
    float reef_rock_conf = 0.45f;                    // 14 礁岩门槛
    int reef_erase_pad_px = 4;                       // 14 礁岩从 deep_ocean 掩膜外扩 4px 擦除
    double remote_lobster_dist_px_720 = 180.0;       // 距角色 > 180px@720p 或框宽 < 64px@720p 视为远距螯龙虾
    double remote_lobster_max_box_w_720 = 64.0;
    double lobster_warning_max_dist_px_720 = 280.0;  // 仅当 {6, 9} 警戒框距角色 <= 280px@720p 时触发停步等待
    int crop_verify_size = BeachDetectorAI::kDefaultCropSize; // 512x512
    bool force_crop_verify = false;
};

enum class BeachTargetTier {
    None = 0,
    SmallSeafood = 1,  // 0..4
    Langoustine = 2,   // 5..6
    ClawedLobster = 3, // 7..9
};

BeachTargetTier beach_target_tier(int class_id) noexcept;

struct BeachTargetPlan {
    bool used_onnx_detector = false;
    std::vector<BeachDetection> targets;        // 已过滤、远距复核并按优先级排序的可赶海目标
    std::vector<BeachDetection> reef_rocks;     // 已触发擦除的 class 14 礁岩列表
    int reef_rocks_erased = 0;
    bool has_lobster_warning = false;           // 存在距角色 <=280px@720p 的 {6, 9} 警戒姿态龙虾/海螯虾（须停步等待解除再出钳）
    std::optional<BeachDetection> active_warning;
    double active_warning_dist_px_720 = 0.0;
    std::vector<BeachCollectible> lab_fallback; // 当赶海检测器未就绪时 100% 无缝回退现有 LAB 显著度候选
};

// 赶海 {6, 9} 警戒姿态有界停步等待守卫：
// 连续停等上限 <= max_wait_s（默认 4.5s），超时后进入 bypass_cooldown_s（默认 3.0s）短冷却跳过/绕离，
// 防止持续警戒框导致赶海循环永久站桩。
struct LobsterWarningPauseGuard {
    double max_wait_s = 4.5;
    double bypass_cooldown_s = 3.0;
    bool waiting = false;
    double wait_start_s = 0.0;
    double cooldown_until_s = -1e9;

    // 返回 true 表示本拍应继续停步等待；返回 false 表示无近距警戒、处于冷却绕离期或刚触发超时绕离。
    bool should_pause(double now_s, bool has_near_warning, bool* out_just_timed_out = nullptr) noexcept;
    void reset() noexcept;
};

// 将 class 14 (reef_rock, >= min_conf 且位于海/浅滩近邻) 映射至深海掩膜并外扩 pad_px (默认 4px) 擦除，
// 防止蓝色大礁石被误标为深海阻断通行。返回实际参与擦除的礁岩框数量。
int erase_reef_rocks_from_deep_ocean(const std::vector<BeachDetection>& raw_dets,
                                     int frame_w,
                                     int frame_h,
                                     Image& deep_ocean_mask_small,
                                     const ImageView& shoal_mask_small = {},
                                     float min_conf = 0.45f,
                                     int pad_px = 4,
                                     bool require_near_water = true,
                                     std::vector<BeachDetection>* out_used_reefs = nullptr);

// 对 CoastalSceneSegment 的 raw_deep_mask_small 与 ocean.mask_small 同步执行 class 14 礁岩 4px 擦除并重算海面占比。
int apply_reef_rock_erasure_to_scene(const std::vector<BeachDetection>& raw_dets,
                                     int frame_w,
                                     int frame_h,
                                     CoastalSceneSegment& scene,
                                     const CoordMapper* mapper = nullptr,
                                     float min_conf = 0.45f,
                                     int pad_px = 4,
                                     std::vector<BeachDetection>* out_used_reefs = nullptr);

// 纯 CPU 远距螯龙虾 (7..9) 裁窗二次复核：取 max(full, crop) >= min_verified_conf (默认 0.40)，
// 并继承/传播举钳预警 class 9（拒绝低分假阳性）。
std::optional<BeachDetection> verify_clawed_lobster_with_crop_detections(
    const BeachDetection& full_det,
    const std::vector<BeachDetection>& crop_dets,
    double frame_s = 1.0,
    float min_verified_conf = 0.40f);

// 执行 15 类分层门槛、干沙滩抑制、远距螯龙虾裁窗复核、{6,9} 预警提取与优先级排序。
BeachTargetPlan filter_and_rank_beach_detections(const std::vector<BeachDetection>& raw_dets,
                                                 int frame_w,
                                                 int frame_h,
                                                 const ImageView& ocean_mask_small = {},
                                                 const ImageView& shoal_mask_small = {},
                                                 const ImageView& sand_mask_small = {},
                                                 const BeachFilterOptions& opts = {},
                                                 const ImageView& bgr_frame_for_crop = {},
                                                 const BeachDetectorAI* crop_det = nullptr);

// 赶海单帧完整入口：
// - 若 full_det 就绪：执行 15 类全图检测 -> class 14 礁岩 4px 擦除深海掩膜 -> 分层门控与远距 crop_det 复核；
// - 若 full_det 未就绪：100% 无缝回退现有 LAB detect_beach_collectibles。
BeachTargetPlan evaluate_beachcombing_frame(const ImageView& frame_bgr,
                                            CoastalSceneSegment& scene,
                                            const BeachDetectorAI* full_det,
                                            const BeachDetectorAI* crop_det = nullptr,
                                            const CoordMapper* mapper = nullptr,
                                            const BeachFilterOptions& opts = {});

// ---- #1631 赶海弹窗视觉初筛只读 OCR 复核与误报节流（纯 L1 只读、零触控） ----

// 「成为好友」全屏完成遮罩标题区与底部关闭提示区（对齐上游 1280x720 坐标 (386,309,508,104) 与 (365,550,550,148)）。
inline constexpr RoiSpec kBeachFriendshipTitleRoiSpec{Anchor::Center, -254.0, -51.0, 508.0, 104.0};
inline constexpr RoiSpec kBeachFriendshipPromptRoiSpec{Anchor::BottomCenter, -275.0, -170.0, 550.0, 148.0};

// 纯只读 ROI OCR 回调：严禁产生点击、按键或冷却状态修改。
using BeachReadOnlyOcrFn = std::function<std::vector<OcrHit>(const ImageView&, const Rect&)>;

// 只读 OCR 复核「成为好友」全屏遮罩（要求标题区与底部提示区同时命中，防止角色帽饰星标误判）。
[[nodiscard]] bool matches_friendship_completion_popup(const ImageView& frame_bgr,
                                                       const CoordMapper& mapper,
                                                       const BeachReadOnlyOcrFn& ocr_fn);

// 对 blocking_popup_cue 命中的视觉线索执行纯只读 OCR 复核：
// - 返回 true：确认为真实阻塞弹窗（含付费/退出等不可自动关闭的不安全弹窗）；
// - 返回 false：视觉初筛为误报（例如首次捕获特写中的角色金色帽饰星标）。
[[nodiscard]] bool confirm_beach_blocking_popup(const ImageView& frame_bgr,
                                                const CoordMapper& mapper,
                                                const BeachReadOnlyOcrFn& ocr_fn,
                                                std::optional<std::string_view> cue = std::nullopt);

struct BeachPopupCheckResult {
    bool blocked = false;
    bool ocr_invoked = false;
    bool throttled = false;
    std::string cue;
};

// 赶海遮挡弹窗复核与同类误报节流守卫：
// - 友邻来电胶囊直接判阻塞；
// - 其余视觉线索（好友完成星标/友邻摘要/功能引导按钮）经只读 OCR 复核，
//   同一误报线索在 false_positive_cooldown_s（默认 1.5s）内节流跳过重复 OCR，保证巡逻/追击帧率。
class BeachPopupBlockGuard {
public:
    static constexpr double kDefaultFalsePositiveCooldownS = 1.5;

    explicit BeachPopupBlockGuard(double false_positive_cooldown_s = kDefaultFalsePositiveCooldownS) noexcept;

    [[nodiscard]] BeachPopupCheckResult evaluate(
        const ImageView& frame_bgr,
        const CoordMapper& mapper,
        double now_s,
        const BeachReadOnlyOcrFn& ocr_fn,
        std::optional<std::string_view> visual_cue_override = std::nullopt);

    void reset() noexcept;

    [[nodiscard]] std::string_view last_false_positive_cue() const noexcept { return last_popup_cue_; }
    [[nodiscard]] double next_ocr_allowed_s() const noexcept { return next_popup_ocr_at_s_; }

private:
    double cooldown_s_ = kDefaultFalsePositiveCooldownS;
    std::string last_popup_cue_;
    double next_popup_ocr_at_s_ = -1e9;
};

} // namespace petit
