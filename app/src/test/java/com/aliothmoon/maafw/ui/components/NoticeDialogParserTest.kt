package com.aliothmoon.maafw.ui.components

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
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
        assertEquals(6, tables[1].headers.size)
        assertEquals(26, tables[1].rows.size)
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("cuisine_recipes.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("cuisine_unlocks.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("fish_prices.json") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("reticle_cls.onnx") } })
        assertTrue(tables[1].rows.any { row -> row.any { it.contains("reticle_cls_int8.onnx") } })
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
}
