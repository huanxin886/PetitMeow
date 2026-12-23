package com.aliothmoon.maafw.ui.home

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Test

class HomeUpdateSummaryFormatterTest {

    @Test
    fun `chinese default 720p resource compacts to ZH without verbose words`() {
        val result = formatCompactBuiltinResourceSummary(
            resourceName = "default",
            resourceLabel = "默认资源（简体中文 · 720P 基准）",
            effectiveVersion = "0.3.11-beta.1",
            zhShort = "ZH",
            enShort = "EN",
            fallback = "内置",
        )
        assertEquals("ZH · 0.3.11-beta.1", result)
        assertFalse(result.contains("默认资源"))
        assertFalse(result.contains("简体中文"))
    }

    @Test
    fun `chinese 1080p resource compacts to ZH 1080P`() {
        val result = formatCompactBuiltinResourceSummary(
            resourceName = "hd_1080p",
            resourceLabel = "高清资源（简体中文 · 1080P 基准）",
            effectiveVersion = "2026-12-22",
            zhShort = "ZH",
            enShort = "EN",
            fallback = "内置",
        )
        assertEquals("ZH 1080P · 2026-12-22", result)
        assertFalse(result.contains("高清资源"))
        assertFalse(result.contains("简体中文"))
    }

    @Test
    fun `english 720p and 1080p resources compact to EN and EN 1080P`() {
        assertEquals(
            "EN · 0.3.11",
            formatCompactBuiltinResourceSummary(
                resourceName = "en_default",
                resourceLabel = "English (720P)",
                effectiveVersion = "0.3.11",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "Bundled",
            ),
        )
        assertEquals(
            "EN 1080P · 0.3.11",
            formatCompactBuiltinResourceSummary(
                resourceName = "hd_1080p_en",
                resourceLabel = "English 1080P",
                effectiveVersion = "0.3.11",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "Bundled",
            ),
        )
    }

    @Test
    fun `omits separator when version is absent`() {
        assertEquals(
            "ZH",
            formatCompactBuiltinResourceSummary(
                resourceName = "default",
                resourceLabel = null,
                effectiveVersion = null,
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
        assertEquals(
            "ZH 1080P",
            formatCompactBuiltinResourceSummary(
                resourceName = null,
                resourceLabel = "高清资源 1080p",
                effectiveVersion = "   ",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
        assertEquals(
            "EN",
            formatCompactBuiltinResourceSummary(
                resourceName = null,
                resourceLabel = "English",
                effectiveVersion = null,
                zhShort = "ZH",
                enShort = "EN",
                fallback = "Bundled",
            ),
        )
    }

    @Test
    fun `handles missing resource name and label gracefully`() {
        assertEquals(
            "0.3.11-beta.1",
            formatCompactBuiltinResourceSummary(
                resourceName = null,
                resourceLabel = null,
                effectiveVersion = "0.3.11-beta.1",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
        assertEquals(
            "内置",
            formatCompactBuiltinResourceSummary(
                resourceName = "",
                resourceLabel = " ",
                effectiveVersion = null,
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
    }

    @Test
    fun `does not misclassify words merely containing en substring as english`() {
        assertEquals(
            "ZH · 1.0.0",
            formatCompactBuiltinResourceSummary(
                resourceName = "screen_default",
                resourceLabel = "简体中文",
                effectiveVersion = "1.0.0",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
    }

    @Test
    fun `preserves non-chinese jp_1080p resource without mislabeling as ZH`() {
        assertEquals(
            "日本語リソース 1080P · 1.2.0",
            formatCompactBuiltinResourceSummary(
                resourceName = "jp_1080p",
                resourceLabel = "  日本語リソース 1080P  ",
                effectiveVersion = "1.2.0",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
        assertEquals(
            "jp_1080p · 1.2.0",
            formatCompactBuiltinResourceSummary(
                resourceName = "jp_1080p",
                resourceLabel = null,
                effectiveVersion = "1.2.0",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
        assertEquals(
            "日本語 1080P · 1.2.0",
            formatCompactBuiltinResourceSummary(
                resourceName = "jp_1080p",
                resourceLabel = "日本語 1080P",
                effectiveVersion = "1.2.0",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
    }

    @Test
    fun `preserves custom_hd resource without mislabeling as ZH`() {
        assertEquals(
            "Custom HD · 2.0.0",
            formatCompactBuiltinResourceSummary(
                resourceName = "custom_hd",
                resourceLabel = "  Custom HD  ",
                effectiveVersion = "2.0.0",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
        assertEquals(
            "custom_hd · 2.0.0",
            formatCompactBuiltinResourceSummary(
                resourceName = "custom_hd",
                resourceLabel = null,
                effectiveVersion = "2.0.0",
                zhShort = "ZH",
                enShort = "EN",
                fallback = "内置",
            ),
        )
    }
}
