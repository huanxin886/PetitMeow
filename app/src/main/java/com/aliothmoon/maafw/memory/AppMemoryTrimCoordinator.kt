package com.aliothmoon.maafw.memory

import android.content.ComponentCallbacks2
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.privileged.RemoteServiceManager
import com.aliothmoon.maafw.telemetry.SentryTelemetryRuntime
import com.aliothmoon.maafw.ui.components.clearMaaAppIconMemoryCache
import com.aliothmoon.maafw.ui.components.clearMaaPiIconMemoryCache
import com.aliothmoon.maafw.ui.settings.ContributorsRepository
import timber.log.Timber

/**
 * 归一化后的应用内存压力分级。
 *
 * Android [ComponentCallbacks2] 的级别常量是非单调的：
 * `TRIM_MEMORY_RUNNING_CRITICAL (15) < TRIM_MEMORY_UI_HIDDEN (20)`。
 * 若直接用 `level >= TRIM_MEMORY_RUNNING_CRITICAL` 比较，普通切后台（`UI_HIDDEN=20`）会被误判为紧急状态，
 * 因此必须显式映射至本枚举后再决策释放范围。
 */
enum class MemoryTrimTier {
    /** 低于最小回收阈值，不执行释放 */
    NONE,

    /** 轻度压力（运行中中度告警或 UI 切后台）：清理主进程图片/头像缓存并通知特权侧释放空闲 Agent */
    LIGHT,

    /** 中度压力（运行中低内存或后台 LRU 队列）：在 [LIGHT] 基础上额外释放离线 OCR 会话 */
    MODERATE,

    /** 紧急压力（运行中临界或系统彻底回收）：主进程同 [MODERATE]，特权侧额外释放 Controller 与 Resource */
    CRITICAL,
}

/**
 * 将 Android [ComponentCallbacks2] `onTrimMemory(level)` 数值显式映射为 [MemoryTrimTier]。
 *
 * 映射规则：
 * - `TRIM_MEMORY_RUNNING_CRITICAL (15)` 或 `level >= TRIM_MEMORY_COMPLETE (80)` -> [MemoryTrimTier.CRITICAL]
 * - `TRIM_MEMORY_RUNNING_LOW (10)` 或 `40..79`（含 `BACKGROUND=40`、`MODERATE=60`）-> [MemoryTrimTier.MODERATE]
 * - `TRIM_MEMORY_RUNNING_MODERATE (5)` 或 `20..39`（含 `UI_HIDDEN=20`）-> [MemoryTrimTier.LIGHT]
 * - 其余值（如 `< 5`）-> [MemoryTrimTier.NONE]
 */
@Suppress("DEPRECATION")
fun classifyMemoryTrimLevel(level: Int): MemoryTrimTier = when {
    level == ComponentCallbacks2.TRIM_MEMORY_RUNNING_CRITICAL ||
        level >= ComponentCallbacks2.TRIM_MEMORY_COMPLETE -> MemoryTrimTier.CRITICAL

    level == ComponentCallbacks2.TRIM_MEMORY_RUNNING_LOW ||
        level in ComponentCallbacks2.TRIM_MEMORY_BACKGROUND until ComponentCallbacks2.TRIM_MEMORY_COMPLETE ->
        MemoryTrimTier.MODERATE

    level == ComponentCallbacks2.TRIM_MEMORY_RUNNING_MODERATE ||
        level in ComponentCallbacks2.TRIM_MEMORY_UI_HIDDEN until ComponentCallbacks2.TRIM_MEMORY_BACKGROUND ->
        MemoryTrimTier.LIGHT

    else -> MemoryTrimTier.NONE
}

/**
 * 主进程内存压力统一协调器。
 *
 * 职责边界：
 * - 按 [classifyMemoryTrimLevel] 分档回收主进程内存缓存（应用图标、PI 图标、贡献者头像）与离线 OCR 会话；
 * - 通过非阻塞 `oneway` Binder 将原始 `level` 转发至已连接的特权进程，由特权侧在空闲时按同套分级释放 ORT 会话；
 * - 每一步均独立容错隔离，单步异常绝不影响其余回收步骤，且绝不向系统 `Application.onTrimMemory` 回调抛出异常。
 */
class AppMemoryTrimCoordinator(
    private val clearAppIconCache: () -> Unit = ::clearMaaAppIconMemoryCache,
    private val clearPiIconCache: () -> Unit = ::clearMaaPiIconMemoryCache,
    private val clearAvatarCache: () -> Unit = { ContributorsRepository.clearActiveMemoryCacheIfCreated() },
    private val invalidateOfflineOcr: () -> Unit = {
        OfflineOcrEngine.activeInstanceIfCreated()
            ?.takeIf { it.hasActiveSession() }
            ?.invalidate()
    },
    private val dispatchRemoteTrimMemory: (Int) -> Unit = RemoteServiceManager::dispatchTrimMemory,
    private val onStepFailure: (step: String, error: Throwable) -> Unit = { step, err ->
        Timber.w(err, "AppMemoryTrimCoordinator: step '%s' failed", step)
    },
    private val onTrimHandled: (level: Int, tier: MemoryTrimTier) -> Unit = { level, tier ->
        Timber.i("AppMemoryTrimCoordinator: trimMemory level=%d tier=%s", level, tier)
    },
    private val onMemoryPressure: (level: Int, tier: MemoryTrimTier) -> Unit = { level, tier ->
        SentryTelemetryRuntime.recordMemoryTrimIfActive(level, tier.name)
    },
) {

    /**
     * 处理系统 `onTrimMemory(level)` 回调，返回归一化后的 [MemoryTrimTier]。
     */
    fun onTrimMemory(level: Int): MemoryTrimTier {
        val tier = classifyMemoryTrimLevel(level)
        if (tier == MemoryTrimTier.NONE) return tier

        runCatching { onTrimHandled(level, tier) }

        // LIGHT 及以上：清理主进程图片/头像内存缓存，并向已连接特权进程异步透传原始 level
        runStep("app_icon_cache", clearAppIconCache)
        runStep("pi_icon_cache", clearPiIconCache)
        runStep("avatar_cache", clearAvatarCache)
        runStep("remote_trim_memory") { dispatchRemoteTrimMemory(level) }

        // MODERATE 及以上（含 CRITICAL）：额外释放主进程离线 PP-OCRv6 会话（其内部持锁串行，绝不打断进行中的识别），
        // 并向已激活的遥测会话记录脱敏内存压力面包屑（遥测未开启时 O(1) 空返、零 Koin 解析）
        if (tier == MemoryTrimTier.MODERATE || tier == MemoryTrimTier.CRITICAL) {
            runStep("offline_ocr_invalidate", invalidateOfflineOcr)
            runStep("memory_pressure_telemetry") { onMemoryPressure(level, tier) }
        }
        return tier
    }

    /**
     * 处理系统 `onLowMemory()` 回调，等价委托为 [ComponentCallbacks2.TRIM_MEMORY_COMPLETE]。
     */
    @Suppress("DEPRECATION")
    fun onLowMemory(): MemoryTrimTier = onTrimMemory(ComponentCallbacks2.TRIM_MEMORY_COMPLETE)

    private fun runStep(step: String, action: () -> Unit) {
        try {
            action()
        } catch (t: Throwable) {
            runCatching { onStepFailure(step, t) }
        }
    }
}
