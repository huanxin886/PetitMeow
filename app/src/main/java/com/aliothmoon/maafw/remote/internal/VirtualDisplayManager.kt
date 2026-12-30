package com.aliothmoon.maafw.remote.internal

import android.hardware.display.DisplayManager
import android.hardware.display.VirtualDisplay
import android.os.Build
import android.os.Process
import android.view.Display
import android.view.Surface
import androidx.annotation.VisibleForTesting
import com.aliothmoon.maafw.bridge.DriverClass
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DefaultDisplayConfig.VD_NAME
import com.aliothmoon.maafw.runner.DisplayActualInfo
import com.aliothmoon.maafw.runner.DisplayCaptureInfo
import com.aliothmoon.maafw.runner.DisplayDiagnosticsBuilder
import com.aliothmoon.maafw.runner.DisplayDiagnosticsSnapshot
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import com.aliothmoon.maafw.runner.DisplayFrameHealthInfo
import com.aliothmoon.maafw.runner.DisplayRequestedSpec
import com.aliothmoon.maafw.runner.DisplayResolutionValidationResult
import com.aliothmoon.maafw.runner.DisplayResolutionValidator
import com.aliothmoon.maafw.runner.DisplaySizeInfo
import com.aliothmoon.maafw.runner.DisplayWindowInfo
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import com.aliothmoon.maafw.third.wrappers.WindowManager
import java.lang.reflect.InvocationTargetException
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * 进程内单调递增的虚拟屏代次追踪器：
 * `stop()` / 重建绝不把全局计数器归零，确保新旧屏永不复用同一 `displayGeneration`。
 * 无活跃虚拟屏时 [activeGeneration] 返回线格式哨兵 `0L`（`display.json` 输出 `null`）。
 */
internal class DisplayGenerationTracker {
    private val monotonicCounter = AtomicLong(0L)
    private val currentActiveGen = AtomicLong(0L)
    private val currentDisplayId = AtomicInteger(VirtualDisplayManager.DISPLAY_NONE)

    val activeGeneration: Long get() = currentActiveGen.get()
    val activeDisplayId: Int get() = currentDisplayId.get()

    fun reserveNext(): Long = monotonicCounter.incrementAndGet()

    fun commitActive(generation: Long, displayId: Int) {
        if (generation <= 0L || displayId <= 0) {
            deactivate()
            return
        }
        currentDisplayId.set(displayId)
        currentActiveGen.set(generation)
    }

    fun activateNext(displayId: Int): Long {
        if (displayId <= 0) {
            deactivate()
            return 0L
        }
        val next = reserveNext()
        commitActive(next, displayId)
        return next
    }

    fun deactivate() {
        currentActiveGen.set(0L)
        currentDisplayId.set(VirtualDisplayManager.DISPLAY_NONE)
    }

    fun isActive(generation: Long): Boolean =
        generation > 0L && currentActiveGen.get() == generation && currentDisplayId.get() > 0
}

object VirtualDisplayManager {

    private const val STATE_IDLE = 0
    private const val STATE_CAPTURING = 1

    private const val VIRTUAL_DISPLAY_FLAG_PUBLIC: Int = DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC
    private const val VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY: Int =
        DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
    private const val VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH: Int = 1 shl 6
    private const val VIRTUAL_DISPLAY_FLAG_ROTATES_WITH_CONTENT: Int = 1 shl 7
    private const val VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL: Int = 1 shl 8
    private const val VIRTUAL_DISPLAY_FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS: Int = 1 shl 9
    private const val VIRTUAL_DISPLAY_FLAG_TRUSTED: Int = 1 shl 10
    private const val VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP: Int = 1 shl 11
    private const val VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED: Int = 1 shl 12
    private const val VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED: Int = 1 shl 13
    private const val VIRTUAL_DISPLAY_FLAG_OWN_FOCUS: Int = 1 shl 14
    private const val VIRTUAL_DISPLAY_FLAG_DEVICE_DISPLAY_GROUP: Int = 1 shl 15
    private const val VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED: Int = 1 shl 16

    // android.view.Display.FLAG_TRUSTED（隐藏位，13～17 未变）
    private const val DISPLAY_FLAG_TRUSTED: Int = 1 shl 7

    private const val VD_SYSTEM_DECORATIONS = false
    private const val VD_DESTROY_CONTENT = true

    const val DISPLAY_NONE = -1
    const val FLAG_TIER_NONE = -1
    const val DISPLAY_GROUP_UNKNOWN = -1
    internal const val DISPLAY_FLAG_OWN_FOCUS = 1 shl 11
    const val IME_WARNING_UNTRUSTED_SKIPPED = DisplayErrorCodes.IME_POLICY_UNTRUSTED_SKIPPED
    /** 独立显示组（displayGroupId > 0）退屏保活宽限时长（120s）。 */
    internal const val OWN_GROUP_DETACH_GRACE_MS = 120_000L
    /**
     * 兼容归并组（如 ColorOS 忽略 OWN_DISPLAY_GROUP 强行落入 displayGroupId == 0）的受控退屏宽限时长（30s）：
     * 仅在 Android 12+（支持按 displayId 发送 userActivity）且主屏亮屏时生效，
     * 减缓刚退预览即被系统 VRR 压回 15fps，同时避免长期阻断主屏自然息屏。
     */
    internal const val COMPAT_GROUP0_DETACH_GRACE_MS = 30_000L

    /** 根据实测 displayGroupId 与系统版本推导退屏保活宽限时长（ms）；不可观测或低版本返回 0。 */
    internal fun resolveDetachGraceDurationMs(
        displayGroupId: Int,
        sdkInt: Int = Build.VERSION.SDK_INT,
    ): Long = when {
        displayGroupId > 0 -> OWN_GROUP_DETACH_GRACE_MS
        displayGroupId == 0 && sdkInt >= AndroidVersions.API_31_ANDROID_12 -> COMPAT_GROUP0_DETACH_GRACE_MS
        else -> 0L
    }

    data class DisplayConfig(
        val width: Int = DefaultDisplayConfig.WIDTH,
        val height: Int = DefaultDisplayConfig.HEIGHT,
        val dpi: Int = DefaultDisplayConfig.DPI,
    )

    /** VD-02 IME 隐藏策略执行结果：独立记录单次降级警告，绝不归因白屏或掩盖建屏错误 */
    data class ImePolicyResult(
        val applied: Boolean,
        val skipped: Boolean,
        val warningCode: String?,
        val detail: String,
    )

    /** 建屏/切档/复用后的实测确认结果（含代次、实测尺寸/DPI/旋转、失败原因与 IME 警告） */
    data class DisplayConfirmationResult(
        val ok: Boolean,
        val displayGeneration: Long,
        val displayId: Int,
        val requestedWidth: Int,
        val requestedHeight: Int,
        val requestedDpi: Int,
        val actualWidth: Int,
        val actualHeight: Int,
        val actualDpi: Int,
        val rotation: Int,
        val flagTier: Int,
        val effectiveFlags: Int,
        val effectiveFlagsDesc: String,
        val configMatched: Boolean,
        val failureCode: String? = null,
        val failureDetail: String? = null,
        val imePolicyWarning: String? = null,
        val reused: Boolean = false,
        val geometryMismatchReason: String? = null,
    )

    /** 虚拟屏建屏路径与刷新率只读运行期诊断元数据（不参与业务决策） */
    data class VirtualDisplayRuntimeDiagnostics(
        val creationPath: String,
        val requestedRefreshRate: Float,
        val fallbackReason: String?,
        val displayGroupId: Int,
        val renderFrameRate: Float,
    )

    private val state = AtomicInteger(STATE_IDLE)
    private val config = AtomicReference(DisplayConfig())
    private val displayId = AtomicInteger(DISPLAY_NONE)
    private val flagTier = AtomicInteger(FLAG_TIER_NONE)
    private val displayGroupId = AtomicInteger(DISPLAY_GROUP_UNKNOWN)
    private val ownFocus = AtomicBoolean(false)
    private val trusted = AtomicBoolean(false)
    private val lastRequestedFlags = AtomicInteger(0)
    private val virtualDisplay = AtomicReference<VirtualDisplay?>()
    private val captureSurface = AtomicReference<Surface?>()
    private val generationTracker = DisplayGenerationTracker()
    private val lastConfirmation = AtomicReference<DisplayConfirmationResult?>()
    private val lastRuntimeDiagnostics = AtomicReference<VirtualDisplayRuntimeDiagnostics?>()
    private val imeUntrustedWarnedOnce = AtomicBoolean(false)
    private val focusBoostEnabled = AtomicBoolean(false)
    private val focusBoostApplied = AtomicBoolean(false)
    private val focusBoostState = AtomicReference("off")

    @VisibleForTesting
    internal var frameProbe: (VirtualDisplay, Surface, Int, Int) -> Boolean = DisplayFrameProbe::stillComposes

    @VisibleForTesting
    internal var setupCapturer: (width: Int, height: Int) -> Surface? = NativeBridgeLib::setupNativeCapturer

    @VisibleForTesting
    internal var releaseCapturer: () -> Unit = NativeBridgeLib::releaseNativeCapturer

    @VisibleForTesting
    internal var windowManagerProvider: () -> WindowManager = { ServiceManager.getWindowManager() }

    @VisibleForTesting
    internal var displayManagerProvider: () -> com.aliothmoon.maafw.third.wrappers.DisplayManager =
        { ServiceManager.getDisplayManager() }

    fun setFocusBoostEnabled(enabled: Boolean) {
        val changed = focusBoostEnabled.getAndSet(enabled) != enabled
        if (!enabled) {
            val hadApplied = focusBoostApplied.get()
            val restored = restoreMainDisplayFocusIfNeeded()
            if (!hadApplied || restored) {
                focusBoostState.set("off")
            }
        } else if (focusBoostState.get() == "off") {
            focusBoostState.set("armed")
        }
        if (changed) {
            Ln.i("VirtualDisplayManager focusBoostEnabled=$enabled")
        }
    }

    fun isFocusBoostEnabled(): Boolean = focusBoostEnabled.get()

    fun getFocusBoostState(): String = focusBoostState.get()

    /**
     * 开启实验性「虚拟屏防降帧焦点增强」时，安全尝试将窗口/输入焦点临时切至活跃虚拟屏（仅 vdId > 0）；
     * 全异常捕获回退，绝不抛异常阻断建屏或起跑；两路均失败时不置 `focusBoostApplied = true`（MIC-02）。
     */
    fun applyFocusBoostIfEnabled(
        vdId: Int,
        setWindowFocus: (Int) -> Boolean = { id -> runCatching { ServiceManager.getWindowManager().setFocusedDisplay(id) }.getOrDefault(false) },
        setInputFocus: (Int) -> Boolean = { id -> runCatching { ServiceManager.getInputManager().setFocusedDisplay(id) }.getOrDefault(false) },
    ): Boolean {
        if (!focusBoostEnabled.get() || vdId <= Display.DEFAULT_DISPLAY) {
            return false
        }
        val wmOk = runCatching { setWindowFocus(vdId) }.getOrDefault(false)
        val imOk = runCatching { setInputFocus(vdId) }.getOrDefault(false)
        val applied = wmOk || imOk
        if (applied) {
            focusBoostApplied.set(true)
        }
        val nextState = when {
            wmOk && imOk -> "focused_vd"
            applied -> "focused_vd_partial"
            else -> "apply_failed"
        }
        focusBoostState.set(nextState)
        if (applied) {
            Ln.i("VD focus boost applied displayId=$vdId wmOk=$wmOk imOk=$imOk state=$nextState")
        } else {
            Ln.w("VD focus boost apply failed displayId=$vdId wmOk=$wmOk imOk=$imOk state=$nextState")
        }
        return applied
    }

    /**
     * 退屏、任务结束、切主屏或虚拟屏销毁时无条件把焦点归还物理主屏 Display #0，杜绝主屏失焦死锁；
     * 两路归还均失败时如实记录 `restore_failed`，绝不误标 `"restored_main"`（MIC-02）。
     */
    fun restoreMainDisplayFocusIfNeeded(
        setWindowFocus: (Int) -> Boolean = { id -> runCatching { ServiceManager.getWindowManager().setFocusedDisplay(id) }.getOrDefault(false) },
        setInputFocus: (Int) -> Boolean = { id -> runCatching { ServiceManager.getInputManager().setFocusedDisplay(id) }.getOrDefault(false) },
    ): Boolean {
        if (!focusBoostApplied.compareAndSet(true, false)) {
            return false
        }
        val wmOk = runCatching { setWindowFocus(Display.DEFAULT_DISPLAY) }.getOrDefault(false)
        val imOk = runCatching { setInputFocus(Display.DEFAULT_DISPLAY) }.getOrDefault(false)
        val restored = wmOk || imOk
        val nextState = when {
            !restored -> "restore_failed"
            !focusBoostEnabled.get() -> "off"
            wmOk && imOk -> "restored_main"
            else -> "restored_main_partial"
        }
        focusBoostState.set(nextState)
        if (restored) {
            Ln.i("VD focus restored to main Display #0 wmOk=$wmOk imOk=$imOk state=$nextState")
        } else {
            Ln.w("VD focus restore to main Display #0 failed wmOk=$wmOk imOk=$imOk state=$nextState")
        }
        return restored
    }

    internal fun notifyNativeGeneration(generation: Long) {
        if (!NativeBridgeLib.LOADED) return
        runCatching {
            NativeBridgeLib.setCaptureDisplayGeneration(generation)
        }.onFailure { Ln.w("setCaptureDisplayGeneration($generation) failed: ${it.message}") }
    }

    /** 供 Legacy 与 VDM 共用单调代次源，切换后端时新旧虚拟屏绝不复用同一 displayGeneration。 */
    internal fun reserveNextGeneration(): Long = generationTracker.reserveNext()

    internal fun commitActiveGeneration(generation: Long, displayId: Int) =
        generationTracker.commitActive(generation, displayId)

    internal fun activateNextGeneration(displayId: Int): Long =
        generationTracker.activateNext(displayId)

    internal fun deactivateGeneration() = generationTracker.deactivate()

    fun start(): Int = synchronized(DisplayLifecycle.lock) {
        if (!state.compareAndSet(STATE_IDLE, STATE_CAPTURING)) {
            Ln.w("start: already capturing")
            return displayId.get()
        }
        startInternal(strictMatch = false).displayId
    }

    fun stop(): Unit = synchronized(DisplayLifecycle.lock) {
        if (!state.compareAndSet(STATE_CAPTURING, STATE_IDLE)) {
            generationTracker.deactivate()
            return
        }
        releaseResources()
        Ln.i("VirtualDisplayManager stopped")
    }

    fun restart(): Unit = synchronized(DisplayLifecycle.lock) {
        if (state.get() != STATE_CAPTURING) {
            return
        }
        releaseResources()
        startInternal(strictMatch = false)
    }

    /** 检测当前复用中的虚拟屏是否仍在向原生采集 Surface 正常合成出帧 */
    fun stillComposes(): Boolean = synchronized(DisplayLifecycle.lock) {
        val display = virtualDisplay.get() ?: return false
        val surface = captureSurface.get() ?: return false
        val cfg = config.get()
        frameProbe(display, surface, cfg.width, cfg.height)
    }

    fun setResolution(width: Int, height: Int, dpi: Int = config.get().dpi): Unit = synchronized(DisplayLifecycle.lock) {
        val validation = DisplayResolutionValidator.validate(width, height, dpi)
        if (validation is DisplayResolutionValidationResult.Invalid) {
            Ln.e("setResolution rejected (${validation.code}): ${validation.message}")
            lastConfirmation.set(
                DisplayConfirmationResult(
                    ok = false,
                    displayGeneration = 0L,
                    displayId = DISPLAY_NONE,
                    requestedWidth = width,
                    requestedHeight = height,
                    requestedDpi = dpi,
                    actualWidth = 0,
                    actualHeight = 0,
                    actualDpi = 0,
                    rotation = Surface.ROTATION_0,
                    flagTier = FLAG_TIER_NONE,
                    effectiveFlags = 0,
                    effectiveFlagsDesc = "[]",
                    configMatched = false,
                    failureCode = DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH,
                    failureDetail = "${validation.code.name}: ${validation.message}",
                ),
            )
            return
        }
        val newConfig = DisplayConfig(width, height, dpi)
        val oldConfig = config.getAndSet(newConfig)
        if (state.get() == STATE_CAPTURING && oldConfig != newConfig) {
            Ln.i("Resolution changed: ${oldConfig.width}x${oldConfig.height}@${oldConfig.dpi} -> ${width}x${height}@${dpi}, restart")
            restart()
        }
    }

    /**
     * 建屏并回读实测确认结果：
     * - 仅当已有虚拟屏存活、displayId > 0、尺寸/DPI/旋转与请求一致且仍在正常合成出帧时复用并保持当前 `displayGeneration`；
     * - 否则先作废旧代次并释放旧引用，再创建新屏、递增 `displayGeneration` 并回读实测参数；
     * - 失败或后台返回非正 displayId 时绝不自动改为主屏。
     */
    fun ensureConfiguredDisplay(
        width: Int,
        height: Int,
        dpi: Int,
        strictMatch: Boolean = true,
        verifyComposing: Boolean = true,
    ): DisplayConfirmationResult = synchronized(DisplayLifecycle.lock) {
        val validation = DisplayResolutionValidator.validate(width, height, dpi)
        if (validation is DisplayResolutionValidationResult.Invalid) {
            val failed = DisplayConfirmationResult(
                ok = false,
                displayGeneration = 0L,
                displayId = DISPLAY_NONE,
                requestedWidth = width,
                requestedHeight = height,
                requestedDpi = dpi,
                actualWidth = 0,
                actualHeight = 0,
                actualDpi = 0,
                rotation = Surface.ROTATION_0,
                flagTier = FLAG_TIER_NONE,
                effectiveFlags = 0,
                effectiveFlagsDesc = "[]",
                configMatched = false,
                failureCode = DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH,
                failureDetail = "${validation.code.name}: ${validation.message}",
            )
            lastConfirmation.set(failed)
            return failed
        }

        val targetConfig = DisplayConfig(width, height, dpi)
        if (state.get() == STATE_CAPTURING) {
            val currentVd = virtualDisplay.get()
            val currentSurface = captureSurface.get()
            val currentId = displayId.get()
            val currentGen = generationTracker.activeGeneration
            if (currentVd != null && currentSurface != null && currentId > 0 && currentGen > 0L && config.get() == targetConfig) {
                val readback = readbackExistingDisplay(currentVd, currentGen, targetConfig, strictMatch)
                if (readback != null && readback.ok && readback.rotation == Surface.ROTATION_0) {
                    val alive = !verifyComposing || frameProbe(currentVd, currentSurface, targetConfig.width, targetConfig.height)
                    if (alive) {
                        val reused = readback.copy(reused = true)
                        lastConfirmation.set(reused)
                        return reused
                    }
                    Ln.w("VirtualDisplayManager: reused display $currentId (gen=$currentGen) no longer composing, rebuilding")
                }
            }
            // 配置、方向、存活或出帧活性不一致：安全释放并重建新代次
            releaseResources()
            state.set(STATE_IDLE)
        }

        config.set(targetConfig)
        if (!state.compareAndSet(STATE_IDLE, STATE_CAPTURING)) {
            return lastConfirmation.get() ?: evaluateConfirmation(
                requested = targetConfig,
                displayGeneration = 0L,
                displayId = DISPLAY_NONE,
                actualWidth = 0,
                actualHeight = 0,
                actualDpi = 0,
                rotation = Surface.ROTATION_0,
                flagTier = FLAG_TIER_NONE,
                effectiveFlags = 0,
                strictMatch = strictMatch,
                imePolicyWarning = null,
            )
        }
        startInternal(strictMatch = strictMatch)
    }

    /** 旋转或状态变更后重新回读当前虚拟屏实测尺寸、DPI 与方向；若几何发生漂移立即递增代次作废旧帧与旧点击 */
    fun refreshReadback(strictMatch: Boolean = true): DisplayConfirmationResult? = synchronized(DisplayLifecycle.lock) {
        val vd = virtualDisplay.get() ?: return null
        val currentGen = generationTracker.activeGeneration
        if (state.get() != STATE_CAPTURING || currentGen <= 0L) return null
        val prev = lastConfirmation.get()
        val probe = readbackExistingDisplay(vd, currentGen, config.get(), strictMatch) ?: return null
        val finalResult = if (shouldBumpGenerationOnGeometryChange(prev, probe.actualWidth, probe.actualHeight, probe.rotation)) {
            val bumpedGen = generationTracker.activateNext(probe.displayId)
            notifyNativeGeneration(bumpedGen)
            Ln.w(
                "VD geometry changed (${prev?.actualWidth}x${prev?.actualHeight} rot=${prev?.rotation} -> " +
                    "${probe.actualWidth}x${probe.actualHeight} rot=${probe.rotation}), bumped generation $currentGen -> $bumpedGen",
            )
            probe.copy(displayGeneration = bumpedGen)
        } else {
            probe
        }
        lastConfirmation.set(finalResult)
        return finalResult
    }

    /** 既有屏幕尺寸或旋转角发生变化时必须递增 displayGeneration，使旧帧、旧 OCR 与排队点击失效 */
    internal fun shouldBumpGenerationOnGeometryChange(
        previous: DisplayConfirmationResult?,
        actualWidth: Int,
        actualHeight: Int,
        rotation: Int,
    ): Boolean {
        if (previous == null || !previous.ok) return false
        return previous.actualWidth != actualWidth ||
            previous.actualHeight != actualHeight ||
            previous.rotation != rotation
    }

    fun getDisplayId(): Int = displayId.get()

    /** 当前活跃虚拟屏代次；未建屏/已停止返回线格式哨兵 `0L` */
    fun getDisplayGeneration(): Long = generationTracker.activeGeneration

    /** 校验传入代次是否为当前活跃有效后台虚拟屏代次（拦截过期帧/迟到点击） */
    fun isGenerationActive(generation: Long): Boolean = generationTracker.isActive(generation)

    /** 帧缓冲与触摸坐标空间都按它算，交给 native controller 的 screen_resolution 必须与之一致 */
    fun getConfig(): DisplayConfig = config.get()

    fun getLastConfirmation(): DisplayConfirmationResult? = lastConfirmation.get()

    fun getLastRuntimeDiagnostics(): VirtualDisplayRuntimeDiagnostics? = lastRuntimeDiagnostics.get()

    fun getLastImePolicyWarning(): String? = lastConfirmation.get()?.imePolicyWarning

    /** 0 为当前 API 级别最高能力首档（API 30+ 含 TRUSTED），大于 0 为降级兼容档；没建屏返回 [FLAG_TIER_NONE] */
    fun getFlagTier(): Int = flagTier.get()

    /** 实际落入的显示组；未知或未建屏返回 [DISPLAY_GROUP_UNKNOWN] */
    fun getDisplayGroupId(): Int = displayGroupId.get()

    /** 当前活跃屏是否实际获得独立焦点位（Display.FLAG_OWN_FOCUS） */
    fun hasOwnFocus(): Boolean = ownFocus.get()

    /** 当前活跃屏是否实际具备受信任显示位（Display.FLAG_TRUSTED） */
    fun isTrusted(): Boolean = trusted.get()

    internal fun hasOwnFocusFlag(displayFlags: Int): Boolean =
        displayFlags and DISPLAY_FLAG_OWN_FOCUS != 0

    internal fun hasTrustedFlag(displayFlags: Int): Boolean =
        displayFlags and DISPLAY_FLAG_TRUSTED != 0

    /**
     * 汇总虚拟屏实测信息、目标窗口核验与原生帧健康，构造标准 `display.json` 快照。
     * 供 Legacy 路径与 [BackgroundDisplay]（含 VDM）共享同一套诊断契约。
     */
    fun buildDiagnosticsSnapshot(
        executionId: String?,
        targetPackage: String?,
        mode: String = "background",
        policySource: String = "follow_resource",
        expectedGeneration: Long? = null,
        cachedWidth: Int? = null,
        cachedHeight: Int? = null,
        strictMatchRequested: Boolean = true,
        touchMappingVerifiedOverride: Boolean? = null,
        previewTouchRejectedByLeaseCount: Long? = null,
        previewTouchLastRejectionReason: String? = null,
        l1ToL3LastResult: String? = null,
        l1ToL3CircuitBroken: Boolean? = null,
        l4TriggerCount: Long? = null,
        l4LastReason: String? = null,
        l4RecreatedVd: Boolean? = null,
        l4PrevDisplayGeneration: Long? = null,
        l4NewDisplayGeneration: Long? = null,
        lastAppStartFirstFrameMs: Long? = null,
        lastAppStartOutcome: String? = null,
    ): DisplayDiagnosticsSnapshot = buildDiagnosticsSnapshotForState(
        executionId = executionId,
        targetPackage = targetPackage,
        mode = mode,
        policySource = policySource,
        expectedGeneration = expectedGeneration,
        cachedWidth = cachedWidth,
        cachedHeight = cachedHeight,
        strictMatchRequested = strictMatchRequested,
        touchMappingVerifiedOverride = touchMappingVerifiedOverride,
        previewTouchRejectedByLeaseCount = previewTouchRejectedByLeaseCount,
        previewTouchLastRejectionReason = previewTouchLastRejectionReason,
        cfg = getConfig(),
        confirm = refreshReadback(strictMatch = strictMatchRequested) ?: lastConfirmation.get(),
        activeGen = getDisplayGeneration(),
        activeId = getDisplayId(),
        runtimeDiag = lastRuntimeDiagnostics.get(),
        l1ToL3LastResult = l1ToL3LastResult,
        l1ToL3CircuitBroken = l1ToL3CircuitBroken,
        l4TriggerCount = l4TriggerCount,
        l4LastReason = l4LastReason,
        l4RecreatedVd = l4RecreatedVd,
        l4PrevDisplayGeneration = l4PrevDisplayGeneration,
        l4NewDisplayGeneration = l4NewDisplayGeneration,
        lastAppStartFirstFrameMs = lastAppStartFirstFrameMs,
        lastAppStartOutcome = lastAppStartOutcome,
    )

    internal fun buildDiagnosticsSnapshotForState(
        executionId: String?,
        targetPackage: String?,
        mode: String = "background",
        policySource: String = "follow_resource",
        expectedGeneration: Long? = null,
        cachedWidth: Int? = null,
        cachedHeight: Int? = null,
        strictMatchRequested: Boolean = true,
        touchMappingVerifiedOverride: Boolean? = null,
        previewTouchRejectedByLeaseCount: Long? = null,
        previewTouchLastRejectionReason: String? = null,
        cfg: DisplayConfig,
        confirm: DisplayConfirmationResult?,
        activeGen: Long,
        activeId: Int,
        runtimeDiag: VirtualDisplayRuntimeDiagnostics?,
        l1ToL3LastResult: String? = null,
        l1ToL3CircuitBroken: Boolean? = null,
        l4TriggerCount: Long? = null,
        l4LastReason: String? = null,
        l4RecreatedVd: Boolean? = null,
        l4PrevDisplayGeneration: Long? = null,
        l4NewDisplayGeneration: Long? = null,
        lastAppStartFirstFrameMs: Long? = null,
        lastAppStartOutcome: String? = null,
    ): DisplayDiagnosticsSnapshot {
        val metrics = StaleFrameGuard.readNativeHealthMetrics()
        val rawVerdict = StaleFrameGuard.latestVerdict()
        // 非活跃守卫期若实时帧已恢复正常非纯色出帧，不再复用上一轮残留的陈旧 FRAME_WHITE_PERSISTENT 裁决
        val verdict = if (rawVerdict?.status == FrameHealthStatus.FRAME_WHITE_PERSISTENT &&
            !StaleFrameGuard.isGuardActive() &&
            metrics.producedFrameSeq > 0L &&
            !metrics.isBlankSeeded &&
            !metrics.isSolidWhite
        ) {
            null
        } else {
            rawVerdict
        }

        val displayActual = if (activeId > 0 && confirm != null && confirm.actualWidth > 0 && confirm.actualHeight > 0) {
            DisplayActualInfo(
                id = activeId,
                width = confirm.actualWidth,
                height = confirm.actualHeight,
                dpi = confirm.actualDpi,
                rotation = confirm.rotation,
                flagTier = confirm.flagTier.takeIf { it >= 0 },
                flags = confirm.effectiveFlagsDesc,
            )
        } else {
            null
        }

        val windowInfo = if (mode == "background" && activeId > 0 && !targetPackage.isNullOrBlank()) {
            val v = ActivityUtils.verifyTargetWindow(targetPackage, activeId, includeDumpsysFallback = true)
            DisplayWindowInfo(
                displayId = v.observedDisplayId,
                targetPackage = v.targetPackage,
                targetVisible = v.targetVisible,
                bounds = v.bounds?.toList(),
                source = v.boundsSource.wire,
                confidence = v.confidence.wire,
                unknownReason = v.unknownReason,
                mismatchReason = v.mismatchReason,
            )
        } else {
            DisplayWindowInfo(
                displayId = null,
                targetPackage = targetPackage?.takeIf { it.isNotBlank() },
                targetVisible = null,
                bounds = null,
                source = ActivityUtils.WindowBoundsSource.UNAVAILABLE.wire,
                confidence = ActivityUtils.ObservationConfidence.NONE.wire,
                unknownReason = if (targetPackage.isNullOrBlank()) "TARGET_PACKAGE_UNSPECIFIED" else ActivityUtils.UNKNOWN_BOUNDS_UNOBSERVABLE,
            )
        }

        val captureInfo = if (metrics.width > 0 && metrics.height > 0) {
            DisplayCaptureInfo(
                width = metrics.width,
                height = metrics.height,
                frameId = metrics.producedFrameSeq,
                ageMs = metrics.frameAgeMs,
                readCount = metrics.bufferReadCount,
                lumaMin = metrics.lumaMin,
                lumaMax = metrics.lumaMax,
                lumaMean = metrics.lumaMean,
                solidState = metrics.solidStateWire,
                contentHash = if (metrics.producedFrameSeq > 0L) java.lang.Long.toUnsignedString(metrics.contentHash, 16) else null,
            )
        } else {
            null
        }

        val controllerRaw = if (activeId > 0 && cfg.width > 0 && cfg.height > 0) {
            DisplaySizeInfo(cfg.width, cfg.height)
        } else {
            null
        }
        val cachedInfo = if (cachedWidth != null && cachedHeight != null && cachedWidth > 0 && cachedHeight > 0) {
            DisplaySizeInfo(cachedWidth, cachedHeight)
        } else {
            null
        }

        val frameHealthInfo = DisplayFrameHealthInfo(
            status = verdict?.status?.name ?: if (metrics.producedFrameSeq > 0L && !metrics.isBlankSeeded) "OK" else "SINGLE_SOLID_TOLERATED",
            errorCode = verdict?.errorCode ?: confirm?.failureCode,
            recoveryAttempts = verdict?.recoveryAttempts ?: 0,
            recoveryBudget = verdict?.recoveryBudget ?: 1,
            imePolicyWarning = confirm?.imePolicyWarning,
        )

        val fpsSnapshot = GameFpsMonitor.currentSnapshot()
        val keepAliveMode = PowerController.activeKeepAliveMode()
        val awakeState = PowerController.queryDisplayAwakeState(activeId)
        val touchDiag = InputControlUtils.getDiagnostics()
        val remoteUid = runCatching { Process.myUid() }.getOrNull()
        val unknownReasons = linkedMapOf<String, String>()
        if (runtimeDiag == null) {
            unknownReasons["creationPath"] = "no_active_virtual_display"
            unknownReasons["requestedRefreshRate"] = "no_active_virtual_display"
            unknownReasons["displayGroupId"] = "no_active_virtual_display"
            unknownReasons["renderFrameRate"] = "no_active_virtual_display"
        } else {
            if (runtimeDiag.requestedRefreshRate <= 0f) {
                unknownReasons["requestedRefreshRate"] = runtimeDiag.fallbackReason ?: "legacy_path_no_refresh_rate"
            }
            if (runtimeDiag.displayGroupId < 0) {
                unknownReasons["displayGroupId"] = "display_group_id_unavailable"
            }
            if (runtimeDiag.renderFrameRate <= 0f) {
                unknownReasons["renderFrameRate"] = "render_frame_rate_unavailable"
            }
        }
        if (DisplayDiagnosticsBuilder.normalizeFpsSource(fpsSnapshot.sourceKind.wire) == null) {
            unknownReasons["fpsSource"] = fpsSnapshot.fallbackReason ?: "fps_monitor_inactive"
        }
        PowerController.queryDisplayAwakeUnknownReason(activeId)?.let {
            unknownReasons["displayAwakeState"] = it
        }

        return DisplayDiagnosticsBuilder.build(
            executionId = executionId,
            mode = mode,
            requested = DisplayRequestedSpec(cfg.width, cfg.height, cfg.dpi, policySource),
            displayGeneration = activeGen.takeIf { it > 0L },
            expectedGeneration = expectedGeneration ?: activeGen.takeIf { it > 0L },
            display = displayActual,
            window = windowInfo,
            capture = captureInfo,
            controllerRaw = controllerRaw,
            cachedImage = cachedInfo,
            frameHealth = frameHealthInfo,
            strictMatchRequested = strictMatchRequested,
            touchMappingVerifiedOverride = touchMappingVerifiedOverride,
            creationPath = runtimeDiag?.creationPath,
            requestedRefreshRate = runtimeDiag?.requestedRefreshRate?.toDouble(),
            displayGroupId = runtimeDiag?.displayGroupId,
            renderFrameRate = runtimeDiag?.renderFrameRate?.toDouble(),
            fpsSource = fpsSnapshot.sourceKind.wire,
            fpsSourceDetail = fpsSnapshot.sourceDetail,
            observedFps = fpsSnapshot.fps.takeIf { it >= 0f && it.isFinite() }?.toDouble(),
            keepAliveMode = keepAliveMode,
            displayAwakeState = awakeState,
            touchBackend = touchDiag.backend,
            touchInjectDropCount = touchDiag.injectDropCount,
            touchSecurityExceptionCount = touchDiag.securityExceptionCount,
            touchConsecutiveFailureCount = touchDiag.consecutiveFailureCount,
            touchLastRejectionReason = touchDiag.lastRejectionReason,
            touchShellFallbackCount = touchDiag.shellFallbackAttemptCount,
            touchShellFallbackSuccessCount = touchDiag.shellFallbackSuccessCount,
            runTouchShellFallbackCount = touchDiag.runShellFallbackAttemptCount,
            runTouchShellFallbackSuccessCount = touchDiag.runShellFallbackSuccessCount,
            previewTouchRejectedByLeaseCount = previewTouchRejectedByLeaseCount,
            previewTouchLastRejectionReason = previewTouchLastRejectionReason,
            remoteUid = remoteUid,
            remoteRole = DisplayDiagnosticsBuilder.remoteRoleForUid(remoteUid),
            geometryMismatchReason = confirm?.geometryMismatchReason,
            focusBoostEnabled = isFocusBoostEnabled(),
            focusBoostState = getFocusBoostState(),
            telemetryUnknownReasons = unknownReasons,
            l1ToL3LastResult = l1ToL3LastResult,
            l1ToL3CircuitBroken = l1ToL3CircuitBroken,
            l4TriggerCount = l4TriggerCount,
            l4LastReason = l4LastReason,
            l4RecreatedVd = l4RecreatedVd,
            l4PrevDisplayGeneration = l4PrevDisplayGeneration,
            l4NewDisplayGeneration = l4NewDisplayGeneration,
            lastAppStartFirstFrameMs = lastAppStartFirstFrameMs
                ?: DriverClass.getLastAppStartFirstFrameMs().takeIf { it >= 0L },
            lastAppStartOutcome = lastAppStartOutcome?.trim()?.takeIf { it.isNotEmpty() }
                ?: DriverClass.getLastAppStartOutcome().takeIf { it.isNotBlank() },
        )
    }

    private fun startInternal(strictMatch: Boolean): DisplayConfirmationResult {
        val cfg = config.get()
        val reservedGen = generationTracker.reserveNext()
        try {
            val surface = setupCapturer(cfg.width, cfg.height)
                ?: throw IllegalStateException("setupNativeCapturer returned null for ${cfg.width}x${cfg.height}")
            // 持有 Java 侧采集 Surface 引用，确保异常回滚与 stop/rebuild 时主动 release 防句柄泄漏
            captureSurface.getAndSet(surface)?.let { old -> runCatching { old.release() } }
            // 在建屏前把新代次写入原生采集缓冲，作废任何历史旧帧
            notifyNativeGeneration(reservedGen)
            val confirmed = createVirtualDisplay(surface, cfg, reservedGen, strictMatch)
            if (!confirmed.ok) {
                Ln.e("VirtualDisplayManager confirmation failed: code=${confirmed.failureCode}, detail=${confirmed.failureDetail}")
                // 严格模式尺寸不符或非法 displayId（含主屏 0）均立即释放，绝不残留未确认屏供盲点
                runCatching { releaseResources() }.onFailure { Ln.e("release after failed confirmation failed", it) }
                state.set(STATE_IDLE)
            } else {
                Ln.i("VirtualDisplayManager started, displayId=${confirmed.displayId}, generation=${confirmed.displayGeneration}")
            }
            lastConfirmation.set(confirmed)
            return confirmed
        } catch (e: Exception) {
            Ln.e("VirtualDisplayManager start failed", e)
            // capturer 的 AImageReader 与帧缓冲在建屏之前就已分配，建屏失败不撤就漏到进程退出
            runCatching { releaseResources() }.onFailure { Ln.e("release after failed start failed", it) }
            state.set(STATE_IDLE)
            val failed = DisplayConfirmationResult(
                ok = false,
                displayGeneration = 0L,
                displayId = DISPLAY_NONE,
                requestedWidth = cfg.width,
                requestedHeight = cfg.height,
                requestedDpi = cfg.dpi,
                actualWidth = 0,
                actualHeight = 0,
                actualDpi = 0,
                rotation = Surface.ROTATION_0,
                flagTier = FLAG_TIER_NONE,
                effectiveFlags = 0,
                effectiveFlagsDesc = "[]",
                configMatched = false,
                failureCode = DisplayErrorCodes.DISPLAY_CREATE_FAILED,
                failureDetail = e.message ?: e.javaClass.simpleName,
            )
            lastConfirmation.set(failed)
            return failed
        }
    }

    private fun releaseResources() {
        // 先还原主屏焦点并让代次失效，避免退屏/拆屏后主屏失焦或残留过期触控
        val releasedDisplayId = displayId.get()
        restoreMainDisplayFocusIfNeeded()
        generationTracker.deactivate()
        notifyNativeGeneration(0L)
        runCatching { virtualDisplay.getAndSet(null)?.release() }
            .onFailure { Ln.w("VirtualDisplayManager release virtualDisplay failed: ${it.message}") }
        runCatching { captureSurface.getAndSet(null)?.release() }
            .onFailure { Ln.w("VirtualDisplayManager release captureSurface failed: ${it.message}") }
        releaseCapturer()
        displayId.set(DISPLAY_NONE)
        flagTier.set(FLAG_TIER_NONE)
        displayGroupId.set(DISPLAY_GROUP_UNKNOWN)
        ownFocus.set(false)
        trusted.set(false)
        lastRequestedFlags.set(0)
        lastRuntimeDiagnostics.set(null)
        InputControlUtils.onVirtualDisplayReset(releasedDisplayId)
    }

    /** 建屏前取物理屏旋转角，供 [fixRotation] 判断横屏原生设备 */
    internal fun physicalRotation(): Int {
        val rotation = runCatching { windowManagerProvider().rotation }.getOrDefault(-1)
        Ln.i("Physical display rotation: $rotation")
        return rotation
    }

    /** 虚拟屏方向异常或宽高倒置时，仅对目标虚拟屏 vdId 纠正旋转与强设尺寸，绝不触碰主屏 0 */
    internal fun fixRotation(
        display: Display,
        cfg: DisplayConfig,
        physicalRotation: Int,
        initialActualW: Int,
        initialActualH: Int,
        initialRotation: Int,
    ) {
        val orientationSwapped =
            initialActualW == cfg.height && initialActualH == cfg.width && cfg.width != cfg.height
        if (initialRotation == Surface.ROTATION_0 && !orientationSwapped) return
        val wm = windowManagerProvider()
        val vdId = display.displayId
        if (vdId <= Display.DEFAULT_DISPLAY) return
        if (initialRotation != Surface.ROTATION_0) {
            runCatching {
                wm.freezeRotation(vdId, Surface.ROTATION_0)
                Ln.i("freezeRotation done, post-freeze rotation=${display.rotation}")
            }.onFailure { e -> Ln.w("freezeRotation failed: ${e.message}") }
        }
        if (orientationSwapped || physicalRotation == Surface.ROTATION_0) {
            Ln.w(
                "VD geometry/orientation anomaly detected (physRot=$physicalRotation, vdRot=$initialRotation, " +
                    "actual=${initialActualW}x${initialActualH}, req=${cfg.width}x${cfg.height}), " +
                    "applying setForcedDisplaySize on virtual display $vdId",
            )
            runCatching {
                wm.setForcedDisplaySize(vdId, cfg.width, cfg.height)
                Ln.i("setForcedDisplaySize(${cfg.width}x${cfg.height}) applied on display $vdId")
            }.onFailure { e -> Ln.w("setForcedDisplaySize failed: ${e.message}") }
        }
    }

    private fun createVirtualDisplay(
        surface: Surface,
        cfg: DisplayConfig,
        generation: Long,
        strictMatch: Boolean,
    ): DisplayConfirmationResult {
        val wm = windowManagerProvider()
        val dm = displayManagerProvider()
        val physicalRotation = physicalRotation()

        val boost = focusBoostEnabled.get()
        val primaryHz = runCatching { dm.getDisplayRenderFrameRate(Display.DEFAULT_DISPLAY) }.getOrDefault(-1f)
        val requestedRefreshRate = com.aliothmoon.maafw.third.wrappers.DisplayManager
            .resolveRequestedRefreshRate(primaryHz, boost)
        val base = baseFlags()
        val tiers = flagTiers(Build.VERSION.SDK_INT, boost).map { tier -> tier.fold(base, Int::or) }
        val (tier, creation) = createWithFallback(tiers, { "flags=0x${it.toString(16)}" }) { flags ->
            dm.createNewVirtualDisplayWithDiagnostics(
                VD_NAME,
                cfg.width,
                cfg.height,
                cfg.dpi,
                surface,
                flags,
                requestedRefreshRate,
            )
        }
        val vd = creation.virtualDisplay
        val flags = tiers[tier]
        val d = vd.display
        val vdId = d.displayId
        if (vdId <= Display.DEFAULT_DISPLAY) {
            // 后台虚拟屏严禁落到主屏 0 或非法屏号
            runCatching { vd.release() }
            throw IllegalStateException("background virtual display returned invalid displayId=$vdId")
        }

        flagTier.set(tier)
        lastRequestedFlags.set(flags)
        virtualDisplay.set(vd)
        displayId.set(vdId)
        generationTracker.commitActive(generation, vdId)

        val displayInfo = runCatching { dm.getDisplayInfo(vdId) }.getOrNull()
        val initialActualW = displayInfo?.size()?.width()?.takeIf { it > 0 } ?: d.width
        val initialActualH = displayInfo?.size()?.height()?.takeIf { it > 0 } ?: d.height
        val initialActualDpi = displayInfo?.dpi()?.takeIf { it > 0 } ?: cfg.dpi
        val effectiveFlags = displayInfo?.flags() ?: d.flags
        val initialRotation = displayInfo?.rotation() ?: d.rotation
        val groupId = runCatching { dm.getDisplayGroupId(vdId) }.getOrDefault(DISPLAY_GROUP_UNKNOWN)
        displayGroupId.set(groupId)
        ownFocus.set(hasOwnFocusFlag(effectiveFlags))
        trusted.set(hasTrustedFlag(effectiveFlags))
        val renderFrameRate = resolveRenderFrameRate(
            displayInfoRate = runCatching { dm.getDisplayRenderFrameRate(vdId) }.getOrDefault(-1f),
            displayRefreshRate = runCatching { d.refreshRate }.getOrDefault(-1f),
        )
        val runtimeDiag = VirtualDisplayRuntimeDiagnostics(
            creationPath = creation.creationPath,
            requestedRefreshRate = creation.requestedRefreshRate,
            fallbackReason = creation.fallbackReason,
            displayGroupId = groupId,
            renderFrameRate = renderFrameRate,
        )
        lastRuntimeDiagnostics.set(runtimeDiag)

        Ln.i(
            "VD created: id=$vdId, gen=$generation" +
                ", configured=${cfg.width}x${cfg.height}@${cfg.dpi}" +
                ", actual=${initialActualW}x${initialActualH}@${initialActualDpi}" +
                ", rotation=$initialRotation" +
                ", flags=0x${flags.toString(16)}, tier=$tier" +
                ", createPath=${runtimeDiag.creationPath}" +
                ", reqHz=${runtimeDiag.requestedRefreshRate}" +
                ", renderHz=${runtimeDiag.renderFrameRate}" +
                ", group=${runtimeDiag.displayGroupId}" +
                (runtimeDiag.fallbackReason?.let { ", fallback=$it" } ?: ""),
        )
        logEffective(vdId, flags, effectiveFlags, runtimeDiag)

        // VD-02：非受信任虚拟屏按能力跳过或单次降级警告 IME 策略，不触发反射包装错误日志，也不掩盖后续建屏错误
        val imeOutcome = applyImeHidePolicy(
            sdkInt = Build.VERSION.SDK_INT,
            displayId = vdId,
            requestedFlags = flags,
            effectiveDisplayFlags = effectiveFlags,
            warnedOnce = imeUntrustedWarnedOnce,
            logWarn = { Ln.w(it) },
            invokeSetHide = { wm.setDisplayImePolicy(vdId, WindowManager.DISPLAY_IME_POLICY_HIDE) },
        )

        fixRotation(d, cfg, physicalRotation, initialActualW, initialActualH, initialRotation)

        // 旋转/强制尺寸处理后再回读一次最终实测尺寸与方向
        val postInfo = runCatching { displayManagerProvider().getDisplayInfo(vdId) }.getOrNull()
        val finalW = postInfo?.size()?.width()?.takeIf { it > 0 } ?: vd.display.width
        val finalH = postInfo?.size()?.height()?.takeIf { it > 0 } ?: vd.display.height
        val finalDpi = postInfo?.dpi()?.takeIf { it > 0 } ?: initialActualDpi
        val finalRot = postInfo?.rotation() ?: vd.display.rotation
        val finalFlags = postInfo?.flags() ?: effectiveFlags
        ownFocus.set(hasOwnFocusFlag(finalFlags))
        trusted.set(hasTrustedFlag(finalFlags))

        return evaluateConfirmation(
            requested = cfg,
            displayGeneration = generation,
            displayId = vdId,
            actualWidth = finalW,
            actualHeight = finalH,
            actualDpi = finalDpi,
            rotation = finalRot,
            flagTier = tier,
            effectiveFlags = finalFlags,
            strictMatch = strictMatch,
            imePolicyWarning = imeOutcome.warningCode,
            requestedFlags = flags,
        )
    }

    private fun readbackExistingDisplay(
        vd: VirtualDisplay,
        generation: Long,
        requested: DisplayConfig,
        strictMatch: Boolean,
    ): DisplayConfirmationResult? {
        val d = runCatching { vd.display }.getOrNull() ?: return null
        val vdId = d.displayId
        if (vdId <= Display.DEFAULT_DISPLAY) return null
        val info = runCatching { displayManagerProvider().getDisplayInfo(vdId) }.getOrNull()
        val w = info?.size()?.width()?.takeIf { it > 0 } ?: d.width
        val h = info?.size()?.height()?.takeIf { it > 0 } ?: d.height
        val dpi = info?.dpi()?.takeIf { it > 0 } ?: requested.dpi
        val rot = info?.rotation() ?: d.rotation
        val flags = info?.flags() ?: d.flags
        return evaluateConfirmation(
            requested = requested,
            displayGeneration = generation,
            displayId = vdId,
            actualWidth = w,
            actualHeight = h,
            actualDpi = dpi,
            rotation = rot,
            flagTier = flagTier.get(),
            effectiveFlags = flags,
            strictMatch = strictMatch,
            imePolicyWarning = lastConfirmation.get()?.imePolicyWarning,
            requestedFlags = lastRequestedFlags.get(),
        )
    }

    /** 纯逻辑建屏确认判定，供 JVM 单测覆盖 displayId<=0、尺寸不匹配与 IME 警告独立性 */
    internal fun evaluateConfirmation(
        requested: DisplayConfig,
        displayGeneration: Long,
        displayId: Int,
        actualWidth: Int,
        actualHeight: Int,
        actualDpi: Int,
        rotation: Int,
        flagTier: Int,
        effectiveFlags: Int,
        strictMatch: Boolean,
        imePolicyWarning: String?,
        requestedFlags: Int = 0,
    ): DisplayConfirmationResult {
        val flagsDesc = describeDisplayFlags(effectiveFlags, requestedFlags)
        if (displayId <= Display.DEFAULT_DISPLAY || displayGeneration <= 0L) {
            return DisplayConfirmationResult(
                ok = false,
                displayGeneration = 0L,
                displayId = DISPLAY_NONE,
                requestedWidth = requested.width,
                requestedHeight = requested.height,
                requestedDpi = requested.dpi,
                actualWidth = actualWidth,
                actualHeight = actualHeight,
                actualDpi = actualDpi,
                rotation = rotation,
                flagTier = flagTier,
                effectiveFlags = effectiveFlags,
                effectiveFlagsDesc = flagsDesc,
                configMatched = false,
                failureCode = DisplayErrorCodes.DISPLAY_CREATE_FAILED,
                failureDetail = "invalid background displayId=$displayId or generation=$displayGeneration",
                imePolicyWarning = imePolicyWarning,
            )
        }
        val orientationSwapped =
            actualWidth == requested.height && actualHeight == requested.width && requested.width != requested.height
        val sizeMatched = actualWidth == requested.width && actualHeight == requested.height
        val rotationMatched = rotation == Surface.ROTATION_0
        val geometryMismatchReason = when {
            orientationSwapped -> "ORIENTATION_SWAPPED"
            !sizeMatched -> "SIZE_MISMATCH"
            !rotationMatched -> "ROTATION_NON_ZERO"
            else -> null
        }
        val matched = geometryMismatchReason == null
        if (strictMatch && !matched) {
            return DisplayConfirmationResult(
                ok = false,
                displayGeneration = displayGeneration,
                displayId = displayId,
                requestedWidth = requested.width,
                requestedHeight = requested.height,
                requestedDpi = requested.dpi,
                actualWidth = actualWidth,
                actualHeight = actualHeight,
                actualDpi = actualDpi,
                rotation = rotation,
                flagTier = flagTier,
                effectiveFlags = effectiveFlags,
                effectiveFlagsDesc = flagsDesc,
                configMatched = false,
                failureCode = DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH,
                failureDetail = "reason=$geometryMismatchReason, requested=${requested.width}x${requested.height}@${requested.dpi}, actual=${actualWidth}x${actualHeight}@${actualDpi}, rot=$rotation",
                imePolicyWarning = imePolicyWarning,
                geometryMismatchReason = geometryMismatchReason,
            )
        }
        return DisplayConfirmationResult(
            ok = true,
            displayGeneration = displayGeneration,
            displayId = displayId,
            requestedWidth = requested.width,
            requestedHeight = requested.height,
            requestedDpi = requested.dpi,
            actualWidth = actualWidth,
            actualHeight = actualHeight,
            actualDpi = actualDpi,
            rotation = rotation,
            flagTier = flagTier,
            effectiveFlags = effectiveFlags,
            effectiveFlagsDesc = flagsDesc,
            configMatched = matched,
            failureCode = null,
            failureDetail = null,
            imePolicyWarning = imePolicyWarning,
            geometryMismatchReason = geometryMismatchReason,
        )
    }

    /**
     * VD-02：非受信任虚拟屏 IME 隐藏策略兼容处理器。
     * 1. API < 31 无 HIDE 档，静默跳过；
     * 2. 请求或实际 display flags 不含 TRUSTED 时直接按能力跳过并仅记录单次显式警告，
     *    避免进入反射包装触发 SecurityException 错误刷屏；
     * 3. 即便带 TRUSTED 仍被 ROM 抛出 SecurityException，也降级为单次显式警告，不掩盖后续建屏/窗口/出帧错误。
     */
    internal fun applyImeHidePolicy(
        sdkInt: Int,
        displayId: Int,
        requestedFlags: Int,
        effectiveDisplayFlags: Int?,
        warnedOnce: AtomicBoolean = imeUntrustedWarnedOnce,
        logWarn: (String) -> Unit = { Ln.w(it) },
        invokeSetHide: () -> Unit,
    ): ImePolicyResult {
        if (sdkInt < AndroidVersions.API_31_ANDROID_12) {
            return ImePolicyResult(applied = false, skipped = true, warningCode = null, detail = "api_below_31")
        }
        val trustedRequested = (requestedFlags and VIRTUAL_DISPLAY_FLAG_TRUSTED) != 0
        val trustedEffective = effectiveDisplayFlags == null || (effectiveDisplayFlags and DISPLAY_FLAG_TRUSTED) != 0
        if (!trustedRequested || !trustedEffective) {
            if (warnedOnce.compareAndSet(false, true)) {
                logWarn(
                    "VD-02 [$IME_WARNING_UNTRUSTED_SKIPPED]: display $displayId is untrusted " +
                        "(sdk=$sdkInt, reqTrusted=$trustedRequested, effTrusted=$trustedEffective), " +
                        "skipping setDisplayImePolicy(HIDE); non-fatal and unrelated to white-screen rendering",
                )
            }
            return ImePolicyResult(
                applied = false,
                skipped = true,
                warningCode = IME_WARNING_UNTRUSTED_SKIPPED,
                detail = "untrusted_display_skipped",
            )
        }
        return try {
            invokeSetHide()
            ImePolicyResult(applied = true, skipped = false, warningCode = null, detail = "applied")
        } catch (t: Throwable) {
            val root = if (t is InvocationTargetException && t.targetException != null) t.targetException else t
            val isSecurity = root is SecurityException
            val code = if (isSecurity) IME_WARNING_UNTRUSTED_SKIPPED else null
            if (!isSecurity || warnedOnce.compareAndSet(false, true)) {
                logWarn(
                    "VD-02 [${code ?: "IME_POLICY_FAILED"}]: setDisplayImePolicy(HIDE) on display $displayId " +
                        "downgraded: ${root.message}",
                )
            }
            ImePolicyResult(
                applied = false,
                skipped = false,
                warningCode = code,
                detail = root.message ?: root.javaClass.simpleName,
            )
        }
    }

    /** 优先采用 DisplayInfo.renderFrameRate，无效时兜底 Display.refreshRate */
    internal fun resolveRenderFrameRate(displayInfoRate: Float, displayRefreshRate: Float): Float = when {
        displayInfoRate > 0f && displayInfoRate.isFinite() -> displayInfoRate
        displayRefreshRate > 0f && displayRefreshRate.isFinite() -> displayRefreshRate
        else -> -1f
    }

    /** 部分 ROM 会悄悄不给申请的 flag */
    private fun logEffective(
        vdId: Int,
        requested: Int,
        displayFlags: Int,
        runtimeDiag: VirtualDisplayRuntimeDiagnostics,
    ) {
        val groupId = runtimeDiag.displayGroupId
        Ln.i(
            "VD effective: displayId=$vdId, group=$groupId" +
                ", createPath=${runtimeDiag.creationPath}" +
                ", reqHz=${runtimeDiag.requestedRefreshRate}" +
                ", renderHz=${runtimeDiag.renderFrameRate}" +
                ", flags=${describeDisplayFlags(displayFlags, requested)}",
        )
        if (isOwnDisplayGroupMissed(requested, groupId)) {
            Ln.w("VD requested OWN_DISPLAY_GROUP but landed in group 0, it will follow the main screen power state")
        }
    }

    internal fun isOwnDisplayGroupMissed(requested: Int, groupId: Int): Boolean =
        requested and VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP != 0 && groupId == 0

    /**
     * 格式化虚拟屏标志位描述：
     * - 当传入建屏请求位 [requestedFlags]（`DisplayManager.VIRTUAL_DISPLAY_FLAG_*`）时，同步输出 `baseFlags()`
     *   对应的基础能力名称（`PUBLIC`/`OWN_CONTENT_ONLY`/`SUPPORTS_TOUCH`/`DESTROY_CONTENT_ON_REMOVAL` 等），
     *   避免 API 30 兼容屏因这些基础位不映射至 `Display.FLAG_*` 而误导显示为 `[]`；
     * - 同时解码 `android.view.Display.FLAG_*` 的基础位（0..6）与隐藏位（7..12），按稳定顺序去重输出。
     */
    internal fun describeDisplayFlags(flags: Int, requestedFlags: Int = 0): String {
        val names = LinkedHashSet<String>()
        if (requestedFlags != 0) {
            if (requestedFlags and VIRTUAL_DISPLAY_FLAG_PUBLIC != 0) names += "PUBLIC"
            if (requestedFlags and VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY != 0) names += "OWN_CONTENT_ONLY"
            if (requestedFlags and VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH != 0) names += "SUPPORTS_TOUCH"
            if (requestedFlags and VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL != 0) {
                names += "DESTROY_CONTENT_ON_REMOVAL"
            }
            if (requestedFlags and VIRTUAL_DISPLAY_FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS != 0) {
                names += "SHOULD_SHOW_SYSTEM_DECORATIONS"
            }
        }
        val displayBits = listOf(
            1 shl 0 to "SUPPORTS_PROTECTED_BUFFERS",
            1 shl 1 to "SECURE",
            1 shl 2 to "PRIVATE",
            1 shl 3 to "PRESENTATION",
            1 shl 4 to "ROUND",
            1 shl 5 to "CAN_SHOW_WITH_INSECURE_KEYGUARD",
            1 shl 6 to "SHOULD_SHOW_SYSTEM_DECORATIONS",
            1 shl 7 to "TRUSTED",
            1 shl 8 to "OWN_DISPLAY_GROUP",
            1 shl 9 to "ALWAYS_UNLOCKED",
            1 shl 10 to "TOUCH_FEEDBACK_DISABLED",
            1 shl 11 to "OWN_FOCUS",
            1 shl 12 to "STEAL_TOP_FOCUS_DISABLED",
        )
        for ((bit, name) in displayBits) {
            if (flags and bit != 0) {
                names += name
            }
        }
        return names.joinToString(prefix = "[", postfix = "]")
    }

    /** 不加 PRESENTATION：会被别的应用当成投屏目标 */
    internal fun baseFlags(): Int {
        var flags = (VIRTUAL_DISPLAY_FLAG_PUBLIC
                or VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
                or VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH)

        if (VD_DESTROY_CONTENT) {
            flags = flags or VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL
        }
        if (VD_SYSTEM_DECORATIONS) {
            flags = flags or VIRTUAL_DISPLAY_FLAG_SHOULD_SHOW_SYSTEM_DECORATIONS
        }
        return flags
    }

    /**
     * 只在 SecurityException 时逐级降档，不再把 `DEVICE_DISPLAY_GROUP` / `OWN_FOCUS` 与
     * `OWN_DISPLAY_GROUP` / `ALWAYS_UNLOCKED` 全捆绑于单档一刀切：
     * - 先保留独立显示组与免锁屏（逐次剥离 `DEVICE_DISPLAY_GROUP` → `OWN_FOCUS` → `STEAL_TOP_FOCUS_DISABLED`），
     *   挽救仅拒绝 `CREATE_VIRTUAL_DEVICE` 或 `OWN_FOCUS` 的 ROM；
     * - 末档给 Shell 缺 `ADD_TRUSTED_DISPLAY` 的 Android 15 QPR2+（兼容档）：留在 group 0，熄屏锁屏随主屏停；
     * - 开启 [focusBoost] 时，API 34+ 首档尝试省略 `STEAL_TOP_FOCUS_DISABLED` 以规避 VRR 后台降频，
     *   被系统拒绝时先回退至带 `STEAL_TOP_FOCUS_DISABLED` 的安全档位再逐级降档。
     */
    internal fun flagTiers(sdkInt: Int, focusBoost: Boolean = false): Array<IntArray> = when {
        sdkInt >= AndroidVersions.API_34_ANDROID_14 && focusBoost -> arrayOf(
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
                VIRTUAL_DISPLAY_FLAG_OWN_FOCUS,
                VIRTUAL_DISPLAY_FLAG_DEVICE_DISPLAY_GROUP,
            ),
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
                VIRTUAL_DISPLAY_FLAG_OWN_FOCUS,
                VIRTUAL_DISPLAY_FLAG_DEVICE_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED,
            ),
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
                VIRTUAL_DISPLAY_FLAG_OWN_FOCUS,
                VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED,
            ),
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
                VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED,
            ),
            // 中间兼容档：部分 ROM/模拟器拒绝 shell 的 TRUSTED 但放行 OWN_DISPLAY_GROUP，避免直接退回共享主屏组 0
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
            ),
            intArrayOf(VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED),
        )

        sdkInt >= AndroidVersions.API_34_ANDROID_14 -> arrayOf(
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
                VIRTUAL_DISPLAY_FLAG_OWN_FOCUS,
                VIRTUAL_DISPLAY_FLAG_DEVICE_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED,
            ),
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
                VIRTUAL_DISPLAY_FLAG_OWN_FOCUS,
                VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED,
            ),
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
                VIRTUAL_DISPLAY_FLAG_STEAL_TOP_FOCUS_DISABLED,
            ),
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
            ),
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
            ),
            intArrayOf(VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED),
        )

        sdkInt >= AndroidVersions.API_33_ANDROID_13 -> arrayOf(
            intArrayOf(
                VIRTUAL_DISPLAY_FLAG_TRUSTED,
                VIRTUAL_DISPLAY_FLAG_OWN_DISPLAY_GROUP,
                VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED,
                VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED,
            ),
            intArrayOf(VIRTUAL_DISPLAY_FLAG_TOUCH_FEEDBACK_DISABLED),
        )

        // Android 11-12（API 30-32）已支持 VIRTUAL_DISPLAY_FLAG_TRUSTED，首档尝试申请以缓解非受信任辅屏白屏/丢焦点，
        // 遇 SecurityException 自动回退至仅基础标志的 intArrayOf() 兼容档。
        sdkInt >= AndroidVersions.API_30_ANDROID_11 -> arrayOf(
            intArrayOf(VIRTUAL_DISPLAY_FLAG_TRUSTED),
            intArrayOf(),
        )

        else -> arrayOf(intArrayOf())
    }

    internal fun <P, T> createWithFallback(
        tiers: List<P>,
        describe: (P) -> String = { it.toString() },
        create: (P) -> T,
    ): Pair<Int, T> {
        for ((index, tier) in tiers.withIndex()) {
            try {
                return index to create(tier)
            } catch (e: SecurityException) {
                if (index == tiers.lastIndex) throw e
                Ln.w("createVirtualDisplay rejected at tier $index (${describe(tier)}): ${e.message}")
            }
        }
        throw IllegalArgumentException("no flag tier")
    }
}
