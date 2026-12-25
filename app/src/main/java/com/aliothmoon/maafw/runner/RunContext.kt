package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.notification.NotificationRunPermit
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicReference

/** 谁发起的这一轮；决定「需要确认」时有没有人可问 */
sealed interface RunTrigger {
    /** 应用内手动开跑：有确认框可弹 */
    data object Manual : RunTrigger

    /** 悬浮窗手动开跑：人在屏幕前，但悬浮窗里没有确认框 */
    data object Overlay : RunTrigger

    /**
     * [options] 挂在 trigger 上而不是全局设置：这几项都是**逐条规则**的
     * （对齐 MaaMeow 定时编辑页的「高级选项」），而挂载物拿不到策略，只看得见 RunContext
     */
    data class Schedule(
        val strategyId: String,
        val options: ScheduleRunOptions = ScheduleRunOptions(),
    ) : RunTrigger
}

/**
 * 一次发起请求的身份
 *
 * 同一个 id 重复进来直接跳过：AlarmManager 在设备唤醒抖动时会把同一个 PendingIntent
 * 重投一次，没有这道去重就会多跑一轮（第二轮被 RunnerPort 拒，但会多一条失败记账，
 * 用户看着像「响了两次其中一次挂了」）
 *
 * 手动点按每次都是新 id——用户连点两下的去重靠那把投递锁，不靠这个
 */
@JvmInline
value class RunRequestId(val value: String)

/** 一次确认的身份；检查靠它认出「这条问过了，用户点了头」 */
@JvmInline
value class ConfirmToken(val value: String)

/** 定时规则上那几项只对本次触发生效的选项 */
data class ScheduleRunOptions(
    val autoSleepAfterTask: Boolean = false,
    val skipAutoSleepIfAwake: Boolean = true,
    val closeAppAfterTask: Boolean = false,
    /** 跑的时候关掉物理屏（只关不恢复），代替屏保；仅后台模式、且开始时设备没在用 */
    val hardwareScreenOff: Boolean = false,
    /** 跑到头后收起：断开特权进程、关掉界面 */
    val collapseAfterTask: Boolean = false,
    /** 定时窗口截止时刻（epoch ms，支持跨天，如 23:00–02:00）；到点仅停止本轮队列 */
    val scheduledStopAtEpochMs: Long? = null,
)

/**
 * 发起过程中来自用户的两个打断信号
 *
 * 用可轮询的标志而不是取消协程：「立即开始」不是取消，它要让挂载物**提前结束等待并继续**。
 * 两个都置位时以「立即开始」为准——用户最后点的是那个
 */
class RunSignals {

    private val cancel = java.util.concurrent.atomic.AtomicBoolean(false)
    private val startNow = java.util.concurrent.atomic.AtomicBoolean(false)

    val cancelRequested: Boolean get() = cancel.get()
    val startNowRequested: Boolean get() = startNow.get()

    fun requestCancel() = cancel.set(true)
    fun requestStartNow() = startNow.set(true)
}

/**
 * 挂载物向外报「正在做什么」
 *
 * 不进 `SessionUiState`：定时触发时 Activity 多半不在，这条要能落到通知上
 */
fun interface RunProgress {
    fun report(hookId: String, detail: UiText)
}

/**
 * 一轮运行的冻结输入，与 [RunPlan] 同生命周期
 *
 * 条件判断只读它，不许现取外部状态：engage 时开关开着盖了屏保、用户中途关掉，
 * 收尾再去读开关就判成「没开」，屏保永远撤不掉
 *
 * 挂载物自己那份配置不进这里——[RunEnvHook.engage] 只在 Start 时刻跑一次，
 * 在里面读到的就已经是冻结值，捕获进闭包即可；塞进来只会让本类随挂载物数量膨胀
 */
class RunContext(
    val trigger: RunTrigger,
    val runMode: RunMode,
    val plan: RunPlan,
    /** 用户已点头的项；检查靠它跳过自己，否则确认完重跑会再问一遍 */
    val acknowledged: Set<ConfirmToken> = emptySet(),
    /** 会等待的挂载物轮询它；没有打断面的调用方传默认值即可 */
    val signals: RunSignals = RunSignals(),
    /** 会等待的挂载物用它报进度；默认丢弃 */
    val progress: RunProgress = RunProgress { _, _ -> },
    /** 本轮运行日志；单测可传 [DiscardingRunJournal] */
    val journal: RunJournal,
    val executionId: String = UUID.randomUUID().toString(),
    val traceId: String = TraceContext.sanitizeTraceId(plan.traceId) ?: TraceContext.generateTraceId(),
    val spanId: String = TraceContext.sanitizeSpanId(plan.spanId) ?: TraceContext.generateSpanId(),
) {
    /**
     * 本轮被时长上限停下；结局与手动停同为 [ExecutionResult.Cancelled]，收尾靠它把两者分开
     *
     * 本类的运行期写入只有它、[deviceAtStart] 与 [endScreenshot]：到点停发生在 engage 之后，没法冻结在 Start 时刻
     */
    val stoppedAtLimit = AtomicBoolean(false)

    /**
     * 定时触发时唤醒之前的设备状态，由 [IdleProbeHook] 采一次；手动发起与没采到为 null
     *
     * 唤醒之后屏幕永远是亮的，后面读它的挂载物（跑完熄屏、关屏幕电源、屏保让位、解锁失败取证）只能读这份
     */
    val deviceAtStart = AtomicReference<DeviceAtStart?>(null)

    /** 跑完那一刻的画面（JPEG），[CompletionScreenshotHook] 收尾时截、[NotificationHook] 随完成推送发 */
    val endScreenshot = AtomicReference<ByteArray?>(null)

    /**
     * Astra 05-05 运行启动时刻原子冻结的通知与附图许可，由 [NotificationHook] 在 BeforeDispatch 写入，
     * 供 [CompletionScreenshotHook] 抓图前与 [NotificationHook] 收尾发信/发图时做 `start ∩ current` 交集校验。
     */
    val notificationPermit = AtomicReference<NotificationRunPermit?>(null)
}

/** 定时触发唤醒之前的设备状态 */
data class DeviceAtStart(
    val screenOn: Boolean,
    val keyguardLocked: Boolean,
    /** 承接自刚结束且接管空闲设备的排队定时任务（上一轮因有排队跳过息屏/恢复亮屏），本轮仍按无人值守空闲处理 */
    val inheritedIdleHandoff: Boolean = false,
) {
    /** 熄屏、锁屏或承接上一轮排队空闲接力均算没在用：避免队列切换瞬间恢复亮屏导致末轮误判用户在用 */
    val idle: Boolean get() = !screenOn || keyguardLocked || inheritedIdleHandoff
}
