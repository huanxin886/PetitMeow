package com.aliothmoon.maafw.ui.components

import androidx.compose.ui.graphics.Color
import androidx.compose.ui.text.font.FontWeight
import androidx.compose.ui.text.style.TextDecoration
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.File

class NoticeDialogParserTest {

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "LICENSE").isFile && File(dir, "resource/LICENSE").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    @Test
    fun `agpl license copies match verbatim and parser drops zero tokens`() {
        val root = locateRepoRoot()
        val rootBytes = File(root, "LICENSE").readBytes()
        val resourceBytes = File(root, "resource/LICENSE").readBytes()
        val assetBytes = File(root, "app/src/main/assets/legal/LICENSE").readBytes()

        assertTrue("resource/LICENSE must equal root LICENSE byte-for-byte", rootBytes.contentEquals(resourceBytes))
        assertTrue("assets/legal/LICENSE must equal root LICENSE byte-for-byte", rootBytes.contentEquals(assetBytes))

        val raw = rootBytes.toString(Charsets.UTF_8)
        assertEquals(661, countExactLines(raw))
        assertTrue(isAgplV3FullText(raw))

        val paragraphs = parseLicenseParagraphs(raw)
        assertTrue(paragraphs.size > 50)
        assertEquals(LicenseParagraphKind.CenteredTitle, paragraphs.first().kind)
        assertTrue(paragraphs.any { it.kind == LicenseParagraphKind.SectionHeading && it.text.startsWith("0. Definitions.") })
        assertTrue(paragraphs.any { it.kind == LicenseParagraphKind.SectionHeading && it.text.startsWith("13. Remote Network Interaction") })
        assertTrue(paragraphs.any { it.kind == LicenseParagraphKind.SubClause && it.text.startsWith("a)") })
        assertTrue(paragraphs.any { it.kind == LicenseParagraphKind.NoticeTemplate })

        val whitespace = Regex("\\s+")
        val expectedTokens = raw.trim().split(whitespace).filter(String::isNotEmpty)
        val actualTokens = paragraphs.flatMap { it.text.split(whitespace) }.filter(String::isNotEmpty)
        assertEquals("Every word and punctuation token of AGPL-3.0-only must be preserved verbatim", expectedTokens, actualTokens)
    }

    @Test
    fun `third party notices copies match verbatim and parse tables cleanly`() {
        val root = locateRepoRoot()
        val rootBytes = File(root, "THIRD_PARTY_NOTICES.md").readBytes()
        assertTrue(rootBytes.contentEquals(File(root, "resource/THIRD_PARTY_NOTICES.md").readBytes()))
        assertTrue(rootBytes.contentEquals(File(root, "app/src/main/assets/legal/THIRD_PARTY_NOTICES.md").readBytes()))

        val blocks = parseNoticeMarkdownBlocks(rootBytes.toString(Charsets.UTF_8))
        val tables = blocks.filterIsInstance<NoticeBlock.Table>()
        assertEquals(2, tables.size)
        assertEquals(5, tables[0].headers.size)
        assertEquals(10, tables[0].rows.size)
        assertTrue(tables[0].rows.any { row -> row.any { it.contains("ONNX Runtime") } })
        assertTrue(tables[0].rows.any { row -> row.any { it.contains("sentry-android-core") } })
        assertTrue(tables[0].rows.any { row -> row.any { it.contains("loomix.fun") } && row.any { it.contains("CC BY-NC-SA 4.0") } })
        assertTrue(tables[0].rows.any { row -> row.any { it.contains("wiki_icons.json") } && row.any { it.contains("gameta.gg") } })
        assertTrue(tables[0].rows.any { row -> row.any { it.contains("MaaPetit") } && row.any { it.contains("ReticleTinyClassifier") } })
        assertEquals(6, tables[1].headers.size)
        assertEquals(27, tables[1].rows.size)
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("harvest_catalog.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("diagnostic_images.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("ingredient_tiers.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("cuisine_recipes.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("cuisine_unlocks.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("fish_prices.json") } })
        assertFalse(tables[1].rows.any { row -> row.any { it.contains("reticle_cls.onnx") } })
        assertFalse(tables[1].rows.any { row -> row.any { it.contains("reticle_cls_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("coastal_seg.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("coastal_seg_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("fish_det.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("fish_det_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("inland_seg_v7.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("inland_seg_v7_int8.onnx") } })
        assertFalse(tables[1].rows.any { row -> row.any { it.contains("inland_seg.onnx") } })
        assertFalse(tables[1].rows.any { row -> row.any { it.contains("inland_seg_int8.onnx") } })
        assertFalse(tables[1].rows.any { row -> row.any { it.contains("inland_seg_v4.onnx") } })
        assertFalse(tables[1].rows.any { row -> row.any { it.contains("inland_seg_v4_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("chop_tile_seg.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("chop_tile_seg_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("chop_viewgen_seg.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("chop_viewgen_seg_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("beach_seg.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("beach_seg_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("beachcombing_det.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("beachcombing_det_int8.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("beachcombing_det_crop.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("beachcombing_det_crop_int8.onnx") } })
        assertTrue(blocks.any { it is NoticeBlock.Quote })
        assertTrue(blocks.any { it is NoticeBlock.BulletItem })
        assertTrue(blocks.any { it is NoticeBlock.Divider })
    }

    @Test
    fun `announcement parser keeps plain text untitled`() {
        val sections = parseAnnouncementSections(listOf("Paragraph one", "Paragraph two"))
        assertEquals(2, sections.size)
        assertNull(sections[0].title)
        assertNull(sections[1].title)
    }

    @Test
    fun `announcement parser splits on h2 and preserves nested h3 inside body`() {
        val md = """
            ## **Update to v0.25.1**
            Body line 2026.11.1

            ### Steps
            - Step A

            ## Maintenance `note`
            All clear
        """.trimIndent()

        val sections = parseAnnouncementSections(listOf(md))
        assertEquals(2, sections.size)
        assertEquals("Update to v0.25.1", sections[0].pillLabel)
        assertTrue(sections[0].body.contains("### Steps"))
        assertEquals("Maintenance note", sections[1].pillLabel)
        assertEquals("All clear", sections[1].body)
    }

    @Test
    fun `announcement parser splits on h3 when no h2 exists and ignores fenced code headings`() {
        val md = """
            ### Notice A
            ```
            ### Not a heading
            ```
            ### Notice B
            Done
        """.trimIndent()

        val sections = parseAnnouncementSections(listOf(md))
        assertEquals(2, sections.size)
        assertEquals("Notice A", sections[0].pillLabel)
        assertEquals("Notice B", sections[1].pillLabel)
        assertFalse(sections.any { it.pillLabel == "Not a heading" })
    }

    @Test
    fun `markdown block parser delegates raw html and images to RichFallback`() {
        val md = """
            Plain paragraph

            <span style="color:red">Alert</span>

            ![preview](resource/icon.png)
        """.trimIndent()

        val blocks = parseNoticeMarkdownBlocks(md)
        assertEquals(3, blocks.size)
        assertTrue(blocks[0] is NoticeBlock.Paragraph)
        assertTrue(blocks[1] is NoticeBlock.RichFallback)
        assertTrue(blocks[2] is NoticeBlock.RichFallback)
    }

    @Test
    fun `sidebar width scales cleanly across narrow phone, regular phone, and tablet breakpoints`() {
        assertEquals(88f, noticeSidebarWidthForAvailableDp(258f))
        assertEquals(88f, noticeSidebarWidthForAvailableDp(299.9f))
        assertEquals(104f, noticeSidebarWidthForAvailableDp(300f))
        assertEquals(104f, noticeSidebarWidthForAvailableDp(419.9f))
        assertEquals(132f, noticeSidebarWidthForAvailableDp(420f))
        assertEquals(132f, noticeSidebarWidthForAvailableDp(524f))
    }

    @Test
    fun `color spec parser validates semantic, hex, and animated rainbow speeds safely`() {
        assertEquals(NoticeColorSpec.Semantic("red"), parseNoticeColorSpec("RED"))
        assertEquals(NoticeColorSpec.Semantic("orange"), parseNoticeColorSpec("orange"))
        assertEquals(NoticeColorSpec.HexRgb(0xFF4D4F), parseNoticeColorSpec("#FF4D4F"))
        assertEquals(NoticeColorSpec.HexRgb(0x00B8D9), parseNoticeColorSpec("#00b8d9"))
        assertNull(parseNoticeColorSpec("#FFF"))
        assertNull(parseNoticeColorSpec("#12345G"))
        assertNull(parseNoticeColorSpec("red;background:url(x)"))
        assertNull(parseNoticeColorSpec("unknown"))

        assertEquals(
            NoticeColorSpec.Animated(NoticeAnimatedPalette.RAINBOW, 1.0f),
            parseNoticeColorSpec("rainbow"),
        )
        assertEquals(
            NoticeColorSpec.Animated(NoticeAnimatedPalette.RAINBOW, 0.5f),
            parseNoticeColorSpec("rainbow@slow"),
        )
        assertEquals(
            NoticeColorSpec.Animated(NoticeAnimatedPalette.RAINBOW, 2.0f),
            parseNoticeColorSpec("rainbow@fast"),
        )
        assertEquals(
            NoticeColorSpec.Animated(NoticeAnimatedPalette.AURORA, 3.5f),
            parseNoticeColorSpec("aurora@ultra"),
        )
        assertEquals(
            NoticeColorSpec.Animated(NoticeAnimatedPalette.GOLDFLOW, 1.75f),
            parseNoticeColorSpec("goldflow@1.75x"),
        )
        assertEquals(
            NoticeColorSpec.Animated(NoticeAnimatedPalette.RAINBOW, NOTICE_RAINBOW_MIN_SPEED),
            parseNoticeColorSpec("rainbow@0.01"),
        )
        assertEquals(
            NoticeColorSpec.Animated(NoticeAnimatedPalette.RAINBOW, NOTICE_RAINBOW_MAX_SPEED),
            parseNoticeColorSpec("rainbow@99"),
        )
        assertNull(parseNoticeColorSpec("rainbow@bogus"))
    }

    @Test
    fun `animated color detector and inline markup stripper handle nesting and edge cases`() {
        assertTrue(hasAnimatedNoticeColor("欢迎使用 {rainbow@fast:**PetitMeow**}"))
        assertTrue(hasAnimatedNoticeColor("{aurora@0.8x:极光流光}"))
        assertFalse(hasAnimatedNoticeColor("{red:静态警示} 与 {#FF4D4F:自定义红}"))
        assertFalse(hasAnimatedNoticeColor("普通文本 C++ 与 a == b"))
        val codeOnlyBlocks = parseNoticeMarkdownBlocks("```\n{rainbow@fast:示例}\n```", allowRichFallback = false)
        assertFalse(codeOnlyBlocks.any(::blockHasAnimatedColor))

        assertEquals(
            "PetitMeow 不读内存 账号安全",
            stripNoticeInlineMarkup("{rainbow@fast:**++PetitMeow++**} ==不读内存== {red:++账号安全++}"),
        )
        assertEquals(
            "C++ 与 g++ 和 a == b",
            stripNoticeInlineMarkup("C++ 与 g++ 和 a == b"),
        )
    }

    @Test
    fun `inline rich text preserves outer color and rainbow brush across nested bold and underline`() {
        val palette = NoticeInlinePalette.fallback(
            primaryColor = Color(0xFF2563EB),
            codeBgColor = Color(0xFFE5E7EB),
            boldColor = Color(0xFF111827),
        )
        val styled = buildNoticeInlineText(
            text = "{red:**++严禁商用++**} {#00B8D9:自定义色} {rainbow@fast:**PetitMeow**} ==高亮== C++ 和 g++",
            palette = palette,
            highlightDates = false,
            onExternalUrl = {},
            animTimeSec = 0.75f,
        )

        assertEquals("严禁商用 自定义色 PetitMeow 高亮 C++ 和 g++", styled.text)
        // 验证红字内嵌套加粗+下划线时，内层加粗不会把红字重置成默认 boldColor
        val redStart = styled.text.indexOf("严禁商用")
        val redEnd = redStart + "严禁商用".length
        val redSpans = styled.spanStyles.filter { it.start <= redStart && it.end >= redEnd }
        assertTrue(redSpans.any { it.item.color == palette.red })
        assertTrue(redSpans.any { it.item.fontWeight == FontWeight.Bold && it.item.color == Color.Unspecified })
        assertTrue(redSpans.any { it.item.textDecoration == TextDecoration.Underline })

        // 验证自定义 6 位 hex 色值
        val hexStart = styled.text.indexOf("自定义色")
        val hexEnd = hexStart + "自定义色".length
        assertTrue(styled.spanStyles.any { it.start <= hexStart && it.end >= hexEnd && it.item.color == Color(0xFF00B8D9) })

        // 验证炫彩流光 Brush + 加粗不被内层覆盖
        val rbStart = styled.text.indexOf("PetitMeow")
        val rbEnd = rbStart + "PetitMeow".length
        val rbSpans = styled.spanStyles.filter { it.start <= rbStart && it.end >= rbEnd }
        assertTrue(rbSpans.any { it.item.brush != null })
        assertTrue(rbSpans.any { it.item.fontWeight == FontWeight.Bold && it.item.color == Color.Unspecified })

        // 验证荧光高亮底色且 C++ 和 g++ 不会被误解析为下划线
        val hiStart = styled.text.indexOf("高亮")
        val hiEnd = hiStart + "高亮".length
        assertTrue(styled.spanStyles.any { it.start <= hiStart && it.end >= hiEnd && it.item.background == palette.highlightBg })
        val cppStart = styled.text.indexOf("C++")
        val cppEnd = styled.text.length
        assertTrue(styled.spanStyles.none { it.start >= cppStart && it.end <= cppEnd && it.item.textDecoration == TextDecoration.Underline })
        assertNotNull(styled)
    }
}
