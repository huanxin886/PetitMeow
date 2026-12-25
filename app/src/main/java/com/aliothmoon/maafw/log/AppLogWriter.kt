package com.aliothmoon.maafw.log

import android.os.Build
import android.util.Log
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.constant.AppPaths
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.ExperimentalCoroutinesApi
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import java.io.BufferedOutputStream
import java.io.File
import java.io.FileOutputStream
import java.time.ZonedDateTime
import java.time.format.DateTimeFormatter
import java.util.concurrent.atomic.AtomicLong

class AppLogWriter internal constructor(
    dispatcher: CoroutineDispatcher,
    private val logDirProvider: () -> File,
    queueCapacity: Int = QUEUE_CAPACITY,
) {

    @OptIn(ExperimentalCoroutinesApi::class)
    constructor() : this(
        dispatcher = MaaDispatchers.IO.limitedParallelism(1),
        logDirProvider = { AppPaths.LOG_DIR },
        queueCapacity = QUEUE_CAPACITY,
    )

    private sealed interface LogEvent {
        class Entry(val text: String) : LogEvent
        class Flush(val ack: CompletableDeferred<Unit>) : LogEvent
    }

    private val scope = CoroutineScope(SupervisorJob() + dispatcher)
    private val channel = Channel<LogEvent>(capacity = queueCapacity.coerceAtLeast(1))

    private val timestampFormat = DateTimeFormatter.ofPattern("yyyy-MM-dd HH:mm:ss.SSS")
    private val droppedTotal = AtomicLong(0L)
    private val pendingDroppedNotice = AtomicLong(0L)

    private var stream: BufferedOutputStream? = null

    /** -1 表示还没打开过文件，下次写入时从磁盘读实际大小 */
    private var writtenBytes: Long = -1L

    init {
        scope.launch {
            for (event in channel) {
                handle(event)
                // 逐条 flush 等于每行一次 write 系统调用，下面那个 BufferedOutputStream 就白设了
                while (true) {
                    val next = channel.tryReceive().getOrNull() ?: break
                    handle(next)
                }
                flushStream()
            }
        }
    }

    private fun handle(event: LogEvent) {
        when (event) {
            is LogEvent.Entry -> {
                flushDroppedSummaryIfNeeded()
                append(event.text)
            }
            is LogEvent.Flush -> {
                flushDroppedSummaryIfNeeded()
                flushStream()
                event.ack.complete(Unit)
            }
        }
    }

    /** 队列满导致的累计丢弃条数，供诊断与单测观测（不再静默丢弃） */
    fun droppedCount(): Long = droppedTotal.get()

    fun submit(priority: Int, tag: String?, message: String) {
        enqueue(format(priority, tag, message))
    }

    /** 等待通道内待写日志落盘，供日志导出前刷出最新错误 */
    suspend fun flush(timeoutMs: Long = FLUSH_TIMEOUT_MS) {
        val ack = CompletableDeferred<Unit>()
        if (channel.trySend(LogEvent.Flush(ack)).isFailure) {
            runCatching { withTimeoutOrNull(timeoutMs) { channel.send(LogEvent.Flush(ack)) } }
        }
        withTimeoutOrNull(timeoutMs) { ack.await() }
    }

    fun setup() {
        enqueue(
            buildString {
                append("\n").append("=".repeat(60)).append("\n")
                append("Startup time : ").append(ZonedDateTime.now().format(timestampFormat))
                    .append("\n")
                append("Version     : ").append(BuildConfig.VERSION_NAME)
                append(" (").append(BuildConfig.VERSION_CODE).append(") ")
                append(BuildConfig.BUILD_TYPE).append("\n")
                append("MaaFwApp    : ").append(BuildConfig.MAFW_APP_VERSION).append("\n")
                append("Framework   : ")
                    .append(BuildConfig.MAFW_FRAMEWORK_VERSION.ifEmpty { UNKNOWN })
                    .append("\n")
                append("Device     : ").append(Build.MANUFACTURER).append(" ").append(Build.MODEL)
                    .append("\n")
                append("OS     : Android ").append(Build.VERSION.RELEASE)
                append(" (API ").append(Build.VERSION.SDK_INT).append(")\n")
                append("ABI      : ").append(Build.SUPPORTED_ABIS.joinToString()).append("\n")
                append("=".repeat(60)).append("\n\n")
            },
        )
    }

    private fun enqueue(entry: String) {
        if (!channel.trySend(LogEvent.Entry(entry)).isSuccess) {
            droppedTotal.incrementAndGet()
            pendingDroppedNotice.incrementAndGet()
        }
    }

    private fun flushDroppedSummaryIfNeeded() {
        val dropped = pendingDroppedNotice.getAndSet(0L)
        if (dropped > 0L) {
            append(
                format(
                    Log.WARN,
                    TAG,
                    "Dropped $dropped log entries due to queue overflow (totalDropped=${droppedTotal.get()})",
                ),
            )
        }
    }

    private fun append(entry: String) {
        runCatching {
            rotateIfNeeded()
            val bytes = entry.toByteArray(Charsets.UTF_8)
            openStream().write(bytes)
            writtenBytes += bytes.size
        }.onFailure {
            runCatching { Log.w(TAG, "Failed to write app log", it) }
            closeStream()
        }
    }

    private fun flushStream() {
        runCatching { stream?.flush() }.onFailure {
            runCatching { Log.w(TAG, "Failed to flush app log", it) }
            closeStream()
        }
    }

    private fun openStream(): BufferedOutputStream = stream ?: BufferedOutputStream(
        FileOutputStream(file(), true),
        BUFFER_SIZE,
    ).also {
        stream = it
        writtenBytes = file().length()
    }

    private fun closeStream() {
        runCatching { stream?.close() }
        stream = null
        writtenBytes = -1L
    }

    private fun rotateIfNeeded() {
        if (writtenBytes < 0) {
            val file = file()
            if (!file.exists()) return
            writtenBytes = file.length()
        }
        if (writtenBytes < MAX_FILE_BYTES) return

        closeStream()
        val dir = logDirProvider()
        runCatching {
            File(dir, rotatedName(MAX_FILES - 1)).delete()
            for (index in MAX_FILES - 2 downTo 1) {
                val from = File(dir, rotatedName(index))
                if (from.exists()) from.renameTo(File(dir, rotatedName(index + 1)))
            }
            file().renameTo(File(dir, rotatedName(1)))
        }
        writtenBytes = 0L
    }

    fun listFiles(): List<File> = runCatching {
        logDirProvider().listFiles()?.filter { it.isFile && FILE_PATTERN.matches(it.name) }
            ?.sortedByDescending { it.lastModified() }.orEmpty()
    }.getOrElse {
        runCatching { Log.w(TAG, "Failed to list app logs", it) }
        emptyList()
    }

    fun purge(): Job = scope.launch {
        closeStream()
        runCatching { listFiles().forEach { it.delete() } }.onFailure {
            runCatching {
                Log.w(
                    TAG,
                    "Failed to clear app logs",
                    it
                )
            }
        }
    }

    internal fun closeForTest() {
        channel.close()
        scope.cancel()
        closeStream()
    }

    private fun file(): File = File(logDirProvider().apply { mkdirs() }, CURRENT_FILE_NAME)

    private fun rotatedName(index: Int): String = "app.$index.log"

    private fun format(priority: Int, tag: String?, message: String): String {
        val level = when (priority) {
            Log.VERBOSE -> "V"
            Log.DEBUG -> "D"
            Log.INFO -> "I"
            Log.WARN -> "W"
            Log.ERROR -> "E"
            Log.ASSERT -> "A"
            else -> "?"
        }
        return buildString {
            append("[").append(ZonedDateTime.now().format(timestampFormat)).append("] ")
            append(level).append(" ").append(tag ?: "-").append(": ").append(message).append("\n")
        }
    }

    private companion object {
        const val TAG = "AppLogWriter"
        const val CURRENT_FILE_NAME = "app.log"
        const val BUFFER_SIZE = 8 * 1024
        const val MAX_FILE_BYTES = 4L * 1024 * 1024
        const val MAX_FILES = 5
        const val QUEUE_CAPACITY = 512
        const val FLUSH_TIMEOUT_MS = 2_000L

        /** `app.log` 与 `app.<n>.log`；与 [rotatedName] 是一对，改一处要改两处 */
        val FILE_PATTERN = Regex("""app(\.\d+)?\.log""")
    }
}
