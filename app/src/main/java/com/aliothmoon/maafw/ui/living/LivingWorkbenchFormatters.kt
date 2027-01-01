package com.aliothmoon.maafw.ui.living

import androidx.annotation.StringRes
import androidx.compose.material3.MaterialTheme
import androidx.compose.runtime.Composable
import androidx.compose.ui.graphics.Color
import androidx.compose.ui.graphics.luminance
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.backpack.BagSectionId
import com.aliothmoon.maafw.crafting.CraftMaterialCatalog
import com.aliothmoon.maafw.crafting.CraftQueueEntry
import com.aliothmoon.maafw.crafting.MaterialCategory
import com.aliothmoon.maafw.crafting.MaterialShelf
import com.aliothmoon.maafw.living.LivingCatalog
import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.SerialName
import kotlinx.serialization.Serializable
import kotlinx.serialization.encodeToString

/** 单件制作队列数量 UI 上限（对齐游戏单批上限与 `kCraftQueueMaxCount = 99`）。 */
const val LIVING_CRAFT_MIN_COUNT: Int = 1
const val LIVING_CRAFT_MAX_COUNT: Int = 99

/** 与 `agent/src/tasks/craft_shop/task_craft_queue.cpp` 严格对齐的 `PetitCraftQueue` 启动载荷。 */
@Serializable
data class PetitCraftQueuePayload(
    val session: String,
    @SerialName("account_key")
    val accountKey: String = "",
    val queue: List<PetitCraftQueueOrderPayload>,
)

@Serializable
data class PetitCraftQueueOrderPayload(
    val id: String,
    val name: String,
    val count: Int,
)

/**
 * 构造标准 `PetitCraftQueue` `custom_action_param` JSON 载荷：
 * - `session` 仅含 `[a-zA-Z0-9_-]` 且长度 `1..64`；
 * - 逐项校验非空名称与去重，件数钳制到 `1..99`；
 * - 队列为空或无有效项时返回 `null`。
 */
fun buildCraftQueueLaunchJson(
    session: String,
    accountKey: String,
    entries: List<CraftQueueEntry>,
    resolveFurnitureName: (String) -> String?,
): String? {
    val safeSession = session.trim()
        .filter { it in 'a'..'z' || it in 'A'..'Z' || it in '0'..'9' || it == '_' || it == '-' }
        .take(64)
    if (safeSession.isEmpty() || entries.isEmpty()) return null

    val seenIds = HashSet<String>(entries.size)
    val seenNames = HashSet<String>(entries.size)
    val orders = ArrayList<PetitCraftQueueOrderPayload>(entries.size)
    for (entry in entries) {
        val cleanId = entry.id.trim()
        if (cleanId.isEmpty() || !seenIds.add(cleanId)) continue
        val resolvedName = resolveFurnitureName(cleanId)?.trim().orEmpty()
        if (resolvedName.isEmpty() || !seenNames.add(resolvedName)) continue
        orders.add(
            PetitCraftQueueOrderPayload(
                id = cleanId,
                name = resolvedName,
                count = entry.count.coerceIn(LIVING_CRAFT_MIN_COUNT, LIVING_CRAFT_MAX_COUNT),
            ),
        )
    }
    if (orders.isEmpty()) return null

    val payload = PetitCraftQueuePayload(
        session = safeSession,
        accountKey = accountKey.trim(),
        queue = orders,
    )
    return AppJson.DefaultEncoded.encodeToString(payload)
}

/** 带正负号格式化利润数字（如 `+42` / `-6` / `0`）。 */
fun formatSignedProfit(value: Int): String = if (value > 0) "+$value" else value.toString()

/** 格式化占地尺寸分量（整数去掉 `.0` 尾巴）。 */
fun formatFootprintAxis(axis: Double): String {
    val rounded = axis.toInt()
    return if (axis == rounded.toDouble()) rounded.toString() else axis.toString()
}

/** 格式化家具制作配方简述（如 `碎木×5 · 碎石×5`）。 */
fun formatCraftRecipeLine(
    craft: Map<String, Int>,
    multiplier: Int,
    materialNameOf: (String) -> String,
): String {
    if (craft.isEmpty()) return ""
    val factor = multiplier.coerceAtLeast(1)
    return craft.entries.joinToString(" · ") { (matId, each) ->
        "${materialNameOf(matId)}×${each * factor}"
    }
}

/** 将 `LivingCatalog.livingWayGroup` 返回的 ASCII 语义分组键映射为多语言资源；游戏原名途径返回 `null` 直接展示原值。 */
@StringRes
fun livingWayGroupLabelRes(group: String): Int? = when (group) {
    LivingCatalog.CRAFT_WAY -> R.string.living_way_craft
    LivingCatalog.GLENN_WAY -> R.string.living_way_glenn
    LivingCatalog.UNKNOWN_WAY -> R.string.living_way_unknown
    LivingCatalog.OTHER_WAY_GROUP -> R.string.living_way_other
    "boxes" -> R.string.living_way_boxes
    "summon" -> R.string.living_way_summon
    "newYear" -> R.string.living_way_new_year
    "travel" -> R.string.living_way_travel
    "memo" -> R.string.living_way_memo
    "gifts" -> R.string.living_way_gifts
    "games" -> R.string.living_way_games
    "neighbors" -> R.string.living_way_neighbors
    "drift" -> R.string.living_way_drift
    "events" -> R.string.living_way_events
    else -> null
}

@StringRes
fun livingBagSectionLabelRes(section: BagSectionId): Int = when (section) {
    BagSectionId.CONSUMABLES -> R.string.living_bag_tab_consumables
    BagSectionId.PLANTING -> R.string.living_bag_tab_planting
    BagSectionId.CREATURES -> R.string.living_bag_tab_creatures
    BagSectionId.CLOTHING -> R.string.living_bag_tab_clothing
    BagSectionId.FURNITURE -> R.string.living_bag_tab_furniture
    BagSectionId.OTHERS -> R.string.living_bag_tab_others
}

@StringRes
fun livingMaterialCategoryLabelRes(category: MaterialCategory): Int = when (category) {
    MaterialCategory.MATERIAL -> R.string.living_mat_cat_material
    MaterialCategory.FORAGE -> R.string.living_mat_cat_forage
    MaterialCategory.CROP -> R.string.living_mat_cat_crop
    MaterialCategory.FLOWER -> R.string.living_mat_cat_flower
    MaterialCategory.TERRESTRIAL -> R.string.living_mat_cat_terrestrial
    MaterialCategory.AQUATIC -> R.string.living_mat_cat_aquatic
    MaterialCategory.COASTAL -> R.string.living_mat_cat_coastal
    MaterialCategory.ENV_PLANT -> R.string.living_mat_cat_env_plant
}

@StringRes
fun livingMaterialShelfLabelRes(shelf: MaterialShelf): Int = when (shelf) {
    MaterialShelf.INGREDIENTS -> R.string.living_shelf_ingredients
    MaterialShelf.CREATURES -> R.string.living_shelf_creatures
    MaterialShelf.PLANTING -> R.string.living_shelf_planting
}

@StringRes
fun livingQualityLabelRes(quality: Int): Int = when (quality) {
    2 -> R.string.living_quality_2
    3 -> R.string.living_quality_3
    4 -> R.string.living_quality_4
    5 -> R.string.living_quality_5
    else -> R.string.living_quality_1
}

/** 适配亮/暗主题的图鉴品质强调色（1 普通 / 2 优质 / 3 珍稀 / 4 特等 / 5 奇迹）。 */
@Composable
fun livingQualityAccentColor(quality: Int): Color {
    val isDark = MaterialTheme.colorScheme.surface.luminance() < 0.5f
    return when (quality) {
        2 -> if (isDark) Color(0xFF7FD99B) else Color(0xFF2E7D4F)
        3 -> if (isDark) Color(0xFF82B8FF) else Color(0xFF2563EB)
        4 -> if (isDark) Color(0xFFCFA3FF) else Color(0xFF7C3AED)
        5 -> if (isDark) Color(0xFFFFCF6E) else Color(0xFFB4690E)
        else -> MaterialTheme.colorScheme.outline
    }
}

/** 获取物品在所有目录中的最佳展示名（用于 6 页签背包视图名称解析）。 */
fun resolveInventoryItemDisplayName(
    itemId: String,
    craftCatalog: CraftMaterialCatalog,
    furnitureCatalog: LivingCatalog,
    clothingCatalog: LivingCatalog,
    cookingNameLookup: (String) -> String?,
): String {
    craftCatalog.materialSpec(itemId)?.name?.takeIf { it.isNotBlank() }?.let { return it }
    craftCatalog.rawMaterialNames[itemId]?.takeIf { it.isNotBlank() }?.let { return it }
    furnitureCatalog.byId[itemId]?.name?.takeIf { it.isNotBlank() }?.let { return it }
    clothingCatalog.byId[itemId]?.name?.takeIf { it.isNotBlank() }?.let { return it }
    cookingNameLookup(itemId)?.takeIf { it.isNotBlank() }?.let { return it }
    return itemId
}
