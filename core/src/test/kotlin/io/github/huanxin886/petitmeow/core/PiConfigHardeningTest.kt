package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportFormatter
import io.github.huanxin886.petitmeow.core.logging.DiagnosticExportScope
import io.github.huanxin886.petitmeow.core.logging.DiagnosticsHealth
import io.github.huanxin886.petitmeow.core.logging.ObservabilityErrorCode
import io.github.huanxin886.petitmeow.core.logging.PlannedTaskSpec
import io.github.huanxin886.petitmeow.core.logging.RunProgressAggregator
import io.github.huanxin886.petitmeow.core.logging.SessionOutcome
import io.github.huanxin886.petitmeow.core.logging.StopSource
import io.github.huanxin886.petitmeow.core.pi.ConfigMirrorWriteException
import io.github.huanxin886.petitmeow.core.pi.MirrorRecoveryResult
import io.github.huanxin886.petitmeow.core.pi.PiBackupMirror
import io.github.huanxin886.petitmeow.core.pi.PiConfigAck
import io.github.huanxin886.petitmeow.core.pi.PiConfigAckMismatchException
import io.github.huanxin886.petitmeow.core.pi.PiConfigErrorCode
import io.github.huanxin886.petitmeow.core.pi.PiNormalizedConfigResult
import io.github.huanxin886.petitmeow.core.pi.PiPipelineDeepMerger
import java.io.IOException
import java.nio.file.Files
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertTrue
import org.junit.Assert.fail
import org.junit.Test

class PiConfigHardeningTest {

    @Test
    fun `deep merger preserves untouched base pipeline custom_action_param fields on partial option patch`() {
        val dir = Files.createTempDirectory("pi-deep-merge").toFile()
        try {
            val pipelineDir = dir.resolve("resource/pipeline").apply { mkdirs() }
            pipelineDir.resolve("fishing.json").writeText(
                """
                {
                  "PetitCoastalFishing": {
                    "recognition": "DirectHit",
                    "action": "Custom",
                    "custom_action": "PetitCoastalFishing",
                    "custom_action_param": {
                      "max_catches": 20,
                      "patrol_minutes": 15,
                      "patrol_mode": "loop",
                      "auto_eat": true,
                      "gentle_redline": true
                    }
                  }
                }
                """.trimIndent(),
            )

            val baseNodes = PiPipelineDeepMerger.loadBasePipelineNodes(listOf(dir.resolve("resource")))
            val partialOptionPatch = Json.parseToJsonElement(
                """
                {
                  "PetitCoastalFishing": {
                    "custom_action_param": {
                      "patrol_minutes": 45
                    }
                  }
                }
                """.trimIndent(),
            ) as JsonObject

            val merged = PiPipelineDeepMerger.mergeWithBaseParams(baseNodes, listOf(partialOptionPatch))
            assertEquals(1, merged.size)
            val param = merged.single()["PetitCoastalFishing"]!!.jsonObject["custom_action_param"]!!.jsonObject

            // Overridden field updates while untouched base fields survive MaaFramework whole-object replacement.
            assertEquals(45, param["patrol_minutes"]!!.jsonPrimitive.int)
            assertEquals(20, param["max_catches"]!!.jsonPrimitive.int)
            assertEquals("loop", param["patrol_mode"]!!.jsonPrimitive.content)
            assertTrue(param["auto_eat"]!!.jsonPrimitive.boolean)
            assertTrue(param["gentle_redline"]!!.jsonPrimitive.boolean)

            val stamp = PiPipelineDeepMerger.stampTaskOverride(
                sessionId = "exec-1",
                taskName = "PetitCoastalFishing",
                entryNode = "PetitCoastalFishing",
                mergedOverrides = merged,
            )
            val badAck = PiConfigAck(
                sessionId = "exec-1",
                taskName = "PetitCoastalFishing",
                appliedConfigHash = "tampered_hash",
            )
            try {
                PiPipelineDeepMerger.verifyAckOrThrow(stamp, badAck)
                fail("Expected PiConfigAckMismatchException on hash drift")
            } catch (_: PiConfigAckMismatchException) {
                // Expected hard block.
            }
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `backup mirror recovers last verified json when primary datastore file is truncated`() {
        val dir = Files.createTempDirectory("pi-bak-mirror").toFile()
        try {
            val primary = dir.resolve("user_configuration.pb")
            PiBackupMirror.writeVerifiedMirror(primary, """{"schemaVersion":1,"ok":true}""")
            primary.writeText("{truncated-crash", Charsets.UTF_8)

            val recovered = PiBackupMirror.recoverFromMirrorOrNull(primary) { raw ->
                Json.parseToJsonElement(raw).jsonObject["ok"]?.jsonPrimitive?.boolean
            }
            assertNotNull(recovered)
            assertEquals(true, recovered)
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `s1 golden 16-key semantic subset matches locked wire contract and excludes timestamps and hashes`() {
        val rawParam = Json.parseToJsonElement(
            """
            {
              "patrol_only": true,
              "use_map": false,
              "auto_nav_to_coast": true,
              "use_cached_map": true,
              "auto_claim_footprints": true,
              "max_catches": 20,
              "patrol_minutes": 15,
              "patrol_mode": "loop",
              "shore_mode": "contour_2d",
              "use_onnx": true,
              "timestamp": 1700000001234,
              "semanticHash": "ignored_self_hash",
              "appliedConfigHash": "ignored_old_hash"
            }
            """.trimIndent(),
        ) as JsonObject

        val result = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = rawParam,
            requirePatrolOnly = true,
        )
        assertTrue("Expected valid normalized result, got $result", result is PiNormalizedConfigResult.Valid)
        val valid = result as PiNormalizedConfigResult.Valid

        // 逐字节对齐 [影响 SP-01] 16 键黄金样本（缺失 continuous_sprint 兼容旧配置默认 true，ASCII 升序、紧凑零浮点）
        val goldenSprintOn =
            """{"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":true,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true}"""
        val goldenSprintOnHash = "06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679"
        assertEquals(goldenSprintOn, valid.canonicalSemanticJson)
        assertEquals(goldenSprintOnHash, valid.semanticHash)
        assertEquals(PiPipelineDeepMerger.computeSemanticHash(valid.normalizedExpected), valid.semanticHash)

        // 显式 continuous_sprint=true 与缺失默认一致；continuous_sprint=false 精确匹配黄金样本 2
        val sprintOffParam = Json.parseToJsonElement(
            """
            {
              "patrol_only": true,
              "use_map": false,
              "continuous_sprint": false,
              "patrol_minutes": 15,
              "patrol_mode": "loop",
              "shore_mode": "contour_2d",
              "use_onnx": true
            }
            """.trimIndent(),
        ) as JsonObject
        val sprintOffValid = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = sprintOffParam,
            requirePatrolOnly = true,
        ) as PiNormalizedConfigResult.Valid
        val goldenSprintOff =
            """{"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":false,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true}"""
        val goldenSprintOffHash = "bf08aa105b53e9ebf54143be5edb9ee2c069ed19b3fc479402b15e1914d563af"
        assertEquals(goldenSprintOff, sprintOffValid.canonicalSemanticJson)
        assertEquals(goldenSprintOffHash, sprintOffValid.semanticHash)

        // 变更时间戳与 hash 噪声不影响语义子集哈希
        val noisyParam = Json.parseToJsonElement(
            """
            {
              "patrol_only": true,
              "use_map": false,
              "continuous_sprint": true,
              "patrol_minutes": 15.0,
              "patrol_mode": "loop",
              "shore_mode": "contour_2d",
              "use_onnx": true,
              "timestamp": 1799999999999,
              "wallTime": "2026-12-13T00:00:00Z",
              "configHash": "different_noise"
            }
            """.trimIndent(),
        ) as JsonObject
        val noisyResult = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = noisyParam,
            requirePatrolOnly = true,
        ) as PiNormalizedConfigResult.Valid
        assertEquals(valid.semanticHash, noisyResult.semanticHash)

        // one_way + legacy_1d 校验；custom_stop 双零不限归一化为 86400s
        val unboundedOneWay = Json.parseToJsonElement(
            """
            {
              "patrol_only": true,
              "use_map": false,
              "patrol_mode": "one_way",
              "shore_mode": "legacy_1d",
              "custom_stop": true,
              "custom_target_catches": 0,
              "custom_max_duration_minutes": 0
            }
            """.trimIndent(),
        ) as JsonObject
        val unboundedRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = unboundedOneWay,
            requirePatrolOnly = true,
        ) as PiNormalizedConfigResult.Valid
        assertEquals("one_way", unboundedRes.normalizedExpected["patrol_mode"]!!.jsonPrimitive.content)
        assertEquals("legacy_1d", unboundedRes.normalizedExpected["shore_mode"]!!.jsonPrimitive.content)
        assertEquals(86_400, unboundedRes.normalizedExpected["effective_patrol_seconds"]!!.jsonPrimitive.int)
        assertEquals(0, unboundedRes.normalizedExpected["effective_max_catches"]!!.jsonPrimitive.int)
        assertFalse(unboundedRes.normalizedExpected["catch_limit_active"]!!.jsonPrimitive.boolean)
    }

    @Test
    fun `s1 strict validator hard-rejects wrong types, out-of-range values, invalid enums, and patrol_only violations`() {
        val cases = listOf(
            Triple("""{"patrol_only":"true"}""", null, PiConfigErrorCode.CONFIG_TYPE_MISMATCH),
            Triple("""{"use_map":0}""", null, PiConfigErrorCode.CONFIG_TYPE_MISMATCH),
            Triple("""{"continuous_sprint":"true"}""", null, PiConfigErrorCode.CONFIG_TYPE_MISMATCH),
            Triple("""{"continuous_sprint":"on"}""", null, PiConfigErrorCode.CONFIG_TYPE_MISMATCH),
            Triple("""{"continuous_sprint":1}""", null, PiConfigErrorCode.CONFIG_TYPE_MISMATCH),
            Triple("""{"continuous_sprint":0}""", null, PiConfigErrorCode.CONFIG_TYPE_MISMATCH),
            Triple("""{"continuous_sprint":null}""", null, PiConfigErrorCode.CONFIG_TYPE_MISMATCH),
            Triple("""{"patrol_minutes":181}""", null, PiConfigErrorCode.CONFIG_OUT_OF_RANGE),
            Triple("""{"max_catches":-1}""", null, PiConfigErrorCode.CONFIG_OUT_OF_RANGE),
            Triple("""{"patrol_mode":"zigzag"}""", null, PiConfigErrorCode.CONFIG_INVALID_ENUM),
            Triple("""{"patrol_mode":"single_pass"}""", null, PiConfigErrorCode.CONFIG_INVALID_ENUM),
            Triple("""{"shore_mode":"bogus"}""", null, PiConfigErrorCode.CONFIG_INVALID_ENUM),
            Triple("""{"shore_mode":"contour_2d_walk"}""", null, PiConfigErrorCode.CONFIG_INVALID_ENUM),
            Triple("""{"shore_mode":"current"}""", null, PiConfigErrorCode.CONFIG_INVALID_ENUM),
            Triple("""{"target_quality":"rare"}""", null, PiConfigErrorCode.CONFIG_INVALID_ENUM),
            Triple("""{"target_quality":"any"}""", null, PiConfigErrorCode.CONFIG_INVALID_ENUM),
            Triple("""{"patrol_only":false,"use_map":false}""", true, PiConfigErrorCode.CONFIG_PATROL_ONLY_VIOLATION),
        )
        for ((jsonText, requirePatrol, expectedCode) in cases) {
            val obj = Json.parseToJsonElement(jsonText) as JsonObject
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                customActionParam = obj,
                requirePatrolOnly = requirePatrol,
            )
            assertTrue("Expected Rejected for $jsonText, got $res", res is PiNormalizedConfigResult.Rejected)
            assertEquals("Wrong errorCode for $jsonText", expectedCode, (res as PiNormalizedConfigResult.Rejected).errorCode)
        }

        // 合法枚举 contour_2d 与 small/medium/large/golden/gold_priority/all 正常通过
        val contourMedium = Json.parseToJsonElement(
            """{"patrol_only":true,"use_map":false,"shore_mode":"contour_2d","target_quality":"medium"}""",
        ) as JsonObject
        val contourRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = contourMedium,
            requirePatrolOnly = true,
        )
        assertTrue("Expected Valid for contour_2d + medium, got $contourRes", contourRes is PiNormalizedConfigResult.Valid)
        assertEquals(
            "contour_2d",
            (contourRes as PiNormalizedConfigResult.Valid).normalizedExpected["shore_mode"]!!.jsonPrimitive.content,
        )

        val goldPriorityObj = Json.parseToJsonElement(
            """{"target_quality":"gold_priority","cast_strategy":"v034_classic"}""",
        ) as JsonObject
        val goldPriorityRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = goldPriorityObj,
        )
        assertTrue("Expected Valid for gold_priority, got $goldPriorityRes", goldPriorityRes is PiNormalizedConfigResult.Valid)
    }

    @Test
    fun `backup mirror surfaces write failures explicitly and quarantines dual corruption without silent overwrite`() {
        val dir = Files.createTempDirectory("pi-bak-hardening").toFile()
        try {
            val primary = dir.resolve("user_configuration.pb")
            val blockingBackupDir = PiBackupMirror.backupFileFor(primary).apply { mkdirs() }
            assertTrue(blockingBackupDir.isDirectory)

            // 1. 镜像写失败必须显式返回错误并抛异常，绝不静默吞掉
            val writeResult = PiBackupMirror.writeVerifiedMirrorChecked(primary, """{"schemaVersion":1}""")
            assertFalse(writeResult.ok)
            assertEquals(PiBackupMirror.ERROR_WRITE_FAILED, writeResult.errorCode)
            try {
                PiBackupMirror.writeVerifiedMirror(primary, """{"schemaVersion":1}""")
                fail("Expected ConfigMirrorWriteException when .bak target is a directory")
            } catch (e: ConfigMirrorWriteException) {
                assertEquals(PiBackupMirror.ERROR_WRITE_FAILED, e.errorCode)
            }

            // 2. 主文件与 .bak 双损坏时留存隔离现场且绝不覆盖原文件内容
            blockingBackupDir.delete()
            val damagedPrimary = "{primary-corrupt-bytes"
            val damagedMirror = "{mirror-corrupt-bytes"
            primary.writeText(damagedPrimary, Charsets.UTF_8)
            PiBackupMirror.backupFileFor(primary).writeText(damagedMirror, Charsets.UTF_8)

            val recovery = PiBackupMirror.recoverOrQuarantineDualCorruption(
                primaryFile = primary,
                primaryError = IOException("primary corrupt"),
                nowEpochMs = 1_700_000_000_123L,
            ) { raw ->
                Json.parseToJsonElement(raw).jsonObject
            }
            assertTrue("Expected DualCorruption, got $recovery", recovery is MirrorRecoveryResult.DualCorruption)
            val dual = recovery as MirrorRecoveryResult.DualCorruption
            assertNotNull(dual.primaryQuarantineFile)
            assertNotNull(dual.mirrorQuarantineFile)
            assertEquals(damagedPrimary, dual.primaryQuarantineFile!!.readText(Charsets.UTF_8))
            assertEquals(damagedMirror, dual.mirrorQuarantineFile!!.readText(Charsets.UTF_8))
            // 磁盘原件必须完好保留，不能被静默覆写
            assertEquals(damagedPrimary, primary.readText(Charsets.UTF_8))
            assertEquals(damagedMirror, PiBackupMirror.backupFileFor(primary).readText(Charsets.UTF_8))
        } finally {
            dir.deleteRecursively()
        }
    }

    @Test
    fun `generic action semanticHash normalizes integer-valued floats and nested keys identically to cpp`() {
        // 还原线上 PetitIslandMapInit 回归样本：含 0.0 / 32.0 整值浮点及全部 18 个排除键噪声
        val navMapFloatParam = Json.parseToJsonElement(
            """
            {
              "sweep_mode": "flat_grid",
              "use_spherical_unwarp": true,
              "grid_cols": 3,
              "grid_rows": 3,
              "overlap_ratio": 0.35,
              "top_inset_ratio": 0.0,
              "tile_size_px": 32.0,
              "preserve_overrides": true,
              "run_auto_calibration": false,
              "assume_min_zoom": false,
              "manual_zoom_grace_s": 8,
              "fallback_island_name": "island",
              "save_debug_tiles": false,
              "timestamp": 1700000001234,
              "timestampMs": 1700000001234,
              "timestampEpochMs": 1700000001234,
              "timestamp_ms": 1700000001234,
              "wallTime": "2026-12-13T00:00:00Z",
              "wallTimeEpochMs": 1700000001234,
              "wall_time": "2026-12-13T00:00:00Z",
              "exportedAt": "2026-12-13T00:00:00Z",
              "createdAt": "2026-12-13T00:00:00Z",
              "updatedAt": "2026-12-13T00:00:00Z",
              "configHash": "ignored",
              "appliedConfigHash": "ignored",
              "semanticHash": "ignored",
              "semantic_hash": "ignored",
              "config_hash": "ignored",
              "hash": "ignored",
              "sha256": "ignored"
            }
            """.trimIndent(),
        ) as JsonObject

        val navMapIntParam = Json.parseToJsonElement(
            """
            {
              "assume_min_zoom": false,
              "fallback_island_name": "island",
              "grid_cols": 3,
              "grid_rows": 3,
              "manual_zoom_grace_s": 8,
              "overlap_ratio": 0.350,
              "preserve_overrides": true,
              "run_auto_calibration": false,
              "save_debug_tiles": false,
              "sweep_mode": "flat_grid",
              "tile_size_px": 32,
              "top_inset_ratio": 0,
              "use_spherical_unwarp": true
            }
            """.trimIndent(),
        ) as JsonObject

        val floatRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = "PetitIslandMapInit",
            customActionParam = navMapFloatParam,
        ) as PiNormalizedConfigResult.Valid
        val intRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = "PetitIslandMapInit",
            customActionParam = navMapIntParam,
        ) as PiNormalizedConfigResult.Valid

        val expectedGoldenJson =
            """{"action":"PetitIslandMapInit","assume_min_zoom":false,"fallback_island_name":"island","grid_cols":3,"grid_rows":3,"manual_zoom_grace_s":8,"overlap_ratio":0.35,"preserve_overrides":true,"run_auto_calibration":false,"save_debug_tiles":false,"schema_version":2,"sweep_mode":"flat_grid","tile_size_px":32,"top_inset_ratio":0,"use_spherical_unwarp":true}"""
        val expectedGoldenHash = "fed5280f73c075f1766cbd4321b132ab114db5aa5fb59e8794778c0ee8563fea"

        assertEquals(expectedGoldenJson, floatRes.canonicalSemanticJson)
        assertEquals(expectedGoldenHash, floatRes.semanticHash)
        assertEquals(floatRes.semanticHash, intRes.semanticHash)

        // 嵌套对象乱序键 + 整值浮点 1.0/2.0/-0.0 归一后亦须逐字节一致
        val nestedA = Json.parseToJsonElement(
            """{"sigma_reprobe_thresh":2.0,"nested":{"z":1.0,"a":-0.0,"arr":[{"b":3.0,"a":0.450}]}}""",
        ) as JsonObject
        val nestedB = Json.parseToJsonElement(
            """{"nested":{"a":0,"arr":[{"a":0.45,"b":3}],"z":1},"sigma_reprobe_thresh":2}""",
        ) as JsonObject
        val resA = PiPipelineDeepMerger.normalizeAndValidateActionParam("PetitAutoWoodcutting", nestedA) as PiNormalizedConfigResult.Valid
        val resB = PiPipelineDeepMerger.normalizeAndValidateActionParam("PetitAutoWoodcutting", nestedB) as PiNormalizedConfigResult.Valid
        assertEquals(resA.canonicalSemanticJson, resB.canonicalSemanticJson)
        assertEquals(resA.semanticHash, resB.semanticHash)
        assertEquals(
            """{"action":"PetitAutoWoodcutting","nested":{"a":0,"arr":[{"a":0.45,"b":3}],"z":1},"schema_version":2,"sigma_reprobe_thresh":2}""",
            resA.canonicalSemanticJson,
        )
    }

    @Test
    fun `s1 cast_strategy validates 4 allowed enums, preserves default compatibility, rejects invalid inputs, and keeps 16-key golden sha256 zero-drift`() {
        val goldenSprintOnHash = "06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679"
        val goldenSprintOnJson =
            """{"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":true,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true}"""

        // 1. 缺省兼容：省略 cast_strategy 与空对象均合法放行，且 16 键黄金 SHA-256 零漂移
        val omittedParam = Json.parseToJsonElement(
            """
            {
              "patrol_only": true,
              "use_map": false,
              "patrol_minutes": 15,
              "patrol_mode": "loop",
              "shore_mode": "contour_2d",
              "use_onnx": true
            }
            """.trimIndent(),
        ) as JsonObject
        val omittedRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = omittedParam,
            requirePatrolOnly = true,
        )
        assertTrue("Expected Valid when cast_strategy is omitted, got $omittedRes", omittedRes is PiNormalizedConfigResult.Valid)
        omittedRes as PiNormalizedConfigResult.Valid
        assertEquals(goldenSprintOnJson, omittedRes.canonicalSemanticJson)
        assertEquals(goldenSprintOnHash, omittedRes.semanticHash)

        val emptyRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = JsonObject(emptyMap()),
        )
        assertTrue("Expected Valid for empty coastal param, got $emptyRes", emptyRes is PiNormalizedConfigResult.Valid)

        // 2. 全部合法抛竿策略枚举放行，requestedValues 保留原值，16 键语义子集与黄金 SHA-256 严格零漂移
        val allowedStrategies = listOf(
            "v034_classic",
            "mobile_refined",
            "center_recheck",
            "flick_cast",
            "adaptive_flick",
            "independent_reticle",
            "v037_fast_precise",
            "v040_adaptive",
        )
        for (strategy in allowedStrategies) {
            val param = Json.parseToJsonElement(
                """
                {
                  "patrol_only": true,
                  "use_map": false,
                  "patrol_minutes": 15,
                  "patrol_mode": "loop",
                  "shore_mode": "contour_2d",
                  "use_onnx": true,
                  "cast_strategy": "$strategy"
                }
                """.trimIndent(),
            ) as JsonObject
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                customActionParam = param,
                requirePatrolOnly = true,
            )
            assertTrue("Expected Valid for cast_strategy=$strategy, got $res", res is PiNormalizedConfigResult.Valid)
            res as PiNormalizedConfigResult.Valid
            assertEquals("16-key semantic subset drifted for $strategy", 16, res.normalizedExpected.size)
            assertFalse("cast_strategy must not alter 16-key semanticSubset", "cast_strategy" in res.normalizedExpected)
            assertEquals("16-key canonical JSON drifted for $strategy", goldenSprintOnJson, res.canonicalSemanticJson)
            assertEquals("16-key golden SHA-256 drifted for $strategy", goldenSprintOnHash, res.semanticHash)
            assertEquals(strategy, res.requestedValues["cast_strategy"]!!.jsonPrimitive.content)
        }

        // 3. 非法类型返回 CONFIG_TYPE_MISMATCH，非法枚举（含大小写/空白/未知值）返回 CONFIG_INVALID_ENUM
        val invalidCases = listOf(
            """{"cast_strategy":123}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"cast_strategy":true}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"cast_strategy":null}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"cast_strategy":["v034_classic"]}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"cast_strategy":{"mode":"v034_classic"}}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"cast_strategy":""}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"cast_strategy":"invalid"}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"cast_strategy":"V034_CLASSIC"}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"cast_strategy":" v034_classic "}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"cast_strategy":"sniper"}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
        )
        for ((jsonText, expectedCode) in invalidCases) {
            val obj = Json.parseToJsonElement(jsonText) as JsonObject
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                customActionParam = obj,
            )
            assertTrue("Expected Rejected for $jsonText, got $res", res is PiNormalizedConfigResult.Rejected)
            assertEquals(
                "Wrong errorCode for $jsonText",
                expectedCode,
                (res as PiNormalizedConfigResult.Rejected).errorCode,
            )
        }

        // 4. 其他 3 个通用钓鱼动作携带 cast_strategy 时自动纳入 buildGenericSemanticSubset 哈希，且不同策略哈希区分
        for (action in listOf("PetitFixedFishing", "PetitRiverFishing", "PetitBazaarBridgeFishing")) {
            val classicRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = action,
                customActionParam = Json.parseToJsonElement("""{"cast_strategy":"v034_classic"}""") as JsonObject,
            ) as PiNormalizedConfigResult.Valid
            val flickRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = action,
                customActionParam = Json.parseToJsonElement("""{"cast_strategy":"flick_cast"}""") as JsonObject,
            ) as PiNormalizedConfigResult.Valid
            assertEquals("v034_classic", classicRes.normalizedExpected["cast_strategy"]!!.jsonPrimitive.content)
            assertEquals("flick_cast", flickRes.normalizedExpected["cast_strategy"]!!.jsonPrimitive.content)
            assertTrue(
                "Generic action $action semanticHash must distinguish different cast_strategy values",
                classicRes.semanticHash != flickRes.semanticHash,
            )
        }

        // 5. PetitCoastalFishing 切换 cast_strategy 时，16 键 semanticHash 零漂移但整包 configHash 随策略变更以防篡改
        val classicPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"cast_strategy":"v034_classic"}}}""",
        ) as JsonObject
        val flickPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"cast_strategy":"flick_cast"}}}""",
        ) as JsonObject
        val classicStamp = PiPipelineDeepMerger.stampTaskOverride(
            sessionId = "sess-cs",
            taskName = "PetitCoastalFishing",
            entryNode = "PetitCoastalFishing",
            mergedOverrides = listOf(classicPatch),
            semanticHash = goldenSprintOnHash,
        )
        val flickStamp = PiPipelineDeepMerger.stampTaskOverride(
            sessionId = "sess-cs",
            taskName = "PetitCoastalFishing",
            entryNode = "PetitCoastalFishing",
            mergedOverrides = listOf(flickPatch),
            semanticHash = goldenSprintOnHash,
        )
        assertEquals(classicStamp.semanticHash, flickStamp.semanticHash)
        assertTrue(
            "configHash must change when cast_strategy changes on PetitCoastalFishing",
            classicStamp.configHash != flickStamp.configHash,
        )
    }

    @Test
    fun `s1 sprint_mode validates 3 allowed enums case-insensitively, aligns continuous_sprint semantics, rejects invalid inputs, and keeps 16-key golden sha256 zero-drift`() {
        val goldenSprintOnHash = "06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679"
        val goldenSprintOnJson =
            """{"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":true,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true}"""
        val goldenSprintOffHash = "bf08aa105b53e9ebf54143be5edb9ee2c069ed19b3fc479402b15e1914d563af"
        val goldenSprintOffJson =
            """{"action":"PetitCoastalFishing","auto_claim_footprints":false,"catch_limit_active":false,"continuous_sprint":false,"custom_stop":false,"effective_auto_nav_to_coast":false,"effective_max_catches":0,"effective_patrol_seconds":900,"effective_use_cached_map":false,"effective_use_map":false,"patrol_mode":"loop","patrol_only":true,"schema_version":2,"shore_mode":"contour_2d","use_map":false,"use_onnx":true}"""

        // 1. 三态枚举（含大小写变体）独立出现或与 continuous_sprint 同现：严格保持 16 键黄金哈希零漂移
        val validCases = listOf(
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"smart","continuous_sprint":true}""", goldenSprintOnJson, goldenSprintOnHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"always","continuous_sprint":true}""", goldenSprintOnJson, goldenSprintOnHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"off","continuous_sprint":false}""", goldenSprintOffJson, goldenSprintOffHash),
            // 仅传 sprint_mode 推导 continuous_sprint
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"smart"}""", goldenSprintOnJson, goldenSprintOnHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"always"}""", goldenSprintOnJson, goldenSprintOnHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"off"}""", goldenSprintOffJson, goldenSprintOffHash),
            // 大小写不敏感归一
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"SMART"}""", goldenSprintOnJson, goldenSprintOnHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"Always"}""", goldenSprintOnJson, goldenSprintOnHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"OfF"}""", goldenSprintOffJson, goldenSprintOffHash),
            // sprint_mode 与基础 continuous_sprint 并存时，以 sprint_mode 语义为准（与 C++ PatrolSprintMode 一致）
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"off","continuous_sprint":true}""", goldenSprintOffJson, goldenSprintOffHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"sprint_mode":"smart","continuous_sprint":false}""", goldenSprintOnJson, goldenSprintOnHash),
            // 仅传旧布尔 continuous_sprint 保持 100% 向后兼容
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"continuous_sprint":true}""", goldenSprintOnJson, goldenSprintOnHash),
            Triple("""{"patrol_only":true,"use_map":false,"patrol_minutes":15,"patrol_mode":"loop","shore_mode":"contour_2d","use_onnx":true,"continuous_sprint":false}""", goldenSprintOffJson, goldenSprintOffHash),
        )
        for ((jsonText, expectedJson, expectedHash) in validCases) {
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                customActionParam = Json.parseToJsonElement(jsonText) as JsonObject,
                requirePatrolOnly = true,
            )
            assertTrue("Expected Valid for $jsonText, got $res", res is PiNormalizedConfigResult.Valid)
            res as PiNormalizedConfigResult.Valid
            assertEquals("16-key semantic subset drifted for $jsonText", 16, res.normalizedExpected.size)
            assertFalse("sprint_mode must not alter 16-key semanticSubset", "sprint_mode" in res.normalizedExpected)
            assertEquals("canonical JSON mismatch for $jsonText", expectedJson, res.canonicalSemanticJson)
            assertEquals("golden sha256 mismatch for $jsonText", expectedHash, res.semanticHash)
        }

        // 2. 非法类型返回 CONFIG_TYPE_MISMATCH，未知枚举/空白返回 CONFIG_INVALID_ENUM
        val invalidCases = listOf(
            """{"sprint_mode":123}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"sprint_mode":true}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"sprint_mode":false}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"sprint_mode":null}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"sprint_mode":["smart"]}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"sprint_mode":{"mode":"smart"}}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
            """{"sprint_mode":""}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"sprint_mode":"on"}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"sprint_mode":"fast"}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"sprint_mode":" smart "}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"sprint_mode":"invalid"}""" to PiConfigErrorCode.CONFIG_INVALID_ENUM,
            """{"sprint_mode":"smart","continuous_sprint":"on"}""" to PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
        )
        for ((jsonText, expectedCode) in invalidCases) {
            val res = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                customActionParam = Json.parseToJsonElement(jsonText) as JsonObject,
            )
            assertTrue("Expected Rejected for $jsonText, got $res", res is PiNormalizedConfigResult.Rejected)
            assertEquals(
                "Wrong errorCode for $jsonText",
                expectedCode,
                (res as PiNormalizedConfigResult.Rejected).errorCode,
            )
        }

        // 3. smart 与 always 共享 16 键黄金 semanticHash，但整包 configHash 随 sprint_mode 变化以防篡改
        val smartPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"smart","continuous_sprint":true}}}""",
        ) as JsonObject
        val alwaysPatch = Json.parseToJsonElement(
            """{"PetitCoastalFishing":{"custom_action_param":{"sprint_mode":"always","continuous_sprint":true}}}""",
        ) as JsonObject
        val smartStamp = PiPipelineDeepMerger.stampTaskOverride(
            sessionId = "sess-sm",
            taskName = "PetitCoastalFishing",
            entryNode = "PetitCoastalFishing",
            mergedOverrides = listOf(smartPatch),
            semanticHash = goldenSprintOnHash,
        )
        val alwaysStamp = PiPipelineDeepMerger.stampTaskOverride(
            sessionId = "sess-sm",
            taskName = "PetitCoastalFishing",
            entryNode = "PetitCoastalFishing",
            mergedOverrides = listOf(alwaysPatch),
            semanticHash = goldenSprintOnHash,
        )
        assertEquals(smartStamp.semanticHash, alwaysStamp.semanticHash)
        assertTrue(
            "configHash must change when sprint_mode switches between smart and always",
            smartStamp.configHash != alwaysStamp.configHash,
        )
    }

    @Test
    fun `radiant screenshot fields validate strictly and keep s1 golden semantic hash invariant`() {
        val goldenSprintOnHash = "06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679"
        val validParam = Json.parseToJsonElement(
            """
            {
              "patrol_only": true,
              "use_map": false,
              "auto_nav_to_coast": true,
              "use_cached_map": true,
              "auto_claim_footprints": true,
              "max_catches": 20,
              "patrol_minutes": 15,
              "patrol_mode": "loop",
              "shore_mode": "contour_2d",
              "use_onnx": true,
              "auto_radiant_screenshot": true,
              "radiant_screenshot_dir": "overrides/fishing_screenshots",
              "radiant_screenshot_mask_uid": false
            }
            """.trimIndent(),
        ) as JsonObject
        val okRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = validParam,
            requirePatrolOnly = true,
        )
        assertTrue("Expected Valid result, got $okRes", okRes is PiNormalizedConfigResult.Valid)
        assertEquals(goldenSprintOnHash, (okRes as PiNormalizedConfigResult.Valid).semanticHash)

        for (badJson in listOf(
            """{"auto_radiant_screenshot":"true"}""",
            """{"radiant_screenshot_mask_uid":1}""",
            """{"radiant_screenshot_dir":123}""",
            """{"radiant_screenshot_dir":true}""",
        )) {
            val badRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                customActionParam = Json.parseToJsonElement(badJson) as JsonObject,
            )
            assertTrue("Expected Rejected for $badJson, got $badRes", badRes is PiNormalizedConfigResult.Rejected)
            assertEquals(
                PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                (badRes as PiNormalizedConfigResult.Rejected).errorCode,
            )
        }
    }

    @Test
    fun `auto_jump validates strictly as boolean and keeps s1 golden semantic hash invariant`() {
        val goldenSprintOnHash = "06e55a4655a42b4724c583efde8e68dc747c5d605abec04c2bcf418d8aa65679"
        val validParam = Json.parseToJsonElement(
            """
            {
              "patrol_only": true,
              "use_map": false,
              "auto_nav_to_coast": true,
              "use_cached_map": true,
              "auto_claim_footprints": true,
              "max_catches": 20,
              "patrol_minutes": 15,
              "patrol_mode": "loop",
              "shore_mode": "contour_2d",
              "use_onnx": true,
              "auto_jump": true
            }
            """.trimIndent(),
        ) as JsonObject
        val okRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
            customActionParam = validParam,
            requirePatrolOnly = true,
        )
        assertTrue("Expected Valid result, got $okRes", okRes is PiNormalizedConfigResult.Valid)
        assertEquals(goldenSprintOnHash, (okRes as PiNormalizedConfigResult.Valid).semanticHash)

        for (badJson in listOf("""{"auto_jump":"true"}""", """{"auto_jump":1}""")) {
            val badRes = PiPipelineDeepMerger.normalizeAndValidateActionParam(
                action = PiPipelineDeepMerger.ACTION_COASTAL_FISHING,
                customActionParam = Json.parseToJsonElement(badJson) as JsonObject,
            )
            assertTrue("Expected Rejected for $badJson, got $badRes", badRes is PiNormalizedConfigResult.Rejected)
            assertEquals(
                PiConfigErrorCode.CONFIG_TYPE_MISMATCH,
                (badRes as PiNormalizedConfigResult.Rejected).errorCode,
            )
        }
    }

    @Test
    fun `cross-end semantic redaction handles arrays, nested secrets, case-insensitive keys, token counts, and depth cap`() {
        val raw = Json.parseToJsonElement(
            """{"custom_codes":["XBGD1234","",null,42,true],"STAR_CODE":"MYSTAR99","nested":{"api_key":"sk-secret-123","secret_box":{"label":"inner-val","empty":"","flag":true,"items":["A",""]}},"total_tokens":128,"prompt_tokens":64,"use_star_code":true}""",
        ) as JsonObject
        val valid = PiPipelineDeepMerger.normalizeAndValidateActionParam(
            action = "PetitRedeemCode",
            customActionParam = raw,
        ) as PiNormalizedConfigResult.Valid

        val expectedJson =
            """{"STAR_CODE":"[REDACTED_SECRET]","action":"PetitRedeemCode","custom_codes":["[REDACTED_SECRET]","",null,"[REDACTED_SECRET]","[REDACTED_SECRET]"],"nested":{"api_key":"[REDACTED_SECRET]","secret_box":{"empty":"","flag":"[REDACTED_SECRET]","items":["[REDACTED_SECRET]",""],"label":"[REDACTED_SECRET]"}},"prompt_tokens":64,"schema_version":2,"total_tokens":128,"use_star_code":true}"""
        val expectedObj = Json.parseToJsonElement(expectedJson) as JsonObject

        assertEquals(expectedJson, valid.canonicalSemanticJson)
        assertEquals(PiPipelineDeepMerger.computeSemanticHash(expectedObj), valid.semanticHash)
        listOf("XBGD1234", "MYSTAR99", "sk-secret-123", "inner-val").forEach { secret ->
            assertFalse("Sensitive plaintext leaked: $secret", secret in valid.canonicalSemanticJson)
        }

        // 深度达到 64 时无论是否敏感均保守返回 [REDACTED_DEPTH_LIMIT]
        var deep: kotlinx.serialization.json.JsonElement = kotlinx.serialization.json.JsonPrimitive("leaf")
        repeat(65) { deep = JsonObject(mapOf("k" to deep)) }
        val sanitizedDeep = PiPipelineDeepMerger.sanitizeSensitiveSemanticFields(deep as JsonObject)
        assertTrue(sanitizedDeep.toString().contains("[REDACTED_DEPTH_LIMIT]"))
        assertFalse(sanitizedDeep.toString().contains("leaf"))
    }

    @Test
    fun `config hard-reject codes map to explicit hint_keys instead of obs_err_unknown and verifyAckOrThrow still enforces ort spinning guard`() {
        // 1. 保留 verifyAckOrThrow 对真实 ortAllowSpinningDisabled=false 的硬拒防线
        val stamp = PiPipelineDeepMerger.stampTaskOverride(
            sessionId = "exec-ort-guard",
            taskName = "PetitCoastalFishing",
            entryNode = "PetitCoastalFishing",
            mergedOverrides = emptyList(),
        )
        val badOrtAck = PiConfigAck(
            sessionId = "exec-ort-guard",
            taskName = "PetitCoastalFishing",
            appliedConfigHash = stamp.configHash,
            ortAllowSpinningDisabled = false,
            schemaVersion = 1,
        )
        try {
            PiPipelineDeepMerger.verifyAckOrThrow(stamp, badOrtAck)
            fail("Expected PiConfigAckMismatchException when ortAllowSpinningDisabled == false")
        } catch (ex: PiConfigAckMismatchException) {
            assertEquals(PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION, ex.errorCode)
        }

        // 2. 全部配置/ACK 硬拒错误码在 ObservabilityErrorCode 中均为已注册已知码，绝不退化为 obs_err_unknown
        val expectedHints = mapOf(
            PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION to "obs_err_config_ort_spinning_violation",
            PiConfigErrorCode.CONFIG_ACK_TIMEOUT to "obs_err_config_ack_timeout",
            PiConfigErrorCode.CONFIG_ACK_HASH_MISMATCH to "obs_err_config_hash_mismatch",
            PiConfigErrorCode.CONFIG_SEMANTIC_HASH_MISMATCH to "obs_err_config_hash_mismatch",
            PiConfigErrorCode.CONFIG_ACK_REJECTED to "obs_err_config_ack_rejected",
        )
        for ((code, expectedHint) in expectedHints) {
            val desc = ObservabilityErrorCode.describe(code)
            assertTrue("Expected known observability error code for $code", desc.known)
            assertEquals("config", desc.stage)
            assertEquals("config", desc.module)
            assertEquals(expectedHint, desc.userHintKey)
            assertFalse("Must never fall back to obs_err_unknown for $code", desc.userHintKey == "obs_err_unknown")
        }

        // 3. 异步硬拒以 BUSINESS_FAILURE + COMPLETED_WITH_FAILURES 收口时，summary.txt 输出明确 hint_key 与 BUSINESS_FAILURE
        val aggregator = RunProgressAggregator(appSessionId = "app-cfg-1", clock = { 10_000L })
        aggregator.beginRun(
            executionId = "exec-ort-guard",
            plannedTasks = listOf(PlannedTaskSpec("inst-1", "PetitCoastalFishing", "海岸钓鱼")),
        )
        aggregator.onStopRequested("exec-ort-guard", StopSource.BUSINESS_FAILURE)
        val ended = aggregator.endRun(
            executionId = "exec-ort-guard",
            requestedOutcome = SessionOutcome.COMPLETED_WITH_FAILURES,
            stage = "config",
            errorCode = PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION,
        )
        assertEquals(StopSource.BUSINESS_FAILURE, ended.stopSource)
        assertEquals(SessionOutcome.FAILED, ended.sessionOutcome)
        assertNotNull(ended.primaryFailure)
        val primaryFailure = ended.primaryFailure!!
        assertEquals(PiConfigErrorCode.CONFIG_ORT_SPINNING_VIOLATION, primaryFailure.errorCode)
        assertEquals("obs_err_config_ort_spinning_violation", primaryFailure.userHintKey)

        val summary = DiagnosticExportFormatter.renderSummaryText(
            scope = DiagnosticExportScope.LatestFailure,
            snapshot = ended,
            events = emptyList(),
            health = DiagnosticsHealth(),
        )
        assertTrue("summary.txt must report stop_source: BUSINESS_FAILURE:\n$summary", "stop_source: BUSINESS_FAILURE" in summary)
        assertTrue("summary.txt must report explicit hint_key:\n$summary", "hint_key: obs_err_config_ort_spinning_violation" in summary)
        assertFalse("summary.txt must not report obs_err_unknown:\n$summary", "obs_err_unknown" in summary)
    }
}
