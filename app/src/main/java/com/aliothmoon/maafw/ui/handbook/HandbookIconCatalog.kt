package com.aliothmoon.maafw.ui.handbook

import android.content.Context
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.text.Normalizer
import java.util.Locale
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.jsonObject
import okhttp3.HttpUrl.Companion.toHttpUrlOrNull
import timber.log.Timber

/** 图鉴统一图标索引资产路径（含路径映射、别名表与植物种子回退规则）。 */
const val WIKI_ICONS_ASSET_PATH: String = "data/wiki_icons.json"

/** 星布谷地 BWIKI 公开图片基址。 */
const val DEFAULT_WIKI_ICON_BASE_URL: String = "https://patchwiki.biligame.com/images/xbgd/"

/** 图标远端请求允许的主机白名单，防止任意 URL 注入。 */
const val ALLOWED_WIKI_ICON_HOST: String = "patchwiki.biligame.com"

/** 相对路径允许的最大长度，阻断超长畸形路径。 */
const val MAX_ICON_RELATIVE_PATH_LENGTH: Int = 128

/** 单条图鉴图标解析结果。 */
data class HandbookIconSpec(
    val label: String,
    val relativePath: String,
    val url: String,
) {
    /** 磁盘与内存缓存共享相对路径作为规范键，使指向同一图标的别名自动复用单份缓存。 */
    val cacheKey: String get() = relativePath
}

/**
 * 统一图鉴图标离线索引与名称解析器（零网络请求、零源码中文字面量）。
 *
 * 所有别名映射、植物种子回退集与需剥离字符均内置于 `assets/data/wiki_icons.json`，
 * 解析与加载阶段双层强校验相对路径正则以防路径穿越或 SSRF。
 */
class HandbookIconCatalog(
    val baseUrl: String,
    private val paths: Map<String, String>,
    private val aliases: Map<String, String> = emptyMap(),
    private val plantSeedNames: Set<String> = emptySet(),
    private val stripChars: List<String> = emptyList(),
    private val seedSuffix: String = "",
    private val flowerSpecials: Map<String, String> = emptyMap(),
    val accountAvatarPresets: List<String> = emptyList(),
) {
    val iconCount: Int get() = paths.size

    /**
     * 按展示名称解析图鉴图标规格：
     * 1. NFKC 归一化与空白裁剪；
     * 2. 精确命中 -> 别名查表 -> 植物种子回退 -> 去色字符回退 -> 通用种子后缀回退；
     * 3. 命中路径再次通过正则与长度边界校验。
     */
    fun resolveIconSpec(rawName: String): HandbookIconSpec? {
        val normalized = normalizeName(rawName)
        if (normalized.isEmpty() || normalized.length > MAX_LOOKUP_NAME_LENGTH) return null

        val candidates = LinkedHashSet<String>(8)
        candidates.add(normalized)
        aliases[normalized]?.let { candidates.add(it) }
        if (seedSuffix.isNotEmpty() && normalized in plantSeedNames) {
            candidates.add(normalized + seedSuffix)
        }
        val stripped = applyStripChars(normalized)
        if (stripped.isNotEmpty() && stripped != normalized) {
            candidates.add(stripped)
            aliases[stripped]?.let { candidates.add(it) }
        }
        if (seedSuffix.isNotEmpty()) {
            candidates.add(normalized + seedSuffix)
        }

        for (candidate in candidates) {
            lookupValidated(candidate)?.let { return it }
            val aliased = aliases[candidate]
            if (aliased != null && aliased != candidate) {
                lookupValidated(aliased)?.let { return it }
            }
        }
        return null
    }

    /**
     * 花卉专用图标解析辅助：
     * 优先匹配 `flowerSpecials[familyId:colorId]` 处理跨表命名差异（如紫罗兰、香槟雏菊、大花马齿苋、摇蓝百子莲），
     * 再按 `colorNameZh + familyNameZh` 与家族兜底解析，确保全部 93 种花卉变体 100% 命中。
     */
    fun resolveFlowerIconSpec(
        familyId: String,
        familyNameZh: String,
        colorId: String,
        colorNameZh: String,
    ): HandbookIconSpec? {
        val cleanFamilyId = familyId.trim().lowercase(Locale.ROOT)
        val cleanColorId = colorId.trim().lowercase(Locale.ROOT)
        if (cleanFamilyId.isNotEmpty() && cleanColorId.isNotEmpty()) {
            flowerSpecials["$cleanFamilyId:$cleanColorId"]?.let { specialName ->
                resolveIconSpec(specialName)?.let { return it }
            }
        }

        val cleanFamily = normalizeName(familyNameZh)
        val cleanColor = normalizeName(colorNameZh)
        if (cleanColor.isNotEmpty() && cleanFamily.isNotEmpty()) {
            resolveIconSpec(cleanColor + cleanFamily)?.let { return it }
        }
        if (cleanColor.isEmpty() && cleanFamily.isNotEmpty()) {
            return resolveIconSpec(cleanFamily)
        }
        return null
    }

    private fun applyStripChars(text: String): String {
        if (stripChars.isEmpty()) return text
        var current = text
        for (token in stripChars) {
            if (token.isNotEmpty() && current.contains(token)) {
                current = current.replace(token, "")
            }
        }
        return current
    }

    private fun lookupValidated(label: String): HandbookIconSpec? {
        val relativePath = paths[label] ?: return null
        if (!isValidRelativePath(relativePath)) return null
        return HandbookIconSpec(
            label = label,
            relativePath = relativePath,
            url = baseUrl + relativePath,
        )
    }

    companion object {
        private const val MAX_LOOKUP_NAME_LENGTH = 128

        private val CatalogJson = AppJson.Lenient

        /** 严格匹配 BWIKI 哈希子目录与常见位图扩展名，禁止路径穿越、协议前缀与 SVG/脚本。 */
        val WIKI_ICON_PATH_REGEX: Regex =
            Regex("^[0-9a-f]/[0-9a-f]{2}/[A-Za-z0-9_-]+\\.(?:png|webp|jpe?g)$")

        val EMPTY = HandbookIconCatalog(
            baseUrl = DEFAULT_WIKI_ICON_BASE_URL,
            paths = emptyMap(),
        )

        @Volatile
        private var cachedAssetCatalog: HandbookIconCatalog? = null

        private val assetLoadLock = Any()

        /** 返回已预热的内存资产目录快照，不触发任何磁盘 I/O。 */
        fun cachedOrNull(): HandbookIconCatalog? = cachedAssetCatalog

        fun isValidRelativePath(path: String): Boolean {
            if (path.isEmpty() || path.length > MAX_ICON_RELATIVE_PATH_LENGTH) return false
            if (path.contains("..") || path.contains("://") || path.contains('\\')) return false
            return WIKI_ICON_PATH_REGEX.matches(path)
        }

        fun sanitizeBaseUrl(rawBaseUrl: String?): String {
            val trimmed = rawBaseUrl?.trim().orEmpty()
            if (trimmed.isEmpty()) return DEFAULT_WIKI_ICON_BASE_URL
            val parsed = trimmed.toHttpUrlOrNull() ?: return DEFAULT_WIKI_ICON_BASE_URL
            if (!parsed.isHttps) return DEFAULT_WIKI_ICON_BASE_URL
            if (!parsed.host.equals(ALLOWED_WIKI_ICON_HOST, ignoreCase = true)) {
                return DEFAULT_WIKI_ICON_BASE_URL
            }
            val canonical = parsed.toString()
            return if (canonical.endsWith("/")) canonical else "$canonical/"
        }

        /**
         * 解析 `wiki_icons.json`：同时兼容结构化对象格式（`baseUrl`/`paths`/`aliases`/`plantSeedNames`）
         * 与纯扁平映射表（可配合独立 `aliasesJson`）。任意非法相对路径在加载期直接丢弃。
         */
        fun fromJson(rawJson: String, aliasesJson: String? = null): HandbookIconCatalog {
            if (rawJson.isBlank()) return EMPTY
            val root = runCatching { CatalogJson.parseToJsonElement(rawJson).jsonObject }
                .onFailure { Timber.w(it, "Failed to parse wiki icons JSON") }
                .getOrNull() ?: return EMPTY

            val isStructured = root["paths"] is JsonObject
            val pathsObj = if (isStructured) (root["paths"] as JsonObject) else root
            val baseUrl = if (isStructured) {
                sanitizeBaseUrl((root["baseUrl"] as? JsonPrimitive)?.contentOrNull)
            } else {
                DEFAULT_WIKI_ICON_BASE_URL
            }

            val validPaths = LinkedHashMap<String, String>(pathsObj.size)
            for ((rawKey, el) in pathsObj) {
                val key = normalizeName(rawKey)
                val path = (el as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()
                if (key.isNotEmpty() && isValidRelativePath(path)) {
                    validPaths[key] = path
                }
            }

            val aliasesMap = LinkedHashMap<String, String>()
            if (isStructured) {
                readStringMap(root["aliases"] as? JsonObject, aliasesMap)
            }
            if (!aliasesJson.isNullOrBlank()) {
                val extra = runCatching { CatalogJson.parseToJsonElement(aliasesJson).jsonObject }.getOrNull()
                if (extra != null) {
                    val nested = extra["aliases"] as? JsonObject
                    readStringMap(nested ?: extra, aliasesMap)
                }
            }

            val plantSeeds = LinkedHashSet<String>()
            if (isStructured) {
                readStringList(root["plantSeedNames"] as? JsonArray).forEach { plantSeeds.add(it) }
            }
            val stripChars = if (isStructured) {
                readStringList(root["stripChars"] as? JsonArray)
            } else {
                emptyList()
            }
            val seedSuffix = if (isStructured) {
                normalizeName((root["seedSuffix"] as? JsonPrimitive)?.contentOrNull.orEmpty())
            } else {
                ""
            }
            val flowerSpecials = LinkedHashMap<String, String>()
            if (isStructured) {
                val rawSpecials = root["flowerSpecials"] as? JsonObject
                if (rawSpecials != null) {
                    for ((k, v) in rawSpecials) {
                        val normKey = k.trim().lowercase(Locale.ROOT)
                        val target = normalizeName((v as? JsonPrimitive)?.contentOrNull.orEmpty())
                        if (normKey.isNotEmpty() && target.isNotEmpty()) {
                            flowerSpecials[normKey] = target
                        }
                    }
                }
            }

            val accountAvatarPresets = if (isStructured) {
                readStringList(root["accountAvatarPresets"] as? JsonArray)
                    .filter { it in validPaths }
                    .distinct()
            } else {
                emptyList()
            }

            return HandbookIconCatalog(
                baseUrl = baseUrl,
                paths = validPaths,
                aliases = aliasesMap,
                plantSeedNames = plantSeeds,
                stripChars = stripChars,
                seedSuffix = seedSuffix,
                flowerSpecials = flowerSpecials,
                accountAvatarPresets = accountAvatarPresets,
            )
        }

        fun fromFile(file: File, aliasesFile: File? = null): HandbookIconCatalog {
            if (!file.isFile) return EMPTY
            val raw = runCatching { file.readText(Charsets.UTF_8) }.getOrNull() ?: return EMPTY
            val aliasesRaw = aliasesFile?.takeIf { it.isFile }?.let {
                runCatching { it.readText(Charsets.UTF_8) }.getOrNull()
            }
            return fromJson(raw, aliasesRaw)
        }

        fun fromAssets(
            context: Context,
            assetPath: String = WIKI_ICONS_ASSET_PATH,
        ): HandbookIconCatalog {
            if (assetPath == WIKI_ICONS_ASSET_PATH) {
                cachedAssetCatalog?.let { return it }
                synchronized(assetLoadLock) {
                    cachedAssetCatalog?.let { return it }
                    val loaded = loadFromAssetsInternal(context, assetPath)
                    if (loaded.iconCount > 0) {
                        cachedAssetCatalog = loaded
                    }
                    return loaded
                }
            }
            return loadFromAssetsInternal(context, assetPath)
        }

        private fun loadFromAssetsInternal(
            context: Context,
            assetPath: String,
        ): HandbookIconCatalog {
            val appContext = context.applicationContext ?: context
            return runCatching {
                appContext.assets.open(assetPath).bufferedReader(Charsets.UTF_8).use { reader ->
                    fromJson(reader.readText())
                }
            }.onFailure { err ->
                Timber.w(err, "Failed to load wiki icons asset %s", assetPath)
            }.getOrDefault(EMPTY)
        }

        internal fun clearAssetCacheForTest() {
            cachedAssetCatalog = null
        }

        private fun normalizeName(raw: String): String {
            if (raw.isEmpty()) return ""
            return Normalizer.normalize(raw, Normalizer.Form.NFKC).trim()
        }

        private fun readStringMap(obj: JsonObject?, out: MutableMap<String, String>) {
            if (obj == null) return
            for ((k, v) in obj) {
                val key = normalizeName(k)
                val value = normalizeName((v as? JsonPrimitive)?.contentOrNull.orEmpty())
                if (key.isNotEmpty() && value.isNotEmpty()) {
                    out[key] = value
                }
            }
        }

        private fun readStringList(array: JsonArray?): List<String> {
            if (array == null) return emptyList()
            return array.mapNotNull { el ->
                normalizeName((el as? JsonPrimitive)?.contentOrNull.orEmpty()).takeIf { it.isNotEmpty() }
            }
        }
    }
}
