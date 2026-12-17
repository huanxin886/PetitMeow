package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import java.io.File
import java.nio.file.AtomicMoveNotSupportedException
import java.nio.file.Files
import java.nio.file.StandardCopyOption
import java.security.MessageDigest
import java.security.SecureRandom
import java.time.Instant
import java.time.ZoneId
import java.util.concurrent.atomic.AtomicLong
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import timber.log.Timber

const val ACCOUNT_INDEX_SCHEMA_VERSION = 1

val AccountStatsJson: Json = Json {
    ignoreUnknownKeys = true
    encodeDefaults = true
}

/** 单个游戏账号索引项：仅存本地加盐哈希键与用户别名，严禁保存明文 UID。 */
@Serializable
data class AccountProfileEntry(
    val accountKey: String,
    val slotNumber: Int,
    val alias: String = "",
    val createdAtMs: Long = 0L,
    val lastSeenAtMs: Long = 0L,
)

@Serializable
data class AccountIndexFile(
    val schemaVersion: Int = ACCOUNT_INDEX_SCHEMA_VERSION,
    val multiAccountEnabled: Boolean = true,
    val activeAccountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val nextSlotNumber: Int = 1,
    val accounts: List<AccountProfileEntry> = emptyList(),
)

/** 最近一条渔获记录（供统计页与通知卡片展示，不含任何 UID 信息）。 */
@Serializable
data class LastCatchRecord(
    val fishName: String,
    val rarity: String = "normal",
    val isRadiant: Boolean = false,
    val isNew: Boolean = false,
    val mode: String = "spot",
    val timestampMs: Long = 0L,
)

/** 24 小时分时段统计桶与最近渔获持久化文件。 */
@Serializable
data class FishingHourlyFile(
    val schemaVersion: Int = 1,
    val updatedAtMs: Long = 0L,
    val hourlyCounts: List<Int> = List(24) { 0 },
    val lastCatch: LastCatchRecord? = null,
)

data class FishingHourlySnapshot(
    val hourlyCounts: List<Int> = List(24) { 0 },
    val bestHour: Int? = null,
    val bestHourCount: Int = 0,
    val lastCatch: LastCatchRecord? = null,
    val updatedAtMs: Long = 0L,
) {
    companion object {
        val EMPTY = FishingHourlySnapshot()
    }
}

data class AccountRegistrySnapshot(
    val multiAccountEnabled: Boolean = true,
    val activeAccountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val accounts: List<AccountProfileEntry> = emptyList(),
    val hasUnrecognizedData: Boolean = false,
)

/**
 * 多游戏账号分账路由、24 小时时段统计与最后一条渔获管理器。
 *
 * 隐私硬约束：
 * 1. UID 仅在设备本地校验与加盐哈希，永不出设备、永不落盘、永不写日志/遥测/通知/截图；
 * 2. 严格 9 位纯 ASCII 数字校验（对齐上游 #731），拒绝过短/过长/非数字/截断误识；
 * 3. 识别失败或疑似截断的 UID 统一归入 [UNRECOGNIZED_ACCOUNT_KEY]，绝不新建账号账本；
 * 4. 关闭多账号开关后跳过 UID 建档，统一写入默认账本，并带单调代次防抖防止并发竞态。
 */
class AccountScopedStats(
    private val statsRootDir: File,
    private val legacyFishingDir: File = File(statsRootDir.parentFile ?: statsRootDir, "fishing_stats"),
    private val legacyHarvestDir: File = File(statsRootDir.parentFile ?: statsRootDir, "harvest_stats"),
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: ZoneId = ZoneId.systemDefault(),
    private val isRunActive: () -> Boolean = { false },
    private val onSwitchAccountDirs: (fishingDir: File, harvestDir: File, albumDir: File) -> Unit = { _, _, _ -> },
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

    private val _registryState = MutableStateFlow(AccountRegistrySnapshot())
    val registryState: StateFlow<AccountRegistrySnapshot> = _registryState.asStateFlow()

    private val _hourlyState = MutableStateFlow(FishingHourlySnapshot.EMPTY)
    val hourlyState: StateFlow<FishingHourlySnapshot> = _hourlyState.asStateFlow()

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
            File(statsRootDir, "album_default")
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), "album")
        }

    fun hourlyFileFor(accountKey: String): File =
        if (accountKey == DEFAULT_ACCOUNT_KEY) {
            File(statsRootDir, HOURLY_FILE_NAME)
        } else {
            File(File(File(statsRootDir, "accounts"), sanitizeKey(accountKey)), HOURLY_FILE_NAME)
        }

    fun activeAccountKey(): String = synchronized(lock) { effectiveAccountKeyLocked() }

    /** 获取或生成本地随机 32 字节盐值（仅存于私有目录，永不导出）。 */
    fun getOrCreateSaltHex(): String = synchronized(lock) {
        loadOrCreateSaltLocked()
    }

    /** 确保本地盐文件已初始化并返回路径（供本机 Agent 共享同一盐值）。 */
    fun ensureSaltFile(): File = synchronized(lock) {
        loadOrCreateSaltLocked()
        saltFile
    }

    fun reload() {
        synchronized(lock) {
            accountsByKey.clear()
            val parsed = readIndexOrNull(indexFile)
            if (parsed != null && parsed.schemaVersion > 0) {
                multiAccountEnabled = parsed.multiAccountEnabled
                nextSlotNumber = parsed.nextSlotNumber.coerceAtLeast(1)
                for (entry in parsed.accounts) {
                    if (isValidAccountKey(entry.accountKey)) {
                        accountsByKey[entry.accountKey] = entry
                    }
                }
                activeAccountKey = when {
                    !multiAccountEnabled -> DEFAULT_ACCOUNT_KEY
                    parsed.activeAccountKey == DEFAULT_ACCOUNT_KEY -> DEFAULT_ACCOUNT_KEY
                    parsed.activeAccountKey == UNRECOGNIZED_ACCOUNT_KEY -> UNRECOGNIZED_ACCOUNT_KEY
                    accountsByKey.containsKey(parsed.activeAccountKey) -> parsed.activeAccountKey
                    else -> DEFAULT_ACCOUNT_KEY
                }
            } else {
                multiAccountEnabled = true
                activeAccountKey = DEFAULT_ACCOUNT_KEY
                nextSlotNumber = 1
            }
            val effective = effectiveAccountKeyLocked()
            currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
            publishLocked()
            onSwitchAccountDirs(fishingDirFor(effective), harvestDirFor(effective), albumDirFor(effective))
        }
    }

    /**
     * 切换「启用多账号统计」开关（对齐上游 #731 `b91ca8d6`）。
     * 采用单调代次防抖：后发起的切换始终覆盖较早的并发调用，避免开关闪烁或回弹。
     */
    fun setMultiAccountEnabled(enabled: Boolean): Long {
        val gen = toggleGeneration.incrementAndGet()
        synchronized(lock) {
            if (gen < toggleGeneration.get()) return gen
            if (multiAccountEnabled == enabled) return gen
            multiAccountEnabled = enabled
            if (!enabled) {
                activeAccountKey = DEFAULT_ACCOUNT_KEY
            }
            val effective = effectiveAccountKeyLocked()
            currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
            persistIndexLocked()
            publishLocked()
            onSwitchAccountDirs(fishingDirFor(effective), harvestDirFor(effective), albumDirFor(effective))
        }
        return gen
    }

    /**
     * 识别到游戏内原始 UID 时的本地入口：
     * - 多账号关闭时直接返回 [DEFAULT_ACCOUNT_KEY]，不建档；
     * - 非精确 9 位纯数字（含截断/杂字）归入 [UNRECOGNIZED_ACCOUNT_KEY]，不新建账号；
     * - 合法 9 位 UID 经本地加盐 SHA-256 哈希后路由到独立账本，明文立即丢弃。
     */
    fun onRawUidDetected(rawUid: String?): String = synchronized(lock) {
        if (!multiAccountEnabled) return DEFAULT_ACCOUNT_KEY
        val trimmed = rawUid?.trim().orEmpty()
        if (!isValidGameUid(trimmed)) {
            switchToKeyLocked(UNRECOGNIZED_ACCOUNT_KEY)
            return UNRECOGNIZED_ACCOUNT_KEY
        }
        val salt = loadOrCreateSaltLocked()
        val key = computeSaltedAccountKey(trimmed, salt)
        registerAndSwitchHashLocked(key)
    }

    /** 接收 C++ 侧已完成 9 位校验与本地加盐哈希的 `acct_<16hex>` 键，全程零明文跨进程传递。 */
    fun onSaltedAccountHashDetected(accountHash: String?): String = synchronized(lock) {
        if (!multiAccountEnabled) return DEFAULT_ACCOUNT_KEY
        val key = accountHash?.trim().orEmpty()
        if (!isValidAccountKey(key)) {
            switchToKeyLocked(UNRECOGNIZED_ACCOUNT_KEY)
            return UNRECOGNIZED_ACCOUNT_KEY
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
        val cleaned = newAlias.trim().take(24)
        accountsByKey[accountKey] = existing.copy(alias = cleaned)
        persistIndexLocked()
        publishLocked()
        true
    }

    /**
     * 移除指定账号并清理其全部统计与图鉴账本（对齐上游 #731）。
     * 若移除的是当前活跃账号，清空当前绑定并切回默认档案，等待下次识别自动重建。
     */
    fun removeAccount(accountKey: String): Boolean = synchronized(lock) {
        if (accountKey == DEFAULT_ACCOUNT_KEY) return false
        if (isRunActive() && accountKey == activeAccountKey) return false
        val isUnrecognized = accountKey == UNRECOGNIZED_ACCOUNT_KEY
        val existed = if (isUnrecognized) {
            File(File(statsRootDir, "accounts"), UNRECOGNIZED_ACCOUNT_KEY).exists()
        } else {
            accountsByKey.remove(accountKey) != null
        }
        val accountDir = File(File(statsRootDir, "accounts"), sanitizeKey(accountKey))
        val deletedDir = if (accountDir.exists()) accountDir.deleteRecursively() else false

        if (activeAccountKey == accountKey) {
            activeAccountKey = DEFAULT_ACCOUNT_KEY
            val effective = effectiveAccountKeyLocked()
            currentHourly = readHourlyOrEmpty(hourlyFileFor(effective))
            onSwitchAccountDirs(fishingDirFor(effective), harvestDirFor(effective), albumDirFor(effective))
        }
        persistIndexLocked()
        publishLocked()
        existed || deletedDir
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
        currentHourly = FishingHourlyFile(schemaVersion = 1, updatedAtMs = clock())
        val ok = persistHourlyLocked(hourlyFileFor(effective), currentHourly)
        publishHourlyLocked()
        ok
    }

    fun onMetric(payload: ParsedMetricPayload) {
        when (payload.phase) {
            PHASE_ACCOUNT_UID, PHASE_ACCOUNT_UID_LEGACY -> {
                val hash = payload.extras["account_hash"] ?: payload.extras["account_key"]
                if (!hash.isNullOrBlank()) {
                    onSaltedAccountHashDetected(hash)
                } else {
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
            onSwitchAccountDirs(fishingDirFor(effective), harvestDirFor(effective), albumDirFor(effective))
        }
        persistIndexLocked()
        publishLocked()
    }

    private fun effectiveAccountKeyLocked(): String =
        if (multiAccountEnabled) activeAccountKey else DEFAULT_ACCOUNT_KEY

    private fun loadOrCreateSaltLocked(): String {
        if (saltFile.exists()) {
            val existing = runCatching { saltFile.readText(Charsets.UTF_8).trim() }.getOrNull()
            if (!existing.isNullOrBlank() && existing.length >= 32) {
                return existing
            }
        }
        val bytes = ByteArray(32)
        SecureRandom().nextBytes(bytes)
        val hex = bytes.joinToString("") { "%02x".format(it) }
        runCatching {
            if (!statsRootDir.exists()) statsRootDir.mkdirs()
            saltFile.writeText(hex, Charsets.UTF_8)
        }.onFailure { err ->
            Timber.w(err, "Failed to persist local account salt")
        }
        return hex
    }

    private fun readIndexOrNull(file: File): AccountIndexFile? {
        if (!file.exists()) return null
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            if (raw.isBlank()) null else AccountStatsJson.decodeFromString<AccountIndexFile>(raw)
        }.onFailure { err ->
            Timber.w(err, "Failed to read account index")
        }.getOrNull()
    }

    private fun readHourlyOrEmpty(file: File): FishingHourlyFile {
        if (!file.exists()) return FishingHourlyFile()
        return runCatching {
            val raw = file.readText(Charsets.UTF_8)
            if (raw.isBlank()) FishingHourlyFile() else AccountStatsJson.decodeFromString<FishingHourlyFile>(raw)
        }.getOrDefault(FishingHourlyFile())
    }

    private fun persistIndexLocked(): Boolean = writeAtomicJson(
        target = indexFile,
        content = AccountStatsJson.encodeToString(
            AccountIndexFile.serializer(),
            AccountIndexFile(
                schemaVersion = ACCOUNT_INDEX_SCHEMA_VERSION,
                multiAccountEnabled = multiAccountEnabled,
                activeAccountKey = activeAccountKey,
                nextSlotNumber = nextSlotNumber,
                accounts = accountsByKey.values.sortedBy { it.slotNumber },
            ),
        ),
    )

    private fun persistHourlyLocked(file: File, data: FishingHourlyFile): Boolean = writeAtomicJson(
        target = file,
        content = AccountStatsJson.encodeToString(FishingHourlyFile.serializer(), data),
    )

    private fun writeAtomicJson(target: File, content: String): Boolean = runCatching {
        val parent = target.parentFile
        if (parent != null && !parent.exists()) parent.mkdirs()
        val tmp = File(parent, "${target.name}.tmp")
        tmp.writeText(content, Charsets.UTF_8)
        try {
            Files.move(
                tmp.toPath(),
                target.toPath(),
                StandardCopyOption.REPLACE_EXISTING,
                StandardCopyOption.ATOMIC_MOVE,
            )
        } catch (_: AtomicMoveNotSupportedException) {
            Files.move(tmp.toPath(), target.toPath(), StandardCopyOption.REPLACE_EXISTING)
        }
        true
    }.onFailure { err ->
        Timber.w(err, "Failed to persist stats json %s", target.name)
    }.getOrDefault(false)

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
        const val INDEX_FILE_NAME = "account_index.json"
        const val SALT_FILE_NAME = "account_salt.bin"
        const val HOURLY_FILE_NAME = "hourly_stats.json"
        const val PHASE_ACCOUNT_UID = "account_uid"
        const val PHASE_ACCOUNT_UID_LEGACY = "account_uid_detected"

        private val VALID_ACCOUNT_KEY_REGEX = Regex("^acct_[0-9a-f]{16}$")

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
            val digest = MessageDigest.getInstance("SHA-256")
                .digest("$saltHex:$uid".toByteArray(Charsets.UTF_8))
            val hex = digest.joinToString("") { "%02x".format(it) }
            return "acct_${hex.take(16)}"
        }

        private fun sanitizeKey(key: String): String =
            key.filter { it.isLetterOrDigit() || it == '_' || it == '-' }.ifEmpty { DEFAULT_ACCOUNT_KEY }
    }
}

/** 进程级多账号分账与时段统计总线。 */
object AccountScopedStatsBus {
    private val lock = Any()
    private var manager: AccountScopedStats? = null

    private val _registryState = MutableStateFlow(AccountRegistrySnapshot())
    val registryState: StateFlow<AccountRegistrySnapshot> = _registryState.asStateFlow()

    private val _hourlyState = MutableStateFlow(FishingHourlySnapshot.EMPTY)
    val hourlyState: StateFlow<FishingHourlySnapshot> = _hourlyState.asStateFlow()

    fun initialize(
        statsRootDir: File,
        legacyFishingDir: File,
        legacyHarvestDir: File,
        clock: () -> Long = System::currentTimeMillis,
        zoneId: ZoneId = ZoneId.systemDefault(),
        isRunActive: () -> Boolean = { false },
        onSwitchAccountDirs: (fishingDir: File, harvestDir: File, albumDir: File) -> Unit = { _, _, _ -> },
    ): AccountScopedStats {
        val created = AccountScopedStats(
            statsRootDir = statsRootDir,
            legacyFishingDir = legacyFishingDir,
            legacyHarvestDir = legacyHarvestDir,
            clock = clock,
            zoneId = zoneId,
            isRunActive = isRunActive,
            onSwitchAccountDirs = onSwitchAccountDirs,
        )
        synchronized(lock) {
            manager = created
            syncFlowsLocked(created)
        }
        return created
    }

    fun onMetric(payload: ParsedMetricPayload) {
        synchronized(lock) {
            val active = manager ?: return
            runCatching {
                active.onMetric(payload)
                syncFlowsLocked(active)
            }.onFailure { err ->
                Timber.w(err, "AccountScopedStatsBus.onMetric failed for phase=%s", payload.phase)
            }
        }
    }

    fun setMultiAccountEnabled(enabled: Boolean) {
        synchronized(lock) {
            val active = manager ?: return
            active.setMultiAccountEnabled(enabled)
            syncFlowsLocked(active)
        }
    }

    fun selectAccount(accountKey: String): Boolean = synchronized(lock) {
        val active = manager ?: return false
        val ok = active.selectAccount(accountKey)
        syncFlowsLocked(active)
        ok
    }

    fun renameAccount(accountKey: String, newAlias: String): Boolean = synchronized(lock) {
        val active = manager ?: return false
        val ok = active.renameAccount(accountKey, newAlias)
        syncFlowsLocked(active)
        ok
    }

    fun removeAccount(accountKey: String): Boolean = synchronized(lock) {
        val active = manager ?: return false
        val ok = active.removeAccount(accountKey)
        syncFlowsLocked(active)
        ok
    }

    fun currentManager(): AccountScopedStats? = synchronized(lock) { manager }

    fun ensureSaltFile(): File? = synchronized(lock) { manager?.ensureSaltFile() }

    private fun syncFlowsLocked(active: AccountScopedStats) {
        _registryState.value = active.registryState.value
        _hourlyState.value = active.hourlyState.value
    }

    internal fun resetForTest() {
        synchronized(lock) {
            manager = null
            _registryState.value = AccountRegistrySnapshot()
            _hourlyState.value = FishingHourlySnapshot.EMPTY
        }
    }
}
