package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.constant.AppPaths
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import java.io.File
import java.io.IOException
import java.nio.file.Files
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import timber.log.Timber

/** 单条已学习的抛竿倍率校准记录（映射 C++ `CastCalibrationStore` 的 `entries` 条目）。 */
data class CastCalibrationEntry(
    val key: String,
    val strategy: String,
    val width: Int,
    val height: Int,
    val shortSide: Int = 0,
    val dpi: Int = 0,
    val kx: Double? = null,
    val ky: Double? = null,
) {
    val resolutionLabel: String
        get() = if (width > 0 && height > 0) "${width}x${height}" else key
}

/** 当前磁盘 `cast_calibration.json` 的只读摘要快照。 */
data class CastCalibrationSummary(
    val entries: List<CastCalibrationEntry> = emptyList(),
    val strategyCounts: Map<String, Int> = emptyMap(),
    val fileExists: Boolean = false,
) {
    val isEmpty: Boolean get() = entries.isEmpty()
    val totalCount: Int get() = entries.size
}

/**
 * 抛竿自适应校准缓存读写仓库（对齐上游 PR #679）：
 * - 直接读写 `<piRoot>/overrides/cast_calibration.json`，与 C++ `CastCalibrationStore` 同源同构；
 * - 写入采用临时文件原子替换并拒绝符号链接，读取对损坏/旧版本静默降级为空摘要。
 */
object CastCalibrationRepository {
    const val FILE_NAME = "cast_calibration.json"
    const val SCHEMA_VERSION = 1
    private const val MIN_GAIN = 0.5
    private const val MAX_GAIN = 10.0

    private val lock = Any()
    private val json = Json { ignoreUnknownKeys = true }

    fun defaultFile(): File = AppPaths.storageLayout().castCalibrationFile

    fun readSummary(file: File = defaultFile()): CastCalibrationSummary = synchronized(lock) {
        val backup = AtomicFileStore.backupFileFor(file)
        if (!file.exists() && !backup.exists()) {
            return CastCalibrationSummary(fileExists = false)
        }
        val parsed = parseValidEntriesLocked(file)
        val counts = LinkedHashMap<String, Int>()
        for (entry in parsed) {
            counts[entry.strategy] = (counts[entry.strategy] ?: 0) + 1
        }
        CastCalibrationSummary(
            entries = parsed,
            strategyCounts = counts,
            fileExists = file.isFile,
        )
    }

    /** 按抛竿策略（模式）重置校准缓存，返回清除的条目数；剩余为空时直接移除文件及配套 `.bak`。 */
    fun resetByStrategy(strategy: String, file: File = defaultFile()): Int = synchronized(lock) {
        val target = strategy.trim()
        if (target.isEmpty() || (!file.exists() && !AtomicFileStore.backupFileFor(file).exists())) return 0
        if (Files.isSymbolicLink(file.toPath())) {
            Timber.w("Refusing to reset cast calibration symlink: %s", file.absolutePath)
            return 0
        }
        val current = parseValidEntriesLocked(file)
        val remaining = current.filterNot { it.strategy == target }
        val removed = current.size - remaining.size
        if (removed <= 0) return 0
        if (remaining.isEmpty()) {
            if (!AtomicFileStore.deleteWithBackup(file) && file.exists()) {
                throw IOException("Failed to delete cast calibration file: ${file.absolutePath}")
            }
        } else {
            writeEntriesAtomicallyLocked(file, remaining)
        }
        return removed
    }

    /** 重置全部抛竿校准缓存，返回清除的条目数。 */
    fun resetAll(file: File = defaultFile()): Int = synchronized(lock) {
        if (!file.exists() && !AtomicFileStore.backupFileFor(file).exists()) return 0
        if (Files.isSymbolicLink(file.toPath())) {
            Timber.w("Refusing to delete cast calibration symlink: %s", file.absolutePath)
            return 0
        }
        val count = parseValidEntriesLocked(file).size
        val deleted = AtomicFileStore.deleteWithBackup(file)
        if (!deleted && file.exists()) {
            throw IOException("Failed to delete cast calibration file: ${file.absolutePath}")
        }
        return count.coerceAtLeast(1)
    }

    internal fun parseEntryKey(rawKey: String): CastCalibrationEntry? {
        val parts = rawKey.split(':')
        if (parts.size < 2) return null
        val strategy = parts[0].trim()
        if (strategy.isEmpty()) return null
        val dims = parts[1].split('x')
        if (dims.size != 2) return null
        val w = dims[0].toIntOrNull() ?: return null
        val h = dims[1].toIntOrNull() ?: return null
        if (w <= 0 || h <= 0) return null
        var shortSide = 0
        var dpi = 0
        for (i in 2 until parts.size) {
            val token = parts[i]
            if (token.startsWith("s")) shortSide = token.drop(1).toIntOrNull() ?: 0
            if (token.startsWith("d")) dpi = token.drop(1).toIntOrNull() ?: 0
        }
        return CastCalibrationEntry(
            key = rawKey,
            strategy = strategy,
            width = w,
            height = h,
            shortSide = shortSide,
            dpi = dpi,
        )
    }

    private fun parseValidEntriesLocked(file: File): List<CastCalibrationEntry> {
        return when (val read = AtomicFileStore.readText(primaryFile = file, decoder = ::decodeEntriesStrict)) {
            AtomicReadResult.NotFound -> emptyList()
            is AtomicReadResult.Loaded -> read.value
            is AtomicReadResult.RecoveredFromBackup -> {
                Timber.w(read.primaryError, "CastCalibrationRepository recovered from .bak: %s", read.message)
                read.value
            }
            is AtomicReadResult.Corrupted -> {
                Timber.w(read.primaryError, "CastCalibrationRepository quarantined corrupt file [%s]: %s", read.errorCode, read.message)
                emptyList()
            }
        }
    }

    private fun decodeEntriesStrict(text: String): List<CastCalibrationEntry> {
        val root = json.parseToJsonElement(text).jsonObject
        val schemaVer = root["schema_version"]?.jsonPrimitive?.intOrNull
            ?: throw IllegalArgumentException("Missing schema_version in cast calibration")
        require(schemaVer == SCHEMA_VERSION) { "Unsupported cast calibration schema_version=$schemaVer" }
        val entriesObj = root["entries"] as? JsonObject
            ?: throw IllegalArgumentException("Missing entries object in cast calibration")

        val result = ArrayList<CastCalibrationEntry>(entriesObj.size)
        for ((key, value) in entriesObj) {
            val obj = value as? JsonObject ?: continue
            val kx = obj["kx"]?.jsonPrimitive?.doubleOrNull?.takeIf(::isValidGain)
            val ky = obj["ky"]?.jsonPrimitive?.doubleOrNull?.takeIf(::isValidGain)
            if (kx == null && ky == null) continue
            val parsedKey = parseEntryKey(key) ?: CastCalibrationEntry(
                key = key,
                strategy = key.substringBefore(':').ifEmpty { "unknown" },
                width = 0,
                height = 0,
            )
            result.add(parsedKey.copy(kx = kx, ky = ky))
        }
        return result.sortedWith(compareBy<CastCalibrationEntry> { it.strategy }.thenBy { it.key })
    }

    private fun writeEntriesAtomicallyLocked(file: File, entries: List<CastCalibrationEntry>) {
        val payload = buildJsonObject {
            put("schema_version", SCHEMA_VERSION)
            put(
                "entries",
                buildJsonObject {
                    for (entry in entries) {
                        put(
                            entry.key,
                            buildJsonObject {
                                entry.kx?.let { put("kx", JsonPrimitive(it)) }
                                entry.ky?.let { put("ky", JsonPrimitive(it)) }
                            },
                        )
                    }
                },
            )
        }
        val result = AtomicFileStore.writeTextAtomic(
            target = file,
            content = payload.toString(),
            maintainBackup = true,
            rejectSymlink = true,
            existingValidator = { raw -> runCatching { decodeEntriesStrict(raw) }.isSuccess },
        )
        if (!result.ok) {
            Timber.w(result.cause, "Failed to atomically write cast calibration [%s]: %s", result.errorCode, result.errorMessage)
            throw IOException(result.errorMessage ?: "Failed to write cast calibration file: ${file.absolutePath}", result.cause)
        }
    }

    private fun isValidGain(value: Double): Boolean =
        value.isFinite() && value in MIN_GAIN..MAX_GAIN
}
