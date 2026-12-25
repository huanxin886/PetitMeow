package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.crypto.sha256Hex
import io.github.huanxin886.petitmeow.core.storage.AppStorageRegistry
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageLayout
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationContext
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationException
import io.github.huanxin886.petitmeow.core.storage.StorageMigrationStep
import java.io.File
import java.io.IOException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.serialization.KSerializer
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import timber.log.Timber

/** 旧账本与误切 `unrecognized/` 自动无感救回报告。 */
data class LegacyStatsRescueReport(
    val targetAccountKey: String,
    val rescuedFishingSessions: Int = 0,
    val rescuedHarvestSessions: Int = 0,
    val rescuedHarvestUnrecognized: Int = 0,
    val rescuedAlbumSpecies: Int = 0,
    val rescuedHourlySources: Int = 0,
    val repairedIndexActiveKey: Boolean = false,
    val cleanedUnrecognizedDir: Boolean = false,
    val backupDir: File? = null,
) {
    val didRescueAnyData: Boolean
        get() = rescuedFishingSessions > 0 ||
            rescuedHarvestSessions > 0 ||
            rescuedHarvestUnrecognized > 0 ||
            rescuedAlbumSpecies > 0 ||
            rescuedHourlySources > 0 ||
            repairedIndexActiveKey
}

/** 一次性默认账号分裂目录（`pickup/`、`daily_todo/`、`neighbors/` → `*_default/`）无损合并报告（P1-11 / V26）。 */
data class SplitDefaultDirsMergeReport(
    val mergedPickup: Boolean = false,
    val mergedDailyTodo: Boolean = false,
    val mergedNeighbors: Boolean = false,
    val backupDir: File? = null,
) {
    val didMergeAny: Boolean get() = mergedPickup || mergedDailyTodo || mergedNeighbors
}

@Serializable
private data class RescueHistoryFile(
    val schemaVersion: Int = 1,
    val mergedLegacyIntoAccountKey: String? = null,
    val appliedSourceFingerprints: List<String> = emptyList(),
    val completedLegacySources: List<String> = emptyList(),
    val updatedAtMs: Long = 0L,
)

@Serializable
private data class LegacySourceMigratedMarker(
    val schemaVersion: Int = 1,
    val sourceRelPath: String,
    val targetAccountKey: String,
    val sourceSha256: String,
    val migratedAtMs: Long,
)

/**
 * 升级后旧钓鱼/收获/图鉴账本及误切 `unrecognized/` 数据无感自动救回迁移器。
 *
 * 硬安全不变量：
 * 1. 写前强制将源文件与目标原文件完整备份至 `<account_stats>/rescue_backups/<ts>/` 并校验长度；任一备份失败立即中止；
 * 2. 仅在合并写盘成功后提交指纹与 `mergedLegacyIntoAccountKey`，任一写盘/历史提交失败抛出 [StorageMigrationException]；
 * 3. 仅在全部有效账本写盘成功、无未处理损坏源、且 `unrecognized/` 内全部文件已核验备份后才清理 `accounts/unrecognized/`；
 * 4. 钓鱼/收获按 `sessionId` 去重、图鉴按集合并集、时段按 SHA-256 指纹防重，重复运行 100% 幂等不重复计次。
 */
object LegacyStatsRescueMigrator {

    const val STEP_NAME = "v0_to_v1_unified_storage_and_legacy_stats_rescue"

    private val prettyJson = AppJson.Pretty

    /** 构造接入 [io.github.huanxin886.petitmeow.core.storage.StorageMigrationEngine] 的 `v0 -> v1` 迁移步骤。 */
    fun createMigrationStep(clock: () -> Long = System::currentTimeMillis): StorageMigrationStep =
        object : StorageMigrationStep {
            override val fromVersion: Int = 0
            override val toVersion: Int = 1
            override val name: String = STEP_NAME
            override val affectedPaths: List<String> = listOf(
                AppStorageRegistry.DIR_FISHING_STATS,
                AppStorageRegistry.DIR_HARVEST_STATS,
                AppStorageRegistry.DIR_ACCOUNT_STATS,
            )

            override fun migrate(context: StorageMigrationContext): String {
                val report = rescueIfNeeded(layout = context.layout, clock = clock)
                return "target=${report.targetAccountKey}, fish=${report.rescuedFishingSessions}, " +
                    "harvest=${report.rescuedHarvestSessions}+${report.rescuedHarvestUnrecognized}, " +
                    "album=${report.rescuedAlbumSpecies}, indexRepaired=${report.repairedIndexActiveKey}"
            }
        }

    /**
     * 扫描并无感救回孤儿旧账本与误切 `unrecognized/` 数据。
     * 任一备份或落盘失败均抛出 [StorageMigrationException]（带 [StorageErrorCode.LEGACY_RESCUE_FAILED]），绝不静默删源。
     */
    @Throws(StorageMigrationException::class)
    fun rescueIfNeeded(
        layout: StorageLayout,
        targetAccountKeyOverride: String? = null,
        clock: () -> Long = System::currentTimeMillis,
    ): LegacyStatsRescueReport {
        val nowMs = clock()
        var index = readExistingOrThrow(
            file = layout.accountIndexFile,
            nowMs = nowMs,
            json = AccountStatsJson,
            serializer = AccountIndexFile.serializer(),
            label = "account_index",
        ) { require(it.schemaVersion > 0) }
        var repairedIndexActiveKey = false
        val targetKey = resolveTargetAccountKey(index = index, overrideKey = targetAccountKeyOverride)

        // 若历史 account_index.json 曾被误切持久化为 unrecognized，先就地修正索引指向目标账号
        if (index != null && index.activeAccountKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY) {
            val repaired = index.copy(activeAccountKey = targetKey)
            persistOrThrow(
                target = layout.accountIndexFile,
                model = repaired,
                json = AccountStatsJson,
                serializer = AccountIndexFile.serializer(),
                validator = { it.schemaVersion > 0 },
                label = "account_index",
            )
            index = repaired
            repairedIndexActiveKey = true
        }

        val history = readExistingOrThrow(
            file = layout.rescueHistoryFile,
            nowMs = nowMs,
            json = prettyJson,
            serializer = RescueHistoryFile.serializer(),
            label = "rescue_history",
        ) { require(it.schemaVersion > 0) } ?: RescueHistoryFile()
        val appliedFingerprints = LinkedHashSet(history.appliedSourceFingerprints)
        val completedLegacySources = LinkedHashSet(history.completedLegacySources)
        var mergedLegacyOwner = history.mergedLegacyIntoAccountKey

        val targetFishingFile = scopedFile(layout, targetKey, "fishing", FishingStatsStore.LEDGER_FILE_NAME, layout.legacyFishingStatsDir)
        val targetHarvestFile = scopedFile(layout, targetKey, "harvest", HarvestStatsStore.LEDGER_FILE_NAME, layout.legacyHarvestStatsDir)
        val targetAlbumFile = scopedFile(layout, targetKey, "album", AlbumProgressStore.PROGRESS_FILE_NAME, layout.defaultAlbumDir)
        val targetHourlyFile = if (targetKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY) {
            layout.defaultHourlyStatsFile
        } else {
            File(File(layout.accountsDir, targetKey), AccountScopedStats.HOURLY_FILE_NAME)
        }

        val includeLegacyRoot = targetKey != AccountScopedStats.DEFAULT_ACCOUNT_KEY &&
            (mergedLegacyOwner == null || mergedLegacyOwner == targetKey)
        val unrecDir = layout.unrecognizedAccountDir

        var backupDir: File? = null
        fun ensureBackupDir(): File {
            backupDir?.let { return it }
            var candidate = File(layout.rescueBackupsDir, "rescue_$nowMs")
            var seq = 1
            while (candidate.exists()) {
                candidate = File(layout.rescueBackupsDir, "rescue_${nowMs}_$seq")
                seq++
            }
            if (!candidate.mkdirs() && !candidate.isDirectory) {
                throw rescueFailure("Failed to create rescue backup directory: ${candidate.path}")
            }
            backupDir = candidate
            return candidate
        }

        fun backupFileStrict(relPath: String, file: File) {
            if (!file.isFile) return
            val dst = File(ensureBackupDir(), relPath)
            val parent = dst.parentFile
            if (parent != null && !parent.exists() && !parent.mkdirs() && !parent.isDirectory) {
                throw rescueFailure("Failed to create backup parent directory: ${parent.path}")
            }
            if (!dst.exists()) {
                try {
                    Files.copy(file.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING)
                    if (!dst.isFile || dst.length() != file.length()) {
                        throw IOException("Backup size mismatch for ${file.name}: expected ${file.length()}, got ${dst.length()}")
                    }
                } catch (e: Exception) {
                    if (e is CancellationException) throw e
                    throw rescueFailure("Failed to back up source file ${file.path}: ${e.message ?: e::class.simpleName}", e)
                }
            }
        }

        var legacySourceCommitted = false
        val legacySourcesToMark = LinkedHashMap<String, File>()

        fun <T> readSourceStrict(rel: String, file: File, json: Json, serializer: KSerializer<T>, check: (T) -> Unit): T? {
            return when (val res = readChecked(file, nowMs, json, serializer, check)) {
                AtomicReadResult.NotFound -> null
                is AtomicReadResult.Loaded -> res.value
                is AtomicReadResult.RecoveredFromBackup -> res.value
                is AtomicReadResult.Corrupted -> {
                    Timber.e(res.primaryError, "Rescue source corrupted (%s): %s", rel, res.message)
                    throw rescueFailure("Rescue aborted due to corrupted source ($rel): ${res.message}", res.primaryError)
                }
            }
        }

        // 1. 合并钓鱼账本（按 sessionId 去重取最完整版本）
        var rescuedFishing = 0
        val fishingSources = collectSources(
            includeLegacyRoot = includeLegacyRoot,
            completedLegacySources = completedLegacySources,
            legacyEntry = "fishing_stats/ledger.json" to File(layout.legacyFishingStatsDir, FishingStatsStore.LEDGER_FILE_NAME),
            unrecEntry = "accounts/unrecognized/fishing/ledger.json" to File(File(unrecDir, "fishing"), FishingStatsStore.LEDGER_FILE_NAME),
            target = targetFishingFile,
        )
        if (fishingSources.isNotEmpty()) {
            val currentTarget = readExistingOrThrow(
                file = targetFishingFile,
                nowMs = nowMs,
                json = FishingStatsJson,
                serializer = FishingLedgerFile.serializer(),
                label = "fishing_ledger",
            ) { require(it.schemaVersion > 0) }
            val merged = LinkedHashMap<String, FishingSessionRecord>()
            currentTarget?.sessions.orEmpty().forEach { rec ->
                if (rec.sessionId.isNotBlank() && rec.dayKey.isNotBlank()) {
                    merged[rec.sessionId] = FishingStatsAggregator.sanitizeSession(rec)
                }
            }
            var pendingCount = 0
            var pendingLegacy = false
            for ((rel, srcFile) in fishingSources) {
                val src = readSourceStrict(rel, srcFile, FishingStatsJson, FishingLedgerFile.serializer()) {
                    require(it.schemaVersion > 0)
                } ?: continue
                var srcAdded = 0
                for (raw in src.sessions) {
                    if (raw.sessionId.isBlank() || raw.dayKey.isBlank()) continue
                    val clean = FishingStatsAggregator.sanitizeSession(raw)
                    val prev = merged[clean.sessionId]
                    if (prev == null || isMoreCompleteFishingSession(clean, prev)) {
                        merged[clean.sessionId] = clean
                        srcAdded++
                    }
                }
                if (rel.startsWith("fishing_stats/")) {
                    legacySourcesToMark[rel] = srcFile
                }
                if (srcAdded > 0) {
                    backupFileStrict("sources/$rel", srcFile)
                    backupFileStrict("target_before/fishing_$targetKey.json", targetFishingFile)
                    pendingCount += srcAdded
                    if (rel.startsWith("fishing_stats/")) pendingLegacy = true
                }
            }
            if (pendingCount > 0) {
                val out = FishingLedgerFile(FISHING_STATS_SCHEMA_VERSION, nowMs, merged.values.toList())
                persistOrThrow(targetFishingFile, out, FishingStatsJson, FishingLedgerFile.serializer(), { it.schemaVersion > 0 }, "fishing_ledger")
                rescuedFishing = pendingCount
                if (pendingLegacy) legacySourceCommitted = true
            }
        }

        // 2. 合并收获账本（按 sessionId 与 unrecognized.rawText 严格去重，内层独立 srcChanged）
        var rescuedHarvest = 0
        var rescuedHarvestUnrec = 0
        val harvestSources = collectSources(
            includeLegacyRoot = includeLegacyRoot,
            completedLegacySources = completedLegacySources,
            legacyEntry = "harvest_stats/harvest_ledger.json" to File(layout.legacyHarvestStatsDir, HarvestStatsStore.LEDGER_FILE_NAME),
            unrecEntry = "accounts/unrecognized/harvest/harvest_ledger.json" to File(File(unrecDir, "harvest"), HarvestStatsStore.LEDGER_FILE_NAME),
            target = targetHarvestFile,
        )
        if (harvestSources.isNotEmpty()) {
            val currentTarget = readExistingOrThrow(
                file = targetHarvestFile,
                nowMs = nowMs,
                json = HarvestStatsJson,
                serializer = HarvestLedgerFile.serializer(),
                label = "harvest_ledger",
            ) { require(it.schemaVersion > 0) }
            val mergedSessions = LinkedHashMap<String, HarvestSessionRecord>()
            val mergedUnrec = LinkedHashMap<String, UnrecognizedHarvestEntry>()
            val initialTargetAtUs = currentTarget?.lastAcceptedAtUs?.coerceAtLeast(0L) ?: 0L
            var mergedLastAcceptedAtUs = initialTargetAtUs
            currentTarget?.sessions.orEmpty().forEach { s ->
                if (s.sessionId.isNotBlank() && s.dayKey.isNotBlank()) mergedSessions[s.sessionId] = s
            }
            currentTarget?.unrecognized.orEmpty().forEach { u ->
                if (u.rawText.isNotBlank()) mergedUnrec[u.rawText] = u
            }
            var pendingSessions = 0
            var pendingUnrec = 0
            var pendingWatermark = false
            var pendingLegacy = false
            for ((rel, srcFile) in harvestSources) {
                val src = readSourceStrict(rel, srcFile, HarvestStatsJson, HarvestLedgerFile.serializer()) {
                    require(it.schemaVersion > 0)
                } ?: continue
                var srcSessions = 0
                var srcUnrec = 0
                var srcWatermarkAdvanced = false
                val srcAtUs = src.lastAcceptedAtUs.coerceAtLeast(0L)
                if (srcAtUs > mergedLastAcceptedAtUs) {
                    mergedLastAcceptedAtUs = srcAtUs
                    srcWatermarkAdvanced = true
                }
                for (s in src.sessions) {
                    if (s.sessionId.isBlank() || s.dayKey.isBlank()) continue
                    val prev = mergedSessions[s.sessionId]
                    if (prev == null || s.totalCount > prev.totalCount || (s.totalCount == prev.totalCount && s.updatedAtMs > prev.updatedAtMs)) {
                        mergedSessions[s.sessionId] = s
                        srcSessions++
                    }
                }
                for (u in src.unrecognized) {
                    if (u.rawText.isBlank()) continue
                    val prev = mergedUnrec[u.rawText]
                    if (prev == null) {
                        mergedUnrec[u.rawText] = u
                        srcUnrec++
                    } else if (u.count > prev.count || u.lastSeenAtMs > prev.lastSeenAtMs) {
                        mergedUnrec[u.rawText] = prev.copy(
                            count = maxOf(prev.count, u.count),
                            lastSeenAtMs = maxOf(prev.lastSeenAtMs, u.lastSeenAtMs),
                        )
                        srcUnrec++
                    }
                }
                if (rel.startsWith("harvest_stats/")) {
                    legacySourcesToMark[rel] = srcFile
                }
                val srcChanged = srcSessions > 0 || srcUnrec > 0 || srcWatermarkAdvanced
                if (srcChanged) {
                    backupFileStrict("sources/$rel", srcFile)
                    backupFileStrict("target_before/harvest_$targetKey.json", targetHarvestFile)
                    pendingSessions += srcSessions
                    pendingUnrec += srcUnrec
                    if (srcWatermarkAdvanced) pendingWatermark = true
                    if (rel.startsWith("harvest_stats/")) pendingLegacy = true
                }
            }
            if (pendingSessions > 0 || pendingUnrec > 0 || pendingWatermark) {
                val out = HarvestLedgerFile(
                    schemaVersion = HARVEST_STATS_SCHEMA_VERSION,
                    updatedAtMs = nowMs,
                    lastAcceptedAtUs = mergedLastAcceptedAtUs,
                    sessions = mergedSessions.values.sortedByDescending { it.updatedAtMs },
                    unrecognized = mergedUnrec.values.sortedByDescending { it.lastSeenAtMs },
                )
                persistOrThrow(targetHarvestFile, out, HarvestStatsJson, HarvestLedgerFile.serializer(), { it.schemaVersion > 0 }, "harvest_ledger")
                rescuedHarvest = pendingSessions
                rescuedHarvestUnrec = pendingUnrec
                if (pendingLegacy) legacySourceCommitted = true
            }
        }

        // 3. 合并图鉴收集进度（物种 ID 集合并集去重 + 万象收藏扩展大类合并）
        var rescuedAlbum = 0
        val albumSources = collectSources(
            includeLegacyRoot = includeLegacyRoot,
            completedLegacySources = completedLegacySources,
            legacyEntry = "account_stats/album_default/album_progress.json" to File(layout.defaultAlbumDir, AlbumProgressStore.PROGRESS_FILE_NAME),
            unrecEntry = "accounts/unrecognized/album/album_progress.json" to File(File(unrecDir, "album"), AlbumProgressStore.PROGRESS_FILE_NAME),
            target = targetAlbumFile,
        )
        if (albumSources.isNotEmpty()) {
            val currentTarget = readExistingOrThrow(
                file = targetAlbumFile,
                nowMs = nowMs,
                json = prettyJson,
                serializer = AlbumProgressFile.serializer(),
                label = "album_progress",
            ) { require(it.schemaVersion > 0) }
            val mergedIds = LinkedHashSet<String>(currentTarget?.collectedIds.orEmpty())
            val mergedExtended = LinkedHashMap<String, AlbumMajorCategoryRecord>(currentTarget?.extendedCategories.orEmpty())
            var lastSyncAt = currentTarget?.lastSyncAtMs ?: 0L
            var lastSyncSource = currentTarget?.lastSyncSource ?: "manual"
            var pendingAlbum = 0
            var pendingExtended = 0
            var pendingLegacy = false
            for ((rel, srcFile) in albumSources) {
                val src = readSourceStrict(rel, srcFile, prettyJson, AlbumProgressFile.serializer()) {
                    require(it.schemaVersion > 0)
                } ?: continue
                var addedHere = 0
                for (id in src.collectedIds) {
                    if (id.isNotBlank() && mergedIds.add(id)) addedHere++
                }
                val addedExtendedHere = mergeExtendedAlbumCategories(mergedExtended, src.extendedCategories)
                if (rel.startsWith("account_stats/album_default/")) {
                    legacySourcesToMark[rel] = srcFile
                }
                if (addedHere > 0 || addedExtendedHere > 0) {
                    backupFileStrict("sources/$rel", srcFile)
                    backupFileStrict("target_before/album_$targetKey.json", targetAlbumFile)
                    if (src.lastSyncAtMs > lastSyncAt) {
                        lastSyncAt = src.lastSyncAtMs
                        lastSyncSource = src.lastSyncSource
                    }
                    pendingAlbum += addedHere
                    pendingExtended += addedExtendedHere
                    if (rel.startsWith("account_stats/album_default/")) pendingLegacy = true
                }
            }
            if (pendingAlbum > 0 || pendingExtended > 0) {
                val out = AlbumProgressFile(
                    schemaVersion = 1,
                    updatedAtMs = nowMs,
                    lastSyncAtMs = lastSyncAt,
                    lastSyncSource = lastSyncSource,
                    collectedIds = mergedIds.toList(),
                    checkpoint = currentTarget?.checkpoint,
                    extendedCategories = mergedExtended.toMap(),
                )
                persistOrThrow(targetAlbumFile, out, prettyJson, AlbumProgressFile.serializer(), { it.schemaVersion > 0 }, "album_progress")
                rescuedAlbum = pendingAlbum
                if (pendingLegacy) legacySourceCommitted = true
            }
        }

        // 4. 合并 24 小时时段统计（仅在写盘成功后才提交 SHA-256 指纹）
        var rescuedHourly = 0
        val hourlySources = collectSources(
            includeLegacyRoot = includeLegacyRoot,
            completedLegacySources = completedLegacySources,
            legacyEntry = "account_stats/hourly_stats.json" to layout.defaultHourlyStatsFile,
            unrecEntry = "accounts/unrecognized/hourly_stats.json" to File(unrecDir, AccountScopedStats.HOURLY_FILE_NAME),
            target = targetHourlyFile,
        )
        if (hourlySources.isNotEmpty()) {
            val currentTarget = readExistingOrThrow(
                file = targetHourlyFile,
                nowMs = nowMs,
                json = AccountStatsJson,
                serializer = FishingHourlyFile.serializer(),
                label = "hourly_stats",
            ) { require(it.schemaVersion > 0) } ?: FishingHourlyFile()
            val buckets = IntArray(24) { idx -> currentTarget.hourlyCounts.getOrNull(idx) ?: 0 }
            var bestLastCatch = currentTarget.lastCatch
            val pendingFingerprints = ArrayList<String>()
            var pendingLegacy = false
            for ((rel, srcFile) in hourlySources) {
                val src = readSourceStrict(rel, srcFile, AccountStatsJson, FishingHourlyFile.serializer()) {
                    require(it.schemaVersion > 0)
                } ?: continue
                if (rel.startsWith("account_stats/hourly_stats.json")) {
                    legacySourcesToMark[rel] = srcFile
                }
                if (!src.hourlyCounts.any { it > 0 } && src.lastCatch == null) continue
                val hash = sha256FileOrNull(srcFile)
                    ?: throw rescueFailure("Failed to compute SHA-256 for hourly source: ${srcFile.path}")
                val fingerprint = "$targetKey|$rel|$hash"
                if (fingerprint in appliedFingerprints) continue

                backupFileStrict("sources/$rel", srcFile)
                backupFileStrict("target_before/hourly_$targetKey.json", targetHourlyFile)
                for (h in 0 until 24) {
                    buckets[h] += (src.hourlyCounts.getOrNull(h) ?: 0).coerceAtLeast(0)
                }
                val candidateCatch = src.lastCatch
                if (candidateCatch != null &&
                    (bestLastCatch == null || candidateCatch.timestampMs > bestLastCatch.timestampMs)
                ) {
                    bestLastCatch = candidateCatch
                }
                pendingFingerprints += fingerprint
                if (rel.startsWith("account_stats/hourly_stats.json")) pendingLegacy = true
            }
            if (pendingFingerprints.isNotEmpty()) {
                val out = FishingHourlyFile(
                    schemaVersion = 1,
                    updatedAtMs = nowMs,
                    hourlyCounts = buckets.toList(),
                    lastCatch = bestLastCatch,
                )
                persistOrThrow(targetHourlyFile, out, AccountStatsJson, FishingHourlyFile.serializer(), { it.schemaVersion > 0 }, "hourly_stats")
                appliedFingerprints.addAll(pendingFingerprints)
                rescuedHourly = pendingFingerprints.size
                if (pendingLegacy) legacySourceCommitted = true
            }
        }

        // 先落盘已迁移 legacy 源完成标记与 rescue_history.json，彻底防止清空目标账本后历史 legacy 数据重复复活（P1-14）
        if (legacySourcesToMark.isNotEmpty()) {
            for ((rel, srcFile) in legacySourcesToMark) {
                writeLegacyMigratedMarkerOrThrow(
                    sourceRelPath = rel,
                    sourceFile = srcFile,
                    targetAccountKey = targetKey,
                    nowMs = nowMs,
                )
                completedLegacySources.add(rel)
            }
        }
        if ((legacySourceCommitted || legacySourcesToMark.isNotEmpty()) && mergedLegacyOwner == null) {
            mergedLegacyOwner = targetKey
        }
        if (mergedLegacyOwner != history.mergedLegacyIntoAccountKey ||
            appliedFingerprints.size != history.appliedSourceFingerprints.size ||
            completedLegacySources.size != history.completedLegacySources.size
        ) {
            val nextHistory = RescueHistoryFile(
                schemaVersion = 1,
                mergedLegacyIntoAccountKey = mergedLegacyOwner,
                appliedSourceFingerprints = appliedFingerprints.toList(),
                completedLegacySources = completedLegacySources.toList(),
                updatedAtMs = nowMs,
            )
            persistOrThrow(
                target = layout.rescueHistoryFile,
                model = nextHistory,
                json = prettyJson,
                serializer = RescueHistoryFile.serializer(),
                validator = { it.schemaVersion > 0 },
                label = "rescue_history",
            )
        }

        // 5. 仅在全部合并与历史提交成功、且 unrecognized/ 下所有文件均已严格备份校验后，才归档清理该目录
        var cleanedUnrec = false
        if (unrecDir.isDirectory) {
            val unrecFiles = unrecDir.walkTopDown().filter { it.isFile }.toList()
            for (f in unrecFiles) {
                val rel = f.relativeTo(unrecDir).invariantSeparatorsPath
                backupFileStrict("sources/accounts/unrecognized/$rel", f)
            }
            cleanedUnrec = unrecDir.deleteRecursively()
        }

        val report = LegacyStatsRescueReport(
            targetAccountKey = targetKey,
            rescuedFishingSessions = rescuedFishing,
            rescuedHarvestSessions = rescuedHarvest,
            rescuedHarvestUnrecognized = rescuedHarvestUnrec,
            rescuedAlbumSpecies = rescuedAlbum,
            rescuedHourlySources = rescuedHourly,
            repairedIndexActiveKey = repairedIndexActiveKey,
            cleanedUnrecognizedDir = cleanedUnrec,
            backupDir = backupDir,
        )
        if (report.didRescueAnyData || report.cleanedUnrecognizedDir) {
            Timber.i(
                "LegacyStatsRescueMigrator completed: target=%s, fish=%d, harvest=%d+%d, album=%d, hourly=%d, indexRepaired=%s, cleanedUnrec=%s",
                report.targetAccountKey,
                report.rescuedFishingSessions,
                report.rescuedHarvestSessions,
                report.rescuedHarvestUnrecognized,
                report.rescuedAlbumSpecies,
                report.rescuedHourlySources,
                report.repairedIndexActiveKey,
                report.cleanedUnrecognizedDir,
            )
        }
        return report
    }

    /**
     * 一次性无损合并默认账号历史分裂目录（P1-11 / V26）：
     * 历史版本在 `MaaFwApp` 中通过 `albumDir.parentFile` 推导目录，误将默认账号的拾取、每日待办、居民图鉴
     * 写入 `account_stats/{pickup,daily_todo,neighbors}/`，与 `FullDataBackupSupport` 的 `*_default` 白名单分裂。
     * 本方法在启动初始化各 Bus 前幂等合并旧数据回 `*_default`，遇任何损坏立即 Fail-Closed 抛异常中止不覆盖。
     */
    @Throws(StorageMigrationException::class)
    fun mergeSplitDefaultStatsDirsIfNeeded(
        layout: StorageLayout,
        clock: () -> Long = System::currentTimeMillis,
    ): SplitDefaultDirsMergeReport {
        val nowMs = clock()
        val statsRoot = layout.accountStatsDir
        val splitPickupFile = File(File(statsRoot, "pickup"), PickupStatsStore.LEDGER_FILE_NAME)
        val defaultPickupFile = File(File(statsRoot, AccountScopedStats.DEFAULT_PICKUP_DIR_NAME), PickupStatsStore.LEDGER_FILE_NAME)

        val splitTodoFile = File(File(statsRoot, "daily_todo"), DailyTodoStore.FILE_NAME)
        val defaultTodoFile = File(File(statsRoot, AccountScopedStats.DEFAULT_DAILY_TODO_DIR_NAME), DailyTodoStore.FILE_NAME)

        val splitNeighborsFile = File(File(statsRoot, "neighbors"), SettledNeighborsStore.FILE_NAME)
        val defaultNeighborsFile = File(File(statsRoot, AccountScopedStats.DEFAULT_NEIGHBORS_DIR_NAME), SettledNeighborsStore.FILE_NAME)

        val hasPickup = splitPickupFile.isFile || AtomicFileStore.backupFileFor(splitPickupFile).isFile
        val hasTodo = splitTodoFile.isFile || AtomicFileStore.backupFileFor(splitTodoFile).isFile
        val hasNeighbors = splitNeighborsFile.isFile || AtomicFileStore.backupFileFor(splitNeighborsFile).isFile
        if (!hasPickup && !hasTodo && !hasNeighbors) {
            return SplitDefaultDirsMergeReport()
        }

        var backupDir: File? = null
        fun ensureBackupDir(): File {
            backupDir?.let { return it }
            var candidate = File(layout.rescueBackupsDir, "split_default_$nowMs")
            var seq = 1
            while (candidate.exists()) {
                candidate = File(layout.rescueBackupsDir, "split_default_${nowMs}_$seq")
                seq++
            }
            if (!candidate.mkdirs() && !candidate.isDirectory) {
                throw rescueFailure("Failed to create split-default merge backup directory: ${candidate.path}")
            }
            backupDir = candidate
            return candidate
        }

        fun backupStrict(relPath: String, file: File) {
            if (!file.isFile) return
            val dst = File(ensureBackupDir(), relPath)
            val parent = dst.parentFile
            if (parent != null && !parent.exists() && !parent.mkdirs() && !parent.isDirectory) {
                throw rescueFailure("Failed to create backup parent directory: ${parent.path}")
            }
            if (!dst.exists()) {
                try {
                    Files.copy(file.toPath(), dst.toPath(), StandardCopyOption.REPLACE_EXISTING)
                    if (!dst.isFile || dst.length() != file.length()) {
                        throw IOException("Backup size mismatch for ${file.name}")
                    }
                } catch (e: Exception) {
                    if (e is CancellationException) throw e
                    throw rescueFailure("Failed to back up ${file.path}: ${e.message ?: e::class.simpleName}", e)
                }
            }
        }

        fun finalizeSplitSource(relPath: String, srcFile: File) {
            AtomicFileStore.deleteWithBackup(srcFile)
            val stillExists = srcFile.exists() || AtomicFileStore.backupFileFor(srcFile).exists()
            if (stillExists) {
                writeLegacyMigratedMarkerOrThrow(
                    sourceRelPath = relPath,
                    sourceFile = srcFile,
                    targetAccountKey = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
                    nowMs = nowMs,
                )
            } else {
                val parent = srcFile.parentFile
                if (parent != null && parent.isDirectory && parent.listFiles().orEmpty().isEmpty()) {
                    parent.delete()
                }
            }
        }

        var mergedPickup = false
        if (hasPickup && !isLegacySourceMarkedMigrated(splitPickupFile)) {
            val src = readExistingOrThrow(
                file = splitPickupFile,
                nowMs = nowMs,
                json = PickupStatsJson,
                serializer = PickupLedgerFile.serializer(),
                label = "split_pickup_ledger",
            ) { require(it.schemaVersion > 0) }
            if (src != null) {
                val dst = readExistingOrThrow(
                    file = defaultPickupFile,
                    nowMs = nowMs,
                    json = PickupStatsJson,
                    serializer = PickupLedgerFile.serializer(),
                    label = "default_pickup_ledger",
                ) { require(it.schemaVersion > 0) }
                backupStrict("sources/pickup/${splitPickupFile.name}", splitPickupFile)
                backupStrict("target_before/pickup_default/${defaultPickupFile.name}", defaultPickupFile)
                val merged = mergePickupLedgers(target = dst, incoming = src, nowMs = nowMs)
                persistOrThrow(
                    target = defaultPickupFile,
                    model = merged,
                    json = PickupStatsJson,
                    serializer = PickupLedgerFile.serializer(),
                    validator = { it.schemaVersion > 0 },
                    label = "default_pickup_ledger",
                )
                finalizeSplitSource("account_stats/pickup/${splitPickupFile.name}", splitPickupFile)
                mergedPickup = true
            }
        }

        var mergedTodo = false
        if (hasTodo && !isLegacySourceMarkedMigrated(splitTodoFile)) {
            val src = readExistingOrThrow(
                file = splitTodoFile,
                nowMs = nowMs,
                json = DailyTodoJson,
                serializer = DailyTodoFile.serializer(),
                label = "split_daily_todo",
            ) { require(it.schemaVersion > 0) }
            if (src != null) {
                val dst = readExistingOrThrow(
                    file = defaultTodoFile,
                    nowMs = nowMs,
                    json = DailyTodoJson,
                    serializer = DailyTodoFile.serializer(),
                    label = "default_daily_todo",
                ) { require(it.schemaVersion > 0) }
                backupStrict("sources/daily_todo/${splitTodoFile.name}", splitTodoFile)
                backupStrict("target_before/daily_todo_default/${defaultTodoFile.name}", defaultTodoFile)
                val merged = mergeDailyTodos(target = dst, incoming = src, nowMs = nowMs)
                persistOrThrow(
                    target = defaultTodoFile,
                    model = merged,
                    json = DailyTodoJson,
                    serializer = DailyTodoFile.serializer(),
                    validator = { it.schemaVersion > 0 },
                    label = "default_daily_todo",
                )
                finalizeSplitSource("account_stats/daily_todo/${splitTodoFile.name}", splitTodoFile)
                mergedTodo = true
            }
        }

        var mergedNeighbors = false
        if (hasNeighbors && !isLegacySourceMarkedMigrated(splitNeighborsFile)) {
            val src = readExistingOrThrow(
                file = splitNeighborsFile,
                nowMs = nowMs,
                json = NeighborStoreJson,
                serializer = SettledNeighborsFile.serializer(),
                label = "split_settled_neighbors",
            ) { require(it.schemaVersion > 0) }
            if (src != null) {
                val dst = readExistingOrThrow(
                    file = defaultNeighborsFile,
                    nowMs = nowMs,
                    json = NeighborStoreJson,
                    serializer = SettledNeighborsFile.serializer(),
                    label = "default_settled_neighbors",
                ) { require(it.schemaVersion > 0) }
                backupStrict("sources/neighbors/${splitNeighborsFile.name}", splitNeighborsFile)
                backupStrict("target_before/neighbors_default/${defaultNeighborsFile.name}", defaultNeighborsFile)
                val merged = mergeSettledNeighbors(target = dst, incoming = src, nowMs = nowMs)
                persistOrThrow(
                    target = defaultNeighborsFile,
                    model = merged,
                    json = NeighborStoreJson,
                    serializer = SettledNeighborsFile.serializer(),
                    validator = { it.schemaVersion > 0 },
                    label = "default_settled_neighbors",
                )
                finalizeSplitSource("account_stats/neighbors/${splitNeighborsFile.name}", splitNeighborsFile)
                mergedNeighbors = true
            }
        }

        val report = SplitDefaultDirsMergeReport(
            mergedPickup = mergedPickup,
            mergedDailyTodo = mergedTodo,
            mergedNeighbors = mergedNeighbors,
            backupDir = backupDir,
        )
        if (report.didMergeAny) {
            Timber.i(
                "Merged split default stats directories into *_default: pickup=%s, dailyTodo=%s, neighbors=%s",
                report.mergedPickup,
                report.mergedDailyTodo,
                report.mergedNeighbors,
            )
        }
        return report
    }

    internal fun legacyMigratedMarkerFileFor(sourceFile: File): File =
        File(sourceFile.parentFile ?: sourceFile.absoluteFile.parentFile, "${sourceFile.name}.migrated")

    private fun isLegacySourceMarkedMigrated(sourceFile: File): Boolean =
        legacyMigratedMarkerFileFor(sourceFile).isFile

    private fun writeLegacyMigratedMarkerOrThrow(
        sourceRelPath: String,
        sourceFile: File,
        targetAccountKey: String,
        nowMs: Long,
    ) {
        val markerFile = legacyMigratedMarkerFileFor(sourceFile)
        val hash = if (sourceFile.isFile) sha256FileOrNull(sourceFile).orEmpty() else ""
        val marker = LegacySourceMigratedMarker(
            schemaVersion = 1,
            sourceRelPath = sourceRelPath,
            targetAccountKey = targetAccountKey,
            sourceSha256 = hash,
            migratedAtMs = nowMs,
        )
        val encoded = prettyJson.encodeToString(LegacySourceMigratedMarker.serializer(), marker)
        val res = AtomicFileStore.writeTextAtomic(
            target = markerFile,
            content = encoded,
            maintainBackup = false,
        )
        if (!res.ok) {
            throw rescueFailure(
                "Failed to persist legacy migration completion marker for $sourceRelPath: ${res.errorMessage}",
                res.cause,
            )
        }
    }

    private fun mergePickupLedgers(
        target: PickupLedgerFile?,
        incoming: PickupLedgerFile,
        nowMs: Long,
    ): PickupLedgerFile {
        if (target == null) {
            return incoming.copy(
                schemaVersion = PICKUP_STATS_SCHEMA_VERSION,
                updatedAtMs = maxOf(incoming.updatedAtMs, nowMs),
            )
        }
        val mergedDays = LinkedHashMap<String, LinkedHashMap<Pair<String, String>, PickupItemRecord>>()
        fun addDay(dayKey: String, records: List<PickupItemRecord>) {
            if (dayKey.isBlank()) return
            val bucket = mergedDays.getOrPut(dayKey) { LinkedHashMap() }
            for (rec in records) {
                val name = rec.itemName.trim()
                if (name.isEmpty() || rec.count <= 0) continue
                val src = PickupSource.fromWire(rec.source).wire
                val key = name to src
                val prev = bucket[key]
                bucket[key] = if (prev == null) {
                    rec.copy(itemName = name, source = src)
                } else {
                    prev.copy(
                        count = prev.count + rec.count,
                        lastSeenAtMs = maxOf(prev.lastSeenAtMs, rec.lastSeenAtMs),
                    )
                }
            }
        }
        target.dailyByDay.forEach { (day, list) -> addDay(day, list) }
        incoming.dailyByDay.forEach { (day, list) -> addDay(day, list) }

        val mergedAllTime = LinkedHashMap<Pair<String, String>, PickupItemRecord>()
        fun addAllTime(records: List<PickupItemRecord>) {
            for (rec in records) {
                val name = rec.itemName.trim()
                if (name.isEmpty() || rec.count <= 0) continue
                val src = PickupSource.fromWire(rec.source).wire
                val key = name to src
                val prev = mergedAllTime[key]
                mergedAllTime[key] = if (prev == null) {
                    rec.copy(itemName = name, source = src)
                } else {
                    prev.copy(
                        count = prev.count + rec.count,
                        lastSeenAtMs = maxOf(prev.lastSeenAtMs, rec.lastSeenAtMs),
                    )
                }
            }
        }
        addAllTime(target.allTime)
        addAllTime(incoming.allTime)

        return PickupLedgerFile(
            schemaVersion = PICKUP_STATS_SCHEMA_VERSION,
            updatedAtMs = maxOf(target.updatedAtMs, incoming.updatedAtMs, nowMs),
            dailyByDay = mergedDays.mapValues { (_, v) -> v.values.toList() },
            allTime = mergedAllTime.values.toList(),
        )
    }

    private fun mergeDailyTodos(
        target: DailyTodoFile?,
        incoming: DailyTodoFile,
        nowMs: Long,
    ): DailyTodoFile {
        if (target == null) {
            return incoming.copy(
                schemaVersion = DAILY_TODO_SCHEMA_VERSION,
                updatedAtMs = maxOf(incoming.updatedAtMs, nowMs),
            )
        }
        val incomingIsNewerDay = incoming.dayKey > target.dayKey ||
            (incoming.dayKey == target.dayKey && incoming.updatedAtMs >= target.updatedAtMs)
        val mergedDayKey = if (incomingIsNewerDay) incoming.dayKey.ifBlank { target.dayKey } else target.dayKey.ifBlank { incoming.dayKey }
        val mergedWeekKey = maxOf(target.weekKey, incoming.weekKey)

        val neighborMap = LinkedHashMap<String, NeighborDailyProgress>()
        val primaryNeighbors = if (incomingIsNewerDay) incoming.neighborProgress else target.neighborProgress
        val secondaryNeighbors = if (incomingIsNewerDay) target.neighborProgress else incoming.neighborProgress
        val sameDay = target.dayKey.isNotBlank() && target.dayKey == incoming.dayKey
        for (n in primaryNeighbors) {
            if (n.neighborId.isNotBlank()) neighborMap[n.neighborId] = n
        }
        for (n in secondaryNeighbors) {
            if (n.neighborId.isBlank()) continue
            val prev = neighborMap[n.neighborId]
            neighborMap[n.neighborId] = when {
                prev == null -> if (sameDay) n else n.copy(talked = false, gifted = false)
                sameDay -> prev.copy(talked = prev.talked || n.talked, gifted = prev.gifted || n.gifted)
                else -> prev
            }
        }

        val itemMap = LinkedHashMap<String, CustomTodoItem>()
        val sameWeek = target.weekKey.isNotBlank() && target.weekKey == incoming.weekKey
        val primaryItems = if (incomingIsNewerDay) incoming.items else target.items
        val secondaryItems = if (incomingIsNewerDay) target.items else incoming.items
        for (item in primaryItems) {
            if (item.id.isNotBlank()) itemMap[item.id] = item
        }
        for (item in secondaryItems) {
            if (item.id.isBlank()) continue
            val prev = itemMap[item.id]
            val samePeriod = if (item.todoCadence == TodoCadence.WEEKLY) sameWeek else sameDay
            itemMap[item.id] = when {
                prev == null -> if (samePeriod) item else item.copy(completed = false)
                samePeriod -> prev.copy(
                    title = prev.title.ifBlank { item.title },
                    completed = prev.completed || item.completed,
                )
                else -> prev
            }
        }

        return DailyTodoFile(
            schemaVersion = DAILY_TODO_SCHEMA_VERSION,
            updatedAtMs = maxOf(target.updatedAtMs, incoming.updatedAtMs, nowMs),
            dayKey = mergedDayKey,
            weekKey = mergedWeekKey,
            neighborProgress = neighborMap.values.toList(),
            items = itemMap.values.toList(),
        )
    }

    private fun mergeSettledNeighbors(
        target: SettledNeighborsFile?,
        incoming: SettledNeighborsFile,
        nowMs: Long,
    ): SettledNeighborsFile {
        if (target == null) {
            val settled = incoming.settledIds.filter(String::isNotBlank).distinct()
            val met = (incoming.metIds.filter(String::isNotBlank) + settled).distinct()
            return SettledNeighborsFile(
                schemaVersion = NEIGHBOR_STORE_SCHEMA_VERSION,
                updatedAtMs = maxOf(incoming.updatedAtMs, nowMs),
                metIds = met,
                settledIds = settled,
            )
        }
        val settled = (target.settledIds + incoming.settledIds).filter(String::isNotBlank).distinct()
        val met = (target.metIds + incoming.metIds + settled).filter(String::isNotBlank).distinct()
        return SettledNeighborsFile(
            schemaVersion = NEIGHBOR_STORE_SCHEMA_VERSION,
            updatedAtMs = maxOf(target.updatedAtMs, incoming.updatedAtMs, nowMs),
            metIds = met,
            settledIds = settled,
        )
    }

    private fun collectSources(
        includeLegacyRoot: Boolean,
        completedLegacySources: Set<String>,
        legacyEntry: Pair<String, File>,
        unrecEntry: Pair<String, File>,
        target: File,
    ): List<Pair<String, File>> = buildList {
        val (legacyRel, legacyFile) = legacyEntry
        if (includeLegacyRoot &&
            legacyRel !in completedLegacySources &&
            !isLegacySourceMarkedMigrated(legacyFile)
        ) {
            add(legacyEntry)
        }
        add(unrecEntry)
    }.filter { (_, file) ->
        (file.isFile || AtomicFileStore.backupFileFor(file).isFile) &&
            !AtomicFileStore.sameCanonicalPath(file, target)
    }

    private fun mergeExtendedAlbumCategories(
        target: MutableMap<String, AlbumMajorCategoryRecord>,
        incoming: Map<String, AlbumMajorCategoryRecord>,
    ): Int {
        var changes = 0
        for ((rawMajor, srcMajor) in incoming) {
            val majorKey = rawMajor.trim().lowercase()
            if (majorKey.isEmpty() || srcMajor.subCategories.isEmpty()) continue
            val existingMajor = target[majorKey]
            val mergedSubs = LinkedHashMap<String, AlbumSubCategoryRecord>(existingMajor?.subCategories.orEmpty())
            var majorChanged = false
            for ((rawSub, srcSub) in srcMajor.subCategories) {
                val subKey = rawSub.trim().ifEmpty { majorKey }
                val existingSub = mergedSubs[subKey]
                if (existingSub == null) {
                    mergedSubs[subKey] = srcSub.copy(subName = subKey)
                    majorChanged = true
                    changes++
                } else {
                    val mergedNames = (existingSub.unlockedNames + srcSub.unlockedNames)
                        .map { it.trim() }
                        .filter { it.isNotEmpty() }
                        .distinct()
                    val mergedTotal = maxOf(existingSub.total, srcSub.total)
                    val rawCollected = maxOf(existingSub.collected, srcSub.collected)
                    val mergedCollected = if (mergedTotal > 0) rawCollected.coerceIn(0, mergedTotal) else rawCollected
                    val mergedUpdatedAt = maxOf(existingSub.updatedAtMs, srcSub.updatedAtMs)
                    if (mergedNames != existingSub.unlockedNames ||
                        mergedTotal > existingSub.total ||
                        mergedCollected > existingSub.collected
                    ) {
                        mergedSubs[subKey] = existingSub.copy(
                            collected = mergedCollected,
                            total = mergedTotal,
                            unlockedNames = mergedNames,
                            updatedAtMs = mergedUpdatedAt,
                        )
                        majorChanged = true
                        changes++
                    }
                }
            }
            if (majorChanged) {
                target[majorKey] = AlbumMajorCategoryRecord(
                    major = majorKey,
                    subCategories = mergedSubs,
                    updatedAtMs = maxOf(existingMajor?.updatedAtMs ?: 0L, srcMajor.updatedAtMs),
                )
            }
        }
        return changes
    }

    private fun scopedFile(
        layout: StorageLayout,
        accountKey: String,
        subDir: String,
        fileName: String,
        defaultDir: File,
    ): File = if (accountKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY) {
        File(defaultDir, fileName)
    } else {
        File(File(File(layout.accountsDir, accountKey), subDir), fileName)
    }

    private fun <T> readChecked(
        file: File,
        nowMs: Long,
        json: Json,
        serializer: KSerializer<T>,
        check: (T) -> Unit,
    ): AtomicReadResult<T> = AtomicFileStore.readText(
        primaryFile = file,
        nowEpochMs = nowMs,
        decoder = { raw -> json.decodeFromString(serializer, raw).also(check) },
    )

    private fun hasQuarantinedArtifacts(file: File): Boolean {
        val parent = file.parentFile ?: return false
        if (!parent.isDirectory) return false
        val primaryPrefix = "${file.name}.corrupt."
        val bakPrefix = "${file.name}.bak.corrupt."
        return parent.listFiles { f ->
            f.isFile && (f.name.startsWith(primaryPrefix) || f.name.startsWith(bakPrefix))
        }.orEmpty().isNotEmpty()
    }

    /**
     * 严检读取已有元数据或目标账本（P1-14 / V27e）：
     * 遇 `Corrupted` 或目录内已有 `.corrupt.*` 隔离证物时立即抛出 [StorageMigrationException] 中止迁移，
     * 彻底杜绝把损坏文件当作空文件覆写覆盖用户历史数据。
     */
    private fun <T> readExistingOrThrow(
        file: File,
        nowMs: Long,
        json: Json,
        serializer: KSerializer<T>,
        label: String,
        check: (T) -> Unit,
    ): T? = when (val res = readChecked(file, nowMs, json, serializer, check)) {
        AtomicReadResult.NotFound -> {
            if (hasQuarantinedArtifacts(file)) {
                throw rescueFailure(
                    "Aborted rescue because $label (${file.path}) has unresolved quarantined corrupt artifacts",
                )
            }
            null
        }
        is AtomicReadResult.Loaded -> res.value
        is AtomicReadResult.RecoveredFromBackup -> res.value
        is AtomicReadResult.Corrupted -> {
            Timber.e(res.primaryError, "Rescue aborted due to corrupted %s (%s): %s", label, file.path, res.message)
            throw rescueFailure("Aborted rescue due to corrupted $label (${file.path}): ${res.message}", res.primaryError)
        }
    }

    private fun <T> persistOrThrow(
        target: File,
        model: T,
        json: Json,
        serializer: KSerializer<T>,
        validator: (T) -> Boolean,
        label: String,
    ) {
        val encoded = json.encodeToString(serializer, model)
        val res = AtomicFileStore.writeTextAtomic(
            target = target,
            content = encoded,
            maintainBackup = true,
            existingValidator = { raw -> runCatching { validator(json.decodeFromString(serializer, raw)) }.getOrDefault(false) },
        )
        if (!res.ok) {
            Timber.e(res.cause, "Failed to persist rescued %s [%s]: %s", label, res.errorCode, res.errorMessage)
            throw rescueFailure("Failed to persist rescued $label: ${res.errorMessage}", res.cause)
        }
    }

    private fun rescueFailure(message: String, cause: Throwable? = null): StorageMigrationException =
        StorageMigrationException(
            errorCode = StorageErrorCode.LEGACY_RESCUE_FAILED,
            message = message,
            cause = cause,
        )

    private fun resolveTargetAccountKey(index: AccountIndexFile?, overrideKey: String?): String {
        if (!overrideKey.isNullOrBlank() &&
            (overrideKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY || AccountScopedStats.isValidAccountKey(overrideKey))
        ) {
            return overrideKey
        }
        if (index == null || !index.multiAccountEnabled) return AccountScopedStats.DEFAULT_ACCOUNT_KEY
        val validAccounts = index.accounts.filter { AccountScopedStats.isValidAccountKey(it.accountKey) }
        if (AccountScopedStats.isValidAccountKey(index.activeAccountKey) &&
            validAccounts.any { it.accountKey == index.activeAccountKey }
        ) {
            return index.activeAccountKey
        }
        if (index.activeAccountKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY) {
            return validAccounts.maxByOrNull { it.lastSeenAtMs }?.accountKey
                ?: AccountScopedStats.DEFAULT_ACCOUNT_KEY
        }
        return AccountScopedStats.DEFAULT_ACCOUNT_KEY
    }

    private fun isMoreCompleteFishingSession(
        candidate: FishingSessionRecord,
        existing: FishingSessionRecord,
    ): Boolean {
        if (candidate.catches != existing.catches) return candidate.catches > existing.catches
        if (candidate.casts != existing.casts) return candidate.casts > existing.casts
        val candClosed = candidate.endedAtMs != null
        val existClosed = existing.endedAtMs != null
        if (candClosed != existClosed) return candClosed
        if (candidate.durationSecs != existing.durationSecs) return candidate.durationSecs > existing.durationSecs
        return candidate.updatedAtMs > existing.updatedAtMs
    }

    private fun sha256FileOrNull(file: File): String? = try {
        sha256Hex(file)
    } catch (e: Exception) {
        if (e is CancellationException) throw e
        Timber.w(e, "Failed to hash file %s", file.path)
        null
    }
}
