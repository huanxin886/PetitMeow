package io.github.huanxin886.petitmeow.core.logging

import io.github.huanxin886.petitmeow.core.json.AppJson
import java.security.MessageDigest
import kotlinx.serialization.EncodeDefault
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json

/** 单一导出入口支持的 4 种导出范围（对齐 RUN_OBSERVABILITY.md §5.4）。 */
@Serializable
sealed interface DiagnosticExportScope {
    val label: String

    @Serializable
    data object CurrentRun : DiagnosticExportScope {
        override val label: String = "current_run"
    }

    @Serializable
    data object LatestFailure : DiagnosticExportScope {
        override val label: String = "latest_failure"
    }

    @Serializable
    data class Session(val sessionOrExecutionId: String) : DiagnosticExportScope {
        override val label: String = "session"
    }

    /** 授权与启动诊断：即使从未启动任何任务、`executionId == null` 也必须可导出完整时间线。 */
    @Serializable
    data object AuthAndBoot : DiagnosticExportScope {
        override val label: String = "auth_and_boot"
    }
}

/** 导出包中单个文件的校验索引项。 */
@Serializable
data class ExportManifestFileEntry(
    val path: String,
    val sizeBytes: Long,
    val sha256: String,
    val category: String,
)

/** 缺失或被拒绝导出的文件说明（例如脱敏失败的截图记 `SCREENSHOT_REDACTION_FAILED`）。 */
@Serializable
data class ExportManifestMissingEntry(
    val path: String,
    val reason: String,
    val errorCode: String? = null,
)

/** 导出包丢弃与降级统计。 */
@Serializable
data class ExportManifestDropCounts(
    val droppedMetrics: Long = 0L,
    val droppedNonCritical: Long = 0L,
    val overBudgetFiles: Int = 0,
    val skippedUnreadableFiles: Int = 0,
    val omittedConfigKeys: Int = 0,
    val rejectedUnredactedScreenshots: Int = 0,
    val appLogDropped: Long = 0L,
)

/** 统一导出包 `manifest.json` 模型。 */
@Serializable
data class DiagnosticExportManifest(
    val schemaVersion: Int = OBSERVABILITY_SCHEMA_VERSION,
    val exportScope: String,
    val exportedAtUtc: String,
    val appSessionId: String,
    val executionId: String? = null,
    val snapshotRevision: Long? = null,
    val degraded: Boolean = false,
    val incompleteNoticeKey: String? = null,
    val degradeReason: String? = null,
    val eventCount: Int = 0,
    val files: List<ExportManifestFileEntry> = emptyList(),
    val missingFiles: List<ExportManifestMissingEntry> = emptyList(),
    val droppedCounts: ExportManifestDropCounts = ExportManifestDropCounts(),
)

/**
 * 兜底 `display.json` 结构（对齐 D-01 / 文档 I.4）；
 * 当未接入显示模块或远端未上报时，所有未观测字段严格为 `null` + `unknownReason`，绝不伪造 `0`。
 */
@OptIn(ExperimentalSerializationApi::class)
@Serializable
data class FallbackDisplayDiagnosticsJson(
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val schemaVersion: Int = 1,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val executionId: String? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val displayGeneration: Long? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val mode: String = OBSERVABILITY_UNKNOWN,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val display: String? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val capture: String? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val engineRenderSize: String? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val unknownReason: String = "DISPLAY_DIAGNOSTICS_UNAVAILABLE",
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val readyForBusinessInput: Boolean? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val flagTier: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val displayGroupId: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val creationPath: String? = null,
    @EncodeDefault(EncodeDefault.Mode.ALWAYS)
    val effectiveFlags: String? = null,
)

/**
 * 纯逻辑诊断摘要渲染器与校验辅助（生成 `summary.txt`、`events.jsonl`、`progress.json`、`config.redacted.json`、`manifest.json`）。
 *
 * 严格遵循证据驱动原则（H.3 L828）：
 * - 绝不对超时失败硬编码“未发出后续操作”；
 * - 仅当 `postTimeoutInputEvidenceCount == 0` 才写 `post_timeout_inputs=0 (verified)`；
 * - 旧日志回放如实输出 `post_timeout_inputs_detected=<n>`；未知则输出 `unknown`。
 */
object DiagnosticExportFormatter {
    private val prettyJson = AppJson.Pretty
    private val lineJson = Json {
        encodeDefaults = true
        explicitNulls = false
    }

    fun sha256Hex(bytes: ByteArray): String {
        val digest = MessageDigest.getInstance("SHA-256").digest(bytes)
        val hex = StringBuilder(digest.size * 2)
        for (b in digest) {
            hex.append(String.format("%02x", b.toInt() and 0xFF))
        }
        return hex.toString()
    }

    fun encodeProgressJson(snapshot: AuthoritativeRunSnapshot): String =
        prettyJson.encodeToString(AuthoritativeRunSnapshot.serializer(), snapshot) + "\n"

    fun encodeConfigJson(config: RedactedConfigSummary): String =
        prettyJson.encodeToString(RedactedConfigSummary.serializer(), config) + "\n"

    fun encodeFallbackDisplayJson(
        executionId: String?,
        displaySummary: DisplaySnapshotSummary?,
        unknownReason: String = "DISPLAY_DIAGNOSTICS_UNAVAILABLE",
    ): String {
        val payload = FallbackDisplayDiagnosticsJson(
            executionId = executionId,
            displayGeneration = displaySummary?.displayGeneration,
            unknownReason = displaySummary?.unknownReason ?: unknownReason,
            readyForBusinessInput = displaySummary?.readyForBusinessInput,
            flagTier = displaySummary?.flagTier,
            displayGroupId = displaySummary?.displayGroupId,
            creationPath = displaySummary?.creationPath,
            effectiveFlags = displaySummary?.effectiveFlags,
        )
        return prettyJson.encodeToString(FallbackDisplayDiagnosticsJson.serializer(), payload) + "\n"
    }

    fun encodeManifestJson(manifest: DiagnosticExportManifest): String =
        prettyJson.encodeToString(DiagnosticExportManifest.serializer(), manifest) + "\n"

    fun encodeEventsJsonl(
        events: List<StructuredLogEvent>,
        dynamicSecrets: Collection<String> = emptyList(),
    ): String {
        if (events.isEmpty()) return ""
        val sb = StringBuilder()
        for (raw in events) {
            val clean = ObservabilityRedactor.redactStructuredEvent(raw, dynamicSecrets)
            sb.append(lineJson.encodeToString(StructuredLogEvent.serializer(), clean))
            sb.append('\n')
        }
        return sb.toString()
    }

    /** 高频热路径聚合次数后缀：`repeatCount > 1` 时渲染为 `" (xN)"`，否则为空字符串。 */
    fun formatRepeatSuffix(repeatCount: Int?): String =
        if (repeatCount != null && repeatCount > 1) " (x$repeatCount)" else ""

    /**
     * 渲染纯英文/键控、已脱敏的 `summary.txt`（不含敏感字段，供开发者与工具快速定位首因与证据）。
     */
    fun renderSummaryText(
        scope: DiagnosticExportScope,
        snapshot: AuthoritativeRunSnapshot,
        events: List<StructuredLogEvent>,
        health: DiagnosticsHealth,
        dynamicSecrets: Collection<String> = emptyList(),
    ): String {
        val sb = StringBuilder()
        sb.append("PetitMeow Diagnostic Summary (v").append(OBSERVABILITY_SCHEMA_VERSION).append(")\n")
        sb.append("export_scope: ").append(scope.label).append('\n')
        sb.append("app_session_id: ").append(snapshot.appSessionId).append('\n')
        sb.append("attempt_id: ").append(snapshot.attemptId ?: OBSERVABILITY_UNKNOWN).append('\n')
        sb.append("execution_id: ").append(snapshot.executionId ?: "null").append('\n')
        sb.append("snapshot_revision: ").append(snapshot.snapshotRevision).append('\n')
        sb.append("session_phase: ").append(snapshot.sessionPhase.name).append('\n')
        sb.append("session_outcome: ").append(snapshot.sessionOutcome.name).append('\n')
        sb.append("stop_source: ").append(snapshot.stopSource.name).append('\n')
        sb.append("event_count: ").append(events.size).append('\n')

        if (health.degraded || snapshot.diagnosticsHealth.degraded) {
            val eff = if (health.degraded) health else snapshot.diagnosticsHealth
            sb.append("diagnostics_incomplete: true\n")
            sb.append("incomplete_notice_key: ").append(eff.incompleteNoticeKey ?: "obs_warn_diagnostics_incomplete").append('\n')
            sb.append("degrade_reason: ").append(eff.degradeReason ?: OBSERVABILITY_UNKNOWN).append('\n')
            sb.append("dropped_metrics: ").append(eff.droppedMetricsCount).append('\n')
            sb.append("dropped_non_critical: ").append(eff.droppedNonCriticalCount).append('\n')
        }

        val pf = snapshot.primaryFailure
        if (pf != null) {
            val pfRepeat = pf.evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 }
                ?: events.firstOrNull { it.eventId == pf.eventId }?.effectiveRepeatCount()
            sb.append("\n[Primary Failure]\n")
            sb.append("event_id: ").append(pf.eventId).append('\n')
            sb.append("stage: ").append(pf.stage).append('\n')
            sb.append("error_code: ").append(pf.errorCode).append(formatRepeatSuffix(pfRepeat)).append('\n')
            sb.append("module: ").append(pf.module).append('\n')
            sb.append("hint_key: ").append(pf.userHintKey).append('\n')
            sb.append("next_action: ").append(pf.nextActionKey).append('\n')
            if (pf.wallTime.isNotBlank()) sb.append("wall_time: ").append(pf.wallTime).append('\n')
            sb.append("elapsed_ms: ").append(pf.elapsedMs?.toString() ?: OBSERVABILITY_UNKNOWN).append('\n')
            if (pf.evidence.isNotEmpty()) {
                sb.append("evidence: ")
                    .append(pf.evidence.entries.joinToString(", ") { (k, v) -> "$k=$v" })
                    .append('\n')
            }
        }

        // 证据驱动原则：严格区分 0（已证实无后续输入）、>0（已证实仍有后续输入）与 null（未知）
        val postTimeoutInputs = snapshot.postTimeoutInputEvidenceCount
        if (pf?.errorCode == ObservabilityErrorCode.WORLD_HUD_TIMEOUT || postTimeoutInputs != null) {
            val verdict = when {
                postTimeoutInputs == null -> "unknown"
                postTimeoutInputs == 0 -> "0 (verified_no_subsequent_input)"
                else -> "$postTimeoutInputs (post_timeout_inputs_detected)"
            }
            sb.append("post_timeout_inputs: ").append(verdict).append('\n')
        }

        val auth = snapshot.authSummary
        if (auth != null) {
            sb.append("\n[Auth & Boot]\n")
            sb.append("stage: ").append(auth.stage).append('\n')
            sb.append("outcome: ").append(auth.outcome.name).append('\n')
            sb.append("error_code: ").append(auth.errorCode ?: "none").append('\n')
            sb.append("next_action: ").append(auth.nextAction ?: "none").append('\n')
            if (auth.evidence.isNotEmpty()) {
                sb.append("evidence: ")
                    .append(auth.evidence.entries.joinToString(", ") { (k, v) -> "$k=$v" })
                    .append('\n')
            }
        }

        val disp = snapshot.displaySummary
        if (disp != null) {
            sb.append("\n[Display]\n")
            sb.append("display_id: ").append(disp.displayId?.toString() ?: "null").append('\n')
            sb.append("display_generation: ").append(disp.displayGeneration?.toString() ?: "null").append('\n')
            sb.append("flag_tier: ").append(disp.flagTier?.toString() ?: "null").append('\n')
            sb.append("display_group_id: ").append(disp.displayGroupId?.toString() ?: "null").append('\n')
            sb.append("creation_path: ").append(disp.creationPath ?: "null").append('\n')
            sb.append("effective_flags: ").append(disp.effectiveFlags ?: "null").append('\n')
        }

        val q = snapshot.queueSummary
        if (q.planned > 0 || snapshot.tasks.isNotEmpty()) {
            sb.append("\n[Queue]\n")
            sb.append("planned=").append(q.planned)
                .append(" started=").append(q.started)
                .append(" settled=").append(q.settledCount)
                .append(" succeeded=").append(q.succeeded)
                .append(" failed=").append(q.failed)
                .append(" blocked=").append(q.blocked)
                .append(" cancelled=").append(q.cancelled)
                .append(" skipped=").append(q.skipped)
                .append('\n')
            for (t in snapshot.tasks) {
                sb.append("- #").append(t.planIndexOneBased)
                    .append(" [").append(t.taskInstanceId).append("] ")
                    .append(t.taskName)
                    .append(" status=").append(t.status.name)
                    .append(" attempt=").append(t.currentAttempt)
                    .append(" retries=").append(t.retryCount)
                val taskRepeat = t.evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 }
                if (t.errorCode != null) {
                    sb.append(" error_code=").append(t.errorCode).append(formatRepeatSuffix(taskRepeat))
                } else if (taskRepeat != null) {
                    sb.append(" repeat=").append(formatRepeatSuffix(taskRepeat).trim())
                }
                t.causeEventId?.let { sb.append(" cause_event_id=").append(it) }
                if (t.lateCallbacks.isNotEmpty()) {
                    sb.append(" late_callbacks=").append(t.lateCallbacks.size)
                }
                sb.append('\n')
            }
        }

        val aggregatedRepeats = events.mapNotNull { ev ->
            val count = ev.effectiveRepeatCount() ?: return@mapNotNull null
            ev to count
        }
        if (aggregatedRepeats.isNotEmpty()) {
            sb.append("\n[Aggregated Errors]\n")
            for ((ev, count) in aggregatedRepeats) {
                sb.append("- [").append(ev.stage).append("] ").append(ev.event)
                ev.errorCode?.takeIf(String::isNotBlank)?.let { sb.append(" error_code=").append(it) }
                sb.append(formatRepeatSuffix(count))
                ev.evidence["detail"]
                    ?.let(::sanitizeSingleLine)
                    ?.let { sb.append(" detail=").append(it) }
                sb.append('\n')
            }
        }

        val epLines = collectModelEpSummaryLines(snapshot, events)
        if (epLines.isNotEmpty()) {
            sb.append("\n[Model Execution Provider]\n")
            for (line in epLines) {
                sb.append("- ").append(line).append('\n')
            }
        }

        return ObservabilityRedactor.redactText(sb.toString(), dynamicSecrets)
    }

    private fun sanitizeSingleLine(raw: String): String? =
        raw.replace("\r\n", " ")
            .replace('\r', ' ')
            .replace('\n', ' ')
            .trim()
            .takeIf(String::isNotBlank)

    private fun collectModelEpSummaryLines(
        snapshot: AuthoritativeRunSnapshot,
        events: List<StructuredLogEvent>,
    ): List<String> {
        val lines = LinkedHashSet<String>()
        val coveredTaskEpCodes = HashSet<Pair<String, String>>()
        val coveredTaskStatusOnly = HashSet<String>()
        for (ev in events) {
            val epCode = resolveEpErrorCode(ev.errorCode, ev.evidence)
            val actualEp = ev.evidence["actual_ep"]?.takeIf(String::isNotBlank)
                ?: ev.evidence["active_ep"]?.takeIf(String::isNotBlank)
                ?: ev.evidence["ep"]?.takeIf(String::isNotBlank)
            val requestedEp = ev.evidence["requested_ep"]?.takeIf(String::isNotBlank)
            if (epCode == null && actualEp == null) continue
            val instanceId = ev.taskInstanceId?.takeIf(String::isNotBlank)
            if (instanceId != null) {
                if (epCode != null) {
                    coveredTaskEpCodes.add(instanceId to epCode)
                } else {
                    coveredTaskStatusOnly.add(instanceId)
                }
            }
            lines += formatModelEpLine(
                scope = ev.stage,
                code = epCode,
                model = ev.evidence["model"]?.takeIf(String::isNotBlank),
                requestedEp = requestedEp,
                actualEp = actualEp,
                repeatCount = ev.effectiveRepeatCount(),
                detail = ev.evidence["fallback_reason"] ?: ev.evidence["detail"],
            )
        }
        for (t in snapshot.tasks) {
            val epCode = resolveEpErrorCode(t.errorCode, t.evidence)
            val actualEp = t.evidence["actual_ep"]?.takeIf(String::isNotBlank)
                ?: t.evidence["active_ep"]?.takeIf(String::isNotBlank)
                ?: t.evidence["ep"]?.takeIf(String::isNotBlank)
            val requestedEp = t.evidence["requested_ep"]?.takeIf(String::isNotBlank)
            if (epCode == null && actualEp == null) continue
            if (epCode != null && (t.taskInstanceId to epCode) in coveredTaskEpCodes) continue
            if (epCode == null && t.taskInstanceId in coveredTaskStatusOnly) continue
            lines += formatModelEpLine(
                scope = t.taskName,
                code = epCode,
                model = t.evidence["model"]?.takeIf(String::isNotBlank),
                requestedEp = requestedEp,
                actualEp = actualEp,
                repeatCount = t.evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 },
                detail = t.evidence["fallback_reason"] ?: t.evidence["detail"],
            )
        }
        return lines.toList()
    }

    private fun resolveEpErrorCode(errorCode: String?, evidence: Map<String, String>): String? {
        val candidate = when {
            errorCode == ObservabilityErrorCode.MODEL_EP_FALLBACK ||
                errorCode == ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN -> errorCode
            else -> evidence["degradedErrorCode"]?.takeIf {
                it == ObservabilityErrorCode.MODEL_EP_FALLBACK ||
                    it == ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN
            }
        }
        return candidate
    }

    private fun formatModelEpLine(
        scope: String,
        code: String?,
        model: String?,
        requestedEp: String?,
        actualEp: String?,
        repeatCount: Int?,
        detail: String?,
    ): String {
        val sb = StringBuilder()
        sb.append('[').append(scope.ifBlank { "model" }).append(']')
        if (code != null) {
            sb.append(' ').append(code).append(formatRepeatSuffix(repeatCount))
        }
        model?.let(::sanitizeSingleLine)?.let { sb.append(" model=").append(it) }
        requestedEp?.let(::sanitizeSingleLine)?.let { sb.append(" requested_ep=").append(it) }
        actualEp?.let(::sanitizeSingleLine)?.let { sb.append(" actual_ep=").append(it) }
        detail?.let(::sanitizeSingleLine)?.let { sb.append(" detail=").append(it) }
        return sb.toString()
    }
}
