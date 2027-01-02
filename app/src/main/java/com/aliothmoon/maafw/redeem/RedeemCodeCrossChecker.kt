package com.aliothmoon.maafw.redeem

import java.util.Locale

enum class CustomCodeCrossStatus {
    /** 新码：格式合法、未在当前账号已兑记录中、未在在线目录中且非本次输入重复项。 */
    NEW_READY,

    /** 当前账号已兑换，将在提交与保存时自动过滤。 */
    ALREADY_REDEEMED,

    /** 当前账号已标记为失效/不可用，将在提交与保存时自动过滤。 */
    ALREADY_INVALID,

    /** 已存在于当前有效在线/内置目录中，无需重复添加到自定义列表。 */
    IN_ONLINE_CATALOG,

    /** 已存在于在线/内置目录中，但按 UTC+8 已过期。 */
    IN_CATALOG_EXPIRED,

    /** 与同批前文输入的自定义码大小写不敏感重复。 */
    DUPLICATE_IN_INPUT,

    /** 格式不合法（须为 3..48 位 ASCII 字母/数字/下划线/连字符）。 */
    INVALID_FORMAT,
}

data class CrossCheckedCustomCode(
    val rawToken: String,
    val normalizedUpper: String,
    val status: CustomCodeCrossStatus,
    val catalogEntry: RedeemCodeEntry? = null,
    val accountRecord: RedeemCodeRecord? = null,
) {
    val isAlreadyHandledByAccount: Boolean
        get() = status == CustomCodeCrossStatus.ALREADY_REDEEMED ||
            status == CustomCodeCrossStatus.ALREADY_INVALID
}

data class RedeemCrossCheckSummary(
    val items: List<CrossCheckedCustomCode>,
    /** 可直接保存/提交的全新有效自定义码（保持输入原始大小写与首次出现顺序）。 */
    val newCustomCodes: List<String>,
    val alreadyRedeemedCount: Int,
    val alreadyInvalidCount: Int,
    val inOnlineCatalogCount: Int,
    val inCatalogExpiredCount: Int,
    val duplicateInInputCount: Int,
    val invalidFormatCount: Int,
) {
    val totalParsedCount: Int get() = items.size
    val filteredOutCount: Int get() = items.size - newCustomCodes.size
    val accountMatchedCount: Int get() = alreadyRedeemedCount + alreadyInvalidCount
}

/** 历史自定义已兑码条目（存在于当前账号记录，但不在当前在线/内置目录中的码）。 */
data class CustomHistoryRecordItem(
    val code: String,
    val record: RedeemCodeRecord,
    val outcome: RedeemCodeOutcome?,
    val inCustomStore: Boolean,
)

/**
 * 自定义兑换码即时交叉标重与历史单条回滚纯逻辑引擎（零 Android 依赖、零网络请求）。
 *
 * - 将用户输入的自定义码列表与当前哈希账号桶的已兑记录、在线/内置目录及同批输入即时交叉比对标重；
 * - 提取不在当前目录中的「其他历史自定义已兑码」列表，支持逐条回滚清除以便重新提交。
 */
object RedeemCodeCrossChecker {
    private val CODE_PATTERN = Regex("^[A-Za-z0-9_-]{3,48}$")

    /**
     * 将自定义输入文本按逗号、分号、空白、换行与全角分隔符拆分为清洗后的待检令牌。
     */
    fun parseCustomInputTokens(rawInput: String): List<String> {
        if (rawInput.isBlank()) return emptyList()
        val out = ArrayList<String>()
        val token = StringBuilder()
        for (ch in rawInput) {
            if (isSeparatorChar(ch)) {
                if (token.isNotEmpty()) {
                    out += token.toString()
                    token.setLength(0)
                }
            } else {
                token.append(ch)
            }
        }
        if (token.isNotEmpty()) {
            out += token.toString()
        }
        return out
    }

    fun isValidCodeFormat(code: String): Boolean = CODE_PATTERN.matches(code.trim())

    /**
     * 将自定义输入码与当前哈希账号已兑记录及在线/内置目录即时交叉比对并逐条标重。
     */
    fun crossCheckCustomInput(
        rawInput: String,
        snapshot: RedeemSyncUiSnapshot,
        accountHash: String,
        nowMs: Long = snapshot.nowEpochMs.takeIf { it > 0L } ?: System.currentTimeMillis(),
    ): RedeemCrossCheckSummary {
        val tokens = parseCustomInputTokens(rawInput)
        if (tokens.isEmpty()) {
            return RedeemCrossCheckSummary(
                items = emptyList(),
                newCustomCodes = emptyList(),
                alreadyRedeemedCount = 0,
                alreadyInvalidCount = 0,
                inOnlineCatalogCount = 0,
                inCatalogExpiredCount = 0,
                duplicateInInputCount = 0,
                invalidFormatCount = 0,
            )
        }

        val accountRecords = snapshot.recordsFor(accountHash)
        val catalogByUpper = LinkedHashMap<String, RedeemCodeEntry>(snapshot.catalog.codes.size)
        for (entry in snapshot.catalog.codes) {
            val upper = entry.code.trim().uppercase(Locale.ROOT)
            if (upper.isNotEmpty() && upper !in catalogByUpper) {
                catalogByUpper[upper] = entry
            }
        }

        val seenInInput = HashSet<String>(tokens.size)
        val items = ArrayList<CrossCheckedCustomCode>(tokens.size)
        val ready = ArrayList<String>()
        var alreadyRedeemed = 0
        var alreadyInvalid = 0
        var inCatalog = 0
        var inCatalogExpired = 0
        var dupInInput = 0
        var invalidFmt = 0

        for (raw in tokens) {
            val clean = raw.trim()
            val upper = clean.uppercase(Locale.ROOT)
            if (!isValidCodeFormat(clean)) {
                invalidFmt++
                items += CrossCheckedCustomCode(
                    rawToken = clean,
                    normalizedUpper = upper,
                    status = CustomCodeCrossStatus.INVALID_FORMAT,
                )
                continue
            }
            if (!seenInInput.add(upper)) {
                dupInInput++
                items += CrossCheckedCustomCode(
                    rawToken = clean,
                    normalizedUpper = upper,
                    status = CustomCodeCrossStatus.DUPLICATE_IN_INPUT,
                    catalogEntry = catalogByUpper[upper],
                    accountRecord = accountRecords[upper],
                )
                continue
            }

            val record = accountRecords[upper]
            val catalogEntry = catalogByUpper[upper]
            if (record != null) {
                val outcome = record.outcomeOrNull()
                val status = if (outcome == RedeemCodeOutcome.INVALID) {
                    alreadyInvalid++
                    CustomCodeCrossStatus.ALREADY_INVALID
                } else {
                    alreadyRedeemed++
                    CustomCodeCrossStatus.ALREADY_REDEEMED
                }
                items += CrossCheckedCustomCode(
                    rawToken = clean,
                    normalizedUpper = upper,
                    status = status,
                    catalogEntry = catalogEntry,
                    accountRecord = record,
                )
                continue
            }

            if (catalogEntry != null) {
                val expired = RedeemCodeSyncRepository.isCodeExpired(catalogEntry, nowMs)
                if (expired) {
                    inCatalogExpired++
                    items += CrossCheckedCustomCode(
                        rawToken = clean,
                        normalizedUpper = upper,
                        status = CustomCodeCrossStatus.IN_CATALOG_EXPIRED,
                        catalogEntry = catalogEntry,
                    )
                } else {
                    inCatalog++
                    items += CrossCheckedCustomCode(
                        rawToken = clean,
                        normalizedUpper = upper,
                        status = CustomCodeCrossStatus.IN_ONLINE_CATALOG,
                        catalogEntry = catalogEntry,
                    )
                }
                continue
            }

            ready += clean
            items += CrossCheckedCustomCode(
                rawToken = clean,
                normalizedUpper = upper,
                status = CustomCodeCrossStatus.NEW_READY,
            )
        }

        return RedeemCrossCheckSummary(
            items = items,
            newCustomCodes = ready,
            alreadyRedeemedCount = alreadyRedeemed,
            alreadyInvalidCount = alreadyInvalid,
            inOnlineCatalogCount = inCatalog,
            inCatalogExpiredCount = inCatalogExpired,
            duplicateInInputCount = dupInInput,
            invalidFormatCount = invalidFmt,
        )
    }

    /**
     * 列出当前账号下「不在当前在线/内置目录中」的历史自定义已兑/失效记录，按更新时间倒序排列。
     */
    fun listHistoricalCustomRedeemed(
        snapshot: RedeemSyncUiSnapshot,
        accountHash: String,
        storedCustomCodes: Collection<String> = emptyList(),
    ): List<CustomHistoryRecordItem> {
        val accountRecords = snapshot.recordsFor(accountHash)
        if (accountRecords.isEmpty()) return emptyList()
        val catalogUpper = snapshot.catalog.codes.mapTo(HashSet(snapshot.catalog.codes.size)) {
            it.code.trim().uppercase(Locale.ROOT)
        }
        val storedUpper = storedCustomCodes.mapTo(HashSet(storedCustomCodes.size)) {
            it.trim().uppercase(Locale.ROOT)
        }
        return accountRecords.entries
            .asSequence()
            .filter { (upper, _) -> upper !in catalogUpper }
            .map { (upper, record) ->
                CustomHistoryRecordItem(
                    code = upper,
                    record = record,
                    outcome = record.outcomeOrNull(),
                    inCustomStore = upper in storedUpper,
                )
            }
            .sortedWith(
                compareByDescending<CustomHistoryRecordItem> { it.record.updatedAtEpochMs }
                    .thenBy { it.code },
            )
            .toList()
    }

    /**
     * 从当前账号桶单条回滚移除某兑换码的已兑/失效标记，使其可再次参与兑换。
     */
    fun rollbackSingleRecord(
        repository: RedeemCodeSyncRepository,
        accountHash: String,
        code: String,
    ): RedeemSyncUiSnapshot {
        val clean = code.trim()
        if (clean.isEmpty()) return repository.loadOfflineSnapshot()
        return repository.clearCodeRecord(accountHash, clean)
    }

    /** 纯函数单条回滚映射辅助（不触盘，供无仓储场景与单测复用）。 */
    fun rollbackSingleRecordFromMap(
        records: Map<String, RedeemCodeRecord>,
        code: String,
    ): Map<String, RedeemCodeRecord> {
        val upper = code.trim().uppercase(Locale.ROOT)
        if (upper.isEmpty() || upper !in records) return records
        return records - upper
    }

    private fun isSeparatorChar(ch: Char): Boolean {
        if (ch.isWhitespace()) return true
        val cp = ch.code
        return ch == ',' || ch == ';' || ch == '|' || cp == 0xFF0C || cp == 0xFF1B || cp == 0x3001
    }
}
