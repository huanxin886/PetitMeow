package com.aliothmoon.maafw.customseq

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import java.util.Locale
import kotlin.math.abs
import kotlin.math.roundToInt
import kotlin.math.roundToLong

/**
 * 公共定向移动/等待方向枚举（与 C++ movement_steps_common 及上游 #744 510385ee 对齐）。
 */
enum class CommonMoveDirection(val wireName: String) {
    FORWARD("forward"),
    BACKWARD("backward"),
    LEFT("left"),
    RIGHT("right"),
    WAIT("wait"),
    ANGLE("angle"),
    OFF("off");

    companion object {
        fun parse(raw: String): CommonMoveDirection? = when (raw.trim().lowercase(Locale.ROOT)) {
            "forward", "w", "up" -> FORWARD
            "backward", "back", "s", "down" -> BACKWARD
            "left", "a" -> LEFT
            "right", "d" -> RIGHT
            "wait", "pause" -> WAIT
            "angle" -> ANGLE
            "off", "disabled", "none" -> OFF
            else -> null
        }
    }
}

/**
 * 公共移动步骤数据结构，供自定义动作序列与自动复位步骤编辑器共同复用。
 */
data class CommonMovementStep(
    val direction: CommonMoveDirection,
    val durationMs: Int,
    val angleDeg: Double = 0.0,
    val sprint: Boolean = false,
) {
    val durationSeconds: Double get() = durationMs / 1000.0
}

data class MovementStepLimits(
    val minDurationMs: Int = 10,
    val maxDurationMs: Int = 30_000,
    val maxSteps: Int = 128,
    val maxTotalMs: Long = 300_000L,
)

data class MovementStepsSummary(
    val stepCount: Int,
    val activeStepCount: Int,
    val totalDurationMs: Long,
) {
    val totalSecondsRounded: Double
        get() = ((totalDurationMs / 10.0).roundToLong()) / 100.0
}

sealed class MovementStepsParseResult {
    data class Success(val steps: List<CommonMovementStep>) : MovementStepsParseResult()
    data class Failure(val stepIndex: Int?, val message: String) : MovementStepsParseResult()
}

/**
 * 公共移动步骤 JSON 编解码与校验器。
 * 兼容上游 #744 二元组 [["backward","0.7"],["right","1"]] 以及本仓 task_recovery.cpp:2784 的三/四元组与对象格式。
 */
object MovementStepsCodec {
    private val strictJson = AppJson.Strict
    private val strictDecimalRegex = Regex("^\\d+(?:\\.\\d{1,2})?$")

    fun parse(
        raw: String,
        limits: MovementStepLimits = MovementStepLimits(),
        keepOffSteps: Boolean = false,
    ): MovementStepsParseResult {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) {
            return MovementStepsParseResult.Success(emptyList())
        }
        val root: JsonElement = try {
            strictJson.parseToJsonElement(trimmed)
        } catch (e: Exception) {
            return MovementStepsParseResult.Failure(null, "Invalid movement steps JSON: ${e.message}")
        }

        val arrayElement: JsonElement = when (root) {
            is JsonArray -> root
            is JsonObject -> {
                val enabled = root["custom_movement"]
                if (enabled != null) {
                    val boolVal = (enabled as? JsonPrimitive)?.takeIf { !it.isString }?.booleanOrNull
                        ?: return MovementStepsParseResult.Failure(null, "custom_movement must be boolean")
                    if (!boolVal) {
                        return MovementStepsParseResult.Success(emptyList())
                    }
                }
                val mv = root["movements"] ?: return MovementStepsParseResult.Success(emptyList())
                if (mv is JsonPrimitive && mv.isString) {
                    try {
                        strictJson.parseToJsonElement(mv.content)
                    } catch (e: Exception) {
                        return MovementStepsParseResult.Failure(null, "movements string must be JSON array")
                    }
                } else {
                    mv
                }
            }
            else -> return MovementStepsParseResult.Failure(null, "Movement steps must be a JSON array")
        }

        val arr = arrayElement as? JsonArray
            ?: return MovementStepsParseResult.Failure(null, "Movement steps must be a JSON array")
        if (arr.size > limits.maxSteps) {
            return MovementStepsParseResult.Failure(null, "Step count exceeds limit ${limits.maxSteps}")
        }

        val result = ArrayList<CommonMovementStep>(arr.size)
        var totalMs = 0L
        arr.forEachIndexed { index, element ->
            val step = when (element) {
                is JsonArray -> parseTupleStep(element, index, limits)
                is JsonObject -> parseObjectStep(element, index, limits)
                else -> return MovementStepsParseResult.Failure(index, "Step ${index + 1} must be array or object")
            }
            when (step) {
                is SingleStepResult.Error -> return MovementStepsParseResult.Failure(index, step.message)
                is SingleStepResult.Off -> {
                    if (keepOffSteps) {
                        result.add(CommonMovementStep(CommonMoveDirection.OFF, 0))
                    }
                }
                is SingleStepResult.Ok -> {
                    totalMs += step.step.durationMs
                    if (totalMs > limits.maxTotalMs) {
                        return MovementStepsParseResult.Failure(index, "Total duration exceeds ${limits.maxTotalMs}ms")
                    }
                    result.add(step.step)
                }
            }
        }
        return MovementStepsParseResult.Success(result)
    }

    fun summarize(raw: String, limits: MovementStepLimits = MovementStepLimits()): MovementStepsSummary? {
        val parsed = parse(raw, limits, keepOffSteps = true) as? MovementStepsParseResult.Success ?: return null
        val active = parsed.steps.filter { it.direction != CommonMoveDirection.OFF }
        return MovementStepsSummary(
            stepCount = parsed.steps.size,
            activeStepCount = active.size,
            totalDurationMs = active.sumOf { it.durationMs.toLong() },
        )
    }

    fun serializeTupleJson(steps: List<CommonMovementStep>): String {
        val array = buildJsonArray {
            for (step in steps) {
                if (step.direction == CommonMoveDirection.OFF) continue
                add(
                    buildJsonArray {
                        add(JsonPrimitive(step.direction.wireName))
                        add(JsonPrimitive(formatSecondsCompact(step.durationMs)))
                        if (step.direction == CommonMoveDirection.ANGLE) {
                            add(JsonPrimitive(step.angleDeg))
                            if (step.sprint) add(JsonPrimitive(true))
                        } else if (step.sprint && step.direction != CommonMoveDirection.WAIT) {
                            add(JsonPrimitive(true))
                        }
                    },
                )
            }
        }
        return array.toString()
    }

    fun formatSecondsCompact(durationMs: Int): String {
        if (durationMs % 1000 == 0) {
            return (durationMs / 1000).toString()
        }
        val whole = durationMs / 1000
        val centis = ((durationMs % 1000) / 10.0).roundToInt()
        return if (centis % 10 == 0) {
            "$whole.${centis / 10}"
        } else {
            String.format(Locale.ROOT, "%d.%02d", whole, centis)
        }
    }

    fun parseSecondsStringToMs(
        raw: String,
        limits: MovementStepLimits = MovementStepLimits(),
    ): Int? {
        val trimmed = raw.trim()
        if (!strictDecimalRegex.matches(trimmed)) return null
        val sec = trimmed.toDoubleOrNull() ?: return null
        return validateSecondsToMs(sec, limits)
    }

    private sealed class SingleStepResult {
        data class Ok(val step: CommonMovementStep) : SingleStepResult()
        data object Off : SingleStepResult()
        data class Error(val message: String) : SingleStepResult()
    }

    private fun parseTupleStep(
        tuple: JsonArray,
        index: Int,
        limits: MovementStepLimits,
    ): SingleStepResult {
        if (tuple.size < 2 || tuple.size > 4) {
            return SingleStepResult.Error("Step ${index + 1} tuple size must be 2..4")
        }
        val dirPrim = tuple[0] as? JsonPrimitive
        val dirStr = dirPrim?.takeIf { it.isString }?.contentOrNull
            ?: return SingleStepResult.Error("Step ${index + 1} direction must be string")
        val direction = CommonMoveDirection.parse(dirStr)
            ?: return SingleStepResult.Error("Step ${index + 1} has invalid direction: $dirStr")
        if (direction == CommonMoveDirection.OFF) {
            return SingleStepResult.Off
        }
        val durationMs = parseStrictSecondsElement(tuple[1], limits)
            ?: return SingleStepResult.Error("Step ${index + 1} has invalid duration")

        var angleDeg = 0.0
        var sprint = false
        if (direction == CommonMoveDirection.ANGLE) {
            if (tuple.size < 3) {
                return SingleStepResult.Error("Step ${index + 1} missing angle_deg")
            }
            angleDeg = parseStrictAngleElement(tuple[2])
                ?: return SingleStepResult.Error("Step ${index + 1} has invalid angle_deg")
            if (tuple.size >= 4) {
                sprint = parseStrictBoolean(tuple[3])
                    ?: return SingleStepResult.Error("Step ${index + 1} sprint must be boolean")
            }
        } else if (tuple.size >= 3) {
            val s = parseStrictBoolean(tuple[2])
                ?: return SingleStepResult.Error("Step ${index + 1} sprint must be boolean")
            sprint = (direction != CommonMoveDirection.WAIT) && s
        }
        return SingleStepResult.Ok(CommonMovementStep(direction, durationMs, angleDeg, sprint))
    }

    private fun parseObjectStep(
        obj: JsonObject,
        index: Int,
        limits: MovementStepLimits,
    ): SingleStepResult {
        val dirEl = obj["direction"] ?: obj["dir"]
        val dirStr = (dirEl as? JsonPrimitive)?.takeIf { it.isString }?.contentOrNull
            ?: return SingleStepResult.Error("Step ${index + 1} missing direction")
        val direction = CommonMoveDirection.parse(dirStr)
            ?: return SingleStepResult.Error("Step ${index + 1} has invalid direction: $dirStr")
        if (direction == CommonMoveDirection.OFF) {
            return SingleStepResult.Off
        }
        val durationMs = when {
            obj["durationMs"] != null -> parseStrictMsElement(obj["durationMs"]!!, limits)
            obj["duration_s"] != null -> parseStrictSecondsElement(obj["duration_s"]!!, limits)
            else -> null
        } ?: return SingleStepResult.Error("Step ${index + 1} has invalid duration")

        var angleDeg = 0.0
        if (direction == CommonMoveDirection.ANGLE) {
            val aEl = obj["angle_deg"]
                ?: return SingleStepResult.Error("Step ${index + 1} missing angle_deg")
            angleDeg = parseStrictAngleElement(aEl)
                ?: return SingleStepResult.Error("Step ${index + 1} has invalid angle_deg")
        }
        var sprint = false
        val sprintEl = obj["sprint"]
        if (sprintEl != null) {
            val s = parseStrictBoolean(sprintEl)
                ?: return SingleStepResult.Error("Step ${index + 1} sprint must be boolean")
            sprint = (direction != CommonMoveDirection.WAIT) && s
        }
        return SingleStepResult.Ok(CommonMovementStep(direction, durationMs, angleDeg, sprint))
    }

    private fun parseStrictSecondsElement(el: JsonElement, limits: MovementStepLimits): Int? {
        val prim = el as? JsonPrimitive ?: return null
        if (prim.isString) {
            return parseSecondsStringToMs(prim.content, limits)
        }
        if (prim.booleanOrNull != null) return null
        val sec = prim.doubleOrNull ?: return null
        return validateSecondsToMs(sec, limits)
    }

    private fun parseStrictMsElement(el: JsonElement, limits: MovementStepLimits): Int? {
        val prim = el as? JsonPrimitive ?: return null
        if (prim.isString || prim.booleanOrNull != null) return null
        val d = prim.doubleOrNull ?: return null
        if (!d.isFinite()) return null
        val rounded = d.roundToInt()
        if (abs(d - rounded) > 1e-6) return null
        if (rounded < limits.minDurationMs || rounded > limits.maxDurationMs) return null
        return rounded
    }

    private fun validateSecondsToMs(sec: Double, limits: MovementStepLimits): Int? {
        if (!sec.isFinite() || sec <= 0.0) return null
        val scaled = sec * 100.0
        val rounded = scaled.roundToLong()
        if (abs(scaled - rounded) > 1e-6) return null
        val ms = rounded * 10L
        if (ms < limits.minDurationMs || ms > limits.maxDurationMs) return null
        return ms.toInt()
    }

    private fun parseStrictAngleElement(el: JsonElement): Double? {
        val prim = el as? JsonPrimitive ?: return null
        if (!prim.isString && prim.booleanOrNull != null) return null
        val deg = if (prim.isString) prim.content.trim().toDoubleOrNull() else prim.doubleOrNull
        if (deg == null || !deg.isFinite() || deg < -360.0 || deg > 360.0) return null
        return deg
    }

    private fun parseStrictBoolean(el: JsonElement): Boolean? {
        val prim = el as? JsonPrimitive ?: return null
        if (prim.isString) return null
        return prim.booleanOrNull
    }
}
