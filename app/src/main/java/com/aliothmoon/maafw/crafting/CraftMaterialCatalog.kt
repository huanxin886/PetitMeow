package com.aliothmoon.maafw.crafting

import android.content.res.AssetManager
import com.aliothmoon.maafw.backpack.BackpackInventoryState
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.backpack.BagShelves
import com.aliothmoon.maafw.backpack.HeldCount
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.io.InputStream
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString

/** 家具制作材料归属货架（对齐上游 PR #1617/#1635 `bagLiving.ts` `materialShelf`）。 */
enum class MaterialShelf {
    /** 可用于烹饪的材料（花、作物、鱼、海鲜等），数量统一归口到料理库存 `CookingBackpackStore`。 */
    INGREDIENTS,

    /** 不可烹饪的生物类材料（昆虫等），数量记在背包「生物」页签。 */
    CREATURES,

    /** 其余非烹饪材料（木、石、矿、雪晶、杂草及未入价表活动材料），数量记在背包「种植及材料」页签。 */
    PLANTING,
}

/** 材料类别（与上游 `resource/data/material_prices.json` 的 `category` 字段逐一对应）。 */
enum class MaterialCategory(val wireKey: String) {
    MATERIAL("material"),
    FORAGE("forage"),
    CROP("crop"),
    FLOWER("flower"),
    TERRESTRIAL("terrestrial"),
    AQUATIC("aquatic"),
    COASTAL("coastal"),
    ENV_PLANT("env_plant"),
    ;

    val isCreature: Boolean
        get() = this == AQUATIC || this == COASTAL || this == TERRESTRIAL
}

/** 材料价格与分类元数据（源自上游 `material_prices.json` 与本地 `cooking_details.json` / `harvest_catalog.json`）。 */
data class MaterialPriceSpec(
    val id: String,
    val name: String,
    val category: MaterialCategory,
    val quality: Int,
    /** 回收价：无星级为 1 项 `[base]`；有星级生物为 3 项 `[1★, 2★, 3★]`。 */
    val sellPrices: List<Int>,
    val isCookingIngredient: Boolean,
) {
    val isStarred: Boolean get() = sellPrices.size > 1

    fun unitSellPrice(star: Int = 1): Int? {
        if (sellPrices.isEmpty()) return null
        val idx = if (sellPrices.size >= 3) (star - 1).coerceIn(0, 2) else 0
        return sellPrices[idx]
    }
}

/** 家具制作材料摘要（对应上游 `craftMaterials.ts` `CraftMaterial`）。 */
data class CraftMaterial(
    val id: String,
    val name: String,
    val category: MaterialCategory,
    val quality: Int,
)

/** 家具条目（仅保留制作与利润试算所需核心字段，零 Android 依赖）。 */
data class CraftableFurnitureItem(
    val id: String,
    val name: String,
    val kind: String = "",
    val quality: Int = 1,
    val sell: Int? = null,
    val craft: Map<String, Int> = emptyMap(),
) {
    val canCraft: Boolean get() = craft.isNotEmpty()
}

/** 制作队列单项需求输入（对应上游 `craftsFromStock.ts` `WantedCraft`）。 */
data class WantedCraft(
    val id: String,
    val craft: Map<String, Int>,
    val count: Int,
)

/** 队列汇总后的单种材料总需求与当前库存区间（对应上游 `MaterialNeed`）。 */
data class MaterialNeed(
    val materialId: String,
    val need: Int,
    val have: HeldCount,
)

/** FIFO 区间可行性检查结果（对应上游 `CraftCheck`）。 */
data class CraftCheck(
    val pieces: Map<String, HeldCount>,
    val needs: List<MaterialNeed>,
)

/** 面向展示的缺料明细行（对应上游 `craftQueue.ts` `CraftNeed`）。 */
data class CraftNeedRow(
    val materialId: String,
    val name: String,
    val need: Int,
    val have: Int?,
    val short: Boolean,
)

/** 面向展示的整队列估算结果（对应上游 `craftQueue.ts` `CraftEstimate`）。 */
data class CraftEstimate(
    val materials: List<CraftNeedRow>,
    val possible: Map<String, Int?>,
)

@Serializable
private data class RawFurnitureFile(
    val materials: Map<String, String> = emptyMap(),
    val items: List<RawFurnitureItem> = emptyList(),
)

@Serializable
private data class RawFurnitureItem(
    val id: Int,
    val name: String,
    val kind: String = "",
    val quality: Int = 1,
    val sell: Int? = null,
    val craft: Map<String, Int>? = null,
)

@Serializable
private data class RawHarvestCatalogFile(
    val species: List<RawHarvestSpecies> = emptyList(),
)

@Serializable
private data class RawHarvestSpecies(
    val id: String = "",
    val kind: String = "",
    val name: String = "",
    val rank: Int = 1,
    val price: Int = 0,
)

/**
 * 家具 104 种制作材料目录、货架路由与 FIFO 区间可行性引擎（上游 PR #1609 / #1617 / #1635）。
 *
 * - 支持直接从 JSON 字符串 / `InputStream` / `File` / Android `AssetManager` 加载，JVM 单元测试零 Android 运行时依赖；
 * - 内置上游 `material_prices.json` 校验后的非烹饪建材/昆虫基线价目，并可叠加 `cooking_details.json` 与 `harvest_catalog.json`；
 * - 严格保留 `30032`（新春红包封面）未入价表语义：归入 `PLANTING` 货架与 `MATERIAL` 类，但 [materialSpec] 返回 `null`，
 *   从而在未扫到时不误判为 0 库存，且在利润试算中记为未定价。
 */
class CraftMaterialCatalog(
    val itemsById: Map<String, CraftableFurnitureItem>,
    val rawMaterialNames: Map<String, String>,
    val priceSpecsById: Map<String, MaterialPriceSpec>,
) {
    val items: List<CraftableFurnitureItem> = itemsById.values.toList()

    /** `furniture.json` 涉及的全部数字 ID 制作材料（按首次出现顺序去重）。 */
    val craftMaterials: List<CraftMaterial> by lazy {
        val orderedIds = LinkedHashSet<String>()
        for (item in items) {
            for (matId in item.craft.keys) {
                if (NUMERIC_ID_REGEX.matches(matId)) orderedIds.add(matId)
            }
        }
        for (matId in rawMaterialNames.keys) {
            if (NUMERIC_ID_REGEX.matches(matId)) orderedIds.add(matId)
        }
        orderedIds.map { id ->
            val spec = priceSpecsById[id]
            CraftMaterial(
                id = id,
                name = materialName(id),
                category = spec?.category ?: MaterialCategory.MATERIAL,
                quality = spec?.quality ?: 0,
            )
        }
    }

    val craftMaterialsById: Map<String, CraftMaterial> by lazy {
        craftMaterials.associateBy { it.id }
    }

    fun itemById(itemId: String): CraftableFurnitureItem? = itemsById[itemId.trim()]

    fun itemByName(name: String): CraftableFurnitureItem? =
        items.firstOrNull { it.name == name.trim() }

    /** 查询价目表中的材料规格；未入价表的活动材料（如 `30032` 新春红包封面）返回 `null`。 */
    fun materialSpec(materialId: String): MaterialPriceSpec? = priceSpecsById[materialId.trim()]

    /** 优先返回游戏内真实名称（如 `30128` 为 `"碎石"` 而非 `furniture.json` 中的 `"石制"`）。 */
    fun materialName(materialId: String): String {
        val id = materialId.trim()
        return priceSpecsById[id]?.name ?: rawMaterialNames[id] ?: id
    }

    /**
     * 判断材料库存应路由到哪份货架（对齐上游 `bagLiving.ts` `materialShelf`）：
     * - 带烹饪标签的材料 -> [MaterialShelf.INGREDIENTS]（料理库存，区分星级）；
     * - 不可烹饪的生物类（鱼/海岸生物/虫） -> [MaterialShelf.CREATURES]；
     * - 其余建材/采集物/未知活动材料 -> [MaterialShelf.PLANTING]。
     */
    fun materialShelf(materialId: String): MaterialShelf {
        val spec = materialSpec(materialId)
        if (spec?.isCookingIngredient == true) return MaterialShelf.INGREDIENTS
        if (spec != null && spec.category.isCreature) return MaterialShelf.CREATURES
        return MaterialShelf.PLANTING
    }

    /** 材料在游戏背包中可完整看到的物理页签（`creatures` 或 `planting`）。 */
    fun physicalTab(category: MaterialCategory?): BagSectionId =
        if (category?.isCreature == true) BagSectionId.CREATURES else BagSectionId.PLANTING

    /**
     * 计算指定材料当前持有数量闭区间 `[known, possible]`（精确移植上游 `bagLiving.ts` `heldCount`）：
     * - 货架存在非沿用（`old == false`）观测时：`known = count ?: read ?: 1`，`possible = count ?: UNBOUNDED`；
     * - 未观测到时，仅在「用户手动清零（`edited`）」或「该材料已知归属物理页签已完成零未知整页扫描」时确认归零 `(0, 0)`；
     * - `manual` 页签未提及项、存在 `unknown > 0` / `!whole`、仅有 `carried` 旧数、或未入价表活动材料（如 `30032`）均返回 `(0, UNBOUNDED)`。
     */
    fun heldCount(shelves: BagShelves, materialId: String): HeldCount {
        val id = materialId.trim()
        if (id.isEmpty()) return HeldCount.UNKNOWN

        val entry = shelves.findInBag(id)
        if (entry != null && !entry.old) {
            val known = (entry.count ?: entry.read ?: 1).coerceAtLeast(0)
            val possible = entry.count?.coerceAtLeast(known) ?: HeldCount.UNBOUNDED
            return HeldCount(known = known, possible = possible)
        }

        val spec = materialSpec(id)
        val tabShelf = spec?.let { shelves.section(physicalTab(it.category)) }
        val owningShelf = when (materialShelf(id)) {
            MaterialShelf.INGREDIENTS -> shelves.ingredients
            MaterialShelf.CREATURES -> shelves.section(BagSectionId.CREATURES)
            MaterialShelf.PLANTING -> shelves.section(BagSectionId.PLANTING)
        }
        val takenOut = owningShelf?.edited?.containsKey(id) == true
        val tabProvesNone = tabShelf != null && !tabShelf.manual && tabShelf.whole && tabShelf.unknown == 0
        val none = entry == null && (takenOut || tabProvesNone)
        return if (none) HeldCount.ZERO else HeldCount.UNKNOWN
    }

    fun heldCount(
        inventory: BackpackInventoryState,
        cookingState: CookingBackpackState?,
        materialId: String,
    ): HeldCount = heldCount(inventory.toBagShelves(cookingState), materialId)

    /** 对一组待制作家具执行 FIFO 区间可行性与总缺料检查（对齐上游 `craftsFromStock.ts` `checkCrafts`）。 */
    fun checkCrafts(wanted: Iterable<WantedCraft>, shelves: BagShelves): CraftCheck {
        val queue = wanted.toList()
        val heldLookup: (String) -> HeldCount = { matId -> heldCount(shelves, matId) }
        val totals = LinkedHashMap<String, Int>()
        for (item in queue) {
            val safeCount = item.count.coerceAtLeast(0)
            if (safeCount <= 0) continue
            for ((matId, each) in item.craft) {
                if (each <= 0) continue
                totals[matId] = (totals[matId] ?: 0) + each * safeCount
            }
        }
        val needs = totals.map { (matId, need) ->
            MaterialNeed(materialId = matId, need = need, have = heldLookup(matId))
        }
        return CraftCheck(pieces = piecesOf(queue, heldLookup), needs = needs)
    }

    fun checkCrafts(
        wanted: Iterable<WantedCraft>,
        inventory: BackpackInventoryState,
        cookingState: CookingBackpackState? = null,
    ): CraftCheck = checkCrafts(wanted, inventory.toBagShelves(cookingState))

    /** 估算整个制作队列的每项可做确定件数与按缺口降序排列的材料汇总（对齐上游 `craftQueue.ts` `estimateCrafts`）。 */
    fun estimateCrafts(entries: List<CraftQueueEntry>, shelves: BagShelves): CraftEstimate {
        val wanted = entries.map { entry ->
            WantedCraft(
                id = entry.id,
                craft = itemById(entry.id)?.craft.orEmpty(),
                count = entry.count,
            )
        }
        val check = checkCrafts(wanted, shelves)
        val rows = check.needs
            .map { need ->
                val lacking = shortBy(need) ?: 0
                lacking to CraftNeedRow(
                    materialId = need.materialId,
                    name = materialName(need.materialId),
                    need = need.need,
                    have = need.have.certainCount,
                    short = lacking > 0,
                )
            }
            .sortedWith(
                compareByDescending<Pair<Int, CraftNeedRow>> { it.first }
                    .thenByDescending { it.second.need },
            )
            .map { it.second }

        val possible = LinkedHashMap<String, Int?>(entries.size)
        for (entry in entries) {
            possible[entry.id] = check.pieces[entry.id]?.certainCount
        }
        return CraftEstimate(materials = rows, possible = possible)
    }

    companion object {
        const val FURNITURE_ASSET_PATH: String = "data/furniture.json"
        const val COOKING_DETAILS_ASSET_PATH: String = "data/cooking_details.json"
        const val HARVEST_CATALOG_ASSET_PATH: String = "data/harvest_catalog.json"

        private val NUMERIC_ID_REGEX = Regex("^\\d+$")

        /** 做完队列所需总量 [need] 时该材料还差多少：确认足够返回 `0`，确认不足返回正差值，不确定返回 `null`。 */
        fun shortBy(need: Int, have: HeldCount): Int? {
            if (have.known >= need) return 0
            return if (!have.isUnbounded && have.possible < need) need - have.possible else null
        }

        fun shortBy(need: MaterialNeed): Int? = shortBy(need.need, need.have)

        /**
         * FIFO 顺序悲观区间传播算法（精确移植上游 `craftsFromStock.ts` `piecesOf`）：
         * - 队首家具优先消耗共享材料；
         * - 剩余下界 `left.known = max(0, had.known - each * enough.possible)`（假设前项尽量多做）；
         * - 剩余上界 `left.possible = max(0, had.possible - each * enough.known)`（假设前项尽量少做，且 `UNBOUNDED - finite` 保持 `UNBOUNDED`）。
         */
        fun piecesOf(
            wanted: Iterable<WantedCraft>,
            held: (String) -> HeldCount,
        ): Map<String, HeldCount> {
            val left = LinkedHashMap<String, HeldCount>()
            val pieces = LinkedHashMap<String, HeldCount>()

            for (item in wanted) {
                val safeCount = item.count.coerceAtLeast(0)
                val recipe = item.craft.entries.filter { it.value > 0 }
                if (recipe.isEmpty()) continue

                var knownPieces = safeCount
                var possiblePieces = safeCount
                val snapshots = ArrayList<Triple<String, Int, HeldCount>>(recipe.size)
                for ((matId, each) in recipe) {
                    val had = left[matId] ?: held(matId)
                    snapshots.add(Triple(matId, each, had))
                    val kCap = had.known / each
                    val pCap = if (had.isUnbounded) safeCount else had.possible / each
                    if (kCap < knownPieces) knownPieces = kCap
                    if (pCap < possiblePieces) possiblePieces = pCap
                }
                val enough = HeldCount(known = knownPieces, possible = possiblePieces)
                pieces[item.id] = enough

                for ((matId, each, had) in snapshots) {
                    val nextKnown = (had.known.toLong() - each.toLong() * enough.possible.toLong())
                        .coerceAtLeast(0L)
                        .toInt()
                    val nextPossible = if (had.isUnbounded) {
                        HeldCount.UNBOUNDED
                    } else {
                        (had.possible.toLong() - each.toLong() * enough.known.toLong())
                            .coerceAtLeast(0L)
                            .toInt()
                    }
                    left[matId] = HeldCount(known = nextKnown, possible = maxOf(nextKnown, nextPossible))
                }
            }
            return pieces
        }

        fun fromJson(
            furnitureJson: String,
            cookingDetailsJson: String? = null,
            harvestCatalogJson: String? = null,
        ): CraftMaterialCatalog {
            val rawFurniture = AppJson.Lenient.decodeFromString<RawFurnitureFile>(furnitureJson)
            val itemsById = LinkedHashMap<String, CraftableFurnitureItem>(rawFurniture.items.size)
            for (raw in rawFurniture.items) {
                val idStr = raw.id.toString()
                itemsById[idStr] = CraftableFurnitureItem(
                    id = idStr,
                    name = raw.name,
                    kind = raw.kind,
                    quality = raw.quality,
                    sell = raw.sell,
                    craft = raw.craft.orEmpty().filterValues { it > 0 },
                )
            }
            val specs = LinkedHashMap<String, MaterialPriceSpec>(BUILTIN_MATERIAL_SPECS)

            // 叠加本地 cooking_details.json 全部 395 种烹饪食材（星级回收价 + 烹饪货架标识）
            if (!cookingDetailsJson.isNullOrBlank()) {
                val cooking = CookingDetailsCatalog.fromJson(cookingDetailsJson)
                for ((id, item) in cooking.itemsById) {
                    val category = inferCookingCategory(id)
                    val prices = if (category.isCreature) {
                        item.sellPrices.take(3).ifEmpty { listOf(0, 0, 0) }
                    } else {
                        listOf(item.priceForStar(1))
                    }
                    specs[id] = MaterialPriceSpec(
                        id = id,
                        name = item.name,
                        category = category,
                        quality = item.quality,
                        sellPrices = prices,
                        isCookingIngredient = true,
                    )
                }
            }

            // 叠加本地 harvest_catalog.json 全部 317 种生物（昆虫/非烹饪鱼类/海岸生物，不覆盖已确认可烹饪条目）
            if (!harvestCatalogJson.isNullOrBlank()) {
                val harvest = AppJson.Lenient.decodeFromString<RawHarvestCatalogFile>(harvestCatalogJson)
                for (species in harvest.species) {
                    val id = species.id.trim()
                    if (id.isEmpty() || id in specs || species.price <= 0) continue
                    val category = when (species.kind.trim()) {
                        "fish" -> MaterialCategory.AQUATIC
                        "beach" -> MaterialCategory.COASTAL
                        "insect" -> MaterialCategory.TERRESTRIAL
                        else -> continue
                    }
                    val quality = when (species.rank) {
                        3 -> 3
                        2 -> 2
                        else -> 0
                    }
                    // harvest_catalog 仅记录 1★ 回收价，3 槽列表保留生物分星级标志（craftProfit 按 1★ 计价）
                    specs[id] = MaterialPriceSpec(
                        id = id,
                        name = species.name.trim(),
                        category = category,
                        quality = quality,
                        sellPrices = listOf(species.price, species.price, species.price),
                        isCookingIngredient = false,
                    )
                }
            }

            return CraftMaterialCatalog(
                itemsById = itemsById,
                rawMaterialNames = rawFurniture.materials,
                priceSpecsById = specs,
            )
        }

        fun fromStream(
            furnitureStream: InputStream,
            cookingDetailsStream: InputStream? = null,
            harvestCatalogStream: InputStream? = null,
        ): CraftMaterialCatalog {
            val furnitureJson = furnitureStream.bufferedReader(Charsets.UTF_8).use { it.readText() }
            val cookingJson = cookingDetailsStream?.bufferedReader(Charsets.UTF_8)?.use { it.readText() }
            val harvestJson = harvestCatalogStream?.bufferedReader(Charsets.UTF_8)?.use { it.readText() }
            return fromJson(furnitureJson, cookingJson, harvestJson)
        }

        fun fromFiles(
            furnitureFile: File,
            cookingDetailsFile: File? = null,
            harvestCatalogFile: File? = null,
        ): CraftMaterialCatalog = fromJson(
            furnitureJson = furnitureFile.readText(Charsets.UTF_8),
            cookingDetailsJson = cookingDetailsFile?.takeIf(File::isFile)?.readText(Charsets.UTF_8),
            harvestCatalogJson = harvestCatalogFile?.takeIf(File::isFile)?.readText(Charsets.UTF_8),
        )

        fun fromAssets(
            assets: AssetManager,
            furniturePath: String = FURNITURE_ASSET_PATH,
            cookingDetailsPath: String = COOKING_DETAILS_ASSET_PATH,
            harvestCatalogPath: String = HARVEST_CATALOG_ASSET_PATH,
        ): CraftMaterialCatalog {
            val furnitureJson = assets.open(furniturePath).bufferedReader(Charsets.UTF_8).use { it.readText() }
            val cookingJson = runCatching {
                assets.open(cookingDetailsPath).bufferedReader(Charsets.UTF_8).use { it.readText() }
            }.getOrNull()
            val harvestJson = runCatching {
                assets.open(harvestCatalogPath).bufferedReader(Charsets.UTF_8).use { it.readText() }
            }.getOrNull()
            return fromJson(furnitureJson, cookingJson, harvestJson)
        }

        private fun inferCookingCategory(id: String): MaterialCategory = when {
            id.length == 5 && id.startsWith("41") -> MaterialCategory.AQUATIC
            id.length == 5 && id.startsWith("43") -> MaterialCategory.COASTAL
            id in FORAGE_COOKING_IDS -> MaterialCategory.FORAGE
            id == "2000050" || id == "2000051" || id == "2000052" -> MaterialCategory.MATERIAL
            id.startsWith("50") || id.startsWith("52") || id.startsWith("56") -> MaterialCategory.FLOWER
            else -> MaterialCategory.CROP
        }

        private val FORAGE_COOKING_IDS: Set<String> = setOf(
            "30161", "30169", "30265", "30266", "30267", "30268",
            "50130", "50131", "50132", "50138",
        )

        private fun flatSpec(
            id: String,
            name: String,
            category: MaterialCategory,
            quality: Int,
            price: Int,
            cookable: Boolean = false,
        ): Pair<String, MaterialPriceSpec> = id to MaterialPriceSpec(
            id = id,
            name = name,
            category = category,
            quality = quality,
            sellPrices = listOf(price),
            isCookingIngredient = cookable,
        )

        private fun creatureSpec(
            id: String,
            name: String,
            category: MaterialCategory,
            quality: Int,
            p1: Int,
            p2: Int,
            p3: Int,
            cookable: Boolean = false,
        ): Pair<String, MaterialPriceSpec> = id to MaterialPriceSpec(
            id = id,
            name = name,
            category = category,
            quality = quality,
            sellPrices = listOf(p1, p2, p3),
            isCookingIngredient = cookable,
        )

        /**
         * 103 种家具已定价制作材料基线表（严格核对自上游 `architect9331/MaaPetit` `resource/data/material_prices.json`）。
         * 刻意不含活动材料 `30032`（新春红包封面），以精确保持未定价与未知页签归属语义。
         */
        private val BUILTIN_MATERIAL_SPECS: Map<String, MaterialPriceSpec> = buildMap {
            // 非烹饪建材与采集物（21 种：19 种家具材料 + 碎贝壳/珊瑚枝）
            putAll(
                listOf(
                    flatSpec("30031", "树胶", MaterialCategory.MATERIAL, 1, 20),
                    flatSpec("30050", "碎贝壳", MaterialCategory.MATERIAL, 0, 4),
                    flatSpec("30051", "珊瑚枝", MaterialCategory.MATERIAL, 0, 4),
                    flatSpec("30104", "碎木", MaterialCategory.MATERIAL, 0, 2),
                    flatSpec("30106", "银杏木", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30107", "杉木", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30108", "原木", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30109", "竹子", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30111", "热木", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30112", "猴面包木", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30113", "龙血树木", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30114", "仙人掌纤维", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30115", "寒松木", MaterialCategory.MATERIAL, 1, 5),
                    flatSpec("30128", "碎石", MaterialCategory.MATERIAL, 0, 3),
                    flatSpec("30129", "石英", MaterialCategory.MATERIAL, 1, 20),
                    flatSpec("30130", "铁矿石", MaterialCategory.MATERIAL, 1, 20),
                    flatSpec("30131", "流金石", MaterialCategory.MATERIAL, 2, 150),
                    flatSpec("30136", "陨星矿石", MaterialCategory.MATERIAL, 1, 20),
                    flatSpec("30299", "雪晶", MaterialCategory.MATERIAL, 1, 10),
                    flatSpec("30300", "纯净雪花", MaterialCategory.MATERIAL, 2, 50),
                    flatSpec("50000", "杂草", MaterialCategory.FORAGE, 0, 1),
                ),
            )
            // 家具用到的 3 种作物（可烹饪 -> INGREDIENTS）
            putAll(
                listOf(
                    flatSpec("30215", "小麦", MaterialCategory.CROP, 1, 12, cookable = true),
                    flatSpec("30216", "奇异小麦", MaterialCategory.CROP, 2, 25, cookable = true),
                    flatSpec("120068", "卷心菜", MaterialCategory.CROP, 1, 24, cookable = true),
                ),
            )
            // 家具用到的 2 种水生鱼类（可烹饪 -> INGREDIENTS，分星级）
            putAll(
                listOf(
                    creatureSpec("41006", "食蚊鱼", MaterialCategory.AQUATIC, 0, 15, 17, 20, cookable = true),
                    creatureSpec("41019", "罗非鱼", MaterialCategory.AQUATIC, 0, 14, 15, 18, cookable = true),
                ),
            )
            // 家具用到的 10 种昆虫（不可烹饪 -> CREATURES，分星级）
            putAll(
                listOf(
                    creatureSpec("44053", "步甲虫", MaterialCategory.TERRESTRIAL, 0, 15, 17, 20),
                    creatureSpec("44064", "弧丽金龟", MaterialCategory.TERRESTRIAL, 0, 12, 13, 16),
                    creatureSpec("44066", "琉璃小灰蝶", MaterialCategory.TERRESTRIAL, 2, 37, 41, 48),
                    creatureSpec("44069", "青带凤蝶", MaterialCategory.TERRESTRIAL, 2, 35, 39, 46),
                    creatureSpec("44079", "报喜斑粉蝶", MaterialCategory.TERRESTRIAL, 0, 13, 14, 17),
                    creatureSpec("44083", "大黑鳃金龟", MaterialCategory.TERRESTRIAL, 0, 18, 20, 23),
                    creatureSpec("44090", "红裙伪珍蛱蝶", MaterialCategory.TERRESTRIAL, 2, 45, 50, 59),
                    creatureSpec("44096", "甘薯龟花金虫", MaterialCategory.TERRESTRIAL, 2, 37, 41, 48),
                    creatureSpec("44108", "气步甲", MaterialCategory.TERRESTRIAL, 2, 37, 41, 48),
                    creatureSpec("44114", "肥角锹甲", MaterialCategory.TERRESTRIAL, 0, 16, 18, 21),
                ),
            )
            // 家具用到的 18 种基础花卉（均可烹饪 -> INGREDIENTS，单价 2）
            val commonFlowers = listOf(
                "50195" to "白百合", "50199" to "白雏菊", "50201" to "粉月季", "50207" to "黄小丽花",
                "50211" to "紫罗兰", "50213" to "粉紫罗兰", "50215" to "白风铃草", "50217" to "青风铃草",
                "52004" to "黄向日葵", "52007" to "绿向日葵", "52010" to "紫帝王花", "52025" to "白朱顶红",
                "52034" to "红美人蕉", "52040" to "紫大花马齿苋", "52046" to "蓝百子莲", "52061" to "黄风铃草",
                "52070" to "白冰凌花", "52073" to "白矮牵牛",
            )
            for ((id, name) in commonFlowers) {
                val (k, v) = flatSpec(id, name, MaterialCategory.FLOWER, 0, 2, cookable = true)
                put(k, v)
            }
            // 家具用到的 51 种杂交花卉（56200..56250，均可烹饪 -> INGREDIENTS）
            val goldFlowerIds = setOf("56216", "56220", "56221", "56238", "56242", "56243", "56247")
            val purpleFlowerIds = setOf(
                "56202", "56205", "56208", "56211", "56212", "56215", "56219", "56224",
                "56227", "56230", "56233", "56234", "56237", "56241", "56246", "56250",
            )
            val bredFlowerNames = listOf(
                "56200" to "灿黄百合", "56201" to "紫霞百合", "56202" to "黑绒百合", "56203" to "淡粉雏菊",
                "56204" to "青夏雏菊", "56205" to "堇紫雏菊", "56206" to "紫霞月季", "56207" to "奶黄月季",
                "56208" to "黑绒月季", "56209" to "淡粉小丽花", "56210" to "奶黄小丽花", "56211" to "嫣紫小丽花",
                "56212" to "奶桃小丽花", "56213" to "浅粉风铃草", "56214" to "淡蓝风铃草", "56215" to "绯粉风铃草",
                "56216" to "星漫风铃草", "56217" to "嫣红紫罗兰", "56218" to "鹅黄紫罗兰", "56219" to "嫣夜紫罗兰",
                "56220" to "雾绒紫罗兰", "56221" to "星什紫罗兰", "56222" to "炽橙向日葵", "56223" to "奶黄向日葵",
                "56224" to "淡粉向日葵", "56225" to "奶桃帝王花", "56226" to "瑰茶帝王花", "56227" to "炽霞帝王花",
                "56228" to "雀黄朱顶红", "56229" to "奶桃朱顶红", "56230" to "青夏朱顶红", "56231" to "蓝白百子莲",
                "56232" to "奶桃百子莲", "56233" to "摇蓝百子莲", "56234" to "黑绒百子莲", "56235" to "炽金美人蕉",
                "56236" to "奶桃美人蕉", "56237" to "玉金美人蕉", "56238" to "香槟美人蕉", "56239" to "嫣红大花马齿苋",
                "56240" to "炽橙大花马齿苋", "56241" to "奶桃大花马齿苋", "56242" to "霞粉大花马齿苋", "56243" to "绮霞大花马齿苋",
                "56244" to "奶黄冰凌花", "56245" to "奶桃冰凌花", "56246" to "浅蓝冰凌花", "56247" to "寒霜冰凌花",
                "56248" to "浅紫矮牵牛", "56249" to "朝颜矮牵牛", "56250" to "浅蓝矮牵牛",
            )
            for ((id, name) in bredFlowerNames) {
                val (quality, price) = when (id) {
                    in goldFlowerIds -> 3 to 240
                    in purpleFlowerIds -> 2 to 48
                    else -> 1 to 12
                }
                val (k, v) = flatSpec(id, name, MaterialCategory.FLOWER, quality, price, cookable = true)
                put(k, v)
            }
        }
    }
}
