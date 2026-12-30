package com.aliothmoon.maafw.remote.internal

import android.annotation.SuppressLint
import android.app.ActivityManager
import android.app.ActivityOptions
import android.content.ComponentName
import android.content.Intent
import android.graphics.Rect
import android.os.Build
import android.os.IBinder
import android.os.SystemClock
import android.view.Display
import com.aliothmoon.maafw.constant.AndroidVersions
import com.aliothmoon.maafw.runner.WindowBoundsRect
import com.aliothmoon.maafw.third.Command
import com.aliothmoon.maafw.third.FakeContext
import com.aliothmoon.maafw.third.Ln
import com.aliothmoon.maafw.third.wrappers.ServiceManager
import java.util.concurrent.ConcurrentHashMap

/** 严格虚拟屏拉起入屏与存活校验结果细类。 */
enum class LaunchPinStatus {
    PINNED_ON_TARGET_DISPLAY,
    REPINNED_AFTER_DRIFT,
    DRIFT_REPIN_FAILED,
    PROCESS_DEAD,
    TIMEOUT_NO_TASK,
    UNOBSERVABLE_ALIVE,
}

/** `ensureAppOnDisplayStrict` 返回的结构化入屏握手结果。 */
data class LaunchPinOutcome(
    val ok: Boolean,
    val status: LaunchPinStatus,
    val observedDisplayId: Int? = null,
    val processLiveness: ProcessLiveness = ProcessLiveness.UNKNOWN,
    val elapsedMs: Long = 0L,
    val detail: String = "",
)

@SuppressLint("BlockedPrivateApi", "PrivateApi", "DiscouragedPrivateApi")
object ActivityUtils {

    // android.app.WindowConfiguration.WINDOWING_MODE_FULLSCREEN
    private const val WINDOWING_MODE_FULLSCREEN = 1

    // getAppDisplayId：包名无任何运行中任务
    internal const val DISPLAY_NO_TASK = -2

    // 启动后等待任务出现在目标屏的窗口（兼容旧调用方）
    private const val APP_PIN_TIMEOUT_MS = 10_000L
    private const val APP_PIN_POLL_INTERVAL_MS = 500L

    // 严格入屏短窗与进程存活复核阈值（6s 短窗，彻底未拉起/已死亡快速失败而非假成功）
    internal const val STRICT_APP_PIN_TIMEOUT_MS = 6_000L
    internal const val STRICT_APP_PIN_POLL_INTERVAL_MS = 300L
    internal const val STRICT_DEAD_CONFIRM_GRACE_MS = 1_500L
    internal const val STRICT_DEAD_CONFIRM_STREAK = 2

    // 拉回操作后等系统完成 reparent 的时间
    private const val REPIN_SETTLE_MS = 1_000L

    // 迁回主屏后等待 reparent 落位的短轮询窗口
    private const val PRIMARY_MIGRATE_SETTLE_TIMEOUT_MS = 1_500L
    private const val PRIMARY_MIGRATE_POLL_INTERVAL_MS = 150L

    @Volatile
    var forceFullscreenOnVirtualDisplay: Boolean = false

    private val setLaunchWindowingMode by lazy {
        runCatching {
            ActivityOptions::class.java
                .getDeclaredMethod("setLaunchWindowingMode", Int::class.javaPrimitiveType)
                .also { it.isAccessible = true }
        }.onFailure { Ln.w("setLaunchWindowingMode: reflection failed", it) }.getOrNull()
    }

    /**
     * 以 shell 身份启动指定 Intent 的 Activity，绕过 BAL 限制。
     * [forceFullscreen] 为 true 时无视用户设置强制 FULLSCREEN 窗口模式（用于漂移拉回重试）。
     */
    @JvmStatic
    @JvmOverloads
    fun startActivity(intent: Intent, displayId: Int = 0, forceFullscreen: Boolean = false): Boolean {
        val am = ServiceManager.getActivityManager()
        try {
            val launchOptions = ActivityOptions.makeBasic()
            if (shouldSetLaunchDisplayId(displayId)) {
                // 主屏（Display #0）也必须显式指定 launchDisplayId=0，防止旧虚拟屏 SingleTask 拦截启动
                launchOptions.launchDisplayId = displayId
            }
            if (displayId != Display.DEFAULT_DISPLAY && (forceFullscreenOnVirtualDisplay || forceFullscreen)) {
                runCatching {
                    setLaunchWindowingMode?.invoke(launchOptions, WINDOWING_MODE_FULLSCREEN)
                }.onFailure {
                    Ln.e("invoke setLaunchWindowingMode failed", it)
                }
            }
            val ret = try {
                am.startActivity(intent, launchOptions.toBundle())
            } catch (e: Exception) {
                Ln.w("startActivity failed, returning -1", e)
                -1
            }
            if (ret < 0) {
                Ln.w("startActivity returned error code $ret, fallback to am command")
                return startViaAmCommand(intent, displayId)
            }
            return true
        } catch (e: Exception) {
            Ln.w("startActivity failed, fallback to am command", e)
            return startViaAmCommand(intent, displayId)
        }
    }

    /**
     * PI 的 StartApp 允许把 package 写成 `包名/Activity` 的 component 全名（M9A 的 startup.json 即是），
     * 官方 adb controller 原样塞进 am start 所以两种都能用；走 PackageManager 与包名比对的地方必须先拆
     * 拆不出来时原样返回，让调用方按纯包名走既有失败路径
     */
    @JvmStatic
    fun packageNameOf(spec: String): String = componentOf(spec)?.packageName ?: spec

    /** Android 13+ task FPS callback 只认 taskId；找不到则由调用方走帧计数回退 */
    @JvmStatic
    fun findTaskId(packageName: String): Int? {
        val task = runCatching { findRecentTask(packageName) }.getOrNull() ?: return null
        @Suppress("DEPRECATION")
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) task.taskId else task.id
    }

    private fun componentOf(spec: String): ComponentName? =
        spec.takeIf { it.contains('/') }?.let { ComponentName.unflattenFromString(it) }

    /** API < Q 读不出任务在哪块屏上，只能拿「上次是我们把它拉到这块屏上的」当它占着屏的依据 */
    @Volatile
    private var lastLaunched: Pair<String, Int>? = null

    /** 本进程强停过、之后没再拉起的包 → 停下的时刻（elapsedRealtime） */
    private val forceStoppedAt = ConcurrentHashMap<String, Long>()

    fun millisSinceForceStop(packageName: String): Long =
        forceStoppedAt[packageName]?.let { SystemClock.elapsedRealtime() - it } ?: -1L

    /**
     * 强杀 [packageName]（可以是 component 全名）；它占着 [displayId] 时等画面停稳并把帧缓冲换成黑帧
     *
     * 杀的不是屏上那个应用就不碰帧缓冲：屏上是别人的静止画面，换黑了不会自己回来
     */
    @JvmStatic
    fun forceStop(packageName: String, displayId: Int): Boolean {
        val targetPackage = packageNameOf(packageName)
        val occupiesDisplay = when (val current = getAppDisplayId(targetPackage)) {
            null -> lastLaunched == (targetPackage to displayId)
            else -> current == displayId
        }
        val stopped = forceStopWithoutBlank(targetPackage)
        if (stopped && occupiesDisplay) StaleFrameGuard.blankAfterKill(displayId, targetPackage)
        return stopped
    }

    /** 仅强杀目标包并记录强停时间戳，不阻塞等待 `blankAfterKill`（供 L4 编排显式统筹清帧时机）。 */
    @JvmStatic
    fun forceStopWithoutBlank(packageName: String): Boolean {
        val targetPackage = packageNameOf(packageName)
        val stopped = runCatching {
            ServiceManager.getActivityManager().forceStopPackage(targetPackage)
        }.onFailure {
            Ln.w("forceStop: failed to force-stop $targetPackage", it)
        }.getOrDefault(false)
        if (stopped) forceStoppedAt[targetPackage] = SystemClock.elapsedRealtime()
        return stopped
    }

    enum class AppStartResult {
        STARTED,
        PACKAGE_NOT_FOUND,
        ACTIVITY_FAILED,
    }

    @JvmStatic
    @JvmOverloads
    fun startApp(
        packageName: String,
        displayId: Int,
        forceStop: Boolean = true,
        excludeFromRecents: Boolean = defaultExcludeFromRecents(displayId),
    ): Boolean = startAppDetailed(packageName, displayId, forceStop, excludeFromRecents) == AppStartResult.STARTED

    @JvmStatic
    @JvmOverloads
    fun startAppDetailed(
        packageName: String,
        displayId: Int,
        forceStop: Boolean = true,
        excludeFromRecents: Boolean = defaultExcludeFromRecents(displayId),
    ): AppStartResult {
        val pm = FakeContext.get().packageManager

        val component = componentOf(packageName)
        val targetPackage = component?.packageName ?: packageName

        val intent = if (component != null) {
            Intent(Intent.ACTION_MAIN)
                .addCategory(Intent.CATEGORY_LAUNCHER)
                .setComponent(component)
        } else {
            pm.getLaunchIntentForPackage(packageName)
                ?: pm.getLeanbackLaunchIntentForPackage(packageName)
        }

        if (intent == null) {
            Ln.w("Cannot create launch intent for app $packageName")
            return AppStartResult.PACKAGE_NOT_FOUND
        }

        intent.addFlags(buildStartAppFlags(excludeFromRecents))

        // force_stop 只为把主屏上的现有进程挪到目标屏；已在目标屏上运行时只拉到前台。
        // 资源侧常在加载期反复 StartApp 等待进入游戏（ADB 下语义即"已运行则前台化"），
        // 每次都杀会让目标永远停在启动阶段
        if (forceStop) {
            if (getAppDisplayId(targetPackage) == displayId) {
                Ln.i("startApp: $targetPackage already on display $displayId, skip force-stop")
            } else {
                forceStop(targetPackage, displayId)
            }
        }
        Ln.i("startApp ${intent.component?.flattenToShortString()}")

        val started = startActivity(intent, displayId)
        if (started) {
            lastLaunched = targetPackage to displayId
            forceStoppedAt.remove(targetPackage)
            if (displayId > Display.DEFAULT_DISPLAY) {
                DisplayPinEnforcer.rememberTargetPackage(targetPackage)
            }
            // 冷启动时任务多半还没进 getRunningTasks，这一下常落空，由看门狗巡检与拉回校验补上
            if (excludeFromRecents) excludeFromRecents(targetPackage, displayId)
            return AppStartResult.STARTED
        }
        return AppStartResult.ACTIVITY_FAILED
    }

    @Volatile
    private var recentsExcludedTaskId: Int? = null

    /**
     * 把虚拟屏上的 [packageName] 任务强制排除出最近任务；每个任务只试一次，可随巡检反复调用
     *
     * API 37 起 EXCLUDE_FROM_RECENTS 的任务只要可见就进最近任务，不再要求在主屏，
     * 虚拟屏上的目标应用因此常驻最近任务；任务级强制排除不受可见性影响
     */
    @JvmStatic
    fun excludeFromRecents(packageName: String, displayId: Int) {
        // 主屏模式目标应用就在用户眼前，强制排除会让它从最近任务里消失、切不回去
        if (Build.VERSION.SDK_INT < AndroidVersions.API_37_ANDROID_17 || displayId == Display.DEFAULT_DISPLAY) return
        val apply = applyForceExcludedFromRecents ?: return
        val task = runCatching { findRecentTask(packageName) }.getOrNull() ?: return
        if (getTaskDisplayId(task) != displayId || task.taskId == recentsExcludedTaskId) return
        recentsExcludedTaskId = task.taskId
        runCatching {
            apply(taskTokenField!!.get(task)!!)
            Ln.i("excludeFromRecents: task ${task.taskId} of $packageName excluded")
        }.onFailure { Ln.w("excludeFromRecents: failed for task ${task.taskId}", it) }
    }

    private val taskTokenField by lazy {
        runCatching { ActivityManager.RunningTaskInfo::class.java.getField("token") }
            .onFailure { Ln.w("taskTokenField: reflection failed", it) }.getOrNull()
    }

    // WindowContainerTransaction#setTaskForceExcludedFromRecents 经 IWindowOrganizerController 提交，需 MANAGE_ACTIVITY_TASKS
    private val applyForceExcludedFromRecents: ((Any) -> Unit)? by lazy {
        runCatching {
            if (taskTokenField == null) return@runCatching null
            val atm = activityTaskManager ?: return@runCatching null
            val organizer = atm.javaClass.getMethod("getWindowOrganizerController").invoke(atm)!!
            val wctClass = Class.forName("android.window.WindowContainerTransaction")
            val setExcluded = wctClass.getMethod(
                "setTaskForceExcludedFromRecents",
                Class.forName("android.window.WindowContainerToken"),
                Boolean::class.javaPrimitiveType,
            )
            val applyTransaction = organizer.javaClass.getMethod("applyTransaction", wctClass)
            val block: (Any) -> Unit = { token ->
                val wct = wctClass.getConstructor().newInstance()
                setExcluded.invoke(wct, token, true)
                applyTransaction.invoke(organizer, wct)
            }
            block
        }.onFailure { Ln.w("applyForceExcludedFromRecents: reflection failed", it) }.getOrNull()
    }

    sealed interface DisplayOccupancy {
        data class Occupied(val topPackage: String?) : DisplayOccupancy
        data object Empty : DisplayOccupancy
        data object Unknown : DisplayOccupancy
    }

    /**
     * [displayId] 上有没有任务。API 不支持、任务表为空、有任务读不出 displayId 都算 [DisplayOccupancy.Unknown]：
     * [StaleFrameGuard] 拿 Empty 当「画面已经没人画了」去换黑帧，把判不出当成空了，
     * 一张不再重绘的静止界面就会一直黑下去
     */
    fun probeDisplay(displayId: Int): DisplayOccupancy {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return DisplayOccupancy.Unknown
        if (taskDisplayIdField == null) return DisplayOccupancy.Unknown
        return runCatching {
            val am = FakeContext.get().getSystemService(ActivityManager::class.java)
                ?: return DisplayOccupancy.Unknown
            @Suppress("DEPRECATION")
            val tasks = am.getRunningTasks(100)
            val displayIds = tasks.map(::getTaskDisplayId)
            val index = displayIds.indexOf(displayId)
            when {
                index >= 0 -> DisplayOccupancy.Occupied(tasks[index].topActivity?.packageName)
                tasks.isEmpty() || displayIds.any { it < 0 } -> DisplayOccupancy.Unknown
                else -> DisplayOccupancy.Empty
            }
        }.onFailure { Ln.w("probeDisplay: failed", it) }.getOrDefault(DisplayOccupancy.Unknown)
    }

    /**
     * 屏上可见任务的包名（分屏、小窗都算）；读不到可见性时只取最上面那个任务，判不出返回 null
     *
     * 14 起 `TaskInfo.isVisible` 公开，之前读隐藏字段
     */
    fun visiblePackages(displayId: Int): List<String>? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return null
        if (taskDisplayIdField == null) return null
        return runCatching {
            @Suppress("DEPRECATION")
            val onDisplay = FakeContext.get().getSystemService(ActivityManager::class.java)
                ?.getRunningTasks(100)
                ?.filter { getTaskDisplayId(it) == displayId }
            if (onDisplay.isNullOrEmpty()) return null
            val picked = if (visibilityReadable) onDisplay.filter(::isTaskVisible) else onDisplay.take(1)
            picked.mapNotNull { it.topActivity?.packageName }.distinct()
        }.onFailure { Ln.w("visiblePackages: failed", it) }.getOrNull()
    }

    /**
     * 检查指定包名的应用最近的活动 task 是否运行在给定 displayId 上。
     * API 28 无 TaskInfo.displayId 字段（@hide），宽松返回 true（不拦截）。
     * 任何异常也宽松返回 true，避免误伤。
     */
    fun isAppOnDisplay(packageName: String, targetDisplayId: Int): Boolean {
        val targetPackage = packageNameOf(packageName)
        return when (getAppDisplayId(targetPackage)) {
            null -> true // 无法判断，宽松放行
            targetDisplayId -> true
            else -> false
        }
    }

    /**
     * 返回 [packageName] 最近运行任务所在的 displayId（支持 `pkg/Activity` 规格）；
     * `null` 表示 API < Q 或系统任务信息不可读，`-2` 表示无运行中任务。
     */
    @JvmStatic
    fun getRunningDisplayId(packageName: String): Int? =
        getAppDisplayId(packageNameOf(packageName))

    /**
     * 判断 [packageName] 是否存活于指定后台虚拟屏 [virtualDisplayId] 上。
     * API >= Q 严格比对屏号（避免将已在主屏或未运行的应用误判为在虚拟屏）；
     * API < Q 无法观测屏号时保守返回 true，优先尝试迁回主屏再拆屏，防止误杀。
     */
    @JvmStatic
    fun isAppAliveOnVirtualDisplay(packageName: String, virtualDisplayId: Int): Boolean {
        if (virtualDisplayId <= Display.DEFAULT_DISPLAY) return false
        val current = getRunningDisplayId(packageName)
        return current == virtualDisplayId || current == null
    }

    /**
     * 严格入屏与进程存活握手校验（默认 6s 短窗）：
     * - 目标任务落位指定虚拟屏 [displayId] 立即返回成功；
     * - 发现漂移至主屏或其他屏立即尝试拉回，拉回失败即返失败；
     * - 任务未出现或屏号不可观测时结合 [ProcessLiveness] 核验进程存活：确认死亡或短窗超时未入屏一律诚实返回失败，
     *   不再在 10s 后宽松放行导致空屏假成功。
     */
    @JvmStatic
    @JvmOverloads
    fun ensureAppOnDisplayStrict(
        packageName: String,
        displayId: Int,
        timeoutMs: Long = STRICT_APP_PIN_TIMEOUT_MS,
    ): LaunchPinOutcome {
        val targetPackage = packageNameOf(packageName)
        return executeEnsureAppOnDisplayStrict(
            targetPackage = targetPackage,
            displayId = displayId,
            timeoutMs = timeoutMs,
            queryRunningDisplayId = ::getAppDisplayId,
            probeLiveness = ProcessLiveness::probe,
            repin = ::repinAppToDisplay,
            sleepMs = SystemClock::sleep,
            nowMs = SystemClock::uptimeMillis,
            logInfo = Ln::i,
            logWarn = Ln::w,
        )
    }

    internal fun executeEnsureAppOnDisplayStrict(
        targetPackage: String,
        displayId: Int,
        timeoutMs: Long = STRICT_APP_PIN_TIMEOUT_MS,
        pollIntervalMs: Long = STRICT_APP_PIN_POLL_INTERVAL_MS,
        deadConfirmGraceMs: Long = STRICT_DEAD_CONFIRM_GRACE_MS,
        deadConfirmStreak: Int = STRICT_DEAD_CONFIRM_STREAK,
        queryRunningDisplayId: (String) -> Int?,
        probeLiveness: (String) -> ProcessLiveness,
        repin: (String, Int) -> Boolean,
        sleepMs: (Long) -> Unit,
        nowMs: () -> Long,
        logInfo: (String) -> Unit = Ln::i,
        logWarn: (String) -> Unit = Ln::w,
    ): LaunchPinOutcome {
        if (displayId <= Display.DEFAULT_DISPLAY || targetPackage.isBlank()) {
            return LaunchPinOutcome(
                ok = false,
                status = LaunchPinStatus.DRIFT_REPIN_FAILED,
                observedDisplayId = null,
                processLiveness = ProcessLiveness.UNKNOWN,
                elapsedMs = 0L,
                detail = "invalid_display_or_package",
            )
        }
        val startedMs = nowMs()
        val effectiveTimeout = timeoutMs.coerceAtLeast(0L)
        val deadline = startedMs + effectiveTimeout
        val effectivePoll = pollIntervalMs.coerceAtLeast(1L)
        val requiredDeadStreak = deadConfirmStreak.coerceAtLeast(1)
        var consecutiveDead = 0
        var lastLiveness = ProcessLiveness.UNKNOWN
        var lastObservedDisplayId: Int? = null

        while (true) {
            val now = nowMs()
            val elapsed = (now - startedMs).coerceAtLeast(0L)
            val current = queryRunningDisplayId(targetPackage)
            lastObservedDisplayId = current
            when (current) {
                displayId -> {
                    logInfo("ensureAppOnDisplayStrict: $targetPackage pinned on display $displayId in ${elapsed}ms")
                    return LaunchPinOutcome(
                        ok = true,
                        status = LaunchPinStatus.PINNED_ON_TARGET_DISPLAY,
                        observedDisplayId = displayId,
                        processLiveness = ProcessLiveness.ALIVE,
                        elapsedMs = elapsed,
                        detail = "pinned_on_display_$displayId",
                    )
                }

                null -> {
                    // API < Q 或 TaskInfo.displayId 不可读时，依赖 ProcessLiveness 核验进程确实已起
                    val liveness = probeLiveness(targetPackage)
                    lastLiveness = liveness
                    when (liveness) {
                        ProcessLiveness.ALIVE -> {
                            logInfo(
                                "ensureAppOnDisplayStrict: displayId unobservable for $targetPackage, " +
                                    "process confirmed ALIVE in ${elapsed}ms",
                            )
                            return LaunchPinOutcome(
                                ok = true,
                                status = LaunchPinStatus.UNOBSERVABLE_ALIVE,
                                observedDisplayId = null,
                                processLiveness = ProcessLiveness.ALIVE,
                                elapsedMs = elapsed,
                                detail = "display_unobservable_process_alive",
                            )
                        }

                        ProcessLiveness.DEAD -> {
                            // 宽限期内不累计死亡连击，防止低端机/模拟器 zygote fork 稍慢于 1.5s 被误杀
                            if (elapsed >= deadConfirmGraceMs) {
                                consecutiveDead++
                                if (consecutiveDead >= requiredDeadStreak) {
                                    logWarn(
                                        "ensureAppOnDisplayStrict: $targetPackage process DEAD (display unobservable, " +
                                            "elapsed=${elapsed}ms, streak=$consecutiveDead)",
                                    )
                                    return LaunchPinOutcome(
                                        ok = false,
                                        status = LaunchPinStatus.PROCESS_DEAD,
                                        observedDisplayId = null,
                                        processLiveness = ProcessLiveness.DEAD,
                                        elapsedMs = elapsed,
                                        detail = "process_dead_display_unobservable",
                                    )
                                }
                            } else {
                                consecutiveDead = 0
                            }
                        }

                        ProcessLiveness.UNKNOWN -> {
                            consecutiveDead = 0
                        }
                    }
                }

                DISPLAY_NO_TASK -> {
                    val liveness = probeLiveness(targetPackage)
                    lastLiveness = liveness
                    if (liveness == ProcessLiveness.DEAD) {
                        // 宽限期内不累计死亡连击，宽限期过后连续确认 DEAD 才快速失败
                        if (elapsed >= deadConfirmGraceMs) {
                            consecutiveDead++
                            if (consecutiveDead >= requiredDeadStreak) {
                                logWarn(
                                    "ensureAppOnDisplayStrict: $targetPackage not launched or died early " +
                                        "(no task, process DEAD, elapsed=${elapsed}ms, streak=$consecutiveDead)",
                                )
                                return LaunchPinOutcome(
                                    ok = false,
                                    status = LaunchPinStatus.PROCESS_DEAD,
                                    observedDisplayId = DISPLAY_NO_TASK,
                                    processLiveness = ProcessLiveness.DEAD,
                                    elapsedMs = elapsed,
                                    detail = "process_dead_no_task",
                                )
                            }
                        } else {
                            consecutiveDead = 0
                        }
                    } else {
                        consecutiveDead = 0
                    }
                }

                else -> {
                    logWarn(
                        "ensureAppOnDisplayStrict: $targetPackage drifted to display $current " +
                            "(expected $displayId), trying to repin",
                    )
                    val repinned = repin(targetPackage, displayId)
                    val afterElapsed = (nowMs() - startedMs).coerceAtLeast(elapsed)
                    return if (repinned) {
                        LaunchPinOutcome(
                            ok = true,
                            status = LaunchPinStatus.REPINNED_AFTER_DRIFT,
                            observedDisplayId = displayId,
                            processLiveness = ProcessLiveness.ALIVE,
                            elapsedMs = afterElapsed,
                            detail = "repinned_from_$current",
                        )
                    } else {
                        LaunchPinOutcome(
                            ok = false,
                            status = LaunchPinStatus.DRIFT_REPIN_FAILED,
                            observedDisplayId = current,
                            processLiveness = probeLiveness(targetPackage),
                            elapsedMs = afterElapsed,
                            detail = "drift_repin_failed_from_$current",
                        )
                    }
                }
            }

            val remaining = deadline - nowMs()
            if (remaining <= 0L) {
                val finalElapsed = (nowMs() - startedMs).coerceAtLeast(elapsed)
                val finalStatus = if (lastLiveness == ProcessLiveness.DEAD) {
                    LaunchPinStatus.PROCESS_DEAD
                } else {
                    LaunchPinStatus.TIMEOUT_NO_TASK
                }
                val finalDetail = if (finalStatus == LaunchPinStatus.PROCESS_DEAD) {
                    "timeout_process_dead"
                } else {
                    "timeout_no_task_within_${effectiveTimeout}ms"
                }
                logWarn(
                    "ensureAppOnDisplayStrict: $targetPackage failed ($finalStatus, " +
                        "liveness=$lastLiveness, elapsed=${finalElapsed}ms)",
                )
                return LaunchPinOutcome(
                    ok = false,
                    status = finalStatus,
                    observedDisplayId = lastObservedDisplayId,
                    processLiveness = lastLiveness,
                    elapsedMs = finalElapsed,
                    detail = finalDetail,
                )
            }
            sleepMs(minOf(effectivePoll, remaining))
        }
    }

    /**
     * 启动后校验：等待 [packageName] 的任务出现在 [displayId] 上；若发现任务落在其它
     * display（如 One UI / 部分 ROM 会把游戏从虚拟屏挪回主屏，B 服 U8 SDK 二段跳也可能
     * 丢失 launchDisplayId），立即尝试拉回。仅在确认漂移且拉回失败时返回 false。
     */
    @JvmStatic
    @JvmOverloads
    fun ensureAppOnDisplay(
        packageName: String,
        displayId: Int,
        timeoutMs: Long = APP_PIN_TIMEOUT_MS
    ): Boolean {
        val deadline = SystemClock.uptimeMillis() + timeoutMs
        while (true) {
            when (val current = getAppDisplayId(packageName)) {
                null -> return true // 无法判断，宽松放行
                displayId -> return true
                DISPLAY_NO_TASK -> Unit // 任务尚未出现，继续等待
                else -> {
                    Ln.w("ensureAppOnDisplay: $packageName drifted to display $current (expected $displayId), trying to move it back")
                    return repinAppToDisplay(packageName, displayId)
                }
            }
            if (SystemClock.uptimeMillis() >= deadline) {
                Ln.w("ensureAppOnDisplay: no task of $packageName observed within ${timeoutMs}ms, passing leniently")
                return true
            }
            SystemClock.sleep(APP_PIN_POLL_INTERVAL_MS)
        }
    }

    /**
     * 仅在指定虚拟屏 [displayId]（严格 `displayId > 0`）上将目标应用任务重新推至焦点：
     * 优先反射调用 `IActivityTaskManager.setFocusedRootTask`（兼容 `setFocusedStack`），
     * 不可用或任务已离屏时回退 `repinAppToDisplay`，绝不触碰物理主屏 `Display #0`。
     */
    @JvmStatic
    fun focusTargetTaskOnDisplay(packageName: String?, displayId: Int): Boolean {
        if (displayId <= Display.DEFAULT_DISPLAY || packageName.isNullOrBlank()) return false
        val targetPackage = packageNameOf(packageName)
        val taskId = runCatching { findTaskIdOnDisplay(targetPackage, displayId) }.getOrNull()
        if (taskId != null) {
            val atm = activityTaskManager
            val method = setFocusedRootTaskMethod
            if (atm != null && method != null) {
                val ok = runCatching {
                    method.invoke(atm, taskId)
                    Ln.i("focusTargetTaskOnDisplay: ${method.name}($taskId) on display $displayId ($targetPackage)")
                    true
                }.onFailure {
                    Ln.w("focusTargetTaskOnDisplay: ${method.name}($taskId) failed: ${it.javaClass.simpleName}")
                }.getOrDefault(false)
                if (ok) return true
            }
        }
        return repinAppToDisplay(targetPackage, displayId)
    }

    private fun findTaskIdOnDisplay(packageName: String, displayId: Int): Int? {
        // 无法读取 task.displayId 时必须拒绝匹配，防止误聚焦物理主屏 Display #0 上的同包名任务
        if (taskDisplayIdField == null) return null
        val am = FakeContext.get().getSystemService(ActivityManager::class.java) ?: return null
        @Suppress("DEPRECATION")
        val tasks = am.getRunningTasks(100)
        val matched = tasks.firstOrNull { task ->
            val pkgMatches = task.topActivity?.packageName == packageName ||
                task.baseActivity?.packageName == packageName
            pkgMatches && getTaskDisplayId(task) == displayId
        } ?: return null
        @Suppress("DEPRECATION")
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) matched.taskId else matched.id
    }

    /**
     * 把 [packageName] 的任务拉回 [displayId]：
     * 1. moveRootTaskToDisplay / moveStackToDisplay（hidden API，shell 有 MANAGE_ACTIVITY_TASKS）
     * 2. am display move-stack 命令兜底
     * 3. 重新投放 launch intent（强制 FULLSCREEN），让系统 reparent 现有任务
     */
    @JvmStatic
    fun repinAppToDisplay(packageName: String, displayId: Int): Boolean {
        if (moveAppTaskToDisplay(packageName, displayId)) {
            SystemClock.sleep(REPIN_SETTLE_MS)
            if (isAppOnDisplay(packageName, displayId)) {
                Ln.i("repinAppToDisplay: $packageName moved back to display $displayId")
                return true
            }
        }
        val pm = FakeContext.get().packageManager
        val intent = pm.getLaunchIntentForPackage(packageName)
        if (intent != null) {
            intent.addFlags(buildRepinIntentFlags(displayId))
            if (startActivity(intent, displayId, forceFullscreen = displayId != Display.DEFAULT_DISPLAY)) {
                SystemClock.sleep(REPIN_SETTLE_MS)
                if (isAppOnDisplay(packageName, displayId)) {
                    Ln.i("repinAppToDisplay: $packageName relaunched onto display $displayId")
                    return true
                }
            }
        }
        Ln.e("repinAppToDisplay: failed to pin $packageName on display $displayId")
        return false
    }

    /**
     * 返回 [packageName] 最近任务所在的 displayId。
     * null = 无法判断（API < Q / 反射失败 / 异常）；[DISPLAY_NO_TASK] = 无运行中任务。
     * 取最近任务而非任意任务：漂移时新任务落在主屏，虚拟屏上可能残留旧任务。
     */
    private fun getAppDisplayId(packageName: String): Int? {
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) return null
        if (taskDisplayIdField == null) return null
        return runCatching {
            val task = findRecentTask(packageName) ?: return@runCatching DISPLAY_NO_TASK
            getTaskDisplayId(task).takeIf { it >= 0 }
        }.getOrNull()
    }

    private fun findRecentTask(packageName: String): ActivityManager.RunningTaskInfo? {
        val am = FakeContext.get().getSystemService(ActivityManager::class.java) ?: return null
        @Suppress("DEPRECATION")
        return am.getRunningTasks(100).firstOrNull { task ->
            task.topActivity?.packageName == packageName
                    || task.baseActivity?.packageName == packageName
        }
    }

    /**
     * 将 [packageName] 的运行任务迁移至目标 [displayId]（支持 `pkg/Activity` 规格）。
     */
    @JvmStatic
    fun moveAppTaskToDisplay(packageName: String, displayId: Int): Boolean {
        val targetPackage = packageNameOf(packageName)
        val taskId = findTaskId(targetPackage) ?: run {
            Ln.w("moveAppTaskToDisplay: no running task of $targetPackage")
            return false
        }
        moveTaskToDisplayMethod?.let { method ->
            runCatching {
                method.invoke(activityTaskManager, taskId, displayId)
                Ln.i("moveAppTaskToDisplay: ${method.name}($taskId, $displayId) invoked")
                return true
            }.onFailure { Ln.w("moveAppTaskToDisplay: ${method.name} failed", it) }
        }
        return moveTaskViaAmCommand(taskId, displayId)
    }

    /**
     * 安全将目标任务迁回物理主屏（Display #0）并在短轮询窗口内校验已落位主屏。
     */
    @JvmStatic
    @JvmOverloads
    fun moveAppTaskToPrimaryDisplayAndVerify(
        packageName: String,
        settleTimeoutMs: Long = PRIMARY_MIGRATE_SETTLE_TIMEOUT_MS,
        pollIntervalMs: Long = PRIMARY_MIGRATE_POLL_INTERVAL_MS,
    ): Boolean {
        val targetPackage = packageNameOf(packageName)
        return executeMoveTaskToPrimaryAndVerify(
            targetPackage = targetPackage,
            moveTask = ::moveAppTaskToDisplay,
            isOnPrimary = { pkg -> isAppOnDisplay(pkg, Display.DEFAULT_DISPLAY) },
            sleepMs = SystemClock::sleep,
            nowMs = SystemClock::uptimeMillis,
            settleTimeoutMs = settleTimeoutMs,
            pollIntervalMs = pollIntervalMs,
        )
    }

    /**
     * 主屏（Display #0）启动前安全护栏：
     * 若目标应用仍滞留在后台虚拟屏（`vdId > 0`），先尝试无损迁回主屏再前置；
     * 迁回失败则降级为 `forceStop = true` 主屏冷启动，防止被虚拟屏旧 SingleTask 吞掉。
     */
    @JvmStatic
    fun startAppOnPrimaryDisplay(
        packageName: String,
        forceStop: Boolean,
        activeVirtualDisplayId: Int,
    ): Boolean = startAppOnPrimaryDisplayDetailed(
        packageName = packageName,
        forceStop = forceStop,
        activeVirtualDisplayId = activeVirtualDisplayId,
    ) == AppStartResult.STARTED

    @JvmStatic
    fun startAppOnPrimaryDisplayDetailed(
        packageName: String,
        forceStop: Boolean,
        activeVirtualDisplayId: Int,
    ): AppStartResult {
        val targetPackage = packageNameOf(packageName)
        return executeStartAppOnPrimaryDisplayDetailed(
            packageSpec = packageName,
            targetPackage = targetPackage,
            forceStop = forceStop,
            runningDisplayId = getRunningDisplayId(targetPackage),
            activeVirtualDisplayId = activeVirtualDisplayId,
            moveToPrimaryAndVerify = ::moveAppTaskToPrimaryDisplayAndVerify,
            startAppOnPrimary = { spec, force ->
                startAppDetailed(spec, Display.DEFAULT_DISPLAY, forceStop = force, excludeFromRecents = false)
            },
            logInfo = Ln::i,
            logWarn = Ln::w,
        )
    }

    internal fun shouldSetLaunchDisplayId(displayId: Int): Boolean =
        displayId >= Display.DEFAULT_DISPLAY

    internal fun defaultExcludeFromRecents(displayId: Int): Boolean =
        displayId != Display.DEFAULT_DISPLAY

    internal fun buildStartAppFlags(excludeFromRecents: Boolean): Int =
        if (excludeFromRecents) {
            Intent.FLAG_ACTIVITY_NEW_TASK or Intent.FLAG_ACTIVITY_EXCLUDE_FROM_RECENTS
        } else {
            Intent.FLAG_ACTIVITY_NEW_TASK
        }

    internal fun buildRepinIntentFlags(displayId: Int): Int =
        buildStartAppFlags(defaultExcludeFromRecents(displayId))

    internal fun buildAmStartArgs(intentUri: String, displayId: Int): Array<String> =
        if (shouldSetLaunchDisplayId(displayId)) {
            arrayOf("am", "start", "--display", displayId.toString(), intentUri)
        } else {
            arrayOf("am", "start", intentUri)
        }

    internal fun executeMoveTaskToPrimaryAndVerify(
        targetPackage: String,
        moveTask: (String, Int) -> Boolean,
        isOnPrimary: (String) -> Boolean,
        sleepMs: (Long) -> Unit,
        nowMs: () -> Long,
        settleTimeoutMs: Long = PRIMARY_MIGRATE_SETTLE_TIMEOUT_MS,
        pollIntervalMs: Long = PRIMARY_MIGRATE_POLL_INTERVAL_MS,
    ): Boolean {
        if (!moveTask(targetPackage, Display.DEFAULT_DISPLAY)) {
            return false
        }
        val deadline = nowMs() + settleTimeoutMs.coerceAtLeast(0L)
        while (true) {
            if (isOnPrimary(targetPackage)) {
                return true
            }
            val remaining = deadline - nowMs()
            if (remaining <= 0L) {
                return false
            }
            sleepMs(minOf(pollIntervalMs.coerceAtLeast(1L), remaining))
        }
    }

    internal fun executeStartAppOnPrimaryDisplay(
        packageSpec: String,
        targetPackage: String,
        forceStop: Boolean,
        runningDisplayId: Int?,
        activeVirtualDisplayId: Int,
        moveToPrimaryAndVerify: (String) -> Boolean,
        startAppOnPrimary: (packageSpec: String, forceStop: Boolean) -> Boolean,
        logInfo: (String) -> Unit = Ln::i,
        logWarn: (String) -> Unit = Ln::w,
    ): Boolean = executeStartAppOnPrimaryDisplayDetailed(
        packageSpec = packageSpec,
        targetPackage = targetPackage,
        forceStop = forceStop,
        runningDisplayId = runningDisplayId,
        activeVirtualDisplayId = activeVirtualDisplayId,
        moveToPrimaryAndVerify = moveToPrimaryAndVerify,
        startAppOnPrimary = { spec, force ->
            if (startAppOnPrimary(spec, force)) AppStartResult.STARTED else AppStartResult.ACTIVITY_FAILED
        },
        logInfo = logInfo,
        logWarn = logWarn,
    ) == AppStartResult.STARTED

    internal fun executeStartAppOnPrimaryDisplayDetailed(
        packageSpec: String,
        targetPackage: String,
        forceStop: Boolean,
        runningDisplayId: Int?,
        activeVirtualDisplayId: Int,
        moveToPrimaryAndVerify: (String) -> Boolean,
        startAppOnPrimary: (packageSpec: String, forceStop: Boolean) -> AppStartResult,
        logInfo: (String) -> Unit = Ln::i,
        logWarn: (String) -> Unit = Ln::w,
    ): AppStartResult {
        val stuckOnVirtualDisplay = when {
            runningDisplayId != null -> runningDisplayId > Display.DEFAULT_DISPLAY
            else -> activeVirtualDisplayId > Display.DEFAULT_DISPLAY
        }
        if (!stuckOnVirtualDisplay) {
            return startAppOnPrimary(packageSpec, forceStop)
        }
        logInfo(
            "startAppOnPrimaryDisplay: $targetPackage is still on virtual display " +
                "(running=$runningDisplayId, activeVd=$activeVirtualDisplayId), migrating to Display #0",
        )
        if (moveToPrimaryAndVerify(targetPackage)) {
            logInfo("startAppOnPrimaryDisplay: $targetPackage migrated to Display #0, bringing to front")
            return startAppOnPrimary(packageSpec, false)
        }
        logWarn(
            "startAppOnPrimaryDisplay: migration failed for $targetPackage, " +
                "falling back to cold start on Display #0",
        )
        return startAppOnPrimary(packageSpec, true)
    }

    private val activityTaskManager by lazy {
        runCatching {
            val binder = Class.forName("android.os.ServiceManager")
                .getDeclaredMethod("getService", String::class.java)
                .invoke(null, "activity_task")
            Class.forName("android.app.IActivityTaskManager\$Stub")
                .getMethod("asInterface", IBinder::class.java)
                .invoke(null, binder)
        }.onFailure { Ln.w("activityTaskManager: reflection failed", it) }.getOrNull()
    }

    // API 31+: moveRootTaskToDisplay；API 29/30: moveStackToDisplay
    private val moveTaskToDisplayMethod by lazy {
        val atm = activityTaskManager ?: return@lazy null
        sequenceOf("moveRootTaskToDisplay", "moveStackToDisplay").firstNotNullOfOrNull { name ->
            runCatching {
                atm.javaClass.getMethod(name, Int::class.javaPrimitiveType, Int::class.javaPrimitiveType)
            }.getOrNull()
        } ?: run {
            Ln.w("moveTaskToDisplayMethod: no candidate method found")
            null
        }
    }

    // API 31+: setFocusedRootTask；API 29/30: setFocusedStack
    private val setFocusedRootTaskMethod by lazy {
        val atm = activityTaskManager ?: return@lazy null
        sequenceOf("setFocusedRootTask", "setFocusedStack").firstNotNullOfOrNull { name ->
            runCatching {
                atm.javaClass.getMethod(name, Int::class.javaPrimitiveType)
            }.getOrNull()
        } ?: run {
            Ln.w("setFocusedRootTaskMethod: no candidate method found")
            null
        }
    }

    private fun moveTaskViaAmCommand(taskId: Int, displayId: Int): Boolean {
        return try {
            val args = arrayOf("am", "display", "move-stack", taskId.toString(), displayId.toString())
            Ln.i("moveTaskViaAmCommand: exec: ${args.joinToString(" ")}")
            val process = Runtime.getRuntime().exec(args)
            val exitCode = process.waitFor()
            val stderr = process.errorStream.bufferedReader().use { it.readText() }.trim()
            if (stderr.isNotEmpty()) Ln.w("moveTaskViaAmCommand: am stderr: $stderr")
            if (exitCode != 0) {
                Ln.w("moveTaskViaAmCommand: am exited with code $exitCode")
                return false
            }
            true
        } catch (e: Exception) {
            Ln.e("moveTaskViaAmCommand: am command failed", e)
            false
        }
    }

    private val taskDisplayIdField by lazy { taskInfoField("displayId") }

    // 14 起有公开的 isVisible()，之前只能读隐藏字段
    private val taskVisibleField by lazy { taskInfoField("isVisible") }

    private val visibilityReadable: Boolean
        get() = Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE || taskVisibleField != null

    private fun taskInfoField(name: String): java.lang.reflect.Field? = runCatching {
        var cls: Class<*>? = ActivityManager.RunningTaskInfo::class.java
        var field: java.lang.reflect.Field? = null
        while (cls != null && field == null) {
            field = runCatching { cls.getDeclaredField(name) }.getOrNull()
            cls = cls.superclass
        }
        field?.also { it.isAccessible = true }
    }.onFailure { Ln.w("taskInfoField($name): reflection failed", it) }.getOrNull()

    private fun getTaskDisplayId(task: ActivityManager.RunningTaskInfo): Int =
        runCatching { taskDisplayIdField?.getInt(task) ?: -1 }.getOrDefault(-1)

    private fun isTaskVisible(task: ActivityManager.RunningTaskInfo): Boolean =
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.UPSIDE_DOWN_CAKE) {
            task.isVisible
        } else {
            runCatching { taskVisibleField?.getBoolean(task) == true }.getOrDefault(false)
        }

    private fun startViaAmCommand(intent: Intent, displayId: Int): Boolean {
        try {
            val intentUri = intent.toUri(Intent.URI_INTENT_SCHEME)
            val args = buildAmStartArgs(intentUri, displayId)
            Ln.i("startViaAmCommand: displayId=$displayId, exec: ${args.joinToString(" ")}")
            val process = Runtime.getRuntime().exec(args)
            val exitCode = process.waitFor()
            // am start 输出量极小（远小于管道缓冲），先 waitFor 再读不会死锁
            val stdout = process.inputStream.bufferedReader().use { it.readText() }.trim()
            val stderr = process.errorStream.bufferedReader().use { it.readText() }.trim()
            if (stdout.isNotEmpty()) Ln.i("startViaAmCommand: am stdout: $stdout")
            if (stderr.isNotEmpty()) Ln.w("startViaAmCommand: am stderr: $stderr")
            if (exitCode != 0) {
                Ln.w("startViaAmCommand: am exited with code $exitCode")
                return false
            }
            Ln.i("startViaAmCommand: success (exitCode=0)")
            return true
        } catch (e: Exception) {
            Ln.e("startViaAmCommand: am command fallback failed", e)
            return false
        }
    }

    // ── RES-01 目标窗口归属与可得边界核验（绝不用 App WindowMetrics 或请求宽高冒充游戏窗口） ──

    const val MISMATCH_INVALID_TARGET_DISPLAY = "INVALID_TARGET_DISPLAY_ID"
    const val MISMATCH_TARGET_ON_MAIN_DISPLAY = "TARGET_ON_MAIN_DISPLAY"
    const val MISMATCH_TARGET_ON_OTHER_DISPLAY = "TARGET_ON_OTHER_DISPLAY"
    const val MISMATCH_TARGET_NOT_FOUND = "TARGET_NOT_FOUND"
    const val MISMATCH_TARGET_NOT_VISIBLE = "TARGET_NOT_VISIBLE"

    const val UNKNOWN_API_BELOW_Q = "API_BELOW_Q"
    const val UNKNOWN_TASK_INFO_UNAVAILABLE = "TASK_INFO_UNAVAILABLE"
    const val UNKNOWN_BOUNDS_UNOBSERVABLE = "TARGET_WINDOW_BOUNDS_UNOBSERVABLE"

    enum class WindowBoundsSource(val wire: String) {
        TASK_CONFIGURATION("task_configuration"),
        DUMPSYS_WINDOW("dumpsys_window"),
        UNAVAILABLE("unavailable"),
    }

    enum class ObservationConfidence(val wire: String) {
        HIGH("high"),
        MEDIUM("medium"),
        LOW("low"),
        NONE("none"),
    }

    data class RawTargetWindowObservation(
        val observedDisplayId: Int?,
        val taskId: Int?,
        val targetVisible: Boolean?,
        val bounds: WindowBoundsRect?,
        val boundsSource: WindowBoundsSource,
        val taskNotFound: Boolean = false,
        val unknownReason: String? = null,
    )

    data class TargetWindowVerification(
        val targetPackage: String,
        val expectedDisplayId: Int,
        val observedDisplayId: Int?,
        val taskId: Int?,
        val targetVisible: Boolean?,
        val bounds: WindowBoundsRect?,
        val boundsSource: WindowBoundsSource,
        val confidence: ObservationConfidence,
        val matched: Boolean,
        val mismatchReason: String?,
        val unknownReason: String?,
    )

    /**
     * 严格核验目标应用是否运行在指定后台虚拟屏 [virtualDisplayId] 上：
     * 仅在 `virtualDisplayId > 0` 且 `getRunningDisplayId == virtualDisplayId` 时返回 true，
     * `null`（不可观测）与 `DISPLAY_NO_TASK` 绝不宽松放行。
     */
    @JvmStatic
    fun isAppStrictlyOnVirtualDisplay(packageName: String, virtualDisplayId: Int): Boolean {
        if (packageName.isBlank()) return false
        return isStrictlyOnVirtualDisplay(getRunningDisplayId(packageName), virtualDisplayId)
    }

    internal fun isStrictlyOnVirtualDisplay(runningDisplayId: Int?, virtualDisplayId: Int): Boolean =
        virtualDisplayId > Display.DEFAULT_DISPLAY && runningDisplayId == virtualDisplayId

    /**
     * 核验目标包/任务/可见窗口所在的 displayId 与可得窗口 bounds。
     * 获取不到目标窗口边界时如实返回 `bounds = null` + `unknownReason`，绝不用 App 自身 WindowMetrics 或请求尺寸冒充。
     */
    @JvmStatic
    fun verifyTargetWindow(
        packageName: String,
        expectedDisplayId: Int,
        includeDumpsysFallback: Boolean = false,
    ): TargetWindowVerification {
        val targetPackage = packageNameOf(packageName)
        if (expectedDisplayId <= Display.DEFAULT_DISPLAY) {
            return verifyTargetWindowSnapshot(
                targetPackage = targetPackage,
                expectedDisplayId = expectedDisplayId,
                observation = RawTargetWindowObservation(
                    observedDisplayId = null,
                    taskId = null,
                    targetVisible = null,
                    bounds = null,
                    boundsSource = WindowBoundsSource.UNAVAILABLE,
                ),
            )
        }
        if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q || taskDisplayIdField == null) {
            val dumpsysBounds = if (includeDumpsysFallback) {
                queryDumpsysWindowBounds(targetPackage, expectedDisplayId)
            } else {
                null
            }
            return verifyTargetWindowSnapshot(
                targetPackage = targetPackage,
                expectedDisplayId = expectedDisplayId,
                observation = RawTargetWindowObservation(
                    observedDisplayId = null,
                    taskId = null,
                    targetVisible = null,
                    bounds = dumpsysBounds,
                    boundsSource = if (dumpsysBounds != null) WindowBoundsSource.DUMPSYS_WINDOW else WindowBoundsSource.UNAVAILABLE,
                    unknownReason = if (Build.VERSION.SDK_INT < Build.VERSION_CODES.Q) UNKNOWN_API_BELOW_Q else UNKNOWN_TASK_INFO_UNAVAILABLE,
                ),
            )
        }

        val observation = runCatching {
            val task = findRecentTask(targetPackage)
            if (task == null) {
                RawTargetWindowObservation(
                    observedDisplayId = null,
                    taskId = null,
                    targetVisible = null,
                    bounds = null,
                    boundsSource = WindowBoundsSource.UNAVAILABLE,
                    taskNotFound = true,
                )
            } else {
                val obsDisplayId = getTaskDisplayId(task).takeIf { it >= 0 }
                @Suppress("DEPRECATION")
                val tid = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) task.taskId else task.id
                val visible = if (visibilityReadable) isTaskVisible(task) else null
                var bounds = extractTaskWindowBounds(task)
                var source = if (bounds != null) WindowBoundsSource.TASK_CONFIGURATION else WindowBoundsSource.UNAVAILABLE
                if (bounds == null && includeDumpsysFallback && obsDisplayId == expectedDisplayId) {
                    bounds = queryDumpsysWindowBounds(targetPackage, expectedDisplayId)
                    if (bounds != null) source = WindowBoundsSource.DUMPSYS_WINDOW
                }
                RawTargetWindowObservation(
                    observedDisplayId = obsDisplayId,
                    taskId = tid,
                    targetVisible = visible,
                    bounds = bounds,
                    boundsSource = source,
                    unknownReason = if (bounds == null) UNKNOWN_BOUNDS_UNOBSERVABLE else null,
                )
            }
        }.onFailure {
            Ln.w("verifyTargetWindow($targetPackage) failed", it)
        }.getOrElse {
            RawTargetWindowObservation(
                observedDisplayId = null,
                taskId = null,
                targetVisible = null,
                bounds = null,
                boundsSource = WindowBoundsSource.UNAVAILABLE,
                unknownReason = UNKNOWN_TASK_INFO_UNAVAILABLE,
            )
        }

        return verifyTargetWindowSnapshot(targetPackage, expectedDisplayId, observation)
    }

    /** 纯逻辑目标窗口归属与边界核验，供 JVM 单测直接覆盖错屏、主屏 0 与缺失边界场景 */
    internal fun verifyTargetWindowSnapshot(
        targetPackage: String,
        expectedDisplayId: Int,
        observation: RawTargetWindowObservation,
    ): TargetWindowVerification {
        fun result(
            observedDisplayId: Int? = observation.observedDisplayId,
            taskId: Int? = observation.taskId,
            targetVisible: Boolean? = observation.targetVisible,
            bounds: WindowBoundsRect? = null,
            boundsSource: WindowBoundsSource = WindowBoundsSource.UNAVAILABLE,
            confidence: ObservationConfidence = ObservationConfidence.NONE,
            matched: Boolean = false,
            mismatchReason: String? = null,
            unknownReason: String? = null,
        ) = TargetWindowVerification(
            targetPackage = targetPackage,
            expectedDisplayId = expectedDisplayId,
            observedDisplayId = observedDisplayId,
            taskId = taskId,
            targetVisible = targetVisible,
            bounds = bounds,
            boundsSource = boundsSource,
            confidence = confidence,
            matched = matched,
            mismatchReason = mismatchReason,
            unknownReason = unknownReason,
        )

        if (expectedDisplayId <= Display.DEFAULT_DISPLAY) {
            return result(mismatchReason = MISMATCH_INVALID_TARGET_DISPLAY)
        }
        if (observation.taskNotFound) {
            return result(
                observedDisplayId = null,
                taskId = null,
                targetVisible = null,
                mismatchReason = MISMATCH_TARGET_NOT_FOUND,
                unknownReason = observation.unknownReason,
            )
        }
        val obsDisplayId = observation.observedDisplayId ?: return result(
            observedDisplayId = null,
            unknownReason = observation.unknownReason ?: UNKNOWN_TASK_INFO_UNAVAILABLE,
        )
        val validBounds = observation.bounds?.takeIf { it.isValid() }
        val source = if (validBounds != null) observation.boundsSource else WindowBoundsSource.UNAVAILABLE

        return when {
            obsDisplayId == Display.DEFAULT_DISPLAY -> result(
                bounds = validBounds,
                boundsSource = source,
                confidence = ObservationConfidence.HIGH,
                mismatchReason = MISMATCH_TARGET_ON_MAIN_DISPLAY,
            )
            obsDisplayId != expectedDisplayId -> result(
                bounds = validBounds,
                boundsSource = source,
                confidence = ObservationConfidence.HIGH,
                mismatchReason = MISMATCH_TARGET_ON_OTHER_DISPLAY,
            )
            observation.targetVisible == false -> result(
                targetVisible = false,
                bounds = validBounds,
                boundsSource = source,
                confidence = ObservationConfidence.HIGH,
                mismatchReason = MISMATCH_TARGET_NOT_VISIBLE,
            )
            else -> result(
                bounds = validBounds,
                boundsSource = source,
                confidence = if (validBounds != null && observation.targetVisible == true) {
                    ObservationConfidence.HIGH
                } else {
                    ObservationConfidence.MEDIUM
                },
                matched = true,
                unknownReason = if (validBounds == null) observation.unknownReason ?: UNKNOWN_BOUNDS_UNOBSERVABLE else null,
            )
        }
    }

    private val taskConfigurationField by lazy { taskInfoField("configuration") }

    /** 从 RunningTaskInfo.configuration.windowConfiguration 读取目标任务可得窗口边界（非 App 自身 WindowMetrics） */
    private fun extractTaskWindowBounds(task: ActivityManager.RunningTaskInfo): WindowBoundsRect? = runCatching {
        val cfg = taskConfigurationField?.get(task) ?: return null
        val wcField = cfg.javaClass.getDeclaredField("windowConfiguration").apply { isAccessible = true }
        val wc = wcField.get(cfg) ?: return null
        val rect = runCatching { wc.javaClass.getMethod("getBounds").invoke(wc) as? Rect }.getOrNull()
            ?: runCatching { wc.javaClass.getMethod("getAppBounds").invoke(wc) as? Rect }.getOrNull()
            ?: return null
        WindowBoundsRect(rect.left, rect.top, rect.right, rect.bottom).takeIf { it.isValid() }
    }.getOrNull()

    private fun queryDumpsysWindowBounds(targetPackage: String, targetDisplayId: Int): WindowBoundsRect? = runCatching {
        val out = Command.execReadOutput("dumpsys", "window", "windows")
        parseDumpsysWindowBounds(out, targetPackage, targetDisplayId)
    }.onFailure { Ln.w("queryDumpsysWindowBounds failed: ${it.message}") }.getOrNull()

    /**
     * 解析 `dumpsys window windows` 输出，仅匹配属于 [targetPackage] 且位于 [targetDisplayId] 的窗口 frame。
     * 忽略主屏 0 及其他应用窗口；匹配不到返回 null，绝不拼凑默认值。
     */
    internal fun parseDumpsysWindowBounds(
        dumpsysOutput: String,
        targetPackage: String,
        targetDisplayId: Int,
    ): WindowBoundsRect? {
        if (dumpsysOutput.isBlank() || targetPackage.isBlank() || targetDisplayId <= Display.DEFAULT_DISPLAY) return null
        val blocks = dumpsysOutput.split(WINDOW_BLOCK_SPLIT_REGEX)
        val escapedPkg = Regex.escape(targetPackage)
        val pkgRegex = Regex("""(?<![\w.])$escapedPkg(?=[/:\s}])""")
        val displayRegex = Regex("""\bmDisplayId=$targetDisplayId\b""")
        var fallbackCandidate: WindowBoundsRect? = null

        for (block in blocks) {
            val headerEnd = block.indexOf('\n').let { if (it < 0) block.length else it }
            val header = block.substring(0, headerEnd)
            if (!pkgRegex.containsMatchIn(header)) continue
            if (!displayRegex.containsMatchIn(block)) continue

            val rectMatch = FRAME_RECT_REGEX.find(block) ?: CONTAINING_RECT_REGEX.find(block) ?: continue
            val rect = WindowBoundsRect(
                left = rectMatch.groupValues[1].toIntOrNull() ?: continue,
                top = rectMatch.groupValues[2].toIntOrNull() ?: continue,
                right = rectMatch.groupValues[3].toIntOrNull() ?: continue,
                bottom = rectMatch.groupValues[4].toIntOrNull() ?: continue,
            )
            if (!rect.isValid()) continue

            val explicitlyHidden = block.contains("mViewVisibility=0x8") || block.contains("isOnScreen=false")
            if (!explicitlyHidden) return rect
            if (fallbackCandidate == null) fallbackCandidate = rect
        }
        return fallbackCandidate
    }

    private val WINDOW_BLOCK_SPLIT_REGEX = Regex("""(?m)(?=^\s*Window #\d+\s)""")
    private val FRAME_RECT_REGEX = Regex("""\b(?:mFrame|frame)=\[(\d+),(\d+)]\[(\d+),(\d+)]""")
    private val CONTAINING_RECT_REGEX = Regex("""\bcontaining=\[(\d+),(\d+)]\[(\d+),(\d+)]""")
}
