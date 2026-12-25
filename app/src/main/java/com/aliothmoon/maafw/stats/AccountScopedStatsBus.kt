package com.aliothmoon.maafw.stats

import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.time.ZoneId
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import timber.log.Timber

const val ACCOUNT_INDEX_SCHEMA_VERSION = 1

val AccountStatsJson: Json = AppJson.DefaultEncoded

/** 单个游戏账号索引项：仅存本地加盐哈希键、用户别名与头像元数据，严禁保存明文 UID。 */
@Serializable
data class AccountProfileEntry(
    val accountKey: String,
    val slotNumber: Int,
    val alias: String = "",
    val createdAtMs: Long = 0L,
    val lastSeenAtMs: Long = 0L,
    val avatarFileName: String = "",
    val avatarIconName: String = "",
    val avatarToken: Long = 0L,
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

data class AccountScopedDirs(
    val accountKey: String,
    val fishingDir: File,
    val harvestDir: File,
    val albumDir: File,
    val pickupDir: File,
    val dailyTodoDir: File,
    val neighborsDir: File,
    val backpackDir: File = File(neighborsDir.parentFile ?: neighborsDir, AccountScopedStats.DEFAULT_BACKPACK_DIR_NAME),
)

data class AccountRegistrySnapshot(
    val multiAccountEnabled: Boolean = true,
    val activeAccountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
    val accounts: List<AccountProfileEntry> = emptyList(),
    val hasUnrecognizedData: Boolean = false,
)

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
        onSwitchAccountScopedDirs: (AccountScopedDirs) -> Unit = {},
        onFirstRealAccountCreated: (accountKey: String, fishingDir: File, harvestDir: File, albumDir: File) -> Unit = { _, _, _, _ -> },
    ): AccountScopedStats {
        val created = AccountScopedStats(
            statsRootDir = statsRootDir,
            legacyFishingDir = legacyFishingDir,
            legacyHarvestDir = legacyHarvestDir,
            clock = clock,
            zoneId = zoneId,
            isRunActive = isRunActive,
            onSwitchAccountDirs = onSwitchAccountDirs,
            onSwitchAccountScopedDirs = onSwitchAccountScopedDirs,
            onFirstRealAccountCreated = onFirstRealAccountCreated,
        )
        synchronized(lock) {
            manager = created
            syncFlowsLocked(created)
        }
        return created
    }

    fun reload(): Boolean = synchronized(lock) {
        val active = manager ?: return false
        val ok = active.reload()
        syncFlowsLocked(active)
        ok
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

    fun setMultiAccountEnabled(enabled: Boolean): Boolean = synchronized(lock) {
        val active = manager ?: return true
        val applied = active.setMultiAccountEnabled(enabled)
        syncFlowsLocked(active)
        applied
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

    fun updateAccountProfile(
        accountKey: String,
        newAlias: String,
        avatarFileName: String,
        avatarIconName: String,
        avatarToken: Long,
    ): Boolean = synchronized(lock) {
        val active = manager ?: return false
        val ok = active.updateAccountProfile(
            accountKey = accountKey,
            newAlias = newAlias,
            avatarFileName = avatarFileName,
            avatarIconName = avatarIconName,
            avatarToken = avatarToken,
        )
        syncFlowsLocked(active)
        ok
    }

    fun accountAvatarFile(accountKey: String): File? = synchronized(lock) {
        manager?.accountAvatarFile(accountKey)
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
