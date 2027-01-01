package com.aliothmoon.maafw.flower

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlin.math.max
import kotlin.math.min

/**
 * 《星布谷地》花朵杂交图鉴目录、配方表、浇水加成表与详情解析器。
 * 数据与上游 `flowerHybrid.ts` / `flowerDetails.json` 保持严格一致。
 */
object FlowerCatalog {

    private val lenientJson = AppJson.Lenient

    /** 好友帮浇水 1~4 次官方加成百分比（BFlowerGuestWaterParticipCfg） */
    val GUEST_WATER_BONUS_PCT: IntArray = intArrayOf(0, 10, 25, 35, 45)

    /** 友邻(NPC)帮浇水 1~4 次官方加成百分比（BFlowerNpcWaterParticipCfg） */
    val NPC_WATER_BONUS_PCT: IntArray = intArrayOf(0, 15, 25, 35, 50)

    val FAMILIES: List<FlowerFamilyId> = FlowerFamilyId.entries

    private val FAMILY_COLOR_NAMES: Map<FlowerFamilyId, Map<FlowerColorId, String>> = mapOf(
        FlowerFamilyId.BELLFLOWER to mapOf(
            FlowerColorId.CORAL to "浅粉",
            FlowerColorId.SKY_BLUE to "淡蓝",
            FlowerColorId.ROSE_PINK to "绯粉",
            FlowerColorId.STARLACE to "星漫",
        ),
        FlowerFamilyId.AMARYLLIS to mapOf(FlowerColorId.ORANGE to "橘"),
        FlowerFamilyId.WINTER_ADONIS to mapOf(FlowerColorId.SKY_BLUE to "浅蓝"),
        FlowerFamilyId.AGAPANTHUS to mapOf(FlowerColorId.BABY_BLUE to "摇蓝"),
        FlowerFamilyId.PORTULACA to mapOf(FlowerColorId.SUNSET to "绮霞"),
        FlowerFamilyId.VIOLET to mapOf(
            FlowerColorId.FUCHSIA to "嫣红",
            FlowerColorId.PRIMROSE to "鹅黄",
            FlowerColorId.TWILIGHT to "嫣夜",
            FlowerColorId.BLACK_VELVET to "雾绒",
        ),
    )

    private val COLOR_NAMES: Map<FlowerColorId, String> = mapOf(
        FlowerColorId.WHITE to "白",
        FlowerColorId.YELLOW to "黄",
        FlowerColorId.TEAL to "青",
        FlowerColorId.CHAMPAGNE to "香槟",
        FlowerColorId.LIME to "青夏",
        FlowerColorId.DEEP_VIOLET to "堇紫",
        FlowerColorId.PINK to "粉",
        FlowerColorId.BLUE to "蓝",
        FlowerColorId.MAUVE to "紫霞",
        FlowerColorId.CREAM to "奶黄",
        FlowerColorId.BLACK_VELVET to "黑绒",
        FlowerColorId.GOLDEN_YELLOW to "灿黄",
        FlowerColorId.RED to "红",
        FlowerColorId.TANGERINE to "炽橙",
        FlowerColorId.GREEN to "绿",
        FlowerColorId.PASTEL_PINK to "淡粉",
        FlowerColorId.PURPLE to "紫",
        FlowerColorId.BLUSH to "奶桃",
        FlowerColorId.RUSSET to "瑰茶",
        FlowerColorId.SUNSET to "炽霞",
        FlowerColorId.ORANGE to "橙",
        FlowerColorId.CANARY to "雀黄",
        FlowerColorId.AMETHYST to "嫣紫",
        FlowerColorId.CORAL to "浅粉",
        FlowerColorId.SKY_BLUE to "淡蓝",
        FlowerColorId.ROSE_PINK to "绯粉",
        FlowerColorId.STARLACE to "星漫",
        FlowerColorId.FUCHSIA to "嫣红",
        FlowerColorId.PRIMROSE to "鹅黄",
        FlowerColorId.TWILIGHT to "嫣夜",
        FlowerColorId.NIGHT_STAR to "星什",
        FlowerColorId.SAFFRON to "炽金",
        FlowerColorId.BLUE_AND_WHITE to "蓝白",
        FlowerColorId.BABY_BLUE to "宝蓝",
        FlowerColorId.FROSTWHITE to "寒霜",
        FlowerColorId.JADE_GOLD to "玉金",
        FlowerColorId.PINK_SUNSET to "霞粉",
        FlowerColorId.LIGHT_PURPLE to "浅紫",
        FlowerColorId.MORNING_GLORY to "朝颜",
        FlowerColorId.LIGHT_BLUE to "浅蓝",
    )

    val COLOR_SWATCHES: Map<FlowerColorId, FlowerColorSwatch> = mapOf(
        FlowerColorId.WHITE to FlowerColorSwatch(0xFFF4F6F9, 0xFF2B3340),
        FlowerColorId.YELLOW to FlowerColorSwatch(0xFFF5D24E, 0xFF3D2D06),
        FlowerColorId.TEAL to FlowerColorSwatch(0xFF3CB8A8, 0xFFFFFFFF),
        FlowerColorId.CHAMPAGNE to FlowerColorSwatch(0xFFEAD2A8, 0xFF443012),
        FlowerColorId.LIME to FlowerColorSwatch(0xFF9AD85C, 0xFF1F360A),
        FlowerColorId.DEEP_VIOLET to FlowerColorSwatch(0xFF5A3F9C, 0xFFFFFFFF),
        FlowerColorId.PINK to FlowerColorSwatch(0xFFF398B8, 0xFF4A1428),
        FlowerColorId.BLUE to FlowerColorSwatch(0xFF4B8BE8, 0xFFFFFFFF),
        FlowerColorId.MAUVE to FlowerColorSwatch(0xFFA478C4, 0xFFFFFFFF),
        FlowerColorId.CREAM to FlowerColorSwatch(0xFFF7E7A8, 0xFF47360D),
        FlowerColorId.BLACK_VELVET to FlowerColorSwatch(0xFF2B2633, 0xFFF4E6FF, 0xFF7C4D94),
        FlowerColorId.GOLDEN_YELLOW to FlowerColorSwatch(0xFFF4B728, 0xFF3E2902),
        FlowerColorId.RED to FlowerColorSwatch(0xFFDC4545, 0xFFFFFFFF),
        FlowerColorId.TANGERINE to FlowerColorSwatch(0xFFF27830, 0xFFFFFFFF),
        FlowerColorId.GREEN to FlowerColorSwatch(0xFF4AA865, 0xFFFFFFFF),
        FlowerColorId.PASTEL_PINK to FlowerColorSwatch(0xFFF8BDD0, 0xFF4C1B2C),
        FlowerColorId.PURPLE to FlowerColorSwatch(0xFF8458C9, 0xFFFFFFFF),
        FlowerColorId.BLUSH to FlowerColorSwatch(0xFFF7B6A8, 0xFF4E2018),
        FlowerColorId.RUSSET to FlowerColorSwatch(0xFFA84D3A, 0xFFFFFFFF),
        FlowerColorId.SUNSET to FlowerColorSwatch(0xFFE86652, 0xFFFFFFFF, 0xFFF5B74C),
        FlowerColorId.ORANGE to FlowerColorSwatch(0xFFEE8833, 0xFFFFFFFF),
        FlowerColorId.CANARY to FlowerColorSwatch(0xFFF7DF65, 0xFF3F3205),
        FlowerColorId.AMETHYST to FlowerColorSwatch(0xFFA855C9, 0xFFFFFFFF),
        FlowerColorId.CORAL to FlowerColorSwatch(0xFFF49A96, 0xFF4D1917),
        FlowerColorId.SKY_BLUE to FlowerColorSwatch(0xFF88C9F9, 0xFF14334D),
        FlowerColorId.ROSE_PINK to FlowerColorSwatch(0xFFE35D8A, 0xFFFFFFFF),
        FlowerColorId.STARLACE to FlowerColorSwatch(0xFF7AA7F5, 0xFFFFFFFF, 0xFFF6D687),
        FlowerColorId.FUCHSIA to FlowerColorSwatch(0xFFD63E78, 0xFFFFFFFF),
        FlowerColorId.PRIMROSE to FlowerColorSwatch(0xFFF4E684, 0xFF3D3408),
        FlowerColorId.TWILIGHT to FlowerColorSwatch(0xFF504282, 0xFFFFFFFF, 0xFFE089B8),
        FlowerColorId.NIGHT_STAR to FlowerColorSwatch(0xFF2F3D73, 0xFFF8E6A2, 0xFF80B6FF),
        FlowerColorId.SAFFRON to FlowerColorSwatch(0xFFE89D22, 0xFF3C2503),
        FlowerColorId.BLUE_AND_WHITE to FlowerColorSwatch(0xFF7CB5F2, 0xFF162D47, 0xFFFFFFFF),
        FlowerColorId.BABY_BLUE to FlowerColorSwatch(0xFF4C96E6, 0xFFFFFFFF),
        FlowerColorId.FROSTWHITE to FlowerColorSwatch(0xFFDCEEFF, 0xFF1E3954),
        FlowerColorId.JADE_GOLD to FlowerColorSwatch(0xFFB4C964, 0xFF2B340C, 0xFFF0C659),
        FlowerColorId.LIGHT_PURPLE to FlowerColorSwatch(0xFFD9C2EE, 0xFF42295F),
        FlowerColorId.MORNING_GLORY to FlowerColorSwatch(0xFFA873CE, 0xFF251135),
        FlowerColorId.LIGHT_BLUE to FlowerColorSwatch(0xFFAFD9F7, 0xFF193957),
        FlowerColorId.PINK_SUNSET to FlowerColorSwatch(0xFFF07FA4, 0xFFFFFFFF, 0xFFF7BC6C),
    )

    private data class RawRecipe(
        val family: FlowerFamilyId,
        val parentA: FlowerColorId,
        val parentB: FlowerColorId,
        val result: FlowerColorId,
    )

    private val RAW_RECIPES: List<RawRecipe> = listOf(
        RawRecipe(FlowerFamilyId.DAISY, FlowerColorId.WHITE, FlowerColorId.YELLOW, FlowerColorId.PASTEL_PINK),
        RawRecipe(FlowerFamilyId.DAISY, FlowerColorId.TEAL, FlowerColorId.TEAL, FlowerColorId.LIME),
        RawRecipe(FlowerFamilyId.DAISY, FlowerColorId.PASTEL_PINK, FlowerColorId.LIME, FlowerColorId.DEEP_VIOLET),

        RawRecipe(FlowerFamilyId.MOON_ROSE, FlowerColorId.PINK, FlowerColorId.BLUE, FlowerColorId.MAUVE),
        RawRecipe(FlowerFamilyId.MOON_ROSE, FlowerColorId.TEAL, FlowerColorId.TEAL, FlowerColorId.CREAM),
        RawRecipe(FlowerFamilyId.MOON_ROSE, FlowerColorId.MAUVE, FlowerColorId.MAUVE, FlowerColorId.BLACK_VELVET),

        RawRecipe(FlowerFamilyId.LILY, FlowerColorId.YELLOW, FlowerColorId.WHITE, FlowerColorId.GOLDEN_YELLOW),
        RawRecipe(FlowerFamilyId.LILY, FlowerColorId.TEAL, FlowerColorId.TEAL, FlowerColorId.MAUVE),
        RawRecipe(FlowerFamilyId.LILY, FlowerColorId.MAUVE, FlowerColorId.MAUVE, FlowerColorId.BLACK_VELVET),

        RawRecipe(FlowerFamilyId.SUNFLOWER, FlowerColorId.YELLOW, FlowerColorId.RED, FlowerColorId.TANGERINE),
        RawRecipe(FlowerFamilyId.SUNFLOWER, FlowerColorId.GREEN, FlowerColorId.GREEN, FlowerColorId.CREAM),
        RawRecipe(FlowerFamilyId.SUNFLOWER, FlowerColorId.TANGERINE, FlowerColorId.CREAM, FlowerColorId.PASTEL_PINK),

        RawRecipe(FlowerFamilyId.KING_PROTEA, FlowerColorId.PURPLE, FlowerColorId.WHITE, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.KING_PROTEA, FlowerColorId.RED, FlowerColorId.RED, FlowerColorId.RUSSET),
        RawRecipe(FlowerFamilyId.KING_PROTEA, FlowerColorId.RUSSET, FlowerColorId.RUSSET, FlowerColorId.SUNSET),

        RawRecipe(FlowerFamilyId.AMARYLLIS, FlowerColorId.RED, FlowerColorId.WHITE, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.AMARYLLIS, FlowerColorId.ORANGE, FlowerColorId.ORANGE, FlowerColorId.CANARY),
        RawRecipe(FlowerFamilyId.AMARYLLIS, FlowerColorId.CANARY, FlowerColorId.CANARY, FlowerColorId.LIME),

        RawRecipe(FlowerFamilyId.DAHLIA, FlowerColorId.YELLOW, FlowerColorId.TEAL, FlowerColorId.CREAM),
        RawRecipe(FlowerFamilyId.DAHLIA, FlowerColorId.YELLOW, FlowerColorId.ORANGE, FlowerColorId.PASTEL_PINK),
        RawRecipe(FlowerFamilyId.DAHLIA, FlowerColorId.CREAM, FlowerColorId.PASTEL_PINK, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.DAHLIA, FlowerColorId.PASTEL_PINK, FlowerColorId.PASTEL_PINK, FlowerColorId.AMETHYST),

        RawRecipe(FlowerFamilyId.BELLFLOWER, FlowerColorId.WHITE, FlowerColorId.WHITE, FlowerColorId.CORAL),
        RawRecipe(FlowerFamilyId.BELLFLOWER, FlowerColorId.YELLOW, FlowerColorId.TEAL, FlowerColorId.SKY_BLUE),
        RawRecipe(FlowerFamilyId.BELLFLOWER, FlowerColorId.YELLOW, FlowerColorId.CORAL, FlowerColorId.ROSE_PINK),
        RawRecipe(FlowerFamilyId.BELLFLOWER, FlowerColorId.ROSE_PINK, FlowerColorId.SKY_BLUE, FlowerColorId.STARLACE),

        RawRecipe(FlowerFamilyId.VIOLET, FlowerColorId.PURPLE, FlowerColorId.PINK, FlowerColorId.FUCHSIA),
        RawRecipe(FlowerFamilyId.VIOLET, FlowerColorId.PINK, FlowerColorId.TEAL, FlowerColorId.PRIMROSE),
        RawRecipe(FlowerFamilyId.VIOLET, FlowerColorId.PURPLE, FlowerColorId.FUCHSIA, FlowerColorId.TWILIGHT),
        RawRecipe(FlowerFamilyId.VIOLET, FlowerColorId.TWILIGHT, FlowerColorId.TWILIGHT, FlowerColorId.BLACK_VELVET),
        RawRecipe(FlowerFamilyId.VIOLET, FlowerColorId.PRIMROSE, FlowerColorId.TWILIGHT, FlowerColorId.NIGHT_STAR),

        RawRecipe(FlowerFamilyId.CANNA, FlowerColorId.RED, FlowerColorId.ORANGE, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.CANNA, FlowerColorId.YELLOW, FlowerColorId.YELLOW, FlowerColorId.SAFFRON),
        RawRecipe(FlowerFamilyId.CANNA, FlowerColorId.SAFFRON, FlowerColorId.SAFFRON, FlowerColorId.JADE_GOLD),
        RawRecipe(FlowerFamilyId.CANNA, FlowerColorId.BLUSH, FlowerColorId.JADE_GOLD, FlowerColorId.CHAMPAGNE),

        RawRecipe(FlowerFamilyId.PORTULACA, FlowerColorId.PURPLE, FlowerColorId.WHITE, FlowerColorId.FUCHSIA),
        RawRecipe(FlowerFamilyId.PORTULACA, FlowerColorId.PURPLE, FlowerColorId.YELLOW, FlowerColorId.TANGERINE),
        RawRecipe(FlowerFamilyId.PORTULACA, FlowerColorId.WHITE, FlowerColorId.FUCHSIA, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.PORTULACA, FlowerColorId.YELLOW, FlowerColorId.BLUSH, FlowerColorId.SUNSET),
        RawRecipe(FlowerFamilyId.PORTULACA, FlowerColorId.BLUSH, FlowerColorId.BLUSH, FlowerColorId.PINK_SUNSET),

        RawRecipe(FlowerFamilyId.AGAPANTHUS, FlowerColorId.BLUE, FlowerColorId.WHITE, FlowerColorId.BLUE_AND_WHITE),
        RawRecipe(FlowerFamilyId.AGAPANTHUS, FlowerColorId.PURPLE, FlowerColorId.WHITE, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.AGAPANTHUS, FlowerColorId.WHITE, FlowerColorId.BLUE_AND_WHITE, FlowerColorId.BABY_BLUE),
        RawRecipe(FlowerFamilyId.AGAPANTHUS, FlowerColorId.PURPLE, FlowerColorId.BLUSH, FlowerColorId.BLACK_VELVET),

        RawRecipe(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.ORANGE, FlowerColorId.WHITE, FlowerColorId.CREAM),
        RawRecipe(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.RED, FlowerColorId.WHITE, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.WHITE, FlowerColorId.CREAM, FlowerColorId.SKY_BLUE),
        RawRecipe(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.WHITE, FlowerColorId.SKY_BLUE, FlowerColorId.FROSTWHITE),

        RawRecipe(FlowerFamilyId.PETUNIA, FlowerColorId.WHITE, FlowerColorId.RED, FlowerColorId.MORNING_GLORY),
        RawRecipe(FlowerFamilyId.PETUNIA, FlowerColorId.PURPLE, FlowerColorId.PURPLE, FlowerColorId.LIGHT_PURPLE),
        RawRecipe(FlowerFamilyId.PETUNIA, FlowerColorId.MORNING_GLORY, FlowerColorId.LIGHT_PURPLE, FlowerColorId.LIGHT_BLUE),
    )

    val RECIPES: List<FlowerRecipe> = RAW_RECIPES.mapIndexed { idx, r ->
        FlowerRecipe(
            id = "${r.family.id}:${r.parentA.id}+${r.parentB.id}->${r.result.id}#$idx",
            family = r.family,
            parentA = r.parentA,
            parentB = r.parentB,
            result = r.result,
        )
    }

    private val RAW_TRIAL_RECIPES: List<RawRecipe> = listOf(
        RawRecipe(FlowerFamilyId.BELLFLOWER, FlowerColorId.ROSE_PINK, FlowerColorId.ROSE_PINK, FlowerColorId.STARLACE),
        RawRecipe(FlowerFamilyId.WINTER_ADONIS, FlowerColorId.WHITE, FlowerColorId.CREAM, FlowerColorId.FROSTWHITE),
        RawRecipe(FlowerFamilyId.DAHLIA, FlowerColorId.YELLOW, FlowerColorId.ORANGE, FlowerColorId.BLUSH),
        RawRecipe(FlowerFamilyId.PORTULACA, FlowerColorId.WHITE, FlowerColorId.FUCHSIA, FlowerColorId.PINK_SUNSET),
        RawRecipe(FlowerFamilyId.PORTULACA, FlowerColorId.WHITE, FlowerColorId.FUCHSIA, FlowerColorId.SUNSET),
        RawRecipe(FlowerFamilyId.CANNA, FlowerColorId.YELLOW, FlowerColorId.YELLOW, FlowerColorId.JADE_GOLD),
        RawRecipe(FlowerFamilyId.CANNA, FlowerColorId.YELLOW, FlowerColorId.YELLOW, FlowerColorId.CHAMPAGNE),
        RawRecipe(FlowerFamilyId.VIOLET, FlowerColorId.PURPLE, FlowerColorId.PINK, FlowerColorId.BLACK_VELVET),
    )

    val TRIAL_RECIPES: List<FlowerRecipe> = RAW_TRIAL_RECIPES.map { r ->
        FlowerRecipe(
            id = "${r.family.id}:${r.parentA.id}+${r.parentB.id}->${r.result.id}",
            family = r.family,
            parentA = r.parentA,
            parentB = r.parentB,
            result = r.result,
        )
    }

    private val trialById: Map<String, FlowerRecipe> = TRIAL_RECIPES.associateBy { it.id }

    private val REGISTERED_COLOR_TIERS: Map<FlowerFamilyId, List<Pair<FlowerColorId, Int>>> = mapOf(
        FlowerFamilyId.PETUNIA to listOf(
            FlowerColorId.WHITE to 0,
            FlowerColorId.RED to 0,
            FlowerColorId.PURPLE to 0,
            FlowerColorId.LIGHT_PURPLE to 1,
            FlowerColorId.MORNING_GLORY to 1,
            FlowerColorId.LIGHT_BLUE to 2,
        ),
    )

    val KNOWN_FLOWER_KEYS: Set<String> by lazy {
        FAMILIES.flatMap { family ->
            getFamilyColorTiers(family).map { (color, _) -> flowerKey(family, color) }
        }.toSet()
    }

    fun flowerKey(family: FlowerFamilyId, color: FlowerColorId): String = "${family.id}:${color.id}"

    fun trialRecipe(id: String?): FlowerRecipe? = if (id.isNullOrEmpty()) null else trialById[id]

    fun getFamilyRecipes(family: FlowerFamilyId): List<FlowerRecipe> =
        RECIPES.filter { it.family == family }

    fun flowerRoutes(family: FlowerFamilyId, selectedTrialId: String? = null): List<FlowerRecipe> {
        val recipes = getFamilyRecipes(family)
        val trial = trialRecipe(selectedTrialId)
        return if (trial != null && trial.family == family) {
            recipes.map { if (it.result == trial.result) trial else it }
        } else {
            recipes + TRIAL_RECIPES.filter { it.family == family }
        }
    }

    fun getFlowerZhColorName(family: FlowerFamilyId, color: FlowerColorId): String =
        FAMILY_COLOR_NAMES[family]?.get(color) ?: COLOR_NAMES[color] ?: color.id

    /** 返回语言无关的标准中文图标名（与 C++ Agent `flower_inventory/names.json` 严格一致） */
    fun getFlowerIconName(family: FlowerFamilyId, color: FlowerColorId): String {
        if (family == FlowerFamilyId.VIOLET && color == FlowerColorId.PURPLE) return family.zhName
        return "${getFlowerZhColorName(family, color)}${family.zhName}"
    }

    fun getSwatch(color: FlowerColorId): FlowerColorSwatch =
        COLOR_SWATCHES[color] ?: FlowerColorSwatch(0xFFCCCCCC, 0xFF222222)

    fun getFamilyColorTiers(family: FlowerFamilyId): List<Pair<FlowerColorId, Int>> {
        REGISTERED_COLOR_TIERS[family]?.let { return it }
        val recipes = getFamilyRecipes(family)
        val allColors = LinkedHashSet<FlowerColorId>()
        val resultColors = HashSet<FlowerColorId>()
        for (r in recipes) {
            allColors.add(r.parentA)
            allColors.add(r.parentB)
            allColors.add(r.result)
            resultColors.add(r.result)
        }
        val gen = HashMap<FlowerColorId, Int>()
        for (c in allColors) {
            if (c !in resultColors) gen[c] = 0
        }
        repeat(6) {
            for (r in recipes) {
                val ga = gen[r.parentA]
                val gb = gen[r.parentB]
                if (ga != null && gb != null) {
                    val next = max(ga, gb) + 1
                    val prev = gen[r.result]
                    if (prev == null || next < prev) gen[r.result] = next
                }
            }
        }
        return allColors
            .map { color -> color to (gen[color] ?: 1) }
            .sortedBy { it.second }
    }

    fun buildBreedingTree(
        family: FlowerFamilyId,
        color: FlowerColorId,
        visited: Set<FlowerColorId> = emptySet(),
    ): BreedingTreeNode {
        val recipes = getFamilyRecipes(family).filter { it.result == color }
        if (recipes.isEmpty() || color in visited) {
            val reg = REGISTERED_COLOR_TIERS[family]?.find { it.first == color }
            val isBase = recipes.isEmpty() && (reg == null || reg.second == 0)
            return BreedingTreeNode(family = family, color = color, isBase = isBase, recipes = emptyList())
        }
        val nextVisited = visited + color
        return BreedingTreeNode(
            family = family,
            color = color,
            isBase = false,
            recipes = recipes.map { r ->
                BreedingTreeEdge(
                    recipe = r,
                    parentA = buildBreedingTree(family, r.parentA, nextVisited),
                    parentB = buildBreedingTree(family, r.parentB, nextVisited),
                )
            },
        )
    }

    /** 返回花色所属品质分档索引（0=白/普通, 1=蓝, 2=紫, 3=金），与 PR #1796 每日共享限额严格对齐。 */
    fun getFlowerQualityIndex(family: FlowerFamilyId, color: FlowerColorId): Int {
        if (family == FlowerFamilyId.PETUNIA && color == FlowerColorId.LIGHT_BLUE) return 2
        return getFamilyColorTiers(family)
            .firstOrNull { it.first == color }
            ?.second
            ?.coerceIn(0, 3)
            ?: 0
    }

    fun getWaterBonusPct(isGuest: Boolean, count: Int): Int {
        val clamped = count.coerceIn(0, 4)
        return if (isGuest) GUEST_WATER_BONUS_PCT[clamped] else NPC_WATER_BONUS_PCT[clamped]
    }

    fun computeEffectiveBreedingRate(
        baseRate: Double,
        guestWaterCount: Int,
        npcWaterCount: Int,
    ): Double {
        val safeBase = baseRate.coerceIn(0.005, 0.95)
        val guestPct = getWaterBonusPct(isGuest = true, count = guestWaterCount)
        val npcPct = getWaterBonusPct(isGuest = false, count = npcWaterCount)
        return min(0.95, safeBase * (1.0 + (guestPct + npcPct) / 100.0))
    }

    fun getRecipeByproductColors(
        family: FlowerFamilyId,
        parentA: FlowerColorId,
        parentB: FlowerColorId,
        targetColor: FlowerColorId,
    ): List<FlowerColorId> {
        val colors = LinkedHashSet<FlowerColorId>()
        val candidates = if (parentA == parentB) {
            listOf(parentA to parentA)
        } else {
            listOf(parentA to parentA, parentB to parentB, parentA to parentB)
        }
        for ((c1, c2) in candidates) {
            for (r in RECIPES) {
                if (r.family == family &&
                    ((r.parentA == c1 && r.parentB == c2) || (r.parentA == c2 && r.parentB == c1)) &&
                    r.result != targetColor
                ) {
                    colors.add(r.result)
                }
            }
        }
        return colors.toList()
    }

    fun getNextUnlockableRecipes(ownedKeys: Set<String>): List<FlowerRecipe> {
        val seen = HashSet<String>()
        return (RECIPES + TRIAL_RECIPES).filter { r ->
            val key = flowerKey(r.family, r.result)
            if (key in seen || key in ownedKeys ||
                flowerKey(r.family, r.parentA) !in ownedKeys ||
                flowerKey(r.family, r.parentB) !in ownedKeys
            ) {
                false
            } else {
                seen.add(key)
                true
            }
        }
    }

    fun getAllBaseFlowerKeys(): List<String> {
        val out = ArrayList<String>()
        for (fam in FAMILIES) {
            for ((color, gen) in getFamilyColorTiers(fam)) {
                if (gen == 0) out.add(flowerKey(fam, color))
            }
        }
        return out
    }

    const val GLENN_SHOP_NAME = "格连商店"

    /** 解析 `assets/data/flower_details.json` 中的 variants 映射表。 */
    fun parseFlowerDetails(rawJson: String): Map<String, FlowerDetailEntry> {
        val root = runCatching { lenientJson.parseToJsonElement(rawJson).jsonObject }.getOrNull()
            ?: return emptyMap()
        val variants = (root["variants"] as? JsonObject) ?: return emptyMap()
        val result = LinkedHashMap<String, FlowerDetailEntry>(variants.size)
        for ((name, el) in variants) {
            val obj = el as? JsonObject ?: continue
            val familyId = (obj["family"] as? JsonPrimitive)?.contentOrNull?.let { FlowerFamilyId.fromId(it) }
                ?: continue
            val seedShops = ((obj["seed"] as? JsonObject)?.get("shops") as? JsonArray)
                ?.mapNotNull { shopEl ->
                    ((shopEl as? JsonObject)?.get("name") as? JsonPrimitive)?.contentOrNull
                }
                .orEmpty()
            val giftsObj = (obj["uses"] as? JsonObject)?.get("gifts") as? JsonObject
            val loveNeighbors = (giftsObj?.get("love") as? JsonArray)
                ?.mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf { s -> s.isNotEmpty() } }
                .orEmpty()
            val likeNeighbors = (giftsObj?.get("like") as? JsonArray)
                ?.mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf { s -> s.isNotEmpty() } }
                .orEmpty()
            val hasDisputedRule = (obj["ruleMeta"] as? JsonArray).orEmpty().any { metaEl ->
                val metaObj = metaEl as? JsonObject ?: return@any false
                val conf = (metaObj["confidence"] as? JsonPrimitive)?.contentOrNull.orEmpty()
                val dispute = (metaObj["dispute"] as? JsonPrimitive)?.contentOrNull.orEmpty()
                conf.equals("candidate", ignoreCase = true) || dispute.isNotBlank()
            }
            result[name] = FlowerDetailEntry(
                name = name,
                family = familyId,
                sourceId = (obj["sourceId"] as? JsonPrimitive)?.contentOrNull.orEmpty(),
                quality = (obj["quality"] as? JsonPrimitive)?.contentOrNull ?: "common",
                itemId = (obj["itemId"] as? JsonPrimitive)?.intOrNull ?: 0,
                price = (obj["price"] as? JsonPrimitive)?.intOrNull ?: 0,
                description = (obj["description"] as? JsonPrimitive)?.contentOrNull.orEmpty(),
                seedShopNames = seedShops,
                giftLoveNeighborIds = loveNeighbors,
                giftLikeNeighborIds = likeNeighbors,
                hasDisputedRule = hasDisputedRule,
            )
        }
        return result
    }

    /** `flower_details.json` 键名（大花马齿苋在详情表里省略“大花”前缀）。 */
    fun flowerDetailsName(family: FlowerFamilyId, color: FlowerColorId): String {
        val name = getFlowerIconName(family, color)
        return if (family == FlowerFamilyId.PORTULACA) name.replace("大花马齿苋", "马齿苋") else name
    }

    /** 根据花系与花色查询详情条目（兼容马齿苋键名规则）。 */
    fun lookupDetail(
        details: Map<String, FlowerDetailEntry>,
        family: FlowerFamilyId,
        color: FlowerColorId,
    ): FlowerDetailEntry? {
        val name = getFlowerIconName(family, color)
        val lookupKey = flowerDetailsName(family, color)
        return details[lookupKey] ?: details[name]
    }

    /** 格连商店可直接购买种子的花朵键集合（21 种基础花，对应上游 #1211）。 */
    fun shopFlowerKeys(details: Map<String, FlowerDetailEntry>): Set<String> = buildSet {
        for (family in FAMILIES) {
            for ((color, _) in getFamilyColorTiers(family)) {
                val detail = lookupDetail(details, family, color)
                if (detail != null && GLENN_SHOP_NAME in detail.seedShopNames) {
                    add(flowerKey(family, color))
                }
            }
        }
    }

    fun isShopFlower(
        family: FlowerFamilyId,
        color: FlowerColorId,
        details: Map<String, FlowerDetailEntry>,
    ): Boolean {
        val detail = lookupDetail(details, family, color) ?: return false
        return GLENN_SHOP_NAME in detail.seedShopNames
    }

    fun shopSeedName(
        family: FlowerFamilyId,
        color: FlowerColorId,
        details: Map<String, FlowerDetailEntry>,
    ): String? = if (isShopFlower(family, color, details)) "${flowerDetailsName(family, color)}种子" else null

    /** 按常驻 / 星海 / 赛季 3 组返回花系（对应上游 #1211 花朵图鉴三行分组）。 */
    fun familiesByCategory(): List<Pair<FlowerCategoryId, List<FlowerFamilyId>>> =
        FlowerCategoryId.entries.map { cat -> cat to FAMILIES.filter { it.category == cat } }
}
