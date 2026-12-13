package com.aliothmoon.maafw.blueprint

import kotlinx.serialization.ExperimentalSerializationApi
import kotlinx.serialization.SerializationException
import kotlinx.serialization.json.Json
import kotlinx.serialization.json.JsonObject
import kotlinx.serialization.json.decodeFromJsonElement

/** 蓝图 JSON 解码失败原因码。 */
enum class BlueprintCodecErrorCode {
    INVALID_JSON_SYNTAX,
    ROOT_NOT_OBJECT,
    FORBIDDEN_LOCAL_EXECUTION_FIELD,
    MISSING_REQUIRED_FIELD,
    SCHEMA_DESERIALIZATION_ERROR,
}

/** 蓝图 JSON 解码结果：显式向上传播结构化错误，不静默吞掉异常。 */
sealed class BlueprintDecodeResult {
    data class Success(val document: BlueprintDocument) : BlueprintDecodeResult()

    data class Failure(
        val code: BlueprintCodecErrorCode,
        val message: String,
    ) : BlueprintDecodeResult()
}

/** 导入组合结果：同时涵盖语法/协议解码与业务规则校验。 */
data class BlueprintImportOutcome(
    val document: BlueprintDocument?,
    val decodeError: BlueprintDecodeResult.Failure? = null,
    val validation: BlueprintValidationResult? = null,
) {
    val isSuccess: Boolean
        get() = document != null && decodeError == null && validation?.valid == true
}

/**
 * 星球蓝图协议与本机执行日志的严格 JSON 编解码器。
 *
 * 设计约束：
 * 1. 可分享蓝图与本机 `ExecutionJournal` 严格分离，若输入蓝图顶层混入本机状态键
 *    （`executionJournal`、`islandInstanceId`、`accountKey`），解码阶段直接拒绝；
 * 2. 启用 `explicitNulls = false` 与 `encodeDefaults = true`，保证未声明属性（如缺省水体）
 *    保持 `null`（即 `KEEP`），绝不写出或解码为“填平”；
 * 3. `ignoreUnknownKeys = false`，防止拼写错误的协议键被静默忽略。
 */
@OptIn(ExperimentalSerializationApi::class)
object BlueprintJsonCodec {

    private val compactJson = Json {
        encodeDefaults = true
        explicitNulls = false
        ignoreUnknownKeys = false
        prettyPrint = false
    }

    private val prettyJson = Json {
        encodeDefaults = true
        explicitNulls = false
        ignoreUnknownKeys = false
        prettyPrint = true
    }

    private val forbiddenShareableBlueprintKeys = setOf(
        "executionJournal",
        "execution_journal",
        "journalEntries",
        "islandInstanceId",
        "island_instance_id",
        "accountKey",
        "account_key",
    )

    private val requiredTopLevelFields = listOf(
        "schemaVersion",
        "blueprintId",
        "revision",
        "templateMapKey",
        "coordinateVersion",
        "metersPerCell",
        "scope",
        "targets",
    )

    /** 编码可分享蓝图文档（与文档 03 最小目标 JSON 格式严格对齐）。 */
    fun encodeBlueprint(
        document: BlueprintDocument,
        pretty: Boolean = false,
    ): String {
        val formatter = if (pretty) prettyJson else compactJson
        return formatter.encodeToString(BlueprintDocument.serializer(), document)
    }

    /** 严格解码可分享蓝图 JSON，前置检查语法、禁止字段与必填键。 */
    fun decodeBlueprint(rawJson: String): BlueprintDecodeResult {
        val element = try {
            compactJson.parseToJsonElement(rawJson)
        } catch (e: SerializationException) {
            return BlueprintDecodeResult.Failure(
                code = BlueprintCodecErrorCode.INVALID_JSON_SYNTAX,
                message = "Invalid blueprint JSON syntax: ${e.message}",
            )
        } catch (e: IllegalArgumentException) {
            return BlueprintDecodeResult.Failure(
                code = BlueprintCodecErrorCode.INVALID_JSON_SYNTAX,
                message = "Invalid blueprint JSON syntax: ${e.message}",
            )
        }

        val root = element as? JsonObject
            ?: return BlueprintDecodeResult.Failure(
                code = BlueprintCodecErrorCode.ROOT_NOT_OBJECT,
                message = "Blueprint JSON root must be an object",
            )

        val forbiddenFound = root.keys.filter { it in forbiddenShareableBlueprintKeys }.sorted()
        if (forbiddenFound.isNotEmpty()) {
            return BlueprintDecodeResult.Failure(
                code = BlueprintCodecErrorCode.FORBIDDEN_LOCAL_EXECUTION_FIELD,
                message = "Shareable blueprint must not contain local execution or island-private fields: ${forbiddenFound.joinToString(", ")}",
            )
        }

        val missingFields = requiredTopLevelFields.filter { it !in root }
        if (missingFields.isNotEmpty()) {
            return BlueprintDecodeResult.Failure(
                code = BlueprintCodecErrorCode.MISSING_REQUIRED_FIELD,
                message = "Blueprint missing required fields: ${missingFields.joinToString(", ")}",
            )
        }

        return try {
            val doc = compactJson.decodeFromJsonElement<BlueprintDocument>(root)
            BlueprintDecodeResult.Success(doc)
        } catch (e: SerializationException) {
            BlueprintDecodeResult.Failure(
                code = BlueprintCodecErrorCode.SCHEMA_DESERIALIZATION_ERROR,
                message = "Blueprint schema deserialization failed: ${e.message}",
            )
        } catch (e: IllegalArgumentException) {
            BlueprintDecodeResult.Failure(
                code = BlueprintCodecErrorCode.SCHEMA_DESERIALIZATION_ERROR,
                message = "Blueprint field constraint check failed: ${e.message}",
            )
        }
    }

    /** 一步执行 JSON 解码 + 蓝图结构/坐标/保护区/依赖环校验。 */
    fun importAndValidate(
        rawJson: String,
        gridSpec: GridSpec? = null,
    ): BlueprintImportOutcome {
        return when (val decoded = decodeBlueprint(rawJson)) {
            is BlueprintDecodeResult.Failure -> BlueprintImportOutcome(
                document = null,
                decodeError = decoded,
                validation = null,
            )

            is BlueprintDecodeResult.Success -> {
                val validation = BlueprintValidator.validate(decoded.document, gridSpec)
                BlueprintImportOutcome(
                    document = decoded.document,
                    decodeError = null,
                    validation = validation,
                )
            }
        }
    }

    /** 编码独立存储的本机 `ExecutionJournal` 快照。 */
    fun encodeJournal(
        snapshot: ExecutionJournalSnapshot,
        pretty: Boolean = false,
    ): String {
        val formatter = if (pretty) prettyJson else compactJson
        return formatter.encodeToString(ExecutionJournalSnapshot.serializer(), snapshot)
    }

    /** 解码独立存储的本机 `ExecutionJournal` 快照。 */
    fun decodeJournal(rawJson: String): Result<ExecutionJournalSnapshot> = runCatching {
        val snapshot = compactJson.decodeFromString(ExecutionJournalSnapshot.serializer(), rawJson)
        require(snapshot.schemaVersion == BlueprintContractConstants.SCHEMA_VERSION) {
            "Unsupported ExecutionJournal schemaVersion=${snapshot.schemaVersion}"
        }
        snapshot
    }
}
