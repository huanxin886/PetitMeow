package com.aliothmoon.maafw.neighbor

import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.util.Locale
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString
import timber.log.Timber

const val NEIGHBOR_PREFERENCE_SCHEMA_VERSION: Int = 1

/** 友邻送礼偏好反应档位（顺序与游戏资料页一致）。 */
enum class GiftReaction(val key: String) {
    LOVE("love"),
    LIKE("like"),
    DISLIKE("dislike"),
    ;

    companion object {
        fun fromKey(raw: String): GiftReaction? {
            val normalized = raw.trim().lowercase(Locale.ROOT)
            return entries.firstOrNull { it.key == normalized }
        }
    }
}

/** 单条送礼偏好的解锁记录状态。 */
enum class FoundState {
    FOUND,
    LOCKED,
    UNKNOWN,
}

/** 多重标签重叠时的实测归因命中状态（PR #1884/#1904）。 */
enum class ObservedCreditOutcome {
    HIT,
    MISS,
}

/**
 * 物品对指定偏好的解锁提示（PR #1873/#1884/#1904）。
 *
 * - [Clear]：唯一匹配且确定可解锁该条目；
 * - [Inferred]：仅按花色推测匹配；
 * - [Possible]：同时命中多条「喜欢」标签，仅会随机/按实测计入其中一条；
 * - [Blocked]：被更高优先级条目阻塞——命中 [GiftReaction.DISLIKE] 时会被退回且不消耗当日送礼次数（`consumesDailyAttempt = false`）；
 *   命中点名 [GiftReaction.LOVE] 时会优先计入最喜爱而不会计入一般标签。
 */
sealed interface GiftUnlockHint {
    data object Clear : GiftUnlockHint

    data object Inferred : GiftUnlockHint

    data class Possible(
        val by: String,
        val observed: ObservedCreditOutcome? = null,
    ) : GiftUnlockHint

    data class Blocked(
        val byTagOrItem: String,
        val reaction: GiftReaction,
        val consumesDailyAttempt: Boolean = reaction != GiftReaction.DISLIKE,
    ) : GiftUnlockHint
}

/** 友邻已解锁喜好计数（`count / total`）。 */
data class FoundCount(
    val found: Int,
    val total: Int,
)

/** 按 `(reaction, giftKey)` 反查到的友邻偏好原条目。 */
data class NeighborPreferenceRef(
    val reaction: GiftReaction,
    val gift: NeighborGiftEntry,
)

/**
 * 标记偏好已解锁后的撤销句柄（PR #1884 + #1952）。
 * 撤销时仅当当前活跃账号未切换且该条目仍为 `true` 才回退，避免覆盖用户后续手动编辑。
 */
data class UndoHandle(
    val accountId: String,
    val neighborId: String,
    val reaction: GiftReaction,
    val giftKey: String,
    val previousValue: Boolean?,
    val previousTouchedAtMs: Long? = null,
)

/** 上次送礼后学到的偏好引用，用于关联撤销与 `#肥料袋 -> #肥料` 迁移（PR #1952）。 */
@Serializable
data class LearnedPreferenceRef(
    val kind: String,
    val key: String,
)

/** 友邻当日已赠礼物及随赠解锁偏好的持久化记录（对齐上游 `neighbors.rs::sent`）。 */
@Serializable
data class SentGiftRecord(
    val day: String = "",
    val gift: String = "",
    val learned: LearnedPreferenceRef? = null,
)

/** 生成偏好记录键：点名物品使用物品 ID 字符串，标签使用 `"#$name"`。 */
fun giftKey(itemId: Long?, name: String): String = itemId?.toString() ?: "#$name"

/** 生成 [NeighborGiftEntry] 对应的偏好记录键。 */
fun giftKey(gift: NeighborGiftEntry): String = giftKey(gift.itemId, gift.name)

/** 查询单条偏好的 [FoundState]。 */
fun foundState(
    found: Map<GiftReaction, Map<String, Boolean>>?,
    reaction: GiftReaction,
    giftKey: String,
): FoundState = when (found?.get(reaction)?.get(giftKey)) {
    true -> FoundState.FOUND
    false -> FoundState.LOCKED
    null -> FoundState.UNKNOWN
}

fun foundState(
    found: Map<GiftReaction, Map<String, Boolean>>?,
    reaction: GiftReaction,
    gift: NeighborGiftEntry,
): FoundState = foundState(found, reaction, giftKey(gift))

/** 状态循环切换：未记录 -> 已解锁(true) -> 未解锁(false) -> 未记录(null)。 */
fun nextFoundValue(state: FoundState): Boolean? = when (state) {
    FoundState.UNKNOWN -> true
    FoundState.FOUND -> false
    FoundState.LOCKED -> null
}

/** 统计单名友邻已解锁/总偏好数；无任何记录时返回 `null`（不误报 0/N）。 */
fun foundCount(
    neighbor: NeighborProfileData,
    found: Map<GiftReaction, Map<String, Boolean>>?,
): FoundCount? {
    if (found == null) return null
    var unlocked = 0
    var total = 0
    for (reaction in GiftReaction.entries) {
        for (gift in neighbor.gifts.entriesFor(reaction)) {
            total++
            if (foundState(found, reaction, gift) == FoundState.FOUND) {
                unlocked++
            }
        }
    }
    return FoundCount(found = unlocked, total = total)
}

/** 按类别与偏好键找回原条目（标签与点名礼物严格区分）。 */
fun preferenceByKey(
    neighbor: NeighborProfileData,
    reaction: GiftReaction,
    key: String,
): NeighborPreferenceRef? {
    val gift = neighbor.gifts.entriesFor(reaction).firstOrNull { giftKey(it) == key } ?: return null
    return NeighborPreferenceRef(reaction = reaction, gift = gift)
}

/**
 * 依据偏好记录与入住标记推导肯定已结识的友邻 ID 集合（PR #1681）：
 * 凡有偏好记录且（已记录入住状态或至少解锁 1 条喜好），或已标记入住者，均视为已结识。
 */
fun metByRecord(
    foundByNeighbor: Map<String, Map<GiftReaction, Map<String, Boolean>>>,
    settledByNeighbor: Map<String, Boolean>,
): Set<String> {
    val met = LinkedHashSet<String>()
    for ((neighborId, byReaction) in foundByNeighbor) {
        val hasAnyFound = byReaction.values.any { entries -> entries.values.any { it } }
        if (neighborId in settledByNeighbor || hasAnyFound) {
            met.add(neighborId)
        }
    }
    for ((neighborId, settled) in settledByNeighbor) {
        if (settled) {
            met.add(neighborId)
        }
    }
    return met
}

/**
 * 计算目标偏好条目 `(reaction, key)` 下所有候选物品的解锁提示（PR #1873/#1884/#1904/#1952）。
 *
 * 判定顺序与游戏内结算一致：
 * 1. 点名「最喜爱」优先于反感分类标签及一般「喜欢」标签（`Blocked(..., GiftReaction.LOVE, consumesDailyAttempt = true)`）；
 * 2. 其余命中「不喜欢」→ 被退回且不消耗当日送礼次数（`Blocked(..., GiftReaction.DISLIKE, consumesDailyAttempt = false)`）；
 * 3. 同时命中多条「喜欢」标签 → 检查同友邻同物品双标签实测归因（`Possible(..., HIT/MISS/null)`）；
 * 4. 仅命中当前条目 → `Clear`（明确匹配）或 `Inferred`（花色推测）。
 */
fun giftUnlockHints(
    receiver: GiftReceiver,
    reaction: GiftReaction,
    key: String,
): Map<String, GiftUnlockHint> {
    if (reaction == GiftReaction.DISLIKE) {
        val dislike = receiver.dislikes.firstOrNull { it.key == key } ?: return emptyMap()
        val hints = LinkedHashMap<String, GiftUnlockHint>()
        for (item in dislike.items) {
            val favorite = NeighborGiftPlanEngine.namedFavorite(receiver.likes, item)
            if (favorite != null) {
                hints[item] = GiftUnlockHint.Blocked(
                    byTagOrItem = favorite.name,
                    reaction = GiftReaction.LOVE,
                    consumesDailyAttempt = true,
                )
            }
        }
        return hints
    }
    val target = receiver.likes.firstOrNull { it.reaction == reaction && it.key == key }
        ?: return emptyMap()
    val opinions = NeighborGiftPlanEngine.opinionsOf(receiver)
    val hints = LinkedHashMap<String, GiftUnlockHint>()
    val candidates = LinkedHashSet<String>(target.items.size + target.inferred.size)
    candidates.addAll(target.items)
    candidates.addAll(target.inferred)

    for (item in candidates) {
        val opinion = opinions[item] ?: GiftOpinion.UNKNOWN
        if (!NeighborGiftPlanEngine.worthGiving(opinion)) {
            val refused = receiver.dislikes.firstOrNull { item in it.items }
            if (refused != null) {
                hints[item] = GiftUnlockHint.Blocked(
                    byTagOrItem = refused.name,
                    reaction = GiftReaction.DISLIKE,
                    consumesDailyAttempt = false,
                )
            }
            continue
        }
        val possible = NeighborGiftPlanEngine.possibleLikes(receiver.likes, item)
        val other = possible.firstOrNull { it !== target }
        if (other != null) {
            if (possible.none { it === target }) {
                hints[item] = GiftUnlockHint.Blocked(
                    byTagOrItem = other.name,
                    reaction = other.reaction,
                    consumesDailyAttempt = true,
                )
                continue
            }
            val seen = NeighborGiftPlanEngine.observedOverlap(receiver.id, item, possible)
            hints[item] = when {
                seen?.credited === target -> GiftUnlockHint.Possible(
                    by = seen.other.name,
                    observed = ObservedCreditOutcome.HIT,
                )
                seen?.other === target -> GiftUnlockHint.Possible(
                    by = seen.credited.name,
                    observed = ObservedCreditOutcome.MISS,
                )
                else -> GiftUnlockHint.Possible(by = other.name)
            }
        } else if (possible.any { it === target }) {
            hints[item] = if (item in target.items) GiftUnlockHint.Clear else GiftUnlockHint.Inferred
        }
    }
    return hints
}

/** 查询单件物品针对指定偏好条目 `(reaction, key)` 的解锁提示。 */
fun giftUnlockHint(
    receiver: GiftReceiver,
    reaction: GiftReaction,
    key: String,
    item: String,
): GiftUnlockHint? = giftUnlockHints(receiver, reaction, key)[item]

/**
 * 查询友邻收到单件物品时的解锁提示（PR #1873/#1884/#1904）。
 *
 * - 若传入 `targetReaction` 与 `targetKey`，则对照该指定条目给出提示（含 `HIT`/`MISS` 与 `Blocked`）；
 * - 若省略目标条目，则按整体送礼结算给出提示：优先判「不喜欢」退回阻断（不消耗当日次数），
 *   其次按 [NeighborGiftPlanEngine.hopedFor] 与 [NeighborGiftPlanEngine.observedOverlap] 判断明确/推测/重叠。
 */
fun giftUnlockHint(
    neighbor: NeighborProfileData,
    item: String,
    found: Map<GiftReaction, Map<String, Boolean>>?,
    catalog: NeighborGiftCatalog,
    targetReaction: GiftReaction? = null,
    targetKey: String? = null,
): GiftUnlockHint? {
    val receiver = catalog.buildReceiver(neighbor, found)
    if (targetReaction != null && targetKey != null) {
        return giftUnlockHint(receiver, targetReaction, targetKey, item)
    }
    return giftUnlockHint(receiver, item)
}

/** 基于已构建的 [GiftReceiver] 查询单件物品的整体解锁提示（点名最喜爱优先于反感分类标签，PR #1952）。 */
fun giftUnlockHint(receiver: GiftReceiver, item: String): GiftUnlockHint? {
    val favorite = NeighborGiftPlanEngine.namedFavorite(receiver.likes, item)
    if (favorite == null) {
        val refused = receiver.dislikes.firstOrNull { item in it.items }
        if (refused != null) {
            return GiftUnlockHint.Blocked(
                byTagOrItem = refused.name,
                reaction = GiftReaction.DISLIKE,
                consumesDailyAttempt = false,
            )
        }
    }
    val possible = NeighborGiftPlanEngine.possibleLikes(receiver.likes, item)
    if (possible.isEmpty()) return null
    val hoped = NeighborGiftPlanEngine.hopedFor(receiver, item, possible) ?: return null
    if (possible.size == 1) {
        return if (item in hoped.match.items) GiftUnlockHint.Clear else GiftUnlockHint.Inferred
    }
    val seen = NeighborGiftPlanEngine.observedOverlap(receiver.id, item, possible)
    if (seen != null) {
        return GiftUnlockHint.Possible(
            by = seen.other.name,
            observed = ObservedCreditOutcome.HIT,
        )
    }
    val other = possible.first { it !== hoped.match }
    return GiftUnlockHint.Possible(by = other.name)
}

@Serializable
private data class AccountNeighborPreferenceFile(
    val schemaVersion: Int = NEIGHBOR_PREFERENCE_SCHEMA_VERSION,
    val updatedAtMs: Long = 0L,
    val found: Map<String, Map<String, Map<String, Boolean>>> = emptyMap(),
    val touched: Map<String, Map<String, Map<String, Long>>> = emptyMap(),
    val sent: Map<String, SentGiftRecord> = emptyMap(),
)

/**
 * 按游戏账号隔离的友邻偏好解锁仓库（PR #1681 + #1884 + #1952）。
 *
 * - 内部结构为 `found[accountId][neighborId][reaction][giftKey]`，并同步维护 `touched` 修改时间戳与 `sent` 已赠/已学习记录；
 * - 加载期自动将云果历史误记的 `#肥料袋` 无缝迁至 `#肥料`，并完整保留 `touched` 与 `sent.learned` 撤销关系；
 * - 支持纯内存模式（`storageDir == null`，用于单测与无盘调用）和按账号原子持久化模式（`GuardedJsonStore`）；
 * - [markPreferenceFound] 返回 [UndoHandle]，[undo] 仅在当前活跃账号匹配且当前条目仍为 `true` 时回滚。
 */
class NeighborPreferenceStore(
    private val storageDir: File? = null,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    private val lock = Any()
    private val accounts = LinkedHashMap<String, MutableMap<String, MutableMap<GiftReaction, MutableMap<String, Boolean>>>>()
    private val touchedByAccount = LinkedHashMap<String, MutableMap<String, MutableMap<GiftReaction, MutableMap<String, Long>>>>()
    private val sentByAccount = LinkedHashMap<String, MutableMap<String, SentGiftRecord>>()
    private val loadedAccounts = HashSet<String>()
    private val guards = LinkedHashMap<String, GuardedJsonStore<AccountNeighborPreferenceFile>>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    @Volatile
    private var activeAccount: String? = null

    val activeAccountId: String? get() = activeAccount

    /** 切换当前活跃游戏账号。 */
    fun setActiveAccount(accountId: String) {
        val clean = normalizeAccountId(accountId)
        synchronized(lock) {
            activeAccount = clean
            ensureAccountLoadedLocked(clean)
        }
    }

    /** 读取单条偏好的布尔状态（`true` 已解锁、`false` 未解锁、`null` 未记录）。 */
    fun getPreference(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
    ): Boolean? {
        val cleanAccount = normalizeAccountId(accountId)
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            return getPreferenceLocked(cleanAccount, neighborId, reaction, giftKey)
        }
    }

    /** 判断单条偏好是否已解锁（`true` 仅在明确记录为已解锁时返回）。 */
    fun isPreferenceFound(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
    ): Boolean = getPreference(accountId, neighborId, reaction, giftKey) == true

    /** 读取单条偏好的 [FoundState]。 */
    fun getFoundState(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
    ): FoundState = when (getPreference(accountId, neighborId, reaction, giftKey)) {
        true -> FoundState.FOUND
        false -> FoundState.LOCKED
        null -> FoundState.UNKNOWN
    }

    /** 返回某账号下单名友邻的只读偏好快照；若该友邻尚无记录返回 `null`。 */
    fun getNeighborFound(
        accountId: String,
        neighborId: String,
    ): Map<GiftReaction, Map<String, Boolean>>? {
        val cleanAccount = normalizeAccountId(accountId)
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            val byReaction = accounts[cleanAccount]?.get(neighborId) ?: return null
            val copy = LinkedHashMap<GiftReaction, Map<String, Boolean>>(byReaction.size)
            for ((reaction, entries) in byReaction) {
                copy[reaction] = LinkedHashMap(entries)
            }
            return copy
        }
    }

    /** 返回某账号下全部友邻的只读偏好快照。 */
    fun getAccountFound(accountId: String): Map<String, Map<GiftReaction, Map<String, Boolean>>> {
        val cleanAccount = normalizeAccountId(accountId)
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            val byNeighbor = accounts[cleanAccount] ?: return emptyMap()
            val result = LinkedHashMap<String, Map<GiftReaction, Map<String, Boolean>>>(byNeighbor.size)
            for ((neighborId, byReaction) in byNeighbor) {
                val reactionCopy = LinkedHashMap<GiftReaction, Map<String, Boolean>>(byReaction.size)
                for ((reaction, entries) in byReaction) {
                    reactionCopy[reaction] = LinkedHashMap(entries)
                }
                result[neighborId] = reactionCopy
            }
            return result
        }
    }

    /** 读取单条偏好的最近手动/同步编辑时间戳（毫秒）；无记录时返回 `null`。 */
    fun getTouchedAtMs(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
    ): Long? {
        val cleanAccount = normalizeAccountId(accountId)
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            return getTouchedLocked(cleanAccount, neighborId, reaction, giftKey)
        }
    }

    /** 读取某账号下某位友邻的最近送礼与随赠学习记录。 */
    fun getSentGift(accountId: String, neighborId: String): SentGiftRecord? {
        val cleanAccount = normalizeAccountId(accountId)
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            return sentByAccount[cleanAccount]?.get(neighborId)
        }
    }

    /** 记录或清除某位友邻的当日送礼及随赠学习偏好（`record == null` 表示清除）。 */
    fun setSentGift(
        accountId: String,
        neighborId: String,
        record: SentGiftRecord?,
    ): Boolean {
        val cleanAccount = normalizeAccountId(accountId)
        require(neighborId.isNotBlank()) { "neighborId must not be blank" }
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            if (activeAccount == null) {
                activeAccount = cleanAccount
            }
            val prev = sentByAccount[cleanAccount]?.get(neighborId)
            if (prev == record) return true
            applySentGiftLocked(cleanAccount, neighborId, record)
            if (!persistAccountLocked(cleanAccount)) {
                applySentGiftLocked(cleanAccount, neighborId, prev)
                return false
            }
            return true
        }
    }

    /**
     * 撤销某位友邻的当日送礼记录；若该送礼关联了 `learned` 偏好且该偏好当前仍为 `true`，
     * 一并原子回滚该条已学习偏好。
     */
    fun undoSentGift(accountId: String, neighborId: String): Boolean {
        val cleanAccount = normalizeAccountId(accountId)
        require(neighborId.isNotBlank()) { "neighborId must not be blank" }
        synchronized(lock) {
            if (activeAccount != null && activeAccount != cleanAccount) return false
            ensureAccountLoadedLocked(cleanAccount)
            val prevSent = sentByAccount[cleanAccount]?.get(neighborId) ?: return false
            val learned = prevSent.learned
            val learnedReaction = learned?.let { GiftReaction.fromKey(it.kind) }
            val learnedKey = learned?.key?.takeIf(String::isNotBlank)
            val prevFound = if (learnedReaction != null && learnedKey != null) {
                getPreferenceLocked(cleanAccount, neighborId, learnedReaction, learnedKey)
            } else {
                null
            }
            val prevTouched = if (learnedReaction != null && learnedKey != null) {
                getTouchedLocked(cleanAccount, neighborId, learnedReaction, learnedKey)
            } else {
                null
            }
            val revertLearned = learnedReaction != null && learnedKey != null && prevFound == true

            applySentGiftLocked(cleanAccount, neighborId, null)
            if (revertLearned) {
                applyPreferenceLocked(cleanAccount, neighborId, learnedReaction!!, learnedKey!!, null)
                applyTouchedLocked(cleanAccount, neighborId, learnedReaction, learnedKey, null)
            }
            if (!persistAccountLocked(cleanAccount)) {
                applySentGiftLocked(cleanAccount, neighborId, prevSent)
                if (revertLearned) {
                    applyPreferenceLocked(cleanAccount, neighborId, learnedReaction!!, learnedKey!!, prevFound)
                    applyTouchedLocked(cleanAccount, neighborId, learnedReaction, learnedKey, prevTouched)
                }
                return false
            }
            return true
        }
    }

    /**
     * 设置或清除单条偏好状态（`null` 表示恢复为未记录）。
     * 若持久化失败则原子回滚内存状态并返回 `false`。
     */
    fun setPreference(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
        value: Boolean?,
    ): Boolean {
        val cleanAccount = normalizeAccountId(accountId)
        require(neighborId.isNotBlank()) { "neighborId must not be blank" }
        require(giftKey.isNotBlank()) { "giftKey must not be blank" }
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            if (activeAccount == null) {
                activeAccount = cleanAccount
            }
            val previous = getPreferenceLocked(cleanAccount, neighborId, reaction, giftKey)
            if (previous == value) return true
            val prevTouched = getTouchedLocked(cleanAccount, neighborId, reaction, giftKey)
            val now = clock()
            applyPreferenceLocked(cleanAccount, neighborId, reaction, giftKey, value)
            applyTouchedLocked(cleanAccount, neighborId, reaction, giftKey, if (value == null) null else now)
            if (!persistAccountLocked(cleanAccount)) {
                applyPreferenceLocked(cleanAccount, neighborId, reaction, giftKey, previous)
                applyTouchedLocked(cleanAccount, neighborId, reaction, giftKey, prevTouched)
                return false
            }
            return true
        }
    }

    /**
     * 订正单条偏好为已解锁（`true`），返回可用于回滚的 [UndoHandle]。
     * 若该条目原本已是 `true` 或写盘失败则返回 `null`。
     */
    fun markPreferenceFound(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
    ): UndoHandle? {
        val cleanAccount = normalizeAccountId(accountId)
        require(neighborId.isNotBlank()) { "neighborId must not be blank" }
        require(giftKey.isNotBlank()) { "giftKey must not be blank" }
        synchronized(lock) {
            ensureAccountLoadedLocked(cleanAccount)
            if (activeAccount == null) {
                activeAccount = cleanAccount
            }
            val previous = getPreferenceLocked(cleanAccount, neighborId, reaction, giftKey)
            if (previous == true) return null
            val prevTouched = getTouchedLocked(cleanAccount, neighborId, reaction, giftKey)
            val now = clock()
            applyPreferenceLocked(cleanAccount, neighborId, reaction, giftKey, true)
            applyTouchedLocked(cleanAccount, neighborId, reaction, giftKey, now)
            if (!persistAccountLocked(cleanAccount)) {
                applyPreferenceLocked(cleanAccount, neighborId, reaction, giftKey, previous)
                applyTouchedLocked(cleanAccount, neighborId, reaction, giftKey, prevTouched)
                return null
            }
            return UndoHandle(
                accountId = cleanAccount,
                neighborId = neighborId,
                reaction = reaction,
                giftKey = giftKey,
                previousValue = previous,
                previousTouchedAtMs = prevTouched,
            )
        }
    }

    /**
     * 撤销 [markPreferenceFound] 所做的修改：
     * 仅在当前活跃账号仍等于 `handle.accountId` 且当前状态仍为 `true` 时生效，
     * 以防止账号切换误改或覆盖用户期间的手动编辑（PR #1884）。
     */
    fun undo(handle: UndoHandle): Boolean {
        synchronized(lock) {
            if (activeAccount != handle.accountId) return false
            ensureAccountLoadedLocked(handle.accountId)
            val current = getPreferenceLocked(
                accountId = handle.accountId,
                neighborId = handle.neighborId,
                reaction = handle.reaction,
                giftKey = handle.giftKey,
            )
            if (current != true) return false
            val currentTouched = getTouchedLocked(
                accountId = handle.accountId,
                neighborId = handle.neighborId,
                reaction = handle.reaction,
                giftKey = handle.giftKey,
            )
            applyPreferenceLocked(
                accountId = handle.accountId,
                neighborId = handle.neighborId,
                reaction = handle.reaction,
                giftKey = handle.giftKey,
                value = handle.previousValue,
            )
            applyTouchedLocked(
                accountId = handle.accountId,
                neighborId = handle.neighborId,
                reaction = handle.reaction,
                giftKey = handle.giftKey,
                timestampMs = if (handle.previousValue == null) null else handle.previousTouchedAtMs,
            )
            if (!persistAccountLocked(handle.accountId)) {
                applyPreferenceLocked(
                    accountId = handle.accountId,
                    neighborId = handle.neighborId,
                    reaction = handle.reaction,
                    giftKey = handle.giftKey,
                    value = current,
                )
                applyTouchedLocked(
                    accountId = handle.accountId,
                    neighborId = handle.neighborId,
                    reaction = handle.reaction,
                    giftKey = handle.giftKey,
                    timestampMs = currentTouched,
                )
                return false
            }
            return true
        }
    }

    private fun getPreferenceLocked(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
    ): Boolean? = accounts[accountId]?.get(neighborId)?.get(reaction)?.get(giftKey)

    private fun getTouchedLocked(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
    ): Long? = touchedByAccount[accountId]?.get(neighborId)?.get(reaction)?.get(giftKey)

    private fun applyPreferenceLocked(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
        value: Boolean?,
    ) {
        if (value == null) {
            val byNeighbor = accounts[accountId] ?: return
            val byReaction = byNeighbor[neighborId] ?: return
            val entries = byReaction[reaction] ?: return
            entries.remove(giftKey)
            if (entries.isEmpty()) byReaction.remove(reaction)
            if (byReaction.isEmpty()) byNeighbor.remove(neighborId)
            return
        }
        val byNeighbor = accounts.getOrPut(accountId) { LinkedHashMap() }
        val byReaction = byNeighbor.getOrPut(neighborId) { LinkedHashMap() }
        val entries = byReaction.getOrPut(reaction) { LinkedHashMap() }
        entries[giftKey] = value
    }

    private fun applyTouchedLocked(
        accountId: String,
        neighborId: String,
        reaction: GiftReaction,
        giftKey: String,
        timestampMs: Long?,
    ) {
        if (timestampMs == null) {
            val byNeighbor = touchedByAccount[accountId] ?: return
            val byReaction = byNeighbor[neighborId] ?: return
            val entries = byReaction[reaction] ?: return
            entries.remove(giftKey)
            if (entries.isEmpty()) byReaction.remove(reaction)
            if (byReaction.isEmpty()) byNeighbor.remove(neighborId)
            return
        }
        val byNeighbor = touchedByAccount.getOrPut(accountId) { LinkedHashMap() }
        val byReaction = byNeighbor.getOrPut(neighborId) { LinkedHashMap() }
        val entries = byReaction.getOrPut(reaction) { LinkedHashMap() }
        entries[giftKey] = timestampMs
    }

    private fun applySentGiftLocked(
        accountId: String,
        neighborId: String,
        record: SentGiftRecord?,
    ) {
        if (record == null) {
            val byNeighbor = sentByAccount[accountId] ?: return
            byNeighbor.remove(neighborId)
            if (byNeighbor.isEmpty()) sentByAccount.remove(accountId)
            return
        }
        val byNeighbor = sentByAccount.getOrPut(accountId) { LinkedHashMap() }
        byNeighbor[neighborId] = record
    }

    private fun ensureAccountLoadedLocked(accountId: String) {
        if (storageDir == null || !loadedAccounts.add(accountId)) return
        val guard = guardForLocked(accountId)
        val parsed = guard.load(nowMs = clock()) ?: return
        val byNeighbor = LinkedHashMap<String, MutableMap<GiftReaction, MutableMap<String, Boolean>>>()
        for ((neighborId, rawReactions) in parsed.found) {
            if (neighborId.isBlank()) continue
            val byReaction = LinkedHashMap<GiftReaction, MutableMap<String, Boolean>>()
            for ((reactionKey, rawEntries) in rawReactions) {
                val reaction = GiftReaction.fromKey(reactionKey) ?: continue
                if (rawEntries.isEmpty()) continue
                byReaction[reaction] = LinkedHashMap(rawEntries)
            }
            if (byReaction.isNotEmpty()) {
                byNeighbor[neighborId] = byReaction
            }
        }
        accounts[accountId] = byNeighbor

        val touchedNeighbors = LinkedHashMap<String, MutableMap<GiftReaction, MutableMap<String, Long>>>()
        for ((neighborId, rawReactions) in parsed.touched) {
            if (neighborId.isBlank()) continue
            val byReaction = LinkedHashMap<GiftReaction, MutableMap<String, Long>>()
            for ((reactionKey, rawEntries) in rawReactions) {
                val reaction = GiftReaction.fromKey(reactionKey) ?: continue
                if (rawEntries.isEmpty()) continue
                byReaction[reaction] = LinkedHashMap(rawEntries)
            }
            if (byReaction.isNotEmpty()) {
                touchedNeighbors[neighborId] = byReaction
            }
        }
        if (touchedNeighbors.isNotEmpty()) {
            touchedByAccount[accountId] = touchedNeighbors
        }

        val sentNeighbors = LinkedHashMap<String, SentGiftRecord>()
        for ((neighborId, record) in parsed.sent) {
            if (neighborId.isBlank()) continue
            sentNeighbors[neighborId] = record
        }
        if (sentNeighbors.isNotEmpty()) {
            sentByAccount[accountId] = sentNeighbors
        }

        // PR #1952: 云果历史 `#肥料袋` -> `#肥料` 加载期无缝迁移（同步迁 found / touched / sent.learned）
        if (migrateLegacyFertilizerLocked(accountId)) {
            persistAccountLocked(accountId)
        }
    }

    /**
     * 对齐上游 `neighbors.rs::rename_fertilizer`（PR #1952）：
     * - 仅迁移云果（`yunguo`）`like` 下的 `#肥料袋 -> #肥料`，不改其他友邻条目；
     * - 若新键 `#肥料` 已独立存在，保留较新的 `#肥料` 标记与 `touched`，并清除旧送礼记录中指向 `#肥料袋` 的 `learned`，
     *   防止旧送礼撤销误改独立的新标记；
     * - 若新键尚未存在，将 `found`、`touched` 与 `sent.learned.key` 一并迁至 `#肥料` 以完整保持撤销关系。
     */
    private fun migrateLegacyFertilizerLocked(accountId: String): Boolean {
        val oldKey = NeighborGiftCatalog.LEGACY_FERTILIZER_TAG_KEY
        val newKey = NeighborGiftCatalog.CANONICAL_FERTILIZER_TAG_KEY
        val yunguoId = NeighborGiftCatalog.YUNGUO_NEIGHBOR_ID

        val yunguoLikes = accounts[accountId]?.get(yunguoId)?.get(GiftReaction.LIKE)
        val hasCurrentNew = yunguoLikes?.containsKey(newKey) == true
        var changed = false

        if (yunguoLikes != null && oldKey in yunguoLikes) {
            val oldValue = yunguoLikes.remove(oldKey)!!
            if (!yunguoLikes.containsKey(newKey)) {
                yunguoLikes[newKey] = oldValue
            }
            changed = true
        }

        val yunguoTouchedLikes = touchedByAccount[accountId]?.get(yunguoId)?.get(GiftReaction.LIKE)
        if (yunguoTouchedLikes != null && oldKey in yunguoTouchedLikes) {
            val oldStamp = yunguoTouchedLikes.remove(oldKey)!!
            if (!yunguoTouchedLikes.containsKey(newKey)) {
                yunguoTouchedLikes[newKey] = oldStamp
            }
            changed = true
        }

        val yunguoSent = sentByAccount[accountId]?.get(yunguoId)
        val learned = yunguoSent?.learned
        if (yunguoSent != null &&
            learned != null &&
            GiftReaction.fromKey(learned.kind) == GiftReaction.LIKE &&
            learned.key == oldKey
        ) {
            val updatedSent = if (hasCurrentNew) {
                yunguoSent.copy(learned = null)
            } else {
                yunguoSent.copy(learned = learned.copy(key = newKey))
            }
            sentByAccount.getOrPut(accountId) { LinkedHashMap() }[yunguoId] = updatedSent
            changed = true
        }

        return changed
    }

    private fun persistAccountLocked(accountId: String): Boolean {
        if (storageDir == null) return true
        val guard = guardForLocked(accountId)
        if (guard.isPersistBlocked) return false
        val byNeighbor = accounts[accountId].orEmpty()
        val encodedFound = LinkedHashMap<String, Map<String, Map<String, Boolean>>>(byNeighbor.size)
        for ((neighborId, byReaction) in byNeighbor) {
            val encodedReactions = LinkedHashMap<String, Map<String, Boolean>>(byReaction.size)
            for ((reaction, entries) in byReaction) {
                if (entries.isNotEmpty()) {
                    encodedReactions[reaction.key] = LinkedHashMap(entries)
                }
            }
            if (encodedReactions.isNotEmpty()) {
                encodedFound[neighborId] = encodedReactions
            }
        }
        val touchedByNeighbor = touchedByAccount[accountId].orEmpty()
        val encodedTouched = LinkedHashMap<String, Map<String, Map<String, Long>>>(touchedByNeighbor.size)
        for ((neighborId, byReaction) in touchedByNeighbor) {
            val encodedReactions = LinkedHashMap<String, Map<String, Long>>(byReaction.size)
            for ((reaction, entries) in byReaction) {
                if (entries.isNotEmpty()) {
                    encodedReactions[reaction.key] = LinkedHashMap(entries)
                }
            }
            if (encodedReactions.isNotEmpty()) {
                encodedTouched[neighborId] = encodedReactions
            }
        }
        val encodedSent = LinkedHashMap<String, SentGiftRecord>(sentByAccount[accountId].orEmpty())
        val payload = AccountNeighborPreferenceFile(
            schemaVersion = NEIGHBOR_PREFERENCE_SCHEMA_VERSION,
            updatedAtMs = clock(),
            found = encodedFound,
            touched = encodedTouched,
            sent = encodedSent,
        )
        return guard.save(value = payload, nowMs = payload.updatedAtMs)
    }

    private fun guardForLocked(accountId: String): GuardedJsonStore<AccountNeighborPreferenceFile> =
        guards.getOrPut(accountId) {
            val file = accountFileFor(storageDir!!, accountId)
            GuardedJsonStore(
                storeName = STORE_NAME,
                fileProvider = { file },
                decoder = { raw ->
                    val parsed = storeJson.decodeFromString<AccountNeighborPreferenceFile>(raw)
                    require(parsed.schemaVersion > 0) {
                        "Invalid neighbor preference schemaVersion=${parsed.schemaVersion}"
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

    companion object {
        private const val STORE_NAME = "NeighborPreferenceStore"
        private val storeJson = AppJson.Pretty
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

        /**
         * 计算账号专属偏好落盘路径：
         * - `"default"` 固定落盘为根目录 `default.json`；
         * - 已脱敏的 `acct_<16-hex>` 账号键直接落盘至 `accounts/<accountId>.json`；
         * - 其余任意账号标识（含 `CN:<uid>` 等）一律经 SHA-256 取 32 位小写十六进制前缀落盘至
         *   `accounts/pref_<hash32>.json`，严禁将原始 UID 或区服前缀写入目录与文件名。
         */
        internal fun accountFileFor(root: File, accountId: String): File {
            if (accountId == "default") {
                return File(root, "default.json")
            }
            if (HASHED_ACCOUNT_KEY_REGEX.matches(accountId)) {
                return File(File(root, "accounts"), "$accountId.json")
            }
            val hash32 = sha256ShortHex(accountId, hexLength = 32)
            return File(File(root, "accounts"), "pref_$hash32.json")
        }
    }
}
