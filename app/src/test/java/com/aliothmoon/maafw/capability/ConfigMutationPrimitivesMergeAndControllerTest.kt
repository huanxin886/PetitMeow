package com.aliothmoon.maafw.capability

import com.aliothmoon.maafw.domain.ConfiguredTask
import com.aliothmoon.maafw.domain.InputFieldDefinition
import com.aliothmoon.maafw.domain.OptionCaseDefinition
import com.aliothmoon.maafw.domain.OptionDefinition
import com.aliothmoon.maafw.domain.OptionValue
import com.aliothmoon.maafw.domain.PipelineType
import com.aliothmoon.maafw.domain.RunConfiguration
import com.aliothmoon.maafw.domain.RunConfigurationId
import com.aliothmoon.maafw.domain.SECRET_MASK
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.jsonObject
import kotlinx.serialization.json.jsonPrimitive
import kotlinx.serialization.json.put
import org.junit.Assert.assertEquals
import org.junit.Assert.assertFalse
import org.junit.Assert.assertThrows
import org.junit.Assert.assertTrue
import org.junit.Test

class ConfigMutationPrimitivesMergeAndControllerTest {

    private val multiFieldInputOpt = OptionDefinition.Input(
        name = "notify_config",
        label = "Notify Config",
        description = null,
        fields = listOf(
            InputFieldDefinition(
                name = "url",
                pipelineType = PipelineType.StringType,
                default = "https://default.example",
                verify = null,
                patternMessage = null,
                description = null,
                label = "URL",
            ),
            InputFieldDefinition(
                name = "channel",
                pipelineType = PipelineType.StringType,
                default = "general",
                verify = null,
                patternMessage = null,
                description = null,
                label = "Channel",
            ),
            InputFieldDefinition(
                name = "token",
                pipelineType = PipelineType.StringType,
                default = "",
                verify = null,
                patternMessage = null,
                description = null,
                label = "Token",
                password = true,
            ),
        ),
        pipelineOverride = JsonObject(emptyMap()),
    )

    private val selectOpt = OptionDefinition.Select(
        name = "mode",
        label = "Mode",
        description = null,
        cases = listOf(
            OptionCaseDefinition(
                name = "fast",
                label = "Fast",
                description = null,
                pipelineOverride = JsonObject(emptyMap()),
                childOptionNames = emptyList(),
            ),
            OptionCaseDefinition(
                name = "safe",
                label = "Safe",
                description = null,
                pipelineOverride = JsonObject(emptyMap()),
                childOptionNames = emptyList(),
            ),
        ),
        defaultCase = "fast",
    )

    @Test
    fun `isEnabledForController respects per-controller map and falls back to enabled`() {
        val task = ConfiguredTask(
            taskName = "Daily",
            enabled = true,
            enabledByController = mapOf("AdbCtrl" to false, "OtherCtrl" to true),
        )
        assertFalse(task.isEnabledForController("AdbCtrl"))
        assertTrue(task.isEnabledForController("OtherCtrl"))
        assertTrue(task.isEnabledForController("UnknownCtrl"))
        assertTrue(task.isEnabledForController(null))
        assertTrue(task.isEnabledForController("  "))
    }

    @Test
    fun `applyEnableOnPage updates both enabled and enabledByController when controllerName provided`() {
        val page = RunConfiguration(
            id = RunConfigurationId("p1"),
            name = "Main",
            tasks = listOf(ConfiguredTask(taskName = "Daily", enabled = true, instanceId = "t1")),
        )
        val (updated, tid) = applyEnableOnPage(page, "Daily", false, "t1", controllerName = "AdbCtrl")
        assertEquals("t1", tid)
        val task = updated.tasks.single()
        assertFalse(task.enabled)
        assertEquals(mapOf("AdbCtrl" to false), task.enabledByController)
        assertFalse(task.isEnabledForController("AdbCtrl"))
    }

    @Test
    fun `merge true preserves omitted sibling fields and allows explicit empty clearing`() {
        val existing = OptionValue.Inputs(
            values = mapOf(
                "url" to "https://custom.example",
                "channel" to "alerts",
                "token" to "s3cr3t",
            ),
            secretFields = setOf("token"),
        )
        val raw = buildJsonObject { put("channel", "") }
        val (validated, echo) = parseAndValidateOptionValue(
            opt = multiFieldInputOpt,
            raw = raw,
            existing = existing,
            merge = true,
        )
        val inputs = validated as OptionValue.Inputs
        assertEquals("https://custom.example", inputs.values["url"])
        assertEquals("", inputs.values["channel"])
        assertEquals("s3cr3t", inputs.values["token"])
        assertEquals(SECRET_MASK, echo.jsonObject["token"]?.jsonPrimitive?.content)
    }

    @Test
    fun `merge false replaces omitted non-password sibling fields with defaults while preserving password`() {
        val existing = OptionValue.Inputs(
            values = mapOf(
                "url" to "https://custom.example",
                "channel" to "alerts",
                "token" to "s3cr3t",
            ),
            secretFields = setOf("token"),
        )
        val raw = buildJsonObject { put("channel", "ops") }
        val (validated, _) = parseAndValidateOptionValue(
            opt = multiFieldInputOpt,
            raw = raw,
            existing = existing,
            merge = false,
        )
        val inputs = validated as OptionValue.Inputs
        assertEquals("https://default.example", inputs.values["url"])
        assertEquals("ops", inputs.values["channel"])
        assertEquals("s3cr3t", inputs.values["token"])
    }

    @Test
    fun `merge true rejects non-input options and empty objects`() {
        assertThrows(IllegalArgumentException::class.java) {
            parseAndValidateOptionValue(selectOpt, JsonPrimitive("safe"), existing = null, merge = true)
        }
        assertThrows(IllegalArgumentException::class.java) {
            parseAndValidateOptionValue(multiFieldInputOpt, buildJsonObject {}, existing = null, merge = true)
        }
    }

    @Test
    fun `password fields cannot be written via MCP`() {
        val raw = buildJsonObject { put("token", "new-secret") }
        assertThrows(IllegalArgumentException::class.java) {
            parseAndValidateOptionValue(multiFieldInputOpt, raw, existing = null, merge = true)
        }
        assertThrows(IllegalArgumentException::class.java) {
            parseAndValidateOptionValue(multiFieldInputOpt, raw, existing = null, merge = false)
        }
    }
}
