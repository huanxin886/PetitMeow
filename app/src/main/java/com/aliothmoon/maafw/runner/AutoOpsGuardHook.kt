package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.NotificationCenter
import com.aliothmoon.maafw.settings.AppSettingsGateway
import io.github.huanxin886.petitmeow.core.logging.LogEvent
import io.github.huanxin886.petitmeow.core.logging.LogLevel
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.ops.RiskPopupCircuitBreaker
import io.github.huanxin886.petitmeow.core.ops.RiskTripDecision
import io.github.huanxin886.petitmeow.core.ops.ThermalGuardPolicy
import io.github.huanxin886.petitmeow.core.ops.ThermalTier
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch

fun interface ThermalSensorReader {
    fun readTemperatureCelsius(): Float?
}

class AndroidBatteryThermalReader(
    private val context: Context,
) : ThermalSensorReader {
    override fun readTemperatureCelsius(): Float? {
        val sticky = runCatching {
            context.registerReceiver(null, IntentFilter(Intent.ACTION_BATTERY_CHANGED))
        }.getOrNull() ?: return null
        val tenths = sticky.getIntExtra(BatteryManager.EXTRA_TEMPERATURE, -1)
        if (tenths <= 0) return null
        return tenths / 10.0f
    }
}

data class LiveThermalSnapshot(
    val temperatureCelsius: Float? = null,
    val tier: ThermalTier = ThermalTier.NORMAL,
)

object LiveThermalStatusBus {
    private val _state = MutableStateFlow(LiveThermalSnapshot())
    val state: StateFlow<LiveThermalSnapshot> = _state.asStateFlow()

    fun update(snapshot: LiveThermalSnapshot) {
        _state.value = snapshot
    }
}

/**
 * Routes live risk-popup circuit-breaker detections from [RunLogComposer] to [AutoOpsGuardHook].
 */
object AutoOpsRiskBus {
    private val activeListener = AtomicReference<((RiskTripDecision) -> Unit)?>(null)

    fun registerListener(listener: (RiskTripDecision) -> Unit) {
        activeListener.set(listener)
    }

    fun unregisterListener(listener: (RiskTripDecision) -> Unit) {
        activeListener.compareAndSet(listener, null)
    }

    /**
     * Evaluates an agent stdout line for risk circuit-breaker triggers.
     * Returns true ONLY when [line] is an explicit `@@PETIT:RISK@@` machine protocol line
     * (so structured `@@PETIT:ERR@@` / `@@PETIT:WARN@@` lines still render in UI logs after tripping).
     */
    fun inspectAgentLine(line: String): Boolean {
        val decision = RiskPopupCircuitBreaker.evaluateAgentLine(line)
        if (decision.tripped) {
            activeListener.get()?.invoke(decision)
        }
        return RiskPopupCircuitBreaker.isExplicitRiskLine(line)
    }
}

/**
 * Unattended Auto-Ops runtime guard (`Anchor.AfterAccepted`):
 * 1. Multi-stage thermal protection (`>= 42.0 C` throttle warning, `>= 45.0 C` emergency cooldown stop).
 * 2. Risk-popup hard circuit breaker (remote login takeover, security CAPTCHA, or `@@PETIT:RISK@@`
 *    -> immediate hard stop + high-priority notification alert, zero blind screen taps).
 */
class AutoOpsGuardHook(
    private val settings: AppSettingsGateway,
    private val runnerPort: RunnerPort,
    private val logStore: SingleWriterLogStore,
    private val notifications: NotificationCenter?,
    private val thermalReader: ThermalSensorReader,
    private val scope: CoroutineScope,
    private val pollIntervalMs: Long = 15_000L,
    private val clock: () -> Long = System::currentTimeMillis,
) : RunEnvHook {

    override val id: String = "auto-ops-guard"
    override val anchor: Anchor = Anchor.AfterAccepted
    override val order: Int = HookOrder.RUN_DURATION_LIMIT + 1
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val circuitTripped = AtomicBoolean(false)
        val thermalPolicy = ThermalGuardPolicy()

        // 启动前仅做无副作用的 UI 温度胶囊首帧填充：绝不提前消耗主 thermalPolicy 的 tierChanged 状态，
        // 否则设备启动前已 >=42C 时，主轮询首帧会因 tierChanged==false 漏发限频告警（Astra 03-16）。
        thermalReader.readTemperatureCelsius()?.let { tempC ->
            val previewEval = ThermalGuardPolicy().evaluate(tempC)
            LiveThermalStatusBus.update(LiveThermalSnapshot(tempC, previewEval.currentTier))
        }

        val riskListener: (RiskTripDecision) -> Unit = { decision ->
            if (circuitTripped.compareAndSet(false, true)) {
                scope.launch {
                    if (runnerPort.state.value.activeExecution?.executionId != ctx.executionId) {
                        return@launch
                    }
                    val logMsg = "Risk circuit breaker tripped: ${decision.reason} (forced stop for account safety)"
                    logStore.append(
                        LogEvent(
                            timestampEpochMs = clock(),
                            sessionId = ctx.executionId,
                            taskId = "ops.risk",
                            module = MODULE_CIRCUIT_BREAKER,
                            level = LogLevel.FATAL,
                            message = logMsg,
                        ),
                    )
                    val uiAlert = uiTextOf(R.string.auto_ops_risk_circuit_breaker_alert, decision.reason)
                    ctx.journal.error(ctx.executionId, uiAlert)
                    notifications?.onRunAlert(uiAlert)
                    runnerPort.stop()
                }
            }
        }
        AutoOpsRiskBus.registerListener(riskListener)

        val thermalJob = if (settings.thermalGuardEnabled.value) {
            scope.launch {
                while (isActive) {
                    val tempC = thermalReader.readTemperatureCelsius()
                    if (tempC != null) {
                        val eval = thermalPolicy.evaluate(tempC)
                        LiveThermalStatusBus.update(LiveThermalSnapshot(tempC, eval.currentTier))
                        if (runnerPort.state.value.activeExecution?.executionId == ctx.executionId) {
                            if (eval.shouldPauseImmediately && circuitTripped.compareAndSet(false, true)) {
                                val fmtTemp = String.format(Locale.US, "%.1f", tempC)
                                val pauseLog = "Thermal protection stop: device reached ${fmtTemp}C (>=45C), task stopped to cool down"
                                logStore.append(
                                    LogEvent(
                                        timestampEpochMs = clock(),
                                        sessionId = ctx.executionId,
                                        taskId = "ops.thermal",
                                        module = MODULE_THERMAL_GUARD,
                                        level = LogLevel.FATAL,
                                        message = pauseLog,
                                    ),
                                )
                                val uiPause = uiTextOf(R.string.auto_ops_thermal_pause_alert, fmtTemp)
                                ctx.journal.error(ctx.executionId, uiPause)
                                notifications?.onRunAlert(uiPause)
                                runnerPort.stop()
                                break
                            } else if (eval.tierChanged && eval.currentTier == ThermalTier.THROTTLE) {
                                val fmtTemp = String.format(Locale.US, "%.1f", tempC)
                                // 文案诚实区分告警建议态与原生生效态（Hook 侧未直接透传原生跳帧倍率，Astra 03-16）。
                                val throttleLog =
                                    "Thermal throttle advisory: device reached ${fmtTemp}C (>=42C); cooling warning emitted (recommended 3x frame-skip)"
                                logStore.append(
                                    LogEvent(
                                        timestampEpochMs = clock(),
                                        sessionId = ctx.executionId,
                                        taskId = "ops.thermal",
                                        module = MODULE_THERMAL_GUARD,
                                        level = LogLevel.WARN,
                                        message = throttleLog,
                                    ),
                                )
                                ctx.journal.warn(
                                    ctx.executionId,
                                    uiTextOf(R.string.auto_ops_thermal_throttle_warn, fmtTemp),
                                )
                            }
                        }
                    }
                    delay(pollIntervalMs)
                }
            }
        } else {
            null
        }

        return EngageResult.Engaged {
            AutoOpsRiskBus.unregisterListener(riskListener)
            thermalJob?.cancel()
        }
    }

    companion object {
        const val MODULE_THERMAL_GUARD: String = "ops.thermal"
        const val MODULE_CIRCUIT_BREAKER: String = "ops.circuit_breaker"
    }
}
