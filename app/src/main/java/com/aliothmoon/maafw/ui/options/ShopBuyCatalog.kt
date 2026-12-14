package com.aliothmoon.maafw.ui.options

import androidx.annotation.StringRes
import com.aliothmoon.maafw.R
import java.util.Locale
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.contentOrNull

const val SHOP_BUY_ITEMS_LIST_OPTION: String = "ShopBuy_ItemsList"
const val SHOP_BUY_ITEMS_FIELD_NAME: String = "items_list"
const val MAX_SHOP_ITEM_NAME_LENGTH: Int = 40
const val MAX_SHOP_ITEMS_COUNT: Int = 50

/**
 * 格连商店移动端实机 4 个页签 + 全部页签自动查找。
 * [ocrTabName] 为游戏内简体中文 OCR 页签原文，用于与 C++ Agent 对齐。
 */
enum class ShopTabCategory(
    val id: String,
    val ocrTabName: String,
    @get:StringRes val labelRes: Int,
) {
    MEMO("memo", "备忘所需", R.string.shop_buy_tab_memo),
    GROCERIES("groceries", "杂货小物", R.string.shop_buy_tab_groceries),
    GARDEN("garden", "缤纷园艺", R.string.shop_buy_tab_garden),
    FASHION("fashion", "服饰家居", R.string.shop_buy_tab_fashion),
    ALL("all", "", R.string.shop_buy_tab_all),
    ;

    companion object {
        /** 严格按游戏内商店顶部实际显示的 4 个页签顺序排列。 */
        val SHOP_TABS: List<ShopTabCategory> = listOf(MEMO, GROCERIES, GARDEN, FASHION)

        /** 自定义商品可选页签：默认「全部页签自动查找」，亦可锁定任一页签。 */
        val CUSTOM_TARGET_TABS: List<ShopTabCategory> = listOf(ALL, MEMO, GROCERIES, GARDEN, FASHION)

        fun fromRaw(raw: String?): ShopTabCategory {
            val cleaned = raw?.trim()?.lowercase(Locale.ROOT).orEmpty()
            if (cleaned.isEmpty() || cleaned == "all" || cleaned == "auto" ||
                cleaned == "全部" || cleaned == "全部页签"
            ) {
                return ALL
            }
            return when {
                cleaned == "memo" || cleaned == "wishlist" || "备忘" in cleaned -> MEMO
                cleaned == "groceries" || cleaned == "grocery" || cleaned == "sundries" ||
                    cleaned == "general" || "杂货" in cleaned -> GROCERIES
                cleaned == "garden" || cleaned == "gardening" ||
                    "园艺" in cleaned || "缤纷" in cleaned -> GARDEN
                cleaned == "fashion" || cleaned == "furniture" || cleaned == "home" ||
                    "服饰" in cleaned || "家居" in cleaned -> FASHION
                else -> ALL
            }
        }
    }
}

/** 商店目录预设条目；[ocrName] 恒为游戏客户端 OCR 名称，[labelRes] 承担多语言界面展示。 */
data class ShopPresetItem(
    val ocrName: String,
    val tab: ShopTabCategory,
    @get:StringRes val labelRes: Int,
    val isDefault: Boolean = false,
)

/** 用户当前勾选或自定义的单个待采购商品。 */
data class ShopSelectedItem(
    val name: String,
    val tab: ShopTabCategory,
)

/**
 * 移动端格连商店 4 页签商品目录与序列化编解码器。
 *
 * 序列化规范格式：`groceries:肉,groceries:蛋,groceries:奶,garden:水稻种子,all:自定义商品`
 * 既避免 JSON 转义套壳冲突 `RunPlanBuilder` 的 `{placeholder}` 占位符替换，
 * 又同时兼容纯逗号列表、中文页签前缀与 JSON 数组反序列化（供 AI MCP / 便携配置导入）。
 */
object ShopBuyCatalog {

    private val lenientJson = Json { ignoreUnknownKeys = true }

    val PRESET_ITEMS: List<ShopPresetItem> = listOf(
        // 1. 备忘所需
        ShopPresetItem("大理石方桌", ShopTabCategory.MEMO, R.string.shop_item_marble_square_table),

        // 2. 杂货小物（默认开箱含 肉/蛋/奶）
        ShopPresetItem("肉", ShopTabCategory.GROCERIES, R.string.shop_item_meat, isDefault = true),
        ShopPresetItem("蛋", ShopTabCategory.GROCERIES, R.string.shop_item_egg, isDefault = true),
        ShopPresetItem("奶", ShopTabCategory.GROCERIES, R.string.shop_item_milk, isDefault = true),
        ShopPresetItem("色彩罐头", ShopTabCategory.GROCERIES, R.string.shop_item_color_can),
        ShopPresetItem("花叶拼布地板", ShopTabCategory.GROCERIES, R.string.shop_item_floral_patchwork_floor),
        ShopPresetItem("朝芒拼接墙板", ShopTabCategory.GROCERIES, R.string.shop_item_morning_wall_panel),
        ShopPresetItem("田园木隔板", ShopTabCategory.GROCERIES, R.string.shop_item_pastoral_wood_divider),
        ShopPresetItem("灌木围栏", ShopTabCategory.GROCERIES, R.string.shop_item_shrub_fence),
        ShopPresetItem("石园方门墙", ShopTabCategory.GROCERIES, R.string.shop_item_stone_garden_gate_wall),

        // 3. 缤纷园艺
        ShopPresetItem("水稻种子", ShopTabCategory.GARDEN, R.string.shop_item_rice_seed),
        ShopPresetItem("白雏菊种子", ShopTabCategory.GARDEN, R.string.shop_item_white_daisy_seed),
        ShopPresetItem("黄雏菊种子", ShopTabCategory.GARDEN, R.string.shop_item_yellow_daisy_seed),

        // 4. 服饰家居
        ShopPresetItem("蓝色拼花瓷浴缸", ShopTabCategory.FASHION, R.string.shop_item_blue_mosaic_bathtub),
        ShopPresetItem("深木三角边柜", ShopTabCategory.FASHION, R.string.shop_item_dark_wood_corner_cabinet),
        ShopPresetItem("盗火恐龙睡衣", ShopTabCategory.FASHION, R.string.shop_item_dino_pajamas),
        ShopPresetItem("学院黑衬衣", ShopTabCategory.FASHION, R.string.shop_item_academy_black_shirt),
        ShopPresetItem("蓝色格纹裤", ShopTabCategory.FASHION, R.string.shop_item_blue_plaid_pants),
        ShopPresetItem("绿色厚底帆布鞋", ShopTabCategory.FASHION, R.string.shop_item_green_platform_sneakers),
        ShopPresetItem("海浪听声短袜", ShopTabCategory.FASHION, R.string.shop_item_ocean_wave_socks),
        ShopPresetItem("酷黑双肩包", ShopTabCategory.FASHION, R.string.shop_item_cool_black_backpack),
        ShopPresetItem("手工仙人掌帽", ShopTabCategory.FASHION, R.string.shop_item_handmade_cactus_hat),
    )

    private val PRESET_BY_KEY: Map<String, ShopPresetItem> =
        PRESET_ITEMS.associateBy { normalizeKey(it.ocrName) }

    fun itemsForTab(tab: ShopTabCategory): List<ShopPresetItem> =
        PRESET_ITEMS.filter { it.tab == tab }

    fun defaultItems(): List<ShopSelectedItem> =
        PRESET_ITEMS.filter { it.isDefault }.map { ShopSelectedItem(it.ocrName, it.tab) }

    fun defaultSerialized(): String = serialize(defaultItems())

    fun presetForName(name: String): ShopPresetItem? = PRESET_BY_KEY[normalizeKey(name)]

    /**
     * 过滤空白、控制字符、分隔符与潜在注入符号；非法或空串返回 null。
     * 保留中英文商品名与数字、连字符等合法字符。
     */
    fun sanitizeItemName(raw: String?): String? {
        if (raw == null) return null
        val sb = StringBuilder(raw.length)
        var prevSpace = false
        for (ch in raw) {
            if (ch.code < 0x20 || ch.code == 0x7F) continue
            if (ch in ",;|:：\"'\\<>{}[]`\n\r\t") continue
            if (ch.isWhitespace()) {
                if (!prevSpace && sb.isNotEmpty()) {
                    sb.append(' ')
                    prevSpace = true
                }
                continue
            }
            sb.append(ch)
            prevSpace = false
        }
        val cleaned = sb.toString().trim()
        if (cleaned.isEmpty()) return null
        val clipped = if (cleaned.length > MAX_SHOP_ITEM_NAME_LENGTH) {
            cleaned.substring(0, MAX_SHOP_ITEM_NAME_LENGTH).trim()
        } else {
            cleaned
        }
        if (clipped.isEmpty()) return null
        return when (clipped.lowercase(Locale.ROOT)) {
            "meat" -> "肉"
            "egg" -> "蛋"
            "milk" -> "奶"
            else -> clipped
        }
    }

    fun normalizeKey(name: String): String =
        name.trim()
            .replace("黃", "黄")
            .lowercase(Locale.ROOT)
            .replace(Regex("[\\s·•【】()（）]+"), "")

    fun inferTabForName(name: String): ShopTabCategory {
        presetForName(name)?.let { return it.tab }
        if ("种子" in name) return ShopTabCategory.GARDEN
        return ShopTabCategory.ALL
    }

    fun parse(raw: String?): List<ShopSelectedItem> {
        val trimmed = raw?.trim().orEmpty()
        if (trimmed.isEmpty()) return emptyList()

        val result = ArrayList<ShopSelectedItem>()
        val seenKeys = HashSet<String>()

        fun append(tab: ShopTabCategory, rawName: String?) {
            if (result.size >= MAX_SHOP_ITEMS_COUNT) return
            val cleaned = sanitizeItemName(rawName) ?: return
            val resolvedTab = if (tab == ShopTabCategory.ALL) inferTabForName(cleaned) else tab
            val key = normalizeKey(cleaned)
            if (key.isEmpty() || !seenKeys.add(key)) return
            result += ShopSelectedItem(cleaned, resolvedTab)
        }

        if (trimmed.startsWith("[")) {
            val parsedArray = runCatching {
                lenientJson.parseToJsonElement(trimmed) as? JsonArray
            }.getOrNull()
            if (parsedArray != null) {
                for (elem in parsedArray) {
                    when (elem) {
                        is JsonPrimitive -> {
                            val token = elem.contentOrNull.orEmpty()
                            parseSingleToken(token)?.let { (t, n) -> append(t, n) }
                        }
                        is JsonObject -> {
                            val name = (elem["name"] as? JsonPrimitive)?.contentOrNull
                            val tab = ShopTabCategory.fromRaw((elem["tab"] as? JsonPrimitive)?.contentOrNull)
                            append(tab, name)
                        }
                        else -> Unit
                    }
                }
                return result
            }
        }

        val tokens = trimmed.split(',', '，', '、', ';', '；', '\n', '\r')
        for (tok in tokens) {
            parseSingleToken(tok)?.let { (t, n) -> append(t, n) }
        }
        return result
    }

    private fun parseSingleToken(token: String): Pair<ShopTabCategory, String>? {
        val t = token.trim()
        if (t.isEmpty()) return null
        val sepIdx = t.indexOfFirst { it == ':' || it == '：' }
        return if (sepIdx > 0) {
            val tabPart = t.substring(0, sepIdx)
            val namePart = t.substring(sepIdx + 1)
            ShopTabCategory.fromRaw(tabPart) to namePart
        } else {
            ShopTabCategory.ALL to t
        }
    }

    fun serialize(items: List<ShopSelectedItem>): String {
        val seen = HashSet<String>()
        val parts = ArrayList<String>(items.size)
        for (item in items) {
            if (parts.size >= MAX_SHOP_ITEMS_COUNT) break
            val cleaned = sanitizeItemName(item.name) ?: continue
            val key = normalizeKey(cleaned)
            if (key.isEmpty() || !seen.add(key)) continue
            parts += "${item.tab.id}:$cleaned"
        }
        return parts.joinToString(",")
    }

    fun containsName(items: List<ShopSelectedItem>, name: String): Boolean {
        val key = normalizeKey(name)
        return items.any { normalizeKey(it.name) == key }
    }

    fun togglePreset(current: List<ShopSelectedItem>, preset: ShopPresetItem): List<ShopSelectedItem> {
        val targetKey = normalizeKey(preset.ocrName)
        if (current.any { normalizeKey(it.name) == targetKey }) {
            return current.filterNot { normalizeKey(it.name) == targetKey }
        }
        if (current.size >= MAX_SHOP_ITEMS_COUNT) return current
        return current + ShopSelectedItem(preset.ocrName, preset.tab)
    }

    /**
     * 添加自定义商品；若同名商品已在列表中，更新其页签归属并避免重复项。
     * 非法或超过上限时返回原列表（供调用方展示错误提示）。
     */
    fun addCustomItem(
        current: List<ShopSelectedItem>,
        rawName: String,
        tab: ShopTabCategory,
    ): List<ShopSelectedItem> {
        val cleaned = sanitizeItemName(rawName) ?: return current
        val key = normalizeKey(cleaned)
        if (key.isEmpty()) return current
        val existingIdx = current.indexOfFirst { normalizeKey(it.name) == key }
        if (existingIdx >= 0) {
            return current.mapIndexed { idx, item ->
                if (idx == existingIdx) item.copy(tab = tab) else item
            }
        }
        if (current.size >= MAX_SHOP_ITEMS_COUNT) return current
        return current + ShopSelectedItem(cleaned, tab)
    }

    fun removeItem(current: List<ShopSelectedItem>, target: ShopSelectedItem): List<ShopSelectedItem> {
        val targetKey = normalizeKey(target.name)
        return current.filterNot { normalizeKey(it.name) == targetKey }
    }
}
