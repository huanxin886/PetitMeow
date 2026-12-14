package com.aliothmoon.maafw.ui.options

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.DiagnosticSeverity
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.project.DirectoryProjectSource
import com.aliothmoon.maafw.project.ProjectLoadResult
import com.aliothmoon.maafw.project.ProjectLoader
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunPlanResult
import io.mockk.every
import io.mockk.mockkObject
import io.mockk.unmockkObject
import java.io.File
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class ShopBuyCatalogTest {

    @Test
    fun `4个商店页签商品目录齐全且默认开箱包含肉蛋奶`() {
        assertEquals(
            listOf(
                ShopTabCategory.MEMO,
                ShopTabCategory.GROCERIES,
                ShopTabCategory.GARDEN,
                ShopTabCategory.FASHION,
            ),
            ShopTabCategory.SHOP_TABS,
        )
        assertEquals(listOf("备忘所需", "杂货小物", "缤纷园艺", "服饰家居"), ShopTabCategory.SHOP_TABS.map { it.ocrTabName })

        ShopTabCategory.SHOP_TABS.forEach { tab ->
            assertTrue("页签 ${tab.id} 应至少含 1 个预设商品", ShopBuyCatalog.itemsForTab(tab).isNotEmpty())
        }

        val defaults = ShopBuyCatalog.defaultItems()
        assertEquals(listOf("肉", "蛋", "奶"), defaults.map { it.name })
        assertTrue(defaults.all { it.tab == ShopTabCategory.GROCERIES })
        assertEquals("groceries:肉,groceries:蛋,groceries:奶", ShopBuyCatalog.defaultSerialized())

        // 核验 4 个页签的移动端实采代表商品均已收录
        assertEquals(ShopTabCategory.MEMO, ShopBuyCatalog.presetForName("大理石方桌")?.tab)
        assertEquals(ShopTabCategory.GROCERIES, ShopBuyCatalog.presetForName("色彩罐头")?.tab)
        assertEquals(ShopTabCategory.GROCERIES, ShopBuyCatalog.presetForName("花叶拼布地板")?.tab)
        assertEquals(ShopTabCategory.GARDEN, ShopBuyCatalog.presetForName("水稻种子")?.tab)
        assertEquals(ShopTabCategory.GARDEN, ShopBuyCatalog.presetForName("白雏菊种子")?.tab)
        assertEquals(ShopTabCategory.GARDEN, ShopBuyCatalog.presetForName("黄雏菊种子")?.tab)
        assertEquals(ShopTabCategory.FASHION, ShopBuyCatalog.presetForName("蓝色拼花瓷浴缸")?.tab)
        assertEquals(ShopTabCategory.FASHION, ShopBuyCatalog.presetForName("深木三角边柜")?.tab)
    }

    @Test
    fun `多商品增删切换去重与序列化反序列化往返一致`() {
        var list = ShopBuyCatalog.defaultItems()

        // 取消预设「蛋」并勾选「色彩罐头」「水稻种子」
        val eggPreset = ShopBuyCatalog.presetForName("蛋")!!
        val canPreset = ShopBuyCatalog.presetForName("色彩罐头")!!
        val ricePreset = ShopBuyCatalog.presetForName("水稻种子")!!

        list = ShopBuyCatalog.togglePreset(list, eggPreset)
        list = ShopBuyCatalog.togglePreset(list, canPreset)
        list = ShopBuyCatalog.togglePreset(list, ricePreset)
        assertEquals(listOf("肉", "奶", "色彩罐头", "水稻种子"), list.map { it.name })

        // 添加多个自定义商品（含指定页签与全部页签自动查找）
        list = ShopBuyCatalog.addCustomItem(list, "限定蓝莓种子", ShopTabCategory.GARDEN)
        list = ShopBuyCatalog.addCustomItem(list, "复古藤编椅", ShopTabCategory.ALL)
        // 重复添加同名商品仅更新其页签，不产生重复条目
        list = ShopBuyCatalog.addCustomItem(list, "复古藤编椅", ShopTabCategory.FASHION)
        assertEquals(6, list.size)
        assertEquals(ShopTabCategory.FASHION, list.last().tab)

        // 往返序列化/反序列化保序且字段完全一致
        val wire = ShopBuyCatalog.serialize(list)
        val decoded = ShopBuyCatalog.parse(wire)
        assertEquals(list, decoded)

        // 移除单项
        list = ShopBuyCatalog.removeItem(list, ShopSelectedItem("色彩罐头", ShopTabCategory.GROCERIES))
        assertFalse(ShopBuyCatalog.containsName(list, "色彩罐头"))
        assertEquals(5, list.size)
    }

    @Test
    fun `兼容纯逗号中文标点与JSON数组解析并正确折叠繁体别名`() {
        val cnParsed = ShopBuyCatalog.parse("杂货小物：色彩罐头、缤纷园艺：黃雏菊种子；meat， 自定义地毯")
        assertEquals(
            listOf(
                ShopSelectedItem("色彩罐头", ShopTabCategory.GROCERIES),
                ShopSelectedItem("黃雏菊种子", ShopTabCategory.GARDEN),
                ShopSelectedItem("肉", ShopTabCategory.GROCERIES),
                ShopSelectedItem("自定义地毯", ShopTabCategory.ALL),
            ),
            cnParsed,
        )
        assertTrue(ShopBuyCatalog.containsName(cnParsed, "黄雏菊种子"))

        val jsonParsed = ShopBuyCatalog.parse(
            """[{"name":"肉","tab":"groceries"},{"name":"水稻种子","tab":"garden"},{"name":"任意挂画","tab":"all"}]""",
        )
        assertEquals(
            listOf(
                ShopSelectedItem("肉", ShopTabCategory.GROCERIES),
                ShopSelectedItem("水稻种子", ShopTabCategory.GARDEN),
                ShopSelectedItem("任意挂画", ShopTabCategory.ALL),
            ),
            jsonParsed,
        )
    }

    @Test
    fun `空白恶意字符分隔符与超限输入均安全过滤`() {
        assertNull(ShopBuyCatalog.sanitizeItemName(""))
        assertNull(ShopBuyCatalog.sanitizeItemName("   \t\r\n  "))
        assertNull(ShopBuyCatalog.sanitizeItemName(",;|:：\"'\\<>{}[]"))

        val cleaned = ShopBuyCatalog.sanitizeItemName("  草莓\u0000种子,;{drop}  ")
        assertEquals("草莓种子drop", cleaned)

        val longRaw = "超长商品名称".repeat(20)
        val clipped = ShopBuyCatalog.sanitizeItemName(longRaw)!!
        assertTrue(clipped.length <= MAX_SHOP_ITEM_NAME_LENGTH)

        // 上限保护：超过 MAX_SHOP_ITEMS_COUNT 不崩溃且截断
        var list = emptyList<ShopSelectedItem>()
        for (i in 1..(MAX_SHOP_ITEMS_COUNT + 10)) {
            list = ShopBuyCatalog.addCustomItem(list, "自定义商品$i", ShopTabCategory.ALL)
        }
        assertEquals(MAX_SHOP_ITEMS_COUNT, list.size)
    }

    @Test
    fun `OptionEditor绑定ShopBuy_ItemsList且interface_json编译出合法RunPlan`() {
        val editorSource = TestSources.resolve("src/main/java/com/aliothmoon/maafw/ui/options/OptionEditor.kt").readText()
        assertTrue(
            "OptionEditor.kt 应包含 ShopBuy_ItemsList 专属分派分支",
            editorSource.contains("SHOP_BUY_ITEMS_LIST_OPTION") && editorSource.contains("ShopBuyListEditor("),
        )

        val resourceRoot = listOf(File("../resource"), File("resource"))
            .firstOrNull { File(it, "interface.json").isFile }
            ?: error("resource/interface.json not found (cwd=${File(".").absolutePath})")

        mockkObject(AppLocales)
        val definition = try {
            every { AppLocales.currentProjectTag() } returns "zh-CN"
            val loaded = ProjectLoader(DirectoryProjectSource(resourceRoot)).load()
            assertTrue("resource/ 加载应成功: $loaded", loaded is ProjectLoadResult.Ready)
            val ready = loaded as ProjectLoadResult.Ready
            val errors = ready.diagnostics.filter { it.severity == DiagnosticSeverity.Error }
            assertTrue("interface.json 加载不应有 Error 诊断: $errors", errors.isEmpty())
            ready.definition
        } finally {
            unmockkObject(AppLocales)
        }

        val shopTask = definition.task("PetitShopBulkBuy")
        val craftTask = definition.task("PetitAssistCrafting")
        val exploreTask = definition.task("PetitExplorationAssist")
        assertTrue("interface.json 应声明 PetitShopBulkBuy", shopTask != null)
        assertTrue("interface.json 应声明 PetitAssistCrafting", craftTask != null)
        assertTrue("interface.json 应声明 Explore_EnableCrafting", exploreTask!!.optionNames.contains("Explore_EnableCrafting"))

        val cfgId = RunConfigurationId("shop-craft-test")
        val userConfig = UserConfiguration(
            activeControllerName = "petit_android",
            activeResourceName = "default",
            activeConfigurationId = cfgId,
            configurations = listOf(
                RunConfiguration(
                    id = cfgId,
                    name = "ShopAndCraft",
                    tasks = listOf(
                        ConfiguredTask(
                            instanceId = "inst-shop",
                            taskName = "PetitShopBulkBuy",
                            enabled = true,
                            optionValues = mapOf(
                                SHOP_BUY_ITEMS_LIST_OPTION to OptionValue.Inputs(
                                    mapOf(SHOP_BUY_ITEMS_FIELD_NAME to "groceries:色彩罐头,garden:水稻种子"),
                                ),
                                "ShopBuy_MaxBatch" to OptionValue.SingleCase("Yes"),
                                "ShopBuy_Loops" to OptionValue.SingleCase("custom"),
                                "ShopBuy_CustomLoops" to OptionValue.Inputs(mapOf("custom_loops" to "12")),
                                "ShopBuy_AutoClose" to OptionValue.SingleCase("Yes"),
                            ),
                        ),
                        ConfiguredTask(
                            instanceId = "inst-craft",
                            taskName = "PetitAssistCrafting",
                            enabled = true,
                            optionValues = mapOf(
                                "Crafting_Mode" to OptionValue.SingleCase("auto_craft"),
                                "Crafting_MaxBatch" to OptionValue.SingleCase("Yes"),
                                "Crafting_MaxRounds" to OptionValue.SingleCase("10"),
                                "Crafting_SkipAnimation" to OptionValue.SingleCase("Yes"),
                                "Crafting_AutoContinue" to OptionValue.SingleCase("Yes"),
                            ),
                        ),
                    ),
                ),
            ),
        )

        val built = RunPlanBuilder.build(definition, userConfig)
        assertTrue("RunPlan 应构建成功: $built", built is RunPlanResult.Success)
        val plan = (built as RunPlanResult.Success).plan
        assertEquals(2, plan.tasks.size)

        val shopParam = (plan.tasks[0].pipelineOverrides.single()["PetitShopBulkBuy"] as JsonObject)["custom_action_param"]!!.jsonObject
        assertEquals("groceries:色彩罐头,garden:水稻种子", shopParam["items_list"]!!.jsonPrimitive.content)
        assertEquals(true, shopParam["max_batch"]!!.jsonPrimitive.booleanOrNull)
        assertEquals(true, shopParam["use_custom_loops"]!!.jsonPrimitive.booleanOrNull)
        assertEquals(12, shopParam["custom_loops"]!!.jsonPrimitive.intOrNull)
        assertEquals(true, shopParam["auto_close"]!!.jsonPrimitive.booleanOrNull)

        val craftParam = (plan.tasks[1].pipelineOverrides.single()["PetitAssistCrafting"] as JsonObject)["custom_action_param"]!!.jsonObject
        assertEquals("auto_craft", craftParam["mode"]!!.jsonPrimitive.content)
        assertEquals(true, craftParam["auto_max_batch"]!!.jsonPrimitive.booleanOrNull)
        assertEquals(10, craftParam["max_rounds"]!!.jsonPrimitive.intOrNull)
        assertEquals(true, craftParam["skip_animation"]!!.jsonPrimitive.booleanOrNull)
        assertEquals(true, craftParam["auto_continue"]!!.jsonPrimitive.booleanOrNull)
    }
}
