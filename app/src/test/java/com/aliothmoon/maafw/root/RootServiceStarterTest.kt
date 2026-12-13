package com.aliothmoon.maafw.root

import com.aliothmoon.maafw.TestSources
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test

/** 验证 [RootServiceStarter] 绝不在启动调试日志中明文打印内部 bootstrap UUID。 */
class RootServiceStarterTest {

    @Test
    fun redactBootstrapTokenKeepsShortPrefixOnlyForFullUuid() {
        val uuid = "550e8400-e29b-41d4-a716-446655440000"
        val redacted = RootServiceStarter.redactBootstrapToken(uuid)

        assertEquals("550e8400***", redacted)
        assertFalse(redacted.contains(uuid))
        assertFalse(redacted.contains("446655440000"))
        assertFalse(redacted.contains("e29b"))
    }

    @Test
    fun redactBootstrapTokenHidesShortAndEmptyInputs() {
        assertEquals("<empty>", RootServiceStarter.redactBootstrapToken(null))
        assertEquals("<empty>", RootServiceStarter.redactBootstrapToken(""))
        assertEquals("<empty>", RootServiceStarter.redactBootstrapToken("   "))
        assertEquals("***", RootServiceStarter.redactBootstrapToken("short"))
        assertEquals("***", RootServiceStarter.redactBootstrapToken("123456789012345"))
        assertEquals("12345678***", RootServiceStarter.redactBootstrapToken("1234567890123456"))
    }

    @Test
    fun formatServiceCreatedLogNeverContainsFullUuid() {
        val uuid = "a1b2c3d4-5678-49ab-9cde-f01234567890"
        val line = RootServiceStarter.formatServiceCreatedLog(uuid)

        assertEquals("[RootServiceStarter] RootUserService.create() ok, token=a1b2c3d4***", line)
        assertFalse(line.contains(uuid))
        assertFalse(line.contains("f01234567890"))
    }

    @Test
    fun starterSourceNeverLogsRawBootstrapToken() {
        val starterSource = TestSources.resolve("src/main/java/com/aliothmoon/maafw/root/RootServiceStarter.java")
            .readText()
        assertFalse(
            "RootServiceStarter 不得直接打印 createdService.token() 明文",
            starterSource.contains("\" + createdService.token()"),
        )
        assertTrue(starterSource.contains("formatServiceCreatedLog(createdService.token())"))

        val backendSource = TestSources.resolve(
            "src/main/java/com/aliothmoon/maafw/privileged/ProcessServiceConnectorBackend.kt",
        ).readText()
        assertFalse(
            "ProcessServiceConnectorBackend 不得向日志传入裸 token=",
            backendSource.contains("token=\$token"),
        )
        assertTrue(backendSource.contains("RootServiceStarter.redactBootstrapToken(token)"))
    }
}
