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
import kotlin.math.roundToInt

interface GameFpsReader {
    /** null = 远端未监控或无法读取 */
    suspend fun readGameFps(): Float?
}

class RemoteGameFpsReader(private val servicePort: PrivilegedServicePort) : GameFpsReader {
    override suspend fun readGameFps(): Float? = withContext(MaaDispatchers.IO) {
        runCatching { servicePort.serviceOrNull()?.getGameFps() }
            .getOrNull()
            ?.takeIf { it >= 0f }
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
) {

    private val _fps = MutableStateFlow<Float?>(null)
    val fps: StateFlow<Float?> = _fps.asStateFlow()
    private var job: Job? = null
    private var activeRunExecutionId: String? = null
    private var activeRunAdvisor: GameFpsAdvisor? = null
    private var previewActive: Boolean = false

    @Synchronized
    fun start(executionId: String) {
        activeRunExecutionId = executionId
        // 每轮自带判定器：stop 不等旧一轮退出，它可能还在判定，共用一个会被两轮同时改
        activeRunAdvisor = GameFpsAdvisor()
        restartPollingLocked(clearFps = !previewActive)
    }

    /** 结束后台自动任务期的观察绑定；若预览面仍处于附着态，继续以纯预览模式轮询 FPS，否则停止协程 */
    @Synchronized
    fun stop() {
        activeRunExecutionId = null
        activeRunAdvisor = null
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
            if (job?.isActive != true) {
                restartPollingLocked(clearFps = false)
            }
        } else if (activeRunExecutionId == null) {
            cancelPollingLocked()
        }
    }

    private fun restartPollingLocked(clearFps: Boolean) {
        job?.cancel()
        if (clearFps) {
            _fps.value = null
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
    }

    internal suspend fun pollPreviewOnce() {
        val value = reader.readGameFps()
        // 读数取消不掉（binder 调用），已停的一轮读回来直接丢：不把旧帧率写回已清空的状态
        currentCoroutineContext().ensureActive()
        _fps.value = value
    }

    internal suspend fun pollOnce(executionId: String, advisor: GameFpsAdvisor) {
        val value = reader.readGameFps()
        // 读数取消不掉（binder 调用），已停的一轮读回来直接丢：不把旧帧率写回已清空的状态，也不再判定
        currentCoroutineContext().ensureActive()
        _fps.value = value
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
    }
}
