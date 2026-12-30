package com.aliothmoon.maafw.remote.internal

import android.os.Build
import android.view.Display
import android.view.Surface
import androidx.annotation.VisibleForTesting
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.VirtualDisplayBackendMode
import com.aliothmoon.maafw.constant.VirtualDisplayStatus
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager.DisplayConfig
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager.DisplayConfirmationResult
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager.VirtualDisplayRuntimeDiagnostics
import com.aliothmoon.maafw.runner.DisplayDiagnosticsSnapshot
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import com.aliothmoon.maafw.third.Ln

/**
 * 后台虚拟屏在 Auto（优先 Legacy，Android 14+ 失败自动回退 VDM）、Legacy 与 VDM（Android 14+）间分流，同一时刻最多一个在跑
 *
 * - Auto（默认）：优先尝试 Legacy，若 Legacy 建屏失败且本机支持 Android 14+ VDM，则清理残余状态并自动回退 VDM；
 * - Legacy：严格走 DisplayManager，不自动切 VDM；
 * - VDM：严格建独立显示组，失败不静默回退到 Legacy；
 * 同时对外透传代次追踪、帧探针与 `display.json` 实测诊断，确保本仓定制能力在各档后端下等价生效。
 */
object BackgroundDisplay {
    private const val TAG = "BackgroundDisplay"

    private enum class ActiveBackend { NONE, LEGACY, VDM }

    internal interface BackendOps {
        fun startLegacy(): Int
        fun stopLegacy()
        fun setLegacyResolution(width: Int, height: Int, dpi: Int)
        fun legacyDisplayId(): Int
        fun legacyConfig(): DisplayConfig
        fun legacyFlagTier(): Int
        fun legacyDisplayGroupId(): Int
        fun legacyHasOwnFocus(): Boolean
        fun legacyIsTrusted(): Boolean = true

        fun isVdmSupported(): Boolean
        fun startVdm(): Int
        fun stopVdm()
        fun setVdmResolution(width: Int, height: Int, dpi: Int)
        fun vdmDisplayId(): Int
        fun vdmConfig(): DisplayConfig
        fun vdmFlagTier(): Int
        fun vdmDisplayGroupId(): Int
        fun vdmHasOwnFocus(): Boolean
        fun vdmIsTrusted(): Boolean = true
    }

    private object SystemBackendOps : BackendOps {
        override fun startLegacy(): Int = VirtualDisplayManager.start()
        override fun stopLegacy() = VirtualDisplayManager.stop()
        override fun setLegacyResolution(width: Int, height: Int, dpi: Int) =
            VirtualDisplayManager.setResolution(width, height, dpi)
        override fun legacyDisplayId(): Int = VirtualDisplayManager.getDisplayId()
        override fun legacyConfig(): DisplayConfig = VirtualDisplayManager.getConfig()
        override fun legacyFlagTier(): Int = VirtualDisplayManager.getFlagTier()
        override fun legacyDisplayGroupId(): Int = VirtualDisplayManager.getDisplayGroupId()
        override fun legacyHasOwnFocus(): Boolean = VirtualDisplayManager.hasOwnFocus()
        override fun legacyIsTrusted(): Boolean = VirtualDisplayManager.isTrusted()

        override fun isVdmSupported(): Boolean =
            Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14 && VdmDisplayController.isSupported()

        override fun startVdm(): Int =
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) VdmDisplayController.start()
            else DefaultDisplayConfig.DISPLAY_NONE

        override fun stopVdm() {
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) {
                VdmDisplayController.stop()
            }
        }

        override fun setVdmResolution(width: Int, height: Int, dpi: Int) {
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) {
                VdmDisplayController.setResolution(width, height, dpi)
            }
        }

        override fun vdmDisplayId(): Int =
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) VdmDisplayController.getDisplayId()
            else DefaultDisplayConfig.DISPLAY_NONE

        override fun vdmConfig(): DisplayConfig =
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) VdmDisplayController.getConfig()
            else VirtualDisplayManager.getConfig()

        override fun vdmFlagTier(): Int =
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) VdmDisplayController.getFlagTier()
            else VirtualDisplayManager.FLAG_TIER_NONE

        override fun vdmDisplayGroupId(): Int =
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) VdmDisplayController.getDisplayGroupId()
            else VirtualDisplayManager.DISPLAY_GROUP_UNKNOWN

        override fun vdmHasOwnFocus(): Boolean =
            Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14 && VdmDisplayController.hasOwnFocus()

        override fun vdmIsTrusted(): Boolean =
            Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14 && VdmDisplayController.isTrusted()
    }

    @VisibleForTesting
    internal var ops: BackendOps = SystemBackendOps

    @VisibleForTesting
    internal var sdkInt: () -> Int = { Build.VERSION.SDK_INT }

    /** 换后端前须先 [stop] */
    @Volatile
    var backendMode = VirtualDisplayBackendMode.AUTO

    @Volatile
    private var activeBackend = ActiveBackend.NONE

    @Volatile
    private var lastAttemptedBackend = ActiveBackend.NONE

    fun start(): Int = synchronized(DisplayLifecycle.lock) {
        when (effectiveMode()) {
            VirtualDisplayBackendMode.VDM -> startVdmStrict()
            VirtualDisplayBackendMode.AUTO -> startAutoLegacyFirst()
            else -> startLegacy()
        }
    }

    fun ensureConfiguredDisplay(
        width: Int,
        height: Int,
        dpi: Int,
        strictMatch: Boolean = true,
        verifyComposing: Boolean = true,
    ): DisplayConfirmationResult = synchronized(DisplayLifecycle.lock) {
        when (effectiveMode()) {
            VirtualDisplayBackendMode.VDM -> ensureVdmDisplayStrict(width, height, dpi, strictMatch, verifyComposing)
            VirtualDisplayBackendMode.AUTO -> ensureAutoDisplayLegacyFirst(width, height, dpi, strictMatch, verifyComposing)
            else -> ensureLegacyDisplay(width, height, dpi, strictMatch, verifyComposing)
        }
    }

    fun stop(): Unit = synchronized(DisplayLifecycle.lock) {
        ops.stopLegacy()
        if (canUseVdmApi()) {
            ops.stopVdm()
        }
        activeBackend = ActiveBackend.NONE
    }

    /** Android 14 以下只接受 AUTO/LEGACY（自动落到 LEGACY）；14+ 旧屏还在时拒绝切换，由 App 侧先关屏再重试 */
    fun setBackendMode(mode: Int): Boolean = synchronized(DisplayLifecycle.lock) {
        val label = backendModeLabel(mode) ?: return@synchronized false
        if (mode == VirtualDisplayBackendMode.VDM && !canUseVdmApi()) return@synchronized false
        val target = if (canUseVdmApi()) mode else VirtualDisplayBackendMode.LEGACY
        val current = effectiveMode()
        if (current == target) {
            backendMode = target
            return@synchronized true
        }
        val activeId = displayId()
        if (activeId != DefaultDisplayConfig.DISPLAY_NONE) {
            Ln.w("$TAG: refuse backend switch ${backendModeLabel(current)} -> $label while displayId=$activeId is active")
            return@synchronized false
        }
        stop()
        backendMode = target
        Ln.i("$TAG: virtual display backend=$label")
        true
    }

    fun setResolution(width: Int, height: Int, dpi: Int): Unit = synchronized(DisplayLifecycle.lock) {
        ops.setLegacyResolution(width, height, dpi)
        if (canUseVdmApi()) {
            ops.setVdmResolution(width, height, dpi)
        }
    }

    fun displayId(): Int = when (activeBackend) {
        ActiveBackend.VDM -> ops.vdmDisplayId()
        ActiveBackend.LEGACY -> ops.legacyDisplayId()
        ActiveBackend.NONE -> DefaultDisplayConfig.DISPLAY_NONE
    }

    fun displayGeneration(): Long = VirtualDisplayManager.getDisplayGeneration()

    fun flagTier(): Int = status().flagTier

    fun config(): DisplayConfig = when (activeBackend) {
        ActiveBackend.VDM -> ops.vdmConfig()
        else -> ops.legacyConfig()
    }

    fun stillComposes(): Boolean = when (activeBackend) {
        ActiveBackend.VDM ->
            Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14 && VdmDisplayController.stillComposes()

        ActiveBackend.LEGACY -> VirtualDisplayManager.stillComposes()
        ActiveBackend.NONE -> false
    }

    fun lastConfirmation(): DisplayConfirmationResult? = when (activeBackend) {
        ActiveBackend.VDM ->
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) VdmDisplayController.getLastConfirmation()
            else null

        ActiveBackend.LEGACY -> VirtualDisplayManager.getLastConfirmation()
        ActiveBackend.NONE -> when {
            (lastAttemptedBackend == ActiveBackend.VDM || effectiveMode() == VirtualDisplayBackendMode.VDM) &&
                Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14 ->
                VdmDisplayController.getLastConfirmation()

            else -> VirtualDisplayManager.getLastConfirmation()
        }
    }

    fun lastRuntimeDiagnostics(): VirtualDisplayRuntimeDiagnostics? = when (activeBackend) {
        ActiveBackend.VDM ->
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) {
                VdmDisplayController.getLastRuntimeDiagnostics()
            } else {
                null
            }

        ActiveBackend.LEGACY -> VirtualDisplayManager.getLastRuntimeDiagnostics()
        ActiveBackend.NONE -> null
    }

    fun refreshReadback(strictMatch: Boolean = true): DisplayConfirmationResult? = when (activeBackend) {
        ActiveBackend.VDM ->
            if (Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14) {
                VdmDisplayController.refreshReadback(strictMatch)
            } else {
                null
            }

        ActiveBackend.LEGACY -> VirtualDisplayManager.refreshReadback(strictMatch)
        ActiveBackend.NONE -> null
    }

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
    ): DisplayDiagnosticsSnapshot = VirtualDisplayManager.buildDiagnosticsSnapshotForState(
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
        cfg = config(),
        confirm = refreshReadback(strictMatch = strictMatchRequested) ?: lastConfirmation(),
        activeGen = displayGeneration(),
        activeId = displayId(),
        runtimeDiag = lastRuntimeDiagnostics(),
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

    fun status(): VirtualDisplayStatus = when (activeBackend) {
        ActiveBackend.VDM -> VirtualDisplayStatus(
            displayId = ops.vdmDisplayId(),
            usingVdm = true,
            flagTier = ops.vdmFlagTier(),
            displayGroupId = ops.vdmDisplayGroupId(),
            hasOwnFocus = ops.vdmHasOwnFocus(),
            effTrusted = ops.vdmIsTrusted(),
        )

        ActiveBackend.LEGACY -> VirtualDisplayStatus(
            displayId = ops.legacyDisplayId(),
            usingVdm = false,
            flagTier = ops.legacyFlagTier(),
            displayGroupId = ops.legacyDisplayGroupId(),
            hasOwnFocus = ops.legacyHasOwnFocus(),
            effTrusted = ops.legacyIsTrusted(),
        )

        ActiveBackend.NONE -> VirtualDisplayStatus(
            displayId = DefaultDisplayConfig.DISPLAY_NONE,
            usingVdm = backendMode == VirtualDisplayBackendMode.VDM && canUseVdmApi(),
            flagTier = VirtualDisplayManager.FLAG_TIER_NONE,
            displayGroupId = VirtualDisplayManager.DISPLAY_GROUP_UNKNOWN,
            hasOwnFocus = false,
            effTrusted = null,
        )
    }

    fun isTrusted(): Boolean = status().effTrusted == true

    /**
     * 判断指定虚拟屏是否正处于无独立焦点/降档兼容态（!effTrusted || displayGroupId == 0），
     * 用于严格隔离华为等 API 30-32 降档兼容自愈路径，绝不影响高版本可信独立显示组虚拟屏。
     */
    fun isUntrustedOrSharedGroupActive(expectedDisplayId: Int = displayId()): Boolean {
        if (expectedDisplayId <= Display.DEFAULT_DISPLAY) return false
        val current = status()
        return current.displayId == expectedDisplayId && current.isUntrustedOrSharedGroup
    }

    @VisibleForTesting
    internal fun resetForTest() {
        backendMode = VirtualDisplayBackendMode.AUTO
        activeBackend = ActiveBackend.NONE
        lastAttemptedBackend = ActiveBackend.NONE
        ops = SystemBackendOps
        sdkInt = { Build.VERSION.SDK_INT }
    }

    private fun startLegacy(): Int {
        lastAttemptedBackend = ActiveBackend.LEGACY
        val id = ops.startLegacy()
        activeBackend = if (id != DefaultDisplayConfig.DISPLAY_NONE) ActiveBackend.LEGACY else ActiveBackend.NONE
        return id
    }

    // Auto 模式：优先尝试 Legacy，失败且 Android 14+ VDM 可用时清理残余状态并自动回退 VDM。
    private fun startAutoLegacyFirst(): Int {
        val legacyId = startLegacy()
        if (legacyId != DefaultDisplayConfig.DISPLAY_NONE) {
            return legacyId
        }
        if (!canUseVdmApi() || !ops.isVdmSupported()) {
            return DefaultDisplayConfig.DISPLAY_NONE
        }
        Ln.w("$TAG: AUTO mode legacy virtual display start failed, falling back to VDM")
        ops.stopLegacy()
        return startVdmStrict()
    }

    private fun ensureLegacyDisplay(
        width: Int,
        height: Int,
        dpi: Int,
        strictMatch: Boolean,
        verifyComposing: Boolean,
    ): DisplayConfirmationResult {
        lastAttemptedBackend = ActiveBackend.LEGACY
        val result = VirtualDisplayManager.ensureConfiguredDisplay(width, height, dpi, strictMatch, verifyComposing)
        activeBackend = if (result.ok && result.displayId > Display.DEFAULT_DISPLAY) {
            ActiveBackend.LEGACY
        } else {
            ActiveBackend.NONE
        }
        return result
    }

    private fun ensureAutoDisplayLegacyFirst(
        width: Int,
        height: Int,
        dpi: Int,
        strictMatch: Boolean,
        verifyComposing: Boolean,
    ): DisplayConfirmationResult {
        val legacyResult = ensureLegacyDisplay(width, height, dpi, strictMatch, verifyComposing)
        if (legacyResult.ok && legacyResult.displayId > Display.DEFAULT_DISPLAY) {
            return legacyResult
        }
        if (!canUseVdmApi() || !ops.isVdmSupported()) {
            return legacyResult
        }
        Ln.w(
            "$TAG: AUTO mode legacy ensureConfiguredDisplay failed (${legacyResult.failureCode ?: "unknown"}), falling back to VDM",
        )
        ops.stopLegacy()
        return ensureVdmDisplayStrict(width, height, dpi, strictMatch, verifyComposing)
    }

    // 显式选 VDM 就要独立显示组，失败不回退 Legacy
    private fun startVdmStrict(): Int {
        lastAttemptedBackend = ActiveBackend.VDM
        if (!ops.isVdmSupported()) {
            Ln.e("$TAG: VDM start failed: VDM services unavailable")
            activeBackend = ActiveBackend.NONE
            return DefaultDisplayConfig.DISPLAY_NONE
        }
        val id = runCatching { ops.startVdm() }
            .onFailure { Ln.e("$TAG: VDM start failed: ${it.message}") }
            .getOrDefault(DefaultDisplayConfig.DISPLAY_NONE)
        activeBackend = if (id != DefaultDisplayConfig.DISPLAY_NONE) ActiveBackend.VDM else ActiveBackend.NONE
        return id
    }

    private fun ensureVdmDisplayStrict(
        width: Int,
        height: Int,
        dpi: Int,
        strictMatch: Boolean,
        verifyComposing: Boolean,
    ): DisplayConfirmationResult {
        lastAttemptedBackend = ActiveBackend.VDM
        if (Build.VERSION.SDK_INT < AndroidVersions.API_34_ANDROID_14 || !ops.isVdmSupported()) {
            Ln.e("$TAG: VDM start failed: VDM services unavailable")
            activeBackend = ActiveBackend.NONE
            return DisplayConfirmationResult(
                ok = false,
                displayGeneration = 0L,
                displayId = DefaultDisplayConfig.DISPLAY_NONE,
                requestedWidth = width,
                requestedHeight = height,
                requestedDpi = dpi,
                actualWidth = 0,
                actualHeight = 0,
                actualDpi = 0,
                rotation = Surface.ROTATION_0,
                flagTier = VirtualDisplayManager.FLAG_TIER_NONE,
                effectiveFlags = 0,
                effectiveFlagsDesc = "[]",
                configMatched = false,
                failureCode = DisplayErrorCodes.DISPLAY_CREATE_FAILED,
                failureDetail = "VDM services unavailable",
            )
        }
        val result = VdmDisplayController.ensureConfiguredDisplay(
            width = width,
            height = height,
            dpi = dpi,
            strictMatch = strictMatch,
            verifyComposing = verifyComposing,
        )
        activeBackend = if (result.ok && result.displayId > Display.DEFAULT_DISPLAY) {
            ActiveBackend.VDM
        } else {
            ActiveBackend.NONE
        }
        return result
    }

    private fun backendModeLabel(mode: Int): String? = when (mode) {
        VirtualDisplayBackendMode.AUTO -> "AUTO"
        VirtualDisplayBackendMode.LEGACY -> "LEGACY"
        VirtualDisplayBackendMode.VDM -> "VDM"
        else -> null
    }

    private fun effectiveMode(): Int =
        if (canUseVdmApi()) backendMode else VirtualDisplayBackendMode.LEGACY

    private fun canUseVdmApi(): Boolean = sdkInt() >= AndroidVersions.API_34_ANDROID_14
}
