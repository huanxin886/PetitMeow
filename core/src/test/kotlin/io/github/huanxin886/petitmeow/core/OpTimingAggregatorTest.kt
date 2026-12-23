package io.github.huanxin886.petitmeow.core

import io.github.huanxin886.petitmeow.core.logging.FishingFunnelSummary
import io.github.huanxin886.petitmeow.core.logging.ModelTimingSummary
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_ALLOWED_CATEGORIES
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_FISHING_FUNNEL
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_ROUND_METRICS
import io.github.huanxin886.petitmeow.core.logging.OP_TIMING_EVENT_TASK_TIMING
import io.github.huanxin886.petitmeow.core.logging.OpTimingAggregator
import io.github.huanxin886.petitmeow.core.logging.OpTimingEntry
import io.github.huanxin886.petitmeow.core.logging.RoundTimingSnapshot
import io.github.huanxin886.petitmeow.core.logging.TaskTimingSummary
import io.github.huanxin886.petitmeow.core.logging.normalizeOpTracerModelTag
import io.github.huanxin886.petitmeow.core.logging.sanitizeOpCategory
import io.github.huanxin886.petitmeow.core.logging.sanitizeSafeTelemetryTag
import io.github.huanxin886.petitmeow.core.logging.weightedMergeP50
import kotlinx.serialization.encodeToString
import kotlinx.serialization.json.Json
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class OpTimingAggregatorTest {

    @Test
    fun parsesCrossEndProtocolJsonWithUnknownKeysAndDefaults() {
        val agg = OpTimingAggregator()

        val roundJson = """
            {
              "event": "round_metrics",
              "schema_version": 2,
              "task": "PetitCoastalFishing",
              "domain": "fishing",
              "round_index": 3,
              "round_ms": 1234.5,
              "slow_round": false,
              "unknown_extra_field": "ignored",
              "ops": [
                {"cat": "capture", "tag": "frame", "n": 4, "err": 0, "total_ms": 120.0, "excl_ms": 120.0, "max_ms": 38.2},
                {"cat": "inference", "tag": "fish_det", "n": 2, "err": 0, "total_ms": 200.0, "excl_ms": 180.0, "max_ms": 95.0}
              ]
            }
        """.trimIndent()
        val taskJson = """
            {
              "event": "task_timing",
              "schema_version": 2,
              "task": "PetitCoastalFishing",
              "action": "PetitFishLoop",
              "domain": "fishing",
              "rounds": 12,
              "elapsed_ms": 15200.0,
              "future_key": 999,
              "ops": [
                {"cat": "capture", "tag": "frame", "n": 48, "err": 1, "total_ms": 480.0, "excl_ms": 480.0, "avg_ms": 10.0, "p50_ms": 9.5, "p95_ms": 18.0, "max_ms": 32.0},
                {"cat": "inference", "tag": "fish_det", "n": 40, "err": 0, "cold": 1, "ep": "XNNPACK", "total_ms": 620.0, "excl_ms": 620.0, "avg_ms": 15.5, "p50_ms": 14.8, "p95_ms": 21.0, "max_ms": 48.2},
                {"cat": "sleep_wait", "tag": "sleep_wait", "n": 10, "err": 0, "total_ms": 200.0, "excl_ms": 200.0, "avg_ms": 20.0, "p50_ms": 20.0, "p95_ms": 25.0, "max_ms": 28.0}
              ]
            }
        """.trimIndent()
        val funnelJson = """
            {
              "event": "fishing_funnel_summary",
              "schema_version": 2,
              "task": "PetitCoastalFishing",
              "casts": 10,
              "catches": 8,
              "pre_bite_escape": 1,
              "hooked_lost": 1,
              "empty_casts": 0,
              "verify_rejects": 0,
              "aim_cancels": 0
            }
        """.trimIndent()

        assertTrue(agg.consumeEventJson(OP_TIMING_EVENT_ROUND_METRICS, roundJson))
        // 在收到 task_timing 前，topBottlenecks 回退至最近一轮 ops（按 excl_ms 降序）
        assertEquals(listOf("fish_det", "frame"), agg.topBottlenecks(3).map { it.tag })

        assertTrue(agg.consumeEventJson(OP_TIMING_EVENT_TASK_TIMING, taskJson))
        assertTrue(agg.consumeEventJson(OP_TIMING_EVENT_FISHING_FUNNEL, funnelJson))
        assertFalse(agg.consumeEventJson(OP_TIMING_EVENT_ROUND_METRICS, "{broken-json"))
        assertFalse(agg.consumeEventJson("unknown_event", "{}"))

        val snap = agg.snapshot()
        val lastRound = snap.lastRound
        assertNotNull(lastRound)
        assertEquals(3, lastRound!!.roundIndex)
        assertEquals(1234.5, lastRound.roundMs, 1e-6)
        assertEquals(30.0, lastRound.ops.first { it.tag == "frame" }.avgMs, 1e-6)
        assertTrue(snap.slowRounds.isEmpty())
        assertEquals(12, snap.totalRounds)
        assertEquals(15200.0, snap.elapsedMs, 1e-6)

        // task_timing 按 excl_ms 降序排列：fish_det(620) > frame(480) > sleep_wait(200)
        assertEquals(listOf("fish_det", "frame", "sleep_wait"), snap.opTimings.map { it.tag })
        assertEquals(listOf("fish_det", "frame"), agg.topBottlenecks(2).map { it.tag })

        // cat == "inference" 自动提取入 modelTimings
        assertEquals(1, snap.modelTimings.size)
        val model = snap.modelTimings.single()
        assertEquals("PetitCoastalFishing", model.task)
        assertEquals("PetitFishLoop", model.action)
        assertEquals("fish_det", model.model)
        assertEquals(40L, model.calls)
        assertEquals(1L, model.coldCalls)
        assertEquals("XNNPACK", model.ep)
        assertEquals(620.0, model.totalMs, 1e-6)

        // 钓鱼漏斗完整解析
        val funnel = snap.fishingFunnel
        assertNotNull(funnel)
        assertEquals(10, funnel!!.casts)
        assertEquals(8, funnel.catches)
        assertEquals(1, funnel.preBiteEscape)
        assertEquals(1, funnel.hookedLost)
    }

    @Test
    fun slowRoundRingCapsAtTenAndExcludesNormalRounds() {
        val agg = OpTimingAggregator(maxSlowRounds = 10)
        for (i in 1..20) {
            val isSlow = i <= 15
            agg.recordRound(
                RoundTimingSnapshot(
                    task = "Woodcut",
                    domain = "woodcutting",
                    roundIndex = i,
                    roundMs = if (isSlow) 3000.0 + i else 450.0,
                    slowRound = isSlow,
                    ops = listOf(OpTimingEntry(cat = "action", tag = "chop", count = 1, totalMs = 100.0, exclMs = 100.0)),
                ),
            )
        }
        val snap = agg.snapshot()
        assertEquals(20, snap.totalRounds)
        val lastRound = snap.lastRound!!
        assertEquals(20, lastRound.roundIndex)
        assertFalse(lastRound.slowRound)
        assertEquals(10, snap.slowRounds.size)
        assertEquals((6..15).toList(), snap.slowRounds.map { it.roundIndex })
    }

    @Test
    fun fusesModelInferenceSummaryWithTaskTimingWithoutDoubleCounting() {
        val agg = OpTimingAggregator()
        // 1. 同一 (task, action, model) 先收到两次 model_inference_summary（应相加：10+5=15）
        agg.recordModelInferenceSummary(
            ModelTimingSummary(
                task = "CoastalFishing",
                action = "PetitFishLoop",
                model = "fish_det",
                calls = 10L,
                errors = 1L,
                coldCalls = 1L,
                avgMs = 12.5,
                p50Ms = 11.0,
                p95Ms = 24.0,
                minMs = 8.0,
                maxMs = 30.0,
                totalMs = 125.0,
            ),
        )
        agg.recordModelInferenceSummary(
            ModelTimingSummary(
                task = "CoastalFishing",
                action = "PetitFishLoop",
                model = "fish_det",
                calls = 5L,
                errors = 0L,
                coldCalls = 0L,
                avgMs = 10.0,
                p50Ms = 10.0,
                p95Ms = 14.0,
                minMs = 7.0,
                maxMs = 15.0,
                totalMs = 50.0,
            ),
        )
        // 2. 同键 task_timing 到达并补充 ep="XNNPACK"，同时带入仅在 task_timing 出现的另一模型 coastal_seg
        agg.recordTaskTiming(
            TaskTimingSummary(
                task = "CoastalFishing",
                action = "PetitFishLoop",
                rounds = 5,
                elapsedMs = 1200.0,
                ops = listOf(
                    OpTimingEntry(
                        cat = "inference",
                        tag = "fish_det",
                        count = 15L,
                        errors = 1L,
                        coldCalls = 1L,
                        ep = "XNNPACK",
                        totalMs = 175.0,
                        exclMs = 175.0,
                        avgMs = 11.67,
                        p50Ms = 10.5,
                        p95Ms = 24.0,
                        maxMs = 30.0,
                    ),
                    OpTimingEntry(
                        cat = "inference",
                        tag = "coastal_seg",
                        count = 4L,
                        errors = 0L,
                        coldCalls = 1L,
                        ep = "NNAPI",
                        totalMs = 240.0,
                        exclMs = 240.0,
                        avgMs = 60.0,
                        p50Ms = 58.0,
                        p95Ms = 70.0,
                        maxMs = 72.0,
                    ),
                ),
            ),
        )

        val models = agg.snapshot().modelTimings
        assertEquals(2, models.size)
        // coastal_seg (240ms) 排在 fish_det (175ms) 前
        assertEquals("coastal_seg", models[0].model)
        assertEquals("NNAPI", models[0].ep)
        assertEquals(4L, models[0].calls)

        val fish = models[1]
        assertEquals("fish_det", fish.model)
        // 绝不双计成 30 次或 350ms
        assertEquals(15L, fish.calls)
        assertEquals(175.0, fish.totalMs, 1e-6)
        assertEquals(175.0 / 15.0, fish.avgMs, 1e-6)
        assertEquals(7.0, fish.minMs, 1e-6)
        assertEquals("XNNPACK", fish.ep)
    }

    @Test
    fun safeTelemetrySummaryEnforcesAllowlistAndZeroPii() {
        val emptyAgg = OpTimingAggregator()
        assertNull(emptyAgg.toSafeTelemetrySummary())

        val agg = OpTimingAggregator()
        agg.recordTaskTiming(
            TaskTimingSummary(
                task = "uid=12345678 /data/user/0/secret",
                action = "secret_action",
                rounds = 4,
                elapsedMs = 4200.0,
                ops = listOf(
                    OpTimingEntry(cat = "inference", tag = "fish_det", count = 10, totalMs = 300.0, exclMs = 300.0, avgMs = 30.0, p95Ms = 45.0, maxMs = 50.0),
                    OpTimingEntry(cat = "INVALID_CAT", tag = "C:\\Users\\alice\\token.txt", count = 3, totalMs = 200.0, exclMs = 200.0),
                    OpTimingEntry(cat = "ocr", tag = "uid_12345678", count = 2, totalMs = 150.0, exclMs = 150.0),
                    OpTimingEntry(cat = "action", tag = "XBGD2026ABC", count = 1, totalMs = 120.0, exclMs = 120.0),
                    OpTimingEntry(cat = "other", tag = "api_key", count = 1, totalMs = 90.0, exclMs = 90.0),
                    OpTimingEntry(cat = "capture", tag = "my_secret_val", count = 1, totalMs = 80.0, exclMs = 80.0),
                    OpTimingEntry(cat = "ocr", tag = "screen text with space", count = 1, totalMs = 70.0, exclMs = 70.0),
                ),
            ),
        )
        agg.recordFishingFunnel(
            FishingFunnelSummary(task = "uid=987654321", casts = 5, catches = 4, hookedLost = 1),
        )

        val safe = agg.toSafeTelemetrySummary(dynamicSecrets = listOf("my_secret_val"))
        assertNotNull(safe)
        val encoded = Json.encodeToString(safe!!)

        // 验证全部 cat 属于 18 类白名单
        assertTrue(safe.topOps.all { it.cat in OP_TIMING_ALLOWED_CATEGORIES })
        assertEquals("fish_det", safe.topOps[0].tag)
        assertEquals("inference", safe.topOps[0].cat)
        // 所有含路径 / UID / 兑换码 / 敏感键 / 动态密钥 / 空格的 tag 均被严格降级为 "other"
        for (idx in 1 until safe.topOps.size) {
            assertEquals("Unsafe tag at index $idx must be downgraded to other", "other", safe.topOps[idx].tag)
        }
        assertEquals("other", safe.topOps[1].cat)
        // 序列化 JSON 严禁泄露任何 PII / 路径 / 密钥 / task 名
        assertFalse(encoded.contains("12345678"))
        assertFalse(encoded.contains("987654321"))
        assertFalse(encoded.contains("alice"))
        assertFalse(encoded.contains("XBGD2026"))
        assertFalse(encoded.contains("my_secret_val"))
        assertFalse(encoded.contains("api_key"))
        assertFalse(encoded.contains("screen text"))
        val safeFunnel = safe.fishingFunnel!!
        assertEquals(5, safeFunnel.casts)
        assertEquals(4, safeFunnel.catches)

        // 独立工具函数边界验证
        assertEquals("other", sanitizeOpCategory("unknown_bucket"))
        assertEquals("sleep_wait", sanitizeOpCategory(" SLEEP_WAIT "))
        assertEquals("other", sanitizeSafeTelemetryTag("123456789"))
        assertEquals("other", sanitizeSafeTelemetryTag("/data/local/tmp"))
        assertEquals("coastal_seg_v7", sanitizeSafeTelemetryTag("coastal_seg_v7"))
    }

    @Test
    fun fusesNormalizedSubdirModelNamesPreservingReadablePathAndWeightedP50() {
        val agg = OpTimingAggregator()
        // 模拟真实 C++ 双源：model_inference_summary 保留子目录路径名，task_timing 按 normalize_op_tag 归一化
        agg.recordModelInferenceSummary(
            ModelTimingSummary(
                task = "PetitCoastalFishing",
                action = "PetitFishLoop",
                model = "fishing/fish_det",
                calls = 30L,
                errors = 0L,
                coldCalls = 1L,
                avgMs = 10.0,
                p50Ms = 10.0,
                p95Ms = 16.0,
                minMs = 6.0,
                maxMs = 20.0,
                totalMs = 300.0,
            ),
        )
        agg.recordModelInferenceSummary(
            ModelTimingSummary(
                task = "PetitCoastalFishing",
                action = "PetitFishLoop",
                model = "fishing/fish_det",
                calls = 10L,
                errors = 1L,
                coldCalls = 0L,
                avgMs = 22.0,
                p50Ms = 22.0,
                p95Ms = 28.0,
                minMs = 4.0,
                maxMs = 30.0,
                totalMs = 220.0,
            ),
        )
        agg.recordModelInferenceSummary(
            ModelTimingSummary(
                task = "PetitCoastalFishing",
                action = "PetitFishLoop",
                model = "detect/fishing/fish-det.v2",
                calls = 8L,
                errors = 0L,
                coldCalls = 1L,
                avgMs = 15.0,
                p50Ms = 14.0,
                p95Ms = 20.0,
                minMs = 10.0,
                maxMs = 22.0,
                totalMs = 120.0,
            ),
        )
        agg.recordTaskTiming(
            TaskTimingSummary(
                task = "PetitCoastalFishing",
                action = "PetitFishLoop",
                rounds = 10,
                elapsedMs = 4000.0,
                ops = listOf(
                    OpTimingEntry(
                        cat = "inference",
                        tag = "fishing_fish_det",
                        count = 40L,
                        errors = 1L,
                        coldCalls = 1L,
                        ep = "XNNPACK",
                        totalMs = 520.0,
                        exclMs = 520.0,
                        avgMs = 13.0,
                        p50Ms = 12.5,
                        p95Ms = 28.0,
                        maxMs = 30.0,
                    ),
                    OpTimingEntry(
                        cat = "inference",
                        tag = "detect_fishing_fish_det_v2",
                        count = 8L,
                        errors = 0L,
                        coldCalls = 1L,
                        ep = "NNAPI",
                        totalMs = 120.0,
                        exclMs = 120.0,
                        avgMs = 15.0,
                        p50Ms = 14.0,
                        p95Ms = 20.0,
                        maxMs = 22.0,
                    ),
                ),
            ),
        )

        val models = agg.snapshot().modelTimings
        assertEquals("Normalized subdirectory models must fuse without duplicating", 2, models.size)
        val primary = models[0]
        assertEquals("fishing/fish_det", primary.model)
        assertEquals(40L, primary.calls)
        assertEquals(520.0, primary.totalMs, 1e-6)
        assertEquals(4.0, primary.minMs, 1e-6)
        // 样本加权 p50 = (10*30 + 22*10) / 40 = 13.0
        assertEquals(13.0, primary.p50Ms, 1e-6)
        assertEquals("XNNPACK", primary.ep)

        val secondary = models[1]
        assertEquals("detect/fishing/fish-det.v2", secondary.model)
        assertEquals(8L, secondary.calls)
        assertEquals("NNAPI", secondary.ep)

        // 验证长路径截断与 C++ kOpTracerMaxTagLen=47 对齐
        val longName = "detect/fishing/very-long-model-name-with-many.segments.v99"
        val normalized = normalizeOpTracerModelTag(longName)
        assertTrue(normalized.length <= 47)
        assertFalse(normalized.endsWith('_'))
        assertEquals("detect_fishing_fish_det_v2", normalizeOpTracerModelTag("detect/fishing/fish-det.v2"))
        assertEquals(13.0, weightedMergeP50(10.0, 30L, 22.0, 10L), 1e-6)
    }

    @Test
    fun `model_load category is whitelisted, aggregated, and kept distinct from inference buckets`() {
        assertTrue("model_load" in OP_TIMING_ALLOWED_CATEGORIES)
        val agg = OpTimingAggregator()
        agg.recordTaskTiming(
            TaskTimingSummary(
                task = "PetitFixedFishing",
                action = "PetitFixedFishing",
                domain = "fishing",
                rounds = 2,
                elapsedMs = 1500.0,
                ops = listOf(
                    OpTimingEntry(
                        cat = "model_load",
                        tag = "load_coastal_seg",
                        count = 1L,
                        errors = 0L,
                        coldCalls = 1L,
                        ep = "XNNPACK",
                        totalMs = 142.3,
                        exclMs = 142.3,
                        avgMs = 142.3,
                        p50Ms = 142.3,
                        p95Ms = 142.3,
                        maxMs = 142.3,
                    ),
                    OpTimingEntry(
                        cat = "inference",
                        tag = "coastal_seg",
                        count = 5L,
                        errors = 0L,
                        coldCalls = 1L,
                        ep = "XNNPACK",
                        totalMs = 80.0,
                        exclMs = 80.0,
                        avgMs = 16.0,
                        p50Ms = 15.0,
                        p95Ms = 20.0,
                        maxMs = 21.0,
                    ),
                ),
            ),
        )
        val snap = agg.snapshot()
        val loadOp = snap.opTimings.firstOrNull { it.cat == "model_load" && it.tag == "load_coastal_seg" }
        assertNotNull(loadOp)
        assertEquals(142.3, loadOp!!.totalMs, 1e-6)
        assertEquals("XNNPACK", loadOp.ep)
        // model_load 不应混入纯推理的 modelTimings 分桶
        assertEquals(1, snap.modelTimings.size)
        assertEquals("coastal_seg", snap.modelTimings[0].model)
        val telemetry = agg.toSafeTelemetrySummary()
        assertNotNull(telemetry)
        assertTrue(telemetry!!.topOps.any { it.cat == "model_load" && it.tag == "load_coastal_seg" })
    }

    @Test
    fun recordOpSampleAggregatesSanitizesCapsBucketsAndFeedsNativePipelineSnapshot() {
        val agg = OpTimingAggregator()
        assertFalse(agg.snapshot().hasAnyTiming)
        assertNull(agg.toSafeTelemetrySummary())

        // 正常多笔累加 + 非法数值（负值/NaN/Infinity）归一化 + 未知分类回退 + 无效 countDelta 忽略
        agg.recordOpSample(cat = "OCR", tag = "reco_Mail_ClaimAll", durationMs = 40.0)
        agg.recordOpSample(cat = "ocr", tag = "reco_Mail_ClaimAll", durationMs = 80.0, isError = true)
        agg.recordOpSample(cat = "ocr", tag = "reco_Mail_ClaimAll", durationMs = -15.0)
        agg.recordOpSample(cat = "ocr", tag = "reco_Mail_ClaimAll", durationMs = Double.NaN)
        agg.recordOpSample(cat = "ocr", tag = "reco_Mail_ClaimAll", durationMs = Double.POSITIVE_INFINITY)
        agg.recordOpSample(cat = "ocr", tag = "reco_Mail_ClaimAll", durationMs = 500.0, countDelta = 0L)
        agg.recordOpSample(cat = "ocr", tag = "reco_Mail_ClaimAll", durationMs = 500.0, countDelta = -2L)
        agg.recordOpSample(cat = "touch", tag = "act_Mail_ClickClaim", durationMs = 150.0)
        agg.recordOpSample(cat = "sleep_wait", tag = "wf_Mail_Wait\nNext", durationMs = 200.0)
        agg.recordOpSample(cat = "unknown_cat", tag = "   ", durationMs = 25.0)

        // 未调用 recordNativePipelineElapsed 时，elapsedMs 仍能准确回退到样本耗时之和
        val beforeNodeElapsed = agg.snapshot()
        assertTrue(beforeNodeElapsed.hasAnyTiming)
        assertEquals(495.0, beforeNodeElapsed.elapsedMs, 1e-6)

        // 记录原生 Pipeline 节点总耗时与轮次：优先反映节点总耗时而不与子操作双计
        agg.recordNativePipelineElapsed(elapsedMs = 620.0, roundDelta = 3)
        agg.recordNativePipelineElapsed(elapsedMs = -10.0, roundDelta = -1)
        agg.recordNativePipelineElapsed(elapsedMs = Double.NaN, roundDelta = 0)

        val snap = agg.snapshot()
        assertTrue(snap.hasAnyTiming)
        assertEquals(620.0, snap.elapsedMs, 1e-6)
        assertEquals(3, snap.totalRounds)
        assertEquals(listOf("wf_Mail_Wait Next", "act_Mail_ClickClaim", "reco_Mail_ClaimAll"), agg.topBottlenecks(3).map { it.tag })

        val ocrEntry = snap.opTimings.first { it.cat == "ocr" && it.tag == "reco_Mail_ClaimAll" }
        assertEquals(5L, ocrEntry.count)
        assertEquals(1L, ocrEntry.errors)
        assertEquals(120.0, ocrEntry.totalMs, 1e-6)
        assertEquals(120.0, ocrEntry.exclMs, 1e-6)
        assertEquals(24.0, ocrEntry.avgMs, 1e-6)
        assertEquals(80.0, ocrEntry.maxMs, 1e-6)

        val fallbackEntry = snap.opTimings.first { it.cat == "other" && it.tag == "other" }
        assertEquals(1L, fallbackEntry.count)
        assertEquals(25.0, fallbackEntry.totalMs, 1e-6)

        val safe = agg.toSafeTelemetrySummary()
        assertNotNull(safe)
        assertEquals(620.0, safe!!.elapsedMs, 1e-6)
        assertEquals(3, safe.rounds)
        assertTrue(safe.topOps.all { it.cat in OP_TIMING_ALLOWED_CATEGORIES })
        // 含空格的多行 tag 在外发投影被白名单降级为 "other"，合规 tag 完整保留
        assertEquals("other", safe.topOps[0].tag)
        assertEquals("act_Mail_ClickClaim", safe.topOps[1].tag)
        assertEquals("reco_Mail_ClaimAll", safe.topOps[2].tag)

        // 桶数上限防高基数 OOM（默认 128）
        val boundedAgg = OpTimingAggregator()
        for (i in 1..200) {
            boundedAgg.recordOpSample("ocr", "reco_node_$i", 5.0)
        }
        assertEquals(OpTimingAggregator.DEFAULT_MAX_OP_BUCKETS, boundedAgg.snapshot().opTimings.size)
        // 已存在桶仍可正常累加
        boundedAgg.recordOpSample("ocr", "reco_node_1", 15.0)
        val firstBucket = boundedAgg.snapshot().opTimings.first { it.tag == "reco_node_1" }
        assertEquals(2L, firstBucket.count)
        assertEquals(20.0, firstBucket.totalMs, 1e-6)
    }

    @Test
    fun agentTaskTimingAndRoundMetricsTakePrecedenceOverNativeSamplesWithoutDoubleCounting() {
        val agg = OpTimingAggregator()

        // 1. 模拟传统 C++ 任务启动前期收到若干原生入口节点回调
        agg.recordOpSample("phone_menu", "reco_OpenPhone", 90.0)
        agg.recordOpSample("touch", "act_ClickEntry", 35.0)
        agg.recordNativePipelineElapsed(elapsedMs = 300.0, roundDelta = 2)
        assertEquals(300.0, agg.snapshot().elapsedMs, 1e-6)
        assertEquals(2, agg.snapshot().opTimings.size)

        // 2. C++ 任务发出权威 task_timing 后，原生样本立即让位，绝不双计
        agg.recordTaskTiming(
            TaskTimingSummary(
                task = "PetitCoastalFishing",
                action = "PetitFishLoop",
                domain = "fishing",
                rounds = 5,
                elapsedMs = 1500.0,
                ops = listOf(
                    OpTimingEntry(
                        cat = "capture",
                        tag = "frame",
                        count = 20L,
                        totalMs = 400.0,
                        exclMs = 400.0,
                        avgMs = 20.0,
                        maxMs = 35.0,
                    ),
                ),
            ),
        )

        // 3. 尾声再涌入原生回调也必须被忽略
        agg.recordOpSample("ocr", "reco_TrailingNode", 500.0)
        agg.recordNativePipelineElapsed(elapsedMs = 800.0, roundDelta = 4)

        val snap = agg.snapshot()
        assertEquals(1500.0, snap.elapsedMs, 1e-6)
        assertEquals(5, snap.totalRounds)
        assertEquals(listOf("frame"), snap.opTimings.map { it.tag })
        assertEquals(listOf("frame"), agg.topBottlenecks(3).map { it.tag })

        val safe = agg.toSafeTelemetrySummary()!!
        assertEquals(1500.0, safe.elapsedMs, 1e-6)
        assertEquals(5, safe.rounds)
        assertEquals(listOf("frame"), safe.topOps.map { it.tag })

        // 4. 仅收到 round_metrics 时也不应被启动前期原生样本遮蔽
        val roundAgg = OpTimingAggregator()
        roundAgg.recordOpSample("ocr", "reco_ShellEntry", 200.0)
        roundAgg.recordNativePipelineElapsed(200.0, 1)
        roundAgg.recordRound(
            RoundTimingSnapshot(
                task = "PetitCoastalFishing",
                domain = "fishing",
                roundIndex = 1,
                roundMs = 600.0,
                slowRound = false,
                ops = listOf(OpTimingEntry(cat = "inference", tag = "fish_det", count = 2, totalMs = 90.0, exclMs = 90.0)),
            ),
        )
        roundAgg.recordOpSample("ocr", "reco_AfterRound", 999.0)
        assertTrue(roundAgg.snapshot().opTimings.isEmpty())
        assertEquals(1, roundAgg.snapshot().totalRounds)
        assertEquals(listOf("fish_det"), roundAgg.topBottlenecks(3).map { it.tag })

        // 5. resetForTask 切换至下一个纯原生任务后恢复采集能力
        agg.resetForTask()
        agg.recordOpSample("guard_overlay", "reco_Guard_DismissReward", 45.0)
        agg.recordNativePipelineElapsed(60.0, 1)
        val nextSnap = agg.snapshot()
        assertTrue(nextSnap.hasAnyTiming)
        assertEquals(60.0, nextSnap.elapsedMs, 1e-6)
        assertEquals(1, nextSnap.totalRounds)
        assertEquals(listOf("reco_Guard_DismissReward"), nextSnap.opTimings.map { it.tag })
    }
}
