package com.aliothmoon.maafw.bazaar

import com.aliothmoon.maafw.capability.CapabilityOcrMaaLibrary
import com.aliothmoon.maafw.capability.OfflineOcrEngine
import com.aliothmoon.maafw.maa.MaaStatus
import com.sun.jna.Pointer
import com.sun.jna.ptr.LongByReference
import io.mockk.every
import io.mockk.mockk
import io.mockk.verify
import java.io.File
import java.time.OffsetDateTime
import kotlin.math.roundToInt
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class MarketImageParseTest {

    @Rule
    @JvmField
    val tempFolder = TemporaryFolder()

    companion object {
        private const val VEG_WIDTH = 1500
        private const val SHOP_WIDTH = 1500

        // 夹具截止时刻为 2026-12-28 20:00(+08)；成功路径显式传历史 now，防止随系统时钟推移误判过期
        private val NOW_MS: Long = parseChinaMs("2026-12-28T18:00:00+08:00")

        private fun parseChinaMs(iso: String): Long = OffsetDateTime.parse(iso).toInstant().toEpochMilli()

        /** 对齐上游 `client/tests/fixtures/market-image/veg.json`（合成占位身份，无真实 UID）。 */
        private val VEG_BOXES: List<OcrBox> = listOf(
            OcrBox("前往游戏，可通过「星", 0.9997, 939, 128, 410, 51),
            OcrBox("空码」拜访我家哦~", 0.9971, 967, 194, 355, 43),
            OcrBox("示例昵称", 0.9995, 355, 222, 311, 71),
            OcrBox("uid：100000001", 0.9781, 357, 308, 390, 50),
            OcrBox("星空码:AB12CD34", 0.9988, 799, 308, 412, 50),
            OcrBox("今日菜市", 0.9838, 350, 480, 271, 86),
            OcrBox("2026-12-28 20:00:00前", 0.999, 352, 581, 491, 50),
            OcrBox("水稻", 0.999, 389, 803, 146, 86),
            OcrBox("38", 1.0, 1191, 1074, 123, 93),
            OcrBox("茄子", 0.9995, 389, 1079, 148, 85),
            OcrBox("16", 1.0, 1201, 1349, 116, 93),
            OcrBox("菠萝", 0.9721, 389, 1357, 146, 85),
            OcrBox("扫码访问好星友市集，作物卖个", 0.9996, 498, 1806, 740, 61),
            OcrBox("好价钱!", 0.8801, 495, 1872, 195, 71),
        )

        /** 对齐上游 `client/tests/fixtures/market-image/veg-slots.json`。 */
        private val VEG_SLOTS: List<List<OcrBox>> = listOf(
            listOf(
                OcrBox("9", 1.0, 1241, 804, 72, 94),
                OcrBox("D", 0.563, 1180, 809, 68, 83),
            ),
            listOf(OcrBox("38", 1.0, 1191, 1074, 123, 93)),
            listOf(OcrBox("16", 1.0, 1201, 1349, 116, 93)),
        )

        /** 对齐上游 `client/tests/fixtures/market-image/shop.json`（合成占位身份，无真实 UID）。 */
        private val SHOP_BOXES: List<OcrBox> = listOf(
            OcrBox("前往游戏，可通过「星", 0.9995, 937, 129, 411, 49),
            OcrBox("空码」拜访我家哦~", 0.9987, 963, 188, 354, 50),
            OcrBox("示例昵称", 0.9801, 348, 213, 323, 85),
            OcrBox("星空码:AB12CD34", 0.9989, 796, 298, 417, 64),
            OcrBox("uid：100000001", 0.9827, 359, 303, 380, 49),
            OcrBox("C", 0.5343, 1317, 347, 47, 45),
            OcrBox("b", 0.9367, 1354, 372, 47, 45),
            OcrBox("格连商店", 0.9999, 333, 481, 286, 85),
            OcrBox("2026-12-29 06:00:00前", 0.9991, 354, 581, 489, 50),
            OcrBox("蓝伶恐龙睡衣", 0.999, 375, 824, 281, 55),
            OcrBox("蓝白波点吊带", 0.9924, 979, 824, 281, 55),
            OcrBox("灰色长款羽绒", 0.9987, 375, 1038, 281, 55),
            OcrBox("学院浅蓝格裙", 0.9985, 984, 1063, 276, 54),
            OcrBox("服", 1.0, 375, 1093, 57, 49),
            OcrBox("粉色暖绒拖鞋", 0.9879, 375, 1301, 281, 55),
            OcrBox("橙黄条纹短袜", 0.9993, 984, 1301, 276, 55),
            OcrBox("白色运动短袜", 0.9997, 380, 1545, 271, 54),
            OcrBox("经典创可贴", 0.9965, 984, 1545, 234, 54),
            OcrBox("白色蝴蝶结发", 0.9996, 369, 1749, 292, 69),
            OcrBox("草甸小憩帐篷", 0.9997, 984, 1783, 276, 55),
            OcrBox("箍", 0.9994, 364, 1798, 73, 70),
            OcrBox("毛绒天空玩偶", 0.992, 369, 2017, 287, 69),
            OcrBox("毛绒天空地毯", 0.9923, 979, 2017, 286, 69),
            OcrBox("琉璃陶瓷杯", 0.9998, 369, 2255, 250, 70),
            OcrBox("温暖日光灯", 0.9868, 984, 2265, 234, 55),
            OcrBox("沐芒瓷砖地板", 0.9998, 375, 2504, 276, 54),
            OcrBox("毛绒天空地板", 0.9933, 984, 2504, 276, 54),
            OcrBox("花叶拼布墙纸", 0.9999, 364, 2727, 297, 80),
            OcrBox("炊火墙板", 0.9995, 979, 2737, 203, 70),
            OcrBox("田园木隔板", 0.9995, 369, 2976, 245, 69),
            OcrBox("洞洞浅木隔板", 0.9997, 973, 2976, 292, 69),
            OcrBox("自然矮石栏", 0.9998, 979, 3214, 244, 70),
            OcrBox("石园矮栏杆", 0.9975, 375, 3224, 239, 55),
            OcrBox("红伞之森落地", 0.9989, 968, 3423, 292, 70),
            OcrBox("石园方门墙", 0.9997, 369, 3458, 250, 69),
            OcrBox("灯", 1.0, 989, 3493, 52, 49),
            OcrBox("塔法创想礼盒·", 0.9253, 369, 3671, 302, 70),
            OcrBox("缤纷气球组2号", 0.9997, 984, 3701, 302, 55),
            OcrBox("一", 0.4299, 1182, 3905, 73, 159),
            OcrBox("扫码访问好星友市集，格连商店", 0.999, 494, 4148, 745, 65),
            OcrBox("好物随心挑！", 0.9876, 500, 4223, 286, 55),
            OcrBox("也好星友市集", 0.9759, 614, 4541, 578, 99),
            OcrBox("布谷地", 0.9961, 390, 4546, 271, 89),
        )

        /** 对齐上游 `client/tests/fixtures/market-image/shop-slots.json`。 */
        private val SHOP_SLOTS: List<List<OcrBox>> = listOf(
            listOf(OcrBox("蓝伶恐龙睡衣", 0.999, 375, 824, 281, 55)),
            listOf(
                OcrBox("灰色长款羽绒", 0.9987, 375, 1038, 281, 55),
                OcrBox("服", 1.0, 375, 1093, 57, 49),
            ),
            listOf(OcrBox("粉色暖绒拖鞋", 0.9879, 375, 1301, 281, 55)),
            listOf(OcrBox("白色运动短袜", 0.9997, 380, 1545, 271, 54)),
            listOf(
                OcrBox("白色蝴蝶结发", 0.9996, 369, 1749, 292, 69),
                OcrBox("箍", 0.9994, 364, 1798, 73, 70),
            ),
            listOf(OcrBox("毛绒天空玩偶", 0.992, 369, 2017, 287, 69)),
            listOf(OcrBox("琉璃陶瓷杯", 0.9998, 369, 2255, 250, 70)),
            listOf(OcrBox("沐芒瓷砖地板", 0.9998, 375, 2504, 276, 54)),
            listOf(OcrBox("花叶拼布墙纸", 0.9999, 364, 2727, 297, 80)),
            listOf(OcrBox("田园木隔板", 0.9995, 369, 2976, 245, 69)),
            listOf(OcrBox("石园矮栏杆", 0.9975, 375, 3224, 239, 55)),
            listOf(OcrBox("石园方门墙", 0.9997, 369, 3458, 250, 69)),
            listOf(
                OcrBox("塔法创想礼盒·", 0.917, 378, 3673, 290, 63),
                OcrBox("二", 0.997, 380, 3735, 52, 50),
            ),
            listOf(OcrBox("蓝白波点吊带", 0.9924, 979, 824, 281, 55)),
            listOf(OcrBox("学院浅蓝格裙", 0.9985, 984, 1063, 276, 54)),
            listOf(OcrBox("橙黄条纹短袜", 0.9993, 984, 1301, 276, 55)),
            listOf(OcrBox("经典创可贴", 0.9965, 984, 1545, 234, 54)),
            listOf(OcrBox("草甸小憩帐篷", 0.9997, 984, 1783, 276, 55)),
            listOf(OcrBox("毛绒天空地毯", 0.9923, 979, 2017, 286, 69)),
            listOf(OcrBox("温暖日光灯", 0.9868, 984, 2265, 234, 55)),
            listOf(OcrBox("毛绒天空地板", 0.9933, 984, 2504, 276, 54)),
            listOf(OcrBox("炊火墙板", 0.9995, 979, 2737, 203, 70)),
            listOf(OcrBox("洞洞浅木隔板", 0.9997, 973, 2976, 292, 69)),
            listOf(OcrBox("自然矮石栏", 0.9998, 979, 3214, 244, 70)),
            listOf(
                OcrBox("红伞之森落地", 0.9989, 968, 3423, 292, 70),
                OcrBox("灯", 1.0, 989, 3493, 52, 49),
            ),
            listOf(OcrBox("缤纷气球组2号", 0.9997, 984, 3701, 302, 55)),
        )
    }

    // 1. 菜市图：全图定位 + 二阶段槽位补检个位数 9
    @Test
    fun vegPass1AndPass2RefinementRecoversSingleDigitPrice() {
        val result = parseMarketImage(VEG_BOXES, VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        assertTrue(result.issues.none { it.isFatal })
        val payload = assertNotNullAndGet(result.payload)
        assertEquals(
            MarketImportIdentity(starCode = "AB12CD34", uid = "100000001", nickname = "示例昵称"),
            payload.identity,
        )
        assertEquals(
            listOf(
                MarketImportVegItem(id = "", crop = "水稻", price = 9),
                MarketImportVegItem(id = "", crop = "茄子", price = 38),
                MarketImportVegItem(id = "", crop = "菠萝", price = 16),
            ),
            payload.vegetables.items,
        )
        assertEquals(parseChinaMs("2026-12-28T20:00:00+08:00"), payload.vegetables.refreshEndAt)
    }

    // 2. 无槽位补检时水稻缺失，仅保留两行
    @Test
    fun vegWithoutSlotRefinementMissesSingleDigitRow() {
        val result = parseMarketImage(VEG_BOXES, emptyList(), MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        val payload = assertNotNullAndGet(result.payload)
        assertEquals(listOf("茄子", "菠萝"), payload.vegetables.items.map { it.crop })
    }

    // 3. 跨通道类型门禁：菜市图传商店通道报致命 type_mismatch
    @Test
    fun crossChannelTypeMismatchIsFatal() {
        val result = parseMarketImage(VEG_BOXES, emptyList(), MarketChannel.SHOP, VEG_WIDTH, NOW_MS)
        assertNull(result.payload)
        assertTrue(result.issues.any { it.code == MarketIssueCode.TYPE_MISMATCH && it.isFatal })
    }

    // 4. 格连商店 26 件（含 3 处多行拼接、尾字补检、页脚过滤、身份与截止解析）
    @Test
    fun shopParsesAll26ItemsWithRefinementAndFiltersFooterNoise() {
        val result = parseMarketImage(SHOP_BOXES, SHOP_SLOTS, MarketChannel.SHOP, SHOP_WIDTH, NOW_MS)
        assertTrue(result.issues.none { it.isFatal })
        val payload = assertNotNullAndGet(result.payload)
        val names = payload.shop.items.map { it.name }
        assertEquals(26, names.size)
        assertTrue(names.contains("灰色长款羽绒服"))
        assertTrue(names.contains("白色蝴蝶结发箍"))
        assertTrue(names.contains("红伞之森落地灯"))
        assertTrue(names.contains("塔法创想礼盒·二"))
        assertTrue(names.contains("蓝伶恐龙睡衣"))
        assertFalse(names.any { it.contains("扫码") || it.contains("好星友市集") || it.contains("随心挑") })
        assertEquals("100000001", payload.identity.uid)
        assertEquals(parseChinaMs("2026-12-29T06:00:00+08:00"), payload.shop.refreshEndAt)
    }

    // 5. 750px 半宽图按宽度等比缩放 SLOT_GAP，仍准确聚出 26 组
    @Test
    fun shopHalfWidth750ScalesSlotGapAndPreserves26Slots() {
        val half = SHOP_BOXES.map { b ->
            OcrBox(
                text = b.text,
                score = b.score,
                x = (b.x / 2.0).roundToInt(),
                y = (b.y / 2.0).roundToInt(),
                w = (b.w / 2.0).roundToInt(),
                h = (b.h / 2.0).roundToInt(),
            )
        }
        val result = parseMarketImage(half, emptyList(), MarketChannel.SHOP, width = 750, nowMs = NOW_MS)
        val names = assertNotNullAndGet(result.payload).shop.items.map { it.name }
        assertEquals(26, names.size)
        assertTrue(names.contains("灰色长款羽绒服"))
        assertTrue(names.contains("红伞之森落地灯"))
    }

    // 6. 中点变体（• / ･ U+FF65 / ・ U+30FB）与全角冒号归一化
    @Test
    fun normalizesMiddleDotVariantsAndFullwidthColon() {
        assertEquals("uid:100000001", normalizeMarketText("  uid：100000001 "))
        assertEquals("塔法创想礼盒·一·二·三", normalizeMarketText("塔法创想礼盒•一･二・三"))

        val variant = SHOP_BOXES.map { b ->
            if (b.text == "塔法创想礼盒·") b.copy(text = "塔法创想礼盒･二") else b
        } + OcrBox("塔法创想礼盒・三", 0.99, 375, 3900, 200, 50)
        val result = parseMarketImage(variant, emptyList(), MarketChannel.SHOP, SHOP_WIDTH, NOW_MS)
        val names = assertNotNullAndGet(result.payload).shop.items.map { it.name }
        assertTrue(names.contains("塔法创想礼盒·二"))
        assertTrue(names.contains("塔法创想礼盒·三"))
        assertFalse(names.any { it.contains('･') || it.contains('・') || it.contains('•') })
    }

    // 7. 杂散单字噪声槽被过滤，避免与 26 槽位补检错位双拼
    @Test
    fun filtersStraySingleGlyphSlotWithoutShiftingRefinement() {
        val withStray = SHOP_BOXES + OcrBox("一", 0.9, 1182, 3900, 40, 50)
        val result = parseMarketImage(withStray, SHOP_SLOTS, MarketChannel.SHOP, SHOP_WIDTH, NOW_MS)
        val names = assertNotNullAndGet(result.payload).shop.items.map { it.name }
        assertEquals(26, names.size)
        assertFalse(names.contains("一"))
        assertEquals(1, names.count { it.startsWith("缤纷气球组2号") })
        assertEquals(26, computeSlotRois(withStray, MarketChannel.SHOP, SHOP_WIDTH).size)
    }

    // 8. 缺截止框时的头部隔离（C2）与昵称空间约束（D3）
    @Test
    fun missingDeadlineKeepsHeaderIsolatedAndBoundsNicknameSpatially() {
        val shopNoDeadline = SHOP_BOXES.filterNot { it.text.endsWith("前") }
        val shopResult = parseMarketImage(shopNoDeadline, SHOP_SLOTS, MarketChannel.SHOP, SHOP_WIDTH, NOW_MS)
        val shopPayload = assertNotNullAndGet(shopResult.payload)
        val shopNames = shopPayload.shop.items.map { it.name }
        assertEquals(26, shopNames.size)
        assertFalse(
            shopNames.any {
                it.contains("格连商店") || it.contains("星空码") || it.contains("示例昵称") || it.startsWith("uid")
            },
        )
        assertEquals("示例昵称", shopPayload.identity.nickname)
        assertEquals(26, computeSlotRois(shopNoDeadline, MarketChannel.SHOP, SHOP_WIDTH).size)

        // 菜市删截止框：水稻不被误判为昵称，首行不被吞
        val vegNoDeadline = VEG_BOXES.filterNot { it.text.endsWith("前") }
        val vegResult = parseMarketImage(vegNoDeadline, VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        val vegPayload = assertNotNullAndGet(vegResult.payload)
        assertEquals("示例昵称", vegPayload.identity.nickname)
        assertEquals(listOf("水稻", "茄子", "菠萝"), vegPayload.vegetables.items.map { it.crop })

        // 菜市删截止框 + 删昵称框：昵称为空且三行完整
        val vegStripped = VEG_BOXES.filterNot { it.text.endsWith("前") || it.text == "示例昵称" }
        val strippedResult = parseMarketImage(vegStripped, VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        val strippedPayload = assertNotNullAndGet(strippedResult.payload)
        assertEquals("", strippedPayload.identity.nickname)
        assertEquals(
            listOf("水稻:9", "茄子:38", "菠萝:16"),
            strippedPayload.vegetables.items.map { "${it.crop}:${it.price}" },
        )
    }

    // 9. E2 + F3：UID 严格 9 位，10 位绝不截断（整值置空并提示非致命 uid_invalid）
    @Test
    fun enforcesStrictNineDigitUidWithoutTruncation() {
        fun withUid(uid: String) = VEG_BOXES.map { b ->
            if (b.text.startsWith("uid")) b.copy(text = "uid:$uid") else b
        }

        val ok = parseMarketImage(withUid("123456789"), VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        assertEquals("123456789", assertNotNullAndGet(ok.payload).identity.uid)
        assertFalse(ok.issues.any { it.code == MarketIssueCode.UID_INVALID })

        val short8 = parseMarketImage(withUid("12345678"), VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        assertEquals("", assertNotNullAndGet(short8.payload).identity.uid)
        assertTrue(short8.issues.any { it.code == MarketIssueCode.UID_INVALID && !it.isFatal })
        assertTrue(short8.issues.none { it.isFatal })

        val long10 = parseMarketImage(withUid("1234567890"), VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        val longPayload = assertNotNullAndGet(long10.payload)
        assertEquals("", longPayload.identity.uid)
        assertEquals(3, longPayload.vegetables.items.size)
        assertTrue(long10.issues.any { it.code == MarketIssueCode.UID_INVALID && !it.isFatal })

        // marketUidRules.test.ts 规则回归
        assertEquals("123456789", keepValidUid("123456789"))
        assertEquals("", keepValidUid("1234567890"))
        assertEquals("123456789", keepValidUid(" 123456789 "))
        assertEquals("", keepValidUid("12345abc9"))
        assertEquals("", keepValidUid(""))
        assertEquals("", keepValidUid(null))
        assertTrue(isValidGameUid(keepValidUid("1234567890")))
        assertFalse(isValidGameUid("1234567890"))
        assertFalse(isValidGameUid("12345678"))
        assertTrue(isValidGameUid("123456789"))
    }

    // 10. E4 + F2：结构门禁（空图/非市集/无锚点/单列宣传/双列未对齐/身份变体/零作物）
    @Test
    fun enforcesStructuralGatesAndIdentityLabelIsolation() {
        val junk = listOf(OcrBox("随便一段文字", 0.99, 100, 100, 200, 40))
        assertEquals(
            listOf(MarketIssueCode.NOT_MARKET_IMAGE),
            parseMarketImage(junk, emptyList(), MarketChannel.VEGETABLE_PRICE, 1000, NOW_MS).issues.map { it.code },
        )
        assertEquals(
            listOf(MarketIssueCode.NOT_MARKET_IMAGE),
            parseMarketImage(emptyList(), emptyList(), MarketChannel.SHOP, 1500, NOW_MS).issues.map { it.code },
        )

        // 仅标题无锚点
        val titleOnly = listOf(
            OcrBox("格连商店", 0.99, 100, 80, 280, 60),
            OcrBox("随便商品甲", 0.99, 375, 900, 200, 55),
            OcrBox("随便商品乙", 0.99, 984, 920, 200, 55),
        )
        assertEquals(
            listOf(MarketIssueCode.NOT_MARKET_IMAGE),
            parseMarketImage(titleOnly, emptyList(), MarketChannel.SHOP, 1500, NOW_MS).issues.map { it.code },
        )

        val anchor = listOf(
            OcrBox("格连商店", 0.99, 333, 481, 286, 85),
            OcrBox("uid:100000001", 0.98, 357, 308, 390, 50),
        )
        // 有锚点但每列不足 2 个 CJK 槽
        val tooFew = anchor + listOf(
            OcrBox("随便商品甲", 0.99, 375, 900, 200, 55),
            OcrBox("随便商品乙", 0.99, 984, 920, 200, 55),
        )
        assertEquals(
            listOf(MarketIssueCode.NOT_MARKET_IMAGE),
            parseMarketImage(tooFew, emptyList(), MarketChannel.SHOP, 1500, NOW_MS).issues.map { it.code },
        )

        // 单列长文本宣传图
        val singleColPromo = anchor + listOf(
            OcrBox("全场好物低价来袭", 0.99, 375, 900, 280, 60),
            OcrBox("限时优惠不容错过", 0.99, 375, 1200, 280, 60),
            OcrBox("更多惊喜等你发现", 0.99, 375, 1500, 280, 60),
        )
        assertNull(parseMarketImage(singleColPromo, emptyList(), MarketChannel.SHOP, 1500, NOW_MS).payload)
        assertEquals(
            listOf(MarketIssueCode.NOT_MARKET_IMAGE),
            parseMarketImage(singleColPromo, emptyList(), MarketChannel.SHOP, 1500, NOW_MS).issues.map { it.code },
        )

        // 双列存在但行不对齐
        val skewed = anchor + listOf(
            OcrBox("左列商品甲", 0.99, 375, 900, 280, 60),
            OcrBox("左列商品乙", 0.99, 375, 1250, 280, 60),
            OcrBox("右列商品丙", 0.99, 984, 3000, 280, 60),
            OcrBox("右列商品丁", 0.99, 984, 3350, 280, 60),
        )
        assertEquals(
            listOf(MarketIssueCode.NOT_MARKET_IMAGE),
            parseMarketImage(skewed, emptyList(), MarketChannel.SHOP, 1500, NOW_MS).issues.map { it.code },
        )

        // 身份文本变体不进入商品候选
        val withIdentityVariants = SHOP_BOXES + listOf(
            OcrBox("星空码易混名", 0.99, 375, 1150, 200, 55),
            OcrBox("UID100000001", 0.99, 984, 1160, 200, 55),
            OcrBox("2027-01-01 00:00:00前", 0.99, 375, 1250, 400, 55),
        )
        val filteredNames = assertNotNullAndGet(
            parseMarketImage(withIdentityVariants, SHOP_SLOTS, MarketChannel.SHOP, SHOP_WIDTH, NOW_MS).payload,
        ).shop.items.map { it.name }
        assertEquals(26, filteredNames.size)
        assertFalse(filteredNames.any { it.contains("星空码") || it.contains("uid", ignoreCase = true) || it.contains("前") })

        // 菜价作物名零命中 -> not_market_image（而非 no_data）
        val noCrops = VEG_BOXES.filterNot { it.text in setOf("水稻", "茄子", "菠萝") }
        assertEquals(
            listOf(MarketIssueCode.NOT_MARKET_IMAGE),
            parseMarketImage(noCrops, emptyList(), MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS).issues.map { it.code },
        )
    }

    // 11. 缺失「扫码」页脚锚点时，宣传尾注（「随心挑」「好价钱」）仍由 NOISE_WORDS 兜底过滤
    @Test
    fun missingScanFooterAnchorStillFiltersPromoTailWords() {
        val noScanAnchor = SHOP_BOXES.filterNot { it.text.contains("扫码") }
        val result = parseMarketImage(noScanAnchor, SHOP_SLOTS, MarketChannel.SHOP, SHOP_WIDTH, NOW_MS)
        val names = assertNotNullAndGet(result.payload).shop.items.map { it.name }
        assertEquals(26, names.size)
        assertFalse(names.any { it.contains("随心挑") || it.contains("好价钱") })
        assertFalse("NOISE_WORDS must never contain 空码", NOISE_WORDS.contains("空码"))
    }

    // 12. 已过期分享图阻断导入（payload 为 null 且 EXPIRED 致命）
    @Test
    fun expiredShareImageIsRejectedFatally() {
        val afterDeadline = parseChinaMs("2026-12-28T21:00:00+08:00")
        val result = parseMarketImage(VEG_BOXES, VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, afterDeadline)
        assertNull(result.payload)
        assertTrue(result.issues.any { it.code == MarketIssueCode.EXPIRED && it.isFatal })
    }

    // 13. 非有限 NaN 坐标与 NaN/低置信度框安全丢弃，返回 no_data 而不崩溃
    @Test
    fun malformedNanAndLowScoreBoxesAreSafelyDropped() {
        val broken = listOf(
            OcrBox("今日菜市", 0.9, 350, 480, 271, 86),
            OcrBox("uid:100000001", 0.98, 357, 308, 390, 50),
            OcrBox("2026-12-28 20:00:00前", 0.99, 352, 581, 491, 50),
            OcrBox("水稻", 0.999, 389, 803, 146, 86),
            OcrBox("12", 0.99, Double.NaN, 810.0, 50.0, 40.0),
            OcrBox("茄子", Double.NaN, 389.0, 1079.0, 148.0, 85.0),
            OcrBox("38", 0.59, 1191, 1074, 123, 93),
        )
        val result = parseMarketImage(broken, emptyList(), MarketChannel.VEGETABLE_PRICE, 1500, NOW_MS)
        assertNull(result.payload)
        assertFalse(result.issues.any { it.code == MarketIssueCode.NOT_MARKET_IMAGE })
        assertTrue(result.issues.any { it.code == MarketIssueCode.NO_DATA })
    }

    // 14. 超过 50 件商品由内核截断并附加非致命 TRUNCATED
    @Test
    fun overFiftyItemsAreTruncatedWithNonFatalIssue() {
        val boxes = mutableListOf(
            OcrBox("格连商店", 0.999, 333, 481, 286, 85),
            OcrBox("uid:100000001", 0.98, 357, 308, 390, 50),
        )
        for (i in 0 until 60) {
            boxes.add(
                OcrBox(
                    text = "商品${i}号名称",
                    score = 0.99,
                    x = 375 + (i % 2) * 600,
                    y = 800 + (i / 2) * 220,
                    w = 281,
                    h = 55,
                ),
            )
        }
        val result = parseMarketImage(boxes, emptyList(), MarketChannel.SHOP, 1500, NOW_MS)
        assertEquals(50, assertNotNullAndGet(result.payload).shop.items.size)
        assertTrue(result.issues.any { it.code == MarketIssueCode.TRUNCATED && !it.isFatal })
        assertTrue(result.issues.none { it.isFatal })
    }

    // 15. 内核校验：超 15 codepoint 拒收、未知作物/越界价格拒收、17 种官方作物表、payload 编解码与合并去重
    @Test
    fun importKernelValidatesShopNamesVegRowsAndSchemaV1Payload() {
        assertEquals(17, DEFAULT_CROP_PRICE_RANGES.size)
        assertEquals(6..24, DEFAULT_CROP_PRICE_RANGES["水稻"])
        assertEquals(12..48, DEFAULT_CROP_PRICE_RANGES["茄子"])

        val shopPayload = MarketImportPayload(
            capturedAt = 1_798_419_265_269L,
            identity = MarketImportIdentity(starCode = "AB12CD34", uid = "100000001", nickname = "示例昵称"),
            shop = MarketImportSection(
                items = listOf(
                    MarketImportShopItem(name = "蓝伶恐龙睡衣"),
                    MarketImportShopItem(name = "蓝伶恐龙睡衣"),
                    MarketImportShopItem(name = "塔法创想礼盒·二"),
                    MarketImportShopItem(name = "一二三四五六七八九十一二三四五六"),
                    // 15 个代理对 emoji（30 UTF-16 char 但仅 15 codepoint）应通过
                    MarketImportShopItem(name = "\uD83C\uDF1F".repeat(15)),
                    // 16 个代理对 emoji 超出 15 codepoint 应拒收
                    MarketImportShopItem(name = "\uD83C\uDF1F".repeat(16)),
                ),
            ),
        )
        val extractedShop = shopNamesFromPayload(shopPayload)
        assertEquals(
            listOf("蓝伶恐龙睡衣", "塔法创想礼盒·二", "\uD83C\uDF1F".repeat(15)),
            extractedShop.names,
        )
        assertEquals(
            listOf("一二三四五六七八九十一二三四五六", "\uD83C\uDF1F".repeat(16)),
            extractedShop.rejected,
        )

        val vegPayload = MarketImportPayload(
            vegetables = MarketImportSection(
                items = listOf(
                    MarketImportVegItem(crop = "水稻", price = 9),
                    MarketImportVegItem(crop = "水稻", price = 999),
                    MarketImportVegItem(crop = "神秘瓜", price = 10),
                ),
            ),
        )
        val extractedVeg = vegetableRowsFromPayload(vegPayload)
        assertEquals(listOf(MarketImportVegRow(cropName = "水稻", price = "9", pct = null)), extractedVeg.rows)
        assertEquals(
            listOf(
                RejectedVegItem(crop = "水稻", reason = VegRejectReason.PRICE_OUT_OF_RANGE),
                RejectedVegItem(crop = "神秘瓜", reason = VegRejectReason.UNKNOWN_CROP),
            ),
            extractedVeg.rejected,
        )

        // schema-v1 往返校验 + mergeShopNames
        val roundTrip = parseMarketImportPayload(encodeMarketImportPayload(shopPayload))
        assertTrue(roundTrip.issues.isEmpty())
        assertEquals("蓝伶恐龙睡衣", assertNotNullAndGet(roundTrip.payload).shop.items.first().name)
        assertEquals(
            ShopNameMergeResult(next = "蓝伶恐龙睡衣\n新商品", added = 1, duplicates = 1),
            mergeShopNames("蓝伶恐龙睡衣", listOf("蓝伶恐龙睡衣", "新商品")),
        )
    }

    // 16. C4 精识别门槛（shouldRunRefinement）与全图漏价经槽位补检恢复 + isStaleRequest
    @Test
    fun refinementGateRecoversMissingPricesAndBlocksTemplateErrors() {
        assertTrue(shouldRunRefinement(listOf(MarketImageIssue(MarketIssueCode.NO_DATA))))
        assertTrue(shouldRunRefinement(listOf(MarketImageIssue(MarketIssueCode.TRUNCATED))))
        assertFalse(shouldRunRefinement(listOf(MarketImageIssue(MarketIssueCode.NOT_MARKET_IMAGE))))
        assertFalse(shouldRunRefinement(listOf(MarketImageIssue(MarketIssueCode.TYPE_MISMATCH))))
        assertFalse(shouldRunRefinement(listOf(MarketImageIssue(MarketIssueCode.EXPIRED))))
        assertTrue(isStaleRequest(3, 4))
        assertFalse(isStaleRequest(3, 3))

        val noPrices = VEG_BOXES.filterNot { Regex("""^\d+$""").matches(it.text) }
        val pass1 = parseMarketImage(noPrices, emptyList(), MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        assertNull(pass1.payload)
        assertTrue(pass1.issues.any { it.code == MarketIssueCode.NO_DATA })
        assertTrue(shouldRunRefinement(pass1.issues))

        val pass2 = parseMarketImage(noPrices, VEG_SLOTS, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        assertEquals(
            listOf(
                MarketImportVegItem(id = "", crop = "水稻", price = 9),
                MarketImportVegItem(id = "", crop = "茄子", price = 38),
                MarketImportVegItem(id = "", crop = "菠萝", price = 16),
            ),
            assertNotNullAndGet(pass2.payload).vegetables.items,
        )
    }

    // 17. clampMarketRois 边界裁剪、上限 80 拒绝与退化映射 null + computeSlotRois 槽数核对
    @Test
    fun clampMarketRoisAndComputeSlotRoisEnforceBoundsAndCap() {
        assertEquals(MarketRoi(0, 0, 40, 30), clampMarketRoi(MarketRoi(-10, -5, 100, 100), 40, 30))
        assertEquals(MarketRoi(10, 10, 30, 20), clampMarketRoi(MarketRoi(10, 10, 500, 500), 40, 30))

        // 81 组 ROI 拒绝
        val tooMany = List(MAX_ROIS + 1) { MarketRoi(0, 0, 10, 10) }
        val rejected = runCatching { clampMarketRois(tooMany, 100, 100) }.exceptionOrNull()
        assertTrue(rejected is IllegalArgumentException)

        // 退化区域映射为 null 并保留原序
        val plan = clampMarketRois(
            listOf(MarketRoi(0, 0, 10, 10), MarketRoi(95, 95, 50, 50), MarketRoi(200, 200, 5, 5)),
            width = 100,
            height = 100,
        )
        assertEquals(listOf(MarketRoi(0, 0, 10, 10), MarketRoi(95, 95, 5, 5), null), plan)

        assertEquals(3, computeSlotRois(VEG_BOXES, MarketChannel.VEGETABLE_PRICE, VEG_WIDTH).size)
        assertEquals(26, computeSlotRois(SHOP_BOXES, MarketChannel.SHOP, SHOP_WIDTH).size)
    }

    // 18. planShopFill 50 条容量截断（不裁既有草稿）与 resolveIdentityFill 跨玩家冲突保护
    @Test
    fun planShopFillAndResolveIdentityFillProtectDraftAndPreventCrossPlayerSplice() {
        val existing49 = (0 until 49).joinToString("\n") { "旧物$it" }
        val p1 = planShopFill(existing49, listOf("新物A", "新物B", "新物C"))
        assertEquals(50, p1.next.split("\n").size)
        assertEquals(1, p1.added)
        assertEquals(2, p1.dropped)
        assertFalse(p1.capacityFull)

        val pDup = planShopFill(existing49, listOf("旧物7", "新物A", "新物B"))
        assertEquals(1, pDup.duplicates)
        assertEquals(1, pDup.added)
        assertEquals(1, pDup.dropped)

        val pComma = planShopFill(existing49, listOf("A,B"))
        assertEquals(1, pComma.added)
        assertEquals(1, pComma.dropped)
        assertEquals("A", pComma.next.split("\n").last())

        val pLongRejected = planShopFill("旧物0", listOf("一二三四五六七八九十一二三四五六,正常物"))
        assertEquals(1, pLongRejected.added)
        assertEquals(1, pLongRejected.rejected)
        assertEquals(0, pLongRejected.dropped)
        assertEquals("旧物0\n正常物", pLongRejected.next)

        // 满 50 或超额草稿 51 绝不裁剪既有草稿
        val existing50 = (0 until 50).joinToString("\n") { "旧物$it" }
        val pFull = planShopFill(existing50, listOf("新物A", "新物B"))
        assertEquals(existing50, pFull.next)
        assertEquals(0, pFull.added)
        assertTrue(pFull.capacityFull)

        val existing51 = (0 until 51).joinToString("\n") { "旧物$it" }
        val pOver = planShopFill(existing51, listOf("新物A"))
        assertEquals(existing51, pOver.next)
        assertEquals(0, pOver.added)
        assertTrue(pOver.capacityFull)

        // resolveIdentityFill：不同星空码报 conflict 且保留原身份
        val playerA = MarketFormIdentity(starCode = "AAAAAAAA1", authorName = "甲", authorUid = "111111111")
        val conflict = resolveIdentityFill(
            current = playerA,
            incoming = MarketImportIdentity(starCode = "BBBBBBBB2", uid = "222222222", nickname = "乙"),
        )
        assertTrue(conflict.conflict)
        assertFalse(conflict.changed)
        assertEquals(playerA, conflict.next)

        // 空身份整体补全 + 昵称截 15 codepoint
        val filled = resolveIdentityFill(
            current = MarketFormIdentity(),
            incoming = MarketImportIdentity(
                starCode = "ab12cd34",
                uid = "100000001",
                nickname = "一二三四五六七八九十一二三四五六",
            ),
        )
        assertFalse(filled.conflict)
        assertTrue(filled.changed)
        assertEquals(
            MarketFormIdentity(
                starCode = "AB12CD34",
                authorName = "一二三四五六七八九十一二三四五",
                authorUid = "100000001",
            ),
            filled.next,
        )

        // 非法星空码整体不动；纯数字 8 位非法
        assertFalse(isValidStarCode("12345678"))
        assertTrue(isValidStarCode("AB12CD34"))
        val invalidStar = resolveIdentityFill(
            current = MarketFormIdentity(),
            incoming = MarketImportIdentity(starCode = "短", uid = "100000001", nickname = "丙"),
        )
        assertFalse(invalidStar.changed)
        assertFalse(invalidStar.conflict)

        // buildVegetableOwner 同样遵循身份整体化
        assertEquals(
            MarketVegetableOwner(starCode = "AB12CD34", authorName = "", gameUid = ""),
            buildVegetableOwner(MarketImportIdentity(starCode = "ab12cd34", nickname = "", uid = "")),
        )
        assertEquals(
            MarketVegetableOwner(),
            buildVegetableOwner(MarketImportIdentity(starCode = "不是码", nickname = "张三", uid = "123456789")),
        )
    }

    // 19. OfflineOcrEngine.recognizeRawBoxes：复用单份解码缓冲、跳过 UID/脱敏过滤、裁剪退化 ROI 与拒绝 >80
    @Test
    fun offlineOcrEngineRecognizeRawBoxesReusesSingleBufferAndBypassesMasking() = runBlocking {
        val piRoot = File(tempFolder.root, "pi").apply {
            File(this, "resource").mkdirs()
        }
        val imgFile = File(tempFolder.root, "market.png").apply {
            writeBytes(OfflineOcrEngine.buildSolidPng(100, 100))
        }

        val fakeRes = mockk<Pointer>(relaxed = true)
        val fakeCtrl = mockk<Pointer>(relaxed = true)
        val fakeTasker = mockk<Pointer>(relaxed = true)
        val fakeImgBuf = mockk<Pointer>(relaxed = true)
        val fakeStrBuf = mockk<Pointer>(relaxed = true)
        val fakeRectBuf = mockk<Pointer>(relaxed = true)
        val fakeLib = mockk<CapabilityOcrMaaLibrary>(relaxed = true)

        every { fakeLib.MaaResourceCreate() } returns fakeRes
        every { fakeLib.MaaResourcePostBundle(any(), any()) } returns 1L
        every { fakeLib.MaaResourceWait(any(), any()) } returns MaaStatus.SUCCEEDED
        every { fakeLib.MaaDbgControllerCreate(any()) } returns fakeCtrl
        every { fakeLib.MaaControllerPostConnection(fakeCtrl) } returns 2L
        every { fakeLib.MaaControllerWait(fakeCtrl, 2L) } returns MaaStatus.SUCCEEDED
        every { fakeLib.MaaTaskerCreate() } returns fakeTasker
        every { fakeLib.MaaTaskerBindResource(fakeTasker, fakeRes) } returns 1.toByte()
        every { fakeLib.MaaTaskerBindController(fakeTasker, fakeCtrl) } returns 1.toByte()
        every { fakeLib.MaaTaskerInited(fakeTasker) } returns 1.toByte()
        every { fakeLib.MaaImageBufferCreate() } returns fakeImgBuf
        every { fakeLib.MaaStringBufferCreate() } returns fakeStrBuf
        every { fakeLib.MaaRectCreate() } returns fakeRectBuf

        val postedRecoParams = ArrayList<String>()
        val detailResponses = ArrayDeque(
            listOf(
                """
                {
                  "filtered": [
                    {"text": "UID: 100000001", "score": 0.99, "box": [85, 92, 14, 7]},
                    {"text": "星空码:AB12CD34", "score": 0.98, "box": [10, 10, 50, 12]}
                  ]
                }
                """.trimIndent(),
                """
                {
                  "filtered": [
                    {"text": "9", "score": 1.0, "box": [95, 95, 4, 4]}
                  ]
                }
                """.trimIndent(),
            ),
        )
        var taskSeq = 10L
        every { fakeLib.MaaTaskerPostRecognition(fakeTasker, "OCR", any(), fakeImgBuf) } answers {
            postedRecoParams.add(arg(2))
            taskSeq++
        }
        every { fakeLib.MaaTaskerWait(fakeTasker, any()) } returns MaaStatus.SUCCEEDED

        var decodeCount = 0
        val engine = OfflineOcrEngine(
            piRootProvider = { piRoot },
            cacheDirProvider = { tempFolder.root },
            libraryLoader = { fakeLib },
            encodedImageSetter = { _, _, _ ->
                decodeCount += 1
                true
            },
            rawRecognitionDetailReader = { _, _, _, _, _, _, _, _ ->
                detailResponses.removeFirstOrNull() ?: "{}"
            },
        )
        try {
            // 超过 80 组 ROI 在触碰底层引擎前直接拒绝
            val tooMany = List(MAX_ROIS + 1) { listOf(0, 0, 10, 10) }
            val capErr = runCatching { engine.recognizeRawBoxes(imgFile.absolutePath, tooMany) }.exceptionOrNull()
            assertTrue(capErr is IllegalArgumentException)
            assertEquals(0, decodeCount)

            // 3 组 ROI（含 1 组越界裁剪 + 1 组退化跳过）：仅解码 1 次、仅推理 2 次、按原序返回 3 组
            val slots = engine.recognizeRawBoxes(
                imagePath = imgFile.absolutePath,
                rois = listOf(
                    listOf(0, 0, 100, 100),
                    listOf(200, 200, 10, 10),
                    listOf(95, 95, 50, 50),
                ),
            )
            assertEquals(1, decodeCount)
            assertEquals(3, slots.size)
            assertEquals(2, postedRecoParams.size)
            assertTrue(postedRecoParams[0].contains("[0,0,100,100]"))
            assertTrue(postedRecoParams[1].contains("[95,95,5,5]"))

            // 原始结果未经过 UidMasker/TelemetryScrubber 过滤
            assertEquals(listOf("UID: 100000001", "星空码:AB12CD34"), slots[0].map { it.text })
            assertTrue(slots[1].isEmpty())
            assertEquals(listOf("9"), slots[2].map { it.text })

            verify(exactly = 1) { fakeLib.MaaImageBufferCreate() }
            verify(exactly = 2) { fakeLib.MaaTaskerPostRecognition(fakeTasker, "OCR", any(), fakeImgBuf) }

            // 伴生 clampMarketRois 对齐检查
            assertEquals(
                listOf(listOf(0, 0, 10, 10), listOf(95, 95, 5, 5), null),
                OfflineOcrEngine.clampMarketRois(
                    listOf(listOf(0, 0, 10, 10), listOf(95, 95, 50, 50), listOf(200, 200, 5, 5)),
                    width = 100,
                    height = 100,
                ),
            )
        } finally {
            engine.invalidate()
        }
    }

    // 20. A5-1：WebP (VP8 / VP8L / VP8X) 尺寸头纯 Kotlin 解析与畸形 WebP 严格拒绝
    @Test
    fun offlineOcrEngineReadsWebpVp8Vp8lVp8xAndRejectsMalformedWebp() {
        fun putLeUInt(buf: ByteArray, off: Int, value: Long) {
            buf[off] = (value and 0xFF).toByte()
            buf[off + 1] = ((value ushr 8) and 0xFF).toByte()
            buf[off + 2] = ((value ushr 16) and 0xFF).toByte()
            buf[off + 3] = ((value ushr 24) and 0xFF).toByte()
        }

        fun buildWebp(fourCc: String, payload: ByteArray, overrideRiffSize: Long? = null, overrideChunkSize: Long? = null): ByteArray {
            val out = ByteArray(20 + payload.size)
            "RIFF".toByteArray(Charsets.US_ASCII).copyInto(out, 0)
            putLeUInt(out, 4, overrideRiffSize ?: (12L + payload.size))
            "WEBP".toByteArray(Charsets.US_ASCII).copyInto(out, 8)
            fourCc.toByteArray(Charsets.US_ASCII).copyInto(out, 12)
            putLeUInt(out, 16, overrideChunkSize ?: payload.size.toLong())
            payload.copyInto(out, 20)
            return out
        }

        // VP8 (lossy): 1500 x 2048，高位 scale 置 1 验证 & 0x3FFF 掩码
        val vp8Payload = ByteArray(10).apply {
            this[0] = 0x00 // keyframe (bit 0 == 0)
            this[3] = 0x9D.toByte()
            this[4] = 0x01.toByte()
            this[5] = 0x2A.toByte()
            val wEncoded = 1500 or (1 shl 14)
            val hEncoded = 2048 or (2 shl 14)
            this[6] = (wEncoded and 0xFF).toByte()
            this[7] = ((wEncoded ushr 8) and 0xFF).toByte()
            this[8] = (hEncoded and 0xFF).toByte()
            this[9] = ((hEncoded ushr 8) and 0xFF).toByte()
        }
        assertEquals(1500 to 2048, OfflineOcrEngine.readImageDimensions(buildWebp("VP8 ", vp8Payload)))

        // VP8L (lossless): 1080 x 2400，带 alpha=1、version=0
        val vp8lBits = ((1080 - 1).toLong() and 0x3FFFL) or
            (((2400 - 1).toLong() and 0x3FFFL) shl 14) or
            (1L shl 28)
        val vp8lPayload = ByteArray(5).apply {
            this[0] = 0x2F.toByte()
            putLeUInt(this, 1, vp8lBits)
        }
        assertEquals(1080 to 2400, OfflineOcrEngine.readImageDimensions(buildWebp("VP8L", vp8lPayload)))

        // VP8X (extended): 1440 x 3200
        val vp8xPayload = ByteArray(10).apply {
            this[0] = 0x10.toByte() // alpha flag
            val wM1 = 1440 - 1
            val hM1 = 3200 - 1
            this[4] = (wM1 and 0xFF).toByte()
            this[5] = ((wM1 ushr 8) and 0xFF).toByte()
            this[6] = ((wM1 ushr 16) and 0xFF).toByte()
            this[7] = (hM1 and 0xFF).toByte()
            this[8] = ((hM1 ushr 8) and 0xFF).toByte()
            this[9] = ((hM1 ushr 16) and 0xFF).toByte()
        }
        assertEquals(1440 to 3200, OfflineOcrEngine.readImageDimensions(buildWebp("VP8X", vp8xPayload)))

        // 畸形与截断 WebP 必须严格返回 null
        assertNull(OfflineOcrEngine.readImageDimensions("RIFF0000WEBP".toByteArray(Charsets.US_ASCII)))
        assertNull(OfflineOcrEngine.readImageDimensions(buildWebp("JUNK", vp8xPayload)))
        assertNull(OfflineOcrEngine.readImageDimensions(buildWebp("VP8 ", vp8Payload, overrideChunkSize = 999L)))
        assertNull(OfflineOcrEngine.readImageDimensions(buildWebp("VP8 ", vp8Payload.copyOf().apply { this[0] = 0x01 })))
        assertNull(OfflineOcrEngine.readImageDimensions(buildWebp("VP8 ", vp8Payload.copyOf().apply { this[3] = 0x00 })))
        assertNull(OfflineOcrEngine.readImageDimensions(buildWebp("VP8L", vp8lPayload.copyOf().apply { this[0] = 0x00 })))
        assertNull(
            OfflineOcrEngine.readImageDimensions(
                buildWebp("VP8L", ByteArray(5).apply {
                    this[0] = 0x2F.toByte()
                    putLeUInt(this, 1, vp8lBits or (1L shl 29)) // non-zero version
                }),
            ),
        )
        assertNull(OfflineOcrEngine.readImageDimensions(buildWebp("VP8X", ByteArray(12))))
    }

    // 21. A5-2：非法日历截止日期（如 2026-02-31）不得计入结构锚点或绕过门禁
    @Test
    fun impossibleCalendarDeadlineDoesNotSpoofAnchor() {
        val boxes = listOf(
            OcrBox("今日菜市", 0.99, 350, 480, 271, 86),
            OcrBox("2026-02-31 06:00:00前", 0.99, 352, 581, 491, 50),
            OcrBox("水稻", 0.999, 389, 803, 146, 86),
            OcrBox("12", 0.999, 1191, 803, 123, 86),
        )
        val header = parseMarketHeader(prepareBoxes(boxes))
        assertEquals(0L, header.deadlineMs)
        assertEquals(0, header.anchorCount)

        val parsed = parseMarketImage(boxes, emptyList(), MarketChannel.VEGETABLE_PRICE, VEG_WIDTH, NOW_MS)
        assertNull(parsed.payload)
        assertEquals(listOf(MarketIssueCode.NOT_MARKET_IMAGE), parsed.issues.map { it.code })
    }

    // 22. A5-3：720px 窄图商店槽位 ROI 等比缩放不重叠，且 1500px 桌面坐标完全一致
    @Test
    fun computeSlotRoisScalesAt720pxWithoutOverlapAndPreserves1500pxParity() {
        val shop1500 = computeSlotRois(SHOP_BOXES, MarketChannel.SHOP, 1500)
        assertEquals(26, shop1500.size)
        assertEquals(MarketRoi(350, 799, 331, 170), shop1500.first())

        val veg1500 = computeSlotRois(VEG_BOXES, MarketChannel.VEGETABLE_PRICE, 1500)
        assertEquals(3, veg1500.size)
        assertEquals(MarketRoi(1181, 788, 240, 136), veg1500.first())

        val ratio = 720.0 / 1500.0
        val shopBoxes720 = SHOP_BOXES.map { b ->
            OcrBox(
                text = b.text,
                score = b.score,
                x = (b.x * ratio).roundToInt(),
                y = (b.y * ratio).roundToInt(),
                w = (b.w * ratio).roundToInt(),
                h = (b.h * ratio).roundToInt(),
            )
        }
        val shop720 = computeSlotRois(shopBoxes720, MarketChannel.SHOP, 720)
        assertEquals(26, shop720.size)

        fun overlaps(a: MarketRoi, b: MarketRoi): Boolean =
            a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h

        for (i in shop720.indices) {
            for (j in i + 1 until shop720.size) {
                assertFalse(
                    "720px shop ROIs $i (${shop720[i]}) and $j (${shop720[j]}) must not overlap",
                    overlaps(shop720[i], shop720[j]),
                )
            }
        }
    }

    // 23. A5-4：isValidCropPrice 严格拒绝未知作物与 0 价
    @Test
    fun isValidCropPriceRejectsUnknownCropsAndZeroPrice() {
        assertTrue(isValidCropPrice("水稻", 6))
        assertTrue(isValidCropPrice("水稻", 24))
        assertTrue(isValidCropPrice("茄子", 12))
        assertTrue(isValidCropPrice("茄子", 48))

        assertFalse(isValidCropPrice("水稻", 0))
        assertFalse(isValidCropPrice("水稻", 5))
        assertFalse(isValidCropPrice("水稻", 25))
        assertFalse(isValidCropPrice("未知作物", 10))
        assertFalse(isValidCropPrice("未知作物", 0))
        assertFalse(isValidCropPrice("", 12))
    }

    // 24. A5-5：原生缓冲分配中途抛异常时释放已分配句柄，且 MaaTaskerWait 非 SUCCEEDED 干净返回空框
    @Test
    fun offlineOcrEngineCleansNativeHandlesOnPartialAllocFailureAndNonSucceededWait() = runBlocking {
        val piRoot = File(tempFolder.root, "pi_a55").apply {
            File(this, "resource").mkdirs()
        }
        val imgFile = File(tempFolder.root, "market_a55.png").apply {
            writeBytes(OfflineOcrEngine.buildSolidPng(64, 64))
        }

        val fakeRes = mockk<Pointer>(relaxed = true)
        val fakeCtrl = mockk<Pointer>(relaxed = true)
        val fakeTasker = mockk<Pointer>(relaxed = true)
        val fakeImgBuf = mockk<Pointer>(relaxed = true)
        val fakeEntryBuf = mockk<Pointer>(relaxed = true)
        val fakeLib = mockk<CapabilityOcrMaaLibrary>(relaxed = true)

        every { fakeLib.MaaResourceCreate() } returns fakeRes
        every { fakeLib.MaaResourcePostBundle(any(), any()) } returns 1L
        every { fakeLib.MaaResourceWait(any(), any()) } returns MaaStatus.SUCCEEDED
        every { fakeLib.MaaDbgControllerCreate(any()) } returns fakeCtrl
        every { fakeLib.MaaControllerPostConnection(fakeCtrl) } returns 2L
        every { fakeLib.MaaControllerWait(fakeCtrl, 2L) } returns MaaStatus.SUCCEEDED
        every { fakeLib.MaaTaskerCreate() } returns fakeTasker
        every { fakeLib.MaaTaskerBindResource(fakeTasker, fakeRes) } returns 1.toByte()
        every { fakeLib.MaaTaskerBindController(fakeTasker, fakeCtrl) } returns 1.toByte()
        every { fakeLib.MaaTaskerInited(fakeTasker) } returns 1.toByte()
        var failSecondStringAlloc = true
        var strAllocCalls = 0
        every { fakeLib.MaaImageBufferCreate() } returns fakeImgBuf
        every { fakeLib.MaaStringBufferCreate() } answers {
            strAllocCalls += 1
            if (failSecondStringAlloc && strAllocCalls == 2) {
                throw RuntimeException("alloc boom")
            }
            fakeEntryBuf
        }

        val engine = OfflineOcrEngine(
            piRootProvider = { piRoot },
            cacheDirProvider = { tempFolder.root },
            libraryLoader = { fakeLib },
            encodedImageSetter = { _, _, _ -> true },
        )
        try {
            val allocErr = runCatching {
                engine.recognizeRawBoxes(imgFile.absolutePath, listOf(listOf(0, 0, 64, 64)))
            }.exceptionOrNull()
            assertEquals("alloc boom", allocErr?.message)
            verify(exactly = 1) { fakeLib.MaaImageBufferDestroy(fakeImgBuf) }
            verify(exactly = 1) { fakeLib.MaaStringBufferDestroy(fakeEntryBuf) }

            // 恢复正常分配但 MaaTaskerWait 返回 FAILED -> 干净返回空列表且不崩溃
            failSecondStringAlloc = false
            every { fakeLib.MaaRectCreate() } returns mockk<Pointer>(relaxed = true)
            every { fakeLib.MaaTaskerPostRecognition(fakeTasker, "OCR", any(), fakeImgBuf) } returns 99L
            every { fakeLib.MaaTaskerWait(fakeTasker, 99L) } returns MaaStatus.FAILED

            val boxes = engine.recognizeRawBoxes(imgFile.absolutePath, listOf(listOf(0, 0, 64, 64)))
            assertEquals(listOf(emptyList<OcrBox>()), boxes)
        } finally {
            engine.invalidate()
        }
    }

    private fun <T : Any> assertNotNullAndGet(value: T?): T {
        assertNotNull(value)
        return value!!
    }
}
