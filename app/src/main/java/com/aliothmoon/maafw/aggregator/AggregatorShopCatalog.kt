package com.aliothmoon.maafw.aggregator

import android.content.Context
import com.aliothmoon.maafw.living.LivingCatalog
import com.aliothmoon.maafw.living.LivingCatalogId
import com.aliothmoon.maafw.living.LivingItem
import com.aliothmoon.maafw.stats.AlbumProgressSnapshot
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.util.PinyinSearch
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.text.Normalizer
import java.util.Locale
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import timber.log.Timber

/** 格连商店多维筛选维度枚举（顺序与 PC `SHOP_FILTER_GROUP_ORDER` 一致）。 */
enum class ShopFilterGroup {
    CATEGORIES,
    SUBCATEGORIES,
    ITEM_TYPES,
    COLORS,
    MATERIALS,
    STYLES,
    QUALITIES,
}

/** 格连商店多条件组合筛选器：同组 OR、跨组 AND。 */
data class AggregatorShopFilters(
    val categories: Set<String> = emptySet(),
    val subcategories: Set<String> = emptySet(),
    val itemTypes: Set<String> = emptySet(),
    val colors: Set<String> = emptySet(),
    val materials: Set<String> = emptySet(),
    val styles: Set<String> = emptySet(),
    val qualities: Set<String> = emptySet(),
) {
    val isEmpty: Boolean
        get() = categories.isEmpty() &&
            subcategories.isEmpty() &&
            itemTypes.isEmpty() &&
            colors.isEmpty() &&
            materials.isEmpty() &&
            styles.isEmpty() &&
            qualities.isEmpty()

    val activeCount: Int
        get() = categories.size +
            subcategories.size +
            itemTypes.size +
            colors.size +
            materials.size +
            styles.size +
            qualities.size

    fun valuesFor(group: ShopFilterGroup): Set<String> = when (group) {
        ShopFilterGroup.CATEGORIES -> categories
        ShopFilterGroup.SUBCATEGORIES -> subcategories
        ShopFilterGroup.ITEM_TYPES -> itemTypes
        ShopFilterGroup.COLORS -> colors
        ShopFilterGroup.MATERIALS -> materials
        ShopFilterGroup.STYLES -> styles
        ShopFilterGroup.QUALITIES -> qualities
    }

    /** 切换单个筛选值，并在切换大类/子类时按 [baseItems] 自动裁剪结构上不可能存在的下游筛选项。 */
    fun toggle(
        group: ShopFilterGroup,
        rawValue: String,
        baseItems: List<AggregatorListingItem> = emptyList(),
    ): AggregatorShopFilters {
        val value = rawValue.trim()
        if (value.isEmpty()) return this
        val current = valuesFor(group)
        val nextSet = if (value in current) current - value else current + value
        val updated = withGroup(group, nextSet)
        return pruneDownstream(updated, group, baseItems)
    }

    /** 清空某个筛选分组（清空大类时联动清空子类与物品类型）。 */
    fun clearGroup(
        group: ShopFilterGroup,
        baseItems: List<AggregatorListingItem> = emptyList(),
    ): AggregatorShopFilters {
        if (valuesFor(group).isEmpty()) return this
        var updated = withGroup(group, emptySet())
        if (group == ShopFilterGroup.CATEGORIES) {
            updated = updated.copy(subcategories = emptySet(), itemTypes = emptySet())
        } else if (group == ShopFilterGroup.SUBCATEGORIES) {
            updated = updated.copy(itemTypes = emptySet())
        }
        return pruneDownstream(updated, group, baseItems)
    }

    private fun withGroup(group: ShopFilterGroup, values: Set<String>): AggregatorShopFilters = when (group) {
        ShopFilterGroup.CATEGORIES -> copy(categories = values)
        ShopFilterGroup.SUBCATEGORIES -> copy(subcategories = values)
        ShopFilterGroup.ITEM_TYPES -> copy(itemTypes = values)
        ShopFilterGroup.COLORS -> copy(colors = values)
        ShopFilterGroup.MATERIALS -> copy(materials = values)
        ShopFilterGroup.STYLES -> copy(styles = values)
        ShopFilterGroup.QUALITIES -> copy(qualities = values)
    }

    private fun pruneDownstream(
        next: AggregatorShopFilters,
        changedGroup: ShopFilterGroup,
        baseItems: List<AggregatorListingItem>,
    ): AggregatorShopFilters {
        if (baseItems.isEmpty()) return next
        if (changedGroup != ShopFilterGroup.CATEGORIES && changedGroup != ShopFilterGroup.SUBCATEGORIES) {
            return next
        }
        val catScoped = if (next.categories.isEmpty()) {
            baseItems
        } else {
            baseItems.filter { it.catalogCategory in next.categories }
        }
        if (catScoped.isEmpty()) return next

        val nextSubs = if (changedGroup == ShopFilterGroup.CATEGORIES) {
            val validSubs = catScoped.mapNotNull { it.catalogSubcategory.takeIf(String::isNotEmpty) }.toSet()
            next.subcategories.filterTo(LinkedHashSet()) { it in validSubs }
        } else {
            next.subcategories
        }

        val subScoped = if (nextSubs.isEmpty()) {
            catScoped
        } else {
            catScoped.filter { it.catalogSubcategory in nextSubs }
        }
        val nextTypes = if (subScoped.isNotEmpty()) {
            val validTypes = subScoped.mapNotNull { it.catalogItemType.takeIf(String::isNotEmpty) }.toSet()
            next.itemTypes.filterTo(LinkedHashSet()) { it in validTypes }
        } else {
            next.itemTypes
        }

        if (changedGroup != ShopFilterGroup.CATEGORIES) {
            return next.copy(subcategories = nextSubs, itemTypes = nextTypes)
        }
        val hasColors = catScoped.any { it.catalogColors.isNotEmpty() }
        val hasMaterials = catScoped.any { it.catalogMaterials.isNotEmpty() }
        val hasStyles = catScoped.any { it.catalogStyles.isNotEmpty() }
        val hasQualities = catScoped.any { it.catalogQuality.isNotEmpty() }
        return next.copy(
            subcategories = nextSubs,
            itemTypes = nextTypes,
            colors = if (hasColors) next.colors else emptySet(),
            materials = if (hasMaterials) next.materials else emptySet(),
            styles = if (hasStyles) next.styles else emptySet(),
            qualities = if (hasQualities) next.qualities else emptySet(),
        )
    }
}

/** 根据当前商品集与已选分类动态生成的可用筛选标签分面。 */
data class AggregatorShopFacets(
    val categories: List<String> = emptyList(),
    val subcategories: List<String> = emptyList(),
    val itemTypes: List<String> = emptyList(),
    val colors: List<String> = emptyList(),
    val materials: List<String> = emptyList(),
    val styles: List<String> = emptyList(),
    val qualities: List<String> = emptyList(),
    val showSubcategories: Boolean = false,
    val showItemTypes: Boolean = false,
)

/** 格连商店商品在生活图鉴中的三态收集状态（区分已收集、未收集与不可追踪条目如种子/杂货/材料）。 */
enum class ShopCollectionBadgeState {
    COLLECTED,
    UNCOLLECTED,
    NOT_TRACKABLE,
}

/** 预构建的归一化图鉴收集集合快照（供 ViewModel 后台构建与 Compose 组合期 O(1) 哈希查询）。 */
data class PrebuiltShopCollectionIndex(
    val collectedNormNames: Set<String> = emptySet(),
    val collectedIds: Set<String> = emptySet(),
) {
    companion object {
        val EMPTY: PrebuiltShopCollectionIndex = PrebuiltShopCollectionIndex()

        fun fromAlbumSnapshot(
            albumSnapshot: AlbumProgressSnapshot?,
            extraNames: Set<String> = emptySet(),
            extraIds: Set<String> = emptySet(),
        ): PrebuiltShopCollectionIndex {
            if (albumSnapshot == null && extraNames.isEmpty() && extraIds.isEmpty()) return EMPTY
            val normNames = HashSet<String>(extraNames.size + 32)
            for (name in extraNames) {
                val norm = AggregatorShopCatalog.normalizeKey(name)
                if (norm.isNotEmpty()) normNames.add(norm)
            }
            if (albumSnapshot != null) {
                for (major in albumSnapshot.extendedCategories.values) {
                    for (name in major.allUnlockedNames()) {
                        val norm = AggregatorShopCatalog.normalizeKey(name)
                        if (norm.isNotEmpty()) normNames.add(norm)
                    }
                }
            }
            val ids = when {
                albumSnapshot == null -> extraIds
                extraIds.isEmpty() -> albumSnapshot.collectedIds
                else -> HashSet<String>(albumSnapshot.collectedIds.size + extraIds.size).apply {
                    addAll(albumSnapshot.collectedIds)
                    addAll(extraIds)
                }
            }
            return PrebuiltShopCollectionIndex(
                collectedNormNames = normNames,
                collectedIds = ids,
            )
        }
    }
}

/** 格连商店离线商品目录条目（融合 `aggregator_shop_catalog.json` 与 `LivingCatalog` 图鉴信息）。 */
data class ShopCatalogItem(
    val name: String,
    val category: String = "",
    val subcategory: String = "",
    val itemType: String = "",
    val colors: List<String> = emptyList(),
    val materials: List<String> = emptyList(),
    val styles: List<String> = emptyList(),
    val quality: String = "",
    val livingCatalogId: LivingCatalogId? = null,
    val livingItemId: String? = null,
    val glennPrice: Int? = null,
)

/**
 * 格连商店商品离线目录、多维标签筛选、拼音检索与图鉴「未收集」判定引擎。
 *
 * - 加载 `assets/data/aggregator_shop_catalog.json` 为上游帖子补全缺失的分类/颜色/材质/风格/品质标签；
 * - 结合 [LivingCatalog]（家具 + 服饰）与 [AlbumProgressStore] / [AlbumProgressSnapshot] 判定物品收集态；
 * - 复用全局 [PinyinSearch.matches] 支持中文、全拼、首字母与中拼混输过滤。
 */
class AggregatorShopCatalog(
    entries: Map<String, ShopCatalogItem>,
    private val furnitureCatalog: LivingCatalog = LivingCatalog.empty(LivingCatalogId.FURNITURE),
    private val clothingCatalog: LivingCatalog = LivingCatalog.empty(LivingCatalogId.CLOTHING),
) {
    private val livingByNormName: Map<String, LivingItem> = buildMap {
        for (item in furnitureCatalog.items) {
            put(normalizeKey(item.name), item)
        }
        for (item in clothingCatalog.items) {
            putIfAbsent(normalizeKey(item.name), item)
        }
    }

    /** 原始名称到 `(LivingItem, normName)` 的直查索引，避免组合期对规范名重复执行 NFKC 与正则分配。 */
    private val livingByRawName: Map<String, Pair<LivingItem, String>> = buildMap {
        for (item in furnitureCatalog.items) {
            put(item.name, item to normalizeKey(item.name))
        }
        for (item in clothingCatalog.items) {
            putIfAbsent(item.name, item to normalizeKey(item.name))
        }
    }

    private val entriesByNormName: Map<String, ShopCatalogItem> = LinkedHashMap<String, ShopCatalogItem>(entries.size).apply {
        for ((_, raw) in entries) {
            val norm = normalizeKey(raw.name)
            val living = livingByNormName[norm]
            val merged = if (living != null && raw.livingItemId == null) {
                raw.copy(
                    livingCatalogId = living.catalogId,
                    livingItemId = living.itemId,
                    glennPrice = raw.glennPrice ?: living.glenn ?: living.price,
                )
            } else {
                raw
            }
            put(norm, merged)
        }
    }

    /** 明确不在家具/服饰图鉴内的离线目录原始名称（种子/杂货/材料等），组合期 O(1) 短路返回 NOT_TRACKABLE。 */
    private val nonTrackableRawNames: Set<String> = buildSet {
        for ((_, raw) in entries) {
            if (!livingByNormName.containsKey(normalizeKey(raw.name))) {
                add(raw.name)
            }
        }
    }

    val size: Int get() = entriesByNormName.size
    val allItems: List<ShopCatalogItem> = entriesByNormName.values.toList()

    fun lookup(itemName: String): ShopCatalogItem? = entriesByNormName[normalizeKey(itemName)]

    /**
     * 判断商品是否占用访客每日 5 件共用购买额度（对齐上游 PR #1933 `shopCatalog.ts::usesVisitAllowance`）：
     * - 显式分类为家具/服饰（含简繁及「服装」别名）返回 `true`；
     * - 显式分类为种子/杂货返回 `false`；
     * - 旧清单缺失分类或仅存子类（如「座椅」）时，按图鉴精确原名（离线商店目录 + 家具/服饰生活图鉴）补全判定；
     * - 未收录条目保守返回 `false`（不误扣额度）。
     */
    fun usesVisitAllowance(itemName: String, category: String? = null): Boolean {
        val kind = category?.trim().orEmpty()
        if (AggregatorDataCatalog.isVisitAllowanceLimitedCategory(kind)) return true
        if (AggregatorDataCatalog.isVisitAllowanceExemptCategory(kind)) return false
        val known = lookup(itemName)
        if (known != null) {
            return AggregatorDataCatalog.isVisitAllowanceLimitedCategory(known.category)
        }
        val norm = normalizeKey(itemName)
        return norm.isNotEmpty() && livingByNormName.containsKey(norm)
    }

    /** 仅在展示层补全上游缺失的标签组，绝不覆盖服务端已返回的标签。 */
    fun enrichListing(item: AggregatorListingItem): AggregatorListingItem {
        if (item.itemName.isBlank()) return item
        val meta = lookup(item.itemName) ?: return item
        return item.copy(
            catalogPrice = item.catalogPrice ?: meta.glennPrice?.toDouble(),
            catalogCategory = item.catalogCategory.ifEmpty { meta.category },
            catalogSubcategory = item.catalogSubcategory.ifEmpty { meta.subcategory },
            catalogItemType = item.catalogItemType.ifEmpty { meta.itemType },
            catalogColors = item.catalogColors.ifEmpty { meta.colors },
            catalogMaterials = item.catalogMaterials.ifEmpty { meta.materials },
            catalogStyles = item.catalogStyles.ifEmpty { meta.styles },
            catalogQuality = item.catalogQuality.ifEmpty { meta.quality },
        )
    }

    /** 判断商品是否属于家具/服饰生活图鉴可追踪条目。 */
    fun isTrackableForCollection(itemName: String): Boolean {
        if (itemName.isEmpty()) return false
        if (livingByRawName.containsKey(itemName)) return true
        if (nonTrackableRawNames.contains(itemName)) return false
        val norm = normalizeKey(itemName)
        return norm.isNotEmpty() && livingByNormName.containsKey(norm)
    }

    /**
     * 基于预构建索引 [PrebuiltShopCollectionIndex] 执行 O(1) 三态收集判定：
     * - 不可追踪商品（种子/杂货/材料/未收录道路与发型）返回 [ShopCollectionBadgeState.NOT_TRACKABLE]；
     * - 命中图鉴 ID 或归一化名称返回 [ShopCollectionBadgeState.COLLECTED]，否则返回 [ShopCollectionBadgeState.UNCOLLECTED]。
     */
    fun collectionState(
        itemName: String,
        index: PrebuiltShopCollectionIndex,
    ): ShopCollectionBadgeState {
        if (itemName.isEmpty()) return ShopCollectionBadgeState.NOT_TRACKABLE
        val direct = livingByRawName[itemName]
        if (direct != null) {
            val (living, norm) = direct
            return if (living.itemId in index.collectedIds || norm in index.collectedNormNames) {
                ShopCollectionBadgeState.COLLECTED
            } else {
                ShopCollectionBadgeState.UNCOLLECTED
            }
        }
        if (itemName in nonTrackableRawNames) return ShopCollectionBadgeState.NOT_TRACKABLE
        val norm = normalizeKey(itemName)
        if (norm.isEmpty()) return ShopCollectionBadgeState.NOT_TRACKABLE
        val living = livingByNormName[norm] ?: return ShopCollectionBadgeState.NOT_TRACKABLE
        return if (living.itemId in index.collectedIds || norm in index.collectedNormNames) {
            ShopCollectionBadgeState.COLLECTED
        } else {
            ShopCollectionBadgeState.UNCOLLECTED
        }
    }

    fun collectionState(
        itemName: String,
        albumSnapshot: AlbumProgressSnapshot? = null,
        collectedNames: Set<String> = emptySet(),
        collectedLivingIds: Set<String> = emptySet(),
    ): ShopCollectionBadgeState = collectionState(
        itemName = itemName,
        index = PrebuiltShopCollectionIndex.fromAlbumSnapshot(albumSnapshot, collectedNames, collectedLivingIds),
    )

    /**
     * 判断指定商品是否已收集：
     * 合并检查 [AlbumProgressSnapshot.collectedIds]、`extendedCategories` 下所有已解锁名称、
     * 以及调用方可选提供的 [collectedNames] / [collectedLivingIds]。
     */
    fun isCollected(
        itemName: String,
        albumSnapshot: AlbumProgressSnapshot? = null,
        collectedNames: Set<String> = emptySet(),
        collectedLivingIds: Set<String> = emptySet(),
    ): Boolean {
        val norm = normalizeKey(itemName)
        if (norm.isEmpty()) return false
        val living = livingByNormName[norm]
        if (living != null) {
            if (living.itemId in collectedLivingIds) return true
            if (albumSnapshot != null && living.itemId in albumSnapshot.collectedIds) return true
        }
        if (collectedNames.any { normalizeKey(it) == norm }) return true
        if (albumSnapshot != null) {
            for (major in albumSnapshot.extendedCategories.values) {
                for (unlocked in major.allUnlockedNames()) {
                    if (normalizeKey(unlocked) == norm) return true
                }
            }
        }
        return false
    }

    fun isCollected(itemName: String, albumStore: AlbumProgressStore?): Boolean =
        isCollected(itemName = itemName, albumSnapshot = albumStore?.state?.value)

    /**
     * 判断指定商品是否处于「未收集」状态（仅对归属 [LivingCatalog] 的家具/服饰返回 true，
     * 避免消耗品或种子混入「只看未收集」筛选结果）。
     */
    fun isUncollected(
        itemName: String,
        albumSnapshot: AlbumProgressSnapshot? = null,
        collectedNames: Set<String> = emptySet(),
        collectedLivingIds: Set<String> = emptySet(),
    ): Boolean {
        if (!isTrackableForCollection(itemName)) return false
        return !isCollected(itemName, albumSnapshot, collectedNames, collectedLivingIds)
    }

    fun isUncollected(itemName: String, albumStore: AlbumProgressStore?): Boolean =
        isUncollected(itemName = itemName, albumSnapshot = albumStore?.state?.value)

    /** 在离线商店目录中按拼音、多维标签与「只看未收集」条件检索商品。 */
    fun search(
        query: String = "",
        filters: AggregatorShopFilters = AggregatorShopFilters(),
        onlyUncollected: Boolean = false,
        albumSnapshot: AlbumProgressSnapshot? = null,
        collectedNames: Set<String> = emptySet(),
        collectedLivingIds: Set<String> = emptySet(),
    ): List<ShopCatalogItem> {
        val collectedNormNames = buildNormalizedCollectedNames(albumSnapshot, collectedNames)
        val collectedIds = buildCollectedIds(albumSnapshot, collectedLivingIds)
        return allItems.filter { entry ->
            if (query.isNotBlank() && !PinyinSearch.matches(entry.name, query)) return@filter false
            if (!matchesCatalogFilters(entry, filters)) return@filter false
            if (onlyUncollected && !isUncollectedFast(entry.name, collectedNormNames, collectedIds)) return@filter false
            true
        }
    }

    /** 对聚合站在线商店列表执行补全标签 -> 拼音检索 -> 多维筛选 -> 「只看未收集」过滤（复用预构建图鉴索引）。 */
    fun filterListings(
        items: List<AggregatorListingItem>,
        query: String = "",
        filters: AggregatorShopFilters = AggregatorShopFilters(),
        onlyUncollected: Boolean = false,
        collectionIndex: PrebuiltShopCollectionIndex,
    ): List<AggregatorListingItem> = items.asSequence()
        .map(::enrichListing)
        .filter { item ->
            if (query.isNotBlank() && !PinyinSearch.matchesAny(query, item.itemName, item.authorName, item.starCode, item.catalogCategory)) {
                return@filter false
            }
            if (!matchesListingFilters(item, filters)) return@filter false
            if (onlyUncollected && collectionState(item.itemName, collectionIndex) != ShopCollectionBadgeState.UNCOLLECTED) {
                return@filter false
            }
            true
        }
        .toList()

    /** 对聚合站在线商店列表执行补全标签 -> 拼音检索 -> 多维筛选 -> 「只看未收集」过滤。 */
    fun filterListings(
        items: List<AggregatorListingItem>,
        query: String = "",
        filters: AggregatorShopFilters = AggregatorShopFilters(),
        onlyUncollected: Boolean = false,
        albumSnapshot: AlbumProgressSnapshot? = null,
        collectedNames: Set<String> = emptySet(),
        collectedLivingIds: Set<String> = emptySet(),
    ): List<AggregatorListingItem> {
        val index = if (onlyUncollected) {
            PrebuiltShopCollectionIndex.fromAlbumSnapshot(albumSnapshot, collectedNames, collectedLivingIds)
        } else {
            PrebuiltShopCollectionIndex.EMPTY
        }
        return filterListings(
            items = items,
            query = query,
            filters = filters,
            onlyUncollected = onlyUncollected,
            collectionIndex = index,
        )
    }

    /** 收集当前列表在各级分类约束下可用的筛选标签分面（对齐 PC `collectAggregatorShopFacets`）。 */
    fun collectFacets(
        items: List<AggregatorListingItem>,
        filters: AggregatorShopFilters = AggregatorShopFilters(),
        defaultCategories: List<String> = AggregatorDataCatalog.CORE_SHOP_CATEGORIES,
    ): AggregatorShopFacets {
        val enriched = items.map(::enrichListing)

        val categoriesSet = LinkedHashSet<String>(filters.categories)
        if (enriched.isNotEmpty()) {
            defaultCategories.map(String::trim).filter(String::isNotEmpty).forEach { categoriesSet.add(it) }
        }
        enriched.forEach { if (it.catalogCategory.isNotEmpty()) categoriesSet.add(it.catalogCategory) }
        val categories = sortTags(ShopFilterGroup.CATEGORIES, categoriesSet)

        val catScoped = if (filters.categories.isEmpty()) enriched else enriched.filter { it.catalogCategory in filters.categories }
        val subSet = LinkedHashSet<String>(filters.subcategories)
        catScoped.forEach { if (it.catalogSubcategory.isNotEmpty()) subSet.add(it.catalogSubcategory) }
        val subcategories = sortTags(ShopFilterGroup.SUBCATEGORIES, subSet)

        val subScoped = if (filters.subcategories.isEmpty()) catScoped else catScoped.filter { it.catalogSubcategory in filters.subcategories }
        val typeSet = LinkedHashSet<String>(filters.itemTypes)
        subScoped.forEach { if (it.catalogItemType.isNotEmpty()) typeSet.add(it.catalogItemType) }
        val itemTypes = sortTags(ShopFilterGroup.ITEM_TYPES, typeSet)

        val classScoped = if (filters.itemTypes.isEmpty()) subScoped else subScoped.filter { it.catalogItemType in filters.itemTypes }
        val colorsSet = LinkedHashSet<String>(filters.colors)
        val materialsSet = LinkedHashSet<String>(filters.materials)
        val stylesSet = LinkedHashSet<String>(filters.styles)
        val qualitiesSet = LinkedHashSet<String>(filters.qualities)
        for (item in classScoped) {
            colorsSet.addAll(item.catalogColors)
            materialsSet.addAll(item.catalogMaterials)
            stylesSet.addAll(item.catalogStyles)
            if (item.catalogQuality.isNotEmpty()) qualitiesSet.add(item.catalogQuality)
        }

        val showSubcategories = subcategories.isNotEmpty() && (
            filters.categories.isNotEmpty() ||
                filters.subcategories.isNotEmpty() ||
                categories.size <= 1
            )
        val showItemTypes = itemTypes.isNotEmpty() && (
            filters.subcategories.isNotEmpty() ||
                filters.itemTypes.isNotEmpty() ||
                (showSubcategories && subcategories.size == 1 && itemTypes.any { it != subcategories[0] })
            )

        return AggregatorShopFacets(
            categories = categories,
            subcategories = subcategories,
            itemTypes = itemTypes,
            colors = sortTags(ShopFilterGroup.COLORS, colorsSet),
            materials = sortTags(ShopFilterGroup.MATERIALS, materialsSet),
            styles = sortTags(ShopFilterGroup.STYLES, stylesSet),
            qualities = sortTags(ShopFilterGroup.QUALITIES, qualitiesSet),
            showSubcategories = showSubcategories,
            showItemTypes = showItemTypes,
        )
    }

    private fun isUncollectedFast(
        itemName: String,
        collectedNormNames: Set<String>,
        collectedIds: Set<String>,
    ): Boolean {
        val norm = normalizeKey(itemName)
        val living = livingByNormName[norm] ?: return false
        if (living.itemId in collectedIds) return false
        if (norm in collectedNormNames) return false
        return true
    }

    private fun buildNormalizedCollectedNames(
        albumSnapshot: AlbumProgressSnapshot?,
        extraNames: Set<String>,
    ): Set<String> {
        val out = HashSet<String>(extraNames.size + 32)
        for (name in extraNames) {
            val norm = normalizeKey(name)
            if (norm.isNotEmpty()) out.add(norm)
        }
        if (albumSnapshot != null) {
            for (major in albumSnapshot.extendedCategories.values) {
                for (name in major.allUnlockedNames()) {
                    val norm = normalizeKey(name)
                    if (norm.isNotEmpty()) out.add(norm)
                }
            }
        }
        return out
    }

    private fun buildCollectedIds(
        albumSnapshot: AlbumProgressSnapshot?,
        extraIds: Set<String>,
    ): Set<String> {
        if (albumSnapshot == null) return extraIds
        if (extraIds.isEmpty()) return albumSnapshot.collectedIds
        return HashSet<String>(albumSnapshot.collectedIds.size + extraIds.size).apply {
            addAll(albumSnapshot.collectedIds)
            addAll(extraIds)
        }
    }

    private fun matchesCatalogFilters(entry: ShopCatalogItem, filters: AggregatorShopFilters): Boolean {
        if (filters.isEmpty) return true
        return matchesSingle(filters.categories, entry.category) &&
            matchesSingle(filters.subcategories, entry.subcategory) &&
            matchesSingle(filters.itemTypes, entry.itemType) &&
            matchesMulti(filters.colors, entry.colors) &&
            matchesMulti(filters.materials, entry.materials) &&
            matchesMulti(filters.styles, entry.styles) &&
            matchesSingle(filters.qualities, entry.quality)
    }

    private fun matchesListingFilters(item: AggregatorListingItem, filters: AggregatorShopFilters): Boolean {
        if (filters.isEmpty) return true
        return matchesSingle(filters.categories, item.catalogCategory) &&
            matchesSingle(filters.subcategories, item.catalogSubcategory) &&
            matchesSingle(filters.itemTypes, item.catalogItemType) &&
            matchesMulti(filters.colors, item.catalogColors) &&
            matchesMulti(filters.materials, item.catalogMaterials) &&
            matchesMulti(filters.styles, item.catalogStyles) &&
            matchesSingle(filters.qualities, item.catalogQuality)
    }

    private fun matchesSingle(selected: Set<String>, value: String): Boolean =
        selected.isEmpty() || (value.isNotEmpty() && value in selected)

    private fun matchesMulti(selected: Set<String>, values: List<String>): Boolean =
        selected.isEmpty() || values.any { it in selected }

    private fun sortTags(group: ShopFilterGroup, values: Iterable<String>): List<String> {
        val preferred = AggregatorDataCatalog.preferredOrderFor(group)
        val rank = HashMap<String, Int>(preferred.size)
        preferred.forEachIndexed { idx, v -> rank[v] = idx }
        return values.distinct().sortedWith { a, b ->
            val ra = rank[a]
            val rb = rank[b]
            when {
                ra != null && rb != null -> ra.compareTo(rb)
                ra != null -> -1
                rb != null -> 1
                else -> a.compareTo(b)
            }
        }
    }

    companion object {
        const val ASSET_PATH: String = "data/aggregator_shop_catalog.json"

        val EMPTY: AggregatorShopCatalog = AggregatorShopCatalog(emptyMap())

        private val WHITESPACE_REGEX = Regex("\\s+")

        /** 归一化商品名键：NFKC、去除空白并转小写，兼容 `翻袖 T 恤` 与 `翻袖T恤` 等写法差异。 */
        fun normalizeKey(name: String): String {
            if (name.isEmpty()) return ""
            return Normalizer.normalize(name, Normalizer.Form.NFKC)
                .replace(WHITESPACE_REGEX, "")
                .lowercase(Locale.ROOT)
        }

        fun fromJson(
            rawJson: String,
            furnitureCatalog: LivingCatalog = LivingCatalog.empty(LivingCatalogId.FURNITURE),
            clothingCatalog: LivingCatalog = LivingCatalog.empty(LivingCatalogId.CLOTHING),
        ): AggregatorShopCatalog {
            if (rawJson.isBlank()) return AggregatorShopCatalog(emptyMap(), furnitureCatalog, clothingCatalog)
            val root = runCatching { AppJson.Lenient.parseToJsonElement(rawJson).jsonObject }
                .onFailure { Timber.w(it, "Failed to parse aggregator_shop_catalog.json") }
                .getOrNull() ?: return AggregatorShopCatalog(emptyMap(), furnitureCatalog, clothingCatalog)

            val entries = LinkedHashMap<String, ShopCatalogItem>(root.size)
            for ((rawName, el) in root) {
                val arr = el as? JsonArray ?: continue
                val name = rawName.trim()
                if (name.isEmpty()) continue
                fun at(index: Int): String =
                    (arr.getOrNull(index) as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()
                entries[name] = ShopCatalogItem(
                    name = name,
                    category = at(0),
                    subcategory = at(1),
                    itemType = at(2),
                    colors = AggregatorListingParser.parseMultiTags(at(3)),
                    materials = AggregatorListingParser.parseMultiTags(at(4)),
                    styles = AggregatorListingParser.parseMultiTags(at(5)),
                    quality = at(6),
                )
            }
            return AggregatorShopCatalog(entries, furnitureCatalog, clothingCatalog)
        }

        fun fromAssets(context: Context): AggregatorShopCatalog {
            val appContext = context.applicationContext ?: context
            val furniture = runCatching {
                LivingCatalog.fromAssets(appContext.assets, LivingCatalogId.FURNITURE)
            }.getOrElse { LivingCatalog.empty(LivingCatalogId.FURNITURE) }
            val clothing = runCatching {
                LivingCatalog.fromAssets(appContext.assets, LivingCatalogId.CLOTHING)
            }.getOrElse { LivingCatalog.empty(LivingCatalogId.CLOTHING) }
            return fromAssets(appContext, furniture, clothing)
        }

        fun fromAssets(
            context: Context,
            furnitureCatalog: LivingCatalog,
            clothingCatalog: LivingCatalog,
        ): AggregatorShopCatalog {
            val appContext = context.applicationContext ?: context
            val raw = runCatching {
                appContext.assets.open(ASSET_PATH).bufferedReader(Charsets.UTF_8).use { it.readText() }
            }.onFailure { Timber.w(it, "Failed to load %s", ASSET_PATH) }
                .getOrDefault("")
            return fromJson(raw, furnitureCatalog, clothingCatalog)
        }
    }
}
