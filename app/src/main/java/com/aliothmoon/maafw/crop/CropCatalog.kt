package com.aliothmoon.maafw.crop

import com.aliothmoon.maafw.cooking.CookingDetailsCatalog
import com.aliothmoon.maafw.cooking.CookingRecipe
import com.aliothmoon.maafw.flower.FlowerColorId
import com.aliothmoon.maafw.flower.FlowerFamilyId
import com.aliothmoon.maafw.util.PinyinSearch
import java.util.Locale

/**
 * 焕彩果王诱变所需的 6 种周边植物颜色标签（核验自客户端官方配置表 `BCropMutantCheckCfg`）。
 */
enum class MutantColorTag(
    val id: String,
    val zhTag: String,
    val twTag: String,
    val enLabel: String,
    val shortZh: String,
    val shortTw: String,
    val shortEn: String,
    val bgHex: Long,
    val fgHex: Long,
) {
    RED("red", "变异红", "變異紅", "Mutant Red", "红", "紅", "Red", 0xFFDC4545, 0xFFFFFFFF),
    YELLOW("yellow", "变异黄", "變異黃", "Mutant Yellow", "黄", "黃", "Yel", 0xFFF5C842, 0xFF3D2D06),
    GREEN("green", "变异绿", "變異綠", "Mutant Green", "绿", "綠", "Grn", 0xFF46A662, 0xFFFFFFFF),
    TEAL("teal", "变异青", "變異青", "Mutant Teal", "青", "青", "Teal", 0xFF2FAEA0, 0xFFFFFFFF),
    BLUE("blue", "变异蓝", "變異藍", "Mutant Blue", "蓝", "藍", "Blu", 0xFF3D82E3, 0xFFFFFFFF),
    PURPLE("purple", "变异紫", "變異紫", "Mutant Purple", "紫", "紫", "Pur", 0xFF8854CC, 0xFFFFFFFF),
    ;

    fun localizedLabel(languageTag: String): String = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> zhTag
        CropLocale.ZH_TW -> twTag
        CropLocale.EN -> enLabel
    }

    fun localizedShort(languageTag: String): String = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> shortZh
        CropLocale.ZH_TW -> shortTw
        CropLocale.EN -> shortEn
    }

    companion object {
        private val byId = entries.associateBy { it.id }
        private val byZhTag = entries.associateBy { it.zhTag }

        fun fromId(id: String?): MutantColorTag? = id?.trim()?.lowercase(Locale.ROOT)?.let { byId[it] }

        fun fromZhTag(tag: String?): MutantColorTag? = tag?.trim()?.let { byZhTag[it] }
    }
}

/** 农作物单株收获形态档位（每种作物共 9 种形态：5 基础 + 3 常规焕彩 + 1 稀有材质焕彩）。 */
enum class CropFruitTier {
    STUNTED,
    NORMAL,
    ALIEN,
    GIANT,
    DREAM_KING,
    RADIANT,
    MATERIAL_KING,
}

/** 单种作物果实形态定义。 */
data class CropFruitEntry(
    val id: Int,
    val name: String,
    val enName: String,
    val twName: String,
    val price: Int,
    val tier: CropFruitTier,
) {
    val isRadiant: Boolean get() = tier == CropFruitTier.RADIANT || tier == CropFruitTier.MATERIAL_KING
    val isMaterial: Boolean get() = tier == CropFruitTier.MATERIAL_KING

    fun localizedName(languageTag: String): String = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> name
        CropLocale.ZH_TW -> twName
        CropLocale.EN -> enName
    }
}

/** 单种焕彩果王的诱变权重与颜色标签阈值定义（核验自 `BCropMutantCfg`）。 */
data class CropMutantDef(
    val fruitId: Int,
    val name: String,
    val enName: String,
    val twName: String,
    val baseWeight: Int,
    val tagBoostWeight: Int,
    val tagThreshold: Int,
    val colorTags: List<MutantColorTag>,
    val isMaterial: Boolean,
    val price: Int,
) {
    fun localizedName(languageTag: String): String = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> name
        CropLocale.ZH_TW -> twName
        CropLocale.EN -> enName
    }
}

/** 焕彩诱变植物与花朵杂交工作台的跳转映射。 */
data class CropFlowerLink(
    val family: FlowerFamilyId,
    val color: FlowerColorId,
)

/** 单个诱变颜色标签对应的花卉、树木灌木与作物速查信息。 */
data class MutantColorTagInfo(
    val tag: MutantColorTag,
    val flowers: List<String>,
    val treesAndBushes: List<String>,
    val crops: List<String>,
    val flowerLinks: List<CropFlowerLink>,
)

/** 种植能力 1–12 级成长路线条目（核验自 `BCropPlantLevelCfg` / `BCropPlantRightsCfg`）。 */
data class PlantingLevelDef(
    val level: Int,
    val maxFertilizerBags: Int,
    val requirementsZh: List<String>,
    val requirementsTw: List<String>,
    val requirementsEn: List<String>,
    val unlocksZh: List<String>,
    val unlocksTw: List<String>,
    val unlocksEn: List<String>,
) {
    fun localizedRequirements(languageTag: String): List<String> = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> requirementsZh
        CropLocale.ZH_TW -> requirementsTw
        CropLocale.EN -> requirementsEn
    }

    fun localizedUnlocks(languageTag: String): List<String> = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> unlocksZh
        CropLocale.ZH_TW -> unlocksTw
        CropLocale.EN -> unlocksEn
    }
}

/** 单个农作物完整词条（含成长周期、售价阶梯、9 种形态与 4 种焕彩诱变参数）。 */
data class CropDef(
    val seedId: Int,
    val name: String,
    val enName: String,
    val twName: String,
    val seedName: String,
    val seedEnName: String,
    val seedTwName: String,
    val ingredientTag: String,
    val pantryCategories: List<String>,
    val unlockLevel: Int?,
    val stages: Int,
    val rounds: Int,
    val singleDay: Boolean,
    val basePrice: Int,
    val kingPrice: Int,
    val radiantPrice: Int,
    val materialPrice: Int,
    val inCropMarket: Boolean,
    val marketFactor: Double?,
    val fruits: List<CropFruitEntry>,
    val mutants: List<CropMutantDef>,
) {
    /** 自然未施速生肥时的首熟天数（1 日熟为 1 天，全部 12 种多茬作物为 2 天）。 */
    val firstHarvestDays: Int get() = if (singleDay) 1 else 2

    /** 多茬作物的复熟间隔天数，单日单茬作物为 null。 */
    val regrowthDays: Int? get() = if (rounds > 1) firstHarvestDays else null

    /** 成王判定失败后的下一次重判间隔天数。 */
    val kingRetryDays: Int get() = firstHarvestDays

    val stuntedFruit: CropFruitEntry? get() = fruits.firstOrNull { it.tier == CropFruitTier.STUNTED }
    val normalFruit: CropFruitEntry? get() = fruits.firstOrNull { it.tier == CropFruitTier.NORMAL }
    val alienFruit: CropFruitEntry? get() = fruits.firstOrNull { it.tier == CropFruitTier.ALIEN }
    val giantFruit: CropFruitEntry? get() = fruits.firstOrNull { it.tier == CropFruitTier.GIANT }
    val dreamKingFruit: CropFruitEntry? get() = fruits.firstOrNull { it.tier == CropFruitTier.DREAM_KING }
    val materialMutant: CropMutantDef? get() = mutants.firstOrNull { it.isMaterial }

    val fruitIds: List<Int> get() = fruits.map { it.id }
    val radiantFruitIds: List<Int> get() = mutants.map { it.fruitId }

    fun localizedName(languageTag: String): String = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> name
        CropLocale.ZH_TW -> twName
        CropLocale.EN -> enName
    }

    fun localizedSeedName(languageTag: String): String = when (resolveCropLocale(languageTag)) {
        CropLocale.ZH_CN -> seedName
        CropLocale.ZH_TW -> seedTwName
        CropLocale.EN -> seedEnName
    }
}

internal enum class CropLocale {
    ZH_CN,
    ZH_TW,
    EN,
}

internal fun resolveCropLocale(languageTag: String): CropLocale {
    val norm = languageTag.trim().lowercase(Locale.ROOT)
    return when {
        norm.startsWith("en") -> CropLocale.EN
        norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> CropLocale.ZH_TW
        norm.startsWith("zh") -> CropLocale.ZH_CN
        else -> CropLocale.EN
    }
}

/**
 * 《星布谷地》（Petit Planet）17 种农作物完整静态词典、68 种焕彩果王（含 17 种稀有材质）、
 * 6 种诱变颜色标签与 1–12 级种植成长路线（核验自客户端官方配置表 ed.obb 与上游 `cropPlantingData.ts`）。
 *
 * 注：本文件为纯游戏内词典数据表，供集成者登记至 `scripts/check_i18n_strings.py` 的 `DATA_CATALOG_FILES`。
 */
object CropCatalog {

    private data class RadiantPrefixSpec(
        val zh: String,
        val tw: String,
        val en: String,
    )

    private val RADIANT_PREFIXES: Map<String, RadiantPrefixSpec> = mapOf(
        "湖青果王" to RadiantPrefixSpec("湖青果王", "湖青果王", "Lake Teal King"),
        "芝粉果王" to RadiantPrefixSpec("芝粉果王", "芝粉果王", "Blush Pink King"),
        "春翠果王" to RadiantPrefixSpec("春翠果王", "春翠果王", "Spring Emerald King"),
        "青云果王" to RadiantPrefixSpec("青云果王", "青雲果王", "Azure Cloud King"),
        "瑰黄果王" to RadiantPrefixSpec("瑰黄果王", "瑰黃果王", "Amber Gold King"),
        "紫霓果王" to RadiantPrefixSpec("紫霓果王", "紫霓果王", "Violet Neon King"),
        "晴蓝果王" to RadiantPrefixSpec("晴蓝果王", "晴藍果王", "Clear Sky King"),
        "翠雨果王" to RadiantPrefixSpec("翠雨果王", "翠雨果王", "Emerald Rain King"),
        "莲紫果王" to RadiantPrefixSpec("莲紫果王", "蓮紫果王", "Lotus Violet King"),
        "蓝霜果王" to RadiantPrefixSpec("蓝霜果王", "藍霜果王", "Frost Blue King"),
        "黄雾果王" to RadiantPrefixSpec("黄雾果王", "黃霧果王", "Golden Mist King"),
        "炽阳果王" to RadiantPrefixSpec("炽阳果王", "熾陽果王", "Blazing Sun King"),
    )

    private data class RawMutant(
        val fruitId: Int,
        val prefixZh: String,
        val baseWeight: Int,
        val tagBoostWeight: Int,
        val tagThreshold: Int,
        val colorTags: List<MutantColorTag>,
        val isMaterial: Boolean,
        val price: Int,
    )

    private fun buildCrop(
        seedId: Int,
        name: String,
        enName: String,
        twName: String,
        ingredientTag: String,
        pantryCategories: List<String>,
        unlockLevel: Int?,
        stages: Int,
        rounds: Int,
        singleDay: Boolean,
        basePrice: Int,
        kingPrice: Int,
        radiantPrice: Int,
        materialPrice: Int,
        inCropMarket: Boolean,
        marketFactor: Double?,
        stuntedId: Int,
        normalId: Int,
        alienId: Int,
        giantId: Int,
        dreamKingId: Int,
        rawMutants: List<RawMutant>,
    ): CropDef {
        val stuntedPrice = basePrice / 2
        val oddGiantPrice = if (singleDay) 25 else 50
        val baseFruits = listOf(
            CropFruitEntry(
                id = stuntedId,
                name = "瘦小$name",
                enName = "Stunted $enName",
                twName = "瘦小$twName",
                price = stuntedPrice,
                tier = CropFruitTier.STUNTED,
            ),
            CropFruitEntry(
                id = normalId,
                name = name,
                enName = enName,
                twName = twName,
                price = basePrice,
                tier = CropFruitTier.NORMAL,
            ),
            CropFruitEntry(
                id = alienId,
                name = "奇异$name",
                enName = "Strange $enName",
                twName = "奇異$twName",
                price = oddGiantPrice,
                tier = CropFruitTier.ALIEN,
            ),
            CropFruitEntry(
                id = giantId,
                name = "丰硕$name",
                enName = "Plump $enName",
                twName = "豐碩$twName",
                price = oddGiantPrice,
                tier = CropFruitTier.GIANT,
            ),
            CropFruitEntry(
                id = dreamKingId,
                name = "梦幻果王$name",
                enName = "Dreamcrown $enName",
                twName = "夢幻果王$twName",
                price = kingPrice,
                tier = CropFruitTier.DREAM_KING,
            ),
        )
        val mutants = rawMutants.map { raw ->
            val spec = RADIANT_PREFIXES[raw.prefixZh]
                ?: RadiantPrefixSpec(raw.prefixZh, raw.prefixZh, raw.prefixZh)
            CropMutantDef(
                fruitId = raw.fruitId,
                name = "${spec.zh}$name",
                enName = "${spec.en} $enName",
                twName = "${spec.tw}$twName",
                baseWeight = raw.baseWeight,
                tagBoostWeight = raw.tagBoostWeight,
                tagThreshold = raw.tagThreshold,
                colorTags = raw.colorTags,
                isMaterial = raw.isMaterial,
                price = raw.price,
            )
        }
        val radiantFruits = mutants.map { m ->
            CropFruitEntry(
                id = m.fruitId,
                name = m.name,
                enName = m.enName,
                twName = m.twName,
                price = m.price,
                tier = if (m.isMaterial) CropFruitTier.MATERIAL_KING else CropFruitTier.RADIANT,
            )
        }
        return CropDef(
            seedId = seedId,
            name = name,
            enName = enName,
            twName = twName,
            seedName = "${name}种子",
            seedEnName = "$enName Seeds",
            seedTwName = "${twName}種子",
            ingredientTag = ingredientTag,
            pantryCategories = pantryCategories,
            unlockLevel = unlockLevel,
            stages = stages,
            rounds = rounds,
            singleDay = singleDay,
            basePrice = basePrice,
            kingPrice = kingPrice,
            radiantPrice = radiantPrice,
            materialPrice = materialPrice,
            inCropMarket = inCropMarket,
            marketFactor = marketFactor,
            fruits = baseFruits + radiantFruits,
            mutants = mutants,
        )
    }

    /** 全部 17 种农作物静态目录（顺序与上游 `CROP_CATALOG` 完全一致）。 */
    val ALL_CROPS: List<CropDef> = listOf(
        buildCrop(
            seedId = 30212,
            name = "小麦",
            enName = "Wheat",
            twName = "小麥",
            ingredientTag = "wheat",
            pantryCategories = listOf("any_grain"),
            unlockLevel = 2,
            stages = 1,
            rounds = 1,
            singleDay = true,
            basePrice = 12,
            kingPrice = 150,
            radiantPrice = 225,
            materialPrice = 270,
            inCropMarket = true,
            marketFactor = 2.0,
            stuntedId = 30214,
            normalId = 30215,
            alienId = 30216,
            giantId = 30217,
            dreamKingId = 30218,
            rawMutants = listOf(
                RawMutant(121057, "湖青果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 225),
                RawMutant(121058, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 225),
                RawMutant(121059, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 225),
                RawMutant(121060, "青云果王", 1000, 3000, 4, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), true, 270),
            ),
        ),
        buildCrop(
            seedId = 30213,
            name = "番茄",
            enName = "Tomato",
            twName = "番茄",
            ingredientTag = "tomato",
            pantryCategories = listOf("any_veg", "red_veg"),
            unlockLevel = 2,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 30219,
            normalId = 30220,
            alienId = 30221,
            giantId = 30222,
            dreamKingId = 30223,
            rawMutants = listOf(
                RawMutant(121061, "芝粉果王", 3000, 4000, 4, listOf(MutantColorTag.RED), false, 450),
                RawMutant(121062, "瑰黄果王", 3000, 4000, 2, listOf(MutantColorTag.YELLOW), false, 450),
                RawMutant(121063, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121064, "紫霓果王", 1000, 2000, 4, listOf(MutantColorTag.PURPLE), true, 540),
            ),
        ),
        buildCrop(
            seedId = 30259,
            name = "百香果",
            enName = "Passion Fruit",
            twName = "百香果",
            ingredientTag = "passion_fruit",
            pantryCategories = listOf("any_fruit"),
            unlockLevel = null,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 30260,
            normalId = 30261,
            alienId = 30262,
            giantId = 30263,
            dreamKingId = 30264,
            rawMutants = listOf(
                RawMutant(121065, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 450),
                RawMutant(121066, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121067, "晴蓝果王", 3000, 4000, 2, listOf(MutantColorTag.BLUE), false, 450),
                RawMutant(121068, "翠雨果王", 1000, 3000, 4, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120006,
            name = "甜瓜",
            enName = "Melon",
            twName = "甜瓜",
            ingredientTag = "melon",
            pantryCategories = listOf("any_fruit", "green_fruit"),
            unlockLevel = 4,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120007,
            normalId = 120008,
            alienId = 120009,
            giantId = 120010,
            dreamKingId = 120011,
            rawMutants = listOf(
                RawMutant(121001, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 450),
                RawMutant(121002, "湖青果王", 3000, 4000, 2, listOf(MutantColorTag.TEAL), false, 450),
                RawMutant(121003, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 450),
                RawMutant(121004, "蓝霜果王", 1000, 2000, 4, listOf(MutantColorTag.BLUE), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120025,
            name = "水稻",
            enName = "Rice",
            twName = "水稻",
            ingredientTag = "rice",
            pantryCategories = listOf("any_grain"),
            unlockLevel = 1,
            stages = 1,
            rounds = 1,
            singleDay = true,
            basePrice = 12,
            kingPrice = 150,
            radiantPrice = 225,
            materialPrice = 270,
            inCropMarket = true,
            marketFactor = 2.0,
            stuntedId = 120026,
            normalId = 120027,
            alienId = 120028,
            giantId = 120029,
            dreamKingId = 120030,
            rawMutants = listOf(
                RawMutant(121005, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 225),
                RawMutant(121006, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 225),
                RawMutant(121007, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 225),
                RawMutant(121008, "青云果王", 1000, 2000, 4, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), true, 270),
            ),
        ),
        buildCrop(
            seedId = 120038,
            name = "土豆",
            enName = "Potato",
            twName = "土豆",
            ingredientTag = "potato",
            pantryCategories = listOf("any_veg", "yellow_veg"),
            unlockLevel = 3,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120039,
            normalId = 120040,
            alienId = 120041,
            giantId = 120042,
            dreamKingId = 120043,
            rawMutants = listOf(
                RawMutant(121009, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 450),
                RawMutant(121010, "瑰黄果王", 3000, 4000, 4, listOf(MutantColorTag.YELLOW), false, 450),
                RawMutant(121011, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121012, "紫霓果王", 1000, 2000, 4, listOf(MutantColorTag.PURPLE), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120052,
            name = "菠萝",
            enName = "Pineapple",
            twName = "菠蘿",
            ingredientTag = "pineapple",
            pantryCategories = listOf("any_fruit", "yellow_fruit"),
            unlockLevel = 3,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120053,
            normalId = 120054,
            alienId = 120055,
            giantId = 120056,
            dreamKingId = 120057,
            rawMutants = listOf(
                RawMutant(121013, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 450),
                RawMutant(121014, "晴蓝果王", 3000, 4000, 2, listOf(MutantColorTag.BLUE), false, 450),
                RawMutant(121015, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121016, "翠雨果王", 1000, 3000, 4, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120066,
            name = "卷心菜",
            enName = "Cabbage",
            twName = "捲心菜",
            ingredientTag = "cabbage",
            pantryCategories = listOf("any_veg", "green_veg"),
            unlockLevel = 5,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120067,
            normalId = 120068,
            alienId = 120069,
            giantId = 120070,
            dreamKingId = 120071,
            rawMutants = listOf(
                RawMutant(121017, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 450),
                RawMutant(121018, "瑰黄果王", 3000, 4000, 2, listOf(MutantColorTag.YELLOW), false, 450),
                RawMutant(121019, "晴蓝果王", 3000, 4000, 2, listOf(MutantColorTag.BLUE), false, 450),
                RawMutant(121020, "黄雾果王", 1000, 3000, 4, listOf(MutantColorTag.YELLOW), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120080,
            name = "辣椒",
            enName = "Pepper",
            twName = "辣椒",
            ingredientTag = "chili",
            pantryCategories = listOf("any_veg", "red_veg"),
            unlockLevel = 1,
            stages = 1,
            rounds = 1,
            singleDay = true,
            basePrice = 12,
            kingPrice = 150,
            radiantPrice = 225,
            materialPrice = 270,
            inCropMarket = true,
            marketFactor = 2.0,
            stuntedId = 120081,
            normalId = 120082,
            alienId = 120083,
            giantId = 120084,
            dreamKingId = 120085,
            rawMutants = listOf(
                RawMutant(121021, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 225),
                RawMutant(121022, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 225),
                RawMutant(121023, "芝粉果王", 3000, 4000, 4, listOf(MutantColorTag.RED), false, 225),
                RawMutant(121024, "蓝霜果王", 1000, 2000, 4, listOf(MutantColorTag.BLUE), true, 270),
            ),
        ),
        buildCrop(
            seedId = 120094,
            name = "玉米",
            enName = "Corn",
            twName = "玉米",
            ingredientTag = "corn",
            pantryCategories = listOf("any_grain"),
            unlockLevel = 4,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120095,
            normalId = 120096,
            alienId = 120097,
            giantId = 120098,
            dreamKingId = 120099,
            rawMutants = listOf(
                RawMutant(121025, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 450),
                RawMutant(121026, "晴蓝果王", 3000, 4000, 2, listOf(MutantColorTag.BLUE), false, 450),
                RawMutant(121027, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121028, "青云果王", 1000, 2000, 4, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120108,
            name = "草莓",
            enName = "Strawberry",
            twName = "草莓",
            ingredientTag = "strawberry",
            pantryCategories = listOf("any_fruit", "red_fruit"),
            unlockLevel = 6,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120109,
            normalId = 120110,
            alienId = 120111,
            giantId = 120112,
            dreamKingId = 120113,
            rawMutants = listOf(
                RawMutant(121029, "瑰黄果王", 3000, 4000, 2, listOf(MutantColorTag.YELLOW), false, 450),
                RawMutant(121030, "晴蓝果王", 3000, 4000, 2, listOf(MutantColorTag.BLUE), false, 450),
                RawMutant(121031, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 450),
                RawMutant(121032, "蓝霜果王", 1000, 3000, 4, listOf(MutantColorTag.BLUE), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120122,
            name = "黄瓜",
            enName = "Cucumber",
            twName = "黃瓜",
            ingredientTag = "cucumber",
            pantryCategories = listOf("any_veg", "green_veg"),
            unlockLevel = 6,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120123,
            normalId = 120124,
            alienId = 120125,
            giantId = 120126,
            dreamKingId = 120127,
            rawMutants = listOf(
                RawMutant(121033, "晴蓝果王", 3000, 4000, 2, listOf(MutantColorTag.BLUE), false, 450),
                RawMutant(121034, "芝粉果王", 3000, 4000, 2, listOf(MutantColorTag.RED), false, 450),
                RawMutant(121035, "瑰黄果王", 3000, 4000, 2, listOf(MutantColorTag.YELLOW), false, 450),
                RawMutant(121036, "炽阳果王", 1000, 3000, 4, listOf(MutantColorTag.RED), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120136,
            name = "胡萝卜",
            enName = "Carrot",
            twName = "胡蘿蔔",
            ingredientTag = "carrot",
            pantryCategories = listOf("any_veg", "yellow_veg"),
            unlockLevel = 3,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120137,
            normalId = 120138,
            alienId = 120139,
            giantId = 120140,
            dreamKingId = 120141,
            rawMutants = listOf(
                RawMutant(121037, "湖青果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121038, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121039, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 450),
                RawMutant(121040, "黄雾果王", 1000, 2000, 6, listOf(MutantColorTag.YELLOW), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120150,
            name = "茄子",
            enName = "Eggplant",
            twName = "茄子",
            ingredientTag = "eggplant",
            pantryCategories = listOf("any_veg"),
            unlockLevel = 5,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = true,
            marketFactor = 2.5,
            stuntedId = 120151,
            normalId = 120152,
            alienId = 120153,
            giantId = 120154,
            dreamKingId = 120155,
            rawMutants = listOf(
                RawMutant(121041, "瑰黄果王", 3000, 4000, 2, listOf(MutantColorTag.YELLOW), false, 450),
                RawMutant(121042, "湖青果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121043, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121044, "炽阳果王", 1000, 2000, 4, listOf(MutantColorTag.RED), true, 540),
            ),
        ),
        buildCrop(
            seedId = 120164,
            name = "大蒜",
            enName = "Garlic",
            twName = "大蒜",
            ingredientTag = "garlic",
            pantryCategories = listOf("any_veg"),
            unlockLevel = null,
            stages = 1,
            rounds = 1,
            singleDay = true,
            basePrice = 12,
            kingPrice = 150,
            radiantPrice = 225,
            materialPrice = 270,
            inCropMarket = false,
            marketFactor = null,
            stuntedId = 120165,
            normalId = 120166,
            alienId = 120167,
            giantId = 120168,
            dreamKingId = 120169,
            rawMutants = listOf(
                RawMutant(121045, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 225),
                RawMutant(121046, "湖青果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 225),
                RawMutant(121047, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 225),
                RawMutant(121048, "黄雾果王", 1000, 2000, 6, listOf(MutantColorTag.YELLOW), true, 270),
            ),
        ),
        buildCrop(
            seedId = 120178,
            name = "火龙果",
            enName = "Dragon Fruit",
            twName = "火龍果",
            ingredientTag = "dragon_fruit",
            pantryCategories = listOf("any_fruit", "red_fruit"),
            unlockLevel = null,
            stages = 1,
            rounds = 1,
            singleDay = true,
            basePrice = 12,
            kingPrice = 150,
            radiantPrice = 225,
            materialPrice = 270,
            inCropMarket = false,
            marketFactor = null,
            stuntedId = 120179,
            normalId = 120180,
            alienId = 120181,
            giantId = 120182,
            dreamKingId = 120183,
            rawMutants = listOf(
                RawMutant(121049, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 225),
                RawMutant(121050, "晴蓝果王", 3000, 4000, 2, listOf(MutantColorTag.BLUE), false, 225),
                RawMutant(121051, "春翠果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 225),
                RawMutant(121052, "紫霓果王", 1000, 3000, 4, listOf(MutantColorTag.PURPLE), true, 270),
            ),
        ),
        buildCrop(
            seedId = 120206,
            name = "蓝莓",
            enName = "Blueberry",
            twName = "藍莓",
            ingredientTag = "blueberry",
            pantryCategories = listOf("any_fruit", "blue_fruit"),
            unlockLevel = null,
            stages = 2,
            rounds = 3,
            singleDay = false,
            basePrice = 24,
            kingPrice = 300,
            radiantPrice = 450,
            materialPrice = 540,
            inCropMarket = false,
            marketFactor = null,
            stuntedId = 120207,
            normalId = 120208,
            alienId = 120209,
            giantId = 120210,
            dreamKingId = 120211,
            rawMutants = listOf(
                RawMutant(121053, "湖青果王", 3000, 4000, 2, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), false, 450),
                RawMutant(121054, "瑰黄果王", 3000, 4000, 2, listOf(MutantColorTag.YELLOW), false, 450),
                RawMutant(121055, "莲紫果王", 3000, 4000, 2, listOf(MutantColorTag.PURPLE), false, 450),
                RawMutant(121056, "翠雨果王", 1000, 2000, 4, listOf(MutantColorTag.GREEN, MutantColorTag.TEAL), true, 540),
            ),
        ),
    )

    /** 今日菜市支持交易的 14 种作物。 */
    val MARKET_CROPS: List<CropDef> = ALL_CROPS.filter { it.inCropMarket }

    val ALL_FRUIT_IDS: Set<Int> = ALL_CROPS.flatMap { crop -> crop.fruits.map { it.id } }.toSet()
    val ALL_RADIANT_IDS: Set<Int> = ALL_CROPS.flatMap { crop -> crop.mutants.map { it.fruitId } }.toSet()
    val TOTAL_FRUIT_COUNT: Int = ALL_FRUIT_IDS.size
    val TOTAL_RADIANT_COUNT: Int = ALL_RADIANT_IDS.size

    private val bySeedMap: Map<Int, CropDef> = ALL_CROPS.associateBy { it.seedId }
    private val byNameMap: Map<String, CropDef> = ALL_CROPS.associateBy { it.name }
    private val byFruitMap: Map<Int, Pair<CropDef, CropFruitEntry>> = buildMap {
        for (crop in ALL_CROPS) {
            for (fruit in crop.fruits) {
                put(fruit.id, crop to fruit)
            }
        }
    }

    /** 6 种诱变颜色标签的周边植物清单（核验自 `cropPlantingData.ts::MUTANT_COLOR_TAGS`）。 */
    val MUTANT_COLOR_TAGS: List<MutantColorTagInfo> = listOf(
        MutantColorTagInfo(
            tag = MutantColorTag.RED,
            flowers = listOf(
                "粉月季", "粉紫罗兰", "红向日葵", "红帝王花", "红朱顶红", "红美人蕉",
                "红冰凌花", "红矮牵牛", "黑绒百合", "淡粉雏菊", "黑绒月季", "淡粉小丽花",
                "嫣紫小丽花", "奶桃小丽花", "炽霞帝王花", "绮霞大花马齿苋",
            ),
            treesAndBushes = listOf("杜鹃花丛", "禾夏花树", "沙漠玫瑰丛", "南天竹丛"),
            crops = listOf(
                "奇异小麦", "番茄", "奇异番茄", "丰硕番茄", "奇异水稻", "奇异土豆",
                "奇异菠萝", "辣椒", "丰硕辣椒", "草莓", "奇异草莓", "丰硕草莓",
                "奇异胡萝卜", "火龙果", "丰硕火龙果", "奇异蓝莓",
            ),
            flowerLinks = listOf(
                CropFlowerLink(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK),
                CropFlowerLink(FlowerFamilyId.VIOLET, FlowerColorId.PINK),
                CropFlowerLink(FlowerFamilyId.SUNFLOWER, FlowerColorId.RED),
                CropFlowerLink(FlowerFamilyId.KING_PROTEA, FlowerColorId.RED),
                CropFlowerLink(FlowerFamilyId.AMARYLLIS, FlowerColorId.RED),
                CropFlowerLink(FlowerFamilyId.CANNA, FlowerColorId.RED),
                CropFlowerLink(FlowerFamilyId.DAISY, FlowerColorId.PASTEL_PINK),
                CropFlowerLink(FlowerFamilyId.KING_PROTEA, FlowerColorId.SUNSET),
                CropFlowerLink(FlowerFamilyId.PORTULACA, FlowerColorId.SUNSET),
            ),
        ),
        MutantColorTagInfo(
            tag = MutantColorTag.YELLOW,
            flowers = listOf(
                "黄百合", "黄雏菊", "黄小丽花", "橙小丽花", "黄向日葵", "橘朱顶红",
                "橙美人蕉", "黄美人蕉", "黄大花马齿苋", "黄风铃草", "橙冰凌花", "灿黄百合",
                "奶黄月季", "奶黄小丽花", "炽霞帝王花", "绮霞大花马齿苋",
            ),
            treesAndBushes = listOf("银杏树", "塔法花树", "鹤望兰丛", "南天竹丛苗", "小南天竹丛", "南天竹丛"),
            crops = listOf(
                "小麦", "丰硕小麦", "奇异百香果", "甜瓜", "奇异甜瓜", "丰硕甜瓜",
                "水稻", "丰硕水稻", "土豆", "丰硕土豆", "菠萝", "丰硕菠萝",
                "奇异辣椒", "玉米", "丰硕玉米", "奇异黄瓜", "胡萝卜", "丰硕胡萝卜",
                "大蒜", "丰硕大蒜", "奇异火龙果",
            ),
            flowerLinks = listOf(
                CropFlowerLink(FlowerFamilyId.LILY, FlowerColorId.YELLOW),
                CropFlowerLink(FlowerFamilyId.DAISY, FlowerColorId.YELLOW),
                CropFlowerLink(FlowerFamilyId.DAHLIA, FlowerColorId.YELLOW),
                CropFlowerLink(FlowerFamilyId.SUNFLOWER, FlowerColorId.YELLOW),
                CropFlowerLink(FlowerFamilyId.AMARYLLIS, FlowerColorId.ORANGE),
                CropFlowerLink(FlowerFamilyId.CANNA, FlowerColorId.YELLOW),
                CropFlowerLink(FlowerFamilyId.KING_PROTEA, FlowerColorId.SUNSET),
                CropFlowerLink(FlowerFamilyId.PORTULACA, FlowerColorId.SUNSET),
            ),
        ),
        MutantColorTagInfo(
            tag = MutantColorTag.GREEN,
            flowers = listOf("绿向日葵", "青夏雏菊", "青夏朱顶红"),
            treesAndBushes = listOf(
                "山莓丛", "杉树", "中灌木丛", "大灌木丛", "超大灌木丛",
                "灌木丛", "苹果树", "小灌木丛", "栀子花丛苗", "小栀子花丛",
            ),
            crops = listOf("甜瓜", "奇异甜瓜", "丰硕甜瓜", "卷心菜", "丰硕卷心菜", "黄瓜", "丰硕黄瓜"),
            flowerLinks = listOf(
                CropFlowerLink(FlowerFamilyId.SUNFLOWER, FlowerColorId.GREEN),
                CropFlowerLink(FlowerFamilyId.DAISY, FlowerColorId.LIME),
                CropFlowerLink(FlowerFamilyId.AMARYLLIS, FlowerColorId.LIME),
            ),
        ),
        MutantColorTagInfo(
            tag = MutantColorTag.TEAL,
            flowers = listOf("青风铃草", "青百合", "青雏菊", "青月季", "青小丽花", "青紫罗兰"),
            treesAndBushes = emptyList(),
            crops = emptyList(),
            flowerLinks = listOf(
                CropFlowerLink(FlowerFamilyId.BELLFLOWER, FlowerColorId.TEAL),
                CropFlowerLink(FlowerFamilyId.LILY, FlowerColorId.TEAL),
                CropFlowerLink(FlowerFamilyId.DAISY, FlowerColorId.TEAL),
                CropFlowerLink(FlowerFamilyId.MOON_ROSE, FlowerColorId.TEAL),
                CropFlowerLink(FlowerFamilyId.DAHLIA, FlowerColorId.TEAL),
                CropFlowerLink(FlowerFamilyId.VIOLET, FlowerColorId.TEAL),
            ),
        ),
        MutantColorTagInfo(
            tag = MutantColorTag.BLUE,
            flowers = listOf(
                "蓝月季", "蓝百子莲", "堇紫雏菊", "淡蓝风铃草", "嫣夜紫罗兰",
                "蓝白百子莲", "摇蓝百子莲", "浅蓝冰凌花", "寒霜冰凌花", "浅蓝矮牵牛",
            ),
            treesAndBushes = emptyList(),
            crops = listOf("蓝莓", "丰硕蓝莓"),
            flowerLinks = listOf(
                CropFlowerLink(FlowerFamilyId.MOON_ROSE, FlowerColorId.BLUE),
                CropFlowerLink(FlowerFamilyId.AGAPANTHUS, FlowerColorId.BLUE),
                CropFlowerLink(FlowerFamilyId.DAISY, FlowerColorId.DEEP_VIOLET),
                CropFlowerLink(FlowerFamilyId.BELLFLOWER, FlowerColorId.SKY_BLUE),
                CropFlowerLink(FlowerFamilyId.VIOLET, FlowerColorId.TWILIGHT),
                CropFlowerLink(FlowerFamilyId.AGAPANTHUS, FlowerColorId.BLUE_AND_WHITE),
                CropFlowerLink(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.SKY_BLUE),
            ),
        ),
        MutantColorTagInfo(
            tag = MutantColorTag.PURPLE,
            flowers = listOf(
                "紫罗兰", "紫帝王花", "紫大花马齿苋", "紫百子莲", "紫矮牵牛",
                "紫霞百合", "堇紫雏菊", "紫霞月季", "嫣紫小丽花", "星漫风铃草",
                "嫣夜紫罗兰", "星什紫罗兰", "黑绒百子莲", "浅紫矮牵牛",
            ),
            treesAndBushes = emptyList(),
            crops = listOf(
                "百香果", "丰硕百香果", "奇异卷心菜", "奇异玉米",
                "茄子", "奇异茄子", "丰硕茄子", "奇异大蒜",
            ),
            flowerLinks = listOf(
                CropFlowerLink(FlowerFamilyId.VIOLET, FlowerColorId.PURPLE),
                CropFlowerLink(FlowerFamilyId.KING_PROTEA, FlowerColorId.PURPLE),
                CropFlowerLink(FlowerFamilyId.PORTULACA, FlowerColorId.PURPLE),
                CropFlowerLink(FlowerFamilyId.AGAPANTHUS, FlowerColorId.PURPLE),
                CropFlowerLink(FlowerFamilyId.LILY, FlowerColorId.MAUVE),
                CropFlowerLink(FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE),
            ),
        ),
    )

    private val colorTagInfoMap: Map<MutantColorTag, MutantColorTagInfo> =
        MUTANT_COLOR_TAGS.associateBy { it.tag }

    /** 种植能力 1–12 级成长路线表（核验自 `BCropPlantLevelCfg` / `BCropPlantIssueCfg` / `BCropPlantRightsCfg`）。 */
    val PLANTING_LEVELS: List<PlantingLevelDef> = listOf(
        PlantingLevelDef(
            level = 1,
            maxFertilizerBags = 15,
            requirementsZh = listOf("露卡树升至 2 级"),
            requirementsTw = listOf("露卡樹升至 2 級"),
            requirementsEn = listOf("Upgrade Luca Tree to Lv.2"),
            unlocksZh = listOf("解锁奇异 / 丰硕果苗", "解锁水稻、辣椒种子", "单次堆肥上限 15→20 袋"),
            unlocksTw = listOf("解鎖奇異 / 豐碩果苗", "解鎖水稻、辣椒種子", "單次堆肥上限 15→20 袋"),
            unlocksEn = listOf("Unlock Alien & Giant crops", "Unlock Rice & Chili seeds", "Compost cap 15→20 bags"),
        ),
        PlantingLevelDef(
            level = 2,
            maxFertilizerBags = 20,
            requirementsZh = listOf("累计收获作物 20 株"),
            requirementsTw = listOf("累計收穫作物 20 株"),
            requirementsEn = listOf("Harvest 20 crops"),
            unlocksZh = listOf("解锁肥料桶 & 硕果累累肥", "解锁小麦、番茄种子", "单次堆肥上限 20→25 袋"),
            unlocksTw = listOf("解鎖肥料桶 & 碩果累累肥", "解鎖小麥、番茄種子", "單次堆肥上限 20→25 袋"),
            unlocksEn = listOf("Unlock Fertilizer Bin & Prolific Fertilizer", "Unlock Wheat & Tomato seeds", "Compost cap 20→25 bags"),
        ),
        PlantingLevelDef(
            level = 3,
            maxFertilizerBags = 25,
            requirementsZh = listOf("累计收获作物 40 株"),
            requirementsTw = listOf("累計收穫作物 40 株"),
            requirementsEn = listOf("Harvest 40 crops"),
            unlocksZh = listOf("解锁精品提质肥", "解锁土豆、胡萝卜、菠萝种子", "单次堆肥上限 25→30 袋"),
            unlocksTw = listOf("解鎖精品提質肥", "解鎖土豆、胡蘿蔔、菠蘿種子", "單次堆肥上限 25→30 袋"),
            unlocksEn = listOf("Unlock Superior Fertilizer", "Unlock Potato, Carrot & Pineapple seeds", "Compost cap 25→30 bags"),
        ),
        PlantingLevelDef(
            level = 4,
            maxFertilizerBags = 30,
            requirementsZh = listOf("累计收获作物 40 株", "收获奇异作物 2 株"),
            requirementsTw = listOf("累計收穫作物 40 株", "收穫奇異作物 2 株"),
            requirementsEn = listOf("Harvest 40 crops", "Harvest 2 Alien crops"),
            unlocksZh = listOf("解锁甜瓜、玉米种子", "单次堆肥上限 30→35 袋"),
            unlocksTw = listOf("解鎖甜瓜、玉米種子", "單次堆肥上限 30→35 袋"),
            unlocksEn = listOf("Unlock Melon & Corn seeds", "Compost cap 30→35 bags"),
        ),
        PlantingLevelDef(
            level = 5,
            maxFertilizerBags = 35,
            requirementsZh = listOf("累计收获作物 40 株", "收获丰硕作物 2 株"),
            requirementsTw = listOf("累計收穫作物 40 株", "收穫豐碩作物 2 株"),
            requirementsEn = listOf("Harvest 40 crops", "Harvest 2 Giant crops"),
            unlocksZh = listOf("解锁速生促根肥", "解锁卷心菜、茄子种子", "单次堆肥上限 35→40 袋"),
            unlocksTw = listOf("解鎖速生促根肥", "解鎖捲心菜、茄子種子", "單次堆肥上限 35→40 袋"),
            unlocksEn = listOf("Unlock Fast-Grow Fertilizer", "Unlock Cabbage & Eggplant seeds", "Compost cap 35→40 bags"),
        ),
        PlantingLevelDef(
            level = 6,
            maxFertilizerBags = 40,
            requirementsZh = listOf("累计收获作物 60 株"),
            requirementsTw = listOf("累計收穫作物 60 株"),
            requirementsEn = listOf("Harvest 60 crops"),
            unlocksZh = listOf("解锁梦幻果王（2×2 丰硕+奇异）", "解锁黄瓜、草莓种子", "单次堆肥上限 40→45 袋"),
            unlocksTw = listOf("解鎖夢幻果王（2×2 豐碩+奇異）", "解鎖黃瓜、草莓種子", "單次堆肥上限 40→45 袋"),
            unlocksEn = listOf("Unlock Dreamcrown crops (2×2 Giant + Alien)", "Unlock Cucumber & Strawberry seeds", "Compost cap 40→45 bags"),
        ),
        PlantingLevelDef(
            level = 7,
            maxFertilizerBags = 45,
            requirementsZh = listOf("累计收获作物 180 株"),
            requirementsTw = listOf("累計收穫作物 180 株"),
            requirementsEn = listOf("Harvest 180 crops"),
            unlocksZh = listOf("单次堆肥上限 45→50 袋"),
            unlocksTw = listOf("單次堆肥上限 45→50 袋"),
            unlocksEn = listOf("Compost cap 45→50 bags"),
        ),
        PlantingLevelDef(
            level = 8,
            maxFertilizerBags = 50,
            requirementsZh = listOf("累计收获作物 180 株", "收获奇异作物 5 株"),
            requirementsTw = listOf("累計收穫作物 180 株", "收穫奇異作物 5 株"),
            requirementsEn = listOf("Harvest 180 crops", "Harvest 5 Alien crops"),
            unlocksZh = listOf("单次堆肥上限 50→55 袋"),
            unlocksTw = listOf("單次堆肥上限 50→55 袋"),
            unlocksEn = listOf("Compost cap 50→55 bags"),
        ),
        PlantingLevelDef(
            level = 9,
            maxFertilizerBags = 55,
            requirementsZh = listOf("累计收获作物 250 株", "累计施肥 80 次"),
            requirementsTw = listOf("累計收穫作物 250 株", "累計施肥 80 次"),
            requirementsEn = listOf("Harvest 250 crops", "Fertilize 80 times"),
            unlocksZh = listOf("单次堆肥上限 55→60 袋"),
            unlocksTw = listOf("單次堆肥上限 55→60 袋"),
            unlocksEn = listOf("Compost cap 55→60 bags"),
        ),
        PlantingLevelDef(
            level = 10,
            maxFertilizerBags = 60,
            requirementsZh = listOf("累计收获作物 300 株", "累计施肥 100 次"),
            requirementsTw = listOf("累計收穫作物 300 株", "累計施肥 100 次"),
            requirementsEn = listOf("Harvest 300 crops", "Fertilize 100 times"),
            unlocksZh = listOf("单次堆肥上限 60→65 袋"),
            unlocksTw = listOf("單次堆肥上限 60→65 袋"),
            unlocksEn = listOf("Compost cap 60→65 bags"),
        ),
        PlantingLevelDef(
            level = 11,
            maxFertilizerBags = 65,
            requirementsZh = listOf("收获奇异作物 10 株", "收获丰硕作物 10 株"),
            requirementsTw = listOf("收穫奇異作物 10 株", "收穫豐碩作物 10 株"),
            requirementsEn = listOf("Harvest 10 Alien crops", "Harvest 10 Giant crops"),
            unlocksZh = listOf("单次堆肥上限 65→70 袋"),
            unlocksTw = listOf("單次堆肥上限 65→70 袋"),
            unlocksEn = listOf("Compost cap 65→70 bags"),
        ),
        PlantingLevelDef(
            level = 12,
            maxFertilizerBags = 75,
            requirementsZh = listOf("累计收获作物 350 株", "收获金色/果王作物 1 株"),
            requirementsTw = listOf("累計收穫作物 350 株", "收穫金色/果王作物 1 株"),
            requirementsEn = listOf("Harvest 350 crops", "Harvest 1 Gold / King crop"),
            unlocksZh = listOf("解锁 68 种焕彩果王（含 17 种稀有材质）", "称号：田下老农", "单次堆肥上限 70→75 袋"),
            unlocksTw = listOf("解鎖 68 種煥彩果王（含 17 種稀有材質）", "稱號：田下老農", "單次堆肥上限 70→75 袋"),
            unlocksEn = listOf("Unlock all 68 Radiant King crops (incl. 17 Material variants)", "Title: Master Farmer", "Compost cap 70→75 bags"),
        ),
    )

    fun bySeedId(seedId: Int): CropDef? = bySeedMap[seedId]

    fun byName(name: String): CropDef? = byNameMap[name.trim()]

    fun byFruitId(fruitId: Int): Pair<CropDef, CropFruitEntry>? = byFruitMap[fruitId]

    fun colorTagInfo(tag: MutantColorTag): MutantColorTagInfo =
        colorTagInfoMap[tag] ?: MUTANT_COLOR_TAGS.first()

    fun plantingLevel(level: Int): PlantingLevelDef {
        val clamped = level.coerceIn(1, PLANTING_LEVELS.size)
        return PLANTING_LEVELS[clamped - 1]
    }

    /**
     * 按关键词与拼音检索农作物：覆盖简体名、繁体名、英文名、种子名与全部 9 种果实形态名。
     */
    fun searchCrops(
        query: String,
        textMatcher: (candidate: String, query: String) -> Boolean = PinyinSearch::matches,
    ): List<CropDef> {
        val trimmed = query.trim()
        if (trimmed.isEmpty()) return ALL_CROPS
        return ALL_CROPS.filter { crop ->
            textMatcher(crop.name, trimmed) ||
                textMatcher(crop.enName, trimmed) ||
                textMatcher(crop.twName, trimmed) ||
                textMatcher(crop.seedName, trimmed) ||
                crop.fruits.any { fruit ->
                    textMatcher(fruit.name, trimmed) || textMatcher(fruit.enName, trimmed)
                }
        }
    }

    /**
     * 解析可用指定农作物制作的菜谱列表（语义对齐上游 `handbookCrops.ts::recipesForCrop`）：
     * - 优先匹配 `CookingDetailsCatalog.slotItems` 中明确收录该作物果实 ID 的菜谱；
     * - 同时兼容无详情条目时按 `ingredientTag` 与大类标签（`any_veg`/`any_fruit`/`any_grain` 等）匹配；
     * - 明确点名该作物的专属菜谱优先排在前面，其次按菜谱品质与名称排序。
     */
    fun recipesForCrop(
        seedId: Int,
        recipes: List<CookingRecipe>,
        detailsCatalog: CookingDetailsCatalog = CookingDetailsCatalog.EMPTY,
    ): List<CookingRecipe> {
        val crop = bySeedId(seedId) ?: return emptyList()
        if (recipes.isEmpty()) return emptyList()
        val fruitIdStrings = crop.fruits.mapTo(HashSet(crop.fruits.size)) { it.id.toString() }
        val expandedTags = buildSet {
            add(crop.ingredientTag)
            addAll(crop.pantryCategories)
        }
        val matched = ArrayList<Pair<Boolean, CookingRecipe>>()
        for (recipe in recipes) {
            val explicitMatch = recipe.ingredients.any { slot -> crop.ingredientTag in slot.accepts }
            val detail = detailsCatalog.detailForRecipe(recipe.name)
            val detailMatch = detail?.slotItems?.any { slotIds ->
                slotIds.any { id -> id in fruitIdStrings }
            } == true
            val categoryFallback = detail == null && recipe.ingredients.any { slot ->
                slot.accepts.any { tag -> tag in expandedTags }
            }
            if (explicitMatch || detailMatch || categoryFallback) {
                matched.add(explicitMatch to recipe)
            }
        }
        return matched
            .sortedWith(
                compareByDescending<Pair<Boolean, CookingRecipe>> { it.first }
                    .thenByDescending { it.second.quality.rank }
                    .thenBy { it.second.name },
            )
            .map { it.second }
    }
}
