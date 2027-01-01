package com.aliothmoon.maafw.stats

import android.content.Context
import androidx.annotation.StringRes
import com.aliothmoon.maafw.R

/**
 * #1031 每场实际生效钓鱼策略与模型回退格式化器。
 *
 * 严格遵循上游规则：
 * - 鱼塘（[FishingMode.POND]）展示全部 4 项：目标品质、巡逻策略、抛竿策略、白线模型；
 * - 海岸（[FishingMode.COASTAL]）仅展示 2 项：目标品质、抛竿策略；
 * - 其他模式不展示策略条；
 * - 缺失或未识别的字段一律显示「未记录」，严禁按当前配置反推历史场次。
 */
object FishingStrategyFormatter {

    data class StrategyBadge(
        @param:StringRes val labelRes: Int,
        @param:StringRes val valueRes: Int? = null,
        val rawValue: String? = null,
        val isFallback: Boolean = false,
        val isUnrecorded: Boolean = false,
    ) {
        fun resolveValue(context: Context): String =
            rawValue ?: context.getString(valueRes ?: R.string.fishing_strategy_unrecorded)
    }

    fun buildBadges(session: FishingSessionRecord): List<StrategyBadge> = when (session.fishingMode) {
        FishingMode.POND, FishingMode.SIX_POND -> listOf(
            formatTargetQuality(session.targetQuality),
            formatPatrolStrategy(session.patrolStrategy),
            formatCastStrategy(session.castStrategy),
            formatLineModel(session.lineModel),
        )

        FishingMode.COASTAL -> listOf(
            formatTargetQuality(session.targetQuality),
            formatCastStrategy(session.castStrategy),
        )

        else -> emptyList()
    }

    fun formatTargetQuality(raw: String?): StrategyBadge {
        val norm = raw?.trim()?.lowercase().orEmpty()
        val valueRes = when (norm) {
            "all" -> R.string.fishing_strategy_target_all
            "gold_priority" -> R.string.fishing_strategy_target_gold_priority
            "gold_only" -> R.string.fishing_strategy_target_gold_only
            else -> null
        }
        return StrategyBadge(
            labelRes = R.string.fishing_strategy_label_target,
            valueRes = valueRes ?: R.string.fishing_strategy_unrecorded,
            isUnrecorded = valueRes == null,
        )
    }

    fun formatPatrolStrategy(raw: String?): StrategyBadge {
        val norm = raw?.trim()?.lowercase().orEmpty()
        val valueRes = when (norm) {
            "white_line" -> R.string.fishing_strategy_patrol_white_line
            "white_line_legacy" -> R.string.fishing_strategy_patrol_white_line_legacy
            "water_edge" -> R.string.fishing_strategy_patrol_water_edge
            "inner_bank" -> R.string.fishing_strategy_patrol_inner_bank
            "six_ponds", "six_pond" -> R.string.fishing_strategy_patrol_six_ponds
            else -> null
        }
        return StrategyBadge(
            labelRes = R.string.fishing_strategy_label_patrol,
            valueRes = valueRes ?: R.string.fishing_strategy_unrecorded,
            isUnrecorded = valueRes == null,
        )
    }

    fun formatCastStrategy(raw: String?): StrategyBadge {
        val norm = raw?.trim()?.lowercase().orEmpty()
        val valueRes = when (norm) {
            "v040_adaptive" -> R.string.fishing_strategy_cast_v040_adaptive
            "six_pond_v040_turbo" -> R.string.fishing_strategy_cast_six_pond_v040_turbo
            "v037_fast_precise" -> R.string.fishing_strategy_cast_v037_fast_precise
            "predictive_flick" -> R.string.fishing_strategy_cast_predictive_flick
            "flick_cast" -> R.string.fishing_strategy_cast_flick_cast
            "adaptive_flick", "adaptive_flick_v2" -> R.string.fishing_strategy_cast_adaptive_flick
            "center_recheck" -> R.string.fishing_strategy_cast_center_recheck
            "independent_reticle" -> R.string.fishing_strategy_cast_independent_reticle
            "v034_classic" -> R.string.fishing_strategy_cast_v034_classic
            "mobile_refined" -> R.string.fishing_strategy_cast_mobile_refined
            else -> null
        }
        return StrategyBadge(
            labelRes = R.string.fishing_strategy_label_cast,
            valueRes = valueRes ?: R.string.fishing_strategy_unrecorded,
            isUnrecorded = valueRes == null,
        )
    }

    fun formatLineModel(raw: String?): StrategyBadge {
        val norm = raw?.trim()?.lowercase().orEmpty()
        if (norm.isEmpty()) {
            return StrategyBadge(
                labelRes = R.string.fishing_strategy_label_line_model,
                valueRes = R.string.fishing_strategy_unrecorded,
                isUnrecorded = true,
            )
        }
        val fallbackIdx = norm.indexOf("_fallback_")
        if (fallbackIdx > 0 && fallbackIdx + "_fallback_".length < norm.length) {
            val from = norm.substring(0, fallbackIdx)
            val to = norm.substring(fallbackIdx + "_fallback_".length)
            if (isKnownModelToken(from) && isKnownModelToken(to)) {
                return StrategyBadge(
                    labelRes = R.string.fishing_strategy_label_line_model,
                    rawValue = "${displayModelToken(from)} → ${displayModelToken(to)}",
                    isFallback = true,
                )
            }
        }
        if (isKnownModelToken(norm)) {
            return StrategyBadge(
                labelRes = R.string.fishing_strategy_label_line_model,
                rawValue = displayModelToken(norm),
            )
        }
        return StrategyBadge(
            labelRes = R.string.fishing_strategy_label_line_model,
            valueRes = R.string.fishing_strategy_unrecorded,
            isUnrecorded = true,
        )
    }

    private fun isKnownModelToken(token: String): Boolean =
        token in setOf("v4", "v6", "v7", "cv")

    private fun displayModelToken(token: String): String =
        if (token == "cv") "CV" else token
}
