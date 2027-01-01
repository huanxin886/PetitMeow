package com.aliothmoon.maafw.living

import android.content.Context
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.storage.AtomicFileStore
import io.github.huanxin886.petitmeow.core.storage.AtomicReadResult
import io.github.huanxin886.petitmeow.core.storage.AtomicWriteResult
import java.io.File
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import kotlin.coroutines.cancellation.CancellationException
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString
import kotlinx.serialization.encodeToString
import timber.log.Timber

/** 愿望单顶层获取方式分区（手工制作 / 格连商店 / 其它来源）。 */
@Serializable
enum class WishSection(val wireId: String) {
    @SerialName("craft")
    CRAFT("craft"),

    @SerialName("glenn")
    GLENN("glenn"),

    @SerialName("other")
    OTHER("other"),
}

/** 同时可制作与在格连商店购买的家具在愿望单中的首选渠道。 */
@Serializable
enum class WishPreferredWay(val wireId: String) {
    @SerialName("craft")
    CRAFT("craft"),

    @SerialName("glenn")
    GLENN("glenn"),
}

/** 单条愿望记录（件数限定 1..999）。 */
@Serializable
data class WishItem(
    val count: Int = 1,
    val way: WishPreferredWay? = null,
)

/** 愿望单中解析出的单行条目。 */
data class WishRow(
    val id: String,
    val item: LivingItem,
    val count: Int,
    val preferredWay: WishPreferredWay? = null,
)

/** 单个币种的价格小计。 */
data class WishPrice(
    val currency: String,
    val amount: Int,
)

/** 愿望单手工制作分区的汇总材料需求。 */
data class WishMaterialNeed(
    val materialId: String,
    val name: String,
    val count: Int,
)

/** 按顶层获取方式（制作 / 格连 / 其它）拆分后的愿望行集合。 */
data class WishGroupedSections(
    val craft: List<WishRow> = emptyList(),
    val glenn: List<WishRow> = emptyList(),
    val other: List<WishRow> = emptyList(),
)

/** 按具体来源拆分后的愿望单分组及其独立分币种购买小计。 */
data class WishSourceGroup(
    val section: WishSection,
    val source: String,
    val rows: List<WishRow>,
    val subtotals: List<WishPrice>,
)

/**
 * 背包中单件成品的识别记录。
 * 仅当 [confirmed] 为 true、非过期（`!stale`）且无未认准槽位（`!hasUncertainSlots`）时，
 * [certainCount] 才返回确定数量；旧数或模糊槽位一律返回 `null`，不触发「库存已足够」也不在导入时抵扣。
 */
@Serializable
data class FinishedStockEntry(
    val count: Int? = null,
    val confirmed: Boolean = true,
    val stale: Boolean = false,
    val hasUncertainSlots: Boolean = false,
) {
    fun certainCount(): Int? =
        if (confirmed && !stale && !hasUncertainSlots && count != null && count >= 0) count else null

    companion object {
        fun confirmed(count: Int): FinishedStockEntry = FinishedStockEntry(
            count = count.coerceAtLeast(0),
            confirmed = true,
            stale = false,
            hasUncertainSlots = false,
        )

        fun stale(oldCount: Int): FinishedStockEntry = FinishedStockEntry(
            count = oldCount.coerceAtLeast(0),
            confirmed = false,
            stale = true,
            hasUncertainSlots = false,
        )

        fun uncertain(partialCount: Int? = null): FinishedStockEntry = FinishedStockEntry(
            count = partialCount?.coerceAtLeast(0),
            confirmed = false,
            stale = false,
            hasUncertainSlots = true,
        )
    }
}

/** 某账号下背包同款成品库存快照（不计图鉴收集标记，也不混入友邻版服饰）。 */
@Serializable
data class FinishedInventory(
    val accountId: String? = null,
    val entries: Map<String, FinishedStockEntry> = emptyMap(),
) {
    fun certainCountOf(itemId: String): Int? = entries[itemId]?.certainCount()
}

/** 按账号落盘的愿望单持久化快照。 */
@Serializable
data class AccountWishlistState(
    val schemaVersion: Int = SCHEMA_VERSION,
    val accountId: String,
    val wishes: Map<String, WishItem> = emptyMap(),
) {
    companion object {
        const val SCHEMA_VERSION = 1
    }
}

/** 愿望单写盘操作结果，显式暴露持久化状态以禁止静默丢写。 */
data class WishlistMutationResult(
    val state: AccountWishlistState,
    val writeResult: AtomicWriteResult,
)

/**
 * 家具与服饰愿望单分组、分来源分币种小计、成品缺口判定与按账号原子持久化（上游 MaaPetit PR #1883）。
 *
 * - 每个账号独立落盘至 `wishlist_<sha256前32位>.json`，既隔离单账号故障也避免 Windows/Android 路径中的 `:` 等非法字符与文件名 PII 泄露；
 * - 使用 [AppJson.DefaultEncoded] + [AtomicFileStore] 保障原子替换、`.bak` 备份与双损坏隔离。
 */
class WishlistStore(
    private val rootDir: File,
) {
    constructor(context: Context) : this(File(context.applicationContext.filesDir, DIR_NAME))

    private val ioLock = Any()

    fun load(accountId: String): AccountWishlistState = synchronized(ioLock) {
        val target = fileForAccount(accountId)
        when (val result = AtomicFileStore.readText(target, decoder = ::decodeState)) {
            AtomicReadResult.NotFound -> AccountWishlistState(accountId = accountId)
            is AtomicReadResult.Loaded -> sanitizeState(accountId, result.value)
            is AtomicReadResult.RecoveredFromBackup -> {
                Timber.w("Recovered wishlist from backup for account: %s", result.message)
                sanitizeState(accountId, result.value)
            }
            is AtomicReadResult.Corrupted -> {
                Timber.w("Wishlist corrupted and quarantined: %s", result.message)
                AccountWishlistState(accountId = accountId)
            }
        }
    }

    fun save(state: AccountWishlistState): AtomicWriteResult = synchronized(ioLock) {
        val normalized = sanitizeState(state.accountId, state)
        val encoded = AppJson.DefaultEncoded.encodeToString(normalized)
        AtomicFileStore.writeTextAtomic(
            target = fileForAccount(state.accountId),
            content = encoded,
            maintainBackup = true,
            existingValidator = ::isValidSerializedState,
        )
    }

    fun setWish(
        accountId: String,
        itemId: String,
        count: Int,
        way: WishPreferredWay? = null,
    ): WishlistMutationResult = synchronized(ioLock) {
        val current = load(accountId)
        val updated = LinkedHashMap(current.wishes)
        if (count <= 0) {
            updated.remove(itemId)
        } else {
            updated[itemId] = WishItem(
                count = clampWishCount(count),
                way = way ?: current.wishes[itemId]?.way,
            )
        }
        val next = current.copy(wishes = updated)
        val writeRes = save(next)
        WishlistMutationResult(state = if (writeRes.ok) next else current, writeResult = writeRes)
    }

    fun removeWishes(
        accountId: String,
        itemIds: Collection<String>,
    ): WishlistMutationResult = synchronized(ioLock) {
        val current = load(accountId)
        val updated = LinkedHashMap(current.wishes)
        for (id in itemIds) {
            updated.remove(id)
        }
        val next = current.copy(wishes = updated)
        val writeRes = save(next)
        WishlistMutationResult(state = if (writeRes.ok) next else current, writeResult = writeRes)
    }

    fun clear(accountId: String): AtomicWriteResult = synchronized(ioLock) {
        save(AccountWishlistState(accountId = accountId, wishes = emptyMap()))
    }

    internal fun fileForAccount(accountId: String): File =
        File(rootDir, "wishlist_${accountFileDigest(accountId)}.json")

    private fun decodeState(raw: String): AccountWishlistState {
        val decoded = AppJson.Lenient.decodeFromString<AccountWishlistState>(raw)
        if (decoded.schemaVersion != AccountWishlistState.SCHEMA_VERSION) {
            error("Unsupported wishlist schemaVersion=${decoded.schemaVersion}")
        }
        return decoded
    }

    private fun isValidSerializedState(raw: String): Boolean = try {
        decodeState(raw)
        true
    } catch (e: Exception) {
        if (e is CancellationException) throw e
        false
    }

    private fun sanitizeState(accountId: String, state: AccountWishlistState): AccountWishlistState {
        val cleaned = LinkedHashMap<String, WishItem>(state.wishes.size)
        for ((rawId, item) in state.wishes) {
            val id = rawId.trim()
            if (id.isNotEmpty() && item.count > 0) {
                cleaned[id] = WishItem(count = clampWishCount(item.count), way = item.way)
            }
        }
        return AccountWishlistState(
            schemaVersion = AccountWishlistState.SCHEMA_VERSION,
            accountId = accountId,
            wishes = cleaned,
        )
    }

    companion object {
        const val DIR_NAME = "living_wishlist"
        const val COINS = "碎钱"
        const val MAX_WISH_COUNT = 999
        const val OTHER_SOURCE_GROUP = "other"
        private const val SEPARATE_SOURCE_MIN_COUNT = 5

        /** 常用独立列出的三大渠道前缀（顺序决定愿望单展示顺序）。 */
        val LIVING_CHANNELS: List<String> = listOf("络米电视购", "星海唤舟", "星空街市")

        fun clampWishCount(count: Int): Int = count.coerceIn(1, MAX_WISH_COUNT)

        fun hasTwoWays(item: LivingItem): Boolean = !item.craft.isNullOrEmpty() && item.glenn != null

        fun wishSection(item: LivingItem, preferredWay: WishPreferredWay? = null): WishSection {
            val craftable = !item.craft.isNullOrEmpty()
            val atGlenn = item.glenn != null
            return when {
                craftable && atGlenn ->
                    if (preferredWay == WishPreferredWay.GLENN) WishSection.GLENN else WishSection.CRAFT
                craftable -> WishSection.CRAFT
                atGlenn -> WishSection.GLENN
                else -> WishSection.OTHER
            }
        }

        /**
         * 为图鉴中非制作、非格连商店的物品构建愿望单来源归类器（上游 PR #1883）。
         *
         * 归类规则：取 `livingWays(item).first()`，若命中 [LIVING_CHANNELS] 前缀则归一到该渠道名；
         * 属于三大渠道、来源未知（`unknown`）、带标价与货币的商店、或在非制作非格连条目中计数 >= 5 的来源各自单列，
         * 其余少见来源统一归入 `"other"`。
         */
        fun livingSourceGroups(items: List<LivingItem>): (LivingItem) -> String {
            fun channelOf(item: LivingItem): String {
                val first = LivingCatalog.livingWays(item).first()
                return LIVING_CHANNELS.firstOrNull { first.startsWith(it) } ?: first
            }

            val nonCraftNonGlenn = items.filter { it.craft.isNullOrEmpty() && it.glenn == null }
            val separate = LinkedHashSet<String>().apply {
                addAll(LIVING_CHANNELS)
                add(LivingCatalog.UNKNOWN_WAY)
            }
            for (item in nonCraftNonGlenn) {
                if (!item.currency.isNullOrBlank() && item.price != null) {
                    separate.add(channelOf(item))
                }
            }
            for ((source, count) in LivingCatalog.countLiving(nonCraftNonGlenn) { listOf(channelOf(it)) }) {
                if (count >= SEPARATE_SOURCE_MIN_COUNT) {
                    separate.add(source)
                }
            }
            return { item ->
                val source = channelOf(item)
                if (source in separate) source else OTHER_SOURCE_GROUP
            }
        }

        fun livingSourceGroups(catalog: LivingCatalog): (LivingItem) -> String =
            livingSourceGroups(catalog.items)

        /** 按图鉴顺序将愿望单拆分到制作、格连商店与其它三段。 */
        fun groupWishes(
            catalog: LivingCatalog,
            wishes: Map<String, WishItem>,
        ): WishGroupedSections {
            val craft = ArrayList<WishRow>()
            val glenn = ArrayList<WishRow>()
            val other = ArrayList<WishRow>()
            for (item in catalog.items) {
                val wish = wishes[item.itemId] ?: continue
                if (wish.count <= 0) continue
                val row = WishRow(
                    id = item.itemId,
                    item = item,
                    count = clampWishCount(wish.count),
                    preferredWay = wish.way,
                )
                when (wishSection(item, wish.way)) {
                    WishSection.CRAFT -> craft.add(row)
                    WishSection.GLENN -> glenn.add(row)
                    WishSection.OTHER -> other.add(row)
                }
            }
            return WishGroupedSections(craft = craft, glenn = glenn, other = other)
        }

        /** 计算单行愿望在所属分区的花费；制作分区或无价格资料返回 `null`。 */
        fun wishPrice(section: WishSection, row: WishRow): WishPrice? = when (section) {
            WishSection.CRAFT -> null
            WishSection.GLENN -> row.item.glenn?.let { WishPrice(currency = COINS, amount = it * row.count) }
            WishSection.OTHER -> {
                val currency = row.item.currency
                val unitPrice = row.item.price
                if (!currency.isNullOrBlank() && unitPrice != null) {
                    WishPrice(currency = currency, amount = unitPrice * row.count)
                } else {
                    null
                }
            }
        }

        /** 计算单个来源分组内各货币的购买小计（不同币种分列）。 */
        fun wishPrices(section: WishSection, rows: List<WishRow>): List<WishPrice> {
            if (section == WishSection.CRAFT) return emptyList()
            val totals = LinkedHashMap<String, Int>()
            for (row in rows) {
                val price = wishPrice(section, row) ?: continue
                totals[price.currency] = (totals[price.currency] ?: 0) + price.amount
            }
            return totals.entries.map { (currency, amount) -> WishPrice(currency = currency, amount = amount) }
        }

        /**
         * 计算多个来源分组的购买小计映射（`source -> List<WishPrice>`）。
         * 严格按来源隔离，绝不跨不同来源合并货币（即使「格连商店」与「新春节碎钱小铺」均使用「碎钱」）。
         */
        fun wishPrices(sectionEntries: List<WishSourceGroup>): Map<String, List<WishPrice>> {
            val result = LinkedHashMap<String, List<WishPrice>>(sectionEntries.size)
            for (group in sectionEntries) {
                result[group.source] = wishPrices(group.section, group.rows)
            }
            return result
        }

        /** 生成愿望单最终来源分组及每组独立的分币种购买小计。 */
        fun wishGroups(
            catalog: LivingCatalog,
            groups: WishGroupedSections,
        ): List<WishSourceGroup> {
            val sourceOf = livingSourceGroups(catalog)
            val bySource = LinkedHashMap<String, MutableList<WishRow>>()
            for (row in groups.other) {
                val source = sourceOf(row.item)
                bySource.getOrPut(source) { ArrayList() }.add(row)
            }

            val result = ArrayList<WishSourceGroup>()
            fun addGroup(section: WishSection, source: String, rows: List<WishRow>) {
                if (rows.isNotEmpty()) {
                    result.add(
                        WishSourceGroup(
                            section = section,
                            source = source,
                            rows = rows,
                            subtotals = wishPrices(section, rows),
                        ),
                    )
                }
            }

            addGroup(WishSection.CRAFT, LivingCatalog.CRAFT_WAY, groups.craft)
            addGroup(WishSection.GLENN, LivingCatalog.GLENN_WAY, groups.glenn)
            for (channel in LIVING_CHANNELS) {
                val channelRows = bySource.remove(channel) ?: continue
                addGroup(WishSection.OTHER, channel, channelRows)
            }
            for ((source, rows) in bySource) {
                if (source != OTHER_SOURCE_GROUP && source != LivingCatalog.UNKNOWN_WAY) {
                    addGroup(WishSection.OTHER, source, rows)
                }
            }
            addGroup(WishSection.OTHER, OTHER_SOURCE_GROUP, bySource[OTHER_SOURCE_GROUP].orEmpty())
            addGroup(WishSection.OTHER, LivingCatalog.UNKNOWN_WAY, bySource[LivingCatalog.UNKNOWN_WAY].orEmpty())
            return result
        }

        /** 汇总愿望单制作分区所需材料，按总用量降序排列。 */
        fun wishMaterials(
            catalog: LivingCatalog,
            craftRows: List<WishRow>,
        ): List<WishMaterialNeed> {
            val totals = LinkedHashMap<String, Int>()
            for (row in craftRows) {
                val recipe = row.item.craft ?: continue
                for ((materialId, each) in recipe) {
                    totals[materialId] = (totals[materialId] ?: 0) + each * row.count
                }
            }
            return totals.entries
                .map { (materialId, total) ->
                    WishMaterialNeed(
                        materialId = materialId,
                        name = catalog.materialName(materialId),
                        count = total,
                    )
                }
                .sortedByDescending { it.count }
        }

        /**
         * 计算距离愿望件数还差几件成品（`0` 表示库存已足够）。
         * 仅对照已确认的同款成品数量；无库存记录、旧数或模糊槽位一律返回 `null`。
         */
        fun livingShortfall(
            inventory: FinishedInventory?,
            itemId: String,
            desiredCount: Int,
        ): Int? {
            val held = inventory?.certainCountOf(itemId) ?: return null
            return (desiredCount - held).coerceAtLeast(0)
        }

        fun livingShortfall(
            inventory: FinishedInventory?,
            entry: WishRow,
            desiredCount: Int = entry.count,
        ): Int? = livingShortfall(inventory = inventory, itemId = entry.id, desiredCount = desiredCount)

        private fun accountFileDigest(accountId: String): String {
            val bytes = MessageDigest.getInstance("SHA-256")
                .digest(accountId.toByteArray(StandardCharsets.UTF_8))
            val hex = StringBuilder(32)
            for (index in 0..<16) {
                val unsigned = bytes[index].toInt() and 0xFF
                hex.append(HEX_CHARS[unsigned ushr 4])
                hex.append(HEX_CHARS[unsigned and 0x0F])
            }
            return hex.toString()
        }

        private const val HEX_CHARS = "0123456789abcdef"
    }
}
