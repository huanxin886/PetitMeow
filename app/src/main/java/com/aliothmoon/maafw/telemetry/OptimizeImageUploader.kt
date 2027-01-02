package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.runner.RuntimeShotCategory
import com.aliothmoon.maafw.util.HttpClientHelper
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.logging.UnifiedRedactor
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.CoroutineStart
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.buildJsonObject
import okhttp3.MediaType.Companion.toMediaType
import timber.log.Timber

/**
 * 通道 3 单张涂黑优化图连续直传项（对齐 `POST /ingest/v1/optimize-images` 协议）。
 */
internal data class OptimizeImageItem(
    val runId: String,
    val category: String,
    val stage: String = "",
    val tag: String = "",
    val contentType: String = DatasetCaptureStore.CONTENT_TYPE_JPEG,
    val imageBytes: ByteArray,
    val sha256: String = sha256Hex(imageBytes),
    val uidMasked: Boolean = true,
    val metaJson: String? = null,
) {
    override fun equals(other: Any?): Boolean {
        if (this === other) return true
        if (other !is OptimizeImageItem) return false
        return runId == other.runId &&
            category == other.category &&
            stage == other.stage &&
            tag == other.tag &&
            contentType == other.contentType &&
            imageBytes.contentEquals(other.imageBytes) &&
            sha256 == other.sha256 &&
            uidMasked == other.uidMasked &&
            metaJson == other.metaJson
    }

    override fun hashCode(): Int {
        var result = runId.hashCode()
        result = 31 * result + category.hashCode()
        result = 31 * result + stage.hashCode()
        result = 31 * result + tag.hashCode()
        result = 31 * result + contentType.hashCode()
        result = 31 * result + imageBytes.contentHashCode()
        result = 31 * result + sha256.hashCode()
        result = 31 * result + uidMasked.hashCode()
        result = 31 * result + (metaJson?.hashCode() ?: 0)
        return result
    }
}

/**
 * 通道 3 轻量连续单图直传器（`POST /ingest/v1/optimize-images`，纯内存有界 FIFO，绝不打包大 ZIP）。
 *
 * 设计约束（对齐 `PetitMeow-telemetry/docs/PROTOCOL.md` §2.3 与后端 `ingest_optimize_images` 限流桶）：
 * 1. **严格双重门控**：仅在 `activate(active)` 且 `active.attachMaskedScreenshot && active.endpoint != null`
 *    时接收与发送；任一开关关闭调用 [deactivateAndClear] 后，立即递增同意代次、取消在途 OkHttp `Call`
 *    与发送协程并清空内存队列及去重表；
 * 2. **有界内存预算**：队列硬上限 [maxQueueFrames]（默认 `<= 24` 帧）与总字节上限 [maxQueueBytes]
 *    （默认 `<= 2 MiB`），超限自动丢弃最旧帧；单张图严格 `<= maxImageBytes`（默认 `<= 512 KiB`）；
 * 3. **白名单与脱敏头校验**：仅放行 13 类白名单（与 [RuntimeShotCategory] 单一真源严格对齐：
 *    `stuck|fishing|fish|cast|turnaround|pier_bypass|white_line|inland_seg|coastal_seg|beachcombing|woodcut|backpack|hud`）
 *    与 `uidMasked == true`；所有可选文本头先经 [TelemetryScrubber.scrubText] 脱敏并清洗为安全 ASCII，
 *    可选结构化采样元信息 `X-Sample-Meta` 经 [sanitizeMetaJsonHeader] 脱敏并转义为紧凑纯 ASCII JSON（`<= 1024 B`）；
 * 4. **平滑节流与有界容错**：按 `sha256` 客户端近期去重，最小发送间隔 [minSendIntervalMs]（默认 1.5s，
 *    避开后端 `0.8 req/s` 令牌桶）；短超时派生客户端复用系统 HTTP 代理；`202/2xx` 成功，`400/401/403/413`
 *    不重试，`429/5xx`/网络异常最多重试 1 次（`429/503` 遵守受钳位的 `Retry-After` 整数秒）后退避丢弃；
 * 5. **零轮询网络与电源门禁**：每次发送前评估 [uploadGate]，在蜂窝/计量/低电未充/高温下零空转暂停，
 *    等待后续 `enqueue()`/`flushAsync()` 自动恢复，队列仍受 24 帧 / 2 MiB FIFO 封顶且撤回秒清。
 */
internal class OptimizeImageUploader(
    private val scope: CoroutineScope,
    private val ioDispatcher: CoroutineDispatcher,
    private val transport: suspend (
        url: String,
        contentType: String,
        headers: Map<String, String>,
        body: ByteArray,
    ) -> TelemetryHttpResponse,
    private val anonIdProvider: () -> String,
    private val secretsProvider: () -> Collection<String> = { emptyList() },
    private val baseUrlOverride: String? = null,
    private val minSendIntervalMs: Long = DEFAULT_MIN_SEND_INTERVAL_MS,
    private val retryDelayMs: Long = DEFAULT_RETRY_DELAY_MS,
    private val maxQueueFrames: Int = MAX_QUEUE_FRAMES,
    private val maxQueueBytes: Int = MAX_QUEUE_BYTES,
    private val maxImageBytes: Int = MAX_IMAGE_BYTES,
    private val clock: () -> Long = System::currentTimeMillis,
    private val onFrameAccepted: (OptimizeImageItem) -> Unit = {},
    private val uploadGate: OptimizeUploadGate = OptimizeUploadGate.ALLOW_ALL,
) {
    private val lock = Any()
    private val queue = ArrayDeque<OptimizeImageItem>(maxQueueFrames.coerceAtLeast(1))
    private val recentHashes = LinkedHashSet<String>()
    private var queuedBytes: Int = 0
    private var activeTelemetry: ActiveTelemetry? = null
    private var generation: Long = 0L
    private var drainJob: Job? = null
    private var lastSendAtMs: Long = 0L

    fun activate(telemetry: ActiveTelemetry) {
        if (!telemetry.attachMaskedScreenshot || telemetry.endpoint == null) {
            deactivateAndClear()
            return
        }
        synchronized(lock) {
            val prev = activeTelemetry
            if (prev == null || prev.dsn != telemetry.dsn || !prev.attachMaskedScreenshot) {
                generation++
            }
            activeTelemetry = telemetry
        }
    }

    /** 任一遥测开关关闭或切换接收端时立即取消在途 OkHttp `Call` 与发送协程，并清空队列与去重表。 */
    fun deactivateAndClear() {
        val jobToCancel = synchronized(lock) {
            generation++
            activeTelemetry = null
            queue.clear()
            queuedBytes = 0
            recentHashes.clear()
            lastSendAtMs = 0L
            drainJob.also { drainJob = null }
        }
        jobToCancel?.cancel()
    }

    fun enqueue(frame: DatasetCaptureStore.CapturedFrame, triggerFlush: Boolean = true): Boolean =
        enqueue(
            OptimizeImageItem(
                runId = frame.runId,
                category = frame.category,
                stage = frame.stage,
                tag = frame.tag,
                contentType = frame.contentType,
                imageBytes = frame.imageBytes,
                sha256 = frame.sha256,
                uidMasked = true,
                metaJson = frame.meta?.toString(),
            ),
            triggerFlush = triggerFlush,
        )

    fun enqueue(item: OptimizeImageItem, triggerFlush: Boolean = true): Boolean {
        if (!item.uidMasked) return false
        val normalizedCategory = item.category.trim().lowercase(Locale.ROOT)
        if (normalizedCategory !in VALID_CATEGORIES) return false
        val normalizedContentType = item.contentType.trim().lowercase(Locale.ROOT)
        if (normalizedContentType !in VALID_CONTENT_TYPES) return false
        val sizeCap = minOf(maxImageBytes, maxQueueBytes).coerceAtLeast(1)
        if (item.imageBytes.isEmpty() || item.imageBytes.size > sizeCap) return false

        val hash = item.sha256.trim().lowercase(Locale.ROOT)
            .ifEmpty { sha256Hex(item.imageBytes) }
        val normalizedItem = item.copy(
            category = normalizedCategory,
            contentType = normalizedContentType,
            sha256 = hash,
        )

        val shouldStart = synchronized(lock) {
            val current = activeTelemetry
            if (current == null || !current.attachMaskedScreenshot || current.endpoint == null) {
                return false
            }
            if (hash in recentHashes) {
                return false
            }
            val frameLimit = maxQueueFrames.coerceAtLeast(1)
            val bytesLimit = maxQueueBytes.coerceAtLeast(1)
            while (queue.isNotEmpty() && (queue.size >= frameLimit || queuedBytes + normalizedItem.imageBytes.size > bytesLimit)) {
                val dropped = queue.removeFirst()
                queuedBytes = (queuedBytes - dropped.imageBytes.size).coerceAtLeast(0)
            }
            queue.addLast(normalizedItem)
            queuedBytes += normalizedItem.imageBytes.size
            rememberHashLocked(hash)
            triggerFlush && drainJob?.isActive != true
        }
        if (shouldStart) {
            launchDrainLocked()
        }
        return true
    }

    fun flushAsync() {
        val shouldStart = synchronized(lock) {
            val current = activeTelemetry
            current != null &&
                current.attachMaskedScreenshot &&
                queue.isNotEmpty() &&
                drainJob?.isActive != true
        }
        if (shouldStart) {
            launchDrainLocked()
        }
    }

    internal fun pendingCount(): Int = synchronized(lock) { queue.size }

    internal fun pendingBytes(): Int = synchronized(lock) { queuedBytes }

    internal fun hasActiveUpload(): Boolean = synchronized(lock) { drainJob?.isActive == true }

    private fun rememberHashLocked(hash: String) {
        recentHashes.add(hash)
        while (recentHashes.size > MAX_RECENT_HASHES) {
            val oldest = recentHashes.iterator().next()
            recentHashes.remove(oldest)
        }
    }

    private fun launchDrainLocked() {
        val jobToStart = synchronized(lock) {
            val current = activeTelemetry
            if (current == null || !current.attachMaskedScreenshot || queue.isEmpty()) return
            if (drainJob?.isActive == true) return
            scope.launch(ioDispatcher, start = CoroutineStart.LAZY) {
                val self = coroutineContext[Job]
                var pausedByGate = false
                try {
                    pausedByGate = drainLoop()
                } finally {
                    val restart = synchronized(lock) {
                        if (drainJob === self) {
                            drainJob = null
                        }
                        val act = activeTelemetry
                        // 门禁主动暂停时严禁在 finally 中重启，避免队列非空触发 100% CPU 紧循环空转
                        !pausedByGate &&
                            drainJob == null &&
                            act != null &&
                            act.attachMaskedScreenshot &&
                            queue.isNotEmpty()
                    }
                    if (restart) {
                        launchDrainLocked()
                    }
                }
            }.also { drainJob = it }
        }
        jobToStart.start()
    }

    /** 返回 `true` 表示因网络/电量/温控门禁主动暂停，交由后续 `enqueue()`/`flushAsync()` 零轮询自恢复。 */
    private suspend fun drainLoop(): Boolean {
        while (true) {
            val hasWork = synchronized(lock) {
                val current = activeTelemetry?.takeIf { it.attachMaskedScreenshot && it.endpoint != null }
                current != null && queue.isNotEmpty()
            }
            if (!hasWork) return false

            val decision = try {
                uploadGate.evaluate()
            } catch (e: CancellationException) {
                throw e
            } catch (e: Throwable) {
                Timber.w(e, "[telemetry] optimize-image upload gate evaluation failed; pausing")
                UploadGateDecision.pause(UploadGatePauseReason.OFFLINE)
            }
            if (!decision.allowed) {
                Timber.d(
                    "[telemetry] optimize-image upload paused by gate reason=%s pending=%d",
                    decision.reason?.wireReason ?: "unknown",
                    pendingCount(),
                )
                return true
            }

            val popped = synchronized(lock) {
                val current = activeTelemetry?.takeIf { it.attachMaskedScreenshot && it.endpoint != null } ?: return false
                if (queue.isEmpty()) return false
                val next = queue.removeFirst()
                queuedBytes = (queuedBytes - next.imageBytes.size).coerceAtLeast(0)
                PoppedItem(
                    telemetry = current,
                    generation = generation,
                    item = next,
                    lastSendAtMs = lastSendAtMs,
                )
            }

            if (minSendIntervalMs > 0L && popped.lastSendAtMs > 0L) {
                val elapsed = (clock() - popped.lastSendAtMs).coerceAtLeast(0L)
                val waitMs = minSendIntervalMs - elapsed
                if (waitMs > 0L) {
                    delay(waitMs)
                }
            }
            if (!isGenerationStillAuthorized(popped.generation)) return false

            val endpoint = popped.telemetry.endpoint ?: continue
            val base = (baseUrlOverride ?: endpoint.baseUrl).trimEnd('/')
            if (base.isEmpty()) continue
            val url = "$base$OPTIMIZE_IMAGE_PATH"

            val secrets = runCatching { secretsProvider() }.getOrDefault(emptyList())
            val anonId = runCatching { anonIdProvider() }.getOrDefault("")
            val headers = buildHeaders(
                ingestKey = endpoint.ingestKey,
                appVersion = popped.telemetry.appVersion,
                anonId = anonId,
                item = popped.item,
                dynamicSecrets = secrets,
            )

            sendWithSingleRetry(
                url = url,
                headers = headers,
                item = popped.item,
                expectedGeneration = popped.generation,
            )
        }
    }

    private suspend fun sendWithSingleRetry(
        url: String,
        headers: Map<String, String>,
        item: OptimizeImageItem,
        expectedGeneration: Long,
    ) {
        var attempt = 0
        while (attempt <= MAX_RETRIES) {
            if (!isGenerationStillAuthorized(expectedGeneration)) return
            val response = try {
                transport(url, item.contentType, headers, item.imageBytes)
            } catch (e: CancellationException) {
                throw e
            } catch (e: Throwable) {
                if (attempt < MAX_RETRIES && isGenerationStillAuthorized(expectedGeneration)) {
                    attempt++
                    if (retryDelayMs > 0L) delay(retryDelayMs)
                    continue
                }
                Timber.w(
                    "[telemetry] optimize-image transport error category=%s bytes=%d err=%s",
                    item.category,
                    item.imageBytes.size,
                    e.javaClass.simpleName,
                )
                return
            }

            synchronized(lock) {
                if (generation == expectedGeneration) {
                    lastSendAtMs = clock()
                }
            }

            val statusCode = response.statusCode
            if (statusCode in 200..299) {
                runCatching { onFrameAccepted(item) }
                return
            }
            if (statusCode in NON_RETRYABLE_STATUSES) {
                Timber.w(
                    "[telemetry] optimize-image dropped status=%d category=%s bytes=%d",
                    statusCode,
                    item.category,
                    item.imageBytes.size,
                )
                return
            }
            val retryable = statusCode == 429 || statusCode in 500..599
            if (retryable && attempt < MAX_RETRIES && isGenerationStillAuthorized(expectedGeneration)) {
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
                "[telemetry] optimize-image gave up status=%d category=%s attempts=%d",
                statusCode,
                item.category,
                attempt + 1,
            )
            return
        }
    }

    private fun isGenerationStillAuthorized(expectedGeneration: Long): Boolean =
        synchronized(lock) {
            generation == expectedGeneration && activeTelemetry?.attachMaskedScreenshot == true
        }

    private data class PoppedItem(
        val telemetry: ActiveTelemetry,
        val generation: Long,
        val item: OptimizeImageItem,
        val lastSendAtMs: Long,
    )

    companion object {
        const val OPTIMIZE_IMAGE_PATH = "/ingest/v1/optimize-images"
        const val MAX_QUEUE_FRAMES = 24
        const val MAX_QUEUE_BYTES = 2 * 1024 * 1024
        const val MAX_IMAGE_BYTES = DatasetCaptureStore.BACKEND_MAX_FRAME_BYTES
        const val MAX_META_HEADER_BYTES = 1024
        const val MAX_RECENT_HASHES = 128
        const val MAX_RETRIES = 1
        const val DEFAULT_MIN_SEND_INTERVAL_MS = 1_500L
        const val DEFAULT_RETRY_DELAY_MS = 2_000L

        /** 与 [RuntimeShotCategory] 保持单一真源对齐的 13 类运行期图像采集白名单。 */
        val VALID_CATEGORIES: Set<String> = RuntimeShotCategory.entries
            .mapTo(LinkedHashSet(RuntimeShotCategory.entries.size)) { it.wireName }

        val VALID_CONTENT_TYPES: Set<String> = setOf(
            "image/jpeg",
            "image/webp",
            "image/png",
        )

        private val NON_RETRYABLE_STATUSES = setOf(400, 401, 403, 413)
        private val META_JSON = AppJson.Lenient

        /** 超长元信息安全裁剪时优先保留的高价值训练/诊断字段（按重要度排序）。 */
        private val PRIORITY_META_KEYS: List<String> = listOf(
            "model",
            "variant",
            "model_stem",
            "ep",
            "reason",
            "trigger",
            "sub_source",
            "entropy",
            "low_conf_ratio",
            "fg_ratio",
            "box_count",
            "borderline_count",
            "max_conf",
            "min_borderline_conf",
            "conf",
            "margin",
            "label",
            "ms",
            "crop_x",
            "crop_y",
            "crop_w",
            "crop_h",
        )

        fun defaultHttpTransport(
            httpClient: HttpClientHelper,
        ): suspend (String, String, Map<String, String>, ByteArray) -> TelemetryHttpResponse {
            val shortClient = TelemetryHttpClient.deriveShortTimeoutClient(httpClient.rawClient())
            return { url, contentType, headers, body ->
                TelemetryHttpClient.postBytes(
                    client = shortClient,
                    url = url,
                    bytes = body,
                    mediaType = contentType.toMediaType(),
                    headers = headers,
                )
            }
        }

        /** 对可选文本请求头先经 [TelemetryScrubber.scrubText]（底层 [UnifiedRedactor]）脱敏并将地址占位符压缩为 `[ip]`，再过滤为纯安全可打印 ASCII，杜绝 OkHttp 校验异常或敏感泄漏。 */
        internal fun sanitizeHeaderValue(
            raw: String?,
            maxLen: Int,
            dynamicSecrets: Collection<String> = emptyList(),
        ): String? {
            val trimmed = raw?.trim()?.takeIf(String::isNotEmpty) ?: return null
            val scrubbed = TelemetryScrubber.scrubText(trimmed, dynamicSecrets)
                .replace(UnifiedRedactor.REDACTED_ADDRESS, "[ip]")
            val ascii = buildString(scrubbed.length) {
                for (ch in scrubbed) {
                    if (ch in ' '..'~') append(ch)
                }
            }.trim()
            return ascii.takeIf(String::isNotEmpty)?.take(maxLen)
        }

        /**
         * 净化并序列化 `X-Sample-Meta` 请求头：
         * 1. 仅接受顶层合法 JSON 对象（非 JSON 对象、空串或空对象均返回 `null`）；
         * 2. 经 [DatasetCaptureStore.scrubJsonElement] 递归剥离敏感键、IP 与动态密钥；
         * 3. 序列化为紧凑纯 ASCII JSON（将非可打印 ASCII 字符按 `\uXXXX` 转义，避免破坏 JSON 结构与触发 OkHttp 非 ASCII 校验异常）；
         * 4. 若超过 [maxLen] 字节，按高价值核心键顺序安全收敛；仍无法在 [maxLen] 内构成合法 JSON 对象时直接跳过该头，绝不截断发出畸形 JSON。
         */
        internal fun sanitizeMetaJsonHeader(
            raw: String?,
            maxLen: Int = MAX_META_HEADER_BYTES,
            dynamicSecrets: Collection<String> = emptyList(),
        ): String? {
            if (maxLen <= 0) return null
            val trimmed = raw?.trim()?.takeIf(String::isNotEmpty) ?: return null
            val parsed = runCatching { META_JSON.parseToJsonElement(trimmed) }.getOrNull() as? JsonObject
                ?: return null
            val scrubbed = DatasetCaptureStore.scrubJsonElement(parsed, dynamicSecrets) as? JsonObject
                ?: return null
            if (scrubbed.isEmpty()) return null

            val fullAscii = encodeCompactAsciiJson(scrubbed)
            if (fullAscii.length <= maxLen) return fullAscii

            val presentPriorityKeys = PRIORITY_META_KEYS.filter { it in scrubbed }
            if (presentPriorityKeys.isEmpty()) return null

            val priorityObj = buildJsonObject {
                for (key in presentPriorityKeys) {
                    scrubbed[key]?.let { put(key, it) }
                }
            }
            val priorityAscii = encodeCompactAsciiJson(priorityObj)
            if (priorityAscii.length <= maxLen) return priorityAscii

            // 核心键全集仍超限时，按优先序贪心保留能放进 maxLen 内的核心键，绝不发出截断畸形 JSON
            val kept = LinkedHashMap<String, JsonElement>(presentPriorityKeys.size)
            var bestAscii: String? = null
            for (key in presentPriorityKeys) {
                val value = scrubbed[key] ?: continue
                kept[key] = value
                val candidate = encodeCompactAsciiJson(JsonObject(kept))
                if (candidate.length <= maxLen) {
                    bestAscii = candidate
                } else {
                    kept.remove(key)
                }
            }
            return bestAscii
        }

        private fun encodeCompactAsciiJson(obj: JsonObject): String {
            val compact = obj.toString()
            return buildString(compact.length) {
                for (ch in compact) {
                    val code = ch.code
                    if (code in 0x20..0x7E) {
                        append(ch)
                    } else {
                        append("\\u")
                        val hex = code.toString(16)
                        repeat(4 - hex.length) { append('0') }
                        append(hex)
                    }
                }
            }
        }

        internal fun buildHeaders(
            ingestKey: String,
            appVersion: String,
            anonId: String,
            item: OptimizeImageItem,
            dynamicSecrets: Collection<String> = emptyList(),
        ): Map<String, String> = buildMap {
            put("X-Ingest-Key", ingestKey.trim())
            put("X-Uid-Masked", "true")
            put("X-Sample-Category", item.category)
            sanitizeHeaderValue(item.runId, 96, dynamicSecrets)?.let { put("X-Run-Id", it) }
            sanitizeHeaderValue(appVersion, 64, dynamicSecrets)?.let { put("X-App-Version", it) }
            sanitizeHeaderValue(anonId, 128, dynamicSecrets)?.let { put("X-Client-Anon-Id", it) }
            sanitizeHeaderValue(item.stage, 64, dynamicSecrets)?.let { put("X-Sample-Stage", it) }
            sanitizeHeaderValue(item.tag, 64, dynamicSecrets)?.let { put("X-Sample-Tag", it) }
            sanitizeMetaJsonHeader(item.metaJson, MAX_META_HEADER_BYTES, dynamicSecrets)?.let {
                put("X-Sample-Meta", it)
            }
        }
    }
}
