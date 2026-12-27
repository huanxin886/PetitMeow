package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.ensureActive
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlin.math.roundToInt

/** 客户端可见的真实帧率采样口径，与特权侧 GameFpsMonitor.SourceKind 线格式一一对应 */
enum class GameFpsSourceKind(val wire: String) {
    UNKNOWN("none"),
    TASK_FPS("task_fps"),
    FRAME_COUNT("frame_count");

    companion object {
        fun fromWire(value: String?): GameFpsSourceKind = when (value?.trim()) {
            TASK_FPS.wire -> TASK_FPS
            FRAME_COUNT.wire -> FRAME_COUNT
            else -> UNKNOWN
        }
    }
}

internal fun parseGameFpsSourceFromVirtualDisplayInfo(rawJson: String?): GameFpsSourceKind {
    if (rawJson.isNullOrBlank()) return GameFpsSourceKind.UNKNOWN
    return runCatching {
        val obj = Json.parseToJsonElement(rawJson).jsonObject
        GameFpsSourceKind.fromWire(obj["fpsSource"]?.jsonPrimitive?.contentOrNull)
    }.getOrDefault(GameFpsSourceKind.UNKNOWN)
}

interface GameFpsReader {
    /** null = 远端未监控或无法读取 */
    suspend fun readGameFps(): Float?

    /** 只读帧率采样口径；旧远端与既有单测默认返回 UNKNOWN */
    suspend fun readGameFpsSource(): GameFpsSourceKind = GameFpsSourceKind.UNKNOWN
}

class RemoteGameFpsReader(private val servicePort: PrivilegedServicePort) : GameFpsReader {
    override suspend fun readGameFps(): Float? = withContext(MaaDispatchers.IO) {
        runCatching { servicePort.serviceOrNull()?.getGameFps() }
            .getOrNull()
            ?.takeIf { it >= 0f }
    }

    override suspend fun readGameFpsSource(): GameFpsSourceKind = withContext(MaaDispatchers.IO) {
        val infoJson = runCatching { servicePort.serviceOrNull()?.getVirtualDisplayInfo() }.getOrNull()
        parseGameFpsSourceFromVirtualDisplayInfo(infoJson)
    }
}

/**
 * 纯手操预览态持续低帧检测器（不写任务运行日志，不伪造帧率，不自动切屏）：
 * 仅用于提示用户虚拟屏持续低帧（如被 OEM 降频锁 15 FPS）并可手动点击切回主屏。
 */
internal class ManualLowFpsTracker(
    private val thresholdFps: Float = DEFAULT_LOW_FPS_THRESHOLD,
    private val triggerStreak: Int = DEFAULT_TRIGGER_STREAK,
    private val recoveryStreak: Int = DEFAULT_RECOVERY_STREAK,
) {
    private var lowCount = 0
    private var normalCount = 0
    var triggered: Boolean = false
        private set

    fun onSample(fps: Float?): Boolean {
        if (fps == null) {
            reset()
            return false
        }
        // SurfaceFlinger 在静止画面停止提交会报 0 FPS，不把静止画面误判为锁 15 FPS
        if (fps <= 0f) return triggered
        if (fps <= thresholdFps) {
            lowCount++
            normalCount = 0
            if (lowCount >= triggerStreak) {
                triggered = true
            }
        } else {
            lowCount = 0
            normalCount++
            if (triggered && normalCount >= recoveryStreak) {
                triggered = false
            }
        }
        return triggered
    }

    fun reset() {
        lowCount = 0
        normalCount = 0
        triggered = false
    }

    companion object {
        const val DEFAULT_LOW_FPS_THRESHOLD = 18f
        const val DEFAULT_TRIGGER_STREAK = 5
        const val DEFAULT_RECOVERY_STREAK = 2
    }
}

/**
 * 虚拟屏游戏帧率观察器：支持「后台自动任务运行期」与「纯手动预览态」两个独立触发源，
 * 供预览角标实时显示；仅在自动任务运行期且 [warnLowFps] 为 true 时写运行日志告警。
 *
 * [warnLowFps] 默认 true 以兼容既有调用与单测；锁 30 FPS 的目标游戏在 DI 中注入 false，
 * 保留实时帧率显示但不再输出低帧率错误/降帧警告日志。
 */
class GameFpsWatcher(
    private val reader: GameFpsReader,
    private val journal: RunJournal,
    private val scope: CoroutineScope,
    private val warnLowFps: Boolean = true,
    private val onRunFpsSample: (executionId: String, fps: Float) -> Unit = { _, _ -> },
) {

    private val _fps = MutableStateFlow<Float?>(null)
    val fps: StateFlow<Float?> = _fps.asStateFlow()

    private val _fpsSource = MutableStateFlow(GameFpsSourceKind.UNKNOWN)
    val fpsSource: StateFlow<GameFpsSourceKind> = _fpsSource.asStateFlow()

    private val _manualLowFpsHint = MutableStateFlow(false)
    val manualLowFpsHint: StateFlow<Boolean> = _manualLowFpsHint.asStateFlow()

    private var job: Job? = null
    private var activeRunExecutionId: String? = null
    private var activeRunAdvisor: GameFpsAdvisor? = null
    private var previewActive: Boolean = false
    private val manualLowFpsTracker = ManualLowFpsTracker()
    private var sourceProbeCooldownTicks: Int = 0

    @Synchronized
    fun start(executionId: String) {
        activeRunExecutionId = executionId
        // 每轮自带判定器：stop 不等旧一轮退出，它可能还在判定，共用一个会被两轮同时改
        activeRunAdvisor = GameFpsAdvisor()
        // 自动任务期关闭纯手操低帧提示，严守后台自动运行期绝不引导切主屏隔离铁律
        manualLowFpsTracker.reset()
        _manualLowFpsHint.value = false
        restartPollingLocked(clearFps = !previewActive)
    }

    /** 结束后台自动任务期的观察绑定；若预览面仍处于附着态，继续以纯预览模式轮询 FPS，否则停止协程 */
    @Synchronized
    fun stop() {
        activeRunExecutionId = null
        activeRunAdvisor = null
        manualLowFpsTracker.reset()
        _manualLowFpsHint.value = false
        if (!previewActive) {
            cancelPollingLocked()
        }
    }

    /**
     * 切换纯手动预览态的 FPS 观测开关：
     * - 预览附着时即使未跑自动任务也启动轮询（只更新 [fps]，不写运行日志）；
     * - 离开预览或服务断开时，若当前无后台任务运行则立即取消协程并清空 [fps]，避免后台空转耗电。
     */
    @Synchronized
    fun setPreviewActive(active: Boolean) {
        if (previewActive == active) return
        previewActive = active
        if (active) {
            manualLowFpsTracker.reset()
            _manualLowFpsHint.value = false
            sourceProbeCooldownTicks = 0
            if (job?.isActive != true) {
                restartPollingLocked(clearFps = false)
            }
        } else {
            manualLowFpsTracker.reset()
            _manualLowFpsHint.value = false
            if (activeRunExecutionId == null) {
                cancelPollingLocked()
            }
        }
    }

    private fun restartPollingLocked(clearFps: Boolean) {
        job?.cancel()
        sourceProbeCooldownTicks = 0
        if (clearFps) {
            _fps.value = null
            _fpsSource.value = GameFpsSourceKind.UNKNOWN
        }
        job = scope.launch {
            while (isActive) {
                delay(POLL_INTERVAL_MS)
                val (executionId, advisor) = synchronized(this@GameFpsWatcher) {
                    activeRunExecutionId to activeRunAdvisor
                }
                if (executionId != null && advisor != null) {
                    pollOnce(executionId, advisor)
                } else {
                    pollPreviewOnce()
                }
            }
        }
    }

    private fun cancelPollingLocked() {
        job?.cancel()
        job = null
        _fps.value = null
        _fpsSource.value = GameFpsSourceKind.UNKNOWN
        manualLowFpsTracker.reset()
        _manualLowFpsHint.value = false
        sourceProbeCooldownTicks = 0
    }

    /**
     * 按需低频探测采样源（首次读到有效 FPS 时查一次；旧远端返回 UNKNOWN 时每 10 拍再探一次），
     * 避免每秒调用 getVirtualDisplayInfo 触发窗口校验开销。
     */
    private suspend fun refreshFpsSourceIfNeeded(fpsValue: Float?) {
        if (fpsValue == null) {
            _fpsSource.value = GameFpsSourceKind.UNKNOWN
            sourceProbeCooldownTicks = 0
            return
        }
        if (_fpsSource.value != GameFpsSourceKind.UNKNOWN) return
        if (sourceProbeCooldownTicks > 0) {
            sourceProbeCooldownTicks--
            return
        }
        val detected = reader.readGameFpsSource()
        currentCoroutineContext().ensureActive()
        _fpsSource.value = detected
        if (detected == GameFpsSourceKind.UNKNOWN) {
            sourceProbeCooldownTicks = SOURCE_PROBE_RETRY_TICKS
        }
    }

    internal suspend fun pollPreviewOnce() {
        val value = reader.readGameFps()
        // 读数取消不掉（binder 调用），已停的一轮读回来直接丢：不把旧帧率写回已清空的状态
        currentCoroutineContext().ensureActive()
        _fps.value = value
        refreshFpsSourceIfNeeded(value)
        val lowHint = synchronized(this) {
            if (previewActive && activeRunExecutionId == null) {
                manualLowFpsTracker.onSample(value)
            } else {
                manualLowFpsTracker.reset()
                false
            }
        }
        _manualLowFpsHint.value = lowHint
    }

    internal suspend fun pollOnce(executionId: String, advisor: GameFpsAdvisor) {
        val value = reader.readGameFps()
        // 读数取消不掉（binder 调用），已停的一轮读回来直接丢：不把旧帧率写回已清空的状态，也不再判定
        currentCoroutineContext().ensureActive()
        _fps.value = value
        refreshFpsSourceIfNeeded(value)
        if (value != null && value.isFinite() && value > 0f) {
            onRunFpsSample(executionId, value)
        }
        if (!warnLowFps) return
        advisor.onSample(value ?: 0f)?.let { advice ->
            val fps = advice.medianFps.roundToInt()
            when (advice.level) {
                GameFpsAdvisor.Level.LOW ->
                    journal.note(executionId, RunNote.Error, uiTextOf(R.string.run_log_game_fps_low, fps))

                GameFpsAdvisor.Level.DEGRADED ->
                    journal.note(executionId, RunNote.Warning, uiTextOf(R.string.run_log_game_fps_degraded, fps))
            }
        }
    }

    private companion object {
        const val POLL_INTERVAL_MS = 1_000L
        const val SOURCE_PROBE_RETRY_TICKS = 10
    }
}
