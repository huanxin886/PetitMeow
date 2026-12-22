package com.aliothmoon.maafw.customseq

import io.github.huanxin886.petitmeow.core.json.AppJson
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive
import kotlinx.serialization.json.booleanOrNull
import kotlinx.serialization.json.buildJsonArray
import kotlinx.serialization.json.buildJsonObject
import kotlinx.serialization.json.contentOrNull
import kotlinx.serialization.json.doubleOrNull
import kotlinx.serialization.json.intOrNull
import kotlinx.serialization.json.longOrNull
import kotlinx.serialization.json.put
import java.util.Locale
import kotlin.math.roundToInt

/**
 * 自定义动作序列核心常量与安全上限（对齐 CUSTOM_ACTIONS.md 与上游 #744）。
 */
object CustomSequenceLimits {
    const val SCHEMA_VERSION = 1
    const val MIN_MOVE_DURATION_MS = 10
    const val MAX_MOVE_DURATION_MS = 30_000
    const val DEFAULT_MOVE_DURATION_MS = 1000
    const val MIN_WAIT_DURATION_MS = 10
    const val MAX_WAIT_DURATION_MS = 30_000
    const val DEFAULT_WAIT_DURATION_MS = 500
    const val MIN_OCR_TIMEOUT_MS = 300
    const val MAX_OCR_TIMEOUT_MS = 30_000
    const val DEFAULT_OCR_TIMEOUT_MS = 3000
    const val DEFAULT_OCR_MIN_CONFIDENCE = 0.60
    const val MAX_STEPS = 64
    const val MAX_TOTAL_DURATION_MS = 300_000L
    const val MAX_NAME_LENGTH = 64
    const val MAX_OCR_TEXT_LENGTH = 64
}

/** 相对于游戏有效内容区的归一化矩形 [left, top, width, height]，范围 [0, 1]。 */
data class NormalizedRoi(
    val left: Double,
    val top: Double,
    val width: Double,
    val height: Double,
) {
    fun isValid(): Boolean {
        if (!left.isFinite() || !top.isFinite() || !width.isFinite() || !height.isFinite()) return false
        if (left < 0.0 || top < 0.0 || width <= 0.0 || height <= 0.0) return false
        return (left + width) <= 1.0 + 1e-6 && (top + height) <= 1.0 + 1e-6
    }
}

enum class OcrMatchMode(val wireName: String) {
    EXACT("exact"),
    CONTAINS("contains");

    companion object {
        fun parse(raw: String): OcrMatchMode? = when (raw.trim().lowercase(Locale.ROOT)) {
            "exact" -> EXACT
            "contains" -> CONTAINS
            else -> null
        }
    }
}

enum class StepMissPolicy(val wireName: String) {
    STOP("stop"),
    SKIP("skip");

    companion object {
        fun parse(raw: String): StepMissPolicy? = when (raw.trim().lowercase(Locale.ROOT)) {
            "stop" -> STOP
            "skip" -> SKIP
            else -> null
        }
    }
}

/**
 * 自定义动作单步定义：支持定向移动、等待、固定坐标点击（含截图选点）与 OCR 找字点击。
 */
sealed class CustomSequenceStep {
    abstract val id: String

    data class Move(
        override val id: String,
        val direction: CommonMoveDirection = CommonMoveDirection.FORWARD,
        val durationMs: Int = CustomSequenceLimits.DEFAULT_MOVE_DURATION_MS,
        val sprint: Boolean = false,
    ) : CustomSequenceStep()

    data class Wait(
        override val id: String,
        val durationMs: Int = CustomSequenceLimits.DEFAULT_WAIT_DURATION_MS,
    ) : CustomSequenceStep()

    data class Tap(
        override val id: String,
        val u: Double = 0.5,
        val v: Double = 0.5,
        val label: String = "",
    ) : CustomSequenceStep()

    data class OcrTap(
        override val id: String,
        val text: String = "",
        val matchMode: OcrMatchMode = OcrMatchMode.EXACT,
        val roi: NormalizedRoi? = null,
        val timeoutMs: Int = CustomSequenceLimits.DEFAULT_OCR_TIMEOUT_MS,
        val onMiss: StepMissPolicy = StepMissPolicy.STOP,
        val minConfidence: Double = CustomSequenceLimits.DEFAULT_OCR_MIN_CONFIDENCE,
    ) : CustomSequenceStep()
}

data class CustomSequenceDocument(
    val schemaVersion: Int = CustomSequenceLimits.SCHEMA_VERSION,
    val id: String = "default",
    val name: String = "",
    val steps: List<CustomSequenceStep> = emptyList(),
    val updatedAtMs: Long = 0L,
) {
    /** 是否为纯移动/等待序列（可直接对应上游 #744 自定义移动场景）。 */
    val isPureMovement: Boolean
        get() = steps.all { it is CustomSequenceStep.Move || it is CustomSequenceStep.Wait }

    /** 估算总时长（毫秒）：移动与等待计实际时长，OCR 计超时上限。 */
    val maxEstimatedDurationMs: Long
        get() = steps.sumOf { step ->
            when (step) {
                is CustomSequenceStep.Move -> step.durationMs.toLong()
                is CustomSequenceStep.Wait -> step.durationMs.toLong()
                is CustomSequenceStep.Tap -> 150L
                is CustomSequenceStep.OcrTap -> step.timeoutMs.toLong()
            }
        }
}

data class CustomSequenceValidationIssue(
    val stepIndex: Int?,
    val stepId: String?,
    val code: String,
    val message: String,
)

data class CustomSequenceValidationResult(
    val issues: List<CustomSequenceValidationIssue>,
) {
    val isValid: Boolean get() = issues.isEmpty()
}

object CustomSequenceValidator {
    private val allowedMoveDirections = setOf(
        CommonMoveDirection.FORWARD,
        CommonMoveDirection.BACKWARD,
        CommonMoveDirection.LEFT,
        CommonMoveDirection.RIGHT,
    )

    fun validate(doc: CustomSequenceDocument): CustomSequenceValidationResult {
        val issues = mutableListOf<CustomSequenceValidationIssue>()
        if (doc.schemaVersion != CustomSequenceLimits.SCHEMA_VERSION) {
            issues += CustomSequenceValidationIssue(
                null,
                null,
                "UNSUPPORTED_SCHEMA",
                "Unsupported schemaVersion=${doc.schemaVersion}, expected ${CustomSequenceLimits.SCHEMA_VERSION}",
            )
        }
        if (doc.name.length > CustomSequenceLimits.MAX_NAME_LENGTH) {
            issues += CustomSequenceValidationIssue(
                null,
                null,
                "NAME_TOO_LONG",
                "Sequence name exceeds ${CustomSequenceLimits.MAX_NAME_LENGTH} characters",
            )
        }
        if (doc.steps.size > CustomSequenceLimits.MAX_STEPS) {
            issues += CustomSequenceValidationIssue(
                null,
                null,
                "TOO_MANY_STEPS",
                "Step count ${doc.steps.size} exceeds max ${CustomSequenceLimits.MAX_STEPS}",
            )
        }

        val seenIds = HashSet<String>(doc.steps.size)
        var totalMs = 0L
        doc.steps.forEachIndexed { index, step ->
            if (step.id.isBlank()) {
                issues += CustomSequenceValidationIssue(index, step.id, "BLANK_STEP_ID", "Step ${index + 1} id is blank")
            } else if (!seenIds.add(step.id)) {
                issues += CustomSequenceValidationIssue(index, step.id, "DUPLICATE_STEP_ID", "Duplicate step id: ${step.id}")
            }

            when (step) {
                is CustomSequenceStep.Move -> {
                    if (step.direction !in allowedMoveDirections) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "INVALID_DIRECTION",
                            "Unsupported move direction: ${step.direction.wireName}",
                        )
                    }
                    if (step.durationMs !in CustomSequenceLimits.MIN_MOVE_DURATION_MS..CustomSequenceLimits.MAX_MOVE_DURATION_MS) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "INVALID_DURATION",
                            "Move durationMs=${step.durationMs} out of range",
                        )
                    } else {
                        totalMs += step.durationMs
                    }
                }
                is CustomSequenceStep.Wait -> {
                    if (step.durationMs !in CustomSequenceLimits.MIN_WAIT_DURATION_MS..CustomSequenceLimits.MAX_WAIT_DURATION_MS) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "INVALID_DURATION",
                            "Wait durationMs=${step.durationMs} out of range",
                        )
                    } else {
                        totalMs += step.durationMs
                    }
                }
                is CustomSequenceStep.Tap -> {
                    if (!step.u.isFinite() || !step.v.isFinite() ||
                        step.u < 0.0 || step.u > 1.0 || step.v < 0.0 || step.v > 1.0
                    ) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "INVALID_COORD",
                            "Tap normalized coordinates (${step.u}, ${step.v}) out of [0, 1]",
                        )
                    }
                    totalMs += 150L
                }
                is CustomSequenceStep.OcrTap -> {
                    val trimmed = step.text.trim()
                    if (trimmed.isEmpty()) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "EMPTY_OCR_TEXT",
                            "OCR target text cannot be blank",
                        )
                    } else if (trimmed.length > CustomSequenceLimits.MAX_OCR_TEXT_LENGTH) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "OCR_TEXT_TOO_LONG",
                            "OCR target text exceeds ${CustomSequenceLimits.MAX_OCR_TEXT_LENGTH} characters",
                        )
                    }
                    if (step.roi != null && !step.roi.isValid()) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "INVALID_ROI",
                            "OCR ROI must stay within [0, 1] with positive width and height",
                        )
                    }
                    if (step.timeoutMs !in CustomSequenceLimits.MIN_OCR_TIMEOUT_MS..CustomSequenceLimits.MAX_OCR_TIMEOUT_MS) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "INVALID_TIMEOUT",
                            "OCR timeoutMs=${step.timeoutMs} out of range",
                        )
                    } else {
                        totalMs += step.timeoutMs
                    }
                    if (!step.minConfidence.isFinite() || step.minConfidence <= 0.0 || step.minConfidence > 1.0) {
                        issues += CustomSequenceValidationIssue(
                            index,
                            step.id,
                            "INVALID_CONFIDENCE",
                            "OCR minConfidence=${step.minConfidence} must be in (0, 1]",
                        )
                    }
                }
            }
        }

        if (totalMs > CustomSequenceLimits.MAX_TOTAL_DURATION_MS) {
            issues += CustomSequenceValidationIssue(
                null,
                null,
                "TOTAL_DURATION_EXCEEDED",
                "Total duration ${totalMs}ms exceeds limit ${CustomSequenceLimits.MAX_TOTAL_DURATION_MS}ms",
            )
        }
        return CustomSequenceValidationResult(issues)
    }
}

/**
 * 有效内容区像素 <-> 归一化坐标映射工具（对齐 CUSTOM_ACTIONS.md 第 4 节 TAP 契约：拒绝越界，不做静默贴边钳位）。
 */
object ContentAreaCoordMapper {
    data class NormalizedPoint(val u: Double, val v: Double)
    data class PixelPoint(val x: Int, val y: Int)

    fun pixelToNormalized(
        px: Double,
        py: Double,
        contentLeft: Double,
        contentTop: Double,
        contentWidth: Double,
        contentHeight: Double,
    ): NormalizedPoint? {
        if (contentWidth <= 1.0 || contentHeight <= 1.0) return null
        if (!px.isFinite() || !py.isFinite()) return null
        val u = (px - contentLeft) / (contentWidth - 1.0)
        val v = (py - contentTop) / (contentHeight - 1.0)
        if (u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) return null
        return NormalizedPoint(u, v)
    }

    fun normalizedToPixel(
        u: Double,
        v: Double,
        contentLeft: Int,
        contentTop: Int,
        contentWidth: Int,
        contentHeight: Int,
    ): PixelPoint? {
        if (contentWidth <= 1 || contentHeight <= 1) return null
        if (!u.isFinite() || !v.isFinite() || u < 0.0 || u > 1.0 || v < 0.0 || v > 1.0) return null
        val x = contentLeft + (u * (contentWidth - 1)).roundToInt()
        val y = contentTop + (v * (contentHeight - 1)).roundToInt()
        if (x < contentLeft || x >= contentLeft + contentWidth ||
            y < contentTop || y >= contentTop + contentHeight
        ) {
            return null
        }
        return PixelPoint(x, y)
    }
}

/**
 * 自定义动作序列 JSON 编解码器（Schema v1）。
 */
object CustomSequenceCodec {
    private val json = AppJson.Strict

    fun encode(doc: CustomSequenceDocument): String {
        val obj = buildJsonObject {
            put("schemaVersion", doc.schemaVersion)
            if (doc.id.isNotBlank()) put("id", doc.id)
            put("name", doc.name)
            if (doc.updatedAtMs > 0L) put("updatedAtMs", doc.updatedAtMs)
            put(
                "steps",
                buildJsonArray {
                    for (step in doc.steps) {
                        add(encodeStep(step))
                    }
                },
            )
        }
        return obj.toString()
    }

    fun decode(raw: String): Result<CustomSequenceDocument> {
        val trimmed = raw.trim()
        if (trimmed.isEmpty()) {
            return Result.success(CustomSequenceDocument())
        }
        val root = try {
            json.parseToJsonElement(trimmed)
        } catch (e: Exception) {
            return Result.failure(IllegalArgumentException("Invalid custom sequence JSON: ${e.message}", e))
        }

        // 兼容上游 #744 纯移动二元组 JSON 数组直接导入为 Move/Wait 序列。
        if (root is JsonArray) {
            return when (val parsed = MovementStepsCodec.parse(trimmed)) {
                is MovementStepsParseResult.Failure ->
                    Result.failure(IllegalArgumentException(parsed.message))
                is MovementStepsParseResult.Success ->
                    Result.success(fromCommonMovementSteps(parsed.steps))
            }
        }

        val obj = root as? JsonObject
            ?: return Result.failure(IllegalArgumentException("Custom sequence root must be a JSON object"))

        val schemaVersion = (obj["schemaVersion"] as? JsonPrimitive)?.intOrNull
            ?: return Result.failure(IllegalArgumentException("Missing integer schemaVersion"))
        val id = (obj["id"] as? JsonPrimitive)?.contentOrNull ?: "default"
        val name = (obj["name"] as? JsonPrimitive)?.contentOrNull ?: ""
        val updatedAtMs = (obj["updatedAtMs"] as? JsonPrimitive)?.longOrNull ?: 0L
        val stepsArr = obj["steps"] as? JsonArray
            ?: return Result.failure(IllegalArgumentException("Missing steps array"))

        val steps = ArrayList<CustomSequenceStep>(stepsArr.size)
        stepsArr.forEachIndexed { idx, element ->
            val stepObj = element as? JsonObject
                ?: return Result.failure(IllegalArgumentException("Step ${idx + 1} must be an object"))
            val step = decodeStep(stepObj, idx)
                .getOrElse { return Result.failure(it) }
            steps.add(step)
        }

        val doc = CustomSequenceDocument(
            schemaVersion = schemaVersion,
            id = id,
            name = name,
            steps = steps,
            updatedAtMs = updatedAtMs,
        )
        val validation = CustomSequenceValidator.validate(doc)
        if (!validation.isValid) {
            val first = validation.issues.first()
            return Result.failure(IllegalArgumentException("${first.code}: ${first.message}"))
        }
        return Result.success(doc)
    }

    fun fromCommonMovementSteps(
        steps: List<CommonMovementStep>,
        name: String = "",
        id: String = "default",
    ): CustomSequenceDocument {
        val converted = steps.mapIndexedNotNull { idx, s ->
            val sid = "s${idx + 1}"
            when (s.direction) {
                CommonMoveDirection.FORWARD,
                CommonMoveDirection.BACKWARD,
                CommonMoveDirection.LEFT,
                CommonMoveDirection.RIGHT -> CustomSequenceStep.Move(
                    id = sid,
                    direction = s.direction,
                    durationMs = s.durationMs,
                    sprint = s.sprint,
                )
                CommonMoveDirection.WAIT -> CustomSequenceStep.Wait(
                    id = sid,
                    durationMs = s.durationMs,
                )
                CommonMoveDirection.ANGLE,
                CommonMoveDirection.OFF -> null
            }
        }
        return CustomSequenceDocument(
            schemaVersion = CustomSequenceLimits.SCHEMA_VERSION,
            id = id,
            name = name,
            steps = converted,
        )
    }

    fun toCommonMovementSteps(doc: CustomSequenceDocument): List<CommonMovementStep>? {
        if (!doc.isPureMovement) return null
        return doc.steps.map { step ->
            when (step) {
                is CustomSequenceStep.Move -> CommonMovementStep(
                    direction = step.direction,
                    durationMs = step.durationMs,
                    sprint = step.sprint,
                )
                is CustomSequenceStep.Wait -> CommonMovementStep(
                    direction = CommonMoveDirection.WAIT,
                    durationMs = step.durationMs,
                )
                else -> return null
            }
        }
    }

    private fun encodeStep(step: CustomSequenceStep): JsonObject = buildJsonObject {
        put("id", step.id)
        when (step) {
            is CustomSequenceStep.Move -> {
                put("type", "move")
                put("direction", step.direction.wireName)
                put("durationMs", step.durationMs)
                if (step.sprint) put("sprint", true)
            }
            is CustomSequenceStep.Wait -> {
                put("type", "wait")
                put("durationMs", step.durationMs)
            }
            is CustomSequenceStep.Tap -> {
                put("type", "tap")
                put("u", step.u)
                put("v", step.v)
                if (step.label.isNotBlank()) put("label", step.label)
            }
            is CustomSequenceStep.OcrTap -> {
                put("type", "ocr_tap")
                put("text", step.text.trim())
                put("match", step.matchMode.wireName)
                step.roi?.let { r ->
                    put(
                        "roi",
                        buildJsonArray {
                            add(JsonPrimitive(r.left))
                            add(JsonPrimitive(r.top))
                            add(JsonPrimitive(r.width))
                            add(JsonPrimitive(r.height))
                        },
                    )
                }
                put("timeoutMs", step.timeoutMs)
                put("onMiss", step.onMiss.wireName)
                put("minConfidence", step.minConfidence)
            }
        }
    }

    private fun decodeStep(obj: JsonObject, index: Int): Result<CustomSequenceStep> {
        val id = (obj["id"] as? JsonPrimitive)?.contentOrNull?.takeIf { it.isNotBlank() }
            ?: "s${index + 1}"
        val type = (obj["type"] as? JsonPrimitive)?.contentOrNull?.trim()?.lowercase(Locale.ROOT)
            ?: return Result.failure(IllegalArgumentException("Step ${index + 1} missing type"))

        return when (type) {
            "move" -> {
                val dirStr = (obj["direction"] as? JsonPrimitive)?.contentOrNull
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} missing direction"))
                val dir = CommonMoveDirection.parse(dirStr)
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} invalid direction: $dirStr"))
                val durationMs = (obj["durationMs"] as? JsonPrimitive)?.intOrNull
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} missing durationMs"))
                val sprint = (obj["sprint"] as? JsonPrimitive)?.booleanOrNull ?: false
                Result.success(CustomSequenceStep.Move(id, dir, durationMs, sprint))
            }
            "wait" -> {
                val durationMs = (obj["durationMs"] as? JsonPrimitive)?.intOrNull
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} missing durationMs"))
                Result.success(CustomSequenceStep.Wait(id, durationMs))
            }
            "tap" -> {
                val u = (obj["u"] as? JsonPrimitive)?.doubleOrNull
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} missing u"))
                val v = (obj["v"] as? JsonPrimitive)?.doubleOrNull
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} missing v"))
                val label = (obj["label"] as? JsonPrimitive)?.contentOrNull ?: ""
                Result.success(CustomSequenceStep.Tap(id, u, v, label))
            }
            "ocr_tap" -> {
                val text = (obj["text"] as? JsonPrimitive)?.contentOrNull
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} missing text"))
                val matchStr = (obj["match"] as? JsonPrimitive)?.contentOrNull ?: "exact"
                val matchMode = OcrMatchMode.parse(matchStr)
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} invalid match: $matchStr"))
                val roi = obj["roi"]?.let { roiEl ->
                    val arr = roiEl as? JsonArray
                        ?: return Result.failure(IllegalArgumentException("Step ${index + 1} roi must be array"))
                    if (arr.size != 4) {
                        return Result.failure(IllegalArgumentException("Step ${index + 1} roi must have 4 elements"))
                    }
                    val vals = arr.map { (it as? JsonPrimitive)?.doubleOrNull }
                    if (vals.any { it == null }) {
                        return Result.failure(IllegalArgumentException("Step ${index + 1} roi values must be numbers"))
                    }
                    NormalizedRoi(vals[0]!!, vals[1]!!, vals[2]!!, vals[3]!!)
                }
                val timeoutMs = (obj["timeoutMs"] as? JsonPrimitive)?.intOrNull
                    ?: CustomSequenceLimits.DEFAULT_OCR_TIMEOUT_MS
                val onMissStr = (obj["onMiss"] as? JsonPrimitive)?.contentOrNull ?: "stop"
                val onMiss = StepMissPolicy.parse(onMissStr)
                    ?: return Result.failure(IllegalArgumentException("Step ${index + 1} invalid onMiss: $onMissStr"))
                val minConfidence = (obj["minConfidence"] as? JsonPrimitive)?.doubleOrNull
                    ?: CustomSequenceLimits.DEFAULT_OCR_MIN_CONFIDENCE
                Result.success(
                    CustomSequenceStep.OcrTap(
                        id = id,
                        text = text,
                        matchMode = matchMode,
                        roi = roi,
                        timeoutMs = timeoutMs,
                        onMiss = onMiss,
                        minConfidence = minConfidence,
                    ),
                )
            }
            else -> Result.failure(IllegalArgumentException("Step ${index + 1} unknown type: $type"))
        }
    }
}
