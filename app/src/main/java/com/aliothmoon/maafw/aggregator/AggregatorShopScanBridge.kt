package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.bazaar.planShopFill
import com.aliothmoon.maafw.runner.ParsedMetricPayload
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.util.Locale
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CompletableDeferred
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.channels.Channel
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.launch
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import timber.log.Timber

/** C++ `PetitShopItemScan` 单条格连商店扫描商品记录。 */
@Serializable
data class ScannedShopItem(
    val name: String,
    val tab: String = "",
    val price: Int? = null,
    val soldOut: Boolean = false,
)

/**
 * C++ `PetitShopItemScan` 结构化扫描事件模型（与 `w2-shopscan` 事件契约 1:1 对齐）。
 *
 * `autoPublishDraft` 仅指示自动写入本地发布草稿供用户审阅，**严禁自动静默联网发布**。
 */
@Serializable
data class ShopItemScanResult(
    val schemaVersion: Int = 1,
    val dayKey: String = "",
    val tabsScanned: List<String> = emptyList(),
    val items: List<ScannedShopItem> = emptyList(),
    val truncated: Boolean = false,
    val autoPublishDraft: Boolean = true,
    val receivedAtMs: Long = 0L,
    val accountKey: String? = null,
)

/**
 * `PetitShopItemScan` 扫描结果到聚合站发布草稿的事件总线与桥接器。
 *
 * - 监听 C++ 侧通过 `@@PETIT:METRIC@@` 上报的 `shop_item_scan_result` 载荷；
 * - 仅将识别到的在售商品名合并构造为本地 [AggregatorPublishDraft.Shop]，供用户在弹窗中确认发布，
 *   全链路零静默联网。
 */
object AggregatorShopScanBridge {

    const val EVENT_SHOP_ITEM_SCAN_RESULT: String = "shop_item_scan_result"

    private val lock = Any()
    private val _latestScan = MutableStateFlow<ShopItemScanResult?>(null)
    val latestScan: StateFlow<ShopItemScanResult?> = _latestScan.asStateFlow()

    private val _pendingDraftEvents = MutableSharedFlow<AggregatorPublishDraft.Shop>(
        replay = 0,
        extraBufferCapacity = 8,
    )
    val pendingDraftEvents: SharedFlow<AggregatorPublishDraft.Shop> = _pendingDraftEvents.asSharedFlow()

    private sealed interface PersistCommand {
        data class SaveDraft(
            val result: ShopItemScanResult,
            val previewDraft: AggregatorPublishDraft.Shop,
            val storeProvider: (() -> AggregatorIdentityStore?)?,
        ) : PersistCommand

        data class Flush(val done: CompletableDeferred<Unit>) : PersistCommand
    }

    @Volatile
    private var identityStoreProvider: (() -> AggregatorIdentityStore?)? = null

    @Volatile
    private var persistHostScope: CoroutineScope? = null

    private var persistChannel: Channel<PersistCommand>? = null
    private var persistWorkerJob: Job? = null

    fun initialize(
        identityStoreProvider: () -> AggregatorIdentityStore?,
        ioScope: CoroutineScope? = null,
    ) {
        synchronized(lock) {
            this.identityStoreProvider = identityStoreProvider
            if (ioScope != null && this.persistHostScope !== ioScope) {
                resetPersistWorkerLocked()
                this.persistHostScope = ioScope
            }
        }
    }

    /** 扫描结果是否包含至少一条未售罄且名称非空的有效商品。 */
    fun hasPublishableItems(result: ShopItemScanResult): Boolean =
        result.items.any { !it.soldOut && it.name.trim().isNotEmpty() }

    /** 统计扫描结果中未售罄且名称非空的有效商品数量。 */
    fun publishableItemCount(result: ShopItemScanResult): Int =
        result.items.count { !it.soldOut && it.name.trim().isNotEmpty() }

    /** 供 `LiveRunMetricsBus.recordMetric` 转发调用。 */
    fun onMetric(payload: ParsedMetricPayload) {
        val phase = payload.phase?.trim()?.lowercase(Locale.ROOT) ?: return
        if (phase != EVENT_SHOP_ITEM_SCAN_RESULT) return
        val raw = payload.rawJson?.takeIf(String::isNotBlank) ?: return
        onScanResultJson(raw)
    }

    /**
     * 解析原始 `shop_item_scan_result` JSON，更新 [latestScan]，并在 `autoPublishDraft == true` 时
     * 仅本地生成草稿并投递至 [pendingDraftEvents]（同时可选回写至已绑定的 [AggregatorIdentityStore]）。
     */
    fun onScanResultJson(
        payloadJson: String,
        nowMs: Long = System.currentTimeMillis(),
    ): ShopItemScanResult? {
        val trimmed = payloadJson.trim()
        if (trimmed.isEmpty()) return null
        val obj = try {
            AppJson.Lenient.parseToJsonElement(trimmed) as? JsonObject
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w(e, "AggregatorShopScanBridge: invalid scan JSON")
            return null
        } ?: return null

        val eventName = obj.str("event").ifEmpty { obj.str("phase") }.lowercase(Locale.ROOT)
        if (eventName.isNotEmpty() && eventName != EVENT_SHOP_ITEM_SCAN_RESULT) {
            return null
        }

        val schemaVersion = obj.intVal("schema_version") ?: obj.intVal("schemaVersion") ?: 1
        val dayKey = obj.str("day_key").ifEmpty { obj.str("dayKey") }
        val truncated = obj.boolVal("truncated") ?: false
        val autoPublishDraft = obj.boolVal("auto_publish_draft") ?: obj.boolVal("autoPublishDraft") ?: true
        val accountKey = obj.str("account_key").ifEmpty { obj.str("account") }.ifEmpty { null }
        val tabsScanned = ((obj["tabs_scanned"] ?: obj["tabsScanned"]) as? JsonArray)
            ?.mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf(String::isNotEmpty) }
            .orEmpty()

        val rawItems = obj["items"] as? JsonArray ?: JsonArray(emptyList())
        val parsedItems = ArrayList<ScannedShopItem>(rawItems.size)
        val seenNames = HashSet<String>()
        for (el in rawItems) {
            val itemObj = el as? JsonObject ?: continue
            val name = itemObj.str("name").ifEmpty { itemObj.str("item_name") }
            if (name.isEmpty()) continue
            val normKey = AggregatorShopCatalog.normalizeKey(name)
            if (!seenNames.add(normKey)) continue
            val tab = itemObj.str("tab")
            val price = itemObj.intVal("price")?.takeIf { it > 0 }
            val soldOut = itemObj.boolVal("sold_out") ?: itemObj.boolVal("soldOut") ?: false
            parsedItems.add(
                ScannedShopItem(
                    name = name,
                    tab = tab,
                    price = price,
                    soldOut = soldOut,
                ),
            )
        }

        val result = ShopItemScanResult(
            schemaVersion = schemaVersion,
            dayKey = dayKey,
            tabsScanned = tabsScanned,
            items = parsedItems,
            truncated = truncated,
            autoPublishDraft = autoPublishDraft,
            receivedAtMs = nowMs,
            accountKey = accountKey,
        )
        publishScanResult(result)
        return result
    }

    /**
     * 写入最新扫描结果；若存在未售罄有效商品且开启本地草稿预填，则在后台串行 IO 协程落盘并广播草稿事件（绝不联网、不阻塞指标线程）。
     */
    fun publishScanResult(result: ShopItemScanResult): AggregatorPublishDraft.Shop? {
        if (!hasPublishableItems(result)) return null
        val previewDraft = buildShopDraft(
            result = result,
            identity = null,
            excludeSoldOut = true,
            existingNamesRaw = "",
        )
        if (previewDraft.names.isBlank()) return null

        _latestScan.value = result
        if (!result.autoPublishDraft) return null

        enqueuePersistCommand(
            PersistCommand.SaveDraft(
                result = result,
                previewDraft = previewDraft,
                storeProvider = identityStoreProvider,
            ),
        )
        return previewDraft
    }

    private fun enqueuePersistCommand(cmd: PersistCommand) {
        val channel = synchronized(lock) { ensurePersistChannelLocked() }
        channel.trySend(cmd)
    }

    private fun ensurePersistChannelLocked(): Channel<PersistCommand> {
        val existing = persistChannel
        val existingJob = persistWorkerJob
        if (existing != null && existingJob != null && existingJob.isActive) {
            return existing
        }
        val channel = Channel<PersistCommand>(Channel.UNLIMITED)
        val scope = persistHostScope ?: CoroutineScope(SupervisorJob() + MaaDispatchers.IO)
        persistChannel = channel
        persistWorkerJob = scope.launch(MaaDispatchers.IO) {
            for (cmd in channel) {
                when (cmd) {
                    is PersistCommand.SaveDraft -> persistDraftOnIo(cmd)
                    is PersistCommand.Flush -> cmd.done.complete(Unit)
                }
            }
        }
        return channel
    }

    private fun persistDraftOnIo(cmd: PersistCommand.SaveDraft) {
        try {
            val store = cmd.storeProvider?.invoke()
            if (store != null) {
                store.ensureLoaded()
                val existingDraft = store.getDraft(AggregatorChannel.SHOP) as? AggregatorPublishDraft.Shop
                val mergedDraft = buildShopDraft(
                    result = cmd.result,
                    identity = existingDraft?.identity ?: store.defaultPublishIdentity(),
                    excludeSoldOut = true,
                    existingNamesRaw = existingDraft?.names.orEmpty(),
                )
                if (mergedDraft.names.isNotBlank()) {
                    store.saveDraft(AggregatorChannel.SHOP, mergedDraft)
                    _pendingDraftEvents.tryEmit(mergedDraft)
                }
            } else if (cmd.previewDraft.names.isNotBlank()) {
                _pendingDraftEvents.tryEmit(cmd.previewDraft)
            }
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w(e, "AggregatorShopScanBridge: failed to persist shop scan draft")
        }
    }

    private fun resetPersistWorkerLocked() {
        persistWorkerJob?.cancel()
        persistWorkerJob = null
        persistChannel?.close()
        persistChannel = null
    }

    internal suspend fun awaitPendingDraftSavesForTest() {
        val channel = synchronized(lock) { persistChannel } ?: return
        val done = CompletableDeferred<Unit>()
        if (channel.trySend(PersistCommand.Flush(done)).isSuccess) {
            done.await()
        }
    }

    /**
     * 基于扫描结果构造格连商店发布草稿（复用 [planShopFill] 严格执行 50 条容量与 15 字上限去重合并）。
     */
    fun buildShopDraft(
        result: ShopItemScanResult,
        identity: AggregatorPublishIdentity? = null,
        excludeSoldOut: Boolean = true,
        existingNamesRaw: String = "",
    ): AggregatorPublishDraft.Shop {
        val candidateNames = result.items
            .asSequence()
            .filter { !excludeSoldOut || !it.soldOut }
            .map { it.name.trim() }
            .filter(String::isNotEmpty)
            .toList()
        val plan = planShopFill(existingNamesRaw, candidateNames)
        return AggregatorPublishDraft.Shop(
            names = plan.next,
            identity = identity,
        )
    }

    /** 消费并清空最近一次扫描结果（防止页面重建重复弹出预填提示）。 */
    fun consumeLatestScan(): ShopItemScanResult? = synchronized(lock) {
        val current = _latestScan.value
        _latestScan.value = null
        current
    }

    internal fun resetForTest() {
        synchronized(lock) {
            resetPersistWorkerLocked()
            persistHostScope = null
            identityStoreProvider = null
            _latestScan.value = null
        }
    }

    private fun JsonObject.intVal(key: String): Int? =
        (this[key] as? JsonPrimitive)?.takeIf { !it.isString }?.intOrNull

    private fun JsonObject.boolVal(key: String): Boolean? =
        (this[key] as? JsonPrimitive)?.takeIf { !it.isString }?.booleanOrNull
}
