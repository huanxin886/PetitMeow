package com.aliothmoon.maafw.telemetry

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import com.aliothmoon.maafw.capability.UidMasker
import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.log.LogExportCollector
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.FishingFunnelSummary
import io.github.huanxin886.petitmeow.core.logging.ModelTimingSummary
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_SCHEMA_VERSION
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.RoundTimingSnapshot
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.TaskLifecycleStatus
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.serialization.EncodeDefault
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import timber.log.Timber
import java.io.ByteArrayOutputStream
import java.io.File
import java.util.Locale
import kotlin.math.max
import kotlin.math.roundToInt

/** Per-task structured execution diagnostics stored inside `debug/runs/<run_id>/report.json`. */
@OptIn(ExperimentalSerializationApi::class)
@Serializable
data class RunTaskDiagnostic(
    @SerialName("task_id") val taskId: String,
    val label: String = "",
    val group: String = "",
    val status: String = STATUS_OK,
    @SerialName("duration_ms") val durationMs: Long = 0L,
    @SerialName("step_count") val stepCount: Int = 0,
    val counters: Map<String, Double> = emptyMap(),
    @SerialName("match_scores") val matchScores: Map<String, Double> = emptyMap(),
    @SerialName("error_code") val errorCode: String? = null,
    @SerialName("error_message") val errorMessage: String? = null,
    @SerialName("failure_node") val failureNode: String? = null,
    @SerialName("failure_stage") val failureStage: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("task_instance_id") val taskInstanceId: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("task_attempt") val taskAttempt: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("retry_count") val retryCount: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("cause_event_id") val causeEventId: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("late_callback_count") val lateCallbackCount: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("repeat_count") val repeatCount: Int? = null,
    @SerialName("route_timing_counters") val routeTimingCounters: Map<String, Double> = emptyMap(),
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("op_timings") val opTimings: List<OpTimingEntry> = emptyList(),
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("model_timings") val modelTimings: List<ModelTimingSummary> = emptyList(),
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("slow_rounds") val slowRounds: List<RoundTimingSnapshot> = emptyList(),
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("fishing_funnel") val fishingFunnel: FishingFunnelSummary? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("total_rounds") val totalRounds: Int = 0,
) {
    companion object {
        const val STATUS_OK = "ok"
        const val STATUS_FAILED = "failed"
        const val STATUS_CANCELLED = "cancelled"
        const val STATUS_RUNNING = "running"
        const val STATUS_PLANNED = "planned"
        const val STATUS_BLOCKED = "blocked"
        const val STATUS_SKIPPED = "skipped"
    }
}

/** Structured per-run diagnostic snapshot persisted under `<filesDir>/debug/runs/<run_id>/report.json`. */
@OptIn(ExperimentalSerializationApi::class)
@Serializable
data class RunDiagnosticReport(
    @SerialName("run_id") val runId: String,
    @SerialName("started_at_ms") val startedAtMs: Long,
    @SerialName("duration_ms") val durationMs: Long = 0L,
    val outcome: String = OUTCOME_OK,
    val backend: String = "",
    @SerialName("display_mode") val displayMode: String = "",
    val resolution: String = "",
    @SerialName("safe_insets") val safeInsets: String = "0,0,0,0",
    @SerialName("fps_avg") val fpsAvg: Double = 0.0,
    @SerialName("fps_p50") val fpsP50: Double = 0.0,
    @SerialName("fps_p95") val fpsP95: Double = 0.0,
    val tasks: List<RunTaskDiagnostic> = emptyList(),
    @SerialName("recent_logs") val recentLogs: List<String> = emptyList(),
    @SerialName("stderr_tail") val stderrTail: List<String> = emptyList(),
    val screenshots: List<String> = emptyList(),
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("schema_version") val schemaVersion: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("snapshot_revision") val snapshotRevision: Long? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("app_session_id") val appSessionId: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("attempt_id") val attemptId: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("session_phase") val sessionPhase: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("stop_source") val stopSource: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("primary_error_code") val primaryErrorCode: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("primary_cause_event_id") val primaryCauseEventId: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("diagnostics_incomplete") val diagnosticsIncomplete: Boolean? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("display_generation") val displayGeneration: Long? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("post_timeout_inputs") val postTimeoutInputs: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("inference_ep") val inferenceEp: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("model_ep_notes") val modelEpNotes: List<String> = emptyList(),
) {
    companion object {
        const val OUTCOME_OK = "ok"
        const val OUTCOME_FAILED = "failed"
        const val OUTCOME_CANCELLED = "cancelled"
        const val OUTCOME_NOT_RUN = "not_run"
        const val OUTCOME_INTERRUPTED = "interrupted"
        const val OUTCOME_PARTIAL = "completed_with_failures"

        /**
         * 直接由权威不可变快照投影 `RunDiagnosticReport`，严格继承同一 [AuthoritativeRunSnapshot.snapshotRevision]，
         * 杜绝报告层独立重算任务成败导致与任务卡/通知/悬浮窗矛盾。
         */
        fun fromAuthoritativeSnapshot(
            snapshot: AuthoritativeRunSnapshot,
            backend: String = "",
            displayMode: String = "",
            resolution: String = snapshot.displaySummary?.actualSize
                ?: snapshot.displaySummary?.requestedSize.orEmpty(),
            safeInsets: String = "0,0,0,0",
            recentLogs: List<String> = emptyList(),
            stderrTail: List<String> = emptyList(),
            screenshots: List<String> = emptyList(),
        ): RunDiagnosticReport {
            val started = snapshot.startedAtEpochMs ?: snapshot.updatedAtEpochMs
            val duration = snapshot.endedAtEpochMs?.let { (it - started).coerceAtLeast(0L) } ?: 0L
            val reportOutcome = when (snapshot.sessionOutcome) {
                SessionOutcome.COMPLETED -> OUTCOME_OK
                SessionOutcome.COMPLETED_WITH_FAILURES -> OUTCOME_PARTIAL
                SessionOutcome.CANCELLED -> OUTCOME_CANCELLED
                SessionOutcome.NOT_RUN -> OUTCOME_NOT_RUN
                SessionOutcome.INTERRUPTED -> OUTCOME_INTERRUPTED
                SessionOutcome.FAILED, SessionOutcome.PENDING -> OUTCOME_FAILED
            }
            val mappedTasks = snapshot.tasks.map { t ->
                val status = when (t.status) {
                    TaskLifecycleStatus.SUCCEEDED -> RunTaskDiagnostic.STATUS_OK
                    TaskLifecycleStatus.FAILED -> RunTaskDiagnostic.STATUS_FAILED
                    TaskLifecycleStatus.CANCELLED -> RunTaskDiagnostic.STATUS_CANCELLED
                    TaskLifecycleStatus.BLOCKED -> RunTaskDiagnostic.STATUS_BLOCKED
                    TaskLifecycleStatus.SKIPPED -> RunTaskDiagnostic.STATUS_SKIPPED
                    TaskLifecycleStatus.RUNNING -> RunTaskDiagnostic.STATUS_RUNNING
                    TaskLifecycleStatus.PLANNED -> RunTaskDiagnostic.STATUS_PLANNED
                }
                RunTaskDiagnostic(
                    taskId = t.taskName,
                    label = t.label,
                    status = status,
                    durationMs = t.durationMs ?: 0L,
                    errorCode = t.errorCode,
                    errorMessage = if (status != RunTaskDiagnostic.STATUS_OK) {
                        t.evidence["detail"]?.takeIf(String::isNotBlank)
                    } else {
                        null
                    },
                    failureStage = if (status != RunTaskDiagnostic.STATUS_OK) {
                        t.evidence["lastStage"]?.takeIf(String::isNotBlank)
                    } else {
                        null
                    },
                    taskInstanceId = t.taskInstanceId,
                    taskAttempt = t.currentAttempt,
                    retryCount = t.retryCount,
                    causeEventId = t.causeEventId,
                    lateCallbackCount = t.lateCallbacks.size.takeIf { it > 0 },
                    repeatCount = t.evidence["repeat_count"]?.toIntOrNull()?.takeIf { it > 1 },
                )
            }
            fun sanitizeSingleLine(raw: String?): String? =
                raw?.replace("\r\n", " ")?.replace('\r', ' ')?.replace('\n', ' ')
                    ?.trim()?.takeIf(String::isNotBlank)

            val extractedEpNotes = snapshot.tasks.mapNotNull { t ->
                val epCode = when {
                    t.errorCode == ObservabilityErrorCode.MODEL_EP_FALLBACK ||
                        t.errorCode == ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN -> t.errorCode
                    else -> t.evidence["degradedErrorCode"]?.takeIf {
                        it == ObservabilityErrorCode.MODEL_EP_FALLBACK ||
                            it == ObservabilityErrorCode.MODEL_EP_CIRCUIT_OPEN
                    }
                }
                val model = sanitizeSingleLine(t.evidence["model"])
                val actualEp = sanitizeSingleLine(
                    t.evidence["actual_ep"] ?: t.evidence["active_ep"] ?: t.evidence["ep"],
                )
                val requestedEp = sanitizeSingleLine(t.evidence["requested_ep"])
                if (epCode == null && actualEp == null) return@mapNotNull null
                val detail = sanitizeSingleLine(t.evidence["fallback_reason"] ?: t.evidence["detail"])
                val cleanTask = sanitizeSingleLine(t.taskName) ?: "model"
                buildString {
                    append('[').append(cleanTask).append("] ")
                    append(epCode ?: "MODEL_EP")
                    if (model != null) append(" model=").append(model)
                    if (requestedEp != null) append(" requested_ep=").append(requestedEp)
                    if (actualEp != null) append(" actual_ep=").append(actualEp)
                    if (detail != null) append(" detail=").append(detail)
                }
            }.distinct()
            return RunDiagnosticReport(
                runId = snapshot.executionId ?: snapshot.appSessionId,
                startedAtMs = started,
                durationMs = duration,
                outcome = reportOutcome,
                backend = backend,
                displayMode = displayMode,
                resolution = resolution,
                safeInsets = safeInsets,
                tasks = mappedTasks,
                recentLogs = recentLogs,
                stderrTail = stderrTail,
                screenshots = screenshots,
                schemaVersion = OBSERVABILITY_SCHEMA_VERSION,
                snapshotRevision = snapshot.snapshotRevision,
                appSessionId = snapshot.appSessionId,
                attemptId = snapshot.attemptId,
                sessionPhase = snapshot.sessionPhase.name,
                stopSource = snapshot.stopSource.name,
                primaryErrorCode = snapshot.primaryFailure?.errorCode,
                primaryCauseEventId = snapshot.primaryFailure?.eventId,
                diagnosticsIncomplete = snapshot.diagnosticsHealth.degraded.takeIf { it },
                displayGeneration = snapshot.displaySummary?.displayGeneration,
                postTimeoutInputs = snapshot.postTimeoutInputEvidenceCount,
                modelEpNotes = extractedEpNotes,
            )
        }
    }

    /**
     * 用同一 `snapshotRevision` 的权威快照覆写本地遥测报告的结局、首因与任务状态，
     * 同时保留本地采集的 FPS、步数、匹配分数、日志尾与截图作为辅助证据，杜绝报告与任务卡/通知口径矛盾。
     */
    fun reconciledWithAuthoritativeSnapshot(
        snapshot: AuthoritativeRunSnapshot,
    ): RunDiagnosticReport {
        val projected = fromAuthoritativeSnapshot(
            snapshot = snapshot,
            backend = backend,
            displayMode = displayMode,
            resolution = resolution.ifBlank {
                snapshot.displaySummary?.actualSize ?: snapshot.displaySummary?.requestedSize.orEmpty()
            },
            safeInsets = safeInsets,
            recentLogs = recentLogs,
            stderrTail = stderrTail,
            screenshots = screenshots,
        )
        val localByInstance = tasks
            .filter { !it.taskInstanceId.isNullOrBlank() }
            .associateBy { it.taskInstanceId!! to (it.taskAttempt ?: 1) }
        val mergedTasks = if (projected.tasks.isEmpty()) {
            tasks
        } else {
            projected.tasks.mapIndexed { idx, authTask ->
                val local = if (
                    authTask.status == RunTaskDiagnostic.STATUS_BLOCKED ||
                    authTask.status == RunTaskDiagnostic.STATUS_PLANNED
                ) {
                    null
                } else {
                    val exact = authTask.taskInstanceId?.let { id ->
                        localByInstance[id to (authTask.taskAttempt ?: 1)]?.takeIf { it.taskId == authTask.taskId }
                    }
                    // 仅兼容旧持久化报告里无 instanceId 的唯一首次尝试，绝不跨重试或同名任务猜配。
                    exact ?: tasks.getOrNull(idx)?.takeIf { legacy ->
                        legacy.taskInstanceId.isNullOrBlank() && legacy.taskId == authTask.taskId &&
                            (legacy.taskAttempt ?: 1) == 1 && (authTask.taskAttempt ?: 1) == 1 &&
                            tasks.count { it.taskId == authTask.taskId } == 1 &&
                            projected.tasks.count { it.taskId == authTask.taskId } == 1
                    }
                }
                if (local == null) {
                    authTask
                } else {
                    authTask.copy(
                        group = local.group,
                        durationMs = if (authTask.durationMs > 0L) authTask.durationMs else local.durationMs,
                        stepCount = local.stepCount,
                        counters = local.counters,
                        routeTimingCounters = local.routeTimingCounters,
                        matchScores = local.matchScores,
                        errorCode = authTask.errorCode ?: local.errorCode,
                        errorMessage = local.errorMessage ?: authTask.errorMessage,
                        failureNode = local.failureNode,
                        failureStage = local.failureStage ?: authTask.failureStage,
                        repeatCount = authTask.repeatCount ?: local.repeatCount,
                        opTimings = local.opTimings,
                        modelTimings = local.modelTimings,
                        slowRounds = local.slowRounds,
                        fishingFunnel = local.fishingFunnel,
                        totalRounds = local.totalRounds,
                    )
                }
            }
        }
        return projected.copy(
            durationMs = if (projected.durationMs > 0L) projected.durationMs else durationMs,
            fpsAvg = fpsAvg,
            fpsP50 = fpsP50,
            fpsP95 = fpsP95,
            tasks = mergedTasks,
            inferenceEp = inferenceEp ?: projected.inferenceEp,
            modelEpNotes = (modelEpNotes + projected.modelEpNotes).distinct(),
        )
    }
}

/** Origin bucket for local debug screenshots surfaced in the in-app gallery. */
enum class SnapshotSource {
    RUN_DIAGNOSTICS,
    ON_ERROR,
    INSPECT,
}

/** Lazy screenshot metadata entry; raw bitmaps are decoded & UID-masked only on display. */
data class SnapshotItem(
    val file: File,
    val name: String,
    val source: SnapshotSource,
    val runId: String?,
    val modifiedAtMs: Long,
    val sizeBytes: Long,
    val alreadyMasked: Boolean,
)

/** Classified error category used by UI to render localized contextual remediation hints. */
enum class ErrorHintKind {
    DISPLAY_TARGET_DRIFTED,
    VIRTUAL_DISPLAY_DISCONNECTED,
    WHITE_SPLASH_TIMEOUT,
    LOW_STAMINA,
    ACCESSIBILITY_PINCH,
    ADB_INPUT_RESTRICTED,
    AGENT_CRASH,
    TEMPLATE_NOT_FOUND,
    UNKNOWN,
}

/**
 * Local offline diagnostics repository managing:
 * - Structured JSON snapshots under `<filesDir>/debug/runs/<run_id>/report.json` (retaining latest 30 runs).
 * - UID-masked JPEG compression (`<= 250 KiB`, bottom-right `(1010..1280, 675..720)` blacked out via [UidMasker]).
 * - Lazy snapshot discovery across `debug/runs/`, `log/on_error/`, and `debug/inspect/`.
 */
class RunDiagnosticsStore(
    val runsDir: File,
    private val maxRetainedRuns: Int = MAX_RETAINED_RUNS,
) {
    private val safeMaxRuns = maxRetainedRuns.coerceAtLeast(1)

    fun runDir(runId: String): File {
        val safeId = requireSafeRunId(runId)
        return File(runsDir, safeId)
    }

    fun reportFile(runId: String): File = File(runDir(runId), REPORT_FILE_NAME)

    /** Scrubs text fields, atomically writes `report.json`, and prunes runs beyond [maxRetainedRuns]. */
    fun saveReport(
        report: RunDiagnosticReport,
        dynamicSecrets: Collection<String> = emptyList(),
    ): File {
        val safeId = sanitizeRunId(report.runId)
        val dir = File(runsDir, safeId).apply { mkdirs() }
        val existingShots = dir.listFiles()
            ?.asSequence()
            ?.filter { it.isFile && it.extension.lowercase(Locale.ROOT) in IMAGE_EXTENSIONS }
            ?.map { it.name }
            ?.sorted()
            ?.toList()
            .orEmpty()
        val mergedShots = (report.screenshots + existingShots)
            .map { it.substringAfterLast('/').substringAfterLast('\\') }
            .filter { it.isNotBlank() && isSafeFileName(it) }
            .distinct()
        val scrubbed = report.scrubbed(safeId, mergedShots, dynamicSecrets)
        val encoded = STORE_JSON.encodeToString(scrubbed)
        val target = File(dir, REPORT_FILE_NAME)
        writeAtomically(target, encoded)
        pruneOldRuns(safeMaxRuns)
        return target
    }

    /** 容错写入权威快照投影报告；磁盘满或权限异常时返回 null 而不抛异常阻塞停机。 */
    fun saveFromAuthoritativeSnapshot(
        snapshot: AuthoritativeRunSnapshot,
        backend: String = "",
        displayMode: String = "",
        recentLogs: List<String> = emptyList(),
        stderrTail: List<String> = emptyList(),
        dynamicSecrets: Collection<String> = emptyList(),
    ): File? = runCatching {
        val report = RunDiagnosticReport.fromAuthoritativeSnapshot(
            snapshot = snapshot,
            backend = backend,
            displayMode = displayMode,
            recentLogs = recentLogs,
            stderrTail = stderrTail,
        )
        saveReport(report, dynamicSecrets)
    }.onFailure {
        Timber.w(it, "Failed to persist authoritative diagnostic report for %s", snapshot.executionId ?: snapshot.appSessionId)
    }.getOrNull()

    fun loadReport(runId: String): RunDiagnosticReport? {
        if (!isSafeRunId(runId)) return null
        val file = File(File(runsDir, runId), REPORT_FILE_NAME)
        if (!file.isFile) return null
        return runCatching {
            STORE_JSON.decodeFromString<RunDiagnosticReport>(file.readText(Charsets.UTF_8))
        }.onFailure {
            Timber.w(it, "Failed to parse run diagnostic report: %s", file.name)
        }.getOrNull()
    }

    fun listReports(limit: Int = safeMaxRuns): List<RunDiagnosticReport> {
        if (!runsDir.isDirectory) return emptyList()
        val dirs = runsDir.listFiles()?.filter { it.isDirectory && isSafeRunId(it.name) }.orEmpty()
        return dirs.mapNotNull { dir ->
            val file = File(dir, REPORT_FILE_NAME)
            if (!file.isFile) return@mapNotNull null
            runCatching {
                STORE_JSON.decodeFromString<RunDiagnosticReport>(file.readText(Charsets.UTF_8))
            }.getOrNull()
        }
            .sortedByDescending { it.startedAtMs }
            .take(limit.coerceAtLeast(1))
    }

    fun latestReport(): RunDiagnosticReport? = listReports(limit = 1).firstOrNull()

    /** Keeps at most [maxRuns] newest run directories sorted by `started_at_ms` (fallback `lastModified`). */
    fun pruneOldRuns(maxRuns: Int = safeMaxRuns): Int {
        if (!runsDir.isDirectory) return 0
        val keep = maxRuns.coerceAtLeast(1)
        val dirs = runsDir.listFiles()?.filter { it.isDirectory }.orEmpty()
        if (dirs.size <= keep) return 0
        val ranked = dirs.sortedByDescending { dir ->
            val report = File(dir, REPORT_FILE_NAME)
            val parsedTs = if (report.isFile) {
                runCatching {
                    STORE_JSON.decodeFromString<RunDiagnosticReport>(report.readText(Charsets.UTF_8)).startedAtMs
                }.getOrNull()
            } else {
                null
            }
            parsedTs ?: max(report.lastModified(), dir.lastModified())
        }
        var deleted = 0
        ranked.drop(keep).forEach { stale ->
            if (stale.deleteRecursively()) deleted++
        }
        return deleted
    }

    /** Masks bottom-right UID and writes JPEG `<= 250 KiB` into `debug/runs/<runId>/<label>.jpg`. */
    fun saveMaskedScreenshot(
        runId: String,
        label: String,
        bitmap: Bitmap,
        maxBytes: Int = MAX_SCREENSHOT_BYTES,
    ): File? {
        val jpeg = maskAndCompressToJpegBytes(bitmap, maxBytes) ?: return null
        return writeMaskedScreenshotBytes(runId, label, jpeg)
    }

    /** Decodes [sourceFile] OOM-safely, masks bottom-right UID, and stores JPEG `<= 250 KiB` in `debug/runs/<runId>/`. */
    fun saveMaskedScreenshot(
        runId: String,
        label: String,
        sourceFile: File,
        maxBytes: Int = MAX_SCREENSHOT_BYTES,
    ): File? {
        if (!sourceFile.isFile) return null
        val decoded = decodeMaskedBitmap(sourceFile, maxSidePx = MAX_DECODE_SIDE_PX) ?: return null
        return try {
            saveMaskedScreenshot(runId, label, decoded, maxBytes)
        } finally {
            decoded.recycle()
        }
    }

    private fun writeMaskedScreenshotBytes(runId: String, label: String, jpegBytes: ByteArray): File? {
        if (jpegBytes.isEmpty() || jpegBytes.size > MAX_SCREENSHOT_BYTES) return null
        val safeId = sanitizeRunId(runId)
        val dir = File(runsDir, safeId).apply { mkdirs() }
        val safeLabel = sanitizeLabel(label)
        val fileName = if (safeLabel.endsWith(".jpg", ignoreCase = true)) safeLabel else "$safeLabel.jpg"
        val outFile = File(dir, fileName)
        return runCatching {
            writeBytesAtomically(outFile, jpegBytes)
            appendScreenshotToReportIfPresent(safeId, fileName)
            pruneOldRuns(safeMaxRuns)
            outFile
        }.onFailure {
            Timber.w(it, "Failed to write masked diagnostic screenshot: %s", fileName)
        }.getOrNull()
    }

    private fun appendScreenshotToReportIfPresent(safeRunId: String, fileName: String) {
        val existing = loadReport(safeRunId) ?: return
        if (fileName in existing.screenshots) return
        val updated = existing.copy(screenshots = existing.screenshots + fileName)
        writeAtomically(File(File(runsDir, safeRunId), REPORT_FILE_NAME), STORE_JSON.encodeToString(updated))
    }

    /**
     * Scans screenshot metadata from:
     * 1. `<runsDir>/<run_id>/` images (`jpg/jpeg/png`, [SnapshotSource.RUN_DIAGNOSTICS], already masked)
     * 2. `<logDir>/on_error/` images (`png/jpg/jpeg`, [SnapshotSource.ON_ERROR], must mask before display/share)
     * 3. `<debugDir>/inspect/` & `<piRoot>/debug/inspect/` ([SnapshotSource.INSPECT], must mask before display/share)
     */
    fun scanAvailableSnapshots(
        logDir: File,
        piRoot: File? = null,
        limit: Int = DEFAULT_SNAPSHOT_LIMIT,
    ): List<SnapshotItem> {
        val seen = HashSet<String>()
        val items = ArrayList<SnapshotItem>()

        fun addFile(file: File, source: SnapshotSource, runId: String?, alreadyMasked: Boolean) {
            if (!file.isFile) return
            if (file.extension.lowercase(Locale.ROOT) !in IMAGE_EXTENSIONS) return
            val key = runCatching { file.canonicalPath }.getOrElse { file.absolutePath }
            if (!seen.add(key)) return
            items += SnapshotItem(
                file = file,
                name = file.name,
                source = source,
                runId = runId,
                modifiedAtMs = file.lastModified(),
                sizeBytes = file.length(),
                alreadyMasked = alreadyMasked,
            )
        }

        if (runsDir.isDirectory) {
            runsDir.listFiles()?.forEach { child ->
                if (child.isDirectory && isSafeRunId(child.name)) {
                    child.listFiles()?.forEach { file ->
                        addFile(file, SnapshotSource.RUN_DIAGNOSTICS, runId = child.name, alreadyMasked = true)
                    }
                }
            }
        }

        val onErrorDir = File(logDir, ON_ERROR_DIR_NAME)
        if (onErrorDir.isDirectory) {
            onErrorDir.listFiles()?.forEach { file ->
                addFile(file, SnapshotSource.ON_ERROR, runId = null, alreadyMasked = false)
            }
        }

        val debugInspectDirs = buildList {
            runsDir.parentFile?.let { add(File(it, INSPECT_DIR_NAME)) }
            piRoot?.let { add(File(File(it, DEBUG_DIR_NAME), INSPECT_DIR_NAME)) }
        }
        debugInspectDirs.forEach { dir ->
            if (dir.isDirectory) {
                dir.walkTopDown().maxDepth(2).filter { it.isFile }.forEach { file ->
                    addFile(file, SnapshotSource.INSPECT, runId = null, alreadyMasked = false)
                }
            }
        }

        return items
            .sortedByDescending { it.modifiedAtMs }
            .take(limit.coerceAtLeast(1))
    }

    /**
     * 仅选择严格归属 [runId] 且修改时间不早于 [minTimestampMs]（以及二级同意生效时间 [consentGrantedAtMs]）的
     * `debug/runs/<runId>/` 故障快照；缺 `runId`、缺有效起点或无匹配同轮快照时返回 null，
     * 严禁跨轮次捞取全局最近一张或读取无 `runId` 的 `on_error/` 旧图（NET-04）。
     */
    internal fun selectMatchedFaultSnapshot(
        logDir: File,
        piRoot: File? = null,
        runId: String?,
        minTimestampMs: Long,
        consentGrantedAtMs: Long = 0L,
    ): SnapshotItem? {
        val targetRunId = runId?.trim()?.takeIf { it.isNotEmpty() && isSafeRunId(it) } ?: return null
        if (minTimestampMs <= 0L) return null
        val lowerBound = max(minTimestampMs, consentGrantedAtMs)
        return scanAvailableSnapshots(logDir, piRoot, limit = 40)
            .firstOrNull { item ->
                item.source == SnapshotSource.RUN_DIAGNOSTICS &&
                    item.runId == targetRunId &&
                    item.modifiedAtMs >= lowerBound
            }
    }

    /**
     * 加载严格匹配当前 [runId] 且生成于有效运行起点与同意时间之后的最新故障快照，
     * 经 [UidMasker.maskBottomRightUid] 涂黑并压缩为 `<= maxBytes`（`250 KiB`）JPEG；
     * 无匹配同轮快照时返回 null（降级纯文本），严禁退回全局最近一张旧图（NET-04）。
     */
    fun prepareLatestMaskedAttachment(
        logDir: File,
        piRoot: File? = null,
        runId: String? = null,
        minTimestampMs: Long = 0L,
        consentGrantedAtMs: Long = 0L,
        maxBytes: Int = MAX_SCREENSHOT_BYTES,
    ): ByteArray? {
        val preferred = selectMatchedFaultSnapshot(
            logDir = logDir,
            piRoot = piRoot,
            runId = runId,
            minTimestampMs = minTimestampMs,
            consentGrantedAtMs = consentGrantedAtMs,
        ) ?: return null

        val masked = decodeMaskedBitmap(preferred.file, maxSidePx = MAX_DECODE_SIDE_PX) ?: return null
        return try {
            maskAndCompressToJpegBytes(masked, maxBytes)
        } finally {
            masked.recycle()
        }
    }

    companion object {
        const val MAX_RETAINED_RUNS = 30
        const val MAX_SCREENSHOT_BYTES = 250 * 1024
        const val MASKED_ATTACHMENT_FILENAME = "masked_error_snapshot.jpg"
        const val REPORT_FILE_NAME = "report.json"
        const val ON_ERROR_DIR_NAME = "on_error"
        const val INSPECT_DIR_NAME = "inspect"
        private const val DEBUG_DIR_NAME = "debug"
        private const val MAX_RUN_ID_LENGTH = 96
        private const val MAX_DECODE_SIDE_PX = 1600
        private const val MIN_DOWNSCALE_SIDE_PX = 320
        private const val DOWNSCALE_FACTOR = 0.75
        private const val MAX_DOWNSCALE_ROUNDS = 5
        private const val DEFAULT_SNAPSHOT_LIMIT = 60
        private const val MAX_STORED_LOG_LINES = 80
        private const val MAX_STORED_STDERR_LINES = 60
        private const val OPAQUE_BLACK_ARGB = 0xFF000000.toInt()

        val JPEG_QUALITY_STEPS = intArrayOf(82, 68, 52)
        private val EMERGENCY_QUALITY_STEPS = intArrayOf(40, 30)
        private val IMAGE_EXTENSIONS = setOf("jpg", "jpeg", "png")
        private val SAFE_LABEL_RE = Regex("""[^A-Za-z0-9._-]""")

        internal val STORE_JSON = Json {
            ignoreUnknownKeys = true
            isLenient = true
            prettyPrint = true
            encodeDefaults = true
        }

        /** Safely builds the default app store under `<filesDir>/debug/runs/`, or null if [AppPaths] is uninitialized. */
        fun defaultOrNull(): RunDiagnosticsStore? = runCatching {
            RunDiagnosticsStore(File(AppPaths.DEBUG_DIR, LogExportCollector.RUN_DIAGNOSTICS_DIR_NAME))
        }.getOrNull()

        fun isSafeRunId(id: String): Boolean {
            if (id.isBlank() || id.length > MAX_RUN_ID_LENGTH) return false
            if (id == "." || id == ".." || id.contains("..")) return false
            if ('/' in id || '\\' in id || ':' in id || '\u0000' in id) return false
            return true
        }

        fun requireSafeRunId(id: String): String {
            require(isSafeRunId(id)) { "Unsafe runId: '$id'" }
            return id
        }

        fun sanitizeRunId(raw: String): String {
            val cleaned = raw.trim().replace(SAFE_LABEL_RE, "_").replace("..", "_").take(MAX_RUN_ID_LENGTH)
            return if (isSafeRunId(cleaned)) cleaned else "run_${System.currentTimeMillis()}"
        }

        private fun sanitizeLabel(raw: String): String {
            val cleaned = raw.trim().replace(SAFE_LABEL_RE, "_").replace("..", "_").take(64)
            return cleaned.ifBlank { "snapshot_${System.currentTimeMillis()}" }
        }

        private fun isSafeFileName(name: String): Boolean =
            name.isNotBlank() &&
                name.length <= 128 &&
                !name.contains("..") &&
                '/' !in name &&
                '\\' !in name &&
                '\u0000' !in name

        /**
         * Pure-JVM ARGB pixel masker matching [UidMasker.uidRectPx] (`1010..1280, 675..720` scaled).
         * Sets every pixel inside the bottom-right UID rectangle to opaque black (`0xFF000000`).
         */
        fun maskPixelsBottomRightUid(pixels: IntArray, width: Int, height: Int): IntArray {
            if (width <= 0 || height <= 0 || pixels.size < width * height) return pixels.copyOf()
            val out = pixels.copyOf()
            val rect = UidMasker.uidRectPx(width, height)
            val rx = rect[0].coerceIn(0, width)
            val ry = rect[1].coerceIn(0, height)
            val rw = rect[2].coerceIn(0, width - rx)
            val rh = rect[3].coerceIn(0, height - ry)
            for (y in ry until (ry + rh)) {
                val rowStart = y * width
                for (x in rx until (rx + rw)) {
                    out[rowStart + x] = OPAQUE_BLACK_ARGB
                }
            }
            return out
        }

        /**
         * Iterative quality (`82 -> 68 -> 52`) + optional `0.75x` downscale selector enforcing `<= maxBytes`.
         * Extracted for pure-JVM unit testing without requiring Robolectric.
         */
        internal fun selectCompressedPayload(
            width: Int,
            height: Int,
            maxBytes: Int = MAX_SCREENSHOT_BYTES,
            encode: (targetW: Int, targetH: Int, quality: Int) -> ByteArray?,
        ): ByteArray? {
            if (width <= 0 || height <= 0 || maxBytes <= 0) return null
            var curW = width
            var curH = height
            for (round in 0..MAX_DOWNSCALE_ROUNDS) {
                for (q in JPEG_QUALITY_STEPS) {
                    val bytes = encode(curW, curH, q) ?: continue
                    if (bytes.isNotEmpty() && bytes.size <= maxBytes) return bytes
                }
                val minSide = minOf(curW, curH)
                if (minSide <= MIN_DOWNSCALE_SIDE_PX) break
                val nextW = max(1, (curW * DOWNSCALE_FACTOR).roundToInt())
                val nextH = max(1, (curH * DOWNSCALE_FACTOR).roundToInt())
                if (nextW == curW && nextH == curH) break
                curW = nextW
                curH = nextH
            }
            for (q in EMERGENCY_QUALITY_STEPS) {
                val bytes = encode(curW, curH, q) ?: continue
                if (bytes.isNotEmpty() && bytes.size <= maxBytes) return bytes
            }
            return null
        }

        /**
         * Masks bottom-right UID using [UidMasker.maskBottomRightUid] and encodes JPEG strictly `<= maxBytes`.
         * Never mutates or recycles the caller's original [bitmap] if a copy is made.
         */
        fun maskAndCompressToJpegBytes(
            bitmap: Bitmap,
            maxBytes: Int = MAX_SCREENSHOT_BYTES,
        ): ByteArray? {
            if (bitmap.width <= 0 || bitmap.height <= 0) return null
            val workingCopy = bitmap.copy(Bitmap.Config.ARGB_8888, true) ?: return null
            val masked = UidMasker.maskBottomRightUid(workingCopy)
            var cachedScaleW = masked.width
            var cachedScaleH = masked.height
            var cachedScaled: Bitmap? = null
            try {
                return selectCompressedPayload(masked.width, masked.height, maxBytes) { targetW, targetH, quality ->
                    val target = if (targetW == masked.width && targetH == masked.height) {
                        masked
                    } else {
                        if (cachedScaled == null || cachedScaleW != targetW || cachedScaleH != targetH) {
                            cachedScaled?.recycle()
                            val scaled = Bitmap.createScaledBitmap(masked, targetW, targetH, true)
                            cachedScaled = UidMasker.maskBottomRightUid(scaled)
                            if (cachedScaled !== scaled) scaled.recycle()
                            cachedScaleW = targetW
                            cachedScaleH = targetH
                        }
                        cachedScaled
                    }
                    val baos = ByteArrayOutputStream(minOf(maxBytes, 64 * 1024))
                    val ok = target.compress(Bitmap.CompressFormat.JPEG, quality, baos)
                    if (ok) baos.toByteArray() else null
                }
            } finally {
                cachedScaled?.recycle()
                if (masked !== workingCopy) masked.recycle()
                workingCopy.recycle()
            }
        }

        /**
         * OOM-safe file decoder that caps longest side at [maxSidePx] and ALWAYS masks bottom-right UID
         * via [UidMasker.maskBottomRightUid] before returning.
         */
        fun decodeMaskedBitmap(file: File, maxSidePx: Int = MAX_DECODE_SIDE_PX): Bitmap? {
            if (!file.isFile) return null
            val safeMax = maxSidePx.coerceIn(128, 2560)
            return runCatching {
                val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
                BitmapFactory.decodeFile(file.absolutePath, bounds)
                val rawW = bounds.outWidth
                val rawH = bounds.outHeight
                if (rawW <= 0 || rawH <= 0) return@runCatching null
                var sample = 1
                while (max(rawW / sample, rawH / sample) > safeMax) {
                    sample *= 2
                }
                val opts = BitmapFactory.Options().apply {
                    inSampleSize = sample
                    inMutable = true
                    inPreferredConfig = Bitmap.Config.ARGB_8888
                }
                val decoded = BitmapFactory.decodeFile(file.absolutePath, opts) ?: return@runCatching null
                val masked = UidMasker.maskBottomRightUid(decoded)
                if (masked !== decoded) decoded.recycle()
                masked
            }.onFailure {
                Timber.w(it, "Failed to decode masked snapshot: %s", file.name)
            }.getOrNull()
        }

        /** Classifies error code / reason into a contextual remediation category for the UI inspector. */
        fun classifyErrorHint(
            errorCode: String?,
            errorMessage: String?,
            failureNode: String? = null,
        ): ErrorHintKind {
            val haystack = listOfNotNull(errorCode, errorMessage, failureNode)
                .joinToString(" ")
                .lowercase(Locale.ROOT)
            if (haystack.isBlank()) return ErrorHintKind.UNKNOWN
            return when {
                "display_target_mismatch" in haystack || "target_on_main_display" in haystack ||
                    "left_display" in haystack || "display_drift" in haystack ->
                    ErrorHintKind.DISPLAY_TARGET_DRIFTED
                "virtual_display" in haystack || "display_disconnected" in haystack ||
                    "vd_lost" in haystack || "surface" in haystack ||
                    "display_create_failed" in haystack ||
                    "display_generation_stale" in haystack ->
                    ErrorHintKind.VIRTUAL_DISPLAY_DISCONNECTED
                "splash" in haystack || "white_screen" in haystack || "boot_timeout" in haystack ||
                    "startgame" in haystack || "launch_timeout" in haystack ||
                    "world_hud_timeout" in haystack || "frame_white_persistent" in haystack ||
                    "capture_stale" in haystack ->
                    ErrorHintKind.WHITE_SPLASH_TIMEOUT
                "stamina" in haystack || "energy" in haystack || "tired" in haystack ->
                    ErrorHintKind.LOW_STAMINA
                "pinch" in haystack || "zoom" in haystack || "accessibility" in haystack ||
                    "a11y" in haystack ->
                    ErrorHintKind.ACCESSIBILITY_PINCH
                "inject_events" in haystack || "adb_input" in haystack || "security_settings" in haystack ->
                    ErrorHintKind.ADB_INPUT_RESTRICTED
                "agent_exit" in haystack || "sigsegv" in haystack || "sigabrt" in haystack ||
                    "sigkill" in haystack || "agent crashed" in haystack ->
                    ErrorHintKind.AGENT_CRASH
                "template" in haystack || "recognition" in haystack || "not_found" in haystack ||
                    "ocr_not_found" in haystack || "ocr_ambiguous" in haystack ||
                    "match_timeout" in haystack || "timeout" in haystack ->
                    ErrorHintKind.TEMPLATE_NOT_FOUND
                else -> ErrorHintKind.UNKNOWN
            }
        }

        /** Formats a pre-redacted plain-text diagnostic summary suitable for clipboard sharing. */
        fun formatRedactedTextSummary(
            report: RunDiagnosticReport,
            dynamicSecrets: Collection<String> = emptyList(),
        ): String {
            val scrubbed = report.scrubbed(report.runId, report.screenshots, dynamicSecrets)
            val sb = StringBuilder()
            sb.append("PetitMeow Run Diagnostics (Redacted)\n")
            sb.append("run_id: ").append(scrubbed.runId).append('\n')
            scrubbed.snapshotRevision?.let { sb.append("snapshot_revision: ").append(it).append('\n') }
            sb.append("outcome: ").append(scrubbed.outcome).append('\n')
            scrubbed.primaryErrorCode?.let { primaryCode ->
                val causeId = scrubbed.primaryCauseEventId?.takeIf(String::isNotBlank)
                val primaryTask = scrubbed.tasks.firstOrNull {
                    it.status == RunTaskDiagnostic.STATUS_FAILED &&
                        it.errorCode == primaryCode &&
                        (causeId == null || it.causeEventId == null || it.causeEventId == causeId)
                } ?: scrubbed.tasks.firstOrNull {
                    it.status == RunTaskDiagnostic.STATUS_FAILED && it.errorCode == primaryCode
                } ?: scrubbed.tasks.firstOrNull { it.errorCode == primaryCode }
                val primaryRepeat = primaryTask?.repeatCount?.takeIf { it > 1 }
                sb.append("primary_error_code: ")
                    .append(primaryCode)
                    .append(DiagnosticExportFormatter.formatRepeatSuffix(primaryRepeat))
                    .append('\n')
            }
            scrubbed.primaryCauseEventId?.let { sb.append("primary_cause_event_id: ").append(it).append('\n') }
            if (scrubbed.diagnosticsIncomplete == true) {
                sb.append("diagnostics_incomplete: true\n")
            }
            scrubbed.postTimeoutInputs?.let { count ->
                sb.append("post_timeout_inputs: ").append(count).append('\n')
            }
            sb.append("duration_ms: ").append(scrubbed.durationMs).append('\n')
            if (scrubbed.backend.isNotBlank()) sb.append("backend: ").append(scrubbed.backend).append('\n')
            scrubbed.inferenceEp?.takeIf(String::isNotBlank)?.let {
                sb.append("inference_ep: ").append(it).append('\n')
            }
            if (scrubbed.displayMode.isNotBlank()) sb.append("display_mode: ").append(scrubbed.displayMode).append('\n')
            if (scrubbed.resolution.isNotBlank()) sb.append("resolution: ").append(scrubbed.resolution).append('\n')
            sb.append("safe_insets: ").append(scrubbed.safeInsets).append('\n')
            sb.append(
                String.format(
                    Locale.ROOT,
                    "fps: avg=%.1f p50=%.1f p95=%.1f\n",
                    scrubbed.fpsAvg,
                    scrubbed.fpsP50,
                    scrubbed.fpsP95,
                ),
            )
            if (scrubbed.tasks.isNotEmpty()) {
                sb.append("\n[Tasks]\n")
                scrubbed.tasks.forEach { t ->
                    sb.append("- ").append(t.taskId)
                    if (t.group.isNotBlank()) sb.append(" [").append(t.group).append(']')
                    sb.append(": status=").append(t.status)
                    sb.append(" duration_ms=").append(t.durationMs)
                    sb.append(" steps=").append(t.stepCount)
                    val repeatSuffix = DiagnosticExportFormatter.formatRepeatSuffix(t.repeatCount)
                    if (t.errorCode != null) {
                        sb.append(" error_code=").append(t.errorCode).append(repeatSuffix)
                    } else if (repeatSuffix.isNotEmpty()) {
                        sb.append(" repeat=").append(repeatSuffix.trim())
                    }
                    t.failureNode?.let { sb.append(" node=").append(it) }
                    t.failureStage?.let { sb.append('/').append(it) }
                    sb.append('\n')
                    t.errorMessage?.takeIf(String::isNotBlank)?.let {
                        sb.append("  reason: ").append(it).append('\n')
                    }
                    if (t.routeTimingCounters.isNotEmpty()) {
                        sb.append("  route timing (inclusive): ")
                            .append(t.routeTimingCounters.entries.joinToString(", ") { (k, v) -> "$k=${formatCompactNum(v)}" })
                            .append('\n')
                    }
                    if (t.counters.isNotEmpty()) {
                        sb.append("  counters: ")
                            .append(t.counters.entries.joinToString(", ") { (k, v) -> "$k=${formatCompactNum(v)}" })
                            .append('\n')
                    }
                    if (t.matchScores.isNotEmpty()) {
                        sb.append("  match_scores: ")
                            .append(t.matchScores.entries.joinToString(", ") { (k, v) -> "$k=${String.format(Locale.ROOT, "%.3f", v)}" })
                            .append('\n')
                    }
                    OpTimingTelemetrySupport.appendTaskTimingTables(sb, t)
                }
            }
            if (scrubbed.modelEpNotes.isNotEmpty()) {
                sb.append("\n[Model Execution Provider]\n")
                scrubbed.modelEpNotes.forEach { sb.append("- ").append(it).append('\n') }
            }
            if (scrubbed.recentLogs.isNotEmpty()) {
                sb.append("\n[Recent Logs]\n")
                scrubbed.recentLogs.takeLast(25).forEach { sb.append(it).append('\n') }
            }
            if (scrubbed.stderrTail.isNotEmpty()) {
                sb.append("\n[Stderr Tail]\n")
                scrubbed.stderrTail.takeLast(20).forEach { sb.append(it).append('\n') }
            }
            return TelemetryScrubber.scrubText(sb.toString().trimEnd(), dynamicSecrets)
        }

        private fun formatCompactNum(v: Double): String =
            if (v == v.toLong().toDouble()) v.toLong().toString() else String.format(Locale.ROOT, "%.2f", v)

        private fun RunDiagnosticReport.scrubbed(
            safeId: String,
            mergedShots: List<String>,
            dynamicSecrets: Collection<String>,
        ): RunDiagnosticReport = copy(
            runId = safeId,
            backend = TelemetryScrubber.scrubText(backend, dynamicSecrets),
            displayMode = TelemetryScrubber.scrubText(displayMode, dynamicSecrets),
            resolution = TelemetryScrubber.scrubText(resolution, dynamicSecrets),
            safeInsets = TelemetryScrubber.scrubText(safeInsets, dynamicSecrets),
            tasks = tasks.map { t ->
                OpTimingTelemetrySupport.scrubTaskTimingFields(
                    task = t.copy(
                        taskId = TelemetryScrubber.scrubText(t.taskId, dynamicSecrets),
                        label = TelemetryScrubber.scrubText(t.label, dynamicSecrets),
                        group = TelemetryScrubber.scrubText(t.group, dynamicSecrets),
                        errorCode = t.errorCode?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
                        errorMessage = t.errorMessage?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
                        failureNode = t.failureNode?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
                        failureStage = t.failureStage?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
                    ),
                    dynamicSecrets = dynamicSecrets,
                )
            },
            recentLogs = recentLogs
                .takeLast(MAX_STORED_LOG_LINES)
                .map { TelemetryScrubber.scrubText(it, dynamicSecrets) },
            stderrTail = stderrTail
                .takeLast(MAX_STORED_STDERR_LINES)
                .map { TelemetryScrubber.scrubText(it, dynamicSecrets) },
            inferenceEp = inferenceEp?.let { TelemetryScrubber.scrubText(it, dynamicSecrets) },
            modelEpNotes = modelEpNotes.map { TelemetryScrubber.scrubText(it, dynamicSecrets) },
            screenshots = mergedShots,
        )

        private fun writeAtomically(target: File, content: String) {
            AtomicFileStore.writeTextAtomicOrThrow(target = target, content = content, maintainBackup = false)
        }

        private fun writeBytesAtomically(target: File, bytes: ByteArray) {
            AtomicFileStore.writeBytesAtomicOrThrow(target = target, bytes = bytes, maintainBackup = false)
        }
    }
}
