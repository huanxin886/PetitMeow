package com.aliothmoon.maafw.flower

import java.util.Locale

/**
 * 鲜花染发 10 大基础色系（对齐上游 `client/src/catalog/dyeLookup.ts` 与 PR #1341）。
 * 染发色系独立于花朵外观色与杂交色；[swatchHex] 为高辨识度色卡标识色。
 */
enum class DyeColor(val id: String, val swatchHex: Long) {
    WHITE("white", 0xFFFFFFFF),
    RED("red", 0xFFEF565F),
    PINK("pink", 0xFFF794BF),
    PURPLE("purple", 0xFFA273E0),
    BLUE("blue", 0xFF5286E8),
    CYAN("cyan", 0xFF4BD3D8),
    GREEN("green", 0xFF67BC72),
    YELLOW("yellow", 0xFFF5CF50),
    ORANGE("orange", 0xFFF79842),
    BLACK("black", 0xFF272936),
    ;

    companion object {
        private val byId = entries.associateBy { it.id }

        fun fromId(id: String?): DyeColor? = id?.trim()?.lowercase(Locale.ROOT)?.let(byId::get)
    }
}

/** 单条染发配色配方：无序组合 `a + b -> result`（同色无配方，共 45 组）。 */
data class DyeRecipe(
    val a: DyeColor,
    val b: DyeColor,
    val result: DyeColor,
)

/** 单种鲜花的染发素材规格（含双色花双色分组、每次所需朵数与品质/售价）。 */
data class DyeFlower(
    val sourceId: String,
    val family: FlowerFamilyId,
    val color: FlowerColorId,
    val colors: List<DyeColor>,
    val cost: Int,
    val price: Int,
    val quality: String,
)

/** 按染发用色查询鲜花时的排序策略（与上游 `getFlowersByDyeColor` 对齐）。 */
enum class DyeFlowerOrder {
    COST,
    SINGLE_FIRST,
}

/**
 * 《星布谷地》花卉染色矩阵与染发双向速查纯数据目录（PR #1341）。
 *
 * 数据源自上游 `client/src/data/handbook/flowerHairDye.json` 与 `client/src/catalog/dyeLookup.ts`：
 * - 10 种染发色系 × 6 档参考色调；
 * - 45 组无序配色配方（构成 10×10 对称矩阵，对角线无配方）；
 * - 全部 93 种鲜花的染发用色（双色花同时归属两个色系）及按售价推导的每次消耗朵数。
 */
object FlowerDyeCatalog {

    private data class DyeFlowerSpec(
        val sourceId: String,
        val family: FlowerFamilyId,
        val color: FlowerColorId,
        val colors: List<DyeColor>,
        val defaultPrice: Int,
        val defaultQuality: String,
    )

    val DYE_COLORS: List<DyeColor> = DyeColor.entries

    /** 每种发色对应的 6 档参考色调 HEX（与 Gameta 染发色卡顺序一致）。 */
    val DYE_SHADES: Map<DyeColor, List<Long>> = mapOf(
        DyeColor.WHITE to listOf(0xFFEBEDF1, 0xFFB8DFDC, 0xFFEAB5B2, 0xFF958A78, 0xFFA8B1AD, 0xFF7C7179),
        DyeColor.RED to listOf(0xFF9A3F52, 0xFFE56D65, 0xFF752028, 0xFFB44537, 0xFFB75656, 0xFF601D18),
        DyeColor.PINK to listOf(0xFFE088A3, 0xFFEF8E97, 0xFFB93B5B, 0xFFF58DA4, 0xFFE28A7C, 0xFFD25C79),
        DyeColor.PURPLE to listOf(0xFF7D5D94, 0xFF61519A, 0xFF946DA0, 0xFFC1B5D6, 0xFF97819F, 0xFF442747),
        DyeColor.BLUE to listOf(0xFF397A8B, 0xFF7A86C6, 0xFF98CFDC, 0xFF679BBF, 0xFF293E5D, 0xFF7891B7),
        DyeColor.CYAN to listOf(0xFF277164, 0xFF65B0A6, 0xFF659B9E, 0xFF26544B, 0xFF8ABC9E, 0xFF4A7D7F),
        DyeColor.GREEN to listOf(0xFF658526, 0xFF81AB67, 0xFFBAC554, 0xFFA4D6A5, 0xFF5E8148, 0xFF3D5432),
        DyeColor.YELLOW to listOf(0xFFE4BE7B, 0xFFE0C05C, 0xFFF7EFC4, 0xFFE3B85E, 0xFFCF9D4B, 0xFFAD9641),
        DyeColor.ORANGE to listOf(0xFFDD884B, 0xFFE7A972, 0xFFC86742, 0xFFE68A6A, 0xFF885C3B, 0xFFB16A52),
        DyeColor.BLACK to listOf(0xFF59403F, 0xFF3A3829, 0xFF442A27, 0xFF3C271E, 0xFF4E4852, 0xFF453B35),
    )

    /** 对照表坐标轴展示用的各色代表花朵 `sourceId`。 */
    val AXIS_EXAMPLE_SOURCE_IDS: Map<DyeColor, String> = mapOf(
        DyeColor.WHITE to "lily-bai",
        DyeColor.RED to "protea-hong",
        DyeColor.PINK to "rose-fen",
        DyeColor.PURPLE to "stock-zi",
        DyeColor.BLUE to "rose-lan",
        DyeColor.CYAN to "lily-qing",
        DyeColor.GREEN to "sunflower-lv",
        DyeColor.YELLOW to "sunflower-huang",
        DyeColor.ORANGE to "amaryllis-ju",
        DyeColor.BLACK to "lily-heirong",
    )

    /** 按鲜花单朵回收价映射每次染发所需花朵数量（2->30, 12->3, 48->2, 240->1）。 */
    private val COST_BY_PRICE: Map<Int, Int> = mapOf(
        2 to 30,
        12 to 3,
        48 to 2,
        240 to 1,
    )

    /** 全部 45 组无序染发配色配方。 */
    val RECIPES: List<DyeRecipe> = listOf(
        DyeRecipe(DyeColor.WHITE, DyeColor.RED, DyeColor.PINK),
        DyeRecipe(DyeColor.WHITE, DyeColor.PINK, DyeColor.ORANGE),
        DyeRecipe(DyeColor.WHITE, DyeColor.PURPLE, DyeColor.PINK),
        DyeRecipe(DyeColor.WHITE, DyeColor.BLUE, DyeColor.CYAN),
        DyeRecipe(DyeColor.WHITE, DyeColor.CYAN, DyeColor.BLUE),
        DyeRecipe(DyeColor.WHITE, DyeColor.GREEN, DyeColor.CYAN),
        DyeRecipe(DyeColor.WHITE, DyeColor.YELLOW, DyeColor.ORANGE),
        DyeRecipe(DyeColor.WHITE, DyeColor.ORANGE, DyeColor.PINK),
        DyeRecipe(DyeColor.WHITE, DyeColor.BLACK, DyeColor.CYAN),
        DyeRecipe(DyeColor.RED, DyeColor.PINK, DyeColor.ORANGE),
        DyeRecipe(DyeColor.RED, DyeColor.PURPLE, DyeColor.BLACK),
        DyeRecipe(DyeColor.RED, DyeColor.BLUE, DyeColor.PURPLE),
        DyeRecipe(DyeColor.RED, DyeColor.CYAN, DyeColor.WHITE),
        DyeRecipe(DyeColor.RED, DyeColor.GREEN, DyeColor.ORANGE),
        DyeRecipe(DyeColor.RED, DyeColor.YELLOW, DyeColor.ORANGE),
        DyeRecipe(DyeColor.RED, DyeColor.ORANGE, DyeColor.YELLOW),
        DyeRecipe(DyeColor.RED, DyeColor.BLACK, DyeColor.PURPLE),
        DyeRecipe(DyeColor.PINK, DyeColor.PURPLE, DyeColor.RED),
        DyeRecipe(DyeColor.PINK, DyeColor.BLUE, DyeColor.PURPLE),
        DyeRecipe(DyeColor.PINK, DyeColor.CYAN, DyeColor.PURPLE),
        DyeRecipe(DyeColor.PINK, DyeColor.GREEN, DyeColor.ORANGE),
        DyeRecipe(DyeColor.PINK, DyeColor.YELLOW, DyeColor.ORANGE),
        DyeRecipe(DyeColor.PINK, DyeColor.ORANGE, DyeColor.RED),
        DyeRecipe(DyeColor.PINK, DyeColor.BLACK, DyeColor.RED),
        DyeRecipe(DyeColor.PURPLE, DyeColor.BLUE, DyeColor.CYAN),
        DyeRecipe(DyeColor.PURPLE, DyeColor.CYAN, DyeColor.BLUE),
        DyeRecipe(DyeColor.PURPLE, DyeColor.GREEN, DyeColor.BLACK),
        DyeRecipe(DyeColor.PURPLE, DyeColor.YELLOW, DyeColor.BLACK),
        DyeRecipe(DyeColor.PURPLE, DyeColor.ORANGE, DyeColor.RED),
        DyeRecipe(DyeColor.PURPLE, DyeColor.BLACK, DyeColor.RED),
        DyeRecipe(DyeColor.BLUE, DyeColor.CYAN, DyeColor.GREEN),
        DyeRecipe(DyeColor.BLUE, DyeColor.GREEN, DyeColor.CYAN),
        DyeRecipe(DyeColor.BLUE, DyeColor.YELLOW, DyeColor.GREEN),
        DyeRecipe(DyeColor.BLUE, DyeColor.ORANGE, DyeColor.BLACK),
        DyeRecipe(DyeColor.BLUE, DyeColor.BLACK, DyeColor.CYAN),
        DyeRecipe(DyeColor.CYAN, DyeColor.GREEN, DyeColor.BLUE),
        DyeRecipe(DyeColor.CYAN, DyeColor.YELLOW, DyeColor.GREEN),
        DyeRecipe(DyeColor.CYAN, DyeColor.ORANGE, DyeColor.YELLOW),
        DyeRecipe(DyeColor.CYAN, DyeColor.BLACK, DyeColor.BLUE),
        DyeRecipe(DyeColor.GREEN, DyeColor.YELLOW, DyeColor.CYAN),
        DyeRecipe(DyeColor.GREEN, DyeColor.ORANGE, DyeColor.YELLOW),
        DyeRecipe(DyeColor.GREEN, DyeColor.BLACK, DyeColor.CYAN),
        DyeRecipe(DyeColor.YELLOW, DyeColor.ORANGE, DyeColor.RED),
        DyeRecipe(DyeColor.YELLOW, DyeColor.BLACK, DyeColor.GREEN),
        DyeRecipe(DyeColor.ORANGE, DyeColor.BLACK, DyeColor.RED),
    )

    private val matrix: Map<DyeColor, Map<DyeColor, DyeColor>> = buildMap {
        val mutable = DyeColor.entries.associateWith { LinkedHashMap<DyeColor, DyeColor>() }
        for (recipe in RECIPES) {
            mutable.getValue(recipe.a)[recipe.b] = recipe.result
            mutable.getValue(recipe.b)[recipe.a] = recipe.result
        }
        for ((k, v) in mutable) {
            put(k, v.toMap())
        }
    }

    /** 全部 93 种鲜花与 `flower_details.json` `sourceId` 一一对齐的染发色系表。 */
    private val FLOWER_SPECS: List<DyeFlowerSpec> = listOf(
        DyeFlowerSpec("lily-huang", FlowerFamilyId.LILY, FlowerColorId.YELLOW, listOf(DyeColor.YELLOW), 2, "common"),
        DyeFlowerSpec("lily-bai", FlowerFamilyId.LILY, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("lily-qing", FlowerFamilyId.LILY, FlowerColorId.TEAL, listOf(DyeColor.CYAN), 2, "common"),
        DyeFlowerSpec("lily-canhuang", FlowerFamilyId.LILY, FlowerColorId.GOLDEN_YELLOW, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("lily-zixia", FlowerFamilyId.LILY, FlowerColorId.MAUVE, listOf(DyeColor.PURPLE), 12, "blue"),
        DyeFlowerSpec("lily-heirong", FlowerFamilyId.LILY, FlowerColorId.BLACK_VELVET, listOf(DyeColor.RED, DyeColor.BLACK), 48, "purple"),
        DyeFlowerSpec("amaryllis-bai", FlowerFamilyId.AMARYLLIS, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("amaryllis-hong", FlowerFamilyId.AMARYLLIS, FlowerColorId.RED, listOf(DyeColor.RED), 2, "common"),
        DyeFlowerSpec("amaryllis-ju", FlowerFamilyId.AMARYLLIS, FlowerColorId.ORANGE, listOf(DyeColor.ORANGE), 2, "common"),
        DyeFlowerSpec("amaryllis-naitao", FlowerFamilyId.AMARYLLIS, FlowerColorId.BLUSH, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("amaryllis-quehuang", FlowerFamilyId.AMARYLLIS, FlowerColorId.CANARY, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("amaryllis-qingxia", FlowerFamilyId.AMARYLLIS, FlowerColorId.LIME, listOf(DyeColor.WHITE, DyeColor.GREEN), 48, "purple"),
        DyeFlowerSpec("daisy-bai", FlowerFamilyId.DAISY, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("daisy-huang", FlowerFamilyId.DAISY, FlowerColorId.YELLOW, listOf(DyeColor.YELLOW), 2, "common"),
        DyeFlowerSpec("daisy-qing", FlowerFamilyId.DAISY, FlowerColorId.TEAL, listOf(DyeColor.CYAN), 2, "common"),
        DyeFlowerSpec("daisy-xiangbin", FlowerFamilyId.DAISY, FlowerColorId.PASTEL_PINK, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("daisy-qingxia", FlowerFamilyId.DAISY, FlowerColorId.LIME, listOf(DyeColor.GREEN), 12, "blue"),
        DyeFlowerSpec("daisy-jinzi", FlowerFamilyId.DAISY, FlowerColorId.DEEP_VIOLET, listOf(DyeColor.BLUE, DyeColor.PURPLE), 48, "purple"),
        DyeFlowerSpec("rose-fen", FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK, listOf(DyeColor.PINK), 2, "common"),
        DyeFlowerSpec("rose-lan", FlowerFamilyId.MOON_ROSE, FlowerColorId.BLUE, listOf(DyeColor.BLUE), 2, "common"),
        DyeFlowerSpec("rose-qing", FlowerFamilyId.MOON_ROSE, FlowerColorId.TEAL, listOf(DyeColor.CYAN), 2, "common"),
        DyeFlowerSpec("rose-naihuang", FlowerFamilyId.MOON_ROSE, FlowerColorId.CREAM, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("rose-zixia", FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE, listOf(DyeColor.PURPLE), 12, "blue"),
        DyeFlowerSpec("rose-heirong", FlowerFamilyId.MOON_ROSE, FlowerColorId.BLACK_VELVET, listOf(DyeColor.RED, DyeColor.BLACK), 48, "purple"),
        DyeFlowerSpec("protea-bai", FlowerFamilyId.KING_PROTEA, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("protea-zi", FlowerFamilyId.KING_PROTEA, FlowerColorId.PURPLE, listOf(DyeColor.PURPLE), 2, "common"),
        DyeFlowerSpec("protea-hong", FlowerFamilyId.KING_PROTEA, FlowerColorId.RED, listOf(DyeColor.RED), 2, "common"),
        DyeFlowerSpec("protea-naitao", FlowerFamilyId.KING_PROTEA, FlowerColorId.BLUSH, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("protea-guicha", FlowerFamilyId.KING_PROTEA, FlowerColorId.RUSSET, listOf(DyeColor.RED), 12, "blue"),
        DyeFlowerSpec("protea-chixia", FlowerFamilyId.KING_PROTEA, FlowerColorId.SUNSET, listOf(DyeColor.YELLOW, DyeColor.RED), 48, "purple"),
        DyeFlowerSpec("sunflower-huang", FlowerFamilyId.SUNFLOWER, FlowerColorId.YELLOW, listOf(DyeColor.YELLOW), 2, "common"),
        DyeFlowerSpec("sunflower-hong", FlowerFamilyId.SUNFLOWER, FlowerColorId.RED, listOf(DyeColor.RED), 2, "common"),
        DyeFlowerSpec("sunflower-lv", FlowerFamilyId.SUNFLOWER, FlowerColorId.GREEN, listOf(DyeColor.GREEN), 2, "common"),
        DyeFlowerSpec("sunflower-chicheng", FlowerFamilyId.SUNFLOWER, FlowerColorId.TANGERINE, listOf(DyeColor.ORANGE), 12, "blue"),
        DyeFlowerSpec("sunflower-naihuang", FlowerFamilyId.SUNFLOWER, FlowerColorId.CREAM, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("sunflower-danfen", FlowerFamilyId.SUNFLOWER, FlowerColorId.PASTEL_PINK, listOf(DyeColor.WHITE, DyeColor.PINK), 48, "purple"),
        DyeFlowerSpec("adonis-bai", FlowerFamilyId.WINTER_ADONIS, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("adonis-hong", FlowerFamilyId.WINTER_ADONIS, FlowerColorId.RED, listOf(DyeColor.RED), 2, "common"),
        DyeFlowerSpec("adonis-cheng", FlowerFamilyId.WINTER_ADONIS, FlowerColorId.ORANGE, listOf(DyeColor.ORANGE), 2, "common"),
        DyeFlowerSpec("adonis-naitao", FlowerFamilyId.WINTER_ADONIS, FlowerColorId.BLUSH, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("adonis-naihuang", FlowerFamilyId.WINTER_ADONIS, FlowerColorId.CREAM, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("adonis-qianlan", FlowerFamilyId.WINTER_ADONIS, FlowerColorId.SKY_BLUE, listOf(DyeColor.BLUE), 48, "purple"),
        DyeFlowerSpec("adonis-hanshuang", FlowerFamilyId.WINTER_ADONIS, FlowerColorId.FROSTWHITE, listOf(DyeColor.WHITE, DyeColor.BLUE), 240, "gold"),
        DyeFlowerSpec("campanula-bai", FlowerFamilyId.BELLFLOWER, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("campanula-huang", FlowerFamilyId.BELLFLOWER, FlowerColorId.YELLOW, listOf(DyeColor.YELLOW), 2, "common"),
        DyeFlowerSpec("campanula-qing", FlowerFamilyId.BELLFLOWER, FlowerColorId.TEAL, listOf(DyeColor.CYAN), 2, "common"),
        DyeFlowerSpec("campanula-qianfen", FlowerFamilyId.BELLFLOWER, FlowerColorId.CORAL, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("campanula-danlan", FlowerFamilyId.BELLFLOWER, FlowerColorId.SKY_BLUE, listOf(DyeColor.BLUE), 12, "blue"),
        DyeFlowerSpec("campanula-feifen", FlowerFamilyId.BELLFLOWER, FlowerColorId.ROSE_PINK, listOf(DyeColor.WHITE, DyeColor.PINK), 48, "purple"),
        DyeFlowerSpec("campanula-xingman", FlowerFamilyId.BELLFLOWER, FlowerColorId.STARLACE, listOf(DyeColor.WHITE, DyeColor.PURPLE), 240, "gold"),
        DyeFlowerSpec("dahlia-huang", FlowerFamilyId.DAHLIA, FlowerColorId.YELLOW, listOf(DyeColor.YELLOW), 2, "common"),
        DyeFlowerSpec("dahlia-qing", FlowerFamilyId.DAHLIA, FlowerColorId.TEAL, listOf(DyeColor.CYAN), 2, "common"),
        DyeFlowerSpec("dahlia-cheng", FlowerFamilyId.DAHLIA, FlowerColorId.ORANGE, listOf(DyeColor.ORANGE), 2, "common"),
        DyeFlowerSpec("dahlia-naihuang", FlowerFamilyId.DAHLIA, FlowerColorId.CREAM, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("dahlia-danfen", FlowerFamilyId.DAHLIA, FlowerColorId.PASTEL_PINK, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("dahlia-naitao", FlowerFamilyId.DAHLIA, FlowerColorId.BLUSH, listOf(DyeColor.WHITE, DyeColor.PINK), 48, "purple"),
        DyeFlowerSpec("dahlia-yanzi", FlowerFamilyId.DAHLIA, FlowerColorId.AMETHYST, listOf(DyeColor.RED, DyeColor.PURPLE), 48, "purple"),
        DyeFlowerSpec("portulaca-bai", FlowerFamilyId.PORTULACA, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("portulaca-zi", FlowerFamilyId.PORTULACA, FlowerColorId.PURPLE, listOf(DyeColor.PURPLE), 2, "common"),
        DyeFlowerSpec("portulaca-yanhong", FlowerFamilyId.PORTULACA, FlowerColorId.FUCHSIA, listOf(DyeColor.RED), 12, "blue"),
        DyeFlowerSpec("portulaca-chicheng", FlowerFamilyId.PORTULACA, FlowerColorId.TANGERINE, listOf(DyeColor.ORANGE), 12, "blue"),
        DyeFlowerSpec("portulaca-naitao", FlowerFamilyId.PORTULACA, FlowerColorId.BLUSH, listOf(DyeColor.WHITE, DyeColor.PINK), 48, "purple"),
        DyeFlowerSpec("portulaca-xiafen", FlowerFamilyId.PORTULACA, FlowerColorId.PINK_SUNSET, listOf(DyeColor.WHITE, DyeColor.PINK), 240, "gold"),
        DyeFlowerSpec("portulaca-chixia", FlowerFamilyId.PORTULACA, FlowerColorId.SUNSET, listOf(DyeColor.YELLOW, DyeColor.RED), 240, "gold"),
        DyeFlowerSpec("portulaca-huang", FlowerFamilyId.PORTULACA, FlowerColorId.YELLOW, listOf(DyeColor.YELLOW), 2, "common"),
        DyeFlowerSpec("canna-hong", FlowerFamilyId.CANNA, FlowerColorId.RED, listOf(DyeColor.RED), 2, "common"),
        DyeFlowerSpec("canna-cheng", FlowerFamilyId.CANNA, FlowerColorId.ORANGE, listOf(DyeColor.ORANGE), 2, "common"),
        DyeFlowerSpec("canna-naitao", FlowerFamilyId.CANNA, FlowerColorId.BLUSH, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("canna-chijin", FlowerFamilyId.CANNA, FlowerColorId.SAFFRON, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("canna-yujin", FlowerFamilyId.CANNA, FlowerColorId.JADE_GOLD, listOf(DyeColor.WHITE, DyeColor.YELLOW), 48, "purple"),
        DyeFlowerSpec("canna-xiangbin", FlowerFamilyId.CANNA, FlowerColorId.CHAMPAGNE, listOf(DyeColor.WHITE, DyeColor.PINK), 240, "gold"),
        DyeFlowerSpec("canna-huang", FlowerFamilyId.CANNA, FlowerColorId.YELLOW, listOf(DyeColor.YELLOW), 2, "common"),
        DyeFlowerSpec("stock-zi", FlowerFamilyId.VIOLET, FlowerColorId.PURPLE, listOf(DyeColor.PURPLE), 2, "common"),
        DyeFlowerSpec("stock-fen", FlowerFamilyId.VIOLET, FlowerColorId.PINK, listOf(DyeColor.PURPLE), 2, "common"),
        DyeFlowerSpec("stock-yanhong", FlowerFamilyId.VIOLET, FlowerColorId.FUCHSIA, listOf(DyeColor.RED), 12, "blue"),
        DyeFlowerSpec("stock-ehuang", FlowerFamilyId.VIOLET, FlowerColorId.PRIMROSE, listOf(DyeColor.YELLOW), 12, "blue"),
        DyeFlowerSpec("stock-yanye", FlowerFamilyId.VIOLET, FlowerColorId.TWILIGHT, listOf(DyeColor.BLUE, DyeColor.PURPLE), 48, "purple"),
        DyeFlowerSpec("stock-heirong", FlowerFamilyId.VIOLET, FlowerColorId.BLACK_VELVET, listOf(DyeColor.WHITE, DyeColor.BLACK), 240, "gold"),
        DyeFlowerSpec("stock-xingshi", FlowerFamilyId.VIOLET, FlowerColorId.NIGHT_STAR, listOf(DyeColor.WHITE, DyeColor.PURPLE), 240, "gold"),
        DyeFlowerSpec("stock-qing", FlowerFamilyId.VIOLET, FlowerColorId.TEAL, listOf(DyeColor.CYAN), 2, "common"),
        DyeFlowerSpec("agapanthus-bai", FlowerFamilyId.AGAPANTHUS, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("agapanthus-zi", FlowerFamilyId.AGAPANTHUS, FlowerColorId.PURPLE, listOf(DyeColor.PURPLE), 2, "common"),
        DyeFlowerSpec("agapanthus-lan", FlowerFamilyId.AGAPANTHUS, FlowerColorId.BLUE, listOf(DyeColor.BLUE), 2, "common"),
        DyeFlowerSpec("agapanthus-naitao", FlowerFamilyId.AGAPANTHUS, FlowerColorId.BLUSH, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("agapanthus-lanbai", FlowerFamilyId.AGAPANTHUS, FlowerColorId.BLUE_AND_WHITE, listOf(DyeColor.BLUE), 12, "blue"),
        DyeFlowerSpec("agapanthus-yaolan", FlowerFamilyId.AGAPANTHUS, FlowerColorId.BABY_BLUE, listOf(DyeColor.WHITE, DyeColor.BLUE), 48, "purple"),
        DyeFlowerSpec("agapanthus-heirong", FlowerFamilyId.AGAPANTHUS, FlowerColorId.BLACK_VELVET, listOf(DyeColor.PURPLE, DyeColor.BLACK), 48, "purple"),
        DyeFlowerSpec("petunia-bai", FlowerFamilyId.PETUNIA, FlowerColorId.WHITE, listOf(DyeColor.WHITE), 2, "common"),
        DyeFlowerSpec("petunia-hong", FlowerFamilyId.PETUNIA, FlowerColorId.RED, listOf(DyeColor.RED), 2, "common"),
        DyeFlowerSpec("petunia-zi", FlowerFamilyId.PETUNIA, FlowerColorId.PURPLE, listOf(DyeColor.PURPLE), 2, "common"),
        DyeFlowerSpec("petunia-qianzi", FlowerFamilyId.PETUNIA, FlowerColorId.LIGHT_PURPLE, listOf(DyeColor.PURPLE), 12, "blue"),
        DyeFlowerSpec("petunia-zhaoyan", FlowerFamilyId.PETUNIA, FlowerColorId.MORNING_GLORY, listOf(DyeColor.PINK), 12, "blue"),
        DyeFlowerSpec("petunia-qianlan", FlowerFamilyId.PETUNIA, FlowerColorId.LIGHT_BLUE, listOf(DyeColor.WHITE, DyeColor.BLUE), 48, "purple"),
    )

    private val defaultFlowers: List<DyeFlower> = FLOWER_SPECS.mapNotNull { spec ->
        val cost = getDyeCost(spec.defaultPrice) ?: return@mapNotNull null
        DyeFlower(
            sourceId = spec.sourceId,
            family = spec.family,
            color = spec.color,
            colors = spec.colors,
            cost = cost,
            price = spec.defaultPrice,
            quality = spec.defaultQuality,
        )
    }

    private val defaultBySourceId: Map<String, DyeFlower> = defaultFlowers.associateBy { it.sourceId }
    private val specByFamilyColor: Map<Pair<FlowerFamilyId, FlowerColorId>, DyeFlowerSpec> =
        FLOWER_SPECS.associateBy { it.family to it.color }

    /** 查询两种染发用色搭配得到的目标发色；同色无配方返回 `null`。 */
    fun getDyeResult(a: DyeColor, b: DyeColor): DyeColor? = matrix[a]?.get(b)

    /** 根据鲜花单朵售价返回每次染发消耗的朵数（2→30、12→3、48→2、240→1）。 */
    fun getDyeCost(price: Int): Int? = COST_BY_PRICE[price]

    /** 返回指定发色的 6 档参考色调 HEX 列表。 */
    fun getDyeShades(color: DyeColor): List<Long> = DYE_SHADES[color].orEmpty()

    /** 返回指定 `sourceId` 的鲜花染发用色列表（双色花返回 2 个色系）。 */
    fun getFlowerDyeColors(sourceId: String): List<DyeColor> =
        defaultBySourceId[sourceId.trim()]?.colors.orEmpty()

    /** 返回指定 `(family, color)` 对应的染发用色列表。 */
    fun getFlowerDyeColors(family: FlowerFamilyId, color: FlowerColorId): List<DyeColor> =
        specByFamilyColor[family to color]?.colors.orEmpty()

    /** 返回指定 `(family, color)` 对应的 `flower_details.json` `sourceId`。 */
    fun resolveSourceId(family: FlowerFamilyId, color: FlowerColorId): String? =
        specByFamilyColor[family to color]?.sourceId

    /** 返回全量 93 种染发鲜花条目；传入运行期 `details` 时优先使用详情中的售价与品质。 */
    fun allDyeFlowers(details: Map<String, FlowerDetailEntry> = emptyMap()): List<DyeFlower> {
        if (details.isEmpty()) return defaultFlowers
        return FLOWER_SPECS.mapNotNull { spec -> buildDyeFlower(spec, details) }
    }

    /** 按 `sourceId` 查找单种染发鲜花条目。 */
    fun getDyeFlower(
        sourceId: String,
        details: Map<String, FlowerDetailEntry> = emptyMap(),
    ): DyeFlower? {
        val clean = sourceId.trim()
        if (details.isEmpty()) return defaultBySourceId[clean]
        val spec = FLOWER_SPECS.firstOrNull { it.sourceId == clean } ?: return null
        return buildDyeFlower(spec, details)
    }

    /** 按 `(family, color)` 查找单种染发鲜花条目。 */
    fun getDyeFlower(
        family: FlowerFamilyId,
        color: FlowerColorId,
        details: Map<String, FlowerDetailEntry> = emptyMap(),
    ): DyeFlower? {
        val spec = specByFamilyColor[family to color] ?: return null
        return if (details.isEmpty()) defaultBySourceId[spec.sourceId] else buildDyeFlower(spec, details)
    }

    /**
     * 按染发用色列出所有可用鲜花：
     * - [DyeFlowerOrder.COST] 按每次消耗朵数升序（稀有省花优先）；
     * - [DyeFlowerOrder.SINGLE_FIRST] 按单色花优先（原花色列表使用）。
     */
    fun getFlowersByDyeColor(
        color: DyeColor,
        order: DyeFlowerOrder = DyeFlowerOrder.COST,
        details: Map<String, FlowerDetailEntry> = emptyMap(),
    ): List<DyeFlower> {
        val matching = allDyeFlowers(details).filter { color in it.colors }
        return when (order) {
            DyeFlowerOrder.COST -> matching.sortedWith(compareBy<DyeFlower> { it.cost }.thenBy { it.colors.size })
            DyeFlowerOrder.SINGLE_FIRST -> matching.sortedWith(compareBy<DyeFlower> { it.colors.size }.thenBy { it.cost })
        }
    }

    /** 查询能染出目标发色的全部无序配色配方。 */
    fun getDyeRecipesByTarget(target: DyeColor): List<DyeRecipe> =
        RECIPES.filter { it.result == target }

    /**
     * 按 1 朵或 2 朵鲜花反查所有可搭配的染发配方（对齐 `dyeLookup.ts::getDyeResultsByFlowers`）：
     * - 每组无序配方仅出现一次，保留指向同一发色的不同颜色组合；
     * - 仅提供 [firstSourceId] 时匹配另一侧任意 10 色。
     */
    fun getDyeResultsByFlowers(firstSourceId: String, secondSourceId: String? = null): List<DyeRecipe> {
        val left = getFlowerDyeColors(firstSourceId)
        if (left.isEmpty()) return emptyList()
        val right = if (secondSourceId == null) DYE_COLORS else getFlowerDyeColors(secondSourceId)
        if (right.isEmpty()) return emptyList()
        return RECIPES.filter { recipe ->
            (recipe.a in left && recipe.b in right) || (recipe.b in left && recipe.a in right)
        }
    }

    /** 关键词搜索染发鲜花（支持中文花名、花系名、色名、`sourceId` 与英文标识）。 */
    fun searchDyeFlowers(
        query: String,
        details: Map<String, FlowerDetailEntry> = emptyMap(),
    ): List<DyeFlower> {
        val all = allDyeFlowers(details)
        val q = query.trim().lowercase(Locale.ROOT)
        if (q.isEmpty()) return all
        return all.filter { flower ->
            val zhFull = FlowerCatalog.getFlowerIconName(flower.family, flower.color).lowercase(Locale.ROOT)
            val zhColor = FlowerCatalog.getFlowerZhColorName(flower.family, flower.color).lowercase(Locale.ROOT)
            val zhFamily = flower.family.zhName.lowercase(Locale.ROOT)
            zhFull.contains(q) ||
                zhColor.contains(q) ||
                zhFamily.contains(q) ||
                flower.sourceId.lowercase(Locale.ROOT).contains(q) ||
                flower.family.id.lowercase(Locale.ROOT).contains(q) ||
                flower.color.id.lowercase(Locale.ROOT).contains(q) ||
                flower.colors.any { it.id.contains(q) }
        }
    }

    private fun buildDyeFlower(
        spec: DyeFlowerSpec,
        details: Map<String, FlowerDetailEntry>,
    ): DyeFlower? {
        val detail = FlowerCatalog.lookupDetail(details, spec.family, spec.color)
        val price = detail?.price?.takeIf { getDyeCost(it) != null } ?: spec.defaultPrice
        val cost = getDyeCost(price) ?: return null
        val quality = detail?.quality?.takeIf { it.isNotBlank() } ?: spec.defaultQuality
        return DyeFlower(
            sourceId = spec.sourceId,
            family = spec.family,
            color = spec.color,
            colors = spec.colors,
            cost = cost,
            price = price,
            quality = quality,
        )
    }
}
