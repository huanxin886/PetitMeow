package com.aliothmoon.maafw.living

import android.content.Context
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicWriteResult
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.StateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 自动制作队列中的单条排产项（不可变值对象）。 */
@Serializable
data class CraftEntry(
    val id: String,
    val count: Int,
)

/**
 * 批量导入预览的冻结快照（愿望单与制作预设共用）。
 *
 * - [seen] 冻结打开预览时看到的当前制作队列，用于提交时做乐观锁校验；
 * - [accountId] 对愿望单导入记录所属账号；对设备级预设为 `null`；
 * - [missing] 仅在打开愿望单导入时计算一次扣成品库存结果，避免切换勾选或手改件数后重复扣减。
 */
data class CraftImportSource(
    val seen: List<CraftEntry>,
    val entries: List<CraftEntry>,
    val accountId: String? = null,
    val missing: List<CraftEntry>? = null,
)

/**
 * 导入预览本地草稿（全量模式与扣库存模式各自保留手改件数，关闭即丢弃，绝不反向改写愿望单或预设）。
 */
data class CraftImportDraft(
    val source: CraftImportSource,
    val deductStock: Boolean = false,
    val fullEntries: List<CraftEntry> = source.entries,
    val shortfallEntries: List<CraftEntry> = source.missing.orEmpty(),
    val omittedIds: Set<String> = emptySet(),
) {
    val canDeduct: Boolean
        get() = source.missing != null

    val activeRows: List<CraftEntry>
        get() = if (deductStock && source.missing != null) shortfallEntries else fullEntries

    val selectedEntries: List<CraftEntry>
        get() = activeRows.filter { it.id !in omittedIds }

    fun toggleDeduct(): CraftImportDraft =
        if (source.missing == null) this else copy(deductStock = !deductStock)

    fun setCount(itemId: String, count: Int): CraftImportDraft =
        if (deductStock && source.missing != null) {
            copy(shortfallEntries = CraftQueueStore.setCraftCount(shortfallEntries, itemId, count))
        } else {
            copy(fullEntries = CraftQueueStore.setCraftCount(fullEntries, itemId, count))
        }

    fun toggleSelected(itemId: String): CraftImportDraft =
        copy(omittedIds = if (itemId in omittedIds) omittedIds - itemId else omittedIds + itemId)
}

/** 导入被拒绝的显式原因。 */
enum class CraftImportRejectReason {
    RUNNING,
    ACCOUNT_MISMATCH,
    EMPTY_SELECTION,
    CONCURRENT_QUEUE_CHANGE,
    EXCEEDS_MAX_DISTINCT,
    STORAGE_WRITE_FAILED,
}

/** 批量导入结果。 */
data class CraftImportResult(
    val applied: Boolean,
    val queue: List<CraftEntry>,
    val rejectReason: CraftImportRejectReason? = null,
    val writeResult: AtomicWriteResult? = null,
)

/** 设备级预设变更结果状态（对应上游 `saved / changed / failed`）。 */
enum class PresetEditStatus {
    SAVED,
    CHANGED,
    INVALID,
    FAILED,
}

data class PresetEditResult(
    val status: PresetEditStatus,
    val presets: Map<String, List<CraftEntry>>,
    val writeResult: AtomicWriteResult? = null,
)

@Serializable
data class CraftQueueSnapshot(
    val schemaVersion: Int = SCHEMA_VERSION,
    val entries: List<CraftEntry> = emptyList(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

@Serializable
data class CraftPresetsSnapshot(
    val schemaVersion: Int = SCHEMA_VERSION,
    val presets: Map<String, List<CraftEntry>> = emptyMap(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

/**
 * 自动制作队列批量导入（乐观锁防覆盖、容量硬拦截不截断）与设备级制作预设存储（上游 MaaPetit PR #1883）。
 *
 * - 队列落盘在 `craft_queue.json`，预设落盘在设备级 `craft_presets.json`（不绑定账号）；
 * - 载入预设、编辑队列或执行完制作扣减均只改动队列，绝不修改已保存预设的原件。
 */
class CraftQueueStore(
    private val rootDir: File,
    private val maxDistinct: Int = DEFAULT_MAX_CRAFT_KINDS,
) {
    constructor(
        context: Context,
        maxDistinct: Int = DEFAULT_MAX_CRAFT_KINDS,
    ) : this(
        rootDir = File(context.applicationContext.filesDir, DIR_NAME),
        maxDistinct = maxDistinct,
    )

    private val ioLock = Any()
    private val queueFile: File get() = File(rootDir, QUEUE_FILE_NAME)
    private val presetsFile: File get() = File(rootDir, PRESETS_FILE_NAME)
    private var queueProbed: Boolean = false
    private var presetsProbed: Boolean = false

    private val queueGuard = GuardedJsonStore(
        storeName = "CraftQueueStore.queue",
        fileProvider = { queueFile },
        decoder = ::decodeQueue,
        encoder = { snapshot -> AppJson.DefaultEncoded.encodeToString(snapshot) },
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    private val presetsGuard = GuardedJsonStore(
        storeName = "CraftQueueStore.presets",
        fileProvider = { presetsFile },
        decoder = ::decodePresets,
        encoder = { snapshot -> AppJson.DefaultEncoded.encodeToString(snapshot) },
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val lastQueueStorageError: StateFlow<StorageErrorInfo?> = queueGuard.lastStorageError
    val lastPresetsStorageError: StateFlow<StorageErrorInfo?> = presetsGuard.lastStorageError

    val isQueuePersistBlocked: Boolean get() = queueGuard.isPersistBlocked
    val isPresetsPersistBlocked: Boolean get() = presetsGuard.isPersistBlocked
    val isPersistBlocked: Boolean get() = queueGuard.isPersistBlocked || presetsGuard.isPersistBlocked

    fun loadQueue(): List<CraftEntry> = synchronized(ioLock) {
        queueProbed = true
        val loaded = queueGuard.load() ?: return@synchronized emptyList()
        sanitizeCraftQueue(loaded.entries, maxDistinct)
    }

    fun saveQueue(entries: List<CraftEntry>): AtomicWriteResult = synchronized(ioLock) {
        if (!queueProbed) {
            queueProbed = true
            queueGuard.load()
        }
        val normalized = sanitizeCraftQueue(entries, maxDistinct)
        val saveRes = queueGuard.saveResult(CraftQueueSnapshot(entries = normalized))
        toWriteResult(saveRes, queueFile, queueGuard.isPersistBlocked, queueGuard.lastStorageError.value)
    }

    /**
     * 在锁内校验乐观锁、运行状态、账号与去重种数上限，全部通过后原子写盘。
     */
    fun importBatch(
        source: CraftImportSource,
        selected: List<CraftEntry>,
        replace: Boolean,
        currentAccountId: String?,
        isRunning: Boolean,
    ): CraftImportResult = synchronized(ioLock) {
        val currentQueue = loadQueue()
        val evaluated = importCrafts(
            source = source,
            selected = selected,
            replace = replace,
            currentAccountId = currentAccountId,
            isRunning = isRunning,
            currentQueue = currentQueue,
            maxDistinct = maxDistinct,
        )
        if (!evaluated.applied) return@synchronized evaluated

        val writeRes = saveQueue(evaluated.queue)
        if (!writeRes.ok) {
            return@synchronized CraftImportResult(
                applied = false,
                queue = currentQueue,
                rejectReason = CraftImportRejectReason.STORAGE_WRITE_FAILED,
                writeResult = writeRes,
            )
        }
        evaluated.copy(writeResult = writeRes)
    }

    /** 制作过程中扣减已完成件数：仅更新制作队列，绝不影响任何已保存预设。 */
    fun applyCrafted(itemId: String, made: Int): Pair<List<CraftEntry>, AtomicWriteResult> = synchronized(ioLock) {
        val current = loadQueue()
        val next = takeCrafted(current, itemId, made)
        val writeRes = saveQueue(next)
        (if (writeRes.ok) next else current) to writeRes
    }

    /** 调整队列中单条家具件数：仅更新制作队列，绝不影响任何已保存预设。 */
    fun setEntryCount(itemId: String, count: Int): Pair<List<CraftEntry>, AtomicWriteResult> = synchronized(ioLock) {
        val current = loadQueue()
        val next = setCraftCount(current, itemId, count)
        val writeRes = saveQueue(next)
        (if (writeRes.ok) next else current) to writeRes
    }

    /** 显式清空制作队列并解除队列双损坏写保护。 */
    fun clearQueue(): AtomicWriteResult = synchronized(ioLock) {
        queueProbed = true
        val res = queueGuard.clearAndUnblockResult(CraftQueueSnapshot(entries = emptyList()))
        toWriteResult(res, queueFile, blocked = false, lastError = queueGuard.lastStorageError.value)
    }

    /** 显式清空全部设备级制作预设并解除预设双损坏写保护。 */
    fun clearPresets(): AtomicWriteResult = synchronized(ioLock) {
        presetsProbed = true
        val res = presetsGuard.clearAndUnblockResult(CraftPresetsSnapshot(presets = emptyMap()))
        toWriteResult(res, presetsFile, blocked = false, lastError = presetsGuard.lastStorageError.value)
    }

    /** 显式清空制作队列与预设并解除双损坏写保护。 */
    fun clear(): AtomicWriteResult = clearAndUnblock()

    fun clearAndUnblock(): AtomicWriteResult = synchronized(ioLock) {
        val queueRes = clearQueue()
        val presetsRes = clearPresets()
        if (!queueRes.ok) queueRes else presetsRes
    }

    /** 读取本机全部制作预设，返回防御性不可变副本，防止外部持有并污染原件。 */
    fun loadPresets(): Map<String, List<CraftEntry>> = synchronized(ioLock) {
        presetsProbed = true
        val loaded = presetsGuard.load() ?: return@synchronized emptyMap()
        sanitizePresetsMap(loaded.presets)
    }

    fun getPreset(name: String): List<CraftEntry>? = loadPresets()[name.trim()]?.toList()

    /** 从设备级预设构建导入预览快照（`accountId = null`，跨账号可载入，队列快照独立冻结）。 */
    fun preparePresetImport(name: String): CraftImportSource? = synchronized(ioLock) {
        val key = name.trim()
        val preset = loadPresets()[key] ?: return@synchronized null
        CraftImportSource(
            seen = loadQueue().toList(),
            entries = preset.toList(),
            accountId = null,
            missing = null,
        )
    }

    /**
     * 带乐观并发校验的设备级预设编辑：
     * - `before == null, next != null`：新建预设（同名已存在则返回 [PresetEditStatus.CHANGED]）；
     * - `before != null, next != null`：更新预设（原预设已变动则返回 [PresetEditStatus.CHANGED]）；
     * - `before != null, next == null`：删除预设（原预设已变动则返回 [PresetEditStatus.CHANGED]）。
     */
    fun editPreset(
        name: String,
        before: List<CraftEntry>?,
        next: List<CraftEntry>?,
    ): PresetEditResult = synchronized(ioLock) {
        val key = name.trim()
        val currentPresets = loadPresets()
        if (key.isEmpty()) {
            return@synchronized PresetEditResult(PresetEditStatus.INVALID, currentPresets)
        }
        val existing = currentPresets[key]
        val matchesBefore = when {
            existing != null && before != null -> sameCrafts(existing, before)
            else -> existing == null && before == null
        }
        if (!matchesBefore) {
            return@synchronized PresetEditResult(PresetEditStatus.CHANGED, currentPresets)
        }

        val updated = LinkedHashMap<String, List<CraftEntry>>(currentPresets.size + 1)
        for ((presetKey, entries) in currentPresets) {
            updated[presetKey] = entries.toList()
        }
        if (next != null) {
            val cleaned = cleanBatchPreservingOrder(next)
            if (cleaned.isEmpty() || !fitsCraftQueue(emptyList(), cleaned, maxDistinct)) {
                return@synchronized PresetEditResult(PresetEditStatus.INVALID, currentPresets)
            }
            updated[key] = cleaned
        } else {
            updated.remove(key)
        }

        val saveRes = presetsGuard.saveResult(CraftPresetsSnapshot(presets = updated))
        val writeRes = toWriteResult(saveRes, presetsFile, presetsGuard.isPersistBlocked, presetsGuard.lastStorageError.value)
        if (!writeRes.ok) {
            return@synchronized PresetEditResult(PresetEditStatus.FAILED, currentPresets, writeRes)
        }
        PresetEditResult(PresetEditStatus.SAVED, updated, writeRes)
    }

    private fun toWriteResult(
        result: Result<Unit>,
        targetFile: File,
        blocked: Boolean,
        lastError: StorageErrorInfo?,
    ): AtomicWriteResult {
        if (result.isSuccess) {
            return AtomicWriteResult(
                ok = true,
                primaryFile = targetFile,
                backupFile = AtomicFileStore.backupFileFor(targetFile),
                bytesWritten = targetFile.length().coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
            )
        }
        val cause = result.exceptionOrNull()
        val errorCode = if (blocked) {
            StorageErrorCode.DUAL_CORRUPTION
        } else {
            lastError?.errorCode ?: StorageErrorCode.IO_WRITE_FAILED
        }
        return AtomicWriteResult(
            ok = false,
            primaryFile = targetFile,
            backupFile = AtomicFileStore.backupFileFor(targetFile),
            errorCode = errorCode,
            errorMessage = cause?.message ?: lastError?.message,
            cause = cause,
        )
    }

    private fun decodeQueue(raw: String): CraftQueueSnapshot {
        val decoded = AppJson.Lenient.decodeFromString<CraftQueueSnapshot>(raw)
        if (decoded.schemaVersion != CraftQueueSnapshot.SCHEMA_VERSION) {
            error("Unsupported craft queue schemaVersion=${decoded.schemaVersion}")
        }
        return decoded
    }

    private fun decodePresets(raw: String): CraftPresetsSnapshot {
        val decoded = AppJson.Lenient.decodeFromString<CraftPresetsSnapshot>(raw)
        if (decoded.schemaVersion != CraftPresetsSnapshot.SCHEMA_VERSION) {
            error("Unsupported craft presets schemaVersion=${decoded.schemaVersion}")
        }
        return decoded
    }

    private fun sanitizePresetsMap(raw: Map<String, List<CraftEntry>>): Map<String, List<CraftEntry>> {
        val cleaned = LinkedHashMap<String, List<CraftEntry>>(raw.size)
        for ((name, entries) in raw) {
            val trimmed = name.trim()
            if (trimmed.isEmpty()) continue
            val sanitized = sanitizeCraftQueue(entries, maxDistinct)
            if (sanitized.isNotEmpty()) {
                cleaned[trimmed] = sanitized
            }
        }
        return cleaned
    }

    companion object {
        const val DIR_NAME = "living_craft"
        const val QUEUE_FILE_NAME = "craft_queue.json"
        const val PRESETS_FILE_NAME = "craft_presets.json"
        const val DEFAULT_MAX_CRAFT_KINDS = 30
        const val MAX_CRAFT_COUNT = 999

        fun clampCraftCount(count: Int): Int = count.coerceIn(1, MAX_CRAFT_COUNT)

        /** 清洗队列：仅保留每类首次出现项、件数钳制到 `1..999`、并按 [maxDistinct] 限长。 */
        fun sanitizeCraftQueue(
            entries: List<CraftEntry>,
            maxDistinct: Int = DEFAULT_MAX_CRAFT_KINDS,
        ): List<CraftEntry> {
            if (maxDistinct <= 0) return emptyList()
            val cleaned = cleanBatchPreservingOrder(entries)
            return if (cleaned.size <= maxDistinct) cleaned else cleaned.subList(0, maxDistinct).toList()
        }

        private fun cleanBatchPreservingOrder(entries: List<CraftEntry>): List<CraftEntry> {
            val seenIds = HashSet<String>(entries.size)
            val result = ArrayList<CraftEntry>(entries.size)
            for (entry in entries) {
                val id = entry.id.trim()
                if (id.isEmpty() || !seenIds.add(id)) continue
                result.add(CraftEntry(id = id, count = clampCraftCount(entry.count)))
            }
            return result
        }

        /** 严格比较两份队列的顺序、品种与件数是否完全一致。 */
        fun sameCrafts(one: List<CraftEntry>, other: List<CraftEntry>): Boolean =
            one.size == other.size && one.indices.all { idx ->
                one[idx].id == other[idx].id && one[idx].count == other[idx].count
            }

        /**
         * 合并策略：保留 [existing] 原有顺序；重复品种取 `max(existingQty, newQty)`；新品种按顺序追加在末尾。
         */
        fun atLeastCrafts(
            existing: List<CraftEntry>,
            wanted: List<CraftEntry>,
            maxDistinct: Int = DEFAULT_MAX_CRAFT_KINDS,
        ): List<CraftEntry> {
            val counts = LinkedHashMap<String, Int>(existing.size + wanted.size)
            for (entry in existing) {
                val id = entry.id.trim()
                if (id.isNotEmpty() && id !in counts) {
                    counts[id] = clampCraftCount(entry.count)
                }
            }
            for (entry in wanted) {
                val id = entry.id.trim()
                if (id.isEmpty()) continue
                val target = clampCraftCount(entry.count)
                val prev = counts[id]
                if (prev == null || target > prev) {
                    counts[id] = target
                }
            }
            val merged = counts.entries.map { (id, count) -> CraftEntry(id = id, count = count) }
            return sanitizeCraftQueue(merged, maxDistinct)
        }

        fun setCraftCount(entries: List<CraftEntry>, id: String, count: Int): List<CraftEntry> {
            val clamped = clampCraftCount(count)
            return entries.map { entry -> if (entry.id == id) entry.copy(count = clamped) else entry }
        }

        fun moveCraft(entries: List<CraftEntry>, id: String, offset: Int): List<CraftEntry> {
            val from = entries.indexOfFirst { it.id == id }
            val to = from + offset
            if (from < 0 || to < 0 || to >= entries.size || from == to) return entries.toList()
            val next = entries.toMutableList()
            val moved = next.removeAt(from)
            next.add(to, moved)
            return next
        }

        /** 从队列扣减已完成件数，归零或超出则移出队列。 */
        fun takeCrafted(entries: List<CraftEntry>, id: String, made: Int): List<CraftEntry> {
            if (made <= 0) return entries.toList()
            return entries.mapNotNull { entry ->
                if (entry.id != id) {
                    entry
                } else {
                    val left = entry.count - made
                    if (left > 0) entry.copy(count = left) else null
                }
            }
        }

        /** 提取愿望单中可手工制作的家具列表（包含已在队列中的条目，由导入确认时决定合并或替换）。 */
        fun craftWishes(catalog: LivingCatalog, wishes: Map<String, WishItem>): List<CraftEntry> =
            WishlistStore.groupWishes(catalog, wishes).craft.map { CraftEntry(id = it.id, count = it.count) }

        /**
         * 从原始愿望件数中一次性扣除背包内已确认的同款成品。
         * 不确定、过期或缺失记录均不扣减；已满足（缺口为 0）的条目从扣库存列表中移出。
         */
        fun missingCrafts(
            entries: List<CraftEntry>,
            backpack: FinishedInventory?,
        ): List<CraftEntry> {
            val cleaned = cleanBatchPreservingOrder(entries)
            if (backpack == null) return cleaned
            return cleaned.mapNotNull { entry ->
                val need = WishlistStore.livingShortfall(backpack, entry.id, entry.count) ?: entry.count
                if (need > 0) CraftEntry(id = entry.id, count = need) else null
            }
        }

        /**
         * 准备愿望单批量导入快照：
         * - 冻结 `seen = currentQueue` 副本；
         * - 仅在账号匹配的背包上一次性计算 `missing = missingCrafts(entries, backpack)`（结果与全量一致时置 `null`）；
         * - 后续用户在弹窗中手动编辑件数或切换扣库存，绝不会在手改值上二次扣减库存。
         */
        fun prepareWishImport(
            accountId: String,
            currentQueue: List<CraftEntry>,
            entries: List<CraftEntry>,
            backpack: FinishedInventory?,
        ): CraftImportSource {
            val frozenSeen = currentQueue.toList()
            val frozenEntries = cleanBatchPreservingOrder(entries)
            val matchedBackpack = backpack?.takeIf { it.accountId == accountId }
            val computedMissing = if (matchedBackpack != null) {
                missingCrafts(frozenEntries, matchedBackpack)
            } else {
                frozenEntries
            }
            return CraftImportSource(
                seen = frozenSeen,
                entries = frozenEntries,
                accountId = accountId,
                missing = if (sameCrafts(frozenEntries, computedMissing)) null else computedMissing,
            )
        }

        /** 校验合并后的去重品种数是否不超过 [maxDistinct]，超限时整批拒绝而不做静默截断。 */
        fun fitsCraftQueue(
            existing: List<CraftEntry>,
            batch: List<CraftEntry>,
            maxDistinct: Int = DEFAULT_MAX_CRAFT_KINDS,
        ): Boolean {
            if (maxDistinct <= 0) return false
            val distinctIds = HashSet<String>(existing.size + batch.size)
            for (entry in existing) {
                val id = entry.id.trim()
                if (id.isNotEmpty()) distinctIds.add(id)
            }
            for (entry in batch) {
                val id = entry.id.trim()
                if (id.isNotEmpty()) distinctIds.add(id)
            }
            return distinctIds.size <= maxDistinct
        }

        /**
         * 执行导入校验与队列计算：
         * 1. 运行中（`isRunning == true`）拒绝；
         * 2. 愿望单导入且账号已切换（`source.accountId != currentAccountId`）拒绝；
         * 3. 选中项为空拒绝；
         * 4. 乐观锁校验（`source.seen == currentQueue`）不通过拒绝，防止覆盖并发修改；
         * 5. 容量校验 [fitsCraftQueue] 不通过整批拒绝，严禁静默截断；
         * 6. 合并模式保留原顺序并对重复品种取较大件数；替换模式仅保留本次选中项。
         */
        fun importCrafts(
            source: CraftImportSource,
            selected: List<CraftEntry>,
            replace: Boolean,
            currentAccountId: String?,
            isRunning: Boolean,
            currentQueue: List<CraftEntry>,
            maxDistinct: Int = DEFAULT_MAX_CRAFT_KINDS,
        ): CraftImportResult {
            val snapshot = currentQueue.toList()
            if (isRunning) {
                return CraftImportResult(
                    applied = false,
                    queue = snapshot,
                    rejectReason = CraftImportRejectReason.RUNNING,
                )
            }
            if (source.accountId != null && source.accountId != currentAccountId) {
                return CraftImportResult(
                    applied = false,
                    queue = snapshot,
                    rejectReason = CraftImportRejectReason.ACCOUNT_MISMATCH,
                )
            }
            val cleanedSelected = cleanBatchPreservingOrder(selected)
            if (cleanedSelected.isEmpty()) {
                return CraftImportResult(
                    applied = false,
                    queue = snapshot,
                    rejectReason = CraftImportRejectReason.EMPTY_SELECTION,
                )
            }
            if (!sameCrafts(source.seen, snapshot)) {
                return CraftImportResult(
                    applied = false,
                    queue = snapshot,
                    rejectReason = CraftImportRejectReason.CONCURRENT_QUEUE_CHANGE,
                )
            }
            val baseForCapacity = if (replace) emptyList() else snapshot
            if (!fitsCraftQueue(baseForCapacity, cleanedSelected, maxDistinct)) {
                return CraftImportResult(
                    applied = false,
                    queue = snapshot,
                    rejectReason = CraftImportRejectReason.EXCEEDS_MAX_DISTINCT,
                )
            }
            val nextQueue = if (replace) {
                cleanedSelected
            } else {
                atLeastCrafts(snapshot, cleanedSelected, maxDistinct)
            }
            return CraftImportResult(
                applied = true,
                queue = nextQueue,
                rejectReason = null,
            )
        }
    }
}
