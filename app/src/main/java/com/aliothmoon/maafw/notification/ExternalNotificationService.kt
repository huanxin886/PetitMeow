package com.aliothmoon.maafw.notification

import com.aliothmoon.maafw.MaaDispatchers
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.notification.provider.DeliveryAbortedByGuardException
import com.aliothmoon.maafw.notification.provider.NotificationProvider
import com.aliothmoon.maafw.notification.provider.NotificationSendResult
import io.github.huanxin886.petitmeow.core.notification.DispatchDecision
import io.github.huanxin886.petitmeow.core.notification.NotificationRateLimiter
import io.github.huanxin886.petitmeow.core.notification.NotificationTemplatePreset
import io.github.huanxin886.petitmeow.core.notification.TaskNotificationTemplateEngine
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Job
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.SharedFlow
import kotlinx.coroutines.flow.asSharedFlow
import kotlinx.coroutines.launch
import kotlinx.coroutines.withTimeoutOrNull
import timber.log.Timber
import java.time.ZoneId
import java.util.concurrent.CopyOnWriteArraySet

/**
 * 把一条消息投给全部已启用的推送渠道
 *
 * 既保留旧的纯文本 `send(title, content, image)` 签名以向后兼容，
 * 也提供结构化 [sendReport] + Astra 05-05 原子许可交集校验路径：
 * 运行启动时通过 [buildRunPermit] 冻结渠道与收件人指纹，投递与二次发图严格执行 `start ∩ current`
 * 交集并透传冻结配置快照，避免运行中改配置导致的串投或二次读盘。
 */
class ExternalNotificationService(
    private val settingsManager: NotificationSettingsManager,
    providerList: List<NotificationProvider>,
    private val scope: CoroutineScope,
    private val secretFingerprintProvider: ((String) -> String)? = null,
    val receiptTracker: ManualTestReceiptTracker = ManualTestReceiptTracker(),
    private val rateLimiter: NotificationRateLimiter? = null,
    private val zoneId: () -> ZoneId = ZoneId::systemDefault,
    private val deviceBatteryProvider: () -> NotificationReport.DeviceBattery? = { null },
) {

    private val providers = providerList.associateBy(NotificationProvider::id)
    private val pendingSends = CopyOnWriteArraySet<Job>()

    fun registeredProviderIds(): Set<String> = providers.keys

    fun currentSecretFingerprint(providerId: String): String =
        secretFingerprintProvider?.invoke(providerId).orEmpty()

    private val _feedbackMessages = MutableSharedFlow<UiText>(extraBufferCapacity = 16)
    val feedbackMessages: SharedFlow<UiText> = _feedbackMessages.asSharedFlow()

    fun send(
        title: String,
        content: String,
        image: NotificationImage? = null,
        logs: List<NotificationLogLine> = emptyList(),
        kind: NotificationKind? = null,
    ) {
        trackOutboundJob(
            scope.launch(MaaDispatchers.IO) {
                dispatchLegacy(title, content, logs = logs, kind = kind, isTest = false, image = image)
            },
        )
    }

    /** 发送结构化报告；带 [permit] 时强制按 Astra 05-05 做 `start ∩ current` 交集校验并透传冻结快照。 */
    fun sendReport(
        report: NotificationReport,
        image: NotificationImage? = null,
        permit: NotificationRunPermit? = null,
    ) {
        trackOutboundJob(
            scope.launch(MaaDispatchers.IO) {
                dispatchReportNow(report = report, isTest = false, image = image, permit = permit)
            },
        )
    }

    /** 等待在途的外发推送结束（关机前冲刷）；超时不抛异常 */
    suspend fun awaitPendingSends(timeoutMs: Long) {
        val snapshot = pendingSends.toList()
        if (snapshot.isEmpty()) return
        withTimeoutOrNull(timeoutMs) {
            snapshot.forEach { it.join() }
        }
    }

    private fun trackOutboundJob(job: Job) {
        pendingSends += job
        job.invokeOnCompletion { pendingSends -= job }
    }

    /** 构造 Astra 05-05 运行期通知许可：按启动时自动推送渠道集合冻结快照与收件人指纹。 */
    fun buildRunPermit(
        runId: String,
        settings: NotificationSettings,
        startedAtMs: Long = System.currentTimeMillis(),
    ): NotificationRunPermit {
        val snapshots = LinkedHashMap<String, ProviderSnapshot>()
        for (id in settings.autoPushProviderIds()) {
            val provider = providers[id] ?: continue
            snapshots[id] = ProviderSnapshot(
                id = id,
                destinationFingerprint = NotificationRunPermit.destinationFingerprint(id, settings, secretFingerprintProvider),
                frozenSettings = settings,
                supportsImage = provider.supportsImage,
            )
        }
        val imageAuthorized = settings.attachScreenshot.toPrefBoolean() &&
            settings.sendOnComplete.toPrefBoolean(default = true) &&
            snapshots.values.any { it.supportsImage }
        return NotificationRunPermit(
            runId = runId,
            startedAtMs = startedAtMs,
            initialSettings = settings,
            initialImageAuthorized = imageAuthorized,
            initialRecipients = snapshots,
            secretFingerprintProvider = secretFingerprintProvider,
        )
    }

    /** 已启用且未暂停自动推送的渠道里有能发图的，截图才有去处 */
    suspend fun hasImageChannel(): Boolean =
        settingsManager.current().autoPushProviderIds().any { providers[it]?.supportsImage == true }

    fun sendTest(title: String, content: String) {
        val report = NotificationReport(
            status = NotificationReportStatus.TEST,
            datePrefix = NotificationReport.datePrefixOf(System.currentTimeMillis()),
            title = title,
            summary = content,
        )
        sendTestReport(report)
    }

    /** 立即测试推送：向所有已启用渠道（含仅暂停自动推送的渠道）发送结构化样例，逐条反馈结果。 */
    fun sendTestReport(report: NotificationReport) {
        scope.launch(MaaDispatchers.IO) {
            dispatchReportNow(report = report, isTest = true, image = null, permit = null)
        }
    }

    internal suspend fun dispatchReportNow(
        report: NotificationReport,
        isTest: Boolean,
        image: NotificationImage? = null,
        permit: NotificationRunPermit? = null,
    ) {
        val baseReport = if (report.deviceBattery != null) {
            report
        } else {
            val sampled = runCatching { deviceBatteryProvider() }.getOrNull()
            if (sampled != null) report.copy(deviceBattery = sampled) else report
        }
        val current = settingsManager.current()
        val policy = current.resolvedUnifiedPolicy()
        val channelEvent = if (!isTest && rateLimiter != null) {
            NotificationEventBridge.toTaskNotificationEvent(baseReport)
        } else {
            null
        }
        val targets: List<DispatchTarget> = when {
            isTest -> {
                val enabledIds = current.enabledProviderIds()
                if (enabledIds.isEmpty()) {
                    _feedbackMessages.tryEmit(uiTextOf(R.string.notification_feedback_no_channel))
                    return
                }
                enabledIds.mapNotNull { id ->
                    val provider = providers[id]
                    if (provider == null) {
                        Timber.w("unknown notification provider: %s", id)
                        return@mapNotNull null
                    }
                    DispatchTarget(
                        id = id,
                        provider = provider,
                        frozenSettings = current,
                        image = image?.takeIf { provider.supportsImage },
                        canAttachImage = null,
                        deliveryGuard = null,
                    )
                }
            }

            permit != null -> {
                val intersected = permit.intersectRecipients(current)
                if (intersected.isEmpty()) return
                intersected.mapNotNull { snap ->
                    val provider = providers[snap.id]
                    if (provider == null) {
                        Timber.w("unknown notification provider: %s", snap.id)
                        return@mapNotNull null
                    }
                    if (channelEvent != null && rateLimiter != null) {
                        val decision = rateLimiter.evaluateChannel(
                            channelId = snap.id,
                            event = channelEvent,
                            policy = policy,
                            recordSent = false,
                        )
                        if (decision !is DispatchDecision.Allow) {
                            Timber.d("notification provider %s skipped by channel policy: %s", snap.id, decision)
                            return@mapNotNull null
                        }
                    }
                    val allowImageNow = image != null &&
                        snap.supportsImage &&
                        permit.canAttachImageFor(snap.id, current)
                    val targetImage = if (allowImageNow) image else null
                    // 二次发图前（如 Telegram sendPhoto / KOOK asset）重新核对交集许可，撤销即刻丢图
                    val imageGuard: (suspend () -> Boolean)? = if (targetImage != null) {
                        { permit.canAttachImageFor(snap.id, settingsManager.current()) }
                    } else {
                        null
                    }
                    // R1 (#1065): 获取 token 前及每次发包/分段前均重检自动推送授权与目标指纹
                    val deliveryGuard = NotificationDeliveryGuard { _ ->
                        val latest = settingsManager.current()
                        snap.id in latest.autoPushProviderIds() &&
                            snap.destinationFingerprint == NotificationRunPermit.destinationFingerprint(
                                snap.id,
                                latest,
                                secretFingerprintProvider,
                            )
                    }
                    DispatchTarget(
                        id = snap.id,
                        provider = provider,
                        frozenSettings = snap.frozenSettings,
                        image = targetImage,
                        canAttachImage = imageGuard,
                        deliveryGuard = deliveryGuard,
                        templateOverride = policy.channelSubscriptions[snap.id]?.templateId
                            ?.takeIf(String::isNotBlank)
                            ?.let(NotificationTemplatePreset::fromWire),
                    )
                }
            }

            else -> {
                val autoIds = current.autoPushProviderIds()
                if (autoIds.isEmpty()) return
                autoIds.mapNotNull { id ->
                    val provider = providers[id]
                    if (provider == null) {
                        Timber.w("unknown notification provider: %s", id)
                        return@mapNotNull null
                    }
                    if (channelEvent != null && rateLimiter != null) {
                        val decision = rateLimiter.evaluateChannel(
                            channelId = id,
                            event = channelEvent,
                            policy = policy,
                            recordSent = false,
                        )
                        if (decision !is DispatchDecision.Allow) {
                            Timber.d("notification provider %s skipped by channel policy: %s", id, decision)
                            return@mapNotNull null
                        }
                    }
                    val snapFp = NotificationRunPermit.destinationFingerprint(
                        providerId = id,
                        settings = current,
                        secretFingerprintProvider = secretFingerprintProvider,
                    )
                    val deliveryGuard = NotificationDeliveryGuard { _ ->
                        val latest = settingsManager.current()
                        id in latest.autoPushProviderIds() &&
                            snapFp == NotificationRunPermit.destinationFingerprint(
                                providerId = id,
                                settings = latest,
                                secretFingerprintProvider = secretFingerprintProvider,
                            )
                    }
                    DispatchTarget(
                        id = id,
                        provider = provider,
                        frozenSettings = current,
                        image = image?.takeIf { provider.supportsImage },
                        canAttachImage = null,
                        deliveryGuard = deliveryGuard,
                        templateOverride = policy.channelSubscriptions[id]?.templateId
                            ?.takeIf(String::isNotBlank)
                            ?.let(NotificationTemplatePreset::fromWire),
                    )
                }
            }
        }

        if (targets.isEmpty()) return

        // R4 (#1076): 仅手动测试会开启新代数并记录回执；自动推送绝不覆写手动测试回执
        val manualTestGeneration = if (isTest) {
            receiptTracker.beginManualTest(targets.map { it.id })
        } else {
            null
        }

        val resolvedZone = zoneId()
        // 各渠道并发发：一个慢或超时不该拖住后面的，带结束截图时每家还要传一两百 KB。结果仍按启用顺序报
        val sent = coroutineScope {
            targets.map { target ->
                val effectiveReport = if (target.templateOverride != null) {
                    NotificationEventBridge.applyTemplate(
                        report = baseReport,
                        policy = policy,
                        templateOverridePreset = target.templateOverride,
                        timingBottlenecks = baseReport.timingBottlenecks,
                        zoneId = resolvedZone,
                    )
                } else {
                    baseReport
                }
                target.id to async { sendOneReport(target, effectiveReport) }
            }.mapNotNull { (id, deferred) ->
                val result = deferred.await() ?: return@mapNotNull null
                // 仅在真正通过 deliveryGuard 并投递成功后提交单渠道冷却，防止拒收或网络失败误锁死冷却期
                if (!isTest && rateLimiter != null && result is NotificationSendResult.Success) {
                    rateLimiter.recordChannelSent(id)
                }
                id to result
            }
        }
        if (manualTestGeneration != null) {
            for ((id, result) in sent) {
                receiptTracker.recordManualTestResult(
                    providerId = id,
                    generation = manualTestGeneration,
                    evidence = result.toEvidence(),
                )
            }
        }
        reportResults(sent, isTest)
    }

    private suspend fun dispatchLegacy(
        title: String,
        content: String,
        logs: List<NotificationLogLine>,
        kind: NotificationKind?,
        isTest: Boolean,
        image: NotificationImage? = null,
    ) {
        val current = settingsManager.current()
        val targetIds = if (isTest) current.enabledProviderIds() else current.autoPushProviderIds()
        if (targetIds.isEmpty()) {
            if (isTest) _feedbackMessages.tryEmit(uiTextOf(R.string.notification_feedback_no_channel))
            return
        }

        val prefixedTitle = "$TITLE_PREFIX $title"
        val sent = coroutineScope {
            targetIds.mapNotNull { id ->
                val provider = providers[id]
                if (provider == null) {
                    Timber.w("unknown notification provider: %s", id)
                    return@mapNotNull null
                }
                id to async { sendOneLegacy(id, provider, prefixedTitle, content, logs, kind, image) }
            }.map { (id, result) -> id to result.await() }
        }
        reportResults(sent, isTest)
    }

    private suspend fun sendOneReport(
        target: DispatchTarget,
        report: NotificationReport,
    ): NotificationSendResult? = try {
        target.provider.send(
            report = report,
            image = target.image,
            frozenSettings = target.frozenSettings,
            canAttachImage = target.canAttachImage,
            deliveryGuard = target.deliveryGuard,
        )
    } catch (ce: CancellationException) {
        throw ce
    } catch (_: DeliveryAbortedByGuardException) {
        Timber.i("notification provider %s aborted by delivery guard", target.id)
        null
    } catch (t: Throwable) {
        Timber.e(t, "notification provider %s threw", target.id)
        NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
    }

    private suspend fun sendOneLegacy(
        id: String,
        provider: NotificationProvider,
        title: String,
        content: String,
        logs: List<NotificationLogLine>,
        kind: NotificationKind?,
        image: NotificationImage?,
    ): NotificationSendResult = runCatching {
        if (logs.isNotEmpty() || kind != null) {
            provider.send(title, content, logs, kind, image)
        } else if (image != null) {
            provider.send(title, content, image)
        } else {
            provider.send(title, content)
        }
    }.getOrElse {
        Timber.e(it, "notification provider %s threw", id)
        NotificationSendResult.Transient(uiTextOf(R.string.notification_err_network))
    }

    private fun reportResults(sent: List<Pair<String, NotificationSendResult>>, isTest: Boolean) {
        for ((id, result) in sent) {
            when (result) {
                NotificationSendResult.Success ->
                    if (isTest) {
                        _feedbackMessages.tryEmit(
                            uiTextOf(R.string.notification_feedback_send_success, id),
                        )
                    }

                is NotificationSendResult.Failed -> {
                    Timber.w("notification provider %s failed", id)
                    emitFailure(id, result.message)
                }

                // 网络抖动只在测试时报：自动推送里报它等于每次断网都弹一次
                is NotificationSendResult.Transient -> {
                    Timber.w("notification provider %s transient failure", id)
                    if (isTest) emitFailure(id, result.message)
                }
            }
        }
    }

    private fun emitFailure(id: String, message: UiText) {
        _feedbackMessages.tryEmit(
            uiTextOf(R.string.common_with_detail, uiTextOf(R.string.notification_feedback_send_failed, id), message),
        )
    }

    private data class DispatchTarget(
        val id: String,
        val provider: NotificationProvider,
        val frozenSettings: NotificationSettings,
        val image: NotificationImage?,
        val canAttachImage: (suspend () -> Boolean)?,
        val deliveryGuard: NotificationDeliveryGuard? = null,
        val templateOverride: NotificationTemplatePreset? = null,
    )

    companion object {
        const val DEFAULT_BRAND = TaskNotificationTemplateEngine.DEFAULT_BRAND

        /** 多个应用共用一条推送渠道时，看得出这条是谁发的 */
        const val TITLE_PREFIX = "[$DEFAULT_BRAND]"
    }
}
