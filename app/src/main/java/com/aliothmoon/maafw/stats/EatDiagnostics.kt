package com.aliothmoon.maafw.stats

import androidx.annotation.StringRes
import com.aliothmoon.maafw.R
import java.util.Locale

/**
 * 自动进食停止原因细分模型（12 类原因码，与 C++ `agent/include/petit/services/eat_service.hpp` 1:1 对齐）。
 * 为钓鱼统计诊断页、通知卡片、QQ Bot `/状态` 与匿名运行汇总提供统一原因码与可操作排查建议。
 */
enum class EatStopReason(
    val code: String,
    @param:StringRes val labelRes: Int,
    @param:StringRes val adviceRes: Int,
) {
    DISABLED(
        code = "eat_disabled",
        labelRes = R.string.eat_diag_reason_disabled,
        adviceRes = R.string.eat_diag_advice_disabled,
    ),
    FOOD_NOT_CONFIGURED(
        code = "eat_food_not_configured",
        labelRes = R.string.eat_diag_reason_food_not_configured,
        adviceRes = R.string.eat_diag_advice_food_not_configured,
    ),
    FOOD_EXHAUSTED(
        code = "eat_food_exhausted",
        labelRes = R.string.eat_diag_reason_food_exhausted,
        adviceRes = R.string.eat_diag_advice_food_exhausted,
    ),
    PRE_WAIT_TIMEOUT(
        code = "eat_pre_wait_timeout",
        labelRes = R.string.eat_diag_reason_pre_wait_timeout,
        adviceRes = R.string.eat_diag_advice_pre_wait_timeout,
    ),
    UNCONFIRMED(
        code = "eat_unconfirmed",
        labelRes = R.string.eat_diag_reason_unconfirmed,
        adviceRes = R.string.eat_diag_advice_unconfirmed,
    ),
    CLICK_FAILED(
        code = "eat_click_failed",
        labelRes = R.string.eat_diag_reason_click_failed,
        adviceRes = R.string.eat_diag_advice_click_failed,
    ),
    STATE_BLOCKED(
        code = "eat_state_blocked",
        labelRes = R.string.eat_diag_reason_state_blocked,
        adviceRes = R.string.eat_diag_advice_state_blocked,
    ),
    BAG_MISOPENED(
        code = "eat_bag_misopened",
        labelRes = R.string.eat_diag_reason_bag_misopened,
        adviceRes = R.string.eat_diag_advice_bag_misopened,
    ),
    BAG_CLOSE_UNCONFIRMED(
        code = "eat_bag_close_unconfirmed",
        labelRes = R.string.eat_diag_reason_bag_close_unconfirmed,
        adviceRes = R.string.eat_diag_advice_bag_close_unconfirmed,
    ),
    BAG_CIRCUIT_BROKEN(
        code = "eat_bag_circuit_broken",
        labelRes = R.string.eat_diag_reason_bag_circuit_broken,
        adviceRes = R.string.eat_diag_advice_bag_circuit_broken,
    ),
    MAX_ATTEMPTS_REACHED(
        code = "eat_max_attempts",
        labelRes = R.string.eat_diag_reason_max_attempts,
        adviceRes = R.string.eat_diag_advice_max_attempts,
    ),
    SLOT_HIDDEN(
        code = "eat_slot_hidden",
        labelRes = R.string.eat_diag_reason_slot_hidden,
        adviceRes = R.string.eat_diag_advice_slot_hidden,
    ),
}

object EatDiagnostics {
    private val byCode: Map<String, EatStopReason> = EatStopReason.entries.associateBy { it.code }

    /** 解析细分进食原因码（不区分大小写，忽略首尾空白）；未命中返回 null。 */
    fun fromCode(raw: String?): EatStopReason? {
        val normalized = raw?.trim()?.lowercase(Locale.US)?.takeIf(String::isNotEmpty) ?: return null
        return byCode[normalized]
    }

    /** 判断中断原因是否属于细分进食停止原因。 */
    fun isEatReason(raw: String?): Boolean = fromCode(raw) != null

    /** 返回细分进食停止原因的本地化标题资源 ID；非进食原因返回 null。 */
    @StringRes
    fun resolveLabelRes(raw: String?): Int? = fromCode(raw)?.labelRes

    /** 返回细分进食停止原因的本地化排查建议资源 ID；非进食原因返回 null。 */
    @StringRes
    fun resolveAdviceRes(raw: String?): Int? = fromCode(raw)?.adviceRes
}
