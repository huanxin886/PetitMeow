package com.aliothmoon.maafw.telemetry

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.log.DeviceRuntimeMetricsSnapshot
import com.aliothmoon.maafw.runner.DisplayDiagnosticsSnapshot
import com.aliothmoon.maafw.runner.InferenceEp
import com.aliothmoon.maafw.runner.InputRecoveryDiagnosticsSnapshot
import com.aliothmoon.maafw.stats.FishingSessionRecord
import com.aliothmoon.maafw.update.UpdateChannel
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.logging.OpTimingAggregator
import io.github.huanxin886.petitmeow.core.logging.SafeTelemetryTimingSummary
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.serialization.EncodeDefault
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import timber.log.Timber
import java.io.ByteArrayOutputStream
import java.util.Locale
import java.util.zip.GZIPOutputStream

/**
 * 通道 1（`POST /ingest/v1/runs`）Wire Schema v1 传输对象。
 * 位于 `com.aliothmoon.maafw.telemetry` 包下，自动受 R8 `kotlinx.serialization` Keep 规则保护。
 */
@Serializable
internal data class RunsIngestPayloadDto(
    @SerialName("schema_version") val schemaVersion: Int = 1,
    @SerialName("client") val client: ClientMetaDto,
    @SerialName("runs") val runs: List<RunItemDto>,
)

@Serializable
internal data class ClientMetaDto(
    @SerialName("anon_id") val anonId: String,
    @SerialName("app_version") val appVersion: String,
    @SerialName("client_version") val clientVersion: String? = null,
    @SerialName("resource_version") val resourceVersion: String? = null,
    @SerialName("build_type") val buildType: String,
    @SerialName("channel") val channel: String,
    @SerialName("os_api") val osApi: Int,
    @SerialName("os_version") val osVersion: String,
    @SerialName("abi") val abi: String,
    @SerialName("device_model") val deviceModel: String,
    @SerialName("soc") val soc: String,
    @SerialName("cpu_cores") val cpuCores: Int,
    @SerialName("memory_total_mb") val memoryTotalMb: Long,
)

@OptIn(ExperimentalSerializationApi::class)
@Serializable
internal data class RunItemDto(
    @SerialName("run_id") val runId: String,
    @SerialName("task") val task: String,
    @SerialName("task_group") val taskGroup: String,
    @SerialName("preset") val preset: String = "",
    @SerialName("outcome") val outcome: String,
    @SerialName("started_at_ms") val startedAtMs: Long,
    @SerialName("duration_ms") val durationMs: Long,
    @SerialName("step_count") val stepCount: Int,
    @SerialName("stop_reason") val stopReason: String,
    @SerialName("error_code") val errorCode: String? = null,
    @SerialName("failed_node") val failedNode: String? = null,
    @SerialName("failure_stage") val failureStage: String? = null,
    @SerialName("backend") val backend: String,
    @SerialName("display_mode") val displayMode: String,
    @SerialName("resolution") val resolution: String,
    @SerialName("inference_ep") val inferenceEp: String? = null,
    @SerialName("fps_avg") val fpsAvg: Double? = null,
    @SerialName("fps_p50") val fpsP50: Double? = null,
    @SerialName("fps_p95") val fpsP95: Double? = null,
    @SerialName("fps_samples") val fpsSamples: Int = 0,
    @SerialName("fishing") val fishing: FishingStatsDto? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("display_health") val displayHealth: DisplayHealthDto? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("device_health") val deviceHealth: DeviceHealthDto? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("timing_summary") val timingSummary: SafeTelemetryTimingSummary? = null,
)

@OptIn(ExperimentalSerializationApi::class)
@Serializable
internal data class FishingStatsDto(
    @SerialName("mode") val mode: String,
    @SerialName("duration_secs") val durationSecs: Long,
    @SerialName("casts") val casts: Int,
    @SerialName("catches") val catches: Int,
    @SerialName("gold_catches") val goldCatches: Int,
    @SerialName("purple_catches") val purpleCatches: Int,
    @SerialName("normal_catches") val normalCatches: Int,
    @SerialName("radiant_catches") val radiantCatches: Int,
    @SerialName("gold_shadow_catches") val goldShadowCatches: Int,
    @SerialName("new_catches") val newCatches: Int,
    @SerialName("eats") val eats: Int,
    @SerialName("escaped") val escaped: Int,
    @SerialName("timeouts") val timeouts: Int,
    @SerialName("bite_timeouts") val biteTimeouts: Int = 0,
    @SerialName("reel_timeouts") val reelTimeouts: Int = 0,
    @SerialName("unknown_rarity_catches") val unknownRarityCatches: Int = 0,
    @SerialName("unidentified_catches") val unidentifiedCatches: Int = 0,
    @SerialName("rollover_split") val rolloverSplit: Boolean = false,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("target_quality") val targetQuality: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("patrol_strategy") val patrolStrategy: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("cast_strategy") val castStrategy: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("line_model") val lineModel: String? = null,
    @SerialName("red_events") val redEvents: Int,
    @SerialName("interrupt_reason") val interruptReason: String? = null,
)

/**
 * 本轮显示与触控恢复原始快照组合（纯内存缓存，严禁在发送阶段发起阻塞 IPC）。
 * 构造 [DisplayHealthDto] 时严格剥离高基数与私密字段（`remoteUid`/`displayGroupId`/`executionId`/绝对代次/`actualDisplaySize`/进程级累计兜底次数等）。
 */
internal data class DisplayHealthRawSnapshot(
    val display: DisplayDiagnosticsSnapshot? = null,
    val inputRecovery: InputRecoveryDiagnosticsSnapshot? = null,
)

@Serializable
internal data class DisplayHealthDto(
    @SerialName("creation_path") val creationPath: String? = null,
    @SerialName("touch_backend") val touchBackend: String? = null,
    @SerialName("l1_to_l3_last_result") val l1ToL3LastResult: String? = null,
    @SerialName("l1_to_l3_circuit_broken") val l1ToL3CircuitBroken: Boolean = false,
    @SerialName("l1_to_l3_recovery_count") val l1ToL3RecoveryCount: Int = 0,
    @SerialName("l4_trigger_count") val l4TriggerCount: Int = 0,
    @SerialName("l4_last_reason") val l4LastReason: String? = null,
    @SerialName("l4_recreated_vd") val l4RecreatedVd: Boolean = false,
    @SerialName("vd_generation_delta") val vdGenerationDelta: Int = 0,
    @SerialName("app_start_first_frame_ms") val appStartFirstFrameMs: Int? = null,
    @SerialName("app_start_outcome") val appStartOutcome: String? = null,
    @SerialName("run_touch_shell_fallback_count") val runTouchShellFallbackCount: Int = 0,
    @SerialName("run_touch_shell_fallback_success_count") val runTouchShellFallbackSuccessCount: Int = 0,
    @SerialName("touch_security_exception_count") val touchSecurityExceptionCount: Int = 0,
    @SerialName("ready_for_business_input") val readyForBusinessInput: Boolean? = null,
)

@OptIn(ExperimentalSerializationApi::class)
@Serializable
internal data class DeviceHealthDto(
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("thermal_status") val thermalStatus: String? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("battery_temp_c") val batteryTempC: Float? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("battery_pct") val batteryPct: Int? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("charging") val charging: Boolean? = null,
    @EncodeDefault(EncodeDefault.Mode.NEVER)
    @SerialName("low_memory") val lowMemory: Boolean? = null,
)

/**
 * 通道 1 轻量匿名运行汇总与渔获上报器（纯内存有界 FIFO，绝不落盘）。
 *
 * 设计约束：
 * 1. 仅在 [activate] 之后接收并发送任务汇总；主开关切关调用 [deactivateAndClear] 时，
 *    立即取消在途协程并清空内存队列，杜绝隐私开关关闭后的残留发送；
 * 2. 内存队列硬上限 [maxQueueSize]（默认 20 条），超限自动淘汰最旧记录；
 * 3. 单批 1..=50 条，GZIP 压缩后严格 `<= 256 KiB`（超限自动拆批）；
 * 4. 短超时派生客户端完整继承系统 HTTP 代理；`400/401/403/413` 不重试静默丢弃；`429/5xx`/网络异常静默退避
 *    并最多重试 1 次（`429/503` 遵守受钳位的 `Retry-After` 整数秒），且不接入图像流量/低电/温控门禁，确保高温/低电中断统计不丢失。
 */
internal class RunsTelemetryReporter(
    private val scope: CoroutineScope,
    private val ioDispatcher: CoroutineDispatcher,
    private val transport: suspend (
        url: String,
        headers: Map<String, String>,
        gzipBody: ByteArray,
    ) -> TelemetryHttpResponse,
    private val clientMetaProvider: (ActiveTelemetry) -> ClientMetaDto,
    private val baseUrlOverride: String? = null,
    private val retryDelayMs: Long = DEFAULT_RETRY_DELAY_MS,
    private val maxQueueSize: Int = MAX_QUEUE_SIZE,
) {
    private val lock = Any()
    private val queue = ArrayDeque<RunItemDto>(maxQueueSize.coerceAtLeast(1))
    private var activeTelemetry: ActiveTelemetry? = null
    private var flushJob: Job? = null

    fun activate(telemetry: ActiveTelemetry) {
        synchronized(lock) {
            activeTelemetry = telemetry
        }
    }

    /** 主开关关闭或切换会话时立即取消在途发送并清空内存待传队列（绝不落盘）。 */
    fun deactivateAndClear() {
        val jobToCancel = synchronized(lock) {
            activeTelemetry = null
            queue.clear()
            flushJob.also { flushJob = null }
        }
        jobToCancel?.cancel()
    }

    fun enqueue(item: RunItemDto, triggerFlush: Boolean = true): Boolean {
        val safeItem = item.timingSummary?.let { summary ->
            item.copy(timingSummary = sanitizeTimingSummary(summary))
        } ?: item
        val shouldStart = synchronized(lock) {
            if (activeTelemetry == null) return false
            val limit = maxQueueSize.coerceAtLeast(1)
            while (queue.size >= limit) {
                queue.removeFirst()
            }
            queue.addLast(safeItem)
            triggerFlush && (flushJob == null || flushJob?.isActive != true)
        }
        if (shouldStart) {
            launchFlushLocked()
        }
        return true
    }

    fun flushAsync() {
        val shouldStart = synchronized(lock) {
            activeTelemetry != null && queue.isNotEmpty() && (flushJob == null || flushJob?.isActive != true)
        }
        if (shouldStart) {
            launchFlushLocked()
        }
    }

    internal fun pendingCount(): Int = synchronized(lock) { queue.size }

    internal fun hasActiveFlush(): Boolean = synchronized(lock) { flushJob?.isActive == true }

    private fun launchFlushLocked() {
        val jobToStart = synchronized(lock) {
            if (activeTelemetry == null || queue.isEmpty()) return
            if (flushJob?.isActive == true) return
            scope.launch(ioDispatcher, start = CoroutineStart.LAZY) {
                val self = coroutineContext[Job]
                try {
                    drainLoop()
                } finally {
                    val restart = synchronized(lock) {
                        if (flushJob === self) {
                            flushJob = null
                        }
                        flushJob == null && activeTelemetry != null && queue.isNotEmpty()
                    }
                    if (restart) {
                        launchFlushLocked()
                    }
                }
            }.also { flushJob = it }
        }
        jobToStart.start()
    }

    private suspend fun drainLoop() {
        while (true) {
            val (current, batch) = synchronized(lock) {
                val active = activeTelemetry ?: return
                if (queue.isEmpty()) return
                val count = minOf(queue.size, MAX_BATCH_SIZE)
                val items = ArrayList<RunItemDto>(count)
                repeat(count) { items += queue.removeFirst() }
                active to items
            }

            val endpoint = current.endpoint ?: continue
            val clientMeta = runCatching { clientMetaProvider(current) }.getOrNull() ?: continue
            if (clientMeta.anonId.isBlank() || clientMeta.appVersion.isBlank()) continue

            val chunks = splitBoundedBatches(clientMeta, batch)
            if (chunks.isEmpty()) continue

            val base = (baseUrlOverride ?: endpoint.baseUrl).trimEnd('/')
            if (base.isEmpty()) continue
            val url = "$base$RUNS_PATH"
            val headers = mapOf(
                "X-Ingest-Key" to endpoint.ingestKey,
                "Content-Encoding" to "gzip",
            )

            for (chunk in chunks) {
                if (synchronized(lock) { activeTelemetry == null }) return
                sendChunkWithSingleRetry(url, headers, chunk.gzipBytes, chunk.count)
            }
        }
    }

    private suspend fun sendChunkWithSingleRetry(
        url: String,
        headers: Map<String, String>,
        gzipBytes: ByteArray,
        itemCount: Int,
    ) {
        var attempt = 0
        while (attempt <= MAX_RETRIES) {
            if (synchronized(lock) { activeTelemetry == null }) return
            val response = try {
                transport(url, headers, gzipBytes)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Throwable) {
                if (attempt < MAX_RETRIES && synchronized(lock) { activeTelemetry != null }) {
                    attempt++
                    if (retryDelayMs > 0L) delay(retryDelayMs)
                    continue
                }
                Timber.w(
                    "[telemetry] runs ingest transport error count=%d err=%s",
                    itemCount,
                    e.javaClass.simpleName,
                )
                return
            }

            val statusCode = response.statusCode
            if (statusCode in 200..299) {
                return
            }
            if (statusCode in NON_RETRYABLE_STATUSES) {
                Timber.w(
                    "[telemetry] runs ingest dropped status=%d count=%d",
                    statusCode,
                    itemCount,
                )
                return
            }
            val retryable = statusCode == 429 || statusCode in 500..599
            if (retryable && attempt < MAX_RETRIES && synchronized(lock) { activeTelemetry != null }) {
                attempt++
                val effectiveDelayMs = TelemetryRetryPolicy.resolveRetryDelayMs(
                    statusCode = statusCode,
                    retryAfterHeader = response.retryAfterHeader,
                    fallbackDelayMs = retryDelayMs,
                )
                if (effectiveDelayMs > 0L) delay(effectiveDelayMs)
                continue
            }
            Timber.w(
                "[telemetry] runs ingest gave up status=%d count=%d attempts=%d",
                statusCode,
                itemCount,
                attempt + 1,
            )
            return
        }
    }

    private data class EncodedChunk(
        val gzipBytes: ByteArray,
        val count: Int,
    )

    private fun splitBoundedBatches(
        clientMeta: ClientMetaDto,
        items: List<RunItemDto>,
    ): List<EncodedChunk> {
        val result = ArrayList<EncodedChunk>()
        val pending = ArrayDeque<List<RunItemDto>>()
        pending.addLast(items)
        while (pending.isNotEmpty()) {
            val current = pending.removeFirst()
            if (current.isEmpty()) continue
            val payload = RunsIngestPayloadDto(
                schemaVersion = SCHEMA_VERSION,
                client = clientMeta,
                runs = current,
            )
            val jsonBytes = WIRE_JSON.encodeToString(payload).toByteArray(Charsets.UTF_8)
            val gzipBytes = gzipCompress(jsonBytes)
            if (jsonBytes.size <= MAX_DECOMPRESSED_BYTES && gzipBytes.size <= MAX_COMPRESSED_BYTES) {
                result += EncodedChunk(gzipBytes, current.size)
            } else if (current.size > 1) {
                val mid = current.size / 2
                pending.addFirst(current.subList(mid, current.size))
                pending.addFirst(current.subList(0, mid))
            } else {
                Timber.w(
                    "[telemetry] single run item exceeded payload budget raw=%d gzip=%d",
                    jsonBytes.size,
                    gzipBytes.size,
                )
            }
        }
        return result
    }

    companion object {
        const val SCHEMA_VERSION = 1
        const val MAX_QUEUE_SIZE = 20
        const val MAX_BATCH_SIZE = 50
        const val MAX_COMPRESSED_BYTES = 256 * 1024
        const val MAX_DECOMPRESSED_BYTES = 1024 * 1024
        const val MAX_RETRIES = 1
        const val DEFAULT_RETRY_DELAY_MS = 1_500L
        const val RUNS_PATH = "/ingest/v1/runs"

        private val NON_RETRYABLE_STATUSES = setOf(400, 401, 403, 413)
        private val TASK_CHAR_ALLOWED_RE = Regex("""[^A-Za-z0-9._:/-]""")
        private val VALID_TASK_GROUPS = setOf(
            "game_control",
            "routine",
            "periodic",
            "gathering",
            "crafting",
            "mapping",
            "assist",
            "developer",
            "other",
        )
        private val VALID_OUTCOMES = setOf("completed", "failed", "stopped", "interrupted")
        private val VALID_FISHING_MODES = setOf(
            "coastal",
            "river",
            "inland_lake",
            "bazaar_bridge",
            "pond",
            "six_pond",
            "spot",
            "fixed",
            "assist",
        )
        private const val MAX_FISHING_COUNT = 1_000_000L
        private val VALID_TARGET_QUALITIES = setOf("all", "gold_priority", "gold_only")
        private val VALID_PATROL_STRATEGIES = setOf(
            "white_line",
            "white_line_legacy",
            "water_edge",
            "inner_bank",
            "six_ponds",
        )
        private val VALID_CAST_STRATEGIES = setOf(
            "v034_classic",
            "mobile_refined",
            "center_recheck",
            "flick_cast",
            "v037_fast_precise",
            "v040_adaptive",
            "predictive_flick",
            "adaptive_flick",
            "independent_reticle",
            "six_pond_v040_turbo",
        )
        private val VALID_LINE_MODELS = setOf(
            "v4",
            "v6",
            "v7",
            "cv",
            "v4_fallback_v7",
            "v6_fallback_v7",
        )
        private val VALID_THERMAL_STATUSES = setOf(
            "none",
            "light",
            "moderate",
            "severe",
            "critical",
            "emergency",
            "shutdown",
            "unknown",
        )
        // 兼容历史离线队列中的旧版推理后端遥测值（现役仅产出 auto/cpu）。
        private val VALID_INFERENCE_EPS = setOf("auto", "cpu", "nnapi", "xnnpack", "ncnn")
        private val PRESET_ID_ALLOWED_RE = Regex("""^[A-Za-z0-9._-]{1,64}$""")
        private val FISHING_TASK_NAMES = setOf(
            "petitfixedfishing",
            "petitcoastalfishing",
            "petitriverfishing",
            "petitinlandlakefishing",
            "petitbazaarbridgefishing",
            "petitpondfishing",
            "petitsixpondfishing",
            "petitspotfishing",
            "petitfishingassist",
            "petitautoreel",
            "petitexplorationassist",
            "fixed_fishing",
            "coastal_fishing",
            "river_fishing",
            "inland_lake_fishing",
            "bazaar_bridge_fishing",
            "pond_fishing",
            "six_pond_fishing",
            "spot_fishing",
            "fishing_assist",
            "auto_reel",
        )

        @OptIn(ExperimentalSerializationApi::class)
        internal val WIRE_JSON: Json = AppJson.DefaultEncoded

        fun defaultHttpTransport(
            httpClient: HttpClientHelper,
        ): suspend (String, Map<String, String>, ByteArray) -> TelemetryHttpResponse {
            val shortClient = TelemetryHttpClient.deriveShortTimeoutClient(httpClient.rawClient())
            return { url, headers, gzipBody ->
                TelemetryHttpClient.postBytes(
                    client = shortClient,
                    url = url,
                    bytes = gzipBody,
                    mediaType = HttpClientHelper.JSON_MEDIA_TYPE,
                    headers = headers,
                )
            }
        }

        fun gzipCompress(raw: ByteArray): ByteArray = ByteArrayOutputStream().use { baos ->
            GZIPOutputStream(baos).use { gzip ->
                gzip.write(raw)
            }
            baos.toByteArray()
        }

        /** 构造任务级幂等 run_id（`${executionId}#${index}`，重试追加 `#a${attempt}`，总长 <= 128）。 */
        fun buildTaskRunId(executionId: String, index: Int, attempt: Int): String {
            val safeExec = executionId.trim().ifEmpty { "run" }
            val safeIndex = index.coerceAtLeast(0)
            val suffix = if (attempt > 1) "#$safeIndex#a$attempt" else "#$safeIndex"
            val maxPrefix = (128 - suffix.length).coerceAtLeast(1)
            return "${safeExec.take(maxPrefix)}$suffix"
        }

        /** 清洗 task 名称，保证满足服务端 `^[A-Za-z0-9._:/-]{1,96}$`。 */
        fun sanitizeTaskName(raw: String): String {
            val cleaned = TASK_CHAR_ALLOWED_RE.replace(raw.trim(), "").take(96)
            return cleaned.ifEmpty { "unknown_task" }
        }

        fun normalizeTaskGroup(raw: String): String {
            val lower = raw.trim().lowercase(Locale.ROOT)
            return if (lower in VALID_TASK_GROUPS) lower else "other"
        }

        fun normalizeOutcome(raw: String): String {
            val lower = raw.trim().lowercase(Locale.ROOT)
            return if (lower in VALID_OUTCOMES) lower else "failed"
        }

        fun resolveChannel(appVersion: String, updateChannel: UpdateChannel): String {
            val lower = appVersion.trim().lowercase(Locale.ROOT)
            return when {
                lower.contains("-nightly") -> "nightly"
                lower.contains("-beta") || lower.contains("-rc") || lower.contains("-alpha") ||
                    updateChannel == UpdateChannel.BETA -> "beta"
                else -> "stable"
            }
        }

        fun isFishingTask(taskName: String): Boolean {
            val lower = taskName.trim().lowercase(Locale.ROOT)
            if (lower.isEmpty()) return false
            // 排除格连每日售鱼等非钓鱼售卖类日常任务，避免误挂钓鱼会话统计。
            if (lower == "petitglenselldailyfish" || lower.contains("sell")) return false
            return lower in FISHING_TASK_NAMES || lower.contains("fishing")
        }

        /** 仅规范化白名单内的推理后端标识，非法值或自由文本一律丢弃。 */
        fun normalizeInferenceEp(raw: String?): String? {
            val lower = raw?.trim()?.lowercase(Locale.ROOT)?.takeIf(String::isNotEmpty) ?: return null
            return lower.takeIf { it in VALID_INFERENCE_EPS }
        }

        /** 仅保留匹配的 ASCII 内置预设 ID；含中文、白名单为空或未命中内置白名单的名称一律置空（fail-closed 防隐私泄露）。 */
        fun sanitizePresetName(
            raw: String?,
            knownPresets: Set<String> = emptySet(),
        ): String {
            val trimmed = raw?.trim()?.takeIf(String::isNotEmpty) ?: return ""
            if (!PRESET_ID_ALLOWED_RE.matches(trimmed)) return ""
            if (knownPresets.isEmpty() || trimmed !in knownPresets) return ""
            return trimmed
        }

        fun scrubField(
            raw: String?,
            maxLen: Int,
            dynamicSecrets: Collection<String> = emptyList(),
        ): String? {
            val trimmed = raw?.trim()?.takeIf(String::isNotEmpty) ?: return null
            val scrubbed = TelemetryScrubber.scrubText(trimmed, dynamicSecrets).trim()
            return scrubbed.takeIf(String::isNotEmpty)?.take(maxLen)
        }

        /** 先经 [TelemetryScrubber.scrubText] 脱敏再过滤可打印 ASCII、可选小写化与截断，杜绝敏感文本与非法控制字符外泄。 */
        fun scrubAsciiField(
            raw: String?,
            maxLen: Int,
            lowercase: Boolean = false,
            dynamicSecrets: Collection<String> = emptyList(),
        ): String? {
            val trimmed = raw?.trim()?.takeIf(String::isNotEmpty) ?: return null
            val scrubbed = TelemetryScrubber.scrubText(trimmed, dynamicSecrets)
            val ascii = buildString(scrubbed.length) {
                for (ch in scrubbed) {
                    if (ch in ' '..'~') append(ch)
                }
            }.trim()
            val normalized = if (lowercase) ascii.lowercase(Locale.ROOT) else ascii
            return normalized.takeIf(String::isNotEmpty)?.take(maxLen)
        }

        private fun sanitizeFishingStrategy(
            raw: String?,
            allowed: Set<String>,
            dynamicSecrets: Collection<String>,
        ): String? {
            // 先按原始大小写脱敏，防止大小写敏感的动态密钥绕过匹配，再规范化小写并做低基数白名单收敛。
            val scrubbed = scrubField(raw, 48, dynamicSecrets) ?: return null
            val lower = scrubbed.lowercase(Locale.ROOT)
            return lower.takeIf { it in allowed }
        }

        private fun clampFishingCount(sum: Long): Int =
            sum.coerceIn(0L, MAX_FISHING_COUNT).toInt()

        /** 对可选随行上报的 `timing_summary` 执行白名单枚举 + `UnifiedRedactor` 二次脱敏守卫。 */
        fun sanitizeTimingSummary(
            summary: SafeTelemetryTimingSummary,
            dynamicSecrets: Collection<String> = emptyList(),
        ): SafeTelemetryTimingSummary =
            OpTimingAggregator.sanitizeSafeTelemetrySummary(summary, dynamicSecrets)

        fun buildClientMeta(
            anonId: String,
            appVersion: String,
            buildType: String,
            channel: String,
            hardware: TelemetryHardware.HardwareMeta,
            dynamicSecrets: Collection<String> = emptyList(),
            clientVersion: String? = null,
            resourceVersion: String? = null,
        ): ClientMetaDto = ClientMetaDto(
            anonId = anonId.trim(),
            appVersion = appVersion.trim().take(64).ifEmpty { "0.0.0" },
            clientVersion = clientVersion?.trim()?.take(64)?.ifEmpty { null },
            resourceVersion = resourceVersion?.trim()?.take(64)?.ifEmpty { null },
            buildType = if (buildType.equals("debug", ignoreCase = true)) "debug" else "release",
            channel = when (channel.trim().lowercase(Locale.ROOT)) {
                "beta", "nightly", "stable" -> channel.trim().lowercase(Locale.ROOT)
                else -> "stable"
            },
            osApi = hardware.osApi.coerceAtLeast(0),
            osVersion = hardware.osVersion.trim().take(32),
            abi = hardware.abi.trim().lowercase(Locale.ROOT).take(32).ifEmpty { "unknown" },
            deviceModel = scrubField(hardware.deviceModel, 64, dynamicSecrets) ?: "unknown",
            soc = scrubField(hardware.soc, 64, dynamicSecrets) ?: "unknown",
            cpuCores = hardware.cpuCores.coerceAtLeast(0),
            memoryTotalMb = (hardware.memoryTotalMb ?: 0L).coerceAtLeast(0L),
        )

        /**
         * 将时间窗内匹配到的钓鱼会话归并为匿名 `FishingStatsDto`（严格剥离 `fishCounts`/`radiantFishCounts`/`fishRarityHints`/`parentSessionId`/原始 `sessionId` 与个人文本）。
         * 仅在匹配到有效记录且 mode 命中后端 9 项白名单之一时返回非空对象。
         */
        fun buildFishingStats(
            sessions: List<FishingSessionRecord>,
            dynamicSecrets: Collection<String> = emptyList(),
        ): FishingStatsDto? {
            if (sessions.isEmpty()) return null
            val valid = sessions.filter { it.mode.trim().lowercase(Locale.ROOT) in VALID_FISHING_MODES }
            if (valid.isEmpty()) return null
            val mode = valid.last().mode.trim().lowercase(Locale.ROOT)
            val rawInterrupt = valid.lastOrNull { !it.interruptReason.isNullOrBlank() }?.interruptReason
            val rawTargetQuality = valid.lastOrNull { !it.targetQuality.isNullOrBlank() }?.targetQuality
            val rawPatrolStrategy = valid.lastOrNull { !it.patrolStrategy.isNullOrBlank() }?.patrolStrategy
            val rawCastStrategy = valid.lastOrNull { !it.castStrategy.isNullOrBlank() }?.castStrategy
            val rawLineModel = valid.lastOrNull { !it.lineModel.isNullOrBlank() }?.lineModel
            return FishingStatsDto(
                mode = mode,
                durationSecs = valid.sumOf { it.durationSecs.coerceAtLeast(0L) },
                casts = valid.sumOf { it.casts.coerceAtLeast(0) },
                catches = valid.sumOf { it.catches.coerceAtLeast(0) },
                goldCatches = valid.sumOf { it.goldRarityCatches.coerceAtLeast(0) },
                purpleCatches = valid.sumOf { it.purpleRarityCatches.coerceAtLeast(0) },
                normalCatches = valid.sumOf { it.normalRarityCatches.coerceAtLeast(0) },
                radiantCatches = valid.sumOf { it.radiantCatches.coerceAtLeast(0) },
                goldShadowCatches = valid.sumOf { it.goldShadowCatches.coerceAtLeast(0) },
                newCatches = valid.sumOf { it.newCatches.coerceAtLeast(0) },
                eats = valid.sumOf { it.eats.coerceAtLeast(0) },
                escaped = valid.sumOf { it.escaped.coerceAtLeast(0) },
                timeouts = valid.sumOf { it.timeouts.coerceAtLeast(0) },
                biteTimeouts = clampFishingCount(valid.sumOf { it.biteTimeouts.coerceAtLeast(0).toLong() }),
                reelTimeouts = clampFishingCount(valid.sumOf { it.reelTimeouts.coerceAtLeast(0).toLong() }),
                unknownRarityCatches = clampFishingCount(valid.sumOf { it.unknownRarityCatches.coerceAtLeast(0).toLong() }),
                unidentifiedCatches = clampFishingCount(valid.sumOf { it.unidentifiedCatches.coerceAtLeast(0).toLong() }),
                rolloverSplit = valid.any { it.rolloverSplit },
                targetQuality = sanitizeFishingStrategy(rawTargetQuality, VALID_TARGET_QUALITIES, dynamicSecrets),
                patrolStrategy = sanitizeFishingStrategy(rawPatrolStrategy, VALID_PATROL_STRATEGIES, dynamicSecrets),
                castStrategy = sanitizeFishingStrategy(rawCastStrategy, VALID_CAST_STRATEGIES, dynamicSecrets),
                lineModel = sanitizeFishingStrategy(rawLineModel, VALID_LINE_MODELS, dynamicSecrets),
                redEvents = valid.sumOf { it.redEvents.coerceAtLeast(0) },
                interruptReason = scrubField(rawInterrupt, 64, dynamicSecrets),
            )
        }

        /**
         * 将本轮已缓存的 [DisplayDiagnosticsSnapshot] 与 AIDL #132 [InputRecoveryDiagnosticsSnapshot] 装配为
         * 15 字段匿名 `DisplayHealthDto`；无任何快照时返回 `null`（整键省略，绝不伪造默认值）。
         * 严格排除 `remoteUid`/`displayGroupId`/`executionId`/绝对 `displayGeneration`/`actualDisplaySize`/
         * 进程级 `touchShellFallbackCount`/`blockingReasons`/`telemetryUnknownReasons`。
         */
        fun buildDisplayHealth(
            raw: DisplayHealthRawSnapshot?,
            dynamicSecrets: Collection<String> = emptyList(),
        ): DisplayHealthDto? {
            if (raw == null) return null
            val display = raw.display
            val recovery = raw.inputRecovery
            if (display == null && recovery == null) return null

            // 优先从同一份快照取成对的 (prev, new) 计算非负增量，防止两次异步 IPC 混用不同轮次的代次，且绝不泄露绝对 displayGeneration。
            val displayGenPair = display?.let { d ->
                val prev = d.l4PrevDisplayGeneration?.takeIf { it > 0L }
                val next = d.l4NewDisplayGeneration?.takeIf { it > 0L }
                if (prev != null && next != null) prev to next else null
            }
            val recoveryGenPair = recovery?.let { r ->
                val prev = r.l4PrevDisplayGeneration.takeIf { it > 0L }
                val next = r.l4NewDisplayGeneration.takeIf { it > 0L }
                if (prev != null && next != null) prev to next else null
            }
            val genPair = displayGenPair ?: recoveryGenPair
            val vdGenerationDelta = if (genPair != null) {
                (genPair.second - genPair.first).coerceIn(0L, 1_000L).toInt()
            } else {
                0
            }

            val rawFirstFrameMs = display?.lastAppStartFirstFrameMs?.takeIf { it > 0L }
                ?: recovery?.lastAppStartFirstFrameMs?.takeIf { it > 0L }
            val appStartFirstFrameMs = rawFirstFrameMs?.coerceIn(1L, 120_000L)?.toInt()

            val runFallbackCount = (display?.runTouchShellFallbackCount ?: 0L)
                .coerceIn(0L, 100_000L)
                .toInt()
            val runFallbackSuccessCount = (display?.runTouchShellFallbackSuccessCount ?: 0L)
                .coerceIn(0L, runFallbackCount.toLong())
                .toInt()

            val rawL1ToL3LastResult = display?.l1ToL3LastResult?.takeIf(String::isNotBlank)
                ?: recovery?.l1ToL3LastResult
            val rawL4LastReason = display?.l4LastReason?.takeIf(String::isNotBlank)
                ?: recovery?.l4LastReason
            val rawAppStartOutcome = display?.lastAppStartOutcome?.takeIf(String::isNotBlank)
                ?: recovery?.lastAppStartOutcome

            return DisplayHealthDto(
                creationPath = scrubAsciiField(display?.creationPath, 32, lowercase = true, dynamicSecrets = dynamicSecrets),
                touchBackend = scrubAsciiField(display?.touchBackend, 32, lowercase = true, dynamicSecrets = dynamicSecrets),
                l1ToL3LastResult = scrubAsciiField(rawL1ToL3LastResult, 64, lowercase = false, dynamicSecrets = dynamicSecrets),
                l1ToL3CircuitBroken = (display?.l1ToL3CircuitBroken ?: recovery?.l1ToL3CircuitBroken) == true,
                l1ToL3RecoveryCount = (recovery?.l1ToL3RecoveryCount ?: 0L).coerceIn(0L, 10_000L).toInt(),
                l4TriggerCount = (display?.l4TriggerCount ?: recovery?.l4TriggerCount ?: 0L).coerceIn(0L, 1_000L).toInt(),
                l4LastReason = scrubAsciiField(rawL4LastReason, 64, lowercase = false, dynamicSecrets = dynamicSecrets),
                l4RecreatedVd = (display?.l4RecreatedVd ?: recovery?.l4RecreatedVd) == true,
                vdGenerationDelta = vdGenerationDelta,
                appStartFirstFrameMs = appStartFirstFrameMs,
                appStartOutcome = scrubAsciiField(rawAppStartOutcome, 64, lowercase = false, dynamicSecrets = dynamicSecrets),
                runTouchShellFallbackCount = runFallbackCount,
                runTouchShellFallbackSuccessCount = runFallbackSuccessCount,
                touchSecurityExceptionCount = (display?.touchSecurityExceptionCount ?: 0L).coerceIn(0L, 10_000L).toInt(),
                readyForBusinessInput = display?.readyForBusinessInput,
            )
        }

        /**
         * 将 [DeviceRuntimeMetricsSnapshot] 装配为 5 字段匿名 `DeviceHealthDto`（严格排除 `availMemMb` 等高基数/私密字段）；
         * 5 项全为空时返回 `null`（省略整个 `device_health` 键，绝不伪造默认值）。
         */
        fun buildDeviceHealth(
            snapshot: DeviceRuntimeMetricsSnapshot?,
            dynamicSecrets: Collection<String> = emptyList(),
        ): DeviceHealthDto? {
            if (snapshot == null) return null
            val thermalStatus = scrubField(snapshot.thermalStatus, 32, dynamicSecrets)
                ?.lowercase(Locale.ROOT)
                ?.let { normalized -> if (normalized in VALID_THERMAL_STATUSES) normalized else "unknown" }
            val batteryTempC = snapshot.batteryTempC
                ?.takeIf { it.isFinite() }
                ?.coerceIn(-10f, 90f)
            val batteryPct = snapshot.batteryPct?.coerceIn(0, 100)
            val charging = snapshot.charging
            val lowMemory = snapshot.lowMemory
            if (thermalStatus == null && batteryTempC == null && batteryPct == null && charging == null && lowMemory == null) {
                return null
            }
            return DeviceHealthDto(
                thermalStatus = thermalStatus,
                batteryTempC = batteryTempC,
                batteryPct = batteryPct,
                charging = charging,
                lowMemory = lowMemory,
            )
        }
    }
}
