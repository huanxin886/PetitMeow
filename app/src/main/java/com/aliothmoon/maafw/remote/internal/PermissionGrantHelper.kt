package com.aliothmoon.maafw.remote.internal

import android.app.AppOpsManager
import android.content.pm.PackageManager
import android.os.Build
import android.provider.Settings
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.util.userIdOf

object PermissionGrantHelper {
    private const val TAG = "PermissionGrantHelper"
    private const val MANAGE_STORAGE_OP_NAME = "MANAGE_EXTERNAL_STORAGE"
    private const val RESTRICTED_SETTINGS_OP_NAME = "ACCESS_RESTRICTED_SETTINGS"
    private const val WRITE_SECURE_SETTINGS_PERMISSION = "android.permission.WRITE_SECURE_SETTINGS"
    /** 已列在 ENABLED_ACCESSIBILITY_SERVICES 但服务未绑定时，先移除再写回的触发重绑间隔 */
    private const val ACCESSIBILITY_REBIND_DELAY_MS = 150L
    private val accessibilityGrantLock = Any()
    private val PACKAGE_NAME_REGEX = Regex("^[A-Za-z0-9_]+(\\.[A-Za-z0-9_]+)+$")
    private val COMPONENT_ID_REGEX = Regex("^[A-Za-z0-9_.]+/[A-Za-z0-9_.$]+$")
    private val APPOPS_ALLOW_REGEX =
        Regex("""(?im)(?:^|:\s*)MANAGE_EXTERNAL_STORAGE\s*:\s*allow\b""")


    /**
     * Android 13+ 侧载应用默认被「受限设置」拦截，导致无障碍服务无法静默绑定或反复触发系统弹窗；
     * 优先走 binder AppOps，受限时回退 `appops set`（兼容 `--uid` 与包级命令）。
     */
    fun grantRestrictedSettingsPermission(packageName: String, uid: Int): Boolean =
        grantRestrictedSettingsPermission(
            packageName = packageName,
            uid = uid,
            sdkInt = Build.VERSION.SDK_INT,
            allowBinderOp = { pkg, targetUid -> allow(pkg, targetUid, AppOps.ACCESS_RESTRICTED_SETTINGS) },
            shellExec = RemoteUtils::shellExec,
        )

    internal fun grantRestrictedSettingsPermission(
        packageName: String,
        uid: Int,
        sdkInt: Int,
        allowBinderOp: (String, Int) -> Boolean,
        shellExec: (String) -> Int,
    ): Boolean {
        if (sdkInt < Build.VERSION_CODES.TIRAMISU) return true
        if (allowBinderOp(packageName, uid)) {
            Ln.i("$TAG: Restricted settings allowed via binder AppOps for $packageName")
            return true
        }
        if (!isSafePackageName(packageName)) {
            Ln.w("$TAG: Rejecting unsafe packageName for restricted settings: $packageName")
            return false
        }
        val userId = userIdOf(uid)
        val userFlag = if (userId > 0) "--user $userId " else ""
        val uidRc = runCatching {
            shellExec("appops set ${userFlag}--uid $packageName $RESTRICTED_SETTINGS_OP_NAME allow")
        }.getOrDefault(-1)
        val pkgRc = runCatching {
            shellExec("appops set ${userFlag}$packageName $RESTRICTED_SETTINGS_OP_NAME allow")
        }.getOrDefault(-1)
        val ok = uidRc == 0 || pkgRc == 0
        if (ok) {
            Ln.i("$TAG: Restricted settings allowed via appops shell for $packageName")
        } else {
            Ln.w("$TAG: Failed to allow restricted settings for $packageName (uidRc=$uidRc, pkgRc=$pkgRc)")
        }
        return ok
    }

    fun grantAccessibilityService(
        serviceId: String,
        packageName: String? = null,
        uid: Int = -1,
    ): Boolean {
        val trimmed = serviceId.trim()
        if (trimmed.isEmpty()) {
            return false
        }
        // 先放行 Android 13+ 受限设置并尽量补授 WRITE_SECURE_SETTINGS，避免系统拒绑或反复弹受限提示
        if (!packageName.isNullOrBlank() && uid >= 0) {
            runCatching { grantRestrictedSettingsPermission(packageName, uid) }
                .onFailure { Ln.w("$TAG: grantRestrictedSettingsPermission failed: $it") }
            runCatching { grantRuntimePermission(packageName, WRITE_SECURE_SETTINGS_PERMISSION, uid) }
        }
        val contentResolverOk = try {
            val contentResolver = FakeContext.get().contentResolver
            grantAccessibilityService(
                serviceId = trimmed,
                readEnabledServices = {
                    Settings.Secure.getString(
                        contentResolver,
                        Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES,
                    ).orEmpty()
                },
                writeEnabledServices = { value ->
                    Settings.Secure.putString(
                        contentResolver,
                        Settings.Secure.ENABLED_ACCESSIBILITY_SERVICES,
                        value,
                    )
                },
                readAccessibilityEnabled = {
                    Settings.Secure.getInt(
                        contentResolver,
                        Settings.Secure.ACCESSIBILITY_ENABLED,
                        0,
                    )
                },
                writeAccessibilityEnabled = { value ->
                    Settings.Secure.putInt(
                        contentResolver,
                        Settings.Secure.ACCESSIBILITY_ENABLED,
                        value,
                    )
                },
                sleepMs = { delayMs -> Thread.sleep(delayMs) },
            )
        } catch (e: Exception) {
            Ln.w("$TAG: ContentResolver accessibility grant failed, falling back to settings shell: $e")
            false
        }
        if (contentResolverOk) return true

        val userId = if (uid >= 0) userIdOf(uid) else 0
        return grantAccessibilityServiceViaShell(
            serviceId = trimmed,
            userId = userId,
            shellExec = RemoteUtils::shellExec,
            shellExecOutput = RemoteUtils::shellExecOutput,
            sleepMs = { delayMs -> Thread.sleep(delayMs) },
        )
    }

    /**
     * `settings` 命令回退路径（纯 JVM 可测）：当 Android 15+/16+/17 或 Shizuku uid=2000 下
     * `FakeContext.contentResolver` 写入 `Settings.Secure` 受限时，直接通过特权 shell
     * 读写 `enabled_accessibility_services` 与 `accessibility_enabled`，实现零弹窗自授权。
     */
    internal fun grantAccessibilityServiceViaShell(
        serviceId: String,
        userId: Int = 0,
        shellExec: (String) -> Int,
        shellExecOutput: (String) -> RemoteUtils.ShellExecResult,
        sleepMs: (Long) -> Unit = { Thread.sleep(it) },
    ): Boolean {
        val trimmed = serviceId.trim()
        if (!COMPONENT_ID_REGEX.matches(trimmed)) {
            Ln.w("$TAG: Rejecting unsafe accessibility serviceId for shell fallback: $trimmed")
            return false
        }
        val userFlag = if (userId > 0) "--user $userId " else ""
        fun parseSettingsString(res: RemoteUtils.ShellExecResult): String {
            if (res.exitCode != 0) return ""
            val line = res.output.trim()
            return if (line.equals("null", ignoreCase = true)) "" else line
        }
        fun quoteSingle(raw: String): String = "'" + raw.replace("'", "'\"'\"'") + "'"
        return grantAccessibilityService(
            serviceId = trimmed,
            readEnabledServices = {
                parseSettingsString(shellExecOutput("settings get ${userFlag}secure enabled_accessibility_services"))
            },
            writeEnabledServices = { value ->
                // 校验合入后的每个条目都满足安全字符集，防止原有脏值注入 shell
                val safe = value.isEmpty() || parseEnabledAccessibilityServices(value).all { COMPONENT_ID_REGEX.matches(it) }
                if (!safe) {
                    Ln.w("$TAG: Rejecting unsafe enabled_accessibility_services payload for shell write")
                    false
                } else if (value.isEmpty()) {
                    shellExec("settings put ${userFlag}secure enabled_accessibility_services ''") == 0
                } else {
                    shellExec("settings put ${userFlag}secure enabled_accessibility_services ${quoteSingle(value)}") == 0
                }
            },
            readAccessibilityEnabled = {
                parseSettingsString(shellExecOutput("settings get ${userFlag}secure accessibility_enabled"))
                    .toIntOrNull() ?: 0
            },
            writeAccessibilityEnabled = { value ->
                shellExec("settings put ${userFlag}secure accessibility_enabled $value") == 0
            },
            sleepMs = sleepMs,
        )
    }

    /**
     * 启用或自愈重绑无障碍服务（纯 JVM 可测）：
     * - 严格按 `:` 分隔并按规范化全限定组件名等价匹配（兼容系统简写 `pkg/.sub.Service` 与全名 `pkg/pkg.sub.Service`），
     *   并核对 `ACCESSIBILITY_ENABLED == 1`；
     * - 若目标组件已在列表中，先移除所有等价项、等待后**重新读取最新列表**再合入目标组件并置 `ACCESSIBILITY_ENABLED = 1`，
     *   避免并发覆盖其他无障碍服务或写入重复条目；
     * - 写后读回双重核验，写失败或未生效如实返回 `false`。
     */
    internal fun grantAccessibilityService(
        serviceId: String,
        readEnabledServices: () -> String,
        writeEnabledServices: (String) -> Boolean,
        readAccessibilityEnabled: () -> Int,
        writeAccessibilityEnabled: (Int) -> Boolean,
        sleepMs: (Long) -> Unit = { Thread.sleep(it) },
    ): Boolean {
        return synchronized(accessibilityGrantLock) {
            val trimmed = serviceId.trim()
            if (trimmed.isEmpty()) return@synchronized false

            val existingEntries = parseEnabledAccessibilityServices(readEnabledServices())
            val alreadyListed = existingEntries.any { isSameAccessibilityService(it, trimmed) }
            val wasEnabled = readAccessibilityEnabled() == 1

            val writeOk = if (alreadyListed) {
                val withoutTarget = existingEntries
                    .filterNot { isSameAccessibilityService(it, trimmed) }
                    .joinToString(":")
                val removedOk = writeEnabledServices(withoutTarget)
                if (ACCESSIBILITY_REBIND_DELAY_MS > 0L) {
                    sleepMs(ACCESSIBILITY_REBIND_DELAY_MS)
                }
                // 等待后重读最新系统配置再合入，防止覆盖等待窗口内其他无障碍服务的并发变更
                val latestEntries = parseEnabledAccessibilityServices(readEnabledServices())
                    .filterNot { isSameAccessibilityService(it, trimmed) }
                val restored = (latestEntries + trimmed).joinToString(":")
                val readdedOk = writeEnabledServices(restored)
                val enabledOk = writeAccessibilityEnabled(1)
                removedOk && readdedOk && enabledOk
            } else {
                val newServices = (existingEntries + trimmed).joinToString(":")
                val addedOk = writeEnabledServices(newServices)
                val enabledOk = writeAccessibilityEnabled(1)
                addedOk && enabledOk
            }

            val verifiedListed = parseEnabledAccessibilityServices(readEnabledServices())
                .any { isSameAccessibilityService(it, trimmed) }
            val verifiedEnabled = readAccessibilityEnabled() == 1
            val ok = writeOk && verifiedListed && verifiedEnabled
            if (ok) {
                if (alreadyListed) {
                    Ln.i("$TAG: Accessibility service rebind triggered: $trimmed (wasEnabled=$wasEnabled)")
                } else {
                    Ln.i("$TAG: Accessibility service enabled: $trimmed")
                }
            } else {
                Ln.w(
                    "$TAG: Accessibility service enable/rebind failed: $trimmed " +
                        "(alreadyListed=$alreadyListed, wasEnabled=$wasEnabled, writeOk=$writeOk, " +
                        "verifiedListed=$verifiedListed, verifiedEnabled=$verifiedEnabled)",
                )
            }
            ok
        }
    }

    /** 将 `pkg/.sub.Cls` 简写与 `pkg/pkg.sub.Cls` 全名统一规范化为全限定组件名。 */
    internal fun canonicalAccessibilityServiceId(entry: String): String {
        val trimmed = entry.trim()
        val slash = trimmed.indexOf('/')
        if (slash <= 0 || slash == trimmed.lastIndex) return trimmed
        val pkg = trimmed.substring(0, slash)
        val cls = trimmed.substring(slash + 1)
        val fullCls = if (cls.startsWith('.')) "$pkg$cls" else cls
        return "$pkg/$fullCls"
    }

    private fun isSameAccessibilityService(a: String, b: String): Boolean =
        canonicalAccessibilityServiceId(a) == canonicalAccessibilityServiceId(b)

    private fun parseEnabledAccessibilityServices(raw: String): List<String> =
        raw.split(':').map { it.trim() }.filter { it.isNotEmpty() }


    fun grantFloatingWindowPermission(packageName: String, uid: Int): Boolean =
        allow(packageName, uid, AppOps.SYSTEM_ALERT_WINDOW)


    fun grantNotificationPermission(packageName: String, uid: Int): Boolean {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.TIRAMISU) {
            return allow(packageName, uid, AppOps.POST_NOTIFICATION)
        }
        // 13+ 通知只认运行时权限，op 由系统按权限同步
        return grantRuntimePermission(packageName, "android.permission.POST_NOTIFICATIONS", uid)
    }

    /** 授完读回，userId 由 uid 推出 */
    private fun grantRuntimePermission(packageName: String, permission: String, uid: Int): Boolean {
        val userId = userIdOf(uid)
        return runCatching {
            RemoteUtils.packageManager.grantRuntimePermission(packageName, permission, userId)
            RemoteUtils.packageManager.checkPermission(permission, packageName, userId) ==
                    PackageManager.PERMISSION_GRANTED
        }.onFailure { Ln.w("$TAG: grant $permission failed for $packageName: $it") }
            .getOrDefault(false)
    }


    fun grantBatteryOptimizationExemption(packageName: String): Boolean {
        return try {
            RemoteUtils.deviceIdleController.addPowerSaveWhitelistApp(packageName)
            Ln.i("$TAG: Battery optimization exemption granted for $packageName")
            true
        } catch (e: Exception) {
            Ln.e("$TAG: Failed to grant battery optimization exemption: $e")
            false
        }
    }


    fun grantBackgroundUnrestricted(packageName: String, uid: Int): Boolean =
        grantBackgroundUnrestricted(
            packageName = packageName,
            uid = uid,
            sdkInt = Build.VERSION.SDK_INT,
            allowBgOps = { pkg, targetUid ->
                allow(pkg, targetUid, AppOps.RUN_IN_BACKGROUND, AppOps.RUN_ANY_IN_BACKGROUND)
            },
            shellExec = RemoteUtils::shellExec,
            disablePhantom = ::disablePhantomProcessKiller,
        )

    /**
     * 放开后台运行限制（纯 JVM 可测）：
     * 严格校验每条 `am` shell 命令退出码，任意退出码非 0 或 AppOps 未放行时不再输出假成功日志，
     * 并如实返回 `false` 暴露受限权限（如 uid=2000 缺 `set-bg-restriction-level`）。
     */
    internal fun grantBackgroundUnrestricted(
        packageName: String,
        uid: Int,
        sdkInt: Int,
        allowBgOps: (String, Int) -> Boolean,
        shellExec: (String) -> Int,
        disablePhantom: () -> Boolean,
    ): Boolean {
        if (!isSafePackageName(packageName)) {
            Ln.w("$TAG: Rejecting unsafe packageName for grantBackgroundUnrestricted: $packageName")
            return false
        }
        val opsAllowed = allowBgOps(packageName, uid)
        return try {
            val failedCommands = mutableListOf<String>()
            fun runChecked(label: String, command: String) {
                val exitCode = shellExec(command)
                if (exitCode != 0) {
                    failedCommands += "$label(exit=$exitCode)"
                }
            }
            runChecked("set-standby-bucket", "am set-standby-bucket $packageName active")
            runChecked("set-inactive", "am set-inactive $packageName false")

            // set-bg-restriction-level 仅 Android 14+ 可用
            if (sdkInt >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
                runChecked("set-bg-restriction-level", "am set-bg-restriction-level $packageName unrestricted")
            }

            val phantomOk = disablePhantom()
            val shellAllOk = failedCommands.isEmpty()
            val granted = opsAllowed && shellAllOk
            if (granted && phantomOk) {
                Ln.i("$TAG: Background unrestricted for $packageName")
            } else {
                Ln.w(
                    "$TAG: Background unrestricted incomplete for $packageName: " +
                        "opsAllowed=$opsAllowed, phantomOk=$phantomOk, failedShell=$failedCommands",
                )
            }
            granted
        } catch (e: Exception) {
            Ln.e("$TAG: Failed to grant background unrestricted: $e")
            false
        }
    }

    /** specialUse FGS 的 appop 可能被 ROM 或管控工具拒绝，任务 FGS 会因此起不来 */
    fun grantForegroundServiceSpecialUse(packageName: String, uid: Int) {
        allow(packageName, uid, AppOps.FOREGROUND_SERVICE_SPECIAL_USE)
    }

    fun grantScheduleOps(packageName: String, uid: Int) {
        allow(packageName, uid, *AppOps.SCHEDULE)
    }

    /** 本机没有的 op 跳过，不算失败 */
    private fun allow(packageName: String, uid: Int, vararg ops: AppOp): Boolean =
        ops.filter { it.code != null }
            .map { AppOpsHelper.set(it, packageName, uid, AppOpsManager.MODE_ALLOWED) }
            .all { it }

    /**
     * 禁用 Android 12+ 的 Phantom Process Killer
     */
    fun disablePhantomProcessKiller(): Boolean =
        disablePhantomProcessKiller(
            sdkInt = Build.VERSION.SDK_INT,
            shellExec = RemoteUtils::shellExec,
        )

    internal fun disablePhantomProcessKiller(
        sdkInt: Int,
        shellExec: (String) -> Int,
    ): Boolean {
        if (sdkInt < Build.VERSION_CODES.S) {
            return true
        }
        return try {
            val failed = mutableListOf<String>()
            fun runChecked(label: String, command: String) {
                val exitCode = shellExec(command)
                if (exitCode != 0) {
                    failed += "$label(exit=$exitCode)"
                }
            }
            // Android 12L & 13+
            runChecked("max_phantom_processes", "device_config put activity_manager max_phantom_processes 2147483647")
            // Android 12 Beta
            runChecked("disable_monitor_phantom_procs", "settings put global settings_config_disable_monitor_phantom_procs true")
            // Android 11+
            runChecked("phantom_process_killer_enable", "settings put global phantom_process_killer_enable false")
            if (failed.isEmpty()) {
                Ln.i("$TAG: Phantom process killer disabled")
                true
            } else {
                Ln.w("$TAG: Phantom process killer disable incomplete: failed=$failed")
                false
            }
        } catch (e: Exception) {
            Ln.e("$TAG: Failed to disable phantom process killer: $e")
            false
        }
    }

    fun grantStoragePermission(packageName: String, uid: Int): Boolean =
        grantStoragePermission(
            packageName = packageName,
            uid = uid,
            sdkInt = Build.VERSION.SDK_INT,
            allowBinderOp = { pkg, targetUid -> allow(pkg, targetUid, AppOps.MANAGE_EXTERNAL_STORAGE) },
            shellExec = RemoteUtils::shellExec,
            shellExecOutput = RemoteUtils::shellExecOutput,
            grantRuntime = ::grantRuntimePermission,
        )

    /**
     * Android 11+ 优先通过 binder AppOps 静默授予 `MANAGE_EXTERNAL_STORAGE`；
     * 在 Android 16 / Shizuku `uid=2000` 等 binder 反射受限场景下，自动回退 `appops set`
     * （兼容 `--uid` 与包级命令）并以 `appops get` 读回核验，避免误报成功。
     */
    internal fun grantStoragePermission(
        packageName: String,
        uid: Int,
        sdkInt: Int,
        allowBinderOp: (String, Int) -> Boolean,
        shellExec: (String) -> Int,
        shellExecOutput: (String) -> RemoteUtils.ShellExecResult,
        grantRuntime: (String, String, Int) -> Boolean,
    ): Boolean {
        if (sdkInt >= Build.VERSION_CODES.R) {
            if (allowBinderOp(packageName, uid)) {
                Ln.i("$TAG: Storage permission granted via binder AppOps for $packageName")
                return true
            }
            if (!isSafePackageName(packageName)) {
                Ln.w("$TAG: Rejecting unsafe packageName for appops fallback: $packageName")
                return false
            }
            val userId = userIdOf(uid)
            val userFlag = if (userId > 0) "--user $userId " else ""
            // 分开执行 --uid 与包级 appops set：不同 Android 版本/ROM 对 --uid 支持存在差异，互不连累
            runCatching {
                shellExec("appops set ${userFlag}--uid $packageName $MANAGE_STORAGE_OP_NAME allow")
            }.onFailure { Ln.w("$TAG: appops set --uid fallback failed for $packageName: $it") }
            runCatching {
                shellExec("appops set ${userFlag}$packageName $MANAGE_STORAGE_OP_NAME allow")
            }.onFailure { Ln.w("$TAG: appops set fallback failed for $packageName: $it") }

            val verified = verifyStorageAppOpAllowed(packageName, userFlag, shellExecOutput)
            if (verified) {
                Ln.i("$TAG: Storage permission granted via appops fallback for $packageName")
            } else {
                Ln.w("$TAG: Storage permission appops fallback did not take effect for $packageName")
            }
            return verified
        }
        val granted = listOf(
            "android.permission.READ_EXTERNAL_STORAGE",
            "android.permission.WRITE_EXTERNAL_STORAGE",
        ).map { grantRuntime(packageName, it, uid) }.all { it }
        if (granted) Ln.i("$TAG: Storage permission granted for $packageName")
        return granted
    }

    private fun verifyStorageAppOpAllowed(
        packageName: String,
        userFlag: String,
        shellExecOutput: (String) -> RemoteUtils.ShellExecResult,
    ): Boolean {
        val queries = listOf(
            "appops get ${userFlag}--uid $packageName $MANAGE_STORAGE_OP_NAME",
            "appops get ${userFlag}$packageName $MANAGE_STORAGE_OP_NAME",
        )
        for (query in queries) {
            val result = runCatching { shellExecOutput(query) }
                .onFailure { Ln.w("$TAG: appops get check failed ($query): $it") }
                .getOrNull()
                ?: continue
            if (result.exitCode == 0 && isStorageAppOpAllowed(result.output)) {
                return true
            }
        }
        return false
    }

    internal fun isSafePackageName(packageName: String): Boolean =
        PACKAGE_NAME_REGEX.matches(packageName)

    internal fun isStorageAppOpAllowed(output: String): Boolean =
        APPOPS_ALLOW_REGEX.containsMatchIn(output)
}
