#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit {

// 25 类统一 HUD 与全工具图标类别（与 hud_icon_tiny_weights.inc 索引 0..24 严格一一对应）。
enum class HudIconClass : std::uint8_t {
    BgEmpty = 0,
    RodCastNormal = 1,
    RodBiteYellow = 2,
    RodReelWheel = 3,
    RodAimCharge = 4,
    RodAimRed = 5,
    TongsBtn = 6,
    AxeBtn = 7,
    NetBtn = 8,
    ShovelBtn = 9,
    WateringBtn = 10,
    TerrainBtn = 11,
    HandInteract = 12,
    SprintBtn = 13,
    JumpBtn = 14,
    WheelRodBadge = 15,
    TopPhone = 16,
    TopOnline = 17,
    TopBackpack = 18,
    TopPlanetBuild = 19,
    TopLuomiFootprint = 20,
    TopStarbay = 21,
    TopStarboat = 22,
    TopActivity = 23,
    UiCloseBtn = 24,
};

// 工具轮盘合法图标白名单：仅认可钓竿轮盘徽章、7 类工具与空手交互按钮，
// 拒收 RodAimRed / RodAimCharge / UiCloseBtn / Top* 等非工具轮杂类，防止石台/木桩背景误判为空闲工具轮。
[[nodiscard]] constexpr bool is_hud_tool_wheel_icon(HudIconClass c) noexcept {
    switch (c) {
    case HudIconClass::WheelRodBadge:
    case HudIconClass::TongsBtn:
    case HudIconClass::AxeBtn:
    case HudIconClass::NetBtn:
    case HudIconClass::ShovelBtn:
    case HudIconClass::WateringBtn:
    case HudIconClass::TerrainBtn:
    case HudIconClass::HandInteract:
        return true;
    default:
        return false;
    }
}

// 标准 HUD 采样槽位枚举（统一封装 720p 参考锚点与采样半径，避免调用方手写坐标）。
enum class HudIconSlot : std::uint8_t {
    CastButton = 0,     // 右下主动作圆钮 (cast_button, r=90)
    AimDisc = 1,        // 抛竿蓄力/红球大摇杆环 (cast_stick_center, r=156)
    ToolWheel = 2,      // 右侧工具切换圆钮 (tool_wheel, r=52)
    SprintButton = 3,   // 冲刺辅助小人圆钮 (sprint_button, r=52)
    JumpButton = 4,     // 金色双环跳跃按钮 (jump_button, r=64)
    TopPhone = 5,       // 左上手机图标 (TopLeft +61, +48, r=35)
    TopOnline = 6,      // 左上联机/家园图标 (TopLeft +143, +49, r=35)
    TopBackpack = 7,    // 右上第 1 位背包/关闭位 (TopRight -53, +49, r=35)
};

// 单槽位 25 类推理结果值对象（全栈分配，零堆开销）。
struct HudIconPrediction {
    static constexpr std::size_t kNumClasses = 25u;

    HudIconClass label = HudIconClass::BgEmpty;
    float confidence = 0.0f;
    std::array<float, kNumClasses> probs{};
    std::array<float, kNumClasses> logits{};

    [[nodiscard]] bool is(HudIconClass expected, float min_conf = 0.72f) const noexcept {
        return label == expected && confidence >= min_conf;
    }

    [[nodiscard]] float prob(HudIconClass cls) const noexcept {
        const auto idx = static_cast<std::size_t>(cls);
        return idx < kNumClasses ? probs[idx] : 0.0f;
    }
};

// 单帧钓鱼/工具 HUD 联合快照（同模型复跑 cast + tool_wheel + sprint 三槽位，< 0.45 ms）。
struct HudFishingSnapshot {
    bool valid = false;
    HudIconPrediction cast{};
    HudIconPrediction wheel{};
    HudIconPrediction sprint{};

    // 咬钩黄环高亮或长线收线轮盘（强正向活跃垂钓证据）。
    [[nodiscard]] bool is_active_bite_or_reel(float min_conf = 0.72f) const noexcept {
        return valid && (cast.is(HudIconClass::RodBiteYellow, min_conf) ||
                         cast.is(HudIconClass::RodReelWheel, min_conf));
    }

    // 抛竿等待咬钩态：主按钮仍显示白色弯竿，但工具轮盘与冲刺辅助键均已隐藏。
    [[nodiscard]] bool is_active_cast_waiting(float min_conf = 0.72f) const noexcept {
        if (!valid || !cast.is(HudIconClass::RodCastNormal, min_conf)) {
            return false;
        }
        return wheel.is(HudIconClass::BgEmpty, 0.65f) &&
               sprint.is(HudIconClass::BgEmpty, 0.65f);
    }

    // 任意活跃垂钓态（抛竿等咬 / 咬钩提竿 / 长线拉线）。
    [[nodiscard]] bool is_active_fishing(float min_conf = 0.72f) const noexcept {
        return is_active_bite_or_reel(min_conf) || is_active_cast_waiting(min_conf);
    }

    // 空闲持竿态：主按钮弯竿或轮盘钓竿徽章可见，且至少一个辅助键（合法工具轮图标/冲刺键）仍存在。
    [[nodiscard]] bool is_idle_rod_equipped(float min_conf = 0.72f) const noexcept {
        if (!valid) return false;
        const bool rod_present = cast.is(HudIconClass::RodCastNormal, min_conf) ||
                                 wheel.is(HudIconClass::WheelRodBadge, min_conf);
        if (!rod_present) return false;
        const bool aux_present =
            (is_hud_tool_wheel_icon(wheel.label) && wheel.confidence >= 0.65f) ||
            sprint.is(HudIconClass::SprintBtn, 0.65f);
        return aux_present;
    }

    // 主世界空闲态：合法工具轮盘图标或冲刺键明确存在，且未处于活跃咬钩/收线态。
    [[nodiscard]] bool is_idle_world_hud(float min_conf = 0.72f) const noexcept {
        if (!valid || is_active_bite_or_reel(min_conf)) return false;
        return (is_hud_tool_wheel_icon(wheel.label) && wheel.confidence >= min_conf) ||
               sprint.is(HudIconClass::SprintBtn, min_conf);
    }

    // 返回明确识别出的非钓竿工具（若明确识别为其他工具/空手，可用于瞬时否决钓竿误判）。
    [[nodiscard]] std::optional<HudIconClass> confident_non_rod_tool(float min_conf = 0.78f) const noexcept {
        if (!valid) return std::nullopt;
        auto is_non_rod = [](HudIconClass c) noexcept {
            return c == HudIconClass::TongsBtn || c == HudIconClass::AxeBtn ||
                   c == HudIconClass::NetBtn || c == HudIconClass::ShovelBtn ||
                   c == HudIconClass::WateringBtn || c == HudIconClass::TerrainBtn ||
                   c == HudIconClass::HandInteract;
        };
        if (cast.confidence >= min_conf && is_non_rod(cast.label)) return cast.label;
        if (wheel.confidence >= min_conf && is_non_rod(wheel.label)) return wheel.label;
        return std::nullopt;
    }
};

// 零 ORT 依赖、零堆分配、NEON/SSE2 加速的 25 类统一 HUD 与全工具极轻量分类器（32x32x3 RGB，~81 KB INT8）：
// - 架构：Conv3x3(3->24, s=2) -> Conv3x3(24->40) -> MaxPool2 -> Conv3x3(40->64) -> MaxPool2 -> Conv3x3(64->80) -> GAP -> Linear(80->25)；
// - 单模型覆盖钓鱼 5 状态、7 种工具及皮肤、空手、冲刺、跳跃、8 个常驻顶部图标与通用关闭 X 按钮；
// - 线程安全（权重首次调用 std::call_once 解包，中间激活复用 thread_local 栈缓冲）。
class HudIconTinyClassifier {
public:
    static constexpr std::size_t kNumClasses = HudIconPrediction::kNumClasses;
    static constexpr int kInputSize = 32;

    [[nodiscard]] static std::size_t static_weight_bytes() noexcept;
    [[nodiscard]] static std::string_view class_name(HudIconClass cls) noexcept;
    // 一次性预热静态只读反量化表（std::call_once，零堆分配），供 ModelRegistry 常驻初始化调用。
    static void warmup() noexcept;
    [[nodiscard]] static bool is_ready() noexcept { return true; }

    // 从已缩放到 32x32 的 RGB24 字节缓冲区直接执行 INT8 静态权重推理（供单测与数值对齐验证）。
    [[nodiscard]] static std::optional<HudIconPrediction> classify_rgb32(
        const std::uint8_t* rgb32) noexcept;

    // 从 BGR/BGRA 整帧中精确面积降采样指定 ROI 到 32x32 RGB 并分类（零堆分配）。
    [[nodiscard]] static std::optional<HudIconPrediction> classify_rect_bgr(
        const ImageView& bgr_frame,
        const Rect& roi) noexcept;

    // 计算标准 HUD 槽位在当前分辨率下的采样框（顶部栏遵循 min(W/1280, H/720) 缩放）。
    [[nodiscard]] static Rect slot_roi(const ImageView& bgr_frame,
                                       const CoordMapper& mapper,
                                       HudIconSlot slot) noexcept;

    // 分类标准 HUD 槽位。
    [[nodiscard]] static std::optional<HudIconPrediction> classify_slot(
        const ImageView& bgr_frame,
        const CoordMapper& mapper,
        HudIconSlot slot) noexcept;

    // 单帧联合探测 cast + tool_wheel + sprint 三槽位。
    [[nodiscard]] static HudFishingSnapshot probe_fishing_hud(
        const ImageView& bgr_frame,
        const CoordMapper& mapper) noexcept;

    // 扫描顶部栏标准步进位置（适配不同账号解锁进度与室内/室外右移偏移），定位目标顶部图标或关闭按钮中心坐标。
    [[nodiscard]] static std::optional<Point> scan_top_bar_icon(
        const ImageView& bgr_frame,
        const CoordMapper& mapper,
        HudIconClass target,
        float min_conf = 0.72f,
        HudIconPrediction* out_pred = nullptr) noexcept;
};

} // namespace petit
