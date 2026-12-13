package com.aliothmoon.maafw.privileged

import android.content.Context
import android.content.pm.ApplicationInfo
import android.os.Build
import android.provider.Settings
import com.aliothmoon.maafw.RemoteService
import com.aliothmoon.maafw.TestSources
import com.aliothmoon.maafw.constant.PrivilegedGrant
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.settings.AppSettingsManager
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.cancel
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.runBlocking
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Test
import java.util.concurrent.atomic.AtomicBoolean

/** 验证存储快捷授权三道防线：Manifest 属性、特权优先代授与 XXPermissions 异常兜底。 */
class SystemPermissionQuickGrantTest {

    @Test
    fun manifestDeclaresRequestLegacyExternalStorageTrue() {
        val manifest = TestSources.resolve("src/main/AndroidManifest.xml").readText()
        assertTrue(
            "AndroidManifest.xml <application> 必须声明 android:requestLegacyExternalStorage=\"true\" 防止 XXPermissions 崩溃",
            manifest.contains("""android:requestLegacyExternalStorage="true""""),
        )
    }

    @Test
    fun requestWithFallback_catchesXxPermissionsExceptionAndLaunchesFallbackWithoutCrash() = runBlocking {
        var fallbackCalls = 0

        val granted = SystemPermissionRequester.requestWithFallback(
            isAlreadyGranted = { false },
            invokePrimary = {
                throw IllegalStateException(
                    """Please register the android:requestLegacyExternalStorage="true" attribute""",
                )
            },
            launchFallback = {
                fallbackCalls++
                false
            },
        )

        assertFalse(granted)
        assertEquals(1, fallbackCalls)
    }

    @Test
    fun requestWithFallback_shortCircuitsWhenAlreadyGrantedAndSkipsFallbackOnNormalResult() = runBlocking {
        var primaryCalls = 0
        var fallbackCalls = 0

        assertTrue(
            SystemPermissionRequester.requestWithFallback(
                isAlreadyGranted = { true },
                invokePrimary = {
                    primaryCalls++
                    false
                },
                launchFallback = {
                    fallbackCalls++
                    false
                },
            ),
        )
        assertEquals(0, primaryCalls)
        assertEquals(0, fallbackCalls)

        assertTrue(
            SystemPermissionRequester.requestWithFallback(
                isAlreadyGranted = { false },
                invokePrimary = {
                    primaryCalls++
                    true
                },
                launchFallback = {
                    fallbackCalls++
                    false
                },
            ),
        )
        assertEquals(1, primaryCalls)
        assertEquals(0, fallbackCalls)
    }

    @Test
    fun storageFallbackSpecsAndChainDegradeSafelyToAppDetailsSettings() {
        val pkg = "io.github.huanxin886.petitmeow"
        val specsApi36 = SystemPermissionRequester.buildFallbackSettingsSpecs(
            permission = SystemPermission.Storage,
            packageName = pkg,
            sdkInt = 36,
        )
        assertEquals(
            listOf(
                FallbackSettingsSpec(
                    action = Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                    dataUri = "package:$pkg",
                ),
                FallbackSettingsSpec(
                    action = Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION,
                ),
                FallbackSettingsSpec(
                    action = Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                    dataUri = "package:$pkg",
                ),
            ),
            specsApi36,
        )

        val specsApi29 = SystemPermissionRequester.buildFallbackSettingsSpecs(
            permission = SystemPermission.Storage,
            packageName = pkg,
            sdkInt = Build.VERSION_CODES.Q,
        )
        assertEquals(
            listOf(
                FallbackSettingsSpec(
                    action = Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                    dataUri = "package:$pkg",
                ),
            ),
            specsApi29,
        )

        // 前两跳抛异常时必须顺延至第三跳（应用详情页）且不崩溃
        val tried = mutableListOf<String>()
        val launched = SystemPermissionRequester.launchFirstSupportedFallback(specsApi36) { spec ->
            tried += spec.action
            if (spec.action != Settings.ACTION_APPLICATION_DETAILS_SETTINGS) {
                throw RuntimeException("ActivityNotFound")
            }
        }
        assertTrue(launched)
        assertEquals(
            listOf(
                Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION,
                Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
            ),
            tried,
        )

        // 全部兜底页都不可用时安全返回 false 不崩溃
        val allFailed = SystemPermissionRequester.launchFirstSupportedFallback(specsApi36) {
            throw RuntimeException("No settings activity")
        }
        assertFalse(allFailed)
    }

    @Test
    fun otherPermissionsBuildExpectedFallbackSettingsChains() {
        val pkg = "io.github.huanxin886.petitmeow"
        assertEquals(
            listOf(Settings.ACTION_APP_NOTIFICATION_SETTINGS, Settings.ACTION_APPLICATION_DETAILS_SETTINGS),
            SystemPermissionRequester.buildFallbackSettingsSpecs(SystemPermission.Notification, pkg, 36).map { it.action },
        )
        assertEquals(
            listOf(
                Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
                Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS,
                Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
            ),
            SystemPermissionRequester.buildFallbackSettingsSpecs(SystemPermission.BatteryWhitelist, pkg, 36).map { it.action },
        )
        assertEquals(
            listOf(Settings.ACTION_MANAGE_OVERLAY_PERMISSION, Settings.ACTION_APPLICATION_DETAILS_SETTINGS),
            SystemPermissionRequester.buildFallbackSettingsSpecs(SystemPermission.Overlay, pkg, 36).map { it.action },
        )
        assertEquals(
            listOf(Settings.ACTION_ACCESSIBILITY_SETTINGS, Settings.ACTION_APPLICATION_DETAILS_SETTINGS),
            SystemPermissionRequester.buildFallbackSettingsSpecs(SystemPermission.Accessibility, pkg, 36).map { it.action },
        )
    }

    @Test
    fun quickGrant_prefersReadyPrivilegedServiceAndFallsBackWhenUnavailableOrIneffective() = runBlocking {
        val pkg = "io.github.huanxin886.petitmeow"
        val uid = 10_345
        val storageGranted = AtomicBoolean(false)
        val appInfo = ApplicationInfo().apply { this.uid = uid }
        val appContext = mockk<Context>(relaxed = true).apply {
            every { applicationContext } returns this
            every { packageName } returns pkg
            every { applicationInfo } returns appInfo
        }
        val appSettings = mockk<AppSettingsManager>(relaxed = true)
        val fakeAccessPort = FakeRemoteAccessPort(
            RemoteAccessState(
                configuredBackend = RemoteBackend.SHIZUKU,
                shizukuAvailable = true,
                shizukuGranted = true,
            ),
        )
        var currentService: RemoteService? = null
        val serviceStateFlow = MutableStateFlow(PrivilegedServiceState.Disconnected)
        val fakeServicePort = mockk<PrivilegedServicePort>(relaxed = true).apply {
            every { serviceState } returns serviceStateFlow.asStateFlow()
            every { serviceOrNull() } answers { currentService }
        }
        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        val manager = PermissionManager(
            context = appContext,
            appSettings = appSettings,
            servicePort = fakeServicePort,
            accessPort = fakeAccessPort,
            coroutineScope = scope,
            observeProcessLifecycle = false,
            clockMs = { 0L },
            readSystemPermissionsFn = { SystemPermissionState(storage = storageGranted.get()) },
            abiBlockedFn = { false },
        )
        try {
            // 1. 特权未就绪 -> 返回 false，交由系统权限页兜底
            assertFalse(manager.quickGrant(SystemPermission.Storage))

            // 2. 特权就绪但回报成功却未真生效 -> 返回 false，避免静默卡死
            currentService = mockk<RemoteService>(relaxed = true).apply {
                every { grantPermissions(pkg, uid, PrivilegedGrant.STORAGE) } returns PrivilegedGrant.STORAGE
            }
            assertFalse(manager.quickGrant(SystemPermission.Storage))

            // 3. 特权就绪且系统权限实测已生效 -> 返回 true，静默完成不跳系统页
            currentService = mockk<RemoteService>(relaxed = true).apply {
                every { grantPermissions(pkg, uid, PrivilegedGrant.STORAGE) } answers {
                    storageGranted.set(true)
                    PrivilegedGrant.STORAGE
                }
            }
            assertTrue(manager.quickGrant(SystemPermission.Storage))
            assertTrue(manager.systemPermissions.value.storage)
        } finally {
            scope.cancel()
        }
    }
}
