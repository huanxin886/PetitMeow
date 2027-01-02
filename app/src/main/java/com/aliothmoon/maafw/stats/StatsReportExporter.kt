package com.aliothmoon.maafw.stats

import android.content.Context
import android.content.Intent
import android.net.Uri
import android.provider.DocumentsContract
import androidx.core.content.FileProvider
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import java.io.File
import java.io.IOException
import java.nio.charset.StandardCharsets
import java.time.ZoneId
import java.util.Locale
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber

/** 统计 JSON 文件导出范围。 */
enum class StatsExportScope(val wire: String) {
    UNIFIED("unified"),
    FISH("fish"),
    SHORE("shore"),
    INSECT("insect"),
}

/** 鱼种水域栖息地筛选维度（严格对齐 `harvest_catalog.json` 全部 5 类鱼种水域）。 */
enum class FishWaterHabitatFilter(val wire: String) {
    ALL("all"),
    SEA("sea"),
    RIVER("river"),
    HIGH_LAKE("highlake"),
    LOW_LAKE("lowlake"),
    WATERFALL("waterfall"),
    UNCLASSIFIED("unclassified"),
}

/** 鱼种地图区域筛选维度（对齐 `harvest_catalog.json` `where` 字段）。 */
enum class FishRegionFilter(val wire: String) {
    ALL("all"),
    HOME("home"),
    HEXIA("hexia"),
    TAFA("tafa"),
    STARSEA("starsea"),
}

/** 鱼种水域 + 区域组合筛选状态。 */
data class FishLocationFilterState(
    val habitat: FishWaterHabitatFilter = FishWaterHabitatFilter.ALL,
    val region: FishRegionFilter = FishRegionFilter.ALL,
) {
    val isFiltered: Boolean
        get() = habitat != FishWaterHabitatFilter.ALL || region != FishRegionFilter.ALL

    companion object {
        val DEFAULT = FishLocationFilterState()
    }
}

/** 水域筛选后的稀有度与焕彩汇总。 */
data class WaterFilteredRaritySummary(
    val totalCatches: Int = 0,
    val speciesCount: Int = 0,
    val goldCatches: Int = 0,
    val purpleCatches: Int = 0,
    val normalCatches: Int = 0,
    val radiantCatches: Int = 0,
)

/** 点击统计页鱼种后直跳生物图鉴的目标载体。 */
data class FishHandbookJumpTarget(
    val speciesId: String,
    val canonicalName: String,
    val kind: HarvestKind,
    val habitat: String,
    val where: String,
)

/**
 * 鱼种水域栖息地筛选与图鉴直跳解析引擎（纯 Kotlin，复用 [HarvestCatalog] 与 [FishRarityCatalog]）。
 */
object FishHabitatFilterEngine {

    fun resolveSpeciesSpec(speciesName: String, catalog: HarvestCatalog): HarvestSpeciesSpec? {
        val canonical = FishRarityCatalog.canonicalDisplayName(speciesName)
        if (canonical.isEmpty()) return null
        return catalog.findByNameOrAlias(canonical)
            ?: catalog.findByNameOrAlias(speciesName)
    }

    fun matchesLocation(
        speciesName: String,
        filter: FishLocationFilterState,
        catalog: HarvestCatalog,
    ): Boolean {
        if (!filter.isFiltered) return true
        val spec = resolveSpeciesSpec(speciesName, catalog)
        val normHabitat = spec?.habitat?.trim()?.lowercase(Locale.ROOT).orEmpty()
        val normWhere = spec?.where?.trim()?.lowercase(Locale.ROOT).orEmpty()

        val habitatOk = when (filter.habitat) {
            FishWaterHabitatFilter.ALL -> true
            FishWaterHabitatFilter.UNCLASSIFIED -> normHabitat.isEmpty()
            else -> normHabitat == filter.habitat.wire
        }
        if (!habitatOk) return false

        return when (filter.region) {
            FishRegionFilter.ALL -> true
            FishRegionFilter.STARSEA -> normWhere == "starsea" || normWhere.startsWith("starsea-")
            else -> normWhere == filter.region.wire
        }
    }

    fun filterSpecies(
        items: List<SpeciesStatItem>,
        filter: FishLocationFilterState,
        catalog: HarvestCatalog,
    ): List<SpeciesStatItem> {
        if (!filter.isFiltered) return items
        return items.filter { item -> matchesLocation(item.name, filter, catalog) }
    }

    fun countUnclassified(
        items: List<SpeciesStatItem>,
        catalog: HarvestCatalog,
    ): Int = items.count { item ->
        val spec = resolveSpeciesSpec(item.name, catalog)
        spec == null || spec.habitat.isBlank()
    }

    fun summarizeFilteredRarity(items: List<SpeciesStatItem>): WaterFilteredRaritySummary {
        var total = 0
        var gold = 0
        var purple = 0
        var normal = 0
        var radiant = 0
        for (item in items) {
            val c = item.count.coerceAtLeast(0)
            total += c
            radiant += item.radiantCount.coerceIn(0, c)
            when (item.rarity) {
                FishRarity.GOLD -> gold += c
                FishRarity.PURPLE -> purple += c
                FishRarity.NORMAL, FishRarity.UNKNOWN -> normal += c
            }
        }
        return WaterFilteredRaritySummary(
            totalCatches = total,
            speciesCount = items.size,
            goldCatches = gold,
            purpleCatches = purple,
            normalCatches = normal,
            radiantCatches = radiant,
        )
    }

    fun resolveHandbookTarget(
        speciesName: String,
        catalog: HarvestCatalog,
    ): FishHandbookJumpTarget? {
        val spec = resolveSpeciesSpec(speciesName, catalog) ?: return null
        return FishHandbookJumpTarget(
            speciesId = spec.id,
            canonicalName = spec.name,
            kind = spec.harvestKind,
            habitat = spec.habitat,
            where = spec.where,
        )
    }
}

// ============================================================================
// 脱敏统计 JSON 报告数据结构（严格零明文 UID、零设备路径、零未识别原始 OCR 聊天文本）
// ============================================================================

@Serializable
data class SanitizedFishingSessionExport(
    @SerialName("session_id") val sessionId: String,
    @SerialName("day_key") val dayKey: String,
    val mode: String,
    @SerialName("started_at_ms") val startedAtMs: Long,
    @SerialName("ended_at_ms") val endedAtMs: Long? = null,
    @SerialName("duration_secs") val durationSecs: Long,
    val status: String,
    val casts: Int,
    val catches: Int,
    @SerialName("gold_rarity_catches") val goldRarityCatches: Int,
    @SerialName("purple_rarity_catches") val purpleRarityCatches: Int,
    @SerialName("normal_rarity_catches") val normalRarityCatches: Int,
    @SerialName("radiant_catches") val radiantCatches: Int,
    @SerialName("new_catches") val newCatches: Int,
    val eats: Int,
    val escaped: Int,
    val timeouts: Int,
    @SerialName("fish_counts") val fishCounts: Map<String, Int>,
    @SerialName("radiant_fish_counts") val radiantFishCounts: Map<String, Int>,
)

@Serializable
data class SanitizedFishingExportSection(
    @SerialName("active_days") val activeDays: Int,
    @SerialName("total_sessions") val totalSessions: Int,
    @SerialName("total_casts") val totalCasts: Int,
    @SerialName("total_catches") val totalCatches: Int,
    @SerialName("gold_rarity_catches") val goldRarityCatches: Int,
    @SerialName("purple_rarity_catches") val purpleRarityCatches: Int,
    @SerialName("normal_rarity_catches") val normalRarityCatches: Int,
    @SerialName("radiant_catches") val radiantCatches: Int,
    @SerialName("new_catches") val newCatches: Int,
    @SerialName("total_duration_secs") val totalDurationSecs: Long,
    @SerialName("estimated_catches_per_hour") val estimatedCatchesPerHour: Double,
    @SerialName("best_catches_per_hour") val bestCatchesPerHour: Double,
    @SerialName("catch_rate_pct") val catchRatePct: Double,
    @SerialName("species_breakdown") val speciesBreakdown: List<SpeciesStatItem>,
    @SerialName("by_mode") val byMode: Map<String, FishingModeStats>,
    val sessions: List<SanitizedFishingSessionExport>,
)

@Serializable
data class SanitizedHarvestSessionExport(
    @SerialName("session_id") val sessionId: String,
    @SerialName("day_key") val dayKey: String,
    val kind: String,
    @SerialName("started_at_ms") val startedAtMs: Long,
    @SerialName("ended_at_ms") val endedAtMs: Long? = null,
    @SerialName("duration_secs") val durationSecs: Long,
    val status: String,
    @SerialName("total_count") val totalCount: Int,
    @SerialName("gold_count") val goldCount: Int,
    @SerialName("purple_count") val purpleCount: Int,
    @SerialName("normal_count") val normalCount: Int,
    @SerialName("radiant_count") val radiantCount: Int,
    @SerialName("new_count") val newCount: Int,
    @SerialName("tongs_caught") val tongsCaught: Int,
    @SerialName("shells_picked") val shellsPicked: Int,
    @SerialName("corals_picked") val coralsPicked: Int,
    @SerialName("species_counts") val speciesCounts: Map<String, Int>,
    @SerialName("radiant_species_counts") val radiantSpeciesCounts: Map<String, Int>,
)

@Serializable
data class SanitizedHarvestExportSection(
    val kind: String,
    @SerialName("active_days") val activeDays: Int,
    @SerialName("session_count") val sessionCount: Int,
    @SerialName("total_count") val totalCount: Int,
    @SerialName("gold_count") val goldCount: Int,
    @SerialName("purple_count") val purpleCount: Int,
    @SerialName("normal_count") val normalCount: Int,
    @SerialName("radiant_count") val radiantCount: Int,
    @SerialName("new_count") val newCount: Int,
    @SerialName("duration_secs") val durationSecs: Long,
    @SerialName("tongs_caught") val tongsCaught: Int,
    @SerialName("shells_picked") val shellsPicked: Int,
    @SerialName("corals_picked") val coralsPicked: Int,
    @SerialName("estimated_yield_per_hour") val estimatedYieldPerHour: Double,
    @SerialName("species_counts") val speciesCounts: Map<String, Int>,
    @SerialName("radiant_species_counts") val radiantSpeciesCounts: Map<String, Int>,
    @SerialName("hourly_counts") val hourlyCounts: List<Int>,
    val sessions: List<SanitizedHarvestSessionExport>,
)

@Serializable
data class SanitizedStatsExportReport(
    @SerialName("schema_version") val schemaVersion: Int = EXPORT_SCHEMA_VERSION,
    val scope: String,
    @SerialName("exported_at_ms") val exportedAtMs: Long,
    @SerialName("day_key") val dayKey: String,
    @SerialName("account_key") val accountKey: String,
    @SerialName("account_label") val accountLabel: String,
    val fishing: SanitizedFishingExportSection? = null,
    val shore: SanitizedHarvestExportSection? = null,
    val insect: SanitizedHarvestExportSection? = null,
) {
    companion object {
        const val EXPORT_SCHEMA_VERSION = 1
    }
}

/** 单账号安全清理模式。 */
enum class AccountClearMode {
    /** 仅清空该账号的钓鱼、赶海/捕虫与时段统计账本，保留账号槽位与自定义别名。 */
    CLEAR_STATS_ONLY,

    /** 彻底移除该哈希账号条目并删除其全部本地账本目录（默认账号受保护不可彻底移除）。 */
    REMOVE_ACCOUNT_COMPLETELY,
}

/** 可供 UI 确认弹窗展示的脱敏单账号清理目标。 */
data class ClearableAccountTarget(
    val accountKey: String,
    val maskedKeyTag: String,
    val displayLabel: String,
    val slotNumber: Int?,
    val isDefault: Boolean,
    val canRemoveCompletely: Boolean,
)

/** 单账号清理执行结果。 */
data class AccountClearResult(
    val ok: Boolean,
    val accountKey: String,
    val mode: AccountClearMode,
    val blockedByActiveRun: Boolean = false,
    val error: String? = null,
)

/**
 * 统计统一 JSON 报告导出与按哈希账号键安全清理服务。
 *
 * 隐私与安全约束：
 * 1. 导出报告严禁包含明文 UID、盐值、设备路径、runId 或未识别原始 OCR 文本；
 * 2. 清理单账号仅接受经本地校验的哈希账号键（`acct_<16hex>` / `default` / `unrecognized`），
 *    支持在内存层将用户输入 9 位 UID 经本地加盐哈希后匹配目标账号并立即丢弃明文；
 * 3. 运行中严格阻断清理/移除当前活跃账号，防止账本串写与状态撕裂。
 */
object StatsReportExporter {

    private const val SHARE_CACHE_SUBDIR = "stats_exports"
    private const val MAX_RETAINED_SHARE_FILES = 5
    private val PrettyJson = AppJson.Pretty
    // 用数字负向环视替代 \b，防止下划线或字母紧贴 9 位 UID 时（如 MyUID_123456789、uid123456789）绕过脱敏。
    private val RAW_UID_PATTERN = Regex("""(?<!\d)\d{9}(?!\d)""")

    /** 构造已脱敏的钓鱼 / 赶海 / 捕虫统一 JSON 报告对象。 */
    fun buildSanitizedReport(
        fishingSnapshot: FishingLedgerSnapshot,
        harvestSnapshot: HarvestLedgerSnapshot,
        accountKey: String = AccountScopedStats.DEFAULT_ACCOUNT_KEY,
        accountAlias: String = "",
        slotNumber: Int? = null,
        scope: StatsExportScope = StatsExportScope.UNIFIED,
        catalog: HarvestCatalog = HarvestCatalog.EMPTY,
        nowMs: Long = System.currentTimeMillis(),
        zoneId: ZoneId = ZoneId.systemDefault(),
    ): SanitizedStatsExportReport {
        val safeAccountKey = sanitizeAccountKeyForExport(accountKey)
        val safeLabel = sanitizeAccountLabelForExport(safeAccountKey, accountAlias, slotNumber)
        val dayKey = serverGameDayKey(nowMs, zoneId)

        val includeFish = scope == StatsExportScope.UNIFIED || scope == StatsExportScope.FISH
        val includeShore = scope == StatsExportScope.UNIFIED || scope == StatsExportScope.SHORE
        val includeInsect = scope == StatsExportScope.UNIFIED || scope == StatsExportScope.INSECT

        return SanitizedStatsExportReport(
            scope = scope.wire,
            exportedAtMs = nowMs,
            dayKey = dayKey,
            accountKey = safeAccountKey,
            accountLabel = safeLabel,
            fishing = if (includeFish) buildFishingSection(fishingSnapshot) else null,
            shore = if (includeShore) buildHarvestSection(harvestSnapshot, HarvestKind.SHORE, catalog) else null,
            insect = if (includeInsect) buildHarvestSection(harvestSnapshot, HarvestKind.INSECT, catalog) else null,
        )
    }

    fun encodeReportJson(report: SanitizedStatsExportReport): String =
        PrettyJson.encodeToString(SanitizedStatsExportReport.serializer(), report)

    /** 生成安全 ASCII 导出文件名（不含明文 UID）。 */
    fun buildExportFileName(
        scope: StatsExportScope,
        accountKey: String,
        dayKey: String,
    ): String {
        val safeKey = sanitizeAccountKeyForExport(accountKey).let { key ->
            if (AccountScopedStats.isValidAccountKey(key)) key.take(13) else key
        }
        val safeDay = dayKey.filter { it.isDigit() || it == '-' }.ifEmpty { "export" }
        return "petit_stats_${scope.wire}_${safeKey}_${safeDay}.json"
    }

    /** 将报告写入 SAF [targetUri]（`CreateDocument` 返回）；失败时尽力清理半成品文档。 */
    fun writeReportToUri(
        context: Context,
        targetUri: Uri,
        jsonText: String,
    ): Result<Long> = try {
        val bytes = jsonText.toByteArray(StandardCharsets.UTF_8)
        val out = context.contentResolver.openOutputStream(targetUri, "w")
            ?: return Result.failure(IOException("Unable to open SAF output stream"))
        out.use { stream ->
            stream.write(bytes)
            stream.flush()
        }
        Result.success(bytes.size.toLong())
    } catch (err: Exception) {
        runCatching { DocumentsContract.deleteDocument(context.contentResolver, targetUri) }
        Timber.w(err, "StatsReportExporter.writeReportToUri failed")
        Result.failure(err)
    }

    /** 原子落盘至应用缓存共享目录（适配 `provider_paths.xml` 的 `<cache-path>`），供系统分享。 */
    fun writeReportToShareCacheFile(
        context: Context,
        fileName: String,
        jsonText: String,
    ): Result<File> = try {
        val exportDir = File(context.cacheDir, SHARE_CACHE_SUBDIR)
        if (!exportDir.exists() && !exportDir.mkdirs()) {
            throw IOException("Failed to create stats export cache dir")
        }
        val safeName = fileName
            .replace(Regex("""[^A-Za-z0-9._-]"""), "_")
            .let { if (it.endsWith(".json", ignoreCase = true)) it else "$it.json" }
        val target = File(exportDir, safeName)
        val writeRes = AtomicFileStore.writeTextAtomic(
            target = target,
            content = jsonText,
            maintainBackup = false,
        )
        if (!writeRes.ok) {
            throw IOException(writeRes.errorMessage.orEmpty().ifBlank { "Atomic write failed" }, writeRes.cause)
        }
        pruneOldShareFiles(exportDir)
        Result.success(target)
    } catch (err: Exception) {
        Timber.w(err, "StatsReportExporter.writeReportToShareCacheFile failed")
        Result.failure(err)
    }

    /** 通过 FileProvider 拉起系统分享菜单外发 JSON 报告文件。 */
    fun shareReportFile(context: Context, file: File, chooserTitle: String): Result<Unit> = try {
        val authority = "${context.packageName}.fileprovider"
        val uri = FileProvider.getUriForFile(context, authority, file)
        val intent = Intent(Intent.ACTION_SEND).apply {
            type = "application/json"
            putExtra(Intent.EXTRA_STREAM, uri)
            addFlags(Intent.FLAG_GRANT_READ_URI_PERMISSION)
        }
        val chooser = Intent.createChooser(intent, chooserTitle).apply {
            addFlags(Intent.FLAG_ACTIVITY_NEW_TASK)
        }
        context.startActivity(chooser)
        Result.success(Unit)
    } catch (err: Exception) {
        Timber.w(err, "StatsReportExporter.shareReportFile failed")
        Result.failure(err)
    }

    /** 解析 UI 确认弹窗所需的脱敏单账号目标描述。 */
    fun resolveClearableTarget(
        registry: AccountRegistrySnapshot,
        accountKey: String = registry.activeAccountKey,
    ): ClearableAccountTarget? {
        val safeKey = sanitizeAccountKeyForExport(accountKey)
        return when {
            safeKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY -> ClearableAccountTarget(
                accountKey = safeKey,
                maskedKeyTag = safeKey,
                displayLabel = safeKey,
                slotNumber = null,
                isDefault = true,
                canRemoveCompletely = false,
            )
            safeKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY -> ClearableAccountTarget(
                accountKey = safeKey,
                maskedKeyTag = safeKey,
                displayLabel = safeKey,
                slotNumber = null,
                isDefault = false,
                canRemoveCompletely = true,
            )
            AccountScopedStats.isValidAccountKey(safeKey) -> {
                val entry = registry.accounts.firstOrNull { it.accountKey == safeKey } ?: return null
                ClearableAccountTarget(
                    accountKey = entry.accountKey,
                    maskedKeyTag = maskAccountKeyTag(entry.accountKey),
                    displayLabel = sanitizeAccountLabelForExport(entry.accountKey, entry.alias, entry.slotNumber),
                    slotNumber = entry.slotNumber,
                    isDefault = false,
                    canRemoveCompletely = true,
                )
            }
            else -> null
        }
    }

    /**
     * 将用户输入的 9 位原始 UID 在本地经加盐哈希解析为已注册的 `acct_<16hex>` 键（绝不写日志、绝不落盘）。
     * 未通过 9 位校验、盐损坏或未匹配到已注册账号时均返回 null。
     */
    fun resolveRegisteredHashedKeyByRawUid(
        manager: AccountScopedStats,
        rawUid: String,
    ): String? {
        val trimmed = rawUid.trim()
        if (!AccountScopedStats.isValidGameUid(trimmed)) return null
        val salt = manager.getOrCreateSaltHex() ?: return null
        val hashed = AccountScopedStats.computeSaltedAccountKey(trimmed, salt)
        val exists = manager.registryState.value.accounts.any { it.accountKey == hashed }
        return if (exists) hashed else null
    }

    /**
     * 按哈希账号键安全清理单个账号的统计数据或彻底移除该账号：
     * - 仅接受 `acct_<16hex>` / `default` / `unrecognized`；拒绝任意非法路径字符与明文 UID；
     * - 任务运行期严格拦截活跃账号清理，避免内存与磁盘状态撕裂。
     */
    fun clearAccountByHashedKey(
        manager: AccountScopedStats,
        accountKey: String,
        mode: AccountClearMode,
        activeFishingStore: FishingStatsStore? = FishingStatsBus.currentStore(),
        activeHarvestStore: HarvestStatsStore? = HarvestStatsBus.currentStore(),
        isRunActive: () -> Boolean = { false },
    ): AccountClearResult {
        val targetKey = accountKey.trim()
        val keyValid = targetKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY ||
            targetKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY ||
            AccountScopedStats.isValidAccountKey(targetKey)
        if (!keyValid) {
            return AccountClearResult(
                ok = false,
                accountKey = "",
                mode = mode,
                error = "Invalid hashed account key",
            )
        }

        val activeKey = manager.activeAccountKey()
        if (isRunActive() && targetKey == activeKey) {
            return AccountClearResult(
                ok = false,
                accountKey = targetKey,
                mode = mode,
                blockedByActiveRun = true,
                error = "Cannot clear active account while task is running",
            )
        }

        if (mode == AccountClearMode.REMOVE_ACCOUNT_COMPLETELY) {
            if (targetKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY) {
                return AccountClearResult(
                    ok = false,
                    accountKey = targetKey,
                    mode = mode,
                    error = "Default account cannot be removed completely",
                )
            }
            val removed = manager.removeAccount(targetKey)
            return AccountClearResult(
                ok = removed,
                accountKey = targetKey,
                mode = mode,
                error = if (removed) null else "Failed to remove account ledger",
            )
        }

        // CLEAR_STATS_ONLY：清空钓鱼/赶海捕虫/时段统计，保留账号元数据与槽位。
        return if (targetKey == activeKey) {
            val fishOk = activeFishingStore?.clearAll() ?: clearLedgerFileOnly(
                File(manager.fishingDirFor(targetKey), FishingStatsStore.LEDGER_FILE_NAME),
            )
            val harvestOk = activeHarvestStore?.clearAll() ?: clearLedgerFileOnly(
                File(manager.harvestDirFor(targetKey), HarvestStatsStore.LEDGER_FILE_NAME),
            )
            val hourlyOk = manager.clearCurrentHourly()
            val allOk = fishOk && harvestOk && hourlyOk
            AccountClearResult(
                ok = allOk,
                accountKey = targetKey,
                mode = mode,
                error = if (allOk) null else "Partial failure clearing active account stats",
            )
        } else {
            val fishOk = clearLedgerFileOnly(
                File(manager.fishingDirFor(targetKey), FishingStatsStore.LEDGER_FILE_NAME),
            )
            val harvestOk = clearLedgerFileOnly(
                File(manager.harvestDirFor(targetKey), HarvestStatsStore.LEDGER_FILE_NAME),
            )
            val hourlyOk = clearLedgerFileOnly(manager.hourlyFileFor(targetKey))
            val allOk = fishOk && harvestOk && hourlyOk
            AccountClearResult(
                ok = allOk,
                accountKey = targetKey,
                mode = mode,
                error = if (allOk) null else "Partial failure clearing inactive account stats",
            )
        }
    }

    /** 脱敏遮罩哈希账号键（例如 `acct_****1234`），仅供 UI 区分账号用。 */
    fun maskAccountKeyTag(accountKey: String): String {
        val safe = sanitizeAccountKeyForExport(accountKey)
        if (!AccountScopedStats.isValidAccountKey(safe)) return safe
        return "acct_****${safe.takeLast(4)}"
    }

    internal fun sanitizeAccountKeyForExport(raw: String?): String {
        val trimmed = raw?.trim().orEmpty()
        return when {
            trimmed == AccountScopedStats.DEFAULT_ACCOUNT_KEY -> trimmed
            trimmed == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY -> trimmed
            AccountScopedStats.isValidAccountKey(trimmed) -> trimmed
            else -> AccountScopedStats.DEFAULT_ACCOUNT_KEY
        }
    }

    internal fun sanitizeAccountLabelForExport(
        safeAccountKey: String,
        rawAlias: String,
        slotNumber: Int?,
    ): String {
        if (safeAccountKey == AccountScopedStats.DEFAULT_ACCOUNT_KEY) {
            return AccountScopedStats.DEFAULT_ACCOUNT_KEY
        }
        if (safeAccountKey == AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY) {
            return AccountScopedStats.UNRECOGNIZED_ACCOUNT_KEY
        }
        val cleaned = rawAlias.trim()
            .replace(RAW_UID_PATTERN, "[redacted]")
            .take(AccountScopedStats.MAX_ALIAS_LENGTH)
        return when {
            cleaned.isNotEmpty() -> cleaned
            slotNumber != null && slotNumber > 0 -> "account_$slotNumber"
            else -> maskAccountKeyTag(safeAccountKey)
        }
    }

    private fun buildFishingSection(snapshot: FishingLedgerSnapshot): SanitizedFishingExportSection =
        SanitizedFishingExportSection(
            activeDays = snapshot.activeDays,
            totalSessions = snapshot.totalSessions,
            totalCasts = snapshot.totalCasts,
            totalCatches = snapshot.totalCatches,
            goldRarityCatches = snapshot.goldRarityCatches,
            purpleRarityCatches = snapshot.purpleRarityCatches,
            normalRarityCatches = snapshot.normalRarityCatches,
            radiantCatches = snapshot.radiantCatches,
            newCatches = snapshot.newCatches,
            totalDurationSecs = snapshot.totalDurationSecs,
            estimatedCatchesPerHour = snapshot.estimatedCatchesPerHour,
            bestCatchesPerHour = snapshot.bestCatchesPerHour,
            catchRatePct = snapshot.catchRatePct,
            speciesBreakdown = snapshot.speciesBreakdown,
            byMode = snapshot.byMode.entries.associate { (mode, st) -> mode.wire to st },
            sessions = snapshot.allSessions.map { rec ->
                SanitizedFishingSessionExport(
                    sessionId = rec.sessionId,
                    dayKey = rec.dayKey,
                    mode = rec.mode,
                    startedAtMs = rec.startedAtMs,
                    endedAtMs = rec.endedAtMs,
                    durationSecs = rec.durationSecs,
                    status = rec.status,
                    casts = rec.casts,
                    catches = rec.catches,
                    goldRarityCatches = rec.goldRarityCatches,
                    purpleRarityCatches = rec.purpleRarityCatches,
                    normalRarityCatches = rec.normalRarityCatches,
                    radiantCatches = rec.radiantCatches,
                    newCatches = rec.newCatches,
                    eats = rec.eats,
                    escaped = rec.escaped,
                    timeouts = rec.timeouts,
                    fishCounts = rec.fishCounts,
                    radiantFishCounts = rec.radiantFishCounts,
                )
            },
        )

    private fun buildHarvestSection(
        snapshot: HarvestLedgerSnapshot,
        kind: HarvestKind,
        catalog: HarvestCatalog,
    ): SanitizedHarvestExportSection {
        val summary = snapshot.summarize(kind = kind, catalog = catalog)
        val sessions = snapshot.sessions
            .filter { it.harvestKind == kind }
            .sortedByDescending { it.startedAtMs }
            .map { rec ->
                SanitizedHarvestSessionExport(
                    sessionId = rec.sessionId,
                    dayKey = rec.dayKey,
                    kind = rec.kind,
                    startedAtMs = rec.startedAtMs,
                    endedAtMs = rec.endedAtMs,
                    durationSecs = rec.effectiveDurationSecs,
                    status = rec.status,
                    totalCount = rec.totalCount,
                    goldCount = rec.goldCount,
                    purpleCount = rec.purpleCount,
                    normalCount = rec.normalCount,
                    radiantCount = rec.radiantCount,
                    newCount = rec.newCount,
                    tongsCaught = rec.tongsCaught,
                    shellsPicked = rec.shellsPicked,
                    coralsPicked = rec.coralsPicked,
                    speciesCounts = rec.speciesCounts,
                    radiantSpeciesCounts = rec.radiantSpeciesCounts,
                )
            }
        return SanitizedHarvestExportSection(
            kind = kind.wire,
            activeDays = summary.activeDays,
            sessionCount = summary.sessionCount,
            totalCount = summary.totalCount,
            goldCount = summary.goldCount,
            purpleCount = summary.purpleCount,
            normalCount = summary.normalCount,
            radiantCount = summary.radiantCount,
            newCount = summary.newCount,
            durationSecs = summary.durationSecs,
            tongsCaught = summary.tongsCaught,
            shellsPicked = summary.shellsPicked,
            coralsPicked = summary.coralsPicked,
            estimatedYieldPerHour = summary.estimatedYieldPerHour,
            speciesCounts = summary.speciesCounts,
            radiantSpeciesCounts = summary.radiantSpeciesCounts,
            hourlyCounts = summary.hourlyCounts,
            sessions = sessions,
        )
    }

    private fun clearLedgerFileOnly(ledgerFile: File): Boolean =
        runCatching {
            AtomicFileStore.deleteWithBackup(ledgerFile)
        }.getOrDefault(false)

    private fun pruneOldShareFiles(dir: File) {
        val files = dir.listFiles()
            .orEmpty()
            .filter { it.isFile }
            .sortedByDescending { it.lastModified() }
        if (files.size <= MAX_RETAINED_SHARE_FILES) return
        for (old in files.drop(MAX_RETAINED_SHARE_FILES)) {
            runCatching { old.delete() }
        }
    }
}
