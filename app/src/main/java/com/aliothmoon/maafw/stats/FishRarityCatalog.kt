package com.aliothmoon.maafw.stats

import kotlinx.serialization.Serializable

/** 鱼类固有品质分级；[sortRank] 越小品质越高，便于 UI 与排行榜排序。 */
@Serializable
enum class FishRarity(val wire: String, val sortRank: Int) {
    GOLD("gold", 0),
    PURPLE("purple", 1),
    NORMAL("normal", 2),
    UNKNOWN("unknown", 3);

    companion object {
        fun fromWire(raw: String?): FishRarity = when (raw?.trim()?.lowercase()) {
            "gold" -> GOLD
            "purple" -> PURPLE
            "normal" -> NORMAL
            else -> UNKNOWN
        }
    }
}

/**
 * 《星布谷地》(Petit Planet) 142 种核心鱼类固有品质目录、42 种扩展图鉴鱼种、
 * 繁简字映射表与 OCR 错别字别名表。
 *
 * 与桌面端 `MaaPetit/agent/fish_rarity.py` 保持完全同步：已知鱼种严格采用游戏固有品质，
 * 避免画面反光或 Toast 颜色抖动误判普通鱼为金/紫；未知或未识别鱼种才回退运行时观测品质。
 */
object FishRarityCatalog {

    /** 金色品质（顶级）鱼种，共 41 种。 */
    val GOLD_FISH_NAMES: Set<String> = setOf(
        "红月雷龙",
        "哲罗鲑",
        "金鳟",
        "红鲑",
        "小盾鳢",
        "暗雷龙",
        "草绳恐龙鱼",
        "蓝翼蓝珍珠",
        "暴君银板",
        "费氏舌鳎",
        "彩虹雷龙",
        "亚东鲑",
        "电光毒药灯",
        "鳇鱼",
        "巨骨舌鱼",
        "鳄雀鳝",
        "银龙鱼",
        "多鳞沙粒魟",
        "白斑狗鱼",
        "黑斑狗鱼",
        "大头蚓鳗",
        "青衣鱼",
        "花尾燕魟",
        "月亮鱼",
        "美丽月蝶鱼",
        "红薄荷神仙鱼",
        "豹纹魟",
        "黄金蝶鱼",
        "黄鳍金枪鱼",
        "虹彩鹦嘴鱼",
        "鞭尾魟",
        "蓝鳍金枪鱼",
        "香拟花鮨",
        "皇帝星斑",
        "彩虹仙女龙鱼",
        "海草龙鱼",
        "翻车鲀",
        "黑斑条尾魟",
        "孔雀鲆",
        "黑鲔",
        "黄金突额隆头鱼",
    )

    /** 紫色品质（特优）鱼种，共 68 种。 */
    val PURPLE_FISH_NAMES: Set<String> = setOf(
        "三色锦鲤",
        "虹鳟",
        "斑腰单孔鲀",
        "金球鲀",
        "一眉道人鱼",
        "红纹刺鳅",
        "玫瑰鿕",
        "太阳鱼",
        "青鳉",
        "阴影钝鲈",
        "白云金丝鱼",
        "黄金鳉",
        "青竹鱼",
        "红绿灯鱼",
        "地图鱼",
        "黑珍珠鱂",
        "帝王三间鱼",
        "红钻吸鳅",
        "鹿斑浅黄锦鲤",
        "彩石鳑鲏",
        "红纹鳜",
        "花鳅",
        "七彩水晶旗",
        "大马哈鱼",
        "池沼公鱼",
        "樱鳟",
        "翡翠斑马鱼",
        "彩虹鱥",
        "闪光银板",
        "糖果斑点鳅",
        "薄荷炫彩灯鱼",
        "伯氏妊丽鱼",
        "雪丽旗鳉",
        "带纹狗鱼",
        "写鲤",
        "黑鱼",
        "蓝唐王鱼",
        "宅泥鱼",
        "黑带软棘鱼",
        "松毬鱼",
        "主刺盖鱼",
        "大黄鱼",
        "花鮨",
        "烛光鱼",
        "黄身海猪鱼",
        "青点鹦嘴鱼",
        "横带唇鱼",
        "甲尻鱼",
        "蓝刺尾鱼",
        "革鲹",
        "红点石斑鱼",
        "四线拉隆鱼",
        "箱鲀",
        "小丑鱼",
        "双带狐狸鱼",
        "角鳎",
        "鳕鱼",
        "虎河鲀",
        "小鳞犬牙鱼",
        "赤魟",
        "云纹蛇鳝",
        "东星斑",
        "帝王鲑",
        "真多棘鳞鲀",
        "半光密光鳃鱼",
        "狮鲆",
        "豹鳎",
        "蓝斑条尾魟",
    )

    /** 普通品质鱼种，共 33 种。 */
    val NORMAL_FISH_NAMES: Set<String> = setOf(
        "草鱼",
        "食蚊鱼",
        "青鱼",
        "罗非鱼",
        "彩虹鲷",
        "香鱼",
        "水虎鱼",
        "蛇仔鱼",
        "马口鱼",
        "蓝刀鱼",
        "淡黑镊丽鱼",
        "银鱼",
        "暗纹东方鲀",
        "鲫鱼",
        "淡红墨头鱼",
        "红衫鱼",
        "金翅雀鲷",
        "银鲳",
        "沙丁鱼",
        "蓝带荷包鱼",
        "鲑鱼",
        "小黄鱼",
        "鳀鱼",
        "遮目鱼",
        "潜水艇河鲀",
        "多宝鱼",
        "裸胸鳝",
        "弓纹刺盖鱼",
        "大牙斑鲆",
        "黄脚立",
        "角扳机鲀",
        "老虎斑",
        "云果的草鱼",
    )

    /** 官方图鉴扩展鱼种（含季节/后续版本条目），共 41 种。 */
    val EXTRA_FISH_NAMES: Set<String> = setOf(
        "乌鲳",
        "军鱼",
        "副金翅雀鲷",
        "叉斑锉鳞鲀",
        "大盖巨脂鲤",
        "巴卡雷龙",
        "带纹矛耙丽鱼",
        "斑纹南犁头鳐",
        "月锉鳞鲀",
        "条纹花高鳉",
        "柴鱼",
        "波纹裸胸鳝",
        "满天星黑白魟",
        "火兔灯鱼",
        "珠樱鮨",
        "电鳗",
        "白胸刺尾鱼",
        "短线蚓鳗",
        "红尾扳机鲀",
        "红尾鲇",
        "纹带拟花鮨",
        "细点石斑鱼",
        "美丽小条鳅",
        "美丽新异鳉",
        "翘嘴鱼",
        "胭脂水虎鱼",
        "蓝灯鱼",
        "血斑雷龙",
        "血红宝石鲷",
        "过山鲫",
        "迷你灯鱼",
        "透红小丑鱼",
        "金鲳",
        "金龙鱼",
        "钻石彩虹鲫",
        "阿氏锉鳞鲀",
        "鲯鳅",
        "鸳鸯鮨",
        "黄尾鰤",
        "黄金鲀",
        "龙趸",
    )

    val ALL_KNOWN_FISH_NAMES: Set<String> =
        GOLD_FISH_NAMES + PURPLE_FISH_NAMES + NORMAL_FISH_NAMES + EXTRA_FISH_NAMES

    /** 繁简映射表，覆盖游戏鱼名与实测 OCR 繁体字输出。 */
    val TRAD_TO_SIMP: Map<Char, Char> = mapOf(
        '魚' to '鱼',
        '鮭' to '鲑',
        '鯧' to '鲳',
        '鱒' to '鳟',
        '鯉' to '鲤',
        '鱸' to '鲈',
        '鰻' to '鳗',
        '鰍' to '鳅',
        '鮪' to '鲔',
        '鯛' to '鲷',
        '鱖' to '鳜',
        '鱈' to '鳕',
        '鯽' to '鲫',
        '鱔' to '鳝',
        '鰉' to '鳇',
        '鰭' to '鳍',
        '紅' to '红',
        '藍' to '蓝',
        '黃' to '黄',
        '銀' to '银',
        '東' to '东',
        '雲' to '云',
        '紋' to '纹',
        '龍' to '龙',
        '鱷' to '鳄',
        '帶' to '带',
        '麗' to '丽',
        '點' to '点',
        '線' to '线',
        '鱗' to '鳞',
        '雙' to '双',
        '條' to '条',
        '頭' to '头',
        '體' to '体',
        '烏' to '乌',
        '鰣' to '鲥',
        '槍' to '枪',
        '錦' to '锦',
        '鰺' to '鲹',
        '鰱' to '鲢',
        '鱅' to '鳙',
        '鯪' to '鲮',
        '鯖' to '鲭',
        '鰈' to '蝶',
        '鯰' to '鲶',
        '鮐' to '鲐',
        '鯕' to '鲯',
        '鯿' to '鳊',
        '鰷' to '鲦',
        '鱣' to '鳣',
    )

    /** 实测日志中确定的 22 组 OCR 错别字 / 异体字映射。 */
    val OCR_FISH_ALIASES: Map<String, String> = mapOf(
        "赤红" to "赤魟",
        "花尾燕红" to "花尾燕魟",
        "豹纹红" to "豹纹魟",
        "鞭尾红" to "鞭尾魟",
        "黑斑条尾红" to "黑斑条尾魟",
        "蓝斑条尾红" to "蓝斑条尾魟",
        "多鳞沙粒红" to "多鳞沙粒魟",
        "虎河豚" to "虎河鲀",
        "翻车豚" to "翻车鲀",
        "金球豚" to "金球鲀",
        "箱豚" to "箱鲀",
        "斑腰单孔豚" to "斑腰单孔鲀",
        "真多棘鳞豚" to "真多棘鳞鲀",
        "暗纹东方豚" to "暗纹东方鲀",
        "角扳机豚" to "角扳机鲀",
        "潜水艇河豚" to "潜水艇河鲀",
        "松球鱼" to "松毬鱼",
        "黑珍珠鳉" to "黑珍珠鱂",
        "红杉鱼" to "红衫鱼",
        "玫瑰䰾" to "玫瑰鿕",
        "玫瑰鲃" to "玫瑰鿕",
        "金黄突额隆头鱼" to "黄金突额隆头鱼",
    )

    /** 将原始鱼名规范化为查表键（去空白、繁转简、OCR 错别字修正）。 */
    fun normalizeFishName(raw: String?): String {
        val cleaned = raw?.trim().orEmpty()
        if (cleaned.isEmpty()) return ""
        if (cleaned in GOLD_FISH_NAMES ||
            cleaned in PURPLE_FISH_NAMES ||
            cleaned in NORMAL_FISH_NAMES ||
            cleaned in EXTRA_FISH_NAMES
        ) {
            return cleaned
        }
        val simplified = buildString(cleaned.length) {
            for (ch in cleaned) {
                append(TRAD_TO_SIMP[ch] ?: ch)
            }
        }
        return OCR_FISH_ALIASES[simplified] ?: simplified
    }

    /**
     * 归一化展示名：命中已知鱼种目录（含繁简与 OCR 别名）时返回标准简体官方名，
     * 使同一鱼种的不同 OCR 变体合并计数；未知新鱼种保留去空白后的原始文本。
     */
    fun canonicalDisplayName(raw: String?): String {
        val cleaned = raw?.trim().orEmpty()
        if (cleaned.isEmpty()) return ""
        val normalized = normalizeFishName(cleaned)
        return if (normalized in ALL_KNOWN_FISH_NAMES) normalized else cleaned
    }

    /** 查询核心 142 种目录中的固有品质；未知或未分级的扩展鱼种返回 null。 */
    fun lookupSpeciesRarity(name: String?): FishRarity? {
        val key = normalizeFishName(name)
        if (key.isEmpty()) return null
        return when (key) {
            in GOLD_FISH_NAMES -> FishRarity.GOLD
            in PURPLE_FISH_NAMES -> FishRarity.PURPLE
            in NORMAL_FISH_NAMES -> FishRarity.NORMAL
            else -> null
        }
    }

    /**
     * 解析最终品质：已知鱼种严格以固有品质为准（忽略反光导致的错误 [observedHint]）；
     * 未知或未识别鱼种回退 [observedHint]，仍无法判定时返回 [FishRarity.UNKNOWN]。
     */
    fun resolveRarity(name: String?, observedHint: String? = null): FishRarity {
        lookupSpeciesRarity(name)?.let { return it }
        return FishRarity.fromWire(observedHint)
    }

    fun isKnownSpecies(name: String?): Boolean {
        val key = normalizeFishName(name)
        return key.isNotEmpty() && key in ALL_KNOWN_FISH_NAMES
    }
}
