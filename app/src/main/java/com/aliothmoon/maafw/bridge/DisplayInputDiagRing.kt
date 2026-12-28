package com.aliothmoon.maafw.bridge

import android.os.SystemClock
import java.time.Instant

/**
 * 单条虚拟屏触控/帧恢复运行期诊断事件（不可变扁平结构，热路径零 JSON 序列化分配）。
 * 严禁携带明文 UID、文件路径、凭据或非 ASCII 字符串。
 */
data class DisplayInputDiagEvent(
    val seq: Long,
    val utcMs: Long,
    val monoMs: Long,
    val source: String,
    val event: String,
    val displayId: Int,
    val action: String? = null,
    val contact: Int = DisplayInputDiagRing.NO_CONTACT,
    val x: Int = DisplayInputDiagRing.NO_COORD,
    val y: Int = DisplayInputDiagRing.NO_COORD,
    val failureKind: String? = null,
    val reason: String? = null,
    val backend: String? = null,
    val consecutive: Int = DisplayInputDiagRing.NO_METRIC,
    val status: String? = null,
    val errorCode: String? = null,
    val recoveryAction: String? = null,
    val recoveryResult: String? = null,
    val frameId: Long = DisplayInputDiagRing.NO_FRAME_ID,
    val recoveryAttempts: Int = DisplayInputDiagRing.NO_METRIC,
    val recoveryBudget: Int = DisplayInputDiagRing.NO_METRIC,
) {
    /** 渲染为单行纯 ASCII JSONL 记录（仅在诊断导出时调用，避免热路径分配）。 */
    fun toJsonLine(): String {
        val sb = StringBuilder(192)
        sb.append('{')
        appendLongField(sb, "seq", seq, first = true)
        appendStringField(sb, "utc", Instant.ofEpochMilli(utcMs).toString())
        appendLongField(sb, "monoMs", monoMs)
        appendStringField(sb, "src", source)
        appendStringField(sb, "event", event)
        appendIntField(sb, "displayId", displayId)
        action?.let { appendStringField(sb, "action", it) }
        if (contact != DisplayInputDiagRing.NO_CONTACT) {
            appendIntField(sb, "contact", contact)
        }
        if (x != DisplayInputDiagRing.NO_COORD && y != DisplayInputDiagRing.NO_COORD) {
            appendIntField(sb, "x", x)
            appendIntField(sb, "y", y)
        }
        failureKind?.let { appendStringField(sb, "failureKind", it) }
        reason?.let { appendStringField(sb, "reason", it) }
        backend?.let { appendStringField(sb, "backend", it) }
        if (consecutive != DisplayInputDiagRing.NO_METRIC) {
            appendIntField(sb, "consecutive", consecutive)
        }
        status?.let { appendStringField(sb, "status", it) }
        errorCode?.let { appendStringField(sb, "errorCode", it) }
        recoveryAction?.let { appendStringField(sb, "recoveryAction", it) }
        recoveryResult?.let { appendStringField(sb, "recoveryResult", it) }
        if (frameId != DisplayInputDiagRing.NO_FRAME_ID) {
            appendLongField(sb, "frameId", frameId)
        }
        if (recoveryAttempts != DisplayInputDiagRing.NO_METRIC) {
            appendIntField(sb, "recoveryAttempts", recoveryAttempts)
        }
        if (recoveryBudget != DisplayInputDiagRing.NO_METRIC) {
            appendIntField(sb, "recoveryBudget", recoveryBudget)
        }
        sb.append('}')
        return sb.toString()
    }

    private companion object {
        fun appendIntField(sb: StringBuilder, key: String, value: Int, first: Boolean = false) {
            if (!first) sb.append(',')
            sb.append('"').append(key).append("\":").append(value)
        }

        fun appendLongField(sb: StringBuilder, key: String, value: Long, first: Boolean = false) {
            if (!first) sb.append(',')
            sb.append('"').append(key).append("\":").append(value)
        }

        fun appendStringField(sb: StringBuilder, key: String, raw: String, first: Boolean = false) {
            if (!first) sb.append(',')
            sb.append('"').append(key).append("\":\"")
            for (i in 0 until raw.length) {
                when (val ch = raw[i]) {
                    '"' -> sb.append("\\\"")
                    '\\' -> sb.append("\\\\")
                    '\n', '\r', '\t' -> sb.append(' ')
                    else -> {
                        if (ch.code in 0x20..0x7E) {
                            sb.append(ch)
                        } else {
                            sb.append('?')
                        }
                    }
                }
            }
            sb.append('"')
        }
    }
}

/**
 * 线程安全、定长 O(1) 覆盖最旧项的内存环形事件缓冲区：
 * - 固定底层数组容量（默认 200 条），写入 O(1) 无容器扩容与大对象分配；
 * - 所有字符串字段统一净化为有界纯英文 ASCII（<= 160 字符）；
 * - 导出 JSONL 时按字节预算保留最新完整行，兼容纯 JVM 单测环境（无 Android SystemClock 时自动回退）。
 */
class DisplayInputDiagRingBuffer(
    val capacity: Int = DisplayInputDiagRing.DEFAULT_CAPACITY,
    private val wallClockMs: () -> Long = System::currentTimeMillis,
    private val monoClockMs: () -> Long = ::defaultMonotonicMs,
) {
    init {
        require(capacity > 0) { "capacity must be positive" }
    }

    private val lock = Any()
    private val slots = arrayOfNulls<DisplayInputDiagEvent>(capacity)
    private var head = 0
    private var count = 0
    private var nextSeq = 1L
    private var evicted = 0L

    fun recordTouchEvent(
        source: String,
        event: String,
        displayId: Int,
        action: String? = null,
        contact: Int = DisplayInputDiagRing.NO_CONTACT,
        x: Int = DisplayInputDiagRing.NO_COORD,
        y: Int = DisplayInputDiagRing.NO_COORD,
        failureKind: String? = null,
        reason: String? = null,
        backend: String? = null,
        consecutive: Int = DisplayInputDiagRing.NO_METRIC,
    ) {
        append(
            source = source,
            event = event,
            displayId = displayId,
            action = action,
            contact = contact,
            x = x,
            y = y,
            failureKind = failureKind,
            reason = reason,
            backend = backend,
            consecutive = consecutive,
        )
    }

    fun recordFrameGuardEvent(
        source: String = "StaleFrameGuard",
        event: String,
        displayId: Int,
        status: String? = null,
        errorCode: String? = null,
        recoveryAction: String? = null,
        recoveryResult: String? = null,
        frameId: Long = DisplayInputDiagRing.NO_FRAME_ID,
        recoveryAttempts: Int = DisplayInputDiagRing.NO_METRIC,
        recoveryBudget: Int = DisplayInputDiagRing.NO_METRIC,
        reason: String? = null,
    ) {
        append(
            source = source,
            event = event,
            displayId = displayId,
            reason = reason,
            status = status,
            errorCode = errorCode,
            recoveryAction = recoveryAction,
            recoveryResult = recoveryResult,
            frameId = frameId,
            recoveryAttempts = recoveryAttempts,
            recoveryBudget = recoveryBudget,
        )
    }

    private fun append(
        source: String,
        event: String,
        displayId: Int,
        action: String? = null,
        contact: Int = DisplayInputDiagRing.NO_CONTACT,
        x: Int = DisplayInputDiagRing.NO_COORD,
        y: Int = DisplayInputDiagRing.NO_COORD,
        failureKind: String? = null,
        reason: String? = null,
        backend: String? = null,
        consecutive: Int = DisplayInputDiagRing.NO_METRIC,
        status: String? = null,
        errorCode: String? = null,
        recoveryAction: String? = null,
        recoveryResult: String? = null,
        frameId: Long = DisplayInputDiagRing.NO_FRAME_ID,
        recoveryAttempts: Int = DisplayInputDiagRing.NO_METRIC,
        recoveryBudget: Int = DisplayInputDiagRing.NO_METRIC,
    ) {
        val utc = wallClockMs()
        val mono = monoClockMs()
        val cleanSource = sanitizeAscii(source, MAX_TAG_CHARS) ?: "unknown"
        val cleanEvent = sanitizeAscii(event, MAX_TAG_CHARS) ?: "unknown"
        val cleanAction = sanitizeAscii(action, MAX_TAG_CHARS)
        val cleanFailureKind = sanitizeAscii(failureKind, MAX_TAG_CHARS)
        val cleanReason = sanitizeAscii(reason, MAX_REASON_CHARS)
        val cleanBackend = sanitizeAscii(backend, MAX_TAG_CHARS)
        val cleanStatus = sanitizeAscii(status, MAX_TAG_CHARS)
        val cleanErrorCode = sanitizeAscii(errorCode, MAX_TAG_CHARS)
        val cleanRecoveryAction = sanitizeAscii(recoveryAction, MAX_TAG_CHARS)
        val cleanRecoveryResult = sanitizeAscii(recoveryResult, MAX_TAG_CHARS)

        synchronized(lock) {
            val seq = nextSeq++
            slots[head] = DisplayInputDiagEvent(
                seq = seq,
                utcMs = utc,
                monoMs = mono,
                source = cleanSource,
                event = cleanEvent,
                displayId = displayId,
                action = cleanAction,
                contact = contact,
                x = x,
                y = y,
                failureKind = cleanFailureKind,
                reason = cleanReason,
                backend = cleanBackend,
                consecutive = consecutive,
                status = cleanStatus,
                errorCode = cleanErrorCode,
                recoveryAction = cleanRecoveryAction,
                recoveryResult = cleanRecoveryResult,
                frameId = frameId,
                recoveryAttempts = recoveryAttempts,
                recoveryBudget = recoveryBudget,
            )
            head = (head + 1) % capacity
            if (count < capacity) {
                count++
            } else {
                evicted++
            }
        }
    }

    /** 返回按时间顺序（最旧到最新）排列的不可变事件快照。 */
    fun snapshot(): List<DisplayInputDiagEvent> = synchronized(lock) {
        if (count == 0) return emptyList()
        val out = ArrayList<DisplayInputDiagEvent>(count)
        val start = if (count < capacity) 0 else head
        for (i in 0 until count) {
            val item = slots[(start + i) % capacity]
            if (item != null) {
                out.add(item)
            }
        }
        out
    }

    fun size(): Int = synchronized(lock) { count }

    fun evictedCount(): Long = synchronized(lock) { evicted }

    fun clear() = synchronized(lock) {
        slots.fill(null)
        head = 0
        count = 0
        nextSeq = 1L
        evicted = 0L
    }

    /** 导出有界纯 ASCII JSONL 文本；若超过 [maxBytes]，保留最新完整行。 */
    fun exportJsonl(maxBytes: Int = DisplayInputDiagRing.DEFAULT_MAX_EXPORT_BYTES): String {
        val items = snapshot()
        if (items.isEmpty() || maxBytes <= 0) return ""
        val lines = ArrayList<String>(items.size)
        var totalBytes = 0
        for (item in items) {
            val line = item.toJsonLine()
            lines.add(line)
            totalBytes += line.length + 1
        }
        var startIdx = 0
        while (startIdx < lines.size && totalBytes > maxBytes) {
            totalBytes -= (lines[startIdx].length + 1)
            startIdx++
        }
        if (startIdx >= lines.size) return ""
        val sb = StringBuilder(totalBytes.coerceAtLeast(64))
        for (i in startIdx until lines.size) {
            sb.append(lines[i]).append('\n')
        }
        return sb.toString()
    }

    companion object {
        private const val MAX_TAG_CHARS = 64
        private const val MAX_REASON_CHARS = 160

        internal fun defaultMonotonicMs(): Long = try {
            SystemClock.elapsedRealtime()
        } catch (_: Throwable) {
            System.nanoTime() / 1_000_000L
        }

        internal fun sanitizeAscii(raw: String?, maxLen: Int): String? {
            if (raw == null) return null
            val trimmed = raw.trim()
            if (trimmed.isEmpty()) return null
            val limit = minOf(trimmed.length, maxLen)
            var clean = true
            for (i in 0 until limit) {
                val c = trimmed[i].code
                if (c < 0x20 || c > 0x7E) {
                    clean = false
                    break
                }
            }
            if (clean) {
                return if (trimmed.length == limit) trimmed else trimmed.substring(0, limit)
            }
            val sb = StringBuilder(limit)
            for (i in 0 until limit) {
                val ch = trimmed[i]
                if (ch.code in 0x20..0x7E) {
                    sb.append(ch)
                } else if (ch == '\n' || ch == '\r' || ch == '\t') {
                    sb.append(' ')
                } else {
                    sb.append('?')
                }
            }
            val normalized = sb.toString().trim()
            return normalized.ifEmpty { null }
        }
    }
}

/**
 * 进程级虚拟屏触控与帧健康诊断环形缓冲门面（供 `DriverClass` / `InputControlUtils` /
 * `StaleFrameGuard` / `RemoteServiceLifecycleOps` 低开销写入，并经诊断包导出至 `runtime/display_input_events.jsonl`）。
 */
object DisplayInputDiagRing {

    @JvmField
    val DEFAULT_CAPACITY: Int = 200

    @JvmField
    val DEFAULT_MAX_EXPORT_BYTES: Int = 64 * 1024

    @JvmField
    val NO_COORD: Int = Int.MIN_VALUE

    @JvmField
    val NO_CONTACT: Int = -1

    @JvmField
    val NO_METRIC: Int = -1

    @JvmField
    val NO_FRAME_ID: Long = -1L

    private val buffer = DisplayInputDiagRingBuffer(DEFAULT_CAPACITY)

    @JvmStatic
    fun recordTouchEvent(
        source: String,
        event: String,
        displayId: Int,
        action: String?,
        contact: Int,
        x: Int,
        y: Int,
        failureKind: String?,
        reason: String?,
        backend: String?,
        consecutive: Int,
    ) {
        buffer.recordTouchEvent(
            source = source,
            event = event,
            displayId = displayId,
            action = action,
            contact = contact,
            x = x,
            y = y,
            failureKind = failureKind,
            reason = reason,
            backend = backend,
            consecutive = consecutive,
        )
    }

    @JvmStatic
    fun recordFrameGuardEvent(
        source: String,
        event: String,
        displayId: Int,
        status: String?,
        errorCode: String?,
        recoveryAction: String?,
        recoveryResult: String?,
        frameId: Long,
        recoveryAttempts: Int,
        recoveryBudget: Int,
        reason: String?,
    ) {
        buffer.recordFrameGuardEvent(
            source = source,
            event = event,
            displayId = displayId,
            status = status,
            errorCode = errorCode,
            recoveryAction = recoveryAction,
            recoveryResult = recoveryResult,
            frameId = frameId,
            recoveryAttempts = recoveryAttempts,
            recoveryBudget = recoveryBudget,
            reason = reason,
        )
    }

    @JvmStatic
    fun snapshot(): List<DisplayInputDiagEvent> = buffer.snapshot()

    @JvmStatic
    fun size(): Int = buffer.size()

    @JvmStatic
    fun evictedCount(): Long = buffer.evictedCount()

    @JvmStatic
    fun exportJsonl(maxBytes: Int = DEFAULT_MAX_EXPORT_BYTES): String = buffer.exportJsonl(maxBytes)

    @JvmStatic
    fun clear() = buffer.clear()
}
