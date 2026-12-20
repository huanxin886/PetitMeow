package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import timber.log.Timber

/** 图鉴同步断点（用于中断后续传，避免从头重复翻页）。 */
@Serializable
data class AlbumSyncCheckpoint(
    val category: String = "fish",
    val pageIndex: Int = 0,
    val collectedInRun: List<String> = emptyList(),
    val updatedAtMs: Long = 0L,
)

/** 万象收藏非生物大类（植物/家具/服饰/菜肴/杂物）下的单个子分类同步记录。 */
@Serializable
data class AlbumSubCategoryRecord(
    val subName: String,
    val collected: Int = 0,
    val total: Int = 0,
    val unlockedNames: List<String> = emptyList(),
    val updatedAtMs: Long = 0L,
)

/** 万象收藏非生物大类同步汇总（按子分类归档，支持套组总览与单品子分类共存）。 */
@Serializable
data class AlbumMajorCategoryRecord(
    val major: String,
    val subCategories: Map<String, AlbumSubCategoryRecord> = emptyMap(),
    val updatedAtMs: Long = 0L,
) {
    /** 优先采用「套组/套装」总览或单品子分类之和，避免套组/套装与单品重复累计。 */
    fun summaryProgress(): Pair<Int, Int> {
        val isOverview: (AlbumSubCategoryRecord) -> Boolean = {
            it.subName.contains("套组") || it.subName.contains("套組") ||
                it.subName.contains("套装") || it.subName.contains("套裝")
        }
        val overview = subCategories.values.firstOrNull(isOverview)
        val detailSubs = subCategories.values.filterNot(isOverview)
        val detailCollected = detailSubs.sumOf { sub ->
            if (sub.total > 0) {
                sub.collected.coerceIn(0, sub.total)
            } else {
                maxOf(sub.collected.coerceAtLeast(0), sub.unlockedNames.size)
            }
        }
        val detailTotal = detailSubs.sumOf { sub ->
            if (sub.total > 0) {
                sub.total
            } else {
                maxOf(sub.collected.coerceAtLeast(0), sub.unlockedNames.size)
            }
        }
        if (overview != null && overview.total > 0) {
            return maxOf(overview.collected.coerceIn(0, overview.total), detailCollected) to
                maxOf(overview.total, detailTotal)
        }
        return detailCollected to detailTotal
    }

    fun allUnlockedNames(): List<String> = subCategories.values
        .flatMap { it.unlockedNames }
        .distinct()
}

/**
 * 图鉴收集进度持久化文件（对齐上游 #717 存储格式，按物种 ID 集合落盘，
 * 并与 #748 游戏图鉴视图共享同一份收集态，同时扩展存储万象收藏其他大类同步进度）。
 */
@Serializable
data class AlbumProgressFile(
    val schemaVersion: Int = 1,
    val updatedAtMs: Long = 0L,
    val lastSyncAtMs: Long = 0L,
    val lastSyncSource: String = "manual",
    val collectedIds: List<String> = emptyList(),
    val checkpoint: AlbumSyncCheckpoint? = null,
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
)

enum class AlbumCollectionFilter {
    ALL,
    UNCOLLECTED,
    COLLECTED,
}

/** 单个游戏图鉴槽位（筛选时始终保留原始 1-based 槽位编号）。 */
data class AlbumHandbookSlot(
    val species: HarvestSpeciesSpec,
    val slotNumber: Int,
    val collected: Boolean,
)

/** 单个图鉴套分组（筛选时始终保留完整分组进度 collectedInSet / totalInSet）。 */
data class AlbumHandbookGroup(
    val set: HarvestSetSpec,
    val kind: HarvestKind,
    val totalInSet: Int,
    val collectedInSet: Int,
    val visibleSlots: List<AlbumHandbookSlot>,
)

data class AlbumKindProgress(
    val kind: HarvestKind,
    val collected: Int,
    val total: Int,
)

data class AlbumProgressSnapshot(
    val totalSpecies: Int = 0,
    val collectedCount: Int = 0,
    val collectedIds: Set<String> = emptySet(),
    val byKind: List<AlbumKindProgress> = emptyList(),
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
    val checkpoint: AlbumSyncCheckpoint? = null,
    val lastSyncAtMs: Long = 0L,
    val lastSyncSource: String = "manual",
    val updatedAtMs: Long = 0L,
) {
    companion object {
        val EMPTY = AlbumProgressSnapshot()
    }
}

data class AlbumSyncApplyResult(
    val matchedCount: Int,
    val addedCount: Int,
    val removedCount: Int,
    val unmatchedNames: List<String>,
)

/**
 * 317 种生物图鉴收集进度账本。
 *
 * - 支持手动单点勾选、批量标记、按图鉴套全选/取消；
 * - 支持 C++ `task_album_sync` 上报的 `album_sync_progress` / `album_sync_done` 增量合并与断点续传；
 * - 游戏图鉴分组严格遵循上游 #748 (`bd29efa6`) 顺序：`水生(fish) -> 陆地(insect) -> 海岸(shore)`，
 *   共 27 套 / 317 槽位，过滤时保留原始 1-based 槽位号与完整分组进度。
 */
class AlbumProgressStore(
    private val storageDir: File,
    private val catalog: HarvestCatalog,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private val lock = Any()
    private val json = Json {
        ignoreUnknownKeys = true
        encodeDefaults = true
        prettyPrint = true
    }

    private val progressFile = File(storageDir, PROGRESS_FILE_NAME)
    private val backupFile = File(storageDir, "$PROGRESS_FILE_NAME.bak")
    private val collectedSet = LinkedHashSet<String>()
    private val extendedCategoriesMap = LinkedHashMap<String, AlbumMajorCategoryRecord>()
    private var checkpoint: AlbumSyncCheckpoint? = null
    private var lastSyncAtMs: Long = 0L
    private var lastSyncSource: String = "manual"
    private var updatedAtMs: Long = 0L

    private val _state = MutableStateFlow(AlbumProgressSnapshot.EMPTY)
    val state: StateFlow<AlbumProgressSnapshot> = _state.asStateFlow()

    init {
        reload()
    }

    fun reload() {
        synchronized(lock) {
            collectedSet.clear()
            extendedCategoriesMap.clear()
            val parsed = readFileOrNull(progressFile) ?: readFileOrNull(backupFile)
            if (parsed != null && parsed.schemaVersion > 0) {
                for (id in parsed.collectedIds) {
                    if (catalog.byId.containsKey(id)) {
                        collectedSet.add(id)
                    }
                }
                extendedCategoriesMap.putAll(parsed.extendedCategories)
                checkpoint = parsed.checkpoint
                lastSyncAtMs = parsed.lastSyncAtMs
                lastSyncSource = parsed.lastSyncSource
                updatedAtMs = parsed.updatedAtMs
            } else {
                checkpoint = null
                lastSyncAtMs = 0L
                lastSyncSource = "manual"
                updatedAtMs = 0L
            }
            publishLocked()
        }
    }

    /** 切换单个物种的已收集状态，返回切换后的新状态。 */
    fun toggleCollected(speciesId: String): Boolean = synchronized(lock) {
        if (!catalog.byId.containsKey(speciesId)) return false
        val nowCollected = if (collectedSet.contains(speciesId)) {
            collectedSet.remove(speciesId)
            false
        } else {
            collectedSet.add(speciesId)
            true
        }
        updatedAtMs = clock()
        persistLocked()
        publishLocked()
        nowCollected
    }

    /** 批量标记指定物种为已收集或未收集，返回实际变更条数。 */
    fun setCollectedBatch(speciesIds: Collection<String>, collected: Boolean): Int = synchronized(lock) {
        var changed = 0
        for (id in speciesIds) {
            if (!catalog.byId.containsKey(id)) continue
            val modified = if (collected) collectedSet.add(id) else collectedSet.remove(id)
            if (modified) changed += 1
        }
        if (changed > 0) {
            updatedAtMs = clock()
            persistLocked()
            publishLocked()
        }
        changed
    }

    /** 按图鉴套一键全选或取消全选。 */
    fun markSetCollected(setId: String, collected: Boolean): Int {
        val ids = catalog.species.filter { it.set == setId }.map { it.id }
        return setCollectedBatch(ids, collected)
    }

    /**
     * 将图鉴同步 OCR 产出的生物名称列表匹配到 317 目录并合入进度。
     * - 默认采用合并模式（不误删手动勾选）；
     * - `overwrite=true` 且传入 `categories` 时，仅覆盖所选分类的旧记录，保留未扫描分类；
     * - `overwrite=true` 且 `categories == null` 时覆盖全部 317 物种记录。
     */
    fun applySyncNames(
        rawNames: Collection<String>,
        overwrite: Boolean = false,
        source: String = "album_sync",
        categories: Set<HarvestKind>? = null,
    ): AlbumSyncApplyResult = synchronized(lock) {
        val matchedIds = LinkedHashSet<String>()
        val unmatched = mutableListOf<String>()
        for (raw in rawNames) {
            val trimmed = raw.trim()
            if (trimmed.isEmpty()) continue
            val direct = catalog.match(trimmed)
            val resolved = if (direct.matched && direct.species != null) {
                direct.species
            } else {
                fuzzyMatchEditDistanceOne(direct.normalizedText)
            }
            if (resolved != null) {
                if (categories == null || resolved.harvestKind in categories) {
                    matchedIds.add(resolved.id)
                }
            } else {
                unmatched.add(trimmed)
            }
        }
        var added = 0
        var removed = 0
        if (overwrite) {
            val prev = collectedSet.toSet()
            if (categories == null || categories.isEmpty()) {
                removed = prev.count { it !in matchedIds }
                added = matchedIds.count { it !in prev }
                collectedSet.clear()
                collectedSet.addAll(matchedIds)
            } else {
                // 仅清空所选分类下的旧记录，完整保留未参与本次扫描的其他分类
                val scopedPrev = prev.filter { id ->
                    val kind = catalog.byId[id]?.harvestKind
                    kind != null && kind in categories
                }.toSet()
                removed = scopedPrev.count { it !in matchedIds }
                added = matchedIds.count { it !in prev }
                collectedSet.removeAll(scopedPrev)
                collectedSet.addAll(matchedIds)
            }
        } else {
            for (id in matchedIds) {
                if (collectedSet.add(id)) added += 1
            }
        }
        val now = clock()
        lastSyncAtMs = now
        lastSyncSource = source
        updatedAtMs = now
        persistLocked()
        publishLocked()
        AlbumSyncApplyResult(
            matchedCount = matchedIds.size,
            addedCount = added,
            removedCount = removed,
            unmatchedNames = unmatched,
        )
    }

    fun updateCheckpoint(category: String, pageIndex: Int, newlyCollectedIds: Collection<String> = emptyList()) {
        synchronized(lock) {
            val merged = LinkedHashSet<String>(checkpoint?.collectedInRun.orEmpty())
            for (id in newlyCollectedIds) {
                if (catalog.byId.containsKey(id)) {
                    merged.add(id)
                    collectedSet.add(id)
                }
            }
            val now = clock()
            checkpoint = AlbumSyncCheckpoint(
                category = category,
                pageIndex = pageIndex.coerceAtLeast(0),
                collectedInRun = merged.toList(),
                updatedAtMs = now,
            )
            updatedAtMs = now
            persistLocked()
            publishLocked()
        }
    }

    fun clearCheckpoint() {
        synchronized(lock) {
            if (checkpoint == null) return
            checkpoint = null
            updatedAtMs = clock()
            persistLocked()
            publishLocked()
        }
    }

    fun clearAll(): Boolean = synchronized(lock) {
        collectedSet.clear()
        extendedCategoriesMap.clear()
        checkpoint = null
        lastSyncAtMs = 0L
        lastSyncSource = "manual"
        updatedAtMs = clock()
        val ok = persistLocked()
        publishLocked()
        ok
    }

    /** 合并或覆写万象收藏非生物大类（植物/家具/服饰/菜肴/杂物）的子分类同步记录。 */
    fun applyExtendedCategorySync(
        major: String,
        subName: String,
        collected: Int,
        total: Int,
        unlockedNames: Collection<String>,
        overwrite: Boolean = false,
        source: String = "album_sync",
    ) = synchronized(lock) {
        val majorKey = major.trim().lowercase()
        if (majorKey.isEmpty()) return@synchronized
        val subKey = subName.trim().ifEmpty { majorKey }
        val now = clock()
        val existingMajor = extendedCategoriesMap[majorKey]
        val existingSub = existingMajor?.subCategories?.get(subKey)
        val mergedNames = if (overwrite || existingSub == null) {
            unlockedNames.map { it.trim() }.filter { it.isNotEmpty() }.distinct()
        } else {
            (existingSub.unlockedNames + unlockedNames.map { it.trim() }.filter { it.isNotEmpty() }).distinct()
        }
        val authoritativeHeader = total > 0
        val finalTotal = if (overwrite || existingSub == null) {
            if (authoritativeHeader) {
                total
            } else {
                maxOf(collected.coerceAtLeast(0), mergedNames.size)
            }
        } else {
            if (authoritativeHeader) {
                maxOf(existingSub.total, total)
            } else {
                maxOf(existingSub.total, collected.coerceAtLeast(0), mergedNames.size)
            }
        }
        val finalCollected = if (overwrite || existingSub == null) {
            if (authoritativeHeader) {
                collected.coerceIn(0, finalTotal)
            } else {
                maxOf(collected.coerceAtLeast(0), mergedNames.size)
            }
        } else {
            if (authoritativeHeader) {
                maxOf(existingSub.collected, collected).coerceIn(0, finalTotal)
            } else {
                maxOf(existingSub.collected, collected.coerceAtLeast(0), mergedNames.size)
            }
        }
        val updatedSubs = LinkedHashMap<String, AlbumSubCategoryRecord>(
            existingMajor?.subCategories.orEmpty(),
        )
        updatedSubs[subKey] = AlbumSubCategoryRecord(
            subName = subKey,
            collected = finalCollected,
            total = finalTotal,
            unlockedNames = mergedNames,
            updatedAtMs = now,
        )
        extendedCategoriesMap[majorKey] = AlbumMajorCategoryRecord(
            major = majorKey,
            subCategories = updatedSubs,
            updatedAtMs = now,
        )
        lastSyncAtMs = now
        lastSyncSource = source
        updatedAtMs = now
        persistLocked()
        publishLocked()
    }

    /** 处理 C++ 侧 `task_album_sync` 上报的进度与完成事件。 */
    fun onMetric(payload: ParsedMetricPayload) {
        when (payload.phase) {
            PHASE_ALBUM_SYNC_PROGRESS -> {
                val category = payload.extras["category"] ?: "fish"
                val pageIndex = payload.extras["page"]?.toIntOrNull()
                    ?: payload.counters["page"]?.toInt()
                    ?: 0
                val rawNames = payload.extras["names"]
                    ?.split('|')
                    ?.map { it.trim() }
                    ?.filter { it.isNotEmpty() }
                    .orEmpty()
                val matchedIds = mutableListOf<String>()
                for (name in rawNames) {
                    val m = catalog.match(name)
                    val sp = if (m.matched) m.species else fuzzyMatchEditDistanceOne(m.normalizedText)
                    if (sp != null) matchedIds.add(sp.id)
                }
                updateCheckpoint(category = category, pageIndex = pageIndex, newlyCollectedIds = matchedIds)
            }
            PHASE_ALBUM_SYNC_CATEGORY_DONE -> {
                val major = payload.extras["major"]?.trim().orEmpty()
                if (major.isNotEmpty()) {
                    val sub = payload.extras["sub"]?.trim().orEmpty().ifEmpty { major }
                    val collected = payload.counters["collected"]?.toInt()
                        ?: payload.extras["collected"]?.toIntOrNull()
                        ?: 0
                    val total = payload.counters["total"]?.toInt()
                        ?: payload.extras["total"]?.toIntOrNull()
                        ?: 0
                    val overwrite = payload.extras["overwrite"] == "true" || payload.extras["overwrite"] == "1"
                    val rawNames = payload.extras["names"]
                        ?.split('|')
                        ?.map { it.trim() }
                        ?.filter { it.isNotEmpty() }
                        .orEmpty()
                    applyExtendedCategorySync(
                        major = major,
                        subName = sub,
                        collected = collected,
                        total = total,
                        unlockedNames = rawNames,
                        overwrite = overwrite,
                    )
                }
            }
            PHASE_ALBUM_SYNC_DONE -> {
                val rawNames = payload.extras["names"]
                    ?.split('|')
                    ?.map { it.trim() }
                    ?.filter { it.isNotEmpty() }
                    .orEmpty()
                val overwrite = payload.extras["overwrite"] == "true" || payload.extras["overwrite"] == "1"
                val scannedKinds = payload.extras["categories"]
                    ?.split(',', '|')
                    ?.mapNotNull { HarvestKind.fromWire(it) }
                    ?.toSet()
                    ?.takeIf { it.isNotEmpty() }
                if (overwrite || rawNames.isNotEmpty()) {
                    applySyncNames(
                        rawNames = rawNames,
                        overwrite = overwrite,
                        source = "album_sync",
                        categories = scannedKinds,
                    )
                }
                clearCheckpoint()
            }
        }
    }

    /**
     * 按游戏内图鉴顺序（#748：`水生 -> 陆地 -> 海岸`，27 套 / 317 槽位）构建分组视图。
     * 筛选时保留每个槽位的原始 1-based 编号与完整分组进度。
     */
    fun buildHandbookGroups(
        kindFilter: HarvestKind? = null,
        collectionFilter: AlbumCollectionFilter = AlbumCollectionFilter.ALL,
        query: String = "",
    ): List<AlbumHandbookGroup> {
        val collectedSnapshot = _state.value.collectedIds
        return buildHandbookGroups(catalog, collectedSnapshot, kindFilter, collectionFilter, query)
    }

    private fun fuzzyMatchEditDistanceOne(normalized: String): HarvestSpeciesSpec? {
        if (normalized.length < 2) return null
        var candidate: HarvestSpeciesSpec? = null
        for (sp in catalog.species) {
            val target = HarvestCatalog.normalizeLookupText(sp.name)
            if (isEditDistanceOne(normalized, target)) {
                if (candidate != null) return null // 歧义时宁缺毋滥
                candidate = sp
            }
        }
        return candidate
    }

    private fun publishLocked() {
        val snapshotIds = collectedSet.toSet()
        val byKind = HANDBOOK_KIND_ORDER.map { kind ->
            val speciesOfKind = catalog.species.filter { it.harvestKind == kind }
            AlbumKindProgress(
                kind = kind,
                collected = speciesOfKind.count { it.id in snapshotIds },
                total = speciesOfKind.size,
            )
        }
        _state.value = AlbumProgressSnapshot(
            totalSpecies = catalog.species.size,
            collectedCount = snapshotIds.size,
            collectedIds = snapshotIds,
            byKind = byKind,
            extendedCategories = extendedCategoriesMap.toMap(),
            checkpoint = checkpoint,
            lastSyncAtMs = lastSyncAtMs,
            lastSyncSource = lastSyncSource,
            updatedAtMs = updatedAtMs,
        )
    }

    private fun persistLocked(): Boolean {
        return runCatching {
            if (!storageDir.exists()) storageDir.mkdirs()
            val payload = AlbumProgressFile(
                schemaVersion = 1,
                updatedAtMs = updatedAtMs,
                lastSyncAtMs = lastSyncAtMs,
                lastSyncSource = lastSyncSource,
                collectedIds = collectedSet.toList(),
                checkpoint = checkpoint,
                extendedCategories = extendedCategoriesMap.toMap(),
            )
            val tmp = File(storageDir, "$PROGRESS_FILE_NAME.tmp")
            tmp.writeText(json.encodeToString(payload), Charsets.UTF_8)
            if (progressFile.exists()) {
                runCatching { progressFile.copyTo(backupFile, overwrite = true) }
            }
            try {
                Files.move(
                    tmp.toPath(),
                    progressFile.toPath(),
                    StandardCopyOption.REPLACE_EXISTING,
                    StandardCopyOption.ATOMIC_MOVE,
                )
            } catch (_: AtomicMoveNotSupportedException) {
                Files.move(tmp.toPath(), progressFile.toPath(), StandardCopyOption.REPLACE_EXISTING)
            }
            true
        }.onFailure { err ->
            Timber.w(err, "AlbumProgressStore persist failed")
        }.getOrDefault(false)
    }

    private fun readFileOrNull(file: File): AlbumProgressFile? {
        if (!file.isFile) return null
        return runCatching {
            json.decodeFromString<AlbumProgressFile>(file.readText(Charsets.UTF_8))
        }.onFailure { err ->
            Timber.w(err, "AlbumProgressStore read failed: %s", file.name)
        }.getOrNull()
    }

    companion object {
        const val PROGRESS_FILE_NAME = "album_progress.json"
        const val ALBUM_SYNC_TASK_ENTRY = "PetitAlbumSync"
        const val PHASE_ALBUM_SYNC_PROGRESS = "album_sync_progress"
        const val PHASE_ALBUM_SYNC_CATEGORY_DONE = "album_sync_category_done"
        const val PHASE_ALBUM_SYNC_DONE = "album_sync_done"

        /** 万象收藏非生物五大类固定展示顺序：植物 -> 家具 -> 服饰 -> 菜肴 -> 杂物。 */
        val EXTENDED_MAJOR_ORDER: List<String> = listOf(
            "plant",
            "furniture",
            "clothing",
            "dish",
            "misc",
        )

        /** 构造图鉴断点续扫 patch；overwrite=true 时跳过注入以从头全量覆盖。 */
        fun buildResumePatch(
            existingPatches: List<JsonObject>,
            checkpoint: AlbumSyncCheckpoint?,
        ): JsonObject? {
            val cp = checkpoint ?: return null
            val cat = cp.category.trim()
            if (cat.isEmpty()) return null
            val overwrite = existingPatches.asReversed().firstNotNullOfOrNull { patch ->
                val node = patch[ALBUM_SYNC_TASK_ENTRY] as? JsonObject ?: return@firstNotNullOfOrNull null
                val cap = node["custom_action_param"] as? JsonObject ?: return@firstNotNullOfOrNull null
                val prim = cap["overwrite"] as? JsonPrimitive ?: return@firstNotNullOfOrNull null
                prim.booleanOrNull ?: prim.content.equals("true", ignoreCase = true)
            } ?: false
            if (overwrite) return null
            return JsonObject(
                mapOf(
                    ALBUM_SYNC_TASK_ENTRY to JsonObject(
                        mapOf(
                            "custom_action_param" to JsonObject(
                                mapOf(
                                    "resume_category" to JsonPrimitive(cat),
                                    "resume_page" to JsonPrimitive(cp.pageIndex.coerceAtLeast(0)),
                                ),
                            ),
                        ),
                    ),
                ),
            )
        }

        /** 上游 #748 游戏内图鉴大类顺序：水生 -> 陆地 -> 海岸。 */
        val HANDBOOK_KIND_ORDER: List<HarvestKind> = listOf(
            HarvestKind.FISH,
            HarvestKind.INSECT,
            HarvestKind.SHORE,
        )

        /** 纯函数：按 #748 游戏图鉴顺序构建分组，过滤时严格保留原 1-based 槽位号与完整分组进度。 */
        fun buildHandbookGroups(
            catalog: HarvestCatalog,
            collectedIds: Set<String>,
            kindFilter: HarvestKind? = null,
            collectionFilter: AlbumCollectionFilter = AlbumCollectionFilter.ALL,
            query: String = "",
        ): List<AlbumHandbookGroup> {
            val trimmedQuery = query.trim().lowercase()
            val speciesBySet = catalog.species.groupBy { it.set }
            val result = mutableListOf<AlbumHandbookGroup>()

            val kinds = if (kindFilter != null) listOf(kindFilter) else HANDBOOK_KIND_ORDER
            for (kind in kinds) {
                val setsOfKind = catalog.sets.filter { it.harvestKind == kind }
                for (set in setsOfKind) {
                    val rawSpecies = speciesBySet[set.id].orEmpty()
                        .sortedWith(
                            compareBy<HarvestSpeciesSpec> {
                                if (it.slotIndex > 0) it.slotIndex else Int.MAX_VALUE
                            }.thenBy { it.id.toLongOrNull() ?: Long.MAX_VALUE }
                                .thenBy { it.id },
                        )
                    if (rawSpecies.isEmpty()) continue
                    val fullSlots = rawSpecies.mapIndexed { idx, sp ->
                        val slotNum = if (sp.slotIndex > 0) sp.slotIndex else idx + 1
                        AlbumHandbookSlot(
                            species = sp,
                            slotNumber = slotNum,
                            collected = sp.id in collectedIds,
                        )
                    }
                    val collectedInSet = fullSlots.count { it.collected }
                    val visible = fullSlots.filter { slot ->
                        val matchCollected = when (collectionFilter) {
                            AlbumCollectionFilter.ALL -> true
                            AlbumCollectionFilter.COLLECTED -> slot.collected
                            AlbumCollectionFilter.UNCOLLECTED -> !slot.collected
                        }
                        if (!matchCollected) return@filter false
                        if (trimmedQuery.isEmpty()) return@filter true
                        slot.species.name.lowercase().contains(trimmedQuery) ||
                            slot.species.nameEn.lowercase().contains(trimmedQuery) ||
                            slot.species.habitat.lowercase().contains(trimmedQuery) ||
                            slot.species.where.lowercase().contains(trimmedQuery) ||
                            slot.species.sources.any { it.lowercase().contains(trimmedQuery) }
                    }
                    if (visible.isNotEmpty()) {
                        result.add(
                            AlbumHandbookGroup(
                                set = set,
                                kind = kind,
                                totalInSet = fullSlots.size,
                                collectedInSet = collectedInSet,
                                visibleSlots = visible,
                            ),
                        )
                    }
                }
            }
            return result
        }

        internal fun isEditDistanceOne(a: String, b: String): Boolean {
            val la = a.length
            val lb = b.length
            if (kotlin.math.abs(la - lb) > 1) return false
            if (la == lb) {
                var diffs = 0
                for (i in 0 until la) {
                    if (a[i] != b[i] && ++diffs > 1) return false
                }
                return diffs == 1
            }
            val shorter = if (la < lb) a else b
            val longer = if (la < lb) b else a
            var i = 0
            var j = 0
            var skipped = false
            while (i < shorter.length && j < longer.length) {
                if (shorter[i] == longer[j]) {
                    i++
                    j++
                } else if (skipped) {
                    return false
                } else {
                    skipped = true
                    j++
                }
            }
            return true
        }
    }
}

/** 进程级图鉴收集进度总线，随当前选中账号目录热切换。 */
object AlbumProgressBus {
    private val lock = Any()
    private var store: AlbumProgressStore? = null
    private var catalogRef: HarvestCatalog = HarvestCatalog.EMPTY

    private val _state = MutableStateFlow(AlbumProgressSnapshot.EMPTY)
    val state: StateFlow<AlbumProgressSnapshot> = _state.asStateFlow()

    fun initialize(
        storageDir: File,
        catalogProvider: () -> HarvestCatalog,
        clock: () -> Long = System::currentTimeMillis,
    ): AlbumProgressStore {
        val loadedCatalog = runCatching(catalogProvider).getOrDefault(HarvestCatalog.EMPTY)
        val created = AlbumProgressStore(storageDir = storageDir, catalog = loadedCatalog, clock = clock)
        synchronized(lock) {
            catalogRef = loadedCatalog
            store = created
            _state.value = created.state.value
        }
        return created
    }

    fun switchStorageDir(storageDir: File, clock: () -> Long = System::currentTimeMillis) {
        synchronized(lock) {
            val created = AlbumProgressStore(storageDir = storageDir, catalog = catalogRef, clock = clock)
            store = created
            _state.value = created.state.value
        }
    }

    fun catalog(): HarvestCatalog = synchronized(lock) { catalogRef }

    fun onMetric(payload: ParsedMetricPayload) {
        synchronized(lock) {
            val active = store ?: return
            runCatching {
                active.onMetric(payload)
                _state.value = active.state.value
            }.onFailure { err ->
                Timber.w(err, "AlbumProgressBus.onMetric failed for phase=%s", payload.phase)
            }
        }
    }

    fun toggleCollected(speciesId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.toggleCollected(speciesId)
        _state.value = active.state.value
        res
    }

    fun setCollectedBatch(speciesIds: Collection<String>, collected: Boolean): Int = synchronized(lock) {
        val active = store ?: return 0
        val res = active.setCollectedBatch(speciesIds, collected)
        _state.value = active.state.value
        res
    }

    fun markSetCollected(setId: String, collected: Boolean): Int = synchronized(lock) {
        val active = store ?: return 0
        val res = active.markSetCollected(setId, collected)
        _state.value = active.state.value
        res
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.clearAll()
        _state.value = active.state.value
        res
    }
}
