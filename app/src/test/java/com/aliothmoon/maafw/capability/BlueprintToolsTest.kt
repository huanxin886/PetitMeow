package com.aliothmoon.maafw.capability

import com.aliothmoon.maafw.ai.AiChatOrchestrator
import com.aliothmoon.maafw.ai.AiChatResponse
import com.aliothmoon.maafw.ai.AiClientResult
import com.aliothmoon.maafw.ai.AiSettingsStore
import com.aliothmoon.maafw.ai.AiToolCall
import com.aliothmoon.maafw.ai.FakeAiChatTransport
import com.aliothmoon.maafw.ai.InMemorySharedPreferences
import com.aliothmoon.maafw.ai.JvmAesGcmSecretCipher
import com.aliothmoon.maafw.blueprint.BlueprintContractConstants
import com.aliothmoon.maafw.blueprint.BlueprintDocument
import com.aliothmoon.maafw.blueprint.BlueprintJsonCodec
import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.blueprint.BlueprintTarget
import com.aliothmoon.maafw.blueprint.BlueprintTargetSet
import com.aliothmoon.maafw.blueprint.ExecutionJournal
import com.aliothmoon.maafw.blueprint.ExecutionOperationKey
import com.aliothmoon.maafw.blueprint.GridRect
import com.aliothmoon.maafw.config.UserConfigurationStore
import com.aliothmoon.maafw.domain.ProjectDefinition
import com.aliothmoon.maafw.domain.RemoteBackend
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.RunMode
import com.aliothmoon.maafw.domain.TaskDefinition
import com.aliothmoon.maafw.domain.TaskGroupDefinition
import com.aliothmoon.maafw.domain.UserConfiguration
import com.aliothmoon.maafw.i18n.UiText
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.runner.ExecutionResult
import com.aliothmoon.maafw.runner.PetitAgentEnv
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunnerCommandResult
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import io.mockk.coEvery
import io.mockk.every
import io.mockk.mockk
import kotlinx.coroutines.CoroutineScope
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.SupervisorJob
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import org.junit.Assert.assertEquals
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.File

class BlueprintToolsTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    private lateinit var filesRoot: File
    private lateinit var piRoot: File
    private lateinit var cacheDir: File
    private lateinit var platform: CapabilityPlatform
    private lateinit var registry: CapabilityRegistry
    private val startedPlans = mutableListOf<RunPlan>()

    @Before
    fun setUp() {
        filesRoot = tempFolder.newFolder("files")
        piRoot = File(filesRoot, "pi").apply { mkdirs() }
        File(piRoot, "resource/image").mkdirs()
        File(piRoot, "resource/presets").mkdirs()
        cacheDir = tempFolder.newFolder("cache")
        startedPlans.clear()

        val def = ProjectDefinition(
            name = "PetitMeow",
            version = "0.3.5-test",
            resources = listOf(ResourceDefinition(name = "default", paths = listOf("resource"))),
            groups = listOf(TaskGroupDefinition("mapping", "Mapping")),
            tasks = listOf(
                TaskDefinition(
                    name = "PetitPlanetBlueprintBuild",
                    entry = "PetitPlanetBlueprintBuild",
                    label = "Planet Blueprint Build",
                    description = "Experimental blueprint build",
                    groups = listOf("mapping"),
                    optionNames = emptyList(),
                    pipelineOverride = JsonObject(emptyMap()),
                    controllers = emptyList(),
                    resources = emptyList(),
                    defaultCheck = false,
                ),
            ),
            options = emptyMap(),
            templates = emptyList(),
        )
        val cfgFlow = MutableStateFlow(
            UserConfiguration(
                initialized = true,
                activeConfigurationId = RunConfigurationId("p1"),
                configurations = listOf(
                    RunConfiguration(id = RunConfigurationId("p1"), name = "Main", tasks = emptyList()),
                ),
            ),
        )
        val configStore = object : UserConfigurationStore {
            override val data: Flow<UserConfiguration> = cfgFlow
            override suspend fun update(transform: (UserConfiguration) -> UserConfiguration): UserConfiguration {
                val next = transform(cfgFlow.value)
                cfgFlow.value = next
                return next
            }
        }
        val projectRepo = object : ProjectRepository {
            override val state: StateFlow<ProjectState> = MutableStateFlow(ProjectState.Ready(def, emptyList()))
            override suspend fun reload() = Unit
            override suspend fun ensureLoaded() = Unit
        }
        val runnerState = MutableStateFlow(RunnerState(phase = RunnerPhase.Idle))
        val runnerPort = object : RunnerPort {
            override val state: StateFlow<RunnerState> = runnerState
            override val events: Flow<RunnerEventEnvelope> = MutableSharedFlow()
            override suspend fun start(plan: RunPlan, executionId: String): RunnerCommandResult {
                startedPlans += plan
                runnerState.value = RunnerState(
                    phase = RunnerPhase.Idle,
                    latestResult = ExecutionResult.Completed(emptyList()),
                )
                return RunnerCommandResult.Accepted
            }

            override suspend fun stop(): RunnerCommandResult = RunnerCommandResult.Accepted
        }

        val scope = CoroutineScope(SupervisorJob() + Dispatchers.Unconfined)
        platform = mockk(relaxed = true)
        every { platform.projectRepository } returns projectRepo
        every { platform.configurationStore } returns configStore
        every { platform.runnerPort } returns runnerPort
        every { platform.runLauncher } returns null
        every { platform.sessionLogStore } returns null
        every { platform.backupManager } returns ConfigBackupManager(tempFolder.newFolder("backups"), 10)
        every { platform.anchorStore } returns AnchorOverrideStore { piRoot }
        every { platform.redeemCodeStore } returns RedeemCodeStore(File(tempFolder.root, "redeem.json")) { piRoot }
        every { platform.pageLoopStore } returns PageLoopStore(File(tempFolder.root, "loops.json"))
        every { platform.sessionOverrideStore } returns SessionOverrideStore()
        every { platform.executionTracker } returns CapabilityExecutionTracker()
        every { platform.backgroundScope } returns scope
        every { platform.appFilesRoot() } returns filesRoot
        every { platform.piRootOrNull() } returns piRoot
        every { platform.cacheDir() } returns cacheDir
        every { platform.appVersion() } returns "0.3.5-test"
        every { platform.renderUiText(any<UiText>()) } returns "rendered"
        every { platform.currentBackend() } returns RemoteBackend.SHIZUKU
        every { platform.deviceInfo() } returns DeviceRuntimeInfo(
            device = "TestPhone",
            apiLevel = 35,
            screenWidth = 2400,
            screenHeight = 1080,
            safeInsets = PetitAgentEnv.SafeInsets.ZERO,
            backend = RemoteBackend.SHIZUKU,
            backendGranted = true,
            serviceConnected = true,
            batteryPct = 90,
            batteryCharging = false,
            fgsActive = false,
            telemetryEnabled = false,
            runMode = RunMode.BACKGROUND,
            appVersion = "0.3.5-test",
            foregroundDebugAllowed = false,
        )
        coEvery { platform.virtualDisplayInfo() } returns VirtualDisplayInfoSnapshot(displayId = 5)

        registry = CapabilityFactory.createRegistry(platform)
    }

    private fun allPermContext(): CapabilityContext =
        DefaultCapabilityContext(platform, permissionChecker = { true })

    private fun allTiers(): Set<PermissionTier> = PermissionTier.entries.toSet()

    @Test
    fun `end-to-end 8 blueprint tools and active blueprint MCP resource work cleanly`() = runTest {
        val ctx = allPermContext()

        // 1. blueprint_list_packs (empty)
        val emptyList = registry.invokeTool("blueprint_list_packs", JsonObject(emptyMap()), allTiers(), ctx)
        assertTrue(emptyList is CapabilityResult.Success)
        assertEquals(0, (emptyList as CapabilityResult.Success).data["count"]!!.jsonPrimitive.int)

        // 2. blueprint_upsert_pack (declarative AI/MCP design)
        val upsertArgs = buildJsonObject {
            put("pack_id", "ai_plaza")
            put("name", "AI Central Plaza")
            put("island_type", "island_template_a")
            put("activate", true)
            put(
                "keep_rects",
                buildJsonArray {
                    add(buildJsonObject { put("gx", 400); put("gz", 200); put("width", 2); put("height", 2) })
                },
            )
            put(
                "rects",
                buildJsonArray {
                    add(
                        buildJsonObject {
                            put("id", "plaza_floor")
                            put("gx", 404)
                            put("gz", 200)
                            put("width", 2)
                            put("height", 2)
                            put("operation", "PLACE_TILE")
                            put("build_level", 1)
                            put("terrain_tag", "marble")
                        },
                    )
                },
            )
            put(
                "lines",
                buildJsonArray {
                    add(
                        buildJsonObject {
                            put("id", "walkway")
                            put("from_gx", 404)
                            put("from_gz", 203)
                            put("to_gx", 406)
                            put("to_gz", 203)
                            put("operation", "PLACE_TILE")
                            put("terrain_tag", "cobble")
                            put("depends_on", buildJsonArray { add(kotlinx.serialization.json.JsonPrimitive("plaza_floor")) })
                        },
                    )
                },
            )
            put(
                "cells",
                buildJsonArray {
                    add(
                        buildJsonObject {
                            put("id", "statue")
                            put("gx", 407)
                            put("gz", 203)
                            put("operation", "PLACE_OBJECT")
                            put("catalog_id", "fountain_small")
                            put("rotation_deg", 0)
                            put("depends_on", buildJsonArray { add(kotlinx.serialization.json.JsonPrimitive("walkway")) })
                        },
                    )
                },
            )
        }
        val upserted = registry.invokeTool("blueprint_upsert_pack", upsertArgs, allTiers(), ctx)
        assertTrue(upserted is CapabilityResult.Success)
        val upsertData = (upserted as CapabilityResult.Success).data
        assertEquals("ai_plaza", upsertData["pack_id"]!!.jsonPrimitive.content)
        assertTrue(upsertData["activated"]!!.jsonPrimitive.boolean)
        assertEquals(3, upsertData["topological_order"]!!.jsonArray.size)

        // 3. blueprint_import_pack_json (user upload)
        val userDoc = BlueprintDocument(
            schemaVersion = 1,
            blueprintId = "user_garden",
            revision = 1,
            templateMapKey = "island_template_b",
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            metersPerCell = 0.6,
            scope = listOf(GridRect(420, 220, 5, 5)),
            protectedZones = listOf(GridRect(420, 220, 1, 1)),
            targets = listOf(
                BlueprintTarget(
                    id = "g1",
                    kind = "terrain",
                    gx = 422,
                    gz = 222,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 1),
                ),
            ),
        )
        val importRes = registry.invokeTool(
            "blueprint_import_pack_json",
            buildJsonObject {
                put("blueprint_json", BlueprintJsonCodec.encodeBlueprint(userDoc))
                put("name", "User Garden")
                put("activate", false)
            },
            allTiers(),
            ctx,
        )
        assertTrue(importRes is CapabilityResult.Success)

        // 4. blueprint_list_packs with source filter
        val aiOnly = registry.invokeTool(
            "blueprint_list_packs",
            buildJsonObject { put("source", "ai_mcp") },
            allTiers(),
            ctx,
        ) as CapabilityResult.Success
        assertEquals(1, aiOnly.data["count"]!!.jsonPrimitive.int)

        // 5. blueprint_inspect_pack with pagination & active MCP resource
        val inspected = registry.invokeTool(
            "blueprint_inspect_pack",
            buildJsonObject { put("offset", 0); put("limit", 2) },
            allTiers(),
            ctx,
        ) as CapabilityResult.Success
        assertEquals(3, inspected.data["total_targets"]!!.jsonPrimitive.int)
        assertEquals(2, inspected.data["targets"]!!.jsonArray.size)
        assertEquals("world-cell-v1", inspected.data["contract"]!!.jsonObject["coordinate_version"]!!.jsonPrimitive.content)

        val (mime, resBody) = registry.readResource("petitmeow://blueprints/active", ctx).getOrThrow()
        assertEquals("application/json", mime)
        val resObj = Json.parseToJsonElement(resBody).jsonObject
        assertEquals("ai_plaza", resObj["active_pack_id"]!!.jsonPrimitive.content)
        assertEquals(2, resObj["pack_count"]!!.jsonPrimitive.int)

        // 6. blueprint_diff_and_plan
        val diffRes = registry.invokeTool(
            "blueprint_diff_and_plan",
            buildJsonObject { put("batch_limit", 3) },
            allTiers(),
            ctx,
        ) as CapabilityResult.Success
        val progress = diffRes.data["progress"]!!.jsonObject
        // 4 + 3 terrain cells + 1 object = 8 targets, all honestly UNKNOWN without world snapshot
        assertEquals(8, progress["total_targets"]!!.jsonPrimitive.int)
        assertEquals(8, progress["unknown"]!!.jsonPrimitive.int)
        assertEquals(0, progress["already_present"]!!.jsonPrimitive.int)
        assertEquals("BLOCKED_CALIBRATION_REQUIRED", diffRes.data["calibration_gate"]!!.jsonObject["status"]!!.jsonPrimitive.content)

        // 7. blueprint_dispatch_build: verified_batch must be blocked by calibration gate, dry_run succeeds
        val blockedLive = registry.invokeTool(
            "blueprint_dispatch_build",
            buildJsonObject { put("execution_mode", "verified_batch") },
            allTiers(),
            ctx,
        )
        assertTrue(blockedLive is CapabilityResult.Failure)
        assertEquals("calibration_gate_blocked", (blockedLive as CapabilityResult.Failure).code)
        assertEquals(0, startedPlans.size)

        val dryRunOk = registry.invokeTool(
            "blueprint_dispatch_build",
            buildJsonObject {
                put("execution_mode", "dry_run")
                put("batch_limit", 5)
            },
            allTiers(),
            ctx,
        )
        assertTrue(dryRunOk is CapabilityResult.Success)
        val dispatchData = (dryRunOk as CapabilityResult.Success).data
        assertTrue(dispatchData["dispatched"]!!.jsonPrimitive.boolean)
        assertEquals("PetitPlanetBlueprintBuild", dispatchData["task"]!!.jsonPrimitive.content)
        assertEquals("dry_run", dispatchData["execution_mode"]!!.jsonPrimitive.content)
        assertEquals(false, dispatchData["live_visual_calibration_handoff"]!!.jsonPrimitive.boolean)
        assertEquals(1, startedPlans.size)

        // 7b. Explicit relative-viewport live opt-in (verify_island_match=false + skip_unknown_safe_only) delegates to native L3 visual gate
        val liveOptIn = registry.invokeTool(
            "blueprint_dispatch_build",
            buildJsonObject {
                put("execution_mode", "verified_batch")
                put("batch_limit", 5)
                put("verify_island_match", false)
                put("conflict_policy", "skip_unknown_safe_only")
            },
            allTiers(),
            ctx,
        )
        assertTrue(liveOptIn is CapabilityResult.Success)
        val liveData = (liveOptIn as CapabilityResult.Success).data
        assertTrue(liveData["dispatched"]!!.jsonPrimitive.boolean)
        assertEquals("verified_batch", liveData["execution_mode"]!!.jsonPrimitive.content)
        assertEquals(true, liveData["live_visual_calibration_handoff"]!!.jsonPrimitive.boolean)
        assertEquals(2, startedPlans.size)

        // 8. blueprint_set_active_pack + blueprint_delete_pack
        val switched = registry.invokeTool(
            "blueprint_set_active_pack",
            buildJsonObject { put("pack_id", "user_garden") },
            allTiers(),
            ctx,
        ) as CapabilityResult.Success
        assertEquals("user_garden", switched.data["active_pack_id"]!!.jsonPrimitive.content)

        val deleted = registry.invokeTool(
            "blueprint_delete_pack",
            buildJsonObject { put("pack_id", "user_garden") },
            allTiers(),
            ctx,
        ) as CapabilityResult.Success
        assertTrue(deleted.data["deleted"]!!.jsonPrimitive.boolean)
        assertTrue(deleted.data["was_active"]!!.jsonPrimitive.boolean)
    }

    @Test
    fun `blueprint_dispatch_build blocks when local execution journal has unconfirmed WAITING_SYNC`() = runTest {
        val store = BlueprintPackStore(piRoot)
        val doc = BlueprintDocument(
            schemaVersion = 1,
            blueprintId = "journal_bp",
            revision = 1,
            templateMapKey = "island_a",
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            metersPerCell = 0.6,
            scope = listOf(GridRect(400, 200, 4, 4)),
            targets = listOf(
                BlueprintTarget(
                    id = "t1",
                    kind = "terrain",
                    gx = 401,
                    gz = 201,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 1),
                ),
            ),
        )
        store.importJson(BlueprintJsonCodec.encodeBlueprint(doc), activate = true)
        val journal = ExecutionJournal()
        val key = ExecutionOperationKey("unobserved_island", "journal_bp", 1, "t1", 0)
        journal.recordIntent(key, 1_000L, "snap_0").getOrThrow()
        journal.markSubmitted(key, 1).getOrThrow()
        store.saveJournal(journal)

        val blocked = registry.invokeTool(
            "blueprint_dispatch_build",
            buildJsonObject { put("execution_mode", "dry_run") },
            allTiers(),
            allPermContext(),
        )
        assertTrue(blocked is CapabilityResult.Failure)
        assertEquals("blueprint_conflict_blocked", (blocked as CapabilityResult.Failure).code)
        assertEquals(0, startedPlans.size)
    }

    @Test
    fun `AiChatOrchestrator auto-runs READ_ONLY blueprint_list_packs and gates blueprint_upsert_pack with approval card`() = runTest {
        val settingsStore = AiSettingsStore(InMemorySharedPreferences(), JvmAesGcmSecretCipher()).apply {
            acceptConsentAndEnable()
            setChatAssistantEnabled(true)
            setTextModel("gpt-test")
            saveApiKey("sk-test-fake-blueprint-key-123456")
        }
        val transport = FakeAiChatTransport(
            AiClientResult.Success(
                AiChatResponse(
                    content = "",
                    toolCalls = listOf(AiToolCall("c1", "blueprint_list_packs", "{}")),
                    finishReason = "tool_calls",
                    model = "gpt-test",
                    usage = null,
                    latencyMs = 10L,
                ),
            ),
            AiClientResult.Success(
                AiChatResponse(
                    content = "",
                    toolCalls = listOf(
                        AiToolCall(
                            "c2",
                            "blueprint_upsert_pack",
                            """{"pack_id":"ai_test","name":"AI Test","island_type":"island_a","keep_rects":[{"gx":400,"gz":200,"width":1,"height":1}],"cells":[{"gx":402,"gz":202,"operation":"PLACE_TILE","build_level":1}]}""",
                        ),
                    ),
                    finishReason = "tool_calls",
                    model = "gpt-test",
                    usage = null,
                    latencyMs = 10L,
                ),
            ),
            AiClientResult.Success(
                AiChatResponse(
                    content = "Blueprint created and ready for dry_run.",
                    toolCalls = emptyList(),
                    finishReason = "stop",
                    model = "gpt-test",
                    usage = null,
                    latencyMs = 10L,
                ),
            ),
        )
        val orchestrator = AiChatOrchestrator(
            settingsStore = settingsStore,
            client = transport,
            registry = registry,
            capabilityContext = allPermContext(),
        )

        assertTrue(orchestrator.sendUserMessage("Design a blueprint"))
        // 系统提示词应包含完整蓝图工作流指引
        val sysPrompt = transport.recordedRequests.first().messages.first { it.role.name == "SYSTEM" }.content.orEmpty()
        assertTrue(sysPrompt.contains("blueprint_upsert_pack"))
        assertTrue(sysPrompt.contains("blueprint_diff_and_plan"))
        assertTrue(sysPrompt.contains("blueprint_dispatch_build"))

        // blueprint_list_packs 自动执行后，blueprint_upsert_pack 必须挂起确认卡且尚未写入磁盘
        val pending = orchestrator.state.value.pendingApprovals
        assertEquals(1, pending.size)
        assertEquals("blueprint_upsert_pack", pending.first().toolName)
        assertEquals(0, BlueprintPackStore(piRoot).listPacks().size)

        // 批准确认卡后写入磁盘并完成回复
        assertTrue(orchestrator.approvePending(pending.first().id))
        assertNotNull(BlueprintPackStore(piRoot).loadPack("ai_test"))
        assertTrue(orchestrator.state.value.pendingApprovals.isEmpty())
    }
}
