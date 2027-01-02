package com.aliothmoon.maafw.crafting

import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import timber.log.Timber

/** 队列允许排队的最大不同家具种数（对齐上游 `next/l4/craft_queue.py` 与 `craftQueue.ts`）。 */
const val MAX_CRAFT_KINDS: Int = 100

/** 单种家具允许排队的最大件数。 */
const val MAX_CRAFT_COUNT: Int = 999

/** 自动制作队列中的单条家具需求（独立于 `living.CraftEntry`，专供运行时队列扣减）。 */
@Serializable
data class CraftQueueEntry(
    val id: String,
    val count: Int,
)

/**
 * 已提交宿主的某次制作会话记账快照（对齐上游 PR #1609/#1635 `craftQueueStore.ts` `NotedCraft`）。
 *
 * 与队列条目同盘原子写入：跨重启或重复收到同一会话的制作进度报告时，
 * 仅扣减 `line.made - taken[id]` 的正增量，从根本上杜绝重复扣减或漏扣。
 */
@Serializable
data class NotedCraft(
    val session: String,
    val run: String,
    val taken: Map<String, Int> = emptyMap(),
)

/** 制作执行报告中的单条家具进度行（对应上游 `craftQueue.ts` `CraftLine`）。 */
@Serializable
data class CraftReportLine(
    val id: String,
    val name: String = "",
    val count: Int = 0,
    val made: Int = 0,
    val state: String = STATE_WAITING,
    val lacking: Map<String, Int> = emptyMap(),
) {
    companion object {
        const val STATE_WAITING: String = "waiting"
        const val STATE_WORKING: String = "working"
        const val STATE_DONE: String = "done"
        const val STATE_SHORT: String = "short"
        const val STATE_MISSING: String = "missing"
        const val STATE_FAILED: String = "failed"
        const val STATE_UNKNOWN: String = "unknown"

        val VALID_STATES: Set<String> = setOf(
            STATE_WAITING,
            STATE_WORKING,
            STATE_DONE,
            STATE_SHORT,
            STATE_MISSING,
            STATE_FAILED,
            STATE_UNKNOWN,
        )
    }
}

/** 账号维度自动制作队列运行时持久化快照。 */
@Serializable
data class CraftQueueRuntimeState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val entries: List<CraftQueueEntry> = emptyList(),
    /** 历史累计已扣减件数（只增不减，用于多端/异常恢复校验）。 */
    val made: Map<String, Int> = emptyMap(),
    /** 正在运行或尚未收尾的制作会话。 */
    val unsettled: NotedCraft? = null,
    /** 最近一次已收尾的制作会话（防止收尾后迟到报告重复扣减或漏收尾部增量）。 */
    val settled: NotedCraft? = null,
    /** 最近已收尾或被切换归档的制作会话历史（上限 16，防止跨多轮会话的迟到报告重复扣减）。 */
    val recentSettled: List<NotedCraft> = emptyList(),
    /** 最近一次制作批次库存结算是否检测到需人工重扫核对的耗材/成品异常（缺省 false 兼容旧存档）。 */
    val lastReviewMaterials: Boolean = false,
    val updatedAtMs: Long = 0L,
) {
    companion object {
        const val SCHEMA_VERSION: Int = 1
        const val MAX_RECENT_SETTLED: Int = 16
    }
}

/**
 * 账号维度自动制作队列运行时存储（上游 PR #1609 / #1635 `craftQueueStore.ts`）。
 *
 * 与 `com.aliothmoon.maafw.living.CraftQueueStore`（预设与批量导入层）解耦并存：
 * 本类负责运行态队列编排、账号目录分账切换（[switchDir]）、双损坏 fail-closed 写保护，
 * 以及基于 [NotedCraft] 的跨重启幂等增量扣减（[applyCraftReport]）。
 */
class CraftQueueRuntimeStore(
    initialDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
    deferInitialLoad: Boolean = false,
) {
    private val lock = Any()
    private val json = AppJson.DefaultEncoded

    @Volatile
    private var currentDir: File = initialDir

    @Volatile
    private var loadedFromDisk: Boolean = false
    val isLoaded: Boolean get() = loadedFromDisk

    private val _state = MutableStateFlow(CraftQueueRuntimeState())
    val state: StateFlow<CraftQueueRuntimeState> = _state.asStateFlow()

    private val guard = GuardedJsonStore(
        storeName = "CraftQueueRuntimeStore",
        fileProvider = { File(currentDir, CRAFT_QUEUE_RUNTIME_FILE_NAME) },
        decoder = ::decodeValid,
        encoder = { data -> json.encodeToString(CraftQueueRuntimeState.serializer(), data) },
        clock = clock,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastStorageError: StateFlow<StorageErrorInfo?> = guard.lastStorageError
    val isPersistBlocked: Boolean get() = guard.isPersistBlocked

    init {
        if (!deferInitialLoad) {
            reload()
        }
    }

    fun activeDir(): File = synchronized(lock) { currentDir }

    fun ensureLoaded(): CraftQueueRuntimeState {
        if (loadedFromDisk) return _state.value
        return synchronized(lock) {
            if (loadedFromDisk) _state.value else reloadLocked()
        }
    }

    fun switchDir(newDir: File): CraftQueueRuntimeState = synchronized(lock) {
        currentDir = newDir
        reloadLocked()
    }

    fun reload(): CraftQueueRuntimeState = synchronized(lock) {
        reloadLocked()
    }

    /** 确保 [itemId] 至少排产 [minCount] 件：不足则补足、未排则追加到队尾（满 [MAX_CRAFT_KINDS] 止）；[minCount] <= 0 忽略。 */
    fun atLeastCrafts(itemId: String, minCount: Int): Result<CraftQueueRuntimeState> {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty() || minCount <= 0) return Result.success(ensureLoaded())
        return atLeastCrafts(listOf(CraftQueueEntry(id = cleanId, count = minCount)))
    }

    /** 批量保证队列中各家具至少排产对应件数，已有项保持原次序且满足要求的不动。 */
    fun atLeastCrafts(wanted: List<CraftQueueEntry>): Result<CraftQueueRuntimeState> {
        if (wanted.isEmpty()) return Result.success(ensureLoaded())
        return updateState { cur ->
            val next = applyAtLeast(cur.entries, wanted)
            if (next == cur.entries) cur else cur.copy(entries = next, updatedAtMs = clock())
        }
    }

    /** 在队列中按位移 [delta] 调整 [itemId] 顺序（如 `-1` 上移、`+1` 下移），越界或未找到时保持不变。 */
    fun moveCraft(itemId: String, delta: Int): Result<CraftQueueRuntimeState> {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty() || delta == 0) return Result.success(ensureLoaded())
        return updateState { cur ->
            val next = applyMove(cur.entries, cleanId, delta)
            if (next == cur.entries) cur else cur.copy(entries = next, updatedAtMs = clock())
        }
    }

    /** 修改队列中已有 [itemId] 的件数并钳制到 `1..999`；未在队列中时不新增。 */
    fun setCraftCount(itemId: String, count: Int): Result<CraftQueueRuntimeState> {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty()) return Result.success(ensureLoaded())
        return updateState { cur ->
            val clamped = clampCraftCount(count)
            val next = cur.entries.map { entry ->
                if (entry.id == cleanId) entry.copy(count = clamped) else entry
            }
            if (next == cur.entries) cur else cur.copy(entries = next, updatedAtMs = clock())
        }
    }

    /** 从队列中移除指定家具条目。 */
    fun removeCraft(itemId: String): Result<CraftQueueRuntimeState> {
        val cleanId = itemId.trim()
        if (cleanId.isEmpty()) return Result.success(ensureLoaded())
        return updateState { cur ->
            val next = cur.entries.filterNot { it.id == cleanId }
            if (next.size == cur.entries.size) cur else cur.copy(entries = next, updatedAtMs = clock())
        }
    }

    /** 清空当前队列条目（保留运行中会话记账，避免在途报告失去去重基线）。 */
    fun clear(): Result<CraftQueueRuntimeState> = updateState { cur ->
        if (cur.entries.isEmpty()) cur else cur.copy(entries = emptyList(), updatedAtMs = clock())
    }

    /** 单次原子替换当前队列全部条目（保留运行中会话记账），避免 clear + atLeastCrafts 二次落盘中途失败丢队列。 */
    fun replaceEntries(entries: List<CraftQueueEntry>): Result<CraftQueueRuntimeState> = updateState { cur ->
        val next = sanitizeEntries(entries.filter { it.count > 0 })
        if (next == cur.entries) cur else cur.copy(entries = next, updatedAtMs = clock())
    }

    /** 显式登记一次即将交给宿主的制作会话；若已有活跃旧会话则先归档至 [CraftQueueRuntimeState.recentSettled]。 */
    fun beginSession(session: String, run: String): Result<CraftQueueRuntimeState> {
        val cleanSession = session.trim()
        if (cleanSession.isEmpty()) {
            return Result.failure(IllegalArgumentException("session must not be blank"))
        }
        return updateState { cur ->
            if (cur.unsettled?.session == cleanSession) {
                cur
            } else {
                val nextRecent = cur.unsettled?.let { prior ->
                    upsertRecentSettled(cur.recentSettled, prior)
                } ?: cur.recentSettled
                cur.copy(
                    unsettled = NotedCraft(session = cleanSession, run = run.trim(), taken = emptyMap()),
                    recentSettled = nextRecent,
                    updatedAtMs = clock(),
                )
            }
        }
    }

    /**
     * 幂等应用一次制作进度/终态报告（对齐上游 `craftQueueStore.ts` `takeOff` / `finish`）：
     * - 根据 `session` 依次匹配 `unsettled`、`settled`、`recentSettled`（均未命中则视作新会话）；
     * - 仅扣减 `max(0, reportedMade - taken[id])` 正增量，重复投递、迟到报告或跨重启重放永不重复扣减；
     * - 已收尾会话的迟到报告与非当前活跃会话的 `finished=true` 报告绝不覆写或清空当前活跃 `unsettled`；
     * - 新活跃会话切换离开既有 `unsettled` 时，自动归档旧 `unsettled` 到 `recentSettled`（上限 16）；
     * - 扣减归零或超出排队件数的条目自动移出队列。
     */
    fun applyCraftReport(
        session: String,
        run: String,
        lines: List<CraftReportLine>,
        finished: Boolean = false,
    ): Result<CraftQueueRuntimeState> {
        val cleanSession = session.trim()
        if (cleanSession.isEmpty()) {
            return Result.failure(IllegalArgumentException("session must not be blank"))
        }
        val cleanRun = run.trim()
        return updateState { cur ->
            val reportedMade = LinkedHashMap<String, Int>()
            for (line in lines) {
                val id = line.id.trim()
                if (id.isEmpty() || line.made < 0) continue
                val prev = reportedMade[id] ?: 0
                if (line.made > prev) {
                    reportedMade[id] = line.made
                }
            }

            val activeUnsettled = cur.unsettled?.takeIf { it.session == cleanSession }
            val activeSettled = if (activeUnsettled == null) {
                cur.settled?.takeIf { it.session == cleanSession }
            } else {
                null
            }
            val existingRecent = if (activeUnsettled == null && activeSettled == null) {
                cur.recentSettled.firstOrNull { it.session == cleanSession }
            } else {
                null
            }
            val matchesUnsettled = activeUnsettled != null
            val matchesSettled = activeSettled != null
            val matchesAnySettled = matchesSettled || existingRecent != null

            val baseNoted = activeUnsettled
                ?: activeSettled
                ?: existingRecent
                ?: NotedCraft(session = cleanSession, run = cleanRun, taken = emptyMap())

            val deltaById = LinkedHashMap<String, Int>()
            for ((id, totalMade) in reportedMade) {
                val alreadyTaken = baseNoted.taken[id] ?: 0
                val delta = totalMade - alreadyTaken
                if (delta > 0) {
                    deltaById[id] = delta
                }
            }

            val nextEntries = if (deltaById.isEmpty()) {
                cur.entries
            } else {
                var remaining = cur.entries
                for ((id, delta) in deltaById) {
                    remaining = takeCrafted(remaining, id, delta)
                }
                remaining
            }

            val nextTaken = LinkedHashMap<String, Int>(baseNoted.taken)
            val nextMade = LinkedHashMap<String, Int>(cur.made)
            for ((id, delta) in deltaById) {
                nextTaken[id] = (nextTaken[id] ?: 0) + delta
                nextMade[id] = (nextMade[id] ?: 0) + delta
            }

            val updatedNoted = baseNoted.copy(
                run = cleanRun.ifEmpty { baseNoted.run },
                taken = nextTaken,
            )

            val nextUnsettled: NotedCraft?
            val nextSettled: NotedCraft?
            val nextRecentSettled: List<NotedCraft>
            when {
                matchesUnsettled -> {
                    if (finished) {
                        nextUnsettled = null
                        nextSettled = updatedNoted
                        nextRecentSettled = upsertRecentSettled(cur.recentSettled, updatedNoted)
                    } else {
                        nextUnsettled = updatedNoted
                        nextSettled = cur.settled
                        nextRecentSettled = cur.recentSettled
                    }
                }
                matchesAnySettled -> {
                    // 迟到报告命中的是历史已收尾会话：绝不触碰当前活跃 unsettled
                    nextUnsettled = cur.unsettled
                    nextSettled = if (matchesSettled) updatedNoted else cur.settled
                    nextRecentSettled = upsertRecentSettled(cur.recentSettled, updatedNoted)
                }
                finished -> {
                    // 未匹配任何既有记录的终态报告：若已有其他活跃 unsettled 绝不覆写或清空
                    nextUnsettled = cur.unsettled
                    nextSettled = updatedNoted
                    nextRecentSettled = upsertRecentSettled(cur.recentSettled, updatedNoted)
                }
                else -> {
                    // 新活跃会话接替：若存在旧 unsettled 则先归档至 recentSettled 防止后续迟到报告双扣
                    val archivedRecent = cur.unsettled?.let { prior ->
                        upsertRecentSettled(cur.recentSettled, prior)
                    } ?: cur.recentSettled
                    nextUnsettled = updatedNoted
                    nextSettled = cur.settled
                    nextRecentSettled = archivedRecent
                }
            }

            val changed = nextEntries != cur.entries ||
                nextMade != cur.made ||
                nextUnsettled != cur.unsettled ||
                nextSettled != cur.settled ||
                nextRecentSettled != cur.recentSettled

            if (!changed) {
                cur
            } else {
                cur.copy(
                    entries = nextEntries,
                    made = nextMade,
                    unsettled = nextUnsettled,
                    settled = nextSettled,
                    recentSettled = nextRecentSettled,
                    updatedAtMs = clock(),
                )
            }
        }
    }

    /** 显式记录最近一次自动制作库存结算的复核标记（由 [com.aliothmoon.maafw.runner.BackpackSyncBus] 写入）。 */
    fun recordSettlementReview(needsReview: Boolean): Result<CraftQueueRuntimeState> = updateState { cur ->
        if (cur.lastReviewMaterials == needsReview) cur else cur.copy(
            lastReviewMaterials = needsReview,
            updatedAtMs = clock(),
        )
    }

    /** 显式重置全部队列及会话记账并解除双损坏写保护。 */
    fun clearAll(): Result<CraftQueueRuntimeState> = synchronized(lock) {
        val empty = CraftQueueRuntimeState(updatedAtMs = clock())
        guard.clearAndUnblockResult(empty).map {
            loadedFromDisk = true
            _state.value = empty
            empty
        }
    }

    private fun updateState(
        transform: (CraftQueueRuntimeState) -> CraftQueueRuntimeState,
    ): Result<CraftQueueRuntimeState> = synchronized(lock) {
        if (!loadedFromDisk) reloadLocked()
        val cur = _state.value
        val next = runCatching { transform(cur) }.getOrElse { return@synchronized Result.failure(it) }
        if (next === cur) return@synchronized Result.success(cur)
        guard.saveResult(next).map {
            _state.value = next
            next
        }
    }

    private fun reloadLocked(): CraftQueueRuntimeState {
        val loaded = guard.load(nowMs = clock()) ?: CraftQueueRuntimeState()
        loadedFromDisk = true
        _state.value = loaded
        return loaded
    }

    private fun decodeValid(raw: String): CraftQueueRuntimeState {
        val parsed = json.decodeFromString(CraftQueueRuntimeState.serializer(), raw)
        require(parsed.schemaVersion == CraftQueueRuntimeState.SCHEMA_VERSION) {
            "Unsupported CraftQueueRuntimeState schemaVersion=${parsed.schemaVersion}"
        }
        val cleanSettled = sanitizeNoted(parsed.settled)
        return CraftQueueRuntimeState(
            schemaVersion = CraftQueueRuntimeState.SCHEMA_VERSION,
            entries = sanitizeEntries(parsed.entries),
            made = sanitizePieces(parsed.made),
            unsettled = sanitizeNoted(parsed.unsettled),
            settled = cleanSettled,
            recentSettled = sanitizeRecentSettled(parsed.recentSettled, cleanSettled),
            lastReviewMaterials = parsed.lastReviewMaterials,
            updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
        )
    }

    companion object {
        const val CRAFT_QUEUE_RUNTIME_FILE_NAME: String = "craft_queue_runtime.json"

        fun clampCraftCount(count: Int): Int = count.coerceIn(1, MAX_CRAFT_COUNT)

        fun sanitizeEntries(raw: List<CraftQueueEntry>): List<CraftQueueEntry> {
            val seen = LinkedHashMap<String, CraftQueueEntry>(minOf(raw.size, MAX_CRAFT_KINDS))
            for (entry in raw) {
                val id = entry.id.trim()
                if (id.isEmpty() || id in seen) continue
                if (seen.size >= MAX_CRAFT_KINDS) break
                seen[id] = CraftQueueEntry(id = id, count = clampCraftCount(entry.count))
            }
            return seen.values.toList()
        }

        private fun sanitizePieces(raw: Map<String, Int>): Map<String, Int> {
            if (raw.isEmpty()) return emptyMap()
            val out = LinkedHashMap<String, Int>(raw.size)
            for ((rawId, count) in raw) {
                val id = rawId.trim()
                if (id.isNotEmpty() && count >= 0) {
                    out[id] = count
                }
            }
            return out
        }

        private fun sanitizeNoted(raw: NotedCraft?): NotedCraft? {
            if (raw == null) return null
            val session = raw.session.trim()
            if (session.isEmpty()) return null
            return NotedCraft(
                session = session,
                run = raw.run.trim(),
                taken = sanitizePieces(raw.taken),
            )
        }

        private fun sanitizeRecentSettled(
            raw: List<NotedCraft>,
            settled: NotedCraft?,
        ): List<NotedCraft> {
            val bySession = LinkedHashMap<String, NotedCraft>()
            for (item in raw) {
                val clean = sanitizeNoted(item) ?: continue
                bySession.remove(clean.session)
                bySession[clean.session] = clean
            }
            if (settled != null) {
                bySession.remove(settled.session)
                bySession[settled.session] = settled
            }
            val list = bySession.values.toList()
            return if (list.size > CraftQueueRuntimeState.MAX_RECENT_SETTLED) {
                list.takeLast(CraftQueueRuntimeState.MAX_RECENT_SETTLED)
            } else {
                list
            }
        }

        internal fun upsertRecentSettled(
            existing: List<NotedCraft>,
            noted: NotedCraft,
        ): List<NotedCraft> {
            val combined = existing.filterNot { it.session == noted.session } + noted
            return if (combined.size > CraftQueueRuntimeState.MAX_RECENT_SETTLED) {
                combined.takeLast(CraftQueueRuntimeState.MAX_RECENT_SETTLED)
            } else {
                combined
            }
        }

        internal fun applyAtLeast(
            existing: List<CraftQueueEntry>,
            wanted: List<CraftQueueEntry>,
        ): List<CraftQueueEntry> {
            val counts = LinkedHashMap<String, Int>(existing.size + wanted.size)
            for (entry in existing) {
                val id = entry.id.trim()
                if (id.isNotEmpty() && id !in counts && counts.size < MAX_CRAFT_KINDS) {
                    counts[id] = clampCraftCount(entry.count)
                }
            }
            for (entry in wanted) {
                val id = entry.id.trim()
                if (id.isEmpty() || entry.count <= 0) continue
                val target = clampCraftCount(entry.count)
                val prev = counts[id]
                if (prev != null) {
                    if (target > prev) counts[id] = target
                } else if (counts.size < MAX_CRAFT_KINDS) {
                    counts[id] = target
                }
            }
            return counts.entries.map { (id, count) -> CraftQueueEntry(id = id, count = count) }
        }

        internal fun applyMove(
            entries: List<CraftQueueEntry>,
            id: String,
            delta: Int,
        ): List<CraftQueueEntry> {
            val from = entries.indexOfFirst { it.id == id }
            val to = from + delta
            if (from < 0 || to < 0 || to >= entries.size || from == to) return entries
            val next = entries.toMutableList()
            val item = next.removeAt(from)
            next.add(to, item)
            return next
        }

        internal fun takeCrafted(
            entries: List<CraftQueueEntry>,
            id: String,
            made: Int,
        ): List<CraftQueueEntry> {
            if (made <= 0) return entries
            return entries.mapNotNull { entry ->
                if (entry.id != id) {
                    entry
                } else {
                    val left = entry.count - made
                    if (left > 0) entry.copy(count = left) else null
                }
            }
        }
    }
}
