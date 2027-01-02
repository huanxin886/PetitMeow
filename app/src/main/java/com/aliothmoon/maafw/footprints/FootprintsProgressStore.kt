package com.aliothmoon.maafw.footprints

import android.content.Context
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicWriteResult
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorCode
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.time.Instant
import java.time.LocalDate
import java.time.ZoneOffset
import java.time.format.DateTimeFormatter
import java.time.format.DateTimeParseException
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 单张常驻足迹卡片的已确认状态（严格对齐上游 Rust `footprints.rs` `State`）。 */
@Serializable
enum class FootprintCardState(val wire: String) {
    @SerialName("progress")
    PROGRESS("progress"),

    @SerialName("ready")
    READY("ready"),

    @SerialName("stamped")
    STAMPED("stamped"),
}

/** 进行中足迹下一档推荐排序方式（对齐上游 `ratio | gap | luca`）。 */
@Serializable
enum class FootprintSortOrder(val wire: String) {
    @SerialName("ratio")
    RATIO("ratio"),

    @SerialName("gap")
    GAP("gap"),

    @SerialName("luca")
    LUCA("luca"),
    ;

    companion object {
        fun fromWire(raw: String?): FootprintSortOrder? = when (raw?.trim()?.lowercase()) {
            RATIO.wire -> RATIO
            GAP.wire -> GAP
            LUCA.wire -> LUCA
            else -> null
        }
    }
}

/**
 * 单张足迹卡片的持久化进度记录（对齐上游 `Progress`）：
 * - [cleared]：在当前进行档位之前已领奖/已通过的档数（不从当前库存反推）；
 * - [stage]：1-based 当前活跃档位（`STAMPED` 为 `null`；`READY` 若档位模糊可为 `null`）；
 * - [current]：仅 `PROGRESS` 存在明确数值读数且严格小于对应档位阈值；
 * - [stamp]：仅 `STAMPED` 存在有效 `YYYY-MM-DD` 盖章日期；
 * - [at]：ISO-8601 UTC 记录时间戳。
 */
@Serializable
data class FootprintCardRecord(
    val state: FootprintCardState,
    val cleared: Int,
    val stage: Int? = null,
    val current: Long? = null,
    val stamp: String? = null,
    val at: String = "",
)

/** 单个分组的游戏内可见档位统计 `(done, total)`。 */
@Serializable
data class FootprintGroupCount(
    val done: Int,
    val total: Int,
)

/** 最近一次扫描或记录汇总（对齐上游 `Summary`）。 */
@Serializable
data class FootprintScanSummary(
    val at: String,
    @SerialName("last_full")
    val lastFull: String? = null,
    val whole: Boolean = false,
    val groups: Map<Int, FootprintGroupCount> = emptyMap(),
    val seen: Set<String> = emptySet(),
    val unclear: Set<String> = emptySet(),
)

/** 单账号常驻足迹进度簿只读快照。 */
@Serializable
data class AccountFootprintsBook(
    val schemaVersion: Int = SCHEMA_VERSION,
    val accountId: String = "default",
    val cards: Map<String, FootprintCardRecord> = emptyMap(),
    val scan: FootprintScanSummary? = null,
    val sort: FootprintSortOrder? = null,
    val updatedAtMs: Long = 0L,
) {
    companion object {
        const val SCHEMA_VERSION: Int = 1
    }
}

/** 单次扫描读取到的单张足迹观测值（对齐上游 Rust `Card`）。 */
data class FootprintScanObservation(
    val key: String,
    val current: Long? = null,
    val target: Long? = null,
    val stamp: String? = null,
    val ready: Boolean = false,
    val points: Long? = null,
    val luca: Long? = null,
    val lit: Int? = null,
)

/** 一次足迹扫描会话汇报（对齐上游 Rust `Report` + `Found`）。 */
data class FootprintScanReport(
    val cards: List<FootprintScanObservation>,
    val groups: Map<Int, FootprintGroupCount> = emptyMap(),
    val whole: Boolean = false,
    val unclear: List<String> = emptyList(),
    val certain: Boolean = true,
    val brokeOff: Boolean = false,
    val session: String = "",
)

/** 扫描合并拒收原因。 */
enum class FootprintScanRejectReason {
    UNSURE_ACCOUNT,
    BAD_REPORT,
    NOTHING_OBSERVED,
    PERSIST_FAILED,
}

/** 足迹扫描合并结果。 */
data class FootprintScanMergeResult(
    val book: AccountFootprintsBook,
    val accepted: Boolean,
    val rejectReason: FootprintScanRejectReason? = null,
    val writeResult: AtomicWriteResult,
)

/** 常规写操作结果（排序偏好或手动进度编辑）。 */
data class FootprintBookMutationResult(
    val book: AccountFootprintsBook,
    val applied: Boolean,
    val writeResult: AtomicWriteResult,
)

/**
 * 按账号隔离持久化常驻足迹进度簿（严格对齐上游 PR #1947 `footprints.rs`）。
 *
 * 设计约束：
 * - 落盘文件名严禁包含明文 UID：`"default"` -> `default.json`，`acct_<16-hex>` -> `accounts/<id>.json`，
 *   其余账号标识经 SHA-256 截断 32 位哈希落盘 `accounts/fp_<hash32>.json`；
 * - 扫描合并时账号不确认（`certain == false`）直接拒收不写入；中断/部分扫描保留未覆盖旧卡片，
 *   但仅把本轮 `seen` 写入 `scan.seen`，使旧读数自动降级为 `OLD` 且绝不污染下一档推荐；
 * - 排序偏好 [AccountFootprintsBook.sort] 独立持久化，扫描绝不覆盖用户排序偏好；
 * - 依托 [GuardedJsonStore] 保障原子替换、`.bak` 自动回滚及主备双损坏 fail-closed 写保护；
 * - 支持 `rootDir == null` 纯内存模式，便于 JVM 单元测试直接验证。
 */
class FootprintsProgressStore(
    private val rootDir: File? = null,
    private val catalogProvider: () -> FootprintsCatalog = { FootprintsCatalog.cachedOrNull() ?: FootprintsCatalog.EMPTY },
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(
        rootDir = File(context.applicationContext.filesDir, DIR_NAME),
        catalogProvider = { FootprintsCatalog.fromAssets(context.applicationContext) },
    )

    private val ioLock = Any()
    private val books = LinkedHashMap<String, AccountFootprintsBook>()
    private val loadedAccounts = HashSet<String>()
    private val guards = LinkedHashMap<String, GuardedJsonStore<AccountFootprintsBook>>()
    private val lastSessionByAccount = HashMap<String, String>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    private val _revision = MutableStateFlow(0L)
    val revision: StateFlow<Long> = _revision.asStateFlow()

    fun isPersistBlocked(accountId: String): Boolean {
        val safeKey = resolveStorageKey(accountId)
        return synchronized(ioLock) {
            if (rootDir == null) false else guardForAccountLocked(safeKey).isPersistBlocked
        }
    }

    fun load(accountId: String): AccountFootprintsBook {
        val safeKey = resolveStorageKey(accountId)
        return synchronized(ioLock) {
            loadLocked(safeKey)
        }
    }

    /** 仅更新推荐排序偏好；扫描绝不会覆盖此偏好。 */
    fun setSortOrder(
        accountId: String,
        order: FootprintSortOrder?,
    ): FootprintBookMutationResult {
        val safeKey = resolveStorageKey(accountId)
        return synchronized(ioLock) {
            val current = loadLocked(safeKey)
            if (current.sort == order) {
                return@synchronized FootprintBookMutationResult(current, applied = true, writeResult = okNoOpResult(safeKey))
            }
            val next = current.copy(accountId = safeKey, sort = order, updatedAtMs = clock())
            val (saved, writeRes) = commitLocked(safeKey, current, next)
            FootprintBookMutationResult(saved, applied = writeRes.ok, writeResult = writeRes)
        }
    }

    /**
     * 按上游 Rust `footprints.rs` 规则核验并合并一次只读扫描报告：
     * - 校验账号可信度、列表上限、重复 key 与每张卡片的目标/档位/已过档数单调不变量；
     * - 同一 `session` 重复提交时保持幂等无损；
     * - 无法唯一归档或非法读数记入 `scan.unclear` 而不破坏已有旧记录。
     */
    fun mergeScanReport(
        accountId: String,
        report: FootprintScanReport,
        catalog: FootprintsCatalog = catalogProvider(),
        atIso: String = formatUtcIso(clock()),
    ): FootprintScanMergeResult {
        val clean = resolveStorageKey(accountId)
        if (!report.certain) {
            val cur = load(clean)
            return FootprintScanMergeResult(
                book = cur,
                accepted = false,
                rejectReason = FootprintScanRejectReason.UNSURE_ACCOUNT,
                writeResult = okNoOpResult(clean),
            )
        }
        if (report.cards.size > MAX_REPORT_ITEMS ||
            report.unclear.size > MAX_REPORT_ITEMS ||
            report.groups.values.any { it.done < 0 || it.total < 0 || it.done > it.total || it.total > MAX_GROUP_STAGES }
        ) {
            val cur = load(clean)
            return FootprintScanMergeResult(
                book = cur,
                accepted = false,
                rejectReason = FootprintScanRejectReason.BAD_REPORT,
                writeResult = okNoOpResult(clean),
            )
        }

        return synchronized(ioLock) {
            val current = loadLocked(clean)
            val cleanSession = report.session.trim()
            if (cleanSession.isNotEmpty() && lastSessionByAccount[clean] == cleanSession) {
                return@synchronized FootprintScanMergeResult(
                    book = current,
                    accepted = true,
                    writeResult = okNoOpResult(clean),
                )
            }

            val nextCards = LinkedHashMap(current.cards)
            val seen = LinkedHashSet<String>()
            val unclear = LinkedHashSet<String>()
            for (u in report.unclear) {
                val trimmed = u.trim()
                if (trimmed.isNotEmpty()) unclear.add(trimmed)
            }
            val groupDone = LinkedHashMap<Int, Int>()
            val groupTotal = LinkedHashMap<Int, Int>()
            val groupReadyCount = LinkedHashMap<Int, Int>()
            val seenIdsInReport = HashSet<String>(report.cards.size)

            for (obs in report.cards) {
                val id = obs.key.trim()
                if (id.isEmpty() || id.length > MAX_KEY_LENGTH || !seenIdsInReport.add(id)) {
                    return@synchronized FootprintScanMergeResult(
                        book = current,
                        accepted = false,
                        rejectReason = FootprintScanRejectReason.BAD_REPORT,
                        writeResult = okNoOpResult(clean),
                    )
                }
                val goal = catalog.byKey[id]
                if (goal == null) {
                    unclear.add(id)
                    continue
                }
                val old = nextCards[id]
                val resolved = resolveObservation(obs = obs, goal = goal, old = old, atIso = atIso)
                if (resolved == null) {
                    unclear.add(id)
                    continue
                }
                groupDone[goal.groupNo] = (groupDone[goal.groupNo] ?: 0) + resolved.cleared
                groupTotal[goal.groupNo] = (groupTotal[goal.groupNo] ?: 0) + goal.tiers.size
                if (resolved.state == FootprintCardState.READY) {
                    groupReadyCount[goal.groupNo] = (groupReadyCount[goal.groupNo] ?: 0) + 1
                    if (resolved.stage == null) {
                        unclear.add(id)
                    }
                }
                nextCards[id] = resolved
                seen.add(id)
            }

            if (seen.isEmpty() && unclear.isEmpty()) {
                return@synchronized FootprintScanMergeResult(
                    book = current,
                    accepted = false,
                    rejectReason = FootprintScanRejectReason.NOTHING_OBSERVED,
                    writeResult = okNoOpResult(clean),
                )
            }

            val credible = catalog.achievements.isNotEmpty() && catalog.achievements.all { g ->
                g.key in seen || (!g.isNormal && g.key !in nextCards)
            }
            val totalsMatch = groupDone.size == report.groups.size && groupDone.all { (grp, done) ->
                val expectedTotal = groupTotal[grp] ?: 0
                val reported = report.groups[grp]
                val readyInGrp = groupReadyCount[grp] ?: 0
                reported != null &&
                    reported.total == expectedTotal &&
                    reported.done <= reported.total &&
                    reported.done >= done &&
                    (reported.done - done) <= readyInGrp
            }
            val effectiveWhole = report.whole && !report.brokeOff && credible && totalsMatch && unclear.isEmpty()
            val lastFull = if (effectiveWhole) atIso else current.scan?.lastFull
            val nextScan = FootprintScanSummary(
                at = atIso,
                lastFull = lastFull,
                whole = effectiveWhole,
                groups = report.groups.toSortedMap(),
                seen = seen,
                unclear = unclear,
            )
            val nextBook = current.copy(
                cards = nextCards,
                scan = nextScan,
                updatedAtMs = clock(),
            )
            val (saved, writeRes) = commitLocked(clean, current, nextBook)
            if (writeRes.ok && cleanSession.isNotEmpty()) {
                lastSessionByAccount[clean] = cleanSession
            }
            FootprintScanMergeResult(
                book = saved,
                accepted = writeRes.ok,
                rejectReason = if (writeRes.ok) null else FootprintScanRejectReason.PERSIST_FAILED,
                writeResult = writeRes,
            )
        }
    }

    /**
     * 移动端离线手动记录单张足迹进度（严格校验目录档位阈值与盖章日期合法性），
     * 并同步把该条加入当前可见 `seen` 集合（不伪造 `whole = true`），使手动记录立即参与下一档推荐。
     */
    fun recordManualCard(
        accountId: String,
        key: String,
        record: FootprintCardRecord,
        catalog: FootprintsCatalog = catalogProvider(),
        atIso: String = formatUtcIso(clock()),
    ): FootprintBookMutationResult {
        val clean = resolveStorageKey(accountId)
        val cleanKey = key.trim()
        val goal = catalog.byKey[cleanKey]
        val normalizedRecord = record.copy(at = record.at.ifBlank { atIso })
        if (goal == null || !isValidCard(normalizedRecord, goal)) {
            return FootprintBookMutationResult(
                book = load(clean),
                applied = false,
                writeResult = okNoOpResult(clean),
            )
        }
        return synchronized(ioLock) {
            val current = loadLocked(clean)
            val nextCards = LinkedHashMap(current.cards)
            nextCards[cleanKey] = normalizedRecord
            val prevScan = current.scan
            val nextSeen = LinkedHashSet(prevScan?.seen.orEmpty()).apply { add(cleanKey) }
            val nextUnclear = LinkedHashSet(prevScan?.unclear.orEmpty()).apply { remove(cleanKey) }
            val nextScan = FootprintScanSummary(
                at = atIso,
                lastFull = prevScan?.lastFull,
                whole = prevScan?.whole ?: false,
                groups = prevScan?.groups.orEmpty(),
                seen = nextSeen,
                unclear = nextUnclear,
            )
            val nextBook = current.copy(
                cards = nextCards,
                scan = nextScan,
                updatedAtMs = clock(),
            )
            val (saved, writeRes) = commitLocked(clean, current, nextBook)
            FootprintBookMutationResult(saved, applied = writeRes.ok, writeResult = writeRes)
        }
    }

    /** 清除单张足迹的本地记录。 */
    fun clearCard(
        accountId: String,
        key: String,
    ): FootprintBookMutationResult {
        val clean = resolveStorageKey(accountId)
        val cleanKey = key.trim()
        return synchronized(ioLock) {
            val current = loadLocked(clean)
            if (cleanKey !in current.cards && cleanKey !in current.scan?.seen.orEmpty()) {
                return@synchronized FootprintBookMutationResult(current, applied = false, writeResult = okNoOpResult(clean))
            }
            val nextCards = LinkedHashMap(current.cards).apply { remove(cleanKey) }
            val prevScan = current.scan
            val nextScan = if (prevScan == null) {
                null
            } else {
                val nextSeen = prevScan.seen - cleanKey
                val nextUnclear = prevScan.unclear - cleanKey
                if (nextCards.isEmpty() && nextSeen.isEmpty() && nextUnclear.isEmpty() && prevScan.groups.isEmpty()) {
                    null
                } else {
                    prevScan.copy(whole = false, seen = nextSeen, unclear = nextUnclear)
                }
            }
            val nextBook = current.copy(
                cards = nextCards,
                scan = nextScan,
                updatedAtMs = clock(),
            )
            val (saved, writeRes) = commitLocked(clean, current, nextBook)
            FootprintBookMutationResult(saved, applied = writeRes.ok, writeResult = writeRes)
        }
    }

    /** 显式重置指定账号的足迹进度并解除主备双损坏写保护。 */
    fun clearAndUnblock(accountId: String): AtomicWriteResult {
        val safeKey = resolveStorageKey(accountId)
        return synchronized(ioLock) {
            val empty = AccountFootprintsBook(accountId = safeKey, updatedAtMs = clock())
            lastSessionByAccount.remove(safeKey)
            if (rootDir == null) {
                books[safeKey] = empty
                loadedAccounts.add(safeKey)
                _revision.value += 1L
                return@synchronized okNoOpResult(safeKey)
            }
            val guard = guardForAccountLocked(safeKey)
            val target = accountFileFor(rootDir, safeKey)
            val res = guard.clearAndUnblockResult(empty, nowMs = empty.updatedAtMs)
            loadedAccounts.add(safeKey)
            val writeRes = toWriteResult(res, target, blocked = false, errorInfo = guard.lastStorageError.value)
            if (writeRes.ok) {
                books[safeKey] = empty
                _revision.value += 1L
            }
            writeRes
        }
    }

    internal fun fileForAccount(accountId: String): File {
        val root = requireNotNull(rootDir) { "In-memory FootprintsProgressStore has no rootDir" }
        return accountFileFor(root, resolveStorageKey(accountId))
    }

    private fun commitLocked(
        safeAccountKey: String,
        current: AccountFootprintsBook,
        candidate: AccountFootprintsBook,
    ): Pair<AccountFootprintsBook, AtomicWriteResult> {
        val sanitizedCandidate = candidate.copy(accountId = safeAccountKey)
        if (rootDir == null) {
            books[safeAccountKey] = sanitizedCandidate
            _revision.value += 1L
            return sanitizedCandidate to okNoOpResult(safeAccountKey)
        }
        val guard = guardForAccountLocked(safeAccountKey)
        val target = accountFileFor(rootDir, safeAccountKey)
        val saveRes = guard.saveResult(sanitizedCandidate, nowMs = sanitizedCandidate.updatedAtMs)
        val writeRes = toWriteResult(saveRes, target, guard.isPersistBlocked, guard.lastStorageError.value)
        if (writeRes.ok) {
            books[safeAccountKey] = sanitizedCandidate
            _revision.value += 1L
            return sanitizedCandidate to writeRes
        }
        return current to writeRes
    }

    private fun loadLocked(cleanAccount: String): AccountFootprintsBook {
        if (cleanAccount in loadedAccounts) {
            return books[cleanAccount] ?: AccountFootprintsBook(accountId = cleanAccount)
        }
        loadedAccounts.add(cleanAccount)
        if (rootDir == null) {
            return books.getOrPut(cleanAccount) { AccountFootprintsBook(accountId = cleanAccount) }
        }
        val guard = guardForAccountLocked(cleanAccount)
        val parsed = guard.load(nowMs = clock())
        val catalog = catalogProvider()
        val sanitized = if (parsed == null) {
            AccountFootprintsBook(accountId = cleanAccount)
        } else {
            val validCards = LinkedHashMap<String, FootprintCardRecord>()
            for ((k, card) in parsed.cards) {
                val goal = catalog.byKey[k]
                if (goal == null && catalog.achievements.isNotEmpty()) continue
                if (goal != null && !isValidCard(card, goal)) continue
                validCards[k] = card
            }
            parsed.copy(
                accountId = cleanAccount,
                cards = validCards,
                updatedAtMs = parsed.updatedAtMs.coerceAtLeast(0L),
            )
        }
        books[cleanAccount] = sanitized
        return sanitized
    }

    private fun guardForAccountLocked(cleanAccount: String): GuardedJsonStore<AccountFootprintsBook> =
        guards.getOrPut(cleanAccount) {
            val file = accountFileFor(requireNotNull(rootDir), cleanAccount)
            GuardedJsonStore(
                storeName = STORE_NAME,
                fileProvider = { file },
                decoder = { raw ->
                    val parsed = storeJson.decodeFromString<AccountFootprintsBook>(raw)
                    require(parsed.schemaVersion > 0) {
                        "Invalid footprints schemaVersion=${parsed.schemaVersion}"
                    }
                    parsed
                },
                encoder = { payload -> storeJson.encodeToString(payload.copy(accountId = cleanAccount)) },
                clock = clock,
                sharedErrorFlow = _lastStorageError,
                onWarn = { err, msg -> Timber.w(err, "%s", msg) },
                onError = { err, msg -> Timber.e(err, "%s", msg) },
            )
        }

    private fun okNoOpResult(cleanAccount: String): AtomicWriteResult = AtomicWriteResult(
        ok = true,
        primaryFile = rootDir?.let { accountFileFor(it, cleanAccount) } ?: File("in_memory_footprints.json"),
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
        const val DIR_NAME: String = "footprints_progress"
        private const val STORE_NAME: String = "FootprintsProgressStore"
        private const val MAX_REPORT_ITEMS: Int = 512
        private const val MAX_GROUP_STAGES: Int = 2048
        private const val MAX_KEY_LENGTH: Int = 64

        private val storeJson = AppJson.DefaultEncoded
        private val SAFE_ACCOUNT_REGEX = Regex("^[A-Za-z0-9._:-]+$")
        private val HASHED_ACCOUNT_KEY_REGEX = Regex("^acct_[0-9a-f]{16}$")
        private val SAFE_FP_ACCOUNT_KEY_REGEX = Regex("^fp_[0-9a-f]{32}$")

        fun isValidStampDate(text: String?): Boolean {
            if (text == null || text.length != 10) return false
            return try {
                LocalDate.parse(text, DateTimeFormatter.ISO_LOCAL_DATE)
                true
            } catch (_: DateTimeParseException) {
                false
            }
        }

        fun formatUtcIso(nowMs: Long): String =
            Instant.ofEpochMilli(nowMs).atOffset(ZoneOffset.UTC).format(DateTimeFormatter.ISO_OFFSET_DATE_TIME)

        fun todayStampDate(nowMs: Long): String =
            Instant.ofEpochMilli(nowMs).atOffset(ZoneOffset.UTC).toLocalDate().format(DateTimeFormatter.ISO_LOCAL_DATE)

        /** 校验单张足迹卡片与目录档位不变量（与上游 Rust `read_card` 逐项一致）。 */
        fun isValidCard(card: FootprintCardRecord, goal: FootprintAchievement): Boolean {
            if (card.cleared < 0) return false
            return when (card.state) {
                FootprintCardState.STAMPED ->
                    card.cleared == goal.tiers.size && isValidStampDate(card.stamp)
                FootprintCardState.READY ->
                    card.cleared < goal.tiers.size && (card.stage == null || card.stage == card.cleared + 1)
                FootprintCardState.PROGRESS -> {
                    val cur = card.current ?: return false
                    val tier = goal.tiers.getOrNull(card.cleared) ?: return false
                    card.stage == card.cleared + 1 && cur >= 0L && cur < tier.target
                }
            }
        }

        /**
         * 将单张扫描观测值对照目录和既有记录解析为合法的 [FootprintCardRecord]（1:1 复刻上游 Rust `Card::resolve`）。
         * - 仅凭「可领取」按钮而无法唯一锁定档位时，允许返回 `READY(stage = null)` 且绝不捏造计数；
         * - `current` 下降（如家具拆掉后从 14/20 降至 3/20）时保留已通过的 `cleared` 档位；
         * - 任何与目录阈值/奖励冲突或试图倒退已过档位的读数返回 `null`（进入 `unclear` 待核对）。
         */
        fun resolveObservation(
            obs: FootprintScanObservation,
            goal: FootprintAchievement,
            old: FootprintCardRecord?,
            atIso: String,
        ): FootprintCardRecord? {
            val cleared = old?.cleared ?: 0
            if (obs.stamp != null) {
                if (!isValidStampDate(obs.stamp) || obs.ready || obs.current != null || obs.target != null) {
                    return null
                }
                return FootprintCardRecord(
                    state = FootprintCardState.STAMPED,
                    cleared = goal.tiers.size,
                    stage = null,
                    current = null,
                    stamp = obs.stamp,
                    at = atIso,
                )
            }
            if (cleared == goal.tiers.size) {
                return null
            }
            val state: FootprintCardState
            if (obs.ready) {
                if (obs.current != null || obs.target != null) {
                    return null
                }
                state = FootprintCardState.READY
            } else {
                val cur = obs.current ?: return null
                val tgt = obs.target ?: return null
                if (cur < 0L || cur >= tgt) {
                    return null
                }
                state = FootprintCardState.PROGRESS
            }

            val matches = goal.tiers.withIndex().filter { (idx, reward) ->
                (obs.target == null || obs.target == reward.target) &&
                    (obs.lit == null || obs.lit == idx) &&
                    (obs.points == null || obs.points == reward.footprints) &&
                    (obs.luca == null || obs.luca == reward.luca)
            }
            val firstMatch = matches.firstOrNull() ?: return null
            if (matches.size > 1) {
                return if (obs.ready) {
                    FootprintCardRecord(
                        state = FootprintCardState.READY,
                        cleared = cleared,
                        stage = null,
                        current = null,
                        stamp = null,
                        at = atIso,
                    )
                } else {
                    null
                }
            }
            val matchedIndex = firstMatch.index
            if (matchedIndex < cleared) {
                return null
            }
            return FootprintCardRecord(
                state = state,
                cleared = matchedIndex,
                stage = matchedIndex + 1,
                current = if (state == FootprintCardState.PROGRESS) obs.current else null,
                stamp = null,
                at = atIso,
            )
        }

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

        /**
         * 将外部账号标识规范化并脱敏为可安全落盘的账号键：
         * - `"default"`、已脱敏的 `acct_<16-hex>` 与 `fp_<32-hex>` 直接保留；
         * - 其余任意原始标识（含明文数字 UID、区域前缀如 `CN:500000001`）统一哈希为 `fp_<hash32>`，
         *   保障落盘文件名与 JSON 正文双侧均绝不包含原始明文 UID。
         */
        internal fun safeStoredAccountKey(cleanAccountId: String): String {
            if (cleanAccountId == "default") return "default"
            if (HASHED_ACCOUNT_KEY_REGEX.matches(cleanAccountId)) return cleanAccountId
            if (SAFE_FP_ACCOUNT_KEY_REGEX.matches(cleanAccountId)) return cleanAccountId
            val hash32 = sha256ShortHex(cleanAccountId, hexLength = 32)
            return "fp_$hash32"
        }

        private fun resolveStorageKey(raw: String): String = safeStoredAccountKey(normalizeAccountId(raw))

        internal fun accountFileFor(root: File, cleanAccountId: String): File {
            val safeKey = safeStoredAccountKey(cleanAccountId)
            if (safeKey == "default") {
                return File(root, "default.json")
            }
            return File(File(root, "accounts"), "$safeKey.json")
        }
    }
}
