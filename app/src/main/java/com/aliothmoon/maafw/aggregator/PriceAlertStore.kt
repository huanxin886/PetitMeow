package com.aliothmoon.maafw.aggregator

import android.content.Context
import io.github.huanxin886.petitmeow.core.crypto.sha256ShortHex
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.notification.DomainSection
import io.github.huanxin886.petitmeow.core.notification.NotificationEventType
import io.github.huanxin886.petitmeow.core.notification.NotificationSeverity
import io.github.huanxin886.petitmeow.core.notification.TaskDomains
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationEvent
import io.github.huanxin886.petitmeow.core.notification.TaskRef
import io.github.huanxin886.petitmeow.core.storage.GuardedJsonStore
import io.github.huanxin886.petitmeow.core.storage.StorageErrorInfo
import java.io.File
import java.util.UUID
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 单条作物目标收购价提醒规则。 */
@Serializable
data class PriceAlertRule(
    val crop: String,
    val targetPrice: Int,
    val enabled: Boolean = true,
)

/**
 * 按账号隔离持久化的菜价提醒配置。
 *
 * 安全基线：总开关 [enabled] **严格默认关闭（`false`）**，仅在用户显式开启后才参与提醒命中评估，
 * 且不在后台自动静默发起联网轮询。
 */
@Serializable
data class AccountPriceAlertState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val enabled: Boolean = false,
    val rules: List<PriceAlertRule> = emptyList(),
    val notifiedKeys: Set<String> = emptySet(),
    val updatedAtMs: Long = 0L,
) {
    companion object {
        const val SCHEMA_VERSION: Int = 1
    }
}

/** 单次价格阈值命中明细。 */
data class PriceAlertHit(
    val crop: String,
    val targetPrice: Int,
    val matchedPrice: Int,
    val starCode: String,
    val authorName: String,
    val listingId: String,
    val windowKey: String,
    val dedupKey: String,
)

/** 纯逻辑价格命中评估输出（含命中列表与标准外部通知事件）。 */
data class PriceAlertEvaluation(
    val hits: List<PriceAlertHit>,
    val notifications: List<TaskNotificationEvent>,
)

/**
 * 菜价目标提醒按账号隔离持久化与纯逻辑价格命中检测引擎。
 *
 * - 每个账号独立存储至 `price_alerts_<sha256前32位>.json`，零明文 UID；
 * - 提醒总开关默认 `false`；仅在用户显式开启后按需评估已拉取的菜价列表，生成标准 [TaskNotificationEvent]。
 */
class PriceAlertStore(
    private val rootDir: File,
    private val clock: () -> Long = System::currentTimeMillis,
) {
    constructor(context: Context) : this(
        rootDir = File((context.applicationContext ?: context).filesDir, DIR_NAME),
    )

    private val ioLock = Any()
    private val guardsByDigest = HashMap<String, GuardedJsonStore<AccountPriceAlertState>>()
    private val probedDigests = HashSet<String>()

    private val _lastStorageError = MutableStateFlow<StorageErrorInfo?>(null)
    val lastStorageError: StateFlow<StorageErrorInfo?> = _lastStorageError.asStateFlow()

    fun isPersistBlocked(accountKey: String): Boolean = synchronized(ioLock) {
        guardForLocked(accountKey).isPersistBlocked
    }

    /** 加载指定账号的菜价提醒配置；首次无文件时保证返回 `enabled = false` 的初始态。 */
    fun load(accountKey: String): AccountPriceAlertState = synchronized(ioLock) {
        val digest = accountDigest(accountKey)
        val guard = guardForLocked(accountKey)
        probedDigests.add(digest)
        val loaded = guard.load(nowMs = clock()) ?: return@synchronized AccountPriceAlertState(enabled = false)
        sanitize(loaded)
    }

    fun setMasterEnabled(accountKey: String, enabled: Boolean): AccountPriceAlertState = synchronized(ioLock) {
        val current = load(accountKey)
        if (current.enabled == enabled) return@synchronized current
        val next = current.copy(enabled = enabled, updatedAtMs = clock())
        saveLocked(accountKey, current, next)
    }

    fun upsertRule(
        accountKey: String,
        crop: String,
        targetPrice: Int,
        ruleEnabled: Boolean = true,
    ): AccountPriceAlertState = synchronized(ioLock) {
        val cleanCrop = crop.trim()
        val current = load(accountKey)
        if (cleanCrop.isEmpty()) return@synchronized current
        val range = AggregatorDataCatalog.cropPriceRange(cleanCrop)
        val clamped = targetPrice.coerceIn(range.first, range.last)
        val list = current.rules.toMutableList()
        val idx = list.indexOfFirst { it.crop == cleanCrop }
        val updatedRule = PriceAlertRule(crop = cleanCrop, targetPrice = clamped, enabled = ruleEnabled)
        if (idx >= 0) {
            list[idx] = updatedRule
        } else {
            if (list.size >= MAX_RULES) return@synchronized current
            list.add(updatedRule)
        }
        val next = current.copy(rules = list, updatedAtMs = clock())
        saveLocked(accountKey, current, next)
    }

    fun removeRule(accountKey: String, crop: String): AccountPriceAlertState = synchronized(ioLock) {
        val cleanCrop = crop.trim()
        val current = load(accountKey)
        val nextRules = current.rules.filterNot { it.crop == cleanCrop }
        if (nextRules.size == current.rules.size) return@synchronized current
        val next = current.copy(rules = nextRules, updatedAtMs = clock())
        saveLocked(accountKey, current, next)
    }

    fun markNotified(accountKey: String, dedupKeys: Collection<String>): AccountPriceAlertState = synchronized(ioLock) {
        val cleanKeys = dedupKeys.map(String::trim).filter(String::isNotEmpty)
        if (cleanKeys.isEmpty()) return@synchronized load(accountKey)
        val current = load(accountKey)
        val merged = LinkedHashSet<String>(current.notifiedKeys)
        merged.addAll(cleanKeys)
        while (merged.size > MAX_NOTIFIED_KEYS) {
            val eldest = merged.firstOrNull() ?: break
            merged.remove(eldest)
        }
        val next = current.copy(notifiedKeys = merged, updatedAtMs = clock())
        saveLocked(accountKey, current, next)
    }

    fun clearNotifiedForWindow(accountKey: String, activeWindowKey: String): AccountPriceAlertState = synchronized(ioLock) {
        val current = load(accountKey)
        val prefix = "agg_price:$activeWindowKey:"
        val kept = current.notifiedKeys.filterTo(LinkedHashSet()) { it.startsWith(prefix) }
        if (kept.size == current.notifiedKeys.size) return@synchronized current
        val next = current.copy(notifiedKeys = kept, updatedAtMs = clock())
        saveLocked(accountKey, current, next)
    }

    fun clear(accountKey: String): Boolean = synchronized(ioLock) {
        val digest = accountDigest(accountKey)
        val guard = guardForLocked(accountKey)
        probedDigests.add(digest)
        guard.clearAndUnblock(AccountPriceAlertState(enabled = false, updatedAtMs = clock()), nowMs = clock())
    }

    /**
     * 按当前账号配置执行纯逻辑价格命中检测，返回命中明细与待投递通知事件（不自动触发联网或修改磁盘）。
     */
    fun evaluatePriceAlerts(
        accountKey: String,
        listings: List<AggregatorListingItem>,
        windowKey: String = "",
        respectMasterSwitch: Boolean = true,
        nowMs: Long = clock(),
    ): PriceAlertEvaluation {
        val state = load(accountKey)
        return evaluatePriceAlerts(
            state = state,
            listings = listings,
            windowKey = windowKey,
            respectMasterSwitch = respectMasterSwitch,
            nowMs = nowMs,
        )
    }

    internal fun fileForAccount(accountKey: String): File =
        File(rootDir, "price_alerts_${accountDigest(accountKey)}.json")

    private fun saveLocked(
        accountKey: String,
        fallback: AccountPriceAlertState,
        next: AccountPriceAlertState,
    ): AccountPriceAlertState {
        val guard = guardForLocked(accountKey)
        val now = clock()
        if (probedDigests.add(accountDigest(accountKey))) {
            guard.load(nowMs = now)
        }
        return if (guard.save(next, nowMs = now)) next else fallback
    }

    private fun guardForLocked(accountKey: String): GuardedJsonStore<AccountPriceAlertState> {
        val digest = accountDigest(accountKey)
        return guardsByDigest.getOrPut(digest) {
            val target = File(rootDir, "price_alerts_$digest.json")
            GuardedJsonStore(
                storeName = "PriceAlertStore",
                fileProvider = { target },
                decoder = ::decodeState,
                encoder = { data -> AppJson.DefaultEncoded.encodeToString(data) },
                clock = clock,
                sharedErrorFlow = _lastStorageError,
                onWarn = { err, msg -> Timber.w(err, "%s", msg) },
                onError = { err, msg -> Timber.e(err, "%s", msg) },
            )
        }
    }

    private fun decodeState(raw: String): AccountPriceAlertState {
        val parsed = AppJson.Lenient.decodeFromString<AccountPriceAlertState>(raw)
        require(parsed.schemaVersion == AccountPriceAlertState.SCHEMA_VERSION) {
            "Unsupported price alerts schemaVersion=${parsed.schemaVersion}"
        }
        return parsed
    }

    private fun sanitize(state: AccountPriceAlertState): AccountPriceAlertState {
        val seen = HashSet<String>()
        val cleanedRules = ArrayList<PriceAlertRule>(state.rules.size)
        for (rule in state.rules.take(MAX_RULES)) {
            val crop = rule.crop.trim()
            if (crop.isEmpty() || !seen.add(crop)) continue
            val range = AggregatorDataCatalog.cropPriceRange(crop)
            cleanedRules.add(
                rule.copy(
                    crop = crop,
                    targetPrice = rule.targetPrice.coerceIn(range.first, range.last),
                ),
            )
        }
        val cleanedNotified = state.notifiedKeys
            .asSequence()
            .map(String::trim)
            .filter(String::isNotEmpty)
            .toList()
            .takeLast(MAX_NOTIFIED_KEYS)
            .toSet()
        return state.copy(rules = cleanedRules, notifiedKeys = cleanedNotified)
    }

    companion object {
        const val DIR_NAME: String = "aggregator_price_alerts"
        const val MAX_RULES: Int = 64
        const val MAX_NOTIFIED_KEYS: Int = 500
        const val ALERT_TASK_ID: String = "AggregatorPriceAlert"

        /**
         * 纯逻辑菜价命中检测：
         * 1. 若 [respectMasterSwitch] 为 true 且 `state.enabled == false`，直接返回空结果；
         * 2. 仅扫描处于开放状态（`isStillOpen`）的 `VEGETABLE_PRICE` 帖子；
         * 3. 同一 `(windowKey, crop, listingId, matchedPrice)` 严格去重，避免重复刷屏推送；
         * 4. 为每条新命中构造结构化 [TaskNotificationEvent]（绝不包含 UID 或敏感凭据）。
         */
        fun evaluatePriceAlerts(
            state: AccountPriceAlertState,
            listings: List<AggregatorListingItem>,
            windowKey: String = "",
            respectMasterSwitch: Boolean = true,
            nowMs: Long = System.currentTimeMillis(),
        ): PriceAlertEvaluation {
            if (respectMasterSwitch && !state.enabled) {
                return PriceAlertEvaluation(emptyList(), emptyList())
            }
            val activeRulesByCrop = state.rules
                .filter { it.enabled && it.crop.isNotBlank() }
                .associateBy { it.crop.trim() }
            if (activeRulesByCrop.isEmpty() || listings.isEmpty()) {
                return PriceAlertEvaluation(emptyList(), emptyList())
            }

            val effectiveWindow = windowKey.trim().ifEmpty {
                AggregatorClock.windowKey(AggregatorEndpoint.VEGETABLE_PRICES, nowMs, AggregatorSource.CN)
            }
            val seenDedup = HashSet<String>(state.notifiedKeys)
            val hits = ArrayList<PriceAlertHit>()
            val events = ArrayList<TaskNotificationEvent>()

            for (listing in listings) {
                if (listing.channel != AggregatorChannel.VEGETABLE_PRICE || !listing.isStillOpen) continue
                val prices = listing.cropPrices
                if (prices.isEmpty()) continue
                for (entry in prices) {
                    val rule = activeRulesByCrop[entry.crop.trim()] ?: continue
                    val matchedPrice = entry.priceInt
                    if (matchedPrice < rule.targetPrice) continue
                    val dedupKey = "agg_price:$effectiveWindow:${rule.crop}:${listing.id}:$matchedPrice"
                    if (!seenDedup.add(dedupKey)) continue

                    val hit = PriceAlertHit(
                        crop = rule.crop,
                        targetPrice = rule.targetPrice,
                        matchedPrice = matchedPrice,
                        starCode = listing.starCode.trim(),
                        authorName = listing.authorName.trim(),
                        listingId = listing.id,
                        windowKey = effectiveWindow,
                        dedupKey = dedupKey,
                    )
                    hits.add(hit)
                    events.add(buildNotificationEvent(hit, nowMs))
                }
            }

            return PriceAlertEvaluation(
                hits = hits.sortedByDescending { it.matchedPrice },
                notifications = events,
            )
        }

        private fun buildNotificationEvent(
            hit: PriceAlertHit,
            nowMs: Long,
        ): TaskNotificationEvent {
            val codeSuffix = if (hit.starCode.isNotEmpty()) " (${hit.starCode})" else ""
            val kvEntries = buildList {
                add(DomainSection.KeyValues.Entry("crop", hit.crop))
                add(DomainSection.KeyValues.Entry("price", hit.matchedPrice.toString()))
                add(DomainSection.KeyValues.Entry("target", hit.targetPrice.toString()))
                if (hit.starCode.isNotEmpty()) {
                    add(DomainSection.KeyValues.Entry("star_code", hit.starCode))
                }
                if (hit.windowKey.isNotEmpty()) {
                    add(DomainSection.KeyValues.Entry("window", hit.windowKey))
                }
            }
            return TaskNotificationEvent(
                eventId = "price_alert_${UUID.randomUUID().toString().take(12)}",
                type = NotificationEventType.TASK_ALERT,
                severity = NotificationSeverity.INFO,
                taskRef = TaskRef(
                    taskId = ALERT_TASK_ID,
                    displayName = ALERT_TASK_ID,
                    domain = TaskDomains.CRAFT_SHOP,
                ),
                title = "${hit.crop} >= ${hit.targetPrice}",
                summary = "${hit.crop} ${hit.matchedPrice}$codeSuffix",
                sections = listOf(
                    DomainSection.KeyValues(
                        id = "aggregator_price_alert",
                        title = "PriceAlert",
                        entries = kvEntries,
                    ),
                ),
                timestampMs = nowMs,
                dedupKey = hit.dedupKey,
            )
        }

        internal fun accountDigest(accountKey: String): String {
            val normalized = accountKey.trim().ifEmpty { "default" }
            return sha256ShortHex("price_alerts:$normalized", 32)
        }
    }
}
