package io.github.huanxin886.petitmeow.core.ops

enum class ThermalTier(val recommendedInferStride: Int) {
    NORMAL(recommendedInferStride = 1),
    THROTTLE(recommendedInferStride = 3),
    CRITICAL_PAUSE(recommendedInferStride = 6),
}

data class ThermalEvaluation(
    val temperatureCelsius: Float,
    val previousTier: ThermalTier,
    val currentTier: ThermalTier,
    val tierChanged: Boolean,
    val recommendedInferStride: Int,
    val shouldPauseImmediately: Boolean,
)

/**
 * Multi-stage mobile thermal protection policy with hysteresis to prevent rapid oscillation:
 * - >= 45.0 C: enters [ThermalTier.THROTTLE] (increases neural inference stride to 3x).
 * - >= 50.0 C: enters [ThermalTier.CRITICAL_PAUSE] (halts active execution to cool down safely).
 * - Cools back below 46.5 C from CRITICAL_PAUSE -> THROTTLE, and <= 43.0 C -> NORMAL.
 */
class ThermalGuardPolicy(
    private val throttleEnterCelsius: Float = DEFAULT_THROTTLE_ENTER_CELSIUS,
    private val throttleExitCelsius: Float = DEFAULT_THROTTLE_EXIT_CELSIUS,
    private val criticalEnterCelsius: Float = DEFAULT_CRITICAL_ENTER_CELSIUS,
    private val criticalExitCelsius: Float = DEFAULT_CRITICAL_EXIT_CELSIUS,
) {
    companion object {
        const val DEFAULT_THROTTLE_ENTER_CELSIUS: Float = 45.0f
        const val DEFAULT_THROTTLE_EXIT_CELSIUS: Float = 43.0f
        const val DEFAULT_CRITICAL_ENTER_CELSIUS: Float = 50.0f
        const val DEFAULT_CRITICAL_EXIT_CELSIUS: Float = 46.5f
    }
    private var activeTier: ThermalTier = ThermalTier.NORMAL

    val currentTier: ThermalTier
        get() = activeTier

    fun reset() {
        activeTier = ThermalTier.NORMAL
    }

    fun evaluate(temperatureCelsius: Float): ThermalEvaluation {
        val prev = activeTier
        if (!temperatureCelsius.isFinite() || temperatureCelsius <= 0f) {
            return ThermalEvaluation(
                temperatureCelsius = temperatureCelsius,
                previousTier = prev,
                currentTier = prev,
                tierChanged = false,
                recommendedInferStride = prev.recommendedInferStride,
                shouldPauseImmediately = false,
            )
        }

        activeTier = when (prev) {
            ThermalTier.NORMAL -> when {
                temperatureCelsius >= criticalEnterCelsius -> ThermalTier.CRITICAL_PAUSE
                temperatureCelsius >= throttleEnterCelsius -> ThermalTier.THROTTLE
                else -> ThermalTier.NORMAL
            }

            ThermalTier.THROTTLE -> when {
                temperatureCelsius >= criticalEnterCelsius -> ThermalTier.CRITICAL_PAUSE
                temperatureCelsius <= throttleExitCelsius -> ThermalTier.NORMAL
                else -> ThermalTier.THROTTLE
            }

            ThermalTier.CRITICAL_PAUSE -> when {
                temperatureCelsius <= throttleExitCelsius -> ThermalTier.NORMAL
                temperatureCelsius <= criticalExitCelsius -> ThermalTier.THROTTLE
                else -> ThermalTier.CRITICAL_PAUSE
            }
        }

        return ThermalEvaluation(
            temperatureCelsius = temperatureCelsius,
            previousTier = prev,
            currentTier = activeTier,
            tierChanged = activeTier != prev,
            recommendedInferStride = activeTier.recommendedInferStride,
            shouldPauseImmediately = activeTier == ThermalTier.CRITICAL_PAUSE,
        )
    }
}

enum class RiskTripCategory {
    REMOTE_LOGIN_CONFLICT,
    SECURITY_VERIFICATION,
    ACCOUNT_RESTRICTION,
    EXPLICIT_AGENT_RISK,
}

data class RiskTripDecision(
    val tripped: Boolean,
    val category: RiskTripCategory? = null,
    val reason: String = "",
)

/**
 * Hard circuit-breaker detector for account takeover, security verification / CAPTCHA,
 * and explicit C++ `@@PETIT:RISK@@` signals. Never allows blind screen tapping on risk modals.
 */
object RiskPopupCircuitBreaker {

    const val PETIT_RISK_PREFIX: String = "@@PETIT:RISK@@"

    private val REMOTE_LOGIN_KEYWORDS = listOf(
        "异地登录",
        "顶号",
        "其他设备登录",
        "已在其他设备",
        "登录状态已失效",
        "remote_login",
    )

    private val SECURITY_VERIFY_KEYWORDS = listOf(
        "安全验证",
        "人机验证",
        "图形验证码",
        "滑动验证",
        "行为验证",
        "ManualLoginGuard",
        "security_captcha",
    )

    private val ACCOUNT_RESTRICT_KEYWORDS = listOf(
        "账号异常",
        "账号封禁",
        "封停",
        "风险提示",
        "环境异常",
        "account_restricted",
    )

    fun isExplicitRiskLine(line: String): Boolean {
        val trimmed = line.trimStart()
        return trimmed.startsWith(PETIT_RISK_PREFIX) &&
            (trimmed.length == PETIT_RISK_PREFIX.length || trimmed[PETIT_RISK_PREFIX.length].isWhitespace())
    }

    fun evaluateAgentLine(line: String): RiskTripDecision {
        val trimmed = line.trim()
        if (trimmed.isEmpty()) return RiskTripDecision(tripped = false)

        if (isExplicitRiskLine(trimmed)) {
            val payload = trimmed.removePrefix(PETIT_RISK_PREFIX).trim()
            val category = classifyTextCategory(payload) ?: RiskTripCategory.EXPLICIT_AGENT_RISK
            return RiskTripDecision(
                tripped = true,
                category = category,
                reason = payload.ifEmpty { "Agent reported explicit risk modal" },
            )
        }

        val structuredAlertBody = when {
            trimmed.startsWith("@@PETIT:ERR@@") -> trimmed.removePrefix("@@PETIT:ERR@@").trim()
            trimmed.startsWith("@@PETIT:WARN@@") -> trimmed.removePrefix("@@PETIT:WARN@@").trim()
            else -> return RiskTripDecision(tripped = false)
        }

        val matchedCategory = classifyTextCategory(structuredAlertBody)
            ?: return RiskTripDecision(tripped = false)

        return RiskTripDecision(
            tripped = true,
            category = matchedCategory,
            reason = structuredAlertBody,
        )
    }

    private fun classifyTextCategory(text: String): RiskTripCategory? = when {
        REMOTE_LOGIN_KEYWORDS.any { text.contains(it, ignoreCase = true) } ->
            RiskTripCategory.REMOTE_LOGIN_CONFLICT
        SECURITY_VERIFY_KEYWORDS.any { text.contains(it, ignoreCase = true) } ->
            RiskTripCategory.SECURITY_VERIFICATION
        ACCOUNT_RESTRICT_KEYWORDS.any { text.contains(it, ignoreCase = true) } ->
            RiskTripCategory.ACCOUNT_RESTRICTION
        else -> null
    }
}
