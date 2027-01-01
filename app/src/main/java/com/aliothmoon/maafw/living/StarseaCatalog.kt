package com.aliothmoon.maafw.living

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.Serializable
import kotlinx.serialization.decodeFromString

/** 星海星系元数据（对应 `assets/data/starsea.json` 的 `galaxies` 条目）。 */
@Serializable
data class StarseaGalaxy(
    val id: String,
    val names: Map<String, String> = emptyMap(),
    val desc: String = "",
    val landform: String = "",
    val tree: String = "",
)

/** 星海区域元数据（如 `hexia-h83`、`hexia-h84`、`taffeh-t31`）。 */
@Serializable
data class StarseaRegion(
    val id: String,
    val galaxy: String,
    val names: Map<String, String> = emptyMap(),
    val seasonal: Boolean = false,
    val isletIds: List<String> = emptyList(),
)

/** 星屿内包含的生物 ID 分组。 */
@Serializable
data class StarseaIsletCreatures(
    val fish: List<Int> = emptyList(),
    val shore: List<Int> = emptyList(),
    val insects: List<Int> = emptyList(),
)

/** 星屿特产指向的图鉴条目链接。 */
@Serializable
data class StarseaSpecialtyLink(
    val kind: String,
    val id: String,
)

/** 星屿特产物产声明。 */
@Serializable
data class StarseaSpecialty(
    val itemId: Int,
    val kind: String,
    val link: StarseaSpecialtyLink? = null,
)

/** 单个星屿条目（对应 `starsea.json` 的 `islets` 元素）。 */
@Serializable
data class StarseaIslet(
    val id: String,
    val gameId: Int,
    val names: Map<String, String> = emptyMap(),
    val region: String? = null,
    val galaxy: String = "",
    val type: String = "",
    val plus: Boolean = false,
    val creatures: StarseaIsletCreatures = StarseaIsletCreatures(),
    val specialties: List<StarseaSpecialty> = emptyList(),
    val levels: List<Int>? = null,
    val unlockVisits: Int? = null,
    val neighbors: List<String> = emptyList(),
    val encounterRegion: String? = null,
    val encounterHome: String? = null,
) {
    /** 优先返回简体中文名称，缺失时退回其它语种或岛屿 ID。 */
    fun displayName(locale: String = "zh-CN"): String =
        names[locale] ?: names["zh-CN"] ?: names.values.firstOrNull() ?: id
}

@Serializable
private data class RawStarseaCatalog(
    val version: String = "",
    val galaxies: List<StarseaGalaxy> = emptyList(),
    val regions: List<StarseaRegion> = emptyList(),
    val islets: List<StarseaIslet> = emptyList(),
    val items: Map<String, Map<String, String>> = emptyMap(),
)

/**
 * 星海星屿与丰饶宝箱创想卡目录（上游 MaaPetit PR #1684）。
 *
 * - 仅常驻/季节区域星屿且非「雪栈之屿（`boardwalk-maze-luca`）」存在丰饶宝箱；
 * - 32 张丰饶宝箱创想卡覆盖禾夏 H83（12 张拾穗套）、塔法 T31（12 张向日葵套）及沐雪季 H84（8 张挂画）；
 * - 雪泉屿、松泉屿、雪原屿、雪栈之屿与全部邂逅星屿不含创想卡，查询返回 `null`。
 */
class StarseaCatalog(
    val version: String,
    val galaxies: List<StarseaGalaxy>,
    val regions: List<StarseaRegion>,
    val islets: List<StarseaIslet>,
    val items: Map<String, Map<String, String>> = emptyMap(),
) {
    /** 有丰饶宝箱的星屿 ID 集合（剔除邂逅岛与无宝箱的 `boardwalk-maze-luca`）。 */
    val chestIsletIds: Set<String> = islets
        .asSequence()
        .filter { !it.region.isNullOrBlank() && it.id != NO_CHEST_SEASONAL_ISLET_ID }
        .map { it.id }
        .toCollection(LinkedHashSet())

    val isletById: Map<String, StarseaIslet> = islets.associateBy { it.id }

    val regionById: Map<String, StarseaRegion> = regions.associateBy { it.id }

    fun hasChest(isletId: String): Boolean = isletId in chestIsletIds

    fun getIsletChestCard(isletId: String): String? = Companion.getIsletChestCard(isletId)

    fun filterIslets(region: String? = null, query: String = ""): List<StarseaIslet> =
        Companion.filterIslets(islets = islets, region = region, query = query, items = items)

    companion object {
        const val ENCOUNTER_REGION_ID = "encounter"
        const val NO_CHEST_SEASONAL_ISLET_ID = "boardwalk-maze-luca"

        /**
         * 32 座星屿丰饶宝箱内含创想卡的简体中文标准名映射。
         * 沐雪季中 `glasswater`、`bamboo-brook`、`dragonfly-night` 宝箱无创想卡，
         * `boardwalk-maze-luca` 与邂逅岛无宝箱，因此均不收入本表。
         */
        val CHEST_CARD_BY_ISLET_ID: Map<String, String> = linkedMapOf(
            // 禾夏 H83 区（12 岛，拾穗套）
            "lakebend-luca" to "拾穗阳伞",
            "goldenfields" to "拾穗麦草地板",
            "ashen-ore" to "拾穗方桌",
            "heartsea" to "拾穗黄昏秋千",
            "night-bamboo" to "拾穗心形挂饰",
            "garlic" to "拾穗麦草桶",
            "campfire-tales" to "拾穗麦草垛",
            "seaside" to "拾穗黄昏墙纸",
            "braided-streams" to "拾穗长椅",
            "sandy-haven" to "拾穗路灯",
            "wanderer-s-cabin" to "拾穗椅",
            "garden-shrub" to "拾穗麦草围栏",
            // 塔法 T31 区（12 岛，向日葵套）
            "oceangaze" to "向日葵躺椅",
            "orevale" to "向日葵水井",
            "cacti-vating" to "向日葵遮阳伞",
            "fenced-yard-luca" to "向日葵茶几",
            "cascade" to "向日葵砖火炉",
            "claypot" to "向日葵路灯",
            "harborside" to "向日葵拱门",
            "dragon-fruit-village" to "向日葵花砖水池",
            "bluehole-cliffs" to "向日葵流水池",
            "sunward-steps" to "向日葵编织吊椅",
            "night-market" to "向日葵双耳陶罐",
            "pot-garden" to "向日葵彩绘陶罐",
            // 沐雪季·禾夏 H84 区（8 岛挂画）
            "orewealth" to "紫罗兰挂画",
            "berry" to "黄小丽花挂画",
            "gardenwalk" to "青风铃草挂画",
            "windmill-cove" to "白风铃草挂画",
            "lakeheart" to "粉月季挂画",
            "night-gardenia" to "琉璃小灰蝶挂画",
            "nightmoor" to "青带凤蝶挂画",
            "fjord" to "报喜斑粉蝶挂画",
        )

        fun parse(rawJson: String): StarseaCatalog {
            val decoded = AppJson.Lenient.decodeFromString<RawStarseaCatalog>(rawJson)
            return StarseaCatalog(
                version = decoded.version,
                galaxies = decoded.galaxies,
                regions = decoded.regions,
                islets = decoded.islets,
                items = decoded.items,
            )
        }

        fun getIsletChestCard(isletId: String): String? = CHEST_CARD_BY_ISLET_ID[isletId]

        /**
         * 按区域和关键词筛选星屿：
         * - [region] 为空时跨所有区域筛选；非空时按 `(islet.region ?: "encounter") == region` 匹配；
         * - [query] 支持不区分大小写的子串匹配，同时覆盖星屿多语名称、丰饶宝箱创想卡名称及（若提供 [items]）特产名。
         */
        fun filterIslets(
            islets: List<StarseaIslet>,
            region: String? = null,
            query: String = "",
            items: Map<String, Map<String, String>> = emptyMap(),
        ): List<StarseaIslet> {
            val needle = query.trim()
            return islets.filter { islet ->
                val regionMatches = region.isNullOrBlank() || (islet.region ?: ENCOUNTER_REGION_ID) == region
                if (!regionMatches) return@filter false
                if (needle.isEmpty()) return@filter true

                val nameMatches = islet.names.values.any { it.contains(needle, ignoreCase = true) }
                if (nameMatches) return@filter true

                val cardMatches = CHEST_CARD_BY_ISLET_ID[islet.id]?.contains(needle, ignoreCase = true) == true
                if (cardMatches) return@filter true

                if (items.isNotEmpty()) {
                    val specialtyMatches = islet.specialties.any { specialty ->
                        items[specialty.itemId.toString()]?.values?.any { it.contains(needle, ignoreCase = true) } == true
                    }
                    if (specialtyMatches) return@filter true
                }
                false
            }
        }
    }
}
