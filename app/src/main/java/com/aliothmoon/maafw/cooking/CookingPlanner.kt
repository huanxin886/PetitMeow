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
 * 序列化格式：`pot:时鱼汤:3,oven:麦烘蛋糕:2`
 * 与 `ShopBuyCatalog` 一致，避免 JSON 花括号与 `RunPlanBuilder` 的 `{placeholder}` 替换冲突。
 */
object CookingPlanner {

    private val lenientJson = AppJson.Lenient

    @Volatile
    private var cachedAssetCatalog: List<CookingRecipe>? = null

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
                val key = pickBestIngredientKey(slot, remainingStock, next.appliance) ?: break
                remainingStock[key] = max(0, (remainingStock[key] ?: 0) - 1)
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
            val recipesText = runCatching { unpackedRecipes.readText(Charsets.UTF_8) }
                .onFailure { Timber.w(it, "Failed to read unpacked cuisine_recipes.json") }
                .getOrNull()
            if (!recipesText.isNullOrBlank()) {
                val unlocksText = unpackedUnlocks.takeIf { it.isFile }?.let { file ->
                    runCatching { file.readText(Charsets.UTF_8) }.getOrNull()
                } ?: readAssetTextOrNull(appContext, CUISINE_UNLOCKS_ASSET_PATH)
                val parsed = parseCatalog(recipesText, unlocksText)
                if (parsed.isNotEmpty()) return parsed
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

    /** 序列化为 `appliance:recipeId:rounds` 逗号分隔格式。 */
    fun serializePlan(entries: List<CookingPlanEntry>): String {
        return entries
            .take(MAX_COOKING_PLAN_ENTRIES)
            .mapNotNull { entry ->
                val cleanId = sanitizeRecipeName(entry.recipeId) ?: return@mapNotNull null
                val clampedRounds = entry.rounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                "${entry.appliance.id}:$cleanId:$clampedRounds"
            }
            .joinToString(",")
    }

    /** 反序列化烹饪计划字符串，同时兼容紧凑格式与 JSON 数组。 */
    fun parsePlan(raw: String?): List<CookingPlanEntry> {
        val trimmed = raw?.trim().orEmpty()
        if (trimmed.isEmpty()) return emptyList()
        if (trimmed.startsWith("[")) {
            val fromJson = runCatching {
                lenientJson.parseToJsonElement(trimmed).jsonArray.mapNotNull { el ->
                    val obj = el as? JsonObject ?: return@mapNotNull null
                    val id = sanitizeRecipeName(obj.stringField("recipeId").ifBlank { obj.stringField("name") })
                        ?: return@mapNotNull null
                    val appliance = CookingAppliance.fromRaw(obj.stringField("appliance"))
                    val rounds = ((obj["rounds"] as? JsonPrimitive)?.intOrNull ?: 1)
                        .coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                    CookingPlanEntry(id, appliance, rounds)
                }
            }.getOrNull()
            if (fromJson != null) return fromJson.take(MAX_COOKING_PLAN_ENTRIES)
        }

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
                        CookingPlanEntry(id, CookingAppliance.ANY, maybeRounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS))
                    } else {
                        val appliance = CookingAppliance.fromRaw(segs[0])
                        val id = sanitizeRecipeName(segs[1]) ?: continue
                        CookingPlanEntry(id, appliance, 1)
                    }
                }
                else -> {
                    val appliance = CookingAppliance.fromRaw(segs[0])
                    val id = sanitizeRecipeName(segs[1]) ?: continue
                    val rounds = (segs[2].trim().toIntOrNull() ?: 1).coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
                    CookingPlanEntry(id, appliance, rounds)
                }
            }
            result.add(entry)
            if (result.size >= MAX_COOKING_PLAN_ENTRIES) break
        }
        return result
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
            val chosen = pickBestIngredientKey(slot, probe, recipe.appliance)
            if (chosen == null) {
                canMakeFirst = false
                firstMissing.add(slot.label)
            } else {
                probe[chosen] = (probe[chosen] ?: 0) - 1
            }
        }
        if (!canMakeFirst) return 0 to firstMissing

        var count = 0
        val cap = 999
        while (count < cap) {
            var ok = true
            val snapshot = stock.toMutableMap()
            for (slot in recipe.ingredients) {
                val chosen = pickBestIngredientKey(slot, snapshot, recipe.appliance)
                if (chosen == null) {
                    ok = false
                    break
                }
                snapshot[chosen] = (snapshot[chosen] ?: 0) - 1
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
                    val key = pickBestIngredientKey(slot, remainingStock, next.recipe.appliance) ?: break
                    remainingStock[key] = max(0, (remainingStock[key] ?: 0) - 1)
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
            val rounds = entry.rounds.coerceIn(1, MAX_COOKING_PLAN_ROUNDS)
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
        if (bestKey == null && slot.label.isNotBlank() &&
            isIngredientAllowedForAppliance(slot.label, appliance)
        ) {
            val labelQty = stock[slot.label] ?: 0
            if (labelQty > 0) bestKey = slot.label
        }
        return bestKey
    }

    private fun JsonObject.stringField(key: String): String {
        return (this[key] as? JsonPrimitive)?.contentOrNull?.trim().orEmpty()
    }
}
