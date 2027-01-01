package com.aliothmoon.maafw.bazaar

import java.time.OffsetDateTime
import kotlin.math.abs
import kotlin.math.roundToInt

/**
 * 好星友市集分享图纯离线 OCR 结构化解析器（对齐上游 MaaPetit PR #1758 `marketImageParse.ts`）。
 *
 * 采用「整图定位槽位 + 逐槽位 ROI 补检」两阶段纯函数策略，零 Android 依赖、零联网。
 */

const val MIN_SCORE: Double = 0.6
const val SLOT_GAP: Double = 120.0
const val LEFT_BAND: Double = 0.47
const val RIGHT_BAND: Double = 0.60
const val MAX_ROIS: Int = 80
const val MAX_ITEMS: Int = 50
const val MAX_NAME_LENGTH: Int = 15

/**
 * 官方分享图页眉/页脚引导噪声词。
 *
 * 刻意不包含 `"空码"`：否则会误伤头部 `"星空码:XXXXXXXX"` 身份标签框；
 * `"随心挑"` / `"好价钱"` 用于在页脚首行（含 `"扫码"`）被 OCR 漏识时兜底拦截宣传尾注。
 */
val NOISE_WORDS: List<String> = listOf(
    "二维码",
    "扫码",
    "前往游戏",
    "拜访我家",
    "好星友市集",
    "布谷地",
    "随心挑",
    "好价钱",
)

/**
 * 官方 17 种作物在菜市的合法价格区间表（核验自上游 `client/src/catalog/listing.ts::CROP_PRICE_RANGES`）。
 *
 * 单日单熟作物（5 种）基础价 12 → 区间 `6..24`；多日多茬作物（12 种）基础价 24 → 区间 `12..48`。
 */
val DEFAULT_CROP_PRICE_RANGES: Map<String, IntRange> = linkedMapOf(
    "小麦" to 6..24,
    "辣椒" to 6..24,
    "水稻" to 6..24,
    "大蒜" to 6..24,
    "火龙果" to 6..24,
    "番茄" to 12..48,
    "菠萝" to 12..48,
    "卷心菜" to 12..48,
    "玉米" to 12..48,
    "土豆" to 12..48,
    "甜瓜" to 12..48,
    "胡萝卜" to 12..48,
    "茄子" to 12..48,
    "黄瓜" to 12..48,
    "草莓" to 12..48,
    "百香果" to 12..48,
    "蓝莓" to 12..48,
)

private val DEADLINE_RE = Regex("""(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})前""")
private val UID_RE = Regex("""^uid:\s*(\d+)$""", RegexOption.IGNORE_CASE)
private val STAR_RE = Regex("""^星空码:\s*([A-Z0-9]{8})$""", RegexOption.IGNORE_CASE)
private val UID_ANY_RE = Regex("uid", RegexOption.IGNORE_CASE)
private val DIGITS_ONLY_RE = Regex("""^\d+$""")
private val MIDDLE_DOT_VARIANTS_RE = Regex("[\u2022\uFF65\u30FB]")

enum class MarketChannel(val title: String) {
    VEGETABLE_PRICE("今日菜市"),
    SHOP("格连商店"),
}

data class OcrBox(
    val text: String,
    val score: Double,
    val x: Double,
    val y: Double,
    val w: Double,
    val h: Double,
) {
    constructor(
        text: String,
        score: Double,
        x: Int,
        y: Int,
        w: Int,
        h: Int,
    ) : this(
        text = text,
        score = score,
        x = x.toDouble(),
        y = y.toDouble(),
        w = w.toDouble(),
        h = h.toDouble(),
    )
}

data class MarketRoi(
    val x: Int,
    val y: Int,
    val w: Int,
    val h: Int,
) {
    fun toIntList(): List<Int> = listOf(x, y, w, h)
}

enum class MarketIssueCode(val wireName: String, val isFatal: Boolean) {
    NOT_MARKET_IMAGE("not_market_image", isFatal = true),
    TYPE_MISMATCH("type_mismatch", isFatal = true),
    NO_DATA("no_data", isFatal = true),
    EXPIRED("expired", isFatal = true),
    UID_INVALID("uid_invalid", isFatal = false),
    INVALID_JSON("invalid_json", isFatal = true),
    TOO_LARGE("too_large", isFatal = true),
    UNSUPPORTED_SOURCE("unsupported_source", isFatal = true),
    UNSUPPORTED_VERSION("unsupported_version", isFatal = true),
    UNSUPPORTED_REGION("unsupported_region", isFatal = true),
    EMPTY_DATA("empty_data", isFatal = true),
    TRUNCATED("truncated", isFatal = false),
}

data class MarketImageIssue(
    val code: MarketIssueCode,
    val detail: String? = null,
) {
    val isFatal: Boolean get() = code.isFatal
}

data class MarketImageHeader(
    val title: String?,
    val nickname: String,
    val uid: String,
    val uidInvalid: Boolean,
    val starCode: String,
    val deadlineMs: Long,
    val deadlineBoxBottom: Double,
    val headerBottom: Double,
    val anchorCount: Int,
    val headerBoxes: Set<OcrBox>,
)

enum class GridColumn {
    L,
    R,
}

data class GridSlot(
    val col: GridColumn,
    val boxes: List<OcrBox>,
    val name: String,
)

data class VegRow(
    val crop: String,
    val price: Int?,
    val box: OcrBox,
)

data class MarketImageParseResult(
    val payload: MarketImportPayload?,
    val issues: List<MarketImageIssue>,
)

fun isFatalMarketImageIssue(code: MarketIssueCode): Boolean = code.isFatal

/**
 * 是否值得执行第二阶段（逐槽位 ROI 补检）OCR：
 * 仅模板不符/类型错配/已过期提前终止；`NO_DATA` 等数据缺失正是补检要挽回的场景，不可跳过。
 */
fun shouldRunRefinement(issues: List<MarketImageIssue>): Boolean =
    issues.none {
        it.code == MarketIssueCode.NOT_MARKET_IMAGE ||
            it.code == MarketIssueCode.TYPE_MISMATCH ||
            it.code == MarketIssueCode.EXPIRED
    }

/** 识别在途时若表单发生重置/关闭/发布导致代次变化，则丢弃过期回调。 */
fun isStaleRequest(startGen: Int, currentGen: Int): Boolean = startGen != currentGen

/** 将单个 ROI 裁剪到 `[0, width] x [0, height]` 图像边界内。 */
fun clampMarketRoi(roi: MarketRoi, width: Int, height: Int): MarketRoi {
    val safeW = width.coerceAtLeast(0)
    val safeH = height.coerceAtLeast(0)
    val x = roi.x.coerceIn(0, safeW)
    val y = roi.y.coerceIn(0, safeH)
    val rw = roi.w.coerceIn(0, safeW - x)
    val rh = roi.h.coerceIn(0, safeH - y)
    return MarketRoi(x = x, y = y, w = rw, h = rh)
}

/**
 * 校验并裁剪槽位补检 ROI 列表（对齐上游 `market_image_ocr.rs::plan_rois`）：
 * 超过 [MAX_ROIS] 时抛 [IllegalArgumentException] 拒绝；裁剪后宽或高 <= 0 的退化区域映射为 `null` 并保留原序。
 */
fun clampMarketRois(
    rois: List<MarketRoi>,
    width: Int,
    height: Int,
): List<MarketRoi?> {
    require(rois.size <= MAX_ROIS) {
        "Too many market OCR ROIs: ${rois.size} > $MAX_ROIS"
    }
    return rois.map { roi ->
        val clamped = clampMarketRoi(roi, width, height)
        if (clamped.w <= 0 || clamped.h <= 0) null else clamped
    }
}

/** 统一全角冒号与中点变体（`•`/`･`/`・` → 目录规范 `·` U+00B7）并去除首尾空白。 */
fun normalizeMarketText(raw: String): String =
    raw.replace('\uFF1A', ':')
        .replace(MIDDLE_DOT_VARIANTS_RE, "\u00B7")
        .trim()

private fun isFiniteBox(box: OcrBox): Boolean =
    box.x.isFinite() && box.y.isFinite() && box.w.isFinite() && box.h.isFinite()

internal fun containsHan(text: String): Boolean {
    var i = 0
    while (i < text.length) {
        val cp = text.codePointAt(i)
        if (Character.UnicodeScript.of(cp) == Character.UnicodeScript.HAN) {
            return true
        }
        i += Character.charCount(cp)
    }
    return false
}

internal fun codePointLength(text: String): Int = text.codePointCount(0, text.length)

internal fun takeCodePoints(text: String, maxCodePoints: Int): String {
    if (maxCodePoints <= 0 || text.isEmpty()) return ""
    if (text.codePointCount(0, text.length) <= maxCodePoints) return text
    val endOffset = text.offsetByCodePoints(0, maxCodePoints)
    return text.substring(0, endOffset)
}

internal fun isIdentityLabel(text: String): Boolean =
    UID_RE.matches(text) ||
        STAR_RE.matches(text) ||
        DEADLINE_RE.containsMatchIn(text) ||
        text.contains("星空码") ||
        UID_ANY_RE.containsMatchIn(text)

private fun parseChinaDeadlineMs(rawDateTime: String): Long = runCatching {
    OffsetDateTime.parse("${rawDateTime.replace(' ', 'T')}+08:00").toInstant().toEpochMilli()
}.getOrDefault(0L)

/**
 * 归一化并过滤低置信度、非有限坐标、空文本、页脚与噪声框；
 * 必须在过滤 [NOISE_WORDS] 之前先由含 `"扫码"` 的锚点框确定 `footerTop`，以切断页脚续行，且保持幂等。
 */
fun prepareBoxes(full: List<OcrBox>): List<OcrBox> {
    var footerTop = Double.POSITIVE_INFINITY
    val boxes = ArrayList<OcrBox>(full.size)
    for (b in full) {
        if (!b.score.isFinite() || b.score < MIN_SCORE || !isFiniteBox(b)) continue
        val text = normalizeMarketText(b.text)
        if (text.isEmpty()) continue
        if (text.contains("扫码")) {
            footerTop = minOf(footerTop, b.y)
        }
        if (NOISE_WORDS.any { w -> text.contains(w) }) continue
        boxes.add(b.copy(text = text))
    }
    return boxes.filter { it.y < footerTop - 20.0 }
}

/**
 * 统一解析两种市集分享图的头部（标题 / 昵称 / 严格 9 位 UID / 星空码 / 截止时刻）。
 *
 * 昵称候选严格受限于 `uid/星空码` 上方且水平落在 `(idRight - idLeft) * 0.75` 窗口内（无身份锚点时退回标题下方 2 倍字高内），
 * 防止缺少截止行时正文大字（如 `"水稻"`）被误判为昵称并吞掉首行。
 */
fun parseMarketHeader(boxes: List<OcrBox>): MarketImageHeader {
    val titleBox = boxes.firstOrNull {
        it.text.contains(MarketChannel.SHOP.title) || it.text.contains(MarketChannel.VEGETABLE_PRICE.title)
    }
    val deadlineBox = boxes.firstOrNull { DEADLINE_RE.containsMatchIn(it.text) }
    val header = boxes.filter { deadlineBox == null || it.y <= deadlineBox.y + deadlineBox.h }
    val uidBox = header.firstOrNull { UID_RE.matches(it.text) }
    val starBox = header.firstOrNull { STAR_RE.matches(it.text) }

    val idBoxes = listOfNotNull(uidBox, starBox)
    val idTop = if (idBoxes.isNotEmpty()) idBoxes.minOf { it.y } else 0.0
    val idLeft = if (idBoxes.isNotEmpty()) idBoxes.minOf { it.x } else 0.0
    val idRight = if (idBoxes.isNotEmpty()) idBoxes.maxOf { it.x + it.w } else 0.0
    val titleBottom = titleBox?.let { it.y + it.h } ?: 0.0

    var nickname = ""
    var nicknameBox: OcrBox? = null
    var bestH = 0.0
    for (b in header) {
        if (b === titleBox || b === uidBox || b === starBox || b === deadlineBox) continue
        if (!containsHan(b.text)) continue
        if (idBoxes.isNotEmpty()) {
            if (b.y >= idTop) continue
            val cx = b.x + b.w / 2.0
            if (abs(cx - (idLeft + idRight) / 2.0) > (idRight - idLeft) * 0.75) continue
        } else if (titleBox == null || b.y > titleBottom + titleBox.h * 2.0) {
            continue
        }
        if (b.h > bestH) {
            bestH = b.h
            nickname = b.text
            nicknameBox = b
        }
    }

    val deadlineMatch = deadlineBox?.let { DEADLINE_RE.find(it.text) }
    val deadlineMs = deadlineMatch?.groupValues?.getOrNull(1)?.let(::parseChinaDeadlineMs) ?: 0L
    // 仅合法日历截止时刻计入结构锚点，防止如 "2026-02-31 06:00:00前" 伪造锚点或绕过过期拦截
    val validDeadlineBox = deadlineBox?.takeIf { deadlineMs > 0L }
    val uidDigits = uidBox?.let { UID_RE.matchEntire(it.text)?.groupValues?.getOrNull(1) }.orEmpty()
    val validUid = if (uidDigits.isNotEmpty() && isValidGameUid(uidDigits)) uidDigits else ""
    val starRaw = starBox?.let { STAR_RE.matchEntire(it.text)?.groupValues?.getOrNull(1) }.orEmpty()
    val claimed = listOfNotNull(titleBox, uidBox, starBox, deadlineBox, nicknameBox)
    val headerBottom = claimed.fold(0.0) { acc, b -> maxOf(acc, b.y + b.h) }

    return MarketImageHeader(
        title = titleBox?.let {
            if (it.text.contains(MarketChannel.SHOP.title)) {
                MarketChannel.SHOP.title
            } else {
                MarketChannel.VEGETABLE_PRICE.title
            }
        },
        nickname = nickname,
        uid = validUid,
        uidInvalid = uidDigits.isNotEmpty() && !isValidGameUid(uidDigits),
        starCode = if (starRaw.isNotEmpty()) normalizeStarCode(starRaw) else "",
        deadlineMs = deadlineMs,
        deadlineBoxBottom = deadlineBox?.let { it.y + it.h } ?: 0.0,
        headerBottom = headerBottom,
        anchorCount = listOfNotNull(uidBox, starBox, validDeadlineBox).size,
        headerBoxes = claimed.toSet(),
    )
}

/** 正文区域：位于截止行与所有已认领头部框之下，同时剔除身份形态文本，防缺截止框时头部混入正文。 */
fun bodyBoxes(boxes: List<OcrBox>, header: MarketImageHeader): List<OcrBox> {
    val top = maxOf(header.deadlineBoxBottom, header.headerBottom)
    return boxes.filter { it.y >= top && it !in header.headerBoxes && !isIdentityLabel(it.text) }
}

/** 按左右列带与宽度缩放的 `gapPx` 对格连商店正文聚槽，拼接换行碎片并丢弃杂散单字槽。 */
fun groupShopSlots(body: List<OcrBox>, width: Int): List<GridSlot> {
    val left = ArrayList<OcrBox>()
    val right = ArrayList<OcrBox>()
    val leftLimit = width * LEFT_BAND
    val rightLimit = width * RIGHT_BAND
    for (b in body) {
        val cx = b.x + b.w / 2.0
        when {
            cx < leftLimit -> left.add(b)
            cx > rightLimit -> right.add(b)
        }
    }
    val slots = ArrayList<GridSlot>()
    // 槽位/换行间距按图宽等比缩放（官方模板基准：1500px → 120px，下限 60px）
    val gapPx = maxOf(60.0, SLOT_GAP * (width / 1500.0))
    for ((colName, col) in listOf(GridColumn.L to left, GridColumn.R to right)) {
        col.sortBy { it.y }
        val cur = ArrayList<OcrBox>()
        var lastBottom: Double? = null
        for (b in col) {
            if (lastBottom != null && b.y - lastBottom > gapPx && cur.isNotEmpty()) {
                val snapshot = cur.toList()
                slots.add(GridSlot(colName, snapshot, snapshot.joinToString("") { it.text }))
                cur.clear()
            }
            cur.add(b)
            lastBottom = b.y + b.h
        }
        if (cur.isNotEmpty()) {
            val snapshot = cur.toList()
            slots.add(GridSlot(colName, snapshot, snapshot.joinToString("") { it.text }))
        }
    }
    // 丢弃单字杂散槽（例如末卡下方误检横线），防止与二阶段 ROI 错位导致双拼
    return slots.filter { codePointLength(it.name) >= 2 }
}

/** 匹配官方作物名并在同行右侧找最近整数框作为价格。 */
fun parseVegRows(
    body: List<OcrBox>,
    cropPriceRanges: Map<String, IntRange> = DEFAULT_CROP_PRICE_RANGES,
): List<VegRow> {
    val crops = body
        .filter { cropPriceRanges.containsKey(it.text) }
        .sortedBy { it.y }
    val digits = body.filter { DIGITS_ONLY_RE.matches(it.text) }
    return crops.map { c ->
        val cy = c.y + c.h / 2.0
        val tol = maxOf(c.h / 2.0, 12.0)
        var best: OcrBox? = null
        for (d in digits) {
            if (d.x + d.w / 2.0 <= c.x + c.w / 2.0) continue
            if (abs(d.y + d.h / 2.0 - cy) > tol) continue
            if (best == null || d.x < best.x) {
                best = d
            }
        }
        VegRow(
            crop = c.text,
            price = best?.text?.toIntOrNull(),
            box = c,
        )
    }
}

/**
 * 计算第二阶段逐槽位精识别 ROI（与解析器输出槽位严格一一对齐）：
 * - 菜市：每行右侧紧凑价格带（避开金币图标，纵向余量按图宽缩放）；
 * - 商店：槽位外接框按 1500px 基准（上 25 / 下 90 / 左右 25）并随窄图等比缩放，囊括换行尾字同时避免低宽图串槽。
 */
fun computeSlotRois(
    full: List<OcrBox>,
    channel: MarketChannel,
    width: Int,
    cropPriceRanges: Map<String, IntRange> = DEFAULT_CROP_PRICE_RANGES,
): List<MarketRoi> {
    val boxes = prepareBoxes(full)
    val header = parseMarketHeader(boxes)
    val body = bodyBoxes(boxes, header)
    val scale = (width / 1500.0).coerceIn(0.4, 1.0)
    if (channel == MarketChannel.VEGETABLE_PRICE) {
        val padTop = 15.0 * scale
        val padHeight = 50.0 * scale
        return parseVegRows(body, cropPriceRanges).map { r ->
            val rx = (width * 0.787).roundToInt()
            val ry = maxOf(0, (r.box.y - padTop).roundToInt())
            val rw = (width * 0.16).roundToInt()
            val rh = (r.box.h + padHeight).roundToInt()
            MarketRoi(x = rx, y = ry, w = rw, h = rh)
        }
    }
    val padX = 25.0 * scale
    val padTop = 25.0 * scale
    val padBottom = 90.0 * scale
    return groupShopSlots(body, width).map { s ->
        val x0 = s.boxes.minOf { it.x } - padX
        val x1 = s.boxes.maxOf { it.x + it.w } + padX
        val y0 = s.boxes.minOf { it.y } - padTop
        val y1 = s.boxes.maxOf { it.y + it.h } + padBottom
        val clampedX0 = maxOf(0.0, x0)
        val clampedY0 = maxOf(0.0, y0)
        MarketRoi(
            x = clampedX0.roundToInt(),
            y = clampedY0.roundToInt(),
            w = (x1 - clampedX0).roundToInt(),
            h = (y1 - clampedY0).roundToInt(),
        )
    }
}

/** 用非空槽位精识别结果按框中心命中规则替换全图对应 ROI 内的旧框。 */
fun refineWithSlots(
    full: List<OcrBox>,
    slots: List<List<OcrBox>>,
    rois: List<MarketRoi>,
): List<OcrBox> {
    val active = slots.mapIndexedNotNull { idx, slotBoxes ->
        val roi = rois.getOrNull(idx)
        if (slotBoxes.isNotEmpty() && roi != null) slotBoxes to roi else null
    }
    if (active.isEmpty()) return full
    fun inRoi(box: OcrBox, roi: MarketRoi): Boolean {
        val cx = box.x + box.w / 2.0
        val cy = box.y + box.h / 2.0
        return cx >= roi.x && cx <= roi.x + roi.w && cy >= roi.y && cy <= roi.y + roi.h
    }
    val kept = full.filter { b -> active.none { (_, roi) -> inRoi(b, roi) } }
    return kept + active.flatMap { (slotBoxes, _) -> slotBoxes }
}

/**
 * 端到端解析市集分享图 OCR 结果并经由 [parseMarketImportPayload] 做单一 schema-v1 校验。
 */
fun parseMarketImage(
    full: List<OcrBox>,
    slots: List<List<OcrBox>>,
    channel: MarketChannel,
    width: Int,
    nowMs: Long = System.currentTimeMillis(),
    cropPriceRanges: Map<String, IntRange> = DEFAULT_CROP_PRICE_RANGES,
): MarketImageParseResult {
    var boxes = prepareBoxes(full)
    if (slots.isNotEmpty()) {
        val rois = computeSlotRois(boxes, channel, width, cropPriceRanges)
        boxes = prepareBoxes(refineWithSlots(boxes, slots, rois))
    }
    val header = parseMarketHeader(boxes)
    val issues = ArrayList<MarketImageIssue>()
    if (header.title == null) {
        return MarketImageParseResult(null, listOf(MarketImageIssue(MarketIssueCode.NOT_MARKET_IMAGE)))
    }
    if (header.title != channel.title) {
        return MarketImageParseResult(null, listOf(MarketImageIssue(MarketIssueCode.TYPE_MISMATCH)))
    }
    // 结构门禁：仅有标题不足以证明是官方分享图，必须至少具备一个身份/截止锚点
    if (header.anchorCount == 0) {
        return MarketImageParseResult(null, listOf(MarketImageIssue(MarketIssueCode.NOT_MARKET_IMAGE)))
    }
    val body = bodyBoxes(boxes, header)

    var names: List<String> = emptyList()
    var rows: List<Pair<String, Int>> = emptyList()
    if (channel == MarketChannel.SHOP) {
        val slotsGrouped = groupShopSlots(body, width)
        // 双列结构正向证据：左右列各至少 2 个含汉字槽位且存在同行对齐，拒绝单列宣传图
        val leftSlots = slotsGrouped.filter { it.col == GridColumn.L && containsHan(it.name) }
        val rightSlots = slotsGrouped.filter { it.col == GridColumn.R && containsHan(it.name) }
        val rowTol = maxOf(60.0, SLOT_GAP * (width / 1500.0))
        val aligned = leftSlots.any { l ->
            rightSlots.any { r -> abs(l.boxes.first().y - r.boxes.first().y) < rowTol }
        }
        if (leftSlots.size < 2 || rightSlots.size < 2 || !aligned) {
            return MarketImageParseResult(null, listOf(MarketImageIssue(MarketIssueCode.NOT_MARKET_IMAGE)))
        }
        names = slotsGrouped.map { it.name }.filter { it.isNotEmpty() }
    } else {
        val vegRows = parseVegRows(body, cropPriceRanges)
        if (vegRows.isEmpty()) {
            return MarketImageParseResult(null, listOf(MarketImageIssue(MarketIssueCode.NOT_MARKET_IMAGE)))
        }
        rows = vegRows.mapNotNull { r ->
            val price = r.price
            if (price != null && price > 0) r.crop to price else null
        }
    }
    if (names.isEmpty() && rows.isEmpty()) {
        return MarketImageParseResult(null, listOf(MarketImageIssue(MarketIssueCode.NO_DATA)))
    }

    val emptySectionShop = MarketImportSection<MarketImportShopItem>()
    val emptySectionVeg = MarketImportSection<MarketImportVegItem>()
    val rawPayload = MarketImportPayload(
        source = MARKET_IMPORT_SOURCE,
        version = MARKET_IMPORT_VERSION,
        capturedAt = nowMs,
        region = MARKET_IMPORT_CN_REGION,
        timezone = 8,
        identity = MarketImportIdentity(
            starCode = if (header.starCode.isNotEmpty() && isValidStarCode(header.starCode)) header.starCode else "",
            uid = header.uid,
            nickname = header.nickname,
        ),
        shop = if (channel == MarketChannel.SHOP) {
            MarketImportSection(
                refreshEndAt = header.deadlineMs,
                nextRefreshAt = header.deadlineMs,
                items = names.map { MarketImportShopItem(id = "", name = it) },
            )
        } else {
            emptySectionShop
        },
        vegetables = if (channel == MarketChannel.VEGETABLE_PRICE) {
            MarketImportSection(
                refreshEndAt = header.deadlineMs,
                nextRefreshAt = header.deadlineMs,
                items = rows.map { (crop, price) -> MarketImportVegItem(id = "", crop = crop, price = price) },
            )
        } else {
            emptySectionVeg
        },
    )

    val validated = parseMarketImportPayload(encodeMarketImportPayload(rawPayload))
    if (validated.payload == null) {
        return MarketImageParseResult(null, issues + validated.issues)
    }
    // 过期分享图直接阻断导入（提示用户重新生成）
    if (header.deadlineMs > 0L && header.deadlineMs < nowMs) {
        return MarketImageParseResult(
            payload = null,
            issues = issues + validated.issues + MarketImageIssue(MarketIssueCode.EXPIRED),
        )
    }
    if (header.uidInvalid) {
        issues.add(MarketImageIssue(MarketIssueCode.UID_INVALID))
    }
    return MarketImageParseResult(validated.payload, issues + validated.issues)
}
