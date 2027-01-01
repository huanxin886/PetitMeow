package com.aliothmoon.maafw.cooking

import android.content.Context
import io.github.huanxin886.petitmeow.core.json.AppJson
import java.io.File
import java.util.Locale
import kotlin.math.ceil
import kotlin.math.max
import kotlin.math.min
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import timber.log.Timber

/** APK 内置兜底食谱清单路径（未解包资源包时自动回退）。 */
const val CUISINE_RECIPES_ASSET_PATH: String = "data/cuisine_recipes.json"

/** APK 内置兜底食谱解锁条件路径。 */
const val CUISINE_UNLOCKS_ASSET_PATH: String = "data/cuisine_unlocks.json"

/**
 * 烹饪食谱目录加载器、库存反推与计划编排算法（纯离线 JVM 逻辑，无网络与 Android 依赖）。
 *
 * P1-01 契约真源：统一以标准 JSON 输出 `Cooking_Plan`（由 `RunPlanBuilder` 按整值占位符包裹为 JSON 字符串透传，
 * 无花括号冲突）；解析层同时向后兼容历史 `pot:时鱼汤:3,oven:麦烘蛋糕:2` 紧凑串与 JSON 数组。
 */
object CookingPlanner {

    private val lenientJson = AppJson.Lenient

    private data class UnpackedCatalogCacheKey(
        val recipesPath: String,
        val recipesLastModified: Long,
        val recipesLength: Long,
        val unlocksExists: Boolean,
        val unlocksLastModified: Long,
        val unlocksLength: Long,
    )

    private data class UnpackedCatalogCacheEntry(
        val key: UnpackedCatalogCacheKey,
        val recipes: List<CookingRecipe>,
    )

    @Volatile
    private var cachedAssetCatalog: List<CookingRecipe>? = null

    @Volatile
    private var cachedUnpackedCatalog: UnpackedCatalogCacheEntry? = null

    /** PR #1277 / #1317：榨汁机不可放入的食材标签（鱼类、肉与非贝类海鲜；贝类、蛋、奶及其他厨具不受限）。 */
    val JUICER_BANNED_TAGS: Set<String> = setOf(
        "any_fish",
        "freshwater_fish",
        "sea_fish",
        "any_seafood",
        "crab",
        "shrimp",
        "lobster",
        "sea_urchin",
        "meat",
    )

    /** 兼容别名（PR #1277）。 */
    val FISH_INGREDIENT_TAGS: Set<String> = setOf("any_fish", "freshwater_fish", "sea_fish")

    /** PR #1277 / #1317：判断指定食材标签或大类是否允许放入给定厨具。 */
    fun isIngredientAllowedForAppliance(
        ingredientToken: String,
        appliance: CookingAppliance,
        materialCategory: String? = null,
    ): Boolean {
        if (appliance == CookingAppliance.JUICER) {
            if (materialCategory.equals("aquatic", ignoreCase = true)) return false
            val norm = ingredientToken.trim().lowercase(Locale.ROOT)
            if (norm in JUICER_BANNED_TAGS || norm == "aquatic") return false
        }
        return true
    }

    /** PR #1317：按材料大类与完整标签集判断是否允许放入给定厨具（带 shellfish 的贝类优先放行）。 */
    fun isMaterialAllowedForAppliance(
        materialCategory: String?,
        cookingTags: Collection<String>,
        appliance: CookingAppliance,
    ): Boolean {
        if (appliance != CookingAppliance.JUICER) return true
        if (materialCategory.equals("aquatic", ignoreCase = true)) return false
        val normTags = cookingTags.map { it.trim().lowercase(Locale.ROOT) }
        if ("shellfish" in normTags) return true
        return normTags.none { it in JUICER_BANNED_TAGS }
    }

    /** PR #1264：判断菜谱是否为仅限自由烹饪的什锦类专属菜（无菜谱列表入口与批量条）。 */
    fun isFreeOnlyDish(recipe: CookingRecipe): Boolean = recipe.category == CookingCategory.FREE

    /**
     * PR #1233 / #1264：筛选可自动探索的新食谱（未学会且未收录于图鉴、所需食材槽品质不超过上限、库存足够 1 份）。
     * 排序优先级：常规菜谱优先于自由烹饪什锦菜，再按品质从低到高、体力从低到高与名称排序。
     */
    fun findExplorableRecipes(
        catalog: List<CookingRecipe>,
        inventory: Map<String, Int>,
        masteredIds: Set<String> = emptySet(),
        collectedIds: Set<String> = emptySet(),
        maxQuality: CookingQuality? = null,
        filter: CookingPlanFilter = CookingPlanFilter(),
    ): List<CookingRecipe> {
        val knownIds = masteredIds + collectedIds
        val filtered = filterRecipes(catalog, filter.copy(onlyUnmastered = false), emptySet())
        return filtered.filter { recipe ->
            if (recipe.id in knownIds || recipe.name in knownIds) return@filter false
            if (maxQuality != null) {
                val maxSlotRank = recipe.ingredients.maxOfOrNull { CookingQuality.fromRaw(it.quality).rank }
                    ?: recipe.quality.rank
                if (maxSlotRank > maxQuality.rank) return@filter false
            }
            val (craftable, _) = evaluateRecipeAgainstInventory(recipe, inventory)
            craftable > 0
        }.sortedWith(
            compareBy<CookingRecipe> { isFreeOnlyDish(it) }
                .thenBy { it.quality.rank }
                .thenBy { it.stamina }
                .thenBy { it.name },
        )
    }

    /**
     * PR #1233 / #1264：生成批量自动探索计划（每道新菜仅安排 1 轮/1 份，并逐道扣减模拟库存，
     * 同时遵循 PR #1277 榨汁机排除鱼类规则）。
     */
    fun buildAutoExplorePlan(
        catalog: List<CookingRecipe>,
        inventory: Map<String, Int>,
        masteredIds: Set<String> = emptySet(),
        collectedIds: Set<String> = emptySet(),
        maxQuality: CookingQuality? = null,
        maxEntries: Int = MAX_COOKING_PLAN_ENTRIES,
        filter: CookingPlanFilter = CookingPlanFilter(),
    ): CookingPlanPreview {
        val safeMax = maxEntries.coerceIn(1, MAX_COOKING_PLAN_ENTRIES)
        val remainingStock = inventory.mapValues { max(0, it.value) }.toMutableMap()
        val chosen = mutableListOf<CookingPlanEntry>()
        val usedIds = mutableSetOf<String>()

        while (chosen.size < safeMax) {
            val candidates = findExplorableRecipes(
                catalog = catalog,
                inventory = remainingStock,
                masteredIds = masteredIds,
                collectedIds = collectedIds + usedIds,
                maxQuality = maxQuality,
                filter = filter,
            )
            val next = candidates.firstOrNull { it.id !in usedIds } ?: break
            for (slot in next.ingredients) {
                if (!consumeIngredientSlot(slot, remainingStock, next.appliance)) break
            }
            usedIds.add(next.id)
            chosen.add(
                CookingPlanEntry(
                    recipeId = next.id,
                    appliance = next.appliance,
                    rounds = 1,
                ),
            )
        }

        return previewPlan(
            entries = chosen,
            catalog = catalog,
            fallbackToSelectedOnMissing = false,
        )
    }

    /** 解析 `cuisine_recipes.json` 与可选 `cuisine_unlocks.json`。 */
    fun parseCatalog(recipesJson: String, unlocksJson: String? = null): List<CookingRecipe> {
        val unlocksMap: Map<String, String> = if (!unlocksJson.isNullOrBlank()) {
            runCatching {
                val obj = lenientJson.parseToJsonElement(unlocksJson).jsonObject
                obj.entries.mapNotNull { (k, v) ->
                    val text = (v as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()
                    if (k.isNotBlank() && text.isNotEmpty()) k to text else null
                }.toMap()
            }.getOrDefault(emptyMap())
        } else {
            emptyMap()
        }

        val root = runCatching {
            lenientJson.parseToJsonElement(recipesJson).jsonArray
        }.getOrNull() ?: return emptyList()

        val result = ArrayList<CookingRecipe>(root.size)
        for (element in root) {
            val obj = element as? JsonObject ?: continue
            val name = obj.stringField("name").ifBlank { obj.stringField("id") }
            if (name.isBlank()) continue
            val id = obj.stringField("id").ifBlank { name }
            val ingredients = (obj["ingredients"] as? JsonArray).orEmpty().mapNotNull { slotEl ->
                val slotObj = slotEl as? JsonObject ?: return@mapNotNull null
                val accepts = (slotObj["accepts"] as? JsonArray).orEmpty().mapNotNull {
                    (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf { s -> s.isNotEmpty() }
                }
                val label = slotObj.stringField("label").ifBlank { accepts.firstOrNull().orEmpty() }
                if (accepts.isEmpty() && label.isBlank()) return@mapNotNull null
                IngredientSlot(
                    accepts = if (accepts.isNotEmpty()) accepts else listOf(label),
                    label = label,
                    quality = slotObj.stringField("quality").ifBlank { "normal" },
                    isCategory = (slotObj["isCategory"] as? JsonPrimitive)?.booleanOrNull ?: false,
                )
            }
            val tags = (obj["tags"] as? JsonArray).orEmpty().mapNotNull {
                (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf { s -> s.isNotEmpty() }
            }
            result.add(
                CookingRecipe(
                    id = id,
                    name = name,
                    category = CookingCategory.fromRaw(obj.stringField("category")),
                    appliance = CookingAppliance.fromRaw(obj.stringField("appliance")),
                    quality = CookingQuality.fromRaw(obj.stringField("quality")),
                    stamina = (obj["stamina"] as? JsonPrimitive)?.intOrNull ?: 0,
                    ingredients = ingredients,
                    tags = tags,
                    buffFamily = obj.stringField("buffFamily").ifBlank { "none" },
                    buffLabel = obj.stringField("buffLabel"),
                    unlockCondition = unlocksMap[name] ?: unlocksMap[id].orEmpty(),
                ),
            )
        }
        return result
    }

    /** 从本地文件加载食谱目录；文件缺失或损坏时安全返回空列表。 */
    fun loadCatalogFromFile(recipesFile: File, unlocksFile: File? = null): List<CookingRecipe> {
        if (!recipesFile.isFile) return emptyList()
        val recipesText = runCatching { recipesFile.readText(Charsets.UTF_8) }.getOrNull() ?: return emptyList()
        val unlocksText = unlocksFile?.takeIf { it.isFile }?.let {
            runCatching { it.readText(Charsets.UTF_8) }.getOrNull()
        }
        return parseCatalog(recipesText, unlocksText)
    }

    /**
     * 加载离线食谱目录：优先读取已解包的 `pi/resource/data`（兼容热更新覆盖），
     * 缺失或损坏时自动回退至 APK 内置 `assets/data`。
     */
    fun loadCatalogFromAssets(context: Context): List<CookingRecipe> {
        val appContext = context.applicationContext ?: context
        val unpackedDir = File(appContext.filesDir, "pi/resource/data")
        val unpackedRecipes = File(unpackedDir, "cuisine_recipes.json")
        val unpackedUnlocks = File(unpackedDir, "cuisine_unlocks.json")
        if (unpackedRecipes.isFile) {
            val unlocksExists = unpackedUnlocks.isFile
            // 以路径 + mtime + 文件字节数作为缓存键：避免热更新覆写后返回陈旧目录，同时消除重复读盘解析。
            val cacheKey = UnpackedCatalogCacheKey(
                recipesPath = unpackedRecipes.absolutePath,
                recipesLastModified = unpackedRecipes.lastModified(),
                recipesLength = unpackedRecipes.length(),
                unlocksExists = unlocksExists,
                unlocksLastModified = if (unlocksExists) unpackedUnlocks.lastModified() else -1L,
                unlocksLength = if (unlocksExists) unpackedUnlocks.length() else -1L,
            )
            cachedUnpackedCatalog?.takeIf { it.key == cacheKey }?.let { return it.recipes }
            val recipesText = runCatching { unpackedRecipes.readText(Charsets.UTF_8) }
                .onFailure { Timber.w(it, "Failed to read unpacked cuisine_recipes.json") }
                .getOrNull()
            if (!recipesText.isNullOrBlank()) {
                val unlocksText = if (unlocksExists) {
                    runCatching { unpackedUnlocks.readText(Charsets.UTF_8) }.getOrNull()
                } else {
                    null
                } ?: readAssetTextOrNull(appContext, CUISINE_UNLOCKS_ASSET_PATH)
                val parsed = parseCatalog(recipesText, unlocksText)
                if (parsed.isNotEmpty()) {
                    cachedUnpackedCatalog = UnpackedCatalogCacheEntry(cacheKey, parsed)
                    return parsed
                }
            }
        }

        cachedAssetCatalog?.let { return it }
        val assetRecipes = readAssetTextOrNull(appContext, CUISINE_RECIPES_ASSET_PATH) ?: return emptyList()
        val assetUnlocks = readAssetTextOrNull(appContext, CUISINE_UNLOCKS_ASSET_PATH)
        val loaded = parseCatalog(assetRecipes, assetUnlocks)
        if (loaded.isNotEmpty()) {
            cachedAssetCatalog = loaded
        }
        return loaded
    }

    internal fun clearAssetCacheForTest() {
        cachedAssetCatalog = null
        cachedUnpackedCatalog = null
    }

    private fun readAssetTextOrNull(context: Context, assetPath: String): String? = runCatching {
        context.assets.open(assetPath).bufferedReader(Charsets.UTF_8).use { it.readText() }
    }.onFailure { err ->
        Timber.w(err, "Failed to read cooking asset %s", assetPath)
    }.getOrNull()

    /** 清洗食谱名称，剔除分隔符与控制字符。 */
    fun sanitizeRecipeName(raw: String): String? {
        val cleaned = raw
            .replace("\r", "")
            .replace("\n", "")
            .replace(",", "")
            .replace(":", "")
            .replace(";", "")
            .trim()
        if (cleaned.isEmpty() || cleaned.length > MAX_RECIPE_NAME_LENGTH) return null
        return cleaned
    }

    /** 序列化为标准 `Cooking_Plan` JSON 真源（空计划输出空串以保持默认沿用游戏内已选菜谱语义）。 */
    fun serializePlan(entries: List<CookingPlanEntry>): String {
        val clean = entries
            .take(MAX_COOKING_PLAN_ENTRIES)
            .mapNotNull { entry ->
                val cleanId = sanitizeRecipeName(entry.recipeId) ?: return@mapNotNull null
                val cleanName = sanitizeRecipeName(entry.recipeName) ?: cleanId
                val isUnlimited = entry.unlimited || entry.rounds == COOKING_UNLIMITED_PORTIONS
                val normalizedRounds = if (isUnlimited) {
                    COOKING_UNLIMITED_PORTIONS
                } else {
                    entry.rounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                }
                entry.copy(
                    recipeId = cleanId,
                    recipeName = cleanName,
                    rounds = normalizedRounds,
                    unlimited = isUnlimited,
                )
            }
        if (clean.isEmpty()) return ""
        return serializePlanDocument(CookingPlanDocument(entries = clean))
    }

    /** 序列化完整 `Cooking_Plan` JSON 文档（包含保留策略、食材组、螃蟹防误烧护栏与每槽位指定食材）。 */
    fun serializePlanDocument(document: CookingPlanDocument): String {
        val cleanEntries = document.entries
            .take(MAX_COOKING_PLAN_ENTRIES)
            .mapNotNull { entry ->
                val cleanId = sanitizeRecipeName(entry.recipeId) ?: return@mapNotNull null
                val cleanName = sanitizeRecipeName(entry.recipeName) ?: cleanId
                val isUnlimited = entry.unlimited || entry.rounds == COOKING_UNLIMITED_PORTIONS
                val normalizedRounds = if (isUnlimited) {
                    COOKING_UNLIMITED_PORTIONS
                } else {
                    entry.rounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                }
                val fields = LinkedHashMap<String, kotlinx.serialization.json.JsonElement>()
                fields["recipe_id"] = JsonPrimitive(cleanId)
                fields["recipe_name"] = JsonPrimitive(cleanName)
                fields["appliance"] = JsonPrimitive(entry.appliance.id)
                fields["target_count"] = JsonPrimitive(normalizedRounds)
                fields["rounds"] = JsonPrimitive(normalizedRounds)
                if (entry.category.isNotBlank()) {
                    fields["category"] = JsonPrimitive(entry.category.trim())
                }
                if (entry.unlockFirst) {
                    fields["unlock_first"] = JsonPrimitive(true)
                }
                entry.mastered?.let { fields["mastered"] = JsonPrimitive(it) }
                val cleanIngredients = entry.ingredients.mapNotNull { ing ->
                    val cleanIngName = ing.name.trim()
                    if (cleanIngName.isNotEmpty() && ing.count > 0) {
                        CookingPlanIngredient(name = cleanIngName, count = ing.count)
                    } else {
                        null
                    }
                }
                if (cleanIngredients.isNotEmpty()) {
                    fields["ingredients"] = JsonArray(
                        cleanIngredients.map { ing ->
                            JsonObject(
                                mapOf(
                                    "name" to JsonPrimitive(ing.name),
                                    "count" to JsonPrimitive(ing.count),
                                ),
                            )
                        },
                    )
                }
                if (entry.slotMaterials.isNotEmpty()) {
                    fields["slot_materials"] = JsonArray(
                        entry.slotMaterials.map { slot ->
                            JsonArray(slot.map { JsonPrimitive(it.trim()) })
                        },
                    )
                }
                if (entry.followPrevious.isNotEmpty()) {
                    fields["follow_previous"] = JsonArray(
                        entry.followPrevious.filter { it >= 0 }.distinct().map { JsonPrimitive(it) },
                    )
                }
                JsonObject(fields)
            }

        val root = LinkedHashMap<String, kotlinx.serialization.json.JsonElement>()
        root["version"] = JsonPrimitive(document.version.coerceAtLeast(1))
        if (document.maxStars != 3) {
            root["max_stars"] = JsonPrimitive(document.maxStars.coerceIn(1, 3))
        }
        // 显式声明（包括显式 true）或关闭状态都必须写出，防止 RunPlanBuilder/C++ 用账号默认值静默覆盖计划意图。
        if (!document.crabGuardEnabled || document.hasExplicitCrabGuard) {
            root["crab_guard_enabled"] = JsonPrimitive(document.crabGuardEnabled)
        }
        // 与 crab_guard_enabled 保持对称的三态语义：显式声明（含显式空数组覆盖）或非空禁用清单均写出。
        val cleanExcluded = document.excludedItems
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .distinct()
        if (cleanExcluded.isNotEmpty() || document.hasExplicitExcludedItems) {
            root["excluded_items"] = JsonArray(cleanExcluded.map { JsonPrimitive(it) })
        }
        document.fallbackToSelected?.let { root["fallback_to_selected"] = JsonPrimitive(it) }
        document.exploreUnmastered?.let { root["explore_unmastered"] = JsonPrimitive(it) }
        if (document.explore) {
            root["explore"] = JsonPrimitive(true)
        }
        if (document.reserves.isNotEmpty()) {
            val reservesObj = LinkedHashMap<String, kotlinx.serialization.json.JsonElement>()
            for ((matId, rule) in document.reserves) {
                if (matId.isBlank() || rule.isEmpty) continue
                if (!rule.isByStar) {
                    reservesObj[matId] = JsonPrimitive(rule.legacyTotal.coerceAtLeast(0))
                } else {
                    val rFields = LinkedHashMap<String, kotlinx.serialization.json.JsonElement>()
                    rule.stars?.filter { it in 1..3 }?.distinct()?.sorted()?.takeIf { it.isNotEmpty() }?.let { st ->
                        rFields["stars"] = JsonArray(st.map { JsonPrimitive(it) })
                    }
                    if (rule.keep.isNotEmpty()) {
                        val keepObj = LinkedHashMap<String, kotlinx.serialization.json.JsonElement>()
                        for ((lvl, cnt) in rule.keep.toSortedMap()) {
                            if (lvl !in 0..3) continue
                            if (cnt == COOKING_KEEP_ALL || cnt > 0) {
                                keepObj[lvl.toString()] = JsonPrimitive(cnt)
                            }
                        }
                        if (keepObj.isNotEmpty()) {
                            rFields["keep"] = JsonObject(keepObj)
                        }
                    }
                    if (rFields.isNotEmpty()) {
                        reservesObj[matId] = JsonObject(rFields)
                    }
                }
            }
            if (reservesObj.isNotEmpty()) {
                root["reserves"] = JsonObject(reservesObj)
            }
        }
        val cleanGroups = CookingIngredientPolicy.sanitizeCustomGroups(document.ingredientGroups)
        if (cleanGroups.isNotEmpty()) {
            root["ingredient_groups"] = JsonArray(
                cleanGroups.map { g ->
                    JsonObject(
                        mapOf(
                            "id" to JsonPrimitive(g.id),
                            "name" to JsonPrimitive(g.name),
                            "items" to JsonArray(
                                g.items.map { item ->
                                    val m = LinkedHashMap<String, kotlinx.serialization.json.JsonElement>()
                                    m["id"] = JsonPrimitive(item.id)
                                    item.maxStars?.let { m["max_stars"] = JsonPrimitive(it) }
                                    JsonObject(m)
                                },
                            ),
                        ),
                    )
                },
            )
        }
        root["entries"] = JsonArray(cleanEntries)
        return JsonObject(root).toString()
    }

    /** 反序列化完整 `Cooking_Plan` 文档（优先标准 JSON 对象/数组，同时向后兼容旧 `pot:id:rounds` 紧凑串）。 */
    fun parsePlanDocument(raw: String?): CookingPlanDocument {
        val trimmed = raw?.trim().orEmpty()
        if (trimmed.isEmpty()) return CookingPlanDocument()

        if (trimmed.startsWith("{")) {
            return runCatching {
                parseJsonPlanObject(lenientJson.parseToJsonElement(trimmed).jsonObject)
            }.getOrDefault(CookingPlanDocument())
        }
        if (trimmed.startsWith("[")) {
            val entries = runCatching {
                lenientJson.parseToJsonElement(trimmed).jsonArray.mapNotNull { el ->
                    (el as? JsonObject)?.let(::parseJsonPlanEntry)
                }.take(MAX_COOKING_PLAN_ENTRIES)
            }.getOrDefault(emptyList())
            return CookingPlanDocument(entries = entries)
        }

        // 向后兼容历史紧凑格式：`pot:和煦花果茶:3,oven:麦烘蛋糕:2`
        val result = ArrayList<CookingPlanEntry>()
        for (token in trimmed.split(",", "\uFF0C", "\n", ";")) {
            val part = token.trim()
            if (part.isEmpty()) continue
            val segs = part.split(":")
            val entry = when (segs.size) {
                1 -> {
                    val id = sanitizeRecipeName(segs[0]) ?: continue
                    CookingPlanEntry(id, CookingAppliance.ANY, 1)
                }
                2 -> {
                    val maybeRounds = segs[1].trim().toIntOrNull()
                    if (maybeRounds != null) {
                        val id = sanitizeRecipeName(segs[0]) ?: continue
                        val unlimited = maybeRounds == COOKING_UNLIMITED_PORTIONS
                        val rounds = if (unlimited) COOKING_UNLIMITED_PORTIONS else maybeRounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                        CookingPlanEntry(id, CookingAppliance.ANY, rounds, unlimited = unlimited)
                    } else {
                        val appliance = CookingAppliance.fromRaw(segs[0])
                        val id = sanitizeRecipeName(segs[1]) ?: continue
                        CookingPlanEntry(id, appliance, 1)
                    }
                }
                else -> {
                    val appliance = CookingAppliance.fromRaw(segs[0])
                    val id = sanitizeRecipeName(segs[1]) ?: continue
                    val rawRounds = segs[2].trim().toIntOrNull() ?: 1
                    val unlimited = rawRounds == COOKING_UNLIMITED_PORTIONS
                    val rounds = if (unlimited) COOKING_UNLIMITED_PORTIONS else rawRounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                    CookingPlanEntry(id, appliance, rounds, unlimited = unlimited)
                }
            }
            result.add(entry)
            if (result.size >= MAX_COOKING_PLAN_ENTRIES) break
        }
        return CookingPlanDocument(entries = result)
    }

    /** 反序列化烹饪计划条目列表，同时兼容标准 JSON 对象、JSON 数组与历史紧凑格式。 */
    fun parsePlan(raw: String?): List<CookingPlanEntry> = parsePlanDocument(raw).entries

    private fun parseJsonPlanObject(root: JsonObject): CookingPlanDocument {
        val version = (root["version"] as? JsonPrimitive)?.intOrNull ?: COOKING_PLAN_SCHEMA_VERSION
        val maxStars = ((root["max_stars"] ?: root["maxStars"]) as? JsonPrimitive)?.intOrNull?.coerceIn(1, 3) ?: 3
        val explicitCrabGuard = ((root["crab_guard_enabled"] ?: root["crabGuardEnabled"]) as? JsonPrimitive)?.booleanOrNull
        val hasExplicitCrabGuard = explicitCrabGuard != null
        val crabGuard = explicitCrabGuard ?: true
        val excludedArr = (root["excluded_items"] ?: root["excludedItems"]) as? JsonArray
        val hasExplicitExcludedItems = excludedArr != null
        val excludedItems = excludedArr.orEmpty()
            .mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf { s -> s.isNotEmpty() } }
            .distinct()
        val fallback = ((root["fallback_to_selected"] ?: root["fallbackToSelected"]) as? JsonPrimitive)?.booleanOrNull
        val exploreUnmastered = ((root["explore_unmastered"] ?: root["exploreUnmastered"]) as? JsonPrimitive)?.booleanOrNull
        val explore = (root["explore"] as? JsonPrimitive)?.booleanOrNull ?: false

        val reserves = LinkedHashMap<String, IngredientReserveRule>()
        val reservesObj = root["reserves"] as? JsonObject
        if (reservesObj != null) {
            for ((matId, el) in reservesObj) {
                if (matId.isBlank()) continue
                when (el) {
                    is JsonPrimitive -> {
                        val legacy = el.intOrNull
                        if (legacy != null && legacy >= 0) {
                            reserves[matId] = IngredientReserveRule(legacyTotal = legacy)
                        }
                    }
                    is JsonObject -> {
                        val stars = (el["stars"] as? JsonArray)?.mapNotNull {
                            (it as? JsonPrimitive)?.intOrNull?.takeIf { s -> s in 1..3 }
                        }?.distinct()?.sorted()?.takeIf { it.isNotEmpty() }
                        val keep = LinkedHashMap<Int, Int>()
                        val keepObj = el["keep"] as? JsonObject
                        if (keepObj != null) {
                            for ((sk, sv) in keepObj) {
                                val lvl = sk.toIntOrNull()?.takeIf { it in 0..3 } ?: continue
                                val prim = sv as? JsonPrimitive ?: continue
                                val cnt = prim.intOrNull ?: when (prim.contentOrNull?.trim()?.lowercase(Locale.ROOT)) {
                                    "inf", "all", "\u221E" -> COOKING_KEEP_ALL
                                    else -> null
                                } ?: continue
                                if (cnt == COOKING_KEEP_ALL || cnt >= 0) {
                                    keep[lvl] = cnt
                                }
                            }
                        }
                        val rule = IngredientReserveRule(keep = keep, stars = stars)
                        if (!rule.isEmpty) reserves[matId] = rule
                    }
                    else -> Unit
                }
            }
        }

        val groups = ArrayList<IngredientGroup>()
        val groupsArr = (root["ingredient_groups"] ?: root["ingredientGroups"]) as? JsonArray
        if (groupsArr != null) {
            for (gEl in groupsArr) {
                val gObj = gEl as? JsonObject ?: continue
                val gid = gObj.stringField("id")
                val gName = gObj.stringField("name")
                if (gid.isBlank() || gName.isBlank()) continue
                val items = (gObj["items"] as? JsonArray).orEmpty().mapNotNull { iv ->
                    when (iv) {
                        is JsonPrimitive -> iv.contentOrNull?.trim()?.takeIf { it.isNotEmpty() }?.let { IngredientGroupItem(it) }
                        is JsonObject -> {
                            val itemId = iv.stringField("id")
                            if (itemId.isBlank()) return@mapNotNull null
                            val ms = ((iv["max_stars"] ?: iv["maxStars"]) as? JsonPrimitive)?.intOrNull?.takeIf { it in 1..3 }
                            IngredientGroupItem(itemId, ms)
                        }
                        else -> null
                    }
                }
                groups.add(IngredientGroup(id = gid, name = gName, items = items))
            }
        }

        val entriesArr = (root["entries"] ?: root["recipes"]) as? JsonArray
        val entries = entriesArr.orEmpty().mapNotNull { el ->
            (el as? JsonObject)?.let(::parseJsonPlanEntry)
        }.take(MAX_COOKING_PLAN_ENTRIES)

        return CookingPlanDocument(
            version = version,
            entries = entries,
            reserves = reserves,
            ingredientGroups = CookingIngredientPolicy.sanitizeCustomGroups(groups),
            maxStars = maxStars,
            crabGuardEnabled = crabGuard,
            fallbackToSelected = fallback,
            exploreUnmastered = exploreUnmastered,
            explore = explore,
            hasExplicitCrabGuard = hasExplicitCrabGuard,
            excludedItems = excludedItems,
            hasExplicitExcludedItems = hasExplicitExcludedItems,
        )
    }

    private fun parseJsonPlanEntry(obj: JsonObject): CookingPlanEntry? {
        val rawId = obj.stringField("recipe_id")
            .ifBlank { obj.stringField("recipeId") }
            .ifBlank { obj.stringField("recipe_name") }
            .ifBlank { obj.stringField("name") }
            .ifBlank { obj.stringField("recipe") }
        val id = sanitizeRecipeName(rawId) ?: return null
        val name = sanitizeRecipeName(
            obj.stringField("recipe_name")
                .ifBlank { obj.stringField("recipeName") }
                .ifBlank { obj.stringField("name") }
                .ifBlank { id },
        ) ?: id
        val appliance = CookingAppliance.fromRaw(obj.stringField("appliance"))
        val category = obj.stringField("category")
        val rawCountPrim = (obj["rounds"] ?: obj["target_count"] ?: obj["portions"] ?: obj["count"]) as? JsonPrimitive
        val rawRounds = rawCountPrim?.intOrNull ?: when (rawCountPrim?.contentOrNull?.trim()?.lowercase(Locale.ROOT)) {
            "inf", "unlimited", "\u221E" -> COOKING_UNLIMITED_PORTIONS
            else -> 1
        }
        val unlimited = rawRounds == COOKING_UNLIMITED_PORTIONS
        val clampedRounds = if (unlimited) {
            COOKING_UNLIMITED_PORTIONS
        } else {
            rawRounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
        }
        val slotMaterials = ((obj["slot_materials"] ?: obj["slotMaterials"] ?: obj["materials"]) as? JsonArray)
            .orEmpty()
            .map { slotEl ->
                when (slotEl) {
                    is JsonPrimitive -> listOfNotNull(slotEl.contentOrNull?.trim()?.takeIf { it.isNotEmpty() })
                    is JsonArray -> slotEl.mapNotNull { (it as? JsonPrimitive)?.contentOrNull?.trim()?.takeIf { s -> s.isNotEmpty() } }
                    else -> emptyList()
                }
            }
        val followPrevious = ((obj["follow_previous"] ?: obj["followPrevious"]) as? JsonArray)
            .orEmpty()
            .mapNotNull { (it as? JsonPrimitive)?.intOrNull?.takeIf { idx -> idx >= 0 } }
        val unlockFirst = ((obj["unlock_first"] ?: obj["unlockFirst"] ?: obj["unlock"]) as? JsonPrimitive)?.booleanOrNull ?: false
        val mastered = (obj["mastered"] as? JsonPrimitive)?.booleanOrNull
        val ingredients = (obj["ingredients"] as? JsonArray).orEmpty().mapNotNull { ingEl ->
            val ingObj = ingEl as? JsonObject ?: return@mapNotNull null
            val ingName = ingObj.stringField("name")
            if (ingName.isEmpty()) return@mapNotNull null
            val countEl = ingObj["count"]
            val ingCount = if (countEl == null) {
                1
            } else {
                (countEl as? JsonPrimitive)?.intOrNull ?: return@mapNotNull null
            }
            if (ingCount <= 0) return@mapNotNull null
            CookingPlanIngredient(name = ingName, count = ingCount)
        }
        return CookingPlanEntry(
            recipeId = id,
            appliance = appliance,
            rounds = clampedRounds,
            recipeName = name,
            category = category,
            slotMaterials = slotMaterials,
            followPrevious = followPrevious,
            unlockFirst = unlockFirst,
            unlimited = unlimited,
            ingredients = ingredients,
            mastered = mastered,
        )
    }

    /** 按厨具、菜系、品质上限、未掌握状态与关键词筛选菜谱。 */
    fun filterRecipes(
        catalog: List<CookingRecipe>,
        filter: CookingPlanFilter,
        masteredIds: Set<String> = emptySet(),
    ): List<CookingRecipe> {
        val q = filter.query.trim().lowercase(Locale.ROOT)
        return catalog.filter { recipe ->
            if (filter.appliance != null && filter.appliance != CookingAppliance.ANY &&
                recipe.appliance != CookingAppliance.ANY && recipe.appliance != filter.appliance
            ) {
                return@filter false
            }
            if (filter.category != null && recipe.category != filter.category) {
                return@filter false
            }
            if (filter.maxQuality != null && recipe.quality.rank > filter.maxQuality.rank) {
                return@filter false
            }
            if (filter.onlyUnmastered && (recipe.id in masteredIds || recipe.name in masteredIds)) {
                return@filter false
            }
            if (q.isNotEmpty()) {
                val matched = recipe.name.lowercase(Locale.ROOT).contains(q) ||
                    recipe.tags.any { it.lowercase(Locale.ROOT).contains(q) } ||
                    recipe.ingredients.any { slot ->
                        slot.label.lowercase(Locale.ROOT).contains(q) ||
                            slot.accepts.any { it.lowercase(Locale.ROOT).contains(q) }
                    }
                if (!matched) return@filter false
            }
            true
        }
    }

    /**
     * 计算单道菜谱在给定库存下最多可制作的份数，以及单份缺少的食材标签。
     * 逐份模拟扣减，确保同一菜谱多个相同食材槽（例如双蘑菇）正确叠加消耗。
     */
    fun evaluateRecipeAgainstInventory(
        recipe: CookingRecipe,
        inventory: Map<String, Int>,
    ): Pair<Int, List<String>> {
        if (recipe.ingredients.isEmpty()) return 0 to emptyList()
        val stock = inventory.mapValues { max(0, it.value) }.toMutableMap()
        val firstMissing = mutableListOf<String>()

        // 先检查首份，收集精确缺口
        val probe = stock.toMutableMap()
        var canMakeFirst = true
        for (slot in recipe.ingredients) {
            if (!consumeIngredientSlot(slot, probe, recipe.appliance)) {
                canMakeFirst = false
                firstMissing.add(slot.label)
            }
        }
        if (!canMakeFirst) return 0 to firstMissing

        var count = 0
        val cap = 999
        while (count < cap) {
            var ok = true
            val snapshot = stock.toMutableMap()
            for (slot in recipe.ingredients) {
                if (!consumeIngredientSlot(slot, snapshot, recipe.appliance)) {
                    ok = false
                    break
                }
            }
            if (!ok) break
            stock.clear()
            stock.putAll(snapshot)
            count++
        }
        return count to emptyList()
    }

    /** 按库存反推可做菜谱并按「可做优先 → 未满熟练度优先 → 可做份数高优先 → 缺口少优先」排序。 */
    fun reverseLookupByInventory(
        catalog: List<CookingRecipe>,
        inventory: Map<String, Int>,
        masteredIds: Set<String> = emptySet(),
        proficiencyTarget: Int = 3,
        currentProficiency: Map<String, Int> = emptyMap(),
        filter: CookingPlanFilter = CookingPlanFilter(),
    ): List<InventoryReverseMatch> {
        val candidates = filterRecipes(catalog, filter, masteredIds)
        return candidates.map { recipe ->
            val (craftable, missing) = evaluateRecipeAgainstInventory(recipe, inventory)
            val current = currentProficiency[recipe.id] ?: currentProficiency[recipe.name] ?: 0
            val remaining = if (recipe.id in masteredIds || recipe.name in masteredIds) {
                0
            } else {
                max(0, proficiencyTarget - current)
            }
            InventoryReverseMatch(
                recipe = recipe,
                maxCraftableDishes = craftable,
                missingIngredients = missing,
                proficiencyRemaining = remaining,
            )
        }.sortedWith(
            compareByDescending<InventoryReverseMatch> { it.maxCraftableDishes > 0 }
                .thenByDescending { it.proficiencyRemaining > 0 }
                .thenByDescending { it.maxCraftableDishes }
                .thenBy { it.missingIngredients.size }
                .thenBy { it.recipe.stamina }
                .thenBy { it.recipe.name },
        )
    }

    /**
     * 基于库存与熟练度缺口生成多菜谱执行计划。
     * 若库存为空或无法匹配任何菜谱，返回空列表并保留 [fallbackToSelectedOnMissing] 供运行期回退。
     */
    fun buildRecommendedPlan(
        catalog: List<CookingRecipe>,
        inventory: Map<String, Int>,
        maxEntries: Int = 6,
        batchSize: Int = 5,
        masteredIds: Set<String> = emptySet(),
        proficiencyTarget: Int = 3,
        currentProficiency: Map<String, Int> = emptyMap(),
        filter: CookingPlanFilter = CookingPlanFilter(),
        fallbackToSelectedOnMissing: Boolean = true,
    ): CookingPlanPreview {
        val safeBatch = max(1, batchSize)
        val safeMaxEntries = maxEntries.coerceIn(1, MAX_COOKING_PLAN_ENTRIES)
        val remainingStock = inventory.mapValues { max(0, it.value) }.toMutableMap()
        val chosenEntries = mutableListOf<CookingPlanEntry>()
        val usedRecipeIds = mutableSetOf<String>()

        while (chosenEntries.size < safeMaxEntries) {
            val ranked = reverseLookupByInventory(
                catalog = catalog,
                inventory = remainingStock,
                masteredIds = masteredIds,
                proficiencyTarget = proficiencyTarget,
                currentProficiency = currentProficiency,
                filter = filter,
            )
            val next = ranked.firstOrNull { it.maxCraftableDishes > 0 && it.recipe.id !in usedRecipeIds }
                ?: break

            // 未满熟练度菜谱优先按熟练度缺口安排份数，否则消耗当前可用库存最多 3 轮
            val desiredDishes = if (next.proficiencyRemaining > 0) {
                min(next.maxCraftableDishes, next.proficiencyRemaining)
            } else {
                min(next.maxCraftableDishes, safeBatch * 3)
            }
            val dishesToMake = max(1, desiredDishes)
            val rounds = ceil(dishesToMake.toDouble() / safeBatch.toDouble()).toInt()
                .coerceIn(1, MAX_COOKING_PLAN_ROUNDS)

            // 模拟扣减库存
            repeat(dishesToMake) {
                for (slot in next.recipe.ingredients) {
                    if (!consumeIngredientSlot(slot, remainingStock, next.recipe.appliance)) break
                }
            }

            usedRecipeIds.add(next.recipe.id)
            chosenEntries.add(
                CookingPlanEntry(
                    recipeId = next.recipe.id,
                    appliance = next.recipe.appliance,
                    rounds = rounds,
                ),
            )
        }

        return previewPlan(
            entries = chosenEntries,
            catalog = catalog,
            fallbackToSelectedOnMissing = fallbackToSelectedOnMissing,
        )
    }

    /** 汇总计划总轮数与预估消耗体力。 */
    fun previewPlan(
        entries: List<CookingPlanEntry>,
        catalog: List<CookingRecipe>,
        fallbackToSelectedOnMissing: Boolean = true,
    ): CookingPlanPreview {
        val byId = catalog.associateBy { it.id }
        val byName = catalog.associateBy { it.name }
        var totalRounds = 0
        var estimatedStamina = 0
        for (entry in entries) {
            val rounds = if (entry.unlimited || entry.rounds == COOKING_UNLIMITED_PORTIONS) {
                1
            } else {
                entry.rounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
            }
            totalRounds += rounds
            val recipe = byId[entry.recipeId] ?: byName[entry.recipeId]
            if (recipe != null) {
                estimatedStamina += recipe.stamina * rounds
            }
        }
        return CookingPlanPreview(
            entries = entries,
            totalRounds = totalRounds,
            estimatedStamina = estimatedStamina,
            fallbackToSelectedOnMissing = fallbackToSelectedOnMissing,
        )
    }

    /**
     * PR #1881：解析 `cuisine_proficiency.json`（`{"normal":5,"purple":null,"gold":3}`），异常时回退默认值。
     */
    fun parseProficiencyThresholds(rawJson: String): CookingProficiencyThresholds {
        if (rawJson.isBlank()) return CookingProficiencyThresholds.DEFAULT
        return runCatching {
            val obj = lenientJson.parseToJsonElement(rawJson).jsonObject
            fun readOpt(key: String, fallback: Int?): Int? {
                val el = obj[key] ?: return fallback
                if (el is kotlinx.serialization.json.JsonNull) return null
                val num = (el as? JsonPrimitive)?.intOrNull ?: return fallback
                return num.takeIf { it > 0 }
            }
            CookingProficiencyThresholds(
                normal = readOpt("normal", CookingProficiencyThresholds.DEFAULT.normal),
                purple = readOpt("purple", CookingProficiencyThresholds.DEFAULT.purple),
                gold = readOpt("gold", CookingProficiencyThresholds.DEFAULT.gold),
            )
        }.getOrDefault(CookingProficiencyThresholds.DEFAULT)
    }

    fun loadProficiencyThresholdsFromFile(file: File): CookingProficiencyThresholds {
        if (!file.isFile) return CookingProficiencyThresholds.DEFAULT
        return parseProficiencyThresholds(file.readText(Charsets.UTF_8))
    }

    fun loadProficiencyThresholdsFromAssets(context: Context): CookingProficiencyThresholds {
        return runCatching {
            context.assets.open("data/cuisine_proficiency.json").bufferedReader(Charsets.UTF_8).use {
                parseProficiencyThresholds(it.readText())
            }
        }.getOrDefault(CookingProficiencyThresholds.DEFAULT)
    }

    /**
     * PR #1690 / #1881：按菜谱分类、品质与熟练度估算所需轮数。
     * - `portions == COOKING_UNLIMITED_PORTIONS` 返回 null（用完为止）；
     * - 自由烹饪专属（`FREE`）无数量条，固定 1 份/轮（`EXACT`）；
     * - 熟练度 >= 2（已掌握）或份数 <= 1：按每轮最多 5 份精确折算（`EXACT`）；
     * - 未掌握或未知熟练度：先按品质阈值（普通 5 / 金色 3）逐份做，超出部分每轮 5 份；<= 阈值为 `MOST`，> 阈值为 `ABOUT`；
     * - 紫色（阈值 null）始终按每轮 1 份记为 `ABOUT`。
     */
    fun estimateRecipeRounds(
        recipe: CookingRecipe,
        portions: Int,
        proficiency: Int? = null,
        thresholds: CookingProficiencyThresholds = CookingProficiencyThresholds.DEFAULT,
    ): RecipeRoundEstimate? {
        if (portions == COOKING_UNLIMITED_PORTIONS) return null
        if (portions <= 0) return RecipeRoundEstimate(0, RoundBound.EXACT)
        if (recipe.category == CookingCategory.FREE) {
            return RecipeRoundEstimate(portions, RoundBound.EXACT)
        }
        if ((proficiency != null && proficiency >= 2) || portions <= 1) {
            return RecipeRoundEstimate((portions + 4) / 5, RoundBound.EXACT)
        }
        val threshold = thresholds.forQuality(recipe.quality)
            ?: return RecipeRoundEstimate(portions, RoundBound.ABOUT)
        val single = minOf(portions, threshold)
        val batchRounds = ((portions - single) + 4) / 5
        val bound = if (portions > threshold) RoundBound.ABOUT else RoundBound.MOST
        return RecipeRoundEstimate(single + batchRounds, bound)
    }

    /**
     * 扣减单个食材槽 1 份库存；对单 token 槽位（`accepts.size == 1`）同步扣减 `accepts[0]` 与 `label` 这对别名键，
     * 防御调用方传入双键（英文/ID + 中文标签）映射时发生 2× 重复计数。
     */
    private fun consumeIngredientSlot(
        slot: IngredientSlot,
        stock: MutableMap<String, Int>,
        appliance: CookingAppliance = CookingAppliance.ANY,
    ): Boolean {
        val chosen = pickBestIngredientKey(slot, stock, appliance) ?: return false
        stock[chosen] = max(0, (stock[chosen] ?: 0) - 1)
        if (slot.accepts.size == 1) {
            val soleToken = slot.accepts[0]
            val label = slot.label.trim()
            if (label.isNotEmpty() && label != soleToken) {
                val pairedAlias = when (chosen) {
                    soleToken -> label
                    label -> soleToken
                    else -> null
                }
                if (pairedAlias != null && pairedAlias in stock) {
                    stock[pairedAlias] = max(0, (stock[pairedAlias] ?: 0) - 1)
                }
            }
        }
        return true
    }

    /** 在可用库存中为食材槽挑选存量最充足的匹配键（PR #1277：榨汁机自动排除鱼类食材）。 */
    private fun pickBestIngredientKey(
        slot: IngredientSlot,
        stock: Map<String, Int>,
        appliance: CookingAppliance = CookingAppliance.ANY,
    ): String? {
        var bestKey: String? = null
        var bestQty = 0
        for (token in slot.accepts) {
            if (!isIngredientAllowedForAppliance(token, appliance)) continue
            val qty = stock[token] ?: 0
            if (qty > bestQty) {
                bestQty = qty
                bestKey = token
            }
        }
        if (slot.label.isNotBlank() && isIngredientAllowedForAppliance(slot.label, appliance)) {
            val labelQty = stock[slot.label] ?: 0
            if (labelQty > bestQty) {
                bestKey = slot.label
            }
        }
        return bestKey
    }

    private fun JsonObject.stringField(key: String): String {
        return (this[key] as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()
    }
}
