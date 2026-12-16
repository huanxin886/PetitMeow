package com.aliothmoon.maafw

import android.app.Activity
import android.app.Application
import android.os.Bundle
import timber.log.Timber
import java.lang.ref.WeakReference

/**
 * 追踪当前存活的 UI [Activity] 并提供安全的「退回后台」折叠能力。
 *
 * 严禁使用 `ActivityManager.AppTask.finishAndRemoveTask()` 收起界面：该方法会直接移除最近任务卡片并触发
 * `Service.onTaskRemoved()` -> [AppShutdownCoordinator.shutdownForTaskRemoved]，误杀 App 进程与虚拟屏。
 */
object AppTaskCollapseHelper {

    private val lock = Any()
    private val activities = ArrayList<WeakReference<Activity>>()

    private val lifecycleCallbacks = object : Application.ActivityLifecycleCallbacks {
        override fun onActivityCreated(activity: Activity, savedInstanceState: Bundle?) {
            registerActivity(activity)
        }

        override fun onActivityStarted(activity: Activity) = Unit

        override fun onActivityResumed(activity: Activity) {
            registerActivity(activity)
        }

        override fun onActivityPaused(activity: Activity) = Unit

        override fun onActivityStopped(activity: Activity) = Unit

        override fun onActivitySaveInstanceState(activity: Activity, outState: Bundle) = Unit

        override fun onActivityDestroyed(activity: Activity) {
            unregisterActivity(activity)
        }
    }

    /** 在 [MaaFwApp.onCreate] 中注册一次，追踪存活 Activity 引用。 */
    fun install(application: Application) {
        application.registerActivityLifecycleCallbacks(lifecycleCallbacks)
    }

    internal fun registerActivity(activity: Activity) {
        synchronized(lock) {
            activities.removeAll { it.get() == null || it.get() === activity }
            activities.add(WeakReference(activity))
        }
    }

    internal fun unregisterActivity(activity: Activity) {
        synchronized(lock) {
            activities.removeAll { it.get() == null || it.get() === activity }
        }
    }

    /**
     * 将最近活跃的存活 [Activity] 所在任务退至后台（`moveTaskToBack(true)`），不销毁任务、不触发 `onTaskRemoved`。
     *
     * @return 是否成功调用 `moveTaskToBack(true)`；无存活 Activity 时返回 `false` 且不执行任何破坏性操作。
     */
    fun moveAppTaskToBack(): Boolean {
        val target = latestAliveActivity() ?: return false
        return moveTaskToBack(target)
    }

    internal fun moveTaskToBack(activity: Activity): Boolean =
        runCatching { activity.moveTaskToBack(true) }
            .onFailure { Timber.w(it, "AppTaskCollapseHelper: moveTaskToBack failed") }
            .getOrDefault(false)

    private fun latestAliveActivity(): Activity? = synchronized(lock) {
        activities.removeAll { ref ->
            val act = ref.get()
            act == null || act.isFinishing || act.isDestroyed
        }
        activities.lastOrNull()?.get()
    }

    internal fun resetForTest() {
        synchronized(lock) {
            activities.clear()
        }
    }
}
