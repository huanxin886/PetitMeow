package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.crypto.toLowerHex
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.security.SecureRandom
import java.time.Instant
import java.time.ZoneId
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import timber.log.Timber

/**
 * 多游戏账号分账路由、24 小时时段统计与最后一条渔获管理器。
 *
 * 隐私与数据安全硬约束：
 * 1. UID 仅在设备本地校验与加盐哈希，永不出设备、永不落盘、永不写日志/遥测/通知/截图；
 * 2. 严格 9 位纯 ASCII 数字校验（对齐上游 #731），拒绝过短/过长/非数字/截断误识；
 * 3. OCR `MalformedOrTruncated` 或非法/未识别 UID 严禁劫持并持久化切换活跃账号目录，保持当前有效账号不变；
 * 4. `reload()`、`setMultiAccountEnabled()`、`selectAccount()`、`removeAccount()` 均受 `isRunActive()` 保护，
 *    防止运行期切换目录导致内存状态丢失。
 */
class AccountScopedStats(
    private val statsRootDir: File,
    private val legacyFishingDir: File = File(statsRootDir.parentFile ?: statsRootDir, "fishing_stats"),
    private val legacyHarvestDir: File = File(statsRootDir.parentFile ?: statsRootDir, "harvest_stats"),
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    private val isRunActive: () -> Boolean = { false },
    private val onSwitchAccountDirs: (fishingDir: File, harvestDir: File, albumDir: File) -> Unit = { _, _, _ -> },
    private val onSwitchAccountScopedDirs: (AccountScopedDirs) -> Unit = {},
    private val onFirstRealAccountCreated: (accountKey: String, fishingDir: File, harvestDir: File, albumDir: File) -> Unit = { _, _, _, _ -> },
) {
    private val lock = Any()
    private val indexFile = File(statsRootDir, INDEX_FILE_NAME)
    private val saltFile = File(statsRootDir, SALT_FILE_NAME)
    private val toggleGeneration = AtomicLong(0L)

    private var multiAccountEnabled: Boolean = true
    private var activeAccountKey: String = DEFAULT_ACCOUNT_KEY
    private var nextSlotNumber: Int = 1
    private val accountsByKey = LinkedHashMap<String, AccountProfileEntry>()
    private var currentHourly = FishingHourlyFile()
    private var lastDispatchedDirs: AccountScopedDirs? = null
    @Volatile
    private var saltCorrupted: Boolean = false

    private val _registryState = MutableStateFlow(AccountRegistrySnapshot())
    val registryState: StateFlow<AccountRegistrySnapshot> = _registryState.asStateFlow()

    private val _hourlyState = MutableStateFlow(FishingHourlySnapshot.EMPTY)
    val hourlyState: StateFlow<FishingHourlySnapshot> = _hourlyState.asStateFlow()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    private val indexGuard = GuardedJsonStore(
        storeName = "AccountScopedStats.index",
        fileProvider = { indexFile },
        decoder = ::decodeValidIndex,
        encoder = { data -> AccountStatsJson.encodeToString(AccountIndexFile.serializer(), data) },
        clock = clock,
        sharedErrorFlow = _lastStorageError,
        clearErrorOnHealthyLoad = true,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    private val hourlyGuard = GuardedJsonStore(
        storeName = "AccountScopedStats.hourly",
        fileProvider = { hourlyFileFor(DEFAULT_ACCOUNT_KEY) },
        decoder = ::decodeValidHourly,
        encoder = { data -> AccountStatsJson.encodeToString(FishingHourlyFile.serializer(), data) },
        clock = clock,
        sharedErrorFlow = _lastStorageError,
        clearErrorOnHealthyLoad = false,
        clearErrorOnUnblockSuccess = false,
        onWarn = { err, msg -> Timber.w(err, "%s", msg) },
        onError = { err, msg -> Timber.e(err, "%s", msg) },
    )

    val isPersistBlocked: Boolean get() = indexGuard.isPersistBlocked
    internal val isHourlyPersistBlocked: Boolean get() = hourlyGuard.isPersistBlocked
    val isSaltCorrupted: Boolean get() = saltCorrupted

    init {
        reload()
    }

    fun fishingDirFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            legacyFishingDir
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "fishing")
        }

    fun harvestDirFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            legacyHarvestDir
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "harvest")
        }

    fun albumDirFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            File(statsRootDir, DEFAULT_ALBUM_DIR_NAME)
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "album")
        }

    fun pickupDirFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            File(statsRootDir, DEFAULT_PICKUP_DIR_NAME)
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "pickup")
        }

    fun dailyTodoDirFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            File(statsRootDir, DEFAULT_DAILY_TODO_DIR_NAME)
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "daily_todo")
        }

    fun neighborsDirFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            File(statsRootDir, DEFAULT_NEIGHBORS_DIR_NAME)
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "neighbors")
        }

    fun backpackDirFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            File(statsRootDir, DEFAULT_BACKPACK_DIR_NAME)
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "backpack")
        }

    /** 一次性导出指定账号的全量分账目录（与全量备份白名单 `FullDataBackupSupport` 100% 对齐）。 */
    fun dirsFor(accountKey: String): AccountScopedDirs = AccountScopedDirs(
        accountKey = accountKey,
        fishingDir = fishingDirFor(accountKey),
        harvestDir = harvestDirFor(accountKey),
        albumDir = albumDirFor(accountKey),
        pickupDir = pickupDirFor(accountKey),
        dailyTodoDir = dailyTodoDirFor(accountKey),
        neighborsDir = neighborsDirFor(accountKey),
        backpackDir = backpackDirFor(accountKey),
    )

    fun hourlyFileFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            File(statsRootDir, HOURLY_FILE_NAME)
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), HOURLY_FILE_NAME)
        }

    /** 返回合法账号的自定义头像文件路径（仅限 `acct_<16hex>` 账号目录内的固定 `avatar.png`）。 */
    fun accountAvatarFile(accountKey: String): File? {
        if (!isValidAccountKey(accountKey)) return null
        return File(File(File(statsRootDir, "accounts"), accountKey), AVATAR_FILE_NAME)
    }

    fun activeAccountKey(): String = synchronized(lock) { effectiveAccountKeyLocked() }

    /** 获取或生成本地随机 32 字节盐值（仅存于私有目录，永不导出）；双损坏时返回 null 拒绝覆盖重建。 */
    fun getOrCreateSaltHex(): String? = synchronized(lock) {
        loadOrCreateSaltLocked()
    }

    /** 确保本地盐文件已初始化并返回路径（供本机 Agent 共享同一盐值）；双损坏时返回 null。 */
    fun ensureSaltFile(): File? = synchronized(lock) {
        loadOrCreateSaltLocked() ?: return null
        saltFile
    }

    fun reload(): Boolean {
        synchronized(lock) {
            if (isRunActive()) {
                Timber.w("Skipped AccountScopedStats.reload() while run is active to protect in-memory state")
                return false
            }
            accountsByKey.clear()
            var repairedUnrecognizedActive = false
            val parsed = indexGuard.load(nowMs = clock())
            if (parsed != null) {
                multiAccountEnabled = parsed.multiAccountEnabled
                nextSlotNumber = parsed.nextSlotNumber.coerceAtLeast(1)
                for (entry in parsed.accounts) {
                    if (isValidAccountKey(entry.accountKey)) {
                        accountsByKey[entry.accountKey] = sanitizeLoadedEntry(entry)
                    }
                }
                activeAccountKey = when {
                    !multiAccountEnabled -> DEFAULT_ACCOUNT_KEY
                    parsed.activeAccountKey == DEFAULT_ACCOUNT_KEY -> DEFAULT_ACCOUNT_KEY
                    accountsByKey.containsKey(parsed.activeAccountKey) -> parsed.activeAccountKey
                    parsed.activeAccountKey == UNRECOGNIZED_ACCOUNT_KEY -> {
                        // 升级自旧版若曾被误切持久化为 unrecognized，自动回退至有效账号或默认账本，绝不滞留空目录
                        repairedUnrecognizedActive = true
                        accountsByKey.values.maxByOrNull { it.lastSeenAtMs }?.accountKey ?: DEFAULT_ACCOUNT_KEY
                    }
                    else -> DEFAULT_ACCOUNT_KEY
                }
            } else {
                multiAccountEnabled = true
                activeAccountKey = DEFAULT_ACCOUNT_KEY
                nextSlotNumber = 1
            }
            if (repairedUnrecognizedActive) {
                persistIndexLocked()
            }
            val effective = effectiveAccountKeyLocked()
            currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
            AccountAvatarStore.clearMemoryCache()
            publishLocked()
            dispatchAccountDirsIfChangedLocked(effective)
            return true
        }
    }

    /**
     * 切换「启用多账号统计」开关（对齐上游 #731 `b91ca8d6`）。
     * 返回 `true` 表示生效，`false` 表示任务运行期被保护拦截（调用方严禁落盘静默分叉）。
     */
    fun setMultiAccountEnabled(enabled: Boolean): Boolean {
        val gen = toggleGeneration.incrementAndGet()
        synchronized(lock) {
            if (gen < toggleGeneration.get()) return false
            if (isRunActive()) {
                Timber.w("Blocked setMultiAccountEnabled(%s) while run is active", enabled)
                return false
            }
            if (multiAccountEnabled == enabled) return true
            multiAccountEnabled = enabled
            if (!enabled) {
                activeAccountKey = DEFAULT_ACCOUNT_KEY
            }
            val effective = effectiveAccountKeyLocked()
            currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
            persistIndexLocked()
            publishLocked()
            dispatchAccountDirsIfChangedLocked(effective)
            return true
        }
    }

    /**
     * 识别到游戏内原始 UID 时的本地入口：
     * - 多账号关闭时直接返回 [DEFAULT_ACCOUNT_KEY]，不建档；
     * - 非精确 9 位纯数字（含截断/杂字）拒绝切换目录，保持当前有效活跃账号不变，严禁持久化 `unrecognized`；
     * - 若 `account_salt.bin` 双损坏无法恢复，拒绝生成新随机盐覆写，安全退回 [DEFAULT_ACCOUNT_KEY] 保留现场；
     * - 合法 9 位 UID 经本地加盐 SHA-256 哈希后路由到独立账本，明文立即丢弃。
     */
    fun onRawUidDetected(rawUid: String?): String = synchronized(lock) {
        if (!multiAccountEnabled) return DEFAULT_ACCOUNT_KEY
        val trimmed = rawUid?.trim().orEmpty()
        if (!isValidGameUid(trimmed)) {
            val kept = effectiveAccountKeyLocked()
            Timber.w("Ignored invalid/truncated raw UID; keeping active account=%s", kept)
            return kept
        }
        val salt = loadOrCreateSaltLocked()
        if (salt == null) {
            Timber.e("Account salt dual corruption; refusing to regenerate salt and falling back to default ledger")
            return DEFAULT_ACCOUNT_KEY
        }
        val key = computeSaltedAccountKey(trimmed, salt)
        registerAndSwitchHashLocked(key)
    }

    /** 接收 C++ 侧已完成 9 位校验与本地加盐哈希的 `acct_<16hex>` 键；非法键绝不劫持当前有效账号目录。 */
    fun onSaltedAccountHashDetected(accountHash: String?): String = synchronized(lock) {
        if (!multiAccountEnabled) return DEFAULT_ACCOUNT_KEY
        val key = accountHash?.trim().orEmpty()
        if (!isValidAccountKey(key)) {
            val kept = effectiveAccountKeyLocked()
            Timber.w("Ignored invalid/unrecognized account hash; keeping active account=%s", kept)
            return kept
        }
        registerAndSwitchHashLocked(key)
    }

    /** 手动在统计页顶部切换当前查看/记录的账号（任务运行中锁定，防止串写与会话孤儿）。 */
    fun selectAccount(accountKey: String): Boolean = synchronized(lock) {
        if (!multiAccountEnabled && accountKey != DEFAULT_ACCOUNT_KEY) return false
        val allowed = accountKey == DEFAULT_ACCOUNT_KEY ||
            accountKey == UNRECOGNIZED_ACCOUNT_KEY ||
            accountsByKey.containsKey(accountKey)
        if (!allowed) return false
        if (isRunActive() && accountKey != activeAccountKey) return false
        switchToKeyLocked(accountKey)
        true
    }

    /** 修改账号自定义别名（最长 24 字符，不涉及 UID）。 */
    fun renameAccount(accountKey: String, newAlias: String): Boolean = synchronized(lock) {
        val existing = accountsByKey[accountKey] ?: return false
        val cleaned = newAlias.trim().take(MAX_ALIAS_LENGTH)
        accountsByKey[accountKey] = existing.copy(alias = cleaned)
        persistIndexLocked()
        publishLocked()
        true
    }

    /**
     * 更新账号名称与自定义头像元数据（支持运行期随时编辑，不修改账本统计）：
     * - 严格校验 `accountKey` 满足 `^acct_[0-9a-f]{16}$`；
     * - `avatarFileName` 非空时仅允许固定 `"avatar.png"`，拒绝任意路径穿越或非法文件名；
     * - 持久化失败时回滚内存条目且不误删旧头像文件；清空或切回预设/默认并成功落盘后自动清理旧 `avatar.png`。
     */
    fun updateAccountProfile(
        accountKey: String,
        newAlias: String,
        avatarFileName: String,
        avatarIconName: String,
        avatarToken: Long,
    ): Boolean = synchronized(lock) {
        if (!isValidAccountKey(accountKey)) return false
        if (avatarFileName.isNotEmpty() && avatarFileName != AVATAR_FILE_NAME) {
            Timber.w("Rejected unsafe account avatar file name for %s", accountKey)
            return false
        }
        val existing = accountsByKey[accountKey] ?: return false
        val cleanedAlias = newAlias.trim().take(MAX_ALIAS_LENGTH)
        val cleanedIcon = avatarIconName.trim().take(MAX_AVATAR_ICON_NAME_LENGTH)
        val safeToken = avatarToken.coerceAtLeast(0L)
        val updated = existing.copy(
            alias = cleanedAlias,
            avatarFileName = avatarFileName,
            avatarIconName = cleanedIcon,
            avatarToken = safeToken,
        )
        accountsByKey[accountKey] = updated
        if (!persistIndexLocked()) {
            accountsByKey[accountKey] = existing
            return false
        }
        if (avatarFileName.isEmpty()) {
            accountAvatarFile(accountKey)?.let { avatarFile ->
                AtomicFileStore.deleteWithBackup(avatarFile)
            }
        }
        if (avatarFileName.isEmpty() ||
            existing.avatarFileName != avatarFileName ||
            existing.avatarToken != safeToken
        ) {
            AccountAvatarStore.evictAccount(accountKey)
        }
        publishLocked()
        true
    }

    /**
     * 移除指定账号并清理其全部统计与图鉴账本（对齐上游 #731）。
     * 安全红线（P1-15）：先持久化更新后的账号索引成功再删除磁盘目录；索引落盘失败时完整回滚内存状态，
     * 防止目录已被不可逆删除而重启后旧索引依然指向已删目录。
     */
    fun removeAccount(accountKey: String): Boolean = synchronized(lock) {
        if (accountKey == DEFAULT_ACCOUNT_KEY) return false
        if (isRunActive() && accountKey == activeAccountKey) return false
        val isUnrecognized = accountKey == UNRECOGNIZED_ACCOUNT_KEY
        val accountDir = File(File(statsRootDir, "accounts"), sanitizeKey(accountKey))
        if (isUnrecognized) {
            val dirExists = accountDir.exists()
            val wasActive = activeAccountKey == UNRECOGNIZED_ACCOUNT_KEY
            if (!dirExists && !wasActive) return false
            val prevActive = activeAccountKey
            if (wasActive) {
                activeAccountKey = DEFAULT_ACCOUNT_KEY
                if (!persistIndexLocked()) {
                    activeAccountKey = prevActive
                    Timber.w("Aborted removeAccount(%s): failed to persist account index; rolled back activeAccountKey", accountKey)
                    return false
                }
            }
            val deletedDir = if (dirExists) accountDir.deleteRecursively() else false
            AccountAvatarStore.evictAccount(accountKey)
            if (wasActive) {
                val effective = effectiveAccountKeyLocked()
                currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
                dispatchAccountDirsIfChangedLocked(effective)
            }
            publishLocked()
            return dirExists || deletedDir || wasActive
        }

        val removedEntry = accountsByKey[accountKey]
        val dirExists = accountDir.exists()
        if (removedEntry == null && !dirExists) return false

        val prevActive = activeAccountKey
        val prevEntries = LinkedHashMap(accountsByKey)
        if (removedEntry != null) {
            accountsByKey.remove(accountKey)
        }
        if (activeAccountKey == accountKey) {
            activeAccountKey = DEFAULT_ACCOUNT_KEY
        }

        if (removedEntry != null || prevActive != activeAccountKey) {
            if (!persistIndexLocked()) {
                accountsByKey.clear()
                accountsByKey.putAll(prevEntries)
                activeAccountKey = prevActive
                Timber.w("Aborted removeAccount(%s): failed to persist account index; rolled back memory state", accountKey)
                return false
            }
        }

        val deletedDir = if (dirExists) accountDir.deleteRecursively() else false
        AccountAvatarStore.evictAccount(accountKey)
        if (prevActive == accountKey) {
            val effective = effectiveAccountKeyLocked()
            currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
            dispatchAccountDirsIfChangedLocked(effective)
        }
        publishLocked()
        return removedEntry != null || deletedDir
    }

    /** 记录一条渔获至当前账号的 24 小时时段桶与最近渔获（独立于 FishingStatsStore）。 */
    fun recordFishCatch(
        fishName: String,
        rarity: String = "normal",
        isRadiant: Boolean = false,
        isNew: Boolean = false,
        mode: String = "spot",
        timestampMs: Long = clock(),
    ) {
        val cleanName = fishName.trim()
        if (cleanName.isEmpty()) return
        synchronized(lock) {
            val effective = effectiveAccountKeyLocked()
            val hour = Instant.ofEpochMilli(timestampMs).atZone(zoneId).hour.coerceIn(0, 23)
            val buckets = IntArray(24) { idx -> currentHourly.hourlyCounts.getOrNull(idx) ?: 0 }
            buckets[hour] += 1
            currentHourly = FishingHourlyFile(
                schemaVersion = 1,
                updatedAtMs = timestampMs,
                hourlyCounts = buckets.toList(),
                lastCatch = LastCatchRecord(
                    fishName = cleanName,
                    rarity = rarity.lowercase(),
                    isRadiant = isRadiant,
                    isNew = isNew,
                    mode = mode,
                    timestampMs = timestampMs,
                ),
            )
            persistHourlyLocked(hourlyFileFor(effective), currentHourly)
            publishHourlyLocked()
        }
    }

    fun clearCurrentHourly(): Boolean = synchronized(lock) {
        val effective = effectiveAccountKeyLocked()
        val nowMs = clock()
        currentHourly = FishingHourlyFile(schemaVersion = 1, updatedAtMs = nowMs)
        val ok = hourlyGuard.clearAndUnblock(
            emptyValue = currentHourly,
            targetFile = hourlyFileFor(effective),
            nowMs = nowMs,
        )
        publishHourlyLocked()
        ok
    }

    fun onMetric(payload: ParsedMetricPayload) {
        when (payload.phase) {
            PHASE_ACCOUNT_UID, PHASE_ACCOUNT_UID_LEGACY -> {
                val status = payload.extras["status"]?.trim()?.lowercase()
                if (!status.isNullOrEmpty() && status !in ACCEPTED_UID_STATUSES) {
                    Timber.w("Ignored account UID metric with non-valid status=%s; keeping active account", status)
                    return
                }
                val hash = payload.extras["account_hash"] ?: payload.extras["account_key"]
                if (!hash.isNullOrBlank()) {
                    onSaltedAccountHashDetected(hash)
                } else if (!payload.extras["uid"].isNullOrBlank()) {
                    onRawUidDetected(payload.extras["uid"])
                }
            }
            FishingStatsStore.PHASE_CATCH -> {
                val rawName = payload.extras["fish_name"]
                    ?: payload.extras["species"]
                    ?: payload.extras["name"]
                    ?: return
                val canonicalName = FishRarityCatalog.canonicalDisplayName(rawName).ifBlank { rawName.trim() }
                if (canonicalName.isEmpty()) return
                val observedHint = payload.extras["toast_rarity"] ?: payload.extras["rarity"]
                val resolvedRarity = FishRarityCatalog.resolveRarity(
                    name = canonicalName,
                    observedHint = observedHint,
                ).wire
                val isRadiant = payload.extras["is_radiant"] == "true" || payload.extras["radiant"] == "1"
                val isNew = payload.extras["is_new"] == "true" || payload.extras["new"] == "1"
                val mode = payload.extras["mode"] ?: "spot"
                recordFishCatch(
                    fishName = canonicalName,
                    rarity = resolvedRarity,
                    isRadiant = isRadiant,
                    isNew = isNew,
                    mode = mode,
                    timestampMs = clock(),
                )
            }
        }
    }

    private fun registerAndSwitchHashLocked(key: String): String {
        val nowMs = clock()
        val isFirstRealAccount = accountsByKey.isEmpty()
        val existing = accountsByKey[key]
        if (existing == null) {
            val slot = nextSlotNumber
            nextSlotNumber += 1
            accountsByKey[key] = AccountProfileEntry(
                accountKey = key,
                slotNumber = slot,
                alias = "",
                createdAtMs = nowMs,
                lastSeenAtMs = nowMs,
            )
            if (isFirstRealAccount) {
                runCatching {
                    onFirstRealAccountCreated(key, fishingDirFor(key), harvestDirFor(key), albumDirFor(key))
                }.onFailure { err ->
                    Timber.w(err, "First real account legacy rescue hook failed for %s", key)
                }
            }
        } else {
            accountsByKey[key] = existing.copy(lastSeenAtMs = nowMs)
        }
        switchToKeyLocked(key)
        return key
    }

    private fun switchToKeyLocked(targetKey: String) {
        val changed = activeAccountKey != targetKey
        activeAccountKey = targetKey
        val effective = effectiveAccountKeyLocked()
        if (changed) {
            currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
            dispatchAccountDirsIfChangedLocked(effective)
        }
        persistIndexLocked()
        publishLocked()
    }

    private fun dispatchAccountDirsIfChangedLocked(accountKey: String) {
        val dirs = dirsFor(accountKey)
        val prev = lastDispatchedDirs
        if (prev != null &&
            AtomicFileStore.sameCanonicalPath(prev.fishingDir, dirs.fishingDir) &&
            AtomicFileStore.sameCanonicalPath(prev.harvestDir, dirs.harvestDir) &&
            AtomicFileStore.sameCanonicalPath(prev.albumDir, dirs.albumDir) &&
            AtomicFileStore.sameCanonicalPath(prev.pickupDir, dirs.pickupDir) &&
            AtomicFileStore.sameCanonicalPath(prev.dailyTodoDir, dirs.dailyTodoDir) &&
            AtomicFileStore.sameCanonicalPath(prev.neighborsDir, dirs.neighborsDir) &&
            AtomicFileStore.sameCanonicalPath(prev.backpackDir, dirs.backpackDir)
        ) {
            return
        }
        lastDispatchedDirs = dirs
        onSwitchAccountDirs(dirs.fishingDir, dirs.harvestDir, dirs.albumDir)
        onSwitchAccountScopedDirs(dirs)
    }

    private fun effectiveAccountKeyLocked(): String =
        if (multiAccountEnabled) activeAccountKey else DEFAULT_ACCOUNT_KEY

    /**
     * 读取或首次初始化本地 32 字节盐：
     * - 仅在主备文件均不存在 ([AtomicReadResult.NotFound]) 时生成新盐；
     * - 主备双损坏 ([AtomicReadResult.Corrupted]) 时严禁重新生成随机盐覆写，避免旧 `acct_<16hex>` 账本全部失配！
     */
    private fun loadOrCreateSaltLocked(): String? {
        val nowMs = clock()
        // 若此前已检测到盐双损坏隔离且磁盘上仍无新放回的合法盐文件，持续保持拒绝生成新盐，防止二次调用误重建！
        if (saltCorrupted && !saltFile.isFile && !AtomicFileStore.backupFileFor(saltFile).isFile) {
            return null
        }
        return when (
            val read = AtomicFileStore.readText(
                primaryFile = saltFile,
                nowEpochMs = nowMs,
                decoder = ::decodeValidSalt,
            )
        ) {
            is AtomicReadResult.Loaded -> {
                saltCorrupted = false
                if (!AtomicFileStore.backupFileFor(saltFile).isFile) {
                    io.github.huanxin886.petitmeow.core.pi.PiBackupMirror.writeVerifiedMirrorChecked(saltFile, read.value)
                }
                read.value
            }
            is AtomicReadResult.RecoveredFromBackup -> {
                saltCorrupted = false
                Timber.w(read.primaryError, "AccountScopedStats recovered salt from .bak: %s", read.message)
                _lastStorageError.value = read.toErrorInfo(nowMs)
                read.value
            }
            is AtomicReadResult.Corrupted -> {
                saltCorrupted = true
                Timber.e(read.primaryError, "AccountScopedStats salt corruption [%s]: %s", read.errorCode, read.message)
                _lastStorageError.value = read.toErrorInfo(nowMs)
                null
            }
            AtomicReadResult.NotFound -> {
                // 跨重启兜底：若同目录存在已隔离的盐损坏证物且已有历史账号记录，同样严禁默默生成新盐导致失联
                val hasQuarantinedSalt = statsRootDir.listFiles { f ->
                    f.isFile && (
                        f.name.startsWith("$SALT_FILE_NAME.corrupt.") ||
                            f.name.startsWith("$SALT_FILE_NAME.bak.corrupt.")
                        )
                }.orEmpty().isNotEmpty()
                if (hasQuarantinedSalt && accountsByKey.isNotEmpty()) {
                    saltCorrupted = true
                    _lastStorageError.value = StorageErrorInfo(
                        errorCode = io.github.huanxin886.petitmeow.core.storage.StorageErrorCode.DUAL_CORRUPTION,
                        path = saltFile.absolutePath,
                        message = "Refused to regenerate account salt while quarantined corrupt salt exists with ${accountsByKey.size} registered account(s)",
                        timestampMs = nowMs,
                    )
                    return null
                }
                saltCorrupted = false
                val bytes = ByteArray(32)
                SecureRandom().nextBytes(bytes)
                val hex = bytes.toLowerHex()
                val writeRes = AtomicFileStore.writeTextAtomic(
                    target = saltFile,
                    content = hex,
                    maintainBackup = true,
                    existingValidator = { raw -> runCatching { decodeValidSalt(raw) }.isSuccess },
                )
                if (!writeRes.ok) {
                    Timber.e(writeRes.cause, "Failed to persist local account salt [%s]: %s", writeRes.errorCode, writeRes.errorMessage)
                    _lastStorageError.value = writeRes.toErrorInfo(nowMs)
                    return null
                }
                hex
            }
        }
    }

    private fun decodeValidSalt(raw: String): String {
        val trimmed = raw.trim()
        require(trimmed.length >= 32) { "Account salt too short: length=${trimmed.length}" }
        return trimmed
    }

    private fun decodeValidIndex(raw: String): AccountIndexFile {
        val parsed = AccountStatsJson.decodeFromString<AccountIndexFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid account index schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun decodeValidHourly(raw: String): FishingHourlyFile {
        val parsed = AccountStatsJson.decodeFromString<FishingHourlyFile>(raw)
        require(parsed.schemaVersion > 0) { "Invalid hourly stats schemaVersion=${parsed.schemaVersion}" }
        return parsed
    }

    private fun readHourlyOrEmpty(file: File): FishingHourlyFile =
        hourlyGuard.load(targetFile = file, nowMs = clock()) ?: FishingHourlyFile()

    private fun persistIndexLocked(): Boolean = indexGuard.save(
        value = AccountIndexFile(
            schemaVersion = ACCOUNT_INDEX_SCHEMA_VERSION,
            multiAccountEnabled = multiAccountEnabled,
            activeAccountKey = activeAccountKey,
            nextSlotNumber = nextSlotNumber,
            accounts = accountsByKey.values.sortedBy { it.slotNumber },
        ),
        nowMs = clock(),
    )

    private fun persistHourlyLocked(file: File, data: FishingHourlyFile): Boolean =
        hourlyGuard.save(value = data, targetFile = file, nowMs = clock())

    private fun publishLocked() {
        val hasUnrec = File(File(statsRootDir, "accounts"), UNRECOGNIZED_ACCOUNT_KEY).exists() ||
            activeAccountKey == UNRECOGNIZED_ACCOUNT_KEY
        _registryState.value = AccountRegistrySnapshot(
            multiAccountEnabled = multiAccountEnabled,
            activeAccountKey = effectiveAccountKeyLocked(),
            accounts = accountsByKey.values.sortedBy { it.slotNumber },
            hasUnrecognizedData = hasUnrec,
        )
        publishHourlyLocked()
    }

    private fun publishHourlyLocked() {
        val counts = List(24) { idx -> currentHourly.hourlyCounts.getOrNull(idx) ?: 0 }
        var bestHour: Int? = null
        var bestVal = 0
        for (h in 0 until 24) {
            if (counts[h] > bestVal) {
                bestVal = counts[h]
                bestHour = h
            }
        }
        _hourlyState.value = FishingHourlySnapshot(
            hourlyCounts = counts,
            bestHour = bestHour,
            bestHourCount = bestVal,
            lastCatch = currentHourly.lastCatch,
            updatedAtMs = currentHourly.updatedAtMs,
        )
    }

    companion object {
        const val DEFAULT_ACCOUNT_KEY = "default"
        const val UNRECOGNIZED_ACCOUNT_KEY = "unrecognized"
        const val DEFAULT_ALBUM_DIR_NAME = "album_default"
        const val DEFAULT_PICKUP_DIR_NAME = "pickup_default"
        const val DEFAULT_DAILY_TODO_DIR_NAME = "daily_todo_default"
        const val DEFAULT_NEIGHBORS_DIR_NAME = "neighbors_default"
        const val DEFAULT_BACKPACK_DIR_NAME = "backpack_default"
        const val INDEX_FILE_NAME = "account_index.json"
        const val SALT_FILE_NAME = "account_salt.bin"
        const val HOURLY_FILE_NAME = "hourly_stats.json"
        const val AVATAR_FILE_NAME = "avatar.png"
        const val MAX_ALIAS_LENGTH = 24
        const val MAX_AVATAR_ICON_NAME_LENGTH = 48
        const val PHASE_ACCOUNT_UID = "account_uid"
        const val PHASE_ACCOUNT_UID_LEGACY = "account_uid_detected"

        private val VALID_ACCOUNT_KEY_REGEX = Regex("^acct_[0-9a-f]{16}$")
        private val ACCEPTED_UID_STATUSES = setOf("ok", "valid", "detected", "success", "recognized")

        /** 对齐上游 #731：仅接受精确 9 位纯 ASCII 数字，校验在哈希之前完成。 */
        fun isValidGameUid(raw: String?): Boolean {
            val s = raw?.trim() ?: return false
            if (s.length != 9) return false
            for (ch in s) {
                if (ch !in '0'..'9') return false
            }
            return true
        }

        fun isValidAccountKey(key: String?): Boolean =
            key != null && VALID_ACCOUNT_KEY_REGEX.matches(key)

        /** 计算本地加盐 SHA-256 账号键（`acct_<16hex>`），仅接受已通过 9 位校验的 UID。 */
        fun computeSaltedAccountKey(uid: String, saltHex: String): String {
            require(isValidGameUid(uid)) { "UID must be exact 9 ASCII digits" }
            return "acct_${sha256ShortHex("$saltHex:$uid", 16)}"
        }

        private fun sanitizeKey(key: String): String =
            key.filter { it.isLetterOrDigit() || it == '_' || it == '-' }.ifEmpty { DEFAULT_ACCOUNT_KEY }

        private fun sanitizeLoadedEntry(entry: AccountProfileEntry): AccountProfileEntry {
            val safeAvatarFile = if (entry.avatarFileName == AVATAR_FILE_NAME) AVATAR_FILE_NAME else ""
            val safeIconName = entry.avatarIconName.trim().take(MAX_AVATAR_ICON_NAME_LENGTH)
            val safeToken = entry.avatarToken.coerceAtLeast(0L)
            return if (
                safeAvatarFile == entry.avatarFileName &&
                safeIconName == entry.avatarIconName &&
                safeToken == entry.avatarToken
            ) {
                entry
            } else {
                entry.copy(
                    avatarFileName = safeAvatarFile,
                    avatarIconName = safeIconName,
                    avatarToken = safeToken,
                )
            }
        }
    }
}
