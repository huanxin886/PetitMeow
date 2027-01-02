package com.aliothmoon.maafw.ui.living

import android.content.Context
import com.aliothmoon.maafw.living.LivingCatalogId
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

/** 单账号家具/服饰图鉴手动收集覆写记录（叠加在万象馆扫描记录之上，互不破坏）。 */
data class AccountLivingCollectionState(
    val accountId: String,
    val furnitureManualCollected: Set<String> = emptySet(),
    val furnitureManualUncollected: Set<String> = emptySet(),
    val clothingManualCollected: Set<String> = emptySet(),
    val clothingManualUncollected: Set<String> = emptySet(),
    val updatedAtMs: Long = 0L,
) {
    fun manualCollectedOf(catalogId: LivingCatalogId): Set<String> = when (catalogId) {
        LivingCatalogId.FURNITURE -> furnitureManualCollected
        LivingCatalogId.CLOTHING -> clothingManualCollected
    }

    fun manualUncollectedOf(catalogId: LivingCatalogId): Set<String> = when (catalogId) {
        LivingCatalogId.FURNITURE -> furnitureManualUncollected
        LivingCatalogId.CLOTHING -> clothingManualUncollected
    }

    /** 合并万象同步底表与手动标记/清空覆写，得出当前有效收集集合。 */
    fun resolveCollected(catalogId: LivingCatalogId, baseCollectedIds: Set<String>): Set<String> {
        val result = LinkedHashSet<String>(baseCollectedIds.size + manualCollectedOf(catalogId).size)
        result.addAll(baseCollectedIds)
        result.removeAll(manualUncollectedOf(catalogId))
        result.addAll(manualCollectedOf(catalogId))
        return result
    }
}

data class LivingCollectionMutationResult(
    val state: AccountLivingCollectionState,
    val writeResult: AtomicWriteResult,
)

@Serializable
private data class AccountLivingCollectionFile(
    val schemaVersion: Int = SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val furnitureManualCollected: List<String> = emptyList(),
    val furnitureManualUncollected: List<String> = emptyList(),
    val clothingManualCollected: List<String> = emptyList(),
    val clothingManualUncollected: List<String> = emptyList(),
) {
    companion object {
        const val SCHEMA_VERSION: Int = 1
    }
}

/**
 * 按账号隔离持久化家具/服饰图鉴的手动收集与进度弹窗批操作结果（对齐上游 PR #1903）：
 * - 不修改 `AlbumProgressStore` 底层结构，通过 `manualCollected` / `manualUncollected` 两层叠加
 *   完整支持整本或按分类/套组全选、清空与精确原位撤销；
 * - 落盘路径与内容零明文 UID，依托 [GuardedJsonStore] 保障原子写盘与主备双损坏 fail-closed 写保护；
 * - 支持 `rootDir == null` 纯内存模式便于 JVM 单测。
 */
class LivingCollectionStore(
    private val rootDir: File? = null,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(File(context.applicationContext.filesDir, DIR_NAME))

    private val ioLock = Any()
    private val states = LinkedHashMap<String, AccountLivingCollectionState>()
    private val loadedAccounts = HashSet<String>()
    private val guards = LinkedHashMap<String, GuardedJsonStore<AccountLivingCollectionFile>>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    val isPersistBlocked: Boolean
        get() = synchronized(ioLock) { guards.values.any { it.isPersistBlocked } }

    fun load(accountId: String): AccountLivingCollectionState {
        val clean = normalizeAccountId(accountId)
        return synchronized(ioLock) { loadLocked(clean) }
    }

    /** 原子应用一组条目的目标收集态（`true` 标为已收集、`false` 标为未收集）。 */
    fun applyCollectedStates(
        accountId: String,
        catalogId: LivingCatalogId,
        targetStates: Map<String, Boolean>,
        baseCollectedIds: Set<String>,
    ): LivingCollectionMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        if (targetStates.isEmpty()) {
            return LivingCollectionMutationResult(load(cleanAccount), okNoOpResult(cleanAccount))
        }
        return synchronized(ioLock) {
            val current = loadLocked(cleanAccount)
            val nextCollected = LinkedHashSet(current.manualCollectedOf(catalogId))
            val nextUncollected = LinkedHashSet(current.manualUncollectedOf(catalogId))
            for ((rawId, collected) in targetStates) {
                val id = rawId.trim()
                if (id.isEmpty()) continue
                val inBase = id in baseCollectedIds
                if (collected) {
                    nextUncollected.remove(id)
                    if (!inBase) nextCollected.add(id) else nextCollected.remove(id)
                } else {
                    nextCollected.remove(id)
                    if (inBase) nextUncollected.add(id) else nextUncollected.remove(id)
                }
            }
            val candidate = when (catalogId) {
                LivingCatalogId.FURNITURE -> current.copy(
                    furnitureManualCollected = nextCollected,
                    furnitureManualUncollected = nextUncollected,
                )
                LivingCatalogId.CLOTHING -> current.copy(
                    clothingManualCollected = nextCollected,
                    clothingManualUncollected = nextUncollected,
                )
            }
            commitLocked(cleanAccount, current, candidate)
        }
    }

    private fun commitLocked(
        cleanAccount: String,
        current: AccountLivingCollectionState,
        candidate: AccountLivingCollectionState,
    ): LivingCollectionMutationResult {
        if (candidate.furnitureManualCollected == current.furnitureManualCollected &&
            candidate.furnitureManualUncollected == current.furnitureManualUncollected &&
            candidate.clothingManualCollected == current.clothingManualCollected &&
            candidate.clothingManualUncollected == current.clothingManualUncollected
        ) {
            return LivingCollectionMutationResult(current, okNoOpResult(cleanAccount))
        }
        val now = clock()
        val updated = candidate.copy(updatedAtMs = now)
        if (rootDir == null) {
            states[cleanAccount] = updated
            return LivingCollectionMutationResult(updated, okNoOpResult(cleanAccount))
        }
        val guard = guardForAccountLocked(cleanAccount)
        val target = accountFileFor(rootDir, cleanAccount)
        val payload = AccountLivingCollectionFile(
            schemaVersion = AccountLivingCollectionFile.SCHEMA_VERSION,
            updatedAtMs = now,
            furnitureManualCollected = updated.furnitureManualCollected.sorted(),
            furnitureManualUncollected = updated.furnitureManualUncollected.sorted(),
            clothingManualCollected = updated.clothingManualCollected.sorted(),
            clothingManualUncollected = updated.clothingManualUncollected.sorted(),
        )
        val saveRes = guard.saveResult(payload, nowMs = now)
        val writeRes = if (saveRes.isSuccess) {
            AtomicWriteResult(
                ok = true,
                primaryFile = target,
                backupFile = AtomicFileStore.backupFileFor(target),
                bytesWritten = target.length().coerceAtMost(Int.MAX_VALUE.toLong()).toInt(),
            )
        } else {
            val cause = saveRes.exceptionOrNull()
            val errInfo = guard.lastStorageError.value
            AtomicWriteResult(
                ok = false,
                primaryFile = target,
                backupFile = AtomicFileStore.backupFileFor(target),
                errorCode = if (guard.isPersistBlocked) {
                    StorageErrorCode.DUAL_CORRUPTION
                } else {
                    errInfo?.errorCode ?: StorageErrorCode.IO_WRITE_FAILED
                },
                errorMessage = cause?.message ?: errInfo?.message,
                cause = cause,
            )
        }
        if (writeRes.ok) {
            states[cleanAccount] = updated
            return LivingCollectionMutationResult(updated, writeRes)
        }
        return LivingCollectionMutationResult(current, writeRes)
    }

    private fun loadLocked(cleanAccount: String): AccountLivingCollectionState {
        if (cleanAccount in loadedAccounts) {
            return states[cleanAccount] ?: AccountLivingCollectionState(cleanAccount)
        }
        loadedAccounts.add(cleanAccount)
        if (rootDir == null) {
            return states.getOrPut(cleanAccount) { AccountLivingCollectionState(cleanAccount) }
        }
        val guard = guardForAccountLocked(cleanAccount)
        val parsed = guard.load(nowMs = clock())
        val loaded = if (parsed == null) {
            AccountLivingCollectionState(cleanAccount)
        } else {
            AccountLivingCollectionState(
                accountId = cleanAccount,
                furnitureManualCollected = parsed.furnitureManualCollected
                    .mapNotNullTo(LinkedHashSet()) { it.trim().takeIf(String::isNotEmpty) },
                furnitureManualUncollected = parsed.furnitureManualUncollected
                    .mapNotNullTo(LinkedHashSet()) { it.trim().takeIf(String::isNotEmpty) },
                clothingManualCollected = parsed.clothingManualCollected
                    .mapNotNullTo(LinkedHashSet()) { it.trim().takeIf(String::isNotEmpty) },
                clothingManualUncollected = parsed.clothingManualUncollected
                    .mapNotNullTo(LinkedHashSet()) { it.trim().takeIf(String::isNotEmpty) },
                updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
            )
        }
        states[cleanAccount] = loaded
        return loaded
    }

    private fun guardForAccountLocked(cleanAccount: String): GuardedJsonStore<AccountLivingCollectionFile> =
        guards.getOrPut(cleanAccount) {
            val file = accountFileFor(requireNotNull(rootDir), cleanAccount)
            GuardedJsonStore(
                storeName = STORE_NAME,
                fileProvider = { file },
                decoder = { raw ->
                    val parsed = storeJson.decodeFromString<AccountLivingCollectionFile>(raw)
                    require(parsed.schemaVersion > 0) {
                        "Invalid living collection schemaVersion=${parsed.schemaVersion}"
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
        primaryFile = rootDir?.let { accountFileFor(it, cleanAccount) } ?: File("in_memory_living_col.json"),
    )

    companion object {
        const val DIR_NAME: String = "living_collection"
        private const val STORE_NAME: String = "LivingCollectionStore"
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
            return File(File(root, "accounts"), "liv_$hash32.json")
        }
    }
}
