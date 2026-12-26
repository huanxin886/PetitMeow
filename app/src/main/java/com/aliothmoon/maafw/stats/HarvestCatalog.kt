package com.aliothmoon.maafw.stats

import io.github.huanxin886.petitmeow.core.json.AppJson
import android.content.Context
import java.io.File
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import timber.log.Timber

/** 317 种生物统一目录资源路径（与 C++ `resource/data/harvest_catalog.json` 同源）。 */
const val HARVEST_CATALOG_ASSET_PATH = "data/harvest_catalog.json"

@Serializable
enum class HarvestKind(val wire: String) {
    @SerialName("fish") FISH("fish"),
    @SerialName("shore") SHORE("shore"),
    @SerialName("insect") INSECT("insect");

    companion object {
        fun fromWire(raw: String?): HarvestKind? = when (raw?.trim()?.lowercase()) {
            "fish", "aquatic" -> FISH
            "shore", "coastal" -> SHORE
            "insect", "terrestrial", "land" -> INSECT
            else -> null
        }
    }
}

@Serializable
data class HarvestSetSpec(
    val id: String,
    val kind: String,
    val name: String,
    @SerialName("name_tw") val nameTw: String = "",
    @SerialName("name_en") val nameEn: String = "",
    val count: Int = 0,
) {
    val harvestKind: HarvestKind get() = HarvestKind.fromWire(kind) ?: HarvestKind.FISH
}

@Serializable
data class HarvestSpeciesSpec(
    val id: String,
    val kind: String,
    val name: String,
    @SerialName("name_tw") val nameTw: String = "",
    @SerialName("name_en") val nameEn: String = "",
    val rarity: String = "normal",
    val rank: Int = 1,
    val price: Int? = null,
    val set: String = "",
    @SerialName("slot_index") val slotIndex: Int = 0,
    val habitat: String = "",
    val where: String = "",
    val time: String = "all",
    val weather: String = "all",
    val seasons: List<String> = emptyList(),
    val sources: List<String> = emptyList(),
    val aliases: List<String> = emptyList(),
    val sizeMinCm: Double? = null,
    val sizeMaxCm: Double? = null,
    val description: String = "",
    val descriptionTw: String = "",
    val descriptionEn: String = "",
    val highlights: List<String> = emptyList(),
) {
    val harvestKind: HarvestKind get() = HarvestKind.fromWire(kind) ?: HarvestKind.FISH

    /** 按语言标签返回本地化图鉴描述，缺失时按 zh-CN -> zh-TW -> en 顺序回退。 */
    fun localizedDescription(languageTag: String = "zh-CN"): String {
        val norm = languageTag.trim().lowercase()
        val preferred = when {
            norm.startsWith("en") -> descriptionEn
            norm.contains("tw") || norm.contains("hk") || norm.contains("hant") -> descriptionTw
            else -> description
        }
        return preferred.ifBlank { description.ifBlank { descriptionTw.ifBlank { descriptionEn } } }
    }
}

@Serializable
data class HarvestCatalogFile(
    @SerialName("schema_version") val schemaVersion: Int = 1,
    @SerialName("total_species") val totalSpecies: Int = 0,
    @SerialName("total_sets") val totalSets: Int = 0,
    val sets: List<HarvestSetSpec> = emptyList(),
    val species: List<HarvestSpeciesSpec> = emptyList(),
)

data class HarvestMatchOutcome(
    val matched: Boolean,
    val species: HarvestSpeciesSpec? = null,
    val rawText: String,
    val normalizedText: String,
)

/**
 * 统一 317 种生物目录（139 鱼类 + 82 赶海 + 96 昆虫，27 套游戏图鉴）。
 * 提供 OCR 归一化匹配（繁简/英文/Toast 前后缀）与图鉴获取条件摘要。
 */
class HarvestCatalog(
    val sets: List<HarvestSetSpec>,
    val species: List<HarvestSpeciesSpec>,
    extraNonCreatureNames: Collection<String> = emptyList(),
) {
    val byId: Map<String, HarvestSpeciesSpec> = species.associateBy { it.id }
    val byName: Map<String, HarvestSpeciesSpec> = species.associateBy { it.name }
    val setsById: Map<String, HarvestSetSpec> = sets.associateBy { it.id }

    private val byNormKey: Map<String, HarvestSpeciesSpec>
    private val keysByLengthDesc: List<Pair<String, HarvestSpeciesSpec>>
    private val nonCreatureNames: Set<String>

    init {
        val map = LinkedHashMap<String, HarvestSpeciesSpec>(species.size * 4)
        for (sp in species) {
            val norm = normalizeLookupText(sp.name)
            if (norm.isNotEmpty()) map.putIfAbsent(norm, sp)
        }
        for (sp in species) {
            if (sp.nameTw.isNotBlank()) {
                val n = normalizeLookupText(sp.nameTw)
                if (n.isNotEmpty()) map.putIfAbsent(n, sp)
            }
            if (sp.nameEn.isNotBlank()) {
                val n = normalizeLookupText(sp.nameEn)
                if (n.isNotEmpty()) map.putIfAbsent(n, sp)
            }
            for (alias in sp.aliases) {
                val n = normalizeLookupText(alias)
                if (n.isNotEmpty()) map.putIfAbsent(n, sp)
            }
        }
        byNormKey = map
        keysByLengthDesc = map.entries
            .map { it.key to it.value }
            .sortedWith(compareByDescending<Pair<String, HarvestSpeciesSpec>> { it.first.length }.thenBy { it.first })

        val nonCreatures = LinkedHashSet<String>()
        for (raw in BUILTIN_NON_CREATURES) {
            val n = normalizeLookupText(raw)
            if (n.isNotEmpty() && !map.containsKey(n)) nonCreatures.add(n)
        }
        for (raw in extraNonCreatureNames) {
            val n = normalizeLookupText(raw)
            if (n.isNotEmpty() && !map.containsKey(n)) nonCreatures.add(n)
        }
        nonCreatureNames = nonCreatures
    }

    /** #1275 判断归一化文本是否属于已知非生物作物/料理/材料。 */
    fun isKnownNonCreature(norm: String): Boolean {
        if (norm.isEmpty() || byNormKey.containsKey(norm)) return false
        if (nonCreatureNames.contains(norm)) return true
        for (prefix in CROP_GRADE_PREFIXES) {
            if (norm.startsWith(prefix) && norm.length > prefix.length) {
                val rest = norm.removePrefix(prefix)
                if (nonCreatureNames.contains(rest)) return true
            }
        }
        for (suffix in DISH_SUFFIXES) {
            if (norm.endsWith(suffix) && norm.length > suffix.length) return true
        }
        return false
    }

    fun speciesByKind(kind: HarvestKind): List<HarvestSpeciesSpec> =
        species.filter { it.harvestKind == kind }

    fun countByKind(kind: HarvestKind): Int = species.count { it.harvestKind == kind }

    /**
     * 按 ID、简体/繁体中文名、英文名或别名精确查找物种（不走子串/截断模糊匹配）。
     */
    fun findByNameOrAlias(query: String): HarvestSpeciesSpec? {
        val trimmed = query.trim()
        if (trimmed.isEmpty()) return null
        byId[trimmed]?.let { return it }
        byName[trimmed]?.let { return it }
        val norm = normalizeLookupText(trimmed)
        return if (norm.isEmpty()) null else byNormKey[norm]
    }

    fun match(rawOcr: String, kindHint: HarvestKind? = null): HarvestMatchOutcome {
        val trimmed = rawOcr.trim()
        val norm = normalizeLookupText(trimmed)
        if (norm.isEmpty() || species.isEmpty()) {
            return HarvestMatchOutcome(matched = false, rawText = trimmed, normalizedText = norm)
        }

        // 1. 精确归一匹配
        byNormKey[norm]?.let { sp ->
            return HarvestMatchOutcome(matched = true, species = sp, rawText = trimmed, normalizedText = norm)
        }

        // #1275 已知非生物作物/料理/材料防护：禁止在子串或截断回退阶段误判为赶海/昆虫生物
        if (isKnownNonCreature(norm)) {
            return HarvestMatchOutcome(matched = false, rawText = trimmed, normalizedText = norm)
        }

        // 2. 最长包含匹配
        for ((key, sp) in keysByLengthDesc) {
            if (kindHint != null && sp.harvestKind != kindHint) continue
            val ascii = key.all { it.code < 128 }
            if ((ascii && key.length < 4) || (!ascii && key.length < 2)) continue
            if (norm.contains(key)) {
                return HarvestMatchOutcome(matched = true, species = sp, rawText = trimmed, normalizedText = norm)
            }
        }

        // 3. 唯一截断前缀/后缀回退
        val queryAscii = norm.all { it.code < 128 }
        if ((queryAscii && norm.length >= 5) || (!queryAscii && norm.length >= 2)) {
            var unique: HarvestSpeciesSpec? = null
            var ambiguous = false
            for ((key, sp) in keysByLengthDesc) {
                if (kindHint != null && sp.harvestKind != kindHint) continue
                if (key.length <= norm.length) continue
                if (key.startsWith(norm) || key.endsWith(norm)) {
                    if (unique == null) {
                        unique = sp
                    } else if (unique.id != sp.id) {
                        ambiguous = true
                        break
                    }
                }
            }
            if (!ambiguous && unique != null) {
                return HarvestMatchOutcome(matched = true, species = unique, rawText = trimmed, normalizedText = norm)
            }
        }

        return HarvestMatchOutcome(matched = false, rawText = trimmed, normalizedText = norm)
    }

    companion object {
        private val CatalogJson = AppJson.Lenient

        private val TOAST_PREFIXES = listOf(
            "获得了", "獲得了", "获得", "獲得", "拾取了", "拾取", "采集了", "采集",
            "捕到了", "钓到了", "釣到了", "新图鉴", "新圖鑑", "new", "新",
        )

        private val BUILTIN_NON_CREATURES = listOf(
            "草莓", "菠萝", "凤梨", "仙人掌", "苹果", "橘子", "橙子", "柠檬", "桃子",
            "西瓜", "葡萄", "蓝莓", "香蕉", "樱桃", "椰子", "芒果", "梨", "石榴",
            "番茄", "土豆", "胡萝卜", "南瓜", "小麦", "玉米", "洋葱", "辣椒", "茄子",
            "蘑菇", "香菇", "松茸", "碎贝壳", "贝壳", "海草", "海带", "木材", "木头",
            "石头", "矿石", "泥土", "杂草", "树枝", "野花", "花瓣", "牛奶", "鸡蛋",
            "黄油", "面粉", "砂糖", "蜂蜜", "咖啡豆", "茶叶", "奶油", "芝士",
            "草莓奶油蛋糕", "海胆龙虾汤", "独角仙米面包",
        )

        private val CROP_GRADE_PREFIXES = listOf(
            "梦幻果王", "果王", "瘦小", "奇异", "丰硕", "特大", "巨型", "精品", "新鲜",
        )

        private val DISH_SUFFIXES = listOf(
            "蛋糕", "面包", "披萨", "汉堡", "三明治", "沙拉", "果汁", "果茶", "花茶",
            "奶茶", "奶昔", "布丁", "饼干", "冰淇淋", "炒饭", "烩饭", "拉面", "寿司",
            "烤串", "果酱", "汽水", "苏打", "浓汤", "龙虾汤", "鲜汤", "米饭", "意面",
        )

        private val TRAILING_QTY_REGEX = Regex("[×✕✖xX*+]\\d+$")

        val EMPTY = HarvestCatalog(emptyList(), emptyList())

        const val COLLECTIBLE_SHELL = "shell"
        const val COLLECTIBLE_CORAL = "coral"
        const val ICON_KEY_SHELL = "贝壳"
        const val ICON_KEY_CORAL = "珊瑚枝"
        const val ICON_KEY_TONGS = "赶海钳"

        private val SHELL_COLLECTIBLE_NAMES = setOf(
            "贝壳", "碎贝壳", "贝壳碎片", "海贝", "shell",
        )

        private val CORAL_COLLECTIBLE_NAMES = setOf(
            "珊瑚", "珊瑚枝", "海珊瑚", "红珊瑚", "白珊瑚", "粉珊瑚", "蓝珊瑚", "紫珊瑚", "金珊瑚",
            "红珊瑚枝", "白珊瑚枝", "粉珊瑚枝", "coral",
        )

        /**
         * 识别赶海可拾取材料（贝壳 / 珊瑚枝），与 317 种生物目录解耦：
         * - 保留 [match] 对非生物的严格拦截语义；
         * - 经 [normalizeLookupText] 剥离动词前缀/数量后缀/繁简后精确比对词表，避免误吞未知生物或带「蟹」的真物种。
         */
        fun classifyShoreCollectible(rawText: String, itemTypeHint: String? = null): String? {
            val hint = itemTypeHint?.trim()?.lowercase()
            if (hint == COLLECTIBLE_SHELL) return COLLECTIBLE_SHELL
            if (hint == COLLECTIBLE_CORAL) return COLLECTIBLE_CORAL
            val norm = normalizeLookupText(rawText)
            if (norm.isEmpty()) return null
            if (norm in CORAL_COLLECTIBLE_NAMES) return COLLECTIBLE_CORAL
            if (norm in SHELL_COLLECTIBLE_NAMES) return COLLECTIBLE_SHELL
            return null
        }

        @Volatile
        private var cachedAssetCatalog: HarvestCatalog? = null

        private val assetLoadLock = Any()

        /** 返回已预热的内存生物目录快照，不触发任何磁盘 I/O。 */
        fun cachedOrNull(): HarvestCatalog? = cachedAssetCatalog

        fun fromJson(jsonText: String): HarvestCatalog {
            val parsed = CatalogJson.decodeFromString<HarvestCatalogFile>(jsonText)
            return HarvestCatalog(parsed.sets, parsed.species)
        }

        fun fromFile(file: File): HarvestCatalog {
            if (!file.exists()) return EMPTY
            return runCatching { fromJson(file.readText(Charsets.UTF_8)) }
                .onFailure { Timber.w(it, "Failed to parse harvest catalog %s", file.absolutePath) }
                .getOrDefault(EMPTY)
        }

        fun fromAssets(context: Context): HarvestCatalog {
            cachedAssetCatalog?.let { return it }
            synchronized(assetLoadLock) {
                cachedAssetCatalog?.let { return it }
                val appContext = context.applicationContext ?: context
                val loaded = runCatching {
                    appContext.assets.open(HARVEST_CATALOG_ASSET_PATH).bufferedReader(Charsets.UTF_8).use {
                        fromJson(it.readText())
                    }
                }.onFailure { err ->
                    Timber.w(err, "Failed to load harvest catalog from assets")
                }.getOrDefault(EMPTY)
                if (loaded.species.isNotEmpty()) {
                    cachedAssetCatalog = loaded
                }
                return loaded
            }
        }

        /** 与 C++ `HarvestCatalog::normalize_lookup_text` 保持严格一致的归一规则。 */
        fun normalizeLookupText(raw: String): String {
            val normalized = ZhTextNormalizer.normalizeRecipeName(raw)
            val sb = StringBuilder(normalized.length)
            for (ch in normalized) {
                val c = when {
                    ch in '\uFF01'..'\uFF5E' -> (ch.code - 0xFEE0).toChar()
                    else -> ch
                }
                if (c.code < 128) {
                    if (c.isLetterOrDigit()) sb.append(c.lowercaseChar())
                    continue
                }
                if (c in '\u3000'..'\u301F' || c in "·•—…“”‘’") continue
                sb.append(c)
            }
            var s = sb.toString()
            var stripped = true
            while (stripped) {
                stripped = false
                for (prefix in TOAST_PREFIXES) {
                    if (s.startsWith(prefix) && s.length > prefix.length) {
                        s = s.removePrefix(prefix)
                        stripped = true
                        break
                    }
                }
            }
            s = TRAILING_QTY_REGEX.replace(s, "")
            return s.replace("×", "").replace("✕", "").replace("✖", "")
        }
    }
}
