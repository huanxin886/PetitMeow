package io.github.huanxin886.petitmeow.core.storage

import java.io.File
import java.io.IOException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlin.coroutines.cancellation.CancellationException

/**
 * 防双损坏原子 JSON 持久化门面，统一封装 [AtomicFileStore] 读写、`.bak` 恢复、双损坏写阻断与错误上报。
 *
 * - 正常读取 / 首次空盘：解除写保护，按 [clearErrorOnHealthyLoad] 决定是否清零 [lastStorageError]；
 * - 主坏 `.bak` 完好：自动恢复主文件并记录告警，不阻断后续写盘；
 * - 主备双损坏（`isDualCorruption == true`）：改名隔离留证、写入 `.dual_corrupt` 持久化哨兵并置位 [isPersistBlocked]，
 *   跨重启 / `reload()` / `switchDir()` 保持写保护直至 [clearAndUnblockResult] 落盘成功或外部放回合法主文件 `Loaded`；
 * - 无 `.bak` 单文件损坏（`isDualCorruption == false`）：隔离留证并上报错误，但不永久锁死后续写盘。
 *
 * 线程安全契约：外部调用方须在各自 Store 的互斥锁内串行调用 [load]、[save]、[clearAndUnblock]，
 * 本类仅保证 [isPersistBlocked] 对跨线程只读观测可见。
 */
class GuardedJsonStore<T : Any>(
    private val storeName: String,
    private val fileProvider: () -> File,
    private val decoder: (String) -> T,
    private val encoder: (T) -> String,
    private val clock: () -> Long = System::currentTimeMillis,
    private val sharedErrorFlow: MutableStateFlow<StorageErrorInfo?> = MutableStateFlow(null),
    private val clearErrorOnHealthyLoad: Boolean = true,
    private val clearErrorOnUnblockSuccess: Boolean = true,
    private val maintainBackup: Boolean = true,
    private val rejectSymlink: Boolean = false,
    private val onWarn: (Throwable?, String) -> Unit = { _, _ -> },
    private val onError: (Throwable?, String) -> Unit = { _, _ -> },
) {
    val lastStorageError: StateFlow<StorageErrorInfo?> = sharedErrorFlow.asStateFlow()

    @Volatile
    private var persistBlocked: Boolean = false
    val isPersistBlocked: Boolean get() = persistBlocked

    fun load(targetFile: File = fileProvider(), nowMs: Long = clock()): T? =
        when (val read = AtomicFileStore.readText(primaryFile = targetFile, nowEpochMs = nowMs, decoder = decoder)) {
            AtomicReadResult.NotFound -> {
                persistBlocked = false
                if (clearErrorOnHealthyLoad) sharedErrorFlow.value = null
                null
            }
            is AtomicReadResult.Loaded -> {
                persistBlocked = false
                if (clearErrorOnHealthyLoad) sharedErrorFlow.value = null
                read.value
            }
            is AtomicReadResult.RecoveredFromBackup -> {
                persistBlocked = false
                onWarn(read.primaryError, "$storeName recovered from .bak: ${read.message}")
                sharedErrorFlow.value = read.toErrorInfo(nowMs)
                read.value
            }
            is AtomicReadResult.Corrupted -> {
                persistBlocked = read.isDualCorruption
                onError(read.primaryError, "$storeName corruption [${read.errorCode}] dual=${read.isDualCorruption}: ${read.message}")
                sharedErrorFlow.value = read.toErrorInfo(nowMs)
                null
            }
        }

    fun saveResult(value: T, targetFile: File = fileProvider(), nowMs: Long = clock()): Result<Unit> =
        saveInternal(value = value, targetFile = targetFile, nowMs = nowMs, ignorePersistBlock = false)

    fun save(value: T, targetFile: File = fileProvider(), nowMs: Long = clock()): Boolean =
        saveResult(value = value, targetFile = targetFile, nowMs = nowMs).isSuccess

    /**
     * 显式清空并解除双损坏写保护：写盘期间保持 [isPersistBlocked] 不变，
     * 仅在落盘成功后原子解除阻塞并按配置清零 [lastStorageError]，避免并发窗口误放行普通写盘。
     */
    fun clearAndUnblockResult(emptyValue: T, targetFile: File = fileProvider(), nowMs: Long = clock()): Result<Unit> {
        val res = saveInternal(value = emptyValue, targetFile = targetFile, nowMs = nowMs, ignorePersistBlock = true)
        if (res.isSuccess) {
            AtomicFileStore.clearDualCorruptionSentinel(targetFile)
            persistBlocked = false
            if (clearErrorOnUnblockSuccess) sharedErrorFlow.value = null
        }
        return res
    }

    fun clearAndUnblock(emptyValue: T, targetFile: File = fileProvider(), nowMs: Long = clock()): Boolean =
        clearAndUnblockResult(emptyValue = emptyValue, targetFile = targetFile, nowMs = nowMs).isSuccess

    private fun saveInternal(
        value: T,
        targetFile: File,
        nowMs: Long,
        ignorePersistBlock: Boolean,
    ): Result<Unit> {
        if (!ignorePersistBlock && persistBlocked) {
            val msg = "Blocked $storeName persist due to unresolved dual corruption: ${targetFile.absolutePath}"
            onError(null, msg)
            return Result.failure(IOException(msg))
        }
        val encoded = try {
            encoder(value)
        } catch (e: Exception) {
            if (e is CancellationException) throw e
            onWarn(e, "$storeName encode failed")
            return Result.failure(e)
        }
        val result = AtomicFileStore.writeTextAtomic(
            target = targetFile,
            content = encoded,
            maintainBackup = maintainBackup,
            rejectSymlink = rejectSymlink,
            existingValidator = ::isValidJson,
        )
        if (!result.ok) {
            onWarn(result.cause, "$storeName persist failed [${result.errorCode}]: ${result.errorMessage}")
            sharedErrorFlow.value = result.toErrorInfo(nowMs)
            return Result.failure(result.cause ?: IOException(result.errorMessage ?: "Failed to persist $storeName"))
        }
        return Result.success(Unit)
    }

    private fun isValidJson(raw: String): Boolean = try {
        decoder(raw)
        true
    } catch (e: Exception) {
        if (e is CancellationException) throw e
        false
    }
}
