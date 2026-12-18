package com.aliothmoon.maafw.runner

import java.util.Locale

/**
 * 鱼影暗夜 3x256 LUT 预处理配置，与 C++ 侧 `PETIT_FISH_DET_LUT*` 环境变量协议严格对齐。
 */
data class FishDetLutConfig(
    val enabled: Boolean = false,
    val mode: String = MODE_NIGHT_GAMMA,
    val darkLumaThresholdPct: Int = DEFAULT_DARK_LUMA_THRESHOLD_PCT,
    val gammaMinPct: Int = DEFAULT_GAMMA_MIN_PCT,
    val wbEnabled: Boolean = false,
    val gainMaxPct: Int = DEFAULT_GAIN_MAX_PCT,
    val updateInterval: Int = DEFAULT_UPDATE_INTERVAL,
) {
    /** 应用预设联动参数；选择 [MODE_CUSTOM] 时保留现有子参数仅切换模式名。 */
    fun withPresetMode(targetMode: String): FishDetLutConfig {
        val normalized = sanitizeMode(targetMode)
        return when (normalized) {
            MODE_NIGHT_GAMMA -> copy(
                mode = MODE_NIGHT_GAMMA,
                darkLumaThresholdPct = 28,
                gammaMinPct = 78,
                wbEnabled = false,
                gainMaxPct = 135,
            )

            MODE_NIGHT_GAMMA_STRONG -> copy(
                mode = MODE_NIGHT_GAMMA_STRONG,
                darkLumaThresholdPct = 32,
                gammaMinPct = 70,
                wbEnabled = false,
                gainMaxPct = 135,
            )

            MODE_WB_AND_GAMMA -> copy(
                mode = MODE_WB_AND_GAMMA,
                darkLumaThresholdPct = 36,
                gammaMinPct = 72,
                wbEnabled = true,
                gainMaxPct = 135,
            )

            else -> copy(mode = MODE_CUSTOM)
        }
    }

    companion object {
        const val MODE_NIGHT_GAMMA = "night_gamma"
        const val MODE_NIGHT_GAMMA_STRONG = "night_gamma_strong"
        const val MODE_WB_AND_GAMMA = "wb_and_gamma"
        const val MODE_CUSTOM = "custom"

        val VALID_MODES: Set<String> = setOf(
            MODE_NIGHT_GAMMA,
            MODE_NIGHT_GAMMA_STRONG,
            MODE_WB_AND_GAMMA,
            MODE_CUSTOM,
        )

        val DARK_LUMA_RANGE: IntRange = 12..60
        const val DEFAULT_DARK_LUMA_THRESHOLD_PCT = 28

        val GAMMA_MIN_RANGE: IntRange = 50..100
        const val DEFAULT_GAMMA_MIN_PCT = 78

        val GAIN_MAX_RANGE: IntRange = 100..160
        const val DEFAULT_GAIN_MAX_PCT = 135

        val UPDATE_INTERVAL_OPTIONS: List<Int> = listOf(30, 45, 60)
        const val DEFAULT_UPDATE_INTERVAL = 45

        fun sanitizeMode(raw: String): String {
            val normalized = raw.trim().lowercase(Locale.ROOT)
            return if (normalized in VALID_MODES) normalized else MODE_NIGHT_GAMMA
        }

        fun clampDarkLumaThresholdPct(value: Int): Int = value.coerceIn(DARK_LUMA_RANGE)

        fun clampGammaMinPct(value: Int): Int = value.coerceIn(GAMMA_MIN_RANGE)

        fun clampGainMaxPct(value: Int): Int = value.coerceIn(GAIN_MAX_RANGE)

        fun sanitizeUpdateInterval(value: Int): Int =
            if (value in UPDATE_INTERVAL_OPTIONS) value else DEFAULT_UPDATE_INTERVAL

        fun parseDarkLumaThresholdPct(raw: String): Int =
            raw.trim().toIntOrNull()?.let(::clampDarkLumaThresholdPct) ?: DEFAULT_DARK_LUMA_THRESHOLD_PCT

        fun parseGammaMinPct(raw: String): Int =
            raw.trim().toIntOrNull()?.let(::clampGammaMinPct) ?: DEFAULT_GAMMA_MIN_PCT

        fun parseGainMaxPct(raw: String): Int =
            raw.trim().toIntOrNull()?.let(::clampGainMaxPct) ?: DEFAULT_GAIN_MAX_PCT

        fun parseUpdateInterval(raw: String): Int =
            raw.trim().toIntOrNull()?.let(::sanitizeUpdateInterval) ?: DEFAULT_UPDATE_INTERVAL

        fun formatPctDecimal(pct: Int): String = String.format(Locale.US, "%.2f", pct / 100.0)
    }
}
