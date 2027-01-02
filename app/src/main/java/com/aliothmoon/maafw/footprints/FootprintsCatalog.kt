package com.aliothmoon.maafw.footprints

import android.content.Context
import android.content.res.AssetManager
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString

/**
 * 常驻足迹可见性类别（对齐上游 `resource/data/footprints.json`）：
 * - [NORMAL]：普通足迹（游戏中常驻可见）；
 * - [GATED]：条件解锁（前置进度达成后才在游戏内出现）；
 * - [SECRET]：隐藏成就（默认折叠防剧透，未解锁前不出现在游戏列表）。
 */
enum class FootprintVisibility(val rawValue: String) {
    /** JSON 原文："普通" */
    NORMAL("\u666E\u901A"),

    /** JSON 原文："条件解锁" */
    GATED("\u6761\u4EF6\u89E3\u9501"),

    /** JSON 原文："隐藏" */
    SECRET("\u9690\u85CF"),
    ;

    companion object {
        fun fromRaw(raw: String): FootprintVisibility = when (raw.trim()) {
            SECRET.rawValue -> SECRET
            GATED.rawValue -> GATED
            else -> NORMAL
        }
    }
}

/** 单个足迹档位的目标阈值与独立奖励（每档奖励独立发放，目标为该档阈值）。 */
@Serializable
data class FootprintTier(
    val tier: Int,
    val target: Long,
    val footprints: Long,
    val luca: Long,
)

/** 单条常驻足迹成就定义（对应 `footprints.json` 的 `achievements` 条目）。 */
data class FootprintAchievement(
    val key: String,
    val road: String,
    val groupNo: Int,
    val group: String,
    val title: String,
    val metric: String,
    val visibilityRaw: String,
    val visibility: FootprintVisibility,
    val tiers: List<FootprintTier>,
) {
    val isSecret: Boolean get() = visibility == FootprintVisibility.SECRET
    val isGated: Boolean get() = visibility == FootprintVisibility.GATED
    val isNormal: Boolean get() = visibility == FootprintVisibility.NORMAL
    val stageCount: Int get() = tiers.size
    val totalFootprints: Long get() = tiers.sumOf { it.footprints }
    val totalLuca: Long get() = tiers.sumOf { it.luca }

    /** 按 1-based 档位编号查档位定义，越界返回 null。 */
    fun tier(stage: Int): FootprintTier? = tiers.getOrNull(stage - 1)
}

/** 按 `group_no` 聚合的足迹分组元数据（共 16 组）。 */
data class FootprintGroupInfo(
    val groupNo: Int,
    val group: String,
    val road: String,
    val achievements: List<FootprintAchievement>,
) {
    val totalStages: Int get() = achievements.sumOf { it.stageCount }
}

@Serializable
private data class RawFootprintAchievement(
    val key: String,
    val road: String,
    @SerialName("group_no")
    val groupNo: Int,
    val group: String,
    val title: String,
    val metric: String,
    val visibility: String = "",
    val tiers: List<FootprintTier> = emptyList(),
)

@Serializable
private data class RawFootprintsCatalog(
    @SerialName("as_of")
    val asOf: String = "",
    val game: String = "",
    val series: String = "",
    val scope: String = "",
    val achievements: List<RawFootprintAchievement> = emptyList(),
)

/**
 * 常驻足迹离线真源目录（对齐上游 PR #1947 `resource/data/footprints.json`：16 组、78 项、254 档）。
 *
 * 所有展示数据均从 `assets/data/footprints.json` 动态解析，绝不在 Kotlin 代码内硬编码成就文本。
 */
class FootprintsCatalog(
    val asOf: String,
    val game: String,
    val series: String,
    val scope: String,
    val achievements: List<FootprintAchievement>,
) {
    val byKey: Map<String, FootprintAchievement> = achievements.associateBy { it.key }

    val groups: List<FootprintGroupInfo> = run {
        val grouped = LinkedHashMap<Int, MutableList<FootprintAchievement>>()
        for (item in achievements) {
            grouped.getOrPut(item.groupNo) { ArrayList() }.add(item)
        }
        grouped.entries
            .sortedBy { it.key }
            .map { (groupNo, list) ->
                val first = list.first()
                FootprintGroupInfo(
                    groupNo = groupNo,
                    group = first.group,
                    road = first.road,
                    achievements = list,
                )
            }
    }

    val groupByNo: Map<Int, FootprintGroupInfo> = groups.associateBy { it.groupNo }

    val roads: List<String> = groups.map { it.road }.distinct()

    val totalAchievements: Int get() = achievements.size
    val totalStages: Int = achievements.sumOf { it.stageCount }
    val totalFootprints: Long = achievements.sumOf { it.totalFootprints }
    val totalLuca: Long = achievements.sumOf { it.totalLuca }
    val secretCount: Int = achievements.count { it.isSecret }

    fun groupsForRoads(roadNames: Set<String>): List<FootprintGroupInfo> =
        if (roadNames.isEmpty()) groups else groups.filter { it.road in roadNames }

    companion object {
        const val ASSET_PATH: String = "data/footprints.json"

        val EMPTY: FootprintsCatalog = FootprintsCatalog(
            asOf = "",
            game = "",
            series = "",
            scope = "",
            achievements = emptyList(),
        )

        @Volatile
        private var cached: FootprintsCatalog? = null

        fun cachedOrNull(): FootprintsCatalog? = cached

        fun parse(rawJson: String): FootprintsCatalog {
            val decoded = AppJson.Lenient.decodeFromString<RawFootprintsCatalog>(rawJson)
            val seenKeys = HashSet<String>(decoded.achievements.size)
            val items = ArrayList<FootprintAchievement>(decoded.achievements.size)
            for (raw in decoded.achievements) {
                val cleanKey = raw.key.trim()
                if (cleanKey.isEmpty() || !seenKeys.add(cleanKey)) continue
                val sortedTiers = raw.tiers
                    .filter { it.tier > 0 && it.target > 0L }
                    .sortedBy { it.tier }
                if (sortedTiers.isEmpty()) continue
                items.add(
                    FootprintAchievement(
                        key = cleanKey,
                        road = raw.road.trim(),
                        groupNo = raw.groupNo,
                        group = raw.group.trim(),
                        title = raw.title.trim(),
                        metric = raw.metric.trim(),
                        visibilityRaw = raw.visibility.trim(),
                        visibility = FootprintVisibility.fromRaw(raw.visibility),
                        tiers = sortedTiers,
                    ),
                )
            }
            return FootprintsCatalog(
                asOf = decoded.asOf.trim(),
                game = decoded.game.trim(),
                series = decoded.series.trim(),
                scope = decoded.scope.trim(),
                achievements = items,
            )
        }

        fun fromFile(file: File): FootprintsCatalog = parse(file.readText(Charsets.UTF_8))

        fun fromAssets(assets: AssetManager): FootprintsCatalog {
            cached?.let { return it }
            return synchronized(this) {
                cached?.let { return@synchronized it }
                val raw = assets.open(ASSET_PATH).bufferedReader(Charsets.UTF_8).use { it.readText() }
                parse(raw).also { cached = it }
            }
        }

        fun fromAssets(context: Context): FootprintsCatalog =
            fromAssets(context.applicationContext.assets)
    }
}
