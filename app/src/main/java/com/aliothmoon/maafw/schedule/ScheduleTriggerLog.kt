package com.aliothmoon.maafw.schedule
import com.aliothmoon.maafw.MaaDispatchers

import com.aliothmoon.maafw.constant.AppPaths
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import kotlinx.coroutines.withContext
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import timber.log.Timber
import java.io.File

/**
 * 一次触发的落盘记录，一次一行 JSON
 *
 * 与 `ExecutionResult` 不同，这个必须落盘：闹钟触发时 app 多半没在前台，用户回头查
 * 「昨晚那条到底响没响」只能靠它。文件在外部私有目录，adb pull 拿得到
 *
 * [result] / [failureReason] 仍是稳定枚举；[detail] 是写入那一刻解析好的成品文本
 * （当时语言冻进文件）。`UiText` 本身不落盘——resId 跨版本会变
 */
@Serializable
data class TriggerLogEntry(
    val strategyId: String,
    val strategyName: String,
    /** 闹钟原定时刻 */
    val scheduledAt: Long,
    /** 实际被叫醒的时刻；与上一项的差值就是 Doze 与厂商省电策略的延迟 */
    val actualAt: Long,
    val result: TriggerResult,
    /** 仅 [TriggerResult.FAILED_START] 有值；老记录为 null */
    val failureReason: TriggerFailureReason? = null,
    /** 写入时由 UiText 解析冻住；老记录为 null，展示回落到 [failureReason] */
    val detail: String? = null,
    /** 拦下这次的前置检查 id（`RunPrecheck.id`）；挂载物拦的看 [steps]，老记录为 null */
    val blockedBy: String? = null,
    /**
     * 发起过程里每个环境挂载物的落点，按 engage 顺序
     *
     * 只到投递为止——收尾发生在整轮结束之后，那时这条早写完了。
     * 存 hookId 而不是把动作枚举进协议：挂载物可扩展，枚举一次就得改一次 schema
     */
    val steps: List<TriggerStep> = emptyList(),
) {
    /** 派生稳定标识（不入盘）：定位/删除用，避免给序列化类加随机 id 导致旧记录每次解码变值 */
    val stableId: String get() = "$strategyId|$scheduledAt|$actualAt|$result"
}

/** 一步：挂载物 id + 它这一轮的落点 */
@Serializable
data class TriggerStep(
    val hookId: String,
    val outcome: TriggerStepOutcome,
)

@Serializable
enum class TriggerStepOutcome { ENGAGED, SKIPPED, FAILED }

/**
 * 触发日志的读写；单文件追加，超量后从头截断
 *
 * 不做按次分文件（MaaMeow 那样一次触发一个文件）：这里一次触发只有一条记录，
 * 分文件只会在 `/log` 下堆出上千个几十字节的小文件
 */
class ScheduleTriggerLog(
    private val maxBytes: Long = MAX_BYTES,
    private val keepLines: Int = KEEP_LINES,
) {

    private val json = Json { ignoreUnknownKeys = true }

    /**
     * 串行化所有写路径
     *
     * append 与 trim（readLines + writeText）、delete（整文件重写）交错会互相覆盖，
     * 刚写入的那条直接消失。readAll 不加锁：最坏读到半行，已被解码失败过滤。
     */
    private val writeLock = Mutex()

    suspend fun append(entry: TriggerLogEntry) = withContext(MaaDispatchers.IO) {
        writeLock.withLock {
            runCatching {
                val file = logFile()
                file.appendText(json.encodeToString(entry) + "\n")
                if (file.length() > maxBytes) trim(file)
            }.onFailure { Timber.w(it, "Failed to write trigger log") }
        }
        Unit
    }

    suspend fun readAll(): List<TriggerLogEntry> = withContext(MaaDispatchers.IO) {
        val file = logFile()
        if (!file.exists()) return@withContext emptyList()
        runCatching {
            file.readLines()
                .filter { it.isNotBlank() }
                .mapNotNull { line -> runCatching { json.decodeFromString<TriggerLogEntry>(line) }.getOrNull() }
                .asReversed()
        }.getOrElse {
            Timber.w(it, "Failed to read trigger log")
            emptyList()
        }
    }

    suspend fun delete(stableId: String) = withContext(MaaDispatchers.IO) {
        writeLock.withLock {
            runCatching {
                val file = logFile()
                if (!file.exists()) return@runCatching
                val kept = file.readLines()
                    .filter { it.isNotBlank() }
                    .mapNotNull { runCatching { json.decodeFromString<TriggerLogEntry>(it) }.getOrNull() }
                    .filter { it.stableId != stableId }
                if (kept.isEmpty()) {
                    file.delete()
                } else {
                    val payload = kept.joinToString("\n", postfix = "\n") { json.encodeToString(it) }
                    val writeResult = AtomicFileStore.writeTextAtomic(
                        target = file,
                        content = payload,
                        maintainBackup = false,
                    )
                    if (!writeResult.ok) {
                        Timber.w(
                            writeResult.cause,
                            "Failed to rewrite trigger log atomically: %s",
                            writeResult.errorMessage,
                        )
                    }
                }
            }.onFailure { Timber.w(it, "Failed to delete trigger log entry") }
        }
        Unit
    }
    suspend fun clear() = withContext(MaaDispatchers.IO) {
        writeLock.withLock {
            runCatching { logFile().delete() }
        }
        Unit
    }

    private fun logFile(): File = File(AppPaths.LOG_DIR.apply { mkdirs() }, FILE_NAME)

    /** 保留最近 [keepLines] 行；使用 [AtomicFileStore] 原子替换，消除整文件重写截断损坏风险 */
    private fun trim(file: File) {
        runCatching {
            val kept = file.readLines().takeLast(keepLines.coerceAtLeast(1))
            val writeResult = AtomicFileStore.writeTextAtomic(
                target = file,
                content = kept.joinToString("\n", postfix = "\n"),
                maintainBackup = false,
            )
            if (!writeResult.ok) {
                Timber.w(
                    writeResult.cause,
                    "Failed to trim trigger log atomically: %s",
                    writeResult.errorMessage,
                )
            }
        }.onFailure { Timber.w(it, "Failed to trim trigger log") }
    }

    private companion object {
        const val FILE_NAME = "schedule-trigger.log"
        const val MAX_BYTES = 256 * 1024L
        const val KEEP_LINES = 500
    }
}
