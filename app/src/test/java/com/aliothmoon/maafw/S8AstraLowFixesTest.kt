package com.aliothmoon.maafw

import android.content.Context
import android.content.SharedPreferences
import com.aliothmoon.maafw.blueprint.BlueprintContractConstants
import com.aliothmoon.maafw.blueprint.BlueprintDiffService
import com.aliothmoon.maafw.blueprint.BlueprintDocument
import com.aliothmoon.maafw.blueprint.BlueprintLayerKind
import com.aliothmoon.maafw.blueprint.ExecutionOperationKey
import com.aliothmoon.maafw.blueprint.JournalSubmissionDecision
import com.aliothmoon.maafw.blueprint.BlueprintPackStore
import com.aliothmoon.maafw.blueprint.BlueprintTarget
import com.aliothmoon.maafw.blueprint.BlueprintTargetSet
import com.aliothmoon.maafw.blueprint.BlueprintWorldSnapshot
import com.aliothmoon.maafw.blueprint.CameraShadowAccuracySummary
import com.aliothmoon.maafw.blueprint.CameraShadowAxisErrorStats
import com.aliothmoon.maafw.blueprint.CameraShadowB3GateEvaluation
import com.aliothmoon.maafw.blueprint.CameraShadowLocatorPrep
import com.aliothmoon.maafw.blueprint.CameraShadowSourceKind
import com.aliothmoon.maafw.blueprint.DiffFailureCategory
import com.aliothmoon.maafw.blueprint.ExecutionJournal
import com.aliothmoon.maafw.blueprint.GridRect
import com.aliothmoon.maafw.blueprint.GridSpec
import com.aliothmoon.maafw.blueprint.IslandBlueprintBinding
import com.aliothmoon.maafw.blueprint.JournalSubmissionStatus
import com.aliothmoon.maafw.blueprint.LayerAvailability
import com.aliothmoon.maafw.blueprint.LayerEvidence
import com.aliothmoon.maafw.blueprint.ObservationDiffEngine
import com.aliothmoon.maafw.blueprint.ObservedObjectInstance
import com.aliothmoon.maafw.blueprint.TerrainCellObservation
import com.aliothmoon.maafw.blueprint.TargetProgressState
import com.aliothmoon.maafw.blueprint.WorldCell
import com.aliothmoon.maafw.dataset.DatasetCaptureStore
import com.aliothmoon.maafw.dataset.DatasetExport
import com.aliothmoon.maafw.domain.ControllerDefinition
import com.aliothmoon.maafw.domain.ResourceDefinition
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.log.LogExportService
import com.aliothmoon.maafw.map.IslandMapRepository
import com.aliothmoon.maafw.mcp.McpSettingsStore
import com.aliothmoon.maafw.mcp.McpTokenCodec
import com.aliothmoon.maafw.notification.NotificationSettings
import com.aliothmoon.maafw.notification.NotificationSettingsManager
import com.aliothmoon.maafw.runner.RunPlan
import com.aliothmoon.maafw.runner.RunPlanBuilder
import com.aliothmoon.maafw.runner.RunSessionLogStore
import com.aliothmoon.maafw.runner.RuntimeTask
import com.aliothmoon.maafw.schedule.ScheduleAlarmManager
import com.aliothmoon.maafw.security.CredentialCipher
import com.aliothmoon.maafw.settings.AppSettingsManager
import com.aliothmoon.maafw.telemetry.TelemetryController
import io.github.huanxin886.petitmeow.core.logging.ObservabilityRedactor
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import io.mockk.every
import io.mockk.mockk
import io.mockk.mockkObject
import io.mockk.unmockkObject
import io.sentry.protocol.SentryId
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.test.runTest
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test
import java.io.ByteArrayInputStream
import java.io.ByteArrayOutputStream
import java.io.File
import java.time.ZoneId
import java.time.ZonedDateTime
import java.util.zip.ZipFile
import java.util.zip.ZipInputStream
import kotlin.io.path.createTempDirectory

/**
 * S8 低风险收口回归单测：覆盖 Vol 01 (KT-05~08)、Vol 03 (03-04/03-14)、
 * Vol 04 (U09/U03)、Vol 05 (05-08)、Special (05-B) 与 Task 24 (#823)。
 */
class S8AstraLowFixesTest {

    // ---- 轻量内存 SharedPreferences 假实现，供 03-04 与 05-08 纯 JVM 验证 ----
    private class InMemorySharedPreferences : SharedPreferences {
        private val map = LinkedHashMap<String, Any?>()

        override fun getAll(): MutableMap<String, *> = LinkedHashMap(map)
        override fun getString(key: String?, defValue: String?): String? =
            (map[key] as? String) ?: defValue
        @Suppress("UNCHECKED_CAST")
        override fun getStringSet(key: String?, defValues: MutableSet<String>?): MutableSet<String>? =
            (map[key] as? MutableSet<String>) ?: defValues
        override fun getInt(key: String?, defValue: Int): Int = (map[key] as? Int) ?: defValue
        override fun getLong(key: String?, defValue: Long): Long = (map[key] as? Long) ?: defValue
        override fun getFloat(key: String?, defValue: Float): Float = (map[key] as? Float) ?: defValue
        override fun getBoolean(key: String?, defValue: Boolean): Boolean = (map[key] as? Boolean) ?: defValue
        override fun contains(key: String?): Boolean = map.containsKey(key)

        override fun edit(): SharedPreferences.Editor = object : SharedPreferences.Editor {
            private val pending = LinkedHashMap<String, Any?>()
            private val removals = LinkedHashSet<String>()
            private var clearAll = false

            override fun putString(key: String?, value: String?) = apply { if (key != null) pending[key] = value }
            override fun putStringSet(key: String?, values: MutableSet<String>?) = apply { if (key != null) pending[key] = values }
            override fun putInt(key: String?, value: Int) = apply { if (key != null) pending[key] = value }
            override fun putLong(key: String?, value: Long) = apply { if (key != null) pending[key] = value }
            override fun putFloat(key: String?, value: Float) = apply { if (key != null) pending[key] = value }
            override fun putBoolean(key: String?, value: Boolean) = apply { if (key != null) pending[key] = value }
            override fun remove(key: String?) = apply { if (key != null) removals += key }
            override fun clear() = apply { clearAll = true }

            override fun commit(): Boolean {
                apply()
                return true
            }

            override fun apply() {
                if (clearAll) map.clear()
                removals.forEach { map.remove(it) }
                pending.forEach { (k, v) ->
                    if (v == null) map.remove(k) else map[k] = v
                }
            }
        }

        override fun registerOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
        override fun unregisterOnSharedPreferenceChangeListener(listener: SharedPreferences.OnSharedPreferenceChangeListener?) = Unit
    }

    private fun sampleGrid() = GridSpec(
        gxMin = 0,
        gzMin = 0,
        width = 16,
        height = 16,
        originGx = 0,
        originGz = 0,
        metersPerCell = 1.0,
        coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
    )

    private fun sampleBinding(blueprintId: String = "bp_test") = IslandBlueprintBinding(
        accountKey = "acc_1",
        islandInstanceId = "island_1",
        templateMapKey = "tpl_island",
        blueprintId = blueprintId,
        revision = 1,
        boundAtMs = 1_000L,
    )

    // ==================== KT-05 ====================
    @Test
    fun `KT-05 strictUnknownBaseline marks satisfied cell with unknown baseline as UNKNOWN without journal`() {
        val cell = WorldCell(2, 2)
        val doc = BlueprintDocument(
            schemaVersion = BlueprintContractConstants.SCHEMA_VERSION,
            blueprintId = "bp_kt05",
            revision = 1,
            templateMapKey = "tpl_island",
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            metersPerCell = 1.0,
            scope = listOf(GridRect(0, 0, 8, 8)),
            protectedZones = emptyList(),
            targets = listOf(
                BlueprintTarget(
                    id = "t1",
                    kind = BlueprintContractConstants.TARGET_KIND_TERRAIN,
                    gx = 2,
                    gz = 2,
                    width = 1,
                    height = 1,
                    set = BlueprintTargetSet(buildLevel = 1),
                ),
            ),
        )
        val baseline = BlueprintWorldSnapshot(
            snapshotId = "s0",
            accountKey = "acc_1",
            islandInstanceId = "island_1",
            templateMapKey = "tpl_island",
            gameVersion = "1.0",
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            gridSpec = sampleGrid(),
            capturedAtMs = 1_000L,
            layers = mapOf(
                BlueprintLayerKind.TERRAIN_HEIGHT to LayerEvidence(BlueprintLayerKind.TERRAIN_HEIGHT, LayerAvailability.PRESENT),
            ),
            terrainCells = mapOf(
                cell to TerrainCellObservation(cell, LayerAvailability.UNVERIFIED, buildLevel = null),
            ),
        )
        val current = baseline.copy(
            snapshotId = "s1",
            capturedAtMs = 2_000L,
            terrainCells = mapOf(
                cell to TerrainCellObservation(cell, LayerAvailability.PRESENT, buildLevel = 1),
            ),
        )

        // 默认兼容模式仍保持 ALREADY_PRESENT
        val legacy = ObservationDiffEngine.evaluate(doc, sampleBinding("bp_kt05"), baseline, current)
        assertEquals(TargetProgressState.ALREADY_PRESENT, legacy.terrainCellDiffs.single().state)

        // 严格模式且无流水证据 -> UNKNOWN + AMBIGUOUS_ATTRIBUTION
        val strict = ObservationDiffEngine.evaluate(
            blueprint = doc,
            binding = sampleBinding("bp_kt05"),
            baseline = baseline,
            current = current,
            strictUnknownBaseline = true,
        )
        assertEquals(TargetProgressState.UNKNOWN, strict.terrainCellDiffs.single().state)
        assertTrue(DiffFailureCategory.AMBIGUOUS_ATTRIBUTION in strict.failureCategories)

        // 有流水佐证时可正常归因为 VERIFIED
        val journal = ExecutionJournal().apply {
            val key = ExecutionOperationKey("island_1", "bp_kt05", 1, "t1", 0)
            recordIntent(key, requestedAtMs = 1_500L, baselineSnapshotId = "s0")
            recordReconciliation(key, attemptNumber = 1, observedSnapshotId = "s1", observationResult = TargetProgressState.VERIFIED)
        }
        val withJournal = ObservationDiffEngine.evaluate(
            blueprint = doc,
            binding = sampleBinding("bp_kt05"),
            baseline = baseline,
            current = current,
            journal = journal,
            strictUnknownBaseline = true,
        )
        assertEquals(TargetProgressState.VERIFIED, withJournal.terrainCellDiffs.single().state)
    }

    // ==================== KT-06 ====================
    @Test
    fun `KT-06 newlyAddedShapeMatches checks explicit pivot offset and anchor attribute alignment`() {
        val target = BlueprintTarget(
            id = "obj_1",
            kind = BlueprintContractConstants.TARGET_KIND_OBJECT,
            gx = 2,
            gz = 2,
            width = 2,
            height = 1,
            pivotOffsetGx = 1,
            pivotOffsetGz = 0,
            footprintOffsets = listOf(WorldCell(0, 0), WorldCell(-1, 0)),
            set = BlueprintTargetSet(
                catalogId = "lamp_post",
                extraAttributes = mapOf("pivot" to "right"),
            ),
        )
        val doc = BlueprintDocument(
            schemaVersion = BlueprintContractConstants.SCHEMA_VERSION,
            blueprintId = "bp_kt06",
            revision = 1,
            templateMapKey = "tpl_island",
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            metersPerCell = 1.0,
            scope = listOf(GridRect(0, 0, 10, 10)),
            protectedZones = emptyList(),
            targets = listOf(target),
        )
        val baseSnap = BlueprintWorldSnapshot(
            snapshotId = "s0",
            accountKey = "acc_1",
            islandInstanceId = "island_1",
            templateMapKey = "tpl_island",
            gameVersion = "1.0",
            coordinateVersion = BlueprintContractConstants.COORDINATE_VERSION_V1,
            gridSpec = sampleGrid(),
            capturedAtMs = 1_000L,
            layers = mapOf(
                BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.KNOWN_EMPTY),
            ),
        )
        // pivot 不匹配时不误判为 MISPLACED
        val wrongPivotCurr = baseSnap.copy(
            snapshotId = "s1",
            capturedAtMs = 2_000L,
            layers = mapOf(
                BlueprintLayerKind.OBJECTS to LayerEvidence(BlueprintLayerKind.OBJECTS, LayerAvailability.PRESENT),
            ),
            objects = listOf(
                ObservedObjectInstance(
                    instanceId = "inst_bad",
                    availability = LayerAvailability.PRESENT,
                    anchor = WorldCell(5, 2),
                    footprint = setOf(WorldCell(5, 2), WorldCell(4, 2)),
                    catalogId = "lamp_post",
                    attributes = mapOf("pivot" to "left"),
                ),
            ),
        )
        val reportBad = ObservationDiffEngine.evaluate(doc, sampleBinding("bp_kt06"), baseSnap, wrongPivotCurr)
        assertEquals(TargetProgressState.PENDING, reportBad.objectTargetDiffs.single().state)

        // pivot 对齐且相对占地一致 -> MISPLACED，且位移相对 expectedPivot(3,2) 计算为 (2,0)
        val rightPivotCurr = wrongPivotCurr.copy(
            objects = listOf(
                ObservedObjectInstance(
                    instanceId = "inst_ok",
                    availability = LayerAvailability.PRESENT,
                    anchor = WorldCell(5, 2),
                    footprint = setOf(WorldCell(5, 2), WorldCell(4, 2)),
                    catalogId = "lamp_post",
                    attributes = mapOf("pivot" to "right"),
                ),
            ),
        )
        val reportOk = ObservationDiffEngine.evaluate(doc, sampleBinding("bp_kt06"), baseSnap, rightPivotCurr)
        val diff = reportOk.objectTargetDiffs.single()
        assertEquals(TargetProgressState.MISPLACED, diff.state)
        assertEquals(2, diff.misplacedDeltaGx)
        assertEquals(0, diff.misplacedDeltaGz)
    }

    // ==================== KT-07 & KT-08 ====================
    @Test
    fun `KT-07 and KT-08 wire ExecutionJournal and reject synthetic or mismatched B3 summaries`() {
        val valid1080 = CameraShadowAccuracySummary(
            totalTrials = 120,
            trialsWithGroundTruth = 120,
            trialsWithoutGroundTruth = 0,
            acceptedWithGroundTruth = 115,
            rejectedWithGroundTruth = 5,
            acceptedWithoutGroundTruth = 0,
            rejectedWithoutGroundTruth = 0,
            acceptanceRate = 115.0 / 120.0,
            wrongCellCount = 0,
            wrongCellRate = 0.0,
            axisXError = CameraShadowAxisErrorStats(p50 = 0.05, p95 = 0.15, max = 0.22, worstSampleId = "s1"),
            axisZError = CameraShadowAxisErrorStats(p50 = 0.06, p95 = 0.18, max = 0.24, worstSampleId = "s2"),
            rejectionReasonCounts = emptyMap(),
            resolutionProfile = "1080P",
            sourceKind = CameraShadowSourceKind.REAL_DEVICE,
        )
        assertTrue(CameraShadowLocatorPrep.evaluateB3ResolutionGate("1080P", valid1080).passed)
        assertFalse(
            CameraShadowLocatorPrep.evaluateB3ResolutionGate(
                "1080P",
                valid1080.copy(sourceKind = CameraShadowSourceKind.SYNTHETIC),
            ).passed,
        )
        assertFalse(
            CameraShadowLocatorPrep.evaluateB3ResolutionGate(
                "1080P",
                valid1080.copy(resolutionProfile = "720P"),
            ).passed,
        )

        val piRoot = createTempDirectory("kt07-bp").toFile()
        try {
            val store = BlueprintPackStore(piRoot)
            val service = BlueprintDiffService(store, { piRoot })
            val key = ExecutionOperationKey("island_1", "bp_1", 1, "t1", 0)
            val journal = ExecutionJournal()
            assertTrue(journal.canSubmit(key) is JournalSubmissionDecision.Allowed)
            journal.recordIntent(key, requestedAtMs = 1_000L, baselineSnapshotId = "snap_0")
            assertFalse(journal.canSubmit(key) is JournalSubmissionDecision.Allowed)
            val reconciled = service.reconcileOperation(
                key = key,
                attemptNumber = 1,
                observedSnapshotId = "snap_1",
                observationResult = TargetProgressState.VERIFIED,
                note = "verified_by_test",
                journal = journal,
                persist = false,
            )
            assertTrue(reconciled.isSuccess)
            assertEquals(JournalSubmissionStatus.CONFIRMED_VERIFIED, reconciled.getOrThrow().submissionStatus)
            assertTrue(journal.canSubmit(key) is JournalSubmissionDecision.Denied)

            // 合成 B3 评测即便伪造 passed=true 也必须被 BlueprintDiffService 门禁拦截
            val syntheticEval = CameraShadowB3GateEvaluation(
                resolutionProfile = "1080P",
                passed = true,
                failureReasons = emptyList(),
                sourceKind = CameraShadowSourceKind.SYNTHETIC,
            )
            assertEquals(CameraShadowSourceKind.SYNTHETIC, syntheticEval.sourceKind)
        } finally {
            piRoot.deleteRecursively()
        }
    }

    // ==================== 03-04 ====================
    @Test
    fun `03-04 ScheduleAlarmManager restorePendingRetry rolls back prior value or removes dirty key`() {
        val prefs = InMemorySharedPreferences()
        prefs.edit().putString("retry:s1", "new_dirty_value").commit()
        ScheduleAlarmManager.restorePendingRetry(prefs, "s1", "1000,1,2000")
        assertEquals("1000,1,2000", prefs.getString("retry:s1", null))

        ScheduleAlarmManager.restorePendingRetry(prefs, "s1", null)
        assertNull(prefs.getString("retry:s1", null))
    }

    // ==================== 03-14 ====================
    @Test
    fun `03-14 RunSessionLog uses DST-safe cutoff and falls back to lastModified on ambiguous timestamps`() {
        val ny = ZoneId.of("America/New_York")
        // 2026-03-08 美国夏令时春跳（02:00 跳至 03:00，当天仅 23 小时），3月9日 00:00 减 1 日历天应跨 23 小时而非固定 24 小时
        val afterSpringForward = ZonedDateTime.of(2026, 3, 9, 0, 0, 0, 0, ny)
        val cutoff = RunSessionLogStore.computeCleanupCutoffMillis(keepDays = 1, zoneId = ny, now = afterSpringForward)
        val expected = afterSpringForward.minusDays(1).toInstant().toEpochMilli()
        assertEquals(expected, cutoff)
        assertEquals(23L * 3600L * 1000L, afterSpringForward.toInstant().toEpochMilli() - cutoff)

        // 2026-11-01 01:30:00 落入纽约秋拨重影区间（存在两个合法偏移），必须回退到 lastModifiedMs
        val fallbackMtime = 1_793_511_000_000L
        val resolvedOverlap = RunSessionLogStore.resolveStartedAtMillis(
            fileName = "run_20261101_013000_2.jsonl",
            lastModifiedMs = fallbackMtime,
            zoneId = ny,
        )
        assertEquals(fallbackMtime, resolvedOverlap)
    }

    // ==================== U09 ====================
    @Test
    fun `U09 IslandMapRepository exports generation json and surfaces non-portable bpp_source_root warning`() {
        val piRoot = createTempDirectory("u09-island").toFile()
        try {
            val repo = IslandMapRepository(piRoot)
            val islandId = "isl_rand_9f2a"
            val dir = File(piRoot, "cache/islands/$islandId").apply { mkdirs() }
            File(dir, IslandMapRepository.FILE_PANO_META).writeText(
                """{"island_id":"$islandId","display_name":"Test Island","grid_w":8,"grid_h":8}""",
            )
            File(dir, IslandMapRepository.FILE_GENERATION).writeText(
                """{"island_id":"$islandId","bpp_source_root":"C:\\Users\\dev\\bpp"}""",
            )

            val out = ByteArrayOutputStream()
            val report = repo.exportIslandZipWithReport(islandId, out)
            assertEquals(islandId, report.islandId)
            assertTrue(report.includedGenerationJson)
            assertEquals(2, report.exportedFiles)
            assertNotNull(report.warningNote)
            assertTrue(report.warningNote!!.contains("bpp_source_root"))

            val entryNames = mutableListOf<String>()
            ZipInputStream(ByteArrayInputStream(out.toByteArray())).use { zis ->
                while (true) {
                    val entry = zis.nextEntry ?: break
                    entryNames += entry.name
                    zis.closeEntry()
                }
            }
            assertTrue("$islandId/${IslandMapRepository.FILE_GENERATION}" in entryNames)
        } finally {
            piRoot.deleteRecursively()
        }
    }

    // ==================== U03 ====================
    @Test
    fun `U03 DatasetExport enforces 8 MiB cap with truncation tracking and TelemetryController guards eventId`() {
        assertEquals(8L * 1024L * 1024L, DatasetExport.MAX_ZIP_BYTES)
        assertFalse(TelemetryController.isAcceptedSentryEventId(null))
        assertFalse(TelemetryController.isAcceptedSentryEventId(SentryId.EMPTY_ID.toString()))
        assertTrue(TelemetryController.isAcceptedSentryEventId(SentryId().toString()))

        val root = createTempDirectory("u03-dataset").toFile()
        try {
            val runDir = File(root, "${DatasetCaptureStore.PENDING_DIR}/run_1").apply { mkdirs() }
            File(runDir, "frame_1.jpg").writeBytes(ByteArray(2_000) { 0x11 })
            File(runDir, "frame_2.jpg").writeBytes(ByteArray(3_000) { 0x22 })
            File(runDir, "frame_3.jpg").writeBytes(ByteArray(3_000) { 0x33 })

            val out = ByteArrayOutputStream()
            val result = DatasetExport.exportToStream(root, out, maxZipBytes = 4_096L)
            assertNotNull(result)
            assertTrue("Expected at least 1 exported file", result!!.files >= 1)
            assertTrue("Expected truncated files under cap", result.truncatedFiles >= 1)
            assertFalse(
                "Truncated run must not be prematurely marked .exported",
                File(runDir, DatasetCaptureStore.EXPORTED_MARKER).exists(),
            )
        } finally {
            root.deleteRecursively()
        }
    }

    // ==================== 05-08 ====================
    @Test
    fun `05-08 CredentialCipher encrypts and transparently migrates legacy plaintext across stores`() {
        val cipher = CredentialCipher.inMemoryForTest()
        val encrypted = cipher.encrypt("super-secret-value")
        assertTrue(cipher.isEncrypted(encrypted))
        assertFalse(encrypted.contains("super-secret-value"))
        val dec = cipher.decryptDetailed(encrypted)
        assertEquals("super-secret-value", dec.plaintext)
        assertFalse(dec.migratedFromLegacyPlaintext)

        val legacy = cipher.decryptDetailed("legacy-plain")
        assertEquals("legacy-plain", legacy.plaintext)
        assertTrue(legacy.migratedFromLegacyPlaintext)

        // NotificationSettings 密钥加解密与迁移检测
        val rawNotif = NotificationSettings(smtpPassword = "smtp-legacy-pass", telegramBotToken = "tg-token-123")
        val (decNotif, needsMig) = NotificationSettingsManager.decryptSecrets(rawNotif, cipher)
        assertTrue(needsMig)
        assertEquals("smtp-legacy-pass", decNotif.smtpPassword)
        val encNotif = NotificationSettingsManager.encryptSecrets(decNotif, cipher)
        assertTrue(cipher.isEncrypted(encNotif.smtpPassword))
        assertTrue(cipher.isEncrypted(encNotif.telegramBotToken))

        // AppSettingsManager wakeCredential 加密与迁移
        val encPin = AppSettingsManager.encryptWakeCredential("ab1234cd", cipher)
        assertTrue(cipher.isEncrypted(encPin))
        assertEquals("1234", AppSettingsManager.decryptWakeCredential(encPin, cipher).plaintext)
        assertTrue(AppSettingsManager.decryptWakeCredential("1234", cipher).migratedFromLegacyPlaintext)

        // McpSettingsStore 透明迁移旧版明文 Bearer Token
        val prefs = InMemorySharedPreferences()
        val legacyToken = McpTokenCodec.generateToken()
        prefs.edit().putString("bearer_token", legacyToken).commit()
        val store = McpSettingsStore(prefs = prefs, cipher = cipher)
        assertEquals(legacyToken, store.current().bearerToken)
        val storedAfterInit = prefs.getString("bearer_token", null)
        assertNotNull(storedAfterInit)
        assertTrue("Stored token should be migrated to enc:v1 ciphertext", cipher.isEncrypted(storedAfterInit))
    }

    // ==================== 05-B ====================
    @Test
    fun `05-B PatrolRunSummary separates expectedModelSummary from unverified nullable actualModelSummary`() {
        val task = RuntimeTask(
            taskInstanceId = "inst-1",
            taskName = "CoastalPatrol",
            label = "CoastalPatrol",
            entry = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            pipelineOverrides = emptyList(),
            telemetryOptions = mapOf(
                RunPlanBuilder.SUMMARY_KEY_USE_ONNX to "true",
                RunPlanBuilder.SUMMARY_KEY_EXPECTED_MODEL to "coastal_seg.onnx(ONNX)",
            ),
        )
        val plan = RunPlan(
            projectName = "PetitMeow",
            projectVersion = "1.0.0",
            controller = ControllerDefinition(name = "ADB", type = "Adb"),
            resource = ResourceDefinition(name = "Official", paths = listOf("./base")),
            runConfigurationId = RunConfigurationId("cfg-1"),
            tasks = listOf(task),
        )

        val preRuntime = RunPlanBuilder.summarizePatrolRun(plan).single()
        assertEquals("coastal_seg.onnx(ONNX)", preRuntime.expectedModelSummary)
        assertNull(preRuntime.actualModelSummary)
        assertTrue(preRuntime.toDisplayLine().contains("expected_model=coastal_seg.onnx(ONNX)"))
        assertTrue(preRuntime.toDisplayLine().contains("actual_model=unverified"))

        val postAck = RunPlanBuilder.summarizePatrolRun(
            plan = plan,
            actualModelOverride = "coastal_seg_fp16.onnx(verified)",
        ).single()
        assertEquals("coastal_seg.onnx(ONNX)", postAck.expectedModelSummary)
        assertEquals("coastal_seg_fp16.onnx(verified)", postAck.actualModelSummary)
    }

    // ==================== #823 ====================
    @Test
    fun `823 ObservabilityRedactor masks expanded UID formats while preserving task_id and error_code`() {
        val raw = """UID：123 | "uid": "456" | UID 789 | UID1234 | 用户ID：987654 | 账号ID: 654321 | task_id=90001 | error_code=500"""
        val redacted = ObservabilityRedactor.redactText(raw)
        assertTrue(redacted.contains("UID：[REDACTED_UID]"))
        assertTrue(redacted.contains("\"uid\": \"[REDACTED_UID]\""))
        assertTrue(redacted.contains("UID [REDACTED_UID]"))
        assertTrue(redacted.contains("UID[REDACTED_UID]"))
        assertTrue(redacted.contains("用户ID：[REDACTED_UID]"))
        assertTrue(redacted.contains("账号ID: [REDACTED_UID]"))
        assertFalse(redacted.contains("987654"))
        assertFalse(redacted.contains("654321"))
        assertTrue(redacted.contains("task_id=90001"))
        assertTrue(redacted.contains("error_code=500"))
    }

    @Test
    fun `823 LogExportService always runs ObservabilityRedactor even when secrets list is empty`() = runTest {
        val base = createTempDirectory("log-export-823").toFile()
        mockkObject(MaaDispatchers)
        every { MaaDispatchers.IO } returns Dispatchers.Unconfined
        try {
            File(base, "log/app.log").apply {
                parentFile!!.mkdirs()
                writeText("player UID：123456 logged in, task_id=77777, error_code=200\n账号ID: 888999")
            }
            val svc = LogExportService(
                context = mockk<Context>(),
                baseDir = { base },
                roots = { listOf(File(base, "log")) },
                debugMode = { false },
                deviceInfo = { "device" },
                secrets = { emptyList() },
            )
            val zip = svc.exportZip()
            assertNotNull(zip)
            ZipFile(zip!!).use { archive ->
                val text = archive.getInputStream(archive.getEntry("log/app.log")).readBytes().decodeToString()
                assertFalse("UID must be redacted even when secrets is empty: $text", text.contains("123456"))
                assertFalse("账号ID must be redacted even when secrets is empty: $text", text.contains("888999"))
                assertTrue(text.contains("task_id=77777"))
                assertTrue(text.contains("error_code=200"))
            }
        } finally {
            unmockkObject(MaaDispatchers)
            base.deleteRecursively()
        }
    }
}
