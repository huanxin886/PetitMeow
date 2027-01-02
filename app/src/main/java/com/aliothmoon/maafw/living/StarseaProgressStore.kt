package com.aliothmoon.maafw.living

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

/** 单账号星屿到访与丰饶宝箱开启标记的只读快照。 */
data class AccountStarseaProgress(
    val accountId: String,
    val visitedIsletIds: Set<String> = emptySet(),
    val openedChestIsletIds: Set<String> = emptySet(),
    val updatedAtMs: Long = 0L,
)

/** 星海进度写盘结果，显式暴露持久化状态以禁止静默丢写。 */
data class StarseaProgressMutationResult(
    val state: AccountStarseaProgress,
    val writeResult: AtomicWriteResult,
)

@Serializable
private data class AccountStarseaProgressFile(
    val schemaVersion: Int = SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val visitedIsletIds: List<String> = emptyList(),
    val openedChestIsletIds: List<String> = emptyList(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

/**
 * 按账号隔离持久化星屿到访标记与丰饶宝箱开启标记。
 *
 * 设计约束：
 * - 「已到访」与「丰饶宝箱已开启」互相独立：到访过的星屿不一定开过箱，开箱也不强改到访态；
 * - 落盘文件名严格禁止包含明文 UID：`"default"` 落盘根目录 `default.json`，已脱敏的 `acct_<16-hex>`
 *   直接落盘 `accounts/<accountId>.json`，其余标识经 SHA-256 截断 32 位落盘 `accounts/starsea_<hash>.json`；
 * - 依托 [GuardedJsonStore] 保障原子替换、`.bak` 自动回滚及主备双损坏 fail-closed 写保护；
 * - 支持 `rootDir == null` 纯内存模式，便于 JVM 单测快速验证。
 */
class StarseaProgressStore(
    private val rootDir: File? = null,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(File(context.applicationContext.filesDir, DIR_NAME))

    private val ioLock = Any()
    private val inMemoryStates = LinkedHashMap<String, AccountStarseaProgress>()
    private val loadedAccounts = HashSet<String>()
    private val guardsByAccount = LinkedHashMap<String, GuardedJsonStore<AccountStarseaProgressFile>>()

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

    fun load(accountId: String): AccountStarseaProgress {
        val clean = normalizeAccountId(accountId)
        return synchronized(ioLock) {
            loadLocked(clean)
        }
    }

    fun isVisited(accountId: String, isletId: String): Boolean {
        val cleanIslet = isletId.trim()
        if (cleanIslet.isEmpty()) return false
        return cleanIslet in load(accountId).visitedIsletIds
    }

    fun isChestOpened(accountId: String, isletId: String): Boolean {
        val cleanIslet = isletId.trim()
        if (cleanIslet.isEmpty()) return false
        return cleanIslet in load(accountId).openedChestIsletIds
    }

    fun setVisited(
        accountId: String,
        isletId: String,
        visited: Boolean,
    ): StarseaProgressMutationResult = batchSetVisited(
        accountId = accountId,
        isletIds = listOf(isletId),
        visited = visited,
    )

    fun toggleVisited(
        accountId: String,
        isletId: String,
    ): StarseaProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanIslet = isletId.trim()
        if (cleanIslet.isEmpty()) {
            return StarseaProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        return mutateLocked(cleanAccount) { current ->
            val nextVisited = LinkedHashSet(current.visitedIsletIds)
            if (!nextVisited.remove(cleanIslet)) {
                nextVisited.add(cleanIslet)
            }
            current.copy(visitedIsletIds = nextVisited)
        }
    }

    fun batchSetVisited(
        accountId: String,
        isletIds: Collection<String>,
        visited: Boolean,
    ): StarseaProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanIds = isletIds.map { it.trim() }.filter { it.isNotEmpty() }
        if (cleanIds.isEmpty()) {
            return StarseaProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        return mutateLocked(cleanAccount) { current ->
            val nextVisited = LinkedHashSet(current.visitedIsletIds)
            if (visited) {
                nextVisited.addAll(cleanIds)
            } else {
                nextVisited.removeAll(cleanIds.toSet())
            }
            current.copy(visitedIsletIds = nextVisited)
        }
    }

    /** 单次原子应用多个星屿的混合目标到访态（`true` 标为已到访、`false` 标为未到访），避免混合批操作或撤销拆成两次独立落盘。 */
    fun applyVisitedStates(
        accountId: String,
        targetStates: Map<String, Boolean>,
    ): StarseaProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        if (targetStates.isEmpty()) {
            return StarseaProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        val normalized = LinkedHashMap<String, Boolean>(targetStates.size)
        for ((rawId, visited) in targetStates) {
            val cleanId = rawId.trim()
            if (cleanId.isNotEmpty()) {
                normalized[cleanId] = visited
            }
        }
        if (normalized.isEmpty()) {
            return StarseaProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        return mutateLocked(cleanAccount) { current ->
            val nextVisited = LinkedHashSet(current.visitedIsletIds)
            for ((isletId, visited) in normalized) {
                if (visited) {
                    nextVisited.add(isletId)
                } else {
                    nextVisited.remove(isletId)
                }
            }
            current.copy(visitedIsletIds = nextVisited)
        }
    }

    fun setChestOpened(
        accountId: String,
        isletId: String,
        opened: Boolean,
    ): StarseaProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanIslet = isletId.trim()
        if (cleanIslet.isEmpty()) {
            return StarseaProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        return mutateLocked(cleanAccount) { current ->
            val nextChests = LinkedHashSet(current.openedChestIsletIds)
            if (opened) {
                nextChests.add(cleanIslet)
            } else {
                nextChests.remove(cleanIslet)
            }
            current.copy(openedChestIsletIds = nextChests)
        }
    }

    fun toggleChestOpened(
        accountId: String,
        isletId: String,
    ): StarseaProgressMutationResult {
        val cleanAccount = normalizeAccountId(accountId)
        val cleanIslet = isletId.trim()
        if (cleanIslet.isEmpty()) {
            return StarseaProgressMutationResult(
                state = load(cleanAccount),
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        return mutateLocked(cleanAccount) { current ->
            val nextChests = LinkedHashSet(current.openedChestIsletIds)
            if (!nextChests.remove(cleanIslet)) {
                nextChests.add(cleanIslet)
            }
            current.copy(openedChestIsletIds = nextChests)
        }
    }

    /** 显式清空指定账号的星海进度并解除双损坏写保护。 */
    fun clearAndUnblock(accountId: String): AtomicWriteResult {
        val cleanAccount = normalizeAccountId(accountId)
        return synchronized(ioLock) {
            val empty = AccountStarseaProgress(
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
            val payload = AccountStarseaProgressFile(updatedAtMs = empty.updatedAtMs)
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
        val root = requireNotNull(rootDir) { "In-memory StarseaProgressStore has no rootDir" }
        return accountFileFor(root, normalizeAccountId(accountId))
    }

    private fun mutateLocked(
        cleanAccount: String,
        transform: (AccountStarseaProgress) -> AccountStarseaProgress,
    ): StarseaProgressMutationResult = synchronized(ioLock) {
        val current = loadLocked(cleanAccount)
        val candidate = transform(current)
        if (candidate.visitedIsletIds == current.visitedIsletIds &&
            candidate.openedChestIsletIds == current.openedChestIsletIds
        ) {
            return@synchronized StarseaProgressMutationResult(
                state = current,
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        val now = clock()
        val updated = candidate.copy(updatedAtMs = now)
        if (rootDir == null) {
            inMemoryStates[cleanAccount] = updated
            _revision.value += 1L
            return@synchronized StarseaProgressMutationResult(
                state = updated,
                writeResult = okNoOpWriteResult(cleanAccount),
            )
        }
        val guard = guardForAccountLocked(cleanAccount)
        val target = accountFileFor(rootDir, cleanAccount)
        val payload = AccountStarseaProgressFile(
            schemaVersion = AccountStarseaProgressFile.SCHEMA_VERSION,
            updatedAtMs = now,
            visitedIsletIds = updated.visitedIsletIds.toList(),
            openedChestIsletIds = updated.openedChestIsletIds.toList(),
        )
        val saveRes = guard.saveResult(payload, nowMs = now)
        val writeRes = toWriteResult(saveRes, target, guard.isPersistBlocked, guard.lastStorageError.value)
        if (writeRes.ok) {
            inMemoryStates[cleanAccount] = updated
            _revision.value += 1L
        }
        StarseaProgressMutationResult(
            state = if (writeRes.ok) updated else current,
            writeResult = writeRes,
        )
    }

    private fun loadLocked(cleanAccount: String): AccountStarseaProgress {
        if (cleanAccount in loadedAccounts) {
            return inMemoryStates[cleanAccount] ?: AccountStarseaProgress(accountId = cleanAccount)
        }
        loadedAccounts.add(cleanAccount)
        if (rootDir == null) {
            return inMemoryStates.getOrPut(cleanAccount) { AccountStarseaProgress(accountId = cleanAccount) }
        }
        val guard = guardForAccountLocked(cleanAccount)
        val parsed = guard.load(nowMs = clock())
        val state = if (parsed == null) {
            AccountStarseaProgress(accountId = cleanAccount)
        } else {
            AccountStarseaProgress(
                accountId = cleanAccount,
                visitedIsletIds = parsed.visitedIsletIds
                    .map { it.trim() }
                    .filter { it.isNotEmpty() }
                    .toCollection(LinkedHashSet()),
                openedChestIsletIds = parsed.openedChestIsletIds
                    .map { it.trim() }
                    .filter { it.isNotEmpty() }
                    .toCollection(LinkedHashSet()),
                updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
            )
        }
        inMemoryStates[cleanAccount] = state
        return state
    }

    private fun guardForAccountLocked(cleanAccount: String): GuardedJsonStore<AccountStarseaProgressFile> =
        guardsByAccount.getOrPut(cleanAccount) {
            val file = accountFileFor(requireNotNull(rootDir), cleanAccount)
            GuardedJsonStore(
                storeName = STORE_NAME,
                fileProvider = { file },
                decoder = { raw ->
                    val parsed = storeJson.decodeFromString<AccountStarseaProgressFile>(raw)
                    require(parsed.schemaVersion > 0) {
                        "Invalid starsea progress schemaVersion=${parsed.schemaVersion}"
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
            primaryFile = rootDir?.let { accountFileFor(it, cleanAccount) } ?: File("in_memory_starsea.json"),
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
        const val DIR_NAME = "starsea_progress"
        private const val STORE_NAME = "StarseaProgressStore"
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
            return File(File(root, "accounts"), "starsea_$hash32.json")
        }
    }
}
