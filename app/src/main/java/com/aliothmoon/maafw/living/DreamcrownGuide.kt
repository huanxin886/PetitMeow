package com.aliothmoon.maafw.living

import java.util.Locale

/** 梦冠攻略条目分类，用于界面分组与徽章语义着色。 */
enum class DreamcrownNoteCategory {
    MUTATION,
    TECHNIQUE,
    LAYOUT,
    WARNING,
}

/** 单条梦幻果王攻略说明（对应上游 `dreamcrownGuide.ts` 展示的 5 条核心条目）。 */
data class DreamcrownGuideNote(
    val id: String,
    val title: String,
    val body: String,
    val category: DreamcrownNoteCategory,
)

/** 梦幻果王核心参数速查表（基础成王率、肥料加成、解锁等级与禁用假硬质路面）。 */
data class DreamcrownQuickFact(
    val baseKingRatePct: Int = BASE_KING_RATE_PCT,
    val fertilizedKingRatePct: Int = FERTILIZED_KING_RATE_PCT,
    val requiredPlantingLevel: Int = REQUIRED_PLANTING_LEVEL,
    val requiredTilledPlots: Int = REQUIRED_TILLED_PLOTS,
    val occupiedGridTiles: Int = OCCUPIED_GRID_TILES,
    val plantableRoadsToAvoid: List<String>,
) {
    companion object {
        const val BASE_KING_RATE_PCT = 4
        const val FERTILIZED_KING_RATE_PCT = 8
        const val REQUIRED_PLANTING_LEVEL = 6
        const val REQUIRED_TILLED_PLOTS = 3
        const val OCCUPIED_GRID_TILES = 4
    }
}

/**
 * 梦幻果王种植攻略静态目录与多语查询（对齐上游 `client/src/catalog/dreamcrownGuide.ts`）。
 *
 * 仅展示经过实测验证的 5 条条目（同种丰硕、混种奇异、铲子挖起、2×2 独立 2+1 成王法、瘦小作物来源），
 * 支持简体中文、繁体中文与英文三语切换及可注入匹配器的关键词检索。
 */
object DreamcrownGuide {

    const val ID_BOUNTIFUL = "bountiful"
    const val ID_ODD = "odd"
    const val ID_COMMUNITY_DIG = "community-dig"
    const val ID_COMMUNITY_DREAMCROWN = "community-dreamcrown"
    const val ID_COMMUNITY_STUNTED = "community-stunted"

    /** 界面展示顺序（与上游 `SHOWN` 数组保持完全一致）。 */
    val SHOWN_IDS: List<String> = listOf(
        ID_BOUNTIFUL,
        ID_ODD,
        ID_COMMUNITY_DIG,
        ID_COMMUNITY_DREAMCROWN,
        ID_COMMUNITY_STUNTED,
    )

    private enum class NoteLocale {
        ZH_CN,
        ZH_TW,
        EN,
    }

    private val NOTES_ZH_CN: List<DreamcrownGuideNote> = listOf(
        DreamcrownGuideNote(
            id = ID_BOUNTIFUL,
            title = "同种相邻 → 丰硕",
            body = "周围种植同种作物更容易长出丰硕作物。每日浇水的同种作物田在成熟时，有机会结出体型巨大的丰硕果实。",
            category = DreamcrownNoteCategory.MUTATION,
        ),
        DreamcrownGuideNote(
            id = ID_ODD,
            title = "混种相邻 → 奇异",
            body = "周围混种不同作物更容易长出奇异作物。每日浇水的混种田在成熟时，有机会结出外型或颜色奇特的奇异果实。",
            category = DreamcrownNoteCategory.MUTATION,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_DIG,
            title = "用铲子挖起突变植株",
            body = "丰硕与奇异植株需用铲子挖起收进背包再移植拼摆；直接采摘只会获得果实而失去植株。",
            category = DreamcrownNoteCategory.TECHNIQUE,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_DREAMCROWN,
            title = "梦幻果王种植方法",
            body = "在 2×2 方格内放入 1 株成熟丰硕、1 株成熟奇异与 1 株同种待熟普通苗（独立 2+1，仅需 3 块耕地），第 4 格务必留空或铺设真·不可种植硬质路面（不可种花，并避开庭院碎石路／公园石板路／简易花坛路／花野栖居花径路）。同一结算日一对亲本至多锁定 1 株待熟苗，失败亦不解锁，切勿同日共享亲本（2 日熟作物可隔日错峰共用）；每日浇水基础成王率 4%，精品提质肥可翻倍至 8%，成功后占 4 格并消耗这 3 株作物（种植 Lv.6 解锁）。",
            category = DreamcrownNoteCategory.LAYOUT,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_STUNTED,
            title = "瘦小作物来源",
            body = "依玩家社群经验，缺乏浇水可能使作物退化为瘦小形态。游戏内亦提示：适时浇水能让作物更具活力。",
            category = DreamcrownNoteCategory.WARNING,
        ),
    )

    private val NOTES_ZH_TW: List<DreamcrownGuideNote> = listOf(
        DreamcrownGuideNote(
            id = ID_BOUNTIFUL,
            title = "同種相鄰 → 豐碩",
            body = "周圍種植同種作物更容易長出豐碩作物。每日澆水的同種作物田在成熟時，有機會結出體型巨大的豐碩果實。",
            category = DreamcrownNoteCategory.MUTATION,
        ),
        DreamcrownGuideNote(
            id = ID_ODD,
            title = "混種相鄰 → 奇異",
            body = "周圍混種不同作物更容易長出奇異作物。每日澆水的混種田在成熟時，有機會結出外型或顏色奇特的奇異果實。",
            category = DreamcrownNoteCategory.MUTATION,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_DIG,
            title = "用鏟子挖起突變植株",
            body = "豐碩與奇異植株需用鏟子挖起收進背包再移植拼擺；直接採摘只會獲得果實而失去植株。",
            category = DreamcrownNoteCategory.TECHNIQUE,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_DREAMCROWN,
            title = "夢幻果王種植方法",
            body = "在 2×2 方格內放入 1 株成熟豐碩、1 株成熟奇異與 1 株同種待熟普通苗（獨立 2+1，僅需 3 塊耕地），第 4 格務必留空或鋪設真·不可種植硬質路面（不可種花，並避開庭院碎石路／公園石板路／簡易花壇路／花野棲居花徑路）。同一結算日一對親本至多鎖定 1 株待熟苗，失敗亦不解鎖，切勿同日共享親本（2 日熟作物可隔日錯峰共用）；每日澆水基礎成王率 4%，精品提質肥可翻倍至 8%，成功後佔 4 格並消耗這 3 株作物（種植 Lv.6 解鎖）。",
            category = DreamcrownNoteCategory.LAYOUT,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_STUNTED,
            title = "瘦小作物來源",
            body = "依玩家社群經驗，缺乏澆水可能使作物退化為瘦小形態。遊戲內亦提示：適時澆水能讓作物更具活力。",
            category = DreamcrownNoteCategory.WARNING,
        ),
    )

    private val NOTES_EN: List<DreamcrownGuideNote> = listOf(
        DreamcrownGuideNote(
            id = ID_BOUNTIFUL,
            title = "Same-crop planting → Plump",
            body = "Planting the same crop in adjacent tiles raises the chance of Plump crops. Watering a same-crop patch daily can yield oversized Plump fruits at harvest.",
            category = DreamcrownNoteCategory.MUTATION,
        ),
        DreamcrownGuideNote(
            id = ID_ODD,
            title = "Mixed-crop planting → Strange",
            body = "Mixing different crops in adjacent tiles raises the chance of Strange crops. Watering a mixed patch daily can yield unusual colors or shapes at harvest.",
            category = DreamcrownNoteCategory.MUTATION,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_DIG,
            title = "Dig up mutant plants with a shovel",
            body = "Dig up Plump and Strange plants with a shovel to store them before arranging a Dreamcrown layout; harvesting directly collects the fruit and removes the plant.",
            category = DreamcrownNoteCategory.TECHNIQUE,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_DREAMCROWN,
            title = "Growing Dreamcrown crops",
            body = "Arrange 1 mature Plump, 1 mature Strange, and 1 maturing normal seedling of the same crop in a 2×2 square (independent 2+1, only 3 tilled plots), leaving the 4th tile empty or paved with a true non-plantable hard road (no flowers, and avoid the 4 plantable stone/path roads: Courtyard Gravel, Park Flagstone, Simple Flowerbed, and Floral Path). One parent pair locks to at most 1 seedling maturing on the same day even on failure—do not share parents on the same settlement day (2-day crops may share across staggered alternating days). Daily watering gives a 4% King rate, doubled to 8% with Superior Fertilizer; success consumes the 3 plants and occupies 2×2 (unlocked at Planting Lv. 6).",
            category = DreamcrownNoteCategory.LAYOUT,
        ),
        DreamcrownGuideNote(
            id = ID_COMMUNITY_STUNTED,
            title = "How Stunted crops occur",
            body = "Community testing indicates skipping watering can downgrade crops into Stunted variants. The game also reminds you that regular watering keeps crops vigorous.",
            category = DreamcrownNoteCategory.WARNING,
        ),
    )

    private val ROADS_ZH_CN: List<String> = listOf("庭院碎石路", "公园石板路", "简易花坛路", "花野栖居花径路")
    private val ROADS_ZH_TW: List<String> = listOf("庭院碎石路", "公園石板路", "簡易花壇路", "花野棲居花徑路")
    private val ROADS_EN: List<String> = listOf("Courtyard Gravel", "Park Flagstone", "Simple Flowerbed", "Floral Path")

    private fun resolveLocale(languageTag: String): NoteLocale {
        val norm = languageTag.trim().lowercase(Locale.ROOT)
        return when {
            norm == "zh-cn" || norm == "zh_cn" -> NoteLocale.ZH_CN
            norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> NoteLocale.ZH_TW
            norm.startsWith("zh") -> NoteLocale.ZH_CN
            else -> NoteLocale.EN
        }
    }

    /** 按语言标签返回 5 条梦幻果王核心攻略。 */
    fun notes(languageTag: String = "zh-CN"): List<DreamcrownGuideNote> = when (resolveLocale(languageTag)) {
        NoteLocale.ZH_CN -> NOTES_ZH_CN
        NoteLocale.ZH_TW -> NOTES_ZH_TW
        NoteLocale.EN -> NOTES_EN
    }

    fun noteById(id: String, languageTag: String = "zh-CN"): DreamcrownGuideNote? =
        notes(languageTag).firstOrNull { it.id == id }

    /** 返回对应语言的速查关键数值与 4 种易踩坑假硬质路面名称。 */
    fun quickFact(languageTag: String = "zh-CN"): DreamcrownQuickFact {
        val roads = when (resolveLocale(languageTag)) {
            NoteLocale.ZH_CN -> ROADS_ZH_CN
            NoteLocale.ZH_TW -> ROADS_ZH_TW
            NoteLocale.EN -> ROADS_EN
        }
        return DreamcrownQuickFact(plantableRoadsToAvoid = roads)
    }

    /** 按标题与正文筛选攻略条目，支持外部注入拼音匹配器。 */
    fun searchNotes(
        query: String,
        languageTag: String = "zh-CN",
        textMatcher: (candidate: String, query: String) -> Boolean = StarAnchorPlanner::defaultTextMatcher,
    ): List<DreamcrownGuideNote> {
        val trimmed = query.trim()
        val list = notes(languageTag)
        if (trimmed.isEmpty()) return list
        return list.filter { note ->
            textMatcher(note.title, trimmed) || textMatcher(note.body, trimmed)
        }
    }
}
