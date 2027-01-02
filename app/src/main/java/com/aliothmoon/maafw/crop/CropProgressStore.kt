package com.aliothmoon.maafw.crop

import android.content.Context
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

/** 单账号农作物图鉴收集进度、种植等级（1–12）与果王保底计数（0–4）的只读快照。 */
data class AccountCropProgress(
    val accountId: String,
    val ownedFruitIds: Set<Int> = emptySet(),
    val plantingLevel: Int = DEFAULT_PLANTING_LEVEL,
    val radiantPityCount: Int = DEFAULT_RADIANT_PITY,
    val updatedAtMs: Long = 0L,
) {
    val ownedCount: Int get() = ownedFruitIds.size

    fun ownedRadiantCount(): Int = ownedFruitIds.count { it in CropCatalog.ALL_RADIANT_IDS }

    fun isFruitOwned(fruitId: Int): Boolean = fruitId in ownedFruitIds

    companion object {
        const val MIN_PLANTING_LEVEL = 1
        const val MAX_PLANTING_LEVEL = 12
        const val DEFAULT_PLANTING_LEVEL = 1
        const val MIN_RADIANT_PITY = 0
        const val MAX_RADIANT_PITY = 4
        const val DEFAULT_RADIANT_PITY = 0
    }
}

/** 农作物进度写盘结果，显式暴露持久化状态及在 `ioLock` 内原子捕获的变更前果实集合（供撤销使用）。 */
data class CropProgressMutationResult(
    val state: AccountCropProgress,
    val writeResult: AtomicWriteResult,
    val previousOwnedFruitIds: Set<Int> = state.ownedFruitIds,
)

@Serializable
private data class AccountCropProgressFile(
    val schemaVersion: Int = SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val plantingLevel: Int = AccountCropProgress.DEFAULT_PLANTING_LEVEL,
    val radiantPityCount: Int = AccountCropProgress.DEFAULT_RADIANT_PITY,
    val ownedFruitIds: List<Int> = emptyList(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

/**
 * 按账号隔离持久化农作物 153 种果实形态收集进度、1–12 级种植等级与 0–4 档焕彩保底计数。
 *
 * 设计约束：
 * - 落盘文件名与文件内容严禁包含明文 UID：`"default"` 落盘根目录 `default.json`，
 *   已脱敏的 `acct_<16-hex>` 直接落盘 `accounts/<accountId>.json`，
 *   其余标识经 SHA-256 截断 32 位落盘 `accounts/crop_<hash>.json`；
 * - 依托 [GuardedJsonStore] 保障原子替换、`.bak` 自动回滚及主备双损坏 fail-closed 写保护；
 * - 支持 `rootDir == null` 纯内存模式，便于 JVM 单测快速验证。
 */
class CropProgressStore(
    private val rootDir: File? = null,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(File(context.applicationContext.filesDir, DIR_NAME))

    private val ioLock = Any()
    private val inMemoryStates = LinkedHashMap<String, AccountCropProgress>()
    private val loadedAccounts = HashSet<String>()
    private val guardsByAccount = LinkedHashMap<String, GuardedJsonStore<AccountCropProgressFile>>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    private val _revision = MutableStateFlow(0L)
    val revision: StateFlow<Long> = _revision.asStateFlow()

    /** 任一已探测账号处于主备双损坏写保护时为 true。 */
    val isPersistBlocked: Boolean
        get() = synchronized(ioLock) { guardsByAccount.values.any { it.isPersistBlocked } }

    /** 指定账号是否处于主备双损坏写保护状态。 */
    fun isPersistBlocked(accountId: String): Boolean {
        val clean = normalizeAccountId(accountId)
        return synchronized(ioLock) {
            if (rootDir == null) false else guardForAccountLocked(clean).isPersistBlocked
        }
    }

    fun load(accountId: String): AccountCropProgress {
        val clean = normalizeAccountId(accountId)
        return synchronized(ioLock) {
            loadLocked(clean)
        }
    }

    fun isFruitOwned(accountId: String, fruitId: Int): Boolean =
        fruitId in load(accountId).ownedFruitIds

    fun toggleFruit(accountId: String, fruitId: Int): CropProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        if (fruitId !in CropCatalog.ALL_FRUIT_IDS) {
            return CropProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        return mutateLocked(cleanAccount) { current ->
            val nextOwned = LinkedHashSet(current.ownedFruitIds)
            if (!nextOwned.remove(fruitId)) {
                nextOwned.add(fruitId)
            }
            current.copy(ownedFruitIds = nextOwned)
        }
    }

    fun setFruitOwned(
        accountId: String,
        fruitId: Int,
        owned: Boolean,
    ): CropProgressMutationResult = batchSetFruits(
        accountId = accountId,
        fruitIds = listOf(fruitId),
        owned = owned,
    )

    /** 批量标记或取消某一种农作物的全部 9 种果实形态。 */
    fun setCropAllOwned(
        accountId: String,
        seedId: Int,
        owned: Boolean,
    ): CropProgressMutationResult {
        val crop = CropCatalog.bySeedId(seedId)
            ?: return CropProgressMutationResult(
                state = load(normalizeAccountId(accountId)),
                writeResult = okNoOpWriteResult(normalizeAccountId(accountId)),
            )
        return batchSetFruits(accountId = accountId, fruitIds = crop.fruitIds, owned = owned)
    }

    fun batchSetFruits(
        accountId: String,
        fruitIds: Collection<Int>,
        owned: Boolean,
    ): CropProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val validIds = fruitIds.filter { it in CropCatalog.ALL_FRUIT_IDS }
        if (validIds.isEmpty()) {
            return CropProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        return mutateLocked(cleanAccount) { current ->
            val nextOwned = LinkedHashSet(current.ownedFruitIds)
            if (owned) {
                nextOwned.addAll(validIds)
            } else {
                nextOwned.removeAll(validIds.toSet())
            }
            current.copy(ownedFruitIds = nextOwned)
        }
    }

    /** 清空指定账号已收集的全部果实形态（保留当前种植等级与焕彩保底计数）。 */
    fun clearOwnedFruits(accountId: String): CropProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        return mutateLocked(cleanAccount) { current ->
            if (current.ownedFruitIds.isEmpty()) current else current.copy(ownedFruitIds = emptySet())
        }
    }

    /** 将指定账号的已收集果实集合整体恢复为 [fruitIds]（供清空/全选后的原位撤销使用）。 */
    fun restoreOwnedFruits(
        accountId: String,
        fruitIds: Collection<Int>,
    ): CropProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val sanitized = fruitIds
            .filter { it in CropCatalog.ALL_FRUIT_IDS }
            .toCollection(LinkedHashSet())
        return mutateLocked(cleanAccount) { current ->
            current.copy(ownedFruitIds = sanitized)
        }
    }

    fun setPlantingLevel(accountId: String, level: Int): CropProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val clamped = level.coerceIn(
            AccountCropProgress.MIN_PLANTING_LEVEL,
            AccountCropProgress.MAX_PLANTING_LEVEL,
        )
        return mutateLocked(cleanAccount) { current ->
            current.copy(plantingLevel = clamped)
        }
    }

    fun setRadiantPityCount(accountId: String, pityCount: Int): CropProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val clamped = pityCount.coerceIn(
            AccountCropProgress.MIN_RADIANT_PITY,
            AccountCropProgress.MAX_RADIANT_PITY,
        )
        return mutateLocked(cleanAccount) { current ->
            current.copy(radiantPityCount = clamped)
        }
    }

    /** 显式重置指定账号的作物进度并解除双损坏写保护。 */
    fun clearAndUnblock(accountId: String): AtomicWriteResult {
        val cleanAccount = normalizeAccountId(accountId)
        return synchronized(ioLock) {
            val empty = AccountCropProgress(
                accountId = cleanAccount,
                updatedAtMs = clock(),
            )
            if (rootDir == null) {
                inMemoryStates[cleanAccount] = empty
                loadedAccounts.add(cleanAccount)
                _revision.value += 1L
                return@synchronized okNoOpWriteResult(cleanAccount)
            }
            val guard = guardForAccountLocked(cleanAccount)
            val target = accountFileFor(rootDir, cleanAccount)
            val payload = AccountCropProgressFile(
                schemaVersion = AccountCropProgressFile.SCHEMA_VERSION,
                updatedAtMs = empty.updatedAtMs,
                plantingLevel = empty.plantingLevel,
                radiantPityCount = empty.radiantPityCount,
                ownedFruitIds = emptyList(),
            )
            val result = guard.clearAndUnblockResult(payload, nowMs = empty.updatedAtMs)
            loadedAccounts.add(cleanAccount)
            val writeRes = toWriteResult(result, target, blocked = false, errorInfo = guard.lastStorageError.value)
            if (writeRes.ok) {
                inMemoryStates[cleanAccount] = empty
                _revision.value += 1L
            }
            writeRes
        }
    }

    internal fun fileForAccount(accountId: String): File {
        val root = requireNotNull(rootDir) { "In-memory CropProgressStore has no rootDir" }
        return accountFileFor(root, normalizeAccountId(accountId))
    }

    private fun mutateLocked(
        cleanAccount: String,
        transform: (AccountCropProgress) -> AccountCropProgress,
    ): CropProgressMutationResult = synchronized(ioLock) {
        val current = loadLocked(cleanAccount)
        val previousOwned = current.ownedFruitIds.toSet()
        val candidate = transform(current)
        if (candidate.ownedFruitIds == current.ownedFruitIds &&
            candidate.plantingLevel == current.plantingLevel &&
            candidate.radiantPityCount == current.radiantPityCount
        ) {
            return@synchronized CropProgressMutationResult(
                state = current,
                writeResult = okNoOpWriteResult(cleanAccount),
                previousOwnedFruitIds = previousOwned,
            )
        }
        val now = clock()
        val updated = candidate.copy(updatedAtMs = now)
        if (rootDir == null) {
            inMemoryStates[cleanAccount] = updated
            _revision.value += 1L
            return@synchronized CropProgressMutationResult(
                state = updated,
                writeResult = okNoOpWriteResult(cleanAccount),
                previousOwnedFruitIds = previousOwned,
            )
        }
        val guard = guardForAccountLocked(cleanAccount)
        val target = accountFileFor(rootDir, cleanAccount)
        val payload = AccountCropProgressFile(
            schemaVersion = AccountCropProgressFile.SCHEMA_VERSION,
            updatedAtMs = now,
            plantingLevel = updated.plantingLevel,
            radiantPityCount = updated.radiantPityCount,
            ownedFruitIds = updated.ownedFruitIds.sorted(),
        )
        val saveRes = guard.saveResult(payload, nowMs = now)
        val writeRes = toWriteResult(saveRes, target, guard.isPersistBlocked, guard.lastStorageError.value)
        if (writeRes.ok) {
            inMemoryStates[cleanAccount] = updated
            _revision.value += 1L
        }
        CropProgressMutationResult(
            state = if (writeRes.ok) updated else current,
            writeResult = writeRes,
            previousOwnedFruitIds = previousOwned,
        )
    }

    private fun loadLocked(cleanAccount: String): AccountCropProgress {
        if (cleanAccount in loadedAccounts) {
            return inMemoryStates[cleanAccount] ?: AccountCropProgress(accountId = cleanAccount)
        }
        loadedAccounts.add(cleanAccount)
        if (rootDir == null) {
            return inMemoryStates.getOrPut(cleanAccount) { AccountCropProgress(accountId = cleanAccount) }
        }
        val guard = guardForAccountLocked(cleanAccount)
        val parsed = guard.load(nowMs = clock())
        val state = if (parsed == null) {
            AccountCropProgress(accountId = cleanAccount)
        } else {
            AccountCropProgress(
                accountId = cleanAccount,
                ownedFruitIds = parsed.ownedFruitIds
                    .filter { it in CropCatalog.ALL_FRUIT_IDS }
                    .toCollection(LinkedHashSet()),
                plantingLevel = parsed.plantingLevel.coerceIn(
                    AccountCropProgress.MIN_PLANTING_LEVEL,
                    AccountCropProgress.MAX_PLANTING_LEVEL,
                ),
                radiantPityCount = parsed.radiantPityCount.coerceIn(
                    AccountCropProgress.MIN_RADIANT_PITY,
                    AccountCropProgress.MAX_RADIANT_PITY,
                ),
                updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
            )
        }
        inMemoryStates[cleanAccount] = state
        return state
    }

    private fun guardForAccountLocked(cleanAccount: String): GuardedJsonStore<AccountCropProgressFile> =
        guardsByAccount.getOrPut(cleanAccount) {
            val file = accountFileFor(requireNotNull(rootDir), cleanAccount)
            GuardedJsonStore(
                storeName = STORE_NAME,
                fileProvider = { file },
                decoder = { raw ->
                    val parsed = storeJson.decodeFromString<AccountCropProgressFile>(raw)
                    require(parsed.schemaVersion > 0) {
                        "Invalid crop progress schemaVersion=${parsed.schemaVersion}"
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

    private fun okNoOpWriteResult(cleanAccount: String): AtomicWriteResult =
        AtomicWriteResult(
            ok = true,
            primaryFile = rootDir?.let { accountFileFor(it, cleanAccount) } ?: File("in_memory_crop_progress.json"),
        )

    private fun toWriteResult(
        saveRes: Result<Unit>,
        target: File,
        blocked: Boolean,
        errorInfo: StorageErrorInfo?,
    ): AtomicWriteResult {
        if (saveRes.isSuccess) {
            return AtomicWriteResult(
                ok = true,
                primaryFile = target,
                backupFile = AtomicFileStore.backupFileFor(target),
                bytesWritten = target.length().coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
            )
        }
        val cause = saveRes.exceptionOrNull()
        val errorCode = if (blocked) {
            StorageErrorCode.DUAL_CORRUPTION
        } else {
            errorInfo?.errorCode ?: StorageErrorCode.IO_WRITE_FAILED
        }
        return AtomicWriteResult(
            ok = false,
            primaryFile = target,
            backupFile = AtomicFileStore.backupFileFor(target),
            errorCode = errorCode,
            errorMessage = cause?.message ?: errorInfo?.message,
            cause = cause,
        )
    }

    companion object {
        const val DIR_NAME = "crop_progress"
        private const val STORE_NAME = "CropProgressStore"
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
            return File(File(root, "accounts"), "crop_$hash32.json")
        }
    }
}
