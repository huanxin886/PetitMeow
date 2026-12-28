package com.aliothmoon.maafw.log

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import androidx.core.content.FileProvider
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.bridge.DisplayInputDiagRing
import com.aliothmoon.maafw.domain.SECRET_MASK
import com.aliothmoon.maafw.media.ScreenshotPipeline
import com.aliothmoon.maafw.privileged.BootDiagnosticEvent
import com.aliothmoon.maafw.privileged.ServiceBootLogger
import com.aliothmoon.maafw.telemetry.AgentDiagTailBuffer
import com.aliothmoon.maafw.telemetry.AgentDiagTailBus
import com.aliothmoon.maafw.util.displayName
import io.github.huanxin886.petitmeow.core.logging.AuthSnapshotSummary
import io.github.huanxin886.petitmeow.core.logging.AuthoritativeRunSnapshot
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportManifest
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.EventOutcome
import io.github.huanxin886.petitmeow.core.logging.ExportManifestDropCounts
import io.github.huanxin886.petitmeow.core.logging.ExportManifestFileEntry
import io.github.huanxin886.petitmeow.core.logging.ExportManifestMissingEntry
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_SCHEMA_VERSION
import io.github.huanxin886.petitmeow.core.logging.OBSERVABILITY_UNKNOWN
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.ObservabilityRedactor
import io.github.huanxin886.petitmeow.core.logging.PrimaryFailureCause
import io.github.huanxin886.petitmeow.core.logging.RedactionProfile
import io.github.huanxin886.petitmeow.core.logging.SessionLifecyclePhase
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.SingleWriterLogStore
import io.github.huanxin886.petitmeow.core.logging.StructuredEventFilter
import io.github.huanxin886.petitmeow.core.logging.StructuredLogEvent
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.withContext
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.put
import timber.log.Timber
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.FilterOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.text.SimpleDateFormat
import java.time.Instant
import java.util.Date
import java.util.Locale
import java.util.zip.ZipEntry
import java.util.zip.ZipOutputStream

/**
 * 统一诊断导出服务（单一导出入口）：
 * - 保留既有 `exportZip()` 与构造签名兼容；
 * - 新增 [exportDiagnosticBundle] 支持「本次、最近失败、指定会话、授权/启动诊断」，即使从未启动任务（`executionId == null`）
 *   也能导出完整 `summary.txt`、`events.jsonl`、`progress.json`、`display.json`、`config.redacted.json`、`manifest.json`；
 * - 严守隐私白名单：截图脱敏失败则拒绝导出并在 manifest 记 `SCREENSHOT_REDACTION_FAILED`，绝不导出凭据/令牌/原始 OCR/原始 UID/设备地址。
 */
class LogExportService(
    private val context: Context,
    /** 要收的几棵目录；zip 里的路径相对 [baseDir] */
    private val baseDir: () -> File,
    private val roots: () -> List<File>,
    /** agent 自己写在 PI 根下的日志 */
    private val piLogs: () -> LogExportCollector.PiLogs? = { null },
    /** 调试模式下额外附一份 `getprop`：ROM 差异是排障时最先要问的 */
    private val debugMode: () -> Boolean,
    /** 设备快照文本；采集在 [DeviceInfoCollector] */
    private val deviceInfo: () -> String,
    /** 当前保存着的 PI password 明文，打包时在文本日志里换成掩码，见 [SecretRedaction] */
    private val secrets: suspend () -> Collection<String> = { emptyList() },
    /** 压缩后的包体积预算 */
    private val maxZipBytes: Long = MAX_ZIP_BYTES,
    /** 可选单写者 SQLite 结构化日志存储；未注入时仅使用内存与文件源 */
    private val structuredLogStore: () -> SingleWriterLogStore? = { null },
    /** 可选权威进度快照提供器；导出 `progress.json` 直接使用同一 revision 快照 */
    private val authoritativeSnapshotProvider: () -> AuthoritativeRunSnapshot? = { null },
    /** 主应用授权与启动事件提供器（默认直连 [ServiceBootLogger]），无任务时同样可用 */
    private val bootEventsProvider: () -> List<StructuredLogEvent> = {
        runCatching { ServiceBootLogger.snapshotEvents().map(::bootDiagnosticEventToStructured) }
            .getOrDefault(emptyList())
    },
    /** 主应用授权日志存储健康状态 */
    private val bootHealthProvider: () -> DiagnosticsHealth? = {
        runCatching {
            val st = ServiceBootLogger.diagnosticStatus()
            DiagnosticsHealth(
                degraded = st.storageDegraded,
                incompleteNoticeKey = if (st.storageDegraded) "obs_warn_diagnostics_incomplete" else null,
                droppedNonCriticalCount = st.droppedCount.toLong(),
                degradeReason = st.degradedReason,
            )
        }.getOrNull()
    },
    /** 主应用授权/启动落盘文件（外部优先，降级含内部 filesDir/debug） */
    private val bootFilesProvider: () -> List<File> = {
        runCatching { ServiceBootLogger.diagnosticFiles() }.getOrDefault(emptyList())
    },
    /** 可选显示与帧健康 JSON 提供器（来自 D-01 `getDisplayDiagnosticsJson`）；缺失时自动输出全 null + unknownReason 兜底结构 */
    private val displayJsonProvider: suspend (executionId: String?) -> String? = { null },
    /** 可选原始配置键值表，导出前强制经过 [ObservabilityRedactor.filterConfigWhitelist] 白名单过滤 */
    private val rawConfigProvider: suspend () -> Map<String, String> = { emptyMap() },
    /** 可选配置哈希 */
    private val configHashProvider: () -> String? = { null },
    /** 截图强制脱敏器（委托统一 [ScreenshotPipeline]）：返回 null 表示脱敏失败，fail-closed 拒绝导出原图 */
    private val screenshotRedactor: (File) -> ByteArray? = { file ->
        ScreenshotPipeline.processForDiagnosticFailure(file)
    },
    private val nowProvider: () -> Long = System::currentTimeMillis,
    /** 可注入的 `getprop` 输出读取器，默认执行系统 `getprop` 并经 [UnifiedRedactor] 脱敏后写入。 */
    private val devicePropertiesProvider: () -> String? = ::collectSystemProperties,
    /** 可注入的 `petit_agent` 诊断尾日志提供器，默认直连进程级 [AgentDiagTailBus]，导出前统一脱敏并限流 `<= 64 KiB` / 200 行。 */
    private val agentDiagTailProvider: (executionId: String?) -> List<String> = AgentDiagTailBus::snapshotLines,
    /** 限体积时当前 `maafw.log` 只取末尾这么多，agent 的日志取一半：框架只在任务开始时轮转，长任务可能写出数百 MB */
    private val logTailBytes: Long = LOG_TAIL_BYTES,
    /** 打包前刷出待写应用日志 */
    private val flushAppLog: suspend () -> Unit = {},
    /** 外置目录不可写时的回退落点，默认内部 cacheDir（provider_paths.xml 已覆盖） */
    private val fallbackExportDir: () -> File = { File(context.cacheDir, LogExportCollector.EXPORT_DIR_NAME) },
    /** 应用日志队列累计丢弃条数提供器（默认 0，在 LogModule 接线至 AppLogWriter.droppedCount） */
    private val appLogDroppedProvider: () -> Long = { 0L },
    /** 虚拟屏触控与帧恢复运行期环形事件 JSONL 提供器（默认直连进程内 [DisplayInputDiagRing]，App 侧由 LogModule 走特权服务拉取） */
    private val displayInputDiagEventsProvider: suspend () -> String? = {
        DisplayInputDiagRing.exportJsonl().takeIf(String::isNotEmpty)
    },
) {

    /**
     * 返回 null = 打包失败；没有日志时也保留设备信息快照；外置不可写时回退到内部 cacheDir（保留旧导出行为兼容既有测试）
     *
     * [sizeLimited] = false 不过体积预算也不裁日志，只给存到本机用；7 天窗口照旧
     */
    suspend fun exportZip(sizeLimited: Boolean = true): File? = withContext(MaaDispatchers.IO) {
        val prepared = prepareOrNull(sizeLimited) ?: return@withContext null
        val zipName = suggestedFileName()
        val primaryDir = File(baseDir(), LogExportCollector.EXPORT_DIR_NAME)
        val fallbackDir = resolveFallbackDir()
        cleanupOldExports(primaryDir)
        fallbackDir?.let(::cleanupOldExports)
        writeZipToDir(primaryDir, zipName, prepared)
            ?: fallbackDir?.let { writeZipToDir(it, zipName, prepared) }
    }

    /**
     * 单一结构化诊断导出入口（对齐 RUN_OBSERVABILITY.md §5.4）。
     *
     * 支持：本次（[DiagnosticExportScope.CurrentRun]）、最近失败（[DiagnosticExportScope.LatestFailure]）、
     * 指定会话（[DiagnosticExportScope.Session]）、授权/启动诊断（[DiagnosticExportScope.AuthAndBoot]）。
     * 即使从未启动任务（`executionId == null`）也能产出完整可验证的 ZIP 包。
     */
    suspend fun exportDiagnosticBundle(
        scope: DiagnosticExportScope = DiagnosticExportScope.CurrentRun,
        includeEvidence: Boolean = true,
        includeFrameworkLogs: Boolean = true,
    ): File? = withContext(MaaDispatchers.IO) {
        try {
            flushAppLog()
            val nowMs = nowProvider()
            val dynamicSecrets = SecretRedaction.redactable(secrets())
            val resolved = resolveBundleContext(scope, nowMs)
            val rawConfig = runCatching { rawConfigProvider() }.getOrDefault(emptyMap())
            val redactedConfig = ObservabilityRedactor.filterConfigWhitelist(
                rawConfig = rawConfig,
                configHash = configHashProvider() ?: resolved.snapshot.tasks.firstOrNull()?.configHash,
                dynamicSecrets = dynamicSecrets,
            )

            val missingFiles = mutableListOf<ExportManifestMissingEntry>()
            val liveDisplayJson = runCatching { displayJsonProvider(resolved.snapshot.executionId) }.getOrNull()
                ?.takeIf { it.isNotBlank() }
            val displayJsonText = if (liveDisplayJson != null) {
                ObservabilityRedactor.redactText(liveDisplayJson, dynamicSecrets)
            } else {
                missingFiles += ExportManifestMissingEntry(
                    path = "display.json",
                    reason = "live_display_diagnostics_unavailable_fallback_written",
                )
                DiagnosticExportFormatter.encodeFallbackDisplayJson(
                    executionId = resolved.snapshot.executionId,
                    displaySummary = resolved.snapshot.displaySummary,
                )
            }

            val summaryText = DiagnosticExportFormatter.renderSummaryText(
                scope = scope,
                snapshot = resolved.snapshot,
                events = resolved.events,
                health = resolved.health,
                dynamicSecrets = dynamicSecrets,
            )
            val eventsJsonl = DiagnosticExportFormatter.encodeEventsJsonl(resolved.events, dynamicSecrets)
            val progressJson = DiagnosticExportFormatter.encodeProgressJson(resolved.snapshot)
            val configJson = DiagnosticExportFormatter.encodeConfigJson(redactedConfig)
            val displayInputDiagEventsJsonl = try {
                displayInputDiagEventsProvider()?.takeIf(String::isNotBlank)
            } catch (e: CancellationException) {
                throw e
            } catch (_: Throwable) {
                null
            }

            val zipName = "petit_diag_${scope.label}_${STAMP.format(Date(nowMs))}.zip"
            val candidateDirs = buildList {
                add(File(baseDir(), LogExportCollector.EXPORT_DIR_NAME))
                resolveFallbackDir()?.let(::add)
            }
            for (dir in candidateDirs) {
                val created = runCatching {
                    if (!dir.exists() && !dir.mkdirs()) {
                        error("export dir unavailable: ${dir.absolutePath}")
                    }
                    if (!dir.isDirectory) {
                        error("export dir is not a directory: ${dir.absolutePath}")
                    }
                    val zip = File(dir, zipName)
                    try {
                        writeUnifiedZip(
                            zip = zip,
                            scope = scope,
                            nowMs = nowMs,
                            snapshot = resolved.snapshot,
                            eventsCount = resolved.events.size,
                            health = resolved.health,
                            summaryText = summaryText,
                            eventsJsonl = eventsJsonl,
                            progressJson = progressJson,
                            displayJson = displayJsonText,
                            configJson = configJson,
                            displayInputDiagEventsJsonl = displayInputDiagEventsJsonl,
                            omittedConfigKeys = redactedConfig.omittedKeyCount,
                            dynamicSecrets = dynamicSecrets,
                            includeEvidence = includeEvidence,
                            includeFrameworkLogs = includeFrameworkLogs,
                            initialMissing = missingFiles.toList(),
                        )
                    } catch (e: Exception) {
                        runCatching { zip.delete() }
                        throw e
                    }
                    pruneOldDiagnosticBundles(dir, keepNewestFile = zip, maxKeep = MAX_DIAGNOSTIC_BUNDLES)
                    zip
                }.onFailure {
                    Timber.w(it, "export diagnostic bundle failed in %s: scope=%s", dir.absolutePath, scope.label)
                }.getOrNull()
                if (created != null) return@withContext created
            }
            null
        } catch (e: CancellationException) {
            throw e
        } catch (e: Exception) {
            Timber.w(e, "export diagnostic bundle failed: scope=%s", scope.label)
            null
        }
    }

    /**
     * 按当前运行与持久化状态自动选择默认导出范围：
     * 有活跃轮次 -> [DiagnosticExportScope.CurrentRun]；
     * 无活跃轮次但存在最近失败记录 -> [DiagnosticExportScope.LatestFailure]；
     * 仅存在历史成功记录 -> [DiagnosticExportScope.CurrentRun]；
     * 从未启动任务（`executionId == null`）-> [DiagnosticExportScope.AuthAndBoot]，确保授权失败同样可一键导出。
     */
    suspend fun resolveDefaultScope(): DiagnosticExportScope {
        val live = authoritativeSnapshotProvider()
        if (live != null && !live.executionId.isNullOrBlank()) {
            return when (live.sessionOutcome) {
                SessionOutcome.FAILED,
                SessionOutcome.COMPLETED_WITH_FAILURES,
                SessionOutcome.INTERRUPTED,
                -> DiagnosticExportScope.LatestFailure

                else -> DiagnosticExportScope.CurrentRun
            }
        }
        val store = structuredLogStore()
        if (store != null) {
            if (store.queryLatestSnapshot(onlyFailed = true) != null) {
                return DiagnosticExportScope.LatestFailure
            }
            if (store.queryLatestSnapshot() != null) {
                return DiagnosticExportScope.CurrentRun
            }
        }
        return DiagnosticExportScope.AuthAndBoot
    }

    /** 真实 UI 分享入口默认走统一诊断导出包（无任务自动切 [DiagnosticExportScope.AuthAndBoot]）；旧 [exportZip] 保留兼容。 */
    suspend fun shareIntent(): Intent? = shareDiagnosticIntent(resolveDefaultScope())

    suspend fun shareDiagnosticIntent(scope: DiagnosticExportScope): Intent? =
        exportDiagnosticBundle(scope)?.let(::createShareIntentSafe)

    /** 真实 UI SAF 导出入口默认走统一诊断导出包；成功返回显示名 */
    suspend fun exportTo(target: Uri): String? = exportDiagnosticTo(target, resolveDefaultScope())

    /** 写进用户经 SAF 选的位置；成功返回显示名。外置与内部缓存皆不可写时直写目标流，写失败时清理半截文件 */
    suspend fun exportTo(target: Uri, sizeLimited: Boolean): String? = withContext(MaaDispatchers.IO) {
        val zip = exportZip(sizeLimited)
        if (zip != null) {
            return@withContext exportFileToUri(zip, target)
        }
        val prepared = prepareOrNull(sizeLimited) ?: return@withContext null
        val fallbackName = suggestedFileName()
        runCatching {
            context.contentResolver.openOutputStream(target)?.use { out ->
                writeZipToStream(out, prepared.plan, prepared.secrets, prepared.limit)
            } ?: return@runCatching null
            context.contentResolver.displayName(target) ?: fallbackName
        }.onFailure { error ->
            Timber.w(error, "direct write to export target failed: %s", target)
            deletePartial(target)
        }.getOrNull()
    }

    suspend fun exportDiagnosticTo(target: Uri, scope: DiagnosticExportScope): String? =
        exportFileToUri(exportDiagnosticBundle(scope), target)

    /** 跳过体积预算保存全部 7 天日志到用户经 SAF 选的位置；写完立即删除内部临时 zip，两处落盘皆不可用时直写 SAF 流 */
    suspend fun exportFullLogsTo(target: Uri): String? = exportTo(target, sizeLimited = false)

    fun suggestedFileName(): String = "maafw_logs_${STAMP.format(Date(nowProvider()))}.zip"

    fun suggestedDiagnosticFileName(scope: DiagnosticExportScope): String =
        "petit_diag_${scope.label}_${STAMP.format(Date(nowProvider()))}.zip"

    private suspend fun exportFileToUri(zip: File?, target: Uri): String? = withContext(MaaDispatchers.IO) {
        val archive = zip ?: return@withContext null
        runCatching {
            context.contentResolver.openOutputStream(target)?.use { out ->
                archive.inputStream().use { it.copyTo(out) }
            } ?: return@runCatching null
            context.contentResolver.displayName(target) ?: archive.name
        }.onFailure {
            Timber.w(it, "write to export target failed: %s", target)
            deletePartial(target)
        }.also {
            // 已经写到用户选的位置，内部这份没用了；不限体积的包可能上百 MB，别留着占空间
            archive.delete()
        }.getOrNull()
    }

    /** 半截包打不开，留着会被当成导出成功 */
    private fun deletePartial(target: Uri) {
        runCatching { DocumentsContract.deleteDocument(context.contentResolver, target) }
            .onFailure { Timber.w(it, "delete partial export failed: %s", target) }
    }

    private fun createShareIntentSafe(zip: File): Intent? =
        runCatching { createShareIntent(zip) }
            .onFailure { Timber.w(it, "create share intent failed: %s", zip.absolutePath) }
            .getOrNull()

    private class PreparedExport(
        val plan: LogExportCollector.Plan,
        val secrets: List<String>,
        val limit: Long,
    )

    private suspend fun prepareOrNull(sizeLimited: Boolean): PreparedExport? = try {
        prepareExport(sizeLimited)
    } catch (e: CancellationException) {
        throw e
    } catch (e: Exception) {
        Timber.w(e, "prepare log export failed")
        null
    }

    private suspend fun prepareExport(sizeLimited: Boolean): PreparedExport {
        flushAppLog()
        val pi = piLogs()
        val files = LogExportCollector.collect(roots(), nowProvider(), pi)
        if (files.isEmpty()) {
            Timber.w("no log files to export, packing device info only")
        }
        return PreparedExport(
            plan = LogExportCollector.plan(files, pi?.root),
            secrets = SecretRedaction.redactable(secrets()),
            limit = if (sizeLimited) maxZipBytes else Long.MAX_VALUE,
        )
    }

    private fun resolveFallbackDir(): File? =
        runCatching { fallbackExportDir() }
            .onFailure { Timber.w(it, "resolve fallback export dir failed") }
            .getOrNull()

    private fun cleanupOldExports(dir: File) {
        // 只留最新一份旧式日志包：旧包对用户没用，留着纯占空间，同时保留诊断包独立清理策略
        runCatching {
            dir.listFiles { file ->
                file.isFile && file.name.startsWith("maafw_logs_") && file.name.endsWith(".zip")
            }?.forEach { it.delete() }
        }
    }

    private fun writeZipToDir(dir: File, zipName: String, prepared: PreparedExport): File? {
        return try {
            if (!dir.exists() && !dir.mkdirs()) {
                Timber.w("export dir unavailable: %s", dir.absolutePath)
                return null
            }
            if (!dir.isDirectory) {
                Timber.w("export dir is not a directory: %s", dir.absolutePath)
                return null
            }
            val zip = File(dir, zipName)
            try {
                FileOutputStream(zip).use { out ->
                    writeZipToStream(out, prepared.plan, prepared.secrets, prepared.limit)
                }
                zip
            } catch (e: Exception) {
                runCatching { zip.delete() }
                throw e
            }
        } catch (e: Exception) {
            Timber.w(e, "export logs failed in %s", dir.absolutePath)
            null
        }
    }

    private data class ResolvedBundleContext(
        val snapshot: AuthoritativeRunSnapshot,
        val events: List<StructuredLogEvent>,
        val health: DiagnosticsHealth,
    )

    private suspend fun resolveBundleContext(
        scope: DiagnosticExportScope,
        nowMs: Long,
    ): ResolvedBundleContext {
        val store = structuredLogStore()
        val liveSnapshot = authoritativeSnapshotProvider()
        val bootEvents = bootEventsProvider()
        val storeHealth = store?.currentHealth()
        val bootHealth = bootHealthProvider()
        val combinedHealth = mergeHealth(liveSnapshot?.diagnosticsHealth, storeHealth, bootHealth)

        val targetSnapshot: AuthoritativeRunSnapshot = when (scope) {
            DiagnosticExportScope.CurrentRun -> {
                val liveRun = liveSnapshot?.takeIf { !it.executionId.isNullOrBlank() }
                liveRun
                    ?: store?.queryLatestSnapshot()
                    ?: liveSnapshot
                    ?: buildAuthOnlySnapshot(bootEvents, combinedHealth, nowMs)
            }

            DiagnosticExportScope.LatestFailure -> {
                val liveFailedRun = liveSnapshot?.takeIf {
                    !it.executionId.isNullOrBlank() &&
                        (it.primaryFailure != null || it.sessionOutcome in FAILED_OUTCOMES)
                }
                val liveAuthFailed = liveSnapshot?.takeIf {
                    it.primaryFailure != null || it.sessionOutcome in FAILED_OUTCOMES
                }
                liveFailedRun
                    ?: store?.queryLatestSnapshot(onlyFailed = true)
                    ?: liveAuthFailed
                    ?: buildAuthOnlySnapshot(bootEvents, combinedHealth, nowMs)
            }

            is DiagnosticExportScope.Session -> {
                val id = scope.sessionOrExecutionId
                val liveMatch = liveSnapshot?.takeIf { it.executionId == id || it.appSessionId == id }
                liveMatch
                    ?: store?.queryLatestSnapshot(executionId = id)
                    ?: AuthoritativeRunSnapshot(
                        appSessionId = liveSnapshot?.appSessionId
                            ?: store?.appSessionId
                            ?: OBSERVABILITY_UNKNOWN,
                        executionId = id,
                        sessionPhase = SessionLifecyclePhase.ENDED,
                        sessionOutcome = SessionOutcome.PENDING,
                        diagnosticsHealth = combinedHealth,
                        updatedAtEpochMs = nowMs,
                    )
            }

            DiagnosticExportScope.AuthAndBoot -> {
                buildAuthOnlySnapshot(bootEvents, combinedHealth, nowMs, base = liveSnapshot)
            }
        }

        val storeEvents = when (scope) {
            DiagnosticExportScope.AuthAndBoot -> {
                val appId = targetSnapshot.appSessionId.takeIf { it != OBSERVABILITY_UNKNOWN }
                store?.queryStructured(
                    StructuredEventFilter(appSessionId = appId, limit = 2_000),
                    includeLegacyFallback = false,
                ).orEmpty().filter { it.executionId == null || it.stage in AUTH_BOOT_STAGES }
            }

            is DiagnosticExportScope.Session -> {
                val id = scope.sessionOrExecutionId
                val byExec = store?.queryStructured(
                    StructuredEventFilter(executionId = id, limit = 5_000),
                    includeLegacyFallback = true,
                ).orEmpty()
                if (byExec.isNotEmpty()) {
                    byExec
                } else {
                    store?.queryStructured(
                        StructuredEventFilter(appSessionId = id, limit = 5_000),
                        includeLegacyFallback = true,
                    ).orEmpty()
                }
            }

            DiagnosticExportScope.CurrentRun, DiagnosticExportScope.LatestFailure -> {
                val execId = targetSnapshot.executionId
                if (!execId.isNullOrBlank()) {
                    store?.queryStructured(
                        StructuredEventFilter(executionId = execId, limit = 5_000),
                        includeLegacyFallback = true,
                    ).orEmpty()
                } else {
                    // Astra 03-07：无 executionId 时严禁回退无过滤全表查询以免混入历史旧会话，
                    // 仅在存在有效 appSessionId 时导出本进程启动/授权作用域内事件。
                    val appId = targetSnapshot.appSessionId.takeIf { it.isNotBlank() && it != OBSERVABILITY_UNKNOWN }
                    if (appId != null) {
                        store?.queryStructured(
                            StructuredEventFilter(appSessionId = appId, limit = 2_000),
                            includeLegacyFallback = false,
                        ).orEmpty().filter { it.executionId == null || it.stage in AUTH_BOOT_STAGES }
                    } else {
                        emptyList()
                    }
                }
            }
        }

        // 合并主应用授权/启动事件与 SQLite 事件，按 eventId 去重并按单调序排列
        val mergedById = LinkedHashMap<String, StructuredLogEvent>()
        val relevantBoot = if (scope == DiagnosticExportScope.AuthAndBoot || targetSnapshot.executionId == null) {
            bootEvents
        } else {
            bootEvents.filter { it.executionId == null || it.executionId == targetSnapshot.executionId }
        }
        for (e in relevantBoot) mergedById[e.eventId] = e
        for (e in storeEvents) mergedById.putIfAbsent(e.eventId, e)
        val mergedEvents = mergedById.values.sortedWith(
            compareBy<StructuredLogEvent> { it.wallTimeEpochMs ?: Long.MAX_VALUE }
                .thenBy { it.seq ?: Long.MAX_VALUE }
                .thenBy { it.sourceSeq ?: Long.MAX_VALUE },
        )

        val finalSnapshot = targetSnapshot.copy(diagnosticsHealth = combinedHealth)
        return ResolvedBundleContext(
            snapshot = finalSnapshot,
            events = mergedEvents,
            health = combinedHealth,
        )
    }

    private fun buildAuthOnlySnapshot(
        bootEvents: List<StructuredLogEvent>,
        health: DiagnosticsHealth,
        nowMs: Long,
        base: AuthoritativeRunSnapshot? = null,
    ): AuthoritativeRunSnapshot {
        val latestEvent = bootEvents.lastOrNull()
        val appId = latestEvent?.appSessionId
            ?: base?.appSessionId
            ?: runCatching { ServiceBootLogger.appSessionId }.getOrDefault(OBSERVABILITY_UNKNOWN)
        val failedEvent = bootEvents.firstOrNull {
            it.outcome == EventOutcome.FAILED &&
                !it.errorCode.isNullOrBlank() &&
                !ObservabilityErrorCode.isDegradableOnly(it.errorCode)
        }
        val authSummary = base?.authSummary ?: latestEvent?.let { ev ->
            AuthSnapshotSummary(
                appSessionId = appId,
                attemptId = ev.attemptId,
                stage = ev.stage,
                outcome = ev.outcome ?: EventOutcome.UNKNOWN,
                errorCode = ev.errorCode,
                nextAction = ev.nextAction,
                evidence = ev.evidence,
                wallTime = ev.wallTime,
            )
        }
        val primaryFailure = if (base != null && base.executionId == null && base.primaryFailure != null) {
            base.primaryFailure
        } else {
            failedEvent?.let { ev ->
                val desc = ObservabilityErrorCode.describe(ev.errorCode, moduleHint = "access", stageHint = ev.stage, evidence = ev.evidence)
                PrimaryFailureCause(
                    eventId = ev.eventId,
                    stage = ev.stage,
                    errorCode = desc.code,
                    module = desc.module,
                    userHintKey = desc.userHintKey,
                    nextActionKey = ev.nextAction ?: desc.nextActionKey,
                    evidence = ev.evidence,
                    wallTime = ev.wallTime,
                    elapsedMs = ev.elapsedMs,
                )
            }
        }
        return AuthoritativeRunSnapshot(
            schemaVersion = OBSERVABILITY_SCHEMA_VERSION,
            snapshotRevision = base?.snapshotRevision ?: 0L,
            appSessionId = appId,
            attemptId = authSummary?.attemptId ?: base?.attemptId,
            executionId = null,
            sessionPhase = SessionLifecyclePhase.IDLE,
            sessionOutcome = if (primaryFailure != null) SessionOutcome.NOT_RUN else SessionOutcome.PENDING,
            primaryFailure = primaryFailure,
            diagnosticsHealth = health,
            displaySummary = base?.displaySummary,
            authSummary = authSummary,
            updatedAtEpochMs = nowMs,
        )
    }

    private fun mergeHealth(vararg sources: DiagnosticsHealth?): DiagnosticsHealth {
        var degraded = false
        var droppedMetrics = 0L
        var droppedNonCrit = 0L
        var reason: String? = null
        for (h in sources) {
            if (h == null) continue
            if (h.degraded) degraded = true
            droppedMetrics = maxOf(droppedMetrics, h.droppedMetricsCount)
            droppedNonCrit += h.droppedNonCriticalCount
            if (reason == null && !h.degradeReason.isNullOrBlank()) reason = h.degradeReason
        }
        return DiagnosticsHealth(
            degraded = degraded,
            incompleteNoticeKey = if (degraded) "obs_warn_diagnostics_incomplete" else null,
            droppedMetricsCount = droppedMetrics,
            droppedNonCriticalCount = droppedNonCrit,
            degradeReason = reason,
        )
    }

    private fun writeUnifiedZip(
        zip: File,
        scope: DiagnosticExportScope,
        nowMs: Long,
        snapshot: AuthoritativeRunSnapshot,
        eventsCount: Int,
        health: DiagnosticsHealth,
        summaryText: String,
        eventsJsonl: String,
        progressJson: String,
        displayJson: String,
        configJson: String,
        displayInputDiagEventsJsonl: String?,
        omittedConfigKeys: Int,
        dynamicSecrets: List<String>,
        includeEvidence: Boolean,
        includeFrameworkLogs: Boolean,
        initialMissing: List<ExportManifestMissingEntry>,
    ) {
        val packedEntries = mutableListOf<ExportManifestFileEntry>()
        val missingEntries = initialMissing.toMutableList()
        var overBudgetCount = 0
        var skippedUnreadableCount = 0
        var rejectedUnredactedScreenshots = 0

        val counter = CountingOutputStream(BufferedOutputStream(FileOutputStream(zip)))
        ZipOutputStream(counter).use { out ->
            fun putTextEntry(path: String, text: String, category: String) {
                val bytes = text.toByteArray(Charsets.UTF_8)
                out.putNextEntry(ZipEntry(path).apply { time = nowMs })
                out.write(bytes)
                out.closeEntry()
                packedEntries += ExportManifestFileEntry(
                    path = path,
                    sizeBytes = bytes.size.toLong(),
                    sha256 = DiagnosticExportFormatter.sha256Hex(bytes),
                    category = category,
                )
            }

            fun putBytesEntry(path: String, bytes: ByteArray, category: String) {
                out.putNextEntry(ZipEntry(path).apply { time = nowMs })
                out.write(bytes)
                out.closeEntry()
                packedEntries += ExportManifestFileEntry(
                    path = path,
                    sizeBytes = bytes.size.toLong(),
                    sha256 = DiagnosticExportFormatter.sha256Hex(bytes),
                    category = category,
                )
            }

            // 必需的 5 份核心工件（manifest.json 在末尾汇总校验值后写入）
            putTextEntry("summary.txt", summaryText, "core")
            putTextEntry("events.jsonl", eventsJsonl, "core")
            putTextEntry("progress.json", progressJson, "core")
            putTextEntry("display.json", displayJson, "core")
            putTextEntry("config.redacted.json", configJson, "core")

            // 设备信息（经统一脱敏）
            runCatching {
                val info = redactLocalText(deviceInfo(), dynamicSecrets)
                putTextEntry(DEVICE_INFO_ENTRY, info, "device")
            }.onFailure {
                missingEntries += ExportManifestMissingEntry(DEVICE_INFO_ENTRY, "device_info_collection_failed")
            }

            // 主应用授权与启动本地日志文件（即使无任务也附带）
            val bootFiles = bootFilesProvider()
            for (file in bootFiles) {
                val entryName = "auth/${file.name}"
                if (counter.count + file.length() > maxZipBytes) {
                    overBudgetCount++
                    missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                    continue
                }
                runCatching {
                    val raw = file.readText(Charsets.UTF_8)
                    val clean = redactLocalText(raw, dynamicSecrets)
                    putTextEntry(entryName, clean, "auth_boot")
                }.onFailure {
                    skippedUnreadableCount++
                    missingEntries += ExportManifestMissingEntry(entryName, "unreadable:${it::class.simpleName}")
                }
            }

            // current_run / latest_failure 诊断包在存在明确 executionId 时精确附带对应轮次摘要，并附脱敏 app.log 尾部
            var persistedRunReportRaw: String? = null
            if (scope == DiagnosticExportScope.CurrentRun || scope == DiagnosticExportScope.LatestFailure) {
                val rootDirs = roots()
                val scopedExecId = snapshot.executionId?.trim()?.takeIf { it.isNotEmpty() }
                val runReport = if (scopedExecId != null) {
                    LogExportCollector.collectLatestRunReport(rootDirs, scopedExecId)
                } else {
                    null
                }
                if (runReport != null) {
                    val entryName = "runs/report.json"
                    val estimated = (runReport.length() * DEFAULT_TEXT_RATIO * RATIO_MARGIN).toLong()
                    if (counter.count + estimated > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                    } else {
                        runCatching {
                            val raw = runReport.readText(Charsets.UTF_8)
                            persistedRunReportRaw = raw
                            val clean = redactLocalText(raw, dynamicSecrets)
                            putTextEntry(entryName, clean, "run_summary")
                        }.onFailure {
                            skippedUnreadableCount++
                            missingEntries += ExportManifestMissingEntry(entryName, "unreadable:${it::class.simpleName}")
                        }
                    }
                }
                val appLog = LogExportCollector.collectAppLogFile(rootDirs)
                if (appLog != null) {
                    val entryName = "app/app_tail.log"
                    val tailSize = minOf(appLog.length(), LogExportCollector.DEFAULT_APP_LOG_TAIL_MAX_BYTES.toLong())
                    val estimated = (tailSize * DEFAULT_TEXT_RATIO * RATIO_MARGIN).toLong()
                    if (counter.count + estimated > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                    } else {
                        runCatching {
                            val rawTail = LogExportCollector.readBoundedTail(appLog)
                            val cleanTail = redactLocalText(rawTail, dynamicSecrets)
                            if (cleanTail.isNotEmpty()) {
                                putTextEntry(entryName, cleanTail, "app_log_tail")
                            }
                        }.onFailure {
                            skippedUnreadableCount++
                            missingEntries += ExportManifestMissingEntry(entryName, "unreadable:${it::class.simpleName}")
                        }
                    }
                }
            }

            // 附带脱敏、有界（<= 200 行且 <= 64 KiB）的 petit_agent 模型/ORT/stderr 诊断尾日志，消除无日志盲区
            if (scope != DiagnosticExportScope.AuthAndBoot) {
                val scopedExecId = snapshot.executionId?.trim()?.takeIf { it.isNotEmpty() }
                val memoryDiagLines = runCatching { agentDiagTailProvider(scopedExecId) }.getOrDefault(emptyList())
                val persistedDiagLines = if (memoryDiagLines.isEmpty() && scopedExecId != null) {
                    val rawJson = persistedRunReportRaw ?: LogExportCollector.collectLatestRunReport(roots(), scopedExecId)
                        ?.let { file -> runCatching { file.readText(Charsets.UTF_8) }.getOrNull() }
                    extractPersistedAgentDiagLines(rawJson)
                } else {
                    emptyList()
                }
                val effectiveDiagLines = if (memoryDiagLines.isNotEmpty()) memoryDiagLines else persistedDiagLines
                val cleanDiagTail = AgentDiagTailBuffer.formatBoundedRedactedLog(
                    lines = effectiveDiagLines,
                    dynamicSecrets = dynamicSecrets,
                )
                if (cleanDiagTail.isNotEmpty()) {
                    val entryName = AGENT_DIAG_TAIL_ENTRY
                    val estimated = (cleanDiagTail.toByteArray(Charsets.UTF_8).size * DEFAULT_TEXT_RATIO * RATIO_MARGIN)
                        .toLong()
                        .coerceAtLeast(1L)
                    if (counter.count + estimated > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                    } else {
                        putTextEntry(entryName, cleanDiagTail, "agent_diag")
                    }
                }
            }

            // 附带脱敏、有界（<= 64 KiB）的虚拟屏触控丢弃与帧恢复运行期环形事件尾段（非关键可观测工件）
            if (!displayInputDiagEventsJsonl.isNullOrBlank()) {
                val cleanRuntimeEvents = boundTailLinesUtf8(
                    text = redactLocalText(displayInputDiagEventsJsonl, dynamicSecrets),
                    maxBytes = MAX_DISPLAY_INPUT_EVENTS_BYTES,
                )
                if (cleanRuntimeEvents.isNotEmpty()) {
                    val entryName = DISPLAY_INPUT_EVENTS_ENTRY
                    val estimated = (cleanRuntimeEvents.toByteArray(Charsets.UTF_8).size * DEFAULT_TEXT_RATIO * RATIO_MARGIN)
                        .toLong()
                        .coerceAtLeast(1L)
                    if (counter.count + estimated > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                    } else {
                        putTextEntry(entryName, cleanRuntimeEvents, "runtime_diag")
                    }
                }
            }

            // 收集 <logDir>/privileged_death/ 下最新 3 份 death_*.txt 特权进程死亡取证，
            // 覆盖 CurrentRun / LatestFailure / Session 导出；目录不存在或无文件时优雅跳过，不记缺失错误。
            if (scope != DiagnosticExportScope.AuthAndBoot) {
                val deathFiles = LogExportCollector.collectPrivilegedDeathFiles(
                    roots = roots(),
                    limit = MAX_PRIVILEGED_DEATH_FILES,
                )
                val usedCrashEntries = HashSet<String>()
                for (file in deathFiles) {
                    val entryName = allocateUniqueZipEntryPath("crashes/${file.name}", usedCrashEntries)
                    val boundedRawSize = minOf(file.length(), MAX_PRIVILEGED_DEATH_FILE_BYTES.toLong())
                    val estimated = (boundedRawSize * DEFAULT_TEXT_RATIO * RATIO_MARGIN).toLong().coerceAtLeast(1L)
                    if (counter.count + estimated > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                        continue
                    }
                    runCatching {
                        val raw = LogExportCollector.readBoundedHeadAndTail(
                            file = file,
                            maxBytes = MAX_PRIVILEGED_DEATH_FILE_BYTES,
                            headBytes = MAX_PRIVILEGED_DEATH_FILE_BYTES / 2,
                        )
                        val clean = redactLocalText(raw, dynamicSecrets)
                        val boundedClean = LogExportCollector.truncateUtf8HeadAndTail(
                            text = clean,
                            maxBytes = MAX_PRIVILEGED_DEATH_FILE_BYTES,
                        )
                        if (boundedClean.isNotEmpty()) {
                            putTextEntry(entryName, boundedClean, "crashes")
                        }
                    }.onFailure {
                        skippedUnreadableCount++
                        missingEntries += ExportManifestMissingEntry(entryName, "unreadable:${it::class.simpleName}")
                    }
                }
            }

            // debugMode=true 或 CurrentRun / LatestFailure 时附带 debug/logcat/*（受独立体积预算与统一脱敏约束）
            if (debugMode() || scope == DiagnosticExportScope.CurrentRun || scope == DiagnosticExportScope.LatestFailure) {
                val logcatFiles = LogExportCollector.collectDebugLogcatFiles(
                    roots = roots(),
                    nowMs = nowMs,
                    windowStartMs = snapshot.startedAtEpochMs,
                    windowEndMs = snapshot.endedAtEpochMs,
                )
                val logcatBudgetBytes = minOf(MAX_UNIFIED_LOGCAT_BYTES, (maxZipBytes / 3L).coerceAtLeast(16L * 1024L))
                var logcatPackedBytes = 0L
                val usedLogcatEntries = HashSet<String>()
                for (file in logcatFiles) {
                    val baseEntryName = LogExportCollector.debugLogcatEntryPath(file)
                    val entryName = allocateUniqueZipEntryPath(baseEntryName, usedLogcatEntries)
                    val boundedRawSize = minOf(file.length(), LogExportCollector.DEFAULT_DEBUG_LOGCAT_PER_FILE_MAX_BYTES.toLong())
                    val estimated = (boundedRawSize * DEFAULT_TEXT_RATIO * RATIO_MARGIN).toLong().coerceAtLeast(1L)
                    if (logcatPackedBytes + estimated > logcatBudgetBytes || counter.count + estimated > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                        continue
                    }
                    runCatching {
                        val raw = LogExportCollector.readBoundedHeadAndTail(file)
                        val clean = redactLocalText(raw, dynamicSecrets)
                        if (clean.isNotEmpty()) {
                            val before = counter.count
                            putTextEntry(entryName, clean, "debug_logcat")
                            logcatPackedBytes += (counter.count - before).coerceAtLeast(0L)
                        }
                    }.onFailure {
                        skippedUnreadableCount++
                        missingEntries += ExportManifestMissingEntry(entryName, "unreadable:${it::class.simpleName}")
                    }
                }
            }

            // 可选时间窗框架日志（maafw.log 与轮转 maafw.bak.*.log / .log.gz）
            if (includeFrameworkLogs) {
                val frameworkFiles = LogExportCollector.collectTimeWindowedFrameworkLogs(
                    roots = roots(),
                    piLogs = piLogs(),
                    windowStartMs = snapshot.startedAtEpochMs,
                    windowEndMs = snapshot.endedAtEpochMs,
                )
                for (file in frameworkFiles) {
                    val isGzip = GzipLogSupport.isGzippedLog(file)
                    val entryName = if (isGzip) "framework/${file.name.removeSuffix(".gz")}" else "framework/${file.name}"
                    val estimated = minOf(file.length(), MAX_UNIFIED_LOGCAT_BYTES)
                    if (counter.count + estimated > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                        continue
                    }
                    runCatching {
                        val raw = if (isGzip) {
                            val tail = GzipLogSupport.readBoundedTail(
                                file = file,
                                maxTailBytes = MAX_UNIFIED_LOGCAT_BYTES.toInt(),
                                maxDecompressedBytes = GzipLogSupport.DEFAULT_MAX_DECOMPRESSED_BYTES,
                            )
                            if (tail.truncated) {
                                val prefix = if (tail.text.endsWith("\n") || tail.text.isEmpty()) tail.text else "${tail.text}\n"
                                "$prefix... [truncated gzip framework log] ...\n"
                            } else {
                                tail.text
                            }
                        } else {
                            // 未压缩框架日志同样走有界尾部读取，避免数百 MB 的 maafw.log 全量读入 JVM 堆引发 OOM
                            val tail = LogExportCollector.readBoundedTailWithMeta(
                                file = file,
                                maxLines = Int.MAX_VALUE,
                                maxBytes = MAX_UNIFIED_LOGCAT_BYTES.toInt(),
                            )
                            if (tail.truncated) {
                                val prefix = if (tail.text.endsWith("\n") || tail.text.isEmpty()) tail.text else "${tail.text}\n"
                                "$prefix... [truncated framework log] ...\n"
                            } else {
                                tail.text
                            }
                        }
                        val clean = redactLocalText(raw, dynamicSecrets)
                        putTextEntry(entryName, clean, "framework_logs")
                    }.onFailure {
                        skippedUnreadableCount++
                        missingEntries += ExportManifestMissingEntry(entryName, "unreadable:${it::class.simpleName}")
                    }
                }
            }

            // 可选脱敏截图：严格遵守隐私红线——脱敏失败绝不导出原图，并在 manifest 记录 SCREENSHOT_REDACTION_FAILED
            if (includeEvidence) {
                val candidates = LogExportCollector.collectEvidenceScreenshots(
                    roots = roots(),
                    runId = snapshot.executionId,
                    windowStartMs = snapshot.startedAtEpochMs,
                    windowEndMs = snapshot.endedAtEpochMs,
                )
                for (shot in candidates) {
                    val safeName = shot.name.substringBeforeLast('.') + ".jpg"
                    val entryName = "evidence/$safeName"
                    val redactedBytes = runCatching { screenshotRedactor(shot) }.getOrNull()
                    if (redactedBytes == null || redactedBytes.isEmpty()) {
                        rejectedUnredactedScreenshots++
                        missingEntries += ExportManifestMissingEntry(
                            path = entryName,
                            reason = "screenshot_redaction_failed",
                            errorCode = ObservabilityErrorCode.SCREENSHOT_REDACTION_FAILED,
                        )
                        continue
                    }
                    if (counter.count + redactedBytes.size > maxZipBytes) {
                        overBudgetCount++
                        missingEntries += ExportManifestMissingEntry(entryName, OVER_BUDGET)
                        continue
                    }
                    putBytesEntry(entryName, redactedBytes, "evidence")
                }
            }

            val appLogDropped = runCatching { appLogDroppedProvider() }.getOrDefault(0L).coerceAtLeast(0L)
            val manifest = DiagnosticExportManifest(
                schemaVersion = OBSERVABILITY_SCHEMA_VERSION,
                exportScope = scope.label,
                exportedAtUtc = Instant.ofEpochMilli(nowMs).toString(),
                appSessionId = snapshot.appSessionId,
                executionId = snapshot.executionId,
                snapshotRevision = snapshot.snapshotRevision,
                degraded = health.degraded,
                incompleteNoticeKey = health.incompleteNoticeKey,
                degradeReason = health.degradeReason,
                eventCount = eventsCount,
                files = packedEntries,
                missingFiles = missingEntries,
                droppedCounts = ExportManifestDropCounts(
                    droppedMetrics = health.droppedMetricsCount,
                    droppedNonCritical = health.droppedNonCriticalCount,
                    overBudgetFiles = overBudgetCount,
                    skippedUnreadableFiles = skippedUnreadableCount,
                    omittedConfigKeys = omittedConfigKeys,
                    rejectedUnredactedScreenshots = rejectedUnredactedScreenshots,
                    appLogDropped = appLogDropped,
                ),
            )
            val manifestBytes = DiagnosticExportFormatter.encodeManifestJson(manifest).toByteArray(Charsets.UTF_8)
            out.putNextEntry(ZipEntry("manifest.json").apply { time = nowMs })
            out.write(manifestBytes)
            out.closeEntry()
        }
    }

    private fun writeZipToStream(
        targetOut: OutputStream,
        plan: LogExportCollector.Plan,
        secrets: List<String>,
        limit: Long,
    ) {
        val base = baseDir()
        val includeDebugArtifacts = debugMode()
        // 量的是压缩后的字节
        val counter = CountingOutputStream(BufferedOutputStream(targetOut))
        ZipOutputStream(counter).use { out ->
            if (includeDebugArtifacts) appendDeviceProperties(out, secrets)
            appendDeviceInfo(out, secrets)
            val skipped = mutableListOf<String>()
            val categoryCounts = linkedMapOf<String, Int>()
            var packedCount = 0
            var packedRawBytes = 0L
            val ratio = CompressionRatio()
            val packed = HashSet<File>()
            val trimmed = limit != Long.MAX_VALUE

            fun pack(files: List<File>, upTo: Long, tailBytes: Long, dropEvents: Boolean = false): List<File> =
                files.filter { file ->
                    if (file in packed) return@filter false
                    val tail = if (trimmed && isText(file)) tailBytes else Long.MAX_VALUE
                    // 写进去就退不出来，只能先估：文本按已写的压缩比，截图和 .gz 压不动按原大小
                    val estimate = if (isText(file)) ratio.estimate(minOf(file.length(), tail)) else file.length()
                    if (counter.count + estimate > upTo) return@filter false
                    packed += file
                    val length = file.length()
                    val noEvents = trimmed && dropEvents && file.name == MAAFW_LOG_NAME
                    val entry = appendLogFile(out, file, base, secrets, skipped, tail, noEvents)
                    if (entry != null) {
                        packedCount++
                        packedRawBytes += length
                        val category = categorizeExportFile(file.relativeTo(base).invariantSeparatorsPath, file.extension)
                        categoryCounts[category] = (categoryCounts[category] ?: 0) + 1
                        if (isText(file) && entry.size >= 0L && entry.compressedSize >= 0L) {
                            ratio.record(entry.size, entry.compressedSize)
                        }
                    }
                    entry != null
                }

            fun half(): Long = if (limit == Long.MAX_VALUE) {
                Long.MAX_VALUE
            } else {
                counter.count + (limit - counter.count).coerceAtLeast(0L) / 2
            }

            // 框架把每条事件同时写进外壳与各 agent 的 maafw.log，后者九成是它；外壳那份进了包才能去
            val hasShellLog = pack(plan.required, Long.MAX_VALUE, logTailBytes).any { it.name == MAAFW_LOG_NAME }
            pack(plan.texts, half(), logTailBytes / 2, dropEvents = hasShellLog)
            pack(plan.shellBackups, half(), logTailBytes)
            pack(plan.errorShots, half(), logTailBytes)
            pack(plan.optional, limit, logTailBytes / 2, dropEvents = hasShellLog)
            val dropped = plan.optional.filterNot { it in packed }
            if (dropped.isNotEmpty()) {
                Timber.i("export size budget reached, dropped %d older files", dropped.size)
                dropped.forEach { skipped += "${it.relativeTo(base).invariantSeparatorsPath}: $OVER_BUDGET" }
            }
            if (skipped.isNotEmpty()) {
                out.putNextEntry(ZipEntry(SKIPPED_ENTRY))
                out.write(skipped.joinToString("\n").toByteArray(Charsets.UTF_8))
                out.closeEntry()
            }
            // 仅调试模式附带匿名统计索引，避免破坏非调试导出包的既有条目契约
            if (includeDebugArtifacts) {
                appendDiagnosticsIndex(
                    out = out,
                    exportedAtMillis = nowProvider(),
                    fileCount = packedCount,
                    totalRawBytes = packedRawBytes,
                    skippedCount = skipped.size,
                    droppedCount = dropped.size,
                    categoryCounts = categoryCounts,
                )
            }
        }
    }

    /** 提权进程写的文件可能对 App 不可读，逐个跳过，不拖垮整包；返回 null 就是没写进去 */
    private fun appendLogFile(
        out: ZipOutputStream,
        file: File,
        base: File,
        secrets: List<String>,
        skipped: MutableList<String>,
        tailBytes: Long,
        dropEvents: Boolean,
    ): ZipEntry? {
        val name = file.relativeTo(base).invariantSeparatorsPath
        return try {
            when {
                // 无论 secrets 是否为空，.log.gz 均强制解压走 UnifiedRedactor + SecretRedaction 脱敏，严禁原样直拷绕过脱敏
                GzipLogSupport.isGzippedLog(file) -> {
                    val entryName = name.removeSuffix(".gz")
                    GzipLogSupport.writeRedactedGzipEntry(file, entryName, out, secrets)
                    ZipEntry(entryName).apply { time = file.lastModified() }
                }
                else -> {
                    val entry = ZipEntry(name).apply { time = file.lastModified() }
                    val cut = if (isText(file) && tailBytes < Long.MAX_VALUE) {
                        (file.length() - tailBytes).coerceAtLeast(0L)
                    } else {
                        0L
                    }
                    openForExport(file, cut).use { input ->
                        out.putNextEntry(entry)
                        if (isText(file)) {
                            val events = copyRedacted(input, out, secrets, dropEvents)
                            if (events > 0) skipped += "$name: $events event lines $DUPLICATE_EVENTS"
                        } else {
                            input.copyTo(out, BUFFER_SIZE)
                        }
                        out.closeEntry()
                    }
                    if (cut > 0L) skipped += "$name: first $cut bytes $CUT_HEAD"
                    entry
                }
            }
        } catch (e: IOException) {
            Timber.w(e, "Skip unreadable log file: %s", name)
            skipped += "$name: ${e.message ?: e::class.java.simpleName}"
            runCatching { out.closeEntry() }
            null
        }
    }

    /** [cut] 之后从下一个整行读起，避免截断在半行 UTF-8 字符中间 */
    private fun openForExport(file: File, cut: Long): InputStream {
        val raw = file.inputStream()
        if (cut <= 0L) return raw
        return try {
            raw.channel.position(cut)
            raw.buffered(BUFFER_SIZE).also { input ->
                do {
                    val byte = input.read()
                } while (byte != -1 && byte != '\n'.code)
            }
        } catch (e: IOException) {
            raw.close()
            throw e
        }
    }

    private fun isText(file: File): Boolean = file.extension.lowercase() in TEXT_EXTENSIONS

    /**
     * 逐行经 [UnifiedRedactor] + 动态密钥脱敏，writer 只 flush 不 close（close 会关闭整个 zip 流）
     *
     * 返回去掉的重复事件行数
     */
    private fun copyRedacted(
        input: InputStream,
        out: ZipOutputStream,
        secrets: List<String>,
        dropEvents: Boolean = false,
    ): Int {
        val writer = out.bufferedWriter(Charsets.UTF_8)
        if (secrets.isNotEmpty() || dropEvents) {
            var events = 0
            input.bufferedReader(Charsets.UTF_8).forEachLine { line ->
                if (dropEvents && EVENT_MARK in line) {
                    events++
                    return@forEachLine
                }
                writer.write(redactLocalText(line, secrets))
                writer.write("\n")
            }
            writer.flush()
            return events
        }
        // secrets 为空且不丢事件时保留原始行尾换行语义，避免给无换行短文本额外追加 LF 破坏既有快照比对
        val reader = input.bufferedReader(Charsets.UTF_8)
        val lineBuf = StringBuilder()
        var ch = reader.read()
        while (ch != -1) {
            val c = ch.toChar()
            if (c == '\n') {
                val rawLine = if (lineBuf.isNotEmpty() && lineBuf[lineBuf.length - 1] == '\r') {
                    lineBuf.substring(0, lineBuf.length - 1)
                } else {
                    lineBuf.toString()
                }
                lineBuf.setLength(0)
                writer.write(redactLocalText(rawLine, secrets))
                writer.write("\n")
            } else {
                lineBuf.append(c)
            }
            ch = reader.read()
        }
        if (lineBuf.isNotEmpty()) {
            writer.write(redactLocalText(lineBuf.toString(), secrets))
        }
        writer.flush()
        return 0
    }

    /** 取不到就跳过：少一份设备属性不该让整个导出失败；内容强制经 [UnifiedRedactor] 脱敏 */
    private fun appendDeviceProperties(out: ZipOutputStream, secrets: List<String>) {
        runCatching {
            val raw = devicePropertiesProvider() ?: return@runCatching
            val clean = redactLocalText(raw, secrets)
            out.putNextEntry(ZipEntry(PROPERTIES_ENTRY))
            out.write(clean.toByteArray(Charsets.UTF_8))
            out.closeEntry()
        }.onFailure { Timber.w(it, "collect device properties failed") }
    }

    private fun appendDeviceInfo(out: ZipOutputStream, secrets: List<String>) {
        runCatching {
            val clean = redactLocalText(deviceInfo(), secrets)
            out.putNextEntry(ZipEntry(DEVICE_INFO_ENTRY))
            out.write(clean.toByteArray(Charsets.UTF_8))
            out.closeEntry()
        }.onFailure { Timber.w(it, "collect device info failed") }
    }

    private fun appendDiagnosticsIndex(
        out: ZipOutputStream,
        exportedAtMillis: Long,
        fileCount: Int,
        totalRawBytes: Long,
        skippedCount: Int,
        droppedCount: Int,
        categoryCounts: Map<String, Int>,
    ) {
        runCatching {
            val payload = buildDiagnosticsIndexJson(
                exportedAtMillis = exportedAtMillis,
                retentionDays = LogExportCollector.ROLLING_KEEP_DAYS,
                fileCount = fileCount,
                totalRawBytes = totalRawBytes,
                skippedCount = skippedCount,
                droppedCount = droppedCount,
                maxZipBytes = maxZipBytes,
                categoryCounts = categoryCounts,
            )
            out.putNextEntry(ZipEntry(DIAGNOSTICS_INDEX_ENTRY))
            out.write(payload.toByteArray(Charsets.UTF_8))
            out.closeEntry()
        }.onFailure { Timber.w(it, "write diagnostics index failed") }
    }

    /** 走 FileProvider 而非 file://：API 24 起后者直接抛 FileUriExposedException */
    private fun createShareIntent(zip: File): Intent {
        val uri = FileProvider.getUriForFile(context, "${context.packageName}.fileprovider", zip)
        return Intent(Intent.ACTION_SEND).apply {
            type = MIME_ZIP
            putExtra(Intent.EXTRA_STREAM, uri)
            putExtra(Intent.EXTRA_SUBJECT, context.getString(com.aliothmoon.maafw.R.string.log_export_subject))
            flags = Intent.FLAG_GRANT_READ_URI_PERMISSION or Intent.FLAG_ACTIVITY_NEW_TASK
        }
    }

    private class CountingOutputStream(out: OutputStream) : FilterOutputStream(out) {
        var count = 0L
            private set

        override fun write(b: Int) {
            out.write(b)
            count++
        }

        override fun write(b: ByteArray, off: Int, len: Int) {
            out.write(b, off, len)
            count += len
        }
    }

    /** 小文件的条目头会把比例带偏，只记大的 */
    private class CompressionRatio {
        private var raw = 0L
        private var packed = 0L

        fun record(rawBytes: Long, packedBytes: Long) {
            if (rawBytes < MIN_RATIO_SAMPLE_BYTES) return
            raw += rawBytes
            packed += packedBytes
        }

        fun estimate(rawBytes: Long): Long {
            val ratio = if (raw > 0) packed.toDouble() / raw else DEFAULT_TEXT_RATIO
            return (rawBytes * ratio * RATIO_MARGIN).toLong()
        }
    }

    internal companion object {
        /** GitHub issue 附件上限 25MB，按十进制 25,000,000 算才不会超；再留一点给 zip 的中央目录 */
        const val MAX_ZIP_BYTES = 24_000_000L
        const val MAX_DIAGNOSTIC_BUNDLES = 5
        private const val DIAGNOSTIC_BUNDLE_PREFIX = "petit_diag_"
        private const val DIAGNOSTIC_BUNDLE_SUFFIX = ".zip"
        const val MAX_UNIFIED_LOGCAT_BYTES = 2L * 1024 * 1024
        private const val MAX_PRIVILEGED_DEATH_FILES = LogExportCollector.DEFAULT_PRIVILEGED_DEATH_LIMIT
        private const val MAX_PRIVILEGED_DEATH_FILE_BYTES = LogExportCollector.DEFAULT_PRIVILEGED_DEATH_MAX_BYTES
        const val OVER_BUDGET = "over export size budget"
        const val DUPLICATE_EVENTS = "left out, duplicates of the shell maafw.log"
        const val CUT_HEAD = "left out, only the tail is packed"
        const val LOG_TAIL_BYTES = 128L * 1024 * 1024
        /** 框架 `EventDispatcher` 每条事件日志的标记 */
        const val EVENT_MARK = "!!!OnEventNotify!!!"
        const val MAAFW_LOG_NAME = "maafw.log"
        const val MIN_RATIO_SAMPLE_BYTES = 64L * 1024

        /** 还没写过大文本日志时的保守估计；maafw.log 实测压到 5% 上下 */
        const val DEFAULT_TEXT_RATIO = 0.2
        const val RATIO_MARGIN = 1.25

        const val LOG_DIR_NAME = "log"
        const val PROPERTIES_ENTRY = "properties.txt"
        const val DEVICE_INFO_ENTRY = "device_info.txt"
        const val SKIPPED_ENTRY = "export_skipped.txt"
        const val DIAGNOSTICS_INDEX_ENTRY = "diagnostics_index.json"
        const val AGENT_DIAG_TAIL_ENTRY = "agent_diag_tail.log"
        const val DISPLAY_INPUT_EVENTS_ENTRY = "runtime/display_input_events.jsonl"
        const val MAX_DISPLAY_INPUT_EVENTS_BYTES = 64 * 1024
        const val MIME_ZIP = "application/zip"
        const val BUFFER_SIZE = 8 * 1024
        val TEXT_EXTENSIONS = setOf("log", "txt", "json", "jsonl")
        val IMAGE_EXTENSIONS = setOf("png", "jpg", "jpeg", "webp", "bmp")
        val AUTH_BOOT_STAGES = setOf("auth", "service_bind", "pi_setup", "session")
        val FAILED_OUTCOMES = setOf(
            SessionOutcome.FAILED,
            SessionOutcome.COMPLETED_WITH_FAILURES,
            SessionOutcome.NOT_RUN,
            SessionOutcome.INTERRUPTED,
        )

        val STAMP = SimpleDateFormat("yyyyMMdd_HHmmss", Locale.US)

        @OptIn(ExperimentalSerializationApi::class)
        private val INDEX_JSON = Json {
            prettyPrint = true
            prettyPrintIndent = "  "
        }

        private fun redactLocalText(raw: String, dynamicSecrets: List<String>): String =
            UnifiedRedactor.redactText(
                input = raw,
                profile = RedactionProfile.LOCAL_DIAG,
                dynamicSecrets = dynamicSecrets,
                dynamicSecretMask = SECRET_MASK,
            )

        /** 按 UTF-8 字节上限从尾部保留完整 JSONL 行，防止脱敏扩容或超长输入超出诊断包配额。 */
        private fun boundTailLinesUtf8(text: String, maxBytes: Int): String {
            if (text.isBlank() || maxBytes <= 0) return ""
            val lines = text.lineSequence().filter { it.isNotBlank() }.toList()
            if (lines.isEmpty()) return ""
            val sizes = IntArray(lines.size) { i -> lines[i].toByteArray(Charsets.UTF_8).size + 1 }
            var total = 0
            for (sz in sizes) total += sz
            var start = 0
            while (start < lines.size && total > maxBytes) {
                total -= sizes[start]
                start++
            }
            if (start >= lines.size) return ""
            val sb = StringBuilder(total.coerceAtLeast(64))
            for (i in start until lines.size) {
                sb.append(lines[i]).append('\n')
            }
            return sb.toString()
        }

        /** 跨进程重启后内存环形缓冲为空时，从已落盘的 `runs/<id>/report.json` 兜底还原 `agent_diag_tail` / `stderr_tail`。 */
        private fun extractPersistedAgentDiagLines(rawReportJson: String?): List<String> {
            if (rawReportJson.isNullOrBlank()) return emptyList()
            val root = runCatching { INDEX_JSON.parseToJsonElement(rawReportJson) as? JsonObject }.getOrNull()
                ?: return emptyList()
            fun readStringArray(key: String): List<String> =
                (root[key] as? JsonArray)
                    ?.mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty) }
                    .orEmpty()
            val diag = readStringArray("agent_diag_tail")
            val stderr = readStringArray("stderr_tail").map { line ->
                if (line.startsWith("[stderr]")) line else "[stderr] $line"
            }
            if (diag.isEmpty()) return stderr
            if (stderr.isEmpty()) return diag
            val seen = diag.toHashSet()
            return diag + stderr.filterNot { it in seen }
        }

        private fun collectSystemProperties(): String? {
            val process = Runtime.getRuntime().exec("getprop")
            return try {
                process.inputStream.bufferedReader(Charsets.UTF_8).use { it.readText() }.also {
                    process.waitFor()
                }
            } finally {
                runCatching { process.destroy() }
            }
        }

        /** 保留最新 [maxKeep] 份 `petit_diag_*.zip`，自动清理超量旧包防导出目录膨胀 */
        internal fun pruneOldDiagnosticBundles(dir: File, keepNewestFile: File?, maxKeep: Int = MAX_DIAGNOSTIC_BUNDLES) {
            val cap = maxKeep.coerceAtLeast(1)
            val bundles = dir.listFiles { file ->
                file.isFile &&
                    file.name.startsWith(DIAGNOSTIC_BUNDLE_PREFIX) &&
                    file.name.endsWith(DIAGNOSTIC_BUNDLE_SUFFIX)
            } ?: return
            if (bundles.size <= cap) return
            val keepPath = keepNewestFile?.absolutePath
            val orderedOld = bundles
                .filterNot { keepPath != null && it.absolutePath == keepPath }
                .sortedWith(compareByDescending<File> { it.lastModified() }.thenByDescending { it.name })
            val allowedOld = if (keepPath != null && bundles.any { it.absolutePath == keepPath }) cap - 1 else cap
            orderedOld.drop(allowedOld.coerceAtLeast(0)).forEach { old ->
                runCatching { old.delete() }
            }
        }

        internal fun allocateUniqueZipEntryPath(basePath: String, used: MutableSet<String>): String {
            if (used.add(basePath)) return basePath
            val lastSlash = basePath.lastIndexOf('/')
            val lastDot = basePath.lastIndexOf('.')
            val hasExt = lastDot > lastSlash
            val stem = if (hasExt) basePath.substring(0, lastDot) else basePath
            val ext = if (hasExt) basePath.substring(lastDot) else ""
            var suffix = 2
            while (true) {
                val candidate = "${stem}_${suffix}$ext"
                if (used.add(candidate)) return candidate
                suffix++
            }
        }

        internal fun bootDiagnosticEventToStructured(raw: BootDiagnosticEvent): StructuredLogEvent {
            val parsedOutcome = raw.outcome?.let { text ->
                runCatching { EventOutcome.valueOf(text.uppercase(Locale.US)) }
                    .getOrDefault(EventOutcome.UNKNOWN)
            }
            return StructuredLogEvent(
                schemaVersion = raw.schemaVersion,
                appSessionId = raw.appSessionId,
                attemptId = raw.attemptId,
                executionId = raw.executionId,
                eventId = raw.eventId,
                source = raw.source,
                sourceSeq = raw.sourceSeq,
                wallTime = raw.wallTime,
                wallTimeEpochMs = raw.wallTimeEpochMs,
                elapsedMs = raw.elapsedMs,
                durationMs = raw.durationMs,
                stage = raw.stage,
                event = raw.event,
                outcome = parsedOutcome,
                errorCode = raw.errorCode,
                causeEventId = raw.causeEventId,
                evidence = ObservabilityRedactor.sanitizeEvidence(raw.evidence),
                nextAction = raw.nextAction,
                critical = raw.critical,
            )
        }

        internal fun categorizeExportFile(relativePath: String, extension: String): String {
            val normalized = "/${relativePath.lowercase(Locale.US)}"
            val ext = extension.lowercase(Locale.US)
            return when {
                ext in IMAGE_EXTENSIONS -> "images"
                "/crash/" in normalized || "/privileged_death/" in normalized -> "crashes"
                "/debug/runs/" in normalized -> "diagnostics"
                "/run/" in normalized -> "run_logs"
                normalized.endsWith("/maafw.log") || "/maafw.bak." in normalized || "/maa.log" in normalized ->
                    "framework_logs"
                "/app.log" in normalized || "/logcat/" in normalized -> "app_logs"
                else -> "other"
            }
        }

        /** 构造纯匿名导出摘要：仅含时间戳、保留天数、体积预算与分类计数，严禁写入路径/UID/昵称/密钥 */
        internal fun buildDiagnosticsIndexJson(
            exportedAtMillis: Long,
            retentionDays: Int,
            fileCount: Int,
            totalRawBytes: Long,
            skippedCount: Int,
            droppedCount: Int,
            maxZipBytes: Long,
            categoryCounts: Map<String, Int>,
        ): String {
            val root = buildJsonObject {
                put("schema_version", 1)
                put("exported_at_utc", Instant.ofEpochMilli(exportedAtMillis).toString())
                put("retention_days", retentionDays)
                put("file_count", fileCount)
                put("total_raw_bytes", totalRawBytes)
                put("skipped_count", skippedCount)
                put("dropped_count", droppedCount)
                put("max_zip_bytes", maxZipBytes)
                put(
                    "categories",
                    buildJsonObject {
                        categoryCounts.toSortedMap().forEach { (category, count) ->
                            put(category, count)
                        }
                    },
                )
            }
            return INDEX_JSON.encodeToString(JsonObject.serializer(), root) + "\n"
        }
    }
}
