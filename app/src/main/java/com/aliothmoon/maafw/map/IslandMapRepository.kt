package com.aliothmoon.maafw.map

import android.graphics.Bitmap
import android.graphics.BitmapFactory
import com.aliothmoon.maafw.project.UnsafeZipEntryException
import com.aliothmoon.maafw.project.ZipSafety
import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.builtins.ListSerializer
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.floatOrNull
import kotlinx.serialization.json.intOrNull
import timber.log.Timber
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import java.io.ByteArrayOutputStream
import java.io.File
import java.io.FileOutputStream
import java.io.IOException
import java.io.InputStream
import java.io.OutputStream
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.time.Instant
import java.time.OffsetDateTime
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.util.UUID
import java.util.zip.Inflater
import java.util.zip.ZipEntry
import java.util.zip.ZipInputStream
import java.util.zip.ZipOutputStream
import kotlin.math.max

/** `.zip` 离线导入结果摘要。 */
data class ImportedIslandResult(
    val islandId: String,
    val importedFiles: List<String>,
)

/** 覆写并发保存时的基线版本冲突异常（乐观锁保护），附带磁盘最新快照供调用方重放合并或提示冲突。 */
class OverrideRevisionConflictException(
    val islandId: String,
    val expectedRevision: Long,
    val actualRevision: Long,
    val latestOverrides: UserMapOverrides,
) : IOException(
    "Overrides revision conflict for island '$islandId': expected $expectedRevision, actual $actualRevision",
)

/**
 * `user_overrides.json` 主备双损（或存在尚未处理的损坏隔离证物 `.corrupt.*`）时的写保护异常（P1-13 / V27c）。
 * 严禁静默回退空对象并覆写覆盖用户既有岛屿标注。
 */
class OverridesCorruptedWriteProtectedException(
    val islandId: String,
    val targetPath: String,
    val quarantinePaths: List<String>,
    message: String,
    cause: Throwable? = null,
) : IOException(message, cause)

/**
 * 岛屿全景缓存轻量校验戳（仅读取 `pano_meta.json` 与 `pano_rect.png` 文件元信息，不解码像素）。
 */
data class PanoCacheStamp(
    val islandId: String,
    val metaUpdatedAt: Long = 0L,
    val panoFileLastModified: Long = 0L,
    val panoFileLength: Long = 0L,
    val panoW: Int = 0,
    val panoH: Int = 0,
) {
    /** 判断磁盘元数据、文件时间/长度或全景原始尺寸是否相较 [previous] 发生变化。 */
    fun hasChangedSince(previous: PanoCacheStamp?): Boolean {
        if (previous == null) return true
        if (islandId != previous.islandId) return true
        if (metaUpdatedAt != previous.metaUpdatedAt) return true
        if (panoFileLastModified != previous.panoFileLastModified) return true
        if (panoFileLength != previous.panoFileLength) return true
        if (panoW > 0 && panoH > 0 && (panoW != previous.panoW || panoH != previous.panoH)) {
            return true
        }
        return false
    }
}

/** 解码后的全景图及其原始未下采样像素尺寸。 */
internal data class DecodedPanorama(
    val bitmap: Bitmap,
    val sourceWidth: Int,
    val sourceHeight: Int,
)

/**
 * 岛屿地图缓存仓库（`<piRoot>/cache/islands/<island_id>/`）。
 *
 * 职责：
 * - 严格路径与 `island_id` 校验（防穿越）
 * - OOM 安全 `pano_rect.png` 解码（`inSampleSize` 限幅 `<= 2048px`）
 * - 原子写入 `user_overrides.json`（临时文件 `fsync` + 原子替换，`revision` 单调递增）
 * - 离线 SAF `.zip` 导出/导入（白名单 7 文件、`<= 64 MiB`、canonical 路径防 zip-slip）
 */
class IslandMapRepository(
    private val piRootProvider: () -> File?,
) {
    constructor(piRoot: File) : this({ piRoot })

    private val saveLock = Any()

    fun islandsRootOrNull(): File? = piRootProvider()?.let { islandsRoot(it) }

    fun islandDirOrNull(islandId: String): File? {
        if (!isSafeIslandId(islandId)) return null
        val root = islandsRootOrNull() ?: return null
        return resolveSafeIslandDir(root, islandId)
    }

    fun listIslands(): List<IslandSummary> {
        val root = islandsRootOrNull() ?: return emptyList()
        if (!root.isDirectory) return emptyList()
        val dirs = root.listFiles().orEmpty()
            .filter { it.isDirectory && !it.name.startsWith(".") && isSafeIslandId(it.name) }
            .sortedBy { it.name }
        val result = ArrayList<IslandSummary>(dirs.size)
        for (dir in dirs) {
            val hasAnyKnownFile = ALLOWED_ISLAND_FILES.any {
                val f = File(dir, it)
                f.isFile || AtomicFileStore.backupFileFor(f).isFile
            }
            if (!hasAnyKnownFile) continue
            val id = dir.name
            val meta = readMetaFile(File(dir, FILE_PANO_META), fallbackId = id)
            val objects = readObjectsFile(File(dir, FILE_OBJECTS))
            val overrides = readOverridesFile(File(dir, FILE_USER_OVERRIDES), fallbackId = id)
            val merged = IslandTargetFilter.mergeObjects(objects, overrides)
            result += IslandSummary(
                islandId = id,
                displayName = meta.displayName.ifBlank { id },
                objectCount = merged.size,
                treeCount = merged.count { it.isTree },
                overrideRevision = overrides.revision,
                includeZoneCount = overrides.includeZones.size,
                excludeZoneCount = overrides.excludeZones.size,
                updatedAt = meta.updatedAt,
                hasPanorama = File(dir, FILE_PANO_RECT).isFile,
            )
        }
        return result.sortedWith(
            compareByDescending<IslandSummary> { it.updatedAt }.thenBy { it.islandId },
        )
    }

    fun loadMeta(islandId: String): IslandMeta? {
        val dir = islandDirOrNull(islandId) ?: return null
        val file = File(dir, FILE_PANO_META)
        if (!file.isFile) return null
        return readMetaFile(file, fallbackId = islandId)
    }

    fun loadObjects(islandId: String): List<MapObject> {
        val dir = islandDirOrNull(islandId) ?: return emptyList()
        return readObjectsFile(File(dir, FILE_OBJECTS))
    }

    fun loadOverrides(islandId: String): UserMapOverrides {
        val dir = islandDirOrNull(islandId)
            ?: return UserMapOverrides(islandId = islandId)
        return readOverridesFile(File(dir, FILE_USER_OVERRIDES), fallbackId = islandId)
    }

    fun loadDailyProgress(
        islandId: String,
        expectedGameDay: String = computeGameDayKeyUtc8(),
    ): DailyProgress {
        val dir = islandDirOrNull(islandId) ?: return DailyProgress(gameDay = expectedGameDay)
        val file = File(dir, FILE_DAILY_PROGRESS)
        val decoded = readAtomicJsonOrNull(file, FILE_DAILY_PROGRESS, islandId) { raw ->
            json.decodeFromString(DailyProgress.serializer(), raw)
        } ?: return DailyProgress(gameDay = expectedGameDay)
        return if (decoded.gameDay == expectedGameDay) {
            decoded
        } else {
            DailyProgress(gameDay = expectedGameDay, completedIds = emptySet(), shakenIds = emptyList())
        }
    }

    /** Writes an atomic snapshot of existing `user_overrides.json` before automated MCP mutation. */
    fun backupOverrides(islandId: String): File? {
        val dir = islandDirOrNull(islandId) ?: return null
        synchronized(saveLock) {
            val src = File(dir, FILE_USER_OVERRIDES)
            if (!src.isFile) return null
            val dst = File(dir, FILE_OVERRIDES_BACKUP)
            return runCatching {
                AtomicFileStore.writeBytesAtomicOrThrow(target = dst, bytes = src.readBytes(), maintainBackup = false)
                dst
            }.onFailure {
                Timber.w(it, "Failed to back up %s for island %s", FILE_USER_OVERRIDES, islandId)
            }.getOrNull()
        }
    }

    fun loadCalibration(islandId: String): IslandNavCalibration? {
        val dir = islandDirOrNull(islandId) ?: return null
        val file = File(dir, FILE_CALIBRATION)
        return readAtomicJsonOrNull(file, FILE_CALIBRATION, islandId) { raw ->
            json.decodeFromString(IslandNavCalibration.serializer(), raw)
        }
    }

    fun loadMinimapState(islandId: String): MinimapStateSnapshot? {
        val dir = islandDirOrNull(islandId) ?: return null
        val file = File(dir, FILE_MINIMAP_STATE)
        return readMinimapStateFile(file, logIslandId = islandId)
    }

    /**
     * 扫描 `<piRoot>/cache/islands/` 下所有安全子目录的 `minimap_state.json`，
     * 返回当前磁盘上的 `(maxUpdatedAtMs, maxLastModified)` 水位线（无任何快照时返回 `0L to Long.MIN_VALUE`）。
     * 用于在手动选岛或导入新岛时定格历史快照水位，防止旧的静态 `phase="ready"` 兄弟岛反向劫持当前视图。
     */
    fun readMaxMinimapWatermark(): Pair<Long, Long> {
        val root = islandsRootOrNull() ?: return 0L to Long.MIN_VALUE
        if (!root.isDirectory) return 0L to Long.MIN_VALUE
        var maxUpdatedAtMs = 0L
        var maxLastModified = Long.MIN_VALUE
        for (dir in root.listFiles().orEmpty()) {
            val dirName = dir.name
            if (dirName.startsWith(".") || !dir.isDirectory || !isSafeIslandId(dirName)) continue
            val stateFile = File(dir, FILE_MINIMAP_STATE)
            val backupFile = AtomicFileStore.backupFileFor(stateFile)
            if (!stateFile.isFile && !backupFile.isFile) continue
            val mtime = maxOf(
                if (stateFile.isFile) stateFile.lastModified() else Long.MIN_VALUE,
                if (backupFile.isFile) backupFile.lastModified() else Long.MIN_VALUE,
            )
            if (mtime > maxLastModified) {
                maxLastModified = mtime
            }
            val parsed = readMinimapStateFile(stateFile, logIslandId = dirName) ?: continue
            if (parsed.updatedAtMs > maxUpdatedAtMs) {
                maxUpdatedAtMs = parsed.updatedAtMs
            }
        }
        return maxUpdatedAtMs to maxLastModified
    }

    /**
     * 读取当前岛屿及同级岛屿目录中最新活跃的 `minimap_state.json`。
     *
     * C++20 Agent 将每个岛屿的实时快照写入各自的 `cache/islands/<island_id>/minimap_state.json`，
     * 跨岛切换或首次新建 `isle_<dhash>` 缓存目录时需轻量扫描同级安全目录：
     * 结合当前岛基线与选岛时刻水位线 `[minSiblingUpdatedAtMs, minSiblingFileMtimeMs]`，
     * 仅对 `lastModified() >= effMinMtime` 的同级文件解析 JSON，并在其 `updatedAtMs > effMinUpdatedAt` 且
     * 处于活跃态（`status != "idle" || phase == "ready"`）时返回该同级快照（保证 `islandId` 非空且安全）。
     */
    fun loadLatestActiveMinimapState(
        currentIslandId: String,
        minSiblingUpdatedAtMs: Long = 0L,
        minSiblingFileMtimeMs: Long = Long.MIN_VALUE,
    ): MinimapStateSnapshot? {
        val currentFile = islandDirOrNull(currentIslandId)?.let { File(it, FILE_MINIMAP_STATE) }
        val currentSnap = if (currentFile != null) {
            readMinimapStateFile(currentFile, logIslandId = currentIslandId)
        } else {
            null
        }
        val currentFileMtime = if (currentSnap != null && currentFile != null) {
            currentFile.lastModified()
        } else {
            Long.MIN_VALUE
        }
        val baselineUpdatedAtMs = currentSnap?.updatedAtMs ?: 0L
        val effMinUpdatedAt = maxOf(baselineUpdatedAtMs, minSiblingUpdatedAtMs)
        val effMinMtime = maxOf(currentFileMtime, minSiblingFileMtimeMs)

        val root = islandsRootOrNull() ?: return currentSnap
        if (!root.isDirectory) return currentSnap

        var bestSibling: MinimapStateSnapshot? = null
        var bestUpdatedAtMs = effMinUpdatedAt
        var bestFileMtime = effMinMtime

        for (dir in root.listFiles().orEmpty()) {
            val dirName = dir.name
            if (dirName == currentIslandId || dirName.startsWith(".") || !dir.isDirectory) continue
            if (!isSafeIslandId(dirName)) continue
            val candidateFile = File(dir, FILE_MINIMAP_STATE)
            val candidateBak = AtomicFileStore.backupFileFor(candidateFile)
            if (!candidateFile.isFile && !candidateBak.isFile) continue
            val mtime = maxOf(
                if (candidateFile.isFile) candidateFile.lastModified() else Long.MIN_VALUE,
                if (candidateBak.isFile) candidateBak.lastModified() else Long.MIN_VALUE,
            )
            // 仅按文件 mtime 轻量剪枝：严格早于基线/水位线的历史目录无需读取 JSON
            if (mtime < effMinMtime) continue
            val parsed = readMinimapStateFile(candidateFile, logIslandId = dirName) ?: continue
            val isActive = !parsed.status.equals("idle", ignoreCase = true) ||
                parsed.phase.equals(PanoCacheTracker.PHASE_READY, ignoreCase = true)
            if (!isActive) continue
            if (parsed.updatedAtMs <= effMinUpdatedAt) continue
            val beatsBest = bestSibling == null ||
                parsed.updatedAtMs > bestUpdatedAtMs ||
                (parsed.updatedAtMs == bestUpdatedAtMs && mtime > bestFileMtime)
            if (beatsBest) {
                val normalizedId = parsed.islandId.trim()
                    .takeIf { it.isNotEmpty() && isSafeIslandId(it) }
                    ?: dirName
                bestSibling = if (parsed.islandId == normalizedId) parsed else parsed.copy(islandId = normalizedId)
                bestUpdatedAtMs = parsed.updatedAtMs
                bestFileMtime = mtime
            }
        }
        return bestSibling ?: currentSnap
    }

    private fun readMinimapStateFile(file: File, logIslandId: String): MinimapStateSnapshot? =
        readAtomicJsonOrNull(file, FILE_MINIMAP_STATE, logIslandId) { raw ->
            json.decodeFromString(MinimapStateSnapshot.serializer(), raw)
        }

    fun loadGrid(islandId: String): IslandGridData? {
        val dir = islandDirOrNull(islandId) ?: return null
        val file = File(dir, FILE_GRID_BIN)
        if (!file.isFile) return null
        return runCatching { parseGridBin(file.readBytes()) }
            .onFailure { Timber.w(it, "Failed to parse %s for island %s", FILE_GRID_BIN, islandId) }
            .getOrNull()
    }

    /** 校验岛屿 `generation.json` 与 `elevation.bin` 一致性（NAV-04）。 */
    fun verifyIslandCache(islandId: String): IslandCacheVerificationResult {
        if (!isSafeIslandId(islandId)) {
            return IslandCacheVerificationResult(valid = false, reason = "Unsafe island_id: $islandId", needsRebuild = false)
        }
        val dir = islandDirOrNull(islandId)
            ?: return IslandCacheVerificationResult(valid = false, reason = "Island directory unavailable", needsRebuild = false)
        if (!dir.isDirectory) {
            return IslandCacheVerificationResult(valid = false, reason = "Island directory not found", needsRebuild = false)
        }
        return IslandGenerationValidator.verifyIslandDirectory(dir, expectedIslandId = islandId)
    }

    fun loadIslandBundle(islandId: String): IslandMapBundle? {
        if (!isSafeIslandId(islandId)) return null
        val dir = islandDirOrNull(islandId) ?: return null
        if (!dir.isDirectory) return null
        val verification = IslandGenerationValidator.verifyIslandDirectory(dir, expectedIslandId = islandId)
        if (!verification.valid) {
            Timber.w(
                "Refusing inconsistent island cache for %s (%s); please rebuild map cache",
                islandId,
                verification.reason,
            )
            return null
        }
        val meta = readMetaFile(File(dir, FILE_PANO_META), fallbackId = islandId)
        val objects = readObjectsFile(File(dir, FILE_OBJECTS))
        val overrides = readOverridesFile(File(dir, FILE_USER_OVERRIDES), fallbackId = islandId)
        val progress = loadDailyProgress(islandId)
        val calibration = loadCalibration(islandId)
        val live = loadMinimapState(islandId)
        val grid = loadGrid(islandId)
        return IslandMapBundle(
            islandId = islandId,
            meta = meta,
            objects = objects,
            overrides = overrides,
            dailyProgress = progress,
            calibration = calibration,
            minimapState = live,
            grid = grid,
            hasPanorama = File(dir, FILE_PANO_RECT).isFile,
        )
    }

    /**
     * 轻量读取指定岛屿的全景缓存校验戳（`pano_meta.json` 更新时间/分辨率 + `pano_rect.png` 文件属性）。
     * 用于 4Hz 轮询中低开销检测建图/增量更新导致的磁盘全景替换，不触发 PNG 像素解码。
     */
    fun readPanoCacheStamp(islandId: String): PanoCacheStamp? {
        val dir = islandDirOrNull(islandId) ?: return null
        if (!dir.isDirectory) return null
        val metaFile = File(dir, FILE_PANO_META)
        val panoFile = File(dir, FILE_PANO_RECT)
        if (!metaFile.isFile && !panoFile.isFile) return null
        val meta = if (metaFile.isFile) readMetaFile(metaFile, fallbackId = islandId) else null
        val metaUpdatedAt = parseMetaUpdatedAtEpochSec(meta?.updatedAt.orEmpty())
        val panoLastMod = if (panoFile.isFile) panoFile.lastModified() else 0L
        val panoLen = if (panoFile.isFile) panoFile.length() else 0L
        return PanoCacheStamp(
            islandId = islandId,
            metaUpdatedAt = metaUpdatedAt,
            panoFileLastModified = panoLastMod,
            panoFileLength = panoLen,
            panoW = meta?.panoW ?: 0,
            panoH = meta?.panoH ?: 0,
        )
    }

    /**
     * OOM 安全解码 `pano_rect.png`：先探测尺寸，再以 2 的幂 `inSampleSize` 缩放至最长边 `<= maxSidePx`。
     * 使用 `RGB_565` 降低约一半显存占用（小地图底图无透明需求）。
     */
    fun decodePanoramaBitmap(
        islandId: String,
        maxSidePx: Int = MAX_PANO_SIDE_PX,
    ): Bitmap? = decodePanoramaWithBounds(islandId, maxSidePx)?.bitmap

    internal fun decodePanoramaWithBounds(
        islandId: String,
        maxSidePx: Int = MAX_PANO_SIDE_PX,
    ): DecodedPanorama? {
        val dir = islandDirOrNull(islandId) ?: return null
        val file = File(dir, FILE_PANO_RECT)
        if (!file.isFile) return null
        val safeMax = maxSidePx.coerceIn(256, 4096)
        val bounds = BitmapFactory.Options().apply { inJustDecodeBounds = true }
        BitmapFactory.decodeFile(file.absolutePath, bounds)
        val outW = bounds.outWidth
        val outH = bounds.outHeight
        if (outW <= 0 || outH <= 0) return null
        val sample = computeInSampleSize(outW, outH, safeMax)
        val decodeOpts = BitmapFactory.Options().apply {
            inSampleSize = sample
            inPreferredConfig = Bitmap.Config.RGB_565
        }
        return try {
            val bmp = BitmapFactory.decodeFile(file.absolutePath, decodeOpts) ?: return null
            DecodedPanorama(bitmap = bmp, sourceWidth = outW, sourceHeight = outH)
        } catch (oom: OutOfMemoryError) {
            Timber.e(oom, "OOM decoding panorama for island %s (%dx%d)", islandId, outW, outH)
            null
        }
    }

    /**
     * 原子写入 `<piRoot>/cache/islands/<island_id>/user_overrides.json`。
     * 默认以 `expectedRevision = overrides.revision` 做基线乐观锁校验：若磁盘版本与基线不符，
     * 抛 [OverrideRevisionConflictException] 拒绝以旧快照静默覆写较新版本；校验通过后将 `revision`
     * 单调递增为 `diskRevision + 1`，先写入同目录 `user_overrides.json.tmp` 并 `fsync`，再原子替换目标文件。
     */
    @Throws(IOException::class)
    fun saveOverrides(
        islandId: String,
        overrides: UserMapOverrides,
        expectedRevision: Long? = overrides.revision.coerceAtLeast(0L),
    ): UserMapOverrides {
        require(isSafeIslandId(islandId)) { "Unsafe island_id rejected: $islandId" }
        val root = islandsRootOrNull()
            ?: throw IOException("PI root directory is not initialized")
        synchronized(saveLock) {
            val dir = resolveSafeIslandDir(root, islandId)
            if (!dir.exists() && !dir.mkdirs()) {
                throw IOException("Failed to create island cache directory: ${dir.name}")
            }
            val target = File(dir, FILE_USER_OVERRIDES)
            val currentDisk = readOverridesForWriteLocked(dir = dir, target = target, islandId = islandId)
            val diskRevision = currentDisk.revision.coerceAtLeast(0L)
            if (expectedRevision != null && diskRevision != expectedRevision) {
                throw OverrideRevisionConflictException(
                    islandId = islandId,
                    expectedRevision = expectedRevision,
                    actualRevision = diskRevision,
                    latestOverrides = currentDisk,
                )
            }
            val nextRevision = diskRevision + 1L
            val sanitized = overrides.copy(
                schemaVersion = MapFilterConstants.SCHEMA_VERSION,
                revision = nextRevision,
                islandId = islandId,
                zoneMode = overrides.zoneMode.ifBlank { MapFilterConstants.ZONE_MODE_INCLUDE_ONLY_IF_NONEMPTY },
                includeZones = overrides.includeZones.map { it.normalized() },
                excludeZones = overrides.excludeZones.map { it.normalized() },
                excludedIds = overrides.excludedIds.distinct(),
                forceIncludedIds = overrides.forceIncludedIds.distinct(),
                customNodes = overrides.customNodes.distinctBy { it.id },
                typeOverrides = overrides.typeOverrides.filterValues { it in MapSpecies.ALL },
                cellOverrides = overrides.cellOverrides
                    .filter { it.kind in CellOverrideKind.ALL }
                    .associateBy { it.gx to it.gy }
                    .values
                    .toList(),
                runtimeFalsePositives = overrides.runtimeFalsePositives.distinct(),
                startPoints = overrides.startPoints
                    .filter { it.taskTag.isNotBlank() }
                    .associateBy { it.taskTag.lowercase() }
                    .values
                    .toList(),
            )
            val encoded = json.encodeToString(UserMapOverrides.serializer(), sanitized) + "\n"
            AtomicFileStore.writeTextAtomicOrThrow(
                target = target,
                content = encoded,
                maintainBackup = true,
                existingValidator = { raw ->
                    runCatching { json.decodeFromString(UserMapOverrides.serializer(), raw) }.isSuccess
                },
            )
            return sanitized
        }
    }

    /**
     * 基于 [expectedRevision] 乐观锁原子提交增量变更：若磁盘版本与期望一致则直接写入；
     * 若并发编辑导致版本推进，则基于最新磁盘快照重放 [transform] 并重试（最多 [maxRetries] 次），
     * 合并编辑器与 250ms 浮窗轮询间的非冲突修改。
     */
    @Throws(IOException::class)
    fun updateOverridesOptimistically(
        islandId: String,
        expectedRevision: Long,
        optimisticSnapshot: UserMapOverrides,
        maxRetries: Int = 3,
        transform: (UserMapOverrides) -> UserMapOverrides,
    ): UserMapOverrides {
        var attemptBaseRev = expectedRevision.coerceAtLeast(0L)
        var candidate = optimisticSnapshot
        var lastConflict: OverrideRevisionConflictException? = null
        repeat(maxRetries.coerceAtLeast(1)) {
            try {
                return saveOverrides(islandId, candidate, expectedRevision = attemptBaseRev)
            } catch (conflict: OverrideRevisionConflictException) {
                lastConflict = conflict
                attemptBaseRev = conflict.actualRevision
                candidate = transform(conflict.latestOverrides)
            }
        }
        throw lastConflict ?: IOException("Failed to persist overrides for island $islandId")
    }

    /**
     * U09：岛屿 ZIP 导出结果，记录写入文件数与非便携路径提示（如 `generation.json` 含本机 `bpp_source_root`）。
     */
    data class ExportIslandZipReport(
        val islandId: String,
        val exportedFiles: Int,
        val includedGenerationJson: Boolean,
        val warningNote: String? = null,
    )

    /**
     * 离线导出单个岛屿缓存 `.zip`（包含 `generation.json` 等白名单文件），并检查是否存在非便携 `bpp_source_root` 警告。
     * 绝不修改随机 `island_id`。
     */
    @Throws(IOException::class)
    fun exportIslandZipWithReport(islandId: String, output: OutputStream): ExportIslandZipReport = output.use { out ->
        require(isSafeIslandId(islandId)) { "Unsafe island_id rejected: $islandId" }
        val dir = islandDirOrNull(islandId)
            ?: throw IOException("PI root directory is not initialized")
        if (!dir.isDirectory) {
            return@use ExportIslandZipReport(
                islandId = islandId,
                exportedFiles = 0,
                includedGenerationJson = false,
                warningNote = null,
            )
        }
        val buffer = ByteArray(IO_BUFFER_SIZE)
        var count = 0
        var includedGenerationJson = false
        var warningNote: String? = null
        ZipOutputStream(out).use { zip ->
            for (name in ALLOWED_ISLAND_FILES.sorted()) {
                val file = File(dir, name)
                if (!file.isFile) continue
                val canonDir = dir.canonicalFile
                val canonFile = file.canonicalFile
                val prefix = canonDir.path.trimEnd(File.separatorChar) + File.separator
                if (!canonFile.path.startsWith(prefix)) {
                    throw UnsafeZipEntryException("Source file escapes island directory: $name")
                }
                if (name == FILE_GENERATION) {
                    includedGenerationJson = true
                    warningNote = detectNonPortableSourceRootWarning(canonFile)
                }
                zip.putNextEntry(ZipEntry("$islandId/$name"))
                canonFile.inputStream().use { input ->
                    while (true) {
                        val read = input.read(buffer)
                        if (read <= 0) break
                        zip.write(buffer, 0, read)
                    }
                }
                zip.closeEntry()
                count++
            }
        }
        if (warningNote != null) {
            Timber.w("Island export [%s]: %s", islandId, warningNote)
        }
        ExportIslandZipReport(
            islandId = islandId,
            exportedFiles = count,
            includedGenerationJson = includedGenerationJson,
            warningNote = warningNote,
        )
    }

    /** 检查 `generation.json` 中是否携带非便携本机路径字段 `bpp_source_root`。 */
    private fun detectNonPortableSourceRootWarning(generationFile: File): String? {
        val raw = runCatching { generationFile.readText(Charsets.UTF_8) }.getOrNull() ?: return null
        val obj = runCatching { json.parseToJsonElement(raw) as? JsonObject }.getOrNull() ?: return null
        val sourceRoot = obj["bpp_source_root"]?.let { el ->
            (el as? kotlinx.serialization.json.JsonPrimitive)?.content?.trim()
        }.orEmpty()
        if (sourceRoot.isEmpty()) return null
        return "generation.json contains non-portable local bpp_source_root ('$sourceRoot'); importing on another device keeps island_id unchanged but cannot resolve that host path."
    }

    /** 兼容既有 Int 返回值的导出入口（委托至 [exportIslandZipWithReport]）。 */
    @Throws(IOException::class)
    fun exportIslandZip(islandId: String, output: OutputStream): Int =
        exportIslandZipWithReport(islandId, output).exportedFiles

    /**
     * 离线导入岛屿缓存 `.zip`：
     * - 逐条目校验路径穿越（拒绝 `..`、绝对路径、盘符、NUL 及 canonical 逃逸）
     * - 严格限制解压总量 `<= 64 MiB` 与条目数 `<= 64`
     * - 仅落地 [ALLOWED_ISLAND_FILES] 内的 7 个白名单文件
     * - 兼容扁平 zip 与单层 `<island_id>/...` 包裹布局
     * - 落盘前执行整包一致性预检（JSON/grid.bin/PNG 头校验、island_id 一致性、含几何文件必带 pano_meta.json）
     * - 覆写前完整备份原岛屿目录，任一写入失败整岛回滚不留半新半旧状态
     */
    @Throws(IOException::class)
    fun importIslandZip(
        input: InputStream,
        targetIslandIdOverride: String? = null,
    ): ImportedIslandResult = importIslandZipInternal(input, targetIslandIdOverride, ::defaultWriteIslandFile)

    @Throws(IOException::class)
    internal fun importIslandZipInternal(
        input: InputStream,
        targetIslandIdOverride: String? = null,
        writeFile: (File, ByteArray) -> Unit = ::defaultWriteIslandFile,
    ): ImportedIslandResult = input.use { stream ->
        if (targetIslandIdOverride != null && !isSafeIslandId(targetIslandIdOverride)) {
            throw IllegalArgumentException("Unsafe target island_id rejected: $targetIslandIdOverride")
        }
        val root = islandsRootOrNull()
            ?: throw IOException("PI root directory is not initialized")
        root.mkdirs()
        val staging = File(root, ".import_${UUID.randomUUID()}")
        staging.mkdirs()
        val canonStaging = staging.canonicalFile
        val buffer = ByteArray(IO_BUFFER_SIZE)
        val extractedRelPaths = mutableListOf<String>()
        var entryCount = 0
        var totalBytes = 0L

        try {
            ZipInputStream(stream).use { zip ->
                while (true) {
                    val entry = zip.nextEntry ?: break
                    entryCount++
                    if (entryCount > MAX_ZIP_ENTRIES) {
                        throw UnsafeZipEntryException("Zip entry count exceeds limit ($MAX_ZIP_ENTRIES)")
                    }
                    val rawName = entry.name
                    if (entry.isDirectory) {
                        if (rawName.trim('/', '\\').isNotEmpty()) {
                            ZipSafety.resolveSafeTarget(canonStaging, rawName)
                        }
                        zip.closeEntry()
                        continue
                    }
                    val clean = ZipSafety.sanitizeEntryName(rawName)
                    val stagedDest = ZipSafety.resolveSafeTarget(canonStaging, clean)
                    val segments = clean.split('/')
                    if (segments.firstOrNull() == "__MACOSX") {
                        zip.closeEntry()
                        continue
                    }
                    // 仅允许 0 层（扁平）或 1 层（<island_id>/<file>）结构中的白名单文件
                    val fileName = segments.last()
                    if (segments.size > 2 || fileName !in ALLOWED_ISLAND_FILES) {
                        zip.closeEntry()
                        continue
                    }
                    if (segments.size == 2 && !isSafeIslandId(segments[0])) {
                        throw UnsafeZipEntryException("Unsafe island folder in zip: ${segments[0]}")
                    }
                    stagedDest.parentFile?.mkdirs()
                    FileOutputStream(stagedDest).use { out ->
                        while (true) {
                            val read = zip.read(buffer)
                            if (read <= 0) break
                            totalBytes += read
                            if (totalBytes > MAX_ZIP_BYTES) {
                                throw UnsafeZipEntryException("Zip size exceeds 64 MiB limit")
                            }
                            out.write(buffer, 0, read)
                        }
                    }
                    extractedRelPaths += clean
                    zip.closeEntry()
                }
            }

            if (extractedRelPaths.isEmpty()) {
                throw IOException("No valid island cache files found in archive")
            }

            val topFolders = extractedRelPaths
                .mapNotNull { path -> path.split('/').takeIf { it.size == 2 }?.first() }
                .distinct()
            val hasRootFiles = extractedRelPaths.any { '/' !in it }
            if (topFolders.size > 1 || (topFolders.isNotEmpty() && hasRootFiles)) {
                throw UnsafeZipEntryException("Archive must contain a single island cache")
            }

            val sourceDir = if (topFolders.size == 1) File(canonStaging, topFolders[0]) else canonStaging
            val stagedFiles = ALLOWED_ISLAND_FILES.sorted().mapNotNull { name ->
                File(sourceDir, name).takeIf { it.isFile }?.let { name to it }
            }
            if (stagedFiles.isEmpty()) {
                throw IOException("No valid island cache files found in archive")
            }

            // 整包一致性预检：在触碰任何目标目录文件前验证归属、完整性与全部文件格式
            val resolvedId = precheckStagedIslandArchive(
                sourceDir = sourceDir,
                stagedNames = stagedFiles.mapTo(HashSet()) { it.first },
                topFolder = topFolders.singleOrNull(),
                targetIslandIdOverride = targetIslandIdOverride,
            )

            val targetDir = resolveSafeIslandDir(root, resolvedId)
            val canonTargetDir = targetDir.canonicalFile
            val stagedMap = stagedFiles.toMap()
            val isFullMapReplace = FILE_PANO_META in stagedMap

            val imported = mutableListOf<String>()
            synchronized(saveLock) {
                val targetExisted = canonTargetDir.isDirectory
                val backupDir = File(root, ".import_backup_${UUID.randomUUID()}")
                var mutationStarted = false
                var committed = false
                var rollbackSucceeded = false
                try {
                    if (targetExisted) {
                        backupDir.mkdirs()
                        canonTargetDir.listFiles().orEmpty().filter { it.isFile }.forEach { existing ->
                            val raw = existing.readBytes()
                            val bakDst = File(backupDir, existing.name)
                            if (raw.isNotEmpty()) {
                                AtomicFileStore.writeBytesAtomicOrThrow(bakDst, raw, maintainBackup = false)
                            } else {
                                bakDst.writeBytes(raw)
                            }
                        }
                    } else if (!canonTargetDir.mkdirs() && !canonTargetDir.isDirectory) {
                        throw IOException("Failed to create destination island directory")
                    }

                    mutationStarted = true
                    for ((name, src) in stagedFiles) {
                        val dest = ZipSafety.resolveSafeTarget(canonTargetDir, name)
                        writeFile(dest, src.readBytes())
                        imported += name
                    }
                    // 完整地图包覆写时清理未包含的旧代次几何文件，避免新 pano_meta 混搭旧 grid/pano/objects
                    if (isFullMapReplace) {
                        for (baseFile in BASE_MAP_FILES) {
                            if (baseFile !in stagedMap) {
                                val obsolete = File(canonTargetDir, baseFile)
                                if ((obsolete.isFile || AtomicFileStore.backupFileFor(obsolete).isFile) &&
                                    !AtomicFileStore.deleteWithBackup(obsolete)
                                ) {
                                    throw IOException("Failed to remove stale island file: $baseFile")
                                }
                            }
                        }
                    }
                    committed = true
                } catch (t: Throwable) {
                    if (mutationStarted) {
                        rollbackSucceeded = rollbackIslandDirectory(
                            targetDir = canonTargetDir,
                            backupDir = backupDir,
                            targetExisted = targetExisted,
                        )
                    }
                    throw if (t is IOException) t else IOException("Failed to import island archive: ${t.message}", t)
                } finally {
                    if (committed || !mutationStarted || rollbackSucceeded) {
                        backupDir.deleteRecursively()
                    } else {
                        Timber.e("Island import rollback incomplete; preserving backup at %s", backupDir.absolutePath)
                    }
                }
            }
            return@use ImportedIslandResult(islandId = resolvedId, importedFiles = imported)
        } finally {
            staging.deleteRecursively()
        }
    }

    /** 整包一致性预检：任一白名单文件格式损坏、归属冲突或几何缺 pano_meta.json 即在落盘前拒绝。 */
    @Throws(IOException::class)
    private fun precheckStagedIslandArchive(
        sourceDir: File,
        stagedNames: Set<String>,
        topFolder: String?,
        targetIslandIdOverride: String?,
    ): String {
        val hasGeometryFiles = stagedNames.any { it in BASE_MAP_FILES }
        if (hasGeometryFiles && FILE_PANO_META !in stagedNames) {
            throw IOException("Incomplete island archive: geometry files require $FILE_PANO_META")
        }

        var parsedMeta: IslandMeta? = null
        var metaId = ""
        if (FILE_PANO_META in stagedNames) {
            val metaFile = File(sourceDir, FILE_PANO_META)
            val element = try {
                json.parseToJsonElement(metaFile.readText(Charsets.UTF_8))
            } catch (e: Exception) {
                throw IOException("Corrupt $FILE_PANO_META in archive: ${e.message}", e)
            }
            if (element !is JsonObject) {
                throw IOException("Invalid $FILE_PANO_META: expected JSON object")
            }
            metaId = (element["island_id"] as? JsonPrimitive)?.content?.trim().orEmpty()
            if (metaId.isNotEmpty() && !isSafeIslandId(metaId)) {
                throw UnsafeZipEntryException("Unsafe island_id in archive metadata: $metaId")
            }
            if (topFolder != null && metaId.isNotEmpty() && topFolder != metaId && targetIslandIdOverride == null) {
                throw IOException("Archive folder '$topFolder' does not match $FILE_PANO_META island_id '$metaId'")
            }
            val gridW = (element["grid_w"] as? JsonPrimitive)?.intOrNull
            val gridH = (element["grid_h"] as? JsonPrimitive)?.intOrNull
            val tileSize = (element["tile_size_px"] as? JsonPrimitive)?.floatOrNull
            if ((gridW != null && gridW <= 0) || (gridH != null && gridH <= 0) ||
                (tileSize != null && (!tileSize.isFinite() || tileSize <= 0f))
            ) {
                throw IOException("Invalid geometry dimensions in $FILE_PANO_META")
            }
            parsedMeta = IslandMeta(
                islandId = metaId,
                displayName = (element["display_name"] as? JsonPrimitive)?.content.orEmpty(),
                tileSizePx = tileSize ?: 32f,
                gridW = gridW ?: 64,
                gridH = gridH ?: 64,
                panoW = (element["pano_w"] as? JsonPrimitive)?.intOrNull ?: 0,
                panoH = (element["pano_h"] as? JsonPrimitive)?.intOrNull ?: 0,
            )
        }

        val resolvedId = when {
            targetIslandIdOverride != null -> targetIslandIdOverride
            metaId.isNotEmpty() -> metaId
            topFolder != null -> topFolder
            else -> throw IOException("Unable to determine island_id from archive")
        }
        if (!isSafeIslandId(resolvedId)) {
            throw UnsafeZipEntryException("Unsafe island_id in archive metadata: $resolvedId")
        }

        if (FILE_OBJECTS in stagedNames) {
            val objectsFile = File(sourceDir, FILE_OBJECTS)
            try {
                val el = json.parseToJsonElement(objectsFile.readText(Charsets.UTF_8))
                val arr = when (el) {
                    is JsonArray -> el
                    is JsonObject -> el["objects"] as? JsonArray
                    else -> null
                } ?: throw IOException("Invalid $FILE_OBJECTS: expected JSON array")
                json.decodeFromJsonElement(ListSerializer(MapObject.serializer()), arr)
            } catch (e: IOException) {
                throw e
            } catch (e: Exception) {
                throw IOException("Corrupt $FILE_OBJECTS in archive: ${e.message}", e)
            }
        }

        if (FILE_USER_OVERRIDES in stagedNames) {
            val overridesFile = File(sourceDir, FILE_USER_OVERRIDES)
            val decoded = try {
                json.decodeFromString(UserMapOverrides.serializer(), overridesFile.readText(Charsets.UTF_8))
            } catch (e: Exception) {
                throw IOException("Corrupt $FILE_USER_OVERRIDES in archive: ${e.message}", e)
            }
            val overrideId = decoded.islandId.trim()
            if (overrideId.isNotEmpty() && targetIslandIdOverride == null && overrideId != resolvedId) {
                throw IOException("$FILE_USER_OVERRIDES island_id '$overrideId' does not match archive island_id '$resolvedId'")
            }
        }

        if (FILE_CALIBRATION in stagedNames) {
            validateJsonObjectFile(File(sourceDir, FILE_CALIBRATION), FILE_CALIBRATION)
        }
        if (FILE_DAILY_PROGRESS in stagedNames) {
            validateJsonObjectFile(File(sourceDir, FILE_DAILY_PROGRESS), FILE_DAILY_PROGRESS)
        }

        if (FILE_GRID_BIN in stagedNames) {
            val grid = parseGridBin(File(sourceDir, FILE_GRID_BIN).readBytes())
                ?: throw IOException("Corrupt $FILE_GRID_BIN in archive")
            if (parsedMeta != null && (grid.width != parsedMeta.gridW || grid.height != parsedMeta.gridH)) {
                throw IOException(
                    "$FILE_GRID_BIN dimensions (${grid.width}x${grid.height}) do not match $FILE_PANO_META (${parsedMeta.gridW}x${parsedMeta.gridH})",
                )
            }
        }

        if (FILE_PANO_RECT in stagedNames) {
            val pngBytes = File(sourceDir, FILE_PANO_RECT).readBytes()
            if (!isValidPngHeader(pngBytes)) {
                throw IOException("Corrupt $FILE_PANO_RECT in archive: invalid PNG header")
            }
        }

        if (FILE_TERRAIN_ZONES_BIN in stagedNames) {
            val tzBytes = File(sourceDir, FILE_TERRAIN_ZONES_BIN).readBytes()
            if (!isValidTerrainZonesHeader(tzBytes, parsedMeta?.gridW, parsedMeta?.gridH)) {
                throw IOException("Corrupt or mismatched $FILE_TERRAIN_ZONES_BIN in archive")
            }
        }

        if (FILE_GENERATION in stagedNames || FILE_ELEVATION_BIN in stagedNames) {
            val check = IslandGenerationValidator.verifyIslandDirectory(
                dir = sourceDir,
                expectedIslandId = if (targetIslandIdOverride == null) resolvedId else null,
            )
            if (!check.valid) {
                throw IOException("Inconsistent island generation/elevation cache: ${check.reason}")
            }
        }

        return resolvedId
    }

    private fun validateJsonObjectFile(file: File, label: String) {
        val element = try {
            json.parseToJsonElement(file.readText(Charsets.UTF_8))
        } catch (e: Exception) {
            throw IOException("Corrupt $label in archive: ${e.message}", e)
        }
        if (element !is JsonObject) {
            throw IOException("Invalid $label in archive: expected JSON object")
        }
    }

    private fun rollbackIslandDirectory(
        targetDir: File,
        backupDir: File,
        targetExisted: Boolean,
    ): Boolean {
        return runCatching {
            if (!targetExisted) {
                targetDir.deleteRecursively()
            } else {
                val backedUpFiles = backupDir.listFiles().orEmpty().filter { it.isFile }
                val backedUpNames = backedUpFiles.mapTo(HashSet()) { it.name }
                targetDir.listFiles().orEmpty().filter { it.isFile }.forEach { cur ->
                    if (cur.name !in backedUpNames) {
                        cur.delete()
                    }
                }
                for (bak in backedUpFiles) {
                    val raw = bak.readBytes()
                    val dst = File(targetDir, bak.name)
                    if (raw.isNotEmpty()) {
                        AtomicFileStore.writeBytesAtomicOrThrow(dst, raw, maintainBackup = false)
                    } else {
                        dst.writeBytes(raw)
                    }
                }
                true
            }
        }.onFailure { err ->
            Timber.e(err, "Failed to rollback island directory %s", targetDir.name)
        }.getOrDefault(false)
    }

    private fun readMetaFile(file: File, fallbackId: String): IslandMeta {
        if (!file.isFile) return IslandMeta(islandId = fallbackId, displayName = fallbackId)
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            val element = json.parseToJsonElement(raw)
            if (element is JsonObject) {
                val updated = (element["updated_at"] as? JsonPrimitive)?.content.orEmpty()
                val islandId = (element["island_id"] as? JsonPrimitive)?.content?.takeIf { it.isNotBlank() }
                    ?: fallbackId
                val displayName = (element["display_name"] as? JsonPrimitive)?.content?.takeIf { it.isNotBlank() }
                    ?: islandId
                IslandMeta(
                    islandId = islandId,
                    displayName = displayName,
                    tileSizePx = (element["tile_size_px"] as? JsonPrimitive)?.floatOrNull ?: 32f,
                    gridW = (element["grid_w"] as? JsonPrimitive)?.intOrNull?.coerceAtLeast(1) ?: 64,
                    gridH = (element["grid_h"] as? JsonPrimitive)?.intOrNull?.coerceAtLeast(1) ?: 64,
                    originPxX = (element["origin_px_x"] as? JsonPrimitive)?.floatOrNull ?: 0f,
                    originPxY = (element["origin_px_y"] as? JsonPrimitive)?.floatOrNull ?: 0f,
                    panoW = (element["pano_w"] as? JsonPrimitive)?.intOrNull?.coerceAtLeast(0) ?: 0,
                    panoH = (element["pano_h"] as? JsonPrimitive)?.intOrNull?.coerceAtLeast(0) ?: 0,
                    useSphericalUnwarp = (element["use_spherical_unwarp"] as? JsonPrimitive)?.booleanOrNull ?: false,
                    updatedAt = updated,
                )
            } else {
                IslandMeta(islandId = fallbackId, displayName = fallbackId)
            }
        }.onFailure {
            Timber.w(it, "Failed to parse %s for island %s", FILE_PANO_META, fallbackId)
        }.getOrDefault(IslandMeta(islandId = fallbackId, displayName = fallbackId))
    }

    private fun readObjectsFile(file: File): List<MapObject> {
        if (!file.isFile) return emptyList()
        return runCatching {
            val element = json.parseToJsonElement(file.readText(Charsets.UTF_8))
            val arr = when (element) {
                is JsonArray -> element
                is JsonObject -> element["objects"] as? JsonArray
                else -> null
            } ?: return emptyList()
            json.decodeFromJsonElement(ListSerializer(MapObject.serializer()), arr)
        }.onFailure {
            Timber.w(it, "Failed to parse %s", file.name)
        }.getOrDefault(emptyList())
    }

    private fun readOverridesFile(file: File, fallbackId: String): UserMapOverrides =
        readAtomicJsonOrNull(file, FILE_USER_OVERRIDES, fallbackId) { raw ->
            val decoded = json.decodeFromString(UserMapOverrides.serializer(), raw)
            if (decoded.islandId.isBlank()) decoded.copy(islandId = fallbackId) else decoded
        } ?: UserMapOverrides(islandId = fallbackId)

    /**
     * 写路径专用 `user_overrides.json` 严检读取（P1-13 / V27c）：
     * - 主文件完好或成功从 `.bak` 恢复时返回磁盘基线；
     * - 遇 `Corrupted`（主备双损或单文件损坏）立即抛 [OverridesCorruptedWriteProtectedException]，绝不回退空对象覆写；
     * - 主备均不在位时同步检查同目录是否存在此前读路径隔离出的 `.corrupt.*` 证物，存在时同样触发写保护拒绝清空覆盖。
     */
    @Throws(OverridesCorruptedWriteProtectedException::class)
    private fun readOverridesForWriteLocked(
        dir: File,
        target: File,
        islandId: String,
    ): UserMapOverrides {
        val read = AtomicFileStore.readText(primaryFile = target) { raw ->
            val decoded = json.decodeFromString(UserMapOverrides.serializer(), raw)
            if (decoded.islandId.isBlank()) decoded.copy(islandId = islandId) else decoded
        }
        return when (read) {
            is AtomicReadResult.Loaded -> read.value
            is AtomicReadResult.RecoveredFromBackup -> {
                Timber.w(
                    read.primaryError,
                    "Recovered %s from .bak before save for island %s: %s",
                    FILE_USER_OVERRIDES,
                    islandId,
                    read.message,
                )
                read.value
            }
            is AtomicReadResult.Corrupted -> {
                val quarantined = listOfNotNull(
                    read.primaryQuarantineFile?.absolutePath,
                    read.backupQuarantineFile?.absolutePath,
                )
                Timber.e(
                    read.primaryError,
                    "Blocked saveOverrides for island %s due to corrupted %s (dual=%s, quarantined=%s)",
                    islandId,
                    FILE_USER_OVERRIDES,
                    read.isDualCorruption,
                    quarantined,
                )
                throw OverridesCorruptedWriteProtectedException(
                    islandId = islandId,
                    targetPath = target.absolutePath,
                    quarantinePaths = quarantined,
                    message = "Refused to overwrite corrupted $FILE_USER_OVERRIDES for island '$islandId': ${read.message}",
                    cause = read.primaryError,
                )
            }
            AtomicReadResult.NotFound -> {
                val quarantined = findOverridesQuarantineFiles(dir)
                if (quarantined.isNotEmpty()) {
                    val paths = quarantined.map { it.absolutePath }
                    Timber.e(
                        "Blocked saveOverrides for island %s because quarantined corrupt %s artifacts exist: %s",
                        islandId,
                        FILE_USER_OVERRIDES,
                        paths,
                    )
                    throw OverridesCorruptedWriteProtectedException(
                        islandId = islandId,
                        targetPath = target.absolutePath,
                        quarantinePaths = paths,
                        message = "Refused to overwrite $FILE_USER_OVERRIDES for island '$islandId' while quarantined corrupt artifacts exist (${quarantined.joinToString { it.name }})",
                    )
                }
                UserMapOverrides(islandId = islandId, revision = 0L)
            }
        }
    }

    /**
     * 显式归档已隔离的损坏覆写证物（移动至 `corrupt_archive/` 子目录而不删除原始证物），
     * 供用户在确认异常后手动解除 [OverridesCorruptedWriteProtectedException] 写保护并重新保存。
     */
    @Throws(IOException::class)
    fun archiveCorruptOverrides(islandId: String): List<File> {
        require(isSafeIslandId(islandId)) { "Unsafe island_id rejected: $islandId" }
        val root = islandsRootOrNull()
            ?: throw IOException("PI root directory is not initialized")
        return synchronized(saveLock) {
            val dir = resolveSafeIslandDir(root, islandId)
            val quarantined = findOverridesQuarantineFiles(dir)
            if (quarantined.isEmpty()) return@synchronized emptyList()
            val archiveDir = File(dir, "corrupt_archive")
            if (!archiveDir.exists() && !archiveDir.mkdirs()) {
                throw IOException("Failed to create corrupt archive directory: ${archiveDir.absolutePath}")
            }
            val archived = mutableListOf<File>()
            for (src in quarantined) {
                var dst = File(archiveDir, src.name)
                var suffix = 1
                while (dst.exists()) {
                    dst = File(archiveDir, "${src.name}.$suffix")
                    suffix++
                }
                if (!src.renameTo(dst)) {
                    throw IOException("Failed to archive corrupt overrides artifact ${src.name} -> ${dst.absolutePath}")
                }
                archived += dst
            }
            Timber.w(
                "Archived %d corrupt overrides artifact(s) for island %s into %s",
                archived.size,
                islandId,
                archiveDir.absolutePath,
            )
            archived
        }
    }

    private fun findOverridesQuarantineFiles(dir: File): List<File> =
        dir.listFiles { f ->
            f.isFile && (
                f.name.startsWith("$FILE_USER_OVERRIDES.corrupt.") ||
                    f.name.startsWith("$FILE_USER_OVERRIDES.bak.corrupt.") ||
                    f.name == "$FILE_USER_OVERRIDES.dual_corrupt"
                )
        }.orEmpty().sortedBy { it.name }

    /** 统一经 [AtomicFileStore.readText] 安全读取岛屿 JSON：主文件损坏时自动回退 `.bak` 并记录告警，双损坏隔离留证。 */
    private fun <T> readAtomicJsonOrNull(
        file: File,
        label: String,
        logIslandId: String,
        decoder: (String) -> T,
    ): T? = when (val read = AtomicFileStore.readText(primaryFile = file, decoder = decoder)) {
        AtomicReadResult.NotFound -> null
        is AtomicReadResult.Loaded -> read.value
        is AtomicReadResult.RecoveredFromBackup -> {
            Timber.w(read.primaryError, "Recovered %s from .bak for island %s: %s", label, logIslandId, read.message)
            read.value
        }
        is AtomicReadResult.Corrupted -> {
            Timber.e(
                read.primaryError,
                "Failed to parse %s for island %s (dual=%s): %s",
                label,
                logIslandId,
                read.isDualCorruption,
                read.message,
            )
            null
        }
    }

    companion object {
        const val MAX_ISLAND_ID_LENGTH = 96
        const val MAX_ZIP_BYTES = 64L * 1024L * 1024L
        const val MAX_ZIP_ENTRIES = 64
        const val MAX_PANO_SIDE_PX = 2048
        private const val IO_BUFFER_SIZE = 64 * 1024
        private const val GRID_HEADER_BYTES = 24
        private const val GRID_MAX_CELLS = 2048 * 2048

        const val FILE_PANO_RECT = "pano_rect.png"
        const val FILE_PANO_META = "pano_meta.json"
        const val FILE_GRID_BIN = "grid.bin"
        const val FILE_OBJECTS = "objects.json"
        const val FILE_USER_OVERRIDES = "user_overrides.json"
        const val FILE_CALIBRATION = "calibration.json"
        const val FILE_DAILY_PROGRESS = "daily_progress.json"
        const val FILE_MINIMAP_STATE = "minimap_state.json"
        const val FILE_GENERATION = "generation.json"
        const val FILE_ELEVATION_BIN = "elevation.bin"
        const val FILE_TERRAIN_ZONES_BIN = "terrain_zones.bin"

        val ALLOWED_ISLAND_FILES: Set<String> = setOf(
            FILE_PANO_RECT,
            FILE_PANO_META,
            FILE_GRID_BIN,
            FILE_ELEVATION_BIN,
            FILE_TERRAIN_ZONES_BIN,
            FILE_GENERATION,
            FILE_OBJECTS,
            FILE_USER_OVERRIDES,
            FILE_CALIBRATION,
            FILE_DAILY_PROGRESS,
        )

        /** 依赖 pano_meta.json 坐标系定义的地图几何/底图与整代清单文件，不允许脱离 pano_meta.json 单独覆写且全量换图须同步清理旧代次文件 */
        private val BASE_MAP_FILES: Set<String> = setOf(
            FILE_PANO_RECT,
            FILE_GRID_BIN,
            FILE_ELEVATION_BIN,
            FILE_TERRAIN_ZONES_BIN,
            FILE_GENERATION,
            FILE_OBJECTS,
            FILE_CALIBRATION,
        )

        private val PNG_MAGIC: ByteArray = byteArrayOf(
            0x89.toByte(), 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A,
        )

        internal fun isValidPngHeader(raw: ByteArray): Boolean {
            // 8 字节 PNG 签名 + 4 字节 IHDR 长度 + 4 字节 "IHDR" + 4 字节宽 + 4 字节高 = 至少 24 字节
            if (raw.size < 24) return false
            for (i in PNG_MAGIC.indices) {
                if (raw[i] != PNG_MAGIC[i]) return false
            }
            if (raw[12] != 'I'.code.toByte() ||
                raw[13] != 'H'.code.toByte() ||
                raw[14] != 'D'.code.toByte() ||
                raw[15] != 'R'.code.toByte()
            ) {
                return false
            }
            val buf = ByteBuffer.wrap(raw, 16, 8).order(ByteOrder.BIG_ENDIAN)
            val width = buf.int
            val height = buf.int
            return width > 0 && height > 0
        }

        internal fun isValidTerrainZonesHeader(
            raw: ByteArray,
            expectedWidth: Int? = null,
            expectedHeight: Int? = null,
        ): Boolean {
            // 24B PMTZ v1 头：magic(4) + ver(2) + flags(2) + w(4) + h(4) + gx_min(2) + gz_min(2) + payload_sz(4)
            if (raw.size < GRID_HEADER_BYTES) return false
            if (raw[0] != 'P'.code.toByte() ||
                raw[1] != 'M'.code.toByte() ||
                raw[2] != 'T'.code.toByte() ||
                raw[3] != 'Z'.code.toByte()
            ) {
                return false
            }
            val buf = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
            buf.position(4)
            val version = buf.short.toInt() and 0xFFFF
            val flags = buf.short.toInt() and 0xFFFF
            val width = buf.int
            val height = buf.int
            buf.short // grid_gx_min
            buf.short // grid_gz_min
            val payloadSize = buf.int.toLong() and 0xFFFF_FFFFL
            if (version != 1 || (flags and 0x01.inv()) != 0) return false
            if (width <= 0 || height <= 0 || width.toLong() * height.toLong() > GRID_MAX_CELLS) return false
            if (expectedWidth != null && expectedWidth > 0 && width != expectedWidth) return false
            if (expectedHeight != null && expectedHeight > 0 && height != expectedHeight) return false
            return GRID_HEADER_BYTES.toLong() + payloadSize == raw.size.toLong()
        }

        @OptIn(ExperimentalSerializationApi::class)
        val json: Json = Json {
            prettyPrint = true
            encodeDefaults = true
            ignoreUnknownKeys = true
            allowComments = true
            allowTrailingComma = true
        }

        fun islandsRoot(piRoot: File): File = File(File(piRoot, "cache"), "islands")

        /**
         * 校验 `island_id` 安全性（与 C++20 `island_cache.cpp::is_safe_island_id` 对齐）：
         * 拒绝空串、超 96 字符、`.` / `..`、包含 `..` / `/` / `\` / `:` / `\0`、控制字符及首尾空白。
         */
        fun isSafeIslandId(id: String): Boolean {
            if (id.isEmpty() || id.length > MAX_ISLAND_ID_LENGTH) return false
            if (id != id.trim()) return false
            if (id == "." || id == "..") return false
            if (".." in id) return false
            for (ch in id) {
                if (ch == '/' || ch == '\\' || ch == ':' || ch == '\u0000') return false
                if (ch.code < 0x20 || ch.code == 0x7F) return false
            }
            return true
        }

        internal fun computeInSampleSize(outWidth: Int, outHeight: Int, maxSidePx: Int): Int {
            var sample = 1
            val longest = max(outWidth, outHeight)
            while (longest / sample > maxSidePx) {
                sample *= 2
            }
            return sample.coerceAtLeast(1)
        }

        private fun resolveSafeIslandDir(root: File, islandId: String): File {
            require(isSafeIslandId(islandId)) { "Unsafe island_id rejected: $islandId" }
            return try {
                ZipSafety.resolveSafeTarget(root, islandId)
            } catch (e: UnsafeZipEntryException) {
                throw SecurityException("island_id escapes cache/islands directory: $islandId", e)
            }
        }

        @Throws(IOException::class)
        private fun defaultWriteIslandFile(target: File, data: ByteArray) {
            AtomicFileStore.writeBytesAtomicOrThrow(target = target, bytes = data, maintainBackup = false)
        }

        /**
         * 解析 `grid.bin`（与 C++20 `island_cache.cpp::encode_grid_bin` 24 字节头严格对齐）：
         * little-endian: `"PMGD"` + u16 version + u16 flags + u32 w + u32 h + f32 tile_size_px + u32 payload_size + payload。
         */
        internal fun parseGridBin(raw: ByteArray): IslandGridData? {
            if (raw.size < GRID_HEADER_BYTES) return null
            if (raw[0] != 'P'.code.toByte() ||
                raw[1] != 'M'.code.toByte() ||
                raw[2] != 'G'.code.toByte() ||
                raw[3] != 'D'.code.toByte()
            ) {
                return null
            }
            val buf = ByteBuffer.wrap(raw).order(ByteOrder.LITTLE_ENDIAN)
            buf.position(4)
            val version = buf.short.toInt() and 0xFFFF
            if (version != 1) return null
            val flags = buf.short.toInt() and 0xFFFF
            val width = buf.int
            val height = buf.int
            val tileSizePx = buf.float
            val payloadSize = buf.int.toLong() and 0xFFFF_FFFFL
            if (width <= 0 || height <= 0 || tileSizePx <= 0f || !tileSizePx.isFinite()) return null
            val expectedLong = width.toLong() * height.toLong()
            if (expectedLong > GRID_MAX_CELLS) return null
            if (GRID_HEADER_BYTES.toLong() + payloadSize != raw.size.toLong()) return null
            val expected = expectedLong.toInt()
            val payloadLen = payloadSize.toInt()
            val compressed = (flags and 0x01) != 0
            val cells = if (!compressed) {
                if (payloadLen != expected) return null
                raw.copyOfRange(GRID_HEADER_BYTES, GRID_HEADER_BYTES + payloadLen)
            } else {
                inflateBounded(raw, GRID_HEADER_BYTES, payloadLen, expected) ?: return null
            }
            return IslandGridData(width = width, height = height, tileSizePx = tileSizePx, cells = cells)
        }

        private fun inflateBounded(
            input: ByteArray,
            offset: Int,
            length: Int,
            expectedBytes: Int,
        ): ByteArray? {
            val inflater = Inflater()
            try {
                inflater.setInput(input, offset, length)
                val out = ByteArrayOutputStream(expectedBytes)
                val chunk = ByteArray(4096)
                while (!inflater.finished() && out.size() <= expectedBytes) {
                    val count = inflater.inflate(chunk)
                    if (count <= 0) {
                        if (inflater.needsInput() || inflater.needsDictionary()) break
                    } else {
                        out.write(chunk, 0, count)
                    }
                }
                val bytes = out.toByteArray()
                return if (bytes.size == expectedBytes) bytes else null
            } catch (_: Exception) {
                return null
            } finally {
                inflater.end()
            }
        }

        const val FILE_OVERRIDES_BACKUP = "user_overrides.backup.json"
        private const val GAME_DAY_OFFSET_SECONDS = 7200L // UTC+8 minus 06:00 daily reset
        private val GAME_DAY_FORMATTER: DateTimeFormatter =
            DateTimeFormatter.ofPattern("yyyy-MM-dd").withZone(ZoneOffset.UTC)

        /** Matches C++ `compute_game_day_key_utc8`: rolls over daily at 06:00 UTC+8. */
        fun computeGameDayKeyUtc8(epochSec: Long = Instant.now().epochSecond): String =
            GAME_DAY_FORMATTER.format(Instant.ofEpochSecond(epochSec + GAME_DAY_OFFSET_SECONDS))

        /**
         * 将 `pano_meta.json` 的 `updated_at`（支持 Unix epoch 秒与 ISO-8601 UTC/带偏移字符串）
         * 统一转换为 Unix epoch 秒，便于与 C++20 `minimap_state.json::pano_updated_at` 精确对齐。
         */
        fun parseMetaUpdatedAtEpochSec(raw: String): Long {
            val trimmed = raw.trim()
            if (trimmed.isEmpty()) return 0L
            trimmed.toLongOrNull()?.let { return it }
            return runCatching { Instant.parse(trimmed).epochSecond }
                .recoverCatching { OffsetDateTime.parse(trimmed).toEpochSecond() }
                .getOrDefault(0L)
        }
    }
}
