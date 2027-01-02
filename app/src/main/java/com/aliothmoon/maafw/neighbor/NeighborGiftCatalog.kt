package com.aliothmoon.maafw.neighbor

import android.content.Context
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.util.Locale
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive

/** 友邻图鉴数据资产路径。 */
const val NEIGHBORS_ASSET_PATH: String = "data/neighbors.json"

/** BWIKI 友邻礼物标签资产路径。 */
const val NEIGHBOR_GIFT_TAGS_ASSET_PATH: String = "data/neighborGiftTags.json"

/** 家具图鉴资产路径。 */
const val FURNITURE_ASSET_PATH: String = "data/furniture.json"

/** 服饰图鉴资产路径。 */
const val CLOTHING_ASSET_PATH: String = "data/clothing.json"

/**
 * 友邻版服饰与玩家自穿服饰同名同图，但在游戏内属于独立物品，ID 固定偏移 +1,100,000（上游 PR #1679/#1680）。
 */
const val NEIGHBOR_VERSION_OFFSET: Long = 1_100_000L

/** 将普通服饰物品 ID 映射为友邻版服饰 ID。 */
fun neighborVersionId(id: Long): Long = id + NEIGHBOR_VERSION_OFFSET

/** 按物品类别返回实际赠礼/背包计数所使用的 ID（服饰取友邻版，其余取原 ID）。 */
fun givenItemId(plainId: Long, isClothing: Boolean): Long =
    if (isClothing) neighborVersionId(plainId) else plainId

/** 友邻体型及对应友邻服饰尺码（从大到小：L / M / S）。 */
enum class NeighborBodySize(val key: String, val letter: String) {
    LARGE("large", "L"),
    MEDIUM("medium", "M"),
    SMALL("small", "S"),
    ;

    companion object {
        fun fromKey(raw: String): NeighborBodySize? {
            val normalized = raw.trim().lowercase(Locale.ROOT)
            return entries.firstOrNull { it.key == normalized }
        }
    }
}

/** 家具可赠状态（上游 PR #1679/#1682 依游戏送礼界面归纳）。 */
enum class FurnitureGiving {
    CAN,
    REFUSED,
    UNSURE,
}

/** 生活图鉴分类（家具 / 服饰）。 */
enum class LivingCatalogKind {
    FURNITURE,
    CLOTHING,
}

/** 礼物标签清单来源。 */
enum class GiftTagSource {
    LOCAL,
    WIKI,
    RECIPE,
}

@Serializable
data class NeighborLocalizedNames(
    @SerialName("zh-CN") val zhCn: String = "",
    @SerialName("zh-TW") val zhTw: String = "",
    val en: String = "",
) {
    fun resolve(languageTag: String = "zh-CN"): String {
        val norm = languageTag.trim().lowercase(Locale.ROOT)
        val preferred = when {
            norm.startsWith("en") -> en
            norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> zhTw
            else -> zhCn
        }
        return preferred.ifBlank { zhCn.ifBlank { zhTw.ifBlank { en } } }
    }
}

@Serializable
data class NeighborBirthday(
    val month: Int = 0,
    val day: Int = 0,
)

@Serializable
data class NeighborSchedule(
    val out: String = "",
    val home: String = "",
)

@Serializable
data class NeighborRecipeRef(
    val id: String = "",
    val itemId: Long = 0L,
    val names: NeighborLocalizedNames = NeighborLocalizedNames(),
)

@Serializable
data class NeighborBestieOutfit(
    val itemId: Long = 0L,
    val names: NeighborLocalizedNames = NeighborLocalizedNames(),
)

/** 友邻偏好条目：点名物品（带 `itemId`）或标签（`kind == "tag"`，无 `itemId`）。 */
@Serializable
data class NeighborGiftEntry(
    val kind: String = "",
    val name: String = "",
    val itemId: Long? = null,
    val itemCount: Int? = null,
    val preview: List<String> = emptyList(),
) {
    val isTag: Boolean get() = kind == "tag"
    val cleanTagName: String get() = name.removePrefix("#")
}

@Serializable
data class NeighborGiftPreferences(
    val love: List<NeighborGiftEntry> = emptyList(),
    val like: List<NeighborGiftEntry> = emptyList(),
    val dislike: List<NeighborGiftEntry> = emptyList(),
) {
    fun entriesFor(reaction: GiftReaction): List<NeighborGiftEntry> = when (reaction) {
        GiftReaction.LOVE -> love
        GiftReaction.LIKE -> like
        GiftReaction.DISLIKE -> dislike
    }
}

@Serializable
data class NeighborProfileData(
    val id: String,
    val gameId: Int,
    val size: String,
    val names: NeighborLocalizedNames = NeighborLocalizedNames(),
    val gender: String = "",
    val birthday: NeighborBirthday? = null,
    val schedule: NeighborSchedule? = null,
    val friendId: String? = null,
    val recipe: NeighborRecipeRef? = null,
    val nickname: String = "",
    val playerNicknames: List<String> = emptyList(),
    val hobbies: List<String> = emptyList(),
    val bestieOutfit: NeighborBestieOutfit? = null,
    val gifts: NeighborGiftPreferences = NeighborGiftPreferences(),
    val encounterIsletIds: List<String> = emptyList(),
) {
    val bodySize: NeighborBodySize? get() = NeighborBodySize.fromKey(size)
}

@Serializable
data class GiftTagWikiSource(
    val name: String = "",
    val license: String = "",
    val retrieved: String = "",
    val pages: List<String> = emptyList(),
    val note: String = "",
)

@Serializable
data class NeighborGiftTagsFile(
    val source: GiftTagWikiSource = GiftTagWikiSource(),
    val tags: Map<String, List<String>> = emptyMap(),
)

@Serializable
data class LivingKindSpec(
    val name: String = "",
    val group: String? = null,
)

@Serializable
data class LivingItem(
    val id: Long,
    val name: String,
    val kind: String,
    val sub: String? = null,
    val quality: Int = 1,
    val size: List<Double> = emptyList(),
    val colors: List<String> = emptyList(),
    val materials: List<String> = emptyList(),
    val styles: List<String> = emptyList(),
    val set: String? = null,
    val sell: Int? = null,
    val glenn: Int? = null,
    val price: Int? = null,
    val currency: String? = null,
    val craft: Map<String, Int>? = null,
    val sources: List<String> = emptyList(),
    val neighbor: Boolean = false,
    val neighborPrice: Int? = null,
) {
    val hasCraft: Boolean get() = !craft.isNullOrEmpty()
}

@Serializable
data class LivingCatalogFile(
    val kinds: Map<String, LivingKindSpec> = emptyMap(),
    val sets: List<String> = emptyList(),
    val materials: Map<String, String> = emptyMap(),
    val items: List<LivingItem> = emptyList(),
)

data class LivingEntry(
    val catalogKind: LivingCatalogKind,
    val item: LivingItem,
    val kindName: String,
)

data class GiftTagItems(
    val source: GiftTagSource,
    val items: List<String>,
    val inferred: List<String> = emptyList(),
    val refused: List<String> = emptyList(),
    val unsure: List<String> = emptyList(),
) {
    /** 清单总件数（含不可赠与未确认家具），与标签卡片展示数字一致。 */
    val totalCount: Int get() = items.size + inferred.size + refused.size + unsure.size
}

private val ALL_BODY_SIZES: Set<NeighborBodySize> = linkedSetOf(
    NeighborBodySize.LARGE,
    NeighborBodySize.MEDIUM,
    NeighborBodySize.SMALL,
)

private val NO_LARGE_BODY_SIZES: Set<NeighborBodySize> = linkedSetOf(
    NeighborBodySize.MEDIUM,
    NeighborBodySize.SMALL,
)

/** 尺码不全的服饰部位：下装（bottoms）与鞋子（footwear）没有 L 号（大体型友邻不可穿）。 */
private val NO_LARGE_CLOTHING_KINDS: Set<String> = setOf("bottoms", "footwear")

/** 返回该服饰部位支持的友邻体型集合。 */
fun allowedSizes(kind: String): Set<NeighborBodySize> =
    if (kind in NO_LARGE_CLOTHING_KINDS) NO_LARGE_BODY_SIZES else ALL_BODY_SIZES

/** 仅返回尺码受限部位的尺码说明（如 `"M/S"`）；全尺码返回空串。 */
fun limitedSizes(kind: String): String {
    val sizes = allowedSizes(kind)
    return if (sizes.size == ALL_BODY_SIZES.size) {
        ""
    } else {
        sizes.joinToString("/") { it.letter }
    }
}

/**
 * 判定家具是否可赠送（上游 PR #1679/#1682）。
 *
 * - 桥梁/坡道（`infrastructure`）、无售价、星海唤舟获得、相片及实测不可选清单（21 件，含可自制的银杏叶长椅）均不可赠；
 * - 其余家具若可自制、在实测可赠清单（6 件）中，或不带任务/亲密度/纪念礼奖励来源，则可赠；否则暂记 `UNSURE`。
 */
fun furnitureGiving(
    name: String,
    kind: String,
    sell: Int?,
    sources: Collection<String> = emptyList(),
    hasCraft: Boolean = false,
): FurnitureGiving {
    if (kind == "infrastructure" ||
        sell == null ||
        "星海唤舟获得" in sources ||
        name.endsWith("相片") ||
        name in NeighborGiftCatalog.SEEN_REFUSED
    ) {
        return FurnitureGiving.REFUSED
    }
    val canGive = hasCraft ||
        name in NeighborGiftCatalog.SEEN_TO_GIVE ||
        sources.none { it in NeighborGiftCatalog.REWARDS }
    return if (canGive) FurnitureGiving.CAN else FurnitureGiving.UNSURE
}

/** 按图鉴物品判定家具可赠状态。 */
fun furnitureGiving(item: LivingItem): FurnitureGiving = furnitureGiving(
    name = item.name,
    kind = item.kind,
    sell = item.sell,
    sources = item.sources,
    hasCraft = item.hasCraft,
)

/**
 * 判定家具或服饰能否赠予指定体型的友邻：
 * - 服饰必须存在友邻版（`neighbor == true`）且体型在 `allowedSizes(kind)` 内；
 * - 家具必须满足 `furnitureGiving == CAN`。
 */
fun isGiftable(
    catalogKind: LivingCatalogKind,
    item: LivingItem,
    neighborSize: NeighborBodySize?,
): Boolean = when (catalogKind) {
    LivingCatalogKind.CLOTHING -> item.neighbor && neighborSize != null && neighborSize in allowedSizes(item.kind)
    LivingCatalogKind.FURNITURE -> furnitureGiving(item) == FurnitureGiving.CAN
}

fun isGiftable(item: LivingEntry, neighborSize: NeighborBodySize?): Boolean =
    isGiftable(item.catalogKind, item.item, neighborSize)

fun isGiftable(item: LivingEntry, neighborSizeKey: String): Boolean =
    isGiftable(item.catalogKind, item.item, NeighborBodySize.fromKey(neighborSizeKey))

/** 标签卡片预览样本（最多 24 件）：资料预选在先，随后补齐可赠清单与花色推测，不含不可赠家具。 */
fun giftTagSamples(preview: List<String>, list: GiftTagItems?, maxSamples: Int = 24): List<String> {
    if (list == null || maxSamples <= 0) return emptyList()
    val valid = LinkedHashSet<String>(list.items.size + list.inferred.size)
    valid.addAll(list.items)
    valid.addAll(list.inferred)
    val ordered = LinkedHashSet<String>(minOf(maxSamples, valid.size))
    for (name in preview) {
        if (name in valid) {
            ordered.add(name)
            if (ordered.size >= maxSamples) return ordered.toList()
        }
    }
    for (name in valid) {
        ordered.add(name)
        if (ordered.size >= maxSamples) break
    }
    return ordered.toList()
}

/**
 * 友邻礼物目录（PR #1679/#1680）：
 * 统一装载 10 位真实友邻、BWIKI 礼物标签、家具与服饰图鉴，并提供标签解析、可赠判定与偏好接收模型构建。
 */
class NeighborGiftCatalog(
    val neighbors: List<NeighborProfileData>,
    val wikiSource: GiftTagWikiSource,
    val wikiTags: Map<String, List<String>>,
    val furnitureCatalog: LivingCatalogFile = LivingCatalogFile(),
    val clothingCatalog: LivingCatalogFile = LivingCatalogFile(),
    val localTagItems: Map<String, Pair<GiftTagSource, List<String>>> = emptyMap(),
    val flowerColorsByName: Map<String, String> = emptyMap(),
) {
    val neighborsById: Map<String, NeighborProfileData> = neighbors.associateBy { it.id }

    /** 合并家具与服饰图鉴，按中文名索引（与上游 `livingLookup` 一致）。 */
    val livingByName: Map<String, LivingEntry>

    /** 每个标签在 BWIKI 筛选表与所有友邻资料 `preview` 中的并集。 */
    private val listedByTag: Map<String, Set<String>>

    init {
        val living = LinkedHashMap<String, LivingEntry>(
            furnitureCatalog.items.size + clothingCatalog.items.size,
        )
        for (item in furnitureCatalog.items) {
            val kindName = furnitureCatalog.kinds[item.kind]?.name ?: item.kind
            living[item.name] = LivingEntry(LivingCatalogKind.FURNITURE, item, kindName)
        }
        for (item in clothingCatalog.items) {
            val kindName = clothingCatalog.kinds[item.kind]?.name ?: item.kind
            living[item.name] = LivingEntry(LivingCatalogKind.CLOTHING, item, kindName)
        }
        livingByName = living

        val previews = LinkedHashMap<String, LinkedHashSet<String>>()
        for (neighbor in neighbors) {
            for (reaction in GiftReaction.entries) {
                for (gift in neighbor.gifts.entriesFor(reaction)) {
                    if (!gift.isTag || gift.preview.isEmpty()) continue
                    previews.getOrPut(gift.cleanTagName) { LinkedHashSet() }.addAll(gift.preview)
                }
            }
        }
        val listed = LinkedHashMap<String, LinkedHashSet<String>>(wikiTags.size + previews.size)
        for ((rawTag, names) in wikiTags) {
            val tag = if (rawTag == LEGACY_FERTILIZER_TAG_NAME) CANONICAL_FERTILIZER_TAG_NAME else rawTag
            listed.getOrPut(tag) { LinkedHashSet() }.addAll(names)
        }
        for ((rawTag, previewNames) in previews) {
            val tag = if (rawTag == LEGACY_FERTILIZER_TAG_NAME) CANONICAL_FERTILIZER_TAG_NAME else rawTag
            listed.getOrPut(tag) { LinkedHashSet() }.addAll(previewNames)
        }
        listedByTag = listed
    }

    fun neighbor(neighborId: String): NeighborProfileData? = neighborsById[neighborId]

    fun sizeOf(neighborId: String): NeighborBodySize? = neighborsById[neighborId]?.bodySize

    fun isGiftable(entry: LivingEntry, neighborId: String): Boolean =
        isGiftable(entry.catalogKind, entry.item, sizeOf(neighborId))

    /** 判断家具/服饰是否命中指定标签（细分类、大类名、颜色、材质、风格或玩家整理的清单）。 */
    fun fitsTag(entry: LivingEntry, tag: String): Boolean {
        val key = tag.removePrefix("#")
        val item = entry.item
        return item.sub == key ||
            entry.kindName == key ||
            key in item.colors ||
            key in item.materials ||
            key in item.styles ||
            item.name in (listedByTag[key] ?: emptySet())
    }

    fun hasGiftTag(entry: LivingEntry, tag: String, neighborId: String): Boolean =
        isGiftable(entry, neighborId) && fitsTag(entry, tag)

    /** 友邻对单件家具/服饰的所有送礼反应；不可赠时返回空列表。 */
    fun livingGiftReactions(entry: LivingEntry, neighborId: String): List<GiftReaction> {
        val profile = neighborsById[neighborId] ?: return emptyList()
        if (!isGiftable(entry, neighborId)) return emptyList()
        return GiftReaction.entries.filter { reaction ->
            profile.gifts.entriesFor(reaction).any { gift ->
                if (gift.isTag) {
                    hasGiftTag(entry, gift.cleanTagName, neighborId)
                } else {
                    gift.name == entry.item.name
                }
            }
        }
    }

    /**
     * 解析标签对应的可赠清单、同色推测花朵与不可赠/未确认家具分组。
     * 不依赖家具/服饰图鉴的标签（本地图鉴标签及甲虫/树生水果/肥料）无需 `neighborId` 即可返回；
     * 涉及家具/服饰的标签需同时具备生活图鉴数据与友邻体型信息。
     */
    fun giftTagItems(tag: String, neighborId: String? = null): GiftTagItems? {
        val rawKey = tag.removePrefix("#")
        val key = if (rawKey == LEGACY_FERTILIZER_TAG_NAME) CANONICAL_FERTILIZER_TAG_NAME else rawKey
        if (key in OTHER_WIKI_TAGS) {
            val items = listedByTag[key]?.toList().orEmpty()
            return if (items.isNotEmpty()) GiftTagItems(source = GiftTagSource.WIKI, items = items) else null
        }
        localTagItems[key]?.let { (source, items) ->
            return if (items.isNotEmpty()) GiftTagItems(source = source, items = items) else null
        }
        if (livingByName.isEmpty()) return null
        val neighborSize = neighborId?.let(::sizeOf)
        val fitting = livingByName.values.filter { fitsTag(it, key) }
        val giftableItems = fitting
            .filter { isGiftable(it.catalogKind, it.item, neighborSize) }
            .map { it.item.name }
        if (giftableItems.isEmpty()) {
            // 非家具/服饰标签（如作物「辣椒」、菜肴「荤菜/甜点」、生物「水生/海岸生物」）不在 livingByName 中，
            // 回退到 neighbors.json preview / wikiTags 已收录的非生活类物品清单（排除被拒家具/禁穿服饰）
            val nonLivingListed = listedByTag[key]
                ?.filter { it !in livingByName }
                .orEmpty()
            if (nonLivingListed.isNotEmpty()) {
                val source = if (key in wikiTags) GiftTagSource.WIKI else GiftTagSource.LOCAL
                return GiftTagItems(source = source, items = nonLivingListed)
            }
            return null
        }

        val inferredFlowers = flowerColorsByName.entries
            .filter { (_, color) -> FLOWER_COLOR_TAGS[color] == key }
            .map { (name, _) -> name }
        val refusedFurniture = fitting
            .filter { it.catalogKind == LivingCatalogKind.FURNITURE && furnitureGiving(it.item) == FurnitureGiving.REFUSED }
            .map { it.item.name }
        val unsureFurniture = fitting
            .filter { it.catalogKind == LivingCatalogKind.FURNITURE && furnitureGiving(it.item) == FurnitureGiving.UNSURE }
            .map { it.item.name }

        val source = if (key in wikiTags) GiftTagSource.WIKI else GiftTagSource.LOCAL
        return GiftTagItems(
            source = source,
            items = giftableItems,
            inferred = inferredFlowers,
            refused = refusedFurniture,
            unsure = unsureFurniture,
        )
    }

    /** 统一解析标签偏好与点名礼物偏好，推荐引擎与偏好清单共用同一口径（PR #1884）。 */
    fun giftPreferenceItems(gift: NeighborGiftEntry, neighborId: String): GiftTagItems? {
        if (gift.isTag) return giftTagItems(gift.cleanTagName, neighborId)
        val entry = livingByName[gift.name]
        val giving = when {
            entry == null || isGiftable(entry, neighborId) -> FurnitureGiving.CAN
            entry.catalogKind == LivingCatalogKind.FURNITURE -> furnitureGiving(entry.item)
            else -> FurnitureGiving.REFUSED
        }
        return GiftTagItems(
            source = GiftTagSource.LOCAL,
            items = if (giving == FurnitureGiving.CAN) listOf(gift.name) else emptyList(),
            inferred = emptyList(),
            refused = if (giving == FurnitureGiving.REFUSED) listOf(gift.name) else emptyList(),
            unsure = if (giving == FurnitureGiving.UNSURE) listOf(gift.name) else emptyList(),
        )
    }

    /**
     * 按友邻资料页顺序构建计划引擎所需的 [GiftReceiver]。
     * `found == null` 表示该友邻尚无任何解锁记录，所有条目按已解锁处理（避免误报「新喜好」）；
     * `found != null` 但单条未记录时记 `found = false, unsure = true`。
     */
    fun buildReceiver(
        neighbor: NeighborProfileData,
        found: Map<GiftReaction, Map<String, Boolean>>? = null,
        skipped: Set<String> = emptySet(),
    ): GiftReceiver {
        fun resolveItems(gift: NeighborGiftEntry): Pair<Set<String>, Set<String>> {
            val list = giftPreferenceItems(gift, neighbor.id)
            return if (list == null) {
                emptySet<String>() to emptySet()
            } else {
                list.items.toCollection(LinkedHashSet()) to list.inferred.toCollection(LinkedHashSet())
            }
        }

        val likes = ArrayList<GiftLike>()
        for (reaction in listOf(GiftReaction.LOVE, GiftReaction.LIKE)) {
            for (gift in neighbor.gifts.entriesFor(reaction)) {
                val state = if (found != null) foundState(found, reaction, gift) else FoundState.FOUND
                val (items, inferred) = resolveItems(gift)
                likes += GiftLike(
                    reaction = reaction,
                    key = giftKey(gift),
                    name = gift.name,
                    found = state == FoundState.FOUND,
                    unsure = state == FoundState.UNKNOWN,
                    items = items,
                    inferred = inferred,
                )
            }
        }

        val dislikes = neighbor.gifts.dislike.map { gift ->
            val state = if (found != null) foundState(found, GiftReaction.DISLIKE, gift) else FoundState.FOUND
            val (items, _) = resolveItems(gift)
            GiftDislike(
                key = giftKey(gift),
                name = gift.name,
                found = state == FoundState.FOUND,
                items = items,
            )
        }

        return GiftReceiver(
            id = neighbor.id,
            likes = likes,
            dislikes = dislikes,
            skipped = skipped,
        )
    }

    fun buildReceiver(
        neighborId: String,
        found: Map<GiftReaction, Map<String, Boolean>>? = null,
        skipped: Set<String> = emptySet(),
    ): GiftReceiver? = neighborsById[neighborId]?.let { buildReceiver(it, found, skipped) }

    companion object {
        private val lenientJson = AppJson.Lenient

        /** 体型键值到游戏尺码字母的映射表。 */
        val NEIGHBOR_SIZES: Map<String, String> = mapOf(
            "large" to "L",
            "medium" to "M",
            "small" to "S",
        )

        /** PR #1679 与游戏内文案对齐的 5 个标准标签名。 */
        val ALIGNED_GAME_TAGS: Set<String> = setOf(
            "头部饰品",
            "树生水果",
            "水生生物",
            "海岸生物",
            "鲜花",
        )

        /** 任务奖励与友邻纪念礼来源；无法自制且未实测过的按 `UNSURE` 处理。 */
        val REWARDS: Set<String> = setOf(
            "完成相关备忘事项",
            "完成友邻亲密度事项",
            "友邻纪念礼获得",
        )

        /** 实测确认可赠送的 6 件奖励/纪念家具（PR #1679/#1682）。 */
        val SEEN_TO_GIVE: Set<String> = setOf(
            "五角星灯柱",
            "小雏菊墙纸",
            "金竹翠影屏风",
            "青竹翠影床帘",
            "草野小花沙发",
            "趣味积木组",
        )

        /** 实测确认送礼界面不可选的 21 件家具（含可自制的银杏叶长椅，PR #1679/#1682）。 */
        val SEEN_REFUSED: Set<String> = setOf(
            "红色复古邮筒",
            "旧时街区电线杆",
            "框式车站信息牌",
            "新生活薄荷小床",
            "生态缸",
            "寄念柜桌椅组",
            "“庆祝开业”沙发",
            "“博古通今”椅",
            "失而复得纸箱塔",
            "省时省力扫地机",
            "汽水啵啵灯",
            "星礼雪漫球",
            "羽栖吊椅",
            "粉兔懒人沙发",
            "松果地毯",
            "遥远时空香薰",
            "咕叽立式麦克风",
            "花栖礼盒雪橇",
            "花栖圆舞曲立柱",
            "花栖秘境双人椅",
            "银杏叶长椅",
        )

        /** 云果友邻 ID（PR #1952 仅迁移云果历史上误记的 `#肥料袋` 标签）。 */
        const val YUNGUO_NEIGHBOR_ID: String = "yunguo"

        /** 历史误记标签名与规范游戏标签名/偏好键（PR #1952）。 */
        const val LEGACY_FERTILIZER_TAG_NAME: String = "肥料袋"
        const val CANONICAL_FERTILIZER_TAG_NAME: String = "肥料"
        const val LEGACY_FERTILIZER_TAG_KEY: String = "#肥料袋"
        const val CANONICAL_FERTILIZER_TAG_KEY: String = "#肥料"

        /** 不包含家具与服饰的 BWIKI 玩家整理标签。 */
        val OTHER_WIKI_TAGS: Set<String> = setOf("甲虫", "树生水果", CANONICAL_FERTILIZER_TAG_NAME)

        /** 花色到颜色礼物标签的推测映射（仅认与标签同名的纯色花）。 */
        val FLOWER_COLOR_TAGS: Map<String, String> = mapOf(
            "白" to "白色",
            "黄" to "黄色",
            "红" to "红色",
            "青" to "青色",
            "橙" to "橙色",
            "蓝" to "蓝色",
            "绿" to "绿色",
        )

        fun fromJson(
            neighborsJson: String,
            giftTagsJson: String,
            furnitureJson: String? = null,
            clothingJson: String? = null,
            localTagItems: Map<String, Pair<GiftTagSource, List<String>>> = emptyMap(),
            flowerColorsByName: Map<String, String> = emptyMap(),
        ): NeighborGiftCatalog {
            val neighbors = lenientJson.decodeFromString<List<NeighborProfileData>>(neighborsJson)
            val tagsFile = lenientJson.decodeFromString<NeighborGiftTagsFile>(giftTagsJson)
            val furniture = furnitureJson?.let { lenientJson.decodeFromString<LivingCatalogFile>(it) }
                ?: LivingCatalogFile()
            val clothing = clothingJson?.let { lenientJson.decodeFromString<LivingCatalogFile>(it) }
                ?: LivingCatalogFile()
            return NeighborGiftCatalog(
                neighbors = neighbors,
                wikiSource = tagsFile.source,
                wikiTags = tagsFile.tags,
                furnitureCatalog = furniture,
                clothingCatalog = clothing,
                localTagItems = localTagItems,
                flowerColorsByName = flowerColorsByName,
            )
        }

        fun fromFiles(
            neighborsFile: File,
            giftTagsFile: File,
            furnitureFile: File? = null,
            clothingFile: File? = null,
            localTagItems: Map<String, Pair<GiftTagSource, List<String>>> = emptyMap(),
            flowerColorsByName: Map<String, String> = emptyMap(),
        ): NeighborGiftCatalog = fromJson(
            neighborsJson = neighborsFile.readText(Charsets.UTF_8),
            giftTagsJson = giftTagsFile.readText(Charsets.UTF_8),
            furnitureJson = furnitureFile?.takeIf(File::isFile)?.readText(Charsets.UTF_8),
            clothingJson = clothingFile?.takeIf(File::isFile)?.readText(Charsets.UTF_8),
            localTagItems = localTagItems,
            flowerColorsByName = flowerColorsByName,
        )

        fun fromAssets(context: Context): NeighborGiftCatalog {
            val assets = context.assets
            fun readAsset(path: String): String =
                assets.open(path).bufferedReader(Charsets.UTF_8).use { it.readText() }
            fun readOptionalAsset(path: String): String? = runCatching { readAsset(path) }.getOrNull()

            return fromJson(
                neighborsJson = readAsset(NEIGHBORS_ASSET_PATH),
                giftTagsJson = readAsset(NEIGHBOR_GIFT_TAGS_ASSET_PATH),
                furnitureJson = readOptionalAsset(FURNITURE_ASSET_PATH),
                clothingJson = readOptionalAsset(CLOTHING_ASSET_PATH),
            )
        }

        /** 从 `flower_details.json` 提取花朵名称到花色键（如 `"白百合" -> "白"`）用于颜色标签推测。 */
        fun parseFlowerColors(flowerDetailsJson: String): Map<String, String> {
            val root = lenientJson.parseToJsonElement(flowerDetailsJson).jsonObject
            val variants = root["variants"] as? JsonObject ?: return emptyMap()
            val result = LinkedHashMap<String, String>(variants.size)
            for ((name, value) in variants) {
                val color = (value as? JsonObject)?.get("color")?.jsonPrimitive?.contentOrNull?.trim()
                if (!color.isNullOrEmpty()) {
                    result[name] = color
                }
            }
            return result
        }
    }
}
