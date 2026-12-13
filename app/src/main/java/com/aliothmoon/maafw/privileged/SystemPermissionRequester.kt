package com.aliothmoon.maafw.privileged

import android.app.Activity
import android.content.Context
import android.content.Intent
import android.net.Uri
import android.os.Build
import android.os.Environment
import android.provider.Settings
import com.aliothmoon.maafw.constant.PrivilegedGrant
import com.aliothmoon.maafw.service.AccessibilityHelperService
import com.hjq.permissions.XXPermissions
import com.hjq.permissions.permission.PermissionLists
import com.hjq.permissions.permission.base.IPermission
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.suspendCancellableCoroutine
import timber.log.Timber
import kotlin.coroutines.resume
import kotlin.coroutines.resumeWithException

/**
 * 首页权限卡展示的系统权限
 *
 * 特权进程上线即代授全集；这几项是特权进程没起来时给用户手点的兜底。
 * app 进程一死，特权进程的看门狗就自杀并释放虚拟屏——实测 MIUI 的
 * `ProcessManager: SwipeUpClean` 会按 Adj=905 直接 force-stop
 */
enum class SystemPermission(val grantBit: Int) {
    Notification(PrivilegedGrant.NOTIFICATION),
    BatteryWhitelist(PrivilegedGrant.BATTERY),
    Overlay(PrivilegedGrant.OVERLAY),
    Storage(PrivilegedGrant.STORAGE),
    Accessibility(PrivilegedGrant.ACCESSIBILITY),
}

/** 原生系统设置页兜底描述（纯数据，便于 JVM 单测校验降级顺序而不依赖 Android Intent 实现）。 */
internal data class FallbackSettingsSpec(
    val action: String,
    val dataUri: String? = null,
    val extraAppPackage: String? = null,
)

/**
 * 无状态的权限探测与请求，与 [ShizukuInstallHelper] 同一路子：需要 Activity 的动作由 Route 层执行
 *
 * 优先走 XXPermissions（MIUI 电池白名单判定与跳转更稳）；
 * 若 XXPermissions 在 Android 16 / 定制 ROM 上因校验或系统页缺失抛异常，则捕获并逐级回退至原生系统设置页，确保永不闪退。
 */
object SystemPermissionRequester {

    fun isGranted(context: Context, permission: SystemPermission): Boolean = runCatching {
        XXPermissions.isGrantedPermission(context, permission.toPlatform())
    }.onFailure {
        Timber.w(it, "Failed to read permission state via XXPermissions: %s", permission)
    }.getOrElse {
        if (permission == SystemPermission.Storage && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            runCatching { Environment.isExternalStorageManager() }.getOrDefault(false)
        } else {
            false
        }
    }

    suspend fun request(activity: Activity, permission: SystemPermission): Boolean =
        requestWithFallback(
            isAlreadyGranted = { isGranted(activity, permission) },
            invokePrimary = { requestViaXxPermissions(activity, permission) },
            launchFallback = {
                openFallbackSettings(activity, permission)
                isGranted(activity, permission)
            },
        )

    private suspend fun requestViaXxPermissions(activity: Activity, permission: SystemPermission): Boolean =
        suspendCancellableCoroutine { cont ->
            val call = runCatching {
                XXPermissions.with(activity)
                    .permission(permission.toPlatform())
                    .request { granted, _ ->
                        if (cont.isActive) {
                            cont.resume(granted.isNotEmpty())
                        }
                    }
            }
            call.onFailure { err ->
                if (cont.isActive) {
                    cont.resumeWithException(err)
                }
            }
        }

    internal suspend fun requestWithFallback(
        isAlreadyGranted: () -> Boolean,
        invokePrimary: suspend () -> Boolean,
        launchFallback: () -> Boolean,
    ): Boolean {
        if (isAlreadyGranted()) return true
        return try {
            invokePrimary()
        } catch (e: CancellationException) {
            throw e
        } catch (t: Throwable) {
            Timber.w(t, "Primary system permission request failed; falling back to system settings")
            runCatching { launchFallback() }
                .onFailure { Timber.w(it, "Fallback system settings launch failed") }
                .getOrDefault(false)
        }
    }

    internal fun openFallbackSettings(
        activity: Activity,
        permission: SystemPermission,
        sdkInt: Int = Build.VERSION.SDK_INT,
    ): Boolean {
        val specs = buildFallbackSettingsSpecs(permission, activity.packageName, sdkInt)
        return launchFirstSupportedFallback(specs) { spec ->
            val intent = Intent(spec.action).apply {
                if (spec.dataUri != null) {
                    data = Uri.parse(spec.dataUri)
                }
                if (spec.extraAppPackage != null) {
                    putExtra(Settings.EXTRA_APP_PACKAGE, spec.extraAppPackage)
                }
            }
            activity.startActivity(intent)
        }
    }

    internal fun launchFirstSupportedFallback(
        specs: List<FallbackSettingsSpec>,
        starter: (FallbackSettingsSpec) -> Unit,
    ): Boolean {
        for (spec in specs) {
            val launched = runCatching {
                starter(spec)
                true
            }.onFailure {
                Timber.w(it, "Fallback settings intent failed: action=%s", spec.action)
            }.getOrDefault(false)
            if (launched) return true
        }
        return false
    }

    internal fun buildFallbackSettingsSpecs(
        permission: SystemPermission,
        packageName: String,
        sdkInt: Int,
    ): List<FallbackSettingsSpec> {
        val packageUri = "package:$packageName"
        val appDetails = FallbackSettingsSpec(
            action = Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
            dataUri = packageUri,
        )
        return when (permission) {
            SystemPermission.Storage -> if (sdkInt >= Build.VERSION_CODES.R) {
                listOf(
                    FallbackSettingsSpec(
                        action = Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION,
                        dataUri = packageUri,
                    ),
                    FallbackSettingsSpec(
                        action = Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION,
                    ),
                    appDetails,
                )
            } else {
                listOf(appDetails)
            }

            SystemPermission.Notification -> if (sdkInt >= Build.VERSION_CODES.O) {
                listOf(
                    FallbackSettingsSpec(
                        action = Settings.ACTION_APP_NOTIFICATION_SETTINGS,
                        extraAppPackage = packageName,
                    ),
                    appDetails,
                )
            } else {
                listOf(appDetails)
            }

            SystemPermission.BatteryWhitelist -> listOf(
                FallbackSettingsSpec(
                    action = Settings.ACTION_REQUEST_IGNORE_BATTERY_OPTIMIZATIONS,
                    dataUri = packageUri,
                ),
                FallbackSettingsSpec(
                    action = Settings.ACTION_IGNORE_BATTERY_OPTIMIZATION_SETTINGS,
                ),
                appDetails,
            )

            SystemPermission.Overlay -> listOf(
                FallbackSettingsSpec(
                    action = Settings.ACTION_MANAGE_OVERLAY_PERMISSION,
                    dataUri = packageUri,
                ),
                appDetails,
            )

            SystemPermission.Accessibility -> listOf(
                FallbackSettingsSpec(action = Settings.ACTION_ACCESSIBILITY_SETTINGS),
                appDetails,
            )
        }
    }

    private fun SystemPermission.toPlatform(): IPermission = when (this) {
        SystemPermission.Notification -> PermissionLists.getPostNotificationsPermission()
        SystemPermission.BatteryWhitelist ->
            PermissionLists.getRequestIgnoreBatteryOptimizationsPermission()
        SystemPermission.Overlay -> PermissionLists.getSystemAlertWindowPermission()
        SystemPermission.Storage -> PermissionLists.getManageExternalStoragePermission()
        SystemPermission.Accessibility ->
            PermissionLists.getBindAccessibilityServicePermission(AccessibilityHelperService::class.java)
    }
}
