package com.aliothmoon.maafw.creature

import androidx.annotation.StringRes
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromProject
import com.aliothmoon.maafw.i18n.uiTextJoin
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.neighbor.GiftReaction
import com.aliothmoon.maafw.stats.AlbumCollectionFilter
import com.aliothmoon.maafw.stats.FishRarity
import com.aliothmoon.maafw.stats.HarvestKind
import com.aliothmoon.maafw.stats.HarvestSetSpec
import com.aliothmoon.maafw.stats.HarvestSpeciesSpec
import java.util.Locale

/**
 * 生物图鉴全中文/多语本地化标签格式化器与游戏词典键映射。
 *
 * - 所有面向用户的展示文案均映射至 `R.string.creature_wb_*` 资源，彻底消除 `Home`/`Hexia`/`Day`/`Rain` 等英文硬编码；
 * - 集中维护游戏原始 JSON 中的中文数据匹配键（来源、特别提示与友邻生物礼物标签），
 *   使本文件成为生物工作台模块唯一需登记 `DATA_CATALOG_FILES` 的词典文件。
 */
object CreatureDisplayFormatter {

    /** 友邻送礼偏好中对应生物大类与甲虫子集的原始游戏标签键。 */
    const val GIFT_TAG_AQUATIC_CREATURE: String = "水生生物"
    const val GIFT_TAG_SHORE_CREATURE: String = "海岸生物"
    const val GIFT_TAG_BEETLE: String = "甲虫"

    private val SOURCE_LABEL_RES_BY_RAW: Map<String, Int> = mapOf(
        "钓鱼" to R.string.creature_wb_source_fishing,
        "捕虫" to R.string.creature_wb_source_bug_catching,
        "赶海" to R.string.creature_wb_source_clamming,
        "海岸区域捕获" to R.string.creature_wb_source_coastal_catch,
        "河域钓取" to R.string.creature_wb_source_river_fishing,
        "海域钓取" to R.string.creature_wb_source_sea_fishing,
    )

    private val HIGHLIGHT_LABEL_RES_BY_RAW: Map<String, Int> = mapOf(
        "可能有毒" to R.string.creature_wb_highlight_possibly_venomous,
        "有毒" to R.string.creature_wb_highlight_venomous,
        "有毒刺" to R.string.creature_wb_highlight_venomous_spines,
        "毒刺" to R.string.creature_wb_highlight_venomous_spine,
        "毒性" to R.string.creature_wb_highlight_toxic,
    )

    @StringRes
    fun kindLabelRes(kind: HarvestKind): Int = when (kind) {
        HarvestKind.FISH -> R.string.creature_wb_kind_fish
        HarvestKind.INSECT -> R.string.creature_wb_kind_insect
        HarvestKind.SHORE -> R.string.creature_wb_kind_shore
    }

    @StringRes
    fun albumKindLabelRes(kind: HarvestKind): Int = when (kind) {
        HarvestKind.FISH -> R.string.creature_wb_album_kind_fish
        HarvestKind.INSECT -> R.string.creature_wb_album_kind_insect
        HarvestKind.SHORE -> R.string.creature_wb_album_kind_shore
    }

    @StringRes
    fun areaFilterLabelRes(area: CreatureAreaFilter): Int = when (area) {
        CreatureAreaFilter.ALL -> R.string.creature_wb_area_all
        CreatureAreaFilter.HEXIA -> R.string.creature_wb_area_hexia
        CreatureAreaFilter.TAFA -> R.string.creature_wb_area_tafa
        CreatureAreaFilter.STARSEA -> R.string.creature_wb_area_starsea
    }

    @StringRes
    fun whereLabelRes(raw: String): Int? = when (raw.trim().lowercase(Locale.ROOT)) {
        "home" -> R.string.creature_wb_where_home
        "hexia" -> R.string.creature_wb_area_hexia
        "tafa" -> R.string.creature_wb_area_tafa
        "starsea" -> R.string.creature_wb_area_starsea
        "starsea-hexia" -> R.string.creature_wb_where_starsea_hexia
        "starsea-tafa" -> R.string.creature_wb_where_starsea_tafa
        "starsea-snow" -> R.string.creature_wb_where_starsea_snow
        else -> null
    }

    @StringRes
    fun starseaScopeLabelRes(scope: CreatureStarseaScope): Int = when (scope) {
        CreatureStarseaScope.ANY -> R.string.creature_wb_filter_any
        CreatureStarseaScope.STARSEA_HEXIA -> R.string.creature_wb_where_starsea_hexia
        CreatureStarseaScope.STARSEA_TAFA -> R.string.creature_wb_where_starsea_tafa
        CreatureStarseaScope.STARSEA_SNOW -> R.string.creature_wb_where_starsea_snow
        CreatureStarseaScope.STARSEA_GENERAL -> R.string.creature_wb_area_starsea
    }

    @StringRes
    fun habitatLabelRes(raw: String): Int? = when (raw.trim().lowercase(Locale.ROOT)) {
        "sea" -> R.string.creature_wb_habitat_sea
        "river" -> R.string.creature_wb_habitat_river
        "highlake" -> R.string.creature_wb_habitat_highlake
        "lowlake" -> R.string.creature_wb_habitat_lowlake
        "waterfall" -> R.string.creature_wb_habitat_waterfall
        "intertidal" -> R.string.creature_wb_habitat_intertidal
        "air" -> R.string.creature_wb_habitat_air
        "trees" -> R.string.creature_wb_habitat_trees
        "meadow" -> R.string.creature_wb_habitat_meadow
        "flowers" -> R.string.creature_wb_habitat_flowers
        "bushland" -> R.string.creature_wb_habitat_bushland
        "ore" -> R.string.creature_wb_habitat_ore
        "crop" -> R.string.creature_wb_habitat_crop
        "cliff" -> R.string.creature_wb_habitat_cliff
        else -> null
    }

    @StringRes
    fun seasonLabelRes(season: CreatureSeason): Int = when (season) {
        CreatureSeason.SPRING -> R.string.creature_wb_season_spring
        CreatureSeason.SUMMER -> R.string.creature_wb_season_summer
        CreatureSeason.AUTUMN -> R.string.creature_wb_season_autumn
        CreatureSeason.WINTER -> R.string.creature_wb_season_winter
    }

    @StringRes
    fun seasonWireLabelRes(raw: String): Int? = CreatureSeason.fromWire(raw)?.let(::seasonLabelRes)

    @StringRes
    fun timeLabelRes(raw: String): Int = when (raw.trim().lowercase(Locale.ROOT)) {
        "day" -> R.string.creature_wb_time_day
        "night" -> R.string.creature_wb_time_night
        else -> R.string.creature_wb_time_all_day
    }

    @StringRes
    fun timeOfDayLabelRes(time: CreatureTimeOfDay): Int = when (time) {
        CreatureTimeOfDay.DAY -> R.string.creature_wb_time_day
        CreatureTimeOfDay.NIGHT -> R.string.creature_wb_time_night
    }

    /** 区分「白天可遇」与「白天限定」、「夜晚可遇」与「夜晚限定」。 */
    @StringRes
    fun timeWithModeLabelRes(time: CreatureTimeOfDay, mode: CreatureMatchMode): Int = when (time) {
        CreatureTimeOfDay.DAY -> if (mode == CreatureMatchMode.EXCLUSIVE) {
            R.string.creature_wb_time_day_exclusive
        } else {
            R.string.creature_wb_time_day_pool
        }
        CreatureTimeOfDay.NIGHT -> if (mode == CreatureMatchMode.EXCLUSIVE) {
            R.string.creature_wb_time_night_exclusive
        } else {
            R.string.creature_wb_time_night_pool
        }
    }

    @StringRes
    fun weatherLabelRes(raw: String): Int = when (raw.trim().lowercase(Locale.ROOT)) {
        "clear", "sunny" -> R.string.creature_wb_weather_clear
        "rain", "rainy" -> R.string.creature_wb_weather_rain
        "snow", "snowy" -> R.string.creature_wb_weather_snow
        else -> R.string.creature_wb_weather_any
    }

    @StringRes
    fun weatherEnumLabelRes(weather: CreatureWeather): Int = when (weather) {
        CreatureWeather.CLEAR -> R.string.creature_wb_weather_clear
        CreatureWeather.RAIN -> R.string.creature_wb_weather_rain
        CreatureWeather.SNOW -> R.string.creature_wb_weather_snow
    }

    /** 区分「雨天可遇/限定」、「雪天可遇/限定」与晴天。 */
    @StringRes
    fun weatherWithModeLabelRes(weather: CreatureWeather, mode: CreatureMatchMode): Int = when (weather) {
        CreatureWeather.CLEAR -> R.string.creature_wb_weather_clear
        CreatureWeather.RAIN -> if (mode == CreatureMatchMode.EXCLUSIVE) {
            R.string.creature_wb_weather_rain_exclusive
        } else {
            R.string.creature_wb_weather_rain_pool
        }
        CreatureWeather.SNOW -> if (mode == CreatureMatchMode.EXCLUSIVE) {
            R.string.creature_wb_weather_snow_exclusive
        } else {
            R.string.creature_wb_weather_snow_pool
        }
    }

    @StringRes
    fun rarityLabelRes(rarity: FishRarity): Int = when (rarity) {
        FishRarity.GOLD -> R.string.creature_wb_rarity_gold
        FishRarity.PURPLE -> R.string.creature_wb_rarity_purple
        FishRarity.NORMAL -> R.string.creature_wb_rarity_normal
        FishRarity.UNKNOWN -> R.string.creature_wb_rarity_unknown
    }

    @StringRes
    fun collectionFilterLabelRes(filter: AlbumCollectionFilter): Int = when (filter) {
        AlbumCollectionFilter.ALL -> R.string.creature_wb_collection_all
        AlbumCollectionFilter.UNCOLLECTED -> R.string.creature_wb_collection_missing
        AlbumCollectionFilter.COLLECTED -> R.string.creature_wb_collection_owned
    }

    @StringRes
    fun sortModeLabelRes(sortMode: CreatureSortMode): Int = when (sortMode) {
        CreatureSortMode.DEFAULT -> R.string.creature_wb_sort_default
        CreatureSortMode.MISSING_FIRST -> R.string.creature_wb_sort_missing_first
        CreatureSortMode.HABITAT -> R.string.creature_wb_sort_habitat
        CreatureSortMode.RARITY_DESC -> R.string.creature_wb_sort_rarity_desc
        CreatureSortMode.PRICE_DESC -> R.string.creature_wb_sort_price_desc
    }

    @StringRes
    fun matchModeLabelRes(mode: CreatureMatchMode): Int = when (mode) {
        CreatureMatchMode.POOL -> R.string.creature_wb_match_pool
        CreatureMatchMode.EXCLUSIVE -> R.string.creature_wb_match_exclusive
    }

    @StringRes
    fun conditionDimensionLabelRes(dimension: CreatureConditionDimension): Int = when (dimension) {
        CreatureConditionDimension.SEASON -> R.string.creature_wb_dim_season
        CreatureConditionDimension.TIME -> R.string.creature_wb_dim_time
        CreatureConditionDimension.WEATHER -> R.string.creature_wb_dim_weather
    }

    @StringRes
    fun serverRegionLabelRes(server: GameServerRegion): Int = when (server) {
        GameServerRegion.CN -> R.string.creature_wb_server_cn
        GameServerRegion.ASIA -> R.string.creature_wb_server_asia
        GameServerRegion.EUROPE -> R.string.creature_wb_server_europe
        GameServerRegion.AMERICA -> R.string.creature_wb_server_america
    }

    @StringRes
    fun giftReactionLabelRes(reaction: GiftReaction): Int = when (reaction) {
        GiftReaction.LOVE -> R.string.creature_wb_gift_love
        GiftReaction.LIKE -> R.string.creature_wb_gift_like
        GiftReaction.DISLIKE -> R.string.creature_wb_gift_dislike
    }

    @StringRes
    fun sourceLabelRes(raw: String): Int? = SOURCE_LABEL_RES_BY_RAW[raw.trim()]

    @StringRes
    fun highlightLabelRes(raw: String): Int? = HIGHLIGHT_LABEL_RES_BY_RAW[raw.trim()]

    fun formatWhere(raw: String): UiText {
        val resId = whereLabelRes(raw)
        return if (resId != null) uiTextOf(resId) else uiTextFromProject(raw.trim().ifEmpty { "-" })
    }

    fun formatHabitat(raw: String): UiText {
        val resId = habitatLabelRes(raw)
        return if (resId != null) uiTextOf(resId) else uiTextFromProject(raw.trim().ifEmpty { "-" })
    }

    fun formatTime(raw: String): UiText = uiTextOf(timeLabelRes(raw))

    fun formatWeather(raw: String): UiText = uiTextOf(weatherLabelRes(raw))

    fun formatSeasons(seasons: List<String>): UiText {
        if (seasons.isEmpty()) return uiTextOf(R.string.creature_wb_season_year_round)
        val parts = seasons.mapNotNull { raw ->
            seasonWireLabelRes(raw)?.let { uiTextOf(it) }
                ?: raw.trim().takeIf(String::isNotEmpty)?.let(::uiTextFromProject)
        }
        return uiTextJoin(*parts.toTypedArray(), separator = " / ")
    }

    fun formatSource(raw: String): UiText =
        sourceLabelRes(raw)?.let { uiTextOf(it) } ?: uiTextFromProject(raw)

    fun formatHighlight(raw: String): UiText =
        highlightLabelRes(raw)?.let { uiTextOf(it) } ?: uiTextFromProject(raw)

    fun formatSpeciesName(spec: HarvestSpeciesSpec, languageTag: String): String {
        val norm = languageTag.trim().lowercase(Locale.ROOT)
        val preferred = when {
            norm.startsWith("en") -> spec.nameEn
            norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> spec.nameTw
            else -> spec.name
        }
        return preferred.ifBlank { spec.name.ifBlank { spec.nameTw.ifBlank { spec.nameEn } } }
    }

    fun formatSetName(set: HarvestSetSpec, languageTag: String): String {
        val norm = languageTag.trim().lowercase(Locale.ROOT)
        val preferred = when {
            norm.startsWith("en") -> set.nameEn
            norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> set.nameTw
            else -> set.name
        }
        return preferred.ifBlank { set.name.ifBlank { set.nameTw.ifBlank { set.nameEn } } }
    }

    fun formatRankStars(rank: Int): String =
        if (rank > 0) "★".repeat(rank.coerceIn(1, 5)) else ""

    fun formatSizeRange(minCm: Double?, maxCm: Double?): String? {
        if (minCm == null && maxCm == null) return null
        val low = minCm ?: maxCm ?: return null
        val high = maxCm ?: minCm ?: return null
        return String.format(Locale.US, "%.1f–%.1f cm", low, high)
    }

    fun formatClockTime(hour: Int, minute: Int): String =
        String.format(Locale.US, "%02d:%02d", hour.coerceIn(0, 23), minute.coerceIn(0, 59))
}
