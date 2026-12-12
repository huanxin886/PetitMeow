package io.github.huanxin886.petitmeow.core.pi

import java.io.File
import java.nio.charset.StandardCharsets
import java.security.MessageDigest
import kotlinx.serialization.Serializable
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonArray
import kotlinx.serialization.json.JsonElement
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.JsonPrimitive

class PiConfigAckMismatchException(
    message: String,
) : IllegalStateException(message)

@Serializable
data class PiRunConfigStamp(
    val sessionId: String,
    val taskName: String,
    val entryNode: String,
    val configHash: String,
    val canonicalOverrideJson: String,
)

@Serializable
data class PiConfigAck(
    val sessionId: String,
    val taskName: String,
    val appliedConfigHash: String,
    val ortAllowSpinningDisabled: Boolean = true,
    val appliedSummary: String = "",
)

/**
 * Prevents MaaFramework's whole-object replacement of `custom_action_param` from wiping base pipeline JSON fields
 * when a PI V2 `option` `pipeline_override` only touches a subset of keys.
 */
object PiPipelineDeepMerger {

    const val PETIT_CONFIG_ACK_PREFIX = "@@PETIT:CONFIG_ACK@@"
    const val PETIT_STAMP_PARAM_KEY = "_petit_stamp"

    private val canonicalJson = Json {
        encodeDefaults = true
        explicitNulls = false
        ignoreUnknownKeys = true
        prettyPrint = false
    }

    /**
     * Loads all node objects across `<resourceDir>/pipeline/` JSON files (supporting PI V2 multi-path bundles).
     */
    fun loadBasePipelineNodes(resourceDirs: List<File>): Map<String, JsonObject> {
        val mergedNodes = linkedMapOf<String, JsonObject>()
        for (resDir in resourceDirs) {
            val pipelineDir = File(resDir, "pipeline")
            if (!pipelineDir.isDirectory) continue
            val files = pipelineDir.walkTopDown()
                .filter { it.isFile && it.extension.equals("json", ignoreCase = true) }
                .sortedBy { it.relativeTo(pipelineDir).invariantSeparatorsPath }
            for (file in files) {
                val parsed = runCatching { canonicalJson.parseToJsonElement(file.readText(StandardCharsets.UTF_8)) }
                    .getOrNull() as? JsonObject ?: continue
                for ((nodeName, nodeVal) in parsed) {
                    if (nodeName.startsWith("$")) continue
                    val nodeObj = nodeVal as? JsonObject ?: continue
                    val existing = mergedNodes[nodeName]
                    mergedNodes[nodeName] = if (existing != null) deepMergeObjects(existing, nodeObj) else nodeObj
                }
            }
        }
        return mergedNodes
    }

    /**
     * Seeds any overridden node's `custom_action_param` / `custom_recognition_param` with its base pipeline JSON
     * object first, then overlays all PI V2 option patches recursively so untouched base parameters survive intact.
     */
    fun mergeWithBaseParams(
        baseNodes: Map<String, JsonObject>,
        optionPatches: List<JsonObject>,
    ): List<JsonObject> {
        if (optionPatches.isEmpty()) return emptyList()
        var combinedOverlay = JsonObject(emptyMap())
        for (patch in optionPatches) {
            combinedOverlay = deepMergeObjects(combinedOverlay, patch)
        }
        if (combinedOverlay.isEmpty()) return emptyList()

        val enriched = linkedMapOf<String, JsonElement>()
        for ((nodeName, patchVal) in combinedOverlay) {
            val patchNode = patchVal as? JsonObject
            val baseNode = baseNodes[nodeName]
            if (patchNode == null || baseNode == null) {
                enriched[nodeName] = patchVal
                continue
            }
            val seededFields = linkedMapOf<String, JsonElement>()
            for (wholeReplaceKey in WHOLE_OBJECT_PARAM_KEYS) {
                if (wholeReplaceKey in patchNode && wholeReplaceKey in baseNode) {
                    val baseParam = baseNode[wholeReplaceKey]
                    if (baseParam is JsonObject) {
                        seededFields[wholeReplaceKey] = baseParam
                    }
                }
            }
            val baseSeedObj = JsonObject(seededFields)
            enriched[nodeName] = deepMergeObjects(baseSeedObj, patchNode)
        }
        return listOf(canonicalizeObject(JsonObject(enriched)))
    }

    fun stampTaskOverride(
        sessionId: String,
        taskName: String,
        entryNode: String,
        mergedOverrides: List<JsonObject>,
    ): PiRunConfigStamp {
        val canonicalArray = JsonArray(mergedOverrides.map(::canonicalizeElement))
        val encoded = canonicalJson.encodeToString(JsonArray.serializer(), canonicalArray)
        return PiRunConfigStamp(
            sessionId = sessionId,
            taskName = taskName,
            entryNode = entryNode,
            configHash = sha256Hex("$taskName|$entryNode|$encoded"),
            canonicalOverrideJson = encoded,
        )
    }

    fun verifyAckOrThrow(stamp: PiRunConfigStamp, ack: PiConfigAck) {
        if (ack.sessionId != stamp.sessionId || ack.taskName != stamp.taskName) {
            throw PiConfigAckMismatchException(
                "Ack target mismatch: expected ${stamp.sessionId}/${stamp.taskName}, got ${ack.sessionId}/${ack.taskName}",
            )
        }
        if (ack.appliedConfigHash != stamp.configHash) {
            throw PiConfigAckMismatchException(
                "PI V2 override hash mismatch on ${stamp.taskName}: expected ${stamp.configHash}, agent applied ${ack.appliedConfigHash}",
            )
        }
        if (!ack.ortAllowSpinningDisabled) {
            throw PiConfigAckMismatchException(
                "Agent violated ORT no-double-spin invariant (session.intra_op.allow_spinning must be 0)",
            )
        }
    }

    /**
     * Injects `_petit_stamp` into [entryNode]'s `custom_action_param` after [stamp] has been computed,
     * allowing the C++ agent to echo a verifiable `@@PETIT:CONFIG_ACK@@` line without altering [stamp.configHash].
     */
    fun injectStampIntoOverrides(
        baseNodes: Map<String, JsonObject>,
        entryNode: String,
        mergedOverrides: List<JsonObject>,
        stamp: PiRunConfigStamp,
    ): List<JsonObject> {
        val baseEntry = baseNodes[entryNode]
        val baseIsCustom = (baseEntry?.get("action") as? JsonPrimitive)?.content == "Custom" ||
            baseEntry?.containsKey("custom_action_param") == true
        val overrideHasCustomParam = mergedOverrides.any { patch ->
            (patch[entryNode] as? JsonObject)?.containsKey("custom_action_param") == true
        }
        if (!baseIsCustom && !overrideHasCustomParam) {
            return mergedOverrides
        }

        val stampObj = JsonObject(
            mapOf(
                "sessionId" to JsonPrimitive(stamp.sessionId),
                "taskName" to JsonPrimitive(stamp.taskName),
                "entryNode" to JsonPrimitive(stamp.entryNode),
                "configHash" to JsonPrimitive(stamp.configHash),
            ),
        )
        val baseCustomParam = (baseEntry?.get("custom_action_param") as? JsonObject) ?: JsonObject(emptyMap())
        var combined = if (baseCustomParam.isNotEmpty()) {
            JsonObject(
                mapOf(
                    entryNode to JsonObject(mapOf("custom_action_param" to baseCustomParam)),
                ),
            )
        } else {
            JsonObject(emptyMap())
        }
        for (patch in mergedOverrides) {
            combined = deepMergeObjects(combined, patch)
        }
        val stampOnlyPatch = JsonObject(
            mapOf(
                entryNode to JsonObject(
                    mapOf(
                        "custom_action_param" to JsonObject(mapOf(PETIT_STAMP_PARAM_KEY to stampObj)),
                    ),
                ),
            ),
        )
        combined = deepMergeObjects(combined, stampOnlyPatch)
        return listOf(canonicalizeObject(combined))
    }

    fun isConfigAckLine(line: String): Boolean {
        val trimmed = line.trimStart()
        return trimmed.startsWith(PETIT_CONFIG_ACK_PREFIX) &&
            trimmed.length > PETIT_CONFIG_ACK_PREFIX.length &&
            trimmed[PETIT_CONFIG_ACK_PREFIX.length].isWhitespace()
    }

    fun parseConfigAckLine(line: String): PiConfigAck? {
        val trimmed = line.trim()
        if (!isConfigAckLine(trimmed)) return null
        val payload = trimmed.substring(PETIT_CONFIG_ACK_PREFIX.length).trim()
        if (payload.isEmpty()) return null
        return runCatching { canonicalJson.decodeFromString(PiConfigAck.serializer(), payload) }.getOrNull()
    }

    fun deepMergeObjects(base: JsonObject, overlay: JsonObject): JsonObject {
        if (base.isEmpty()) return overlay
        val out = LinkedHashMap<String, JsonElement>(base.size + overlay.size)
        out.putAll(base)
        for ((k, v) in overlay) {
            val prev = out[k]
            out[k] = if (prev is JsonObject && v is JsonObject) {
                deepMergeObjects(prev, v)
            } else {
                v
            }
        }
        return JsonObject(out)
    }

    private fun canonicalizeObject(obj: JsonObject): JsonObject =
        JsonObject(obj.entries.sortedBy { it.key }.associate { it.key to canonicalizeElement(it.value) })

    private fun canonicalizeElement(el: JsonElement): JsonElement = when (el) {
        is JsonObject -> canonicalizeObject(el)
        is JsonArray -> JsonArray(el.map(::canonicalizeElement))
        is JsonPrimitive -> el
    }

    internal fun sha256Hex(payload: String): String {
        val digest = MessageDigest.getInstance("SHA-256")
            .digest(payload.toByteArray(StandardCharsets.UTF_8))
        return buildString(digest.size * 2) {
            for (b in digest) {
                append(String.format("%02x", b))
            }
        }
    }

    private val WHOLE_OBJECT_PARAM_KEYS = listOf(
        "custom_action_param",
        "custom_recognition_param",
    )
}
