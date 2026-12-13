package com.aliothmoon.maafw.capability

import com.aliothmoon.maafw.constant.AppPaths
import com.aliothmoon.maafw.project.PiInstaller
import com.aliothmoon.maafw.project.PiManifest
import com.aliothmoon.maafw.project.PiManifestEntry
import com.aliothmoon.maafw.project.PiPackage
import com.aliothmoon.maafw.project.ProjectRepository
import com.aliothmoon.maafw.project.ProjectState
import com.aliothmoon.maafw.project.ResourceFileManager
import com.aliothmoon.maafw.project.ResourcePackManager
import com.aliothmoon.maafw.project.crc32Of
import com.aliothmoon.maafw.project.zipBytes
import com.aliothmoon.maafw.runner.RunnerCommandResult
import com.aliothmoon.maafw.runner.RunnerEventEnvelope
import com.aliothmoon.maafw.runner.RunnerPhase
import com.aliothmoon.maafw.runner.RunnerPort
import com.aliothmoon.maafw.runner.RunnerState
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import io.mockk.verify
import kotlinx.coroutines.flow.Flow
import kotlinx.coroutines.flow.MutableSharedFlow
import kotlinx.coroutines.flow.MutableStateFlow
import kotlinx.coroutines.flow.StateFlow
import kotlinx.coroutines.test.runTest
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonArray
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import org.junit.After
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertTrue
import org.junit.Before
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder
import java.io.ByteArrayInputStream
import java.io.File
import java.io.InputStream

class ResourceManagementToolsTest {

    @get:Rule
    val temp = TemporaryFolder()

    private lateinit var baseDir: File
    private lateinit var runnerState: MutableStateFlow<RunnerState>
    private lateinit var ocrEngine: OfflineOcrEngine
    private var reloadCount = 0

    @Before
    fun setup() {
        mockkObject(AppPaths)
        baseDir = temp.newFolder("ext")
        every { AppPaths.ROOT } returns baseDir
        runnerState = MutableStateFlow(RunnerState(phase = RunnerPhase.Idle))
        ocrEngine = mockk(relaxed = true)
        reloadCount = 0
    }

    @After
    fun tearDown() {
        unmockkObject(AppPaths)
    }

    private fun packagedZip(files: Map<String, String>): PiPackage {
        val bytes = zipBytes(files)
        val manifestJson = PiManifest.toJson(
            PiManifest.fromEntries(
                files.map { (k, v) ->
                    val raw = v.toByteArray(Charsets.UTF_8)
                    PiManifestEntry(k, raw.size.toLong(), PiManifest.sha256OfBytes(raw))
                },
            ),
        )
        return object : PiPackage {
            override fun manifest(): List<String> = emptyList()
            override fun open(path: String): InputStream = error("unused")
            override fun openArchive(): InputStream = ByteArrayInputStream(bytes)
            override fun archiveCrc(): Long = crc32Of(bytes)
            override fun openManifest(): InputStream = manifestJson.byteInputStream(Charsets.UTF_8)
        }
    }

    private fun buildRegistry(manager: ResourceFileManager): Pair<CapabilityRegistry, CapabilityContext> {
        val projectRepo = object : ProjectRepository {
            override val state: StateFlow<ProjectState> = MutableStateFlow(ProjectState.Loading)
            override suspend fun reload() {
                reloadCount++
            }
            override suspend fun ensureLoaded() = Unit
        }
        val runnerPort = object : RunnerPort {
            override val state: StateFlow<RunnerState> = runnerState
            override val events: Flow<RunnerEventEnvelope> = MutableSharedFlow()
            override suspend fun start(plan: com.aliothmoon.maafw.runner.RunPlan, executionId: String) =
                RunnerCommandResult.Accepted
            override suspend fun stop() = RunnerCommandResult.Accepted
        }
        val platform = mockk<CapabilityPlatform>(relaxed = true)
        every { platform.projectRepository } returns projectRepo
        every { platform.runnerPort } returns runnerPort
        every { platform.ocrEngine } returns ocrEngine
        every { platform.resourceFileManagerOrNull() } returns manager
        val registry = CapabilityFactory.createRegistry(platform)
        val ctx = DefaultCapabilityContext(platform, permissionChecker = { true })
        return registry to ctx
    }

    @Test
    fun `inspect_resources and manage_resources sync merge and cleanup with reload and ocr invalidation`() = runTest {
        val v1 = mapOf(
            "interface.json" to """{"v":1}""",
            "resource/pipeline/a.json" to """{"a":1}""",
            "resource/pipeline/b.json" to """{"b":1}""",
        )
        val installerV1 = PiInstaller(packagedZip(v1), versionCode = 1)
        val piRoot = installerV1.ensureInstalled()
        val overrideFile = File(piRoot, "overrides/profiles/1280x720.json").apply {
            parentFile!!.mkdirs()
            writeText("keep")
        }

        // 破坏 b.json 并放入废弃旧文件与临时目录
        File(piRoot, "resource/pipeline/b.json").delete()
        File(piRoot, "resource/old_obsolete.png").writeText("old")
        File(baseDir, "pi.staging.42").apply { mkdirs(); File(this, "x").writeText("1") }

        val (registry, ctx) = buildRegistry(installerV1.resourceManager)
        val allTiers = PermissionTier.entries.toSet()

        // 1. inspect_resources (READ_ONLY)
        val inspectRes = registry.invokeTool(
            name = "inspect_resources",
            args = buildJsonObject { put("sample_limit", 10) },
            allowedTiers = setOf(PermissionTier.READ_ONLY),
            ctx = ctx,
        ) as CapabilityResult.Success
        assertEquals("bundled", inspectRes.data["source"]!!.jsonPrimitive.content)
        val counts = inspectRes.data["counts"]!!.jsonObject
        assertEquals(3, counts["bundled_files"]!!.jsonPrimitive.int)
        assertEquals(1, counts["missing_files"]!!.jsonPrimitive.int)
        assertEquals(1, counts["obsolete_files"]!!.jsonPrimitive.int)
        assertEquals(1, counts["stale_temp_entries"]!!.jsonPrimitive.int)
        val samples = inspectRes.data["samples"]!!.jsonObject
        assertEquals("resource/pipeline/b.json", samples["missing_files"]!!.jsonArray[0].jsonPrimitive.content)
        assertEquals("resource/old_obsolete.png", samples["obsolete_files"]!!.jsonArray[0].jsonPrimitive.content)

        // 1b. 仅 READ_ONLY 权限不得调用 manage_resources
        val deniedRes = registry.invokeTool(
            name = "manage_resources",
            args = buildJsonObject { put("action", "cleanup_obsolete") },
            allowedTiers = setOf(PermissionTier.READ_ONLY),
            ctx = ctx,
        ) as CapabilityResult.Failure
        assertEquals("permission_denied", deniedRes.code)

        // 2. 运行中拦截 manage_resources
        runnerState.value = RunnerState(phase = RunnerPhase.Running)
        val busyRes = registry.invokeTool(
            name = "manage_resources",
            args = buildJsonObject { put("action", "sync_bundled") },
            allowedTiers = allTiers,
            ctx = ctx,
        ) as CapabilityResult.Failure
        assertEquals("runner_busy", busyRes.code)
        assertEquals(0, reloadCount)

        // 3. 空闲态执行 cleanup_obsolete
        runnerState.value = RunnerState(phase = RunnerPhase.Idle)
        val cleanRes = registry.invokeTool(
            name = "manage_resources",
            args = buildJsonObject { put("action", "cleanup_obsolete") },
            allowedTiers = allTiers,
            ctx = ctx,
        ) as CapabilityResult.Success
        assertEquals(1, cleanRes.data["deleted_obsolete_files"]!!.jsonPrimitive.int)
        assertEquals(1, cleanRes.data["deleted_temp_entries"]!!.jsonPrimitive.int)
        assertTrue(cleanRes.data["project_reloaded"]!!.jsonPrimitive.boolean)
        assertTrue(cleanRes.data["ocr_cache_invalidated"]!!.jsonPrimitive.boolean)
        assertEquals(1, reloadCount)
        verify(exactly = 1) { ocrEngine.invalidate() }

        // 4. 空闲态执行 sync_bundled 补回 b.json
        val syncRes = registry.invokeTool(
            name = "manage_resources",
            args = buildJsonObject { put("action", "sync_bundled") },
            allowedTiers = allTiers,
            ctx = ctx,
        ) as CapabilityResult.Success
        assertEquals(1, syncRes.data["written_files"]!!.jsonPrimitive.int)
        assertEquals(2, syncRes.data["skipped_unchanged_files"]!!.jsonPrimitive.int)
        assertTrue(File(piRoot, "resource/pipeline/b.json").isFile)
        assertEquals("keep", overrideFile.readText())
        assertEquals(2, reloadCount)

        // 5. custom 模式导入 + APK v2 新增文件 -> inspect 报 has_bundled_update_for_custom=true -> merge_missing
        val customZip = zipBytes(
            mapOf(
                "interface.json" to """{"v":"custom"}""",
                "resource/pipeline/a.json" to """{"a":"edited"}""",
                "resource/pipeline/b.json" to """{"b":1}""",
            ),
        )
        ResourcePackManager.importFromStream(
            input = ByteArrayInputStream(customZip),
            versionCode = 1,
            baseDir = baseDir,
            bundledManifestSha256 = installerV1.resourceManager.bundledManifest().manifestSha256,
        )
        val installerV2 = PiInstaller(
            packagedZip(v1 + ("resource/pipeline/c.json" to """{"c":2}""")),
            versionCode = 2,
        )
        val (registryV2, ctxV2) = buildRegistry(installerV2.resourceManager)
        val inspectCustom = registryV2.invokeTool(
            name = "inspect_resources",
            args = JsonObject(emptyMap()),
            allowedTiers = setOf(PermissionTier.READ_ONLY),
            ctx = ctxV2,
        ) as CapabilityResult.Success
        assertEquals("custom", inspectCustom.data["source"]!!.jsonPrimitive.content)
        assertTrue(inspectCustom.data["has_bundled_update_for_custom"]!!.jsonPrimitive.boolean)

        val mergeRes = registryV2.invokeTool(
            name = "manage_resources",
            args = buildJsonObject { put("action", "merge_missing") },
            allowedTiers = allTiers,
            ctx = ctxV2,
        ) as CapabilityResult.Success
        assertEquals("custom", mergeRes.data["source_after"]!!.jsonPrimitive.content)
        assertEquals(1, mergeRes.data["written_files"]!!.jsonPrimitive.int)
        assertEquals("""{"a":"edited"}""", File(piRoot, "resource/pipeline/a.json").readText())
        assertEquals("""{"c":2}""", File(piRoot, "resource/pipeline/c.json").readText())

        val afterMerge = registryV2.invokeTool(
            name = "inspect_resources",
            args = JsonObject(emptyMap()),
            allowedTiers = setOf(PermissionTier.READ_ONLY),
            ctx = ctxV2,
        ) as CapabilityResult.Success
        assertFalse(afterMerge.data["has_bundled_update_for_custom"]!!.jsonPrimitive.boolean)
    }
}
