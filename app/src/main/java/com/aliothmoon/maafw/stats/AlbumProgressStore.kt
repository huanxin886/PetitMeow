package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.security.MessageDigest
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import timber.log.Timber

/**
 * 单个图鉴页签的同步扫描报告（对齐上游 PR #1683 5-gate 安全过期清理契约）。
 *
 * - [tabKey]：页签键（如 `"fish"` / `"insect"` / `"shore"` / `"furniture-living"` / `"clothing-tools"`）；
 * - [reportedCount]：游戏标题栏解析出的已收集件数（`< 0` 表示未解析到，无法判为 `whole`）；
 * - [reportedTotal]：游戏标题栏解析出的该页总数（`null` 表示未解析到，无法判为 `covered`）；
 * - [matchedNames]：本次 OCR 原始识别出的名称列表（用于校验 `matchedNames.size == reportedCount`）；
 * - [matchedIds]：显式提供的已解析条目 ID 集合；为空且属于生物页签时由 [AlbumProgressStore] 自动解析；
 * - [guessed]：是否存在 1 字编辑距离或模糊猜测匹配（上游或本地任一侧为 `true` 均禁止提出过期清理）；
 * - [picked]：是否仅为用户从中断扫描中手动挑选的部分条目（非整页扫描）；
 * - [categoryKey]：所属大类键（未显式传入时按 [tabKey] 推导，如 `"furniture-*" -> "furniture"`）；
 * - [categoryKnownIds]：该分类/页签图鉴已知全量条目 ID 集合（生物分类默认由 [HarvestCatalog] 推导）；
 * - [excludedFromStaleIds]：无独立图鉴页签、无法由游戏判断收集状态的条目 ID（如服饰 `skin-tone`）；
 * - [itemKindsById]：条目 ID 到子类 kind 的映射（用于自动识别并排除 `skin-tone`）。
 */
data class AlbumTabSyncReport(
    val tabKey: String,
    val reportedCount: Int,
    val reportedTotal: Int? = null,
    val matchedNames: List<String> = emptyList(),
    val matchedIds: Set<String>? = null,
    val guessed: Boolean = false,
    val picked: Boolean = false,
    val categoryKey: String? = null,
    val categoryKnownIds: Set<String>? = null,
    val excludedFromStaleIds: Set<String> = emptySet(),
    val itemKindsById: Map<String, String> = emptyMap(),
    val radiantNames: List<String> = emptyList(),
    val radiantIds: Set<String>? = null,
    val reviewCrops: List<AlbumReviewCropRecord> = emptyList(),
)

/** 已完整扫描但游戏页签总数少于图鉴已知条目数（无法确认过期项）的告警范围。 */
data class AlbumUncoveredScope(
    val categoryKey: String,
    val tabs: List<String>,
    val reportedTotal: Int,
    val knownCount: Int,
)

/** 通过全部 5 道门禁校验、待用户确认取消或保留的单条过期标记。 */
data class AlbumStaleItem(
    val id: String,
    val displayName: String,
    val categoryKey: String,
)

/**
 * 图鉴安全同步方案（对齐上游 PR #1683）：
 * - [added]：本次新识别且尚未标记的条目 ID（始终可安全增补）；
 * - [stale]：通过全部 5 道门禁校验、待用户弹窗确认取消或保留的过期条目 ID 集合；
 * - [staleItems]：附带可读名称与分类键的过期条目列表（供 UI 逐项勾选取消/保留）；
 * - [uncovered]：已完整扫描但 `reportedTotal < knownCount` 的页签/大类列表；
 * - [settled]：已满足 `whole && covered`、可视为权威全量结论的分类键集合；
 * - [accountCertain]：本次同步是否已确认游戏账号 UID。
 */
data class AlbumSyncProposal(
    val added: Set<String> = emptySet(),
    val stale: Set<String> = emptySet(),
    val staleItems: List<AlbumStaleItem> = emptyList(),
    val uncovered: List<AlbumUncoveredScope> = emptyList(),
    val settled: Set<String> = emptySet(),
    val accountCertain: Boolean = false,
    val addedRadiant: Set<String> = emptySet(),
    val pendingReviewCrops: List<AlbumReviewCropRecord> = emptyList(),
    val unmarkBeforeMs: Long? = null,
) {
    val hasStale: Boolean get() = stale.isNotEmpty()
    val hasUncovered: Boolean get() = uncovered.isNotEmpty()
    val requiresUserAttention: Boolean get() = hasStale || hasUncovered

    companion object {
        val EMPTY = AlbumSyncProposal()
    }
}

/** 用户确认清理过期标记的原子执行结果。 */
data class AlbumStaleCleanupResult(
    val removedCount: Int,
    val keptAddedCount: Int,
    val persisted: Boolean,
)

/**
 * 含 `keptMarks` 的落盘信封（与 [AlbumProgressFile] JSON 键完全兼容）：
 * - 读取旧版不含 `keptMarks` 的 `album_progress.json` 时默认空集；
 * - 其他使用 [AppJson.Pretty] (`ignoreUnknownKeys = true`) 读取 [AlbumProgressFile] 的调用方无缝兼容。
 */
@Serializable
private data class AlbumProgressEnvelope(
    val schemaVersion: Int = 1,
    val updatedAtMs: Long = 0L,
    val lastSyncAtMs: Long = 0L,
    val lastSyncSource: String = "manual",
    val collectedIds: List<String> = emptyList(),
    val collectedAtMs: Map<String, Long> = emptyMap(),
    val radiantSpeciesIds: Set<String> = emptySet(),
    val radiantGlowEnabled: Boolean = true,
    val checkpoint: AlbumSyncCheckpoint? = null,
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
    val keptMarks: Set<String> = emptySet(),
    val ocrCorrections: Map<String, String> = emptyMap(),
    val recentReviewCrops: List<AlbumReviewCropRecord> = emptyList(),
    val lastSyncSummary: AlbumLastSyncSummary? = null,
)

/**
 * 317 种生物图鉴收集进度账本。
 *
 * - 支持手动单点勾选、批量标记、按图鉴套全选/取消；
 * - 支持 C++ `task_album_sync` 上报的 `album_sync_progress` / `album_sync_done` 增量合并与断点续传；
 * - 对齐上游 PR #1683：移除盲目覆盖，改为 5 道门禁校验后提出过期清理方案，并按账号持久化 `keptMarks`；
 * - 游戏图鉴分组严格遵循上游 #748 (`bd29efa6`) 顺序：`水生(fish) -> 陆地(insect) -> 海岸(shore)`，
 *   共 27 套 / 317 槽位，过滤时保留原始 1-based 槽位号与完整分组进度。
 */
class AlbumProgressStore(
    private val storageDir: File,
    private val catalog: HarvestCatalog,
    private val clock: () -> Long = System::currentTimeMillis,
    private val activeAccountKeyProvider: () -> String? = { null },
) {
    private val lock = Any()
    private val json = AppJson.Pretty

    private val progressFile = File(storageDir, PROGRESS_FILE_NAME)
    private val collectedSet = LinkedHashSet<String>()
    private val collectedAtMsMap = LinkedHashMap<String, Long>()
    private val markOrderById = LinkedHashMap<String, Long>()
    private var nextMarkOrder: Long = 0L
    private val radiantSet = LinkedHashSet<String>()
    private var radiantGlowEnabled: Boolean = true
    private val keptMarksSet = LinkedHashSet<String>()
    private val extendedCategoriesMap = LinkedHashMap<String, AlbumMajorCategoryRecord>()
    private val ocrCorrectionsMap = LinkedHashMap<String, String>()
    private val recentReviewCropsList = ArrayList<AlbumReviewCropRecord>()
    private var lastSyncSummary: AlbumLastSyncSummary? = null
    private var checkpoint: AlbumSyncCheckpoint? = null
    private var activeScanPreMarks: Set<String>? = null
    private var activeScanStartedAtMs: Long? = null
    private var activeScanMarkOrder: Long? = null
    private var pendingProposalScanMarkOrder: Long? = null
    private var lastSyncAtMs: Long = 0L
    private var lastSyncSource: String = "manual"
    private var updatedAtMs: Long = 0L

    private val _state = MutableStateFlow(AlbumProgressSnapshot.EMPTY)
    val state: StateFlow<AlbumProgressSnapshot> = _state.asStateFlow()

    private val _keptMarks = MutableStateFlow<Set<String>>(emptySet())
    val keptMarks: StateFlow<Set<String>> = _keptMarks.asStateFlow()

    private val _pendingProposal = MutableStateFlow<AlbumSyncProposal?>(null)
    val pendingProposal: StateFlow<AlbumSyncProposal?> = _pendingProposal.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = "AlbumProgressStore",
        fileProvider = { progressFile },
        decoder = ::decodeValidProgress,
        encoder = { payload -> json.encodeToString(payload) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

    internal val storageDirectory: File
        get() = storageDir

    init {
        reload()
    }

    fun reload() {
        synchronized(lock) {
            collectedSet.clear()
            collectedAtMsMap.clear()
            markOrderById.clear()
            radiantSet.clear()
            radiantGlowEnabled = true
            keptMarksSet.clear()
            extendedCategoriesMap.clear()
            ocrCorrectionsMap.clear()
            recentReviewCropsList.clear()
            lastSyncSummary = null
            activeScanPreMarks = null
            activeScanStartedAtMs = null
            activeScanMarkOrder = null
            pendingProposalScanMarkOrder = null
            _pendingProposal.value = null
            val parsed = guard.load(nowMs = clock())
            if (parsed != null) {
                for (id in parsed.collectedIds) {
                    if (catalog.byId.containsKey(id)) {
                        collectedSet.add(id)
                    }
                }
                // 焕彩必然隐含已收集，落盘损坏或旧数据缺 collected 时自动补齐不变量
                for (id in parsed.radiantSpeciesIds) {
                    if (catalog.byId.containsKey(id)) {
                        radiantSet.add(id)
                        collectedSet.add(id)
                    }
                }
                for ((id, ts) in parsed.collectedAtMs) {
                    if (id in collectedSet && ts > 0L) {
                        collectedAtMsMap[id] = ts
                    }
                }
                radiantGlowEnabled = parsed.radiantGlowEnabled
                for (id in parsed.keptMarks) {
                    val trimmed = id.trim()
                    if (trimmed.isNotEmpty()) {
                        keptMarksSet.add(trimmed)
                    }
                }
                for ((key, speciesId) in parsed.ocrCorrections) {
                    val cleanKey = key.trim()
                    val cleanId = speciesId.trim()
                    if (cleanKey.isNotEmpty() &&
                        !AlbumCropValidator.containsPlainNineDigitUid(cleanKey) &&
                        catalog.byId.containsKey(cleanId)
                    ) {
                        ocrCorrectionsMap[cleanKey] = cleanId
                    }
                }
                recentReviewCropsList.addAll(sanitizeReviewCrops(parsed.recentReviewCrops))
                lastSyncSummary = parsed.lastSyncSummary?.let { summary ->
                    summary.copy(
                        pendingReviewCropCount = recentReviewCropsList.size,
                        pendingMaxReviewCount = recentReviewCropsList.count { it.requiresMaxReview },
                    )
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

    /**
     * 记录扫描开始前的本地已标记快照及可选扫描起点时间戳 [scanStartedAtMs]（PR #1917 `unmark_before` 护栏），
     * 确保扫描中途或之后手动新标记/重新标记的条目绝不会被迟到的异步扫描结果误撤。
     */
    fun capturePreScanSnapshot(scanStartedAtMs: Long? = null): Set<String> = synchronized(lock) {
        val snap = collectedSet.toSet()
        activeScanPreMarks = snap
        activeScanStartedAtMs = scanStartedAtMs?.takeIf { it > 0L }
        activeScanMarkOrder = nextMarkOrder
        snap
    }

    /** 清空活动扫描的预扫描快照与起点时间戳，避免中止或异常退出的旧运行泄漏给后续同步。 */
    fun clearPreScanSnapshot() {
        synchronized(lock) {
            activeScanPreMarks = null
            activeScanStartedAtMs = null
            activeScanMarkOrder = null
        }
    }

    /** 查询某物种首次/最近一次重新标记为已收集的毫秒时间戳（旧存档缺时间戳时返回 `null`）。 */
    fun getCollectedAtMs(speciesId: String): Long? = synchronized(lock) {
        if (speciesId in collectedSet) collectedAtMsMap[speciesId] else null
    }

    private fun recordCollectedLocked(speciesId: String, nowMs: Long): Boolean {
        if (!collectedSet.add(speciesId)) return false
        // 对齐上游 marks.rs：仅新增或取消后重标时记录时间戳，对已标记条目重复标记不覆盖原时间
        collectedAtMsMap[speciesId] = nowMs
        markOrderById[speciesId] = ++nextMarkOrder
        return true
    }

    private fun removeCollectedLocked(speciesId: String): Boolean {
        if (!collectedSet.remove(speciesId)) return false
        collectedAtMsMap.remove(speciesId)
        markOrderById.remove(speciesId)
        return true
    }

    private fun isMarkedBeforeGuardLocked(
        speciesId: String,
        unmarkBeforeMs: Long?,
        scanMarkOrder: Long?,
    ): Boolean {
        if (unmarkBeforeMs != null && speciesId in collectedSet) {
            val markedAt = collectedAtMsMap[speciesId] ?: 0L
            if (markedAt >= unmarkBeforeMs) return false
        }
        if (scanMarkOrder != null && speciesId in collectedSet) {
            val order = markOrderById[speciesId] ?: 0L
            if (order > scanMarkOrder) return false
        }
        return true
    }

    /**
     * 切换单个物种的已收集状态，返回切换后的新状态。
     * 对齐上游 PR #1898：已标记焕彩的物种受保护，直接调用本方法不会静默取消收集，
     * 必须通过 [requestUncollect]（带 `releaseRadiant=true`）或先解除焕彩。
     */
    fun toggleCollected(speciesId: String): Boolean = synchronized(lock) {
        if (!catalog.byId.containsKey(speciesId)) return false
        val now = clock()
        val nowCollected = if (collectedSet.contains(speciesId)) {
            if (speciesId in radiantSet) {
                return true
            }
            removeCollectedLocked(speciesId)
            false
        } else {
            recordCollectedLocked(speciesId, now)
            true
        }
        updatedAtMs = now
        persistLocked()
        publishLocked()
        nowCollected
    }

    /**
     * 批量标记指定物种为已收集或未收集，返回实际变更条数。
     * 取消收集时自动跳过已焕彩物种以维持 `radiant ⊆ collected` 保护不变量；
     * 需强制解除焕彩保护时请使用 [requestUncollect]。
     */
    fun setCollectedBatch(speciesIds: Collection<String>, collected: Boolean): Int = synchronized(lock) {
        val now = clock()
        var changed = 0
        for (id in speciesIds) {
            if (!catalog.byId.containsKey(id)) continue
            if (!collected && id in radiantSet) continue
            val modified = if (collected) recordCollectedLocked(id, now) else removeCollectedLocked(id)
            if (modified) changed += 1
        }
        if (changed > 0) {
            updatedAtMs = now
            persistLocked()
            publishLocked()
        }
        changed
    }

    /** 按图鉴套一键全选或取消全选（取消时遵守已焕彩保护）。 */
    fun markSetCollected(setId: String, collected: Boolean): Int {
        val ids = catalog.species.filter { it.set == setId }.map { it.id }
        return setCollectedBatch(ids, collected)
    }

    /**
     * 设置单个生物的焕彩状态（按当前账号持久化，对齐上游 PR #1898）：
     * - 标为焕彩时同步标为已收集；
     * - 取消焕彩时保留已收集记录。
     */
    fun setRadiant(speciesId: String, radiant: Boolean): Boolean = synchronized(lock) {
        if (!catalog.byId.containsKey(speciesId)) return false
        val now = clock()
        val modified = if (radiant) {
            val radAdded = radiantSet.add(speciesId)
            val colAdded = recordCollectedLocked(speciesId, now)
            radAdded || colAdded
        } else {
            radiantSet.remove(speciesId)
        }
        if (modified) {
            updatedAtMs = now
            persistLocked()
            publishLocked()
        }
        speciesId in radiantSet
    }

    /** 切换单个生物的焕彩状态，返回切换后的焕彩状态。 */
    fun toggleRadiant(speciesId: String): Boolean = synchronized(lock) {
        if (!catalog.byId.containsKey(speciesId)) return false
        val target = speciesId !in radiantSet
        setRadiant(speciesId, target)
    }

    /** 开关生物焕彩流动光效（关闭后保留双星徽标与焕彩记录，对齐上游 PR #1898）。 */
    fun setRadiantGlowEnabled(enabled: Boolean) {
        synchronized(lock) {
            if (radiantGlowEnabled == enabled) return
            radiantGlowEnabled = enabled
            updatedAtMs = clock()
            persistLocked()
            publishLocked()
        }
    }

    /**
     * 带焕彩保护的取消收集（支持单项与批量，对齐上游 PR #1898 + #1917）：
     * - 若目标中存在已焕彩生物且 `releaseRadiant == false`，拒绝修改并返回 [AlbumUncollectGuardResult.BlockedByRadiant]；
     * - 当用户二次确认并传入 `releaseRadiant == true` 时，单次原子解除焕彩并取消收集。
     */
    fun requestUncollect(
        speciesIds: Collection<String>,
        releaseRadiant: Boolean = false,
    ): AlbumUncollectGuardResult = synchronized(lock) {
        val validIds = speciesIds.filter { catalog.byId.containsKey(it) }.distinct()
        if (validIds.isEmpty()) return AlbumUncollectGuardResult.Applied(0)

        val protectedIds = validIds.filterTo(LinkedHashSet()) { it in radiantSet }
        if (protectedIds.isNotEmpty() && !releaseRadiant) {
            return AlbumUncollectGuardResult.BlockedByRadiant(protectedIds)
        }
        var removed = 0
        for (id in validIds) {
            val radRemoved = radiantSet.remove(id)
            val colRemoved = removeCollectedLocked(id)
            if (radRemoved || colRemoved) {
                removed += 1
            }
        }
        if (removed > 0) {
            updatedAtMs = clock()
            persistLocked()
            publishLocked()
        }
        AlbumUncollectGuardResult.Applied(removed)
    }

    /** 按图鉴套执行带焕彩保护的取消全选。 */
    fun uncollectSetWithGuard(
        setId: String,
        releaseRadiant: Boolean = false,
    ): AlbumUncollectGuardResult {
        val ids = catalog.species.filter { it.set == setId }.map { it.id }
        return requestUncollect(ids, releaseRadiant = releaseRadiant)
    }

    /** 手动写入或预置一条历史 OCR 纠错映射（按当前账号持久化）。 */
    fun recordOcrCorrection(tab: String, rawText: String, speciesId: String): Boolean = synchronized(lock) {
        val key = correctionKey(tab, rawText)
        if (key.isEmpty() || AlbumCropValidator.containsPlainNineDigitUid(rawText)) return false
        if (!catalog.byId.containsKey(speciesId)) return false
        if (ocrCorrectionsMap[key] == speciesId) return true
        ocrCorrectionsMap[key] = speciesId
        updatedAtMs = clock()
        persistLocked()
        publishLocked()
        true
    }

    /**
     * 对照单格原图提交名称更正（对齐上游 PR #1917）：
     * - 清空输入视作跳过该单格，不污染收集与焕彩记录；
     * - 仅允许精确命中图鉴目录（如「草渔」不存在时返回 [AlbumCropCorrectionResult.NotFound] 并暂停提交）；
     * - 同一批核对若出现重复物种，返回 [AlbumCropCorrectionResult.DuplicateInBatch]；
     * - 若单格检测到金字 MAX 且尚未显式复核确认（`confirmRadiant == false`），返回
     *   [AlbumCropCorrectionResult.RequiresMaxReviewConfirmation]，绝不自动补记焕彩。
     */
    fun applyCropCorrection(
        cropId: String,
        inputName: String,
        confirmRadiant: Boolean = false,
        usedInBatchIds: Set<String> = emptySet(),
    ): AlbumCropCorrectionResult = synchronized(lock) {
        val idx = recentReviewCropsList.indexOfFirst { it.id == cropId }
        if (idx < 0) return AlbumCropCorrectionResult.CropNotFound
        val crop = recentReviewCropsList[idx]

        val trimmed = inputName.trim()
        if (trimmed.isEmpty()) {
            recentReviewCropsList.removeAt(idx)
            refreshLastSyncPendingCountsLocked()
            updatedAtMs = clock()
            persistLocked()
            publishLocked()
            return AlbumCropCorrectionResult.Skipped
        }

        val species = catalog.findByNameOrAlias(trimmed)
            ?: return AlbumCropCorrectionResult.NotFound(trimmed)
        if (species.id in usedInBatchIds) {
            return AlbumCropCorrectionResult.DuplicateInBatch(species.id, species.name)
        }
        if (crop.hasMaxBadge && !confirmRadiant) {
            return AlbumCropCorrectionResult.RequiresMaxReviewConfirmation(
                cropId = crop.id,
                prefilledName = species.name,
                speciesId = species.id,
            )
        }

        val now = clock()
        val addedCollected = recordCollectedLocked(species.id, now)
        val addedRadiant = if (crop.hasMaxBadge && confirmRadiant) {
            radiantSet.add(species.id)
        } else {
            false
        }
        val key = correctionKey(crop.tab, crop.rawText)
        val historySaved = if (key.isNotEmpty() && !AlbumCropValidator.containsPlainNineDigitUid(crop.rawText)) {
            ocrCorrectionsMap[key] = species.id
            true
        } else {
            false
        }
        recentReviewCropsList.removeAt(idx)
        refreshLastSyncPendingCountsLocked(
            deltaAddedCollected = if (addedCollected) 1 else 0,
            deltaAddedRadiant = if (addedRadiant) 1 else 0,
        )
        updatedAtMs = now
        persistLocked()
        publishLocked()
        AlbumCropCorrectionResult.Applied(
            speciesId = species.id,
            speciesName = species.name,
            addedCollected = addedCollected,
            addedRadiant = addedRadiant,
            historySaved = historySaved,
        )
    }

    /** 跳过单张待核对原图裁剪项。 */
    fun skipReviewCrop(cropId: String): Boolean = synchronized(lock) {
        val removed = recentReviewCropsList.removeAll { it.id == cropId }
        if (removed) {
            refreshLastSyncPendingCountsLocked()
            updatedAtMs = clock()
            persistLocked()
            publishLocked()
        }
        removed
    }

    /** 清空最近一次同步遗留的待核对原图裁剪列表。 */
    fun clearRecentReviewCrops() {
        synchronized(lock) {
            if (recentReviewCropsList.isEmpty()) return
            recentReviewCropsList.clear()
            refreshLastSyncPendingCountsLocked()
            updatedAtMs = clock()
            persistLocked()
            publishLocked()
        }
    }

    /** 为误读 OCR 文本（如「2草鱼」）生成候选图鉴物种，供原图纠错弹窗一键填入。 */
    fun suggestSpeciesCandidates(
        rawText: String,
        tab: String? = null,
        limit: Int = 5,
    ): List<HarvestSpeciesSpec> = suggestSpeciesCandidates(catalog, rawText, tab, limit)

    /**
     * 将图鉴同步 OCR 产出的生物名称列表匹配到 317 目录并合入进度。
     *
     * 对齐上游 PR #1683：保留旧签名以保证外部调用方源码/二进制兼容，但移除盲目覆写行为——
     * 即使传入 `overwrite=true` 也仅增量合并新匹配条目（`removedCount = 0`），
     * 所有过期标记清理必须经过 [evaluateSafeSync] / [applySafeSync] 的 5 道门禁并由 [confirmStaleCleanup] 确认。
     */
    fun applySyncNames(
        rawNames: Collection<String>,
        @Suppress("UNUSED_PARAMETER") overwrite: Boolean = false,
        source: String = "album_sync",
        categories: Set<HarvestKind>? = null,
    ): AlbumSyncApplyResult = synchronized(lock) {
        val matchedIds = LinkedHashSet<String>()
        val unmatched = mutableListOf<String>()
        for (raw in rawNames) {
            val trimmed = raw.trim()
            if (trimmed.isEmpty()) continue
            val resolved = resolveSpeciesWithGuess(trimmed, kindHint = null)?.species
            if (resolved != null) {
                if (categories == null || resolved.harvestKind in categories) {
                    matchedIds.add(resolved.id)
                }
            } else {
                unmatched.add(trimmed)
            }
        }
        val now = clock()
        var added = 0
        for (id in matchedIds) {
            if (recordCollectedLocked(id, now)) added += 1
        }
        lastSyncAtMs = now
        lastSyncSource = source
        updatedAtMs = now
        persistLocked()
        publishLocked()
        AlbumSyncApplyResult(
            matchedCount = matchedIds.size,
            addedCount = added,
            removedCount = 0,
            unmatchedNames = unmatched,
        )
    }

    /**
     * 纯评估一次图鉴同步报告（不落盘、不修改当前进度），严格执行上游 PR #1683 的 5 道过期清理门禁：
     * 1. 仅检视扫描前快照 [preScanMarkedIds] 中已存在的标记（扫描中途/之后新勾选项永不列入过期），并排除 [keptMarks]；
     * 2. 必须满足 [accountCertain] == true（账号未确权时仅增补，`stale` 为空）；
     * 3. 每页必须满足 `whole == true`：`!picked && !guessed && matchedIds.size == reportedCount && matchedNames.size == reportedCount`；
     * 4. 覆盖率：`covered == (reportedTotal != null && reportedTotal >= knownIds.size)`；
     *    若 `reportedTotal < knownIds.size`，记入 `uncovered` 并禁止该范围提出 `stale`；
     * 5. 多页签大类（`furniture` / `clothing`）须全部页签均出席且为 `whole` 并合计 `covered` 后才进入 `settled` / `stale`；
     *    始终排除无独立图鉴页签的 `skin-tone` 条目。
     */
    fun evaluateSafeSync(
        reports: List<AlbumTabSyncReport>,
        accountCertain: Boolean,
        preScanMarkedIds: Set<String>? = null,
        currentMarkedIds: Set<String>? = null,
        keptMarksOverride: Set<String>? = null,
        requiredTabsByCategory: Map<String, List<String>> = DEFAULT_MULTI_TAB_SCOPES,
        unmarkBeforeMs: Long? = null,
    ): AlbumSyncProposal = synchronized(lock) {
        evaluateSafeSyncLocked(
            reports = reports,
            accountCertain = accountCertain,
            preScanMarkedIds = preScanMarkedIds,
            currentMarkedIds = currentMarkedIds,
            keptMarksOverride = keptMarksOverride,
            requiredTabsByCategory = requiredTabsByCategory,
            unmarkBeforeMs = unmarkBeforeMs,
        )
    }

    /**
     * 执行安全同步：无条件增量合入 [AlbumSyncProposal.added]，并将需用户介入的过期清理或未覆盖告警
     * 发布至 [pendingProposal]；绝不静默删除任何已有标记。
     */
    fun applySafeSync(
        reports: List<AlbumTabSyncReport>,
        accountCertain: Boolean,
        preScanMarkedIds: Set<String>? = null,
        source: String = "album_sync",
        requiredTabsByCategory: Map<String, List<String>> = DEFAULT_MULTI_TAB_SCOPES,
        skippedTabs: List<String> = emptyList(),
        extraRadiantNames: Collection<String> = emptyList(),
        extraReviewCrops: List<AlbumReviewCropRecord> = emptyList(),
        unmarkBeforeMs: Long? = null,
    ): AlbumSyncProposal = synchronized(lock) {
        val allIncomingCrops = sanitizeReviewCrops(
            reports.flatMap { it.reviewCrops } + extraReviewCrops,
            enforcePerTabCap = false,
        )
        val autoAppliedHistoryIds = LinkedHashSet<String>()
        val autoAppliedTabs = LinkedHashSet<String>()
        val resolvedReviewCrops = ArrayList<AlbumReviewCropRecord>()

        // 对齐上游 PR #1917：
        // - 历史更正无 MAX 时仅自动补记收集，并把对应页签标为 guessed=true，绝不据此判定其他条目未收集；
        // - 历史更正遇到 MAX 时不自动补记焕彩，而是预填名称并置 requiresMaxReview=true 等待人工复核。
        for (crop in allIncomingCrops) {
            val historyId = ocrCorrectionsMap[correctionKey(crop.tab, crop.rawText)]
            val historySpecies = historyId?.let { catalog.byId[it] }
            if (historySpecies != null) {
                if (crop.hasMaxBadge) {
                    resolvedReviewCrops.add(
                        crop.copy(
                            prefilledHistoryName = historySpecies.name,
                            requiresMaxReview = true,
                        ),
                    )
                } else {
                    autoAppliedHistoryIds.add(historySpecies.id)
                    autoAppliedTabs.add(canonicalTabKey(crop.tab))
                }
            } else {
                resolvedReviewCrops.add(crop)
            }
        }

        val adjustedReports = if (autoAppliedTabs.isEmpty()) {
            reports
        } else {
            reports.map { report ->
                if (canonicalTabKey(report.tabKey) in autoAppliedTabs) {
                    report.copy(guessed = true)
                } else {
                    report
                }
            }
        }

        val proposalScanMarkOrder = if (unmarkBeforeMs != null) null else activeScanMarkOrder
        val rawProposal = evaluateSafeSyncLocked(
            reports = adjustedReports,
            accountCertain = accountCertain,
            preScanMarkedIds = preScanMarkedIds,
            currentMarkedIds = null,
            keptMarksOverride = null,
            requiredTabsByCategory = requiredTabsByCategory,
            unmarkBeforeMs = unmarkBeforeMs,
        )

        val resolvedRadiantIds = LinkedHashSet<String>()
        for (report in adjustedReports) {
            val kindHint = HarvestKind.fromWire(canonicalTabKey(report.tabKey))
            if (report.radiantIds != null) {
                for (id in report.radiantIds) {
                    if (catalog.byId.containsKey(id)) resolvedRadiantIds.add(id)
                }
            } else {
                for (raw in report.radiantNames) {
                    val exact = catalog.findByNameOrAlias(raw.trim())
                    if (exact != null && (kindHint == null || exact.harvestKind == kindHint)) {
                        resolvedRadiantIds.add(exact.id)
                    }
                }
            }
        }
        for (raw in extraRadiantNames) {
            catalog.findByNameOrAlias(raw.trim())?.let { resolvedRadiantIds.add(it.id) }
        }

        val now = clock()
        var addedToStore = 0
        for (id in rawProposal.added) {
            if (catalog.byId.containsKey(id) && recordCollectedLocked(id, now)) {
                addedToStore += 1
            }
        }
        for (id in autoAppliedHistoryIds) {
            if (catalog.byId.containsKey(id) && recordCollectedLocked(id, now)) {
                addedToStore += 1
            }
        }
        // 同步补记焕彩仅增补不清除（普通星级或模糊图绝不移除既有焕彩标记），且同步保证已收集
        val newlyAddedRadiant = LinkedHashSet<String>()
        for (id in resolvedRadiantIds) {
            if (!catalog.byId.containsKey(id)) continue
            if (recordCollectedLocked(id, now)) {
                addedToStore += 1
            }
            if (radiantSet.add(id)) {
                newlyAddedRadiant.add(id)
            }
        }

        val cappedCrops = sanitizeReviewCrops(resolvedReviewCrops)
        recentReviewCropsList.clear()
        recentReviewCropsList.addAll(cappedCrops)

        val proposal = rawProposal.copy(
            added = rawProposal.added + autoAppliedHistoryIds + newlyAddedRadiant,
            addedRadiant = newlyAddedRadiant,
            pendingReviewCrops = cappedCrops,
        )

        activeScanPreMarks = null
        activeScanStartedAtMs = null
        activeScanMarkOrder = null
        val cleanSkipped = skippedTabs.map { canonicalTabKey(it) }.filter { it.isNotEmpty() }.distinct()
        if (addedToStore > 0 || newlyAddedRadiant.isNotEmpty() || reports.isNotEmpty() ||
            cappedCrops.isNotEmpty() || cleanSkipped.isNotEmpty()
        ) {
            lastSyncAtMs = now
            lastSyncSource = source
            updatedAtMs = now
            lastSyncSummary = AlbumLastSyncSummary(
                syncedAtMs = now,
                addedCollectedCount = addedToStore,
                addedRadiantCount = newlyAddedRadiant.size,
                skippedTabs = cleanSkipped,
                pendingReviewCropCount = cappedCrops.size,
                pendingMaxReviewCount = cappedCrops.count { it.requiresMaxReview },
            )
            persistLocked()
        }
        val activePending = proposal.takeIf { it.requiresUserAttention }
        _pendingProposal.value = activePending
        pendingProposalScanMarkOrder = if (activePending != null) proposalScanMarkOrder else null
        publishLocked()
        proposal
    }

    /**
     * 原子执行用户在过期清理弹窗中的选择：
     * - 从已收集集合移除 [toRemove]（若同时在 [toKeep] 中，以保守原则优先保留）；
     * - 写锁内二次复核焕彩保护与 [unmarkBeforeMs] 扫描起点时间戳护栏（PR #1917），
     *   扫描启动后手动新标记或重新标记的条目绝不被迟到的确认弹窗误撤；
     * - 将 [toKeep] 写入持久化 [keptMarks]，后续同步不再反复询问；
     * - 单次原子写盘；若写盘失败则完整回滚内存态并保留待确认提案。
     */
    fun confirmStaleCleanup(
        toRemove: Set<String>,
        toKeep: Set<String>,
        unmarkBeforeMs: Long? = null,
    ): AlbumStaleCleanupResult = synchronized(lock) {
        val effectiveUnmarkBefore = unmarkBeforeMs?.takeIf { it > 0L } ?: _pendingProposal.value?.unmarkBeforeMs
        val effectiveScanMarkOrder = if (unmarkBeforeMs != null) null else pendingProposalScanMarkOrder
        val sanitizedKeep = toKeep.map { it.trim() }.filter { it.isNotEmpty() }.toSet()
        val requestedRemove = toRemove.map { it.trim() }.filter { it.isNotEmpty() }.toSet()
        // 写入时再次复查焕彩保护与 unmarkBefore 护栏（对齐上游 PR #1917 marks.rs）
        val sanitizedRemove = requestedRemove
            .filter { id ->
                id !in sanitizedKeep &&
                    id !in radiantSet &&
                    isMarkedBeforeGuardLocked(id, effectiveUnmarkBefore, effectiveScanMarkOrder)
            }
            .toSet()

        val prevCollected = LinkedHashSet(collectedSet)
        val prevCollectedAtMs = LinkedHashMap(collectedAtMsMap)
        val prevMarkOrder = LinkedHashMap(markOrderById)
        val prevKept = LinkedHashSet(keptMarksSet)
        val prevUpdatedAt = updatedAtMs

        var removedCount = 0
        for (id in sanitizedRemove) {
            if (removeCollectedLocked(id)) {
                removedCount += 1
            }
        }
        var keptAddedCount = 0
        for (id in sanitizedKeep) {
            if (keptMarksSet.add(id)) {
                keptAddedCount += 1
            }
        }

        val changed = removedCount > 0 || keptAddedCount > 0
        var persisted = true
        if (changed) {
            updatedAtMs = clock()
            persisted = persistLocked()
            if (!persisted) {
                collectedSet.clear()
                collectedSet.addAll(prevCollected)
                collectedAtMsMap.clear()
                collectedAtMsMap.putAll(prevCollectedAtMs)
                markOrderById.clear()
                markOrderById.putAll(prevMarkOrder)
                keptMarksSet.clear()
                keptMarksSet.addAll(prevKept)
                updatedAtMs = prevUpdatedAt
            }
        }
        if (persisted) {
            val current = _pendingProposal.value
            if (current != null) {
                val handled = requestedRemove + sanitizedKeep
                val remainingStale = current.stale - handled
                val remainingItems = current.staleItems.filterNot { it.id in handled }
                val updated = current.copy(stale = remainingStale, staleItems = remainingItems)
                val nextPending = updated.takeIf { it.requiresUserAttention }
                _pendingProposal.value = nextPending
                if (nextPending == null) {
                    pendingProposalScanMarkOrder = null
                }
            }
        }
        publishLocked()
        AlbumStaleCleanupResult(
            removedCount = if (persisted) removedCount else 0,
            keptAddedCount = if (persisted) keptAddedCount else 0,
            persisted = persisted,
        )
    }

    /** 关闭未覆盖总数告警横幅（不影响尚未处理的过期标记列表）。 */
    fun dismissUncoveredWarning() {
        synchronized(lock) {
            val current = _pendingProposal.value ?: return
            val updated = current.copy(uncovered = emptyList())
            _pendingProposal.value = updated.takeIf { it.requiresUserAttention }
        }
    }

    /** 清空当前待处理提案状态（不修改已收集集合与 `keptMarks`）。 */
    fun dismissPendingProposal() {
        synchronized(lock) {
            _pendingProposal.value = null
            pendingProposalScanMarkOrder = null
        }
    }

    fun updateCheckpoint(category: String, pageIndex: Int, newlyCollectedIds: Collection<String> = emptyList()) {
        synchronized(lock) {
            val now = clock()
            val merged = LinkedHashSet<String>(checkpoint?.collectedInRun.orEmpty())
            for (id in newlyCollectedIds) {
                if (catalog.byId.containsKey(id)) {
                    merged.add(id)
                    recordCollectedLocked(id, now)
                }
            }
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
        val prevCollected = LinkedHashSet(collectedSet)
        val prevCollectedAtMs = LinkedHashMap(collectedAtMsMap)
        val prevMarkOrder = LinkedHashMap(markOrderById)
        val prevRadiant = LinkedHashSet(radiantSet)
        val prevGlow = radiantGlowEnabled
        val prevKept = LinkedHashSet(keptMarksSet)
        val prevExtended = LinkedHashMap(extendedCategoriesMap)
        val prevCorrections = LinkedHashMap(ocrCorrectionsMap)
        val prevCrops = ArrayList(recentReviewCropsList)
        val prevSummary = lastSyncSummary
        val prevCheckpoint = checkpoint
        val prevPreMarks = activeScanPreMarks
        val prevScanStartedAtMs = activeScanStartedAtMs
        val prevScanMarkOrder = activeScanMarkOrder
        val prevProposalMarkOrder = pendingProposalScanMarkOrder
        val prevProposal = _pendingProposal.value
        val prevLastSyncAtMs = lastSyncAtMs
        val prevLastSyncSource = lastSyncSource
        val prevUpdatedAtMs = updatedAtMs
        collectedSet.clear()
        collectedAtMsMap.clear()
        markOrderById.clear()
        radiantSet.clear()
        radiantGlowEnabled = true
        keptMarksSet.clear()
        extendedCategoriesMap.clear()
        ocrCorrectionsMap.clear()
        recentReviewCropsList.clear()
        lastSyncSummary = null
        checkpoint = null
        activeScanPreMarks = null
        activeScanStartedAtMs = null
        activeScanMarkOrder = null
        pendingProposalScanMarkOrder = null
        _pendingProposal.value = null
        lastSyncAtMs = 0L
        lastSyncSource = "manual"
        updatedAtMs = clock()
        val ok = guard.clearAndUnblock(buildPayloadLocked(), nowMs = updatedAtMs)
        if (!ok) {
            collectedSet.addAll(prevCollected)
            collectedAtMsMap.putAll(prevCollectedAtMs)
            markOrderById.putAll(prevMarkOrder)
            radiantSet.addAll(prevRadiant)
            radiantGlowEnabled = prevGlow
            keptMarksSet.addAll(prevKept)
            extendedCategoriesMap.putAll(prevExtended)
            ocrCorrectionsMap.putAll(prevCorrections)
            recentReviewCropsList.addAll(prevCrops)
            lastSyncSummary = prevSummary
            checkpoint = prevCheckpoint
            activeScanPreMarks = prevPreMarks
            activeScanStartedAtMs = prevScanStartedAtMs
            activeScanMarkOrder = prevScanMarkOrder
            pendingProposalScanMarkOrder = prevProposalMarkOrder
            _pendingProposal.value = prevProposal
            lastSyncAtMs = prevLastSyncAtMs
            lastSyncSource = prevLastSyncSource
            updatedAtMs = prevUpdatedAtMs
        }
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
        val phase = payload.phase
        if (phase != PHASE_ALBUM_SYNC_PROGRESS &&
            phase != PHASE_ALBUM_SYNC_CATEGORY_DONE &&
            phase != PHASE_ALBUM_SYNC_DONE
        ) {
            return
        }
        val rawObj = payload.rawJson
            ?.let { runCatching { json.parseToJsonElement(it) as? JsonObject }.getOrNull() }
        val payloadAccountHash = extractPayloadAccountHash(payload, rawObj)
        val activeAccountKey = currentActiveAccountKey()
        // 账号身份不匹配时立即拒收，防止切号竞态造成跨账号标记污染或误提过期清理
        if (payloadAccountHash != null &&
            activeAccountKey != null &&
            activeAccountKey != DEFAULT_ACCOUNT_KEY &&
            payloadAccountHash != activeAccountKey
        ) {
            Timber.w(
                "AlbumProgressStore: rejected phase=%s due to account mismatch (payload=%s, active=%s)",
                phase,
                payloadAccountHash,
                activeAccountKey,
            )
            return
        }

        when (phase) {
            PHASE_ALBUM_SYNC_PROGRESS -> {
                synchronized(lock) {
                    if (activeScanPreMarks == null) {
                        activeScanPreMarks = collectedSet.toSet()
                        activeScanMarkOrder = nextMarkOrder
                    }
                    if (activeScanStartedAtMs == null) {
                        activeScanStartedAtMs = extractUnmarkBeforeMs(payload, rawObj)
                    }
                }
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
                    // 进度事件可能携带跨大类增量名称，沿用全目录匹配以兼容历史事件流
                    resolveSpeciesWithGuess(name, kindHint = null)?.let {
                        matchedIds.add(it.species.id)
                    }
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
                handleAlbumSyncDoneMetric(
                    payload = payload,
                    rawObj = rawObj,
                    payloadAccountHash = payloadAccountHash,
                    activeAccountKey = activeAccountKey,
                )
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
        radiantFilter: AlbumRadiantFilter = AlbumRadiantFilter.ALL,
    ): List<AlbumHandbookGroup> {
        val snap = _state.value
        return buildHandbookGroups(
            catalog = catalog,
            collectedIds = snap.collectedIds,
            kindFilter = kindFilter,
            collectionFilter = collectionFilter,
            query = query,
            radiantIds = snap.radiantSpeciesIds,
            radiantFilter = radiantFilter,
        )
    }

    private data class SpeciesResolveOutcome(
        val species: HarvestSpeciesSpec,
        val guessed: Boolean,
    )

    private data class ResolvedTabEvaluation(
        val report: AlbumTabSyncReport,
        val tabKey: String,
        val categoryKey: String,
        val matchedIds: Set<String>,
        val whole: Boolean,
        val knownIds: Set<String>,
        val excludedIds: Set<String>,
        val displayNamesById: Map<String, String>,
    )

    private fun evaluateSafeSyncLocked(
        reports: List<AlbumTabSyncReport>,
        accountCertain: Boolean,
        preScanMarkedIds: Set<String>?,
        currentMarkedIds: Set<String>?,
        keptMarksOverride: Set<String>?,
        requiredTabsByCategory: Map<String, List<String>>,
        unmarkBeforeMs: Long? = null,
    ): AlbumSyncProposal {
        val effectiveUnmarkBefore = unmarkBeforeMs?.takeIf { it > 0L } ?: activeScanStartedAtMs
        val effectiveScanMarkOrder = if (unmarkBeforeMs != null) null else activeScanMarkOrder
        if (reports.isEmpty()) {
            return AlbumSyncProposal(
                accountCertain = accountCertain,
                unmarkBeforeMs = effectiveUnmarkBefore,
            )
        }
        val effectivePreScan = preScanMarkedIds ?: activeScanPreMarks ?: collectedSet.toSet()
        val effectiveKept = keptMarksOverride ?: keptMarksSet.toSet()
        val storeCurrent = collectedSet.toSet()

        fun isCurrentlyMarked(id: String): Boolean {
            if (currentMarkedIds != null) return id in currentMarkedIds
            // 对 317 生物目录内的条目，以 store 实时 collectedSet 为准（若扫描中途用户手动取消勾选，则不再重复询问）；
            // 对非生物（家具/服饰等）条目，若未传入 currentMarkedIds，则按扫描前快照判定仍处于标记态。
            return if (catalog.byId.containsKey(id)) id in storeCurrent else id in effectivePreScan
        }

        val resolvedTabs = reports.map { resolveTabReportLocked(it) }
        val addedIds = LinkedHashSet<String>()
        for (tab in resolvedTabs) {
            for (id in tab.matchedIds) {
                if (!isCurrentlyMarked(id)) {
                    addedIds.add(id)
                }
            }
        }

        val staleIds = LinkedHashSet<String>()
        val staleItems = mutableListOf<AlbumStaleItem>()
        val uncoveredScopes = mutableListOf<AlbumUncoveredScope>()
        val settledCategories = LinkedHashSet<String>()

        val byCategory = resolvedTabs.groupBy { it.categoryKey }
        for ((categoryKey, categoryTabs) in byCategory) {
            val requiredTabs = requiredTabsByCategory[categoryKey]
            if (requiredTabs != null && requiredTabs.isNotEmpty()) {
                // 门禁 5：多页签大类（家具/服饰）必须全部页签都出席且各自满足 whole
                val tabByKey = categoryTabs.associateBy { it.tabKey }
                val allPresentAndWhole = requiredTabs.all { reqKey ->
                    tabByKey[canonicalTabKey(reqKey)]?.whole == true
                }
                if (!allPresentAndWhole) continue

                val orderedTabs = requiredTabs.map { tabByKey.getValue(canonicalTabKey(it)) }
                val combinedTotal = if (orderedTabs.any { it.report.reportedTotal == null }) {
                    null
                } else {
                    orderedTabs.sumOf { it.report.reportedTotal!! }
                }
                val excluded = LinkedHashSet<String>()
                val rawKnown = LinkedHashSet<String>()
                val readIds = LinkedHashSet<String>()
                val displayMap = LinkedHashMap<String, String>()
                for (t in orderedTabs) {
                    excluded.addAll(t.excludedIds)
                    rawKnown.addAll(t.knownIds)
                    readIds.addAll(t.matchedIds)
                    displayMap.putAll(t.displayNamesById)
                }
                val effectiveKnown = rawKnown.filterNotTo(LinkedHashSet()) { id ->
                    id in excluded || isTablessSkinToneId(id, null)
                }

                // 门禁 4：覆盖率校验
                val covered = combinedTotal != null && combinedTotal >= effectiveKnown.size
                if (!covered) {
                    if (combinedTotal != null && combinedTotal < effectiveKnown.size) {
                        uncoveredScopes.add(
                            AlbumUncoveredScope(
                                categoryKey = categoryKey,
                                tabs = requiredTabs,
                                reportedTotal = combinedTotal,
                                knownCount = effectiveKnown.size,
                            ),
                        )
                    }
                    continue
                }

                settledCategories.add(categoryKey)
                // 门禁 2：仅在账号 UID 确权时才提出过期清理
                if (!accountCertain) continue

                // 门禁 1 + 门禁 5（排除 skin-tone、keptMarks、已焕彩物种与扫描起点之后新标记/重标条目）
                for (id in effectiveKnown) {
                    if (id in effectivePreScan &&
                        isCurrentlyMarked(id) &&
                        id !in effectiveKept &&
                        id !in radiantSet &&
                        id !in readIds &&
                        isMarkedBeforeGuardLocked(id, effectiveUnmarkBefore, effectiveScanMarkOrder)
                    ) {
                        if (staleIds.add(id)) {
                            staleItems.add(
                                AlbumStaleItem(
                                    id = id,
                                    displayName = resolveDisplayName(id, displayMap),
                                    categoryKey = categoryKey,
                                ),
                            )
                        }
                    }
                }
            } else {
                // 单页签分类（水生/陆地/海岸/作物/花卉/菜肴等）
                for (tab in categoryTabs) {
                    if (!tab.whole) continue
                    val effectiveKnown = tab.knownIds.filterNotTo(LinkedHashSet()) { id ->
                        id in tab.excludedIds || isTablessSkinToneId(id, null)
                    }
                    val reportedTotal = tab.report.reportedTotal
                    val covered = reportedTotal != null && reportedTotal >= effectiveKnown.size
                    if (!covered) {
                        if (reportedTotal != null && reportedTotal < effectiveKnown.size) {
                            uncoveredScopes.add(
                                AlbumUncoveredScope(
                                    categoryKey = tab.categoryKey,
                                    tabs = listOf(tab.tabKey),
                                    reportedTotal = reportedTotal,
                                    knownCount = effectiveKnown.size,
                                ),
                            )
                        }
                        continue
                    }

                    settledCategories.add(tab.categoryKey)
                    if (!accountCertain) continue

                    for (id in effectiveKnown) {
                        // 对齐上游 PR #1917：已焕彩生物与扫描起点之后标记/重标的条目均受保护，不列入过期清单
                        if (id in effectivePreScan &&
                            isCurrentlyMarked(id) &&
                            id !in effectiveKept &&
                            id !in radiantSet &&
                            id !in tab.matchedIds &&
                            isMarkedBeforeGuardLocked(id, effectiveUnmarkBefore, effectiveScanMarkOrder)
                        ) {
                            if (staleIds.add(id)) {
                                staleItems.add(
                                    AlbumStaleItem(
                                        id = id,
                                        displayName = resolveDisplayName(id, tab.displayNamesById),
                                        categoryKey = tab.categoryKey,
                                    ),
                                )
                            }
                        }
                    }
                }
            }
        }

        return AlbumSyncProposal(
            added = addedIds,
            stale = staleIds,
            staleItems = staleItems,
            uncovered = uncoveredScopes,
            settled = settledCategories,
            accountCertain = accountCertain,
            unmarkBeforeMs = effectiveUnmarkBefore,
        )
    }

    private fun resolveTabReportLocked(report: AlbumTabSyncReport): ResolvedTabEvaluation {
        val normTab = canonicalTabKey(report.tabKey)
        val normCategory = canonicalCategoryKey(report.categoryKey, normTab)
        val creatureKind = HarvestKind.fromWire(normTab) ?: HarvestKind.fromWire(normCategory)

        val matchedIds = LinkedHashSet<String>()
        var localGuessed = false
        val displayMap = LinkedHashMap<String, String>()

        if (report.matchedIds != null) {
            for (rawId in report.matchedIds) {
                val trimmed = rawId.trim()
                if (trimmed.isNotEmpty()) {
                    matchedIds.add(trimmed)
                }
            }
            if (report.matchedNames.size == report.matchedIds.size) {
                report.matchedIds.zip(report.matchedNames).forEach { (id, name) ->
                    val tid = id.trim()
                    val tname = name.trim()
                    if (tid.isNotEmpty() && tname.isNotEmpty()) {
                        displayMap[tid] = tname
                    }
                }
            }
        } else if (creatureKind != null) {
            for (raw in report.matchedNames) {
                val trimmed = raw.trim()
                if (trimmed.isEmpty()) continue
                val resolved = resolveSpeciesWithGuess(trimmed, kindHint = creatureKind)
                if (resolved != null) {
                    matchedIds.add(resolved.species.id)
                    if (resolved.guessed) localGuessed = true
                    displayMap[resolved.species.id] = resolved.species.name
                }
            }
        } else {
            for (raw in report.matchedNames) {
                val trimmed = raw.trim()
                if (trimmed.isNotEmpty()) {
                    matchedIds.add(trimmed)
                    displayMap[trimmed] = trimmed
                }
            }
        }

        val effectiveGuessed = report.guessed || localGuessed
        // 门禁 3：未挑拣、无猜测，且去重命中数与原始 OCR 名数均严格等于游戏标题计数
        val whole = !report.picked &&
            !effectiveGuessed &&
            report.reportedCount >= 0 &&
            matchedIds.size == report.reportedCount &&
            report.matchedNames.size == report.reportedCount

        val excluded = LinkedHashSet<String>()
        for (id in report.excludedFromStaleIds) {
            val trimmed = id.trim()
            if (trimmed.isNotEmpty()) excluded.add(trimmed)
        }
        for ((id, kind) in report.itemKindsById) {
            if (isTablessSkinToneId(id, kind)) {
                excluded.add(id.trim())
            }
        }

        val knownIds = LinkedHashSet<String>()
        val sourceKnown = report.categoryKnownIds
            ?: creatureKind?.let { kind -> catalog.speciesByKind(kind).map { it.id }.toSet() }
            ?: emptySet()
        for (id in sourceKnown) {
            val trimmed = id.trim()
            if (trimmed.isNotEmpty() && !isTablessSkinToneId(trimmed, report.itemKindsById[trimmed])) {
                knownIds.add(trimmed)
            }
        }

        return ResolvedTabEvaluation(
            report = report,
            tabKey = normTab,
            categoryKey = normCategory,
            matchedIds = matchedIds,
            whole = whole,
            knownIds = knownIds,
            excludedIds = excluded,
            displayNamesById = displayMap,
        )
    }

    private fun currentActiveAccountKey(): String? =
        runCatching { activeAccountKeyProvider() }.getOrNull()?.trim()?.takeIf(String::isNotBlank)

    private fun handleAlbumSyncDoneMetric(
        payload: ParsedMetricPayload,
        rawObj: JsonObject?,
        payloadAccountHash: String?,
        activeAccountKey: String?,
    ) {
        val rawAccountCertain = parseBooleanFlag(
            rawObj?.get("account_certain") as? JsonPrimitive,
            payload.extras["account_certain"],
        ) ?: false
        // 当前活跃账号为真实加盐账号（acct_*）但载荷缺失 account_hash 时，强制降级 accountCertain=false 以阻断门禁 2 清理
        val accountCertain = if (
            activeAccountKey != null &&
            activeAccountKey.startsWith(REAL_ACCOUNT_KEY_PREFIX) &&
            payloadAccountHash == null
        ) {
            Timber.w(
                "AlbumProgressStore: album_sync_done missing account_hash for active account=%s; forcing accountCertain=false",
                activeAccountKey,
            )
            false
        } else {
            rawAccountCertain
        }
        val topGuessed = parseBooleanFlag(
            rawObj?.get("guessed") as? JsonPrimitive,
            payload.extras["guessed"],
        ) ?: false
        val topPicked = parseBooleanFlag(
            rawObj?.get("picked") as? JsonPrimitive,
            payload.extras["picked"],
        ) ?: false
        val topTotal = (rawObj?.get("total") as? JsonPrimitive)?.intOrNull
            ?: payload.counters["total"]?.toInt()
            ?: payload.extras["total"]?.toIntOrNull()
        val topRadiantNames = (rawObj?.get("radiant_species") as? JsonArray)
            ?.mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty) }
            .orEmpty()
        val topReviewCrops = parseReviewCropsJson(rawObj?.get("unmatched_crops") as? JsonArray, fallbackTab = null)
        val metricUnmarkBeforeMs = extractUnmarkBeforeMs(payload, rawObj)
        val skippedTabs = payload.extras["skipped"]
            ?.split(',', '|')
            ?.map { it.trim() }
            ?.filter { it.isNotEmpty() }
            .orEmpty()

        val reports = mutableListOf<AlbumTabSyncReport>()
        val tabsObj = rawObj?.get("tabs") as? JsonObject
        if (tabsObj != null && tabsObj.isNotEmpty()) {
            for ((rawTabKey, tabElem) in tabsObj) {
                val tabObj = tabElem as? JsonObject ?: continue
                val tabCount = (tabObj["count"] as? JsonPrimitive)?.intOrNull ?: -1
                val tabTotal = (tabObj["total"] as? JsonPrimitive)?.intOrNull
                val tabGuessed = parseBooleanFlag(tabObj["guessed"] as? JsonPrimitive, null) ?: topGuessed
                val tabPicked = parseBooleanFlag(tabObj["picked"] as? JsonPrimitive, null) ?: topPicked
                val tabNames = (tabObj["names"] as? JsonArray)
                    ?.mapNotNull { (it as? JsonPrimitive)?.contentOrNull }
                    ?: emptyList()
                val tabRadiant = (tabObj["radiant_species"] as? JsonArray)
                    ?.mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty) }
                    ?: emptyList()
                val tabCrops = parseReviewCropsJson(
                    tabObj["unmatched_crops"] as? JsonArray,
                    fallbackTab = rawTabKey,
                )
                reports.add(
                    AlbumTabSyncReport(
                        tabKey = rawTabKey,
                        reportedCount = tabCount,
                        reportedTotal = tabTotal,
                        matchedNames = tabNames,
                        guessed = tabGuessed,
                        picked = tabPicked,
                        radiantNames = tabRadiant,
                        reviewCrops = tabCrops,
                    ),
                )
            }
        } else {
            val rawNames = payload.extras["names"]
                ?.split('|')
                ?.map { it.trim() }
                ?.filter { it.isNotEmpty() }
                .orEmpty()
            val scannedCategories = payload.extras["categories"]
                ?.split(',', '|')
                ?.map { it.trim() }
                ?.filter { it.isNotEmpty() }
                .orEmpty()
            val topReportedCount = (rawObj?.get("reported_count") as? JsonPrimitive)?.intOrNull
                ?: payload.counters["reported_count"]?.toInt()
                ?: payload.extras["reported_count"]?.toIntOrNull()

            if (scannedCategories.size == 1) {
                reports.add(
                    AlbumTabSyncReport(
                        tabKey = scannedCategories.first(),
                        reportedCount = topReportedCount ?: -1,
                        reportedTotal = topTotal,
                        matchedNames = rawNames,
                        guessed = topGuessed,
                        picked = topPicked,
                        radiantNames = topRadiantNames,
                        reviewCrops = topReviewCrops,
                    ),
                )
            } else if (rawNames.isNotEmpty() || topRadiantNames.isNotEmpty() || topReviewCrops.isNotEmpty() || skippedTabs.isNotEmpty()) {
                // 多分类扁平回退载荷缺少逐页签统计，仅做安全增补，不触发过期清理
                if (rawNames.isNotEmpty()) {
                    applySyncNames(
                        rawNames = rawNames,
                        overwrite = false,
                        source = "album_sync",
                        categories = scannedCategories.mapNotNull { HarvestKind.fromWire(it) }.toSet().takeIf { it.isNotEmpty() },
                    )
                }
                if (topRadiantNames.isNotEmpty() || topReviewCrops.isNotEmpty() || skippedTabs.isNotEmpty()) {
                    applySafeSync(
                        reports = emptyList(),
                        accountCertain = false,
                        source = "album_sync",
                        skippedTabs = skippedTabs,
                        extraRadiantNames = topRadiantNames,
                        extraReviewCrops = topReviewCrops,
                        unmarkBeforeMs = metricUnmarkBeforeMs,
                    )
                }
                synchronized(lock) {
                    activeScanPreMarks = null
                    activeScanStartedAtMs = null
                    activeScanMarkOrder = null
                }
                return
            }
        }

        if (reports.isNotEmpty() || topRadiantNames.isNotEmpty() || topReviewCrops.isNotEmpty() || skippedTabs.isNotEmpty()) {
            applySafeSync(
                reports = reports,
                accountCertain = accountCertain,
                source = "album_sync",
                skippedTabs = skippedTabs,
                extraRadiantNames = topRadiantNames,
                extraReviewCrops = topReviewCrops,
                unmarkBeforeMs = metricUnmarkBeforeMs,
            )
        } else {
            synchronized(lock) {
                activeScanPreMarks = null
                activeScanStartedAtMs = null
                activeScanMarkOrder = null
            }
        }
    }

    private fun parseReviewCropsJson(
        arr: JsonArray?,
        fallbackTab: String?,
    ): List<AlbumReviewCropRecord> {
        if (arr == null || arr.isEmpty()) return emptyList()
        val now = clock()
        val parsed = ArrayList<AlbumReviewCropRecord>(arr.size)
        for (elem in arr) {
            val obj = elem as? JsonObject ?: continue
            val rawText = nonBlankJsonString(obj, "raw_text") ?: continue
            if (AlbumCropValidator.containsPlainNineDigitUid(rawText)) continue
            val jpegBase64 = nonBlankJsonString(obj, "jpeg_base64") ?: continue
            val tab = canonicalTabKey(nonBlankJsonString(obj, "tab") ?: fallbackTab.orEmpty()).ifEmpty { "fish" }
            val suggested = nonBlankJsonString(obj, "suggested_name").orEmpty()
            val guessed = parseBooleanFlag(obj["guessed"] as? JsonPrimitive, null) ?: false
            val lowConfidence = parseBooleanFlag(obj["low_confidence"] as? JsonPrimitive, null) ?: false
            val hasMax = parseBooleanFlag(obj["has_max"] as? JsonPrimitive, null)
                ?: parseBooleanFlag(obj["has_max_badge"] as? JsonPrimitive, null)
                ?: false
            val width = (obj["width"] as? JsonPrimitive)?.intOrNull ?: 0
            val height = (obj["height"] as? JsonPrimitive)?.intOrNull ?: 0
            if (!AlbumCropValidator.isValidCropDimensions(width, height)) continue
            if (!AlbumCropValidator.isValidJpegBase64(jpegBase64)) {
                Timber.w("AlbumProgressStore: dropped invalid single-cell JPEG crop for tab=%s", tab)
                continue
            }
            val cleanJpeg = jpegBase64.trim()
            val cropId = buildReviewCropId(tab, rawText, hasMax, cleanJpeg)
            parsed.add(
                AlbumReviewCropRecord(
                    id = cropId,
                    tab = tab,
                    rawText = rawText,
                    suggestedName = suggested,
                    guessed = guessed,
                    lowConfidence = lowConfidence,
                    hasMaxBadge = hasMax,
                    width = width,
                    height = height,
                    jpegBase64 = cleanJpeg,
                    capturedAtMs = now,
                ),
            )
        }
        return parsed
    }

    /** 混入原图内容 SHA-256 前 8 位十六进制，避免同页签两张不同裁剪图因 OCR 误读为相同文本而碰撞丢图。 */
    private fun buildReviewCropId(
        tab: String,
        rawText: String,
        hasMax: Boolean,
        jpegBase64: String,
    ): String {
        val digest = MessageDigest.getInstance("SHA-256")
            .digest(jpegBase64.trim().toByteArray(Charsets.UTF_8))
        val hexChars = "0123456789abcdef"
        val shortHash = buildString(8) {
            for (i in 0 until 4) {
                val b = digest[i].toInt() and 0xFF
                append(hexChars[b ushr 4])
                append(hexChars[b and 0x0F])
            }
        }
        return "$tab:${rawText.trim()}:${if (hasMax) 1 else 0}:$shortHash"
    }

    private fun sanitizeReviewCrops(
        crops: List<AlbumReviewCropRecord>,
        enforcePerTabCap: Boolean = true,
    ): List<AlbumReviewCropRecord> {
        if (crops.isEmpty()) return emptyList()
        val countByTab = HashMap<String, Int>()
        val seenIds = LinkedHashSet<String>()
        val result = ArrayList<AlbumReviewCropRecord>()
        for (crop in crops) {
            val cleanTab = canonicalTabKey(crop.tab).ifEmpty { "fish" }
            val cleanRaw = crop.rawText.trim()
            if (cleanRaw.isEmpty() || AlbumCropValidator.containsPlainNineDigitUid(cleanRaw)) continue
            if (!AlbumCropValidator.isValidCropDimensions(crop.width, crop.height)) continue
            if (!AlbumCropValidator.isValidJpegBase64(crop.jpegBase64)) continue
            val cleanJpeg = crop.jpegBase64.trim()
            val cleanId = crop.id.trim().ifEmpty { buildReviewCropId(cleanTab, cleanRaw, crop.hasMaxBadge, cleanJpeg) }
            if (!seenIds.add(cleanId)) continue
            if (enforcePerTabCap) {
                val currentTabCount = countByTab[cleanTab] ?: 0
                if (currentTabCount >= AlbumCropValidator.MAX_CROPS_PER_TAB) continue
                countByTab[cleanTab] = currentTabCount + 1
            }
            result.add(
                crop.copy(
                    id = cleanId,
                    tab = cleanTab,
                    rawText = cleanRaw,
                    jpegBase64 = cleanJpeg,
                ),
            )
        }
        return result
    }

    private fun refreshLastSyncPendingCountsLocked(
        deltaAddedCollected: Int = 0,
        deltaAddedRadiant: Int = 0,
    ) {
        val current = lastSyncSummary ?: return
        lastSyncSummary = current.copy(
            addedCollectedCount = current.addedCollectedCount + deltaAddedCollected,
            addedRadiantCount = current.addedRadiantCount + deltaAddedRadiant,
            pendingReviewCropCount = recentReviewCropsList.size,
            pendingMaxReviewCount = recentReviewCropsList.count { it.requiresMaxReview },
        )
    }

    private fun resolveDisplayName(id: String, displayMap: Map<String, String>): String =
        catalog.byId[id]?.name ?: displayMap[id]?.takeIf { it.isNotBlank() } ?: id

    private fun resolveSpeciesWithGuess(raw: String, kindHint: HarvestKind?): SpeciesResolveOutcome? {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) return null
        val exact = catalog.findByNameOrAlias(trimmed)
        if (exact != null && (kindHint == null || exact.harvestKind == kindHint)) {
            return SpeciesResolveOutcome(species = exact, guessed = false)
        }
        val direct = catalog.match(trimmed, kindHint)
        if (direct.matched && direct.species != null && (kindHint == null || direct.species.harvestKind == kindHint)) {
            // `findByNameOrAlias` 未命中而 `catalog.match` 命中，说明走了子串或截断回退，属于猜测匹配
            return SpeciesResolveOutcome(species = direct.species, guessed = true)
        }
        val fuzzy = fuzzyMatchEditDistanceOne(direct.normalizedText, kindHint)
        if (fuzzy != null) {
            return SpeciesResolveOutcome(species = fuzzy, guessed = true)
        }
        return null
    }

    private fun fuzzyMatchEditDistanceOne(
        normalized: String,
        kindHint: HarvestKind? = null,
    ): HarvestSpeciesSpec? {
        if (normalized.length < 2) return null
        var candidate: HarvestSpeciesSpec? = null
        for (sp in catalog.species) {
            if (kindHint != null && sp.harvestKind != kindHint) continue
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
        val snapshotRadiantIds = radiantSet.toSet()
        val byKind = HANDBOOK_KIND_ORDER.map { kind ->
            val speciesOfKind = catalog.species.filter { it.harvestKind == kind }
            AlbumKindProgress(
                kind = kind,
                collected = speciesOfKind.count { it.id in snapshotIds },
                total = speciesOfKind.size,
                radiant = speciesOfKind.count { it.id in snapshotRadiantIds },
            )
        }
        _keptMarks.value = keptMarksSet.toSet()
        _state.value = AlbumProgressSnapshot(
            totalSpecies = catalog.species.size,
            collectedCount = snapshotIds.size,
            collectedIds = snapshotIds,
            radiantCount = snapshotRadiantIds.size,
            radiantSpeciesIds = snapshotRadiantIds,
            radiantGlowEnabled = radiantGlowEnabled,
            byKind = byKind,
            extendedCategories = extendedCategoriesMap.toMap(),
            checkpoint = checkpoint,
            recentReviewCrops = recentReviewCropsList.toList(),
            ocrCorrections = ocrCorrectionsMap.toMap(),
            lastSyncSummary = lastSyncSummary,
            lastSyncAtMs = lastSyncAtMs,
            lastSyncSource = lastSyncSource,
            updatedAtMs = updatedAtMs,
        )
    }

    private fun buildPayloadLocked(): AlbumProgressEnvelope = AlbumProgressEnvelope(
        schemaVersion = 1,
        updatedAtMs = updatedAtMs,
        lastSyncAtMs = lastSyncAtMs,
        lastSyncSource = lastSyncSource,
        collectedIds = collectedSet.toList(),
        collectedAtMs = collectedAtMsMap.toMap(),
        radiantSpeciesIds = radiantSet.toSet(),
        radiantGlowEnabled = radiantGlowEnabled,
        checkpoint = checkpoint,
        extendedCategories = extendedCategoriesMap.toMap(),
        keptMarks = keptMarksSet.toSet(),
        ocrCorrections = ocrCorrectionsMap.toMap(),
        recentReviewCrops = recentReviewCropsList.toList(),
        lastSyncSummary = lastSyncSummary,
    )

    private fun persistLocked(): Boolean = guard.save(buildPayloadLocked(), nowMs = clock())

    private fun decodeValidProgress(raw: String): AlbumProgressEnvelope {
        val parsed = json.decodeFromString<AlbumProgressEnvelope>(raw)
        require(parsed.schemaVersion > 0) { "Invalid album progress schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    companion object {
        const val PROGRESS_FILE_NAME = "album_progress.json"
        const val ALBUM_SYNC_TASK_ENTRY = "PetitAlbumSync"
        const val ALBUM_SYNC_SCAN_NODE = "PetitAlbumSync_ScanLoop"
        const val PHASE_ALBUM_SYNC_PROGRESS = "album_sync_progress"
        const val PHASE_ALBUM_SYNC_CATEGORY_DONE = "album_sync_category_done"
        const val PHASE_ALBUM_SYNC_DONE = "album_sync_done"
        private const val DEFAULT_ACCOUNT_KEY = "default"
        private const val REAL_ACCOUNT_KEY_PREFIX = "acct_"

        /** 无独立图鉴页签的肤色子类标识（游戏中不可见收集态，严禁提议过期清理）。 */
        const val TABLESS_SKIN_TONE_KIND = "skin-tone"

        /** 上游家具多页签完整列表（全页签均满足 whole && covered 才可结算）。 */
        val FURNITURE_TABS: List<String> = listOf(
            "furniture-living",
            "furniture-functional",
            "furniture-decor",
            "furniture-plants",
            "furniture-other",
        )

        /** 上游服饰多页签完整列表（不含无页签的 skin-tone）。 */
        val CLOTHING_TABS: List<String> = listOf(
            "clothing-one-pieces",
            "clothing-tops",
            "clothing-bottoms",
            "clothing-socks",
            "clothing-shoes",
            "clothing-accessories",
            "clothing-hair",
            "clothing-brows",
            "clothing-eyes",
            "clothing-tools",
        )

        /** 默认多页签大类完备性映射。 */
        val DEFAULT_MULTI_TAB_SCOPES: Map<String, List<String>> = mapOf(
            "furniture" to FURNITURE_TABS,
            "clothing" to CLOTHING_TABS,
        )

        /** 万象收藏非生物五大类固定展示顺序：植物 -> 家具 -> 服饰 -> 菜肴 -> 杂物。 */
        val EXTENDED_MAJOR_ORDER: List<String> = listOf(
            "plant",
            "furniture",
            "clothing",
            "dish",
            "misc",
        )

        private fun canonicalTabKey(raw: String): String = when (raw.trim().lowercase()) {
            "land", "terrestrial" -> "insect"
            "star", "coastal" -> "shore"
            "aquatic" -> "fish"
            "dishes" -> "dish"
            else -> raw.trim().lowercase()
        }

        private fun canonicalCategoryKey(explicit: String?, normTab: String): String {
            val cleaned = explicit?.trim()?.lowercase().orEmpty()
            if (cleaned.isNotEmpty()) return canonicalTabKey(cleaned)
            return when {
                normTab == "furniture" || normTab.startsWith("furniture-") -> "furniture"
                normTab == "clothing" || normTab.startsWith("clothing-") -> "clothing"
                else -> normTab
            }
        }

        private fun isTablessSkinToneId(id: String, kind: String?): Boolean {
            val k = kind?.trim()?.lowercase()
            if (k == TABLESS_SKIN_TONE_KIND || k == "skin_tone") return true
            val lowId = id.trim().lowercase()
            return lowId.startsWith("skin-tone:") || lowId.startsWith("skin_tone:")
        }

        private fun nonBlankJsonString(obj: JsonObject, key: String): String? =
            (obj[key] as? JsonPrimitive)?.takeIf { it.isString }?.contentOrNull?.trim()?.takeIf(String::isNotBlank)

        private fun extractPayloadAccountHash(
            payload: ParsedMetricPayload,
            rawObj: JsonObject?,
        ): String? {
            val fromJson = rawObj?.let { obj ->
                nonBlankJsonString(obj, "account_hash") ?: nonBlankJsonString(obj, "account_key")
            }
            if (fromJson != null) return fromJson
            return payload.extras["account_hash"]?.trim()?.takeIf(String::isNotBlank)
                ?: payload.extras["account_key"]?.trim()?.takeIf(String::isNotBlank)
        }

        private fun extractUnmarkBeforeMs(
            payload: ParsedMetricPayload,
            rawObj: JsonObject?,
        ): Long? {
            val keys = listOf("unmark_before_ms", "unmark_before", "scan_started_at_ms")
            if (rawObj != null) {
                for (key in keys) {
                    val raw = (rawObj[key] as? JsonPrimitive)?.contentOrNull?.trim()?.toLongOrNull()
                    if (raw != null && raw > 0L) return raw
                }
            }
            for (key in keys) {
                val raw = payload.extras[key]?.trim()?.toLongOrNull()
                if (raw != null && raw > 0L) return raw
            }
            return null
        }

        private fun parseBooleanFlag(prim: JsonPrimitive?, fallback: String?): Boolean? {
            prim?.booleanOrNull?.let { return it }
            val text = prim?.contentOrNull ?: fallback ?: return null
            return when (text.trim().lowercase()) {
                "true", "1" -> true
                "false", "0" -> false
                else -> null
            }
        }

        /** 构造图鉴断点续扫 patch；overwrite=true 时跳过注入以从头全量覆盖。 */
        fun buildResumePatch(
            existingPatches: List<JsonObject>,
            checkpoint: AlbumSyncCheckpoint?,
        ): JsonObject? {
            val cp = checkpoint ?: return null
            val cat = cp.category.trim()
            if (cat.isEmpty()) return null
            val overwrite = existingPatches.asReversed().firstNotNullOfOrNull { patch ->
                val node = patch[ALBUM_SYNC_SCAN_NODE] as? JsonObject ?: return@firstNotNullOfOrNull null
                val cap = node["custom_action_param"] as? JsonObject ?: return@firstNotNullOfOrNull null
                val prim = cap["overwrite"] as? JsonPrimitive ?: return@firstNotNullOfOrNull null
                prim.booleanOrNull ?: prim.content.equals("true", ignoreCase = true)
            } ?: false
            if (overwrite) return null
            return JsonObject(
                mapOf(
                    ALBUM_SYNC_SCAN_NODE to JsonObject(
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
            radiantIds: Set<String> = emptySet(),
            radiantFilter: AlbumRadiantFilter = AlbumRadiantFilter.ALL,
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
                        val isRadiant = sp.id in radiantIds
                        AlbumHandbookSlot(
                            species = sp,
                            slotNumber = slotNum,
                            collected = sp.id in collectedIds || isRadiant,
                            radiant = isRadiant,
                        )
                    }
                    val collectedInSet = fullSlots.count { it.collected }
                    val radiantInSet = fullSlots.count { it.radiant }
                    val visible = fullSlots.filter { slot ->
                        val matchCollected = when (collectionFilter) {
                            AlbumCollectionFilter.ALL -> true
                            AlbumCollectionFilter.COLLECTED -> slot.collected
                            AlbumCollectionFilter.UNCOLLECTED -> !slot.collected
                        }
                        if (!matchCollected) return@filter false
                        val matchRadiant = when (radiantFilter) {
                            AlbumRadiantFilter.ALL -> true
                            AlbumRadiantFilter.RADIANT -> slot.radiant
                            AlbumRadiantFilter.NON_RADIANT -> !slot.radiant
                        }
                        if (!matchRadiant) return@filter false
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
                                radiantInSet = radiantInSet,
                            ),
                        )
                    }
                }
            }
            return result
        }

        internal fun correctionKey(tab: String, rawText: String): String {
            val cleanTab = canonicalTabKey(tab).ifEmpty { "all" }
            val cleanRaw = rawText.trim().lowercase()
            return if (cleanRaw.isEmpty()) "" else "$cleanTab:$cleanRaw"
        }

        /** 针对 OCR 误读（如「2草鱼」），清洗前后噪点数字/标点并按精确/子串/编辑距离给出候选物种。 */
        fun suggestSpeciesCandidates(
            catalog: HarvestCatalog,
            rawText: String,
            tab: String? = null,
            limit: Int = 5,
        ): List<HarvestSpeciesSpec> {
            if (catalog.species.isEmpty() || limit <= 0) return emptyList()
            val trimmed = rawText.trim()
            if (trimmed.isEmpty()) return emptyList()
            val kindHint = tab?.let { HarvestKind.fromWire(canonicalTabKey(it)) }
            val stripped = trimmed.trim { ch ->
                ch.isDigit() || ch.isWhitespace() || ch in setOf('.', '-', '_', ':', '/', '|', '[', ']', '(', ')')
            }
            val normRaw = HarvestCatalog.normalizeLookupText(trimmed)
            val normStripped = HarvestCatalog.normalizeLookupText(stripped)

            val scored = ArrayList<Pair<Int, HarvestSpeciesSpec>>()
            val seen = LinkedHashSet<String>()
            fun push(priority: Int, sp: HarvestSpeciesSpec) {
                if (seen.add(sp.id)) {
                    scored.add(priority to sp)
                }
            }

            for (probe in listOf(stripped, trimmed)) {
                if (probe.isBlank()) continue
                catalog.findByNameOrAlias(probe)?.let { sp ->
                    val bonus = if (kindHint == null || sp.harvestKind == kindHint) 0 else 2
                    push(bonus, sp)
                }
            }

            val pool = if (kindHint != null) {
                catalog.speciesByKind(kindHint) + catalog.species.filter { it.harvestKind != kindHint }
            } else {
                catalog.species
            }
            for (sp in pool) {
                val target = HarvestCatalog.normalizeLookupText(sp.name)
                if (target.isEmpty()) continue
                val sameKindPenalty = if (kindHint == null || sp.harvestKind == kindHint) 0 else 3
                when {
                    normStripped.isNotEmpty() && target == normStripped -> push(1 + sameKindPenalty, sp)
                    normRaw.isNotEmpty() && (normRaw.contains(target) || target.contains(normRaw)) ->
                        push(4 + sameKindPenalty, sp)
                    normStripped.length >= 2 && (normStripped.contains(target) || target.contains(normStripped)) ->
                        push(5 + sameKindPenalty, sp)
                    normStripped.length >= 2 && isEditDistanceOne(normStripped, target) ->
                        push(6 + sameKindPenalty, sp)
                    normRaw.length >= 2 && isEditDistanceOne(normRaw, target) ->
                        push(7 + sameKindPenalty, sp)
                }
            }
            return scored
                .sortedWith(compareBy<Pair<Int, HarvestSpeciesSpec>> { it.first }.thenBy { it.second.name.length })
                .take(limit)
                .map { it.second }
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
    private var activeAccountKeyProviderRef: () -> String? = { null }

    private val _state = MutableStateFlow(AlbumProgressSnapshot.EMPTY)
    val state: StateFlow<AlbumProgressSnapshot> = _state.asStateFlow()

    private val _keptMarks = MutableStateFlow<Set<String>>(emptySet())
    val keptMarks: StateFlow<Set<String>> = _keptMarks.asStateFlow()

    private val _pendingProposal = MutableStateFlow<AlbumSyncProposal?>(null)
    val pendingProposal: StateFlow<AlbumSyncProposal?> = _pendingProposal.asStateFlow()

    private fun syncFlowsLocked(active: AlbumProgressStore) {
        _state.value = active.state.value
        _keptMarks.value = active.keptMarks.value
        _pendingProposal.value = active.pendingProposal.value
    }

    fun initialize(
        storageDir: File,
        catalogProvider: () -> HarvestCatalog,
        clock: () -> Long = System::currentTimeMillis,
        activeAccountKeyProvider: () -> String? = { null },
    ): AlbumProgressStore {
        val loadedCatalog = runCatching(catalogProvider).getOrDefault(HarvestCatalog.EMPTY)
        val created = AlbumProgressStore(
            storageDir = storageDir,
            catalog = loadedCatalog,
            clock = clock,
            activeAccountKeyProvider = activeAccountKeyProvider,
        )
        synchronized(lock) {
            catalogRef = loadedCatalog
            activeAccountKeyProviderRef = activeAccountKeyProvider
            store = created
            syncFlowsLocked(created)
        }
        return created
    }

    fun switchStorageDir(storageDir: File, clock: () -> Long = System::currentTimeMillis) {
        synchronized(lock) {
            val current = store
            if (current != null && AtomicFileStore.sameCanonicalPath(current.storageDirectory, storageDir)) {
                return
            }
            val created = AlbumProgressStore(
                storageDir = storageDir,
                catalog = catalogRef,
                clock = clock,
                activeAccountKeyProvider = activeAccountKeyProviderRef,
            )
            store = created
            syncFlowsLocked(created)
        }
    }

    fun reload() {
        synchronized(lock) {
            val active = store ?: return
            active.reload()
            syncFlowsLocked(active)
        }
    }

    fun catalog(): HarvestCatalog = synchronized(lock) { catalogRef }

    fun capturePreScanSnapshot(scanStartedAtMs: Long? = null): Set<String> = synchronized(lock) {
        val active = store ?: return emptySet()
        active.capturePreScanSnapshot(scanStartedAtMs)
    }

    fun clearPreScanSnapshot() {
        synchronized(lock) {
            store?.clearPreScanSnapshot()
        }
    }

    fun applySafeSync(
        reports: List<AlbumTabSyncReport>,
        accountCertain: Boolean,
        preScanMarkedIds: Set<String>? = null,
        source: String = "album_sync",
        unmarkBeforeMs: Long? = null,
    ): AlbumSyncProposal = synchronized(lock) {
        val active = store ?: return AlbumSyncProposal.EMPTY
        val proposal = active.applySafeSync(
            reports = reports,
            accountCertain = accountCertain,
            preScanMarkedIds = preScanMarkedIds,
            source = source,
            unmarkBeforeMs = unmarkBeforeMs,
        )
        syncFlowsLocked(active)
        proposal
    }

    fun confirmStaleCleanup(
        toRemove: Set<String>,
        toKeep: Set<String>,
        unmarkBeforeMs: Long? = null,
    ): AlbumStaleCleanupResult = synchronized(lock) {
        val active = store ?: return AlbumStaleCleanupResult(0, 0, false)
        val res = active.confirmStaleCleanup(
            toRemove = toRemove,
            toKeep = toKeep,
            unmarkBeforeMs = unmarkBeforeMs,
        )
        syncFlowsLocked(active)
        res
    }

    fun dismissUncoveredWarning() {
        synchronized(lock) {
            val active = store ?: return
            active.dismissUncoveredWarning()
            syncFlowsLocked(active)
        }
    }

    fun dismissPendingProposal() {
        synchronized(lock) {
            val active = store ?: return
            active.dismissPendingProposal()
            syncFlowsLocked(active)
        }
    }

    fun onMetric(payload: ParsedMetricPayload) {
        val phase = payload.phase
        if (phase != AlbumProgressStore.PHASE_ALBUM_SYNC_PROGRESS &&
            phase != AlbumProgressStore.PHASE_ALBUM_SYNC_CATEGORY_DONE &&
            phase != AlbumProgressStore.PHASE_ALBUM_SYNC_DONE
        ) {
            return
        }
        synchronized(lock) {
            val active = store ?: return
            runCatching {
                active.onMetric(payload)
                syncFlowsLocked(active)
            }.onFailure { err ->
                Timber.w(err, "AlbumProgressBus.onMetric failed for phase=%s", payload.phase)
            }
        }
    }

    fun toggleCollected(speciesId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.toggleCollected(speciesId)
        syncFlowsLocked(active)
        res
    }

    fun setCollectedBatch(speciesIds: Collection<String>, collected: Boolean): Int = synchronized(lock) {
        val active = store ?: return 0
        val res = active.setCollectedBatch(speciesIds, collected)
        syncFlowsLocked(active)
        res
    }

    fun markSetCollected(setId: String, collected: Boolean): Int = synchronized(lock) {
        val active = store ?: return 0
        val res = active.markSetCollected(setId, collected)
        syncFlowsLocked(active)
        res
    }

    fun setRadiant(speciesId: String, radiant: Boolean): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.setRadiant(speciesId, radiant)
        syncFlowsLocked(active)
        res
    }

    fun toggleRadiant(speciesId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.toggleRadiant(speciesId)
        syncFlowsLocked(active)
        res
    }

    fun setRadiantGlowEnabled(enabled: Boolean) {
        synchronized(lock) {
            val active = store ?: return
            active.setRadiantGlowEnabled(enabled)
            syncFlowsLocked(active)
        }
    }

    fun requestUncollect(
        speciesIds: Collection<String>,
        releaseRadiant: Boolean = false,
    ): AlbumUncollectGuardResult = synchronized(lock) {
        val active = store ?: return AlbumUncollectGuardResult.Applied(0)
        val res = active.requestUncollect(speciesIds, releaseRadiant = releaseRadiant)
        syncFlowsLocked(active)
        res
    }

    fun uncollectSetWithGuard(
        setId: String,
        releaseRadiant: Boolean = false,
    ): AlbumUncollectGuardResult = synchronized(lock) {
        val active = store ?: return AlbumUncollectGuardResult.Applied(0)
        val res = active.uncollectSetWithGuard(setId, releaseRadiant = releaseRadiant)
        syncFlowsLocked(active)
        res
    }

    fun applyCropCorrection(
        cropId: String,
        inputName: String,
        confirmRadiant: Boolean = false,
        usedInBatchIds: Set<String> = emptySet(),
    ): AlbumCropCorrectionResult = synchronized(lock) {
        val active = store ?: return AlbumCropCorrectionResult.CropNotFound
        val res = active.applyCropCorrection(
            cropId = cropId,
            inputName = inputName,
            confirmRadiant = confirmRadiant,
            usedInBatchIds = usedInBatchIds,
        )
        syncFlowsLocked(active)
        res
    }

    fun skipReviewCrop(cropId: String): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.skipReviewCrop(cropId)
        syncFlowsLocked(active)
        res
    }

    fun clearRecentReviewCrops() {
        synchronized(lock) {
            val active = store ?: return
            active.clearRecentReviewCrops()
            syncFlowsLocked(active)
        }
    }

    fun suggestSpeciesCandidates(
        rawText: String,
        tab: String? = null,
        limit: Int = 5,
    ): List<HarvestSpeciesSpec> = synchronized(lock) {
        val active = store
        if (active != null) {
            active.suggestSpeciesCandidates(rawText, tab, limit)
        } else {
            AlbumProgressStore.suggestSpeciesCandidates(catalogRef, rawText, tab, limit)
        }
    }

    fun clearAll(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.clearAll()
        syncFlowsLocked(active)
        res
    }
}
