package com.aliothmoon.maafw.remote.internal

import android.graphics.Bitmap
import android.os.Environment
import android.os.ParcelFileDescriptor
import android.os.Process
import android.view.Display
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.bridge.InputControlUtils
import com.aliothmoon.maafw.bridge.NativeBridgeLib
import com.aliothmoon.maafw.bridge.ShellTouchFallback
import com.aliothmoon.maafw.bridge.TextInputDispatcher
import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.constant.DisplayMode
import com.aliothmoon.maafw.constant.PrivilegedGrant
import com.aliothmoon.maafw.constant.ShellDirs
import com.aliothmoon.maafw.log.LogExportCollector
import com.aliothmoon.maafw.remote.RemoteServiceImpl
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.aliothmoon.maafw.third.Ln
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.ByteArrayOutputStream
import java.io.File
import kotlin.math.roundToInt
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.put

/**
 * 特权服务显示抓帧、安全包名校验、权限逐项授予、虚拟屏信息诊断与 MCP/工具受控手势辅助。
 *
 * 从 [RemoteServiceImpl] 拆离以保持 Binder 门面精简内聚，AIDL 契约与安全边界保持 100% 等价。
 */
internal object RemoteDisplayControlHelper {

    private const val TAG = RemoteServiceImpl.TAG
    private const val JPEG_MAX_EDGE = 1280
    private const val MCP_CAPTURES_DIR = "mcp_captures"
    private const val MAX_TOUCH_CONTACT = 15
    private const val MAX_PINCH_DURATION_MS = 2_000
    private const val MAX_GESTURE_STEPS = 120
    private const val DEFAULT_CONTROL_PACKAGE = "com.miHoYo.Planet"
    private const val MAX_PACKAGE_NAME_LENGTH = 128

    private val VALID_ANDROID_PACKAGE_REGEX =
        Regex("^[a-zA-Z][a-zA-Z0-9_]*(\\.[a-zA-Z][a-zA-Z0-9_]*)+$")
    private val VALID_COMPONENT_ACTIVITY_REGEX =
        Regex("^[a-zA-Z0-9_.$]+$")

    internal val ALLOWED_CONTROL_PACKAGES = setOf(
        "com.miHoYo.Planet",
        "com.miHoYo.Planet.bilibili",
        "com.HoYoverse.Planet",
        "com.hoyoverse.Planet",
    )

    /** 系统高危与基础设施包黑名单：无论是否自定义包名均禁止受控启停或强杀。 */
    internal val BLOCKED_SYSTEM_PACKAGES = setOf(
        "android",
        "system",
        "com.android.systemui",
        "com.android.settings",
        "com.android.phone",
        "com.android.shell",
        "com.android.nfc",
        "com.android.bluetooth",
        "com.android.launcher",
        "com.android.launcher3",
        "com.android.providers.settings",
        "com.android.providers.telephony",
        "com.android.permissioncontroller",
        "com.google.android.permissioncontroller",
        "com.android.packageinstaller",
        "com.google.android.packageinstaller",
        "com.android.vending",
        "com.google.android.gms",
        "com.google.android.gsf",
        "com.miui.home",
        "com.oppo.launcher",
        "com.oplus.launcher",
        "com.huawei.android.launcher",
        "com.sec.android.app.launcher",
        "moe.shizuku.privileged.api",
    )

    private val BLOCKED_SYSTEM_PREFIXES = listOf(
        "android.",
        "com.android.internal.",
    )

    /**
     * 校验虚拟屏/特权服务受控启停包名：
     * 放行官服/B服/国际服与合法非系统包名，强拦截系统黑名单、宿主自身包名与非法注入字符。
     */
    fun isAllowedControlPackageName(
        packageName: String?,
        watchdogTargetPackage: String? = null,
        selfPackage: String = BuildConfig.APPLICATION_ID,
    ): Boolean {
        if (packageName.isNullOrBlank()) return false
        val trimmed = packageName.trim()
        if (trimmed.length > MAX_PACKAGE_NAME_LENGTH * 2) return false
        if (trimmed.any { it.isISOControl() || it.isWhitespace() }) return false

        val slashIdx = trimmed.indexOf('/')
        val pkg: String
        if (slashIdx >= 0) {
            if (trimmed.indexOf('/', slashIdx + 1) >= 0) return false
            pkg = trimmed.substring(0, slashIdx)
            val component = trimmed.substring(slashIdx + 1)
            if (component.isEmpty() || !VALID_COMPONENT_ACTIVITY_REGEX.matches(component)) return false
        } else {
            pkg = trimmed
        }

        if (pkg.isEmpty() || pkg.length > MAX_PACKAGE_NAME_LENGTH) return false
        val lowerPkg = pkg.lowercase()
        if (lowerPkg == selfPackage.lowercase()) return false
        if (lowerPkg in BLOCKED_SYSTEM_PACKAGES) return false
        if (BLOCKED_SYSTEM_PREFIXES.any { lowerPkg.startsWith(it) }) return false

        if (pkg in ALLOWED_CONTROL_PACKAGES) return true
        if (!VALID_ANDROID_PACKAGE_REGEX.matches(pkg)) return false

        val normalizedWatchdog = watchdogTargetPackage?.trim()?.substringBefore('/')
        if (!normalizedWatchdog.isNullOrEmpty() && pkg == normalizedWatchdog) return true
        return true
    }

    fun ensureWritableDir(path: String): Boolean {
        val dir = File(path)
        if (!dir.isDirectory && !dir.mkdirs()) {
            Ln.e("$TAG: mkdirs failed: $path")
            return false
        }
        return dir.canWrite()
    }

    fun pruneMaafwBackupsAsync(logDir: String?, piRoot: String?) {
        val shellLogDir = logDir?.let(::File)
        val piLogs = piRoot?.let { LogExportCollector.PiLogs(File(it), BuildConfig.MAFW_PI_LOG_INCLUDE.toList()) }
        Thread {
            runCatching { MaafwLogRetention.prune(shellLogDir, piLogs) }
                .onSuccess { if (it > 0) Ln.i("$TAG: pruned $it old maafw log backups") }
                .onFailure { Ln.w("$TAG: prune maafw log backups failed: ${it.message}") }
            runCatching { MaafwLogRetention.pruneOnErrorScreenshots(shellLogDir, piLogs) }
                .onSuccess { if (it > 0) Ln.i("$TAG: pruned $it old on_error screenshots") }
                .onFailure { Ln.w("$TAG: prune on_error screenshots failed: ${it.message}") }
        }.apply { name = "maafw-log-prune"; isDaemon = true }.start()
    }

    fun pruneLogcatCapturesAsync(root: File?) {
        root ?: return
        Thread {
            runCatching { LogcatRetention.prune(File(File(root, AppFiles.DEBUG_DIR), AppFiles.LOGCAT_DIR)) }
                .onSuccess { if (it > 0) Ln.i("$TAG: pruned $it old logcat captures") }
                .onFailure { Ln.w("$TAG: prune logcat captures failed: ${it.message}") }
        }.apply { name = "logcat-prune"; isDaemon = true }.start()
    }

    fun saveDisplayFrame(path: String?): Boolean {
        if (path.isNullOrBlank()) return false
        var bitmap: Bitmap? = null
        return try {
            bitmap = NativeBridgeLib.getFrameBufferBitmap() ?: return false
            val file = File(path)
            file.parentFile?.mkdirs()
            file.outputStream().use { bitmap.compress(Bitmap.CompressFormat.PNG, 100, it) }
        } catch (e: Throwable) {
            Ln.w("$TAG: saveDisplayFrame failed: ${e.message}")
            false
        } finally {
            bitmap?.recycle()
        }
    }

    fun captureFrameJpeg(quality: Int): ByteArray? {
        var frame: Bitmap? = null
        var scaled: Bitmap? = null
        return try {
            frame = NativeBridgeLib.getFrameBufferBitmap() ?: return null
            // 前台模式是原生分辨率，缩到长边 1280 免得撑爆 binder 缓冲
            val scale = JPEG_MAX_EDGE.toFloat() / maxOf(frame.width, frame.height)
            scaled = if (scale < 1f) {
                Bitmap.createScaledBitmap(frame, (frame.width * scale).toInt(), (frame.height * scale).toInt(), true)
            } else {
                frame
            }
            ByteArrayOutputStream().use { out ->
                if (scaled.compress(Bitmap.CompressFormat.JPEG, quality.coerceIn(1, 100), out)) out.toByteArray() else null
            }
        } catch (e: Throwable) {
            Ln.w("$TAG: captureFrameJpeg failed: ${e.message}")
            null
        } finally {
            if (scaled !== frame) scaled?.recycle()
            frame?.recycle()
        }
    }

    /** 校验截帧落盘路径 canonical 严格位于 App 外部私有目录 `mcp_captures/` 下，防止目录穿越。 */
    @Suppress("DEPRECATION")
    fun resolveAllowedCaptureFile(path: String?, piRoot: String?, logDir: String?): File? {
        if (path.isNullOrBlank() || '\u0000' in path) return null
        val allowedRoots = buildList {
            piRoot?.let { File(it).parentFile?.let { root -> add(File(root, MCP_CAPTURES_DIR)) } }
            logDir?.let { File(it).parentFile?.let { root -> add(File(root, MCP_CAPTURES_DIR)) } }
            runCatching {
                File(
                    Environment.getExternalStorageDirectory(),
                    "Android/data/${BuildConfig.APPLICATION_ID}/files/$MCP_CAPTURES_DIR",
                )
            }.getOrNull()?.let(::add)
        }
        if (allowedRoots.isEmpty()) return null
        return runCatching {
            val target = File(path).canonicalFile
            if (target.isDirectory) return null
            val ok = allowedRoots.any { base ->
                val baseCanon = base.canonicalFile
                val prefix = baseCanon.path.trimEnd(File.separatorChar) + File.separatorChar
                target.path.startsWith(prefix)
            }
            if (ok) target else null
        }.getOrNull()
    }

    fun writeDisplayFrame(target: File, format: Bitmap.CompressFormat, quality: Int): Boolean {
        var bitmap: Bitmap? = null
        return try {
            bitmap = NativeBridgeLib.getFrameBufferBitmap() ?: return false
            val res = AtomicFileStore.writeStreamAtomic(target = target, maintainBackup = false) { out ->
                bitmap.compress(format, quality, out)
            }
            if (!res.ok) {
                Ln.w("$TAG: writeDisplayFrame failed: ${res.errorMessage}")
            }
            res.ok
        } catch (e: Throwable) {
            Ln.w("$TAG: writeDisplayFrame failed: ${e.message}")
            false
        } finally {
            bitmap?.recycle()
        }
    }

    fun resolveTouchClampBounds(): Pair<Int, Int> {
        val confirm = BackgroundDisplay.lastConfirmation()
        val cfg = BackgroundDisplay.config()
        val maxW = confirm?.actualWidth?.takeIf { it > 0 } ?: cfg.width
        val maxH = confirm?.actualHeight?.takeIf { it > 0 } ?: cfg.height
        return maxW to maxH
    }

    fun clampCoord(x: Int, y: Int): Pair<Int, Int> {
        val cfg = BackgroundDisplay.config()
        val maxX = (cfg.width - 1).coerceAtLeast(0)
        val maxY = (cfg.height - 1).coerceAtLeast(0)
        return x.coerceIn(0, maxX) to y.coerceIn(0, maxY)
    }

    fun buildVirtualDisplayInfoJson(
        displayId: Int,
        mode: Int,
        inputLease: InputLeaseManager,
    ): String {
        val cfg = BackgroundDisplay.config()
        val tier = if (displayId > 0) BackgroundDisplay.flagTier() else DefaultDisplayConfig.DISPLAY_NONE
        val gen = BackgroundDisplay.displayGeneration()
        val confirm = BackgroundDisplay.lastConfirmation()
        val runtimeDiag = BackgroundDisplay.lastRuntimeDiagnostics()
        val fpsSnapshot = GameFpsMonitor.currentSnapshot()
        val metrics = StaleFrameGuard.readNativeHealthMetrics()
        val snapshot = BackgroundDisplay.buildDiagnosticsSnapshot(
            executionId = null,
            targetPackage = AppWatchdog.targetPackage,
            mode = if (mode == DisplayMode.PRIMARY) "foreground" else "background",
            previewTouchRejectedByLeaseCount = inputLease.previewTouchRejectedByLeaseCount(),
            previewTouchLastRejectionReason = inputLease.previewTouchLastRejectionReason(),
        )
        return buildJsonObject {
            put("displayId", displayId)
            put("width", cfg.width)
            put("height", cfg.height)
            put("dpi", cfg.dpi)
            put("flagTier", tier)
            if (displayId > 0) {
                put("effTrusted", BackgroundDisplay.isTrusted())
            }
            if (displayId > 0 && confirm?.displayId == displayId) {
                confirm.effectiveFlagsDesc.let { put("effectiveFlags", it) }
            }
            put("mode", mode)
            put("displayGeneration", gen)
            put("actualWidth", confirm?.actualWidth ?: 0)
            put("actualHeight", confirm?.actualHeight ?: 0)
            put("actualDpi", confirm?.actualDpi ?: 0)
            put("rotation", confirm?.rotation ?: 0)
            put("geometryMatched", confirm?.configMatched ?: false)
            confirm?.geometryMismatchReason?.let { put("geometryMismatchReason", it) }
            put("readyForBusinessInput", snapshot.readyForBusinessInput)
            confirm?.failureCode?.let { put("failureReason", it) }
            confirm?.imePolicyWarning?.let { put("imePolicyWarning", it) }
            put("producedFrameSeq", metrics.producedFrameSeq)
            put("frameAgeMs", metrics.frameAgeMs ?: -1L)
            runtimeDiag?.let { diag ->
                put("creationPath", diag.creationPath)
                put("requestedRefreshRate", diag.requestedRefreshRate.toDouble())
                put("displayGroupId", diag.displayGroupId)
                put("renderFrameRate", diag.renderFrameRate.toDouble())
                diag.fallbackReason?.let { put("creationFallbackReason", it) }
            }
            put("fpsSource", snapshot.fpsSource ?: fpsSnapshot.sourceKind.wire)
            put("fpsSourceDetail", fpsSnapshot.sourceDetail)
            fpsSnapshot.fallbackReason?.let { put("fpsFallbackReason", it) }
            put("keepAliveMode", PowerController.activeKeepAliveMode())
            snapshot.displayAwakeState?.let { put("displayAwakeState", it) }
            snapshot.touchBackend?.let { put("touchBackend", it) }
            snapshot.touchInjectDropCount?.let { put("touchInjectDropCount", it) }
            snapshot.touchSecurityExceptionCount?.let { put("touchSecurityExceptionCount", it) }
            snapshot.touchLastRejectionReason?.let { put("touchLastRejectionReason", it) }
            snapshot.touchShellFallbackCount?.let { put("touchShellFallbackCount", it) }
            snapshot.touchShellFallbackSuccessCount?.let { put("touchShellFallbackSuccessCount", it) }
            snapshot.runTouchShellFallbackCount?.let { put("runTouchShellFallbackCount", it) }
            snapshot.runTouchShellFallbackSuccessCount?.let { put("runTouchShellFallbackSuccessCount", it) }
            snapshot.previewTouchRejectedByLeaseCount?.let { put("previewTouchRejectedByLeaseCount", it) }
            snapshot.previewTouchLastRejectionReason?.let { put("previewTouchLastRejectionReason", it) }
            snapshot.remoteUid?.let { put("remoteUid", it) }
            snapshot.remoteRole?.let { put("remoteRole", it) }
            put("focusBoostEnabled", VirtualDisplayManager.isFocusBoostEnabled())
            put("focusBoostState", VirtualDisplayManager.getFocusBoostState())
        }.toString()
    }

    fun tapVirtualDisplay(
        displayId: Int,
        inputLease: InputLeaseManager,
        x: Int,
        y: Int,
        durationMs: Int,
        contact: Int,
    ): Boolean {
        if (displayId <= 0 || contact !in 0..MAX_TOUCH_CONTACT) return false
        val lease = inputLease.tryAcquireTool(setOf(contact)) ?: run {
            Ln.w("$TAG: tapVirtualDisplay rejected by InputLease contact=$contact owner=${inputLease.activeOwnerOf(contact)}")
            return false
        }
        val (cx, cy) = clampCoord(x, y)
        val (maxW, maxH) = resolveTouchClampBounds()
        val holdMs = durationMs.coerceIn(1, RemoteServiceImpl.MAX_TOUCH_DURATION_MS).toLong()
        return try {
            if (contact == 0 &&
                ShellTouchFallback.isStickyForDisplay(displayId) &&
                InputControlUtils.isDisplayPresentForFallback(displayId)
            ) {
                return if (inputLease.isActive(lease)) {
                    ShellTouchFallback.dispatchTap(displayId, cx, cy, holdMs, maxW, maxH, true)
                } else {
                    false
                }
            }
            val downResult = InputControlUtils.down(cx, cy, contact, displayId)
            if (downResult != InputControlUtils.TouchResult.DELIVERED) {
                val allowSticky = InputControlUtils.wasLastDirectFailureSecurityException()
                return if (
                    downResult == InputControlUtils.TouchResult.DROPPED &&
                    contact == 0 &&
                    inputLease.isActive(lease)
                ) {
                    ShellTouchFallback.dispatchTap(displayId, cx, cy, holdMs, maxW, maxH, allowSticky)
                } else {
                    false
                }
            }
            try {
                Thread.sleep(holdMs)
                inputLease.isActive(lease)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                false
            } finally {
                if (inputLease.isActive(lease)) {
                    InputControlUtils.up(cx, cy, contact, displayId)
                }
            }
        } finally {
            inputLease.release(lease)
        }
    }

    fun inputTextOnVirtualDisplay(
        displayId: Int,
        inputLease: InputLeaseManager,
        text: String?,
    ): Boolean {
        if (displayId <= 0 || text == null) return false
        val lease = inputLease.tryAcquireTool(emptySet()) ?: run {
            Ln.w("$TAG: inputTextOnVirtualDisplay rejected while automation is running")
            return false
        }
        // 严禁记录文本明文（可能含礼包码或敏感输入）
        return try {
            val target = AppWatchdog.targetPackage?.takeIf(String::isNotBlank) ?: DEFAULT_CONTROL_PACKAGE
            TextInputDispatcher.input(text, displayId, target)
        } finally {
            inputLease.release(lease)
        }
    }

    fun swipeVirtualDisplay(
        displayId: Int,
        inputLease: InputLeaseManager,
        x1: Int,
        y1: Int,
        x2: Int,
        y2: Int,
        durationMs: Int,
        steps: Int,
        contact: Int,
    ): Boolean {
        if (displayId <= 0 || contact !in 0..MAX_TOUCH_CONTACT) return false
        val lease = inputLease.tryAcquireTool(setOf(contact)) ?: run {
            Ln.w("$TAG: swipeVirtualDisplay rejected by InputLease contact=$contact owner=${inputLease.activeOwnerOf(contact)}")
            return false
        }
        val (sx, sy) = clampCoord(x1, y1)
        val (ex, ey) = clampCoord(x2, y2)
        val (maxW, maxH) = resolveTouchClampBounds()
        val safeSteps = steps.coerceIn(1, MAX_GESTURE_STEPS)
        val totalMs = durationMs.coerceIn(1, RemoteServiceImpl.MAX_TOUCH_DURATION_MS).toLong()
        return try {
            if (contact == 0 &&
                ShellTouchFallback.isStickyForDisplay(displayId) &&
                InputControlUtils.isDisplayPresentForFallback(displayId)
            ) {
                return if (inputLease.isActive(lease)) {
                    ShellTouchFallback.dispatchSwipe(displayId, sx, sy, ex, ey, totalMs, maxW, maxH, true)
                } else {
                    false
                }
            }
            val downResult = InputControlUtils.down(sx, sy, contact, displayId)
            if (downResult != InputControlUtils.TouchResult.DELIVERED) {
                val allowSticky = InputControlUtils.wasLastDirectFailureSecurityException()
                return if (
                    downResult == InputControlUtils.TouchResult.DROPPED &&
                    contact == 0 &&
                    inputLease.isActive(lease)
                ) {
                    ShellTouchFallback.dispatchSwipe(displayId, sx, sy, ex, ey, totalMs, maxW, maxH, allowSticky)
                } else {
                    false
                }
            }
            var lastX = sx
            var lastY = sy
            try {
                val stepDelay = (totalMs / safeSteps).coerceAtLeast(1L)
                for (i in 1..safeSteps) {
                    val t = i.toDouble() / safeSteps
                    lastX = (sx + (ex - sx) * t).roundToInt()
                    lastY = (sy + (ey - sy) * t).roundToInt()
                    Thread.sleep(stepDelay)
                    if (!inputLease.isActive(lease)) return false
                    if (!InputControlUtils.move(lastX, lastY, contact, displayId)) {
                        return false
                    }
                }
                inputLease.isActive(lease)
            } catch (_: InterruptedException) {
                Thread.currentThread().interrupt()
                false
            } finally {
                if (inputLease.isActive(lease)) {
                    InputControlUtils.up(lastX, lastY, contact, displayId)
                }
            }
        } finally {
            inputLease.release(lease)
        }
    }

    fun holdAndSaveDisplayFrame(
        displayId: Int,
        inputLease: InputLeaseManager,
        piRoot: String?,
        logDir: String?,
        x: Int,
        y: Int,
        moveToX: Int,
        moveToY: Int,
        holdBeforeDragMs: Int,
        holdMs: Int,
        framePath: String?,
        releaseAfter: Boolean,
        contact: Int,
    ): Boolean {
        if (displayId <= 0 || contact !in 0..MAX_TOUCH_CONTACT) return false
        val target = resolveAllowedCaptureFile(framePath, piRoot, logDir) ?: return false
        val lease = inputLease.tryAcquireTool(setOf(contact)) ?: run {
            Ln.w("$TAG: holdAndSaveDisplayFrame rejected by InputLease contact=$contact owner=${inputLease.activeOwnerOf(contact)}")
            return false
        }
        val ext = target.extension.lowercase()
        var keepHeldOnExit = false
        return try {
            val ok = executeHoldAndSaveDisplayFrame(
                startX = x,
                startY = y,
                moveToX = moveToX,
                moveToY = moveToY,
                holdBeforeDragMs = holdBeforeDragMs,
                holdMs = holdMs,
                releaseAfter = releaseAfter,
                clampCoord = ::clampCoord,
                touchDown = { sx, sy ->
                    inputLease.isActive(lease) &&
                        InputControlUtils.down(sx, sy, contact, displayId) == InputControlUtils.TouchResult.DELIVERED
                },
                touchMove = { mx, my ->
                    inputLease.isActive(lease) && InputControlUtils.move(mx, my, contact, displayId)
                },
                touchUp = { ux, uy ->
                    if (inputLease.isActive(lease)) {
                        InputControlUtils.up(ux, uy, contact, displayId)
                    }
                },
                sleepMs = { ms -> Thread.sleep(ms) },
                captureFrame = {
                    if (!inputLease.isActive(lease)) return@executeHoldAndSaveDisplayFrame false
                    if (ext == "jpg" || ext == "jpeg") {
                        writeDisplayFrame(target, Bitmap.CompressFormat.JPEG, 92)
                    } else {
                        writeDisplayFrame(target, Bitmap.CompressFormat.PNG, 100)
                    }
                },
            )
            // releaseAfter=false 且成功保持按住时保留 TOOL 租约，直至 cancelTouches 清理，防预览/其他工具踩踏
            keepHeldOnExit = ok && !releaseAfter && inputLease.isActive(lease)
            ok
        } finally {
            if (!keepHeldOnExit) {
                inputLease.release(lease)
            }
        }
    }

    fun pinchVirtualDisplay(
        displayId: Int,
        inputLease: InputLeaseManager,
        cx: Int,
        cy: Int,
        startRadius: Int,
        endRadius: Int,
        durationMs: Int,
        steps: Int,
    ): Boolean {
        if (displayId <= 0 || durationMs !in 1..MAX_PINCH_DURATION_MS || startRadius < 0 || endRadius < 0) {
            return false
        }
        val lease = inputLease.tryAcquireTool(setOf(0, 1)) ?: run {
            Ln.w("$TAG: pinchVirtualDisplay rejected by InputLease contacts=[0,1]")
            return false
        }
        val safeSteps = steps.coerceIn(2, MAX_GESTURE_STEPS)
        val (s0x, sy) = clampCoord(cx - startRadius, cy)
        val (s1x, _) = clampCoord(cx + startRadius, cy)
        var down0 = false
        var down1 = false
        var last0x = s0x
        var last1x = s1x
        return try {
            if (InputControlUtils.down(s0x, sy, 0, displayId) != InputControlUtils.TouchResult.DELIVERED) {
                return false
            }
            down0 = true
            if (InputControlUtils.down(s1x, sy, 1, displayId) != InputControlUtils.TouchResult.DELIVERED) {
                return false
            }
            down1 = true
            val stepDelay = (durationMs.toLong() / safeSteps).coerceAtLeast(1L)
            for (i in 1..safeSteps) {
                val t = i.toDouble() / safeSteps
                val r = (startRadius + (endRadius - startRadius) * t).roundToInt()
                last0x = clampCoord(cx - r, cy).first
                last1x = clampCoord(cx + r, cy).first
                Thread.sleep(stepDelay)
                if (!inputLease.isActive(lease)) return false
                if (!InputControlUtils.move(last0x, sy, 0, displayId) ||
                    !InputControlUtils.move(last1x, sy, 1, displayId)
                ) {
                    return false
                }
            }
            inputLease.isActive(lease)
        } catch (_: InterruptedException) {
            Thread.currentThread().interrupt()
            false
        } finally {
            if (inputLease.isActive(lease)) {
                if (down1) InputControlUtils.up(last1x, sy, 1, displayId)
                if (down0) InputControlUtils.up(last0x, sy, 0, displayId)
            }
            inputLease.release(lease)
        }
    }

    fun dispatchNonStickyInputProbe(displayId: Int, activeVirtualDisplayId: Int, destroyed: Boolean): Boolean {
        if (displayId <= Display.DEFAULT_DISPLAY || destroyed) return false
        if (displayId != activeVirtualDisplayId) return false
        val confirm = BackgroundDisplay.lastConfirmation()
        val cfg = BackgroundDisplay.config()
        val maxW = if (confirm != null && confirm.actualWidth > 0) confirm.actualWidth else cfg.width
        val maxH = if (confirm != null && confirm.actualHeight > 0) confirm.actualHeight else cfg.height
        val probeX = if (maxW > 2) maxW / 2 else 1
        val probeY = 1
        // 严格 allowSticky = false，严禁污染 stickyDisplayId，保留云手机 SecurityException 秒切逻辑
        return ShellTouchFallback.dispatchTap(displayId, probeX, probeY, 20L, maxW, maxH, false)
    }

    fun getStagedPiRootIfMatches(fingerprint: String?, destroyed: Boolean): String {
        if (destroyed) return ""
        return runCatching {
            PiMirror.findMatchingMirror(
                mirrorBaseDir = ShellDirs.PI_MIRROR_BASE_DIR,
                fingerprint = fingerprint,
                currentUid = Process.myUid(),
            )?.absolutePath.orEmpty()
        }.onFailure { err ->
            Ln.w("$TAG: getStagedPiRootIfMatches failed: ${err.message}")
        }.getOrDefault("")
    }

    fun stagePiFromPipe(readFd: ParcelFileDescriptor?, fingerprint: String?, destroyed: Boolean): String {
        if (readFd == null) {
            Ln.e("$TAG: stagePiFromPipe rejected null pipe fd")
            return ""
        }
        if (destroyed) {
            runCatching { readFd.close() }
            return ""
        }
        return try {
            ParcelFileDescriptor.AutoCloseInputStream(readFd).use { input ->
                val staged = PiMirror.stageFromStream(
                    input = input,
                    mirrorBaseDir = ShellDirs.PI_MIRROR_BASE_DIR,
                    fingerprint = fingerprint,
                    currentUid = Process.myUid(),
                )
                Ln.i("$TAG: staged PI mirror ready (category=${PathDiagnosis.pathCategoryOf(staged.absolutePath)})")
                staged.absolutePath
            }
        } catch (t: Throwable) {
            Ln.e("$TAG: stagePiFromPipe failed: ${t.javaClass.simpleName}: ${t.message}")
            ""
        }
    }

    /** 逐项独立授予特权权限，返回实际授到的位掩码，不抛出异常。 */
    fun grantPermissions(packageName: String?, uid: Int, permissions: Int): Int {
        if (packageName.isNullOrBlank()) return 0
        var granted = 0
        if (permissions and PrivilegedGrant.FGS_SPECIAL_USE != 0) {
            PermissionGrantHelper.grantForegroundServiceSpecialUse(packageName, uid)
        }
        if (permissions and PrivilegedGrant.SCHEDULE != 0) {
            PermissionGrantHelper.grantScheduleOps(packageName, uid)
        }
        if (permissions and PrivilegedGrant.NOTIFICATION != 0 &&
            PermissionGrantHelper.grantNotificationPermission(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.NOTIFICATION
        }
        if (permissions and PrivilegedGrant.BATTERY != 0 &&
            PermissionGrantHelper.grantBatteryOptimizationExemption(packageName)
        ) {
            granted = granted or PrivilegedGrant.BATTERY
        }
        if (permissions and PrivilegedGrant.BACKGROUND != 0 &&
            PermissionGrantHelper.grantBackgroundUnrestricted(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.BACKGROUND
        }
        if (permissions and PrivilegedGrant.OVERLAY != 0 &&
            PermissionGrantHelper.grantFloatingWindowPermission(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.OVERLAY
        }
        if (permissions and PrivilegedGrant.ACCESSIBILITY != 0 &&
            PermissionGrantHelper.grantAccessibilityService(AccessibilityHelperService.SERVICE_ID, packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.ACCESSIBILITY
        }
        if (permissions and PrivilegedGrant.STORAGE != 0 &&
            PermissionGrantHelper.grantStoragePermission(packageName, uid)
        ) {
            granted = granted or PrivilegedGrant.STORAGE
        }
        Ln.i("$TAG: grantPermissions($packageName) requested=$permissions granted=$granted")
        return granted
    }
}
