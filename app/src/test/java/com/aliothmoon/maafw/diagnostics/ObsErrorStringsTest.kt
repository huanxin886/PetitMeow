package com.aliothmoon.maafw.diagnostics

import com.aliothmoon.maafw.announcement.AnnouncementRules
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class ObsErrorStringsTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private fun locateRepoRoot(): File {
        var dir = File(System.getProperty("user.dir") ?: ".").absoluteFile
        repeat(4) {
            if (File(dir, "LICENSE").isFile && File(dir, "resource/manifest.json").isFile) return dir
            dir = dir.parentFile ?: return dir
        }
        error("Cannot locate repository root from ${System.getProperty("user.dir")}")
    }

    @Test
    fun `all 87 catalog error codes and obs_err_unknown map to non-zero R_string and valid DiagnosticAction`() {
        val catalog = ObservabilityErrorCode.catalog
        assertEquals("Expected exact 87 ObservabilityErrorCode entries", 87, catalog.size)

        val uniqueHintKeys = mutableSetOf<String>()
        val uniqueActionKeys = mutableSetOf<String>()

        for ((code, meta) in catalog) {
            uniqueHintKeys += meta.userHintKey
            uniqueActionKeys += meta.nextActionKey

            val hintRes = ObsErrorStrings.userHintResOrNull(meta.userHintKey)
            assertNotNull("Missing R.string mapping for userHintKey=${meta.userHintKey} (code=$code)", hintRes)
            assertNotEquals("Zero R.string id for userHintKey=${meta.userHintKey}", 0, hintRes!!)

            val actionRes = ObsErrorStrings.nextActionResOrNull(meta.nextActionKey)
            assertNotNull("Missing R.string mapping for nextActionKey=${meta.nextActionKey} (code=$code)", actionRes)
            assertNotEquals("Zero R.string id for nextActionKey=${meta.nextActionKey}", 0, actionRes!!)

            val binding = ObsErrorStrings.resolve(code)
            assertNotNull("ObsErrorStrings.resolve($code) must not be null", binding)
            assertEquals(code, binding!!.code)
            assertEquals(hintRes, binding.userHintRes)
            assertEquals(actionRes, binding.nextActionRes)
            assertTrue("DiagnosticAction must be valid enum member", binding.action in DiagnosticAction.entries)
            assertFalse("docSlug must never contain URL scheme", binding.docSlug.contains("://"))
            assertTrue("docSlug must be non-blank", binding.docSlug.isNotBlank())

            val keyAction = ObsErrorStrings.actionForNextActionKey(meta.nextActionKey)
            assertTrue(keyAction in DiagnosticAction.entries)
        }

        // 校验未知码兜底 obs_err_unknown 与 obs_action_export_diagnostics
        val unknownDescriptor = ObservabilityErrorCode.describe("NON_EXISTENT_TEST_CODE")
        assertFalse(unknownDescriptor.known)
        assertEquals("obs_err_unknown", unknownDescriptor.userHintKey)
        uniqueHintKeys += unknownDescriptor.userHintKey
        uniqueActionKeys += unknownDescriptor.nextActionKey

        assertEquals(78, uniqueHintKeys.size)
        assertEquals(29, uniqueActionKeys.size)

        val unknownHintRes = ObsErrorStrings.userHintResOrNull(unknownDescriptor.userHintKey)
        val unknownActionRes = ObsErrorStrings.nextActionResOrNull(unknownDescriptor.nextActionKey)
        assertNotNull(unknownHintRes)
        assertNotEquals(0, unknownHintRes!!)
        assertNotNull(unknownActionRes)
        assertNotEquals(0, unknownActionRes!!)

        val unknownBinding = ObsErrorStrings.resolveOrUnknown("NON_EXISTENT_TEST_CODE")
        assertEquals("NON_EXISTENT_TEST_CODE", unknownBinding.code)
        assertEquals(unknownHintRes, unknownBinding.userHintRes)
        assertEquals(unknownActionRes, unknownBinding.nextActionRes)
        assertEquals(DiagnosticAction.EXPORT_DIAG_BUNDLE, unknownBinding.action)
    }

    @Test
    fun `official doc url builder uses trusted petitmeow domain and sanitizes slug and code`() {
        val zhUrl = ObsErrorStrings.buildOfficialDocUrl("troubleshooting", "GUARD_TOOL_BROKEN", isEnglish = false)
        assertEquals("https://petitmeow.cn/docs/troubleshooting/#err-GUARD_TOOL_BROKEN", zhUrl)
        assertTrue(AnnouncementRules.isTrustedActionDomain(zhUrl))

        val enUrl = ObsErrorStrings.buildOfficialDocUrl("troubleshooting", "MODEL_EP_CIRCUIT_OPEN", isEnglish = true)
        assertEquals("https://petitmeow.cn/en/docs/troubleshooting/#err-MODEL_EP_CIRCUIT_OPEN", enUrl)
        assertTrue(AnnouncementRules.isTrustedActionDomain(enUrl))

        // 非法 slug 与 code 必须安全回退默认值，绝不拼接路径遍历或注入字符
        val sanitized = ObsErrorStrings.buildOfficialDocUrl("../evil?x=1", "BAD CODE!", isEnglish = false)
        assertEquals("https://petitmeow.cn/docs/troubleshooting/#err-UNKNOWN", sanitized)
        assertTrue(AnnouncementRules.isTrustedActionDomain(sanitized))
    }

    @Test
    fun `HelpIndexRepository loads real repo help_index_json and handles missing or corrupt files safely`() {
        HelpIndexRepository.clearCacheForTest()

        // 1) 真实仓库产出的 resource/resource/data/help_index.json（PI root = resource/）
        val repoPiRoot = File(locateRepoRoot(), "resource")
        val doc = HelpIndexRepository.load(repoPiRoot)
        assertNotNull("Expected resource/resource/data/help_index.json to parse cleanly", doc)
        assertEquals(1, doc!!.schemaVersion)
        assertEquals(87, doc.counts.observabilityErrors)
        assertTrue("Expected at least 87 error entries", doc.errors.size >= 87)
        assertEquals(65, doc.counts.tasks)
        assertEquals(8, doc.counts.groups)
        assertEquals(9, doc.counts.presets)

        for (code in ObservabilityErrorCode.catalog.keys) {
            val entry = doc.findError(code)
            assertNotNull("help_index.json missing ObservabilityErrorCode $code", entry)
            assertTrue("zh title required for $code", entry!!.zh.title.isNotBlank())
            assertTrue("en title required for $code", entry.en.title.isNotBlank())
            assertTrue("actionType must resolve cleanly for $code", entry.resolvedAction() in DiagnosticAction.entries)
        }

        // 2) 缺失目录安全返回 null
        val emptyRoot = tempFolder.newFolder("empty-pi")
        assertNull(HelpIndexRepository.load(emptyRoot))

        // 3) 损坏 JSON 安全返回 null 不抛异常
        val corruptRoot = tempFolder.newFolder("corrupt-pi")
        File(corruptRoot, HelpIndexRepository.RELATIVE_PATH).apply {
            parentFile!!.mkdirs()
            writeText("{not valid json", Charsets.UTF_8)
        }
        assertNull(HelpIndexRepository.load(corruptRoot))
    }
}
