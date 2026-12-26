package com.aliothmoon.maafw.runner

import io.github.huanxin886.petitmeow.core.json.AppJson
import android.content.Context
import android.os.Build
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.VirtualDisplayStatus
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.uiTextFormatted
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.privileged.PrivilegedServicePort
import com.aliothmoon.maafw.util.EyeProtectionDetector
import io.github.huanxin886.petitmeow.core.logging.DisplaySnapshotSummary
import kotlinx.coroutines.withContext
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.longOrNull
import timber.log.Timber

/** 会让识别或操作出错的设备设置（对齐 MaaMeow 的启动前检查） */
data class DisplayHazards(
    /** 荣耀「智能分辨率」：降了应用的渲染分辨率，后台虚拟屏上识别会出错 */
    val smartResolution: Boolean = false,
    /** 护眼 / 夜光模式命中的设置项；null = 没开。偏色会影响图像识别 */
    val eyeProtectionSource: String? = null,
    /**
     * 小米没开「USB 调试（安全设置）」：shell 身份的触控注入被系统拦下，
     * 注入照样报成功，表现为「任务点了没反应」
     */
    val adbInputRestricted: Boolean = false,
    /**
     * 后台虚拟屏处于锁屏兼容档（flagTier > 0、或静默落入 displayGroupId == 0、或缺少 ALWAYS_UNLOCKED）：
     * 系统锁屏时任务会暂停、主屏可能丢输入焦点，应改用内置纯黑屏保。未建屏时为 false
     */
    val virtualDisplayCompat: Boolean = false,
    /** 当前观测到的后台虚拟屏摘要（供 RunLogRecorder.updateDisplaySummary 落盘）。 */
    val virtualDisplaySummary: DisplaySnapshotSummary? = null,
)

private val displaySummaryJson = AppJson.Lenient

/**
 * 判定后台虚拟屏是否存在系统锁屏兼容风险：
 * - 未建虚拟屏（`displayId <= 0` 或无活跃屏且 `flagTier < 0`）返回 false；
 * - 命中任意一条即判定兼容档不支持系统锁屏：
 *   1. `flagTier > 0`（权限降档建屏）；
 *   2. `displayGroupId == 0`（即便未抛异常也被 ROM 静默归入主屏显示组，随主屏锁屏休眠）；
 *   3. `effectiveFlags` 已观测且不含 `ALWAYS_UNLOCKED`。
 */
internal fun isVirtualDisplayCompatLockscreenRisk(
    flagTier: Int?,
    displayGroupId: Int?,
    effectiveFlags: String?,
    displayId: Int? = null,
): Boolean {
    if (displayId != null && displayId <= 0) return false
    if (displayId == null && (flagTier == null || flagTier < 0)) return false
    if (flagTier != null && flagTier > 0) return true
    if (displayGroupId == 0) return true
    if (!effectiveFlags.isNullOrBlank() && !containsEffectiveDisplayFlag(effectiveFlags, "ALWAYS_UNLOCKED")) {
        return true
    }
    return false
}

internal fun containsEffectiveDisplayFlag(effectiveFlags: String, flagName: String): Boolean {
    val trimmed = effectiveFlags.trim().removePrefix("[").removeSuffix("]")
    if (trimmed.isEmpty()) return false
    return trimmed.split(',').any { it.trim().equals(flagName, ignoreCase = true) }
}

/**
 * 判定后台虚拟屏是否被系统拒绝受信任/独立焦点权限（!effTrusted 或降档 tier>0 且落入主屏组 0）：
 * 仅对明确的非受信任降档兼容屏输出温和切换前台提示，零影响高版本可信独立显示组虚拟屏。
 */
internal fun isUntrustedVirtualDisplayFocusRisk(
    vdStatus: VirtualDisplayStatus?,
    summary: DisplaySnapshotSummary?,
): Boolean {
    if (vdStatus != null && vdStatus.displayId > 0) {
        if (vdStatus.effTrusted == false) return true
        if (vdStatus.flagTier > 0 && vdStatus.displayGroupId == 0) return true
    }
    val flags = summary?.effectiveFlags
    if (summary != null && (summary.displayId ?: 0) > 0 && !flags.isNullOrBlank()) {
        if (!containsEffectiveDisplayFlag(flags, "TRUSTED")) return true
    }
    return false
}

/** 从 `getVirtualDisplayInfo()` 或 `getDisplayDiagnosticsJson()` 解析结构化显示摘要。 */
internal fun parseDisplaySnapshotSummary(
    virtualDisplayInfoJson: String? = null,
    diagnosticsJson: String? = null,
    fallbackFlagTier: Int? = null,
): DisplaySnapshotSummary? {
    val infoObj = virtualDisplayInfoJson?.takeIf(String::isNotBlank)?.let { raw ->
        runCatching { displaySummaryJson.parseToJsonElement(raw).jsonObject }.getOrNull()
    }
    val diagObj = diagnosticsJson?.takeIf(String::isNotBlank)?.let { raw ->
        runCatching { displaySummaryJson.parseToJsonElement(raw).jsonObject }.getOrNull()
    }
    if (infoObj == null && diagObj == null && (fallbackFlagTier == null || fallbackFlagTier < 0)) {
        return null
    }

    val diagDisplay = diagObj?.get("display") as? JsonObject
    val diagRequested = diagObj?.get("requested") as? JsonObject
    val diagCapture = diagObj?.get("capture") as? JsonObject
    val diagFrameHealth = diagObj?.get("frameHealth") as? JsonObject

    val displayId = (infoObj?.intField("displayId") ?: diagDisplay?.intField("id"))?.takeIf { it > 0 }
    val displayGen = (infoObj?.longField("displayGeneration") ?: diagObj?.longField("displayGeneration"))
        ?.takeIf { it > 0L }
    val flagTier = (infoObj?.intField("flagTier")
        ?: diagDisplay?.intField("flagTier")
        ?: fallbackFlagTier)?.takeIf { it >= 0 }
    val displayGroupId = (infoObj?.intField("displayGroupId") ?: diagObj?.intField("displayGroupId"))
        ?.takeIf { it >= 0 }
    val creationPath = infoObj?.stringField("creationPath") ?: diagObj?.stringField("creationPath")
    val effectiveFlags = infoObj?.stringField("effectiveFlags") ?: diagDisplay?.stringField("flags")

    val reqW = infoObj?.intField("width") ?: diagRequested?.intField("width")
    val reqH = infoObj?.intField("height") ?: diagRequested?.intField("height")
    val reqDpi = infoObj?.intField("dpi") ?: diagRequested?.intField("dpi")
    val requestedSize = formatSizeTriple(reqW, reqH, reqDpi)

    val actW = infoObj?.intField("actualWidth")?.takeIf { it > 0 } ?: diagDisplay?.intField("width")?.takeIf { it > 0 }
    val actH = infoObj?.intField("actualHeight")?.takeIf { it > 0 } ?: diagDisplay?.intField("height")?.takeIf { it > 0 }
    val actDpi = infoObj?.intField("actualDpi")?.takeIf { it > 0 } ?: diagDisplay?.intField("dpi")?.takeIf { it > 0 }
    val actualSize = formatSizeTriple(actW, actH, actDpi)

    val frameId = (infoObj?.longField("producedFrameSeq") ?: diagCapture?.longField("frameId"))?.takeIf { it >= 0L }
    val frameAgeMs = (infoObj?.longField("frameAgeMs") ?: diagCapture?.longField("ageMs"))?.takeIf { it >= 0L }
    val readyForInput = infoObj?.booleanField("readyForBusinessInput") ?: diagObj?.booleanField("readyForBusinessInput")
    val diagHealthStatus = diagFrameHealth?.stringField("status")
    val diagHealthOk = diagHealthStatus.equals("OK", ignoreCase = true) ||
        diagHealthStatus.equals("HEALTHY", ignoreCase = true)
    val errorCode = infoObj?.stringField("failureReason")
        ?: if (diagHealthOk) null else diagFrameHealth?.stringField("errorCode")
    val unknownReason = diagObj?.stringField("unknownReason")

    if (displayId == null && displayGen == null && flagTier == null && displayGroupId == null &&
        creationPath == null && effectiveFlags == null
    ) {
        return null
    }
    return DisplaySnapshotSummary(
        displayId = displayId,
        displayGeneration = displayGen,
        frameId = frameId,
        frameAgeMs = frameAgeMs,
        requestedSize = requestedSize,
        actualSize = actualSize,
        readyForBusinessInput = readyForInput,
        errorCode = errorCode,
        unknownReason = unknownReason,
        flagTier = flagTier,
        displayGroupId = displayGroupId,
        creationPath = creationPath,
        effectiveFlags = effectiveFlags,
    )
}

private fun formatSizeTriple(w: Int?, h: Int?, dpi: Int?): String? {
    if (w == null || h == null || w <= 0 || h <= 0) return null
    return if (dpi != null && dpi > 0) "${w}x${h}@${dpi}" else "${w}x${h}"
}

private fun JsonObject.intField(key: String): Int? =
    runCatching { this[key]?.jsonPrimitive?.intOrNull }.getOrNull()

private fun JsonObject.longField(key: String): Long? =
    runCatching { this[key]?.jsonPrimitive?.longOrNull }.getOrNull()

private fun JsonObject.booleanField(key: String): Boolean? =
    runCatching { this[key]?.jsonPrimitive?.booleanOrNull }.getOrNull()

private fun JsonObject.stringField(key: String): String? =
    runCatching {
        val prim = this[key]?.jsonPrimitive ?: return@runCatching null
        if (!prim.isString) return@runCatching null
        prim.content.trim().takeIf { it.isNotEmpty() }
    }.getOrNull()

/** 现读，不缓存：两项用户随时会在系统设置里改 */
fun interface DisplayHazardProbe {
    suspend fun read(): DisplayHazards
}

/**
 * 护眼与 adbinput 在 app 里读，智能分辨率问特权进程：前两者 app 读得到；
 * 后者对齐 MaaMeow 走 shell 身份读
 *
 * 只用已有连接，不发起绑定：检查必须零副作用（见 [RunPrecheck]）。没连上就当没开——
 * 手动开跑时特权进程基本都连着，真没连上 Runner 自己会报
 */
class SystemDisplayHazardProbe(
    private val context: Context,
    private val servicePort: PrivilegedServicePort,
) : DisplayHazardProbe {

    override suspend fun read(): DisplayHazards = withContext(MaaDispatchers.IO) {
        val service = servicePort.serviceOrNull()
        val smartResolution = try {
            service?.isSmartResolutionEnabled() == true
        } catch (e: Exception) {
            Timber.w(e, "isSmartResolutionEnabled failed")
            false
        }
        val flagTier = runCatching { service?.virtualDisplayFlagTier }.getOrNull()
        val infoJson = runCatching { service?.getVirtualDisplayInfo() }.getOrNull()
        val diagJson = if (infoJson.isNullOrBlank()) {
            runCatching { service?.getDisplayDiagnosticsJson("", null) }.getOrNull()
        } else {
            null
        }
        val summary = parseDisplaySnapshotSummary(
            virtualDisplayInfoJson = infoJson,
            diagnosticsJson = diagJson,
            fallbackFlagTier = flagTier,
        )
        val compatRisk = isVirtualDisplayCompatLockscreenRisk(
            flagTier = summary?.flagTier ?: flagTier,
            displayGroupId = summary?.displayGroupId,
            effectiveFlags = summary?.effectiveFlags,
            displayId = summary?.displayId,
        )
        DisplayHazards(
            smartResolution = smartResolution,
            eyeProtectionSource = EyeProtectionDetector.detect(context),
            adbInputRestricted = XiaomiAdbInput.isRestricted(),
            virtualDisplayCompat = compatRisk,
            virtualDisplaySummary = summary,
        )
    }
}

/**
 * 开跑前问一句：先 adbinput（点了没反应最难查）、再智能分辨率（只坑后台模式）、再护眼
 *
 * 都是提醒：定时与悬浮窗没人能点头，照常开跑，由 [DisplayHazardNoticeHook] 记进运行日志
 */
class DisplayHazardPrecheck(private val probe: DisplayHazardProbe) : RunPrecheck {

    override val id: String = ID

    override suspend fun evaluate(ctx: RunContext): Verdict {
        val askAdbInput = ADB_INPUT !in ctx.acknowledged
        val askSmartResolution = ctx.runMode == RunMode.BACKGROUND && SMART_RESOLUTION !in ctx.acknowledged
        val askEyeProtection = EYE_PROTECTION !in ctx.acknowledged
        if (!askAdbInput && !askSmartResolution && !askEyeProtection) return Verdict.Pass

        val hazards = probe.read()
        return when {
            askAdbInput && hazards.adbInputRestricted -> Verdict.NeedsConfirmation(
                ADB_INPUT,
                uiTextOf(R.string.precheck_adb_input_restricted),
                advisory = true,
            )

            askSmartResolution && hazards.smartResolution -> Verdict.NeedsConfirmation(
                SMART_RESOLUTION,
                uiTextOf(R.string.precheck_smart_resolution_enabled),
                advisory = true,
            )

            askEyeProtection && hazards.eyeProtectionSource != null -> Verdict.NeedsConfirmation(
                EYE_PROTECTION,
                uiTextOf(R.string.precheck_eye_protection_enabled),
                advisory = true,
            )

            else -> Verdict.Pass
        }
    }

    companion object {
        const val ID = "display-hazard"
        val ADB_INPUT = ConfirmToken("adb-input")
        val SMART_RESOLUTION = ConfirmToken("smart-resolution")
        val EYE_PROTECTION = ConfirmToken("eye-protection")
    }
}

/**
 * 开跑后把仍开着的显示设置记进本轮运行日志，并同步本轮建屏显示摘要到 [RunJournal]。
 *
 * 用户点过「仍然启动」也照记：识别出错时翻日志能直接看到原因。
 * 挂 [Anchor.AfterAccepted]：投递之前本轮的日志还没开
 */
class DisplayHazardNoticeHook(
    private val probe: DisplayHazardProbe,
    private val journal: RunJournal,
    private val virtualDisplayStatus: suspend () -> VirtualDisplayStatus? = { null },
    private val sdkInt: () -> Int = { Build.VERSION.SDK_INT },
) : RunEnvHook {

    override val id: String = "display-hazard-notice"
    override val anchor: Anchor = Anchor.AfterAccepted
    override val order: Int = HookOrder.DISPLAY_HAZARD_NOTICE

    /** 报个信而已 */
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val hazards = probe.read()
        if (ctx.runMode == RunMode.BACKGROUND) {
            hazards.virtualDisplaySummary?.let(journal::updateDisplaySummary)
        }
        val smartResolution = hazards.smartResolution && ctx.runMode == RunMode.BACKGROUND
        val vdStatus = if (ctx.runMode == RunMode.BACKGROUND) virtualDisplayStatus() else null
        val untrustedFocusRisk = ctx.runMode == RunMode.BACKGROUND &&
            isUntrustedVirtualDisplayFocusRisk(vdStatus, hazards.virtualDisplaySummary)
        val compatDisplay = ctx.runMode == RunMode.BACKGROUND &&
            (hazards.virtualDisplayCompat || (vdStatus?.flagTier ?: -1) > 0)
        val group0Display = !compatDisplay &&
            ctx.runMode == RunMode.BACKGROUND &&
            sdkInt() >= AndroidVersions.API_33_ANDROID_13 &&
            vdStatus != null &&
            vdStatus.displayId >= 0 &&
            vdStatus.displayGroupId == 0
        if (!hazards.adbInputRestricted && !smartResolution && hazards.eyeProtectionSource == null &&
            !compatDisplay && !group0Display && !untrustedFocusRisk
        ) {
            return EngageResult.Skipped()
        }

        if (untrustedFocusRisk) {
            journal.warn(ctx.executionId, uiTextOf(R.string.run_log_virtual_display_untrusted_focus_hint))
        }
        if (compatDisplay) {
            journal.warn(ctx.executionId, uiTextOf(R.string.run_log_virtual_display_compat))
        } else if (group0Display) {
            journal.warn(ctx.executionId, uiTextOf(R.string.run_log_virtual_display_group0))
        }
        if (hazards.adbInputRestricted) {
            journal.warn(ctx.executionId, uiTextOf(R.string.run_log_adb_input_restricted))
        }
        if (smartResolution) {
            journal.warn(ctx.executionId, uiTextOf(R.string.run_log_smart_resolution_enabled))
        }
        hazards.eyeProtectionSource?.let { source ->
            journal.warn(
                ctx.executionId,
                uiTextOf(R.string.run_log_eye_protection_enabled, uiTextFormatted(source)),
            )
        }
        // 记了就算挂上，触发日志里能看出这轮报过
        return EngageResult.Engaged(Release { })
    }
}
