package com.aliothmoon.maafw.customseq

import kotlinx.serialization.json.Json
import kotlinx.serialization.json.boolean
import kotlinx.serialization.json.int
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertNull
import org.junit.Assert.assertTrue
import org.junit.Test

class CustomSequenceDryRunBridgeTest {

    private fun sampleDoc(): CustomSequenceDocument = CustomSequenceDocument(
        schemaVersion = CustomSequenceLimits.SCHEMA_VERSION,
        name = "test",
        steps = listOf(
            CustomSequenceStep.Move("s1", CommonMoveDirection.FORWARD, 500),
            CustomSequenceStep.Tap("s2", 0.5, 0.5),
            CustomSequenceStep.OcrTap("s3", text = "领取"),
        ),
    )

    @Test
    fun `display zero is rejected without building live payload`() {
        val result = CustomSequenceDryRunBridge.buildSingleStepRequest(
            document = sampleDoc(),
            stepIndex = 1,
            displayId = 0,
            forceDryRun = false,
        )
        assertTrue(result is SingleStepTestBuildResult.RejectedDisplayZero)
        val rejected = result as SingleStepTestBuildResult.RejectedDisplayZero
        assertEquals(1, rejected.stepIndex)
        assertEquals("s2", rejected.stepId)
    }

    @Test
    fun `null displayId downgrades to zero-touch dry_run preview`() {
        val result = CustomSequenceDryRunBridge.buildSingleStepRequest(
            document = sampleDoc(),
            stepIndex = 2,
            displayId = null,
            forceDryRun = false,
        )
        assertTrue(result is SingleStepTestBuildResult.Ready)
        val ready = result as SingleStepTestBuildResult.Ready
        assertEquals(SingleStepTestMode.DRY_RUN_PREVIEW, ready.mode)
        assertNull(ready.displayId)
        assertEquals("PetitCustomSequence", ready.actionName)

        val json = Json.parseToJsonElement(ready.payloadJson).jsonObject
        assertTrue(json["dry_run"]!!.jsonPrimitive.boolean)
        assertFalse(json["require_virtual_display"]!!.jsonPrimitive.boolean)
        assertEquals(2, json["single_step_index"]!!.jsonPrimitive.int)
        assertFalse(json.containsKey("display_id"))
        assertTrue(json["steps_json"]!!.jsonPrimitive.content.contains("\"ocr_tap\""))
    }

    @Test
    fun `virtual display id produces live single step payload with guard enabled`() {
        val result = CustomSequenceDryRunBridge.buildSingleStepRequest(
            document = sampleDoc(),
            stepIndex = 0,
            displayId = 2,
            forceDryRun = false,
        )
        assertTrue(result is SingleStepTestBuildResult.Ready)
        val ready = result as SingleStepTestBuildResult.Ready
        assertEquals(SingleStepTestMode.LIVE_VIRTUAL_DISPLAY, ready.mode)
        assertEquals(2, ready.displayId)

        val json = Json.parseToJsonElement(ready.payloadJson).jsonObject
        assertFalse(json["dry_run"]!!.jsonPrimitive.boolean)
        assertTrue(json["require_virtual_display"]!!.jsonPrimitive.boolean)
        assertEquals(2, json["display_id"]!!.jsonPrimitive.int)
        assertEquals(0, json["single_step_index"]!!.jsonPrimitive.int)
    }

    @Test
    fun `forceDryRun keeps dry_run true even on virtual display`() {
        val result = CustomSequenceDryRunBridge.buildSingleStepRequest(
            document = sampleDoc(),
            stepIndex = 1,
            displayId = 3,
            forceDryRun = true,
        )
        assertTrue(result is SingleStepTestBuildResult.Ready)
        val ready = result as SingleStepTestBuildResult.Ready
        assertEquals(SingleStepTestMode.DRY_RUN_PREVIEW, ready.mode)
        assertTrue(Json.parseToJsonElement(ready.payloadJson).jsonObject["dry_run"]!!.jsonPrimitive.boolean)
    }

    @Test
    fun `invalid step or index is rejected`() {
        val badIndex = CustomSequenceDryRunBridge.buildSingleStepRequest(
            document = sampleDoc(),
            stepIndex = 99,
            displayId = 2,
        )
        assertTrue(badIndex is SingleStepTestBuildResult.Invalid)

        val invalidDoc = CustomSequenceDocument(
            steps = listOf(CustomSequenceStep.OcrTap("s1", text = "   ")),
        )
        val badDoc = CustomSequenceDryRunBridge.buildSingleStepRequest(
            document = invalidDoc,
            stepIndex = 0,
            displayId = 2,
        )
        assertTrue(badDoc is SingleStepTestBuildResult.Invalid)
    }
}
