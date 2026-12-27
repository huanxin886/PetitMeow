package com.aliothmoon.maafw.remote.internal

import android.os.Build
import com.aliothmoon.maafw.third.Ln
import io.mockk.every
import io.mockk.just
import io.mockk.mockkObject
import io.mockk.mockkStatic
import io.mockk.runs
import io.mockk.unmockkObject
import io.mockk.unmockkStatic
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Test

/** 验证 [PermissionGrantHelper] 的 binder/shell 回退、合并单次 shell 与防重幂等行为。 */
class PermissionGrantHelperTest {

    private val pkg = "io.github.huanxin886.petitmeow"
    private val uid = 10_345

    @Before
    fun setUp() {
        PermissionGrantHelper.resetForTest()
        mockkStatic(Ln::class)
        every { Ln.i(any()) } just runs
        every { Ln.w(any()) } just runs
        every { Ln.e(any()) } just runs
    }

    @After
    fun tearDown() {
        PermissionGrantHelper.resetForTest()
        unmockkStatic(Ln::class)
    }

    @Test
    fun android11Plus_binderSuccess_skipsShellFallback() {
        val commands = mutableListOf<String>()

        val granted = PermissionGrantHelper.grantStoragePermission(
            packageName = pkg,
            uid = uid,
            sdkInt = Build.VERSION_CODES.R,
            allowBinderOp = { _, _ -> true },
            shellExec = { cmd ->
                commands += cmd
                0
            },
            shellExecOutput = { cmd ->
                commands += cmd
                RemoteUtils.ShellExecResult(0, "")
            },
            grantRuntime = { _, _, _ -> false },
        )

        assertTrue(granted)
        assertTrue("binder 成功后不应执行 shell appops 回退", commands.isEmpty())
    }

    @Test
    fun android11Plus_binderFails_fallsBackToAppopsAndVerifiesWithAppopsGet() {
        val execCommands = mutableListOf<String>()
        val queryCommands = mutableListOf<String>()

        val granted = PermissionGrantHelper.grantStoragePermission(
            packageName = pkg,
            uid = uid,
            sdkInt = 36,
            allowBinderOp = { _, _ -> false },
            shellExec = { cmd ->
                execCommands += cmd
                0
            },
            shellExecOutput = { cmd ->
                queryCommands += cmd
                RemoteUtils.ShellExecResult(0, "Uid mode: MANAGE_EXTERNAL_STORAGE: allow\n")
            },
            grantRuntime = { _, _, _ -> false },
        )

        assertTrue(granted)
        assertEquals(
            listOf(
                "appops set --uid $pkg MANAGE_EXTERNAL_STORAGE allow",
                "appops set $pkg MANAGE_EXTERNAL_STORAGE allow",
            ),
            execCommands,
        )
        assertEquals(
            listOf("appops get --uid $pkg MANAGE_EXTERNAL_STORAGE"),
            queryCommands,
        )
    }

    @Test
    fun android11Plus_uidModeUnavailable_fallsBackToPackageAppopsGetVerification() {
        val queryCommands = mutableListOf<String>()

        val granted = PermissionGrantHelper.grantStoragePermission(
            packageName = pkg,
            uid = uid,
            sdkInt = 36,
            allowBinderOp = { _, _ -> false },
            shellExec = { cmd -> if (cmd.contains("--uid")) 1 else 0 },
            shellExecOutput = { cmd ->
                queryCommands += cmd
                if (cmd.contains("--uid")) {
                    RemoteUtils.ShellExecResult(1, "Unknown option: --uid")
                } else {
                    RemoteUtils.ShellExecResult(0, "MANAGE_EXTERNAL_STORAGE: allow; time=+5ms ago")
                }
            },
            grantRuntime = { _, _, _ -> false },
        )

        assertTrue(granted)
        assertEquals(
            listOf(
                "appops get --uid $pkg MANAGE_EXTERNAL_STORAGE",
                "appops get $pkg MANAGE_EXTERNAL_STORAGE",
            ),
            queryCommands,
        )
    }

    @Test
    fun android11Plus_appopsGetStillDenied_returnsFalse() {
        val granted = PermissionGrantHelper.grantStoragePermission(
            packageName = pkg,
            uid = uid,
            sdkInt = 36,
            allowBinderOp = { _, _ -> false },
            shellExec = { 0 },
            shellExecOutput = { RemoteUtils.ShellExecResult(0, "Uid mode: MANAGE_EXTERNAL_STORAGE: default") },
            grantRuntime = { _, _, _ -> false },
        )

        assertFalse(granted)
    }

    @Test
    fun android11Plus_rejectsUnsafePackageNameBeforeShellFallback() {
        val commands = mutableListOf<String>()

        val granted = PermissionGrantHelper.grantStoragePermission(
            packageName = "com.example; rm -rf /",
            uid = uid,
            sdkInt = 36,
            allowBinderOp = { _, _ -> false },
            shellExec = { cmd ->
                commands += cmd
                0
            },
            shellExecOutput = { RemoteUtils.ShellExecResult(0, "MANAGE_EXTERNAL_STORAGE: allow") },
            grantRuntime = { _, _, _ -> false },
        )

        assertFalse(granted)
        assertTrue("非法包名不得拼入 shell 命令", commands.isEmpty())
    }

    @Test
    fun isStorageAppOpAllowed_parsesAospOutputsAccurately() {
        assertTrue(PermissionGrantHelper.isStorageAppOpAllowed("Uid mode: MANAGE_EXTERNAL_STORAGE: allow"))
        assertTrue(PermissionGrantHelper.isStorageAppOpAllowed("MANAGE_EXTERNAL_STORAGE: allow; time=+1s ago"))
        assertFalse(PermissionGrantHelper.isStorageAppOpAllowed("Uid mode: MANAGE_EXTERNAL_STORAGE: default"))
        assertFalse(PermissionGrantHelper.isStorageAppOpAllowed("MANAGE_EXTERNAL_STORAGE: ignore"))
        assertFalse(PermissionGrantHelper.isStorageAppOpAllowed("No operations."))
    }

    @Test
    fun belowAndroid11_usesLegacyRuntimeStoragePermissions() {
        val requested = mutableListOf<String>()
        val granted = PermissionGrantHelper.grantStoragePermission(
            packageName = pkg,
            uid = uid,
            sdkInt = Build.VERSION_CODES.Q,
            allowBinderOp = { _, _ -> false },
            shellExec = { 1 },
            shellExecOutput = { RemoteUtils.ShellExecResult(1, "") },
            grantRuntime = { _, perm, _ ->
                requested += perm
                true
            },
        )

        assertTrue(granted)
        assertEquals(
            listOf(
                "android.permission.READ_EXTERNAL_STORAGE",
                "android.permission.WRITE_EXTERNAL_STORAGE",
            ),
            requested,
        )
    }

    @Test
    fun grantAccessibilityService_alreadyListedUnbound_triggersRebindAndEnablesMasterFlag() {
        val serviceId = "io.github.huanxin886.petitmeow/com.aliothmoon.maafw.service.AccessibilityHelperService"
        val otherService = "com.example.other/.Service"
        var storedServices = "$otherService:$serviceId"
        var storedEnabled = 0
        val serviceWrites = mutableListOf<String>()
        val enabledWrites = mutableListOf<Int>()
        val delays = mutableListOf<Long>()

        val ok = PermissionGrantHelper.grantAccessibilityService(
            serviceId = serviceId,
            readEnabledServices = { storedServices },
            writeEnabledServices = { value ->
                serviceWrites += value
                storedServices = value
                true
            },
            readAccessibilityEnabled = { storedEnabled },
            writeAccessibilityEnabled = { value ->
                enabledWrites += value
                storedEnabled = value
                true
            },
            sleepMs = { delays += it },
        )

        assertTrue(ok)
        // 必须先移除再写回触发系统重绑，且将 ACCESSIBILITY_ENABLED 置 1（不得假启用短路直接跳过）
        assertEquals(listOf(otherService, "$otherService:$serviceId"), serviceWrites)
        assertEquals(listOf(1), enabledWrites)
        assertEquals(1, delays.size)
        assertEquals(1, storedEnabled)
    }

    @Test
    fun grantAccessibilityService_readbackFailureReturnsFalse() {
        val serviceId = "io.github.huanxin886.petitmeow/com.aliothmoon.maafw.service.AccessibilityHelperService"
        val ok = PermissionGrantHelper.grantAccessibilityService(
            serviceId = serviceId,
            readEnabledServices = { "" },
            writeEnabledServices = { true },
            readAccessibilityEnabled = { 0 },
            writeAccessibilityEnabled = { true },
            sleepMs = {},
        )
        assertFalse(ok)
    }

    @Test
    fun grantBackgroundUnrestricted_nonZeroExitCodeDoesNotLogFakeSuccessAndReturnsFalse() {
        val infoLogs = mutableListOf<String>()
        val warnLogs = mutableListOf<String>()
        every { Ln.i(any()) } answers { infoLogs += firstArg<String>() }
        every { Ln.w(any()) } answers { warnLogs += firstArg<String>() }

        val granted = PermissionGrantHelper.grantBackgroundUnrestricted(
            packageName = pkg,
            uid = uid,
            sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
            allowBgOps = { _, _ -> true },
            shellExec = { cmd -> if (cmd.contains("set-bg-restriction-level")) 255 else 0 },
            disablePhantom = { true },
        )

        assertFalse(granted)
        assertTrue(
            "非 0 退出码时严禁输出假成功日志, got infoLogs=$infoLogs",
            infoLogs.none { it.contains("Background unrestricted for $pkg") },
        )
        assertTrue(
            "应记录包含退出码的警告日志, got warnLogs=$warnLogs",
            warnLogs.any { it.contains("exitCode=255") },
        )
    }

    @Test
    fun grantBackgroundUnrestricted_allZeroAndOpsAllowedLogsSuccess() {
        val infoLogs = mutableListOf<String>()
        every { Ln.i(any()) } answers { infoLogs += firstArg<String>() }

        val granted = PermissionGrantHelper.grantBackgroundUnrestricted(
            packageName = pkg,
            uid = uid,
            sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
            allowBgOps = { _, _ -> true },
            shellExec = { 0 },
            disablePhantom = { true },
        )

        assertTrue(granted)
        assertTrue(infoLogs.any { it.contains("Background unrestricted for $pkg") })
    }

    @Test
    fun disablePhantomProcessKiller_nonZeroExitReportsIncompleteWithoutFakeSuccessLog() {
        val infoLogs = mutableListOf<String>()
        val warnLogs = mutableListOf<String>()
        every { Ln.i(any()) } answers { infoLogs += firstArg<String>() }
        every { Ln.w(any()) } answers { warnLogs += firstArg<String>() }

        val ok = PermissionGrantHelper.disablePhantomProcessKiller(
            sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
            shellExec = { cmd -> if (cmd.contains("device_config")) 255 else 0 },
        )

        assertFalse(ok)
        assertFalse(PermissionGrantHelper.isPhantomKillerDisabled)
        assertTrue(infoLogs.none { it.contains("Phantom process killer disabled") })
        assertTrue(warnLogs.any { it.contains("failed (255)") })
    }

    @Test
    fun grantBackgroundUnrestricted_batchesCommandsIntoSingleShellPlusCachedPhantomKiller() {
        val commands = mutableListOf<String>()
        PermissionGrantHelper.sdkInt = { Build.VERSION_CODES.UPSIDE_DOWN_CAKE }
        mockkObject(RemoteUtils, AppOpsHelper)
        try {
            every { AppOpsHelper.set(any(), any(), any(), any()) } returns true
            every { RemoteUtils.shellExec(any(), any()) } answers {
                commands += firstArg<String>()
                0
            }

            assertTrue(PermissionGrantHelper.grantBackgroundUnrestricted(pkg, uid))
            assertEquals(2, commands.size)
            assertTrue(commands[0].contains("am set-standby-bucket $pkg active"))
            assertTrue(commands[0].contains("am set-inactive $pkg false"))
            assertTrue(commands[0].contains("am set-bg-restriction-level $pkg unrestricted"))
            assertTrue(commands[1].contains("max_phantom_processes"))

            // 第二次不再重复跑 phantom killer 命令
            commands.clear()
            assertTrue(PermissionGrantHelper.grantBackgroundUnrestricted(pkg, uid))
            assertEquals(1, commands.size)
        } finally {
            unmockkObject(RemoteUtils, AppOpsHelper)
        }
    }

    @Test
    fun disablePhantomProcessKiller_retriesAfterNonZeroExitAndCachesOnSuccess() {
        var attempt = 0
        val exits = listOf(1, -1, 0)
        val exec: (String) -> Int = { exits[attempt++] }

        assertFalse(PermissionGrantHelper.disablePhantomProcessKiller(Build.VERSION_CODES.S, exec))
        assertFalse(PermissionGrantHelper.isPhantomKillerDisabled)

        assertFalse(PermissionGrantHelper.disablePhantomProcessKiller(Build.VERSION_CODES.S, exec))
        assertFalse(PermissionGrantHelper.isPhantomKillerDisabled)

        assertTrue(PermissionGrantHelper.disablePhantomProcessKiller(Build.VERSION_CODES.S, exec))
        assertTrue(PermissionGrantHelper.isPhantomKillerDisabled)

        // 成功后幂等命中缓存，不再触发 shell
        assertTrue(
            PermissionGrantHelper.disablePhantomProcessKiller(Build.VERSION_CODES.S) {
                throw AssertionError("should stay cached")
            },
        )
    }

    @Test
    fun disablePhantomProcessKiller_skipsShellBelowAndroid12() {
        assertTrue(
            PermissionGrantHelper.disablePhantomProcessKiller(Build.VERSION_CODES.R) {
                throw AssertionError("must not exec below API 31")
            },
        )
    }

    @Test
    fun grantAccessibilityService_matchesShorthandEntryAndPreservesConcurrentChangesDuringRebind() {
        val fullId = "com.aliothmoon.maafw/com.aliothmoon.maafw.service.AccessibilityHelperService"
        val shortId = "com.aliothmoon.maafw/.service.AccessibilityHelperService"
        val otherExisting = "com.example.existing/.Svc"
        val concurrentlyAdded = "com.example.concurrent/.Svc"

        assertEquals(fullId, PermissionGrantHelper.canonicalAccessibilityServiceId(shortId))
        assertEquals(fullId, PermissionGrantHelper.canonicalAccessibilityServiceId(fullId))

        var storedServices = "$otherExisting:$shortId"
        var storedEnabled = 1
        val writes = mutableListOf<String>()

        val ok = PermissionGrantHelper.grantAccessibilityService(
            serviceId = fullId,
            readEnabledServices = { storedServices },
            writeEnabledServices = { value ->
                writes += value
                storedServices = value
                true
            },
            readAccessibilityEnabled = { storedEnabled },
            writeAccessibilityEnabled = { value ->
                storedEnabled = value
                true
            },
            sleepMs = {
                // 模拟 150ms 等待窗口期间系统/用户并发新增另一个无障碍服务
                storedServices = if (storedServices.isEmpty()) concurrentlyAdded else "$storedServices:$concurrentlyAdded"
            },
        )

        assertTrue(ok)
        // 识别到简写等价项并先移除，等待后重读保留 concurrentlyAdded，再合入单一全名条目（绝不留简写+全名双份）
        assertEquals(
            listOf(otherExisting, "$otherExisting:$concurrentlyAdded:$fullId"),
            writes,
        )
        assertEquals("$otherExisting:$concurrentlyAdded:$fullId", storedServices)
    }

    @Test
    fun grantRestrictedSettingsPermission_android13Plus_binderFails_fallsBackToAppopsShell() {
        val commands = mutableListOf<String>()
        val ok = PermissionGrantHelper.grantRestrictedSettingsPermission(
            packageName = pkg,
            uid = uid,
            sdkInt = Build.VERSION_CODES.TIRAMISU,
            allowBinderOp = { _, _ -> false },
            shellExec = { cmd ->
                commands += cmd
                0
            },
        )
        assertTrue(ok)
        assertEquals(
            listOf(
                "appops set --uid $pkg ACCESS_RESTRICTED_SETTINGS allow",
                "appops set $pkg ACCESS_RESTRICTED_SETTINGS allow",
            ),
            commands,
        )
    }

    @Test
    fun grantAccessibilityServiceViaShell_handlesNullInitialValueAndEnablesService() {
        val serviceId = "io.github.huanxin886.petitmeow/com.aliothmoon.maafw.service.AccessibilityHelperService"
        var storedServices = "null"
        var storedEnabled = "null"
        val writes = mutableListOf<String>()

        val ok = PermissionGrantHelper.grantAccessibilityServiceViaShell(
            serviceId = serviceId,
            userId = 0,
            shellExec = { cmd ->
                writes += cmd
                when {
                    cmd.startsWith("settings put secure enabled_accessibility_services ") -> {
                        storedServices = cmd.substringAfter("enabled_accessibility_services ").trim().trim('\'')
                        0
                    }
                    cmd.startsWith("settings put secure accessibility_enabled ") -> {
                        storedEnabled = cmd.substringAfter("accessibility_enabled ").trim()
                        0
                    }
                    else -> 1
                }
            },
            shellExecOutput = { cmd ->
                when {
                    cmd.contains("enabled_accessibility_services") -> RemoteUtils.ShellExecResult(0, "$storedServices\n")
                    cmd.contains("accessibility_enabled") -> RemoteUtils.ShellExecResult(0, "$storedEnabled\n")
                    else -> RemoteUtils.ShellExecResult(1, "")
                }
            },
            sleepMs = {},
        )

        assertTrue(ok)
        assertEquals(serviceId, storedServices)
        assertEquals("1", storedEnabled)
        assertEquals(
            listOf(
                "settings put secure enabled_accessibility_services '$serviceId'",
                "settings put secure accessibility_enabled 1",
            ),
            writes,
        )
    }

    @Test
    fun grantAccessibilityServiceViaShell_rejectsUnsafeServiceId() {
        val commands = mutableListOf<String>()
        val ok = PermissionGrantHelper.grantAccessibilityServiceViaShell(
            serviceId = "com.example/.Svc; rm -rf /",
            shellExec = { cmd ->
                commands += cmd
                0
            },
            shellExecOutput = { RemoteUtils.ShellExecResult(0, "null") },
            sleepMs = {},
        )
        assertFalse(ok)
        assertTrue("非法组件名不得拼入 settings shell 命令", commands.isEmpty())
    }

    @Test
    fun grantBackgroundUnrestricted_encodesCommandFailuresAsBitmaskAndDecodesFailedSteps() {
        val capturedCmds = mutableListOf<String>()
        val warnLogs = mutableListOf<String>()
        every { Ln.w(any()) } answers { warnLogs += firstArg<String>() }

        // API 34+ 单次 shell 应包含 3 条 bitmask 命令，exitCode=4 精确解码为 set-bg-restriction-level
        val okBit4 = PermissionGrantHelper.grantBackgroundUnrestricted(
            packageName = pkg,
            uid = uid,
            sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
            allowBgOps = { _, _ -> true },
            shellExec = { cmd ->
                capturedCmds += cmd
                4
            },
            disablePhantom = { true },
        )
        assertFalse(okBit4)
        assertEquals(1, capturedCmds.size)
        assertTrue(capturedCmds[0].contains("am set-standby-bucket $pkg active || rc=\$((rc|1))"))
        assertTrue(capturedCmds[0].contains("am set-inactive $pkg false || rc=\$((rc|2))"))
        assertTrue(capturedCmds[0].contains("am set-bg-restriction-level $pkg unrestricted || rc=\$((rc|4))"))
        assertTrue(
            "expected decoded bit 4 failedSteps, got $warnLogs",
            warnLogs.any { it.contains("exitCode=4, failedSteps=[set-bg-restriction-level]") },
        )

        // 组合掩码 exitCode=5 -> set-standby-bucket + set-bg-restriction-level
        warnLogs.clear()
        assertFalse(
            PermissionGrantHelper.grantBackgroundUnrestricted(
                packageName = pkg,
                uid = uid,
                sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
                allowBgOps = { _, _ -> true },
                shellExec = { 5 },
                disablePhantom = { true },
            ),
        )
        assertTrue(
            "expected decoded bit 5 failedSteps, got $warnLogs",
            warnLogs.any { it.contains("exitCode=5, failedSteps=[set-standby-bucket, set-bg-restriction-level]") },
        )

        // 非 1..7 的其他退出码（如 127）保留原始 exitCode，不附带误解码步骤
        warnLogs.clear()
        assertFalse(
            PermissionGrantHelper.grantBackgroundUnrestricted(
                packageName = pkg,
                uid = uid,
                sdkInt = Build.VERSION_CODES.UPSIDE_DOWN_CAKE,
                allowBgOps = { _, _ -> true },
                shellExec = { 127 },
                disablePhantom = { true },
            ),
        )
        assertTrue(warnLogs.any { it.contains("exitCode=127") && !it.contains("failedSteps=") })

        // API < 34 不拼接 set-bg-restriction-level
        capturedCmds.clear()
        assertTrue(
            PermissionGrantHelper.grantBackgroundUnrestricted(
                packageName = pkg,
                uid = uid,
                sdkInt = Build.VERSION_CODES.TIRAMISU,
                allowBgOps = { _, _ -> true },
                shellExec = { cmd ->
                    capturedCmds += cmd
                    0
                },
                disablePhantom = { true },
            ),
        )
        assertEquals(1, capturedCmds.size)
        assertFalse(capturedCmds[0].contains("set-bg-restriction-level"))

        // 全面验证纯解码函数边界
        assertEquals(emptyList<String>(), PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(0))
        assertEquals(listOf("set-standby-bucket"), PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(1))
        assertEquals(listOf("set-inactive"), PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(2))
        assertEquals(
            listOf("set-standby-bucket", "set-inactive"),
            PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(3),
        )
        assertEquals(
            listOf("set-standby-bucket", "set-inactive", "set-bg-restriction-level"),
            PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(7),
        )
        assertEquals(emptyList<String>(), PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(8))
        assertEquals(emptyList<String>(), PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(127))
        assertEquals(emptyList<String>(), PermissionGrantHelper.decodeBackgroundUnrestrictedFailedSteps(-1))
    }
}
