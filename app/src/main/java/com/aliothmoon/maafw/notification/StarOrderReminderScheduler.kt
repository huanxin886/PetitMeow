package com.aliothmoon.maafw.notification

import android.media.AudioManager
import android.media.ToneGenerator
import androidx.compose.runtime.Immutable
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.currentCoroutineContext
import kotlinx.coroutines.delay
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.collectLatest
import kotlinx.coroutines.isActive
import kotlinx.coroutines.launch
import timber.log.Timber
import java.time.ZoneId

/** #632 星订单整点提醒只读运行状态。 */
@Immutable
data class StarOrderReminderState(
    val enabled: Boolean = false,
    val muted: Boolean = false,
    val externalNotifyEnabled: Boolean = true,
    val nextTriggerEpochMs: Long? = null,
    val lastFiredHourEpoch: Long? = null,
)

/** 单次整点触发窗口判定结果。 */
internal sealed interface StarOrderTickDecision {
    /** 命中有效整点窗口（允许提前 ≤5s 误差，延迟 <60s），携带整点小时序号。 */
    data class Fire(val hourEpoch: Long) : StarOrderTickDecision

    /** 本整点已触发过（去重）。 */
    data object AlreadyFired : StarOrderTickDecision

    /** 超过 60s 过期窗口，跳过推送避免恢复运行后补发旧提醒。 */
    data object SkipStale : StarOrderTickDecision

    /** 尚未进入整点窗口。 */
    data class Wait(val delayMs: Long) : StarOrderTickDecision
}

/**
 * #632 星订单整点提醒独立调度器（默认关闭，无需连接游戏控制器）。
 *
 * - 每个整点本机双响提示（静音开关仅影响本机声音与通知频道，不影响外部通知）；
 * - 复用已启用的外部自动通知渠道（QQ 机器人、微信 ClawBot、Webhook 等），使用 `STAR_ORDER` 事件类型；
 * - 允许时钟比整点提前至多 5 秒触发；延迟达到 60 秒即跳过推送，绝不补发过时提醒；
 * - 触发前二次复核开关状态与策略修订号；关闭或停机时立即取消定时器协程。
 */
class StarOrderReminderScheduler(
    private val settingsManager: NotificationSettingsManager,
    private val eventNotifier: RunEventNotifier,
    private val externalService: ExternalNotificationService,
    private val renderText: (UiText) -> String,
    private val appScope: CoroutineScope,
    private val policyRevisions: NotificationPolicyRevisionStore? = null,
    private val clock: () -> Long = System::currentTimeMillis,
    private val zoneId: () -> ZoneId = ZoneId::systemDefault,
    private val playLocalChime: suspend () -> Unit = ::playDefaultDualChime,
) {
    private val _state = MutableStateFlow(StarOrderReminderState())
    val state: StateFlow<StarOrderReminderState> = _state.asStateFlow()

    private var watchJob: Job? = null
    private var timerJob: Job? = null
    @Volatile
    private var lastFiredHourEpoch: Long? = null

    fun startWatching() {
        if (watchJob != null) return
        watchJob = appScope.launch {
            settingsManager.settings.collectLatest { settings ->
                val enabled = settings.starOrderReminderEnabled.toPrefBoolean()
                val muted = settings.starOrderReminderMuted.toPrefBoolean()
                val externalEnabled = settings.starOrderExternalNotifyEnabled.toPrefBoolean(default = true)

                timerJob?.cancel()
                timerJob = null

                if (!enabled) {
                    _state.value = StarOrderReminderState(
                        enabled = false,
                        muted = muted,
                        externalNotifyEnabled = externalEnabled,
                        nextTriggerEpochMs = null,
                        lastFiredHourEpoch = lastFiredHourEpoch,
                    )
                    return@collectLatest
                }

                val nowMs = clock()
                _state.value = StarOrderReminderState(
                    enabled = true,
                    muted = muted,
                    externalNotifyEnabled = externalEnabled,
                    nextTriggerEpochMs = nextHourEpochMs(nowMs, lastFiredHourEpoch),
                    lastFiredHourEpoch = lastFiredHourEpoch,
                )
                timerJob = launch { runHourlyLoop() }
            }
        }
    }

    fun stop() {
        watchJob?.cancel()
        watchJob = null
        timerJob?.cancel()
        timerJob = null
        _state.value = _state.value.copy(enabled = false, nextTriggerEpochMs = null)
    }

    /** 手动评估一次当前时钟并按需派发，供生产循环与离线单元测试直接验证。 */
    internal suspend fun checkAndFireIfDue(nowMs: Long = clock()): Boolean {
        val current = settingsManager.current()
        if (!current.starOrderReminderEnabled.toPrefBoolean()) return false
        val revBefore = policyRevisions?.current?.starOrderRev

        val decision = evaluateTick(nowMs, lastFiredHourEpoch)
        if (decision !is StarOrderTickDecision.Fire) {
            return false
        }
        val hourEpoch = decision.hourEpoch

        // 触发前二次复核开关与策略修订号，避免关闭/切配置瞬间误发
        val latest = settingsManager.current()
        if (!latest.starOrderReminderEnabled.toPrefBoolean()) return false
        if (revBefore != null && policyRevisions.current.starOrderRev != revBefore) return false
        val elapsedAfterTopOfHour = nowMs - (hourEpoch * HOUR_MS)
        if (elapsedAfterTopOfHour >= STALE_CUTOFF_MS) return false

        // #1268 多段跨午夜免打扰判定：命中静默时段时抑制本机与外部推送
        val options = StarOrderFishingOptions.fromSettings(latest)
        if (options.isSilentAtEpochMs(hourEpoch * HOUR_MS, zoneId())) {
            lastFiredHourEpoch = hourEpoch
            _state.value = _state.value.copy(
                nextTriggerEpochMs = (hourEpoch + 1L) * HOUR_MS,
                lastFiredHourEpoch = hourEpoch,
            )
            return false
        }

        lastFiredHourEpoch = hourEpoch
        val muted = latest.starOrderReminderMuted.toPrefBoolean()
        val externalEnabled = latest.starOrderExternalNotifyEnabled.toPrefBoolean(default = true)
        val title = renderText(uiTextOf(R.string.star_order_reminder_notify_title))
        val body = renderText(uiTextOf(R.string.star_order_reminder_notify_body))

        eventNotifier.notifyStarOrder(title = title, text = body, muted = muted)
        if (!muted) {
            playLocalChimeSafely()
        }

        // 本机提示音播放后再次复核开关与策略修订号，避免播放窗口内停用仍外发
        val afterChime = settingsManager.current()
        val canPushExternal = externalEnabled &&
            afterChime.starOrderReminderEnabled.toPrefBoolean() &&
            afterChime.starOrderExternalNotifyEnabled.toPrefBoolean(default = true) &&
            (revBefore == null || policyRevisions.current.starOrderRev == revBefore)
        if (canPushExternal) {
            val report = NotificationReport(
                status = NotificationReportStatus.STAR_ORDER,
                statusLabel = ReportLabels.statusLabel(NotificationReportStatus.STAR_ORDER, renderText),
                datePrefix = NotificationReport.datePrefixOf(nowMs),
                title = title,
                summary = body,
                labels = ReportLabels.resolve(renderText),
            )
            externalService.sendReport(report)
        }

        _state.value = _state.value.copy(
            enabled = true,
            muted = muted,
            externalNotifyEnabled = externalEnabled,
            nextTriggerEpochMs = (hourEpoch + 1L) * HOUR_MS,
            lastFiredHourEpoch = hourEpoch,
        )
        return true
    }

    /**
     * #1268 钓鱼巡逻空档查单命中后的纯文本报价推送：
     * - 校验总开关、钓鱼查单开关、免打扰时段、53s 巡逻发布截断窗口、剩余额度与非空过滤结果；
     * - 复用现有 `STAR_ORDER` 通知渠道与本机提醒，不推送截图。
     */
    suspend fun deliverFishingPatrolQuote(
        quote: StarOrderQuote,
        nowMs: Long = clock(),
    ): Boolean {
        val current = settingsManager.current()
        if (!current.starOrderReminderEnabled.toPrefBoolean()) return false
        val options = StarOrderFishingOptions.fromSettings(current)
        if (!options.fishingAutoCheckEnabled) return false
        if (quote.remainingQuota <= 0 || quote.orders.isEmpty()) return false
        val ageMs = nowMs - (quote.hourEpoch * HOUR_MS)
        if (ageMs < -EARLY_SKEW_MS || ageMs >= PATROL_PUBLISH_CUTOFF_MS) return false
        if (options.isSilentAtEpochMs(quote.hourEpoch * HOUR_MS, zoneId())) return false

        val qualified = quote.orders.filter {
            it.hasAcceptButton && it.baseReward in options.minBaseReward..StarOrderFishingOptions.MAX_BASE_REWARD
        }
        if (qualified.isEmpty()) return false

        val filteredQuote = quote.copy(orders = qualified)
        val revBefore = policyRevisions?.current?.starOrderRev
        val title = renderText(uiTextOf(R.string.star_order_reminder_notify_title))
        val body = StarOrderFilterEngine.formatQuoteText(filteredQuote)
        val muted = current.starOrderReminderMuted.toPrefBoolean()
        val externalEnabled = current.starOrderExternalNotifyEnabled.toPrefBoolean(default = true)

        eventNotifier.notifyStarOrder(title = title, text = body, muted = muted)
        if (!muted) {
            playLocalChimeSafely()
        }

        val afterChime = settingsManager.current()
        val canPushExternal = externalEnabled &&
            afterChime.starOrderReminderEnabled.toPrefBoolean() &&
            afterChime.starOrderFishingAutoCheckEnabled.toPrefBoolean(default = false) &&
            afterChime.starOrderExternalNotifyEnabled.toPrefBoolean(default = true) &&
            (revBefore == null || policyRevisions.current.starOrderRev == revBefore)
        if (canPushExternal) {
            val report = NotificationReport(
                status = NotificationReportStatus.STAR_ORDER,
                statusLabel = ReportLabels.statusLabel(NotificationReportStatus.STAR_ORDER, renderText),
                datePrefix = NotificationReport.datePrefixOf(nowMs),
                title = title,
                summary = body,
                labels = ReportLabels.resolve(renderText),
            )
            externalService.sendReport(report)
        }
        return true
    }

    private suspend fun playLocalChimeSafely() {
        try {
            playLocalChime()
        } catch (ce: CancellationException) {
            throw ce
        } catch (e: Exception) {
            Timber.w("StarOrderReminderScheduler: local chime skipped (%s)", e.javaClass.simpleName)
        }
    }

    private suspend fun runHourlyLoop() {
        try {
            while (currentCoroutineContext().isActive) {
                val nowMs = clock()
                when (val decision = evaluateTick(nowMs, lastFiredHourEpoch)) {
                    is StarOrderTickDecision.Fire -> {
                        checkAndFireIfDue(nowMs)
                        // 触发后等待到下一整点
                        val nextTarget = (decision.hourEpoch + 1L) * HOUR_MS
                        val sleepMs = (nextTarget - clock()).coerceAtLeast(MIN_POLL_STEP_MS)
                        delay(sleepMs)
                    }
                    StarOrderTickDecision.AlreadyFired,
                    StarOrderTickDecision.SkipStale,
                    -> {
                        val nextTarget = nextHourEpochMs(nowMs, lastFiredHourEpoch)
                        _state.value = _state.value.copy(nextTriggerEpochMs = nextTarget)
                        val sleepMs = (nextTarget - clock()).coerceAtLeast(MIN_POLL_STEP_MS)
                        delay(sleepMs)
                    }
                    is StarOrderTickDecision.Wait -> {
                        val nextTarget = nextHourEpochMs(nowMs, lastFiredHourEpoch)
                        _state.value = _state.value.copy(nextTriggerEpochMs = nextTarget)
                        delay(decision.delayMs.coerceAtLeast(MIN_POLL_STEP_MS))
                    }
                }
            }
        } catch (ce: CancellationException) {
            throw ce
        }
    }

    companion object {
        const val HOUR_MS: Long = 3_600_000L
        /** 允许时钟比整点提前至多 5 秒触发（#632）。 */
        const val EARLY_SKEW_MS: Long = 5_000L
        /** 超过整点 60 秒后跳过推送，避免休眠/恢复后补发旧提醒（#632）。 */
        const val STALE_CUTOFF_MS: Long = 60_000L
        /** #1268 巡逻查单结果超过本轮 53 秒时限时跳过推送，防止临近整点窗口尾部误发。 */
        const val PATROL_PUBLISH_CUTOFF_MS: Long = 53_000L
        private const val MIN_POLL_STEP_MS: Long = 1_000L

        /** 纯函数整点判定：覆盖提前 ≤5s 误差、60s 过期丢弃与同整点去重。 */
        internal fun evaluateTick(nowMs: Long, lastFiredHourEpoch: Long?): StarOrderTickDecision {
            val currentHourEpoch = nowMs / HOUR_MS
            val offsetInHour = nowMs % HOUR_MS

            // 场景 1：距离下一整点 <= 5s（时钟提前容差）
            val remainingToNextHour = HOUR_MS - offsetInHour
            if (remainingToNextHour <= EARLY_SKEW_MS) {
                val targetHourEpoch = currentHourEpoch + 1L
                return if (lastFiredHourEpoch == targetHourEpoch) {
                    StarOrderTickDecision.AlreadyFired
                } else {
                    StarOrderTickDecision.Fire(targetHourEpoch)
                }
            }

            // 场景 2：整点后 0..59,999ms 有效窗口
            if (offsetInHour < STALE_CUTOFF_MS) {
                return if (lastFiredHourEpoch == currentHourEpoch) {
                    StarOrderTickDecision.AlreadyFired
                } else {
                    StarOrderTickDecision.Fire(currentHourEpoch)
                }
            }

            // 场景 3：整点后 >= 60s（若还没触发过本整点，标记跳过过时；否则正常等待下一整点）
            return if (lastFiredHourEpoch != null && lastFiredHourEpoch >= currentHourEpoch) {
                StarOrderTickDecision.Wait(remainingToNextHour)
            } else if (offsetInHour < STALE_CUTOFF_MS * 2L && lastFiredHourEpoch != currentHourEpoch) {
                // 刚错过 60s 截止线的恢复瞬间，明确返回 SkipStale
                StarOrderTickDecision.SkipStale
            } else {
                StarOrderTickDecision.Wait(remainingToNextHour)
            }
        }

        internal fun nextHourEpochMs(nowMs: Long, lastFiredHourEpoch: Long?): Long {
            val currentHourEpoch = nowMs / HOUR_MS
            val offsetInHour = nowMs % HOUR_MS
            val candidate = if (offsetInHour < STALE_CUTOFF_MS && lastFiredHourEpoch != currentHourEpoch) {
                currentHourEpoch
            } else {
                currentHourEpoch + 1L
            }
            return candidate * HOUR_MS
        }

        /** 本机双响提示音（受静音开关控制，无音频设备时安全降级）。 */
        private suspend fun playDefaultDualChime() {
            val tg = ToneGenerator(AudioManager.STREAM_NOTIFICATION, 75)
            try {
                tg.startTone(ToneGenerator.TONE_PROP_BEEP, 160)
                delay(240L)
                tg.startTone(ToneGenerator.TONE_PROP_BEEP, 160)
                delay(180L)
            } finally {
                try {
                    tg.release()
                } catch (e: RuntimeException) {
                    Timber.w(e, "StarOrderReminderScheduler: ToneGenerator release failed")
                }
            }
        }
    }
}
