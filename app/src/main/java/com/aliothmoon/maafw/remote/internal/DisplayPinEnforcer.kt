package com.aliothmoon.maafw.remote.internal

import android.annotation.SuppressLint
import android.os.Binder
import android.os.IBinder
import android.os.Parcel
import android.os.SystemClock
import android.view.Display
import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.third.Ln
import kotlinx.coroutines.Job
import kotlinx.coroutines.delay
import kotlinx.coroutines.launch
import java.lang.reflect.Proxy
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicLong
import java.util.concurrent.atomic.AtomicReference

/**
 * 虚拟屏事件驱动强固定器的纯逻辑限流与预算守卫（便于 JVM 单测）：
 * - 在滑动时间窗 [windowMs] 内限制最多执行 [maxAttemptsPerWindow] 次快速拉回，避免与系统 WMS 死循环对抗；
 * - 两次拉回之间至少间隔 [minCooldownMs]，防抖合并同一秒内连发的 TaskStack 回调。
 */
internal class DisplayPinBudget(
    private val minCooldownMs: Long = 800L,
    private val windowMs: Long = 15_000L,
    private val maxAttemptsPerWindow: Int = 4,
) {
    private val attemptTimestamps = ArrayDeque<Long>()
    private var lastAttemptMs: Long = Long.MIN_VALUE

    @Synchronized
    fun tryAcquire(nowMs: Long): Boolean {
        if (lastAttemptMs != Long.MIN_VALUE && nowMs - lastAttemptMs < minCooldownMs) {
            return false
        }
        while (attemptTimestamps.isNotEmpty() && nowMs - attemptTimestamps.first() > windowMs) {
            attemptTimestamps.removeFirst()
        }
        if (attemptTimestamps.size >= maxAttemptsPerWindow) {
            return false
        }
        attemptTimestamps.addLast(nowMs)
        lastAttemptMs = nowMs
        return true
    }

    @Synchronized
    fun reset() {
        attemptTimestamps.clear()
        lastAttemptMs = Long.MIN_VALUE
    }
}

/**
 * 后台虚拟屏事件驱动强固定器：
 * 1. 通过隐藏 `IActivityTaskManager.registerTaskStackListener` 订阅 `onTaskStackChanged` /
 *    `onTaskDisplayChanged` / `onTaskMovedToFront` / `onActivityRestartAttempt` 边缘事件；
 * 2. 一旦检测到目标游戏任务漂移到物理主屏（`Display #0`）或其他屏幕，毫秒级防抖触发
 *    [ActivityUtils.repinAppToDisplay] 强行钉回后台虚拟屏（`displayId > 0`），不等 5s 看门狗轮询；
 * 3. 严格受后台运行状态与代次门控：用户主动「切回主屏手操」或任务停止时立刻注销监听，绝不与用户抢屏。
 */
@SuppressLint("BlockedPrivateApi", "PrivateApi", "DiscouragedPrivateApi")
object DisplayPinEnforcer {

    private const val TAG = "DisplayPinEnforcer"
    private const val LISTENER_DESCRIPTOR = "android.app.ITaskStackListener"
    private const val DEBOUNCE_DELAY_MS = 120L

    private val scope = PrivilegedCoroutineGuard.createGuardedScope(
        tag = "DisplayPinEnforcer",
        dispatcher = MaaDispatchers.IO.limitedParallelism(1),
    )
    private val sessionSeq = AtomicLong(0L)
    private val activeDisplayId = AtomicInteger(Display.INVALID_DISPLAY)
    private val hintedTargetPackage = AtomicReference<String?>(null)
    private val budget = DisplayPinBudget()

    @Volatile
    private var isRunActiveProvider: (() -> Boolean)? = null

    @Volatile
    private var targetPackageProvider: (() -> String?)? = null

    @Volatile
    private var pendingCheckJob: Job? = null

    @Volatile
    private var registeredListener: Any? = null

    /** 在冷启动 `startApp` 时即登记目标包名，不等 `AppWatchdog` 5 秒首拍才认识目标游戏。 */
    fun rememberTargetPackage(packageName: String?) {
        val pkg = packageName?.takeIf(String::isNotBlank) ?: return
        hintedTargetPackage.set(ActivityUtils.packageNameOf(pkg))
    }

    @Synchronized
    fun start(
        displayId: Int,
        isRunActive: () -> Boolean,
        targetPackageProvider: () -> String?,
    ) {
        stop()
        if (displayId <= Display.DEFAULT_DISPLAY) return
        val seq = sessionSeq.incrementAndGet()
        activeDisplayId.set(displayId)
        this.isRunActiveProvider = isRunActive
        this.targetPackageProvider = targetPackageProvider
        budget.reset()
        registerListener(seq)
    }

    @Synchronized
    fun stop() {
        sessionSeq.incrementAndGet()
        activeDisplayId.set(Display.INVALID_DISPLAY)
        isRunActiveProvider = null
        targetPackageProvider = null
        pendingCheckJob?.cancel()
        pendingCheckJob = null
        unregisterListener()
    }

    private fun registerListener(seq: Long) {
        val atm = activityTaskManager ?: return
        val registerMethod = registerTaskStackListenerMethod ?: return
        val triggerCodes = resolveTriggerTransactionCodes()
        if (triggerCodes.isEmpty()) {
            Ln.w("$TAG: no ITaskStackListener transaction codes resolved, skip event pin")
            return
        }

        val binder = object : Binder() {
            init {
                attachInterface(null, LISTENER_DESCRIPTOR)
            }

            override fun onTransact(code: Int, data: Parcel, reply: Parcel?, flags: Int): Boolean {
                if (code !in triggerCodes) {
                    return super.onTransact(code, data, reply, flags)
                }
                runCatching { data.enforceInterface(LISTENER_DESCRIPTOR) }
                scheduleDriftCheck(seq)
                return true
            }
        }

        val proxy = runCatching {
            val iface = Class.forName(LISTENER_DESCRIPTOR)
            Proxy.newProxyInstance(iface.classLoader, arrayOf(iface)) { p, method, args ->
                when (method.name) {
                    "asBinder" -> binder
                    "hashCode" -> System.identityHashCode(p)
                    "equals" -> p === args?.getOrNull(0)
                    "toString" -> TAG
                    else -> null
                }
            }
        }.onFailure {
            Ln.w("$TAG: create ITaskStackListener proxy failed: ${it.javaClass.simpleName}")
        }.getOrNull() ?: return

        val ok = runCatching {
            registerMethod.invoke(atm, proxy)
            true
        }.onFailure {
            Ln.w("$TAG: registerTaskStackListener failed: ${it.javaClass.simpleName}")
        }.getOrDefault(false)

        if (ok) {
            registeredListener = proxy
            Ln.i("$TAG: event-driven display pin active for vd=${activeDisplayId.get()} (codes=$triggerCodes)")
        }
    }

    private fun unregisterListener() {
        val listener = registeredListener ?: return
        registeredListener = null
        val atm = activityTaskManager ?: return
        val unregisterMethod = unregisterTaskStackListenerMethod ?: return
        runCatching {
            unregisterMethod.invoke(atm, listener)
        }.onFailure {
            Ln.w("$TAG: unregisterTaskStackListener failed: ${it.javaClass.simpleName}")
        }
    }

    private fun scheduleDriftCheck(seq: Long) {
        if (sessionSeq.get() != seq) return
        val prev = pendingCheckJob
        if (prev?.isActive == true) return
        pendingCheckJob = scope.launch {
            delay(DEBOUNCE_DELAY_MS)
            if (sessionSeq.get() != seq) return@launch
            PrivilegedCoroutineGuard.runGuardedStep("DisplayPinEnforcer.checkAndPin") {
                checkAndPinIfDrifted(seq)
            }
        }
    }

    private fun checkAndPinIfDrifted(seq: Long) {
        val activeFn = isRunActiveProvider ?: return
        if (!activeFn()) {
            stop()
            return
        }
        val expectedDisplayId = activeDisplayId.get()
        if (expectedDisplayId <= Display.DEFAULT_DISPLAY) return
        if (VirtualDisplayManager.getDisplayId() != expectedDisplayId) return

        val pkg = targetPackageProvider?.invoke()?.takeIf(String::isNotBlank)
            ?: hintedTargetPackage.get()?.takeIf(String::isNotBlank)
            ?: return

        val runningDisplay = runCatching { ActivityUtils.getRunningDisplayId(pkg) }.getOrNull() ?: return
        if (runningDisplay == expectedDisplayId) return
        if (sessionSeq.get() != seq || !activeFn()) return

        val nowMs = SystemClock.elapsedRealtime()
        if (!budget.tryAcquire(nowMs)) {
            Ln.w("$TAG: $pkg drifted to display $runningDisplay, repin throttled by sliding budget")
            return
        }

        Ln.w("$TAG: $pkg drifted to display $runningDisplay (expected vd=$expectedDisplayId), pinning back immediately")
        val ok = runCatching { ActivityUtils.repinAppToDisplay(pkg, expectedDisplayId) }.getOrDefault(false)
        if (ok) {
            Ln.i("$TAG: $pkg pinned back to vd=$expectedDisplayId")
        } else {
            Ln.w("$TAG: immediate repin failed for $pkg -> vd=$expectedDisplayId")
        }
    }

    private val activityTaskManager by lazy {
        runCatching {
            val sm = Class.forName("android.os.ServiceManager")
            val getService = sm.getDeclaredMethod("getService", String::class.java)
            val binder = getService.invoke(null, "activity_task") as? IBinder ?: return@runCatching null
            Class.forName("android.app.IActivityTaskManager\$Stub")
                .getMethod("asInterface", IBinder::class.java)
                .invoke(null, binder)
        }.onFailure { Ln.w("$TAG: activity_task reflection failed: ${it.javaClass.simpleName}") }.getOrNull()
    }

    private val registerTaskStackListenerMethod by lazy {
        runCatching {
            val atm = activityTaskManager ?: return@runCatching null
            val iface = Class.forName(LISTENER_DESCRIPTOR)
            atm.javaClass.getMethod("registerTaskStackListener", iface)
        }.getOrNull()
    }

    private val unregisterTaskStackListenerMethod by lazy {
        runCatching {
            val atm = activityTaskManager ?: return@runCatching null
            val iface = Class.forName(LISTENER_DESCRIPTOR)
            atm.javaClass.getMethod("unregisterTaskStackListener", iface)
        }.getOrNull()
    }

    private fun resolveTriggerTransactionCodes(): Set<Int> {
        val fieldNames = listOf(
            "TRANSACTION_onTaskStackChanged",
            "TRANSACTION_onTaskDisplayChanged",
            "TRANSACTION_onTaskMovedToFront",
            "TRANSACTION_onActivityRestartAttempt",
        )
        return runCatching {
            val stub = Class.forName("$LISTENER_DESCRIPTOR\$Stub")
            fieldNames.mapNotNull { name ->
                runCatching {
                    stub.getDeclaredField(name).apply { isAccessible = true }.getInt(null)
                }.getOrNull()
            }.toSet()
        }.getOrDefault(emptySet())
    }
}
