package com.aliothmoon.maafw.telemetry

import com.aliothmoon.maafw.runner.Anchor
import com.aliothmoon.maafw.runner.EngageResult
import com.aliothmoon.maafw.runner.HookOrder
import com.aliothmoon.maafw.runner.RunContext
import com.aliothmoon.maafw.runner.RunEnvHook

/**
 * 把本轮冻住的计划交给遥测：任务 Span 的选项摘要、事务上的任务清单与 controller 都从这里来
 *
 * 挂 [Anchor.BeforeDispatch]：首个任务的事件在 `RunnerPort.start` 返回前就可能到，受理后再交就晚了。
 * 经惰性 provider 延迟解析 [TelemetryController]，冷启未开启遥测且未派发任务时零实例化；
 * 首次派发前先幂等触发 `setup()`，确保本地离线 `report.json` 与事件收集零漏帧。
 */
class TelemetryHook(
    private val controllerProvider: () -> TelemetryController,
) : RunEnvHook {

    constructor(controller: TelemetryController) : this({ controller })

    override val id: String = "telemetry"
    override val anchor: Anchor = Anchor.BeforeDispatch
    override val order: Int = HookOrder.TELEMETRY
    override val gating: Boolean = false

    override suspend fun engage(ctx: RunContext): EngageResult {
        val controller = controllerProvider()
        controller.setup()
        controller.awaitPolicyReady()
        controller.begin(ctx.executionId, ctx.plan)
        return EngageResult.Engaged { controller.forget(ctx.executionId) }
    }
}
