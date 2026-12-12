package com.aliothmoon.maafw.runner

import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.BatteryManager
import com.aliothmoon.maafw.i18n.uiTextFromProject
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

        // Prime initial thermal snapshot immediately for UI pills.
        thermalReader.readTemperatureCelsius()?.let { tempC ->
            val eval = thermalPolicy.evaluate(tempC)
            LiveThermalStatusBus.update(LiveThermalSnapshot(tempC, eval.currentTier))
        }

        val riskListener: (RiskTripDecision) -> Unit = { decision ->
            if (circuitTripped.compareAndSet(false, true)) {
                scope.launch {
                    if (runnerPort.state.value.activeExecution?.executionId != ctx.executionId) {
                        return@launch
                    }
                    val alertMsg = "风控硬熔断：${decision.reason}（已强制停机保护账号）"
                    logStore.append(
                        LogEvent(
                            timestampEpochMs = clock(),
                            sessionId = ctx.executionId,
                            taskId = "ops.risk",
                            module = MODULE_CIRCUIT_BREAKER,
                            level = LogLevel.FATAL,
                            message = alertMsg,
                        ),
                    )
                    val uiAlert = uiTextFromProject(alertMsg)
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
                                val pauseMsg = "高温保护停机：设备温度达 ${fmtTemp}°C（>=45°C），已自动停止任务降温"
                                logStore.append(
                                    LogEvent(
                                        timestampEpochMs = clock(),
                                        sessionId = ctx.executionId,
                                        taskId = "ops.thermal",
                                        module = MODULE_THERMAL_GUARD,
                                        level = LogLevel.FATAL,
                                        message = pauseMsg,
                                    ),
                                )
                                val uiPause = uiTextFromProject(pauseMsg)
                                ctx.journal.error(ctx.executionId, uiPause)
                                notifications?.onRunAlert(uiPause)
                                runnerPort.stop()
                                break
                            } else if (eval.tierChanged && eval.currentTier == ThermalTier.THROTTLE) {
                                val fmtTemp = String.format(Locale.US, "%.1f", tempC)
                                val throttleMsg = "温控降载：设备温度 ${fmtTemp}°C（>=42°C），已切换至 3 倍抽帧控温档"
                                logStore.append(
                                    LogEvent(
                                        timestampEpochMs = clock(),
                                        sessionId = ctx.executionId,
                                        taskId = "ops.thermal",
                                        module = MODULE_THERMAL_GUARD,
                                        level = LogLevel.WARN,
                                        message = throttleMsg,
                                    ),
                                )
                                ctx.journal.warn(ctx.executionId, uiTextFromProject(throttleMsg))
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
