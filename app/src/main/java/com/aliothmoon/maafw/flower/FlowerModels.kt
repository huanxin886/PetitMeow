package com.aliothmoon.maafw.flower

import kotlinx.serialization.Serializable

/** 花系分类（常驻 / 星海 / 赛季限定） */
@Serializable
enum class FlowerCategoryId(val id: String, val zhLabel: String) {
    PERMANENT("permanent", "常驻花卉"),
    STARSEA("starsea", "星海花种"),
    SEASONAL("seasonal", "赛季限定"),
}

/** 14 种花系标识（与上游 flowerHybrid.ts 严格对齐） */
@Serializable
enum class FlowerFamilyId(val id: String, val zhName: String, val category: FlowerCategoryId) {
    DAISY("daisy", "雏菊", FlowerCategoryId.PERMANENT),
    MOON_ROSE("moon_rose", "月季", FlowerCategoryId.PERMANENT),
    LILY("lily", "百合", FlowerCategoryId.PERMANENT),
    SUNFLOWER("sunflower", "向日葵", FlowerCategoryId.PERMANENT),
    KING_PROTEA("king_protea", "帝王花", FlowerCategoryId.PERMANENT),
    AMARYLLIS("amaryllis", "朱顶红", FlowerCategoryId.PERMANENT),
    DAHLIA("dahlia", "小丽花", FlowerCategoryId.STARSEA),
    BELLFLOWER("bellflower", "风铃草", FlowerCategoryId.STARSEA),
    VIOLET("violet", "紫罗兰", FlowerCategoryId.STARSEA),
    CANNA("canna", "美人蕉", FlowerCategoryId.STARSEA),
    PORTULACA("portulaca", "大花马齿苋", FlowerCategoryId.STARSEA),
    AGAPANTHUS("agapanthus", "百子莲", FlowerCategoryId.STARSEA),
    PETUNIA("petunia", "矮牵牛", FlowerCategoryId.PERMANENT),
    WINTER_ADONIS("winter_adonis", "冰凌花", FlowerCategoryId.SEASONAL);

    companion object {
        private val byId = entries.associateBy { it.id }
        fun fromId(id: String): FlowerFamilyId? = byId[id]
    }
}

/** 40 种花色标识（与上游 flowerHybrid.ts 严格对齐） */
@Serializable
enum class FlowerColorId(val id: String) {
    WHITE("white"),
    YELLOW("yellow"),
    TEAL("teal"),
    CHAMPAGNE("champagne"),
    LIME("lime"),
    DEEP_VIOLET("deep_violet"),
    PINK("pink"),
    BLUE("blue"),
    MAUVE("mauve"),
    CREAM("cream"),
    BLACK_VELVET("black_velvet"),
    GOLDEN_YELLOW("golden_yellow"),
    RED("red"),
    TANGERINE("tangerine"),
    GREEN("green"),
    PASTEL_PINK("pastel_pink"),
    PURPLE("purple"),
    BLUSH("blush"),
    RUSSET("russet"),
    SUNSET("sunset"),
    ORANGE("orange"),
    CANARY("canary"),
    AMETHYST("amethyst"),
    CORAL("coral"),
    SKY_BLUE("sky_blue"),
    ROSE_PINK("rose_pink"),
    STARLACE("starlace"),
    FUCHSIA("fuchsia"),
    PRIMROSE("primrose"),
    TWILIGHT("twilight"),
    NIGHT_STAR("night_star"),
    SAFFRON("saffron"),
    BLUE_AND_WHITE("blue_and_white"),
    BABY_BLUE("baby_blue"),
    FROSTWHITE("frostwhite"),
    JADE_GOLD("jade_gold"),
    PINK_SUNSET("pink_sunset"),
    LIGHT_PURPLE("light_purple"),
    MORNING_GLORY("morning_glory"),
    LIGHT_BLUE("light_blue");

    companion object {
        private val byId = entries.associateBy { it.id }
        fun fromId(id: String): FlowerColorId? = byId[id]
    }
}

data class FlowerColorSwatch(
    val bgHex: Long,
    val fgHex: Long,
    val accentHex: Long? = null,
)

data class FlowerRecipe(
    val id: String,
    val family: FlowerFamilyId,
    val parentA: FlowerColorId,
    val parentB: FlowerColorId,
    val result: FlowerColorId,
)

data class FlowerPlantCell(
    val family: FlowerFamilyId,
    val color: FlowerColorId,
)

@Serializable
enum class BoundaryMode(val id: String) {
    OPEN_GRASS("open_grass"),
    WALLED("walled"),
}

@Serializable
enum class SpaceMode(val id: String) {
    UNBOUNDED("unbounded"),
    CUSTOM("custom"),
}

@Serializable
enum class QuantityMode(val id: String) {
    FIXED_PAIR("fixed_pair"),
    AUTO_SPLIT("auto_split"),
    UNLIMITED("unlimited"),
}

@Serializable
enum class BreedingModel(val id: String) {
    M3("m3"),
    M1("m1"),
    ;

    companion object {
        fun fromId(id: String?): BreedingModel? = entries.firstOrNull { it.id == id }
    }
}

@Serializable
enum class SolveObjective(val id: String) {
    MAX_JUDGMENTS("max_judgments"),
    MAX_EXPECTED("max_expected"),
}

@Serializable
enum class TargetPriority(val id: String) {
    BALANCED("balanced"),
    QUALITY("quality"),
    CUSTOM("custom"),
}

enum class YieldEstimationMethod(val id: String) {
    EXACT("exact"),
    MONTE_CARLO("monte_carlo"),
}

enum class MultiRecipeTopologyKind(val id: String) {
    SINGLE("single"),
    STAR("star"),
    CHAIN("chain"),
    DISCONNECTED("disconnected"),
}

const val CUSTOM_GARDEN_MIN_SIZE = 3
const val CUSTOM_GARDEN_MAX_SIZE = 32
const val MAX_PLACEMENT_SIDE = 15
const val MAX_FLOWER_STOCK = 99
const val MAX_FLOWER_TOTAL_COUNT = 999

data class CellEvalResult(
    val judgments: Int,
    val targetJudgments: Int,
    val byproductJudgments: Int,
    val invalidNeighbors: Int = 0,
    val openNeighborCount: Int,
    val diagonalFallback: Boolean,
    val blocked: Boolean,
    val producedColors: List<FlowerColorId>,
)

data class GardenEvaluationOptions(
    val trialRoute: String? = null,
    val obstacles: BooleanArray? = null,
    val boundaryMode: BoundaryMode = BoundaryMode.WALLED,
    val targetFamily: FlowerFamilyId? = null,
    val targetColor: FlowerColorId? = null,
    val targetColors: List<FlowerColorId>? = null,
    val breedingModel: BreedingModel = BreedingModel.M3,
)

data class OutcomeCount(
    val family: FlowerFamilyId,
    val color: FlowerColorId,
    val judgments: Int,
    val isTarget: Boolean,
)

data class GardenEvaluation(
    val totalJudgments: Int,
    val targetJudgments: Int,
    val byproductJudgments: Int,
    val invalidNeighborPairs: Int = 0,
    val plantedCount: Int,
    val blockedCount: Int,
    val obstacleCount: Int,
    val playableCount: Int,
    val activeSpawnSlots: Int,
    val boundingBoxRows: Int,
    val boundingBoxCols: Int,
    val spawnCompetition: IntArray,
    val perCell: List<CellEvalResult>,
    val outcomeCounts: List<OutcomeCount>,
)

data class QualityYieldBreakdown(
    val qualityIndex: Int,
    val gradeKey: String,
    val hasTargetGrade: Boolean,
    val expectedTarget: Double,
    val expectedByproduct: Double,
    val expectedClone: Double,
    val expectedTotal: Double,
    val pmfTotal: DoubleArray,
    val targetMassByTotal: DoubleArray,
)

data class YieldDistributionBin(
    val count: Int,
    val label: String,
    val prob: Double,
)

data class PerTargetYield(
    val family: FlowerFamilyId,
    val color: FlowerColorId,
    val judgments: Int,
    val expectedYield: Double,
)

data class YieldEstimate(
    val breedingModel: BreedingModel,
    val baseRate: Double,
    val guestBonusPct: Int,
    val npcBonusPct: Int,
    val effectiveRate: Double,
    val newColorShare: Double,
    val effectiveTargetAttempts: Double,
    val rawExpectedTarget: Double,
    val expectedTargetYield: Double,
    val expectedByproductYield: Double,
    val expectedCloneYield: Double,
    val expectedTotalOffspring: Double,
    val atLeastOneProb: Double,
    val activeSpawnSlots: Int,
    val maxPossibleYield: Int,
    val estimationMethod: YieldEstimationMethod,
    val sampleCount: Int? = null,
    val pmf: DoubleArray,
    val distribution: List<YieldDistributionBin>,
    val perTargetYields: List<PerTargetYield>,
    val byQuality: List<QualityYieldBreakdown>,
)

data class CandidateScore(
    val targetJudgments: Int,
    val effectiveAttempts: Double? = null,
    val checksByRank: IntArray? = null,
    val byproductJudgments: Int,
    val expectedYield: Double,
    val planted: Int,
    val bboxArea: Int,
    val bboxPerim: Int,
)

data class MultiRecipeTopology(
    val kind: MultiRecipeTopologyKind,
    val hubColor: FlowerColorId? = null,
    val parentColors: List<FlowerColorId>,
    val targetColors: List<FlowerColorId>,
)

data class SolveMultiRecipeParams(
    val family: FlowerFamilyId,
    val recipes: List<FlowerRecipe>,
    val targetRanks: Map<FlowerColorId, Int> = emptyMap(),
    val spaceMode: SpaceMode = SpaceMode.UNBOUNDED,
    val rows: Int = 7,
    val cols: Int = 7,
    val obstacles: BooleanArray? = null,
    val boundaryMode: BoundaryMode = BoundaryMode.OPEN_GRASS,
    val quantityMode: QuantityMode = QuantityMode.FIXED_PAIR,
    val colorCounts: Map<FlowerColorId, Int> = emptyMap(),
    val totalCount: Int = 10,
    val strictNoByproduct: Boolean = false,
    val objective: SolveObjective = SolveObjective.MAX_EXPECTED,
    val breedingModel: BreedingModel = BreedingModel.M3,
    val effectiveRate: Double = 0.406,
)

data class SolveMultiRecipeResult(
    val rows: Int,
    val cols: Int,
    val cells: List<FlowerPlantCell?>,
    val obstacles: BooleanArray,
    val boundaryMode: BoundaryMode,
    val parentColors: List<FlowerColorId>,
    val usedByColor: Map<FlowerColorId, Int>,
    val unusedByColor: Map<FlowerColorId, Int>,
    val totalUsed: Int,
    val totalUnused: Int,
    val bestSplitByColor: Map<FlowerColorId, Int>? = null,
)

data class BreedingTreeEdge(
    val recipe: FlowerRecipe,
    val parentA: BreedingTreeNode,
    val parentB: BreedingTreeNode,
)

data class BreedingTreeNode(
    val family: FlowerFamilyId,
    val color: FlowerColorId,
    val isBase: Boolean,
    val recipes: List<BreedingTreeEdge>,
)

data class FlowerDetailEntry(
    val name: String,
    val family: FlowerFamilyId,
    val sourceId: String,
    val quality: String,
    val itemId: Int,
    val price: Int,
    val description: String,
    val seedShopNames: List<String> = emptyList(),
    val giftLoveNeighborIds: List<String> = emptyList(),
    val giftLikeNeighborIds: List<String> = emptyList(),
    val hasDisputedRule: Boolean = false,
)

/** PR #1638：裁剪不限空间外围空行列后的自动摆放与展示画布。 */
data class FlowerPlacementLayout(
    val rows: Int,
    val cols: Int,
    val cells: List<FlowerPlantCell?>,
    val obstacles: BooleanArray,
    val boundaryMode: BoundaryMode,
    val originalRows: Int = rows,
    val originalCols: Int = cols,
) {
    val wasTrimmed: Boolean
        get() = rows != originalRows || cols != originalCols

    val fitsPlacementLimit: Boolean
        get() = rows <= MAX_PLACEMENT_SIDE && cols <= MAX_PLACEMENT_SIDE
}

@Serializable
data class StockNote(
    val planted: Int = 0,
    val reserve: Int = 0,
    val picked: Int = 0,
    val reminder: Int = 0,
    val zero: Boolean = false,
)

@Serializable
data class GardenSnapshot(
    val family: String,
    val rows: Int,
    val cols: Int,
    val cells: List<String?>,
    val obstacles: List<Boolean>,
    val boundaryMode: String,
    val targets: List<String>,
    val trialRoute: String? = null,
)

@Serializable
data class FlowerObservation(
    val id: String,
    val day: String,
    val version: String = "",
    val weather: String = "",
    val stage: String = "",
    val watered: Boolean = true,
    val guest: Int = 0,
    val npc: Int = 0,
    val rate: Double = 0.28,
    val model: String? = null,
    val garden: GardenSnapshot,
    val predicted: Double = 0.0,
    val actual: List<Int>? = null,
    val byproducts: Int = 0,
    val interference: Boolean = false,
)

data class BreedRecommendation(
    val id: String,
    val family: FlowerFamilyId,
    val parentA: FlowerColorId,
    val parentB: FlowerColorId,
    val result: FlowerColorId,
    val selfCross: Boolean,
    val recipe: FlowerRecipe,
)
