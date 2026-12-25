package com.aliothmoon.maafw.remote.internal

import android.os.Build
import android.os.SystemClock
import android.view.Display
import androidx.annotation.VisibleForTesting
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.constant.DefaultDisplayConfig
import com.aliothmoon.maafw.remote.recovery.RecoveryJournalStore
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.DisplayControl
import com.aliothmoon.maafw.third.wrappers.DisplayManager
import com.aliothmoon.maafw.third.wrappers.PowerManager
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import com.aliothmoon.maafw.third.wrappers.SurfaceControl
import com.aliothmoon.maafw.util.Rom
import com.aliothmoon.maafw.util.RomDetector
import java.util.concurrent.TimeUnit
import java.util.concurrent.atomic.AtomicBoolean

object PowerController {
    private const val TAG = "PowerController"
    private const val USER_ACTIVITY_INTERVAL_MS = 4_000L
    private const val AWAKE_CHECK_INTERVAL_TICKS = 3
    // HyperOS 持主屏常亮约 180 秒后自动降级进 POLICY_DIM 并屏蔽触控，每 32 秒刷新主屏活动时间
    private const val PRIMARY_ANTI_DIM_INTERVAL_TICKS = 8
    private const val SETTINGS_CMD_TIMEOUT_SEC = 2L

    const val KEEP_ALIVE_MODE_NONE = "none"
    const val KEEP_ALIVE_MODE_TASK = "task"
    const val KEEP_ALIVE_MODE_OWN_GROUP_PREVIEW = "own_group_preview"
    const val KEEP_ALIVE_MODE_OWN_GROUP_DETACH_GRACE = "own_group_detach_grace"
    const val KEEP_ALIVE_MODE_COMPAT_DETACH_GRACE = "compat_detach_grace"
    const val KEEP_ALIVE_MODE_COMPAT_MANUAL_LEASE = "compat_manual_lease"
    const val NO_EXPIRY = Long.MAX_VALUE

    internal data class KeepAliveDecision(
        val displayId: Int,
        val mode: String,
        val expiresAtElapsedMs: Long,
    )

    private data class KeepAliveTick(
        val displayId: Int,
        val checkSystemAwake: Boolean,
    )

    // 崩溃由 RecoveryJournalStore 恢复，跨重启或休眠交由系统；
    // 所有写状态与硬件下发由 displayPowerLock 串行化防止状态反相。
    private val displayPowerLock = Any()
    private val poweredOff = AtomicBoolean(false)

    private val keepAliveLock = Any()
    private var keepAliveDisplayId = DefaultDisplayConfig.DISPLAY_NONE
    private var keepAliveExpiresAtMs = NO_EXPIRY
    private var keepAliveMode = KEEP_ALIVE_MODE_NONE
    private var keepAliveThread: Thread? = null

    @Volatile
    private var primaryScreenKeepOn = false

    @VisibleForTesting
    internal var romProvider: () -> Rom = { RomDetector.current }

    @VisibleForTesting
    internal var sleepMs: (Long) -> Unit = { SystemClock.sleep(it) }

    @VisibleForTesting
    internal var sdkInt: () -> Int = { Build.VERSION.SDK_INT }

    @VisibleForTesting
    internal var displayManager: () -> DisplayManager = { ServiceManager.getDisplayManager() }

    @VisibleForTesting
    internal var powerManager: () -> PowerManager = { ServiceManager.getPowerManager() }

    /** 判不出按醒着处理，宁可点亮 */
    @VisibleForTesting
    internal var systemAwake: () -> Boolean = {
        runCatching { powerManager().isScreenOnOrNull(0) }.getOrNull() ?: true
    }

    @VisibleForTesting
    internal var elapsedRealtimeMs: () -> Long = { SystemClock.elapsedRealtime() }

    fun queryDisplayGroupId(displayId: Int): Int =
        runCatching { displayManager().getDisplayGroupId(displayId) }.getOrDefault(-1)

    fun hasOwnPowerGroup(displayId: Int): Boolean =
        queryDisplayGroupId(displayId) > 0

    fun activeKeepAliveMode(): String = synchronized(keepAliveLock) { keepAliveMode }

    fun activeKeepAliveDisplayId(): Int = synchronized(keepAliveLock) { keepAliveDisplayId }

    /**
     * 解析当前是否需要为后台虚拟屏维持 userActivity 保活：
     * - 仅允许 `displayId > Display.DEFAULT_DISPLAY`，绝不触碰物理主屏 Display #0；
     * - 独立电源组（`group > 0`）预览可常驻保活；退出预览后在有界宽限期内且主屏亮屏时维持短时保活，
     *   避免退预览返回 App 首页短切瞬间让独立 DisplayGroup 休眠锁 15 帧；
     * - 兼容档（`flagTier >= 1` 或 ROM 落入 `group 0`）在活跃预览/手操租约期内、Android 12+ 且主屏亮屏时短周期保活；
     *   退屏后仅当实测 `displayGroupId == 0`、Android 12+ 且主屏亮屏时允许进入更短的有界 [KEEP_ALIVE_MODE_COMPAT_DETACH_GRACE]
     *   宽限，减缓 ColorOS 等 ROM 刚退屏即被压至 15fps，息屏或到期立刻停机。
     */
    internal fun resolveKeepAliveDecision(
        displayId: Int?,
        taskKeepAlive: Boolean,
        previewKeepAlive: Boolean,
        manualControlActive: Boolean = false,
        manualLeaseExpiresAtMs: Long = NO_EXPIRY,
        sdkInt: Int = Build.VERSION.SDK_INT,
        detachGraceExpiresAtMs: Long = 0L,
        compatDetachGraceExpiresAtMs: Long = 0L,
    ): KeepAliveDecision? {
        val validId = displayId?.takeIf { it > Display.DEFAULT_DISPLAY } ?: return null
        if (taskKeepAlive) {
            return KeepAliveDecision(validId, KEEP_ALIVE_MODE_TASK, NO_EXPIRY)
        }
        val groupId = queryDisplayGroupId(validId)
        if (previewKeepAlive) {
            if (groupId > 0) {
                return KeepAliveDecision(validId, KEEP_ALIVE_MODE_OWN_GROUP_PREVIEW, NO_EXPIRY)
            }
            if (!manualControlActive || sdkInt < AndroidVersions.API_31_ANDROID_12) return null
            if (manualLeaseExpiresAtMs != NO_EXPIRY && elapsedRealtimeMs() >= manualLeaseExpiresAtMs) return null
            if (!systemAwake()) return null
            return KeepAliveDecision(validId, KEEP_ALIVE_MODE_COMPAT_MANUAL_LEASE, manualLeaseExpiresAtMs)
        }
        val now = elapsedRealtimeMs()
        if (detachGraceExpiresAtMs > now && groupId > 0 && systemAwake()) {
            return KeepAliveDecision(validId, KEEP_ALIVE_MODE_OWN_GROUP_DETACH_GRACE, detachGraceExpiresAtMs)
        }
        if (compatDetachGraceExpiresAtMs > now
            && sdkInt >= AndroidVersions.API_31_ANDROID_12
            && groupId == 0
            && systemAwake()
        ) {
            return KeepAliveDecision(validId, KEEP_ALIVE_MODE_COMPAT_DETACH_GRACE, compatDetachGraceExpiresAtMs)
        }
        return null
    }

    // 同主屏电源组时默认静置预览不续命，避免主屏无法自然息屏；活跃手操态走有界租约
    internal fun targetKeepAliveDisplay(
        displayId: Int?,
        taskKeepAlive: Boolean,
        previewKeepAlive: Boolean,
        manualControlActive: Boolean = false,
        sdkInt: Int = Build.VERSION.SDK_INT,
    ): Int? = resolveKeepAliveDecision(
        displayId = displayId,
        taskKeepAlive = taskKeepAlive,
        previewKeepAlive = previewKeepAlive,
        manualControlActive = manualControlActive,
        sdkInt = sdkInt,
    )?.displayId

    /** 当前进程是否曾下发物理面板硬断电（POWER_MODE_OFF）且尚未恢复。 */
    fun isPoweredOff(): Boolean = poweredOff.get()

    /**
     * 若本进程曾下发过物理面板硬断电（POWER_MODE_OFF），主动恢复至 POWER_MODE_NORMAL。
     * 未断电时为幂等空操作并返回 true；经 [displayPowerLock] 串行化避免与并发断电状态反相。
     */
    fun restorePowerIfNeeded(): Boolean = synchronized(displayPowerLock) {
        if (!poweredOff.get()) return true
        Ln.i("$TAG: restoring hardware display power to POWER_MODE_NORMAL")
        setDisplayPowerLocked(true)
    }

    fun setDisplayPower(on: Boolean): Boolean = synchronized(displayPowerLock) {
        setDisplayPowerLocked(on)
    }

    private fun setDisplayPowerLocked(on: Boolean): Boolean {
        if (!on) {
            // 关屏失败也保留恢复标记：多物理屏场景可能已关掉其中一块；落盘失败仅告警不阻断
            poweredOff.set(true)
            if (!RecoveryJournalStore.setPanelOff(true)) {
                Ln.w("$TAG: failed to persist panelOff=true to recovery journal")
            }
            return setDisplayPowerInternal(false)
        }
        val restored = setDisplayPowerInternal(true)
        if (restored) {
            poweredOff.set(false)
            if (!RecoveryJournalStore.setPanelOff(false)) {
                Ln.w("$TAG: failed to clear panelOff in recovery journal")
            }
            nudgeBacklightIfNeeded()
        }
        return restored
    }

    /**
     * 部分机型/ROM（Android 10+ 尤其是 Android 14/15/16 的各大厂商系统）在 SurfaceControl
     * 恢复 POWER_MODE_NORMAL 后，背光控制器可能仍保持 0 导致恢复后黑屏；
     * 通用地微调并立即还原系统亮度，触发系统背光重算，不限定特定品牌。
     */
    private fun nudgeBacklightIfNeeded() {
        if (Build.VERSION.SDK_INT < AndroidVersions.API_29_ANDROID_10) return
        Thread {
            runCatching {
                SystemClock.sleep(80L)
                if (poweredOff.get()) return@runCatching
                val readProc = Runtime.getRuntime().exec(arrayOf("settings", "get", "system", "screen_brightness"))
                val raw = readProc.inputStream.bufferedReader().use { it.readText().trim() }
                if (!readProc.waitFor(SETTINGS_CMD_TIMEOUT_SEC, TimeUnit.SECONDS)) {
                    readProc.destroyForcibly()
                    return@runCatching
                }
                val cur = raw.toIntOrNull() ?: return@runCatching
                if (cur <= 0) return@runCatching
                val nudged = if (cur > 1) cur - 1 else cur + 1
                if (poweredOff.get()) return@runCatching
                val nudgeProc = Runtime.getRuntime().exec(arrayOf("settings", "put", "system", "screen_brightness", nudged.toString()))
                if (!nudgeProc.waitFor(SETTINGS_CMD_TIMEOUT_SEC, TimeUnit.SECONDS)) {
                    nudgeProc.destroyForcibly()
                    return@runCatching
                }
                SystemClock.sleep(40L)
                if (poweredOff.get()) return@runCatching
                val restoreProc = Runtime.getRuntime().exec(arrayOf("settings", "put", "system", "screen_brightness", cur.toString()))
                if (!restoreProc.waitFor(SETTINGS_CMD_TIMEOUT_SEC, TimeUnit.SECONDS)) {
                    restoreProc.destroyForcibly()
                    return@runCatching
                }
                Ln.i("$TAG: nudged system screen_brightness ($cur -> $nudged -> $cur) for backlight restore")
            }.onFailure {
                Ln.w("$TAG: backlight nudge skipped: ${it.message}")
            }
        }.apply {
            name = "power-backlight-nudge"
            isDaemon = true
            start()
        }
    }

    private fun setDisplayPowerInternal(on: Boolean): Boolean {
        var applyToMultiPhysicalDisplays =
            Build.VERSION.SDK_INT >= AndroidVersions.API_29_ANDROID_10

        if (applyToMultiPhysicalDisplays
            && Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14 && Build.BRAND.equals(
                "honor",
                ignoreCase = true
            )
            && SurfaceControl.hasGetBuildInDisplayMethod()
        ) {
            applyToMultiPhysicalDisplays = false
        }

        val mode: Int =
            if (on) SurfaceControl.POWER_MODE_NORMAL else SurfaceControl.POWER_MODE_OFF
        if (applyToMultiPhysicalDisplays) {
            val useDisplayControl =
                Build.VERSION.SDK_INT >= AndroidVersions.API_34_ANDROID_14 && !SurfaceControl.hasGetPhysicalDisplayIdsMethod()

            val physicalDisplayIds =
                if (useDisplayControl) DisplayControl.getPhysicalDisplayIds() else SurfaceControl.getPhysicalDisplayIds()
            if (physicalDisplayIds == null) {
                Ln.e("Could not get physical display ids")
                return false
            }

            var allOk = true
            for (physicalDisplayId in physicalDisplayIds) {
                val binder = if (useDisplayControl) DisplayControl.getPhysicalDisplayToken(
                    physicalDisplayId
                ) else SurfaceControl.getPhysicalDisplayToken(physicalDisplayId)
                allOk = allOk and SurfaceControl.setDisplayPowerMode(binder, mode)
            }
            return allOk
        }

        val d = SurfaceControl.getBuiltInDisplay()
        if (d == null) {
            Ln.e("Could not get built-in display")
            return false
        }
        return SurfaceControl.setDisplayPowerMode(d, mode)
    }

    fun startUserActivityKeepAlive(
        displayId: Int,
        mode: String = KEEP_ALIVE_MODE_TASK,
        expiresAtElapsedMs: Long = NO_EXPIRY,
    ) {
        if (displayId <= Display.DEFAULT_DISPLAY) {
            Ln.w("$TAG: refused userActivity keep-alive for non-virtual displayId=$displayId")
            stopUserActivityKeepAlive()
            return
        }
        synchronized(keepAliveLock) {
            val prev = keepAliveDisplayId
            val prevMode = keepAliveMode
            keepAliveDisplayId = displayId
            keepAliveMode = mode
            keepAliveExpiresAtMs = expiresAtElapsedMs
            if (keepAliveThread != null) {
                if ((prev != displayId && prev != DefaultDisplayConfig.DISPLAY_NONE) || prevMode != mode) {
                    Ln.i("$TAG: userActivity keep-alive switched displayId=$prev -> $displayId (mode=$prevMode -> $mode)")
                }
                return
            }
            Ln.i("$TAG: userActivity keep-alive started, displayId=$displayId, mode=$mode")
            keepAliveThread = Thread(::runKeepAlive).apply {
                name = "power-user-activity-keepalive"
                isDaemon = true
                start()
            }
        }
    }

    fun stopUserActivityKeepAlive() {
        synchronized(keepAliveLock) {
            keepAliveDisplayId = DefaultDisplayConfig.DISPLAY_NONE
            keepAliveExpiresAtMs = NO_EXPIRY
            keepAliveMode = KEEP_ALIVE_MODE_NONE
        }
    }

    /** 记录 App 侧是否正通过软件屏保持有主屏 FLAG_KEEP_SCREEN_ON，供 HyperOS 防变暗保活判断 */
    fun setPrimaryScreenKeepOn(enabled: Boolean) {
        val changed = synchronized(keepAliveLock) {
            if (primaryScreenKeepOn == enabled) {
                false
            } else {
                primaryScreenKeepOn = enabled
                true
            }
        }
        if (changed) {
            Ln.i("$TAG: primary screen keep-on -> $enabled")
        }
    }

    // 退出与清零 keepAliveThread 同锁，防停后立刻重启撞上线程收尾
    private fun nextKeepAliveTick(): KeepAliveTick? = synchronized(keepAliveLock) {
        val id = keepAliveDisplayId
        val lease = keepAliveExpiresAtMs
        val expired = lease != NO_EXPIRY && elapsedRealtimeMs() >= lease
        if (id <= Display.DEFAULT_DISPLAY || expired) {
            if (expired && id > Display.DEFAULT_DISPLAY) {
                Ln.i("$TAG: userActivity keep-alive lease expired, displayId=$id, mode=$keepAliveMode")
            }
            keepAliveDisplayId = DefaultDisplayConfig.DISPLAY_NONE
            keepAliveExpiresAtMs = NO_EXPIRY
            keepAliveMode = KEEP_ALIVE_MODE_NONE
            keepAliveThread = null
            return null
        }
        KeepAliveTick(
            displayId = id,
            checkSystemAwake = isSleepBoundedMode(keepAliveMode),
        )
    }

    private fun isSleepBoundedMode(mode: String): Boolean =
        mode == KEEP_ALIVE_MODE_COMPAT_MANUAL_LEASE ||
            mode == KEEP_ALIVE_MODE_OWN_GROUP_DETACH_GRACE ||
            mode == KEEP_ALIVE_MODE_COMPAT_DETACH_GRACE

    // 锁外判定主屏已灭后，再在锁内复核仍处于受息屏约束模式才停机，避免竞态误停新切换的 task 保活
    private fun stopBoundedKeepAliveOnSleep(): Boolean = synchronized(keepAliveLock) {
        if (!isSleepBoundedMode(keepAliveMode)) return false
        Ln.i("$TAG: system asleep during bounded keep-alive ($keepAliveMode), stopping displayId=$keepAliveDisplayId")
        keepAliveDisplayId = DefaultDisplayConfig.DISPLAY_NONE
        keepAliveExpiresAtMs = NO_EXPIRY
        keepAliveMode = KEEP_ALIVE_MODE_NONE
        keepAliveThread = null
        true
    }

    private fun runKeepAlive() {
        var lastDisplayId = DefaultDisplayConfig.DISPLAY_NONE
        var awakeCheckTick = 0
        var asleepReported = false
        var primaryAntiDimActive = false
        var primaryAntiDimTick = 0
        while (true) {
            val tick = nextKeepAliveTick() ?: break
            if (tick.displayId != lastDisplayId) {
                lastDisplayId = tick.displayId
                awakeCheckTick = 0
                asleepReported = false
                primaryAntiDimActive = false
                primaryAntiDimTick = 0
            }
            if (tick.checkSystemAwake && !systemAwake()) {
                if (stopBoundedKeepAliveOnSleep()) break
                continue
            }
            runCatching { powerManager().userActivity(tick.displayId) }
                .onFailure { Ln.e("$TAG: userActivity failed", it) }
            if (awakeCheckTick > 0 && awakeCheckTick % AWAKE_CHECK_INTERVAL_TICKS == 0) {
                asleepReported = !ensureKeepAliveDisplayAwake(tick.displayId, asleepReported)
            }
            awakeCheckTick++
            if (shouldPreventPrimaryDim(tick.displayId)) {
                if (!primaryAntiDimActive) {
                    primaryAntiDimActive = true
                    primaryAntiDimTick = 0
                    Ln.i("$TAG: primary anti-dim active for displayId=${tick.displayId}")
                }
                if (primaryAntiDimTick % PRIMARY_ANTI_DIM_INTERVAL_TICKS == 0) {
                    pokePrimaryIfAwake()
                }
                primaryAntiDimTick++
            } else if (primaryAntiDimActive) {
                primaryAntiDimActive = false
                primaryAntiDimTick = 0
                Ln.i("$TAG: primary anti-dim paused for displayId=${tick.displayId}")
            }
            sleepMs(USER_ACTIVITY_INTERVAL_MS)
        }
        Ln.i("$TAG: userActivity keep-alive stopped")
    }

    /** 仅巡检独立电源组；单次熄屏周期内失败后不重复唤醒 */
    private fun ensureKeepAliveDisplayAwake(displayId: Int, alreadyReportedAsleep: Boolean): Boolean {
        val sdk = sdkInt()
        if (sdk < AndroidVersions.API_34_ANDROID_14) return true
        val ownGroup = runCatching { hasOwnPowerGroup(displayId) }.getOrDefault(false)
        if (!ownGroup) return true
        val pm = runCatching { powerManager() }.getOrNull() ?: return true
        val interactive = runCatching { pm.isScreenOnOrNull(displayId) }.getOrNull()
        if (interactive != false) return true
        if (alreadyReportedAsleep) return false
        if (sdk >= AndroidVersions.API_36_ANDROID_16) {
            val woke = runCatching { tryWakeDisplay(pm, displayId) }.getOrDefault(false)
            if (woke) {
                Ln.w("$TAG: display $displayId fell asleep during keep-alive, woke ok")
                return true
            }
            Ln.w("$TAG: display $displayId fell asleep during keep-alive, wake failed")
            return false
        }
        Ln.w("$TAG: display $displayId asleep during keep-alive (sdk=$sdk cannot per-display wake)")
        return false
    }

    private fun tryWakeDisplay(pm: PowerManager, displayId: Int): Boolean =
        pm.wakeUp(displayId) && pm.isScreenOnOrNull(displayId) == true

    /** 独立电源组续命不经过 group 0，小米机型持主屏常亮时需定期刷新主屏防掉入 POLICY_DIM */
    private fun shouldPreventPrimaryDim(displayId: Int): Boolean {
        if (!primaryScreenKeepOn || !romProvider().isXiaomi) return false
        if (displayId == PrimaryDisplayManager.DISPLAY_ID) return false
        return runCatching { hasOwnPowerGroup(displayId) }.getOrDefault(false)
    }

    /** 仅当主屏确实亮着时刷新活动时间，绝不唤醒用户已手动息屏的主屏 */
    private fun pokePrimaryIfAwake() {
        val pm = runCatching { powerManager() }.getOrNull() ?: return
        val primaryAwake = runCatching {
            pm.isScreenOnOrNull(PrimaryDisplayManager.DISPLAY_ID)
        }.getOrNull()
        if (primaryAwake != true) return
        runCatching { pm.userActivity(PrimaryDisplayManager.DISPLAY_ID) }
            .onFailure { Ln.e("$TAG: primary userActivity failed", it) }
    }

    // 仅管独立电源组（同主屏组唤醒会点亮主屏）；14+ 可按屏查交互态，16+ 可按屏唤醒
    fun ensureDisplayAwake(displayId: Int): Boolean =
        ensureDisplayAwake(displayId, sdkInt())

    /**
     * 只读查询虚拟屏唤醒状态（不唤醒屏幕、绝不触碰 Display #0）：
     * 无法观测时如实返回 null，绝不伪造唤醒状态。
     */
    fun queryDisplayAwakeState(displayId: Int, sdkInt: Int = Build.VERSION.SDK_INT): String? {
        if (displayId <= Display.DEFAULT_DISPLAY || sdkInt < AndroidVersions.API_34_ANDROID_14) return null
        val on = runCatching { powerManager().isScreenOnOrNull(displayId) }.getOrNull() ?: return null
        return if (on) "awake" else "asleep"
    }

    fun queryDisplayAwakeUnknownReason(displayId: Int, sdkInt: Int = Build.VERSION.SDK_INT): String? = when {
        displayId <= Display.DEFAULT_DISPLAY -> "no_active_virtual_display"
        sdkInt < AndroidVersions.API_34_ANDROID_14 -> "api_below_34_per_display_power_unavailable"
        queryDisplayAwakeState(displayId, sdkInt) == null -> "power_manager_state_unavailable"
        else -> null
    }

    @VisibleForTesting
    internal fun ensureDisplayAwake(displayId: Int, sdkInt: Int): Boolean {
        if (sdkInt < AndroidVersions.API_34_ANDROID_14 || !hasOwnPowerGroup(displayId)) return true
        val pm = runCatching { powerManager() }.getOrNull() ?: return true
        if (pm.isScreenOnOrNull(displayId) != false) return true
        val woke = sdkInt >= AndroidVersions.API_36_ANDROID_16 && tryWakeDisplay(pm, displayId)
        Ln.i("$TAG: display $displayId asleep, wake ${if (woke) "ok" else "failed"}")
        return woke
    }

    fun restorePanelIfAwake(): Boolean = synchronized(displayPowerLock) {
        if (!systemAwake()) {
            // 系统已休眠就别点亮：用户关了屏走开，进程这时退出不该把屏点亮；下次唤醒由系统恢复面板
            Ln.i("$TAG: System asleep, leave display power to the system")
            poweredOff.set(false)
            if (!RecoveryJournalStore.setPanelOff(false)) {
                Ln.w("$TAG: failed to clear panelOff in recovery journal")
            }
            return true
        }
        Ln.i("$TAG: Emergency recovering screen power...")
        setDisplayPowerLocked(true)
    }

    fun destroy() {
        stopUserActivityKeepAlive()
        setPrimaryScreenKeepOn(false)
        if (poweredOff.get() || RecoveryJournalStore.snapshot()?.panelOff == true) {
            runCatching {
                restorePanelIfAwake()
            }.onFailure {
                Ln.e("$TAG: Failed to recover screen power: ${it.message}")
            }
        }
    }
}