package com.aliothmoon.maafw.runner

import com.aliothmoon.maafw.config.ConfigurationResolver
import com.aliothmoon.maafw.cooking.COOKING_PLAN_FIELD_NAME
import com.aliothmoon.maafw.cooking.CookingBackpackState
import com.aliothmoon.maafw.cooking.CookingIngredientPolicy
import com.aliothmoon.maafw.cooking.CookingPlanner
import com.aliothmoon.maafw.cooking.IngredientReserveRule
import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.Diagnostic
import com.aliothmoon.maafw.domain.DiagnosticMessages
import com.aliothmoon.maafw.domain.DiagnosticSeverity
import com.aliothmoon.maafw.domain.InputFieldDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.PipelineType
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskLoopGrouping
import com.aliothmoon.maafw.domain.UnavailableReasons
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.domain.validateInputCandidate
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.i18n.uiTextFromFramework
import com.aliothmoon.maafw.redeem.RedeemCodeRunInjection
import com.aliothmoon.maafw.stats.AlbumProgressStore
import com.aliothmoon.maafw.stats.AlbumSyncCheckpoint
import com.aliothmoon.maafw.telemetry.TelemetrySummary
import io.github.huanxin886.petitmeow.core.json.AppJson
import io.github.huanxin886.petitmeow.core.logging.TraceContext
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.pi.PiNormalizedConfigResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.github.huanxin886.petitmeow.core.pi.PiRunConfigStamp
import java.util.Locale
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.jsonPrimitive
import timber.log.Timber

sealed interface RunPlanResult {
    data class Success(val plan: RunPlan) : RunPlanResult
    data class Invalid(val diagnostics: List<Diagnostic>) : RunPlanResult

    /** 无活动配置 / 空配置 / 全禁用 / 全不适用 */
    data object NoExecutableTasks : RunPlanResult
}

/**
 * 本轮只跑配置里的一段任务，按 instanceId 定位：只影响这一轮，不改 enabled、不落盘
 *
 * 范围外的任务不算跳过，不进 [RunPlan.skippedTasks]；[instanceId] 那条已不在配置里就没有可执行任务
 */
sealed interface TaskRange {
    val instanceId: String

    /** 「从此处运行」：这一条及其后的已勾选任务 */
    data class From(override val instanceId: String) : TaskRange

    /** 「仅运行此任务」：只跑这一条；是用户点名要跑的，没勾选也照跑 */
    data class Only(override val instanceId: String) : TaskRange
}

/** 面向运行状态卡、会话日志与验收核对的巡逻运行摘要，直接从冻结后的 [RunPlan] 派生。 */
data class PatrolRunSummary(
    val taskInstanceId: String,
    val taskName: String,
    val label: String,
    val patrolOnly: Boolean,
    val useMap: Boolean,
    val mapDisabled: Boolean,
    val continuousSprint: Boolean = true,
    val sprintMode: String = if (continuousSprint) ConfigurationResolver.SPRINT_CASE_ALWAYS else ConfigurationResolver.SPRINT_CASE_OFF,
    val patrolMode: String,
    val patrolModeDisplay: String,
    val effectivePatrolSeconds: Int,
    val effectiveLimitDisplay: String,
    val catchLimitActive: Boolean,
    val useOnnx: Boolean,
    /** 05-B：由静态计划推导的预期模型摘要，绝不等同于运行期实际加载模型 */
    val expectedModelSummary: String,
    /** 05-B：仅在收到运行期实测覆写/ACK 后填充；运行期未确认前保持 null */
    val actualModelSummary: String? = null,
    val touchBackend: String,
    val semanticHash: String,
) {
    fun toDisplayLine(): String = buildString {
        append(if (patrolOnly) "patrol_only=on" else "patrol_only=off")
        append(" | ")
        append(if (mapDisabled) "map=disabled(coastal_vision)" else "map=enabled")
        append(" | ")
        append(if (continuousSprint) "sprint=on" else "sprint=off")
        append(" | sprint_mode=").append(sprintMode)
        append(" | mode=").append(patrolModeDisplay)
        append(" | limit=").append(effectiveLimitDisplay)
        append(" | expected_model=").append(expectedModelSummary)
        append(" | actual_model=").append(actualModelSummary ?: "unverified")
        append(" | touch=").append(touchBackend)
    }
}

/** ProjectDefinition + UserConfiguration → RunPlan；UI 不得绕过此模块拼 pipeline JSON */
object RunPlanBuilder {

    // 闭括号必须转义：Android ICU 对孤立 } 抛 PatternSyntaxException（JVM 单测则宽容）
    private val PLACEHOLDER = Regex("""\{([^{}]+)\}""")

    const val SUMMARY_KEY_PATROL_ONLY = "patrol_only"
    const val SUMMARY_KEY_USE_MAP = "use_map"
    const val SUMMARY_KEY_MAP_DISABLED = "map_disabled"
    const val SUMMARY_KEY_CONTINUOUS_SPRINT = "continuous_sprint"
    const val SUMMARY_KEY_SPRINT_MODE = "sprint_mode"
    const val SUMMARY_KEY_PATROL_MODE = "patrol_mode"
    const val SUMMARY_KEY_PATROL_MODE_LABEL = "patrol_mode_label"
    const val SUMMARY_KEY_EFFECTIVE_PATROL_SECONDS = "effective_patrol_seconds"
    const val SUMMARY_KEY_EFFECTIVE_PATROL_LIMIT = "effective_patrol_limit"
    const val SUMMARY_KEY_CATCH_LIMIT_ACTIVE = "catch_limit_active"
    const val SUMMARY_KEY_USE_ONNX = "use_onnx"
    const val SUMMARY_KEY_EXPECTED_MODEL = "expected_model"
    const val SUMMARY_KEY_ACTUAL_MODEL = "actual_model"
    const val SUMMARY_KEY_TOUCH_BACKEND = "touch_backend"
    const val SUMMARY_KEY_SEMANTIC_HASH = "semantic_hash"

    private const val REDEEM_TASK_ENTRY = "PetitRedeemCodes"
    const val REDEEM_ACTION_NODE = "PetitRedeemCodes_RunLoop"
    internal const val AUTO_COOKING_TASK_ENTRY = "PetitAutoCooking"
    internal const val RECIPE_EXPLORE_TASK_ENTRY = "PetitRecipeExplore"
    internal const val PORTABLE_APPLIANCE_DEPLOY_NODE = "PetitPortableApplianceDeploy_PlaceLoop"
    internal const val PORTABLE_APPLIANCE_STOW_NODE = "PetitPortableApplianceStow_RunLoop"
    private val REDEEM_TOKEN_SPLIT = Regex("[,\uFF0C\uFF1B;\\s]+")

    /**
     * 混合声明式入口节点与其实际承载 `custom_action_param` 的执行子节点映射；
     * 非混合任务直接返回原入口节点名。
     */
    internal fun actionParamNodeForEntry(entry: String): String = when (entry) {
        REDEEM_TASK_ENTRY -> REDEEM_ACTION_NODE
        AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY -> AlbumProgressStore.ALBUM_SYNC_SCAN_NODE
        "PetitPortableApplianceDeploy" -> PORTABLE_APPLIANCE_DEPLOY_NODE
        "PetitPortableApplianceStow" -> PORTABLE_APPLIANCE_STOW_NODE
        else -> entry
    }

    private fun buildRedeemInjectionPatch(
        existingPatches: List<JsonObject>,
        injection: RedeemCodeRunInjection,
    ): JsonObject? {
        val actionParams = LinkedHashMap<String, JsonElement>()
        val online = injection.onlineCodesCsv.trim()
        if (online.isNotEmpty()) {
            actionParams["online_codes"] = JsonPrimitive(online)
        }
        val skip = injection.skipCodesCsv.trim()
        if (skip.isNotEmpty()) {
            actionParams["skip_codes"] = JsonPrimitive(skip)
        }
        val extraCustom = injection.customCodesCsv.trim()
        if (extraCustom.isNotEmpty()) {
            val prevCustom = existingPatches.asReversed().firstNotNullOfOrNull { patch ->
                val node = patch[REDEEM_ACTION_NODE] as? JsonObject ?: return@firstNotNullOfOrNull null
                val cap = node["custom_action_param"] as? JsonObject ?: return@firstNotNullOfOrNull null
                (cap["custom_codes"] as? JsonPrimitive)?.takeIf(JsonPrimitive::isString)?.content
            }.orEmpty()
            val mergedCustom = mergeRedeemCsvTokens(prevCustom, extraCustom)
            if (mergedCustom.isNotEmpty()) {
                actionParams["custom_codes"] = JsonPrimitive(mergedCustom)
            }
        }
        if (actionParams.isEmpty()) return null
        return JsonObject(
            mapOf(
                REDEEM_ACTION_NODE to JsonObject(
                    mapOf("custom_action_param" to JsonObject(actionParams)),
                ),
            ),
        )
    }

    private fun buildCookingBackpackInjectionPatch(
        existingPatches: List<JsonObject>,
        backpackState: CookingBackpackState,
    ): JsonObject {
        val actionParams = LinkedHashMap<String, JsonElement>()
        actionParams["crab_guard_enabled"] = JsonPrimitive(backpackState.crabGuardEnabled)
        val accountExcluded = backpackState.excludedItems
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .distinct()
        // 无论是否存在非空 cooking_plan，始终透传顶层 excluded_items（对齐 crab_guard_enabled 透传机制）。
        actionParams["excluded_items"] = JsonArray(accountExcluded.map { JsonPrimitive(it) })

        val existingPlanRaw = existingPatches.asReversed().firstNotNullOfOrNull { patch ->
            val node = patch[AUTO_COOKING_TASK_ENTRY] as? JsonObject ?: return@firstNotNullOfOrNull null
            val cap = node["custom_action_param"] as? JsonObject ?: return@firstNotNullOfOrNull null
            when (val planEl = cap[COOKING_PLAN_FIELD_NAME]) {
                is JsonPrimitive -> planEl.contentOrNull?.trim()
                is JsonObject, is JsonArray -> planEl.toString()
                else -> null
            }
        }.orEmpty()

        if (existingPlanRaw.isNotEmpty()) {
            // 若用户填写了畸形 JSON 文本，保持原样交由 C++ fail-closed 拦截，绝不静默洗白为空计划。
            val looksJson = existingPlanRaw.startsWith('{') || existingPlanRaw.startsWith('[')
            val jsonSyntaxOk = !looksJson ||
                runCatching { AppJson.Lenient.parseToJsonElement(existingPlanRaw) }.isSuccess
            if (jsonSyntaxOk) {
                val doc = CookingPlanner.parsePlanDocument(existingPlanRaw)
                val mergedReserves = LinkedHashMap<String, IngredientReserveRule>()
                for ((matId, rule) in backpackState.reserves) {
                    if (matId.isNotBlank() && !rule.isEmpty) mergedReserves[matId] = rule
                }
                for ((matId, rule) in doc.reserves) {
                    if (matId.isNotBlank() && !rule.isEmpty) mergedReserves[matId] = rule
                }
                val existingGroupIds = doc.ingredientGroups.mapTo(HashSet()) { it.id }
                val mergedGroups = CookingIngredientPolicy.sanitizeCustomGroups(
                    doc.ingredientGroups + backpackState.ingredientGroups.filter { it.id !in existingGroupIds },
                )
                val effectiveCrabGuard = if (doc.hasExplicitCrabGuard) {
                    doc.crabGuardEnabled
                } else {
                    backpackState.crabGuardEnabled
                }
                // 三态合并规则：计划 JSON 显式声明（含显式空数组覆盖或显式非空清单）优先，否则继承账号背包禁用清单。
                val effectiveExcludedItems = if (doc.hasExplicitExcludedItems) {
                    doc.excludedItems
                } else {
                    accountExcluded
                }
                val mergedDoc = doc.copy(
                    reserves = mergedReserves,
                    ingredientGroups = mergedGroups,
                    crabGuardEnabled = effectiveCrabGuard,
                    hasExplicitCrabGuard = doc.hasExplicitCrabGuard || !backpackState.crabGuardEnabled,
                    excludedItems = effectiveExcludedItems,
                    hasExplicitExcludedItems = doc.hasExplicitExcludedItems || accountExcluded.isNotEmpty(),
                )
                actionParams[COOKING_PLAN_FIELD_NAME] = JsonPrimitive(
                    CookingPlanner.serializePlanDocument(mergedDoc),
                )
            }
        }

        return JsonObject(
            mapOf(
                AUTO_COOKING_TASK_ENTRY to JsonObject(
                    mapOf("custom_action_param" to JsonObject(actionParams)),
                ),
            ),
        )
    }

    /**
     * 参照 `PetitAutoCooking`，为独立菜谱探索任务 `PetitRecipeExplore` 统一注入账号级
     * `excluded_items` 与 `crab_guard_enabled`：无论从工作台或任务列表启动均生效，且保留用户显式配置不覆盖。
     */
    private fun buildRecipeExploreBackpackInjectionPatch(
        existingPatches: List<JsonObject>,
        backpackState: CookingBackpackState,
    ): JsonObject? {
        val actionParams = LinkedHashMap<String, JsonElement>()
        val accountExcluded = backpackState.excludedItems
            .map { it.trim() }
            .filter { it.isNotEmpty() }
            .distinct()

        var hasTopLevelCrabGuard = false
        var hasTopLevelExcluded = false
        var existingPlanEl: JsonElement? = null
        for (patch in existingPatches) {
            val node = patch[RECIPE_EXPLORE_TASK_ENTRY] as? JsonObject ?: continue
            val cap = node["custom_action_param"] as? JsonObject ?: continue
            if ("crab_guard_enabled" in cap || "crabGuardEnabled" in cap) {
                hasTopLevelCrabGuard = true
            }
            if ("excluded_items" in cap || "excludedItems" in cap) {
                hasTopLevelExcluded = true
            }
            if ("plan_json" in cap) {
                existingPlanEl = cap["plan_json"]
            }
        }
        if (!hasTopLevelCrabGuard) {
            actionParams["crab_guard_enabled"] = JsonPrimitive(backpackState.crabGuardEnabled)
        }
        if (!hasTopLevelExcluded) {
            actionParams["excluded_items"] = JsonArray(accountExcluded.map { JsonPrimitive(it) })
        }

        // 若携带合法非空 plan_json 对象，仅补齐未显式声明的安全护栏字段；畸形 JSON 保持原样交由 C++ fail-closed 拦截。
        when (existingPlanEl) {
            is JsonPrimitive -> {
                val raw = existingPlanEl.contentOrNull?.trim().orEmpty()
                if (raw.isNotEmpty()) {
                    val parsedObj = runCatching { AppJson.Lenient.parseToJsonElement(raw) as? JsonObject }
                        .getOrNull()
                    if (parsedObj != null) {
                        val merged = LinkedHashMap<String, JsonElement>(parsedObj)
                        var mutated = false
                        if ("crab_guard_enabled" !in merged && "crabGuardEnabled" !in merged) {
                            merged["crab_guard_enabled"] = JsonPrimitive(backpackState.crabGuardEnabled)
                            mutated = true
                        }
                        if ("excluded_items" !in merged && "excludedItems" !in merged) {
                            merged["excluded_items"] = JsonArray(accountExcluded.map { JsonPrimitive(it) })
                            mutated = true
                        }
                        if (mutated) {
                            actionParams["plan_json"] = JsonPrimitive(JsonObject(merged).toString())
                        }
                    }
                }
            }
            is JsonObject -> {
                val merged = LinkedHashMap<String, JsonElement>(existingPlanEl)
                var mutated = false
                if ("crab_guard_enabled" !in merged && "crabGuardEnabled" !in merged) {
                    merged["crab_guard_enabled"] = JsonPrimitive(backpackState.crabGuardEnabled)
                    mutated = true
                }
                if ("excluded_items" !in merged && "excludedItems" !in merged) {
                    merged["excluded_items"] = JsonArray(accountExcluded.map { JsonPrimitive(it) })
                    mutated = true
                }
                if (mutated) {
                    actionParams["plan_json"] = JsonObject(merged)
                }
            }
            else -> Unit
        }

        if (actionParams.isEmpty()) return null
        return JsonObject(
            mapOf(
                RECIPE_EXPLORE_TASK_ENTRY to JsonObject(
                    mapOf("custom_action_param" to JsonObject(actionParams)),
                ),
            ),
        )
    }

    internal fun mergeRedeemCsvTokens(firstCsv: String, secondCsv: String): String {
        val seen = LinkedHashSet<String>()
        val merged = ArrayList<String>()
        for (raw in listOf(firstCsv, secondCsv)) {
            if (raw.isBlank()) continue
            for (tok in raw.split(REDEEM_TOKEN_SPLIT)) {
                val cleaned = tok.trim()
                if (cleaned.isNotEmpty() && seen.add(cleaned.uppercase(Locale.ROOT))) {
                    merged += cleaned
                }
            }
        }
        return merged.joinToString(",")
    }

    /** [configurationId] 为 null 时跑当前激活的那份；定时规则可以指定别的 */
    /**
     * [clientVersion] / [clientLanguage] 只为拼 agent 的 `PI_*`，默认空表示「不声明」
     * 取值在 app 侧（BuildConfig 与 per-app locale），此处不反查环境，保持纯函数
     *
     * [range] 为 null 时整份配置照常跑；「从此处运行」「仅运行此任务」见 [TaskRange]
     */
    fun build(
        definition: ProjectDefinition,
        config: UserConfiguration,
        configurationId: RunConfigurationId? = null,
        clientVersion: String? = null,
        clientLanguage: String? = null,
        userDataDir: String? = null,
        range: TaskRange? = null,
        basePipelineNodes: Map<String, JsonObject> = emptyMap(),
        redeemInjection: RedeemCodeRunInjection? = null,
        albumSyncCheckpoint: AlbumSyncCheckpoint? = null,
        cookingBackpackState: CookingBackpackState? = null,
        continueOnFailure: Boolean = false,
        maxConsecutiveFailures: Int = QueueResilienceConfig.DEFAULT_MAX_CONSECUTIVE_FAILURES,
        autoRelaunchEnabled: Boolean = false,
        autoRelaunchMaxAttempts: Int = AppRecoveryPolicyConfig.DEFAULT_MAX_RELAUNCH_ATTEMPTS,
        skipStartAppWhenInWorld: Boolean = true,
        autoRelaunchOnUnexpectedTaskFailure: Boolean = false,
        autoRelaunchResetAttemptsOnRecovery: Boolean = false,
        traceId: String? = null,
        spanId: String? = null,
        emitDebugLog: Boolean = true,
    ): RunPlanResult {
        val diagnostics = mutableListOf<Diagnostic>()

        val controller = definition.controller(config.activeControllerName)
        val availableResources = definition.resourcesFor(controller)
        val resource = availableResources.firstOrNull { it.name == config.activeResourceName }
            ?: availableResources.firstOrNull()
        if (resource == null) {
            diagnostics += runtimeError("environment", DiagnosticMessages.runtimeNoResource())
            return RunPlanResult.Invalid(diagnostics)
        }

        val runConfiguration = config.configuration(configurationId ?: config.activeConfigurationId)
            ?: return RunPlanResult.NoExecutableTasks
        if (runConfiguration.tasks.isEmpty()) return RunPlanResult.NoExecutableTasks

        // 只编译一次：放进任务循环会让诊断按启用任务数重复
        // 诊断单收一份，是否计入见下面 runtimeTasks 那处
        val globalPatches = mutableListOf<JsonObject>()
        val globalDiagnostics = mutableListOf<Diagnostic>()
        compileOptions(
            definition = definition,
            optionNames = definition.globalOptionNames,
            values = config.globalOptionValues,
            scopeLabel = "global_option",
            controllerName = controller.name,
            resourceName = resource.name,
            patches = globalPatches,
            diagnostics = globalDiagnostics,
        )

        val resourcePatches = mutableListOf<JsonObject>()
        val resourceDiagnostics = mutableListOf<Diagnostic>()
        compileOptions(
            definition = definition,
            optionNames = resource.optionNames,
            values = config.resourceOptionValues[resource.name].orEmpty(),
            scopeLabel = "resource:${resource.name}",
            controllerName = controller.name,
            resourceName = resource.name,
            patches = resourcePatches,
            diagnostics = resourceDiagnostics,
        )

        val controllerPatches = mutableListOf<JsonObject>()
        val controllerDiagnostics = mutableListOf<Diagnostic>()
        compileOptions(
            definition = definition,
            optionNames = controller.optionNames,
            values = config.controllerOptionValues[controller.name].orEmpty(),
            scopeLabel = "controller:${controller.name}",
            controllerName = controller.name,
            resourceName = resource.name,
            patches = controllerPatches,
            diagnostics = controllerDiagnostics,
        )

        val runtimeTasks = mutableListOf<RuntimeTask>()
        val skippedTasks = mutableListOf<SkippedTask>()
        val seenInstanceIds = HashSet<String>()
        val candidates = when (range) {
            // 整轮运行与「从此处运行」均展开循环分组（对齐上游 PR #1925 taskRunFilter）；「仅运行此任务」只跑单条不展开。
            null -> TaskLoopGrouping.materializeLoops(runConfiguration.tasks)
            is TaskRange.From -> TaskLoopGrouping.materializeLoops(runConfiguration.tasks)
                .dropWhile { it.instanceId != range.instanceId }
            is TaskRange.Only -> runConfiguration.tasks.filter { it.instanceId == range.instanceId }
        }
        for (configured in candidates) {
            if (!configured.enabled && range !is TaskRange.Only) continue
            // 已不在项目里的任务也只跳过不报错：勾选框已锁，拦下整轮用户只能去删
            val task = definition.task(configured.taskName)
            if (task == null) {
                skippedTasks += SkippedTask(
                    configured.customLabel ?: configured.taskName,
                    UnavailableReasons.missingDefinition(),
                )
                continue
            }
            // Resolver 自动禁用供 UI；此处为运行时兜底
            val unavailable = ConfigurationResolver.checkApplicability(definition, task, controller, resource.name)
            if (unavailable != null) {
                skippedTasks += SkippedTask(configured.customLabel ?: task.label.ifBlank { task.name }, unavailable)
                continue
            }
            if (configured.instanceId.isBlank() || !seenInstanceIds.add(configured.instanceId)) {
                diagnostics += runtimeError(
                    "task:${task.name}",
                    uiTextFromFramework(
                        "[${PiConfigErrorCode.CONFIG_ACK_WRONG_INSTANCE}] Duplicate or blank taskInstanceId '${configured.instanceId}' for task ${task.name}",
                    ),
                )
                continue
            }

            // AR-041：防止过期的已保存路线或检测器配置被静默回退为全部砍伐、错误材质或错误检测后端。
            val routeControls = ConfigurationResolver.protectedRouteControlsForEntry(task.entry)
            var routeControlInvalid = false
            for ((modeKey, parameter) in routeControls) {
                val savedMode = configured.optionValues[modeKey]
                val supportedCases = (definition.options[modeKey] as? OptionDefinition.Choice)?.cases.orEmpty()
                if (savedMode != null &&
                    (savedMode !is OptionValue.SingleCase || supportedCases.none { it.name == savedMode.case })
                ) {
                    diagnostics += runtimeError(
                        "task:${task.name}",
                        DiagnosticMessages.invalidInput(
                            option = modeKey,
                            input = parameter,
                            detail = "Choose a listed route option before running this task.",
                        ),
                    )
                    routeControlInvalid = true
                }
            }
            if (routeControlInvalid) continue

            val patches = mutableListOf<JsonObject>()
            if (task.pipelineOverride.isNotEmpty()) patches += task.pipelineOverride
            // 协议「Option 覆盖顺序」：task 基础 → global → resource → controller → task option
            patches += globalPatches
            patches += resourcePatches
            patches += controllerPatches
            compileOptions(
                definition = definition,
                optionNames = task.optionNames,
                values = configured.optionValues,
                scopeLabel = "task:${task.name}",
                controllerName = controller.name,
                resourceName = resource.name,
                patches = patches,
                diagnostics = diagnostics,
            )
            if (task.entry == REDEEM_TASK_ENTRY && redeemInjection != null) {
                buildRedeemInjectionPatch(patches, redeemInjection)?.let { patches += it }
            }
            if (task.entry == AlbumProgressStore.ALBUM_SYNC_TASK_ENTRY && albumSyncCheckpoint != null) {
                AlbumProgressStore.buildResumePatch(patches, albumSyncCheckpoint)?.let { patches += it }
            }
            if (task.entry == AUTO_COOKING_TASK_ENTRY && cookingBackpackState != null) {
                patches += buildCookingBackpackInjectionPatch(patches, cookingBackpackState)
            }
            if (task.entry == RECIPE_EXPLORE_TASK_ENTRY && cookingBackpackState != null) {
                buildRecipeExploreBackpackInjectionPatch(patches, cookingBackpackState)?.let { patches += it }
            }
            val mergedPatches = buildMergedPatches(basePipelineNodes, task.entry, patches)
            val summaryExtras = validateAndBuildTaskSummaryExtras(
                definition = definition,
                task = task,
                configured = configured,
                controllerLabel = controller.label.ifBlank { controller.name },
                basePipelineNodes = basePipelineNodes,
                mergedPatches = mergedPatches,
                diagnostics = diagnostics,
            )

            // 配置到 agent 的中间态只有这里能看到：MaaFramework 侧的日志在 release 包里读不到；
            // UI 侧高频派生摘要（emitDebugLog=false）不重复刷屏落盘，避免 app.log 膨胀与主线程 I/O 抖动
            if (emitDebugLog) {
                Timber.tag("RunPlan").d(
                    "task=%s instanceId=%s optionKeys=%s patchCount=%d patches=%s",
                    task.name,
                    configured.instanceId,
                    configured.optionValues.keys.joinToString(","),
                    mergedPatches.size,
                    mergedPatches.joinToString(" | "),
                )
            }
            val dependency = PetitTaskDependencyRegistry.resolve(task.name, task.entry)
            val baseTelemetry = TelemetrySummary.summarize(definition, task.optionNames, configured.optionValues)
            runtimeTasks += RuntimeTask(
                taskName = task.name,
                entry = task.entry,
                // 必须深合并成一个 patch 再交出去：MaaFramework 对 custom_action_param 是整对象替换，
                // 不是递归合并。拆成多个 patch 时后一个只有自己的 key，会把前面所有字段盖掉，
                // 实测「时长=15分钟 + 自动领足迹=开」就是这么来的（用户改了也不生效）
                pipelineOverrides = mergedPatches,
                label = configured.customLabel?.takeIf(String::isNotBlank) ?: task.label.ifBlank { task.name },
                telemetryOptions = baseTelemetry + summaryExtras,
                taskInstanceId = configured.instanceId,
                taskAttempt = 1,
                providesWorldReady = dependency.providesWorldReady,
                requiresWorldReady = dependency.requiresWorldReady,
                taskCategory = dependency.category,
            )
        }

        // 有可执行任务才让整轮级诊断参与判定：任务全禁用的配置该报 NoExecutableTasks，
        // 不该因为一个跑不到的 global / resource option 缺 default_case 变成 Invalid
        if (runtimeTasks.isNotEmpty()) {
            diagnostics += globalDiagnostics
            diagnostics += resourceDiagnostics
            diagnostics += controllerDiagnostics
        }

        if (diagnostics.any { it.severity == DiagnosticSeverity.Error }) {
            return RunPlanResult.Invalid(diagnostics)
        }
        if (runtimeTasks.isEmpty()) return RunPlanResult.NoExecutableTasks

        return RunPlanResult.Success(
            RunPlan(
                projectName = definition.name,
                projectVersion = definition.version,
                controller = controller,
                resource = resource,
                runConfigurationId = runConfiguration.id,
                tasks = runtimeTasks,
                agents = definition.agents,
                piEnv = if (definition.agents.isEmpty()) {
                    emptyMap()
                } else {
                    PiAgentEnv.build(
                        projectVersion = definition.version,
                        controller = controller,
                        resource = resource,
                        translations = definition.translations,
                        clientVersion = clientVersion,
                        clientLanguage = clientLanguage,
                        userDataDir = userDataDir,
                    )
                },
                skippedTasks = skippedTasks,
                continueOnFailure = continueOnFailure,
                maxConsecutiveFailures = maxConsecutiveFailures.coerceIn(
                    QueueResilienceConfig.MIN_CONSECUTIVE_FAILURES,
                    QueueResilienceConfig.MAX_CONSECUTIVE_FAILURES,
                ),
                autoRelaunchEnabled = autoRelaunchEnabled,
                autoRelaunchMaxAttempts = AppRecoveryPolicyConfig.clampMaxAttempts(autoRelaunchMaxAttempts),
                skipStartAppWhenInWorld = skipStartAppWhenInWorld,
                autoRelaunchOnUnexpectedTaskFailure = autoRelaunchOnUnexpectedTaskFailure,
                autoRelaunchResetAttemptsOnRecovery = autoRelaunchResetAttemptsOnRecovery,
                traceId = TraceContext.sanitizeTraceId(traceId) ?: TraceContext.generateTraceId(),
                spanId = TraceContext.sanitizeSpanId(spanId) ?: TraceContext.generateSpanId(),
                presetName = resolveBuiltinPresetName(definition, runConfiguration),
                runDurationLimitMinutes = RunDurationLimit.normalizeOrNull(runConfiguration.runDurationLimitMinutes),
            ),
        )
    }

    /** 仅解析 `interface.json` 中声明的内置预设 ID；自定义名称绝不透传给遥测。 */
    private fun resolveBuiltinPresetName(
        definition: ProjectDefinition,
        runConfiguration: RunConfiguration,
    ): String? {
        val explicit = runConfiguration.presetName?.trim()?.takeIf(String::isNotEmpty)
        if (explicit != null) {
            return definition.templates.firstOrNull { it.name == explicit }?.name
        }
        return definition.templates.firstOrNull {
            it.name == runConfiguration.name || it.label == runConfiguration.name
        }?.name
    }

    /** 从冻结后的 [RunPlan] 生成纯巡逻/海钓任务的运行摘要列表，供运行状态展示与会话日志统一消费。 */
    fun summarizePatrolRun(
        plan: RunPlan,
        touchBackendOverride: String? = null,
        actualModelOverride: String? = null,
    ): List<PatrolRunSummary> {
        val resolvedTouch = touchBackendOverride?.takeIf(String::isNotBlank)
            ?: plan.controller.label.ifBlank { plan.controller.name }
        return plan.tasks.mapNotNull { task ->
            val opts = task.telemetryOptions
            val isCoastal = task.entry == PiPipelineDeepMerger.ACTION_COASTAL_FISHING ||
                SUMMARY_KEY_PATROL_ONLY in opts
            if (!isCoastal) return@mapNotNull null

            val normalized = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
                baseNodes = emptyMap(),
                entryNode = task.entry,
                mergedOverrides = task.pipelineOverrides,
            )?.let { param ->
                PiPipelineDeepMerger.normalizeAndValidateActionParam(task.entry, param) as? PiNormalizedConfigResult.Valid
            }
            val expected = normalized?.normalizedExpected
            val patrolOnly = expected?.get("patrol_only")?.jsonPrimitive?.booleanOrNull
                ?: opts[SUMMARY_KEY_PATROL_ONLY]?.toBooleanStrictOrNull()
                ?: false
            val useMap = expected?.get("use_map")?.jsonPrimitive?.booleanOrNull
                ?: opts[SUMMARY_KEY_USE_MAP]?.toBooleanStrictOrNull()
                ?: true
            val continuousSprint = expected?.get("continuous_sprint")?.jsonPrimitive?.booleanOrNull
                ?: opts[SUMMARY_KEY_CONTINUOUS_SPRINT]?.toBooleanStrictOrNull()
                ?: true
            val sprintMode = normalized?.requestedValues?.get("sprint_mode")?.jsonPrimitive?.content
                ?.lowercase(Locale.ROOT)
                ?: opts[SUMMARY_KEY_SPRINT_MODE]?.lowercase(Locale.ROOT)
                ?: if (continuousSprint) ConfigurationResolver.SPRINT_CASE_ALWAYS else ConfigurationResolver.SPRINT_CASE_OFF
            val patrolMode = expected?.get("patrol_mode")?.jsonPrimitive?.content
                ?: opts[SUMMARY_KEY_PATROL_MODE]
                ?: "loop"
            val customStop = expected?.get("custom_stop")?.jsonPrimitive?.booleanOrNull ?: false
            val effectiveSeconds = expected?.get("effective_patrol_seconds")?.jsonPrimitive?.intOrNull
                ?: opts[SUMMARY_KEY_EFFECTIVE_PATROL_SECONDS]?.toIntOrNull()
                ?: 900
            val catchLimitActive = expected?.get("catch_limit_active")?.jsonPrimitive?.booleanOrNull
                ?: opts[SUMMARY_KEY_CATCH_LIMIT_ACTIVE]?.toBooleanStrictOrNull()
                ?: !patrolOnly
            val useOnnx = expected?.get("use_onnx")?.jsonPrimitive?.booleanOrNull
                ?: opts[SUMMARY_KEY_USE_ONNX]?.toBooleanStrictOrNull()
                ?: true
            // 05-B：预期模型来自静态计划推导，实际模型仅接受运行期已核验覆写/ACK，绝不提前预填
            val expectedModel = opts[SUMMARY_KEY_EXPECTED_MODEL]?.takeIf(String::isNotBlank)
                ?: defaultModelSummary(useOnnx)
            val actualModel = actualModelOverride?.trim()?.takeIf(String::isNotBlank)
            val semanticHash = normalized?.semanticHash
                ?: opts[SUMMARY_KEY_SEMANTIC_HASH].orEmpty()

            PatrolRunSummary(
                taskInstanceId = task.taskInstanceId,
                taskName = task.taskName,
                label = task.label,
                patrolOnly = patrolOnly,
                useMap = useMap,
                mapDisabled = !useMap,
                continuousSprint = continuousSprint,
                sprintMode = sprintMode,
                patrolMode = patrolMode,
                patrolModeDisplay = patrolModeDisplay(patrolMode),
                effectivePatrolSeconds = effectiveSeconds,
                effectiveLimitDisplay = formatEffectiveLimitDisplay(customStop, effectiveSeconds),
                catchLimitActive = catchLimitActive,
                useOnnx = useOnnx,
                expectedModelSummary = expectedModel,
                actualModelSummary = actualModel,
                touchBackend = resolvedTouch,
                semanticHash = semanticHash,
            )
        }
    }

    /**
     * 为整轮 [RunPlan] 生成确定性的 S1 v2 配置戳记列表（[RunLauncher] 注戳与 [SqliteRunTelemetryHook] 登记共用）。
     * 同一任务序列在两端产出逐字节一致的 `sequence`、`configHash`、`semanticHash` 与 `requirePatrolOnly`。
     */
    fun buildTaskConfigStamps(
        sessionId: String,
        plan: RunPlan,
        basePipelineNodes: Map<String, JsonObject> = emptyMap(),
        requirePatrolOnlyResolver: (RuntimeTask) -> Boolean? = { task ->
            if (task.entry == PiPipelineDeepMerger.ACTION_COASTAL_FISHING) {
                task.telemetryOptions[SUMMARY_KEY_PATROL_ONLY]?.toBooleanStrictOrNull()
            } else {
                null
            }
        },
    ): List<PiRunConfigStamp> = plan.tasks.mapIndexed { index, task ->
        val seq = index + 1
        val paramNode = actionParamNodeForEntry(task.entry)
        val effectiveParam = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
            baseNodes = basePipelineNodes,
            entryNode = paramNode,
            mergedOverrides = task.pipelineOverrides,
        )
        val hasCustomParam = effectiveParam != null && (
            effectiveParam.isNotEmpty() ||
                task.entry == PiPipelineDeepMerger.ACTION_COASTAL_FISHING ||
                basePipelineNodes[paramNode]?.containsKey("custom_action_param") == true
            )
        val requirePatrolOnly = requirePatrolOnlyResolver(task)
        val normalized = if (hasCustomParam) {
            PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = task.entry,
                customActionParam = effectiveParam,
                requirePatrolOnly = requirePatrolOnly,
            ) as? PiNormalizedConfigResult.Valid
        } else {
            null
        }
        val semanticHash = normalized?.semanticHash.orEmpty()
        val expectsAck = PiPipelineDeepMerger.willInjectStamp(
            baseNodes = basePipelineNodes,
            entryNode = paramNode,
            mergedOverrides = task.pipelineOverrides,
            semanticHash = semanticHash,
        )
        PiPipelineDeepMerger.stampTaskOverride(
            sessionId = sessionId,
            taskName = task.taskName,
            entryNode = task.entry,
            mergedOverrides = task.pipelineOverrides,
            taskInstanceId = task.taskInstanceId,
            action = task.entry,
            sequence = seq,
            semanticHash = semanticHash,
            requestedJson = normalized?.let { PiPipelineDeepMerger.encodeCanonicalObject(it.requestedValues) }.orEmpty(),
            expectedSemanticJson = normalized?.canonicalSemanticJson.orEmpty(),
            requirePatrolOnly = normalized?.requirePatrolOnly ?: requirePatrolOnly,
            expectsAck = expectsAck,
        )
    }

    private fun buildMergedPatches(
        basePipelineNodes: Map<String, JsonObject>,
        entryNode: String,
        patches: List<JsonObject>,
    ): List<JsonObject> {
        if (basePipelineNodes.isEmpty()) return mergePatches(patches)
        if (patches.isNotEmpty()) {
            return PiPipelineDeepMerger.mergeWithBaseParams(basePipelineNodes, patches)
        }
        // 当基础 pipeline 声明了 custom_action_param 但本任务未选任何 option 时，也把基础参数冻结进 override，
        // 确保 SqliteRunTelemetryHook 与 RunLauncher 看到同一份参数并算出同一语义哈希
        val baseParam = basePipelineNodes[entryNode]?.get("custom_action_param") as? JsonObject
        if (baseParam != null && baseParam.isNotEmpty() && entryNode == PiPipelineDeepMerger.ACTION_COASTAL_FISHING) {
            return PiPipelineDeepMerger.mergeWithBaseParams(
                basePipelineNodes,
                listOf(JsonObject(mapOf(entryNode to JsonObject(mapOf("custom_action_param" to baseParam))))),
            )
        }
        return emptyList()
    }

    private fun validateAndBuildTaskSummaryExtras(
        definition: ProjectDefinition,
        task: TaskDefinition,
        configured: ConfiguredTask,
        controllerLabel: String,
        basePipelineNodes: Map<String, JsonObject>,
        mergedPatches: List<JsonObject>,
        diagnostics: MutableList<Diagnostic>,
    ): Map<String, String> {
        val paramNode = actionParamNodeForEntry(task.entry)
        val effectiveParam = PiPipelineDeepMerger.extractEffectiveCustomActionParam(
            baseNodes = basePipelineNodes,
            entryNode = paramNode,
            mergedOverrides = mergedPatches,
        )
        if (effectiveParam == null) {
            diagnostics += runtimeError(
                "task:${task.name}",
                uiTextFromFramework(
                    "[${PiConfigErrorCode.CONFIG_INVALID_JSON}] custom_action_param for $paramNode must be a JSON object",
                ),
            )
            return emptyMap()
        }
        if (task.entry != PiPipelineDeepMerger.ACTION_COASTAL_FISHING) {
            return emptyMap()
        }

        val patrolOption = definition.options[ConfigurationResolver.OPTION_COASTAL_PATROL_ONLY] as? OptionDefinition.Choice
        val hasPatrolOption = ConfigurationResolver.OPTION_COASTAL_PATROL_ONLY in task.optionNames && patrolOption != null
        val selectedPatrolCase = if (hasPatrolOption) {
            patrolOption.selectedCase(configured.optionValues[ConfigurationResolver.OPTION_COASTAL_PATROL_ONLY])?.name
        } else {
            null
        }
        val basePatrolOnly = (basePipelineNodes[task.entry]?.get("custom_action_param") as? JsonObject)
            ?.get("patrol_only")
            ?.let { it as? JsonPrimitive }
            ?.takeIf { !it.isString }
            ?.booleanOrNull
        val requirePatrolOnly: Boolean? = when {
            selectedPatrolCase == "on" -> true
            selectedPatrolCase == "off" -> false
            basePatrolOnly == true -> true
            else -> null
        }

        return when (
            val normalized = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = task.entry,
                customActionParam = effectiveParam,
                requirePatrolOnly = requirePatrolOnly,
            )
        ) {
            is PiNormalizedConfigResult.Rejected -> {
                diagnostics += runtimeError(
                    "task:${task.name}",
                    uiTextFromFramework("[${normalized.errorCode}] ${normalized.detail}"),
                )
                emptyMap()
            }

            is PiNormalizedConfigResult.Valid -> {
                val expected = normalized.normalizedExpected
                val patrolOnly = expected["patrol_only"]!!.jsonPrimitive.booleanOrNull == true
                val useMap = expected["use_map"]!!.jsonPrimitive.booleanOrNull != false
                val continuousSprint = expected["continuous_sprint"]!!.jsonPrimitive.booleanOrNull != false
                val sprintMode = normalized.requestedValues["sprint_mode"]?.jsonPrimitive?.content
                    ?.lowercase(Locale.ROOT)
                    ?: if (continuousSprint) ConfigurationResolver.SPRINT_CASE_ALWAYS else ConfigurationResolver.SPRINT_CASE_OFF
                val patrolMode = expected["patrol_mode"]!!.jsonPrimitive.content
                val customStop = expected["custom_stop"]!!.jsonPrimitive.booleanOrNull == true
                val effectiveSeconds = expected["effective_patrol_seconds"]!!.jsonPrimitive.intOrNull ?: 900
                val catchLimitActive = expected["catch_limit_active"]!!.jsonPrimitive.booleanOrNull == true
                val useOnnx = expected["use_onnx"]!!.jsonPrimitive.booleanOrNull != false
                linkedMapOf(
                    SUMMARY_KEY_PATROL_ONLY to patrolOnly.toString(),
                    SUMMARY_KEY_USE_MAP to useMap.toString(),
                    SUMMARY_KEY_MAP_DISABLED to (!useMap).toString(),
                    SUMMARY_KEY_CONTINUOUS_SPRINT to continuousSprint.toString(),
                    SUMMARY_KEY_SPRINT_MODE to sprintMode,
                    SUMMARY_KEY_PATROL_MODE to patrolMode,
                    SUMMARY_KEY_PATROL_MODE_LABEL to patrolModeDisplay(patrolMode),
                    SUMMARY_KEY_EFFECTIVE_PATROL_SECONDS to effectiveSeconds.toString(),
                    SUMMARY_KEY_EFFECTIVE_PATROL_LIMIT to formatEffectiveLimitDisplay(customStop, effectiveSeconds),
                    SUMMARY_KEY_CATCH_LIMIT_ACTIVE to catchLimitActive.toString(),
                    SUMMARY_KEY_USE_ONNX to useOnnx.toString(),
                    // 05-B：静态计划仅写入预期模型，严禁预填 actual_model
                    SUMMARY_KEY_EXPECTED_MODEL to defaultModelSummary(useOnnx),
                    SUMMARY_KEY_TOUCH_BACKEND to controllerLabel,
                    SUMMARY_KEY_SEMANTIC_HASH to normalized.semanticHash,
                )
            }
        }
    }

    private fun patrolModeDisplay(patrolMode: String): String =
        if (patrolMode == "one_way") "one_way" else "loop"

    private fun formatEffectiveLimitDisplay(customStop: Boolean, effectiveSeconds: Int): String = when {
        customStop && effectiveSeconds >= 86_400 -> "unbounded(24h)"
        effectiveSeconds % 60 == 0 -> "${effectiveSeconds / 60}m"
        else -> "${effectiveSeconds}s"
    }

    private fun defaultModelSummary(useOnnx: Boolean): String =
        if (useOnnx) "coastal_seg.onnx(ONNX)" else "hsv_fallback(no_onnx)"

    /** 每作用域独立 processed set；同名 option 至多处理一次 */
    private fun compileOptions(
        definition: ProjectDefinition,
        optionNames: List<String>,
        values: Map<String, OptionValue>,
        scopeLabel: String,
        controllerName: String,
        resourceName: String,
        patches: MutableList<JsonObject>,
        diagnostics: MutableList<Diagnostic>,
    ) {
        val processed = mutableSetOf<String>()

        fun compile(name: String) {
            if (!processed.add(name)) return
            val option = definition.options[name]
            if (option == null) {
                // 有意跳过的（如 hotkey）加载时已记 warning，不能让它把整轮判成 Invalid
                if (name !in definition.skippedOptionNames) {
                    diagnostics += runtimeError(scopeLabel, DiagnosticMessages.missingReference("option", name))
                }
                return
            }
            // 见 OptionApplicability：不满足即整个跳过，且不记诊断
            if (!option.applicability.matches(controllerName, resourceName)) return
            when (option) {
                is OptionDefinition.Choice -> {
                    // 存的 case 失效与未设值同样回落，与 Resolver 同源
                    val case = option.selectedCase(values[name])
                    if (case == null) {
                        diagnostics += runtimeError(
                            scopeLabel,
                            DiagnosticMessages.optionUnsetWithoutDefault(name),
                        )
                        return
                    }
                    if (case.pipelineOverride.isNotEmpty()) patches += case.pipelineOverride
                    case.childOptionNames.forEach { compile(it) }
                }

                is OptionDefinition.Checkbox -> {
                    val selected = option.selectedCases(values[name]).toSet()
                    // 协议要求不带着不满足上下限的选择启动；PI 更新后收紧了限制，旧配置也在这里拦
                    if (!option.acceptsCount(selected.size)) {
                        diagnostics += runtimeError(
                            scopeLabel,
                            DiagnosticMessages.checkboxCountOutOfRange(
                                name,
                                selected.size,
                                option.minCount,
                                option.maxCount,
                            ),
                        )
                        return
                    }
                    // patch 按 definition 声明序，不按用户勾选序
                    for (case in option.cases) {
                        if (case.name !in selected) continue
                        if (case.pipelineOverride.isNotEmpty()) patches += case.pipelineOverride
                        case.childOptionNames.forEach { compile(it) }
                    }
                }

                is OptionDefinition.Input -> {
                    val inputValues = (values[name] as? OptionValue.Inputs)?.values ?: emptyMap()
                    val fields = mutableMapOf<String, Pair<InputFieldDefinition, String>>()
                    var valid = true
                    for (field in option.fields) {
                        val raw = inputValues[field.name] ?: field.default
                        val customHsvValid = name != "PondFish_CustomHSV" || isValidCustomHsvSpec(raw)
                        val screenshotDirValid =
                            field.name != "radiant_screenshot_dir" || isValidRadiantScreenshotDirSpec(raw)
                        if (!customHsvValid || !screenshotDirValid ||
                            !validateInputCandidate(field.pipelineType, field.verify, raw)
                        ) {
                            diagnostics += runtimeError(
                                scopeLabel,
                                DiagnosticMessages.invalidInput(
                                    option = name,
                                    input = field.name,
                                    detail = field.patternMessage ?: field.displayValue(raw),
                                ),
                            )
                            valid = false
                        }
                        fields[field.name] = field to raw
                    }
                    if (!valid) return
                    val substituted = substitute(option.pipelineOverride, fields, scopeLabel, name, diagnostics)
                    if (substituted.isNotEmpty()) patches += substituted
                }
            }
        }

        optionNames.forEach { compile(it) }
    }

    /**
     * 把同节点的 patch 深合并成一个
     *
     * MaaFramework 的 `custom_action_param` 是按 key 整对象替换的，不是递归合并：多个 patch
     * 各带一个字段时，后一个会把前一个整个对象盖掉——结果只有最后一个 option 生效，
     * 其余全部回落 agent 默认值（实测「时长=15分+自动领足迹=开」）。
     */
    private fun mergePatches(patches: List<JsonObject>): List<JsonObject> {
        if (patches.size <= 1) return patches
        var merged: JsonObject = JsonObject(emptyMap())
        for (patch in patches) merged = deepMerge(merged, patch)
        return listOf(merged)
    }

    private fun deepMerge(base: JsonObject, overlay: JsonObject): JsonObject {
        if (base.isEmpty()) return overlay
        val out = base.toMutableMap()
        for ((key, value) in overlay) {
            val existing = out[key]
            out[key] = if (existing is JsonObject && value is JsonObject) {
                deepMerge(existing, value)
            } else {
                value
            }
        }
        return JsonObject(out)
    }

    private fun substitute(
        element: JsonObject,
        fields: Map<String, Pair<InputFieldDefinition, String>>,
        scopeLabel: String,
        optionName: String,
        diagnostics: MutableList<Diagnostic>,
    ): JsonObject =
        substituteElement(element, fields, scopeLabel, optionName, diagnostics) as JsonObject

    private fun substituteElement(
        element: JsonElement,
        fields: Map<String, Pair<InputFieldDefinition, String>>,
        scopeLabel: String,
        optionName: String,
        diagnostics: MutableList<Diagnostic>,
    ): JsonElement = when (element) {
        is JsonObject -> JsonObject(
            element.mapValues { (_, v) -> substituteElement(v, fields, scopeLabel, optionName, diagnostics) },
        )

        is JsonArray -> JsonArray(
            element.map { substituteElement(it, fields, scopeLabel, optionName, diagnostics) },
        )

        is JsonPrimitive -> {
            if (!element.isString) {
                element
            } else {
                substituteString(element.content, fields, scopeLabel, optionName, diagnostics)
            }
        }
    }

    private fun substituteString(
        content: String,
        fields: Map<String, Pair<InputFieldDefinition, String>>,
        scopeLabel: String,
        optionName: String,
        diagnostics: MutableList<Diagnostic>,
    ): JsonElement {
        // 未命中的 {…} 原样透传：可能是运行期节点表达式，不全是 input 引用
        // 整个 string 恰好是 placeholder 时按 pipelineType 保留类型
        val whole = PLACEHOLDER.matchEntire(content)
        if (whole != null) {
            val (field, raw) = fields[whole.groupValues[1]] ?: return JsonPrimitive(content)
            return typedPrimitive(field, raw, scopeLabel, optionName, diagnostics)
                ?: JsonPrimitive(content)
        }
        val replaced = PLACEHOLDER.replace(content) { match ->
            fields[match.groupValues[1]]?.second ?: match.value
        }
        return JsonPrimitive(replaced)
    }

    private fun typedPrimitive(
        field: InputFieldDefinition,
        raw: String,
        scopeLabel: String,
        optionName: String,
        diagnostics: MutableList<Diagnostic>,
    ): JsonPrimitive? = when (field.pipelineType) {
        PipelineType.StringType -> JsonPrimitive(raw)
        PipelineType.IntType -> raw.toLongOrNull()?.let { JsonPrimitive(it) } ?: run {
            diagnostics += runtimeError(
                scopeLabel,
                DiagnosticMessages.integerConversionFailed(optionName, field.displayValue(raw)),
            )
            null
        }

        PipelineType.BoolType -> raw.toBooleanStrictOrNull()?.let { JsonPrimitive(it) } ?: run {
            diagnostics += runtimeError(
                scopeLabel,
                DiagnosticMessages.booleanConversionFailed(optionName, field.displayValue(raw)),
            )
            null
        }
    }

    // 修复 [M-03]：支持组间/逗号/连字符旁空格，允许 H 分量跨 0° 红区回绕（如 166-12），S/V 严格要求下限 <= 上限。
    internal fun isValidCustomHsvSpec(raw: String): Boolean {
        if (raw.length > 512) return false
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) return false
        val groups = trimmed.split(';')
        if (groups.size !in 1..8) return false
        return groups.all { group ->
            val parts = group.split(',')
            if (parts.size != 3) return@all false
            parts.withIndex().all { (idx, part) ->
                val bounds = part.split('-')
                if (bounds.size != 2) return@all false
                val lower = bounds[0].trim().toIntOrNull() ?: return@all false
                val upper = bounds[1].trim().toIntOrNull() ?: return@all false
                val maxLimit = if (idx == 0) 179 else 255
                if (lower !in 0..maxLimit || upper !in 0..maxLimit) return@all false
                idx == 0 || lower <= upper
            }
        }
    }

    // 与 C++ is_safe_radiant_screenshot_dir_spec 保持一致：留空走默认目录；拒绝路径遍历、控制字符、通配符与系统敏感路径。
    internal fun isValidRadiantScreenshotDirSpec(raw: String): Boolean {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) return true
        if (trimmed.length > 240) return false
        if (trimmed.startsWith("\\\\") || trimmed.startsWith("//")) return false
        for (idx in trimmed.indices) {
            val c = trimmed[idx]
            if (c.code < 0x20 || c.code == 0x7F) return false
            if (c in "*?\"<>|") return false
            if (c == ':' && !(idx == 1 && trimmed[0].isLetter())) return false
        }
        val slashNorm = trimmed.replace('\\', '/')
        if (slashNorm.split('/').any { it == ".." }) return false
        val lower = slashNorm.lowercase(Locale.ROOT).trimEnd('/').ifEmpty { "/" }
        val blocked = listOf(
            "/", "c:", "c:/", "/system", "/vendor", "/product", "/apex",
            "/proc", "/sys", "/dev", "/etc", "/bin", "/sbin", "/root", "/boot",
            "c:/windows", "c:/program files",
        )
        return blocked.none { pref ->
            lower == pref || (pref != "/" && lower.startsWith("$pref/"))
        }
    }

    private fun runtimeError(source: String, message: UiText) = Diagnostic.error(source, message)
}
