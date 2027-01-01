#pragma once

#include <cstdint>
#include <optional>
#include <vector>

#include "petit/coord_mapper.hpp"
#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit {

// PR #1712 阿莱舞台开演前「自由按键阶段」可试按方向键。
enum class RhythmFreeKey : std::uint8_t {
    A = 0,
    W = 1,
    D = 2,
};

[[nodiscard]] const char* rhythm_free_key_to_string(RhythmFreeKey key) noexcept;
[[nodiscard]] const char* rhythm_free_key_to_point_slot(RhythmFreeKey key) noexcept;

// 720p 基准屏幕下自由按键 W 提示胶囊检索 ROI 与掩膜 NCC 门限（对齐上游 PR #1712）。
inline constexpr Rect kFreePressRoi{520, 495, 240, 95};
inline constexpr double kFreePressMatchThreshold = 0.85;

// 自由按键阶段纯状态机（无视觉/触控/线程依赖）：
// - 连续命中 kConfirmPolls(2) 帧后进入活跃态，并等待 [0.2s, 0.5s] 首按延迟；
// - 漏检帧在 kExitDebounceS(1.5s) 窗口内维持阶段活跃，但严禁在漏检帧吐出任何按键；
// - 正式横幅（banner_active=true）触发立即 reset() 并返回空列表；
// - 每轮手势首键从 A/W/D 洗牌袋抽取（避让 last_key），确保每 3 轮内必覆盖 W；
// - 手势长度分布：单键 55%、双键 27%、三键 18%，后续键 50% 同键连按。
class RhythmFreePressController {
public:
    static constexpr int kConfirmPolls = 2;
    static constexpr double kExitDebounceS = 1.5;
    static constexpr double kFirstDelayMinS = 0.2;
    static constexpr double kFirstDelayMaxS = 0.5;
    static constexpr double kIntervalMinS = 0.6;
    static constexpr double kIntervalMaxS = 1.4;
    static constexpr double kComboGapMinS = 0.10;
    static constexpr double kComboGapMaxS = 0.18;
    static constexpr double kSingleChance = 0.55;
    static constexpr double kTripleChance = 0.18;
    static constexpr double kRepeatChance = 0.50;

    void reset() noexcept;

    [[nodiscard]] bool active() const noexcept { return active_; }
    [[nodiscard]] int confirm_streak() const noexcept { return confirm_streak_; }
    [[nodiscard]] double next_press_at_s() const noexcept { return next_press_at_s_; }
    [[nodiscard]] std::optional<RhythmFreeKey> last_key() const noexcept { return last_key_; }

    // 推进单次轮询：仅当 active && detected && !banner_active && now_s >= next_press_at_s 时返回 1~3 个试按键。
    [[nodiscard]] std::vector<RhythmFreeKey> step(double now_s,
                                                  bool detected,
                                                  bool banner_active,
                                                  std::uint32_t& rng_state);

    // 采样多键手势内相邻两键的连按间隔（[kComboGapMinS, kComboGapMaxS]）。
    [[nodiscard]] static double sample_combo_gap_s(std::uint32_t& rng_state) noexcept;

private:
    RhythmFreeKey draw_first_key(std::uint32_t& rng_state);
    std::vector<RhythmFreeKey> generate_gesture(std::uint32_t& rng_state);

    int confirm_streak_ = 0;
    bool active_ = false;
    double last_hit_at_s_ = 0.0;
    double next_press_at_s_ = 0.0;
    std::optional<RhythmFreeKey> last_key_;
    std::vector<RhythmFreeKey> bag_;
};

// 计算 720p 基准区域 kFreePressRoi{520, 495, 240, 95} 内自由按键 W 提示模板的掩膜 NCC 得分。
// 硬守卫：banner_fast_hit == true 时立即返回 0.0；支持 BGR24/BGRA32 帧与 BGR24/BGRA32 模板；
// 传入非空 mapper 时自动按屏幕分辨率与窄屏竖向比例做底边锚定 ROI 映射及模板等比缩放。
[[nodiscard]] double detect_free_press_score(const ImageView& frame,
                                             const ImageView& tpl_rgba_or_bgr,
                                             bool banner_fast_hit,
                                             const CoordMapper* mapper = nullptr);

[[nodiscard]] inline bool detect_free_press(const ImageView& frame,
                                            const ImageView& tpl_rgba_or_bgr,
                                            bool banner_fast_hit,
                                            const CoordMapper* mapper = nullptr) {
    return detect_free_press_score(frame, tpl_rgba_or_bgr, banner_fast_hit, mapper) >=
           kFreePressMatchThreshold;
}

} // namespace petit
