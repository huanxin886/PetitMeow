package com.aliothmoon.maafw.ui.neighbor

import android.content.Context
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.neighbor.NeighborGiftCatalog
import com.aliothmoon.maafw.neighbor.NeighborPreferenceStore
import com.aliothmoon.maafw.neighbor.PlanObjective
import com.aliothmoon.maafw.neighbor.metByRecord
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicWriteResult
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 单日对单名友邻的已送礼记录。 */
@Serializable
data class SentNeighborGiftRecord(
    val giftName: String? = null,
    val timestampMs: Long = 0L,
)

/**
 * 单账号真实 10 位友邻的目录状态（结识覆盖、入住标记、当日已送、衣橱普通款拥有态及推荐设置）。
 *
 * 对齐 PR #1902：
 * - [manualUnmetIds] 允许取消由入住/喜好解锁自动推导的「已结识」态，同时完整保留 [settledByNeighbor] 与已解锁偏好；
 * - 重新标记为已结识时立即恢复原有入住与喜好记录。
 */
data class AccountNeighborDirectoryState(
    val accountId: String,
    val manualMetIds: Set<String> = emptySet(),
    val manualUnmetIds: Set<String> = emptySet(),
    val settledByNeighbor: Map<String, Boolean> = emptyMap(),
    val sentByDay: Map<String, Map<String, SentNeighborGiftRecord>> = emptyMap(),
    val ownedClothingIds: Set<Long> = emptySet(),
    val planObjective: PlanObjective = PlanObjective.COST,
    val giveLast: Boolean = false,
    val updatedAtMs: Long = 0L,
) {
    /** 计算当前生效的「已结识」集合：`((manualMet ∪ autoMet) - manualUnmet)`。 */
    fun effectiveMetIds(
        foundByNeighbor: Map<String, Map<GiftReaction, Map<String, Boolean>>>,
    ): Set<String> {
        val autoMet = metByRecord(foundByNeighbor, settledByNeighbor)
        val result = LinkedHashSet<String>(manualMetIds.size + autoMet.size)
        result.addAll(manualMetIds)
        result.addAll(autoMet)
        result.removeAll(manualUnmetIds)
        return result
    }

    fun isEffectivelyMet(
        neighborId: String,
        foundByNeighbor: Map<String, Map<GiftReaction, Map<String, Boolean>>>,
    ): Boolean {
        if (neighborId in manualUnmetIds) return false
        if (neighborId in manualMetIds) return true
        return neighborId in metByRecord(foundByNeighbor, settledByNeighbor)
    }

    fun isSettled(neighborId: String): Boolean = settledByNeighbor[neighborId] == true

    fun sentRecordFor(dayKey: String, neighborId: String): SentNeighborGiftRecord? =
        sentByDay[dayKey]?.get(neighborId)
}

/** 结识态撤销条目，记录单个友邻操作前的手动结识与手动取消标记。 */
data class NeighborMetUndoEntry(
    val neighborId: String,
    val wasManualMet: Boolean,
    val wasManualUnmet: Boolean,
)

/**
 * 单项或批量切换友邻结识态后的撤销句柄（PR #1902）。
 * 即使切换账号后再撤销，也只恢复原账号中受影响友邻先前的手动选择或自动推导态。
 */
data class NeighborMetUndoHandle(
    val accountId: String,
    val entries: List<NeighborMetUndoEntry>,
)

data class NeighborMetMutationResult(
    val state: AccountNeighborDirectoryState,
    val undoHandle: NeighborMetUndoHandle?,
    val writeResult: AtomicWriteResult,
)

@Serializable
private data class AccountNeighborDirectoryFile(
    val schemaVersion: Int = SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val manualMetIds: List<String> = emptyList(),
    val manualUnmetIds: List<String> = emptyList(),
    val settledByNeighbor: Map<String, Boolean> = emptyMap(),
    val sentByDay: Map<String, Map<String, SentNeighborGiftRecord>> = emptyMap(),
    val ownedClothingIds: List<Long> = emptyList(),
    val planObjective: String = PlanObjective.COST.name,
    val giveLast: Boolean = false,
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

/**
 * 按账号隔离持久化真实 10 位友邻的结识态（#1902）、入住态、每日送礼记录与衣橱服饰准备态。
 * 供独立友邻图鉴页与每日清单共享同一数据源，确保点头像切换结识后每日清单即时同步。
 */
class NeighborDirectoryStore(
    private val rootDir: File? = null,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(File(context.applicationContext.filesDir, DIR_NAME))

    private val ioLock = Any()
    private val states = LinkedHashMap<String, AccountNeighborDirectoryState>()
    private val loadedAccounts = HashSet<String>()
    private val guards = LinkedHashMap<String, GuardedJsonStore<AccountNeighborDirectoryFile>>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    private val _revision = MutableStateFlow(0L)
    val revision: StateFlow<Long> = _revision.asStateFlow()

    fun load(accountId: String): AccountNeighborDirectoryState {
        val clean = normalizeAccountId(accountId)
        return synchronized(ioLock) { loadLocked(clean) }
    }

    /**
     * 单项切换友邻结识态（PR #1902）：
     * - 当前有效已结识 → 写入 [AccountNeighborDirectoryState.manualUnmetIds] 并移除手动结识，不删入住/喜好记录；
     * - 当前未结识 → 移除取消标记并写入 [AccountNeighborDirectoryState.manualMetIds]，原有入住与喜好立即恢复。
     */
    fun toggleMet(
        accountId: String,
        neighborId: String,
        currentlyMet: Boolean,
    ): NeighborMetMutationResult = batchSetMet(
        accountId = accountId,
        neighborIds = listOf(neighborId),
        met = !currentlyMet,
    )

    /** 批量标记或取消标记友邻结识态，返回跨账号安全撤销句柄。 */
    fun batchSetMet(
        accountId: String,
        neighborIds: Collection<String>,
        met: Boolean,
    ): NeighborMetMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanIds = neighborIds.map { it.trim() }.filter { it.isNotEmpty() }.distinct()
        if (cleanIds.isEmpty()) {
            return NeighborMetMutationResult(
                state = load(cleanAccount),
                undoHandle = null,
                writeResult = okNoOpResult(cleanAccount),
            )
        }
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val undoEntries = cleanIds.map { id ->
                NeighborMetUndoEntry(
                    neighborId = id,
                    wasManualMet = id in current.manualMetIds,
                    wasManualUnmet = id in current.manualUnmetIds,
                )
            }
            val nextMet = LinkedHashSet(current.manualMetIds)
            val nextUnmet = LinkedHashSet(current.manualUnmetIds)
            for (id in cleanIds) {
                if (met) {
                    nextUnmet.remove(id)
                    nextMet.add(id)
                } else {
                    nextMet.remove(id)
                    nextUnmet.add(id)
                }
            }
            val next = current.copy(manualMetIds = nextMet, manualUnmetIds = nextUnmet)
            val (finalState, writeRes) = commitLocked(cleanAccount, current, next)
            NeighborMetMutationResult(
                state = finalState,
                undoHandle = if (writeRes.ok) NeighborMetUndoHandle(cleanAccount, undoEntries) else null,
                writeResult = writeRes,
            )
        }
    }

    /** 撤销单项或批量结识切换，仅还原句柄所属账号中对应友邻之前的手动标记。 */
    fun undoMet(handle: NeighborMetUndoHandle): Boolean {
        if (handle.entries.isEmpty()) return false
        val cleanAccount = normalizeAccountId(handle.accountId)
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val nextMet = LinkedHashSet(current.manualMetIds)
            val nextUnmet = LinkedHashSet(current.manualUnmetIds)
            for (entry in handle.entries) {
                if (entry.wasManualMet) nextMet.add(entry.neighborId) else nextMet.remove(entry.neighborId)
                if (entry.wasManualUnmet) nextUnmet.add(entry.neighborId) else nextUnmet.remove(entry.neighborId)
            }
            val next = current.copy(manualMetIds = nextMet, manualUnmetIds = nextUnmet)
            val (_, writeRes) = commitLocked(cleanAccount, current, next)
            writeRes.ok
        }
    }

    /** 设置友邻入住状态；标记入住时自动清除未结识覆盖并置为已结识。 */
    fun setSettled(
        accountId: String,
        neighborId: String,
        settled: Boolean,
    ): AtomicWriteResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanId = neighborId.trim()
        if (cleanId.isEmpty()) return okNoOpResult(cleanAccount)
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val nextSettled = LinkedHashMap(current.settledByNeighbor)
            nextSettled[cleanId] = settled
            val nextMet = LinkedHashSet(current.manualMetIds)
            val nextUnmet = LinkedHashSet(current.manualUnmetIds)
            if (settled) {
                nextUnmet.remove(cleanId)
                nextMet.add(cleanId)
            }
            val next = current.copy(
                manualMetIds = nextMet,
                manualUnmetIds = nextUnmet,
                settledByNeighbor = nextSettled,
            )
            commitLocked(cleanAccount, current, next).second
        }
    }

    /** 记录当日已送礼（保留最近 [MAX_SENT_DAYS] 天日切桶）。 */
    fun markSent(
        accountId: String,
        dayKey: String,
        neighborId: String,
        giftName: String?,
    ): AtomicWriteResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanDay = dayKey.trim()
        val cleanId = neighborId.trim()
        if (cleanDay.isEmpty() || cleanId.isEmpty()) return okNoOpResult(cleanAccount)
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val nextByDay = LinkedHashMap<String, Map<String, SentNeighborGiftRecord>>(current.sentByDay)
            val dayMap = LinkedHashMap(nextByDay[cleanDay].orEmpty())
            dayMap[cleanId] = SentNeighborGiftRecord(giftName = giftName?.takeIf { it.isNotBlank() }, timestampMs = clock())
            nextByDay[cleanDay] = dayMap
            val pruned = pruneSentDays(nextByDay)
            commitLocked(cleanAccount, current, current.copy(sentByDay = pruned)).second
        }
    }

    /** 撤销当日已送礼记录。 */
    fun undoSent(
        accountId: String,
        dayKey: String,
        neighborId: String,
    ): AtomicWriteResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanDay = dayKey.trim()
        val cleanId = neighborId.trim()
        if (cleanDay.isEmpty() || cleanId.isEmpty()) return okNoOpResult(cleanAccount)
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val existingDay = current.sentByDay[cleanDay] ?: return@synchronized okNoOpResult(cleanAccount)
            if (cleanId !in existingDay) return@synchronized okNoOpResult(cleanAccount)
            val nextByDay = LinkedHashMap<String, Map<String, SentNeighborGiftRecord>>(current.sentByDay)
            val dayMap = LinkedHashMap(existingDay)
            dayMap.remove(cleanId)
            if (dayMap.isEmpty()) nextByDay.remove(cleanDay) else nextByDay[cleanDay] = dayMap
            commitLocked(cleanAccount, current, current.copy(sentByDay = nextByDay)).second
        }
    }

    /** 切换衣橱普通款服饰拥有状态（用于「为以后准备的友邻服饰」清单）。 */
    fun toggleOwnedClothing(accountId: String, itemId: Long): AtomicWriteResult {
        val cleanAccount = normalizeAccountId(accountId)
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val nextOwned = LinkedHashSet(current.ownedClothingIds)
            if (!nextOwned.remove(itemId)) {
                nextOwned.add(itemId)
            }
            commitLocked(cleanAccount, current, current.copy(ownedClothingIds = nextOwned)).second
        }
    }

    /** 更新礼物推荐目标与「送出最后一件」偏好。 */
    fun setPlanOptions(
        accountId: String,
        objective: PlanObjective,
        giveLast: Boolean,
    ): AtomicWriteResult {
        val cleanAccount = normalizeAccountId(accountId)
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val next = current.copy(planObjective = objective, giveLast = giveLast)
            commitLocked(cleanAccount, current, next).second
        }
    }

    private fun commitLocked(
        cleanAccount: String,
        current: AccountNeighborDirectoryState,
        candidate: AccountNeighborDirectoryState,
    ): Pair<AccountNeighborDirectoryState, AtomicWriteResult> {
        if (candidate == current) {
            return current to okNoOpResult(cleanAccount)
        }
        val now = clock()
        val updated = candidate.copy(updatedAtMs = now)
        if (rootDir == null) {
            states[cleanAccount] = updated
            _revision.value += 1L
            return updated to okNoOpResult(cleanAccount)
        }
        val guard = guardForAccountLocked(cleanAccount)
        val target = accountFileFor(rootDir, cleanAccount)
        val payload = AccountNeighborDirectoryFile(
            schemaVersion = AccountNeighborDirectoryFile.SCHEMA_VERSION,
            updatedAtMs = now,
            manualMetIds = updated.manualMetIds.toList(),
            manualUnmetIds = updated.manualUnmetIds.toList(),
            settledByNeighbor = updated.settledByNeighbor,
            sentByDay = updated.sentByDay,
            ownedClothingIds = updated.ownedClothingIds.toList(),
            planObjective = updated.planObjective.name,
            giveLast = updated.giveLast,
        )
        val rawResult = guard.saveResult(payload, nowMs = now)
        val writeRes = if (rawResult.isSuccess) {
            AtomicWriteResult(
                ok = true,
                primaryFile = target,
                backupFile = AtomicFileStore.backupFileFor(target),
                bytesWritten = target.length().coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
            )
        } else {
            val cause = rawResult.exceptionOrNull()
            val errorInfo = guard.lastStorageError.value
            val errorCode = if (guard.isPersistBlocked) {
                StorageErrorCode.DUAL_CORRUPTION
            } else {
                errorInfo?.errorCode ?: StorageErrorCode.IO_WRITE_FAILED
            }
            AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = AtomicFileStore.backupFileFor(target),
                errorCode = errorCode,
                errorMessage = cause?.message ?: errorInfo?.message,
                cause = cause,
            )
        }
        if (writeRes.ok) {
            states[cleanAccount] = updated
            _revision.value += 1L
            return updated to writeRes
        }
        return current to writeRes
    }

    private fun loadLocked(cleanAccount: String): AccountNeighborDirectoryState {
        if (cleanAccount in loadedAccounts) {
            return states[cleanAccount] ?: AccountNeighborDirectoryState(accountId = cleanAccount)
        }
        loadedAccounts.add(cleanAccount)
        if (rootDir == null) {
            return states.getOrPut(cleanAccount) { AccountNeighborDirectoryState(accountId = cleanAccount) }
        }
        val guard = guardForAccountLocked(cleanAccount)
        val parsed = guard.load(nowMs = clock())
        val state = if (parsed == null) {
            AccountNeighborDirectoryState(accountId = cleanAccount)
        } else {
            val objective = runCatching { PlanObjective.valueOf(parsed.planObjective) }
                .getOrDefault(PlanObjective.COST)
            AccountNeighborDirectoryState(
                accountId = cleanAccount,
                manualMetIds = parsed.manualMetIds.map { it.trim() }.filter { it.isNotEmpty() }.toCollection(LinkedHashSet()),
                manualUnmetIds = parsed.manualUnmetIds.map { it.trim() }.filter { it.isNotEmpty() }.toCollection(LinkedHashSet()),
                settledByNeighbor = parsed.settledByNeighbor.filterKeys { it.isNotBlank() },
                sentByDay = pruneSentDays(parsed.sentByDay),
                ownedClothingIds = parsed.ownedClothingIds.toCollection(LinkedHashSet()),
                planObjective = objective,
                giveLast = parsed.giveLast,
                updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
            )
        }
        states[cleanAccount] = state
        return state
    }

    private fun pruneSentDays(
        raw: Map<String, Map<String, SentNeighborGiftRecord>>,
    ): Map<String, Map<String, SentNeighborGiftRecord>> {
        if (raw.size <= MAX_SENT_DAYS) return raw
        val keptKeys = raw.keys.sortedDescending().take(MAX_SENT_DAYS).toHashSet()
        val result = LinkedHashMap<String, Map<String, SentNeighborGiftRecord>>(keptKeys.size)
        for ((k, v) in raw) {
            if (k in keptKeys && v.isNotEmpty()) {
                result[k] = v
            }
        }
        return result
    }

    private fun guardForAccountLocked(cleanAccount: String): GuardedJsonStore<AccountNeighborDirectoryFile> =
        guards.getOrPut(cleanAccount) {
            val file = accountFileFor(requireNotNull(rootDir), cleanAccount)
            GuardedJsonStore(
                storeName = STORE_NAME,
                fileProvider = { file },
                decoder = { raw ->
                    val parsed = storeJson.decodeFromString<AccountNeighborDirectoryFile>(raw)
                    require(parsed.schemaVersion > 0) {
                        "Invalid neighbor directory schemaVersion=${parsed.schemaVersion}"
                    }
                    parsed
                },
                encoder = { payload -> storeJson.encodeToString(payload) },
                clock = clock,
                sharedErrorFlow = _lastStorageError,
                onWarn = { err, msg -> Timber.w(err, "%s", msg) },
                onError = { err, msg -> Timber.e(err, "%s", msg) },
            )
        }

    private fun okNoOpResult(cleanAccount: String): AtomicWriteResult = AtomicWriteResult(
        ok = true,
        primaryFile = rootDir?.let { accountFileFor(it, cleanAccount) } ?: File("in_memory_neighbor_dir.json"),
    )

    companion object {
        const val DIR_NAME = "neighbor_directory"
        private const val STORE_NAME = "NeighborDirectoryStore"
        private const val MAX_SENT_DAYS = 14
        private val storeJson = AppJson.DefaultEncoded
        private val SAFE_ACCOUNT_REGEX = Regex("^[A-Za-z0-9._:-]+$")
        private val HASHED_ACCOUNT_KEY_REGEX = Regex("^acct_[0-9a-f]{16}$")

        private fun normalizeAccountId(raw: String): String {
            val trimmed = raw.trim()
            require(trimmed.isNotEmpty()) { "accountId must not be blank" }
            require(
                SAFE_ACCOUNT_REGEX.matches(trimmed) &&
                    !trimmed.contains("..") &&
                    !trimmed.startsWith("."),
            ) { "Invalid accountId" }
            return trimmed
        }

        internal fun accountFileFor(root: File, cleanAccountId: String): File {
            if (cleanAccountId == "default") {
                return File(root, "default.json")
            }
            if (HASHED_ACCOUNT_KEY_REGEX.matches(cleanAccountId)) {
                return File(File(root, "accounts"), "$cleanAccountId.json")
            }
            val hash32 = sha256ShortHex(cleanAccountId, hexLength = 32)
            return File(File(root, "accounts"), "ndir_$hash32.json")
        }
    }
}

/**
 * 进程级共享的友邻图鉴运行时仓库提供器，确保独立友邻图鉴页与每日清单共享同一组账号目录、偏好库与真实 10 人目录缓存。
 */
object NeighborDirectoryRuntime {
    private const val PREF_DIR_NAME = "neighbor_preferences"
    private val lock = Any()

    @Volatile
    private var sharedDirectoryStore: NeighborDirectoryStore? = null

    @Volatile
    private var sharedPreferenceStore: NeighborPreferenceStore? = null

    @Volatile
    private var cachedCatalog: NeighborGiftCatalog? = null

    fun directoryStore(context: Context): NeighborDirectoryStore {
        sharedDirectoryStore?.let { return it }
        return synchronized(lock) {
            sharedDirectoryStore ?: NeighborDirectoryStore(context.applicationContext).also {
                sharedDirectoryStore = it
            }
        }
    }

    fun preferenceStore(context: Context): NeighborPreferenceStore {
        sharedPreferenceStore?.let { return it }
        return synchronized(lock) {
            sharedPreferenceStore ?: NeighborPreferenceStore(
                storageDir = File(context.applicationContext.filesDir, PREF_DIR_NAME),
            ).also { sharedPreferenceStore = it }
        }
    }

    fun cachedCatalogOrNull(): NeighborGiftCatalog? = cachedCatalog

    /** 在 IO 线程加载并缓存完整真实 10 人友邻目录（含家具、服饰、BWIKI 礼物标签及花色推测）。 */
    fun loadCatalogFromAssets(context: Context): NeighborGiftCatalog {
        cachedCatalog?.let { return it }
        val appContext = context.applicationContext ?: context
        val loaded = synchronized(lock) {
            cachedCatalog?.let { return@synchronized it }
            val assets = appContext.assets
            fun readAsset(path: String): String =
                assets.open(path).bufferedReader(Charsets.UTF_8).use { it.readText() }
            fun readOptional(path: String): String? = runCatching { readAsset(path) }.getOrNull()
            val flowerColors = readOptional("data/flower_details.json")
                ?.let { runCatching { NeighborGiftCatalog.parseFlowerColors(it) }.getOrDefault(emptyMap()) }
                .orEmpty()
            NeighborGiftCatalog.fromJson(
                neighborsJson = readAsset(com.aliothmoon.maafw.neighbor.NEIGHBORS_ASSET_PATH),
                giftTagsJson = readAsset(com.aliothmoon.maafw.neighbor.NEIGHBOR_GIFT_TAGS_ASSET_PATH),
                furnitureJson = readOptional(com.aliothmoon.maafw.neighbor.FURNITURE_ASSET_PATH),
                clothingJson = readOptional(com.aliothmoon.maafw.neighbor.CLOTHING_ASSET_PATH),
                flowerColorsByName = flowerColors,
            ).also { cachedCatalog = it }
        }
        return loaded
    }
}
