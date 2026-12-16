package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.constant.AppFiles
import com.aliothmoon.maafw.constant.AppPaths
import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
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

    fun defaultFile(): File = File(File(File(AppPaths.ROOT, AppFiles.PI_DIR), "overrides"), FILE_NAME)

    fun readSummary(file: File = defaultFile()): CastCalibrationSummary = synchronized(lock) {
        if (!file.exists() || !file.isFile) {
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
            fileExists = true,
        )
    }

    /** 按抛竿策略（模式）重置校准缓存，返回清除的条目数；剩余为空时直接移除文件。 */
    fun resetByStrategy(strategy: String, file: File = defaultFile()): Int = synchronized(lock) {
        val target = strategy.trim()
        if (target.isEmpty() || !file.exists()) return 0
        if (Files.isSymbolicLink(file.toPath())) {
            Timber.w("Refusing to reset cast calibration symlink: %s", file.absolutePath)
            return 0
        }
        val current = parseValidEntriesLocked(file)
        val remaining = current.filterNot { it.strategy == target }
        val removed = current.size - remaining.size
        if (removed <= 0) return 0
        if (remaining.isEmpty()) {
            if (!file.delete() && file.exists()) {
                throw java.io.IOException("Failed to delete cast calibration file: ${file.absolutePath}")
            }
        } else {
            writeEntriesAtomicallyLocked(file, remaining)
        }
        return removed
    }

    /** 重置全部抛竿校准缓存，返回清除的条目数。 */
    fun resetAll(file: File = defaultFile()): Int = synchronized(lock) {
        if (!file.exists()) return 0
        if (Files.isSymbolicLink(file.toPath())) {
            Timber.w("Refusing to delete cast calibration symlink: %s", file.absolutePath)
            return 0
        }
        val count = parseValidEntriesLocked(file).size
        val deleted = file.delete()
        if (!deleted && file.exists()) {
            throw java.io.IOException("Failed to delete cast calibration file: ${file.absolutePath}")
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
        val text = runCatching { file.readText(Charsets.UTF_8) }.getOrNull() ?: return emptyList()
        val root = runCatching { json.parseToJsonElement(text).jsonObject }.getOrNull() ?: return emptyList()
        val schemaVer = root["schema_version"]?.jsonPrimitive?.intOrNull ?: return emptyList()
        if (schemaVer != SCHEMA_VERSION) return emptyList()
        val entriesObj = root["entries"] as? JsonObject ?: return emptyList()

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
        val parent = file.parentFile
        if (parent != null && !parent.exists()) {
            parent.mkdirs()
        }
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
        val tmp = File(file.parentFile, "${file.name}.tmp")
        tmp.writeText(payload.toString(), Charsets.UTF_8)
        try {
            Files.move(
                tmp.toPath(),
                file.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE,
            )
        } catch (_: AtomicMoveNotSupportedException) {
            Files.move(tmp.toPath(), file.toPath(), StandardCopyOption.REPLACE_EXISTING)
        } catch (err: Throwable) {
            tmp.delete()
            Timber.w(err, "Failed to atomically write cast calibration file: %s", file.absolutePath)
            throw err
        }
    }

    private fun isValidGain(value: Double): Boolean =
        value.isFinite() && value in MIN_GAIN..MAX_GAIN
}
