package com.aliothmoon.maafw.remote.internal

import android.annotation.SuppressLint
import android.companion.AssociationInfo
import android.hardware.display.VirtualDisplay
import android.hardware.display.VirtualDisplayConfig
import android.os.Build
import android.os.Process
import android.os.SystemClock
import android.system.Os
import android.view.Display
import android.view.Surface
import androidx.annotation.RequiresApi
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager.DisplayConfig
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager.DisplayConfirmationResult
import com.aliothmoon.maafw.remote.internal.VirtualDisplayManager.VirtualDisplayRuntimeDiagnostics
import com.aliothmoon.maafw.runner.DisplayErrorCodes
import com.aliothmoon.maafw.runner.DisplayResolutionValidationResult
import com.aliothmoon.maafw.runner.DisplayResolutionValidator
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import com.aliothmoon.maafw.third.wrappers.VirtualDeviceManager.VirtualDevice
import com.aliothmoon.maafw.third.wrappers.WindowManager
import java.util.Locale
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference

/** Android 14+ 借 VirtualDevice 建后台虚拟屏，拿独立显示组；进程须一直是 shell */
@RequiresApi(AndroidVersions.API_34_ANDROID_14)
object VdmDisplayController {
    private const val TAG = "VdmDisplay"

    // uid 已校验为 2000，只会在 user 0
    private const val USER_ID = 0
    private const val DEVICE_ID_INVALID = -1
    private const val STREAMING_PROFILE = "android.app.role.COMPANION_DEVICE_APP_STREAMING"
    private const val ASSOCIATION_TIMEOUT_MS = 17_000L
    private const val DISPLAY_TIMEOUT_MS = 1_000L
    private const val POLL_MS = 100L

    private const val FLAG_SUPPORTS_TOUCH = 1 shl 6
    private const val FLAG_DESTROY_CONTENT_ON_REMOVAL = 1 shl 8
    private const val FLAG_TRUSTED = 1 shl 10
    private const val FLAG_TOUCH_FEEDBACK_DISABLED = 1 shl 13
    private const val FLAG_OWN_FOCUS = 1 shl 14
    private const val FLAG_STEAL_TOP_FOCUS_DISABLED = 1 shl 16

    // 14 的 VDM 不自带 TOUCH_FEEDBACK_DISABLED
    private const val BASE_FLAGS =
        FLAG_SUPPORTS_TOUCH or FLAG_DESTROY_CONTENT_ON_REMOVAL or FLAG_TOUCH_FEEDBACK_DISABLED
    private const val TRUSTED_FLAGS = FLAG_TRUSTED or FLAG_OWN_FOCUS or FLAG_STEAL_TOP_FOCUS_DISABLED

    internal data class Tier(val alwaysUnlocked: Boolean, val trusted: Boolean) {
        val flags: Int get() = if (trusted) BASE_FLAGS or TRUSTED_FLAGS else BASE_FLAGS
    }

    /** 缺 ADD_ALWAYS_UNLOCKED_DISPLAY 或 ADD_TRUSTED_DISPLAY 时逐档降，锁屏照跑优先于独立焦点 */
    internal val tiers = listOf(
        Tier(alwaysUnlocked = true, trusted = true),
        Tier(alwaysUnlocked = true, trusted = false),
        Tier(alwaysUnlocked = false, trusted = true),
        Tier(alwaysUnlocked = false, trusted = false),
    )

    private class Session(
        val device: VirtualDevice,
        val display: VirtualDisplay,
        val surface: Surface,
        val requestedFlags: Int,
    )

    private val config = AtomicReference(DisplayConfig())

    // 读路径不进锁：start 可能卡在等关联上
    private val displayId = AtomicInteger(DefaultDisplayConfig.DISPLAY_NONE)
    private val flagTier = AtomicInteger(VirtualDisplayManager.FLAG_TIER_NONE)
    private val displayGroupId = AtomicInteger(VirtualDisplayManager.DISPLAY_GROUP_UNKNOWN)
    private val ownFocus = AtomicBoolean(false)
    private val trusted = AtomicBoolean(false)
    private val lastConfirmation = AtomicReference<DisplayConfirmationResult?>()
    private val lastRuntimeDiagnostics = AtomicReference<VirtualDisplayRuntimeDiagnostics?>()
    private val imeUntrustedWarnedOnce = AtomicBoolean(false)
    private var session: Session? = null

    // 本进程建过或复用过关联，stop 时拆掉
    private var associated = false

    private val address: String by lazy { addressFor(BuildConfig.APPLICATION_ID) }

    internal fun addressFor(applicationId: String = BuildConfig.APPLICATION_ID): String {
        val hash = 31 * applicationId.hashCode() + USER_ID
        return String.format(
            Locale.ROOT,
            "02:4D:41:%02X:%02X:%02X",
            hash ushr 16 and 0xff,
            hash ushr 8 and 0xff,
            hash and 0xff,
        )
    }

    fun getDisplayId(): Int = displayId.get()

    fun getConfig(): DisplayConfig = config.get()

    fun getFlagTier(): Int = flagTier.get()

    fun getDisplayGroupId(): Int = displayGroupId.get()

    fun hasOwnFocus(): Boolean = ownFocus.get()

    fun isTrusted(): Boolean = trusted.get()

    fun getLastConfirmation(): DisplayConfirmationResult? = lastConfirmation.get()

    fun getLastRuntimeDiagnostics(): VirtualDisplayRuntimeDiagnostics? = lastRuntimeDiagnostics.get()

    fun isSupported(): Boolean =
        Process.myUid() == Process.SHELL_UID &&
            Os.geteuid() == Process.SHELL_UID &&
            ServiceManager.hasVdmServices()

    /** 检测当前复用中的 VDM 虚拟屏是否仍在向原生采集 Surface 正常合成出帧 */
    fun stillComposes(): Boolean = synchronized(DisplayLifecycle.lock) {
        val active = session ?: return@synchronized false
        val cfg = config.get()
        DisplayFrameProbe.stillComposes(active.display, active.surface, cfg.width, cfg.height)
    }

    /** 分辨率变了只拆显示、留关联，紧接着的 [start] / [ensureConfiguredDisplay] 按新配置重建 */
    fun setResolution(width: Int, height: Int, dpi: Int): Unit = synchronized(DisplayLifecycle.lock) {
        val validation = DisplayResolutionValidator.validate(width, height, dpi)
        if (validation is DisplayResolutionValidationResult.Invalid) {
            Ln.e("$TAG: setResolution rejected (${validation.code}): ${validation.message}")
            return@synchronized
        }
        val newConfig = DisplayConfig(width, height, dpi)
        if (config.getAndSet(newConfig) == newConfig) return@synchronized
        val active = session ?: return@synchronized
        Ln.i("$TAG: resolution changed to ${width}x${height}@$dpi, release displayId=${displayId.get()}")
        close(active)
    }

    fun start(): Int = synchronized(DisplayLifecycle.lock) {
        val cfg = config.get()
        ensureConfiguredDisplayInternal(
            width = cfg.width,
            height = cfg.height,
            dpi = cfg.dpi,
            strictMatch = false,
            verifyComposing = false,
            rethrowFailure = true,
        ).displayId
    }

    /**
     * 建屏并回读实测确认结果（与 Legacy `VirtualDisplayManager.ensureConfiguredDisplay` 同契约）：
     * - 仅当活跃 VDM 会话存活、displayId > 0、尺寸/DPI/旋转一致且仍在正常合成出帧时复用；
     * - 否则释放旧显示并递增全局共享 `displayGeneration` 重建，绝不返回 Display #0。
     */
    fun ensureConfiguredDisplay(
        width: Int,
        height: Int,
        dpi: Int,
        strictMatch: Boolean = true,
        verifyComposing: Boolean = true,
    ): DisplayConfirmationResult = synchronized(DisplayLifecycle.lock) {
        ensureConfiguredDisplayInternal(
            width = width,
            height = height,
            dpi = dpi,
            strictMatch = strictMatch,
            verifyComposing = verifyComposing,
            rethrowFailure = false,
        )
    }

    fun refreshReadback(strictMatch: Boolean = true): DisplayConfirmationResult? = synchronized(DisplayLifecycle.lock) {
        val active = session ?: return@synchronized null
        val currentGen = VirtualDisplayManager.getDisplayGeneration()
        if (currentGen <= 0L) return@synchronized null
        val prev = lastConfirmation.get()
        val probe = readbackExistingDisplay(active, currentGen, config.get(), strictMatch) ?: return@synchronized null
        val finalResult = if (
            VirtualDisplayManager.shouldBumpGenerationOnGeometryChange(
                prev,
                probe.actualWidth,
                probe.actualHeight,
                probe.rotation,
            )
        ) {
            val bumpedGen = VirtualDisplayManager.activateNextGeneration(probe.displayId)
            VirtualDisplayManager.notifyNativeGeneration(bumpedGen)
            Ln.w(
                "$TAG: geometry changed (${prev?.actualWidth}x${prev?.actualHeight} rot=${prev?.rotation} -> " +
                    "${probe.actualWidth}x${probe.actualHeight} rot=${probe.rotation}), bumped generation $currentGen -> $bumpedGen",
            )
            probe.copy(displayGeneration = bumpedGen)
        } else {
            probe
        }
        lastConfirmation.set(finalResult)
        finalResult
    }

    private fun ensureConfiguredDisplayInternal(
        width: Int,
        height: Int,
        dpi: Int,
        strictMatch: Boolean,
        verifyComposing: Boolean,
        rethrowFailure: Boolean,
    ): DisplayConfirmationResult {
        val validation = DisplayResolutionValidator.validate(width, height, dpi)
        if (validation is DisplayResolutionValidationResult.Invalid) {
            val failed = DisplayConfirmationResult(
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
                failureCode = DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH,
                failureDetail = "${validation.code.name}: ${validation.message}",
            )
            lastConfirmation.set(failed)
            return failed
        }

        val targetConfig = DisplayConfig(width, height, dpi)
        session?.let { active ->
            val currentId = displayId.get()
            val currentGen = VirtualDisplayManager.getDisplayGeneration()
            if (active.display.display.isValid && currentId > Display.DEFAULT_DISPLAY && currentGen > 0L && config.get() == targetConfig) {
                val readback = readbackExistingDisplay(active, currentGen, targetConfig, strictMatch)
                if (readback != null && readback.ok && readback.rotation == Surface.ROTATION_0) {
                    val alive = !verifyComposing || DisplayFrameProbe.stillComposes(
                        active.display,
                        active.surface,
                        targetConfig.width,
                        targetConfig.height,
                    )
                    if (alive) {
                        val reused = readback.copy(reused = true)
                        lastConfirmation.set(reused)
                        return reused
                    }
                    Ln.w("$TAG: reused display $currentId (gen=$currentGen) no longer composing, rebuilding")
                }
            } else if (!active.display.display.isValid) {
                // 关联被移除或设备被系统关掉，显示已经没了
                Ln.w("$TAG: displayId=$currentId removed by the system, recreate")
            }
            close(active)
        }

        config.set(targetConfig)
        try {
            check(Process.myUid() == Process.SHELL_UID && Os.geteuid() == Process.SHELL_UID) {
                "VDM owner must be permanently shell (uid=${Process.myUid()}, euid=${Os.geteuid()})"
            }
            check(ServiceManager.hasVdmServices()) { "VDM services unavailable" }
            val association = ensureAssociation()
            associated = true
            val confirmed = open(association.id, targetConfig, strictMatch)
            if (!confirmed.ok) {
                session?.let(::close)
                if (confirmed.failureCode != DisplayErrorCodes.DISPLAY_CONFIG_MISMATCH) {
                    associated = false
                    runCatching { removeAssociation() }
                        .onFailure { Ln.w("$TAG: remove association failed", it) }
                }
            }
            lastConfirmation.set(confirmed)
            return confirmed
        } catch (failure: Throwable) {
            session?.let(::close)
            if (associated) {
                associated = false
                runCatching { removeAssociation() }.onFailure(failure::addSuppressed)
            }
            Ln.e("$TAG start failed", failure)
            val failed = DisplayConfirmationResult(
                ok = false,
                displayGeneration = 0L,
                displayId = DefaultDisplayConfig.DISPLAY_NONE,
                requestedWidth = targetConfig.width,
                requestedHeight = targetConfig.height,
                requestedDpi = targetConfig.dpi,
                actualWidth = 0,
                actualHeight = 0,
                actualDpi = 0,
                rotation = Surface.ROTATION_0,
                flagTier = VirtualDisplayManager.FLAG_TIER_NONE,
                effectiveFlags = 0,
                effectiveFlagsDesc = "[]",
                configMatched = false,
                failureCode = DisplayErrorCodes.DISPLAY_CREATE_FAILED,
                failureDetail = failure.message ?: failure.javaClass.simpleName,
            )
            lastConfirmation.set(failed)
            if (rethrowFailure) throw failure
            return failed
        }
    }

    /** 按 display → device → association 逆序释放 */
    fun stop(): Unit = synchronized(DisplayLifecycle.lock) {
        session?.let(::close)
        if (!associated) {
            VirtualDisplayManager.deactivateGeneration()
            return@synchronized
        }
        associated = false
        runCatching { removeAssociation() }
            .onFailure { Ln.w("$TAG: remove association failed", it) }
        Ln.i("$TAG stopped")
    }

    private fun open(
        associationId: Int,
        cfg: DisplayConfig,
        strictMatch: Boolean,
    ): DisplayConfirmationResult {
        val reservedGen = VirtualDisplayManager.reserveNextGeneration()
        val physicalRotation = VirtualDisplayManager.physicalRotation()
        val surface = NativeBridgeLib.setupNativeCapturer(cfg.width, cfg.height)
        if (surface == null) {
            Ln.e("$TAG: setupNativeCapturer returned null")
            return DisplayConfirmationResult(
                ok = false,
                displayGeneration = 0L,
                displayId = DefaultDisplayConfig.DISPLAY_NONE,
                requestedWidth = cfg.width,
                requestedHeight = cfg.height,
                requestedDpi = cfg.dpi,
                actualWidth = 0,
                actualHeight = 0,
                actualDpi = 0,
                rotation = Surface.ROTATION_0,
                flagTier = VirtualDisplayManager.FLAG_TIER_NONE,
                effectiveFlags = 0,
                effectiveFlagsDesc = "[]",
                configMatched = false,
                failureCode = DisplayErrorCodes.DISPLAY_CREATE_FAILED,
                failureDetail = "setupNativeCapturer returned null for ${cfg.width}x${cfg.height}",
            )
        }
        VirtualDisplayManager.notifyNativeGeneration(reservedGen)
        val (tier, opened) = try {
            VirtualDisplayManager.createWithFallback(tiers) { openTier(associationId, surface, cfg, it) }
        } catch (failure: Throwable) {
            VirtualDisplayManager.deactivateGeneration()
            VirtualDisplayManager.notifyNativeGeneration(0L)
            runCatching { surface.release() }.onFailure(failure::addSuppressed)
            NativeBridgeLib.releaseNativeCapturer()
            throw failure
        }
        val display = opened.display.display
        val vdId = display.displayId
        if (vdId <= Display.DEFAULT_DISPLAY) {
            close(opened)
            throw IllegalStateException("VDM virtual display returned invalid displayId=$vdId")
        }

        val dm = ServiceManager.getDisplayManager()
        val wm = ServiceManager.getWindowManager()
        val displayInfo = runCatching { dm.getDisplayInfo(vdId) }.getOrNull()
        val initialActualW = displayInfo?.size()?.width()?.takeIf { it > 0 } ?: display.mode.physicalWidth
        val initialActualH = displayInfo?.size()?.height()?.takeIf { it > 0 } ?: display.mode.physicalHeight
        val initialActualDpi = displayInfo?.dpi()?.takeIf { it > 0 } ?: cfg.dpi
        val effectiveFlags = displayInfo?.flags() ?: display.flags
        val initialRotation = displayInfo?.rotation() ?: display.rotation
        val groupId = displayGroupId(display)
        val devId = runCatching { opened.device.getDeviceId() }
            .onFailure { Ln.w("$TAG: getDeviceId failed: ${it.message}") }
            .getOrDefault(DEVICE_ID_INVALID)
        val renderFrameRate = VirtualDisplayManager.resolveRenderFrameRate(
            displayInfoRate = runCatching { dm.getDisplayRenderFrameRate(vdId) }.getOrDefault(-1f),
            displayRefreshRate = runCatching { display.refreshRate }.getOrDefault(-1f),
        )

        session = opened
        displayId.set(vdId)
        flagTier.set(tier)
        displayGroupId.set(groupId)
        ownFocus.set(VirtualDisplayManager.hasOwnFocusFlag(effectiveFlags))
        trusted.set(VirtualDisplayManager.hasTrustedFlag(effectiveFlags))
        VirtualDisplayManager.commitActiveGeneration(reservedGen, vdId)
        lastRuntimeDiagnostics.set(
            VirtualDisplayRuntimeDiagnostics(
                creationPath = "vdm_virtual_device",
                requestedRefreshRate = -1f,
                fallbackReason = null,
                displayGroupId = groupId,
                renderFrameRate = renderFrameRate,
            ),
        )
        Ln.i(
            "$TAG started: displayId=$vdId, gen=$reservedGen, deviceId=$devId, group=$groupId, " +
                "flags=${VirtualDisplayManager.describeDisplayFlags(effectiveFlags, opened.requestedFlags)}, " +
                "${cfg.width}x${cfg.height}@${cfg.dpi}, tier=$tier ${tiers[tier]}",
        )

        val imeOutcome = VirtualDisplayManager.applyImeHidePolicy(
            sdkInt = Build.VERSION.SDK_INT,
            displayId = vdId,
            requestedFlags = opened.requestedFlags,
            effectiveDisplayFlags = effectiveFlags,
            warnedOnce = imeUntrustedWarnedOnce,
            logWarn = { Ln.w(it) },
            invokeSetHide = { wm.setDisplayImePolicy(vdId, WindowManager.DISPLAY_IME_POLICY_HIDE) },
        )
        VirtualDisplayManager.fixRotation(display, cfg, physicalRotation, initialActualW, initialActualH, initialRotation)

        val postInfo = runCatching { dm.getDisplayInfo(vdId) }.getOrNull()
        val finalW = postInfo?.size()?.width()?.takeIf { it > 0 } ?: display.mode.physicalWidth
        val finalH = postInfo?.size()?.height()?.takeIf { it > 0 } ?: display.mode.physicalHeight
        val finalDpi = postInfo?.dpi()?.takeIf { it > 0 } ?: initialActualDpi
        val finalRot = postInfo?.rotation() ?: display.rotation
        val finalFlags = postInfo?.flags() ?: effectiveFlags
        ownFocus.set(VirtualDisplayManager.hasOwnFocusFlag(finalFlags))
        trusted.set(VirtualDisplayManager.hasTrustedFlag(finalFlags))

        return VirtualDisplayManager.evaluateConfirmation(
            requested = cfg,
            displayGeneration = reservedGen,
            displayId = vdId,
            actualWidth = finalW,
            actualHeight = finalH,
            actualDpi = finalDpi,
            rotation = finalRot,
            flagTier = tier,
            effectiveFlags = finalFlags,
            strictMatch = strictMatch,
            imePolicyWarning = imeOutcome.warningCode,
            requestedFlags = opened.requestedFlags,
        )
    }

    private fun readbackExistingDisplay(
        active: Session,
        generation: Long,
        requested: DisplayConfig,
        strictMatch: Boolean,
    ): DisplayConfirmationResult? {
        val d = runCatching { active.display.display }.getOrNull() ?: return null
        val vdId = d.displayId
        if (vdId <= Display.DEFAULT_DISPLAY) return null
        val info = runCatching { ServiceManager.getDisplayManager().getDisplayInfo(vdId) }.getOrNull()
        val w = info?.size()?.width()?.takeIf { it > 0 } ?: d.mode.physicalWidth
        val h = info?.size()?.height()?.takeIf { it > 0 } ?: d.mode.physicalHeight
        val dpi = info?.dpi()?.takeIf { it > 0 } ?: requested.dpi
        val rot = info?.rotation() ?: d.rotation
        val flags = info?.flags() ?: d.flags
        return VirtualDisplayManager.evaluateConfirmation(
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
            requestedFlags = active.requestedFlags,
        )
    }

    @SuppressLint("WrongConstant")
    private fun openTier(associationId: Int, surface: Surface, cfg: DisplayConfig, tier: Tier): Session {
        val device = ServiceManager.getVirtualDeviceManager()
            .createVirtualDevice(associationId, tier.alwaysUnlocked)
        try {
            val display = device.createVirtualDisplay(
                VirtualDisplayConfig.Builder(DefaultDisplayConfig.VD_NAME, cfg.width, cfg.height, cfg.dpi)
                    .setSurface(surface)
                    .setFlags(tier.flags)
                    .build(),
            )
            try {
                awaitDisplayReady(display.display)
            } catch (failure: Throwable) {
                runCatching { releaseDisplay(display) }.onFailure(failure::addSuppressed)
                throw failure
            }
            return Session(device, display, surface, tier.flags)
        } catch (failure: Throwable) {
            runCatching { device.close() }.onFailure(failure::addSuppressed)
            throw failure
        }
    }

    private fun close(active: Session) {
        session = null
        val id = displayId.getAndSet(DefaultDisplayConfig.DISPLAY_NONE)
        VirtualDisplayManager.restoreMainDisplayFocusIfNeeded()
        VirtualDisplayManager.deactivateGeneration()
        VirtualDisplayManager.notifyNativeGeneration(0L)
        flagTier.set(VirtualDisplayManager.FLAG_TIER_NONE)
        displayGroupId.set(VirtualDisplayManager.DISPLAY_GROUP_UNKNOWN)
        ownFocus.set(false)
        trusted.set(false)
        lastRuntimeDiagnostics.set(null)
        runCatching { releaseDisplay(active.display) }
            .onFailure { Ln.w("$TAG: release displayId=$id failed: ${it.message}") }
        runCatching { active.device.close() }
            .onFailure { Ln.w("$TAG: close virtual device failed: ${it.message}") }
        runCatching { active.surface.release() }
            .onFailure { Ln.w("$TAG: release capture surface failed: ${it.message}") }
        NativeBridgeLib.releaseNativeCapturer()
        InputControlUtils.onVirtualDisplayReset(id)
    }

    private fun releaseDisplay(display: VirtualDisplay) {
        try {
            display.setSurface(null)
        } finally {
            display.release()
        }
    }

    private fun ensureAssociation(): AssociationInfo {
        findAssociation()?.let { existing ->
            if (!requiresProfileMigration(existing.deviceProfile, Build.VERSION.SDK_INT)) {
                Ln.i("$TAG: association reused id=${existing.id} addr=$address")
                return existing
            }
            Ln.i(
                "$TAG: association profile migration: ${existing.deviceProfile} -> " +
                    "$STREAMING_PROFILE, disassociate id=${existing.id}",
            )
            removeAssociation()
        }

        try {
            val exitCode = RemoteUtils.shellExec(buildAssociateCommand(address, Build.VERSION.SDK_INT))
            check(exitCode == 0) { "companiondevice associate failed ($exitCode)" }
            val created = awaitAssociation() ?: error("Companion association was not created")
            Ln.i("$TAG: association created id=${created.id} addr=$address")
            return created
        } catch (failure: Throwable) {
            // 命令已受理，关联可能晚到
            runCatching { removeLateAssociation() }.onFailure(failure::addSuppressed)
            throw failure
        }
    }

    internal fun buildAssociateCommand(address: String, sdkInt: Int): String = buildString {
        append("cmd companiondevice associate $USER_ID ${FakeContext.PACKAGE_NAME} $address")
        if (sdkInt >= AndroidVersions.API_35_ANDROID_15) append(" $STREAMING_PROFILE false")
    }

    internal fun requiresProfileMigration(profile: String?, sdkInt: Int): Boolean =
        sdkInt >= AndroidVersions.API_35_ANDROID_15 && profile != STREAMING_PROFILE

    private fun findAssociation(): AssociationInfo? =
        ServiceManager.getCompanionDeviceManager().getAssociations(FakeContext.PACKAGE_NAME, USER_ID)
            .firstOrNull { address.equals(it.deviceMacAddress?.toString(), ignoreCase = true) }

    private fun awaitAssociation(): AssociationInfo? {
        val deadline = SystemClock.elapsedRealtime() + ASSOCIATION_TIMEOUT_MS
        do {
            findAssociation()?.let { return it }
            SystemClock.sleep(POLL_MS)
        } while (SystemClock.elapsedRealtime() < deadline)
        return findAssociation()
    }

    private fun awaitAssociationRemoval(): Boolean {
        val deadline = SystemClock.elapsedRealtime() + ASSOCIATION_TIMEOUT_MS
        do {
            if (findAssociation() == null) return true
            SystemClock.sleep(POLL_MS)
        } while (SystemClock.elapsedRealtime() < deadline)
        return findAssociation() == null
    }

    private fun removeAssociation() {
        if (findAssociation() == null) return
        val exitCode = RemoteUtils.shellExec(
            "cmd companiondevice disassociate $USER_ID ${FakeContext.PACKAGE_NAME} $address",
        )
        check(exitCode == 0) { "companiondevice disassociate failed ($exitCode)" }
        check(awaitAssociationRemoval()) { "Companion association was not removed" }
        Ln.i("$TAG: association removed addr=$address")
    }

    // 不再二次等待，避免超出 App 侧 30s 超时
    private fun removeLateAssociation() {
        if (findAssociation() != null) removeAssociation()
    }

    private fun awaitDisplayReady(display: Display) {
        val deadline = SystemClock.elapsedRealtime() + DISPLAY_TIMEOUT_MS
        do {
            if (displayGroupId(display) > 0 && display.state == Display.STATE_ON) return
            SystemClock.sleep(20L)
        } while (SystemClock.elapsedRealtime() < deadline)
        error("VDM display not ready: id=${display.displayId}, group=${displayGroupId(display)}, state=${display.state}")
    }

    private fun displayGroupId(display: Display): Int =
        ServiceManager.getDisplayManager().getDisplayGroupId(display.displayId)
}
