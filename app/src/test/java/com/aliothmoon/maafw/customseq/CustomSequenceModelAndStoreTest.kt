package com.aliothmoon.maafw.customseq

import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNotNull
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Rule
import org.junit.Test
import org.junit.rules.TemporaryFolder

class CustomSequenceModelAndStoreTest {

    @get:Rule
    val tempFolder = TemporaryFolder()

    @Test
    fun `movement steps codec matches upstream 744 parsing and summary`() {
        val raw = """[["forward","1.25"],["off","bad"],["wait","0.5"],["right",1,true]]"""
        val summary = MovementStepsCodec.summarize(raw)
        assertNotNull(summary)
        assertEquals(4, summary!!.stepCount)
        assertEquals(3, summary.activeStepCount)
        assertEquals(2750L, summary.totalDurationMs)
        assertEquals(2.75, summary.totalSecondsRounded, 1e-6)

        val parsed = MovementStepsCodec.parse(raw) as MovementStepsParseResult.Success
        assertEquals(3, parsed.steps.size)
        assertEquals(CommonMoveDirection.FORWARD, parsed.steps[0].direction)
        assertEquals(1250, parsed.steps[0].durationMs)
        assertEquals(CommonMoveDirection.WAIT, parsed.steps[1].direction)
        assertEquals(500, parsed.steps[1].durationMs)
        assertEquals(CommonMoveDirection.RIGHT, parsed.steps[2].direction)
        assertTrue(parsed.steps[2].sprint)

        assertEquals(
            """[["forward","1.25"],["wait","0.5"],["right","1",true]]""",
            MovementStepsCodec.serializeTupleJson(parsed.steps),
        )
    }

    @Test
    fun `movement steps codec rejects malformed inputs`() {
        val invalid = listOf(
            "invalid",
            "{",
            """[["forward","0"]]""",
            """[["forward","0.001"]]""",
            """[["forward","30.01"]]""",
            """[["Esc","1"]]""",
            """[["forward",true]]""",
            """[["wait",-1]]""",
        )
        for (raw in invalid) {
            assertNull("Expected null summary for $raw", MovementStepsCodec.summarize(raw))
            assertTrue(MovementStepsCodec.parse(raw) is MovementStepsParseResult.Failure)
        }
    }

    @Test
    fun `sequence codec roundtrips all four step types and validates strictly`() {
        val doc = CustomSequenceDocument(
            schemaVersion = 1,
            id = "counter_claim",
            name = "Walk and Claim",
            steps = listOf(
                CustomSequenceStep.Move("s1", CommonMoveDirection.FORWARD, 2000),
                CustomSequenceStep.Move("s2", CommonMoveDirection.LEFT, 800),
                CustomSequenceStep.Wait("s3", 500),
                CustomSequenceStep.Tap("s4", 0.75, 0.60, "Confirm"),
                CustomSequenceStep.OcrTap(
                    id = "s5",
                    text = "Claim",
                    matchMode = OcrMatchMode.EXACT,
                    roi = NormalizedRoi(0.5, 0.3, 0.5, 0.7),
                    timeoutMs = 3000,
                    onMiss = StepMissPolicy.STOP,
                ),
            ),
        )

        val encoded = CustomSequenceCodec.encode(doc)
        val decoded = CustomSequenceCodec.decode(encoded).getOrThrow()
        assertEquals(doc.name, decoded.name)
        assertEquals(doc.steps, decoded.steps)
        assertFalse(decoded.isPureMovement)
    }

    @Test
    fun `validator rejects invalid sequence as a whole`() {
        val badDocs = listOf(
            CustomSequenceDocument(schemaVersion = 2),
            CustomSequenceDocument(
                steps = listOf(
                    CustomSequenceStep.Move("dup", CommonMoveDirection.FORWARD, 1000),
                    CustomSequenceStep.Wait("dup", 500),
                ),
            ),
            CustomSequenceDocument(
                steps = listOf(CustomSequenceStep.Tap("t1", 1.2, 0.5)),
            ),
            CustomSequenceDocument(
                steps = listOf(CustomSequenceStep.OcrTap("o1", "   ")),
            ),
            CustomSequenceDocument(
                steps = listOf(
                    CustomSequenceStep.OcrTap("o2", "Claim", roi = NormalizedRoi(0.8, 0.8, 0.5, 0.5)),
                ),
            ),
        )
        for (bad in badDocs) {
            assertFalse(CustomSequenceValidator.validate(bad).isValid)
        }
    }

    @Test
    fun `store isolates configs and task instances without cross-contamination`() {
        val store = CustomSequenceStore(tempFolder.newFolder("custom_seq"), clockMs = { 1700000000000L })
        val docA = CustomSequenceDocument(
            name = "Profile A",
            steps = listOf(CustomSequenceStep.Move("s1", CommonMoveDirection.FORWARD, 1500)),
        )
        val docB = CustomSequenceDocument(
            name = "Profile B",
            steps = listOf(CustomSequenceStep.Move("s1", CommonMoveDirection.RIGHT, 800)),
        )

        assertTrue(store.saveForInstance("cfg_1", "inst_1", docA).isSuccess)
        assertTrue(store.saveForInstance("cfg_2", "inst_1", docB).isSuccess)

        val loadedA = store.loadForInstance("cfg_1", "inst_1").getOrThrow()
        val loadedB = store.loadForInstance("cfg_2", "inst_1").getOrThrow()
        assertEquals(docA.steps, loadedA?.steps)
        assertEquals(docB.steps, loadedB?.steps)

        // 非法序列整组拒绝，不覆盖已有文件
        val bad = CustomSequenceDocument(steps = listOf(CustomSequenceStep.Tap("bad", -0.1, 0.5)))
        assertTrue(store.saveForInstance("cfg_1", "inst_1", bad).isFailure)
        assertEquals(docA.steps, store.loadForInstance("cfg_1", "inst_1").getOrThrow()?.steps)
    }

    @Test
    fun `content area coord mapper handles letterbox roundtrip and rejects out-of-bounds`() {
        // 20:9 预览框 (2400x1080) 内嵌 16:9 游戏画面 (1920x1080)，左右各 240px 黑边
        val norm = ContentAreaCoordMapper.pixelToNormalized(
            px = 240.0 + 960.0,
            py = 540.0,
            contentLeft = 240.0,
            contentTop = 0.0,
            contentWidth = 1920.0,
            contentHeight = 1080.0,
        )
        assertNotNull(norm)
        val px720 = ContentAreaCoordMapper.normalizedToPixel(norm!!.u, norm.v, 0, 0, 1280, 720)
        assertNotNull(px720)
        assertEquals(640, px720!!.x)
        assertEquals(360, px720.y)

        // 点击黑边区域（x=100 < contentLeft=240）必须返回 null，严禁贴边钳位
        assertNull(
            ContentAreaCoordMapper.pixelToNormalized(100.0, 540.0, 240.0, 0.0, 1920.0, 1080.0),
        )
        assertNull(ContentAreaCoordMapper.normalizedToPixel(1.05, 0.5, 0, 0, 1280, 720))
    }
}
