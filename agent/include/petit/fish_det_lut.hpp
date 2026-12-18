#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <optional>
#include <string_view>

#include "petit/image.hpp"
#include "petit/types.hpp"

namespace petit {

enum class FishDetLutPreset {
    NightGamma = 0,
    NightGammaStrong = 1,
    WbAndGamma = 2,
};

struct FishDetLutConfig {
    bool enabled = false;
    bool enable_white_balance = false;
    int update_interval_frames = 45;
    int sample_w = 64;
    int sample_h = 36;
    float gain_min = 0.75f;
    float gain_max = 1.35f;
    float ema_alpha = 0.20f;
    float wb_deadzone = 0.08f;
    float dark_luma_threshold = 0.28f;
    float dark_luma_floor = 0.10f;
    float gamma_min = 0.78f;
};

FishDetLutConfig make_fish_det_lut_preset(FishDetLutPreset preset, bool enabled = false) noexcept;
std::optional<FishDetLutPreset> parse_fish_det_lut_preset(std::string_view raw) noexcept;
const char* fish_det_lut_preset_to_string(FishDetLutPreset preset) noexcept;
FishDetLutConfig fish_det_lut_config_from_env() noexcept;

struct FishDetLutTable {
    // 按 RGB 顺序存储：lut[0]=R, lut[1]=G, lut[2]=B。
    float lut[3][256]{};
    bool is_identity = true;
    float gain_r = 1.0f;
    float gain_g = 1.0f;
    float gain_b = 1.0f;
    float gamma = 1.0f;

    static FishDetLutTable identity() noexcept;
};

struct FishDetWaterStats {
    float mean_r = 0.0f;
    float mean_g = 0.0f;
    float mean_b = 0.0f;
    float luma = 0.0f;
    int sample_count = 0;
    bool used_water_mask = false;
};

// 只读步长缩略采样（支持 BGR24/BGRA32，零堆分配，绝不修改原图）；
// 若传入有效 water_mask_small 则优先仅统计水体像素，水体采样点数不足 16 时回退到全采样网格。
FishDetWaterStats sample_fish_water_stats(const ImageView& bgr_frame,
                                          const Rect& roi = {},
                                          const ImageView& water_mask_small = {},
                                          int sample_w = 64,
                                          int sample_h = 36) noexcept;

// 根据水体颜色与亮度统计生成 3x256 RGB->float32 查找表。
FishDetLutTable build_fish_det_lut(const FishDetWaterStats& stats,
                                   const FishDetLutConfig& cfg = {}) noexcept;

class FishDetLutController {
public:
    FishDetLutController() = default;
    explicit FishDetLutController(const FishDetLutConfig& cfg);
    FishDetLutController(const FishDetLutController&) = delete;
    FishDetLutController& operator=(const FishDetLutController&) = delete;
    FishDetLutController(FishDetLutController&& other) noexcept;
    FishDetLutController& operator=(FishDetLutController&& other) noexcept;

    // 未开启时无锁快速返回 identity()；开启时首帧及每 update_interval_frames 帧刷新一次。
    FishDetLutTable observe_and_get_lut(const ImageView& bgr_frame,
                                        const Rect& roi = {},
                                        const ImageView& water_mask_small = {});

    void reset();
    void set_config(const FishDetLutConfig& cfg);
    FishDetLutConfig config() const;
    bool is_enabled() const noexcept { return enabled_.load(std::memory_order_relaxed); }
    FishDetLutTable current_table() const;
    FishDetWaterStats current_stats() const;
    std::uint64_t update_count() const;
    std::uint64_t frame_count() const;

private:
    mutable std::mutex mutex_;
    std::atomic<bool> enabled_{false};
    FishDetLutConfig cfg_{};
    FishDetWaterStats ema_stats_{};
    bool has_ema_ = false;
    FishDetLutTable current_table_ = FishDetLutTable::identity();
    std::uint64_t frame_count_ = 0;
    std::uint64_t update_count_ = 0;
};

}  // namespace petit
