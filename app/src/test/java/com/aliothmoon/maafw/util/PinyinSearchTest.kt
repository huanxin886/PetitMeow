package com.aliothmoon.maafw.util

import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.living.LivingCatalog
import java.nio.charset.StandardCharsets
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/**
 * 全局拼音与首字母检索工具单元测试（#455）。
 * 覆盖全拼、首字母、音节前缀、中拼混输、多音字、生僻鱼类汉字（鿕/䰾）、v/u 互换及全量图鉴回归。
 */
class PinyinSearchTest {

    @Test
    fun matchesFullPinyinInitialsPrefixesAndSpaces() {
        assertTrue(PinyinSearch.matches("时鱼汤", "syt"))
        assertTrue(PinyinSearch.matches("时鱼汤", "SYT"))
        assertTrue(PinyinSearch.matches("时鱼汤", "shiyutang"))
        assertTrue(PinyinSearch.matches("时鱼汤", "shiyut"))
        assertTrue(PinyinSearch.matches("时鱼汤", "shi yu"))
        assertTrue(PinyinSearch.matches("时鱼汤", "shyt"))
        assertTrue(PinyinSearch.matches("黑绒月季", "hryj"))
        assertTrue(PinyinSearch.matches("黑绒月季", "heirong"))
        assertTrue(PinyinSearch.matches("紫大花马齿苋", "mcx"))
        assertTrue(PinyinSearch.matches("紫大花马齿苋", "machixian"))
        assertTrue(PinyinSearch.matches("手工图桌", "sgtz"))
        assertTrue(PinyinSearch.matches("手工图桌", "tuzhuo"))
        assertFalse(PinyinSearch.matches("时鱼汤", "hiy"))
        assertFalse(PinyinSearch.matches("手工图桌", "xyz"))
    }

    @Test
    fun matchesMixedHanziAndPinyinAndSeparators() {
        assertTrue(PinyinSearch.matches("时鱼汤", "时yt"))
        assertTrue(PinyinSearch.matches("时鱼汤", "时yut"))
        assertTrue(PinyinSearch.matches("凉草编织地板", "凉草db"))
        assertTrue(PinyinSearch.matches("塔法创想礼盒·一", "tfcxlhy"))
        assertTrue(PinyinSearch.matches("禾夏创想礼盒·三", "hxcxlhs"))
        assertTrue(PinyinSearch.matchesAllTokens("lc diban", "凉草编织地板"))
        assertTrue(PinyinSearch.matchesAllTokens("hx lihe", "禾夏创想礼盒·三"))
        assertFalse(PinyinSearch.matchesAllTokens("lc hehua", "凉草编织地板"))
    }

    @Test
    fun supportsUmlautVAndUEquivalenceAndRareGameHanzi() {
        assertTrue(PinyinSearch.matches("绿向日葵", "lvxrk"))
        assertTrue(PinyinSearch.matches("绿向日葵", "luxrk"))
        assertTrue(PinyinSearch.matches("绿向日葵", "lvxiangrikui"))
        assertTrue(PinyinSearch.matches("绿向日葵", "luxiangrikui"))

        // 生僻鱼类汉字：鿕 (U+9FD5 -> dan) 与 䰾 (U+4C3E -> ba)
        assertEquals(listOf("dan"), PinyinSearch.pinyinOf('\u9FD5'))
        assertEquals(listOf("ba"), PinyinSearch.pinyinOf('\u4C3E'))
        assertTrue(PinyinSearch.matches("玫瑰鿕", "mgd"))
        assertTrue(PinyinSearch.matches("玫瑰鿕", "meiguidan"))
        assertTrue(PinyinSearch.matches("倒刺䰾", "dcb"))
        assertTrue(PinyinSearch.matches("倒刺䰾", "daociba"))
    }

    @Test
    fun supportsCommonPolyphonesAndLiteralEnglishQueries() {
        // 多音字双读音命中
        assertTrue(PinyinSearch.matches("凉草编织地板", "diban"))
        assertTrue(PinyinSearch.matches("凉草编织地板", "deban"))
        assertTrue(PinyinSearch.matches("朝颜矮牵牛", "chaoyan"))
        assertTrue(PinyinSearch.matches("朝颜矮牵牛", "zhaoyan"))
        assertTrue(PinyinSearch.matches("长椅", "changyi"))
        assertTrue(PinyinSearch.matches("长椅", "zhangyi"))
        assertTrue(PinyinSearch.matches("重瓣花", "chongban"))
        assertTrue(PinyinSearch.matches("重瓣花", "zhongban"))

        // 原文中文、英文大小写与 NFKC 全角字符兼容
        assertTrue(PinyinSearch.matches("手工图桌", "图桌"))
        assertTrue(PinyinSearch.matches("Rose Danio", "rose"))
        assertTrue(PinyinSearch.matches("Rose Danio", "DANIO"))
        assertTrue(PinyinSearch.matches("ＳＨＩＹＵ", "shiyu"))

        // 空值与空查询语义
        assertFalse(PinyinSearch.matches(null, "a"))
        assertTrue(PinyinSearch.matches("手工图桌", ""))
        assertTrue(PinyinSearch.matchesAny("", null, "手工图桌"))
        assertFalse(PinyinSearch.matchesAny("", null, null))
        assertTrue(PinyinSearch.matchesAny("sgtz", null, "手工图桌", "杂草"))
    }

    @Test
    fun classifiesPinyinQueriesMatchingUpstreamRules() {
        assertTrue(PinyinSearch.isPinyinSearchQuery("huanggua"))
        assertTrue(PinyinSearch.isPinyinSearchQuery("syt"))
        assertTrue(PinyinSearch.isPinyinSearchQuery("shi yu"))
        assertTrue(PinyinSearch.isPinyinSearchQuery("时y"))
        assertFalse(PinyinSearch.isPinyinSearchQuery(""))
        assertFalse(PinyinSearch.isPinyinSearchQuery("a"))
        assertFalse(PinyinSearch.isPinyinSearchQuery("1234"))
        assertFalse(PinyinSearch.isPinyinSearchQuery("ABC123"))
        assertFalse(PinyinSearch.isPinyinSearchQuery("ABCDEFGH")) // 8 位大写星码走服务端
        assertFalse(PinyinSearch.isPinyinSearchQuery("时鱼汤"))
    }

    @Test
    fun coversAllBundledFurnitureAndClothingCatalogItems() {
        PinyinSearch.clearCache()
        val furniture = LivingCatalog.parseFurniture(
            TestSources.resolve("src/main/assets/data/furniture.json").readText(StandardCharsets.UTF_8),
        )
        val clothing = LivingCatalog.parseClothing(
            TestSources.resolve("src/main/assets/data/clothing.json").readText(StandardCharsets.UTF_8),
        )
        assertEquals(1055, furniture.items.size)
        assertEquals(776, clothing.items.size)

        val allItems = furniture.items + clothing.items
        for (item in allItems) {
            val init = PinyinSearch.initials(item.name)
            assertTrue("initials blank for ${item.name}", init.isNotBlank())
            assertTrue("item ${item.name} failed to match own initials $init", PinyinSearch.matches(item.name, init))
        }
    }

    @Test
    fun avoidsExponentialBacktrackingOnAdversarialMixedQuery() {
        val text = "啊a".repeat(12)
        val needle = "啊a".repeat(5) + "啊z"
        val startNs = System.nanoTime()
        assertFalse(PinyinSearch.matches(text, needle))
        val elapsedMs = (System.nanoTime() - startNs) / 1_000_000L
        assertTrue("Expected <500ms on adversarial mixed query, took ${elapsedMs}ms", elapsedMs < 500L)
    }
}
