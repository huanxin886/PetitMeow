package com.aliothmoon.maafw.aggregator

import com.aliothmoon.maafw.bazaar.DEFAULT_CROP_PRICE_RANGES

/**
 * 线上聚合站游戏领域静态中文数据词典（非界面文案）。
 *
 * 集中存放所有与上游聚合站/游戏内实体名称强绑定的中文常量（17 种作物、7 种花卉、
 * 商店分类/材质/颜色/风格/品质偏好顺序、碎钱单位及菜价标题解析正则），
 * 使 `aggregator` 包内其余业务与网络源码保持零中文字面量，便于 `check_i18n_strings.py` 统一登记。
 */
object AggregatorDataCatalog {

    /** 游戏内通用交易货币单位（与上游 `/api/tickets` 的 `additionalData.unit` 契约一致）。 */
    const val CURRENCY_UNIT: String = "碎钱"

    /** 官方 17 种作物的合法收购价区间（复用市集共享常量，保持单源事实）。 */
    val CROP_PRICE_RANGES: Map<String, IntRange> = DEFAULT_CROP_PRICE_RANGES

    /** 默认展示的 17 种菜价作物列表（保持官方稳定顺序）。 */
    val DEFAULT_VEGETABLE_CROPS: List<String> = CROP_PRICE_RANGES.keys.toList()

    /** 各作物在图鉴中的基础收购价（单日单熟 12、多日多茬 24），用于计算溢价倍率。 */
    val CROP_BASE_PRICES: Map<String, Int> = CROP_PRICE_RANGES.mapValues { (_, range) ->
        (range.last / 2).coerceAtLeast(1)
    }

    /** 特色花卉频道支持的 7 种花卉类型。 */
    val FEATURED_FLOWER_TYPES: List<String> = listOf(
        "雏菊",
        "月季",
        "百合",
        "向日葵",
        "帝王花",
        "朱顶红",
        "矮牵牛",
    )

    /** 格连商店顶层核心分类入口（首屏保底展示）。 */
    val CORE_SHOP_CATEGORIES: List<String> = listOf("家具", "服饰", "种子", "杂货")

    /** 占用访客每日 5 件共用额度的商店顶层分类（含简繁与「服装」别名，对齐 PR #1933 `shopCatalog.ts`）。 */
    val VISIT_ALLOWANCE_LIMITED_CATEGORIES: Set<String> = setOf("家具", "服饰", "服装", "服飾", "服裝")

    /** 豁免访客每日 5 件共用额度的商店顶层分类（种子与杂货不占每日 5 件额度）。 */
    val VISIT_ALLOWANCE_EXEMPT_CATEGORIES: Set<String> = setOf("种子", "種子", "杂货", "雜貨")

    fun isVisitAllowanceLimitedCategory(category: String?): Boolean =
        category?.trim()?.let { it in VISIT_ALLOWANCE_LIMITED_CATEGORIES } == true

    fun isVisitAllowanceExemptCategory(category: String?): Boolean =
        category?.trim()?.let { it in VISIT_ALLOWANCE_EXEMPT_CATEGORIES } == true

    val PREFERRED_CATEGORY_ORDER: List<String> = listOf(
        "家具", "服饰", "种子", "杂货", "材料", "图纸", "围栏", "菜品", "食物",
    )

    val PREFERRED_SUBCATEGORY_ORDER: List<String> = listOf(
        "起居", "基础家具", "功能家具", "硬装", "户外布设", "装饰物", "绿植", "其他",
        "上装", "下装", "连体装", "鞋子", "袜子", "饰品", "头部饰品",
    )

    val PREFERRED_COLOR_ORDER: List<String> = listOf(
        "白色", "黑色", "灰色", "棕色", "红色", "粉色", "橙色", "黄色",
        "绿色", "青色", "蓝色", "紫色", "金色", "银色", "彩色",
    )

    val PREFERRED_MATERIAL_ORDER: List<String> = listOf(
        "木制", "布艺", "金属", "石制", "陶瓷", "玻璃", "纸制", "藤草",
        "塑料", "毛绒", "毛线", "皮革", "牛仔布", "橡胶",
    )

    val PREFERRED_STYLE_ORDER: List<String> = listOf(
        "青春", "浪漫", "运动", "趣味", "帅气", "职业", "古典", "艺术",
    )

    val PREFERRED_QUALITY_ORDER: List<String> = listOf(
        "白色", "绿色", "蓝色", "紫色", "金色", "橙色", "红色",
    )

    /** 颜色筛选标签的展示色块参考（ARGB Hex，供 UI 胶囊点缀使用）。 */
    val SHOP_COLOR_SWATCH_HEX: Map<String, Long> = linkedMapOf(
        "白色" to 0xFFF8FAFCL,
        "黑色" to 0xFF1E293BL,
        "灰色" to 0xFF94A3B8L,
        "棕色" to 0xFF92400EL,
        "红色" to 0xFFEF4444L,
        "粉色" to 0xFFF472B6L,
        "橙色" to 0xFFFB923CL,
        "黄色" to 0xFFFACC15L,
        "绿色" to 0xFF4ADE80L,
        "青色" to 0xFF22D3EEL,
        "蓝色" to 0xFF60A5FAL,
        "紫色" to 0xFFA78BFAL,
        "金色" to 0xFFEAB308L,
        "银色" to 0xFFCBD5E1L,
    )

    /** 多值商品标签分隔符（兼容上游 `|白色|橙色|` 与 `帅气、职业` 格式）。 */
    val MULTI_TAG_SPLIT_REGEX: Regex = Regex("[|｜、,，/]+")

    /** 紧凑菜价文本条目分隔符。 */
    val CROP_TEXT_SPLIT_REGEX: Regex = Regex("[,，;；\\n|]+")

    /** 单条紧凑 `作物:价格` 解析正则。 */
    val CROP_PAIR_REGEX: Regex = Regex("^(.+?)\\s*[:：]\\s*(\\d+(?:\\.\\d+)?)$")

    /** 从仅保留标题的 CN 菜价工单中反解 `作物 价格碎钱`。 */
    private val TITLE_CROP_PRICE_REGEX: Regex = Regex("^(\\S+)\\s+(\\d+)碎钱$")

    /** 从我的发布菜价标题剥离尾部价格单位，提取作物名。 */
    val VEGETABLE_PRICE_SUFFIX_REGEX: Regex = Regex("\\s+\\d+(?:\\.\\d+)?\\s*(?:碎钱|元|币)?$")

    val VEGETABLE_CROP_SPLIT_REGEX: Regex = Regex("[/,，、]+")

    /** 返回作物合法收购价区间；未知新作物回退到通用 `0..48` 区间。 */
    fun cropPriceRange(crop: String): IntRange = CROP_PRICE_RANGES[crop] ?: 0..48

    /** 返回作物图鉴基础收购价；未知新作物默认 24。 */
    fun cropBasePrice(crop: String): Int = CROP_BASE_PRICES[crop] ?: 24

    fun isValidCropPrice(crop: String, price: Double): Boolean {
        if (!price.isFinite()) return false
        val range = cropPriceRange(crop)
        return price >= range.first.toDouble() && price <= range.last.toDouble()
    }

    /** 构造上游菜价工单标准标题（当接口省略 `crops_data` 时可由 [parseTitleCropPrice] 还原）。 */
    fun buildVegetableTitle(cropName: String, price: Int): String = "$cropName ${price}$CURRENCY_UNIT"

    /** 构造上游菜价工单标准正文（与 PC `aggregatorPosts.ts::buildVegetableContent` 一致）。 */
    fun buildVegetableContent(starCode: String, gameUid: String = "", note: String = ""): String {
        val parts = ArrayList<String>(3)
        parts.add("星空码: $starCode")
        val cleanUid = gameUid.trim()
        if (cleanUid.isNotEmpty()) parts.add("UID: $cleanUid")
        val cleanNote = note.trim()
        if (cleanNote.isNotEmpty()) parts.add(cleanNote)
        return parts.joinToString(" | ")
    }

    /** 尝试从标准 CN 菜价工单标题中提取作物与价格；绝不从自由备注猜测价格。 */
    fun parseTitleCropPrice(title: String): CropPriceEntry? {
        val match = TITLE_CROP_PRICE_REGEX.matchEntire(title.trim()) ?: return null
        val crop = match.groupValues[1]
        if (!CROP_PRICE_RANGES.containsKey(crop)) return null
        val price = match.groupValues[2].toDoubleOrNull() ?: return null
        if (!isValidCropPrice(crop, price)) return null
        return CropPriceEntry(crop = crop, price = price)
    }

    fun preferredOrderFor(group: ShopFilterGroup): List<String> = when (group) {
        ShopFilterGroup.CATEGORIES -> PREFERRED_CATEGORY_ORDER
        ShopFilterGroup.SUBCATEGORIES -> PREFERRED_SUBCATEGORY_ORDER
        ShopFilterGroup.ITEM_TYPES -> emptyList()
        ShopFilterGroup.COLORS -> PREFERRED_COLOR_ORDER
        ShopFilterGroup.MATERIALS -> PREFERRED_MATERIAL_ORDER
        ShopFilterGroup.STYLES -> PREFERRED_STYLE_ORDER
        ShopFilterGroup.QUALITIES -> PREFERRED_QUALITY_ORDER
    }
}
