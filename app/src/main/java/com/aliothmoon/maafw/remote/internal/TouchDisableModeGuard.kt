package com.aliothmoon.maafw.remote.internal

import android.provider.Settings
import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.root.RootUserService
import com.aliothmoon.maafw.third.Command
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.util.Rom
import com.aliothmoon.maafw.util.RomDetector
import java.io.File
import java.util.concurrent.atomic.AtomicBoolean

internal sealed interface TouchDisableRead {
    data class Value(val raw: String) : TouchDisableRead
    data object Absent : TouchDisableRead
    data object Unavailable : TouchDisableRead
}

internal enum class TouchDisableBackend(val label: String) {
    BINDER("binder"),
    CMD("cmd"),
}

internal interface TouchDisableModePort {
    fun read(backend: TouchDisableBackend): TouchDisableRead
    fun write(backend: TouchDisableBackend, value: String): Boolean
}

/**
 * 持久化恢复值存储：修改跨重启生效的 `Settings.System."touch_disable_mode"` 前必须先落盘备份，
 * 防止特权进程中途被杀导致用户防误触永久保持关闭；落盘失败或未激活时拒绝改写系统设置。
 */
internal interface TouchDisableRestoreStore {
    fun isActive(): Boolean
    fun readRestoreValue(): String?
    fun writeRestoreValue(value: String?): Boolean
}

internal class FileTouchDisableRestoreStore(
    private val fileProvider: () -> File,
) : TouchDisableRestoreStore {

    override fun isActive(): Boolean = runCatching {
        val target = fileProvider()
        val parent = target.parentFile ?: return@runCatching false
        parent.exists() || parent.mkdirs()
    }.getOrDefault(false)

    override fun readRestoreValue(): String? = runCatching {
        val target = fileProvider()
        if (!target.isFile) return@runCatching null
        target.readText(Charsets.UTF_8).trim().takeIf { it.isNotEmpty() }
    }.getOrNull()

    override fun writeRestoreValue(value: String?): Boolean = runCatching {
        val target = fileProvider()
        if (value == null) {
            return@runCatching !target.exists() || target.delete()
        }
        val parent = target.parentFile ?: return@runCatching false
        if (!parent.exists() && !parent.mkdirs()) return@runCatching false
        val tmp = File(parent, "${target.name}.tmp")
        tmp.writeText(value, Charsets.UTF_8)
        if (!tmp.renameTo(target)) {
            target.writeText(value, Charsets.UTF_8)
            tmp.delete()
        }
        true
    }.getOrDefault(false)
}

internal object SystemTouchDisableModePort : TouchDisableModePort {
    override fun read(backend: TouchDisableBackend): TouchDisableRead = when (backend) {
        TouchDisableBackend.BINDER -> runCatching {
            val raw = Settings.System.getString(
                FakeContext.get().contentResolver,
                TouchDisableModeGuard.KEY_TOUCH_DISABLE_MODE,
            )
            if (raw.isNullOrBlank()) TouchDisableRead.Absent else TouchDisableRead.Value(raw.trim())
        }.getOrElse { TouchDisableRead.Unavailable }

        TouchDisableBackend.CMD -> runCatching {
            val line = Command.execReadLine(
                "settings",
                "get",
                "system",
                TouchDisableModeGuard.KEY_TOUCH_DISABLE_MODE,
            )?.trim()
            if (line.isNullOrEmpty() || line.equals("null", ignoreCase = true)) {
                TouchDisableRead.Absent
            } else {
                TouchDisableRead.Value(line)
            }
        }.getOrElse { TouchDisableRead.Unavailable }
    }

    override fun write(backend: TouchDisableBackend, value: String): Boolean = when (backend) {
        TouchDisableBackend.BINDER -> runCatching {
            Settings.System.putString(
                FakeContext.get().contentResolver,
                TouchDisableModeGuard.KEY_TOUCH_DISABLE_MODE,
                value,
            )
        }.getOrDefault(false)

        TouchDisableBackend.CMD -> runCatching {
            Command.exec(
                "settings",
                "put",
                "system",
                TouchDisableModeGuard.KEY_TOUCH_DISABLE_MODE,
                value,
            )
            true
        }.getOrDefault(false)
    }
}

/**
 * 荣耀 MagicOS / 华为 EMUI / HarmonyOS 冷唤醒期间临时压制防误触遮罩（Magic:ProximityWnd / Emui:ProximityWnd）
 *
 * HwPhoneWindowManager.isAcquireProximityLock() 在每次亮屏回调实时读 Settings.System."touch_disable_mode"（默认 1）；
 * 写 0 可阻止 acquireLock()，恢复原值时只同步 TP 固件开关不会补弹遮罩。
 * SettingsProvider 的 PUT_system 拒写时会静默返回 null，因此每次写完必须读回校验，两级后端兜底，
 * 并在改写前通过 [restoreStore] 持久化恢复值，确保进程中途崩溃重启后可安全还原。
 */
internal object TouchDisableModeGuard {
    private const val TAG = "TouchDisableModeGuard"
    const val KEY_TOUCH_DISABLE_MODE = "touch_disable_mode"
    private const val DEFAULT_ENABLED_VALUE = "1"
    private const val SUPPRESSED_VALUE = "0"

    internal var port: TouchDisableModePort = SystemTouchDisableModePort

    private val defaultRestoreStore = FileTouchDisableRestoreStore {
        val userId = RootUserService.callerUserId()
        val suffix = if (userId > 0) "_u$userId" else ""
        File("/data/local/tmp/maa_touch_disable_restore_${BuildConfig.APPLICATION_ID}$suffix")
    }

    internal var restoreStore: TouchDisableRestoreStore = defaultRestoreStore

    private var activeCount = 0
    private var pendingRestoreValue: String? = null
    private var preferredBackend: TouchDisableBackend? = null

    class SuppressToken private constructor(internal val active: Boolean) {
        private val released = AtomicBoolean(!active)

        internal fun tryClaimRelease(): Boolean = released.compareAndSet(false, true)

        companion object {
            val NOOP = SuppressToken(active = false)
            internal fun active(): SuppressToken = SuppressToken(active = true)
        }
    }

    @Synchronized
    fun suppress(
        rom: Rom = RomDetector.current,
        onInfo: (String) -> Unit = { Ln.i("$TAG: $it") },
        onWarn: (String) -> Unit = { Ln.w("$TAG: $it") },
    ): SuppressToken {
        if (!rom.isMagicOrEmui) {
            return SuppressToken.NOOP
        }

        if (activeCount > 0) {
            activeCount++
            return SuppressToken.active()
        }

        // 上次 release 恢复失败时系统值可能仍停在 0，复用到本轮 finally 再尝试恢复
        val stalePending = pendingRestoreValue ?: restoreStore.readRestoreValue()
        if (stalePending != null) {
            val current = readWithFallback(preferredBackend ?: TouchDisableBackend.BINDER)
            if (current is TouchDisableRead.Value && current.raw == SUPPRESSED_VALUE) {
                activeCount = 1
                pendingRestoreValue = stalePending
                onInfo("touch_disable_mode still suppressed (pending=$stalePending), reusing guard")
                return SuppressToken.active()
            }
            if (current is TouchDisableRead.Unavailable) {
                // 读不出不等于已经不是 0，清掉就再没有依据写回去了
                pendingRestoreValue = stalePending
                onWarn("touch_disable_mode unreadable while pending=$stalePending, skip suppress")
                return SuppressToken.NOOP
            }
            pendingRestoreValue = null
            preferredBackend = null
            if (!restoreStore.writeRestoreValue(null)) {
                Ln.w("$TAG: failed to clear stale touchDisableModeRestoreValue in recovery store")
            }
        }

        // 未接入恢复存储时不改持久化系统设置，防止提权进程中途死亡把用户防误触永久关掉
        if (!restoreStore.isActive()) {
            onWarn("touch_disable_mode skip: recovery journal inactive")
            return SuppressToken.NOOP
        }

        val initial = readWithFallback(TouchDisableBackend.BINDER)
        val restoreValue = when (initial) {
            TouchDisableRead.Unavailable -> {
                onWarn("touch_disable_mode unreadable, skip suppress")
                return SuppressToken.NOOP
            }

            TouchDisableRead.Absent -> DEFAULT_ENABLED_VALUE
            is TouchDisableRead.Value -> {
                val parsed = initial.raw.toIntOrNull()
                if (parsed == null) {
                    onWarn("touch_disable_mode unexpected value=${initial.raw}, skip suppress")
                    return SuppressToken.NOOP
                }
                if (parsed <= 0) {
                    // 用户本来就关了防误触，不动设置也不写恢复文件
                    return SuppressToken.NOOP
                }
                initial.raw
            }
        }

        if (!restoreStore.writeRestoreValue(restoreValue)) {
            onWarn("touch_disable_mode skip: failed to persist recovery journal")
            return SuppressToken.NOOP
        }

        val (usedBackend, anyWriteClaimedOk) = writeAndVerify(SUPPRESSED_VALUE, preferred = TouchDisableBackend.BINDER)
        if (usedBackend != null) {
            activeCount = 1
            pendingRestoreValue = restoreValue
            preferredBackend = usedBackend
            val sourceLabel = if (initial is TouchDisableRead.Absent) "absent->$restoreValue" else restoreValue
            onInfo("touch_disable_mode suppressed ($sourceLabel->$SUPPRESSED_VALUE via ${usedBackend.label})")
            return SuppressToken.active()
        }

        val after = readWithFallback(TouchDisableBackend.BINDER)
        if (after is TouchDisableRead.Value && after.raw == SUPPRESSED_VALUE) {
            // 校验瞬时抖动但值已变成 0：仍交给本轮 finally 负责恢复
            activeCount = 1
            pendingRestoreValue = restoreValue
            preferredBackend = TouchDisableBackend.BINDER
            onInfo("touch_disable_mode suppressed ($restoreValue->$SUPPRESSED_VALUE via deferred verify)")
            return SuppressToken.active()
        }

        val confirmedUnchanged = after !is TouchDisableRead.Unavailable
        if (confirmedUnchanged || !anyWriteClaimedOk) {
            if (!restoreStore.writeRestoreValue(null)) {
                Ln.w("$TAG: failed to clear touchDisableModeRestoreValue after failed suppress")
            }
        } else {
            // 写调用返回成功但无法读回确认，保留 pending 与日志交给收尾/崩溃恢复兜底
            pendingRestoreValue = restoreValue
        }
        onWarn("touch_disable_mode suppress failed (readback=$after)")
        return SuppressToken.NOOP
    }

    @Synchronized
    fun release(
        token: SuppressToken,
        onInfo: (String) -> Unit = { Ln.i("$TAG: $it") },
        onWarn: (String) -> Unit = { Ln.w("$TAG: $it") },
    ) {
        if (!token.tryClaimRelease()) return
        if (activeCount <= 0) return
        activeCount--
        if (activeCount > 0) return

        val restoreValue = pendingRestoreValue ?: return
        val (usedBackend, _) = writeAndVerify(restoreValue, preferred = preferredBackend ?: TouchDisableBackend.BINDER)
        if (usedBackend != null) {
            pendingRestoreValue = null
            preferredBackend = null
            if (!restoreStore.writeRestoreValue(null)) {
                Ln.w("$TAG: failed to clear touchDisableModeRestoreValue in recovery store")
            }
            onInfo("touch_disable_mode restored ($restoreValue via ${usedBackend.label})")
        } else {
            // 恢复失败保留 pending 与持久化文件，由紧急清理 / 下次会话重试
            onWarn("touch_disable_mode restore failed (target=$restoreValue)")
        }
    }

    /** 提权进程启动补偿、解锁前检查与紧急清理入口 */
    @Synchronized
    fun restoreIfNeeded(): Boolean {
        val value = pendingRestoreValue ?: restoreStore.readRestoreValue()
            ?: return true
        val restored = restoreStandalone(value, preferredBackend ?: TouchDisableBackend.BINDER)
        if (restored) {
            activeCount = 0
            pendingRestoreValue = null
            preferredBackend = null
            if (!restoreStore.writeRestoreValue(null)) {
                Ln.w("$TAG: failed to clear touchDisableModeRestoreValue in recovery store")
            }
        }
        return restored
    }

    /** 无内存态恢复入口：供新会话接管恢复文件调用 */
    @Synchronized
    fun restoreStandalone(
        value: String,
        preferred: TouchDisableBackend = TouchDisableBackend.BINDER,
    ): Boolean {
        if (value.isBlank()) return true
        val current = readWithFallback(preferred)
        if (current is TouchDisableRead.Value && current.raw == value) {
            Ln.i("$TAG: touch_disable_mode already $value, nothing to restore")
            return true
        }
        val (usedBackend, _) = writeAndVerify(value, preferred)
        if (usedBackend != null) {
            Ln.i("$TAG: standalone restored touch_disable_mode=$value via ${usedBackend.label}")
            return true
        }
        Ln.w("$TAG: standalone restore touch_disable_mode=$value failed")
        return false
    }

    private fun writeAndVerify(
        targetValue: String,
        preferred: TouchDisableBackend,
    ): Pair<TouchDisableBackend?, Boolean> {
        val order = if (preferred == TouchDisableBackend.CMD) {
            listOf(TouchDisableBackend.CMD, TouchDisableBackend.BINDER)
        } else {
            listOf(TouchDisableBackend.BINDER, TouchDisableBackend.CMD)
        }
        var anyWriteOk = false
        for (backend in order) {
            val wrote = port.write(backend, targetValue)
            if (!wrote) continue
            anyWriteOk = true
            val verified = readWithFallback(backend)
            if (verified is TouchDisableRead.Value && verified.raw == targetValue) {
                return backend to true
            }
        }
        return null to anyWriteOk
    }

    private fun readWithFallback(preferred: TouchDisableBackend): TouchDisableRead {
        val first = port.read(preferred)
        if (first !is TouchDisableRead.Unavailable) return first
        val fallback = if (preferred == TouchDisableBackend.BINDER) {
            TouchDisableBackend.CMD
        } else {
            TouchDisableBackend.BINDER
        }
        return port.read(fallback)
    }

    @Synchronized
    internal fun resetForTest() {
        port = SystemTouchDisableModePort
        restoreStore = defaultRestoreStore
        activeCount = 0
        pendingRestoreValue = null
        preferredBackend = null
    }
}
