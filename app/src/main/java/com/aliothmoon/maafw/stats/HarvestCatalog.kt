package com.aliothmoon.maafw.stats

import android.content.Context
import java.io.File
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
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
) {
    val harvestKind: HarvestKind get() = HarvestKind.fromWire(kind) ?: HarvestKind.FISH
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
) {
    val byId: Map<String, HarvestSpeciesSpec> = species.associateBy { it.id }
    val byName: Map<String, HarvestSpeciesSpec> = species.associateBy { it.name }
    val setsById: Map<String, HarvestSetSpec> = sets.associateBy { it.id }

    private val byNormKey: Map<String, HarvestSpeciesSpec>
    private val keysByLengthDesc: List<Pair<String, HarvestSpeciesSpec>>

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
    }

    fun speciesByKind(kind: HarvestKind): List<HarvestSpeciesSpec> =
        species.filter { it.harvestKind == kind }

    fun countByKind(kind: HarvestKind): Int = species.count { it.harvestKind == kind }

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
        val EMPTY = HarvestCatalog(emptyList(), emptyList())

        private val CatalogJson = Json { ignoreUnknownKeys = true }

        private val TOAST_PREFIXES = listOf(
            "获得了", "獲得了", "获得", "獲得", "拾取了", "拾取", "采集了", "采集",
            "捕到了", "钓到了", "釣到了", "新图鉴", "新圖鑑", "new", "新",
        )

        private val TRAILING_QTY_REGEX = Regex("[×✕✖xX*+]\\d+$")

        @Volatile
        private var cachedAssetCatalog: HarvestCatalog? = null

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
            val loaded = runCatching {
                context.assets.open(HARVEST_CATALOG_ASSET_PATH).bufferedReader(Charsets.UTF_8).use {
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
