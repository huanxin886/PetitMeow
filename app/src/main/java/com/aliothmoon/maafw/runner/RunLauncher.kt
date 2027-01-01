package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.BuildConfig
import com.aliothmoon.maafw.R
import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.dataset.DatasetCaptureBus
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.AppLocales
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.i18n.uiTextOf
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.redeem.RedeemCodeRunInjection
import com.aliothmoon.maafw.stats.AlbumProgressBus
import com.aliothmoon.maafw.stats.AlbumProgressStore
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.pi.PiNormalizedConfigResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.io.File
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean
import java.util.concurrent.atomic.AtomicInteger
import java.util.concurrent.atomic.AtomicReference
import kotlinx.coroutines.CancellationException
import kotlinx.coroutines.CoroutineDispatcher
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.Job
import kotlinx.coroutines.NonCancellable
import kotlinx.coroutines.TimeoutCancellationException
import kotlinx.coroutines.async
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.flow.asStateFlow
import kotlinx.coroutines.flow.first
import kotlinx.coroutines.launch
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeout
import kotlinx.coroutines.withTimeoutOrNull
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import timber.log.Timber

/**
 * 执行期间把 app 进程钉住的手段
 *
 * 抽成接口只为让挂载物不必认识 Context、Service 与 PowerManager；
 * 生产实现是 [com.aliothmoon.maafw.service.ForegroundRunKeepAlive]
 */
interface RunKeepAlive {
    fun start()
    fun stop() {}
}

/** [RunLauncher.launch] 的结局；文案由调用方挑，这里只给分类 */
sealed interface RunLaunchResult {
    /** 已受理；进度与终态看 [RunnerPort.state] */
    data object Started : RunLaunchResult

    /** 项目还在加载或加载失败，没有可编译的 Definition */
    data object ProjectNotReady : RunLaunchResult
    data object NoExecutableTasks : RunLaunchResult

    /** 点名要跑的那份运行配置已经被删了 */
    data object ConfigurationMissing : RunLaunchResult
    data class Invalid(val diagnostics: List<Diagnostic>) : RunLaunchResult

    /** RunnerPort 拒绝原因；UiText 随 locale 解析（外壳自产走 resId，底层原文走 uiTextFromFramework） */
    data class Rejected(val reason: UiText, val error: Throwable? = null) : RunLaunchResult

    /** 被某道 [RunPrecheck] 拦下，或 gating 挂载物挂了；[source] 指明是哪一道 */
    data class Blocked(val reason: UiText, val source: BlockSource, val error: Throwable? = null) : RunLaunchResult

    /** 同一个 [RunRequestId] 已经处理过；不是失败，是这次请求本就该被丢掉 */
    data object DuplicateRequest : RunLaunchResult

    /** [WhenBusy.Queue] 等到时限也没轮到 */
    data object QueueTimedOut : RunLaunchResult

    /**
     * 要用户点头。调用方弹框，用户同意后带上 token 重新 [RunLauncher.launch]
     *
     * 只有 [RunTrigger.Manual] 会拿到；定时与悬浮窗没人可问，编排层已把它放行（提醒）或降级成 [Blocked]
     */
    data class NeedsConfirmation(val token: ConfirmToken, val prompt: UiText) : RunLaunchResult
}

/**
 * [RunLaunchResult.Blocked] 拦在哪一道
 *
 * 定时记账、触发日志的「去修复」、没跑起来的通知都要按它分档；[RunLaunchResult.Blocked.reason]
 * 是给人看的，随语言变，不能拿来判断
 */
sealed interface BlockSource {
    /** 投递段被占着：另一次 launch 正在检查或挂载，还没交棒 */
    data object Busy : BlockSource

    /** [RunPrecheck] 的 Block，或没人能点头时降级来的 NeedsConfirmation；[id] 即 [RunPrecheck.id] */
    data class Precheck(val id: String) : BlockSource

    /** gating 挂载物失败；[cause] 分开用户取消（倒计时）与真失败，[id] 即 [RunEnvHook.id] */
    data class Hook(val id: String, val cause: NotRunCause) : BlockSource
}

sealed interface WhenBusy {
    /** 当场报「正在启动中」或由 RunnerPort 拒；上一轮已停、收尾还没走完的，等它收完 */
    data object Reject : WhenBusy

    /** 掐掉在跑的那一轮，等它收尾完再上 */
    data object Preempt : WhenBusy

    /** 等前一轮连收尾都走完再上；[maxWaitMs] 内没轮到就 [RunLaunchResult.QueueTimedOut] */
    data class Queue(val maxWaitMs: Long) : WhenBusy {
        companion object {
            const val PROGRESS_ID = "queue"
        }
    }
}

/**
 * 发起一轮执行的编排：检查 → 改环境 → S1 首触前预检与注戳 → 投递 → 受理后补挂 → 等结束 → 逆序收尾
 *
 * 落在进程级而不是 ViewModel 级：这几步没有一步需要 UI 状态，而定时触发落在 Service 里，
 * 那里既没有 ViewModelStoreOwner 也拿不到 Activity 作用域的 SessionViewModel
 *
 * 阶段的划分依据见 docs/runner-execution.md §5
 */
class RunLauncher(
    private val projectRepository: ProjectRepository,
    private val configurationStore: UserConfigurationStore,
    private val runnerPort: RunnerPort,
    /** 有序；顺序即判定顺序，短路在第一个非 Pass 上 */
    private val prechecks: List<RunPrecheck>,
    private val hooks: List<RunEnvHook>,
    /** 每轮现读，不缓存：用户可能在两轮之间改了运行模式 */
    private val runMode: () -> RunMode,
    /** 收尾要守着整轮，活得比 launch 的调用方久 */
    private val scope: CoroutineScope,
    private val journal: RunJournal,
    /** 没跑起来与整轮失败的原因要写进 app.log；那份文件给人读，资源 id 得先渲染 */
    private val renderText: (UiText) -> String,
    /** 可选补充自定义兑换码 CSV（由 RedeemCodeStore 懒提供），仅当本轮含启用的 PetitRedeemCodes 时按需读取并在内存合并 */
    private val extraRedeemCodes: (suspend () -> String)? = null,
    /** 可选按需兑换码同步/过期过滤/哈希分账号跳过注入器，仅当本轮含启用的 PetitRedeemCodes 时按需触发 */
    private val redeemCodeInjection: (suspend () -> RedeemCodeRunInjection?)? = null,
    /** 可选做菜背包策略提供者，仅当本轮含启用的 PetitAutoCooking 时按需读取并注入螃蟹护栏、保留规则与食材组 */
    private val cookingBackpackState: (suspend () -> CookingBackpackState?)? = null,

    /** 二级优化采集开关（主遥测 + 「帮助我们优化……」均同意时为 true）：关闭时绝不开启采集会话，`@@PETIT:SHOT@@` 直接吞掉 */
    private val datasetCaptureEnabled: () -> Boolean = { false },
    /** Installed PI root provider so RunPlanBuilder can seed base pipeline `custom_action_param` fields before deep-merging. */
    private val piRootProvider: (() -> File?)? = null,
    /** 单次 release 的硬期限；测试可缩小，生产用 [RELEASE_TIMEOUT_MS] */
    private val releaseTimeoutMs: Long = RELEASE_TIMEOUT_MS,
    /** 等上一轮收尾 / 回落 Idle 的硬期限；测试可缩小，生产用 [SETTLE_TIMEOUT_MS] */
    private val settleTimeoutMs: Long = SETTLE_TIMEOUT_MS,
    /**
     * 跑 release 的 dispatcher
     *
     * 必须是调用方之外的线程：Release 里是同步 binder，调用方协程一旦被它卡住就再无机会取消。
     * 测试注入 testDispatcher，让虚拟时间能接管。
     */
    private val releaseDispatcher: CoroutineDispatcher = Dispatchers.IO,
    /** 验收模式纯巡逻硬锁开关：开启时任何 `patrol_only=false` 配置均在首次触控前硬拒绝。 */
    private val requirePatrolOnlyLock: () -> Boolean = { false },
    /** 可选触控后端显示文案（供运行摘要与诊断日志呈现）。 */
    private val touchBackendLabel: (() -> String)? = null,
    /** 可选实际模型显示文案（供运行摘要与诊断日志呈现）。 */
    private val actualModelLabel: (() -> String)? = null,
    /** 单轮队列容错策略提供者（冻结进 RunPlan，运行中改动仅影响下一轮）。 */
    private val queueResilience: () -> QueueResilienceConfig = { QueueResilienceConfig() },
    /** 启动短路与 L4 受控重启自愈策略提供者（冻结进 RunPlan，运行中改动仅影响下一轮）。 */
    private val recoveryPolicy: () -> AppRecoveryPolicyConfig = { AppRecoveryPolicyConfig() },
) {

    /** 只护投递这一段，不护整轮；运行中的第二次 Start 由 RunnerPort 拒 */
    private val gate = Mutex()

    /** 已受理过的请求 id；只留最近若干条，闹钟重投的间隔是秒级，不需要长记忆 */
    private val handled = ArrayDeque<RunRequestId>()

    /** 抢占时要撤掉上一轮的收尾登记，否则旧的自动熄屏会落到新一轮头上 */
    private val settling = AtomicReference<Job?>(null)

    /** 正在投递的 launch 与在 [awaitTurn] 里等着的（排队的定时、等着重解 PI 的）个数 */
    private val waiting = AtomicInteger(0)
    private val _hasWaiters = MutableStateFlow(false)

    /**
     * 后面还有一轮要上；收尾里要断开特权进程、收起界面的挂载物与关机倒计时看它，免得把那一轮要用的连接断掉
     *
     * 投递全程都算，不只等收尾那一下：本轮的检查与挂载期间，上一轮的收尾随时可能正好走到那一项
     */
    val hasWaiters: Boolean get() = waiting.get() > 0

    val hasWaitersFlow: StateFlow<Boolean> = _hasWaiters.asStateFlow()

    private fun enterWaiting() {
        _hasWaiters.value = waiting.incrementAndGet() > 0
    }

    private fun leaveWaiting() {
        _hasWaiters.value = waiting.decrementAndGet() > 0
    }

    /**
     * 关机倒计时走完后尝试独占投递闸门：有新任务排队或在跑时返回 null 放弃关机，
     * 拿到后在 [block] 期间拦住新到达的投递
     */
    suspend fun <T> withShutdownGuard(block: suspend () -> T): T? {
        if (!gate.tryLock()) return null
        return try {
            if (hasWaiters || runnerPort.state.value.phase.isBusy) return null
            block()
        } finally {
            gate.unlock()
        }
    }

    /**
     * @param configurationId null 跑当前激活的那份；定时规则可以指定别的
     * @param requestId 非 null 时做幂等：同一个 id 第二次进来直接 [RunLaunchResult.DuplicateRequest]
     * @param steps 非 null 时把每个挂载物的落点抄一份给调用方，用于记账
     * @param signals 用户的打断面；只有会等待的挂载物（倒计时）读它
     * @param progress 挂载物的进度上报口；调用方决定往哪显示
     * @param range 非 null 时这一轮只跑配置里的一段任务，见 [TaskRange]
     */
    suspend fun launch(
        trigger: RunTrigger,
        acknowledged: Set<ConfirmToken> = emptySet(),
        configurationId: RunConfigurationId? = null,
        requestId: RunRequestId? = null,
        whenBusy: WhenBusy = WhenBusy.Reject,
        steps: RunStepSink? = null,
        signals: RunSignals = RunSignals(),
        progress: RunProgress = RunProgress { _, _ -> },
        range: TaskRange? = null,
    ): RunLaunchResult {
        enterWaiting()
        val result = try {
            dispatch(trigger, acknowledged, configurationId, requestId, whenBusy, steps, signals, progress, range)
        } finally {
            leaveWaiting()
        }
        return result.also { logOutcome(trigger, configurationId, it) }
    }

    /**
     * 启动外部已编排好的 [RunPlan]（如 MCP / AI 调试层临时任务与队列），
     * 完整经过投递闸门 [gate]、S1 首触前配置守卫、[prechecks]、全部 [RunEnvHook]、
     * [PiConfigAckBus] 注戳与熔断、以及 [awaitSettledThenFinalize] 收尾，防止绕过闸门穿透 [whenIdle]。
     */
    suspend fun launchPlan(
        plan: RunPlan,
        trigger: RunTrigger = RunTrigger.Overlay,
        executionId: String? = null,
        acknowledged: Set<ConfirmToken> = emptySet(),
        requestId: RunRequestId? = null,
        whenBusy: WhenBusy = WhenBusy.Reject,
        steps: RunStepSink? = null,
        signals: RunSignals = RunSignals(),
        progress: RunProgress = RunProgress { _, _ -> },
    ): RunLaunchResult {
        enterWaiting()
        val result = try {
            dispatchPrebuiltPlan(
                plan = plan,
                trigger = trigger,
                executionId = executionId,
                acknowledged = acknowledged,
                requestId = requestId,
                whenBusy = whenBusy,
                steps = steps,
                signals = signals,
                progress = progress,
            )
        } finally {
            leaveWaiting()
        }
        return result.also { logOutcome(trigger, plan.runConfigurationId, it) }
    }

    private suspend fun acquireGateForDispatch(
        whenBusy: WhenBusy,
        progress: RunProgress,
    ): RunLaunchResult? {
        if (whenBusy is WhenBusy.Queue) {
            var held = false
            withTimeoutOrNull(whenBusy.maxWaitMs) { awaitTurn(progress); held = true }
            // 超时可能紧贴着拿到闸门触发，块里拿到了 withTimeoutOrNull 照样回 null：按拿到算，否则这把锁永远没人放
            if (!held) return RunLaunchResult.QueueTimedOut
        } else if (!gate.tryLock()) {
            return RunLaunchResult.Blocked(uiTextOf(R.string.msg_launch_in_progress), BlockSource.Busy)
        }
        return null
    }

    private fun loadBasePipelineNodes(
        resourcePaths: List<String>,
        attachResourcePaths: List<String>,
    ): Map<String, JsonObject> = runCatching {
        val piRoot = piRootProvider?.invoke()
        if (piRoot != null && piRoot.isDirectory) {
            val relPaths = resourcePaths + attachResourcePaths
            val dirs = relPaths.map { File(piRoot, it) }
            PiPipelineDeepMerger.loadBasePipelineNodes(dirs)
        } else {
            emptyMap()
        }
    }.getOrDefault(emptyMap())

    private suspend fun dispatchPrebuiltPlan(
        plan: RunPlan,
        trigger: RunTrigger,
        executionId: String?,
        acknowledged: Set<ConfirmToken>,
        requestId: RunRequestId?,
        whenBusy: WhenBusy,
        steps: RunStepSink?,
        signals: RunSignals,
        progress: RunProgress,
    ): RunLaunchResult {
        acquireGateForDispatch(whenBusy, progress)?.let { return it }
        return try {
            if (requestId != null && requestId in handled) {
                Timber.i("duplicate run request, skipping: %s", requestId.value)
                return RunLaunchResult.DuplicateRequest
            }
            if (plan.tasks.isEmpty()) {
                return RunLaunchResult.NoExecutableTasks
            }
            val basePipelineNodes = loadBasePipelineNodes(
                resourcePaths = plan.resource.paths,
                attachResourcePaths = plan.controller.attachResourcePaths,
            )
            val normalizedTasks = if (basePipelineNodes.isNotEmpty()) {
                plan.tasks.map { task ->
                    if (task.pipelineOverrides.isEmpty()) {
                        task
                    } else {
                        task.copy(
                            pipelineOverrides = PiPipelineDeepMerger.mergeWithBaseParams(
                                baseNodes = basePipelineNodes,
                                optionPatches = task.pipelineOverrides,
                            ),
                        )
                    }
                }
            } else {
                plan.tasks
            }
            val preparedPlan = plan.copy(
                tasks = normalizedTasks,
                traceId = TraceContext.sanitizeTraceId(plan.traceId) ?: TraceContext.generateTraceId(),
                spanId = TraceContext.sanitizeSpanId(plan.spanId) ?: TraceContext.generateSpanId(),
            )
            dispatchPreparedPlanLocked(
                plan = preparedPlan,
                trigger = trigger,
                configurationId = preparedPlan.runConfigurationId,
                targetId = null,
                targetRunConfig = null,
                basePipelineNodes = basePipelineNodes,
                executionId = executionId,
                acknowledged = acknowledged,
                requestId = requestId,
                whenBusy = whenBusy,
                steps = steps,
                signals = signals,
                progress = progress,
            )
        } finally {
            gate.unlock()
        }
    }

    private suspend fun dispatch(
        trigger: RunTrigger,
        acknowledged: Set<ConfirmToken>,
        configurationId: RunConfigurationId?,
        requestId: RunRequestId?,
        whenBusy: WhenBusy,
        steps: RunStepSink?,
        signals: RunSignals,
        progress: RunProgress,
        range: TaskRange?,
    ): RunLaunchResult {
        acquireGateForDispatch(whenBusy, progress)?.let { return it }
        try {
            if (requestId != null && requestId in handled) {
                Timber.i("duplicate run request, skipping: %s", requestId.value)
                return RunLaunchResult.DuplicateRequest
            }
            val project = projectRepository.state.value
            if (project !is ProjectState.Ready) return RunLaunchResult.ProjectNotReady

            val rawConfig = configurationStore.data.first()
            // 指定了但已被删：与「配置存在但没有可执行任务」分开报，
            // 否则用户看到「没有可用的任务」会去翻一个根本不存在的配置
            if (configurationId != null && rawConfig.configuration(configurationId) == null) {
                return RunLaunchResult.ConfigurationMissing
            }
            val targetId = configurationId ?: rawConfig.activeConfigurationId
            val targetTasks = targetId?.let { id ->
                val allTasks = rawConfig.configuration(id)?.tasks.orEmpty()
                when (range) {
                    null -> allTasks
                    is TaskRange.From -> allTasks.dropWhile { it.instanceId != range.instanceId }
                    is TaskRange.Only -> allTasks.filter { it.instanceId == range.instanceId }
                }
            }.orEmpty()
            val hasEnabledRedeemTask = targetTasks.any { (range is TaskRange.Only || it.enabled) && it.taskName == REDEEM_TASK_NAME }
            val injectionProvider = redeemCodeInjection
            val redeemInjection = if (hasEnabledRedeemTask && injectionProvider != null) {
                try {
                    injectionProvider()
                } catch (e: CancellationException) {
                    throw e
                } catch (t: Throwable) {
                    Timber.w(t, "redeem code injection failed; falling back to task config")
                    null
                }
            } else {
                null
            }
            val redeemProvider = extraRedeemCodes
            val config = if (hasEnabledRedeemTask && redeemInjection == null && redeemProvider != null) {
                val extraCodes = try {
                    redeemProvider().trim()
                } catch (e: CancellationException) {
                    throw e
                } catch (t: Throwable) {
                    Timber.w(t, "extra redeem codes provider failed; falling back to task config")
                    ""
                }
                mergeExtraRedeemCodes(
                    config = rawConfig,
                    targetId = targetId,
                    extraCsv = extraCodes,
                )
            } else {
                rawConfig
            }
            val controller = project.definition.controller(config.activeControllerName)
            val availableResources = project.definition.resourcesFor(controller)
            val resource = availableResources.firstOrNull { it.name == config.activeResourceName }
                ?: availableResources.firstOrNull()
            val basePipelineNodes = loadBasePipelineNodes(
                resourcePaths = resource?.paths.orEmpty(),
                attachResourcePaths = controller.attachResourcePaths,
            )

            val hasEnabledAutoCookingTask = targetTasks.any { configured ->
                (range is TaskRange.Only || configured.enabled) &&
                    (configured.taskName == RunPlanBuilder.AUTO_COOKING_TASK_ENTRY ||
                        project.definition.task(configured.taskName)?.entry == RunPlanBuilder.AUTO_COOKING_TASK_ENTRY)
            }
            val cookingBackpackProvider = cookingBackpackState
            val resolvedCookingBackpackState = if (hasEnabledAutoCookingTask && cookingBackpackProvider != null) {
                try {
                    cookingBackpackProvider()
                } catch (e: CancellationException) {
                    throw e
                } catch (t: Throwable) {
                    Timber.w(t, "cooking backpack state provider failed; falling back to task config")
                    null
                }
            } else {
                null
            }
            val resilienceCfg = queueResilience()
            val recoveryCfg = recoveryPolicy()
            val runTraceId = TraceContext.generateTraceId()
            val runSpanId = TraceContext.generateSpanId()
            val built = RunPlanBuilder.build(
                project.definition,
                config,
                configurationId,
                clientVersion = BuildConfig.VERSION_NAME,
                clientLanguage = AppLocales.currentProjectTag(),
                range = range,
                basePipelineNodes = basePipelineNodes,
                redeemInjection = redeemInjection,
                albumSyncCheckpoint = AlbumProgressBus.state.value.checkpoint,
                cookingBackpackState = resolvedCookingBackpackState,
                continueOnFailure = resilienceCfg.continueOnFailure,
                maxConsecutiveFailures = resilienceCfg.effectiveMaxConsecutiveFailures,
                autoRelaunchEnabled = recoveryCfg.autoRelaunchEnabled,
                autoRelaunchMaxAttempts = recoveryCfg.effectiveMaxRelaunchAttempts,
                skipStartAppWhenInWorld = recoveryCfg.skipStartAppWhenInWorld,
                autoRelaunchOnUnexpectedTaskFailure = recoveryCfg.autoRelaunchOnUnexpectedTaskFailure,
                autoRelaunchResetAttemptsOnRecovery = recoveryCfg.autoRelaunchResetAttemptsOnRecovery,
                traceId = runTraceId,
                spanId = runSpanId,
            )
            val plan = when (built) {
                RunPlanResult.NoExecutableTasks -> return RunLaunchResult.NoExecutableTasks
                is RunPlanResult.Invalid -> return RunLaunchResult.Invalid(built.diagnostics)
                is RunPlanResult.Success -> built.plan
            }

            return dispatchPreparedPlanLocked(
                plan = plan,
                trigger = trigger,
                configurationId = configurationId,
                targetId = targetId,
                targetRunConfig = config.configuration(targetId),
                basePipelineNodes = basePipelineNodes,
                executionId = null,
                acknowledged = acknowledged,
                requestId = requestId,
                whenBusy = whenBusy,
                steps = steps,
                signals = signals,
                progress = progress,
            )
        } finally {
            gate.unlock()
        }
    }

    private suspend fun dispatchPreparedPlanLocked(
        plan: RunPlan,
        trigger: RunTrigger,
        configurationId: RunConfigurationId?,
        targetId: RunConfigurationId?,
        targetRunConfig: RunConfiguration?,
        basePipelineNodes: Map<String, JsonObject>,
        executionId: String?,
        acknowledged: Set<ConfirmToken>,
        requestId: RunRequestId?,
        whenBusy: WhenBusy,
        steps: RunStepSink?,
        signals: RunSignals,
        progress: RunProgress,
    ): RunLaunchResult {
        val engaged = ArrayDeque<Release>()
        // Accepted 之后远端就开始跑了：取消路径要靠它判断该撤栈还是该交棒收尾
        var accepted = false
        var datasetCaptureStarted = false
        var albumPreScanCaptured = false
        var handedOffToSettling = false
        val hasAlbumSyncTask = plan.tasks.any { task ->
            task.entry == AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY ||
                task.taskName == AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY
        }
        try {
            // S1 L1 首触前硬校验：校验纯巡逻锁、无地图一致、类型范围与实例唯一，违约在 runnerPort.start 之前硬拒绝（0 触控）
            val preflightFailure = verifyPreDispatchConfigGuard(
                plan = plan,
                runConfig = targetRunConfig,
                basePipelineNodes = basePipelineNodes,
                enforcePatrolOnlyLock = requirePatrolOnlyLock(),
            )
            if (preflightFailure != null) {
                return RunLaunchResult.Blocked(
                    reason = uiTextFromFramework("[${preflightFailure.errorCode}] ${preflightFailure.detail}"),
                    source = BlockSource.Precheck(CONFIG_PREFLIGHT_PRECHECK_ID),
                )
            }

            val resolvedExecutionId = executionId?.takeIf { it.isNotBlank() } ?: UUID.randomUUID().toString()
            val ctx = RunContext(
                trigger = trigger,
                runMode = runMode(),
                plan = plan,
                acknowledged = acknowledged,
                signals = signals,
                progress = progress,
                journal = journal,
                executionId = resolvedExecutionId,
            )
            runPrechecks(ctx)?.let { return it }

            // 上一轮已落回 Idle、收尾还在关应用、断特权进程时就 engage，会被它的收尾掐掉。排在检查之后：
            // 进门时还在跑、检查期间才停下的也在这里接住。仍在跑的 Reject 必须早退于 BeforeDispatch 之前，
            // 绝不触碰在跑会话的遥测/日志钩子或误调用 DatasetCaptureBus.end()（[H-06] / Astra 03-02）。
            if (whenBusy == WhenBusy.Preempt) {
                preemptRunning()
            } else if (whenBusy == WhenBusy.Reject && runnerPort.state.value.phase.isBusy) {
                return RunLaunchResult.Rejected(uiTextOf(R.string.msg_reject_already_running))
            } else if (!runnerPort.state.value.phase.isBusy) {
                awaitPreviousSettlement()
            }

            engage(Anchor.BeforeDispatch, ctx, engaged, steps)?.let { halt ->
                finalize(engaged, halt.cause, endDatasetCapture = false)
                return halt.toBlocked()
            }

            val stamps = RunPlanBuilder.buildTaskConfigStamps(
                sessionId = ctx.executionId,
                plan = plan,
                basePipelineNodes = basePipelineNodes,
                requirePatrolOnlyResolver = { task ->
                    resolveRequirePatrolOnly(
                        task = task,
                        runConfig = targetRunConfig,
                        basePipelineNodes = basePipelineNodes,
                        enforcePatrolOnlyLock = requirePatrolOnlyLock(),
                    )
                },
            )
            // 若已由 SqliteRunTelemetryHook 注册，则同步含 basePipelineNodes 的权威 expectsAck/戳记；
            // 若未挂载 Hook（精简测试或无库降级），由编排层兜底注册回执会话以保 L3 熔断生效
            if (PiConfigAckBus.hasSession(ctx.executionId)) {
                PiConfigAckBus.syncSessionStamps(ctx.executionId, stamps)
            } else if (stamps.isNotEmpty()) {
                PiConfigAckBus.registerSessionV2(
                    sessionId = ctx.executionId,
                    stamps = stamps,
                    onEvent = {},
                )
            }
            // 挂接 L3 配置回执硬拒绝熔断：收到 C++ 拒收、错实例、乱序、语义漂移或超时立即异步停机，绝不阻塞同步 Action
            val abortRequested = AtomicBoolean(false)
            PiConfigAckBus.attachHardRejectHandler(ctx.executionId) { event ->
                val code = event.errorCode ?: PiConfigErrorCode.CONFIG_ACK_REJECTED
                Timber.e("Config ACK hard-reject [%s] on %s: %s", code, ctx.executionId, event.reason)
                journal.error(ctx.executionId, formatConfigHardRejectMessage(code, event.reason))
                if (abortRequested.compareAndSet(false, true)) {
                    // 立即锁定 BUSINESS_FAILURE 停止来源，防止异步停机与后续取消回调竞态误报为「已手动停止」
                    journal.recordStopRequested(ctx.executionId, StopOrigin.BUSINESS_FAILURE)
                    scope.launch(releaseDispatcher) {
                        runCatching {
                            runnerPort.stopForFailure(
                                expectedExecutionId = ctx.executionId,
                                errorCode = code,
                                reason = event.reason,
                                stopOrigin = StopOrigin.BUSINESS_FAILURE,
                            )
                        }
                            .onFailure { Timber.w(it, "stopForFailure after config ack hard-reject failed") }
                    }
                }
            }
            engaged.addLast(Release { PiConfigAckBus.unregisterSession(ctx.executionId) })
            StartPointOptionResetBus.register(ctx.executionId) { taskName, optionName, resetValue ->
                scope.launch(releaseDispatcher) {
                    runCatching {
                        configurationStore.update { cur ->
                            resetTaskSwitchOption(cur, targetId, taskName, optionName, resetValue)
                        }
                    }.onFailure {
                        Timber.w(it, "auto-reset %s=%s failed", optionName, resetValue)
                    }
                }
            }
            engaged.addLast(Release { StartPointOptionResetBus.unregister(ctx.executionId) })
            val dispatchPlan = plan.copy(
                tasks = plan.tasks.mapIndexed { index, task ->
                    val stamp = stamps[index]
                    val paramNode = RunPlanBuilder.actionParamNodeForEntry(task.entry)
                    task.copy(
                        pipelineOverrides = PiPipelineDeepMerger.injectStampIntoOverrides(
                            baseNodes = basePipelineNodes,
                            entryNode = paramNode,
                            mergedOverrides = task.pipelineOverrides,
                            stamp = stamp,
                        ),
                    )
                },
            )

            // 05-B：启动前仅记录静态预期模型与已核验的运行期模型覆写，严禁在运行期加载前预填 actualModelSummary
            val verifiedActualModel = actualModelLabel?.invoke()?.trim()?.takeIf { it.isNotEmpty() }
            val patrolSummaries = RunPlanBuilder.summarizePatrolRun(
                plan = plan,
                touchBackendOverride = touchBackendLabel?.invoke(),
                actualModelOverride = verifiedActualModel,
            )
            for (summary in patrolSummaries) {
                Timber.i("Patrol run summary (%s): %s", summary.taskInstanceId, summary.toDisplayLine())
            }

            // 若本轮含图鉴同步任务，启动前固化本地预扫描快照，避免扫描中途/之后手勾条目被误判为过期
            if (hasAlbumSyncTask) {
                AlbumProgressBus.capturePreScanSnapshot()
                albumPreScanCaptured = true
            }

            when (val command = runnerPort.start(dispatchPlan, ctx.executionId)) {
                RunnerCommandResult.Accepted -> accepted = true
                is RunnerCommandResult.Rejected -> {
                    PiConfigAckBus.unregisterSession(ctx.executionId)
                    finalize(
                        engaged,
                        RunEndReason.NotRun(NotRunCause.Rejected, command.reason, command.error),
                        endDatasetCapture = false,
                        clearAlbumPreScan = albumPreScanCaptured,
                    )
                    return RunLaunchResult.Rejected(command.reason, command.error)
                }
            }
            // 采集会话跟着这一轮走：被拒就不开；后面任何一条路径都经过 finalize，必定收摊
            if (accepted && datasetCaptureEnabled()) {
                DatasetCaptureBus.begin(ctx.executionId) { runnerPort.saveCurrentFrame(it) }
                datasetCaptureStarted = true
            }
            requestId?.let(::remember)

            engage(Anchor.AfterAccepted, ctx, engaged, steps)?.let { halt ->
                finalize(
                    engaged,
                    halt.cause,
                    endDatasetCapture = datasetCaptureStarted,
                    clearAlbumPreScan = albumPreScanCaptured,
                )
                return halt.toBlocked()
            }

            // 交棒给守着整轮的协程。此刻 phase 一定是 busy——两个 RunnerPort 实现都在
            // 返回 Accepted 之前就置了 Preparing，屏障不会当场看到 Idle 就退
            val pending = engaged.toList()
            engaged.clear()
            val label = logLabel(trigger, configurationId)
            handedOffToSettling = true
            settling.set(scope.launch { awaitSettledThenFinalize(pending, label, ctx.executionId, datasetCaptureStarted) })
            return RunLaunchResult.Started
        } catch (cancellation: CancellationException) {
            // Accepted 之后取消：远端已经在跑，只回滚 engage 会留下无日志、无收尾钩子的孤儿轮。
            // 先把停发下去，再按正常路径交棒给 settling，等它真正回落 Idle 再走 finalize
            if (accepted) {
                // 这个 catch 分支里当前协程已经是 Cancelled：stop() 内部第一个挂起点（withContext(IO)）
                // 会立刻抛 CancellationException，被 runCatching 吞掉后停机指令就永远发不出去。
                // 所以把 stop() 搬进独立的结算协程，并且必须登记到 settling，否则下一轮看不到这一轮还在收尾。
                val pending = engaged.toList()
                engaged.clear()
                val label = logLabel(trigger, configurationId)
                handedOffToSettling = true
                settling.set(
                    scope.launch {
                        runCatching { runnerPort.stop() }
                            .onFailure { Timber.w(it, "stop after cancelled launch failed") }
                        awaitSettledThenFinalize(pending, label, null, datasetCaptureStarted)
                    },
                )
            } else {
                finalize(
                    engaged,
                    RunEndReason.NotRun(NotRunCause.Cancelled),
                    endDatasetCapture = false,
                    clearAlbumPreScan = albumPreScanCaptured,
                )
            }
            throw cancellation
        } finally {
            if (albumPreScanCaptured && !handedOffToSettling) {
                AlbumProgressBus.clearPreScanSnapshot()
            }
        }
    }

    private data class PreflightFailure(
        val errorCode: String,
        val detail: String,
    )

    private fun verifyPreDispatchConfigGuard(
        plan: RunPlan,
        runConfig: RunConfiguration?,
        basePipelineNodes: Map<String, JsonObject>,
        enforcePatrolOnlyLock: Boolean,
    ): PreflightFailure? {
        val seenInstances = HashSet<String>()
        for (task in plan.tasks) {
            if (task.taskInstanceId.isBlank() || !seenInstances.add(task.taskInstanceId)) {
                return PreflightFailure(
                    errorCode = PiConfigErrorCode.CONFIG_ACK_WRONG_INSTANCE,
                    detail = "Duplicate or blank taskInstanceId '${task.taskInstanceId}' on ${task.taskName}",
                )
            }
            val paramNode = RunPlanBuilder.actionParamNodeForEntry(task.entry)
            val effectiveParam = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
                baseNodes = basePipelineNodes,
                entryNode = paramNode,
                mergedOverrides = task.pipelineOverrides,
            ) ?: return PreflightFailure(
                errorCode = PiConfigErrorCode.CONFIG_INVALID_JSON,
                detail = "custom_action_param for $paramNode (${task.taskInstanceId}) is not a valid JSON object",
            )
            if (task.entry != PiPipelineDeepMerger.ACTION_COASTAL_FISHING) continue

            val requirePatrolOnly = resolveRequirePatrolOnly(
                task = task,
                runConfig = runConfig,
                basePipelineNodes = basePipelineNodes,
                enforcePatrolOnlyLock = enforcePatrolOnlyLock,
            )
            when (
                val normalized = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                    action = task.entry,
                    customActionParam = effectiveParam,
                    requirePatrolOnly = requirePatrolOnly,
                )
            ) {
                is PiNormalizedConfigResult.Rejected -> return PreflightFailure(
                    errorCode = normalized.errorCode,
                    detail = "${task.taskName} (${task.taskInstanceId}): ${normalized.detail}",
                )

                is PiNormalizedConfigResult.Valid -> {
                    // 反向核对显式用户/验收选项未被错误回落覆盖：
                    // 1) 新选项 CoastalFish_MapNavToStart=off 且未选 map_patrol -> effective_use_map / effective_auto_nav_to_coast 均须为 false；
                    // 2) 兼容旧选项 CoastalFish_UseMap=off -> effective_use_map 须为 false。
                    val configuredTask = runConfig?.tasks?.firstOrNull { it.instanceId == task.taskInstanceId }
                    val explicitMapNav = (configuredTask?.optionValues?.get(ConfigurationResolver.OPTION_COASTAL_MAP_NAV_TO_START) as? OptionValue.SingleCase)?.case
                    val explicitLegacyUseMap = (configuredTask?.optionValues?.get("CoastalFish_UseMap") as? OptionValue.SingleCase)?.case
                    val explicitNavMode = (configuredTask?.optionValues?.get("CoastalFish_NavMode") as? OptionValue.SingleCase)?.case
                    val actualUseMap = (normalized.normalizedExpected["effective_use_map"] as? JsonPrimitive)?.booleanOrNull
                    val actualAutoNavCoast = (normalized.normalizedExpected["effective_auto_nav_to_coast"] as? JsonPrimitive)?.booleanOrNull
                    if (explicitMapNav == "off" && (actualAutoNavCoast != false || (explicitNavMode != "map_patrol" && actualUseMap != false))) {
                        return PreflightFailure(
                            errorCode = PiConfigErrorCode.CONFIG_FALLBACK_REJECTED,
                            detail = "${task.taskName} (${task.taskInstanceId}): CoastalFish_MapNavToStart=off fell back to effective_use_map=$actualUseMap, effective_auto_nav_to_coast=$actualAutoNavCoast",
                        )
                    }
                    if (explicitLegacyUseMap == "off" && actualUseMap != false) {
                        return PreflightFailure(
                            errorCode = PiConfigErrorCode.CONFIG_FALLBACK_REJECTED,
                            detail = "${task.taskName} (${task.taskInstanceId}): CoastalFish_UseMap=off fell back to effective_use_map=$actualUseMap",
                        )
                    }
                    val explicitPatrol = (configuredTask?.optionValues?.get(ConfigurationResolver.OPTION_COASTAL_PATROL_ONLY) as? OptionValue.SingleCase)?.case
                    val actualPatrol = (normalized.normalizedExpected["patrol_only"] as? JsonPrimitive)?.booleanOrNull
                    if (explicitPatrol == "on" && actualPatrol != true) {
                        return PreflightFailure(
                            errorCode = PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION,
                            detail = "${task.taskName} (${task.taskInstanceId}): CoastalFish_PatrolOnly=on fell back to patrol_only=$actualPatrol",
                        )
                    }
                }
            }
        }
        return null
    }

    private fun resolveRequirePatrolOnly(
        task: RuntimeTask,
        runConfig: RunConfiguration?,
        basePipelineNodes: Map<String, JsonObject>,
        enforcePatrolOnlyLock: Boolean,
    ): Boolean? {
        if (task.entry != PiPipelineDeepMerger.ACTION_COASTAL_FISHING) return null
        if (enforcePatrolOnlyLock) return true
        val configuredTask = runConfig?.tasks?.firstOrNull { it.instanceId == task.taskInstanceId }
        val explicitPatrol = (configuredTask?.optionValues?.get(ConfigurationResolver.OPTION_COASTAL_PATROL_ONLY) as? OptionValue.SingleCase)?.case
        if (explicitPatrol == "on") return true
        if (explicitPatrol == "off") return false
        val basePatrol = (basePipelineNodes[task.entry]?.get("custom_action_param") as? JsonObject)
            ?.get("patrol_only")
            ?.let { it as? JsonPrimitive }
            ?.takeIf { !it.isString }
            ?.booleanOrNull
        return if (basePatrol == true) true else null
    }

    /**
     * 没跑起来的每一种结局都在这里落一行 app.log：界面上那句提示一闪就没了，
     * 定时触发更是没人看。拿到异常就带上堆栈
     */
    private fun logOutcome(trigger: RunTrigger, configurationId: RunConfigurationId?, result: RunLaunchResult) {
        val label = logLabel(trigger, configurationId)
        when (result) {
            RunLaunchResult.Started, RunLaunchResult.DuplicateRequest -> Unit
            is RunLaunchResult.NeedsConfirmation ->
                Timber.i("run %s awaits confirmation: %s", label, renderText(result.prompt))
            is RunLaunchResult.Rejected ->
                Timber.w(result.error, "run %s rejected: %s", label, renderText(result.reason))
            is RunLaunchResult.Blocked ->
                Timber.w(result.error, "run %s blocked by %s: %s", label, result.source, renderText(result.reason))
            is RunLaunchResult.Invalid ->
                Timber.w("run %s not started: %d plan diagnostics", label, result.diagnostics.size)
            RunLaunchResult.ProjectNotReady, RunLaunchResult.NoExecutableTasks, RunLaunchResult.ConfigurationMissing,
            RunLaunchResult.QueueTimedOut ->
                Timber.w("run %s not started: %s", label, result)
        }
    }

    private fun logLabel(trigger: RunTrigger, configurationId: RunConfigurationId?): String {
        val config = configurationId?.value ?: "active"
        // Schedule 自带整条规则的选项，toString 一长串；日志里认得出是哪条就够
        val source = when (trigger) {
            RunTrigger.Manual -> "manual"
            RunTrigger.Overlay -> "overlay"
            is RunTrigger.Schedule -> "schedule:${trigger.strategyId}"
        }
        return "$source ($config)"
    }

    private fun remember(requestId: RunRequestId) {
        handled.addLast(requestId)
        while (handled.size > HANDLED_HISTORY) handled.removeFirst()
    }

    /**
     * 返回时持有 [gate]
     *
     * 只等闸门不够：前一轮受理后闸门就放了，那时它还在跑；只等 phase 也不够，
     * 落回 Idle 后它的收尾还在撤屏保、熄屏，与本轮的 engage 交错
     */
    private suspend fun awaitTurn(progress: RunProgress) {
        enterWaiting()
        try {
            acquireTurn(progress)
        } finally {
            leaveWaiting()
        }
    }

    private suspend fun acquireTurn(progress: RunProgress) {
        if (gate.tryLock()) {
            if (previousRoundSettled()) return
            gate.unlock()
        }
        progress.report(WhenBusy.Queue.PROGRESS_ID, uiTextOf(R.string.run_queue_waiting))
        while (true) {
            gate.lock()
            if (previousRoundSettled()) return
            gate.unlock()
            runnerPort.state.first { !it.phase.isBusy }
            awaitPreviousSettlement()
        }
    }

    /**
     * 改特权进程会读的文件（重新解压 PI）只能走这里：等上一轮连收尾都走完，持着投递闸门做完 [block]
     *
     * 只在入口查一次 busy 不够：解包那几秒项目仍是旧的 Ready，到点的定时、悬浮窗的开始照常投递，
     * 特权进程读到的是删了一半的 PI 根。持闸期间 Reject 模式的起跑报「正在启动中」，排队的定时等它做完
     */
    suspend fun <T> whenIdle(block: suspend () -> T): T {
        awaitTurn(RunProgress { _, _ -> })
        try {
            return block()
        } finally {
            gate.unlock()
        }
    }

    private fun previousRoundSettled(): Boolean =
        !runnerPort.state.value.phase.isBusy && settling.get()?.isCompleted != false

    /**
     * 掐掉在跑的那一轮并等它停稳，然后把它的收尾跑完
     *
     * 顺序不能换：先 stop 让 Runner 收敛，再 join 上一轮的收尾协程——反过来会让新一轮的
     * engage 与旧一轮的 release 交错，屏保刚盖上就被上一轮撤掉
     */
    private suspend fun preemptRunning() {
        if (runnerPort.state.value.phase.isBusy) {
            Timber.i("preempt: aborting the running round")
            runnerPort.stop()
        }
        // 已落回 Idle 也要等：收尾还没走完的话，同样会与本轮的 engage 交错
        settling.getAndSet(null)?.let { job ->
            if (withTimeoutOrNull(settleTimeoutMs) { job.join() } == null) {
                Timber.e("preempt: previous settling exceeded %dms, proceeding", settleTimeoutMs)
            }
        }
    }

    /**
     * 等上一轮收尾走完
     *
     * 收尾自己有 [RELEASE_TIMEOUT_MS] 与 [SETTLE_TIMEOUT_MS] 两层上限，这里再兜一层：
     * 能卡住 join 的只剩 settling 协程挂在不返回的调用上，继续等只会把这一轮也拖死
     */
    private suspend fun awaitPreviousSettlement() {
        val job = settling.get() ?: return
        if (withTimeoutOrNull(settleTimeoutMs) { job.join() } == null) {
            Timber.e("previous round settling exceeded %dms, proceeding", settleTimeoutMs)
        }
    }

    /**
     * 返回非 null 即整套没过。顺序敏感：短路在第一个非 Pass 上，
     * 后面的检查可能依赖前面的前提，收齐了一起报会问出无意义的问题
     */
    private suspend fun runPrechecks(ctx: RunContext): RunLaunchResult? {
        for (check in prechecks) {
            val source = BlockSource.Precheck(check.id)
            when (val verdict = check.evaluate(ctx)) {
                Verdict.Pass -> Unit

                is Verdict.Block -> return RunLaunchResult.Blocked(verdict.reason, source)

                is Verdict.NeedsConfirmation -> when {
                    // 检查没认出自己上一轮问过的 token，再放行就是死循环弹框。
                    // 把编程错误挡成一次明确失败，而不是让用户点到手软
                    verdict.token in ctx.acknowledged ->
                        return RunLaunchResult.Blocked(uiTextOf(R.string.msg_precheck_ignored_confirmation), source)

                    ctx.trigger == RunTrigger.Manual ->
                        return RunLaunchResult.NeedsConfirmation(verdict.token, verdict.prompt)

                    // 没人能点头（定时、悬浮窗）：提醒照跑，其余拦下。
                    // 降级统一在这里，不在检查里：放进检查的话每加一道都得记得降级，
                    // 忘一次就在定时触发时弹出没人能点的框
                    verdict.advisory -> Unit

                    else -> return RunLaunchResult.Blocked(verdict.prompt, source)
                }
            }
        }
        return null
    }

    /** 非 null = gating 失败，调用方撤栈并 [RunLaunchResult.Blocked] */
    private suspend fun engage(
        anchor: Anchor,
        ctx: RunContext,
        engaged: ArrayDeque<Release>,
        steps: RunStepSink?,
    ): Halt? {
        for (hook in hooks.asSequence().filter { it.anchor == anchor }.sortedBy { it.order }) {
            // Accepted 之后再拦会留下远端在跑、编排报 Blocked 的孤儿轮
            check(!(anchor == Anchor.AfterAccepted && hook.gating)) {
                "gating hook ${hook.id} cannot use AfterAccepted"
            }
            val result = try {
                withTimeout(hook.engageTimeoutMs) { hook.engage(ctx) }
            } catch (timeout: TimeoutCancellationException) {
                EngageResult.Failed(uiTextOf(R.string.msg_hook_timeout, hook.id))
            } catch (cancellation: CancellationException) {
                throw cancellation
            } catch (t: Throwable) {
                Timber.w(t, "env hook %s engage crashed", hook.id)
                EngageResult.Failed(uiTextOf(R.string.msg_hook_failed, hook.id), error = t)
            }
            val release = when (result) {
                is EngageResult.Engaged -> result.release
                is EngageResult.Skipped -> result.release
                is EngageResult.Failed -> null
            }
            val outcome = when (result) {
                is EngageResult.Engaged -> HookOutcome.ENGAGED
                is EngageResult.Skipped ->
                    if (release != null) HookOutcome.ENGAGED else HookOutcome.SKIPPED
                is EngageResult.Failed -> HookOutcome.FAILED
            }
            steps?.record(RunStep(hook.id, outcome))
            if (release != null) engaged.addLast(release)
            if (result is EngageResult.Failed && hook.gating) {
                return Halt(hook.id, result.reason, RunEndReason.NotRun(result.notRun, result.reason, result.error))
            }
        }
        return null
    }

    private class Halt(val hookId: String, val reason: UiText, val cause: RunEndReason.NotRun) {
        fun toBlocked() = RunLaunchResult.Blocked(reason, BlockSource.Hook(hookId, cause.cause), cause.error)
    }

    private suspend fun awaitSettledThenFinalize(
        pending: List<Release>,
        label: String,
        executionId: String?,
        endDatasetCapture: Boolean = false,
    ) {
        // 任务正常跑 15 分钟还是 24 小时由它自己决定，这里绝不能套收尾期限。
        // 上一版直接拿 settleTimeoutMs 包住整个等待，Anyrun > 60s 的正常任务都会被判失败，
        // 再被 CloseTargetAppHook / AutoSleepHook 当成失败收尾——那是在 60 秒时把游戏杀掉。
        val afterRun = runnerPort.state.first {
            it.phase != RunnerPhase.Preparing && it.phase != RunnerPhase.Running
        }
        // 只有已经进入 Stopping 却迟迟不落回 Idle 才是真卡住：这一段才设硬期限，
        // 否则 settling 永不完成，下一次 launch 会卡在 join() 上直到重启
        val settled = if (!afterRun.phase.isBusy) {
            afterRun
        } else {
            withTimeoutOrNull(settleTimeoutMs) {
                runnerPort.state.first { !it.phase.isBusy }
            }
        }
        if (settled == null) {
            Timber.e("run %s stuck in Stopping beyond %dms, forcing finalize", label, settleTimeoutMs)
        }
        val result = settled?.latestResult ?: run {
            if (settled != null) Timber.e("runner became idle without a result, synthesizing Failed")
            ExecutionResult.Failed(uiTextOf(R.string.msg_fail_default))
        }
        if (result is ExecutionResult.Failed) {
            Timber.e("run %s failed: %s", label, renderText(result.reason))
        }
        if (executionId != null) {
            PiConfigAckBus.unregisterSession(executionId)
        }
        finalize(
            ArrayDeque(pending),
            RunEndReason.Ran(result),
            endDatasetCapture = endDatasetCapture,
            clearAlbumPreScan = true,
        )
    }

    /** 逆序、不可取消、逐项隔离：一项挂了或卡了，后面照撤 */
    private suspend fun finalize(
        engaged: ArrayDeque<Release>,
        reason: RunEndReason,
        endDatasetCapture: Boolean = false,
        clearAlbumPreScan: Boolean = false,
    ) {
        if (endDatasetCapture) DatasetCaptureBus.end()
        if (clearAlbumPreScan) AlbumProgressBus.clearPreScanSnapshot()
        if (engaged.isEmpty()) return
        withContext(NonCancellable) {
            while (engaged.isNotEmpty()) {
                releaseWithDeadline(engaged.removeLast(), reason)
            }
        }
    }

    /**
     * 单次 release 的硬期限
     *
     * 直接 withTimeout 包住 release 没用：它只在挂起点生效，而 Release 里的
     * stopTargetApp / lockAndSleep 是同步 binder，特权进程假死时打不断。
     * 放到独立 IO 任务里等，到点就放弃——宁可留一个卡住的线程，也不能让
     * settling 永不完成，把后续所有启动一起拖死
     */
    private suspend fun releaseWithDeadline(release: Release, reason: RunEndReason) {
        val task = scope.async(releaseDispatcher) { runCatching { release(reason) } }
        val done = withTimeoutOrNull(releaseTimeoutMs) { task.await() }
        when {
            done == null -> {
                Timber.w("release exceeded %dms, abandoning wait", releaseTimeoutMs)
                task.cancel()
            }

            done.isFailure -> Timber.w(done.exceptionOrNull(), "release failed, continuing with the rest")
        }
    }

    companion object {
        const val CONFIG_PREFLIGHT_PRECHECK_ID = "s1-config-preflight"

        internal fun formatConfigHardRejectMessage(errorCode: String, reason: String): UiText {
            val cleanCode = errorCode.trim().ifBlank { PiConfigErrorCode.CONFIG_ACK_REJECTED }
            val cleanReason = reason.trim()
            return when (cleanCode) {
                PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION ->
                    uiTextOf(R.string.run_log_config_hard_reject_ort, cleanCode)
                PiConfigErrorCode.CONFIG_ACK_TIMEOUT ->
                    uiTextOf(R.string.run_log_config_hard_reject_timeout, cleanCode)
                PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH,
                PiConfigErrorCode.CONFIG_ACK_HASH_MISMATCH,
                -> uiTextOf(R.string.run_log_config_hard_reject_hash, cleanCode)
                else -> if (cleanReason.isNotEmpty()) {
                    uiTextOf(R.string.run_log_config_hard_reject_detail, cleanCode, cleanReason)
                } else {
                    uiTextOf(R.string.run_log_config_hard_reject_generic, cleanCode)
                }
            }
        }

        private const val RELEASE_TIMEOUT_MS = 10_000L

        /** 一轮结束后等收尾 / 回落 Idle 的硬上限：超时按失败收尾，不能让 settling 永久悬着 */
        private const val SETTLE_TIMEOUT_MS = 60_000L

        /** 闹钟重投的间隔是秒级，记这么多足够，也不至于无限长 */
        private const val HANDLED_HISTORY = 32

        private const val REDEEM_TASK_NAME = "PetitRedeemCodes"
        private const val REDEEM_CUSTOM_OPTION = "Redeem_CustomCodes"
        private const val REDEEM_CUSTOM_FIELD = "custom_codes"
        private val REDEEM_SPLIT_REGEX = Regex("[,\uFF0C\uFF1B;\\s]+")

        fun resetTaskSwitchOption(
            config: UserConfiguration,
            targetId: RunConfigurationId?,
            taskName: String,
            optionName: String,
            resetValue: String = "off",
        ): UserConfiguration {
            if (optionName.isBlank()) return config
            var changed = false
            val targetCase = OptionValue.SingleCase(resetValue)
            val updatedConfigs = config.configurations.map { rc ->
                if (targetId != null && rc.id != targetId) return@map rc
                val updatedTasks = rc.tasks.map { task ->
                    if (taskName.isNotBlank() && task.taskName != taskName) return@map task
                    if (task.optionValues[optionName] == targetCase) return@map task
                    if (optionName !in task.optionValues && taskName.isBlank()) return@map task
                    changed = true
                    task.copy(optionValues = task.optionValues + (optionName to targetCase))
                }
                rc.copy(tasks = updatedTasks)
            }
            val updatedRemembered = config.rememberedTaskOptions.mapValues { (tName, optMap) ->
                if ((taskName.isBlank() || tName == taskName) && optionName in optMap) {
                    changed = true
                    optMap - optionName
                } else {
                    optMap
                }
            }
            return if (changed) {
                config.copy(
                    configurations = updatedConfigs,
                    rememberedTaskOptions = updatedRemembered,
                )
            } else {
                config
            }
        }

        fun mergeExtraRedeemCodes(
            config: UserConfiguration,
            targetId: RunConfigurationId?,
            extraCsv: String,
        ): UserConfiguration {
            if (targetId == null || extraCsv.isBlank()) return config
            val extraTokens = extraCsv.split(REDEEM_SPLIT_REGEX).map { it.trim() }.filter { it.isNotEmpty() }
            if (extraTokens.isEmpty()) return config
            var changed = false
            val updatedConfigs = config.configurations.map { rc ->
                if (rc.id != targetId) return@map rc
                val updatedTasks = rc.tasks.map { task ->
                    if (!task.enabled || task.taskName != REDEEM_TASK_NAME) return@map task
                    val prev = (task.optionValues[REDEEM_CUSTOM_OPTION] as? OptionValue.Inputs)?.values.orEmpty()
                    val prevTokens = prev[REDEEM_CUSTOM_FIELD].orEmpty()
                        .split(REDEEM_SPLIT_REGEX)
                        .map { it.trim() }
                        .filter { it.isNotEmpty() }
                    val seen = LinkedHashSet<String>()
                    val merged = ArrayList<String>(prevTokens.size + extraTokens.size)
                    for (token in prevTokens + extraTokens) {
                        if (seen.add(token.uppercase())) merged += token
                    }
                    val combined = merged.joinToString(",")
                    if (combined == prev[REDEEM_CUSTOM_FIELD]) return@map task
                    changed = true
                    val nextInputs = OptionValue.Inputs(values = prev + (REDEEM_CUSTOM_FIELD to combined))
                    task.copy(optionValues = task.optionValues + (REDEEM_CUSTOM_OPTION to nextInputs))
                }
                rc.copy(tasks = updatedTasks)
            }
            return if (changed) config.copy(configurations = updatedConfigs) else config
        }
    }
}
