package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.json.AppJson
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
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
    val checkpoint: AlbumSyncCheckpoint? = null,
    val extendedCategories: Map<String, AlbumMajorCategoryRecord> = emptyMap(),
    val keptMarks: Set<String> = emptySet(),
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
    private val keptMarksSet = LinkedHashSet<String>()
    private val extendedCategoriesMap = LinkedHashMap<String, AlbumMajorCategoryRecord>()
    private var checkpoint: AlbumSyncCheckpoint? = null
    private var activeScanPreMarks: Set<String>? = null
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
            keptMarksSet.clear()
            extendedCategoriesMap.clear()
            activeScanPreMarks = null
            _pendingProposal.value = null
            val parsed = guard.load(nowMs = clock())
            if (parsed != null) {
                for (id in parsed.collectedIds) {
                    if (catalog.byId.containsKey(id)) {
                        collectedSet.add(id)
                    }
                }
                for (id in parsed.keptMarks) {
                    val trimmed = id.trim()
                    if (trimmed.isNotEmpty()) {
                        keptMarksSet.add(trimmed)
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

    /** 记录扫描开始前的本地已标记快照，确保扫描中途/之后新勾选项绝不会被提议为过期。 */
    fun capturePreScanSnapshot(): Set<String> = synchronized(lock) {
        val snap = collectedSet.toSet()
        activeScanPreMarks = snap
        snap
    }

    /** 清空活动扫描的预扫描快照，避免中止或异常退出的旧运行将陈旧快照泄漏给后续同步。 */
    fun clearPreScanSnapshot() {
        synchronized(lock) {
            activeScanPreMarks = null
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
        var added = 0
        for (id in matchedIds) {
            if (collectedSet.add(id)) added += 1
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
    ): AlbumSyncProposal = synchronized(lock) {
        evaluateSafeSyncLocked(
            reports = reports,
            accountCertain = accountCertain,
            preScanMarkedIds = preScanMarkedIds,
            currentMarkedIds = currentMarkedIds,
            keptMarksOverride = keptMarksOverride,
            requiredTabsByCategory = requiredTabsByCategory,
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
    ): AlbumSyncProposal = synchronized(lock) {
        val proposal = evaluateSafeSyncLocked(
            reports = reports,
            accountCertain = accountCertain,
            preScanMarkedIds = preScanMarkedIds,
            currentMarkedIds = null,
            keptMarksOverride = null,
            requiredTabsByCategory = requiredTabsByCategory,
        )
        var addedToStore = 0
        for (id in proposal.added) {
            if (catalog.byId.containsKey(id) && collectedSet.add(id)) {
                addedToStore += 1
            }
        }
        activeScanPreMarks = null
        if (addedToStore > 0 || reports.isNotEmpty()) {
            val now = clock()
            lastSyncAtMs = now
            lastSyncSource = source
            updatedAtMs = now
            persistLocked()
        }
        _pendingProposal.value = proposal.takeIf { it.requiresUserAttention }
        publishLocked()
        proposal
    }

    /**
     * 原子执行用户在过期清理弹窗中的选择：
     * - 从已收集集合移除 [toRemove]（若同时在 [toKeep] 中，以保守原则优先保留）；
     * - 将 [toKeep] 写入持久化 [keptMarks]，后续同步不再反复询问；
     * - 单次原子写盘；若写盘失败则完整回滚内存态并保留待确认提案。
     */
    fun confirmStaleCleanup(
        toRemove: Set<String>,
        toKeep: Set<String>,
    ): AlbumStaleCleanupResult = synchronized(lock) {
        val sanitizedKeep = toKeep.map { it.trim() }.filter { it.isNotEmpty() }.toSet()
        val sanitizedRemove = toRemove.map { it.trim() }
            .filter { it.isNotEmpty() && it !in sanitizedKeep }
            .toSet()

        val prevCollected = LinkedHashSet(collectedSet)
        val prevKept = LinkedHashSet(keptMarksSet)
        val prevUpdatedAt = updatedAtMs

        var removedCount = 0
        for (id in sanitizedRemove) {
            if (collectedSet.remove(id)) {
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
                keptMarksSet.clear()
                keptMarksSet.addAll(prevKept)
                updatedAtMs = prevUpdatedAt
            }
        }
        if (persisted) {
            val current = _pendingProposal.value
            if (current != null) {
                val handled = sanitizedRemove + sanitizedKeep
                val remainingStale = current.stale - handled
                val remainingItems = current.staleItems.filterNot { it.id in handled }
                val updated = current.copy(stale = remainingStale, staleItems = remainingItems)
                _pendingProposal.value = updated.takeIf { it.requiresUserAttention }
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
        }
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
        val prevCollected = LinkedHashSet(collectedSet)
        val prevKept = LinkedHashSet(keptMarksSet)
        val prevExtended = LinkedHashMap(extendedCategoriesMap)
        val prevCheckpoint = checkpoint
        val prevPreMarks = activeScanPreMarks
        val prevProposal = _pendingProposal.value
        val prevLastSyncAtMs = lastSyncAtMs
        val prevLastSyncSource = lastSyncSource
        val prevUpdatedAtMs = updatedAtMs
        collectedSet.clear()
        keptMarksSet.clear()
        extendedCategoriesMap.clear()
        checkpoint = null
        activeScanPreMarks = null
        _pendingProposal.value = null
        lastSyncAtMs = 0L
        lastSyncSource = "manual"
        updatedAtMs = clock()
        val ok = guard.clearAndUnblock(buildPayloadLocked(), nowMs = updatedAtMs)
        if (!ok) {
            collectedSet.addAll(prevCollected)
            keptMarksSet.addAll(prevKept)
            extendedCategoriesMap.putAll(prevExtended)
            checkpoint = prevCheckpoint
            activeScanPreMarks = prevPreMarks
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
    ): List<AlbumHandbookGroup> {
        val collectedSnapshot = _state.value.collectedIds
        return buildHandbookGroups(catalog, collectedSnapshot, kindFilter, collectionFilter, query)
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
    ): AlbumSyncProposal {
        if (reports.isEmpty()) {
            return AlbumSyncProposal(accountCertain = accountCertain)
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

                // 门禁 1 + 门禁 5（排除 skin-tone 与 keptMarks，且仅检视 preScanMarkedIds）
                for (id in effectiveKnown) {
                    if (id in effectivePreScan && isCurrentlyMarked(id) && id !in effectiveKept && id !in readIds) {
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
                        if (id in effectivePreScan &&
                            isCurrentlyMarked(id) &&
                            id !in effectiveKept &&
                            id !in tab.matchedIds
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
                reports.add(
                    AlbumTabSyncReport(
                        tabKey = rawTabKey,
                        reportedCount = tabCount,
                        reportedTotal = tabTotal,
                        matchedNames = tabNames,
                        guessed = tabGuessed,
                        picked = tabPicked,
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
                    ),
                )
            } else if (rawNames.isNotEmpty()) {
                // 多分类扁平回退载荷缺少逐页签统计，仅做安全增补，不触发过期清理
                applySyncNames(
                    rawNames = rawNames,
                    overwrite = false,
                    source = "album_sync",
                    categories = scannedCategories.mapNotNull { HarvestKind.fromWire(it) }.toSet().takeIf { it.isNotEmpty() },
                )
                synchronized(lock) { activeScanPreMarks = null }
                return
            }
        }

        if (reports.isNotEmpty()) {
            applySafeSync(
                reports = reports,
                accountCertain = accountCertain,
                source = "album_sync",
            )
        } else {
            synchronized(lock) { activeScanPreMarks = null }
        }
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
        val byKind = HANDBOOK_KIND_ORDER.map { kind ->
            val speciesOfKind = catalog.species.filter { it.harvestKind == kind }
            AlbumKindProgress(
                kind = kind,
                collected = speciesOfKind.count { it.id in snapshotIds },
                total = speciesOfKind.size,
            )
        }
        _keptMarks.value = keptMarksSet.toSet()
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

    private fun buildPayloadLocked(): AlbumProgressEnvelope = AlbumProgressEnvelope(
        schemaVersion = 1,
        updatedAtMs = updatedAtMs,
        lastSyncAtMs = lastSyncAtMs,
        lastSyncSource = lastSyncSource,
        collectedIds = collectedSet.toList(),
        checkpoint = checkpoint,
        extendedCategories = extendedCategoriesMap.toMap(),
        keptMarks = keptMarksSet.toSet(),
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

    fun capturePreScanSnapshot(): Set<String> = synchronized(lock) {
        val active = store ?: return emptySet()
        active.capturePreScanSnapshot()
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
    ): AlbumSyncProposal = synchronized(lock) {
        val active = store ?: return AlbumSyncProposal.EMPTY
        val proposal = active.applySafeSync(
            reports = reports,
            accountCertain = accountCertain,
            preScanMarkedIds = preScanMarkedIds,
            source = source,
        )
        syncFlowsLocked(active)
        proposal
    }

    fun confirmStaleCleanup(
        toRemove: Set<String>,
        toKeep: Set<String>,
    ): AlbumStaleCleanupResult = synchronized(lock) {
        val active = store ?: return AlbumStaleCleanupResult(0, 0, false)
        val res = active.confirmStaleCleanup(toRemove = toRemove, toKeep = toKeep)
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

    fun clearAll(): Boolean = synchronized(lock) {
        val active = store ?: return false
        val res = active.clearAll()
        syncFlowsLocked(active)
        res
    }
}
